// vcv-fuzz-action: VCV Rack 2 module fuzzer harness. Copyright (C) 2026 Nicholas Kollmann (NoiZee ToyZ).
// SPDX-License-Identifier: GPL-3.0-or-later
// This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
// License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later
// version. It links VCV Rack's libRack.so (GPL-3.0-or-later). See LICENSE.
//
// Every module of a plugin, built with AddressSanitizer + UBSan, gets thousands of random actions with no audio device.
// Each module runs in its own child process (with a time limit), so one crash or hang does not stop the rest.
//
//   fuzz <plugin folder (plugin.so + plugin.json + res/)> [samples per module = 200000] [seed = random] [only slug]
//
// Per module:
//   phase 1 (first 40 %): clean inputs (finite +-12 V, 0, -0, tiny values, gates / clocks); any NaN / Inf on an output
//            here is a FAIL ("NaN out with clean inputs": a silent bug ASan can't see)
//   phase 2: hostile inputs too (NaN, +-Inf, +-1e9); FUZZ_HOSTILE=0 keeps inputs clean the whole run
//   actions every 32-544 samples: knobs / switches (random, and 20 % exact min / max / default), 0-16 channels on inputs
//   (with onPortChange like a real cable), sample-rate jumps up AND down 11.025k .. 768k, reset, randomize, bypass on /
//   off, save -> load, load of an empty "data" object (an old / foreign patch).
// The seed is printed: `fuzz <folder> <samples> <seed> <slug>` replays one module exactly; a crash also prints the last
// 40 actions. Output: "PASS <slug>" / "FAIL <slug> (...)" per module, a summary, exit 1 on any FAIL.
// UI mode (FUZZ_UI=1, needs an X display: xvfb-run, and FUZZ_RACK_SYSTEM = a Rack install's folder with res/): each
// module's panel with NO module first (the module browser preview), then its real panel (ModuleWidget) in Rack's own
// window and scene, drawn every 256 samples, with mouse / keyboard sent through Rack's event system: hovers, knob drags,
// scrolls, double-clicks, keys, right-click menus and clicks on their items, then Rack's teardown. File / message
// dialogs are stubbed out below so nothing waits for a person. If a menu deletes the module (Rack's own "Delete"), its
// run ends there as a PASS.
// Built and run by run.sh (the GitHub Action); history: NoiZee ToyZ SynTHBloK tools/fuzz (Nov 2026).
#include <rack.hpp>
#include <patch.hpp>   // patch::Manager (rack.hpp only declares it)
#include <history.hpp>
#include <osdialog.h>
#if defined(__has_include)
#if __has_include(<keyboard.hpp>)
#include <keyboard.hpp>   // Rack's computer-keyboard MIDI driver: the app always has it, modules expect a non-null driver
#define NZ_HAVE_KEYBOARD 1
#endif
#if __has_include(<gamepad.hpp>)
#include <gamepad.hpp>
#define NZ_HAVE_GAMEPAD 1
#endif
#endif
#include <exception>
#include <dlfcn.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>
#include <algorithm>
#include <set>
#include <atomic>
#include <chrono>
#include <thread>
#include <pthread.h>
#if defined(__has_include)
#if __has_include(<sanitizer/common_interface_defs.h>)
#include <sanitizer/common_interface_defs.h>
#define NZ_HAVE_SAN 1
#endif
#endif

using namespace rack;

// UI mode: no dialog may wait for a person. Defined in the executable (linked -rdynamic), so plugin calls bind here.
extern "C" {
int osdialog_message(osdialog_message_level, osdialog_message_buttons, const char*) { return 0; }
char* osdialog_prompt(osdialog_message_level, const char*, const char*) { return NULL; }
char* osdialog_file(osdialog_file_action, const char*, const char*, osdialog_filters*) { return NULL; }
int osdialog_color_picker(osdialog_color*, int) { return 0; }
}
static bool gUi = false;
static bool gHostile = true;   // FUZZ_HOSTILE=0: clean inputs the whole run (no NaN / Inf / 1e9 on inputs)
static std::set<std::string> gPatchExclude;   // modules that failed alone: never used as partners
static bool gPatch = true;   // FUZZ_PATCH=0: no patch pass (module with partners, expanders, cables)

static const float RATES[] = {11025.f, 22050.f, 44100.f, 48000.f, 88200.f, 96000.f, 192000.f, 384000.f, 768000.f};
static const int NRATES = sizeof(RATES) / sizeof(RATES[0]);

static bool gThreads = false;   // FUZZ_THREADS=1: audio thread + UI thread at once (built with ThreadSanitizer)
// the last actions, printed if the module dies (signal / sanitizer)
static char gLast[40][120];
static int gLastN = 0;
static const char* gSlug = "?";
static void note(const char* fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(gLast[gLastN % 40], sizeof(gLast[0]), fmt, ap);
	va_end(ap);
	// threads mode: also log every action as it happens; a deadlocked child can't print its last actions when killed
	if (gThreads) { fprintf(stderr, "  . %s\n", gLast[gLastN % 40]); fflush(stderr); }
	gLastN++;
}
static void dumpLast() {
	fprintf(stderr, "---- %s: last actions (oldest first) ----\n", gSlug);
	int start = gLastN > 40 ? gLastN - 40 : 0;
	for (int i = start; i < gLastN; i++) fprintf(stderr, "  %s\n", gLast[i % 40]);
	fflush(stderr);
}
static void onTerminate() {   // an exception nobody caught (e.g. thrown in a destructor or a draw callback): say which
	if (std::exception_ptr e = std::current_exception()) {
		try { std::rethrow_exception(e); }
		catch (std::exception& x) { fprintf(stderr, "C++ exception (uncaught): %s\n", x.what()); }
		catch (...) { fprintf(stderr, "C++ exception (uncaught, not std::exception)\n"); }
	}
	dumpLast();
	abort();
}
static void onDeath(int sig) {
	if (sig == SIGALRM) fprintf(stderr, "TIMEOUT (a hang, e.g. a while loop that never ends)\n");
	dumpLast();
	signal(sig, SIG_DFL);
	raise(sig);
}

