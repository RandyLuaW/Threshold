#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace Portal::WeatherPreview
{
	// Verified DIAL_NAT.esp, marker REFR 02000E12, VMAD v5 object format 2.
	// Slots refer to this file's MAST list and self, never the user's load order.
	constexpr std::array<std::string_view, 7> kFiles{
		"Skyrim.esm", "Dragonborn.esm", "DIAL.esp", "Update.esm", "Dawnguard.esm", "NAT-ENB.esp", "DIAL_NAT.esp"
	};
	constexpr std::size_t kCount = 80;
	struct Record
	{
		std::uint32_t host, outside;
	};
	using Mapping = std::array<Record, kCount>;

	inline std::optional<Mapping> Decode(std::span<const unsigned char> bytes)
	{
		if (bytes.size() != 316331) return {};
		std::uint32_t crc = ~0u;
		for (auto b : bytes) {
			crc ^= b;
			for (int i = 0; i < 8; ++i)
				crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
		}
		if (~crc != 0x93AC421Au) return {};

		// The CRC pins the exact layout and master order. Read only the two
		// serialized object lists, never Papyrus VM state or arbitrary records.
		constexpr std::size_t vmad = 314417, inside = vmad + 65, outside = vmad + 744;
		static_assert(inside + 4 + 8 * kCount <= outside && outside + 4 + 8 * kCount <= 316331);
		auto word = [&](std::size_t pos) {
			std::uint32_t value{};
			std::memcpy(&value, bytes.data() + pos, sizeof(value));
			return value;
		};
		if (word(inside) != kCount || word(outside) != kCount) return {};
		Mapping rows{};
		for (std::size_t i = 0; i < rows.size(); ++i) {
			auto& row = rows[i];
			row = { word(inside + 8 + i * 8), word(outside + 8 + i * 8) };
			if ((row.host >> 24) >= kFiles.size() || (row.outside >> 24) >= kFiles.size()) return {};
		}
		return rows;
	}

	inline std::optional<Mapping> ReadMapping(std::istream& stream)
	{
		if (!stream || stream.tellg() != std::streampos(316331)) return {};
		std::vector<unsigned char> data(316331);
		stream.seekg(0);
		if (!stream.read(reinterpret_cast<char*>(data.data()), data.size())) return {};
		return Decode(data);
	}

	template <class Lookup>
	std::optional<Mapping> Resolve(const Mapping& rows, Lookup lookup)
	{
		auto resolve = [&](std::uint32_t id) {
			return lookup(id & 0xFFFFFFu, kFiles[id >> 24]);
		};
		Mapping result{};
		for (std::size_t i = 0; i < rows.size(); ++i) {
			auto& row = result[i];
			row = { resolve(rows[i].host), resolve(rows[i].outside) };
			if (!row.host || !row.outside || row.host == row.outside) return {};
			for (std::size_t j = 0; j < i; ++j)
				if (result[j].host == row.host) return {};
		}
		return result;
	}

	struct State
	{
		std::uint32_t current{}, last{}, forced{};
		float blend{};
		bool Stable() const noexcept
		{
			return current && !last && (!forced || forced == current) && blend == 1.0f;
		}
	};

	enum class Choice { legacy, matched, missing, different, blending };
	inline Choice Select(bool enabled, bool interiorExit, const State& host, std::uint32_t target,
		const State* recent) noexcept
	{
		if (!enabled || !interiorExit || !host.Stable() || !target) return Choice::legacy;
		if (!recent) return Choice::missing;
		if (!recent->Stable()) return Choice::blending;
		return recent->current == target ? Choice::matched : Choice::different;
	}

	constexpr bool Replace(Choice choice) noexcept
	{
		return choice != Choice::legacy && choice != Choice::matched;
	}

	// At most one sample per update. Never replay missed deadlines after a hitch.
	struct Schedule
	{
		static constexpr std::array times{ 50, 100, 200, 350, 550, 800, 1100, 1500, 2000, 2500, 3100, 3800, 4500, 5000 };
		std::size_t index{};
		bool Due(std::int64_t ms) noexcept
		{
			if (index >= times.size() || ms < times[index]) return false;
			do {
				++index;
			} while (index < times.size() && ms >= times[index]);
			return ms <= 5250;
		}
		bool Done() const noexcept { return index == times.size(); }
	};
}
