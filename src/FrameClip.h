#pragma once

#include <cmath>
#include <cstdint>

namespace Portal::FrameClip
{
	// The root's two local horizontal axes are candidates. Accept the thin
	// direction only when the measured closed leaves distinguish it from width.
	struct XY { float x{}, y{}; };

	inline float Dot(XY a, XY b) noexcept { return a.x * b.x + a.y * b.y; }

	inline XY Normal(XY x, XY y, float spanX, float spanY, XY marker) noexcept
	{
		if (!(std::abs(Dot(x, x) - 1) <= .01f && std::abs(Dot(y, y) - 1) <= .01f &&
		      std::abs(Dot(x, y)) <= .01f && spanX > 0 && spanY > 0)) return {};
		const auto width = spanX > spanY ? spanX : spanY;
		const auto depth = spanX > spanY ? spanY : spanX;
		if (!(width >= 24 && width <= 400 && depth * 3 <= width)) return {};
		const XY n = spanX < spanY ? x : y;
		const float len = std::sqrt(Dot(n, n));
		const float dot = Dot(n, marker);
		if (!(std::abs(dot) >= .70f * len)) return {};
		const float sign = dot < 0 ? -1.f : 1.f;
		return { sign * n.x / len, sign * n.y / len };
	}

	[[nodiscard]] constexpr bool Trader(std::uint32_t src, std::uint32_t dst) noexcept
	{
		return (src == 0x1341F && dst == 0x133E9) || (src == 0x133E9 && dst == 0x1341F);
	}

	// Bound this trial to the measured closed-leaf profile. A replacement
	// model with a different width, hinge offset or heading keeps marker mode.
	[[nodiscard]] inline bool TraderFace(float width, float depth, float shift, float alignment) noexcept
	{
		return width >= 44.f && width <= 52.f && depth >= 2.f && depth <= 10.f &&
		       shift >= 0.f && shift <= 6.f && alignment >= .90f && alignment <= 1.001f;
	}

	// XY changes only. For a point already in the live merged scene, first
	// undo the live rotation, then rotate from the new destination center.
	struct Alternative
	{
		std::uint32_t door{};
		bool paired{};
		XY normal{}, center{}, oldCenter{}, offset{};
		float halfWidth{}, c{1}, s{};

		void SetDelta(float live, float proposed, XY destinationShift) noexcept
		{
			c = std::cos(proposed - live);
			s = std::sin(proposed - live);
			offset = { std::cos(proposed) * destinationShift.x - std::sin(proposed) * destinationShift.y,
				std::sin(proposed) * destinationShift.x + std::cos(proposed) * destinationShift.y };
		}

		[[nodiscard]] XY MergedPoint(XY p) const noexcept
		{
			const float x = p.x - oldCenter.x, y = p.y - oldCenter.y;
			return { center.x + offset.x + c*x - s*y, center.y + offset.y + s*x + c*y };
		}
	};

	enum class Cause { None, RemoteDepth, RemoteEdge, HostInside, Other };

	struct Counts
	{
		std::uint64_t views{}, worldUs{}, draws{}, planned{}, bound{}, failed{}, empty{};
		std::uint64_t depth{}, edge{}, host{}, other{}, sampled{}, wasEmpty{}, removed{}, added{};
	};

	// Tags are scoped to a single setup/restore pair on the calling thread.
	// Only forwarded Draw* calls contribute to the empty and comparison totals.
	struct Pass
	{
		Cause cause{};
		bool compared{}, proposedEmpty{}, zeroBound{};

		void Bound(Counts& total, bool zero, bool success) noexcept
		{
			if (!zero) return;
			++total.planned;
			zeroBound = success;
			if (success) ++total.bound;
			else ++total.failed;
		}

		void Issue(Counts& total) const noexcept
		{
			++total.draws;
			if (zeroBound) {
				++total.empty;
				switch (cause) {
				case Cause::RemoteDepth: ++total.depth; break;
				case Cause::RemoteEdge: ++total.edge; break;
				case Cause::HostInside: ++total.host; break;
				default: ++total.other; break;
				}
			}
			if (compared) {
				++total.sampled;
				total.wasEmpty += zeroBound;
				total.removed += zeroBound && !proposedEmpty;
				total.added += !zeroBound && proposedEmpty;
			}
		}
	};
}