struct Fuzz {
	std::mt19937_64 rng;
	bool hostile = false;
	explicit Fuzz(uint64_t seed) : rng(seed) {}
	double uni() { return std::uniform_real_distribution<double>(0.0, 1.0)(rng); }
	int pick(int n) { return n <= 0 ? 0 : (int) (rng() % (uint64_t) n); }
	float volt() {
		double r = uni();
		if (hostile) {
			if (r < 0.004) return NAN;
			if (r < 0.008) return (uni() < 0.5 ? 1.f : -1.f) * INFINITY;
			if (r < 0.012) return (uni() < 0.5 ? 1e9f : -1e9f);
		}
		if (r < 0.03) return 0.f;
		if (r < 0.04) return -0.f;
		if (r < 0.05) return 1e-40f;   // subnormal
		if (r < 0.10) return (uni() < 0.5 ? 10.f : -10.f);
		return (float) (uni() * 24.0 - 12.0);
	}
};

// one input's behaviour until the next action: still, noise, or a gate / clock pulse train
struct InputPlan { int ch = 0; int mode = 0; float level = 0.f; int period = 1000; };

template <class T> static void collect(widget::Widget* w, std::vector<T*>& out) {   // every T inside w
	if (T* t = dynamic_cast<T*>(w)) out.push_back(t);
	for (widget::Widget* c : w->children) collect(c, out);
}

