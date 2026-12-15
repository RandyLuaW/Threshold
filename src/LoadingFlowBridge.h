#pragma once

#include "LoadingFlowApi.h"

#include <cstdint>

namespace Portal::Bridge
{
	using InterceptorFn = bool (*)(const LoadingFlowDoorContext& a_ctx);
	using TransitionFn = void (*)(const LoadingFlowTransitionEvent& a_event);

	// Looks up LoadingFlow.dll exports and verifies API >= 1.
	// Never crashes if LoadingFlow.dll is absent or older (v1.3.5 without API).
	[[nodiscard]] bool Bind(InterceptorFn a_interceptor, TransitionFn a_listener);
	void               Shutdown();

	[[nodiscard]] bool          IsBound() noexcept;
	[[nodiscard]] std::uint32_t ApiVersion() noexcept;
	[[nodiscard]] std::uint32_t GetStateFlags() noexcept;
	[[nodiscard]] std::uint32_t GetCellLoadTimeMs(std::uint32_t a_cellFormID) noexcept;
	[[nodiscard]] bool          QueryDoorPolicy(std::uint32_t a_doorFormID, LoadingFlowDoorContext& a_outCtx) noexcept;
	bool                        TriggerDoorTransition(std::uint32_t a_doorFormID, std::uint32_t a_flags) noexcept;
	bool                        ArmExternalTransition(std::uint32_t a_destCellFormID, std::uint32_t a_doorFormID, std::uint32_t a_flags) noexcept;
	bool                        DisarmTransition(const char* a_reason) noexcept;
}
