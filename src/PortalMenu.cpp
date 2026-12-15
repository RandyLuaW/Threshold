#include "PortalMenu.h"
#include <Windows.h>
#include <spdlog/spdlog.h>
#include <atomic>
#include <bit>
#include <format>
#include <fstream>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace Portal::Menu
{
	namespace
	{
		// x64 C exports of SKSE Menu Framework 3. Resolve the complete subset once,
		// before publishing any callback. No import library or framework DLL is bundled.
		struct Size { float x, y; };
		struct View
		{
			void (*add)(const char*, void (__stdcall*)());
			void (*text)(const char*, const char*);
			void (*separator)();
			void (*line)(float, float);
			bool (*button)(const char*, Size);
			bool (*check)(const char*, bool*);
			bool (*slide)(const char*, float*, float, float, const char*, int);
			bool (*tabs)(const char*, int);
			void (*endTabs)();
			bool (*tab)(const char*, bool*, int);
			void (*endTab)();
			void (*disabled)(bool);
			void (*endDisabled)();
			void (*width)(float);
			void (*wrap)(float);
			void (*endWrap)();
			void (*spacing)();
			void (*title)(const char*);

			bool Bind(HMODULE dll)
			{
				auto get = [dll]<class T>(T& f, const char* name) {
					f = std::bit_cast<T>(GetProcAddress(dll, name));
					if (!f) spdlog::warn("[PortalMenu] Missing export {}", name);
					return f != nullptr;
				};
				return get(add, "AddSectionItem") && get(text, "igTextUnformatted") &&
					get(separator, "igSeparator") && get(line, "igSameLine") &&
					get(button, "igButton") && get(check, "igCheckbox") &&
					get(slide, "igSliderFloat") && get(tabs, "igBeginTabBar") &&
					get(endTabs, "igEndTabBar") && get(tab, "igBeginTabItem") &&
					get(endTab, "igEndTabItem") && get(disabled, "igBeginDisabled") &&
					get(endDisabled, "igEndDisabled") && get(width, "igSetNextItemWidth") &&
					get(wrap, "igPushTextWrapPos") && get(endWrap, "igPopTextWrapPos") &&
					get(spacing, "igSpacing") && get(title, "igSeparatorText");
			}
		} ui{};

		std::mutex mutex;
		std::atomic<bool> registered{};
		Enqueue submit{};
		State state;
		std::unordered_map<std::string, std::string> labels{
			{ "settings", "Settings" },
			{ "basic", "Basics" },
			{ "experience", "Experience" },
			{ "status", "Status" },
			{ "diagnostics", "Diagnostics" },
			{ "live", "Live doorway previews" },
			{ "livehint", "With previews off, ready interior doors can still use a direct transition." },
			{ "gates", "Main gates of the five walled cities" },
			{ "needLive", "City gates require live previews, preloading, clipping and exterior support." },
			{ "routes", "Preload destinations" },
			{ "enter", "Exterior to interior" },
			{ "exit", "Interior to exterior" },
			{ "inside", "Interior to interior" },
			{ "preoff", "Preloading is disabled in the INI. Route preferences are inactive." },
			{ "dist", "Preload distance in game units" },
			{ "interior", "Interior destination" },
			{ "exterior", "Exterior destination" },
			{ "range", "Longer distances can reduce waiting at the cost of more background work." },
			{ "speed", "Door opening time in seconds" },
			{ "seconds", "Duration" },
			{ "skip", "Skip autosave during seamless crossings" },
			{ "skiphint", "Other autosaves follow your game settings." },
			{ "host", "LoadingFlow connection" },
			{ "bound", "Connected" },
			{ "disabled", "Disabled" },
			{ "unbound", "Disconnected" },
			{ "ready", "Ready" },
			{ "busy", "Transition or cleanup in progress" },
			{ "active", "Open" },
			{ "idle", "No destination held" },
			{ "preparing", "Preloading" },
			{ "current", "Current doorway" },
			{ "cell", "Target cell" },
			{ "door", "Source door" },
			{ "render", "Doorway renderer" },
			{ "unavailable", "Unavailable" },
			{ "effective", "Active settings" },
			{ "yes", "On" },
			{ "no", "Off" },
			{ "reason", "Previews require an active host, preloading and the doorway renderer." },
			{ "verbose", "Detailed logging" },
			{ "gpu", "GPU motion and scenery diagnostics" },
			{ "diagHint", "For troubleshooting only. Extra GPU reads and logging can affect frame time." },
			{ "manage", "Menu preferences" },
			{ "reload", "Reload from INI" },
			{ "reloadHint", "Reload discards edits on this page. Advanced INI settings may require a restart." },
			{ "defaults", "Use recommended values" },
			{ "save", "Save and apply" },
			{ "undo", "Discard edits" },
			{ "dirty", "Unsaved edits. Save when ready." },
			{ "wait", "Waiting to apply. Close the doorway and move away from doors, or reload a save." },
			{ "work", "Processing settings..." },
			{ "saved", "Saved and applied." },
			{ "reloaded", "Menu settings reloaded." },
			{ "conflict", "The INI changed. Reload before editing again." },
			{ "errRead", "Cannot read the INI. Check the active file in your mod manager." },
			{ "errWrite", "Could not verify the save. Check file permissions and reload." },
			{ "errTask", "The game task queue is unavailable. Try again after loading a save." },
			{ "offline", "Threshold is inactive. Check bEnabled and the LoadingFlow connection, then restart the game." },
			{ "clean", "Edits take effect after saving, once no door is held." },
		};

		void LoadLabels(const char* path)
		{
			std::ifstream in(path);
			if (!in) return;
			bool menu = false;
			int count{};
			for (std::string line; std::getline(in, line);) {
				if (line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
				const auto trim = [](std::string_view v) {
					auto start = v.find_first_not_of(" \t\r");
					return start == v.npos ? std::string{} :
						std::string(v.substr(start, v.find_last_not_of(" \t\r") - start + 1));
				};
				line = trim(line);
				if (line.starts_with('[')) {
					menu = line == "[Menu]";
					continue;
				}
				if (!menu) continue;
				auto eq = line.find('=');
				if (eq == line.npos) continue;
				auto it = labels.find(trim(line.substr(0, eq)));
				auto value = trim(line.substr(eq + 1));
				if (it == labels.end() || value.empty() || value.contains("##") || value.contains('\0')) continue;
				// A translated page caption must stay a single framework path component.
				if (it->first == "settings" && value.find_first_of("/\\") != std::string::npos) continue;
				it->second = value;
				++count;
			}
			if (count) spdlog::info("[PortalMenu] {} labels from {}", count, path);
			else if (std::string_view(path) != Config::IniPath) spdlog::warn("[PortalMenu] No labels in {}", path);
		}

		const char* L(const char* k) { return labels.at(k).c_str(); }
		void Text(const char* s) { ui.text(s, nullptr); }
		void Hint(const char* key) { ui.wrap(0); Text(L(key)); ui.endWrap(); }
		void Row(const char* key, const std::string& value)
		{
			Text(L(key));
			ui.line(0, 14);
			Text(value.c_str());
		}

		bool CanPreview(const State& st)
		{
			return st.active.enabled && st.active.intentPreAttach && st.status.bound &&
				st.status.hostEnabled && st.status.hooks && st.status.renderer;
		}

		void Basics(State& st)
		{
			auto& v = st.draft;
			ui.check(L("live"), &v.live);
			Hint("livehint");
			const bool locked = !v.live || !CanPreview(st) || !st.active.nativeClipMask || !st.status.exterior;
			ui.disabled(locked);
			ui.check(L("gates"), &v.gates);
			ui.endDisabled();
			if (locked) Hint("needLive");
			ui.title(L("routes"));
			if (!st.active.intentPreAttach) Hint("preoff");
			ui.disabled(!st.active.intentPreAttach);
			ui.check(L("enter"), &v.enter);
			ui.check(L("inside"), &v.inside);
			ui.check(L("exit"), &v.exit);
			ui.endDisabled();
		}

		void Experience(Values& v)
		{
			ui.title(L("dist"));
			ui.width(-160.f);
			ui.slide(L("interior"), &v.interior, 64.f, 1200.f, "%.0f", 0);
			ui.width(-160.f);
			ui.slide(L("exterior"), &v.exterior, 128.f, 4000.f, "%.0f", 0);
			Hint("range");
			ui.title(L("speed"));
			ui.width(-160.f);
			ui.slide(L("seconds"), &v.seconds, .05f, 3.f, "%.2f", 0);
			v.Clamp();
			ui.spacing();
			ui.check(L("skip"), &v.skipAutosave);
			Hint("skiphint");
		}

		void ShowStatus(const State& st)
		{
			const auto& a = st.active;
			const auto& x = st.status;
			Row("host", L(!x.bound ? "unbound" : x.hostEnabled ? "bound" : "disabled"));
			Row("render", L(x.renderer ? "ready" : "unavailable"));
			Row("current", L(x.merged ? "active" : x.busy ? "busy" :
				(x.cell || x.door) ? (x.ready ? "ready" : "preparing") : "idle"));
			if (x.cell) Row("cell", std::format("{:08X}", x.cell));
			if (x.door) Row("door", std::format("{:08X}", x.door));
			ui.title(L("effective"));
			const bool live = CanPreview(st) && a.enableLiveDoorway;
			Row("live", L(live ? "yes" : "no"));
			Row("gates", L(live && a.nativeClipMask && a.allowCityGates && x.exterior ? "yes" : "no"));
			if (!CanPreview(st)) Hint("reason");
			const bool preload = a.enabled && a.intentPreAttach && x.bound && x.hostEnabled && x.hooks;
			Row("enter", L(preload && a.allowExteriorToInterior ? "yes" : "no"));
			Row("inside", L(preload && a.allowInteriorToInterior ? "yes" : "no"));
			Row("exit", L(preload && a.allowInteriorToExterior && x.exterior ? "yes" : "no"));
			Row("interior", std::format("{:.0f}", a.preAttachDistance));
			Row("exterior", std::format("{:.0f}", a.exteriorPreAttachDistance));
			Row("seconds", std::format("{:.2f} s", a.doorOpenDurationSec));
			Row("skip", L(a.enabled && x.hooks && a.skipAutosave ? "yes" : "no"));
			Row("verbose", L(a.verboseLog ? "yes" : "no"));
			Row("gpu", L(a.enabled && a.gpuMotionProbe ? "yes" : "no"));
		}

		const char* Message(const State& st)
		{
			switch (st.result) {
			case Result::Working: return "work";
			case Result::Waiting: return "wait";
			case Result::Conflict: return "conflict";
			case Result::ReadError: return "errRead";
			case Result::WriteError: return "errWrite";
			case Result::TaskError: return "errTask";
			default: break;
			}
			if (st.Dirty()) return "dirty";
			if (st.result == Result::Applied) return "saved";
			if (st.result == Result::Reloaded) return "reloaded";
			return "clean";
		}

		void TransferOnMain() noexcept
		{
			Values v, baseline;
			bool reload{};
			{
				std::scoped_lock lock(mutex);
				if (state.result != Result::Working) return;
				v = state.draft;
				baseline = state.disk;
				reload = state.reload;
			}
			Result result{};
			try {
				result = Transfer(Config::IniPath, reload, baseline, v);
				spdlog::info("[PortalMenu] {} result={}", reload ? "reload" : "save", Message(State{ .result = result }));
			} catch (...) {
				result = reload ? Result::ReadError : Result::WriteError;
			}
			std::scoped_lock lock(mutex);
			if (state.result != Result::Working) return;
			if (result == Result::Waiting) state.disk = state.draft = v;
			state.result = result;
		}

		void __stdcall Draw()
		{
			bool queue{};
			{
				std::scoped_lock lock(mutex);
				auto& st = state;
				auto& v = st.draft;
				const bool offline = !st.status.hooks || !st.active.enabled;
				const bool locked = offline || st.result == Result::Working || st.result == Result::Waiting;
				Text("Threshold    " THRESHOLD_VERSION_STR);
				if (offline) Hint("offline");
				if (ui.tabs("##Threshold", 0)) {
					if (ui.tab(L("basic"), nullptr, 0)) {
						ui.disabled(locked);
						Basics(st);
						ui.endDisabled();
						ui.endTab();
					}
					if (ui.tab(L("experience"), nullptr, 0)) {
						ui.disabled(locked);
						Experience(v);
						ui.endDisabled();
						ui.endTab();
					}
					if (ui.tab(L("status"), nullptr, 0)) {
						ShowStatus(st);
						ui.endTab();
					}
					if (ui.tab(L("diagnostics"), nullptr, 0)) {
						ui.disabled(locked);
						ui.check(L("verbose"), &v.verbose);
						ui.check(L("gpu"), &v.gpu);
						Hint("diagHint");
						ui.title(L("manage"));
						if (ui.button(L("defaults"), {})) v = {};
						ui.line(0, -1);
						if (ui.button(L("reload"), {})) {
							queue = true;
							st.reload = true;
						}
						Hint("reloadHint");
						ui.endDisabled();
						ui.endTab();
					}
					ui.endTabs();
				}
				ui.spacing();
				ui.separator();
				ui.disabled(locked || !st.Dirty() || queue);
				if (ui.button(L("save"), {})) {
					queue = true;
					st.reload = false;
				}
				ui.line(0, -1);
				if (ui.button(L("undo"), {})) {
					v = st.disk;
					st.result = Result::None;
				}
				ui.endDisabled();
				if (queue) st.result = Result::Working;
				if (!offline) Hint(Message(st));
			}
			if (queue && !submit(TransferOnMain)) {
				std::scoped_lock lock(mutex);
				state.result = Result::TaskError;
			}
		}

		void RegisterPage()
		{
			const auto path = "Threshold/" + labels.at("settings");
			ui.add(path.c_str(), Draw);
			registered.store(true, std::memory_order_release);
			spdlog::info("[PortalMenu] Registered {}", path);
		}
	}

	void Register(Enqueue enqueue, const Status& initial)
	{
		if (registered.load()) return;
		const auto dll = GetModuleHandleW(L"SKSEMenuFramework.dll");
		if (!dll || !ui.Bind(dll)) {
			spdlog::info("[PortalMenu] Framework absent or incomplete. INI mode.");
			return;
		}
		submit = enqueue;
		LoadLabels(Config::IniPath);
		LoadLabels(Config::LangPath);
		state.Sync(Config::Get());
		state.status = initial;
		RegisterPage();
	}

	bool Registered() noexcept { return registered.load(std::memory_order_acquire); }

	void Reset()
	{
		if (!Registered()) return;
		std::scoped_lock lock(mutex);
		const auto initial = state.status;
		state.Sync(Config::Get());
		state.status = { .bound = initial.bound, .hostEnabled = initial.hostEnabled,
			.hooks = initial.hooks, .renderer = initial.renderer, .exterior = initial.exterior };
	}

	bool Update(const Status& status)
	{
		Settings next;
		{
			std::unique_lock lock(mutex, std::try_to_lock);
			if (!lock) return false;
			state.status = status;
			if (!state.ApplyIfIdle()) return false;
			next = state.active;
		}
		Config::Publish(next);
		spdlog::info("[PortalMenu] Applied at idle live={} gates={} verbose={} gpu={}",
			next.enableLiveDoorway, next.allowCityGates, next.verboseLog, next.gpuMotionProbe);
		return true;
	}
}
