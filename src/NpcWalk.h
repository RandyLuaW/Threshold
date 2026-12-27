#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

namespace Portal::NpcWalk
{
	// Both halves use the same visible doorway frame. Positive depth is always
	// the direction of travel, including an NPC coming towards the player.
	struct Point
	{
		float depth{}, side{}, height{};

		[[nodiscard]] bool Finite() const noexcept
		{
			return std::isfinite(depth) && std::isfinite(side) && std::isfinite(height);
		}

		[[nodiscard]] float Distance(Point other) const noexcept
		{
			return std::hypot(other.depth - depth, other.side - side, other.height - height);
		}
	};

	struct Pair
	{
		std::uint32_t host{}, remote{}, door{}, linked{};
		bool operator==(const Pair&) const = default;

		[[nodiscard]] bool Valid() const noexcept
		{
			return host && remote && host != remote && door && linked && door != linked;
		}

		[[nodiscard]] bool Matches(std::uint32_t from, std::uint32_t used, std::uint32_t peer) const noexcept
		{
			return Valid() && ((from == host && used == door && peer == linked) ||
			                   (from == remote && used == linked && peer == door));
		}
	};

	// The reference which preloaded a cell is not necessarily the door in use
	// (e.g. Bannered Mare pre-attached via back door, opened via front door).
	// Require reciprocal links and exclude city gates.
	struct DoorMatch
	{
		std::uint32_t held{}, active{}, activePeer{};
		bool gate{};

		[[nodiscard]] bool Allows(const Pair& pair) const noexcept
		{
			return held && pair.Valid() && !gate &&
			       ((!active && !activePeer) || (active == pair.door && activePeer == pair.linked));
		}
	};

	// R78 bidirectional admission policy (built on R74-R77b unified preview physics):
	// - City gates are always excluded (two worldspaces / separate navmesh).
	// - Incoming (remote -> host): destination is player's live attached cell with collision ON.
	// - Outgoing (host -> remote): requires bPreviewPhysics=1 AND live destination physics:
	//     * Remote interior: interior collision ON, and if already merged, RoomPreview actively stepping.
	//     * Remote exterior: ExteriorPreview actively stepping (Layer 1 floor quorum passed, calls > 0).
	struct DirectionPolicy
	{
		bool holdingCityGate{};
		bool hostAttached{};
		bool hostCollision{};
		bool remoteAttached{};
		bool remoteIsExterior{};
		bool remoteInteriorCell{};
		bool remoteCollision{};
		bool merged{};
		bool previewPhysicsEnabled{};
		bool remotePhysicsActive{};

		[[nodiscard]] constexpr bool Allows(bool incoming) const noexcept
		{
			if (holdingCityGate || !hostAttached || !remoteAttached) return false;
			if (incoming) {
				return hostCollision;
			}
			if (!previewPhysicsEnabled) return false;
			if (remoteIsExterior) {
				return remotePhysicsActive;
			}
			return remoteInteriorCell && remoteCollision && (!merged || remotePhysicsActive);
		}
	};

	// Game thread publishes a short-lived list of usable actor/door pairs.
	// An animation job may only mark a matching slot. No engine pointers.
	struct Dispatch
	{
		struct Key
		{
			std::uint32_t actor{}, door{}, base{};
			bool operator==(const Key&) const = default;
		};
		struct Entry
		{
			Key key{};
			bool posted{};
			std::uint8_t flags{};
			std::int32_t count{};
			bool reserved{};
		};
		static constexpr std::size_t capacity = 32;
		std::array<Entry, capacity> entries{};
		std::size_t size{}, free{};
		std::uint64_t deadline{};

		// Keep acknowledged identities visible to repeats during the update.
		// No new activation can be posted until a fresh snapshot is published.
		Dispatch Drain() noexcept
		{
			auto batch = *this;
			free = 0;
			for (std::size_t i = 0; i < size; ++i) {
				auto& e = entries[i];
				e.reserved |= e.posted;
				e.posted = false;
				if (!e.reserved) e = {};
			}
			return batch;
		}

