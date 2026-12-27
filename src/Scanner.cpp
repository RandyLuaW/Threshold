#include "Scanner.h"
#include "CityGateRuntime.h"

#include "Config.h"
#include "DoorGeometry.h"
#include "DoorSwitch.h"
#include "Hooks.h"
#include "LoadingFlowBridge.h"
#include "NativeRenderLite.h"
#include "MotionProbe.h"
#include "NpcDoor.h"
#include "PortalMenu.h"
#include "PreviewPhysics.h"
#include "RemoteCellLite.h"
#include "SeamlessTravel.h"
#include "VerticalDoor.h"
#include "WeatherPreview.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <Windows.h>

#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace logger = SKSE::log;

namespace Portal::Scanner
{
	static bool RouteDoor(const LoadingFlowDoorContext& a_ctx, bool allowBuffer);

	namespace
	{
		using Clock = std::chrono::steady_clock;

		bool          g_hooksInstalled = false;
		bool          g_loggedFirstTick = false;
		bool          g_loggedBadAperture = false;
		RE::FormID         g_candidateDoor = 0;
		RE::FormID         g_candidateDestCell = 0;
		bool               g_candidateIsExterior = false;
		RE::TESWorldSpace* g_candidateWS = nullptr;
		std::int16_t       g_candidateGX = 0;
		std::int16_t       g_candidateGY = 0;
		float              g_candidateHoldSec = 0.0f;
		bool               g_npcCandidate = false;
		DoorSwitch         g_switchDelay{};
		ReturnGaze         g_returnGaze{};
		SwitchPress        g_press{};
		Clock::time_point  g_retryAt{};
		float              g_scanCooldown = 0.0f;
		RE::NiPoint3       g_lastScanPos{};
		bool               g_hasLastScanPos = false;
		RE::FormID         g_lastPlayerCell = 0;
		std::unordered_map<RE::FormID, Clock::time_point> g_lastSkipLogAt;

		void ClearCandidate() noexcept
		{
			g_candidateDoor = 0;
			g_candidateDestCell = 0;
			g_candidateIsExterior = false;
			g_candidateWS = nullptr;
			g_candidateGX = 0;
			g_candidateGY = 0;
			g_candidateHoldSec = 0.0f;
			g_npcCandidate = false;
			g_switchDelay = {};
		}

		std::uint32_t     g_weatherView = 0;
		RE::FormID        g_openDestCellID = 0;
		RE::FormID        g_openSourceDoorID = 0;
		Clock::time_point g_doorwayOpenedAt{};

		void ClosePortalImmediate()
		{
			NativeRenderLite::ClearDoor();
			if (!DoorGeometry::IsFullyClosed()) {
				NativeRenderLite::LogAndResetStats();
			}
			DoorGeometry::RestorePristine();
			RemoteCellLite::UnmergeFromWorld();
			g_openDestCellID = 0;
			g_openSourceDoorID = 0;
		}

		void CheckWalkThroughCrossing(RE::PlayerCharacter* a_player, const Config::Settings& a_cfg)
		{
			const auto* mapping = DoorGeometry::ActiveMapping();
			if (!a_player || !mapping || !mapping->valid || !RemoteCellLite::IsMerged() || SeamlessTravel::HasPendingTrip()) {
				return;
			}
			auto* held = RemoteCellLite::HeldCell();
			if (!held || held->GetFormID() != g_openDestCellID) {
				return;
			}

			const auto& ap = mapping->aperture;
			// F3 defence-in-depth: never act on an implausible aperture, even if F1/F2 regress.
			if (!DoorGeometry::ActiveApertureIsSane()) {
				if (!g_loggedBadAperture) {
					g_loggedBadAperture = true;
					logger::warn("[Scanner] Refusing walk-through crossing: active aperture failed sanity check (half=({:.1f},{:.1f},{:.1f}))",
						ap.halfWidth, ap.halfHeight, ap.halfDepth);
				}
				return;
			}
			const auto  p = a_player->GetPosition();
			const auto  dp = p - ap.center;
			const float depth = dp.x * ap.inward.x + dp.y * ap.inward.y;
			const float lat = std::abs(dp.x * ap.right.x + dp.y * ap.right.y);
			const float dz = std::abs(p.z - ap.center.z);

			if (NpcDoor::MayCross(depth, a_cfg.crossThreshold) &&
			    depth >= a_cfg.crossThreshold &&
			    depth <= ap.halfDepth + 96.0f &&
			    lat <= ap.halfWidth + 28.0f &&
			    dz <= ap.halfHeight + 36.0f) {
				RE::NiPoint3 arrivalPos = mapping->toLinked * p;
				const float  past = (arrivalPos.x - mapping->linkedCenter.x) * mapping->linkedInward.x +
				                    (arrivalPos.y - mapping->linkedCenter.y) * mapping->linkedInward.y;
				const float  pastLinkedClear = std::max(36.0f, ap.halfDepth + 24.0f);
				if (past < pastLinkedClear) {
					arrivalPos += mapping->linkedInward * (pastLinkedClear - past);
				}
				const float arrivalYaw = a_player->GetAngleZ() + mapping->yawDelta;
				if (Config::Get().verboseLog) {
					logger::info("[Scanner] Walk-through crossing -> door=0x{:08X} destCell=0x{:08X} (depth={:.1f}, lat={:.1f})",
						mapping->sourceDoorID, g_openDestCellID, depth, lat);
				}
				NpcDoor::Reset("playerCross");
				SeamlessTravel::RequestCrossing({
					mapping->sourceDoorID,
					g_openSourceDoorID,
					g_openDestCellID,
					true,
					arrivalPos,
					arrivalYaw,
					g_weatherView
				});
			}
		}

		void LogSkippedDoor(RE::FormID a_doorID, std::string_view a_reason, bool a_warn)
		{
			const auto now = Clock::now();
			const auto it = g_lastSkipLogAt.find(a_doorID);
			if (it != g_lastSkipLogAt.end() && (now - it->second) < std::chrono::seconds(3)) {
				return;
			}
			g_lastSkipLogAt[a_doorID] = now;
			if (a_warn) {
				logger::warn("[Scanner] Door 0x{:08X} skipped: {}", a_doorID, a_reason);
			} else if (Config::Get().verboseLog) {
				logger::info("[Scanner] Door 0x{:08X} skipped: {}", a_doorID, a_reason);
			}
		}

		struct DoorCandidate
		{
			RE::TESObjectREFR* door = nullptr;
			RE::TESObjectCELL* destCell = nullptr;
			RE::FormID         doorID = 0;
			float              horizDist = 0.0f;
			float              dot = -1.0f;
			bool               isExterior = false;
			RE::TESWorldSpace* worldSpace = nullptr;
			std::int16_t       gridX = 0;
			std::int16_t       gridY = 0;
			bool               npc = false;
		};

		// Strictly read-only exterior target resolver: NEVER calls TESDataHandler::LoadCell during scanning
		// (a cell loaded from disk and never attached crashes AI update).
		[[nodiscard]] bool ResolveExteriorDoorTarget(
			RE::TESObjectREFR* a_door,
			RE::FormID         a_ctxDestCellID,
			RE::TESWorldSpace*& a_outWS,
			std::int16_t&      a_outGX,
			std::int16_t&      a_outGY,
			RE::FormID*        a_outLinked = nullptr)
		{
			a_outWS = nullptr;
			a_outGX = 0;
			a_outGY = 0;
			if (!a_door) {
				return false;
			}
			auto* tp = a_door->extraList.GetByType<RE::ExtraTeleport>();
			if (!tp || !tp->teleportData) {
				return false;
			}
			auto linkedDoor = tp->teleportData->linkedDoor.get();
			if (!linkedDoor) {
				return false;
			}
			RE::TESWorldSpace* ws = linkedDoor->GetWorldspace();
			if (!ws && a_ctxDestCellID != 0) {
				if (auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(a_ctxDestCellID); cell && !cell->IsInteriorCell()) {
					ws = cell->GetRuntimeData().worldSpace;
				}
			}
			if (!ws) {
				return false;
			}
			const auto rawPos = tp->teleportData->position;
			const auto usePos = (std::isfinite(rawPos.x) && std::isfinite(rawPos.y)) ? rawPos : linkedDoor->GetPosition();
			if (!std::isfinite(usePos.x) || !std::isfinite(usePos.y)) {
				return false;
			}
			const double gxD = std::floor(static_cast<double>(usePos.x) / 4096.0);
			const double gyD = std::floor(static_cast<double>(usePos.y) / 4096.0);
			if (gxD < -32000.0 || gxD > 32000.0 || gyD < -32000.0 || gyD > 32000.0) {
				return false;
			}
			if (a_outLinked) *a_outLinked = linkedDoor->GetFormID();
			a_outWS = ws;
			a_outGX = static_cast<std::int16_t>(gxD);
			a_outGY = static_cast<std::int16_t>(gyD);
			return true;
		}

