#pragma once

#include <cmath>
#include <cstddef>

namespace Portal::DoorSwing
{
	// A hinge at the free edge can score better than the actual pin in a skewed
	// doorway frame. Only trust stationary, upright, single-leaf edge pivots.
	struct Hinge
	{
		std::size_t leaves;
		float       degrees;
		float       worldAxisZ;
		float       pinR, pinD;
		float       minR, maxR, minD, maxD;
		bool        fixedOrigin;

		[[nodiscard]] int Direction() const noexcept
		{
			const float width = maxR - minR;
			const float margin = 0.10f * width;
			const bool edge = std::abs(pinR - minR) <= margin || std::abs(pinR - maxR) <= margin;
			if (leaves == 1 && fixedOrigin && degrees >= 1.0f && std::abs(worldAxisZ) >= 0.995f &&
			    width >= 24.0f && edge && pinD >= minD - margin && pinD <= maxD + margin) {
				return worldAxisZ > 0.0f ? 1 : -1;
			}
			return 0;
		}
	};

	enum class Pivot { Node, Right, Left };

	struct Candidate
	{
		Pivot pivot;
		float angle;
		float gain;
		float block;

		[[nodiscard]] bool Authored(int direction) const noexcept
		{
			return pivot == Pivot::Node && gain > 0.0f && angle * static_cast<float>(direction) > 0.0f;
		}

		[[nodiscard]] bool Beats(const Candidate& other, int direction) const noexcept
		{
			if (Authored(direction) != other.Authored(direction)) {
				return Authored(direction);
			}
			// Original clearance policy for multi-leaf, outward and ambiguous animations.
			if ((gain > 0.0f) != (other.gain > 0.0f)) {
				return gain > 0.0f;
			}
			return block + 0.03f < other.block;
		}
	};
}
