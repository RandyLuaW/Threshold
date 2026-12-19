#include "DoorGeometry.h"

#include "Config.h"
#include "DoorSwing.h"
#include "PreviewPhysics.h"
#include "RemoteCellLite.h"

#include <SKSE/SKSE.h>

#include <algorithm>
#include <cfloat>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_set>

namespace logger = SKSE::log;

namespace RE
{
	// Verified against SkyrimSE.exe (0x0CD2C40) & NiInterpolator::Update1;
	// sizeof == 0x20, unused channels hold -FLT_MAX (0xFF7FFFFF).
	class NiQuatTransform
	{
	public:
		NiPoint3     translate{};
		NiQuaternion rotate{ 1.0f, 0.0f, 0.0f, 0.0f };
		float        scale = 1.0f;
	};
	static_assert(sizeof(NiQuatTransform) == 0x20);
}

namespace Portal::DoorGeometry
{
	namespace
	{
		constexpr float kInvalidSentinel = -1e30f;

		// Local-space vertex coordinates above this magnitude cannot come from a real Skyrim mesh.
		// Used only as a decoder guard: a mis-decoded vertex is dropped and counted, never trusted.
		constexpr float kMaxPlausibleLocalCoord = 1.0e5f;

		[[nodiscard]] bool StartsWithNoCase(const char* a_text, const char* a_prefix) noexcept
		{
			if (!a_text || !a_prefix) {
				return false;
			}
			const auto len = std::strlen(a_prefix);
			return _strnicmp(a_text, a_prefix, len) == 0;
		}

		[[nodiscard]] bool IsDoorToBlack(const RE::NiAVObject* a_obj) noexcept
		{
			return a_obj && StartsWithNoCase(a_obj->name.c_str(), "DoorToBlack");
		}

		[[nodiscard]] bool ValidVec(const RE::NiPoint3& a_v) noexcept
		{
			return a_v.x > kInvalidSentinel && a_v.y > kInvalidSentinel && a_v.z > kInvalidSentinel &&
			       std::isfinite(a_v.x) && std::isfinite(a_v.y) && std::isfinite(a_v.z);
		}

		[[nodiscard]] bool ValidQuat(const RE::NiQuaternion& a_q) noexcept
		{
			return a_q.w > kInvalidSentinel && a_q.x > kInvalidSentinel && a_q.y > kInvalidSentinel && a_q.z > kInvalidSentinel &&
			       std::isfinite(a_q.w) && std::isfinite(a_q.x) && std::isfinite(a_q.y) && std::isfinite(a_q.z);
		}

		[[nodiscard]] bool ValidScalar(float a_s) noexcept
		{
			return a_s > kInvalidSentinel && std::isfinite(a_s) && a_s > 0.0f;
		}

		[[nodiscard]] RE::NiMatrix3 QuatToMatrix(const RE::NiQuaternion& a_q) noexcept
		{
			const float norm = std::sqrt(a_q.w * a_q.w + a_q.x * a_q.x + a_q.y * a_q.y + a_q.z * a_q.z);
			if (norm <= 1e-6f) {
				return RE::NiMatrix3{};
			}
			const float inv = 1.0f / norm;
			const float w = a_q.w * inv;
			const float x = a_q.x * inv;
			const float y = a_q.y * inv;
			const float z = a_q.z * inv;

			const float xx = x * x, yy = y * y, zz = z * z;
			const float xy = x * y, xz = x * z, yz = y * z;
			const float wx = w * x, wy = w * y, wz = w * z;

			RE::NiMatrix3 m{};
			m.entry[0][0] = 1.0f - 2.0f * (yy + zz);
			m.entry[0][1] = 2.0f * (xy - wz);
			m.entry[0][2] = 2.0f * (xz + wy);
			m.entry[1][0] = 2.0f * (xy + wz);
			m.entry[1][1] = 1.0f - 2.0f * (xx + zz);
			m.entry[1][2] = 2.0f * (yz - wx);
			m.entry[2][0] = 2.0f * (xz - wy);
			m.entry[2][1] = 2.0f * (yz + wx);
			m.entry[2][2] = 1.0f - 2.0f * (xx + yy);
			return m;
		}

		[[nodiscard]] RE::NiQuaternion Slerp(const RE::NiQuaternion& a_a, RE::NiQuaternion a_b, float a_t) noexcept
		{
			float dot = a_a.w * a_b.w + a_a.x * a_b.x + a_a.y * a_b.y + a_a.z * a_b.z;
			if (dot < 0.0f) {
				a_b.w = -a_b.w;
				a_b.x = -a_b.x;
				a_b.y = -a_b.y;
				a_b.z = -a_b.z;
				dot = -dot;
			}
			if (dot > 0.9995f) {
				RE::NiQuaternion q{
					a_a.w + (a_b.w - a_a.w) * a_t,
					a_a.x + (a_b.x - a_a.x) * a_t,
					a_a.y + (a_b.y - a_a.y) * a_t,
					a_a.z + (a_b.z - a_a.z) * a_t
				};
				const float n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
				if (n > 1e-6f) {
					q.w /= n; q.x /= n; q.y /= n; q.z /= n;
				}
				return q;
			}
			dot = std::clamp(dot, -1.0f, 1.0f);
			const float theta = std::acos(dot);
			const float sinT = std::sin(theta);
			const float wa = std::sin((1.0f - a_t) * theta) / sinT;
			const float wb = std::sin(a_t * theta) / sinT;
			return RE::NiQuaternion{
				wa * a_a.w + wb * a_b.w,
				wa * a_a.x + wb * a_b.x,
				wa * a_a.y + wb * a_b.y,
				wa * a_a.z + wb * a_b.z
			};
		}

		[[nodiscard]] RE::NiQuaternion MatrixToQuat(const RE::NiMatrix3& a_m) noexcept
		{
			RE::NiQuaternion q{};
			const float      trace = a_m.entry[0][0] + a_m.entry[1][1] + a_m.entry[2][2];
			if (trace > 0.0f) {
				const float s = std::sqrt(trace + 1.0f) * 2.0f;
				q.w = 0.25f * s;
				q.x = (a_m.entry[2][1] - a_m.entry[1][2]) / s;
				q.y = (a_m.entry[0][2] - a_m.entry[2][0]) / s;
				q.z = (a_m.entry[1][0] - a_m.entry[0][1]) / s;
			} else if (a_m.entry[0][0] > a_m.entry[1][1] && a_m.entry[0][0] > a_m.entry[2][2]) {
				const float s = std::sqrt(1.0f + a_m.entry[0][0] - a_m.entry[1][1] - a_m.entry[2][2]) * 2.0f;
				q.w = (a_m.entry[2][1] - a_m.entry[1][2]) / s;
				q.x = 0.25f * s;
				q.y = (a_m.entry[0][1] + a_m.entry[1][0]) / s;
				q.z = (a_m.entry[0][2] + a_m.entry[2][0]) / s;
			} else if (a_m.entry[1][1] > a_m.entry[2][2]) {
				const float s = std::sqrt(1.0f + a_m.entry[1][1] - a_m.entry[0][0] - a_m.entry[2][2]) * 2.0f;
				q.w = (a_m.entry[0][2] - a_m.entry[2][0]) / s;
				q.x = (a_m.entry[0][1] + a_m.entry[1][0]) / s;
				q.y = 0.25f * s;
				q.z = (a_m.entry[1][2] + a_m.entry[2][1]) / s;
			} else {
				const float s = std::sqrt(1.0f + a_m.entry[2][2] - a_m.entry[0][0] - a_m.entry[1][1]) * 2.0f;
				q.w = (a_m.entry[1][0] - a_m.entry[0][1]) / s;
				q.x = (a_m.entry[0][2] + a_m.entry[2][0]) / s;
				q.y = (a_m.entry[1][2] + a_m.entry[2][1]) / s;
				q.z = 0.25f * s;
			}
			return q;
		}

		[[nodiscard]] RE::NiMatrix3 MakeZRotation(float a_yaw) noexcept
		{
			const float c = std::cos(a_yaw);
			const float s = std::sin(a_yaw);
			RE::NiMatrix3 m{};
			m.entry[0][0] = c;
			m.entry[0][1] = -s;
			m.entry[1][0] = s;
			m.entry[1][1] = c;
			m.entry[2][2] = 1.0f;
			return m;
		}

		[[nodiscard]] float Dot3(const RE::NiPoint3& a_a, const RE::NiPoint3& a_b) noexcept
		{
			return a_a.x * a_b.x + a_a.y * a_b.y + a_a.z * a_b.z;
		}

