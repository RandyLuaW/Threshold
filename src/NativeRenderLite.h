#pragma once

#include "DoorwayCull.h"
#include "FrameClip.h"
#include <RE/Skyrim.h>

#include <cstdint>

namespace Portal::NativeRenderLite
{
	struct DoorwayMaskSpec
	{
		RE::NiPoint3       center{};
		RE::NiPoint3       inward{ 0.0f, 1.0f, 0.0f };  // points from host space into merged space
		RE::NiPoint3       right{ 1.0f, 0.0f, 0.0f };
		RE::NiPoint3       up{ 0.0f, 0.0f, 1.0f };
		float              halfWidth = 48.0f;
		float              halfHeight = 96.0f;
		RE::NiAVObject*    mergedRoot = nullptr;
		RE::NiAVObject*    distantRoot = nullptr;
		RE::NiPoint3       distantPoint{}, distantNormal{};
		bool               isExterior = false;
		std::uint32_t      weatherView = 0;
		RE::NiMatrix3      toSourceRotate{};            // rotates destination/exterior vectors into host space
		RE::NiPoint3       toSourceTranslate{};         // translates rotated destination/exterior positions into host space
		RE::TESWorldSpace* worldSpace = nullptr;
	};

	struct CullFrame
	{
		const RE::NiAVObject* mergedRoot = nullptr;
		const RE::NiAVObject* distantRoot = nullptr;
		bool                  active = false;
		bool                  doorVisible = true;
		bool                  subFrustumValid = false;
		DoorwayCull::Plane    planes[5]{};
	};

	void               InstallPreD3DHooks();
	[[nodiscard]] bool InstallHooks();
	[[nodiscard]] bool Ready() noexcept;

	[[nodiscard]] bool InteriorMaskActive(const RE::NiAVObject* root) noexcept;

	[[nodiscard]] bool InteriorActorInDoor(const RE::NiAVObject* root, const RE::NiCamera* camera,
		const RE::NiBound& bound) noexcept;

	[[nodiscard]] std::uint64_t DoorGeneration() noexcept;
	[[nodiscard]] std::uint32_t MainCullSeq() noexcept;
	[[nodiscard]] CullFrame     BeginCullFrame(const RE::NiAVObject* root, const RE::BSCullingProcess* process) noexcept;
	[[nodiscard]] CullFrame     LastMainCull(const RE::NiAVObject* root) noexcept;
	void                        RecordEarlyCull(bool wholeDoorway) noexcept;

	void SetDoor(const DoorwayMaskSpec& a_spec, const FrameClip::Alternative& probe);
	void ClearDoor();
	void ResetSessionState() noexcept;

	// Resets previousPosAdjust and previousViewProjMatrixUnjittered on RendererShadowState to
	// match current values so TAA/DLSS/CommunityShaders see zero velocity on cut arrival.
	void SnapShadowStateMotionVectors() noexcept;

	void LogAndResetStats();
}
