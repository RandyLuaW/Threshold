#include "LightScene.h"

#include <SKSE/SKSE.h>

#include <algorithm>
#include <unordered_set>

namespace Portal::LightScene
{
	namespace
	{
		std::vector<RE::NiPointer<RE::ShadowSceneNode>> g_retired;

		[[nodiscard]] bool IsUnder(const RE::NiAVObject* a_object, const RE::NiAVObject* a_ancestor)
		{
			for (const auto* node = a_object; node; node = node->parent) {
				if (node == a_ancestor) {
					return true;
				}
			}
			return false;
		}

		[[nodiscard]] RE::BSTArray<RE::NiPointer<RE::BSLight>>& ActiveShadowLights(RE::ShadowSceneNode::RUNTIME_DATA& a_data)
		{
			return reinterpret_cast<RE::BSTArray<RE::NiPointer<RE::BSLight>>&>(a_data.unk148);
		}

		[[nodiscard]] RE::BSTArray<RE::NiPointer<RE::BSLight>>& LightQueueAdd(RE::ShadowSceneNode::RUNTIME_DATA& a_data)
		{
			return reinterpret_cast<RE::BSTArray<RE::NiPointer<RE::BSLight>>&>(a_data.unk160);
		}

		[[nodiscard]] RE::BSTArray<RE::NiPointer<RE::BSLight>>& LightQueueRemove(RE::ShadowSceneNode::RUNTIME_DATA& a_data)
		{
			return reinterpret_cast<RE::BSTArray<RE::NiPointer<RE::BSLight>>&>(a_data.unk178);
		}

		[[nodiscard]] RE::BSSpinLock& LightQueueLock(RE::ShadowSceneNode::RUNTIME_DATA& a_data)
		{
			return a_data.unk1A8;
		}

		[[nodiscard]] RE::BSSpinLock& ObjectListLock(RE::ShadowSceneNode::RUNTIME_DATA& a_data)
		{
			return a_data.unk1F8;
		}

		template <class F>
		void ForEachLight(RE::ShadowSceneNode* a_scene, F&& a_func)
		{
			auto& data = a_scene->GetRuntimeData();
			for (auto& light : data.activeLights) {
				if (light) {
					a_func(light.get());
				}
			}
			for (auto& light : ActiveShadowLights(data)) {
				if (light) {
					a_func(light.get());
				}
			}
		}
	}

	void AddLightToScene(RE::ShadowSceneNode* a_scene, RE::BSLight* a_light)
	{
		if (!a_scene || !a_light || !a_light->light) {
			return;
		}
		using func_t = void (*)(RE::ShadowSceneNode*, RE::BSLight*);
		static REL::Relocation<func_t> func{ REL::RelocationID(99693, 106327) };
		func(a_scene, a_light);
	}

	void RemoveLightFromScene(RE::ShadowSceneNode* a_scene, const RE::NiPointer<RE::BSLight>& a_light)
	{
		if (!a_scene || !a_light || !a_light->light) {
			return;
		}
		using func_t = void (*)(RE::ShadowSceneNode*, const RE::NiPointer<RE::BSLight>&);
		static REL::Relocation<func_t> func{ REL::RelocationID(99698, 106332) };
		func(a_scene, a_light);
	}

	void RemoveAllLightsFromScene(RE::ShadowSceneNode* a_scene)
	{
		if (!a_scene) {
			return;
		}
		using func_t = void (*)(RE::ShadowSceneNode*);
		static REL::Relocation<func_t> func{ REL::RelocationID(99704, 106338) };
		func(a_scene);
	}

	void SetScenePortalGraph(RE::ShadowSceneNode* a_scene, RE::BSPortalGraph* a_graph)
	{
		if (!a_scene) {
			return;
		}
		using func_t = void (*)(RE::ShadowSceneNode*, RE::BSPortalGraph*);
		static REL::Relocation<func_t> func{ REL::RelocationID(99741, 106385) };
		func(a_scene, a_graph);
	}

	RE::NiPointer<RE::ShadowSceneNode> Create()
	{
		using ctor_t = RE::ShadowSceneNode* (*)(void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t);
		static REL::Relocation<ctor_t> ctor{ REL::RelocationID(99686, 106320) };
		RE::NiPointer<RE::ShadowSceneNode> scene(ctor(RE::malloc(0x308), 0x100, 4, 4, 0x4000, 0x80, 0x10));
		scene->GetRuntimeData().unk218 = 3;  // sceneGraphIndex = 3
		scene->name = "LFPortalScene";
		return scene;
	}

