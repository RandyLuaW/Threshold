#pragma once

#include "GatePreview.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <utility>

namespace Portal::InteriorActors
{
	// The same held scene can only be an interior or an exterior at one time.
	// Reuse the existing camera / shader / draw observation points. Tickets
	// only contain epoch and slot numbers. No game object survives a snapshot.
	constexpr unsigned maxActors = 32;
	constexpr unsigned maxShapes = 128;
	constexpr unsigned maxControls = 40;
	constexpr unsigned maxRows = maxActors + maxControls;
	constexpr std::uint32_t actorCullCalled = 1u << 14;
	constexpr std::uint32_t shownForView = 1u << 15;
	constexpr std::uint32_t submittedPass = 1u << 16;
	constexpr std::uint32_t submittedZero = 1u << 17;
	constexpr std::uint32_t submittedPortal = 1u << 18;
	constexpr std::uint32_t outsidePortal = 1u << 19;

	// The five half-spaces must all be usable. Conservatively keep a sphere
	// intersecting an edge. A pass here only permits normal engine culling.
	struct Limit
	{
		double lengthSq{}, distance{};
	};

	inline bool ApertureOverlap(const std::array<Limit, 5>& planes, double radius) noexcept
	{
		if (!std::isfinite(radius) || radius <= 0) return false;
		for (const auto& plane : planes) {
			if (!std::isfinite(plane.lengthSq) || plane.lengthSq < 0.999 || plane.lengthSq > 1.001 ||
			    !std::isfinite(plane.distance) || plane.distance <= -radius) return false;
		}
		return true;
	}

	// Only describe the state at the time of the decision. The previous tick
	// and current queue values can differ when an asynchronous load finishes.
	constexpr const char* Phase(bool ready, bool promoted, int live, int last, float quiet, float required)
	{
		if (ready) return "ready";
		if (live < 0) return "noCellData";
		if (live > 0) return promoted ? "afterPromotion" : "initialQueue";
		if (!promoted) return "awaitPromotion";
		if (last > 0) return "justDrained";
		return quiet < required ? "quietWindow" : "awaitUpdate";
	}

	struct Window
	{
		std::uint32_t id{};
		GatePreview::Ticket root{};
		int slot{ -1 };
		enum Part : unsigned char { other, face, skin };
		std::array<GatePreview::Ticket, maxShapes> geometry{};
		std::array<Part, maxShapes> parts{};
		bool faceKnown{};
		unsigned used{}, missed{};

		void Track(GatePreview::Trace& trace, std::uintptr_t token, Part part = other)
		{
			if (used == maxShapes) {
				++missed;
				return;
			}
			auto ticket = trace.Track(token);
			if (ticket) {
				parts[used] = part;
				geometry[used++] = ticket;
			} else ++missed;
		}

		struct Result
		{
			unsigned camera{}, setup{}, main{}, rejected{}, clipped{}, issued{}, worldDraw{}, cameraDraw{};
			unsigned faces{}, faceCamera{}, faceDraw{}, skins{}, skinCamera{}, skinDraw{};
		};

		Result Read(const GatePreview::Trace& trace) const
		{
			Result stats{};
			for (unsigned i = 0; i < used; ++i) {
				const auto flags = trace.Read(geometry[i]);
				constexpr auto both = GatePreview::Main | GatePreview::Issued;
				if (parts[i] == face) {
					++stats.faces;
					if (flags & GatePreview::Camera) ++stats.faceCamera;
					if ((flags & both) == both) ++stats.faceDraw;
				} else if (parts[i] == skin) {
					++stats.skins;
					if (flags & GatePreview::Camera) ++stats.skinCamera;
					if ((flags & both) == both) ++stats.skinDraw;
				}
				if (flags & GatePreview::Camera) ++stats.camera;
				if (flags & GatePreview::Setup) ++stats.setup;
				if (flags & GatePreview::Main) ++stats.main;
				if (flags & (GatePreview::Dropped | GatePreview::Empty)) ++stats.rejected;
				if (flags & GatePreview::Clipped) ++stats.clipped;
				if (flags & GatePreview::Issued) {
					++stats.issued;
					if (flags & GatePreview::Main) {
						++stats.worldDraw;
						if (flags & GatePreview::Camera) ++stats.cameraDraw;
					}
				}
			}
			return stats;
		}
	};


