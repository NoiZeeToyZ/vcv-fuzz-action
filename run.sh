#!/bin/bash
# vcv-fuzz-action runner (NoiZee ToyZ, Nov 2026). SPDX-License-Identifier: GPL-3.0-or-later
# Called by action.yml (composite step). Builds the caller's VCV Rack 2 plugin with clang + AddressSanitizer + UBSan,
# builds fuzz.cpp against the Rack SDK's libRack.so, fuzzes every module (headless, then optionally its panel UI under
# Xvfb), writes a per-module table to the job summary and the outputs result / passed / failed / seed / logs.
# Always exits 0: action.yml's last step turns result=fail|error into a red job AFTER the logs are uploaded.
# Inputs arrive as environment variables only (never ${{ }} inside the script: no injection).
set -u
A="${GITHUB_ACTION_PATH:-$(cd "$(dirname "$0")" && pwd)}"
WS="${GITHUB_WORKSPACE:-$(pwd)}"
W="${RUNNER_TEMP:-/tmp}/vcv-fuzz"
L="$W/logs"
rm -rf "$W"; mkdir -p "$L" || exit 1
SUMMARY="${GITHUB_STEP_SUMMARY:-$L/summary.md}"
OUT="${GITHUB_OUTPUT:-/dev/null}"

PASSED=0; FAILED=0; SEED="${FZ_SEED:-}"; SLUG="?"
out() { printf '%s=%s\n' "$1" "$2" >> "$OUT"; }
# the end of every run: outputs + summary, exit 0
finish() {   # $1 = pass | fail | error, $2 = one-line reason (error only)
	[[ "$SEED" =~ ^[0-9]{1,19}$ ]] || SEED=""   # never echo an unvalidated input into outputs / the summary
	SDKV=$(printf %s "${SDKV:-}" | tr -cd '0-9.' | cut -c1-12); SAMPLES=$(printf %s "${SAMPLES:-}" | tr -cd '0-9' | cut -c1-9)
	UI=$(printf %s "${UI:-}" | tr -cd 'a-z' | cut -c1-8); HOSTILE=$(printf %s "${HOSTILE:-}" | tr -cd 'a-z' | cut -c1-8)
	THREADS=$(printf %s "${THREADS:-}" | tr -cd 'a-z' | cut -c1-8); PATCH=$(printf %s "${PATCH:-}" | tr -cd 'a-z' | cut -c1-8)
	out result "$1"; out passed "$PASSED"; out failed "$FAILED"; out seed "$SEED"; out logs "$L"
	write_summary "$1" "${2:-}" > "$L/summary.md"
	rm -f "$L/h.tsv" "$L/u.tsv" "$L/t.tsv"
	head -c 900000 "$L/summary.md" >> "$SUMMARY"   # GitHub caps one step's summary at 1 MiB
	echo "vcv-fuzz: $1 ($PASSED passed, $FAILED failed, seed $SEED)${2:+: $2}"
	exit 0
}
die() { echo "::error title=vcv-fuzz::$1"; finish error "$1"; }

