#pragma once

#include "LoadingFlowApi.h"

#include <cstdint>

namespace Portal::Scanner
{
	[[nodiscard]] bool InstallHooks();
	[[nodiscard]] bool HooksReady() noexcept;

	// Registered as LoadingFlow_SetDoorInterceptor callback.
	bool OnDoorIntercept(const LoadingFlowDoorContext& a_ctx);

	// Registered as LoadingFlow_AddTransitionListener callback.
	void OnLoadingFlowTransition(const LoadingFlowTransitionEvent& a_event);

	// Shared live doorway opener for NpcDoor (never touches player hot-cut/fallback paths).
	bool OpenNpcDoor(std::uint32_t a_doorID, std::uint32_t a_peerID);

	void OnGameLoadOrReset();
}
