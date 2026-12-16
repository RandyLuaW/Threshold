#pragma once

#include <RE/Skyrim.h>

#include <functional>
#include <unordered_set>
#include <vector>

namespace Portal::LightScene
{
	using Scene = RE::ShadowSceneNode;
	using Lamp = RE::NiPointer<RE::BSLight>;
	using Inventory = std::vector<Lamp>;
	using LightFilter = std::function<bool(const RE::BSLight*)>;
	using Emitters = std::unordered_set<const RE::NiLight*>;
	using Update = void (*)(Scene*, void*);

	[[nodiscard]] RE::NiPointer<Scene> Create();
	void Clear(Scene*);
	// Retired scenes retain the sun referenced by cached render passes.
	void Retire(RE::NiPointer<Scene>);

	bool LightUnder(const RE::BSLight*, const RE::NiAVObject* root);
	[[nodiscard]] Inventory WorldLights();
	[[nodiscard]] Emitters Snapshot(Scene*);
	int Adopt(Scene* destination, const RE::NiAVObject* root, const Inventory& expected = {});
	[[nodiscard]] Inventory Take(Scene*, const LightFilter&);
	// Only entries handed to the engine leave the caller's inventory.
	int Give(Scene*, Inventory&, const LightFilter&);
	int CancelPendingRemovals(Scene*, const Inventory&);
	void Dispose(Inventory&);
	void ProcessBatch(Scene*, void*, Update);

	void AddLightToScene(Scene*, RE::BSLight*);
	void RemoveLightFromScene(Scene*, const Lamp&);
	void RemoveAllLightsFromScene(Scene*);
	void SetScenePortalGraph(Scene*, RE::BSPortalGraph*);
}