# ---- the summary (markdown); everything from the plugin is untrusted: slugs filtered, logs in fenced blocks ----
clean() { LC_ALL=C tr -cd '\11\12\40-\176' | sed 's/\t/    /g' | cut -c1-300 | sed 's/^\( *\)~~~/\1~ ~~/'; }   # printable ASCII, short lines, no fence breaks
write_summary() {
	echo "### VCV Rack fuzz: \`$SLUG\` — $( [ "$1" = pass ] && echo "✅ all $PASSED passed" || { [ "$1" = fail ] && echo "❌ $FAILED failed, $PASSED passed" || echo "⚠️ could not run"; } )"
	echo
	echo "Rack SDK $SDKV · $SAMPLES samples per module · seed \`$SEED\` · UI pass: $UI · NaN/Inf inputs: $HOSTILE · patch pass: ${PATCH:-true} · threads (TSan): ${THREADS:-false} · clang + ASan + UBSan"
	echo
	if [ "$1" = error ]; then
		echo "**Error:** $(printf '%s' "$2" | clean)"; echo
		if [ -s "$L/build.log" ]; then echo '<details><summary>build log (last 60 lines)</summary>'; echo; echo '~~~'; tail -60 "$L/build.log" | clean; echo '~~~'; echo '</details>'; fi
		return
	fi
	if [ "$THREADS" = true ]; then echo "| Module | Headless | UI | Threads |"; echo "|---|---|---|---|"; else echo "| Module | Headless | UI |"; echo "|---|---|---|"; fi
	# slug <tab> PASS|FAIL <tab> reason, from the same line, then filtered to safe characters
	tsv() { awk '/^(PASS|FAIL|WARN) /{ w=""; if (match($0, /\([^)]*\)/)) w=substr($0, RSTART+1, RLENGTH-2); print $2 "\t" $1 "\t" w }' "$1" 2>/dev/null | LC_ALL=C tr -cd 'A-Za-z0-9_ /+\t\n-'; }
	tsv "$L/headless.out" > "$L/h.tsv"; tsv "$L/ui.out" > "$L/u.tsv"; tsv "$L/threads.out" > "$L/t.tsv"
	while IFS=$'\t' read -r m h why; do
		u=$(awk -F'\t' -v m="$m" '$1==m{print $2; exit}' "$L/u.tsv")
		uwhy=$(awk -F'\t' -v m="$m" '$1==m{print $3; exit}' "$L/u.tsv")
		hc=$( [ "$h" = PASS ] && echo "✅" || echo "❌ $why" )
		if [ "$UI" != true ]; then uc="–"; elif [ -z "$u" ]; then uc="(not run)"; elif [ "$u" = PASS ]; then uc="✅"; else uc="❌ $uwhy"; fi
		if [ "$THREADS" = true ]; then
			t=$(awk -F'\t' -v m="$m" '$1==m{print $2; exit}' "$L/t.tsv"); twhy=$(awk -F'\t' -v m="$m" '$1==m{print $3; exit}' "$L/t.tsv")
			if [ -z "$t" ]; then tc="(not run)"; elif [ "$t" = PASS ]; then tc="✅"; elif [ "$t" = WARN ]; then tc="⚠️ word-sized races"; else tc="❌ $twhy"; fi
			echo "| \`$m\` | $hc | $uc | $tc |"
		else echo "| \`$m\` | $hc | $uc |"; fi
	done < "$L/h.tsv"
	echo
	if [ "$FAILED" -gt 0 ]; then
		for pass in headless ui threads; do
			[ -s "$L/$pass.err" ] && grep -q '^FAIL ' "$L/$pass.out" 2>/dev/null || continue
			echo "<details><summary>$pass: sanitizer / crash details</summary>"; echo; echo '~~~'
			grep -E -B2 -A25 'ERROR: |WARNING: ThreadSanitizer|runtime error|TIMEOUT|NaN/Inf|C\+\+ exception|terminate called|last actions|channels$' "$L/$pass.err" | head -200 | clean
			echo '~~~'; echo '</details>'; echo
		done
		echo "**Replay one module:** run the action again with \`seed: $SEED\` and \`samples: $SAMPLES\` (same result), or locally:"
		echo "\`fuzz <plugin dir> $SAMPLES $SEED <module slug>\` (add \`FUZZ_UI=1\` under \`xvfb-run\` for the UI pass). Full logs: artifact."
	fi
}