struct UiFuzz {
	app::ModuleWidget* mw = NULL;
	int64_t id = -1;
	math::Vec mouse;
	int dragLeft = 0, menuClicks = 0;
	bool noMenus = false;   // threads mode: no right-click menus
	math::Vec point(Fuzz& f) {   // a random point on the panel, in scene (root) coordinates
		math::Vec local(f.uni() * mw->box.size.x, f.uni() * mw->box.size.y);
		return mw->getRelativeOffset(local, APP->scene);
	}
	ui::Menu* menu() {   // the newest open menu, if any
		ui::Menu* found = NULL;
		for (widget::Widget* c : APP->scene->children)
			if (ui::MenuOverlay* o = dynamic_cast<ui::MenuOverlay*>(c))
				for (widget::Widget* mc : o->children)
					if (ui::Menu* mn = dynamic_cast<ui::Menu*>(mc)) found = mn;
		return found;
	}
	void closeMenus() {   // remove every open menu (overlay, or a bare Menu some plugins add) from the scene now
		std::vector<widget::Widget*> open;
		for (widget::Widget* c : APP->scene->children)
			if (dynamic_cast<ui::MenuOverlay*>(c) || dynamic_cast<ui::Menu*>(c)) open.push_back(c);
		menuClicks = 0;
		// end every interaction through EventState's own setters (drag end, leave: widgets free their own tooltips) rather
		// than a synthetic mouse-up that could click something (Gemini review, Nov 29 2026)
		APP->event->setDraggedWidget(NULL, 0);
		APP->event->setDragHoveredWidget(NULL);
		APP->event->setSelectedWidget(NULL);
		APP->event->setHoveredWidget(NULL);
		dragLeft = 0;
		for (widget::Widget* c : open) { APP->scene->removeChild(c); delete c; }   // ~Widget finalizes EventState pointers
		if (!open.empty()) note("UI closed %d open menu(s) before teardown", (int) open.size());
	}
	void click(math::Vec p, int button) {
		APP->event->handleHover(p, p.minus(mouse)); mouse = p;
		APP->event->handleButton(p, button, GLFW_PRESS, 0);
		APP->event->handleButton(p, button, GLFW_RELEASE, 0);
	}
	// one random action; false = the module was deleted (by a menu), stop its UI run
	bool act(Fuzz& f, int64_t frame) {
		if (dragLeft > 0) {
			math::Vec d((float) (f.uni() * 40 - 20), (float) (f.uni() * 40 - 20));
			APP->event->handleHover(mouse.plus(d), d); mouse = mouse.plus(d);
			if (--dragLeft == 0) APP->event->handleButton(mouse, GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
			return true;
		}
		if (menuClicks > 0) {
			menuClicks--;
			ui::Menu* mn = menu();
			if (!mn) { menuClicks = 0; return true; }
			// sliders and text fields inside the menu: drag the slider / type into the field + Enter, like a user
			std::vector<ui::Slider*> sliders; std::vector<ui::TextField*> fields;
			collect(mn, sliders); collect(mn, fields);
			if ((!sliders.empty() || !fields.empty()) && f.pick(100) < 60) {
				bool useSlider = !sliders.empty() && (fields.empty() || f.pick(2));
				widget::Widget* w = useSlider ? (widget::Widget*) sliders[f.pick((int) sliders.size())] : (widget::Widget*) fields[f.pick((int) fields.size())];
				math::Vec c = w->getRelativeOffset(w->box.size.div(2), APP->scene);
				if (useSlider) {
					note("frame %lld UI menu slider drag", (long long) frame);
					APP->event->handleHover(c, c.minus(mouse)); mouse = c;
					APP->event->handleButton(c, GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
					for (int k = 0; k < 3; k++) { math::Vec d((float) (f.uni() * 400 - 200), 0.f); APP->event->handleHover(mouse.plus(d), d); mouse = mouse.plus(d); }
					APP->event->handleButton(mouse, GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
				}
				else {
					static const char* typed[] = {"0", "-1", "1e39", "nan", "inf", "abc", "", "99999999", "-0.0001", "  ", "%s%n", "../../x"};
					std::string t = f.pick(4) ? typed[f.pick(12)] : std::string();
					if (t.empty()) for (int k = f.pick(48); k > 0; k--) t += (char) (32 + f.pick(95));
					note("frame %lld UI menu text field: \"%.40s\"", (long long) frame, t.c_str());
					click(c, GLFW_MOUSE_BUTTON_LEFT);
					if (f.pick(2)) APP->event->handleKey(c, GLFW_KEY_A, 0, GLFW_PRESS, RACK_MOD_CTRL);   // select all, then overwrite
					for (char ch : t) APP->event->handleText(c, (int) (unsigned char) ch);
					APP->event->handleKey(c, GLFW_KEY_ENTER, 0, GLFW_PRESS, 0);
					APP->event->handleKey(c, GLFW_KEY_ENTER, 0, GLFW_RELEASE, 0);
				}
				return APP->scene->rack->getModule(id) != NULL;
			}
			math::Vec p = mn->getRelativeOffset(math::Vec(f.uni() * mn->box.size.x, f.uni() * mn->box.size.y), APP->scene);
			note("frame %lld UI menu click at %.0f,%.0f", (long long) frame, p.x, p.y);
			click(p, GLFW_MOUSE_BUTTON_LEFT);
			return APP->scene->rack->getModule(id) != NULL;
		}
		math::Vec p = point(f);
		int r = f.pick(100);
		if (r < 30) { APP->event->handleHover(p, p.minus(mouse)); mouse = p; }
		else if (r < 50) {
			note("frame %lld UI drag from %.0f,%.0f", (long long) frame, p.x, p.y);
			APP->event->handleHover(p, p.minus(mouse)); mouse = p;
			APP->event->handleButton(p, GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
			dragLeft = 1 + f.pick(8);
		}
		else if (r < 60 && noMenus) { APP->event->handleHover(p, p.minus(mouse)); mouse = p; }
		else if (r < 60) {
			note("frame %lld UI right-click at %.0f,%.0f", (long long) frame, p.x, p.y);
			click(p, GLFW_MOUSE_BUTTON_RIGHT);
			menuClicks = 1 + f.pick(3);
		}
		else if (r < 70) {
			APP->event->handleHover(p, p.minus(mouse)); mouse = p;
			APP->event->handleScroll(p, math::Vec(0.f, (float) (f.pick(11) - 5)));
		}
		else if (r < 78) { note("frame %lld UI double-click at %.0f,%.0f", (long long) frame, p.x, p.y); click(p, GLFW_MOUSE_BUTTON_LEFT); click(p, GLFW_MOUSE_BUTTON_LEFT); }
		else if (r < 81 && !noMenus) {   // undo / redo through Rack's history (knob moves, menu changes, presets...)
			bool undo = f.pick(3) != 0;
			if (undo && APP->history->canUndo()) { note("frame %lld UI undo", (long long) frame); APP->history->undo(); }
			else if (!undo && APP->history->canRedo()) { note("frame %lld UI redo", (long long) frame); APP->history->redo(); }
		}
		else if (r < 88) {   // plain keys only: no Delete / Backspace / Ctrl shortcuts (those are Rack's, not the module's)
			static const int keys[] = {GLFW_KEY_A, GLFW_KEY_C, GLFW_KEY_E, GLFW_KEY_R, GLFW_KEY_S, GLFW_KEY_1, GLFW_KEY_5, GLFW_KEY_SPACE,
			                           GLFW_KEY_ENTER, GLFW_KEY_UP, GLFW_KEY_DOWN, GLFW_KEY_LEFT, GLFW_KEY_RIGHT, GLFW_KEY_TAB};
			int k = keys[f.pick((int) (sizeof(keys) / sizeof(keys[0])))];
			APP->event->handleHover(p, p.minus(mouse)); mouse = p;
			APP->event->handleKey(p, k, 0, GLFW_PRESS, 0);
			APP->event->handleKey(p, k, 0, GLFW_RELEASE, 0);
		}
		else { APP->event->handleKey(mouse, GLFW_KEY_ESCAPE, 0, GLFW_PRESS, 0); APP->event->handleKey(mouse, GLFW_KEY_ESCAPE, 0, GLFW_RELEASE, 0); }
		return APP->scene->rack->getModule(id) != NULL;
	}
};

static void uiSetup() {   // as Rack's standalone does (window::init / Scene / Window are Rack internals: clang allows them)
	ui::init();
	// the X server under xvfb-run can refuse one connection now and then ("Could not initialize GLFW", wide test Nov 29
	// 2026): try a few times; still nothing = exit 6, reported as SKIP (the display's fault, not the plugin's)
	for (int k = 0; ; k++) {
		try { window::init(); break; }
		catch (std::exception& e) {
			fprintf(stderr, "UI setup try %d: %s\n", k + 1, e.what());
			if (k >= 3) _exit(6);
			usleep(700000);
		}
	}
	APP->history = new history::State;
	APP->event = new widget::EventState;
	APP->scene = new app::Scene;
	APP->event->rootWidget = APP->scene;
	APP->window = new window::Window;
	settings::frameRateLimit = 0.f;   // no frame pacing / vsync: frames as fast as the CPU draws them (Copilot)
	settings::allowCursorLock = false;   // knob drags would lock / warp the cursor (Gemini)
	settings::autosaveInterval = 0.f;
	glfwMakeContextCurrent(APP->window->win);
	glfwSwapInterval(0);
}

static int fuzzOne(plugin::Model* model, int64_t samples, uint64_t seed) {
	gSlug = model->slug.c_str();
	Fuzz f(seed);
	float sr = RATES[f.pick(NRATES)];   // some runs start at 768k and drop later (buffers sized high, then shrunk)
	engine::Module* m = model->createModule();
	note("create at %.0f Hz", sr);
	APP->engine->addModule(m);   // onAdd + onSampleRateChange (engine rate)
	{
		engine::Module::SampleRateChangeEvent e;
		e.sampleRate = sr;
		e.sampleTime = 1.f / sr;
		m->onSampleRateChange(e);
	}
	UiFuzz ui;
	if (gUi) {
		// the module browser's preview: the panel with NO module behind it (widgets must check module != NULL) (Gemini)
		note("UI browser preview (no module)");
		// on the scene, not in the rack: the rack expects every panel in it to have a module (RackWidget::updateExpanders
		// crashed on run #14); Rack's browser draws previews outside the rack too
		app::ModuleWidget* prev = model->createModuleWidget(NULL);
		APP->scene->addChild(prev);
		for (int k = 0; k < 3; k++) APP->window->step();
		APP->scene->removeChild(prev);
		delete prev;
		ui.mw = model->createModuleWidget(m);
		APP->scene->rack->addModule(ui.mw);
		ui.id = m->id;
		APP->window->step();   // scene size first, then bring the module into view (not under the menu bar)
		APP->scene->rackScroll->zoomToModules();
		APP->window->step();
		note("UI panel %.0f x %.0f px", ui.mw->box.size.x, ui.mw->box.size.y);
	}
	std::vector<InputPlan> plan(m->inputs.size());
	int64_t nextAction = 0, cleanEnd = samples * 4 / 10;
	for (int64_t frame = 0; frame < samples; frame++) {
		f.hostile = gHostile && frame >= cleanEnd;
		if (frame >= nextAction) {
			nextAction = frame + 32 + f.pick(512);
			int what = f.pick(100);
			if (what < 38 && !m->params.empty()) {   // knobs / switches
				int n = 1 + f.pick(4);
				for (int k = 0; k < n; k++) {
					int i = f.pick((int) m->params.size());
					engine::ParamQuantity* pq = m->getParamQuantity(i);
					float lo = pq ? pq->minValue : 0.f, hi = pq ? pq->maxValue : 1.f, def = pq ? pq->defaultValue : 0.f;
					float v = (float) (lo + (hi - lo) * f.uni());
					if (pq && pq->snapEnabled) v = std::round(v);
					int e = f.pick(10);
					if (e == 0) v = lo;
					else if (e == 1) v = hi;
					else if (e == 2 && f.pick(2)) v = def;
					else if (e == 3 && pq && f.pick(3) == 0) {   // a value typed into the param's text field, odd ones too
						static const char* typed[] = {"nan", "inf", "-inf", "1e39", "-1e39", "abc", "", "0", "-0", "99999999"};
						const char* t = typed[f.pick(10)];
						note("frame %lld param %d typed \"%s\"", (long long) frame, i, t);
						pq->setDisplayValueString(t);
						continue;
					}
					m->params[i].setValue(v);
					note("frame %lld param %d = %g", (long long) frame, i, v);
				}
			}
			else if (what < 72 && !m->inputs.empty()) {   // cables
				int i = f.pick((int) m->inputs.size());
				InputPlan& p = plan[i];
				int r = f.pick(12), was = p.ch;
				p.ch = r < 2 ? 0 : (r < 4 ? 16 : (r == 4 ? 9 : (r == 5 ? 1 : f.pick(17))));
				p.mode = f.pick(3);
				p.level = f.volt();
				p.period = 1 + f.pick(4000);
				m->inputs[i].setChannels(p.ch);
				if ((was == 0) != (p.ch == 0)) {
					engine::Module::PortChangeEvent e;
					e.connecting = p.ch > 0;
					e.type = engine::Port::INPUT;
					e.portId = i;
					m->onPortChange(e);
				}
				note("frame %lld input %d: %d ch, mode %d, level %g, period %d", (long long) frame, i, p.ch, p.mode, p.level, p.period);
			}
			else if (what < 84) {   // sample rate jump, up or down
				sr = RATES[f.pick(NRATES)];
				engine::Module::SampleRateChangeEvent e;
				e.sampleRate = sr;
				e.sampleTime = 1.f / sr;
				note("frame %lld sample rate %.0f", (long long) frame, sr);
				m->onSampleRateChange(e);
			}
			else if (what < 88) { note("frame %lld reset", (long long) frame); APP->engine->resetModule(m); }
			else if (what < 92) { note("frame %lld randomize", (long long) frame); APP->engine->randomizeModule(m); }
			else if (what < 95) {
				bool b = !m->isBypassed();
				note("frame %lld bypass %d", (long long) frame, (int) b);
				APP->engine->bypassModule(m, b);
			}
			else if (what < 99) {   // save + load (what Rack does on save, undo, duplicate)
				note("frame %lld save + load", (long long) frame);
				APP->engine->prepareSaveModule(m);
				json_t* j = APP->engine->moduleToJson(m);
				APP->engine->moduleFromJson(m, j);
				json_decref(j);
			}
			else {   // load with an empty "data" object (an old or foreign patch)
				note("frame %lld load with empty data", (long long) frame);
				json_t* j = APP->engine->moduleToJson(m);
				json_object_set_new(j, "data", json_object());
				APP->engine->moduleFromJson(m, j);
				json_decref(j);
			}
		}
		for (size_t i = 0; i < plan.size(); i++) {
			InputPlan& p = plan[i];
			for (int c = 0; c < p.ch; c++) {
				float v = p.level;
				if (p.mode == 1) v = f.volt();
				else if (p.mode == 2) v = ((frame / p.period) & 1) ? 10.f : 0.f;   // gate / clock (period 1 = Nyquist square)
				m->inputs[i].setVoltage(v, c);
			}
		}
		engine::Module::ProcessArgs a;
		a.sampleRate = sr;
		a.sampleTime = 1.f / sr;
		a.frame = frame;
		if (m->isBypassed()) m->processBypass(a);
		else m->process(a);
		if (gUi && (frame & 255) == 255) {
			if (!ui.act(f, frame)) { note("frame %lld UI: the module was deleted by a menu item", (long long) frame); return 0; }
			APP->window->step();
			// Rack deletes some things a frame later (requestDelete): a menu's "Delete" can take the module away inside
			// step(); stop here instead of touching a freed module (wide test, Bogaudio PEQ6 / Pressor, Nov 29 2026)
			if (!APP->scene->rack->getModule(ui.id)) { note("frame %lld UI: the module was deleted during the frame", (long long) frame); return 0; }
		}
		if (!f.hostile) {
			for (size_t o = 0; o < m->outputs.size(); o++) {
				int ch = m->outputs[o].getChannels();
				if (ch < 0 || ch > 16) { dumpLast(); fprintf(stderr, "output %d has %d channels\n", (int) o, ch); return 4; }
				for (int c = 0; c < ch; c++)
					if (!std::isfinite(m->outputs[o].getVoltage(c))) {
						dumpLast();
						fprintf(stderr, "NaN/Inf on output %d channel %d at frame %lld with clean inputs\n", (int) o, c, (long long) frame);
						return 3;
					}
			}
		}
	}
	if (gUi) {   // teardown like Rack's (catches destructor / use-after-free bugs): the widget deletes its module
		// close any open context menu first: in Rack a click outside a menu closes it before a module can go away; left
		// open, its items (ParamLabel::step etc.) read the deleted module = a harness artefact (Nick, Nov 29 2026)
		ui.closeMenus();
		APP->window->step();
		note("UI teardown");
		APP->scene->rack->removeModule(ui.mw);
		delete ui.mw;
		APP->window->step();
		return 0;
	}
	APP->engine->removeModule(m);
	delete m;
	return 0;
}

// Patch pass (headless, FUZZ_PATCH=1, default on): the module in a small patch run by Rack's real engine, as in a rack.
// Partners from the same plugin (similar slugs first, so expanders find their mates, then random ones and a copy of
// itself; only modules that passed alone) sit to its left and right with real expander links (the engine resolves them and
// flips their messages) and real engine cables between them and back into the module. Actions: knobs, cables added /
// removed, partner moved / removed / re-added, patch cleared and rebuilt, copy / paste of state, reset / randomize /
// bypass, sample rate, engine thread count 1-4, and now and then a soak: a few seconds of audio with clocks on the free
// inputs. Memory errors and UB count; NaN outputs don't (inputs here come from other modules).
static void linkRow(std::vector<engine::Module*>& row) {   // neighbours in this order, left to right
	for (size_t k = 0; k < row.size(); k++) {
		row[k]->leftExpander.moduleId = k > 0 ? row[k - 1]->id : -1;
		row[k]->rightExpander.moduleId = k + 1 < row.size() ? row[k + 1]->id : -1;
	}
}
static int fuzzPatch(plugin::Model* model, int64_t samples, uint64_t seed) {
	Fuzz f(seed ^ 0x51ed270b2ad3ULL);
	engine::Engine* eng = APP->engine;
	plugin::Plugin* pl = model->plugin;
	std::vector<plugin::Model*> mates, others;
	std::string a = model->slug;
	for (plugin::Model* x : pl->models) {
		std::string b = x->slug;
		if (gPatchExclude.count(b)) continue;
		bool similar = x != model && (b.compare(0, a.size(), a) == 0 || a.compare(0, b.size(), b) == 0 ||
		                              (a.size() >= 4 && b.size() >= 4 && a.compare(0, 4, b, 0, 4) == 0));
		if (x != model) (similar ? mates : others).push_back(x);
	}
	std::vector<plugin::Model*> partners(mates.begin(), mates.begin() + std::min<size_t>(mates.size(), 4));
	for (int k = 0; k < 2 && !others.empty(); k++) partners.push_back(others[f.pick((int) others.size())]);
	partners.push_back(model);   // a copy of itself side by side
	int64_t perPartner = std::max<int64_t>(4000, samples / 2 / (int64_t) partners.size());
	int64_t soakLeft = std::max<int64_t>(48000, samples);   // total soak frames for this module, all partners together
	for (plugin::Model* pm : partners) {
		note("patch: %s with %s", model->slug.c_str(), pm->slug.c_str());
		eng->setSampleRate(48000.f);
		settings::threadCount = 1;   // the engine relaunches its workers on the next block
		std::vector<engine::Module*> row;   // left to right; row contains m (the module under test) and its partners
		std::vector<engine::Cable*> cables;
		engine::Module* m = model->createModule();
		eng->addModule(m);
		row.push_back(m);
		auto addPartner = [&]() {
			engine::Module* q = pm->createModule();
			eng->addModule(q);
			if (f.pick(2)) row.push_back(q); else row.insert(row.begin(), q);
			linkRow(row);
			note("patch: partner added, %d modules", (int) row.size());
		};
		auto removeCablesOf = [&](engine::Module* x) {
			for (size_t c = 0; c < cables.size();) {
				if (cables[c]->inputModule == x || cables[c]->outputModule == x) { eng->removeCable(cables[c]); delete cables[c]; cables.erase(cables.begin() + c); }
				else c++;
			}
		};
		auto addCable = [&]() {
			engine::Module* om = row[f.pick((int) row.size())];
			engine::Module* im = row[f.pick((int) row.size())];
			if (om->outputs.empty() || im->inputs.empty()) return;
			int o = f.pick((int) om->outputs.size()), i = f.pick((int) im->inputs.size());
			for (engine::Cable* c : cables) if (c->inputModule == im && c->inputId == i) return;   // one cable per input
			engine::Cable* c = new engine::Cable;
			c->outputModule = om; c->outputId = o; c->inputModule = im; c->inputId = i;
			eng->addCable(c);
			cables.push_back(c);
			note("patch: cable %s out %d -> %s in %d", om == m ? "A" : "B", o, im == m ? "A" : "B", i);
		};
		addPartner();
		for (int k = 0; k < 4; k++) addCable();
		int64_t frame = 0;
		while (frame < perPartner) {
			int what = f.pick(100);
			engine::Module* t = row[f.pick((int) row.size())];
			if (what < 30 && !t->params.empty()) {
				int i = f.pick((int) t->params.size());
				engine::ParamQuantity* pq = t->getParamQuantity(i);
				float lo = pq ? pq->minValue : 0.f, hi = pq ? pq->maxValue : 1.f;
				float v = (float) (lo + (hi - lo) * f.uni());
				if (f.pick(8) == 0) v = f.pick(2) ? lo : hi;
				if (pq) pq->setValue(v); else t->params[i].setValue(v);
			}
			else if (what < 44) addCable();
			else if (what < 52 && !cables.empty()) {
				int c = f.pick((int) cables.size());
				eng->removeCable(cables[c]); delete cables[c]; cables.erase(cables.begin() + c);
				note("patch: cable removed");
			}
			else if (what < 57 && row.size() > 1) {   // move: reverse the row (the partners change sides)
				std::reverse(row.begin(), row.end());
				linkRow(row);
				note("patch: modules moved (row reversed)");
			}
			else if (what < 62 && row.size() > 1) {   // remove a partner (never the module under test)
				size_t k = f.pick((int) row.size());
				if (row[k] == m) k = (k + 1) % row.size();
				engine::Module* q = row[k];
				removeCablesOf(q);
				row.erase(row.begin() + k);
				linkRow(row);
				eng->removeModule(q);
				delete q;
				note("patch: partner removed");
			}
			else if (what < 67 && row.size() < 4) addPartner();
			else if (what < 70) {   // clear: everything but the module under test, then rebuild
				note("patch: cleared and rebuilt");
				for (engine::Cable* c : cables) { eng->removeCable(c); delete c; }
				cables.clear();
				for (engine::Module* x : row) if (x != m) { eng->removeModule(x); delete x; }
				row.assign(1, m);
				linkRow(row);
				addPartner();
				for (int k = 0; k < 3; k++) addCable();
			}
			else if (what < 76) {   // copy / paste: this module's state into a same-model partner, else into itself
				engine::Module* dst = m;
				for (engine::Module* x : row) if (x != m && x->model == m->model) dst = x;
				note("patch: paste state into %s", dst == m ? "A" : "B");
				json_t* j = eng->moduleToJson(m);
				eng->moduleFromJson(dst, j);
				json_decref(j);
			}
			else if (what < 80) { note("patch: reset"); eng->resetModule(t); }
			else if (what < 84) { note("patch: randomize"); eng->randomizeModule(t); }
			else if (what < 87) { bool b = !t->isBypassed(); note("patch: bypass %d", (int) b); eng->bypassModule(t, b); }
			else if (what < 91) { float sr = RATES[f.pick(NRATES)] * (f.pick(4) ? 1.f : 8000.f / 11025.f); note("patch: sample rate %.0f", sr); eng->setSampleRate(sr); }
			else if (what < 95) {   // engine thread count: a short burst with 2-4 workers, then back to 1. The workers meet at a
				// barrier every frame, so long multi-thread runs on a small CI machine (and under ASan) crawl (wide test, Nov 29)
				int hw = (int) std::thread::hardware_concurrency();
				int n = 2 + f.pick(3);
				if (hw > 1 && n > hw) n = hw;
				int len = 256 + f.pick(768);
				note("patch: engine threads %d for %d frames", n, len);
				settings::threadCount = n;   // the engine relaunches its workers on the next block
				eng->stepBlock(len);
				settings::threadCount = 1;
				frame += len;
			}
			else if (soakLeft > 0) {   // soak: seconds of audio, clocks on the free inputs (one budget per module: ~2 s at 48 kHz)
				float sr = eng->getSampleRate();
				int64_t len = std::min<int64_t>((int64_t) (sr * (1 + f.pick(2))), soakLeft);
				soakLeft -= len;
				note("patch: soak %lld frames at %.0f Hz", (long long) len, sr);
				std::vector<std::pair<engine::Module*, int>> clocked;
				for (engine::Module* x : row)
					for (int i = 0; i < (int) x->inputs.size(); i++) {
						bool cabled = false;
						for (engine::Cable* c : cables) if (c->inputModule == x && c->inputId == i) cabled = true;
						if (!cabled && f.pick(3) == 0) {
							clocked.push_back(std::make_pair(x, i));
							x->inputs[i].setChannels(1);
							engine::Module::PortChangeEvent e; e.connecting = true; e.type = engine::Port::INPUT; e.portId = i; x->onPortChange(e);
						}
					}
				float hz = 1.f + (float) f.pick(16);
				for (int64_t k = 0; k < len; k += 64) {
					float v = std::fmod((frame + k) * hz / sr, 1.f) < 0.5f ? 10.f : 0.f;
					for (auto& ci : clocked) ci.first->inputs[ci.second].setVoltage(v);
					eng->stepBlock(64);
				}
				for (auto& ci : clocked) {
					ci.first->inputs[ci.second].setChannels(0);
					engine::Module::PortChangeEvent e; e.connecting = false; e.type = engine::Port::INPUT; e.portId = ci.second; ci.first->onPortChange(e);
				}
				frame += len;
			}
			int block = 32 + f.pick(512);
			eng->stepBlock(block);
			frame += block;
		}
		settings::threadCount = 1;   // the engine relaunches its workers on the next block
		for (engine::Cable* c : cables) { eng->removeCable(c); delete c; }
		for (engine::Module* x : row) { eng->removeModule(x); delete x; }
	}
	return 0;
}

// Threads mode (FUZZ_THREADS=1, harness + plugin built with -fsanitize=thread): an audio thread runs the module's
// process() while this thread does what Rack's UI thread does. The two are synchronised the way Rack's engine does it,
// with a read/write lock of our own (Rack's engine lock lives in libRack.so, which ThreadSanitizer can't see into):
//   audio thread: process() under the shared lock          UI thread, no lock: knob changes, drawing, mouse / keys
//   UI thread, shared lock: save (toJson), as Rack's autosave   UI thread, exclusive lock: sample rate, reset,
//   randomize, bypass, load (fromJson), as Rack's Engine does
// ThreadSanitizer then reports memory both threads touch without that synchronisation. Inputs stay unpatched and the
// panel gets no right-click menus here (the ASan passes cover both; a menu "Delete" would pull the module away from the
// audio thread). Rack's by-design races on Param / Light / Port values are suppressed in tsan.supp.
static pthread_rwlock_t gEngineLock = PTHREAD_RWLOCK_INITIALIZER;
static int fuzzThreads(plugin::Model* model, int64_t samples, uint64_t seed) {
	gSlug = model->slug.c_str();
	fprintf(stderr, "==== module %s\n", gSlug);   // run.sh sorts the ThreadSanitizer reports by module with this
	Fuzz f(seed);
	engine::Module* m = model->createModule();
	APP->engine->addModule(m);   // so widgets find it; nobody steps the engine itself
	std::atomic<float> sr(48000.f);
	{
		engine::Module::SampleRateChangeEvent e;
		e.sampleRate = sr;
		e.sampleTime = 1.f / sr;
		m->onSampleRateChange(e);
	}
	note("threads: create at 48000 Hz");
	UiFuzz ui;
	ui.noMenus = true;
	if (gUi) {
		ui.mw = model->createModuleWidget(m);
		APP->scene->rack->addModule(ui.mw);
		ui.id = m->id;
		APP->window->step();
		APP->scene->rackScroll->zoomToModules();
		APP->window->step();
	}
	std::atomic<bool> stop(false);
	Context* ctx = contextGet();   // APP is per thread (thread_local): the audio thread gets the same context, as in Rack
	std::thread audio([&]() {
		contextSet(ctx);
		int64_t frame = 0;
		while (!stop) {
			pthread_rwlock_rdlock(&gEngineLock);
			for (int k = 0; k < 64; k++, frame++) {
				engine::Module::ProcessArgs a;
				a.sampleRate = sr;
				a.sampleTime = 1.f / a.sampleRate;
				a.frame = frame;
				if (m->isBypassed()) m->processBypass(a);
				else m->process(a);
			}
			pthread_rwlock_unlock(&gEngineLock);
			std::this_thread::sleep_for(std::chrono::microseconds(200));   // paced like an audio callback
		}
	});
	int64_t actions = samples / 1024 < 20 ? 20 : samples / 1024;   // ~100 UI-thread actions at the default samples (TSan is slow)
	for (int64_t k = 0; k < actions; k++) {
		int what = f.pick(100);
		if (what < 45 && !m->params.empty()) {   // Rack's UI thread sets params with no lock
			int i = f.pick((int) m->params.size());
			engine::ParamQuantity* pq = m->getParamQuantity(i);
			float lo = pq ? pq->minValue : 0.f, hi = pq ? pq->maxValue : 1.f;
			float v = (float) (lo + (hi - lo) * f.uni());
			if (pq && pq->snapEnabled) v = std::round(v);
			if (pq) pq->setValue(v); else m->params[i].setValue(v);
			note("threads %lld: param %d = %g", (long long) k, i, v);
		}
		else if (what < 52) {
			float r = RATES[f.pick(NRATES)];
			note("threads %lld: sample rate %.0f", (long long) k, r);
			pthread_rwlock_wrlock(&gEngineLock);
			engine::Module::SampleRateChangeEvent e;
			e.sampleRate = r;
			e.sampleTime = 1.f / r;
			m->onSampleRateChange(e);
			sr = r;
			pthread_rwlock_unlock(&gEngineLock);
		}
		else if (what < 63) {
			pthread_rwlock_wrlock(&gEngineLock);
			// module events directly (what Engine::resetModule / randomizeModule dispatch): the engine's own lock inside
			// libRack.so confuses ThreadSanitizer (it sees the unlock, not the lock)
			if (what < 56) { note("threads %lld: reset", (long long) k); engine::Module::ResetEvent e; m->onReset(e); }
			else if (what < 60) { note("threads %lld: randomize", (long long) k); engine::Module::RandomizeEvent e; m->onRandomize(e); }
			else { bool b = !m->isBypassed(); note("threads %lld: bypass %d", (long long) k, (int) b); APP->engine->bypassModule(m, b); }
			pthread_rwlock_unlock(&gEngineLock);
		}
		else if (what < 72) {   // autosave / save: serialised while the audio thread keeps running (shared lock, as in Rack)
			note("threads %lld: save", (long long) k);
			pthread_rwlock_rdlock(&gEngineLock);
			{ engine::Module::SaveEvent e; m->onSave(e); }
			json_t* j = m->toJson();
			pthread_rwlock_unlock(&gEngineLock);
			if (f.pick(3) == 0) {   // load / undo: exclusive
				note("threads %lld: load", (long long) k);
				pthread_rwlock_wrlock(&gEngineLock);
				m->fromJson(j);
				pthread_rwlock_unlock(&gEngineLock);
			}
			json_decref(j);
		}
		if (gUi) { ui.act(f, k); APP->window->step(); }
		else std::this_thread::sleep_for(std::chrono::microseconds(100 + f.pick(400)));
	}
	stop = true;
	audio.join();
	if (gUi) {
		ui.closeMenus();
		APP->window->step();
		APP->scene->rack->removeModule(ui.mw);
		delete ui.mw;
		APP->window->step();
		return 0;
	}
	APP->engine->removeModule(m);
	delete m;
	return 0;
}

int main(int argc, char** argv) {
	if (argc < 2) { fprintf(stderr, "usage: fuzz <plugin folder> [samples] [seed] [slug]\n"); return 2; }
	std::string dir = argv[1];
	int64_t samples = argc > 2 ? std::atoll(argv[2]) : 200000;
	uint64_t seed = argc > 3 && std::atoll(argv[3]) ? (uint64_t) std::strtoull(argv[3], NULL, 10) : (uint64_t) std::random_device{}();
	std::string only = argc > 4 ? argv[4] : "";
	int timeoutSec = getenv("FUZZ_TIMEOUT") ? atoi(getenv("FUZZ_TIMEOUT")) : 600;
	gUi = getenv("FUZZ_UI") && atoi(getenv("FUZZ_UI"));
	if (getenv("FUZZ_HOSTILE") && !atoi(getenv("FUZZ_HOSTILE"))) gHostile = false;
	gThreads = getenv("FUZZ_THREADS") && atoi(getenv("FUZZ_THREADS"));
	if (getenv("FUZZ_PATCH") && !atoi(getenv("FUZZ_PATCH"))) gPatch = false;
	if (getenv("FUZZ_RACK_SYSTEM")) asset::systemDir = getenv("FUZZ_RACK_SYSTEM");   // Rack's res/ (fonts, ComponentLibrary)

	random::init();
	settings::headless = true;
	char tmpl[] = "/tmp/nzfuzzXXXXXX";
	const char* user = mkdtemp(tmpl);
	asset::userDir = user ? user : "/tmp";   // modules that write user files (presets, memories) write here
	contextSet(new Context);
	APP->engine = new engine::Engine;   // APP->scene / APP->window stay null, as in `Rack -h`
	APP->patch = new patch::Manager;    // as in `Rack -h` too: getPatchStorageDirectory() (MTX-FX, LOOP) needs it
	// MIDI drivers as in the app (main.cpp): without them midi::Port::getDriver() is NULL, which never happens in Rack
	// (wide test, Befaco MIDI Thing, Nov 29 2026). No real devices: keyboard + gamepad drivers only.
#ifdef NZ_HAVE_KEYBOARD
	keyboard::init();
#endif
#ifdef NZ_HAVE_GAMEPAD
	gamepad::init();
#endif

	plugin::Plugin* p = new plugin::Plugin;
	p->path = dir;
	// as Rack's plugin loader does: manifest, init(), then the manifest's module entries (names, tags; modules missing
	// from plugin.json are dropped, as in Rack). A manifest problem is a warning here, not a stop.
	json_t* pj = json_load_file((dir + "/plugin.json").c_str(), 0, NULL);
	if (!pj) fprintf(stderr, "WARN: could not read %s/plugin.json\n", dir.c_str());
	if (pj) {
		if (json_t* s = json_object_get(pj, "slug")) if (json_string_value(s)) p->slug = json_string_value(s);
		try { p->fromJson(pj); }
		catch (std::exception& e) { fprintf(stderr, "WARN: plugin.json: %s\n", e.what()); }
	}
	void* h = dlopen((dir + "/plugin.so").c_str(), RTLD_NOW | RTLD_LOCAL);   // never dlclose'd (keeps ASan stacks readable)
	if (!h) { fprintf(stderr, "dlopen failed: %s\n", dlerror()); return 2; }
	p->handle = h;
	auto init = (void (*)(plugin::Plugin*)) dlsym(h, "init");
	if (!init) { fprintf(stderr, "no init() in plugin.so\n"); return 2; }
	init(p);
	if (pj) {   // each model's manifest entry (name, tags...), model by model: Plugin::modulesFromJson deletes models when
		// the manifest and the code disagree and can leave a dangling pointer behind (first action test, Nov 29 2026)
		json_t* mods = json_object_get(pj, "modules");
		for (plugin::Model* model : p->models) {
			json_t* entry = NULL;
			size_t k; json_t* mj;
			json_array_foreach(mods, k, mj) {
				json_t* sj = json_object_get(mj, "slug");
				if (sj && json_string_value(sj) && model->slug == json_string_value(sj)) entry = mj;
			}
			if (!entry) { fprintf(stderr, "WARN: module %s is not in plugin.json (Rack would not show it)\n", model->slug.c_str()); continue; }
			try { model->fromJson(entry); }
			catch (std::exception& e) { fprintf(stderr, "WARN: plugin.json entry %s: %s\n", model->slug.c_str(), e.what()); }
		}
		json_decref(pj);
	}
	plugin::plugins.push_back(p);   // Rack's load (moduleFromJson) finds a module by plugin + model slug in this list
	printf("== %s%s: %d modules, %lld samples each, seed %llu\n", p->slug.c_str(), gThreads ? (gUi ? " (threads + UI)" : " (threads)") : (gUi ? " (UI)" : ""), (int) p->models.size(), (long long) samples, (unsigned long long) seed);
	fflush(stdout);

	// one child process per module and phase; returns "" (pass), "SKIP" or the failure reason
	auto runChild = [&](plugin::Model* model, bool patchPhase) -> std::string {
		uint64_t s = seed ^ std::hash<std::string>{}(model->slug);
		pid_t pid = fork();
		if (pid == 0) {
			std::set_terminate(onTerminate);
			signal(SIGALRM, onDeath);   // only the time limit: ASan handles SEGV / BUS / FPE / ABRT itself (and prints where)
#ifdef NZ_HAVE_SAN
			__sanitizer_set_death_callback(dumpLast);
#endif
			alarm(timeoutSec);
			if (gUi) uiSetup();   // one window per child (an X connection must not be shared across fork)
			int rc = 0;
			gSlug = model->slug.c_str();
			if (patchPhase) fprintf(stderr, "==== patch phase: %s\n", gSlug);
			try { rc = patchPhase ? fuzzPatch(model, samples, s) : (gThreads ? fuzzThreads(model, samples, s) : fuzzOne(model, samples, s)); }
			catch (std::exception& e) { dumpLast(); fprintf(stderr, "C++ exception: %s\n", e.what()); rc = 5; }
			_exit(rc);
		}
		// watchdog: the child's own alarm can't fire if it is stuck in a lock (a deadlock; ThreadSanitizer also defers
		// signals while a thread is blocked), so the parent kills it 30 s after the time limit
		int st = 0;
		bool killed = false;
		for (int64_t waited = 0; ; waited += 100) {
			pid_t r = waitpid(pid, &st, WNOHANG);
			if (r == pid || r < 0) break;
			if (!killed && waited > (int64_t) (timeoutSec + 30) * 1000) { kill(pid, SIGKILL); killed = true; }
			usleep(100000);
		}
		if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return "";
		if (WIFEXITED(st) && WEXITSTATUS(st) == 6) return "SKIP";
		std::string why = "crash";
		if (killed) why = "no response after the time limit: deadlock or far too slow";
		else if (WIFSIGNALED(st) && WTERMSIG(st) == SIGALRM) why = "timeout";
		else if (WIFEXITED(st) && WEXITSTATUS(st) == 3) why = "NaN out with clean inputs";
		else if (WIFEXITED(st) && WEXITSTATUS(st) == 4) why = "bad output channel count";
		else if (WIFEXITED(st) && WEXITSTATUS(st) == 5) why = "C++ exception";
		else if (WIFEXITED(st)) why = "sanitizer report";
		if (patchPhase) why += " in a patch with partner modules";
		return why;
	};
	std::vector<plugin::Model*> todo;
	for (plugin::Model* model : p->models) if (only.empty() || model->slug == only) todo.push_back(model);
	std::vector<std::string> result(todo.size());
	for (size_t k = 0; k < todo.size(); k++) result[k] = runChild(todo[k], false);
	// patch phase (headless only): modules that passed alone, partnered only with modules that passed alone too, so a
	// partner's own bug is never blamed on this module (wide test: Tides' table overflow showed up as Shades / Blinds)
	if (gPatch && !gUi && !gThreads) {
		for (size_t k = 0; k < todo.size(); k++) if (!result[k].empty()) gPatchExclude.insert(todo[k]->slug);
		for (size_t k = 0; k < todo.size(); k++) if (result[k].empty()) result[k] = runChild(todo[k], true);
	}
	int pass = 0, fail = 0;
	for (size_t k = 0; k < todo.size(); k++) {
		const char* slug = todo[k]->slug.c_str();
		if (result[k].empty()) { printf("PASS %s\n", slug); pass++; }
		else if (result[k] == "SKIP") printf("SKIP %s (the UI could not start: X display)\n", slug);
		else {
			printf("FAIL %s (%s) replay: fuzz %s %lld %llu %s\n", slug, result[k].c_str(), dir.c_str(), (long long) samples,
			       (unsigned long long) seed, slug);
			fail++;
		}
	}
	fflush(stdout);
	printf("== %s: %d passed, %d failed (seed %llu)\n", p->slug.c_str(), pass, fail, (unsigned long long) seed);
	return fail ? 1 : 0;
}