		[[nodiscard]] RE::NiPoint3 PlayerLookDirXY(const RE::PlayerCharacter* a_player)
		{
			// Skyrim's NiCamera looks along local +X (column 0 of world.rotate), unlike actor/node +Y.
			if (auto* cam = RE::Main::WorldRootCamera()) {
				const auto& rot = cam->world.rotate;
				RE::NiPoint3 fwd{ rot.entry[0][0], rot.entry[1][0], 0.0f };
				if (fwd.SqrLength() > 1e-4f) {
					fwd.Unitize();
					return fwd;
				}
			}
			const float yaw = a_player ? a_player->GetAngleZ() : 0.0f;
			return { std::sin(yaw), std::cos(yaw), 0.0f };
		}

		[[nodiscard]] bool GateEnabled()
		{
			const auto& cfg = Config::Get();
			return cfg.allowCityGates && cfg.intentPreAttach && cfg.enableLiveDoorway &&
			       cfg.nativeClipMask && NativeRenderLite::Ready() && RemoteCellLite::ExteriorSupported();
		}

		[[nodiscard]] bool GateTarget(RE::PlayerCharacter* player, RE::TESObjectREFR* door,
		                              const LoadingFlowDoorContext& ctx, RE::TESWorldSpace* world,
		                              std::int16_t x, std::int16_t y)
		{
			CityGate::Link key{};
			return GateEnabled() && door && ctx.sourceDoorFormID == door->GetFormID() &&
			       ctx.effectiveDoorFormID == ctx.sourceDoorFormID &&
			       CityGate::Resolve(player, door, world, x, y, key);
		}

		[[nodiscard]] PreviewPhysics::Compatibility LocalCompat(const Config::Settings& cfg)
		{
			// First call after DataLoaded. SKSE plugins stay loaded throughout the process.
			static const bool doctor = ::GetModuleHandleW(L"AssetDoctor.dll") != nullptr;
			return { cfg.skipArcadiaWithAssetDoctor, doctor };
		}

		[[nodiscard]] VerticalDoor::End ReadEnd(RE::TESObjectREFR* ref)
		{
			auto* object = ref && !ref->IsDeleted() ? ref->GetBaseObject() : nullptr;
			auto* base = object ? object->As<RE::TESObjectDOOR>() : nullptr;
			if (!base) return {};
			const auto* model = base->GetModel();
			const auto& lo = base->boundData.boundMin;
			const auto& hi = base->boundData.boundMax;
			return { base->GetFormID(), model ? model : "", hi.x-lo.x, hi.y-lo.y, hi.z-lo.z };
		}

		[[nodiscard]] bool VerticalPair(const LoadingFlowDoorContext& ctx, bool activation)
		{
			if (!Config::Get().skipVerticalDoors) return false;
			const auto skip = [activation](RE::FormID id) {
				auto* ref = id ? RE::TESForm::LookupByID<RE::TESObjectREFR>(id) : nullptr;
				auto* tp = ref && !ref->IsDeleted() ? ref->extraList.GetByType<RE::ExtraTeleport>() : nullptr;
				if (!tp || !tp->teleportData) return false;
				const auto peer = tp->teleportData->linkedDoor.get();
				const auto a = ReadEnd(ref), b = ReadEnd(peer.get());
				if (!VerticalDoor::Skip(true, a, b)) return false;
				if (activation && Config::Get().verboseLog) {
					logger::info("[VerticalDoor] host door={:08X} peer={:08X} bases={:08X}/{:08X} models={} | {}",
						id, peer ? peer->GetFormID() : 0u, a.base, b.base, a.model, b.model);
					if (auto log = spdlog::default_logger()) log->flush();
				}
				return true;
			};
			return skip(ctx.sourceDoorFormID) ||
			       (ctx.effectiveDoorFormID != ctx.sourceDoorFormID && skip(ctx.effectiveDoorFormID));
		}

		[[nodiscard]] bool PolicyEligible(const LoadingFlowDoorContext& a_ctx, bool a_fromInterior, bool activation = false)
		{
			if (VerticalPair(a_ctx, activation)) return false;
			const bool toInterior = (a_ctx.policyFlags & kLF_DoorFlag_DestIsInterior) != 0u;
			if (toInterior) {
				constexpr std::uint32_t kDisqualifyingInt =
					kLF_DoorFlag_SameCell |
					kLF_DoorFlag_IsLocked |
					kLF_DoorFlag_ExcludedCell |
					kLF_DoorFlag_SlowCellFallback |
					kLF_DoorFlag_UsePocketCopies |
					kLF_DoorFlag_PluginDisabled |
					kLF_DoorFlag_TransitionBusy;
				return (a_ctx.policyFlags & kDisqualifyingInt) == 0u && a_ctx.destCellFormID != 0;
			}
			if (!(a_fromInterior ? Config::Get().allowInteriorToExterior : GateEnabled()) ||
			    !RemoteCellLite::ExteriorSupported()) {
				return false;
			}
			// Interior -> Exterior: intentionally allow SlowCellFallback because pre-attaching slow exteriors
			// early is the primary purpose of R9-Phase 1; exclude auto/frameless triggers and explicit excludes.
			constexpr std::uint32_t kDisqualifyingExt =
				kLF_DoorFlag_IsAutoOrFrameless |
				kLF_DoorFlag_SameCell |
				kLF_DoorFlag_IsLocked |
				kLF_DoorFlag_ExcludedCell |
				kLF_DoorFlag_UsePocketCopies |
				kLF_DoorFlag_PluginDisabled |
				kLF_DoorFlag_TransitionBusy;
			return (a_ctx.policyFlags & kDisqualifyingExt) == 0u;
		}

		// Shared live doorway open path for both player activations and NPC doorway trips.
		// An NPC activation must never reach RouteDoor's hot-cut, host-fallback, or switch-buffer branches.
		bool OpenLive(RE::TESObjectREFR* sourceDoor, RE::TESObjectCELL* hostCell,
		              RE::FormID activated, bool readyExteriorMatch, bool gate, bool npc)
		{
			const auto cfg = Config::Get();
			auto*      held = RemoteCellLite::HeldCell();
			if (!sourceDoor || !hostCell || !held || !RemoteCellLite::IsReady() ||
			    !cfg.enableLiveDoorway || !NativeRenderLite::Ready()) {
				return false;
			}
			const RE::FormID doorID = sourceDoor->GetFormID();
			const RE::FormID resolvedDestID = held->GetFormID();
			RE::NiPointer<RE::TESObjectREFR> linkedDoor;
			if (auto* tp = sourceDoor->extraList.GetByType<RE::ExtraTeleport>(); tp && tp->teleportData) {
				linkedDoor = tp->teleportData->linkedDoor.get();
			}
			if (linkedDoor &&
			    !DoorGeometry::LiesFlat(sourceDoor) &&
			    DoorGeometry::CanAnimateOpen(sourceDoor) &&
			    DoorGeometry::BeginOpen(sourceDoor, linkedDoor.get(), cfg.doorOpenDurationSec)) {
				if (const auto* mapping = DoorGeometry::ActiveMapping();
				    mapping && mapping->valid &&
				    RemoteCellLite::MergeToWorld(mapping->previewToSource, hostCell, sourceDoor)) {
					if (auto* mergedRoot = RemoteCellLite::MergedRoot()) {
						NativeRenderLite::DoorwayMaskSpec spec{};
						spec.center = mapping->aperture.center;
						spec.inward = mapping->aperture.inward;
						spec.right = mapping->aperture.right;
						spec.up = mapping->aperture.up;
						spec.halfWidth = mapping->aperture.halfWidth;
						spec.halfHeight = mapping->aperture.halfHeight;
						spec.mergedRoot = mergedRoot;
						// Both sides of a gate are already outdoors. Retain clipping without
						// applying the indoor host's light, fog or sky replacement passes.
						spec.isExterior = readyExteriorMatch && !gate;
						spec.toSourceRotate = mapping->previewToSource.rotate;
						spec.toSourceTranslate = mapping->previewToSource.translate;
						spec.worldSpace = readyExteriorMatch ? RemoteCellLite::HeldWorldSpace() : nullptr;
						spec.weatherView = ++g_weatherView;
						NativeRenderLite::SetDoor(spec, mapping->probe);
						if (gate && cfg.verboseLog)
							logger::info("[CityGate] open door={:08X} linked={:08X} to={:08X} center={:08X} yawDelta={:.4f}",
								doorID, mapping->linkedDoorID, spec.worldSpace->GetFormID(), resolvedDestID, mapping->yawDelta);
						g_openDestCellID = resolvedDestID;
						g_openSourceDoorID = activated;
						g_doorwayOpenedAt = Clock::now();
						if (cfg.verboseLog) {
							logger::info("[{}] LIVE DOORWAY OPEN ({}) -> door 0x{:08X}, destCell 0x{:08X}",
								npc ? "NpcDoor" : "DoorIntercept",
								readyExteriorMatch ? "EXTERIOR" : "INTERIOR", doorID, resolvedDestID);
						}
						return true;
					}
				}
				logger::warn("[DoorIntercept] M2 merge failed for door 0x{:08X}, fallback={}",
					doorID, npc ? "NPC" : (gate ? "host" : "hot cut"));
				ClosePortalImmediate();
			}
			return false;
		}

