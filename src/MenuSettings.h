#pragma once

#include "Config.h"
#include <filesystem>
#include <string>

namespace Portal::Menu
{
	using Config::Settings;
	enum class Result { None, Working, Waiting, Applied, Reloaded, Conflict, ReadError, WriteError, TaskError };
	struct Values
	{
		bool live = true, gates = true, enter = true, exit = true, inside = true;
		float interior = 350.f, exterior = 1200.f, seconds = .35f;
		bool skipAutosave = true, verbose = false, gpu = false;
		bool operator==(const Values&) const = default;
		static Values Read(const Settings& s);
		void Apply(Settings& s) const;
		void Clamp();
	};

	struct Status
	{
		std::uint32_t cell{}, door{};
		bool bound{}, hostEnabled{}, hooks{}, renderer{}, exterior{}, ready{}, merged{}, busy{};
		bool operator==(const Status&) const = default;
		[[nodiscard]] bool Idle() const { return !busy && !merged && !door && !cell; }
	};

	// The UI edits a private draft. Disk and the running game retain independent baselines.
	struct State
	{
		Status status{};
		Settings active{};
		float baseDetach{}, baseExteriorDetach{};
		Values disk{}, draft{};
		Result result{};
		bool reload{};
		[[nodiscard]] bool Dirty() const { return draft != disk; }
		[[nodiscard]] bool Pending() const { return disk != Values::Read(active); }
		void Sync(const Settings& s);
		bool ApplyIfIdle();
	};

	Result Transfer(const std::filesystem::path& path, bool reload, const Values& expected, Values& requested);
}
