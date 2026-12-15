#pragma once

#include "GateVisibility.h"
#include <RE/Skyrim.h>
#include <atomic>

namespace Portal::GateDistance
{
	// Only the update thread owns the staging graph. Workers compare ancestor
	// addresses against a published token and never dereference the token.
	using GateVisibility::Key;
	void Start(const Key& key, RE::TESWorldSpace* world);
	void Pump(const Key& key, RE::TESWorldSpace* world);
	RE::NiNode* Prepare(const Key& key, RE::TESWorldSpace* world, const RE::NiTransform& mapping);
	void Publish(RE::NiNode* parent, unsigned slot);
	void Track();
	void Close();
	void Clear();
	inline std::atomic<const RE::NiAVObject*> published{};
	inline bool Contains(const RE::NiAVObject* obj) noexcept
	{
		// The private branch has exactly one layer of geometry children.
		const auto* root = published.load(std::memory_order_acquire);
		return root && obj && (obj == root || obj->parent == root);
	}
	void SetMask(RE::NiAVObject* merged, RE::NiAVObject*& root, RE::NiPoint3& point, RE::NiPoint3& normal);
}
