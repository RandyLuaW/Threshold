#include "WeatherPreview.h"
#include "Config.h"

#include <SKSE/SKSE.h>
#include <algorithm>
#include <atomic>
#include <chrono>

namespace Portal::WeatherPreview
{
	namespace
	{
		std::array<Lighting, kCount> table{};
		std::atomic<bool> ready{ false };

		const char* Load()
		{
			auto* data = RE::TESDataHandler::GetSingleton();
			if (!data || (!data->LookupLoadedLightModByName("DIAL_NAT.esp") &&
				!data->LookupLoadedModByName("DIAL_NAT.esp"))) return "inactive";
			std::ifstream file("Data\\DIAL_NAT.esp", std::ios::binary | std::ios::ate);
			if (!file) return "unreadable";
			const auto rows = ReadMapping(file);
			if (!rows) return "unsupported";
			const auto resolved = Resolve(*rows, [&](RE::FormID local, std::string_view plugin) {
				const auto* weather = data->LookupForm<RE::TESWeather>(local, plugin);
				return weather ? weather->GetFormID() : 0u;
			});
			if (!resolved) return "unresolved";
			for (std::size_t i = 0; i < table.size(); ++i) {
				const auto [host, outside] = (*resolved)[i];
				const auto* weather = RE::TESForm::LookupByID<RE::TESWeather>(outside);
				if (!weather) return "missingWeather";
				auto& out = table[i];
				out.id = outside;
				out.host = host;
				out.fogData = weather->fogData;
				std::memcpy(out.colorData, weather->colorData, sizeof(out.colorData));
				std::memcpy(out.directionalAmbientLightingColors, weather->directionalAmbientLightingColors,
					sizeof(out.directionalAmbientLightingColors));
			}
			std::ranges::sort(table, {}, &Lighting::host);
			ready.store(true, std::memory_order_release);
			return "ready";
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
		const auto* status = cfg.dialWeatherPreview || cfg.traceDoorWeather ? Load() : "off";
		SKSE::log::info("[DoorWeather] init preview={} trace={} map={} pairs={}",
			cfg.dialWeatherPreview, cfg.traceDoorWeather, status, ready.load() ? kCount : 0);
	}

	const Lighting* Find(RE::FormID host) noexcept
	{
		if (!host || !ready.load(std::memory_order_acquire)) return nullptr;
		const auto it = std::ranges::lower_bound(table, host, {}, &Lighting::host);
		return it != table.end() && it->host == host ? &*it : nullptr;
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
		if (!player || !door || !dest || !Config::Get().traceDoorWeather) return;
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
		if (!cell || cell->GetFormID() != trace.dest || !Config::Get().traceDoorWeather) {
			Cancel();
			return;
		}
		if (trace.schedule.Due(ms)) Log(cell, "post", ms);
		if (trace.schedule.Done()) Cancel();
	}
}