# ---- inputs: validate everything before use ----
[ "$(uname -s)" = Linux ] && [ "$(uname -m)" = x86_64 ] || die "needs a Linux x64 runner (runs-on: ubuntu-24.04 or ubuntu-22.04); this is $(uname -s) $(uname -m)"
if [ -z "$SEED" ]; then SEED=$(( $(od -An -N4 -tu4 /dev/urandom) + 1 )); fi
[[ "$SEED" =~ ^[1-9][0-9]{0,18}$ ]] || die "seed must be empty (random) or a whole number from 1 (up to 19 digits)"
SDKV="${FZ_SDK_VERSION:-2.6.4}"
[[ "$SDKV" =~ ^2\.[0-9]{1,2}\.[0-9]{1,2}$ ]] || die "rack-sdk-version must look like 2.6.4"
SAMPLES="${FZ_SAMPLES:-100000}"
[[ "$SAMPLES" =~ ^[0-9]{4,9}$ ]] || die "samples must be a whole number from 1000 to 999999999"
UI="${FZ_UI:-true}"
[[ "$UI" =~ ^(true|false)$ ]] || die "ui must be true or false"
HOSTILE="${FZ_HOSTILE:-false}"
[[ "$HOSTILE" =~ ^(true|false)$ ]] || die "hostile-inputs must be true or false"
PATCH="${FZ_PATCH:-true}"
[[ "$PATCH" =~ ^(true|false)$ ]] || die "patch must be true or false"
THREADS="${FZ_THREADS:-false}"
[[ "$THREADS" =~ ^(true|false)$ ]] || die "threads must be true or false"
TIMEOUT="${FZ_TIMEOUT:-600}"
[[ "$TIMEOUT" =~ ^[0-9]{1,5}$ ]] && [ "$TIMEOUT" -ge 10 ] || die "timeout must be 10..99999 seconds per module"
P=$(realpath -m "$WS/${FZ_PLUGIN_PATH:-.}")
case "$P/" in "$(realpath -m "$WS")/"*) ;; *) die "plugin-path must stay inside the workspace" ;; esac
[ -f "$P/Makefile" ] && [ -f "$P/plugin.json" ] || die "no Makefile + plugin.json in plugin-path '${FZ_PLUGIN_PATH:-.}' (check out the plugin repo first; submodules: actions/checkout with submodules: recursive)"
SUPP="$W/ubsan.supp"; cp "$A/ubsan.supp" "$SUPP"   # the action's defaults + the caller's own file, if any
if [ -n "${FZ_UBSAN_SUPP:-}" ]; then
	US=$(realpath -m "$WS/$FZ_UBSAN_SUPP")
	case "$US" in "$(realpath -m "$WS")/"*) ;; *) die "ubsan-suppressions must stay inside the workspace" ;; esac
	[ -f "$US" ] || die "ubsan-suppressions file not found: $FZ_UBSAN_SUPP"
	{ echo; cat "$US"; } >> "$SUPP"
fi
SLUG=$(python3 -c 'import json,re,sys; s=json.load(open(sys.argv[1])).get("slug",""); print(re.sub(r"[^A-Za-z0-9_-]","",str(s))[:64] or "?")' "$P/plugin.json" 2>/dev/null || echo "?")

# ---- tools: clang + the libraries libRack.so expects; Xvfb + GL for the UI pass ----
SUDO=""; [ "$(id -u)" = 0 ] || SUDO="sudo"
if command -v apt-get > /dev/null; then
	pk="clang libjack-jackd2-dev libpulse-dev libasound2-dev unzip curl"
	[ "$UI" = true ] && pk="$pk xvfb xauth libgl1 libglx0 libgl1-mesa-dri libglu1-mesa libx11-6 libxrandr2 libxinerama1 libxcursor1 libxi6 libgtk-3-0 zenity"
	# Ubuntu's package mirrors fail now and then (wide test, Nov 29 2026: "cannot find -ljack"): retry, then check
	for t in 1 2 3; do
		$SUDO apt-get update -qq >> "$L/apt.log" 2>&1
		# shellcheck disable=SC2086
		$SUDO apt-get install -y -qq --no-install-recommends $pk >> "$L/apt.log" 2>&1 && break
		# Ubuntu 24.04 renamed a few runtime packages (t64): install what exists one by one
		for x in $pk libgtk-3-0t64; do $SUDO apt-get install -y -qq --no-install-recommends "$x" >> "$L/apt.log" 2>&1 || true; done
		dpkg -s libjack-jackd2-dev libpulse-dev libasound2-dev clang > /dev/null 2>&1 && break
		echo "apt-get try $t failed, retrying" >> "$L/apt.log"; sleep $((t * 10))
	done
	dpkg -s libjack-jackd2-dev libpulse-dev libasound2-dev > /dev/null 2>&1 || echo "::warning::apt-get could not install every audio dev package (Ubuntu mirror trouble?); building the harness without the missing ones"
fi
# high kernel ASLR entropy can crash sanitizer runtimes at start-up on newer images (Gemini, Nov 2026): harmless if refused
$SUDO sysctl -qw vm.mmap_rnd_bits=28 > /dev/null 2>&1 || true
command -v clang++ > /dev/null || die "clang++ not found (apt-get install clang failed; see apt.log in the logs artifact)"

