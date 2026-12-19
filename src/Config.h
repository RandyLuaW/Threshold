#pragma once

#include <cstdint>
#include <iosfwd>

namespace Portal::Config
{
	struct Settings
	{
		bool  enabled = true;
		bool  intentPreAttach = true;
		bool  banneredMareHostExit = true;
		bool  keepInnDoorManager = false;  // Only the matching front door opts in via INI.
		bool  skipArcadiaWithAssetDoctor = true;
		float preAttachDistance = 350.0f;
		float detachDistance = 550.0f;
		float requestedDetach = 550.0f;
		float preAttachMinDot = 0.45f;
		float preAttachHoldSec = 0.15f;
		// M3g: settle delay before switching away from an already-held pre-attached room (0 disables extra delay).
		float candidateSettleSec = 0.40f;
		bool  returnDoorGaze = false;
		bool  deferColdWater = false;
		bool  restoreSweptWater = false;
		bool  bufferSwitchPress = false;
		bool  exteriorSwitchDebounce = false;  // Opt in through the r4 INI. Old INIs retain the r3 timing.
		float readyQuietSec = 0.35f;
		float stuckTimeoutSec = 5.0f;
		bool  allowExteriorToInterior = true;
		bool  allowInteriorToInterior = true;
		// R9-Phase 1: Interior -> Exterior 3x3 pre-attach, live doorway merge, and grid handover.
		bool  allowInteriorToExterior = true;
		bool  recoverColdCityGates = false;
		bool  recoverCityGateFallback = false;
		bool  cityGateVisibleSlots = false;
		bool  cityGateDistantLOD = false;
		bool  whiterunGateGroundAlign = false;
		bool  allowCityGates = false;  // Missing key keeps the r11 route.
		float exteriorPreAttachDistance = 1200.0f;
		float exteriorDetachDistance = 1800.0f;
		float requestedExteriorDetach = 1800.0f;
		bool  handOverExterior = true;
		bool  skipWaitForLoads = true;
		bool  skipAutosave = true;
		bool  skipExtraFrame = true;
		bool  skipPathingWait = true;
		bool  skipLoadScreenClose = true;
		bool  spreadLights = true;
		bool  resetSMP = true;
		bool  shieldWithLoadingFlow = false;
		bool  verboseLog = false;
		bool  traceFrameClip = false;
		bool  riverwoodFrame = false;
		bool  innGrounding = false;
		bool  stepInnFrontPreview = false;
		bool  fullRoomPhysics = false;
		bool  stepInnStreetPreview = false;
		bool  keepInnExitManager = false;
		bool  traceInnDoor = false;
		bool  skipVerticalDoors = false;
		bool  traceInnGrounding = false;
		bool  traceInteriorActors = false;
		bool  gpuMotionProbe = false;
		bool  openShaders227 = false;
		bool  dialWeatherPreview = false;
		bool  traceDoorWeather = false;
		bool  worldMotionFallback = false;
		bool  sparseMotionTraversal = false;
		bool  recoverColdStatics = false;
		bool  recoverBorrowedModels = false;
		bool  recoverColdTrees = false;
		bool  recoverColdWaterActivators = false;

		// Milestone 2: live doorway opening, merged cell rendering, and walk-through trigger
		bool  enableLiveDoorway = true;
		bool  nativeClipMask = true;
		bool  roomCullBypass = true;
		bool  animateMergedRefs = true;
		bool  showMergedActors = true;
		bool  interiorActorAperture = false;
		bool  interiorActorPreviewCull = false;
		bool  showExteriorSky = true;
		// M4c: exterior distant LOD, outdoor lighting swap and doorway sky backdrop.
		bool  showExteriorLOD = true;
		bool  exteriorLightingSwap = true;
		bool  doorwaySkyBackdrop = true;
		bool  requestedExteriorStep = false;  // Log legacy INI intent only.
		static constexpr bool stepExteriorHavok = false;
		float doorOpenDurationSec = 0.35f;
		// F10: many Skyrim doors only crack open in their vanilla "Open" sequence (vanilla hides it behind the
		// fade to black). When the vanilla swing is narrower than doorVanillaKeepDeg we compute a full hinge
		// swing of doorOpenAngleDeg instead. 0 keeps the vanilla pose always.
		float doorOpenAngleDeg = 90.0f;
		float doorVanillaKeepDeg = 60.0f;
		float crossThreshold = -6.0f;
		// F6: engine OnActivate echoes were measured at 0.60 s and 1.00 s; 0 disables echo filtering.
		float toggleCooldownSec = 1.2f;

		// F5: self-check that disables the native doorway clip mask when the clip planes degenerate.
		// F5 note: a healthy doorway measured whole/(whole+cut) ~= 0.5, a broken one ~= 0.95, so the old 0.5
		// default false-positived on the first test and killed the mask for the whole session.
		bool          autoFallbackClipMask = true;
		float         clipAutoFallbackRatio = 0.92f;
		std::uint32_t clipAutoFallbackWindows = 3;
	};

	inline constexpr char IniPath[] = "Data/SKSE/Plugins/Threshold.ini";
	inline constexpr char LangPath[] = "Data/SKSE/Plugins/Threshold_Lang.ini";
	bool Parse(std::istream& input, Settings& out);
	void Publish(const Settings& settings);
	void Load();
	Settings Get() noexcept;
}
