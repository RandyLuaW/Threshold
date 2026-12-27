#pragma once

#include "CityGate.h"
#include <RE/Skyrim.h>

#include <cstdint>
#include <vector>

namespace Portal::MotionProbe { struct Frame; }
struct LoadingFlowDoorContext;
struct LoadingFlowTransitionEvent;

namespace Portal::RemoteCellLite
{
	// Installs hooks needed for private background cell attachment & zero-rebuild room/exterior handover:
	//   UnloadHook (SE 13623 / AE 13721), AttachGraphHook (18518/18976),
	//   RoomAttachHook + RoomFinishHook (13171/13316), GridReadyHook (13172/13317).
	[[nodiscard]] bool InstallHooks();
	[[nodiscard]] bool HooksReady() noexcept;
	[[nodiscard]] bool ExteriorSupported() noexcept;

	// True if `a_cell` is a valid non-current interior cell eligible for background attachment.
	[[nodiscard]] bool Attachable(const RE::TESObjectCELL* a_cell);

	// Attaches `a_cell` onto a private scene root (`Max = 1`), keeping lights isolated and
	// promoting living actors to high AI process so they are populated before arrival.
	bool Attach(RE::TESObjectCELL* a_cell, RE::FormID a_doorID);

	// R9-Phase 1: Attaches the 3x3 exterior cell block around `(a_gx, a_gy)` in `a_worldSpace`
	// onto a private scene root, builds land meshes, and streams persistent references inside the block.
	bool AttachExterior(RE::TESObjectREFR* a_sourceDoor, RE::TESWorldSpace* a_worldSpace, std::int16_t a_gx, std::int16_t a_gy,
	                    bool* a_startedWarmSwitch = nullptr);
	[[nodiscard]] bool HoldingCityGate() noexcept;
	[[nodiscard]] CityGate::Link HeldCityGate() noexcept;
	[[nodiscard]] bool MatchesCityGate(RE::PlayerCharacter* player, RE::TESObjectREFR* door);

	// Per-frame tick (main thread): checks health, adopts late lights, streams persistent refs, monitors queued refs.
	void Update(float a_delta);

	// End-of-frame tick only for a ready, unmerged interior with its own enabled Havok world.
	void StepAtEndOfFrame();

	// Releases held space:
	//   a_handOver == true : interior -> keptRoot for RoomAttachHook; exterior -> objRoot for GridReadyHook.
	//   a_handOver == false: detaches back to engine unattached state. By default (a_immediate == false)
	//                        defers DetachCell to EndOfFrame once load queues drain, avoiding mid-frame
	//                        teardown races with loader/lighting jobs; set a_immediate == true when the
	//                        engine is immediately entering this cell or opening a load screen.
	void Release(bool a_handOver, bool a_immediate = false, const LoadingFlowDoorContext* a_hostGate = nullptr);
	void ObserveGateTransition(const LoadingFlowTransitionEvent& event);
	void CancelGateFallback() noexcept;

	// Drains deferred cell detaches safely at EndOfFrame (or forces all immediately on load/reset).
	void FlushPendingDetaches(bool a_forceAll = false);

	// Immediately detaches a specific cell if it is currently queued for deferred detach (e.g. player
	// activated a door leading straight into that cell).
	void FlushPendingDetachFor(RE::FormID a_cellID);

	// Correlate a manual fallback with a recent speculative exterior switch. Diagnostics only.
	void ObserveSwitchFallback(RE::FormID a_host, RE::FormID a_door);

	// Failsafe cleanup if a handed room or exterior block was queued for teleport but not consumed.
	void ReturnHandedRoom();

	// Called right after ProcessTeleportHook completes: reconciles handed exterior cells against TES::gridCells
	// and hangs any borrowed persistent 3D references that were left unparented on arrival.
	void OnTeleportArrived(RE::PlayerCharacter* a_player);

	[[nodiscard]] RE::TESObjectCELL*                     HeldCell() noexcept;
	[[nodiscard]] RE::FormID                             HeldDoor() noexcept;
	bool                                                 RetargetHeldDoor(RE::TESObjectREFR* a_door);
	[[nodiscard]] bool                                   HeldIsExterior() noexcept;
	[[nodiscard]] RE::TESWorldSpace*                     HeldWorldSpace() noexcept;
	[[nodiscard]] bool                                   HoldsExteriorGrid(const RE::TESWorldSpace* a_ws, std::int16_t a_gx, std::int16_t a_gy) noexcept;
	[[nodiscard]] RE::TESObjectCELL*                     FindHeldExteriorCell(const RE::TESWorldSpace* a_ws, std::int16_t a_gx, std::int16_t a_gy) noexcept;
	[[nodiscard]] bool                                   IsPreviewPhysicsActive(const RE::TESObjectCELL* a_cell) noexcept;
	[[nodiscard]] bool                                   IsReady() noexcept;
	[[nodiscard]] bool                                   Holds(const RE::TESObjectCELL* a_cell) noexcept;
	[[nodiscard]] bool                                   HasHandedDestination() noexcept;
	[[nodiscard]] bool                                   SettingsBusy() noexcept;
	[[nodiscard]] const std::vector<RE::TESObjectCELL*>& HandedExterior() noexcept;
	[[nodiscard]] double                                 ElapsedAttachMs() noexcept;

	// Milestone 2 + R9-Phase 1: live world-merge & room/actor visibility helpers
	[[nodiscard]] bool            MergeToWorld(const RE::NiTransform& a_toSource, RE::TESObjectCELL* a_hostCell, RE::TESObjectREFR* a_sourceDoor);
	void                          UnmergeFromWorld();
	[[nodiscard]] bool            IsMerged() noexcept;
	[[nodiscard]] RE::NiAVObject* MergedRoot() noexcept;

	// M4j: Arms or refreshes post-cut scene motion-vector convergence (full arrival flatten + unpaused
	// static/precombine settle window so delayed SkyrimPrecombines chunk re-attaches never poison DLSS-G/NR).
	void ArmPostCutMotionSettle(bool a_fullFlatten) noexcept;
	// Only the first outer world view on the player update thread may take a missing player pass.
	MotionProbe::Frame PrepareWorldMotion();
	void ResetPostCutMotionState() noexcept;
}
