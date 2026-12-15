#pragma once

#include "ColdStatics.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Portal::AttachmentTrace
{
	using ID = std::uint32_t;
	enum class Path : std::uint8_t { Borrowed, Sweep };
	enum class State : std::uint8_t { Unknown, Inactive, Changed, Outside, NoModel, Loose, OffScene, Hidden, Linked };
	inline constexpr std::array names{ "unknown", "inactive", "changed", "outside", "noModel", "loose", "offScene", "hidden", "linked" };
	inline constexpr std::size_t kLimit = 8192;
	inline constexpr unsigned kExamples = 128;

	// Never retain a game object. The token can only be compared with a fresh lookup.
	struct Entry
	{
		ID ref{}, base{};
		std::uintptr_t token{};
		ColdStatics::Grid grid{};
		std::uint8_t type{};
		Path path{};
		State cold{}, recovered{};
	};

	struct Batch
	{
		std::vector<Entry> rows;
		unsigned markers{}, excluded{}, overflow{};

		void Record(Entry item, bool enabled, bool marker) noexcept
		{
			if (!item.ref || !item.base || !item.token || !enabled) { ++excluded; return; }
			if (marker) { ++markers; return; }
			if (rows.size() >= kLimit || rows.size() >= rows.capacity()) { ++overflow; return; }
			rows.push_back(item);
		}
	};

	// Distinguish the same detached object from a replacement, an unloaded grid
	// or an intentionally hidden model. None of these states grants write access.
	[[nodiscard]] constexpr State Classify(bool enabled, bool identity, bool active, bool loaded,
	                                       bool sameRoot, bool parented, bool live, bool hidden) noexcept
	{
		if (!enabled) return State::Inactive;
		if (!identity) return State::Changed;
		if (!active) return State::Outside;
		if (!loaded) return State::NoModel;
		if (!sameRoot) return State::Changed;
		if (!parented) return State::Loose;
		if (!live) return State::OffScene;
		return hidden ? State::Hidden : State::Linked;
	}

	[[nodiscard]] constexpr bool PersistentLoose(const Entry& item, State late) noexcept
	{
		return item.cold == State::Loose && item.recovered == State::Loose && late == State::Loose;
	}
}
