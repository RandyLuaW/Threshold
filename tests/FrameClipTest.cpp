#include "DoorwayCull.h"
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
	Check(TraderFace(48, 6.5f, 2.5f, .938f) && TraderFace(48, 6.5f, .54f, .9999f), "recorded R58 pair");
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
	Check(!Space{ true, false }.CanStep(false) && !Space{ false, true }.CanStep(true), "retain merged and exterior isolation");
	constexpr Space room{ false, true };
	using Trial = Portal::PreviewPhysics::InnStep;
	{
		// R73: dynamic GridBounds covers warm 3x3, cold 12-cell directional grids,
		// expanded 5x5 persistent scan, and broad prefilter across any worldspace.
		Trial::GridBounds warmGrid{};
		for (std::int32_t cx = 5; cx <= 7; ++cx)
			for (std::int32_t cy = -3; cy <= -1; ++cy)
				warmGrid.Include(cx, cy);
		Check(warmGrid.InsideGrid(20480.f, -12288.f) && !warmGrid.InsideGrid(32768.f, -1.f) &&
		      !warmGrid.InsideGrid(20480.f, 0.f) && !warmGrid.InsideGrid(20479.f, -6000.f),
		      "dynamic 3x3 grid bounds");
		Check(warmGrid.InsideExpanded(16384.f, -16384.f) && warmGrid.InsideExpanded(36863.f, 4095.f) &&
		      !warmGrid.InsideExpanded(16383.f, -6000.f) && !warmGrid.InsideExpanded(36864.f, -6000.f) &&
		      !warmGrid.InsideExpanded(25000.f, -16385.f) && !warmGrid.InsideExpanded(25000.f, 4096.f) &&
		      warmGrid.InsideBroad(12288.f, -20480.f) && !warmGrid.InsideBroad(12287.f, -6000.f),
		      "dynamic expanded 5x5 and broad prefilter bounds");
		Trial::GridBounds coldGrid = warmGrid;
		coldGrid.Include(8, -2);
		Check(coldGrid.InsideGrid(34000.f, -6000.f) && !warmGrid.InsideGrid(34000.f, -6000.f),
		      "cold forward-extended grid expands dynamic bounds cleanly");
		Trial::GridBounds emptyBounds{};
		Check(!emptyBounds.InsideGrid(0.f, 0.f) && !warmGrid.InsideGrid(std::numeric_limits<float>::quiet_NaN(), 0.f),
		      "uninitialized or NaN bounds reject");

		using Support = Trial::StreetSupport;
		const auto miss = std::numeric_limits<float>::quiet_NaN();
		Support empty{}, ok{}, bad{};
		Check(empty.Ready(), "empty rural/nighttime exterior grid (0 actors) admits cleanly");
		ok.Add(0, 0, -32.f);
		ok.Add(0, 96, 12.f);
		auto far = ok;
		far.Add(0, 0, miss);
		Check(ok.Ready() && !far.Ready() && far.remoteMiss == 1 && far.unknown == 1 && far.supported == 2,
		      "low-count unresolved distant foot still vetoes admission");
		{
			auto feet = ok;
			for (float dz : { 12.868f, 13.065914f, 17.115f, 19.217f, 20.f, 20.82f, 22.59f, 23.48f }) {
				Check(!Support::InRange(dz) && Support::InRange(dz, true), "only a verified fixed body allows a positive offset");
				feet.Add(42.f, 12.f, dz, true, true);
			}
			Check(feet.Ready() && feet.supported == 10 && !feet.high && Support::InRange(-32.f, true) &&
			      !Support::InRange(24.f, true) && !Support::InRange(24.01f, true) &&
			      !Support::InRange(12.01f, false) && !Support::InRange(-32.01f, true) &&
			      !Support::InRange(-48.61f, true) && !Support::InRange(-114.38f, true),
			      "verified fixed bodies match up=24 ray without relaxing lower bound or unverified ceiling");
			Support r64{};
			for (unsigned i = 0; i < 67; ++i) r64.Add(32.f * i, 0.f, i < 21 ? -2.f : miss, i < 16);
			Trial blocked{};
			Check(blocked.Arm({ 1, 2, 40.0498924f, 60.f }) && r64.supported == 21 && !r64.localMiss &&
			      r64.unknown == 46 && r64.remoteMiss == 46 &&
			      !blocked.TakeStreet({ 1, 2, 40.0498924f, 60.03f }, true, r64) && !blocked.calls,
			      "R64 missing-floor grid still waits before the first step");
		}
		{
			Check(Support::PreAirSupported(true, 0.977f, -34.307655f, true),
			      "actor above verified fixed floor qualifies as preAir");
			Check(Support::PreAirSupported(true, 0.70f, -104.34f, true) &&
			      Support::PreAirSupported(true, 1.f, -36.29f, true) &&
			      Support::PreAirSupported(true, 1.f, -56.18f, true),
			      "Solitude FE11B56C/7E0C2CDA above flat verified floor qualify regardless of state");
			Check(!Support::PreAirSupported(false, 1.f, -181.86f, false) &&
			      !Support::PreAirSupported(false, 1.f, -181.86f, true),
			      "terrain hit never qualifies as preAir");
			Check(!Support::PreAirSupported(true, 1.f, -40.f, false),
			      "unverified surface never qualifies as preAir");
			Check(!Support::PreAirSupported(true, 0.69f, -40.f, true),
			      "steep surface never qualifies as preAir");
			Check(!Support::PreAirSupported(true, 1.f, miss, true),
			      "missing ray never qualifies as preAir");
			Check(!Support::PreAirSupported(true, 1.f, -32.f, true) &&
			      !Support::PreAirSupported(true, 1.f, -320.01f, true),
			      "in-range or too-deep height rejected by preAir");
			const float floorZ = -2783.66f;
			Check(Support::SafeDrop(floorZ + 104.34f, floorZ, true, floorZ) &&
			      Support::SafeDrop(floorZ + 104.34f, floorZ - 16.f, true, floorZ) &&
			      !Support::SafeDrop(floorZ + 104.34f, floorZ - 16.01f, true, floorZ) &&
			      !Support::SafeDrop(floorZ + 104.34f, floorZ, true, miss) &&
			      !Support::SafeDrop(floorZ + 104.34f, floorZ, false, floorZ) &&
			      Support::SafeDrop(floorZ + 47.9f, floorZ, false, floorZ),
			      "preAir drop guard permits landing on floorZ and blocks tunneling");
		}
		bad.Add(-300, 0, -33.f);
		bad.Add(300, 0, 13.f);
		bad.Add(miss, 0, 0);
		Check(bad.checked == 3 && !bad.supported && !bad.Ready() && bad.low == 1 && bad.high == 1 &&
		      bad.unknown == 1, "out-of-band surfaces and missing data cannot establish support");
		Check(Support::Paved(true, .70f, -32.f) && Support::Paved(true, 1.f, 12.f) &&
		      !Support::Paved(false, 1.f, 0.f) && !Support::Paved(true, .69f, 0.f) &&
		      !Support::Paved(true, 1.f, -111.12f) && !Support::Paved(true, 1.f, -169.01f) &&
		      !Support::Paved(true, 1.f, miss), "structural layer, slope and local height are all required");
		{
			using Body = Trial::StreetBody;
			const Body candidate{ true, true, true, true, true };
			Check(candidate.CanAdd(), "borrowed detached fixed collision");
			for (auto field : { &Body::enabledStat, &Body::held, &Body::borrowed, &Body::fixedStatic, &Body::detached }) {
				auto excluded = candidate;
				excluded.*field = false;
				Check(!excluded.CanAdd(), "never move an unrelated, unborrowed, transparent or attached body");
			}
			for (unsigned mask = 0; mask < 16; ++mask)
				Check(Body::CanRemove(mask & 1, mask & 2, mask & 4, mask & 8) == (mask == 15),
				      "only remove the same instance added to this preview world");
		}
		Trial live{};
		Check(live.Arm({ 1, 2, 34.303318f, 37.8f }) && !live.TakeStreet({ 1, 2, 34.303318f, 38.f }, true, bad) &&
		      !live.TakeStreet({ 1, 2, 34.303318f, 38.1f }, false, ok) && live.calls == 0 &&
		      live.queued == 1 && live.stale == 1, "before first step, missing contacts and pending queue wait independently");
		for (unsigned total : { 64u, 66u, 69u }) {
			const unsigned hits = total == 64 ? 9u : 10u;
			Support replay{};
			for (unsigned i = 0; i < total; ++i)
				replay.Add(i * 24.f, 0, i < total - hits ? miss : -2.f);
			Trial gate{};
			Check(gate.Arm({ 1, 2, 34.303318f, 37.8f }) &&
			      replay.checked == total && replay.supported == hits && replay.remoteMiss == total - hits &&
			      !gate.TakeStreet({ 1, 2, 34.303318f, 38.3f }, true, replay) && !gate.calls,
			      "Layer 1 pre-first-step still rejects incomplete floor coverage");
		}
		{
			Support clear{};
			for (unsigned i = 0; i < 64; ++i) clear.Add(i * 24.f, 0, -2.f);
			Check(live.TakeStreet({ 1, 2, 34.303318f, 38.3f }, true, clear) &&
			      live.Finish({ 1, 2, 34.353318f, 38.3f }) &&
			      !live.TakeStreet(live.last, true, clear) && live.calls == 1,
			      "first step admits full coverage and rejects duplicate host tick");
			Check(!live.TakeStreet({ 1, 2, live.last.roomEnd, 38.4f }, false, {}) && live.calls == 1,
			      "Layer 2 still pauses when cell queue is busy");
			Check(live.TakeStreet({ 1, 2, live.last.roomEnd, 38.5f }, true, far) &&
			      live.Finish({ 1, 2, live.last.roomEnd + .05f, 38.5f }) && live.calls == 2,
			      "Layer 2 does not deadlock on a distant needle-ray miss after admission");
			auto lost = ok;
			lost.Add(25603.4f, -7596.8f, -36.f, true);
			Check(live.TakeStreet({ 1, 2, live.last.roomEnd, 38.6f }, true, lost) &&
			      live.Finish({ 1, 2, live.last.roomEnd + .05f, 38.6f }) && live.calls == 3 && live.forward == 3,
			      "Layer 2 does not deadlock on a transient local bevel after admission");
			Check(Support::VerifiedBevel(true, true, -7.76f) && Support::VerifiedBevel(true, true, 23.48f) &&
			      !Support::VerifiedBevel(false, true, -7.76f) && !Support::VerifiedBevel(true, false, -7.76f) &&
			      !Support::VerifiedBevel(true, true, -32.01f) && !Support::VerifiedBevel(true, true, 24.f) &&
			      !Support::VerifiedBevel(true, true, miss),
			      "verified bevel accepts only in-range fixed STAT and rejects terrain or drops");
			Check(Support::ResetPeak(false, true, 32.1f) && !Support::ResetPeak(false, true, 32.f) &&
			      !Support::ResetPeak(false, false, 64.f) && Support::ResetPeak(false, false, 96.1f) &&
			      !Support::ResetPeak(true, true, 200.f) && !Support::ResetPeak(false, true, miss),
			      "grounded stair descent resets peak at 32 units while falling or preAir never resets early");
			Support q1{};
			for (unsigned i = 0; i < 67; ++i) q1.Add(i * 24.f, 0.f, -2.f);
			q1.Add(29035.f, -3911.f, miss, false);
			Support q2 = q1;
			q2.Add(29100.f, -3911.f, miss, false);
			Support q3 = q2;
			q3.Add(29150.f, -3911.f, miss, false);
			Support qLocalVoid = q1;
			qLocalVoid.Add(25603.4f, -7596.8f, miss, true);
			Support qLocalQuirk{};
			for (unsigned i = 0; i < 67; ++i) qLocalQuirk.Add(i * 24.f, 0.f, -2.f);
			qLocalQuirk.Add(25603.4f, -7596.8f, -36.f, true);
			Support qSmallVoid{};
			for (unsigned i = 0; i < 37; ++i) qSmallVoid.Add(i * 24.f, 0.f, -2.f);
			qSmallVoid.Add(0.f, 0.f, miss, false);
			qSmallVoid.Add(0.f, 0.f, miss, false);
			Support qSmallTown{};
			for (unsigned i = 0; i < 9; ++i) qSmallTown.Add(i * 24.f, 0.f, -2.f);
			qSmallTown.Add(0.f, 0.f, -36.f, true);
			Support qSmallTownVoid{};
			for (unsigned i = 0; i < 9; ++i) qSmallTownVoid.Add(i * 24.f, 0.f, -2.f);
			qSmallTownVoid.Add(0.f, 0.f, miss, false);
			Check(q1.Ready() && q2.Ready() && !q3.Ready() && !qLocalVoid.Ready() && qLocalQuirk.Ready() &&
			      !qSmallVoid.Ready() && qSmallTown.Ready() && !qSmallTownVoid.Ready(),
			      "universal Layer 1 quorum blocks doorway voids and missing-floor grids while tolerating 1-2 quirks");
			Trial warm{};
			Check(warm.Arm({ 1, 2, 10.f, 20.f }) && warm.TakeStreet({ 1, 2, 10.f, 20.05f }, true, q1, true) &&
			      warm.Finish({ 1, 2, 10.05f, 20.05f }), "unbounded stepping admits quorum");
			warm.calls = 1500;
			Check(warm.TakeStreet({ 1, 2, 10.05f, 20.1f }, true, {}, true) &&
			      warm.Finish({ 1, 2, 10.1f, 20.1f }) && warm.calls == 1501 &&
			      !warm.TakeStreet({ 1, 2, 10.1f, 20.15f }, true, {}, false) && warm.stop != nullptr,
			      "unbounded stepping runs past 1500 while bounded call still stops on budget");
			Check(Support::LedgeDropSupported(false, 47.4f, true, 0.963f, -101.0f, true, -2584.37f, -2655.51f) &&
			      Support::LedgeDropSupported(false, 18.0f, true, 0.99f, 2.0f, true, -2584.0f, -2644.0f) &&
			      !Support::LedgeDropSupported(true, 47.4f, true, 0.963f, -101.0f, true, -2584.37f, -2655.51f) &&
			      !Support::LedgeDropSupported(false, 0.5f, true, 0.963f, -101.0f, true, -2584.37f, -2655.51f) &&
			      !Support::LedgeDropSupported(false, 47.4f, false, 0.963f, -101.0f, true, -2584.37f, -2655.51f) &&
			      !Support::LedgeDropSupported(false, 47.4f, true, 0.963f, -101.0f, false, -2584.37f, -2655.51f) &&
			      !Support::LedgeDropSupported(false, 47.4f, true, 0.50f, -101.0f, true, -2584.37f, -2655.51f) &&
			      !Support::LedgeDropSupported(false, 47.4f, true, 0.963f, -200.0f, true, -2584.37f, -2655.51f) &&
			      !Support::LedgeDropSupported(false, 47.4f, true, 0.963f, -260.0f, true, -2584.37f, -2655.51f) &&
			      !Support::LedgeDropSupported(false, 47.4f, true, 0.963f, 25.0f, true, -2584.37f, -2655.51f) &&
			      !Support::LedgeDropSupported(false, 47.4f, true, 0.963f, miss, true, -2584.37f, -2655.51f),
			      "LedgeDropSupported accepts verified fixed terrace drops <=256 and rejects chained/vertical/terrain/steep/cliff/NaN drops");
			// R76 multi-door same-destination regression (Bannered Mare back door 0x0005D6A5 pre-attach -> front door 0x00016072 open).
			using Route = Trial::MergedDoorRoute;
			Trial::GridBounds whiterun{};
			whiterun.Include(5, -3);
			whiterun.Include(7, -1);
			Check(whiterun.InsideGrid(25724.f, -7631.f) && !whiterun.InsideGrid(0.f, 0.f),
			      "Whiterun front exit (0x0001A6F4) lies inside held (6,-2) 3x3 exterior grid");
			const Route mareFrontStart{ true, true, 0x00016072u, 0x00016072u, 0x00016072u, true, true, true };
			const Route mareFrontStep{ true, true, 0x00016072u, 0x00016072u, 0u, true, true, true };
			Check(mareFrontStart.Valid() && mareFrontStep.Valid(),
			      "sibling exterior door targeting held grid passes MergedDoorRoute on Start and Step");
			Check(!Route{ false, true, 0x00016072u, 0x00016072u, 0x00016072u, true, true, true }.Valid() &&
			      !Route{ true, false, 0x00016072u, 0x00016072u, 0x00016072u, true, true, true }.Valid() &&
			      !Route{ true, true, 0u, 0u, 0u, true, true, true }.Valid() &&
			      !Route{ true, true, 0x00016072u, 0x0005D6A5u, 0x00016072u, true, true, true }.Valid() &&
			      !Route{ true, true, 0x00016072u, 0x00016072u, 0x0005D6A5u, true, true, true }.Valid() &&
			      !Route{ true, true, 0x00016072u, 0x00016072u, 0x00016072u, false, true, true }.Valid() &&
			      !Route{ true, true, 0x00016072u, 0x00016072u, 0x00016072u, true, false, true }.Valid() &&
			      !Route{ true, true, 0x00016072u, 0x00016072u, 0x00016072u, true, true, false }.Valid(),
			      "MergedDoorRoute rejects invalid base/mapping/door-mismatch/host/peer/target");
			Check(Trial::CanRetargetHeldDoor(true, false, 0x0005D6A5u, 0x00016072u) &&
			      Trial::CanRetargetHeldDoor(true, false, 0x0005D6A4u, 0x0001A6F4u) &&
			      !Trial::CanRetargetHeldDoor(false, false, 0x0005D6A5u, 0x00016072u) &&
			      !Trial::CanRetargetHeldDoor(true, true, 0x0005D6A5u, 0x00016072u) &&
			      !Trial::CanRetargetHeldDoor(true, false, 0x00016072u, 0x00016072u) &&
			      !Trial::CanRetargetHeldDoor(true, false, 0x0005D6A5u, 0u),
			      "CanRetargetHeldDoor switches sibling doors while protecting city gates and unchanged doors");
		}
		Check(Support::AcrossEdge(miss, -6.f, 6.f) == 0.f, "paired contacts across a seam");
		Check(!Support::InRange(Support::AcrossEdge(miss, -7.f, 6.f)) &&
		      !Support::InRange(Support::AcrossEdge(miss, miss, 1.f)) &&
		      !Support::InRange(Support::AcrossEdge(-34.f, 0.f, 0.f)), "edge needs both contacts and cannot mask a drop");
		Check(!Support::SafeHeight(-3393.20f, -3504.32f) && !Support::SafeHeight(-3268.57f, -3437.58f),
		      "both R62 drops remain stop conditions");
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
	Check(trial.Take(now, true, true, true, true) && trial.Finish({ 10, 20, 55.05f, 63.f }) && trial.calls == 1501 &&
	      !trial.Take({ 10, 20, 55.05f, 64.f }, true, true, true, false) && trial.stop,
	      "unbounded room stepping runs past 1500 while bounded call still stops on budget");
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
	{
		using namespace Portal::DoorwayCull;
		// Helper: construct a 90-deg horizontal & vertical perspective camera frustum in world space.
		auto makeRawFrustum = [](Vec3 eye, Vec3 fwd, Vec3 right, Vec3 up, double fNear, double fFar, double sign) {
			std::array<RawNiPlane, 6> raw{};
			auto pack = [sign](Vec3 n, Vec3 pt) -> RawNiPlane {
				const double len = std::sqrt(Dot(n, n));
				n = n * (1.0 / len);
				// If sign == -1 (NetImmerse): dot(n,p) - constant >= 0 => constant = dot(n, pt).
				// If sign == +1: dot(n,p) + constant >= 0 => constant = -dot(n, pt).
				return { n.x, n.y, n.z, -sign * Dot(n, pt) };
			};
			raw[0] = pack(fwd, eye + fwd * fNear);                  // kNear
			raw[1] = pack(fwd * -1.0, eye + fwd * fFar);            // kFar
			raw[2] = pack(fwd + right, eye);                        // kLeft (inward normal points +right,+fwd)
			raw[3] = pack(fwd - right, eye);                        // kRight
			raw[4] = pack(fwd - up, eye);                           // kTop
			raw[5] = pack(fwd + up, eye);                           // kBottom
			return raw;
		};
		const Aperture door{
			{ 100.0, 200.0, 0.0 },
			{ 0.0, 1.0, 0.0 },
			{ 1.0, 0.0, 0.0 },
			{ 0.0, 0.0, 1.0 },
			60.0, 96.0
		};
		const Vec3 eye{ 100.0, 0.0, 0.0 }; // 200 units on host side (eyeDist = -200)
		// 1. Self-verification of NetImmerse (-1) and flipped (+1) plane constant conventions, plus rejections.
		const auto rawFwd = makeRawFrustum(eye, { 0, 1, 0 }, { 1, 0, 0 }, { 0, 0, 1 }, 15.0, 10000.0, -1.0);
		const auto frFwd = CameraFrustum::BuildAndVerify(rawFwd, 0x3Fu, eye, { 0, 1, 0 }, 15.0, 10000.0, false);
		Check(frFwd.verified, "standard NetImmerse perspective frustum verifies");
		const auto rawPlus = makeRawFrustum(eye, { 0, 1, 0 }, { 1, 0, 0 }, { 0, 0, 1 }, 15.0, 10000.0, 1.0);
		const auto frPlus = CameraFrustum::BuildAndVerify(rawPlus, 0x3Fu, eye, { 0, 1, 0 }, 15.0, 10000.0, false);
		Check(frPlus.verified, "alternate sign perspective frustum verifies");
		Check(!CameraFrustum::BuildAndVerify(rawFwd, 0x3Fu, eye, { 0, 1, 0 }, 15.0, 10000.0, true).verified,
		      "orthographic frustum conservatively rejected");
		Check(!CameraFrustum::BuildAndVerify(rawFwd, 0x3Eu, eye, { 0, 1, 0 }, 15.0, 10000.0, false).verified,
		      "missing near plane conservatively rejected");
		auto rawBad = rawFwd;
		rawBad[2].constant += 50.0; // side plane no longer passes through eye
		Check(!CameraFrustum::BuildAndVerify(rawBad, 0x3Fu, eye, { 0, 1, 0 }, 15.0, 10000.0, false).verified,
		      "corrupted side plane rejected");
		// R77b: outward-facing NiPlane convention (normals negated, constant = dot(n_out, p0)) must also verify.
		auto rawOutward = rawFwd;
		for (auto& p : rawOutward) {
			p.nx = -p.nx;
			p.ny = -p.ny;
			p.nz = -p.nz;
			p.constant = -p.constant;
		}
		const auto frOutward = CameraFrustum::BuildAndVerify(rawOutward, 0x3Fu, eye, { 0, 1, 0 }, 15.0, 10000.0, false);
		Check(frOutward.verified && ApertureInCameraFrustum(frOutward, door, eye),
		      "outward-facing NiPlane convention auto-verifies");
		// R77b: camera at world origin (0,0,0) still uniquely pins plane signs via kNear SignedDist(eye) == -fNear.
		const Vec3 originEye{ 0.0, 0.0, 0.0 };
		const auto rawOrigin = makeRawFrustum(originEye, { 0, 1, 0 }, { 1, 0, 0 }, { 0, 0, 1 }, 15.0, 10000.0, -1.0);
		const auto frOrigin = CameraFrustum::BuildAndVerify(rawOrigin, 0x3Fu, originEye, { 0, 1, 0 }, 15.0, 10000.0, false);
		Check(frOrigin.verified, "camera at world origin pins kNear sign uniquely");
		// R77b: degenerate/infinite kFar plane (e.g. reverse-Z) drops only bit 1 and still verifies 5 planes.
		auto rawNoFar = rawFwd;
		rawNoFar[1] = { 0.0, 0.0, 0.0, 0.0 };
		const auto frNoFar = CameraFrustum::BuildAndVerify(rawNoFar, 0x3Fu, eye, { 0, 1, 0 }, 15.0, 10000.0, false);
		Check(frNoFar.verified && (frNoFar.activeMask & (1u << 1)) == 0u &&
		      ApertureInCameraFrustum(frNoFar, door, eye),
		      "degenerate kFar plane drops bit 1 without invalidating frustum");

		// 2. Layer 1 whole-doorway frustum culling checks.
		Check(ApertureInCameraFrustum(frFwd, door, eye), "looking straight at doorway is visible");
		const auto rawBack = makeRawFrustum(eye, { 0, -1, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, 15.0, 10000.0, -1.0);
		const auto frBack = CameraFrustum::BuildAndVerify(rawBack, 0x3Fu, eye, { 0, -1, 0 }, 15.0, 10000.0, false);
		Check(frBack.verified && !ApertureInCameraFrustum(frBack, door, eye), "looking 180 deg away culls doorway");
		const auto rawSide = makeRawFrustum(eye, { 1, 0, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, 15.0, 10000.0, -1.0);
		const auto frSide = CameraFrustum::BuildAndVerify(rawSide, 0x3Fu, eye, { 1, 0, 0 }, 15.0, 10000.0, false);
		Check(frSide.verified && !ApertureInCameraFrustum(frSide, door, eye), "looking 90 deg sideways culls doorway");
		const auto rawUp = makeRawFrustum(eye, { 0, 0, 1 }, { 1, 0, 0 }, { 0, -1, 0 }, 15.0, 10000.0, -1.0);
		const auto frUp = CameraFrustum::BuildAndVerify(rawUp, 0x3Fu, eye, { 0, 0, 1 }, 15.0, 10000.0, false);
		Check(frUp.verified && !ApertureInCameraFrustum(frUp, door, eye), "looking straight up culls doorway");
		// Partial edge peek: rotate ~55 deg right so left corner (x=40-12=28, y=200) is still inside kLeft.
		const double ang = 55.0 * std::numbers::pi / 180.0;
		const Vec3   fPeek{ std::sin(ang), std::cos(ang), 0.0 };
		const Vec3   rPeek{ std::cos(ang), -std::sin(ang), 0.0 };
		const auto   rawPeek = makeRawFrustum(eye, fPeek, rPeek, { 0, 0, 1 }, 15.0, 10000.0, -1.0);
		const auto   frPeek = CameraFrustum::BuildAndVerify(rawPeek, 0x3Fu, eye, fPeek, 15.0, 10000.0, false);
		Check(frPeek.verified && ApertureInCameraFrustum(frPeek, door, eye), "doorway corner peeking at FOV edge stays visible");
		// Giant doorway filling >100% of screen: all 4 corners lie outside opposite planes -> MUST stay visible!
		const Aperture giant{ { 100.0, 200.0, 0.0 }, { 0, 1, 0 }, { 1, 0, 0 }, { 0, 0, 1 }, 500.0, 500.0 };
		Check(ApertureInCameraFrustum(frFwd, giant, eye), "giant doorway spanning beyond all 4 FOV edges stays visible");
		// Near-eye guard: standing 10 units from doorway turning away MUST stay visible.
		const Vec3 nearEye{ 100.0, 190.0, 0.0 };
		const auto rawNearBack = makeRawFrustum(nearEye, { 0, -1, 0 }, { -1, 0, 0 }, { 0, 0, 1 }, 15.0, 10000.0, -1.0);
		const auto frNearBack = CameraFrustum::BuildAndVerify(rawNearBack, 0x3Fu, nearEye, { 0, -1, 0 }, 15.0, 10000.0, false);
		Check(frNearBack.verified && ApertureInCameraFrustum(frNearBack, door, nearEye), "near-eye guard prevents threshold culling");
		Check(ApertureInCameraFrustum(CameraFrustum{}, door, eye), "unverified frustum stays conservatively visible");

		// 3. Layer 2 conservative 5-plane doorway sub-frustum sphere culling checks.
		Plane sub[5]{};
		Check(!BuildConservativeDoorwayPlanes(door, nearEye, sub), "near-eye guard disables Layer 2 sub-frustum");
		Check(BuildConservativeDoorwayPlanes(door, eye, sub), "conservative 5 doorway planes build cleanly");
		Check(!SphereOutsideDoorway(sub, { 100.0, 400.0, 0.0 }, 40.0), "sphere directly behind doorway stays visible");
		Check(SphereOutsideDoorway(sub, { 600.0, 300.0, 0.0 }, 40.0), "sphere behind right wall is early-culled");
		Check(SphereOutsideDoorway(sub, { -400.0, 300.0, 0.0 }, 40.0), "sphere behind left wall is early-culled");
		Check(SphereOutsideDoorway(sub, { 100.0, 100.0, 0.0 }, 40.0), "sphere strictly on host side is early-culled");
		// Grazing edge: at y=400 (2x doorway distance), expanded halfWidth = (60+4)*2 = 128 => x=228 is edge.
		// Sphere at x=230 with r=10 + minMargin=8 overlaps the padded plane and must NOT be early-culled!
		Check(!SphereOutsideDoorway(sub, { 230.0, 400.0, 0.0 }, 10.0), "sphere grazing doorway edge passes through to GPU DoorClip");
		// R77b: 64u shadow cushion keeps near-threshold shadow casters while still culling far back rooms.
		Check(!SphereOutsideDoorway(sub, { 260.0, 400.0, 0.0 }, 20.0, 64.0, 0.08),
		      "wide shadow cushion preserves near-edge shadow casters");
		Check(SphereOutsideDoorway(sub, { 600.0, 300.0, 0.0 }, 40.0, 64.0, 0.08),
		      "wide shadow cushion still culls deep off-cone interior room");
		Check(!SphereOutsideDoorway(sub, { 600.0, 300.0, 0.0 }, 0.0) &&
		      !SphereOutsideDoorway(sub, { 600.0, 300.0, 0.0 }, -5.0) &&
		      !SphereOutsideDoorway(sub, { 600.0, 300.0, 0.0 }, missing) &&
		      !SphereOutsideDoorway(sub, { 600.0, 300.0, 0.0 }, 60000.0),
		      "invalid/zero/NaN/huge bounds are never early-culled");
	}
	std::printf("PASS FrameClip %d checks\n", tests);
}
