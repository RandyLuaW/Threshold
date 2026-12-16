#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace Portal::GatePreview
{
	// Main-thread catalogue. Culling and render workers see equality tokens only.
	// The high half of each result tags a particular opening, including cancellation
	// and reopening of the same door. A late worker cannot update a reused slot.
	enum Hit : std::uint32_t
	{
		Visited = 1u, Camera = 2u, Setup = 4u, Main = 8u,
		Outside = 16u, Whole = 32u, Cross = 64u, Clipped = 128u,
		Dropped = 256u, Issued = 512u, Behind = 1024u, OtherRoot = 2048u,
		Empty = 4096u, Unbound = 8192u
	};

	struct Ticket
	{
		std::uint32_t epoch{}, index{};
		explicit operator bool() const noexcept { return epoch != 0; }
	};

	class Trace
	{
		struct Slot
		{
			std::atomic<std::uintptr_t> token{};
			std::atomic<std::uint64_t> result{};
		};
		static constexpr std::uint32_t count = 4096;
		std::array<Slot, count> slots{};
		std::atomic<std::uint32_t> live{}, late{};
		std::uint32_t building{};

		static std::uint32_t Hash(std::uintptr_t key) noexcept
		{
			return static_cast<std::uint32_t>(((key >> 3) * 0x9E3779B97F4A7C15ull) >> 52);
		}

	public:
		static constexpr auto capacity = count;
		std::uint32_t Generation() const noexcept { return building; }

		void Stop() noexcept { live.store(0, std::memory_order_release); }

		void Begin() noexcept
		{
			Stop();
			if (++building == 0) ++building;
			late.store(0, std::memory_order_relaxed);
			for (auto& s : slots) s.token.store(0, std::memory_order_relaxed);
		}

		// No removal during a batch. Probe length and storage are bounded.
		Ticket Track(std::uintptr_t key) noexcept
		{
			if (!key || !building || Active()) return {};
			for (std::uint32_t i = 0; i < 24; ++i) {
				const auto idx = (Hash(key) + i) % count;
				auto& s = slots[idx];
				const auto here = s.token.load(std::memory_order_relaxed);
				if (here == key) return { building, idx };
				if (here) continue;
				s.result.store(std::uint64_t{ building } << 32, std::memory_order_relaxed);
				s.token.store(key, std::memory_order_relaxed);
				return { building, idx };
			}
			return {};
		}

		void Publish() noexcept { live.store(building, std::memory_order_release); }
		bool Active() const noexcept { return live.load(std::memory_order_relaxed) != 0; }
		void Later() noexcept { late.store(live.load(std::memory_order_acquire), std::memory_order_relaxed); }

		Ticket Find(std::uintptr_t key) const noexcept
		{
			const auto epoch = live.load(std::memory_order_acquire);
			if (!epoch || !key) return {};
			for (std::uint32_t i = 0; i < 24; ++i) {
				const auto idx = (Hash(key) + i) % count;
				const auto token = slots[idx].token.load(std::memory_order_relaxed);
				if (!token) break;
				if (token == key) return { epoch, idx };
			}
			return {};
		}

		void Mark(Ticket t, std::uint32_t flags) noexcept
		{
			if (!t || t.index >= count || live.load(std::memory_order_acquire) != t.epoch) return;
			auto& value = slots[t.index].result;
			auto old = value.load(std::memory_order_relaxed);
			if (late.load(std::memory_order_relaxed) == t.epoch) flags |= flags << 16;
			while ((old >> 32) == t.epoch && (old & flags) != flags) {
				if (value.compare_exchange_weak(old, old | flags, std::memory_order_relaxed)) break;
			}
		}

		std::uint32_t Read(Ticket t) const noexcept
		{
			if (!t || t.index >= count) return 0;
			const auto v = slots[t.index].result.load(std::memory_order_relaxed);
			return (v >> 32) == t.epoch ? static_cast<std::uint32_t>(v) : 0;
		}
	};

	inline Trace trace;

	// Include the four terrain blocks and structures whose bounds touch a
	// narrow approach to the threshold, even beyond the ordinary 144-row log.
	inline bool AtThreshold(bool land, float forward, float side, float radius) noexcept
	{
		return land || (std::isfinite(radius) && radius >= 0.0f &&
		       forward + radius >= -64.0f && forward - radius <= 384.0f && std::abs(side) <= radius + 160.0f);
	}

	// A sample volume for large nearby structures, never a visibility decision.
	inline bool Nearby(float depth, float lateral, float height, float radius) noexcept
	{
		return std::isfinite(radius) && radius >= 128.0f &&
		       depth + radius >= -128.0f && depth - radius <= 6144.0f &&
		       std::abs(lateral) <= 2560.0f + radius && std::abs(height) <= 2048.0f + radius;
	}
}
