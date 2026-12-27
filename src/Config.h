#pragma once

#include <atomic>
#include <cstdint>
#include <iosfwd>

namespace Portal::Config
{
	struct Settings
	{
		// [General]
		bool enabled = true;
		bool verboseLog = false;
		bool openShaders227 = true;
		bool dialWeatherPreview = true;
		bool gpuMotionProbe = false;

		// [PreAttach]
		bool  intentPreAttach = true;
		bool  allowExteriorToInterior = true;
		bool  allowInteriorToInterior = true;
		bool  allowInteriorToExterior = true;
		bool  allowCityGates = true;
		bool  skipVerticalDoors = true;
		bool  handOverExterior = true;
		float preAttachDistance = 350.0f;
		float detachDistance = 550.0f;
		float requestedDetach = 550.0f;
		float preAttachMinDot = 0.45f;
		float preAttachHoldSec = 0.15f;
		float candidateSettleSec = 0.40f;
		float readyQuietSec = 0.35f;
		float stuckTimeoutSec = 5.0f;
		float exteriorPreAttachDistance = 1200.0f;
		float exteriorDetachDistance = 1800.0f;
		float requestedExteriorDetach = 1800.0f;

		// [Travel]
		bool skipWaitForLoads = true;
		bool skipAutosave = true;
		bool skipExtraFrame = true;
		bool skipPathingWait = true;
		bool skipLoadScreenClose = true;
		bool spreadLights = true;
		bool resetSMP = true;
		bool shieldWithLoadingFlow = false;

		// [PortalM2]
		bool          enableLiveDoorway = true;
		bool          previewPhysics = true;
		bool          npcDoorTravel = true;
		bool          nativeClipMask = true;
		bool          roomCullBypass = true;
		bool          animateMergedRefs = true;
		bool          showMergedActors = true;
		bool          showExteriorSky = true;
		bool          showExteriorLOD = true;
		bool          exteriorLightingSwap = true;
		bool          doorwaySkyBackdrop = true;
		float         doorOpenDurationSec = 0.35f;
		float         doorOpenAngleDeg = 90.0f;
		float         doorVanillaKeepDeg = 60.0f;
		float         crossThreshold = -6.0f;
		float         toggleCooldownSec = 1.2f;
		bool          autoFallbackClipMask = true;
		float         clipAutoFallbackRatio = 0.92f;
		std::uint32_t clipAutoFallbackWindows = 3;

		// Internalized stable behaviors (always on, no longer exposed as INI micro-toggles).
		static constexpr bool worldMotionFallback = true;
		static constexpr bool sparseMotionTraversal = true;
		static constexpr bool recoverColdStatics = true;
		static constexpr bool recoverBorrowedModels = true;
		static constexpr bool recoverColdTrees = true;
		static constexpr bool deferColdWater = true;
		static constexpr bool restoreSweptWater = true;
		static constexpr bool exteriorSwitchDebounce = true;
		static constexpr bool returnDoorGaze = true;
		static constexpr bool bufferSwitchPress = true;
		static constexpr bool recoverColdCityGates = true;
		static constexpr bool recoverCityGateFallback = true;
		static constexpr bool cityGateVisibleSlots = true;
		static constexpr bool cityGateDistantLOD = true;
		static constexpr bool whiterunGateGroundAlign = true;
		static constexpr bool interiorActorPreviewCull = true;
		static constexpr bool interiorActorAperture = true;
		static constexpr bool riverwoodFrame = true;
		static constexpr bool skipArcadiaWithAssetDoctor = true;
	};

	struct FastFlags
	{
		std::atomic<bool> verboseLog{ false };
		std::atomic<bool> roomCullBypass{ true };
		std::atomic<bool> nativeClipMask{ true };
		std::atomic<bool> exteriorLightingSwap{ true };
		std::atomic<bool> autoFallbackClipMask{ true };
	};
	inline FastFlags g_fast{};

	inline constexpr char IniPath[] = "Data/SKSE/Plugins/Threshold.ini";
	inline constexpr char LangPath[] = "Data/SKSE/Plugins/Threshold_Lang.ini";
	bool Parse(std::istream& input, Settings& out);
	void Publish(const Settings& settings);
	void Load();
	Settings Get() noexcept;
}
