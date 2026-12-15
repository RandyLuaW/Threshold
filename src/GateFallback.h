#pragma once

#include "CityGate.h"

#include <chrono>

namespace Portal::GateFallback
{
	using ID = std::uint32_t;
	using Time = std::chrono::steady_clock::time_point;
	enum class Phase { Idle, Released, Armed, Cut };

	// A preview release alone is not a crossing. Require both host notifications
	// for this exact door and cell pair, then recheck the live grid on PlayerUpdate.
	struct Watch
	{
		ID serial{}, from{}, center{};
		CityGate::Link link{};
		Phase phase{};
		Time expires{};

		bool Begin(ID batch, ID sourceCell, ID targetCell, CityGate::Link pair,
		           bool cold, bool ready, bool enabled, Time now) noexcept
		{
			*this = {};
			if (!enabled || !cold || ready || !batch || !sourceCell || !targetCell || sourceCell == targetCell ||
			    !pair.sourceDoor || !pair.linkedDoor || pair.sourceDoor == pair.linkedDoor ||
			    !CityGate::WorldPair(pair.sourceWorld, pair.destinationWorld)) return false;
			*this = { batch, sourceCell, targetCell, pair, Phase::Released, now + std::chrono::seconds(5) };
			return true;
		}

		bool Advance(Phase next, ID door, ID origin, ID dest, Time now) noexcept
		{
			if (now >= expires || door != link.sourceDoor || origin != from || dest != center ||
			    !((phase == Phase::Released && next == Phase::Armed) ||
			      (phase == Phase::Armed && next == Phase::Cut))) {
				*this = {};
				return false;
			}
			phase = next;
			expires = now + std::chrono::seconds(next == Phase::Armed ? 60 : 3);
			return true;
		}

		bool Consume(ID world, ID cell, bool active, Time now) noexcept
		{
			if (phase != Phase::Cut || now >= expires || world != link.destinationWorld || cell != center) {
				*this = {};
				return false;
			}
			if (!active) return false;
			*this = {};
			return true;
		}
	};
}
