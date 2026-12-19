#include "FrameClip.h"
#include "PreviewPhysics.h"
#include "VerticalDoor.h"

#include <cstdio>
#include <cstdlib>
#include <limits>
#include <numbers>

using namespace Portal::FrameClip;

namespace
{
	int tests{};
	void Check(bool condition, const char* what)
	{
		if (!condition) {
			std::fprintf(stderr, "FAIL %s\n", what);
			std::exit(1);
		}
		++tests;
	}
	bool Near(float a, float b) { return std::abs(a-b) < .005f; }
	XY Rotate(XY p, float angle)
	{
		return { p.x * std::cos(angle) - p.y * std::sin(angle), p.x * std::sin(angle) + p.y * std::cos(angle) };
	}
}

int main()
{
	constexpr auto rad = std::numbers::pi_v<float> / 180;
	const XY localX{ 1, 0 }, localY{ 0, 1 };
	const auto river = Normal(Rotate(localX, -135*rad), Rotate(localY, -135*rad), 96, 13, { .91f, -.42f });
	const auto inside = Normal(Rotate(localX, -180*rad), Rotate(localY, -180*rad), 96, 13, { -.012f, .9999f });
	Check(Near(river.x, .707107f) && Near(river.y, -.707107f), "Riverwood street face");
	Check(Near(inside.x, 0) && Near(inside.y, 1), "opposite sign on destination");
	Check(Near(std::remainder((std::atan2(inside.x, inside.y) - std::atan2(river.x, river.y)) / rad, 360.f), -135), "preview orientation");
	Check(Normal(localX, localY, 10, 128, { 1, 0 }).x == 1, "Whiterun double leaf width on Y");
	Check(Normal(localX, localY, 18, 128, { -1, 0 }).x == -1, "reverse marker");
	const auto rejected = [](XY a) { return Dot(a,a) == 0; };
	Check(rejected(Normal(localX, localY, 96, 60, localY)), "ambiguous thickness");
	Check(rejected(Normal(localX, localY, 96, 13, localX)), "marker along edge");
	Check(rejected(Normal(localX, { 0,.7f }, 96, 13, localY)), "tilted");
	Check(rejected(Normal(localX, localX, 96, 13, localX)), "collapsed basis");
	Check(rejected(Normal(localX, localY, 96, std::numeric_limits<float>::quiet_NaN(), localY)), "invalid span");
	// Transform the same remote point independently, including world-scale
	// coordinates and a destination center remeasured on the proposed axis.
	Alternative frame{};
	frame.oldCenter = { 22022.22f, -45713.05f };
	frame.center = { 22020.45f, -45711.28f };
	for (const auto sign : { 1.f, -1.f }) {
		const float old = sign * -115.3999f*rad, proposed = sign * -135*rad;
		frame.SetDelta(old, proposed, { -2, 1 });
		const auto a = Rotate({ 53, 88 }, old);
		const auto b = Rotate({ 51, 89 }, proposed);
		const auto got = frame.MergedPoint({ frame.oldCenter.x + a.x, frame.oldCenter.y + a.y });
		Check(Near(got.x, frame.center.x + b.x) && Near(got.y, frame.center.y + b.y), "merged center correction");
	}
	Check(Trader(0x1341F, 0x133E9) && Trader(0x133E9, 0x1341F), "both trader directions");
	Check(!Trader(0x36EDD, 0x36EEC) && !Trader(0x1341F, 0x16072) && !Trader(0x133E9, 0x133E9), "unrelated and asymmetric pairs");
	Check(TraderFace(48, 6.5f, 2.5f, .938f) && TraderFace(48, 6.5f, .54f, .9999f), "recorded trader face pair");
	Check(!TraderFace(48, 6.5f, 7.f, .938f) && !TraderFace(48, 6.5f, 0, .80f) &&
	      !TraderFace(48, 12, 0, 1) && !TraderFace(48, 5, std::numeric_limits<float>::quiet_NaN(), 1), "unknown models fail closed");
	// When live switches to the measured frame the counterfactual must undo
	// the change, even at exterior world coordinates and in reverse travel.
	Alternative undo{};
	undo.oldCenter = frame.center;
	undo.center = frame.oldCenter;
	undo.SetDelta(135*rad, 115.3999f*rad, { 2, -1 });
	const XY location{ 22101.f, -45734.f };
	const auto back = undo.MergedPoint(frame.MergedPoint(location));
	Check(Near(back.x, location.x) && Near(back.y, location.y), "return to original marker preview");
	using namespace Portal::PreviewPhysics;
	Check(Inn::Pair(0x16072, 0x1A6F4, true) && Inn::Pair(0x1A6F4, 0x16072, false), "front door both ways");
	Check(!Inn::Pair(0x16072, 0x1A6F4, false) && !Inn::Pair(0x16072, 0x1341F, true), "wrong world or peer");
	Check(!Space{true, false}.CanStep(false) && !Space{false, true}.CanStep(true), "retain merged and exterior isolation");
	Inn::Sample air{ 1, 2, 3, -128, -1104, 64, 1.82879996f, -23.544f, 36.466614f, true };
	Inn::Track t0{};
	Check(!t0.Observe(air, 1) && !t0.Observe(air, 2), "no immediate move on arrival");
	air.vz = -72.10349f;
	Check(t0.Observe(air, 3), "stationary despite increasing downward velocity");
	Check(!t0.Observe(air, 5), "missing frame breaks evidence");
	for (int i=0; i<9; ++i) {
		auto other = air;
		switch (i) {
		case 0: ++other.controller; break;
		case 1: ++other.world; break;
		case 2: other.vz = 2; break;
		case 3: other.time += .05f; break;
		case 4: other.z -= 1.f; break;
		case 5: other.air = false; break;
		case 6: other.ccZ = std::numeric_limits<float>::quiet_NaN(); break;
		case 7: ++other.ref; break;
		case 8: other.x += 3; break;
		}
		Check(!other.Stalled(air), "reject changed or unreliable state");
	}
	t0.adjusted = true;
	Check(!t0.Observe(air, 6) && !t0.Observe(air, 7), "no repeated height adjustment");
	t0.adjusted = false;
	t0.checks = 3;
	Check(!t0.Observe(air, 8), "bounded support refresh");
	Check(Inn::Footing(3.6f, 3.5f, 3.7f) && Inn::Footing(-10, -10, -10), "shallow contact either side of feet");
	Check(!Inn::Footing(-17, -17, -17) && !Inn::Footing(7, 7, 7) && !Inn::Footing(-3, -3, -8) &&
	      !Inn::Footing(0, std::numeric_limits<float>::quiet_NaN(), 0), "deep drop, high obstacle, stair edge or no hit");
	Check(Inn::Arrest(true, 0, 0, -23.544f) && !Inn::Arrest(false, 0, 0, -23.544f), "arrest only after support");
	Check(!Inn::Arrest(true, 1, 2, -.49f) && !Inn::Arrest(true, 1, 0, 2) &&
	      !Inn::Arrest(true, 0, 0, -std::numeric_limits<float>::infinity()), "normal, rising and invalid velocities");
	constexpr Space room{ false, true };
	using Trial = Portal::PreviewPhysics::InnStep;
	{
		using Route = Trial::StreetRoute;
		constexpr Route street{ true, false, false, 0x1605E, 0x1A26F, 0x1A276, 0x16072, 0x1A6F4, 0x252C7, 0x252C7, 9 };
		Check(street.Matches(), "warm street, exact front exit");
		for (auto field : { &Route::enabled, &Route::cold, &Route::gate }) {
			auto other = street;
			other.*field = !(other.*field);
			Check(!other.Matches(), "disabled, cold or city gate");
		}
		for (auto field : { &Route::from, &Route::world, &Route::center, &Route::door, &Route::peer,
		                   &Route::base, &Route::peerBase }) {
			auto other = street;
			++(other.*field);
			Check(!other.Matches(), "wrong grid, side, reference or base");
		}
		auto partial = street;
		partial.cells = 8;
		Check(!partial.Matches(), "partial grid");
		using Support = Trial::StreetSupport;
		Support ok{}, bad{};
		ok.Add(-32.f);
		Check(!ok.Ready(), "one street hit is insufficient");
		ok.Add(12.f);
		Check(ok.Ready(), "two short floor hits at limits");
		ok.Add(std::numeric_limits<float>::quiet_NaN());
		Check(!ok.Ready(), "one missed floor invalidates the group");
		bad.Add(-33.f);
		bad.Add(13.f);
		Check(bad.checked == 2 && !bad.supported && !bad.Ready(), "deep drop or high obstacle");
		const auto miss = std::numeric_limits<float>::quiet_NaN();
		Check(Support::AcrossEdge(miss, -6.f, 6.f) == 0.f, "paired contacts across a seam");
		Check(!Support::InRange(Support::AcrossEdge(miss, -7.f, 6.f)) &&
		      !Support::InRange(Support::AcrossEdge(miss, miss, 1.f)) &&
		      !Support::InRange(Support::AcrossEdge(-34.f, 0.f, 0.f)), "edge needs both contacts and cannot mask a drop");
		Check(Support::SafeHeight(100.f, 52.1f) && !Support::SafeHeight(100.f, 52.f) &&
		      !Support::SafeHeight(std::numeric_limits<float>::infinity(), 0.f) &&
		      !Support::SafeHeight(0.f, std::numeric_limits<float>::quiet_NaN()), "drop or invalid sample");
	}
	{
		using namespace Portal::VerticalDoor;
		const End wood{ 0x29CB0, "Architecture\\Farmhouse\\FarmhouseLDoor01.nif", 96, 15, 181 };
		const End mare{ 0x252C7, "Architecture/WhiteRun/WRDragonDoor01.nif" };
		for (auto end : { End{ 0xE9E07, "Basement\\FarmBTrapdoor01.nif" }, End{ 0xE9E08, "FARMBTRAPDOOR02.NIF" },
		                  End{ 0x48B39, "RiftenRWHallLadderDoor01.nif" }, End{ 0x2834E, "ShipTrapdoor01.nif" },
		                  End{ 1, "riftenrwroomladder01.nif" }, End{ 1, "trapdoorladder01.nif" },
		                  End{ 2, "DweFacadeLiftLeverLoadUp01.nif" }, End{ 3, "customLadder.nif", 72, 40, 300 },
		                  End{ 4, "MyHatch.nif", 100, 100, 12 },
		                  End{ 0x5A281, "ShipAnchorChain01.nif" }, End{ 0xE74FB, "ShipKatariahAnchorWoodhole01.nif" },
		                  End{ 0x5CBBC, "ImpWell01.nif" }, End{ 0x98580, "ShipKatariahTrapdoorLadder01.nif" },
		                  End{ 0x98581, "ShipKatariahTrapdoorLadder02.nif" } }) {
			Check(Skip(true, end, wood) && Skip(true, wood, end), "vertical at either end");
			Check(!Skip(false, end, wood), "vertical override off");
		}
		Check(!Skip(true, wood, wood) && !Skip(true, mare, mare), "ordinary cellar and inn doors");
		Check(!Skip(true, End{ 1, "Ladder/Wood.nif", 56, 20, 260 }, End{ 2, "Hatch.nif", 120, 22, 190 }),
		      "directory or keyword alone is insufficient");
		Check(!Skip(true, End{ 3, "Ladder.nif" }, End{}), "unknown geometry and missing model");
		Check(!Skip(true, End{ 0, "FarmBTrapdoor01.nif" }, wood), "zero base with trapdoor model");
		Check(!Skip(true, End{ 6, "LadderHatch.nif", 120, 22, 190 }, wood), "two keywords without suitable shape");
		Check(!Skip(true, End{ 5, "" }, wood), "empty model");
		Check(!Skip(true, End{ 5, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
		                           "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
		                           "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
		                           "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
		                           "Trapdoor.nif", 100, 100, 12 }, wood),
		      "overlong basename");
		Check(!Skip(true, End{ 0xE74F6, "ShipKatariahDoorLoad01.nif", 172, 19, 172 }, wood),
		      "ship door load is not vertical");
	}
	constexpr Trial::Route front{ true, Inn::street, WhiterunTest::inn, WhiterunTest::front, 0x16072, 0x252C7 };
	Check(front.Matches(room), "R51 street to Bannered Mare");
	for (auto other : { Space{ true, false }, Space{ true, true }, Space{ false, false } })
		Check(!front.Matches(other), "no exterior or inconsistent room");
	for (auto field : { &Trial::Route::from, &Trial::Route::to, &Trial::Route::door,
	                   &Trial::Route::peer, &Trial::Route::base }) {
		auto wrong = front;
		wrong.*field = 0x16073u;
		Check(!wrong.Matches(room), "only the exact door, peer, base, room and world");
	}
	auto off = front;
	off.enabled = false;
	Check(!off.Matches(room), "opt out");
	Trial trial{};
	using Worlds = Trial::Worlds;
	constexpr Worlds initialWorlds{ 10, 20, 55.f, 62.f };
	constexpr Worlds now{ 10, 20, 55.f, 63.f };
	const float missing = std::numeric_limits<float>::quiet_NaN();
	Check(!trial.Take(now, true, true), "unarmed");
	for (auto invalid : { Worlds{}, Worlds{ 10, 10, 0, 0 }, Worlds{ 0, 20, 1, 1 },
	                      Worlds{ 10, 0, 1, 1 }, Worlds{ 10, 20, missing, 1 }, Worlds{ 10, 20, 1, missing } })
		Check(!trial.Arm(invalid), "require two distinct valid clocks");
	Check(trial.Arm(initialWorlds) && !trial.Take(initialWorlds, true, true) && !trial.Take(now, false, true) &&
	      !trial.Take(now, true, false) && trial.calls == 0, "same tick, still opening or loading");
	Check(trial.Take(now, true, true) && trial.Finish({ 10, 20, 55.05f, 63.f }) &&
	      !trial.Take({ 10, 20, 55.05f, 63.f }, true, true), "one call per host tick");
	Check(trial.Take({ 10, 20, 55.05f, 33.f }, true, true) &&
	      trial.Finish({ 10, 20, 55.1f, 33.f }) && trial.calls == 2, "host clock wrap is a new tick");
	for (auto changed : { Worlds{ 11, 20, 55.f, 63.f }, Worlds{ 10, 21, 55.f, 63.f },
	                      Worlds{ 10, 20, 55.05f, 63.f }, Worlds{ 10, 20, missing, 63.f } }) {
		Check(trial.Arm(initialWorlds) && !trial.Take(changed, true, true) && !trial.Take(now, true, true),
		      "changed world or independent room update stops this opening");
	}
	Check(trial.Arm(initialWorlds) && trial.Take(now, true, true) && !trial.Finish({ 11, 20, 56.f, 63.f }) &&
	      !trial.Take(now, true, true), "world changed during call");
	Check(trial.Arm(initialWorlds) && trial.calls == 0, "new opening starts fresh");
	trial.Stop("handover");
	Check(!trial.Take(now, true, true) && room.CanStep(false), "handover closes exception only");
	using Items = Trial::ItemCheck;
	using ItemAction = Trial::ItemAction;
	// R51 batch 1, first opening, pass 13. The two arrivals are still ahead.
	const Items spike{ 0, 29, 27466.9f };
	Check(spike.Decide(false) == ItemAction::stop && spike.Decide(true) == ItemAction::reportModel,
	      "R51 stops on the field sample, R52 reports it without stopping");
	for (const bool full : { false, true }) {
		Check(Items{ 1, 1, 80.f }.Decide(full) == ItemAction::proceed &&
		      Items{ 1, 0, 511.9f }.Decide(full) == ItemAction::proceed,
		      "one ordinary movement is not counted twice");
		Check(Items{ 2, 0, 64.f }.Decide(full) == ItemAction::stop &&
		      Items{ 1, 0, 512.f }.Decide(full) == ItemAction::stop &&
		      Items{ 1, 2, 80.f }.Decide(full) == ItemAction::stop &&
		      Items{ 1, 29, 27466.9f }.Decide(full) == ItemAction::stop,
		      "reference and mixed alarms still stop the room");
		Check(Items{ 0, 29, 27466.9f, true }.Decide(full) == ItemAction::stop &&
		      Items{ 0, 29, missing }.Decide(full) == ItemAction::stop &&
		      Items{ 0, 29, 27466.9f, false, true }.Decide(full) == ItemAction::stop &&
		      Items{ 0, 29, 27466.9f, false, false, false }.Decide(full) == ItemAction::stop,
		      "bad samples take precedence over the model alarm");
	}
	Check(Items{ 0, 2, 64.f }.Decide(true) == ItemAction::reportModel &&
	      Items{ 0, 1, 512.f }.Decide(true) == ItemAction::reportModel &&
	      Items{ 0, 1, 511.9f }.Decide(true) == ItemAction::proceed &&
	      Items{ 0, 2, 64.f }.Decide(false) == ItemAction::stop &&
	      Items{ 0, 1, 512.f }.Decide(false) == ItemAction::stop, "model-only alarm thresholds");
	for (const bool empty : { false, true }) {
		for (const bool fresh : { false, true }) {
			Trial control{};
			Check(control.Arm(initialWorlds) && trial.Arm(initialWorlds), "arm paired trials");
			Check(!trial.Take(now, false, empty, fresh) && !trial.busy, "opening is not a missed tick");
			Check(trial.Take(now, true, empty, fresh) == control.Take(now, true, empty && fresh),
			      "same admission as R52");
			Check(trial.queued == static_cast<unsigned>(!empty) && trial.stale == static_cast<unsigned>(empty && !fresh) &&
			      trial.queued + trial.stale == control.busy, "classify one blocker per frame");
			if (trial.busy) Check(trial.Take(now, true, true), "resume on the first safe tick");
			Check(trial.Finish({ 10, 20, 55.05f, 63.f }) && trial.calls == 1,
			      "no clock advance or extra call for a rejected tick");
		}
	}
	Check(trial.Arm(initialWorlds) && !trial.stale && !trial.queued, "no carry over on reopen");
	Check(trial.Arm(initialWorlds) && trial.Take(now, true, true) && !trial.Finish(now) &&
	      !trial.Take(now, true, true) && trial.same == 1, "no progress stops trial");
	Check(trial.Arm(initialWorlds), "can rearm after stopped trial");
	trial.calls = 1500;
	Check(!trial.Take(now, true, true) && trial.stop, "budget ends this view");
	LooseTrack item{ 1, 2 };
	Check(LooseTrack::Travel(item.data, {1, 1, 1, true}) < 0 &&
	      Near(LooseTrack::Travel(item.data, {1, 1, 65, true}), 64) &&
	      LooseTrack::Travel(item.data, {}) < 0 &&
	      LooseTrack::Travel(item.data, {1, 1, 66, true}) < 0, "missing item breaks continuity");
	Counts t{};
	Pass tag{ Cause::RemoteDepth, true, false };
	tag.Bound(t, true, true);
	tag.Issue(t);
	tag.Issue(t);
	tag = { Cause::HostInside, true, true };
	tag.Bound(t, true, true);
	tag.Issue(t);
	tag = { Cause::RemoteEdge, false, false };
	tag.Bound(t, true, false);
	tag = { Cause::None, true, true };
	tag.Issue(t);
	tag = {};
	tag.Issue(t);
	Check(t.planned == 3 && t.bound == 2 && t.failed == 1, "failed binds distinct from forwarded draws");
	Check(t.draws == 5 && t.empty == 3 && t.depth == 2 && t.host == 1 && !t.edge && !t.other, "multiple draws and restore");
	Check(t.sampled == 4 && t.wasEmpty == 3 && t.removed == 2 && t.added == 1, "paired transitions");
	std::printf("PASS FrameClip %d checks\n", tests);
}