	// A positive control requires both hits on the same shape. These are
	// window totals and may include events from different views.
	struct Controls
	{
		unsigned camera{}, main{}, drawn{}, cameraDrawn{}, ref{}, overflow{};
		int slot{ -1 };

		void Add(const Window& row, const GatePreview::Trace& trace)
		{
			const auto s = row.Read(trace);
			if (s.camera) ++camera;
			if (s.main) ++main;
			overflow += row.missed;
			if (!s.worldDraw) return;
			++drawn;
			if (!ref || (s.cameraDraw && !cameraDrawn)) {
				ref = row.id;
				slot = row.slot;
			}
			if (s.cameraDraw) ++cameraDrawn;
		}
	};

	// One view runs between entry and return from the existing player view callback.
	// A frame tag keeps a delayed worker from writing into a reused row. Only
	// numeric tickets cross threads. No worker holds an engine object or logs.
	struct Raw
	{
		unsigned code{ 8 };
		bool flag{}, same{};
		float fade{ -1 }, x{}, y{}, z{}, radius{};
	};

	// One collection period starts at the game update and ends before world
	// drawing. Only equality tokens survive a callback. Candidates must be
	// found again among the current direct children of the actor branch.
	class PreviewCull
	{
	public:
		using Token = std::uintptr_t;
		// Every distinct model counts, including rejected or naturally visited
		// ones. Keep this bounded working set separate from the 32 trace rows.
		static constexpr unsigned capacity = 96;
		struct Pick
		{
			Token model{};
			unsigned ref{}, code{};
			bool visited{}, sent{};
		};
		struct List
		{
			std::array<Pick, capacity> items{};
			unsigned count{};
		};
		struct Stats
		{
			unsigned ticks{}, checks{}, anchors{}, natural{}, submitted7{}, submitted2{}, submitted5{}, outside5{}, overflow{}, overlap{};
			unsigned peakModels{};
		};

		static constexpr bool Eligible(unsigned code, bool flag, float fade, bool aperture = false)
		{
			if (code == 5) return aperture && flag && fade > 0;
			return !flag && ((code == 7 && fade > 0) || (code == 2 && fade == 0));
		}

	private:
		std::mutex lock;
		std::atomic<unsigned> active{}, available{};
		std::atomic<Token> cell{}, actors{}, statics{};
		Stats stats{};
		List candidates;
		unsigned serial{};
		bool claimed{}, block{};

		Pick* Item(Token model)
		{
			for (unsigned i = 0; i < candidates.count; ++i)
				if (candidates.items[i].model == model) return &candidates.items[i];
			if (candidates.count == candidates.items.size()) {
				++stats.overflow;
				block = true;
				return nullptr;
			}
			auto& item = candidates.items[candidates.count++];
			if (candidates.count > stats.peakModels) stats.peakModels = candidates.count;
			item = { model };
			return &item;
		}

	public:
		unsigned Current() const noexcept { return active.load(std::memory_order_acquire); }
		bool Pending(unsigned tick) const noexcept { return tick && available.load(std::memory_order_acquire) == tick; }
		Token Cell() const noexcept { return cell.load(std::memory_order_acquire); }
		Token Actors() const noexcept { return actors.load(std::memory_order_acquire); }
		Token Statics() const noexcept { return statics.load(std::memory_order_acquire); }

		void Open(Token root, Token people, Token scenery)
		{
			std::scoped_lock guard(lock);
			active.store(0, std::memory_order_release);
			cell.store(0);
			stats = {};
			block = false;
			if (!root || !people || !scenery || people == scenery) return;
			actors.store(people);
			statics.store(scenery);
			cell.store(root, std::memory_order_release);
		}

		void Tick()
		{
			if (!Cell()) return;
			std::scoped_lock guard(lock);
			active.store(0, std::memory_order_release);
			if (!Cell() || block) return;
			available.store(0, std::memory_order_release);
			claimed = false;
			candidates.count = 0;
			++stats.ticks;
			if (!++serial) ++serial;
			active.store(serial, std::memory_order_release);
		}

