#include "MotionProbe.h"
#include "WeatherPolicy.h"
#include <iostream>
#include "MotionReadback.h"
#include "DoorSwitch.h"
#include "CityGate.h"
#include "GateRecovery.h"
#include "GateFallback.h"
#include "GatePreview.h"
#include "InteriorActors.h"
#include "PreviewPhysics.h"
#include "GateVisibility.h"
#include "ColdStatics.h"
#include "SceneryTrace.h"
#include "AttachmentTrace.h"
#include "BorrowedRecovery.h"
#include "MotionSlots.h"
#include <array>
#include <spdlog/spdlog.h>
#include <spdlog/sinks/ostream_sink.h>
#include <sstream>
#include <string>
#include <string_view>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <thread>
#include <vector>

using namespace Portal::MotionProbe;
using Microsoft::WRL::ComPtr;
#define CHECK(e) do { if (!(e)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #e); std::exit(1); } } while (false)

struct Device
{
	ComPtr<ID3D11Device> dev;
	ComPtr<ID3D11DeviceContext> ctx;
	HRESULT Create(D3D_DRIVER_TYPE type)
	{
		return D3D11CreateDevice(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, dev.GetAddressOf(), nullptr, ctx.GetAddressOf());
	}
	ComPtr<ID3D11Texture2D> Source(DXGI_FORMAT fmt, const void* data, UINT stride)
	{
		D3D11_TEXTURE2D_DESC d{};
		d.Width = 640;
		d.Height = 360;
		d.ArraySize = d.MipLevels = d.SampleDesc.Count = 1;
		d.Format = fmt;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		const D3D11_SUBRESOURCE_DATA initial{ data, stride, 0 };
		ComPtr<ID3D11Texture2D> texture;
		CHECK(dev->CreateTexture2D(&d, &initial, texture.GetAddressOf()) == S_OK);
		return texture;
	}
};

Stats Read(Device& d, Transfer& t)
{
	Stats s{};
	// Only the offline runner flushes. It has no Present to submit the GPU work.
	d.ctx->Flush();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	HRESULT hr;
	do {
		hr = t.Poll(d.ctx.Get(), s);
		CHECK(std::chrono::steady_clock::now() < deadline);
		if (hr == S_FALSE) std::this_thread::yield();
	} while (hr == S_FALSE);
	CHECK(hr == S_OK && !t.pending && s.finite + s.bad == 7680);
	return s;
}

void Run(Device& d, Device& other)
{
	Transfer t;
	Stats unused{};
	auto* ctx = d.ctx.Get();
	const Region region{ 320, 180 };
	constexpr auto rg = DXGI_FORMAT_R16G16_FLOAT;
	// Known half bit patterns, with a poisoned border outside the active region.
	std::vector<std::uint32_t> data(640 * 360, 0x7E007E00u);
	for (unsigned y = 0; y < 180; ++y) {
		for (unsigned x = 0; x < 320; ++x) data[640 * y + x] = 0;
	}
	data[90 * 640 + 160] = 0xB8003C00; // (1, -0.5) => (320,-90)
	data[30 * 640 + 32] = 0x00003400;  // (0.25, 0)
	data[150 * 640 + 288] = 0x7C000000;
	data[30 * 640 + 33] = 0x00007E00;
	data[90 * 640 + 161] = 0x80000001; // half subnormal, negative zero
	auto a = d.Source(rg, data.data(), 640 * 4);
	CHECK(t.Poll(ctx, unused) == E_INVALIDARG);
	CHECK(std::string_view(t.pollOp) == "mapContext");
	CHECK(t.Queue(nullptr, a.Get(), rg, region) == E_INVALIDARG);
	CHECK(t.Queue(ctx, nullptr, rg, region) == E_INVALIDARG);
	CHECK(t.Queue(ctx, a.Get(), rg, { 159, 47 }) == E_INVALIDARG);
	CHECK(t.Queue(ctx, a.Get(), rg, { 641, 360 }) == E_INVALIDARG);
	CHECK(t.Queue(other.ctx.Get(), a.Get(), rg, region) == DXGI_ERROR_INVALID_CALL);
	ComPtr<ID3D11DeviceContext> deferred;
	CHECK(d.dev->CreateDeferredContext(0, deferred.GetAddressOf()) == S_OK);
	CHECK(t.Queue(deferred.Get(), a.Get(), rg, region) == E_INVALIDARG);
	CHECK(t.Queue(ctx, a.Get(), rg, region) == S_OK);
	CHECK(t.Queue(ctx, a.Get(), rg, region) == DXGI_ERROR_WAS_STILL_DRAWING);
	CHECK(t.Poll(other.ctx.Get(), unused) == DXGI_ERROR_INVALID_CALL && t.pending);
	CHECK(std::string_view(t.pollOp) == "mapDevice");
	const auto first = Read(d, t);
	CHECK(std::string_view(t.pollOp) == "ok");
	CHECK(first.finite == 7678 && first.zero == 7675 && first.bad == 2);
	CHECK(first.over1 == 2 && first.over16 == 2 && first.over64 == 2 && first.overScreen == 1 && first.centerOver16 == 1);
	CHECK(first.peakX == 160 && first.peakY == 90 && first.peakU == 1 && first.peakV == -0.5f);
	CHECK(first.badX == 33 && first.badY == 30 && std::abs(first.maxPixels - std::sqrt(110500.0)) < 0.000001);
	CHECK(t.Queue(ctx, a.Get(), rg, region) == S_OK && Read(d, t).hash == first.hash);
	auto family = d.Source(DXGI_FORMAT_R16G16_TYPELESS, data.data(), 640 * 4);
	CHECK(t.Queue(ctx, family.Get(), DXGI_FORMAT_UNKNOWN, region) == DXGI_ERROR_UNSUPPORTED);
	CHECK(t.Queue(ctx, family.Get(), rg, region) == S_OK && Read(d, t).hash == first.hash);
	auto wrong = d.Source(DXGI_FORMAT_R8G8B8A8_UNORM, data.data(), 640 * 4);
	CHECK(t.Queue(ctx, wrong.Get(), rg, region) == DXGI_ERROR_UNSUPPORTED);
	std::vector<float> fp(640 * 360 * 4, 0);
	fp[0] = -0.5f;
	fp[1] = 0.25f;
	fp[2] = std::numeric_limits<float>::quiet_NaN();
	for (auto fmt : { DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT }) {
		const bool rgba = fmt == DXGI_FORMAT_R32G32B32A32_FLOAT;
		auto f = d.Source(fmt, fp.data(), 640 * (rgba ? 16 : 8));
		CHECK(t.Queue(ctx, f.Get(), fmt, { 160, 48 }) == S_OK);
		const auto s = Read(d, t);
		CHECK(s.peakX == 0 && s.peakY == 0 && s.bad == (rgba ? 0u : 1u) && s.over64 == 1);
		CHECK(s.peakU == -0.5f && s.peakV == 0.25f && s.hash != first.hash);
	}
	std::vector<std::uint64_t> rgba16(640 * 360, 0x7C007E0000000000ull);
	auto z = other.Source(DXGI_FORMAT_R16G16B16A16_FLOAT, rgba16.data(), 640 * 8);
	CHECK(t.Queue(other.ctx.Get(), z.Get(), DXGI_FORMAT_UNKNOWN, region) == S_OK);
	const auto clean = Read(other, t);
	CHECK(clean.finite == 7680 && clean.zero == 7680 && clean.maxPixels == 0 && clean.bad == 0);
	CHECK(t.Queue(ctx, a.Get(), rg, { 640, 360 }) == S_OK);
	const auto full = Read(d, t);
	CHECK(full.bad > 3000 && full.hash != first.hash);
	std::printf("PASS: samples=%u finite=%u zero=%u bad=%u peak=(%u,%u) px=%.3f borderBad=%u\n", kSamples, first.finite, first.zero, first.bad, first.peakX, first.peakY, first.maxPixels, full.bad);
}

namespace Portal::MotionProbe
{
	Source testSource;
	Source RendererSource() { return testSource; }
}

void TestBorrowedRecovery()
{
	using namespace Portal::BorrowedRecovery;
	Pending pending;
	const Portal::ColdStatics::Cut cold{ true, true, true, false };
	const Model bridge{ 0x3C, 0x95FC, 0x6A167, 0x6A166, Kind::Activator,
		{ 4, -2 }, 18095.95f, -5330.47f, -3802.04f, 0x1234 };
	for (unsigned bits = 0; bits < 32; ++bits) {
		Portal::ColdStatics::Cut cut{ bool(bits & 1), bool(bits & 2), bool(bits & 4), bool(bits & 8) };
		CHECK(pending.Begin(3, 0x3C, 0x95FC, cut, bool(bits & 16), 8) == (bits == 23));
	}
	CHECK(pending.Begin(3, 0x3C, 0x95FC, cold, true, 6));
	pending.Confirm(bridge, false, bridge.root);
	pending.Confirm(bridge, true, 0);
	pending.Confirm(bridge, true, 0x9876);
	CHECK(pending.rows.empty());
	for (Kind kind : { Kind::Activator, Kind::Movable, Kind::Furniture, Kind::Container, Kind::Flora, Kind::Door }) {
		auto item = bridge;
		item.kind = kind;
		item.ref += static_cast<unsigned>(kind) - 1;
		pending.Confirm(item, true, item.root);
	}
	auto out = pending.Take(0x3C, 0x95FC, true);
	CHECK(out.size() == 6 && out.front() == bridge);
	CHECK(pending.Take(0x3C, 0x95FC, true).empty());
	CHECK(bridge.Matches(bridge, true, false));
	CHECK(!bridge.Matches(bridge, true, true) && !bridge.Matches(bridge, false, false));
	for (int i = 0; i < 9; ++i) {
		auto other = bridge;
		switch (i) {
		case 0: other.ref = 0x17055; break;
		case 1: ++other.base; break;
		case 2: ++other.root; break;
		case 3: ++other.cell; break;
		case 4: ++other.world; break;
		case 5: other.kind = Kind::None; break;
		case 6: other.x += 1.0f; break;
		case 7: other.z = std::numeric_limits<float>::infinity(); break;
		case 8: ++other.grid.x; break;
		}
		CHECK(!bridge.Matches(other, true, false));
	}
	for (int i = 0; i < 4; ++i) {
		CHECK(pending.Begin(3, 0x3C, 0x95FC, cold, true, 1));
		pending.Confirm(bridge, true, bridge.root);
		if (i == 3) CHECK(pending.Begin(4, 0x3C, 0x95FC, cold, true, 1));
		CHECK(pending.Take(i == 0 ? 0x1A26F : 0x3C, i == 1 ? 0x95FD : 0x95FC, i != 2).empty());
		CHECK(pending.Take(0x3C, 0x95FC, true).empty());
	}
	std::printf("BorrowedRecovery PASS: 32 cut modes, six classes, Save2263 bridge, identity, stale batch, one shot\n");
}

void TestAttachmentTrace()
{
	using namespace Portal::AttachmentTrace;
	Batch batch;
	batch.rows.reserve(2);
	Entry item{ 1, 2, 3, { 4, -2 }, 24, Path::Borrowed };
	batch.Record(item, true, true);
	batch.Record(item, false, false);
	batch.Record(item, true, false);
	item.path = Path::Sweep;
	item.ref = 2;
	batch.Record(item, true, false);
	CHECK(batch.markers == 1 && batch.excluded == 1 && batch.rows.size() == 2);
	CHECK(batch.rows[0].path == Path::Borrowed && batch.rows[1].path == Path::Sweep);
	const auto limit = batch.rows.capacity();
	for (std::size_t n = 2; n <= limit; ++n) batch.Record(item, true, false);
	CHECK(batch.overflow == 1 && batch.rows.capacity() == limit);
	constexpr auto loose = Classify(true, true, true, true, true, false, false, false);
	static_assert(loose == State::Loose);
	item.cold = item.recovered = loose;
	CHECK(PersistentLoose(item, loose));
	for (auto other : { Classify(false, true, true, true, true, false, false, false),
	                    Classify(true, true, false, true, true, false, false, false),
	                    Classify(true, true, true, false, false, false, false, false),
	                    Classify(true, true, true, true, false, false, false, false),
	                    Classify(true, true, true, true, true, true, false, false),
	                    Classify(true, true, true, true, true, true, true, true) }) {
		CHECK(!PersistentLoose(item, other));
	}
	item.recovered = State::Linked;
	CHECK(!PersistentLoose(item, loose));
	std::printf("AttachmentTrace PASS: two detach paths, capacity, identity, active grid and three observations\n");
}

