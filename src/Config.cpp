#include "Config.h"

#include <spdlog/spdlog.h>
#include <atomic>
#include <cmath>
#include <mutex>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace logger = spdlog;

namespace Portal::Config
{
	namespace
	{
		Settings g_active{};
		std::mutex g_write;
		std::atomic<std::uint64_t> g_revision{ 1 };

		std::string Trim(std::string_view a_sv)
		{
			std::size_t start = 0;
			while (start < a_sv.size() && std::isspace(static_cast<unsigned char>(a_sv[start]))) {
				++start;
			}
			std::size_t end = a_sv.size();
			while (end > start && std::isspace(static_cast<unsigned char>(a_sv[end - 1]))) {
				--end;
			}
			return std::string{ a_sv.substr(start, end - start) };
		}

		std::string Lower(std::string_view a_sv)
		{
			std::string out(a_sv);
			std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return out;
		}

		bool ParseBool(std::string_view a_val, bool a_fallback)
		{
			const auto s = Lower(Trim(a_val));
			if (s == "1" || s == "true" || s == "yes" || s == "on") {
				return true;
			}
			if (s == "0" || s == "false" || s == "no" || s == "off") {
				return false;
			}
			return a_fallback;
		}

		float ParseFloat(std::string_view a_val, float a_fallback, float a_min, float a_max)
		{
			const auto s = Trim(a_val);
			if (s.empty()) {
				return a_fallback;
			}
			char*      end = nullptr;
			const float v = std::strtof(s.c_str(), &end);
			if (end == s.c_str() || !std::isfinite(v)) {
				return a_fallback;
			}
			return std::clamp(v, a_min, a_max);
		}

		std::uint32_t ParseUInt(std::string_view a_val, std::uint32_t a_fallback, std::uint32_t a_min, std::uint32_t a_max)
		{
			const auto s = Trim(a_val);
			if (s.empty()) {
				return a_fallback;
			}
			char*      end = nullptr;
			const long v = std::strtol(s.c_str(), &end, 10);
			if (end == s.c_str()) {
				return a_fallback;
			}
			return static_cast<std::uint32_t>(std::clamp<long>(v, static_cast<long>(a_min), static_cast<long>(a_max)));
		}
	}

