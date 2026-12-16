#include "LightScene.h"
#include "LightBudget.h"

#include <SKSE/SKSE.h>

namespace Portal::LightScene
{
	namespace
	{
		using List = RE::BSTArray<Lamp>;
		using Claims = LightBudget::Identities<Lamp>;
		std::vector<RE::NiPointer<Scene>> retained;

		// clib_multi types the two resident lists and add queue. Only the
		// removal list has an opaque element type in this runtime layout.
		struct Locked
		{
			Scene::RUNTIME_DATA& state;
			RE::BSSpinLockGuard guard;
			List& regular;
			List& shadow;
			List& incoming;
			List& outgoing;

			explicit Locked(Scene* scene) :
				state(scene->GetRuntimeData()), guard(state.unk1A8),
				regular(state.activeLights), shadow(state.unk148), incoming(state.unk160),
				outgoing(reinterpret_cast<List&>(state.unk178))
			{}

			bool Movable(const Lamp& ref) const
			{
				if (!ref || !ref->light) return false;
				const auto* owner = ref.get();
				return owner != state.sunLight && owner != state.cloudLight;
			}

			template <class Record>
			void Index(Record record) const
			{
				for (const auto* list : { &regular, &shadow, &incoming }) {
					for (const auto& item : *list) record(item);
				}
			}

			int Cancel(const Claims& desired)
			{
				return LightBudget::Extract(outgoing, [&](const Lamp& item) { return desired.Includes(item); });
			}
		};

		// Acquire references before dropping the source lock. Resident entries
		// require the engine's removal callback, pending additions do not.
		void Collect(Scene* source, const RE::NiAVObject* root, Inventory& candidates)
		{
			const auto first = candidates.size();
			auto stop = first;
			{
				Locked view(source);
				Claims known;
				const auto gather = [&](const Lamp& item) {
					if (!view.Movable(item) || !LightUnder(item.get(), root)) return false;
					if (known.Claim(item)) candidates.emplace_back(item);
					return true;
				};
				std::unordered_set<RE::BSLight*> owners;
				for (auto* list : { &view.regular, &view.shadow }) {
					for (const auto& item : *list) {
						if (view.Movable(item) && LightUnder(item.get(), root) && owners.emplace(item.get()).second) {
							candidates.emplace_back(item);
							known.Remember(item);
						}
					}
				}
				stop = candidates.size();
				LightBudget::Extract(view.incoming, gather);
			}
			for (auto i = first; i < stop; ++i) RemoveLightFromScene(source, candidates[i]);
		}

		int Submit(Scene* target, const Inventory& items)
		{
			for (const auto& ref : items) AddLightToScene(target, ref.get());
			return static_cast<int>(items.size());
		}
	}

