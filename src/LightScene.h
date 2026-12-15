#pragma once

#include <RE/Skyrim.h>

#include <functional>
#include <vector>

namespace Portal::LightScene
{
	// Creates an unshown ShadowSceneNode used as a private scene-graph root and light holder for a
	// background pre-attached interior cell. Not registered in BSShaderManager::State slot 3 in M1.
	[[nodiscard]] RE::NiPointer<RE::ShadowSceneNode> Create();

	// Empties active lights and cached geometry/particle/actor lists from `a_scene`.
	void Clear(RE::ShadowSceneNode* a_scene);

	// Retires `a_scene` safely without freeing it (cached render passes keep pointing at its sun).
	void Retire(RE::NiPointer<RE::ShadowSceneNode> a_scene);

	// Moves any BSLights belonging under `a_cell3D` out of engine ShadowSceneNodes (including queued
	// add lights) into `a_scene` so an unshown remote cell never leaks lights into the world view.
	int Adopt(RE::ShadowSceneNode* a_scene, const RE::NiAVObject* a_cell3D, const std::vector<RE::NiPointer<RE::BSLight>>& a_coming = {});

	using LightFilter = std::function<bool(const RE::BSLight*)>;
	[[nodiscard]] std::vector<RE::NiPointer<RE::BSLight>> Take(RE::ShadowSceneNode* a_scene, const LightFilter& a_which);
	int  Give(RE::ShadowSceneNode* a_scene, std::vector<RE::NiPointer<RE::BSLight>>& a_lights, const LightFilter& a_which);
	int  CancelPendingRemovals(RE::ShadowSceneNode* a_scene, const std::vector<RE::NiPointer<RE::BSLight>>& a_lights);
	[[nodiscard]] bool ContainsNiLight(RE::ShadowSceneNode* a_scene, const RE::NiLight* a_niLight);
	void Dispose(std::vector<RE::NiPointer<RE::BSLight>>& a_lights);

	[[nodiscard]] bool LightUnder(const RE::BSLight* a_light, const RE::NiAVObject* a_ancestor);
	[[nodiscard]] std::vector<RE::NiPointer<RE::BSLight>> WorldLights();

	// Raw ShadowSceneNode helper wrappers verified against clib_multi / AE IDs.
	void AddLightToScene(RE::ShadowSceneNode* a_scene, RE::BSLight* a_light);
	void RemoveLightFromScene(RE::ShadowSceneNode* a_scene, const RE::NiPointer<RE::BSLight>& a_light);
	void RemoveAllLightsFromScene(RE::ShadowSceneNode* a_scene);
	void SetScenePortalGraph(RE::ShadowSceneNode* a_scene, RE::BSPortalGraph* a_graph);
}
