#include "WeatherPreview.h"
#include "Config.h"

#include <SKSE/SKSE.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <vector>

namespace Portal::WeatherPreview
{
	namespace
	{
		std::vector<Lighting> table{};
		std::vector<Lighting> outsideTable{};
		std::string           sourcePlugin{};
		std::atomic<bool>     ready{ false };

		bool StartsWithCI(std::string_view s, std::string_view prefix) noexcept
		{
			if (s.size() < prefix.size()) return false;
			return Detail::IEquals(s.substr(0, prefix.size()), prefix);
		}

		const char* LoadFromPlugin(RE::TESDataHandler* data, std::string_view pluginName, std::uint32_t preferredLocal)
		{
			const std::string path = std::string("Data\\") + std::string(pluginName);
			std::ifstream file(path, std::ios::binary | std::ios::ate);
			if (!file) return "unreadable";
			const auto raw = ReadPlugin(file, pluginName, preferredLocal);
			if (!raw) return "noDialVmad";
			const auto resolved = ResolvePlugin(*raw, [&](RE::FormID local, std::string_view plugin) {
				const auto* weather = data->LookupForm<RE::TESWeather>(local, plugin);
				return weather ? weather->GetFormID() : 0u;
			});
			if (!resolved) return "unresolved";

			std::vector<Lighting> built;
			built.reserve(resolved->size());
			for (const auto [host, outside] : *resolved) {
				auto* weather = RE::TESForm::LookupByID<RE::TESWeather>(outside);
				if (!weather) return "missingWeather";
				Lighting out{};
				out.id = outside;
				out.host = host;
				out.weather = weather;
				out.fogData = weather->fogData;
				std::memcpy(out.colorData, weather->colorData, sizeof(out.colorData));
				std::memcpy(out.directionalAmbientLightingColors, weather->directionalAmbientLightingColors,
					sizeof(out.directionalAmbientLightingColors));
				built.push_back(out);
			}
			std::ranges::sort(built, {}, &Lighting::host);

			std::vector<Lighting> byOut = built;
			std::ranges::sort(byOut, {}, &Lighting::id);
			byOut.erase(std::unique(byOut.begin(), byOut.end(), [](const Lighting& a, const Lighting& b) {
				return a.id == b.id;
			}), byOut.end());

			table = std::move(built);
			outsideTable = std::move(byOut);
			sourcePlugin = std::string(pluginName);
			ready.store(true, std::memory_order_release);
			return "ready";
		}

		const char* Load()
		{
			auto* data = RE::TESDataHandler::GetSingleton();
			if (!data) return "noDataHandler";

			std::vector<std::string> candidates;
			auto addCandidate = [&](std::string_view name) {
				if (name.empty()) return;
				for (const auto& existing : candidates) {
					if (Detail::IEquals(existing, name)) return;
				}
				candidates.emplace_back(name);
			};

			// 1. Primary universal path: resolve the winning override(s) of DIAL.esp's DIAL_Marker (0x000E12).
			//    Walk sourceFiles from highest priority (back) to base (front) so placement-only overrides
			//    without VMAD cleanly fall through to the active DIAL weather patch (NAT/Cathedral/Obsidian/etc.).
			if (auto* marker = data->LookupForm<RE::TESObjectREFR>(kDialMarkerLocalFormID, "DIAL.esp")) {
				if (marker->sourceFiles.array && !marker->sourceFiles.array->empty()) {
					const auto& arr = *marker->sourceFiles.array;
					for (auto i = arr.size(); i-- > 0;) {
						if (const auto* f = arr[i]; f && f->fileName[0] != '\0') {
							addCandidate(f->fileName);
						}
					}
				} else if (const auto* f = marker->GetFile(-1); f && f->fileName[0] != '\0') {
					addCandidate(f->fileName);
				}
			}

			// 2. Fallback scan: any loaded DIAL_*.esp / DIAL*.esp in reverse load order (handles merged/renamed DIAL).
			if (candidates.empty()) {
				std::vector<std::string> scan;
				for (const auto* f : data->files) {
					if (!f || f->fileName[0] == '\0') continue;
					if (f->compileIndex == 0xFF && f->smallFileCompileIndex == 0xFFFF) continue;
					const std::string_view fn(f->fileName);
					if (StartsWithCI(fn, "DIAL_") || Detail::IEquals(fn, "DIAL.esp")) {
						scan.emplace_back(fn);
					}
				}
				for (auto it = scan.rbegin(); it != scan.rend(); ++it) {
					addCandidate(*it);
				}
			}

			if (candidates.empty()) return "inactive";

			const char* lastErr = "unsupported";
			for (const auto& plugin : candidates) {
				const auto* st = LoadFromPlugin(data, plugin, kDialMarkerLocalFormID);
				if (std::string_view(st) == "ready") return "ready";
				lastErr = st;
			}
			return lastErr;
		}

