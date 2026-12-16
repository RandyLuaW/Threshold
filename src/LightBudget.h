#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Portal::LightBudget
{
	// Works for both the engine's BSTArray and an ordinary vector. One forward
	// pass moves each surviving reference at most once, retaining its position
	// relative to other survivors.
	template <class List, class Select>
	int Extract(List& list, Select select)
	{
		decltype(list.size()) dest = 0;
		const auto count = list.size();
		for (decltype(list.size()) pos = 0; pos != count; ++pos) {
			if (select(list[pos])) continue;
			if (dest != pos) list[dest] = std::move(list[pos]);
			++dest;
		}
		while (list.size() > dest) list.pop_back();
		return static_cast<int>(count - dest);
	}

	template <class Ref>
	class Identities
	{
		using Wrapper = decltype(std::declval<Ref>().get());
		using Source = decltype(std::declval<Ref>()->light.get());
		std::unordered_set<Wrapper> owners;
		std::unordered_set<Source> emitters;

	public:
		void Remember(const Ref& ref)
		{
			if (!ref) return;
			owners.emplace(ref.get());
			if (ref->light) emitters.emplace(ref->light.get());
		}

		bool Includes(const Ref& ref) const
		{
			return ref && (owners.contains(ref.get()) || emitters.contains(ref->light.get()));
		}

		bool Claim(const Ref& ref)
		{
			if (!ref || !ref->light || Includes(ref)) return false;
			Remember(ref);
			return true;
		}
	};

	// Active lights accept dynamic flag changes. Shadows and newly selected
	// emitters merely reserve an identity. The table never outlives the lock.
	template <class Ref>
	class Occupancy
	{
		using Wrapper = decltype(std::declval<Ref>().get());
		using Source = decltype(std::declval<Ref>()->light.get());
		std::unordered_map<Source, Wrapper> slots;

	public:
		template <class List>
		Occupancy(const List& active, const List& shadows)
		{
			slots.reserve(active.size() + shadows.size());
			for (const auto& ref : active) {
				if (ref && ref->light) slots.try_emplace(ref->light.get(), ref.get());
			}
			for (const auto& ref : shadows) Reserve(ref);
		}

		bool Reserve(const Ref& ref, bool sync = false)
		{
			if (!ref || !ref->light) return false;
			auto [entry, added] = slots.try_emplace(ref->light.get(), nullptr);
			if (!added && sync && entry->second) entry->second->unk046 = ref->unk046;
			return added;
		}
	};

	template <class Ref>
	class Batch
	{
		static constexpr std::size_t limit = 32;
		std::vector<Ref> pending;

	public:
		bool Empty() const { return pending.empty(); }

		template <class List, class Distance>
		void Select(List& queue, const List& active, const List& shadows, const List& removals, Distance distance)
		{
			pending.clear();
			if (queue.empty()) return;
			Occupancy<Ref> used(active, shadows);
			Extract(queue, [&](const Ref& light) { return !used.Reserve(light, true); });
			if (queue.size() <= limit) return;

			// Rank indices only. Ties go to the earliest arrival. Unchosen
			// references retain FIFO order so a later frame can rerank them.
			using Index = decltype(queue.size());
			std::vector<std::pair<float, Index>> rank;
			rank.reserve(queue.size());
			for (Index i = 0; i < queue.size(); ++i) {
				const float d = distance(queue[i]);
				rank.emplace_back(std::isfinite(d) ? d : std::numeric_limits<float>::infinity(), i);
			}
			std::partial_sort(rank.begin(), rank.begin() + limit, rank.end());
			Identities<Ref> cancelled;
			for (const auto& ref : removals) cancelled.Remember(ref);
			std::vector<bool> chosen(queue.size());
			std::vector<Ref> immediate;
			immediate.reserve(limit);
			for (std::size_t i = 0; i < limit; ++i) {
				const auto index = rank[i].second;
				chosen[index] = true;
				immediate.emplace_back(queue[index]);
			}
			pending.reserve(queue.size() - limit);
			for (Index i = 0; i < queue.size(); ++i) {
				if (!chosen[i] && !cancelled.Includes(queue[i])) pending.emplace_back(queue[i]);
			}
			queue.clear();
			for (auto& light : immediate) queue.push_back(std::move(light));
		}

		template <class List>
		void Reconcile(List& queue, const List& active, const List& shadows, const List& removals)
		{
			// The game may have changed all four lists while the lock was free.
			Identities<Ref> block;
			for (const List* list : { &active, &shadows, &removals }) {
				for (const auto& ref : *list) block.Remember(ref);
			}
			for (const auto& ref : queue) block.Remember(ref);
			for (auto& ref : pending) {
				if (block.Claim(ref)) queue.push_back(std::move(ref));
			}
			pending.clear();
		}
	};
}
