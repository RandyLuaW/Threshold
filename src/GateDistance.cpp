#include "GateDistance.h"

#include "Config.h"
#include "DoorGeometry.h"
#include "GatePreview.h"

#include <SKSE/SKSE.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <utility>

namespace Portal::GateDistance
{
	namespace
	{
		using namespace GateVisibility;
		using Node = RE::NiPointer<RE::NiNode>;
		using Clock = std::chrono::steady_clock;
		constexpr unsigned kBudget = 40u * 1024u * 1024u;
		constexpr unsigned kMaxShapes = 224;

		struct Sample
		{
			RE::NiAVObject* shape{};  // owned by the private root while staged
			GatePreview::Ticket ticket{};
			bool objects{};
		};

		struct Batch
		{
			Key key{};
			Plan plan{};
			std::uint32_t provider{};
			unsigned cursor{}, attempted{}, loaded{}, bytes{}, count{};
			Node root;
			RE::NiPoint3 point{}, normal{};
			std::array<Sample, kMaxShapes> shapes{};
		};

		Batch staged;

		bool Enabled()
		{
			const auto& cfg = Config::Get();
			return cfg.allowCityGates && cfg.cityGateDistantLOD && cfg.showExteriorLOD && cfg.nativeClipMask;
		}

		std::uint32_t Resolve(const Key& key, RE::TESWorldSpace* target, bool report)
		{
			if (!Enabled() || !key.Valid() || !target || target->GetFormID() != key.link.destinationWorld) return 0;
			auto* parent = target->parentWorld;
			const auto id = target->GetFormID();
			const auto parentID = parent ? parent->GetFormID() : 0u;
			const bool useParent = target->parentUseFlags.any(RE::TESWorldSpace::ParentUseFlag::kUseLODData);
			const auto provider = Provider(id, useParent, parentID);
			auto* world = provider == id ? target : parent;
			const auto* edid = world ? world->GetFormEditorID() : nullptr;
			const bool valid = provider && edid && Editor(provider) == edid;
			if (report && Config::Get().verboseLog)
				SKSE::log::info("[GateLOD] source batch={} door={:08X} target={:08X} parent={:08X} flags={:04X} inherit={} provider={:08X} verified={}",
					key.batch, key.link.sourceDoor, id, parentID, target->parentUseFlags.underlying(), useParent, provider, valid);
			return valid ? provider : 0;
		}

		bool Static(RE::NiAVObject* obj)
		{
			return obj && !obj->controllers && !obj->collisionObject && !obj->GetUserData() &&
			       !obj->GetAppCulled() && obj->local.rotate == RE::NiMatrix3{};
		}

		const char* Reject(RE::BSGeometry* geo, const Tile& tile, int& featureID, const char* sourceName = nullptr)
		{
			if (!geo) return "geometry";
			if (geo->controllers) return "controller";
			if (geo->collisionObject) return "collision";
			if (geo->GetUserData()) return "user";
			if (geo->GetAppCulled()) return "hidden";
			if (!(geo->local.rotate == RE::NiMatrix3{})) return "rotation";
			if (geo->AsDynamicTriShape() ||
			    (tile.objects ? !geo->AsSubIndexTriShape() : (!geo->AsTriShape() || geo->AsSubIndexTriShape()))) return "type";
			const auto& data = geo->GetGeometryRuntimeData();
			const auto& bound = geo->GetModelData().modelBound;
			const auto& pos = geo->local.translate;
			// Some clone policies omit the geometry name. The source must
			// still have passed the exact name, transform and shader checks.
			const auto* name = sourceName ? sourceName : geo->name.c_str();
			if (data.skinInstance) return "skin";
			if (!data.rendererData) return "renderer";
			if (!(bound.radius > 0 && bound.radius < 16384) ||
			    !(std::abs(bound.center.x) < 16384 && std::abs(bound.center.y) < 16384 && std::abs(bound.center.z) < 32768)) return "bound";
			if (!name || !*name) return "unnamed";
			if (!Shape(tile, name, pos.x, pos.y, pos.z, geo->local.scale)) return "nameOrTransform";
			auto* effect = data.properties[RE::BSGeometry::States::kEffect].get();
			auto* shader = effect ? netimmerse_cast<RE::BSShaderProperty*>(effect) : nullptr;
			auto* mat = shader ? shader->material : nullptr;
			if (!shader) return "shader";
			if (!mat) return "material";
			if (shader->controllers) return "shaderController";
			if (mat->GetType() != RE::BSShaderMaterial::Type::kLighting) return "lighting";
			using F = RE::BSShaderMaterial::Feature;
			const auto feature = mat->GetFeature();
			featureID = static_cast<int>(feature);
			const bool allowed = tile.objects ? (feature == F::kDefault || feature == F::kLODObjectsHD || feature == F::kMultiIndexTriShapeSnow) :
			                                   (feature == F::kLODLand || feature == F::kLODLandNoise);
			return allowed ? nullptr : "feature";
		}

