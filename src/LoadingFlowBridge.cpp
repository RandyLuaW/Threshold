#include "LoadingFlowBridge.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <Windows.h>

namespace logger = SKSE::log;

namespace Portal::Bridge
{
	namespace
	{
		struct Exports
		{
			PFN_LoadingFlow_GetApiVersion         getApiVersion = nullptr;
			PFN_LoadingFlow_GetStateFlags         getStateFlags = nullptr;
			PFN_LoadingFlow_GetCellLoadTimeMs     getCellLoadTimeMs = nullptr;
			PFN_LoadingFlow_QueryDoorPolicy       queryDoorPolicy = nullptr;
			PFN_LoadingFlow_SetDoorInterceptor    setDoorInterceptor = nullptr;
			PFN_LoadingFlow_AddTransitionListener addTransitionListener = nullptr;
			PFN_LoadingFlow_RemoveTransitionListener removeTransitionListener = nullptr;
			PFN_LoadingFlow_TriggerDoorTransition triggerDoorTransition = nullptr;
			PFN_LoadingFlow_ArmExternalTransition armExternalTransition = nullptr;
			PFN_LoadingFlow_DisarmTransition      disarmTransition = nullptr;
		} g_fn{};

		bool          g_bound = false;
		std::uint32_t g_apiVersion = 0;
		std::uint32_t g_listenerToken = 0;
		InterceptorFn g_userInterceptor = nullptr;
		TransitionFn  g_userListener = nullptr;

		template <class T>
		bool LoadProc(HMODULE a_mod, const char* a_name, T& a_out)
		{
			a_out = reinterpret_cast<T>(::GetProcAddress(a_mod, a_name));
			if (!a_out) {
				logger::error("[Bridge] Missing export '{}' in LoadingFlow.dll", a_name);
				return false;
			}
			return true;
		}

		bool DoorInterceptorThunk(const LoadingFlowDoorContext* a_ctx, void*)
		{
			if (!a_ctx || !g_userInterceptor) {
				return false;
			}
			return g_userInterceptor(*a_ctx);
		}

		void TransitionEventThunk(const LoadingFlowTransitionEvent* a_event, void*)
		{
			if (a_event && g_userListener) {
				g_userListener(*a_event);
			}
		}
	}

	bool Bind(InterceptorFn a_interceptor, TransitionFn a_listener)
	{
		Shutdown();
		HMODULE mod = ::GetModuleHandleA("LoadingFlow.dll");
		if (!mod) {
			logger::error("[Bridge] LoadingFlow.dll is not loaded -- companion plugin staying in standby mode");
			return false;
		}

		Exports loaded{};
		if (!LoadProc(mod, "LoadingFlow_GetApiVersion", loaded.getApiVersion) ||
			!LoadProc(mod, "LoadingFlow_GetStateFlags", loaded.getStateFlags) ||
			!LoadProc(mod, "LoadingFlow_GetCellLoadTimeMs", loaded.getCellLoadTimeMs) ||
			!LoadProc(mod, "LoadingFlow_QueryDoorPolicy", loaded.queryDoorPolicy) ||
			!LoadProc(mod, "LoadingFlow_SetDoorInterceptor", loaded.setDoorInterceptor) ||
			!LoadProc(mod, "LoadingFlow_AddTransitionListener", loaded.addTransitionListener) ||
			!LoadProc(mod, "LoadingFlow_RemoveTransitionListener", loaded.removeTransitionListener) ||
			!LoadProc(mod, "LoadingFlow_TriggerDoorTransition", loaded.triggerDoorTransition) ||
			!LoadProc(mod, "LoadingFlow_ArmExternalTransition", loaded.armExternalTransition) ||
			!LoadProc(mod, "LoadingFlow_DisarmTransition", loaded.disarmTransition)) {
			logger::error("[Bridge] Installed LoadingFlow.dll lacks Companion API v1 exports (update LoadingFlow.dll from M1 staging)");
			return false;
		}

		const auto ver = loaded.getApiVersion();
		if (ver < LOADINGFLOW_API_VERSION) {
			logger::error("[Bridge] LoadingFlow API version {} < required {}", ver, LOADINGFLOW_API_VERSION);
			return false;
		}

		g_fn = loaded;
		g_apiVersion = ver;
		g_userInterceptor = a_interceptor;
		g_userListener = a_listener;

		if (a_interceptor && !g_fn.setDoorInterceptor(&DoorInterceptorThunk, nullptr)) {
			logger::error("[Bridge] LoadingFlow_SetDoorInterceptor failed");
			return false;
		}
		if (a_listener) {
			g_listenerToken = g_fn.addTransitionListener(&TransitionEventThunk, nullptr);
		}
		g_bound = true;
		logger::info("[Bridge] Bound LoadingFlow.dll Companion API v{} (stateFlags=0x{:X}, listenerToken={})",
			g_apiVersion, g_fn.getStateFlags(), g_listenerToken);
		return true;
	}

	void Shutdown()
	{
		if (g_bound) {
			if (g_fn.setDoorInterceptor) {
				g_fn.setDoorInterceptor(nullptr, nullptr);
			}
			if (g_listenerToken != 0 && g_fn.removeTransitionListener) {
				g_fn.removeTransitionListener(g_listenerToken);
			}
		}
		g_fn = {};
		g_bound = false;
		g_apiVersion = 0;
		g_listenerToken = 0;
		g_userInterceptor = nullptr;
		g_userListener = nullptr;
	}

	bool IsBound() noexcept { return g_bound; }
	std::uint32_t ApiVersion() noexcept { return g_apiVersion; }

	std::uint32_t GetStateFlags() noexcept
	{
		return g_bound && g_fn.getStateFlags ? g_fn.getStateFlags() : 0u;
	}

	std::uint32_t GetCellLoadTimeMs(std::uint32_t a_cellFormID) noexcept
	{
		return g_bound && g_fn.getCellLoadTimeMs ? g_fn.getCellLoadTimeMs(a_cellFormID) : 0u;
	}

	bool QueryDoorPolicy(std::uint32_t a_doorFormID, LoadingFlowDoorContext& a_outCtx) noexcept
	{
		if (!g_bound || !g_fn.queryDoorPolicy) {
			return false;
		}
		a_outCtx = {};
		a_outCtx.structSize = sizeof(LoadingFlowDoorContext);
		return g_fn.queryDoorPolicy(a_doorFormID, &a_outCtx);
	}

	bool TriggerDoorTransition(std::uint32_t a_doorFormID, std::uint32_t a_flags) noexcept
	{
		return g_bound && g_fn.triggerDoorTransition && g_fn.triggerDoorTransition(a_doorFormID, a_flags);
	}

	bool ArmExternalTransition(std::uint32_t a_destCellFormID, std::uint32_t a_doorFormID, std::uint32_t a_flags) noexcept
	{
		return g_bound && g_fn.armExternalTransition && g_fn.armExternalTransition(a_destCellFormID, a_doorFormID, a_flags);
	}

	bool DisarmTransition(const char* a_reason) noexcept
	{
		return g_bound && g_fn.disarmTransition && g_fn.disarmTransition(a_reason);
	}
}