	void Clear(RE::ShadowSceneNode* a_scene)
	{
		if (!a_scene) {
			return;
		}
		RemoveAllLightsFromScene(a_scene);
		auto&               data = a_scene->GetRuntimeData();
		RE::BSSpinLockGuard locker(ObjectListLock(data));
		data.geometries.clear();
		data.particleNodes.clear();
		data.actorRootNodes.clear();
	}

	void Retire(RE::NiPointer<RE::ShadowSceneNode> a_scene)
	{
		if (!a_scene) {
			return;
		}
		Clear(a_scene.get());
		g_retired.push_back(std::move(a_scene));
	}

	bool LightUnder(const RE::BSLight* a_light, const RE::NiAVObject* a_ancestor)
	{
		return a_light && a_light->light && a_ancestor && IsUnder(a_light->light.get(), a_ancestor);
	}

	int Adopt(RE::ShadowSceneNode* a_scene, const RE::NiAVObject* a_cell3D, const std::vector<RE::NiPointer<RE::BSLight>>& a_coming)
	{
		if (!a_scene || !a_cell3D) {
			return 0;
		}
		int                                      moved = 0;
		std::unordered_set<const RE::BSLight*>   ours;
		std::unordered_set<const RE::NiLight*>   lit;
		ForEachLight(a_scene, [&](RE::BSLight* a_light) {
			ours.insert(a_light);
			if (a_light->light) {
				lit.insert(a_light->light.get());
			}
		});
		for (auto& light : LightQueueAdd(a_scene->GetRuntimeData())) {
			if (light && light->light) {
				lit.insert(light->light.get());
			}
		}
		for (auto& light : a_coming) {
			if (light && light->light) {
				lit.insert(light->light.get());
			}
		}

		for (auto* engineScene : RE::BSShaderManager::State::GetSingleton().shadowSceneNode) {
			if (!engineScene || engineScene == a_scene) {
				continue;
			}
			std::vector<RE::NiPointer<RE::BSLight>> lights;
			ForEachLight(engineScene, [&](RE::BSLight* a_light) {
				if (a_light->light && IsUnder(a_light->light.get(), a_cell3D)) {
					lights.emplace_back(a_light);
				}
			});
			for (auto& light : lights) {
				RemoveLightFromScene(engineScene, light);
				if (ours.insert(light.get()).second && light->light && lit.insert(light->light.get()).second) {
					AddLightToScene(a_scene, light.get());
					++moved;
				}
			}

			std::vector<RE::NiPointer<RE::BSLight>> queued;
			{
				auto&               data = engineScene->GetRuntimeData();
				RE::BSSpinLockGuard locker(LightQueueLock(data));
				auto&               queue = LightQueueAdd(data);
				for (auto it = queue.begin(); it != queue.end();) {
					if (*it && (*it)->light && IsUnder((*it)->light.get(), a_cell3D)) {
						queued.push_back(*it);
						it = queue.erase(it);
					} else {
						++it;
					}
				}
			}
			for (auto& light : queued) {
				if (ours.insert(light.get()).second && light->light && lit.insert(light->light.get()).second) {
					AddLightToScene(a_scene, light.get());
					++moved;
				}
			}
		}
		return moved;
	}

	std::vector<RE::NiPointer<RE::BSLight>> Take(RE::ShadowSceneNode* a_scene, const LightFilter& a_which)
	{
		std::vector<RE::NiPointer<RE::BSLight>> taken;
		if (!a_scene) {
			return taken;
		}
		auto&                                   data = a_scene->GetRuntimeData();
		RE::BSSpinLockGuard                     locker(LightQueueLock(data));
		std::unordered_set<const RE::BSLight*>  seenLight;
		std::unordered_set<const RE::NiLight*>  seenNi;
		const auto                              drain = [&](RE::BSTArray<RE::NiPointer<RE::BSLight>>& a_list) {
            RE::BSTArray<RE::NiPointer<RE::BSLight>> kept;
            for (auto& light : a_list) {
                if (light && light->light && light.get() != data.sunLight && light.get() != data.cloudLight && a_which(light.get())) {
                    const bool uniquePtr = seenLight.insert(light.get()).second;
                    const bool uniqueNi = seenNi.insert(light->light.get()).second;
                    if (uniquePtr && uniqueNi) {
                        taken.push_back(light);
                    }
                } else {
                    kept.push_back(light);
                }
            }
            a_list = std::move(kept);
		};
		drain(data.activeLights);
		drain(ActiveShadowLights(data));
		drain(LightQueueAdd(data));
		return taken;
	}