		[[nodiscard]] std::optional<DoorCandidate> FindBestIntentDoor(RE::PlayerCharacter* a_player, bool guardReturn)
		{
			const auto& cfg = Config::Get();
			if (!a_player || !cfg.intentPreAttach) {
				return std::nullopt;
			}
			auto* hostCell = a_player->GetParentCell();
			auto* tes = RE::TES::GetSingleton();
			if (!hostCell || !tes) {
				return std::nullopt;
			}
			const bool fromInterior = hostCell->IsInteriorCell();
			const bool wantIntToExt = fromInterior && cfg.allowInteriorToExterior && RemoteCellLite::ExteriorSupported();
			auto* scanWorld = !fromInterior && GateEnabled() ? a_player->GetWorldspace() : nullptr;
			const bool gates = scanWorld && (scanWorld->GetFormID() == CityGate::kTamriel ||
			                                 CityGate::IsCity(scanWorld->GetFormID()));
			const bool scanExterior = wantIntToExt || gates;
			if (fromInterior && !cfg.allowInteriorToInterior && !wantIntToExt) {
				return std::nullopt;
			}
			if (!fromInterior && !cfg.allowExteriorToInterior && !gates) {
				return std::nullopt;
			}

			const auto      pos = a_player->GetPosition();
			const auto      look = PlayerLookDirXY(a_player);
			const float     scanRadius = scanExterior ? std::max(cfg.preAttachDistance, cfg.exteriorPreAttachDistance) : cfg.preAttachDistance;
			const bool      idleNpc = cfg.npcDoorTravel && cfg.enableLiveDoorway && cfg.nativeClipMask && cfg.showMergedActors &&
			                          !fromInterior && cfg.allowExteriorToInterior && !RemoteCellLite::HeldCell() &&
			                          !SeamlessTravel::HasPendingTrip() && !g_press.target.door;
			const float     radius = idleNpc ? std::max(scanRadius, std::min(500.0f, cfg.detachDistance - 40.0f)) : scanRadius;
			const float     intDistSq = cfg.preAttachDistance * cfg.preAttachDistance;
			const float     extDistSq = cfg.exteriorPreAttachDistance * cfg.exteriorPreAttachDistance;
			const float     maxDistSq = radius * radius;
			constexpr float kCloseAlwaysAttachDist = 200.0f;
			constexpr float kExtCloseAlwaysAttachDist = 300.0f;
			std::vector<DoorCandidate> candidates;

			const auto visitRef = [&](RE::TESObjectREFR* a_ref) -> RE::BSContainer::ForEachResult {
				if (!a_ref) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				auto* base = a_ref->GetBaseObject();
				if (!base || base->IsNot(RE::FormType::Door) || static_cast<RE::TESObject*>(base)->IsMarker()) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				const auto  doorPos = a_ref->GetPosition();
				const float dx = doorPos.x - pos.x;
				const float dy = doorPos.y - pos.y;
				const float dz = doorPos.z - pos.z;
				const float horizSq = dx * dx + dy * dy;
				const bool gateBase = gates && CityGate::CandidateBase(scanWorld->GetFormID(), base->GetFormID());
				if (horizSq > maxDistSq || std::abs(dz) > (scanExterior ? 500.0f : 320.0f) ||
				    (gates && !gateBase && ((horizSq > intDistSq && !idleNpc) || std::abs(dz) > 320.0f || !cfg.allowExteriorToInterior)) ||
				    a_ref->IsDisabled() || a_ref->IsDeleted() || a_ref->IsLocked()) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				auto* teleport = a_ref->extraList.GetByType<RE::ExtraTeleport>();
				if (!teleport || !teleport->teleportData ||
				    ((gateBase || (gates && RemoteCellLite::HoldingCityGate())) && a_ref->GetWorldspace() != scanWorld)) {
					return RE::BSContainer::ForEachResult::kContinue;
				}

				LoadingFlowDoorContext ctx{};
				if (!Bridge::QueryDoorPolicy(a_ref->GetFormID(), ctx)) {
					LogSkippedDoor(a_ref->GetFormID(), "LoadingFlow_QueryDoorPolicy returned false", true);
					return RE::BSContainer::ForEachResult::kContinue;
				}
				const bool toInterior = (ctx.policyFlags & kLF_DoorFlag_DestIsInterior) != 0u;
				if (!fromInterior && !toInterior && !gateBase)
					return RE::BSContainer::ForEachResult::kContinue;
				if (toInterior && !(fromInterior ? cfg.allowInteriorToInterior : cfg.allowExteriorToInterior)) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				const auto compat = LocalCompat(cfg);
				if (toInterior && compat.SkipShop(fromInterior, ctx.destCellFormID)) {
					LogSkippedDoor(a_ref->GetFormID(), "[Compat] skip shop dest=000165B6 AssetDoctor", false);
					return RE::BSContainer::ForEachResult::kContinue;
				}
				if (!PolicyEligible(ctx, fromInterior)) {
					if (cfg.verboseLog && (toInterior || wantIntToExt)) {
						LogSkippedDoor(
							a_ref->GetFormID(),
							std::format("policy disqualified (dest=0x{:08X}, flags=0x{:X}, lastMs={})",
								ctx.destCellFormID, ctx.policyFlags, ctx.lastLoadMs),
							false);
					}
					return RE::BSContainer::ForEachResult::kContinue;
				}

				const float limitSq = toInterior ? intDistSq : extDistSq;
				const float limitZ = toInterior ? 320.0f : 500.0f;
				if ((horizSq > limitSq && !(idleNpc && toInterior)) || std::abs(dz) > limitZ) {
					return RE::BSContainer::ForEachResult::kContinue;
				}

				const float horizDist = std::sqrt(horizSq);
				float       dot = 1.0f;
				if (horizDist > 1.0f) {
					dot = (dx * look.x + dy * look.y) / horizDist;
				}
				const float closeDist = toInterior ? kCloseAlwaysAttachDist : kExtCloseAlwaysAttachDist;
				const bool  normal = horizSq <= limitSq &&
					ReturnGaze::Allows(dot, cfg.preAttachMinDot, horizDist <= closeDist, !toInterior && (guardReturn || gates));
				if (!normal && !(idleNpc && toInterior && horizDist <= 500.0f &&
				    NpcDoor::WantsDoor(a_player, a_ref, horizDist, cfg.detachDistance))) {
					return RE::BSContainer::ForEachResult::kContinue;
				}

				if (toInterior) {
					auto* destCell = RE::TESForm::LookupByID<RE::TESObjectCELL>(ctx.destCellFormID);
					if (!destCell || !destCell->IsInteriorCell()) {
						if (cfg.verboseLog) {
							LogSkippedDoor(a_ref->GetFormID(), "LookupByID(destCell) null or non-interior", false);
						}
						return RE::BSContainer::ForEachResult::kContinue;
					}
					if (destCell != RemoteCellLite::HeldCell() && !RemoteCellLite::Attachable(destCell)) {
						if (cfg.verboseLog) {
							LogSkippedDoor(
								a_ref->GetFormID(),
								std::format("dest 0x{:08X} not attachable (state={})",
									destCell->GetFormID(), static_cast<int>(destCell->cellState.get())),
								false);
						}
						return RE::BSContainer::ForEachResult::kContinue;
					}
					candidates.push_back(DoorCandidate{ a_ref, destCell, a_ref->GetFormID(), horizDist, dot, false, nullptr, 0, 0, !normal });
				} else {
					RE::TESWorldSpace* ws = nullptr;
					std::int16_t       gx = 0;
					std::int16_t       gy = 0;
					if (!ResolveExteriorDoorTarget(a_ref, ctx.destCellFormID, ws, gx, gy)) {
						if (cfg.verboseLog) {
							LogSkippedDoor(a_ref->GetFormID(), "ResolveExteriorDoorTarget failed", false);
						}
						return RE::BSContainer::ForEachResult::kContinue;
					}
					if (!fromInterior && !GateTarget(a_player, a_ref, ctx, ws, gx, gy))
						return RE::BSContainer::ForEachResult::kContinue;
					candidates.push_back(DoorCandidate{ a_ref, nullptr, a_ref->GetFormID(), horizDist, dot, true, ws, gx, gy });
				}
				return RE::BSContainer::ForEachResult::kContinue;
			};

			// Walk interiorCell (+0xC0) or attached gridCells (+0x78) directly instead of calling
			// RE::TES::ForEachReferenceInRange, which reads TES::worldSpace at +0x140 (SE layout)
			// in multi-runtime CommonLibSSE-NG builds and crashes on AE 1.6.1130+ (worldSpace at +0x148).
			const float queryRadius = radius + 96.0f;
			if (tes->interiorCell) {
				tes->interiorCell->ForEachReferenceInRange(pos, queryRadius, visitRef);
			} else if (tes->gridCells && tes->gridCells->cells &&
			           tes->gridCells->length > 0 && tes->gridCells->length <= 64) {
				const float         xMin = pos.x - queryRadius;
				const float         xMax = pos.x + queryRadius;
				const float         yMin = pos.y - queryRadius;
				const float         yMax = pos.y + queryRadius;
				const std::uint32_t total = tes->gridCells->length * tes->gridCells->length;
				for (std::uint32_t i = 0; i < total; ++i) {
					auto* cell = tes->gridCells->cells[i];
					if (!cell || !cell->IsAttached()) {
						continue;
					}
					if (const auto* coords = cell->GetCoordinates()) {
						if (coords->worldX < xMax && (coords->worldX + 4096.0f) > xMin &&
						    coords->worldY < yMax && (coords->worldY + 4096.0f) > yMin) {
							cell->ForEachReferenceInRange(pos, queryRadius, visitRef);
						}
					}
				}
			}

			if (candidates.empty()) {
				return std::nullopt;
			}
			// Prefer closest player-gaze door weighted slightly by gaze alignment; idle NPC warmups rank behind player gaze.
			const auto best = std::ranges::min_element(candidates, {}, [](const DoorCandidate& a_c) {
				return a_c.horizDist - a_c.dot * 45.0f + (a_c.npc ? 10000.0f : 0.0f);
			});
			return *best;
		}