# ---- Rack SDK (and Rack Free's res/ for the UI pass) into the runner's temp folder ----
# sha256 of the zips this version of the action was tested with; another version downloads unchecked (with a notice)
declare -A SHA=(
	[Rack-SDK-2.6.4-lin-x64.zip]="3eb7cdf86524a7296e445c86d1d13d1935f5b7e68ef76a369ef1d3a240b49068"
	[RackFree-2.6.4-lin-x64.zip]="68a117a7a65def2006bfe8310f74426f8e05a537d1e3269bad21484019c8e7be"
)
fetch() {   # $1 = file name under vcvrack.com/downloads, unzipped into $W
	curl -fsSL --proto =https --tlsv1.2 --retry 3 --retry-delay 5 -o "$W/$1" "https://vcvrack.com/downloads/$1" || return 1
	if [ -n "${SHA[$1]:-}" ]; then
		echo "${SHA[$1]}  $W/$1" | sha256sum -c --strict --quiet - || { echo "::error::sha256 mismatch for $1"; return 1; }
	else echo "::notice::$1: no pinned sha256 in this action version, download not verified"; fi
	unzip -q -o "$W/$1" -d "$W" && rm -f "$W/$1"
}
fetch "Rack-SDK-$SDKV-lin-x64.zip" || die "could not download / verify Rack-SDK-$SDKV-lin-x64.zip from vcvrack.com"
SDK="$W/Rack-SDK"
[ -f "$SDK/plugin.mk" ] && [ -f "$SDK/libRack.so" ] || die "Rack SDK $SDKV has no plugin.mk / libRack.so"
# one shared sanitizer runtime: drop Rack's static libstdc++ / libgcc and GCC-only -fno-gnu-unique (our SDK copy only)
sed -i 's/[[:space:]]*-static-libstdc++//g; s/[[:space:]]*-static-libgcc//g; s/[[:space:]]*-fno-gnu-unique//g' "$SDK/plugin.mk" "$SDK/compile.mk" "$SDK/arch.mk" 2>/dev/null
# shift-base (left shift of a negative / overflowing value) is left out: DSP code does it on purpose everywhere (Mutable
# Instruments' eurorack code, Rack's approx.hpp), every compiler does the obvious thing, and C++20 defines it (wide test,
# Nov 29 2026: it was most of AudibleInstruments' noise). Memory errors, other UB, NaN outputs: all still checked.
SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1"
# Strict mode only (hostile-inputs: true): UB that DSP code commits on purpose and every compiler handles the obvious way:
# fixed-point wrap-around (signed-integer-overflow: Mutable Instruments' stmlib), shifts of negatives (shift-base, defined
# since C++20), NaN / Inf -> int in fast pow / lookup code (float-cast-overflow: Befaco's OWL lib, VCV's VCO2). An index
# that then really reads out of range, and every memory error, is still caught in the normal mode (wide test, Nov 29 2026).
# Also strict only: null (a member call / member access through a null pointer that never touches the object, e.g. a
# non-virtual helper that only switches on its argument: JW-Modules' NoteKnob label, drawn every frame in real Rack
# without harm). One that does read the object faults on address ~0 and ASan's SEGV handler still fails the module.
[ "$HOSTILE" = true ] || SAN="$SAN -fno-sanitize=shift-base,signed-integer-overflow,float-cast-overflow,null"

# ---- harness ----
# libRack.so leaves JACK / PulseAudio / ALSA to the app: link the ones this machine has (a mirror outage once took
# libjack-jackd2-dev away, wide test Nov 29 2026); the harness never plays audio
AUDIOLIBS=""
for l in jack pulse-simple pulse asound; do
	for d in /usr/lib/x86_64-linux-gnu /usr/lib64 /usr/lib; do [ -e "$d/lib$l.so" ] && { AUDIOLIBS="$AUDIOLIBS -l$l"; break; }; done
done
echo "::group::build fuzz harness ($(clang++ --version | head -1))"
clang++ -std=c++11 -Wno-deprecated-declarations -Wno-unknown-warning-option -Wno-vla-cxx-extension $SAN -march=nehalem -I"$SDK/include" -I"$SDK/dep/include" "$A/fuzz.cpp" \
	-L"$SDK" -Wl,-rpath,"$SDK" -rdynamic -lRack -Wl,--allow-shlib-undefined $AUDIOLIBS -ldl -pthread \
	-o "$L/fuzz" > "$L/harness.log" 2>&1
tail -20 "$L/harness.log"; echo "::endgroup::"
[ -x "$L/fuzz" ] || { { cat "$L/harness.log"; echo "---- apt.log (tail)"; tail -15 "$L/apt.log"; } > "$L/build.log"; die "the fuzz harness did not build against Rack SDK $SDKV (audio libs found:${AUDIOLIBS:- none})"; }

