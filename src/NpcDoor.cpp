#include "NpcDoor.h"
#include "NpcWalk.h"

#include "Config.h"
#include "DoorGeometry.h"
#include "Hooks.h"
#include "LoadingFlowBridge.h"
#include "NativeRenderLite.h"
#include "RemoteCellLite.h"
#include "Scanner.h"
#include "SeamlessTravel.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <Windows.h>

#include <array>
#include <cmath>
#include <mutex>
#include <string_view>
#include <utility>

namespace logger = SKSE::log;

namespace Portal::NpcDoor
{
	namespace
	{
		using namespace NpcWalk;
		using Ref = RE::TESObjectREFR;
		using Cell = RE::TESObjectCELL;
		using Vec = RE::NiPoint3;
		using Mapping = DoorGeometry::DoorPairMapping;
		using Activate = bool (*)(RE::TESBoundObject*, Ref*, Ref*, std::uint8_t, RE::TESBoundObject*, std::int32_t);
		// CommonLibNG src/RE/T/TESObjectREFR.cpp::MoveTo_Impl. Empty handle selects
		// explicit position and rotation, as in TESObjectREFR::SetPosition.
		using Move = void (*)(Ref*, const RE::ObjectRefHandle&, Cell*, RE::TESWorldSpace*, const Vec&, const Vec&);

		Move          moveActor{};
		Activate      previous{};
		std::uint32_t updateThread{};
		bool          attempted{}, accepting{};
		AutoClose     lease{};
		std::uint32_t sequence{};
		std::mutex    dispatchLock;
		Dispatch      dispatch{};

		struct Trace
		{
			std::uint32_t main{}, worker{}, posted{}, object{}, player{}, lastActor{}, lastDoor{};
		} trace{};
		std::uint32_t bypassed{}, lastActor{}, lastDoor{};
		const char*   lastReason{};

		struct Trip
		{
			RE::ActorHandle     actor{};
			RE::ObjectRefHandle used{};
			Pair                pair{};
			RE::FormID          actorID{}, baseID{};
			std::uint32_t       serial{};
			std::int32_t        count{};
			std::uint8_t        flags{};
			bool                reverse{}, started{}, wroteSpeed{}, opened{};
			float               waiting{};
			float               originalSpeed{};
			Walk                walk{};
			Point               marker{};
			SupportProbe        probe{};

			[[nodiscard]] auto From() const noexcept { return reverse ? pair.remote : pair.host; }
			[[nodiscard]] auto To() const noexcept { return reverse ? pair.host : pair.remote; }
			[[nodiscard]] auto Door() const noexcept { return reverse ? pair.linked : pair.door; }
		};

		// Bound memory and per-update work even during a schedule change. Only
		// handle generations and scalar state survive a tick.
		std::array<Trip, 6>                  trips{};
		std::array<Trip, Dispatch::capacity> prepared{};

		bool Usable(Ref* ref)
		{
			if (!ref || ref->IsDisabled() || ref->IsDeleted() || ref->IsLocked() ||
			    ref->IsActivationBlocked() || !ref->Get3D(false)) return false;
			auto* base = ref->GetBaseObject();
			auto* door = base ? base->As<RE::TESObjectDOOR>() : nullptr;
			return door && !door->IsMarker() && door->HasWorldModel() &&
			       !door->flags.any(RE::TESObjectDOOR::Flag::kAutomatic, RE::TESObjectDOOR::Flag::kHidden);
		}

		bool Mobile(RE::Actor* actor)
		{
			if (!actor || actor->IsPlayerRef() || actor->IsDeleted() || actor->IsDisabled() ||
			    !actor->Get3D(false) || !actor->IsAIEnabled() || actor->IsDead() || actor->IsInCombat() ||
			    actor->IsInKillMove() || actor->IsInRagdollState() || actor->IsOnMount() ||
			    actor->GetCurrentScene() || !actor->GetCharController()) return false;
			const auto* high = actor->GetHighProcess();
			const auto* state = actor->AsActorState();
			return high && high->fadeState == RE::HighProcessData::FADE_STATE::kNormal &&
			       state->GetSitSleepState() == RE::SIT_SLEEP_STATE::kNormal &&
			       state->GetKnockState() == RE::KNOCK_STATE_ENUM::kNormal &&
			       !state->IsBleedingOut() && !state->IsUnconscious() && !state->IsSwimming() && !state->IsFlying();
		}

		auto Teleport(Ref* ref)
		{
			auto* tp = ref ? ref->extraList.GetByType<RE::ExtraTeleport>() : nullptr;
			return tp ? tp->teleportData : nullptr;
		}

		// Resolves the exact attached TESObjectCELL* at `pos` for either an interior cell,
		// the player's live exterior grid, or the held exterior preview block (handles
		// doors straddling a 4096-unit exterior grid border cleanly).
		Cell* AttachedCellAt(Cell* side, const Vec& pos)
		{
			if (!side || !side->IsAttached() || !std::isfinite(pos.x) ||
			    !std::isfinite(pos.y) || !std::isfinite(pos.z)) return nullptr;
			if (side->IsInteriorCell()) return side;
			auto* ws = side->GetRuntimeData().worldSpace;
			if (!ws) return nullptr;
			const double gxD = std::floor(static_cast<double>(pos.x) / 4096.0);
			const double gyD = std::floor(static_cast<double>(pos.y) / 4096.0);
			if (gxD < -32000.0 || gxD > 32000.0 || gyD < -32000.0 || gyD > 32000.0) return nullptr;
			const auto gx = static_cast<std::int16_t>(gxD);
			const auto gy = static_cast<std::int16_t>(gyD);
			if (const auto* xy = side->GetCoordinates(); xy && xy->cellX == gx && xy->cellY == gy) {
				return side;
			}
			if (RemoteCellLite::Holds(side)) {
				return RemoteCellLite::FindHeldExteriorCell(ws, gx, gy);
			}
			if (auto* tes = RE::TES::GetSingleton();
			    tes && !tes->interiorCell && tes->gridCells && tes->gridCells->cells &&
			    tes->gridCells->length > 0 && tes->gridCells->length <= 64) {
				const std::uint32_t total = tes->gridCells->length * tes->gridCells->length;
				for (std::uint32_t i = 0; i < total; ++i) {
					auto* c = tes->gridCells->cells[i];
					if (!c || !c->IsAttached() || c->IsInteriorCell() || c->GetRuntimeData().worldSpace != ws) continue;
					if (const auto* xy = c->GetCoordinates(); xy && xy->cellX == gx && xy->cellY == gy) {
						return c;
					}
				}
			}
			return nullptr;
		}