		void CancelSwitchPress(const char* reason)
		{
			if (g_press.pending && Config::Get().verboseLog) {
				logger::info("[SwitchPress] cancel door={:08X} reason={}", g_press.target.door, reason);
			}
			g_press = {};
		}

		[[nodiscard]] SwitchTarget ReadSwitchTarget(RE::TESObjectREFR* door, const LoadingFlowDoorContext& ctx,
		                                            RE::TESWorldSpace*& world)
		{
			SwitchTarget key{};
			if (!door || !ctx.fromCellFormID || !ctx.destCellFormID ||
			    ctx.sourceDoorFormID != door->GetFormID() || ctx.effectiveDoorFormID != ctx.sourceDoorFormID ||
			    (ctx.policyFlags & kLF_DoorFlag_DestIsInterior) || !PolicyEligible(ctx, true) ||
			    !ResolveExteriorDoorTarget(door, ctx.destCellFormID, world, key.x, key.y, &key.linked)) return {};
			key.host = ctx.fromCellFormID;
			key.door = ctx.sourceDoorFormID;
			key.world = world->GetFormID();
			return key;
		}

		[[nodiscard]] bool ValidSwitchPress(RE::PlayerCharacter* player, RE::TESObjectREFR* door,
		                                    const LoadingFlowDoorContext& ctx, RE::TESWorldSpace*& world)
		{
			const auto& cfg = Config::Get();
			auto* host = player ? player->GetParentCell() : nullptr;
			auto* ui = RE::UI::GetSingleton();
			constexpr auto busy = kLF_State_SuppressArmed | kLF_State_MenuSuppressed | kLF_State_HoldActive |
			                      kLF_State_PresentSuppressed | kLF_State_PocketActive;
			if (!cfg.bufferSwitchPress || !cfg.exteriorSwitchDebounce || !cfg.intentPreAttach ||
			    !cfg.enableLiveDoorway || !NativeRenderLite::Ready() || !DoorGeometry::IsFullyClosed() ||
			    !host || !host->IsInteriorCell() || host->GetFormID() != g_press.target.host || player->IsDead() ||
			    !door || door->GetParentCell() != host || door->IsDisabled() || door->IsDeleted() ||
			    door->IsLocked() || door->IsActivationBlocked() || !door->Get3D(false) ||
			    !ui || ui->GameIsPaused() || (Bridge::GetStateFlags() & busy) || SeamlessTravel::HasPendingTrip() ||
			    !(door->GetPosition().GetSquaredDistance(player->GetPosition()) <= 300.0f * 300.0f)) return false;
			const auto key = ReadSwitchTarget(door, ctx, world);
			return key.door && key == g_press.target &&
			       (!RemoteCellLite::HeldCell() || (RemoteCellLite::HeldDoor() == key.door &&
			        RemoteCellLite::HoldsExteriorGrid(world, key.x, key.y)));
		}

		// Only the player update advances a claimed activation. Old blocks drain at
		// EndOfFrame. Keep the main thread free and use the existing attach guards.
		void TickSwitchPress(RE::PlayerCharacter* player)
		{
			const auto key = g_press.target;
			auto* door = RE::TESForm::LookupByID<RE::TESObjectREFR>(key.door);
			LoadingFlowDoorContext ctx{};
			RE::TESWorldSpace* world = nullptr;
			if (!Bridge::QueryDoorPolicy(key.door, ctx) || !ValidSwitchPress(player, door, ctx, world)) {
				CancelSwitchPress("invalidated");
				return;
			}
			const auto now = Clock::now();
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_press.pressed).count();
			const auto action = g_press.Poll(key, RemoteCellLite::IsReady(), now);
			if (action == SwitchPress::Action::Wait) {
				if (!RemoteCellLite::HeldCell() && now >= g_retryAt) {
					g_retryAt = now + std::chrono::milliseconds(120);
					RemoteCellLite::AttachExterior(door, world, key.x, key.y);
				}
				return;
			}
			if (action != SwitchPress::Action::Open && action != SwitchPress::Action::Fallback) return;
			// Poll consumed the only press. RouteDoor reuses the normal READY / cleanup
			// paths. The host API bypasses its interceptor on a normal-load fallback.
			if (Config::Get().verboseLog) {
				logger::info("[SwitchPress] {} door={:08X} elapsedMs={}",
					action == SwitchPress::Action::Open ? "ready" : "timeout", key.door, ms);
			}
			if (!RouteDoor(ctx, false)) {
				const bool accepted = Bridge::TriggerDoorTransition(key.door, 0);
				if (Config::Get().verboseLog) {
					logger::info("[SwitchPress] host door={:08X} accepted={}", key.door, accepted);
				}
			}
		}