		bool Post(Key key, std::uint8_t flags, std::int32_t count, std::uint64_t now) noexcept
		{
			if (!key.actor || !key.door || !key.base) return false;
			Entry* match{};
			for (std::size_t i = 0; i < size; ++i) {
				auto& e = entries[i];
				if (e.key.actor != key.actor) continue;
				if (e.posted || e.reserved) return e.key == key;
				if (e.key == key) match = &e;
			}
			if (!match || !free || now > deadline) return false;
			*match = { key, true, flags, count };
			--free;
			return true;
		}
	};

	struct Path
	{
		Point start, seam, end;
		float approach, length, speed;

		[[nodiscard]] static std::optional<Path> Make(Point start, Point landing, float width, float speed) noexcept
		{
			// No inference from proximity. Use the exact XTEL landing of the activated door.
			if (!start.Finite() || !landing.Finite() || !std::isfinite(width) || width < 24.f ||
			    start.depth > -2.f || start.depth < -200.f || landing.depth < 32.f || landing.depth > 240.f ||
			    std::abs(start.side) > width + 42.f || std::abs(landing.side) > width + 48.f ||
			    std::abs(start.height) > 72.f || std::abs(landing.height) > 72.f ||
			    std::abs(start.height - landing.height) > 48.f) return std::nullopt;
			const float t = -start.depth / (landing.depth - start.depth);
			const float lane = std::min(28.f, width - 20.f);
			const Point seam{ 0.f, std::clamp(std::lerp(start.side, landing.side, t), -lane, lane),
			                  std::lerp(start.height, landing.height, t) };
			if (std::abs(start.side - seam.side) > -start.depth + 12.f ||
			    std::abs(landing.side - seam.side) > landing.depth + 12.f) return std::nullopt;
			const float approach = start.Distance(seam);
			return Path{ start, seam, landing, approach, approach + seam.Distance(landing),
			             std::isfinite(speed) && speed > 0.f ? std::clamp(speed, 85.f, 175.f) : 115.f };
		}

		[[nodiscard]] Point Sample(float distance) const noexcept
		{
			const bool after = distance >= approach;
			const auto& a = after ? seam : start;
			const auto& b = after ? end : seam;
			const float t = after ? (distance - approach) / (length - approach) : distance / approach;
			return { std::lerp(a.depth, b.depth, t), std::lerp(a.side, b.side, t), std::lerp(a.height, b.height, t) };
		}
	};

	enum class Action { wait, step, transfer, finish, stop };

	struct Walk
	{
		Path path{};
		float distance{};
		float elapsed{};
		bool sent{};

		[[nodiscard]] bool CanReplay(bool stillAtSource) const noexcept { return stillAtSource && !sent; }

		[[nodiscard]] Action Advance(float dt, float fraction, bool atDestination, Point actual) noexcept
		{
			// A foreign teleport, cell detach or loss of control must never pull
			// the actor back. Mark the one transfer spent before calling Skyrim.
			if (atDestination != sent || !actual.Finite() || !std::isfinite(dt) || !std::isfinite(fraction) ||
			    !(path.length > path.approach && path.approach > 0.f) ||
			    actual.Distance(path.Sample(distance)) > 40.f) return Action::stop;
			if (dt <= 0.f) return Action::wait;
			elapsed += dt;
			if (elapsed > 7.f) return Action::stop;
			if (fraction < 0.85f) return Action::wait;
			distance = std::min(path.length, distance + std::min(dt, 0.05f) * path.speed);
			if (!sent && distance >= path.approach) {
				sent = true;
				return Action::transfer;
			}
			return distance >= path.length ? Action::finish : Action::step;
		}
	};

