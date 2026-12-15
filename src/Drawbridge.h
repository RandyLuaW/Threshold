#pragma once

#include "CityGate.h"

#include <cstdint>
#include <string_view>

namespace Portal::Drawbridge
{
	using ID = std::uint32_t;
	inline constexpr ID kCell = 0x95FC, kWall = 0x424E7;
	inline constexpr ID kBefore = 0x6A167, kAfter = 0x17055, kBase = 0x6A166;

	[[nodiscard]] constexpr bool Exit(ID world, ID center, ID source) noexcept
	{
		return world == CityGate::kTamriel && center == kCell && source == 0x1B1F3;
	}

	[[nodiscard]] constexpr bool Variant(ID id) noexcept
	{
		return id == kBefore || id == kAfter;
	}

	[[nodiscard]] constexpr bool DeckShape(std::string_view name) noexcept
	{
		return name == "WoodBridge01" || name.starts_with("WoodBridge01:");
	}
}
