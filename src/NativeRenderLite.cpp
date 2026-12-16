#include "NativeRenderLite.h"

#include "Config.h"
#include "DoorGeometry.h"
#include "GatePreview.h"
#include "GateDistance.h"
#include "Hooks.h"
#include "MotionProbe.h"
#include "RemoteCellLite.h"

#include <SKSE/SKSE.h>

#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>

#include "MotionReadback.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace logger = SKSE::log;

Portal::MotionProbe::Source Portal::MotionProbe::RendererSource()
{
	auto* data = RE::BSGraphics::Renderer::GetRendererData();
	if (!data) {
		return {};
	}
	const auto& mv = data->renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];
	return { reinterpret_cast<ID3D11DeviceContext*>(data->context), reinterpret_cast<ID3D11Texture2D*>(mv.texture),
		reinterpret_cast<ID3D11ShaderResourceView*>(mv.SRV), reinterpret_cast<ID3D11RenderTargetView*>(mv.RTV) };
}

namespace Portal::NativeRenderLite
{
	namespace
	{
		// Verified against SkyrimSE.exe 1.5.97 & CommunityShaders.pdb (AE):
		// - RendererShadowState singleton: REL::VariantID(524773, 388819, 0)
		//   +0x038: uint32_t depthStencil (RENDER_TARGETS_DEPTHSTENCIL::kMAIN == 0)
		//   +0x348: const RE::BSGraphics::VertexShader* currentVertexShader
		//   +0x35C: RE::NiPoint3 posAdjust
		//   +0x380 + 0x0B0: float viewProjMat[16]
		// - BSShaderAccumulator::GetCurrentAccumulator: REL::RelocationID(98997, 105651)
		//   +0x148: RE::ShadowSceneNode* activeShadowSceneNode
		constexpr std::uintptr_t kOffDepthStencil = 0x038;
		constexpr std::uintptr_t kOffCurrentVertexShader = 0x348;
		constexpr std::uintptr_t kOffPosAdjust = 0x35C;
		constexpr std::uintptr_t kOffPreviousPosAdjust = 0x368;
		constexpr std::uintptr_t kOffViewProjMat = 0x380 + 0x0B0;
		constexpr std::uintptr_t kOffViewProjMatUnjittered = 0x380 + 0x130;
		constexpr std::uintptr_t kOffPrevViewProjMatUnjittered = 0x380 + 0x170;
		constexpr std::uintptr_t kOffActiveShadowSceneNode = 0x148;

		[[nodiscard]] std::byte* ShadowStateBase() noexcept
		{
			static REL::Relocation<std::byte*> s_state{ REL::VariantID(524773, 388819, 0) };
			return s_state.get();
		}

		[[nodiscard]] std::uint32_t CurrentDepthStencil() noexcept
		{
			auto* base = ShadowStateBase();
			return base ? *reinterpret_cast<const std::uint32_t*>(base + kOffDepthStencil) : 0xFFFFFFFFu;
		}

		[[nodiscard]] const RE::BSGraphics::VertexShader* CurrentVertexShader() noexcept
		{
			auto* base = ShadowStateBase();
			return base ? *reinterpret_cast<const RE::BSGraphics::VertexShader* const*>(base + kOffCurrentVertexShader) : nullptr;
		}

		[[nodiscard]] RE::NiPoint3 CurrentPosAdjust() noexcept
		{
			auto* base = ShadowStateBase();
			return base ? *reinterpret_cast<const RE::NiPoint3*>(base + kOffPosAdjust) : RE::NiPoint3{};
		}

		[[nodiscard]] const float* CurrentViewProjMat() noexcept
		{
			auto* base = ShadowStateBase();
			return base ? reinterpret_cast<const float*>(base + kOffViewProjMat) : nullptr;
		}

		[[nodiscard]] RE::ShadowSceneNode* ActiveShadowSceneNode() noexcept
		{
			static REL::Relocation<void* (*)()> getAccum{ REL::RelocationID(98997, 105651) };
			auto*                               accum = getAccum.address() ? static_cast<std::byte*>(getAccum()) : nullptr;
			return accum ? *reinterpret_cast<RE::ShadowSceneNode* const*>(accum + kOffActiveShadowSceneNode) : nullptr;
		}

		[[nodiscard]] ID3D11DeviceContext* DrawingContext() noexcept
		{
			auto* data = RE::BSGraphics::Renderer::GetRendererData();
			return data ? reinterpret_cast<ID3D11DeviceContext*>(data->context) : nullptr;
		}

		[[nodiscard]] ID3D11Device* DrawingDevice() noexcept
		{
			ID3D11Device* dev = nullptr;
			if (auto* ctx = DrawingContext()) {
				ctx->GetDevice(&dev);
			}
			if (dev) {
				dev->Release();
			}
			return dev;
		}

		struct Plane
		{
			double n[3]{};
			double d = 0.0;

			[[nodiscard]] Plane Flipped() const noexcept
			{
				return { { -n[0], -n[1], -n[2] }, -d };
			}
		};

		// A world-space plane carried together with three points on it and a reference point known to lie
		// strictly on its kept (positive) side when unflipped. The clip-space plane is rebuilt from those
		// points every frame, so the result no longer depends on the row/column convention of
		// RendererShadowState::viewProjMat nor on how the plane offset is expressed.
		struct WorldPlane
		{
			Plane        plane{};
			RE::NiPoint3 pts[3]{};
			RE::NiPoint3 insideRef{};
			bool         flip = false;  // true => this piece keeps the OPPOSITE side of insideRef

			[[nodiscard]] WorldPlane Flipped() const noexcept
			{
				WorldPlane out = *this;
				out.plane = plane.Flipped();
				out.flip = !flip;
				return out;
			}
		};

		enum class Side
		{
			kOutside,
			kInside,
			kCrosses
		};

		[[nodiscard]] Plane PlaneThrough(const RE::NiPoint3& a_point, const RE::NiPoint3& a_unitNormal) noexcept
		{
			return {
				{ a_unitNormal.x, a_unitNormal.y, a_unitNormal.z },
				-(static_cast<double>(a_unitNormal.x) * a_point.x +
				  static_cast<double>(a_unitNormal.y) * a_point.y +
				  static_cast<double>(a_unitNormal.z) * a_point.z)
			};
		}

		[[nodiscard]] Plane EdgePlane(const RE::NiPoint3& a_eye, const RE::NiPoint3& a_a, const RE::NiPoint3& a_b,
			const RE::NiPoint3& a_insidePoint) noexcept
		{
			const RE::NiPoint3 u = a_a - a_eye;
			const RE::NiPoint3 v = a_b - a_eye;
			RE::NiPoint3       n{
                u.y * v.z - u.z * v.y,
                u.z * v.x - u.x * v.z,
                u.x * v.y - u.y * v.x
            };
			const float len = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
			if (len < 1e-6f) {
				return { { 0.0, 0.0, 0.0 }, 1.0 };
			}
			n.x /= len; n.y /= len; n.z /= len;
			const double d = -(static_cast<double>(n.x) * a_eye.x +
			                   static_cast<double>(n.y) * a_eye.y +
			                   static_cast<double>(n.z) * a_eye.z);
			if (n.x * a_insidePoint.x + n.y * a_insidePoint.y + n.z * a_insidePoint.z + d < 0.0) {
				return { { -n.x, -n.y, -n.z }, -d };
			}
			return { { n.x, n.y, n.z }, d };
		}

		[[nodiscard]] Side SideOf(const Plane& a_plane, const RE::NiBound& a_bound) noexcept
		{
			const double s = a_plane.n[0] * a_bound.center.x +
			                 a_plane.n[1] * a_bound.center.y +
			                 a_plane.n[2] * a_bound.center.z + a_plane.d;
			const double r = static_cast<double>(a_bound.radius);
			if (s >= r) {
				return Side::kInside;
			}
			if (s <= -r) {
				return Side::kOutside;
			}
			return Side::kCrosses;
		}

		// Builds 5 inward-facing doorway planes from the camera eye to the 4 doorway corners. Each plane also
		// carries three points on it plus positive/negative reference points so the clip-space plane can be
		// rebuilt without assuming anything about the view-projection matrix layout.
		bool BuildDoorwayPlanes(const DoorwayMaskSpec& a_door, const RE::NiPoint3& a_eye, WorldPlane a_out[5]) noexcept
		{
			const RE::NiPoint3 offset = a_eye - a_door.center;
			float              eyeDist = offset.x * a_door.inward.x + offset.y * a_door.inward.y + offset.z * a_door.inward.z;
			RE::NiPoint3       apex = a_eye;
			if (eyeDist > -2.0f) {
				// Prevent degenerate 180-deg frustum right as camera kisses doorway plane
				apex = a_eye - a_door.inward * (eyeDist + 2.0f);
			}

			// Slight inset/expansion? Keep exact opening (+1 unit fudge against micro-cracks at frame edge)
			const float hw = a_door.halfWidth + 0.5f;
			const float hh = a_door.halfHeight + 0.5f;
			const RE::NiPoint3 tl = a_door.center - a_door.right * hw + a_door.up * hh;
			const RE::NiPoint3 tr = a_door.center + a_door.right * hw + a_door.up * hh;
			const RE::NiPoint3 br = a_door.center + a_door.right * hw - a_door.up * hh;
			const RE::NiPoint3 bl = a_door.center - a_door.right * hw - a_door.up * hh;
			// Project along the sight ray from apex through the doorway centre so insideRef stays strictly
			// inside all 5 frustum planes even when viewing the doorway at a steep oblique angle.
			const RE::NiPoint3 ray = a_door.center - apex;
			const float        rayDepth = std::max(2.0f, ray.x * a_door.inward.x + ray.y * a_door.inward.y + ray.z * a_door.inward.z);
			const RE::NiPoint3 insideRef = a_door.center + ray * (16.0f / rayDepth);

			// NB: a_out is a function parameter, so it has decayed to WorldPlane* and cannot be range-for'd.
			for (int i = 0; i < 5; ++i) {
				a_out[i].insideRef = insideRef;
				a_out[i].flip = false;
			}

			// Plane 0: the doorway plane itself (positive side = destination side).
			a_out[0].plane = PlaneThrough(a_door.center, a_door.inward);
			a_out[0].pts[0] = a_door.center;
			a_out[0].pts[1] = tl;
			a_out[0].pts[2] = tr;

			// Planes 1..4: frustum edges from the apex through the doorway corners (top, right, bottom, left).
			const RE::NiPoint3* corners[4] = { &tl, &tr, &br, &bl };
			for (int i = 0; i < 4; ++i) {
				const RE::NiPoint3& a = *corners[i];
				const RE::NiPoint3& b = *corners[(i + 1) % 4];
				a_out[i + 1].plane = EdgePlane(apex, a, b, insideRef);
				a_out[i + 1].pts[0] = apex;
				a_out[i + 1].pts[1] = a;
				a_out[i + 1].pts[2] = b;
			}
			return true;
		}

		std::mutex                       g_stateLock;
		std::optional<DoorwayMaskSpec>   g_door;
		bool                             g_ready = false;

		constexpr int kPlanesPerPiece = 5;
		constexpr int kMaxPieces = 5;

		struct Piece
		{
			float planes[kPlanesPerPiece][4];
		};

		struct Job
		{
			bool  active = false;
			bool  skip = false;
			int   pieces = 0;
			Piece piece[kMaxPieces]{};
		} g_job;

		struct Stats
		{
			std::uint64_t passesCut = 0;
			std::uint64_t passesLeftOut = 0;
			std::uint64_t passesWhole = 0;
			std::uint64_t drawsCut = 0;
			std::uint64_t piecesDrawn = 0;
			std::uint64_t drawsUncut = 0;
			std::uint64_t drawsUncutNoGS = 0;
			std::uint64_t drawsDropped = 0;
			std::uint32_t gsCompiled = 0;
			std::uint32_t gsFailed = 0;
			std::uint64_t vsCaptured = 0;
			std::uint64_t vsDiskFallback = 0;
			std::uint64_t vsRawFallback = 0;
			std::uint64_t vsMismatchSkipped = 0;
			std::uint64_t badLightsSanitized = 0;
			std::uint64_t extLightSwaps = 0;
			std::uint64_t csSharedSwaps = 0;
			std::uint64_t csFeatureSwaps = 0;
			std::uint64_t csIBLSwaps = 0;
			std::uint64_t csSnowSwaps = 0;
			std::uint64_t csSnowFlagRescues = 0;
			std::uint64_t csSkySwaps = 0;
			std::uint64_t skyBackdropsDrawn = 0;
			std::uint64_t atmoCompositesDrawn = 0;
		} g_stats;

		// Captured once per frame on the first true main-depth world pass so doorway sky/atmosphere passes
		// match the exact active viewport (including Dynamic Resolution / DLSS / FSR) without reading private offsets.
		D3D11_VIEWPORT          g_lastWorldViewport{};
		bool                    g_hasWorldViewportThisFrame = false;
		ID3D11DepthStencilView* g_cachedBoundDSV = nullptr;
		ID3D11Resource*         g_cachedMainDSTex = nullptr;
		bool                    g_cachedDSVMatchesMain = false;
		UINT                    g_cachedMainDSWidth = 0;
		UINT                    g_cachedMainDSHeight = 0;
		bool                    g_inMenuThisFrame = false;
		bool           g_inInteriorThisFrame = false;
		bool           g_hasPrevInInterior = false;
		bool           g_prevInInterior = false;
		bool           g_capturedOutdoorCSThisFrame = false;
		bool           g_atmosphereCompositedThisFrame = false;
		bool           g_atmoPassLogged = false;
		bool           g_csLoaded = false;
		bool           g_csLinearLighting = false;
		bool           g_csACEScg = false;

		[[nodiscard]] bool IsPlausibleUserPtr(const void* a_p) noexcept
		{
			const auto addr = reinterpret_cast<std::uintptr_t>(a_p);
			return addr >= 0x10000u && addr < 0x00007FFFFFFFFFFFu && (addr & 0x7u) == 0u;
		}

		[[nodiscard]] bool ParseJsonBoolOrIntFlag(const std::string& a_json, const char* a_key, bool a_default) noexcept
		{
			const std::string needle = std::format("\"{}\"", a_key);
			std::size_t       pos = a_json.find(needle);
			while (pos != std::string::npos) {
				std::size_t i = pos + needle.size();
				while (i < a_json.size() && (a_json[i] == ' ' || a_json[i] == '\t' || a_json[i] == '\r' || a_json[i] == '\n')) {
					++i;
				}
				if (i < a_json.size() && a_json[i] == ':') {
					++i;
					while (i < a_json.size() && (a_json[i] == ' ' || a_json[i] == '\t' || a_json[i] == '\r' || a_json[i] == '\n')) {
						++i;
					}
					if (i < a_json.size()) {
						if (a_json[i] == '1' || a_json[i] == 't' || a_json[i] == 'T') {
							return true;
						}
						if (a_json[i] == '0' || a_json[i] == 'f' || a_json[i] == 'F') {
							return false;
						}
					}
				}
				pos = a_json.find(needle, pos + needle.size());
			}
			return a_default;
		}

		void DetectOpenShadersColorSpace() noexcept
		{
			g_csLoaded = (::GetModuleHandleA("CommunityShaders.dll") != nullptr);
			g_csLinearLighting = false;
			g_csACEScg = false;
			if (!g_csLoaded) {
				return;
			}
			// Best-effort read of Community Shaders user settings via MO2 VFS (falls back safely if missing).
			static constexpr const char* kCandidates[] = {
				"Data\\SKSE\\Plugins\\CommunityShaders\\SettingsUser.json",
				"Data\\SKSE\\Plugins\\CommunityShaders\\SettingsDefault.json"
			};
			for (const char* path : kCandidates) {
				HANDLE h = ::CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
					nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
				if (h == INVALID_HANDLE_VALUE) {
					continue;
				}
				LARGE_INTEGER li{};
				if (::GetFileSizeEx(h, &li) && li.QuadPart > 0 && li.QuadPart < 4LL * 1024LL * 1024LL) {
					std::string text(static_cast<std::size_t>(li.QuadPart), '\0');
					DWORD       got = 0;
					if (::ReadFile(h, text.data(), static_cast<DWORD>(text.size()), &got, nullptr) && got > 0) {
						text.resize(got);
						g_csLinearLighting = ParseJsonBoolOrIntFlag(text, "enableLinearLighting", false);
						g_csACEScg = ParseJsonBoolOrIntFlag(text, "enableACEScg", false);
						::CloseHandle(h);
						logger::info("[NativeMask] Open Shaders / CS detected (cfg={}, linearLighting={}, acesCG={})",
							path, g_csLinearLighting, g_csACEScg);
						return;
					}
				}
				::CloseHandle(h);
			}
			logger::info("[NativeMask] Open Shaders / CS detected (settings file not readable; linearLighting={}, acesCG={})",
				g_csLinearLighting, g_csACEScg);
		}

		[[nodiscard]] float DecodeSRGBScalar(float a_v) noexcept
		{
			const float a = std::max(a_v, 0.0f);
			return (a <= 0.04045f) ? (a / 12.92f) : std::pow((a + 0.055f) / 1.055f, 2.4f);
		}

		[[nodiscard]] RE::NiColor ConvertAuthoredColorForMainRT(const RE::NiColor& a_c) noexcept
		{
			if (!g_csLinearLighting) {
				return a_c;
			}
			const float r = DecodeSRGBScalar(a_c.red);
			const float g = DecodeSRGBScalar(a_c.green);
			const float b = DecodeSRGBScalar(a_c.blue);
			if (!g_csACEScg) {
				return { r, g, b };
			}
			// Exact Rec.709 / sRGB linear -> ACEScg (AP1 D65) matrix matching CS ColorSpaces.hlsli.
			return {
				0.6130974024f * r + 0.3395231462f * g + 0.0473794514f * b,
				0.0701937225f * r + 0.9163538791f * g + 0.0134523985f * b,
				0.0206155929f * r + 0.1095697729f * g + 0.8698146342f * b
			};
		}

		// ---- M4c/M4d: Outdoor lighting snapshot, weather blender, per-pass lighting swap, CS b5 exterior override, and pre-ISSAOComposite doorway atmosphere ----

		struct AmbientState
		{
			float colors[3][2][3]{};  // [axis x/y/z][max/min][r/g/b]
			float tint[3]{};
			float fresnel = 1.0f;
		};

		struct WeatherOutdoors
		{
			RE::FormID   weatherID = 0;
			RE::NiColor  sun{};
			RE::NiColor  sunDisk{};
			AmbientState ambient{};
			RE::NiColor  skyUpper{};
			RE::NiColor  skyHorizon{};
			RE::NiColor  skyLower{};
			float        fogNear = 0.0f;
			float        fogFar = 0.0f;
			float        fogPower = 1.0f;
			float        fogMax = 0.0f;
			RE::NiColor  fogNearColor{};
			RE::NiColor  fogFarColor{};
		};

		struct OutdoorSnapshot
		{
			// Provenance for the next preview. No weather object survives the capture.
			RE::FormID           cellID{}, currentID{}, lastID{};
			float                blend{};
			std::chrono::steady_clock::time_point captured{};
			RE::NiColor        sunDiffuse{};
			float              sunFade = 1.0f;
			RE::NiPoint3       sunDirection{ 0.0f, 0.0f, -1.0f };
			std::array<float, 17> ambientBuilt{};
			RE::NiColor        skyUpper{};
			RE::NiColor        skyHorizon{};
			RE::NiColor        skyLower{};
			bool               hasFog = false;
			float              fogNear = 0.0f;
			float              fogFar = 0.0f;
			float              fogPower = 1.0f;
			float              fogMax = 0.0f;
			RE::NiColor        fogNearColor{};
			RE::NiColor        fogFarColor{};
			float              gameHour = 12.0f;
			RE::TESWorldSpace* world = nullptr;
			bool               valid = false;
		} g_outdoorSnapshot;

		struct ExteriorLightingFrame
		{
			bool                  valid = false;
			bool                  hasAmbient = false;
			bool                  hasFog = false;
			bool                  loggedForDoor = false;
			RE::NiColor           sunColor{};
			float                 sunFade = 1.0f;
			RE::NiPoint3          rotatedSunDir{ 0.0f, 0.0f, -1.0f };   // light travel direction in host space
			RE::NiPoint3          extTowardSun{ 0.0f, 0.0f, 1.0f };     // unit vector toward sun in exterior space
			std::array<float, 17> ambientBuilt{};                       // NiTransform (13) + specular tint (3) + fresnel (1)
			RE::NiColor           skyUpper{};
			RE::NiColor           skyHorizon{};
			RE::NiColor           skyLower{};
			RE::NiColor           fogNearColor{};
			RE::NiColor           fogFarColor{};
			float                 fogNear = 0.0f;
			float                 fogFar = 0.0f;
			float                 fogPower = 1.0f;
			float                 fogMax = 0.0f;
		} g_extLightFrame;

		std::atomic<bool> g_resetExtLightLog{ true };

		[[nodiscard]] float* AmbientBuiltPtr() noexcept
		{
			static float* s_ptr = []() -> float* {
				const auto base = REL::RelocationID(513243, 390984).address();
				const auto end = REL::RelocationID(513259, 391000).address();
				if (base == 0 || end - base != 0x40) {
					logger::warn("[NativeMask] Directional ambient global span mismatch (0x{:X}); exterior ambient swap disabled",
						end - base);
					return nullptr;
				}
				return reinterpret_cast<float*>(base);
			}();
			return s_ptr;
		}

		[[nodiscard]] const float* AmbientOffsetKPtr() noexcept
		{
			static const float* s_ptr = []() -> const float* {
				const auto base = REL::RelocationID(523935, 410515).address();
				const auto end = REL::RelocationID(523937, 410517).address();
				if (base == 0 || end - base != 8) {
					return nullptr;
				}
				return reinterpret_cast<const float*>(base);
			}();
			return s_ptr;
		}

		[[nodiscard]] std::byte* WorldFogPropertyPtr() noexcept
		{
			static REL::Relocation<std::byte* (*)(int)> fogOf{ REL::RelocationID(98984, 105637) };
			return fogOf.address() ? fogOf(0) : nullptr;
		}

		[[nodiscard]] RE::NiMatrix3 Transpose3(const RE::NiMatrix3& a_m) noexcept
		{
			RE::NiMatrix3 out{};
			for (int r = 0; r < 3; ++r) {
				for (int c = 0; c < 3; ++c) {
					out.entry[r][c] = a_m.entry[c][r];
				}
			}
			return out;
		}

		[[nodiscard]] RE::NiPoint3 MulMatVec(const RE::NiMatrix3& a_m, const RE::NiPoint3& a_v) noexcept
		{
			return {
				a_m.entry[0][0] * a_v.x + a_m.entry[0][1] * a_v.y + a_m.entry[0][2] * a_v.z,
				a_m.entry[1][0] * a_v.x + a_m.entry[1][1] * a_v.y + a_m.entry[1][2] * a_v.z,
				a_m.entry[2][0] * a_v.x + a_m.entry[2][1] * a_v.y + a_m.entry[2][2] * a_v.z
			};
		}

		[[nodiscard]] std::array<float, 17> BuildAmbientMemory(const AmbientState& a_state, const RE::NiMatrix3& a_rotT) noexcept
		{
			std::array<float, 17> out{};
			const float*          k = AmbientOffsetKPtr();
			RE::NiMatrix3         baseRot{};
			float                 tr[3]{};
			for (int c = 0; c < 3; ++c) {
				float sum = k ? k[c] : 0.0f;
				for (int a = 0; a < 3; ++a) {
					const float mx = a_state.colors[a][0][c];
					const float mn = a_state.colors[a][1][c];
					baseRot.entry[c][a] = 0.5f * (mn - mx);
					sum += mx + mn;
				}
				tr[c] = sum / 6.0f;
			}
			const RE::NiMatrix3 rot = baseRot * a_rotT;
			for (int r = 0; r < 3; ++r) {
				for (int c = 0; c < 3; ++c) {
					out[r * 3 + c] = rot.entry[r][c];
				}
			}
			out[9] = tr[0];
			out[10] = tr[1];
			out[11] = tr[2];
			out[12] = 1.0f;  // NiTransform::scale
			out[13] = a_state.tint[0];
			out[14] = a_state.tint[1];
			out[15] = a_state.tint[2];
			out[16] = a_state.fresnel;
			return out;
		}

		[[nodiscard]] std::array<float, 17> RotateAmbientMemory(const std::array<float, 17>& a_src, const RE::NiMatrix3& a_rotT) noexcept
		{
			std::array<float, 17> out = a_src;
			RE::NiMatrix3         baseRot{};
			for (int r = 0; r < 3; ++r) {
				for (int c = 0; c < 3; ++c) {
					baseRot.entry[r][c] = a_src[r * 3 + c];
				}
			}
			const RE::NiMatrix3 rot = baseRot * a_rotT;
			for (int r = 0; r < 3; ++r) {
				for (int c = 0; c < 3; ++c) {
					out[r * 3 + c] = rot.entry[r][c];
				}
			}
			return out;
		}

		void GetClimateSunWindow(const RE::Sky* a_sky, float& a_srBegin, float& a_srEnd, float& a_ssBegin, float& a_ssEnd) noexcept
		{
			a_srBegin = 5.0f;
			a_srEnd = 8.0f;
			a_ssBegin = 18.0f;
			a_ssEnd = 21.0f;
			if (a_sky && a_sky->currentClimate) {
				const auto& t = a_sky->currentClimate->timing;
				const float sb = static_cast<float>(t.sunrise.begin) / 6.0f;
				const float se = static_cast<float>(t.sunrise.end) / 6.0f;
				const float eb = static_cast<float>(t.sunset.begin) / 6.0f;
				const float ee = static_cast<float>(t.sunset.end) / 6.0f;
				if (se > sb && eb > se && ee > eb && ee <= 24.0f) {
					a_srBegin = sb;
					a_srEnd = se;
					a_ssBegin = eb;
					a_ssEnd = ee;
				}
			}
		}

		[[nodiscard]] RE::NiPoint3 ComputeOutdoorSunDirection() noexcept
		{
			auto* sky = RE::Sky::GetSingleton();
			auto* calendar = RE::Calendar::GetSingleton();
			if (!sky || !calendar) {
				RE::NiPoint3 d{ 0.35f, 0.35f, -0.87f };
				d.Unitize();
				return d;
			}
			static REL::Relocation<const float*> alphaTransTime{ REL::RelocationID(502619, 370247) };
			static REL::Relocation<const float*> xExtreme{ REL::RelocationID(502621, 370250) };
			static REL::Relocation<const float*> yExtreme{ REL::RelocationID(502623, 370253) };
			static REL::Relocation<const float*> zExtreme{ REL::RelocationID(502625, 370256) };
			static REL::Relocation<const float*> dirXExtreme{ REL::RelocationID(502627, 370259) };
			if (!alphaTransTime.get() || !xExtreme.get() || !yExtreme.get() || !zExtreme.get() || !dirXExtreme.get() ||
			    std::abs(*xExtreme) < 1e-4f) {
				RE::NiPoint3 d{ 0.35f, 0.35f, -0.87f };
				d.Unitize();
				return d;
			}
			float srBegin = 5.0f, srEnd = 8.0f, ssBegin = 18.0f, ssEnd = 21.0f;
			GetClimateSunWindow(sky, srBegin, srEnd, ssBegin, ssEnd);
			const float hour = std::fmod(std::max(0.0f, calendar->GetHour()), 24.0f);
			constexpr float kDay = 24.0f;
			const float widen = 0.5f * *alphaTransTime;
			const float rise = 0.5f * (srBegin + srEnd) - widen;
			const float set = 0.5f * (ssBegin + ssEnd) + widen;
			float       x = 0.0f;
			if (set > rise + 0.01f && hour > rise && hour < set) {
				x = 1.0f - 2.0f * (hour - rise) / (set - rise);
			} else {
				const float nightSpan = std::max(0.01f, kDay - (set - rise));
				const float intoNight = (hour >= set) ? (hour - set) : (kDay - set + hour);
				x = 2.0f * intoNight / nightSpan - 1.0f;
			}
			RE::NiPoint3 dir{ -(*dirXExtreme) * x, -(*dirXExtreme) * (*yExtreme) / (*xExtreme), *zExtreme };
			if (dir.SqrLength() < 1e-6f) {
				dir = { 0.35f, 0.35f, -0.87f };
			}
			dir.Unitize();
			return dir;
		}