		bool InCell(Cell* cell, const Vec& pos)
		{
			return AttachedCellAt(cell, pos) != nullptr;
		}

		bool OnSide(Ref* ref, Cell* cell)
		{
			if (!ref || !cell) return false;
			if (cell->IsInteriorCell()) return ref->GetParentCell() == cell;
			// Persistent exterior doors and actors in a multi-cell exterior block share worldSpace.
			return ref->GetWorldspace() == cell->GetRuntimeData().worldSpace;
		}

		DirectionPolicy CurrentPolicy(RE::PlayerCharacter* player)
		{
			auto* host = player ? player->GetParentCell() : nullptr;
			auto* held = RemoteCellLite::HeldCell();
			auto* hostWorld = host ? host->GetbhkWorld() : nullptr;
			auto* remoteWorld = held ? held->GetbhkWorld() : nullptr;
			const bool hostOk = host && host->IsAttached() &&
				(host->IsInteriorCell() || (player->GetWorldspace() && player->GetWorldspace() == host->GetRuntimeData().worldSpace));
			const bool remoteOk = held && held->IsAttached();
			return DirectionPolicy{
				.holdingCityGate = RemoteCellLite::HoldingCityGate(),
				.hostAttached = hostOk,
				.hostCollision = hostWorld && hostWorld->toggleCollision,
				.remoteAttached = remoteOk,
				.remoteIsExterior = RemoteCellLite::HeldIsExterior(),
				.remoteInteriorCell = held && held->IsInteriorCell(),
				.remoteCollision = remoteWorld && remoteWorld->toggleCollision,
				.merged = RemoteCellLite::IsMerged(),
				.previewPhysicsEnabled = Config::Get().previewPhysics,
				.remotePhysicsActive = remoteOk && RemoteCellLite::IsPreviewPhysicsActive(held)
			};
		}

		bool DestinationReady(RE::PlayerCharacter* player, bool incoming)
		{
			return CurrentPolicy(player).Allows(incoming);
		}

		bool Available(RE::PlayerCharacter* player)
		{
			const auto cfg = Config::Get();
			constexpr auto busy = kLF_State_SuppressArmed | kLF_State_MenuSuppressed | kLF_State_HoldActive |
			                      kLF_State_PresentSuppressed | kLF_State_PocketActive;
			constexpr auto required = kLF_State_PluginEnabled | kLF_State_Ready;
			const auto flags = Bridge::GetStateFlags();
			if (!player || player->IsDead() || !cfg.enabled || !cfg.npcDoorTravel || !cfg.intentPreAttach ||
			    !cfg.enableLiveDoorway || !cfg.nativeClipMask || !cfg.showMergedActors || !NativeRenderLite::Ready() ||
			    SeamlessTravel::HasPendingTrip() || RemoteCellLite::HasHandedDestination() ||
			    !RemoteCellLite::IsReady() || DoorGeometry::IsClosing() ||
			    (flags & (busy | required)) != required) {
				return false;
			}
			const auto policy = CurrentPolicy(player);
			return policy.Allows(true) || policy.Allows(false);
		}

		Pair Resolve(RE::PlayerCharacter* player, Ref* used, const char** rejection = nullptr)
		{
			const auto reject = [&](const char* why) -> Pair {
				if (rejection) *rejection = why;
				return {};
			};
			if (!player) return {};
			auto* host = player->GetParentCell();
			auto* remote = RemoteCellLite::HeldCell();
			auto* tp = Teleport(used);
			if (!host || !remote || !tp) return reject("noLink");
			if (!Usable(used)) return reject("sourceState");
			auto peer = tp->linkedDoor.get();
			auto* reverse = Teleport(peer.get());
			if (!reverse || reverse->linkedDoor.get().get() != used) return reject("notReciprocal");
			if (!Usable(peer.get())) return reject("peerState");
			const auto held = RemoteCellLite::HeldDoor();
			const bool incoming = OnSide(used, remote) && OnSide(peer.get(), host);
			const bool outgoing = OnSide(used, host) && OnSide(peer.get(), remote);
			if (incoming == outgoing) return reject("spaces");
			auto* front = incoming ? peer.get() : used;
			auto* back = incoming ? used : peer.get();
			if (!InCell(host, incoming ? tp->position : reverse->position)) return reject("hostLanding");
			if (!InCell(remote, incoming ? reverse->position : tp->position)) return reject("remoteLanding");
			const float maxViewDist = host->IsInteriorCell() ? 1000.f : 600.f;
			if (!(front->GetPosition().GetSquaredDistance(player->GetPosition()) <= maxViewDist * maxViewDist))
				return reject("viewDistance");
			const auto* m = DoorGeometry::ActiveMapping();
			if (!DoorGeometry::IsFullyClosed() && (!m || !m->valid || !RemoteCellLite::IsMerged()))
				return reject("notMerged");
			const Pair pair{ host->GetFormID(), remote->GetFormID(), front->GetFormID(), back->GetFormID() };
			const DoorMatch current{ held, m ? m->sourceDoorID : 0u, m ? m->linkedDoorID : 0u,
			                         RemoteCellLite::HoldingCityGate() };
			return current.Allows(pair) ? pair : reject("otherDoor");
		}

		bool Claim(RE::TESBoundObject* base, Ref* used, RE::Actor* actor, std::uint8_t flags, std::int32_t count)
		{
			const auto empty = std::ranges::find(trips, 0u, &Trip::actorID);
			if (std::ranges::find(trips, actor->GetFormID(), &Trip::actorID) != trips.end()) return false;
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* ui = RE::UI::GetSingleton();
			// Keep rejection diagnostics out of the activation stack.
			const auto skip = [&](const char* reason) {
				++bypassed;
				lastActor = actor->GetFormID();
				lastDoor = used->GetFormID();
				lastReason = reason;
				return false;
			};
			if (!base || !ui || ui->GameIsPaused() || !Available(player) || used->GetBaseObject() != base)
				return false;
			const char* why = "invalid";
			const auto pair = Resolve(player, used, &why);
			if (!pair.Valid()) return skip(why);
			if (empty == trips.end()) return skip("capacity");
			if (!Mobile(actor) || actor->IsInMidair()) return skip("actor");
			if (!(actor->GetPosition().GetSquaredDistance(used->GetPosition()) <= 216.f * 216.f)) return skip("distance");
			const bool incoming = used->GetFormID() == pair.linked;
			if (!DestinationReady(player, incoming)) return skip("previewPhysics");
			auto* from = incoming ? RemoteCellLite::HeldCell() : player->GetParentCell();
			if (!OnSide(actor, from) || !InCell(from, actor->GetPosition()) ||
			    !pair.Matches(from->GetFormID(), used->GetFormID(), incoming ? pair.door : pair.linked)) return skip("side");
			auto a = actor->GetHandle();
			auto d = used->GetHandle();
			if (!a || !d) return skip("handles");
			*empty = { a, d, pair, actor->GetFormID(), base->GetFormID(), ++sequence, count, flags, incoming };
			return true;
		}