		[[nodiscard]] RE::NiMatrix3 MulMat3(const RE::NiMatrix3& a_a, const RE::NiMatrix3& a_b) noexcept
		{
			RE::NiMatrix3 r{};
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j) {
					float sum = 0.0f;
					for (int k = 0; k < 3; ++k) {
						sum += a_a.entry[i][k] * a_b.entry[k][j];
					}
					r.entry[i][j] = sum;
				}
			}
			return r;
		}

		[[nodiscard]] RE::NiMatrix3 Transpose3(const RE::NiMatrix3& a_m) noexcept
		{
			RE::NiMatrix3 r{};
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j) {
					r.entry[i][j] = a_m.entry[j][i];
				}
			}
			return r;
		}

		[[nodiscard]] RE::NiPoint3 MulPoint(const RE::NiMatrix3& a_m, const RE::NiPoint3& a_v) noexcept
		{
			return {
				a_m.entry[0][0] * a_v.x + a_m.entry[0][1] * a_v.y + a_m.entry[0][2] * a_v.z,
				a_m.entry[1][0] * a_v.x + a_m.entry[1][1] * a_v.y + a_m.entry[1][2] * a_v.z,
				a_m.entry[2][0] * a_v.x + a_m.entry[2][1] * a_v.y + a_m.entry[2][2] * a_v.z
			};
		}

		[[nodiscard]] RE::NiQuaternion QuatMul(const RE::NiQuaternion& a_a, const RE::NiQuaternion& a_b) noexcept
		{
			RE::NiQuaternion q{};
			q.w = a_a.w * a_b.w - a_a.x * a_b.x - a_a.y * a_b.y - a_a.z * a_b.z;
			q.x = a_a.w * a_b.x + a_a.x * a_b.w + a_a.y * a_b.z - a_a.z * a_b.y;
			q.y = a_a.w * a_b.y - a_a.x * a_b.z + a_a.y * a_b.w + a_a.z * a_b.x;
			q.z = a_a.w * a_b.z + a_a.x * a_b.y - a_a.y * a_b.x + a_a.z * a_b.w;
			return q;
		}

		[[nodiscard]] RE::NiQuaternion QuatConj(const RE::NiQuaternion& a_q) noexcept
		{
			RE::NiQuaternion q{};
			q.w = a_q.w;
			q.x = -a_q.x;
			q.y = -a_q.y;
			q.z = -a_q.z;
			return q;
		}

		template <class Fn>
		void WalkSubtree(RE::NiAVObject* a_root, Fn&& a_fn)
		{
			if (!a_root) {
				return;
			}
			a_fn(a_root);
			if (auto* node = a_root->AsNode()) {
				for (auto& child : node->GetChildren()) {
					if (child) {
						WalkSubtree(child.get(), a_fn);
					}
				}
			}
		}

		[[nodiscard]] RE::NiControllerManager* FindControllerManager(RE::NiAVObject* a_root)
		{
			RE::NiControllerManager* found = nullptr;
			WalkSubtree(a_root, [&](RE::NiAVObject* a_obj) {
				if (found) {
					return;
				}
				for (auto* ctrl = a_obj->GetControllers(); ctrl; ctrl = ctrl->next.get()) {
					if (auto* mgr = ctrl->AsNiControllerManager()) {
						found = mgr;
						return;
					}
				}
			});
			return found;
		}

		[[nodiscard]] RE::NiControllerSequence* FindOpenSequence(RE::NiControllerManager* a_mgr)
		{
			if (!a_mgr) {
				return nullptr;
			}
			if (auto* seq = a_mgr->GetSequenceByName("Open")) {
				return seq;
			}
			for (auto& seq : a_mgr->sequenceArray) {
				if (seq && seq->name.c_str() && _stricmp(seq->name.c_str(), "Open") == 0) {
					return seq.get();
				}
			}
			return nullptr;
		}

		struct LeafTrack
		{
			RE::NiAVObject*               target = nullptr;
			RE::NiPointer<RE::NiAVObject> targetKeep;
			RE::NiTransform               restLocal{};
			RE::NiQuatTransform           startPose{};
			RE::NiQuatTransform           endPose{};
			// F10: the pose we actually drive towards. For doors whose vanilla "Open" sequence already swings
			// wide this is the vanilla end pose; otherwise it is a hinge swing computed in world space.
			RE::NiTransform     openLocal{};
			RE::NiQuaternion    openQuat{};
			bool                hasTranslate = false;
			bool                hasRotate = false;
			bool                hasScale = false;
			bool                forcedSwing = false;
			float               vanillaOpenDeg = 0.0f;
		};

		bool CollectLeafTracks(RE::NiAVObject* a_root, std::vector<LeafTrack>& a_out)
		{
			a_out.clear();
			auto* mgr = FindControllerManager(a_root);
			auto* seq = FindOpenSequence(mgr);
			if (!seq) {
				return false;
			}

			const float beginT = seq->beginKeyTime;
			const float endT = seq->endKeyTime;
			if (endT <= beginT + 1e-4f) {
				return false;
			}

			std::unordered_set<RE::NiAVObject*> seenTargets;
			for (std::uint32_t i = 0; i < seq->arraySize; ++i) {
				auto& item = seq->interpArray[i];
				auto* interp = item.interpolator.get();
				if (!interp) {
					continue;
				}

				RE::NiAVObject* target = nullptr;
				if (i < seq->arraySize && seq->idTagArray.data() && seq->idTagArray[i].avObjectName.c_str() &&
				    seq->idTagArray[i].avObjectName.c_str()[0] != '\0') {
					target = a_root->GetObjectByName(seq->idTagArray[i].avObjectName);
				}
				if (!target && item.interpCtlr) {
					if (auto* mt = netimmerse_cast<RE::NiMultiTargetTransformController*>(item.interpCtlr.get())) {
						for (std::uint16_t k = 0; k < mt->numInterps; ++k) {
							if (mt->targets && mt->targets[k] && !seenTargets.contains(mt->targets[k])) {
								target = mt->targets[k];
								break;
							}
						}
					} else if (item.interpCtlr->target) {
						target = netimmerse_cast<RE::NiAVObject*>(item.interpCtlr->target);
					}
				}

				if (!target || IsDoorToBlack(target) || !seenTargets.insert(target).second) {
					continue;
				}

				RE::NiQuatTransform q0{};
				RE::NiQuatTransform q1{};
				if (!interp->Update1(beginT, target, q0) || !interp->Update1(endT, target, q1)) {
					continue;
				}

				LeafTrack tr{};
				tr.target = target;
				tr.targetKeep.reset(target);
				tr.restLocal = target->local;
				tr.hasTranslate = ValidVec(q0.translate) && ValidVec(q1.translate);
				tr.hasRotate = ValidQuat(q0.rotate) && ValidQuat(q1.rotate);
				tr.hasScale = ValidScalar(q0.scale) && ValidScalar(q1.scale);
				if (!tr.hasTranslate) {
					q0.translate = q1.translate = target->local.translate;
				}
				if (!tr.hasRotate) {
					q0.rotate = q1.rotate = MatrixToQuat(target->local.rotate);
				}
				if (!tr.hasScale) {
					q0.scale = q1.scale = target->local.scale;
				}
				tr.startPose = q0;
				tr.endPose = q1;
				if (tr.hasTranslate || tr.hasRotate || tr.hasScale) {
					a_out.push_back(tr);
				}
			}
			return !a_out.empty();
		}

		// Collects world-space vertices of a subtree (ignoring DoorToBlack).
		//
		// F1 (root cause, verified by engine disassembly + full local NIF scan): SSE vertex positions are
		// ALWAYS 3x float32 at offset 0. `BSVertexDataSSE` has no half-float position variant, the engine
		// input-layout builder always emits R32G32B32A32_FLOAT for POSITION, and `VF_FULLPREC` was never set
		// in any of the 2196 door NIFs on this machine. The old code branched on VF_FULLPREC and therefore
		// always decoded half floats, producing HALF_MAX-sized garbage (65504.0) for the doorway bounds.
		void AccumulateGeometryPoints(RE::NiAVObject* a_root, const RE::NiTransform* a_frameOverride, bool a_excludeBlack,
			std::vector<RE::NiPoint3>& a_outWorldPts, std::uint32_t* a_outRejectedVerts = nullptr, bool* allRaw = nullptr)
		{
			WalkSubtree(a_root, [&](RE::NiAVObject* a_obj) {
				if (a_excludeBlack && IsDoorToBlack(a_obj)) {
					return;
				}
				auto* geo = a_obj->AsGeometry();
				if (!geo) {
					return;
				}
				auto* tri = geo->AsTriShape();
				auto* rdata = geo->GetGeometryRuntimeData().rendererData;
				if (tri && rdata && rdata->rawVertexData) {
					const auto  vcount = static_cast<std::uint32_t>(tri->GetTrishapeRuntimeData().vertexCount);
					const auto  desc = geo->GetGeometryRuntimeData().vertexDesc;
					const auto  stride = static_cast<std::uint32_t>((reinterpret_cast<const std::uint64_t&>(desc) & 0xFu) * 4u);
					const auto* raw = rdata->rawVertexData;
					if (vcount > 0 && desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) && stride >= 12u) {
						for (std::uint32_t v = 0; v < vcount; ++v) {
							const auto* p = raw + static_cast<std::size_t>(v) * stride;
							RE::NiPoint3 localPt{};
							std::memcpy(&localPt.x, p + 0, 4);
							std::memcpy(&localPt.y, p + 4, 4);
							std::memcpy(&localPt.z, p + 8, 4);
							if (!std::isfinite(localPt.x) || !std::isfinite(localPt.y) || !std::isfinite(localPt.z) ||
							    std::abs(localPt.x) > kMaxPlausibleLocalCoord ||
							    std::abs(localPt.y) > kMaxPlausibleLocalCoord ||
							    std::abs(localPt.z) > kMaxPlausibleLocalCoord) {
								if (a_outRejectedVerts) {
									++*a_outRejectedVerts;
								}
								continue;
							}
							const RE::NiPoint3 wp = geo->world * localPt;
							a_outWorldPts.push_back(a_frameOverride ? ((*a_frameOverride) * wp) : wp);
						}
						return;
					}
				}
				if (allRaw) *allRaw = false;
				// Fallback to NiBound sphere center if rawVertexData was stripped
				const auto& b = geo->worldBound;
				if (b.radius > 0.0f && b.radius < 2000.0f) {
					const auto c = a_frameOverride ? ((*a_frameOverride) * b.center) : b.center;
					a_outWorldPts.push_back(c);
				}
			});
		}

		[[nodiscard]] RE::NiPoint3 HorizontalForwardFromTeleport(RE::TESObjectREFR* a_door, RE::TESObjectREFR* a_otherDoor)
		{
			const auto doorPos = a_door->GetPosition();
			// A's ExtraTeleport holds destination near B; B's ExtraTeleport holds arrival marker near A!
			if (a_otherDoor) {
				if (auto* tp = a_otherDoor->extraList.GetByType<RE::ExtraTeleport>(); tp && tp->teleportData) {
					RE::NiPoint3 outward = tp->teleportData->position - doorPos;
					outward.z = 0.0f;
					if (outward.Unitize() > 1e-3f) {
						return RE::NiPoint3{ -outward.x, -outward.y, 0.0f };
					}
				}
			}
			const float yaw = a_door->GetAngleZ();
			return RE::NiPoint3{ std::sin(yaw), std::cos(yaw), 0.0f };
		}

		// Measures the doorway opening in the door frame. Returns false when the raw extents exceed the
		// physical limits (F2); in that case the outputs hold the RAW (unclamped) values so the caller can
		// log them and fall back to the worldBound path.
		[[nodiscard]] bool MeasureSubtreeInDoorFrame(const std::vector<RE::NiPoint3>& a_pts, const RE::NiPoint3& a_inward,
			float a_maxHalfWidth,
			RE::NiPoint3& a_outCenter, RE::NiPoint3& a_outRight, float& a_outHalfW, float& a_outHalfH, float& a_outHalfD)
		{
			if (a_pts.empty()) {
				return false;
			}
			RE::NiPoint3 inward = a_inward;
			inward.z = 0.0f;
			if (inward.Unitize() < 1e-4f) {
				inward = { 0.0f, 1.0f, 0.0f };
			}
			// World up is +Z; right = inward x up = (inward.y, -inward.x, 0)
			RE::NiPoint3 right{ inward.y, -inward.x, 0.0f };
			right.Unitize();

			float minR = std::numeric_limits<float>::max(), maxR = -std::numeric_limits<float>::max();
			float minD = std::numeric_limits<float>::max(), maxD = -std::numeric_limits<float>::max();
			float minZ = std::numeric_limits<float>::max(), maxZ = -std::numeric_limits<float>::max();
			for (const auto& p : a_pts) {
				const float r = p.x * right.x + p.y * right.y;
				const float d = p.x * inward.x + p.y * inward.y;
				minR = std::min(minR, r); maxR = std::max(maxR, r);
				minD = std::min(minD, d); maxD = std::max(maxD, d);
				minZ = std::min(minZ, p.z); maxZ = std::max(maxZ, p.z);
			}
			const float midR = 0.5f * (minR + maxR);
			const float midD = 0.5f * (minD + maxD);
			const float midZ = 0.5f * (minZ + maxZ);
			const float rawW = 0.5f * (maxR - minR);
			const float rawH = 0.5f * (maxZ - minZ);
			const float rawD = 0.5f * (maxD - minD);
			a_outCenter = RE::NiPoint3{
				right.x * midR + inward.x * midD,
				right.y * midR + inward.y * midD,
				midZ
			};
			a_outRight = right;
			a_outHalfW = std::max(12.0f, rawW);
			a_outHalfH = std::max(24.0f, rawH);
			a_outHalfD = std::max(2.0f, rawD);
			return std::isfinite(rawW) && std::isfinite(rawH) && std::isfinite(rawD) &&
			       rawW <= a_maxHalfWidth && rawH <= kMaxApertureHalfHeight && rawD <= kMaxApertureHalfDepth;
		}

		// Conservative fallback measurement from worldBound spheres. Bounds are approximations, so the
		// result is clamped to the physical limits unconditionally.
		[[nodiscard]] bool MeasureBoundsInDoorFrame(RE::NiAVObject* a_root, bool a_excludeBlack, const RE::NiPoint3& a_inward,
			RE::NiPoint3& a_outCenter, RE::NiPoint3& a_outRight, float& a_outHalfW, float& a_outHalfH, float& a_outHalfD)
		{
			if (!a_root) {
				return false;
			}
			RE::NiPoint3 inward = a_inward;
			inward.z = 0.0f;
			if (inward.Unitize() < 1e-4f) {
				inward = { 0.0f, 1.0f, 0.0f };
			}
			RE::NiPoint3 right{ inward.y, -inward.x, 0.0f };
			right.Unitize();

			float minR = std::numeric_limits<float>::max(), maxR = -std::numeric_limits<float>::max();
			float minD = std::numeric_limits<float>::max(), maxD = -std::numeric_limits<float>::max();
			float minZ = std::numeric_limits<float>::max(), maxZ = -std::numeric_limits<float>::max();
			bool  any = false;
			WalkSubtree(a_root, [&](RE::NiAVObject* a_obj) {
				if (a_excludeBlack && IsDoorToBlack(a_obj)) {
					return;
				}
				auto* geo = a_obj->AsGeometry();
				if (!geo) {
					return;
				}
				const auto& b = geo->worldBound;
				if (!(b.radius > 0.0f) || b.radius > 2000.0f || !std::isfinite(b.radius) ||
				    !std::isfinite(b.center.x) || !std::isfinite(b.center.y) || !std::isfinite(b.center.z)) {
					return;
				}
				const float cr = b.center.x * right.x + b.center.y * right.y;
				const float cd = b.center.x * inward.x + b.center.y * inward.y;
				minR = std::min(minR, cr - b.radius); maxR = std::max(maxR, cr + b.radius);
				minD = std::min(minD, cd - b.radius); maxD = std::max(maxD, cd + b.radius);
				minZ = std::min(minZ, b.center.z - b.radius); maxZ = std::max(maxZ, b.center.z + b.radius);
				any = true;
			});
			if (!any) {
				return false;
			}
			const float midR = 0.5f * (minR + maxR);
			const float midD = 0.5f * (minD + maxD);
			const float midZ = 0.5f * (minZ + maxZ);
			a_outCenter = RE::NiPoint3{
				right.x * midR + inward.x * midD,
				right.y * midR + inward.y * midD,
				midZ
			};
			a_outRight = right;
			a_outHalfW = std::clamp(0.5f * (maxR - minR), 12.0f, kMaxApertureHalfWidth);
			a_outHalfH = std::clamp(0.5f * (maxZ - minZ), 24.0f, kMaxApertureHalfHeight);
			a_outHalfD = std::clamp(0.5f * (maxD - minD), 2.0f, kMaxApertureHalfDepth);
			return true;
		}

		// Fills an aperture from decoded vertices, then from world bounds, then from hard defaults.
		// Never widen the fallback based on a bounding sphere.
		void FillAperture(RE::NiAVObject* a_root, const std::vector<RE::NiPoint3>& a_pts, const RE::NiPoint3& a_inward,
			RE::TESObjectREFR* a_door, DoorwayAperture& a_ap)
		{
			const auto doorID = a_door ? a_door->GetFormID() : 0u;
			a_ap.inward = a_inward;
			a_ap.up = { 0.0f, 0.0f, 1.0f };
			a_ap.right = { a_inward.y, -a_inward.x, 0.0f };

			const float vertexLimit = CityGate::VertexHalfWidthLimit(RemoteCellLite::HeldCityGate(), doorID, kMaxApertureHalfWidth);
			if (!a_pts.empty() &&
			    MeasureSubtreeInDoorFrame(a_pts, a_inward, vertexLimit, a_ap.center, a_ap.right, a_ap.halfWidth, a_ap.halfHeight, a_ap.halfDepth)) {
				a_ap.source = ApertureSource::kVertices;
				a_ap.valid = true;
				return;
			}
			if (!a_pts.empty()) {
				logger::warn("[DoorGeo] Door 0x{:08X} aperture out of physical range: half=({:.1f},{:.1f},{:.1f}) exceeds ({:.0f},{:.0f},{:.0f}); falling back to worldBound",
					doorID, a_ap.halfWidth, a_ap.halfHeight, a_ap.halfDepth,
					vertexLimit, kMaxApertureHalfHeight, kMaxApertureHalfDepth);
			}
			if (MeasureBoundsInDoorFrame(a_root, true, a_inward, a_ap.center, a_ap.right, a_ap.halfWidth, a_ap.halfHeight, a_ap.halfDepth)) {
				a_ap.source = ApertureSource::kWorldBounds;
				a_ap.valid = true;
				return;
			}

			a_ap.center = a_door ? (a_door->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 96.0f }) : RE::NiPoint3{};
			a_ap.halfWidth = 48.0f;
			a_ap.halfHeight = 96.0f;
			a_ap.halfDepth = 16.0f;
			a_ap.source = ApertureSource::kDefault;
			a_ap.valid = a_door != nullptr;
		}

		// Collects doorway points from the animated leaves when available, otherwise from the whole root.
		bool CollectAperturePoints(RE::NiAVObject* a_root, std::vector<RE::NiPoint3>& a_outPts)
		{
			if (!a_root) return false;
			bool allRaw = true;
			std::uint32_t           rejected = 0;
			std::vector<LeafTrack>  tracks;
			if (CollectLeafTracks(a_root, tracks)) {
				for (const auto& tr : tracks) {
					AccumulateGeometryPoints(tr.target, nullptr, true, a_outPts, &rejected, &allRaw);
				}
			}
			if (a_outPts.empty()) {
				allRaw = false;
				AccumulateGeometryPoints(a_root, nullptr, true, a_outPts, &rejected);
			}
			if (rejected > 0) {
				logger::warn("[DoorGeo] Rejected {} implausible vertex coordinate(s) while decoding door geometry (float32 decode guard)",
					rejected);
			}
			return allRaw && rejected == 0;
		}

		// Measure both local axes in world space, independent of the arrival
		// marker. The marker only selects the sign and rejects ambiguous sides.
		DoorwayAperture ObserveFrame(RE::NiAVObject* root, const std::vector<RE::NiPoint3>& points,
			const DoorwayAperture& live, bool rawLeaves)
		{
			DoorwayAperture frame{};
			if (!rawLeaves || points.size() < 8 || live.source != ApertureSource::kVertices) return frame;
			const auto& r = root->world.rotate;
			const FrameClip::XY x{ r.entry[0][0], r.entry[1][0] }, y{ r.entry[0][1], r.entry[1][1] };
			float x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
			for (const auto& p : points) {
				const FrameClip::XY q{ p.x - live.center.x, p.y - live.center.y };
				const float a = FrameClip::Dot(x, q), b = FrameClip::Dot(y, q);
				if (!std::isfinite(a) || !std::isfinite(b)) return frame;
				x0 = std::min(x0, a);
				x1 = std::max(x1, a);
				y0 = std::min(y0, b);
				y1 = std::max(y1, b);
			}
			const auto n = FrameClip::Normal(x, y, x1 - x0, y1 - y0, { live.inward.x, live.inward.y });
			if (n.x == 0 && n.y == 0) return frame;
			frame.inward = { n.x, n.y, 0 };
			frame.source = ApertureSource::kVertices;
			frame.valid = MeasureSubtreeInDoorFrame(points, frame.inward, kMaxApertureHalfWidth,
				frame.center, frame.right, frame.halfWidth, frame.halfHeight, frame.halfDepth);
			return frame;
		}

		DoorwayAperture ComputeAperture(RE::TESObjectREFR* a_door, RE::TESObjectREFR* a_otherDoor, DoorwayAperture* probe)
		{
			DoorwayAperture ap{};
			auto*           root = a_door ? a_door->Get3D(false) : nullptr;
			if (!root) {
				return ap;
			}

			const RE::NiPoint3      inward = HorizontalForwardFromTeleport(a_door, a_otherDoor);
			std::vector<RE::NiPoint3> pts;
			const bool raw = CollectAperturePoints(root, pts);
			FillAperture(root, pts, inward, a_door, ap);
			if (probe) *probe = ObserveFrame(root, pts, ap, raw);
			return ap;
		}

		struct CulledSaved
		{
			RE::NiPointer<RE::NiAVObject> obj;
			bool                          wasCulled = false;
			bool                          linkedSide = false;
		};

		struct TwoSidedSaved
		{
			RE::NiPointer<RE::BSShaderProperty> prop;
			bool                                wasTwoSided = false;
		};

		struct CollisionSaved
		{
			RE::NiPointer<RE::bhkNiCollisionObject> collObj;
			RE::NiPointer<RE::bhkWorldObject>       body;
			RE::bhkWorld*                           world = nullptr;
			bool                                    wasActive = false;
			bool                                    removedFromWorld = false;
			bool                                    linkedSide = false;
		};

		// F4: engine controllers that would otherwise rewrite leaf->local every frame.
		using ControllerFlags = decltype(RE::NiTimeController::flags);

		struct ControllerSaved
		{
			RE::NiPointer<RE::NiTimeController> ctrl;
			ControllerFlags                     savedFlags{};
		};

		struct SessionState
		{
			enum class Phase
			{
				kClosed,
				kOpening,
				kOpen,
				kClosing
			};

			Phase                          phase = Phase::kClosed;
			RE::FormID                     sourceDoorID = 0;
			RE::FormID                     linkedDoorID = 0;
			DoorPairMapping                mapping{};
			float                          fraction = 0.0f;
			float                          lastS = 0.0f;
			int                            diagOverwrites = 0;
			float                          durationSec = 0.35f;
			bool                           cutInFlight = false;
			std::vector<LeafTrack>         tracks;
			std::vector<CulledSaved>       culledObjects;
			std::vector<TwoSidedSaved>     shaderFlags;
			std::vector<CollisionSaved>    collisions;
			std::vector<ControllerSaved>   frozenControllers;
			std::unordered_set<const RE::NiAVObject*> exemptLeafSubtree;
		} g_door;

		struct PendingLinkedRestore
		{
			bool                        active = false;
			RE::FormID                  linkedDoorID = 0;
			RE::NiPoint3                center{};
			RE::NiPoint3                inward{ 0.0f, 1.0f, 0.0f };
			float                       halfDepth = 16.0f;
			float                       elapsedSec = 0.0f;
			float                       clearHoldSec = 0.0f;
			std::vector<CulledSaved>    culledObjects;
			std::vector<CollisionSaved> collisions;
		} g_pendingLinked;

		[[nodiscard]] RE::bhkWorld* AttachedWorldOfDoor(RE::FormID a_doorID) noexcept
		{
			if (a_doorID == 0) {
				return nullptr;
			}
			auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_doorID);
			if (!ref) {
				return nullptr;
			}
			if (auto* cell = ref->GetParentCell(); cell && cell->IsAttached()) {
				if (auto* w = cell->GetbhkWorld()) {
					return w;
				}
			}
			// Persistent exterior doors may sit in worldSpace->persistentCell; resolve their active exterior bhkWorld.
			if (auto* ws = ref->GetWorldspace()) {
				if (auto* player = RE::PlayerCharacter::GetSingleton()) {
					if (auto* pCell = player->GetParentCell(); pCell && !pCell->IsInteriorCell() && pCell->IsAttached() && player->GetWorldspace() == ws) {
						return pCell->GetbhkWorld();
					}
				}
				if (auto* held = RemoteCellLite::HeldCell(); held && !held->IsInteriorCell() && held->IsAttached() &&
				    held->GetRuntimeData().worldSpace == ws) {
					return held->GetbhkWorld();
				}
			}
			return nullptr;
		}

		void RestoreCollisionEntry(const CollisionSaved& a_col, RE::bhkWorld* a_attachedWorld)
		{
			if (a_col.collObj) {
				if (a_col.wasActive) {
					a_col.collObj->flags.set(RE::bhkNiCollisionObject::Flag::kActive);
				} else {
					a_col.collObj->flags.reset(RE::bhkNiCollisionObject::Flag::kActive);
				}
			}
			if (a_col.removedFromWorld && a_col.body && a_col.world && a_attachedWorld == a_col.world) {
				if (auto* hkp = a_col.body->referencedObject.get()) {
					auto* wo = static_cast<RE::hkpWorldObject*>(hkp);
					if (wo->world == nullptr) {
						a_col.body->MoveToWorld(a_attachedWorld);
					}
				}
			}
		}

		void RestorePendingLinkedNow(const char* a_reason)
		{
			if (!g_pendingLinked.active &&
			    g_pendingLinked.culledObjects.empty() &&
			    g_pendingLinked.collisions.empty()) {
				return;
			}
			const RE::FormID doorID = g_pendingLinked.linkedDoorID;
			auto*            attachedWorld = AttachedWorldOfDoor(doorID);
			const auto animTime = []() noexcept -> float {
				static REL::Relocation<float*> s_t{ REL::RelocationID(514188, 400333) };
				const float                    raw = s_t.get() ? *s_t.get() : 0.0f;
				return (std::isfinite(raw) && raw > 0.0f) ? raw : 0.0f;
			}();
			const bool observe = doorID == PreviewPhysics::Inn::exitDoor && Config::Get().traceInnDoor;
			const auto leaves = g_pendingLinked.culledObjects.size();
			unsigned restoredVis{}, hidden{};
			for (const auto& c : g_pendingLinked.culledObjects) {
				if (c.obj) {
					c.obj->SetAppCulled(c.wasCulled);
					if (!c.wasCulled && c.obj->parent) {
						RE::NiUpdateData upd{ animTime, RE::NiUpdateData::Flag::kNone };
						c.obj->Update(upd);
					}
					WalkSubtree(c.obj.get(), [](RE::NiAVObject* a_o) {
						a_o->previousWorld = a_o->world;
					});
					if (observe) {
						const bool culled = c.obj->GetAppCulled();
						hidden += culled;
						restoredVis += culled == c.wasCulled && c.obj->parent;
					}
				}
			}
			g_pendingLinked.culledObjects.clear();
			for (const auto& col : g_pendingLinked.collisions) {
				RestoreCollisionEntry(col, attachedWorld);
			}
			if (observe) {
				const auto* expected = attachedWorld ? attachedWorld->referencedObject.get() : nullptr;
				unsigned removed{}, restored{};
				for (const auto& col : g_pendingLinked.collisions) {
					if (!col.removedFromWorld) continue;
					++removed;
					const auto* body = col.body ? static_cast<const RE::hkpWorldObject*>(col.body->referencedObject.get()) : nullptr;
					if (body && expected && body->world == expected) ++restored;
				}
				logger::info("[InnDoor] restore door={:08X} reason={} delay={:.3f} removed={} restored={} world={} "
				             "objects={} restoredVis={} hidden={}",
					doorID, a_reason, g_pendingLinked.elapsedSec, removed, restored, expected != nullptr, leaves, restoredVis, hidden);
				if (auto log = spdlog::default_logger()) log->flush();
			}
			g_pendingLinked.collisions.clear();
			g_pendingLinked.active = false;
			g_pendingLinked.linkedDoorID = 0;
			g_pendingLinked.elapsedSec = 0.0f;
			g_pendingLinked.clearHoldSec = 0.0f;
			if (Config::Get().verboseLog) {
				logger::info("[DoorGeo] Linked door 0x{:08X} restored ({})", doorID, a_reason ? a_reason : "unknown");
			}
		}

		// F4: the normal path freezes both the manager and leaf writer. Both were verified to
		// early-out on their own NiTimeController::flags kActive bit (0x10, bit 3):
		//   NiControllerManager::Update           0x140CC03C0 -> movzx eax,[rcx+10h]; shr al,3; test al,1; je ret
		//   NiMultiTargetTransformController::Update 0x140CCD660 -> same prologue, then writes target->local
		// Flags are recorded verbatim and restored by RestorePristine() so BSModelDB-shared NIF templates and
		// later instances of the same door model are never polluted.
		void FreezeDoorControllers(RE::NiAVObject* a_root, RE::FormID base)
		{
			if (!a_root) {
				return;
			}
			std::unordered_set<RE::NiTimeController*> seen;
			std::uint32_t                             managers = 0;
			std::uint32_t                             transforms = 0;
			std::uint32_t                             others = 0;
			unsigned writers = 0;
			RE::NiTimeController* manager = nullptr;
			WalkSubtree(a_root, [&](RE::NiAVObject* a_obj) {
				for (auto* ctrl = a_obj->GetControllers(); ctrl; ctrl = ctrl->next.get()) {
					if (!seen.insert(ctrl).second) {
						continue;
					}
					ControllerSaved saved{};
					saved.ctrl.reset(ctrl);
					saved.savedFlags = ctrl->flags;
					g_door.frozenControllers.push_back(saved);
					if (ctrl->AsNiControllerManager() != nullptr) {
						++managers;
						manager = ctrl;
					} else if (ctrl->IsTransformController()) {
						++transforms;
					} else {
						++others;
					}
					if (netimmerse_cast<RE::NiMultiTargetTransformController*>(ctrl)) ++writers;
				}
			});
			const auto& cfg = Config::Get();
			const bool keep = PreviewPhysics::WhiterunTest::KeepManager(cfg.keepInnDoorManager,
				g_door.sourceDoorID, g_door.linkedDoorID, base, g_door.tracks.size(),
				g_door.frozenControllers.size(), managers, writers, cfg.keepInnExitManager);
			// An NPC may start a native sequence during the preview. The manager
			// must stay out of both the per-frame freeze and the final restore.
			// The leaf writer still stays frozen to protect the open pose.
			if (keep) {
				std::erase_if(g_door.frozenControllers, [manager](const ControllerSaved& c) {
					return c.ctrl.get() == manager;
				});
			}
			for (auto& c : g_door.frozenControllers) c.ctrl->flags.reset(RE::NiTimeController::Flag::kActive);
			if ((cfg.verboseLog || cfg.traceInnDoor) && (g_door.sourceDoorID == PreviewPhysics::WhiterunTest::front ||
			    g_door.sourceDoorID == PreviewPhysics::Inn::exitDoor)) {
				logger::info("[InnSequence] begin door={:08X} peer={:08X} base={:08X} keep={} managers={} writers={} frozen={}",
					g_door.sourceDoorID, g_door.linkedDoorID, base, keep, managers, writers, g_door.frozenControllers.size());
			}
			if (cfg.verboseLog) {
				logger::info("[DoorGeo] Froze {} controller(s) on door 0x{:08X} (managers={} transform={} other={})",
					g_door.frozenControllers.size(), g_door.sourceDoorID, managers - unsigned(keep), transforms, others);
			}
		}

		void ReassertFrozenControllers()
		{
			for (auto& c : g_door.frozenControllers) {
				if (c.ctrl && c.ctrl->flags.any(RE::NiTimeController::Flag::kActive)) {
					c.ctrl->flags.reset(RE::NiTimeController::Flag::kActive);
				}
			}
		}

		void RestoreFrozenControllers()
		{
			for (auto& c : g_door.frozenControllers) {
				if (c.ctrl) {
					c.ctrl->flags = c.savedFlags;
				}
			}
			g_door.frozenControllers.clear();
		}

		void PlayDoorSound(RE::TESObjectREFR* a_door, bool a_open)
		{
			if (!a_door) {
				return;
			}
			auto* base = a_door->GetBaseObject();
			auto* doorBase = base ? base->As<RE::TESObjectDOOR>() : nullptr;
			auto* sound = doorBase ? (a_open ? doorBase->openSound : doorBase->closeSound) : nullptr;
			auto* mgr = RE::BSAudioManager::GetSingleton();
			if (!sound || !mgr) {
				return;
			}
			RE::BSSoundHandle handle{};
			if (mgr->BuildSoundDataFromDescriptor(handle, sound, 0x1A)) {
				handle.SetPosition(a_door->GetPosition());
				handle.Play();
			}
		}

		// F10: the pose a leaf interpolates towards. `restLocal` is the door exactly as we found it, so the
		// animation never pops, and `openLocal` is either the vanilla end pose or the computed hinge swing.
		[[nodiscard]] RE::NiTransform InterpolatedLocal(const LeafTrack& a_tr, float a_s) noexcept
		{
			RE::NiTransform out = a_tr.restLocal;
			out.translate = a_tr.restLocal.translate + (a_tr.openLocal.translate - a_tr.restLocal.translate) * a_s;
			out.rotate = QuatToMatrix(Slerp(MatrixToQuat(a_tr.restLocal.rotate), a_tr.openQuat, a_s));
			out.scale = a_tr.restLocal.scale + (a_tr.openLocal.scale - a_tr.restLocal.scale) * a_s;
			return out;
		}

		// F10 diagnostic: proves whether anything outside DoorGeometry writes the leaf transform back.
		void DetectExternalOverwrite()
		{
			if (g_door.diagOverwrites >= 3) {
				return;
			}
			for (std::size_t i = 0; i < g_door.tracks.size(); ++i) {
				const auto& tr = g_door.tracks[i];
				if (!tr.target) {
					continue;
				}
				const auto expected = InterpolatedLocal(tr, g_door.lastS);
				float      rotDiff = 0.0f;
				for (int r = 0; r < 3; ++r) {
					for (int c = 0; c < 3; ++c) {
						rotDiff = std::max(rotDiff, std::fabs(tr.target->local.rotate.entry[r][c] - expected.rotate.entry[r][c]));
					}
				}
				const float posDiff = (tr.target->local.translate - expected.translate).Length();
				if (rotDiff > 1e-3f || posDiff > 0.05f) {
					++g_door.diagOverwrites;
					logger::warn("[DoorGeo] leaf[{}] pose was overwritten externally (rotDiff={:.4f} posDiff={:.2f} phase={})",
						i, rotDiff, posDiff, static_cast<int>(g_door.phase));
				}
			}
		}

		// Sample only at opening boundaries. App cull flags alone cannot prove a draw.
		void LogSourceLeaf(const char* a_phase)
		{
			if (!Config::Get().verboseLog || g_door.tracks.size() != 1 || !g_door.tracks.front().forcedSwing) {
				return;
			}
			const auto& tr = g_door.tracks.front();
			auto* leaf = tr.target;
			std::uint32_t shapes = 0, hidden = 0, exempt = 0;
			WalkSubtree(leaf, [&](RE::NiAVObject* obj) {
				if (obj->AsGeometry() && !IsDoorToBlack(obj)) {
					++shapes;
					hidden += obj->GetAppCulled() ? 1u : 0u;
					exempt += g_door.exemptLeafSubtree.contains(obj) ? 1u : 0u;
				}
			});
			bool parentHidden = false;
			for (auto* node = leaf->parent; node; node = node->parent) {
				if (node->GetAppCulled()) {
					parentHidden = true;
					break;
				}
			}
			const auto& pin = leaf->world.translate;
			logger::info("[DoorLeaf] door={:08X} phase={} pin=({:.1f},{:.1f},{:.1f}) localDrift={:.3f} "
				"culled={} parentCulled={} shapes={} hidden={} exempt={}",
				g_door.sourceDoorID, a_phase, pin.x, pin.y, pin.z, (leaf->local.translate - tr.restLocal.translate).Length(),
				leaf->GetAppCulled(), parentHidden, shapes, hidden, exempt);
		}

		void ApplyLeafFraction(float a_t)
		{
			// Smooth cubic ease
			const float u = std::clamp(a_t, 0.0f, 1.0f);
			const float s = u * u * (3.0f - 2.0f * u);
			g_door.lastS = s;
			for (auto& tr : g_door.tracks) {
				if (!tr.target) {
					continue;
				}
				tr.target->local = InterpolatedLocal(tr, s);
				RE::NiUpdateData upd{};
				tr.target->Update(upd);
			}
		}

		void DisableSubtreeCollision(RE::NiAVObject* a_root, RE::bhkWorld* a_world, bool a_linkedSide = false)
		{
			WalkSubtree(a_root, [&](RE::NiAVObject* a_obj) {
				auto* coll = a_obj->collisionObject.get();
				if (!coll) {
					return;
				}
				auto* bhk = netimmerse_cast<RE::bhkNiCollisionObject*>(coll);
				if (!bhk) {
					return;
				}
				CollisionSaved saved{};
				saved.collObj.reset(bhk);
				saved.wasActive = bhk->flags.any(RE::bhkNiCollisionObject::Flag::kActive);
				saved.linkedSide = a_linkedSide;
				bhk->flags.reset(RE::bhkNiCollisionObject::Flag::kActive);
				if (bhk->body && a_world) {
					saved.body = bhk->body;
					saved.world = a_world;
					if (auto* hkp = bhk->body->referencedObject.get(); hkp) {
						auto* wo = static_cast<RE::hkpWorldObject*>(hkp);
						if (wo->world != nullptr) {
							bhk->body->RemoveFromCurrentWorld();
							saved.removedFromWorld = true;
						}
					}
				}
				g_door.collisions.push_back(std::move(saved));
			});
		}

		void HideLinkedDoor(RE::TESObjectREFR* a_linkedDoor)
		{
			auto* linked3D = a_linkedDoor ? a_linkedDoor->Get3D(false) : nullptr;
			if (!linked3D) {
				return;
			}
			auto* linkedWorld = AttachedWorldOfDoor(a_linkedDoor->GetFormID());
			std::vector<LeafTrack> linkedTracks;
			if (CollectLeafTracks(linked3D, linkedTracks)) {
				for (const auto& tr : linkedTracks) {
					if (tr.target) {
						g_door.culledObjects.push_back({ RE::NiPointer<RE::NiAVObject>(tr.target), tr.target->GetAppCulled(), true });
						tr.target->SetAppCulled(true);
						if (linkedWorld) {
							DisableSubtreeCollision(tr.target, linkedWorld, true);
						}
					}
				}
			}
			WalkSubtree(linked3D, [&](RE::NiAVObject* a_obj) {
				if (IsDoorToBlack(a_obj)) {
					const bool dup = std::ranges::any_of(g_door.culledObjects, [&](const CulledSaved& a_s) {
						return a_s.linkedSide && a_s.obj.get() == a_obj;
					});
					if (!dup) {
						g_door.culledObjects.push_back({ RE::NiPointer<RE::NiAVObject>(a_obj), a_obj->GetAppCulled(), true });
					}
					a_obj->SetAppCulled(true);
				}
			});
			// If linked door NIF stored collision at root rather than under leaf nodes, disable it too
			if (linkedTracks.empty() || !linkedWorld) {
				return;
			}
			const auto beforeCount = g_door.collisions.size();
			bool       hadLeafColl = false;
			for (const auto& tr : linkedTracks) {
				WalkSubtree(tr.target, [&](RE::NiAVObject* a_o) {
					if (a_o->collisionObject) {
						hadLeafColl = true;
					}
				});
			}
			if (!hadLeafColl && beforeCount == g_door.collisions.size()) {
				DisableSubtreeCollision(linked3D, linkedWorld, true);
			}
		}

		// F10: how much of the doorway's horizontal passage a leaf still blocks after a candidate swing.
		// Returns 0 when the leaf no longer crosses the doorway slab, ~0 when it is parked on the hinge
		// edge, and grows when the leaf ends up in the middle of the opening.
		[[nodiscard]] float DoorwayBlockFraction(const std::vector<RE::NiPoint3>& a_pts, const RE::NiPoint3& a_pivot,
			float a_angle, const DoorwayAperture& a_ap) noexcept
		{
			const float c = std::cos(a_angle);
			const float s = std::sin(a_angle);
			float       minR = std::numeric_limits<float>::max();
			float       maxR = -std::numeric_limits<float>::max();
			float       minD = std::numeric_limits<float>::max();
			float       maxD = -std::numeric_limits<float>::max();
			for (const auto& p : a_pts) {
				const float        rx = p.x - a_pivot.x;
				const float        ry = p.y - a_pivot.y;
				const RE::NiPoint3 q{ a_pivot.x + c * rx - s * ry, a_pivot.y + s * rx + c * ry, p.z };
				const auto         d = q - a_ap.center;
				const float        r = Dot3(d, a_ap.right);
				const float        dd = Dot3(d, a_ap.inward);
				minR = std::min(minR, r);
				maxR = std::max(maxR, r);
				minD = std::min(minD, dd);
				maxD = std::max(maxD, dd);
			}
			if (maxD < -a_ap.halfDepth || minD > a_ap.halfDepth) {
				return 0.0f;
			}
			const float lo = std::max(minR, -a_ap.halfWidth);
			const float hi = std::min(maxR, a_ap.halfWidth);
			if (hi <= lo) {
				return 0.0f;
			}
			const float gapLeft = lo + a_ap.halfWidth;
			const float gapRight = a_ap.halfWidth - hi;
			const float freeSpan = std::max(gapLeft, gapRight);
			return std::clamp(1.0f - freeSpan / std::max(1.0f, 2.0f * a_ap.halfWidth), 0.0f, 1.0f);
		}

		// F10: the vanilla "Open" sequence of many Skyrim doors only cracks the leaf open (the player never
		// sees it because vanilla fades to black). Since the live doorway has to stay open, we keep the
		// vanilla pose when it already swings wide and otherwise compute a full hinge swing in world space,
		// choosing the hinge edge and rotation direction by measuring what actually clears the doorway.
		void BuildOpenPoses(std::vector<LeafTrack>& a_tracks, const DoorwayAperture& a_ap, RE::FormID a_sourceID)
		{
			const float targetDeg = Config::Get().doorOpenAngleDeg;
			const float keepDeg = Config::Get().doorVanillaKeepDeg;
			const float targetRad = targetDeg * 3.14159265f / 180.0f;

			for (std::size_t i = 0; i < a_tracks.size(); ++i) {
				auto& tr = a_tracks[i];
				if (!tr.target) {
					continue;
				}

				RE::NiTransform vanilla = tr.restLocal;
				if (tr.hasTranslate) {
					vanilla.translate = tr.endPose.translate;
				}
				if (tr.hasRotate) {
					vanilla.rotate = QuatToMatrix(tr.endPose.rotate);
				}
				if (tr.hasScale) {
					vanilla.scale = tr.endPose.scale;
				}

				float        vanillaDeg = 0.0f;
				RE::NiPoint3 vanillaAxis{ 0.0f, 0.0f, 1.0f };
				if (tr.hasRotate) {
					const auto q0 = MatrixToQuat(tr.restLocal.rotate);
					auto       d = QuatMul(tr.endPose.rotate, QuatConj(q0));
					if (d.w < 0.0f) {
						d.w = -d.w;
						d.x = -d.x;
						d.y = -d.y;
						d.z = -d.z;
					}
					const float sinHalf = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
					vanillaDeg = 2.0f * std::atan2(sinHalf, d.w) * 180.0f / 3.14159265f;
					if (sinHalf > 1e-5f) {
						vanillaAxis = { d.x / sinHalf, d.y / sinHalf, d.z / sinHalf };
					}
				}
				tr.vanillaOpenDeg = vanillaDeg;

				const char* leafName = tr.target->name.c_str() ? tr.target->name.c_str() : "<unnamed>";
				if (vanillaDeg >= keepDeg || targetDeg <= 0.0f) {
					tr.openLocal = vanilla;
					tr.openQuat = MatrixToQuat(vanilla.rotate);
					tr.forcedSwing = false;
					if (Config::Get().verboseLog) {
						logger::info("[DoorGeo] leaf[{}] '{}' vanilla open = {:.1f} deg (axis {:.2f},{:.2f},{:.2f}) -> keep vanilla pose",
							i, leafName, vanillaDeg, vanillaAxis.x, vanillaAxis.y, vanillaAxis.z);
					}
					continue;
				}

				std::vector<RE::NiPoint3> pts;
				AccumulateGeometryPoints(tr.target, nullptr, true, pts);
				if (pts.size() < 3) {
					tr.openLocal = vanilla;
					tr.openQuat = MatrixToQuat(vanilla.rotate);
					tr.forcedSwing = false;
					logger::warn("[DoorGeo] leaf[{}] '{}' has no usable geometry for a hinge swing; keeping vanilla {:.1f} deg",
						i, leafName, vanillaDeg);
					continue;
				}

				float        minR = std::numeric_limits<float>::max();
				float        maxR = -std::numeric_limits<float>::max();
				float        minD = std::numeric_limits<float>::max();
				float        maxD = -std::numeric_limits<float>::max();
				float        minZ = std::numeric_limits<float>::max();
				float        maxZ = -std::numeric_limits<float>::max();
				RE::NiPoint3 centroid{};
				for (const auto& p : pts) {
					const auto  d = p - a_ap.center;
					const float r = Dot3(d, a_ap.right);
					const float dd = Dot3(d, a_ap.inward);
					const float z = Dot3(d, a_ap.up);
					minR = std::min(minR, r);
					maxR = std::max(maxR, r);
					minD = std::min(minD, dd);
					maxD = std::max(maxD, dd);
					minZ = std::min(minZ, z);
					maxZ = std::max(maxZ, z);
					centroid += p;
				}
				centroid = centroid / static_cast<float>(pts.size());
				const float midD = 0.5f * (minD + maxD);
				const float midZ = 0.5f * (minZ + maxZ);

				RE::NiTransform pw{};
				pw.scale = 1.0f;
				pw.rotate = MakeZRotation(0.0f);
				if (tr.target->parent) {
					pw = tr.target->parent->world;
				}
				const RE::NiTransform w = tr.target->world;

				// end * inverse(rest) is in parent space. Require a closed start key and
				// project the axis to world Z before scoring the world-space swings.
				const auto startDelta = QuatMul(tr.startPose.rotate, QuatConj(MatrixToQuat(tr.restLocal.rotate)));
				const bool fixedOrigin = tr.hasRotate && std::fabs(startDelta.w) >= 0.99996f &&
					(tr.startPose.translate - tr.restLocal.translate).Length() <= 0.05f &&
					(tr.endPose.translate - tr.restLocal.translate).Length() <= 0.05f &&
					std::fabs(tr.startPose.scale - tr.restLocal.scale) <= 1e-4f &&
					std::fabs(tr.endPose.scale - tr.restLocal.scale) <= 1e-4f;
				const auto offset = w.translate - a_ap.center;
				const DoorSwing::Hinge hinge{ a_tracks.size(), vanillaDeg, MulPoint(pw.rotate, vanillaAxis).z,
					Dot3(offset, a_ap.right), Dot3(offset, a_ap.inward), minR, maxR, minD, maxD, fixedOrigin };
				const int direction = hinge.Direction();
				using DoorSwing::Pivot;
				const std::array pivots{
					w.translate,
					a_ap.center + a_ap.right * maxR + a_ap.inward * midD + a_ap.up * midZ,
					a_ap.center + a_ap.right * minR + a_ap.inward * midD + a_ap.up * midZ
				};

				DoorSwing::Candidate best{};
				bool found = false;
				for (const auto id : { Pivot::Node, Pivot::Right, Pivot::Left }) {
					const auto& pivot = pivots[static_cast<std::size_t>(id)];
					for (const float angle : { targetRad, -targetRad }) {
						const float c = std::cos(angle);
						const float s = std::sin(angle);
						const auto  rel = centroid - pivot;
						const RE::NiPoint3 moved{ pivot.x + c * rel.x - s * rel.y, pivot.y + s * rel.x + c * rel.y, centroid.z };
						const float gain = Dot3(moved - centroid, a_ap.inward);
						const float block = DoorwayBlockFraction(pts, pivot, angle, a_ap);
						const DoorSwing::Candidate candidate{ id, angle, gain, block };
						if (!found || candidate.Beats(best, direction)) {
							found = true;
							best = candidate;
						}
					}
				}

				const auto& bestPivot = pivots[static_cast<std::size_t>(best.pivot)];
				const float bestAngle = best.angle;
				RE::NiTransform nw{};
				nw.scale = w.scale;
				nw.rotate = MulMat3(MakeZRotation(bestAngle), w.rotate);
				const auto  trel = w.translate - bestPivot;
				const float tc = std::cos(bestAngle);
				const float ts = std::sin(bestAngle);
				nw.translate = { bestPivot.x + tc * trel.x - ts * trel.y, bestPivot.y + ts * trel.x + tc * trel.y, w.translate.z };

				const auto  rt = Transpose3(pw.rotate);
				const float ps = std::fabs(pw.scale) > 1e-6f ? pw.scale : 1.0f;
				RE::NiTransform nl{};
				nl.rotate = MulMat3(rt, nw.rotate);
				nl.translate = MulPoint(rt, nw.translate - pw.translate) / ps;
				nl.scale = nw.scale / ps;
				if (best.Authored(direction)) {
					// Keep the native pin fixed through interpolation, even far from world zero.
					nl.translate = tr.restLocal.translate;
					nl.scale = tr.restLocal.scale;
				}

				tr.openLocal = nl;
				tr.openQuat = MatrixToQuat(nl.rotate);
				tr.forcedSwing = true;
				if (Config::Get().verboseLog) {
					logger::info("[DoorSwing] door={:08X} leaf={} '{}' native={:.1f} axisZ={:.3f} fixed={} pinR={:.1f} "
						"policy={} angle={:.1f} pivot=({:.1f},{:.1f},{:.1f}) gain={:.1f} block={:.2f}",
						a_sourceID, i, leafName, vanillaDeg, hinge.worldAxisZ, fixedOrigin, hinge.pinR,
						best.Authored(direction) ? "native-pin" : "clearance", bestAngle * 180.0f / 3.14159265f,
						bestPivot.x, bestPivot.y, bestPivot.z, best.gain, best.block);
				}
			}
		}
	}

	bool LiesFlat(RE::TESObjectREFR* a_door)
	{
		auto* root = a_door ? a_door->Get3D(false) : nullptr;
		if (!root) {
			return false;
		}
		std::vector<RE::NiPoint3> pts;
		AccumulateGeometryPoints(root, nullptr, true, pts);
		if (pts.size() < 3) {
			return false;
		}
		float minX = pts[0].x, maxX = pts[0].x;
		float minY = pts[0].y, maxY = pts[0].y;
		float minZ = pts[0].z, maxZ = pts[0].z;
		for (const auto& p : pts) {
			minX = std::min(minX, p.x); maxX = std::max(maxX, p.x);
			minY = std::min(minY, p.y); maxY = std::max(maxY, p.y);
			minZ = std::min(minZ, p.z); maxZ = std::max(maxZ, p.z);
		}
		const float sx = maxX - minX;
		const float sy = maxY - minY;
		const float sz = maxZ - minZ;
		const float horizMax = std::max(sx, sy);
		const float horizMin = std::min(sx, sy);
		return sz < 0.55f * horizMin || sz < 0.45f * horizMax;
	}

	bool CanAnimateOpen(RE::TESObjectREFR* a_door)
	{
		if (!a_door || LiesFlat(a_door)) {
			return false;
		}
		auto* root = a_door->Get3D(false);
		if (!root) {
			return false;
		}
		std::vector<LeafTrack> tracks;
		return CollectLeafTracks(root, tracks);
	}

	DoorPairMapping ComputeMapping(RE::TESObjectREFR* a_sourceDoor, RE::TESObjectREFR* a_linkedDoor)
	{
		DoorPairMapping m{};
		if (!a_sourceDoor || !a_linkedDoor) {
			return m;
		}
		const auto& cfg = Config::Get();
		const bool trace = cfg.traceFrameClip;
		const bool trial = cfg.riverwoodFrame && REL::Module::get().version() == REL::Version{ 1, 5, 97, 0 } &&
		                   FrameClip::Trader(a_sourceDoor->GetFormID(), a_linkedDoor->GetFormID());
		DoorwayAperture frameSrc{}, frameDst{};
		auto apSrc = ComputeAperture(a_sourceDoor, a_linkedDoor, (trace || trial) ? &frameSrc : nullptr);
		if (!apSrc.valid) {
			return m;
		}

		// Notice for destination door B, inward into destination cell is +HorizontalForwardFromTeleport(B, A),
		// Wait: HorizontalForwardFromTeleport(A, B) returns direction FROM A's arrival-side INTO doorway A (towards B).
		// On B's side, B->A's ExtraTeleport points INTO destCell from B! Let's compute outward->inward carefully:
		RE::NiPoint3 destInward{};
		if (auto* tp = a_sourceDoor->extraList.GetByType<RE::ExtraTeleport>(); tp && tp->teleportData) {
			destInward = tp->teleportData->position - a_linkedDoor->GetPosition();
			destInward.z = 0.0f;
			if (destInward.Unitize() < 1e-3f) {
				const float lyaw = a_linkedDoor->GetAngleZ();
				destInward = { std::sin(lyaw), std::cos(lyaw), 0.0f };
			}
		} else {
			const float lyaw = a_linkedDoor->GetAngleZ();
			destInward = { std::sin(lyaw), std::cos(lyaw), 0.0f };
		}

		DoorwayAperture apDst{};
		if (auto* linked3D = a_linkedDoor->Get3D(false)) {
			std::vector<RE::NiPoint3> pts;
			const bool raw = CollectAperturePoints(linked3D, pts);
			FillAperture(linked3D, pts, destInward, a_linkedDoor, apDst);
			if (trace || trial) frameDst = ObserveFrame(linked3D, pts, apDst, raw);
		}
		if (!apDst.valid) {
			apDst.center = a_linkedDoor->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, apSrc.halfHeight };
			apDst.inward = destInward;
			apDst.right = { destInward.y, -destInward.x, 0.0f };
		}

		m.sourceDoorID = a_sourceDoor->GetFormID();
		m.linkedDoorID = a_linkedDoor->GetFormID();
		if (trace || trial) {
			const auto markerValid = [](RE::TESObjectREFR* from, RE::TESObjectREFR* to) {
				auto* tp = from->extraList.GetByType<RE::ExtraTeleport>();
				if (!tp || !tp->teleportData || tp->teleportData->linkedDoor.get().get() != to) return false;
				const auto delta = tp->teleportData->position - to->GetPosition();
				const float d2 = delta.x * delta.x + delta.y * delta.y;
				return std::isfinite(d2) && d2 >= 1.f;
			};
			const bool markers = markerValid(a_sourceDoor, a_linkedDoor) && markerValid(a_linkedDoor, a_sourceDoor);
			const bool paired = markers && frameSrc.valid && frameDst.valid && RemoteCellLite::HeldCityGate().sourceDoor == 0;
			const auto fits = [](const DoorwayAperture& old, const DoorwayAperture& face) {
				const auto off = face.center - old.center;
				return FrameClip::TraderFace(face.halfWidth, face.halfDepth, std::hypot(off.x, off.y),
					old.inward.x * face.inward.x + old.inward.y * face.inward.y);
			};
			const bool applied = trial && paired && fits(apSrc, frameSrc) && fits(apDst, frameDst);
			const auto yaw = [](const DoorwayAperture& src, const DoorwayAperture& dst) {
				return std::atan2(dst.inward.x, dst.inward.y) - std::atan2(src.inward.x, src.inward.y);
			};
			const auto degrees = [](float a) { return std::remainder(a * (180.f / 3.14159265f), 360.f); };
			const float markerYaw = yaw(apSrc, apDst);
			const float frameYaw = paired ? yaw(frameSrc, frameDst) : markerYaw;
			if (trace) {
				const auto report = [](RE::FormID id, const DoorwayAperture& live, const DoorwayAperture& frame) {
					logger::info("[FrameAxis] id={:08X} valid={} marker=({:.4f},{:.4f}) halfWD=({:.2f},{:.2f}) "
						"normal=({:.4f},{:.4f}) frameWD=({:.2f},{:.2f}) shiftXY=({:.2f},{:.2f})",
						id, frame.valid, live.inward.x, live.inward.y, live.halfWidth, live.halfDepth,
						frame.valid ? frame.inward.x : 0.f, frame.valid ? frame.inward.y : 0.f,
						frame.valid ? frame.halfWidth : 0.f, frame.valid ? frame.halfDepth : 0.f,
						frame.valid ? frame.center.x - live.center.x : 0.f, frame.valid ? frame.center.y - live.center.y : 0.f);
				};
				report(m.sourceDoorID, apSrc, frameSrc);
				report(m.linkedDoorID, apDst, frameDst);
			}
			// Commit both ends together before deriving the crossing, clip and
			// inverse preview. The comparison always describes the OTHER path.
			if (applied) {
				std::swap(apSrc, frameSrc);
				std::swap(apDst, frameDst);
			}
			const float live = applied ? frameYaw : markerYaw;
			const float alternative = applied ? markerYaw : frameYaw;
			if (trace) {
				auto& probe = m.probe;
				probe.door = m.sourceDoorID;
				probe.paired = paired;
				if (paired) {
					probe.normal = { frameSrc.inward.x, frameSrc.inward.y };
					probe.center = { frameSrc.center.x, frameSrc.center.y };
					probe.oldCenter = { apSrc.center.x, apSrc.center.y };
					probe.halfWidth = frameSrc.halfWidth;
					probe.SetDelta(live, alternative, { apDst.center.x - frameDst.center.x, apDst.center.y - frameDst.center.y });
				}
			}
			if (trace || cfg.verboseLog) {
				logger::info("[FramePair] door={:08X} linked={:08X} markers={} paired={} liveDeg={:.3f} proposedDeg={:.3f} "
					"diffDeg={:.3f} applied={} markerDeg={:.3f} frameDeg={:.3f}",
					m.sourceDoorID, m.linkedDoorID, markers, paired, degrees(live), degrees(alternative),
					degrees(alternative - live), applied, degrees(markerYaw), degrees(frameYaw));
			}
		}

		// Rotate in horizontal XY so that src inward maps onto dest inward!
		// Skyrim yaw is clockwise from +Y: forward = (sin(yaw), cos(yaw), 0), angle = atan2(x, y)
		const float yawSrc = std::atan2(apSrc.inward.x, apSrc.inward.y);
		const float yawDst = std::atan2(apDst.inward.x, apDst.inward.y);
		const float yawDelta = yawDst - yawSrc;

		// Counter-clockwise math angle for MakeZRotation is -yawDelta because Skyrim yaw rotates CW around +Z
		// Wait: check NiMatrix3 * v: (c*x - s*y, s*x + c*y) is CCW by alpha.
		// Converting (sin(a), cos(a)) -> (sin(b), cos(b)):
		// x' = cos(-(b-a))*sin(a) - sin(-(b-a))*cos(a) = sin(a - (-(b-a))) = sin(b)! Verified!
		RE::NiTransform toLinked{};
		toLinked.scale = 1.0f;
		toLinked.rotate = MakeZRotation(-yawDelta);
		toLinked.translate = apDst.center - (toLinked.rotate * apSrc.center);

		m.aperture = apSrc;
		m.linkedCenter = apDst.center;
		m.linkedInward = apDst.inward;
		m.yawDelta = yawDelta;
		m.toLinked = toLinked;
		m.previewToSource = toLinked.Invert();
		if (cfg.allowCityGates && cfg.whiterunGateGroundAlign &&
		    CityGate::WhiterunMainGate(RemoteCellLite::HeldCityGate(), m.sourceDoorID, m.linkedDoorID)) {
			// XTEL on each door describes the landing on the OTHER side.
			const auto landing = [](RE::TESObjectREFR* from, RE::TESObjectREFR* to, const DoorwayAperture& ap) {
				auto* tp = from->extraList.GetByType<RE::ExtraTeleport>();
				if (!tp || !tp->teleportData || tp->teleportData->linkedDoor.get().get() != to)
					return CityGate::Landing{};
				const auto& pos = tp->teleportData->position;
				const auto d = pos - ap.center;
				return CityGate::Landing{ pos.z, ap.center.z - ap.halfHeight, d.x * d.x + d.y * d.y,
					ap.valid && ap.source == ApertureSource::kVertices };
			};
			const auto host = landing(a_linkedDoor, a_sourceDoor, apSrc);
			const auto remote = landing(a_sourceDoor, a_linkedDoor, apDst);
			auto& z = m.previewToSource.translate.z;
			const float original = z;
			const bool applied = CityGate::AlignPreviewZ(host, remote, z);
			if (Config::Get().verboseLog) {
				logger::info("[GateGround] preview door={:08X} linked={:08X} applied={} hostZ={:.2f} remoteZ={:.2f} "
					"hostSill={:.2f} remoteSill={:.2f} centerZ={:.2f} previewZ={:.2f} correction={:.2f} travelZ={:.2f}",
					m.sourceDoorID, m.linkedDoorID, applied, host.z, remote.z, host.sillZ, remote.sillZ,
					original, z, z - original, m.toLinked.translate.z);
			}
		}
		m.valid = true;
		return m;
	}

	bool BeginOpen(RE::TESObjectREFR* a_sourceDoor, RE::TESObjectREFR* a_linkedDoor, float a_durationSec)
	{
		RestorePristine();
		if (!a_sourceDoor || !a_linkedDoor) {
			return false;
		}
		auto* root = a_sourceDoor->Get3D(false);
		if (!root || LiesFlat(a_sourceDoor)) {
			return false;
		}

		const auto mapping = ComputeMapping(a_sourceDoor, a_linkedDoor);
		if (!mapping.valid) {
			return false;
		}

		std::vector<LeafTrack> tracks;
		if (!CollectLeafTracks(root, tracks)) {
			return false;
		}
		// F10: decide the open pose per leaf (vanilla end pose, or a computed full hinge swing).
		BuildOpenPoses(tracks, mapping.aperture, a_sourceDoor->GetFormID());

		g_door.sourceDoorID = a_sourceDoor->GetFormID();
		g_door.linkedDoorID = a_linkedDoor->GetFormID();
		g_door.mapping = mapping;
		g_door.tracks = std::move(tracks);
		g_door.durationSec = std::max(0.05f, a_durationSec);
		g_door.fraction = 0.0f;
		g_door.phase = SessionState::Phase::kOpening;

		// Record and disable leaf collisions + enable kTwoSided on leaf shaders + record exempt leaf nodes
		auto* hostWorld = AttachedWorldOfDoor(g_door.sourceDoorID);
		for (const auto& tr : g_door.tracks) {
			if (!tr.target) {
				continue;
			}
			DisableSubtreeCollision(tr.target, hostWorld);
			WalkSubtree(tr.target, [&](RE::NiAVObject* a_obj) {
				g_door.exemptLeafSubtree.insert(a_obj);
				if (auto* geo = a_obj->AsGeometry()) {
					if (auto* prop = geo->GetGeometryRuntimeData().properties[RE::BSGeometry::States::kEffect].get()) {
						if (auto* shaderProp = netimmerse_cast<RE::BSShaderProperty*>(prop)) {
							const bool wasTwo = shaderProp->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided);
							g_door.shaderFlags.push_back({ RE::NiPointer<RE::BSShaderProperty>(shaderProp), wasTwo });
							if (!wasTwo) {
								shaderProp->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kTwoSided, true);
							}
						}
					}
				}
			});
		}

		// If leaf targets have no per-leaf Havok collision (rare NIFs put a single rigid body on root),
		// fall back to disabling root collision while open so the player can physically pass through.
		if (g_door.collisions.empty()) {
			DisableSubtreeCollision(root, hostWorld);
		}
		// Hide DoorToBlack* inside source door & linked door leaves/black backing.
		WalkSubtree(root, [&](RE::NiAVObject* a_obj) {
			if (IsDoorToBlack(a_obj)) {
				g_door.culledObjects.push_back({ RE::NiPointer<RE::NiAVObject>(a_obj), a_obj->GetAppCulled() });
				a_obj->SetAppCulled(true);
			}
		});
		HideLinkedDoor(a_linkedDoor);

		// Must precede the first ApplyLeafFraction(): NiAVObject::Update() runs UpdateControllers(),
		// which would immediately write the engine's closed pose back over our leaf transforms.
		auto* sourceBase = a_sourceDoor->GetBaseObject();
		FreezeDoorControllers(root, sourceBase ? sourceBase->GetFormID() : 0);

		PlayDoorSound(a_sourceDoor, true);
		ApplyLeafFraction(0.0f);
		LogSourceLeaf("start");
		if (Config::Get().verboseLog) {
			std::uint32_t forced = 0;
			for (const auto& tr : g_door.tracks) {
				forced += tr.forcedSwing ? 1u : 0u;
			}
			logger::info("[DoorGeo] Open begun door=0x{:08X} leaves={} forcedSwing={} culled={} collDisabled={} frozenCtrl={} center=({:.1f},{:.1f},{:.1f}) half=({:.1f},{:.1f},{:.1f}) src={}",
				g_door.sourceDoorID, g_door.tracks.size(), forced, g_door.culledObjects.size(), g_door.collisions.size(),
				g_door.frozenControllers.size(),
				mapping.aperture.center.x, mapping.aperture.center.y, mapping.aperture.center.z,
				mapping.aperture.halfWidth, mapping.aperture.halfHeight, mapping.aperture.halfDepth,
				static_cast<int>(mapping.aperture.source));
		}
		return true;
	}

	void BeginClose(float a_durationSec)
	{
		if (g_door.phase == SessionState::Phase::kClosed || g_door.phase == SessionState::Phase::kClosing) {
			return;
		}
		g_door.durationSec = std::max(0.05f, a_durationSec);
		g_door.phase = SessionState::Phase::kClosing;
		if (auto* door = RE::TESForm::LookupByID<RE::TESObjectREFR>(g_door.sourceDoorID)) {
			PlayDoorSound(door, false);
		}
		if (Config::Get().verboseLog) {
			logger::info("[DoorGeo] Close begun door=0x{:08X}", g_door.sourceDoorID);
		}
	}

	bool Tick(float a_dtSec)
	{
		if (g_door.phase == SessionState::Phase::kClosed) {
			return false;
		}
		if (a_dtSec < 0.0f) {
			a_dtSec = 0.0f;
		}
		DetectExternalOverwrite();
		const float step = a_dtSec / std::max(0.05f, g_door.durationSec);
		if (g_door.phase == SessionState::Phase::kOpening) {
			g_door.fraction = std::min(1.0f, g_door.fraction + step);
			ReassertFrozenControllers();
			ApplyLeafFraction(g_door.fraction);
			if (g_door.fraction >= 1.0f) {
				g_door.phase = SessionState::Phase::kOpen;
				LogSourceLeaf("open");
			}
			return true;
		}
		if (g_door.phase == SessionState::Phase::kClosing) {
			g_door.fraction = std::max(0.0f, g_door.fraction - step);
			ReassertFrozenControllers();
			ApplyLeafFraction(g_door.fraction);
			if (g_door.fraction <= 0.0f) {
				RestorePristine();
				return false;
			}
			return true;
		}
		// kOpen: keep the freeze asserted (a script-driven SetOpenState could re-arm a controller) and
		// re-apply the fully open pose so the doorway cannot silently drift back to a crack.
		ReassertFrozenControllers();
		ApplyLeafFraction(g_door.fraction);
		return true;
	}

	namespace
	{
		void DeferLinkedOrRestoreSide(bool a_deferLinkedDoor, bool a_restoreSourceVisualsNow)
		{
			RestorePendingLinkedNow("superseded");

			PendingLinkedRestore deferred{};
			const bool           canDefer = a_deferLinkedDoor && g_door.linkedDoorID != 0 && g_door.mapping.valid;

			std::vector<CulledSaved> keptSourceCulled;
			for (auto& c : g_door.culledObjects) {
				if (canDefer && c.linkedSide) {
					deferred.culledObjects.push_back(std::move(c));
				} else if (a_restoreSourceVisualsNow || c.linkedSide) {
					if (c.obj) {
						c.obj->SetAppCulled(c.wasCulled);
						if (!c.wasCulled && c.obj->parent) {
							static REL::Relocation<float*> s_t{ REL::RelocationID(514188, 400333) };
							const float                    raw = s_t.get() ? *s_t.get() : 0.0f;
							const float                    animTime = (std::isfinite(raw) && raw > 0.0f) ? raw : 0.0f;
							RE::NiUpdateData               upd{ animTime, RE::NiUpdateData::Flag::kNone };
							c.obj->Update(upd);
						}
						WalkSubtree(c.obj.get(), [](RE::NiAVObject* a_o) {
							a_o->previousWorld = a_o->world;
						});
					}
				} else {
					keptSourceCulled.push_back(std::move(c));
				}
			}
			g_door.culledObjects = std::move(keptSourceCulled);

			auto* sourceWorld = AttachedWorldOfDoor(g_door.sourceDoorID);
			auto* linkedWorld = AttachedWorldOfDoor(g_door.linkedDoorID);
			for (auto& col : g_door.collisions) {
				if (canDefer && col.linkedSide) {
					deferred.collisions.push_back(std::move(col));
				} else {
					RestoreCollisionEntry(col, col.linkedSide ? linkedWorld : sourceWorld);
				}
			}
			g_door.collisions.clear();
			g_door.exemptLeafSubtree.clear();

			if (canDefer && (!deferred.culledObjects.empty() || !deferred.collisions.empty())) {
				deferred.active = true;
				deferred.linkedDoorID = g_door.linkedDoorID;
				deferred.center = g_door.mapping.linkedCenter;
				deferred.inward = g_door.mapping.linkedInward;
				deferred.halfDepth = g_door.mapping.aperture.halfDepth;
				g_pendingLinked = std::move(deferred);
			}
		}

		void RestoreSourceVisualState()
		{
			const bool sourceAttached = AttachedWorldOfDoor(g_door.sourceDoorID) != nullptr;
			for (auto& tr : g_door.tracks) {
				if (tr.targetKeep) {
					tr.targetKeep->local = tr.restLocal;
					if (sourceAttached) {
						RE::NiUpdateData upd{};
						tr.targetKeep->Update(upd);
					}
					WalkSubtree(tr.targetKeep.get(), [](RE::NiAVObject* a_obj) {
						a_obj->previousWorld = a_obj->world;
					});
				}
			}
			g_door.tracks.clear();

			for (auto& c : g_door.culledObjects) {
				if (c.obj) {
					c.obj->SetAppCulled(c.wasCulled);
				}
			}
			g_door.culledObjects.clear();

			for (auto& sf : g_door.shaderFlags) {
				if (sf.prop && !sf.wasTwoSided) {
					sf.prop->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kTwoSided, false);
				}
			}
			g_door.shaderFlags.clear();

			// Hand the door back to the engine last, after transforms/flags/collision are pristine again.
			RestoreFrozenControllers();
			g_door.cutInFlight = false;
			g_door.phase = SessionState::Phase::kClosed;
			g_door.fraction = 0.0f;
			g_door.lastS = 0.0f;
			g_door.diagOverwrites = 0;
			g_door.sourceDoorID = 0;
			g_door.linkedDoorID = 0;
			g_door.mapping = {};
		}
	}

	void RestorePristine(bool a_deferLinkedDoor)
	{
		DeferLinkedOrRestoreSide(a_deferLinkedDoor, true);
		RestoreSourceVisualState();
	}

	void PrepareForSeamlessCut()
	{
		if (g_door.sourceDoorID == 0 && g_door.tracks.empty()) {
			return;
		}
		DeferLinkedOrRestoreSide(true, false);
		g_door.cutInFlight = true;
	}

	void FinishSeamlessCut()
	{
		if (g_door.cutInFlight || g_door.sourceDoorID != 0 || !g_door.tracks.empty() ||
		    !g_door.culledObjects.empty() || !g_door.frozenControllers.empty()) {
			RestoreSourceVisualState();
		}
		ReassertPendingLinkedHidden();
	}

	void ReassertPendingLinkedHidden()
	{
		if (!g_pendingLinked.active) {
			return;
		}
		std::uint32_t reHidden = 0;
		for (const auto& c : g_pendingLinked.culledObjects) {
			if (c.obj) {
				if (!c.obj->GetAppCulled()) {
					c.obj->SetAppCulled(true);
					++reHidden;
				}
				WalkSubtree(c.obj.get(), [](RE::NiAVObject* a_o) {
					a_o->previousWorld = a_o->world;
				});
			}
		}
		if (reHidden > 0 && Config::Get().verboseLog) {
			logger::info("[DoorGeo] Reasserted SetAppCulled(true) on {} linked door object(s) (door 0x{:08X})",
				reHidden, g_pendingLinked.linkedDoorID);
		}
	}

	void ObserveInnExit(RE::TESObjectREFR* door, const char* event)
	{
		if (!door || door->GetFormID() != PreviewPhysics::Inn::exitDoor || door->IsDeleted()) return;
		auto* root = door->Get3D(false);
		auto* mgr = root ? FindControllerManager(root) : nullptr;
		const auto* opening = mgr ? mgr->GetSequenceByName("Open") : nullptr;
		const auto* closing = mgr ? mgr->GetSequenceByName("Close") : nullptr;
		const auto state = [](const RE::NiControllerSequence* seq) {
			return seq ? static_cast<int>(seq->state.get()) : -1;
		};
		const auto scaled = [](const RE::NiControllerSequence* seq) {
			return seq && std::isfinite(seq->lastScaledTime) && seq->lastScaledTime > kInvalidSentinel ?
				seq->lastScaledTime : std::numeric_limits<float>::quiet_NaN();
		};
		auto* host = AttachedWorldOfDoor(door->GetFormID());
		const auto* expected = host ? host->referencedObject.get() : nullptr;
		unsigned objects{}, active{}, inHost{};
		if (root) WalkSubtree(root, [&](RE::NiAVObject* obj) {
			auto* col = obj->collisionObject.get();
			auto* bhk = col ? netimmerse_cast<RE::bhkNiCollisionObject*>(col) : nullptr;
			if (!bhk) return;
			++objects;
			if (bhk->flags.any(RE::bhkNiCollisionObject::Flag::kActive)) ++active;
			const auto* body = bhk->body ? static_cast<const RE::hkpWorldObject*>(bhk->body->referencedObject.get()) : nullptr;
			if (body && expected && body->world == expected) ++inHost;
		});
		logger::info("[InnSequence] event={} door={:08X} native={} manager={} open={} openTime={} close={} closeTime={} pendingRef={} interaction={} "
		             "model={} hidden={} collision={} objects={} active={} inHost={} deferred={}",
			event, door->GetFormID(), root ? int(RE::BGSOpenCloseForm::GetOpenState(door)) : -1,
			mgr ? int(mgr->flags.any(RE::NiTimeController::Flag::kActive)) : -1,
			state(opening), scaled(opening), state(closing), scaled(closing),
			door->extraList.HasType(RE::ExtraDataType::kOpenCloseActivateRef),
			door->extraList.HasType(RE::ExtraDataType::kInteraction), root != nullptr, root && root->GetAppCulled(),
			door->HasCollision(), objects, active, inHost, g_pendingLinked.linkedDoorID == door->GetFormID());
	}

	void TickPendingLinkedRestore(RE::PlayerCharacter* a_player, float a_dtSec)
	{
		if (!g_pendingLinked.active) {
			return;
		}
		auto* linkedDoor = RE::TESForm::LookupByID<RE::TESObjectREFR>(g_pendingLinked.linkedDoorID);
		auto* linkedCell = linkedDoor ? linkedDoor->GetParentCell() : nullptr;
		auto* playerCell = a_player ? a_player->GetParentCell() : nullptr;
		bool  stillInDest = false;
		if (a_player && linkedDoor && playerCell && playerCell->IsAttached()) {
			if (linkedCell && linkedCell->IsInteriorCell()) {
				stillInDest = (playerCell == linkedCell) && linkedCell->IsAttached();
			} else {
				auto* linkedWS = linkedDoor->GetWorldspace();
				stillInDest = !playerCell->IsInteriorCell() && linkedWS != nullptr && a_player->GetWorldspace() == linkedWS;
			}
		}
		if (!stillInDest) {
			RestorePendingLinkedNow("left_cell");
			return;
		}
		ReassertPendingLinkedHidden();
		if (a_dtSec <= 0.0f) {
			return;
		}
		g_pendingLinked.elapsedSec += a_dtSec;

		const float clearDepth = std::max(32.0f, g_pendingLinked.halfDepth + 16.0f);
		const auto  playerPos = a_player->GetPosition();
		const float pDx = playerPos.x - g_pendingLinked.center.x;
		const float pDy = playerPos.y - g_pendingLinked.center.y;
		const float playerPast = pDx * g_pendingLinked.inward.x + pDy * g_pendingLinked.inward.y;
		const float playerDistSq = pDx * pDx + pDy * pDy;
		const bool  playerClear = (playerPast >= clearDepth) || (playerDistSq >= 220.0f * 220.0f);

		bool camClear = true;
		if (auto* cam = RE::Main::WorldRootCamera()) {
			const auto& camPos = cam->world.translate;
			const float cDx = camPos.x - g_pendingLinked.center.x;
			const float cDy = camPos.y - g_pendingLinked.center.y;
			const float camPast = cDx * g_pendingLinked.inward.x + cDy * g_pendingLinked.inward.y;
			const float camDistSq = cDx * cDx + cDy * cDy;
			camClear = (camPast >= clearDepth) || (playerDistSq >= 220.0f * 220.0f && camDistSq >= 180.0f * 180.0f);
		}

		if (playerClear && camClear) {
			g_pendingLinked.clearHoldSec += a_dtSec;
		} else {
			g_pendingLinked.clearHoldSec = 0.0f;
		}

		constexpr float kMinHoldSec = 0.14f;
		constexpr float kClearDebounceSec = 0.05f;
		constexpr float kMaxHoldSec = 1.50f;
		if ((g_pendingLinked.elapsedSec >= kMinHoldSec && g_pendingLinked.clearHoldSec >= kClearDebounceSec) ||
		    g_pendingLinked.elapsedSec >= kMaxHoldSec) {
			RestorePendingLinkedNow(g_pendingLinked.elapsedSec >= kMaxHoldSec ? "timeout" : "cleared");
		}
	}

	void ClearPendingLinkedRestore()
	{
		RestorePendingLinkedNow("reset");
	}

	bool IsOpenOrOpening() noexcept
	{
		return g_door.phase == SessionState::Phase::kOpening || g_door.phase == SessionState::Phase::kOpen;
	}

	bool IsClosing() noexcept
	{
		return g_door.phase == SessionState::Phase::kClosing;
	}

	bool IsFullyClosed() noexcept
	{
		return g_door.phase == SessionState::Phase::kClosed;
	}

	float Fraction() noexcept
	{
		return g_door.fraction;
	}

	RE::FormID ActiveDoorID() noexcept
	{
		return g_door.sourceDoorID;
	}

	const DoorPairMapping* ActiveMapping() noexcept
	{
		return g_door.mapping.valid ? &g_door.mapping : nullptr;
	}

	bool IsExemptDoorLeaf(const RE::NiAVObject* a_object) noexcept
	{
		if (!a_object || g_door.exemptLeafSubtree.empty()) {
			return false;
		}
		return g_door.exemptLeafSubtree.contains(a_object);
	}

	bool ActiveApertureIsSane() noexcept
	{
		if (!g_door.mapping.valid) {
			return false;
		}
		const auto& ap = g_door.mapping.aperture;
		const float maxHalfWidth = ap.source == ApertureSource::kVertices ?
			CityGate::VertexHalfWidthLimit(RemoteCellLite::HeldCityGate(), g_door.sourceDoorID, kMaxApertureHalfWidth) :
			kMaxApertureHalfWidth;
		return std::isfinite(ap.halfWidth) && std::isfinite(ap.halfHeight) && std::isfinite(ap.halfDepth) &&
		       ap.halfWidth > 0.0f && ap.halfHeight > 0.0f && ap.halfDepth > 0.0f &&
		       ap.halfWidth <= maxHalfWidth && ap.halfHeight <= kMaxApertureHalfHeight &&
		       ap.halfDepth <= kMaxApertureHalfDepth &&
		       std::isfinite(ap.center.x) && std::isfinite(ap.center.y) && std::isfinite(ap.center.z);
	}
}