		struct Inspection
		{
			unsigned groups{}, geometry{}, eligible{}, copied{};
		};

		// Never parent a cached model or copy a shared BSMultiBound. Only accept
		// direct shapes below identity groups from the expected SSE LOD formats.
		void Collect(RE::NiNode* node, const Tile& tile, unsigned depth, Inspection& stats)
		{
			if (depth > 1 || !Static(node) || node->local.scale != 1.0f ||
			    node->local.translate != RE::NiPoint3{} || node->GetChildren().capacity() > 128) return;
			++stats.groups;
			for (auto& child : node->GetChildren()) {
				if (!child || child->parent != node || staged.count >= kMaxShapes) continue;
				if (auto* sub = child->AsNode()) {
					if (sub->AsMultiBoundNode()) Collect(sub, tile, depth + 1, stats);
					continue;
				}
				auto* geo = child->AsGeometry();
				if (geo) ++stats.geometry;
				if (!geo) continue;
				int feature = -1;
				const auto* reason = Reject(geo, tile, feature);
				const auto report = [&](const char* stage, const char* result) {
					if (tile.objects || !Config::Get().verboseLog) return;
					const auto& p = geo->local.translate;
					const char* name = geo->name.c_str();
					SKSE::log::info("[GateLOD] inspect batch={} tile={}.{}.{} index={} stage={} result={} name={:.48} "
						"xyz=({:.2f},{:.2f},{:.2f}) scale={:.3f} radius={:.1f} feature={}",
						staged.key.batch, tile.level, tile.x, tile.y, stats.geometry, stage, result,
						name && *name ? name : "-", p.x, p.y, p.z, geo->local.scale, geo->GetModelData().modelBound.radius, feature);
				};
				report("source", reason ? reason : "eligible");
				if (reason) continue;
				++stats.eligible;
				RE::NiPointer<RE::NiAVObject> copy(geo->Clone());
				feature = -1;
				const auto* issue = !copy ? "noCopy" : copy.get() == geo ? "alias" : copy->parent ? "parent" :
					Reject(copy->AsGeometry(), tile, feature, geo->name.c_str());
				if (issue) {
					report("clone", issue);
					continue;
				}
				++stats.copied;
				// BTO object origins already include the tile offset. BTR origins do not.
				if (!tile.objects) copy->local.translate = { tile.x * kCell, tile.y * kCell, 0.0f };
				staged.root->AttachChild(copy.get(), true);
				if (copy->parent == staged.root.get())
					staged.shapes[staged.count++] = { copy.get(), {}, tile.objects };
			}
		}

