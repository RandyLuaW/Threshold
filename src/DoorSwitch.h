#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>

namespace Portal::Scanner
{
	// A marker is created only after a real warm block switch. The activation
	// belongs to this exact destination until consumed, cancelled, or timed out.
	struct SwitchTarget
	{
		std::uint32_t host{}, door{}, linked{}, world{};
		std::int16_t x{}, y{};
		bool operator==(const SwitchTarget&) const = default;
	};

	struct SwitchPress
	{
		using Time = std::chrono::steady_clock::time_point;
		enum class Action { None, Wait, Open, Fallback, Cancel };
		SwitchTarget target{};
		Time started{}, pressed{};
		bool pending{};

		void Track(SwitchTarget next, Time now) noexcept
		{
			*this = {};
			if (next.host && next.door && next.linked && next.world) {
				target = next;
				started = now;
			}
		}

		[[nodiscard]] bool Accept(SwitchTarget current, Time now) noexcept
		{
			if (!target.door || current != target) return false;
			if (pending) return true;  // Don't restart the clock on repeated presses.
			if (now < started || now - started >= std::chrono::seconds(3)) return false;
			pending = true;
			pressed = now;
			return true;
		}

		[[nodiscard]] Action Poll(SwitchTarget current, bool ready, Time now) noexcept
		{
			if (!pending) return Action::None;
			const auto action = current != target ? Action::Cancel :
			                    ready ? Action::Open :
			                    now - pressed >= std::chrono::seconds(2) ? Action::Fallback : Action::Wait;
			if (action != Action::Wait) *this = {};
			return action;
		}
	};

	// Only the background scanner consults this. A real activation never waits here.
	struct DoorSwitch
	{
		static constexpr float kTurnSeconds = 2.0f;
		static constexpr float kApproachSeconds = 0.8f;
		static constexpr float kApproach = 48.0f;
		float startDistance{};
		float seconds{};
		bool tracking{};
		bool delayed{};

		bool Wait(bool enabled, bool heldExterior, bool newExterior, bool sameCandidate,
		          float distance, float delta, bool normalHoldReached) noexcept
		{
			if (!enabled || !heldExterior || !newExterior || !std::isfinite(distance)) {
				*this = {};
				return false;
			}
			if (!tracking || !sameCandidate) {
				*this = {};
				startDistance = distance;
				tracking = true;
			} else if (std::isfinite(delta) && delta > 0.0f) {
				// A single long frame must not count as sustained interest.
				seconds += std::min(delta, 0.10f);
			}
			const bool sustainedApproach = seconds >= kApproachSeconds && startDistance - distance >= kApproach;
			delayed = normalHoldReached && seconds < kTurnSeconds && !sustainedApproach;
			return delayed;
		}
	};
	// The close-door exception can pick a side exit before the player finishes
	// turning indoors. Use the normal gaze threshold briefly after an actual return.
	struct ReturnGaze
	{
		std::uint32_t cell{};
		bool outside{};
		float remaining{};

		void Tick(std::uint32_t current, bool interior, float delta) noexcept
		{
			if (!current) return;
			if (cell != current) {
				remaining = outside && interior ? DoorSwitch::kTurnSeconds : 0.0f;
				cell = current;
				outside = !interior;
			} else if (std::isfinite(delta) && delta > 0.0f) {
				remaining = std::max(0.0f, remaining - delta);
			}
		}

		[[nodiscard]] bool Active(bool enabled, bool debounce, bool held) const noexcept
		{
			return enabled && debounce && !held && remaining > 0.0f;
		}

		[[nodiscard]] static bool Allows(float dot, float minimum, bool close, bool guard) noexcept
		{
			return dot >= (close ? (guard ? std::max(0.0f, minimum) : 0.0f) : minimum);
		}
	};
}
