#include "MotionProbe.h"
#include "MotionReadback.h"

#include <spdlog/spdlog.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <utility>

namespace Portal::MotionProbe
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		constexpr const char* kNames[]{ "composite", "world", "view" };
		constexpr unsigned kMaxLag = 60;
		constexpr unsigned kRingSize = 12;
		constexpr unsigned kMaxSamples = 96;
		constexpr unsigned Index(Stage stage) noexcept { return static_cast<unsigned>(stage); }

		enum class Phase : std::uint16_t { idle, interior, exterior, post };
		struct Signal
		{
			std::uint32_t trip{};  // HOT CUT ordinal, independent of M4j's CPU settle arm counter.
			std::uint16_t event{};
			Phase phase{};
			bool operator==(const Signal&) const = default;
		};
		static_assert(sizeof(Signal) == 8 && std::atomic<Signal>::is_always_lock_free);
		std::atomic<Signal> published{ Signal{} };
		std::atomic<std::uint64_t> playerCalls{}, worldCalls{};
		thread_local const Frame* playerFrame = nullptr;
		thread_local std::uint64_t localWorldCalls{};
		thread_local unsigned worldDepth{};
		thread_local bool worldMotionDue{};

		struct Window
		{
			std::uint64_t id{};
			Signal signal{};
			unsigned nestedWorld{}, lateViews{};
			bool post{}, exterior{};
			Clock::time_point begin{}, last{};
			const char* closed{};
			unsigned views{}, selected{}, queued{}, pending{}, failed{}, dropped{}, fallbackArea{};
			unsigned rejected{}, overflow{}, worldSteps{};
			double worldTotalMs{}, worldMaxMs{};
			unsigned reads[3]{};
			std::uint64_t finite{}, zero{}, bad{}, over64{}, overScreen{};
			double peak{ -1 };
			unsigned peakFrame{};
		};

		struct Stamp
		{
			Window* window{};  // Fixed storage. No reuse until its pending count reaches zero.
			Frame frame{};
			std::uint64_t serial{};
			unsigned view{}, elapsedMs{};
			Stage stage{};
			bool menu{}, hasPlayer{};
			Region allocation{};
			const char* extent{};
		};

		struct Slot
		{
			Transfer io;
			Stamp stamp;
		};

		std::atomic<bool> enabled{ false }, reset{ false }, work{ false };
		std::atomic_flag busy = ATOMIC_FLAG_INIT;
		thread_local bool selected = false;
		std::uint64_t generation{}, serial{};
		std::array<Window, 4> windows{};
		std::array<Slot, kRingSize> slots{};
		Window* current{};
		Stamp stamp{};
		unsigned attempted{};

		void Publish(Phase phase, std::uint32_t door = 0, std::uint32_t cell = 0, bool closingPreview = false) noexcept
		{
			Signal old = published.load(std::memory_order_acquire), next{};
			for (;;) {
				if (phase != Phase::idle && !enabled.load(std::memory_order_acquire)) return;
				if (closingPreview && old.phase != Phase::interior && old.phase != Phase::exterior) return;
				next = { old.trip + (phase == Phase::post ? 1u : 0u), static_cast<std::uint16_t>(old.event + 1u), phase };
				if (published.compare_exchange_strong(old, next, std::memory_order_acq_rel)) break;
				if (closingPreview) return;  // A more recent event owns the window.
			}
			if (!enabled.load(std::memory_order_acquire)) return;
			try {
				spdlog::info("[GPU-MV] mark event={} trip={} phase={} door={:08X} cell={:08X} playerCalls={} worldCalls={}",
					next.event, next.trip, phase == Phase::idle ? "idle" : (phase == Phase::post ? "post" : "preview"),
					door, cell, playerCalls.load(std::memory_order_relaxed), worldCalls.load(std::memory_order_relaxed));
			} catch (...) {}
		}

		void Clear() noexcept
		{
			for (auto& s : slots) s = {};
			windows = {};
			current = nullptr;
			selected = false;
			work.store(false, std::memory_order_release);
		}

		void Report(Window& w)
		{
			const auto reads = w.reads[0] + w.reads[1] + w.reads[2];
			spdlog::info("[GPU-MV] end win={} trip={} phase={} reason={} views={} selected={} queued={} read={} composite={} world={} view={} failed={} dropped={} fullFallback={} finite={} zero={} bad={} gt64={} geScreen={} peakPx={:.3g} peakFrame={} event={} nestedWorld={} lateViews={} rejected={} overflow={} worldSteps={} worldTotalMs={:.3f} worldMaxMs={:.3f} result={}",
				w.id, w.signal.trip, w.post ? "post" : "preview", w.closed, w.views, w.selected, w.queued, reads,
				w.reads[0], w.reads[1], w.reads[2], w.failed, w.dropped, w.fallbackArea, w.finite, w.zero,
				w.bad, w.over64, w.overScreen, w.peak, w.peakFrame, w.signal.event, w.nestedWorld, w.lateViews,
				w.rejected, w.overflow, w.worldSteps, w.worldTotalMs, w.worldMaxMs,
				!reads ? "NO_READ" : (!w.finite ? "NO_FINITE" : (w.zero == w.finite && !w.bad ? "ALL_ZERO" : "SAMPLED")));
			w = {};
		}

		void Discard(Window& w, const char* reason)
		{
			for (auto& s : slots) {
				if (s.io.pending && s.stamp.window == &w) {
					s = {};
					++w.dropped;
				}
			}
			w.pending = 0;
			w.closed = reason;
			Report(w);
		}

		void Failure(const Stamp& tag, const char* what, HRESULT hr, UINT format = 0)
		{
			auto& w = *tag.window;
			if (++w.failed <= 4) {
				spdlog::warn("[GPU-MV] skip win={} trip={} rv={} stage={} op={} hr=0x{:08X} format={} tex={}x{}",
					w.id, w.signal.trip, tag.view, kNames[Index(tag.stage)], what, static_cast<UINT>(hr), format, tag.allocation.width, tag.allocation.height);
			}
		}

		void Record(const Slot& s, const Stats& stats)
		{
			const auto& t = s.stamp;
			const auto& f = t.frame;
			auto& w = *t.window;
			++w.reads[Index(t.stage)];
			w.finite += stats.finite;
			w.zero += stats.zero;
			w.bad += stats.bad;
			w.over64 += stats.over64;
			w.overScreen += stats.overScreen;
			if (stats.maxPixels > w.peak) {
				w.peak = stats.maxPixels;
				w.peakFrame = t.view;
			}
			const auto n = std::max(1u, stats.finite);
			spdlog::info("[GPU-MV] sample win={} trip={} phase={} rv={} event={} hasPlayer={} cpuCut={} settleFrame={} slot={} tMs={} lag={} stage={} menu={} merged={} cpuFix={} mergedFix={} format={} tex={}x{} area={}x{} via={} finite={} zero={} bad={} firstBad=({},{}) gt1={} gt16={} gt64={} geScreen={} centerGt16={} meanUV=({:.5g},{:.5g}) peakPx={:.5g} peakUV=({:.6g},{:.6g}) xy=({},{}) hash={:016X} issued={:02}:{:02}:{:02}.{:03} worldMotion={}",
				w.id, w.signal.trip, w.post ? "post" : "preview", t.view, w.signal.event, t.hasPlayer, f.cut, f.settleFrame, f.slot, t.elapsedMs, serial - t.serial,
				kNames[Index(t.stage)], t.menu, !w.post, f.cpuFix, f.mergedFix, static_cast<UINT>(s.io.format),
				t.allocation.width, t.allocation.height, s.io.area.width, s.io.area.height, t.extent,
				stats.finite, stats.zero, stats.bad, stats.badX, stats.badY, stats.over1, stats.over16, stats.over64,
				stats.overScreen, stats.centerOver16, stats.sumU / n, stats.sumV / n, stats.maxPixels,
				stats.peakU, stats.peakV, stats.peakX, stats.peakY, stats.hash,
				s.io.issued.wHour, s.io.issued.wMinute, s.io.issued.wSecond, s.io.issued.wMilliseconds, f.worldMotion);
		}

		void Drain()
		{
			ID3D11DeviceContext* ctx = nullptr;
			for (auto& s : slots) {
				if (!s.io.pending) continue;
				if (!ctx) ctx = RendererSource().context;
				Stats stats{};
				const HRESULT hr = ctx ? s.io.Poll(ctx, stats) : S_FALSE;
				if (hr == S_FALSE && serial - s.stamp.serial < kMaxLag) continue;
				--s.stamp.window->pending;
				if (hr == S_OK) {
					Record(s, stats);
				} else {
					Failure(s.stamp, hr == S_FALSE ? "timeout" : s.io.pollOp, hr, static_cast<UINT>(s.io.format));
					s = {};
				}
			}
			for (auto& w : windows) {
				if (w.closed && !w.pending) Report(w);
			}
		}

		Window* Start(Signal signal, Clock::time_point now)
		{
			auto it = std::min_element(windows.begin(), windows.end(), [](auto& a, auto& b) { return a.id < b.id; });
			if (it->id) Discard(*it, "backlog");
			auto& w = *it;
			w.id = ++generation;
			w.signal = signal;
			w.post = signal.phase == Phase::post;
			w.exterior = signal.phase == Phase::exterior;
			w.begin = w.last = now;
			spdlog::info("[GPU-MV] begin win={} trip={} phase={} event={} previewExterior={} samplesPerRead={}",
				w.id, signal.trip, w.post ? "post" : "preview", signal.event, w.exterior, kSamples);
			return &w;
		}

		void Begin(Clock::time_point now, bool late, const Frame& fallback, double stepMs)
		{
			++serial;
			if (reset.exchange(false, std::memory_order_acq_rel)) {
				for (auto& w : windows) {
					if (w.id) Discard(w, "reset");
				}
				Clear();
			}
			auto signal = published.load(std::memory_order_acquire);
			bool observe = enabled.load(std::memory_order_acquire) && signal.phase != Phase::idle;
			const bool post = signal.phase == Phase::post;
			if (current && (!observe || signal != current->signal)) {
				current->closed = !observe ? "finished" : "transition";
				current = nullptr;
			}
			if (current && (current->selected >= kMaxSamples || now - current->begin >= std::chrono::seconds(post ? 6 : 20))) {
				// Retire this event only. A new door or cut published concurrently wins.
				auto idle = signal;
				idle.phase = Phase::idle;
				published.compare_exchange_strong(signal, idle, std::memory_order_acq_rel);
				current->closed = current->selected >= kMaxSamples ? "budget" : "elapsed";
				current = nullptr;
				observe = false;
			}
			Drain();
			if (!observe) {
				if (std::none_of(windows.begin(), windows.end(), [](auto& w) { return w.id != 0; })) Clear();
				return;
			}
			work.store(true, std::memory_order_release);
			if (!current) current = Start(signal, now);
			auto& w = *current;
			++w.views;
			if (late) ++w.lateViews;
			else if (playerFrame) ++w.nestedWorld;
			else if (fallback.worldMotion) {
				++w.worldSteps;
				w.worldTotalMs += stepMs;
				w.worldMaxMs = std::max(w.worldMaxMs, stepMs);
			}
			const Frame frame = playerFrame ? *playerFrame : fallback;
			const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(now - w.begin).count();
			const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - w.last).count();
			// Dense arrival and wakeup, then cover chunk reattachment and the full settle interval.
			const int interval = post ? (age < 1000 ? 33 : 125) : (age < 1000 ? 75 : 250);
			if (w.views > (post ? 8u : 3u) && !frame.slot && gap < interval &&
			    !((frame.cpuFix || frame.mergedFix) && gap >= 50)) return;
			++w.selected;
			w.last = now;
			stamp = { &w, frame, serial, w.views, static_cast<unsigned>(age) };
			stamp.hasPlayer = playerFrame != nullptr;
			attempted = 0;
			selected = true;
		}

		bool Fits(float width, float height, Region tex) noexcept
		{
			return std::isfinite(width) && std::isfinite(height) && width >= kCols * kTileW && height >= kRows * kTileH &&
			       width <= static_cast<float>(tex.width) + 0.5f && height <= static_cast<float>(tex.height) + 0.5f &&
			       width * 4.25f >= tex.width && height * 4.25f >= tex.height &&
			       std::abs(width * tex.height - height * tex.width) <= 0.08f * height * tex.width;
		}

		DXGI_FORMAT FloatView(const Source& src, DXGI_FORMAT format)
		{
			if (format != DXGI_FORMAT_R16G16_TYPELESS && format != DXGI_FORMAT_R32G32_TYPELESS &&
			    format != DXGI_FORMAT_R16G16B16A16_TYPELESS && format != DXGI_FORMAT_R32G32B32A32_TYPELESS) {
				return DXGI_FORMAT_UNKNOWN;  // A typed source already carries its encoding.
			}
			const auto matches = [&](ID3D11View* view) {
				Microsoft::WRL::ComPtr<ID3D11Resource> owner;
				if (view) view->GetResource(owner.GetAddressOf());
				return owner.Get() == src.texture;
			};
			if (matches(src.srv)) {
				D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
				src.srv->GetDesc(&desc);
				if (desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && !desc.Texture2D.MostDetailedMip) return desc.Format;
			}
			if (matches(src.rtv)) {
				D3D11_RENDER_TARGET_VIEW_DESC desc{};
				src.rtv->GetDesc(&desc);
				if (desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D && !desc.Texture2D.MipSlice) return desc.Format;
			}
			return DXGI_FORMAT_UNKNOWN;
		}

		void Submit(Stage stage, bool menu, float width, float height)
		{
			const unsigned bit = 1u << Index(stage);
			if (attempted & bit) return;
			attempted |= bit;
			auto tag = stamp;
			tag.stage = stage;
			tag.menu = menu;
			auto it = std::find_if(slots.begin(), slots.end(), [](auto& s) { return !s.io.pending; });
			if (it == slots.end()) {
				++current->dropped;
				++current->overflow;
				return;
			}
			const auto src = RendererSource();
			if (!src.context || !src.texture) {
				++current->rejected;
				Failure(tag, "source", E_POINTER);
				return;
			}
			D3D11_TEXTURE2D_DESC d{};
			src.texture->GetDesc(&d);
			tag.allocation = { d.Width, d.Height };
			Region area = tag.allocation;
			tag.extent = "mainVP";
			if (!Fits(width, height, area)) {
				UINT n = 1;
				D3D11_VIEWPORT vp{};
				src.context->RSGetViewports(&n, &vp);
				width = 0;
				if (n && std::abs(vp.TopLeftX) <= 0.5f && std::abs(vp.TopLeftY) <= 0.5f) {
					width = vp.Width;
					height = vp.Height;
				}
				tag.extent = "passVP";
			}
			if (Fits(width, height, area)) {
				area = { static_cast<UINT>(std::lround(width)), static_cast<UINT>(std::lround(height)) };
			} else {
				tag.extent = "fullRT";
			}
			const auto hr = it->io.Queue(src.context, src.texture, FloatView(src, d.Format), area);
			if (hr != S_OK) {
				++current->rejected;
				Failure(tag, "queue", hr, static_cast<UINT>(d.Format));
				return;
			}
			it->stamp = tag;
			++current->pending;
			++current->queued;
			if (!Fits(width, height, tag.allocation)) ++current->fallbackArea;
		}

		void Abort() noexcept
		{
			Clear();
			try {
				spdlog::error("[GPU-MV] aborted current readbacks after an exception, retry on next view");
			} catch (...) {}
		}
	}

	void RequestReset() noexcept
	{
		worldMotionDue = false;
		Publish(Phase::idle);
		reset.store(true, std::memory_order_release);
	}

	void OpenPreview(bool exterior, std::uint32_t door, std::uint32_t cell) noexcept
	{
		Publish(exterior ? Phase::exterior : Phase::interior, door, cell);
	}

	void ClosePreview() noexcept { Publish(Phase::idle, 0, 0, true); }
	void HotCut(std::uint32_t cell) noexcept { Publish(Phase::post, 0, cell); }

	void Configure(bool active, bool verbose) noexcept
	{
		enabled.store(active, std::memory_order_release);
		RequestReset();
		if (active || verbose) {
			try {
				spdlog::info("[GPU-MV] enabled={} verbose={} target=kMOTION_VECTOR ring={} maxLagViews={} maxSampleViews={} entry=RenderWorld postMs=6000 previewMs=20000 readback=stagingMap",
					active, verbose, kRingSize, kMaxLag, kMaxSamples);
			} catch (...) {}
		}
	}

	void SetWorldMotionDue(bool due) noexcept { worldMotionDue = due; }

	PlayerScope::PlayerScope(Frame frame) noexcept : data(frame), previous(playerFrame), atEntry(localWorldCalls)
	{
		worldMotionDue = false;
		playerFrame = &data;
		if (enabled.load(std::memory_order_relaxed)) playerCalls.fetch_add(1, std::memory_order_relaxed);
	}

	PlayerScope::~PlayerScope() noexcept
	{
		if (!previous && localWorldCalls == atEntry) {
			// Only a PlayerView with no world pass on this thread can submit a late sample.
			const View late(Clock::now(), true, nullptr);
			Capture(Stage::view, false, 0, 0);
		}
		playerFrame = previous;
	}

	View::View(Clock::time_point now, WorldStep prepare) noexcept : View(now, false, prepare) {}

	View::View(Clock::time_point now, bool late, WorldStep prepare) noexcept : world(!late)
	{
		restoreSelection = selected;
		selected = false;
		Frame fallback{};
		double stepMs{};
		if (world) {
			++localWorldCalls;
			if (enabled.load(std::memory_order_relaxed)) worldCalls.fetch_add(1, std::memory_order_relaxed);
			if (++worldDepth != 1) return;
			// Motion work is independent of GPU diagnostics. Never repeat the player prepass.
			if (!playerFrame && prepare && std::exchange(worldMotionDue, false)) {
				try {
					const auto started = Clock::now();
					fallback = prepare();
					if (fallback.worldMotion)
						stepMs = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
				} catch (...) {
					try { spdlog::error("[WorldMotion] preparation failed"); } catch (...) {}
				}
			}
		}
		if (!work.load(std::memory_order_acquire) && published.load(std::memory_order_acquire).phase == Phase::idle) return;
		if (busy.test_and_set(std::memory_order_acquire)) return;
		owner = true;
		try {
			Begin(now, late, fallback, stepMs);
		} catch (...) {
			Abort();
		}
	}

	bool Sampling() noexcept
	{
		return selected && !reset.load(std::memory_order_acquire) &&
		       enabled.load(std::memory_order_acquire) && current && current->signal == published.load(std::memory_order_acquire);
	}

	void Capture(Stage stage, bool menu, float width, float height) noexcept
	{
		if (!Sampling()) return;
		try {
			Submit(stage, menu, width, height);
		} catch (...) {
			Abort();
		}
	}

	View::~View() noexcept
	{
		if (world) --worldDepth;
		selected = restoreSelection;
		if (owner) busy.clear(std::memory_order_release);
	}
}
