#pragma once

#include <cstddef>
#include <cstdint>

namespace Portal::PreviewPhysics
{
	// Match Skyrim.esm cells for routing and the exact door pair for animation.
	struct WhiterunTest
	{
		static constexpr std::uint32_t inn = 0x0001605E;
		static constexpr std::uint32_t shop = 0x000165B6;
		static constexpr std::uint32_t front = 0x0001A6F4;
		bool hostExit, skipShop, assetDoctor;

		[[nodiscard]] static constexpr bool KeepManager(bool enabled, std::uint32_t source,
			std::uint32_t linked, std::uint32_t base, std::size_t leaves, std::size_t controllers,
			unsigned managers, unsigned writers) noexcept
		{
			return enabled && source == front && linked == 0x00016072 && base == 0x000252C7 &&
			       leaves == 2 && controllers == 2 && managers == 1 && writers == 1;
		}

		[[nodiscard]] constexpr bool HostExit(std::uint32_t from, bool toInterior) const noexcept
		{
			return hostExit && from == inn && !toInterior;
		}

		[[nodiscard]] constexpr bool SkipShop(bool fromInterior, std::uint32_t dest) const noexcept
		{
			return skipShop && assetDoctor && !fromInterior && dest == shop;
		}
	};

	// A quiet loading queue cannot establish collision support in an exterior.
	struct Space
	{
		bool exterior;
		bool interiorCell;

		[[nodiscard]] constexpr bool CanPromote() const noexcept { return !exterior && interiorCell; }
		[[nodiscard]] constexpr bool CanStep(bool merged) const noexcept { return CanPromote() && !merged; }
	};
}