		const char* ReadTile(const Tile& tile, const std::string& path, unsigned& size, int& code, Inspection& stats)
		{
			{
				RE::BSResourceNiBinaryStream stream("Meshes\\" + path);
				if (!stream.good() || !stream.stream) return "missing";
				size = stream.stream->totalSize;
				if (size < 128 || size > 10u * 1024u * 1024u || size > kBudget - staged.bytes) return "size";
				char header[kHeaderBytes]{};
				if (!stream.read(header, kHeaderBytes) || !SseHeader(header)) return "header";
			}
			++staged.attempted;
			staged.bytes += size;
			Node model;
			const auto result = RE::BSModelDB::Demand(path.c_str(), model, RE::BSModelDB::DBTraits::ArgsType{});
			code = static_cast<int>(result);
			if (result != RE::BSResource::ErrorCode::kNone || !model) return "demand";
			if (model->AsNode() != model.get() || model->parent || (!tile.objects && !model->AsMultiBoundNode())) return "root";
			++staged.loaded;
			const auto before = staged.count;
			Collect(model.get(), tile, 0, stats);
			return before == staged.count ? "noEligibleClone" : "staged";
		}
	}

	void Start(const Key& key, RE::TESWorldSpace* world)
	{
		Clear();
		if (!Enabled()) return;
		staged.key = key;
		staged.provider = Resolve(key, world, true);
		staged.plan = GateVisibility::Build(key, staged.provider);
		if (staged.plan.count) staged.root.reset(RE::NiNode::Create());
		if (staged.root) staged.root->name = "LFGateDistance";
		if (Config::Get().verboseLog)
			SKSE::log::info("[GateLOD] plan batch={} door={:08X} grid=({},{}) dir=({},{}) files={} root={}",
				key.batch, key.link.sourceDoor, key.link.x, key.link.y, key.dx, key.dy, staged.plan.count, !!staged.root);
	}

	void Pump(const Key& key, RE::TESWorldSpace* world)
	{
		if (!staged.root || staged.root->parent || staged.cursor >= staged.plan.count || staged.count >= kMaxShapes) return;
		if (key != staged.key || Resolve(key, world, false) != staged.provider) {
			Clear();
			return;
		}
		// At most one resource per normal update. No waiting for this queue on open.
		const auto start = Clock::now();
		const auto tile = staged.plan.files[staged.cursor++];
		const auto before = staged.count;
		unsigned size = 0;
		int code = -1;
		try {
			const auto name = GateVisibility::Editor(staged.provider);
			const auto path = std::format("Terrain\\{}\\{}{}.{}.{}.{}.{}", name, tile.objects ? "Objects\\" : "",
				name, tile.level, tile.x, tile.y, tile.objects ? "bto" : "btr");
			Inspection stats;
			const auto* result = ReadTile(tile, path, size, code, stats);
			const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
			if (Config::Get().verboseLog)
				SKSE::log::info("[GateLOD] file batch={} path={} bytes={} result={} code={} groups={} geo={} eligible={} copied={} clones={} ms={:.2f}",
					key.batch, path, size, result, code, stats.groups, stats.geometry, stats.eligible, stats.copied, staged.count - before, ms);
		} catch (...) {
			SKSE::log::warn("[GateLOD] aborted batch={} index={}", key.batch, staged.cursor);
			Clear();
		}
	}