		void Tick(RE::PlayerCharacter* a_player, float a_delta)
		{
			const auto& cfg = Config::Get();
			if (!cfg.enabled || !a_player || !Bridge::IsBound() ||
				!RemoteCellLite::HooksReady() || !SeamlessTravel::HooksReady()) {
				return;
			}

			if (!g_loggedFirstTick) {
				g_loggedFirstTick = true;
				auto* cell = a_player->GetParentCell();
				const auto look = PlayerLookDirXY(a_player);
				logger::info("[Scanner] First PlayerUpdate tick ok (cell=0x{:08X}, look=({:.2f},{:.2f}))",
					cell ? cell->GetFormID() : 0u, look.x, look.y);
			}

			if (RemoteCellLite::HoldingCityGate()) {
				auto* source = RE::TESForm::LookupByID<RE::TESObjectREFR>(RemoteCellLite::HeldDoor());
				auto* host = a_player->GetParentCell();
				if (!host || host->IsInteriorCell() || !source || source->GetWorldspace() != a_player->GetWorldspace() ||
				    source->IsDisabled() || source->IsDeleted() || source->IsLocked() ||
				    !GateEnabled() || (RemoteCellLite::IsMerged() && !RemoteCellLite::MatchesCityGate(a_player, source))) {
					if (cfg.verboseLog) {
						logger::info("[CityGate] cancel door={:08X} reason=sourceOrLink", RemoteCellLite::HeldDoor());
					}
					NpcDoor::Reset("gate");
					ClosePortalImmediate();
					RemoteCellLite::Release(false);
					ClearCandidate();
					return;
				}
			}
			RemoteCellLite::Update(a_delta);

			auto*      ui = RE::UI::GetSingleton();
			const bool paused = ui && ui->GameIsPaused();
			DoorGeometry::TickPendingLinkedRestore(a_player, paused ? 0.0f : a_delta);
			if (!paused) NpcDoor::Tick(a_player, a_delta, g_press.pending);

			if (!DoorGeometry::IsFullyClosed()) {
				const bool wasClosing = DoorGeometry::IsClosing();
				if (!DoorGeometry::Tick(a_delta)) {
					NativeRenderLite::ClearDoor();
					NativeRenderLite::LogAndResetStats();
					RemoteCellLite::UnmergeFromWorld();
					g_openDestCellID = 0;
					g_openSourceDoorID = 0;
				} else if (DoorGeometry::IsOpenOrOpening() && !wasClosing) {
					CheckWalkThroughCrossing(a_player, cfg);
				}
			}

			if (g_press.target.door) {
				auto* host = a_player->GetParentCell();
				if (paused || !host || host->GetFormID() != g_press.target.host) {
					CancelSwitchPress("pauseOrCell");
				} else if (g_press.pending) {
					TickSwitchPress(a_player);
					return;
				} else if (Clock::now() - g_press.started >= std::chrono::seconds(3) || RemoteCellLite::IsReady()) {
					g_press = {};
				}
			}
			if (paused) {
				return;
			}
			const auto lfFlags = Bridge::GetStateFlags();
			if ((lfFlags & kLF_State_SuppressArmed) != 0u) {
				return;
			}

			// Release pre-attached space if player walked well beyond detach hysteresis.
			if (auto* held = RemoteCellLite::HeldCell()) {
				auto*       heldDoor = RE::TESForm::LookupByID<RE::TESObjectREFR>(RemoteCellLite::HeldDoor());
				const bool  heldIsExt = RemoteCellLite::HeldIsExterior();
				const float detachDist = heldIsExt ? cfg.exteriorDetachDistance : cfg.detachDistance;
				const float maxVertDist = heldIsExt ? 650.0f : 400.0f;
				const bool  sameHost = heldDoor && heldDoor->GetParentCell() &&
				                       (!heldDoor->GetParentCell()->IsInteriorCell() ||
				                        heldDoor->GetParentCell() == a_player->GetParentCell());
				bool  outOfRange = !heldDoor || !sameHost;
				float distLog = -1.0f;
				if (!outOfRange) {
					const auto  dp = heldDoor->GetPosition() - a_player->GetPosition();
					const float horizSq = dp.x * dp.x + dp.y * dp.y;
					distLog = std::sqrt(horizSq);
					outOfRange = (horizSq > detachDist * detachDist) || (std::abs(dp.z) > maxVertDist);
				}
				if (outOfRange) {
					NpcDoor::Reset("distance");
					if (cfg.verboseLog) {
						logger::info("[Scanner] Player moved away from door 0x{:08X} (horizDist={:.0f} > {:.0f}); releasing {} 0x{:08X}",
							RemoteCellLite::HeldDoor(), distLog, detachDist, heldIsExt ? "exterior" : "cell", held->GetFormID());
					}
					ClosePortalImmediate();
					RemoteCellLite::Release(false);
					ClearCandidate();
				}
			}

			if (!DoorGeometry::IsFullyClosed()) {
				return;
			}

			// Displacement & cell-change throttle for full proximity scans.
			const auto       curPos = a_player->GetPosition();
			auto*            curCell = a_player->GetParentCell();
			const RE::FormID curCellID = curCell ? curCell->GetFormID() : 0u;
			g_returnGaze.Tick(curCellID, curCell && curCell->IsInteriorCell(), a_delta);
			const bool guardReturn = g_returnGaze.Active(cfg.returnDoorGaze, cfg.exteriorSwitchDebounce, RemoteCellLite::HeldCell() != nullptr);
			if (guardReturn && curCellID != g_lastPlayerCell && cfg.verboseLog)
				logger::info("[DoorSwitch] return cell={:08X} minDot={:.2f} seconds={:.2f}", curCellID, cfg.preAttachMinDot, g_returnGaze.remaining);
			g_scanCooldown = std::max(0.0f, g_scanCooldown - a_delta);
			const bool cellChanged = (curCellID != g_lastPlayerCell);
			const bool movedEnough = !g_hasLastScanPos || curPos.GetSquaredDistance(g_lastScanPos) >= (24.0f * 24.0f);
			const bool needFullScan = cellChanged || movedEnough || (g_scanCooldown <= 0.0f);

			if (!needFullScan && g_candidateDoor == 0) {
				return;
			}

			std::optional<DoorCandidate> best;
			if (needFullScan) {
				g_scanCooldown = 0.12f;
				g_lastScanPos = curPos;
				g_hasLastScanPos = true;
				g_lastPlayerCell = curCellID;
				best = FindBestIntentDoor(a_player, guardReturn);
			} else {
				// Fast O(1) candidate re-validation between 0.12s full cell scans.
				auto* doorRef = RE::TESForm::LookupByID<RE::TESObjectREFR>(g_candidateDoor);
				if (doorRef && !doorRef->IsDisabled() && !doorRef->IsDeleted() && !doorRef->IsLocked()) {
					if (g_candidateIsExterior) {
						if (g_candidateWS && curCell && (curCell->IsInteriorCell() ||
						    (GateEnabled() && doorRef->GetWorldspace() == a_player->GetWorldspace()))) {
							const auto  dp = doorRef->GetPosition() - curPos;
							const float horizSq = dp.x * dp.x + dp.y * dp.y;
							if (horizSq <= cfg.exteriorPreAttachDistance * cfg.exteriorPreAttachDistance && std::abs(dp.z) <= 500.0f) {
								const float horizDist = std::sqrt(horizSq);
								float       dot = 1.0f;
								if (horizDist > 1.0f) {
									const auto look = PlayerLookDirXY(a_player);
									dot = (dp.x * look.x + dp.y * look.y) / horizDist;
								}
								constexpr float kExtCloseAlwaysAttachDist = 300.0f;
								const bool gazeOk = ReturnGaze::Allows(dot, cfg.preAttachMinDot,
									horizDist <= kExtCloseAlwaysAttachDist, guardReturn || !curCell->IsInteriorCell());
								if (gazeOk) {
									best = DoorCandidate{ doorRef, nullptr, g_candidateDoor, horizDist, dot, true, g_candidateWS, g_candidateGX, g_candidateGY };
								}
							}
						}
					} else {
						auto* destCell = RE::TESForm::LookupByID<RE::TESObjectCELL>(g_candidateDestCell);
						if (destCell && destCell->IsInteriorCell()) {
							const auto  dp = doorRef->GetPosition() - curPos;
							const float horizSq = dp.x * dp.x + dp.y * dp.y;
							if ((horizSq <= cfg.preAttachDistance * cfg.preAttachDistance || g_npcCandidate) && std::abs(dp.z) <= 320.0f) {
								const float horizDist = std::sqrt(horizSq);
								float       dot = 1.0f;
								if (horizDist > 1.0f) {
									const auto look = PlayerLookDirXY(a_player);
									dot = (dp.x * look.x + dp.y * look.y) / horizDist;
								}
								constexpr float kCloseAlwaysAttachDist = 200.0f;
								const bool      gazeOk = (horizDist > kCloseAlwaysAttachDist)
								                             ? (dot >= cfg.preAttachMinDot)
								                             : (dot >= 0.0f);
								if (gazeOk && horizDist <= cfg.preAttachDistance) {
									best = DoorCandidate{ doorRef, destCell, g_candidateDoor, horizDist, dot, false, nullptr, 0, 0 };
								} else if (g_npcCandidate && cfg.npcDoorTravel && !RemoteCellLite::HeldCell() && curCell &&
								           !curCell->IsInteriorCell() && horizDist <= std::min(500.0f, cfg.detachDistance - 40.0f)) {
									best = DoorCandidate{ doorRef, destCell, g_candidateDoor, horizDist, dot, false, nullptr, 0, 0, true };
								}
							}
						}
					}
				}
			}

			if (!best) {
				ClearCandidate();
				return;
			}

			const bool alreadyHeld = best->isExterior
				? RemoteCellLite::HoldsExteriorGrid(best->worldSpace, best->gridX, best->gridY) &&
				  (!RemoteCellLite::HoldingCityGate() || RemoteCellLite::HeldDoor() == best->doorID)
			                             : (best->destCell != nullptr && RemoteCellLite::HeldCell() == best->destCell);
			if (alreadyHeld) {
				if (RemoteCellLite::IsReady() && !RemoteCellLite::IsMerged() &&
				    !RemoteCellLite::HoldingCityGate() && !g_press.target.door &&
				    best->door && best->doorID != RemoteCellLite::HeldDoor()) {
					RemoteCellLite::RetargetHeldDoor(best->door);
				}
				ClearCandidate();
				return;
			}

			// M3g: never churn/cancel an in-flight pre-attach to switch to another nearby door.
			if (RemoteCellLite::HeldCell() != nullptr && !RemoteCellLite::IsReady()) {
				ClearCandidate();
				return;
			}

			const bool sameCandidate =
				(g_candidateDoor == best->doorID) &&
				(g_candidateIsExterior == best->isExterior) &&
				(best->isExterior
				     ? (g_candidateWS == best->worldSpace && g_candidateGX == best->gridX && g_candidateGY == best->gridY)
				     : (best->destCell != nullptr && g_candidateDestCell == best->destCell->GetFormID()));

			g_npcCandidate = best->npc;
			if (sameCandidate) {
				g_candidateHoldSec += a_delta;
			} else {
				g_candidateDoor = best->doorID;
				g_candidateDestCell = best->destCell ? best->destCell->GetFormID() : 0u;
				g_candidateIsExterior = best->isExterior;
				g_candidateWS = best->worldSpace;
				g_candidateGX = best->gridX;
				g_candidateGY = best->gridY;
				g_candidateHoldSec = a_delta;
				if (cfg.verboseLog) {
					if (best->isExterior) {
						logger::info("[Scanner] Intent candidate EXTERIOR door 0x{:08X} -> '{}' ({},{}) (horizDist={:.0f}, dot={:.2f})",
							best->doorID,
							(best->worldSpace && best->worldSpace->GetFormEditorID()) ? best->worldSpace->GetFormEditorID() : "unnamed",
							best->gridX, best->gridY, best->horizDist, best->dot);
					} else {
						logger::info("[Scanner] Intent candidate door 0x{:08X} -> cell 0x{:08X} (horizDist={:.0f}, dot={:.2f})",
							best->doorID, g_candidateDestCell, best->horizDist, best->dot);
					}
				}
			}

			const bool  switchingHeld = (RemoteCellLite::HeldCell() != nullptr);
			const float requiredHold = (switchingHeld && cfg.candidateSettleSec > 0.0f)
			                               ? std::max(cfg.preAttachHoldSec, cfg.candidateSettleSec)
			                               : cfg.preAttachHoldSec;
			const bool normalHoldReached = g_candidateHoldSec >= requiredHold;
			const bool wasDelayed = g_switchDelay.delayed;
			if (g_switchDelay.Wait(cfg.exteriorSwitchDebounce, RemoteCellLite::HeldIsExterior(), best->isExterior,
			        sameCandidate && !cellChanged, best->horizDist, a_delta, normalHoldReached)) {
				if (!wasDelayed && cfg.verboseLog) {
					logger::info("[DoorSwitch] delayed held={:08X} candidate={:08X} dist={:.0f} hold={:.2f} stableSec={:.2f} approach={:.1f}",
						RemoteCellLite::HeldDoor(), best->doorID, best->horizDist, g_candidateHoldSec,
						g_switchDelay.seconds, g_switchDelay.startDistance - best->horizDist);
				}
				return;
			}
			if (normalHoldReached) {
				if (g_switchDelay.tracking && cfg.verboseLog) {
					logger::info("[DoorSwitch] released delay candidate={:08X} stableSec={:.2f} approach={:.1f} reason={}",
						best->doorID, g_switchDelay.seconds, g_switchDelay.startDistance - best->horizDist,
						g_switchDelay.seconds >= DoorSwitch::kTurnSeconds ? "dwell" : "approach");
				}
				g_candidateHoldSec = 0.0f;
				LoadingFlowDoorContext verifyCtx{};
				const bool             fromInt = curCell && curCell->IsInteriorCell();
				if (Bridge::QueryDoorPolicy(best->doorID, verifyCtx) && PolicyEligible(verifyCtx, fromInt)) {
					// A fast recheck may still refer to a candidate from an earlier full scan.
					const auto compat = LocalCompat(cfg);
					const bool toInt = (verifyCtx.policyFlags & kLF_DoorFlag_DestIsInterior) != 0u;
					if ((toInt && compat.SkipShop(fromInt, verifyCtx.destCellFormID)) ||
					    (best->destCell && compat.SkipShop(fromInt, best->destCell->GetFormID()))) {
						ClearCandidate();
						return;
					}
					if (best->isExterior) {
						if (!fromInt && !GateTarget(a_player, best->door, verifyCtx, best->worldSpace, best->gridX, best->gridY)) {
							ClearCandidate();
							return;
						}
						bool switched = false;
						RemoteCellLite::AttachExterior(best->door, best->worldSpace, best->gridX, best->gridY, &switched);
						if (switched && cfg.bufferSwitchPress && cfg.exteriorSwitchDebounce) {
							RE::TESWorldSpace* world = nullptr;
							const auto key = ReadSwitchTarget(best->door, verifyCtx, world);
							if (key.door && world == best->worldSpace && key.x == best->gridX && key.y == best->gridY) {
								g_press.Track(key, Clock::now());
								if (cfg.verboseLog) {
									logger::info("[SwitchPress] track door={:08X} host={:08X} linked={:08X} world={:08X} grid=({},{})",
										key.door, key.host, key.linked, key.world, key.x, key.y);
								}
							} else {
								CancelSwitchPress("target");
							}
						}
					} else if (best->destCell && RemoteCellLite::Attachable(best->destCell)) {
						if (best->npc) {
							if (RemoteCellLite::HeldCell() || fromInt || !cfg.npcDoorTravel ||
							    !NpcDoor::WantsDoor(a_player, best->door, best->horizDist, cfg.detachDistance)) {
								ClearCandidate();
								return;
							}
							if (cfg.verboseLog) {
								logger::info("[NpcDoor] warm door={:08X} cell={:08X} distance={:.0f}",
									best->doorID, best->destCell->GetFormID(), best->horizDist);
							}
						}
						RemoteCellLite::Attach(best->destCell, best->doorID);
					}
				}
			}
		}

