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

	void OnGameLoadOrReset();
}