void TestSceneryTrace()
{
	using namespace Portal::SceneryTrace;
	Selection batch;
	batch.Start(1, 0x1A26F, 0x1A276, 77, true);
	batch.Offer(0x461CE, 1, true, 10000);
	batch.Offer(100, 5, false, 50);
	batch.selected = true;
	auto crossed = batch;
	crossed.MarkSwept(0x461CE);
	batch.Start(2, 0x3C, 900, 80, false);
	unsigned count{}, swept{};
	crossed.Visit([&](const Sample& sample) {
		++count;
		if (sample.swept) {
			CHECK(sample.gate == 0x46361 && sample.cell == 0x1A275);
			++swept;
		}
	});
	CHECK(count == 7 && swept == 1 && crossed.serial == 1 && crossed.coldPreview);
	for (ID id : { 9u, 6u, 3u, 1u, 2u, 3u }) batch.Offer(id, 900, true, 10);
	batch.Offer(7, 901, true, 20);
	batch.Offer(10, 900, true, std::numeric_limits<float>::infinity());
	batch.Offer(11, 902, false, 2);
	batch.selected = true;
	batch.Offer(12, 902, false, 500);
	std::vector<ID> refs;
	batch.Visit([&](const Sample& sample) {
		CHECK(!sample.swept && !sample.gate);
		refs.push_back(sample.ref);
	});
	std::sort(refs.begin(), refs.end());
	CHECK((refs == std::vector<ID>{ 1, 2, 3, 7, 11 }));
	batch.Start(3, 0x3C, 0x95FC, 0x1B1F3, true);
	batch.Offer(0x424E7, 0x95FC, false, 2000);
	batch.MarkSwept(0x6A167);
	refs.clear();
	batch.Visit([&](const Sample& sample) {
		CHECK(sample.cell == 0x95FC && sample.swept == (sample.ref == 0x6A167));
		refs.push_back(sample.ref);
	});
	CHECK((refs == std::vector<ID>{ 0x424E7, 0x6A167, 0x17055 }));
	batch.Start(4, 0x3C, 0x95FC, 0x1234, true);
	CHECK(!batch.landmarks.front().ref);
	CHECK(Portal::Drawbridge::DeckShape("WoodBridge01:130"));
	CHECK(!Portal::Drawbridge::DeckShape("WRWallGateDrawBridge01:8"));
	CHECK(!Portal::Drawbridge::DeckShape("WoodBridge010:1"));
	std::printf("SceneryTrace PASS: quest variants, other world, sampling limits, ties, frozen IDs and sweep isolation\n");
}

void TestColdStatics()
{
	using namespace Portal::ColdStatics;
	const Grid expected{ 6, -2 };
	CHECK(expected.Matches(6, -2));
	CHECK(!expected.Matches(65542, -2) && !expected.Matches(6, 65534));
	const Cut cold{ true, true, true, false };
	const Cut warmWithoutHandover{ false, true, true, false };
	const Cut switchedDoor{ true, true, false, false };
	const Cut notReady{ true, false, true, false };
	const Cut handed{ true, true, true, true };
	CHECK(cold.CanCollect());
	CHECK(!warmWithoutHandover.CanCollect() && !switchedDoor.CanCollect());
	CHECK(!notReady.CanCollect() && !handed.CanCollect());
	CHECK(Coordinates(27392, -4202) == expected);
	CHECK(Coordinates(-0.01f, -4096)->x == -1 && Coordinates(-0.01f, -4096)->y == -1);
	CHECK(!Coordinates(std::numeric_limits<float>::quiet_NaN(), 0));
	CHECK(!Coordinates(0, std::numeric_limits<float>::infinity()));
	CHECK(!Coordinates(134217728.0f, 0));
	const Candidate entry{ 0xFE132E16, 0x1234, expected };
	CHECK(entry.Matches(entry.base, expected, true, true, false));
	CHECK(!entry.Matches(entry.base, expected, true, true, true));
	CHECK(!entry.Matches(entry.base, expected, false, true, false));
	CHECK(!entry.Matches(entry.base, expected, true, false, false));
	CHECK(!entry.Matches(entry.base, Grid{6, -1}, true, true, false));
	CHECK(!entry.Matches(entry.base, {}, true, true, false));
	CHECK(!entry.Matches(0x1235, expected, true, true, false));
	auto makePending = [&]() { return Pending{ 7, 0x1A276, { entry } }; };
	auto pending = makePending();
	CHECK(pending.Take(7, 0x1A276, true).size() == 1);
	CHECK(pending.Take(7, 0x1A276, true).empty());
	pending = makePending();
	CHECK(pending.Take(8, 0x1A276, true).empty());
	CHECK(pending.Take(7, 0x1A276, true).empty());
	CHECK(makePending().Take(7, 0x1A275, true).empty());
	CHECK(makePending().Take(7, 0x1A276, false).empty());
	std::printf("ColdStatics PASS: cold cut only, warm fallback excluded, exact world, cell, base, grid, parent, enabled, finite position, one shot\n");
}

