#include "NativeRenderLite.h"

#include "Config.h"
#include "DoorGeometry.h"
#include "GatePreview.h"
#include "InteriorActors.h"
#include "GateDistance.h"
#include "Hooks.h"
#include "MotionProbe.h"
#include "RemoteCellLite.h"
#include "WeatherPreview.h"
#include "FeatureData.h"

#include <SKSE/SKSE.h>

#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>

#include "MotionReadback.h"
#include "DoorClip.h"
#include "SkyPass.h"
#include <map>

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

		[[nodiscard]] const RE::BSGraphics::DepthStencilData* MainDepthStencilData(
			const RE::BSGraphics::RendererData* a_data) noexcept
		{
			if (!a_data) {
				return nullptr;
			}
			static_assert(offsetof(RE::BSGraphics::RendererData, depthStencils) == 0x1FA8);
			// AE 1.6.1130+ appended two RenderTargetData entries (+0x60), shifting depthStencils from
			// RendererData+0x1FA8 to +0x2008 (verified via Address Library ID 411420 across 1.6.317..1.7.104).
			const std::uintptr_t off =
				(REL::Module::IsAE() && REL::Module::get().version() >= REL::Version{ 1, 6, 1130, 0 })
					? 0x2008u
					: 0x1FA8u;
			const auto* table = reinterpret_cast<const RE::BSGraphics::DepthStencilData*>(
				reinterpret_cast<const std::byte*>(a_data) + off);
			return &table[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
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
		std::atomic<bool>                g_hasActiveDoor{ false };
		bool                             g_ready = false;
		std::atomic<std::uint64_t>       g_doorGen{ 1 };
		std::atomic<bool>                g_lastMainCamDoorVisible{ true };
		std::atomic<std::uint32_t>       g_mainCullSeq{ 0 };
		CullFrame                        g_lastMainCull{};
		std::atomic<std::uint64_t>       g_cullInitLoggedGen{ 0 };
		std::atomic<std::uint64_t>       g_earlyCulledDoor{ 0 };
		std::atomic<std::uint64_t>       g_earlyCulledNodes{ 0 };

		// R79: Render-frame snapshot owned strictly by the world-render thread (cleared before RenderWorld returns).
		bool                             g_inRenderWorld = false;
		bool                             g_renderFrameHasDoor = false;
		DoorwayMaskSpec                  g_renderFrameDoor{};
		std::uint64_t                    g_renderFrameDoorGen = 0;
		const RE::NiAVObject*            g_renderPlayer3D[2]{ nullptr, nullptr };

		[[nodiscard]] const DoorwayMaskSpec* ActiveRenderDoor(
			std::optional<DoorwayMaskSpec>& a_fallbackStorage,
			std::uint64_t&                  a_outGen) noexcept
		{
			if (!g_hasActiveDoor.load(std::memory_order_acquire)) [[likely]] {
				return nullptr;
			}
			const std::uint64_t gen = g_doorGen.load(std::memory_order_acquire);
			if (g_inRenderWorld && g_renderFrameHasDoor && g_renderFrameDoorGen == gen) [[likely]] {
				a_outGen = gen;
				return &g_renderFrameDoor;
			}
			std::scoped_lock lock(g_stateLock);
			a_outGen = g_doorGen.load(std::memory_order_relaxed);
			if (!g_door) {
				if (g_inRenderWorld) {
					g_renderFrameHasDoor = false;
					g_renderFrameDoorGen = a_outGen;
				}
				return nullptr;
			}
			if (g_inRenderWorld) {
				g_renderFrameDoor = *g_door;
				g_renderFrameHasDoor = true;
				g_renderFrameDoorGen = a_outGen;
				return &g_renderFrameDoor;
			}
			a_fallbackStorage = g_door;
			return &*a_fallbackStorage;
		}

		void PublishMainCull(const CullFrame& f) noexcept
		{
			g_mainCullSeq.fetch_add(1, std::memory_order_acq_rel);
			g_lastMainCull = f;
			g_mainCullSeq.fetch_add(1, std::memory_order_release);
		}

		constexpr int kPlanesPerPiece = 5;
		struct Job
		{
			DoorClip::Uniforms window;
			bool skip = false;
			bool active = false;
		} g_job;

		struct Stats
		{
			std::uint32_t gsCompiled = 0;
			std::uint64_t piecesDrawn = 0;
			std::uint64_t drawsCut = 0;
			std::uint64_t drawsUncutNoGS = 0;
			std::uint64_t drawsDropped = 0;
			std::uint64_t skipDrawsDropped = 0;
			std::uint64_t drawsUncut = 0;
			std::uint64_t passesWhole = 0;
			std::uint64_t passesLeftOut = 0;
			std::uint64_t passesCut = 0;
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
			std::uint64_t csWetnessSwaps = 0;
			std::uint64_t precipDraws = 0;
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
		FeatureData::Profile g_featureProfile = FeatureData::Profile::bypass;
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
			const auto module = ::GetModuleHandleW(L"CommunityShaders.dll");
			g_csLoaded = module != nullptr;
			g_csLinearLighting = false;
			g_csACEScg = false;
			if (!g_csLoaded) {
				logger::info("[DoorB6] profile=none");
				return;
			}
			std::array<wchar_t, 32768> pathBuffer{};
			const auto length = ::GetModuleFileNameW(module, pathBuffer.data(), static_cast<DWORD>(pathBuffer.size()));
			const auto version = length && length < pathBuffer.size() ? FeatureData::Version(pathBuffer.data()) : 0ULL;
			g_featureProfile = FeatureData::Select(version, Config::Get().openShaders227);
			logger::info("[DoorB6] profile={} version={}.{}.{}.{} enabled={}",
				g_featureProfile == FeatureData::Profile::os227 ? "os227" :
				g_featureProfile == FeatureData::Profile::legacy ? "legacy" : "bypass",
				version >> 48, (version >> 32) & 65535, (version >> 16) & 65535, version & 65535, Config::Get().openShaders227);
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
			RE::FormID           cellID{}, currentID{}, lastID{}, overrideID{};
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
			bool                  differentWeather = false;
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
			RE::TESWeather*       targetWeather = nullptr;
			bool                  targetRainy = false;
			float                 rainIntensity = 0.0f;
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
			const auto fallback = [] {
				RE::NiPoint3 v{ 0.35f, 0.35f, -0.87f };
				v.Unitize();
				return v;
			};
			const auto* atmosphere = RE::Sky::GetSingleton();
			auto* clock = RE::Calendar::GetSingleton();
			if (!atmosphere || !clock) return fallback();
			// Resolve the engine's five solar settings once, then read the current values per sample.
			static const std::array sources{
				REL::Relocation<const float*>{REL::RelocationID(502619,370247)}.get(),
				REL::Relocation<const float*>{REL::RelocationID(502621,370250)}.get(),
				REL::Relocation<const float*>{REL::RelocationID(502623,370253)}.get(),
				REL::Relocation<const float*>{REL::RelocationID(502625,370256)}.get(),
				REL::Relocation<const float*>{REL::RelocationID(502627,370259)}.get()
			};
			if (!std::ranges::all_of(sources, [](const float* ptr) { return ptr && std::isfinite(*ptr); })) return fallback();
			const auto [transition, east, north, elevation, extent] = sources;
			if (std::abs(*east) < 0.0001f) return fallback();
			float a, b, c, d;
			GetClimateSunWindow(atmosphere, a, b, c, d);
			const float dawn = (a + b - *transition) / 2;
			const float dusk = (c + d + *transition) / 2;
			const float hour = std::fmod(std::max(clock->GetHour(), 0.f), 24.f);
			const bool daylight = dawn < hour && hour < dusk && dusk - dawn > 0.01f;
			const auto elapsed = daylight ? hour - dawn : hour - dusk + (hour < dusk ? 24.f : 0.f);
			const auto duration = daylight ? dusk - dawn : std::max(24.f - (dusk - dawn), 0.01f);
			const float phase = std::lerp(-1.f, 1.f, elapsed / duration);
			RE::NiPoint3 result{ *extent * (daylight ? phase : -phase), -*extent * (*north / *east), *elevation };
			if (!std::isfinite(result.SqrLength()) || result.SqrLength() < 1e-6f) return fallback();
			result.Unitize();
			return result;
		}

		template <class Weather>
		[[nodiscard]] std::optional<WeatherOutdoors> ComputeWeatherLighting(RE::Sky* sky,
			const Weather* current, const Weather* last = nullptr) noexcept
		{
			if (!sky || !current) return std::nullopt;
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
				const auto add = [&](const Weather* a_w, RE::TESWeather::ColorTime a_t, float a_weight) {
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
				const auto add = [&](const Weather* a_w, RE::TESWeather::ColorTime a_t, float a_weight) {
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

			// Project each weather sample to the four fog coefficients first.
			// Day and twilight use the same column of the weather record.
			std::array<float, 4> fog{};
			for (std::size_t i = 0; i < 4; ++i) {
				const auto* weather = i < 2 ? current : last;
				if (!weather) continue;
				const auto& f = weather->fogData;
				const auto time = i % 2 == 0 ? t1 : t2;
				const auto sample = time == CT::kNight ?
					std::array{ f.nightNear, f.nightFar, f.nightPower, f.nightMax } :
					std::array{ f.dayNear, f.dayFar, f.dayPower, f.dayMax };
				for (std::size_t j = 0; j < fog.size(); ++j) fog[j] += w[i] * sample[j];
			}
			res.fogNear = fog[0];
			res.fogFar = fog[1];
			res.fogPower = fog[2];
			res.fogMax = fog[3];
			return res;
		}

		void CaptureOutdoorsSnapshot() noexcept
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* cell = player ? player->GetParentCell() : nullptr;
			if (!cell || cell->IsInteriorCell()) return;

			auto* sky = RE::Sky::GetSingleton();
			auto* scene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			if (!sky || !scene) return;
			auto* sun = scene->GetRuntimeData().sunLight;
			auto* sunNi = sun ? sun->light.get() : nullptr;
			if (!sunNi) return;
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
			const auto cfg = Config::Get();
			if (cfg.gpuMotionProbe || cfg.dialWeatherPreview || cfg.verboseLog) {
				snap.cellID = cell->GetFormID();
				snap.currentID = sky->currentWeather ? sky->currentWeather->GetFormID() : 0u;
				snap.lastID = sky->lastWeather ? sky->lastWeather->GetFormID() : 0u;
				snap.overrideID = sky->overrideWeather ? sky->overrideWeather->GetFormID() : 0u;
				snap.blend = sky->currentWeatherPct;
				snap.captured = std::chrono::steady_clock::now();
			}
			if (cfg.gpuMotionProbe) {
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

			const auto cfg = Config::Get();
			auto* atmosphere = RE::Sky::GetSingleton();
			const auto host = WeatherPreview::Read(atmosphere);
			const auto* mappedCur = (cfg.dialWeatherPreview || cfg.verboseLog) ? WeatherPreview::Find(host.current) : nullptr;
			const auto* mappedLast = (cfg.dialWeatherPreview || cfg.verboseLog) ? WeatherPreview::Find(host.last) : nullptr;
			const bool lastIsOut = host.last != 0u && WeatherPreview::IsKnownOutside(host.last);
			const auto* captured = RecentOutdoorSnapshot(a_door.worldSpace);
			const bool sameWorld = captured && a_door.worldSpace && captured->world == a_door.worldSpace;
			const WeatherPreview::State snap = captured ?
				WeatherPreview::State{ captured->currentID, captured->lastID, captured->overrideID, captured->blend } :
				WeatherPreview::State{};
			const auto resolved = WeatherPreview::ResolveTarget(cfg.dialWeatherPreview,
				g_inInteriorThisFrame && a_door.worldSpace, host,
				mappedCur ? mappedCur->id : 0u, mappedLast ? mappedLast->id : 0u,
				lastIsOut, sameWorld ? &snap : nullptr);
			const auto choice = resolved.choice;
			const auto predicted = resolved.target;
			// A matched snapshot still gets real exterior fallback channels. With no
			// trustworthy match, drop the old direction, ambient, sky and fog together.
			const bool mapped = choice != WeatherPreview::Choice::legacy;
			const OutdoorSnapshot* recent = WeatherPreview::Replace(choice) ? nullptr : captured;
			g_extLightFrame.differentWeather = WeatherPreview::Replace(choice);

			const WeatherPreview::Lighting* target = nullptr;
			if (mapped) {
				if (mappedCur && mappedCur->id == predicted) target = mappedCur;
				else if (mappedLast && mappedLast->id == predicted) target = mappedLast;
				else target = WeatherPreview::FindOutside(predicted);
			}
			RE::TESWeather* resolvedWeather = target ? target->weather : nullptr;
			if (!resolvedWeather && predicted) {
				resolvedWeather = RE::TESForm::LookupByID<RE::TESWeather>(predicted);
			}
			if (!resolvedWeather && atmosphere) {
				resolvedWeather = atmosphere->currentWeather;
			}
			g_extLightFrame.targetWeather = resolvedWeather;
			bool isRainy = false;
			if (resolvedWeather) {
				const bool rainyFlag = (resolvedWeather->data.flags.underlying() &
					static_cast<std::uint8_t>(RE::TESWeather::WeatherDataFlag::kRainy)) != 0;
				bool rainyPrecip = false;
				if (auto* pd = resolvedWeather->precipitationData;
					pd && pd->data.size() >= static_cast<std::uint32_t>(RE::BGSShaderParticleGeometryData::DataID::kTotal)) {
					rainyPrecip = (pd->data[static_cast<std::size_t>(RE::BGSShaderParticleGeometryData::DataID::kParticleType)].i ==
						static_cast<std::uint32_t>(RE::BGSShaderParticleGeometryData::ParticleType::kRain));
				}
				isRainy = rainyFlag || rainyPrecip;
			}
			g_extLightFrame.targetRainy = isRainy;
			g_extLightFrame.rainIntensity = isRainy ? 1.0f : 0.0f;

			const auto weather = (mapped && target) ? ComputeWeatherLighting(atmosphere, target) :
				(mapped && resolvedWeather) ? ComputeWeatherLighting(atmosphere, resolvedWeather) :
				ComputeWeatherLighting(atmosphere, atmosphere ? atmosphere->currentWeather : nullptr,
					atmosphere ? atmosphere->lastWeather : nullptr);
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

			if (cfg.verboseLog && g_inInteriorThisFrame) {
				using Choice = WeatherPreview::Choice;
				const char* reason = !cfg.dialWeatherPreview ? "disabled" : !a_door.worldSpace ? "noWorld" :
					resolved.fromOutgoing ? "dialEntry" :
					!host.Stable() && !mapped ? "hostTransition" : !mapped ? "unmapped" :
					choice == Choice::matched ? "match" : choice == Choice::missing ? "missing" :
					choice == Choice::different ? "different" : "snapTransition";
				// Render-thread only. Re-log if weather settles while the same door stays open.
				static std::uint32_t lastView{}, lastHost{};
				static Choice lastChoice{};
				static int count{};
				if (lastView != a_door.weatherView) count = 0;
				if (count < 8 && (!count || lastHost != host.current || lastChoice != choice)) {
					lastView = a_door.weatherView;
					lastHost = host.current;
					lastChoice = choice;
					++count;
					const auto age = captured && captured->cellID ? std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now() - captured->captured).count() : -1LL;
					logger::info("[DoorWeather] preview view={} current={:08X} last={:08X} override={:08X} blend={:.5f} "
						"snapWeather={:08X} snapLast={:08X} snapBlend={:.5f} snapAgeMs={} predicted={:08X} "
						"source={} reason={} sun={} fog={} ambient={} sky={}",
						lastView, host.current, host.last, host.forced, host.blend, snap.current, snap.last, snap.blend, age,
						predicted, !mapped ? "legacy" : recent ? "snapshot" : "dial", reason, sunSrc, fogSrc,
						g_extLightFrame.hasAmbient, recent ? "snapshot" : mapped ? "dial" : "host");
				}
			}

			if (!g_extLightFrame.loggedForDoor) {
				g_extLightFrame.loggedForDoor = true;
				if (Config::Get().gpuMotionProbe) {
					auto* sky = RE::Sky::GetSingleton();
					auto* cal = RE::Calendar::GetSingleton();
					const auto ageMs = captured && captured->cellID ? std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now() - captured->captured).count() : -1LL;
					logger::info("[DoorLight] preview current={:08X} last={:08X} blend={:.3f} hour={:.3f} "
						"weatherSun={:.3f} disk={:.3f} weatherFogFar={:.0f} weatherFogMax={:.3f} "
						"snapCell={:08X} snapWeather={:08X} snapLast={:08X} snapBlend={:.3f} snapHour={:.3f} snapAgeMs={} sunSrc={} fogSrc={}",
						host.current, host.last,
						sky ? sky->currentWeatherPct : -1.0f, cal ? cal->GetHour() : -1.0f, weatherSunMax, sunDiskMax,
						weather ? weather->fogFar : -1.0f, weather ? weather->fogMax : -1.0f,
						captured ? captured->cellID : 0u, captured ? captured->currentID : 0u, captured ? captured->lastID : 0u,
						captured ? captured->blend : -1.0f, captured ? captured->gameHour : -1.0f, ageMs, sunSrc, fogSrc);
				}
				if (Config::Get().verboseLog) {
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
				if (hits <= 5 && Config::Get().verboseLog) {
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
						static const RE::NiRTTI* s_dirLightRtti = nullptr;
						const auto* rtti = candidate->GetRTTI();
						bool        isDirLight = (rtti && rtti == s_dirLightRtti);
						if (!isDirLight && rtti && !s_dirLightRtti && rtti->GetName() &&
						    std::strcmp(rtti->GetName(), "NiDirectionalLight") == 0) {
							s_dirLightRtti = rtti;
							isDirLight = true;
						}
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

		std::uint32_t g_healthPollCounter = 0;

		void ResetClipHealthWindow() noexcept
		{
			g_health.cut.store(0, std::memory_order_relaxed);
			g_health.leftOut.store(0, std::memory_order_relaxed);
			g_health.whole.store(0, std::memory_order_relaxed);
			g_health.badWindows.store(0, std::memory_order_relaxed);
			g_healthPollCounter = 0;
		}

		void EvaluateClipHealth() noexcept
		{
			if (!Config::g_fast.autoFallbackClipMask.load(std::memory_order_relaxed) ||
			    g_health.autoDisabled.load(std::memory_order_relaxed)) {
				return;
			}
			const auto cfg = Config::Get();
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

		inline void MaybeEvaluateClipHealth() noexcept
		{
			if ((++g_healthPollCounter & 63u) == 0u) [[unlikely]] {
				EvaluateClipHealth();
			}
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
				if (Config::Get().verboseLog) {
					logger::info("[NativeMask] viewProj convention {} (score row={} col={}, eyeW={:.4f}) verified={}",
						picked == MatConvention::kRowVector ? "row-vector" : "column-vector",
						scoreRow, scoreCol, wRow, verified);
				}
				if (!verified) {
					logger::warn("[NativeMask] clip planes untrusted (posAdjust/viewProj invariant failed); doorway mask disabled");
				}
			}
			return verified;
		}

		// F9: rebuilds every clip-space plane from three world points on it, oriented by `insideRef` (strictly
		// on the unflipped kept side). This is convention-agnostic and aligns clip-space signs for both sides.
		bool SetPiece(DoorClip::Region& region, const WorldPlane* a_planes, int a_count) noexcept
		{
			bool valid = true;
			for (int i = 0; i < kPlanesPerPiece; ++i) {
				auto& equation = i ? region.sides[i - 1] : region.depth;
				equation = {0, 0, 0, 1};
				if (i >= a_count) {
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
					continue;
				}
				const double invLen = 1.0 / std::sqrt(len2);
				const auto   c = TransformPoint(g_clipTransform.convention, wp.insideRef);
				const double side = l[0] * c[0] + l[1] * c[1] + l[2] * c[2] + l[3] * c[3];
				if (!std::isfinite(side) || !std::isfinite(len2) || side == 0.0) valid = false;
				const bool   wantPositive = !wp.flip;
				const double sign = ((side >= 0.0) == wantPositive) ? invLen : -invLen;
				for (int k = 0; k < 4; ++k) {
					equation[k] = static_cast<float>(sign * l[k]);
				}
			}
			return valid;
		}

		// R79: Precompute the 5 world planes plus positive & negated clip-space planes once per
		// (doorGen, posAdjust, viewProjMat) tuple instead of recomputing 20+ 3x3 determinants per draw.
		using ClipPlane = std::array<float, 4>;

		struct FramePlaneCache
		{
			std::uint64_t doorGen = 0;
			float         eye[3]{};
			float         matrix[16]{};
			bool          valid = false;
			bool          verified = false;
			bool          clipValid = false;
			WorldPlane    world[kPlanesPerPiece]{};
			ClipPlane     clipPos[kPlanesPerPiece]{};
			ClipPlane     clipNeg[kPlanesPerPiece]{};
		} g_framePlanes;

		[[nodiscard]] bool EnsureFramePlanes(const DoorwayMaskSpec& a_door, std::uint64_t a_doorGen) noexcept
		{
			const float*       m = CurrentViewProjMat();
			const RE::NiPoint3 eye = CurrentPosAdjust();
			if (!m) {
				g_framePlanes.valid = false;
				g_clipTransform.valid = false;
				return false;
			}
			const float e[3] = { eye.x, eye.y, eye.z };
			if (g_framePlanes.valid && g_framePlanes.doorGen == a_doorGen &&
			    !g_resetClipTransform.load(std::memory_order_relaxed) &&
			    std::memcmp(g_framePlanes.eye, e, sizeof(e)) == 0 &&
			    std::memcmp(g_framePlanes.matrix, m, sizeof(g_framePlanes.matrix)) == 0) [[likely]] {
				return g_framePlanes.verified;
			}
			g_framePlanes.valid = false;
			if (!BuildDoorwayPlanes(a_door, eye, g_framePlanes.world)) {
				return false;
			}
			const bool verified = UpdateClipTransform(a_door);
			g_framePlanes.doorGen = a_doorGen;
			std::memcpy(g_framePlanes.eye, e, sizeof(e));
			std::memcpy(g_framePlanes.matrix, m, sizeof(g_framePlanes.matrix));
			g_framePlanes.verified = verified;
			g_framePlanes.clipValid = verified;
			if (verified) {
				const auto c = TransformPoint(g_clipTransform.convention, g_framePlanes.world[0].insideRef);
				for (int i = 0; i < kPlanesPerPiece; ++i) {
					const auto&  wp = g_framePlanes.world[i];
					const auto   p0 = TransformPoint(g_clipTransform.convention, wp.pts[0]);
					const auto   p1 = TransformPoint(g_clipTransform.convention, wp.pts[1]);
					const auto   p2 = TransformPoint(g_clipTransform.convention, wp.pts[2]);
					const auto   l = PlaneFromClipPoints(p0, p1, p2);
					const double len2 = l[0] * l[0] + l[1] * l[1] + l[2] * l[2] + l[3] * l[3];
					if (len2 < 1e-20 || !std::isfinite(len2)) {
						g_framePlanes.clipValid = false;
						g_framePlanes.clipPos[i] = { 0.0f, 0.0f, 0.0f, 1.0f };
						g_framePlanes.clipNeg[i] = { 0.0f, 0.0f, 0.0f, 1.0f };
						continue;
					}
					const double invLen = 1.0 / std::sqrt(len2);
					const double side = l[0] * c[0] + l[1] * c[1] + l[2] * c[2] + l[3] * c[3];
					if (!std::isfinite(side) || side == 0.0) {
						g_framePlanes.clipValid = false;
					}
					const double signPos = (side >= 0.0) ? invLen : -invLen;
					for (int k = 0; k < 4; ++k) {
						g_framePlanes.clipPos[i][k] = static_cast<float>(signPos * l[k]);
						g_framePlanes.clipNeg[i][k] = static_cast<float>(-signPos * l[k]);
					}
				}
			}
			g_framePlanes.valid = true;
			return verified;
		}

		inline void SetPieceFromCached(DoorClip::Region& a_region, int a_flipEdge) noexcept
		{
			constexpr ClipPlane kKeepAll{ 0.0f, 0.0f, 0.0f, 1.0f };
			if (a_flipEdge < 0) {
				a_region.depth = g_framePlanes.clipPos[0];
				a_region.sides[0] = g_framePlanes.clipPos[1];
				a_region.sides[1] = g_framePlanes.clipPos[2];
				a_region.sides[2] = g_framePlanes.clipPos[3];
				a_region.sides[3] = g_framePlanes.clipPos[4];
				return;
			}
			a_region.depth = (a_flipEdge == 0) ? g_framePlanes.clipNeg[0] : g_framePlanes.clipPos[0];
			for (int i = 1; i < kPlanesPerPiece; ++i) {
				if (i < a_flipEdge) {
					a_region.sides[i - 1] = g_framePlanes.clipPos[i];
				} else if (i == a_flipEdge) {
					a_region.sides[i - 1] = g_framePlanes.clipNeg[i];
				} else {
					a_region.sides[i - 1] = kKeepAll;
				}
			}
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

		// R79: Cache main-target binding state between OMSetRenderTargets / OMSetRenderTargetsAndUAVs / ClearState
		// calls so InWorldPass() performs 0 D3D11 COM queries per draw while staying exact for direct OM swaps
		// (e.g. Open Shaders DynamicCubemaps 512x512).
		std::atomic<void**> g_primaryContextSlots{ nullptr };

		struct OMTargetCache
		{
			ID3D11DeviceContext* ctx = nullptr;
			bool                 dirty = true;
			bool                 hasResultFalse = false;
			bool                 resultFalse = false;
			bool                 hasResultTrue = false;
			bool                 resultTrue = false;
		};
		thread_local OMTargetCache g_omCache{};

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
			const auto* mainDS = MainDepthStencilData(data);
			auto* mainTex2D = mainDS ? reinterpret_cast<ID3D11Texture2D*>(mainDS->texture) : nullptr;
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
				g_omCache.dirty = true;
			}

			void** const hookedSlots = g_primaryContextSlots.load(std::memory_order_acquire);
			const bool   canCache = hookedSlots != nullptr &&
			                        hookedSlots == *reinterpret_cast<void* const* const*>(ctx);
			if (canCache && !g_omCache.dirty && g_omCache.ctx == ctx) [[likely]] {
				if (!a_requireMainDSV && g_omCache.hasResultFalse) {
					return g_omCache.resultFalse;
				}
				if (a_requireMainDSV && g_omCache.hasResultTrue) {
					return g_omCache.resultTrue;
				}
			}
			if (g_omCache.dirty || g_omCache.ctx != ctx) {
				g_omCache.ctx = ctx;
				g_omCache.dirty = false;
				g_omCache.hasResultFalse = false;
				g_omCache.hasResultTrue = false;
			}

			ID3D11DepthStencilView* boundDSV = nullptr;
			ctx->OMGetRenderTargets(0, nullptr, &boundDSV);
			if (boundDSV) {
				bool match = false;
				if (boundDSV == g_cachedBoundDSV) {
					match = g_cachedDSVMatchesMain;
				} else {
					ID3D11Resource* dsvRes = nullptr;
					boundDSV->GetResource(&dsvRes);
					match = (dsvRes != nullptr && dsvRes == mainRes);
					if (dsvRes) {
						dsvRes->Release();
					}
					g_cachedBoundDSV = boundDSV;
					g_cachedDSVMatchesMain = match;
				}
				boundDSV->Release();
				if (canCache) {
					g_omCache.hasResultTrue = true;
					g_omCache.resultTrue = match;
					g_omCache.hasResultFalse = true;
					g_omCache.resultFalse = match;
				}
				return match;
			}

			if (canCache) {
				g_omCache.hasResultTrue = true;
				g_omCache.resultTrue = false;
			}
			if (a_requireMainDSV || g_cachedMainDSWidth == 0 || g_cachedMainDSHeight == 0) {
				return false;
			}

			// Fallback for any DSV-less main-screen transparent/effect sub-pass: require RTV[0] to be a 2D single-slice
			// non-cubemap render target matching mainDS dimensions.
			bool rtvOk = false;
			ID3D11RenderTargetView* boundRTV = nullptr;
			ctx->OMGetRenderTargets(1, &boundRTV, nullptr);
			if (boundRTV) {
				ID3D11Resource* rtvRes = nullptr;
				boundRTV->GetResource(&rtvRes);
				boundRTV->Release();
				if (rtvRes) {
					ID3D11Texture2D* rtvTex = nullptr;
					const HRESULT    hr = rtvRes->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&rtvTex));
					rtvRes->Release();
					if (SUCCEEDED(hr) && rtvTex) {
						D3D11_TEXTURE2D_DESC rtvDesc{};
						rtvTex->GetDesc(&rtvDesc);
						rtvTex->Release();
						rtvOk = rtvDesc.Width == g_cachedMainDSWidth &&
						        rtvDesc.Height == g_cachedMainDSHeight &&
						        rtvDesc.ArraySize == 1 &&
						        (rtvDesc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) == 0;
					}
				}
			}
			if (canCache) {
				g_omCache.hasResultFalse = true;
				g_omCache.resultFalse = rtvOk;
			}
			return rtvOk;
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

		struct GeoClass
		{
			bool isPlayer = false;
			bool isMerged = false;
		};

		// R79: Single parent-chain walk classifies both player-3D and merged-cell ownership in one pass.
		[[nodiscard]] GeoClass ClassifyGeometry(const RE::NiAVObject* a_obj, const RE::NiAVObject* a_mergedRoot) noexcept
		{
			if (!a_obj) {
				return {};
			}
			const RE::NiAVObject* p0 = g_renderPlayer3D[0];
			const RE::NiAVObject* p1 = g_renderPlayer3D[1];
			if (!g_inRenderWorld) [[unlikely]] {
				if (auto* player = RE::PlayerCharacter::GetSingleton()) {
					p0 = player->Get3D(false);
					p1 = player->Get3D(true);
				}
			}
			for (const RE::NiAVObject* p = a_obj; p; p = p->parent) {
				if (p == a_mergedRoot) {
					return { false, true };
				}
				if (p == p0 || p == p1) {
					return { true, false };
				}
			}
			return { false, false };
		}

		[[nodiscard]] bool IsMergedShape(const RE::NiAVObject* a_obj, const RE::NiAVObject* a_mergedRoot) noexcept
		{
			return IsUnderSubtree(a_obj, a_mergedRoot);
		}

		// Only the setup thread may attribute an existing Draw* call to this pass.
		thread_local GatePreview::Ticket g_previewDraw{};

		// Only the world-render thread reads this snapshot after taking g_stateLock.
		// No scene object or renderer context survives the view.
		FrameClip::Alternative g_frameProbe{};
		struct ViewProbe
		{
			FrameClip::Alternative frame{};
			FrameClip::Counts total{};
			FrameClip::Pass pass{};
			std::uint32_t generation{};
			bool active{}, sample{}, built{};
			WorldPlane planes[5]{};
			std::chrono::steady_clock::time_point start{};

			void Report()
			{
				const auto& t = total;
				if (!t.views) return;
				logger::info("[FrameClip] door={:08X} gen={} views={} worldUs={} draws={} planned={} bound={} failed={} "
					"empty={} depth={} edge={} host={} other={} sampleDraws={} wasEmpty={} removed={} added={}",
					frame.door, generation, t.views, t.worldUs, t.draws, t.planned, t.bound, t.failed, t.empty,
					t.depth, t.edge, t.host, t.other, t.sampled, t.wasEmpty, t.removed, t.added);
				total = {};
			}

			void Begin(const FrameClip::Alternative& snapshot, std::uint32_t id)
			{
				if (id != generation || snapshot.door != frame.door) {
					Report();
					generation = id;
					frame = snapshot;
				}
				active = frame.door != 0;
				if (!active) return;
				pass = {};
				sample = frame.paired && total.views % 8 == 0;
				built = false;
				start = std::chrono::steady_clock::now();
			}

			void Finish()
			{
				if (!active) return;
				active = false;
				total.worldUs += std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - start).count();
				if (++total.views == 32) Report();
			}

			void Observe(const DoorwayMaskSpec& live, const RE::NiBound& sphere, bool merged,
				bool clear, bool within, bool depthOutside)
			{
				if (!active || live.weatherView != generation) return;
				if (merged && clear) pass.cause = depthOutside ? FrameClip::Cause::RemoteDepth : FrameClip::Cause::RemoteEdge;
				if (!merged && within) pass.cause = FrameClip::Cause::HostInside;
				if (!sample) return;
				if (!built) {
					auto alternate = live;
					alternate.inward = { frame.normal.x, frame.normal.y, 0 };
					alternate.right = { frame.normal.y, -frame.normal.x, 0 };
					alternate.center.x = frame.center.x;
					alternate.center.y = frame.center.y;
					alternate.halfWidth = frame.halfWidth;
					built = BuildDoorwayPlanes(alternate, CurrentPosAdjust(), planes);
					if (!built) return;
				}
				auto shifted = sphere;
				if (merged) {
					const auto p = frame.MergedPoint({ sphere.center.x, sphere.center.y });
					shifted.center.x = p.x;
					shifted.center.y = p.y;
				}
				bool outside = false, inside = true;
				for (const auto& plane : planes) {
					const auto side = SideOf(plane.plane, shifted);
					outside |= side == Side::kOutside;
					inside &= side == Side::kInside;
				}
				pass.compared = true;
				pass.proposedEmpty = merged ? outside : inside;
			}
		};

		thread_local ViewProbe g_viewProbe{};

		void PlanMerged(
			const RE::BSRenderPass* a_pass,
			const DoorwayMaskSpec&  a_door,
			std::uint64_t           a_doorGen,
			const GeoClass&         a_geoClass,
			bool                    a_distant)
		{
			auto* geo = a_pass->geometry;
			if (a_geoClass.isPlayer || DoorGeometry::IsExemptDoorLeaf(geo)) {
				return;
			}
			const bool mergedSpace = a_geoClass.isMerged;
			// F9/R79: Ensure per-frame doorway planes & verified clip-space equations are up to date (0 work on hit).
			if (!EnsureFramePlanes(a_door, a_doorGen)) {
				return;
			}

			// These tiles can straddle the near grid. Keep all four original
			// aperture edges. A fifth plane beyond the opening at the front row
			// excludes near cells. Require a valid clipped pass even for a whole tile.
			if (a_distant) [[unlikely]] {
				if (!mergedSpace || !a_door.distantRoot || geo->parent != a_door.distantRoot) return;
				WorldPlane planes[kPlanesPerPiece];
				for (int i = 0; i < kPlanesPerPiece; ++i) planes[i] = g_framePlanes.world[i];
				auto& front = planes[0];
				const auto& n = a_door.distantNormal;
				const auto& p = a_door.distantPoint;
				const auto offset = p - CurrentPosAdjust();
				if (!(offset.x * n.x + offset.y * n.y > 1.0f)) return;
				front.plane = PlaneThrough(p, n);
				front.pts[0] = p;
				front.pts[1] = p + RE::NiPoint3{ -n.y, n.x, 0.0f } * 1024.0f;
				front.pts[2] = p + RE::NiPoint3{ 0.0f, 0.0f, 1024.0f };
				front.insideRef = p + n * 256.0f;
				if (!SetPiece(g_job.window.regions[0], planes, kPlanesPerPiece)) return;
				g_job.window.count = 1;
				g_job.active = true;
				return;
			}

			const auto& bound = geo->worldBound;
			Side        sides[kPlanesPerPiece]{};
			bool        clear = false;   // wholly outside X
			bool        within = true;   // wholly inside X
			for (int i = 0; i < kPlanesPerPiece; ++i) {
				sides[i] = SideOf(g_framePlanes.world[i].plane, bound);
				clear |= (sides[i] == Side::kOutside);
				within &= (sides[i] == Side::kInside);
			}
			if (g_viewProbe.active) [[unlikely]] {
				g_viewProbe.Observe(a_door, bound, mergedSpace, clear, within, sides[0] == Side::kOutside);
			}

			if (GatePreview::trace.Active()) [[unlikely]] {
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
					MaybeEvaluateClipHealth();
					return;
				}
				if (within) {
					++g_stats.passesWhole;
					g_health.whole.store(g_health.whole.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
					MaybeEvaluateClipHealth();
					return;
				}
				g_job.active = true;
				g_job.window.count = 1;
				SetPieceFromCached(g_job.window.regions[0], -1);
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
				MaybeEvaluateClipHealth();
				return;
			}
			g_job.active = true;
			// Assign each host fragment to its first failed inequality. A region
			// includes every prior positive half-space and the current negative one.
			g_job.window.count = 0;
			for (int edge = 0; edge != kPlanesPerPiece; ++edge) {
				const auto classification = sides[edge];
				if (classification != Side::kInside) {
					SetPieceFromCached(g_job.window.regions[g_job.window.count++], edge);
				}
				if (classification == Side::kOutside) break;
			}
			if (g_job.window.count == 0) {
				g_job.skip = true;
			}
			++g_stats.passesCut;
		}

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
			std::optional<DoorClip::Layout> outputs;
		};

		std::shared_mutex                           g_capturedLock;
		std::unordered_map<const void*, CapturedVS> g_capturedVS;
		std::atomic<std::uint64_t>                  g_nextVSGen{ 1 };
		std::atomic<std::uint64_t>                  g_capturedVersion{ 1 };
		std::atomic<bool>                           g_captureActive{ true };

		using CreateVertexShader_t = HRESULT(STDMETHODCALLTYPE*)(
			ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
		using CreatePixelShader_t = HRESULT(STDMETHODCALLTYPE*)(
			ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
		using D3D11CreateDeviceAndSwapChain_t = HRESULT(WINAPI*)(
			IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
			const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
		using D3D11CreateDevice_t = HRESULT(WINAPI*)(
			IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
			ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

		constexpr std::size_t kCreateVertexShaderSlot = 12;
		constexpr std::size_t kCreatePixelShaderSlot = 15;

		// Scheme 2 (universal CS/OS b6 auto-discovery): reflects FeatureData cbuffer offsets from live
		// Pixel Shader DXBC RDEF metadata, cached by cbuffer byte size (zero per-frame cost).
		std::shared_mutex                                    g_reflectedFeatureLock;
		std::unordered_map<std::uint32_t, FeatureData::Layout> g_reflectedFeatureLayouts;
		std::atomic<std::uint32_t>                           g_rdefStartupBudget{ 32u };
		std::atomic<std::uint32_t>                           g_rdefMissingSize{ 0u };
		std::atomic<std::uint32_t>                           g_rdefMissingBudget{ 0u };

		[[nodiscard]] bool ContainsAscii(const void* a_data, std::size_t a_len, const char* a_needle, std::size_t a_needleLen) noexcept
		{
			if (!a_data || !a_needle || a_needleLen == 0 || a_len < a_needleLen) return false;
			const std::string_view hay(static_cast<const char*>(a_data), a_len);
			return hay.find(std::string_view(a_needle, a_needleLen)) != std::string_view::npos;
		}

		void MergeReflectedLayout(FeatureData::Layout& a_dst, const FeatureData::Layout& a_src) noexcept
		{
			if (!a_dst.wetness.Valid() && a_src.wetness.Valid()) a_dst.wetness = a_src.wetness;
			if (!a_dst.rainRefraction.Valid() && a_src.rainRefraction.Valid()) a_dst.rainRefraction = a_src.rainRefraction;
			if (!a_dst.hasIBL && a_src.hasIBL) {
				a_dst.hasIBL = true;
				a_dst.iblOffset = a_src.iblOffset;
				a_dst.iblSize = a_src.iblSize;
				a_dst.iblEnable = a_src.iblEnable;
				a_dst.iblPreserveFog = a_src.iblPreserveFog;
				a_dst.iblUseStatic = a_src.iblUseStatic;
				a_dst.iblEnvScale = a_src.iblEnvScale;
				a_dst.iblSkyScale = a_src.iblSkyScale;
				a_dst.iblDalcMode = a_src.iblDalcMode;
				a_dst.hasIblPreserveFog = a_src.hasIblPreserveFog;
				a_dst.hasIblUseStatic = a_src.hasIblUseStatic;
				a_dst.hasIblScales = a_src.hasIblScales;
				a_dst.hasIblDalcMode = a_src.hasIblDalcMode;
			}
			if (!a_dst.hasUtility && a_src.hasUtility) {
				a_dst.hasUtility = true;
				a_dst.utility = a_src.utility;
				a_dst.utilityLen = a_src.utilityLen;
			}
			if (!a_dst.hasLinear && a_src.hasLinear) {
				a_dst.hasLinear = true;
				a_dst.linear = a_src.linear;
				a_dst.linearLen = a_src.linearLen;
				a_dst.linearEnable = a_src.linearEnable;
				a_dst.linearAces = a_src.linearAces;
				a_dst.linearGamma = a_src.linearGamma;
				a_dst.linearAmbientMult = a_src.linearAmbientMult;
				a_dst.hasLinearAmbientMult = a_src.hasLinearAmbientMult;
			}
			if (!a_dst.hasFog && a_src.hasFog) {
				a_dst.hasFog = true;
				a_dst.fog = a_src.fog;
				a_dst.fogSize = a_src.fogSize;
				a_dst.fogEnable = a_src.fogEnable;
				a_dst.fogHeight = a_src.fogHeight;
				a_dst.fogHeight2 = a_src.fogHeight2;
				a_dst.fogVolume = a_src.fogVolume;
				a_dst.mists = a_src.mists;
				a_dst.hasFogVolume = a_src.hasFogVolume;
				a_dst.hasFogMists = a_src.hasFogMists;
			}
			if (!a_dst.snow && a_src.snow) {
				a_dst.snow = a_src.snow;
				a_dst.snowLen = a_src.snowLen;
				a_dst.snowHeightOff = a_src.snowHeightOff;
				a_dst.snowEnableOff = a_src.snowEnableOff;
				a_dst.snowMapScaleOff = a_src.snowMapScaleOff;
				a_dst.snowMapOffsetOff = a_src.snowMapOffsetOff;
				a_dst.snowFireCountOff = a_src.snowFireCountOff;
				a_dst.snowLandscapeOff = a_src.snowLandscapeOff;
			}
		}

		void TryObservePixelShaderFeatureData(const void* a_bytecode, SIZE_T a_len) noexcept
		{
			if (!a_bytecode || a_len < 64 || a_len >= 8u * 1024u * 1024u || std::memcmp(a_bytecode, "DXBC", 4) != 0) {
				return;
			}
			bool takeBudget = false;
			std::uint32_t curStartup = g_rdefStartupBudget.load(std::memory_order_relaxed);
			while (curStartup > 0) {
				if (g_rdefStartupBudget.compare_exchange_weak(curStartup, curStartup - 1, std::memory_order_relaxed)) {
					takeBudget = true;
					break;
				}
			}
			if (!takeBudget) {
				std::uint32_t curMiss = g_rdefMissingBudget.load(std::memory_order_relaxed);
				while (curMiss > 0) {
					if (g_rdefMissingBudget.compare_exchange_weak(curMiss, curMiss - 1, std::memory_order_relaxed)) {
						takeBudget = true;
						break;
					}
				}
			}
			if (!takeBudget) {
				return;
			}
			if (!ContainsAscii(a_bytecode, a_len, "FeatureData", 11)) {
				// Not a CS/OS shader; refund startup probe budget so vanilla shaders do not exhaust it.
				if (g_rdefStartupBudget.load(std::memory_order_relaxed) < 32u) {
					g_rdefStartupBudget.fetch_add(1u, std::memory_order_relaxed);
				}
				return;
			}
			const auto& procs = GetShaderCompilerProcs();
			if (!procs.reflect) {
				return;
			}
			auto reflected = FeatureData::Reflect(procs.reflect, a_bytecode, a_len);
			if (!reflected || reflected->bufferSize == 0) {
				return;
			}
			bool insertedNew = false;
			FeatureData::Layout snapshot{};
			{
				std::unique_lock lock(g_reflectedFeatureLock);
				auto [it, created] = g_reflectedFeatureLayouts.try_emplace(reflected->bufferSize, *reflected);
				if (!created) {
					MergeReflectedLayout(it->second, *reflected);
				}
				insertedNew = created;
				snapshot = it->second;
			}
			if (reflected->bufferSize == g_rdefMissingSize.load(std::memory_order_relaxed)) {
				g_rdefMissingBudget.store(0u, std::memory_order_relaxed);
			}
			if (insertedNew) {
				logger::info("[DoorB6] RDEF discovered FeatureData size=0x{:X} wet=0x{:X}({}) ibl=0x{:X}({}) "
					"fog=0x{:X}({}) rr=0x{:X}({}) snow=0x{:X}({})",
					snapshot.bufferSize,
					snapshot.wetness.offset, snapshot.wetness.Valid(),
					snapshot.iblOffset, snapshot.hasIBL,
					snapshot.fog, snapshot.hasFog,
					snapshot.rainRefraction.offset, snapshot.rainRefraction.Valid(),
					snapshot.snow, snapshot.snow != 0);
			}
		}

		struct DeviceTable
		{
			void**               slots = nullptr;
			CreateVertexShader_t createVertexShader = nullptr;
			CreatePixelShader_t  createPixelShader = nullptr;
		};
		std::mutex              g_deviceLock;
		std::deque<DeviceTable> g_deviceTables;

		D3D11CreateDeviceAndSwapChain_t g_origCreateDevAndSwapChain = nullptr;
		D3D11CreateDevice_t             g_origCreateDev = nullptr;

		HRESULT STDMETHODCALLTYPE CreatePixelShaderHook(
			ID3D11Device*       a_dev,
			const void*         a_bytecode,
			SIZE_T              a_len,
			ID3D11ClassLinkage* a_linkage,
			ID3D11PixelShader** a_outPS)
		{
			CreatePixelShader_t orig = nullptr;
			{
				std::scoped_lock lock(g_deviceLock);
				auto**           slots = a_dev ? *reinterpret_cast<void***>(a_dev) : nullptr;
				for (const auto& t : g_deviceTables) {
					if (t.slots == slots) {
						orig = t.createPixelShader;
						break;
					}
				}
				if (!orig && !g_deviceTables.empty()) {
					orig = g_deviceTables.front().createPixelShader;
				}
			}
			if (!orig) {
				return E_FAIL;
			}
			const HRESULT hr = orig(a_dev, a_bytecode, a_len, a_linkage, a_outPS);
			if (SUCCEEDED(hr) && a_outPS && *a_outPS) {
				TryObservePixelShaderFeatureData(a_bytecode, a_len);
			}
			return hr;
		}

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
				g_capturedVersion.fetch_add(1, std::memory_order_release);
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
			for (const auto& t : g_deviceTables) {
				if (t.slots == slots) {
					// Already installed on this vtable (e.g. during Pre-D3D IAT hook); another mod wrapped
					// slot 12 later. Never overwrite our saved original or re-patch, which creates a
					// self-recursive call cycle and instant stack overflow (0xC00000FD).
					return;
				}
			}
			auto& entry = g_deviceTables.emplace_back();
			entry.slots = slots;
			entry.createVertexShader = reinterpret_cast<CreateVertexShader_t>(slots[kCreateVertexShaderSlot]);
			entry.createPixelShader = reinterpret_cast<CreatePixelShader_t>(slots[kCreatePixelShaderSlot]);
			REL::safe_write(reinterpret_cast<std::uintptr_t>(&slots[kCreateVertexShaderSlot]),
				reinterpret_cast<std::uintptr_t>(&CreateVertexShaderHook));
			if (entry.createPixelShader && slots[kCreatePixelShaderSlot] != reinterpret_cast<void*>(&CreatePixelShaderHook)) {
				REL::safe_write(reinterpret_cast<std::uintptr_t>(&slots[kCreatePixelShaderSlot]),
					reinterpret_cast<std::uintptr_t>(&CreatePixelShaderHook));
			}
			static std::atomic<bool> s_loggedDevHook{ false };
			if (!s_loggedDevHook.exchange(true, std::memory_order_relaxed)) {
				logger::info("[NativeMask] Hooked ID3D11Device::CreateVertexShader & CreatePixelShader (dev=0x{:X})",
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
			const std::string candidates[2] = {
				std::format("Data\\ShaderCache\\{}\\{:X}.vso", a_shaderTypeName, a_shaderID),
				std::format("Data\\SKSE\\Plugins\\CommunityShaders\\PrecompiledShaderCache\\{}\\{:X}.vso", a_shaderTypeName, a_shaderID)
			};
			HANDLE h = INVALID_HANDLE_VALUE;
			for (const auto& path : candidates) {
				h = ::CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
					nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
				if (h != INVALID_HANDLE_VALUE) break;
			}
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
			std::uint64_t         capVer = 0;
			const void*           bsVs = nullptr;
			ID3D11GeometryShader* gs = nullptr;
		};

		struct ShaderCache
		{
			std::unordered_map<const void*, BoundVSCache>          byBoundVS;
			std::map<DoorClip::Layout, Microsoft::WRL::ComPtr<ID3D11GeometryShader>> programs;
			Microsoft::WRL::ComPtr<ID3D11Buffer> apertureBuffer;
			// R79: 1-slot lock-free fast cache for consecutive draws sharing the same VS, plus last-uploaded CB mirror.
			const void*           lastCacheKey = nullptr;
			std::uint64_t         lastCapVer = 0;
			std::uint64_t         lastCapturedGen = 0;
			const void*           lastBsVs = nullptr;
			ID3D11GeometryShader* lastGS = nullptr;
			bool                  lastUniformsValid = false;
			DoorClip::Uniforms    lastUniforms{};
		} g_shaders;

		ID3D11GeometryShader* FindClipProgram(DoorClip::Layout layout)
		{
			auto [slot, create] = g_shaders.programs.try_emplace(std::move(layout));
			if (create) {
				auto& compiler = GetShaderCompilerProcs();
				const auto candidate = DoorClip::Generate(slot->first, compiler.reflect, compiler.compile);
				auto* renderer = DrawingDevice();
				auto* program = candidate.bytecode.Get();
				if (program && renderer && SUCCEEDED(renderer->CreateGeometryShader(
					program->GetBufferPointer(), program->GetBufferSize(), nullptr, slot->second.GetAddressOf()))) {
					++g_stats.gsCompiled;
				} else if (++g_stats.gsFailed <= 10) {
					logger::warn("[NativeMask] ThresholdWindow unavailable (trials={}): {}", candidate.trials, candidate.failure);
				}
			}
			return slot->second.Get();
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

			const void*         cacheKey = bound.ptr ? static_cast<const void*>(bound.ptr) : static_cast<const void*>(a_vs);
			const std::uint64_t capVer = g_capturedVersion.load(std::memory_order_acquire);
			if (g_shaders.lastCacheKey == cacheKey && g_shaders.lastCapVer == capVer &&
			    (g_shaders.lastCapturedGen != 0 || g_shaders.lastBsVs == a_vs)) [[likely]] {
				return g_shaders.lastGS;
			}
			if (const auto it = g_shaders.byBoundVS.find(cacheKey); it != g_shaders.byBoundVS.end()) {
				if (it->second.capVer == capVer && (it->second.gen != 0 || it->second.bsVs == a_vs)) {
					g_shaders.lastCacheKey = cacheKey;
					g_shaders.lastCapVer = capVer;
					g_shaders.lastCapturedGen = it->second.gen;
					g_shaders.lastBsVs = it->second.bsVs;
					g_shaders.lastGS = it->second.gs;
					return it->second.gs;
				}
			}

			std::uint64_t capturedGen = 0;
			if (bound.ptr) {
				std::shared_lock lock(g_capturedLock);
				if (const auto it = g_capturedVS.find(bound.ptr); it != g_capturedVS.end()) {
					capturedGen = it->second.gen;
				}
			}

			if (const auto it = g_shaders.byBoundVS.find(cacheKey); it != g_shaders.byBoundVS.end()) {
				if (it->second.gen == capturedGen && (capturedGen != 0 || it->second.bsVs == a_vs)) {
					it->second.capVer = capVer;
					g_shaders.lastCacheKey = cacheKey;
					g_shaders.lastCapVer = capVer;
					g_shaders.lastCapturedGen = capturedGen;
					g_shaders.lastBsVs = it->second.bsVs;
					g_shaders.lastGS = it->second.gs;
					return it->second.gs;
				}
			}

			std::optional<DoorClip::Layout> outs;
			const auto describe = [](const void* blob, std::size_t bytes) {
				return DoorClip::Describe(GetShaderCompilerProcs().reflect, blob, bytes);
			};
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
					outs = describe(localBC.data(), localBC.size());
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
					outs = describe(vso->data(), vso->size());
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
						outs = describe(bc, sz);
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

			auto* gs = outs ? FindClipProgram(std::move(*outs)) : nullptr;
			g_shaders.byBoundVS.insert_or_assign(cacheKey, BoundVSCache{ capturedGen, capVer, a_vs, gs });
			g_shaders.lastCacheKey = cacheKey;
			g_shaders.lastCapVer = capVer;
			g_shaders.lastCapturedGen = capturedGen;
			g_shaders.lastBsVs = a_vs;
			g_shaders.lastGS = gs;
			return gs;
		}

		// ---- Draw call fallback + CS SharedData (b5) shadow capture hooks on ID3D11DeviceContext ----

		// Derive the explicit-this function types from the installed D3D11 SDK.
		template <class Result, class... Params>
		auto ContextProc(Result (STDMETHODCALLTYPE ID3D11DeviceContext::*)(Params...))
			-> Result (STDMETHODCALLTYPE *)(ID3D11DeviceContext*, Params...);

		constexpr std::size_t kDrawIndexed = 12, kDraw = 13, kMap = 14, kUnmap = 15,
		                      kDrawIndexedInstanced = 20, kDrawInstanced = 21,
		                      kOMSetRenderTargets = 33, kOMSetRenderTargetsAndUAVs = 34,
		                      kUpdateSubresource = 48, kClearState = 110;

		struct ContextTable
		{
			void**                 slots = nullptr;
			decltype(ContextProc(&ID3D11DeviceContext::DrawIndexed)) drawIndexed = nullptr;
			decltype(ContextProc(&ID3D11DeviceContext::Draw)) draw = nullptr;
			decltype(ContextProc(&ID3D11DeviceContext::DrawIndexedInstanced)) drawIndexedInstanced = nullptr;
			decltype(ContextProc(&ID3D11DeviceContext::DrawInstanced)) drawInstanced = nullptr;
			decltype(ContextProc(&ID3D11DeviceContext::Map)) map = nullptr;
			decltype(ContextProc(&ID3D11DeviceContext::Unmap)) unmap = nullptr;
			decltype(ContextProc(&ID3D11DeviceContext::OMSetRenderTargets)) omSetRenderTargets = nullptr;
			decltype(ContextProc(&ID3D11DeviceContext::OMSetRenderTargetsAndUnorderedAccessViews)) omSetRenderTargetsAndUAVs = nullptr;
			decltype(ContextProc(&ID3D11DeviceContext::UpdateSubresource)) updateSubresource = nullptr;
			decltype(ContextProc(&ID3D11DeviceContext::ClearState)) clearState = nullptr;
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

		// Threshold for observing PS b6 uploads. Lowered to 0x200 so RDEF-discovered CS 1.x layouts work too.
		constexpr UINT kCSFeatureDataMinSize   = 0x200u;
		bool g_builtForDifferentWeather = false;
		bool g_builtForRainy = false;
		bool g_outdoorPairValid = false;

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

		const ContextTable* OriginalsSlowPtr(ID3D11DeviceContext* a_ctx) noexcept
		{
			std::scoped_lock lock(g_tablesLock);
			if (const auto* t = TableOfLocked(a_ctx)) {
				return t;
			}
			return g_tables.empty() ? nullptr : &g_tables.front();
		}

		// R79: Zero-copy pointer lookup into pointer-stable std::deque<ContextTable>.
		[[nodiscard]] inline const ContextTable* OriginalsPtr(ID3D11DeviceContext* a_ctx) noexcept
		{
			if (a_ctx) [[likely]] {
				if (const auto* primary = g_primaryTable.load(std::memory_order_acquire)) [[likely]] {
					if (primary->slots == *reinterpret_cast<void* const* const*>(a_ctx)) [[likely]] {
						return primary;
					}
				}
			}
			return OriginalsSlowPtr(a_ctx);
		}

		void STDMETHODCALLTYPE DrawIndexedHook(ID3D11DeviceContext* a_ctx, UINT a_cnt, UINT a_start, INT a_base)
		{
			if (g_dropDraws) [[unlikely]] {
				return;
			}
			const auto* tbl = OriginalsPtr(a_ctx);
			if (tbl && tbl->drawIndexed) [[likely]] {
				if (g_viewProbe.active) [[unlikely]] g_viewProbe.pass.Issue(g_viewProbe.total);
				if (g_previewDraw) [[unlikely]] {
					GatePreview::trace.Mark(g_previewDraw, GatePreview::Issued);
					InteriorActors::frames.Mark(g_previewDraw, GatePreview::Issued);
				}
				tbl->drawIndexed(a_ctx, a_cnt, a_start, a_base);
			}
		}

		void STDMETHODCALLTYPE DrawHook(ID3D11DeviceContext* a_ctx, UINT a_cnt, UINT a_start)
		{
			if (g_dropDraws) [[unlikely]] {
				return;
			}
			const auto* tbl = OriginalsPtr(a_ctx);
			if (tbl && tbl->draw) [[likely]] {
				if (g_viewProbe.active) [[unlikely]] g_viewProbe.pass.Issue(g_viewProbe.total);
				if (g_previewDraw) [[unlikely]] {
					GatePreview::trace.Mark(g_previewDraw, GatePreview::Issued);
					InteriorActors::frames.Mark(g_previewDraw, GatePreview::Issued);
				}
				tbl->draw(a_ctx, a_cnt, a_start);
			}
		}

		void STDMETHODCALLTYPE DrawIndexedInstancedHook(ID3D11DeviceContext* a_ctx, UINT a_cnt, UINT a_inst, UINT a_start, INT a_base, UINT a_si)
		{
			if (g_dropDraws) [[unlikely]] {
				return;
			}
			const auto* tbl = OriginalsPtr(a_ctx);
			if (tbl && tbl->drawIndexedInstanced) [[likely]] {
				if (g_viewProbe.active) [[unlikely]] g_viewProbe.pass.Issue(g_viewProbe.total);
				if (g_previewDraw) [[unlikely]] {
					GatePreview::trace.Mark(g_previewDraw, GatePreview::Issued);
					InteriorActors::frames.Mark(g_previewDraw, GatePreview::Issued);
				}
				tbl->drawIndexedInstanced(a_ctx, a_cnt, a_inst, a_start, a_base, a_si);
			}
		}

		void STDMETHODCALLTYPE DrawInstancedHook(ID3D11DeviceContext* a_ctx, UINT a_cnt, UINT a_inst, UINT a_start, UINT a_si)
		{
			if (g_dropDraws) [[unlikely]] {
				return;
			}
			const auto* tbl = OriginalsPtr(a_ctx);
			if (tbl && tbl->drawInstanced) [[likely]] {
				if (g_viewProbe.active) [[unlikely]] g_viewProbe.pass.Issue(g_viewProbe.total);
				if (g_previewDraw) [[unlikely]] {
					GatePreview::trace.Mark(g_previewDraw, GatePreview::Issued);
					InteriorActors::frames.Mark(g_previewDraw, GatePreview::Issued);
				}
				tbl->drawInstanced(a_ctx, a_cnt, a_inst, a_start, a_si);
			}
		}

		void STDMETHODCALLTYPE OMSetRenderTargetsHook(
			ID3D11DeviceContext*          a_ctx,
			UINT                          a_numViews,
			ID3D11RenderTargetView* const* a_rtvs,
			ID3D11DepthStencilView*       a_dsv)
		{
			g_omCache.dirty = true;
			if (const auto* tbl = OriginalsPtr(a_ctx); tbl && tbl->omSetRenderTargets) [[likely]] {
				tbl->omSetRenderTargets(a_ctx, a_numViews, a_rtvs, a_dsv);
			}
		}

		void STDMETHODCALLTYPE OMSetRenderTargetsAndUAVsHook(
			ID3D11DeviceContext*             a_ctx,
			UINT                             a_numRTVs,
			ID3D11RenderTargetView* const*   a_rtvs,
			ID3D11DepthStencilView*          a_dsv,
			UINT                             a_uavStartSlot,
			UINT                             a_numUAVs,
			ID3D11UnorderedAccessView* const* a_uavs,
			const UINT*                      a_uavInitialCounts)
		{
			g_omCache.dirty = true;
			if (const auto* tbl = OriginalsPtr(a_ctx); tbl && tbl->omSetRenderTargetsAndUAVs) [[likely]] {
				tbl->omSetRenderTargetsAndUAVs(a_ctx, a_numRTVs, a_rtvs, a_dsv,
					a_uavStartSlot, a_numUAVs, a_uavs, a_uavInitialCounts);
			}
		}

		void STDMETHODCALLTYPE ClearStateHook(ID3D11DeviceContext* a_ctx)
		{
			g_omCache.dirty = true;
			if (const auto* tbl = OriginalsPtr(a_ctx); tbl && tbl->clearState) [[likely]] {
				tbl->clearState(a_ctx);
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
			const auto* tbl = OriginalsPtr(a_ctx);
			const auto  orig = tbl ? tbl->map : nullptr;
			if (!orig) {
				return E_FAIL;
			}
			const HRESULT hr = orig(a_ctx, a_res, a_sub, a_mapType, a_mapFlags, a_mapped);
			if (SUCCEEDED(hr) && a_sub == 0 && a_mapped && a_mapped->pData &&
			    (a_mapType == D3D11_MAP_WRITE_DISCARD || a_mapType == D3D11_MAP_WRITE ||
			     a_mapType == D3D11_MAP_WRITE_NO_OVERWRITE)) {
				if (a_res == g_csSharedDataCB.load(std::memory_order_relaxed)) [[unlikely]] {
					std::scoped_lock lock(g_csSharedDataLock);
					g_mappedSharedDataCtx = a_ctx;
					g_mappedSharedDataPtr = a_mapped->pData;
				} else if (a_res == g_csFeatureDataCB.load(std::memory_order_relaxed)) [[unlikely]] {
					std::scoped_lock lock(g_csFeatureDataLock);
					g_mappedFeatureDataCtx = a_ctx;
					g_mappedFeatureDataPtr = a_mapped->pData;
				} else if (a_res == g_csPerShaderCB.load(std::memory_order_relaxed)) [[unlikely]] {
					std::scoped_lock lock(g_csPerShaderLock);
					g_mappedPerShaderCtx = a_ctx;
					g_mappedPerShaderPtr = a_mapped->pData;
				}
			}
			return hr;
		}

		void STDMETHODCALLTYPE UnmapHook(ID3D11DeviceContext* a_ctx, ID3D11Resource* a_res, UINT a_sub)
		{
			const auto* tbl = OriginalsPtr(a_ctx);
			const auto  orig = tbl ? tbl->unmap : nullptr;
			if (a_sub == 0) {
				if (a_res == g_csSharedDataCB.load(std::memory_order_relaxed)) [[unlikely]] {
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
				} else if (a_res == g_csFeatureDataCB.load(std::memory_order_relaxed)) [[unlikely]] {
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
				} else if (a_res == g_csPerShaderCB.load(std::memory_order_relaxed)) [[unlikely]] {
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
			if (orig) [[likely]] {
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
				if (a_dst == g_csSharedDataCB.load(std::memory_order_relaxed)) [[unlikely]] {
					const UINT sz = g_csSharedDataSize.load(std::memory_order_relaxed);
					if (sz >= 0x290u && sz <= 65536u) {
						std::scoped_lock lock(g_csSharedDataLock);
						g_csSharedDataCpu.resize(sz);
						std::memcpy(g_csSharedDataCpu.data(), a_srcData, sz);
						g_csSharedDataHasCpu.store(true, std::memory_order_release);
						g_csSharedDataGen.fetch_add(1, std::memory_order_release);
					}
				} else if (a_dst == g_csFeatureDataCB.load(std::memory_order_relaxed)) [[unlikely]] {
					const UINT sz = g_csFeatureDataSize.load(std::memory_order_relaxed);
					if (sz >= kCSFeatureDataMinSize && sz <= 65536u) {
						std::scoped_lock lock(g_csFeatureDataLock);
						g_csFeatureDataCpu.resize(sz);
						std::memcpy(g_csFeatureDataCpu.data(), a_srcData, sz);
						g_csFeatureDataHasCpu.store(true, std::memory_order_release);
						g_csFeatureDataGen.fetch_add(1, std::memory_order_release);
					}
				} else if (a_dst == g_csPerShaderCB.load(std::memory_order_relaxed)) [[unlikely]] {
					const UINT sz = g_csPerShaderSize.load(std::memory_order_relaxed);
					if (sz >= kCSPerShaderMinSize && sz <= kCSPerShaderMaxSize) {
						std::scoped_lock lock(g_csPerShaderLock);
						g_csPerShaderCpu.resize(sz);
						std::memcpy(g_csPerShaderCpu.data(), a_srcData, sz);
						g_csPerShaderValid = true;
					}
				}
			}
			if (const auto* tbl = OriginalsPtr(a_ctx); tbl && tbl->updateSubresource) [[likely]] {
				tbl->updateSubresource(a_ctx, a_dst, a_sub, a_dstBox, a_srcData, a_srcRowPitch, a_srcDepthPitch);
			}
		}

		void EnsureContextHooks(ID3D11DeviceContext* a_ctx)
		{
			if (!a_ctx) {
				return;
			}
			// R79: Lock-free fast-path for already-hooked primary context (avoids 444k+ mutex locks).
			if (const auto* primary = g_primaryTable.load(std::memory_order_acquire)) [[likely]] {
				if (primary->slots == *reinterpret_cast<void* const* const*>(a_ctx)) [[likely]] {
					return;
				}
			}
			std::scoped_lock lock(g_tablesLock);
			auto**           slots = *reinterpret_cast<void***>(a_ctx);
			if (!slots || TableOfLocked(a_ctx) != nullptr) {
				// Already installed on this vtable: never overwrite saved originals even if another mod wrapped them later.
				return;
			}
			auto& t = g_tables.emplace_back();
			t.slots = slots;
			const auto replace = [&t]<class Fn>(Fn ContextTable::* field, std::size_t index, Fn next) {
				void** entry = t.slots + index;
				auto current = reinterpret_cast<Fn>(*entry);
				if (!current || current == next) return;
				t.*field = current;
				REL::safe_write(reinterpret_cast<std::uintptr_t>(entry), reinterpret_cast<std::uintptr_t>(next));
			};
			replace(&ContextTable::drawIndexed, kDrawIndexed, &DrawIndexedHook);
			replace(&ContextTable::draw, kDraw, &DrawHook);
			replace(&ContextTable::drawIndexedInstanced, kDrawIndexedInstanced, &DrawIndexedInstancedHook);
			replace(&ContextTable::drawInstanced, kDrawInstanced, &DrawInstancedHook);
			replace(&ContextTable::map, kMap, &MapHook);
			replace(&ContextTable::unmap, kUnmap, &UnmapHook);
			replace(&ContextTable::omSetRenderTargets, kOMSetRenderTargets, &OMSetRenderTargetsHook);
			replace(&ContextTable::omSetRenderTargetsAndUAVs, kOMSetRenderTargetsAndUAVs, &OMSetRenderTargetsAndUAVsHook);
			replace(&ContextTable::updateSubresource, kUpdateSubresource, &UpdateSubresourceHook);
			replace(&ContextTable::clearState, kClearState, &ClearStateHook);
			// Publish g_tables[0] only after all slots and originals are populated.
			const ContextTable* expected = nullptr;
			if (g_primaryTable.compare_exchange_strong(expected, &t, std::memory_order_release, std::memory_order_relaxed)) {
				if (t.omSetRenderTargets && t.omSetRenderTargetsAndUAVs && t.clearState) {
					g_primaryContextSlots.store(slots, std::memory_order_release);
				}
			}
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
			const auto*              orig = OriginalsPtr(a_ctx);
			const HRESULT            hr = (orig && orig->map)
			                                  ? orig->map(a_ctx, g_extSharedDataCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)
			                                  : a_ctx->Map(g_extSharedDataCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
			if (FAILED(hr) || !mapped.pData) {
				return nullptr;
			}
			std::memcpy(mapped.pData, local.data(), neededSize);
			if (orig && orig->unmap) {
				orig->unmap(a_ctx, g_extSharedDataCB, 0);
			} else {
				a_ctx->Unmap(g_extSharedDataCB, 0);
			}

			g_extSharedDataBuiltGen = gen;
			g_extSharedDataReady = true;
			if (!g_csSharedDataLogged) {
				g_csSharedDataLogged = true;
				if (Config::Get().verboseLog) {
					logger::info("[NativeMask] CS SharedData (b5) exterior override active (size=0x{:X}, cam=({:.0f},{:.1f}), dim=({:.0f}x{:.0f}))",
						neededSize, camData[0], camData[1], bufDim[0], bufDim[1]);
				}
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
			g_outdoorPairValid = false;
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

		[[nodiscard]] std::optional<FeatureData::Layout> ResolveFeatureDataLayout(const std::vector<std::uint8_t>& bytes) noexcept
		{
			if (g_featureProfile == FeatureData::Profile::bypass) {
				return std::nullopt;
			}
			const auto sz = static_cast<std::uint32_t>(bytes.size());
			{
				std::shared_lock lock(g_reflectedFeatureLock);
				if (const auto it = g_reflectedFeatureLayouts.find(sz); it != g_reflectedFeatureLayouts.end()) {
					if (FeatureData::ValidateLayout(it->second, bytes, false)) {
						return it->second;
					}
				}
			}
			if (const auto* staticLayout = FeatureData::Validate(g_featureProfile, bytes)) {
				return *staticLayout;
			}
			// Request one targeted RDEF probe window if a CS/OS build created shaders after startup budget elapsed.
			if (sz >= kCSFeatureDataMinSize && sz <= 65536u && (sz % 16u) == 0u &&
				g_rdefMissingSize.exchange(sz, std::memory_order_relaxed) != sz) {
				g_rdefMissingBudget.store(16u, std::memory_order_relaxed);
			}
			return std::nullopt;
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
					const auto*              orig = OriginalsPtr(a_ctx);
					const HRESULT            hr = (orig && orig->map)
					                                  ? orig->map(a_ctx, g_b6StagingBuf, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)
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
						if (orig && orig->unmap) {
							orig->unmap(a_ctx, g_b6StagingBuf, 0);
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
								if (Config::Get().verboseLog) {
									logger::info("[NativeMask] Observed CS PerShader (b4, size=0x{:X})", desc.ByteWidth);
								}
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
				if (const auto layout = ResolveFeatureDataLayout(local)) {
					const auto llEn = layout->hasLinear ? FeatureData::Read(local, layout->linear + layout->linearEnable) : 0u;
					const auto acesEn = layout->hasLinear ? FeatureData::Read(local, layout->linear + layout->linearAces) : 0u;
					const auto iblEn = layout->hasIBL ? FeatureData::Read(local, layout->iblOffset + layout->iblEnable) : 0u;
					const auto snowEn = layout->snow ? FeatureData::Read(local, layout->snow + layout->snowEnableOff) : 0u;
					const auto wetEn = layout->wetness.Valid() ? FeatureData::Read(local, layout->wetness.offset + layout->wetness.enable) : 0u;
					if (layout->hasLinear) {
						g_csLinearLighting = (llEn != 0u);
						g_csACEScg = (acesEn != 0u);
					}

					RE::TESWorldSpace* world = nullptr;
					if (auto* player = RE::PlayerCharacter::GetSingleton()) {
						if (auto* cell = player->GetParentCell(); cell && !cell->IsInteriorCell()) {
							world = cell->GetRuntimeData().worldSpace;
						}
					}
					const bool modern = (g_featureProfile == FeatureData::Profile::os227 || layout->reflected);
					if (modern && world != g_outdoorFeatureDataWorld) {
						g_outdoorPairValid = false;
						g_outdoorSnowSRVsValid = false;
					}
					g_outdoorFeatureDataCpu = std::move(local);
					g_outdoorFeatureDataCapturedGen = fGen;
					g_outdoorFeatureDataWorld = world;
					g_extFeatureDataReady = false;
					g_extFeatureDataBuiltGen = 0;
					if (!g_outdoorFeatureDataLogged || (g_outdoorFeatureDataLoggedIBL == 0u && iblEn != 0u)) {
						g_outdoorFeatureDataLogged = true;
						g_outdoorFeatureDataLoggedIBL = iblEn;
						if (Config::Get().verboseLog) {
							logger::info("[NativeMask] Captured outdoor CS FeatureData (b6, size=0x{:X}, rdef={}, ibl={}, wet={}, snow={}, ll={}, aces={})",
								g_outdoorFeatureDataCpu.size(), layout->reflected, iblEn, wetEn, snowEn, llEn, acesEn);
						}
					}
				}
			}

			// 2. GPU-copy EnvIBL (t76) & SkyIBL (t77) — tiny 3x1 SH textures, zero stall.
			if (auto* dev = DrawingDevice()) {
				ID3D11ShaderResourceView* iblSRVs[2]{};
				g_outdoorPairValid = false;
				a_ctx->PSGetShaderResources(76, 2, iblSRVs);
				if (iblSRVs[0] && iblSRVs[1]) {
					const bool okEnv = CopySmallTexture2DSRV(dev, a_ctx, iblSRVs[0], g_outdoorEnvIBLTex, g_outdoorEnvIBLSRV);
					const bool okSky = CopySmallTexture2DSRV(dev, a_ctx, iblSRVs[1], g_outdoorSkyIBLTex, g_outdoorSkyIBLSRV);
					g_outdoorPairValid = okEnv && okSky;
					if (okEnv && okSky && !g_outdoorIBLLogged) {
						g_outdoorIBLLogged = true;
						if (Config::Get().verboseLog) {
							logger::info("[NativeMask] Captured outdoor CS IBL textures (t76 EnvIBL + t77 SkyIBL)");
						}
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
			if (g_featureProfile == FeatureData::Profile::os227) g_outdoorSnowSRVsValid = false;
			if (snowSRVs[0] && snowSRVs[6] && (g_featureProfile != FeatureData::Profile::os227 ||
				std::ranges::all_of(snowSRVs, [](const auto* srv) { return srv != nullptr; }))) {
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
					if (Config::Get().verboseLog) {
						logger::info("[NativeMask] Captured outdoor CS SnowCover textures (t38..t44)");
					}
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
			if (g_featureProfile == FeatureData::Profile::bypass) return nullptr;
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
			const bool different = g_extLightFrame.differentWeather;
			const bool rainy = g_extLightFrame.targetRainy;
			if (g_extFeatureDataReady && g_extFeatureDataCB && gen == g_extFeatureDataBuiltGen &&
				g_builtForDifferentWeather == different && g_builtForRainy == rainy) {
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

			const auto layout = ResolveFeatureDataLayout(local);
			if (!layout) {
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

			if (layout->hasLinear) {
				g_csLinearLighting = FeatureData::Read(local, layout->linear + layout->linearEnable) != 0;
				g_csACEScg = FeatureData::Read(local, layout->linear + layout->linearAces) != 0;
			}
			const bool modern = (g_featureProfile == FeatureData::Profile::os227 || layout->reflected);
			const auto srcLayout = g_outdoorFeatureDataCpu.empty() ? std::nullopt : ResolveFeatureDataLayout(g_outdoorFeatureDataCpu);
			const bool worldMatch = modern ? (a_door.worldSpace && a_door.worldSpace == g_outdoorFeatureDataWorld) :
				(!g_outdoorFeatureDataWorld || !a_door.worldSpace || a_door.worldSpace == g_outdoorFeatureDataWorld);
			const auto exterior = MulMatVec(Transpose3(a_door.toSourceRotate), a_door.center - a_door.toSourceTranslate);
			const auto result = FeatureData::BuildWithLayout(*layout, srcLayout ? &*srcLayout : nullptr, modern,
				local, g_outdoorFeatureDataCpu, {
					exterior.x - a_door.center.x, exterior.y - a_door.center.y, a_door.center.z - exterior.z,
					worldMatch, g_outdoorEnvIBLSRV && g_outdoorSkyIBLSRV && (!modern || g_outdoorPairValid),
					g_outdoorSnowSRVsValid && g_outdoorSnowSRVs[0] && g_outdoorSnowSRVs[6],
					modern && different, rainy, g_extLightFrame.rainIntensity });
			if (!result.valid) return nullptr;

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
			const auto*              orig = OriginalsPtr(a_ctx);
			const HRESULT            hr = (orig && orig->map)
			                                  ? orig->map(a_ctx, g_extFeatureDataCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)
			                                  : a_ctx->Map(g_extFeatureDataCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
			if (FAILED(hr) || !mapped.pData) {
				return nullptr;
			}
			std::memcpy(mapped.pData, local.data(), neededSize);
			if (orig && orig->unmap) {
				orig->unmap(a_ctx, g_extFeatureDataCB, 0);
			} else {
				a_ctx->Unmap(g_extFeatureDataCB, 0);
			}

			g_extFeatureDataBuiltGen = gen;
			g_extFeatureDataReady = true;
			g_builtForDifferentWeather = different;
			g_builtForRainy = rainy;
			g_extFeatureHasIBL = result.useIBL;
			g_extFeatureHasSnow = result.useSnow;
			if (result.useWetness) {
				++g_stats.csWetnessSwaps;
			}
			if (!g_csFeatureDataLogged) {
				g_csFeatureDataLogged = true;
				if (Config::Get().verboseLog) {
					const auto fogOn = layout->hasFog ? FeatureData::Read(local, layout->fog + layout->fogEnable) : 0u;
					logger::info("[NativeMask] CS FeatureData (b6) exterior override active (size=0x{:X}, rdef={}, outdoorSnap={}, ibl={}, wet={}, rrOff={}, snow={}, snowZShift={:.1f}, mapOff=({:.4f},{:.4f}))",
						neededSize, layout->reflected, result.outdoor, result.useIBL, result.useWetness, result.disabledRainRefraction,
						result.useSnow, result.snowZ, result.mapX, result.mapY);
					logger::info("[DoorB6] view={} bytes=0x{:X} rdef={} snapshot={} differentWeather={} rainy={} ibl={} wet={} rrOff={} fog={} snow={} linear={} aces={}",
						a_door.weatherView, neededSize, layout->reflected, result.outdoor, different, rainy, result.useIBL,
						result.useWetness, result.disabledRainRefraction, fogOn, result.useSnow, g_csLinearLighting, g_csACEScg);
				}
			}
			return g_extFeatureDataCB;
		}

		struct BoundState
		{
			bool                      anyBound = false;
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
			bool                      swappedVSCB6 = false;
			ID3D11Buffer*             prevVSCB6 = nullptr;
			bool                      swappedPSCB7 = false;
			ID3D11Buffer*             prevPSCB7 = nullptr;
			bool                      swappedVSCB7 = false;
			ID3D11Buffer*             prevVSCB7 = nullptr;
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
			if (g_previewDraw) [[unlikely]] g_previewDraw = {};
			if (g_viewProbe.active) [[unlikely]] g_viewProbe.pass = {};
			if (g_dropDraws) [[unlikely]] g_dropDraws = false;
			if (!g_bound.anyBound) [[likely]] {
				return;
			}
			g_bound.anyBound = false;
			auto* ctx = DrawingContext();
			if (std::exchange(g_bound.cut, false)) {
				if (ctx) {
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
				if (ctx) {
					ctx->PSSetConstantBuffers(4, 1, &g_bound.prevPSCB4);
				}
				if (g_bound.prevPSCB4) {
					g_bound.prevPSCB4->Release();
					g_bound.prevPSCB4 = nullptr;
				}
			}
			if (std::exchange(g_bound.swappedPSCB5, false)) {
				if (ctx) {
					ctx->PSSetConstantBuffers(5, 1, &g_bound.prevPSCB5);
				}
				if (g_bound.prevPSCB5) {
					g_bound.prevPSCB5->Release();
					g_bound.prevPSCB5 = nullptr;
				}
			}
			if (std::exchange(g_bound.swappedVSCB5, false)) {
				if (ctx) {
					ctx->VSSetConstantBuffers(5, 1, &g_bound.prevVSCB5);
				}
				if (g_bound.prevVSCB5) {
					g_bound.prevVSCB5->Release();
					g_bound.prevVSCB5 = nullptr;
				}
			}
			if (std::exchange(g_bound.swappedPSCB6, false)) {
				if (ctx) {
					ctx->PSSetConstantBuffers(6, 1, &g_bound.prevPSCB6);
				}
				if (g_bound.prevPSCB6) {
					g_bound.prevPSCB6->Release();
					g_bound.prevPSCB6 = nullptr;
				}
			}
			if (std::exchange(g_bound.swappedVSCB6, false)) {
				if (ctx) {
					ctx->VSSetConstantBuffers(6, 1, &g_bound.prevVSCB6);
				}
				if (g_bound.prevVSCB6) {
					g_bound.prevVSCB6->Release();
					g_bound.prevVSCB6 = nullptr;
				}
			}
			if (std::exchange(g_bound.swappedPSCB7, false)) {
				if (ctx) {
					ctx->PSSetConstantBuffers(7, 1, &g_bound.prevPSCB7);
				}
				if (g_bound.prevPSCB7) {
					g_bound.prevPSCB7->Release();
					g_bound.prevPSCB7 = nullptr;
				}
			}
			if (std::exchange(g_bound.swappedVSCB7, false)) {
				if (ctx) {
					ctx->VSSetConstantBuffers(7, 1, &g_bound.prevVSCB7);
				}
				if (g_bound.prevVSCB7) {
					g_bound.prevVSCB7->Release();
					g_bound.prevVSCB7 = nullptr;
				}
			}
			if (std::exchange(g_bound.swappedIBLSRVs, false)) {
				if (ctx) {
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
				if (ctx) {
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
			bool                   a_rescuePerShaderSnow,
			bool                   a_wantVSB6 = false,
			bool                   a_clearB7 = false) noexcept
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
				g_bound.anyBound = true;
				++g_stats.csSharedSwaps;
				if (a_wantVSB5) {
					if (g_bound.prevVSCB5) {
						g_bound.prevVSCB5->Release();
						g_bound.prevVSCB5 = nullptr;
					}
					a_ctx->VSGetConstantBuffers(5, 1, &g_bound.prevVSCB5);
					a_ctx->VSSetConstantBuffers(5, 1, &extB5);
					g_bound.swappedVSCB5 = true;
					g_bound.anyBound = true;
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
				g_bound.anyBound = true;
				++g_stats.csFeatureSwaps;
				if (a_wantVSB6) {
					if (g_bound.prevVSCB6) {
						g_bound.prevVSCB6->Release();
						g_bound.prevVSCB6 = nullptr;
					}
					a_ctx->VSGetConstantBuffers(6, 1, &g_bound.prevVSCB6);
					a_ctx->VSSetConstantBuffers(6, 1, &extB6);
					g_bound.swappedVSCB6 = true;
					g_bound.anyBound = true;
				}
			}
			if (a_clearB7) {
				ID3D11Buffer* nullCB = nullptr;
				if (g_bound.prevPSCB7) {
					g_bound.prevPSCB7->Release();
					g_bound.prevPSCB7 = nullptr;
				}
				a_ctx->PSGetConstantBuffers(7, 1, &g_bound.prevPSCB7);
				a_ctx->PSSetConstantBuffers(7, 1, &nullCB);
				g_bound.swappedPSCB7 = true;
				g_bound.anyBound = true;
				if (g_bound.prevVSCB7) {
					g_bound.prevVSCB7->Release();
					g_bound.prevVSCB7 = nullptr;
				}
				a_ctx->VSGetConstantBuffers(7, 1, &g_bound.prevVSCB7);
				a_ctx->VSSetConstantBuffers(7, 1, &nullCB);
				g_bound.swappedVSCB7 = true;
				g_bound.anyBound = true;
			}
			if (g_bound.swappedPSCB6) {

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
					g_bound.anyBound = true;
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
					g_bound.anyBound = true;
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
										const auto*              orig = OriginalsPtr(a_ctx);
										const HRESULT            hr = (orig && orig->map)
										                                  ? orig->map(a_ctx, g_extPerShaderCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)
										                                  : a_ctx->Map(g_extPerShaderCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
										if (SUCCEEDED(hr) && mapped.pData) {
											std::memcpy(mapped.pData, b4Local.data(), neededB4Size);
											if (orig && orig->unmap) {
												orig->unmap(a_ctx, g_extPerShaderCB, 0);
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
											g_bound.anyBound = true;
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
			if (g_bound.anyBound || g_dropDraws) [[unlikely]] {
				UnbindPass();
			}
			if (!g_job.active) {
				return;
			}
			// R77 Layer 3: When PlanMerged already proved the draw has zero visible area (g_job.skip),
			// drop the draw directly via DrawIndexedHook instead of uploading a count=0 CB, binding a GS,
			// swapping CS exterior resources, and executing vertex+geometry shaders for 0 triangles.
			if (g_job.skip) {
				g_dropDraws = true;
				EnsureContextHooks(DrawingContext());
				++g_stats.drawsDropped;
				++g_stats.skipDrawsDropped;
				return;
			}
			auto*       ctx = DrawingContext();
			const bool  hasTri = HasTriangles(a_pass->geometry);
			const auto* curVS = CurrentVertexShader();
			auto* const clipper = hasTri ? GeometryShaderFor(ctx, curVS, a_shaderTypeName) : nullptr;
			const unsigned pieces = g_job.window.count;
			bool uploaded = false;
			if (clipper) {
				// R79: Consecutive merged/host draws within a frame frequently share identical doorway clip
				// uniforms; skip redundant Map(WRITE_DISCARD) + memcpy(416) + Unmap() uploads when unchanged.
				const bool sameUniforms =
					g_shaders.lastUniformsValid && g_shaders.apertureBuffer != nullptr &&
					g_shaders.lastUniforms.count == pieces &&
					(pieces == 0 ||
					 std::memcmp(g_shaders.lastUniforms.regions.data(), g_job.window.regions.data(),
						 sizeof(DoorClip::Region) * pieces) == 0);
				if (sameUniforms) {
					uploaded = true;
				} else if (DoorClip::Upload(ctx, g_job.window, g_shaders.apertureBuffer)) {
					g_shaders.lastUniforms.count = pieces;
					if (pieces > 0) {
						std::memcpy(g_shaders.lastUniforms.regions.data(), g_job.window.regions.data(),
							sizeof(DoorClip::Region) * pieces);
					}
					g_shaders.lastUniformsValid = true;
					uploaded = true;
				} else {
					g_shaders.lastUniformsValid = false;
				}
			}
			if (!clipper || !uploaded) {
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
				EnsureContextHooks(ctx);
				return;
			}
			ctx->GSGetShader(&g_bound.prevGS, nullptr, nullptr);
			ctx->GSGetConstantBuffers(0, 1, &g_bound.prevCB);
			ctx->GSSetShader(clipper, nullptr, 0);
			ctx->GSSetConstantBuffers(0, 1, g_shaders.apertureBuffer.GetAddressOf());
			g_bound.cut = true;
			g_bound.anyBound = true;
			++g_stats.drawsCut;
			g_stats.piecesDrawn += pieces;
			g_health.cut.store(g_health.cut.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
			MaybeEvaluateClipHealth();
		}

		SkyPass::Pipeline g_skyBackdrop;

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
			const auto compile = [&](const char* name, const char* profile, auto create, auto& shader) {
				Microsoft::WRL::ComPtr<ID3DBlob> code, messages;
				const HRESULT status = procs.compile(kSrc, sizeof(kSrc) - 1, "ThresholdSky.hlsl", nullptr,
					nullptr, name, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.GetAddressOf(), messages.GetAddressOf());
				if (FAILED(status) || !code) {
					logger::warn("[NativeMask] SkyBackdrop {} compile failed: {}", name,
						messages ? static_cast<const char*>(messages->GetBufferPointer()) : "?");
					return false;
				}
				return SUCCEEDED((a_dev->*create)(code->GetBufferPointer(), code->GetBufferSize(),
					nullptr, shader.GetAddressOf()));
			};
			const auto pixel = &ID3D11Device::CreatePixelShader;
			const bool ok = compile("VS", "vs_5_0", &ID3D11Device::CreateVertexShader, g_skyBackdrop.vertex) &&
				compile("PS", "ps_5_0", pixel, g_skyBackdrop.background) &&
				compile("PSAtmo", "ps_5_0", pixel, g_skyBackdrop.atmosphere) &&
				g_skyBackdrop.Allocate(a_dev, sizeof(SkyBackdropCB));
			g_skyBackdrop.ready = ok;
			logger::info("[NativeMask] Doorway sky/atmosphere pipeline {}", ok ? "ready" : "failed");
			return ok;
		}

		bool DrawDoorwayAtmospherePass(
			const DoorwayMaskSpec& a_door,
			RE::RENDER_TARGET      a_preFogSrcRT,
			RE::RENDER_TARGET      a_dstRT) noexcept
		{
			if (!a_door.isExterior || !g_extLightFrame.valid ||
			    !g_lastMainCamDoorVisible.load(std::memory_order_relaxed)) {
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
			const auto* mainDSPtr = MainDepthStencilData(data);
			if (!mainDSPtr) {
				return false;
			}
			const auto& mainDS = *mainDSPtr;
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
			const bool useAtmo = (preFogSRV != nullptr && preFogTex != nullptr && g_skyBackdrop.atmosphere != nullptr);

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
			const auto*              orig = OriginalsPtr(ctx);
			const HRESULT            mapHr = (orig && orig->map)
			                                     ? orig->map(ctx, g_skyBackdrop.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)
			                                     : ctx->Map(g_skyBackdrop.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
			if (FAILED(mapHr) || !mapped.pData) {
				return false;
			}
			std::memcpy(mapped.pData, &cb, sizeof(cb));
			if (orig && orig->unmap) {
				orig->unmap(ctx, g_skyBackdrop.cb.Get(), 0);
			} else {
				ctx->Unmap(g_skyBackdrop.cb.Get(), 0);
			}

			SkyPass::Bindings restore(ctx);
			restore.Target(rtv, depthSRV, useAtmo ? preFogSRV : nullptr);
			g_skyBackdrop.Apply(ctx, vp, useAtmo);

			// Call original Draw directly so our own g_dropDraws hook cannot ever suppress this pass.
			if (orig && orig->draw) {
				orig->draw(ctx, 6, 0);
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
				if (Config::Get().verboseLog) {
					logger::info("[NativeMask] Doorway atmosphere pass active (useAtmo={}, reverseZ={}, farDepth={:.1f}, dsFmt={}, srcRT={}, dstRT={}, vp=({:.0f}x{:.0f}), cam=({:.1f}..{:.0f}))",
						useAtmo, reverseZ, farDepth, static_cast<int>(dsDesc.Format),
						static_cast<int>(a_preFogSrcRT), static_cast<int>(a_dstRT),
						vp.Width, vp.Height, camNear, camFar);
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
				const auto* mainDS = MainDepthStencilData(data);
				auto* mainDepth = mainDS ? reinterpret_cast<ID3D11Texture2D*>(mainDS->texture) : nullptr;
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

				if (g_inMenuThisFrame || !g_ready || !g_hasActiveDoor.load(std::memory_order_acquire) ||
				    !Config::Get().doorwaySkyBackdrop) {
					return;
				}
				std::optional<DoorwayMaskSpec> doorStorage;
				std::uint64_t                  doorGen = 0;
				const DoorwayMaskSpec*         door = ActiveRenderDoor(doorStorage, doorGen);
				if (door && door->isExterior && a_srcRT != a_dstRT) {
					if (DrawDoorwayAtmospherePass(*door, a_srcRT, a_dstRT)) {
						g_atmosphereCompositedThisFrame = true;
					}
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		// ---- Universal doorway-clipped native precipitation (SE 1.5.97) ----
		// Creates and ticks a private BSGeometry using SkyrimSE's native Precip_CreateGeom (ID 18106) and
		// Precip_TickGeom (ID 18107), attached to the sky/weather camera-centered PrecipRootNode (ID 517010)
		// without touching sky->currentWeather or sky->precip. ParticleSetupHook clips every particle quad
		// against the 5 doorway planes via DoorClip so rain/snow renders outside the doorway and never leaks
		// inside the room (works across Vanilla, ENB, CS 1.x, OS 2.27, DIAL and non-DIAL setups).
		struct DoorPrecipState
		{
			RE::NiPointer<RE::BSGeometry>      geom;
			RE::BGSShaderParticleGeometryData* data = nullptr;
			RE::NiNode*                        attachedRoot = nullptr;
			RE::FormID                         loggedWeather = 0;
			bool                               prologuesVerified = false;
			bool                               available = false;
		} g_doorPrecip;

		[[nodiscard]] RE::NiNode* GetNativePrecipRootNode() noexcept
		{
			if (!REL::Module::IsSE()) return nullptr;
			static REL::Relocation<RE::NiPointer<RE::NiNode>*> s_root{ REL::ID(517010) };
			return s_root.address() ? s_root->get() : nullptr;
		}

		[[nodiscard]] bool VerifyNativePrecipProcs() noexcept
		{
			if (g_doorPrecip.prologuesVerified) return g_doorPrecip.available;
			g_doorPrecip.prologuesVerified = true;
			if (!REL::Module::IsSE()) {
				g_doorPrecip.available = false;
				return false;
			}
			const auto createAddr = REL::ID(18106).address();
			const auto tickAddr = REL::ID(18107).address();
			const auto* cBytes = reinterpret_cast<const std::uint8_t*>(createAddr);
			const auto* tBytes = reinterpret_cast<const std::uint8_t*>(tickAddr);
			const bool ok = cBytes && tBytes &&
				cBytes[0] == 0x48 && cBytes[1] == 0x8B && cBytes[2] == 0xC4 &&
				tBytes[0] == 0x48 && tBytes[1] == 0x85 && tBytes[2] == 0xC9;
			g_doorPrecip.available = ok;
			if (!ok) {
				logger::warn("[DoorPrecip] Native precipitation prologue verification failed; doorway rain/snow disabled");
			}
			return ok;
		}

		void CleanupDoorwayPrecipitation() noexcept
		{
			if (!g_doorPrecip.geom) {
				g_doorPrecip.data = nullptr;
				g_doorPrecip.attachedRoot = nullptr;
				g_doorPrecip.loggedWeather = 0;
				return;
			}
			if (auto* parent = g_doorPrecip.geom->parent) {
				if (parent == g_doorPrecip.attachedRoot || parent == GetNativePrecipRootNode()) {
					parent->DetachChild(g_doorPrecip.geom.get());
				}
			}
			g_doorPrecip.geom.reset();
			g_doorPrecip.data = nullptr;
			g_doorPrecip.attachedRoot = nullptr;
			g_doorPrecip.loggedWeather = 0;
		}

		void UpdateDoorwayPrecipitation(const std::optional<DoorwayMaskSpec>& a_door, bool a_menuOpen) noexcept
		{
			if (!g_ready || !a_door || !a_door->isExterior || !g_inInteriorThisFrame ||
				!g_extLightFrame.valid || !Config::Get().nativeClipMask ||
				g_health.autoDisabled.load(std::memory_order_relaxed)) {
				CleanupDoorwayPrecipitation();
				return;
			}
			if (a_menuOpen) {
				if (g_doorPrecip.geom) g_doorPrecip.geom->SetAppCulled(true);
				return;
			}
			auto* targetWeather = g_extLightFrame.targetWeather;
			auto* precipData = targetWeather ? targetWeather->precipitationData : nullptr;
			if (!precipData ||
				precipData->data.size() < static_cast<std::uint32_t>(RE::BGSShaderParticleGeometryData::DataID::kTotal)) {
				CleanupDoorwayPrecipitation();
				return;
			}
			// If native sky precipitation is already actively unculled indoors (rare custom mod), avoid duplicating it.
			if (auto* sky = RE::Sky::GetSingleton();
				sky && sky->precip && sky->precip->currentPrecip &&
				!sky->precip->currentPrecip->GetAppCulled()) {
				CleanupDoorwayPrecipitation();
				return;
			}
			if (!VerifyNativePrecipProcs()) {
				return;
			}
			auto* root = GetNativePrecipRootNode();
			auto* cam = RE::Main::WorldRootCamera();
			if (!root || !cam) {
				CleanupDoorwayPrecipitation();
				return;
			}

			using DataID = RE::BGSShaderParticleGeometryData::DataID;
			const float rawBox = static_cast<float>(precipData->data[static_cast<std::size_t>(DataID::kBoxSize)].i);
			const float boxSize = std::clamp(rawBox > 1.0f ? rawBox : 2000.0f, 200.0f, 16000.0f);
			float density = precipData->data[static_cast<std::size_t>(DataID::kParticleDensity)].f;
			if (!std::isfinite(density) || std::fabs(density) <= 1e-5f) {
				density = 1.0f;
			}
			density = std::clamp(density, 0.05f, 10.0f);
			const float windSpeedScaled = (static_cast<float>(targetWeather->data.windSpeed) / 255.0f) * 500.0f;
			const auto* sky = RE::Sky::GetSingleton();
			float extWindAngle = sky ? sky->windAngle : 0.0f;
			if (!std::isfinite(extWindAngle)) extWindAngle = 0.0f;
			// Rotate exterior wind direction into host space using the doorway rotation yaw.
			const float yawShift = std::atan2(a_door->toSourceRotate.entry[1][0], a_door->toSourceRotate.entry[0][0]);
			const float windAngle = extWindAngle + (std::isfinite(yawShift) ? yawShift : 0.0f);

			if (!g_doorPrecip.geom || g_doorPrecip.data != precipData || g_doorPrecip.geom->parent != root) {
				CleanupDoorwayPrecipitation();
				using CreateFn = void (*)(RE::BGSShaderParticleGeometryData*, float, float, RE::NiPointer<RE::BSGeometry>*);
				static REL::Relocation<CreateFn> createGeom{ REL::ID(18106) };
				createGeom(precipData, windSpeedScaled, windAngle, &g_doorPrecip.geom);
				if (!g_doorPrecip.geom) {
					return;
				}
				root->AttachChild(g_doorPrecip.geom.get(), true);
				g_doorPrecip.data = precipData;
				g_doorPrecip.attachedRoot = root;
			}

			g_doorPrecip.geom->SetAppCulled(false);
			float dt = RE::Main::QFrameAnimTime();
			if (!std::isfinite(dt) || dt < 0.0f) dt = 0.0f;
			if (dt > 0.1f) dt = 0.1f;

			using TickFn = void (*)(RE::BSGeometry*, RE::NiCamera*, float, float, float, float, float);
			static REL::Relocation<TickFn> tickGeom{ REL::ID(18107) };
			tickGeom(g_doorPrecip.geom.get(), cam, dt, boxSize, density, windSpeedScaled, windAngle);

			// Neutralize stale/zero indoor precipitation occlusion texture (TexPrecipitationOcclusionTexture):
			// Particle.hlsl evaluates (-z + tex.x - underwater < 0 => discard). Setting row2 = (0,0,0,-2) gives
			// z = -2.0 so -z + tex.x - underwater >= 1.0 > 0 across Vanilla, CS, OS and ENB.
			if (auto* prop = g_doorPrecip.geom->GetGeometryRuntimeData().properties[1].get()) {
				if (auto* pProp = netimmerse_cast<RE::BSParticleShaderProperty*>(prop)) {
					if (auto* baseEm = pProp->particleEmitter;
						baseEm && (baseEm->emitterType.get() == RE::BSParticleShaderEmitter::EMITTER_TYPE::kRain ||
						           baseEm->emitterType.get() == RE::BSParticleShaderEmitter::EMITTER_TYPE::kSnow)) {
						auto* cube = static_cast<RE::BSParticleShaderCubeEmitter*>(baseEm);
						std::memset(&cube->occlusionProjection, 0, sizeof(cube->occlusionProjection));
						cube->occlusionProjection.m[2][3] = -2.0f;
						cube->occlusionProjection.m[3][3] = 1.0f;
					}
				}
			}

			if (g_doorPrecip.loggedWeather != targetWeather->GetFormID()) {
				g_doorPrecip.loggedWeather = targetWeather->GetFormID();
				if (Config::Get().verboseLog) {
					const auto pType = precipData->data[static_cast<std::size_t>(DataID::kParticleType)].i;
					logger::info("[DoorPrecip] active weather={:08X} precip={:08X} type={} box={:.0f} density={:.2f} wind={:.1f}",
						targetWeather->GetFormID(), precipData->GetFormID(), pType == 0u ? "rain" : "snow",
						boxSize, density, windSpeedScaled);
				}
			}
		}

		struct ParticleSetupHook
		{
			static void Thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
			{
				UnbindPass();
				g_job.active = false;
				g_job.skip = false;
				g_job.window.count = 0;

				const bool isDoorPrecip = g_doorPrecip.geom && a_pass && a_pass->geometry == g_doorPrecip.geom.get();
				if (!isDoorPrecip) {
					func(a_shader, a_pass, a_flags);
					return;
				}

				std::optional<DoorwayMaskSpec> doorStorage;
				std::uint64_t                  doorGen = 0;
				const DoorwayMaskSpec*         door = g_ready ? ActiveRenderDoor(doorStorage, doorGen) : nullptr;
				const bool canClip = door && door->isExterior && g_inInteriorThisFrame &&
					g_extLightFrame.valid && InWorldPass() &&
					Config::g_fast.nativeClipMask.load(std::memory_order_relaxed) &&
					!g_health.autoDisabled.load(std::memory_order_relaxed) &&
					g_lastMainCamDoorVisible.load(std::memory_order_relaxed);
				if (!canClip) {
					func(a_shader, a_pass, a_flags);
					g_dropDraws = true;
					EnsureContextHooks(DrawingContext());
					return;
				}

				if (EnsureFramePlanes(*door, doorGen) && g_framePlanes.clipValid) {
					SetPieceFromCached(g_job.window.regions[0], -1);
					g_job.window.count = 1;
					g_job.active = true;
				}

				{
					const ScopedExteriorLightingSwap extLightSwap(a_pass,
						Config::g_fast.exteriorLightingSwap.load(std::memory_order_relaxed));
					func(a_shader, a_pass, a_flags);
				}

				auto* ctx = DrawingContext();
				if (!g_job.active || !ctx) {
					g_dropDraws = true;
					EnsureContextHooks(ctx);
					return;
				}

				// ENB / third-party shader safety: never clobber an external GS already bound on the particle pass.
				ID3D11GeometryShader* existingGS = nullptr;
				ctx->GSGetShader(&existingGS, nullptr, nullptr);
				if (existingGS) {
					existingGS->Release();
					g_dropDraws = true;
					EnsureContextHooks(ctx);
					return;
				}

				BindPass(a_pass, "Particle");
				if (!g_bound.cut || g_dropDraws) {
					g_dropDraws = true;
					EnsureContextHooks(ctx);
					return;
				}

				++g_stats.precipDraws;
				if (g_csLoaded && Config::g_fast.exteriorLightingSwap.load(std::memory_order_relaxed)) {
					// Particle.hlsl reads SharedData (VS/PS b5), FeatureData (VS/PS b6, with RainRefraction=0),
					// IBL (t76/t77), and RainDrawData (b7, cleared so stale outdoor RainTestDepth never discards).
					BindExtCSPass(ctx, *door, true, true, false, false, true, true);
				}
			}
			static inline REL::Relocation<decltype(Thunk)> func;
		};

		struct RenderWorldHook
		{
			static void Thunk(bool a_menuOpen)
			{
				// All pre-world culling work must finish before this point.
				InteriorActors::previewCull.End();
				// Select before the viewport budget and enclose both inner checkpoints.
				const MotionProbe::View observe(std::chrono::steady_clock::now(), &RemoteCellLite::PrepareWorldMotion);
				if (g_resetOutdoorCSResources.exchange(false, std::memory_order_acq_rel)) {
					CleanupDoorwayPrecipitation();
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
				g_omCache.dirty = true;
				g_framePlanes.valid = false;
				g_shaders.lastUniformsValid = false;
				g_inMenuThisFrame = a_menuOpen;
				g_capturedOutdoorCSThisFrame = false;
				g_atmosphereCompositedThisFrame = false;
				g_csSharedDataCheckedThisFrame = false;
				g_csFeatureDataCheckedThisFrame = false;
				g_csPerShaderCheckedThisFrame = false;
				g_b6StagingPolledThisFrame = false;
				const RE::NiAVObject* player3D0 = nullptr;
				const RE::NiAVObject* player3D1 = nullptr;
				if (auto* player = RE::PlayerCharacter::GetSingleton()) {
					auto* cell = player->GetParentCell();
					g_inInteriorThisFrame = cell && cell->IsInteriorCell();
					player3D0 = player->Get3D(false);
					player3D1 = player->Get3D(true);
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
				FrameClip::Alternative frame{};
				std::uint64_t          doorGen = 0;
				{
					std::scoped_lock lock(g_stateLock);
					door = g_door;
					frame = g_frameProbe;
					doorGen = g_doorGen.load(std::memory_order_relaxed);
				}
				if (door && door->isExterior) {
					RefreshMergedExteriorFrame(*door);
				} else {
					g_extLightFrame.valid = false;
					g_extLightFrame.targetWeather = nullptr;
					g_extLightFrame.targetRainy = false;
					g_extLightFrame.rainIntensity = 0.0f;
				}
				UpdateDoorwayPrecipitation(door, a_menuOpen);

				struct RenderFrameScope
				{
					RenderFrameScope(const std::optional<DoorwayMaskSpec>& a_door, std::uint64_t a_gen,
						const RE::NiAVObject* a_p0, const RE::NiAVObject* a_p1) noexcept
					{
						g_inRenderWorld = true;
						g_renderFrameHasDoor = a_door.has_value();
						if (a_door) {
							g_renderFrameDoor = *a_door;
						}
						g_renderFrameDoorGen = a_gen;
						g_renderPlayer3D[0] = a_p0;
						g_renderPlayer3D[1] = a_p1;
					}
					~RenderFrameScope() noexcept
					{
						g_inRenderWorld = false;
						g_renderFrameHasDoor = false;
						g_renderFrameDoor = {};
						g_renderFrameDoorGen = 0;
						g_renderPlayer3D[0] = nullptr;
						g_renderPlayer3D[1] = nullptr;
						g_omCache.dirty = true;
					}
				} frameScope(door, doorGen, player3D0, player3D1);

				const auto worldKey = InteriorActors::frames.BeginWorld();
				const bool traceView = !a_menuOpen && !g_viewProbe.active;
				if (traceView) g_viewProbe.Begin(frame, door ? door->weatherView : 0);
				func(a_menuOpen);
				if (traceView) g_viewProbe.Finish();
				InteriorActors::frames.EndWorld(worldKey);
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
				g_job.window.count = 0;

				std::optional<DoorwayMaskSpec> doorStorage;
				std::uint64_t                  doorGen = 0;
				const DoorwayMaskSpec*         door = (g_ready && a_pass && a_pass->geometry)
				                                          ? ActiveRenderDoor(doorStorage, doorGen)
				                                          : nullptr;

				// R79 Fast-exit when no doorway is open: zero mutex locks, zero 240B copies, zero COM queries.
				if (!door) [[likely]] {
					if (g_probeViewportBudget && !g_hasWorldViewportThisFrame && a_pass && a_pass->geometry) [[unlikely]] {
						--g_probeViewportBudget;
						if (CurrentDepthStencil() == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN) ObserveMainViewport();
					}
					const bool distant = a_pass && GateDistance::Contains(a_pass->geometry);
					{
						const ScopedLightSanitizer lightSanitizer(a_pass, kShaderDirNames[Shader]);
						func(a_shader, a_pass, a_flags);
					}
					if (distant && !g_bound.cut && !g_dropDraws) [[unlikely]] {
						g_dropDraws = true;
						EnsureContextHooks(DrawingContext());
					}
					if (a_pass && a_pass->geometry && GatePreview::trace.Active() && InteriorActors::frames.Post()) [[unlikely]] {
						using namespace GatePreview;
						const auto sample = trace.Find(reinterpret_cast<std::uintptr_t>(a_pass->geometry));
						if (sample) {
							std::uint32_t flags = Setup;
							if (InWorldPass()) {
								flags |= Main;
								if (g_dropDraws) flags |= Dropped;
								else g_previewDraw = sample;
							}
							trace.Mark(sample, flags);
							InteriorActors::frames.Mark(sample, flags);
						}
					}
					if constexpr (Shader == 0) {
						if (!g_capturedOutdoorCSThisFrame && g_ready && g_csLoaded && !g_inMenuThisFrame &&
						    !g_inInteriorThisFrame && InWorldPass() && IsMainTargetBoundOnContext(true)) [[unlikely]] {
							g_capturedOutdoorCSThisFrame = true;
							CaptureOutdoorCSResources(DrawingContext());
						}
					}
					return;
				}

				const bool inWorld = door->mergedRoot != nullptr && InWorldPass();
				if (inWorld && !g_hasWorldViewportThisFrame && IsMainTargetBoundOnContext(true)) [[unlikely]] {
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
				if (g_probeViewportBudget && !g_hasWorldViewportThisFrame) [[unlikely]] {
					--g_probeViewportBudget;
					if (CurrentDepthStencil() == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN) ObserveMainViewport();
				}

				const bool hasMask = inWorld && Config::g_fast.nativeClipMask.load(std::memory_order_relaxed) &&
				                     !g_health.autoDisabled.load(std::memory_order_relaxed);
				const bool distant = GateDistance::Contains(a_pass->geometry);
				const bool needGeoClass = hasMask || ((Shader == 0 || Shader == 2) && inWorld && door->isExterior &&
				                                      Config::g_fast.exteriorLightingSwap.load(std::memory_order_relaxed) &&
				                                      g_extLightFrame.valid);
				const GeoClass geoClass = needGeoClass ? ClassifyGeometry(a_pass->geometry, door->mergedRoot) : GeoClass{};
				if (hasMask) {
					PlanMerged(a_pass, *door, doorGen, geoClass, distant);
				}

				const ScopedLightSanitizer lightSanitizer(a_pass, kShaderDirNames[Shader]);
				const bool wantExtLightSwap = !g_job.skip && (Shader == 0 || Shader == 2) && inWorld && door->isExterior &&
				                              Config::g_fast.exteriorLightingSwap.load(std::memory_order_relaxed) &&
				                              g_extLightFrame.valid && geoClass.isMerged;
				{
					const ScopedExteriorLightingSwap extLightSwap(a_pass, wantExtLightSwap);
					func(a_shader, a_pass, a_flags);
				}

				if (g_job.active) {
					BindPass(a_pass, kShaderDirNames[Shader]);
					if (g_viewProbe.active) [[unlikely]] {
						g_viewProbe.pass.Bound(g_viewProbe.total, g_job.skip, g_bound.cut && !g_dropDraws);
					}
				}
				if (distant && !g_bound.cut && !g_dropDraws) [[unlikely]] {
					g_dropDraws = true;
					EnsureContextHooks(DrawingContext());
				}
				if (GatePreview::trace.Active()) [[unlikely]] {
					using namespace GatePreview;
					const auto sample = trace.Find(reinterpret_cast<std::uintptr_t>(a_pass->geometry));
					if (sample) {
						std::uint32_t flags = Setup;
						if (inWorld || (InteriorActors::frames.Post() && InWorldPass())) {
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
						InteriorActors::frames.Mark(sample, flags);
					}
				}
				if constexpr (Shader == 0) {
					if (!g_capturedOutdoorCSThisFrame && g_csLoaded && !g_inMenuThisFrame && !g_inInteriorThisFrame &&
					    InWorldPass() && IsMainTargetBoundOnContext(true)) [[unlikely]] {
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

		// M4e: Lightweight CS exterior cbuffer/texture swap hooks for BSSkyShader (0), BSGrassShader (1),
		// and BSWaterShader (2) so skybox/clouds/procedural sun, exterior grass, and exterior water all
		// receive true outdoor SharedData (b5), FeatureData (b6), IBL (t76/t77), and SnowCover (t38..t44).
		template <int Kind>
		struct ExtShaderSetupHook
		{
			static void Thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
			{
				UnbindPass();
				if (!g_ready || !a_pass || !g_extLightFrame.valid ||
				    !Config::g_fast.exteriorLightingSwap.load(std::memory_order_relaxed)) [[likely]] {
					func(a_shader, a_pass, a_flags);
					return;
				}
				std::optional<DoorwayMaskSpec> doorStorage;
				std::uint64_t                  doorGen = 0;
				const DoorwayMaskSpec*         door = ActiveRenderDoor(doorStorage, doorGen);
				const bool inWorld = door && door->isExterior && door->mergedRoot && InWorldPass();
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

		// Setup and restore are a pair. Store the old restore callback in the
		// specialization for that exact setup, including the three exterior passes.
		template <class Setup, bool clip>
		struct ShaderPair
		{
			using Callback = decltype(&Setup::Thunk);
			static inline REL::Relocation<Callback> finish;

			static void End(RE::BSShader* shader, RE::BSRenderPass* pass, std::uint32_t flags)
			{
				finish(shader, pass, flags);
				UnbindPass();
				if constexpr (clip) g_job.active = false;
			}

			static void Bind(REL::VariantID id)
			{
				constexpr std::size_t beginSlot = 6;
				REL::Relocation<std::uintptr_t> methods(id);
				Setup::func = methods.write_vfunc(beginSlot, &Setup::Thunk);
				finish = methods.write_vfunc(beginSlot + 1, &End);
			}
		};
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
		ShaderPair<SetupGeometryHook<0>, true>::Bind(RE::VTABLE_BSLightingShader[0]);
		ShaderPair<SetupGeometryHook<1>, true>::Bind(RE::VTABLE_BSUtilityShader[0]);
		ShaderPair<SetupGeometryHook<2>, true>::Bind(RE::VTABLE_BSEffectShader[0]);
		ShaderPair<ExtShaderSetupHook<0>, false>::Bind(RE::VTABLE_BSSkyShader[0]);
		ShaderPair<ExtShaderSetupHook<1>, false>::Bind(RE::VTABLE_BSGrassShader[0]);
		ShaderPair<ExtShaderSetupHook<2>, false>::Bind(RE::VTABLE_BSWaterShader[0]);
		ShaderPair<ParticleSetupHook, true>::Bind(RE::VTABLE_BSParticleShader[0]);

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

	bool InteriorMaskActive(const RE::NiAVObject* root) noexcept
	{
		if (!root || !g_ready || !g_renderWorldHooked || g_health.autoDisabled.load(std::memory_order_acquire)) return false;
		std::scoped_lock lock(g_stateLock);
		return g_door && !g_door->isExterior && g_door->mergedRoot == root;
	}

	bool InteriorActorInDoor(const RE::NiAVObject* root, const RE::NiCamera* camera,
		const RE::NiBound& bound) noexcept
	{
		if (!root || !camera || camera != RE::Main::WorldRootCamera()) return false;
		DoorwayMaskSpec door{};
		{
			std::scoped_lock guard(g_stateLock);
			if (!g_ready || !g_renderWorldHooked || !g_door || g_door->isExterior ||
			    g_door->mergedRoot != root || g_health.autoDisabled.load(std::memory_order_acquire)) return false;
			door = *g_door;
		}
		const auto eye = camera->world.translate;
		if (!std::isfinite(eye.x) || !std::isfinite(eye.y) || !std::isfinite(eye.z) ||
		    !(door.halfWidth > 0) || !(door.halfHeight > 0)) return false;
		WorldPlane planes[kPlanesPerPiece]{};
		static_assert(kPlanesPerPiece == 5);
		if (!BuildDoorwayPlanes(door, eye, planes)) return false;
		std::array<InteriorActors::Limit, 5> limits{};
		for (unsigned i = 0; i < limits.size(); ++i) {
			const auto& p = planes[i].plane;
			const auto& center = bound.center;
			limits[i] = { p.n[0] * p.n[0] + p.n[1] * p.n[1] + p.n[2] * p.n[2],
				p.n[0] * center.x + p.n[1] * center.y + p.n[2] * center.z + p.d };
		}
		return InteriorActors::ApertureOverlap(limits, bound.radius);
	}

	std::uint64_t DoorGeneration() noexcept
	{
		return g_doorGen.load(std::memory_order_acquire);
	}

	std::uint32_t MainCullSeq() noexcept
	{
		return g_mainCullSeq.load(std::memory_order_acquire);
	}

	CullFrame BeginCullFrame(const RE::NiAVObject* root, const RE::BSCullingProcess* process) noexcept
	{
		CullFrame out{};
		if (!root || !process || !process->camera || process->camera != RE::Main::WorldRootCamera()) {
			return out;
		}
		if (!g_ready || !g_renderWorldHooked || !Config::Get().nativeClipMask ||
		    g_health.autoDisabled.load(std::memory_order_acquire)) {
			return out;
		}
		DoorwayMaskSpec door{};
		{
			std::scoped_lock guard(g_stateLock);
			if (!g_door || g_door->mergedRoot != root) {
				return out;
			}
			door = *g_door;
		}
		out.mergedRoot = door.mergedRoot;
		out.distantRoot = door.distantRoot;
		out.active = true;

		const auto* cam = process->camera;
		const auto& cr = cam->world.rotate;
		RE::NiPoint3 cf{ cr.entry[0][0], cr.entry[1][0], cr.entry[2][0] };
		const float  cfSq = cf.SqrLength();
		if (cfSq <= 1e-4f || !std::isfinite(cfSq)) {
			return out;
		}
		cf.Unitize();

		const DoorwayCull::Vec3 eye{ cam->world.translate.x, cam->world.translate.y, cam->world.translate.z };
		const DoorwayCull::Vec3 fwd{ cf.x, cf.y, cf.z };
		const DoorwayCull::Aperture ap{
			{ door.center.x, door.center.y, door.center.z },
			{ door.inward.x, door.inward.y, door.inward.z },
			{ door.right.x, door.right.y, door.right.z },
			{ door.up.x, door.up.y, door.up.z },
			door.halfWidth,
			door.halfHeight
		};
		if (!ap.Valid()) {
			return out;
		}

		std::array<DoorwayCull::RawNiPlane, 6> raw{};
		for (int i = 0; i < 6; ++i) {
			const auto& np = process->planes.cullingPlanes[i];
			raw[i] = { np.normal.x, np.normal.y, np.normal.z, np.constant };
		}
		// Always read all 6 world-space frustum planes (0x3F) rather than process->planes.activePlanes,
		// because NetImmerse dynamically clears activePlanes bits when parent bounding spheres pass
		// individual planes during scene-graph recursion.
		const auto& fr = cam->GetRuntimeData2().viewFrustum;
		const auto  frustum = DoorwayCull::CameraFrustum::BuildAndVerify(
			raw, 0x3Fu, eye, fwd, fr.fNear, fr.fFar, fr.bOrtho);

		out.doorVisible = DoorwayCull::ApertureInCameraFrustum(frustum, ap, eye);
		g_lastMainCamDoorVisible.store(out.doorVisible, std::memory_order_relaxed);
		if (out.doorVisible) {
			out.subFrustumValid = DoorwayCull::BuildConservativeDoorwayPlanes(ap, eye, out.planes);
		}
		PublishMainCull(out);

		if (Config::Get().verboseLog) {
			const auto curGen = g_doorGen.load(std::memory_order_relaxed);
			auto       prevGen = g_cullInitLoggedGen.load(std::memory_order_relaxed);
			if (prevGen != curGen && g_cullInitLoggedGen.compare_exchange_strong(prevGen, curGen, std::memory_order_relaxed)) {
				const double eyeDist = DoorwayCull::Dot(eye - ap.center, ap.inward);
				logger::info(
					"[NativeMask] cullInit gen={} verified={} rawActive=0x{:X} keptMask=0x{:X} eyeDist={:.1f} doorVis={} subValid={} near={:.1f} far={:.0f} ortho={}",
					curGen, frustum.verified, process->planes.activePlanes.underlying(), frustum.activeMask,
					eyeDist, out.doorVisible, out.subFrustumValid, fr.fNear, fr.fFar, fr.bOrtho);
				if (!frustum.verified) {
					logger::info(
						"[NativeMask] cullInit rawPlanes p0=({:.3f},{:.3f},{:.3f},{:.1f}) p2=({:.3f},{:.3f},{:.3f},{:.1f}) eye=({:.1f},{:.1f},{:.1f}) fwd=({:.3f},{:.3f},{:.3f})",
						raw[0].nx, raw[0].ny, raw[0].nz, raw[0].constant,
						raw[2].nx, raw[2].ny, raw[2].nz, raw[2].constant,
						eye.x, eye.y, eye.z, fwd.x, fwd.y, fwd.z);
				}
			}
		}
		return out;
	}

	CullFrame LastMainCull(const RE::NiAVObject* root) noexcept
	{
		CullFrame out{};
		if (!root) {
			return out;
		}
		const auto s1 = g_mainCullSeq.load(std::memory_order_acquire);
		if ((s1 & 1u) != 0u) {
			return out;
		}
		const CullFrame snap = g_lastMainCull;
		std::atomic_thread_fence(std::memory_order_acquire);
		if (g_mainCullSeq.load(std::memory_order_relaxed) != s1) {
			return out;
		}
		if (!snap.active || snap.mergedRoot != root) {
			return out;
		}
		return snap;
	}

	void RecordEarlyCull(bool wholeDoorway) noexcept
	{
		if (Config::g_fast.verboseLog.load(std::memory_order_relaxed)) {
			if (wholeDoorway) {
				g_earlyCulledDoor.fetch_add(1, std::memory_order_relaxed);
			} else {
				g_earlyCulledNodes.fetch_add(1, std::memory_order_relaxed);
			}
		}
		if (Config::g_fast.autoFallbackClipMask.load(std::memory_order_relaxed)) {
			g_health.leftOut.fetch_add(1, std::memory_order_relaxed);
		}
	}

	void SetDoor(const DoorwayMaskSpec& a_spec, const FrameClip::Alternative& probe)
	{
		{
			std::scoped_lock lock(g_stateLock);
			g_door = a_spec;
			g_frameProbe = probe;
			GateDistance::SetMask(a_spec.mergedRoot, g_door->distantRoot, g_door->distantPoint, g_door->distantNormal);
			g_hasActiveDoor.store(true, std::memory_order_release);
			g_doorGen.fetch_add(1, std::memory_order_release);
		}
		g_lastMainCamDoorVisible.store(true, std::memory_order_relaxed);
		PublishMainCull(CullFrame{});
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
			g_frameProbe = {};
			g_hasActiveDoor.store(false, std::memory_order_release);
			g_doorGen.fetch_add(1, std::memory_order_release);
		}
		g_lastMainCamDoorVisible.store(true, std::memory_order_relaxed);
		PublishMainCull(CullFrame{});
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
		if (Config::Get().verboseLog) {
			std::size_t capturedCount = 0;
			{
				std::shared_lock lock(g_capturedLock);
				capturedCount = g_capturedVS.size();
			}
			std::size_t rdefCount = 0;
			{
				std::shared_lock lock(g_reflectedFeatureLock);
				rdefCount = g_reflectedFeatureLayouts.size();
			}
			const auto earlyDoor = g_earlyCulledDoor.exchange(0, std::memory_order_relaxed);
			const auto earlyNodes = g_earlyCulledNodes.exchange(0, std::memory_order_relaxed);
			logger::info("[NativeMask] stats cut={} pieces={} leftOut={} whole={} uncut={} uncutNoGS={} dropped={} skipDrop={} earlyDoor={} earlyNode={} gsCompiled={} gsFail={} vsSeen={} autoFallback={} vsCap={} vsVso={} vsRaw={} vsSkip={} captured={} badLights={} extLightSwaps={} csB5Swaps={} csB6Swaps={} csIBLSwaps={} csWetSwaps={} csSnowSwaps={} snowRescues={} csSkySwaps={} precipDraws={} rdefLayouts={} atmoComp={} skyBackdrops={}",
				g_stats.drawsCut, g_stats.piecesDrawn, g_stats.passesLeftOut, g_stats.passesWhole,
				g_stats.drawsUncut, g_stats.drawsUncutNoGS, g_stats.drawsDropped, g_stats.skipDrawsDropped, earlyDoor, earlyNodes,
				g_stats.gsCompiled, g_stats.gsFailed, g_shaders.byBoundVS.size(),
				g_health.autoDisabled.load(std::memory_order_relaxed),
				g_stats.vsCaptured, g_stats.vsDiskFallback, g_stats.vsRawFallback, g_stats.vsMismatchSkipped, capturedCount,
				g_stats.badLightsSanitized, g_stats.extLightSwaps, g_stats.csSharedSwaps, g_stats.csFeatureSwaps,
				g_stats.csIBLSwaps, g_stats.csWetnessSwaps, g_stats.csSnowSwaps, g_stats.csSnowFlagRescues, g_stats.csSkySwaps,
				g_stats.precipDraws, rdefCount, g_stats.atmoCompositesDrawn, g_stats.skyBackdropsDrawn);
		} else {
			g_earlyCulledDoor.store(0, std::memory_order_relaxed);
			g_earlyCulledNodes.store(0, std::memory_order_relaxed);
		}
		g_stats.passesCut = 0;
		g_stats.passesLeftOut = 0;
		g_stats.passesWhole = 0;
		g_stats.drawsCut = 0;
		g_stats.piecesDrawn = 0;
		g_stats.drawsUncut = 0;
		g_stats.drawsUncutNoGS = 0;
		g_stats.drawsDropped = 0;
		g_stats.skipDrawsDropped = 0;
		g_stats.vsCaptured = 0;
		g_stats.vsDiskFallback = 0;
		g_stats.vsRawFallback = 0;
		g_stats.vsMismatchSkipped = 0;
		g_stats.badLightsSanitized = 0;
		g_stats.extLightSwaps = 0;
		g_stats.csSharedSwaps = 0;
		g_stats.csFeatureSwaps = 0;
		g_stats.csIBLSwaps = 0;
		g_stats.csWetnessSwaps = 0;
		g_stats.csSnowSwaps = 0;
		g_stats.csSnowFlagRescues = 0;
		g_stats.csSkySwaps = 0;
		g_stats.precipDraws = 0;
		g_stats.atmoCompositesDrawn = 0;
		g_stats.skyBackdropsDrawn = 0;
		ResetClipHealthWindow();
	}
}
