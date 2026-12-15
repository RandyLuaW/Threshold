#pragma once

#include "Drawbridge.h"

#include <array>
#include <cmath>
#include <cstdint>

namespace Portal::SceneryTrace
{
	using ID = std::uint32_t;

	// Only numeric observations survive a scene transition. These IDs never enter recovery.
	struct Sample
	{
		ID ref{}, cell{}, gate{};
		const char* label{};
		float radius{};
		bool swept{};
	};

	struct Selection
	{
		ID serial{}, world{}, center{}, previewDoor{}, mergeDoor{};
		bool coldPreview{}, selected{}, sweepObserved{};
		std::array<Sample, 6> landmarks{};
		std::array<Sample, 4> trees{}, statics{};

		void Start(ID sequence, ID space, ID target, ID door, bool cold) noexcept
		{
			*this = {};
			serial = sequence;
			world = space;
			center = target;
			previewDoor = door;
			coldPreview = cold;
			// Fixed visual controls for the reported square. Include all quest variants even
			// if the reference is disabled, has no 3D or never appears in the held grid.
			if (Drawbridge::Exit(world, center, previewDoor)) {
				// Same position, different civil war states. Keep disabled or absent refs in the trace.
				landmarks[0] = { Drawbridge::kWall, center, 0, "bridgeWall" };
				landmarks[1] = { Drawbridge::kBefore, center, 0, "bridgeBefore" };
				landmarks[2] = { Drawbridge::kAfter, center, 0, "bridgeAfter" };
			} else if (world == 0x1A26F) {
				landmarks = {{
					{ 0x23612, 0x1A275, 0x46360, "dry" },
					{ 0x461CE, 0x1A275, 0x46361, "summer" },
					{ 0x46203, 0x1A275, 0x46284, "sapling" },
					{ 0x2E1D7, 0x1A275, 0, "basin" },
					{ 0x85FC4, 0x1A275, 0, "water" },
					{ 0xE6C6D, 0x1A275, 0, "statue" }
				}};
			}
		}

		// Pick large models independently in each category on the first grid visit.
		// Equal sizes have a stable tie break even when the engine changes visit order.
		void Offer(ID ref, ID cell, bool tree, float radius) noexcept
		{
			if (selected || !ref || !cell || !std::isfinite(radius) || radius <= 0) return;
			for (const auto& fixed : landmarks) if (fixed.ref == ref) return;
			auto& group = tree ? trees : statics;
			auto* smallest = &group.front();
			for (auto& entry : group) {
				if (entry.ref == ref) return;
				if (entry.radius < smallest->radius ||
				    (entry.radius == smallest->radius && entry.ref > smallest->ref)) smallest = &entry;
			}
			if (radius > smallest->radius || (radius == smallest->radius && ref < smallest->ref))
				*smallest = { ref, cell, 0, tree ? "tree" : "static", radius };
		}

		template <class Fn>
		void Visit(Fn visit)
		{
			for (auto& group : { &trees, &statics })
				for (auto& item : *group) if (item.ref) visit(item);
			for (auto& item : landmarks) if (item.ref) visit(item);
		}

		void MarkSwept(ID ref) noexcept
		{
			Visit([ref](Sample& entry) { if (ref == entry.ref) entry.swept = true; });
		}
	};
}
