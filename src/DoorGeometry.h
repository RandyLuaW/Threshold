#pragma once

#include "FrameClip.h"
#include <RE/Skyrim.h>

#include <cstdint>
#include <vector>

namespace Portal::DoorGeometry
{
	// Physical sanity limits (Skyrim units). Only verified city gate vertices can use
	// CityGate::VertexHalfWidthLimit. Bounds fallbacks always use the ordinary limits.
	inline constexpr float kMaxApertureHalfWidth = 200.0f;
	inline constexpr float kMaxApertureHalfHeight = 300.0f;
	inline constexpr float kMaxApertureHalfDepth = 100.0f;

	enum class ApertureSource : std::uint8_t
	{
		kDefault = 0,      // hard-coded fallback (door position + defaults)
		kVertices = 1,     // measured from decoded float32 vertices
		kWorldBounds = 2   // measured from worldBound spheres after a vertex decode rejection
	};

	struct DoorwayAperture
	{
		RE::NiPoint3    center{};
		RE::NiPoint3    inward{ 0.0f, 1.0f, 0.0f };
		RE::NiPoint3    right{ 1.0f, 0.0f, 0.0f };
		RE::NiPoint3    up{ 0.0f, 0.0f, 1.0f };
		float           halfWidth = 48.0f;
		float           halfHeight = 96.0f;
		float           halfDepth = 16.0f;
		ApertureSource  source = ApertureSource::kDefault;
		bool            valid = false;
	};

	struct DoorPairMapping
	{
		FrameClip::Alternative probe{};
		RE::FormID      sourceDoorID = 0;
		RE::FormID      linkedDoorID = 0;
		RE::NiTransform toLinked{};
		RE::NiTransform previewToSource{};  // Visual Z may follow the two landings. Crossing uses toLinked.
		DoorwayAperture aperture{};
		RE::NiPoint3    linkedCenter{};
		RE::NiPoint3    linkedInward{};
		float           yawDelta = 0.0f;
		bool            valid = false;
	};

	[[nodiscard]] bool           LiesFlat(RE::TESObjectREFR* a_door);
	[[nodiscard]] bool           CanAnimateOpen(RE::TESObjectREFR* a_door);
	[[nodiscard]] DoorPairMapping ComputeMapping(RE::TESObjectREFR* a_sourceDoor, RE::TESObjectREFR* a_linkedDoor);

	// Begins opening a ready door cleanly in memory (no OpenState or save mutation).
	// Returns false if the door geometry has no valid open animation or bounds.
	bool BeginOpen(RE::TESObjectREFR* a_sourceDoor, RE::TESObjectREFR* a_linkedDoor, float a_durationSec);

	// Begins closing an already-open door; when finished it restores pristine state automatically.
	void BeginClose(float a_durationSec);

	// Advances open/close animation; returns true while door remains open or animating.
	bool Tick(float a_dtSec);

	// Restores all edited transforms, flags, DoorToBlack culls, and Havok collision immediately.
	// When a_deferLinkedDoor is true, destination-side culls and leaf collisions remain suppressed
	// until TickPendingLinkedRestore() sees the player and camera clear the arrived doorway.
	void RestorePristine(bool a_deferLinkedDoor = false);

	// F11: Seamless cut boundary split so source door leaves & DoorToBlack stay visually open until
	// ProcessTeleport finishes switching cells, while source-side Havok collisions are restored
	// before the source cell unloads and linked-side suppression is carried into g_pendingLinked.
	void PrepareForSeamlessCut();
	void FinishSeamlessCut();
	void ReassertPendingLinkedHidden();

	void TickPendingLinkedRestore(RE::PlayerCharacter* a_player, float a_dtSec);
	void ClearPendingLinkedRestore();
	void ObserveInnExit(RE::TESObjectREFR* door, const char* event);

	[[nodiscard]] bool                    IsOpenOrOpening() noexcept;
	[[nodiscard]] bool                    IsClosing() noexcept;
	[[nodiscard]] bool                    IsFullyClosed() noexcept;
	[[nodiscard]] float                   Fraction() noexcept;
	[[nodiscard]] RE::FormID              ActiveDoorID() noexcept;
	[[nodiscard]] const DoorPairMapping*  ActiveMapping() noexcept;
	[[nodiscard]] bool                    IsExemptDoorLeaf(const RE::NiAVObject* a_object) noexcept;

	// True when the active doorway aperture passed the physical sanity limits (F3 defence-in-depth).
	[[nodiscard]] bool                    ActiveApertureIsSane() noexcept;
}
