#include "DoorSwing.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>

using namespace Portal::DoorSwing;

namespace
{
	int checks = 0;

	void Check(bool ok, const char* label)
	{
		if (!ok) {
			std::fprintf(stderr, "FAIL %s\n", label);
			std::exit(1);
		}
		++checks;
	}

	using Scores = std::array<Candidate, 6>;

	Candidate Winner(const Scores& scores, int direction)
	{
		auto best = scores.front();
		for (const auto& option : scores) {
			if (option.Beats(best, direction)) {
				best = option;
			}
		}
		return best;
	}

	void GuardHouse(Hinge hinge, Scores scores)
	{
		auto old = Winner(scores, 0);
		Check(old.pivot == Pivot::Right && old.angle == -90, "clearance moved the hinge to the handle side");
		auto selected = Winner(scores, hinge.Direction());
		Check(selected.pivot == Pivot::Node && selected.angle == 90, "follow positive native open on the real pin");

		hinge.worldAxisZ *= -1;
		hinge.pinR *= -1;
		for (auto& item : scores) {
			item.angle *= -1;
			if (item.pivot != Pivot::Node) {
				item.pivot = item.pivot == Pivot::Left ? Pivot::Right : Pivot::Left;
			}
		}
		auto mirrored = Winner(scores, hinge.Direction());
		Check(mirrored.pivot == Pivot::Node && mirrored.angle == -90, "mirrored door follows negative axis");
		hinge.leaves = 2;
		auto pair = Winner(scores, hinge.Direction());
		Check(pair.pivot == Pivot::Left && pair.angle == 90, "paired leaves retain clearance choice");
	}
}

int main()
{
	// Scores from 476 vertices of the stock WRShackDoor01, with each REFR's scale,
	// rotation and the opposite XTEL marker. Angles only enter the score by sign.
	const Hinge street{ 1, 10.777f, 1, -61.44f, 30.41f, -64.1f, 64.1f, -30.4f, 30.4f, true };
	const Scores exterior{ {
		{ Pivot::Node, 90, 121.0f, .495f }, { Pivot::Node, -90, -44.4f, .020f },
		{ Pivot::Right, 90, -34.9f, .237f }, { Pivot::Right, -90, 50.7f, .237f },
		{ Pivot::Left, 90, 93.3f, .237f }, { Pivot::Left, -90, -77.4f, .237f }
	} };
	GuardHouse(street, exterior);
	GuardHouse({ 1, 10.777f, 1, -62.56f, 19.16f, -63.8f, 63.8f, -19.1f, 19.1f, true }, { {
		{ Pivot::Node, 90, 107.1f, .310f }, { Pivot::Node, -90, -62.5f, .010f },
		{ Pivot::Right, 90, -38.5f, .150f }, { Pivot::Right, -90, 44.7f, .150f },
		{ Pivot::Left, 90, 89.2f, .150f }, { Pivot::Left, -90, -82.9f, .150f }
	} });

	auto input = street;
	input.worldAxisZ = -1;
	Check(Winner(exterior, input.Direction()).pivot == Pivot::Right, "outward native swing stays on safe fallback");
	input.worldAxisZ = .5f;
	Check(input.Direction() == 0, "tilted axis");
	input = street;
	input.pinR = 0;
	Check(input.Direction() == 0, "centered pivot");
	input = street;
	input.pinD = 150;
	Check(input.Direction() == 0, "distant pivot");
	input = street;
	input.fixedOrigin = false;
	Check(input.Direction() == 0, "translation or scale change");
	input = street;
	input.degrees = 0;
	Check(input.Direction() == 0, "absent rotation");
	input = street;
	input.worldAxisZ = std::numeric_limits<float>::quiet_NaN();
	Check(input.Direction() == 0, "invalid axis");
	auto slightlyBetter = exterior;
	slightlyBetter[0].block = .25f;
	Check(Winner(slightlyBetter, 0).pivot == Pivot::Node, "legacy three percent margin");
	std::printf("PASS DoorSwing %d checks, stock 00036EEC and 00036EDD, mirror and fallback\n", checks);
}