		using Clock = std::chrono::steady_clock;
		struct Trace
		{
			std::uint32_t trip{}, view{};
			RE::FormID door{}, dest{};
			Clock::time_point start{};
			Schedule schedule{};
		};
		Trace trace{};
		std::uint32_t serial{};

		void Log(RE::TESObjectCELL* cell, const char* phase, std::int64_t elapsed)
		{
			const auto state = Read(RE::Sky::GetSingleton());
			const auto* predicted = Find(state.current);
			SKSE::log::info("[DoorWeather] sample trip={} view={} door={:08X} dest={:08X} phase={} ms={} "
				"cell={:08X} inside={} current={:08X} last={:08X} override={:08X} blend={:.5f} stable={} dial={:08X}",
				trace.trip, trace.view, trace.door, trace.dest, phase, elapsed, cell ? cell->GetFormID() : 0u,
				cell && cell->IsInteriorCell(), state.current, state.last, state.forced, state.blend,
				state.Stable(), predicted ? predicted->id : 0u);
		}
	}

	void Initialize()
	{
		if (ready.load(std::memory_order_acquire)) return;
		const auto cfg = Config::Get();
		const auto* status = cfg.dialWeatherPreview || cfg.verboseLog ? Load() : "off";
		if (cfg.verboseLog || ready.load(std::memory_order_acquire)) {
			SKSE::log::info("[DoorWeather] init preview={} map={} plugin={} pairs={}",
				cfg.dialWeatherPreview, status, sourcePlugin.empty() ? "none" : sourcePlugin,
				ready.load(std::memory_order_acquire) ? table.size() : 0u);
		}
	}

	const Lighting* Find(RE::FormID host) noexcept
	{
		if (!host || !ready.load(std::memory_order_acquire)) return nullptr;
		const auto it = std::ranges::lower_bound(table, host, {}, &Lighting::host);
		return it != table.end() && it->host == host ? &*it : nullptr;
	}

	const Lighting* FindOutside(RE::FormID outside) noexcept
	{
		if (!outside || !ready.load(std::memory_order_acquire)) return nullptr;
		const auto it = std::ranges::lower_bound(outsideTable, outside, {}, &Lighting::id);
		return it != outsideTable.end() && it->id == outside ? &*it : nullptr;
	}

	bool IsKnownOutside(RE::FormID outside) noexcept
	{
		return FindOutside(outside) != nullptr;
	}

	State Read(const RE::Sky* sky) noexcept
	{
		if (!sky) return {};
		const auto id = [](const RE::TESWeather* weather) { return weather ? weather->GetFormID() : 0u; };
		return { id(sky->currentWeather), id(sky->lastWeather), id(sky->overrideWeather), sky->currentWeatherPct };
	}

	void Cancel() noexcept { trace = {}; }

	void Start(RE::PlayerCharacter* player, std::uint32_t view, RE::FormID door, RE::FormID dest)
	{
		Cancel();
		if (!player || !door || !dest || !Config::Get().verboseLog) return;
		trace = { ++serial, view, door, dest };
		Sample(player, "before");
	}

	void Sample(RE::PlayerCharacter* player, const char* phase)
	{
		if (!trace.trip) return;
		if (std::string_view(phase) == "native") trace.start = Clock::now();
		const auto ms = trace.start == Clock::time_point{} ? 0 :
			std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - trace.start).count();
		Log(player ? player->GetParentCell() : nullptr, phase, ms);
	}

	void Poll(RE::PlayerCharacter* player)
	{
		if (!trace.trip || trace.start == Clock::time_point{}) return;
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - trace.start).count();
		auto* cell = player ? player->GetParentCell() : nullptr;
		if (!cell || cell->GetFormID() != trace.dest || !Config::Get().verboseLog) {
			Cancel();
			return;
		}
		if (trace.schedule.Due(ms)) Log(cell, "post", ms);
		if (trace.schedule.Done()) Cancel();
	}
}
