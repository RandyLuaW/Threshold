#pragma once

#include "CityGate.h"
#include "ColdStatics.h"

#include <array>
#include <utility>

namespace Portal::GateRecovery
{
	using ID = std::uint32_t;

	// A non-owning equality token. Never dereference it or retain scene objects through teleport.
	struct Door
	{
		ID world{}, cell{}, ref{}, base{}, otherWorld{}, linked{}, otherBase{};
		ColdStatics::Grid grid{};
		std::uintptr_t root{};
		bool operator==(const Door&) const = default;

		[[nodiscard]] bool Valid(ID back) const noexcept
		{
			return cell && root && CityGate::Eligible({ world, otherWorld, ref, linked, grid.x, grid.y },
			                                         base, otherBase, back);
		}
	};

	enum class Origin : std::uint8_t { None, Borrowed, Sweep };
	struct Entry
	{
		Door before{};
		Origin origin{};
		bool consumed{};

		bool Confirm(ID ref, ID cell, std::uintptr_t root, bool loose, Origin path) noexcept
		{
			if (consumed || origin != Origin::None || path == Origin::None || !loose ||
			    !root || before.root != root || before.ref != ref || before.cell != cell) return false;
			origin = path;
			return true;
		}

		[[nodiscard]] const char* Take(const Door& now, bool enabled, bool destination,
		                               bool activeCell, bool loaded, bool parented) noexcept
		{
			if (std::exchange(consumed, true)) return "consumed";
			if (origin == Origin::None) return "notDetached";
			if (!enabled) return "off";
			if (!destination) return "destination";
			if (!activeCell) return "inactiveCell";
			if (!loaded) return "noModel";
			if (parented) return "parented";
			if (!before.root || now != before) return "changed";
			return nullptr;
		}
	};

	// A gate can be in a different cell from the landing marker, e.g. the first
	// Whiterun preview from inside Jorrvaskr. Verify both independently.
	struct Batch
	{
		ID serial{}, world{}, center{};
		bool enabled{};
		std::array<Entry, 16> entries{};
		std::size_t count{};

		bool Start(ID batch, ID space, ID landing, ColdStatics::Cut cut, bool recover) noexcept
		{
			*this = {};
			if (!batch || !landing || !cut.CanCollect() ||
			    !(space == CityGate::kTamriel || CityGate::IsCity(space))) return false;
			serial = batch;
			world = space;
			center = landing;
			enabled = recover;
			return true;
		}

		[[nodiscard]] bool Matches(ID here, ID landing) const noexcept
		{
			return serial && world == here && center == landing;
		}

		bool Add(const Door& door, ID back) noexcept
		{
			if (!serial || count == entries.size() || door.world != world || !door.Valid(back)) return false;
			for (std::size_t i = 0; i < count; ++i)
				if (entries[i].before.ref == door.ref) return false;
			entries[count++].before = door;
			return true;
		}
	};
}
