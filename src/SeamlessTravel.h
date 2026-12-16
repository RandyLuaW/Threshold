#pragma once

#include <RE/Skyrim.h>

#include <cstdint>

namespace Portal::SeamlessTravel
{
	struct CrossingSpec
	{
		RE::FormID   doorID = 0;
		RE::FormID   sourceDoorID = 0;
		RE::FormID   destCellID = 0;
		bool         exactWalkThrough = false;
		RE::NiPoint3 arrivalWorldPos{};
		float        arrivalYaw = 0.0f;
		std::uint32_t weatherView = 0;
	};

	[[nodiscard]] bool InstallHooks();
	[[nodiscard]] bool HooksReady() noexcept;
	[[nodiscard]] bool EndOfFrameHooked() noexcept;

	// M1 fallback: queues a marker teleport at end of current frame.
	void RequestDoorTransition(RE::FormID a_doorID, RE::FormID a_destCellID, RE::FormID a_sourceDoorID = 0);

	// M2: queues a continuous walk-through teleport preserving mapped doorway position and yaw.
	void RequestCrossing(const CrossingSpec& a_spec);

	[[nodiscard]] bool HasPendingTrip() noexcept;
	[[nodiscard]] bool ShouldSuppressPostCutEcho(RE::FormID a_doorID, RE::FormID a_sourceDoorID, RE::FormID a_hostCellID, std::uint32_t a_policyFlags) noexcept;

	// Cancels pending crossing state on game load / reset.
	void ForgetTrip();

	// Spreads world light updates over frames following arrival.
	[[nodiscard]] bool ConsumeArrivalFrame() noexcept;
}
