#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace Portal::PreviewPhysics
{
	// Match Skyrim.esm cells for routing and the exact door pair for animation.
	struct WhiterunTest
	{
		static constexpr std::uint32_t inn = 0x0001605E;
		static constexpr std::uint32_t shop = 0x000165B6;
		static constexpr std::uint32_t front = 0x0001A6F4;
		bool hostExit, skipShop, assetDoctor;

		[[nodiscard]] static constexpr bool KeepManager(bool enabled, std::uint32_t source,
			std::uint32_t linked, std::uint32_t base, std::size_t leaves, std::size_t controllers,
			unsigned managers, unsigned writers, bool exitEnabled = false) noexcept
		{
			const bool match = (enabled && source == front && linked == 0x00016072) ||
			                   (exitEnabled && source == 0x00016072 && linked == front);
			return match && base == 0x000252C7 &&
			       leaves == 2 && controllers == 2 && managers == 1 && writers == 1;
		}

		[[nodiscard]] constexpr bool HostExit(std::uint32_t from, bool toInterior) const noexcept
		{
			return hostExit && from == inn && !toInterior;
		}

		[[nodiscard]] constexpr bool SkipShop(bool fromInterior, std::uint32_t dest) const noexcept
		{
			return skipShop && assetDoctor && !fromInterior && dest == shop;
		}
	};

	namespace Inn
	{
		constexpr std::uint32_t street = 0x1A26F, exitDoor = 0x16072;
		constexpr bool Pair(std::uint32_t source, std::uint32_t other, bool exterior)
		{
			return exterior ? source == exitDoor && other == WhiterunTest::front :
			                  source == WhiterunTest::front && other == exitDoor;
		}

		struct Sample
		{
			std::size_t ref{}, controller{}, world{};
			float x{}, y{}, z{}, ccZ{}, vz{}, time{};
			bool air{};

			bool Stalled(const Sample& prior) const noexcept
			{
				return air && prior.air && ref && ref == prior.ref && controller && controller == prior.controller &&
				       world && world == prior.world && std::isfinite(time) && time == prior.time &&
				       std::isfinite(vz) && std::isfinite(prior.vz) && vz <= .12f && prior.vz <= .12f &&
				       std::abs(ccZ - prior.ccZ) <= .005f && std::abs(z - prior.z) <= .4f &&
				       std::hypot(x - prior.x, y - prior.y) <= 1.f;
			}
		};

		// Three consecutive end-of-frame samples. Gaps and process changes
		// restart the wait but never replenish an actor's per-opening budget.
		struct Track
		{
			Sample last{};
			unsigned pass{}, still{}, checks{};
			bool adjusted{};

			bool Observe(const Sample& current, unsigned tick) noexcept
			{
				still = pass && tick == pass + 1 && current.Stalled(last) ? still + 1 : 0;
				pass = tick;
				last = current;
				return still >= 2 && checks < 3 && !adjusted;
			}
		};

		// Havok units per second. Do not touch a normal walking contact,
		// a real descent or a velocity with unknown components.
		inline bool Arrest(bool verified, float vx, float vy, float vz) noexcept
		{
			return verified && std::isfinite(vx) && std::isfinite(vy) && std::isfinite(vz) && vz < -2.f;
		}

		// Only accept a small correction to a locally flat, static surface.
		inline bool Footing(float center, float left, float right) noexcept
		{
			return center >= -16.f && center <= 6.f && std::abs(left - center) <= 2.f &&
			       std::abs(right - center) <= 2.f && std::abs(left - right) <= 2.f;
		}
	}

	// A quiet loading queue cannot establish collision support in an exterior.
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

	// Only the matching live view can opt into a trial. Keep the normal
	// Space barrier intact. No pointers or catch-up steps.
	struct InnStep
	{
		struct Route
		{
			bool enabled;
			std::uint32_t from, to, door, peer, base;

			[[nodiscard]] constexpr bool Matches(Space space) const noexcept
			{
				using Test = WhiterunTest;
				return enabled && space.CanPromote() && from == Inn::street && to == Test::inn &&
				       door == Test::front && peer == 0x00016072 && base == 0x000252C7;
			}
		};

		struct Worlds
		{
			std::uintptr_t room{}, host{};
			float roomEnd{}, hostEnd{};

			[[nodiscard]] bool Valid() const noexcept
			{
				return room && host && room != host && std::isfinite(roomEnd) && std::isfinite(hostEnd);
			}
		};

		// Independent of the normal room and unmerged physics paths. A warm
		// 3x3 grid can be reused across several doors, so match the live pair.
		struct StreetRoute
		{
			bool enabled, cold, gate;
			std::uint32_t from, world, center, door, peer, base, peerBase;
			std::size_t cells;

			[[nodiscard]] constexpr bool Matches() const noexcept
			{
				return enabled && !cold && !gate && from == WhiterunTest::inn &&
				       world == Inn::street && center == 0x1A276 && cells == 9 &&
				       Inn::Pair(door, peer, true) && base == 0x252C7 && peerBase == base;
			}
		};

		struct StreetSupport
		{
			unsigned checked{}, supported{};

			// Short local ray in game units. A single hit cannot authorize a grid.
			[[nodiscard]] static bool InRange(float dz) noexcept { return dz >= -32.f && dz <= 12.f; }
			// When the center ray misses an edge, require two close contacts
			// on opposite sides of the foot. Never override a measured drop.
			[[nodiscard]] static float AcrossEdge(float center, float left, float right) noexcept
			{
				return !std::isfinite(center) && InRange(left) && InRange(right) && std::abs(left - right) <= 12.f ?
				           (left + right) * .5f : center;
			}
			void Add(float dz) noexcept
			{
				++checked;
				if (InRange(dz)) ++supported;
			}
			[[nodiscard]] bool Ready() const noexcept { return checked >= 2 && checked == supported; }
			[[nodiscard]] static bool SafeHeight(float peak, float now) noexcept
			{
				return std::isfinite(peak) && std::isfinite(now) && peak - now < 48.f;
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

		[[nodiscard]] bool Take(Worlds now, bool fullyOpen, bool queueEmpty, bool fresh = true) noexcept
		{
			if (stop || inFlight) return false;
			if (!now.Valid() || now.room != last.room || now.host != last.host) Stop("world");
			else if (now.roomEnd != last.roomEnd) Stop("externalStep");
			if (stop || !fullyOpen) return false;
			if (calls >= 1500) { Stop("budget"); return false; }
			// Classify once, with loading first when both conditions fail.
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

		[[nodiscard]] bool Finish(Worlds now) noexcept
		{
			if (!inFlight || stop) return false;
			inFlight = false;
			if (!now.Valid() || now.room != last.room || now.host != last.host || now.hostEnd != last.hostEnd) {
				Stop("afterStep");
				return false;
			}
			if (now.roomEnd > last.roomEnd) ++forward;
			else if (now.roomEnd < last.roomEnd) ++back;  // count clock resets separately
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
			unsigned moved{}, models{};  // independent counts at 64 units
			float largest{};            // maximum of both channels
			bool invalid{}, overflow{}, comparable{ true };

			[[nodiscard]] ItemAction Decide(bool fullRoom) const noexcept
			{
				if (invalid || overflow || !comparable || !std::isfinite(largest)) return ItemAction::stop;
				// One pickup may register on both channels. R52 changes only a
				// model alarm with no reference movement at the 64-unit threshold.
				if (moved < 2 && models < 2 && largest < 512.f) return ItemAction::proceed;
				if (fullRoom && !moved && models) return ItemAction::reportModel;
				return ItemAction::stop;
			}
		};
	};
}