	RE::NiNode* Prepare(const Key& key, RE::TESWorldSpace* world, const RE::NiTransform& mapping)
	{
		if (!Enabled()) return nullptr;
		const auto* pair = DoorGeometry::ActiveMapping();
		const bool valid = staged.root && !staged.root->parent && staged.count && staged.key == key &&
		                   Resolve(key, world, false) == staged.provider && pair && pair->valid &&
		                   pair->sourceDoorID == key.link.sourceDoor && pair->linkedDoorID == key.link.linkedDoor &&
		                   mapping.scale == 1.0f;
		bool aligned = false;
		if (valid) {
			using namespace GateVisibility;
			const RE::NiPoint3 axis{ key.dx * 0.5f, key.dy * 0.5f, 0.0f };
			const auto& ap = pair->aperture;
			staged.normal = mapping.rotate * axis;
			const float edge = static_cast<float>(key.dx ? Front(key.link.x, key.dx) : Front(key.link.y, key.dy)) * kCell;
			const auto center = mapping.Invert() * ap.center;
			const float depth = key.dx ? (edge - center.x) * axis.x : (edge - center.y) * axis.y;
			staged.point = ap.center + staged.normal * depth;
			const auto& n = staged.normal;
			aligned = depth > kCell && depth < 4.0f * kCell && std::abs(n.z) < 0.001f &&
			          n.x * ap.inward.x + n.y * ap.inward.y > 0.69f;
		}
		if (Config::Get().verboseLog)
			SKSE::log::info("[GateLOD] merge batch={} door={:08X} files={}/{} attempted={} loaded={} bytes={} clones={} valid={} aligned={}",
				key.batch, key.link.sourceDoor, staged.cursor, staged.plan.count, staged.attempted, staged.loaded, staged.bytes,
				staged.count, valid, aligned);
		return aligned ? staged.root.get() : nullptr;
	}

	void Publish(RE::NiNode* parent, unsigned slot)
	{
		if (!parent || !staged.root || staged.root->parent || GateVisibility::Reserved(slot)) return;
		parent->AttachChild(staged.root.get(), true);
		const auto& children = parent->GetChildren();
		if (staged.root->parent != parent || slot >= children.capacity() ||
		    children[static_cast<std::uint16_t>(slot)].get() != staged.root.get()) {
			if (staged.root->parent == parent) parent->DetachChild(staged.root.get());
			SKSE::log::warn("[GateLOD] slotMismatch batch={} slot={}", staged.key.batch, slot);
			return;
		}
		published.store(staged.root.get(), std::memory_order_release);
		if (Config::Get().verboseLog)
			SKSE::log::info("[GateLOD] attached batch={} slot={} shapes={} boundary=({:.0f},{:.0f}) normal=({:.3f},{:.3f})",
				staged.key.batch, slot, staged.count, staged.point.x, staged.point.y, staged.normal.x, staged.normal.y);
	}

	void Track()
	{
		if (!published.load(std::memory_order_acquire)) return;
		for (unsigned i = 0; i < staged.count; ++i) {
			auto& s = staged.shapes[i];
			s.ticket = GatePreview::trace.Track(reinterpret_cast<std::uintptr_t>(s.shape));
		}
	}

	void Close()
	{
		if (!published.exchange(nullptr, std::memory_order_acq_rel)) return;
		using namespace GatePreview;
		if (staged.root && staged.root->parent) staged.root->parent->DetachChild(staged.root.get());
		if (!Config::Get().verboseLog) return;
		for (bool objects : { false, true }) {
			unsigned total{}, tracked{}, camera{}, main{}, clipped{}, dropped{}, issued{};
			for (unsigned i = 0; i < staged.count; ++i) {
				auto& s = staged.shapes[i];
				if (s.objects != objects) continue;
				++total;
				if (!s.ticket) continue;
				++tracked;
				const auto hit = trace.Read(std::exchange(s.ticket, {}));
				camera += (hit & Camera) != 0;
				main += (hit & Main) != 0;
				clipped += (hit & Clipped) != 0;
				dropped += (hit & Dropped) != 0;
				issued += (hit & Issued) != 0;
			}
			SKSE::log::info("[GateLOD] summary batch={} group={} shapes={} tracked={} camera={} main={} clipped={} dropped={} issued={}",
				staged.key.batch, objects ? "objects" : "land", total, tracked, camera, main, clipped, dropped, issued);
		}
	}

	void Clear()
	{
		Close();
		staged = {};
	}

	void SetMask(RE::NiAVObject* merged, RE::NiAVObject*& root, RE::NiPoint3& point, RE::NiPoint3& normal)
	{
		if (!merged || !published.load(std::memory_order_acquire) || !staged.root || staged.root->parent != merged) return;
		root = staged.root.get();
		point = staged.point;
		normal = staged.normal;
	}
}