		bool Intercept(RE::TESBoundObject* base, Ref* door, Ref* activator, std::uint8_t flags,
		               RE::TESBoundObject* object, std::int32_t count)
		{
			// Only numeric identity crosses threads. No game calls or logging under
			// the lock. Pass the full original arguments on a miss or stale ticket.
			if (base && door && activator) {
				const bool main = ::GetCurrentThreadId() == updateThread;
				const bool player = activator->IsPlayerRef();
				const Dispatch::Key key{ activator->GetFormID(), door->GetFormID(), base->GetFormID() };
				{
					std::scoped_lock guard(dispatchLock);
					if (player) ++trace.player;
					else {
						if (main) ++trace.main;
						else ++trace.worker;
						if (object) ++trace.object;
						trace.lastActor = key.actor;
						trace.lastDoor = key.door;
						if (!object && dispatch.Post(key, flags, count, ::GetTickCount64())) {
							++trace.posted;
							return true;
						}
					}
				}
				if (main && !player && !object) {
					for (const auto& t : trips) {
						if (t.actorID && t.actorID == key.actor && t.Door() == key.door &&
						    t.actor.get().get() == activator && t.used.get().get() == door) return true;
					}
					if (accepting) {
						if (auto* actor = activator->As<RE::Actor>(); actor && Claim(base, door, actor, flags, count))
							return true;
					}
				}
			}
			return previous(base, door, activator, flags, object, count);
		}

		void Install()
		{
			attempted = true;
			if (REL::Module::get().version() != REL::Version{ 1, 5, 97, 0 }) {
				logger::warn("[NpcDoor] bypass reason=runtime");
				return;
			}
			// Same SE entry and ABI as LoadingFlow::InstallVtableHooks. Require
			// the live host itself, not a guessed original or another mod's stub.
			REL::Relocation<std::uintptr_t> table{ RE::VTABLE_TESObjectDOOR[0] };
			REL::Relocation<Move>           move{ RE::Offset::TESObjectREFR::MoveTo };
			constexpr std::size_t           index = 0x37;
			auto**                          slot = reinterpret_cast<void**>(table.address()) + index;
			void*                           current = *slot;
			const auto                      module = ::GetModuleHandleW(L"LoadingFlow.dll");
			MEMORY_BASIC_INFORMATION        page{};
			if (!module || !current || !::VirtualQuery(current, &page, sizeof(page)) ||
			    page.AllocationBase != module || page.Type != MEM_IMAGE || page.State != MEM_COMMIT ||
			    (page.Protect & PAGE_GUARD) ||
			    !(page.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) ||
			    !Hooks::InGameText(move.address())) {
				logger::warn("[NpcDoor] bypass reason=hostSlotOrMove owner={}",
					Hooks::ModuleOf(reinterpret_cast<std::uintptr_t>(current)));
				return;
			}
			DWORD protect{};
			if (!::VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &protect)) {
				logger::warn("[NpcDoor] bypass reason=slotProtection");
				return;
			}
			updateThread = ::GetCurrentThreadId();
			moveActor = move.get();
			previous = reinterpret_cast<Activate>(current);
			const auto before = ::InterlockedCompareExchangePointer(slot, reinterpret_cast<void*>(&Intercept), current);
			DWORD ignored{};
			if (!::VirtualProtect(slot, sizeof(void*), protect, &ignored))
				logger::error("[NpcDoor] could not restore slot protection");
			if (before != current) {
				previous = nullptr;
				logger::warn("[NpcDoor] bypass reason=chainChanged");
				return;
			}
			logger::info("[NpcDoor] installed host=LoadingFlow.dll slot=0x37 runtime=1.5.97 capacity={}", trips.size());
		}

		Point Project(const Mapping& m, Vec pos, bool onRemote, bool reverse)
		{
			if (onRemote) pos = m.previewToSource * pos;
			const auto& ap = m.aperture;
			const auto d = pos - ap.center;
			return { (reverse ? -1.f : 1.f) * (d.x * ap.inward.x + d.y * ap.inward.y),
			         d.x * ap.right.x + d.y * ap.right.y, d.z + ap.halfHeight };
		}

		Vec Place(const Mapping& m, Point p, bool onRemote, bool reverse)
		{
			const auto& ap = m.aperture;
			auto pos = ap.center + ap.inward * (reverse ? -p.depth : p.depth) + ap.right * p.side;
			pos.z += p.height - ap.halfHeight;
			return onRemote ? m.previewToSource.Invert() * pos : pos;
		}

		void RestoreSpeed(RE::Actor* actor, const Trip& t)
		{
			if (actor && t.wroteSpeed && actor->Get3D(false)) {
				float current{};
				if (actor->GetGraphVariableFloat("Speed", current) && std::abs(current - t.walk.path.speed) < .01f)
					actor->SetGraphVariableFloat("Speed", t.originalSpeed);
			}
		}