		[[nodiscard]] std::optional<WeatherOutdoors> ComputeWeatherLighting() noexcept
		{
			auto* sky = RE::Sky::GetSingleton();
			auto* current = sky ? sky->currentWeather : nullptr;
			if (!current) {
				return std::nullopt;
			}
			auto*       last = sky->lastWeather;
			auto*       calendar = RE::Calendar::GetSingleton();
			const float rawHour = calendar ? calendar->GetHour() : sky->currentGameHour;
			const float hour = std::isfinite(rawHour) ? std::fmod(std::fmod(rawHour, 24.0f) + 24.0f, 24.0f) : 12.0f;

			float srBegin = 5.0f, srEnd = 8.0f, ssBegin = 18.0f, ssEnd = 21.0f;
			GetClimateSunWindow(sky, srBegin, srEnd, ssBegin, ssEnd);
			const float srMid = 0.5f * (srBegin + srEnd);
			const float ssMid = 0.5f * (ssBegin + ssEnd);

			using CT = RE::TESWeather::ColorTimes;
			RE::TESWeather::ColorTime t1 = CT::kNight;
			RE::TESWeather::ColorTime t2 = CT::kNight;
			float                     alpha = 0.0f;
			if (hour >= srBegin && hour < srMid) {
				t1 = CT::kNight;
				t2 = CT::kSunrise;
				alpha = (hour - srBegin) / std::max(0.01f, srMid - srBegin);
			} else if (hour >= srMid && hour < srEnd) {
				t1 = CT::kSunrise;
				t2 = CT::kDay;
				alpha = (hour - srMid) / std::max(0.01f, srEnd - srMid);
			} else if (hour >= srEnd && hour < ssBegin) {
				t1 = CT::kDay;
				t2 = CT::kDay;
				alpha = 0.0f;
			} else if (hour >= ssBegin && hour < ssMid) {
				t1 = CT::kDay;
				t2 = CT::kSunset;
				alpha = (hour - ssBegin) / std::max(0.01f, ssMid - ssBegin);
			} else if (hour >= ssMid && hour < ssEnd) {
				t1 = CT::kSunset;
				t2 = CT::kNight;
				alpha = (hour - ssMid) / std::max(0.01f, ssEnd - ssMid);
			}
			alpha = std::clamp(alpha, 0.0f, 1.0f);
			const float pct = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
			const float wCurr = last ? pct : 1.0f;
			const float wLast = last ? (1.0f - pct) : 0.0f;
			const float w[4] = { (1.0f - alpha) * wCurr, alpha * wCurr, (1.0f - alpha) * wLast, alpha * wLast };

			const auto mixColor = [&](std::uint32_t a_type) -> RE::NiColor {
				float r = 0.0f, g = 0.0f, b = 0.0f;
				const auto add = [&](const RE::TESWeather* a_w, RE::TESWeather::ColorTime a_t, float a_weight) {
					const RE::Color& c = a_w->colorData[a_type][a_t];
					r += (c.red / 255.0f) * a_weight;
					g += (c.green / 255.0f) * a_weight;
					b += (c.blue / 255.0f) * a_weight;
				};
				add(current, t1, w[0]);
				add(current, t2, w[1]);
				if (last) {
					add(last, t1, w[2]);
					add(last, t2, w[3]);
				}
				return RE::NiColor{ r, g, b };
			};

			using CType = RE::TESWeather::ColorTypes;
			WeatherOutdoors res{};
			res.weatherID = current->GetFormID();
			res.sun = mixColor(CType::kSunlight);
			res.sunDisk = mixColor(CType::kSun);
			res.skyUpper = mixColor(CType::kSkyUpper);
			res.skyHorizon = mixColor(CType::kHorizon);
			res.skyLower = mixColor(CType::kSkyLower);
			res.fogNearColor = mixColor(CType::kFogNear);
			res.fogFarColor = mixColor(CType::kFogFar);

			const auto mixDalc = [&](auto a_getter, float* a_out) {
				a_out[0] = a_out[1] = a_out[2] = 0.0f;
				const auto add = [&](const RE::TESWeather* a_w, RE::TESWeather::ColorTime a_t, float a_weight) {
					const RE::Color& c = a_getter(a_w->directionalAmbientLightingColors[a_t]);
					a_out[0] += (c.red / 255.0f) * a_weight;
					a_out[1] += (c.green / 255.0f) * a_weight;
					a_out[2] += (c.blue / 255.0f) * a_weight;
				};
				add(current, t1, w[0]);
				add(current, t2, w[1]);
				if (last) {
					add(last, t1, w[2]);
					add(last, t2, w[3]);
				}
			};
			using DALC = RE::BGSDirectionalAmbientLightingColors;
			mixDalc([](const DALC& d) -> const RE::Color& { return d.directional.x.max; }, res.ambient.colors[0][0]);
			mixDalc([](const DALC& d) -> const RE::Color& { return d.directional.x.min; }, res.ambient.colors[0][1]);
			mixDalc([](const DALC& d) -> const RE::Color& { return d.directional.y.max; }, res.ambient.colors[1][0]);
			mixDalc([](const DALC& d) -> const RE::Color& { return d.directional.y.min; }, res.ambient.colors[1][1]);
			mixDalc([](const DALC& d) -> const RE::Color& { return d.directional.z.max; }, res.ambient.colors[2][0]);
			mixDalc([](const DALC& d) -> const RE::Color& { return d.directional.z.min; }, res.ambient.colors[2][1]);
			mixDalc([](const DALC& d) -> const RE::Color& { return d.specular; }, res.ambient.tint);
			res.ambient.fresnel = current->directionalAmbientLightingColors[t1].fresnelPower * w[0] +
			                      current->directionalAmbientLightingColors[t2].fresnelPower * w[1] +
			                      (last ? (last->directionalAmbientLightingColors[t1].fresnelPower * w[2] +
			                               last->directionalAmbientLightingColors[t2].fresnelPower * w[3])
			                            : 0.0f);

			const auto addFog = [&](const RE::TESWeather* a_w, RE::TESWeather::ColorTime a_t, float a_weight) {
				const auto& fd = a_w->fogData;
				const bool  night = (a_t == CT::kNight);
				res.fogNear += (night ? fd.nightNear : fd.dayNear) * a_weight;
				res.fogFar += (night ? fd.nightFar : fd.dayFar) * a_weight;
				res.fogPower += (night ? fd.nightPower : fd.dayPower) * a_weight;
				res.fogMax += (night ? fd.nightMax : fd.dayMax) * a_weight;
			};
			addFog(current, t1, w[0]);
			addFog(current, t2, w[1]);
			if (last) {
				addFog(last, t1, w[2]);
				addFog(last, t2, w[3]);
			}
			return res;
		}

		void CaptureOutdoorsSnapshot() noexcept
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* cell = player ? player->GetParentCell() : nullptr;
			auto* worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			auto* sky = RE::Sky::GetSingleton();
			if (!cell || cell->IsInteriorCell() || !worldScene || !sky) {
				return;
			}
			auto* sun = worldScene->GetRuntimeData().sunLight;
			auto* sunNi = sun ? sun->light.get() : nullptr;
			if (!sunNi) {
				return;
			}
			OutdoorSnapshot snap{};
			snap.sunDiffuse = sunNi->GetLightRuntimeData().diffuse;
			snap.sunFade = sunNi->GetLightRuntimeData().fade;
			const auto& r = sunNi->world.rotate;
			snap.sunDirection = { r.entry[0][0], r.entry[1][0], r.entry[2][0] };
			if (snap.sunDirection.SqrLength() > 1e-6f) {
				snap.sunDirection.Unitize();
			} else {
				snap.sunDirection = ComputeOutdoorSunDirection();
			}
			if (const float* amb = AmbientBuiltPtr()) {
				std::memcpy(snap.ambientBuilt.data(), amb, sizeof(snap.ambientBuilt));
			}
			using CType = RE::TESWeather::ColorTypes;
			snap.skyUpper = sky->skyColor[CType::kSkyUpper];
			snap.skyHorizon = sky->skyColor[CType::kHorizon];
			snap.skyLower = sky->skyColor[CType::kSkyLower];
			if (const auto* fp = WorldFogPropertyPtr()) {
				float fNear = 0.0f, fFar = 0.0f, fPow = 1.0f, fMax = 0.0f;
				float nc[3]{}, fc[3]{};
				std::memcpy(nc, fp + 0x38, sizeof(nc));
				std::memcpy(fc, fp + 0x44, sizeof(fc));
				std::memcpy(&fNear, fp + 0x50, sizeof(float));
				std::memcpy(&fFar, fp + 0x54, sizeof(float));
				std::memcpy(&fPow, fp + 0x84, sizeof(float));
				std::memcpy(&fMax, fp + 0x88, sizeof(float));
				if (std::isfinite(fNear) && std::isfinite(fFar) && fFar > fNear + 1.0f) {
					snap.hasFog = true;
					snap.fogNear = fNear;
					snap.fogFar = fFar;
					snap.fogPower = std::isfinite(fPow) ? fPow : 1.0f;
					snap.fogMax = std::isfinite(fMax) ? fMax : 1.0f;
					snap.fogNearColor = { nc[0], nc[1], nc[2] };
					snap.fogFarColor = { fc[0], fc[1], fc[2] };
				}
			}
			auto* cal = RE::Calendar::GetSingleton();
			snap.gameHour = cal ? cal->GetHour() : sky->currentGameHour;
			snap.world = cell->GetRuntimeData().worldSpace;
			snap.valid = true;
			if (Config::Get().gpuMotionProbe) {
				snap.cellID = cell->GetFormID();
				snap.currentID = sky->currentWeather ? sky->currentWeather->GetFormID() : 0u;
				snap.lastID = sky->lastWeather ? sky->lastWeather->GetFormID() : 0u;
				snap.blend = sky->currentWeatherPct;
				snap.captured = std::chrono::steady_clock::now();
				const auto& prev = g_outdoorSnapshot;
				if (!prev.valid || prev.cellID != snap.cellID || prev.currentID != snap.currentID ||
				    prev.lastID != snap.lastID || snap.captured - prev.captured > std::chrono::seconds(1)) {
					logger::info("[DoorLight] outdoor cell={:08X} current={:08X} last={:08X} blend={:.3f} hour={:.3f} "
						"sun=({:.3f},{:.3f},{:.3f}) fogFar={:.0f} fogMax={:.3f}",
						snap.cellID, snap.currentID, snap.lastID, snap.blend, snap.gameHour, snap.sunDiffuse.red,
						snap.sunDiffuse.green, snap.sunDiffuse.blue, snap.fogFar, snap.fogMax);
				}
			}
			g_outdoorSnapshot = snap;
		}

		[[nodiscard]] const OutdoorSnapshot* RecentOutdoorSnapshot(const RE::TESWorldSpace* a_world) noexcept
		{
			if (!g_outdoorSnapshot.valid) {
				return nullptr;
			}
			if (a_world && g_outdoorSnapshot.world && g_outdoorSnapshot.world != a_world) {
				return nullptr;
			}
			auto*       cal = RE::Calendar::GetSingleton();
			auto*       sky = RE::Sky::GetSingleton();
			const float nowHour = cal ? cal->GetHour() : (sky ? sky->currentGameHour : g_outdoorSnapshot.gameHour);
			float       age = nowHour - g_outdoorSnapshot.gameHour;
			if (age < 0.0f) {
				age += 24.0f;
			}
			return (age < 0.5f) ? &g_outdoorSnapshot : nullptr;
		}