		void End()
		{
			if (!Current()) return;
			std::scoped_lock guard(lock);
			active.store(0, std::memory_order_release);
		}

		Stats Close()
		{
			std::scoped_lock guard(lock);
			active.store(0, std::memory_order_release);
			cell.store(0, std::memory_order_release);
			return std::exchange(stats, Stats{});
		}

		void Check(unsigned tick, Token model, unsigned ref, const Raw& raw, bool allowed, bool aperture = false)
		{
			std::scoped_lock guard(lock);
			if (!tick || tick != Current() || !model || !ref || claimed || block) return;
			auto* p = Item(model);
			if (!p || p->visited) return;
			if (p->ref && p->ref != ref) {
				p->visited = true;
				return;
			}
			++stats.checks;
			p->ref = ref;
			p->code = allowed && Eligible(raw.code, raw.flag, raw.fade, aperture) ? raw.code : 0;
			if (p->code) available.store(tick, std::memory_order_release);
		}

		// If a different renderer already handles the whole branch, stop the
		// trial for this opening. Never suppress a normal game traversal.
		void Visit(unsigned tick, Token model)
		{
			std::scoped_lock guard(lock);
			if (!tick || tick != Current() || block) return;
			++stats.natural;
			if (!model || model == Actors()) {
				block = true;
				return;
			}
			auto* p = Item(model);
			if (!p) return;
			if (p->sent) {
				++stats.overlap;
				block = true;
			}
			p->visited = true;
		}

		bool Claim(unsigned tick, List& ready)
		{
			std::scoped_lock guard(lock);
			if (!tick || tick != Current() || claimed || block || !Pending(tick)) return false;
			available.store(0, std::memory_order_release);
			claimed = true;
			++stats.anchors;
			ready.count = 0;
			for (unsigned i = 0; i < candidates.count; ++i) {
				const auto& p = candidates.items[i];
				if (p.code && !p.visited) ready.items[ready.count++] = p;
			}
			return ready.count != 0;
		}

		bool Take(unsigned tick, const Pick& candidate, bool throughDoor = false)
		{
			std::scoped_lock guard(lock);
			if (!tick || tick != Current() || !claimed || block) return false;
			for (unsigned i = 0; i < candidates.count; ++i) {
				auto& p = candidates.items[i];
				if (p.model != candidate.model || p.ref != candidate.ref || p.code != candidate.code) continue;
				if (!p.code || p.visited) return false;
				p.visited = true;
				if (p.code == 5 && !throughDoor) {
					++stats.outside5;
					return false;
				}
				p.sent = true;
				if (p.code == 7) ++stats.submitted7;
				else if (p.code == 5) ++stats.submitted5;
				else ++stats.submitted2;
				return true;
			}
			return false;
		}
	};

	inline PreviewCull previewCull;

	struct Sample
	{
		unsigned view{}, hits{}, control{}, controlHits{}, score{};
		int controlSlot{ -1 };
		Raw raw{};
	};

	struct Score
	{
		unsigned rawMask{}, checks{}, paired{}, paired7{}, camera7{}, main7{}, issued7{}, replaced{};
		Sample example{};
	};

	// Independent of PlayerView. A different or absent root is evidence of
	// churn, never evidence of a verdict on the registered model.
	struct Checks
	{
		unsigned matched{}, other{}, mask{}, otherMask{}, flag20{};
		std::array<unsigned, 8> codes{};
		Raw example{};

		void Add(Raw raw)
		{
			if (raw.code >= codes.size()) return;
			if (!raw.same) {
				++other;
				otherMask |= 1u << raw.code;
				return;
			}
			++matched;
			++codes[raw.code];
			if (raw.flag) ++flag20;
			mask |= 1u << raw.code;
			if (example.code != 7 || raw.code == 7) example = raw;
		}
	};

	struct Watch
	{
		unsigned epoch{}, row{}, ref{};
		std::uint64_t view{};
		explicit operator bool() const noexcept { return epoch != 0; }
	};

	struct Summary
	{
		unsigned views{}, staticViews{}, worlds{}, controlWorlds{};
		std::array<unsigned, maxActors> drawWorlds{};
		std::array<Score, maxActors> scores{};
		std::array<Checks, maxActors> windows{};
	};

