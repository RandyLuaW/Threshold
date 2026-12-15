#pragma once

#include "CityGate.h"

#include <array>
#include <cstring>
#include <cstdint>
#include <string_view>

namespace Portal::GateVisibility
{
	// SE exterior dispatch reserves special cell branches. Slot 6 treats child 0
	// as shared portal geometry. Leave all four slots occupied by empty nodes.
	constexpr bool Reserved(unsigned slot) noexcept
	{
		return slot == 0 || slot == 1 || slot == 4 || slot == 6;
	}

	constexpr unsigned NextSlot(unsigned slot, bool pad) noexcept
	{
		while (pad && Reserved(slot)) ++slot;
		return slot;
	}

	struct Key
	{
		CityGate::Link link{};
		std::uint32_t batch{}, center{};
		int dx{}, dy{};  // signed front-row offset in destination cells
		bool operator==(const Key&) const = default;

		constexpr bool Valid() const noexcept
		{
			return batch && center && link.sourceDoor && link.linkedDoor && link.sourceDoor != link.linkedDoor &&
			       CityGate::WorldPair(link.sourceWorld, link.destinationWorld) &&
			       (((dx == 2 || dx == -2) && dy == 0) || ((dy == 2 || dy == -2) && dx == 0));
		}
	};

	constexpr std::uint32_t Provider(std::uint32_t target, bool inherit, std::uint32_t parent) noexcept
	{
		if (target == CityGate::kTamriel) return inherit ? 0 : target;
		if (!CityGate::IsCity(target)) return 0;
		if (!inherit) return target;
		return parent == CityGate::kTamriel ? parent : 0;
	}

	constexpr std::string_view Editor(std::uint32_t provider) noexcept
	{
		switch (provider) {
		case CityGate::kTamriel: return "Tamriel";
		case 0x1A26F: return "WhiterunWorld";
		case 0x1691D: return "WindhelmWorld";
		case 0x16BB4: return "RiftenWorld";
		case 0x16D71: return "MarkarthWorld";
		case 0x37EDF: return "SolitudeWorld";
		default: return {};
		}
	}

	constexpr int FloorTile(int cell, int level, int origin = 0) noexcept
	{
		const int rem = (cell - origin) % level;
		return cell - (rem < 0 ? level + rem : rem);
	}

	struct Tile
	{
		int level{}, x{}, y{};
		bool objects{};
	};

	constexpr float kCell = 4096.0f;
	constexpr int Front(int cell, int delta) noexcept { return cell + delta + (delta > 0 ? 1 : 0); }

	// Cover the forward half-space up to two 16-cell rows past the 8-cell
	// transition. Center first, then the flanks. Never select nested tiles.
	struct Plan
	{
		std::array<Tile, 24> files{};
		unsigned count{};
	};

	constexpr Plan Build(const Key& key, std::uint32_t provider) noexcept
	{
		Plan plan;
		if (!key.Valid() || !provider ||
		    (provider != key.link.destinationWorld && provider != CityGate::kTamriel)) return plan;
		const bool xAxis = key.dx != 0;
		const int delta = xAxis ? key.dx : key.dy;
		const int sign = delta > 0 ? 1 : -1;
		const int front = Front(xAxis ? key.link.x : key.link.y, delta);
		const int lateral = xAxis ? key.link.y : key.link.x;
		// Verified local MarkarthWorld grid starts at (-48, -3). Other grids
		// require exact file names and object translations at the requested origin.
		const int originY = provider == 0x16D71 ? -3 : 0;
		const int along = xAxis ? 0 : originY;
		const int across = xAxis ? originY : 0;
		for (int lane : { 0, -1, 1 }) {
			int cursor = front;
			int farRows = 0;
			for (int row = 0; row < 4 && farRows < 2; ++row) {
				const int level = row && (cursor - along) % 16 == 0 ? 16 : 8;
				const int lo = FloorTile(cursor - (sign < 0 ? 1 : 0), level, along);
				const int side = FloorTile(lateral, level, across) + lane * level;
				for (bool objects : { false, true })
					plan.files[plan.count++] = { level, xAxis ? lo : side, xAxis ? side : lo, objects };
				cursor = sign < 0 ? lo : lo + level;
				if (level == 16) ++farRows;
			}
		}
		return plan;
	}

	inline constexpr char kNifPrefix[] = "Gamebryo File Format, Version 20.2.0.7\n"
	                                     "\x07\x00\x02\x14\x01\x0C\x00\x00\x00";
	inline constexpr unsigned kHeaderBytes = sizeof(kNifPrefix) - 1 + 8;

	inline bool SseHeader(const char (&bytes)[kHeaderBytes]) noexcept
	{
		if (std::memcmp(bytes, kNifPrefix, sizeof(kNifPrefix) - 1) != 0) return false;
		std::uint32_t blocks{}, version{};
		std::memcpy(&blocks, bytes + kHeaderBytes - 8, 4);
		std::memcpy(&version, bytes + kHeaderBytes - 4, 4);
		return blocks > 0 && blocks <= 1024 && version == 100;
	}

	inline bool Shape(const Tile& t, std::string_view name, float x, float y, float z, float scale) noexcept
	{
		if ((t.level != 8 && t.level != 16) || scale != static_cast<float>(t.level) || z != 0.0f) return false;
		// BSFixedString can return the casing of an earlier interned name.
		// Match the complete ASCII token only. WATER and unnamed shapes still fail.
		if (!t.objects) return x == 0.0f && y == 0.0f && name.size() == 4 &&
		    (name[0] == 'l' || name[0] == 'L') && (name[1] == 'a' || name[1] == 'A') &&
		    (name[2] == 'n' || name[2] == 'N') && (name[3] == 'd' || name[3] == 'D');
		return (name == "obj" || name == "obj-LargeRef" || name == "objSnow" || name == "objSnowHD" ||
		        name == "objHD" || name == "objpassthru") && x == t.x * kCell && y == t.y * kCell;
	}
}