		void RefreshMergedExteriorFrame(const DoorwayMaskSpec& a_door) noexcept
		{
			g_extLightFrame.valid = false;
			if (!a_door.isExterior) {
				return;
			}
			if (g_resetExtLightLog.exchange(false, std::memory_order_acq_rel)) {
				g_extLightFrame.loggedForDoor = false;
			}

			const auto             weather = ComputeWeatherLighting();
			const OutdoorSnapshot* recent = RecentOutdoorSnapshot(a_door.worldSpace);
			if (!weather && !recent) {
				return;
			}

			const RE::NiMatrix3 rotT = Transpose3(a_door.toSourceRotate);
			const RE::NiPoint3  sunDirExt = recent ? recent->sunDirection : ComputeOutdoorSunDirection();
			RE::NiPoint3        sunDirHost = MulMatVec(a_door.toSourceRotate, sunDirExt);
			if (sunDirHost.SqrLength() > 1e-6f) {
				sunDirHost.Unitize();
			} else {
				sunDirHost = { 0.0f, 0.0f, -1.0f };
			}

			// M4d: Interior sky-region mods (e.g. DIAL / DIAL_NAT.esp) assign fake interior weathers whose
			// NAM0[kSunlight] is (0,0,0) across all 4 times of day while keeping kSun disk intact. Never let a
			// zeroed weather kSunlight clobber a valid recent outdoor sun snapshot; fall back to elevation-scaled
			// kSun disk on cold interior loads.
			const auto maxRGB = [](const RE::NiColor& c) noexcept {
				return std::max({ c.red, c.green, c.blue });
			};
			const RE::NiPoint3 extTowardSun{ -sunDirExt.x, -sunDirExt.y, -sunDirExt.z };
			const float        weatherSunMax = weather ? maxRGB(weather->sun) : 0.0f;
			const float        recentSunMax = recent ? maxRGB(recent->sunDiffuse) : 0.0f;
			const float        sunDiskMax = weather ? maxRGB(weather->sunDisk) : 0.0f;
			const char*        sunSrc = "none";
			if (recent && recentSunMax >= 0.02f) {
				g_extLightFrame.sunColor = recent->sunDiffuse;
				g_extLightFrame.sunFade = std::clamp(recent->sunFade, 0.1f, 3.0f);
				sunSrc = "snapshot";
			} else if (weather && weatherSunMax >= 0.02f) {
				g_extLightFrame.sunColor = weather->sun;
				g_extLightFrame.sunFade = 1.0f;
				sunSrc = "weather";
			} else if (weather && sunDiskMax >= 0.02f && extTowardSun.z > -0.05f) {
				const float elevScale = std::clamp((extTowardSun.z + 0.05f) / 0.30f, 0.15f, 1.0f);
				// M4h: Some DIAL_NAT.esp fake interior weathers (e.g. DIAL_SClearSkyTU) store pure-red
				// sunrise/sunset/night marker values in NAM0[kSun] (e.g. (181,0,0) / (255,0,0)) alongside
				// zeroed NAM0[kSunlight]. Synthesize a physically warm-neutral sun color instead of blood red.
				const bool anomalousRedMarker =
					weather->sunDisk.red > 0.25f &&
					std::max(weather->sunDisk.green, weather->sunDisk.blue) < weather->sunDisk.red * 0.25f;
				if (anomalousRedMarker) {
					const float tWarm = std::clamp((extTowardSun.z - 0.05f) / 0.40f, 0.0f, 1.0f);
					const float sr = 1.0f;
					const float sg = 0.78f + 0.16f * tWarm;
					const float sb = 0.56f + 0.28f * tWarm;
					const float peak = std::clamp(std::max(weather->sunDisk.red, 0.65f), 0.65f, 1.0f) * elevScale;
					g_extLightFrame.sunColor = { sr * peak, sg * peak, sb * peak };
					sunSrc = "sunSynth";
				} else {
					g_extLightFrame.sunColor = {
						weather->sunDisk.red * elevScale,
						weather->sunDisk.green * elevScale,
						weather->sunDisk.blue * elevScale
					};
					sunSrc = "sunDisk";
				}
				g_extLightFrame.sunFade = 1.0f;
			} else if (recent) {
				g_extLightFrame.sunColor = recent->sunDiffuse;
				g_extLightFrame.sunFade = std::clamp(recent->sunFade, 0.1f, 3.0f);
				sunSrc = "snapshotZero";
			} else {
				g_extLightFrame.sunColor = weather->sun;
				g_extLightFrame.sunFade = 1.0f;
				sunSrc = "weatherZero";
			}
			g_extLightFrame.rotatedSunDir = sunDirHost;
			g_extLightFrame.extTowardSun = extTowardSun;

			if (AmbientBuiltPtr() != nullptr) {
				if (recent) {
					g_extLightFrame.ambientBuilt = RotateAmbientMemory(recent->ambientBuilt, rotT);
					g_extLightFrame.hasAmbient = true;
				} else if (weather) {
					g_extLightFrame.ambientBuilt = BuildAmbientMemory(weather->ambient, rotT);
					g_extLightFrame.hasAmbient = true;
				} else {
					g_extLightFrame.hasAmbient = false;
				}
			} else {
				g_extLightFrame.hasAmbient = false;
			}

			if (recent) {
				g_extLightFrame.skyUpper = recent->skyUpper;
				g_extLightFrame.skyHorizon = recent->skyHorizon;
				g_extLightFrame.skyLower = recent->skyLower;
			} else if (weather) {
				g_extLightFrame.skyUpper = weather->skyUpper;
				g_extLightFrame.skyHorizon = weather->skyHorizon;
				g_extLightFrame.skyLower = weather->skyLower;
			}

			const char* fogSrc = "none";
			if (recent && recent->hasFog) {
				g_extLightFrame.hasFog = true;
				g_extLightFrame.fogNear = recent->fogNear;
				g_extLightFrame.fogFar = recent->fogFar;
				g_extLightFrame.fogPower = recent->fogPower;
				g_extLightFrame.fogMax = recent->fogMax;
				g_extLightFrame.fogNearColor = recent->fogNearColor;
				g_extLightFrame.fogFarColor = recent->fogFarColor;
				fogSrc = "snapshot";
			} else if (weather && weather->fogFar > weather->fogNear + 1.0f) {
				g_extLightFrame.hasFog = true;
				g_extLightFrame.fogNear = weather->fogNear;
				g_extLightFrame.fogFar = weather->fogFar;
				g_extLightFrame.fogPower = weather->fogPower;
				g_extLightFrame.fogMax = weather->fogMax;
				g_extLightFrame.fogNearColor = weather->fogNearColor;
				g_extLightFrame.fogFarColor = weather->fogFarColor;
				fogSrc = "weather";
			} else {
				g_extLightFrame.hasFog = false;
			}

			g_extLightFrame.valid = true;

			if (!g_extLightFrame.loggedForDoor) {
				g_extLightFrame.loggedForDoor = true;
				if (Config::Get().gpuMotionProbe) {
					auto* sky = RE::Sky::GetSingleton();
					auto* cal = RE::Calendar::GetSingleton();
					const auto ageMs = recent && recent->cellID ? std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now() - recent->captured).count() : -1LL;
					logger::info("[DoorLight] preview current={:08X} last={:08X} blend={:.3f} hour={:.3f} "
						"weatherSun={:.3f} disk={:.3f} weatherFogFar={:.0f} weatherFogMax={:.3f} "
						"snapCell={:08X} snapWeather={:08X} snapLast={:08X} snapBlend={:.3f} snapHour={:.3f} snapAgeMs={} sunSrc={} fogSrc={}",
						weather ? weather->weatherID : 0u, sky && sky->lastWeather ? sky->lastWeather->GetFormID() : 0u,
						sky ? sky->currentWeatherPct : -1.0f, cal ? cal->GetHour() : -1.0f, weatherSunMax, sunDiskMax,
						weather ? weather->fogFar : -1.0f, weather ? weather->fogMax : -1.0f,
						recent ? recent->cellID : 0u, recent ? recent->currentID : 0u, recent ? recent->lastID : 0u,
						recent ? recent->blend : -1.0f, recent ? recent->gameHour : -1.0f, ageMs, sunSrc, fogSrc);
				}
				float hostSunR = 0.0f, hostSunG = 0.0f, hostSunB = 0.0f, hostSunFade = 0.0f, hostSunScale = -1.0f;
				if (auto* ws = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0]) {
					if (auto* sl = ws->GetRuntimeData().sunLight; sl && sl->light) {
						const auto& rt = sl->light->GetLightRuntimeData();
						hostSunR = rt.diffuse.red;
						hostSunG = rt.diffuse.green;
						hostSunB = rt.diffuse.blue;
						hostSunFade = rt.fade;
					}
				}
				if (!REL::Module::IsVR()) {
					static REL::Relocation<std::byte**> s_mgrState{ REL::RelocationID(527731, 414660) };
					if (s_mgrState.get() && *s_mgrState.get()) {
						hostSunScale = *reinterpret_cast<const float*>(*s_mgrState.get() + 0xE0);
					}
				}
				logger::info("[NativeMask] Exterior lighting ready (src={} sunSrc={} fogSrc={} weather=0x{:08X} amb={} fog=[{:.0f}..{:.0f}] pow={:.2f} max={:.2f}) sun=({:.2f},{:.2f},{:.2f}) fade={:.2f} dirHost=({:.2f},{:.2f},{:.2f}) hostSun=({:.2f},{:.2f},{:.2f})x{:.2f} mgrScale={:.2f} skyU=({:.2f},{:.2f},{:.2f}) skyH=({:.2f},{:.2f},{:.2f}) fogFarC=({:.2f},{:.2f},{:.2f}) ambAvg=({:.2f},{:.2f},{:.2f})",
					(recent && weather) ? "snapshot+weather" : (recent ? "snapshot" : "weather"),
					sunSrc, fogSrc, weather ? weather->weatherID : 0u,
					g_extLightFrame.hasAmbient,
					g_extLightFrame.fogNear, g_extLightFrame.fogFar, g_extLightFrame.fogPower, g_extLightFrame.fogMax,
					g_extLightFrame.sunColor.red, g_extLightFrame.sunColor.green, g_extLightFrame.sunColor.blue,
					g_extLightFrame.sunFade,
					g_extLightFrame.rotatedSunDir.x, g_extLightFrame.rotatedSunDir.y, g_extLightFrame.rotatedSunDir.z,
					hostSunR, hostSunG, hostSunB, hostSunFade, hostSunScale,
					g_extLightFrame.skyUpper.red, g_extLightFrame.skyUpper.green, g_extLightFrame.skyUpper.blue,
					g_extLightFrame.skyHorizon.red, g_extLightFrame.skyHorizon.green, g_extLightFrame.skyHorizon.blue,
					g_extLightFrame.fogFarColor.red, g_extLightFrame.fogFarColor.green, g_extLightFrame.fogFarColor.blue,
					g_extLightFrame.ambientBuilt[9], g_extLightFrame.ambientBuilt[10], g_extLightFrame.ambientBuilt[11]);
			}
		}

		// Eliminates `[LLF] BSEffectShader_SetupGeometry: bad NiLight at sceneLights[i]` when an async-removed
		// or cleared BSLight lingers briefly in a render pass.
		struct ScopedLightSanitizer
		{
			RE::BSRenderPass* pass = nullptr;
			std::uint8_t      origNum = 0;
			RE::BSLight*      origLights[16]{};
			bool              active = false;

			explicit ScopedLightSanitizer(RE::BSRenderPass* a_pass, const char* a_shaderName) noexcept
			{
				if (!a_pass || a_pass->numLights == 0 || !a_pass->sceneLights || a_pass->numLights > 16) {
					return;
				}
				bool hasBad = false;
				for (std::uint8_t i = 0; i < a_pass->numLights; ++i) {
					auto* sl = a_pass->sceneLights[i];
					if (!IsPlausibleUserPtr(sl) || !IsPlausibleUserPtr(sl->light.get())) {
						hasBad = true;
						break;
					}
				}
				if (!hasBad) {
					return;
				}
				pass = a_pass;
				origNum = a_pass->numLights;
				std::uint8_t kept = 0;
				for (std::uint8_t i = 0; i < origNum; ++i) {
					origLights[i] = a_pass->sceneLights[i];
					if (IsPlausibleUserPtr(origLights[i]) && IsPlausibleUserPtr(origLights[i]->light.get())) {
						a_pass->sceneLights[kept++] = origLights[i];
					}
				}
				a_pass->numLights = kept;
				active = true;
				const auto hits = ++g_stats.badLightsSanitized;
				if (hits <= 5) {
					logger::info("[NativeMask] Sanitized bad sceneLights on {} pass (origNum={} -> validNum={})",
						a_shaderName ? a_shaderName : "?", origNum, kept);
				}
			}

			~ScopedLightSanitizer() noexcept
			{
				if (active && pass && pass->sceneLights) {
					for (std::uint8_t i = 0; i < origNum; ++i) {
						pass->sceneLights[i] = origLights[i];
					}
					pass->numLights = origNum;
				}
			}
		};

		// Temporarily swaps directional ambient, directional sun light, and distance fog for merged exterior
		// BSLightingShader passes, then restores every byte immediately after SetupGeometry returns.
		struct ScopedExteriorLightingSwap
		{
			float*               ambPtr = nullptr;
			std::array<float, 17> savedAmb{};
			bool                 swappedAmb = false;

			RE::NiLight*  sunNi = nullptr;
			RE::NiColor   savedDiffuse{};
			float         savedFade = 1.0f;
			RE::NiMatrix3 savedRotate{};
			RE::NiPoint3  savedWorldDir{};
			bool          swappedSun = false;

			float*        sunScalePtr = nullptr;
			float         savedSunScale = 1.0f;
			bool          swappedSunScale = false;

			std::byte*    fogPtr = nullptr;
			float         savedFogNearCol[3]{};
			float         savedFogFarCol[3]{};
			float         savedFogNear = 0.0f;
			float         savedFogFar = 0.0f;
			float         savedFogPower = 1.0f;
			float         savedFogMax = 0.0f;
			bool          swappedFog = false;

			ScopedExteriorLightingSwap(const RE::BSRenderPass* a_pass, bool a_apply) noexcept
			{
				if (!a_apply || !a_pass || !g_extLightFrame.valid) {
					return;
				}
				if (g_extLightFrame.hasAmbient) {
					if (float* p = AmbientBuiltPtr()) {
						ambPtr = p;
						std::memcpy(savedAmb.data(), p, sizeof(savedAmb));
						std::memcpy(p, g_extLightFrame.ambientBuilt.data(), sizeof(savedAmb));
						swappedAmb = true;
					}
				}
				if (a_pass->numLights > 0 && a_pass->sceneLights && IsPlausibleUserPtr(a_pass->sceneLights[0])) {
					auto* worldScene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
					auto* sl0 = a_pass->sceneLights[0];
					if (worldScene && sl0 == worldScene->GetRuntimeData().sunLight && IsPlausibleUserPtr(sl0->light.get())) {
						auto*       candidate = sl0->light.get();
						const auto* rtti = candidate->GetRTTI();
						const bool  isDirLight = rtti && rtti->GetName() && std::strcmp(rtti->GetName(), "NiDirectionalLight") == 0;
						if (isDirLight) {
							sunNi = candidate;
							auto& rt = sunNi->GetLightRuntimeData();
							savedDiffuse = rt.diffuse;
							savedFade = rt.fade;
							savedRotate = sunNi->world.rotate;
							constexpr std::uintptr_t kOffWorldDir = 0x140;  // sizeof(NiLight) == 0x140 (SE/AE)
							auto* dirPtr = reinterpret_cast<RE::NiPoint3*>(reinterpret_cast<std::byte*>(sunNi) + kOffWorldDir);
							savedWorldDir = *dirPtr;

							rt.diffuse = g_extLightFrame.sunColor;
							rt.fade = g_extLightFrame.sunFade;
							const RE::NiPoint3& d = g_extLightFrame.rotatedSunDir;
							sunNi->world.rotate.entry[0][0] = d.x;
							sunNi->world.rotate.entry[1][0] = d.y;
							sunNi->world.rotate.entry[2][0] = d.z;
							*dirPtr = d;
							swappedSun = true;

							if (!REL::Module::IsVR()) {
								static REL::Relocation<std::byte**> s_mgrState{ REL::RelocationID(527731, 414660) };
								if (s_mgrState.get() && *s_mgrState.get()) {
									auto* sc = reinterpret_cast<float*>(*s_mgrState.get() + 0xE0);
									if (*sc < 0.05f) {
										sunScalePtr = sc;
										savedSunScale = *sc;
										*sc = 1.0f;
										swappedSunScale = true;
									}
								}
							}
						}
					}
				}
				if (g_extLightFrame.hasFog) {
					if (auto* fp = WorldFogPropertyPtr()) {
						fogPtr = fp;
						std::memcpy(savedFogNearCol, fp + 0x38, sizeof(savedFogNearCol));
						std::memcpy(savedFogFarCol, fp + 0x44, sizeof(savedFogFarCol));
						std::memcpy(&savedFogNear, fp + 0x50, sizeof(float));
						std::memcpy(&savedFogFar, fp + 0x54, sizeof(float));
						std::memcpy(&savedFogPower, fp + 0x84, sizeof(float));
						std::memcpy(&savedFogMax, fp + 0x88, sizeof(float));

						const float nc[3] = { g_extLightFrame.fogNearColor.red, g_extLightFrame.fogNearColor.green, g_extLightFrame.fogNearColor.blue };
						const float fc[3] = { g_extLightFrame.fogFarColor.red, g_extLightFrame.fogFarColor.green, g_extLightFrame.fogFarColor.blue };
						std::memcpy(fp + 0x38, nc, sizeof(nc));
						std::memcpy(fp + 0x44, fc, sizeof(fc));
						std::memcpy(fp + 0x50, &g_extLightFrame.fogNear, sizeof(float));
						std::memcpy(fp + 0x54, &g_extLightFrame.fogFar, sizeof(float));
						std::memcpy(fp + 0x84, &g_extLightFrame.fogPower, sizeof(float));
						std::memcpy(fp + 0x88, &g_extLightFrame.fogMax, sizeof(float));
						swappedFog = true;
					}
				}
				if (swappedAmb || swappedSun || swappedFog) {
					++g_stats.extLightSwaps;
				}
			}

			~ScopedExteriorLightingSwap() noexcept
			{
				if (swappedFog && fogPtr) {
					std::memcpy(fogPtr + 0x38, savedFogNearCol, sizeof(savedFogNearCol));
					std::memcpy(fogPtr + 0x44, savedFogFarCol, sizeof(savedFogFarCol));
					std::memcpy(fogPtr + 0x50, &savedFogNear, sizeof(float));
					std::memcpy(fogPtr + 0x54, &savedFogFar, sizeof(float));
					std::memcpy(fogPtr + 0x84, &savedFogPower, sizeof(float));
					std::memcpy(fogPtr + 0x88, &savedFogMax, sizeof(float));
				}
				if (swappedSunScale && sunScalePtr) {
					*sunScalePtr = savedSunScale;
				}
				if (swappedSun && sunNi) {
					auto& rt = sunNi->GetLightRuntimeData();
					rt.diffuse = savedDiffuse;
					rt.fade = savedFade;
					sunNi->world.rotate = savedRotate;
					constexpr std::uintptr_t kOffWorldDir = 0x140;
					*reinterpret_cast<RE::NiPoint3*>(reinterpret_cast<std::byte*>(sunNi) + kOffWorldDir) = savedWorldDir;
				}
				if (swappedAmb && ambPtr) {
					std::memcpy(ambPtr, savedAmb.data(), sizeof(savedAmb));
				}
			}
		};

		// F5: doorway clip-plane self check. Tracks cut, leftOut, and whole across each window so
		// dense interiors where most distant meshes are cleanly culled (`leftOut`) do not falsely trip
		// auto-fallback just because only a few near-doorway sub-passes fall `whole` inside the cone.
		constexpr std::uint64_t kHealthWindowSamples = 2048;

		struct ClipHealth
		{
			std::atomic<std::uint64_t> cut{ 0 };
			std::atomic<std::uint64_t> leftOut{ 0 };
			std::atomic<std::uint64_t> whole{ 0 };
			std::atomic<bool>          autoDisabled{ false };
			std::atomic<std::uint32_t> badWindows{ 0 };
		} g_health;

		void ResetClipHealthWindow() noexcept
		{
			g_health.cut.store(0, std::memory_order_relaxed);
			g_health.leftOut.store(0, std::memory_order_relaxed);
			g_health.whole.store(0, std::memory_order_relaxed);
			g_health.badWindows.store(0, std::memory_order_relaxed);
		}

		void EvaluateClipHealth() noexcept
		{
			const auto& cfg = Config::Get();
			if (!cfg.autoFallbackClipMask || g_health.autoDisabled.load(std::memory_order_relaxed)) {
				return;
			}
			const std::uint64_t cut = g_health.cut.load(std::memory_order_relaxed);
			const std::uint64_t leftOut = g_health.leftOut.load(std::memory_order_relaxed);
			const std::uint64_t whole = g_health.whole.load(std::memory_order_relaxed);
			const std::uint64_t total = cut + leftOut + whole;
			if (total < kHealthWindowSamples) {
				return;
			}
			const double ratio = static_cast<double>(whole) / static_cast<double>(total);
			g_health.cut.store(0, std::memory_order_relaxed);
			g_health.leftOut.store(0, std::memory_order_relaxed);
			g_health.whole.store(0, std::memory_order_relaxed);

			if (ratio <= static_cast<double>(cfg.clipAutoFallbackRatio) || cut > 0 || leftOut > 0) {
				g_health.badWindows.store(0, std::memory_order_relaxed);
				return;
			}
			const std::uint32_t bad = g_health.badWindows.fetch_add(1, std::memory_order_relaxed) + 1u;
			if (bad < cfg.clipAutoFallbackWindows) {
				logger::info("[NativeMask] clip health window suspicious: whole={} cut={} leftOut={} ratio={:.2f} > {:.2f} ({}/{})",
					whole, cut, leftOut, ratio, cfg.clipAutoFallbackRatio, bad, cfg.clipAutoFallbackWindows);
				return;
			}
			g_health.autoDisabled.store(true, std::memory_order_relaxed);
			logger::warn("[NativeMask] AUTO-FALLBACK: doorway clip planes look ineffective (whole={} cut={} leftOut={} ratio={:.2f} > {:.2f} over {} consecutive windows); native clip mask disabled for this doorway (equivalent to bNativeClipMask=0)",
				whole, cut, leftOut, ratio, cfg.clipAutoFallbackRatio, bad);
		}

		// F9: RendererShadowState::viewProjMat transforms CAMERA-RELATIVE coordinates (P - posAdjust).
		// Skyrim stores it in DirectXMath row-vector order (clip = v * M, i.e. matrix[j*4 + i]), while
		// some ports/shaders express it transposed (clip = M * v, i.e. matrix[i*4 + j]). Both are probed at
		// runtime against the projection-centre (w == 0 at P == posAdjust) and unit w-gradient invariants.
		enum class MatConvention : std::uint8_t
		{
			kUnknown = 0,
			kRowVector = 1,     // clip = (P - eye) * M, matrix[j*4 + i]
			kColumnVector = 2   // clip = M * (P - eye), matrix[i*4 + j]
		};

		std::atomic<bool> g_resetClipTransform{ true };

		struct ClipTransform
		{
			float         matrix[16]{};
			float         eye[3]{};
			MatConvention convention = MatConvention::kUnknown;
			bool          valid = false;
			bool          verified = false;
			bool          logged = false;
		} g_clipTransform;

		[[nodiscard]] std::array<double, 4> TransformPoint(MatConvention a_conv, const RE::NiPoint3& a_p) noexcept
		{
			const double v[4] = {
				static_cast<double>(a_p.x) - static_cast<double>(g_clipTransform.eye[0]),
				static_cast<double>(a_p.y) - static_cast<double>(g_clipTransform.eye[1]),
				static_cast<double>(a_p.z) - static_cast<double>(g_clipTransform.eye[2]),
				1.0
			};
			std::array<double, 4> out{};
			for (int i = 0; i < 4; ++i) {
				double sum = 0.0;
				for (int j = 0; j < 4; ++j) {
					const double e = (a_conv == MatConvention::kRowVector)
						? static_cast<double>(g_clipTransform.matrix[j * 4 + i])
						: static_cast<double>(g_clipTransform.matrix[i * 4 + j]);
					sum += e * v[j];
				}
				out[i] = sum;
			}
			return out;
		}

		[[nodiscard]] double Det3(const double a_m[3][3]) noexcept
		{
			return a_m[0][0] * (a_m[1][1] * a_m[2][2] - a_m[1][2] * a_m[2][1]) -
			       a_m[0][1] * (a_m[1][0] * a_m[2][2] - a_m[1][2] * a_m[2][0]) +
			       a_m[0][2] * (a_m[1][0] * a_m[2][1] - a_m[1][1] * a_m[2][0]);
		}

		// Homogeneous hyperplane through three clip-space points (the 4D cross product).
		[[nodiscard]] std::array<double, 4> PlaneFromClipPoints(const std::array<double, 4>& a,
			const std::array<double, 4>& b, const std::array<double, 4>& c) noexcept
		{
			std::array<double, 4> l{};
			for (int i = 0; i < 4; ++i) {
				double m[3][3]{};
				int    r = 0;
				for (int j = 0; j < 4; ++j) {
					if (j == i) {
						continue;
					}
					m[r][0] = a[j];
					m[r][1] = b[j];
					m[r][2] = c[j];
					++r;
				}
				const double d = Det3(m);
				l[i] = (i % 2 == 0) ? d : -d;
			}
			return l;
		}

		// Scores a convention by how well it explains the camera-relative perspective projection:
		// 1) The eye (v == 0) must project to w == 0.
		// 2) The spatial gradient of clip.w must have unit length (||camForward|| == 1; transposed is ~near).
		// 3) The doorway centre should project in front of the camera and onto the screen.
		[[nodiscard]] int ConventionScore(MatConvention a_conv, const RE::NiPoint3& a_eye, const RE::NiPoint3& a_center) noexcept
		{
			const auto e = TransformPoint(a_conv, a_eye);
			const auto c = TransformPoint(a_conv, a_center);
			const double gx = (a_conv == MatConvention::kRowVector) ? g_clipTransform.matrix[3] : g_clipTransform.matrix[12];
			const double gy = (a_conv == MatConvention::kRowVector) ? g_clipTransform.matrix[7] : g_clipTransform.matrix[13];
			const double gz = (a_conv == MatConvention::kRowVector) ? g_clipTransform.matrix[11] : g_clipTransform.matrix[14];
			const double gradLen = std::sqrt(gx * gx + gy * gy + gz * gz);
			int          score = 0;
			if (std::abs(e[3]) < 0.05) {
				score += 4;
			}
			if (std::abs(gradLen - 1.0) < 0.05) {
				score += 8;
			}
			if (c[3] > 1e-3) {
				score += 2;
				const double nx = c[0] / c[3];
				const double ny = c[1] / c[3];
				const double nz = c[2] / c[3];
				if (std::abs(nx) <= 1.3 && std::abs(ny) <= 1.3) {
					score += 2;
				}
				if (nz >= -0.1 && nz <= 1.1) {
					score += 1;
				}
			}
			return score;
		}

		// Kept for reference/debugging: the point-based clip planes no longer need the inverse.
		[[maybe_unused]] bool Invert4x4(const double a_m[16], double a_out[16]) noexcept
		{
			double inv[16]{};
			inv[0] = a_m[5] * a_m[10] * a_m[15] - a_m[5] * a_m[11] * a_m[14] - a_m[9] * a_m[6] * a_m[15] + a_m[9] * a_m[7] * a_m[14] + a_m[13] * a_m[6] * a_m[11] - a_m[13] * a_m[7] * a_m[10];
			inv[4] = -a_m[4] * a_m[10] * a_m[15] + a_m[4] * a_m[11] * a_m[14] + a_m[8] * a_m[6] * a_m[15] - a_m[8] * a_m[7] * a_m[14] - a_m[12] * a_m[6] * a_m[11] + a_m[12] * a_m[7] * a_m[10];
			inv[8] = a_m[4] * a_m[9] * a_m[15] - a_m[4] * a_m[11] * a_m[13] - a_m[8] * a_m[5] * a_m[15] + a_m[8] * a_m[7] * a_m[13] + a_m[12] * a_m[5] * a_m[11] - a_m[12] * a_m[7] * a_m[9];
			inv[12] = -a_m[4] * a_m[9] * a_m[14] + a_m[4] * a_m[10] * a_m[13] + a_m[8] * a_m[5] * a_m[14] - a_m[8] * a_m[6] * a_m[13] - a_m[12] * a_m[5] * a_m[10] + a_m[12] * a_m[6] * a_m[9];
			inv[1] = -a_m[1] * a_m[10] * a_m[15] + a_m[1] * a_m[11] * a_m[14] + a_m[9] * a_m[2] * a_m[15] - a_m[9] * a_m[3] * a_m[14] - a_m[13] * a_m[2] * a_m[11] + a_m[13] * a_m[3] * a_m[10];
			inv[5] = a_m[0] * a_m[10] * a_m[15] - a_m[0] * a_m[11] * a_m[14] - a_m[8] * a_m[2] * a_m[15] + a_m[8] * a_m[3] * a_m[14] + a_m[12] * a_m[2] * a_m[11] - a_m[12] * a_m[3] * a_m[10];
			inv[9] = -a_m[0] * a_m[9] * a_m[15] + a_m[0] * a_m[11] * a_m[13] + a_m[8] * a_m[1] * a_m[15] - a_m[8] * a_m[3] * a_m[13] - a_m[12] * a_m[1] * a_m[11] + a_m[12] * a_m[3] * a_m[9];
			inv[13] = a_m[0] * a_m[9] * a_m[14] - a_m[0] * a_m[10] * a_m[13] - a_m[8] * a_m[1] * a_m[14] + a_m[8] * a_m[2] * a_m[13] + a_m[12] * a_m[1] * a_m[10] - a_m[12] * a_m[2] * a_m[9];
			inv[2] = a_m[1] * a_m[6] * a_m[15] - a_m[1] * a_m[7] * a_m[14] - a_m[5] * a_m[2] * a_m[15] + a_m[5] * a_m[3] * a_m[14] + a_m[13] * a_m[2] * a_m[7] - a_m[13] * a_m[3] * a_m[6];
			inv[6] = -a_m[0] * a_m[6] * a_m[15] + a_m[0] * a_m[7] * a_m[14] + a_m[4] * a_m[2] * a_m[15] - a_m[4] * a_m[3] * a_m[14] - a_m[12] * a_m[2] * a_m[7] + a_m[12] * a_m[3] * a_m[6];
			inv[10] = a_m[0] * a_m[5] * a_m[15] - a_m[0] * a_m[7] * a_m[13] - a_m[4] * a_m[1] * a_m[15] + a_m[4] * a_m[3] * a_m[13] + a_m[12] * a_m[1] * a_m[7] - a_m[12] * a_m[3] * a_m[5];
			inv[14] = -a_m[0] * a_m[5] * a_m[14] + a_m[0] * a_m[6] * a_m[13] + a_m[4] * a_m[1] * a_m[14] - a_m[4] * a_m[2] * a_m[13] - a_m[12] * a_m[1] * a_m[6] + a_m[12] * a_m[2] * a_m[5];
			inv[3] = -a_m[1] * a_m[6] * a_m[11] + a_m[1] * a_m[7] * a_m[10] + a_m[5] * a_m[2] * a_m[11] - a_m[5] * a_m[3] * a_m[10] - a_m[9] * a_m[2] * a_m[7] + a_m[9] * a_m[3] * a_m[6];
			inv[7] = a_m[0] * a_m[6] * a_m[11] - a_m[0] * a_m[7] * a_m[10] - a_m[4] * a_m[2] * a_m[11] + a_m[4] * a_m[3] * a_m[10] + a_m[8] * a_m[2] * a_m[7] - a_m[8] * a_m[3] * a_m[6];
			inv[11] = -a_m[0] * a_m[5] * a_m[11] + a_m[0] * a_m[7] * a_m[9] + a_m[4] * a_m[1] * a_m[11] - a_m[4] * a_m[3] * a_m[9] - a_m[8] * a_m[1] * a_m[7] + a_m[8] * a_m[3] * a_m[5];
			inv[15] = a_m[0] * a_m[5] * a_m[10] - a_m[0] * a_m[6] * a_m[9] - a_m[4] * a_m[1] * a_m[10] + a_m[4] * a_m[2] * a_m[9] + a_m[8] * a_m[1] * a_m[6] - a_m[8] * a_m[2] * a_m[5];
			const double det = a_m[0] * inv[0] + a_m[1] * inv[4] + a_m[2] * inv[8] + a_m[3] * inv[12];
			if (std::abs(det) < 1e-30) {
				return false;
			}
			for (int i = 0; i < 16; ++i) {
				a_out[i] = inv[i] / det;
			}
			return true;
		}

		// F9: refreshes the cached view-projection matrix and resolves its layout convention from the scene.
		// Returns false when the clip planes cannot be trusted, in which case the caller must not clip at all.
		bool UpdateClipTransform(const DoorwayMaskSpec& a_door) noexcept
		{
			const float*       m = CurrentViewProjMat();
			const RE::NiPoint3 eye = CurrentPosAdjust();
			if (!m) {
				g_clipTransform.valid = false;
				return false;
			}
			if (g_resetClipTransform.exchange(false, std::memory_order_acq_rel)) {
				g_clipTransform.valid = false;
				g_clipTransform.logged = false;
			}
			const float e[3] = { eye.x, eye.y, eye.z };
			if (g_clipTransform.valid &&
			    std::memcmp(g_clipTransform.matrix, m, sizeof(g_clipTransform.matrix)) == 0 &&
			    std::memcmp(g_clipTransform.eye, e, sizeof(e)) == 0) {
				return g_clipTransform.verified;
			}
			std::memcpy(g_clipTransform.matrix, m, sizeof(g_clipTransform.matrix));
			std::memcpy(g_clipTransform.eye, e, sizeof(e));
			g_clipTransform.valid = true;

			const auto wRow = TransformPoint(MatConvention::kRowVector, eye)[3];
			const auto wCol = TransformPoint(MatConvention::kColumnVector, eye)[3];
			const bool eyeOk = std::abs(wRow) < 0.05 && std::abs(wCol) < 0.05;
			const int  scoreRow = ConventionScore(MatConvention::kRowVector, eye, a_door.center);
			const int  scoreCol = ConventionScore(MatConvention::kColumnVector, eye, a_door.center);

			const MatConvention picked = (scoreRow >= scoreCol) ? MatConvention::kRowVector : MatConvention::kColumnVector;
			const bool          verified = eyeOk && (std::max(scoreRow, scoreCol) >= 8 || scoreRow != scoreCol);

			const bool changed = (picked != g_clipTransform.convention) || (verified != g_clipTransform.verified);
			g_clipTransform.convention = picked;
			g_clipTransform.verified = verified;
			if (changed || !g_clipTransform.logged) {
				g_clipTransform.logged = true;
				logger::info("[NativeMask] viewProj convention {} (score row={} col={}, eyeW={:.4f}) verified={}",
					picked == MatConvention::kRowVector ? "row-vector" : "column-vector",
					scoreRow, scoreCol, wRow, verified);
				if (!verified) {
					logger::warn("[NativeMask] clip planes untrusted (posAdjust/viewProj invariant failed); doorway mask disabled");
				}
			}
			return verified;
		}

		// F9: rebuilds every clip-space plane from three world points on it, oriented by `insideRef` (strictly
		// on the unflipped kept side). This is convention-agnostic and aligns clip-space signs for both sides.
		bool SetPiece(Piece& a_piece, const WorldPlane* a_planes, int a_count) noexcept
		{
			bool valid = true;
			for (int i = 0; i < kPlanesPerPiece; ++i) {
				if (i >= a_count) {
					a_piece.planes[i][0] = a_piece.planes[i][1] = a_piece.planes[i][2] = 0.0f;
					a_piece.planes[i][3] = 1.0f;
					continue;
				}
				const auto& wp = a_planes[i];
				const auto  p0 = TransformPoint(g_clipTransform.convention, wp.pts[0]);
				const auto  p1 = TransformPoint(g_clipTransform.convention, wp.pts[1]);
				const auto  p2 = TransformPoint(g_clipTransform.convention, wp.pts[2]);
				const auto  l = PlaneFromClipPoints(p0, p1, p2);
				const double len2 = l[0] * l[0] + l[1] * l[1] + l[2] * l[2] + l[3] * l[3];
				if (len2 < 1e-20) {
					valid = false;
					// Degenerate (collinear clip points): keep everything instead of clipping at random.
					a_piece.planes[i][0] = a_piece.planes[i][1] = a_piece.planes[i][2] = 0.0f;
					a_piece.planes[i][3] = 1.0f;
					continue;
				}
				const double invLen = 1.0 / std::sqrt(len2);
				const auto   c = TransformPoint(g_clipTransform.convention, wp.insideRef);
				const double side = l[0] * c[0] + l[1] * c[1] + l[2] * c[2] + l[3] * c[3];
				if (!std::isfinite(side) || !std::isfinite(len2) || side == 0.0) valid = false;
				const bool   wantPositive = !wp.flip;
				const double sign = ((side >= 0.0) == wantPositive) ? invLen : -invLen;
				for (int k = 0; k < 4; ++k) {
					a_piece.planes[i][k] = static_cast<float>(sign * l[k]);
				}
			}
			return valid;
		}

		[[nodiscard]] bool IsPlausibleMainViewport(const D3D11_VIEWPORT& a_vp, UINT a_rtWidth, UINT a_rtHeight) noexcept
		{
			if (a_rtWidth == 0 || a_rtHeight == 0 ||
			    !std::isfinite(a_vp.Width) || !std::isfinite(a_vp.Height) ||
			    !std::isfinite(a_vp.TopLeftX) || !std::isfinite(a_vp.TopLeftY)) {
				return false;
			}
			if (a_vp.Width < 64.0f || a_vp.Height < 64.0f ||
			    std::abs(a_vp.TopLeftX) > 0.5f || std::abs(a_vp.TopLeftY) > 0.5f) {
				return false;
			}
			const float rtW = static_cast<float>(a_rtWidth);
			const float rtH = static_cast<float>(a_rtHeight);
			if (a_vp.Width > rtW + 0.5f || a_vp.Height > rtH + 0.5f) {
				return false;
			}
			// Dynamic Resolution / DLSS / FSR / XeSS preserve screen aspect ratio and stay >= 25% scale,
			// whereas offscreen reflection/cubemap passes (e.g. Open Shaders DynamicCubemaps 512x512) are 1:1 square.
			if (a_vp.Width * 4.25f < rtW || a_vp.Height * 4.25f < rtH) {
				return false;
			}
			const float vpAspect = a_vp.Width / a_vp.Height;
			const float rtAspect = rtW / rtH;
			if (std::abs(vpAspect - rtAspect) > 0.08f * rtAspect) {
				return false;
			}
			return true;
		}

		// Verifies on the D3D11 immediate context that the currently bound render targets actually belong to the
		// main world buffer rather than an offscreen pass (such as Open Shaders DynamicCubemaps 512x512) that calls
		// ID3D11DeviceContext::OMSetRenderTargets directly without updating RendererShadowState::depthStencil.
		[[nodiscard]] bool IsMainTargetBoundOnContext(bool a_requireMainDSV = false) noexcept
		{
			auto* data = RE::BSGraphics::Renderer::GetRendererData();
			if (!data) {
				return false;
			}
			auto* ctx = reinterpret_cast<ID3D11DeviceContext*>(data->context);
			auto* mainTex2D = reinterpret_cast<ID3D11Texture2D*>(
				data->depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture);
			auto* mainRes = reinterpret_cast<ID3D11Resource*>(mainTex2D);
			if (!ctx || !mainTex2D) {
				return false;
			}
			if (mainRes != g_cachedMainDSTex || g_cachedMainDSWidth == 0 || g_cachedMainDSHeight == 0) {
				D3D11_TEXTURE2D_DESC mainDesc{};
				mainTex2D->GetDesc(&mainDesc);
				g_cachedMainDSTex = mainRes;
				g_cachedMainDSWidth = mainDesc.Width;
				g_cachedMainDSHeight = mainDesc.Height;
				g_cachedBoundDSV = nullptr;
				g_cachedDSVMatchesMain = false;
			}

			ID3D11DepthStencilView* boundDSV = nullptr;
			ctx->OMGetRenderTargets(0, nullptr, &boundDSV);
			if (boundDSV) {
				if (boundDSV == g_cachedBoundDSV) {
					const bool match = g_cachedDSVMatchesMain;
					boundDSV->Release();
					return match;
				}
				ID3D11Resource* dsvRes = nullptr;
				boundDSV->GetResource(&dsvRes);
				const bool match = (dsvRes != nullptr && dsvRes == mainRes);
				if (dsvRes) {
					dsvRes->Release();
				}
				g_cachedBoundDSV = boundDSV;
				g_cachedDSVMatchesMain = match;
				boundDSV->Release();
				return match;
			}

			if (a_requireMainDSV || g_cachedMainDSWidth == 0 || g_cachedMainDSHeight == 0) {
				return false;
			}

			// Fallback for any DSV-less main-screen transparent/effect sub-pass: require RTV[0] to be a 2D single-slice
			// non-cubemap render target matching mainDS dimensions.
			ID3D11RenderTargetView* boundRTV = nullptr;
			ctx->OMGetRenderTargets(1, &boundRTV, nullptr);
			if (!boundRTV) {
				return false;
			}
			ID3D11Resource* rtvRes = nullptr;
			boundRTV->GetResource(&rtvRes);
			boundRTV->Release();
			if (!rtvRes) {
				return false;
			}
			ID3D11Texture2D* rtvTex = nullptr;
			const HRESULT    hr = rtvRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&rtvTex));
			rtvRes->Release();
			if (FAILED(hr) || !rtvTex) {
				return false;
			}
			D3D11_TEXTURE2D_DESC rtvDesc{};
			rtvTex->GetDesc(&rtvDesc);
			rtvTex->Release();
			return rtvDesc.Width == g_cachedMainDSWidth &&
			       rtvDesc.Height == g_cachedMainDSHeight &&
			       rtvDesc.ArraySize == 1 &&
			       (rtvDesc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) == 0;
		}

		[[nodiscard]] bool InWorldPass() noexcept
		{
			if (CurrentDepthStencil() != RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN) {
				return false;
			}
			auto* accum = ActiveShadowSceneNode();
			auto* world = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			if (!accum || !world || accum != world) {
				return false;
			}
			return IsMainTargetBoundOnContext(false);
		}

		[[nodiscard]] bool IsUnderSubtree(const RE::NiAVObject* a_obj, const RE::NiAVObject* a_root) noexcept
		{
			if (!a_obj || !a_root) {
				return false;
			}
			for (const RE::NiAVObject* p = a_obj; p; p = p->parent) {
				if (p == a_root) {
					return true;
				}
			}
			return false;
		}

		[[nodiscard]] bool IsPlayerShape(const RE::NiAVObject* a_obj) noexcept
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player || !a_obj) {
				return false;
			}
			return IsUnderSubtree(a_obj, player->Get3D(false)) || IsUnderSubtree(a_obj, player->Get3D(true));
		}

		[[nodiscard]] bool IsMergedShape(const RE::NiAVObject* a_obj, const RE::NiAVObject* a_mergedRoot) noexcept
		{
			return IsUnderSubtree(a_obj, a_mergedRoot);
		}

		// Only the setup thread may attribute an existing Draw* call to this pass.
		thread_local GatePreview::Ticket g_previewDraw{};

		void PlanMerged(const RE::BSRenderPass* a_pass, bool distant)
		{
			std::optional<DoorwayMaskSpec> door;
			{
				std::scoped_lock lock(g_stateLock);
				door = g_door;
			}
			if (!door || !door->mergedRoot || !InWorldPass()) {
				return;
			}
			auto* geo = a_pass->geometry;
			if (IsPlayerShape(geo) || DoorGeometry::IsExemptDoorLeaf(geo)) {
				return;
			}

			const bool mergedSpace = IsMergedShape(geo, door->mergedRoot);
			WorldPlane planes[kPlanesPerPiece]{};
			if (!BuildDoorwayPlanes(*door, CurrentPosAdjust(), planes)) {
				return;
			}
			// F9: never clip with a matrix layout we could not verify.
			if (!UpdateClipTransform(*door)) {
				return;
			}

			// These tiles can straddle the near grid. Keep all four original
			// aperture edges. A fifth plane beyond the opening at the front row
			// excludes near cells. Require a valid clipped pass even for a whole tile.
			if (distant) {
				if (!mergedSpace || !door->distantRoot || geo->parent != door->distantRoot) return;
				auto& front = planes[0];
				const auto& n = door->distantNormal;
				const auto& p = door->distantPoint;
				const auto offset = p - CurrentPosAdjust();
				if (!(offset.x * n.x + offset.y * n.y > 1.0f)) return;
				front.plane = PlaneThrough(p, n);
				front.pts[0] = p;
				front.pts[1] = p + RE::NiPoint3{ -n.y, n.x, 0.0f } * 1024.0f;
				front.pts[2] = p + RE::NiPoint3{ 0.0f, 0.0f, 1024.0f };
				front.insideRef = p + n * 256.0f;
				if (!SetPiece(g_job.piece[0], planes, kPlanesPerPiece)) return;
				g_job.pieces = 1;
				g_job.active = true;
				return;
			}

			const auto& bound = geo->worldBound;
			Side        sides[kPlanesPerPiece]{};
			bool        clear = false;   // wholly outside X
			bool        within = true;   // wholly inside X
			for (int i = 0; i < kPlanesPerPiece; ++i) {
				sides[i] = SideOf(planes[i].plane, bound);
				clear |= (sides[i] == Side::kOutside);
				within &= (sides[i] == Side::kInside);
			}

			if (GatePreview::trace.Active()) {
				using namespace GatePreview;
				const auto sample = trace.Find(reinterpret_cast<std::uintptr_t>(geo));
				if (sample) {
					if (!mergedSpace) trace.Mark(sample, OtherRoot);
					else if (clear) trace.Mark(sample, sides[0] == Side::kOutside ? Outside | Behind : Outside);
					else trace.Mark(sample, within ? Whole : Cross);
				}
			}
			if (mergedSpace) {
				// Merged room: keep strictly inside X
				if (clear) {
					g_job.active = g_job.skip = true;
					++g_stats.passesLeftOut;
					g_health.leftOut.fetch_add(1, std::memory_order_relaxed);
					EvaluateClipHealth();
					return;
				}
				if (within) {
					++g_stats.passesWhole;
					g_health.whole.fetch_add(1, std::memory_order_relaxed);
					EvaluateClipHealth();
					return;
				}
				g_job.active = true;
				g_job.pieces = 1;
				SetPiece(g_job.piece[0], planes, kPlanesPerPiece);
				++g_stats.passesCut;
				return;
			}

			// Host space: keep outside X (up to 5 disjoint convex pieces)
			if (clear) {
				return;
			}
			if (within) {
				g_job.active = g_job.skip = true;
				++g_stats.passesLeftOut;
				g_health.leftOut.fetch_add(1, std::memory_order_relaxed);
				EvaluateClipHealth();
				return;
			}
			g_job.active = true;
			g_job.pieces = 0;
			for (int k = 0; k < kPlanesPerPiece; ++k) {
				bool empty = (sides[k] == Side::kInside);
				for (int i = 0; i < k && !empty; ++i) {
					empty = (sides[i] == Side::kOutside);
				}
				if (empty) {
					continue;
				}
				WorldPlane piece[kPlanesPerPiece]{};
				for (int i = 0; i < k; ++i) {
					piece[i] = planes[i];
				}
				piece[k] = planes[k].Flipped();
				SetPiece(g_job.piece[g_job.pieces++], piece, k + 1);
			}
			if (g_job.pieces == 0) {
				g_job.skip = true;
			}
			++g_stats.passesCut;
		}

		// ---- Geometry Shader compilation cache ----

		struct Element
		{
			std::string                 name;
			UINT                        index = 0;
			UINT                        reg = 0;
			BYTE                        mask = 0;
			D3D_REGISTER_COMPONENT_TYPE type = D3D_REGISTER_COMPONENT_UNKNOWN;
			D3D_NAME                    systemValue = D3D_NAME_UNDEFINED;

			bool operator==(const Element& a_other) const
			{
				return _stricmp(name.c_str(), a_other.name.c_str()) == 0 &&
				       index == a_other.index && reg == a_other.reg &&
				       mask == a_other.mask && type == a_other.type;
			}
		};

		struct ShaderCompilerProcs
		{
			decltype(&::D3DCompile) compile = nullptr;
			decltype(&::D3DReflect) reflect = nullptr;
			bool                    attempted = false;
			bool                    loggedMissing = false;
		};

		const ShaderCompilerProcs& GetShaderCompilerProcs()
		{
			static ShaderCompilerProcs procs;
			static std::once_flag      once;
			std::call_once(once, [&]() {
				procs.attempted = true;
				static constexpr const char* kCandidates[] = {
					"d3dcompiler_47.dll",
					"d3dcompiler_46.dll"
				};
				for (const char* dll : kCandidates) {
					HMODULE mod = ::GetModuleHandleA(dll);
					if (!mod) {
						mod = ::LoadLibraryA(dll);
					}
					if (!mod) {
						continue;
					}
					auto* compileFn = reinterpret_cast<decltype(&::D3DCompile)>(::GetProcAddress(mod, "D3DCompile"));
					auto* reflectFn = reinterpret_cast<decltype(&::D3DReflect)>(::GetProcAddress(mod, "D3DReflect"));
					if (compileFn && reflectFn) {
						procs.compile = compileFn;
						procs.reflect = reflectFn;
						return;
					}
				}
			});
			if (!procs.compile && !procs.loggedMissing) {
				procs.loggedMissing = true;
				logger::warn("[NativeMask] d3dcompiler_47/46 not available; live doorway clip disabled");
			}
			return procs;
		}

		std::optional<std::vector<Element>> Signature(const void* a_bytecode, std::size_t a_size, bool a_output)
		{
			const auto& procs = GetShaderCompilerProcs();
			if (!procs.reflect) {
				return std::nullopt;
			}
			ID3D11ShaderReflection* refl = nullptr;
			if (FAILED(procs.reflect(a_bytecode, a_size, IID_ID3D11ShaderReflection, reinterpret_cast<void**>(&refl))) || !refl) {
				return std::nullopt;
			}
			D3D11_SHADER_DESC desc{};
			refl->GetDesc(&desc);
			std::vector<Element> elems;
			const UINT           count = a_output ? desc.OutputParameters : desc.InputParameters;
			for (UINT i = 0; i < count; ++i) {
				D3D11_SIGNATURE_PARAMETER_DESC p{};
				if (FAILED(a_output ? refl->GetOutputParameterDesc(i, &p) : refl->GetInputParameterDesc(i, &p))) {
					refl->Release();
					return std::nullopt;
				}
				if (p.Stream != 0) {
					continue;
				}
				elems.push_back({ p.SemanticName, p.SemanticIndex, p.Register, p.Mask, p.ComponentType, p.SystemValueType });
			}
			refl->Release();
			return elems;
		}

		std::string SignatureKey(const std::vector<Element>& a_elems)
		{
			std::string key;
			for (const auto& e : a_elems) {
				key += std::format("{}{}:{}:{:X}:{};", e.name, e.index, e.reg, e.mask, static_cast<int>(e.type));
			}
			return key;
		}

		struct GSAttribOverride
		{
			std::uint8_t mode = 0;  // 0 = pure linear, 1 = single reg, 2 = all partial(reg>1), 3 = all partial, 4 = odd partial(reg>1), 5 = even partial(reg>1)
			UINT         reg = 0;
			const char*  floatQual = "";
		};

		[[nodiscard]] std::unordered_map<UINT, int> ComputeRegComponentCounts(const std::vector<Element>& a_elems)
		{
			std::unordered_map<UINT, int> counts;
			for (const auto& e : a_elems) {
				counts[e.reg] += std::popcount(static_cast<unsigned>(e.mask));
			}
			return counts;
		}

		[[nodiscard]] bool ShouldApplyOverride(const Element& a_elem, int a_totalInReg, const GSAttribOverride& a_ov) noexcept
		{
			switch (a_ov.mode) {
			case 1:
				return a_elem.reg == a_ov.reg;
			case 2:
				return a_totalInReg < 4 && a_elem.reg > 1u;
			case 3:
				return a_totalInReg < 4;
			case 4:
				return a_totalInReg < 4 && a_elem.reg > 1u && (a_elem.reg & 1u) != 0u;
			case 5:
				return a_totalInReg < 4 && a_elem.reg > 1u && (a_elem.reg & 1u) == 0u;
			default:
				return false;
			}
		}

		std::optional<std::string> BuildGeometryShaderSource(std::vector<Element> a_elems, const GSAttribOverride& a_ov = {})
		{
			std::ranges::sort(a_elems, [](const Element& a, const Element& b) {
				return a.reg != b.reg ? a.reg < b.reg :
				                        std::countr_zero(static_cast<unsigned>(a.mask)) < std::countr_zero(static_cast<unsigned>(b.mask));
			});
			const auto  regComps = ComputeRegComponentCounts(a_elems);
			std::string members;
			std::string copies;
			int         posIdx = -1;
			for (int i = 0; i < static_cast<int>(a_elems.size()); ++i) {
				const auto& e = a_elems[i];
				const int   comps = std::popcount(static_cast<unsigned>(e.mask));
				if (comps == 0) {
					return std::nullopt;
				}
				const char* scalar = (e.type == D3D_REGISTER_COMPONENT_UINT32)  ? "uint" :
				                     (e.type == D3D_REGISTER_COMPONENT_SINT32)  ? "int" :
				                     (e.type == D3D_REGISTER_COMPONENT_FLOAT32) ? "float" :
				                                                                  nullptr;
				if (!scalar) {
					return std::nullopt;
				}
				std::string sem;
				switch (e.systemValue) {
				case D3D_NAME_UNDEFINED:
					sem = std::format("{}{}", e.name, e.index);
					break;
				case D3D_NAME_POSITION:
					sem = "SV_Position";
					posIdx = i;
					break;
				default:
					return std::nullopt;
				}
				const char* interpQual = "";
				if (e.type != D3D_REGISTER_COMPONENT_FLOAT32) {
					interpQual = "nointerpolation ";
				} else if (e.systemValue == D3D_NAME_UNDEFINED && a_ov.mode != 0) {
					const auto it = regComps.find(e.reg);
					const int  totalInReg = (it != regComps.end()) ? it->second : comps;
					if (ShouldApplyOverride(e, totalInReg, a_ov)) {
						interpQual = a_ov.floatQual ? a_ov.floatQual : "";
					}
				}
				members += std::format("\t{}{}{} f{} : {};\n",
					interpQual,
					scalar, comps == 1 ? std::string() : std::to_string(comps), i, sem);
				copies += std::format("\t\to.f{0} = input[i].f{0};\n", i);
			}
			if (posIdx < 0) {
				return std::nullopt;
			}
			return std::format(
				"cbuffer SeamlessClip : register(b0) {{ float4 SeamlessPlanes[{3}]; uint4 SeamlessPieces; }};\n"
				"struct V {{\n{0}}};\n"
				"struct G {{\n{0}\tfloat4 seamlessClip0 : SV_ClipDistance0;\n\tfloat seamlessClip1 : SV_ClipDistance1;\n}};\n"
				"[instance({4})]\n"
				"[maxvertexcount(3)]\n"
				"void main(triangle V input[3], uint k : SV_GSInstanceID, inout TriangleStream<G> stream) {{\n"
				"\tif (k >= SeamlessPieces.x) return;\n"
				"\tuint b = k * {5};\n"
				"\t[unroll] for (uint i = 0; i < 3; ++i) {{\n"
				"\t\tG o;\n{1}"
				"\t\tfloat4 p = input[i].f{2};\n"
				"\t\to.seamlessClip0 = float4(dot(SeamlessPlanes[b], p), dot(SeamlessPlanes[b + 1], p), dot(SeamlessPlanes[b + 2], p), dot(SeamlessPlanes[b + 3], p));\n"
				"\t\to.seamlessClip1 = dot(SeamlessPlanes[b + 4], p);\n"
				"\t\tstream.Append(o);\n"
				"\t}}\n"
				"}}\n",
				members, copies, posIdx, kMaxPieces * kPlanesPerPiece, kMaxPieces, kPlanesPerPiece);
		}

		// ---- Live ID3D11VertexShader bytecode capture ----
		// Community Shaders / Open Shaders replaces BSGraphics::VertexShader::shader (+0x08) while
		// leaving rawBytecode (+0x68) untouched with vanilla bytecode. Keying GS generation off the
		// live ID3D11VertexShader* bound on the context ensures GS input/output signatures match the
		// active VS -> PS contract (preserving PreviousWorldPosition / FogParam / ModelPosition / etc.).
		struct CapturedVS
		{
			std::uint64_t                       gen = 0;
			std::vector<std::uint8_t>           bytecode;
			bool                                reflected = false;
			std::optional<std::vector<Element>> outputs;
		};

		std::shared_mutex                           g_capturedLock;
		std::unordered_map<const void*, CapturedVS> g_capturedVS;
		std::atomic<std::uint64_t>                  g_nextVSGen{ 1 };
		std::atomic<bool>                           g_captureActive{ true };

		using CreateVertexShader_t = HRESULT(STDMETHODCALLTYPE*)(
			ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
		using D3D11CreateDeviceAndSwapChain_t = HRESULT(WINAPI*)(
			IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
			const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
		using D3D11CreateDevice_t = HRESULT(WINAPI*)(
			IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
			ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

		constexpr std::size_t kCreateVertexShaderSlot = 12;

		struct DeviceTable
		{
			void**               slots = nullptr;
			CreateVertexShader_t createVertexShader = nullptr;
		};
		std::mutex              g_deviceLock;
		std::deque<DeviceTable> g_deviceTables;

		D3D11CreateDeviceAndSwapChain_t g_origCreateDevAndSwapChain = nullptr;
		D3D11CreateDevice_t             g_origCreateDev = nullptr;

		HRESULT STDMETHODCALLTYPE CreateVertexShaderHook(
			ID3D11Device*        a_dev,
			const void*          a_bytecode,
			SIZE_T               a_len,
			ID3D11ClassLinkage*  a_linkage,
			ID3D11VertexShader** a_outVS)
		{
			CreateVertexShader_t orig = nullptr;
			{
				std::scoped_lock lock(g_deviceLock);
				auto**           slots = a_dev ? *reinterpret_cast<void***>(a_dev) : nullptr;
				for (const auto& t : g_deviceTables) {
					if (t.slots == slots) {
						orig = t.createVertexShader;
						break;
					}
				}
				if (!orig && !g_deviceTables.empty()) {
					orig = g_deviceTables.front().createVertexShader;
				}
			}
			if (!orig) {
				return E_FAIL;
			}
			const HRESULT hr = orig(a_dev, a_bytecode, a_len, a_linkage, a_outVS);
			if (SUCCEEDED(hr) && a_outVS && *a_outVS &&
			    g_captureActive.load(std::memory_order_relaxed) &&
			    a_bytecode && a_len > 16 && a_len < 4u * 1024u * 1024u &&
			    std::memcmp(a_bytecode, "DXBC", 4) == 0) {
				CapturedVS entry;
				entry.gen = g_nextVSGen.fetch_add(1, std::memory_order_relaxed);
				entry.bytecode.resize(a_len);
				std::memcpy(entry.bytecode.data(), a_bytecode, a_len);
				std::unique_lock lock(g_capturedLock);
				g_capturedVS.insert_or_assign(*a_outVS, std::move(entry));
			}
			return hr;
		}

		void HookDeviceCreateVertexShader(ID3D11Device* a_dev)
		{
			if (!a_dev) {
				return;
			}
			std::scoped_lock lock(g_deviceLock);
			auto**           slots = *reinterpret_cast<void***>(a_dev);
			if (!slots || slots[kCreateVertexShaderSlot] == reinterpret_cast<void*>(&CreateVertexShaderHook)) {
				return;
			}
			DeviceTable* found = nullptr;
			for (auto& t : g_deviceTables) {
				if (t.slots == slots) {
					found = &t;
					break;
				}
			}
			if (!found) {
				found = &g_deviceTables.emplace_back();
				found->slots = slots;
			}
			found->createVertexShader = reinterpret_cast<CreateVertexShader_t>(slots[kCreateVertexShaderSlot]);
			REL::safe_write(reinterpret_cast<std::uintptr_t>(&slots[kCreateVertexShaderSlot]),
				reinterpret_cast<std::uintptr_t>(&CreateVertexShaderHook));
			static std::atomic<bool> s_loggedDevHook{ false };
			if (!s_loggedDevHook.exchange(true, std::memory_order_relaxed)) {
				logger::info("[NativeMask] Hooked ID3D11Device::CreateVertexShader (dev=0x{:X})",
					reinterpret_cast<std::uintptr_t>(a_dev));
			}
		}

		HRESULT WINAPI D3D11CreateDeviceAndSwapChainHook(
			IDXGIAdapter*               a_adapter,
			D3D_DRIVER_TYPE             a_driverType,
			HMODULE                     a_software,
			UINT                        a_flags,
			const D3D_FEATURE_LEVEL*    a_featureLevels,
			UINT                        a_numFeatureLevels,
			UINT                        a_sdkVersion,
			const DXGI_SWAP_CHAIN_DESC* a_swapChainDesc,
			IDXGISwapChain**            a_outSwapChain,
			ID3D11Device**              a_outDevice,
			D3D_FEATURE_LEVEL*          a_outFeatureLevel,
			ID3D11DeviceContext**       a_outContext)
		{
			const HRESULT hr = g_origCreateDevAndSwapChain(
				a_adapter, a_driverType, a_software, a_flags, a_featureLevels, a_numFeatureLevels,
				a_sdkVersion, a_swapChainDesc, a_outSwapChain, a_outDevice, a_outFeatureLevel, a_outContext);
			if (SUCCEEDED(hr) && a_outDevice && *a_outDevice) {
				HookDeviceCreateVertexShader(*a_outDevice);
			}
			return hr;
		}

		HRESULT WINAPI D3D11CreateDeviceHook(
			IDXGIAdapter*            a_adapter,
			D3D_DRIVER_TYPE          a_driverType,
			HMODULE                  a_software,
			UINT                     a_flags,
			const D3D_FEATURE_LEVEL* a_featureLevels,
			UINT                     a_numFeatureLevels,
			UINT                     a_sdkVersion,
			ID3D11Device**           a_outDevice,
			D3D_FEATURE_LEVEL*       a_outFeatureLevel,
			ID3D11DeviceContext**    a_outContext)
		{
			const HRESULT hr = g_origCreateDev(
				a_adapter, a_driverType, a_software, a_flags, a_featureLevels, a_numFeatureLevels,
				a_sdkVersion, a_outDevice, a_outFeatureLevel, a_outContext);
			if (SUCCEEDED(hr) && a_outDevice && *a_outDevice) {
				HookDeviceCreateVertexShader(*a_outDevice);
			}
			return hr;
		}

		template <class Fn>
		bool PatchModuleIAT(HMODULE a_mod, const char* a_dllName, const char* a_funcName, Fn a_hook, Fn& a_orig)
		{
			if (!a_mod) {
				return false;
			}
			auto* base = reinterpret_cast<std::byte*>(a_mod);
			auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew >= 0x10000) {
				return false;
			}
			auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
			if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
				return false;
			}
			const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			if (dir.VirtualAddress == 0 || dir.Size == 0) {
				return false;
			}
			for (auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
			     desc->Name != 0; ++desc) {
				const char* dll = reinterpret_cast<const char*>(base + desc->Name);
				if (_stricmp(dll, a_dllName) != 0) {
					continue;
				}
				const auto* origThunk = reinterpret_cast<const IMAGE_THUNK_DATA64*>(
					base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
				auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
				for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
					if (IMAGE_SNAP_BY_ORDINAL64(origThunk->u1.Ordinal)) {
						continue;
					}
					const auto* imp = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
					if (std::strcmp(imp->Name, a_funcName) == 0) {
						if (iatThunk->u1.Function == reinterpret_cast<std::uintptr_t>(a_hook)) {
							return true;
						}
						a_orig = reinterpret_cast<Fn>(iatThunk->u1.Function);
						REL::safe_write(reinterpret_cast<std::uintptr_t>(&iatThunk->u1.Function),
							reinterpret_cast<std::uintptr_t>(a_hook));
						return true;
					}
				}
			}
			return false;
		}

		std::optional<std::vector<std::uint8_t>> LoadShaderCacheVSO(const char* a_shaderTypeName, std::uint32_t a_shaderID)
		{
			if (!a_shaderTypeName) {
				return std::nullopt;
			}
			const auto path = std::format("Data\\ShaderCache\\{}\\{:X}.vso", a_shaderTypeName, a_shaderID);
			HANDLE     h = ::CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
				nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (h == INVALID_HANDLE_VALUE) {
				return std::nullopt;
			}
			LARGE_INTEGER li{};
			if (!::GetFileSizeEx(h, &li) || li.QuadPart <= 16 || li.QuadPart >= 4LL * 1024LL * 1024LL) {
				::CloseHandle(h);
				return std::nullopt;
			}
			std::vector<std::uint8_t> buf(static_cast<std::size_t>(li.QuadPart));
			DWORD                     readBytes = 0;
			const BOOL                ok = ::ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &readBytes, nullptr);
			::CloseHandle(h);
			if (!ok || readBytes != buf.size() || std::memcmp(buf.data(), "DXBC", 4) != 0) {
				return std::nullopt;
			}
			return buf;
		}

		struct BoundVSCache
		{
			std::uint64_t         gen = 0;
			const void*           bsVs = nullptr;
			ID3D11GeometryShader* gs = nullptr;
		};

		struct ShaderCache
		{
			std::unordered_map<const void*, BoundVSCache>          byBoundVS;
			std::unordered_map<std::string, ID3D11GeometryShader*> bySignature;
		} g_shaders;

		ID3D11GeometryShader* CompileGS(const std::vector<Element>& a_outputs)
		{
			const auto& procs = GetShaderCompilerProcs();
			if (!procs.compile) {
				return nullptr;
			}
			auto       sorted = a_outputs;
			const auto order = [](const Element& a, const Element& b) { return a.reg != b.reg ? a.reg < b.reg : a.mask < b.mask; };
			std::ranges::sort(sorted, order);

			ID3DBlob*   matchedCode = nullptr;
			std::string lastCompileError;
			bool        anyCompiled = false;

			// Pure linear floats succeed on most VS signatures. When FXC packs adjacent partial
			// registers tightly, tagging one partial register `linear centroid` preserves exact
			// linear pixel-center interpolation (no MSAA flat-shading or UV distortion on TEXCOORD0)
			// while keeping its VS->GS->PS register slot intact (verified 82/82 on ContentStore).
			const auto        regComps = ComputeRegComponentCounts(sorted);
			std::vector<UINT> partialRegs;
			for (const auto& e : sorted) {
				if (e.systemValue == D3D_NAME_UNDEFINED && e.type == D3D_REGISTER_COMPONENT_FLOAT32) {
					if (const auto it = regComps.find(e.reg); it != regComps.end() && it->second < 4) {
						partialRegs.push_back(e.reg);
					}
				}
			}
			std::ranges::sort(partialRegs, [](UINT a, UINT b) {
				const bool aGt1 = a > 1u;
				const bool bGt1 = b > 1u;
				if (aGt1 != bGt1) {
					return aGt1;
				}
				return a > b;
			});
			const auto uniqEnd = std::unique(partialRegs.begin(), partialRegs.end());
			partialRegs.erase(uniqEnd, partialRegs.end());

			std::vector<GSAttribOverride> attempts;
			attempts.push_back(GSAttribOverride{ 0, 0, "" });
			if (!partialRegs.empty()) {
				for (const UINT reg : partialRegs) {
					attempts.push_back(GSAttribOverride{ 1, reg, "linear centroid " });
				}
				attempts.push_back(GSAttribOverride{ 2, 0, "linear centroid " });
				attempts.push_back(GSAttribOverride{ 3, 0, "linear centroid " });
				for (const UINT reg : partialRegs) {
					attempts.push_back(GSAttribOverride{ 1, reg, "nointerpolation " });
				}
				attempts.push_back(GSAttribOverride{ 4, 0, "nointerpolation " });
				attempts.push_back(GSAttribOverride{ 5, 0, "nointerpolation " });
				attempts.push_back(GSAttribOverride{ 3, 0, "nointerpolation " });
			}

			for (const auto& ov : attempts) {
				const auto src = BuildGeometryShaderSource(a_outputs, ov);
				if (!src) {
					return nullptr;
				}
				ID3DBlob* code = nullptr;
				ID3DBlob* errors = nullptr;
				const auto hr = procs.compile(src->data(), src->size(), "LFPortalClipGS", nullptr, nullptr, "main", "gs_5_0",
					D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
				if (FAILED(hr) || !code) {
					if (errors) {
						const auto* msg = static_cast<const char*>(errors->GetBufferPointer());
						const auto  sz = errors->GetBufferSize();
						if (msg && sz > 0) {
							const auto* end = std::find(msg, msg + sz, '\0');
							lastCompileError.assign(msg, end);
						}
						errors->Release();
					}
					if (code) {
						code->Release();
					}
					continue;
				}
				if (errors) {
					errors->Release();
				}
				anyCompiled = true;

				const auto inputs = Signature(code->GetBufferPointer(), code->GetBufferSize(), false);
				const auto outputs = Signature(code->GetBufferPointer(), code->GetBufferSize(), true);
				bool       matches = inputs && outputs && inputs->size() == sorted.size() && outputs->size() >= sorted.size();
				if (matches) {
					auto in = *inputs;
					std::ranges::sort(in, order);
					auto out = *outputs;
					std::erase_if(out, [](const Element& e) { return e.systemValue == D3D_NAME_CLIP_DISTANCE; });
					std::ranges::sort(out, order);
					matches = (in == sorted && out == sorted);
				}
				if (matches) {
					matchedCode = code;
					break;
				}
				code->Release();
			}

			if (!matchedCode) {
				if (g_stats.gsFailed++ < 10) {
					if (!anyCompiled) {
						logger::warn("[NativeMask] GS compile failed: {}",
							lastCompileError.empty() ? "unknown" : lastCompileError);
					} else {
						logger::warn("[NativeMask] Compiled GS signature mismatch; skipping VS");
					}
				}
				return nullptr;
			}

			ID3D11GeometryShader* gs = nullptr;
			if (auto* dev = DrawingDevice();
			    !dev || FAILED(dev->CreateGeometryShader(matchedCode->GetBufferPointer(), matchedCode->GetBufferSize(), nullptr, &gs))) {
				gs = nullptr;
				++g_stats.gsFailed;
			} else {
				++g_stats.gsCompiled;
			}
			matchedCode->Release();
			return gs;
		}

		ID3D11GeometryShader* GeometryShaderFor(
			ID3D11DeviceContext*                a_ctx,
			const RE::BSGraphics::VertexShader* a_vs,
			const char*                         a_shaderTypeName)
		{
			struct ScopedVS
			{
				ID3D11VertexShader* ptr = nullptr;
				~ScopedVS()
				{
					if (ptr) {
						ptr->Release();
					}
				}
			} bound{};
			if (a_ctx) {
				a_ctx->VSGetShader(&bound.ptr, nullptr, nullptr);
			}
			if (!bound.ptr && !a_vs) {
				return nullptr;
			}

			const void*   cacheKey = bound.ptr ? static_cast<const void*>(bound.ptr) : static_cast<const void*>(a_vs);
			std::uint64_t capturedGen = 0;
			if (bound.ptr) {
				std::shared_lock lock(g_capturedLock);
				if (const auto it = g_capturedVS.find(bound.ptr); it != g_capturedVS.end()) {
					capturedGen = it->second.gen;
				}
			}

			if (const auto it = g_shaders.byBoundVS.find(cacheKey); it != g_shaders.byBoundVS.end()) {
				if (it->second.gen == capturedGen && (capturedGen != 0 || it->second.bsVs == a_vs)) {
					return it->second.gs;
				}
			}

			std::optional<std::vector<Element>> outs;
			bool                                resolvedFromCaptured = false;

			if (capturedGen != 0 && bound.ptr) {
				std::vector<std::uint8_t> localBC;
				bool                      alreadyReflected = false;
				{
					std::shared_lock lock(g_capturedLock);
					if (const auto it = g_capturedVS.find(bound.ptr);
					    it != g_capturedVS.end() && it->second.gen == capturedGen) {
						if (it->second.reflected) {
							outs = it->second.outputs;
							alreadyReflected = true;
						} else {
							localBC = it->second.bytecode;
						}
					}
				}
				if (!alreadyReflected && !localBC.empty()) {
					outs = Signature(localBC.data(), localBC.size(), true);
					std::unique_lock lock(g_capturedLock);
					if (const auto it = g_capturedVS.find(bound.ptr);
					    it != g_capturedVS.end() && it->second.gen == capturedGen && !it->second.reflected) {
						it->second.outputs = outs;
						it->second.reflected = true;
						it->second.bytecode.clear();
						it->second.bytecode.shrink_to_fit();
					}
				}
				if (outs) {
					resolvedFromCaptured = true;
					++g_stats.vsCaptured;
				}
			}

			if (!outs && !resolvedFromCaptured && a_vs) {
				if (const auto vso = LoadShaderCacheVSO(a_shaderTypeName, a_vs->id)) {
					outs = Signature(vso->data(), vso->size(), true);
					if (outs) {
						++g_stats.vsDiskFallback;
					}
				}
			}

			if (!outs && a_vs) {
				if (!bound.ptr || static_cast<const void*>(bound.ptr) == static_cast<const void*>(a_vs->shader)) {
					const auto* bc = a_vs->rawBytecode;
					const auto  sz = a_vs->byteCodeSize;
					if (sz > 16 && sz < 4u * 1024u * 1024u && std::memcmp(bc, "DXBC", 4) == 0) {
						outs = Signature(bc, sz, true);
						if (outs) {
							++g_stats.vsRawFallback;
						}
					}
				} else {
					++g_stats.vsMismatchSkipped;
					if (g_stats.vsMismatchSkipped <= 5) {
						logger::warn("[NativeMask] Bound VS 0x{:X} differs from BSGraphics::VS->shader 0x{:X} (type={} id=0x{:X}) with no captured bytecode; skipping GS",
							reinterpret_cast<std::uintptr_t>(bound.ptr),
							reinterpret_cast<std::uintptr_t>(a_vs->shader),
							a_shaderTypeName ? a_shaderTypeName : "?",
							a_vs->id);
					}
				}
			}

			ID3D11GeometryShader* gs = nullptr;
			if (outs) {
				const auto key = SignatureKey(*outs);
				if (const auto it = g_shaders.bySignature.find(key); it != g_shaders.bySignature.end()) {
					gs = it->second;
				} else {
					gs = CompileGS(*outs);
					g_shaders.bySignature.emplace(key, gs);
				}
			}
			g_shaders.byBoundVS.insert_or_assign(cacheKey, BoundVSCache{ capturedGen, a_vs, gs });
			return gs;
		}

		ID3D11Buffer* g_planeBuffer = nullptr;

		struct PlaneBlock
		{
			Piece         piece[kMaxPieces];
			std::uint32_t pieces[4];
		};

		bool EnsurePlaneBuffer()
		{
			if (g_planeBuffer) {
				return true;
			}
			auto* dev = DrawingDevice();
			if (!dev) {
				return false;
			}
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = sizeof(PlaneBlock);
			desc.Usage = D3D11_USAGE_DYNAMIC;
			desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			return SUCCEEDED(dev->CreateBuffer(&desc, nullptr, &g_planeBuffer));
		}

		// ---- Draw call fallback + CS SharedData (b5) shadow capture hooks on ID3D11DeviceContext ----

		using DrawIndexed_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
		using Draw_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
		using DrawIndexedInstanced_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
		using DrawInstanced_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
		using Map_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
		using Unmap_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
		using UpdateSubresource_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);

		constexpr std::size_t kDrawIndexed = 12, kDraw = 13, kMap = 14, kUnmap = 15,
		                      kDrawIndexedInstanced = 20, kDrawInstanced = 21, kUpdateSubresource = 48;

		struct ContextTable
		{
			void**                 slots = nullptr;
			DrawIndexed_t          drawIndexed = nullptr;
			Draw_t                 draw = nullptr;
			DrawIndexedInstanced_t drawIndexedInstanced = nullptr;
			DrawInstanced_t        drawInstanced = nullptr;
			Map_t                  map = nullptr;
			Unmap_t                unmap = nullptr;
			UpdateSubresource_t    updateSubresource = nullptr;
		};
		std::mutex                        g_tablesLock;
		std::deque<ContextTable>          g_tables;
		std::atomic<const ContextTable*>  g_primaryTable{ nullptr };
		bool                              g_dropDraws = false;

		// M4d: Zero-stall CPU shadow of Community Shaders / Open Shaders SharedData (PS cbuffer b5).
		// Captured purely by observing CS's own Map/Unmap or UpdateSubresource uploads on the bound b5 buffer
		// and verified via 4 runtime struct invariants (CameraData, BufferDim, InInterior, InMapMenu) before use.
		std::atomic<const void*>   g_csSharedDataCB{ nullptr };
		std::atomic<UINT>          g_csSharedDataSize{ 0 };
		std::mutex                 g_csSharedDataLock;
		std::vector<std::uint8_t>  g_csSharedDataCpu;
		std::atomic<std::uint64_t> g_csSharedDataGen{ 0 };
		std::atomic<bool>          g_csSharedDataHasCpu{ false };
		ID3D11DeviceContext*       g_mappedSharedDataCtx = nullptr;
		const void*                g_mappedSharedDataPtr = nullptr;

		ID3D11Buffer*              g_extSharedDataCB = nullptr;
		UINT                       g_extSharedDataCBSize = 0;
		std::uint64_t              g_extSharedDataBuiltGen = 0;
		bool                       g_extSharedDataReady = false;
		bool                       g_csSharedDataCheckedThisFrame = false;
		bool                       g_csSharedDataLogged = false;
		bool                       g_csSharedDataInvariantFailed = false;

		// M4e/M4g: Zero-stall CPU shadow of Open Shaders FeatureData (PS cbuffer b6) + outdoor IBL (t76/t77)
		// & SnowCover (t38..t44) snapshots. All offsets verified against Open Shaders v2.23.1
		// GetFeatureBufferData (0x180344B08..0x180345073) & SharedData.hlsli, guarded by runtime layout invariants.
		constexpr UINT kCSFeatureDataMinSize   = 0xCE0u;  // 3296 B
		constexpr UINT kCSFeatureOffIBL        = 0x420u;
		constexpr UINT kCSFeatureSizeIBL       = 0x030u;
		constexpr UINT kCSFeatureOffCSUtility  = 0x460u;
		constexpr UINT kCSFeatureSizeCSUtility = 0x130u;
		constexpr UINT kCSFeatureOffLinearLt   = 0x5A0u;
		constexpr UINT kCSFeatureSizeLinearLt  = 0x040u;
		constexpr UINT kCSFeatureOffExpFog     = 0x800u;
		constexpr UINT kCSFeatureSizeExpFog    = 0x180u;
		constexpr UINT kExpFogOffFogHeight     = 0x00Cu;  // float fogHeight
		constexpr UINT kExpFogOffFogHeight2    = 0x018u;  // float fogHeight2
		constexpr UINT kExpFogOffVolumetricEn  = 0x064u;  // uint  volumetricFogEnabled
		constexpr UINT kExpFogOffMistsEn       = 0x150u;  // uint  mistsEnabled
		constexpr UINT kCSFeatureOffSnowCover  = 0xB80u;
		constexpr UINT kCSFeatureSizeSnowCover = 0x160u;
		constexpr UINT kSnowOffHeightOffset    = 0x014u;  // float SnowHeightOffset
		constexpr UINT kSnowOffEnable          = 0x030u;  // uint  EnableSnowCover
		constexpr UINT kSnowOffMapScale        = 0x060u;  // float2 mapScale
		constexpr UINT kSnowOffMapOffset       = 0x068u;  // float2 mapOffset
		constexpr UINT kSnowOffFireMeltCount   = 0x0C0u;  // uint  FireMeltCount
		constexpr UINT kSnowOffLandscapeMode   = 0x15Cu;  // uint  LandscapeMaterialMode

		// Permutation::PerShader (PS cbuffer b4, 0xA0 B in Open Shaders v2.23.1): +0x08 ExtraShaderDescriptor.
		// Sized dynamically (16..4096 B) so future CS/Open Shaders field additions never silently break capture.
		// SnowCover::IsSnowFree computes host-space bounds indoors and may wrongly set SnowInactive (1<<21).
		constexpr UINT          kCSPerShaderMinSize = 0x10u;
		constexpr UINT          kCSPerShaderMaxSize = 4096u;
		constexpr std::uint32_t kCSExtraNoSnow      = (1u << 25);
		constexpr std::uint32_t kCSExtraSnowInact   = (1u << 21);
		std::atomic<const void*>   g_csPerShaderCB{ nullptr };
		std::atomic<UINT>          g_csPerShaderSize{ 0 };
		std::mutex                 g_csPerShaderLock;
		std::vector<std::uint8_t>  g_csPerShaderCpu;
		bool                       g_csPerShaderValid = false;
		ID3D11DeviceContext*       g_mappedPerShaderCtx = nullptr;
		const void*                g_mappedPerShaderPtr = nullptr;
		ID3D11Buffer*              g_extPerShaderCB = nullptr;
		UINT                       g_extPerShaderCBSize = 0;
		bool                       g_csPerShaderCheckedThisFrame = false;
		bool                       g_csPerShaderObservedLogged = false;

		std::atomic<const void*>   g_csFeatureDataCB{ nullptr };
		std::atomic<UINT>          g_csFeatureDataSize{ 0 };
		std::mutex                 g_csFeatureDataLock;
		std::vector<std::uint8_t>  g_csFeatureDataCpu;
		std::atomic<std::uint64_t> g_csFeatureDataGen{ 0 };
		std::atomic<bool>          g_csFeatureDataHasCpu{ false };
		ID3D11DeviceContext*       g_mappedFeatureDataCtx = nullptr;
		const void*                g_mappedFeatureDataPtr = nullptr;
		// M4g: Zero-stall 2-frame staging readback seeds FeatureData (b6) immediately on frame 1..2 even
		// when Open Shaders hasn't dirtied/re-uploaded b6 yet (eliminates the 5+ second capture blindspot).
		ID3D11Buffer*              g_b6StagingBuf = nullptr;
		UINT                       g_b6StagingSize = 0;
		const void*                g_b6StagingSrc = nullptr;
		bool                       g_b6StagingPending = false;
		bool                       g_b6StagingPolledThisFrame = false;

		std::vector<std::uint8_t>  g_outdoorFeatureDataCpu;
		std::uint64_t              g_outdoorFeatureDataCapturedGen = 0;
		RE::TESWorldSpace*         g_outdoorFeatureDataWorld = nullptr;
		bool                       g_outdoorFeatureDataLogged = false;
		std::uint32_t              g_outdoorFeatureDataLoggedIBL = 0;

		ID3D11Texture2D*           g_outdoorEnvIBLTex = nullptr;
		ID3D11ShaderResourceView*  g_outdoorEnvIBLSRV = nullptr;
		ID3D11Texture2D*           g_outdoorSkyIBLTex = nullptr;
		ID3D11ShaderResourceView*  g_outdoorSkyIBLSRV = nullptr;
		ID3D11ShaderResourceView*  g_outdoorSnowSRVs[7]{};
		bool                       g_outdoorSnowSRVsValid = false;
		bool                       g_outdoorIBLLogged = false;
		bool                       g_outdoorSnowLogged = false;
		std::atomic<bool>          g_resetOutdoorCSResources{ false };
		std::atomic<bool>          g_invalidateDoorCache{ false };

		ID3D11Buffer*              g_extFeatureDataCB = nullptr;
		UINT                       g_extFeatureDataCBSize = 0;
		std::uint64_t              g_extFeatureDataBuiltGen = 0;
		bool                       g_extFeatureDataReady = false;
		bool                       g_extFeatureHasIBL = false;
		bool                       g_extFeatureHasSnow = false;
		bool                       g_csFeatureDataCheckedThisFrame = false;
		bool                       g_csFeatureDataLogged = false;
		bool                       g_csFeatureDataInvariantFailed = false;

		ContextTable* TableOfLocked(ID3D11DeviceContext* a_ctx)
		{
			auto** slots = a_ctx ? *reinterpret_cast<void***>(a_ctx) : nullptr;
			if (!slots) {
				return nullptr;
			}
			for (auto& t : g_tables) {
				if (t.slots == slots) {
					return &t;
				}
			}
			return nullptr;
		}

		ContextTable OriginalsSlow(ID3D11DeviceContext* a_ctx)
		{
			std::scoped_lock lock(g_tablesLock);
			if (const auto* t = TableOfLocked(a_ctx)) {
				return *t;
			}
			return g_tables.empty() ? ContextTable{} : g_tables.front();
		}

		ContextTable Originals(ID3D11DeviceContext* a_ctx)
		{
			if (a_ctx) {
				if (const auto* primary = g_primaryTable.load(std::memory_order_acquire)) {
					if (primary->slots == *reinterpret_cast<void* const* const*>(a_ctx)) {
						return *primary;
					}
				}
			}
			return OriginalsSlow(a_ctx);
		}

		void STDMETHODCALLTYPE DrawIndexedHook(ID3D11DeviceContext* a_ctx, UINT a_cnt, UINT a_start, INT a_base)
		{
			const auto orig = Originals(a_ctx).drawIndexed;
			if (!g_dropDraws && orig) {
				if (g_previewDraw) GatePreview::trace.Mark(g_previewDraw, GatePreview::Issued);
				orig(a_ctx, a_cnt, a_start, a_base);
			}
		}

		void STDMETHODCALLTYPE DrawHook(ID3D11DeviceContext* a_ctx, UINT a_cnt, UINT a_start)
		{
			const auto orig = Originals(a_ctx).draw;
			if (!g_dropDraws && orig) {
				if (g_previewDraw) GatePreview::trace.Mark(g_previewDraw, GatePreview::Issued);
				orig(a_ctx, a_cnt, a_start);
			}
		}

		void STDMETHODCALLTYPE DrawIndexedInstancedHook(ID3D11DeviceContext* a_ctx, UINT a_cnt, UINT a_inst, UINT a_start, INT a_base, UINT a_si)
		{
			const auto orig = Originals(a_ctx).drawIndexedInstanced;
			if (!g_dropDraws && orig) {
				if (g_previewDraw) GatePreview::trace.Mark(g_previewDraw, GatePreview::Issued);
				orig(a_ctx, a_cnt, a_inst, a_start, a_base, a_si);
			}
		}

		void STDMETHODCALLTYPE DrawInstancedHook(ID3D11DeviceContext* a_ctx, UINT a_cnt, UINT a_inst, UINT a_start, UINT a_si)
		{
			const auto orig = Originals(a_ctx).drawInstanced;
			if (!g_dropDraws && orig) {
				if (g_previewDraw) GatePreview::trace.Mark(g_previewDraw, GatePreview::Issued);
				orig(a_ctx, a_cnt, a_inst, a_start, a_si);
			}
		}

		HRESULT STDMETHODCALLTYPE MapHook(
			ID3D11DeviceContext*      a_ctx,
			ID3D11Resource*           a_res,
			UINT                      a_sub,
			D3D11_MAP                 a_mapType,
			UINT                      a_mapFlags,
			D3D11_MAPPED_SUBRESOURCE* a_mapped)
		{
			const auto orig = Originals(a_ctx).map;
			if (!orig) {
				return E_FAIL;
			}
			const HRESULT hr = orig(a_ctx, a_res, a_sub, a_mapType, a_mapFlags, a_mapped);
			if (SUCCEEDED(hr) && a_sub == 0 && a_mapped && a_mapped->pData &&
			    (a_mapType == D3D11_MAP_WRITE_DISCARD || a_mapType == D3D11_MAP_WRITE ||
			     a_mapType == D3D11_MAP_WRITE_NO_OVERWRITE)) {
				if (a_res == g_csSharedDataCB.load(std::memory_order_relaxed)) {
					std::scoped_lock lock(g_csSharedDataLock);
					g_mappedSharedDataCtx = a_ctx;
					g_mappedSharedDataPtr = a_mapped->pData;
				} else if (a_res == g_csFeatureDataCB.load(std::memory_order_relaxed)) {
					std::scoped_lock lock(g_csFeatureDataLock);
					g_mappedFeatureDataCtx = a_ctx;
					g_mappedFeatureDataPtr = a_mapped->pData;
				} else if (a_res == g_csPerShaderCB.load(std::memory_order_relaxed)) {
					std::scoped_lock lock(g_csPerShaderLock);
					g_mappedPerShaderCtx = a_ctx;
					g_mappedPerShaderPtr = a_mapped->pData;
				}
			}
			return hr;
		}

		void STDMETHODCALLTYPE UnmapHook(ID3D11DeviceContext* a_ctx, ID3D11Resource* a_res, UINT a_sub)
		{
			const auto orig = Originals(a_ctx).unmap;
			if (a_sub == 0) {
				if (a_res == g_csSharedDataCB.load(std::memory_order_relaxed)) {
					const UINT sz = g_csSharedDataSize.load(std::memory_order_relaxed);
					if (sz >= 0x290u && sz <= 65536u) {
						std::scoped_lock lock(g_csSharedDataLock);
						if (g_mappedSharedDataPtr && g_mappedSharedDataCtx == a_ctx) {
							g_csSharedDataCpu.resize(sz);
							std::memcpy(g_csSharedDataCpu.data(), g_mappedSharedDataPtr, sz);
							g_csSharedDataHasCpu.store(true, std::memory_order_release);
							g_csSharedDataGen.fetch_add(1, std::memory_order_release);
							g_mappedSharedDataPtr = nullptr;
							g_mappedSharedDataCtx = nullptr;
						}
					}
				} else if (a_res == g_csFeatureDataCB.load(std::memory_order_relaxed)) {
					const UINT sz = g_csFeatureDataSize.load(std::memory_order_relaxed);
					if (sz >= kCSFeatureDataMinSize && sz <= 65536u) {
						std::scoped_lock lock(g_csFeatureDataLock);
						if (g_mappedFeatureDataPtr && g_mappedFeatureDataCtx == a_ctx) {
							g_csFeatureDataCpu.resize(sz);
							std::memcpy(g_csFeatureDataCpu.data(), g_mappedFeatureDataPtr, sz);
							g_csFeatureDataHasCpu.store(true, std::memory_order_release);
							g_csFeatureDataGen.fetch_add(1, std::memory_order_release);
							g_mappedFeatureDataPtr = nullptr;
							g_mappedFeatureDataCtx = nullptr;
						}
					}
				} else if (a_res == g_csPerShaderCB.load(std::memory_order_relaxed)) {
					const UINT sz = g_csPerShaderSize.load(std::memory_order_relaxed);
					if (sz >= kCSPerShaderMinSize && sz <= kCSPerShaderMaxSize) {
						std::scoped_lock lock(g_csPerShaderLock);
						if (g_mappedPerShaderPtr && g_mappedPerShaderCtx == a_ctx) {
							g_csPerShaderCpu.resize(sz);
							std::memcpy(g_csPerShaderCpu.data(), g_mappedPerShaderPtr, sz);
							g_csPerShaderValid = true;
							g_mappedPerShaderPtr = nullptr;
							g_mappedPerShaderCtx = nullptr;
						}
					}
				}
			}
			if (orig) {
				orig(a_ctx, a_res, a_sub);
			}
		}

		void STDMETHODCALLTYPE UpdateSubresourceHook(
			ID3D11DeviceContext* a_ctx,
			ID3D11Resource*      a_dst,
			UINT                 a_sub,
			const D3D11_BOX*     a_dstBox,
			const void*          a_srcData,
			UINT                 a_srcRowPitch,
			UINT                 a_srcDepthPitch)
		{
			if (a_sub == 0 && !a_dstBox && a_srcData) {
				if (a_dst == g_csSharedDataCB.load(std::memory_order_relaxed)) {
					const UINT sz = g_csSharedDataSize.load(std::memory_order_relaxed);
					if (sz >= 0x290u && sz <= 65536u) {
						std::scoped_lock lock(g_csSharedDataLock);
						g_csSharedDataCpu.resize(sz);
						std::memcpy(g_csSharedDataCpu.data(), a_srcData, sz);
						g_csSharedDataHasCpu.store(true, std::memory_order_release);
						g_csSharedDataGen.fetch_add(1, std::memory_order_release);
					}
				} else if (a_dst == g_csFeatureDataCB.load(std::memory_order_relaxed)) {
					const UINT sz = g_csFeatureDataSize.load(std::memory_order_relaxed);
					if (sz >= kCSFeatureDataMinSize && sz <= 65536u) {
						std::scoped_lock lock(g_csFeatureDataLock);
						g_csFeatureDataCpu.resize(sz);
						std::memcpy(g_csFeatureDataCpu.data(), a_srcData, sz);
						g_csFeatureDataHasCpu.store(true, std::memory_order_release);
						g_csFeatureDataGen.fetch_add(1, std::memory_order_release);
					}
				} else if (a_dst == g_csPerShaderCB.load(std::memory_order_relaxed)) {
					const UINT sz = g_csPerShaderSize.load(std::memory_order_relaxed);
					if (sz >= kCSPerShaderMinSize && sz <= kCSPerShaderMaxSize) {
						std::scoped_lock lock(g_csPerShaderLock);
						g_csPerShaderCpu.resize(sz);
						std::memcpy(g_csPerShaderCpu.data(), a_srcData, sz);
						g_csPerShaderValid = true;
					}
				}
			}
			if (const auto orig = Originals(a_ctx).updateSubresource) {
				orig(a_ctx, a_dst, a_sub, a_dstBox, a_srcData, a_srcRowPitch, a_srcDepthPitch);
			}
		}

		template <class T>
		void PutSlot(void** a_slots, std::size_t a_idx, T a_hook, T& a_orig)
		{
			if (a_slots[a_idx] == reinterpret_cast<void*>(a_hook)) {
				return;
			}
			a_orig = reinterpret_cast<T>(a_slots[a_idx]);
			REL::safe_write(reinterpret_cast<std::uintptr_t>(&a_slots[a_idx]), reinterpret_cast<std::uintptr_t>(a_hook));
		}

		void EnsureContextHooks(ID3D11DeviceContext* a_ctx)
		{
			if (!a_ctx) {
				return;
			}
			std::scoped_lock lock(g_tablesLock);
			auto**           slots = *reinterpret_cast<void***>(a_ctx);
			if (!slots || TableOfLocked(a_ctx) != nullptr) {
				// Already installed on this vtable: never overwrite saved originals even if another mod wrapped them later.
				return;
			}
			auto& t = g_tables.emplace_back();
			t.slots = slots;
			PutSlot(slots, kDrawIndexed, &DrawIndexedHook, t.drawIndexed);
			PutSlot(slots, kDraw, &DrawHook, t.draw);
			PutSlot(slots, kDrawIndexedInstanced, &DrawIndexedInstancedHook, t.drawIndexedInstanced);
			PutSlot(slots, kDrawInstanced, &DrawInstancedHook, t.drawInstanced);
			PutSlot(slots, kMap, &MapHook, t.map);
			PutSlot(slots, kUnmap, &UnmapHook, t.unmap);
			PutSlot(slots, kUpdateSubresource, &UpdateSubresourceHook, t.updateSubresource);
			// Publish g_tables[0] only after all slots and originals are populated.
			const ContextTable* expected = nullptr;
			g_primaryTable.compare_exchange_strong(expected, &t, std::memory_order_release, std::memory_order_relaxed);
		}

		void ObserveCSBuffersOnContext(ID3D11DeviceContext* a_ctx) noexcept;

		// Builds/refreshes our exterior-patched copy of Community Shaders' SharedData (PS slot 5) once per frame.
		// Verified against Open Shaders v2.23.1 State::UpdateSharedData & SharedData.hlsli:
		// +0x190 DirLightDirection, +0x1A0 DirLightColor, +0x1B0 SunDirection, +0x1C0 SunColor,
		// +0x210 CameraData, +0x220 BufferDim, +0x23C InInterior, +0x240 HasDirectionalShadows,
		// +0x244 InMapMenu, +0x248 HideSky, +0x260/+0x270/+0x280 AmbientSHR/G/B.
		ID3D11Buffer* PrepareExtSharedDataCB(ID3D11DeviceContext* a_ctx) noexcept
		{
			if (!g_csLoaded || !a_ctx || !g_extLightFrame.valid) {
				return nullptr;
			}
			ObserveCSBuffersOnContext(a_ctx);

			if (!g_csSharedDataHasCpu.load(std::memory_order_acquire)) {
				return nullptr;
			}
			const std::uint64_t gen = g_csSharedDataGen.load(std::memory_order_acquire);
			if (gen == 0) {
				return nullptr;
			}
			if (g_extSharedDataReady && g_extSharedDataCB && gen == g_extSharedDataBuiltGen) {
				return g_extSharedDataCB;
			}

			std::vector<std::uint8_t> local;
			{
				std::scoped_lock lock(g_csSharedDataLock);
				if (g_csSharedDataCpu.size() < 0x290u) {
					return nullptr;
				}
				local = g_csSharedDataCpu;
			}

			// 4-field runtime struct invariant check so layout drift in any future CS version safely disables override.
			float         camData[4]{};
			float         bufDim[4]{};
			std::uint32_t inInterior = 0;
			std::uint32_t inMapMenu = 0;
			std::memcpy(camData, local.data() + 0x210, sizeof(camData));
			std::memcpy(bufDim, local.data() + 0x220, sizeof(bufDim));
			std::memcpy(&inInterior, local.data() + 0x23C, sizeof(inInterior));
			std::memcpy(&inMapMenu, local.data() + 0x244, sizeof(inMapMenu));
			const bool camOk = std::isfinite(camData[0]) && std::isfinite(camData[1]) &&
			                   camData[1] > 0.1f && camData[0] > camData[1] && camData[0] < 1.0e7f;
			const bool dimOk = std::isfinite(bufDim[0]) && std::isfinite(bufDim[1]) &&
			                   bufDim[0] >= 320.0f && bufDim[0] <= 16384.0f &&
			                   bufDim[1] >= 200.0f && bufDim[1] <= 16384.0f;
			if (inMapMenu != 0u) {
				g_extSharedDataReady = false;
				return nullptr;
			}
			if (!camOk || !dimOk || inInterior != 1u) {
				if (!g_csSharedDataInvariantFailed) {
					g_csSharedDataInvariantFailed = true;
					logger::warn("[NativeMask] CS SharedData (b5) layout invariant mismatch (sz=0x{:X} cam=({:.1f},{:.1f}) dim=({:.0f},{:.0f}) inInt={} inMap={}); b5 exterior override skipped",
						local.size(), camData[0], camData[1], bufDim[0], bufDim[1], inInterior, inMapMenu);
				}
				g_extSharedDataReady = false;
				return nullptr;
			}

			const RE::NiPoint3 towardSunHost{
				-g_extLightFrame.rotatedSunDir.x,
				-g_extLightFrame.rotatedSunDir.y,
				-g_extLightFrame.rotatedSunDir.z
			};
			const float dirVec[4] = { towardSunHost.x, towardSunHost.y, towardSunHost.z, 0.0f };
			const float dirCol[4] = {
				g_extLightFrame.sunColor.red * g_extLightFrame.sunFade,
				g_extLightFrame.sunColor.green * g_extLightFrame.sunFade,
				g_extLightFrame.sunColor.blue * g_extLightFrame.sunFade,
				g_extLightFrame.sunFade
			};
			const float sunCol[4] = {
				g_extLightFrame.sunColor.red,
				g_extLightFrame.sunColor.green,
				g_extLightFrame.sunColor.blue,
				1.0f
			};
			std::memcpy(local.data() + 0x190, dirVec, sizeof(dirVec));
			std::memcpy(local.data() + 0x1A0, dirCol, sizeof(dirCol));
			std::memcpy(local.data() + 0x1B0, dirVec, sizeof(dirVec));
			std::memcpy(local.data() + 0x1C0, sunCol, sizeof(sunCol));

			const std::uint32_t zeroFlag = 0u;
			std::memcpy(local.data() + 0x23C, &zeroFlag, sizeof(zeroFlag));  // InInterior = false
			std::memcpy(local.data() + 0x240, &zeroFlag, sizeof(zeroFlag));  // HasDirectionalShadows = false (avoid interior shadowmap)
			std::memcpy(local.data() + 0x248, &zeroFlag, sizeof(zeroFlag));  // HideSky = false

			// M4e: Neutralize interior WaterData[25].w heights (offset 0x000..0x18F, .w at +12) so interior
			// water channels (e.g. Dragonsreach hall pools) never trigger fake underwater snow/wetness cutoffs
			// on lower exterior ground/stairs viewed through the doorway.
			const float noWaterHeight = -1.0e9f;
			for (UINT tile = 0; tile < 25u; ++tile) {
				std::memcpy(local.data() + tile * 16u + 12u, &noWaterHeight, sizeof(noWaterHeight));
			}

			if (g_extLightFrame.hasAmbient) {
				// Exact match to Community Shaders SphericalHarmonics::DALCToSH (verified at 0x181199730):
				// Unproject(SH, dir) = SH.x*Y0 + SH.y*(-Y1*dir.y) + SH.z*(+Y1*dir.z) + SH.w*(-Y1*dir.x)
				// ambientBuilt[9..11] = avg, ambientBuilt[c*3+a] = 0.5*(min - max).
				constexpr float kC0 = 3.5449077018f;
				constexpr float kC1 = 2.0466534159f;
				for (int c = 0; c < 3; ++c) {
					const float sh[4] = {
						kC0 * g_extLightFrame.ambientBuilt[9 + c],
						kC1 * g_extLightFrame.ambientBuilt[c * 3 + 1],
						-kC1 * g_extLightFrame.ambientBuilt[c * 3 + 2],
						kC1 * g_extLightFrame.ambientBuilt[c * 3 + 0]
					};
					std::memcpy(local.data() + 0x260 + c * 16, sh, sizeof(sh));
				}
			}

			const UINT neededSize = static_cast<UINT>(local.size());
			if (!g_extSharedDataCB || g_extSharedDataCBSize != neededSize) {
				if (g_extSharedDataCB) {
					g_extSharedDataCB->Release();
					g_extSharedDataCB = nullptr;
					g_extSharedDataCBSize = 0;
				}
				auto* dev = DrawingDevice();
				if (!dev) {
					return nullptr;
				}
				D3D11_BUFFER_DESC desc{};
				desc.ByteWidth = neededSize;
				desc.Usage = D3D11_USAGE_DYNAMIC;
				desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
				if (FAILED(dev->CreateBuffer(&desc, nullptr, &g_extSharedDataCB)) || !g_extSharedDataCB) {
					return nullptr;
				}
				g_extSharedDataCBSize = neededSize;
			}

			D3D11_MAPPED_SUBRESOURCE mapped{};
			const auto               orig = Originals(a_ctx);
			const HRESULT            hr = orig.map
			                                  ? orig.map(a_ctx, g_extSharedDataCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)
			                                  : a_ctx->Map(g_extSharedDataCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
			if (FAILED(hr) || !mapped.pData) {
				return nullptr;
			}
			std::memcpy(mapped.pData, local.data(), neededSize);
			if (orig.unmap) {
				orig.unmap(a_ctx, g_extSharedDataCB, 0);
			} else {
				a_ctx->Unmap(g_extSharedDataCB, 0);
			}

			g_extSharedDataBuiltGen = gen;
			g_extSharedDataReady = true;
			if (!g_csSharedDataLogged) {
				g_csSharedDataLogged = true;
				logger::info("[NativeMask] CS SharedData (b5) exterior override active (size=0x{:X}, cam=({:.0f},{:.1f}), dim=({:.0f}x{:.0f}))",
					neededSize, camData[0], camData[1], bufDim[0], bufDim[1]);
			}
			return g_extSharedDataCB;
		}

		void ReleaseOutdoorCSResourcesOnRenderThread() noexcept
		{
			if (g_outdoorEnvIBLSRV) {
				g_outdoorEnvIBLSRV->Release();
				g_outdoorEnvIBLSRV = nullptr;
			}
			if (g_outdoorEnvIBLTex) {
				g_outdoorEnvIBLTex->Release();
				g_outdoorEnvIBLTex = nullptr;
			}
			if (g_outdoorSkyIBLSRV) {
				g_outdoorSkyIBLSRV->Release();
				g_outdoorSkyIBLSRV = nullptr;
			}
			if (g_outdoorSkyIBLTex) {
				g_outdoorSkyIBLTex->Release();
				g_outdoorSkyIBLTex = nullptr;
			}
			for (auto*& srv : g_outdoorSnowSRVs) {
				if (srv) {
					srv->Release();
					srv = nullptr;
				}
			}
			g_outdoorSnapshot = {};
			g_extLightFrame = {};
			g_hasWorldViewportThisFrame = false;
			g_cachedBoundDSV = nullptr;
			g_cachedMainDSTex = nullptr;
			g_cachedDSVMatchesMain = false;
			g_cachedMainDSWidth = 0;
			g_cachedMainDSHeight = 0;
			g_outdoorSnowSRVsValid = false;
			g_outdoorFeatureDataCpu.clear();
			g_outdoorFeatureDataCapturedGen = 0;
			g_outdoorFeatureDataWorld = nullptr;
			g_outdoorFeatureDataLogged = false;
			g_outdoorFeatureDataLoggedIBL = 0;
			g_outdoorIBLLogged = false;
			g_outdoorSnowLogged = false;
			g_hasPrevInInterior = false;
			g_prevInInterior = false;
			g_atmoPassLogged = false;
			g_extSharedDataReady = false;
			g_extSharedDataBuiltGen = 0;
			g_csSharedDataLogged = false;
			g_csSharedDataInvariantFailed = false;
			g_extFeatureDataReady = false;
			g_extFeatureHasIBL = false;
			g_extFeatureHasSnow = false;
			g_extFeatureDataBuiltGen = 0;
			g_csFeatureDataLogged = false;
			g_csFeatureDataInvariantFailed = false;
			g_b6StagingPending = false;
			g_b6StagingSrc = nullptr;
		}

		[[nodiscard]] bool ValidateFeatureDataLayout(const std::vector<std::uint8_t>& a_buf) noexcept
		{
			if (a_buf.size() < kCSFeatureDataMinSize) {
				return false;
			}
			std::uint32_t iblU[3]{};
			float         iblF[6]{};
			std::uint32_t dalcMode = 0;
			std::memcpy(iblU, a_buf.data() + kCSFeatureOffIBL, sizeof(iblU));
			std::memcpy(iblF, a_buf.data() + kCSFeatureOffIBL + 0x0C, sizeof(iblF));
			std::memcpy(&dalcMode, a_buf.data() + kCSFeatureOffIBL + 0x24, sizeof(dalcMode));
			if (iblU[0] > 1u || iblU[1] > 1u || iblU[2] > 1u || dalcMode > 4u ||
			    !std::isfinite(iblF[1]) || iblF[1] < 0.0f || iblF[1] > 100.0f ||
			    !std::isfinite(iblF[2]) || iblF[2] < 0.0f || iblF[2] > 100.0f) {
				return false;
			}

			std::uint32_t llU[3]{};
			float         llF[5]{};
			float         ambMult = 0.0f;
			std::memcpy(llU, a_buf.data() + kCSFeatureOffLinearLt, sizeof(llU));
			std::memcpy(llF, a_buf.data() + kCSFeatureOffLinearLt + 0x0C, sizeof(llF));
			std::memcpy(&ambMult, a_buf.data() + kCSFeatureOffLinearLt + 0x2C, sizeof(ambMult));
			if (llU[0] > 1u || llU[1] > 1u || llU[2] > 1u ||
			    !std::isfinite(llF[0]) || llF[0] < 0.0f || llF[0] > 100.0f ||
			    !std::isfinite(llF[1]) || llF[1] < 0.1f || llF[1] > 10.0f ||
			    !std::isfinite(ambMult) || ambMult < 0.0f || ambMult > 100.0f) {
				return false;
			}

			std::uint32_t snowEn = 0;
			std::uint32_t fireCnt = 0;
			std::uint32_t landMode = 0;
			std::memcpy(&snowEn, a_buf.data() + kCSFeatureOffSnowCover + kSnowOffEnable, sizeof(snowEn));
			std::memcpy(&fireCnt, a_buf.data() + kCSFeatureOffSnowCover + kSnowOffFireMeltCount, sizeof(fireCnt));
			std::memcpy(&landMode, a_buf.data() + kCSFeatureOffSnowCover + kSnowOffLandscapeMode, sizeof(landMode));
			return snowEn <= 1u && fireCnt <= 8u && landMode <= 4u;
		}

		void PollFeatureDataStagingReadback(ID3D11DeviceContext* a_ctx, ID3D11Buffer* a_srcB6, UINT a_srcSize) noexcept
		{
			if (!a_ctx || !a_srcB6 || a_srcSize < kCSFeatureDataMinSize || a_srcSize > 65536u) {
				return;
			}
			if (g_csFeatureDataHasCpu.load(std::memory_order_acquire)) {
				g_b6StagingPending = false;
				g_b6StagingSrc = nullptr;
				return;
			}
			if (g_b6StagingPolledThisFrame) {
				return;
			}
			g_b6StagingPolledThisFrame = true;

			if (g_b6StagingPending) {
				if (!g_b6StagingBuf || g_b6StagingSize != a_srcSize || g_b6StagingSrc != a_srcB6) {
					g_b6StagingPending = false;
					g_b6StagingSrc = nullptr;
				} else {
					D3D11_MAPPED_SUBRESOURCE mapped{};
					const auto               orig = Originals(a_ctx);
					const HRESULT            hr = orig.map
					                                  ? orig.map(a_ctx, g_b6StagingBuf, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)
					                                  : a_ctx->Map(g_b6StagingBuf, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
					if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
						return;  // Zero stall: try again next frame.
					}
					if (SUCCEEDED(hr)) {
						if (mapped.pData) {
							std::scoped_lock lock(g_csFeatureDataLock);
							if (!g_csFeatureDataHasCpu.load(std::memory_order_relaxed) &&
							    a_srcB6 == g_csFeatureDataCB.load(std::memory_order_relaxed) &&
							    a_srcSize == g_csFeatureDataSize.load(std::memory_order_relaxed)) {
								g_csFeatureDataCpu.resize(a_srcSize);
								std::memcpy(g_csFeatureDataCpu.data(), mapped.pData, a_srcSize);
								g_csFeatureDataHasCpu.store(true, std::memory_order_release);
								g_csFeatureDataGen.fetch_add(1, std::memory_order_release);
							}
						}
						if (orig.unmap) {
							orig.unmap(a_ctx, g_b6StagingBuf, 0);
						} else {
							a_ctx->Unmap(g_b6StagingBuf, 0);
						}
					}
					g_b6StagingPending = false;
					g_b6StagingSrc = nullptr;
					return;
				}
			}

			if (!g_b6StagingBuf || g_b6StagingSize != a_srcSize) {
				if (g_b6StagingBuf) {
					g_b6StagingBuf->Release();
					g_b6StagingBuf = nullptr;
					g_b6StagingSize = 0;
				}
				auto* dev = DrawingDevice();
				if (!dev) {
					return;
				}
				D3D11_BUFFER_DESC sd{};
				sd.ByteWidth = a_srcSize;
				sd.Usage = D3D11_USAGE_STAGING;
				sd.BindFlags = 0;
				sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				if (FAILED(dev->CreateBuffer(&sd, nullptr, &g_b6StagingBuf)) || !g_b6StagingBuf) {
					return;
				}
				g_b6StagingSize = a_srcSize;
			}

			a_ctx->CopyResource(g_b6StagingBuf, a_srcB6);
			g_b6StagingSrc = a_srcB6;
			g_b6StagingPending = true;
		}

		void ObserveCSBuffersOnContext(ID3D11DeviceContext* a_ctx) noexcept
		{
			if (!g_csLoaded || !a_ctx) {
				return;
			}
			if (!g_csSharedDataCheckedThisFrame) {
				ID3D11Buffer* curB5 = nullptr;
				a_ctx->PSGetConstantBuffers(5, 1, &curB5);
				if (curB5) {
					if (curB5 != g_extSharedDataCB) {
						g_csSharedDataCheckedThisFrame = true;
						D3D11_BUFFER_DESC desc{};
						curB5->GetDesc(&desc);
						if (desc.ByteWidth >= 0x290u && desc.ByteWidth <= 65536u &&
						    (curB5 != g_csSharedDataCB.load(std::memory_order_relaxed) ||
						     desc.ByteWidth != g_csSharedDataSize.load(std::memory_order_relaxed))) {
							g_csSharedDataSize.store(desc.ByteWidth, std::memory_order_release);
							g_csSharedDataCB.store(curB5, std::memory_order_release);
							{
								std::scoped_lock lock(g_csSharedDataLock);
								g_csSharedDataCpu.clear();
								g_csSharedDataHasCpu.store(false, std::memory_order_release);
								g_mappedSharedDataPtr = nullptr;
								g_mappedSharedDataCtx = nullptr;
							}
							g_extSharedDataReady = false;
							g_extSharedDataBuiltGen = 0;
						}
					}
					curB5->Release();
				}
			}
			if (!g_csFeatureDataCheckedThisFrame) {
				ID3D11Buffer* curB6 = nullptr;
				a_ctx->PSGetConstantBuffers(6, 1, &curB6);
				if (curB6) {
					if (curB6 != g_extFeatureDataCB) {
						g_csFeatureDataCheckedThisFrame = true;
						D3D11_BUFFER_DESC desc{};
						curB6->GetDesc(&desc);
						if (desc.ByteWidth >= kCSFeatureDataMinSize && desc.ByteWidth <= 65536u) {
							if (curB6 != g_csFeatureDataCB.load(std::memory_order_relaxed) ||
							    desc.ByteWidth != g_csFeatureDataSize.load(std::memory_order_relaxed)) {
								g_csFeatureDataSize.store(desc.ByteWidth, std::memory_order_release);
								g_csFeatureDataCB.store(curB6, std::memory_order_release);
								{
									std::scoped_lock lock(g_csFeatureDataLock);
									g_csFeatureDataCpu.clear();
									g_csFeatureDataHasCpu.store(false, std::memory_order_release);
									g_mappedFeatureDataPtr = nullptr;
									g_mappedFeatureDataCtx = nullptr;
								}
								g_b6StagingPending = false;
								g_b6StagingSrc = nullptr;
								g_extFeatureDataReady = false;
								g_extFeatureDataBuiltGen = 0;
							}
							if (!g_csFeatureDataHasCpu.load(std::memory_order_acquire)) {
								PollFeatureDataStagingReadback(a_ctx, curB6, desc.ByteWidth);
							}
						}
					}
					curB6->Release();
				}
			}
			if (!g_csPerShaderCheckedThisFrame) {
				ID3D11Buffer* curB4 = nullptr;
				a_ctx->PSGetConstantBuffers(4, 1, &curB4);
				if (curB4) {
					if (curB4 != g_extPerShaderCB) {
						g_csPerShaderCheckedThisFrame = true;
						D3D11_BUFFER_DESC desc{};
						curB4->GetDesc(&desc);
						if (desc.ByteWidth >= kCSPerShaderMinSize && desc.ByteWidth <= kCSPerShaderMaxSize &&
						    (desc.ByteWidth % 16u) == 0u &&
						    (curB4 != g_csPerShaderCB.load(std::memory_order_relaxed) ||
						     desc.ByteWidth != g_csPerShaderSize.load(std::memory_order_relaxed))) {
							g_csPerShaderSize.store(desc.ByteWidth, std::memory_order_release);
							g_csPerShaderCB.store(curB4, std::memory_order_release);
							{
								std::scoped_lock lock(g_csPerShaderLock);
								g_csPerShaderCpu.clear();
								g_csPerShaderValid = false;
								g_mappedPerShaderPtr = nullptr;
								g_mappedPerShaderCtx = nullptr;
							}
							if (!g_csPerShaderObservedLogged) {
								g_csPerShaderObservedLogged = true;
								logger::info("[NativeMask] Observed CS PerShader (b4, size=0x{:X})", desc.ByteWidth);
							}
						}
					}
					curB4->Release();
				}
			}
		}

		bool CopySmallTexture2DSRV(
			ID3D11Device*              a_dev,
			ID3D11DeviceContext*       a_ctx,
			ID3D11ShaderResourceView*  a_srcSRV,
			ID3D11Texture2D*&          a_dstTex,
			ID3D11ShaderResourceView*& a_dstSRV) noexcept
		{
			if (!a_dev || !a_ctx || !a_srcSRV) {
				return false;
			}
			ID3D11Resource* res = nullptr;
			a_srcSRV->GetResource(&res);
			if (!res) {
				return false;
			}
			ID3D11Texture2D* srcTex = nullptr;
			const HRESULT    qiHr = res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&srcTex));
			res->Release();
			if (FAILED(qiHr) || !srcTex) {
				return false;
			}

			D3D11_TEXTURE2D_DESC srcDesc{};
			srcTex->GetDesc(&srcDesc);
			if (srcDesc.Width == 0 || srcDesc.Width > 64 || srcDesc.Height == 0 || srcDesc.Height > 64 ||
			    srcDesc.ArraySize != 1 || srcDesc.SampleDesc.Count != 1) {
				srcTex->Release();
				return false;
			}

			bool needCreate = (a_dstTex == nullptr || a_dstSRV == nullptr);
			if (!needCreate) {
				D3D11_TEXTURE2D_DESC dstDesc{};
				a_dstTex->GetDesc(&dstDesc);
				if (dstDesc.Width != srcDesc.Width || dstDesc.Height != srcDesc.Height ||
				    dstDesc.MipLevels != srcDesc.MipLevels || dstDesc.Format != srcDesc.Format) {
					needCreate = true;
				}
			}
			if (needCreate) {
				if (a_dstSRV) {
					a_dstSRV->Release();
					a_dstSRV = nullptr;
				}
				if (a_dstTex) {
					a_dstTex->Release();
					a_dstTex = nullptr;
				}
				D3D11_TEXTURE2D_DESC td{};
				td.Width = srcDesc.Width;
				td.Height = srcDesc.Height;
				td.MipLevels = srcDesc.MipLevels;
				td.ArraySize = 1;
				td.Format = srcDesc.Format;
				td.SampleDesc.Count = 1;
				td.Usage = D3D11_USAGE_DEFAULT;
				td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				if (FAILED(a_dev->CreateTexture2D(&td, nullptr, &a_dstTex)) || !a_dstTex) {
					srcTex->Release();
					return false;
				}
				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				a_srcSRV->GetDesc(&srvDesc);
				if (FAILED(a_dev->CreateShaderResourceView(a_dstTex, &srvDesc, &a_dstSRV)) || !a_dstSRV) {
					a_dstTex->Release();
					a_dstTex = nullptr;
					srcTex->Release();
					return false;
				}
			}

			a_ctx->CopyResource(a_dstTex, srcTex);
			srcTex->Release();
			return true;
		}

		// Captures outdoor Open Shaders FeatureData (b6), EnvIBL/SkyIBL (t76/t77), and SnowCover (t38..t44)
		// once per outdoor frame (zero GPU stalls).
		void CaptureOutdoorCSResources(ID3D11DeviceContext* a_ctx) noexcept
		{
			if (!g_csLoaded || !a_ctx) {
				return;
			}
			ObserveCSBuffersOnContext(a_ctx);

			// 1. Snapshot outdoor FeatureData (b6) CPU bytes whenever updated (or seeded via staging readback).
			const std::uint64_t fGen = g_csFeatureDataGen.load(std::memory_order_acquire);
			if (g_csFeatureDataHasCpu.load(std::memory_order_acquire) &&
			    fGen != 0 && fGen != g_outdoorFeatureDataCapturedGen) {
				std::vector<std::uint8_t> local;
				{
					std::scoped_lock lock(g_csFeatureDataLock);
					if (g_csFeatureDataCpu.size() >= kCSFeatureDataMinSize) {
						local = g_csFeatureDataCpu;
					}
				}
				if (ValidateFeatureDataLayout(local)) {
					std::uint32_t llEn = 0, acesEn = 0, iblEn = 0, snowEn = 0;
					std::memcpy(&llEn, local.data() + kCSFeatureOffLinearLt, sizeof(llEn));
					std::memcpy(&acesEn, local.data() + kCSFeatureOffLinearLt + 4u, sizeof(acesEn));
					std::memcpy(&iblEn, local.data() + kCSFeatureOffIBL, sizeof(iblEn));
					std::memcpy(&snowEn, local.data() + kCSFeatureOffSnowCover + kSnowOffEnable, sizeof(snowEn));
					g_csLinearLighting = (llEn != 0u);
					g_csACEScg = (acesEn != 0u);

					RE::TESWorldSpace* world = nullptr;
					if (auto* player = RE::PlayerCharacter::GetSingleton()) {
						if (auto* cell = player->GetParentCell(); cell && !cell->IsInteriorCell()) {
							world = cell->GetRuntimeData().worldSpace;
						}
					}
					g_outdoorFeatureDataCpu = std::move(local);
					g_outdoorFeatureDataCapturedGen = fGen;
					g_outdoorFeatureDataWorld = world;
					g_extFeatureDataReady = false;
					g_extFeatureDataBuiltGen = 0;
					if (!g_outdoorFeatureDataLogged || (g_outdoorFeatureDataLoggedIBL == 0u && iblEn != 0u)) {
						g_outdoorFeatureDataLogged = true;
						g_outdoorFeatureDataLoggedIBL = iblEn;
						logger::info("[NativeMask] Captured outdoor CS FeatureData (b6, size=0x{:X}, ibl={}, snow={}, ll={}, aces={})",
							g_outdoorFeatureDataCpu.size(), iblEn, snowEn, llEn, acesEn);
					}
				}
			}

			// 2. GPU-copy EnvIBL (t76) & SkyIBL (t77) — tiny 3x1 SH textures, zero stall.
			if (auto* dev = DrawingDevice()) {
				ID3D11ShaderResourceView* iblSRVs[2]{};
				a_ctx->PSGetShaderResources(76, 2, iblSRVs);
				if (iblSRVs[0] && iblSRVs[1]) {
					const bool okEnv = CopySmallTexture2DSRV(dev, a_ctx, iblSRVs[0], g_outdoorEnvIBLTex, g_outdoorEnvIBLSRV);
					const bool okSky = CopySmallTexture2DSRV(dev, a_ctx, iblSRVs[1], g_outdoorSkyIBLTex, g_outdoorSkyIBLSRV);
					if (okEnv && okSky && !g_outdoorIBLLogged) {
						g_outdoorIBLLogged = true;
						logger::info("[NativeMask] Captured outdoor CS IBL textures (t76 EnvIBL + t77 SkyIBL)");
					}
				}
				if (iblSRVs[0]) {
					iblSRVs[0]->Release();
				}
				if (iblSRVs[1]) {
					iblSRVs[1]->Release();
				}
			}

			// 3. Retain AddRef'd SnowCover SRVs (t38..t44) so immutable snow/ice/SnowMap DDS textures stay
			//    resident in VRAM even if SnowCover::ReleaseTextures() clears CS's ComPtrs indoors.
			ID3D11ShaderResourceView* snowSRVs[7]{};
			a_ctx->PSGetShaderResources(38, 7, snowSRVs);
			if (snowSRVs[0] && snowSRVs[6]) {
				for (int i = 0; i < 7; ++i) {
					if (snowSRVs[i] != g_outdoorSnowSRVs[i]) {
						if (g_outdoorSnowSRVs[i]) {
							g_outdoorSnowSRVs[i]->Release();
						}
						g_outdoorSnowSRVs[i] = snowSRVs[i];  // transfer PSGetShaderResources ref
					} else if (snowSRVs[i]) {
						snowSRVs[i]->Release();
					}
				}
				g_outdoorSnowSRVsValid = true;
				if (!g_outdoorSnowLogged) {
					g_outdoorSnowLogged = true;
					logger::info("[NativeMask] Captured outdoor CS SnowCover textures (t38..t44)");
				}
			} else {
				for (auto* s : snowSRVs) {
					if (s) {
						s->Release();
					}
				}
			}
		}

		// Builds/refreshes our exterior-merged copy of Open Shaders FeatureData (PS slot 6) once per b6 update.
		// Preserves current-frame LightLimitFix / Skylighting / PostProcessing while restoring outdoor IBL,
		// CSUtility, LinearLighting, ExponentialHeightFog, and coordinate-aligned SnowCover settings.
		ID3D11Buffer* PrepareExtFeatureDataCB(ID3D11DeviceContext* a_ctx, const DoorwayMaskSpec& a_door) noexcept
		{
			if (!g_csLoaded || !a_ctx || !g_extLightFrame.valid || !a_door.isExterior) {
				return nullptr;
			}
			ObserveCSBuffersOnContext(a_ctx);

			if (!g_csFeatureDataHasCpu.load(std::memory_order_acquire)) {
				return nullptr;
			}
			const std::uint64_t gen = g_csFeatureDataGen.load(std::memory_order_acquire);
			if (gen == 0) {
				return nullptr;
			}
			if (g_extFeatureDataReady && g_extFeatureDataCB && gen == g_extFeatureDataBuiltGen) {
				return g_extFeatureDataCB;
			}

			std::vector<std::uint8_t> local;
			{
				std::scoped_lock lock(g_csFeatureDataLock);
				if (g_csFeatureDataCpu.size() < kCSFeatureDataMinSize) {
					return nullptr;
				}
				local = g_csFeatureDataCpu;
			}

			if (!ValidateFeatureDataLayout(local)) {
				if (!g_csFeatureDataInvariantFailed) {
					g_csFeatureDataInvariantFailed = true;
					logger::warn("[NativeMask] CS FeatureData (b6) layout invariant mismatch (sz=0x{:X}); b6 exterior override skipped",
						local.size());
				}
				g_extFeatureDataReady = false;
				g_extFeatureHasIBL = false;
				g_extFeatureHasSnow = false;
				return nullptr;
			}

			// Keep dynamic linearLighting/ACEScg flags in sync with live CS FeatureData.
			std::uint32_t llEn = 0, acesEn = 0;
			std::memcpy(&llEn, local.data() + kCSFeatureOffLinearLt, sizeof(llEn));
			std::memcpy(&acesEn, local.data() + kCSFeatureOffLinearLt + 4u, sizeof(acesEn));
			g_csLinearLighting = (llEn != 0u);
			g_csACEScg = (acesEn != 0u);

			const bool hasOutdoorB6 = (g_outdoorFeatureDataCpu.size() == local.size()) &&
			                          ValidateFeatureDataLayout(g_outdoorFeatureDataCpu);
			bool  useIBL = false;
			bool  useSnow = false;
			float snowZShift = 0.0f;
			float newMapOff[2]{};

			if (hasOutdoorB6) {
				// Transform host doorway center back to exterior world coordinates: P_ext = R^T * (P_host - T).
				const RE::NiMatrix3 rotT = Transpose3(a_door.toSourceRotate);
				const RE::NiPoint3  extDoorPos = MulMatVec(rotT, a_door.center - a_door.toSourceTranslate);
				const float         doorZShift = a_door.center.z - extDoorPos.z;

				// 1. IBLSettings (+0x420, 0x30): only enable if we have BOTH outdoor EnvIBL (t76) & SkyIBL (t77).
				std::uint32_t outIBLEn = 0;
				std::memcpy(&outIBLEn, g_outdoorFeatureDataCpu.data() + kCSFeatureOffIBL, sizeof(outIBLEn));
				if (outIBLEn != 0u && g_outdoorEnvIBLSRV && g_outdoorSkyIBLSRV) {
					std::memcpy(local.data() + kCSFeatureOffIBL, g_outdoorFeatureDataCpu.data() + kCSFeatureOffIBL, kCSFeatureSizeIBL);
					useIBL = true;
				}

				// 2. CSUtilitySettings (+0x460, 0x130) & LinearLightingSettings (+0x5A0, 0x40).
				std::memcpy(local.data() + kCSFeatureOffCSUtility, g_outdoorFeatureDataCpu.data() + kCSFeatureOffCSUtility, kCSFeatureSizeCSUtility);
				std::memcpy(local.data() + kCSFeatureOffLinearLt, g_outdoorFeatureDataCpu.data() + kCSFeatureOffLinearLt, kCSFeatureSizeLinearLt);

				// 3. ExponentialHeightFogSettings (+0x800, 0x180): shift height bands into host Z space and
				//    disable volumetricFog/mists so merged exterior transparent passes never sample interior 3D
				//    volumetric fog textures (t19/t22) generated for Dragonsreach.
				std::memcpy(local.data() + kCSFeatureOffExpFog, g_outdoorFeatureDataCpu.data() + kCSFeatureOffExpFog, kCSFeatureSizeExpFog);
				if (std::isfinite(doorZShift)) {
					float fh1 = 0.0f, fh2 = 0.0f;
					std::memcpy(&fh1, local.data() + kCSFeatureOffExpFog + kExpFogOffFogHeight, sizeof(fh1));
					std::memcpy(&fh2, local.data() + kCSFeatureOffExpFog + kExpFogOffFogHeight2, sizeof(fh2));
					if (std::isfinite(fh1)) {
						fh1 += doorZShift;
						std::memcpy(local.data() + kCSFeatureOffExpFog + kExpFogOffFogHeight, &fh1, sizeof(fh1));
					}
					if (std::isfinite(fh2)) {
						fh2 += doorZShift;
						std::memcpy(local.data() + kCSFeatureOffExpFog + kExpFogOffFogHeight2, &fh2, sizeof(fh2));
					}
				}
				const std::uint32_t zeroFogFlag = 0u;
				std::memcpy(local.data() + kCSFeatureOffExpFog + kExpFogOffVolumetricEn, &zeroFogFlag, sizeof(zeroFogFlag));
				std::memcpy(local.data() + kCSFeatureOffExpFog + kExpFogOffMistsEn, &zeroFogFlag, sizeof(zeroFogFlag));

				// 4. SnowCoverSettings (+0xB80, 0x160): only enable if t38..t44 are captured and worldspace matches.
				const bool worldMatch = (!g_outdoorFeatureDataWorld || !a_door.worldSpace || g_outdoorFeatureDataWorld == a_door.worldSpace);
				std::uint32_t outSnowEn = 0;
				std::memcpy(&outSnowEn, g_outdoorFeatureDataCpu.data() + kCSFeatureOffSnowCover + kSnowOffEnable, sizeof(outSnowEn));
				if (worldMatch && outSnowEn != 0u && g_outdoorSnowSRVsValid && g_outdoorSnowSRVs[0] && g_outdoorSnowSRVs[6]) {
					std::memcpy(local.data() + kCSFeatureOffSnowCover, g_outdoorFeatureDataCpu.data() + kCSFeatureOffSnowCover, kCSFeatureSizeSnowCover);
					snowZShift = doorZShift;

					float snowHeightOff = 0.0f;
					float mapScale[2]{};
					float mapOffset[2]{};
					std::memcpy(&snowHeightOff, local.data() + kCSFeatureOffSnowCover + kSnowOffHeightOffset, sizeof(snowHeightOff));
					std::memcpy(mapScale, local.data() + kCSFeatureOffSnowCover + kSnowOffMapScale, sizeof(mapScale));
					std::memcpy(mapOffset, local.data() + kCSFeatureOffSnowCover + kSnowOffMapOffset, sizeof(mapOffset));

					if (std::isfinite(snowHeightOff) && std::isfinite(snowZShift)) {
						snowHeightOff += snowZShift;
						std::memcpy(local.data() + kCSFeatureOffSnowCover + kSnowOffHeightOffset, &snowHeightOff, sizeof(snowHeightOff));
					}
					if (std::isfinite(mapScale[0]) && std::isfinite(mapScale[1]) &&
					    std::isfinite(mapOffset[0]) && std::isfinite(mapOffset[1])) {
						mapOffset[0] += (extDoorPos.x - a_door.center.x) * mapScale[0];
						mapOffset[1] += (extDoorPos.y - a_door.center.y) * mapScale[1];
						std::memcpy(local.data() + kCSFeatureOffSnowCover + kSnowOffMapOffset, mapOffset, sizeof(mapOffset));
						newMapOff[0] = mapOffset[0];
						newMapOff[1] = mapOffset[1];
					}
					// Clear interior fire-melt spheres and disable host-space PBR landscape grid lookup (t46).
					const std::uint32_t zeroU = 0u;
					std::memcpy(local.data() + kCSFeatureOffSnowCover + kSnowOffFireMeltCount, &zeroU, sizeof(zeroU));
					std::memcpy(local.data() + kCSFeatureOffSnowCover + kSnowOffLandscapeMode, &zeroU, sizeof(zeroU));
					useSnow = true;
				}
			} else {
				// Cold interior load fallback (no prior outdoor snapshot): disable indoor IBL (prevents merged
				// outdoor meshes from sampling indoor t76/t77), indoor height/volumetric fog & mists (prevents
				// indoor sunlight attenuation and 3D fog sampling), and SnowCover (prevents unbound t38..t44 reads).
				const std::uint32_t zeroU = 0u;
				std::memcpy(local.data() + kCSFeatureOffIBL, &zeroU, sizeof(zeroU));
				std::memcpy(local.data() + kCSFeatureOffExpFog, &zeroU, sizeof(zeroU));
				std::memcpy(local.data() + kCSFeatureOffExpFog + kExpFogOffVolumetricEn, &zeroU, sizeof(zeroU));
				std::memcpy(local.data() + kCSFeatureOffExpFog + kExpFogOffMistsEn, &zeroU, sizeof(zeroU));
				std::memcpy(local.data() + kCSFeatureOffSnowCover + kSnowOffEnable, &zeroU, sizeof(zeroU));
			}

			const UINT neededSize = static_cast<UINT>(local.size());
			if (!g_extFeatureDataCB || g_extFeatureDataCBSize != neededSize) {
				if (g_extFeatureDataCB) {
					g_extFeatureDataCB->Release();
					g_extFeatureDataCB = nullptr;
					g_extFeatureDataCBSize = 0;
				}
				auto* dev = DrawingDevice();
				if (!dev) {
					return nullptr;
				}
				D3D11_BUFFER_DESC desc{};
				desc.ByteWidth = neededSize;
				desc.Usage = D3D11_USAGE_DYNAMIC;
				desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
				if (FAILED(dev->CreateBuffer(&desc, nullptr, &g_extFeatureDataCB)) || !g_extFeatureDataCB) {
					return nullptr;
				}
				g_extFeatureDataCBSize = neededSize;
			}

			D3D11_MAPPED_SUBRESOURCE mapped{};
			const auto               orig = Originals(a_ctx);
			const HRESULT            hr = orig.map
			                                  ? orig.map(a_ctx, g_extFeatureDataCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)
			                                  : a_ctx->Map(g_extFeatureDataCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
			if (FAILED(hr) || !mapped.pData) {
				return nullptr;
			}
			std::memcpy(mapped.pData, local.data(), neededSize);
			if (orig.unmap) {
				orig.unmap(a_ctx, g_extFeatureDataCB, 0);
			} else {
				a_ctx->Unmap(g_extFeatureDataCB, 0);
			}

			g_extFeatureDataBuiltGen = gen;
			g_extFeatureDataReady = true;
			g_extFeatureHasIBL = useIBL;
			g_extFeatureHasSnow = useSnow;
			if (!g_csFeatureDataLogged) {
				g_csFeatureDataLogged = true;
				logger::info("[NativeMask] CS FeatureData (b6) exterior override active (size=0x{:X}, outdoorSnap={}, ibl={}, snow={}, snowZShift={:.1f}, mapOff=({:.4f},{:.4f}))",
					neededSize, hasOutdoorB6, useIBL, useSnow, snowZShift, newMapOff[0], newMapOff[1]);
			}
			return g_extFeatureDataCB;
		}

		struct BoundState
		{
			bool                      cut = false;
			ID3D11GeometryShader*     prevGS = nullptr;
			ID3D11Buffer*             prevCB = nullptr;
			bool                      swappedPSCB4 = false;
			ID3D11Buffer*             prevPSCB4 = nullptr;
			bool                      swappedPSCB5 = false;
			ID3D11Buffer*             prevPSCB5 = nullptr;
			bool                      swappedVSCB5 = false;
			ID3D11Buffer*             prevVSCB5 = nullptr;
			bool                      swappedPSCB6 = false;
			ID3D11Buffer*             prevPSCB6 = nullptr;
			bool                      swappedIBLSRVs = false;
			ID3D11ShaderResourceView* prevIBLSRVs[2]{};
			bool                      swappedSnowSRVs = false;
			ID3D11ShaderResourceView* prevSnowSRVs[7]{};
		} g_bound;

		bool HasTriangles(const RE::BSGeometry* a_shape) noexcept
		{
			const auto type = a_shape->type.get();
			return type != RE::BSGeometry::Type::kLines &&
			       type != RE::BSGeometry::Type::kDynamicLines &&
			       type != RE::BSGeometry::Type::kParticles &&
			       type != RE::BSGeometry::Type::kStripParticles &&
			       type != RE::BSGeometry::Type::kInstanceGroup;
		}

		std::unordered_set<std::string> g_uncutDiagSeen;

		void UnbindPass()
		{
			g_previewDraw = {};
			g_dropDraws = false;
			if (std::exchange(g_bound.cut, false)) {
				if (auto* ctx = DrawingContext()) {
					ctx->GSSetShader(g_bound.prevGS, nullptr, 0);
					ctx->GSSetConstantBuffers(0, 1, &g_bound.prevCB);
				}
				if (g_bound.prevGS) {
					g_bound.prevGS->Release();
					g_bound.prevGS = nullptr;
				}
				if (g_bound.prevCB) {
					g_bound.prevCB->Release();
					g_bound.prevCB = nullptr;
				}
			}
			if (std::exchange(g_bound.swappedPSCB4, false)) {
				if (auto* ctx = DrawingContext()) {
					ctx->PSSetConstantBuffers(4, 1, &g_bound.prevPSCB4);
				}
				if (g_bound.prevPSCB4) {
					g_bound.prevPSCB4->Release();
					g_bound.prevPSCB4 = nullptr;
				}
			}
			if (std::exchange(g_bound.swappedPSCB5, false)) {
				if (auto* ctx = DrawingContext()) {
					ctx->PSSetConstantBuffers(5, 1, &g_bound.prevPSCB5);
				}
				if (g_bound.prevPSCB5) {
					g_bound.prevPSCB5->Release();
					g_bound.prevPSCB5 = nullptr;
				}
			}
			if (std::exchange(g_bound.swappedVSCB5, false)) {
				if (auto* ctx = DrawingContext()) {
					ctx->VSSetConstantBuffers(5, 1, &g_bound.prevVSCB5);
				}
				if (g_bound.prevVSCB5) {
					g_bound.prevVSCB5->Release();
					g_bound.prevVSCB5 = nullptr;
				}
			}
			if (std::exchange(g_bound.swappedPSCB6, false)) {
				if (auto* ctx = DrawingContext()) {
					ctx->PSSetConstantBuffers(6, 1, &g_bound.prevPSCB6);
				}
				if (g_bound.prevPSCB6) {
					g_bound.prevPSCB6->Release();
					g_bound.prevPSCB6 = nullptr;
				}
			}
			if (std::exchange(g_bound.swappedIBLSRVs, false)) {
				if (auto* ctx = DrawingContext()) {
					ctx->PSSetShaderResources(76, 2, g_bound.prevIBLSRVs);
				}
				for (auto*& srv : g_bound.prevIBLSRVs) {
					if (srv) {
						srv->Release();
						srv = nullptr;
					}
				}
			}
			if (std::exchange(g_bound.swappedSnowSRVs, false)) {
				if (auto* ctx = DrawingContext()) {
					ctx->PSSetShaderResources(38, 7, g_bound.prevSnowSRVs);
				}
				for (auto*& srv : g_bound.prevSnowSRVs) {
					if (srv) {
						srv->Release();
						srv = nullptr;
					}
				}
			}
		}

		void BindExtCSPass(
			ID3D11DeviceContext*   a_ctx,
			const DoorwayMaskSpec& a_door,
			bool                   a_wantVSB5,
			bool                   a_wantIBL,
			bool                   a_wantSnow,
			bool                   a_rescuePerShaderSnow) noexcept
		{
			if (!a_ctx || g_dropDraws || !g_csLoaded) {
				return;
			}
			if (auto* extB5 = PrepareExtSharedDataCB(a_ctx)) {
				if (g_bound.prevPSCB5) {
					g_bound.prevPSCB5->Release();
					g_bound.prevPSCB5 = nullptr;
				}
				a_ctx->PSGetConstantBuffers(5, 1, &g_bound.prevPSCB5);
				a_ctx->PSSetConstantBuffers(5, 1, &extB5);
				g_bound.swappedPSCB5 = true;
				++g_stats.csSharedSwaps;
				if (a_wantVSB5) {
					if (g_bound.prevVSCB5) {
						g_bound.prevVSCB5->Release();
						g_bound.prevVSCB5 = nullptr;
					}
					a_ctx->VSGetConstantBuffers(5, 1, &g_bound.prevVSCB5);
					a_ctx->VSSetConstantBuffers(5, 1, &extB5);
					g_bound.swappedVSCB5 = true;
				}
			}
			if (auto* extB6 = PrepareExtFeatureDataCB(a_ctx, a_door)) {
				if (g_bound.prevPSCB6) {
					g_bound.prevPSCB6->Release();
					g_bound.prevPSCB6 = nullptr;
				}
				a_ctx->PSGetConstantBuffers(6, 1, &g_bound.prevPSCB6);
				a_ctx->PSSetConstantBuffers(6, 1, &extB6);
				g_bound.swappedPSCB6 = true;
				++g_stats.csFeatureSwaps;

				if (a_wantIBL && g_extFeatureHasIBL && g_outdoorEnvIBLSRV && g_outdoorSkyIBLSRV) {
					for (auto*& s : g_bound.prevIBLSRVs) {
						if (s) {
							s->Release();
							s = nullptr;
						}
					}
					a_ctx->PSGetShaderResources(76, 2, g_bound.prevIBLSRVs);
					ID3D11ShaderResourceView* extIBL[2] = { g_outdoorEnvIBLSRV, g_outdoorSkyIBLSRV };
					a_ctx->PSSetShaderResources(76, 2, extIBL);
					g_bound.swappedIBLSRVs = true;
					++g_stats.csIBLSwaps;
				}
				if (a_wantSnow && g_extFeatureHasSnow && g_outdoorSnowSRVsValid && g_outdoorSnowSRVs[0] && g_outdoorSnowSRVs[6]) {
					for (auto*& s : g_bound.prevSnowSRVs) {
						if (s) {
							s->Release();
							s = nullptr;
						}
					}
					a_ctx->PSGetShaderResources(38, 7, g_bound.prevSnowSRVs);
					a_ctx->PSSetShaderResources(38, 7, g_outdoorSnowSRVs);
					g_bound.swappedSnowSRVs = true;
					++g_stats.csSnowSwaps;

					// Adversarial rescue (BSLightingShader only — RunGrass.hlsl never tests SnowInactive):
					// SnowCover::OnRenderPassBegin runs CPU IsSnowFree() using unshifted host-space worldBounds
					// indoors and can falsely set SnowInactive (1<<21) in PerShader (b4).
					// Clear SnowInactive ONLY when slot 4 actually holds g_csPerShaderCB and NoSnow (1<<25) is clear.
					if (a_rescuePerShaderSnow) {
						std::vector<std::uint8_t> b4Local;
						{
							std::scoped_lock lock(g_csPerShaderLock);
							if (g_csPerShaderValid && g_csPerShaderCpu.size() >= kCSPerShaderMinSize) {
								b4Local = g_csPerShaderCpu;
							}
						}
						if (b4Local.size() >= kCSPerShaderMinSize) {
							std::uint32_t extraDesc = 0;
							std::memcpy(&extraDesc, b4Local.data() + 0x08u, sizeof(extraDesc));
							if ((extraDesc & kCSExtraSnowInact) != 0u && (extraDesc & kCSExtraNoSnow) == 0u) {
								ID3D11Buffer* curB4 = nullptr;
								a_ctx->PSGetConstantBuffers(4, 1, &curB4);
								const bool slotMatches = (curB4 != nullptr && curB4 == g_csPerShaderCB.load(std::memory_order_relaxed));
								if (slotMatches) {
									extraDesc &= ~kCSExtraSnowInact;
									std::memcpy(b4Local.data() + 0x08u, &extraDesc, sizeof(extraDesc));
									const UINT neededB4Size = static_cast<UINT>(b4Local.size());
									if (!g_extPerShaderCB || g_extPerShaderCBSize != neededB4Size) {
										if (g_extPerShaderCB) {
											g_extPerShaderCB->Release();
											g_extPerShaderCB = nullptr;
											g_extPerShaderCBSize = 0;
										}
										if (auto* dev = DrawingDevice()) {
											D3D11_BUFFER_DESC desc{};
											desc.ByteWidth = neededB4Size;
											desc.Usage = D3D11_USAGE_DYNAMIC;
											desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
											desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
											if (SUCCEEDED(dev->CreateBuffer(&desc, nullptr, &g_extPerShaderCB)) && g_extPerShaderCB) {
												g_extPerShaderCBSize = neededB4Size;
											}
										}
									}
									bool swapped = false;
									if (g_extPerShaderCB) {
										D3D11_MAPPED_SUBRESOURCE mapped{};
										const auto               orig = Originals(a_ctx);
										const HRESULT            hr = orig.map
										                                  ? orig.map(a_ctx, g_extPerShaderCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)
										                                  : a_ctx->Map(g_extPerShaderCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
										if (SUCCEEDED(hr) && mapped.pData) {
											std::memcpy(mapped.pData, b4Local.data(), neededB4Size);
											if (orig.unmap) {
												orig.unmap(a_ctx, g_extPerShaderCB, 0);
											} else {
												a_ctx->Unmap(g_extPerShaderCB, 0);
											}
											if (g_bound.prevPSCB4) {
												g_bound.prevPSCB4->Release();
												g_bound.prevPSCB4 = nullptr;
											}
											g_bound.prevPSCB4 = curB4;  // transfer ref from PSGetConstantBuffers
											a_ctx->PSSetConstantBuffers(4, 1, &g_extPerShaderCB);
											g_bound.swappedPSCB4 = true;
											++g_stats.csSnowFlagRescues;
											swapped = true;
										}
									}
									if (!swapped) {
										curB4->Release();
									}
								} else if (curB4) {
									curB4->Release();
								}
							}
						}
					}
				}
			}
		}

		void BindPass(const RE::BSRenderPass* a_pass, const char* a_shaderTypeName)
		{
			if (g_bound.cut || g_dropDraws) {
				UnbindPass();
			}
			if (!g_job.active) {
				return;
			}
			auto*       ctx = DrawingContext();
			const bool  hasTri = HasTriangles(a_pass->geometry);
			const auto* curVS = CurrentVertexShader();
			auto* const clipper = hasTri ? GeometryShaderFor(ctx, curVS, a_shaderTypeName) : nullptr;
			const int   pieces = g_job.skip ? 0 : g_job.pieces;
			if (!clipper || !EnsurePlaneBuffer()) {
				if (g_job.skip) {
					g_dropDraws = true;
					EnsureContextHooks(DrawingContext());
					++g_stats.drawsDropped;
				} else {
					++g_stats.drawsUncutNoGS;
					if (g_uncutDiagSeen.size() < 12) {
						const auto  gType = static_cast<int>(a_pass->geometry->type.get());
						const auto  vsId = curVS ? curVS->id : 0u;
						const char* reason = !hasTri ? "nonTri" : "noGS";
						const auto  key = std::format("{}:{}:{}:{:X}", reason, a_shaderTypeName ? a_shaderTypeName : "?", gType, vsId);
						if (g_uncutDiagSeen.insert(key).second) {
							const char* gName = (a_pass->geometry->name.c_str() && *a_pass->geometry->name.c_str())
							                        ? a_pass->geometry->name.c_str()
							                        : "unnamed";
							logger::info("[NativeMask] uncutNoGS diag: reason={} shader={} geoType={} vsId=0x{:X} geo='{}' r={:.1f}",
								reason, a_shaderTypeName ? a_shaderTypeName : "?", gType, vsId, gName, a_pass->geometry->worldBound.radius);
						}
					}
					g_bound.cut = false;
					g_dropDraws = true;
					EnsureContextHooks(DrawingContext());
				}
				return;
			}
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (!ctx || FAILED(ctx->Map(g_planeBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				++g_stats.drawsUncut;
				return;
			}
			auto* block = static_cast<PlaneBlock*>(mapped.pData);
			if (pieces > 0) {
				std::memcpy(block->piece, g_job.piece, sizeof(Piece) * pieces);
			}
			block->pieces[0] = static_cast<std::uint32_t>(pieces);
			block->pieces[1] = block->pieces[2] = block->pieces[3] = 0;
			ctx->Unmap(g_planeBuffer, 0);
			ctx->GSGetShader(&g_bound.prevGS, nullptr, nullptr);
			ctx->GSGetConstantBuffers(0, 1, &g_bound.prevCB);
			ctx->GSSetShader(clipper, nullptr, 0);
			ctx->GSSetConstantBuffers(0, 1, &g_planeBuffer);
			g_bound.cut = true;
			++g_stats.drawsCut;
			g_stats.piecesDrawn += pieces;
			g_health.cut.fetch_add(1, std::memory_order_relaxed);
			EvaluateClipHealth();
		}

		struct DoorwaySkyPipeline
		{
			bool                     attempted = false;
			bool                     ready = false;
			ID3D11VertexShader*      vs = nullptr;
			ID3D11PixelShader*       ps = nullptr;
			ID3D11PixelShader*       psAtmo = nullptr;
			ID3D11Buffer*            cb = nullptr;
			ID3D11DepthStencilState* dss = nullptr;
			ID3D11RasterizerState*   rs = nullptr;
			ID3D11BlendState*        bs = nullptr;
		} g_skyBackdrop;

		struct alignas(16) SkyBackdropCB
		{
			float clipPos[4][4];
			float rayVS[4][4];        // corners[i] - eye in host space
			float extDir[4][4];       // MulMatVec(rotT, corners[i] - eye)
			float upper[4];           // color-space-converted sky upper
			float horizon[4];         // color-space-converted sky horizon
			float lower[4];           // color-space-converted sky lower
			float sunColor[4];        // color-space-converted sun color
			float sunDir[4];          // xyz = extTowardSun, w = farDepth (0.0 Reverse-Z / 1.0 Standard-Z)
			float depthParams[4];     // xy = rtViewportSize, zw = depthTexSize * scale
			float preFogParams[4];    // xy = preFogTexSize * scale, z = hasPreFog, w = 0
			float cameraData[4];      // x = far, y = near, z = far - near, w = far * near
			float camForward[4];      // xyz = camera forward unit vector in host space, w = 0
			float doorPlane[4];       // xyz = a_door.inward, w = dot(a_door.center - eye, a_door.inward)
			float fogNearCol[4];      // color-space-converted exterior fogNearColor, w = hasFog (1.0/0.0)
			float fogFarCol[4];       // color-space-converted exterior fogFarColor, w = 0
			float fogParams[4];       // x = fogNear, y = fogFar, z = fogPower, w = fogMax
		};

		bool EnsureSkyBackdropPipeline(ID3D11Device* a_dev)
		{
			if (g_skyBackdrop.attempted) {
				return g_skyBackdrop.ready;
			}
			g_skyBackdrop.attempted = true;
			if (!a_dev) {
				return false;
			}
			const auto& procs = GetShaderCompilerProcs();
			if (!procs.compile) {
				return false;
			}
			static constexpr char kSrc[] = R"(
				Texture2D<float>  DepthTex  : register(t0);
				Texture2D<float4> PreFogTex : register(t1);
				cbuffer SkyCB : register(b0) {
					float4 ClipPos[4];
					float4 RayVS[4];
					float4 ExtDir[4];
					float4 Upper;
					float4 Horizon;
					float4 Lower;
					float4 SunColor;
					float4 SunDir;
					float4 DepthParams;
					float4 PreFogParams;
					float4 CameraData;
					float4 CamForward;
					float4 DoorPlane;
					float4 FogNearCol;
					float4 FogFarCol;
					float4 FogParams;
				};
				struct VSOut {
					float4 pos    : SV_Position;
					float3 rayVS  : TEXCOORD0;
					float3 extDir : TEXCOORD1;
				};
				VSOut VS(uint id : SV_VertexID) {
					static const uint kIdx[6] = { 0, 1, 2, 0, 2, 3 };
					uint vi = kIdx[id];
					VSOut o;
					o.pos = ClipPos[vi];
					o.rayVS = RayVS[vi].xyz;
					o.extDir = ExtDir[vi].xyz;
					return o;
				}
				float3 ProceduralSky(float3 rawDir) {
					float3 dir = normalize(rawDir);
					float elev = dir.z;
					float3 col = (elev >= 0.0)
						? lerp(Horizon.rgb, Upper.rgb, saturate(pow(max(elev, 1e-5), 0.6)))
						: lerp(Horizon.rgb, Lower.rgb, saturate(-elev * 4.0));
					if (SunDir.z > -0.08) {
						float cosS = saturate(dot(dir, SunDir.xyz));
						float glow = 0.18 * pow(cosS, 24.0) + 0.90 * smoothstep(0.9991, 0.99985, cosS);
						col += SunColor.rgb * glow;
					}
					return max(col, 0.0);
				}
				// Fallback pass (when ISSAOComposite hook is unavailable): fills far-plane sky pixels only.
				float4 PS(VSOut i) : SV_Target {
					float2 uv = i.pos.xy / max(DepthParams.xy, float2(1.0, 1.0));
					int2 maxCoord = max(int2(DepthParams.zw) - int2(1, 1), int2(0, 0));
					int2 dCoord = clamp(int2(uv * DepthParams.zw), int2(0, 0), maxCoord);
					float d = DepthTex.Load(int3(dCoord, 0)).x;
					if (abs(d - SunDir.w) > 4e-6) {
						discard;
					}
					return float4(ProceduralSky(i.extDir), 1.0);
				}
				// M4e: Exact SceneGamma (1.6) <-> Linear (sRGB / ACEScg AP1) conversion matching
				// Open Shaders Color.hlsli:496-507 & ISSAOComposite.hlsl:147-149/269-270.
				float3 SafePow3(float3 v, float e) {
					float3 a = abs(v);
					float3 p = pow(max(a, 1e-7), e);
					return sign(v) * ((a > 1e-7) ? p : float3(0.0, 0.0, 0.0));
				}
				float3 SceneGammaToLinear(float3 c, float mode) {
					if (mode < 0.5) {
						return c;
					}
					float3 lin = SafePow3(c, 1.6);
					if (mode > 1.5) {
						static const float3x3 kSRGBToAP1 = float3x3(
							0.6130974024, 0.3395231461, 0.0473794514,
							0.0701937225, 0.9163538791, 0.0134523986,
							0.0206155929, 0.1095697729, 0.8698146341);
						lin = mul(kSRGBToAP1, lin);
					}
					return lin;
				}
				float3 SceneLinearToGamma(float3 c, float mode) {
					if (mode < 0.5) {
						return c;
					}
					float3 srgb = c;
					if (mode > 1.5) {
						static const float3x3 kAP1TosRGB = float3x3(
							 1.7050509926, -0.6217921205, -0.0832588722,
							-0.1302564175,  1.1408047365, -0.0105483190,
							-0.0240033568, -0.1289689761,  1.1529723328);
						srgb = mul(kAP1TosRGB, c);
					}
					return SafePow3(srgb, 1.0 / 1.6);
				}
				// M4d/M4e Primary pass (runs right after ISSAOComposite, reading pre-fog RT 0x71):
				// - Discards interior foreground pixels (linZ < doorLinZ - 2.0) -> 100% untouched interior fog & SAO.
				// - Restores real pre-fog Skybox + 32-layer relit Clouds + Procedural Sun on sky pixels.
				// - Strips Dragonsreach's black interior fog from exterior geometry & distant LOD and applies
				//   exterior atmospheric distance fog + horizon haze in the exact Linear / SceneGamma color space.
				float4 PSAtmo(VSOut i) : SV_Target {
					float2 uv = i.pos.xy / max(DepthParams.xy, float2(1.0, 1.0));
					int2 maxDCoord = max(int2(DepthParams.zw) - int2(1, 1), int2(0, 0));
					int2 dCoord = clamp(int2(uv * DepthParams.zw), int2(0, 0), maxDCoord);
					float d = DepthTex.Load(int3(dCoord, 0)).x;

					bool reverseZ = (SunDir.w < 0.5);
					bool isSky = (abs(d - SunDir.w) <= 4e-6);

					int2 maxCCoord = max(int2(PreFogParams.xy) - int2(1, 1), int2(0, 0));
					int2 cCoord = clamp(int2(uv * PreFogParams.xy), int2(0, 0), maxCCoord);
					float3 preFog = PreFogTex.Load(int3(cCoord, 0)).rgb;

					if (isSky) {
						float skyLum = preFog.r + preFog.g + preFog.b;
						if (skyLum > 1e-4) {
							return float4(max(preFog, 0.0), 1.0);
						}
						return float4(max(SceneLinearToGamma(ProceduralSky(i.extDir), PreFogParams.w), 0.0), 1.0);
					}

					float3 ray = i.rayVS;
					float rayFwd = max(dot(ray, CamForward.xyz), 1e-4);
					float denomZ = reverseZ
						? max(d * CameraData.z + CameraData.y, 1e-6)
						: max(-d * CameraData.z + CameraData.x, 1e-6);
					float linZ = CameraData.w / denomZ;

					float doorLinZ = 0.0;
					if (DoorPlane.w > 0.0) {
						float denomP = dot(ray, DoorPlane.xyz);
						if (denomP > 1e-4) {
							float t = DoorPlane.w / denomP;
							doorLinZ = dot(ray * t, CamForward.xyz);
						}
					}
					if (linZ < doorLinZ - 2.0) {
						discard;
					}

					if (FogNearCol.w <= 0.5) {
						return float4(max(preFog, 0.0), 1.0);
					}

					float worldDist = linZ * (length(ray) / rayFwd);
					float tFog = saturate((worldDist - FogParams.x) / max(FogParams.y - FogParams.x, 1.0));
					float fogAmt = pow(tFog, max(FogParams.z, 0.05)) * saturate(FogParams.w);
					float farHaze = saturate((worldDist - 25000.0) / 220000.0) * 0.55 * saturate(max(FogParams.w, 0.45));
					float combinedFog = saturate(max(fogAmt, farHaze));
					float3 fogCol = lerp(FogNearCol.rgb, FogFarCol.rgb, tFog);
					float3 linPre = SceneGammaToLinear(preFog, PreFogParams.w);
					float3 linOut = lerp(linPre, fogCol, combinedFog);
					float3 outCol = SceneLinearToGamma(linOut, PreFogParams.w);
					return float4(max(outCol, 0.0), 1.0);
				}
			)";
			ID3DBlob* vsBlob = nullptr;
			ID3DBlob* psBlob = nullptr;
			ID3DBlob* psAtmoBlob = nullptr;
			ID3DBlob* err = nullptr;
			const HRESULT hrVS = procs.compile(kSrc, sizeof(kSrc) - 1, "LFSkyBackdrop", nullptr, nullptr, "VS", "vs_5_0",
				D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &err);
			if (FAILED(hrVS) || !vsBlob) {
				logger::warn("[NativeMask] SkyBackdrop VS compile failed: {}",
					err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
				if (err) {
					err->Release();
				}
				if (vsBlob) {
					vsBlob->Release();
				}
				return false;
			}
			if (err) {
				err->Release();
				err = nullptr;
			}
			const HRESULT hrPS = procs.compile(kSrc, sizeof(kSrc) - 1, "LFSkyBackdrop", nullptr, nullptr, "PS", "ps_5_0",
				D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &err);
			if (FAILED(hrPS) || !psBlob) {
				logger::warn("[NativeMask] SkyBackdrop PS compile failed: {}",
					err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
				if (err) {
					err->Release();
				}
				vsBlob->Release();
				if (psBlob) {
					psBlob->Release();
				}
				return false;
			}
			if (err) {
				err->Release();
				err = nullptr;
			}
			const HRESULT hrAtmo = procs.compile(kSrc, sizeof(kSrc) - 1, "LFSkyBackdrop", nullptr, nullptr, "PSAtmo", "ps_5_0",
				D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psAtmoBlob, &err);
			if (FAILED(hrAtmo) || !psAtmoBlob) {
				logger::warn("[NativeMask] SkyBackdrop PSAtmo compile failed: {}",
					err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
				if (err) {
					err->Release();
				}
				vsBlob->Release();
				psBlob->Release();
				if (psAtmoBlob) {
					psAtmoBlob->Release();
				}
				return false;
			}
			if (err) {
				err->Release();
			}

			D3D11_BUFFER_DESC cbDesc{};
			cbDesc.ByteWidth = sizeof(SkyBackdropCB);
			cbDesc.Usage = D3D11_USAGE_DYNAMIC;
			cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

			D3D11_DEPTH_STENCIL_DESC dsDesc{};
			dsDesc.DepthEnable = FALSE;
			dsDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;

			D3D11_RASTERIZER_DESC rsDesc{};
			rsDesc.FillMode = D3D11_FILL_SOLID;
			rsDesc.CullMode = D3D11_CULL_NONE;
			rsDesc.DepthClipEnable = TRUE;

			D3D11_BLEND_DESC bsDesc{};
			bsDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

			const bool ok =
				SUCCEEDED(a_dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_skyBackdrop.vs)) &&
				SUCCEEDED(a_dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_skyBackdrop.ps)) &&
				SUCCEEDED(a_dev->CreatePixelShader(psAtmoBlob->GetBufferPointer(), psAtmoBlob->GetBufferSize(), nullptr, &g_skyBackdrop.psAtmo)) &&
				SUCCEEDED(a_dev->CreateBuffer(&cbDesc, nullptr, &g_skyBackdrop.cb)) &&
				SUCCEEDED(a_dev->CreateDepthStencilState(&dsDesc, &g_skyBackdrop.dss)) &&
				SUCCEEDED(a_dev->CreateRasterizerState(&rsDesc, &g_skyBackdrop.rs)) &&
				SUCCEEDED(a_dev->CreateBlendState(&bsDesc, &g_skyBackdrop.bs));
			vsBlob->Release();
			psBlob->Release();
			psAtmoBlob->Release();
			g_skyBackdrop.ready = ok;
			logger::info("[NativeMask] Doorway sky/atmosphere pipeline {}", ok ? "ready" : "failed");
			return ok;
		}

		bool DrawDoorwayAtmospherePass(
			const DoorwayMaskSpec& a_door,
			RE::RENDER_TARGET      a_preFogSrcRT,
			RE::RENDER_TARGET      a_dstRT) noexcept
		{
			if (!a_door.isExterior || !g_extLightFrame.valid) {
				return false;
			}
			auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
			auto* data = renderer ? RE::BSGraphics::Renderer::GetRendererData() : nullptr;
			auto* ctx = data ? reinterpret_cast<ID3D11DeviceContext*>(data->context) : nullptr;
			if (!ctx) {
				return false;
			}
			auto* dev = DrawingDevice();
			if (!EnsureSkyBackdropPipeline(dev)) {
				return false;
			}
			if (!UpdateClipTransform(a_door)) {
				return false;
			}

			const std::size_t dstIdx = static_cast<std::size_t>(a_dstRT);
			if (dstIdx >= RE::RENDER_TARGETS::kTOTAL) {
				return false;
			}
			const auto& mainRT = data->renderTargets[dstIdx];
			const auto& mainDS = data->depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
			auto*       rtv = reinterpret_cast<ID3D11RenderTargetView*>(mainRT.RTV);
			auto*       depthSRV = reinterpret_cast<ID3D11ShaderResourceView*>(mainDS.depthSRV);
			auto*       rtTex = reinterpret_cast<ID3D11Texture2D*>(mainRT.texture);
			auto*       dsTex = reinterpret_cast<ID3D11Texture2D*>(mainDS.texture);
			if (!rtv || !depthSRV || !rtTex || !dsTex) {
				return false;
			}

			ID3D11ShaderResourceView* preFogSRV = nullptr;
			ID3D11Texture2D*          preFogTex = nullptr;
			const bool                wantPreFog = (a_preFogSrcRT != RE::RENDER_TARGETS::kNONE &&
			                                        a_preFogSrcRT != a_dstRT &&
			                                        static_cast<std::size_t>(a_preFogSrcRT) < RE::RENDER_TARGETS::kTOTAL);
			if (wantPreFog) {
				const auto& srcRT = data->renderTargets[static_cast<std::size_t>(a_preFogSrcRT)];
				preFogSRV = reinterpret_cast<ID3D11ShaderResourceView*>(srcRT.SRV);
				preFogTex = reinterpret_cast<ID3D11Texture2D*>(srcRT.texture);
			}
			const bool useAtmo = (preFogSRV != nullptr && preFogTex != nullptr && g_skyBackdrop.psAtmo != nullptr);

			D3D11_TEXTURE2D_DESC rtDesc{};
			D3D11_TEXTURE2D_DESC dsDesc{};
			D3D11_TEXTURE2D_DESC preDesc{};
			rtTex->GetDesc(&rtDesc);
			dsTex->GetDesc(&dsDesc);
			if (rtDesc.Width == 0 || rtDesc.Height == 0 || dsDesc.Width == 0 || dsDesc.Height == 0 || dsDesc.SampleDesc.Count != 1) {
				return false;
			}
			if (useAtmo) {
				preFogTex->GetDesc(&preDesc);
				if (preDesc.Width == 0 || preDesc.Height == 0 || preDesc.SampleDesc.Count != 1) {
					return false;
				}
			}

			const RE::NiPoint3 eye = CurrentPosAdjust();
			const RE::NiPoint3 offset = eye - a_door.center;
			const float        eyeDist = offset.x * a_door.inward.x + offset.y * a_door.inward.y + offset.z * a_door.inward.z;
			RE::NiPoint3       quadCenter = a_door.center;
			if (eyeDist > -2.0f) {
				quadCenter = a_door.center + a_door.inward * (eyeDist + 2.0f);
			}

			const float        hw = a_door.halfWidth + 0.75f;
			const float        hh = a_door.halfHeight + 0.75f;
			const RE::NiPoint3 corners[4] = {
				quadCenter - a_door.right * hw + a_door.up * hh,  // TL
				quadCenter + a_door.right * hw + a_door.up * hh,  // TR
				quadCenter + a_door.right * hw - a_door.up * hh,  // BR
				quadCenter - a_door.right * hw - a_door.up * hh   // BL
			};

			// Auto-detect Reverse-Z (0.0 far) vs Standard-Z (1.0 far) and camera near/far from WorldRootCamera.
			RE::NiPoint3 fwd = a_door.inward;
			float        camNear = 15.0f;
			float        camFar = 368640.0f;
			if (auto* cam = RE::Main::WorldRootCamera()) {
				const auto& cr = cam->world.rotate;
				RE::NiPoint3 cf{ cr.entry[0][0], cr.entry[1][0], cr.entry[2][0] };
				if (cf.SqrLength() > 1e-4f) {
					cf.Unitize();
					fwd = cf;
				}
				const auto& fr = cam->GetRuntimeData2().viewFrustum;
				if (std::isfinite(fr.fNear) && std::isfinite(fr.fFar) && fr.fNear > 0.1f && fr.fFar > fr.fNear) {
					camNear = fr.fNear;
					camFar = fr.fFar;
				}
			}
			const auto   pNear = TransformPoint(g_clipTransform.convention, eye + fwd * 64.0f);
			const auto   pFar = TransformPoint(g_clipTransform.convention, eye + fwd * 4096.0f);
			const bool   projValid = (pNear[3] > 1e-3 && pFar[3] > 1e-3);
			const bool   floatDepth = (dsDesc.Format == DXGI_FORMAT_R32_TYPELESS ||
			                           dsDesc.Format == DXGI_FORMAT_D32_FLOAT ||
			                           dsDesc.Format == DXGI_FORMAT_R32G8X24_TYPELESS);
			const bool   reverseZ = (g_csLoaded && floatDepth) ? true : (projValid ? ((pFar[2] / pFar[3]) < (pNear[2] / pNear[3])) : floatDepth);
			const float  farDepth = reverseZ ? 0.0f : 1.0f;

			const RE::NiMatrix3 rotT = Transpose3(a_door.toSourceRotate);
			SkyBackdropCB       cb{};
			bool                anyInFront = false;
			for (int i = 0; i < 4; ++i) {
				const auto c = TransformPoint(g_clipTransform.convention, corners[i]);
				if (c[3] > 1e-3) {
					anyInFront = true;
				}
				cb.clipPos[i][0] = static_cast<float>(c[0]);
				cb.clipPos[i][1] = static_cast<float>(c[1]);
				// Keep z strictly inside [0, w] so hardware frustum clips only against w > 0 and XY edges.
				cb.clipPos[i][2] = static_cast<float>(0.5 * c[3]);
				cb.clipPos[i][3] = static_cast<float>(c[3]);
				const RE::NiPoint3 rv = corners[i] - eye;
				cb.rayVS[i][0] = rv.x;
				cb.rayVS[i][1] = rv.y;
				cb.rayVS[i][2] = rv.z;
				cb.rayVS[i][3] = 0.0f;
				const RE::NiPoint3 ed = MulMatVec(rotT, rv);
				cb.extDir[i][0] = ed.x;
				cb.extDir[i][1] = ed.y;
				cb.extDir[i][2] = ed.z;
				cb.extDir[i][3] = 0.0f;
			}
			if (!anyInFront) {
				return false;
			}

			const RE::NiColor skyU = ConvertAuthoredColorForMainRT(g_extLightFrame.skyUpper);
			const RE::NiColor skyH = ConvertAuthoredColorForMainRT(g_extLightFrame.skyHorizon);
			const RE::NiColor skyL = ConvertAuthoredColorForMainRT(g_extLightFrame.skyLower);
			const RE::NiColor sunC = ConvertAuthoredColorForMainRT(g_extLightFrame.sunColor);
			const RE::NiColor fogNC = ConvertAuthoredColorForMainRT(g_extLightFrame.fogNearColor);
			const RE::NiColor fogFC = ConvertAuthoredColorForMainRT(g_extLightFrame.fogFarColor);

			cb.upper[0] = skyU.red;
			cb.upper[1] = skyU.green;
			cb.upper[2] = skyU.blue;
			cb.upper[3] = 1.0f;
			cb.horizon[0] = skyH.red;
			cb.horizon[1] = skyH.green;
			cb.horizon[2] = skyH.blue;
			cb.horizon[3] = 1.0f;
			cb.lower[0] = skyL.red;
			cb.lower[1] = skyL.green;
			cb.lower[2] = skyL.blue;
			cb.lower[3] = 1.0f;
			cb.sunColor[0] = sunC.red;
			cb.sunColor[1] = sunC.green;
			cb.sunColor[2] = sunC.blue;
			cb.sunColor[3] = 1.0f;
			cb.sunDir[0] = g_extLightFrame.extTowardSun.x;
			cb.sunDir[1] = g_extLightFrame.extTowardSun.y;
			cb.sunDir[2] = g_extLightFrame.extTowardSun.z;
			cb.sunDir[3] = farDepth;

			D3D11_VIEWPORT activeVPs[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
			UINT           activeVPCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
			ctx->RSGetViewports(&activeVPCount, activeVPs);

			D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(rtDesc.Width), static_cast<float>(rtDesc.Height), 0.0f, 1.0f };
			if (wantPreFog && activeVPCount >= 1 && IsPlausibleMainViewport(activeVPs[0], rtDesc.Width, rtDesc.Height)) {
				// ISSAOComposite just finished drawing onto a_dstRT with the exact screen/DRS viewport.
				vp = activeVPs[0];
			} else if (g_hasWorldViewportThisFrame && IsPlausibleMainViewport(g_lastWorldViewport, rtDesc.Width, rtDesc.Height)) {
				vp = g_lastWorldViewport;
			}
			const float scaleX = vp.Width / static_cast<float>(rtDesc.Width);
			const float scaleY = vp.Height / static_cast<float>(rtDesc.Height);
			cb.depthParams[0] = vp.Width;
			cb.depthParams[1] = vp.Height;
			cb.depthParams[2] = static_cast<float>(dsDesc.Width) * scaleX;
			cb.depthParams[3] = static_cast<float>(dsDesc.Height) * scaleY;
			cb.preFogParams[0] = useAtmo ? (static_cast<float>(preDesc.Width) * scaleX) : 1.0f;
			cb.preFogParams[1] = useAtmo ? (static_cast<float>(preDesc.Height) * scaleY) : 1.0f;
			cb.preFogParams[2] = useAtmo ? 1.0f : 0.0f;
			cb.preFogParams[3] = g_csLinearLighting ? (g_csACEScg ? 2.0f : 1.0f) : 0.0f;
			cb.cameraData[0] = camFar;
			cb.cameraData[1] = camNear;
			cb.cameraData[2] = camFar - camNear;
			cb.cameraData[3] = camFar * camNear;
			cb.camForward[0] = fwd.x;
			cb.camForward[1] = fwd.y;
			cb.camForward[2] = fwd.z;
			cb.camForward[3] = 0.0f;
			cb.doorPlane[0] = a_door.inward.x;
			cb.doorPlane[1] = a_door.inward.y;
			cb.doorPlane[2] = a_door.inward.z;
			cb.doorPlane[3] = -eyeDist;  // dot(a_door.center - eye, a_door.inward)
			cb.fogNearCol[0] = fogNC.red;
			cb.fogNearCol[1] = fogNC.green;
			cb.fogNearCol[2] = fogNC.blue;
			cb.fogNearCol[3] = g_extLightFrame.hasFog ? 1.0f : 0.0f;
			cb.fogFarCol[0] = fogFC.red;
			cb.fogFarCol[1] = fogFC.green;
			cb.fogFarCol[2] = fogFC.blue;
			cb.fogFarCol[3] = 0.0f;
			cb.fogParams[0] = g_extLightFrame.fogNear;
			cb.fogParams[1] = g_extLightFrame.fogFar;
			cb.fogParams[2] = g_extLightFrame.fogPower;
			cb.fogParams[3] = g_extLightFrame.fogMax;

			D3D11_MAPPED_SUBRESOURCE mapped{};
			const auto               orig = Originals(ctx);
			const HRESULT            mapHr = orig.map
			                                     ? orig.map(ctx, g_skyBackdrop.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)
			                                     : ctx->Map(g_skyBackdrop.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
			if (FAILED(mapHr) || !mapped.pData) {
				return false;
			}
			std::memcpy(mapped.pData, &cb, sizeof(cb));
			if (orig.unmap) {
				orig.unmap(ctx, g_skyBackdrop.cb, 0);
			} else {
				ctx->Unmap(g_skyBackdrop.cb, 0);
			}

			// Save every D3D11 binding we touch and restore symmetrically afterward.
			ID3D11RenderTargetView*   savedRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			ID3D11DepthStencilView*   savedDSV = nullptr;
			ID3D11DepthStencilState*  savedDSS = nullptr;
			UINT                      savedStencilRef = 0;
			ID3D11BlendState*         savedBS = nullptr;
			FLOAT                     savedBlendFactor[4]{};
			UINT                      savedSampleMask = 0;
			ID3D11RasterizerState*    savedRS = nullptr;
			D3D11_VIEWPORT            savedVPs[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
			UINT                      savedVPCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
			ID3D11VertexShader*       savedVS = nullptr;
			ID3D11PixelShader*        savedPS = nullptr;
			ID3D11GeometryShader*     savedGS = nullptr;
			ID3D11HullShader*         savedHS = nullptr;
			ID3D11DomainShader*       savedDS = nullptr;
			ID3D11InputLayout*        savedIL = nullptr;
			D3D11_PRIMITIVE_TOPOLOGY  savedTopo{};
			ID3D11Buffer*             savedVSCB = nullptr;
			ID3D11Buffer*             savedPSCB = nullptr;
			ID3D11ShaderResourceView* savedPSSRVs[2]{};

			ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, &savedDSV);
			ctx->OMGetDepthStencilState(&savedDSS, &savedStencilRef);
			ctx->OMGetBlendState(&savedBS, savedBlendFactor, &savedSampleMask);
			ctx->RSGetState(&savedRS);
			ctx->RSGetViewports(&savedVPCount, savedVPs);
			ctx->VSGetShader(&savedVS, nullptr, nullptr);
			ctx->PSGetShader(&savedPS, nullptr, nullptr);
			ctx->GSGetShader(&savedGS, nullptr, nullptr);
			ctx->HSGetShader(&savedHS, nullptr, nullptr);
			ctx->DSGetShader(&savedDS, nullptr, nullptr);
			ctx->IAGetInputLayout(&savedIL);
			ctx->IAGetPrimitiveTopology(&savedTopo);
			ctx->VSGetConstantBuffers(0, 1, &savedVSCB);
			ctx->PSGetConstantBuffers(0, 1, &savedPSCB);
			ctx->PSGetShaderResources(0, 2, savedPSSRVs);

			ID3D11RenderTargetView*   clearRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			ID3D11ShaderResourceView* srvs[2] = { depthSRV, useAtmo ? preFogSRV : nullptr };
			ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, clearRTVs, nullptr);
			ctx->OMSetRenderTargets(1, &rtv, nullptr);
			ctx->OMSetDepthStencilState(g_skyBackdrop.dss, 0);
			ctx->OMSetBlendState(g_skyBackdrop.bs, nullptr, 0xFFFFFFFFu);
			ctx->RSSetState(g_skyBackdrop.rs);
			ctx->RSSetViewports(1, &vp);
			ctx->VSSetShader(g_skyBackdrop.vs, nullptr, 0);
			ctx->PSSetShader(useAtmo ? g_skyBackdrop.psAtmo : g_skyBackdrop.ps, nullptr, 0);
			ctx->GSSetShader(nullptr, nullptr, 0);
			ctx->HSSetShader(nullptr, nullptr, 0);
			ctx->DSSetShader(nullptr, nullptr, 0);
			ctx->IASetInputLayout(nullptr);
			ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx->VSSetConstantBuffers(0, 1, &g_skyBackdrop.cb);
			ctx->PSSetConstantBuffers(0, 1, &g_skyBackdrop.cb);
			ctx->PSSetShaderResources(0, 2, srvs);

			// Call original Draw directly so our own g_dropDraws hook cannot ever suppress this pass.
			if (orig.draw) {
				orig.draw(ctx, 6, 0);
			} else {
				ctx->Draw(6, 0);
			}
			if (useAtmo) {
				++g_stats.atmoCompositesDrawn;
			} else {
				++g_stats.skyBackdropsDrawn;
			}
			if (!g_atmoPassLogged) {
				g_atmoPassLogged = true;
				logger::info("[NativeMask] Doorway atmosphere pass active (useAtmo={}, reverseZ={}, farDepth={:.1f}, dsFmt={}, srcRT={}, dstRT={}, vp=({:.0f}x{:.0f}), cam=({:.1f}..{:.0f}))",
					useAtmo, reverseZ, farDepth, static_cast<int>(dsDesc.Format),
					static_cast<int>(a_preFogSrcRT), static_cast<int>(a_dstRT),
					vp.Width, vp.Height, camNear, camFar);
			}

			// Unbind t0/t1 BEFORE restoring savedRTVs/savedDSV to avoid D3D11 SRV+RTV/DSV binding hazard.
			ID3D11ShaderResourceView* nullSRVs[2]{};
			ctx->PSSetShaderResources(0, 2, nullSRVs);
			ctx->PSSetShaderResources(0, 2, savedPSSRVs);
			ctx->VSSetConstantBuffers(0, 1, &savedVSCB);
			ctx->PSSetConstantBuffers(0, 1, &savedPSCB);
			ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, savedDSV);
			ctx->OMSetDepthStencilState(savedDSS, savedStencilRef);
			ctx->OMSetBlendState(savedBS, savedBlendFactor, savedSampleMask);
			ctx->RSSetState(savedRS);
			ctx->RSSetViewports(savedVPCount, savedVPs);
			ctx->VSSetShader(savedVS, nullptr, 0);
			ctx->PSSetShader(savedPS, nullptr, 0);
			ctx->GSSetShader(savedGS, nullptr, 0);
			ctx->HSSetShader(savedHS, nullptr, 0);
			ctx->DSSetShader(savedDS, nullptr, 0);
			ctx->IASetInputLayout(savedIL);
			ctx->IASetPrimitiveTopology(savedTopo);

			for (auto* t : savedRTVs) {
				if (t) {
					t->Release();
				}
			}
			for (IUnknown* obj : std::initializer_list<IUnknown*>{
					 savedDSV, savedDSS, savedBS, savedRS, savedVS, savedPS, savedGS, savedHS, savedDS,
					 savedIL, savedVSCB, savedPSCB, savedPSSRVs[0], savedPSSRVs[1] }) {
				if (obj) {
					obj->Release();
				}
			}
			return true;
		}

		bool g_renderWorldHooked = false;
		bool g_issaoCompositeHooked = false;

		// A viewport observed with the world's main depth view bound is preferable to a post-FX viewport.
		// Probe-only state never supplies the doorway shader with a different viewport.
		thread_local unsigned g_probeViewportBudget = 0;
		thread_local D3D11_VIEWPORT g_probeViewport{};
		thread_local bool g_probeInWorld = false;

		void ObserveMainViewport() noexcept
		{
			// IsMainTargetBoundOnContext mutates the mask's DSV cache. Keep probe reads independent.
			using Microsoft::WRL::ComPtr;
			try {
				auto* data = RE::BSGraphics::Renderer::GetRendererData();
				if (!data) return;
				auto* ctx = reinterpret_cast<ID3D11DeviceContext*>(data->context);
				auto* mainDepth = reinterpret_cast<ID3D11Texture2D*>(data->depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture);
				if (!ctx || !mainDepth || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
				ComPtr<ID3D11DepthStencilView> bound;
				ctx->OMGetRenderTargets(0, nullptr, bound.GetAddressOf());
				if (!bound) return;
				ComPtr<ID3D11Resource> resource;
				bound->GetResource(resource.GetAddressOf());
				if (resource.Get() != mainDepth) return;
				UINT n = 1;
				D3D11_VIEWPORT vp{};
				D3D11_TEXTURE2D_DESC desc{};
				ctx->RSGetViewports(&n, &vp);
				mainDepth->GetDesc(&desc);
				if (n && IsPlausibleMainViewport(vp, desc.Width, desc.Height)) {
					g_probeViewport = vp;
					g_probeViewportBudget = 0;
				}
			} catch (...) {
				g_probeViewportBudget = 0;  // Capture reports the passVP/fullRT fallback.
			}
		}

		void SampleMotion(MotionProbe::Stage stage) noexcept
		{
			if (MotionProbe::Sampling()) {
				const auto& vp = g_hasWorldViewportThisFrame ? g_lastWorldViewport : g_probeViewport;
				MotionProbe::Capture(stage, g_probeInWorld && g_inMenuThisFrame,
					g_probeInWorld ? vp.Width : 0.f, g_probeInWorld ? vp.Height : 0.f);
			}
		}

		struct ISSAOCompositeHook
		{
			static void Thunk(void* a_this, RE::RENDER_TARGET a_srcRT, RE::RENDER_TARGET a_dstRT)
			{
				UnbindPass();
				func(a_this, a_srcRT, a_dstRT);
				SampleMotion(MotionProbe::Stage::composite);

				if (g_inMenuThisFrame || !g_ready || !Config::Get().doorwaySkyBackdrop) {
					return;
				}
				std::optional<DoorwayMaskSpec> door;
				{
					std::scoped_lock lock(g_stateLock);
					door = g_door;
				}
				if (door && door->isExterior && a_srcRT != a_dstRT) {
					if (DrawDoorwayAtmospherePass(*door, a_srcRT, a_dstRT)) {
						g_atmosphereCompositedThisFrame = true;
					}
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct RenderWorldHook
		{
			static void Thunk(bool a_menuOpen)
			{
				// Select before the viewport budget and enclose both inner checkpoints.
				const MotionProbe::View observe(std::chrono::steady_clock::now(), &RemoteCellLite::PrepareWorldMotion);
				if (g_resetOutdoorCSResources.exchange(false, std::memory_order_acq_rel)) {
					ReleaseOutdoorCSResourcesOnRenderThread();
				}
				if (g_invalidateDoorCache.exchange(false, std::memory_order_acq_rel)) {
					g_uncutDiagSeen.clear();
					g_extSharedDataReady = false;
					g_extSharedDataBuiltGen = 0;
					g_extFeatureDataReady = false;
					g_extFeatureHasIBL = false;
					g_extFeatureHasSnow = false;
					g_extFeatureDataBuiltGen = 0;
					g_csSharedDataLogged = false;
					g_csFeatureDataLogged = false;
					g_csFeatureDataInvariantFailed = false;
					g_atmoPassLogged = false;
				}
				g_hasWorldViewportThisFrame = false;
				g_probeViewport = {};
				g_probeInWorld = MotionProbe::Sampling();
				g_probeViewportBudget = g_probeInWorld ? 128u : 0u;
				g_cachedBoundDSV = nullptr;
				g_cachedMainDSTex = nullptr;
				g_cachedDSVMatchesMain = false;
				g_cachedMainDSWidth = 0;
				g_cachedMainDSHeight = 0;
				g_inMenuThisFrame = a_menuOpen;
				g_capturedOutdoorCSThisFrame = false;
				g_atmosphereCompositedThisFrame = false;
				g_csSharedDataCheckedThisFrame = false;
				g_csFeatureDataCheckedThisFrame = false;
				g_csPerShaderCheckedThisFrame = false;
				g_b6StagingPolledThisFrame = false;
				if (auto* player = RE::PlayerCharacter::GetSingleton()) {
					auto* cell = player->GetParentCell();
					g_inInteriorThisFrame = cell && cell->IsInteriorCell();
				} else {
					g_inInteriorThisFrame = false;
				}
				// M4h: Invalidate cached CPU FeatureData (b6) across interior <-> exterior transitions so
				// walking out of a cold interior never snapshots stale indoor b6 (ibl=0) as outdoor state.
				if (g_hasPrevInInterior && g_prevInInterior != g_inInteriorThisFrame) {
					g_csFeatureDataHasCpu.store(false, std::memory_order_release);
					g_b6StagingPending = false;
					g_b6StagingSrc = nullptr;
					g_extFeatureDataReady = false;
					g_extFeatureDataBuiltGen = 0;
				}
				g_hasPrevInInterior = true;
				g_prevInInterior = g_inInteriorThisFrame;
				CaptureOutdoorsSnapshot();

				std::optional<DoorwayMaskSpec> door;
				{
					std::scoped_lock lock(g_stateLock);
					door = g_door;
				}
				if (door && door->isExterior) {
					RefreshMergedExteriorFrame(*door);
				} else {
					g_extLightFrame.valid = false;
				}

				func(a_menuOpen);
				g_probeViewportBudget = 0;
				UnbindPass();
				SampleMotion(MotionProbe::Stage::world);
				g_probeInWorld = false;

				if (!a_menuOpen && g_ready && door && door->isExterior &&
				    Config::Get().doorwaySkyBackdrop && !g_atmosphereCompositedThisFrame) {
					DrawDoorwayAtmospherePass(*door, RE::RENDER_TARGETS::kNONE, RE::RENDER_TARGETS::kMAIN);
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		inline constexpr const char* kShaderDirNames[3] = { "Lighting", "Utility", "Effect" };

		template <int Shader>
		struct SetupGeometryHook
		{
			static void Thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
			{
				// F8: a pass whose RestoreGeometry never ran (or ran on another shader) must not leave our GS or
				// the drop flag bound for the next pass.
				UnbindPass();
				g_job.active = false;
				g_job.skip = false;
				g_job.pieces = 0;

				std::optional<DoorwayMaskSpec> door;
				if (g_ready && a_pass && a_pass->geometry) {
					std::scoped_lock lock(g_stateLock);
					door = g_door;
				}
				const bool inWorld = door && door->mergedRoot && InWorldPass();
				if (inWorld && !g_hasWorldViewportThisFrame && IsMainTargetBoundOnContext(true)) {
					if (auto* ctx = DrawingContext()) {
						UINT           n = 1;
						D3D11_VIEWPORT vp{};
						ctx->RSGetViewports(&n, &vp);
						if (n >= 1 && IsPlausibleMainViewport(vp, g_cachedMainDSWidth, g_cachedMainDSHeight)) {
							g_lastWorldViewport = vp;
							g_hasWorldViewportThisFrame = true;
						}
					}
				}
				if (g_probeViewportBudget && !g_hasWorldViewportThisFrame && a_pass && a_pass->geometry) {
					--g_probeViewportBudget;
					if (CurrentDepthStencil() == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN) ObserveMainViewport();
				}
				const bool hasMask = inWorld && Config::Get().nativeClipMask &&
				                     !g_health.autoDisabled.load(std::memory_order_relaxed);
				const bool distant = a_pass && GateDistance::Contains(a_pass->geometry);
				if (hasMask) {
					PlanMerged(a_pass, distant);
				}

				const ScopedLightSanitizer lightSanitizer(a_pass, kShaderDirNames[Shader]);
				const bool wantExtLightSwap = (Shader == 0 || Shader == 2) && inWorld && door->isExterior &&
				                              Config::Get().exteriorLightingSwap &&
				                              g_extLightFrame.valid &&
				                              IsMergedShape(a_pass->geometry, door->mergedRoot);
				{
					const ScopedExteriorLightingSwap extLightSwap(a_pass, wantExtLightSwap);
					func(a_shader, a_pass, a_flags);
				}

				if (g_job.active) {
					BindPass(a_pass, kShaderDirNames[Shader]);
				}
				if (distant && !g_bound.cut && !g_dropDraws) {
					g_dropDraws = true;
					EnsureContextHooks(DrawingContext());
				}
				if (door && a_pass && a_pass->geometry && GatePreview::trace.Active()) {
					using namespace GatePreview;
					const auto sample = trace.Find(reinterpret_cast<std::uintptr_t>(a_pass->geometry));
					if (sample) {
						std::uint32_t flags = Setup;
						if (inWorld) {
							flags |= Main;
							if (g_dropDraws) flags |= Dropped;
							else if (g_bound.cut && g_job.skip) flags |= Empty;
							else {
								if (g_bound.cut) flags |= Clipped;
								else if (g_job.active) flags |= Unbound;
								g_previewDraw = sample;
							}
						}
						trace.Mark(sample, flags);
					}
				}
				if constexpr (Shader == 0) {
					if (g_ready && g_csLoaded && !g_inMenuThisFrame && !g_inInteriorThisFrame &&
					    !g_capturedOutdoorCSThisFrame && InWorldPass() && IsMainTargetBoundOnContext(true)) {
						g_capturedOutdoorCSThisFrame = true;
						CaptureOutdoorCSResources(DrawingContext());
					}
					if (wantExtLightSwap && g_csLoaded && !g_dropDraws) {
						BindExtCSPass(DrawingContext(), *door, false, true, true, true);
					}
				} else if constexpr (Shader == 2) {
					if (wantExtLightSwap && g_csLoaded && !g_dropDraws) {
						BindExtCSPass(DrawingContext(), *door, false, true, false, false);
					}
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		template <int Shader>
		struct RestoreGeometryHook
		{
			static void Thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
			{
				func(a_shader, a_pass, a_flags);
				UnbindPass();
				g_job.active = false;
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		// M4e: Lightweight CS exterior cbuffer/texture swap hooks for BSSkyShader (0), BSGrassShader (1),
		// and BSWaterShader (2) so skybox/clouds/procedural sun, exterior grass, and exterior water all
		// receive true outdoor SharedData (b5), FeatureData (b6), IBL (t76/t77), and SnowCover (t38..t44).
		template <int Kind>
		struct ExtShaderSetupHook
		{
			static void Thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
			{
				UnbindPass();
				std::optional<DoorwayMaskSpec> door;
				if (g_ready && a_pass) {
					std::scoped_lock lock(g_stateLock);
					door = g_door;
				}
				const bool inWorld = door && door->isExterior && door->mergedRoot &&
				                     g_extLightFrame.valid && Config::Get().exteriorLightingSwap &&
				                     InWorldPass();
				bool apply = false;
				if constexpr (Kind == 0) {
					// BSSkyShader: apply to the open-doorway sky dome, relit clouds, and procedural sun.
					apply = inWorld && g_csLoaded;
				} else {
					apply = inWorld && a_pass->geometry && IsMergedShape(a_pass->geometry, door->mergedRoot);
				}

				if constexpr (Kind != 0) {
					const ScopedExteriorLightingSwap extLightSwap(a_pass, apply);
					func(a_shader, a_pass, a_flags);
				} else {
					func(a_shader, a_pass, a_flags);
				}

				if (apply && g_csLoaded) {
					if constexpr (Kind == 0) {
						BindExtCSPass(DrawingContext(), *door, true, false, false, false);
						++g_stats.csSkySwaps;
					} else if constexpr (Kind == 1) {
						BindExtCSPass(DrawingContext(), *door, false, true, true, false);
					} else {
						BindExtCSPass(DrawingContext(), *door, false, true, false, false);
					}
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		template <int Kind>
		struct ExtShaderRestoreHook
		{
			static void Thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
			{
				func(a_shader, a_pass, a_flags);
				UnbindPass();
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		template <int Shader>
		void HookShader(REL::VariantID a_vtable)
		{
			REL::Relocation<std::uintptr_t> vt{ a_vtable };
			SetupGeometryHook<Shader>::func = vt.write_vfunc(0x6, SetupGeometryHook<Shader>::Thunk);
			RestoreGeometryHook<Shader>::func = vt.write_vfunc(0x7, RestoreGeometryHook<Shader>::Thunk);
		}

		template <int Kind>
		void HookExtShader(REL::VariantID a_vtable)
		{
			REL::Relocation<std::uintptr_t> vt{ a_vtable };
			ExtShaderSetupHook<Kind>::func = vt.write_vfunc(0x6, ExtShaderSetupHook<Kind>::Thunk);
			ExtShaderRestoreHook<Kind>::func = vt.write_vfunc(0x7, ExtShaderRestoreHook<Kind>::Thunk);
		}
	}

	void InstallPreD3DHooks()
	{
		if (REL::Module::IsVR()) {
			return;
		}
		static std::once_flag s_once;
		std::call_once(s_once, []() {
			HMODULE    exe = ::GetModuleHandleA(nullptr);
			const bool sc = PatchModuleIAT(exe, "d3d11.dll", "D3D11CreateDeviceAndSwapChain",
				&D3D11CreateDeviceAndSwapChainHook, g_origCreateDevAndSwapChain);
			const bool dev = PatchModuleIAT(exe, "d3d11.dll", "D3D11CreateDevice",
				&D3D11CreateDeviceHook, g_origCreateDev);
			logger::info("[NativeMask] Pre-D3D IAT hooks installed (swapChain={}, createDev={})", sc, dev);
		});
	}

	bool InstallHooks()
	{
		if (g_ready) {
			return true;
		}
		if (REL::Module::IsVR()) {
			logger::warn("[NativeMask] Skyrim VR not supported for NativeRenderLite; mask off");
			return false;
		}
		if (!Config::Get().nativeClipMask) {
			g_captureActive.store(false, std::memory_order_relaxed);
			std::unique_lock lock(g_capturedLock);
			g_capturedVS.clear();
		}

		// Verify CurrentAccumulator helper bytes: mov rax, [rip+disp32]; ret
		REL::Relocation<std::uintptr_t> getAccAddr{ REL::RelocationID(98997, 105651) };
		const auto*                     accBytes = reinterpret_cast<const std::uint8_t*>(getAccAddr.address());
		if (!accBytes || accBytes[0] != 0x48 || accBytes[1] != 0x8B || accBytes[2] != 0x05 || accBytes[7] != 0xC3) {
			logger::error("[NativeMask] BSShaderAccumulator::GetCurrentAccumulator signature mismatch ({:02X} {:02X} {:02X} .. {:02X}); mask off",
				accBytes ? accBytes[0] : 0, accBytes ? accBytes[1] : 0, accBytes ? accBytes[2] : 0, accBytes ? accBytes[7] : 0);
			return false;
		}

		static_assert(offsetof(RE::BSGraphics::VertexShader, rawBytecode) == 0x68 &&
		              offsetof(RE::BSGraphics::VertexShader, byteCodeSize) == 0x10);

		auto* ctx = DrawingContext();
		if (!ctx) {
			logger::error("[NativeMask] D3D11 DeviceContext not ready; mask off");
			return false;
		}

		DetectOpenShadersColorSpace();
		EnsureContextHooks(ctx);
		HookDeviceCreateVertexShader(DrawingDevice());
		HookShader<0>(RE::VTABLE_BSLightingShader[0]);
		HookShader<1>(RE::VTABLE_BSUtilityShader[0]);
		HookShader<2>(RE::VTABLE_BSEffectShader[0]);
		HookExtShader<0>(RE::VTABLE_BSSkyShader[0]);
		HookExtShader<1>(RE::VTABLE_BSGrassShader[0]);
		HookExtShader<2>(RE::VTABLE_BSWaterShader[0]);

		{
			REL::Relocation<std::uintptr_t> renderWorld{
				REL::RelocationID(35560, 36559),
				Hooks::Offset(0x831, 0x841, 0x841, 0x85E)
			};
			if (Hooks::VerifyCall(renderWorld.address(), REL::RelocationID(100424, 107142), "native: Main::RenderWorld")) {
				RenderWorldHook::func = SKSE::GetTrampoline().write_call<5>(renderWorld.address(), RenderWorldHook::Thunk);
				g_renderWorldHooked = true;
			}
		}
		if (!REL::Module::IsVR()) {
			// SE 100424+0x28D -> SE 100520; AE 107142+0x2BA -> AE 107245 (ISSAOComposite(sao, srcRT=0x71, dstRT=1)).
			REL::Relocation<std::uintptr_t> issaoComp{ REL::RelocationID(100424, 107142), REL::Relocate(0x28D, 0x2BA) };
			if (Hooks::VerifyCall(issaoComp.address(), REL::RelocationID(100520, 107245), "native: ISSAOComposite")) {
				ISSAOCompositeHook::func = SKSE::GetTrampoline().write_call<5>(issaoComp.address(), ISSAOCompositeHook::Thunk);
				g_issaoCompositeHooked = true;
			}
		}

		if (Config::Get().gpuMotionProbe && !g_renderWorldHooked) {
			logger::warn("[GPU-MV] RenderWorld unavailable: only late PlayerView captures possible");
		}
		g_ready = true;
		logger::info("[NativeMask] GS doorway clip hooks installed (ctx=0x{:X}, renderWorld={}, issaoComp={}, cs={})",
			reinterpret_cast<std::uintptr_t>(ctx), g_renderWorldHooked, g_issaoCompositeHooked, g_csLoaded);
		return true;
	}

	bool Ready() noexcept
	{
		return g_ready;
	}

	void SetDoor(const DoorwayMaskSpec& a_spec)
	{
		{
			std::scoped_lock lock(g_stateLock);
			g_door = a_spec;
			GateDistance::SetMask(a_spec.mergedRoot, g_door->distantRoot, g_door->distantPoint, g_door->distantNormal);
		}
		// F5: a health verdict belongs to one doorway, not to the whole session.
		g_health.autoDisabled.store(false, std::memory_order_relaxed);
		g_resetClipTransform.store(true, std::memory_order_release);
		g_resetExtLightLog.store(true, std::memory_order_release);
		g_invalidateDoorCache.store(true, std::memory_order_release);
		ResetClipHealthWindow();
	}

	void ClearDoor()
	{
		{
			std::scoped_lock lock(g_stateLock);
			g_door.reset();
		}
		g_invalidateDoorCache.store(true, std::memory_order_release);
		ResetClipHealthWindow();
	}

	void ResetSessionState() noexcept
	{
		g_resetClipTransform.store(true, std::memory_order_release);
		g_resetExtLightLog.store(true, std::memory_order_release);
		g_invalidateDoorCache.store(true, std::memory_order_release);
		g_resetOutdoorCSResources.store(true, std::memory_order_release);
	}

	void SnapShadowStateMotionVectors() noexcept
	{
		if (REL::Module::IsVR()) {
			return;
		}
		if (auto* base = ShadowStateBase()) {
			std::memcpy(base + kOffPreviousPosAdjust, base + kOffPosAdjust, sizeof(RE::NiPoint3));
			std::memcpy(base + kOffPrevViewProjMatUnjittered, base + kOffViewProjMatUnjittered, sizeof(float) * 16);
		}
		{
			// BSGraphics::State (SE 524998 / AE 411479): kCameraDataCacheA BSTArray (stride 0x290).
			// SE 1.5.97: data +0xA0, count +0xB0 | AE 1.6.x: data +0xA8, count +0xB8 | AE >= 1.7.99: data +0xB8, count +0xC8.
			static REL::Relocation<std::byte*> s_gfxState{ REL::RelocationID(524998, 411479) };
			if (auto* state = s_gfxState.get()) {
				const auto  offData = Hooks::Offset<std::uintptr_t>(0xA0, 0xA8, 0xA8, 0xB8);
				const auto  offCount = Hooks::Offset<std::uintptr_t>(0xB0, 0xB8, 0xB8, 0xC8);
				auto*       data = *reinterpret_cast<std::byte**>(state + offData);
				const auto  count = *reinterpret_cast<const std::uint32_t*>(state + offCount);
				constexpr std::uintptr_t kViewDataStride = 0x290;
				constexpr std::uintptr_t kOffVDViewProjUnj = 0x100;
				constexpr std::uintptr_t kOffVDPrevViewProjUnj = 0x180;
				constexpr std::uintptr_t kOffVDPosAdj = 0x260;
				constexpr std::uintptr_t kOffVDPrevPosAdjA = 0x26C;
				constexpr std::uintptr_t kOffVDPrevPosAdjB = 0x278;
				if (data && count > 0 && count <= 64) {
					for (std::uint32_t i = 0; i < count; ++i) {
						auto* vd = data + i * kViewDataStride;
						std::memcpy(vd + kOffVDPrevViewProjUnj, vd + kOffVDViewProjUnj, sizeof(float) * 16);
						std::memcpy(vd + kOffVDPrevPosAdjA, vd + kOffVDPosAdj, sizeof(RE::NiPoint3));
						std::memcpy(vd + kOffVDPrevPosAdjB, vd + kOffVDPosAdj, sizeof(RE::NiPoint3));
					}
				}
			}
		}
	}

	void LogAndResetStats()
	{
		std::size_t capturedCount = 0;
		{
			std::shared_lock lock(g_capturedLock);
			capturedCount = g_capturedVS.size();
		}
		logger::info("[NativeMask] stats cut={} pieces={} leftOut={} whole={} uncut={} uncutNoGS={} dropped={} gsCompiled={} gsFail={} vsSeen={} autoFallback={} vsCap={} vsVso={} vsRaw={} vsSkip={} captured={} badLights={} extLightSwaps={} csB5Swaps={} csB6Swaps={} csIBLSwaps={} csSnowSwaps={} snowRescues={} csSkySwaps={} atmoComp={} skyBackdrops={}",
			g_stats.drawsCut, g_stats.piecesDrawn, g_stats.passesLeftOut, g_stats.passesWhole,
			g_stats.drawsUncut, g_stats.drawsUncutNoGS, g_stats.drawsDropped, g_stats.gsCompiled, g_stats.gsFailed, g_shaders.byBoundVS.size(),
			g_health.autoDisabled.load(std::memory_order_relaxed),
			g_stats.vsCaptured, g_stats.vsDiskFallback, g_stats.vsRawFallback, g_stats.vsMismatchSkipped, capturedCount,
			g_stats.badLightsSanitized, g_stats.extLightSwaps, g_stats.csSharedSwaps, g_stats.csFeatureSwaps,
			g_stats.csIBLSwaps, g_stats.csSnowSwaps, g_stats.csSnowFlagRescues, g_stats.csSkySwaps, g_stats.atmoCompositesDrawn, g_stats.skyBackdropsDrawn);
		g_stats.passesCut = 0;
		g_stats.passesLeftOut = 0;
		g_stats.passesWhole = 0;
		g_stats.drawsCut = 0;
		g_stats.piecesDrawn = 0;
		g_stats.drawsUncut = 0;
		g_stats.drawsUncutNoGS = 0;
		g_stats.drawsDropped = 0;
		g_stats.vsCaptured = 0;
		g_stats.vsDiskFallback = 0;
		g_stats.vsRawFallback = 0;
		g_stats.vsMismatchSkipped = 0;
		g_stats.badLightsSanitized = 0;
		g_stats.extLightSwaps = 0;
		g_stats.csSharedSwaps = 0;
		g_stats.csFeatureSwaps = 0;
		g_stats.csIBLSwaps = 0;
		g_stats.csSnowSwaps = 0;
		g_stats.csSnowFlagRescues = 0;
		g_stats.csSkySwaps = 0;
		g_stats.atmoCompositesDrawn = 0;
		g_stats.skyBackdropsDrawn = 0;
		ResetClipHealthWindow();
	}
}