	class Frames
	{
		using Ticket = GatePreview::Ticket;
		using U64 = std::uint64_t;
		struct Entry
		{
			unsigned id{}, root{};
			int slot{};
			Raw raw{};
		};
		std::mutex gate;
		std::atomic<unsigned> active{};
		std::atomic<U64> current{}, world{};
		unsigned worldSerial{};
		std::array<std::atomic<U64>, maxRows> drawn{};
		std::atomic<bool> arrived{};
		std::array<std::atomic<U64>, GatePreview::Trace::capacity> owner{};
		std::array<std::atomic<U64>, maxRows> events{};
		std::array<Entry, maxRows> entries{};
		std::array<std::atomic<U64>, maxActors> watched{};
		unsigned serial{}, actors{}, total{};
		Summary sum{};

		static constexpr U64 High(unsigned value) { return U64(value) << 32; }
		void Bind(Ticket t, unsigned i)
		{
			if (t && t.index < owner.size()) owner[t.index].store(High(t.epoch) | (i + 1), std::memory_order_release);
		}

	public:
		bool Active() const { return active.load(std::memory_order_acquire) != 0; }
		bool Post() const { return arrived.load(std::memory_order_acquire); }
		U64 Current() const { return current.load(std::memory_order_acquire); }

		void Start(unsigned epoch, const Window* rows, unsigned count, unsigned controls, bool post)
		{
			std::scoped_lock lock(gate);
			current.store(0, std::memory_order_release);
			active.store(0, std::memory_order_release);
			world.store(0, std::memory_order_release);
			arrived.store(false, std::memory_order_release);
			sum = {};
			if (!epoch || !rows || count > maxActors || controls > maxControls) return;
			actors = count;
			total = count + controls;
			for (unsigned i = 0; i < total; ++i) {
				const auto& row = rows[i];
				entries[i] = { row.id, row.root ? row.root.index + 1 : 0u, row.slot, {} };
				if (i < count) watched[i].store(High(epoch) | row.id, std::memory_order_release);
				Bind(row.root, i);
				for (unsigned j = 0; j < row.used; ++j) Bind(row.geometry[j], i);
			}
			if (count < maxActors) watched[count].store(0, std::memory_order_release);
			arrived.store(post, std::memory_order_release);
			active.store(epoch, std::memory_order_release);
		}

		Summary Stop()
		{
			std::scoped_lock lock(gate);
			current.store(0, std::memory_order_release);
			active.store(0, std::memory_order_release);
			world.store(0, std::memory_order_release);
			arrived.store(false, std::memory_order_release);
			return sum;
		}

		// RenderWorld begins after the pre-checks. Use it for draw frequency
		// only, never to label earlier checks as paired with a draw.
		U64 BeginWorld()
		{
			if (!Active()) return 0;
			std::scoped_lock guard(gate);
			if (!Active() || world.load()) return 0;
			if (!++worldSerial) ++worldSerial;
			const auto key = High(active.load()) | worldSerial;
			for (unsigned i = 0; i < total; ++i) drawn[i].store(High(worldSerial), std::memory_order_release);
			world.store(key, std::memory_order_release);
			return key;
		}

		void EndWorld(U64 key)
		{
			if (!key) return;
			std::scoped_lock guard(gate);
			if (world.load() != key) return;
			world.store(0, std::memory_order_release);
			++sum.worlds;
			for (unsigned i = 0; i < actors; ++i)
				if (drawn[i].load() & 1u) ++sum.drawWorlds[i];
			for (unsigned i = actors; i < total; ++i) {
				if (drawn[i].load() & 1u) {
					++sum.controlWorlds;
					break;
				}
			}
		}

		U64 BeginView()
		{
			if (!Active()) return 0;
			std::scoped_lock lock(gate);
			if (Current() || !Active()) return 0;
			if (!++serial) ++serial;
			for (unsigned i = 0; i < total; ++i) {
				entries[i].raw = {};
				events[i].store(High(serial), std::memory_order_release);
			}
			const U64 frame = High(active.load()) | serial;
			current.store(frame, std::memory_order_release);
			return frame;
		}