		void UpdatePortalMenu()
		{
			if (!Menu::Registered()) return;
			const bool bound = Bridge::IsBound();
			const auto flags = bound ? Bridge::GetStateFlags() : 0u;
			constexpr auto busy = kLF_State_SuppressArmed | kLF_State_MenuSuppressed |
				kLF_State_HoldActive | kLF_State_PresentSuppressed | kLF_State_PocketActive;
			const auto* held = RemoteCellLite::HeldCell();
			const bool applied = Menu::Update({
				.cell = held ? held->GetFormID() : 0u,
				.door = RemoteCellLite::HeldDoor(),
				.bound = bound,
				.hostEnabled = (flags & kLF_State_PluginEnabled) != 0,
				.hooks = bound && RemoteCellLite::HooksReady() && SeamlessTravel::HooksReady(),
				.renderer = NativeRenderLite::Ready(),
				.exterior = RemoteCellLite::ExteriorSupported(),
				.ready = RemoteCellLite::IsReady(),
				.merged = RemoteCellLite::IsMerged(),
				.busy = (flags & busy) != 0 || g_press.target.door || SeamlessTravel::HasPendingTrip() ||
				        !DoorGeometry::IsFullyClosed() || RemoteCellLite::SettingsBusy()
			});
			if (applied) {
				ClearCandidate();
				const auto cfg = Config::Get();
				MotionProbe::Configure(cfg.enabled && cfg.gpuMotionProbe, cfg.verboseLog);
			}
		}