# ---- the plugin, with sanitizers (the caller's own Makefile: their code, their runner) ----
echo "::group::build $SLUG with clang + ASan + UBSan"
export RACK_DIR="$SDK" CC=clang CXX=clang++
make -C "$P" clean > /dev/null 2>&1
make -C "$P" -j"$(nproc)" RACK_DIR="$SDK" CC=clang CXX=clang++ EXTRA_FLAGS="$SAN" EXTRA_LDFLAGS="$SAN" > "$L/build.log" 2>&1
brc=$?
tail -15 "$L/build.log"; echo "::endgroup::"
[ $brc -eq 0 ] && [ -f "$P/plugin.so" ] || die "the plugin did not build with clang + sanitizers (log below; it must build with the Rack SDK's plugin.mk on Linux)"

export ASAN_OPTIONS="abort_on_error=1:halt_on_error=1:detect_leaks=0:alloc_dealloc_mismatch=0:detect_stack_use_after_return=1:symbolize=1"
export UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1:report_error_type=1:suppressions=$SUPP"
export FUZZ_PATCH=$( [ "$PATCH" = true ] && echo 1 || echo 0 ) FUZZ_TIMEOUT="$TIMEOUT" FUZZ_HOSTILE=$( [ "$HOSTILE" = true ] && echo 1 || echo 0 )

# ---- headless pass ----
echo "::group::fuzz $SLUG (headless)"
"$L/fuzz" "$P" "$SAMPLES" "$SEED" > "$L/headless.out" 2> "$L/headless.err"; hrc=$?
cat "$L/headless.out"; echo "::endgroup::"
grep -q '^== .*passed' "$L/headless.out" || { cp "$L/headless.err" "$L/build.log"; die "the harness stopped before fuzzing (exit $hrc): plugin.so did not load"; }

# ---- UI pass: each module's real panel in Rack's window under Xvfb (software GL), events through Rack ----
if [ "$UI" = true ]; then
	RS=""
	if fetch "RackFree-$SDKV-lin-x64.zip"; then RS=$(dirname "$(find "$W" -maxdepth 3 -type d -path '*/res/ComponentLibrary' | head -1)"); RS=${RS%/res}; fi
	if [ -n "$RS" ] && [ -d "$RS/res" ] && command -v xvfb-run > /dev/null; then
		mkdir -p "$W/shim"; printf '#!/bin/sh\nexit 0\n' > "$W/shim/xdg-open"; chmod +x "$W/shim/xdg-open"   # menu links open nothing
		echo "::group::fuzz $SLUG (UI)"
		PATH="$W/shim:$PATH" FUZZ_RACK_SYSTEM="$RS" FUZZ_UI=1 LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
			FZ_UIERR="$L/ui.err" xvfb-run -a -s "-screen 0 1600x1200x24 +extension GLX" \
			bash -c 'exec "$@" 2> "$FZ_UIERR"' _ "$L/fuzz" "$P" "$SAMPLES" "$SEED" > "$L/ui.out"   # xvfb-run merges stderr into stdout otherwise
		cat "$L/ui.out"; echo "::endgroup::"
	else
		echo "::warning::UI pass skipped (Rack Free $SDKV res/ or xvfb-run not available)"; UI="skipped"
	fi
fi