		Watch Find(unsigned ref) const noexcept
		{
			const auto epoch = active.load(std::memory_order_acquire);
			if (!epoch || !ref) return {};
			for (unsigned i = 0; i < maxActors; ++i) {
				const auto key = watched[i].load(std::memory_order_acquire);
				if ((key >> 32) != epoch) break;
				if (static_cast<unsigned>(key) == ref) return { epoch, i, ref, Current() };
			}
			return {};
		}

		bool Record(Watch w, Ticket model, Raw raw)
		{
			if (!w || raw.code >= 8) return false;
			std::scoped_lock lock(gate);
			if (active.load() != w.epoch || w.row >= actors || entries[w.row].id != w.ref) return false;
			auto& e = entries[w.row];
			raw.same = model && model.epoch == w.epoch && model.index + 1 == e.root;
			sum.windows[w.row].Add(raw);
			if (w.view && w.view == Current() && (w.view >> 32) == w.epoch) e.raw = raw;
			return raw.same;
		}

		void Mark(Ticket t, unsigned bits) noexcept
		{
			if ((bits & GatePreview::Issued) && t.index < owner.size()) {
				const auto key = world.load(std::memory_order_acquire);
				if (key && t.epoch == (key >> 32)) {
					const auto entry = owner[t.index].load(std::memory_order_acquire);
					if ((entry >> 32) == t.epoch) {
						auto expected = High(static_cast<unsigned>(key));
						drawn[static_cast<unsigned>(entry) - 1].compare_exchange_strong(expected, expected | 1u);
					}
				}
			}
			const auto frame = Current();
			if (!frame || t.epoch != (frame >> 32) || t.index >= owner.size()) return;
			const auto key = owner[t.index].load(std::memory_order_acquire);
			if ((key >> 32) != t.epoch) return;
			auto& target = events[static_cast<unsigned>(key) - 1];
			auto old = target.load(std::memory_order_acquire);
			while ((old >> 32) == static_cast<unsigned>(frame) && (old & bits) != bits) {
				if (target.compare_exchange_weak(old, old | bits, std::memory_order_relaxed)) break;
			}
		}

		void EndView(U64 frame)
		{
			using namespace GatePreview;
			if (!frame) return;
			std::scoped_lock lock(gate);
			if (Current() != frame) return;
			current.store(0, std::memory_order_release);
			++sum.views;
			unsigned control = 0, flags = 0;
			int slot = -1;
			for (unsigned i = actors; i < total; ++i) {
				const auto h = static_cast<unsigned>(events[i].load());
				if ((h & (Main | Issued)) != (Main | Issued)) continue;
				control = entries[i].id;
				slot = entries[i].slot;
				flags = h;
				if (h & Camera) break;
			}
			if (control) ++sum.staticViews;
			for (unsigned i = 0; i < actors; ++i) {
				auto& stat = sum.scores[i];
				const auto raw = entries[i].raw;
				const auto h = static_cast<unsigned>(events[i].load());
				const bool checked = raw.code < 8;
				if (checked) {
					stat.rawMask |= 1u << raw.code;
					++stat.checks;
					if (!raw.same) ++stat.replaced;
				}
				if (checked && raw.same && control) {
					++stat.paired;
					if (raw.code == 7) {
						++stat.paired7;
						if (h & Camera) ++stat.camera7;
						if (h & Main) ++stat.main7;
						if (h & Issued) ++stat.issued7;
					}
				}
				// Keep one complete view with its own control. Never join hits across frames.
				const unsigned rank = (control ? 64u : 0u) + (checked ? 32u : 0u) +
					(raw.same ? 16u : 0u) + (raw.code == 7 ? 8u : 0u) +
					((h & Issued) ? 4u : 0u) + ((h & Main) ? 2u : 0u) + ((h & Camera) ? 1u : 0u);
				if (rank >= stat.example.score)
					stat.example = { serial, h, control, flags, rank, slot, raw };
			}
		}
	};

	inline Frames frames;

	struct Link
	{
		std::uint32_t batch{}, door{}, cell{};
		bool Matches(std::uint32_t source, std::uint32_t destination) const
		{
			return batch && door && cell && source == door && destination == cell;
		}
	};
}