		struct PlayerUpdateHook
		{
			static void Thunk(RE::PlayerCharacter* a_this, float a_delta)
			{
				func(a_this, a_delta);
				UpdatePortalMenu();
				WeatherPreview::Poll(a_this);
				Tick(a_this, a_delta);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		class LoadingMenuResetSink final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(
				const RE::MenuOpenCloseEvent* a_event,
				RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (a_event && a_event->opening && g_press.target.door) {
					auto* ui = RE::UI::GetSingleton();
					if (ui && ui->GameIsPaused()) CancelSwitchPress("pause");
				}
				if (a_event && a_event->opening && a_event->menuName == RE::LoadingMenu::MENU_NAME) {
					NpcDoor::Reset("loading");
					CancelSwitchPress("loading");
					ClosePortalImmediate();
					SeamlessTravel::ForgetTrip();
					RemoteCellLite::ReturnHandedRoom();
					RemoteCellLite::Release(false, true);
					RemoteCellLite::FlushPendingDetaches(true);
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		} g_loadingMenuSink;
	}

	bool InstallHooks()
	{
		if (g_hooksInstalled) {
			return true;
		}
		REL::Relocation<std::uintptr_t> vtable{ RE::VTABLE_PlayerCharacter[0] };
		const auto                      slotAddr = *reinterpret_cast<const std::uintptr_t*>(vtable.address() + 0xAD * sizeof(std::uintptr_t));
		if (!Hooks::InGameText(slotAddr)) {
			logger::info("[Scanner] PlayerCharacter::Update vtable[0xAD] redirected by {} -- chaining", Hooks::ModuleOf(slotAddr));
		}
		PlayerUpdateHook::func = vtable.write_vfunc(0xAD, PlayerUpdateHook::Thunk);

		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_loadingMenuSink);
		}
		g_hooksInstalled = true;
		logger::info("[Scanner] Installed PlayerCharacter::Update hook at vtable[0xAD]");
		return true;
	}

	bool HooksReady() noexcept { return g_hooksInstalled; }