		void End(Trip& entry, const char* reason, bool fallback = false)
		{
			// Release ownership before any call capable of dispatching another event.
			const auto t = std::exchange(entry, Trip{});
			auto actor = t.actor.get();
			auto door = t.used.get();
			if (!actor || actor->GetFormID() != t.actorID) actor.reset();
			RestoreSpeed(actor.get(), t);
			bool replay = false;
			if (fallback && actor && door && door->GetFormID() == t.Door() && Usable(door.get()) &&
			    door->GetBaseObject()->GetFormID() == t.baseID && Mobile(actor.get())) {
				auto* from = RE::TESForm::LookupByID<Cell>(t.From());
				const bool here = OnSide(actor.get(), from) && InCell(from, actor->GetPosition()) &&
					actor->GetPosition().GetSquaredDistance(door->GetPosition()) <= 216.f * 216.f;
				const auto* tp = Teleport(door.get());
				auto peer = tp ? tp->linkedDoor.get() : RE::NiPointer<Ref>{};
				const auto* link = Teleport(peer.get());
				if (t.walk.CanReplay(here) && !SeamlessTravel::HasPendingTrip() && peer && link &&
				    peer->GetFormID() == (t.reverse ? t.pair.door : t.pair.linked) &&
				    link->linkedDoor.get().get() == door.get() && !peer->IsDeleted() && !peer->IsDisabled() &&
				    !peer->IsLocked() && !peer->IsActivationBlocked()) {
					replay = true;
					previous(door->GetBaseObject(), door.get(), actor.get(), t.flags, nullptr, t.count);
				}
			}
			if (Config::Get().verboseLog) {
				logger::info("[NpcDoor] finish id={} actor={:08X} reason={} sent={} replay={} speedGraph={} elapsed={:.3f}",
					t.serial, t.actorID, reason, t.walk.sent, replay, t.wroteSpeed, t.walk.elapsed);
			}
		}

