
Skip to main content


Chat
Cowork
















































Personal
Nick


Auto




Perfect. ✅ Issue #1 is sorted.

The default SDK in action.yml is now 2.6.6, and your fixes #1 commit closed the issue.

Next: README
Back on the repo main page:

Click README.md.
Press Ctrl+F.
Search for:


2.6.4
If it finds anything, don't change it yet. Paste the matching line(s) here and I'll tell you exactly what to change.
If it says 0/0, you're finished with the SDK-version fix.









Good. Then update that README occurrence too so the documentation matches the action.

In README.md, click the ✏️ pencil.
Change the relevant:


2.6.4
to:


2.6.6
Click Commit changes...
Use:


Update README for Rack SDK 2.6.6
Commit it to main.
If there is more than one 2.6.4 in README.md, tell me before committing and we'll check each one.






# Fuzzy Wuzzy Bear

[![Support NoiZee ToyZ](https://img.shields.io/badge/%E2%99%A5%20Support-NoiZee%20ToyZ-ff8a1e)](https://donate.stripe.com/3cIaEX3c8cro4CY5AN4sE00)

**The module fuzzer for VCV Rack** (GitHub Action; until v1.2 listed as *Module Fuzzer for VCV Rack*).

Fuzz **every module** of your VCV Rack 2 plugin on every push: the plugin is built with **clang + AddressSanitizer +
UBSan**, then each module gets thousands of random actions in its own process: knob moves (including exact
min / max / default), 0–16 channel inputs, sample-rate jumps from 11 kHz to 768 kHz and back,
reset / randomize / bypass, save + load values typed into param fields ("nan", "1e39", ...), small patches with partner modules side by side (expanders) and cables between them (and in strict mode NaN / Inf / ±1e9 V on inputs), and (optional) its **panel UI** in Rack's real window under Xvfb: the module
browser preview with no module, knob drags, scrolls, keys, right-click menus with their items, sliders and text fields, undo / redo, and teardown.

A crash, memory error, undefined behaviour, hang, or a NaN on an output while the inputs are clean fails the job. The
job summary shows a table per module and the crash details; the seed is printed, so any failure replays exactly.

## Quick start (5 minutes)

1. In your plugin's GitHub repo, create the file **`.github/workflows/fuzz.yml`** (on github.com: **Add file → Create new
   file**, type that path as the name).
2. Paste this in and commit it:

   ```yaml
   name: Fuzz
   on: [push, pull_request]
   permissions: { contents: read }
   jobs:
     fuzz:
       runs-on: ubuntu-24.04
       steps:
         - uses: actions/checkout@v4
         - uses: NoiZeeToyZ/vcv-fuzz-action@v1
   ```

3. Open the **Actions** tab of your repo. A **Fuzz** run starts on that commit and then on every push and pull request.
   A small plugin takes a few minutes; a large one (100+ modules) can take 30–60.
4. When it finishes, open the run: the **summary** at the top shows one row per module (✅ / ❌), the reason for each
   failure, the crash details (file and line), and the **seed**.
5. Fix what it found, push, and the next run checks it again. Add the badge below to your README if you like.

That works for a plugin whose `Makefile` + `plugin.json` sit at the repo root and build with the Rack SDK's `plugin.mk`.
Using git submodules? Add `with: { submodules: recursive }` to the checkout step.
Plugin in a subfolder? Add `with: { plugin-path: path/to/plugin }` to the fuzzer step.

## Reading the results

| You see | It means | What to do |
|---|---|---|
| ✅ | The module survived every action | Nothing |
| ❌ sanitizer report / crash | A memory error or undefined behaviour (file + line in the details) | Fix that line; the details show the last 40 actions before it |
| ❌ NaN out with clean inputs | An output became NaN / Inf while every input was a normal voltage | Guard the maths (division by zero, log of 0, ...) |
| ❌ timeout / no response | The module hung (an endless loop or a deadlock) | Check loops that depend on parameters or sample rate |
| ❌ C++ exception | An exception escaped `process()`, a menu or the panel | Catch it or avoid it |
| ⚠️ word-sized races | Only with `threads: true`: the panel and the audio thread share a small value without sync | Usually harmless; make it `std::atomic` if it matters |
| SKIP | The virtual screen did not start for that module | Re-run the job |
| "could not run" | The plugin did not build with clang, or an input is wrong | The summary says which; the build log is in the logs artifact |

**Replay a failure:** copy the seed from the summary and add `seed: <that number>` (and the same `samples`, if you set
it) to the fuzzer step for one run: the same seed gives exactly the same actions.
Full logs (build, sanitizer output, every pass) are in the **vcv-fuzz-logs** artifact at the bottom of the run page.

## Normal mode vs strict mode

**Normal mode** (the default) fails only on things that can hurt the people using your plugin: crashes, memory errors
(out-of-range reads and writes, use-after-free, ...), bad bool / enum values, hangs, uncaught exceptions, and NaN or Inf
coming out of a module while every input is a normal voltage. If normal mode is green, your users are safe from
everything it can test. Start here.

**Strict mode** is opt-in: `with: { hostile-inputs: true }`. On top of everything above it

- feeds **NaN, Inf and ±1e9 V** into the inputs after the first 40 % of each run (things a buggy module upstream could
  send yours), and
- counts C++ that is **technically undefined but harmless on every real compiler** as a failure: signed integer
  wrap-around, shifting negative numbers, NaN / Inf cast to int, and a member call through a null pointer that never
  touches the object. With `threads: true`, every data race fails too, not just the dangerous ones.

Most DSP code does some of these on purpose (fast fixed-point maths, lookup tables, Rack's own `approx.hpp`), and VCV's
own plugins show findings in strict mode too. So **a red strict run is a hardening to-do list, not "your plugin is
broken"**. Use it when you want to make modules bullet-proof against bad input, for example as a weekly job next to a
normal-mode job on every push:

```yaml
jobs:
  fuzz:                       # every push: must stay green
    runs-on: ubuntu-24.04
    steps:
      - uses: actions/checkout@v4
      - uses: NoiZeeToyZ/vcv-fuzz-action@v1
  strict:                     # weekly: hardening report, doesn't block anything
    if: github.event_name == 'schedule'
    runs-on: ubuntu-24.04
    continue-on-error: true
    steps:
      - uses: actions/checkout@v4
      - uses: NoiZeeToyZ/vcv-fuzz-action@v1
        with: { hostile-inputs: true, artifact-name: vcv-fuzz-logs-strict }
```

(add `schedule: [{ cron: '23 9 * * 1' }]` to the workflow's `on:` for the weekly run)

## More examples

```yaml
# deeper weekly run with a new seed, plus the timing-bug check
on:
  push:
  schedule: [{ cron: '23 9 * * 1' }]
# ...
      - uses: NoiZeeToyZ/vcv-fuzz-action@v1
        with:
          samples: 400000
          threads: true
```

```yaml
# strict: NaN / Inf inputs, every undefined-behaviour check, every race fails
      - uses: NoiZeeToyZ/vcv-fuzz-action@v1
        with: { hostile-inputs: true }
```

**Updates:** `@v1` always gets the newest 1.x release automatically. Pin an exact version (`@v1.1.0`) or a commit SHA
if you want to choose when to update.

### Badge

```markdown
[![Fuzz](https://github.com/OWNER/REPO/actions/workflows/fuzz.yml/badge.svg)](https://github.com/OWNER/REPO/actions/workflows/fuzz.yml)
```

### Inputs

| Input | Default | What it does |
|---|---|---|
| `plugin-path` | `.` | Folder with the plugin `Makefile` and `plugin.json` (inside the workspace) |
| `rack-sdk-version` | `2.6.4` | Rack SDK (Linux x64) to build and fuzz against |
| `samples` | `100000` | Audio samples per module per pass (more = deeper and slower) |
| `seed` | random | Fixed seed; use the one from a failed run to replay it |
| `ui` | `true` | Also fuzz each module's panel, menus and browser preview |
| `hostile-inputs` | `false` | Strict mode: NaN / Inf / ±1e9 V into inputs after the first 40 % of each run, and integer wrap-around, negative shifts, NaN/Inf-to-int casts and harmless member calls through null pointers count as failures (most plugins, VCV's own included, do these somewhere, so expect findings; see *Normal mode vs strict mode*) |
| `patch` | `true` | After the solo run, put each module in small patches run by Rack's real engine: partners from the same plugin left and right (so expanders connect), real cables between them and back into itself, partners moved / removed / re-added, patch cleared and rebuilt, state pasted, sample rate 8–768 kHz, engine thread count 1–4, and soak runs (seconds of audio with clocks on free inputs) |
| `threads` | `false` | Also run a ThreadSanitizer pass: Rack's audio thread and UI thread at once (knob changes, save, load, reset, drawing, mouse) to find timing bugs. A race that can corrupt memory (std:: containers / strings, frees, accesses wider than 8 bytes) fails; word-sized races (a panel reading a float process() writes) show as ⚠️ warnings; strict mode fails on every race |
| `timeout` | `600` | Seconds per module per pass before it counts as a hang |
| `ubsan-suppressions` | – | Your own UBSan suppressions file (added to the action's, which already skips the Rack SDK's `dsp/approx.hpp`) |
| `upload-logs` | `true` | Upload full logs as the `vcv-fuzz-logs` artifact |
| `artifact-name` | `vcv-fuzz-logs` | Artifact name (make it unique per matrix job) |

Outputs: `result` (`pass` / `fail` / `error`), `passed`, `failed`, `seed`.

### Replaying a failure locally (Linux)

The summary prints the seed. Re-run the action with `seed: <that number>` and the same `samples`, or locally with the
harness from this repo: `fuzz <plugin dir> <samples> <seed> <module slug>` (add `FUZZ_UI=1` under `xvfb-run` for the
UI pass). The last 40 actions before a crash are in the log.

## Requirements and limits

- **Linux x64 runners only**: `ubuntu-24.04` (recommended), `ubuntu-26.04` (= `ubuntu-latest` since Nov 2026) or `ubuntu-22.04` (retiring April 2027). macOS / Windows jobs stop with a clear error; the
  sanitizer build of your Linux plugin finds the same memory bugs that crash it on every platform.
- The plugin must build with clang on Linux using the Rack SDK's `plugin.mk` (most do). The action passes the sanitizer
  flags through Rack's `EXTRA_FLAGS` / `EXTRA_LDFLAGS` and drops `-static-libstdc++` / `-static-libgcc` from its own SDK
  copy (one shared sanitizer runtime).
- Not checked by default (strict mode turns them on): signed integer wrap-around, left shifts of negative values, NaN/Inf-to-int casts and member calls through a null pointer that never touch the object, which real code does on purpose or harmlessly all over. Memory errors, out-of-range indexes, real null-pointer reads and writes (they crash), bad bool/enum values and NaN outputs are always checked. Rack's audio drivers and real MIDI devices are not exercised (the computer-keyboard and gamepad MIDI drivers are registered, as in Rack), and in the normal passes the audio thread and UI run on one thread (turn on `threads: true` for a ThreadSanitizer pass that runs them at once), so without it true data races
  between them are not found.

## Security

This action **builds and runs the code in the checked-out repository** (your `Makefile` and your compiled plugin).
Child processes and sanitizers contain crashes, not attacks: treat that code as untrusted.

- It needs **no secrets**. Use `permissions: contents: read` and never pass secrets or a write token to the job.
- Pull requests from forks: use the `pull_request` event. **Never** run it in a `pull_request_target` workflow that
  checks out the pull request's code.
- Use GitHub-hosted (throw-away) runners. Do not run untrusted pull requests on a persistent self-hosted runner.
- Downloads from vcvrack.com are checked against pinned SHA-256 sums (Rack 2.6.4); the action's own dependency
  (`actions/upload-artifact`) is pinned to a commit SHA.
- For the strongest pinning, use this action by full commit SHA instead of `@v1`.

## Licence

GPL-3.0-or-later (see `LICENSE`), because the harness links VCV Rack's `libRack.so`, which is GPL-3.0-or-later.
Using the action in CI places **no licence obligation on your plugin**: the action runs as a separate tool on the CI
machine and nothing from it is built into or shipped with your plugin. (Your plugin's own licence situation with VCV
Rack is unchanged.) Not legal advice.

VCV and VCV Rack are trademarks of VCV; this project is not affiliated with or endorsed by VCV.

Made by [NoiZee ToyZ](https://github.com/NoiZeeToyZ). Found a module the fuzzer handles wrongly? Open an issue.




Yep. In what you pasted, there are 2 remaining 2.6.4 references that should be updated.

1. Inputs table
Change:





to:





2. Security section
You currently have:





Don't blindly change this one yet. That statement refers specifically to the SHA-256 hashes used by the action. We need to make sure the repo actually contains a pinned hash for Rack 2.6.6 before claiming that.

So for now:

Change only the Inputs table from 2.6.4 → 2.6.6.
Leave the SHA-256 sentence alone.
Don't commit yet.
Then we'll check run.sh for the 2.6.6 checksum and fix that security line correctly.







Yes. Since you want a full paste-ready README, I corrected the documentation default to 2.6.6. I also fixed the mangled HTML that appeared inside the two Markdown badge/link lines in what you pasted.

I have not changed the security checksum claim to 2.6.6 because we haven't verified that run.sh actually contains the pinned 2.6.6 SHA-256 yet. I've made that sentence version-neutral for now so the README doesn't make an unsupported claim.

Replace the entire README.md with this:




# Fuzzy Wuzzy Bear
 
[![Support NoiZee ToyZ](https://img.shields.io/badge/%E2%99%A5%20Support-NoiZee%20ToyZ-ff8a1e)](https://donate.stripe.com/3cIaEX3c8cro4CY5AN4sE00)
 
**The module fuzzer for VCV Rack** (GitHub Action; until v1.2 listed as *Module Fuzzer for VCV Rack*).
 
Fuzz **every module** of your VCV Rack 2 plugin on every push: the plugin is built with **clang + AddressSanitizer +
UBSan**, then each module gets thousands of random actions in its own process: knob moves (including exact
min / max / default), 0–16 channel inputs, sample-rate jumps from 11 kHz to 768 kHz and back,
reset / randomize / bypass, save + load values typed into param fields ("nan", "1e39", ...), small patches with partner modules side by side (expanders) and cables between them (and in strict mode NaN / Inf / ±1e9 V on inputs), and (optional) its **panel UI** in Rack's real window under Xvfb: the module
browser preview with no module, knob drags, scrolls, keys, right-click menus with their items, sliders and text fields, undo / redo, and teardown.
 
A crash, memory error, undefined behaviour, hang, or a NaN on an output while the inputs are clean fails the job. The
job summary shows a table per module and the crash details; the seed is printed, so any failure replays exactly.
 
## Quick start (5 minutes)
 
1. In your plugin's GitHub repo, create the file **`.github/workflows/fuzz.yml`** (on github.com: **Add file → Create new
   file**, type that path as the name).
2. Paste this in and commit it:
 
   ```yaml
   name: Fuzz
   on: [push, pull_request]
   permissions: { contents: read }
   jobs:
     fuzz:
       runs-on: ubuntu-24.04
       steps:
         - uses: actions/checkout@v4
         - uses: NoiZeeToyZ/vcv-fuzz-action@v1
   ```
 
3. Open the **Actions** tab of your repo. A **Fuzz** run starts on that commit and then on every push and pull request.
   A small plugin takes a few minutes; a large one (100+ modules) can take 30–60.
4. When it finishes, open the run: the **summary** at the top shows one row per module (✅ / ❌), the reason for each
   failure, the crash details (file and line), and the **seed**.
5. Fix what it found, push, and the next run checks it again. Add the badge below to your README if you like.
 
That works for a plugin whose `Makefile` + `plugin.json` sit at the repo root and build with the Rack SDK's `plugin.mk`.
Using git submodules? Add `with: { submodules: recursive }` to the checkout step.
Plugin in a subfolder? Add `with: { plugin-path: path/to/plugin }` to the fuzzer step.
 
## Reading the results
 
| You see | It means | What to do |
|---|---|---|
| ✅ | The module survived every action | Nothing |
| ❌ sanitizer report / crash | A memory error or undefined behaviour (file + line in the details) | Fix that line; the details show the last 40 actions before it |
| ❌ NaN out with clean inputs | An output became NaN / Inf while every input was a normal voltage | Guard the maths (division by zero, log of 0, ...) |
| ❌ timeout / no response | The module hung (an endless loop or a deadlock) | Check loops that depend on parameters or sample rate |
| ❌ C++ exception | An exception escaped `process()`, a menu or the panel | Catch it or avoid it |
| ⚠️ word-sized races | Only with `threads: true`: the panel and the audio thread share a small value without sync | Usually harmless; make it `std::atomic` if it matters |
| SKIP | The virtual screen did not start for that module | Re-run the job |
| "could not run" | The plugin did not build with clang, or an input is wrong | The summary says which; the build log is in the logs artifact |
 
**Replay a failure:** copy the seed from the summary and add `seed: <that number>` (and the same `samples`, if you set
it) to the fuzzer step for one run: the same seed gives exactly the same actions.
Full logs (build, sanitizer output, every pass) are in the **vcv-fuzz-logs** artifact at the bottom of the run page.
 
## Normal mode vs strict mode
 
**Normal mode** (the default) fails only on things that can hurt the people using your plugin: crashes, memory errors
(out-of-range reads and writes, use-after-free, ...), bad bool / enum values, hangs, uncaught exceptions, and NaN or Inf
coming out of a module while every input is a normal voltage. If normal mode is green, your users are safe from
everything it can test. Start here.
 
**Strict mode** is opt-in: `with: { hostile-inputs: true }`. On top of everything above it
 
- feeds **NaN, Inf and ±1e9 V** into the inputs after the first 40 % of each run (things a buggy module upstream could
  send yours), and
- counts C++ that is **technically undefined but harmless on every real compiler** as a failure: signed integer
  wrap-around, shifting negative numbers, NaN / Inf cast to int, and a member call through a null pointer that never
  touches the object. With `threads: true`, every data race fails too, not just the dangerous ones.
 
Most DSP code does some of these on purpose (fast fixed-point maths, lookup tables, Rack's own `approx.hpp`), and VCV's
own plugins show findings in strict mode too. So **a red strict run is a hardening to-do list, not "your plugin is
broken"**. Use it when you want to make modules bullet-proof against bad input, for example as a weekly job next to a
normal-mode job on every push:
 
```yaml
jobs:
  fuzz:                       # every push: must stay green
    runs-on: ubuntu-24.04
    steps:
      - uses: actions/checkout@v4
      - uses: NoiZeeToyZ/vcv-fuzz-action@v1
  strict:                     # weekly: hardening report, doesn't block anything
    if: github.event_name == 'schedule'
    runs-on: ubuntu-24.04
    continue-on-error: true
    steps:
      - uses: actions/checkout@v4
      - uses: NoiZeeToyZ/vcv-fuzz-action@v1
        with: { hostile-inputs: true, artifact-name: vcv-fuzz-logs-strict }
```
 
(add `schedule: [{ cron: '23 9 * * 1' }]` to the workflow's `on:` for the weekly run)
 
## More examples
 
```yaml
# deeper weekly run with a new seed, plus the timing-bug check
on:
  push:
  schedule: [{ cron: '23 9 * * 1' }]
# ...
      - uses: NoiZeeToyZ/vcv-fuzz-action@v1
        with:
          samples: 400000
          threads: true
```
 
```yaml
# strict: NaN / Inf inputs, every undefined-behaviour check, every race fails
      - uses: NoiZeeToyZ/vcv-fuzz-action@v1
        with: { hostile-inputs: true }
```
 
**Updates:** `@v1` always gets the newest 1.x release automatically. Pin an exact version (`@v1.1.0`) or a commit SHA
if you want to choose when to update.
 
### Badge
 
```markdown
[![Fuzz](https://github.com/OWNER/REPO/actions/workflows/fuzz.yml/badge.svg)](https://github.com/OWNER/REPO/actions/workflows/fuzz.yml)
```
 
### Inputs
 
| Input | Default | What it does |
|---|---|---|
| `plugin-path` | `.` | Folder with the plugin `Makefile` and `plugin.json` (inside the workspace) |
| `rack-sdk-version` | `2.6.6` | Rack SDK (Linux x64) to build and fuzz against |
| `samples` | `100000` | Audio samples per module per pass (more = deeper and slower) |
| `seed` | random | Fixed seed; use the one from a failed run to replay it |
| `ui` | `true` | Also fuzz each module's panel, menus and browser preview |
| `hostile-inputs` | `false` | Strict mode: NaN / Inf / ±1e9 V into inputs after the first 40 % of each run, and integer wrap-around, negative shifts, NaN/Inf-to-int casts and harmless member calls through null pointers count as failures (most plugins, VCV's own included, do these somewhere, so expect findings; see *Normal mode vs strict mode*) |
| `patch` | `true` | After the solo run, put each module in small patches run by Rack's real engine: partners from the same plugin left and right (so expanders connect), real cables between them and back into itself, partners moved / removed / re-added, patch cleared and rebuilt, state pasted, sample rate 8–768 kHz, engine thread count 1–4, and soak runs (seconds of audio with clocks on free inputs) |
| `threads` | `false` | Also run a ThreadSanitizer pass: Rack's audio thread and UI thread at once (knob changes, save, load, reset, drawing, mouse) to find timing bugs. A race that can corrupt memory (std:: containers / strings, frees, accesses wider than 8 bytes) fails; word-sized races (a panel reading a float process() writes) show as ⚠️ warnings; strict mode fails on every race |
| `timeout` | `600` | Seconds per module per pass before it counts as a hang |
| `ubsan-suppressions` | – | Your own UBSan suppressions file (added to the action's, which already skips the Rack SDK's `dsp/approx.hpp`) |
| `upload-logs` | `true` | Upload full logs as the `vcv-fuzz-logs` artifact |
| `artifact-name` | `vcv-fuzz-logs` | Artifact name (make it unique per matrix job) |
 
Outputs: `result` (`pass` / `fail` / `error`), `passed`, `failed`, `seed`.
 
### Replaying a failure locally (Linux)
 
The summary prints the seed. Re-run the action with `seed: <that number>` and the same `samples`, or locally with the
harness from this repo: `fuzz <plugin dir> <samples> <seed> <module slug>` (add `FUZZ_UI=1` under `xvfb-run` for the
UI pass). The last 40 actions before a crash are in the log.
 
## Requirements and limits
 
- **Linux x64 runners only**: `ubuntu-24.04` (recommended), `ubuntu-26.04` (= `ubuntu-latest` since Nov 2026) or `ubuntu-22.04` (retiring April 2027). macOS / Windows jobs stop with a clear error; the
  sanitizer build of your Linux plugin finds the same memory bugs that crash it on every platform.
- The plugin must build with clang on Linux using the Rack SDK's `plugin.mk` (most do). The action passes the sanitizer
  flags through Rack's `EXTRA_FLAGS` / `EXTRA_LDFLAGS` and drops `-static-libstdc++` / `-static-libgcc` from its own SDK
  copy (one shared sanitizer runtime).
- Not checked by default (strict mode turns them on): signed integer wrap-around, left shifts of negative values, NaN/Inf-to-int casts and member calls through a null pointer that never touch the object, which real code does on purpose or harmlessly all over. Memory errors, out-of-range indexes, real null-pointer reads and writes (they crash), bad bool/enum values and NaN outputs are always checked. Rack's audio drivers and real MIDI devices are not exercised (the computer-keyboard and gamepad MIDI drivers are registered, as in Rack), and in the normal passes the audio thread and UI run on one thread (turn on `threads: true` for a ThreadSanitizer pass that runs them at once), so without it true data races
  between them are not found.
 
## Security
 
This action **builds and runs the code in the checked-out repository** (your `Makefile` and your compiled plugin).
Child processes and sanitizers contain crashes, not attacks: treat that code as untrusted.
 
- It needs **no secrets**. Use `permissions: contents: read` and never pass secrets or a write token to the job.
- Pull requests from forks: use the `pull_request` event. **Never** run it in a `pull_request_target` workflow that
  checks out the pull request's code.
- Use GitHub-hosted (throw-


Message Copilot




Copilot is an AI and may make mistakes.