	bool OpenNpcDoor(std::uint32_t a_doorID, std::uint32_t a_peerID)
	{
		const auto cfg = Config::Get();
		auto*      player = RE::PlayerCharacter::GetSingleton();
		auto*      host = player ? player->GetParentCell() : nullptr;
		auto*      door = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_doorID);
		auto*      held = RemoteCellLite::HeldCell();
		LoadingFlowDoorContext ctx{};
		if (!host || !held || !door || !a_doorID || !a_peerID || !cfg.enabled || !cfg.npcDoorTravel ||
		    g_press.pending || SeamlessTravel::HasPendingTrip() || !RemoteCellLite::IsReady() ||
		    RemoteCellLite::HoldingCityGate() || !Bridge::QueryDoorPolicy(a_doorID, ctx) ||
		    ctx.sourceDoorFormID != a_doorID || ctx.effectiveDoorFormID != a_doorID ||
		    ctx.fromCellFormID != host->GetFormID() ||
		    (ctx.policyFlags & kLF_DoorFlag_IsAutoOrFrameless) != 0u ||
		    !PolicyEligible(ctx, host->IsInteriorCell())) {
			return false;
		}
		const bool fromInterior = host->IsInteriorCell();
		const bool exterior = RemoteCellLite::HeldIsExterior();
		const bool toInterior = (ctx.policyFlags & kLF_DoorFlag_DestIsInterior) != 0u;
		if (exterior == toInterior) return false;
		if (toInterior && LocalCompat(cfg).SkipShop(fromInterior, ctx.destCellFormID)) return false;
		if (exterior) {
			if (!fromInterior || !cfg.allowInteriorToExterior) return false;
			RE::TESWorldSpace* world = nullptr;
			std::int16_t       x{}, y{};
			RE::FormID         peer{};
			if (!ResolveExteriorDoorTarget(door, ctx.destCellFormID, world, x, y, &peer) ||
			    peer != a_peerID || !RemoteCellLite::HoldsExteriorGrid(world, x, y)) {
				return false;
			}
		} else {
			if (ctx.destCellFormID != held->GetFormID() ||
			    !(fromInterior ? cfg.allowInteriorToInterior : cfg.allowExteriorToInterior)) {
				return false;
			}
		}
		auto* tp = door->extraList.GetByType<RE::ExtraTeleport>();
		if (!tp || !tp->teleportData) return false;
		auto peer = tp->teleportData->linkedDoor.get();
		if (!peer || peer->GetFormID() != a_peerID) return false;
		if (DoorGeometry::IsFullyClosed() && !OpenLive(door, host, a_doorID, exterior, false, true)) return false;
		const auto* m = DoorGeometry::ActiveMapping();
		return m && m->valid && m->sourceDoorID == a_doorID && m->linkedDoorID == a_peerID &&
		       DoorGeometry::IsOpenOrOpening() && RemoteCellLite::IsMerged() && DoorGeometry::ActiveApertureIsSane();
	}

	bool OnDoorIntercept(const LoadingFlowDoorContext& a_ctx)
	{
		RemoteCellLite::CancelGateFallback();
		return RouteDoor(a_ctx, true);
	}

	static bool RouteDoor(const LoadingFlowDoorContext& a_ctx, bool allowBuffer)
	{
		const auto& cfg = Config::Get();
		const auto route = [&](bool handled, const char*) {
			return handled;
		};
		if (!cfg.enabled || !RemoteCellLite::HooksReady() || !SeamlessTravel::HooksReady()) {
			return route(false, "disabled");
		}
		if (SeamlessTravel::HasPendingTrip()) {
			return route(true, "pending");
		}

		const RE::FormID doorID = a_ctx.effectiveDoorFormID != 0 ? a_ctx.effectiveDoorFormID : a_ctx.sourceDoorFormID;
		auto*            player = RE::PlayerCharacter::GetSingleton();
		auto*            hostCell = player ? player->GetParentCell() : nullptr;
		const RE::FormID hostCellID = hostCell ? hostCell->GetFormID() : 0u;
		if (SeamlessTravel::ShouldSuppressPostCutEcho(doorID, a_ctx.sourceDoorFormID, hostCellID, a_ctx.policyFlags)) {
			if (cfg.verboseLog) {
				logger::info("[DoorIntercept] Suppressed delayed post-cut origin-door echo 0x{:08X} (src=0x{:08X}, cell=0x{:08X}, flags=0x{:X})",
					doorID, a_ctx.sourceDoorFormID, hostCellID, a_ctx.policyFlags);
			}
			return route(true, "postCutEcho");
		}
		if (allowBuffer && g_press.target.door) {
			RE::TESWorldSpace* world = nullptr;
			const auto now = Clock::now();
			const bool repeat = g_press.pending;
			auto* pressed = RE::TESForm::LookupByID<RE::TESObjectREFR>(doorID);
			if (doorID == g_press.target.door && (repeat || !RemoteCellLite::IsReady()) &&
			    ValidSwitchPress(player, pressed, a_ctx, world) && g_press.Accept(g_press.target, now)) {
				if (!repeat) {
					g_retryAt = now;
					ClearCandidate();
					if (cfg.verboseLog) {
						logger::info("[SwitchPress] queued door={:08X} sinceSwitchMs={} held={}", doorID,
							std::chrono::duration_cast<std::chrono::milliseconds>(now - g_press.started).count(),
							RemoteCellLite::HeldCell() != nullptr);
					}
				}
				return route(true, "buffer");
			}
			CancelSwitchPress("activation");
		}
		const bool fromInterior = hostCell && hostCell->IsInteriorCell();
		const bool toInterior = (a_ctx.policyFlags & kLF_DoorFlag_DestIsInterior) != 0u;
		const auto compat = LocalCompat(cfg);
		const bool hostShop = toInterior && compat.SkipShop(fromInterior, a_ctx.destCellFormID);
		const bool allowIntToExt = fromInterior && !toInterior && cfg.allowInteriorToExterior &&
		                           RemoteCellLite::ExteriorSupported() &&
		                           (a_ctx.policyFlags & kLF_DoorFlag_IsAutoOrFrameless) == 0u;
		auto* sourceDoor = RE::TESForm::LookupByID<RE::TESObjectREFR>(doorID);
		const bool gate = !fromInterior && !toInterior && GateEnabled() && sourceDoor &&
		                  a_ctx.effectiveDoorFormID == a_ctx.sourceDoorFormID &&
		                  doorID == a_ctx.sourceDoorFormID && RemoteCellLite::MatchesCityGate(player, sourceDoor);
		const bool eligible = PolicyEligible(a_ctx, fromInterior, true);
		const bool policyAllow = !hostShop && eligible &&
		                         ((fromInterior && toInterior && cfg.allowInteriorToInterior) ||
		                          (!fromInterior && toInterior && cfg.allowExteriorToInterior) ||
		                          allowIntToExt || gate);

		// M2: toggle / echo guard when a portal door is already opening, open, or closing
		if (!DoorGeometry::IsFullyClosed()) {
			const auto activeDoor = DoorGeometry::ActiveDoorID();
			// F6: explicit "this is the door we opened ourselves" marker. Measured engine OnActivate echoes
			// arrive 0.60 s and 1.00 s after our own open, so the old 0.85 s cooldown let the 1.00 s echo
			// through and closed the doorway on its own.
			const bool isOurOwnDoor = (doorID == activeDoor) || (a_ctx.sourceDoorFormID == activeDoor) ||
			                          (g_openSourceDoorID != 0 && doorID == g_openSourceDoorID);
			if (isOurOwnDoor) {
				if (NpcDoor::PlayerUse()) return route(true, "npcTakeover");
				const float sinceOpenSec = std::chrono::duration<float>(Clock::now() - g_doorwayOpenedAt).count();
				// fToggleCooldownSec == 0 disables echo filtering entirely (see INI notes).
				const float echoWindowSec = cfg.toggleCooldownSec;
				if (echoWindowSec > 0.0f && sinceOpenSec < echoWindowSec) {
					if (cfg.verboseLog) {
						logger::info("[DoorIntercept] Filtered engine activation echo on our own portal door 0x{:08X} ({:.2f}s < {:.2f}s)",
							doorID, sinceOpenSec, echoWindowSec);
					}
					return route(true, "toggleEcho");
				}
				if (DoorGeometry::IsOpenOrOpening()) {
					if (cfg.verboseLog) {
						logger::info("[DoorIntercept] Closing open portal door 0x{:08X}", doorID);
					}
					DoorGeometry::BeginClose(cfg.doorOpenDurationSec);
				}
				return route(true, "close");
			}
			NpcDoor::Reset("otherDoor");
			ClosePortalImmediate();
		}

		if (!policyAllow || doorID == 0) {
			if (cfg.verboseLog) {
				if (hostShop)
					logger::info("[Compat] host door={:08X} from={:08X} dest={:08X} shop=true",
						doorID, hostCellID, a_ctx.destCellFormID);
				if (!fromInterior && !toInterior && cfg.allowCityGates)
					logger::info("[CityGate] host door={:08X} held={:08X} ready={} flags=0x{:X}",
						doorID, RemoteCellLite::HeldDoor(), RemoteCellLite::IsReady(), a_ctx.policyFlags);
			}
			if (RemoteCellLite::HeldCell()) {
				NpcDoor::Reset("policy");
				const bool immediateRelease = RemoteCellLite::HeldIsExterior() ||
				                              (RemoteCellLite::HeldCell()->GetFormID() == a_ctx.destCellFormID);
				if (cfg.verboseLog) {
					logger::info("[DoorIntercept] Non-portal door 0x{:08X} (flags=0x{:X}); releasing held space and handing to LoadingFlow",
						doorID, a_ctx.policyFlags);
				}
				ClosePortalImmediate();
				const bool hostGate = !fromInterior && !toInterior && !RemoteCellLite::IsReady() &&
					RemoteCellLite::HoldingCityGate() && eligible &&
					(a_ctx.policyFlags & kLF_DoorFlag_SuppressEnabled) != 0 &&
					(a_ctx.policyFlags & kLF_DoorFlag_SlowCellFallback) == 0;
				RemoteCellLite::Release(false, immediateRelease, hostGate ? &a_ctx : nullptr);
			} else if (cfg.verboseLog) {
				logger::info("[DoorIntercept] Non-portal door 0x{:08X} (dest=0x{:08X}, flags=0x{:X}); passing to LoadingFlow",
					doorID, a_ctx.destCellFormID, a_ctx.policyFlags);
			}
			if (!toInterior) {
				RemoteCellLite::FlushPendingDetaches(true);
			} else {
				RemoteCellLite::FlushPendingDetachFor(a_ctx.destCellFormID);
			}
			return route(false, "policy");
		}

		const bool readyInteriorMatch = toInterior && RemoteCellLite::HeldCell() && !RemoteCellLite::HeldIsExterior() &&
		                                RemoteCellLite::HeldCell()->GetFormID() == a_ctx.destCellFormID &&
		                                RemoteCellLite::IsReady();
		bool readyExteriorMatch = gate;
		if (allowIntToExt && RemoteCellLite::HeldCell() && RemoteCellLite::HeldIsExterior() &&
		    !RemoteCellLite::HoldingCityGate() && RemoteCellLite::IsReady()) {
			if (RemoteCellLite::HeldDoor() == doorID ||
			    (a_ctx.sourceDoorFormID != 0 && RemoteCellLite::HeldDoor() == a_ctx.sourceDoorFormID) ||
			    (a_ctx.destCellFormID != 0 && RemoteCellLite::HeldCell()->GetFormID() == a_ctx.destCellFormID)) {
				readyExteriorMatch = true;
			} else if (sourceDoor) {
				RE::TESWorldSpace* ws = nullptr;
				std::int16_t       gx = 0;
				std::int16_t       gy = 0;
				if (ResolveExteriorDoorTarget(sourceDoor, a_ctx.destCellFormID, ws, gx, gy)) {
					readyExteriorMatch = RemoteCellLite::HoldsExteriorGrid(ws, gx, gy);
				}
			}
		}

		if (readyInteriorMatch || readyExteriorMatch) {
			const RE::FormID resolvedDestID = RemoteCellLite::HeldCell()->GetFormID();
			if (OpenLive(sourceDoor, hostCell, a_ctx.sourceDoorFormID, readyExteriorMatch, gate, false)) {
				return route(true, "live");
			}

			if (gate) {
				if (cfg.verboseLog) {
					logger::info("[CityGate] host door={:08X} reason=geometryOrMerge", doorID);
				}
				ClosePortalImmediate();
				RemoteCellLite::Release(false, true);
				RemoteCellLite::FlushPendingDetaches(true);
				return route(false, "gate");
			}
			if (cfg.verboseLog) {
				logger::info("[DoorIntercept] READY HOT CUT ({}) -> door 0x{:08X}, destCell 0x{:08X}",
					readyExteriorMatch ? "EXTERIOR" : "INTERIOR", doorID, resolvedDestID);
			}
			SeamlessTravel::RequestDoorTransition(doorID, resolvedDestID, a_ctx.sourceDoorFormID);
			return route(true, "hotCut");
		}

		if (allowIntToExt)
			RemoteCellLite::ObserveSwitchFallback(hostCellID, doorID);
		if (RemoteCellLite::HeldCell()) {
			NpcDoor::Reset("notReady");
			// For any exterior held block or matching destination, detach synchronously so engine grid setup
			// never collides with half-attached cells left in g_pendingDetaches.
			const bool immediateRelease = RemoteCellLite::HeldIsExterior() || !toInterior ||
			                              (RemoteCellLite::HeldCell()->GetFormID() == a_ctx.destCellFormID);
			if (cfg.verboseLog) {
				logger::info("[DoorIntercept] FALLBACK to LoadingFlow -> door 0x{:08X}, destCell 0x{:08X} (held=0x{:08X}, ext={}, ready={}, elapsed={:.0f} ms)",
					doorID, a_ctx.destCellFormID,
					RemoteCellLite::HeldCell()->GetFormID(),
					RemoteCellLite::HeldIsExterior(),
					RemoteCellLite::IsReady(),
					RemoteCellLite::ElapsedAttachMs());
			}
			RemoteCellLite::Release(false, immediateRelease);
		} else if (cfg.verboseLog) {
			logger::info("[DoorIntercept] Cold door 0x{:08X} (no pre-attached space); passing straight to LoadingFlow",
				doorID);
		}
		if (!toInterior) {
			RemoteCellLite::FlushPendingDetaches(true);
		} else {
			RemoteCellLite::FlushPendingDetachFor(a_ctx.destCellFormID);
		}
		return route(false, "notReady");
	}

	void OnLoadingFlowTransition(const LoadingFlowTransitionEvent& a_event)
	{
		RemoteCellLite::ObserveGateTransition(a_event);
		if (a_event.eventType == kLF_Event_Armed || a_event.eventType == kLF_Event_Cut)
			CancelSwitchPress("transition");
		if (a_event.eventType == kLF_Event_FallbackTimeout || a_event.eventType == kLF_Event_Disarmed) {
			RemoteCellLite::ReturnHandedRoom();
		}
	}

	void OnGameLoadOrReset()
	{
		NpcDoor::Reset("load");
		RemoteCellLite::CancelGateFallback();
		CancelSwitchPress("reset");
		ClosePortalImmediate();
		NativeRenderLite::ResetSessionState();
		g_loggedFirstTick = false;
		g_loggedBadAperture = false;
		ClearCandidate();
		g_hasLastScanPos = false;
		g_lastPlayerCell = 0;
		g_returnGaze = {};
		g_lastSkipLogAt.clear();
		SeamlessTravel::ForgetTrip();
		RemoteCellLite::ReturnHandedRoom();
		RemoteCellLite::Release(false, true);
		RemoteCellLite::FlushPendingDetaches(true);
	}
}