	// Keep the player and host-side clearance. On the far side only the sill
	// and the actor's radius matter once no walk is in progress.
	[[nodiscard]] inline bool BlocksLeaf(Point p, float width, float thickness, bool farSide) noexcept
	{
		const auto limit = farSide ? std::clamp(thickness + 24.f, 32.f, 54.f) : 54.f;
		return std::abs(p.depth) < limit && std::abs(p.side) < width + 24.f && std::abs(p.height) < 96.f;
	}

	[[nodiscard]] inline bool NearLanding(Point p, Point other) noexcept
	{
		return std::abs(p.height - other.height) < 80.f &&
		       std::hypot(p.depth - other.depth, p.side - other.side) < 44.f;
	}

	[[nodiscard]] inline bool FloorOK(float dz, float up) noexcept
	{
		return std::isfinite(dz) && std::isfinite(up) && dz >= -12.f && dz <= 12.f && up >= .72f;
	}

	// Limit the detour to one body width inside the destination. Never
	// replace the original XTEL, which is rechecked throughout the walk.
	template <class Accept>
	[[nodiscard]] std::optional<Point> FindLanding(Point marker, float width, Accept&& accept)
	{
		if (!marker.Finite() || !std::isfinite(width) || width < 24.f ||
		    marker.depth < 32.f || marker.depth > 240.f) return {};
		for (auto offset : { Point{}, Point{ 48.f, 0, 0 }, Point{ 36.f, 34.f, 0 }, Point{ 36.f, -34.f, 0 } }) {
			Point p{ marker.depth + offset.depth, marker.side + offset.side, marker.height };
			if (p.depth > 240.f || (offset.depth > 0.f && std::abs(p.side) > width - 20.f)) continue;
			if (auto floor = accept(p); floor && std::isfinite(*floor) && std::abs(*floor - p.height) <= 12.f) {
				p.height = *floor;
				return p;
			}
		}
		return {};
	}

	struct SupportProbe
	{
		bool seen{}, checked{};

		bool Take(bool check) noexcept
		{
			if (seen && (!check || checked)) return false;
			seen = true;
			checked = check;
			return true;
		}
	};

	struct Landing
	{
		enum class State { checking, grounded, timeout };
		float seconds{};
		unsigned consecutive{};
		[[nodiscard]] State Sample(float dt, bool supported, bool onGround) noexcept
		{
			if (!std::isfinite(dt) || dt < 0.f) return State::timeout;
			if (dt == 0.f) return State::checking;
			seconds += dt;
			consecutive = supported && onGround ? consecutive + 1 : 0;
			if (consecutive >= 2) return State::grounded;
			return seconds >= 1.25f ? State::timeout : State::checking;
		}
	};

	// An idle scanner can prepare a nearby door before the player faces
	// it. A real door activation is still required to start moving anyone.
	[[nodiscard]] inline bool MayWarm(float playerDistance, float actorDistance, float facing,
	                                  bool pending, bool walking, float detach) noexcept
	{
		return std::isfinite(playerDistance) && std::isfinite(actorDistance) && std::isfinite(detach) &&
		       playerDistance <= std::min(500.f, detach - 40.f) && actorDistance <= 420.f &&
		       (pending || (walking && facing >= .93f && actorDistance >= 48.f));
	}

	struct AutoClose
	{
		bool owned{};
		bool playerApproached{};
		float quiet{};

		void Open() noexcept { *this = { true, false, 0.f }; }

		// A stationary player at the threshold when the NPC opens the door has
		// not asked to travel. Require approach from the player's side first.
		bool MayCross(float depth, float threshold) noexcept
		{
			if (!owned) return true;
			if (depth < threshold - 2.f) playerApproached = true;
			return playerApproached;
		}

		bool CloseDue(float dt, bool occupied) noexcept
		{
			if (!owned) return false;
			if (occupied) quiet = 0.f;
			else if (std::isfinite(dt) && dt > 0.f) quiet += std::min(dt, 0.1f);
			if (quiet < 2.f) return false;
			*this = {};
			return true;
		}
	};
}