# ---- threads pass (opt-in): plugin + harness rebuilt with ThreadSanitizer; audio thread and UI thread at once ----
if [ "$THREADS" = true ]; then
	TSAN="-fsanitize=thread -fno-omit-frame-pointer -g -O1"
	echo "::group::threads pass: rebuild $SLUG + harness with ThreadSanitizer"
	clang++ -std=c++11 -Wno-deprecated-declarations -Wno-unknown-warning-option -Wno-vla-cxx-extension $TSAN -march=nehalem -I"$SDK/include" -I"$SDK/dep/include" "$A/fuzz.cpp" \
		-L"$SDK" -Wl,-rpath,"$SDK" -rdynamic -lRack -Wl,--allow-shlib-undefined $AUDIOLIBS -ldl -pthread -o "$L/fuzz_tsan" > "$L/harness_tsan.log" 2>&1
	make -C "$P" clean > /dev/null 2>&1
	make -C "$P" -j"$(nproc)" RACK_DIR="$SDK" CC=clang CXX=clang++ EXTRA_FLAGS="$TSAN" EXTRA_LDFLAGS="$TSAN" > "$L/build_tsan.log" 2>&1; trc=$?
	tail -5 "$L/build_tsan.log"; echo "::endgroup::"
	if [ -x "$L/fuzz_tsan" ] && [ $trc -eq 0 ] && [ -f "$P/plugin.so" ]; then
		export TSAN_OPTIONS="halt_on_error=0:report_signal_unsafe=0:detect_deadlocks=0:exitcode=66:suppressions=$A/tsan.supp"
		echo "::group::fuzz $SLUG (threads)"
		if [ "$UI" = true ] && [ -n "${RS:-}" ] && [ -d "$RS/res" ] && command -v xvfb-run > /dev/null; then
			PATH="$W/shim:$PATH" FUZZ_RACK_SYSTEM="$RS" FUZZ_UI=1 FUZZ_THREADS=1 LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe FZ_TERR="$L/threads.err" \
				xvfb-run -a -s "-screen 0 1600x1200x24 +extension GLX" bash -c 'exec "$@" 2> "$FZ_TERR"' _ "$L/fuzz_tsan" "$P" "$SAMPLES" "$SEED" > "$L/threads.out"
		else
			FUZZ_THREADS=1 "$L/fuzz_tsan" "$P" "$SAMPLES" "$SEED" > "$L/threads.out" 2> "$L/threads.err"
		fi
		# Word-sized races (a panel reading a module's int / float / bool while process() writes it, a button setting a
		# flag process() reads) are everywhere in Rack plugins and harmless on x86 / ARM: they become WARN. A module FAILs
		# on a race that can corrupt memory: an access wider than 8 bytes, or std:: containers / strings / free involved,
		# or any other ThreadSanitizer error. Strict mode (hostile-inputs: true) fails on every race.
		awk '/^==== module /{m=$3}
			/WARNING: ThreadSanitizer: data race/{inrep=1; sev=0; next}
			/WARNING: ThreadSanitizer|ERROR: ThreadSanitizer/{bad[m]=1}
			inrep && /^  (Read|Write|Previous|Atomic)[^:]* of size [0-9]+/{acc=1; match($0,/of size [0-9]+/); if (substr($0,RSTART+8,RLENGTH-8)+0 > 8) sev=1; next}
			inrep && /^  (Location is|Mutex |Thread T|As if synchronized)/{acc=0}
			inrep && acc && /std::(vector|__cxx11::basic_string|basic_string|map|unordered_map|list|deque|shared_ptr|unique_ptr)|operator delete|[^a-z_]free[^a-z_]|realloc/{sev=1}
			inrep && /^SUMMARY: ThreadSanitizer/{if (sev) bad[m]=1; inrep=0; acc=0}
			END{for (k in bad) print k}' "$L/threads.err" | LC_ALL=C tr -cd 'A-Za-z0-9_\n-' > "$L/threads_severe.txt"
		if [ "$HOSTILE" != true ]; then
			awk -v sevlist="$(tr '\n' ' ' < "$L/threads_severe.txt")" 'BEGIN{n=split(sevlist,a," "); for (i=1;i<=n;i++) sev[a[i]]=1}
				/^FAIL [^ ]+ \(sanitizer report\)/ && !($2 in sev){print "WARN " $2 " (word-sized races only, see log)"; next} {print}' \
				"$L/threads.out" > "$L/threads.tmp" && mv "$L/threads.tmp" "$L/threads.out"
		fi
		cat "$L/threads.out"; echo "::endgroup::"
	else
		echo "::warning::threads pass skipped: the ThreadSanitizer build failed (logs: harness_tsan.log, build_tsan.log)"; THREADS="skipped"
	fi
fi

# one universe of modules (any valid slug seen in either pass); a module passes only if it passed every pass that ran
slugs() { cat "$L/headless.out" "$L/ui.out" "$L/threads.out" 2>/dev/null | awk -v want="$1" '$1 ~ want && $2 ~ /^[A-Za-z0-9_-]+$/ { print $2 }' | sort -u; }
mods=$(slugs '^(PASS|FAIL|WARN)$'); bad=$(slugs '^FAIL$')
FAILED=$(comm -12 <(printf '%s\n' "$mods") <(printf '%s\n' "$bad") | grep -c .)
PASSED=$(comm -23 <(printf '%s\n' "$mods") <(printf '%s\n' "$bad") | grep -c .)
[ "$FAILED" -eq 0 ] && finish pass || finish fail