	void ProcessBatch(Scene* target, void* argument, Update run)
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		const RE::NiPoint3 center = player ? player->GetPosition() : RE::NiPoint3{};
		LightBudget::Batch<Lamp> batch;
		{
			Locked view(target);
			batch.Select(view.incoming, view.regular, view.shadow, view.outgoing,
				[&](const Lamp& ref) { return ref->light->world.translate.GetSquaredDistance(center); });
		}
		run(target, argument);
		if (batch.Empty()) return;
		Locked view(target);
		batch.Reconcile(view.incoming, view.regular, view.shadow, view.outgoing);
	}

	bool LightUnder(const RE::BSLight* ref, const RE::NiAVObject* root)
	{
		if (!root || !ref) return false;
		const RE::NiAVObject* cursor = ref->light.get();
		while (cursor && cursor != root) cursor = cursor->parent;
		return cursor == root;
	}

	Inventory WorldLights()
	{
		Inventory snapshot;
		auto* main = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		if (main) {
			Locked view(main);
			snapshot.reserve(view.regular.size() + view.shadow.size());
			for (const auto* list : { &view.regular, &view.shadow }) {
				for (const auto& item : *list) {
					if (item) snapshot.emplace_back(item);
				}
			}
		}
		return snapshot;
	}

	Emitters Snapshot(Scene* scene)
	{
		Emitters sources;
		if (scene) {
			Locked view(scene);
			view.Index([&](const Lamp& ref) {
				if (ref && ref->light) sources.emplace(ref->light.get());
			});
		}
		return sources;
	}

	int Adopt(Scene* destination, const RE::NiAVObject* root, const Inventory& expected)
	{
		if (!destination || !root) return 0;
		Inventory candidates;
		for (auto* source : RE::BSShaderManager::State::GetSingleton().shadowSceneNode) {
			if (source && source != destination) Collect(source, root, candidates);
		}
		if (candidates.empty()) return 0;
		Claims reserved;
		for (const auto& ref : expected) reserved.Remember(ref);
		{
			Locked view(destination);
			view.Index([&](const Lamp& item) { reserved.Remember(item); });
		}
		LightBudget::Extract(candidates, [&](const Lamp& ref) { return !reserved.Claim(ref); });
		return Submit(destination, candidates);
	}

	Inventory Take(Scene* scene, const LightFilter& matches)
	{
		Inventory result;
		if (!scene) return result;
		Locked view(scene);
		Claims picked;
		for (auto* list : { &view.regular, &view.shadow, &view.incoming }) {
			LightBudget::Extract(*list, [&](const Lamp& ref) {
				if (!view.Movable(ref) || !matches(ref.get())) return false;
				if (picked.Claim(ref)) result.emplace_back(ref);
				return true;
			});
		}
		return result;
	}

	int CancelPendingRemovals(Scene* scene, const Inventory& keep)
	{
		if (!scene || keep.empty()) return 0;
		Claims desired;
		for (const auto& ref : keep) desired.Remember(ref);
		return Locked(scene).Cancel(desired);
	}

	int Give(Scene* target, Inventory& stock, const LightFilter& matches)
	{
		if (!target || stock.empty()) return 0;
		Inventory deliver;
		Claims requested;
		{
			Locked view(target);
			LightBudget::Occupancy<Lamp> used(view.regular, view.shadow);
			for (const auto& item : view.incoming) used.Reserve(item);
			LightBudget::Extract(stock, [&](const Lamp& item) {
				if (!view.Movable(item) || !matches(item.get())) return false;
				requested.Remember(item);
				if (!used.Reserve(item)) return false;
				deliver.emplace_back(item);
				return true;
			});
			view.Cancel(requested);
		}
		return Submit(target, deliver);
	}

	void Dispose(Inventory& stock)
	{
		if (stock.empty()) return;
		static auto recycling = Create();
		if (!recycling) return;
		{
			Locked view(recycling.get());
			for (auto& item : stock) {
				if (item && item->light) view.regular.push_back(std::move(item));
			}
		}
		stock.clear();
		RemoveAllLightsFromScene(recycling.get());
	}

	RE::NiPointer<Scene> Create()
	{
		using Factory = Scene* (*)(void*, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned);
		static REL::Relocation<Factory> construct{ REL::RelocationID(99686, 106320) };
		constexpr unsigned graphSlot = 3;
		constexpr unsigned atlas = 0x4000;
		constexpr unsigned tile = 0x100;
		auto* memory = RE::malloc(0x308);
		if (!memory) return {};
		RE::NiPointer<Scene> result(construct(memory, tile, 4, 4, atlas, 128, 16));
		if (result) {
			result->name = "LFPortalScene";
			result->GetRuntimeData().unk218 = graphSlot;
		}
		return result;
	}

	void Clear(Scene* scene)
	{
		if (!scene) return;
		RemoveAllLightsFromScene(scene);
		auto& state = scene->GetRuntimeData();
		RE::BSSpinLockGuard objects(state.unk1F8);
		state.actorRootNodes.clear();
		state.particleNodes.clear();
		state.geometries.clear();
	}

	void Retire(RE::NiPointer<Scene> scene)
	{
		if (scene) {
			retained.emplace_back(std::move(scene));
			Clear(retained.back().get());
		}
	}

	void AddLightToScene(Scene* target, RE::BSLight* ref)
	{
		static REL::Relocation<decltype(&AddLightToScene)> attach{ REL::RelocationID(99693, 106327) };
		if (target && ref && ref->light) attach(target, ref);
	}

	void RemoveLightFromScene(Scene* source, const Lamp& ref)
	{
		static REL::Relocation<decltype(&RemoveLightFromScene)> detach{ REL::RelocationID(99698, 106332) };
		if (source && ref && ref->light) detach(source, ref);
	}

	void RemoveAllLightsFromScene(Scene* source)
	{
		static REL::Relocation<decltype(&RemoveAllLightsFromScene)> release{ REL::RelocationID(99704, 106338) };
		if (source) release(source);
	}

	void SetScenePortalGraph(Scene* scene, RE::BSPortalGraph* graph)
	{
		static REL::Relocation<decltype(&SetScenePortalGraph)> assign{ REL::RelocationID(99741, 106385) };
		if (scene) assign(scene, graph);
	}
}
