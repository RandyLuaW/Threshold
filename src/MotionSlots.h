#pragma once

namespace Portal::MotionSlots
{
	// NiTObjectArray::size counts occupied slots. Its iterators cover capacity.
	// Keep stack order identical for dense arrays and skip null entries.
	template <class Slots, class Fn>
	void Push(const Slots& slots, bool includeTail, Fn&& visit)
	{
		const auto count = slots.size();
		for (auto i = includeTail ? slots.capacity() : count; i > 0; --i) {
			const auto index = static_cast<decltype(slots.size())>(i - 1);
			if (auto* child = slots[index].get()) visit(child, index >= count);
		}
	}
}
