#include "SeamlessTravel.h"

#include "Config.h"
#include "DoorGeometry.h"
#include "Hooks.h"
#include "LoadingFlowBridge.h"
#include "MotionProbe.h"
#include "NativeRenderLite.h"
#include "RemoteCellLite.h"

#include <SKSE/SKSE.h>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <optional>
#include <unordered_set>
#include <vector>

namespace logger = SKSE::log;

namespace Portal::SeamlessTravel
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		struct PendingTrip
		{
			RE::FormID        doorID = 0;
			RE::FormID        sourceDoorID = 0;
			RE::FormID        destCellID = 0;
			bool              exactWalkThrough = false;
			RE::NiPoint3      arrivalWorldPos{};
			float             arrivalYaw = 0.0f;
			Clock::time_point requestedAt{};
			RE::FormID        cityDestination = 0;
		};

		struct LastCutInfo
		{
			RE::FormID        doorID = 0;
			RE::FormID        sourceDoorID = 0;
			RE::FormID        destCellID = 0;
			Clock::time_point completedAt{};
		};

		constexpr auto kPostCutEchoWindow = std::chrono::milliseconds(6000);

		bool                       g_hooksInstalled = false;
		bool                       g_endOfFrameHooked = false;
		bool                       g_seamlessTeleport = false;
		bool                       g_cutHadHandover = false;
		bool                       g_activeCross = false;
		std::optional<PendingTrip> g_pending;
		std::optional<PendingTrip> g_activeTrip;
		std::optional<float>       g_arrivalYaw;
		std::optional<LastCutInfo> g_lastCut;
		Clock::time_point          g_beginAt{};
		int                        g_spreadFrames = 0;
		std::atomic<bool>          g_arrivalFrame{ false };
		std::atomic<bool>          g_snapMotionVectorsNextShift{ false };
		bool                       g_trpPendingMenuClose = false;

		[[nodiscard]] REL::Relocation<bool*> SkipLoadScreenPtr()
		{
			static REL::Relocation<bool*> ptr{ REL::RelocationID(514187, 400337) };
			return ptr;
		}

		[[nodiscard]] REL::Relocation<bool*> LoadScreenUpPtr()
		{
			static REL::Relocation<bool*> ptr{ REL::RelocationID(514186, 400336) };
			return ptr;
		}

		[[nodiscard]] RE::PLAYER_TARGET_LOC* QueuedTargetLoc(RE::PlayerCharacter* a_player)
		{
			if (!a_player) {
				return nullptr;
			}
			const auto off = Hooks::Offset<std::uintptr_t>(0x640, 0x640, 0x648, 0x650);
			return reinterpret_cast<RE::PLAYER_TARGET_LOC*>(reinterpret_cast<std::uintptr_t>(a_player) + off);
		}

		[[nodiscard]] RE::BSTArray<RE::NiPointer<RE::BSLight>>& ActiveShadowLights(RE::ShadowSceneNode::RUNTIME_DATA& a_data)
		{
			return reinterpret_cast<RE::BSTArray<RE::NiPointer<RE::BSLight>>&>(a_data.unk148);
		}

		[[nodiscard]] RE::BSTArray<RE::NiPointer<RE::BSLight>>& LightQueueAdd(RE::ShadowSceneNode::RUNTIME_DATA& a_data)
		{
			return reinterpret_cast<RE::BSTArray<RE::NiPointer<RE::BSLight>>&>(a_data.unk160);
		}

		[[nodiscard]] RE::BSTArray<RE::NiPointer<RE::BSLight>>& LightQueueRemove(RE::ShadowSceneNode::RUNTIME_DATA& a_data)
		{
			return reinterpret_cast<RE::BSTArray<RE::NiPointer<RE::BSLight>>&>(a_data.unk178);
		}

		[[nodiscard]] std::pair<std::uintptr_t, std::uintptr_t> ModuleImageRange(const wchar_t* a_dllName) noexcept
		{
			HMODULE mod = a_dllName ? ::GetModuleHandleW(a_dllName) : nullptr;
			if (!mod) {
				return {};
			}
			const auto  base = reinterpret_cast<std::uintptr_t>(mod);
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) {
				return {};
			}
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
			if (!nt || nt->Signature != IMAGE_NT_SIGNATURE) {
				return {};
			}
			return { base, base + nt->OptionalHeader.SizeOfImage };
		}

		int NotifyModuleLoadingMenu(std::pair<std::uintptr_t, std::uintptr_t> a_range, bool a_open, bool a_close)
		{
			if (!a_range.first) {
				return 0;
			}
			auto* ui = RE::UI::GetSingleton();
			auto* source = ui ? ui->GetEventSource<RE::MenuOpenCloseEvent>() : nullptr;
			if (!source) {
				return 0;
			}

			const RE::MenuOpenCloseEvent opened{ RE::LoadingMenu::MENU_NAME, true };
			const RE::MenuOpenCloseEvent closed{ RE::LoadingMenu::MENU_NAME, false };
			RE::BSSpinLockGuard          locker(source->lock);
			std::vector<RE::BSTEventSink<RE::MenuOpenCloseEvent>*> targets;
			targets.reserve(8);
			for (auto* sink : source->sinks) {
				const auto vtable = sink ? *reinterpret_cast<const std::uintptr_t*>(sink) : 0;
				if (vtable >= a_range.first && vtable < a_range.second) {
					targets.push_back(sink);
				}
			}
			for (auto* sink : targets) {
				if (a_open) {
					sink->ProcessEvent(&opened, source);
				}
				if (a_close) {
					sink->ProcessEvent(&closed, source);
				}
			}
			return static_cast<int>(targets.size());
		}

		void ResetClothPhysics()
		{
			if (!Config::Get().resetSMP) {
				return;
			}
			static const auto smpRange = ModuleImageRange(L"hdtsmp64.dll");
			const int         notified = NotifyModuleLoadingMenu(smpRange, true, true);
			if (notified > 0 && Config::Get().verboseLog) {
				logger::info("[Travel] ResetClothPhysics notified {} hdtsmp64.dll sink(s)", notified);
			}
		}

		// M4h: Open Shaders / CommunityShaders registers 6 MenuOpenCloseEvent sinks for "Loading Menu"
		// (Feature::DrainSceneTransitions -> IBL/DynamicCubemaps/SnowCover/Skylighting reset,
		// SceneSettingsManager::ResolveAndApply, ScreenSpaceGI, UnifiedWater, Upscaling, EditorWindow).
		// All sinks only set lock-free/atomic dirty flags (zero D3D calls inside ProcessEvent). Because
		// SkipLoadScreen suppresses Skyrim's real Loading Menu on seamless cuts, dispatch a balanced
		// open->close pair once ProcessTeleport has updated TES::worldSpace & player->parentCell.
		void NotifyCommunityShadersTransition()
		{
			static const auto csRange = ModuleImageRange(L"CommunityShaders.dll");
			const int         notified = NotifyModuleLoadingMenu(csRange, true, true);
			if (notified > 0 && Config::Get().verboseLog) {
				logger::info("[Travel] OpenShaders/CS transition notified via {} sink(s)", notified);
			}
		}

		void FlushPendingRenderPipelineReset(bool a_forceEvenIfMenuOpen = false)
		{
			if (!std::exchange(g_trpPendingMenuClose, false)) {
				return;
			}
			if (!a_forceEvenIfMenuOpen) {
				if (auto* ui = RE::UI::GetSingleton(); ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
					return;
				}
			}
			static const auto trpRange = ModuleImageRange(L"TheosRenderPipeline.dll");
			const int         notified = NotifyModuleLoadingMenu(trpRange, false, true);
			if (notified > 0) {
				if (!a_forceEvenIfMenuOpen) {
					// Ensure TRP's upcoming reset=true wakeup frame sees sanitized static & LOD motion vectors.
					RemoteCellLite::ArmPostCutMotionSettle(false);
				}
				if (Config::Get().verboseLog) {
					logger::info("[Travel] RenderPipeline transition gate opened via {} sink(s)", notified);
				}
			}
		}

		void BeginRenderPipelineReset()
		{
			// Ensure an earlier open/close cycle is always balanced before arming a new one.
			FlushPendingRenderPipelineReset(true);
			static const auto trpRange = ModuleImageRange(L"TheosRenderPipeline.dll");
			const int         notified = NotifyModuleLoadingMenu(trpRange, true, false);
			if (notified > 0) {
				g_trpPendingMenuClose = true;
				if (Config::Get().verboseLog) {
					logger::info("[Travel] RenderPipeline cut reset armed via {} sink(s)", notified);
				}
			}
		}

		struct TravelAutosaveHook
		{
			static void Thunk(void* a_manager, std::uint32_t a_flags)
			{
				if (g_seamlessTeleport && Config::Get().skipAutosave) {
					return;
				}
				func(a_manager, a_flags);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct WaitForLoadsHook
		{
			static std::uint64_t Thunk(void* a_taskPool, std::uint32_t a_level)
			{
				// M4h: Only skip ProcessTeleport's WaitForLoads(level=5) when we actually handed over
				// pre-attached destination cell(s). On cold exterior cuts (saveGridOk=false, 0 cells
				// handed over), let the engine finish loading all 25 grid cells + persistentCell cleanly.
				if (g_seamlessTeleport && g_cutHadHandover && Config::Get().skipWaitForLoads) {
					return 0;
				}
				return func(a_taskPool, a_level);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		// R9-Phase 1: TES::SetCurrentCell (exterior, SE 13172+0x402/+0x437 / AE 13317+0x4A0/+0x4D5) waits on the
		// task pool twice on cold exits from an interior; skip when our 3x3 exterior cells are handed over attached.
		template <int Tag>
		struct GridLoadWaitHook
		{
			static std::uint64_t Thunk(void* a_taskPool, std::uint32_t a_level)
			{
				if (g_seamlessTeleport && Config::Get().skipWaitForLoads && !RemoteCellLite::HandedExterior().empty()) {
					return 0;
				}
				return func(a_taskPool, a_level);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct PathingWaitHook
		{
			static void Thunk(void* a_pathing)
			{
				if (g_seamlessTeleport && g_cutHadHandover && Config::Get().skipPathingWait) {
					return;
				}
				func(a_pathing);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct CloseLoadScreenHook
		{
			static bool Thunk(bool a_show, void* a_arg2, bool a_arg3, bool a_arg4)
			{
				if (g_seamlessTeleport && Config::Get().skipLoadScreenClose && !a_show && !*LoadScreenUpPtr()) {
					return false;
				}
				return func(a_show, a_arg2, a_arg3, a_arg4);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct ExtraFrameHook
		{
			static void Thunk(void* a_main)
			{
				if (g_seamlessTeleport && g_cutHadHandover && Config::Get().skipExtraFrame) {
					return;
				}
				func(a_main);
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		template <class F>
		void UpdateLightsSpread(RE::ShadowSceneNode* a_scene, void* a_arg, F&& a_update)
		{
			const bool world = a_scene && (a_scene == RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0]);
			if (!Config::Get().spreadLights || g_spreadFrames <= 0 || !world) {
				a_update(a_scene, a_arg);
				return;
			}
			constexpr std::size_t                   kLightsPerUpdate = 32;
			auto&                                   data = a_scene->GetRuntimeData();
			std::vector<RE::NiPointer<RE::BSLight>> held;
			std::unordered_set<const RE::BSLight*>  removing;
			{
				RE::BSSpinLockGuard locker(data.unk1A8);
				auto&               queue = LightQueueAdd(data);
				auto&               shadowLights = ActiveShadowLights(data);
				{
					RE::BSTArray<RE::NiPointer<RE::BSLight>> fresh;
					for (auto& light : queue) {
						const auto same = [&](const auto& a_active) {
							return a_active && light && a_active->light == light->light;
						};
						if (const auto active = std::ranges::find_if(data.activeLights, same); active != data.activeLights.end()) {
							// Keep dynamic light flag synced (BSLight::dynamic @ +0x46).
							if (*active && light) {
								(*active)->unk046 = light->unk046;
							}
						} else if (std::ranges::none_of(shadowLights, same)) {
							fresh.push_back(light);
						}
					}
					queue = std::move(fresh);
				}

				if (queue.size() > kLightsPerUpdate) {
					auto*      player = RE::PlayerCharacter::GetSingleton();
					const auto at = player ? player->GetPosition() : RE::NiPoint3{};
					std::vector<RE::NiPointer<RE::BSLight>> all;
					std::unordered_set<const RE::NiLight*>  seenNi;
					for (auto& light : queue) {
						if (!light || !light->light || seenNi.insert(light->light.get()).second) {
							all.push_back(light);
						}
					}
					std::ranges::stable_sort(all, {}, [&](const RE::NiPointer<RE::BSLight>& a_l) {
						return (a_l && a_l->light) ? a_l->light->world.translate.GetSquaredDistance(at) : 0.0f;
					});
					queue.clear();
					for (std::size_t i = 0; i < all.size(); ++i) {
						if (i < kLightsPerUpdate) {
							queue.push_back(all[i]);
						} else {
							held.push_back(all[i]);
						}
					}
				}
				for (auto& r : LightQueueRemove(data)) {
					removing.insert(r.get());
				}
			}

			a_update(a_scene, a_arg);

			if (!held.empty()) {
				RE::BSSpinLockGuard locker(data.unk1A8);
				auto&               queue = LightQueueAdd(data);
				for (auto& light : held) {
					if (light && !removing.contains(light.get())) {
						queue.push_back(light);
					}
				}
			}
		}

		struct TeleportLightsHook
		{
			static void Thunk(RE::ShadowSceneNode* a_scene, void* a_arg)
			{
				if (g_seamlessTeleport && g_cutHadHandover) {
					g_spreadFrames = 30;
				}
				UpdateLightsSpread(a_scene, a_arg, [](RE::ShadowSceneNode* a_s, void* a_a) { func(a_s, a_a); });
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct FrameLightsHook
		{
			static void Thunk(RE::ShadowSceneNode* a_scene, void* a_arg)
			{
				const bool world = a_scene && (a_scene == RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0]);
				UpdateLightsSpread(a_scene, a_arg, [](RE::ShadowSceneNode* a_s, void* a_a) { func(a_s, a_a); });
				if (world && g_spreadFrames > 0) {
					--g_spreadFrames;
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		void ClearTeleportFade()
		{
			for (const RE::FormID imodID : { 0x000F756Du, 0x000F756Eu, 0x000F756Fu }) {
				if (auto* imod = RE::TESForm::LookupByID<RE::TESImageSpaceModifier>(imodID)) {
					RE::ImageSpaceModifierInstanceForm::Stop(imod);
				}
			}
			RE::ImageSpaceModifierInstanceForm::StopCrossFade(0.0f);
			if (auto* ui = RE::UI::GetSingleton(); ui && ui->IsMenuOpen(RE::FaderMenu::MENU_NAME)) {
				if (auto* queue = RE::UIMessageQueue::GetSingleton()) {
					queue->AddMessage(RE::FaderMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kHide, nullptr);
				}
			}
		}

		void StopDoorOpenAnimation(RE::PlayerCharacter* a_player)
		{
			if (!a_player) {
				return;
			}
			bool offsetGPMA = false;
			if (a_player->GetGraphVariableBool("bOffsetGPMA", offsetGPMA) && offsetGPMA) {
				a_player->NotifyAnimationGraph("OffsetGPMAStop");
				a_player->SetGraphVariableInt("iGPMAOffsetType", 0);
			}
			a_player->NotifyAnimationGraph("OffsetStop");
		}

		void FlattenPlayerMotion(RE::PlayerCharacter* a_player)
		{
			if (!a_player) {
				return;
			}
			for (const bool fp : { false, true }) {
				if (auto* root = a_player->Get3D(fp)) {
					RE::BSVisit::TraverseScenegraphObjects(root, [](RE::NiAVObject* a_object) {
						if (a_object) {
							a_object->previousWorld = a_object->world;
						}
						return RE::BSVisit::BSVisitControl::kContinue;
					});
				}
			}
		}

		void FallbackToLoadingFlow(RE::FormID a_doorID, std::string_view a_why)
		{
			logger::warn("[Travel] Falling back to LoadingFlow for door 0x{:08X}: {}", a_doorID, a_why);
			NativeRenderLite::ClearDoor();
			DoorGeometry::RestorePristine();
			*SkipLoadScreenPtr() = false;
			RemoteCellLite::ReturnHandedRoom();
			RemoteCellLite::Release(false, true);
			RemoteCellLite::FlushPendingDetaches(true);
			g_activeCross = false;
			g_cutHadHandover = false;
			g_activeTrip.reset();
			g_arrivalYaw.reset();
			if (Config::Get().shieldWithLoadingFlow) {
				Bridge::DisarmTransition("travel_fallback");
			}
			if (a_doorID != 0 && !Bridge::TriggerDoorTransition(a_doorID, 0)) {
				logger::error("[Travel] LoadingFlow_TriggerDoorTransition failed for door 0x{:08X}", a_doorID);
			}
		}

		void Begin(const PendingTrip& a_trip)
		{
			g_beginAt = Clock::now();
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* door = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_trip.doorID);
			auto* dest = RE::TESForm::LookupByID<RE::TESObjectCELL>(a_trip.destCellID);
			auto* base = door ? door->GetBaseObject() : nullptr;
			auto* doorBase = base ? base->As<RE::TESObjectDOOR>() : nullptr;

			const bool heldMatches =
				(RemoteCellLite::HeldCell() != nullptr && RemoteCellLite::IsReady()) &&
				((dest && RemoteCellLite::HeldCell() == dest) ||
				 (RemoteCellLite::HeldIsExterior() &&
				  (RemoteCellLite::HeldDoor() == a_trip.doorID || RemoteCellLite::HeldDoor() == a_trip.sourceDoorID)));
			if (a_trip.cityDestination || RemoteCellLite::HoldingCityGate()) {
				auto* target = RemoteCellLite::HeldWorldSpace();
				if (!target || target->GetFormID() != a_trip.cityDestination ||
				    !RemoteCellLite::MatchesCityGate(player, door) || !RemoteCellLite::IsMerged() ||
				    !dest || RemoteCellLite::HeldCell() != dest || !a_trip.exactWalkThrough) {
					logger::warn("[CityGate] cancel door={:08X} reason=changedBeforeCut", a_trip.doorID);
					NativeRenderLite::ClearDoor();
					DoorGeometry::RestorePristine();
					RemoteCellLite::Release(false);
					return;
				}
			}
			if (!player || !door || !doorBase || !heldMatches) {
				FallbackToLoadingFlow(a_trip.doorID, "pre-attached room invalidated before frame cut");
				return;
			}

			if (Config::Get().shieldWithLoadingFlow) {
				Bridge::ArmExternalTransition(a_trip.destCellID, a_trip.doorID, 0);
			}

			NativeRenderLite::ClearDoor();
			if (DoorGeometry::ActiveDoorID() != 0) {
				NativeRenderLite::LogAndResetStats();
				DoorGeometry::PrepareForSeamlessCut();
			}
			RemoteCellLite::Release(true);
			g_cutHadHandover = RemoteCellLite::HasHandedDestination();
			*SkipLoadScreenPtr() = true;

			REL::Relocation<void (*)(RE::TESObjectDOOR*, RE::RefHandle*)> teleportThroughDoor{ REL::RelocationID(17523, 17924) };
			RE::RefHandle                                                 handle = door->GetHandle().native_handle();
			auto*                                                         queued = QueuedTargetLoc(player);
			teleportThroughDoor(doorBase, &handle);

			if (!queued || !queued->isValid) {
				FallbackToLoadingFlow(a_trip.doorID, "teleportThroughDoor did not mark queuedTargetLoc valid");
				return;
			}

			g_arrivalYaw.reset();
			if (a_trip.exactWalkThrough) {
				const auto marker = queued->location;
				auto       pos = a_trip.arrivalWorldPos;
				pos.z = std::clamp(pos.z, marker.z - 16.0f, marker.z + 48.0f);
				queued->location = pos;
				queued->angle = { player->GetAngleX(), 0.0f, a_trip.arrivalYaw };
				g_arrivalYaw = a_trip.arrivalYaw;
			}

			g_activeTrip = a_trip;
			g_activeCross = true;
		}

		struct ProcessTeleportHook
		{
			static void Thunk(RE::PlayerCharacter* a_player)
			{
				if (!g_endOfFrameHooked) {
					FlushPendingRenderPipelineReset();
					if (g_pending) {
						const auto trip = *g_pending;
						g_pending.reset();
						Begin(trip);
					}
				}

				const bool ours = g_activeCross;
				g_seamlessTeleport = ours;

				struct CameraPose
				{
					RE::NiPoint3 expected, actual;
					float        target, current, pitch;
					float        yawTarget, yawCurrent;
				};
				std::optional<CameraPose> cameraPose;
				RE::ThirdPersonState*     thirdPerson = nullptr;
				float                     yawBefore = 0.0f;

				auto* camera = RE::PlayerCamera::GetSingleton();
				if (ours && a_player && camera && camera->currentState) {
					yawBefore = a_player->GetAngleZ();
					const auto cid = camera->currentState->id;
					if (cid == RE::CameraStates::kThirdPerson || cid == RE::CameraStates::kMount || cid == RE::CameraStates::kDragon) {
						thirdPerson = static_cast<RE::ThirdPersonState*>(camera->currentState.get());
						cameraPose = CameraPose{
							thirdPerson->posOffsetExpected,
							thirdPerson->posOffsetActual,
							thirdPerson->targetZoomOffset,
							thirdPerson->currentZoomOffset,
							thirdPerson->pitchZoomOffset,
							thirdPerson->targetYaw,
							thirdPerson->currentYaw
						};
					}
				}

				const auto t0 = Clock::now();
				func(a_player);
				const double teleportMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

				g_seamlessTeleport = false;
				const bool cutHadHandover = std::exchange(g_cutHadHandover, false);
				if (ours) {
					RemoteCellLite::OnTeleportArrived(a_player);
				}
				RemoteCellLite::ReturnHandedRoom();
				const auto finishedTrip = std::exchange(g_activeTrip, std::nullopt);

				if (std::exchange(g_activeCross, false)) {
					*SkipLoadScreenPtr() = false;
					DoorGeometry::FinishSeamlessCut();
					ClearTeleportFade();
					StopDoorOpenAnimation(a_player);
					const auto customYaw = std::exchange(g_arrivalYaw, std::nullopt);
					if (customYaw && a_player) {
						a_player->SetRotationZ(*customYaw);
					}
					if (cameraPose && thirdPerson && a_player) {
						const float yawTurn = customYaw ? (*customYaw - yawBefore) : (a_player->GetAngleZ() - yawBefore);
						thirdPerson->posOffsetExpected = cameraPose->expected;
						thirdPerson->posOffsetActual = cameraPose->actual;
						thirdPerson->targetZoomOffset = cameraPose->target;
						thirdPerson->currentZoomOffset = cameraPose->current;
						thirdPerson->pitchZoomOffset = cameraPose->pitch;
						thirdPerson->targetYaw = cameraPose->yawTarget + yawTurn;
						thirdPerson->currentYaw = cameraPose->yawCurrent + yawTurn;
					}

					ResetClothPhysics();
					NotifyCommunityShadersTransition();
					BeginRenderPipelineReset();

					if (auto* sky = RE::Sky::GetSingleton()) {
						static REL::Relocation<void (*)(RE::Sky*, float)> updateSky{ REL::RelocationID(25682, 26229) };
						updateSky(sky, 0.0f);
					}
					if (a_player) {
						a_player->Update3DPosition(true);
						for (const bool fp : { false, true }) {
							if (auto* root = a_player->Get3D(fp)) {
								RE::NiUpdateData update;
								root->Update(update);
							}
						}
						FlattenPlayerMotion(a_player);
					}
					if (camera) {
						camera->Update();
					}
					if (Config::Get().shieldWithLoadingFlow) {
						Bridge::DisarmTransition("m1_seamless_cut");
					}

					auto*            arrivedCell = a_player ? a_player->GetParentCell() : nullptr;
					const RE::FormID arrivedID = arrivedCell ? arrivedCell->GetFormID() : 0u;
					if (finishedTrip && finishedTrip->cityDestination) {
						auto* world = arrivedCell && !arrivedCell->IsInteriorCell() ? a_player->GetWorldspace() : nullptr;
						const auto actual = world ? world->GetFormID() : 0u;
						logger::info("[CityGate] arrived door={:08X} expected={:08X} actual={:08X} cell={:08X} matched={} handed={}",
							finishedTrip->doorID, finishedTrip->cityDestination, actual, arrivedID,
							actual == finishedTrip->cityDestination, cutHadHandover);
					}
					if (finishedTrip) {
						g_lastCut = LastCutInfo{
							finishedTrip->doorID,
							finishedTrip->sourceDoorID,
							arrivedID != 0u ? arrivedID : finishedTrip->destCellID,
							Clock::now()
						};
					}

					g_arrivalFrame.store(true, std::memory_order_release);
					const double totalMs = std::chrono::duration<double, std::milli>(Clock::now() - g_beginAt).count();
					MotionProbe::HotCut(arrivedID);
					logger::info("[Travel] HOT CUT complete -> cell 0x{:08X} (handed={}, engineStep={:.1f} ms, totalCut={:.1f} ms)",
						arrivedID, cutHadHandover, teleportMs, totalMs);
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct EndOfFrameHook
		{
			static void Thunk()
			{
				func();
				FlushPendingRenderPipelineReset();
				RemoteCellLite::FlushPendingDetaches(false);
				if (!g_pending && !g_activeTrip) {
					RemoteCellLite::StepAtEndOfFrame();
				}
				if (g_pending) {
					const auto trip = *g_pending;
					g_pending.reset();
					Begin(trip);
					if (g_activeCross) {
						ProcessTeleportHook::Thunk(RE::PlayerCharacter::GetSingleton());
					}
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct ShiftCameraViewDataHook
		{
			static void Thunk(void* a_gfxState)
			{
				func(a_gfxState);
				if (g_snapMotionVectorsNextShift.exchange(false, std::memory_order_acq_rel)) {
					NativeRenderLite::SnapShadowStateMotionVectors();
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};
	}

	bool InstallHooks()
	{
		if (g_hooksInstalled) {
			return true;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (player) {
			const auto isValidOff = Hooks::Offset<std::uintptr_t>(0x682, 0x682, 0x68A, 0x692);
			const auto actualOff = reinterpret_cast<std::uintptr_t>(&QueuedTargetLoc(player)->isValid) - reinterpret_cast<std::uintptr_t>(player);
			if (actualOff != isValidOff) {
				logger::error("[Travel] PLAYER_TARGET_LOC offset mismatch (expected 0x{:X}, got 0x{:X})", isValidOff, actualOff);
				return false;
			}
		}

		REL::Relocation<std::uintptr_t> teleportSite{ REL::RelocationID(35565, 36564), REL::Relocate(0x53, 0x6E) };
		if (!Hooks::VerifyCall(teleportSite.address(), REL::RelocationID(39366, 40438), "travel: ProcessTeleport")) {
			logger::error("[Travel] Core ProcessTeleport hook failed verification; M1 seamless travel disabled");
			return false;
		}
		auto& trampoline = SKSE::GetTrampoline();
		ProcessTeleportHook::func = trampoline.write_call<5>(teleportSite.address(), ProcessTeleportHook::Thunk);

		REL::Relocation<std::uintptr_t> autosaveSite{ REL::RelocationID(39366, 40438), REL::Relocate(0x897, 0x927) };
		if (Hooks::VerifyCall(autosaveSite.address(), REL::RelocationID(34859, 35769), "travel: autosave")) {
			TravelAutosaveHook::func = trampoline.write_call<5>(autosaveSite.address(), TravelAutosaveHook::Thunk);
		}

		REL::Relocation<std::uintptr_t> waitSite{ REL::RelocationID(39366, 40438), REL::Relocate(0x822, 0x8B2) };
		if (Hooks::VerifyCall(waitSite.address(), REL::RelocationID(73972, 75708), "travel: WaitForLoads")) {
			WaitForLoadsHook::func = trampoline.write_call<5>(waitSite.address(), WaitForLoadsHook::Thunk);
		}

		{
			REL::Relocation<std::uintptr_t> gridWaitSite0{ REL::RelocationID(13172, 13317), REL::Relocate(0x402, 0x4A0) };
			if (Hooks::VerifyCall(gridWaitSite0.address(), REL::RelocationID(73972, 75708), "travel: GridLoadWait#0")) {
				GridLoadWaitHook<0>::func = trampoline.write_call<5>(gridWaitSite0.address(), GridLoadWaitHook<0>::Thunk);
			}
			REL::Relocation<std::uintptr_t> gridWaitSite1{ REL::RelocationID(13172, 13317), REL::Relocate(0x437, 0x4D5) };
			if (Hooks::VerifyCall(gridWaitSite1.address(), REL::RelocationID(73972, 75708), "travel: GridLoadWait#1")) {
				GridLoadWaitHook<1>::func = trampoline.write_call<5>(gridWaitSite1.address(), GridLoadWaitHook<1>::Thunk);
			}
		}

		REL::Relocation<std::uintptr_t> closeLoadSite{ REL::RelocationID(39366, 40438), REL::Relocate(0x8C3, 0x952) };
		if (Hooks::VerifyCall(closeLoadSite.address(), REL::RelocationID(13214, 13363), "travel: CloseLoadScreen")) {
			CloseLoadScreenHook::func = trampoline.write_call<5>(closeLoadSite.address(), CloseLoadScreenHook::Thunk);
		}

		REL::Relocation<std::uintptr_t> pathingSite{ REL::RelocationID(13171, 13316), REL::Relocate(0x64F, 0x7E5) };
		if (Hooks::VerifyCall(pathingSite.address(), REL::RelocationID(29619, 30451), "travel: PathingWait")) {
			PathingWaitHook::func = trampoline.write_call<5>(pathingSite.address(), PathingWaitHook::Thunk);
		}

		REL::Relocation<std::uintptr_t> extraFrameSite{ REL::RelocationID(13171, 13316), REL::Relocate(0x24C, 0x273) };
		if (Hooks::VerifyCall(extraFrameSite.address(), REL::RelocationID(35556, 36555), "travel: ExtraFrame")) {
			ExtraFrameHook::func = trampoline.write_call<5>(extraFrameSite.address(), ExtraFrameHook::Thunk);
		}

		if (!REL::Module::IsVR()) {
			const REL::RelocationID kShiftTarget(75696, 77505);
			const auto              mainDraw = REL::Relocation<std::uintptr_t>(REL::RelocationID(35560, 36559)).address();
			std::uintptr_t          shiftSite = mainDraw + Hooks::Offset(0x2D2, 0x2F0, 0x2F0, 0x2F0);
			bool                    shiftOk = false;
			if (REL::Module::IsAE() && mainDraw && kShiftTarget.address()) {
				const auto expected = kShiftTarget.address();
				auto       isDirectMatch = [expected](std::uintptr_t a_addr) noexcept {
                    if (!Hooks::InGameText(a_addr)) {
                        return false;
                    }
                    const auto* code = reinterpret_cast<const std::uint8_t*>(a_addr);
                    if (code[0] != 0xE8) {
                        return false;
                    }
                    std::int32_t rel = 0;
                    std::memcpy(&rel, code + 1, sizeof(rel));
                    return a_addr + 5 + rel == expected;
                };
				if (!isDirectMatch(shiftSite)) {
					// AE 1.6.x Main::Draw (36559) is 29 bytes shorter than 1.7.104; locate the unique
					// `lea rcx, [rip+disp32] ; call ShiftCameraViewData` site inside [0x200, 0x450].
					std::uintptr_t found = 0;
					int            hits = 0;
					for (std::uintptr_t off = 0x200; off <= 0x450; ++off) {
						const auto cand = mainDraw + off;
						if (!Hooks::InGameText(cand - 7) || !Hooks::InGameText(cand + 5)) {
							continue;
						}
						const auto* code = reinterpret_cast<const std::uint8_t*>(cand);
						if (code[-7] == 0x48 && code[-6] == 0x8D && code[-5] == 0x0D && isDirectMatch(cand)) {
							found = cand;
							++hits;
						}
					}
					if (hits == 1) {
						shiftSite = found;
						logger::info("[Travel] Located AE ShiftCameraViewData call at Main::Draw+0x{:X}", found - mainDraw);
					}
				}
			}
			if (Hooks::VerifyCall(shiftSite, kShiftTarget, "travel: ShiftCameraViewData")) {
				ShiftCameraViewDataHook::func = trampoline.write_call<5>(shiftSite, ShiftCameraViewDataHook::Thunk);
				shiftOk = true;
			}
			if (!shiftOk) {
				logger::warn("[Travel] ShiftCameraViewData hook skipped; arrival motion-vector snap relies on ShadowState alone");
			}
		}

		REL::Relocation<std::uintptr_t> eofSite{ REL::RelocationID(35565, 36564), Hooks::Offset(0x5E8, 0xAA8, 0xAAD, 0xABF) };
		if (Hooks::VerifyCall(eofSite.address(), REL::RelocationID(34554, 35409), "travel: EndOfFrame")) {
			EndOfFrameHook::func = trampoline.write_call<5>(eofSite.address(), EndOfFrameHook::Thunk);
			g_endOfFrameHooked = true;
		} else {
			logger::warn("[Travel] EndOfFrameHook not installed; falling back to start-of-next-frame ProcessTeleport");
		}

		const REL::RelocationID         kUpdateLights(99701, 106335);
		REL::Relocation<std::uintptr_t> teleportLightsSite{ REL::RelocationID(39657, 40744), REL::Relocate(0x3DC, 0x3D2) };
		REL::Relocation<std::uintptr_t> frameLightsSite{ REL::RelocationID(99703, 106337), 0x2B };
		if (Hooks::VerifyCall(teleportLightsSite.address(), kUpdateLights, "travel: TeleportLights") &&
			Hooks::VerifyCall(frameLightsSite.address(), kUpdateLights, "travel: FrameLights")) {
			TeleportLightsHook::func = trampoline.write_call<5>(teleportLightsSite.address(), TeleportLightsHook::Thunk);
			FrameLightsHook::func = trampoline.write_call<5>(frameLightsSite.address(), FrameLightsHook::Thunk);
		}

		g_hooksInstalled = true;
		logger::info("[Travel] Installed M1 travel hooks (endOfFrame={})", g_endOfFrameHooked);
		return true;
	}

	bool HooksReady() noexcept { return g_hooksInstalled; }
	bool EndOfFrameHooked() noexcept { return g_endOfFrameHooked; }

	void RequestDoorTransition(RE::FormID a_doorID, RE::FormID a_destCellID, RE::FormID a_sourceDoorID)
	{
		if (g_pending || g_activeCross) {
			return;
		}
		g_pending = PendingTrip{ a_doorID, a_sourceDoorID, a_destCellID, false, RE::NiPoint3{}, 0.0f, Clock::now() };
	}

	void RequestCrossing(const CrossingSpec& a_spec)
	{
		if (g_pending || g_activeCross) {
			return;
		}
		g_pending = PendingTrip{
			a_spec.doorID,
			a_spec.sourceDoorID,
			a_spec.destCellID,
			a_spec.exactWalkThrough,
			a_spec.arrivalWorldPos,
			a_spec.arrivalYaw,
			Clock::now(),
			RemoteCellLite::HoldingCityGate() && RemoteCellLite::HeldWorldSpace() ?
				RemoteCellLite::HeldWorldSpace()->GetFormID() : 0u
		};
	}

	bool HasPendingTrip() noexcept
	{
		return g_pending.has_value() || g_activeCross;
	}

	bool ShouldSuppressPostCutEcho(RE::FormID a_doorID, RE::FormID a_sourceDoorID, RE::FormID a_hostCellID, std::uint32_t a_policyFlags) noexcept
	{
		if (!g_lastCut) {
			return false;
		}
		if (Clock::now() - g_lastCut->completedAt > kPostCutEchoWindow) {
			g_lastCut.reset();
			return false;
		}
		if ((a_policyFlags & kLF_DoorFlag_SameCell) == 0u || a_hostCellID == 0u || a_hostCellID != g_lastCut->destCellID) {
			return false;
		}
		const auto matchesCutDoor = [&](RE::FormID a_id) {
			return a_id != 0u && (a_id == g_lastCut->doorID || a_id == g_lastCut->sourceDoorID);
		};
		return matchesCutDoor(a_doorID) || matchesCutDoor(a_sourceDoorID);
	}

	void ForgetTrip()
	{
		FlushPendingRenderPipelineReset(true);
		RemoteCellLite::ResetPostCutMotionState();
		g_pending.reset();
		g_activeTrip.reset();
		g_arrivalYaw.reset();
		g_lastCut.reset();
		g_seamlessTeleport = false;
		g_cutHadHandover = false;
		g_activeCross = false;
		g_spreadFrames = 0;
		g_arrivalFrame.store(false, std::memory_order_release);
		*SkipLoadScreenPtr() = false;
	}

	bool ConsumeArrivalFrame() noexcept
	{
		const bool arrived = g_arrivalFrame.exchange(false, std::memory_order_acq_rel);
		if (arrived) {
			g_snapMotionVectorsNextShift.store(true, std::memory_order_release);
		}
		return arrived;
	}
}