	int CancelPendingRemovals(RE::ShadowSceneNode* a_scene, const std::vector<RE::NiPointer<RE::BSLight>>& a_lights)
	{
		if (!a_scene || a_lights.empty()) {
			return 0;
		}
		std::unordered_set<const RE::BSLight*> wantedBS;
		std::unordered_set<const RE::NiLight*> wantedNi;
		for (const auto& l : a_lights) {
			if (!l) {
				continue;
			}
			wantedBS.insert(l.get());
			if (l->light) {
				wantedNi.insert(l->light.get());
			}
		}
		auto&               data = a_scene->GetRuntimeData();
		RE::BSSpinLockGuard locker(LightQueueLock(data));
		auto&               remQueue = LightQueueRemove(data);
		int                 cancelled = 0;
		for (auto it = remQueue.begin(); it != remQueue.end();) {
			const bool match = *it && (wantedBS.contains(it->get()) || ((*it)->light && wantedNi.contains((*it)->light.get())));
			if (match) {
				it = remQueue.erase(it);
				++cancelled;
			} else {
				++it;
			}
		}
		return cancelled;
	}

	bool ContainsNiLight(RE::ShadowSceneNode* a_scene, const RE::NiLight* a_niLight)
	{
		if (!a_scene || !a_niLight) {
			return false;
		}
		auto&               data = a_scene->GetRuntimeData();
		RE::BSSpinLockGuard locker(LightQueueLock(data));
		const auto          same = [&](const RE::NiPointer<RE::BSLight>& a_other) {
            return a_other && a_other->light.get() == a_niLight;
		};
		return std::ranges::any_of(data.activeLights, same) ||
		       std::ranges::any_of(ActiveShadowLights(data), same) ||
		       std::ranges::any_of(LightQueueAdd(data), same);
	}

	int Give(RE::ShadowSceneNode* a_scene, std::vector<RE::NiPointer<RE::BSLight>>& a_lights, const LightFilter& a_which)
	{
		if (!a_scene || a_lights.empty()) {
			return 0;
		}
		std::vector<RE::NiPointer<RE::BSLight>> toAdd;
		{
			auto&                                  data = a_scene->GetRuntimeData();
			RE::BSSpinLockGuard                    locker(LightQueueLock(data));
			const auto&                            shadowLights = ActiveShadowLights(data);
			const auto&                            addQueue = LightQueueAdd(data);
			auto&                                  remQueue = LightQueueRemove(data);
			std::unordered_set<const RE::NiLight*> queuedNi;
			std::erase_if(a_lights, [&](const RE::NiPointer<RE::BSLight>& a_light) {
				if (!a_light || !a_light->light || !a_which(a_light.get())) {
					return false;
				}
				const auto same = [&](const RE::NiPointer<RE::BSLight>& a_other) {
					return a_other && a_other->light == a_light->light;
				};
				// If a matching light was queued for async removal (e.g. UnmergeFromWorld on the same frame as arrival),
				// cancel that pending removal so the light stays alive in the scene.
				for (auto rit = remQueue.begin(); rit != remQueue.end();) {
					if (*rit && ((*rit).get() == a_light.get() || (*rit)->light == a_light->light)) {
						rit = remQueue.erase(rit);
					} else {
						++rit;
					}
				}
				if (std::ranges::any_of(data.activeLights, same) ||
					std::ranges::any_of(shadowLights, same) ||
					std::ranges::any_of(addQueue, same)) {
					return false;
				}
				if (!queuedNi.insert(a_light->light.get()).second) {
					return false;
				}
				toAdd.push_back(a_light);
				return true;
			});
		}
		// AddLightToScene acquires LightQueueLock itself and keeps ShadowSceneNode->unk228 & UpdateLights routing intact.
		for (auto& light : toAdd) {
			AddLightToScene(a_scene, light.get());
		}
		return static_cast<int>(toAdd.size());
	}

	void Dispose(std::vector<RE::NiPointer<RE::BSLight>>& a_lights)
	{
		if (a_lights.empty()) {
			return;
		}
		static RE::NiPointer<RE::ShadowSceneNode> bin = Create();
		{
			auto&               data = bin->GetRuntimeData();
			RE::BSSpinLockGuard locker(LightQueueLock(data));
			for (auto& light : a_lights) {
				if (light && light->light) {
					data.activeLights.push_back(light);
				}
			}
		}
		RemoveAllLightsFromScene(bin.get());
		a_lights.clear();
	}

	std::vector<RE::NiPointer<RE::BSLight>> WorldLights()
	{
		std::vector<RE::NiPointer<RE::BSLight>> lights;
		if (auto* world = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0]) {
			ForEachLight(world, [&](RE::BSLight* a_light) { lights.emplace_back(a_light); });
		}
		return lights;
	}
}
