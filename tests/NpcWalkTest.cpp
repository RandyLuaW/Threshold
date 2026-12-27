#include "NpcWalk.h"

#include <cstdlib>
#include <iostream>
#include <limits>

using namespace Portal::NpcWalk;

static int g_checks = 0;

static void Check(bool pass, const char* name)
{
	if (!pass) {
		std::cerr << "FAIL " << name << '\n';
		std::exit(1);
	}
	++g_checks;
}

int main()
{
	// 1. R78 Bidirectional DirectionPolicy checks.
	{
		// Ext <-> Int (player outside, remote interior unmerged ready, previewPhysics=on): BOTH directions allowed.
		DirectionPolicy extToIntClosed{
			.holdingCityGate = false,
			.hostAttached = true,
			.hostCollision = true,
			.remoteAttached = true,
			.remoteIsExterior = false,
			.remoteInteriorCell = true,
			.remoteCollision = true,
			.merged = false,
			.previewPhysicsEnabled = true,
			.remotePhysicsActive = false
		};
		Check(extToIntClosed.Allows(true) && extToIntClosed.Allows(false),
		      "ext<->int closed ready allows both incoming and outgoing");

		// Ext <-> Int merged with RoomPreview active -> both allowed; if RoomPreview stopped -> incoming only.
		auto extToIntMerged = extToIntClosed;
		extToIntMerged.merged = true;
		extToIntMerged.remotePhysicsActive = true;
		Check(extToIntMerged.Allows(true) && extToIntMerged.Allows(false),
		      "ext<->int merged with live RoomPreview allows both directions");
		extToIntMerged.remotePhysicsActive = false;
		Check(extToIntMerged.Allows(true) && !extToIntMerged.Allows(false),
		      "ext<->int merged with stopped RoomPreview blocks outgoing only");

		// Preview physics turned off -> incoming into live host still allowed, outgoing into frozen preview blocked.
		auto physOff = extToIntClosed;
		physOff.previewPhysicsEnabled = false;
		Check(physOff.Allows(true) && !physOff.Allows(false),
		      "bPreviewPhysics=0 allows incoming to live host and blocks outgoing to frozen remote");

		// Int <-> Ext (player inside, remote exterior warm/stepped): outgoing ONLY once ExteriorPreview active (calls>0).
		DirectionPolicy intToExt{
			.holdingCityGate = false,
			.hostAttached = true,
			.hostCollision = true,
			.remoteAttached = true,
			.remoteIsExterior = true,
			.remoteInteriorCell = false,
			.remoteCollision = false, // ExteriorPreview toggles collision only inside Step()
			.merged = false,
			.previewPhysicsEnabled = true,
			.remotePhysicsActive = false
		};
		Check(intToExt.Allows(true) && !intToExt.Allows(false),
		      "int<->ext blocks outgoing before ExteriorPreview passes floor admission");
		intToExt.remotePhysicsActive = true;
		Check(intToExt.Allows(true) && intToExt.Allows(false),
		      "int<->ext allows both directions once ExteriorPreview is stepping (even with toggleCollision=false)");

		// City gate: strictly blocked in both directions.
		auto gate = intToExt;
		gate.holdingCityGate = true;
		Check(!gate.Allows(true) && !gate.Allows(false), "city gate never allows NPC doorway traversal");

		// Host without collision -> incoming blocked.
		auto noHostCol = extToIntMerged;
		noHostCol.hostCollision = false;
		Check(!noHostCol.Allows(true), "incoming requires live host collision");
	}

	// 2. Dispatch thread-safe ticket semantics.
	const Pair pair{ 1, 2, 10, 11 };
	Dispatch dispatch{};
	dispatch.entries[0].key = { 71, 10, 22 };
	dispatch.entries[1].key = { 72, 11, 23 };
	dispatch.size = 2;
	dispatch.deadline = 100;
	dispatch.free = 1;
	Check(!dispatch.Post({ 71, 11, 22 }, 0, 1, 50) && !dispatch.Post({ 71, 10, 23 }, 0, 1, 50) &&
	      !dispatch.Post({ 73, 10, 22 }, 0, 1, 50), "no unrelated worker activation");
	Check(dispatch.Post({ 71, 10, 22 }, 4, 1, 60) && dispatch.Post({ 71, 10, 22 }, 7, 5, 61) &&
	      dispatch.entries[0].flags == 4 && dispatch.entries[0].count == 1 && !dispatch.free,
	      "one delivery preserving original arguments");
	Check(!dispatch.Post({ 72, 11, 23 }, 0, 1, 61), "no free trip slot");
	dispatch.free = 1;
	Check(!dispatch.Post({ 72, 11, 23 }, 0, 1, 101) && dispatch.Post({ 72, 11, 23 }, 0, 1, 100), "stale snapshot");
	dispatch = {};
	Check(!dispatch.Post({ 71, 10, 22 }, 4, 1, 70), "reset invalidates queued activation");
	dispatch.entries[0].key = { 71, 12, 21 };
	dispatch.entries[1].key = { 71, 10, 22 };
	dispatch.entries[2].key = { 72, 10, 22 };
	dispatch.size = 3;
	dispatch.free = 2;
	dispatch.deadline = 100;
	Check(dispatch.Post({ 71, 10, 22 }, 4, 1, 80) && !dispatch.Post({ 71, 12, 21 }, 5, 1, 90) &&
	      dispatch.free == 1, "one actor cannot reserve two different doors");
	const auto batch = dispatch.Drain();
	Check(batch.entries[1].posted && batch.entries[1].flags == 4 &&
	      dispatch.Post({ 71, 10, 22 }, 9, 9, 101) && !dispatch.Post({ 72, 10, 22 }, 0, 1, 90),
	      "repeated activation while processing batch acknowledged only once");
	Check(!dispatch.Drain().entries[1].posted, "drain cannot redeliver same request");

	// 3. Multi-door matching & reciprocal pair validation.
	const Pair tavern{ 0x1605E, 0x1A276, 0x16072, 0x1A6F4 };
	constexpr auto backExit = 0x0005D6A5u;
	Check(DoorMatch{ backExit }.Allows(tavern) && tavern.Matches(0x1A276, 0x1A6F4, 0x16072) &&
	      tavern.Matches(0x1605E, 0x16072, 0x1A6F4),
	      "multi-door Bannered Mare visitor/resident matches both directions");
	Check(DoorMatch{ backExit, 0x16072, 0x1A6F4 }.Allows(tavern), "share player open pair");
	Check(!DoorMatch{ backExit, backExit, 0x1A6F4 }.Allows(tavern) &&
	      !DoorMatch{ backExit, 0x16072, 0x1A6F5 }.Allows(tavern) &&
	      !DoorMatch{ backExit, 0, 0, true }.Allows(tavern) &&
	      !DoorMatch{}.Allows(tavern), "other preview, wrong peer, city gate, no held space");
	Check(pair.Matches(1, 10, 11) && pair.Matches(2, 11, 10), "reciprocal pair");
	Check(!pair.Matches(2, 10, 11) && !pair.Matches(1, 10, 12) &&
	      !Pair{ 1, 1, 10, 11 }.Matches(1, 10, 11), "wrong side, stale link, same cell");

	// 4. Path & Walk continuity across frame rates / speeds / depths.
	constexpr float nan = std::numeric_limits<float>::quiet_NaN();
	const Point near{ -110, 22, 4 }, far{ 128, -18, 13 };
	for (auto bad : { Point{ 1, 0, 0 }, Point{ -205, 0, 0 }, Point{ -110, 101, 0 }, Point{ -10, 0, nan } })
		Check(!Path::Make(bad, far, 56, 120), "unsafe approach");
	for (auto bad : { Point{ 0, 0, 0 }, Point{ 255, 0, 0 }, Point{ 125, 0, -60 }, Point{ nan, 0, 0 } })
		Check(!Path::Make(near, bad, 56, 120), "unsafe landing");
	Check(!Path::Make(near, far, 12, 120), "narrow opening");

	int paths = 0;
	for (float fps : { 20.f, 30.f, 60.f, 144.f }) {
		for (float speed : { 0.f, 90.f, 130.f, 250.f }) {
			for (float start : { -6.f, -49.f, -110.f, -196.f }) {
				const auto path = Path::Make({ start, 4, 4 }, far, 56, speed);
				Check(path.has_value(), "normal approach");
				Walk walk{ *path };
				auto actual = path->start;
				bool arrived = false;
				int transfers = 0;
				for (int i = 0; i < 1200; ++i) {
					const auto act = walk.Advance(1.f / fps, 1.f, transfers != 0, actual);
					Check(act != Action::stop, "no false cancel");
					auto p = path->Sample(walk.distance);
					Check(p.depth > actual.depth && p.Distance(actual) <= path->speed / fps + .001f, "continuous speed");
					if (act == Action::transfer) {
						Check(actual.depth < 0 && p.depth >= 0 && std::abs(p.side) < 36, "cross at aperture");
						++transfers;
					}
					actual = p;
					if (act == Action::finish) { arrived = true; break; }
				}
				Check(arrived && transfers == 1 && actual.Distance(far) < .001f, "one transfer to XTEL");
				Check(!walk.CanReplay(true), "no vanilla replay after MoveTo");
				++paths;
			}
		}
	}

	const auto path = *Path::Make(near, far, 56, 115);
	Walk w{ path };
	Check(w.Advance(.02f, .6f, false, near) == Action::wait && w.distance == 0, "wait for leaves");
	Check(w.Advance(0, 1, false, near) == Action::wait && w.distance == 0, "pause");
	Check(w.Advance(.01f, 1, true, near) == Action::stop && !w.CanReplay(false), "external handoff");
	Check(w.Advance(.01f, 1, false, far) == Action::stop, "external displacement");
	Check(w.Advance(8, 1, false, near) == Action::stop && w.CanReplay(true), "timeout before transfer");
	w = { path };
	w.distance = path.approach - .1f;
	auto last = path.Sample(w.distance);
	Check(w.Advance(.016f, 1, false, last) == Action::transfer, "one transfer request");
	Check(w.Advance(.016f, 1, false, last) == Action::stop && !w.CanReplay(true), "no retry on ambiguous result");

	// 5. Clearance, occupied XTEL detour, floor probe, landing, warmup & auto-close.
	const Point mare{ 43.9f, 0.f, -8.f };
	const Point occupied{ 43.9f, 0.f, -4.f };
	Check(!BlocksLeaf(mare, 63.4f, 11.1f, true) && BlocksLeaf(mare, 63.4f, 11.1f, false) &&
	      BlocksLeaf({ 28, 2, 0 }, 63.4f, 11.1f, true), "remote marker vs sill clearance");
	const auto alt = FindLanding(mare, 63.4f, [&](Point p) -> std::optional<float> {
		if (NearLanding(p, occupied)) return {};
		return p.height + 4.f;
	});
	Check(alt && !NearLanding(*alt, occupied) && alt->depth > 54.f && alt->height == -4.f &&
	      Path::Make({ -57.7f, -2.6f, -1.f }, *alt, 63.4f, 85.f).has_value(), "occupied marker detour");
	Check(!FindLanding(mare, 63.4f, [](Point) -> std::optional<float> { return {}; }) &&
	      !FindLanding(mare, 63.4f, [](Point p) -> std::optional<float> { return p.height + 30.f; }),
	      "blocked exit or high shelf rejected");
	Check(FloorOK(4, 1) && !FloorOK(-14, 1) && !FloorOK(0, .3f) && !FloorOK(nan, 1), "walkable floor bounds");

	SupportProbe crossing{}, landingProbe{};
	Check(crossing.Take(false) && !crossing.Take(false) && crossing.Take(true) &&
	      !crossing.Take(true) && !crossing.Take(false) && landingProbe.Take(true) &&
	      !landingProbe.Take(false) && !landingProbe.Take(true), "independent probe budgets");

	Landing landed;
	using State = Landing::State;
	Check(landed.Sample(.1f, true, false) == State::checking &&
	      landed.Sample(.1f, false, true) == State::checking &&
	      landed.Sample(.1f, true, true) == State::checking &&
	      landed.Sample(0, true, true) == State::checking &&
	      landed.Sample(.1f, true, true) == State::grounded, "two consecutive grounded samples");
	Landing stalled;
	Check(stalled.Sample(1.26f, false, false) == State::timeout, "airborne timeout");

	Check(MayWarm(440, 330, .96f, false, true, 550) && MayWarm(190, 75, -.1f, true, false, 550) &&
	      !MayWarm(510, 80, 1, true, true, 550) && !MayWarm(340, 90, .2f, false, true, 550) &&
	      !MayWarm(340, 90, 1, false, false, 550), "bounded idle warmup rejects passers-by");

	AutoClose lease;
	Check(!lease.CloseDue(10, false) && lease.MayCross(-2, -6), "player ownership");
	lease.Open();
	Check(!lease.MayCross(0, -6) && lease.MayCross(-28, -6) && lease.MayCross(0, -6), "player follows by choice");
	for (int i = 0; i != 19; ++i) Check(!lease.CloseDue(.1f, false), "hold open");
	Check(!lease.CloseDue(.1f, true) && lease.quiet == 0, "traffic resets hold");
	int closes = 0;
	for (int i = 0; i != 50; ++i) closes += lease.CloseDue(.1f, false);
	Check(closes == 1, "only close once");

	std::cout << "PASS NpcWalk " << g_checks << " checks (paths=" << paths << ", R78 bidirectional policy, "
	          << "dispatch, multi-door, continuity, landing, warmup, auto-close)\n";
}