void TestUnverifiedWater()
{
	using namespace Portal::ColdStatics;
	const Identity water{ Kind::WaterActivator, 41, 73 };
	const Identity tree{ Kind::Tree, 41 };
	const Identity stat{ Kind::Static };
	for (unsigned bits = 0; bits < 8; ++bits) {
		const Options opt{ (bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0 };
		CHECK(!water.Eligible(opt, 41));
		CHECK(tree.Eligible(opt, 41) == opt.trees);
		CHECK(stat.Eligible(opt, 41) == opt.statics);
		// Even a pre-existing candidate with the same world, owner, base and
		// model must fail arrival validation without evidence of script absence.
		Pending pending{ 11, 41, { { 17, 19, { 6, -1 }, water } } };
		auto ids = pending.Take(11, 41, opt.Any());
		for (const auto& id : ids) {
			CHECK(!id.Matches(19, Grid{ 6, -1 }, id.source.Eligible(opt, 41), true, false));
		}
	}
	std::printf("UnverifiedWater PASS: r7 INI and all masks, observation only at collection and arrival\n");
}

void TestColdScenery()
{
	using namespace Portal::ColdStatics;
	const Grid wind{ 6, -1 };
	const Identity stat{ Kind::Static };
	const Identity tree{ Kind::Tree, 0x1A275 };
	const Identity water{ Kind::WaterActivator, 0x1A275, 0x1234 };
	for (unsigned mask = 0; mask < 8; ++mask) {
		const Options opt{ bool(mask & 1), bool(mask & 2), bool(mask & 4) };
		CHECK(opt.Any() == (mask != 0));
		CHECK(stat.Eligible(opt, 0x1A276, Scripts::Unknown) == opt.statics);
		CHECK(tree.Eligible(opt, tree.cell, Scripts::Unknown) == opt.trees);
		CHECK(water.Eligible(opt, water.cell, Scripts::Clear) == opt.waterActivators);
		CHECK(!water.Eligible(opt, water.cell, Scripts::Present));
		CHECK(!water.Eligible(opt, water.cell, Scripts::Unknown));
		CHECK(!tree.Eligible(opt, 0x1A276, Scripts::Clear));
		CHECK(!water.Eligible(opt, 0x1A276, Scripts::Clear));
		CHECK(!Identity{}.Eligible(opt, 0x1A275, Scripts::Clear));
	}
	const Options opt{ false, true, true };
	const Identity dryActivator{ Kind::WaterActivator, water.cell, 0 };
	CHECK(!dryActivator.Eligible(opt, water.cell, Scripts::Clear));
	const Candidate live{ 0x461CE, 0x461C9, wind, tree };
	const Candidate pond{ 0x85FC4, 0x52740, wind, water };
	CHECK(Coordinates(24805.2f, -4057.2f) == wind);
	CHECK(Coordinates(24808.0f, -4048.0f) == wind);
	Pending pending{ 0x1A26F, 0x1A276, { live, pond } };
	auto items = pending.Take(0x1A26F, 0x1A276, opt.Any());
	CHECK(items.size() == 2 && pending.Take(0x1A26F, 0x1A276, true).empty());
	for (const auto& item : items) {
		const auto accepts = [&](Identity current, Scripts scripts, bool enabled, bool has3D, bool parented) {
			return item.Matches(item.base, wind, enabled && current == item.source &&
				current.Eligible(opt, 0x1A275, scripts), has3D, parented);
		};
		CHECK(accepts(item.source, Scripts::Clear, true, true, false));
		CHECK(!accepts(item.source, Scripts::Clear, false, true, false));
		CHECK(!accepts(item.source, Scripts::Clear, true, false, false));
		CHECK(!accepts(item.source, Scripts::Clear, true, true, true));
		CHECK(!accepts(item.source == tree ? water : tree, Scripts::Clear, true, true, false));
		if (item.source == water) {
			CHECK(!accepts(water, Scripts::Present, true, true, false));
			auto changed = water;
			++changed.water;
			CHECK(!accepts(changed, Scripts::Clear, true, true, false));
		}
	}
	std::printf("ColdScenery PASS: r6 tree and water, 8 switch combinations, owner, changed water, disabled, script guards, one shot\n");
}

void TestMotionSlots()
{
	struct Slot {
		int* ptr{};
		int* get() const { return ptr; }
	};
	struct Children {
		std::array<Slot, 8> entries{};
		std::uint16_t occupied{};
		std::uint16_t size() const { return occupied; }
		std::uint16_t capacity() const { return 8; }
		const Slot& operator[](std::uint16_t index) const { return entries.at(index); }
	};
	for (unsigned mask = 0; mask < 256; ++mask) {
		Children slots;
		int values[8]{};
		for (int i = 0; i < 8; ++i) {
			values[i] = i;
			if (mask & (1u << i)) {
				slots.entries[i].ptr = &values[i];
				++slots.occupied;
			}
		}
		for (bool fix : { false, true }) {
			unsigned seen = 0;
			int last = 8;
			Portal::MotionSlots::Push(slots, fix, [&](int* v, bool tail) {
				CHECK(*v < last && tail == (*v >= slots.size()));
				last = *v;
				seen |= 1u << *v;
			});
			CHECK(seen == (fix ? mask : mask & ((1u << slots.size()) - 1)));
			if (mask == 0x81) CHECK(seen == (fix ? 0x81u : 0x01u));
		}
	}
	std::printf("MotionSlots PASS: all 256 occupancy patterns, sparse 0+7 legacy=1 corrected=2, reverse order\n");
}

void TestReturnGaze()
{
	using Portal::Scanner::ReturnGaze;
	ReturnGaze gaze;
	gaze.Tick(11, true, 0.02f);
	CHECK(!gaze.Active(true, true, false));  // Cold indoor save.
	gaze.Tick(12, false, 0.05f);
	gaze.Tick(0, false, 0.05f);
	gaze.Tick(11, true, 1.6f);  // A loading stall must not consume the return window.
	CHECK(!gaze.Active(false, true, false) && !gaze.Active(true, false, false));
	CHECK(!gaze.Active(true, true, true));
	const auto eligible = [&](float dot) {
		return ReturnGaze::Allows(dot, 0.45f, true, gaze.Active(true, true, false));
	};
	// r8 fourth exit. The 264-unit side door was held before the forward 64-unit door.
	CHECK(!eligible(0.07f));
	gaze.Tick(11, true, 0.66f);
	CHECK(!eligible(0.05f));
	gaze.Tick(11, true, 0.66f);
	CHECK(eligible(1.0f) && eligible(0.45f) && !eligible(0.44f));
	gaze.Tick(11, true, 0.70f);
	CHECK(eligible(0.05f) && !eligible(-0.01f));
	CHECK(!ReturnGaze::Allows(0.05f, 0.45f, false, false));
	gaze.Tick(12, false, 0.01f);
	gaze.Tick(11, true, 0.01f);
	gaze.Tick(13, true, 0.01f);
	CHECK(!gaze.Active(true, true, false));
	std::printf("ReturnGaze PASS: cold save, r8 turn, direct gaze, timeout, old settings, held and interior cases\n");
}

void TestSwitchPress()
{
	using Portal::Scanner::SwitchPress;
	using Portal::Scanner::SwitchTarget;
	using Action = SwitchPress::Action;
	using namespace std::chrono_literals;
	const SwitchTarget door{ 0x165B5, 0x165D9, 0x41248, 0x1A26F, 6, -2 };
	const SwitchPress::Time start{};
	SwitchPress press;
	CHECK(!press.Accept(door, start));
	press.Track({}, start);
	CHECK(!press.Accept({}, start));
	for (int i = 0; i < 6; ++i) {
		auto different = door;
		switch (i) {
		case 0: ++different.host; break;
		case 1: ++different.door; break;
		case 2: ++different.linked; break;
		case 3: ++different.world; break;
		case 4: ++different.x; break;
		case 5: ++different.y; break;
		}
		press.Track(door, start);
		CHECK(!press.Accept(different, start + 566ms));
		CHECK(press.Accept(door, start + 566ms));
		CHECK(press.Poll(different, true, start + 1066ms) == Action::Cancel);
		CHECK(press.Poll(door, true, start + 1067ms) == Action::None);
	}
	press.Track(door, start);
	CHECK(press.Accept(door, start + 566ms));
	CHECK(press.Poll(door, false, start + 700ms) == Action::Wait);
	CHECK(press.Poll(door, true, start + 1407ms) == Action::Open);
	CHECK(!press.Accept(door, start + 1408ms));
	CHECK(press.Poll(door, true, start + 1500ms) == Action::None);
	press.Track(door, start);
	CHECK(!press.Accept(door, start + 3s));
	press.Track(door, start);
	CHECK(press.Accept(door, start + 566ms));
	CHECK(press.Accept(door, start + 2300ms));
	CHECK(press.Poll(door, false, start + 2565ms) == Action::Wait);
	CHECK(press.Poll(door, false, start + 2566ms) == Action::Fallback);
	CHECK(press.Poll(door, true, start + 2567ms) == Action::None);
	press.Track(door, start);
	CHECK(press.Accept(door, start + 560ms));
	press = {};
	CHECK(press.Poll(door, true, start + 600ms) == Action::None);
	std::printf("SwitchPress PASS: target identity, r9 timing, expiry, repeats, ready, cancellation, one fallback\n");
}

void TestSweptWater()
{
	using namespace Portal::ColdStatics;
	CHECK(WaterSurfaceModel(R"(Architecture\WhiteRun\WRTerrain\WRTreeCircleWater01.nif)"));
	CHECK(WaterSurfaceModel("meshes/Landscape/CityPool.NIF"));
	CHECK(WaterSurfaceModel("Architecture/city/Stream01.nif"));
	CHECK(!WaterSurfaceModel("Clutter/HorseTrough/HorseTrough01.nif"));
	CHECK(!WaterSurfaceModel("Clutter/FishingWater.nif"));
	CHECK(!WaterSurfaceModel("Architecture/water/fishing.nif"));
	CHECK(!WaterSurfaceModel("Architecture/WaterTrough.nif"));
	CHECK(!WaterSurfaceModel("Architecture/../water.nif"));
	CHECK(!WaterSurfaceModel(""));
	const Candidate pool{ 0x85FC4, 0x52740, { 6, -1 }, { Kind::WaterActivator, 0x1A275, 0x85FC8 } };
	DeferredWater preview{ 1, 0x1A26F, 0x1A276 };
	CHECK(!preview.Confirm(pool, true));
	CHECK(!preview.Remember({}));
	CHECK(preview.Remember(pool));
	CHECK(!preview.Remember(pool));
	CHECK(!preview.Confirm(pool, false));
	CHECK(preview.Matches(1, 0x1A26F, 0x1A276));
	CHECK(!preview.Matches(2, 0x1A26F, 0x1A276));
	CHECK(!preview.Matches(1, 0x1A26E, 0x1A276));
	CHECK(!preview.Matches(1, 0x1A26F, 0x1A275));
	auto hit = preview.Confirm(pool, true);
	CHECK(hit && !preview.Confirm(pool, true));
	CHECK(hit->MatchesSweep(pool, 1, true));
	CHECK(!hit->MatchesSweep(pool, 1, false));
	CHECK(!hit->MatchesSweep(pool, 2, true));
	CHECK(!pool.MatchesSweep(pool, 1, true));
	CHECK(!hit->source.Eligible({ true, true, true }, pool.source.cell));
	for (int i = 0; i < 7; ++i) {
		auto changed = pool;
		switch (i) {
		case 0: ++changed.ref; break;
		case 1: ++changed.base; break;
		case 2: ++changed.source.cell; break;
		case 3: ++changed.source.water; break;
		case 4: ++changed.location.x; break;
		case 5: ++changed.location.y; break;
		case 6: changed.source.kind = Kind::Static; break;
		}
		DeferredWater other{ 2, 11, 12 };
		CHECK(other.Remember(pool));
		CHECK(!other.Confirm(changed, true));
		CHECK(!hit->MatchesSweep(changed, 1, true));
	}
	Pending arrival{ preview.world, preview.center, { *hit }, preview.batch };
	auto wrongWorld = arrival;
	auto wrongCell = arrival;
	CHECK(wrongWorld.Take(42, preview.center, true).empty());
	CHECK(wrongCell.Take(preview.world, pool.source.cell, true).empty());
	CHECK(wrongCell.Take(preview.world, preview.center, true).empty());
	const auto batch = arrival.sweepBatch;
	auto taken = arrival.Take(preview.world, preview.center, true);
	CHECK(taken.size() == 1 && !arrival.sweepBatch && arrival.Take(preview.world, preview.center, true).empty());
	const auto eligible = taken[0].MatchesSweep(pool, batch, true);
	CHECK(taken[0].Matches(pool.base, pool.location, eligible, true, false));
	CHECK(!taken[0].Matches(pool.base, pool.location, eligible, true, true));
	CHECK(!taken[0].Matches(pool.base, pool.location, eligible, false, false));
	CHECK(!taken[0].Matches(pool.base, pool.location, false, true, false));
	std::printf("SweptWater PASS: model filters, two-stage identity, original cell, one sweep, reset and rollback\n");
}

void TestWaterPreview()
{
	using Portal::ColdStatics::WaterPreview;
	for (unsigned bits = 0; bits < 32; ++bits) {
		const WaterPreview check{ bool(bits & 1), bool(bits & 2), bool(bits & 4), bool(bits & 8), bool(bits & 16) };
		CHECK(check.MayDefer() == (bits == 7));
	}
	std::printf("WaterPreview PASS: 32 combinations of config, cold, detached, linked and existing 3D\n");
}

void TestGateVisibility()
{
	using namespace Portal::GateVisibility;
	using namespace Portal::CityGate;
	constexpr std::array<unsigned, 12> expected{ 2, 3, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
	for (unsigned cells = 1; cells <= expected.size(); ++cells) {
		for (bool pad : { false, true }) {
			for (bool distant : { false, true }) {
				unsigned slot = 0;
				for (unsigned i = 0; i < cells; ++i) {
					slot = NextSlot(slot, pad);
					CHECK(slot == (pad ? expected[i] : i));
					++slot;
				}
				const unsigned end = NextSlot(slot, distant);
				CHECK(end - cells <= 4 && (!distant || !Reserved(end)));
			}
		}
	}

	// First 56 bytes of a local Tamriel.8.0.-8.btr header.
	char header[kHeaderBytes]{};
	std::memcpy(header, kNifPrefix, sizeof(kNifPrefix) - 1);
	static_assert(kHeaderBytes == 56);
	header[48] = 10;
	header[52] = 100;
	CHECK(SseHeader(header));
	header[52] = 83;
	CHECK(!SseHeader(header));
	header[52] = 100;
	header[49] = 4;
	CHECK(!SseHeader(header));
	header[49] = 0;
	header[48] = 0;
	CHECK(!SseHeader(header));
	header[48] = 10;
	header[39] = 0;
	CHECK(!SseHeader(header));
	constexpr unsigned whiterun = 0x1A26F;
	CHECK(Provider(kTamriel, false, 0) == kTamriel);
	CHECK(!Provider(kTamriel, true, whiterun));
	CHECK(!Provider(0x1234, true, kTamriel));
	for (auto city : { whiterun, 0x1691Du, 0x16BB4u, 0x16D71u, 0x37EDFu }) {
		CHECK(Provider(city, false, kTamriel) == city && !Editor(city).empty());
		CHECK(Provider(city, true, kTamriel) == kTamriel);
		CHECK(!Provider(city, true, 0) && !Provider(city, true, city));
	}
	CHECK(Editor(0).empty() && Editor(kTamriel) == "Tamriel");
	CHECK(FloorTile(-9, 8) == -16 && FloorTile(-8, 8) == -8 && FloorTile(-2, 8) == -8);
	CHECK(FloorTile(2, 8, -3) == -3 && Front(4, -2) == 2 && Front(4, 2) == 7);
	constexpr Key out{ { whiterun, kTamriel, 0x1B1F3, 0x1B1F1, 4, -2 }, 1, 0x95FC, -2, 0 };
	constexpr Key in{ { kTamriel, whiterun, 0x1B1F1, 0x1B1F3, 4, -2 }, 2, 0x1A27F, 2, 0 };
	CHECK(out.Valid() && in.Valid() && out != in);
	for (const auto& key : { out, in }) {
		const auto& pair = key.link;
		const auto peer = pair.linkedDoor;
		CHECK(DeferLinkedLoad(pair, peer, 0x50973, true, true, true, false));
		CHECK(!DeferLinkedLoad(pair, peer, 0x50973, true, true, true, true));
		CHECK(!DeferLinkedLoad(pair, peer, 0x50973, true, true, false, false));
		CHECK(!DeferLinkedLoad(pair, peer, 0x50973, true, false, true, false));
		CHECK(!DeferLinkedLoad(pair, peer, 0x50973, false, true, true, false));
		CHECK(!DeferLinkedLoad(pair, peer, 0x9F27C, true, true, true, false));
		CHECK(!DeferLinkedLoad(pair, pair.sourceDoor, 0x50973, true, true, true, false));
		CHECK(!DeferLinkedLoad({}, peer, 0x50973, true, true, true, false));
	}
	auto stale = out;
	++stale.batch;
	CHECK(stale != out);
	stale.dy = -2;
	CHECK(!stale.Valid() && !Build(stale, kTamriel).count);
	CHECK(!Build(out, 0).count && !Build(out, whiterun).count && !Build({}, kTamriel).count);
	constexpr auto tiles = Build(out, kTamriel);
	constexpr auto reverse = Build(in, kTamriel);
	CHECK(tiles.count == 18 && reverse.count == 24);
	CHECK(tiles.files[0].x == 0 && tiles.files[0].y == -8 && tiles.files[0].level == 8);
	CHECK(tiles.files[2].x == -16 && tiles.files[2].level == 16);
	CHECK(reverse.files[2].x == 8 && reverse.files[4].x == 16);
	CHECK(Shape(tiles.files[0], "land", 0, 0, 0, 8));
	CHECK(Shape(tiles.files[0], "Land", 0, 0, 0, 8));
	CHECK(Shape(tiles.files[2], "LAND", 0, 0, 0, 16));
	CHECK(!Shape(tiles.files[0], "LAND", 0, -32768, 0, 8));
	CHECK(!Shape(tiles.files[0], "LAND", 0, 0, 0, 16));
	CHECK(!Shape(tiles.files[0], "land01", 0, 0, 0, 8));
	CHECK(!Shape(tiles.files[0], "", 0, 0, 0, 8));
	CHECK(!Shape(tiles.files[1], "Land", 0, -32768, 0, 8));
	CHECK(!Shape(tiles.files[0], "WATER", 0, 0, 0, 8));
	CHECK(Shape(tiles.files[1], "obj", 0, -32768, 0, 8));
	CHECK(!Shape(tiles.files[1], "treepassthru", 0, -32768, 0, 8));
	CHECK(!Shape(tiles.files[1], "obj", 0, 0, 0, 8));
	CHECK(!Shape(tiles.files[1], "obj", 0, -32768, 0, 4));
	CHECK(!Shape(tiles.files[1], "obj", 0, -32768, std::numeric_limits<float>::quiet_NaN(), 8));
	// Every cell on the center ray beyond the near row must be covered
	// once per layer, for all phases of the grid and all four directions.
	for (int x = -16; x <= 16; ++x) {
		for (int y = -16; y <= 16; ++y) {
			for (int dir = 0; dir < 4; ++dir) {
				auto key = out;
				key.link.x = static_cast<std::int16_t>(x);
				key.link.y = static_cast<std::int16_t>(y);
				key.dx = dir == 0 ? 2 : dir == 1 ? -2 : 0;
				key.dy = dir == 2 ? 2 : dir == 3 ? -2 : 0;
				const auto plan = Build(key, kTamriel);
				CHECK(plan.count == 18 || plan.count == 24);
				for (int d = 3; d <= 34; ++d) {
					const int u = x + d * key.dx / 2, v = y + d * key.dy / 2;
					unsigned land = 0, objects = 0;
					for (unsigned i = 0; i < plan.count; ++i) {
						const auto& t = plan.files[i];
						if (t.x <= u && u < t.x + t.level && t.y <= v && v < t.y + t.level)
							++(t.objects ? objects : land);
					}
					CHECK(land == 1 && objects == 1);
				}
			}
		}
	}
	std::printf("GateVisibility PASS: slots 1..12, switches, five cities, provider, 4356 grids, signed bounds, shape filters\n");
}

void TestActorFrames()
	{
		using namespace Portal::InteriorActors;
		using namespace Portal::GatePreview;
		Trace t;
		Frames sample;
		Window rows[2]{};
		t.Begin();
		rows[0].id = 42;
		rows[0].root = t.Track(800);
		rows[0].Track(t, 808);
		rows[1].id = 77;
		rows[1].slot = 3;
		rows[1].Track(t, 816);
		sample.Start(t.Generation(), rows, 1, 1, false);
		t.Publish();
		const auto actor = t.Find(808), fixed = t.Find(816), model = t.Find(800);
		auto frame = sample.BeginView();
		CHECK(frame && !sample.Post() && !sample.BeginView());
		sample.Record(sample.Find(42), model, Raw{ 7 });
		sample.Mark(actor, Camera | Main | Issued);
		sample.EndView(frame);
		frame = sample.BeginView();
		sample.Mark(fixed, Main | Issued);
		sample.EndView(frame);
		frame = sample.BeginView();
		sample.Record(sample.Find(42), model, Raw{ 7 });
		sample.Mark(fixed, Main | Issued | Camera);
		sample.EndView(frame);
		frame = sample.BeginView();
		sample.Record(sample.Find(42), {}, Raw{ 6, true });
		sample.Mark(fixed, Main | Issued);
		sample.EndView(frame);
		const auto stale = sample.Find(42);
		auto first = sample.Stop();
		const auto& a = first.scores[0];
		CHECK(first.views == 4 && first.staticViews == 3 && a.rawMask == 0xC0);
		CHECK(a.checks == 3 && a.paired7 == 1 && a.paired == 1 && !a.main7 && !a.issued7 && a.replaced == 1);
		CHECK(a.example.control == 77 && a.example.controlSlot == 3 && a.example.raw.code == 7 && !a.example.hits);
		CHECK(!sample.BeginView());
		t.Stop();
		t.Begin();
		rows[0].root = t.Track(800);
		rows[0].used = rows[1].used = 0;
		rows[0].Track(t, 808);
		rows[1].Track(t, 816);
		sample.Start(t.Generation(), rows, 1, 1, true);
		t.Publish();
		CHECK(sample.Post());
		const auto post = sample.BeginView();
		sample.EndView(frame);
		sample.Record(stale, model, Raw{ 5 });
		sample.Record(sample.Find(42), t.Find(800), Raw{ 7 });
		sample.Mark(actor, Camera);  // stale ticket at the same address
		sample.Mark(t.Find(808), Main | Issued);
		sample.Mark(t.Find(816), Main | Issued);
		sample.EndView(post);
		const auto second = sample.Stop();
		CHECK(!sample.Post() && !sample.Active() && second.views == 1);
		CHECK(second.scores[0].rawMask == 0x80 && second.scores[0].issued7 == 1 && !second.scores[0].camera7);
		std::printf("ActorFrames PASS: same view, absent controls, replacement, delayed writes, post arrival\n");
	}

	void TestActorWindows()
	{
		using namespace Portal::InteriorActors;
		using namespace Portal::GatePreview;
		Trace t;
		Frames f;
		Window rows[2]{};
		rows[0].id = 42;
		rows[1].id = 77;
		rows[1].slot = 3;
		auto start = [&](bool post) {
			t.Begin();
			rows[0].root = t.Track(800);
			rows[1].used = 0;
			rows[1].Track(t, 816);
			rows[1].Track(t, 824);
			f.Start(t.Generation(), rows, 1, 1, post);
			t.Publish();
		};
		start(false);
		const auto watch = f.Find(42);
		const auto root = t.Find(800);
		CHECK(watch && !watch.view && !f.Find(77) && !f.Find(0));
		CHECK(f.Record(watch, root, Raw{ 7, false, false, 1, 1, 2, 3, 55 }));
		CHECK(f.Record(watch, root, Raw{ 2 }));
		CHECK(f.Record(watch, root, Raw{ 6, true }));
		CHECK(!f.Record(watch, {}, Raw{ 0 }));
		CHECK(!f.Record(watch, t.Find(816), Raw{ 5 }));
		CHECK(!f.Record(watch, root, Raw{}));
		t.Mark(t.Find(816), Main | Camera);
		t.Mark(t.Find(824), Issued);
		Controls c;
		c.Add(rows[1], t);
		CHECK(c.camera == 1 && c.main == 1 && !c.drawn && !c.ref);
		t.Mark(t.Find(816), Issued);
		Controls same;
		same.Add(rows[1], t);
		CHECK(same.drawn == 1 && same.cameraDrawn == 1 && same.ref == 77 && same.slot == 3);
		t.Stop();
		auto first = f.Stop();
		const auto& s = first.windows[0];
		CHECK(!first.views && !first.staticViews && !first.scores[0].checks && !first.scores[0].paired7);
		CHECK(s.matched == 3 && s.other == 2 && s.mask == 0xC4 && s.otherMask == 0x21);
		CHECK(s.codes[7] == 1 && s.flag20 == 1 && s.example.code == 7 && s.example.radius == 55);
		CHECK(!f.Find(42) && !f.Record(watch, root, Raw{ 7 }));
		start(true);
		CHECK(f.Post() && !f.Record(watch, t.Find(800), Raw{ 7 }));
		CHECK(f.Record(f.Find(42), t.Find(800), Raw{ 5 }));
		auto view = f.BeginView();
		const auto delayed = f.Find(42);
		f.EndView(view);
		view = f.BeginView();
		CHECK(f.Record(delayed, t.Find(800), Raw{ 6 }));
		f.EndView(view);
		const auto second = f.Stop();
		CHECK(second.windows[0].mask == 0x60 && !second.windows[0].other && !second.scores[0].checks);
		std::printf("ActorWindows PASS: no PlayerView, same shape, stale epoch, post, delayed view, raw masks\n");
	}

	void TestPreviewSafety()
	{
		using namespace Portal::PreviewPhysics;
		for (const auto space : { Space{ true, false }, Space{ true, true }, Space{ false, false } })
			CHECK(!space.CanPromote() && !space.CanStep(false) && !space.CanStep(true));
		const Space room{ false, true };
		CHECK(room.CanPromote() && room.CanStep(false) && !room.CanStep(true));
		for (bool shop : { false, true })
			for (bool doctor : { false, true }) {
				const Compatibility compat{ shop, doctor };
				CHECK(compat.SkipShop(false, 0x165B6) == (doctor && shop));
				CHECK(!compat.SkipShop(true, 0x165B6) && !compat.SkipShop(false, 0x1605E));
			}
		CHECK(KeepDoubleLeafManager(2, 2, 1, 1));
		CHECK(!KeepDoubleLeafManager(1, 2, 1, 1));
		CHECK(!KeepDoubleLeafManager(2, 3, 1, 1));
		CHECK(!KeepDoubleLeafManager(2, 2, 2, 0));
		CHECK(!KeepDoubleLeafManager(2, 2, 1, 0));
		std::puts("PASS exterior isolation, compatibility routing and double-leaf door controller guards");
	}

	void TestPreviewCull()
	{
		using namespace Portal::InteriorActors;
		using namespace Portal::GatePreview;
		PreviewCull q;
		q.Tick();
		CHECK(!q.Current());
		q.Open(1, 0, 3);
		q.Tick();
		CHECK(!q.Current());
		q.Open(1, 2, 3);
		q.Tick();
		const auto first = q.Current();
		PreviewCull::List ready{};
		const Raw pass{ 7, false, false, 1 };
		const Raw zero{ 2, false, false, 0 };
		CHECK(!q.Claim(first, ready));
		q.Check(first, 11, 2, pass, true);
		q.Check(first, 12, 3, zero, true);
		q.Check(first, 13, 4, pass, false);
		q.Check(first, 14, 5, Raw{ 5 }, true);
		q.Check(first, 15, 6, Raw{ 6 }, true);
		q.Check(first, 16, 7, Raw{ 2, true, false, 0 }, true);
		q.Check(first, 17, 8, Raw{ 2, false, false, 0.001f }, true);
		q.Visit(first, 18);
		q.Check(first, 18, 9, pass, true);
		q.Check(first, 19, 10, pass, true);
		q.Check(first, 19, 11, pass, true);
		q.Check(first, 20, 12, pass, true);
		q.Visit(first, 20);
		CHECK(q.Claim(first, ready) && ready.count == 2);
		CHECK(ready.items[0].ref == 2 && ready.items[1].code == 2);
		CHECK(!q.Claim(first, ready));
		CHECK(q.Take(first, ready.items[0]) && !q.Take(first, ready.items[0]));
		q.Visit(first, 12);
		CHECK(!q.Take(first, ready.items[1]));
		q.End();
		CHECK(!q.Current());
		q.Tick();
		const auto second = q.Current();
		CHECK(second != first);
		q.Check(first, 11, 2, pass, true);
		CHECK(!q.Claim(second, ready));
		q.Check(second, 11, 2, zero, true);
		CHECK(!q.Take(first, ready.items[0]));
		std::atomic<unsigned> grants{};
		auto tryGrant = [&]() {
			PreviewCull::List batch{};
			if (q.Claim(second, batch) && batch.count == 1 && q.Take(second, batch.items[0])) ++grants;
		};
		std::thread worker(tryGrant);
		tryGrant();
		worker.join();
		CHECK(grants == 1);
		q.Visit(second, 11);
		q.Tick();
		CHECK(!q.Current());
		const auto summary = q.Close();
		CHECK(summary.anchors == 2 && summary.submitted7 == 1 && summary.submitted2 == 1 && summary.overlap == 1);
		q.Open(4, 5, 6);
		q.Tick();
		auto tick = q.Current();
		q.Check(tick, 11, 2, pass, true);
		q.Visit(tick, 5);
		CHECK(!q.Claim(tick, ready));
		q.Close();
		// R48 Bannered Mare. Reopen after the room grows past the diagnostic sample.
		static_assert(maxActors == 32 && PreviewCull::capacity == 96);
		const auto capacity = static_cast<unsigned>(ready.items.size());
		for (unsigned people : { 27u, 32u, 33u, 34u, capacity }) {
			q.Open(1, 2, 3);
			q.Tick();
			tick = q.Current();
			for (unsigned i = 0; i < people; ++i) q.Check(tick, 100 + i, 100 + i, pass, true);
			q.Check(tick, 100, 100, pass, true);
			const auto claimed = q.Claim(tick, ready);
			std::printf("PreviewCull models=%u capacity=%u claimed=%u\n", people, capacity, claimed ? ready.count : 0u);
			CHECK(claimed && ready.count == people);
			const auto& last = ready.items[people - 1];
			CHECK(last.ref == 99 + people && q.Take(tick, last) && !q.Take(tick, last));
			q.Tick();
			CHECK(q.Current() && q.Current() != tick);
			const auto result = q.Close();
			CHECK(!result.overflow && !result.overlap && result.submitted7 == 1 && result.peakModels == people);
		}
		// Preserve the aperture guard and natural traversal beyond slot 32.
		q.Open(1, 2, 3);
		q.Tick();
		tick = q.Current();
		for (unsigned i = 0; i < 32; ++i) q.Check(tick, 100 + i, 100 + i, pass, false);
		const Raw occluded{ 5, true, false, 1 };
		for (unsigned i = 132; i < 135; ++i) q.Check(tick, i, i, occluded, true, true);
		q.Visit(tick, 134);
		CHECK(q.Claim(tick, ready) && ready.count == 2);
		CHECK(!q.Take(tick, ready.items[0], false) && q.Take(tick, ready.items[1], true));
		const auto clipped = q.Close();
		CHECK(clipped.peakModels == 35 && clipped.outside5 == 1 && clipped.submitted5 == 1 && !clipped.overlap);
		q.Open(1, 2, 3);
		q.Tick();
		tick = q.Current();
		for (unsigned i = 0; i <= capacity; ++i) q.Check(tick, 100 + i, 100 + i, pass, true);
		CHECK(!q.Claim(tick, ready));
		q.Tick();
		CHECK(!q.Current());
		const auto stopped = q.Close();
		CHECK(stopped.overflow == 1 && stopped.peakModels == capacity && !stopped.anchors);
		q.Open(1, 2, 3);
		q.Tick();
		tick = q.Current();
		q.Check(tick, 11, 2, pass, true);
		CHECK(q.Claim(tick, ready));
		q.Close();
		CHECK(!q.Take(tick, ready.items[0]));
		Trace partsTrace;
		Window w;
		partsTrace.Begin();
		w.Track(partsTrace, 100, Window::face);
		w.Track(partsTrace, 101, Window::skin);
		w.Track(partsTrace, 102);
		partsTrace.Publish();
		partsTrace.Mark(partsTrace.Find(100), Camera | Main | Issued);
		partsTrace.Mark(partsTrace.Find(101), Camera | Setup);
		partsTrace.Mark(partsTrace.Find(102), Main | Issued);
		auto shape = w.Read(partsTrace);
		CHECK(shape.faces == 1 && shape.skins == 1 && shape.skinCamera == 1 && shape.faceDraw == 1);
		CHECK(!shape.skinDraw && shape.worldDraw == 2);
		std::printf("PreviewCull PASS: pass, zero fade, hidden, rejections, natural, concurrency, stale, stop, overflow, face only\n");
	}

	void TestActorAperture()
	{
		using namespace Portal::InteriorActors;
		using namespace Portal::GatePreview;
		std::array<Limit, 5> edges{};
		edges.fill({ 1, 10 });
		CHECK(ApertureOverlap(edges, 2));
		for (auto& edge : edges) {
			edge.distance = -1.99;
			CHECK(ApertureOverlap(edges, 2));
			edge.distance = -2;
			CHECK(!ApertureOverlap(edges, 2));
			edge = { 0, 1 };
			CHECK(!ApertureOverlap(edges, 2));
			edge = { 1, std::numeric_limits<double>::quiet_NaN() };
			CHECK(!ApertureOverlap(edges, 2));
			edge = { 1, 10 };
		}
		CHECK(!ApertureOverlap(edges, 0) && !ApertureOverlap(edges, std::numeric_limits<double>::infinity()));
		PreviewCull q;
		PreviewCull::List ready{};
		q.Open(1, 2, 3);
		q.Tick();
		const auto tick = q.Current();
		const Raw missed{ 5, true, false, 1 };
		q.Check(tick, 10, 1, missed, true);
		q.Check(tick, 11, 2, missed, false, true);
		q.Check(tick, 12, 3, Raw{ 6, true, false, 1 }, true, true);
		q.Check(tick, 13, 4, Raw{ 5, false, false, 1 }, true, true);
		q.Check(tick, 14, 5, Raw{ 5, true, false, 0 }, true, true);
		q.Visit(tick, 15);
		q.Check(tick, 15, 6, missed, true, true);
		CHECK(!q.Claim(tick, ready));
		q.Check(tick, 16, 7, missed, true, true);
		q.Check(tick, 17, 8, missed, true, true);
		CHECK(q.Claim(tick, ready) && ready.count == 2);
		CHECK(!q.Take(tick, ready.items[0]));
		CHECK(!q.Take(tick, ready.items[0], true));
		CHECK(q.Take(tick, ready.items[1], true));
		CHECK(!q.Take(tick, ready.items[1], true));
		auto result = q.Close();
		CHECK(result.outside5 == 1 && result.submitted5 == 1 && !result.submitted7 && !result.submitted2);

		Frames f;
		Trace t;
		Window rows[2]{};
		t.Begin();
		rows[0].Track(t, 800);
		rows[1].Track(t, 816);
		f.Start(t.Generation(), rows, 1, 1, false);
		t.Publish();
		auto old = t.Find(800);
		f.Mark(old, Issued);
		auto key = f.BeginWorld();
		CHECK(key && !f.BeginWorld());
		f.Mark(old, Issued);
		f.Mark(old, Issued);
		f.Mark(t.Find(816), Issued);
		f.EndWorld(key);
		auto next = f.BeginWorld();
		f.EndWorld(key);
		f.Mark(old, Main);
		f.Mark(t.Find(816), Issued);
		f.EndWorld(next);
		auto first = f.Stop();
		CHECK(first.worlds == 2 && first.controlWorlds == 2 && first.drawWorlds[0] == 1 && !first.views);
		t.Stop();
		t.Begin();
		rows[0].used = 0;
		rows[0].Track(t, 800);
		f.Start(t.Generation(), rows, 1, 0, true);
		t.Publish();
		next = f.BeginWorld();
		f.Mark(old, Issued);
		f.EndWorld(next);
		auto second = f.Stop();
		CHECK(second.worlds == 1 && !second.drawWorlds[0] && !second.controlWorlds);
		std::printf("ActorAperture PASS: five planes, invalid bounds, opt-out, code 5 only, dedup, world draw coverage\n");
	}

	void TestInteriorActors()
	{
		using namespace Portal::InteriorActors;
		using namespace Portal::GatePreview;
		using PhaseName = std::string_view;
		CHECK(PhaseName(Phase(false, false, 2, 5, 0, .35f)) == "initialQueue");
		CHECK(PhaseName(Phase(false, true, 1, 0, 0, .35f)) == "afterPromotion");
		CHECK(PhaseName(Phase(false, true, 0, 1, 0, .35f)) == "justDrained");
		CHECK(PhaseName(Phase(false, true, 0, 0, .25f, .35f)) == "quietWindow");
		CHECK(PhaseName(Phase(false, false, 0, 0, 0, .35f)) == "awaitPromotion");
		CHECK(PhaseName(Phase(true, true, 0, 0, .36f, .35f)) == "ready");
		const Link link{ 7, 0x1A6F7, 0x165B7 };
		CHECK(link.Matches(0x1A6F7, 0x165B7));
		CHECK(!link.Matches(0x165C7, 0x165B7) && !link.Matches(0x1A6F7, 0x1A27A));
		Trace t;
		Window early;
		t.Begin();
		early.Track(t, 0x110);
		early.Track(t, 0x220);
		t.Publish();
		t.Mark(t.Find(0x110), Camera | Main | Setup | Clipped | Issued);
		t.Mark(t.Find(0x220), Setup | Main | Empty);
		t.Stop();
		const auto result = early.Read(t);
		CHECK(result.camera == 1 && result.main == 2 && result.issued == 1 && result.rejected == 1);
		Window late;
		t.Begin();
		for (unsigned i = 0; i <= maxShapes; ++i) late.Track(t, 0x110u + i * 16);
		t.Publish();
		t.Mark(early.geometry[0], Issued);
		CHECK(late.Read(t).issued == 0 && late.used == maxShapes && late.missed == 1);
		t.Stop();
		std::printf("InteriorActors PASS: queue phases, door pair, camera, mixed draws, overflow and stale epoch\n");
	}

	void TestGatePreview()
{
	using namespace Portal::GatePreview;
	CHECK(AtThreshold(true, 1910, 350, 1498));
	CHECK(AtThreshold(false, 653, 55, 860));
	CHECK(!AtThreshold(false, 2141, 3276, 860));
	CHECK(!AtThreshold(false, -400, 0, 160));
	CHECK(!AtThreshold(false, 10, 100, std::numeric_limits<float>::infinity()));
	Trace t;
	CHECK(!t.Find(0x111));
	t.Begin();
	const auto first = t.Track(0x111);
	CHECK(first && !t.Track(0) && t.Track(0x111).index == first.index && !t.Find(0x111));
	const auto second = t.Track(0x222);
	t.Publish();
	CHECK(t.Find(0x111).epoch == first.epoch && !t.Find(0x333) && !t.Track(0x444));
	t.Mark(first, Visited | Camera);
	t.Mark(second, Setup | Main | Outside | Empty);
	t.Later();
	std::thread worker([&] { for (int i = 0; i < 500; ++i) t.Mark(first, Cross | Clipped); });
	for (int i = 0; i < 500; ++i) t.Mark(first, Setup | Main | Issued);
	worker.join();
	const auto late = Setup | Main | Issued | Cross | Clipped;
	CHECK(t.Read(first) == ((late << 16) | late | Visited | Camera));
	CHECK(t.Read(second) == (Setup | Main | Outside | Empty));
	t.Stop();
	t.Mark(first, Behind);
	CHECK(!t.Active() && !(t.Read(first) & Behind));
	t.Begin();
	const auto next = t.Track(0x111);
	t.Publish();
	t.Mark(first, Issued);
	CHECK(next.epoch != first.epoch && t.Read(first) == 0 && t.Read(next) == 0 && !t.Find(0x222));
	t.Mark(next, Main);
	CHECK(t.Read(next) == Main);
	t.Begin();
	unsigned admitted{};
	for (std::uintptr_t k = 1; k <= 6000; ++k) if (t.Track(k * 16)) ++admitted;
	CHECK(admitted <= 4096 && admitted >= 2048);
	CHECK(Nearby(0, 0, 0, 128) && Nearby(6300, -2600, 2049, 256));
	CHECK(!Nearby(-800, 0, 0, 128) && !Nearby(512, 5000, 0, 128));
	CHECK(!Nearby(512, 0, 0, 127) && !Nearby(0, 0, 0, std::numeric_limits<float>::infinity()));
	std::printf("GatePreview PASS: volume, main/other, concurrent masks, late interval, capacity, cancellation, stale ticket\n");
}

void TestGateFallback()
{
	using namespace Portal::GateFallback;
	using namespace std::chrono_literals;
	const Portal::CityGate::Link exit{ 0x1A26F, 0x3C, 0x1B1F3, 0x1B1F1, 4, -2 };
	constexpr ID from = 0x1A27F, to = 0x95FC;
	const Time t{};
	Watch w;
	for (unsigned i = 0; i < 8; ++i)
		CHECK(w.Begin(1, from, to, exit, bool(i & 1), bool(i & 2), bool(i & 4), t) == (i == 5));
	const auto released = [&] { CHECK(w.Begin(1, from, to, exit, true, false, true, t)); };
	const auto arm = [&] { released(); CHECK(w.Advance(Phase::Armed, exit.sourceDoor, from, to, t + 286ms)); };
	const auto cut = [&] { arm(); CHECK(w.Advance(Phase::Cut, exit.sourceDoor, from, to, t + 7228ms)); };
	cut();
	CHECK(!w.Consume(0x3C, to, false, t + 7230ms));
	CHECK(w.Consume(0x3C, to, true, t + 7270ms));
	CHECK(!w.Consume(0x3C, to, true, t + 7300ms));
	released();
	CHECK(!w.Advance(Phase::Cut, exit.sourceDoor, from, to, t + 1s));
	released();
	CHECK(!w.Advance(Phase::Armed, exit.sourceDoor, from, to, t + 5s));
	for (unsigned i = 0; i < 6; ++i) {
		arm();
		CHECK(!w.Advance(i == 3 ? Phase::Armed : i == 4 ? Phase::Idle : Phase::Cut,
			i == 0 ? exit.linkedDoor : exit.sourceDoor, i == 1 ? 0u : from, i == 2 ? from : to,
			t + (i == 5 ? 61s : 7s)));
		CHECK(!w.serial);
	}
	cut();
	CHECK(!w.Consume(0x1A26F, to, true, t + 8s) && !w.serial);
	cut();
	CHECK(!w.Consume(0x3C, to + 1, true, t + 8s) && !w.serial);
	cut();
	CHECK(!w.Consume(0x3C, to, true, t + 11s) && !w.serial);
	cut();
	w = {};
	CHECK(!w.Consume(0x3C, to, true, t + 8s));
	CHECK(!w.Begin(1, from, to, { 0x3C, 0x3C, 1, 2, 4, -2 }, true, false, true, t));
	std::printf("GateFallback PASS: Save2263, 6942ms host transition, active grid, pair, order, timeout, reset and one shot\n");
}

void TestGateRecovery()
{
	using namespace Portal::GateRecovery;
	constexpr ID city = 0x1A26F, townGate = 0x1B1F3, outside = 0x1B1F1, landing = 0x1A276;
	const Door in{ city, 0x1A27F, townGate, 0x50973, Portal::CityGate::kTamriel, outside, 0x50973, {4, -2}, 1234 };
	const Door out{ in.otherWorld, 0x95FC, outside, in.otherBase, city, townGate, in.base, {4, -2}, 5678 };
	Batch batch;
	for (unsigned mask = 0; mask < 16; ++mask) {
		CHECK(batch.Start(1, city, landing, {bool(mask & 1), bool(mask & 2), bool(mask & 4), bool(mask & 8)}, true) == (mask == 7));
	}
	for (const auto& gate : {in, out}) {
		const ID center = gate == in ? landing : gate.cell;
		CHECK(batch.Start(3, gate.world, center, {true, true, true, false}, true));
		CHECK(!batch.Add(gate, gate.linked));
		CHECK(batch.Add(gate, gate.ref));
		CHECK(!batch.Add(gate, gate.ref));
		CHECK(batch.Matches(gate.world, center));
		CHECK(!batch.Matches(gate.otherWorld, center));
		CHECK(!batch.Matches(gate.world, center + 1));
		for (auto path : { Origin::Borrowed, Origin::Sweep }) {
			auto e = batch.entries[0];
			CHECK(!e.Confirm(gate.ref, gate.cell, gate.root, false, path));
			CHECK(!e.Confirm(gate.ref, gate.cell + 1, gate.root, true, path));
			CHECK(!e.Confirm(gate.ref, gate.cell, gate.root + 1, true, path));
			CHECK(!e.Confirm(gate.linked, gate.cell, gate.root, true, path));
			auto untouched = e;
			CHECK(untouched.Take(gate, true, true, true, true, false));
			CHECK(e.Confirm(gate.ref, gate.cell, gate.root, true, path));
			CHECK(!e.Confirm(gate.ref, gate.cell, gate.root, true, path));
			for (unsigned mask = 0; mask < 32; ++mask) {
				auto item = e;
				CHECK((item.Take(gate, mask&1, mask&2, mask&4, mask&8, mask&16) == nullptr) == (mask == 15));
				CHECK(item.Take(gate, true, true, true, true, false));
			}
			for (int field = 0; field < 10; ++field) {
				auto item = e;
				auto changed = gate;
				switch (field) {
				case 0: ++changed.world; break;
				case 1: ++changed.cell; break;
				case 2: ++changed.ref; break;
				case 3: ++changed.base; break;
				case 4: ++changed.otherWorld; break;
				case 5: ++changed.linked; break;
				case 6: ++changed.otherBase; break;
				case 7: ++changed.grid.x; break;
				case 8: ++changed.grid.y; break;
				case 9: ++changed.root; break;
				}
				CHECK(item.Take(changed, true, true, true, true, false));
			}
		}
	}
	CHECK(!batch.Start(0, city, landing, {true, true, true, false}, true));
	CHECK(!batch.count && !batch.Matches(city, landing));
	std::printf("GateRecovery PASS: adjacent gate, both sides, both detach paths, cold cut, root, identity, one shot, rollback\n");
}

void TestWhiterunGround()
{
	using namespace Portal::CityGate;
	constexpr Link out{ 0x1A26F, kTamriel, 0x1B1F3, 0x1B1F1, 4, -2 };
	constexpr Link in{ kTamriel, 0x1A26F, 0x1B1F1, 0x1B1F3, 4, -2 };
	CHECK(WhiterunMainGate(out, out.sourceDoor, out.linkedDoor));
	CHECK(WhiterunMainGate(in, in.sourceDoor, in.linkedDoor));
	CHECK(!WhiterunMainGate(in, out.sourceDoor, out.linkedDoor));
	CHECK(!WhiterunMainGate({}, out.sourceDoor, out.linkedDoor));
	CHECK(!WhiterunMainGate({ 0x1691D, kTamriel, 0x1B1F3, 0x1B1F1, 4, -2 }, 0x1B1F3, 0x1B1F1));
	CHECK(!WhiterunMainGate({ 0x1A26F, kTamriel, 0x1B1F3, 42, 4, -2 }, 0x1B1F3, 42));

	// Save2263 landing records and measured closed-leaf bounds on r16.
	constexpr Landing city{ -3639.55957f, -3640.21f, 161.0f * 161.0f, true };
	constexpr Landing ramp{ -3595.40527f, -3605.03f, 90.0f * 90.0f, true };
	float leaving = -16.55f, entering = 16.55f;
	CHECK(AlignPreviewZ(city, ramp, leaving) && AlignPreviewZ(ramp, city, entering));
	CHECK(std::abs(leaving + 44.15430f) < 0.001f && entering == -leaving);
	CHECK(ramp.z + leaving == city.z && city.z + entering == ramp.z);
	CHECK(AlignPreviewZ(city, ramp, leaving) && leaving == -entering);
	for (const Landing bad : { Landing{}, Landing{ ramp.z, ramp.sillZ, 1.0f, false },
	         Landing{ ramp.z, ramp.sillZ, 257.0f * 257.0f, true },
	         Landing{ ramp.z, ramp.sillZ, -1.0f, true },
	         Landing{ ramp.z, ramp.z + 17.0f, 100.0f, true },
	         Landing{ std::numeric_limits<float>::quiet_NaN(), ramp.sillZ, 10.0f, true },
	         Landing{ ramp.z, std::numeric_limits<float>::infinity(), 10.0f, true } }) {
		float original = -16.55f;
		CHECK(!AlignPreviewZ(city, bad, original) && original == -16.55f);
		CHECK(!AlignPreviewZ(bad, city, original) && original == -16.55f);
	}
	float incompatible = 0.0f;
	CHECK(!AlignPreviewZ(city, ramp, incompatible) && incompatible == 0.0f);
	std::printf("GateGround PASS: Save2263, both directions, stable repeat, identity, bounds and fallback\n");
}

void TestCityGates()
{
	using namespace Portal::CityGate;
	constexpr Link leaving{ 0x1A26F, kTamriel, 0x1B1F3, 0x1B1F1, 4, -2 };
	constexpr Link entering{ kTamriel, 0x1A26F, 0x1B1F1, 0x1B1F3, 4, -2 };
	CHECK(Eligible(leaving, 0x50973, 0x50973, 0x1B1F3));
	CHECK(Eligible(entering, 0x50973, 0x50973, 0x1B1F1));
	CHECK(!Eligible(entering, 0x50973, 0x50973, 0x1B1F3));
	CHECK(!Eligible(entering, 0x50973, 0x6597B, 0x1B1F1));
	CHECK(!WorldPair(kTamriel, kTamriel));
	CHECK(!WorldPair(0x1A26F, 0x16BB4));
	CHECK(!WorldPair(0, kTamriel));
	CHECK(!WorldPair(0xDEAD, kTamriel));
	CHECK(!GateBase(0x37EDF, 0x180D8));
	CHECK(!GateBase(0x16BB4, 0x4D6ED));
	CHECK(CandidateBase(kTamriel, 0x50973));
	CHECK(CandidateBase(0x1A26F, 0x50973));
	CHECK(!CandidateBase(0x16BB4, 0x50973));
	CHECK(!CandidateBase(kTamriel, 0x4D6ED));
	CHECK(!CandidateBase(kTamriel, 0x180D8));
	CHECK(VertexHalfWidthLimit(entering, entering.sourceDoor, 200.0f) == 256.0f);
	CHECK(VertexHalfWidthLimit(entering, entering.linkedDoor, 200.0f) >= 233.0f);
	CHECK(VertexHalfWidthLimit(leaving, leaving.sourceDoor, 200.0f) >= 233.0f);
	CHECK(VertexHalfWidthLimit(leaving, leaving.linkedDoor, 200.0f) >= 212.0f);
	CHECK(VertexHalfWidthLimit(entering, 0x1341F, 200.0f) == 200.0f);
	CHECK(VertexHalfWidthLimit({}, entering.linkedDoor, 200.0f) == 200.0f);
	CHECK(VertexHalfWidthLimit({kTamriel, kTamriel, 1, 2, 4, -2}, 1, 200.0f) == 200.0f);
	CHECK(MayOpen(entering, entering, true, true, true));
	CHECK(!MayOpen(entering, leaving, true, true, true));
	CHECK(!MayOpen(entering, entering, false, true, true));
	CHECK(!MayOpen(entering, entering, true, false, true));
	CHECK(!MayOpen(entering, entering, true, true, false));
	for (int field = 0; field < 6; ++field) {
		auto other = entering;
		switch (field) {
		case 0: ++other.sourceWorld; break;
		case 1: ++other.destinationWorld; break;
		case 2: ++other.sourceDoor; break;
		case 3: ++other.linkedDoor; break;
		case 4: ++other.x; break;
		case 5: ++other.y; break;
		}
		CHECK(!MayOpen(entering, other, true, true, true));
	}
	struct Example { std::uint32_t world, inside, outside, left, right; };
	for (auto p : std::array{
		Example{ 0x1691D, 0x55FCA, 0x55FCB, 0x9F27C, 0x9F27C },
		Example{ 0x16BB4, 0x42285, 0x42286, 0x713DE, 0x8A1F9 },
		Example{ 0x16D71, 0x1C38B, 0x1C389, 0x6597B, 0x6597B },
		Example{ 0x37EDF, 0x101D9D, 0x101D9E, 0x97BE6, 0x97BE6 } }) {
		CHECK(CandidateBase(p.world, p.left));
		CHECK(CandidateBase(kTamriel, p.right));
		CHECK(Eligible({ p.world, kTamriel, p.inside, p.outside, 0, 0 }, p.left, p.right, p.inside));
		CHECK(Eligible({ kTamriel, p.world, p.outside, p.inside, 0, 0 }, p.right, p.left, p.outside));
	}
	std::printf("CityGate PASS: five cities both ways, same-grid mismatch, link, readiness, exclusions, gate width\n");
}

void TestDoorSwitch()
{
	Portal::Scanner::DoorSwitch gate;
	// Disabled, no existing exterior, and interior candidates retain normal timing.
	CHECK(!gate.Wait(false, true, true, false, 280, 0.4f, true));
	CHECK(!gate.Wait(true, false, true, false, 280, 0.4f, true));
	CHECK(!gate.Wait(true, true, false, false, 280, 0.4f, true));
	// A stall cannot immediately expire a new candidate. Rapid gaze changes restart it.
	for (int turn = 0; turn < 8; ++turn) {
		CHECK(gate.Wait(true, true, true, false, 284, 4.0f, true));
		CHECK(gate.Wait(true, true, true, true, 284, 4.0f, true));
		for (int i = 0; i < 10; ++i) CHECK(gate.Wait(true, true, true, true, 284, 0.05f, true));
	}
	CHECK(gate.Wait(true, true, true, true, 237, 0.03f, true));
	CHECK(gate.Wait(true, true, true, true, 236, 0.03f, true));
	CHECK(gate.Wait(true, true, true, true, 236, 0.1f, true));
	CHECK(!gate.Wait(true, true, true, true, 236, 0.1f, true));
	CHECK(!gate.Wait(true, true, true, false, 213, 0.1f, false));
	for (int i = 0; i < 3; ++i) CHECK(gate.Wait(true, true, true, true, 150, 0.1f, true));
	CHECK(!gate.Wait(true, true, true, false, 250, 0.03f, false));
	for (int i = 0; i < 19; ++i) CHECK(gate.Wait(true, true, true, true, 250, 0.10f, true));
	CHECK(!gate.Wait(true, true, true, true, 250, 0.10f, true));
	CHECK(!gate.Wait(false, true, true, true, 250, 0.10f, true) && !gate.tracking);
	std::printf("DoorSwitch PASS: off, first attach, interior, rapid turns, stall, 0.3s blocked, 48 units + 0.8s, 2s dwell\n");
}

unsigned fallbackCalls = 0;
Frame StepWorld()
{
	++fallbackCalls;
	return { 77, 2, 1, 11, 12, true };
}

void TestWindows(Device& d, bool dump)
{
	std::ostringstream output;
	auto saved = spdlog::default_logger();
	auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(output);
	auto log = std::make_shared<spdlog::logger>("readback", sink);
	log->set_pattern("[%H:%M:%S.%e] [%l] %v");
	spdlog::set_default_logger(log);
	std::vector<std::uint32_t> data(640 * 360, 0x00003400u);
	auto src = d.Source(DXGI_FORMAT_R16G16_FLOAT, data.data(), 640 * 4);
	auto* ctx = d.ctx.Get();
	testSource = { ctx, src.Get() };
	const D3D11_VIEWPORT vp{ 0, 0, 320, 180, 0, 1 };
	ctx->RSSetViewports(1, &vp);
	const auto drain = [&]() {
		ctx->Flush();
		for (int i = 0; i < 15; ++i) {
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
			View idle;
			CHECK(!Sampling());
		}
	};
	Configure(false, true);
	{ View unarmed(std::chrono::steady_clock::now(), StepWorld); }
	CHECK(fallbackCalls == 0);
	SetWorldMotionDue(true);
	std::thread otherThread([] { View foreign(std::chrono::steady_clock::now(), StepWorld); });
	otherThread.join();
	CHECK(fallbackCalls == 0);
	{
		View off(std::chrono::steady_clock::now(), StepWorld);
		{ View nested(std::chrono::steady_clock::now(), StepWorld); }
		CHECK(fallbackCalls == 1 && !Sampling());
	}
	{ View repeated(std::chrono::steady_clock::now(), StepWorld); }
	CHECK(fallbackCalls == 1);
	SetWorldMotionDue(true);
	{
		PlayerScope enclosing({});
		View covered(std::chrono::steady_clock::now(), StepWorld);
		CHECK(fallbackCalls == 1 && !Sampling());
	}
	{ View afterPlayer(std::chrono::steady_clock::now(), StepWorld); }
	CHECK(fallbackCalls == 1);
	SetWorldMotionDue(true);
	RequestReset();
	{ View afterReset(std::chrono::steady_clock::now(), StepWorld); }
	CHECK(fallbackCalls == 1);
	OpenPreview(true, 0x165D9, 0x1A276);
	HotCut(0x1A276);
	{
		View off;
		CHECK(!Sampling());
	}
	CHECK(output.str().find("begin win=") == std::string::npos);
	Configure(true, true);
	OpenPreview(true, 0x165D9, 0x1A276);
	{
		PlayerScope outer({ 0, 0, 0, 0, 12 });
		View preview;
		CHECK(Sampling());
		Capture(Stage::composite, false, 320, 180);
		Capture(Stage::composite, false, 320, 180);
		Capture(Stage::world, false, 320, 180);
	}
	{
		HotCut(0x1A276);
		PlayerScope outer({ 1, 1, 2, 0, 0 });
		View arrival;
		Capture(Stage::composite, false, 320, 180);
		// Change the source between stages. A deferred CPU read must keep the earlier GPU values.
		std::fill(data.begin(), data.end(), 0u);
		ctx->UpdateSubresource(src.Get(), 0, nullptr, data.data(), 640 * 4, 0);
		Capture(Stage::world, false, 320, 180);
	}
	{
		PlayerScope wake({ 1, 2, 1, 7, 0 });
		// No RenderWorld here. The late fallback must use the actual pass viewport.
	}
	{
		HotCut(0x165B5);
		View quickReturn;
		Capture(Stage::world, false, 320, 180);
	}
	const auto expire = [] {
		View idle(std::chrono::steady_clock::now() + std::chrono::seconds(21));
		CHECK(!Sampling());
	};
	expire();
	drain();
	const auto has = [&](const std::string& needle) { return output.str().find(needle) != std::string::npos; };
	CHECK(has("end win=1 trip=0 phase=preview reason=transition views=1 selected=1 queued=2 read=2 composite=1 world=1 view=0"));
	CHECK(has("end win=2 trip=1 phase=post reason=transition views=2 selected=2 queued=3 read=3 composite=1 world=1 view=1"));
	CHECK(has("end win=3 trip=2 phase=post reason=elapsed views=1 selected=1 queued=1 read=1"));
	CHECK(has("stage=view menu=false merged=false cpuFix=7 mergedFix=0 format=34 tex=640x360 area=320x180 via=passVP"));
	CHECK(has("stage=world menu=false merged=false cpuFix=0 mergedFix=0 format=34 tex=640x360 area=320x180 via=mainVP finite=7680 zero=7680"));
	CHECK(has("stage=composite menu=false merged=false cpuFix=0 mergedFix=0 format=34 tex=640x360 area=320x180 via=mainVP finite=7680 zero=0"));
	CHECK(has("result=ALL_ZERO") && has("result=SAMPLED") && has("mergedFix=12"));
	const auto issued = output.str().find(" issued=");
	CHECK(issued != std::string::npos && output.str()[issued + 10] == ':' && output.str()[issued + 13] == ':' && output.str()[issued + 16] == '.');
	{
		HotCut(0x1A275);
		View beforeReset;
		Capture(Stage::world, true, 320, 180);
		RequestReset();
		CHECK(!Sampling());
	}
	drain();
	CHECK(has("end win=4 trip=3 phase=post reason=reset") && !has("sample win=4"));
	testSource = {};
	HotCut(0x1A276);
	{ PlayerScope missing({ 4, 1, 2, 0, 0 }); }
	expire();
	drain();
	CHECK(has("skip win=5 trip=4 rv=1 stage=view op=source") && has("result=NO_READ"));
	CHECK(has("rejected=1 overflow=0 worldSteps=0"));
	testSource = { ctx, src.Get() };
	ctx->RSSetViewports(0, nullptr);
	HotCut(0x1A276);
	{ PlayerScope dimensions({ 5, 1, 2, 0, 0 }); }
	expire();
	drain();
	CHECK(has("tex=640x360 area=640x360 via=fullRT") && has("fullFallback=1"));
	HotCut(0x1A276);
	{ PlayerScope timeout({ 6, 1, 2, 0, 0 }); }
	testSource = {};
	expire();
	for (int i = 0; i < 64; ++i) { View idle; }
	CHECK(has("op=timeout") && has("end win=7 trip=6 phase=post reason=elapsed"));
	// A same-format view of a different texture cannot establish a typeless resource's encoding.
	auto family = d.Source(DXGI_FORMAT_R16G16_TYPELESS, data.data(), 640 * 4);
	D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
	desc.Format = DXGI_FORMAT_R16G16_FLOAT;
	desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	desc.Texture2D.MipLevels = 1;
	ComPtr<ID3D11ShaderResourceView> valid, foreign;
	CHECK(d.dev->CreateShaderResourceView(family.Get(), &desc, valid.GetAddressOf()) == S_OK);
	CHECK(d.dev->CreateShaderResourceView(src.Get(), &desc, foreign.GetAddressOf()) == S_OK);
	testSource = { ctx, family.Get(), foreign.Get() };
	HotCut(0x1A276);
	{ PlayerScope mismatch({ 7, 1, 2, 0, 0 }); }
	expire();
	drain();
	CHECK(has("end win=8 trip=7 phase=post reason=elapsed views=1 selected=1 queued=0 read=0"));
	testSource.srv = valid.Get();
	HotCut(0x1A276);
	{
		View typed;
		Capture(Stage::composite, false, 320, 180);
		Capture(Stage::world, false, 320, 180);
	}
	expire();
	drain();
	CHECK(has("end win=9 trip=8 phase=post reason=elapsed views=1 selected=1 queued=2 read=2 composite=1 world=1 view=0"));

	// Regression: no outer PlayerView callback during a merged preview or a HOT CUT.
	testSource = { ctx, src.Get() };
	const auto render = [&] {
		CHECK(Sampling());
		Capture(Stage::composite, false, 320, 180);
		Capture(Stage::world, false, 320, 180);
	};
	OpenPreview(true, 0x75D7F, 0x1A275);
	{
		View world;
		{ View reentrant; CHECK(!Sampling()); }
		render();
	}
	ClosePreview();
	HotCut(0x1A275);
	ClosePreview();  // A delayed unmerge must not cancel the post-cut event.
	const auto t0 = std::chrono::steady_clock::now();
	{ View world(t0); render(); }
	{ View finalWorld(t0 + std::chrono::milliseconds(5999)); render(); }
	{ View finished(t0 + std::chrono::milliseconds(6000)); CHECK(!Sampling()); }
	drain();
	CHECK(has("end win=10 trip=8 phase=preview reason=transition views=1 selected=1 queued=2 read=2 composite=1 world=1 view=0"));
	CHECK(has("end win=11 trip=9 phase=post reason=elapsed views=2 selected=2 queued=4 read=4 composite=2 world=2 view=0"));
	CHECK(has("hasPlayer=false cpuCut=0 settleFrame=0 slot=0") && has("hasPlayer=true cpuCut=1"));
	CHECK(has("nestedWorld=1 lateViews=1") && has("nestedWorld=0 lateViews=0"));
	// Replace a preview without an intervening idle view. A stale world must not submit into the new window.
	OpenPreview(false, 0x1, 0x165B5);
	{
		View world;
		CHECK(Sampling());
		ClosePreview();
		OpenPreview(false, 0x2, 0x165B5);
		CHECK(!Sampling());
		Capture(Stage::world, false, 320, 180);
	}
	{ View next; render(); }
	ClosePreview();
	drain();
	CHECK(has("end win=12 trip=9 phase=preview reason=transition views=1 selected=1 queued=0 read=0"));
	CHECK(has("end win=13 trip=9 phase=preview reason=finished views=1 selected=1 queued=2 read=2"));
	OpenPreview(true, 1, 2);
	{ View pending; render(); Configure(false, false); CHECK(!Sampling()); }
	drain();
	CHECK(has("end win=14 trip=9 phase=preview reason=reset") && !has("sample win=14"));
	Configure(true, true);
	HotCut(0x1A276);
	SetWorldMotionDue(true);
	{
		View world(std::chrono::steady_clock::now(), StepWorld);
		{ View nested(std::chrono::steady_clock::now(), StepWorld); CHECK(!Sampling()); }
		render();
	}
	expire();
	drain();
	CHECK(fallbackCalls == 2 && has("hasPlayer=false cpuCut=77 settleFrame=2 slot=1"));
	CHECK(has("worldMotion=true") && has("worldMotion=false"));
	CHECK(has("rejected=0 overflow=0 worldSteps=1"));
	CHECK(has("end win=15 trip=10 phase=post reason=elapsed views=1 selected=1 queued=2 read=2"));
	std::printf("WorldMotion PASS: CPU step with probe off, same thread, player precedence, nested/repeat dedup, reset, world metadata\n");
	std::printf("Route PASS world-only preview=2 post=4, 6000ms edge, CPU metadata, nested dedup, door replacement, disable\n");
	testSource = {};
	spdlog::set_default_logger(saved);
	if (dump) std::printf("%s", output.str().c_str());
	std::printf("Window PASS: off, dual-stage, dedup, transition, fallback, reset, no-source, full-RT, timeout, typeless owner\n");
}

static void TestWeather()
{
	using namespace Portal::WeatherPreview;
	const State host{ 1, 0, 1, 1.f }, match{ 2, 0, 0, 1.f }, stale{ 3, 0, 0, 1.f }, pending{ 2, 3, 0, .8f };
	CHECK(Select(true, true, host, 2, &match) == Choice::matched);
	CHECK(!Replace(Choice::matched) && !Replace(Choice::legacy));
	CHECK(Select(true, true, host, 2, &stale) == Choice::different);
	CHECK(Select(true, true, host, 2, &pending) == Choice::blending);
	CHECK(Select(true, true, host, 2, nullptr) == Choice::missing);
	CHECK(Replace(Choice::different) && Replace(Choice::missing) && Replace(Choice::blending));
	CHECK(Select(false, true, host, 2, &stale) == Choice::legacy);
	CHECK(Select(true, false, host, 2, &stale) == Choice::legacy);
	CHECK(Select(true, true, host, 0, &stale) == Choice::legacy);
	for (const auto& bad : { State{}, pending, State{1,0,7,1.f}, State{1,0,0,.5f},
		State{1,0,0,std::numeric_limits<float>::quiet_NaN()} })
		CHECK(Select(true, true, bad, 2, &stale) == Choice::legacy);
	CHECK(!Decode({}));
	CHECK(!Decode(std::vector<unsigned char>(316331)));
	// Universal DIAL_Marker VMAD parser + transition guard tests.
	auto buildSyntheticDialEsp = [](std::uint16_t objFmt, std::uint32_t refrFid, std::uint32_t pairCount) {
		std::vector<unsigned char> esp;
		auto pushU8 = [&](std::uint8_t v) { esp.push_back(v); };
		auto pushU16 = [&](std::uint16_t v) {
			unsigned char b[2]; std::memcpy(b, &v, 2); esp.insert(esp.end(), b, b + 2);
		};
		auto pushU32 = [&](std::uint32_t v) {
			unsigned char b[4]; std::memcpy(b, &v, 4); esp.insert(esp.end(), b, b + 4);
		};
		auto pushStr = [&](std::string_view s) { esp.insert(esp.end(), s.begin(), s.end()); };
		auto pushRecHdr = [&](const char tag[4], std::uint32_t sz, std::uint32_t flags, std::uint32_t fid) {
			pushStr({ tag, 4 }); pushU32(sz); pushU32(flags); pushU32(fid); pushU32(0); pushU32(0);
		};
		// TES4 with MAST Skyrim.esm + DIAL.esp
		std::vector<unsigned char> tes4Body;
		auto addMast = [&](const char* name) {
			const auto len = static_cast<std::uint16_t>(std::strlen(name) + 1);
			tes4Body.insert(tes4Body.end(), { 'M','A','S','T' });
			unsigned char lb[2]; std::memcpy(lb, &len, 2); tes4Body.insert(tes4Body.end(), lb, lb + 2);
			tes4Body.insert(tes4Body.end(), name, name + len);
		};
		addMast("Skyrim.esm");
		addMast("DIAL.esp");
		pushRecHdr("TES4", static_cast<std::uint32_t>(tes4Body.size()), 0, 0);
		esp.insert(esp.end(), tes4Body.begin(), tes4Body.end());

		// Build VMAD payload with mixed-case DIAL_MarkerScript and all property types
		std::vector<unsigned char> vmad;
		auto vU8 = [&](std::uint8_t v) { vmad.push_back(v); };
		auto vU16 = [&](std::uint16_t v) { unsigned char b[2]; std::memcpy(b, &v, 2); vmad.insert(vmad.end(), b, b + 2); };
		auto vU32 = [&](std::uint32_t v) { unsigned char b[4]; std::memcpy(b, &v, 4); vmad.insert(vmad.end(), b, b + 4); };
		auto vWStr = [&](std::string_view s) { vU16(static_cast<std::uint16_t>(s.size())); vmad.insert(vmad.end(), s.begin(), s.end()); };
		auto vObj = [&](std::uint32_t fid) {
			if (objFmt == 2) { vU32(0xFFFF0000u); vU32(fid); }
			else { vU32(fid); vU32(0x0000FFFFu); }
		};
		vU16(5); vU16(objFmt); vU16(1); // version=5, objFmt, 1 script
		vWStr("dial_markerscript"); vU8(0); vU16(5); // 5 props
		vWStr("PlayerRef"); vU8(1); vU8(1); vObj(0x00000014u);
		vWStr("DIAL_Weather"); vU8(5); vU8(1); vU8(0);
		vWStr("Note"); vU8(2); vU8(1); vWStr("ok");
		vWStr("dialweathers"); vU8(11); vU8(1); vU32(pairCount);
		for (std::uint32_t i = 0; i < pairCount; ++i) vObj(0x02001000u + i); // self index (2)
		vWStr("Weathers"); vU8(11); vU8(1); vU32(pairCount);
		for (std::uint32_t i = 0; i < pairCount; ++i) vObj(0x000C8220u + i); // Skyrim.esm index (0)

		std::vector<unsigned char> refrBody;
		refrBody.insert(refrBody.end(), { 'V','M','A','D' });
		const auto vlen = static_cast<std::uint16_t>(vmad.size());
		unsigned char vb[2]; std::memcpy(vb, &vlen, 2); refrBody.insert(refrBody.end(), vb, vb + 2);
		refrBody.insert(refrBody.end(), vmad.begin(), vmad.end());

		const std::uint32_t refrTotal = 24u + static_cast<std::uint32_t>(refrBody.size());
		pushRecHdr("GRUP", 24u + refrTotal, 0, 0);
		pushRecHdr("REFR", static_cast<std::uint32_t>(refrBody.size()), 0x400u, refrFid);
		esp.insert(esp.end(), refrBody.begin(), refrBody.end());
		return esp;
	};
	for (const auto fmt : { std::uint16_t(2), std::uint16_t(1) }) {
		const auto bytes = buildSyntheticDialEsp(fmt, fmt == 2 ? 0x01000E12u : 0x02009999u, 3u);
		const auto raw = DecodePlugin(bytes, "DIAL_Custom.esp", kDialMarkerLocalFormID);
		CHECK(raw && raw->files.size() == 3 && raw->files[2] == "DIAL_Custom.esp" && raw->rows.size() == 3);
		const auto resolved = ResolvePlugin(*raw, [](std::uint32_t local, std::string_view plugin) -> std::uint32_t {
			if (plugin == "Skyrim.esm") return local;
			if (plugin == "DIAL_Custom.esp") return 0xFE010000u | (local & 0xFFFu);
			return 0u;
		});
		CHECK(resolved && resolved->size() == 3 && (*resolved)[0].host == 0xFE010000u && (*resolved)[0].outside == 0x000C8220u);
	}
	// Transition guard: DIAL entry snap window holds outgoing outdoor storm weather instead of flashing sunny.
	const State dialEntry{ 0xFE11F859u, 0x000C8220u, 0u, 0.05f };
	const State stormSnap{ 0x000C8220u, 0u, 0u, 1.0f };
	const auto entryRes = ResolveTarget(true, true, dialEntry, 0x6A0053BEu, 0u, true, &stormSnap);
	CHECK(entryRes.choice == Choice::matched && entryRes.target == 0x000C8220u && entryRes.fromOutgoing);
	// DIAL mid-interior weather transition tracks outdoor pair smoothly.
	const State dialMidLow{ 0xFE000002u, 0xFE000001u, 0u, 0.25f };
	const auto midLow = ResolveTarget(true, true, dialMidLow, 0x00000020u, 0x00000010u, false, &stormSnap);
	CHECK(midLow.choice == Choice::different && midLow.target == 0x00000010u && !midLow.fromOutgoing);
	const State dialMidHigh{ 0xFE000002u, 0xFE000001u, 0u, 0.75f };
	const auto midHigh = ResolveTarget(true, true, dialMidHigh, 0x00000020u, 0x00000010u, false, &stormSnap);
	CHECK(midHigh.choice == Choice::different && midHigh.target == 0x00000020u && !midHigh.fromOutgoing);
	// Non-DIAL vanilla interior still surfaces direct sky weather target for precipitation & wetness.
	const State vanillaStorm{ 0x000C8220u, 0u, 0u, 1.0f };
	const auto vanillaRes = ResolveTarget(true, true, vanillaStorm, 0u, 0u, false, nullptr);
	CHECK(vanillaRes.choice == Choice::legacy && vanillaRes.target == 0x000C8220u && !vanillaRes.fromOutgoing);

	Schedule s;
	CHECK(!s.Due(49) && s.Due(50) && !s.Due(50));
	CHECK(s.Due(1100) && !s.Due(1101) && !s.Done());
	CHECK(s.Due(5000) && s.Done() && !s.Due(5050));
	Schedule expired;
	CHECK(!expired.Due(6000) && expired.Done());
	std::printf("Weather PASS: universal VMAD, transition guard, non-DIAL target, scope, override, blend, deadlines\n");
}

// Optional fixture. Supply a local ESP, seven runtime master prefixes and
// archived host/snapshot/arrival triples. No game binary ships with the tests.
static void ReplayWeather(const char* path)
{
	using namespace Portal::WeatherPreview;
	std::ifstream input(path, std::ios::binary | std::ios::ate);
	const auto rows = ReadMapping(input);
	CHECK(rows);
	std::array<std::uint32_t, kFiles.size()> prefixes{};
	for (auto& prefix : prefixes) CHECK(std::cin >> std::hex >> prefix);
	auto resolve = [&](std::uint32_t id, std::string_view plugin) {
		return prefixes.at(std::ranges::find(kFiles, plugin) - kFiles.begin()) | id;
	};
	const auto pairs = Resolve(*rows, resolve);
	CHECK(pairs);
	auto bad = *rows;
	bad[1].host = bad[0].host;
	CHECK(!Resolve(bad, resolve));
	CHECK(!Resolve(*rows, [](auto, auto) { return 0u; }));
	for (const auto& row : *pairs) std::printf("pair %08X %08X\n", row.host, row.outside);
	std::uint32_t id{}, old{}, actual{}, same{}, cold{}, changed{};
	while (std::cin >> std::hex >> id >> old >> actual) {
		auto it = std::ranges::find(*pairs, id, &Record::host);
		CHECK(it != pairs->end());
		const State host{ id, 0, 0, 1.f }, snap{ old, 0, 0, 1.f };
		const auto choice = Select(true, true, host, it->outside, old ? &snap : nullptr);
		CHECK(choice != Choice::legacy);
		const auto result = Replace(choice) ? it->outside : old;
		CHECK(actual == result);
		if (choice == Choice::matched) ++same;
		else if (choice == Choice::missing) ++cold;
		else ++changed;
		std::printf("sample %08X %08X -> %08X actual=%08X\n", id, old, result, actual);
	}
	CHECK(changed + same + cold > 0);
	std::printf("Replay PASS: changed=%u same=%u cold=%u\n", changed, same, cold);
}

int main(int argc, char** argv)
{
	TestWeather();
	if (argc == 3 && std::string_view(argv[1]) == "--weather-replay") {
		ReplayWeather(argv[2]);
		return 0;
	}
	TestDoorSwitch();
	TestCityGates();
	TestWhiterunGround();
	TestGateRecovery();
	TestGateFallback();
	TestInteriorActors();
	TestActorFrames();
	TestActorWindows();
	TestPreviewSafety();
	TestPreviewCull();
	TestActorAperture();
		TestGatePreview();
	TestGateVisibility();
	TestSwitchPress();
	TestWaterPreview();
	TestSweptWater();
	TestReturnGaze();
	TestColdStatics();
	TestUnverifiedWater();
	TestColdScenery();
	TestSceneryTrace();
	TestAttachmentTrace();
	TestBorrowedRecovery();
	TestMotionSlots();
	Device warp, other, hw;
	CHECK(warp.Create(D3D_DRIVER_TYPE_WARP) == S_OK);
	CHECK(other.Create(D3D_DRIVER_TYPE_WARP) == S_OK);
	std::printf("WARP ");
	Run(warp, other);
	TestWindows(warp, argc == 2 && std::string_view(argv[1]) == "--dump-probe");
	const auto hr = hw.Create(D3D_DRIVER_TYPE_HARDWARE);
	if (SUCCEEDED(hr)) {
		std::printf("Hardware ");
		Run(hw, warp);
	} else {
		std::printf("Hardware skipped hr=0x%08lX\n", static_cast<unsigned long>(hr));
	}
}