	bool Parse(std::istream& in, Settings& out)
	{
		out = {};
		bool first = true;
		std::string section;
		std::string line;
		while (std::getline(in, line)) {
			if (first && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
			first = false;
			if (const auto semi = line.find_first_of(";#"); semi != std::string::npos) {
				line.resize(semi);
			}
			line = Trim(line);
			if (line.empty()) {
				continue;
			}
			if (line.front() == '[' && line.back() == ']') {
				section = Lower(Trim(std::string_view(line).substr(1, line.size() - 2)));
				continue;
			}
			const auto eq = line.find('=');
			if (eq == std::string::npos) {
				continue;
			}
			const auto key = Lower(Trim(std::string_view(line).substr(0, eq)));
			const auto val = Trim(std::string_view(line).substr(eq + 1));

			if (section == "general") {
				if (key == "benabled") {
					out.enabled = ParseBool(val, out.enabled);
				} else if (key == "briverwoodframe") {
					out.riverwoodFrame = ParseBool(val, false);
				} else if (key == "binngrounding") {
					out.innGrounding = ParseBool(val, false);
				} else if (key == "btraceinngrounding") {
					out.traceInnGrounding = ParseBool(val, false);
				} else if (key == "btraceframeclip") {
					out.traceFrameClip = ParseBool(val, out.traceFrameClip);
				} else if (key == "bverboselog") {
					out.verboseLog = ParseBool(val, out.verboseLog);
				} else if (key == "btraceinterioractors") {
					out.traceInteriorActors = ParseBool(val, out.traceInteriorActors);
				} else if (key == "bopenshaders227") {
					out.openShaders227 = ParseBool(val, out.openShaders227);
				} else if (key == "bdialweatherpreview") {
					out.dialWeatherPreview = ParseBool(val, out.dialWeatherPreview);
				} else if (key == "btracedoorweather") {
					out.traceDoorWeather = ParseBool(val, out.traceDoorWeather);
				} else if (key == "bgpumotionprobe") {
					out.gpuMotionProbe = ParseBool(val, out.gpuMotionProbe);
				} else if (key == "bworldmotionfallback") {
					out.worldMotionFallback = ParseBool(val, out.worldMotionFallback);
				} else if (key == "bsparsemotiontraversal") {
					out.sparseMotionTraversal = ParseBool(val, out.sparseMotionTraversal);
				} else if (key == "brecovercoldstatics") {
					out.recoverColdStatics = ParseBool(val, out.recoverColdStatics);
				} else if (key == "brecoverborrowedmodels") {
					out.recoverBorrowedModels = ParseBool(val, out.recoverBorrowedModels);
				} else if (key == "brecovercoldtrees") {
					out.recoverColdTrees = ParseBool(val, out.recoverColdTrees);
				} else if (key == "brecovercoldwateractivators") {
					out.recoverColdWaterActivators = ParseBool(val, out.recoverColdWaterActivators);
				}
			} else if (section == "preattach") {
				if (key == "bintentpreattach") {
					out.intentPreAttach = ParseBool(val, out.intentPreAttach);
				} else if (key == "bstepinnfrontpreview") {
					out.stepInnFrontPreview = ParseBool(val, false);
				} else if (key == "bfullroomphysics") {
					out.fullRoomPhysics = ParseBool(val, false);
				} else if (key == "bstepinnstreetpreview") {
					out.stepInnStreetPreview = ParseBool(val, false);
				} else if (key == "bkeepinnexitmanager") {
					out.keepInnExitManager = ParseBool(val, false);
				} else if (key == "btraceinndoor") {
					out.traceInnDoor = ParseBool(val, false);
				} else if (key == "bskipverticaldoors") {
					out.skipVerticalDoors = ParseBool(val, false);
				} else if (key == "bbanneredmarehostexit") {
					out.banneredMareHostExit = ParseBool(val, out.banneredMareHostExit);
				} else if (key == "bkeepinndoormanager") {
					out.keepInnDoorManager = ParseBool(val, out.keepInnDoorManager);
				} else if (key == "bskiparcadiawithassetdoctor") {
					out.skipArcadiaWithAssetDoctor = ParseBool(val, out.skipArcadiaWithAssetDoctor);
				} else if (key == "fpreattachdistance") {
					out.preAttachDistance = ParseFloat(val, out.preAttachDistance, 64.0f, 1200.0f);
				} else if (key == "fdetachdistance") {
					out.detachDistance = ParseFloat(val, out.detachDistance, 128.0f, 2000.0f);
				} else if (key == "fpreattachmindot") {
					out.preAttachMinDot = ParseFloat(val, out.preAttachMinDot, -1.0f, 0.99f);
				} else if (key == "fpreattachholdsec") {
					out.preAttachHoldSec = ParseFloat(val, out.preAttachHoldSec, 0.0f, 2.0f);
				} else if (key == "fcandidatesettlesec") {
					out.candidateSettleSec = ParseFloat(val, out.candidateSettleSec, 0.0f, 5.0f);
				} else if (key == "brestoresweptwater") {
					out.restoreSweptWater = ParseBool(val, out.restoreSweptWater);
				} else if (key == "bdefercoldwater") {
					out.deferColdWater = ParseBool(val, out.deferColdWater);
				} else if (key == "bbufferswitchpress") {
					out.bufferSwitchPress = ParseBool(val, out.bufferSwitchPress);
				} else if (key == "breturndoorgaze") {
					out.returnDoorGaze = ParseBool(val, out.returnDoorGaze);
				} else if (key == "bexteriorswitchdebounce") {
					out.exteriorSwitchDebounce = ParseBool(val, out.exteriorSwitchDebounce);
				} else if (key == "freadyquietsec") {
					out.readyQuietSec = ParseFloat(val, out.readyQuietSec, 0.05f, 3.0f);
				} else if (key == "fstucktimeoutsec") {
					out.stuckTimeoutSec = ParseFloat(val, out.stuckTimeoutSec, 1.0f, 15.0f);
				} else if (key == "ballowexteriortointerior") {
					out.allowExteriorToInterior = ParseBool(val, out.allowExteriorToInterior);
				} else if (key == "ballowinteriortointerior") {
					out.allowInteriorToInterior = ParseBool(val, out.allowInteriorToInterior);
				} else if (key == "ballowinteriortoexterior") {
					out.allowInteriorToExterior = ParseBool(val, out.allowInteriorToExterior);
				} else if (key == "bcitygatevisibleslots") {
					out.cityGateVisibleSlots = ParseBool(val, out.cityGateVisibleSlots);
				} else if (key == "bcitygatedistantlod") {
					out.cityGateDistantLOD = ParseBool(val, out.cityGateDistantLOD);
				} else if (key == "bwhiterungategroundalign") {
					out.whiterunGateGroundAlign = ParseBool(val, out.whiterunGateGroundAlign);
				} else if (key == "brecovercoldcitygates") {
					out.recoverColdCityGates = ParseBool(val, out.recoverColdCityGates);
				} else if (key == "brecovercitygatefallback") {
					out.recoverCityGateFallback = ParseBool(val, out.recoverCityGateFallback);
				} else if (key == "ballowcitygates") {
					out.allowCityGates = ParseBool(val, out.allowCityGates);
				} else if (key == "fexteriorpreattachdistance") {
					out.exteriorPreAttachDistance = ParseFloat(val, out.exteriorPreAttachDistance, 128.0f, 4000.0f);
				} else if (key == "fexteriordetachdistance") {
					out.exteriorDetachDistance = ParseFloat(val, out.exteriorDetachDistance, 256.0f, 5000.0f);
				} else if (key == "bhandoverexterior") {
					out.handOverExterior = ParseBool(val, out.handOverExterior);
				}
			} else if (section == "travel") {
				if (key == "bskipwaitforloads") {
					out.skipWaitForLoads = ParseBool(val, out.skipWaitForLoads);
				} else if (key == "bskipautosave") {
					out.skipAutosave = ParseBool(val, out.skipAutosave);
				} else if (key == "bskipextraframe") {
					out.skipExtraFrame = ParseBool(val, out.skipExtraFrame);
				} else if (key == "bskippathingwait") {
					out.skipPathingWait = ParseBool(val, out.skipPathingWait);
				} else if (key == "bskiploadscreenclose") {
					out.skipLoadScreenClose = ParseBool(val, out.skipLoadScreenClose);
				} else if (key == "bspreadlights") {
					out.spreadLights = ParseBool(val, out.spreadLights);
				} else if (key == "bresetsmp") {
					out.resetSMP = ParseBool(val, out.resetSMP);
				} else if (key == "bshieldwithloadingflow") {
					out.shieldWithLoadingFlow = ParseBool(val, out.shieldWithLoadingFlow);
				}
			} else if (section == "portalm2") {
				if (key == "benablelivedoorway") {
					out.enableLiveDoorway = ParseBool(val, out.enableLiveDoorway);
				} else if (key == "bnativeclipmask") {
					out.nativeClipMask = ParseBool(val, out.nativeClipMask);
				} else if (key == "broomcullbypass") {
					out.roomCullBypass = ParseBool(val, out.roomCullBypass);
				} else if (key == "banimatemergedrefs") {
					out.animateMergedRefs = ParseBool(val, out.animateMergedRefs);
				} else if (key == "bshowmergedactors") {
					out.showMergedActors = ParseBool(val, out.showMergedActors);
				} else if (key == "binterioractorpreviewcull") {
					out.interiorActorPreviewCull = ParseBool(val, out.interiorActorPreviewCull);
				} else if (key == "binterioractoraperture") {
					out.interiorActorAperture = ParseBool(val, out.interiorActorAperture);
				} else if (key == "bshowexteriorsky") {
					out.showExteriorSky = ParseBool(val, out.showExteriorSky);
				} else if (key == "bshowexteriorlod") {
					out.showExteriorLOD = ParseBool(val, out.showExteriorLOD);
				} else if (key == "bexteriorlightingswap") {
					out.exteriorLightingSwap = ParseBool(val, out.exteriorLightingSwap);
				} else if (key == "bdoorwayskybackdrop") {
					out.doorwaySkyBackdrop = ParseBool(val, out.doorwaySkyBackdrop);
				} else if (key == "bstepexteriorhavok") {
					out.requestedExteriorStep = ParseBool(val, out.requestedExteriorStep);
				} else if (key == "fdooropendurationsec") {
					out.doorOpenDurationSec = ParseFloat(val, out.doorOpenDurationSec, 0.05f, 3.0f);
				} else if (key == "fdooropenangledeg") {
					out.doorOpenAngleDeg = ParseFloat(val, out.doorOpenAngleDeg, 0.0f, 170.0f);
				} else if (key == "fdoorvanillakeepdeg") {
					out.doorVanillaKeepDeg = ParseFloat(val, out.doorVanillaKeepDeg, 0.0f, 170.0f);
				} else if (key == "fcrossthreshold") {
					out.crossThreshold = ParseFloat(val, out.crossThreshold, -48.0f, 32.0f);
				} else if (key == "ftogglecooldownsec") {
					out.toggleCooldownSec = ParseFloat(val, out.toggleCooldownSec, 0.0f, 5.0f);
				} else if (key == "bautofallbackclipmask") {
					out.autoFallbackClipMask = ParseBool(val, out.autoFallbackClipMask);
				} else if (key == "fclipautofallbackratio") {
					out.clipAutoFallbackRatio = ParseFloat(val, out.clipAutoFallbackRatio, 0.05f, 1.0f);
				} else if (key == "iclipautofallbackwindows") {
					out.clipAutoFallbackWindows = ParseUInt(val, out.clipAutoFallbackWindows, 1u, 20u);
				}
			}
		}

		out.fullRoomPhysics = out.fullRoomPhysics && out.stepInnFrontPreview;
		out.stepInnStreetPreview = out.stepInnStreetPreview && !out.banneredMareHostExit;
		if (out.stepInnFrontPreview || out.stepInnStreetPreview) out.innGrounding = false;
		out.requestedDetach = out.detachDistance;
		out.requestedExteriorDetach = out.exteriorDetachDistance;
		if (out.detachDistance < out.preAttachDistance + 80.0f) {
			out.detachDistance = out.preAttachDistance + 80.0f;
		}
		if (out.exteriorDetachDistance < out.exteriorPreAttachDistance + 200.0f) {
			out.exteriorDetachDistance = out.exteriorPreAttachDistance + 200.0f;
		}
		return !in.bad() && in.eof();
	}

	void Publish(const Settings& settings)
	{
		std::scoped_lock lock(g_write);
		g_active = settings;
		g_revision.fetch_add(1, std::memory_order_release);
	}

	Settings Get() noexcept
	{
		// Render callbacks and the player update can overlap. Refresh the
		// per-thread copy only after publication, never expose a mutable reference.
		thread_local std::uint64_t revision{};
		thread_local Settings view{};
		if (revision != g_revision.load(std::memory_order_acquire)) {
			std::scoped_lock lock(g_write);
			view = g_active;
			revision = g_revision.load(std::memory_order_relaxed);
		}
		return view;
	}

	void Load()
	{
		const std::filesystem::path iniPath{ IniPath };
		std::ifstream in(iniPath);
		Settings cfg{};
		if (!in || !Parse(in, cfg)) {
			logger::warn("[Config] Cannot read {}. Keeping current settings.", iniPath.string());
			return;
		}
		Publish(cfg);
		logger::info("[InnStep] requested={} fullRoom={} hostExit={} innStreet={}",
			cfg.stepInnFrontPreview, cfg.fullRoomPhysics, cfg.banneredMareHostExit, cfg.stepInnStreetPreview);
		logger::info("[DoorPolicy] riverwoodFrame={} traceFrame={} innGrounding={} traceGround={} keepExitManager={} traceDoor={} skipVertical={}",
			cfg.riverwoodFrame, cfg.traceFrameClip, cfg.innGrounding, cfg.traceInnGrounding,
			cfg.keepInnExitManager, cfg.traceInnDoor, cfg.skipVerticalDoors);
		logger::info("[ExteriorSafety] policy promote=false step={} legacyStep={} hostExit={} keepManager={} skipShop={} innStreet={}",
			cfg.stepExteriorHavok, cfg.requestedExteriorStep, cfg.banneredMareHostExit, cfg.keepInnDoorManager, cfg.skipArcadiaWithAssetDoctor,
			cfg.stepInnStreetPreview);
		logger::info("[Config] loaded {} (enabled={} intent={} ext2int={} int2int={} int2ext={} live={} gates={} verbose={})",
			iniPath.string(), cfg.enabled, cfg.intentPreAttach,
			cfg.allowExteriorToInterior, cfg.allowInteriorToInterior, cfg.allowInteriorToExterior,
			cfg.enableLiveDoorway, cfg.allowCityGates, cfg.verboseLog);
		if (cfg.verboseLog) {
			logger::info("[ActorDispatch] enabled={} show={} clip={} aperture5={}", cfg.interiorActorPreviewCull, cfg.showMergedActors, cfg.nativeClipMask, cfg.interiorActorAperture);
			logger::info("[ActorPreview] enabled={} verbose={} gpu={}", cfg.traceInteriorActors, cfg.verboseLog, cfg.gpuMotionProbe);
			logger::info("[Config] detail (dist={:.0f}/{:.0f} extDist={:.0f}/{:.0f} dot>={:.2f} hold={:.2f}s settle={:.2f}s quiet={:.2f}s handExt={} skipAutosave={} shieldLF={} M2[clip={} roomCull={} anim={} actors={} extSky={} extLOD={} extLight={} skyBackdrop={} extHavok={} open={:.2f}s swing={:.0f}deg/keepVanilla>={:.0f}deg cross={:.1f} cooldown={:.2f}s autoFallbackClip={} ratio={:.2f} windows={}])",
				cfg.preAttachDistance, cfg.detachDistance,
				cfg.exteriorPreAttachDistance, cfg.exteriorDetachDistance,
				cfg.preAttachMinDot, cfg.preAttachHoldSec, cfg.candidateSettleSec, cfg.readyQuietSec,
				cfg.handOverExterior, cfg.skipAutosave, cfg.shieldWithLoadingFlow,
				cfg.nativeClipMask, cfg.roomCullBypass,
				cfg.animateMergedRefs, cfg.showMergedActors, cfg.showExteriorSky,
				cfg.showExteriorLOD, cfg.exteriorLightingSwap, cfg.doorwaySkyBackdrop, cfg.stepExteriorHavok,
				cfg.doorOpenDurationSec, cfg.doorOpenAngleDeg, cfg.doorVanillaKeepDeg,
				cfg.crossThreshold,
				cfg.toggleCooldownSec, cfg.autoFallbackClipMask,
				cfg.clipAutoFallbackRatio, cfg.clipAutoFallbackWindows);
			logger::info("[Temporal] worldMotionFallback={} exteriorSwitchDebounce={} gpuMotionProbe={} sparseMotionTraversal={} recoverColdStatics={} recoverColdTrees={} recoverColdWaterActivators={} returnDoorGaze={} deferColdWater={} bufferSwitchPress={} restoreSweptWater={}",
				cfg.worldMotionFallback, cfg.exteriorSwitchDebounce, cfg.gpuMotionProbe,
				cfg.sparseMotionTraversal, cfg.recoverColdStatics,
				cfg.recoverColdTrees, cfg.recoverColdWaterActivators, cfg.returnDoorGaze,
				cfg.deferColdWater, cfg.bufferSwitchPress, cfg.restoreSweptWater);
			logger::info("[CityGate] enabled={}", cfg.allowCityGates);
			logger::info("[GateFallback] enabled={}", cfg.enabled && cfg.allowCityGates && cfg.recoverCityGateFallback);
			logger::info("[BorrowedModel] enabled={}", cfg.enabled && cfg.recoverBorrowedModels);
			logger::info("[GateGround] enabled={}", cfg.allowCityGates && cfg.whiterunGateGroundAlign);
			logger::info("[GateSlots] enabled={} distant={}", cfg.allowCityGates && cfg.cityGateVisibleSlots,
				cfg.allowCityGates && cfg.cityGateDistantLOD && cfg.showExteriorLOD);
			logger::info("[GateModel] enabled={} trace={}", cfg.allowCityGates && cfg.recoverColdCityGates, cfg.verboseLog);
		}
	}
}