		bool FreeSpot(const Trip& t, const Mapping& m, Cell* to, Point point)
		{
			auto* list = RE::ProcessLists::GetSingleton();
			if (!list) return false;
			for (const auto& other : trips) {
				if (&other != &t && other.actorID && other.started && other.To() == t.To() &&
				    NearLanding(point, other.walk.path.end)) return false;
			}
			bool clear = true;
			const auto overlaps = [&](Ref* ref) {
				return ref && ref->GetFormID() != t.actorID && !ref->IsDisabled() && !ref->IsDeleted() &&
				       OnSide(ref, to) && NearLanding(point, Project(m, ref->GetPosition(), !t.reverse, t.reverse));
			};
			if (overlaps(RE::PlayerCharacter::GetSingleton())) return false;
			list->ForEachHighActor([&](RE::Actor* other) {
				if (overlaps(other)) {
					clear = false;
					return RE::BSContainer::ForEachResult::kStop;
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			return clear;
		}

		// Query collision in native destination coordinates before moving anyone.
		std::optional<float> Ground(Cell* cell, Vec pos)
		{
			if (!InCell(cell, pos)) return {};
			auto* world = cell->GetbhkWorld();
			const float scale = RE::bhkWorld::GetWorldScale();
			if (!world || !std::isfinite(scale) || scale <= 0.f) return {};
			RE::bhkPickData pick{};
			pick.rayInput.from = RE::hkVector4(pos.x * scale, pos.y * scale, (pos.z + 32.f) * scale, 0.f);
			pick.rayInput.to = RE::hkVector4(pos.x * scale, pos.y * scale, (pos.z - 32.f) * scale, 0.f);
			pick.ray = RE::hkVector4(0.f, 0.f, -64.f * scale, 0.f);
			pick.rayInput.filterInfo = static_cast<std::uint32_t>(RE::COL_LAYER::kCharController);
			if (!world->PickObject(pick) || !pick.rayOutput.HasHit()) return {};
			const auto* hit = pick.rayOutput.rootCollidable;
			auto* ref = hit ? RE::TESHavokUtilities::FindCollidableRef(*hit) : nullptr;
			if (ref && (ref->As<RE::Actor>() || !ref->GetBaseObject() ||
			    ref->GetBaseObject()->Is(RE::FormType::Door))) return {};
			const float dz = 32.f - 64.f * pick.rayOutput.hitFraction;
			if (!FloorOK(dz, pick.rayOutput.normal.quad.m128_f32[2])) return {};
			return dz;
		}

		struct Arrival
		{
			RE::ActorHandle handle{};
			RE::FormID      actorID{}, cellID{};
			std::uint32_t   serial{};
			Vec             start{};
			Landing         landing{};
			SupportProbe    probe{};
		};
		std::array<Arrival, 12> arrivals{};

		void Observe(float dt)
		{
			for (auto& a : arrivals) {
				if (!a.actorID) continue;
				auto actor = a.handle.get();
				auto* cell = RE::TESForm::LookupByID<Cell>(a.cellID);
				auto* ctrl = actor ? actor->GetCharController() : nullptr;
				if (!ctrl || actor->GetFormID() != a.actorID || !OnSide(actor.get(), cell) ||
				    !InCell(cell, actor->GetPosition()) || actor->IsDead() || actor->IsDisabled() || actor->IsDeleted()) {
					if (Config::Get().verboseLog) {
						logger::info("[NpcDoor] settled id={} actor={:08X} result=lost", a.serial, a.actorID);
					}
					a = {};
					continue;
				}
				const bool support = ctrl->surfaceInfo.supportedState.get() == RE::hkpSurfaceInfo::SupportedState::kSupported;
				const bool onGround = ctrl->context.currentState == RE::hkpCharacterStateType::kOnGround;
				const auto state = a.landing.Sample(dt, support, onGround);
				if (state == Landing::State::checking) continue;
				if (Config::Get().verboseLog) {
					const auto pos = actor->GetPosition();
					logger::info("[NpcDoor] settled id={} actor={:08X} cell={:08X} result={} support={} ground={} merged={} drift={:.1f} z={:.1f}",
						a.serial, a.actorID, a.cellID, state == Landing::State::grounded ? "grounded" : "timeout",
						support, onGround, RemoteCellLite::IsMerged(), std::sqrt(pos.GetSquaredDistance(a.start)), pos.z);
				}
				a = {};
			}
		}

		void Update(Trip& t, RE::PlayerCharacter* player, float dt)
		{
			auto actor = t.actor.get();
			auto used = t.used.get();
			if (!actor || actor->GetFormID() != t.actorID || !Mobile(actor.get()) ||
			    !used || used->GetFormID() != t.Door() || Resolve(player, used.get()) != t.pair ||
			    used->GetBaseObject()->GetFormID() != t.baseID) return End(t, "invalid", !t.started);
			if (!DestinationReady(player, t.reverse)) return End(t, "inactiveDestination", !t.started);
			auto* host = player->GetParentCell();
			auto* remote = RemoteCellLite::HeldCell();
			auto* from = t.reverse ? remote : host;
			auto* to = t.reverse ? host : remote;
			auto* expected = t.walk.sent ? to : from;
			if (!OnSide(actor.get(), expected) || !InCell(expected, actor->GetPosition())) return End(t, "cell");
			if (!t.opened) {
				const bool closed = DoorGeometry::IsFullyClosed();
				const auto id = t.serial;
				const bool open = Scanner::OpenNpcDoor(t.pair.door, t.pair.linked);
				if (id != t.serial) return;
				if (closed && DoorGeometry::IsOpenOrOpening()) lease.Open();
				if (!open) return End(t, "door", true);
				t.opened = true;
			}
			if (!DestinationReady(player, t.reverse)) return End(t, "physicsStopped", !t.started);
			const auto* m = DoorGeometry::ActiveMapping();
			if (!m || !m->valid || m->sourceDoorID != t.pair.door || m->linkedDoorID != t.pair.linked ||
			    !DoorGeometry::IsOpenOrOpening() || !RemoteCellLite::IsMerged()) return End(t, "changed");
			const bool remoteSide = t.reverse != t.walk.sent;
			const Point actual = Project(*m, actor->GetPosition(), remoteSide, t.reverse);
			const auto* tp = Teleport(used.get());
			if (!tp) return End(t, "link");
			const Point landing = Project(*m, tp->position, !t.reverse, t.reverse);
			if (!t.started) {
				// AI can still move during the swing. Sample the departure point
				// when the leaf clears, never snap back to the activation position.
				t.waiting += std::max(0.f, dt);
				if (t.waiting > 4.f) return End(t, "openingTimeout", true);
				if (DoorGeometry::Fraction() < 0.85f) return;
				unsigned occupied{}, unsupported{};
				const auto spot = FindLanding(landing, m->aperture.halfWidth, [&](Point p) -> std::optional<float> {
					if (!FreeSpot(t, *m, to, p)) { ++occupied; return {}; }
					const auto floor = Ground(to, Place(*m, p, !t.reverse, t.reverse));
					if (!floor) { ++unsupported; return {}; }
					return p.height + *floor;
				});
				if (!spot) {
					if (Config::Get().verboseLog) {
						logger::info("[NpcDoor] noLanding id={} actor={:08X} reverse={} occupied={} unsupported={}",
							t.serial, t.actorID, t.reverse, occupied, unsupported);
					}
					return End(t, "noLanding", true);
				}
				t.marker = landing;
				const auto path = Path::Make(actual, *spot, m->aperture.halfWidth, actor->GetWalkSpeed());
				if (!path || !InCell(from, Place(*m, path->seam, t.reverse, t.reverse)) ||
				    !InCell(to, Place(*m, path->seam, !t.reverse, t.reverse))) {
					if (Config::Get().verboseLog) {
						logger::info("[NpcDoor] path rejected id={} from=({:.1f},{:.1f},{:.1f}) to=({:.1f},{:.1f},{:.1f}) width={:.1f}",
							t.serial, actual.depth, actual.side, actual.height, landing.depth, landing.side, landing.height, m->aperture.halfWidth);
					}
					return End(t, "path", true);
				}
				t.walk.path = *path;
				t.started = true;
				if (Config::Get().verboseLog) {
					logger::info("[NpcDoor] start id={} actor={:08X} door={:08X} from={:08X} to={:08X} reverse={} "
					             "depth={:.1f} side={:.1f} exit={:.1f} rise={:.1f} speed={:.1f} marker={:.1f} occupied={} floorMiss={}",
						t.serial, t.actorID, t.Door(), t.From(), t.To(), t.reverse, actual.depth, actual.side,
						spot->depth, spot->height - actual.height, path->speed, landing.depth, occupied, unsupported);
				}
			}
			if (!landing.Finite() || landing.Distance(t.marker) > 1.f) return End(t, "markerChanged");
			if (!t.walk.sent && t.walk.distance + .05f * t.walk.path.speed >= t.walk.path.approach &&
			    !FreeSpot(t, *m, to, t.walk.path.end)) return End(t, "landingTaken", true);
			const auto action = t.walk.Advance(dt, DoorGeometry::Fraction(), expected == to, actual);
			if (action == Action::stop) return End(t, "interrupted", t.walk.elapsed > 7.f);
			if (action == Action::wait) return;

			const auto& path = t.walk.path;
			const auto point = path.Sample(t.walk.distance);
			const bool nowRemote = t.reverse != t.walk.sent;
			const auto target = Place(*m, point, nowRemote, t.reverse);
			Cell* targetCell = AttachedCellAt(t.walk.sent ? to : from, target);
			if (!targetCell) return End(t, "bounds");

			const auto forward = t.walk.sent ?
				Place(*m, path.end, nowRemote, t.reverse) - Place(*m, path.seam, nowRemote, t.reverse) :
				Place(*m, path.seam, nowRemote, t.reverse) - Place(*m, path.start, nowRemote, t.reverse);
			const float yaw = std::atan2(forward.x, forward.y);
			if (!std::isfinite(yaw)) return End(t, "yaw");
			const auto serial = t.serial;
			if (action == Action::transfer) {
				// Do not call Activate, queue a player trip, reparent 3D or force a
				// fade. Ask the engine for a single transfer across the matched plane.
				const RE::ObjectRefHandle noTarget{};
				const Vec angle{ 0.f, 0.f, yaw };
				moveActor(actor.get(), noTarget, targetCell, targetCell->GetRuntimeData().worldSpace, target, angle);
				if (serial != t.serial) return;
				auto* reached = actor->GetParentCell();
				const bool matched = OnSide(actor.get(), to) && InCell(to, actor->GetPosition()) &&
				                     actor->GetPosition().GetSquaredDistance(target) < 32.f * 32.f;
				if (Config::Get().verboseLog) {
					logger::info("[NpcDoor] transfer id={} actor={:08X} expected={:08X} cell={:08X} matched={} reverse={} depth={:.2f} step={:.2f}",
						t.serial, t.actorID, targetCell->GetFormID(), reached ? reached->GetFormID() : 0u, matched,
						t.reverse, point.depth, point.Distance(actual));
				}
				if (!matched) return End(t, "unconfirmed");
			} else {
				actor->SetRotationZ(yaw);
				if (serial != t.serial) return;
				actor->SetPosition(target, true);
			}
			if (serial != t.serial) return;
			if (action == Action::finish) {
				if (!OnSide(actor.get(), to) || !InCell(to, actor->GetPosition()) ||
				    !(actor->GetPosition().GetSquaredDistance(target) <= 12.f * 12.f)) return End(t, "missedLanding");
				auto found = std::ranges::find(arrivals, 0u, &Arrival::actorID);
				if (found != arrivals.end())
					*found = { t.actor, t.actorID, t.To(), t.serial, actor->GetPosition() };
				if (Config::Get().verboseLog) {
					logger::info("[NpcDoor] landing id={} actor={:08X} reverse={} air={} merged={} observed={}",
						t.serial, t.actorID, t.reverse, actor->IsInMidair(), RemoteCellLite::IsMerged(), found != arrivals.end());
				}
				End(t, "placed");
				actor->EvaluatePackage(false, false);
				return;
			}
			// Drive the existing locomotion graph only while walking. Don't force
			// an idle, alter AI flags or touch bones. Restore only our own value.
			if (!actor->Get3D(false)) return End(t, "modelLost");
			if (!t.wroteSpeed) {
				float old{};
				if (actor->GetGraphVariableFloat("Speed", old) && std::isfinite(old)) {
					t.originalSpeed = old;
					t.wroteSpeed = actor->SetGraphVariableFloat("Speed", path.speed);
				}
			} else {
				actor->SetGraphVariableFloat("Speed", path.speed);
			}
		}

		// A real activation is still required. A passer-by never starts a trip.
		// R78: Publishes BOTH incoming (remote -> host) AND outgoing (host -> remote)
		// candidates whenever the destination side has verified live physics.
		void Prepare(RE::PlayerCharacter* player)
		{
			Dispatch next{};
			next.free = std::ranges::count(trips, 0u, &Trip::actorID);
			const auto* m = DoorGeometry::ActiveMapping();
			const auto frontID = m ? m->sourceDoorID : RemoteCellLite::HeldDoor();
			auto* host = player->GetParentCell();
			auto* remote = RemoteCellLite::HeldCell();
			auto* list = RE::ProcessLists::GetSingleton();
			if (!host || !remote || !list) {
				std::scoped_lock guard(dispatchLock);
				dispatch = {};
				return;
			}
			const auto policy = CurrentPolicy(player);
			const bool allowIn = policy.Allows(true);
			const bool allowOut = policy.Allows(false);
			for (const auto& t : trips) {
				if (!t.actorID) continue;
				prepared[next.size] = {};
				next.entries[next.size++] = { { t.actorID, t.Door(), t.baseID }, false, 0, 0, true };
			}
			const auto busy = next.size;
			const char* reason = "ok";
			auto* front = RE::TESForm::LookupByID<Ref>(frontID);
			const auto visible = Resolve(player, front, &reason);
			const unsigned count = visible.Valid() ? 1u : 0u;
			// R79: Hoist LookupByID outside ForEachHighActor to avoid O(N_actors) form-table locks per frame.
			Ref* const visibleDoorRef = count ? RE::TESForm::LookupByID<Ref>(visible.door) : nullptr;
			Ref* const visibleLinkedRef = count ? RE::TESForm::LookupByID<Ref>(visible.linked) : nullptr;
			std::uint32_t intent{}, fading{}, nearby{}, rejected{}, observed{};
			list->ForEachHighActor([&](RE::Actor* actor) {
				constexpr auto more = RE::BSContainer::ForEachResult::kContinue;
				if (next.size == next.capacity) return RE::BSContainer::ForEachResult::kStop;
				if (!actor || actor->IsPlayerRef() || actor->IsDeleted() || actor->IsDisabled()) return more;
				auto* high = actor->GetHighProcess();
				if (!high) return more;
				const bool onRemote = OnSide(actor, remote);
				const bool onHost = !onRemote && OnSide(actor, host);
				if ((onRemote && !allowIn) || (onHost && !allowOut) || (!onRemote && !onHost)) return more;
				const bool incoming = onRemote;
				auto* side = incoming ? remote : host;
				if (!InCell(side, actor->GetPosition())) return more;
				auto pending = high->lastExtDoorActivated ? high->lastExtDoorActivated.get() : RE::NiPointer<Ref>{};
				const auto consider = [&](const Pair& pair, Ref* preloadedDoor) {
					if (!pair.Valid() || next.size == next.capacity) return;
					const auto doorID = incoming ? pair.linked : pair.door;
					auto* used = (preloadedDoor && preloadedDoor->GetFormID() == doorID)
					                 ? preloadedDoor
					                 : RE::TESForm::LookupByID<Ref>(doorID);
					if (!used || !used->GetBaseObject() ||
					    !(actor->GetPosition().GetSquaredDistance(used->GetPosition()) <= 216.f * 216.f)) return;
					++nearby;
					intent += pending.get() == used;
					fading += high->fadeState == RE::HighProcessData::FADE_STATE::kTeleportOut;
					if (pending.get() == used || high->fadeState == RE::HighProcessData::FADE_STATE::kTeleportOut)
						observed = actor->GetFormID();
					if (!next.free || std::ranges::find(trips, actor->GetFormID(), &Trip::actorID) != trips.end()) return;
					if (!Mobile(actor) || actor->IsInMidair()) {
						if (Config::Get().verboseLog && pending.get() == used && observed != 0) {
							static std::uint32_t noted{};
							if (noted != observed) {
								logger::info("[NpcDoor] excluded actor={:08X} door={:08X} air={} fade={} scene={} combat={} controller={} ai={}",
									observed, used->GetFormID(), actor->IsInMidair(), high->fadeState.underlying(),
									actor->GetCurrentScene() != nullptr, actor->IsInCombat(), actor->GetCharController() != nullptr, actor->IsAIEnabled());
								noted = observed;
							}
						}
						++rejected;
						return;
					}
					const auto a = actor->GetHandle();
					const auto d = used->GetHandle();
					if (!a || !d) return;
					const auto base = used->GetBaseObject()->GetFormID();
					prepared[next.size] = { a, d, pair, actor->GetFormID(), base, 0, 0, 0, incoming };
					next.entries[next.size++].key = { actor->GetFormID(), used->GetFormID(), base };
				};
				const auto knownDoor = incoming ? visible.linked : visible.door;
				const bool known = count && pending && pending->GetFormID() == knownDoor;
				if (count) consider(visible, incoming ? visibleLinkedRef : visibleDoorRef);
				if (pending && !known && !m && Teleport(pending.get()) &&
				    pending->GetPosition().GetSquaredDistance(actor->GetPosition()) <= 216.f * 216.f) {
					const auto alternate = Resolve(player, pending.get());
					const auto expectedPeer = incoming ? alternate.door : alternate.linked;
					if (alternate.Matches(side->GetFormID(), pending->GetFormID(), expectedPeer))
						consider(alternate, pending.get());
				}
				return more;
			});
			if (Config::Get().verboseLog) {
				const auto& first = visible;
				const std::array<std::uint32_t, 12> state{ frontID, first.door, first.linked, static_cast<std::uint32_t>(count),
					static_cast<std::uint32_t>(next.size - busy), nearby, rejected, intent, fading, observed,
					static_cast<std::uint32_t>(allowIn), static_cast<std::uint32_t>(allowOut) };
				static std::array<std::uint32_t, 12> last{};
				static const char* lastStatus{};
				if (state != last || lastStatus != reason) {
					logger::info("[NpcDoor] watch held={:08X} front={:08X} back={:08X} pair={} in={} out={} eligible={} "
					             "intent={} fading={} nearby={} rejected={} observed={:08X}",
						RemoteCellLite::HeldDoor(), first.door, first.linked, count ? "ok" : reason,
						allowIn, allowOut, next.size - busy, intent, fading, nearby, rejected, observed);
					last = state;
					lastStatus = reason;
				}
			}
			next.deadline = ::GetTickCount64() + 120;
			std::scoped_lock guard(dispatchLock);
			dispatch = next;
		}

		void Receive(const Dispatch& batch, RE::PlayerCharacter* player, const char* cancel = nullptr, bool fallback = false)
		{
			for (std::size_t n = 0; n < batch.size; ++n) {
				const auto& entry = batch.entries[n];
				auto t = prepared[n];
				if (!entry.posted || !t.actorID) continue;
				prepared[n] = {};
				t.serial = ++sequence;
				t.flags = entry.flags;
				t.count = entry.count;
				if (cancel) {
					End(t, cancel, fallback);
					continue;
				}
				const auto actor = t.actor.get();
				const auto used = t.used.get();
				const auto empty = std::ranges::find(trips, 0u, &Trip::actorID);
				if (std::ranges::find(trips, t.actorID, &Trip::actorID) != trips.end()) {
					End(t, "duplicate");
				} else if (!DestinationReady(player, t.reverse) || !actor || !used || !Mobile(actor.get()) ||
				    actor->IsInMidair() || actor->GetFormID() != entry.key.actor ||
				    used->GetFormID() != entry.key.door || Resolve(player, used.get()) != t.pair ||
				    used->GetBaseObject()->GetFormID() != entry.key.base ||
				    !OnSide(actor.get(), t.reverse ? RemoteCellLite::HeldCell() : player->GetParentCell()) ||
				    !(actor->GetPosition().GetSquaredDistance(used->GetPosition()) <= 216.f * 216.f)) {
					End(t, "dispatchInvalid", true);
				} else if (empty == trips.end()) {
					End(t, "capacity", true);
				} else {
					*empty = t;
				}
			}
		}

		bool Occupied(RE::PlayerCharacter* player, const Mapping& m)
		{
			const auto inDoorway = [&](Ref* actor, bool remote) {
				const auto p = Project(m, actor->GetPosition(), remote, false);
				return BlocksLeaf(p, m.aperture.halfWidth, m.aperture.halfDepth, remote);
			};
			if (Active() || inDoorway(player, false)) return true;
			bool found = false;
			if (auto* list = RE::ProcessLists::GetSingleton()) {
				list->ForEachHighActor([&](RE::Actor* actor) {
					if (actor && !actor->IsDead() && !actor->IsDisabled() &&
					    ((OnSide(actor, player->GetParentCell()) && inDoorway(actor, false)) ||
					     (OnSide(actor, RemoteCellLite::HeldCell()) && inDoorway(actor, true)))) {
						found = true;
						return RE::BSContainer::ForEachResult::kStop;
					}
					return RE::BSContainer::ForEachResult::kContinue;
				});
			}
			return found;
		}
	}

	// Recheck the individual character's support after a warp using the
	// existing unpaused end-of-frame callback (right after StepAtEndOfFrame).
	void CheckLandingSupport()
	{
		if (!previous || ::GetCurrentThreadId() != updateThread ||
		    !RemoteCellLite::IsReady() || !RemoteCellLite::IsMerged() || !Config::Get().npcDoorTravel) return;
		auto* ui = RE::UI::GetSingleton();
		if (!ui || ui->GameIsPaused()) return;
		const auto refresh = [](const auto& handle, RE::FormID actorID, RE::FormID cellID,
		                        std::uint32_t serial, SupportProbe& probe, const char* phase) {
			auto actor = handle.get();
			if (!actor || actor->GetFormID() != actorID || !Mobile(actor.get())) return;
			auto* cell = RE::TESForm::LookupByID<Cell>(cellID);
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!cell || !player || !OnSide(actor.get(), cell) || !InCell(cell, actor->GetPosition())) return;
			const bool isHost = (cell == player->GetParentCell());
			const bool isLiveRemote = !isHost && RemoteCellLite::IsPreviewPhysicsActive(cell);
			if (!isHost && !isLiveRemote) return;
			auto* world = cell->GetbhkWorld();
			if (!world) return;
			auto* ctrl = actor->GetCharController();
			if (!ctrl) return;
			const bool beforeSupport =
				ctrl->surfaceInfo.supportedState.get() == RE::hkpSurfaceInfo::SupportedState::kSupported;
			const bool beforeGround = ctrl->context.currentState == RE::hkpCharacterStateType::kOnGround;
			const bool check = ctrl->context.currentState == RE::hkpCharacterStateType::kInAir || !beforeSupport;
			const bool sample = probe.Take(check);
			const bool beforeAir = sample && actor->IsInMidair();
			const bool collision = world->toggleCollision;
			if (check) {
				ctrl->CheckSupportImpl();
			}
			if (sample && Config::Get().verboseLog) {
				if (actor->GetCharController() != ctrl) {
					logger::info("[NpcDoor] supportProbe id={} actor={:08X} cell={:08X} phase={} result=controllerChanged",
						serial, actorID, cellID, phase);
					return;
				}
				const bool afterSupport =
					ctrl->surfaceInfo.supportedState.get() == RE::hkpSurfaceInfo::SupportedState::kSupported;
				const bool afterGround = ctrl->context.currentState == RE::hkpCharacterStateType::kOnGround;
				const bool afterAir = actor->IsInMidair();
				logger::info("[NpcDoor] supportProbe id={} actor={:08X} cell={:08X} host={} liveRemote={} "
				             "collision={} check={} before={}/{}/{} after={}/{}/{} phase={} z={:.1f}",
					serial, actorID, cellID, isHost, isLiveRemote, collision, check,
					beforeSupport, beforeGround, beforeAir, afterSupport, afterGround, afterAir, phase, actor->GetPosition().z);
			}
		};
		for (auto& t : trips)
			if (t.actorID && t.walk.sent) refresh(t.actor, t.actorID, t.To(), t.serial, t.probe, "crossing");
		for (auto& a : arrivals)
			if (a.actorID && a.landing.seconds < .3f)
				refresh(a.handle, a.actorID, a.cellID, a.serial, a.probe, "landing");
	}

	bool WantsDoor(RE::PlayerCharacter* player, RE::TESObjectREFR* door, float distance, float detach)
	{
		if (!previous || !player || !door || ::GetCurrentThreadId() != updateThread || !Usable(door) ||
		    !OnSide(door, player->GetParentCell()) || !Teleport(door)) return false;
		auto* list = RE::ProcessLists::GetSingleton();
		if (!list) return false;
		bool found = false;
		list->ForEachHighActor([&](RE::Actor* actor) {
			constexpr auto more = RE::BSContainer::ForEachResult::kContinue;
			if (!actor || actor->IsPlayerRef() || !OnSide(actor, player->GetParentCell())) return more;
			const auto d = door->GetPosition() - actor->GetPosition();
			const auto dist = std::hypot(d.x, d.y);
			if (!(dist <= 420.f && std::abs(d.z) < 96.f)) return more;
			auto* high = actor->GetHighProcess();
			if (!high || !Mobile(actor) || actor->IsInMidair()) return more;
			const auto yaw = actor->GetAngleZ();
			const float facing = (d.x * std::sin(yaw) + d.y * std::cos(yaw)) / std::max(1.f, dist);
			const auto pending = high->lastExtDoorActivated.get();
			found = MayWarm(distance, dist, facing, pending.get() == door, actor->IsMoving() && !pending, detach);
			return found ? RE::BSContainer::ForEachResult::kStop : more;
		});
		return found;
	}

	bool Active() noexcept
	{
		return std::ranges::any_of(trips, [](const Trip& t) { return t.actorID != 0; });
	}

	bool PlayerUse() noexcept
	{
		const bool take = lease.owned;
		lease = {};
		return take || Active();
	}

	bool MayCross(float depth, float threshold) noexcept { return lease.MayCross(depth, threshold); }

	void Reset(const char* reason)
	{
		accepting = false;
		Dispatch batch{};
		{
			std::scoped_lock guard(dispatchLock);
			batch = std::exchange(dispatch, Dispatch{});
		}
		lease = {};
		bypassed = 0;
		const std::string_view cause{ reason };
		if (cause != "unavailable" && cause != "distance") {
			arrivals = {};
		}
		const bool fallback = cause == "otherDoor" || cause == "distance" || cause == "unavailable";
		Receive(batch, nullptr, reason, fallback);
		for (auto& t : trips) {
			if (!t.actorID) continue;
			// A completed reverse handoff belongs to the player's live cell
			// even if the scanner retires the remote preview on this frame.
			if (cause == "distance" && t.walk.sent && t.reverse) {
				auto actor = t.actor.get();
				auto* player = RE::PlayerCharacter::GetSingleton();
				auto* host = player ? player->GetParentCell() : nullptr;
				if (actor && host && host->GetFormID() == t.To() && actor->GetFormID() == t.actorID &&
				    Mobile(actor.get()) && OnSide(actor.get(), host) && InCell(host, actor->GetPosition())) {
					End(t, "releasedHost");
					actor->EvaluatePackage(false, false);
					continue;
				}
			}
			End(t, reason, fallback && !t.started);
		}
	}

	void Tick(RE::PlayerCharacter* player, float dt, bool blocked)
	{
		accepting = false;
		const auto cfg = Config::Get();
		if (!attempted && cfg.npcDoorTravel) Install();
		if (!previous || ::GetCurrentThreadId() != updateThread) return;
		Observe(dt);
		Trace events{};
		Dispatch batch{};
		{
			std::scoped_lock guard(dispatchLock);
			events = std::exchange(trace, Trace{});
			batch = dispatch.Drain();
		}
		const bool ready = !blocked && Available(player);
		if (cfg.verboseLog && (events.main || events.worker || events.player)) {
			logger::info("[NpcDoor] calls main={} worker={} object={} player={} posted={} lastActor={:08X} lastDoor={:08X} ready={} held={:08X}",
				events.main, events.worker, events.object, events.player, events.posted, events.lastActor, events.lastDoor,
				ready, RemoteCellLite::HeldDoor());
		}
		if (!ready) {
			Receive(batch, nullptr, "unavailable", true);
			if (Active() || lease.owned || batch.size) {
				const bool owned = lease.owned;
				Reset("unavailable");
				if (owned && DoorGeometry::IsOpenOrOpening() && !SeamlessTravel::HasPendingTrip())
					DoorGeometry::BeginClose(cfg.doorOpenDurationSec);
			}
			return;
		}
		if (bypassed) {
			if (cfg.verboseLog) {
				logger::info("[NpcDoor] pass count={} lastActor={:08X} door={:08X} reason={}",
					bypassed, lastActor, lastDoor, lastReason);
			}
			bypassed = 0;
		}
		if (batch.deadline && ::GetTickCount64() > batch.deadline)
			Receive(batch, nullptr, "dispatchExpired", true);
		else
			Receive(batch, player);
		for (auto& t : trips) {
			if (t.actorID) Update(t, player, dt);
		}
		if (lease.owned) {
			const auto* mapping = DoorGeometry::ActiveMapping();
			if (!mapping || !DoorGeometry::IsOpenOrOpening()) lease = {};
			else if (lease.CloseDue(dt, Occupied(player, *mapping))) {
				if (cfg.verboseLog) {
					logger::info("[NpcDoor] close door={:08X}", mapping->sourceDoorID);
				}
				DoorGeometry::BeginClose(cfg.doorOpenDurationSec);
			}
		}
		accepting = Available(player);
		if (accepting) Prepare(player);
		else {
			std::scoped_lock guard(dispatchLock);
			dispatch = {};
		}
	}
}
