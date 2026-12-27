#include "RemoteCellLite.h"
#include "CityGateRuntime.h"

#include "Config.h"
#include "ColdStatics.h"
#include "AttachmentTrace.h"
#include "BorrowedRecovery.h"
#include "Drawbridge.h"
#include "GateRecovery.h"
#include "GateFallback.h"
#include "LoadingFlowApi.h"
#include "GatePreview.h"
#include "InteriorActors.h"
#include "PreviewPhysics.h"
#include "GateDistance.h"
#include "DoorGeometry.h"
#include "Hooks.h"
#include "LightScene.h"
#include "MotionProbe.h"
#include "MotionSlots.h"
#include "NativeRenderLite.h"
#include "SceneryTrace.h"
#include "SeamlessTravel.h"

#include <SKSE/SKSE.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace logger = SKSE::log;

extern "C"
{
	void ThresholdCellEntry();
	std::uintptr_t ThresholdResumeCell{};
}

namespace Portal::RemoteCellLite
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		void PreRestoreExteriorFloors();

		bool g_hooksInstalled = false;
		bool g_gridReadyHooked = false;
		bool g_exteriorSupported = false;
		bool g_attachingRemote = false;
		bool g_detachingRemote = false;

		RE::NiPointer<RE::ShadowSceneNode>      g_scene;
		RE::TESObjectCELL*                      g_heldCell = nullptr;
		std::vector<RE::TESObjectCELL*>         g_heldCells;
		bool                                    g_heldIsExterior = false;
		bool                                    g_heldColdExterior = false;
		CityGate::Link                          g_cityGate{};
		RE::TESWorldSpace*                      g_heldWorldSpace = nullptr;
		std::int16_t                            g_heldGridX = 0;
		std::int16_t                            g_heldGridY = 0;
		std::int8_t                             g_heldColdDirX = 0;
		std::int8_t                             g_heldColdDirY = 0;
		RE::FormID                              g_heldDoor = 0;
		RE::FormID                              g_heldLinkedDoorID = 0;
		bool                                    g_ready = false;
		bool                                    g_actorsPromoted = false;
		Clock::time_point                       g_attachedAt{};
		float                                   g_quietSec = 0.0f;
		float                                   g_stuckSec = 0.0f;
		int                                     g_lastQueued = 0;

		// ---- R9-Phase 1 exterior persistent streaming & handover state ----
		struct ExteriorPersistentRef
		{
			RE::FormID         refID = 0;
			RE::TESObjectCELL* targetCell = nullptr;
			bool               isLinkedDoor = false;
		};

		struct BorrowedPersistent
		{
			RE::FormID                refID = 0;
			RE::NiPointer<RE::NiNode> origParent;
		};

		std::vector<ExteriorPersistentRef>      g_exteriorPersistentSync;
		std::size_t                             g_exteriorSyncCursor = 0;
		std::vector<ExteriorPersistentRef>      g_exteriorPersistentAsync;
		std::vector<RE::FormID>                 g_exteriorPersistentActors;
		std::vector<BorrowedPersistent>         g_borrowedPersistent;
		std::unordered_set<RE::FormID>          g_borrowedPersistentSet;

		RE::NiPointer<RE::NiNode>               g_keptRoot;
		RE::TESObjectCELL*                      g_handedRoom = nullptr;
		RE::TESObjectCELL*                      g_roomTaken = nullptr;
		std::vector<RE::TESObjectCELL*>         g_handedExterior;
		std::vector<RE::FormID>                 g_handedPersistentIDs;
		ColdStatics::Pending                   g_coldStatics;
		BorrowedRecovery::Pending              g_borrowedModels;
		ColdStatics::DeferredWater             g_deferredWater;
		std::vector<RE::NiPointer<RE::BSLight>> g_handedExteriorLights;
		std::vector<RE::NiPointer<RE::BSLight>> g_handedRoomLights;
		std::vector<RE::NiPointer<RE::BSLight>> g_handedRoomShadowLights;

		// ---- Deferred safe detach queue (M3g) ----
		struct PendingDetach
		{
			RE::TESObjectCELL* cell = nullptr;
			RE::TESWorldSpace* worldSpace = nullptr;
			RE::FormID         doorID = 0;
			bool               wasReady = false;
			Clock::time_point  queuedAt{};
			Clock::time_point  quietSince{};
			bool               queueWasEmpty = false;
		};

		constexpr std::size_t      kMaxPendingDetaches = 16;
		constexpr float            kUnreadyDetachQuietSec = 0.25f;
		constexpr float            kDetachSafetyTimeoutSec = 2.5f;
		RE::NiPointer<RE::NiNode>  g_pendingDetachRoot;
		std::vector<PendingDetach> g_pendingDetaches;

		// ---- Milestone 2 merge state ----
		struct SavedMultiBoundAABB
		{
			RE::NiPointer<RE::BSMultiBoundNode> node;
			RE::NiPointer<RE::BSMultiBoundAABB> shape;
			RE::NiPoint3                        center{};
			RE::NiPoint3                        size{};
		};

		struct SavedMultiBoundOBB
		{
			RE::NiPointer<RE::BSMultiBoundNode> node;
			RE::NiPointer<RE::BSMultiBoundOBB>  shape;
			RE::NiPoint3                        center{};
			RE::NiPoint3                        size{};
			RE::NiMatrix3                       rotation{};
		};

		struct SavedFixedBound
		{
			RE::NiPointer<RE::NiAVObject> object;
			RE::NiBound                   bound{};
		};

		struct SavedCollisionFlag
		{
			RE::NiPointer<RE::bhkNiCollisionObject> obj;
			std::uint32_t                           savedFlags = 0;
		};

		bool                                              g_merged = false;
		RE::NiAVObject*                                   g_mergedCell3D = nullptr;
		std::atomic<RE::NiAVObject*>                      g_mergedCell3DAtomic{ nullptr };
		std::atomic<const RE::NiAVObject*>                g_mergedLandLODAtomic{ nullptr };
		std::atomic<const RE::NiAVObject*>                g_mergedDistantRefLODAtomic{ nullptr };
		std::atomic<std::uint64_t>                        g_process1BypassHits{ 0 };
		std::atomic<std::uint64_t>                        g_lodShadowSkipHits{ 0 };
		std::atomic<std::uint64_t>                        g_doorwayWholeCullHits{ 0 };
		std::atomic<std::uint64_t>                        g_doorwayNodeCullHits{ 0 };
		std::atomic<std::uint64_t>                        g_nonMainMergedHits{ 0 };
		std::atomic<std::uint64_t>                        g_shadowDoorCullHits{ 0 };
		std::atomic<std::uint64_t>                        g_shadowNodeCullHits{ 0 };
		std::atomic<std::uint64_t>                        g_parabolicMergedHits{ 0 };
		std::atomic<std::uint64_t>                        g_roomCullHits{ 0 };
		std::atomic<std::uint64_t>                        g_portalSharedHits{ 0 };
		RE::NiPointer<RE::NiNode>                         g_mergeParent;
		RE::NiPointer<RE::NiNode>                         g_mergeGroupRoot;
		std::vector<std::pair<RE::NiPointer<RE::NiAVObject>, RE::NiTransform>> g_savedGroupLocals;
		bool                                              g_skyModeOverridden = false;
		RE::Sky::Mode                                     g_savedSkyMode = RE::Sky::Mode::kNone;
		bool                                              g_skyFlagsOverridden = false;
		bool                                              g_savedHideSkyFlag = false;
		bool                                              g_skyRootOverridden = false;
		bool                                              g_savedSkyRootCulled = false;
		RE::NiMatrix3                                     g_savedSkyRootRotate{};
		RE::NiMatrix3                                     g_mergedSkyRootRotate{};
		bool                                              g_skyAtmoCulledOverridden = false;
		bool                                              g_savedSkyAtmoCulled = false;
		bool                                              g_skyCloudsCulledOverridden = false;
		bool                                              g_savedSkyCloudsCulled = false;

		// M4c/M4d: Distant LOD merge state (g_LandLOD & g_DistantRefLOD reparented under LFExteriorMergeRoot;
		// g_TreeLOD stays explicitly culled indoors to avoid BSBatchRenderer circular-pass hangs).
		struct SavedCulledLODNode
		{
			RE::NiPointer<RE::NiAVObject> node;
			bool                          origCulled = false;
		};

		bool                                              g_mergedLODActive = false;
		RE::NiPointer<RE::NiNode>                         g_lodOrigRoot;
		RE::NiPointer<RE::NiAVObject>                     g_mergedLandLOD;
		RE::NiTransform                                   g_savedLandLODLocal{};
		bool                                              g_savedLandLODCulled = true;
		RE::NiPointer<RE::NiAVObject>                     g_mergedDistantRefLOD;
		RE::NiTransform                                   g_savedDistantRefLODLocal{};
		bool                                              g_savedDistantRefLODCulled = true;
		RE::NiPointer<RE::NiAVObject>                     g_mergedTreeLOD;
		bool                                              g_savedTreeLODCulled = true;
		std::vector<SavedCulledLODNode>                   g_unCulledLODNodes;

		RE::NiPointer<RE::NiNode>                         g_alwaysRenderHolder;
		RE::NiPointer<RE::NiAVObject>                     g_movedPortalShared;
		RE::NiPointer<RE::NiNode>                         g_movedPortalSharedParent;
		std::uint32_t                                     g_movedPortalSharedIdx = 0;
		RE::NiTransform                                   g_origCellLocal{};
		std::vector<SavedMultiBoundAABB>                  g_savedAABBs;
		std::vector<SavedMultiBoundOBB>                   g_savedOBBs;
		std::vector<SavedFixedBound>                      g_savedFixed;
		std::unordered_set<const RE::NiAVObject*>         g_savedFixedSet;
		std::vector<SavedCollisionFlag>                   g_stilledCollisions;
		std::unordered_set<const void*>                   g_stilledCollisionSet;
		std::vector<SavedCollisionFlag>                   g_stilledLooseCollisions;
		std::unordered_set<const RE::NiAVObject*>         g_exteriorRefreshSkipped;
		float                                             g_exteriorRefreshAccum = 0.0f;
		float                                             g_exteriorMergedSec = 0.0f;
		std::vector<RE::NiPointer<RE::NiAVObject>>        g_attachedAlwaysRender;
		std::vector<RE::NiPointer<RE::NiAVObject>>        g_unhiddenAlwaysRender;
		std::unordered_set<const void*>                   g_mergedRooms;
		std::vector<RE::NiPointer<RE::NiAVObject>>        g_mergedAnimated;
		std::vector<RE::NiPointer<RE::BSLight>>           g_mergedLights;
		bool                                              g_renderViewHooked = false;
		bool                                              g_actorCullHooked = false;
		bool                                              g_roomCullHooked = false;
		bool                                              g_portalSharedHooked = false;
		bool                                              g_geoListCullHooked = false;
		bool                                              g_bscCullHooked = false;
		bool                                              g_parabolicCullHooked = false;
		const char*                                       g_portalGraphSyncMode = "none";

		// M4j baseline: post-cut scene motion-vector convergence state. This branch adds read-only
		// counters around the existing settle behavior to distinguish a clean no-op from missed coverage.
		constexpr float                kPostCutMotionSettleSec = 6.0f;
		constexpr int                  kPostCutMotionMinFrames = 90;
		std::atomic<int>               g_postCutFullFlattenFrames{ 0 };
		std::atomic<int>               g_postCutSettleMinFrames{ 0 };
		std::atomic<bool>              g_postCutSettleActive{ false };
		std::atomic<float>             g_postCutSettleSecRemaining{ 0.0f };
		std::atomic<std::uint64_t>     g_postCutSanitizedNodes{ 0 };
		std::atomic<std::uint32_t>     g_postCutSanitizedFrames{ 0 };
		std::atomic<std::uint64_t>     g_postCutScannedRoots{ 0 };
		std::atomic<std::uint64_t>     g_postCutTraversedRoots{ 0 };
		std::atomic<std::uint64_t>     g_postCutSkippedRoots{ 0 };
		std::atomic<std::uint64_t>     g_postCutVisitedNodes{ 0 };
		std::atomic<std::uint64_t>     g_postCutAdjustedObjects{ 0 };
		std::atomic<std::uint64_t>     g_postCutVisitedSkinTransforms{ 0 };
		std::atomic<std::uint64_t>     g_postCutAdjustedSkinTransforms{ 0 };
		std::atomic<std::uint64_t>     g_postCutActorTeleportResets{ 0 };
		std::atomic<std::uint64_t>     g_postCutFlattenedRoots{ 0 };
		std::atomic<std::uint32_t>     g_postCutFlattenFrames{ 0 };
		std::atomic<std::uint32_t>     g_postCutSettleRenderFrames{ 0 };
		std::atomic<std::uint32_t>     g_motionCutID{ 0 };  // Monotonic across save loads for log correlation.

		[[nodiscard]] float CurrentEngineAnimTime() noexcept
		{
			static REL::Relocation<float*> s_engineAnimTime{ REL::RelocationID(514188, 400333) };
			const float                    raw = s_engineAnimTime.get() ? *s_engineAnimTime.get() : 0.0f;
			return (std::isfinite(raw) && raw > 0.0f) ? raw : 0.0f;
		}

		[[nodiscard]] std::recursive_mutex& PortalGraphSyncMutex()
		{
			// Immortal heap mutex avoids static-dtor ordering crashes during ExitProcess while BSJobs threads unwind.
			static auto* s_mutex = new std::recursive_mutex();
			return *s_mutex;
		}

		template <class Fn>
		void WalkAV(RE::NiAVObject* a_root, Fn&& a_fn, bool a_motionSlots = false)
		{
			if (!a_root) {
				return;
			}
			std::vector<RE::NiAVObject*> stack;
			stack.push_back(a_root);
			while (!stack.empty()) {
				auto* cur = stack.back();
				stack.pop_back();
				a_fn(cur);
				if (auto* node = cur->AsNode()) {
					MotionSlots::Push(node->GetChildren(), a_motionSlots,
						[&](RE::NiAVObject* child, bool) { stack.push_back(child); });
				}
			}
		}

		void FlattenSkinInstanceMotion(RE::NiAVObject* a_obj) noexcept
		{
			auto* geo = a_obj ? a_obj->AsGeometry() : nullptr;
			auto* skin = geo ? geo->GetGeometryRuntimeData().skinInstance.get() : nullptr;
			if (!skin) {
				return;
			}
			if (skin->rootParent) {
				skin->rootParent->previousWorld = skin->rootParent->world;
			}
			if (skin->bones && skin->skinData) {
				const std::uint32_t boneCount = std::min({ skin->numMatrices, static_cast<std::uint32_t>(skin->skinData->bones), 512u });
				for (std::uint32_t bi = 0; bi < boneCount; ++bi) {
					if (auto* b = skin->bones[bi]) {
						b->previousWorld = b->world;
					}
				}
			}
		}

		void FlattenSubtreeMotion(RE::NiAVObject* a_root) noexcept
		{
			WalkAV(a_root, [](RE::NiAVObject* a_obj) {
				a_obj->previousWorld = a_obj->world;
				FlattenSkinInstanceMotion(a_obj);
			}, Config::Get().sparseMotionTraversal);
		}

		[[nodiscard]] float MatrixDiffNormSq(const RE::NiMatrix3& a_lhs, const RE::NiMatrix3& a_rhs) noexcept
		{
			float sum = 0.0f;
			for (int r = 0; r < 3; ++r) {
				for (int c = 0; c < 3; ++c) {
					const float d = a_lhs.entry[r][c] - a_rhs.entry[r][c];
					sum += d * d;
				}
			}
			return sum;
		}

		[[nodiscard]] bool MatrixNearEqual(const RE::NiMatrix3& a_lhs, const RE::NiMatrix3& a_rhs, float a_epsSq = 1.0e-6f) noexcept
		{
			const float diff = MatrixDiffNormSq(a_lhs, a_rhs);
			return std::isfinite(diff) && diff <= a_epsSq;
		}

		[[nodiscard]] bool HasAnyTransformDiff(const RE::NiTransform& a_cur, const RE::NiTransform& a_prev) noexcept
		{
			const float transSq = a_cur.translate.GetSquaredDistance(a_prev.translate);
			if (!std::isfinite(transSq) || transSq > 1.0e-4f) {
				return true;
			}
			const float scaleDiff = std::abs(a_cur.scale - a_prev.scale);
			if (!std::isfinite(scaleDiff) || scaleDiff > 1.0e-5f) {
				return true;
			}
			const float rotSq = MatrixDiffNormSq(a_cur.rotate, a_prev.rotate);
			return !std::isfinite(rotSq) || rotSq > 1.0e-6f;
		}

		[[nodiscard]] bool HasTeleportMotionDiscontinuity(const RE::NiTransform& a_cur, const RE::NiTransform& a_prev) noexcept
		{
			if ((!std::isfinite(a_prev.scale) || a_prev.scale <= 1.0e-4f) &&
			    std::isfinite(a_cur.scale) && a_cur.scale > 1.0e-4f) {
				return true;
			}
			const float transSq = a_cur.translate.GetSquaredDistance(a_prev.translate);
			if (!std::isfinite(transSq) || transSq > (256.0f * 256.0f)) {
				return true;
			}
			const float rotSq = MatrixDiffNormSq(a_cur.rotate, a_prev.rotate);
			return !std::isfinite(rotSq) || rotSq > 0.28f;
		}

		[[nodiscard]] bool HasActorTeleportJump(const RE::NiTransform& a_cur, const RE::NiTransform& a_prev) noexcept
		{
			if ((!std::isfinite(a_prev.scale) || a_prev.scale <= 1.0e-4f) &&
			    std::isfinite(a_cur.scale) && a_cur.scale > 1.0e-4f) {
				return true;
			}
			const float transSq = a_cur.translate.GetSquaredDistance(a_prev.translate);
			return !std::isfinite(transSq) || transSq > (512.0f * 512.0f);
		}

		[[nodiscard]] bool IsDynamicAnimNodeType(const RE::NiAVObject* a_obj) noexcept
		{
			const auto* rtti = a_obj ? a_obj->GetRTTI() : nullptr;
			if (!rtti) {
				return false;
			}
			static const RE::NiRTTI* s_treeRtti = REL::Relocation<const RE::NiRTTI*>(RE::NiRTTI_BSTreeNode).get();
			static const RE::NiRTTI* s_leafRtti = REL::Relocation<const RE::NiRTTI*>(RE::NiRTTI_BSLeafAnimNode).get();
			static const RE::NiRTTI* s_billboardRtti = REL::Relocation<const RE::NiRTTI*>(RE::NiRTTI_NiBillboardNode).get();
			static const RE::NiRTTI* s_psysRtti = REL::Relocation<const RE::NiRTTI*>(RE::NiRTTI_NiParticleSystem).get();
			return (s_treeRtti && rtti->IsKindOf(s_treeRtti)) ||
			       (s_leafRtti && rtti->IsKindOf(s_leafRtti)) ||
			       (s_billboardRtti && rtti->IsKindOf(s_billboardRtti)) ||
			       (s_psysRtti && rtti->IsKindOf(s_psysRtti));
		}

		[[nodiscard]] bool IsMovablePhysicsRef(const RE::TESObjectREFR* a_ref) noexcept
		{
			if (!a_ref) {
				return false;
			}
			const auto refType = a_ref->GetFormType();
			if (refType == RE::FormType::ProjectileMissile || refType == RE::FormType::ProjectileArrow ||
			    refType == RE::FormType::ProjectileGrenade || refType == RE::FormType::ProjectileBeam ||
			    refType == RE::FormType::ProjectileFlame || refType == RE::FormType::ProjectileCone ||
			    refType == RE::FormType::ProjectileBarrier || refType == RE::FormType::PlacedHazard ||
			    refType == RE::FormType::Projectile || refType == RE::FormType::Hazard) {
				return true;
			}
			const auto* base = a_ref->GetBaseObject();
			if (!base) {
				return false;
			}
			const auto ft = base->GetFormType();
			return ft == RE::FormType::Misc || ft == RE::FormType::Weapon ||
			       ft == RE::FormType::Armor || ft == RE::FormType::AlchemyItem ||
			       ft == RE::FormType::Ingredient || ft == RE::FormType::Book ||
			       ft == RE::FormType::Ammo || ft == RE::FormType::KeyMaster ||
			       ft == RE::FormType::SoulGem || ft == RE::FormType::Scroll ||
			       ft == RE::FormType::Projectile || ft == RE::FormType::Explosion;
		}

		// Sanitizes stale NiAVObject::previousWorld on visible static geometry (e.g. SkyrimPrecombines
		// dissolved/re-attached chunks, reparented persistent buildings, async-streamed statics) while
		// preserving legitimate per-frame motion of Actors, NiTimeControllers, wind trees, and physics clutter.
		struct MotionSanitizeStats
		{
			std::uint64_t visitedNodes = 0;
			std::uint64_t adjustedObjects = 0;
			std::uint64_t visitedSkinTransforms = 0;
			std::uint64_t adjustedSkinTransforms = 0;
			std::uint64_t actorTeleportResets = 0;
		};

		std::uint32_t SanitizeSubtreeStaticMotion(RE::NiAVObject* a_root, MotionSanitizeStats* a_stats = nullptr)
		{
			if (!a_root || a_root->GetAppCulled()) {
				return 0;
			}
			struct WalkItem
			{
				RE::NiAVObject* obj = nullptr;
				bool            dynamicAncestor = false;
			};
			thread_local std::vector<WalkItem> s_stack;
			if (s_stack.capacity() < 512) {
				s_stack.reserve(512);
			}
			s_stack.clear();
			s_stack.push_back({ a_root, false });

			const bool includeTail = Config::Get().sparseMotionTraversal;
			std::uint32_t fixed = 0;
			while (!s_stack.empty()) {
				const WalkItem item = s_stack.back();
				s_stack.pop_back();
				auto* cur = item.obj;
				if (!cur || cur->GetAppCulled()) {
					continue;
				}
				if (a_stats) {
					++a_stats->visitedNodes;
				}
				auto* user = cur->GetUserData();
				if (user && user->As<RE::Actor>()) {
					if (HasActorTeleportJump(cur->world, cur->previousWorld)) {
						FlattenSubtreeMotion(cur);
						++fixed;
						if (a_stats) {
							++a_stats->actorTeleportResets;
						}
					}
					continue;
				}

				const bool isDynamic = item.dynamicAncestor ||
				                       (cur->GetControllers() != nullptr) ||
				                       (user && IsMovablePhysicsRef(user)) ||
				                       IsDynamicAnimNodeType(cur);
				const bool mismatch = isDynamic
				                          ? HasTeleportMotionDiscontinuity(cur->world, cur->previousWorld)
				                          : HasAnyTransformDiff(cur->world, cur->previousWorld);
				if (mismatch) {
					cur->previousWorld = cur->world;
					++fixed;
					if (a_stats) {
						++a_stats->adjustedObjects;
					}
				}
				if (auto* geo = cur->AsGeometry()) {
					if (auto* skin = geo->GetGeometryRuntimeData().skinInstance.get()) {
						const auto boneNeedsFix = [&](const RE::NiAVObject* a_bone) noexcept {
							if (!a_bone) {
								return false;
							}
							return isDynamic
							           ? HasTeleportMotionDiscontinuity(a_bone->world, a_bone->previousWorld)
							           : HasAnyTransformDiff(a_bone->world, a_bone->previousWorld);
						};
						if (skin->rootParent) {
							if (a_stats) {
								++a_stats->visitedSkinTransforms;
							}
							if (boneNeedsFix(skin->rootParent)) {
								skin->rootParent->previousWorld = skin->rootParent->world;
								++fixed;
								if (a_stats) {
									++a_stats->adjustedSkinTransforms;
								}
							}
						}
						if (skin->bones && skin->skinData) {
							const std::uint32_t boneCount = std::min({ skin->numMatrices, static_cast<std::uint32_t>(skin->skinData->bones), 512u });
							for (std::uint32_t bi = 0; bi < boneCount; ++bi) {
								if (auto* b = skin->bones[bi]) {
									if (a_stats) {
										++a_stats->visitedSkinTransforms;
									}
									if (boneNeedsFix(b)) {
										b->previousWorld = b->world;
										++fixed;
										if (a_stats) {
											++a_stats->adjustedSkinTransforms;
										}
									}
								}
							}
						}
					}
				}

				if (auto* node = cur->AsNode()) {
					MotionSlots::Push(node->GetChildren(), includeTail, [&](RE::NiAVObject* child, bool) {
						if (!child->GetAppCulled()) s_stack.push_back({ child, isDynamic });
					});
				}
			}
			return fixed;
		}

		std::uint32_t SanitizePostCutRoots(const std::vector<RE::NiAVObject*>& a_roots)
		{
			MotionSanitizeStats total{};
			std::uint64_t traversedRoots = 0;
			std::uint64_t skippedRoots = 0;
			std::uint32_t fixed = 0;
			for (auto* root : a_roots) {
				if (root && !root->GetAppCulled()) {
					++traversedRoots;
				} else {
					++skippedRoots;
				}
				MotionSanitizeStats current{};
				fixed += SanitizeSubtreeStaticMotion(root, &current);
				total.visitedNodes += current.visitedNodes;
				total.adjustedObjects += current.adjustedObjects;
				total.visitedSkinTransforms += current.visitedSkinTransforms;
				total.adjustedSkinTransforms += current.adjustedSkinTransforms;
				total.actorTeleportResets += current.actorTeleportResets;
			}
			g_postCutSanitizedNodes.fetch_add(fixed, std::memory_order_relaxed);
			g_postCutSanitizedFrames.fetch_add(1, std::memory_order_relaxed);
			g_postCutScannedRoots.fetch_add(a_roots.size(), std::memory_order_relaxed);
			g_postCutTraversedRoots.fetch_add(traversedRoots, std::memory_order_relaxed);
			g_postCutSkippedRoots.fetch_add(skippedRoots, std::memory_order_relaxed);
			g_postCutVisitedNodes.fetch_add(total.visitedNodes, std::memory_order_relaxed);
			g_postCutAdjustedObjects.fetch_add(total.adjustedObjects, std::memory_order_relaxed);
			g_postCutVisitedSkinTransforms.fetch_add(total.visitedSkinTransforms, std::memory_order_relaxed);
			g_postCutAdjustedSkinTransforms.fetch_add(total.adjustedSkinTransforms, std::memory_order_relaxed);
			g_postCutActorTeleportResets.fetch_add(total.actorTeleportResets, std::memory_order_relaxed);
			return fixed;
		}

		std::uint32_t ResetWorldSpaceParticles(RE::NiAVObject* a_root)
		{
			std::uint32_t resetCount = 0;
			WalkAV(a_root, [&](RE::NiAVObject* a_obj) {
				if (auto* psys = netimmerse_cast<RE::NiParticleSystem*>(a_obj); psys && psys->isWorldspace) {
					psys->resetSystem = true;
					++resetCount;
				}
			});
			return resetCount;
		}

		void RestoreMergedCollisions()
		{
			using Flag = RE::bhkNiCollisionObject::Flag;
			for (const auto& entry : g_stilledCollisions) {
				if (entry.obj) {
					if ((entry.savedFlags & static_cast<std::uint32_t>(Flag::kSyncOnUpdate)) != 0u) {
						entry.obj->flags.set(Flag::kSyncOnUpdate);
					}
				}
			}
			g_stilledCollisions.clear();
			g_stilledCollisionSet.clear();
		}

		void RestoreLooseCollisions()
		{
			using Flag = RE::bhkNiCollisionObject::Flag;
			for (const auto& entry : g_stilledLooseCollisions) {
				if (entry.obj) {
					if ((entry.savedFlags & static_cast<std::uint32_t>(Flag::kSyncOnUpdate)) != 0u) {
						entry.obj->flags.set(Flag::kSyncOnUpdate);
					}
				}
			}
			g_stilledLooseCollisions.clear();
		}

		void StillExteriorLooseObjects(RE::TESObjectCELL* a_cell)
		{
			if (!a_cell) {
				return;
			}
			using Flag = RE::bhkNiCollisionObject::Flag;
			std::unordered_set<const void*> seen;
			a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (!a_ref || a_ref->As<RE::Actor>()) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				auto* base = a_ref->GetBaseObject();
				if (!base) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				// Only still movable/inventory clutter types (weapons, armor, food, potions, books, misc, ammo, keys).
				const auto ft = base->GetFormType();
				const bool isLoose = (ft == RE::FormType::Misc || ft == RE::FormType::Weapon ||
				                      ft == RE::FormType::Armor || ft == RE::FormType::AlchemyItem ||
				                      ft == RE::FormType::Ingredient || ft == RE::FormType::Book ||
				                      ft == RE::FormType::Ammo || ft == RE::FormType::KeyMaster ||
				                      ft == RE::FormType::SoulGem || ft == RE::FormType::Scroll);
				if (!isLoose) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				auto* obj3D = a_ref->Get3D(false);
				if (!obj3D) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				WalkAV(obj3D, [&](RE::NiAVObject* a_obj) {
					if (auto* col = a_obj->collisionObject.get()) {
						if (auto* bhk = netimmerse_cast<RE::bhkNiCollisionObject*>(col); bhk && seen.insert(bhk).second) {
							const auto rawFlags = bhk->flags.underlying();
							if (bhk->flags.any(Flag::kSyncOnUpdate)) {
								g_stilledLooseCollisions.push_back({ RE::NiPointer<RE::bhkNiCollisionObject>(bhk), rawFlags });
								bhk->flags.reset(Flag::kSyncOnUpdate);
							}
						}
					}
				});
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}

		void SetSkyMode(RE::Sky* a_sky, RE::Sky::Mode a_mode)
		{
			if (!a_sky) {
				return;
			}
			static REL::Relocation<void (*)(RE::Sky*, RE::Sky::Mode)> setMode{ REL::RelocationID(25679, 26222) };
			setMode(a_sky, a_mode);
		}

		void RestoreExteriorSkyMode()
		{
			if (auto* sky = RE::Sky::GetSingleton()) {
				if (g_skyAtmoCulledOverridden) {
					g_skyAtmoCulledOverridden = false;
					if (sky->atmosphere && sky->atmosphere->root) {
						sky->atmosphere->root->SetAppCulled(g_savedSkyAtmoCulled);
					}
				}
				if (g_skyCloudsCulledOverridden) {
					g_skyCloudsCulledOverridden = false;
					if (sky->clouds && sky->clouds->root) {
						sky->clouds->root->SetAppCulled(g_savedSkyCloudsCulled);
					}
				}
				if (g_skyRootOverridden) {
					g_skyRootOverridden = false;
					if (sky->root) {
						sky->root->local.rotate = g_savedSkyRootRotate;
						sky->root->SetAppCulled(g_savedSkyRootCulled);
						RE::NiUpdateData upd{ CurrentEngineAnimTime(), RE::NiUpdateData::Flag::kNone };
						sky->root->Update(upd);
						FlattenSubtreeMotion(sky->root.get());
					}
				}
				if (g_skyFlagsOverridden) {
					g_skyFlagsOverridden = false;
					if (g_savedHideSkyFlag) {
						sky->flags.set(RE::Sky::Flags::kHideSky);
					}
				}
				if (g_skyModeOverridden) {
					g_skyModeOverridden = false;
					SetSkyMode(sky, g_savedSkyMode);
				}
			} else {
				g_skyAtmoCulledOverridden = false;
				g_skyCloudsCulledOverridden = false;
				g_skyRootOverridden = false;
				g_skyFlagsOverridden = false;
				g_skyModeOverridden = false;
			}
		}

		void ResolveLODNodes(
			RE::ShadowSceneNode* a_worldScene,
			RE::NiNode*&         a_outRoot,
			RE::NiAVObject*&     a_outLand,
			RE::NiAVObject*&     a_outRef,
			RE::NiAVObject*&     a_outTree) noexcept
		{
			a_outRoot = nullptr;
			a_outLand = nullptr;
			a_outRef = nullptr;
			a_outTree = nullptr;
			if (a_worldScene) {
				if (auto* obj = a_worldScene->GetObjectByName("LODRoot")) {
					a_outRoot = obj->AsNode();
				}
			}
			if (!a_outRoot && !REL::Module::IsVR()) {
				static REL::Relocation<RE::NiNode**> s_lodRoot{ REL::RelocationID(516928, 403439) };
				if (s_lodRoot.get() && *s_lodRoot.get()) {
					a_outRoot = *s_lodRoot.get();
				}
			}
			if (a_outRoot) {
				a_outLand = a_outRoot->GetObjectByName("LandLOD");
				a_outRef = a_outRoot->GetObjectByName("DistantRefLOD");
			}
			if (!REL::Module::IsVR()) {
				if (!a_outLand) {
					static REL::Relocation<RE::NiAVObject**> s_landLOD{ REL::RelocationID(516174, 402325) };
					if (s_landLOD.get()) {
						a_outLand = *s_landLOD.get();
					}
				}
				if (!a_outRef) {
					static REL::Relocation<RE::NiAVObject**> s_refLOD{ REL::RelocationID(516173, 402324) };
					if (s_refLOD.get()) {
						a_outRef = *s_refLOD.get();
					}
				}
				if (!a_outTree) {
					static REL::Relocation<RE::NiAVObject**> s_treeLOD{ REL::RelocationID(516170, 402321) };
					if (s_treeLOD.get()) {
						a_outTree = *s_treeLOD.get();
					}
				}
			}
			if (!a_outTree && a_outRef) {
				a_outTree = a_outRef->GetObjectByName("LOD Trees");
			}
		}

		struct LODSubtreeStats
		{
			std::uint32_t directChildren = 0;
			std::uint32_t culledDirectChildren = 0;
			std::uint32_t totalGeos = 0;
			std::uint32_t visibleGeos = 0;
			float         minDist = std::numeric_limits<float>::infinity();
			float         maxDist = 0.0f;
		};

		void InspectLODSubtreeRec(RE::NiAVObject* a_obj, bool a_ancestorCulled, const RE::NiPoint3& a_refPos, LODSubtreeStats& a_out)
		{
			if (!a_obj) {
				return;
			}
			const bool culled = a_ancestorCulled || a_obj->GetAppCulled();
			if (a_obj->AsGeometry()) {
				++a_out.totalGeos;
				if (!culled) {
					++a_out.visibleGeos;
					const float d = a_obj->worldBound.center.GetDistance(a_refPos);
					if (std::isfinite(d)) {
						a_out.minDist = std::min(a_out.minDist, d);
						a_out.maxDist = std::max(a_out.maxDist, d);
					}
				}
				return;
			}
			if (auto* node = a_obj->AsNode()) {
				const auto& ch = node->GetChildren();
				for (std::uint16_t i = 0; i < ch.size(); ++i) {
					if (auto* c = ch[i].get()) {
						InspectLODSubtreeRec(c, culled, a_refPos, a_out);
					}
				}
			}
		}

		LODSubtreeStats InspectLODSubtree(RE::NiAVObject* a_root, const RE::NiPoint3& a_refPos)
		{
			LODSubtreeStats stats{};
			if (!a_root) {
				return stats;
			}
			if (auto* node = a_root->AsNode()) {
				const auto& ch = node->GetChildren();
				for (std::uint16_t i = 0; i < ch.size(); ++i) {
					if (auto* c = ch[i].get()) {
						++stats.directChildren;
						if (c->GetAppCulled()) {
							++stats.culledDirectChildren;
						}
					}
				}
			}
			InspectLODSubtreeRec(a_root, false, a_refPos, stats);
			return stats;
		}

		// M4d/M4e: If BGSTerrainManager::Update culled intermediate LOD chunk nodes indoors (visibleGeos == 0
		// while totalGeos > 0), un-cull outer chunk nodes that are not wholly enclosed inside our loaded 3x3
		// exterior cell grid, saving each modified node's original flag for symmetric restore.
		std::uint32_t UncullOuterLODChunks(
			RE::NiAVObject*        a_root,
			const RE::NiTransform& a_toSourceInv,
			float                  a_gridMinX,
			float                  a_gridMaxX,
			float                  a_gridMinY,
			float                  a_gridMaxY,
			int                    a_depth = 0)
		{
			if (!a_root || a_depth > 3) {
				return 0;
			}
			if (g_mergedTreeLOD && a_root == g_mergedTreeLOD.get()) {
				return 0;
			}
			auto* node = a_root->AsNode();
			if (!node) {
				return 0;
			}
			std::uint32_t unculled = 0;
			const auto&   ch = node->GetChildren();
			for (std::uint16_t i = 0; i < ch.size(); ++i) {
				auto* c = ch[i].get();
				if (!c || (g_mergedTreeLOD && c == g_mergedTreeLOD.get())) {
					continue;
				}
				const RE::NiPoint3 extCenter = a_toSourceInv * c->worldBound.center;
				const float        r = std::isfinite(c->worldBound.radius) ? c->worldBound.radius : 0.0f;
				const bool         whollyInsideLoadedGrid =
					(r > 0.0f && r < 12000.0f) &&
					(extCenter.x - r >= a_gridMinX && extCenter.x + r <= a_gridMaxX) &&
					(extCenter.y - r >= a_gridMinY && extCenter.y + r <= a_gridMaxY);
				if (c->GetAppCulled()) {
					if (whollyInsideLoadedGrid) {
						// Truly enclosed inside our loaded 3x3 full-detail cells: keep culled and do not
						// recurse underneath a still-culled parent.
						continue;
					}
					g_unCulledLODNodes.push_back({ RE::NiPointer<RE::NiAVObject>(c), true });
					c->SetAppCulled(false);
					++unculled;
				}
				if (a_depth < 3 && c->AsNode()) {
					unculled += UncullOuterLODChunks(c, a_toSourceInv, a_gridMinX, a_gridMaxX, a_gridMinY, a_gridMaxY, a_depth + 1);
				}
			}
			return unculled;
		}

		void RestoreMergedExteriorLOD()
		{
			g_mergedLandLODAtomic.store(nullptr, std::memory_order_release);
			g_mergedDistantRefLODAtomic.store(nullptr, std::memory_order_release);
			if (!g_mergedLODActive && !g_mergedLandLOD && !g_mergedDistantRefLOD && !g_mergedTreeLOD && g_unCulledLODNodes.empty()) {
				return;
			}
			g_mergedLODActive = false;

			auto*      player = RE::PlayerCharacter::GetSingleton();
			auto*      curCell = player ? player->GetParentCell() : nullptr;
			const bool stillIndoors = curCell && curCell->IsInteriorCell();

			for (auto& saved : g_unCulledLODNodes) {
				if (saved.node) {
					saved.node->SetAppCulled(saved.origCulled);
				}
			}
			g_unCulledLODNodes.clear();

			auto restoreOne = [&](RE::NiPointer<RE::NiAVObject>& a_node, const RE::NiTransform& a_origLocal, bool a_origCulled) {
				if (!a_node) {
					return;
				}
				RE::NiPointer<RE::NiAVObject> keep = a_node;
				if (keep->parent && keep->parent != g_lodOrigRoot.get()) {
					keep->parent->DetachChild(keep.get());
				}
				keep->local = a_origLocal;
				if (g_lodOrigRoot && keep->parent == nullptr) {
					g_lodOrigRoot->AttachChild(keep.get(), true);
				}
				RE::NiUpdateData upd{};
				keep->Update(upd);
				FlattenSubtreeMotion(keep.get());
				keep->SetAppCulled(stillIndoors ? true : a_origCulled);
				a_node.reset();
			};

			restoreOne(g_mergedLandLOD, g_savedLandLODLocal, g_savedLandLODCulled);
			restoreOne(g_mergedDistantRefLOD, g_savedDistantRefLODLocal, g_savedDistantRefLODCulled);
			if (g_mergedTreeLOD) {
				g_mergedTreeLOD->SetAppCulled(stillIndoors ? true : g_savedTreeLODCulled);
				g_mergedTreeLOD.reset();
			}
		}

		[[nodiscard]] bool IsHeldCell(const RE::TESObjectCELL* a_cell) noexcept
		{
			if (!a_cell) {
				return false;
			}
			for (auto* c : g_heldCells) {
				if (c == a_cell) {
					return true;
				}
			}
			return a_cell == g_heldCell;
		}

		[[nodiscard]] bool IsHandedExterior(const RE::TESObjectCELL* a_cell) noexcept
		{
			if (!a_cell) {
				return false;
			}
			for (auto* c : g_handedExterior) {
				if (c == a_cell) {
					return true;
				}
			}
			return false;
		}

		[[nodiscard]] std::uint32_t PackGridKey(std::int16_t a_x, std::int16_t a_y) noexcept
		{
			return (static_cast<std::uint32_t>(static_cast<std::uint16_t>(a_x)) << 16) |
			       static_cast<std::uint32_t>(static_cast<std::uint16_t>(a_y));
		}

		[[nodiscard]] RE::NiAVObject* Cell3D(RE::TESObjectCELL* a_cell);
		[[nodiscard]] bool            IsDescendantOf(const RE::NiAVObject* a_obj, const RE::NiAVObject* a_root) noexcept;

		void ClearExteriorStreamingState()
		{
			GateDistance::Clear();
			g_exteriorPersistentSync.clear();
			g_exteriorSyncCursor = 0;
			g_exteriorPersistentAsync.clear();
			g_exteriorPersistentActors.clear();
			g_borrowedPersistent.clear();
			g_borrowedPersistentSet.clear();
			g_deferredWater = {};
		}

		[[nodiscard]] bool IsUnderAnyHeldCell(const RE::NiAVObject* a_obj) noexcept
		{
			if (!a_obj) {
				return false;
			}
			for (auto* c : g_heldCells) {
				if (auto* c3d = Cell3D(c); c3d && IsDescendantOf(a_obj, c3d)) {
					return true;
				}
			}
			return false;
		}

		void AttachRef3DToCell(RE::TESObjectCELL* a_cell, RE::TESObjectREFR* a_ref)
		{
			if (!a_cell || !a_ref || a_cell->cellState.get() != RE::TESObjectCELL::CellState::kAttached) {
				return;
			}
			auto* loaded = a_cell->GetRuntimeData().loadedData;
			if (!loaded || !loaded->cell3D) {
				return;
			}
			auto* obj3D = a_ref->Get3D(false);
			if (!obj3D || obj3D->parent != nullptr) {
				return;
			}
			static REL::Relocation<void (*)(RE::TESObjectCELL*, RE::TESObjectREFR*, bool, bool)> attachRef3D{
				REL::RelocationID(18683, 19165)
			};
			std::scoped_lock lock(PortalGraphSyncMutex());
			attachRef3D(a_cell, a_ref, true, false);
		}

		void RecordBorrowedPersistent(RE::FormID a_refID, RE::NiNode* a_origParent)
		{
			if (a_refID != 0 && g_borrowedPersistentSet.insert(a_refID).second) {
				g_borrowedPersistent.push_back(BorrowedPersistent{ a_refID, RE::NiPointer<RE::NiNode>(a_origParent) });
			}
		}

		enum class PersistentAdoptResult
		{
			kSkipped,
			kAlreadyInHeld,
			kInLiveWorldScene,
			kAdoptedUnparented,
			kAdoptedReparented
		};

		PersistentAdoptResult AdoptExteriorPersistentRef(
			RE::TESObjectCELL*   a_targetCell,
			RE::TESObjectREFR*   a_ref,
			RE::ShadowSceneNode* a_worldScene)
		{
			if (!a_targetCell || !a_ref || a_targetCell->cellState.get() != RE::TESObjectCELL::CellState::kAttached) {
				return PersistentAdoptResult::kSkipped;
			}
			auto* obj3D = a_ref->Get3D(false);
			if (!obj3D) {
				return PersistentAdoptResult::kSkipped;
			}
			if (IsUnderAnyHeldCell(obj3D)) {
				return PersistentAdoptResult::kAlreadyInHeld;
			}
			if (a_worldScene && IsDescendantOf(obj3D, a_worldScene)) {
				return PersistentAdoptResult::kInLiveWorldScene;
			}

			RE::NiPointer<RE::NiAVObject> keep(obj3D);
			RE::NiPointer<RE::NiNode>     origParent(obj3D->parent);
			if (origParent) {
				origParent->DetachChild(obj3D);
			}
			if (obj3D->parent != nullptr) {
				return PersistentAdoptResult::kSkipped;
			}

			AttachRef3DToCell(a_targetCell, a_ref);
			if (obj3D->parent != nullptr && IsUnderAnyHeldCell(obj3D)) {
				RecordBorrowedPersistent(a_ref->GetFormID(), origParent.get());
				return origParent ? PersistentAdoptResult::kAdoptedReparented : PersistentAdoptResult::kAdoptedUnparented;
			}

			// Roll back detachment if engine refused to attach the 3D to targetCell.
			if (origParent && obj3D->parent == nullptr) {
				origParent->AttachChild(obj3D, true);
			}
			return PersistentAdoptResult::kSkipped;
		}

		void QueueRef3DAsync(RE::TESObjectREFR* a_ref, RE::TESObjectCELL* a_ownerCell)
		{
			if (!a_ref || !a_ownerCell ||
			    a_ownerCell->cellState.get() != RE::TESObjectCELL::CellState::kAttached ||
			    !a_ownerCell->GetRuntimeData().loadedData) {
				return;
			}
			static REL::Relocation<void**>                                                       ioMgrPtr{ REL::RelocationID(514183, 400332) };
			static REL::Relocation<std::uint32_t (*)(RE::TES*, RE::TESObjectCELL*, std::int32_t)> getPriority{ REL::RelocationID(13176, 13321) };
			static REL::Relocation<void (*)(void*, RE::TESObjectREFR*, std::uint32_t, bool)>     queueRef{ REL::RelocationID(12910, 13057) };
			auto* ioMgr = ioMgrPtr.get() ? *ioMgrPtr.get() : nullptr;
			auto* tes = RE::TES::GetSingleton();
			if (!ioMgr || !tes) {
				return;
			}
			const auto prio = getPriority(tes, a_ownerCell, 0);
			queueRef(ioMgr, a_ref, prio, false);
		}

		bool AdoptReadyExteriorPersistent()
		{
			if (g_exteriorPersistentAsync.empty()) {
				return false;
			}
			bool       adoptedAny = false;
			const bool persistentDetached = !g_heldWorldSpace || !g_heldWorldSpace->persistentCell ||
			                                g_heldWorldSpace->persistentCell->cellState.get() != RE::TESObjectCELL::CellState::kAttached;
			auto* worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			for (std::size_t i = 0; i < g_exteriorPersistentAsync.size();) {
				const auto& item = g_exteriorPersistentAsync[i];
				auto*       ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(item.refID);
				if (!ref || ref->IsDisabled() || ref->IsDeleted() || !item.targetCell ||
				    item.targetCell->cellState.get() != RE::TESObjectCELL::CellState::kAttached) {
					g_exteriorPersistentAsync.erase(g_exteriorPersistentAsync.begin() + static_cast<std::ptrdiff_t>(i));
					continue;
				}
				if (ref->Get3D(false)) {
					const auto res = AdoptExteriorPersistentRef(item.targetCell, ref, worldScene);
					if (res == PersistentAdoptResult::kAdoptedUnparented || res == PersistentAdoptResult::kAdoptedReparented) {
						adoptedAny = true;
					} else if (res == PersistentAdoptResult::kAlreadyInHeld && persistentDetached) {
						RecordBorrowedPersistent(item.refID, nullptr);
					}
					g_exteriorPersistentAsync.erase(g_exteriorPersistentAsync.begin() + static_cast<std::ptrdiff_t>(i));
					continue;
				}
				++i;
			}
			return adoptedAny;
		}

		bool ProcessExteriorPersistentSlice()
		{
			if (g_exteriorSyncCursor >= g_exteriorPersistentSync.size()) {
				return false;
			}
			bool            adoptedAny = false;
			const bool      persistentDetached = !g_heldWorldSpace || !g_heldWorldSpace->persistentCell ||
			                                     g_heldWorldSpace->persistentCell->cellState.get() != RE::TESObjectCELL::CellState::kAttached;
			auto*           worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			const auto      sliceStart = Clock::now();
			constexpr int   kMaxRefsPerFrame = 8;
			constexpr float kMaxBudgetMs = 4.0f;
			int             done = 0;
			while (g_exteriorSyncCursor < g_exteriorPersistentSync.size() && done < kMaxRefsPerFrame) {
				const auto& item = g_exteriorPersistentSync[g_exteriorSyncCursor++];
				auto*       ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(item.refID);
				if (!ref || ref->IsDisabled() || ref->IsDeleted() || !item.targetCell ||
				    item.targetCell->cellState.get() != RE::TESObjectCELL::CellState::kAttached) {
					continue;
				}
				auto* obj3D = ref->Get3D(false);
				if (!obj3D) {
					ref->Load3D(false);
					obj3D = ref->Get3D(false);
				}
				if (obj3D) {
					const auto res = AdoptExteriorPersistentRef(item.targetCell, ref, worldScene);
					if (res == PersistentAdoptResult::kAdoptedUnparented || res == PersistentAdoptResult::kAdoptedReparented) {
						adoptedAny = true;
					} else if (res == PersistentAdoptResult::kAlreadyInHeld && persistentDetached) {
						RecordBorrowedPersistent(item.refID, nullptr);
					}
				}
				++done;
				const float elapsedMs = std::chrono::duration<float, std::milli>(Clock::now() - sliceStart).count();
				if (elapsedMs >= kMaxBudgetMs) {
					break;
				}
			}
			return adoptedAny;
		}

		// Local form and extra-data checks only. Runtime script bindings remain unknown.
		[[nodiscard]] ColdStatics::Candidate WaterSurface(RE::TESObjectREFR* ref, RE::TESObjectCELL* owner,
		                                                  RE::TESWorldSpace* world)
		{
			if (!ref || !world || !owner || ref->IsDisabled() || ref->IsDeleted() ||
			    owner->IsInteriorCell() || owner != ref->GetParentCell() || owner->GetRuntimeData().worldSpace != world ||
			    owner->cellState.get() != RE::TESObjectCELL::CellState::kAttached) return {};
			auto* base = ref->GetBaseObject();
			if (!base || !base->Is(RE::FormType::Activator) || base->IsDeleted() || base->IsMarker()) return {};
			auto* acti = static_cast<RE::TESObjectACTI*>(base);
			auto* water = acti->waterForm;
			using Flags = RE::TESObjectACTI::RecordFlags;
			constexpr auto interactive = Flags::kDangerous | Flags::kObstacle | Flags::kChildCanUse;
			if (!water || water->IsDeleted() || !water->GetFormID() || (base->GetFormFlags() & interactive) ||
			    !acti->flags.any(RE::TESObjectACTI::ActiFlags::kNoDisplacement) ||
			    !acti->fullName.empty() || acti->numKeywords || acti->soundActivate || acti->BGSDestructibleObjectForm::data ||
			    !ColdStatics::WaterSurfaceModel(acti->model)) return {};
			using Extra = RE::ExtraDataType;
			for (auto type : { Extra::kActivateRef, Extra::kActivateRefChildren, Extra::kOpenCloseActivateRef,
			         Extra::kTeleport, Extra::kLock, Extra::kOwnership, Extra::kContainerChanges, Extra::kPrimitive,
			         Extra::kLinkedRef, Extra::kLinkedRefChildren, Extra::kEnableStateParent, Extra::kEnableStateChildren,
			         Extra::kAliasInstanceArray, Extra::kFromAlias, Extra::kTextDisplayData, Extra::kInteraction,
			         Extra::kScriptedAnimDependence }) {
				if (ref->extraList.HasType(type)) return {};
			}
			const auto pos = ref->GetPosition();
			const auto grid = ColdStatics::Coordinates(pos.x, pos.y);
			auto* coords = owner->GetCoordinates();
			if (!grid || !coords || !grid->Matches(coords->cellX, coords->cellY)) return {};
			return { ref->GetFormID(), base->GetFormID(), *grid,
			         { ColdStatics::Kind::WaterActivator, owner->GetFormID(), water->GetFormID() } };
		}

		// The persistent scan also sees city gates in the forward ring of an ordinary
		// interior exit. Collect IDs there, then resolve links outside the cell visitor.
		struct GateRefs
		{
			std::array<RE::FormID, 16> ids{};
			std::size_t count{};
			void Remember(RE::FormID id)
			{
				if (!id || count == ids.size()) return;
				for (std::size_t i = 0; i < count; ++i)
					if (ids[i] == id) return;
				ids[count++] = id;
			}
		};
		GateRefs g_gateRefs;
		GateRecovery::Batch g_gateCut;
		GateRefs g_gateFollow;
		Clock::time_point g_gateFollowAt;
		RE::FormID g_gateFollowWorld{};
		std::uint32_t g_gateFollowBatch{};

		void TraceGateModel(const char* stage, std::uint32_t batch, RE::FormID id)
		{
			if (!Config::Get().verboseLog || !id) return;
			auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
			auto* base = ref ? ref->GetBaseObject() : nullptr;
			auto* cell = ref ? ref->GetParentCell() : nullptr;
			auto* world = ref ? ref->GetWorldspace() : nullptr;
			auto* tes = RE::TES::GetSingleton();
			std::scoped_lock lock(PortalGraphSyncMutex());
			auto* obj = ref ? ref->Get3D(false) : nullptr;
			auto* fade = obj ? obj->AsFadeNode() : nullptr;
			unsigned hidden{}, missing{}, depth{}, meshes{}, visible{};
			for (auto* node = obj; node && node->parent && depth < 256; ++depth) {
				auto* parent = node->parent;
				bool found = false;
				MotionSlots::Push(parent->GetChildren(), true, [&](RE::NiAVObject* child, bool) { found |= child == node; });
				hidden += parent->GetAppCulled();
				missing += !found;
				node = parent;
			}
			if (obj) WalkAV(obj, [&](RE::NiAVObject* n) {
				if (!n->AsGeometry()) return;
				++meshes;
				auto* branch = n;
				for (unsigned i = 0; i < 128 && branch && branch != obj && !branch->GetAppCulled(); ++i)
					branch = branch->parent;
				visible += branch == obj && !obj->GetAppCulled() && !hidden;
			}, true);
			logger::info("[GateModel] state batch={} stage={} ref={:08X} base={:08X} world={:08X} owner={:08X} "
				"loaded={} parented={} underWorld={} culled={} hiddenParents={} missingLinks={} fade={:.4g} meshes={} unculled={}",
				batch, stage, id, base ? base->GetFormID() : 0u, world ? world->GetFormID() : 0u,
				cell ? cell->GetFormID() : 0u, obj != nullptr, obj && obj->parent,
				tes && tes->objRoot && IsDescendantOf(obj, tes->objRoot), obj && obj->GetAppCulled(),
				hidden, missing, fade ? fade->GetRuntimeData().currentFade : -1.0f, meshes, visible);
		}

		void CollectExteriorPersistentRefs(RE::TESWorldSpace* a_worldSpace, RE::FormID a_linkedDoorID, std::uint32_t a_batch)
		{
			ClearExteriorStreamingState();
			g_gateRefs = {};
			if (HoldingCityGate()) g_gateRefs.Remember(a_linkedDoorID);
			if (!a_worldSpace || !a_worldSpace->persistentCell || g_heldCells.empty()) {
				return;
			}
			std::unordered_map<std::uint32_t, RE::TESObjectCELL*> gridMap;
			for (auto* cell : g_heldCells) {
				if (auto* coords = cell ? cell->GetCoordinates() : nullptr) {
					gridMap[PackGridKey(static_cast<std::int16_t>(coords->cellX), static_cast<std::int16_t>(coords->cellY))] = cell;
				}
			}
			if (gridMap.empty()) {
				return;
			}

			const bool persistentDetached = (a_worldSpace->persistentCell->cellState.get() != RE::TESObjectCELL::CellState::kAttached);
			auto*      worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			int        adoptedUnparented = 0;
			int        adoptedReparented = 0;
			int        alreadyInHeld = 0;
			int        skippedLiveWorld = 0;
			int        queuedAsync = 0;
			int        queuedSync = 0;
			int        persistentActors = 0;
			unsigned   deferredWater = 0;
			const auto& cfg = Config::Get();
			if (cfg.restoreSweptWater && cfg.deferColdWater && g_heldColdExterior && persistentDetached)
				g_deferredWater = { a_batch, a_worldSpace->GetFormID(), g_heldCell->GetFormID() };

			a_worldSpace->persistentCell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted()) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				const RE::FormID id = a_ref->GetFormID();
				const bool       isLinked = (a_linkedDoorID != 0 && id == a_linkedDoorID);
				const auto       pos = a_ref->GetPosition();
				const auto       rx = static_cast<std::int16_t>(std::floor(pos.x / 4096.0f));
				const auto       ry = static_cast<std::int16_t>(std::floor(pos.y / 4096.0f));
				auto             it = gridMap.find(PackGridKey(rx, ry));
				RE::TESObjectCELL* targetCell = (it != gridMap.end()) ? it->second : (isLinked ? g_heldCells.front() : nullptr);
				if (!targetCell) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				if (auto* actor = a_ref->As<RE::Actor>()) {
					if (!actor->IsDead()) {
						g_exteriorPersistentActors.push_back(id);
						++persistentActors;
					}
					return RE::BSContainer::ForEachResult::kContinue;
				}
				auto* base = a_ref->GetBaseObject();
				if (!base || (!isLinked && static_cast<RE::TESObject*>(base)->IsMarker())) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				if (cfg.allowCityGates && base->Is(RE::FormType::Door) &&
				    CityGate::CandidateBase(a_worldSpace->GetFormID(), base->GetFormID()))
					g_gateRefs.Remember(id);
				const bool loaded = a_ref->Get3D(false) != nullptr;
				if (isLinked && base->Is(RE::FormType::Door) &&
				    CityGate::DeferLinkedLoad(g_cityGate, id, base->GetFormID(),
				        cfg.allowCityGates && cfg.recoverColdCityGates, g_heldColdExterior, targetCell == g_heldCell, loaded)) {
					// Update already loads this exact door at READY. Do not create a
					// borrowed model in the first slice if the host might take over.
					if (cfg.verboseLog) {
						logger::info("[GateModel] defer batch={} ref={:08X} cell={:08X} until=ready",
							a_batch, id, targetCell->GetFormID());
					}
					return RE::BSContainer::ForEachResult::kContinue;
				}
				if (loaded) {
					switch (AdoptExteriorPersistentRef(targetCell, a_ref, worldScene)) {
					case PersistentAdoptResult::kAdoptedUnparented:
						++adoptedUnparented;
						break;
					case PersistentAdoptResult::kAdoptedReparented:
						++adoptedReparented;
						break;
					case PersistentAdoptResult::kAlreadyInHeld:
						if (persistentDetached) {
							RecordBorrowedPersistent(id, nullptr);
						}
						++alreadyInHeld;
						break;
					case PersistentAdoptResult::kInLiveWorldScene:
						++skippedLiveWorld;
						break;
					default:
						break;
					}
					return RE::BSContainer::ForEachResult::kContinue;
				}
				// Cold previews can leave borrowed water with 3D but no parent after release.
				// Skyrim may still attach a deferred surface before crossing (r10).
				const ColdStatics::WaterPreview preview{ cfg.deferColdWater, g_heldColdExterior, persistentDetached, isLinked, loaded };
				if (preview.MayDefer() &&
				    base->Is(RE::FormType::Activator) && !base->IsDeleted()) {
					auto* acti = static_cast<RE::TESObjectACTI*>(base);
					auto* water = acti->waterForm;
					using Flags = RE::TESObjectACTI::RecordFlags;
					constexpr auto interactive = Flags::kDangerous | Flags::kObstacle | Flags::kChildCanUse;
					if (water && !water->IsDeleted() && water->GetFormID() &&
					    acti->flags.any(RE::TESObjectACTI::ActiFlags::kNoDisplacement) &&
					    !(base->GetFormFlags() & interactive) && a_ref->GetParentCell() == targetCell) {
						++deferredWater;
						if (g_deferredWater.batch) {
							const auto surface = WaterSurface(a_ref, targetCell, a_worldSpace);
							const bool tracked = g_deferredWater.Remember(surface);
							if (cfg.verboseLog) {
								logger::info("[SweptWater] defer batch={} ref={:08X} base={:08X} water={:08X} cell={:08X} tracked={}",
									a_batch, id, base->GetFormID(), water->GetFormID(), targetCell->GetFormID(), tracked);
							}
						}
						if (cfg.verboseLog) {
							logger::info("[ColdWater] defer batch={} ref={:08X} base={:08X} water={:08X} cell={:08X}",
								a_batch, id, base->GetFormID(), water->GetFormID(), targetCell->GetFormID());
						}
						return RE::BSContainer::ForEachResult::kContinue;
					}
				}
				// QueueRef3DAsync only completes for kAttached owner cells; detached persistentCell refs use sliced Load3D.
				auto* pCell = a_ref->GetParentCell();
				if (!isLinked && pCell &&
				    pCell->cellState.get() == RE::TESObjectCELL::CellState::kAttached &&
				    pCell->GetRuntimeData().loadedData != nullptr) {
					QueueRef3DAsync(a_ref, pCell);
					if (persistentDetached) {
						RecordBorrowedPersistent(id, nullptr);
					}
					g_exteriorPersistentAsync.push_back(ExteriorPersistentRef{ id, targetCell, false });
					++queuedAsync;
				} else {
					ExteriorPersistentRef entry{ id, targetCell, isLinked };
					if (isLinked) {
						g_exteriorPersistentSync.insert(g_exteriorPersistentSync.begin(), entry);
					} else {
						g_exteriorPersistentSync.push_back(entry);
					}
					++queuedSync;
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});

			if (cfg.verboseLog) {
				if (g_heldColdExterior && cfg.deferColdWater) {
					logger::info("[ColdWater] scan batch={} center={:08X} persistentDetached={} deferred={}",
						a_batch, g_heldCell->GetFormID(), persistentDetached, deferredWater);
				}
				logger::info("[RemoteCell] Exterior persistent scan ({}): adoptedNow={} (unparented={}, reparented={}), alreadyHeld={}, liveSkip={}, asyncQueued={}, slicedSync={}, actors={}",
					a_worldSpace->GetFormEditorID() ? a_worldSpace->GetFormEditorID() : "unnamed",
					adoptedUnparented + adoptedReparented, adoptedUnparented, adoptedReparented,
					alreadyInHeld, skippedLiveWorld, queuedAsync, queuedSync, persistentActors);
			}
		}

		void StillSubtreeCollisions(RE::NiAVObject* a_root, bool a_resetFirst)
		{
			if (a_resetFirst) {
				RestoreMergedCollisions();
			}
			if (!a_root) {
				return;
			}
			using Flag = RE::bhkNiCollisionObject::Flag;
			std::vector<RE::NiAVObject*> stack;
			stack.push_back(a_root);
			while (!stack.empty()) {
				auto* cur = stack.back();
				stack.pop_back();
				if (auto* user = cur->GetUserData(); user && user->As<RE::Actor>()) {
					continue;
				}
				if (auto* col = cur->collisionObject.get()) {
					if (auto* bhk = netimmerse_cast<RE::bhkNiCollisionObject*>(col); bhk && g_stilledCollisionSet.insert(bhk).second) {
						const auto rawFlags = bhk->flags.underlying();
						if (bhk->flags.any(Flag::kSyncOnUpdate)) {
							g_stilledCollisions.push_back({ RE::NiPointer<RE::bhkNiCollisionObject>(bhk), rawFlags });
							bhk->flags.reset(Flag::kSyncOnUpdate);
						}
					}
				}
				if (auto* node = cur->AsNode()) {
					const auto& ch = node->GetChildren();
					for (auto i = ch.size(); i > 0; --i) {
						const auto childIdx = static_cast<decltype(ch.size())>(i - 1);
						if (ch[childIdx]) {
							stack.push_back(ch[childIdx].get());
						}
					}
				}
			}
		}

		void StillMergedCollisions(RE::NiAVObject* a_cell3D)
		{
			StillSubtreeCollisions(a_cell3D, true);
		}

		[[nodiscard]] int PromoteActorsToHigh(RE::TESObjectCELL* a_cell)
		{
			int promoted = 0;
			if (!a_cell || !PreviewPhysics::Space{ g_heldIsExterior, a_cell->IsInteriorCell() }.CanPromote()) {
				return 0;
			}
			a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (auto* actor = a_ref ? a_ref->As<RE::Actor>() : nullptr; actor && !actor->IsDead()) {
					actor->MoveToHigh();
					++promoted;
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			return promoted;
		}

		[[nodiscard]] RE::NiPoint3 RotateAbsExtent(const RE::NiMatrix3& a_m, const RE::NiPoint3& a_ext) noexcept
		{
			return {
				std::abs(a_m.entry[0][0]) * a_ext.x + std::abs(a_m.entry[0][1]) * a_ext.y + std::abs(a_m.entry[0][2]) * a_ext.z,
				std::abs(a_m.entry[1][0]) * a_ext.x + std::abs(a_m.entry[1][1]) * a_ext.y + std::abs(a_m.entry[1][2]) * a_ext.z,
				std::abs(a_m.entry[2][0]) * a_ext.x + std::abs(a_m.entry[2][1]) * a_ext.y + std::abs(a_m.entry[2][2]) * a_ext.z
			};
		}

		std::uint32_t UnfixSubtreeFixedBounds(RE::NiAVObject* a_root)
		{
			std::uint32_t unfixed = 0;
			WalkAV(a_root, [&](RE::NiAVObject* a_obj) {
				if (a_obj->GetFlags().any(RE::NiAVObject::Flag::kFixedBound)) {
					if (g_savedFixedSet.insert(a_obj).second) {
						g_savedFixed.push_back({ RE::NiPointer<RE::NiAVObject>(a_obj), a_obj->worldBound });
					}
					a_obj->GetFlags().reset(RE::NiAVObject::Flag::kFixedBound);
					++unfixed;
				}
			});
			return unfixed;
		}

		// M4b: Capture original BSMultiBound shapes and unfix kFixedBound BEFORE moving & Update(upd).
		// Normal BSMultiBoundNodes (exterior cell3Ds & all 4 land quads/cell) auto-transform their shape
		// inside BSMultiBoundNode::UpdateDownwardPass (SE 74933), whereas BSMultiBoundRoom (SE 74155) skips it.
		// Applying a_toSource directly from captured native shapes AFTER Update(upd) prevents double-transform
		// AND eliminates stale uninitialized oldWorld drift on freshly built TESObjectLAND quads.
		void CaptureAndUnfixBounds(RE::NiAVObject* a_cell3D)
		{
			g_savedAABBs.clear();
			g_savedOBBs.clear();
			g_savedFixed.clear();
			g_savedFixedSet.clear();
			g_mergedRooms.clear();

			std::unordered_set<const RE::BSMultiBoundShape*> seenShapes;
			WalkAV(a_cell3D, [&](RE::NiAVObject* a_obj) {
				if (a_obj->GetFlags().any(RE::NiAVObject::Flag::kFixedBound)) {
					if (g_savedFixedSet.insert(a_obj).second) {
						g_savedFixed.push_back({ RE::NiPointer<RE::NiAVObject>(a_obj), a_obj->worldBound });
					}
					a_obj->GetFlags().reset(RE::NiAVObject::Flag::kFixedBound);
				}
				if (auto* mbn = a_obj->AsMultiBoundNode()) {
					if (auto* room = mbn->GetMultiBoundRoom()) {
						g_mergedRooms.insert(room);
					}
					if (auto* mb = mbn->multiBound.get(); mb && mb->data) {
						auto* shp = mb->data.get();
						if (seenShapes.insert(shp).second) {
							if (auto* obb = netimmerse_cast<RE::BSMultiBoundOBB*>(shp)) {
								g_savedOBBs.push_back({
									RE::NiPointer<RE::BSMultiBoundNode>(mbn),
									RE::NiPointer<RE::BSMultiBoundOBB>(obb),
									obb->center,
									obb->size,
									obb->rotation
								});
							} else if (auto* aabb = netimmerse_cast<RE::BSMultiBoundAABB*>(shp)) {
								g_savedAABBs.push_back({
									RE::NiPointer<RE::BSMultiBoundNode>(mbn),
									RE::NiPointer<RE::BSMultiBoundAABB>(aabb),
									aabb->center,
									aabb->size
								});
							}
						}
					}
				}
			});
		}

		void PropagateBoundToParents(RE::NiAVObject* a_child, const RE::NiAVObject* a_stopAt)
		{
			if (!a_child) {
				return;
			}
			for (auto* p = a_child->parent; p; p = p->parent) {
				if (!p->AsMultiBoundNode()) {
					p->UpdateWorldBound();
				}
				if (p == a_stopAt || p == g_lodOrigRoot.get()) {
					break;
				}
			}
		}

		void ApplyMergedMultiBounds(RE::NiAVObject* a_root, const RE::NiTransform& a_toSource)
		{
			for (const auto& s : g_savedOBBs) {
				if (s.shape) {
					s.shape->center = a_toSource * s.center;
					s.shape->size = s.size;
					s.shape->rotation = a_toSource.rotate * s.rotation;
				}
				if (s.node) {
					s.node->UpdateWorldBound();
					PropagateBoundToParents(s.node.get(), a_root);
				}
			}
			for (const auto& s : g_savedAABBs) {
				if (s.shape) {
					s.shape->center = a_toSource * s.center;
					s.shape->size = RotateAbsExtent(a_toSource.rotate, s.size);
				}
				if (s.node) {
					s.node->UpdateWorldBound();
					PropagateBoundToParents(s.node.get(), a_root);
				}
			}
			if (a_root) {
				a_root->UpdateWorldBound();
			}
		}

		void RestoreMergedMultiBounds()
		{
			for (const auto& s : g_savedAABBs) {
				if (s.shape) {
					s.shape->center = s.center;
					s.shape->size = s.size;
				}
				if (s.node) {
					s.node->UpdateWorldBound();
					PropagateBoundToParents(s.node.get(), g_scene.get());
				}
			}
			for (const auto& s : g_savedOBBs) {
				if (s.shape) {
					s.shape->center = s.center;
					s.shape->size = s.size;
					s.shape->rotation = s.rotation;
				}
				if (s.node) {
					s.node->UpdateWorldBound();
					PropagateBoundToParents(s.node.get(), g_scene.get());
				}
			}
			g_savedAABBs.clear();
			g_savedOBBs.clear();
			g_mergedRooms.clear();
		}

		void RestoreFixedBounds()
		{
			for (const auto& f : g_savedFixed) {
				if (f.object) {
					const float curR = f.object->worldBound.radius;
					if ((!std::isfinite(curR) || curR <= 0.0f) &&
					    std::isfinite(f.bound.radius) && f.bound.radius > 0.0f) {
						f.object->worldBound = f.bound;
					}
					f.object->GetFlags().set(RE::NiAVObject::Flag::kFixedBound);
				}
			}
			g_savedFixed.clear();
			g_savedFixedSet.clear();
		}

		void RefreshExteriorMergedSubtree()
		{
			if (!g_merged || !g_heldIsExterior || !g_mergeGroupRoot) {
				return;
			}
			std::uint32_t updated = 0;
			std::uint32_t unfixed = 0;
			for (auto* c : g_heldCells) {
				auto* c3d = Cell3D(c);
				auto* rootNode = c3d ? c3d->AsNode() : nullptr;
				if (!rootNode) {
					continue;
				}
				unfixed += UnfixSubtreeFixedBounds(rootNode);

				const auto checkChildren = [&](RE::NiNode* a_parent) {
					if (!a_parent) {
						return;
					}
					const RE::NiTransform& pWorld = a_parent->world;
					const auto&            ch = a_parent->GetChildren();
					using idx_t = decltype(ch.size());
					for (idx_t i = 0; i < ch.size(); ++i) {
						auto* child = ch[i].get();
						if (!child || child->GetAppCulled() || child->AsMultiBoundNode() || g_exteriorRefreshSkipped.contains(child)) {
							continue;
						}
						if (auto* user = child->GetUserData(); user && user->As<RE::Actor>()) {
							continue;
						}
						const RE::NiPoint3 expected = child->GetFlags().any(RE::NiAVObject::Flag::kSaveExternalGeometryData)
						                                  ? pWorld.translate
						                                  : (pWorld * child->local.translate);
						if (expected.GetSquaredDistance(child->world.translate) > 4.0f) {
							StillSubtreeCollisions(child, false);
							RE::NiUpdateData upd{};
							child->Update(upd);
							FlattenSubtreeMotion(child);
							ResetWorldSpaceParticles(child);
							if (expected.GetSquaredDistance(child->world.translate) > 4.0f) {
								// Custom/constrained node did not converge to parent*local; never thrash it again.
								g_exteriorRefreshSkipped.insert(child);
							}
							++updated;
						}
					}
				};

				const auto& slots = rootNode->GetChildren();
				using sidx_t = decltype(slots.size());
				for (sidx_t s = 0; s < slots.size(); ++s) {
					auto* slotObj = slots[s].get();
					if (!slotObj) {
						continue;
					}
					if (auto* slotNode = slotObj->AsNode()) {
						// Only check child ref subtrees; never call Update() on cell3D BSMultiBoundNode ancestors.
						checkChildren(slotNode);
					}
				}
			}
			if ((updated > 0 || unfixed > 0) && Config::Get().verboseLog) {
				logger::info("[RemoteCell] Exterior post-merge refresh: updated={} unfixed={} (t={:.2f}s)",
					updated, unfixed, g_exteriorMergedSec);
			}
		}

		struct PortalGraphPrepStats
		{
			std::uint32_t unk58Total = 0;
			std::uint32_t unk58Adopted = 0;
			std::uint32_t unk78Total = 0;
			std::uint32_t unk78Adopted = 0;
			std::uint32_t unk90Total = 0;
			std::uint32_t unk90Adopted = 0;
			std::uint32_t unhidden = 0;
			bool          portalSharedUnparented = false;
			bool          portalSharedMoved = false;
		};

		void RestoreMergedPortalGraph()
		{
			for (const auto& obj : g_unhiddenAlwaysRender) {
				if (obj) {
					obj->SetAppCulled(true);
				}
			}
			g_unhiddenAlwaysRender.clear();

			if (g_movedPortalShared) {
				RE::NiPointer<RE::NiAVObject> keep = g_movedPortalShared;
				if (g_alwaysRenderHolder && keep->parent == g_alwaysRenderHolder.get()) {
					g_alwaysRenderHolder->DetachChild(keep.get());
				}
				if (g_movedPortalSharedParent && keep->parent == nullptr) {
					g_movedPortalSharedParent->SetAt(g_movedPortalSharedIdx, keep.get());
					g_movedPortalSharedParent->UpdateWorldBound();
					PropagateBoundToParents(g_movedPortalSharedParent.get(), g_scene.get());
				}
				g_movedPortalShared.reset();
				g_movedPortalSharedParent.reset();
				g_movedPortalSharedIdx = 0;
			}

			if (g_alwaysRenderHolder) {
				for (const auto& child : g_attachedAlwaysRender) {
					if (child && child->parent == g_alwaysRenderHolder.get()) {
						g_alwaysRenderHolder->DetachChild(child.get());
					}
				}
				if (g_alwaysRenderHolder->parent) {
					g_alwaysRenderHolder->parent->DetachChild(g_alwaysRenderHolder.get());
				}
				g_alwaysRenderHolder.reset();
			}
			g_attachedAlwaysRender.clear();
		}

		PortalGraphPrepStats PrepareMergedPortalGraph(RE::TESObjectCELL* a_cell, RE::NiAVObject* a_cell3D, bool a_underObjRoot)
		{
			RestoreMergedPortalGraph();
			PortalGraphPrepStats stats{};
			auto* rootNode = a_cell3D ? a_cell3D->AsNode() : nullptr;
			auto* loaded = a_cell ? a_cell->GetRuntimeData().loadedData : nullptr;
			auto* pg = loaded ? loaded->portalGraph.get() : nullptr;
			if (!rootNode || !pg) {
				return stats;
			}

			auto ensureHolder = [&]() -> bool {
				if (!g_alwaysRenderHolder) {
					g_alwaysRenderHolder = RE::NiPointer<RE::NiNode>(RE::NiNode::Create());
					if (!g_alwaysRenderHolder) {
						return false;
					}
					g_alwaysRenderHolder->name = "LFAlwaysRenderHolder";
				}
				return true;
			};

			std::unordered_set<const RE::NiAVObject*> seen;
			auto collectUnparented = [&](RE::NiAVObject* a_obj) -> bool {
				if (!a_obj || a_obj == a_cell3D || a_obj->parent != nullptr || !seen.insert(a_obj).second) {
					return false;
				}
				if (!ensureHolder()) {
					return false;
				}
				if (a_obj->GetAppCulled()) {
					// ShadowSceneNode::Cull clears kHidden on alwaysRenderChildren; preserve disabled/deleted refs.
					auto* ref = a_obj->GetUserData();
					if (!ref || (!ref->IsDisabled() && !ref->IsDeleted())) {
						a_obj->SetAppCulled(false);
						g_unhiddenAlwaysRender.emplace_back(a_obj);
						++stats.unhidden;
					}
				}
				g_alwaysRenderHolder->AttachChild(a_obj, true);
				g_attachedAlwaysRender.emplace_back(a_obj);
				return true;
			};

			if (pg->portalSharedNode) {
				if (pg->portalSharedNode->parent == nullptr) {
					stats.portalSharedUnparented = collectUnparented(pg->portalSharedNode.get());
				} else if (a_underObjRoot) {
					// Main::Cull's ObjectLODRoot loop explicitly skips cell3D->children[6]->children[0]
					// ("Shared Portal Geometry"). Move it once into LFAlwaysRenderHolder (slot >= 9) while merged
					// under ObjectLODRoot, then restore it cleanly to slot6[0] on UnmergeFromWorld.
					const auto& rootChildren = rootNode->GetChildren();
					if (rootChildren.size() > 6 && rootChildren[6]) {
						if (auto* slot6 = rootChildren[6]->AsNode()) {
							const auto& s6Children = slot6->GetChildren();
							if (s6Children.size() > 0 && s6Children[0].get() == pg->portalSharedNode.get() &&
							    seen.insert(pg->portalSharedNode.get()).second && ensureHolder()) {
								RE::NiPointer<RE::NiAVObject> keep(pg->portalSharedNode.get());
								slot6->DetachChildAt(0);
								g_alwaysRenderHolder->AttachChild(keep.get(), true);
								g_movedPortalShared = keep;
								g_movedPortalSharedParent.reset(slot6);
								g_movedPortalSharedIdx = 0;
								stats.portalSharedMoved = true;
							}
						}
					}
				}
			}

			// BSPortalGraph +0x58 (unk58) is active alwaysRenderChildren (BSTArray<NiPointer<NiAVObject>>),
			// drained from pendingAlwaysRenderAdds (+0x78) once the cell has ever been visited.
			stats.unk58Total = static_cast<std::uint32_t>(pg->unk58.size());
			for (void* raw : pg->unk58) {
				if (auto* obj = static_cast<RE::NiAVObject*>(raw); obj && collectUnparented(obj)) {
					++stats.unk58Adopted;
				}
			}

			stats.unk78Total = static_cast<std::uint32_t>(pg->unk78.size());
			for (const auto& obj : pg->unk78) {
				if (collectUnparented(obj.get())) {
					++stats.unk78Adopted;
				}
			}

			stats.unk90Total = static_cast<std::uint32_t>(pg->unk90.size());
			for (const auto& obj : pg->unk90) {
				if (collectUnparented(obj.get())) {
					++stats.unk90Adopted;
				}
			}

			if (g_alwaysRenderHolder) {
				rootNode->AttachChild(g_alwaysRenderHolder.get(), true);
			}
			return stats;
		}

		[[nodiscard]] RE::NiAVObject* Cell3D(RE::TESObjectCELL* a_cell);

		[[nodiscard]] RE::NiNode* ChooseMergeParent(RE::TESObjectCELL* a_hostCell, RE::TESObjectREFR* a_sourceDoor)
		{
			auto* tes = RE::TES::GetSingleton();
			if (!a_hostCell || !a_hostCell->IsInteriorCell()) {
				return tes ? tes->objRoot : nullptr;
			}
			if (a_sourceDoor) {
				// F7: ExtraRoom::room is a BSMultiBoundRoom, NOT a NiNode (clib only forward-declares it). The
				// old code reinterpret_cast it to NiNode and called AttachChild/DetachChild on it, which wrote
				// into a non-node object: the merged cell was never in the scene graph (nothing to render behind
				// the doorway) and the host room object was corrupted. Resolve the room's real BSMultiBoundNode.
				if (auto* er = a_sourceDoor->extraList.GetByType<RE::ExtraRoom>(); er && er->room) {
					auto*        roomHost3D = Cell3D(a_hostCell);
					auto*        roomHostNode = roomHost3D ? roomHost3D->AsNode() : nullptr;
					RE::NiNode*  resolved = nullptr;
					if (roomHostNode) {
						WalkAV(roomHostNode, [&](RE::NiAVObject* a_obj) {
							if (resolved) {
								return;
							}
							if (auto* mbn = a_obj->AsMultiBoundNode(); mbn && mbn->GetMultiBoundRoom() == er->room.get()) {
								resolved = mbn;
							}
						});
					}
					if (resolved) {
						return resolved;
					}
					logger::warn("[RemoteCell] ExtraRoom on door 0x{:08X} has no matching BSMultiBoundNode in the host cell; "
								 "falling back to the room search",
						a_sourceDoor->GetFormID());
				}
			}
			auto* host3D = Cell3D(a_hostCell);
			auto* hostNode = host3D ? host3D->AsNode() : nullptr;
			if (!hostNode) {
				return tes ? tes->objRoot : nullptr;
			}

			// Search BSMultiBoundRooms inside host interior containing the doorway (or player) position.
			// Note: some interior mods push unused RoomMarkers far outside the playable area (e.g. Z=-1211).
			// If neither the door nor the player lies in any room, NEVER fall back to an arbitrary disconnected
			// room (whose bounds/portal frustum will cull the merged cell to zero); fall through to slot 5.
			if (a_sourceDoor) {
				const auto            doorPos = a_sourceDoor->GetPosition();
				auto*                 player = RE::PlayerCharacter::GetSingleton();
				const auto            playerPos = player ? player->GetPosition() : doorPos;
				RE::BSMultiBoundNode* matchDoorRoom = nullptr;
				RE::BSMultiBoundNode* matchPlayerRoom = nullptr;
				std::size_t           roomCount = 0;
				WalkAV(hostNode, [&](RE::NiAVObject* a_obj) {
					if (auto* mbn = a_obj->AsMultiBoundNode(); mbn && mbn->GetMultiBoundRoom()) {
						++roomCount;
						if (!matchDoorRoom && mbn->QPointWithin(doorPos)) {
							matchDoorRoom = mbn;
						}
						if (!matchPlayerRoom && player && mbn->QPointWithin(playerPos)) {
							matchPlayerRoom = mbn;
						}
					}
				});
				if (matchDoorRoom) {
					return matchDoorRoom;
				}
				if (matchPlayerRoom) {
					return matchPlayerRoom;
				}
				if (roomCount > 0 && Config::Get().verboseLog) {
					logger::info("[RemoteCell] Door 0x{:08X} is outside all {} room(s) in host cell; attaching under cell traversal slot",
						a_sourceDoor->GetFormID(), roomCount);
				}
			}

			// Interior without rooms (e.g. Warmaiden's / Bannered Mare / Breezehome):
			// hang under a non-culled traversed child slot (slot 3 static geometry first, then 5/2).
			const auto& children = hostNode->GetChildren();
			using idx_t = decltype(children.size());
			for (const idx_t idx : { idx_t(3), idx_t(5), idx_t(2) }) {
				if (idx < children.size() && children[idx] && !children[idx]->GetAppCulled() && children[idx]->AsNode()) {
					return children[idx]->AsNode();
				}
			}
			return hostNode;
		}

		[[nodiscard]] bool HasTimeController(RE::NiAVObject* a_root)
		{
			bool any = false;
			WalkAV(a_root, [&](RE::NiAVObject* a_obj) {
				if (!any && a_obj->GetControllers() != nullptr) {
					any = true;
				}
			});
			return any;
		}

		void CollectAnimatedNodes(RE::TESObjectCELL* a_cell)
		{
			g_mergedAnimated.clear();
			if (!a_cell) {
				return;
			}
			a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (!a_ref || a_ref->As<RE::Actor>()) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				if (auto* base = a_ref->GetBaseObject(); base && base->Is(RE::FormType::Door)) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				if (auto* obj3D = a_ref->Get3D(false); obj3D && !obj3D->GetAppCulled() && HasTimeController(obj3D)) {
					g_mergedAnimated.emplace_back(obj3D);
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}

		[[nodiscard]] bool IsDescendantOf(const RE::NiAVObject* a_obj, const RE::NiAVObject* a_root) noexcept
		{
			for (int depth = 0; a_obj && depth < 256; ++depth) {
				if (a_obj == a_root) {
					return true;
				}
				a_obj = a_obj->parent;
			}
			return false;
		}

		template <class Fn>
		void CallWithIgnoreMultiBounds(RE::NiCullingProcess& a_process, Fn&& a_fn)
		{
			static const RE::NiRTTI* s_bscRtti = REL::Relocation<const RE::NiRTTI*>(RE::NiRTTI_BSCullingProcess).get();
			const auto*              rtti = a_process.GetRTTI();
			if (rtti && s_bscRtti && rtti->IsKindOf(s_bscRtti)) {
				auto&      cull = static_cast<RE::BSCullingProcess&>(a_process);
				const auto prev = cull.cullMode;
				if (prev != static_cast<std::int32_t>(RE::BSCullingProcess::BSCPCullingType::kAllPass) &&
					prev != static_cast<std::int32_t>(RE::BSCullingProcess::BSCPCullingType::kAllFail)) {
					cull.cullMode = static_cast<std::int32_t>(RE::BSCullingProcess::BSCPCullingType::kIgnoreMultiBounds);
					a_fn();
					cull.cullMode = prev;
					return;
				}
			}
			a_fn();
		}

		struct RoomCullHook
		{
			static void Thunk(RE::BSMultiBoundRoom* a_this, RE::NiCullingProcess& a_process)
			{
				if (g_mergedCell3DAtomic.load(std::memory_order_acquire) &&
				    Config::g_fast.roomCullBypass.load(std::memory_order_relaxed) &&
				    a_this && g_mergedRooms.contains(a_this)) {
					if (Config::g_fast.verboseLog.load(std::memory_order_relaxed)) {
						g_roomCullHits.fetch_add(1, std::memory_order_relaxed);
					}
					CallWithIgnoreMultiBounds(a_process, [&]() { func(a_this, a_process); });
					return;
				}
				func(a_this, a_process);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct PortalSharedCullHook
		{
			static void Thunk(RE::NiAVObject* a_this, RE::NiCullingProcess& a_process)
			{
				auto* mergedRoot = g_mergedCell3DAtomic.load(std::memory_order_acquire);
				if (mergedRoot && Config::g_fast.roomCullBypass.load(std::memory_order_relaxed) &&
				    a_this && IsDescendantOf(a_this, mergedRoot)) {
					if (Config::g_fast.verboseLog.load(std::memory_order_relaxed)) {
						g_portalSharedHits.fetch_add(1, std::memory_order_relaxed);
					}
					CallWithIgnoreMultiBounds(a_process, [&]() { func(a_this, a_process); });
					return;
				}
				func(a_this, a_process);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		[[nodiscard]] std::uintptr_t PreviewKey(const void* object) noexcept
		{
			return reinterpret_cast<std::uintptr_t>(object);
		}

		void BeginInteriorCull(RE::TESObjectCELL* host, RE::NiAVObject* root, bool outdoorRoot, int index)
		{
			auto& run = InteriorActors::previewCull;
			run.Close();
			const auto cfg = Config::Get();
			if (!cfg.interiorActorPreviewCull || !cfg.showMergedActors || !cfg.nativeClipMask ||
			    !cfg.enableLiveDoorway || !g_actorCullHooked || !g_bscCullHooked || !outdoorRoot ||
			    index < 2 || !host || host->IsInteriorCell() || !g_heldCell || !g_heldCell->IsInteriorCell()) return;
			auto* cell = root ? root->AsNode() : nullptr;
			if (!cell || cell->GetChildren().size() <= 3) return;
			const auto& slots = cell->GetChildren();
			if (!slots[0] || !slots[3] || !slots[0]->AsNode() || !slots[3]->AsNode()) return;
			run.Open(PreviewKey(cell), PreviewKey(slots[0].get()), PreviewKey(slots[3].get()));
			run.Tick();
			if (cfg.verboseLog) {
				logger::info("[ActorDispatch] open door={:08X} cell={:08X} index={}", g_heldDoor, g_heldCell->GetFormID(), index);
			}
		}

		void EndInteriorCull()
		{
			auto& run = InteriorActors::previewCull;
			if (!run.Cell()) return;
			const auto s = run.Close();
			if (Config::Get().verboseLog) {
				logger::info("[ActorDispatch] close door={:08X} ticks={} checks={} anchors={} natural={} submitted7={} "
					"submitted2={} submitted5={} outside5={} overflow={} overlap={} peakModels={} capacity={}",
					g_heldDoor, s.ticks, s.checks, s.anchors, s.natural, s.submitted7, s.submitted2, s.submitted5,
					s.outside5, s.overflow, s.overlap, s.peakModels, InteriorActors::PreviewCull::capacity);
			}
		}

		template <int Tag>
		struct Process1Hook
		{
			// The exterior scene walker sends the direct children of each ordinary
			// branch to Process1. Use a sibling already being checked by the world
			// camera. Never infer a camera from a shader, view counter or clock.
			static void CheckInterior(RE::BSCullingProcess* process, RE::NiAVObject* object,
				std::uint32_t arg, unsigned tick)
			{
				using namespace InteriorActors;
				auto& run = previewCull;
				if (!object || !process || !process->camera || !object->parent) return;
				const auto parent = PreviewKey(object->parent);
				const auto actorSlot = run.Actors();
				const bool natural = parent == actorSlot || PreviewKey(object) == actorSlot;
				if (!natural && (parent != run.Statics() || !run.Pending(tick))) return;
				if (process->camera != RE::Main::WorldRootCamera()) return;
				if (natural) {
					run.Visit(tick, PreviewKey(object));
					return;
				}
				auto* root = g_mergedCell3DAtomic.load(std::memory_order_acquire);
				if (!root || PreviewKey(root) != run.Cell() || object->parent->parent != root) return;
				const auto mode = process->cullMode;
				using Mode = RE::BSCullingProcess::BSCPCullingType;
				if (mode == static_cast<std::int32_t>(Mode::kAllPass) ||
				    mode == static_cast<std::int32_t>(Mode::kAllFail)) return;
				PreviewCull::List todo;
				if (!run.Claim(tick, todo) || !NativeRenderLite::InteriorMaskActive(root)) return;
				const auto cfg = Config::Get();
				if (!cfg.enabled || !cfg.showMergedActors || !cfg.interiorActorPreviewCull ||
				    !cfg.nativeClipMask || !cfg.enableLiveDoorway) return;
				// Reacquire live siblings under the existing graph guard. The engine
				// call below runs without a graph lock, using only local references.
				std::array<RE::NiPointer<RE::NiAVObject>, PreviewCull::capacity> live{};
				RE::NiPointer<RE::NiNode> branch;
				{
					std::unique_lock guard(PortalGraphSyncMutex(), std::try_to_lock);
					if (!guard || tick != run.Current() || g_mergedCell3DAtomic.load() != root) return;
					auto* node = root->AsNode();
					if (!node || node->GetAppCulled() || node->GetChildren().size() <= 3) return;
					const auto& slots = node->GetChildren();
					if (!slots[0] || PreviewKey(slots[0].get()) != actorSlot || slots[3].get() != object->parent) return;
					branch.reset(slots[0]->AsNode());
					if (!branch || branch->parent != root || branch->GetAppCulled()) return;
					const auto& children = branch->GetChildren();
					for (decltype(children.size()) j = 0; j < children.size(); ++j) {
						auto* child = children[j].get();
						if (!child || child->parent != branch.get()) continue;
						for (unsigned i = 0; i < todo.count; ++i) {
							const auto& pick = todo.items[i];
							if (PreviewKey(child) != pick.model) continue;
							auto* ref = child->GetUserData();
							if (ref && ref->GetFormID() == pick.ref && ref->Get3D(false) == child &&
							    ref->GetParentCell() == g_heldCell && !ref->IsDisabled())
								live[i].reset(child);
						}
					}
				}
				for (unsigned i = 0; i < todo.count; ++i) {
					auto* child = live[i].get();
					if (!child || child->parent != branch.get() || child->GetAppCulled() ||
					    branch->parent != root || branch->GetAppCulled() || root->GetAppCulled() ||
					    g_mergedCell3DAtomic.load() != root || !NativeRenderLite::InteriorMaskActive(root)) continue;
					const auto& pick = todo.items[i];
					auto& trace = GatePreview::trace;
					const bool inDoor = pick.code == 5 && cfg.interiorActorAperture &&
						NativeRenderLite::InteriorActorInDoor(root, process->camera, child->worldBound);
					if (pick.code == 5 && !inDoor && trace.Active())
						trace.Mark(trace.Find(pick.model), outsidePortal);
					if (!run.Take(tick, pick, inDoor)) continue;
					const auto hit = pick.code == 5 ? submittedPortal : (pick.code == 7 ? submittedPass : submittedZero);
					if (trace.Active()) trace.Mark(trace.Find(pick.model), hit);
					// Use the original operation for this exact process. Its own
					// bounds, visibility, fade, skin and draw logic stay in charge.
					func(process, child, arg);
				}
			}

			static const NativeRenderLite::CullFrame& CachedCullFrame(
				const RE::NiAVObject* mergedRoot,
				const RE::BSCullingProcess* process) noexcept
			{
				struct Cache
				{
					const RE::NiAVObject*       root{};
					const RE::BSCullingProcess* proc{};
					const RE::NiCamera*         cam{};
					std::uint64_t               doorGen{};
					float                       ex{}, ey{}, ez{};
					float                       fx{}, fy{}, fz{};
					NativeRenderLite::CullFrame frame{};
				};
				thread_local Cache s_cache{};
				const auto*        cam = process ? process->camera : nullptr;
				const auto         gen = NativeRenderLite::DoorGeneration();
				const float        ex = cam ? cam->world.translate.x : 0.0f;
				const float        ey = cam ? cam->world.translate.y : 0.0f;
				const float        ez = cam ? cam->world.translate.z : 0.0f;
				const float        fx = cam ? cam->world.rotate.entry[0][0] : 0.0f;
				const float        fy = cam ? cam->world.rotate.entry[1][0] : 0.0f;
				const float        fz = cam ? cam->world.rotate.entry[2][0] : 0.0f;
				if (s_cache.root == mergedRoot && s_cache.proc == process && s_cache.cam == cam &&
				    s_cache.doorGen == gen &&
				    s_cache.ex == ex && s_cache.ey == ey && s_cache.ez == ez &&
				    s_cache.fx == fx && s_cache.fy == fy && s_cache.fz == fz) {
					return s_cache.frame;
				}
				s_cache.root = mergedRoot;
				s_cache.proc = process;
				s_cache.cam = cam;
				s_cache.doorGen = gen;
				s_cache.ex = ex;
				s_cache.ey = ey;
				s_cache.ez = ez;
				s_cache.fx = fx;
				s_cache.fy = fy;
				s_cache.fz = fz;
				s_cache.frame = NativeRenderLite::BeginCullFrame(mergedRoot, process);
				return s_cache.frame;
			}

			static const NativeRenderLite::CullFrame& CachedLastMainCull(const RE::NiAVObject* mergedRoot) noexcept
			{
				struct LastCache
				{
					const RE::NiAVObject*       root{};
					std::uint32_t               seq{ 1u };
					NativeRenderLite::CullFrame frame{};
				};
				thread_local LastCache s_last{};
				const std::uint32_t    seq = NativeRenderLite::MainCullSeq();
				if (s_last.root == mergedRoot && s_last.seq == seq && (seq & 1u) == 0u) [[likely]] {
					return s_last.frame;
				}
				s_last.frame = NativeRenderLite::LastMainCull(mergedRoot);
				s_last.root = mergedRoot;
				const std::uint32_t seqAfter = NativeRenderLite::MainCullSeq();
				s_last.seq = (seqAfter == seq && (seqAfter & 1u) == 0u) ? seqAfter : 1u;
				return s_last.frame;
			}

			[[nodiscard]] static bool IsRigidEarlyCullForm(const RE::TESBoundObject* base) noexcept
			{
				if (!base) {
					return false;
				}
				switch (base->GetFormType()) {
				case RE::FormType::Static:
				case RE::FormType::StaticCollection:
				case RE::FormType::Furniture:
				case RE::FormType::Container:
				case RE::FormType::Misc:
				case RE::FormType::Book:
				case RE::FormType::Ingredient:
				case RE::FormType::AlchemyItem:
				case RE::FormType::Weapon:
				case RE::FormType::Armor:
				case RE::FormType::Ammo:
				case RE::FormType::Flora:
				case RE::FormType::Tree:
				case RE::FormType::Grass:
					return true;
				default:
					return false;
				}
			}

			// R79 Pass 1: Pure pointer parent-chain check (zero virtual calls, zero RTTI, zero container lookups).
			// Rejects all ~35k non-merged host scene nodes per frame before touching any virtual table.
			[[nodiscard]] static bool FindUnderMerged(
				const RE::NiAVObject*  a_object,
				const RE::NiAVObject*  a_mergedRoot,
				const RE::NiAVObject*& a_directChild) noexcept
			{
				a_directChild = nullptr;
				if (a_object == a_mergedRoot) {
					return true;
				}
				const RE::NiAVObject* prev = a_object;
				const RE::NiAVObject* cur = a_object->parent;
				for (int depth = 0; cur && depth < 256; ++depth) {
					if (cur == a_mergedRoot) {
						a_directChild = prev;
						return true;
					}
					prev = cur;
					cur = cur->parent;
				}
				return false;
			}

			// R79 Pass 2: Invoked ONLY for merged nodes that already failed the 3-ns SphereOutsideDoorway test.
			// Preserves every R77 protection rule (actors, door leaves, particles, lines, billboards,
			// MultiBoundNodes, fixed bounds, distant LOD, slot[0] actor branches, controllers, skinned meshes).
			[[nodiscard]] static bool IsSafeToEarlyCullMergedNode(
				RE::NiAVObject*       a_object,
				const RE::NiAVObject* a_mergedRoot,
				const RE::NiAVObject* a_directChild,
				const RE::NiAVObject* a_distantRoot) noexcept
			{
				if (auto* geo = a_object->AsGeometry()) {
					const auto type = geo->type.get();
					const bool rigidTri =
						type != RE::BSGeometry::Type::kLines &&
						type != RE::BSGeometry::Type::kDynamicLines &&
						type != RE::BSGeometry::Type::kParticles &&
						type != RE::BSGeometry::Type::kStripParticles &&
						type != RE::BSGeometry::Type::kParticleShaderDynamicTriShape &&
						type != RE::BSGeometry::Type::kInstanceGroup &&
						geo->GetGeometryRuntimeData().skinInstance == nullptr;
					if (!rigidTri) {
						return false;
					}
				} else if (a_object->AsFadeNode() != nullptr) {
					auto* u = a_object->GetUserData();
					if (!u || u->As<RE::Actor>() != nullptr || !IsRigidEarlyCullForm(u->GetBaseObject())) {
						return false;
					}
				} else {
					return false;
				}

				// Protect interior slot[0] (actor branch) directly under merged cell3D.
				if (!g_heldIsExterior && a_directChild) {
					if (auto* mNode = const_cast<RE::NiAVObject*>(a_mergedRoot)->AsNode()) {
						const auto& ch = mNode->GetChildren();
						if (!ch.empty() && ch[0].get() == a_directChild) {
							return false;
						}
					}
				}

				static const RE::NiRTTI* const kBillboardRtti =
					REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_NiBillboardNode }.get();
				const auto* landLod = g_heldIsExterior ? g_mergedLandLODAtomic.load(std::memory_order_relaxed) : nullptr;
				const auto* refLod = g_heldIsExterior ? g_mergedDistantRefLODAtomic.load(std::memory_order_relaxed) : nullptr;

				RE::NiAVObject* cur = a_object;
				for (int depth = 0; cur && cur != a_mergedRoot && depth < 256; ++depth) {
					if (cur == a_distantRoot ||
					    cur->GetFlags().any(RE::NiAVObject::Flag::kFixedBound) ||
					    cur->AsMultiBoundNode() != nullptr ||
					    cur->AsParticlesGeom() != nullptr ||
					    cur->AsLinesGeom() != nullptr ||
					    GateDistance::Contains(cur) ||
					    DoorGeometry::IsExemptDoorLeaf(cur)) {
						return false;
					}
					if (kBillboardRtti) {
						const auto* rtti = cur->GetRTTI();
						if (rtti && rtti->IsKindOf(kBillboardRtti)) {
							return false;
						}
					}
					if (auto* u = cur->GetUserData(); u && u->As<RE::Actor>() != nullptr) {
						return false;
					}
					if (g_heldIsExterior && cur->parent && cur->parent->parent == a_mergedRoot &&
					    cur->parent != landLod && cur->parent != refLod) {
						// Protect exterior cell slot[0] (actor branch).
						if (auto* cellNode = cur->parent->AsNode()) {
							const auto& ch = cellNode->GetChildren();
							if (!ch.empty() && ch[0].get() == cur) {
								return false;
							}
						}
					}
					cur = cur->parent;
				}
				return true;
			}

			static void Thunk(RE::BSCullingProcess* a_this, RE::NiAVObject* a_object, std::uint32_t a_arg2)
			{
				auto* mergedRoot = g_mergedCell3DAtomic.load(std::memory_order_acquire);
				if (!mergedRoot) [[likely]] {
					if (GateDistance::Contains(a_object) &&
					    (!a_this || !a_this->camera || a_this->camera != RE::Main::WorldRootCamera())) [[unlikely]] {
						if (Config::g_fast.verboseLog.load(std::memory_order_relaxed)) {
							g_lodShadowSkipHits.fetch_add(1, std::memory_order_relaxed);
						}
						return;
					}
					if (const auto tick = InteriorActors::previewCull.Current()) [[unlikely]] {
						CheckInterior(a_this, a_object, a_arg2, tick);
					}
					if (GatePreview::trace.Active() && a_object && a_this) [[unlikely]] {
						if (const auto t = GatePreview::trace.Find(reinterpret_cast<std::uintptr_t>(a_object))) {
							const bool main = a_this->camera && a_this->camera == RE::Main::WorldRootCamera();
							const auto hits = main ? GatePreview::Visited | GatePreview::Camera : GatePreview::Visited;
							GatePreview::trace.Mark(t, hits);
							InteriorActors::frames.Mark(t, hits);
						}
					}
					func(a_this, a_object, a_arg2);
					return;
				}

				if (!a_object) [[unlikely]] {
					func(a_this, a_object, a_arg2);
					return;
				}

				if (GateDistance::Contains(a_object) &&
				    (!a_this || !a_this->camera || a_this->camera != RE::Main::WorldRootCamera())) [[unlikely]] {
					if (Config::g_fast.verboseLog.load(std::memory_order_relaxed)) {
						g_lodShadowSkipHits.fetch_add(1, std::memory_order_relaxed);
					}
					return;
				}

				const RE::NiAVObject* directChild = nullptr;
				if (!FindUnderMerged(a_object, mergedRoot, directChild)) [[likely]] {
					if (GatePreview::trace.Active() && a_this) [[unlikely]] {
						if (const auto t = GatePreview::trace.Find(reinterpret_cast<std::uintptr_t>(a_object))) {
							const bool main = a_this->camera && a_this->camera == RE::Main::WorldRootCamera();
							const auto hits = main ? GatePreview::Visited | GatePreview::Camera : GatePreview::Visited;
							GatePreview::trace.Mark(t, hits);
							InteriorActors::frames.Mark(t, hits);
						}
					}
					func(a_this, a_object, a_arg2);
					return;
				}

				const bool isMainCam = a_this && a_this->camera && a_this->camera == RE::Main::WorldRootCamera();
				const bool verbose = Config::g_fast.verboseLog.load(std::memory_order_relaxed);

				if (!isMainCam) {
					// M4e: Never queue merged LandLOD / DistantRefLOD into non-main-camera culling passes.
					if (a_this && a_this->camera) {
						const auto* landLod = g_mergedLandLODAtomic.load(std::memory_order_acquire);
						const auto* refLod = g_mergedDistantRefLODAtomic.load(std::memory_order_acquire);
						if ((landLod && a_object == landLod) || (refLod && a_object == refLod)) {
							if (verbose) {
								g_lodShadowSkipHits.fetch_add(1, std::memory_order_relaxed);
							}
							return;
						}
					}
					if (verbose) {
						g_nonMainMergedHits.fetch_add(1, std::memory_order_relaxed);
					}
					const auto& last = CachedLastMainCull(mergedRoot);
					if (last.active && !last.doorVisible) {
						if (verbose) {
							g_shadowDoorCullHits.fetch_add(1, std::memory_order_relaxed);
						}
						return;
					}
					if (!g_heldIsExterior && last.active && last.doorVisible && last.subFrustumValid &&
					    a_object != mergedRoot && a_object->parent != mergedRoot &&
					    a_object->GetControllers() == nullptr) {
						const auto& b = a_object->worldBound;
						if (DoorwayCull::SphereOutsideDoorway(
						        last.planes, { b.center.x, b.center.y, b.center.z }, b.radius, 64.0, 0.08) &&
						    IsSafeToEarlyCullMergedNode(a_object, mergedRoot, directChild, last.distantRoot)) {
							if (verbose) {
								g_shadowNodeCullHits.fetch_add(1, std::memory_order_relaxed);
							}
							return;
						}
					}
					if (GatePreview::trace.Active() && a_this) [[unlikely]] {
						if (const auto t = GatePreview::trace.Find(reinterpret_cast<std::uintptr_t>(a_object))) {
							GatePreview::trace.Mark(t, GatePreview::Visited);
							InteriorActors::frames.Mark(t, GatePreview::Visited);
						}
					}
					func(a_this, a_object, a_arg2);
					return;
				}

				// Main camera path for merged nodes.
				const auto& cf = CachedCullFrame(mergedRoot, a_this);

				// R77 Layer 1 (main camera): When the expanded doorway quad lies strictly outside the
				// main camera's verified frustum, skip the entire merged subtree before any virtual checks.
				if (cf.active && !cf.doorVisible) {
					if (verbose) {
						g_doorwayWholeCullHits.fetch_add(1, std::memory_order_relaxed);
					}
					NativeRenderLite::RecordEarlyCull(true);
					return;
				}

				if (const auto tick = InteriorActors::previewCull.Current()) [[unlikely]] {
					CheckInterior(a_this, a_object, a_arg2, tick);
				}
				if (GatePreview::trace.Active()) [[unlikely]] {
					if (const auto t = GatePreview::trace.Find(reinterpret_cast<std::uintptr_t>(a_object))) {
						const auto hits = GatePreview::Visited | GatePreview::Camera;
						GatePreview::trace.Mark(t, hits);
						InteriorActors::frames.Mark(t, hits);
					}
				}

				// R77 Layer 2: Conservative 5-plane doorway sub-frustum CPU culling (sphere test first,
				// RTTI/protection check only on outside candidates).
				if (cf.active && cf.doorVisible && cf.subFrustumValid &&
				    a_object != mergedRoot && a_object->parent != mergedRoot &&
				    a_object->GetControllers() == nullptr) {
					const auto& b = a_object->worldBound;
					if (DoorwayCull::SphereOutsideDoorway(
					        cf.planes, { b.center.x, b.center.y, b.center.z }, b.radius) &&
					    IsSafeToEarlyCullMergedNode(a_object, mergedRoot, directChild, cf.distantRoot)) {
						if (verbose) {
							g_doorwayNodeCullHits.fetch_add(1, std::memory_order_relaxed);
						}
						NativeRenderLite::RecordEarlyCull(false);
						return;
					}
				}

				if (Config::g_fast.roomCullBypass.load(std::memory_order_relaxed) && a_this) {
					const auto     prev = a_this->cullMode;
					constexpr auto kAllPass = static_cast<std::int32_t>(RE::BSCullingProcess::BSCPCullingType::kAllPass);
					constexpr auto kAllFail = static_cast<std::int32_t>(RE::BSCullingProcess::BSCPCullingType::kAllFail);
					constexpr auto kIgnoreMB = static_cast<std::int32_t>(RE::BSCullingProcess::BSCPCullingType::kIgnoreMultiBounds);
					if (prev != kAllPass && prev != kAllFail && prev != kIgnoreMB) {
						if (verbose) {
							g_process1BypassHits.fetch_add(1, std::memory_order_relaxed);
						}
						a_this->cullMode = kIgnoreMB;
						func(a_this, a_object, a_arg2);
						a_this->cullMode = prev;
						return;
					}
				}
				func(a_this, a_object, a_arg2);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct ParabolicProcess1Hook
		{
			static void Thunk(RE::BSCullingProcess* a_this, RE::NiAVObject* a_object, std::uint32_t a_arg2)
			{
				auto* mergedRoot = g_mergedCell3DAtomic.load(std::memory_order_acquire);
				if (!mergedRoot) [[likely]] {
					if (GateDistance::Contains(a_object)) [[unlikely]] {
						if (Config::g_fast.verboseLog.load(std::memory_order_relaxed)) {
							g_lodShadowSkipHits.fetch_add(1, std::memory_order_relaxed);
						}
						return;
					}
					func(a_this, a_object, a_arg2);
					return;
				}
				if (GateDistance::Contains(a_object)) [[unlikely]] {
					if (Config::g_fast.verboseLog.load(std::memory_order_relaxed)) {
						g_lodShadowSkipHits.fetch_add(1, std::memory_order_relaxed);
					}
					return;
				}
				// M4e: BSParabolicCullingProcess is exclusively used by BSShadowParaboloidLight (point-light
				// shadowmaps). Never queue merged exterior LandLOD / DistantRefLOD into paraboloid shadow passes.
				if (a_object) {
					const auto* landLod = g_mergedLandLODAtomic.load(std::memory_order_acquire);
					const auto* refLod = g_mergedDistantRefLODAtomic.load(std::memory_order_acquire);
					if ((landLod && a_object == landLod) || (refLod && a_object == refLod)) {
						if (Config::g_fast.verboseLog.load(std::memory_order_relaxed)) {
							g_lodShadowSkipHits.fetch_add(1, std::memory_order_relaxed);
						}
						return;
					}
					if (a_object == mergedRoot || IsDescendantOf(a_object, mergedRoot)) {
						const bool verbose = Config::g_fast.verboseLog.load(std::memory_order_relaxed);
						if (verbose) {
							g_parabolicMergedHits.fetch_add(1, std::memory_order_relaxed);
						}
						const auto& last = Process1Hook<0>::CachedLastMainCull(mergedRoot);
						if (last.active && !last.doorVisible) {
							if (verbose) {
								g_shadowDoorCullHits.fetch_add(1, std::memory_order_relaxed);
							}
							return;
						}
					}
				}
				func(a_this, a_object, a_arg2);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		// Verified by disassembling ActorCull (SE 39262, RVA 0x695D50): sets bit 20 (0x100000)
		// on NiAVObject::flags (+0xF4 SE / +0x10C AE), mislabeled kNoDismember in upstream headers.
		constexpr auto kActorNotVisibleFlag = RE::NiAVObject::Flag::kNoDismember;

		std::vector<RE::NiPointer<RE::NiAVObject>> ShowMergedActorsForCull()
		{
			std::vector<RE::NiPointer<RE::NiAVObject>> shown;
			if (!g_merged || !g_heldCell || !Config::Get().showMergedActors) {
				return shown;
			}
			std::unordered_set<const RE::NiAVObject*> seen;
			auto revealActor = [&](RE::Actor* a_actor) {
				auto* obj = a_actor ? a_actor->Get3D(false) : nullptr;
				if (obj && !obj->GetAppCulled() && obj->GetFlags().any(kActorNotVisibleFlag) && seen.insert(obj).second) {
					obj->GetFlags().reset(kActorNotVisibleFlag);
					if (!g_heldIsExterior && GatePreview::trace.Active())
						GatePreview::trace.Mark(GatePreview::trace.Find(reinterpret_cast<std::uintptr_t>(obj)), InteriorActors::shownForView);
					shown.emplace_back(obj);
				}
			};
			for (auto* cell : g_heldCells) {
				if (!cell) {
					continue;
				}
				cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
					if (auto* actor = a_ref ? a_ref->As<RE::Actor>() : nullptr) {
						revealActor(actor);
					}
					return RE::BSContainer::ForEachResult::kContinue;
				});
			}
			if (g_heldIsExterior) {
				for (const RE::FormID id : g_exteriorPersistentActors) {
					if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(id)) {
						revealActor(actor);
					}
				}
			}
			return shown;
		}

		void HideActorsAgain(const std::vector<RE::NiPointer<RE::NiAVObject>>& a_shown)
		{
			for (const auto& obj : a_shown) {
				if (obj) {
					obj->GetFlags().set(kActorNotVisibleFlag);
				}
			}
		}

		// M4d: Interior cells set fogClip (e.g. Dragonsreach XCLL fogClip = 7000 -> [SE 527669] = 49,000,000),
		// causing SE 101291 (0x14131C560..0x14131C6A2) to distance-cull every distant LOD chunk before render-pass
		// creation. Setting [SE 527669] = 0.0f takes the engine's exact short-circuit bypass (0x14131C66D: ucomiss 0;
		// je fade=1.0) without risking division by zero, and restores the exact original value on scope exit.
		struct ScopedExteriorFogClipBypass
		{
			float* ptr = nullptr;
			float  saved = 0.0f;

			explicit ScopedExteriorFogClipBypass(bool a_enable) noexcept
			{
				if (!a_enable || REL::Module::IsVR()) {
					return;
				}
				static REL::Relocation<float*> s_fogClipSq{ REL::RelocationID(527669, 414583) };
				if (float* p = s_fogClipSq.get(); p && *p > 0.0f) {
					ptr = p;
					saved = *p;
					*p = 0.0f;
				}
			}

			~ScopedExteriorFogClipBypass() noexcept
			{
				if (ptr) {
					*ptr = saved;
				}
			}
		};

		[[nodiscard]] RE::TESWorldSpace* TesWorldSpace(const RE::TES* a_tes) noexcept;

		void AppendUniqueMotionRoot(std::vector<RE::NiAVObject*>& a_roots, RE::NiAVObject* a_candidate)
		{
			if (!a_candidate) {
				return;
			}
			for (auto* existing : a_roots) {
				if (existing == a_candidate || IsDescendantOf(a_candidate, existing)) {
					return;
				}
			}
			// Remove any earlier root that is a descendant of a_candidate so we never walk a subtree twice.
			std::erase_if(a_roots, [&](RE::NiAVObject* a_existing) {
				return a_existing && a_existing != a_candidate && IsDescendantOf(a_existing, a_candidate);
			});
			a_roots.push_back(a_candidate);
		}

		void CollectActiveWorldMotionRoots(
			bool                          a_includeObjRoot,
			bool                          a_includeLOD,
			bool                          a_includePlayerAndSky,
			std::vector<RE::NiAVObject*>& a_outRoots)
		{
			a_outRoots.clear();
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* tes = RE::TES::GetSingleton();
			if (a_includePlayerAndSky && player) {
				AppendUniqueMotionRoot(a_outRoots, player->Get3D(false));
				AppendUniqueMotionRoot(a_outRoots, player->Get3D(true));
			}
			if (a_includeObjRoot && tes && tes->objRoot) {
				AppendUniqueMotionRoot(a_outRoots, tes->objRoot);
			}
			if (player) {
				if (auto* parentCell = player->GetParentCell()) {
					AppendUniqueMotionRoot(a_outRoots, Cell3D(parentCell));
				}
			}
			if (tes && tes->gridCells && tes->gridCells->cells &&
			    tes->gridCells->length > 0 && tes->gridCells->length <= 64) {
				const std::uint32_t total = tes->gridCells->length * tes->gridCells->length;
				for (std::uint32_t i = 0; i < total; ++i) {
					if (auto* gc = tes->gridCells->cells[i];
					    gc && gc->cellState.get() == RE::TESObjectCELL::CellState::kAttached) {
						AppendUniqueMotionRoot(a_outRoots, Cell3D(gc));
					}
				}
			}
			RE::TESWorldSpace* ws = (player && player->GetWorldspace()) ? player->GetWorldspace() : TesWorldSpace(tes);
			if (ws && ws->persistentCell &&
			    ws->persistentCell->cellState.get() == RE::TESObjectCELL::CellState::kAttached) {
				AppendUniqueMotionRoot(a_outRoots, Cell3D(ws->persistentCell));
			}
			if (a_includeLOD) {
				auto*           worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
				RE::NiNode*     lodRoot = nullptr;
				RE::NiAVObject* landLOD = nullptr;
				RE::NiAVObject* refLOD = nullptr;
				RE::NiAVObject* treeLOD = nullptr;
				ResolveLODNodes(worldScene, lodRoot, landLOD, refLOD, treeLOD);
				if (lodRoot) {
					AppendUniqueMotionRoot(a_outRoots, lodRoot);
				} else {
					AppendUniqueMotionRoot(a_outRoots, landLOD);
					AppendUniqueMotionRoot(a_outRoots, refLOD);
					AppendUniqueMotionRoot(a_outRoots, treeLOD);
				}
			}
			if (a_includePlayerAndSky) {
				if (auto* sky = RE::Sky::GetSingleton(); sky && sky->root) {
					AppendUniqueMotionRoot(a_outRoots, sky->root.get());
				}
			}
		}

		unsigned g_previewMotionPasses{};
		std::uint64_t g_previewMotionFixed{};

		MotionProbe::Frame PreparePostCutMotion()
		{
			if (SeamlessTravel::ConsumeArrivalFrame()) {
				NativeRenderLite::SnapShadowStateMotionVectors();
				ArmPostCutMotionSettle(true);
			}

			MotionProbe::Frame motion{};
			motion.cut = g_motionCutID.load(std::memory_order_acquire);
			int fullFlattenSlot = g_postCutFullFlattenFrames.load(std::memory_order_acquire);
			while (fullFlattenSlot > 0 &&
			       !g_postCutFullFlattenFrames.compare_exchange_weak(
					   fullFlattenSlot, fullFlattenSlot - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
			}
			if (fullFlattenSlot > 0) {
				motion.settleFrame = g_postCutSettleRenderFrames.fetch_add(1, std::memory_order_relaxed) + 1;
				std::scoped_lock             lock(PortalGraphSyncMutex());
				std::vector<RE::NiAVObject*> roots;
				roots.reserve(32);
				if (fullFlattenSlot >= 2) {
					// Frame 1 after HOT CUT: unconditionally flatten player (1P/3P), all attached gridCells,
					// persistentCell, objRoot, LODRoot, and sky so zero teleport velocity enters kMOTION_VECTOR.
					CollectActiveWorldMotionRoots(true, true, true, roots);
					g_postCutFlattenFrames.fetch_add(1, std::memory_order_relaxed);
					g_postCutFlattenedRoots.fetch_add(roots.size(), std::memory_order_relaxed);
					for (auto* r : roots) {
						FlattenSubtreeMotion(r);
					}
				} else {
					// Frame 2 (TRP Loading Menu closed reset=true wakeup baseline): sanitize all active cells + LOD
					// without zeroing genuine 1-frame player/actor walk motion.
					CollectActiveWorldMotionRoots(false, true, false, roots);
					motion.cpuFix = SanitizePostCutRoots(roots);
				}
			} else if (g_postCutSettleActive.load(std::memory_order_acquire)) {
				motion.settleFrame = g_postCutSettleRenderFrames.fetch_add(1, std::memory_order_relaxed) + 1;
				std::scoped_lock             lock(PortalGraphSyncMutex());
				std::vector<RE::NiAVObject*> roots;
				roots.reserve(32);
				CollectActiveWorldMotionRoots(false, false, false, roots);
				motion.cpuFix = SanitizePostCutRoots(roots);
				auto* ui = RE::UI::GetSingleton();
				if (!ui || !ui->GameIsPaused()) {
					int minRem = g_postCutSettleMinFrames.load(std::memory_order_relaxed);
					if (minRem > 0) {
						g_postCutSettleMinFrames.store(minRem - 1, std::memory_order_relaxed);
					}
				}
			}
			motion.slot = fullFlattenSlot > 0 ? static_cast<std::uint32_t>(fullFlattenSlot) : 0;
			return motion;
		}

		void SanitizeMergedMotion(MotionProbe::Frame& motion)
		{
			// M4j: Catch SkyrimPrecombines 500 ms chunk dissolves ('originals restored'), late-streamed
			// persistent refs, and newly un-culled branches inside merged doorway cells before culling/draw.
			std::scoped_lock lock(PortalGraphSyncMutex());
			for (auto* c : g_heldCells) {
				if (auto* c3d = Cell3D(c)) {
					motion.mergedFix += SanitizeSubtreeStaticMotion(c3d);
				}
			}
			if (g_alwaysRenderHolder) {
				motion.mergedFix += SanitizeSubtreeStaticMotion(g_alwaysRenderHolder.get());
			}
		}

		struct RenderPlayerViewHook
		{
			static void Thunk(void* a_main, bool a_arg2, bool a_arg3)
			{
				MotionProbe::SetWorldMotionDue(false);
				auto motion = PreparePostCutMotion();
				const bool bypassExtFogClip = g_merged && g_heldIsExterior && !HoldingCityGate() && Config::Get().showExteriorLOD;
				if (g_merged) {
					if (g_heldIsExterior) {
						// BGSTerrainManager::Update re-culls LandLOD/DistantRefLOD every frame indoors; keep them
						// visible while merged and keep LOD Trees strictly culled indoors (prevents circular-pass hang).
						if (g_mergedLODActive && g_mergeGroupRoot) {
							if (g_mergedLandLOD && g_mergedLandLOD->parent == g_mergeGroupRoot.get()) {
								g_mergedLandLOD->SetAppCulled(false);
							}
							if (g_mergedDistantRefLOD && g_mergedDistantRefLOD->parent == g_mergeGroupRoot.get()) {
								g_mergedDistantRefLOD->SetAppCulled(false);
							}
							for (const auto& saved : g_unCulledLODNodes) {
								if (saved.node) {
									saved.node->SetAppCulled(false);
								}
							}
							if (g_mergedTreeLOD) {
								g_mergedTreeLOD->SetAppCulled(true);
							}
						}
						if (g_skyRootOverridden) {
							if (auto* sky = RE::Sky::GetSingleton()) {
								if (g_skyAtmoCulledOverridden && sky->atmosphere && sky->atmosphere->root) {
									sky->atmosphere->root->SetAppCulled(false);
								}
								if (g_skyCloudsCulledOverridden && sky->clouds && sky->clouds->root) {
									sky->clouds->root->SetAppCulled(false);
								}
								if (sky->root) {
									sky->root->SetAppCulled(false);
									if (!MatrixNearEqual(sky->root->local.rotate, g_mergedSkyRootRotate)) {
										sky->root->local.rotate = g_mergedSkyRootRotate;
										RE::NiUpdateData upd{ CurrentEngineAnimTime(), RE::NiUpdateData::Flag::kNone };
										sky->root->Update(upd);
										FlattenSubtreeMotion(sky->root.get());
									}
								}
							}
						}
					}

					SanitizeMergedMotion(motion);
				}
				const MotionProbe::PlayerScope observe(motion);
				const ScopedExteriorFogClipBypass fogClipGuard(bypassExtFogClip);
				const auto shown = ShowMergedActorsForCull();
				// Optional correlation only. Other render paths can skip this call site.
				const auto actorView = InteriorActors::frames.BeginView();
				func(a_main, a_arg2, a_arg3);
				InteriorActors::frames.EndView(actorView);
				HideActorsAgain(shown);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct ActorCullHook
		{
			static void Thunk(void* a_culler, RE::Actor* a_actor)
			{
				// Bind the batch before the call, then sample the unmodified result.
				const auto watch = a_actor && InteriorActors::frames.Active() ?
					InteriorActors::frames.Find(a_actor->GetFormID()) : InteriorActors::Watch{};
				const auto tick = InteriorActors::previewCull.Current();
				original(a_culler, a_actor);
				const bool candidate = tick && a_actor && g_heldCell && a_actor->GetParentCell() == g_heldCell;
				InteriorActors::Raw sample;
				RE::NiAVObject* checked = nullptr;
				if (watch || candidate) {
					sample.code = a_actor->GetActorRuntimeData().unk274 & 7u;
					auto* model = checked = a_actor->Get3D(false);
					if (model) {
						sample.flag = model->GetFlags().any(kActorNotVisibleFlag);
						if (auto* node = model->AsFadeNode()) sample.fade = node->GetRuntimeData().currentFade;
						const auto& sphere = model->worldBound;
						sample.x = sphere.center.x;
						sample.y = sphere.center.y;
						sample.z = sphere.center.z;
						sample.radius = sphere.radius;
					}
					if (watch) {
						const auto ticket = GatePreview::trace.Find(PreviewKey(model));
						if (InteriorActors::frames.Record(watch, ticket, sample))
							GatePreview::trace.Mark(ticket, InteriorActors::actorCullCalled);
					}
				}
				if (!g_merged || !Config::Get().showMergedActors || !a_actor || !g_heldCell) {
					return;
				}
				const bool inMerged = IsHeldCell(a_actor->GetParentCell()) ||
				                      (g_heldIsExterior && g_heldWorldSpace && a_actor->GetWorldspace() == g_heldWorldSpace);
				if (!inMerged) {
					return;
				}
				if (auto* obj = a_actor->Get3D(false)) {
					obj->GetFlags().reset(kActorNotVisibleFlag);
				}
				a_actor->GetActorRuntimeData().unk274 |= 0x0Fu;
				auto& run = InteriorActors::previewCull;
				if (candidate && checked && tick == run.Current() && PreviewKey(checked->parent) == run.Actors()) {
					const bool allowed = !g_heldIsExterior && a_actor != RE::PlayerCharacter::GetSingleton() &&
						!a_actor->IsDisabled() && !a_actor->IsDead() && !checked->GetAppCulled() &&
						std::isfinite(sample.fade) && std::isfinite(sample.radius) && sample.radius > 0 &&
						std::isfinite(sample.x) && std::isfinite(sample.y) && std::isfinite(sample.z);
					run.Check(tick, PreviewKey(checked), a_actor->GetFormID(), sample, allowed, Config::Get().interiorActorAperture);
				}
			}
			static inline void (*original)(void*, RE::Actor*) = nullptr;
		};

		// M4f: TESObjectCELL::AddObjectToPortalGraph (SE 18683, 0x14026F100) mutates shared cell NiNode
		// child arrays (staticNode slot 3, actorNode, BSMultiBoundRoom, oldParent) directly without locking
		// when 0x14063F810 returns 0 — which is ALWAYS 0 during TES::Update's parallel BSJobs::JobThread
		// animated-ref dispatch (0x140152DFD -> 18444 -> 18463 -> 18952 -> 18683). After UnmergeFromWorld
		// resets world-space particle systems (e.g. Dragonsreach's 28 Embers XD fires), multiple JobThreads
		// concurrently hit NiNode::AttachChild -> NiTObjectArray::SetSize/SetAt on cell3D->children[3],
		// crashing at SkyrimSE.exe+0C59649 (lock xadd [rcx+8], eax). Serialize 18683 across threads.
		struct PortalGraphSyncHook
		{
			static void Thunk(RE::TESObjectCELL* a_cell, RE::TESObjectREFR* a_ref, bool a_arg3, bool a_arg4)
			{
				std::scoped_lock lock(PortalGraphSyncMutex());
				original(a_cell, a_ref, a_arg3, a_arg4);
			}
			static inline void (*original)(RE::TESObjectCELL*, RE::TESObjectREFR*, bool, bool) = nullptr;
		};

		struct PortalGraphJobCallHook
		{
			static void Thunk(RE::TESObjectCELL* a_cell, RE::TESObjectREFR* a_ref, bool a_arg3, bool a_arg4)
			{
				std::scoped_lock lock(PortalGraphSyncMutex());
				func(a_cell, a_ref, a_arg3, a_arg4);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		void InstallM2RenderAndCullHooks()
		{
			// 1. BSMultiBoundRoom & BSPortalSharedNode OnVisible vfunc 0x34 + Process1 vfunc 0x16
			{
				REL::Relocation<std::uintptr_t> vt{ RE::VTABLE_BSMultiBoundRoom[0] };
				RoomCullHook::func = vt.write_vfunc(0x34, RoomCullHook::Thunk);
				g_roomCullHooked = true;
			}
			{
				REL::Relocation<std::uintptr_t> vt{ RE::VTABLE_BSPortalSharedNode[0] };
				PortalSharedCullHook::func = vt.write_vfunc(0x34, PortalSharedCullHook::Thunk);
				g_portalSharedHooked = true;
			}
			{
				REL::Relocation<std::uintptr_t> vt{ RE::VTABLE_BSGeometryListCullingProcess[0] };
				Process1Hook<0>::func = vt.write_vfunc(0x16, Process1Hook<0>::Thunk);
				g_geoListCullHooked = true;
			}
			{
				REL::Relocation<std::uintptr_t> vt{ RE::VTABLE_BSCullingProcess[0] };
				Process1Hook<1>::func = vt.write_vfunc(0x16, Process1Hook<1>::Thunk);
				g_bscCullHooked = true;
			}
			{
				REL::Relocation<std::uintptr_t> vt{ RE::VTABLE_BSParabolicCullingProcess[0] };
				ParabolicProcess1Hook::func = vt.write_vfunc(0x16, ParabolicProcess1Hook::Thunk);
				g_parabolicCullHooked = true;
			}
			// 2. Main::RenderPlayerView call site (SE 35558+0x78 / AE 36558+0x11D)
			{
				REL::Relocation<std::uintptr_t> site{ REL::RelocationID(35558, 36558), REL::Relocate(0x78, 0x11D) };
				if (Hooks::VerifyCall(site.address(), REL::RelocationID(35559, 36559), "remote: RenderPlayerView")) {
					RenderPlayerViewHook::func = SKSE::GetTrampoline().write_call<5>(site.address(), RenderPlayerViewHook::Thunk);
					g_renderViewHooked = true;
				} else if (Config::Get().gpuMotionProbe) {
					logger::warn("[GPU-MV] PlayerView unavailable: no CPU metadata or late capture, RenderWorld remains independent");
				}
			}
			// 3. ActorCullHook (SE 39262 / AE 40335) with exact 19-byte prologue verification
			{
				auto* player = RE::PlayerCharacter::GetSingleton();
				const auto unkOff = player
				                        ? (reinterpret_cast<std::uintptr_t>(&player->GetActorRuntimeData().unk274) - reinterpret_cast<std::uintptr_t>(player))
				                        : 0u;
				const auto expectedOff = Hooks::Offset<std::uintptr_t>(0x274, 0x274, 0x27C, 0x27C);
				REL::Relocation<std::uintptr_t> target{ REL::RelocationID(39262, 40335) };
				static constexpr std::uint8_t   kPrologue[19] = {
                    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18,
                    0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30
                };
				if ((!player || unkOff == expectedOff) &&
				    std::memcmp(reinterpret_cast<const void*>(target.address()), kPrologue, sizeof(kPrologue)) == 0) {
					auto& trampoline = SKSE::GetTrampoline();
					if (auto* stub = static_cast<std::uint8_t*>(trampoline.allocate(sizeof(kPrologue) + 14))) {
						std::memcpy(stub, kPrologue, sizeof(kPrologue));
						const std::uint8_t jmp[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
						std::memcpy(stub + sizeof(kPrologue), jmp, sizeof(jmp));
						const std::uintptr_t resume = target.address() + sizeof(kPrologue);
						std::memcpy(stub + sizeof(kPrologue) + sizeof(jmp), &resume, sizeof(resume));
						ActorCullHook::original = reinterpret_cast<decltype(ActorCullHook::original)>(stub);
						trampoline.write_branch<5>(target.address(), ActorCullHook::Thunk);
						g_actorCullHooked = true;
					}
				} else {
					logger::warn("[RemoteCell] ActorCull prologue/offset mismatch; merged actors may rely on RenderPlayerViewHook alone");
				}
			}
			// 4. M4f: PortalGraphSyncHook (SE 18683 / AE 19165 prologue, fallback SE 18952+0x18E / AE 19366+0x1BA)
			if (!REL::Module::IsVR()) {
				REL::Relocation<std::uintptr_t> target{ REL::RelocationID(18683, 19165) };
				static constexpr std::uint8_t   kAddObjPrologue[20] = {
                    0x44, 0x88, 0x4C, 0x24, 0x20,  // mov [rsp+20h], r9b
                    0x44, 0x88, 0x44, 0x24, 0x18,  // mov [rsp+18h], r8b
                    0x48, 0x89, 0x54, 0x24, 0x10,  // mov [rsp+10h], rdx
                    0x48, 0x89, 0x4C, 0x24, 0x08   // mov [rsp+8], rcx
                };
				bool installed = false;
				if (std::memcmp(reinterpret_cast<const void*>(target.address()), kAddObjPrologue, sizeof(kAddObjPrologue)) == 0) {
					auto& trampoline = SKSE::GetTrampoline();
					if (auto* stub = static_cast<std::uint8_t*>(trampoline.allocate(sizeof(kAddObjPrologue) + 14))) {
						std::memcpy(stub, kAddObjPrologue, sizeof(kAddObjPrologue));
						const std::uint8_t jmp[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
						std::memcpy(stub + sizeof(kAddObjPrologue), jmp, sizeof(jmp));
						const std::uintptr_t resume = target.address() + sizeof(kAddObjPrologue);
						std::memcpy(stub + sizeof(kAddObjPrologue) + sizeof(jmp), &resume, sizeof(resume));
						PortalGraphSyncHook::original = reinterpret_cast<decltype(PortalGraphSyncHook::original)>(stub);
						trampoline.write_branch<5>(target.address(), PortalGraphSyncHook::Thunk);
						g_portalGraphSyncMode = "prologue";
						installed = true;
					}
				}
				if (!installed) {
					REL::Relocation<std::uintptr_t> site{ REL::RelocationID(18952, 19366), REL::Relocate(0x18E, 0x1BA) };
					if (Hooks::VerifyCall(site.address(), REL::RelocationID(18683, 19165), "remote: portal graph job sync")) {
						PortalGraphJobCallHook::func = SKSE::GetTrampoline().write_call<5>(site.address(), PortalGraphJobCallHook::Thunk);
						g_portalGraphSyncMode = "callsite";
						installed = true;
					} else {
						logger::warn("[RemoteCell] PortalGraphSync hook mismatch on both prologue and fallback call site");
					}
				}
			}
			logger::info("[RemoteCell] M2 hooks ready (roomCull={} portalShared={} geoListCull={} bscCull={} parabolicCull={} renderView={} actorCull={} portalGraphSync={})",
				g_roomCullHooked, g_portalSharedHooked, g_geoListCullHooked, g_bscCullHooked, g_parabolicCullHooked, g_renderViewHooked, g_actorCullHooked, g_portalGraphSyncMode);
		}

		[[nodiscard]] RE::NiAVObject* Cell3D(RE::TESObjectCELL* a_cell)
		{
			auto* loaded = a_cell ? a_cell->GetRuntimeData().loadedData : nullptr;
			return loaded ? loaded->cell3D.get() : nullptr;
		}

		[[nodiscard]] RE::NiNode* KeptRoot()
		{
			if (!g_keptRoot) {
				g_keptRoot.reset(RE::NiNode::Create(0));
				g_keptRoot->name = "LFPortalKeptRoot";
			}
			return g_keptRoot.get();
		}

		[[nodiscard]] RE::NiNode* PendingDetachRoot()
		{
			if (!g_pendingDetachRoot) {
				g_pendingDetachRoot.reset(RE::NiNode::Create(0));
				g_pendingDetachRoot->name = "LFPortalPendingDetachRoot";
			}
			return g_pendingDetachRoot.get();
		}

		[[nodiscard]] bool IsPendingDetach(const RE::TESObjectCELL* a_cell) noexcept
		{
			if (!a_cell) {
				return false;
			}
			for (const auto& entry : g_pendingDetaches) {
				if (entry.cell == a_cell) {
					return true;
				}
			}
			return false;
		}

		[[nodiscard]] std::string DescribeParentChain(const RE::NiAVObject* a_node)
		{
			std::string out;
			const auto* cur = a_node;
			for (int depth = 0; cur && depth < 16; ++depth) {
				if (depth > 0) {
					out += " -> ";
				}
				const char* nm = cur->name.c_str();
				out += (nm && *nm) ? nm : "<unnamed>";
				cur = cur->parent;
			}
			return out.empty() ? "<null>" : out;
		}

		[[nodiscard]] std::string DescribeCellSlots(const RE::NiNode* a_root)
		{
			if (!a_root) {
				return "[]";
			}
			std::string out = "[";
			const auto& ch = a_root->GetChildren();
			bool        first = true;
			using idx_t = decltype(ch.size());
			for (idx_t i = 0; i < ch.size(); ++i) {
				if (!ch[i]) {
					continue;
				}
				if (!first) {
					out += ",";
				}
				first = false;
				const char* nm = ch[i]->name.c_str();
				const auto* childNode = ch[i]->AsNode();
				const auto  cnt = childNode ? static_cast<std::uint32_t>(childNode->GetChildren().size()) : 0u;
				out += std::format("{}:{}({})", static_cast<std::uint32_t>(i), (nm && *nm) ? nm : "?", cnt);
			}
			out += "]";
			return out;
		}

		void DetachCell(RE::TESObjectCELL* a_cell, bool a_arg)
		{
			if (!a_cell) {
				return;
			}
			using func_t = void (*)(RE::TESObjectCELL*, bool);
			static REL::Relocation<func_t> detach{ REL::RelocationID(18655, 19130) };
			g_detachingRemote = true;
			detach(a_cell, a_arg);
			g_detachingRemote = false;
		}

		[[nodiscard]] std::string DescribeCell(const RE::TESObjectCELL* a_cell)
		{
			if (!a_cell) {
				return "<null>";
			}
			const char* edid = a_cell->GetFormEditorID();
			return std::format("0x{:08X} ({})", a_cell->GetFormID(), (edid && *edid) ? edid : "unnamed");
		}

		// Main-thread snapshots only. Never retain a cell or 3D pointer across an attach/detach.
		Clock::time_point g_arrivalCheck{};
		RE::FormID g_arrivalCell{};

		// An exterior preview can change its source door without rebuilding the grid.
		// Keep the crossing copy independent of a subsequent background preview.
		SceneryTrace::Selection g_previewScenery;
		SceneryTrace::Selection g_bridgeWatch;
		Clock::time_point g_bridgeCheck{}, g_bridgeExpiry{};

		GateVisibility::Key DistanceKey()
		{
			if (!HoldingCityGate() || !g_heldColdExterior || !g_heldCell || g_heldDoor != g_cityGate.sourceDoor ||
			    g_heldLinkedDoorID != g_cityGate.linkedDoor || g_heldGridX != g_cityGate.x || g_heldGridY != g_cityGate.y)
				return {};
			return { g_cityGate, g_previewScenery.serial, g_heldCell->GetFormID(), g_heldColdDirX, g_heldColdDirY };
		}

		// Capture equality tokens while the cells still have their native coordinates.
		// At close, walk the current scene again. Never dereference a saved address.
		struct PreviewSample
		{
			GatePreview::Ticket shape{}, branch{};
			RE::FormID cell{};
			RE::FormID ref{}, base{};
			float refZ{}, rawZ{}, mergedZ{}, closingZ{};
			bool threshold{};
			RE::NiPoint3 expected{};
			float radius{}, forward{}, side{};
			bool land{}, merged{}, closing{}, hidden{}, hiddenEnd{};
			float error{ -1 }, errorEnd{ -1 }, fade{ -1 }, fadeEnd{ -1 };
			std::array<char, 72> name{};
		};

		struct PreviewCatalogue
		{
			std::array<PreviewSample, 1536> samples{};
			std::array<std::uint16_t, 4096> index{};
			std::uint32_t count{}, overflow{}, batch{}, door{}, cell{};
			bool later{};
		};
		PreviewCatalogue g_previewTrace;

		// R25. The render callbacks only mark numeric tickets. A fresh catalogue
		// after one second picks up models attached after the door first opened.
		struct ActorObservation
		{
			InteriorActors::Link link{};
			InteriorActors::Link window{};
			std::array<InteriorActors::Window, InteriorActors::maxRows> rows{};
			GatePreview::Ticket root{}, slot0{}, slot3{};
			unsigned count{}, controls{};
			bool post{};
			bool open{}, late{};
			Clock::time_point next{};
		} g_actorPreview;
		InteriorActors::Link g_actorArrival;
		Clock::time_point g_actorAfter{};
		std::uint32_t g_actorSerial{};

		void StopActorWindow(const char* stage) noexcept
		{
			auto& obs = g_actorPreview;
			if (!obs.open) return;
			auto& trace = GatePreview::trace;
			trace.Stop();
			const auto report = InteriorActors::frames.Stop();
			obs.open = false;
			obs.post = false;
			logger::info("[ActorFrame] window batch={} stage={} cell={:08X} views={} controls={} staticViews={}",
				obs.window.batch, stage, obs.window.cell, report.views, obs.controls, report.staticViews);
			if (!report.views)
				logger::warn("[ActorFrame] unavailable batch={} stage={} reason=noCompletePlayerView", obs.window.batch, stage);
			InteriorActors::Controls controls;
			for (unsigned i = 0; i < obs.controls; ++i) controls.Add(obs.rows[obs.count + i], trace);
			auto camera = [&](GatePreview::Ticket t) { return t ? int(!!(trace.Read(t) & GatePreview::Camera)) : -1; };
			logger::info("[ActorWindow] controls batch={} stage={} total={} camera={} main={} drawn={} cameraDrawn={} "
				"overflow={} example={:08X} slot={} cellCamera={} slot0Camera={} slot3Camera={}",
				obs.window.batch, stage, obs.controls, controls.camera, controls.main, controls.drawn, controls.cameraDrawn,
				controls.overflow, controls.ref, controls.slot, camera(obs.root), camera(obs.slot0), camera(obs.slot3));
			for (unsigned i = 0; i < obs.count; ++i) {
				const auto& row = obs.rows[i];
				const auto root = trace.Read(row.root);
				const auto stats = row.Read(trace);
				logger::info("[ActorPreview] render batch={} stage={} ref={:08X} rootCamera={} actorCull={} reveal={} "
					"sampled={} overflow={} camera={} setup={} main={} rejected={} clipped={} issued={}",
					obs.window.batch, stage, row.id, !!(root & GatePreview::Camera), !!(root & InteriorActors::actorCullCalled),
					!!(root & InteriorActors::shownForView), row.used, row.missed, stats.camera,
					stats.setup, stats.main, stats.rejected, stats.clipped, stats.issued);
				logger::info("[ActorDispatch] parts batch={} stage={} ref={:08X} via7={} via2={} faceKnown={} "
					"faces={} faceCamera={} faceDraw={} skins={} skinCamera={} skinDraw={}",
					obs.window.batch, stage, row.id, !!(root & InteriorActors::submittedPass),
					!!(root & InteriorActors::submittedZero), row.faceKnown, stats.faces, stats.faceCamera,
					stats.faceDraw, stats.skins, stats.skinCamera, stats.skinDraw);
				logger::info("[ActorAperture] batch={} stage={} ref={:08X} via5={} outside5={} worlds={} controlWorlds={} drawWorlds={}",
					obs.window.batch, stage, row.id, !!(root & InteriorActors::submittedPortal),
					!!(root & InteriorActors::outsidePortal), report.worlds, report.controlWorlds, report.drawWorlds[i]);
				const auto& win = report.windows[i];
				const auto& eg = win.example;
				logger::info("[ActorWindow] raw batch={} stage={} ref={:08X} slot={} tracked={} matched={} mask={:02X} "
					"other={} otherMask={:02X} flag20={} n0={} n2={} n5={} n6={} n7={} code={} raw20={} rawFade={:.9g} "
					"sphere=({:.1f},{:.1f},{:.1f},{:.1f})",
					obs.window.batch, stage, row.id, row.slot, !!row.root, win.matched, win.mask, win.other, win.otherMask,
					win.flag20, win.codes[0], win.codes[2], win.codes[5], win.codes[6], win.codes[7],
					eg.code, eg.flag, eg.fade, eg.x, eg.y, eg.z, eg.radius);
				if (!report.views) continue;
				const auto& scores = report.scores[i];
				const auto& ex = scores.example;
				const auto& raw = ex.raw;
				logger::info("[ActorFrame] sample batch={} stage={} ref={:08X} slot={} checks={} rawMask={:02X} replaced={} "
					"paired={} paired7={} camera7={} main7={} issued7={} view={} code={} raw20={} rawFade={:.9g} "
					"sphere=({:.1f},{:.1f},{:.1f},{:.1f}) same={} hits={:04X} static={:08X} staticSlot={} staticHits={:04X}",
					obs.window.batch, stage, row.id, row.slot, scores.checks, scores.rawMask, scores.replaced,
					scores.paired, scores.paired7, scores.camera7, scores.main7, scores.issued7,
					ex.view, raw.code, raw.flag, raw.fade, raw.x, raw.y, raw.z, raw.radius,
					raw.same, ex.hits, ex.control, ex.controlSlot, ex.controlHits);
			}
		}

		int ActorCellSlot(RE::NiAVObject* obj, RE::NiAVObject* root) noexcept
		{
			auto* node = root ? root->AsNode() : nullptr;
			if (!node || !obj) return -1;
			for (unsigned i = 0; obj && obj->parent != root && i < 128; ++i) obj = obj->parent;
			if (!obj || obj->parent != root) return -1;
			const auto& slots = node->GetChildren();
			for (decltype(slots.size()) i = 0; i < slots.size(); ++i)
				if (slots[i].get() == obj) return static_cast<int>(i);
			return -1;
		}

		void ReadActors(InteriorActors::Link key, RE::TESObjectCELL* cell, const char* stage, bool track = false, bool post = false) noexcept
		{
			if (!key.batch || !cell || cell->GetFormID() != key.cell || !cell->IsInteriorCell()) return;
			auto& trace = GatePreview::trace;
			auto& obs = g_actorPreview;
			if (track && trace.Active()) {
				logger::warn("[ActorPreview] incomplete batch={} stage={} reason=busy", key.batch, stage);
				return;
			}
			try {
				using Ref = RE::NiPointer<RE::TESObjectREFR>;
				std::array<Ref, InteriorActors::maxActors> refs{};
				struct StaticRef { Ref ref; float distance; };
				std::vector<StaticRef> candidates;
				auto* cellRoot = Cell3D(cell);
				unsigned total = 0;
				auto* player = RE::PlayerCharacter::GetSingleton();
				cell->ForEachReference([&](RE::TESObjectREFR* ref) {
					if (ref && ref != player && ref->As<RE::Actor>()) {
						if (total < refs.size()) refs[total].reset(ref);
						++total;
					} else if (track && player && cellRoot && ref && !ref->IsDisabled() && ref->GetBaseObject() &&
						ref->GetBaseObject()->Is(RE::FormType::Static) && ref->Get3D(false)) {
						const auto pos = cellRoot->world * ref->GetPosition();
						const float d = pos.GetSquaredDistance(player->GetPosition());
						if (std::isfinite(d)) candidates.push_back({ Ref(ref), d });
					}
					return RE::BSContainer::ForEachResult::kContinue;
				});
				const unsigned count = std::min(total, InteriorActors::maxActors);
				if (track) {
					trace.Begin();
					obs.count = count;
					obs.controls = 0;
					obs.window = key;
					obs.post = post;
					std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
						return a.distance < b.distance;
					});
				}
				unsigned enabled = 0, withModel = 0, attached = 0;
				std::scoped_lock guard(PortalGraphSyncMutex());
				if (track) {
					obs.root = trace.Track(reinterpret_cast<std::uintptr_t>(cellRoot));
					auto slotTicket = [&](std::uint16_t i) -> GatePreview::Ticket {
						auto* node = cellRoot ? cellRoot->AsNode() : nullptr;
						if (!node || i >= node->GetChildren().size()) return {};
						return trace.Track(reinterpret_cast<std::uintptr_t>(node->GetChildren()[i].get()));
					};
					obs.slot0 = slotTicket(0);
					obs.slot3 = slotTicket(3);
				}
				for (unsigned i = 0; i < count; ++i) {
					auto* actor = refs[i]->As<RE::Actor>();
					auto* model = actor->Get3D(false);
					const auto id = actor->GetFormID();
					auto* base = actor->GetBaseObject();
					auto* owner = actor->GetParentCell();
					const auto* process = actor->GetActorRuntimeData().currentProcess;
					const int level = process ? static_cast<int>(process->processLevel.underlying()) : -1;
					const bool active = !actor->IsDisabled() && !actor->IsDead();
					const bool inside = model && cellRoot && IsDescendantOf(model, cellRoot);
					if (active) {
						++enabled;
						if (model) ++withModel;
						if (inside) ++attached;
					}
					auto& row = obs.rows[i];
					if (track) {
						row = {};
						row.id = id;
						row.slot = ActorCellSlot(model, cellRoot);
						row.root = trace.Track(reinterpret_cast<std::uintptr_t>(model));
					}
					const RE::NiAVObject* face = track && model ? actor->GetFaceNode() : nullptr;
					if (track) row.faceKnown = face && face != model && IsDescendantOf(face, model);
					unsigned hidden = 0, shapes = 0, skins = 0, paths = 0, fadedPaths = 0, skinPaths = 0;
					float fade = -1.0f;
					auto* ancestor = model;
					for (unsigned j = 0; ancestor && j < 128; ++j, ancestor = ancestor->parent) {
						if (ancestor->GetAppCulled()) ++hidden;
						if (auto* f = ancestor->AsFadeNode(); f && fade < 0) fade = f->GetRuntimeData().currentFade;
					}
					WalkAV(model, [&](RE::NiAVObject* item) {
						auto* geo = item->AsGeometry();
						if (!geo) return;
						++shapes;
						if (geo->GetGeometryRuntimeData().skinInstance) ++skins;
						auto* parent = item;
						for (unsigned j = 0; j < 128 && parent && parent != model && !parent->GetAppCulled(); ++j)
							parent = parent->parent;
						if (!hidden && parent == model) {
							++paths;
							if (geo->GetGeometryRuntimeData().skinInstance) ++skinPaths;
							auto* node = item;
							for (unsigned j = 0; node && j < 128; ++j, node = node->parent) {
								if (auto* fadeNode = node->AsFadeNode(); fadeNode && fadeNode->GetRuntimeData().currentFade <= 0.f) {
									++fadedPaths;
									break;
								}
								if (node == cellRoot) break;
							}
						}
						if (track) {
							using Row = InteriorActors::Window;
							const auto part = row.faceKnown && IsDescendantOf(geo, face) ? Row::face :
								(geo->GetGeometryRuntimeData().skinInstance ? Row::skin : Row::other);
							row.Track(trace, PreviewKey(geo), part);
						}
					}, true);
					const auto pos = actor->GetPosition();
					const auto world = model ? model->world.translate : RE::NiPoint3{};
					const auto expected = cellRoot ? cellRoot->world * pos : pos;
					logger::info("[ActorPreview] ref batch={} stage={} ref={:08X} base={:08X} owner={:08X} active={} level={} "
						"model={} parent={} inCell={} app={} hidden={} flag20={} fade={:.2f} shapes={} skins={} paths={} skinPaths={} fadedPaths={} "
						"xyz=({:.0f},{:.0f},{:.0f}) world=({:.0f},{:.0f},{:.0f}) delta={:.1f}",
						key.batch, stage, id, base ? base->GetFormID() : 0u, owner ? owner->GetFormID() : 0u, active, level,
						model != nullptr, model && model->parent, inside, model && model->GetAppCulled(), hidden,
						model && model->GetFlags().any(kActorNotVisibleFlag), fade, shapes, skins, paths, skinPaths, fadedPaths,
						pos.x, pos.y, pos.z, world.x, world.y, world.z, model ? std::sqrt(world.GetSquaredDistance(expected)) : -1.f);
				}
				if (track) {
					for (const auto& c : candidates) {
						if (obs.controls == InteriorActors::maxControls) break;
						auto* model = c.ref->Get3D(false);
						const auto slot = ActorCellSlot(model, cellRoot);
						if (slot < 0 || !model || model->GetAppCulled()) continue;
						auto& row = obs.rows[count + obs.controls];
						row = {};
						row.id = c.ref->GetFormID();
						row.slot = slot;
						row.root = trace.Track(reinterpret_cast<std::uintptr_t>(model));
						WalkAV(model, [&](RE::NiAVObject* item) {
							if (row.used < 12 && item->AsGeometry() && !item->GetAppCulled())
								row.Track(trace, reinterpret_cast<std::uintptr_t>(item));
						}, true);
						if (row.used) ++obs.controls;
					}
					InteriorActors::frames.Start(trace.Generation(), obs.rows.data(), count, obs.controls, post);
					obs.open = true;
					trace.Publish();
				}
				logger::info("[ActorPreview] summary batch={} stage={} door={:08X} cell={:08X} total={} sampled={} "
					"active={} models={} attached={} overflow={}", key.batch, stage, key.door, key.cell,
					total, count, enabled, withModel, attached, total - count);
			} catch (...) {
				if (track) {
					trace.Stop();
					InteriorActors::frames.Stop();
					obs.post = false;
					obs.open = false;
				}
				logger::warn("[ActorPreview] incomplete batch={} stage={}", key.batch, stage);
			}
		}

		void RecordInteriorQueue(const char* stage)
		{
			if (!g_heldCell || g_heldIsExterior) return;
			const auto cfg = Config::Get();
			if (!cfg.verboseLog) return;
			auto* data = g_heldCell->GetRuntimeData().loadedData;
			const int ordinary = data ? static_cast<int>(data->queuedRefCount) : -1;
			const int critical = data ? static_cast<int>(data->criticalQueuedRefCount) : -1;
			const auto state = InteriorActors::Phase(g_ready, g_actorsPromoted, ordinary + critical,
				g_lastQueued, g_quietSec, cfg.readyQuietSec);
			logger::info("[ActorPreview] queue stage={} door={:08X} cell={:08X} phase={} elapsedMs={:.0f} "
				"queued={} critical={} prior={} promoted={} quiet={:.3f} required={:.3f} stuck={:.3f}",
				stage, g_heldDoor, g_heldCell->GetFormID(), state, ElapsedAttachMs(), ordinary, critical, g_lastQueued,
				g_actorsPromoted, g_quietSec, cfg.readyQuietSec, g_stuckSec);
		}

		void OpenActorWindow(RE::TESObjectCELL* cell)
		{
			if (!cell || !Config::Get().verboseLog || !g_heldDoor || !cell->IsInteriorCell()) return;
			auto& obs = g_actorPreview;
			obs.link = { ++g_actorSerial, g_heldDoor, cell->GetFormID() };
			obs.late = false;
			obs.next = Clock::now() + std::chrono::seconds(1);
			logger::info("[ActorPreview] begin batch={} door={:08X} cell={:08X} showActors={} elapsedMs={:.0f}",
				obs.link.batch, g_heldDoor, obs.link.cell, Config::Get().showMergedActors, ElapsedAttachMs());
			ReadActors(obs.link, cell, "open", true);
		}

		void BeginPreviewTrace(const RE::NiTransform& mapping) noexcept
		{
			using namespace GatePreview;
			trace.Stop();
			g_previewTrace.count = 0;
			const auto* pair = DoorGeometry::ActiveMapping();
			if (!Config::Get().verboseLog || !HoldingCityGate() || !pair || !pair->valid ||
			    pair->sourceDoorID != g_heldDoor || !g_heldCell) return;
			try {
				std::scoped_lock lock(PortalGraphSyncMutex());
				auto& cat = g_previewTrace;
				cat.index.fill(0);
				cat.overflow = 0;
				cat.later = false;
				cat.batch = g_previewScenery.serial;
				cat.door = g_heldDoor;
				cat.cell = g_heldCell->GetFormID();
				trace.Begin();
				const auto& ap = pair->aperture;
				auto* player = RE::PlayerCharacter::GetSingleton();
				logger::info("[GateHeight] mapping batch={} door={:08X} linked={:08X} center={:08X} sourceZ={:.2f} linkedZ={:.2f} "
					"offsetZ={:.2f} sillZ={:.2f} playerZ={:.2f} aperture={}",
					cat.batch, cat.door, pair->linkedDoorID, cat.cell, ap.center.z, pair->linkedCenter.z,
					mapping.translate.z, ap.center.z - ap.halfHeight, player ? player->GetPosition().z : 0.0f,
					static_cast<unsigned>(ap.source));
				// Reserve terrain first, then the nearest cell's static collection.
				for (unsigned slot : { 2u, 3u }) {
					for (auto* c : g_heldCells) {
						auto* root = Cell3D(c);
						auto* node = root ? root->AsNode() : nullptr;
						if (!node || node->GetChildren().capacity() <= slot) continue;
						auto* group = node->GetChildren()[static_cast<std::uint16_t>(slot)].get();
						if (!group) continue;
						WalkAV(group, [&](RE::NiAVObject* cur) {
							auto* geo = cur->AsGeometry();
							if (!geo) return;
							const auto expected = mapping * geo->worldBound.center;
							const auto d = expected - ap.center;
							const float depth = d.x * ap.inward.x + d.y * ap.inward.y + d.z * ap.inward.z;
							const float side = d.x * ap.right.x + d.y * ap.right.y + d.z * ap.right.z;
							const float radius = geo->worldBound.radius;
							if (slot != 2 && !Nearby(depth, side, d.z, radius)) return;
							if (cat.count == cat.samples.size()) { ++cat.overflow; return; }
							const auto ticket = trace.Track(reinterpret_cast<std::uintptr_t>(geo));
							if (!ticket) { ++cat.overflow; return; }
							if (cat.index[ticket.index]) return;
							auto& item = cat.samples[cat.count];
							item = {};
							item.cell = c->GetFormID();
							item.shape = ticket;
							item.land = slot == 2;
							item.expected = expected;
							item.forward = depth;
							item.side = side;
							item.radius = radius;
							item.threshold = item.cell == cat.cell && AtThreshold(item.land, depth, side, radius);
							if (item.threshold) {
								item.rawZ = geo->worldBound.center.z;
								if (auto* owner = geo->GetUserData()) {
									item.ref = owner->GetFormID();
									item.refZ = owner->GetPosition().z;
									if (auto* base = owner->GetBaseObject()) item.base = base->GetFormID();
								}
							}
							auto* parent = geo->parent;
							for (unsigned i = 0; parent && parent != group && i < 64; ++i) {
								if (parent->AsFadeNode() || parent->AsMultiBoundNode()) break;
								parent = parent->parent;
							}
							if (parent) item.branch = trace.Track(reinterpret_cast<std::uintptr_t>(parent));
							const char* label = geo->name.c_str();
							if ((!label || !*label) && parent) label = parent->name.c_str();
							if (label) {
								for (std::size_t j = 0; j + 1 < item.name.size() && label[j]; ++j) {
									const auto ch = static_cast<unsigned char>(label[j]);
									item.name[j] = ch > 32 && ch < 127 ? static_cast<char>(ch) : '_';
								}
							}
							cat.index[ticket.index] = static_cast<std::uint16_t>(++cat.count);
						}, true);
					}
				}
				GateDistance::Track();
				if (cat.count) trace.Publish();
				logger::info("[GatePreview] begin batch={} door={:08X} center={:08X} samples={} overflow={}",
					cat.batch, cat.door, cat.cell, cat.count, cat.overflow);
			} catch (...) {
				trace.Stop();
				g_previewTrace.count = 0;
			}
		}

		void SnapshotPreviewTrace(bool closing) noexcept
		{
			using namespace GatePreview;
			if (!trace.Active()) return;
			try {
				auto& cat = g_previewTrace;
				{
					std::scoped_lock lock(PortalGraphSyncMutex());
					WalkAV(g_mergeGroupRoot.get(), [&](RE::NiAVObject* obj) {
						const auto ticket = trace.Find(reinterpret_cast<std::uintptr_t>(obj));
						if (!ticket || !cat.index[ticket.index] || !obj->AsGeometry()) return;
						auto& s = cat.samples[cat.index[ticket.index] - 1];
						bool hidden = false;
						float fade = -1.0f;
						auto* p = obj;
						for (unsigned depth = 0; p && depth < 128; ++depth) {
							hidden |= p->GetAppCulled();
							if (auto* f = p->AsFadeNode(); f && fade < 0) fade = f->GetRuntimeData().currentFade;
							if (p == g_mergeGroupRoot.get()) break;
							p = p->parent;
						}
						if (p != g_mergeGroupRoot.get()) return;
						const auto err = std::sqrt(obj->worldBound.center.GetSquaredDistance(s.expected));
						(closing ? s.closing : s.merged) = true;
						(closing ? s.hiddenEnd : s.hidden) = hidden;
						(closing ? s.fadeEnd : s.fade) = fade;
						(closing ? s.errorEnd : s.error) = err;
						(closing ? s.closingZ : s.mergedZ) = obj->worldBound.center.z;
					}, true);
				}
				if (!closing) return;
				trace.Stop();
				for (bool land : { true, false }) {
					unsigned total{}, merged{}, found{}, hidden{}, zero{}, drift{}, visited{}, setup{}, main{}, outside{}, clipped{}, sent{}, late{}, logged{};
					for (std::uint32_t i = 0; i < cat.count; ++i) {
						const auto& s = cat.samples[i];
						if (s.land != land) continue;
						const auto flags = trace.Read(s.shape);
						const auto parent = trace.Read(s.branch);
						++total;
						merged += s.merged;
						found += s.closing;
						hidden += s.hiddenEnd;
						zero += s.fadeEnd == 0.0f;
						drift += s.errorEnd > 4.0f;
						visited += ((flags | parent) & Camera) != 0;
						setup += (flags & Setup) != 0;
						main += (flags & Main) != 0;
						outside += (flags & Outside) != 0;
						clipped += (flags & Clipped) != 0;
						sent += (flags & Issued) != 0;
						late += ((flags >> 16) & Issued) != 0;
						if (s.threshold) {
							logger::info("[GateHeight] mesh batch={} door={:08X} cell={:08X} group={} ref={:08X} base={:08X} "
								"name={} forward={:.1f} side={:.1f} refZ={:.2f} rawZ={:.2f} expectedZ={:.2f} mergedZ={:.2f} closingZ={:.2f} "
								"merged={} closing={} hit={:04X} late={:04X}",
								cat.batch, cat.door, s.cell, land ? "land" : "structure", s.ref, s.base, s.name.data(),
								s.forward, s.side, s.refZ, s.rawZ, s.expected.z, s.mergedZ, s.closingZ,
								s.merged, s.closing, flags & 0xffffu, flags >> 16);
						}
						if (!land && logged >= 144) continue;
						++logged;
						logger::info("[GatePreview] mesh batch={} door={:08X} group={} sample={} cell={:08X} name={} forward={:.0f} side={:.0f} r={:.0f} "
							"merged={} closing={} hidden={}/{} fade={:.3g}/{:.3g} error={:.1f}/{:.1f} parent={:04X} hit={:04X} late={:04X}",
							cat.batch, cat.door, land ? "land" : "structure", i, s.cell, s.name.data(), s.forward, s.side, s.radius,
							s.merged, s.closing, s.hidden, s.hiddenEnd, s.fade, s.fadeEnd, s.error, s.errorEnd,
							parent & 0xffffu, flags & 0xffffu, flags >> 16);
					}
					logger::info("[GatePreview] summary batch={} door={:08X} center={:08X} group={} total={} merged={} closing={} hidden={} "
						"zeroFade={} drift={} camera={} setup={} main={} outside={} clipped={} issued={} lateIssued={} lateWindow={} rows={}",
						cat.batch, cat.door, cat.cell, land ? "land" : "structure", total, merged, found, hidden, zero, drift,
						visited, setup, main, outside, clipped, sent, late, cat.later, logged);
				}
			} catch (...) {
				trace.Stop();
			}
		}

		std::uint32_t g_scenerySerial{};

		// The portal's OnTeleportArrived is not called for host-managed transitions.
		// Keep the previous preview's numeric sample independent of all recovery queues.
		struct SwitchWatch
		{
			SceneryTrace::Selection sample;
			RE::FormID host{}, door{};
			Clock::time_point started{}, activated{}, outside{};
		};
		SwitchWatch g_switchWatch;

		void OfferScenery(SceneryTrace::Selection& selection, RE::TESObjectREFR* ref, RE::FormID cell)
		{
			if (selection.selected || !ref) return;
			auto* base = ref->GetBaseObject();
			const bool tree = base && base->Is(RE::FormType::Tree);
			if (!base || (!tree && !base->Is(RE::FormType::Static)) ||
			    ref->IsDisabled() || ref->IsDeleted() || base->IsMarker()) return;
			if (auto* obj = ref->Get3D(false))
				selection.Offer(ref->GetFormID(), cell, tree, obj->worldBound.radius);
		}

		// Resolve every sample anew outside cell visitors. A missing cell or disabled
		// reference is evidence too. "gate" is the enable parent from the plugin records.
		void TraceScenery(SceneryTrace::Selection& selection, const char* stage) noexcept
		{
			if (!selection.serial || !Config::Get().gpuMotionProbe) return;
			try {
				const auto started = Clock::now();
				auto* scene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
				auto* tes = RE::TES::GetSingleton();
				auto* active = tes ? tes->objRoot : nullptr;
				auto* grid = tes ? tes->gridCells : nullptr;
				unsigned count{};
				selection.Visit([&](const SceneryTrace::Sample& sample) {
					auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(sample.ref);
					auto* base = ref ? ref->GetBaseObject() : nullptr;
					auto* owner = ref ? ref->GetParentCell() : nullptr;
					auto* target = RE::TESForm::LookupByID<RE::TESObjectCELL>(sample.cell);
					auto* gate = sample.gate ? RE::TESForm::LookupByID<RE::TESObjectREFR>(sample.gate) : nullptr;
					const auto gateState = !sample.gate ? "na" : !gate ? "missing" : gate->IsDeleted() ? "deleted" :
						gate->IsDisabled() ? "disabled" : "enabled";
					const auto* kind = !base ? "none" : base->Is(RE::FormType::Tree) ? "TREE" :
						base->Is(RE::FormType::Static) ? "STAT" : base->Is(RE::FormType::Activator) ? "ACTI" : "other";
					const auto state = [](RE::TESObjectCELL* cell) {
						return cell ? static_cast<int>(cell->cellState.get()) : -1;
					};
					bool inGrid = false;
					if (target && grid && grid->cells && grid->length > 0 && grid->length <= 64) {
						const auto n = static_cast<std::uint32_t>(grid->length * grid->length);
						for (std::uint32_t i = 0; i < n; ++i)
							if (grid->cells[i] == target) { inGrid = true; break; }
					}
					std::string graph;
					{
						std::scoped_lock lock(PortalGraphSyncMutex());
						auto* root = Cell3D(target);
						auto* obj = ref ? ref->Get3D(false) : nullptr;
						auto* fade = obj ? obj->AsFadeNode() : nullptr;
						unsigned depth{}, hidden{}, missing{}, tailLinks{};
						auto* node = obj;
						while (node && node->parent && depth < 256) {
							auto* parent = node->parent;
							bool linked = false;
							MotionSlots::Push(parent->GetChildren(), true, [&](RE::NiAVObject* child, bool tail) {
								if (child == node) { linked = true; tailLinks += tail; }
							});
							missing += !linked;
							hidden += parent->GetAppCulled();
							node = parent;
							++depth;
						}
						graph = std::format("cellRoot={} inGrid={} loaded={} parented={} underCell={} underWorld={} underScene={} "
							"culled={} hiddenParents={} depth={} missingLinks={} tailLinks={} hasFade={} fade={:.4g} radius={:.4g}",
							root != nullptr, inGrid, obj != nullptr, obj && obj->parent,
							root && IsDescendantOf(obj, root), active && IsDescendantOf(obj, active),
							scene && IsDescendantOf(obj, scene), obj && obj->GetAppCulled(), hidden, depth, missing, tailLinks,
							fade != nullptr, fade ? fade->GetRuntimeData().currentFade : -1.0f, obj ? obj->worldBound.radius : -1.0f);
						if (obj) {
							const auto& pos = obj->world.translate;
							graph += std::format(" x={:.1f} y={:.1f} z={:.1f}", pos.x, pos.y, pos.z);
						}
						if (Drawbridge::Variant(sample.ref)) {
							unsigned shapes{}, deck{}, culled{};
							RE::NiPoint3 first{};
							WalkAV(obj, [&](RE::NiAVObject* child) {
								if (!child->AsGeometry()) return;
								++shapes;
								const char* label = child->name.c_str();
								if (!label || !Drawbridge::DeckShape(label)) return;
								if (deck == 0) first = child->worldBound.center;
								++deck;
								auto* p = child;
								for (unsigned d = 0; p && p != obj && d < 128; ++d, p = p->parent) {
									if (p->GetAppCulled()) { ++culled; break; }
								}
							}, true);
							graph += std::format(" shapes={} deck={} deckCulled={} deckX={:.1f} deckY={:.1f} deckZ={:.1f}",
								shapes, deck, culled, first.x, first.y, first.z);
						}
					}
					logger::info("[Scenery] batch={} stage={} world={:08X} center={:08X} role={} ref={:08X} found={} "
						"base={:08X} kind={} type={} disabled={} deleted={} gate={:08X} gateState={} "
						"owner={:08X} ownerState={} target={:08X} targetState={} swept={} {}",
						selection.serial, stage, selection.world, selection.center, sample.label, sample.ref, ref != nullptr,
						base ? base->GetFormID() : 0u, kind, base ? static_cast<int>(base->GetFormType()) : -1,
						ref && ref->IsDisabled(), ref && ref->IsDeleted(), sample.gate, gateState,
						owner ? owner->GetFormID() : 0u, state(owner), sample.cell, state(target),
						selection.sweepObserved ? (sample.swept ? "yes" : "no") : "na", graph);
					++count;
				});
				logger::info("[SceneryBatch] batch={} stage={} world={:08X} center={:08X} previewDoor={:08X} mergeDoor={:08X} "
					"coldPreview={} count={} elapsedMs={:.3f}", selection.serial, stage, selection.world,
					selection.center, selection.previewDoor, selection.mergeDoor, selection.coldPreview, count,
					std::chrono::duration<double, std::milli>(Clock::now() - started).count());
			} catch (...) {
				try { logger::warn("[Scenery] snapshot failed batch={} stage={}", selection.serial, stage); } catch (...) {}
			}
		}

		// Sample the same static IDs across the cut. Never hold a scene pointer or change a
		// reference's owner, fade or cull state. Grid-only counts omit borrowed persistent refs.
		struct StaticTrace
		{
			static constexpr std::size_t kLimit = 4096;
			RE::FormID center{};
			RE::FormID world{};
			std::vector<RE::FormID> grid;
			std::vector<RE::FormID> borrowed;
			std::vector<RE::FormID> swept;
			AttachmentTrace::Batch attachments;
			bool sweptRecorded{};
			SceneryTrace::Selection scenery;
		};
		StaticTrace g_staticTrace;

		// Only record detachments seen at the two release sites. No scene writes or
		// allocations from the persistent-cell visitor. An original parent is restored separately.
		void ObserveDetach(AttachmentTrace::Batch* batch, RE::TESObjectREFR* ref, RE::NiAVObject* obj,
		                   AttachmentTrace::Path path) noexcept
		{
			if (!batch) return;
			auto* base = ref->GetBaseObject();
			const auto pos = ref->GetPosition();
			const auto grid = ColdStatics::Coordinates(pos.x, pos.y);
			if (obj->parent || ref->Get3D(false) != obj || !base || !grid) { ++batch->excluded; return; }
			batch->Record({ ref->GetFormID(), base->GetFormID(), reinterpret_cast<std::uintptr_t>(obj), *grid,
				static_cast<std::uint8_t>(base->GetFormType()), path },
				!ref->IsDisabled() && !ref->IsDeleted() && !base->IsDeleted(), base->IsMarker());
		}

		enum class SampleTime { Cold, Recovered, Late };

		void TraceAttachments(SampleTime when) noexcept
		{
			using namespace AttachmentTrace;
			auto& trace = g_staticTrace;
			if (!trace.center || !trace.sweptRecorded || !Config::Get().gpuMotionProbe) return;
			const auto batch = trace.scenery.serial;
			const auto* stage = when == SampleTime::Cold ? "cold" : when == SampleTime::Recovered ? "recovered" : "late";
			try {
				const auto start = Clock::now();
				auto& log = trace.attachments;
				auto* tes = RE::TES::GetSingleton();
				auto* world = tes ? TesWorldSpace(tes) : nullptr;
				auto* grid = tes ? tes->gridCells : nullptr;
				auto* scene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
				const auto valid = world && world->GetFormID() == trace.world && tes->objRoot &&
					grid && grid->cells && grid->length > 0 && grid->length <= 64;
				struct Group {
					unsigned total{}, persistent{};
					std::array<unsigned, names.size()> counts{};
				};
				std::array<Group, 512> groups{};
				const auto origin = [](Path p) { return p == Path::Borrowed ? "borrowed" : "sweep"; };
				const auto label = [](std::size_t t) { return RE::FormTypeToString(static_cast<RE::FormType>(t)); };
				const auto name = [](State s) { return names[static_cast<std::size_t>(s)]; };
				unsigned details{}, unresolved{};
				std::vector<ColdStatics::Grid> active;
				if (valid) {
					std::scoped_lock lock(PortalGraphSyncMutex());
					const auto n = static_cast<std::uint32_t>(grid->length * grid->length);
					active.reserve(n);
					for (std::uint32_t i = 0; i < n; ++i) {
						auto* cell = grid->cells[i];
						if (!cell || !cell->IsAttached() || cell->IsInteriorCell() ||
						    cell->GetRuntimeData().worldSpace != world || !IsDescendantOf(Cell3D(cell), tes->objRoot)) continue;
						if (auto* xy = cell->GetCoordinates())
							active.push_back({ static_cast<std::int16_t>(xy->cellX), static_cast<std::int16_t>(xy->cellY) });
					}
				}
				for (auto& row : log.rows) {
					auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(row.ref);
					auto* base = ref ? ref->GetBaseObject() : nullptr;
					State state = State::Unknown;
					if (valid && ref && base) {
						const auto pos = ref->GetPosition();
						const auto xy = ColdStatics::Coordinates(pos.x, pos.y);
						const bool identity = base->GetFormID() == row.base && ref->GetWorldspace() == world &&
							static_cast<std::uint8_t>(base->GetFormType()) == row.type && xy && *xy == row.grid;
						const bool inGrid = std::ranges::find(active, row.grid) != active.end();
						std::scoped_lock lock(PortalGraphSyncMutex());
						auto* obj = ref->Get3D(false);
						auto* fade = obj ? obj->AsFadeNode() : nullptr;
						state = Classify(!ref->IsDeleted() && !ref->IsDisabled() && !base->IsDeleted(), identity, inGrid,
							obj != nullptr, reinterpret_cast<std::uintptr_t>(obj) == row.token, obj && obj->parent,
							IsDescendantOf(obj, tes->objRoot) || (scene && IsDescendantOf(obj, scene)),
							obj && (obj->GetAppCulled() || (fade && fade->GetRuntimeData().currentFade <= 0.0f)));
					}
					auto& g = groups[row.type + (row.path == Path::Sweep ? 256u : 0u)];
					++g.total;
					++g.counts[static_cast<std::size_t>(state)];
					if (when == SampleTime::Cold) row.cold = state;
					else if (when == SampleTime::Recovered) row.recovered = state;
					else if (state == State::Loose || state == State::OffScene || state == State::NoModel) {
						g.persistent += PersistentLoose(row, state);
						++unresolved;
						if (details >= kExamples) continue;
						++details;
						logger::info("[AttachAudit] ref batch={} path={} kind={} ref={:08X} base={:08X} gx={} gy={} cold={} recovered={} late={}",
							batch, origin(row.path), label(row.type), row.ref, row.base, row.grid.x, row.grid.y,
							name(row.cold), name(row.recovered), name(state));
					}
				}
				for (std::size_t i = 0; i < groups.size(); ++i) {
					const auto& g = groups[i];
					if (!g.total) continue;
					const auto& n = g.counts;
					logger::info("[AttachAudit] group batch={} stage={} path={} kind={} total={} unknown={} inactive={} changed={} "
						"outside={} noModel={} loose={} offScene={} hidden={} linked={} persistentLoose={}",
						batch, stage, origin(i < 256 ? Path::Borrowed : Path::Sweep), label(i % 256), g.total,
						n[0], n[1], n[2], n[3], n[4], n[5], n[6], n[7], n[8], g.persistent);
				}
				logger::info("[AttachAudit] end batch={} stage={} world={:08X} center={:08X} door={:08X} tracked={} markers={} "
					"excluded={} overflow={} active={} details={} omitted={} elapsedMs={:.3f}",
					batch, stage, trace.world, trace.center, trace.scenery.previewDoor, log.rows.size(), log.markers,
					log.excluded, log.overflow, active.size(), details, unresolved - details,
					std::chrono::duration<double, std::milli>(Clock::now() - start).count());
			} catch (...) {
				try { logger::warn("[AttachAudit] incomplete batch={} stage={}", batch, stage); } catch (...) {}
			}
		}

		void TraceStaticOwnership(const char* stage, Clock::time_point started = Clock::now(), bool sweepOnly = false) noexcept
		{
			if (!g_staticTrace.center || !Config::Get().gpuMotionProbe) return;
			try {
				auto* scene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
				auto* tes = RE::TES::GetSingleton();
				auto* root = tes ? tes->objRoot : nullptr;
				std::vector<RE::FormID> gridLoose;
				if (!sweepOnly && g_staticTrace.sweptRecorded) gridLoose.reserve(g_staticTrace.grid.size());
				const auto inspect = [&](const char* group, const std::vector<RE::FormID>& ids) {
					unsigned gone{}, disabled{}, no3d{}, loose{}, other{}, live{}, culled{}, faded{};
					unsigned markers{}, models{}, unknown{}, shared{};
					const bool compare = !sweepOnly && g_staticTrace.sweptRecorded;
					std::uint64_t signature = 14695981039346656037ull;
					std::string examples;
					for (const auto id : ids) {
						signature = (signature ^ id) * 1099511628211ull;
						auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
						if (!ref) {
							if (++gone <= 3) examples += std::format(" goneID{}={:08X}", gone, id);
							continue;
						}
						if (ref->IsDeleted() || ref->IsDisabled()) { ++disabled; continue; }
						auto* obj = ref->Get3D(false);
						if (!obj) {
							if (++no3d <= 3) examples += std::format(" no3dID{}={:08X}", no3d, id);
							continue;
						}
						if (!obj->parent) {
							if (++loose <= 3) examples += std::format(" looseID{}={:08X}", loose, id);
							auto* base = ref->GetBaseObject();
							if (!base) ++unknown;
							else if (base->IsMarker()) ++markers;
							else if (++models <= 3) examples += std::format(" nonMarkerID{}={:08X}", models, id);
							// grid is sorted and unique. Compare only loose IDs in the same snapshot.
							if (compare && &ids == &g_staticTrace.grid) gridLoose.push_back(id);
							if (compare && &ids == &g_staticTrace.swept && std::binary_search(gridLoose.begin(), gridLoose.end(), id))
								++shared;
							continue;
						}
						if (!(scene && IsDescendantOf(obj, scene)) && !(root && IsDescendantOf(obj, root))) {
							if (++other <= 3) examples += std::format(" otherID{}={:08X}", other, id);
							continue;
						}
						++live;
						if (obj->GetAppCulled()) ++culled;
						if (auto* fade = obj->AsFadeNode(); fade && fade->GetRuntimeData().currentFade <= 0.0f) ++faded;
					}
					const int overlap = compare && &ids == &g_staticTrace.swept ? static_cast<int>(shared) : -1;
					logger::info("[StaticTrace] stage={} center={:08X} group={} ids={} gone={} disabled={} no3d={} loose={} other={} live={} culled={} zeroFade={} idHash={:016X} "
						"looseMarker={} looseNonMarker={} looseUnknown={} sharedLoose={} batch={}{}",
						stage, g_staticTrace.center, group, ids.size(), gone, disabled, no3d, loose, other, live, culled, faded, signature,
						markers, models, unknown, overlap, g_staticTrace.scenery.serial, examples);
				};
				if (!sweepOnly) {
					inspect("grid", g_staticTrace.grid);
					inspect("borrowed", g_staticTrace.borrowed);
				}
				if (g_staticTrace.sweptRecorded) inspect("swept", g_staticTrace.swept);
				logger::info("[StaticTrace] stage={} elapsedMs={:.3f}", stage,
					std::chrono::duration<double, std::milli>(Clock::now() - started).count());
			} catch (...) {
				g_staticTrace = {};
				try { logger::warn("[StaticTrace] snapshot failed stage={}", stage); } catch (...) {}
			}
		}

		void BeginStaticTrace() noexcept
		{
			g_staticTrace = {};
			if (!Config::Get().gpuMotionProbe || !g_heldCell || !g_heldWorldSpace || !g_heldIsExterior) return;
			try {
				const auto started = Clock::now();
				g_staticTrace.center = g_heldCell->GetFormID();
				g_staticTrace.world = g_heldWorldSpace->GetFormID();
				g_staticTrace.scenery = g_previewScenery;
				// Reserve before entering the existing persistent-cell visitor. Never allocate in its detach path.
				g_staticTrace.swept.reserve(StaticTrace::kLimit);
				g_staticTrace.attachments.rows.reserve(AttachmentTrace::kLimit);
				const auto remember = [](RE::TESObjectREFR* ref, std::vector<RE::FormID>& ids) {
					if (ids.size() >= StaticTrace::kLimit || !ref || ref->IsDisabled() || ref->IsDeleted()) return;
					auto* base = ref->GetBaseObject();
					if (base && base->GetFormType() == RE::FormType::Static && ref->Get3D(false)) {
						ids.push_back(ref->GetFormID());
					}
				};
				for (const auto& item : g_borrowedPersistent) {
					remember(RE::TESForm::LookupByID<RE::TESObjectREFR>(item.refID), g_staticTrace.borrowed);
				}
				for (auto* cell : g_heldCells) {
					if (!cell || cell->cellState.get() != RE::TESObjectCELL::CellState::kAttached) continue;
					cell->ForEachReference([&remember, cell](RE::TESObjectREFR* ref) {
						if (!g_staticTrace.scenery.selected)
							OfferScenery(g_staticTrace.scenery, ref, cell->GetFormID());
						if (ref && !g_borrowedPersistentSet.contains(ref->GetFormID())) {
							remember(ref, g_staticTrace.grid);
						}
						return RE::BSContainer::ForEachResult::kContinue;
					});
				}
				auto& ids = g_staticTrace.grid;
				std::sort(ids.begin(), ids.end());
				ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
				TraceStaticOwnership("before", started);
				g_staticTrace.scenery.selected = true;
				TraceScenery(g_staticTrace.scenery, "before");
			} catch (...) {
				g_staticTrace = {};
				try { logger::warn("[StaticTrace] unable to select reference IDs"); } catch (...) {}
			}
		}

		void LogCoverage(const char* stage, RE::FormID door, RE::FormID center,
		                 const std::vector<RE::TESObjectCELL*>* held) noexcept
		{
			if (!Config::Get().gpuMotionProbe) return;
			try {
				const auto started = Clock::now();
				struct Candidate {
					RE::FormID cell, ref, base;
					bool loaded, culled;
					float deltaSq;
				};
				std::array<Candidate, 4> candidates{};
				std::string rows, matches;
				unsigned seen = 0;
				const auto inspect = [&](RE::TESObjectCELL* cell) {
					if (!cell || cell->cellState.get() != RE::TESObjectCELL::CellState::kAttached) return;
					const auto id = cell->GetFormID();
					unsigned refs = 0, statics = 0, loaded = 0, hidden = 0;
					std::uint32_t refXor = 0, loadedXor = 0;
					cell->ForEachReference([&](RE::TESObjectREFR* ref) {
						if (!ref) return RE::BSContainer::ForEachResult::kContinue;
						++refs;
						auto* base = ref->GetBaseObject();
						const auto refID = ref->GetFormID();
						if (held && !g_previewScenery.selected)
							OfferScenery(g_previewScenery, ref, id);
						const auto baseID = base ? base->GetFormID() : 0u;
						const bool stat = base && base->GetFormType() == RE::FormType::Static;
						// Both proposed base IDs and the reported placed reference are leads only.
						const bool watch = refID == 0xE6C6Du || baseID == 0x91712u || baseID == 0x10CC3Cu;
						if (!stat && !watch) return RE::BSContainer::ForEachResult::kContinue;
						auto* obj = ref->Get3D(false);
						if (stat) {
							++statics;
							refXor ^= refID;
							if (obj) {
								++loaded;
								loadedXor ^= refID;
								if (obj->GetAppCulled()) ++hidden;
							}
						}
						if (watch) {
							if (seen < candidates.size()) {
								candidates[seen] = { id, refID, baseID, obj != nullptr, obj && obj->GetAppCulled(),
									obj ? obj->world.translate.GetSquaredDistance(obj->previousWorld.translate) : -1.0f };
							}
							++seen;
						}
						return RE::BSContainer::ForEachResult::kContinue;
					});
					rows += std::format(" {:08X}={}/{}/{}/{}/{:08X}/{:08X}", id, refs, statics, loaded, hidden, refXor, loadedXor);
				};
				if (held) {
					for (auto* cell : *held) inspect(cell);
					g_previewScenery.selected = true;
				} else {
					auto* tes = RE::TES::GetSingleton();
					auto* grid = tes ? tes->gridCells : nullptr;
					if (grid && grid->cells && grid->length > 0 && grid->length <= 64) {
						const auto total = static_cast<std::uint32_t>(grid->length * grid->length);
						for (std::uint32_t i = 0; i < total; ++i) {
							auto* cell = grid->cells[i];
							if (!cell) continue;
							const auto id = cell->GetFormID();
							if (id == center || id == 0x1A275u || id == 0x1A276u) inspect(cell);
						}
					}
				}
				for (std::size_t i = 0; i < seen && i < candidates.size(); ++i) {
					const auto& hit = candidates[i];
					// Read the parent chain outside ForEachReference. Count tail slots below
					// the owning cell root, where the original motion walk could miss this ref.
					unsigned depth{}, tailLinks{}, hiddenParents{}, missingLinks{};
					auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(hit.ref);
					auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(hit.cell);
					std::scoped_lock lock(PortalGraphSyncMutex());
					auto* root = Cell3D(cell);
					auto* obj = ref ? ref->Get3D(false) : nullptr;
					const bool parented = obj && obj->parent;
					while (obj && obj != root && obj->parent && depth < 256) {
						auto* parent = obj->parent;
						const auto& children = parent->GetChildren();
						bool found = false;
						MotionSlots::Push(children, true, [&](RE::NiAVObject* child, bool tail) {
							if (child == obj) {
								found = true;
								tailLinks += tail;
							}
						});
						missingLinks += !found;
						hiddenParents += parent->GetAppCulled();
						obj = parent;
						++depth;
					}
					matches += std::format(" [cell={:08X} ref={:08X} base={:08X} loaded={} culled={} deltaSq={:.4g} parented={} underCell={} depth={} tailLinks={} hiddenParents={} missingLinks={}]",
						hit.cell, hit.ref, hit.base, hit.loaded, hit.culled, hit.deltaSq, parented, root && obj == root,
						depth, tailLinks, hiddenParents, missingLinks);
				}
				logger::info("[CellProbe] stage={} door={:08X} center={:08X} scanMs={:.3f} refs/stat/3d/culled/statXor/3dXor:{} watched={}{}",
					stage, door, center, std::chrono::duration<double, std::milli>(Clock::now() - started).count(), rows, seen, matches);
				if (held) TraceScenery(g_previewScenery, stage);
			} catch (...) {
				try { logger::warn("[CellProbe] snapshot failed stage={} center={:08X}", stage, center); } catch (...) {}
			}
		}

		void TakeRoomLights(RE::ShadowSceneNode* a_scene, const RE::NiAVObject* a_cell3D)
		{
			LightScene::Dispose(g_handedRoomLights);
			g_handedRoomShadowLights.clear();
			if (!a_scene || !a_cell3D) {
				return;
			}
			auto*      player = RE::PlayerCharacter::GetSingleton();
			const auto fp = player ? player->Get3D(true) : nullptr;
			const auto tp = player ? player->Get3D(false) : nullptr;
			const auto ofRoom = [&](const RE::BSLight* a_light) {
				return LightScene::LightUnder(a_light, a_cell3D) &&
				       (!tp || !LightScene::LightUnder(a_light, tp)) &&
				       (!fp || !LightScene::LightUnder(a_light, fp));
			};
			g_handedRoomLights = LightScene::Take(a_scene, ofRoom);
		}

		// Replay only to the VM. Dispatching to the global event bus would
		// also notify unrelated listeners which have already seen the attach.
		std::size_t TellScriptsOfArrival(RE::TESObjectCELL* cell)
		{
			if (!cell) return 0;
			auto* runtime = RE::SkyrimVM::GetSingleton();
			auto* events = RE::ScriptEventSourceHolder::GetSingleton();
			if (!runtime || !events) return 0;

			const auto deliver = [runtime, events]<class Event>(const Event& message) {
				RE::BSTEventSink<Event>* listener = runtime;
				listener->ProcessEvent(&message, events->GetEventSource<Event>());
			};

			// Take strong references while enumerating. VM callbacks may change
			// the cell list, so dispatch outside the enumeration lock.
			using Reference = RE::NiPointer<RE::TESObjectREFR>;
			std::vector<Reference> pending;
			cell->ForEachReference([&pending](RE::TESObjectREFR* item) {
				if (item != nullptr) pending.emplace_back(item);
				return RE::BSContainer::ForEachResult::kContinue;
			});

			const auto dispatch = [&](const Reference& item) {
				deliver(RE::TESCellAttachDetachEvent{ item, true });
				if (!item->Get3D()) return;
				deliver(RE::TESObjectLoadedEvent{ item->GetFormID(), true });
			};
			std::ranges::for_each(pending, dispatch);
			const auto* data = cell->GetRuntimeData().loadedData;
			const bool complete = data && static_cast<std::uint8_t>(data->unk17C);
			if (complete) deliver(RE::TESCellFullyLoadedEvent{ cell });
			return pending.size();
		}

		std::vector<RE::TESObjectCELL*> g_inFlightAttachCells;

		[[nodiscard]] bool IsInFlightAttachCell(const RE::TESObjectCELL* a_cell) noexcept
		{
			return a_cell && std::ranges::find(g_inFlightAttachCells, a_cell) != g_inFlightAttachCells.end();
		}

		bool KeepHeld(RE::TESObjectCELL* a_cell)
		{
			if (!a_cell) {
				return false;
			}
			auto* player = RE::PlayerCharacter::GetSingleton();
			if ((g_attachingRemote || g_detachingRemote) && player && a_cell == player->GetParentCell()) {
				return true;
			}
			if (Holds(a_cell)) {
				if (Config::Get().verboseLog) {
					logger::info("[RemoteCell] Kept {} from engine unload buffer eviction", DescribeCell(a_cell));
				}
				return true;
			}
			return false;
		}

		struct AttachGraphHook
		{
			static void Thunk(RE::ShadowSceneNode* a_scene, RE::BSPortalGraph* a_graph)
			{
				if (!g_attachingRemote) {
					func(a_scene, a_graph);
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct RoomAttachHook
		{
			static void Thunk(RE::TESObjectCELL* a_cell, RE::NiNode* a_parent)
			{
				if (a_cell != g_handedRoom) {
					func(a_cell, a_parent);
					return;
				}
				g_handedRoom = nullptr;
				g_roomTaken = a_cell;

				if (auto* bhk = a_cell->GetbhkWorld()) {
					static REL::Relocation<std::uint8_t*> collisionOff{ REL::RelocationID(514184, 400334) };
					const auto toggleOffset = Hooks::Offset<std::uintptr_t>(0xC5F9, 0xC5F9, 0xC5F9, 0xC701);
					*(reinterpret_cast<std::uint8_t*>(bhk) + toggleOffset) = (*collisionOff == 0) ? 1u : 0u;
				}

				auto* worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
				if (worldScene && !(a_cell->GetFormFlags() & 0x2000u)) {
					if (auto* loaded = a_cell->GetRuntimeData().loadedData) {
						LightScene::SetScenePortalGraph(worldScene, loaded->portalGraph.get());
					}
				}
				if (auto* cell3D = Cell3D(a_cell); cell3D && a_parent) {
					RE::NiPointer<RE::NiAVObject> keep(cell3D);
					if (cell3D->parent) {
						cell3D->parent->DetachChild(cell3D);
					}
					a_parent->AttachChild(cell3D, true);
					FlattenSubtreeMotion(cell3D);
				}

				const auto  totalHeld = g_handedRoomLights.size();
				std::size_t shadowCount = 0;
				for (const auto& light : g_handedRoomLights) {
					if (light && light->Unk_03()) {
						++shadowCount;
					}
				}
				const int given = worldScene
				                      ? LightScene::Give(worldScene, g_handedRoomLights, [](const RE::BSLight*) { return true; })
				                      : 0;
				LightScene::Dispose(g_handedRoomLights);
				g_handedRoomShadowLights.clear();
				if (Config::Get().verboseLog) {
					logger::info("[RemoteCell] RoomAttachHook handed {} cleanly to engine (lights {}/{}, shadowLights={})",
						DescribeCell(a_cell), given, totalHeld, shadowCount);
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct RoomFinishHook
		{
			static std::uint8_t Thunk(RE::TESObjectCELL* a_cell, bool a_arg2)
			{
				if (a_cell && a_cell == std::exchange(g_roomTaken, nullptr)) {
					if (g_actorArrival.batch) ReadActors(g_actorArrival, a_cell, "beforeVM");
					const auto refCount = TellScriptsOfArrival(a_cell);
					if (Config::Get().verboseLog) {
						logger::info("[RemoteCell] RoomFinishHook completed arrival for {} (VM events for {} ref(s))",
							DescribeCell(a_cell), refCount);
					}
					return 1;
				}
				return func(a_cell, a_arg2);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		// R9-Phase 1: TES::SetCurrentCell (exterior, SE 13172+0x104 / AE 13317+0xF4) calls GridCellArray::IsGridReady
		// (SE 15716 / AE 15951) which expects every buffered grid cell to be kUnattached(4). Accept our handed-over
		// kAttached(7) 3x3 exterior cells so the engine reuses them directly without rebuilding the worldspace.
		struct GridReadyHook
		{
			static bool Thunk(RE::GridCellArray* a_grid)
			{
				if (g_handedExterior.empty()) {
					return func(a_grid);
				}
				if (!a_grid || !a_grid->cells || a_grid->length == 0) {
					return false;
				}
				const std::uint32_t total = a_grid->length * a_grid->length;
				for (std::uint32_t i = 0; i < total; ++i) {
					auto* cell = a_grid->cells[i];
					if (!cell) {
						return false;
					}
					const auto st = static_cast<std::uint8_t>(cell->cellState.get());
					if (st == 4) {
						continue;
					}
					if (st == static_cast<std::uint8_t>(RE::TESObjectCELL::CellState::kAttached) && IsHandedExterior(cell)) {
						continue;
					}
					return false;
				}
				return true;
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		[[nodiscard]] std::int32_t TesSaveGridX(const RE::TES* a_tes) noexcept
		{
			if (!a_tes) {
				return std::numeric_limits<std::int32_t>::max();
			}
			return *reinterpret_cast<const std::int32_t*>(reinterpret_cast<const std::uint8_t*>(a_tes) + 0xE0);
		}

		[[nodiscard]] RE::TESWorldSpace* TesWorldSpace(const RE::TES* a_tes) noexcept
		{
			if (!a_tes) {
				return nullptr;
			}
			// TES::worldSpace is at +0x140 on SE 1.5.97 and AE < 1.6.1130, and at +0x148 on AE >= 1.6.1130.
			const std::uintptr_t off =
				(REL::Module::IsAE() && REL::Module::get().version() >= REL::Version{ 1, 6, 1130, 0 })
					? 0x148u
					: 0x140u;
			return *reinterpret_cast<RE::TESWorldSpace* const*>(reinterpret_cast<const std::uint8_t*>(a_tes) + off);
		}

		[[nodiscard]] ColdStatics::Options RecoveryOptions() noexcept
		{
			const auto& cfg = Config::Get();
			return { cfg.recoverColdStatics, cfg.recoverColdTrees, false };
		}

		[[nodiscard]] ColdStatics::Identity RecoveryIdentity(RE::TESObjectREFR* ref, RE::TESObjectCELL* target,
		                                                    ColdStatics::Options options)
		{
			using ColdStatics::Kind;
			auto* base = ref->GetBaseObject();
			if (!base || !target) return {};
			if (base->Is(RE::FormType::Static)) return { Kind::Static };
			if (!target->GetFormID() || target != ref->GetParentCell() || base->IsDeleted() || base->IsMarker())
				return {};
			if (options.trees && base->Is(RE::FormType::Tree))
				return { Kind::Tree, target->GetFormID() };
			if (options.waterActivators && base->Is(RE::FormType::Activator)) {
				auto* water = static_cast<RE::TESObjectACTI*>(base)->waterForm;
				if (water && !water->IsDeleted() && water->GetFormID()) {
					// r8 only observes water. Never walk the engine's private binding tables.
					return { Kind::WaterActivator, target->GetFormID(), water->GetFormID() };
				}
			}
			return {};
		}

		// Revalidate the current world, the original grid cell, and both teleport
		// references. A gate can be persistent even if its 3D lives under a grid cell.
		GateRecovery::Door GateIdentity(RE::TESObjectREFR* ref, RE::TESObjectCELL* cell, RE::TESWorldSpace* world)
		{
			if (!ref || !cell || !world || !cell->IsAttached() || cell->IsInteriorCell() ||
			    cell->GetRuntimeData().worldSpace != world || ref->GetWorldspace() != world ||
			    ref->IsDisabled() || ref->IsDeleted() || !ref->Get3D(false)) return {};
			auto* owner = ref->GetParentCell();
			if (!owner || (owner != cell && owner != world->persistentCell)) return {};
			auto* base = ref->GetBaseObject();
			if (!base || base->IsNot(RE::FormType::Door) || base->IsDeleted() || base->IsMarker() ||
			    !CityGate::CandidateBase(world->GetFormID(), base->GetFormID())) return {};
			const auto pos = ref->GetPosition();
			const auto xy = ColdStatics::Coordinates(pos.x, pos.y);
			auto* coords = cell->GetCoordinates();
			if (!xy || !coords || !xy->Matches(coords->cellX, coords->cellY) || !std::isfinite(pos.z)) return {};
			auto* tp = ref->extraList.GetByType<RE::ExtraTeleport>();
			if (!tp || !tp->teleportData) return {};
			auto other = tp->teleportData->linkedDoor.get();
			if (!other || other->IsDeleted() || other->IsDisabled()) return {};
			auto* dst = other->GetWorldspace();
			auto* dstBase = other->GetBaseObject();
			if (!dst || !dstBase || dstBase->IsDeleted() || dstBase->IsNot(RE::FormType::Door) || dstBase->IsMarker()) return {};
			auto* reverse = other->extraList.GetByType<RE::ExtraTeleport>();
			if (!reverse || !reverse->teleportData) return {};
			auto back = reverse->teleportData->linkedDoor.get();
			if (back.get() != ref) return {};
			GateRecovery::Door key{ world->GetFormID(), cell->GetFormID(), ref->GetFormID(), base->GetFormID(),
				dst->GetFormID(), other->GetFormID(), dstBase->GetFormID(), *xy,
				reinterpret_cast<std::uintptr_t>(ref->Get3D(false)) };
			return key.Valid(back->GetFormID()) ? key : GateRecovery::Door{};
		}

		struct HostGateRecovery
		{
			GateFallback::Watch watch;
			GateRecovery::Batch gates;
			BorrowedRecovery::Pending models;
			SceneryTrace::Selection scenery;
		};
		HostGateRecovery g_hostGate;

		// The normal cut still requires READY. This transaction is held separately
		// through the host's loading menu and can only run after the matching Cut.
		bool PrepareHostGate(const LoadingFlowDoorContext& ctx)
		{
			const auto& cfg = Config::Get();
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* from = player ? player->GetParentCell() : nullptr;
			if (!cfg.enabled || !cfg.allowCityGates || !cfg.recoverCityGateFallback ||
			    (!cfg.recoverColdCityGates && !cfg.recoverBorrowedModels) ||
			    !HoldingCityGate() || !g_heldWorldSpace || !g_scene || g_merged || g_ready || !g_heldColdExterior ||
			    !from || from->GetFormID() != ctx.fromCellFormID || g_heldCell->GetFormID() != ctx.destCellFormID ||
			    ctx.sourceDoorFormID != ctx.effectiveDoorFormID || ctx.sourceDoorFormID != g_heldDoor ||
			    g_cityGate.linkedDoor != g_heldLinkedDoorID || TesWorldSpace(RE::TES::GetSingleton()) != player->GetWorldspace()) return false;
			auto* door = RE::TESForm::LookupByID<RE::TESObjectREFR>(g_heldDoor);
			CityGate::Link link{};
			if (!CityGate::Resolve(player, door, g_heldWorldSpace, g_heldGridX, g_heldGridY, link) || link != g_cityGate)
				return false;
			auto& host = g_hostGate;
			host = {};
			if (!host.watch.Begin(g_previewScenery.serial, ctx.fromCellFormID, ctx.destCellFormID, link,
				g_heldColdExterior, g_ready, cfg.recoverCityGateFallback, Clock::now())) return false;
			host.scenery = g_previewScenery;
			if (cfg.recoverBorrowedModels && !g_borrowedPersistent.empty()) {
				try {
					host.models.rows.reserve(g_borrowedPersistent.size());
					host.models.serial = host.watch.serial;
					host.models.world = link.destinationWorld;
					host.models.center = host.watch.center;
				} catch (...) {
					logger::warn("[GateFallback] reserve failed batch={}", host.watch.serial);
				}
			}
			if (cfg.recoverColdCityGates) {
				auto* peer = RE::TESForm::LookupByID<RE::TESObjectREFR>(link.linkedDoor);
				auto* obj = peer ? peer->Get3D(false) : nullptr;
				if (obj && obj->parent) {
					for (auto* c : g_heldCells) {
						auto* root = c ? Cell3D(c) : nullptr;
						if (!root || root->parent != g_scene.get() || !IsDescendantOf(obj, root)) continue;
						const auto key = GateIdentity(peer, c, g_heldWorldSpace);
						if (key.ref == link.linkedDoor && key.linked == link.sourceDoor) {
							host.gates.serial = host.watch.serial;
							host.gates.world = link.destinationWorld;
							host.gates.center = host.watch.center;
							host.gates.enabled = true;
							host.gates.Add(key, key.ref);
						}
						break;
					}
				}
			}
			TraceScenery(host.scenery, "hostBefore");
			return true;
		}

		void BeginGateCut(const GateRefs& refs, const std::vector<RE::TESObjectCELL*>& cells, RE::TESWorldSpace* world,
		                  RE::TESObjectCELL* center, ColdStatics::Cut cut)
		{
			const auto& cfg = Config::Get();
			if (!cfg.allowCityGates || (!cfg.recoverColdCityGates && !cfg.verboseLog) || !world || !center || !refs.count ||
			    !g_gateCut.Start(g_previewScenery.serial, world->GetFormID(), center->GetFormID(), cut,
			                     cfg.enabled && cfg.recoverColdCityGates)) return;
			for (std::size_t i = 0; i < refs.count; ++i) {
				const auto id = refs.ids[i];
				TraceGateModel("before", g_gateCut.serial, id);
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
				auto* obj = ref ? ref->Get3D(false) : nullptr;
				if (!obj || !obj->parent) continue;
				for (auto* cell : cells) {
					auto* root = cell ? Cell3D(cell) : nullptr;
					if (!root || !g_scene || root->parent != g_scene.get() || !IsDescendantOf(obj, root)) continue;
					const auto key = GateIdentity(ref, cell, world);
					if (g_gateCut.Add(key, id) && Config::Get().verboseLog) {
						logger::info("[GateModel] selected batch={} ref={:08X} cell={:08X} center={:08X} world={:08X} peer={:08X}",
							g_gateCut.serial, id, key.cell, g_gateCut.center, key.world, key.linked);
					}
					break;
				}
			}
		}

		// Called immediately around the existing DetachChild sites. No lookups,
		// scene traversal outside the current branch, or extra detach operations.
		GateRecovery::Entry* GateBeforeDetach(GateRecovery::Batch* batch, RE::TESObjectREFR* ref,
		                                      RE::NiAVObject* obj, const std::vector<RE::TESObjectCELL*>& cells)
		{
			if (!batch || !batch->count || !ref || !obj || !obj->parent) return nullptr;
			for (std::size_t i = 0; i < batch->count; ++i) {
				auto& item = batch->entries[i];
				if (item.before.ref != ref->GetFormID() || item.before.root != reinterpret_cast<std::uintptr_t>(obj)) continue;
				for (auto* c : cells)
					if (c && c->GetFormID() == item.before.cell && c->IsAttached() && IsDescendantOf(obj, Cell3D(c))) return &item;
			}
			return nullptr;
		}

		void ConfirmGateDetach(GateRecovery::Entry* entry, RE::TESObjectREFR* ref, RE::NiAVObject* obj, GateRecovery::Origin path)
		{
			if (entry) entry->Confirm(ref->GetFormID(), entry->before.cell, reinterpret_cast<std::uintptr_t>(obj),
				!obj->parent && ref->Get3D(false) == obj && !ref->IsDisabled() && !ref->IsDeleted(), path);
		}

		void RecoverGateModels(RE::PlayerCharacter* player, GateRecovery::Batch& source)
		{
			auto pending = std::exchange(source, {});
			if (!pending.count) return;
			auto* world = player ? player->GetWorldspace() : nullptr;
			auto* center = player ? player->GetParentCell() : nullptr;
			auto* tes = RE::TES::GetSingleton();
			auto* grid = tes ? tes->gridCells : nullptr;
			const auto& cfg = Config::Get();
			const bool enabled = pending.enabled && cfg.enabled && cfg.allowCityGates && cfg.recoverColdCityGates;
			const bool match = world && center && center->IsAttached() && !center->IsInteriorCell() &&
				pending.Matches(world->GetFormID(), center->GetFormID()) && tes && TesWorldSpace(tes) == world &&
				tes->objRoot && grid && grid->cells && grid->length > 0 && grid->length <= 64;
			if (match && cfg.verboseLog) {
				g_gateFollowWorld = pending.world;
				g_gateFollowBatch = pending.serial;
				g_gateFollowAt = Clock::now() + std::chrono::seconds(2);
			}
			for (std::size_t i = 0; i < pending.count; ++i) {
				auto& entry = pending.entries[i];
				const auto& key = entry.before;
				if (match && cfg.verboseLog) g_gateFollow.Remember(key.ref);
				TraceGateModel("arrival", pending.serial, key.ref);
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(key.ref);
				std::scoped_lock lock(PortalGraphSyncMutex());
				RE::TESObjectCELL* cell = nullptr;
				bool activeCenter = false;
				if (match) {
					const auto total = static_cast<std::uint32_t>(grid->length * grid->length);
					for (std::uint32_t j = 0; j < total; ++j) {
						auto* c = grid->cells[j];
						if (!c || (c != center && c->GetFormID() != key.cell) || c->IsInteriorCell() ||
						    !c->IsAttached() || c->GetRuntimeData().worldSpace != world ||
						    !IsDescendantOf(Cell3D(c), tes->objRoot)) continue;
						if (c == center) activeCenter = true;
						if (c->GetFormID() == key.cell) cell = c;
					}
				}
				const auto current = GateIdentity(ref, cell, world);
				auto* obj = ref ? ref->Get3D(false) : nullptr;
				const auto* reason = entry.Take(current, enabled, match, activeCenter && cell, obj != nullptr, obj && obj->parent);
				if (reason || !cell || !ref || !obj || obj->parent || reinterpret_cast<std::uintptr_t>(obj) != key.root) {
					if (Config::Get().verboseLog) {
						logger::info("[GateModel] skip batch={} ref={:08X} cell={:08X} reason={}",
							pending.serial, key.ref, key.cell, reason ? reason : "changed");
					}
					continue;
				}
				auto* root = Cell3D(cell);
				AttachRef3DToCell(cell, ref);
				const bool restored = ref->Get3D(false) == obj && obj->parent && root && Cell3D(cell) == root &&
					IsDescendantOf(obj, root) && IsDescendantOf(root, tes->objRoot);
				if (Config::Get().verboseLog) {
					logger::info("[GateModel] attach batch={} ref={:08X} cell={:08X} restored={}",
						pending.serial, key.ref, key.cell, restored);
				}
				if (restored) {
					RE::NiUpdateData update{ CurrentEngineAnimTime(), RE::NiUpdateData::Flag::kNone };
					obj->Update(update);
					FlattenSubtreeMotion(obj);
				}
			}
		}

		BorrowedRecovery::Model BorrowedIdentity(RE::TESObjectREFR* ref, RE::TESObjectCELL* cell, RE::NiAVObject* obj)
		{
			using BorrowedRecovery::Kind;
			if (!ref || !cell || !obj || !cell->IsAttached() || cell->IsInteriorCell() ||
			    ref->IsDisabled() || ref->IsDeleted() || ref->GetParentCell() != cell ||
			    ref->Get3D(false) != obj || ref->As<RE::Actor>()) return {};
			auto* base = ref->GetBaseObject();
			if (!base || base->IsDeleted() || base->IsMarker()) return {};
			Kind kind{};
			switch (base->GetFormType()) {
			case RE::FormType::Activator:
				if (static_cast<RE::TESObjectACTI*>(base)->waterForm) return {};
				kind = Kind::Activator;
				break;
			case RE::FormType::MovableStatic: kind = Kind::Movable; break;
			case RE::FormType::Furniture: kind = Kind::Furniture; break;
			case RE::FormType::Container: kind = Kind::Container; break;
			case RE::FormType::Flora: kind = Kind::Flora; break;
			case RE::FormType::Door:
				if (CityGate::CandidateBase(CityGate::kTamriel, base->GetFormID())) return {};
				kind = Kind::Door;
				break;
			default: return {};
			}
			auto* space = cell->GetRuntimeData().worldSpace;
			auto* coords = cell->GetCoordinates();
			const auto pos = ref->GetPosition();
			const auto xy = ColdStatics::Coordinates(pos.x, pos.y);
			if (!space || ref->GetWorldspace() != space || !coords || !xy ||
			    !xy->Matches(coords->cellX, coords->cellY) || !std::isfinite(pos.z)) return {};
			return { space->GetFormID(), cell->GetFormID(), ref->GetFormID(), base->GetFormID(), kind,
				*xy, pos.x, pos.y, pos.z, reinterpret_cast<std::uintptr_t>(obj) };
		}

		void RecoverBorrowedModels(RE::PlayerCharacter* player, BorrowedRecovery::Pending& source)
		{
			const auto serial = source.serial;
			if (!serial) return;
			const auto started = Clock::now();
			const auto& cfg = Config::Get();
			auto* world = player ? player->GetWorldspace() : nullptr;
			auto* center = player ? player->GetParentCell() : nullptr;
			auto* tes = RE::TES::GetSingleton();
			auto* grid = tes ? tes->gridCells : nullptr;
			auto rows = source.Take(world ? world->GetFormID() : 0u, center ? center->GetFormID() : 0u,
				cfg.enabled && cfg.recoverBorrowedModels);
			if (rows.empty() || !world || !center || !tes || TesWorldSpace(tes) != world || !tes->objRoot ||
			    !grid || !grid->cells || grid->length <= 0 || grid->length > 64) {
				if (cfg.verboseLog) {
					logger::info("[BorrowedModel] skip batch={} reason=emptyOrDestination", serial);
				}
				return;
			}
			const auto n = static_cast<std::uint32_t>(grid->length * grid->length);
			const auto activeRoot = [&](RE::TESObjectCELL* cell) -> RE::NiAVObject* {
				if (!cell || cell->IsInteriorCell() || !cell->IsAttached() ||
				    cell->GetRuntimeData().worldSpace != world) return nullptr;
				auto* root = Cell3D(cell);
				return root && IsDescendantOf(root, tes->objRoot) ? root : nullptr;
			};
			{
				std::scoped_lock lock(PortalGraphSyncMutex());
				bool live = false;
				for (std::uint32_t i = 0; i < n; ++i)
					if (grid->cells[i] == center && activeRoot(center)) { live = true; break; }
				if (!live) {
					if (cfg.verboseLog) {
						logger::info("[BorrowedModel] skip batch={} reason=centerInactive", serial);
					}
					return;
				}
			}

			struct Counts { unsigned candidates{}, outside{}, changed{}, parented{}, attempted{}, restored{}; };
			std::array<Counts, BorrowedRecovery::labels.size()> totals{};
			for (const auto& key : rows) {
				const auto k = static_cast<std::size_t>(key.kind);
				auto& count = totals[k];
				++count.candidates;
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(key.ref);
				std::scoped_lock lock(PortalGraphSyncMutex());
				RE::TESObjectCELL* cell = nullptr;
				for (std::uint32_t i = 0; i < n; ++i) {
					auto* c = grid->cells[i];
					if (c && c->GetFormID() == key.cell) { cell = c; break; }
				}
				auto* root = activeRoot(cell);
				auto* obj = ref ? ref->Get3D(false) : nullptr;
				const char* result = "changed";
				if (!root) { ++count.outside; result = "inactiveCell"; }
				else if (obj && obj->parent) { ++count.parented; result = "parented"; }
				else if (obj && key.Matches(BorrowedIdentity(ref, cell, obj), root != nullptr, obj->parent != nullptr)) {
					++count.attempted;
					AttachRef3DToCell(cell, ref);
					if (ref->Get3D(false) == obj && obj->parent && activeRoot(cell) == root && IsDescendantOf(obj, root)) {
						RE::NiUpdateData update{ CurrentEngineAnimTime(), RE::NiUpdateData::Flag::kNone };
						obj->Update(update);
						FlattenSubtreeMotion(obj);
						++count.restored;
						result = "restored";
					} else {
						result = "failed";
					}
				} else ++count.changed;
				if (cfg.verboseLog && (Drawbridge::Variant(key.ref) || result == std::string_view("failed")))
					logger::info("[BorrowedModel] ref batch={} kind={} ref={:08X} base={:08X} cell={:08X} result={}",
						serial, BorrowedRecovery::labels[k], key.ref, key.base, key.cell, result);
			}
			if (cfg.verboseLog) {
				for (std::size_t i = 1; i < totals.size(); ++i) {
					const auto& c = totals[i];
					if (!c.candidates) continue;
					logger::info("[BorrowedModel] summary batch={} kind={} candidates={} inactiveCell={} changed={} parented={} "
						"attempted={} restored={} failed={}", serial, BorrowedRecovery::labels[i], c.candidates, c.outside,
						c.changed, c.parented, c.attempted, c.restored, c.attempted - c.restored);
				}
				logger::info("[BorrowedModel] end batch={} candidates={} elapsedMs={:.3f}", serial, rows.size(),
					std::chrono::duration<double, std::milli>(Clock::now() - started).count());
			}
		}

		void RestoreBorrowedPersistentFromCells(
			const std::vector<BorrowedPersistent>& a_borrowed,
			const std::vector<RE::TESObjectCELL*>& a_cells,
			bool                                   a_restoreOrigParents,
			std::vector<RE::FormID>*               a_outOwnedWithoutOrigParent,
			ColdStatics::Pending*                  a_cold = nullptr,
			GateRecovery::Batch*                   a_gates = nullptr,
			AttachmentTrace::Batch*                a_audit = nullptr,
			BorrowedRecovery::Pending*             a_models = nullptr)
		{
			if (a_borrowed.empty()) {
				return;
			}
			const auto options = RecoveryOptions();
			unsigned waterUnknown{}, trees{};
			std::vector<RE::NiAVObject*> cellRoots;
			cellRoots.reserve(a_cells.size());
			for (auto* c : a_cells) {
				if (auto* c3d = Cell3D(c)) {
					cellRoots.push_back(c3d);
				}
			}

			for (const auto& item : a_borrowed) {
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(item.refID);
				auto* obj3D = ref ? ref->Get3D(false) : nullptr;
				const auto underTargetCells = [&]() -> bool {
					if (!obj3D) {
						return false;
					}
					for (auto* root : cellRoots) {
						if (IsDescendantOf(obj3D, root)) {
							return true;
						}
					}
					return false;
				};

				if (a_restoreOrigParents && item.origParent) {
					if (obj3D && obj3D->parent && underTargetCells()) {
						RE::NiPointer<RE::NiAVObject> keep(obj3D);
						obj3D->parent->DetachChild(obj3D);
					}
					if (obj3D && obj3D->parent == nullptr && item.origParent.get() != obj3D) {
						item.origParent->AttachChild(obj3D, true);
						if (item.origParent->parent) {
							RE::NiUpdateData upd{ CurrentEngineAnimTime(), RE::NiUpdateData::Flag::kNone };
							obj3D->Update(upd);
							FlattenSubtreeMotion(obj3D);
						}
					}
					continue;
				}

				if (a_outOwnedWithoutOrigParent) {
					if (!item.origParent) {
						a_outOwnedWithoutOrigParent->push_back(item.refID);
					}
					continue;
				}

				if (obj3D && obj3D->parent && underTargetCells()) {
					// Capture branch membership before the original detach.
					auto* owner = (a_models || (a_cold && (options.trees || options.waterActivators))) ? ref->GetParentCell() : nullptr;
					const bool ownBranch = owner && !owner->IsInteriorCell() &&
						owner->cellState.get() == RE::TESObjectCELL::CellState::kAttached &&
						std::ranges::find(a_cells, owner) != a_cells.end() && IsDescendantOf(obj3D, Cell3D(owner));
					const auto model = a_models && ownBranch && !item.origParent &&
						g_scene && Cell3D(owner) && Cell3D(owner)->parent == g_scene.get() ?
						BorrowedIdentity(ref, owner, obj3D) : BorrowedRecovery::Model{};
					RE::NiPointer<RE::NiAVObject> keep(obj3D);
					auto* gateEntry = GateBeforeDetach(a_gates, ref, obj3D, a_cells);
					obj3D->parent->DetachChild(obj3D);
					ConfirmGateDetach(gateEntry, ref, obj3D, GateRecovery::Origin::Borrowed);
					ObserveDetach(a_audit, ref, obj3D, AttachmentTrace::Path::Borrowed);
					if (a_models && model.ref == item.refID)
						a_models->Confirm(model, !obj3D->parent && !ref->IsDisabled() && !ref->IsDeleted(),
							reinterpret_cast<std::uintptr_t>(ref->Get3D(false)));
					// Only remember models this exact release took off a borrowed branch.
					// A prior parent, ambient sweep, disabled ref or pre-existing orphan is out of scope.
					if (a_cold && !item.origParent && !obj3D->parent && !ref->IsDisabled() && !ref->IsDeleted()) {
						auto* base = ref->GetBaseObject();
						const auto pos = ref->GetPosition();
						auto grid = ColdStatics::Coordinates(pos.x, pos.y);
						if (!base || !grid) continue;
						if (base->Is(RE::FormType::Static) && options.statics) {
							a_cold->ids.push_back({ item.refID, base->GetFormID(), *grid });
						} else if (ownBranch && !base->Is(RE::FormType::Static)) {
							auto* coords = owner->GetCoordinates();
							auto* space = owner->GetRuntimeData().worldSpace;
							if (!space || space->GetFormID() != a_cold->world || !coords ||
							    !grid->Matches(coords->cellX, coords->cellY)) continue;
							const auto source = RecoveryIdentity(ref, owner, options);
							if (source.kind == ColdStatics::Kind::WaterActivator) {
								++waterUnknown;
								continue;
							}
							if (!source.Eligible(options, owner->GetFormID())) continue;
							a_cold->ids.push_back({ item.refID, base->GetFormID(), *grid, source });
							trees += source.kind == ColdStatics::Kind::Tree;
						}
					}
				}
			}
			if (a_cold && (options.trees || options.waterActivators) && Config::Get().verboseLog) {
				logger::info("[ColdScenery] selected center={:08X} trees={} water=0 waterUnknown={} waterMode={}",
					a_cold->center, trees, waterUnknown, options.waterActivators ? "observeOnly" : "off");
			}
		}

		// M4h: TESObjectCELL::Detach only releases temporary cell->references and leaves gridCell->loadedData->cell3D
		// intact. When IOManager::QueueRef3D attaches persistentCell refs onto our pre-attached exterior grid cells
		// during a cold interior load, any persistent ref still parented under a detached gridCell->cell3D would stay
		// stranded invisible after TES::SwitchToExterior. Sweep & unparent every non-actor persistent ref under
		// a_cells before DetachCell so FinishAttach(persistentCell) cleanly re-attaches them to the live world.
		std::uint32_t DetachStrandedPersistentFromCells(
			RE::TESWorldSpace*                     a_worldSpace,
			const std::vector<RE::TESObjectCELL*>& a_cells,
			std::vector<RE::FormID>*                a_trace = nullptr,
			ColdStatics::DeferredWater*             a_deferred = nullptr,
			ColdStatics::Pending*                   a_pending = nullptr,
			GateRecovery::Batch*                    a_gates = nullptr,
			AttachmentTrace::Batch*                 a_audit = nullptr)
		{
			if (!a_worldSpace || !a_worldSpace->persistentCell || a_cells.empty()) {
				return 0;
			}
			if (a_worldSpace->persistentCell->cellState.get() == RE::TESObjectCELL::CellState::kAttached) {
				return 0;
			}
			std::vector<RE::NiAVObject*> cellRoots;
			cellRoots.reserve(a_cells.size());
			for (auto* c : a_cells) {
				if (auto* c3d = Cell3D(c)) {
					cellRoots.push_back(c3d);
				}
			}
			if (cellRoots.empty()) {
				return 0;
			}

			std::uint32_t detached = 0;
			a_worldSpace->persistentCell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (!a_ref || a_ref->As<RE::Actor>()) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				auto* obj3D = a_ref->Get3D(false);
				if (!obj3D || !obj3D->parent) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				for (auto* root : cellRoots) {
					if (IsDescendantOf(obj3D, root)) {
						ColdStatics::Candidate surface{};
						if (a_deferred && a_pending && a_deferred->count) {
							auto* base = a_ref->GetBaseObject();
							if (base && base->Is(RE::FormType::Activator)) {
								auto* owner = a_ref->GetParentCell();
								if (owner && Cell3D(owner) == root && std::ranges::find(a_cells, owner) != a_cells.end())
									surface = WaterSurface(a_ref, owner, a_worldSpace);
							}
						}
						RE::NiPointer<RE::NiAVObject> keep(obj3D);
						auto* gateEntry = GateBeforeDetach(a_gates, a_ref, obj3D, a_cells);
						obj3D->parent->DetachChild(obj3D);
						ConfirmGateDetach(gateEntry, a_ref, obj3D, GateRecovery::Origin::Sweep);
						ObserveDetach(a_audit, a_ref, obj3D, AttachmentTrace::Path::Sweep);
						if (surface.ref && !obj3D->parent && a_ref->Get3D(false) == obj3D) {
							if (const auto hit = a_deferred->Confirm(surface, true)) {
								a_pending->ids.push_back(*hit);
								if (Config::Get().verboseLog) {
									logger::info("[SweptWater] detached batch={} ref={:08X} base={:08X} water={:08X} cell={:08X}",
										hit->sweepBatch, hit->ref, hit->base, hit->source.water, hit->source.cell);
								}
							}
						}
						if (a_trace && !obj3D->parent)
							g_staticTrace.scenery.MarkSwept(a_ref->GetFormID());
						if (a_trace && a_trace->size() < StaticTrace::kLimit) {
							auto* base = a_ref->GetBaseObject();
							if (base && base->GetFormType() == RE::FormType::Static)
								a_trace->push_back(a_ref->GetFormID());
						}
						++detached;
						break;
					}
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			return detached;
		}

		void RecoverColdStatics(RE::PlayerCharacter* player)
		{
			if (!g_coldStatics.center) return;
			const auto started = Clock::now();
			auto* world = player ? player->GetWorldspace() : nullptr;
			auto* center = player ? player->GetParentCell() : nullptr;
			auto* tes = RE::TES::GetSingleton();
			const auto& cfg = Config::Get();
			const auto expected = g_coldStatics.center;
			const auto selected = g_coldStatics.ids.size();
			const auto sweepBatch = g_coldStatics.sweepBatch;
			const bool restoreWater = sweepBatch && cfg.restoreSweptWater && cfg.deferColdWater;
			const auto options = RecoveryOptions();
			auto candidates = g_coldStatics.Take(world ? world->GetFormID() : 0u,
				center ? center->GetFormID() : 0u, cfg.enabled && (options.Any() || restoreWater));
			if (candidates.empty() || !world || !center || center->IsInteriorCell() ||
			    !tes || TesWorldSpace(tes) != world || !tes->objRoot || !tes->gridCells ||
			    !tes->gridCells->cells || !tes->gridCells->length || tes->gridCells->length > 64) {
				if (cfg.verboseLog) {
					logger::info("[ColdStatics] skipped center={:08X} arrived={:08X} candidates={} reason={}",
						expected, center ? center->GetFormID() : 0u, selected,
						!selected ? "empty" : candidates.empty() ? "destinationOrDisabled" : "inactiveGrid");
				}
				return;
			}

			// Search the current grid only. A truncated key can alias cells 65536 cells apart.
			const auto activeRoot = [&](RE::TESObjectCELL* cell) -> RE::NiAVObject* {
				if (!cell || cell->IsInteriorCell() || cell->GetRuntimeData().worldSpace != world ||
				    cell->cellState.get() != RE::TESObjectCELL::CellState::kAttached) return nullptr;
				auto* root = Cell3D(cell);
				return root && IsDescendantOf(root, tes->objRoot) ? root : nullptr;
			};
			const auto total = static_cast<std::uint32_t>(tes->gridCells->length * tes->gridCells->length);
			std::unordered_map<std::uint32_t, RE::TESObjectCELL*> cells;
			cells.reserve(total);
			{
				std::scoped_lock lock(PortalGraphSyncMutex());
				bool haveCenter = false;
				for (std::uint32_t i = 0; i < total; ++i) {
					auto* cell = tes->gridCells->cells[i];
					auto* coords = activeRoot(cell) ? cell->GetCoordinates() : nullptr;
					if (!coords || !std::in_range<std::int16_t>(coords->cellX) || !std::in_range<std::int16_t>(coords->cellY)) continue;
					cells.emplace(PackGridKey(static_cast<std::int16_t>(coords->cellX),
						static_cast<std::int16_t>(coords->cellY)), cell);
					if (cell == center) haveCenter = true;
				}
				if (!haveCenter) {
					if (cfg.verboseLog) {
						logger::info("[ColdStatics] skipped center={:08X} candidates={} reason=inactiveCenter", expected, candidates.size());
					}
					return;
				}
			}

			struct Counts
			{
				unsigned selected{}, skipped{}, outside{}, attempted{}, restored{}, failed{};
				unsigned alreadyParented{}, noModel{}, changed{}, wrongBranch{};
			};
			Counts stat{}, tree{}, water{}, sweptWater{};
			for (const auto& id : candidates) {
				const bool isTree = id.source.kind == ColdStatics::Kind::Tree;
				const bool isWater = id.source.kind == ColdStatics::Kind::WaterActivator;
				const bool fromSweep = isWater && id.sweepBatch;
				auto& count = fromSweep ? sweptWater : isTree ? tree : isWater ? water : stat;
				++count.selected;
				auto target = cells.find(PackGridKey(id.location.x, id.location.y));
				if (target == cells.end()) { ++count.outside; continue; }
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id.ref);
				auto* base = ref ? ref->GetBaseObject() : nullptr;
				if (!base || ref->IsDisabled() || ref->IsDeleted() || ref->GetWorldspace() != world) {
					++count.skipped;
					++count.changed;
					continue;
				}
				auto* cell = target->second;
				const auto current = RecoveryIdentity(ref, cell, options);
				const bool eligible = fromSweep ?
					id.MatchesSweep(WaterSurface(ref, cell, world), sweepBatch, restoreWater) :
					current == id.source && current.Eligible(options, cell->GetFormID());
				std::scoped_lock lock(PortalGraphSyncMutex());
				auto* root = activeRoot(cell);
				auto* coords = root ? cell->GetCoordinates() : nullptr;
				if (!coords || !id.location.Matches(coords->cellX, coords->cellY)) { ++count.outside; continue; }
				const auto pos = ref->GetPosition();
				auto* obj = ref->Get3D(false);
				if (!id.Matches(base->GetFormID(), ColdStatics::Coordinates(pos.x, pos.y),
				        eligible && ref->GetBaseObject() == base && !ref->IsDisabled() && !ref->IsDeleted() &&
				            ((!isTree && !isWater) || ref->GetParentCell() == cell), obj != nullptr, obj && obj->parent)) {
					++count.skipped;
					if (!obj) ++count.noModel;
					else if (obj->parent) ++count.alreadyParented;
					else ++count.changed;
					continue;
				}
				++count.attempted;
				AttachRef3DToCell(cell, ref);
				auto* attached = ref->Get3D(false);
				const bool restored = attached && attached->parent && activeRoot(cell) == root && IsDescendantOf(attached, root);
				if (fromSweep && cfg.verboseLog) {
					logger::info("[SweptWater] attach batch={} ref={:08X} base={:08X} water={:08X} cell={:08X} restored={}",
						sweepBatch, id.ref, id.base, id.source.water, id.source.cell, restored);
				} else if ((isTree || isWater) && cfg.verboseLog) {
					logger::info("[ColdScenery] kind={} ref={:08X} base={:08X} cell={:08X} water={:08X} restored={}",
						isTree ? "TREE" : "ACTI", id.ref, id.base, current.cell, current.water, restored);
				}
				if (!restored) {
					if (attached && attached->parent) ++count.wrongBranch;
					++count.failed;
					continue;
				}
				RE::NiUpdateData update{ CurrentEngineAnimTime(), RE::NiUpdateData::Flag::kNone };
				attached->Update(update);
				FlattenSubtreeMotion(attached);
				++count.restored;
			}
			if (cfg.verboseLog) {
				logger::info("[ColdStatics] center={:08X} candidates={} skipped={} outside={} attempted={} restored={} failed={} elapsedMs={:.3f} "
					"alreadyParented={} noModel={} changed={} wrongBranch={}",
					center->GetFormID(), stat.selected, stat.skipped, stat.outside, stat.attempted, stat.restored, stat.failed,
					std::chrono::duration<double, std::milli>(Clock::now() - started).count(),
					stat.alreadyParented, stat.noModel, stat.changed, stat.wrongBranch);
				const auto report = [&](const char* kind, const Counts& c) {
					logger::info("[ColdScenery] summary kind={} center={:08X} candidates={} skipped={} outside={} attempted={} "
						"restored={} failed={} alreadyParented={} noModel={} changed={} wrongBranch={}",
						kind, expected, c.selected, c.skipped, c.outside, c.attempted, c.restored, c.failed,
						c.alreadyParented, c.noModel, c.changed, c.wrongBranch);
				};
				if (options.trees) report("TREE", tree);
				if (options.waterActivators) report("ACTI", water);
				if (restoreWater) report("sweptWater", sweptWater);
			}
			TraceStaticOwnership("recovered");
		}

		[[nodiscard]] bool InstallUnloadHook()
		{
			REL::Relocation<std::uintptr_t> unload{ REL::RelocationID(13623, 13721) };
			if (!Hooks::VerifyUnloadPrologue(unload.address(), "remote: unload buffer guard")) {
				return false;
			}
			// The x64 entry is part of the plugin image. Verify the short guard
			// before publishing its continuation or installing the existing SKSE branch.
			ThresholdResumeCell = unload.address() + 9;
			SKSE::GetTrampoline().write_branch<5>(unload.address(), &ThresholdCellEntry);
			return true;
		}
	}

	extern "C" bool ThresholdProtectCell(void*, RE::TESObjectCELL* candidate)
	{
		return !candidate || KeepHeld(candidate);
	}

	bool InstallHooks()
	{
		if (g_hooksInstalled) {
			return true;
		}

		REL::Relocation<std::uintptr_t> graphSite{ REL::RelocationID(18518, 18976), REL::Relocate(0x135, 0x140) };
		REL::Relocation<std::uintptr_t> roomAttachSite{ REL::RelocationID(13171, 13316), REL::Relocate(0x4E4, 0x66B) };
		REL::Relocation<std::uintptr_t> roomFinishSite{ REL::RelocationID(13171, 13316), REL::Relocate(0x523, 0x6AA) };

		if (!Hooks::VerifyCall(graphSite.address(), REL::RelocationID(99741, 106385), "remote: room portal graph") ||
			!Hooks::VerifyCall(roomAttachSite.address(), REL::RelocationID(18518, 18976), "remote: room attach") ||
			!Hooks::VerifyCall(roomFinishSite.address(), REL::RelocationID(18594, 19063), "remote: room finish") ||
			!InstallUnloadHook()) {
			logger::error("[RemoteCell] Hook verification failed; M1 pre-attach disabled (LoadingFlow remains unaffected)");
			return false;
		}

		auto& trampoline = SKSE::GetTrampoline();
		AttachGraphHook::func = trampoline.write_call<5>(graphSite.address(), AttachGraphHook::Thunk);
		RoomAttachHook::func = trampoline.write_call<5>(roomAttachSite.address(), RoomAttachHook::Thunk);
		RoomFinishHook::func = trampoline.write_call<5>(roomFinishSite.address(), RoomFinishHook::Thunk);

		REL::Relocation<std::uintptr_t> gridReadySite{ REL::RelocationID(13172, 13317), REL::Relocate(0x104, 0xF4) };
		if (Hooks::VerifyCall(gridReadySite.address(), REL::RelocationID(15716, 15951), "remote: grid ready handover")) {
			GridReadyHook::func = trampoline.write_call<5>(gridReadySite.address(), GridReadyHook::Thunk);
			g_gridReadyHooked = true;
		}
		// SE/AE LoadCell(13620/13718) / WorldSpace::LoadCell(20026/20460) / GetLand(18513/18970) / LoadVertices(18331/18747).
		g_exteriorSupported = (!REL::Module::IsVR() && g_gridReadyHooked);

		InstallM2RenderAndCullHooks();

		g_hooksInstalled = true;
		logger::info("[RemoteCell] Installed M1+M2+R9p1 hooks (UnloadHook + AttachGraphHook + RoomAttachHook + RoomFinishHook + GridReadyHook={}, extSupported={})",
			g_gridReadyHooked, g_exteriorSupported);
		return true;
	}

	bool HooksReady() noexcept
	{
		return g_hooksInstalled;
	}

	bool ExteriorSupported() noexcept
	{
		return g_hooksInstalled && g_exteriorSupported;
	}

	bool Attachable(const RE::TESObjectCELL* a_cell)
	{
		if (!a_cell || !a_cell->IsInteriorCell()) {
			return false;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (player && a_cell == player->GetParentCell()) {
			return false;
		}
		if (a_cell == g_handedRoom || a_cell == g_roomTaken || IsPendingDetach(a_cell)) {
			return false;
		}
		const auto state = static_cast<std::uint8_t>(a_cell->cellState.get());
		// Safe states: kUnloaded(0), kDataLoaded(2), kBuilding3D(3), kUnattached(4)
		return state == 0 || state == 2 || state == 3 || state == 4;
	}

	// Both preview paths use the same two-step attachment. Lighting stays
	// separate because a room can require a geometry check before that step.
	static void AttachPreviewGraph(RE::TESObjectCELL* cell)
	{
		using Link = void (*)(RE::TESObjectCELL*, RE::NiNode*);
		using Finalize = std::uint8_t (*)(RE::TESObjectCELL*, bool);
		static REL::Relocation<Link> connect{ REL::RelocationID(18518, 18976) };
		static REL::Relocation<Finalize> commit{ REL::RelocationID(18594, 19063) };
		connect(cell, g_scene.get());
		commit(cell, true);
	}

	static void ActivatePreviewLighting(RE::TESObjectCELL* cell)
	{
		using Activate = void (*)(RE::TESObjectCELL*, bool);
		static REL::Relocation<Activate> run{ REL::RelocationID(18590, 19059) };
		run(cell, true);
	}

	bool Attach(RE::TESObjectCELL* a_cell, RE::FormID a_doorID)
	{
		if (!g_hooksInstalled || !a_cell) {
			return false;
		}
		if (g_heldCell == a_cell) {
			g_heldDoor = a_doorID;
			return true;
		}
		// M3g: never tear down an in-flight pre-attach to opportunistically switch doors;
		// rapid Attach/Release(ready=false) thrashing leaves half-loaded 3D/shaders referenced by job threads.
		if (g_heldCell && !g_ready) {
			if (Config::Get().verboseLog) {
				logger::info("[RemoteCell] Deferring switch to {} while {} is still loading",
					DescribeCell(a_cell), DescribeCell(g_heldCell));
			}
			return false;
		}
		if (g_pendingDetaches.size() >= kMaxPendingDetaches) {
			if (Config::Get().verboseLog) {
				logger::info("[RemoteCell] Waiting for {} pending EndOfFrame detach(es) before attaching {}",
					g_pendingDetaches.size(), DescribeCell(a_cell));
			}
			return false;
		}
		if (!Attachable(a_cell)) {
			return false;
		}
		if (g_heldCell) {
			Release(false);
		}

		g_scene = LightScene::Create();
		if (!g_scene) {
			return false;
		}

		auto*      worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		auto*      worldGraph = worldScene ? worldScene->GetRuntimeData().portalGraph : nullptr;
		const auto worldLights = LightScene::WorldLights();

		REL::Relocation<bool (*)(RE::TESObjectCELL*)>                loadTempData{ REL::RelocationID(18637, 19111) };

		g_attachingRemote = true;
		loadTempData(a_cell);
		AttachPreviewGraph(a_cell);
		g_attachingRemote = false;

		if (worldScene) {
			LightScene::SetScenePortalGraph(worldScene, worldGraph);
		}

		auto* cell3D = Cell3D(a_cell);
		if (!cell3D || a_cell->cellState.get() != RE::TESObjectCELL::CellState::kAttached) {
			logger::warn("[RemoteCell] Attach did not produce attached 3D for {}; rolling back", DescribeCell(a_cell));
			LightScene::Clear(g_scene.get());
			if (cell3D && cell3D->parent == g_scene.get()) {
				g_scene->DetachChild(cell3D);
				DetachCell(a_cell, true);
			}
			LightScene::Retire(std::move(g_scene));
			return false;
		}

		g_heldCell = a_cell;
		g_heldCells = { a_cell };
		g_heldIsExterior = false;
		g_heldColdExterior = false;
		g_cityGate = {};
		g_heldWorldSpace = nullptr;
		g_heldGridX = 0;
		g_heldGridY = 0;
		g_heldColdDirX = 0;
		g_heldColdDirY = 0;
		g_heldDoor = a_doorID;
		g_heldLinkedDoorID = 0;
		g_ready = false;
		g_actorsPromoted = false;
		g_attachedAt = Clock::now();
		g_quietSec = 0.0f;
		g_stuckSec = 0.0f;
		g_lastQueued = 0;
		ClearExteriorStreamingState();

		int promoted = 0;
		if (auto* loaded = a_cell->GetRuntimeData().loadedData;
		    loaded && loaded->queuedRefCount == 0 && loaded->criticalQueuedRefCount == 0) {
			promoted = PromoteActorsToHigh(a_cell);
			g_actorsPromoted = true;
		}

		ActivatePreviewLighting(a_cell);
		const int adopted = LightScene::Adopt(g_scene.get(), cell3D);

		if (worldScene) {
			const auto kept = LightScene::WorldLights();
			for (const auto& light : worldLights) {
				if (light && !LightScene::LightUnder(light.get(), cell3D) &&
					std::ranges::find(kept, light) == kept.end()) {
					LightScene::AddLightToScene(worldScene, light.get());
				}
			}
		}

		RecordInteriorQueue("attach");
		if (Config::Get().verboseLog) {
			logger::info("[RemoteCell] Pre-attaching {} via door 0x{:08X} (actorsHigh={}, adoptedLights={})",
				DescribeCell(a_cell), a_doorID, promoted, adopted);
		}
		return true;
	}

	bool HoldingCityGate() noexcept
	{
		return g_heldCell && g_heldIsExterior && g_cityGate.sourceDoor != 0;
	}

	CityGate::Link HeldCityGate() noexcept
	{
		return HoldingCityGate() ? g_cityGate : CityGate::Link{};
	}

	bool MatchesCityGate(RE::PlayerCharacter* player, RE::TESObjectREFR* door)
	{
		if (!HoldingCityGate() || !Config::Get().allowCityGates || !g_heldWorldSpace ||
		    g_heldDoor != g_cityGate.sourceDoor || g_heldLinkedDoorID != g_cityGate.linkedDoor ||
		    TesWorldSpace(RE::TES::GetSingleton()) != (player ? player->GetWorldspace() : nullptr)) return false;
		CityGate::Link key{};
		if (!CityGate::Resolve(player, door, g_heldWorldSpace, g_heldGridX, g_heldGridY, key)) return false;
		auto* linked = RE::TESForm::LookupByID<RE::TESObjectREFR>(key.linkedDoor);
		auto* root = linked ? linked->Get3D(false) : nullptr;
		return CityGate::MayOpen(key, g_cityGate, g_ready, g_heldColdExterior, root && IsUnderAnyHeldCell(root));
	}

	bool AttachExterior(RE::TESObjectREFR* a_sourceDoor, RE::TESWorldSpace* a_worldSpace, std::int16_t a_gx, std::int16_t a_gy,
	                    bool* a_startedWarmSwitch)
	{
		if (a_startedWarmSwitch) *a_startedWarmSwitch = false;
		if (!ExteriorSupported() || !a_sourceDoor || !a_worldSpace) {
			return false;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* hostCell = player ? player->GetParentCell() : nullptr;
		if (!hostCell) return false;
		const bool cityGate = !hostCell->IsInteriorCell();
		CityGate::Link gate{};
		if (cityGate && (!Config::Get().allowCityGates ||
		    !CityGate::Resolve(player, a_sourceDoor, a_worldSpace, a_gx, a_gy, gate) ||
		    TesWorldSpace(RE::TES::GetSingleton()) != player->GetWorldspace())) return false;
		// Resolve linked exterior door & outward direction before checking reuse so opposite-facing doors
		// sharing the same exterior grid cell (e.g. Jorrvaskr east/west exits) each get their own forward ring
		// on cold interior loads where LandLOD/DistantRefLOD are unavailable.
		RE::FormID   linkedDoorID = 0;
		RE::NiPoint3 linkedDoorPos{};
		bool         hasLinkedPos = false;
		float        outDirX = 0.0f;
		float        outDirY = 0.0f;
		bool         hasOutDir = false;
		if (auto* tp = a_sourceDoor->extraList.GetByType<RE::ExtraTeleport>(); tp && tp->teleportData) {
			if (std::isfinite(tp->teleportData->position.x) && std::isfinite(tp->teleportData->position.y) && std::isfinite(tp->teleportData->position.z)) {
				linkedDoorPos = tp->teleportData->position;
				hasLinkedPos = true;
			}
			if (auto linked = tp->teleportData->linkedDoor.get()) {
				linkedDoorID = linked->GetFormID();
				const auto lpos = linked->GetPosition();
				if (hasLinkedPos && std::isfinite(lpos.x) && std::isfinite(lpos.y)) {
					const float dx = linkedDoorPos.x - lpos.x;
					const float dy = linkedDoorPos.y - lpos.y;
					if (dx * dx + dy * dy > 1.0f) {
						outDirX = dx;
						outDirY = dy;
						hasOutDir = true;
					}
				}
			}
			if (!hasOutDir && std::isfinite(tp->teleportData->rotation.z)) {
				outDirX = std::sin(tp->teleportData->rotation.z);
				outDirY = std::cos(tp->teleportData->rotation.z);
				hasOutDir = true;
			}
		}

		auto*      tesForCold = RE::TES::GetSingleton();
		const bool coldExteriorLoad = (!tesForCold || TesWorldSpace(tesForCold) != a_worldSpace);
		if (cityGate && (!coldExteriorLoad || linkedDoorID != gate.linkedDoor)) return false;
		std::int8_t wantColdDirX = 0;
		std::int8_t wantColdDirY = 0;
		if (coldExteriorLoad && hasOutDir) {
			if (std::abs(outDirX) >= std::abs(outDirY)) {
				wantColdDirX = (outDirX >= 0.0f) ? 2 : -2;
			} else {
				wantColdDirY = (outDirY >= 0.0f) ? 2 : -2;
			}
		}

		const RE::FormID doorID = a_sourceDoor->GetFormID();
		const bool       coldDirMatches = (!coldExteriorLoad || (g_heldColdDirX == wantColdDirX && g_heldColdDirY == wantColdDirY));
		if (g_heldCell && g_heldIsExterior && g_heldWorldSpace == a_worldSpace && coldDirMatches && gate == g_cityGate &&
		    (g_heldDoor == doorID || (g_heldGridX == a_gx && g_heldGridY == a_gy))) {
			g_heldDoor = doorID;
			return true;
		}
		if (g_heldCell && !g_ready) {
			if (Config::Get().verboseLog) {
				logger::info("[RemoteCell] Deferring exterior switch ({},{}) while {} is still loading",
					a_gx, a_gy, DescribeCell(g_heldCell));
			}
			return false;
		}
		// Ensure room for a 3x3 block in pending detach backpressure and wait for any draining exterior
		// block to finish detaching cleanly at EndOfFrame so we never attach a partial (<9 cell) block.
		const bool hasPendingExteriorDetach = std::ranges::any_of(g_pendingDetaches, [](const PendingDetach& a_p) {
			return a_p.cell && !a_p.cell->IsInteriorCell();
		});
		if (hasPendingExteriorDetach || g_pendingDetaches.size() >= kMaxPendingDetaches) {
			if (Config::Get().verboseLog) {
				logger::info("[RemoteCell] Waiting for {} pending EndOfFrame detach(es) (extPending={}) before exterior attach",
					g_pendingDetaches.size(), hasPendingExteriorDetach);
			}
			return false;
		}

		auto* dh = RE::TESDataHandler::GetSingleton();
		if (!dh) {
			return false;
		}

		if (g_heldCell) {
			const bool wasExt = g_heldIsExterior;
			// Capture the actual switch before Release clears the previous block.
			// This signal does not depend on the scenery probe or the GPU options.
			if (a_startedWarmSwitch) {
				*a_startedWarmSwitch = wasExt && !coldExteriorLoad && !g_heldColdExterior &&
				                       g_heldWorldSpace == a_worldSpace && g_heldDoor && g_heldDoor != doorID;
			}
			g_switchWatch = {};
			if (wasExt && g_heldWorldSpace == a_worldSpace && Config::Get().gpuMotionProbe &&
			    g_previewScenery.selected && g_previewScenery.center == g_heldCell->GetFormID()) {
				g_switchWatch = { g_previewScenery, hostCell->GetFormID(), doorID, Clock::now() };
				TraceScenery(g_switchWatch.sample, "switchOut");
			}
			Release(false);
			// M4h: Switching between overlapping exterior blocks queues deferred EndOfFrame detaches for the
			// previous block; wait cleanly for them to drain instead of immediately failing on IsPendingDetach.
			if (wasExt && std::ranges::any_of(g_pendingDetaches, [](const PendingDetach& a_p) {
					return a_p.cell && !a_p.cell->IsInteriorCell();
				})) {
				return false;
			}
		}

		g_scene = LightScene::Create();
		if (!g_scene) {
			return false;
		}

		auto*      worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		auto*      worldGraph = worldScene ? worldScene->GetRuntimeData().portalGraph : nullptr;
		const auto worldLights = LightScene::WorldLights();

		// SE/AE IDs (guarded by ExteriorSupported()):
		//   13620/13718: TESDataHandler::LoadCell(dh, x, y, ws, allowCreate) -- used only with allowCreate=false to peek cellMap
		//   20026/20460: TESWorldSpace::LoadCell(ws, x, y) -- authoritative exterior cell loader (creates missing cells, iterates
		//          worldSpace->sourceFiles from Skyrim.esm through all plugins, loads temp REFRs + LAND, sets 0x10 cleanly)
		//   18513/18970: TESObjectCELL::GetLand(cell)
		//   18331/18747: TESObjectLAND::LoadVertices(land, load, build3D)
		// NOTE: Never call TESObjectCELL::LoadTempData (SE 18637 / AE 19111) directly on cold exterior cell stubs: stubs created by
		// late patch plugins only list that patch in cell->sourceFiles (omitting Skyrim.esm) yet still set cellFlags |= 0x10,
		// poisoning TESWorldSpace::LoadCell into skipping Skyrim.esm static buildings even after walking outside.
		REL::Relocation<RE::TESObjectCELL* (*)(RE::TESDataHandler*, std::int16_t, std::int16_t, RE::TESWorldSpace*, bool)> peekCell{ REL::RelocationID(13620, 13718) };
		REL::Relocation<RE::TESObjectCELL* (*)(RE::TESWorldSpace*, std::int16_t, std::int16_t)>                            wsLoadCell{ REL::RelocationID(20026, 20460) };
		REL::Relocation<RE::TESObjectLAND* (*)(RE::TESObjectCELL*)>                                                        getLand{ REL::RelocationID(18513, 18970) };
		REL::Relocation<bool (*)(RE::TESObjectLAND*, bool, bool)>                                                          loadVertices{ REL::RelocationID(18331, 18747) };

		// Center cell (0,0) first so g_heldCells[0] is always the arrival door's cell.
		std::vector<std::pair<std::int16_t, std::int16_t>> offsets{
			{ 0, 0 },
			{ -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 },
			{ -1, -1 }, { 1, -1 }, { -1, 1 }, { 1, 1 }
		};
		if (wantColdDirX != 0) {
			// Append 3 forward cells at distance 2 in the exterior door's outward view direction so cold interior
			// loads (where LandLOD/DistantRefLOD do not exist yet) still show city districts across the plaza.
			const std::int16_t fx = wantColdDirX;
			offsets.push_back({ fx, 0 });
			offsets.push_back({ fx, -1 });
			offsets.push_back({ fx, 1 });
		} else if (wantColdDirY != 0) {
			const std::int16_t fy = wantColdDirY;
			offsets.push_back({ 0, fy });
			offsets.push_back({ -1, fy });
			offsets.push_back({ 1, fy });
		}

		const auto isAttachableState = [](std::uint8_t a_st) noexcept {
			return a_st == 0 || a_st == 2 || a_st == 3 || a_st == 4;
		};

		std::vector<RE::TESObjectCELL*>              attachedCells;
		std::unordered_set<const RE::TESObjectCELL*> seenCells;
		int                                          landsBuilt = 0;
		int                                          skippedCells = 0;
		g_inFlightAttachCells.clear();

		for (std::size_t idx = 0; idx < offsets.size(); ++idx) {
			const int cx32 = static_cast<int>(a_gx) + static_cast<int>(offsets[idx].first);
			const int cy32 = static_cast<int>(a_gy) + static_cast<int>(offsets[idx].second);
			if (cx32 < -32768 || cx32 > 32767 || cy32 < -32768 || cy32 > 32767) {
				++skippedCells;
				if (idx == 0) {
					break;
				}
				continue;
			}
			const auto cx = static_cast<std::int16_t>(cx32);
			const auto cy = static_cast<std::int16_t>(cy32);
			if (auto* existing = peekCell(dh, cx, cy, a_worldSpace, false)) {
				const auto preState = static_cast<std::uint8_t>(existing->cellState.get());
				if ((cityGate && existing->GetRuntimeData().worldSpace != a_worldSpace) ||
				    existing->IsInteriorCell() || seenCells.contains(existing) ||
				    IsPendingDetach(existing) || IsHandedExterior(existing) ||
				    existing == g_handedRoom || existing == g_roomTaken || existing == hostCell ||
				    !isAttachableState(preState)) {
					++skippedCells;
					if (idx == 0) {
						break;
					}
					continue;
				}
			}

			g_attachingRemote = true;
			auto* cell = wsLoadCell(a_worldSpace, cx, cy);
			g_attachingRemote = false;
			if (!cell || cell->IsInteriorCell() || (cityGate && cell->GetRuntimeData().worldSpace != a_worldSpace) ||
			    !seenCells.insert(cell).second) {
				++skippedCells;
				if (idx == 0) {
					break;
				}
				continue;
			}
			if (IsPendingDetach(cell) || IsHandedExterior(cell) || cell == g_handedRoom || cell == g_roomTaken || cell == hostCell) {
				++skippedCells;
				if (idx == 0) {
					break;
				}
				continue;
			}
			const auto state = static_cast<std::uint8_t>(cell->cellState.get());
			if (!isAttachableState(state)) {
				++skippedCells;
				if (idx == 0) {
					break;
				}
				continue;
			}

			g_inFlightAttachCells.push_back(cell);
			g_attachingRemote = true;
			AttachPreviewGraph(cell);
			g_attachingRemote = false;

			if (auto* land = getLand(cell)) {
				if (loadVertices(land, true, true)) {
					++landsBuilt;
				}
			}

			auto* c3d = Cell3D(cell);
			if (c3d && cell->cellState.get() == RE::TESObjectCELL::CellState::kAttached && c3d->parent == g_scene.get()) {
				ActivatePreviewLighting(cell);
				StillExteriorLooseObjects(cell);
				attachedCells.push_back(cell);
			} else {
				g_inFlightAttachCells.pop_back();
				++skippedCells;
				if (c3d && c3d->parent == g_scene.get()) {
					RE::NiPointer<RE::NiAVObject> keep(c3d);
					g_scene->DetachChild(c3d);
					DetachCell(cell, true);
				}
				if (idx == 0) {
					break;
				}
			}
		}

		if (worldScene) {
			LightScene::SetScenePortalGraph(worldScene, worldGraph);
		}

		if (attachedCells.empty()) {
			g_inFlightAttachCells.clear();
			logger::warn("[RemoteCell] AttachExterior failed to attach center cell ({},{}) in '{}'; rolling back",
				a_gx, a_gy, a_worldSpace->GetFormEditorID() ? a_worldSpace->GetFormEditorID() : "unnamed");
			RestoreLooseCollisions();
			LightScene::Clear(g_scene.get());
			LightScene::Retire(std::move(g_scene));
			return false;
		}

		g_heldCells = std::move(attachedCells);
		g_inFlightAttachCells.clear();
		g_heldCell = g_heldCells.front();
		g_heldIsExterior = true;
		g_heldColdExterior = coldExteriorLoad;
		g_cityGate = gate;
		if (cityGate && Config::Get().verboseLog) {
			logger::info("[CityGate] preview door={:08X} linked={:08X} from={:08X} to={:08X} grid=({},{}) center={:08X} cells={}",
				gate.sourceDoor, gate.linkedDoor, gate.sourceWorld, gate.destinationWorld, gate.x, gate.y,
				g_heldCell->GetFormID(), g_heldCells.size());
		}
		g_heldWorldSpace = a_worldSpace;
		g_previewScenery.Start(++g_scenerySerial, a_worldSpace->GetFormID(), g_heldCell->GetFormID(), doorID, coldExteriorLoad);
		g_heldGridX = a_gx;
		g_heldGridY = a_gy;
		g_heldColdDirX = wantColdDirX;
		g_heldColdDirY = wantColdDirY;
		g_heldDoor = doorID;
		g_heldLinkedDoorID = linkedDoorID;
		g_ready = false;
		g_actorsPromoted = false;
		g_attachedAt = Clock::now();
		g_quietSec = 0.0f;
		g_stuckSec = 0.0f;
		g_lastQueued = 0;

		if (cityGate) {
			TraceGateModel("sourcePreview", g_previewScenery.serial, doorID);
			TraceGateModel("linkedPreview", g_previewScenery.serial, linkedDoorID);
		}
		CollectExteriorPersistentRefs(a_worldSpace, linkedDoorID, g_previewScenery.serial);
		PreRestoreExteriorFloors();
		if (cityGate) GateDistance::Start(DistanceKey(), g_heldWorldSpace);

		int adoptedLights = 0;
		for (auto* cell : g_heldCells) {
			if (auto* c3d = Cell3D(cell)) {
				adoptedLights += LightScene::Adopt(g_scene.get(), c3d);
			}
		}

		if (worldScene) {
			const auto kept = LightScene::WorldLights();
			for (const auto& light : worldLights) {
				if (!light) {
					continue;
				}
				bool belongsToHeld = false;
				for (auto* cell : g_heldCells) {
					if (auto* c3d = Cell3D(cell); c3d && LightScene::LightUnder(light.get(), c3d)) {
						belongsToHeld = true;
						break;
					}
				}
				if (!belongsToHeld && std::ranges::find(kept, light) == kept.end()) {
					LightScene::AddLightToScene(worldScene, light.get());
				}
			}
		}

		if (Config::Get().verboseLog) {
			logger::info("[RemoteCell] Pre-attaching EXTERIOR '{}' grid ({},{}) center {} via door 0x{:08X} (cells={}/{}, skipped={}, cold={}, lands={}, adoptedLights={})",
				a_worldSpace->GetFormEditorID() ? a_worldSpace->GetFormEditorID() : "unnamed",
				a_gx, a_gy, DescribeCell(g_heldCell), doorID, g_heldCells.size(), offsets.size(), skippedCells, coldExteriorLoad, landsBuilt, adoptedLights);
		}
		return true;
	}

	void ObserveSwitchFallback(RE::FormID a_host, RE::FormID a_door)
	{
		auto& watch = g_switchWatch;
		const auto now = Clock::now();
		if (!watch.door || watch.host != a_host || watch.door != a_door || !Config::Get().gpuMotionProbe ||
		    now - watch.started > std::chrono::seconds(5)) {
			watch = {};
			return;
		}
		if (watch.activated != Clock::time_point{}) return;
		watch.activated = now;
		logger::info("[SwitchTrace] fallback batch={} door={:08X} host={:08X} elapsedMs={} pending={}",
			watch.sample.serial, a_door, a_host, std::chrono::duration_cast<std::chrono::milliseconds>(now - watch.started).count(),
			g_pendingDetaches.size());
	}

	static void CheckSwitchArrival()
	{
		auto& watch = g_switchWatch;
		if (!watch.door) return;
		const auto now = Clock::now();
		const bool activated = watch.activated != Clock::time_point{};
		if (!Config::Get().gpuMotionProbe || now - watch.started > std::chrono::seconds(activated ? 30 : 5)) {
			watch = {};
			return;
		}
		if (!activated) return;
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* cell = player ? player->GetParentCell() : nullptr;
		if (!cell) return;
		if (cell->IsInteriorCell()) {
			if (watch.outside != Clock::time_point{} || cell->GetFormID() != watch.host) watch = {};
			return;
		}
		auto* world = player->GetWorldspace();
		if (!world || world->GetFormID() != watch.sample.world) {
			watch = {};
			return;
		}
		if (watch.outside == Clock::time_point{}) watch.outside = now;
		if (now - watch.outside < std::chrono::seconds(2)) return;
		auto* ui = RE::UI::GetSingleton();
		if ((ui && ui->GameIsPaused()) || cell->cellState.get() != RE::TESObjectCELL::CellState::kAttached) return;
		logger::info("[SwitchTrace] arrived batch={} door={:08X} playerCell={:08X} priorCenter={:08X}",
			watch.sample.serial, watch.door, cell->GetFormID(), watch.sample.center);
		TraceScenery(watch.sample, "fallbackArrived");
		watch = {};
	}

	void CancelGateFallback() noexcept
	{
		g_hostGate = {};
	}

	void ObserveGateTransition(const LoadingFlowTransitionEvent& event)
	{
		using GateFallback::Phase;
		auto& watch = g_hostGate.watch;
		if (!watch.serial) return;
		if (event.structSize < sizeof(LoadingFlowTransitionEvent)) {
			CancelGateFallback();
			return;
		}
		if (event.eventType == kLF_Event_MenuSuppressed) return;
		const auto serial = watch.serial;
		const auto next = event.eventType == kLF_Event_Armed ? Phase::Armed :
			event.eventType == kLF_Event_Cut ? Phase::Cut : Phase::Idle;
		const bool matched = watch.Advance(next, event.doorFormID, event.fromCellFormID, event.destCellFormID, Clock::now());
		if (Config::Get().verboseLog) {
			logger::info("[GateFallback] event batch={} type={} door={:08X} from={:08X} dest={:08X} matched={}",
				serial, event.eventType, event.doorFormID, event.fromCellFormID, event.destCellFormID, matched);
		}
		if (!matched) CancelGateFallback();
	}

	static void CheckGateFallback()
	{
		auto& watch = g_hostGate.watch;
		if (!watch.serial) return;
		const auto now = Clock::now();
		const auto& cfg = Config::Get();
		if (now >= watch.expires || !cfg.enabled || !cfg.allowCityGates || !cfg.recoverCityGateFallback) {
			if (cfg.verboseLog) {
				logger::info("[GateFallback] discard batch={} reason=expiredOrDisabled", watch.serial);
			}
			CancelGateFallback();
			return;
		}
		if (watch.phase != GateFallback::Phase::Cut) return;
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* cell = player ? player->GetParentCell() : nullptr;
		auto* world = player ? player->GetWorldspace() : nullptr;
		auto* ui = RE::UI::GetSingleton();
		if (!cell || !world || !ui || ui->GameIsPaused()) return;
		auto* tes = RE::TES::GetSingleton();
		auto* grid = tes ? tes->gridCells : nullptr;
		bool active = false;
		if (tes && TesWorldSpace(tes) == world && tes->objRoot && grid && grid->cells &&
		    grid->length > 0 && grid->length <= 64 && !cell->IsInteriorCell() && cell->IsAttached() &&
		    cell->GetRuntimeData().worldSpace == world) {
			std::scoped_lock lock(PortalGraphSyncMutex());
			const auto n = static_cast<std::uint32_t>(grid->length * grid->length);
			for (std::uint32_t i = 0; i < n; ++i) {
				if (grid->cells[i] == cell) { active = IsDescendantOf(Cell3D(cell), tes->objRoot); break; }
			}
		}
		const auto serial = watch.serial;
		if (!watch.Consume(world->GetFormID(), cell->GetFormID(), active, now)) {
			if (!watch.serial) {
				if (cfg.verboseLog) {
					logger::info("[GateFallback] discard batch={} reason=destination", serial);
				}
				CancelGateFallback();
			}
			return;
		}
		auto host = std::exchange(g_hostGate, {});
		if (cfg.verboseLog) {
			logger::info("[GateFallback] arrived batch={} world={:08X} center={:08X} gates={} borrowed={}",
				serial, world->GetFormID(), cell->GetFormID(), host.gates.count, host.models.rows.size());
		}
		TraceScenery(host.scenery, "hostArrived");
		RecoverGateModels(player, host.gates);
		if (host.models.serial) {
			if (cfg.verboseLog) {
				logger::info("[BorrowedModel] selected batch={} world={:08X} center={:08X} candidates={}",
					serial, host.models.world, host.models.center, host.models.rows.size());
			}
			RecoverBorrowedModels(player, host.models);
		}
		TraceScenery(host.scenery, "hostRecovered");
		if (cfg.gpuMotionProbe && Drawbridge::Exit(host.scenery.world, host.scenery.center, host.scenery.previewDoor)) {
			g_bridgeWatch = host.scenery;
			g_bridgeCheck = now + std::chrono::seconds(2);
			g_bridgeExpiry = now + std::chrono::seconds(90);
		}
	}

	namespace
	{
		// Pure Havok queries shared by unified preview physics (zero cell/door hardcoding).
		struct PreviewGround
		{
			static RE::hkpWorld* World(RE::bhkWorld* w) noexcept
			{
				return w ? static_cast<RE::hkpWorld*>(w->referencedObject.get()) : nullptr;
			}

			static bool Support(RE::bhkCharacterController* cc) noexcept
			{
				return cc->surfaceInfo.supportedState.get() == RE::hkpSurfaceInfo::SupportedState::kSupported;
			}

			static bool Ground(RE::bhkCharacterController* cc) noexcept
			{
				return cc->context.currentState == RE::hkpCharacterStateType::kOnGround;
			}

			static bool Grounded(RE::Actor* a, RE::bhkCharacterController* cc) noexcept
			{
				return Support(cc) && Ground(cc) && !a->IsInMidair();
			}

			struct StreetRays
			{
				unsigned noHit{}, blocked{}, steep{}, edge{};
			};

			struct Hit
			{
				float dz{ std::numeric_limits<float>::quiet_NaN() }, normalZ{};
				RE::COL_LAYER layer{};
				std::size_t shape{};
				const RE::hkpCollidable* root{};

				bool Structure() const noexcept
				{
					return layer == RE::COL_LAYER::kStatic || layer == RE::COL_LAYER::kGround ||
					       layer == RE::COL_LAYER::kStairHelper;
				}
			};

			static Hit Down(RE::bhkWorld* w, RE::NiPoint3 p, float dx, std::uint32_t filter, float up, float down)
			{
				const float scale = RE::bhkWorld::GetWorldScale();
				if (!std::isfinite(scale) || scale <= 0) return {};
				RE::bhkPickData pick{};
				pick.rayInput.from = RE::hkVector4((p.x + dx) * scale, p.y * scale, (p.z + up) * scale, 0.f);
				pick.rayInput.to = RE::hkVector4((p.x + dx) * scale, p.y * scale, (p.z - down) * scale, 0.f);
				pick.ray = RE::hkVector4(0.f, 0.f, -(up + down) * scale, 0.f);
				pick.rayInput.filterInfo = filter;
				if (!w->PickObject(pick) || !pick.rayOutput.HasHit()) return {};
				const auto* hit = pick.rayOutput.rootCollidable;
				if (!hit) return {};
				return { up - (up + down) * pick.rayOutput.hitFraction, pick.rayOutput.normal.quad.m128_f32[2],
					hit->GetCollisionLayer(), std::hash<const void*>{}(hit), hit };
			}

			static float Floor(RE::bhkWorld* w, RE::NiPoint3 p, float dx, std::uint32_t filter,
				StreetRays* streetProbe = nullptr, Hit* sample = nullptr)
			{
				constexpr float miss = std::numeric_limits<float>::quiet_NaN();
				const float initUp = streetProbe ? 24.f : 12.f;
				const float down = streetProbe ? (sample ? 320.f : 40.f) : 20.f;
				float curUp = initUp;
				Hit hit{};
				for (int attempt = 0; attempt < (streetProbe ? 4 : 1); ++attempt) {
					if (curUp <= -down + 1.f) break;
					hit = Down(w, p, dx, filter, curUp, down);
					if (!std::isfinite(hit.dz)) break;
					const auto layer = hit.layer;
					const bool walkable = layer == RE::COL_LAYER::kStatic || layer == RE::COL_LAYER::kTerrain ||
					                      layer == RE::COL_LAYER::kGround || (streetProbe && layer == RE::COL_LAYER::kStairHelper);
					if (walkable) break;
					// Pass through non-walkable blockers (e.g. nearby NPCs on kBipedNoCC or clutter)
					// to sample the real structural floor underneath.
					curUp = hit.dz - 4.f;
				}
				if (sample) *sample = hit;
				if (!std::isfinite(hit.dz)) {
					if (streetProbe) ++streetProbe->noHit;
					return miss;
				}
				const auto layer = hit.layer;
				if (layer != RE::COL_LAYER::kStatic && layer != RE::COL_LAYER::kTerrain &&
				    layer != RE::COL_LAYER::kGround && !(streetProbe && layer == RE::COL_LAYER::kStairHelper)) {
					if (streetProbe) ++streetProbe->blocked;
					return miss;
				}
				if (!(hit.normalZ >= (streetProbe ? .70f : .90f)) || (streetProbe && hit.normalZ > 1.001f)) {
					if (streetProbe) ++streetProbe->steep;
					return miss;
				}
				return hit.dz;
			}

			static bool MatchesLiveStatic(RE::bhkWorld* world, RE::TESObjectREFR* ref, const RE::hkpCollidable* hit)
			{
				const auto* expected = World(world);
				if (!expected || !ref || !hit) return false;
				std::unique_lock lock(PortalGraphSyncMutex(), std::try_to_lock);
				if (!lock.owns_lock()) return false;
				auto* root = ref->Get3D(false);
				if (!root) return false;
				bool matched = false;
				RE::BSVisit::TraverseScenegraphObjects(root, [&](RE::NiAVObject* obj) {
					auto* col = obj->collisionObject.get();
					auto* bhk = col ? netimmerse_cast<RE::bhkNiCollisionObject*>(col) : nullptr;
					if (!bhk || !bhk->body) return RE::BSVisit::BSVisitControl::kContinue;
					const auto* body = static_cast<const RE::hkpWorldObject*>(bhk->body->referencedObject.get());
					if (!body || body->world != expected || hit != &body->collidable)
						return RE::BSVisit::BSVisitControl::kContinue;
					const auto* rigid = bhk->body->AsBhkRigidBody() ? static_cast<const RE::hkpRigidBody*>(body) : nullptr;
					if (rigid && body->collidable.shape && rigid->motion.type.get() == RE::hkpMotion::MotionType::kFixed) {
						matched = true;
						return RE::BSVisit::BSVisitControl::kStop;
					}
					return RE::BSVisit::BSVisitControl::kContinue;
				});
				return matched;
			}
		};

		// Universal loose-item safety monitor for any merged interior room preview.
		struct RoomItemWindow
		{
			static constexpr std::size_t limit = 768;
			std::array<PreviewPhysics::LooseTrack, limit> rows{};
			std::size_t count{};
			unsigned pass{};

			enum class Result { retry, unsafe, ok, modelOnly };
			Result Sample(RE::TESObjectCELL* cell, unsigned batch)
			{
				if (!batch || !cell || !cell->IsInteriorCell() || !cell->IsAttached()) return Result::unsafe;
				const auto* loaded = cell->GetRuntimeData().loadedData;
				if (!loaded) return Result::unsafe;
				const int queued = loaded->queuedRefCount;
				const int critical = loaded->criticalQueuedRefCount;
				std::array<RE::NiPointer<RE::TESObjectREFR>, limit> refs{};
				std::size_t seen{}, overflow{};
				cell->ForEachReference([&](RE::TESObjectREFR* ref) {
					constexpr auto more = RE::BSContainer::ForEachResult::kContinue;
					if (!ref || ref->GetFormType() != RE::FormType::Reference ||
					    !IsMovablePhysicsRef(ref) || ref->IsDisabled() || ref->IsDeleted() ||
					    ref->GetParentCell() != cell || !ref->GetFormID()) return more;
					if (seen < refs.size()) refs[seen++].reset(ref);
					else ++overflow;
					return more;
				});
				if (seen == 0 && count == 0) {
					++pass;
					return Result::ok;
				}
				std::array<bool, limit> present{};
				unsigned paired{}, moved{}, modelPairs{}, modelMoved{}, invalid{};
				float largest = -1.f;
				RE::FormID top{};
				{
					std::unique_lock lock(PortalGraphSyncMutex(), std::defer_lock);
					auto* root = queued == 0 && critical == 0 && lock.try_lock() ? Cell3D(cell) : nullptr;
					if (!lock.owns_lock()) return Result::retry;
					++pass;
					if (root && (!std::isfinite(root->world.scale) || std::abs(root->world.scale) < 0.001f)) root = nullptr;
					const auto toRoom = root ? root->world.Invert() : RE::NiTransform{};
					for (std::size_t n = 0; n < seen; ++n) {
						auto* ref = refs[n].get();
						auto* base = ref->GetBaseObject();
						if (!base || !base->GetFormID() || ref->GetParentCell() != cell ||
						    ref->IsDisabled() || ref->IsDeleted()) continue;
						const auto id = ref->GetFormID();
						std::size_t i{};
						while (i < count && (rows[i].ref != id || rows[i].base != base->GetFormID())) ++i;
						if (i == count) {
							if (count == limit) { ++overflow; continue; }
							rows[count++] = { id, base->GetFormID() };
						}
						if (present[i]) continue;
						present[i] = true;
						auto& row = rows[i];
						const auto p = ref->GetPosition();
						PreviewPhysics::LoosePosition data{ p.x, p.y, p.z, true }, model{};
						if (root) {
							auto* obj = ref->Get3D(false);
							if (obj && obj->parent && IsDescendantOf(obj, root)) {
								const auto local = toRoom * obj->world.translate;
								model = { local.x, local.y, local.z, true };
							}
						}
						if (!data.Finite() || (model.valid && !model.Finite())) ++invalid;
						const bool dataPair = row.data.Finite() && data.Finite();
						const bool modelPair = row.model.Finite() && model.Finite();
						const float d = row.Travel(row.data, data);
						const float m = row.Travel(row.model, model);
						if ((dataPair && d < 0.f) || (modelPair && m < 0.f)) ++invalid;
						if (m >= 64.f && !dataPair) ++invalid;
						paired += d >= 0.f;
						modelPairs += m >= 0.f;
						moved += d >= 64.f;
						modelMoved += m >= 64.f;
						if (const float distance = std::max(d, m); distance > largest) {
							largest = distance;
							top = id;
						}
					}
				}
				std::size_t keep{};
				for (std::size_t i = 0; i < count; ++i)
					if (present[i]) rows[keep++] = rows[i];
				count = keep;
				const bool comparable = count == 0 || (pass == 1
					? std::any_of(rows.begin(), rows.begin() + count, [](const auto& r) { return r.model.Finite(); })
					: (paired && modelPairs));
				using Trial = PreviewPhysics::InnStep;
				const Trial::ItemCheck check{ moved, modelMoved, largest, invalid != 0, overflow != 0, comparable };
				const auto action = check.Decide(true);
				if (action == Trial::ItemAction::stop) {
					logger::warn("[RoomPhysics] items stop batch={} cell={:08X} seen={} moved={} modelMoved={} top={:08X} largest={:.1f} overflow={} invalid={}",
						batch, cell->GetFormID(), seen, moved, modelMoved, top, largest, overflow, invalid);
					return Result::unsafe;
				}
				if (action == Trial::ItemAction::reportModel) return Result::modelOnly;
				return Result::ok;
			}
		};

		// Unified merged interior physics stepper (all Exterior->Interior and Interior->Interior doors).
		struct RoomPreview
		{
			using Trial = PreviewPhysics::InnStep;
			Trial trial{};
			RoomItemWindow items{};
			Clock::time_point nextCheck{};
			unsigned batch{}, warnings{}, retries{};
			RE::FormID openDoor{};

			static Trial::Worlds ReadWorlds(RE::bhkWorld* room, RE::bhkWorld* host, bool allowOff = false)
			{
				if (!room || !host || room == host || (!allowOff && !room->toggleCollision)) return {};
				const auto* a = static_cast<const RE::hkpWorld*>(room->referencedObject.get());
				const auto* b = static_cast<const RE::hkpWorld*>(host->referencedObject.get());
				if (!a || !b || a == b) return {};
				return { std::hash<const void*>{}(a), std::hash<const void*>{}(b),
				         a->dynamicsStepInfo.stepInfo.endTime, b->dynamicsStepInfo.stepInfo.endTime };
			}

			void Start(RE::TESObjectREFR* door)
			{
				static unsigned sequence{};
				*this = {};
				const auto cfg = Config::Get();
				const bool baseRoute = cfg.enabled && cfg.enableLiveDoorway && cfg.previewPhysics &&
					REL::Module::get().version() == REL::Version{ 1, 5, 97, 0 } &&
					door && !g_heldIsExterior && !HoldingCityGate() &&
					g_heldCell && g_heldCell->IsInteriorCell();
				if (!baseRoute) {
					return;
				}
				const auto* m = DoorGeometry::ActiveMapping();
				auto* player = RE::PlayerCharacter::GetSingleton();
				auto* host = player ? player->GetParentCell() : nullptr;
				const bool hostValid = host && host->IsAttached() && host->GetRuntimeData().loadedData &&
					host != g_heldCell && player->GetParentCell() == host;
				auto* doorRef = (m && m->valid && m->sourceDoorID) ? RE::TESForm::LookupByID<RE::TESObjectREFR>(m->sourceDoorID) : nullptr;
				const bool doorInHost = hostValid && doorRef && doorRef->GetParentCell() == host &&
					!doorRef->IsDisabled() && !doorRef->IsDeleted();
				auto* tp = doorInHost ? doorRef->extraList.GetByType<RE::ExtraTeleport>() : nullptr;
				const auto peer = (tp && tp->teleportData) ? tp->teleportData->linkedDoor.get() : RE::NiPointer<RE::TESObjectREFR>{};
				const bool peerMatches = peer && m && peer->GetFormID() == m->linkedDoorID &&
					!peer->IsDeleted() && !peer->IsDisabled();
				const Trial::MergedDoorRoute route{
					.baseRoute = baseRoute && hostValid,
					.mappingValid = m && m->valid,
					.mappingDoor = m ? m->sourceDoorID : 0u,
					.activeDoor = DoorGeometry::ActiveDoorID(),
					.requestedDoor = door->GetFormID(),
					.doorInHost = doorInHost,
					.peerMatches = peerMatches,
					.targetInHeldSpace = peerMatches && peer->GetParentCell() == g_heldCell
				};
				if (!route.Valid()) {
					return;
				}
				openDoor = route.mappingDoor;
				batch = ++sequence;
				const bool armed = trial.Arm(ReadWorlds(g_heldCell->GetbhkWorld(), host->GetbhkWorld()));
				if (cfg.verboseLog) {
					logger::info("[RoomPhysics] begin batch={} door={:08X} cell={:08X} armed={} roomEnd={:.9g} hostEnd={:.9g}",
						batch, openDoor, g_heldCell->GetFormID(), armed, trial.last.roomEnd, trial.last.hostEnd);
				}
			}

			void End()
			{
				if (!batch) return;
				if (Config::Get().verboseLog || trial.stop) {
					logger::info("[RoomPhysics] end batch={} calls={} forward={} back={} same={} busy={} duplicate={} "
					             "itemChecks={} reason={} modelWarnings={}",
						batch, trial.calls, trial.forward, trial.back, trial.same, trial.busy, trial.duplicate,
						items.pass, trial.stop ? trial.stop : "unmerge", warnings);
				}
				trial = {};
				batch = 0;
				openDoor = 0;
			}

			void CheckItems()
			{
				if (!batch || trial.stop || !g_heldCell || !DoorGeometry::IsOpenOrOpening()) return;
				const auto now = Clock::now();
				if (items.pass && now < nextCheck) return;
				const auto* data = g_heldCell->GetRuntimeData().loadedData;
				auto* ui = RE::UI::GetSingleton();
				if (!ui || ui->GameIsPaused() || !data || data->queuedRefCount || data->criticalQueuedRefCount) return;
				const auto result = items.Sample(g_heldCell, batch);
				if (result == RoomItemWindow::Result::retry) { ++retries; return; }
				if (result == RoomItemWindow::Result::modelOnly) ++warnings;
				if (result == RoomItemWindow::Result::unsafe) {
					trial.Stop("items");
					logger::warn("[RoomPhysics] stop batch={} calls={} reason=items", batch, trial.calls);
				}
				nextCheck = now + std::chrono::milliseconds(250);
			}

			bool Take(RE::PlayerCharacter* player, RE::TESObjectCELL* host, Trial::Worlds worlds, std::uintptr_t slot)
			{
				if (!batch) return false;
				const auto* mapping = DoorGeometry::ActiveMapping();
				const auto* data = g_heldCell->GetRuntimeData().loadedData;
				const auto cfg = Config::Get();
				if (!cfg.enabled || !cfg.enableLiveDoorway || !cfg.previewPhysics) trial.Stop("disabled");
				else if (!DoorGeometry::IsOpenOrOpening()) trial.Stop("closing");
				else if (!mapping || !mapping->valid || !openDoor || mapping->sourceDoorID != openDoor ||
				         DoorGeometry::ActiveDoorID() != openDoor || !DoorGeometry::ActiveApertureIsSane() ||
				         g_heldIsExterior || !g_heldCell->IsInteriorCell() || !host || host == g_heldCell ||
				         !player || player->GetParentCell() != host) trial.Stop("route");
				else if (HasHandedDestination() || SeamlessTravel::HasPendingTrip() || IsPendingDetach(g_heldCell) ||
				         g_heldCells.size() != 1 || g_heldCells.front() != g_heldCell ||
				         !data || !g_mergedCell3D || !g_mergeParent || Cell3D(g_heldCell) != g_mergedCell3D ||
				         g_mergedCell3D->parent != g_mergeParent.get()) trial.Stop("scene");
				else if (!Hooks::InGameText(slot) || slot != REL::Module::get().base() + 0xDA64E0) trial.Stop("slot");
				if (trial.stop) return false;
				const auto now = Clock::now();
				const bool fresh = items.pass && now < nextCheck;
				const bool empty = !data->queuedRefCount && !data->criticalQueuedRefCount;
				return trial.Take(worlds, true, empty, fresh, true);
			}
		};

		RoomPreview g_roomPreview;

		// Unified Interior -> Exterior physics stepper (all interiors, both warm and cold
		// exterior grids, excluding reciprocal city gates). Pre-restores detached persistentCell
		// fixed STAT bodies within the dynamic 5x5 grid and steps bhkWorld continuously from
		// g_ready across open/close/reopen under Layer 1 quorum + Layer 2 runtime safety guards.
		struct ExteriorPreview
		{
			using Trial = PreviewPhysics::InnStep;
			struct Height { float x, y, peak, floorZ{}; unsigned scan{}; bool preAir{}; };
			std::unordered_map<RE::FormID, Height> heights;
			Trial trial{};
			Clock::time_point retry{};
			unsigned batch{}, waits{}, scan{}, ledgeDrops{};
			bool initialCollision{};
			unsigned lastGrounded{}, lastAir{}, lastHighInWorld{}, lastSkippedWorld{};
			float lastMaxAbsVz{};
			bool loggedApertureWait{}, loggedFirstScan{};
			unsigned loggedAttachSkipGrid{};
			Clock::time_point nextColdRestore{};

			struct Addition
			{
				RE::FormID ref{};
				RE::NiPointer<RE::bhkWorldObject> body;
				RE::hkpWorldObject* instance{};
				bool removed{};
			};
			std::vector<Addition> additions;
			std::unordered_set<const RE::hkpWorldObject*> attempted;
			std::unordered_set<const RE::hkpCollidable*> addedCollidables;
			RE::NiPointer<RE::bhkWorld> streetWorld;
			RE::hkpWorld* expected{};
			Trial::GridBounds bounds{};
			unsigned grid{}, lastBatch{}, batchStartCalls{}, batchStartForward{};
			std::size_t addedCount{}, removedCount{};
			bool warmActive{}, coldGrid{};

			[[nodiscard]] std::size_t ActiveCount() const noexcept
			{
				return addedCount >= removedCount ? addedCount - removedCount : 0u;
			}

			[[nodiscard]] bool OwnsPreview() const noexcept
			{
				return g_heldIsExterior && g_heldCell && expected &&
				       PreviewGround::World(g_heldCell->GetbhkWorld()) == expected &&
				       grid == g_previewScenery.serial && !HasHandedDestination() && !SeamlessTravel::HasPendingTrip();
			}

			static Trial::GridBounds ComputeGridBounds() noexcept
			{
				Trial::GridBounds b{};
				for (auto* cell : g_heldCells) {
					if (auto* coords = cell ? cell->GetCoordinates() : nullptr) {
						b.Include(coords->cellX, coords->cellY);
					}
				}
				if (!b.valid) {
					b.Include(g_heldGridX - 1, g_heldGridY - 1);
					b.Include(g_heldGridX + 1, g_heldGridY + 1);
				}
				return b;
			}

			static bool ExteriorRoute(RE::PlayerCharacter* player, RE::TESObjectCELL* host)
			{
				const auto& cfg = Config::Get();
				return REL::Module::get().version() == REL::Version{ 1, 5, 97, 0 } &&
				       cfg.enabled && cfg.enableLiveDoorway && cfg.previewPhysics && cfg.allowInteriorToExterior &&
				       g_heldIsExterior && !HoldingCityGate() && g_heldCell && g_heldWorldSpace &&
				       !g_heldCells.empty() && g_heldCells.front() == g_heldCell &&
				       g_heldCell->IsAttached() && g_heldCell->GetRuntimeData().loadedData &&
				       player && host && host->IsInteriorCell() && host->IsAttached() &&
				       host->GetRuntimeData().loadedData && player->GetParentCell() == host &&
				       !HasHandedDestination() && !SeamlessTravel::HasPendingTrip();
			}

			static bool MergedRoute(RE::PlayerCharacter* player, RE::TESObjectCELL* host, RE::TESObjectREFR* requestedDoor = nullptr)
			{
				const bool extRoute = ExteriorRoute(player, host);
				if (!extRoute) return false;
				const auto* m = DoorGeometry::ActiveMapping();
				auto* door = (m && m->valid && m->sourceDoorID) ? RE::TESForm::LookupByID<RE::TESObjectREFR>(m->sourceDoorID) : nullptr;
				const bool doorInHost = door && door->GetParentCell() == host && !door->IsDisabled() && !door->IsDeleted();
				auto* tp = doorInHost ? door->extraList.GetByType<RE::ExtraTeleport>() : nullptr;
				const auto peer = (tp && tp->teleportData) ? tp->teleportData->linkedDoor.get() : RE::NiPointer<RE::TESObjectREFR>{};
				const bool peerMatches = peer && m && peer->GetFormID() == m->linkedDoorID && !peer->IsDeleted() && !peer->IsDisabled();
				bool targetInHeldSpace = false;
				if (peerMatches) {
					auto* peerCell = peer->GetParentCell();
					auto* peerWS = peer->GetWorldspace();
					if (!peerWS && peerCell && !peerCell->IsInteriorCell()) {
						peerWS = peerCell->GetRuntimeData().worldSpace;
					}
					if (peerWS == g_heldWorldSpace) {
						if (IsHeldCell(peerCell)) {
							targetInHeldSpace = true;
						} else {
							const auto rawPos = tp->teleportData->position;
							const auto usePos = (std::isfinite(rawPos.x) && std::isfinite(rawPos.y)) ? rawPos : peer->GetPosition();
							targetInHeldSpace = ComputeGridBounds().InsideGrid(usePos.x, usePos.y);
						}
					}
				}
				const Trial::MergedDoorRoute route{
					.baseRoute = extRoute,
					.mappingValid = m && m->valid,
					.mappingDoor = m ? m->sourceDoorID : 0u,
					.activeDoor = DoorGeometry::ActiveDoorID(),
					.requestedDoor = requestedDoor ? requestedDoor->GetFormID() : 0u,
					.doorInHost = doorInHost,
					.peerMatches = peerMatches,
					.targetInHeldSpace = targetInHeldSpace
				};
				return route.Valid();
			}

			static bool StructuralFloorForm(RE::TESBoundObject* base) noexcept
			{
				if (!base || base->IsDeleted() || static_cast<RE::TESObject*>(base)->IsMarker()) return false;
				const auto ft = base->GetFormType();
				if (ft == RE::FormType::Static || ft == RE::FormType::StaticCollection ||
				    ft == RE::FormType::MovableStatic) {
					return true;
				}
				if (ft == RE::FormType::Activator) {
					const auto* acti = static_cast<const RE::TESObjectACTI*>(base);
					return acti->waterForm == nullptr;
				}
				return false;
			}

			void RestoreExterior(RE::bhkWorld* world, bool quietIfNoAdd = false)
			{
				if (!streetWorld) {
					streetWorld.reset(world);
					expected = PreviewGround::World(world);
					grid = g_previewScenery.serial;
					bounds = ComputeGridBounds();
					coldGrid = g_heldColdExterior;
				}
				if (!expected || PreviewGround::World(world) != expected) return;

				struct PendingBody
				{
					RE::FormID ref{};
					RE::NiPointer<RE::bhkWorldObject> body;
					RE::hkpWorldObject* instance{};
					bool fromCell{};
				};
				struct CandidateRef
				{
					RE::FormID id{};
					bool fromCell{};
				};
				std::vector<PendingBody> pending;
				std::unordered_set<RE::hkpWorldObject*> seen;
				std::size_t scannedRefs = 0, skippedBodies = 0, no3dRefs = 0, nonStaticRefs = 0;

				auto* persistent = g_heldWorldSpace ? g_heldWorldSpace->persistentCell : nullptr;
				const bool persistentAttached = persistent && persistent->IsAttached();
				auto* liveScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
				const float scale = RE::bhkWorld::GetWorldScale();
				bool busy = false;
				if (scale > 0.f && std::isfinite(scale) &&
				    bounds.valid && !HasHandedDestination() && !SeamlessTravel::HasPendingTrip()) {
					std::vector<CandidateRef> candidateRefs;
					std::unordered_set<RE::FormID> visitedRefs;
					const auto collectRef = [&](RE::TESObjectREFR* a_ref, bool fromCell) {
						if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted() || a_ref->As<RE::Actor>())
							return;
						const auto id = a_ref->GetFormID();
						if (!id || a_ref->GetWorldspace() != g_heldWorldSpace)
							return;
						auto* base = a_ref->GetBaseObject();
						if (!base || base->IsDeleted() || static_cast<RE::TESObject*>(base)->IsMarker())
							return;
						const auto pos = a_ref->GetPosition();
						if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z))
							return;
						if (!fromCell && !bounds.InsideBroad(pos.x, pos.y))
							return;
						if (!StructuralFloorForm(base)) {
							if (!fromCell && a_ref->Get3D(false)) ++nonStaticRefs;
							return;
						}
						if (!a_ref->Get3D(false)) {
							if (!fromCell) ++no3dRefs;
							return;
						}
						if (visitedRefs.insert(id).second) {
							candidateRefs.push_back({ id, fromCell });
						}
					};

					// 1) Scan detached persistentCell across the expanded 5x5 neighborhood.
					if (persistent && !persistentAttached) {
						persistent->ForEachReference([&](RE::TESObjectREFR* a_ref) {
							collectRef(a_ref, false);
							return RE::BSContainer::ForEachResult::kContinue;
						});
					}
					// 2) Scan all held exterior cells directly so RNAM Large References
					// (e.g. SolitudeBaseMarket 0008E2E1 in 00037EE9) whose non-persistent
					// REFRs lose their Havok bodies on warm re-attach are also restored.
					for (auto* cell : g_heldCells) {
						if (!cell || !cell->IsAttached()) continue;
						cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
							collectRef(a_ref, true);
							return RE::BSContainer::ForEachResult::kContinue;
						});
					}

					std::unique_lock lock(PortalGraphSyncMutex(), std::try_to_lock);
					if (!lock.owns_lock()) {
						busy = true;
					} else {
						for (const auto& cand : candidateRefs) {
							auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(cand.id);
							if (!ref || ref->IsDisabled() || ref->IsDeleted()) continue;
							auto* root = ref->Get3D(false);
							if (!root) continue;
							const bool held = IsUnderAnyHeldCell(root);
							if (!held && liveScene && IsDescendantOf(root, liveScene)) continue;
							const auto origin = ref->GetPosition();
							if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(origin.z)) continue;
							const bool originInExpanded = cand.fromCell || bounds.InsideExpanded(origin.x, origin.y);
							++scannedRefs;
							RE::BSVisit::TraverseScenegraphObjects(root, [&](RE::NiAVObject* obj) {
								auto* col = obj->collisionObject.get();
								auto* bhk = col ? netimmerse_cast<RE::bhkNiCollisionObject*>(col) : nullptr;
								if (!bhk || !bhk->body) return RE::BSVisit::BSVisitControl::kContinue;
								auto* instance = static_cast<RE::hkpWorldObject*>(bhk->body->referencedObject.get());
								if (!instance || instance->world || attempted.contains(instance) || seen.contains(instance))
									return RE::BSVisit::BSVisitControl::kContinue;
								const auto* rigid = bhk->body->AsBhkRigidBody() ? static_cast<const RE::hkpRigidBody*>(instance) : nullptr;
								const auto layer = instance->collidable.GetCollisionLayer();
								const bool walkableLayer = layer == RE::COL_LAYER::kStatic ||
									layer == RE::COL_LAYER::kGround || layer == RE::COL_LAYER::kStairHelper ||
									layer == RE::COL_LAYER::kTerrain;
								if (!rigid || !instance->collidable.shape || !walkableLayer ||
								    rigid->motion.type.get() != RE::hkpMotion::MotionType::kFixed) {
									++skippedBodies;
									return RE::BSVisit::BSVisitControl::kContinue;
								}
								if (g_merged && held && (!g_stilledCollisionSet.contains(bhk) ||
								    bhk->flags.any(RE::bhkNiCollisionObject::Flag::kSyncOnUpdate))) {
									++skippedBodies;
									return RE::BSVisit::BSVisitControl::kContinue;
								}
								const auto& t = rigid->motion.motionState.transform.translation.quad;
								const RE::NiPoint3 p{ t.m128_f32[0] / scale, t.m128_f32[1] / scale, t.m128_f32[2] / scale };
								if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) ||
								    p.GetSquaredDistance(origin) > 16384.f * 16384.f ||
								    (!originInExpanded && !bounds.InsideExpanded(p.x, p.y))) {
									++skippedBodies;
									return RE::BSVisit::BSVisitControl::kContinue;
								}
								seen.insert(instance);
								pending.push_back({ cand.id, bhk->body, instance, cand.fromCell });
								return RE::BSVisit::BSVisitControl::kContinue;
							});
						}
					}
				}

				std::size_t addedNow = 0, addedFromPersist = 0, addedFromCells = 0, failedNow = 0;
				for (auto& item : pending) {
					if (PreviewGround::World(world) != expected) break;
					if (!item.body || item.body->referencedObject.get() != item.instance || item.instance->world) continue;
					if (!attempted.insert(item.instance).second) continue;
					item.body->MoveToWorld(world);
					const bool same = item.body->referencedObject.get() == item.instance;
					const bool joined = same && item.instance->world == expected;
					if (joined) {
						addedCollidables.insert(&item.instance->collidable);
						additions.push_back({ item.ref, std::move(item.body), item.instance, false });
						++addedCount;
						++addedNow;
						if (item.fromCell) ++addedFromCells;
						else ++addedFromPersist;
					} else {
						++failedNow;
					}
				}
				if (failedNow || (Config::Get().verboseLog && (!quietIfNoAdd || addedNow > 0))) {
					logger::info("[ExteriorPhysics] restore grid={} cold={} ready={} pAttached={} busy={} scanned={} no3d={} nonStatic={} added={} (persist={} cells={}) skipped={} failed={} active={}",
						grid, coldGrid, g_ready, persistentAttached, busy, scannedRefs, no3dRefs, nonStaticRefs,
						addedNow, addedFromPersist, addedFromCells, skippedBodies, failedNow, ActiveCount());
				}
			}

			bool FixedContact(const PreviewGround::Hit& hit) const
			{
				if (!hit.root || !hit.Structure()) return false;
				if (addedCollidables.contains(hit.root)) return true;
				if (!g_heldWorldSpace) return false;
				auto* w = streetWorld ? streetWorld.get() : (g_heldCell ? g_heldCell->GetbhkWorld() : nullptr);
				if (!w) return false;
				auto* ref = RE::TESHavokUtilities::FindCollidableRef(*hit.root);
				auto* base = ref ? ref->GetBaseObject() : nullptr;
				if (!ref || !base || ref->IsDisabled() || ref->IsDeleted() || base->IsDeleted() ||
				    ref->As<RE::Actor>() || ref->GetWorldspace() != g_heldWorldSpace) return false;
				const auto ft = base->GetFormType();
				const bool structural = ft == RE::FormType::Static || ft == RE::FormType::StaticCollection ||
					ft == RE::FormType::MovableStatic || ft == RE::FormType::Activator ||
					ft == RE::FormType::Container || ft == RE::FormType::Furniture;
				if (!structural) return false;
				return PreviewGround::MatchesLiveStatic(w, ref, hit.root);
			}

			void UndoExterior()
			{
				if (!streetWorld) return;
				const bool preview = OwnsPreview();
				const auto logBatch = batch ? batch : lastBatch;
				for (auto it = additions.rbegin(); it != additions.rend(); ++it) {
					if (it->removed) continue;
					const bool sameBody = it->body && it->body->referencedObject.get() == it->instance;
					const bool sameWorld = sameBody && it->instance && it->instance->world == expected &&
						PreviewGround::World(streetWorld.get()) == expected;
					if (!Trial::StreetBody::CanRemove(!it->removed, sameBody, sameWorld, preview)) continue;
					it->body->RemoveFromCurrentWorld();
					if (it->instance->world != expected) {
						it->removed = true;
						++removedCount;
					}
				}
				if (ActiveCount() || Config::Get().verboseLog) {
					logger::info("[ExteriorPhysics] cleanup batch={} grid={} attempted={} added={} removed={} unmatched={}",
						logBatch, grid, attempted.size(), addedCount, removedCount, ActiveCount());
				}
				streetWorld.reset();
				expected = nullptr;
			}

			void ResetSession()
			{
				heights.clear();
				trial = {};
				retry = {};
				batch = 0;
				batchStartCalls = 0;
				batchStartForward = 0;
				waits = 0;
				scan = 0;
				ledgeDrops = 0;
				initialCollision = false;
				warmActive = false;
				lastGrounded = 0;
				lastAir = 0;
				lastHighInWorld = 0;
				lastSkippedWorld = 0;
				lastMaxAbsVz = 0.f;
				loggedApertureWait = false;
				loggedFirstScan = false;
				nextColdRestore = {};
			}

			void ClearExterior()
			{
				additions.clear();
				attempted.clear();
				addedCollidables.clear();
				streetWorld.reset();
				expected = nullptr;
				bounds = {};
				grid = 0;
				lastBatch = 0;
				batchStartCalls = 0;
				batchStartForward = 0;
				addedCount = 0;
				removedCount = 0;
				warmActive = false;
				coldGrid = false;
			}

			void AttachExteriorPreview(bool quietIfNoAdd = false)
			{
				auto* player = RE::PlayerCharacter::GetSingleton();
				auto* host = player ? player->GetParentCell() : nullptr;
				const bool extRoute = ExteriorRoute(player, host);
				auto* world = g_heldCell ? g_heldCell->GetbhkWorld() : nullptr;
				auto* hostWorld = host ? host->GetbhkWorld() : nullptr;
				if (!extRoute || !PreviewGround::World(world)) {
					if (g_ready && g_heldIsExterior && Config::Get().verboseLog &&
					    loggedAttachSkipGrid != g_previewScenery.serial) {
						loggedAttachSkipGrid = g_previewScenery.serial;
						logger::info("[ExteriorPhysics] attachSkip grid={} cold={} extRoute={} world={} hostWorld={} sameWorld={} cityGate={} cells={}",
							g_previewScenery.serial, g_heldColdExterior, extRoute,
							PreviewGround::World(world) != nullptr, PreviewGround::World(hostWorld) != nullptr,
							world && world == hostWorld, HoldingCityGate(), g_heldCells.size());
					}
					return;
				}
				const bool same = streetWorld && streetWorld.get() == world && expected == PreviewGround::World(world) &&
					grid == g_previewScenery.serial;
				if (!same) {
					UndoExterior();
					ResetSession();
					ClearExterior();
				}
				RestoreExterior(world, quietIfNoAdd);
				const bool freshTrial = !trial.stop || std::string_view(trial.stop) == "off";
				if (g_ready && !warmActive && !batch && freshTrial) {
					const auto worlds = RoomPreview::ReadWorlds(world, hostWorld, true);
					const bool armed = trial.Arm(worlds);
					initialCollision = world && world->toggleCollision;
					warmActive = armed;
					if (Config::Get().verboseLog) {
						logger::info("[ExteriorPhysics] warmArm grid={} cold={} armed={} door={:08X} cells={} active={} toggleCol={} remoteEnd={:.9g} hostEnd={:.9g}",
							grid, coldGrid, armed, g_heldDoor, g_heldCells.size(), ActiveCount(),
							initialCollision, trial.last.roomEnd, trial.last.hostEnd);
					}
				}
			}

			void PumpColdRestore()
			{
				if (g_ready || !g_heldIsExterior || !g_heldCell) return;
				const auto now = Clock::now();
				if (now < nextColdRestore) return;
				nextColdRestore = now + std::chrono::milliseconds(500);
				AttachExteriorPreview(true);
			}

			void Start(RE::TESObjectREFR* door)
			{
				static unsigned sequence{};
				auto* player = RE::PlayerCharacter::GetSingleton();
				auto* host = player ? player->GetParentCell() : nullptr;
				const bool extRoute = ExteriorRoute(player, host);
				const bool mergedRoute = extRoute && MergedRoute(player, host, door);
				if (!door || !g_merged || !mergedRoute) {
					if (!extRoute) {
						if (g_heldIsExterior && Config::Get().verboseLog) {
							logger::info("[ExteriorPhysics] startSkip grid={} cold={} door={:08X} heldDoor={:08X} activeDoor={:08X} merged={} extRoute=false mergedRoute=false",
								g_previewScenery.serial, g_heldColdExterior, door ? door->GetFormID() : 0u,
								g_heldDoor, DoorGeometry::ActiveDoorID(), g_merged);
						}
						ReleaseExterior();
					} else {
						logger::warn("[ExteriorPhysics] startSkip grid={} cold={} door={:08X} heldDoor={:08X} activeDoor={:08X} merged={} extRoute=true mergedRoute=false",
							g_previewScenery.serial, g_heldColdExterior, door ? door->GetFormID() : 0u,
							g_heldDoor, DoorGeometry::ActiveDoorID(), g_merged);
						End();
					}
					return;
				}
				auto* world = g_heldCell->GetbhkWorld();
				const bool reuse = streetWorld && streetWorld.get() == world && expected == PreviewGround::World(world) &&
					grid == g_previewScenery.serial;
				if (reuse && warmActive && !trial.stop && trial.last.Valid()) {
					if (batch) End();
					batch = ++sequence;
					lastBatch = batch;
					batchStartCalls = trial.calls;
					batchStartForward = trial.forward;
					if (Config::Get().verboseLog) {
						logger::info("[ExteriorPhysics] reuse batch={} grid={} cold={} active={} warmCalls={}",
							batch, grid, coldGrid, ActiveCount(), trial.calls);
					}
					return;
				}
				End();
				ResetSession();
				if (!reuse) {
					UndoExterior();
					ClearExterior();
				}
				batch = ++sequence;
				lastBatch = batch;
				const bool armed = trial.Arm(RoomPreview::ReadWorlds(world, host->GetbhkWorld(), true));
				initialCollision = world && world->toggleCollision;
				warmActive = armed;
				if (!reuse) RestoreExterior(world);
				if (Config::Get().verboseLog) {
					logger::info("[ExteriorPhysics] begin batch={} grid={} cold={} armed={} door={:08X} cells={} active={}",
						batch, grid, coldGrid, armed, g_heldDoor, g_heldCells.size(), ActiveCount());
				}
			}

			void End()
			{
				if (!batch) return;
				const unsigned bCalls = trial.calls >= batchStartCalls ? trial.calls - batchStartCalls : trial.calls;
				const unsigned bFwd = trial.forward >= batchStartForward ? trial.forward - batchStartForward : trial.forward;
				if (Config::Get().verboseLog || trial.stop) {
					logger::info("[ExteriorPhysics] end batch={} calls={} forward={} totalCalls={} back={} same={} queued={} waits={} actors={} ground={} air={} maxVz={:.2f} active={} reason={}",
						batch, bCalls, bFwd, trial.calls, trial.back, trial.same, trial.queued, waits,
						heights.size(), lastGrounded, lastAir, lastMaxAbsVz, ActiveCount(), trial.stop ? trial.stop : "unmerge");
				}
				if (warmActive && !trial.stop) {
					batch = 0;
					batchStartCalls = 0;
					batchStartForward = 0;
					return;
				}
				// Keep restored static floors in bhkWorld while the preview grid remains attached;
				// ReleaseExterior() performs the single symmetric UndoExterior() on grid teardown.
				ResetSession();
			}

			void ReleaseExterior()
			{
				if (warmActive && !batch && Config::Get().verboseLog) {
					logger::info("[ExteriorPhysics] warmEnd grid={} cold={} calls={} forward={} queued={} waits={} actors={} active={} reason={}",
						grid, coldGrid, trial.calls, trial.forward, trial.queued, waits, heights.size(),
						ActiveCount(), trial.stop ? trial.stop : "release");
				}
				warmActive = false;
				End();
				UndoExterior();
				ResetSession();
				ClearExterior();
			}

			void Stop(const char* why, RE::FormID actor = 0)
			{
				warmActive = false;
				trial.Stop(why);
				logger::warn("[ExteriorPhysics] stop batch={} grid={} calls={} reason={} actor={:08X}",
					batch, grid, trial.calls, trial.stop, actor);
			}

			// One-shot pre-first-step guard (user-approved): neutralize abnormal downward
			// velocity accumulated while bhkWorld was frozen during long cold pre-attach
			// (e.g. -195 m/s over 11.7s) without modifying position, facing, or actor state.
			void ClampFrozenFallVelocity(RE::bhkWorld* world, unsigned& outClamped, float& outBeforeMax, float& outAfterMax) const
			{
				outClamped = 0;
				outBeforeMax = 0.f;
				outAfterMax = 0.f;
				auto* list = RE::ProcessLists::GetSingleton();
				if (!list || !world) return;
				list->ForEachHighActor([&](RE::Actor* a) {
					if (!a || a->IsPlayerRef() || a->IsDisabled() || a->IsDeleted() || a->IsDead() || a->IsInRagdollState())
						return RE::BSContainer::ForEachResult::kContinue;
					auto* cell = a->GetParentCell();
					if (!cell || cell->IsInteriorCell() || !cell->IsAttached() ||
					    cell->GetRuntimeData().worldSpace != g_heldWorldSpace || cell->GetbhkWorld() != world)
						return RE::BSContainer::ForEachResult::kContinue;
					const auto& p = a->GetPosition();
					if (!IsHeldCell(cell) && !bounds.InsideGrid(p.x, p.y))
						return RE::BSContainer::ForEachResult::kContinue;
					auto* cc = a->GetCharController();
					if (!cc) return RE::BSContainer::ForEachResult::kContinue;
					RE::hkVector4 vel{};
					cc->GetLinearVelocityImpl(vel);
					const float vz = vel.quad.m128_f32[2];
					if (!std::isfinite(vz) || vz >= -10.f)
						return RE::BSContainer::ForEachResult::kContinue;
					outBeforeMax = std::max(outBeforeMax, std::abs(vz));
					vel.quad.m128_f32[2] = -2.f;
					cc->SetLinearVelocityImpl(vel);
					RE::hkVector4 verify{};
					cc->GetLinearVelocityImpl(verify);
					if (std::isfinite(verify.quad.m128_f32[2])) {
						outAfterMax = std::max(outAfterMax, std::abs(verify.quad.m128_f32[2]));
					}
					++outClamped;
					return RE::BSContainer::ForEachResult::kContinue;
				});
			}

			bool ScanActors(RE::bhkWorld* world, Trial::StreetSupport& support)
			{
				auto* list = RE::ProcessLists::GetSingleton();
				if (!list) { Stop("process"); return false; }
				std::array<RE::NiPointer<RE::Actor>, 160> actors{};
				std::size_t count{};
				unsigned highInWorld{}, skippedWorld{};
				list->ForEachHighActor([&](RE::Actor* a) {
					if (!a || a->IsPlayerRef()) return RE::BSContainer::ForEachResult::kContinue;
					auto* cell = a->GetParentCell();
					if (cell && !cell->IsInteriorCell() && cell->GetRuntimeData().worldSpace == g_heldWorldSpace) {
						++highInWorld;
					}
					if (!cell || cell->IsInteriorCell() || !cell->IsAttached()) {
						if (cell && !cell->IsInteriorCell() && cell->GetRuntimeData().worldSpace == g_heldWorldSpace) ++skippedWorld;
						return RE::BSContainer::ForEachResult::kContinue;
					}
					const auto& p = a->GetPosition();
					if (IsHeldCell(cell) || (bounds.InsideGrid(p.x, p.y) &&
					    cell->GetRuntimeData().worldSpace == g_heldWorldSpace && cell->GetbhkWorld() == world)) {
						if (count == actors.size()) return RE::BSContainer::ForEachResult::kStop;
						actors[count++].reset(a);
					} else if (cell->GetRuntimeData().worldSpace == g_heldWorldSpace) {
						++skippedWorld;
					}
					return RE::BSContainer::ForEachResult::kContinue;
				});
				if (count == actors.size()) { Stop("capacity"); return false; }

				if (!loggedFirstScan && Config::Get().verboseLog) {
					loggedFirstScan = true;
					unsigned cellActors = 0, cellHigh = 0, cellMidHigh = 0, cellLow = 0, cellWith3D = 0, cellAir = 0;
					for (auto* c : g_heldCells) {
						if (!c) continue;
						c->ForEachReference([&](RE::TESObjectREFR* r) {
							auto* act = r ? r->As<RE::Actor>() : nullptr;
							if (!act || act->IsPlayerRef() || act->IsDisabled() || act->IsDeleted() || act->IsDead())
								return RE::BSContainer::ForEachResult::kContinue;
							++cellActors;
							if (act->Get3D(false)) ++cellWith3D;
							if (act->IsInMidair()) ++cellAir;
							if (auto* proc = act->GetActorRuntimeData().currentProcess) {
								const auto lvl = proc->processLevel.get();
								if (lvl == RE::PROCESS_TYPE::kHigh) ++cellHigh;
								else if (lvl == RE::PROCESS_TYPE::kMiddleHigh) ++cellMidHigh;
								else ++cellLow;
							}
							return RE::BSContainer::ForEachResult::kContinue;
						});
					}
					unsigned persistLiving = 0, persistHigh = 0, persistWith3D = 0, persistAir = 0;
					for (const auto pid : g_exteriorPersistentActors) {
						auto* act = RE::TESForm::LookupByID<RE::Actor>(pid);
						if (!act || act->IsPlayerRef() || act->IsDisabled() || act->IsDeleted() || act->IsDead()) continue;
						++persistLiving;
						if (act->Get3D(false)) ++persistWith3D;
						if (act->IsInMidair()) ++persistAir;
						if (act->GetHighProcess()) ++persistHigh;
					}
					logger::info("[ExteriorPhysics] census grid={} cold={} highInWorld={} matched={} skippedWorld={} heldCellActors={} (high={} midH={} low={} 3d={} air={}) persistActors={} (high={} 3d={} air={})",
						grid, coldGrid, highInWorld, count, skippedWorld, cellActors, cellHigh, cellMidHigh, cellLow, cellWith3D, cellAir,
						persistLiving, persistHigh, persistWith3D, persistAir);
				}

				RE::NiPoint3 center{};
				bool hasCenter = false;
				if (g_merged) {
					if (const auto* m = DoorGeometry::ActiveMapping(); m && m->valid) {
						center = m->linkedCenter;
						hasCenter = true;
					}
				}
				if (!hasCenter && g_heldLinkedDoorID != 0) {
					if (auto* linked = RE::TESForm::LookupByID<RE::TESObjectREFR>(g_heldLinkedDoorID)) {
						center = linked->GetPosition();
						hasCenter = true;
					}
				}

				const bool admit = !trial.calls;
				const bool captureMisses = admit && Config::Get().verboseLog && (waits == 0 || waits == 9);
				struct MissDiag
				{
					RE::FormID actor{}, cell{}, floorRef{};
					unsigned state{}, layer{}, floorType{};
					bool local{}, ground{}, support{}, air{}, noSim{}, fixed{};
					float vz{}, x{}, y{}, z{}, dz{}, rawDz{}, normalZ{};
				};
				std::array<MissDiag, 12> missDiag{};
				std::size_t missDiagCount{};
				unsigned groundedCount{}, airCount{}, exemptCount{};
				float maxAbsVz{};
				PreviewGround::StreetRays rays{};
				++scan;
				for (std::size_t i = 0; i < count; ++i) {
					auto* a = actors[i].get();
					if (a->IsDisabled() || a->IsDeleted()) continue;
					const auto id = a->GetFormID();
					if (a->IsDead()) {
						if (heights.contains(id)) { Stop("death", id); return false; }
						continue;
					}
					auto* cell = a->GetParentCell();
					if (!cell || cell->IsInteriorCell() || cell->GetRuntimeData().worldSpace != g_heldWorldSpace ||
					    cell->GetbhkWorld() != world) {
						Stop("actorWorld", id);
						return false;
					}
					const auto p = a->GetPosition();
					if (!id || !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) ||
					    (!heights.contains(id) && heights.size() >= 192)) {
						Stop("actor", id);
						return false;
					}
					auto& h = heights.try_emplace(id, Height{ p.x, p.y, p.z }).first->second;
					if (h.scan == scan) continue;
					auto* cc = a->GetCharController();
					const auto* state = a->AsActorState();
					const bool exempt = state && (state->IsSwimming() || state->IsFlying() ||
						state->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal);
					const bool walk = cc && a->GetHighProcess() && !a->IsInRagdollState();
					const bool grounded = walk && PreviewGround::Grounded(a, cc);
					float actorVz = 0.f;
					if (walk) {
						RE::hkVector4 vel{};
						cc->GetLinearVelocityImpl(vel);
						actorVz = vel.quad.m128_f32[2];
						if (std::isfinite(actorVz)) maxAbsVz = std::max(maxAbsVz, std::abs(actorVz));
						if (grounded) ++groundedCount;
						else if (a->IsInMidair() || cc->context.currentState == RE::hkpCharacterStateType::kInAir) ++airCount;
					}
					const float dxy = std::hypot(p.x - h.x, p.y - h.y);
					if (admit) {
						// Before our first bhkWorld::Step call, track current baseline without
						// attributing native settling to stepping drops.
						if (!h.preAir) {
							h.x = p.x;
							h.y = p.y;
							h.peak = p.z;
						}
					} else {
						if (grounded && Trial::StreetSupport::ResetPeak(h.preAir, true, dxy))
							h = { p.x, p.y, p.z };
						if (!Trial::StreetSupport::SafeDrop(h.peak, p.z, h.preAir, h.floorZ)) {
							bool ledgeOk = false;
							if (!h.preAir && walk && ledgeDrops < 4) {
								std::uint32_t dropFilter{};
								cc->GetCollisionFilterInfo(dropFilter);
								PreviewGround::StreetRays dropRays{};
								PreviewGround::Hit dropHit{};
								const float dropDZ = PreviewGround::Floor(world, p, 0.f, dropFilter, &dropRays, &dropHit);
								const bool dropFixed = dropHit.root && dropHit.Structure() && FixedContact(dropHit);
								if (Trial::StreetSupport::LedgeDropSupported(
								        h.preAir, dxy, dropHit.root && dropHit.Structure(),
								        dropHit.normalZ, dropDZ, dropFixed, h.peak, p.z)) {
									const float oldPeak = h.peak;
									h.preAir = true;
									h.floorZ = p.z + dropDZ;
									h.x = p.x;
									h.y = p.y;
									h.peak = p.z;
									++ledgeDrops;
									ledgeOk = true;
									if (Config::Get().verboseLog) {
										logger::info("[ExteriorPhysics] ledgeDrop batch={} actor={:08X} peak={:.2f} z={:.2f} dz={:.2f} floorZ={:.2f} normalZ={:.3f} dxy={:.1f}",
											batch, id, oldPeak, p.z, dropDZ, h.floorZ, dropHit.normalZ, dxy);
									}
								}
							}
							if (!ledgeOk) {
								logger::warn("[ExteriorPhysics] drop batch={} actor={:08X} peak={:.2f} z={:.2f} preAir={} floorZ={:.2f} dx={:.1f} dy={:.1f}",
									batch, id, h.peak, p.z, h.preAir, h.floorZ, p.x - h.x, p.y - h.y);
								Stop("drop", id);
								return false;
							}
						}
						if (!grounded && Trial::StreetSupport::ResetPeak(h.preAir, false, dxy))
							h = { p.x, p.y, p.z };
					}
					h.scan = scan;
					h.peak = std::max(h.peak, p.z);
					if (exempt && walk) { ++exemptCount; continue; }
					if (!admit) {
						if (h.preAir && grounded) {
							h.preAir = false;
							h.floorZ = 0.f;
							h.x = p.x;
							h.y = p.y;
							h.peak = p.z;
						}
						++support.checked;
						if (grounded) ++support.supported;
						continue;
					}
					const bool local = hasCenter && Trial::StreetSupport::Local(p.x - center.x, p.y - center.y, p.z - center.z);
					if (grounded) {
						if (h.preAir) {
							h.preAir = false;
							h.floorZ = 0.f;
							h.x = p.x;
							h.y = p.y;
							h.peak = p.z;
						}
						support.Add(p.x, p.y, 0.f, local, false);
						continue;
					}
					std::uint32_t filter{};
					PreviewGround::Hit hit{};
					float dz = std::numeric_limits<float>::quiet_NaN();
					if (walk) {
						cc->GetCollisionFilterInfo(filter);
						dz = PreviewGround::Floor(world, p, 0.f, filter, &rays, &hit);
						constexpr auto layer = static_cast<std::uint32_t>(RE::COL_LAYER::kCharController);
						if (!hit.root) {
							const float left = PreviewGround::Floor(world, p, -8.f, layer, &rays);
							const float right = PreviewGround::Floor(world, p, 8.f, layer, &rays);
							dz = Trial::StreetSupport::AcrossEdge(dz, left, right);
							if (std::isfinite(dz)) ++rays.edge;
						}
					}
					const bool bevelCheck = !std::isfinite(dz) && hit.root && hit.Structure() &&
						std::isfinite(hit.dz) && Trial::StreetSupport::InRange(hit.dz, true);
					const bool verifiedFixed = (dz > 12.f || (!h.preAir && dz < -32.f) || bevelCheck) && FixedContact(hit);
					if (bevelCheck && Trial::StreetSupport::VerifiedBevel(hit.Structure(), verifiedFixed, hit.dz)) {
						dz = hit.dz;
					}
					const bool fixed = dz > 12.f && verifiedFixed;
					if (h.preAir) continue;
					if (walk && Trial::StreetSupport::PreAirSupported(
					        hit.root && hit.Structure(), hit.normalZ, dz, verifiedFixed)) {
						h.preAir = true;
						h.floorZ = p.z + dz;
						continue;
					}
					const unsigned prevLocalMiss = support.localMiss;
					const unsigned prevRemoteMiss = support.remoteMiss;
					support.Add(p.x, p.y, dz, local, fixed);
					if (captureMisses && missDiagCount < missDiag.size() &&
					    (support.localMiss > prevLocalMiss || support.remoteMiss > prevRemoteMiss)) {
						auto* floorRef = hit.root ? RE::TESHavokUtilities::FindCollidableRef(*hit.root) : nullptr;
						auto* floorBase = floorRef ? floorRef->GetBaseObject() : nullptr;
						missDiag[missDiagCount++] = {
							id, cell->GetFormID(), floorRef ? floorRef->GetFormID() : 0u,
							cc ? static_cast<unsigned>(cc->context.currentState) : 99u,
							static_cast<unsigned>(hit.layer),
							floorBase ? static_cast<unsigned>(floorBase->GetFormType()) : 0u,
							local, grounded, cc && PreviewGround::Support(cc), a->IsInMidair(),
							cc && cc->flags.any(RE::CHARACTER_FLAGS::kNoSim), verifiedFixed,
							actorVz, p.x, p.y, p.z, dz, hit.dz, hit.normalZ
						};
					}
				}
				lastGrounded = groundedCount;
				lastAir = airCount;
				lastHighInWorld = highInWorld;
				lastSkippedWorld = skippedWorld;
				lastMaxAbsVz = maxAbsVz;
				if (scan % 60 == 0 && heights.size() > count) {
					std::erase_if(heights, [this](const auto& kv) { return kv.second.scan + 60 < scan; });
				}
				if (!admit) return true;
				const bool ready = support.Ready();
				if (!ready) {
					++waits;
					retry = Clock::now() + std::chrono::milliseconds(200);
				} else {
					retry = {};
				}
				if (Config::Get().verboseLog && (ready || waits % 10 == 1)) {
					logger::info("[ExteriorPhysics] {} batch={} grid={} highInWorld={} skippedWorld={} checked={} supported={} ground={} air={} exempt={} maxVz={:.2f} localMiss={} remoteMiss={} noHit={} blocked={} steep={} edge={} waits={}",
						ready ? "admit" : "wait", batch, grid, highInWorld, skippedWorld, support.checked, support.supported,
						groundedCount, airCount, exemptCount, maxAbsVz, support.localMiss, support.remoteMiss,
						rays.noHit, rays.blocked, rays.steep, rays.edge, waits);
					if (!ready && captureMisses) {
						for (std::size_t mi = 0; mi < missDiagCount; ++mi) {
							const auto& m = missDiag[mi];
							logger::info("[ExteriorPhysics] miss batch={} grid={} waits={} actor={:08X} local={} ground={} support={} air={} state={} noSim={} vz={:.2f} pos=({:.0f},{:.0f},{:.0f}) dz={:.2f} rawDz={:.2f} layer={} normalZ={:.3f} fixed={} floorRef={:08X} floorType={} cell={:08X}",
								batch, grid, waits, m.actor, m.local, m.ground, m.support, m.air, m.state, m.noSim, m.vz,
								m.x, m.y, m.z, m.dz, m.rawDz, m.layer, m.normalZ, m.fixed, m.floorRef, m.floorType, m.cell);
						}
					}
				}
				return true;
			}

			void Step()
			{
				if ((!warmActive && !batch) || trial.stop || trial.inFlight) return;
				auto* ui = RE::UI::GetSingleton();
				if (!ui || ui->GameIsPaused()) return;
				if (Clock::now() < retry) return;
				auto* player = RE::PlayerCharacter::GetSingleton();
				auto* host = player ? player->GetParentCell() : nullptr;
				const bool merged = g_merged;
				if (merged) {
					if (!DoorGeometry::ActiveApertureIsSane()) {
						if (!loggedApertureWait && Config::Get().verboseLog) {
							loggedApertureWait = true;
							logger::info("[ExteriorPhysics] apertureWait batch={} grid={}", batch, grid);
						}
						return;
					}
					if (!MergedRoute(player, host)) return Stop("route");
					if (!g_mergeGroupRoot || !g_mergeParent || g_mergedCell3D != g_mergeGroupRoot.get() ||
					    g_mergedCell3D->parent != g_mergeParent.get()) return Stop("scene");
				} else {
					if (!warmActive) return;
					if (!ExteriorRoute(player, host)) {
						ReleaseExterior();
						return;
					}
					if (!g_scene) return Stop("scene");
				}
				auto* world = g_heldCell->GetbhkWorld();
				auto* local = host->GetbhkWorld();
				const auto clocks = RoomPreview::ReadWorlds(world, local, true);
				if (!world || !local || world == local || !clocks.Valid() ||
				    world->toggleCollision != initialCollision) return Stop("collision");
				if (clocks.hostEnd == trial.last.hostEnd) { ++trial.duplicate; return; }
				bool empty = g_pendingDetaches.empty() && g_exteriorSyncCursor >= g_exteriorPersistentSync.size();
				int cellQueuedTotal = 0, cellCriticalTotal = 0;
				auto* expectedParent = merged ? static_cast<RE::NiNode*>(g_mergeGroupRoot.get()) : static_cast<RE::NiNode*>(g_scene.get());
				for (auto* cell : g_heldCells) {
					if (!cell || !cell->IsAttached() || !cell->GetRuntimeData().loadedData || cell->IsInteriorCell() ||
					    cell->GetRuntimeData().worldSpace != g_heldWorldSpace || cell->GetbhkWorld() != world ||
					    IsPendingDetach(cell) || IsHandedExterior(cell)) return Stop("grid");
					auto* root = Cell3D(cell);
					if (!root || root->parent != expectedParent) return Stop("gridRoot");
					const auto* data = cell->GetRuntimeData().loadedData;
					cellQueuedTotal += data->queuedRefCount;
					cellCriticalTotal += data->criticalQueuedRefCount;
					empty = empty && !data->queuedRefCount && !data->criticalQueuedRefCount;
				}
				if (!empty && Config::Get().verboseLog && trial.queued % 60 == 0) {
					const std::size_t syncRem = g_exteriorSyncCursor < g_exteriorPersistentSync.size()
						? (g_exteriorPersistentSync.size() - g_exteriorSyncCursor) : 0u;
					logger::info("[ExteriorPhysics] queueWait batch={} grid={} merged={} queued={} pendingDetach={} syncRem={} cellQueued={} cellCritical={}",
						batch, grid, merged, trial.queued, g_pendingDetaches.size(), syncRem, cellQueuedTotal, cellCriticalTotal);
				}
				for (const auto& item : additions) {
					if (item.removed) continue;
					if (!item.body || item.body->referencedObject.get() != item.instance ||
					    item.instance->world != expected) return Stop("bodyChanged", item.ref);
				}
				if (empty && !trial.calls && (!waits || waits == 1 || waits == 5)) {
					RestoreExterior(world);
				}
				using StepFn = void (*)(RE::bhkWorld*, bool);
				auto* vtbl = *reinterpret_cast<StepFn**>(world);
				if (!vtbl || !vtbl[0x32] || !Hooks::InGameText(reinterpret_cast<std::uintptr_t>(vtbl[0x32])) ||
				    reinterpret_cast<std::uintptr_t>(vtbl[0x32]) != REL::Module::get().base() + 0xDA64E0) return Stop("slot");
				Trial::StreetSupport support{};
				if (empty && !ScanActors(world, support)) return;
				if (!trial.TakeStreet(RoomPreview::ReadWorlds(world, local, true), empty, support, true)) {
					if (trial.stop) Stop(trial.stop);
					return;
				}
				unsigned clampedVzCount = 0;
				float clampedBeforeMax = 0.f, clampedAfterMax = 0.f;
				if (trial.calls == 1) {
					ClampFrozenFallVelocity(world, clampedVzCount, clampedBeforeMax, clampedAfterMax);
				}
				{
					struct Restore
					{
						RE::bhkWorld* world;
						bool initial;
						~Restore() { world->toggleCollision = initial; }
					} restore{ world, initialCollision };
					world->toggleCollision = true;
					vtbl[0x32](world, false);
				}
				if ((!warmActive && !batch) || !trial.inFlight) return;
				if (g_merged != merged || !g_heldCell || !g_heldCell->IsAttached() || !g_heldCell->GetRuntimeData().loadedData ||
				    player->GetParentCell() != host || !host->IsAttached() || !host->GetRuntimeData().loadedData ||
				    g_heldCell->GetbhkWorld() != world || host->GetbhkWorld() != local ||
				    world->toggleCollision != initialCollision) return Stop("handover");
				if (!trial.Finish(RoomPreview::ReadWorlds(world, local, true))) return Stop("afterStep");
				if (Config::Get().verboseLog && (trial.calls == 1 || trial.calls % 120 == 0)) {
					if (trial.calls == 1) {
						logger::info("[ExteriorPhysics] first batch={} grid={} cold={} merged={} calls=1 checked={} ground={} air={} maxVz={:.2f} clampedVz={} (before={:.2f} after={:.2f}) toggleCol={} remoteEnd={:.9g}",
							batch, grid, coldGrid, merged, support.checked, lastGrounded, lastAir, lastMaxAbsVz,
							clampedVzCount, clampedBeforeMax, clampedAfterMax, initialCollision, trial.last.roomEnd);
					} else {
						logger::info("[ExteriorPhysics] tick batch={} grid={} cold={} merged={} calls={} checked={} ground={} air={} maxVz={:.2f} toggleCol={} remoteEnd={:.9g}",
							batch, grid, coldGrid, merged, trial.calls, support.checked, lastGrounded, lastAir,
							lastMaxAbsVz, initialCollision, trial.last.roomEnd);
					}
				}
			}
		} g_exteriorPreview;

		void PreRestoreExteriorFloors()
		{
			g_exteriorPreview.AttachExteriorPreview();
		}

	}

	void Update(float a_delta)
	{
		InteriorActors::previewCull.Tick();
		CheckGateFallback();
		CheckSwitchArrival();
		if (g_actorArrival.batch && g_actorAfter != Clock::time_point{}) {
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* current = player ? player->GetParentCell() : nullptr;
			const bool same = current && current->GetFormID() == g_actorArrival.cell;
			if (!same || Clock::now() >= g_actorAfter) {
				if (g_actorPreview.post) StopActorWindow(same ? "post" : "moved");
				if (same) ReadActors(g_actorArrival, current, "settled");
				else logger::info("[ActorPreview] moved batch={}", g_actorArrival.batch);
				g_actorArrival = {};
				g_actorAfter = {};
			}
		}
		// One close-range comparison after the normal two-second observation.
		if (g_bridgeWatch.serial && Clock::now() >= g_bridgeCheck) {
			const auto now = Clock::now();
			g_bridgeCheck = now + std::chrono::milliseconds(250);
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* world = player ? player->GetWorldspace() : nullptr;
			if (!world || world->GetFormID() != g_bridgeWatch.world || now >= g_bridgeExpiry) {
				g_bridgeWatch = {};
			} else if (auto* bridge = RE::TESForm::LookupByID<RE::TESObjectREFR>(Drawbridge::kWall);
			           bridge && player->GetPosition().GetSquaredDistance(bridge->GetPosition()) <= 640.0f * 640.0f) {
				TraceScenery(g_bridgeWatch, "approach");
				g_bridgeWatch = {};
			}
		}
		if (g_gateFollow.count && Clock::now() >= g_gateFollowAt) {
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* world = player ? player->GetWorldspace() : nullptr;
			if (world && world->GetFormID() == g_gateFollowWorld)
				for (std::size_t i = 0; i < g_gateFollow.count; ++i)
					TraceGateModel("after2s", g_gateFollowBatch, g_gateFollow.ids[i]);
			g_gateFollow = {};
		}
		MotionProbe::SetWorldMotionDue(Config::Get().worldMotionFallback);
		if (g_arrivalCell && Clock::now() >= g_arrivalCheck) {
			const auto id = std::exchange(g_arrivalCell, 0u);
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* cell = player ? player->GetParentCell() : nullptr;
			if (cell && !cell->IsInteriorCell()) {
				LogCoverage("arrived", 0, id, nullptr);
				auto* world = player->GetWorldspace();
				if (world && world->GetFormID() == g_staticTrace.world && cell->GetFormID() == id) {
					TraceStaticOwnership("arrived");
					TraceScenery(g_staticTrace.scenery, "arrived");
					TraceAttachments(SampleTime::Late);
				} else if (world && world->GetFormID() == g_staticTrace.world && id == g_staticTrace.center &&
				           Config::Get().gpuMotionProbe) {
					auto* original = RE::TESForm::LookupByID<RE::TESObjectCELL>(id);
					auto* tes = RE::TES::GetSingleton();
					auto* grid = tes ? tes->gridCells : nullptr;
					if (original && original->cellState.get() == RE::TESObjectCELL::CellState::kAttached &&
					    grid && grid->cells && grid->length > 0 && grid->length <= 64) {
						for (std::uint32_t i = 0; i < grid->length * grid->length; ++i) {
							if (grid->cells[i] != original) continue;
							logger::info("[SwitchTrace] moved batch={} playerCell={:08X} priorCenter={:08X}",
								g_staticTrace.scenery.serial, cell->GetFormID(), id);
							TraceStaticOwnership("nearby");
							TraceScenery(g_staticTrace.scenery, "nearby");
							TraceAttachments(SampleTime::Late);
							break;
						}
					}
				}
			}
			g_staticTrace = {};
		}
		if (g_postCutSettleActive.load(std::memory_order_acquire)) {
			auto*      ui = RE::UI::GetSingleton();
			const bool paused = ui && ui->GameIsPaused();
			float      remSec = g_postCutSettleSecRemaining.load(std::memory_order_relaxed);
			if (!paused && std::isfinite(a_delta) && a_delta > 0.0f) {
				remSec = std::max(0.0f, remSec - std::min(a_delta, 0.25f));
				g_postCutSettleSecRemaining.store(remSec, std::memory_order_relaxed);
			}
			if (remSec <= 0.0f &&
			    g_postCutSettleMinFrames.load(std::memory_order_relaxed) <= 0 &&
			    g_postCutFullFlattenFrames.load(std::memory_order_relaxed) <= 0) {
				g_postCutSettleActive.store(false, std::memory_order_release);
				const auto nodes = g_postCutSanitizedNodes.exchange(0u, std::memory_order_relaxed);
				const auto frames = g_postCutSanitizedFrames.exchange(0u, std::memory_order_relaxed);
				const auto roots = g_postCutScannedRoots.exchange(0u, std::memory_order_relaxed);
				const auto traversedRoots = g_postCutTraversedRoots.exchange(0u, std::memory_order_relaxed);
				const auto skippedRoots = g_postCutSkippedRoots.exchange(0u, std::memory_order_relaxed);
				const auto visited = g_postCutVisitedNodes.exchange(0u, std::memory_order_relaxed);
				const auto adjusted = g_postCutAdjustedObjects.exchange(0u, std::memory_order_relaxed);
				const auto skinTransformsVisited = g_postCutVisitedSkinTransforms.exchange(0u, std::memory_order_relaxed);
				const auto skinTransformsAdjusted = g_postCutAdjustedSkinTransforms.exchange(0u, std::memory_order_relaxed);
				const auto actorResets = g_postCutActorTeleportResets.exchange(0u, std::memory_order_relaxed);
				const auto flattenRoots = g_postCutFlattenedRoots.exchange(0u, std::memory_order_relaxed);
				const auto flattenFrames = g_postCutFlattenFrames.exchange(0u, std::memory_order_relaxed);
				const auto renderFrames = g_postCutSettleRenderFrames.exchange(0u, std::memory_order_relaxed);
				if (Config::Get().verboseLog || Config::Get().gpuMotionProbe) {
					logger::info("[RemoteCell] Post-cut motion settle complete (targetSec={:.1f}, renderFrames={}, flattenFrames={}, flattenRoots={}, scanFrames={}, scanRoots={}, traversedRoots={}, skippedRoots={}, visitedNodes={}, adjustedObjects={}, skinTransforms={}/{}, actorTeleportResets={}, corrections={}, cut={})",
						kPostCutMotionSettleSec, renderFrames, flattenFrames, flattenRoots, frames, roots, traversedRoots, skippedRoots, visited, adjusted, skinTransformsVisited, skinTransformsAdjusted, actorResets, nodes, g_motionCutID.load(std::memory_order_acquire));
				}
			}
		}

		if (!g_heldCell) {
			if (g_merged) {
				UnmergeFromWorld();
			}
			return;
		}

		auto* expectedParent = g_merged
		                           ? (g_heldIsExterior ? static_cast<RE::NiAVObject*>(g_mergeGroupRoot.get()) : static_cast<RE::NiAVObject*>(g_mergeParent.get()))
		                           : static_cast<RE::NiAVObject*>(g_scene.get());
		bool  healthy = (g_scene != nullptr && expectedParent != nullptr && !g_heldCells.empty());
		if (healthy) {
			for (auto* cell : g_heldCells) {
				auto* c3d = Cell3D(cell);
				if (!cell || cell->cellState.get() != RE::TESObjectCELL::CellState::kAttached || !c3d || c3d->parent != expectedParent) {
					healthy = false;
					break;
				}
			}
		}
		if (!healthy) {
			logger::warn("[RemoteCell] Held space {} changed state/parent externally (exterior={}, merged={}); clearing handle safely",
				DescribeCell(g_heldCell), g_heldIsExterior, g_merged);
			if (g_merged) {
				UnmergeFromWorld();
			}
			g_exteriorPreview.ReleaseExterior();
			RestoreMergedCollisions();
			RestoreLooseCollisions();
			RestoreMergedPortalGraph();
			RestoreMergedExteriorLOD();
			g_lodOrigRoot.reset();
			RestoreExteriorSkyMode();
			ClearExteriorStreamingState();
			EndInteriorCull();
			g_mergedCell3DAtomic.store(nullptr, std::memory_order_release);
			g_mergedCell3D = nullptr;
			g_heldCell = nullptr;
			g_heldCells.clear();
			g_heldIsExterior = false;
			g_heldColdExterior = false;
			g_cityGate = {};
			g_heldWorldSpace = nullptr;
			g_heldColdDirX = 0;
			g_heldColdDirY = 0;
			g_heldDoor = 0;
			g_heldLinkedDoorID = 0;
			g_ready = false;
			g_actorsPromoted = false;
			g_exteriorRefreshSkipped.clear();
			g_exteriorRefreshAccum = 0.0f;
			g_exteriorMergedSec = 0.0f;
			LightScene::Retire(std::move(g_scene));
			return;
		}

		if (g_merged) {
			g_roomPreview.CheckItems();
			if (!g_heldIsExterior && g_actorPreview.open && !g_actorPreview.late && Clock::now() >= g_actorPreview.next) {
				StopActorWindow("early");
				g_actorPreview.late = true;
				ReadActors(g_actorPreview.link, g_heldCell, "late", true);
			}
			bool anyAdopted = false;
			if (g_heldIsExterior) {
				anyAdopted |= ProcessExteriorPersistentSlice();
				anyAdopted |= AdoptReadyExteriorPersistent();
			}
			if (g_heldIsExterior && g_mergeGroupRoot) {
				g_exteriorMergedSec += a_delta;
				if (GatePreview::trace.Active() && !g_previewTrace.later && g_exteriorMergedSec >= 1.0f) {
					g_previewTrace.later = true;
					GatePreview::trace.Later();
				}
				g_exteriorRefreshAccum += a_delta;
				const float interval = (g_exteriorMergedSec < 2.5f) ? 0.10f : 0.50f;
				if (anyAdopted || g_exteriorRefreshAccum >= interval) {
					g_exteriorRefreshAccum = 0.0f;
					RefreshExteriorMergedSubtree();
				}
			}
			if (Config::Get().animateMergedRefs && !g_mergedAnimated.empty()) {
				// SE 514188 / AE 400333: engine cumulative animation clock (monotonically incremented in TES::Update).
				// Feeding a_delta (~0.016s) instead of cumulative time made warm-cell controllers jump backwards (-150s+).
				static REL::Relocation<float*> engineAnimTime{ REL::RelocationID(514188, 400333) };
				const float                    rawTime = engineAnimTime.get() ? *engineAnimTime.get() : a_delta;
				const float                    animTime = (std::isfinite(rawTime) && rawTime > 0.0f) ? rawTime : a_delta;
				for (const auto& obj : g_mergedAnimated) {
					if (obj && !obj->GetAppCulled()) {
						RE::NiUpdateData upd{ animTime, RE::NiUpdateData::Flag::kNone };
						obj->UpdateSelectedDownwardPass(upd, 0);
					}
				}
			}
			return;
		}

		if (g_heldIsExterior) {
			ProcessExteriorPersistentSlice();
			AdoptReadyExteriorPersistent();
			g_exteriorPreview.PumpColdRestore();
			if (HoldingCityGate()) GateDistance::Pump(DistanceKey(), g_heldWorldSpace);
		}

		for (auto* cell : g_heldCells) {
			if (auto* c3d = Cell3D(cell)) {
				LightScene::Adopt(g_scene.get(), c3d);
			}
		}

		int queued = 0;
		for (auto* cell : g_heldCells) {
			if (auto* loaded = cell ? cell->GetRuntimeData().loadedData : nullptr) {
				queued += static_cast<int>(loaded->queuedRefCount) + static_cast<int>(loaded->criticalQueuedRefCount);
			}
		}
		const std::size_t syncRemaining = (g_exteriorSyncCursor < g_exteriorPersistentSync.size())
		                                      ? (g_exteriorPersistentSync.size() - g_exteriorSyncCursor)
		                                      : 0u;
		const int         totalPending = queued + static_cast<int>(syncRemaining);
		const bool        queueEmpty = (totalPending == 0);
		if (!queueEmpty && totalPending == g_lastQueued) {
			g_stuckSec += a_delta;
		} else {
			g_stuckSec = 0.0f;
		}
		g_lastQueued = totalPending;

		const auto& cfg = Config::Get();
		if (!g_heldIsExterior && !g_actorsPromoted && (queueEmpty || g_stuckSec >= cfg.stuckTimeoutSec)) {
			g_actorsPromoted = true;
			int promoted = 0;
			for (auto* cell : g_heldCells) {
				promoted += PromoteActorsToHigh(cell);
			}
			if (cfg.verboseLog)
				logger::info("[ActorPreview] promote door={:08X} cell={:08X} requested={} pending={}", g_heldDoor, g_heldCell->GetFormID(), promoted, totalPending);
			if (promoted > 0) {
				// Let Update re-check queued counts if promoting queued actor 3D loads.
				g_quietSec = 0.0f;
				return;
			}
		}

		const bool quiet = queueEmpty || (g_stuckSec >= cfg.stuckTimeoutSec);
		g_quietSec = quiet ? (g_quietSec + a_delta) : 0.0f;

		if (!g_ready && g_quietSec >= cfg.readyQuietSec) {
			if (g_heldIsExterior) {
				AdoptReadyExteriorPersistent();
				// Ensure the exterior linked door itself has 3D so DoorGeometry can align & hide it cleanly.
				if (g_heldLinkedDoorID != 0) {
					if (auto* linked = RE::TESForm::LookupByID<RE::TESObjectREFR>(g_heldLinkedDoorID)) {
						if (!linked->Get3D(false)) {
							linked->Load3D(false);
						}
						if (linked->Get3D(false)) {
							auto* worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
							AdoptExteriorPersistentRef(g_heldCell, linked, worldScene);
						}
					}
				}
			}
			g_ready = true;
			PreRestoreExteriorFloors();
			RecordInteriorQueue("ready");
			if (cfg.verboseLog) {
				const double ms = std::chrono::duration<double, std::milli>(Clock::now() - g_attachedAt).count();
				logger::info("[RemoteCell] Pre-attach READY: {} (exterior={}, cells={}, persistentAdopted={}) in {:.1f} ms (queued={}, stuckTimedOut={})",
					DescribeCell(g_heldCell), g_heldIsExterior, g_heldCells.size(), g_borrowedPersistent.size(),
					ms, queued, (!queueEmpty && quiet));
				if (HoldingCityGate()) {
					auto* linked = RE::TESForm::LookupByID<RE::TESObjectREFR>(g_cityGate.linkedDoor);
					auto* root = linked ? linked->Get3D(false) : nullptr;
					logger::info("[CityGate] ready door={:08X} linked={:08X} linkedInPreview={} elapsedMs={:.0f} queued={}",
						g_cityGate.sourceDoor, g_cityGate.linkedDoor, root && IsUnderAnyHeldCell(root), ms, queued);
				}
			}
			if (g_heldIsExterior) {
				if (HoldingCityGate()) TraceGateModel("sourceReady", g_previewScenery.serial, g_cityGate.sourceDoor);
				for (std::size_t i = 0; i < g_gateRefs.count; ++i)
					TraceGateModel("ready", g_previewScenery.serial, g_gateRefs.ids[i]);
			}
			if (g_heldIsExterior) LogCoverage("ready", g_heldDoor, g_heldCell->GetFormID(), &g_heldCells);
		}
	}

	void StepAtEndOfFrame()
	{
		if (!g_heldCell || !g_ready || g_attachingRemote || g_detachingRemote || g_handedRoom) {
			return;
		}
		if (g_heldIsExterior) {
			g_exteriorPreview.Step();
			return;
		}
		const PreviewPhysics::Space space{ g_heldIsExterior, g_heldCell->IsInteriorCell() };
		const bool preview = g_merged && space.CanPromote() && !g_roomPreview.trial.stop;
		if (HoldingCityGate() || (!preview && !space.CanStep(g_merged))) {
			return;
		}
		if (g_heldCell->cellState.get() != RE::TESObjectCELL::CellState::kAttached) {
			return;
		}
		if (auto* ui = RE::UI::GetSingleton(); !ui || ui->GameIsPaused()) {
			return;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* hostCell = player ? player->GetParentCell() : nullptr;
		if (preview && (!hostCell || !hostCell->IsAttached() || !hostCell->GetRuntimeData().loadedData ||
		                !g_heldCell->GetRuntimeData().loadedData || hostCell == g_heldCell)) {
			g_roomPreview.trial.Stop("handover");
			return;
		}
		if (!hostCell || hostCell == g_heldCell) {
			return;
		}
		auto* world = g_heldCell->GetbhkWorld();
		auto* hostWorld = hostCell->GetbhkWorld();
		if (!world || world == hostWorld) {
			if (preview) g_roomPreview.trial.Stop("world");
			return;
		}
		using StepFn = void (*)(RE::bhkWorld*, bool);
		auto* vtbl = *reinterpret_cast<StepFn**>(world);
		if (!vtbl || !vtbl[0x32]) {
			if (preview) g_roomPreview.trial.Stop("slot");
			return;
		}
		// Match RoomAttachHook: bhkWorld::toggleCollision shifted from +0xC5F9 to +0xC701 on AE >= 1.7.99.
		const auto toggleOffset = Hooks::Offset<std::uintptr_t>(0xC5F9, 0xC5F9, 0xC5F9, 0xC701);
		if (*(reinterpret_cast<const std::uint8_t*>(world) + toggleOffset) == 0) {
			if (preview) g_roomPreview.trial.Stop("collision");
			return;
		}
		if (preview && !g_roomPreview.Take(player, hostCell, RoomPreview::ReadWorlds(world, hostWorld),
		                                 reinterpret_cast<std::uintptr_t>(vtbl[0x32]))) return;
		// SE 1.5.97 bhkWorld::vfunc[0x32] (76018). One call only, never force collision or catch up.
		vtbl[0x32](world, false);
		if (preview) {
			auto& trial = g_roomPreview.trial;
			if (!g_merged || !trial.inFlight || !g_heldCell || !g_heldCell->IsAttached() ||
			    player->GetParentCell() != hostCell || !hostCell->IsAttached() ||
			    !g_heldCell->GetRuntimeData().loadedData || !hostCell->GetRuntimeData().loadedData ||
			    g_heldCell->GetbhkWorld() != world || hostCell->GetbhkWorld() != hostWorld) {
				trial.Stop("handover");
				return;
			}
			const float before = trial.last.roomEnd;
			if (!trial.Finish(RoomPreview::ReadWorlds(world, hostWorld))) return;
			if (trial.calls == 1) {
				g_roomPreview.nextCheck = {};
				if (Config::Get().verboseLog) {
					logger::info("[RoomPhysics] first batch={} calls=1 before={:.9g} roomEnd={:.9g} hostEnd={:.9g}",
						g_roomPreview.batch, before, trial.last.roomEnd, trial.last.hostEnd);
				}
			}
		}
	}

	void Release(bool a_handOver, bool a_immediate, const LoadingFlowDoorContext* a_hostGate)
	{
		g_borrowedModels = {};
		if (a_handOver) CancelGateFallback();
		if (a_handOver) {
			g_switchWatch = {};
			g_bridgeWatch = {};
			g_coldStatics = {};
			g_gateCut = {};
			g_gateFollow = {};
			if (g_merged && g_heldIsExterior && g_heldCell)
				LogCoverage("closing", g_heldDoor, g_heldCell->GetFormID(), &g_heldCells);
			BeginStaticTrace();
		}
		if (g_merged) {
			UnmergeFromWorld();
		}
		g_exteriorPreview.ReleaseExterior();
		if (!g_heldCell) {
			return;
		}
		if (HoldingCityGate() && !a_handOver && Config::Get().verboseLog) {
			logger::info("[GateModel] release batch={} door={:08X} ready={} immediate={} elapsedMs={:.0f} pending={} quiet={:.3f} stuck={:.3f}",
				g_previewScenery.serial, g_heldDoor, g_ready, a_immediate, ElapsedAttachMs(), g_lastQueued, g_quietSec, g_stuckSec);
			TraceGateModel("linkedRelease", g_previewScenery.serial, g_heldLinkedDoorID);
		}
		if (!g_heldIsExterior) {
			if (!a_handOver && !g_ready) RecordInteriorQueue(a_immediate ? "unreadyRelease" : "cancel");
			if (a_handOver && g_actorPreview.link.Matches(g_heldDoor, g_heldCell->GetFormID())) {
				g_actorArrival = g_actorPreview.link;
				g_actorAfter = {};
			}
			g_actorPreview.link = {};
		}
		const bool hostFallback = a_hostGate && a_immediate && !a_handOver && PrepareHostGate(*a_hostGate);
		auto*                           cell = std::exchange(g_heldCell, nullptr);
		auto                            cells = std::move(g_heldCells);
		g_heldCells.clear();
		const bool                      wasExterior = std::exchange(g_heldIsExterior, false);
		const bool                      wasColdExterior = std::exchange(g_heldColdExterior, false);
		const auto                      gate = std::exchange(g_cityGate, CityGate::Link{});
		auto*                           wasWorldSpace = std::exchange(g_heldWorldSpace, nullptr);
		g_heldGridX = 0;
		g_heldGridY = 0;
		g_heldColdDirX = 0;
		g_heldColdDirY = 0;
		const RE::FormID                doorID = std::exchange(g_heldDoor, 0u);
		g_heldLinkedDoorID = 0;
		const bool                      wasReady = std::exchange(g_ready, false);
		auto                            borrowedPersistent = std::move(g_borrowedPersistent);
		auto                            deferredWater = g_deferredWater;
		ClearExteriorStreamingState();
		g_actorsPromoted = false;
		g_exteriorRefreshSkipped.clear();
		g_exteriorRefreshAccum = 0.0f;
		g_exteriorMergedSec = 0.0f;
		EndInteriorCull();
		g_mergedCell3DAtomic.store(nullptr, std::memory_order_release);
		g_mergedCell3D = nullptr;
		RestoreMergedCollisions();
		RestoreLooseCollisions();
		RestoreMergedPortalGraph();
		RestoreMergedExteriorLOD();
		g_lodOrigRoot.reset();
		RestoreExteriorSkyMode();

		auto* tes = RE::TES::GetSingleton();
		auto* player = RE::PlayerCharacter::GetSingleton();

		if (wasExterior) {
			// Safe exterior handover (SE 13172 +0x170) only skips already-kAttached cells that live inside
			// the engine's saved exterior grid (saveGridX != INT_MAX and matching worldSpace). Any held cell
			// NOT in tes->gridCells (e.g. cold interior save load or far-shifted exit) MUST be detached before
			// teleport so cold setup (0x14015BBE3) never double-attaches an already-kAttached cell.
			std::unordered_set<const RE::TESObjectCELL*> savedGridSet;
			const bool                                   saveGridMatches =
				!gate.sourceDoor && a_handOver && Config::Get().handOverExterior && g_gridReadyHooked &&
				tes && tes->objRoot && g_scene != nullptr &&
				TesSaveGridX(tes) != std::numeric_limits<std::int32_t>::max() &&
				TesWorldSpace(tes) == wasWorldSpace &&
				tes->gridCells && tes->gridCells->cells && tes->gridCells->length > 0;
			if (saveGridMatches) {
				const std::uint32_t total = tes->gridCells->length * tes->gridCells->length;
				for (std::uint32_t i = 0; i < total; ++i) {
					if (auto* gc = tes->gridCells->cells[i]) {
						savedGridSet.insert(gc);
					}
				}
			}
			if (gate.sourceDoor && Config::Get().verboseLog) {
				logger::info("[CityGate] release door={:08X} to={:08X} crossing={} ready={} savedGrid={} cells={}",
					gate.sourceDoor, gate.destinationWorld, a_handOver, wasReady, saveGridMatches, cells.size());
			}

			std::vector<RE::TESObjectCELL*> toHandOver;
			std::vector<RE::TESObjectCELL*> toDetach;
			for (auto* c : cells) {
				if (!c || (player && c == player->GetParentCell())) {
					continue;
				}
				if (saveGridMatches && savedGridSet.contains(c)) {
					toHandOver.push_back(c);
				} else {
					toDetach.push_back(c);
				}
			}

			if (!toHandOver.empty()) {
				std::vector<RE::NiAVObject*> handedRoots;
				handedRoots.reserve(toHandOver.size());
				for (auto* c : toHandOver) {
					if (auto* c3d = Cell3D(c)) {
						handedRoots.push_back(c3d);
					}
				}
				LightScene::Dispose(g_handedExteriorLights);
				g_handedExteriorLights = LightScene::Take(g_scene.get(), [&](const RE::BSLight* a_light) {
					for (auto* r : handedRoots) {
						if (LightScene::LightUnder(a_light, r)) {
							return true;
						}
					}
					return false;
				});
				LightScene::Clear(g_scene.get());

				// Restore any reparented persistent refs (origParent != nullptr, e.g. persistentCell) back to
				// their original parent BEFORE TES::SwitchToExterior attaches persistentCell, while keeping
				// freshly loaded (origParent == nullptr) refs on handed cells and detaching them from toDetach.
				std::vector<RE::FormID> ownedWithoutOrigParent;
				RestoreBorrowedPersistentFromCells(borrowedPersistent, cells, true, &ownedWithoutOrigParent);
				if (!toDetach.empty() && !ownedWithoutOrigParent.empty()) {
					std::vector<BorrowedPersistent> onlyOwned;
					onlyOwned.reserve(ownedWithoutOrigParent.size());
					for (const RE::FormID id : ownedWithoutOrigParent) {
						onlyOwned.push_back(BorrowedPersistent{ id, nullptr });
					}
					RestoreBorrowedPersistentFromCells(onlyOwned, toDetach, false, nullptr);
				}

				g_handedExterior.clear();
				for (auto* c : toHandOver) {
					auto* c3d = Cell3D(c);
					if (c3d && c3d->parent == g_scene.get() &&
					    c->cellState.get() == RE::TESObjectCELL::CellState::kAttached) {
						RE::NiPointer<RE::NiAVObject> keep(c3d);
						g_scene->DetachChild(c3d);
						tes->objRoot->AttachChild(c3d, true);
						g_handedExterior.push_back(c);
					}
				}
				int extraDetached = 0;
				for (auto* c : toDetach) {
					auto* c3d = Cell3D(c);
					if (c3d && c3d->parent == g_scene.get()) {
						RE::NiPointer<RE::NiAVObject> keep(c3d);
						g_scene->DetachChild(c3d);
						DetachCell(c, true);
						++extraDetached;
					}
				}
				g_handedPersistentIDs = std::move(ownedWithoutOrigParent);
				if (Config::Get().verboseLog) {
					logger::info("[RemoteCell] Handed {} exterior cell(s) directly to objRoot for GridReadyHook (detachedOutsideGrid={}, lights={}, persistent={}, restoredOrig={}, door=0x{:08X}, ready={})",
						g_handedExterior.size(), extraDetached, g_handedExteriorLights.size(), g_handedPersistentIDs.size(),
						borrowedPersistent.size() - g_handedPersistentIDs.size(), doorID, wasReady);
				}
			} else {
				LightScene::Clear(g_scene.get());
				// No saved-grid handover. Keep ID-only recovery separate from g_handedPersistentIDs.
				if (a_handOver) TraceScenery(g_staticTrace.scenery, "unmerged");
				const ColdStatics::Cut cut{ wasColdExterior, wasReady, a_handOver, saveGridMatches };
				const bool trackWater = cut.CanCollect() && wasWorldSpace && deferredWater.count &&
					Config::Get().restoreSweptWater && Config::Get().deferColdWater &&
					deferredWater.Matches(g_previewScenery.serial, wasWorldSpace->GetFormID(), cell->GetFormID());
				if (cut.CanCollect() && wasWorldSpace && (trackWater || (RecoveryOptions().Any() && !borrowedPersistent.empty()))) {
					try {
						g_coldStatics.ids.reserve(borrowedPersistent.size() + (trackWater ? deferredWater.count : 0));
						g_coldStatics.sweepBatch = trackWater ? deferredWater.batch : 0;
						g_coldStatics.world = wasWorldSpace->GetFormID();
						g_coldStatics.center = cell->GetFormID();
					} catch (...) {
						g_coldStatics = {};
						logger::warn("[ColdStatics] skipped candidate allocation failed");
					}
				}
				if (a_handOver) BeginGateCut(g_gateRefs, toDetach, wasWorldSpace, cell, cut);
				auto* gateBatch = a_handOver && g_gateCut.count ? &g_gateCut : nullptr;
				if (hostFallback && g_hostGate.gates.count) gateBatch = &g_hostGate.gates;
				auto* audit = a_handOver && g_staticTrace.center ? &g_staticTrace.attachments : nullptr;
				const auto& cfg = Config::Get();
				const bool tracking = wasWorldSpace && g_borrowedModels.Begin(g_previewScenery.serial,
					wasWorldSpace->GetFormID(), cell->GetFormID(), cut,
					cfg.enabled && cfg.recoverBorrowedModels, borrowedPersistent.size());
				auto* borrowedBatch = tracking ? &g_borrowedModels : nullptr;
				if (hostFallback && g_hostGate.models.serial) borrowedBatch = &g_hostGate.models;
				RestoreBorrowedPersistentFromCells(borrowedPersistent, toDetach, true, nullptr,
					a_handOver && g_coldStatics.center ? &g_coldStatics : nullptr, gateBatch, audit,
					borrowedBatch);
				if (hostFallback) TraceScenery(g_hostGate.scenery, "hostAfterBorrow");
				if (tracking && cfg.verboseLog) logger::info("[BorrowedModel] selected batch={} world={:08X} center={:08X} candidates={}",
					g_borrowedModels.serial, g_borrowedModels.world, g_borrowedModels.center, g_borrowedModels.rows.size());
				if (!a_handOver && gate.linkedDoor) TraceGateModel("afterBorrow", g_previewScenery.serial, gate.linkedDoor);
				// Only this crossing can issue swept-water candidates. Other sweep callers use neither queue.
				auto* swept = a_handOver && g_staticTrace.center ? &g_staticTrace.swept : nullptr;
				if (swept) TraceScenery(g_staticTrace.scenery, "preSweep");
				auto* tracked = trackWater && g_coldStatics.sweepBatch ? &deferredWater : nullptr;
				const auto beforeSweep = g_coldStatics.ids.size();
				const std::uint32_t strandedDetached = DetachStrandedPersistentFromCells(wasWorldSpace, toDetach, swept,
					tracked, tracked ? &g_coldStatics : nullptr, gateBatch, audit);
				if (!a_handOver && gate.linkedDoor) TraceGateModel("afterSweep", g_previewScenery.serial, gate.linkedDoor);
				if (hostFallback) {
					const auto& host = g_hostGate;
					const bool removed = host.gates.count && host.gates.entries[0].origin != GateRecovery::Origin::None;
					if (cfg.verboseLog) {
						logger::info("[GateFallback] released batch={} door={:08X} from={:08X} dest={:08X} peer={:08X} gateDetached={} borrowed={}",
							host.watch.serial, gate.sourceDoor, host.watch.from, host.watch.center, gate.linkedDoor, removed, host.models.rows.size());
					}
					if (!removed && host.models.rows.empty()) CancelGateFallback();
				}
				if (gateBatch && cfg.verboseLog) {
					for (std::size_t i = 0; i < gateBatch->count; ++i) {
						const auto& item = gateBatch->entries[i];
						if (item.origin == GateRecovery::Origin::None) continue;
						logger::info("[GateModel] detached batch={} ref={:08X} cell={:08X} path={}",
							gateBatch->serial, item.before.ref, item.before.cell,
							item.origin == GateRecovery::Origin::Borrowed ? "borrowed" : "sweep");
					}
				}
				if (tracked && cfg.verboseLog) {
					logger::info("[SweptWater] selected batch={} center={:08X} tracked={} candidates={}",
						tracked->batch, g_coldStatics.center, tracked->count, g_coldStatics.ids.size() - beforeSweep);
				}
				if (swept) {
					g_staticTrace.sweptRecorded = true;
					g_staticTrace.scenery.sweepObserved = true;
					TraceScenery(g_staticTrace.scenery, "detached");
					TraceStaticOwnership("detached", Clock::now(), true);
				}
				// On a_handOver fallback (cold interior save where saveGrid == INT_MAX), detach synchronously
				// so TES::SwitchToExterior never collides with cells still sitting in g_pendingDetaches.
				const bool deferDetach = !a_immediate && !a_handOver && SeamlessTravel::EndOfFrameHooked();
				const auto now = Clock::now();
				int        queuedCnt = 0;
				int        immCnt = 0;
				for (auto* c : toDetach) {
					auto* c3d = Cell3D(c);
					if (!c3d || c3d->parent != g_scene.get()) {
						continue;
					}
					if (deferDetach) {
						RE::NiPointer<RE::NiAVObject> keep(c3d);
						g_scene->DetachChild(c3d);
						PendingDetachRoot()->AttachChild(c3d, true);
						auto*     loaded = c->GetRuntimeData().loadedData;
						const int queued = loaded ? (static_cast<int>(loaded->queuedRefCount) + static_cast<int>(loaded->criticalQueuedRefCount)) : 0;
						g_pendingDetaches.push_back(PendingDetach{ c, wasWorldSpace, doorID, wasReady, now, now, queued == 0 });
						++queuedCnt;
					} else {
						RE::NiPointer<RE::NiAVObject> keep(c3d);
						g_scene->DetachChild(c3d);
						DetachCell(c, true);
						++immCnt;
					}
				}
				if (swept) TraceScenery(g_staticTrace.scenery, "cellsDetached");
				if (cfg.verboseLog) {
					logger::info("[RemoteCell] Released exterior block around {} (door=0x{:08X}, handOverReq={}, saveGridOk={}, ready={}, deferred={}, immediate={}, unparentedPersistent={})",
						DescribeCell(cell), doorID, a_handOver, saveGridMatches, wasReady, queuedCnt, immCnt, strandedDetached);
				}
			}
		} else {
			auto* cell3D = Cell3D(cell);
			const bool canHand = a_handOver && tes && tes->objRoot && cell3D && cell3D->parent == g_scene.get() &&
			                     cell->cellState.get() == RE::TESObjectCELL::CellState::kAttached &&
			                     (!player || cell != player->GetParentCell());

			if (canHand) {
				TakeRoomLights(g_scene.get(), cell3D);
				LightScene::Clear(g_scene.get());
				RE::NiPointer<RE::NiAVObject> keep(cell3D);
				g_scene->DetachChild(cell3D);
				KeptRoot()->AttachChild(cell3D, true);
				g_handedRoom = cell;
				if (Config::Get().verboseLog) {
					logger::info("[RemoteCell] Handed {} (door 0x{:08X}, ready={}) to keptRoot for RoomAttachHook",
						DescribeCell(cell), doorID, wasReady);
				}
			} else {
				LightScene::Clear(g_scene.get());
				if (cell3D && cell3D->parent == g_scene.get() && (!player || cell != player->GetParentCell())) {
					const bool deferDetach = !a_immediate && SeamlessTravel::EndOfFrameHooked();
					if (deferDetach) {
						RE::NiPointer<RE::NiAVObject> keep(cell3D);
						g_scene->DetachChild(cell3D);
						PendingDetachRoot()->AttachChild(cell3D, true);
						auto*      loaded = cell->GetRuntimeData().loadedData;
						const int  queued = loaded ? (static_cast<int>(loaded->queuedRefCount) + static_cast<int>(loaded->criticalQueuedRefCount)) : 0;
						const auto now = Clock::now();
						g_pendingDetaches.push_back(PendingDetach{ cell, nullptr, doorID, wasReady, now, now, queued == 0 });
						if (Config::Get().verboseLog) {
							logger::info("[RemoteCell] Deferred detach queued for {} (door 0x{:08X}, ready={}, queued={})",
								DescribeCell(cell), doorID, wasReady, queued);
						}
					} else {
						RE::NiPointer<RE::NiAVObject> keep(cell3D);
						g_scene->DetachChild(cell3D);
						DetachCell(cell, true);
						if (Config::Get().verboseLog) {
							logger::info("[RemoteCell] Released {} back to engine immediately (door 0x{:08X}, ready={})",
								DescribeCell(cell), doorID, wasReady);
						}
					}
				} else if (Config::Get().verboseLog) {
					logger::info("[RemoteCell] Dropped stale reference to {}", DescribeCell(cell));
				}
			}
		}

		g_quietSec = 0.0f;
		g_stuckSec = 0.0f;
		g_lastQueued = 0;
		LightScene::Retire(std::move(g_scene));
	}

	void FlushPendingDetaches(bool a_forceAll)
	{
		if (g_pendingDetaches.empty() || g_attachingRemote || g_detachingRemote) {
			return;
		}
		auto*      player = RE::PlayerCharacter::GetSingleton();
		const auto now = Clock::now();

		for (std::size_t i = 0; i < g_pendingDetaches.size();) {
			auto& entry = g_pendingDetaches[i];
			auto* cell = entry.cell;
			auto* cell3D = cell ? Cell3D(cell) : nullptr;
			const bool validToDetach = cell &&
			                           (!player || cell != player->GetParentCell()) &&
			                           cell->cellState.get() == RE::TESObjectCELL::CellState::kAttached &&
			                           cell3D && g_pendingDetachRoot && cell3D->parent == g_pendingDetachRoot.get();
			if (!validToDetach) {
				if (cell3D && g_pendingDetachRoot && cell3D->parent == g_pendingDetachRoot.get()) {
					g_pendingDetachRoot->DetachChild(cell3D);
				}
				if (Config::Get().verboseLog) {
					logger::info("[RemoteCell] Dropping stale deferred detach entry for {}", DescribeCell(cell));
				}
				g_pendingDetaches.erase(g_pendingDetaches.begin() + static_cast<std::ptrdiff_t>(i));
				continue;
			}

			auto*     loaded = cell->GetRuntimeData().loadedData;
			const int queued = loaded ? (static_cast<int>(loaded->queuedRefCount) + static_cast<int>(loaded->criticalQueuedRefCount)) : 0;
			if (queued == 0) {
				if (!entry.queueWasEmpty) {
					entry.queueWasEmpty = true;
					entry.quietSince = now;
				}
			} else {
				entry.queueWasEmpty = false;
			}

			const float totalAge = std::chrono::duration<float>(now - entry.queuedAt).count();
			const float quietAge = entry.queueWasEmpty ? std::chrono::duration<float>(now - entry.quietSince).count() : 0.0f;
			const bool  timedOut = (!a_forceAll && totalAge >= kDetachSafetyTimeoutSec);
			const bool  readyToDetach = a_forceAll ||
			                           (entry.wasReady && queued == 0) ||
			                           (entry.queueWasEmpty && quietAge >= kUnreadyDetachQuietSec) ||
			                           timedOut;
			if (!readyToDetach) {
				++i;
				continue;
			}

			const PendingDetach item = entry;
			// Erase BEFORE DetachCell so Holds()/UnloadHook does not block our own detach.
			g_pendingDetaches.erase(g_pendingDetaches.begin() + static_cast<std::ptrdiff_t>(i));

			const auto beforeCleanup = Clock::now();
			if (item.worldSpace) {
				DetachStrandedPersistentFromCells(item.worldSpace, { item.cell });
			}
			const auto beforeUnlink = Clock::now();
			RE::NiPointer<RE::NiAVObject> keep(cell3D);
			g_pendingDetachRoot->DetachChild(cell3D);
			const auto beforeDetach = Clock::now();
			DetachCell(item.cell, true);
			const auto afterDetach = Clock::now();
			if (Config::Get().gpuMotionProbe) {
				using Millis = std::chrono::duration<double, std::milli>;
				logger::info("[RemoteCell] Deferred detach completed for {} (door 0x{:08X}, ready={}, waited={:.0f} ms, queued={}, forced={}, timedOut={}) cleanupMs={:.3f} unlinkMs={:.3f} detachMs={:.3f}",
					DescribeCell(item.cell), item.doorID, item.wasReady, totalAge * 1000.0f, queued, a_forceAll, timedOut,
					Millis(beforeUnlink - beforeCleanup).count(), Millis(beforeDetach - beforeUnlink).count(), Millis(afterDetach - beforeDetach).count());
			} else if (Config::Get().verboseLog) {
				logger::info("[RemoteCell] Deferred detach completed for {} (door 0x{:08X}, ready={}, waited={:.0f} ms, queued={}, forced={}, timedOut={})",
					DescribeCell(item.cell), item.doorID, item.wasReady, totalAge * 1000.0f, queued, a_forceAll, timedOut);
			}

			if (!a_forceAll) {
				// At most one DetachCell per EndOfFrame to avoid frame hitches.
				break;
			}
		}
	}

	void FlushPendingDetachFor(RE::FormID a_cellID)
	{
		if (a_cellID == 0 || g_pendingDetaches.empty() || g_attachingRemote || g_detachingRemote) {
			return;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		for (std::size_t i = 0; i < g_pendingDetaches.size(); ++i) {
			if (!g_pendingDetaches[i].cell || g_pendingDetaches[i].cell->GetFormID() != a_cellID) {
				continue;
			}
			const PendingDetach item = g_pendingDetaches[i];
			g_pendingDetaches.erase(g_pendingDetaches.begin() + static_cast<std::ptrdiff_t>(i));
			auto* cell3D = Cell3D(item.cell);
			if ((!player || item.cell != player->GetParentCell()) &&
			    item.cell->cellState.get() == RE::TESObjectCELL::CellState::kAttached &&
			    cell3D && g_pendingDetachRoot && cell3D->parent == g_pendingDetachRoot.get()) {
				if (item.worldSpace) {
					DetachStrandedPersistentFromCells(item.worldSpace, { item.cell });
				}
				RE::NiPointer<RE::NiAVObject> keep(cell3D);
				g_pendingDetachRoot->DetachChild(cell3D);
				DetachCell(item.cell, true);
				if (Config::Get().verboseLog) {
					logger::info("[RemoteCell] Flushed deferred detach immediately for incoming cell {}",
						DescribeCell(item.cell));
				}
			} else if (cell3D && g_pendingDetachRoot && cell3D->parent == g_pendingDetachRoot.get()) {
				g_pendingDetachRoot->DetachChild(cell3D);
			}
			return;
		}
	}

	void ReturnHandedRoom()
	{
		g_borrowedModels = {};
		g_gateCut = {};
		g_coldStatics = {};
		auto* cell = std::exchange(g_handedRoom, nullptr);
		g_roomTaken = nullptr;
		auto* tes = RE::TES::GetSingleton();
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (cell) {
			auto* cell3D = Cell3D(cell);
			if (cell3D && g_keptRoot && cell3D->parent == g_keptRoot.get() && tes && tes->objRoot &&
				cell->cellState.get() == RE::TESObjectCELL::CellState::kAttached &&
				(!player || cell != player->GetParentCell())) {
				RE::NiPointer<RE::NiAVObject> keep(cell3D);
				g_keptRoot->DetachChild(cell3D);
				tes->objRoot->AttachChild(cell3D, true);
				DetachCell(cell, true);
				logger::warn("[RemoteCell] ReturnHandedRoom detached unconsumed {}", DescribeCell(cell));
			}
		}
		if (!g_handedExterior.empty()) {
			auto handed = std::move(g_handedExterior);
			g_handedExterior.clear();
			std::unordered_set<const RE::TESObjectCELL*> activeGrid;
			if (tes && tes->gridCells && tes->gridCells->cells) {
				const std::uint32_t total = tes->gridCells->length * tes->gridCells->length;
				for (std::uint32_t i = 0; i < total; ++i) {
					if (tes->gridCells->cells[i]) {
						activeGrid.insert(tes->gridCells->cells[i]);
					}
				}
			}
			int detached = 0;
			for (auto* c : handed) {
				if (!c || activeGrid.contains(c) || (player && c == player->GetParentCell())) {
					continue;
				}
				auto* c3d = Cell3D(c);
				if (c->cellState.get() == RE::TESObjectCELL::CellState::kAttached && c3d && tes && tes->objRoot && c3d->parent == tes->objRoot) {
					RE::NiPointer<RE::NiAVObject> keep(c3d);
					tes->objRoot->DetachChild(c3d);
					DetachCell(c, true);
					++detached;
				}
			}
			if (detached > 0) {
				logger::warn("[RemoteCell] ReturnHandedRoom detached {} unconsumed exterior cell(s)", detached);
			}
		}
		g_handedPersistentIDs.clear();
		LightScene::Dispose(g_handedExteriorLights);
		LightScene::Dispose(g_handedRoomLights);
		g_handedRoomShadowLights.clear();
	}

	void OnTeleportArrived(RE::PlayerCharacter* a_player)
	{
		if (g_actorArrival.batch) {
			auto* actual = a_player ? a_player->GetParentCell() : nullptr;
			if (actual && actual->GetFormID() == g_actorArrival.cell && actual->IsInteriorCell()) {
				ReadActors(g_actorArrival, actual, "arrived", Config::Get().verboseLog, true);
				g_actorAfter = Clock::now() + std::chrono::seconds(2);
			} else g_actorArrival = {};
		}
		MotionProbe::SetWorldMotionDue(Config::Get().worldMotionFallback);
		// Also follow a cold exit with no handed cells. Inspect the live grid on a later player update.
		g_arrivalCell = 0;
		if (a_player && Config::Get().gpuMotionProbe) {
			if (auto* cell = a_player->GetParentCell(); cell && !cell->IsInteriorCell()) {
				g_arrivalCell = cell->GetFormID();
				g_arrivalCheck = Clock::now() + std::chrono::seconds(2);
			}
		}
		auto* liveWorld = g_arrivalCell ? a_player->GetWorldspace() : nullptr;
		if (!liveWorld || liveWorld->GetFormID() != g_staticTrace.world || g_arrivalCell != g_staticTrace.center)
			g_staticTrace = {};
		if (g_handedExterior.empty() && g_handedPersistentIDs.empty() && g_handedExteriorLights.empty()) {
			TraceStaticOwnership("cold");
			TraceScenery(g_staticTrace.scenery, "cold");
			TraceAttachments(SampleTime::Cold);
			RecoverColdStatics(a_player);
			RecoverGateModels(a_player, g_gateCut);
			RecoverBorrowedModels(a_player, g_borrowedModels);
			TraceScenery(g_staticTrace.scenery, "recovered");
			TraceAttachments(SampleTime::Recovered);
			const auto& sample = g_staticTrace.scenery;
			if (sample.serial && Drawbridge::Exit(sample.world, sample.center, sample.previewDoor)) {
				g_bridgeWatch = sample;
				g_bridgeCheck = g_arrivalCheck + std::chrono::milliseconds(250);
				g_bridgeExpiry = g_arrivalCheck + std::chrono::seconds(90);
			}
			return;
		}
		auto* tes = RE::TES::GetSingleton();
		g_borrowedModels = {};
		auto  handed = std::move(g_handedExterior);
		g_handedExterior.clear();
		auto  persistent = std::move(g_handedPersistentIDs);
		g_handedPersistentIDs.clear();
		auto  extLights = std::move(g_handedExteriorLights);
		g_handedExteriorLights.clear();

		std::unordered_set<const RE::TESObjectCELL*>          activeGrid;
		std::unordered_map<std::uint32_t, RE::TESObjectCELL*> gridByCoord;
		if (tes && tes->gridCells && tes->gridCells->cells) {
			const std::uint32_t total = tes->gridCells->length * tes->gridCells->length;
			for (std::uint32_t i = 0; i < total; ++i) {
				if (auto* gc = tes->gridCells->cells[i]) {
					activeGrid.insert(gc);
					if (auto* coords = gc->GetCoordinates(); coords && gc->cellState.get() == RE::TESObjectCELL::CellState::kAttached) {
						gridByCoord[PackGridKey(static_cast<std::int16_t>(coords->cellX), static_cast<std::int16_t>(coords->cellY))] = gc;
					}
				}
			}
		}

		std::vector<RE::NiAVObject*> adoptedRoots;
		int                          adoptedCells = 0;
		int                          orphanDetached = 0;
		for (auto* c : handed) {
			if (!c) {
				continue;
			}
			if (activeGrid.contains(c) || (a_player && c == a_player->GetParentCell())) {
				++adoptedCells;
				if (auto* c3d = Cell3D(c)) {
					adoptedRoots.push_back(c3d);
				}
				continue;
			}
			auto* c3d = Cell3D(c);
			if (c->cellState.get() == RE::TESObjectCELL::CellState::kAttached && c3d && tes && tes->objRoot && c3d->parent == tes->objRoot) {
				RE::NiPointer<RE::NiAVObject> keep(c3d);
				tes->objRoot->DetachChild(c3d);
				DetachCell(c, true);
				++orphanDetached;
			}
		}
		// Include the active worldspace's persistentCell so lights belonging to restored persistent refs
		// (moved back from our handed grid cells to persistentCell before teleport) are also restored cleanly.
		if (auto* ws = (a_player && a_player->GetWorldspace()) ? a_player->GetWorldspace() : TesWorldSpace(tes);
		    ws && ws->persistentCell) {
			if (auto* p3d = Cell3D(ws->persistentCell)) {
				adoptedRoots.push_back(p3d);
			}
		}

		int               lightsRestored = 0;
		int               lightsKeptInWorld = 0;
		int               lightsCancelRem = 0;
		int               lightsNotUnder = 0;
		int               lightsNullNi = 0;
		const std::size_t lightsTotal = extLights.size();
		if (!extLights.empty()) {
			auto* worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			if (worldScene && !adoptedRoots.empty()) {
				// Cancel any async removals queued when UnmergeFromWorld ran right before teleport,
				// otherwise lights already present in worldScene->activeLights would be evicted next frame.
				lightsCancelRem = LightScene::CancelPendingRemovals(worldScene, extLights);
				const auto resident = LightScene::Snapshot(worldScene);
				for (auto& l : extLights) {
					if (!l || !l->light) {
						++lightsNullNi;
						continue;
					}
					l->worldTranslate = l->light->world.translate;
					bool underAdopted = false;
					for (auto* root : adoptedRoots) {
						if (LightScene::LightUnder(l.get(), root)) {
							underAdopted = true;
							break;
						}
					}
					if (!underAdopted) {
						++lightsNotUnder;
					} else if (resident.contains(l->light.get())) {
						++lightsKeptInWorld;
					}
				}
				lightsRestored = LightScene::Give(worldScene, extLights, [&](const RE::BSLight* a_light) {
					for (auto* root : adoptedRoots) {
						if (LightScene::LightUnder(a_light, root)) {
							return true;
						}
					}
					return false;
				});
			}
			if (!extLights.empty()) {
				// Resample after Give because the engine owns successful submissions.
				const auto registered = LightScene::Snapshot(worldScene);
				std::vector<RE::NiPointer<RE::BSLight>> toDispose;
				for (auto& l : extLights) {
					if (l && l->light && !registered.contains(l->light.get())) {
						toDispose.push_back(std::move(l));
					}
				}
				extLights.clear();
				LightScene::Dispose(toDispose);
			}
		}

		int reHungPersistent = 0;
		for (const RE::FormID id : persistent) {
			auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
			if (!ref || ref->IsDisabled() || ref->IsDeleted()) {
				continue;
			}
			auto* obj3D = ref->Get3D(false);
			if (!obj3D || obj3D->parent != nullptr) {
				continue;
			}
			const auto pos = ref->GetPosition();
			const auto rx = static_cast<std::int16_t>(std::floor(pos.x / 4096.0f));
			const auto ry = static_cast<std::int16_t>(std::floor(pos.y / 4096.0f));
			if (auto it = gridByCoord.find(PackGridKey(rx, ry)); it != gridByCoord.end() && it->second) {
				AttachRef3DToCell(it->second, ref);
				if (auto* r3d = ref->Get3D(false)) {
					RE::NiUpdateData upd{ CurrentEngineAnimTime(), RE::NiUpdateData::Flag::kNone };
					r3d->Update(upd);
					FlattenSubtreeMotion(r3d);
				}
				++reHungPersistent;
			}
		}

		if (Config::Get().verboseLog) {
			logger::info("[RemoteCell] Exterior arrival reconciled: gridAdopted={}/{}, orphanDetached={}, lightsRestored={}/{} (keptInWorld={}, cancelRem={}, notUnder={}, nullNi={}), persistentReHung={}",
				adoptedCells, handed.size(), orphanDetached, lightsRestored, lightsTotal,
				lightsKeptInWorld, lightsCancelRem, lightsNotUnder, lightsNullNi, reHungPersistent);
		}
		TraceStaticOwnership("handed");
		TraceScenery(g_staticTrace.scenery, "handed");
	}

	RE::TESObjectCELL* HeldCell() noexcept { return g_heldCell; }
	RE::FormID         HeldDoor() noexcept { return g_heldDoor; }

	bool RetargetHeldDoor(RE::TESObjectREFR* a_door)
	{
		if (!a_door || a_door->IsDisabled() || a_door->IsDeleted()) {
			return false;
		}
		const RE::FormID doorID = a_door->GetFormID();
		if (!PreviewPhysics::InnStep::CanRetargetHeldDoor(g_heldCell != nullptr, HoldingCityGate(), g_heldDoor, doorID)) {
			return false;
		}
		const RE::FormID prevDoor = g_heldDoor;
		g_heldDoor = doorID;
		if (auto* tp = a_door->extraList.GetByType<RE::ExtraTeleport>(); tp && tp->teleportData) {
			if (auto linked = tp->teleportData->linkedDoor.get()) {
				g_heldLinkedDoorID = linked->GetFormID();
			}
		}
		if (Config::Get().verboseLog) {
			logger::info("[RemoteCell] Retargeted held {} door 0x{:08X} -> 0x{:08X} (cell=0x{:08X}, linked=0x{:08X})",
				g_heldIsExterior ? "exterior" : "interior", prevDoor, g_heldDoor,
				g_heldCell ? g_heldCell->GetFormID() : 0u, g_heldLinkedDoorID);
		}
		return true;
	}

	bool               HeldIsExterior() noexcept { return g_heldCell != nullptr && g_heldIsExterior; }
	RE::TESWorldSpace* HeldWorldSpace() noexcept { return g_heldIsExterior ? g_heldWorldSpace : nullptr; }

	bool HoldsExteriorGrid(const RE::TESWorldSpace* a_ws, std::int16_t a_gx, std::int16_t a_gy) noexcept
	{
		return g_heldCell != nullptr && g_heldIsExterior && g_heldWorldSpace == a_ws &&
		       g_heldGridX == a_gx && g_heldGridY == a_gy;
	}

	RE::TESObjectCELL* FindHeldExteriorCell(const RE::TESWorldSpace* a_ws, std::int16_t a_gx, std::int16_t a_gy) noexcept
	{
		if (!g_heldIsExterior || !a_ws || g_heldWorldSpace != a_ws) {
			return nullptr;
		}
		for (auto* c : g_heldCells) {
			if (!c || !c->IsAttached() || c->IsInteriorCell() || c->GetRuntimeData().worldSpace != a_ws) {
				continue;
			}
			if (const auto* xy = c->GetCoordinates(); xy && xy->cellX == a_gx && xy->cellY == a_gy) {
				return c;
			}
		}
		return nullptr;
	}

	bool IsPreviewPhysicsActive(const RE::TESObjectCELL* a_cell) noexcept
	{
		if (!a_cell || !g_heldCell || !g_ready || HoldingCityGate() || !Config::Get().previewPhysics) {
			return false;
		}
		if (g_heldIsExterior) {
			return IsHeldCell(a_cell) &&
			       (g_exteriorPreview.warmActive || g_exteriorPreview.batch != 0) &&
			       !g_exteriorPreview.trial.stop && g_exteriorPreview.trial.calls > 0;
		}
		return a_cell == g_heldCell && a_cell->IsInteriorCell() &&
		       g_roomPreview.batch != 0 && !g_roomPreview.trial.stop;
	}

	bool IsReady() noexcept { return g_heldCell != nullptr && g_ready; }

	bool Holds(const RE::TESObjectCELL* a_cell) noexcept
	{
		return a_cell && (IsHeldCell(a_cell) || IsInFlightAttachCell(a_cell) || a_cell == g_handedRoom || IsHandedExterior(a_cell) || IsPendingDetach(a_cell));
	}

	bool SettingsBusy() noexcept
	{
		return g_attachingRemote || g_detachingRemote || !g_pendingDetaches.empty() ||
		       HasHandedDestination() || g_hostGate.watch.phase != GateFallback::Phase::Idle ||
		       g_postCutSettleActive.load(std::memory_order_acquire);
	}

	bool HasHandedDestination() noexcept
	{
		return g_handedRoom != nullptr || g_roomTaken != nullptr || !g_handedExterior.empty();
	}

	const std::vector<RE::TESObjectCELL*>& HandedExterior() noexcept
	{
		return g_handedExterior;
	}

	double ElapsedAttachMs() noexcept
	{
		if (!g_heldCell) {
			return 0.0;
		}
		return std::chrono::duration<double, std::milli>(Clock::now() - g_attachedAt).count();
	}

	bool MergeToWorld(const RE::NiTransform& a_toSource, RE::TESObjectCELL* a_hostCell, RE::TESObjectREFR* a_sourceDoor)
	{
		if (g_merged) {
			return true;
		}
		if (!g_heldCell || !g_ready || !g_scene) {
			return false;
		}
		auto* worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		if (!worldScene) {
			return false;
		}
		auto* hostParent = ChooseMergeParent(a_hostCell, a_sourceDoor);
		if (!hostParent) {
			return false;
		}

		// A new preview takes precedence over the optional arrival window.
		if (g_actorPreview.post) {
			StopActorWindow("postShort");
			g_actorArrival = {};
			g_actorAfter = {};
		}

		// A city preview must never borrow the live exterior's sky or LOD.
		if (g_heldIsExterior) {
			const bool gate = HoldingCityGate();
			if (!a_hostCell || gate == a_hostCell->IsInteriorCell() ||
			    (gate && !MatchesCityGate(RE::PlayerCharacter::GetSingleton(), a_sourceDoor))) return false;
			std::vector<RE::NiAVObject*> cell3Ds;
			cell3Ds.reserve(g_heldCells.size());
			for (auto* c : g_heldCells) {
				auto* c3d = Cell3D(c);
				if (!c || !c3d || c3d->parent != g_scene.get() || c->cellState.get() != RE::TESObjectCELL::CellState::kAttached) {
					return false;
				}
				cell3Ds.push_back(c3d);
			}
			if (cell3Ds.empty()) {
				return false;
			}

			g_mergeGroupRoot = RE::NiPointer<RE::NiNode>(RE::NiNode::Create());
			if (!g_mergeGroupRoot) {
				return false;
			}
			g_mergeGroupRoot->name = "LFExteriorMergeRoot";

			// Exterior Main::Cull dispatches children of this temporary cell-like
			// node by slot. Keep real cell roots directly parented here for the
			// health check and unmerge. Allocate pads before taking any scene state.
			bool padCells = gate && Config::Get().cityGateVisibleSlots;
			bool distant = gate && GateDistance::Prepare(DistanceKey(), g_heldWorldSpace, a_toSource);
			std::array<RE::NiPointer<RE::NiNode>, 4> pads;
			unsigned need = 0;
			if (padCells || distant) {
				unsigned end = 0;
				for (std::size_t i = 0; i < cell3Ds.size(); ++i)
					end = GateVisibility::NextSlot(end, padCells) + 1;
				need = GateVisibility::NextSlot(end, distant) - static_cast<unsigned>(cell3Ds.size());
				for (unsigned i = 0; i < need; ++i) {
					pads[i].reset(RE::NiNode::Create());
					if (!pads[i]) {
						logger::warn("[GateSlots] allocation failed batch={} fallback=legacy", g_previewScenery.serial);
						padCells = distant = false;
						break;
					}
					pads[i]->name = "LFGateReserved";
				}
			}
			unsigned slot = 0, pad = 0;
			const auto reserveSlots = [&](bool enabled) {
				while (enabled && GateVisibility::Reserved(slot) && pad < need) {
					g_mergeGroupRoot->AttachChild(pads[pad++].get(), true);
					++slot;
				}
			};

			const auto ofExterior = [&](const RE::BSLight* a_light) {
				for (auto* c3d : cell3Ds) {
					if (LightScene::LightUnder(a_light, c3d)) {
						return true;
					}
				}
				return false;
			};
			auto lights = LightScene::Take(g_scene.get(), ofExterior);

			g_mergedLights = lights;
			g_mergeParent.reset(hostParent);
			g_savedGroupLocals.clear();

			for (auto* c3d : cell3Ds) {
				RE::NiPointer<RE::NiAVObject> keep(c3d);
				g_savedGroupLocals.emplace_back(keep, c3d->local);
				g_scene->DetachChild(c3d);
				reserveSlots(padCells);
				g_mergeGroupRoot->AttachChild(c3d, true);
				if (gate && Config::Get().verboseLog) {
					const auto i = g_savedGroupLocals.size() - 1;
					const auto& children = g_mergeGroupRoot->GetChildren();
					const bool actual = slot < children.capacity() && children[static_cast<std::uint16_t>(slot)].get() == c3d;
					logger::info("[GateSlots] cell batch={} door={:08X} cell={:08X} index={} slot={} verified={} padded={}",
						g_previewScenery.serial, g_heldDoor, g_heldCells[i]->GetFormID(), i, slot, actual, padCells);
				}
				++slot;
			}
			if (distant) {
				reserveSlots(true);
				GateDistance::Publish(g_mergeGroupRoot.get(), slot);
			}

			// M4c: Reparent LandLOD & DistantRefLOD under LFExteriorMergeRoot when the engine's currently
			// loaded LOD belongs to g_heldWorldSpace, keeping LOD Trees culled indoors to prevent hangs.
			std::uint32_t lodLandChildren = 0;
			std::uint32_t lodRefChildren = 0;
			bool          lodTreeCulled = false;
			if (!gate && Config::Get().showExteriorLOD) {
				auto* tes = RE::TES::GetSingleton();
				if (tes && TesWorldSpace(tes) == g_heldWorldSpace) {
					RE::NiNode*     lodRoot = nullptr;
					RE::NiAVObject* landLOD = nullptr;
					RE::NiAVObject* refLOD = nullptr;
					RE::NiAVObject* treeLOD = nullptr;
					ResolveLODNodes(worldScene, lodRoot, landLOD, refLOD, treeLOD);
					if (lodRoot && ((landLOD && landLOD->parent == lodRoot) || (refLOD && refLOD->parent == lodRoot))) {
						g_lodOrigRoot.reset(lodRoot);
						if (landLOD && landLOD->parent == lodRoot) {
							RE::NiPointer<RE::NiAVObject> keep(landLOD);
							g_mergedLandLOD = keep;
							g_savedLandLODLocal = landLOD->local;
							g_savedLandLODCulled = landLOD->GetAppCulled();
							lodRoot->DetachChild(landLOD);
							g_mergeGroupRoot->AttachChild(landLOD, true);
							landLOD->SetAppCulled(false);
							if (auto* n = landLOD->AsNode()) {
								lodLandChildren = static_cast<std::uint32_t>(n->GetChildren().size());
							}
						}
						if (refLOD && refLOD->parent == lodRoot) {
							RE::NiPointer<RE::NiAVObject> keep(refLOD);
							g_mergedDistantRefLOD = keep;
							g_savedDistantRefLODLocal = refLOD->local;
							g_savedDistantRefLODCulled = refLOD->GetAppCulled();
							lodRoot->DetachChild(refLOD);
							g_mergeGroupRoot->AttachChild(refLOD, true);
							refLOD->SetAppCulled(false);
							if (auto* n = refLOD->AsNode()) {
								lodRefChildren = static_cast<std::uint32_t>(n->GetChildren().size());
							}
						}
						if (treeLOD) {
							g_mergedTreeLOD.reset(treeLOD);
							g_savedTreeLODCulled = treeLOD->GetAppCulled();
							treeLOD->SetAppCulled(true);
							lodTreeCulled = true;
						}
						g_mergedLODActive = true;
						g_mergedLandLODAtomic.store(g_mergedLandLOD.get(), std::memory_order_release);
						g_mergedDistantRefLODAtomic.store(g_mergedDistantRefLOD.get(), std::memory_order_release);
					}
				}
			}

			if (gate) BeginPreviewTrace(a_toSource);
			CaptureAndUnfixBounds(g_mergeGroupRoot.get());
			StillMergedCollisions(g_mergeGroupRoot.get());

			const RE::NiTransform parentWorld = hostParent->world;
			g_mergeGroupRoot->local = parentWorld.Invert() * a_toSource;
			hostParent->AttachChild(g_mergeGroupRoot.get(), true);

			RE::NiUpdateData upd{};
			g_mergeGroupRoot->Update(upd);
			ApplyMergedMultiBounds(g_mergeGroupRoot.get(), a_toSource);
			if (gate) SnapshotPreviewTrace(false);
			FlattenSubtreeMotion(g_mergeGroupRoot.get());
			const std::uint32_t psysReset = ResetWorldSpaceParticles(g_mergeGroupRoot.get());
			g_exteriorRefreshSkipped.clear();
			g_exteriorRefreshAccum = 0.0f;
			g_exteriorMergedSec = 0.0f;

			g_mergedAnimated.clear();
			std::unordered_set<const RE::NiAVObject*> seenAnim;
			for (auto* c : g_heldCells) {
				if (!c) {
					continue;
				}
				c->ForEachReference([&](RE::TESObjectREFR* a_ref) {
					if (!a_ref || a_ref->As<RE::Actor>()) {
						return RE::BSContainer::ForEachResult::kContinue;
					}
					if (auto* base = a_ref->GetBaseObject(); base && base->Is(RE::FormType::Door)) {
						return RE::BSContainer::ForEachResult::kContinue;
					}
					if (auto* obj3D = a_ref->Get3D(false); obj3D && !obj3D->GetAppCulled() && HasTimeController(obj3D) && seenAnim.insert(obj3D).second) {
						g_mergedAnimated.emplace_back(obj3D);
					}
					return RE::BSContainer::ForEachResult::kContinue;
				});
			}
			for (const auto& item : g_borrowedPersistent) {
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(item.refID);
				if (!ref || ref->As<RE::Actor>()) {
					continue;
				}
				if (auto* base = ref->GetBaseObject(); base && base->Is(RE::FormType::Door)) {
					continue;
				}
				if (auto* obj3D = ref->Get3D(false); obj3D && !obj3D->GetAppCulled() && HasTimeController(obj3D) && seenAnim.insert(obj3D).second) {
					g_mergedAnimated.emplace_back(obj3D);
				}
			}

			for (auto& l : lights) {
				if (l && l->light) {
					l->worldTranslate = l->light->world.translate;
				}
			}
			const int given = LightScene::Give(worldScene, lights, [](const RE::BSLight*) { return true; });
			if (!lights.empty()) {
				LightScene::Dispose(lights);
			}

			bool          skyOpened = false;
			int           skyModeVal = -1;
			std::uint32_t skyFlagsVal = 0;
			bool          skyRootCulled = false;
			bool          skyAtmoCulled = false;
			bool          skyCloudsCulled = false;
			if (auto* sky = RE::Sky::GetSingleton()) {
				if (!gate && Config::Get().showExteriorSky &&
				    (!g_heldWorldSpace || !g_heldWorldSpace->flags.any(RE::TESWorldSpace::Flag::kNoSky))) {
					if (sky->mode.get() == RE::Sky::Mode::kInterior) {
						g_savedSkyMode = sky->mode.get();
						g_skyModeOverridden = true;
						SetSkyMode(sky, RE::Sky::Mode::kSkyDomeOnly);
						skyOpened = true;
					}
					if (sky->flags.any(RE::Sky::Flags::kHideSky)) {
						g_savedHideSkyFlag = true;
						g_skyFlagsOverridden = true;
						sky->flags.reset(RE::Sky::Flags::kHideSky);
					}
					if (sky->atmosphere && sky->atmosphere->root && sky->atmosphere->root->GetAppCulled()) {
						g_savedSkyAtmoCulled = true;
						g_skyAtmoCulledOverridden = true;
						sky->atmosphere->root->SetAppCulled(false);
					}
					if (sky->clouds && sky->clouds->root && sky->clouds->root->GetAppCulled()) {
						g_savedSkyCloudsCulled = true;
						g_skyCloudsCulledOverridden = true;
						sky->clouds->root->SetAppCulled(false);
					}
					if (sky->root) {
						g_savedSkyRootCulled = sky->root->GetAppCulled();
						g_savedSkyRootRotate = sky->root->local.rotate;
						g_mergedSkyRootRotate = a_toSource.rotate;
						g_skyRootOverridden = true;
						sky->root->SetAppCulled(false);
						sky->root->local.rotate = g_mergedSkyRootRotate;
						RE::NiUpdateData skyUpd{ CurrentEngineAnimTime(), RE::NiUpdateData::Flag::kNone };
						sky->root->Update(skyUpd);
						FlattenSubtreeMotion(sky->root.get());
					}
				}
				skyModeVal = static_cast<int>(sky->mode.get());
				skyFlagsVal = sky->flags.underlying();
				skyRootCulled = sky->root ? sky->root->GetAppCulled() : true;
				skyAtmoCulled = (sky->atmosphere && sky->atmosphere->root) ? sky->atmosphere->root->GetAppCulled() : true;
				skyCloudsCulled = (sky->clouds && sky->clouds->root) ? sky->clouds->root->GetAppCulled() : true;
			}

			g_process1BypassHits.store(0, std::memory_order_relaxed);
			g_lodShadowSkipHits.store(0, std::memory_order_relaxed);
			g_doorwayWholeCullHits.store(0, std::memory_order_relaxed);
			g_doorwayNodeCullHits.store(0, std::memory_order_relaxed);
			g_nonMainMergedHits.store(0, std::memory_order_relaxed);
			g_shadowDoorCullHits.store(0, std::memory_order_relaxed);
			g_shadowNodeCullHits.store(0, std::memory_order_relaxed);
			g_parabolicMergedHits.store(0, std::memory_order_relaxed);
			g_roomCullHits.store(0, std::memory_order_relaxed);
			g_portalSharedHits.store(0, std::memory_order_relaxed);
			g_mergedCell3D = g_mergeGroupRoot.get();
			g_merged = true;
			g_mergedCell3DAtomic.store(g_mergeGroupRoot.get(), std::memory_order_release);
			g_previewMotionPasses = 0;
			g_previewMotionFixed = 0;
			if (!gate && a_sourceDoor) {
				RetargetHeldDoor(a_sourceDoor);
			}
			MotionProbe::OpenPreview(true, a_sourceDoor ? a_sourceDoor->GetFormID() : g_heldDoor, g_heldCell->GetFormID());
			g_previewScenery.mergeDoor = a_sourceDoor ? a_sourceDoor->GetFormID() : g_heldDoor;
			g_exteriorPreview.Start(a_sourceDoor);
			LogCoverage("merged", a_sourceDoor ? a_sourceDoor->GetFormID() : g_heldDoor, g_heldCell->GetFormID(), &g_heldCells);

			{
				const RE::NiPoint3 refPos = a_sourceDoor ? a_sourceDoor->GetPosition() : g_mergeGroupRoot->world.translate;
				LODSubtreeStats    landStats{};
				LODSubtreeStats    refStats{};
				std::uint32_t      uncullChunks = 0;
				const bool         wantVerbose = Config::Get().verboseLog;
				if (g_mergedLODActive || wantVerbose) {
					landStats = InspectLODSubtree(g_mergedLandLOD.get(), refPos);
					refStats = InspectLODSubtree(g_mergedDistantRefLOD.get(), refPos);
				}
				if (g_mergedLODActive && ((landStats.totalGeos > 0 && landStats.visibleGeos == 0) ||
				                          (refStats.totalGeos > 0 && refStats.visibleGeos == 0))) {
					const RE::NiTransform toSourceInv = a_toSource.Invert();
					const float           minX = static_cast<float>(g_heldGridX - 1) * 4096.0f;
					const float           maxX = static_cast<float>(g_heldGridX + 2) * 4096.0f;
					const float           minY = static_cast<float>(g_heldGridY - 1) * 4096.0f;
					const float           maxY = static_cast<float>(g_heldGridY + 2) * 4096.0f;
					if (landStats.totalGeos > 0 && landStats.visibleGeos == 0) {
						uncullChunks += UncullOuterLODChunks(g_mergedLandLOD.get(), toSourceInv, minX, maxX, minY, maxY);
						if (wantVerbose) {
							landStats = InspectLODSubtree(g_mergedLandLOD.get(), refPos);
						}
					}
					if (refStats.totalGeos > 0 && refStats.visibleGeos == 0) {
						uncullChunks += UncullOuterLODChunks(g_mergedDistantRefLOD.get(), toSourceInv, minX, maxX, minY, maxY);
						if (wantVerbose) {
							refStats = InspectLODSubtree(g_mergedDistantRefLOD.get(), refPos);
						}
					}
				}
				if (wantVerbose) {
					std::uint32_t landQuads = 0;
					std::uint32_t culledLand = 0;
					std::uint32_t largeGeo = 0;
					std::uint32_t invalidBound = 0;
					std::uint32_t zeroFade = 0;
					for (auto* c3d : cell3Ds) {
						if (auto* rn = c3d ? c3d->AsNode() : nullptr) {
							const auto& ch = rn->GetChildren();
							if (ch.size() > 2 && ch[2]) {
								WalkAV(ch[2].get(), [&](RE::NiAVObject* a_obj) {
									if (a_obj->AsGeometry()) {
										++landQuads;
										if (a_obj->GetAppCulled()) {
											++culledLand;
										}
									}
								});
							}
						}
					}
					WalkAV(g_mergeGroupRoot.get(), [&](RE::NiAVObject* a_obj) {
						if (auto* fade = a_obj->AsFadeNode()) {
							if (!fade->GetAppCulled() && fade->GetRuntimeData().currentFade <= 0.0f) {
								++zeroFade;
							}
						}
						if (auto* geo = a_obj->AsGeometry()) {
							const float r = geo->worldBound.radius;
							if (!std::isfinite(r) || r <= 0.0f) {
								++invalidBound;
							} else if (r > 300.0f) {
								++largeGeo;
							}
						}
					});
					const float lodMinDist = std::min(landStats.minDist, refStats.minDist);
					const float lodMaxDist = std::max(landStats.maxDist, refStats.maxDist);
					float       fogClipVal = -1.0f;
					float       camFarVal = -1.0f;
					if (!REL::Module::IsVR()) {
						static REL::Relocation<const float*> s_fogClipSq{ REL::RelocationID(527669, 414583) };
						if (s_fogClipSq.get() && *s_fogClipSq >= 0.0f) {
							fogClipVal = std::sqrt(*s_fogClipSq);
						}
					}
					if (auto* cam = RE::Main::WorldRootCamera()) {
						camFarVal = cam->GetRuntimeData2().viewFrustum.fFar;
					}
					RE::FormID weatherID = 0;
					if (auto* sky = RE::Sky::GetSingleton(); sky && sky->currentWeather) {
						weatherID = sky->currentWeather->GetFormID();
					}
					logger::info("[RemoteCell] MergeToWorld EXTERIOR diag {}: landGeos={}(culled={}) lod(active={},land={}(culledCh={},vis={}/{}),ref={}(culledCh={},vis={}/{}),uncullCh={},dist=[{:.0f}..{:.0f}],treeCulled={}) fogClip={:.0f} camFar={:.0f} sky(mode={},flags=0x{:X},rootCulled={},atmoCulled={},cloudsCulled={},rot={},weather=0x{:08X}) movedMB={} fixedBounds={} stilled={} psysReset={} persistent={} probe(largeGeo={},invalidBound={},zeroFade={})",
						DescribeCell(g_heldCell), landQuads, culledLand,
						g_mergedLODActive,
						lodLandChildren, landStats.culledDirectChildren, landStats.visibleGeos, landStats.totalGeos,
						lodRefChildren, refStats.culledDirectChildren, refStats.visibleGeos, refStats.totalGeos,
						uncullChunks, std::isfinite(lodMinDist) ? lodMinDist : -1.0f, lodMaxDist, lodTreeCulled,
						fogClipVal, camFarVal,
						skyModeVal, skyFlagsVal, skyRootCulled, skyAtmoCulled, skyCloudsCulled, g_skyRootOverridden, weatherID,
						g_savedAABBs.size() + g_savedOBBs.size(), g_savedFixed.size(),
						g_stilledCollisions.size(), psysReset, g_borrowedPersistent.size(),
						largeGeo, invalidBound, zeroFade);
					logger::info("[RemoteCell] MergeToWorld EXTERIOR {} ({} cells) under '{}' [{}] chain='{}' (lights={}/{}, animNodes={}, skyDome={}) mergedWorld=({:.1f},{:.1f},{:.1f})",
						DescribeCell(g_heldCell), cell3Ds.size(),
						(hostParent->name.c_str() && *hostParent->name.c_str()) ? hostParent->name.c_str() : "unnamed",
						hostParent->AsMultiBoundNode() ? "BSMultiBoundNode" : "NiNode",
						DescribeParentChain(hostParent),
						given, g_mergedLights.size(), g_mergedAnimated.size(), skyOpened,
						g_mergeGroupRoot->world.translate.x, g_mergeGroupRoot->world.translate.y, g_mergeGroupRoot->world.translate.z);
				}
			}
			return true;
		}

		// ---- Standard single interior cell merge ----
		auto* cell3D = Cell3D(g_heldCell);
		if (!cell3D || cell3D->parent != g_scene.get() ||
			g_heldCell->cellState.get() != RE::TESObjectCELL::CellState::kAttached) {
			return false;
		}
		auto*      tes = RE::TES::GetSingleton();
		const bool underObjRoot = (tes && hostParent == tes->objRoot);

		const auto ofRoom = [&](const RE::BSLight* a_light) {
			return LightScene::LightUnder(a_light, cell3D);
		};
		auto lights = LightScene::Take(g_scene.get(), ofRoom);

		g_origCellLocal = cell3D->local;
		g_mergedLights = lights;
		g_mergeParent.reset(hostParent);

		RE::NiPointer<RE::NiAVObject> keep(cell3D);
		g_scene->DetachChild(cell3D);

		const auto pgStats = PrepareMergedPortalGraph(g_heldCell, cell3D, underObjRoot);
		CaptureAndUnfixBounds(cell3D);
		StillMergedCollisions(cell3D);
		// F7: a_toSource maps destination cell space into HOST WORLD space. The merge parent can carry its own
		// transform (BSMultiBoundNode rooms do), so express the mapping in the parent's local space instead of
		// assuming the parent sits at identity.
		const RE::NiTransform parentWorld = hostParent->world;
		cell3D->local = parentWorld.Invert() * a_toSource;
		hostParent->AttachChild(cell3D, true);

		std::int32_t cellIdxInHost = -1;
		const auto&  hostChildren = hostParent->GetChildren();
		using host_idx_t = decltype(hostChildren.size());
		for (host_idx_t i = 0; i < hostChildren.size(); ++i) {
			if (hostChildren[i].get() == cell3D) {
				cellIdxInHost = static_cast<std::int32_t>(i);
				break;
			}
		}

		RE::NiUpdateData upd{};
		cell3D->Update(upd);
		ApplyMergedMultiBounds(cell3D, a_toSource);
		FlattenSubtreeMotion(cell3D);
		const std::uint32_t psysReset = ResetWorldSpaceParticles(cell3D);

		CollectAnimatedNodes(g_heldCell);

		for (auto& l : lights) {
			if (l && l->light) {
				l->worldTranslate = l->light->world.translate;
			}
		}
		const int given = LightScene::Give(worldScene, lights, [](const RE::BSLight*) { return true; });
		if (!lights.empty()) {
			LightScene::Dispose(lights);
		}
		g_process1BypassHits.store(0, std::memory_order_relaxed);
		g_doorwayWholeCullHits.store(0, std::memory_order_relaxed);
		g_doorwayNodeCullHits.store(0, std::memory_order_relaxed);
		g_nonMainMergedHits.store(0, std::memory_order_relaxed);
		g_shadowDoorCullHits.store(0, std::memory_order_relaxed);
		g_shadowNodeCullHits.store(0, std::memory_order_relaxed);
		g_parabolicMergedHits.store(0, std::memory_order_relaxed);
		g_roomCullHits.store(0, std::memory_order_relaxed);
		g_portalSharedHits.store(0, std::memory_order_relaxed);
		g_mergedCell3D = cell3D;
		g_merged = true;
		g_mergedCell3DAtomic.store(cell3D, std::memory_order_release);
		g_previewMotionPasses = 0;
		g_previewMotionFixed = 0;
		if (a_sourceDoor) {
			RetargetHeldDoor(a_sourceDoor);
		}
		MotionProbe::OpenPreview(false, a_sourceDoor ? a_sourceDoor->GetFormID() : g_heldDoor, g_heldCell->GetFormID());
		BeginInteriorCull(a_hostCell, cell3D, underObjRoot, cellIdxInHost);
		g_roomPreview.Start(a_sourceDoor);
		OpenActorWindow(g_heldCell);
		if (Config::Get().verboseLog) {
			std::uint32_t largeGeo = 0;
			std::uint32_t inMergedRoot = 0;
			std::uint32_t invalidBound = 0;
			std::uint32_t zeroFade = 0;
			std::uint32_t farGeo = 0;
			std::uint32_t farBone = 0;
			std::uint32_t loggedFar = 0;
			const RE::NiPoint3 cellOrigin = cell3D->world.translate;
			constexpr float    kFarDistSq = 15000.0f * 15000.0f;
			WalkAV(cell3D, [&](RE::NiAVObject* a_obj) {
				if (auto* fade = a_obj->AsFadeNode()) {
					if (!fade->GetAppCulled() && fade->GetRuntimeData().currentFade <= 0.0f) {
						++zeroFade;
					}
				}
				if (auto* geo = a_obj->AsGeometry()) {
					const float r = geo->worldBound.radius;
					if (!std::isfinite(r) || r <= 0.0f) {
						++invalidBound;
					} else if (r > 300.0f) {
						++largeGeo;
						if (IsDescendantOf(geo, cell3D)) {
							++inMergedRoot;
						}
					}
					if (!geo->GetAppCulled()) {
						const float geoDistSq = geo->world.translate.GetSquaredDistance(cellOrigin);
						if (geoDistSq > kFarDistSq) {
							++farGeo;
							if (loggedFar < 5) {
								++loggedFar;
								auto* u = geo->GetUserData();
								logger::warn("[RemoteCell] Far merged geo '{}': ref=0x{:08X} dist={:.1f} pos=({:.1f},{:.1f},{:.1f})",
									geo->name.c_str() ? geo->name.c_str() : "?",
									u ? u->GetFormID() : 0u, std::sqrt(geoDistSq),
									geo->world.translate.x, geo->world.translate.y, geo->world.translate.z);
							}
						}
						if (auto* skin = geo->GetGeometryRuntimeData().skinInstance.get();
						    skin && skin->bones && skin->skinData) {
							const std::uint32_t boneCount = std::min(skin->numMatrices, skin->skinData->bones);
							for (std::uint32_t bi = 0; bi < boneCount; ++bi) {
								auto* b = skin->bones[bi];
								if (!b) {
									continue;
								}
								const float bDistSq = b->world.translate.GetSquaredDistance(cellOrigin);
								if (bDistSq > kFarDistSq) {
									++farBone;
									if (loggedFar < 5) {
										++loggedFar;
										auto* u = geo->GetUserData();
										std::uint32_t colFlags = 0;
										if (auto* col = b->collisionObject.get()) {
											if (auto* bhk = netimmerse_cast<RE::bhkNiCollisionObject*>(col)) {
												colFlags = bhk->flags.underlying();
											}
										}
										logger::warn("[RemoteCell] Far skin bone '{}' (idx={}) on '{}': ref=0x{:08X} colFlags=0x{:X} dist={:.1f} pos=({:.1f},{:.1f},{:.1f})",
											b->name.c_str() ? b->name.c_str() : "?", bi,
											geo->name.c_str() ? geo->name.c_str() : "?",
											u ? u->GetFormID() : 0u, colFlags, std::sqrt(bDistSq),
											b->world.translate.x, b->world.translate.y, b->world.translate.z);
									}
									break;
								}
							}
						}
					}
				}
			});
			if (auto* rootNode = cell3D->AsNode()) {
				const auto& rch = rootNode->GetChildren();
				using ridx_t = decltype(rch.size());
				for (const ridx_t si : { ridx_t(0), ridx_t(4) }) {
					if (si < rch.size() && rch[si]) {
						if (auto* sn = rch[si]->AsNode(); sn && !sn->GetChildren().empty()) {
							std::string desc;
							const auto& sch = sn->GetChildren();
							using sidx_t = decltype(sch.size());
							for (sidx_t ci = 0; ci < sch.size() && ci < 8; ++ci) {
								if (!sch[ci]) {
									continue;
								}
								if (!desc.empty()) {
									desc += ", ";
								}
								auto*       u = sch[ci]->GetUserData();
								const char* nm = sch[ci]->name.c_str();
								desc += std::format("'{}'(0x{:08X})", (nm && *nm) ? nm : "?", u ? u->GetFormID() : 0u);
							}
							if (!desc.empty()) {
								logger::info("[RemoteCell] MergeToWorld slot[{}] items: {}", static_cast<std::uint32_t>(si), desc);
							}
						}
					}
				}
			}
			logger::info("[RemoteCell] MergeToWorld diag {}: underObjRoot={} idxInHost={}/{} chain='{}' slots={} "
						 "pg(unk58={}/{},unk78={}/{},unk90={}/{},unhidden={},sharedMoved={},sharedUnparented={}) "
						 "probe(largeGeo={}/{},invalidBound={},zeroFade={},holderUnderCell3D={},stilled={},psysReset={},farGeo={},farBone={})",
				DescribeCell(g_heldCell), underObjRoot, cellIdxInHost, hostChildren.size(),
				DescribeParentChain(hostParent), DescribeCellSlots(cell3D->AsNode()),
				pgStats.unk58Adopted, pgStats.unk58Total,
				pgStats.unk78Adopted, pgStats.unk78Total,
				pgStats.unk90Adopted, pgStats.unk90Total,
				pgStats.unhidden, pgStats.portalSharedMoved, pgStats.portalSharedUnparented,
				inMergedRoot, largeGeo, invalidBound, zeroFade,
				g_alwaysRenderHolder ? IsDescendantOf(g_alwaysRenderHolder.get(), cell3D) : false,
				g_stilledCollisions.size(), psysReset, farGeo, farBone);
			logger::info("[RemoteCell] MergeToWorld {} under '{}' [{}] (rooms={}, lights={}/{}, animNodes={}) "
						 "parentWorld=({:.1f},{:.1f},{:.1f}) scale={:.2f} mergedWorld=({:.1f},{:.1f},{:.1f})",
				DescribeCell(g_heldCell),
				(hostParent->name.c_str() && *hostParent->name.c_str()) ? hostParent->name.c_str() : "unnamed",
				// NB: hostParent is already a NiNode*, so the only thing worth reporting is whether it is the room node.
				hostParent->AsMultiBoundNode() ? "BSMultiBoundNode" : "NiNode",
				g_mergedRooms.size(), given, g_mergedLights.size(), g_mergedAnimated.size(),
				parentWorld.translate.x, parentWorld.translate.y, parentWorld.translate.z, parentWorld.scale,
				cell3D->world.translate.x, cell3D->world.translate.y, cell3D->world.translate.z);
		}
		return true;
	}

	void UnmergeFromWorld()
	{
		if (!g_merged) {
			return;
		}
		g_roomPreview.End();
		g_exteriorPreview.End();
		if (g_heldIsExterior) {
			SnapshotPreviewTrace(true);
		} else if (g_actorPreview.open) {
			StopActorWindow(g_actorPreview.late ? "late" : "early");
			ReadActors(g_actorPreview.link, g_heldCell, "closing");
		}
		MotionProbe::ClosePreview();
		if (Config::Get().worldMotionFallback && Config::Get().verboseLog) {
			logger::info("[WorldMotion] preview door={:08X} fallbackPasses={} mergedFix={}",
				g_heldDoor, g_previewMotionPasses, g_previewMotionFixed);
		}
		EndInteriorCull();
		g_mergedCell3DAtomic.store(nullptr, std::memory_order_release);
		g_merged = false;
		g_mergedCell3D = nullptr;
		const auto p1Hits = g_process1BypassHits.load(std::memory_order_relaxed);
		const auto lodSkipHits = g_lodShadowSkipHits.load(std::memory_order_relaxed);
		const auto doorCullHits = g_doorwayWholeCullHits.load(std::memory_order_relaxed);
		const auto nodeCullHits = g_doorwayNodeCullHits.load(std::memory_order_relaxed);
		const auto nonMainHits = g_nonMainMergedHits.load(std::memory_order_relaxed);
		const auto shadowDoorHits = g_shadowDoorCullHits.load(std::memory_order_relaxed);
		const auto shadowNodeHits = g_shadowNodeCullHits.load(std::memory_order_relaxed);
		const auto paraHits = g_parabolicMergedHits.load(std::memory_order_relaxed);
		const auto rmHits = g_roomCullHits.load(std::memory_order_relaxed);
		const auto psHits = g_portalSharedHits.load(std::memory_order_relaxed);

		RestoreExteriorSkyMode();
		g_exteriorRefreshSkipped.clear();
		g_exteriorRefreshAccum = 0.0f;
		g_exteriorMergedSec = 0.0f;

		auto* worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];

		if (g_mergeGroupRoot) {
			// M4b: Remove from worldScene BEFORE LightScene::Give erases accepted entries from g_mergedLights!
			if (worldScene) {
				for (const auto& l : g_mergedLights) {
					if (l) {
						LightScene::RemoveLightFromScene(worldScene, l);
					}
				}
			}
			if (g_scene) {
				for (auto* c : g_heldCells) {
					if (auto* c3d = Cell3D(c)) {
						LightScene::Adopt(g_scene.get(), c3d);
					}
				}
				if (!g_mergedLights.empty()) {
					LightScene::Give(g_scene.get(), g_mergedLights, [](const RE::BSLight*) { return true; });
				}
			}
			g_mergedLights.clear();
			g_mergedAnimated.clear();

			if (g_mergeGroupRoot->parent) {
				g_mergeGroupRoot->parent->DetachChild(g_mergeGroupRoot.get());
			}
			GateDistance::Close();
			// Unfix any kFixedBound nodes (including ones fixed while merged) BEFORE native Update(upd).
			UnfixSubtreeFixedBounds(g_mergeGroupRoot.get());
			for (const auto& [obj, origLocal] : g_savedGroupLocals) {
				if (!obj) {
					continue;
				}
				if (obj->parent == g_mergeGroupRoot.get()) {
					g_mergeGroupRoot->DetachChild(obj.get());
				}
				obj->local = origLocal;
				if (g_scene) {
					g_scene->AttachChild(obj.get(), true);
				}
				RE::NiUpdateData upd{};
				obj->Update(upd);
				FlattenSubtreeMotion(obj.get());
				ResetWorldSpaceParticles(obj.get());
			}
			g_savedGroupLocals.clear();
			RestoreMergedExteriorLOD();
			RestoreMergedMultiBounds();
			g_lodOrigRoot.reset();
			RestoreFixedBounds();
			RestoreMergedCollisions();
			g_mergeGroupRoot.reset();
			if (g_scene) {
				auto& data = g_scene->GetRuntimeData();
				for (auto& l : data.activeLights) {
					if (l && l->light) {
						l->worldTranslate = l->light->world.translate;
					}
				}
			}
			g_mergeParent.reset();
			if (Config::Get().verboseLog) {
				logger::info("[RemoteCell] UnmergeFromWorld restored EXTERIOR {} (cullHits: process1={} doorCull={} nodeCull={} nonMain={} shadowDoor={} shadowNode={} lodShadowSkips={} parabolicMerged={} rooms={} portalShared={})",
					DescribeCell(g_heldCell), p1Hits, doorCullHits, nodeCullHits, nonMainHits, shadowDoorHits, shadowNodeHits, lodSkipHits, paraHits, rmHits, psHits);
			}
			return;
		}

		auto* cell3D = g_heldCell ? Cell3D(g_heldCell) : nullptr;

		// M4b: Remove from worldScene BEFORE LightScene::Give erases accepted entries from g_mergedLights!
		if (worldScene) {
			for (const auto& l : g_mergedLights) {
				if (l) {
					LightScene::RemoveLightFromScene(worldScene, l);
				}
			}
		}
		if (cell3D && g_scene) {
			LightScene::Adopt(g_scene.get(), cell3D);
			if (!g_mergedLights.empty()) {
				LightScene::Give(g_scene.get(), g_mergedLights, [](const RE::BSLight*) { return true; });
			}
		}
		g_mergedLights.clear();
		g_mergedAnimated.clear();

		if (cell3D) {
			RE::NiPointer<RE::NiAVObject> keep(cell3D);
			if (cell3D->parent) {
				cell3D->parent->DetachChild(cell3D);
			}
			UnfixSubtreeFixedBounds(cell3D);
			cell3D->local = g_origCellLocal;
			if (g_scene) {
				g_scene->AttachChild(cell3D, true);
			}
			RE::NiUpdateData upd{};
			cell3D->Update(upd);
			RestoreMergedMultiBounds();
			FlattenSubtreeMotion(cell3D);
			ResetWorldSpaceParticles(cell3D);
			RestoreFixedBounds();
			RestoreMergedCollisions();
			RestoreMergedPortalGraph();

			if (g_scene) {
				auto& data = g_scene->GetRuntimeData();
				for (auto& l : data.activeLights) {
					if (l && l->light) {
						l->worldTranslate = l->light->world.translate;
					}
				}
			}
		} else {
			RestoreMergedPortalGraph();
			RestoreMergedMultiBounds();
			RestoreFixedBounds();
			RestoreMergedCollisions();
		}
		g_mergeParent.reset();
		if (Config::Get().verboseLog) {
			logger::info("[RemoteCell] UnmergeFromWorld restored {} (cullHits: process1={} doorCull={} nodeCull={} nonMain={} shadowDoor={} shadowNode={} parabolicMerged={} rooms={} portalShared={})",
				DescribeCell(g_heldCell), p1Hits, doorCullHits, nodeCullHits, nonMainHits, shadowDoorHits, shadowNodeHits, paraHits, rmHits, psHits);
		}
	}

	bool IsMerged() noexcept
	{
		return g_merged;
	}

	RE::NiAVObject* MergedRoot() noexcept
	{
		if (!g_merged || !g_heldCell) {
			return nullptr;
		}
		return g_mergeGroupRoot ? static_cast<RE::NiAVObject*>(g_mergeGroupRoot.get()) : Cell3D(g_heldCell);
	}

	MotionProbe::Frame PrepareWorldMotion()
	{
		// MotionProbe::View grants a single same-thread pass. Do not touch fog, LOD or actors here.
		const auto& cfg = Config::Get();
		if (!cfg.enabled || !cfg.worldMotionFallback) return {};
		auto motion = PreparePostCutMotion();
		if (!motion.settleFrame && !g_merged) return {};
		motion.worldMotion = true;
		if (g_merged) {
			SanitizeMergedMotion(motion);
			++g_previewMotionPasses;
			g_previewMotionFixed += motion.mergedFix;
		}
		if (motion.slot && cfg.verboseLog) {
			logger::info("[WorldMotion] fallback cut={} settleFrame={} slot={} cpuFix={}",
				motion.cut, motion.settleFrame, motion.slot, motion.cpuFix);
		}
		return motion;
	}

	void ArmPostCutMotionSettle(bool a_fullFlatten) noexcept
	{
		if (a_fullFlatten || !g_postCutSettleActive.load(std::memory_order_acquire)) {
			g_motionCutID.fetch_add(1, std::memory_order_release);
		}
		if (a_fullFlatten) {
			g_postCutSanitizedNodes.store(0u, std::memory_order_relaxed);
			g_postCutSanitizedFrames.store(0u, std::memory_order_relaxed);
			g_postCutScannedRoots.store(0u, std::memory_order_relaxed);
			g_postCutTraversedRoots.store(0u, std::memory_order_relaxed);
			g_postCutSkippedRoots.store(0u, std::memory_order_relaxed);
			g_postCutVisitedNodes.store(0u, std::memory_order_relaxed);
			g_postCutAdjustedObjects.store(0u, std::memory_order_relaxed);
			g_postCutVisitedSkinTransforms.store(0u, std::memory_order_relaxed);
			g_postCutAdjustedSkinTransforms.store(0u, std::memory_order_relaxed);
			g_postCutActorTeleportResets.store(0u, std::memory_order_relaxed);
			g_postCutFlattenedRoots.store(0u, std::memory_order_relaxed);
			g_postCutFlattenFrames.store(0u, std::memory_order_relaxed);
			g_postCutSettleRenderFrames.store(0u, std::memory_order_relaxed);
			g_postCutSettleSecRemaining.store(kPostCutMotionSettleSec, std::memory_order_relaxed);
			g_postCutSettleMinFrames.store(kPostCutMotionMinFrames, std::memory_order_release);
			g_postCutFullFlattenFrames.store(2, std::memory_order_release);
			g_postCutSettleActive.store(true, std::memory_order_release);
			return;
		}
		// Refresh at least one TRP-wakeup static+LOD sanitize frame without overwriting a pending full flatten.
		int cur = g_postCutFullFlattenFrames.load(std::memory_order_relaxed);
		while (cur < 1 &&
		       !g_postCutFullFlattenFrames.compare_exchange_weak(cur, 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
		}
		float remSec = g_postCutSettleSecRemaining.load(std::memory_order_relaxed);
		while (remSec < 2.0f &&
		       !g_postCutSettleSecRemaining.compare_exchange_weak(remSec, 2.0f, std::memory_order_relaxed, std::memory_order_relaxed)) {
		}
		int minFrames = g_postCutSettleMinFrames.load(std::memory_order_relaxed);
		while (minFrames < 30 &&
		       !g_postCutSettleMinFrames.compare_exchange_weak(minFrames, 30, std::memory_order_acq_rel, std::memory_order_relaxed)) {
		}
		g_postCutSettleActive.store(true, std::memory_order_release);
	}

	void ResetPostCutMotionState() noexcept
	{
		g_roomPreview.End();
		g_exteriorPreview.ReleaseExterior();
		EndInteriorCull();
		g_borrowedModels = {};
		GatePreview::trace.Stop();
		InteriorActors::frames.Stop();
		g_actorPreview.post = false;
		g_actorAfter = {};
		g_actorPreview.open = false;
		g_actorPreview.link = {};
		g_actorArrival = {};
		g_gateRefs = {};
		g_gateCut = {};
		g_gateFollow = {};
		g_deferredWater = {};
		g_coldStatics = {};
		g_staticTrace = {};
		g_previewScenery = {};
		g_bridgeWatch = {};
		g_switchWatch = {};
		g_arrivalCell = 0;
		MotionProbe::RequestReset();
		g_postCutSettleActive.store(false, std::memory_order_release);
		g_postCutFullFlattenFrames.store(0, std::memory_order_release);
		g_postCutSettleMinFrames.store(0, std::memory_order_release);
		g_postCutSettleSecRemaining.store(0.0f, std::memory_order_relaxed);
		g_postCutSanitizedNodes.store(0u, std::memory_order_relaxed);
		g_postCutSanitizedFrames.store(0u, std::memory_order_relaxed);
		g_postCutScannedRoots.store(0u, std::memory_order_relaxed);
		g_postCutTraversedRoots.store(0u, std::memory_order_relaxed);
		g_postCutSkippedRoots.store(0u, std::memory_order_relaxed);
		g_postCutVisitedNodes.store(0u, std::memory_order_relaxed);
		g_postCutAdjustedObjects.store(0u, std::memory_order_relaxed);
		g_postCutVisitedSkinTransforms.store(0u, std::memory_order_relaxed);
		g_postCutAdjustedSkinTransforms.store(0u, std::memory_order_relaxed);
		g_postCutActorTeleportResets.store(0u, std::memory_order_relaxed);
		g_postCutFlattenedRoots.store(0u, std::memory_order_relaxed);
		g_postCutFlattenFrames.store(0u, std::memory_order_relaxed);
		g_postCutSettleRenderFrames.store(0u, std::memory_order_relaxed);
	}
}
