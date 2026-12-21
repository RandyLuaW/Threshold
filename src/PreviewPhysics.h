#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace Portal::PreviewPhysics
{
	// Structural check for double-leaf doors whose native NiControllerManager must
	// stay active (so NPCs traversing the open doorway can drive native sequences)
	// while the leaf writer stays frozen to hold the open pose.
	[[nodiscard]] constexpr bool KeepDoubleLeafManager(
		std::size_t leaves, std::size_t controllers, unsigned managers, unsigned writers) noexcept
	{
		return leaves == 2 && controllers == 2 && managers == 1 && writers == 1;
	}

	// Targeted compatibility workaround: let LoadingFlow handle entry to Arcadia's
	// Cauldron when AssetDoctor.dll is present.
	struct Compatibility
	{
		static constexpr std::uint32_t arcadiaShop = 0x000165B6;
		bool skipShop, assetDoctor;

		[[nodiscard]] constexpr bool SkipShop(bool fromInterior, std::uint32_t dest) const noexcept
		{
			return skipShop && assetDoctor && !fromInterior && dest == arcadiaShop;
		}
	};

	// Interior rooms step directly during unmerged pre-attach and via RoomPreview
	// while merged. Exterior grids step via ExteriorPreview (both warm and cold).
	struct Space
	{
		bool exterior;
		bool interiorCell;

		[[nodiscard]] constexpr bool CanPromote() const noexcept { return !exterior && interiorCell; }
		[[nodiscard]] constexpr bool CanStep(bool merged) const noexcept { return CanPromote() && !merged; }
	};

	struct LoosePosition
	{
		float x{}, y{}, z{};
		bool valid{};

		[[nodiscard]] bool Finite() const noexcept
		{
			return valid && std::isfinite(x) && std::isfinite(y) && std::isfinite(z);
		}
	};

	struct LooseTrack
	{
		std::uint32_t ref{}, base{};
		LoosePosition data{}, model{};

		// A negative distance marks a new or missing baseline. Compare the
		// two channels separately, including after a host detach/reload.
		static float Travel(LoosePosition& prior, LoosePosition now) noexcept
		{
			if (!now.Finite()) { prior = {}; return -1.f; }
			const auto last = prior;
			prior = now;
			if (!last.Finite()) return -1.f;
			const float d = std::hypot(now.x - last.x, now.y - last.y, now.z - last.z);
			return std::isfinite(d) ? d : -1.f;
		}
	};

	// Unified stepping state machine for both interior RoomPreview and exterior ExteriorPreview.
	struct InnStep
	{
		struct Worlds
		{
			std::uintptr_t room{}, host{};
			float roomEnd{}, hostEnd{};

			[[nodiscard]] bool Valid() const noexcept
			{
				return room && host && room != host && std::isfinite(roomEnd) && std::isfinite(hostEnd);
			}
		};

		// Dynamic exterior cell bounds computed from the live g_heldCells vector
		// (works for 9-cell warm grids, 12-cell cold directional grids, and map edges
		// across any worldspace).
		struct GridBounds
		{
			std::int32_t minX{}, maxX{}, minY{}, maxY{};
			bool valid{};

			void Include(std::int32_t cx, std::int32_t cy) noexcept
			{
				if (!valid) {
					minX = maxX = cx;
					minY = maxY = cy;
					valid = true;
					return;
				}
				if (cx < minX) minX = cx;
				if (cx > maxX) maxX = cx;
				if (cy < minY) minY = cy;
				if (cy > maxY) maxY = cy;
			}

			[[nodiscard]] bool Contains(float x, float y, std::int32_t padCells = 0) const noexcept
			{
				if (!valid || !std::isfinite(x) || !std::isfinite(y)) return false;
				const float x0 = static_cast<float>(minX - padCells) * 4096.f;
				const float x1 = static_cast<float>(maxX + 1 + padCells) * 4096.f;
				const float y0 = static_cast<float>(minY - padCells) * 4096.f;
				const float y1 = static_cast<float>(maxY + 1 + padCells) * 4096.f;
				return x >= x0 && x < x1 && y >= y0 && y < y1;
			}

			[[nodiscard]] bool InsideGrid(float x, float y) const noexcept { return Contains(x, y, 0); }
			[[nodiscard]] bool InsideExpanded(float x, float y) const noexcept { return Contains(x, y, 1); }
			[[nodiscard]] bool InsideBroad(float x, float y) const noexcept { return Contains(x, y, 2); }
		};

		// Multi-door same-destination route validation: an opened live doorway does NOT
		// need to be the original door that triggered pre-attach (e.g. Bannered Mare
		// pre-attached via back door 0x0005D6A5, then opened via front door 0x00016072
		// onto the same Whiterun (6,-2) exterior grid; or multi-entrance interiors).
		struct MergedDoorRoute
		{
			bool          baseRoute{};
			bool          mappingValid{};
			std::uint32_t mappingDoor{};
			std::uint32_t activeDoor{};
			std::uint32_t requestedDoor{}; // 0 during Step/Take, non-zero during Start(door)
			bool          doorInHost{};
			bool          peerMatches{};
			bool          targetInHeldSpace{};

			[[nodiscard]] constexpr bool Valid() const noexcept
			{
				return baseRoute && mappingValid && mappingDoor != 0u &&
				       mappingDoor == activeDoor &&
				       (requestedDoor == 0u || mappingDoor == requestedDoor) &&
				       doorInHost && peerMatches && targetInHeldSpace;
			}
		};

		[[nodiscard]] static constexpr bool CanRetargetHeldDoor(
			bool hasHeldCell, bool holdingCityGate, std::uint32_t currentDoor, std::uint32_t nextDoor) noexcept
		{
			return hasHeldCell && !holdingCityGate && nextDoor != 0u && currentDoor != nextDoor;
		}

		struct StreetBody
		{
			bool enabledStat{}, held{}, borrowed{}, fixedStatic{}, detached{};

			[[nodiscard]] constexpr bool CanAdd() const noexcept
			{
				return enabledStat && held && borrowed && fixedStatic && detached;
			}
			[[nodiscard]] static constexpr bool CanRemove(bool added, bool sameBody, bool sameWorld, bool stillPreview) noexcept
			{
				return added && sameBody && sameWorld && stillPreview;
			}
		};

		struct StreetSupport
		{
			unsigned checked{}, supported{}, unknown{}, low{}, high{};
			unsigned localMiss{}, remoteMiss{}, localVoid{};

			// Short local ray in game units (casts down from p.z + 24).
			// Verified fixed structural surfaces allow dz < 24 for steep stairs/steps
			// while rejecting hitFraction == 0 start-inside hits and keeping
			// unverified/terrain strictly <= 12.
			[[nodiscard]] static bool InRange(float dz, bool fixed = false) noexcept
			{
				return dz >= -32.f && (fixed ? dz < 24.f : dz <= 12.f);
			}
			[[nodiscard]] static bool Paved(bool structure, float normalZ, float dz) noexcept
			{
				return structure && normalZ >= .70f && normalZ <= 1.001f && InRange(dz);
			}
			[[nodiscard]] static bool Local(float dx, float dy, float dz) noexcept
			{
				return std::hypot(dx, dy) <= 1600.f && std::abs(dz) <= 450.f;
			}
			// When the center ray misses an edge, require two close contacts
			// on opposite sides of the foot. Never override a measured drop.
			[[nodiscard]] static float AcrossEdge(float center, float left, float right) noexcept
			{
				return !std::isfinite(center) && InRange(left) && InRange(right) && std::abs(left - right) <= 12.f ?
				           (left + right) * .5f : center;
			}
			void Add(float x, float y, float dz, bool local = false, bool fixed = false) noexcept
			{
				++checked;
				const bool badCoord = !std::isfinite(x) || !std::isfinite(y);
				const bool isVoid = !std::isfinite(dz) || badCoord;
				if (!InRange(dz, fixed) || badCoord) {
					if (local) {
						++localMiss;
						if (isVoid) ++localVoid;
					} else {
						++remoteMiss;
					}
				}
				if (isVoid) { ++unknown; return; }
				if (!InRange(dz, fixed)) {
					if (dz < 0.f) ++low;
					else ++high;
					return;
				}
				++supported;
			}
			// Universal Layer 1 world-floor admission:
			// - Empty rural/nighttime exterior grids (checked == 0) admit cleanly.
			// - Any true void (noHit / NaN) right outside the doorway blocks admission.
			// - Overall grid requires >=95% supported with <=2 total misses (so 1-2 city
			//   geometry quirks never deadlock 100 actors into frozen floating, while
			//   missing-floor failures like R64 46 misses / R73d SolitudeBaseMarket 20
			//   misses remain blocked). Small towns (>=8 actors) with 0 void misses
			//   tolerate 1 non-void quirk.
			[[nodiscard]] bool Ready() const noexcept
			{
				const unsigned totalMiss = localMiss + remoteMiss;
				if (localVoid) return false;
				if (!totalMiss) return true;
				if (totalMiss <= 2u && totalMiss * 20u <= checked) return true;
				return !unknown && totalMiss == 1u && checked >= 8u;
			}
			[[nodiscard]] static bool SafeHeight(float peak, float now) noexcept
			{
				return std::isfinite(peak) && std::isfinite(now) && peak - now < 48.f;
			}
			// Separate an actor positioned above a verified flat fixed floor (whether
			// already kInAir or still state=0 on a high prop/terrace/stair) from a
			// missing world floor. Terrain and unverified surfaces never qualify.
			[[nodiscard]] static bool PreAirSupported(bool structure, float normalZ, float dz, bool fixed) noexcept
			{
				return fixed && structure && normalZ >= .70f && normalZ <= 1.001f &&
				       std::isfinite(dz) && dz < -32.f && dz >= -320.f;
			}
			// A vertical needle ray can hit a steep stair bevel/curb on a verified
			// fixed STAT right at the actor's feet. Confirming the verified fixed
			// body is within [-32, 24) proves the floor mesh is present without
			// relaxing terrain or missing-floor rejection.
			[[nodiscard]] static bool VerifiedBevel(bool structure, bool fixed, float dz) noexcept
			{
				return structure && fixed && std::isfinite(dz) && InRange(dz, true);
			}
			// While walking down a staircase or ramp, resetting peak every 32
			// horizontal units for Havok-grounded actors prevents false drop stops
			// (< 48 drop per 32 horizontal), while falling (!grounded) or preAir
			// actors never reset peak early.
			[[nodiscard]] static bool ResetPeak(bool preAir, bool grounded, float dxy) noexcept
			{
				return !preAir && std::isfinite(dxy) && dxy > (grounded ? 32.f : 96.f);
			}
			[[nodiscard]] static bool SafeDrop(float peak, float now, bool preAir, float floorZ) noexcept
			{
				return preAir ? (std::isfinite(now) && std::isfinite(floorZ) && now >= floorZ - 16.f) : SafeHeight(peak, now);
			}
			// During active stepping, an actor walking off a real terrace/bridge ledge
			// drops >= 48 units toward a verified fixed STAT floor below. Require
			// non-preAir (cannot chain drops), horizontal travel off the edge (>= 4),
			// verified fixed STAT structure (never terrain/void), walkable normal
			// (>= 0.70), and safe non-lethal height (peak - floorZ <= 256).
			[[nodiscard]] static bool LedgeDropSupported(
				bool preAir, float dxy, bool structure, float normalZ,
				float dz, bool fixed, float peak, float now) noexcept
			{
				const float floorZ = now + dz;
				return !preAir && std::isfinite(dxy) && dxy >= 4.f &&
				       fixed && structure && normalZ >= .70f && normalZ <= 1.001f &&
				       std::isfinite(dz) && dz <= 24.f && dz >= -256.f &&
				       std::isfinite(peak) && std::isfinite(floorZ) &&
				       peak - floorZ <= 256.f;
			}
		};

		Worlds last{};
		const char* stop = "off";
		unsigned calls{}, forward{}, back{}, same{}, busy{}, duplicate{};
		unsigned queued{}, stale{};
		bool inFlight{};

		void Stop(const char* why) noexcept { if (!stop) stop = why; }

		[[nodiscard]] bool Arm(Worlds worlds) noexcept
		{
			*this = {};
			if (!worlds.Valid()) return false;
			last = worlds;
			stop = nullptr;
			return true;
		}

		[[nodiscard]] bool Take(Worlds now, bool fullyOpen, bool queueEmpty, bool fresh = true, bool unbounded = false) noexcept
		{
			if (stop || inFlight) return false;
			if (!now.Valid() || now.room != last.room || now.host != last.host) Stop("world");
			else if (now.roomEnd != last.roomEnd) Stop("externalStep");
			if (stop || !fullyOpen) return false;
			if (!unbounded && calls >= 1500) { Stop("budget"); return false; }
			if (!queueEmpty || !fresh) {
				++busy;
				if (!queueEmpty) ++queued;
				else ++stale;
				return false;
			}
			if (now.hostEnd == last.hostEnd) { ++duplicate; return false; }
			last = now;
			inFlight = true;
			++calls;
			return true;
		}

		// Layer 1 (calls == 0): require world-floor admission before the first step.
		// Layer 2 (calls > 0): keep stepping under runtime safety invariants
		// (SafeDrop, LedgeDropSupported, death, bodyChanged, queueEmpty, clocks, grid).
		[[nodiscard]] bool TakeStreet(Worlds now, bool queueEmpty, const StreetSupport& contacts, bool unbounded = false) noexcept
		{
			return Take(now, true, queueEmpty, calls > 0 || contacts.Ready(), unbounded);
		}

		[[nodiscard]] bool Finish(Worlds now) noexcept
		{
			if (!inFlight || stop) return false;
			inFlight = false;
			if (!now.Valid() || now.room != last.room || now.host != last.host || now.hostEnd != last.hostEnd) {
				Stop("afterStep");
				return false;
			}
			if (now.roomEnd > last.roomEnd) ++forward;
			else if (now.roomEnd < last.roomEnd) ++back;
			else {
				++same;
				Stop("noAdvance");
				return false;
			}
			last = now;
			return true;
		}

		enum class ItemAction { proceed, reportModel, stop };

		struct ItemCheck
		{
			unsigned moved{}, models{};
			float largest{};
			bool invalid{}, overflow{}, comparable{ true };

			[[nodiscard]] ItemAction Decide(bool fullRoom = true) const noexcept
			{
				if (invalid || overflow || !comparable || !std::isfinite(largest)) return ItemAction::stop;
				if (moved < 2 && models < 2 && largest < 512.f) return ItemAction::proceed;
				if (fullRoom && !moved && models) return ItemAction::reportModel;
				return ItemAction::stop;
			}
		};
	};
}
