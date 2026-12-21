#pragma once

#include <Windows.h>
#include <d3d11shader.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace Portal::FeatureData
{
	using Bytes = std::span<const std::uint8_t>;
	using Mutable = std::span<std::uint8_t>;
	using ReflectFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
	enum class Profile { legacy, os227, bypass };

	// Read the loaded module's version once. The file is also usable in offline tests.
	inline std::uint64_t Version(const wchar_t* path)
	{
		DWORD ignored{};
		const auto length = ::GetFileVersionInfoSizeW(path, &ignored);
		if (!length || length > 1024 * 1024) return 0;
		std::vector<std::uint8_t> data(length);
		if (!::GetFileVersionInfoW(path, 0, length, data.data())) return 0;
		void* value{};
		UINT size{};
		if (!::VerQueryValueW(data.data(), L"\\", &value, &size) || !value || size < sizeof(VS_FIXEDFILEINFO)) return 0;
		VS_FIXEDFILEINFO info{};
		std::memcpy(&info, value, sizeof(info));
		if (info.dwSignature != 0xFEEF04BD) return 0;
		return (std::uint64_t(info.dwFileVersionMS) << 32) | info.dwFileVersionLS;
	}

	constexpr std::uint64_t k227 = 0x0002001B00000000ULL;
	constexpr Profile Select(std::uint64_t version, bool enabled)
	{
		if (version == k227) return enabled ? Profile::os227 : Profile::bypass;
		return Profile::legacy;
	}

	// Default offsets verified against Open Shaders 2.27 (and legacy CS 1.x fallback).
	constexpr unsigned ibl = 0x420, utilitySize = 0x130, linearSize = 0x40, snowSize = 0x160;
	constexpr unsigned height = 0x0C, height2 = 0x18, volume = 0x64;
	constexpr unsigned snowHeight = 0x14, snowEnable = 0x30, mapScale = 0x60, mapOffset = 0x68;
	constexpr unsigned fireCount = 0xC0, landscape = 0x15C;
	constexpr unsigned wetness227 = 0x100, wetnessSize227 = 0x128;
	constexpr unsigned wetTime = 0x40, wetRaining = 0x44, wetWetness = 0x48, wetPuddle = 0x4C, wetEnable = 0x50;
	constexpr unsigned wetMaxRain = 0x54, wetMaxPuddle = 0x58;
	constexpr unsigned rainRefraction227 = 0xCE0, rainRefractionSize227 = 0x40;

	struct WetnessBlock
	{
		unsigned offset{}, size{};
		unsigned time{ wetTime }, raining{ wetRaining }, wetness{ wetWetness }, puddleWetness{ wetPuddle };
		unsigned enable{ wetEnable }, maxRain{ wetMaxRain }, maxPuddle{ wetMaxPuddle };
		bool     hasMaxRain{}, hasMaxPuddle{};
		constexpr bool Valid() const noexcept
		{
			return size >= 0x54u && time + 4 <= size && raining + 4 <= size &&
				wetness + 4 <= size && puddleWetness + 4 <= size && enable + 4 <= size;
		}
	};

	struct RainRefractionBlock
	{
		unsigned offset{}, size{};
		unsigned enable{};
		constexpr bool Valid() const noexcept { return size >= 4u && enable + 4 <= size; }
	};

	// SharedData::FeatureData (PS/VS b6). Supports both static fallbacks and runtime RDEF-reflected layouts
	// across Community Shaders 1.x and Open Shaders 2.x+.
	struct Layout
	{
		unsigned iblSize{}, utility{}, linear{}, fog{}, fogSize{}, mists{}, snow{};

		// Extended dynamic layout metadata (populated by RDEF reflection or static defaults).
		unsigned bufferSize{};
		bool     reflected{};

		unsigned iblOffset{ ibl };
		unsigned iblEnable{ 0x00 }, iblPreserveFog{ 0x04 }, iblUseStatic{ 0x08 };
		unsigned iblEnvScale{ 0x10 }, iblSkyScale{ 0x14 }, iblDalcMode{ 0x24 }, iblExtraFlag{ 0x28 };
		bool     hasIBL{ true }, hasIblPreserveFog{ true }, hasIblUseStatic{ true };
		bool     hasIblScales{ true }, hasIblDalcMode{ true }, hasIblExtraFlag{};

		unsigned utilityLen{ utilitySize };
		bool     hasUtility{ true };

		unsigned linearLen{ linearSize };
		unsigned linearEnable{ 0x00 }, linearAces{ 0x04 }, linearFlag2{ 0x08 };
		unsigned linearMult0{ 0x0C }, linearGamma{ 0x10 }, linearAmbientMult{ 0x2C };
		bool     hasLinear{ true }, hasLinearFlag2{ true }, hasLinearMult0{ true }, hasLinearAmbientMult{ true };

		unsigned fogEnable{ 0x00 }, fogHeight{ height }, fogHeight2{ height2 }, fogVolume{ volume };
		bool     hasFog{ true }, hasFogVolume{ true }, hasFogMists{ true };

		unsigned snowLen{ snowSize };
		unsigned snowHeightOff{ snowHeight }, snowEnableOff{ snowEnable };
		unsigned snowMapScaleOff{ mapScale }, snowMapOffsetOff{ mapOffset };
		unsigned snowFireCountOff{ fireCount }, snowLandscapeOff{ landscape };

		WetnessBlock        wetness{};
		RainRefractionBlock rainRefraction{};
	};

	inline constexpr Layout MakeStaticOld() noexcept
	{
		Layout l{};
		l.iblSize = 0x30; l.utility = 0x460; l.linear = 0x5A0;
		l.fog = 0x800; l.fogSize = 0x180; l.mists = 0x150; l.snow = 0xB80;
		l.bufferSize = 0;  // Legacy CS 1.x buffers vary in length (>= 0xCE0)
		l.hasIblExtraFlag = false;
		return l;
	}

	inline constexpr Layout MakeStatic227(bool withSnow) noexcept
	{
		Layout l{};
		l.iblSize = 0x40; l.utility = 0x470; l.linear = 0x5B0;
		l.fog = 0x810; l.fogSize = 0x150; l.mists = 0x120;
		l.snow = withSnow ? 0xDE0u : 0u;
		l.bufferSize = withSnow ? 0xF40u : 0xDE0u;
		l.hasIblExtraFlag = true;
		l.wetness = WetnessBlock{ wetness227, wetnessSize227, wetTime, wetRaining, wetWetness, wetPuddle,
			wetEnable, wetMaxRain, wetMaxPuddle, true, true };
		l.rainRefraction = RainRefractionBlock{ rainRefraction227, rainRefractionSize227, 0x00 };
		return l;
	}

	inline constexpr Layout old = MakeStaticOld();
	inline constexpr Layout full = MakeStatic227(true);
	inline constexpr Layout compact = MakeStatic227(false);
	static_assert(full.mists + 4 <= full.fogSize && full.snow + snowSize == 0xF40);
	static_assert(old.snow + snowSize == 0xCE0 && landscape + 4 == snowSize);
	static_assert(full.wetness.Valid() && full.wetness.offset + full.wetness.size <= 0x230);
	static_assert(full.rainRefraction.Valid() && full.rainRefraction.offset + full.rainRefraction.size == 0xD20);

	inline const Layout* Identify(Profile profile, std::size_t size) noexcept
	{
		if (profile == Profile::os227) {
			if (size == 0xF40) return &full;
			if (size == 0xDE0) return &compact;
			return nullptr;
		}
		// Never interpret a known 2.27 buffer using old offsets, even if the version read failed.
		if (profile != Profile::legacy || size == 0xF40 || size == 0xDE0 ||
			size < 0xCE0 || size > 65536 || size % 16) return nullptr;
		return &old;
	}

	template <class T = std::uint32_t>
	inline T Read(Bytes bytes, unsigned offset) noexcept
	{
		T value{};
		std::memcpy(&value, bytes.data() + offset, sizeof(value));
		return value;
	}

	// Runtime RDEF reflection for any Community Shaders / Open Shaders Pixel Shader bytecode.
	// Discovers exact cbuffer FeatureData (b6) field offsets by HLSL variable/member names.
	inline std::optional<Layout> Reflect(ReflectFn query, const void* bytecode, std::size_t size) noexcept
	{
		if (!query || !bytecode || size < 32 || std::memcmp(bytecode, "DXBC", 4) != 0) return {};
		Microsoft::WRL::ComPtr<ID3D11ShaderReflection> shader;
		if (FAILED(query(bytecode, size, IID_PPV_ARGS(shader.GetAddressOf()))) || !shader) return {};

		ID3D11ShaderReflectionConstantBuffer* cb = shader->GetConstantBufferByName("SharedData::FeatureData");
		D3D11_SHADER_BUFFER_DESC cbDesc{};
		if (!cb || FAILED(cb->GetDesc(&cbDesc))) {
			cb = shader->GetConstantBufferByName("FeatureData");
			if (!cb || FAILED(cb->GetDesc(&cbDesc))) return {};
		}
		if (cbDesc.Size < 0x100u || cbDesc.Size > 65536u || (cbDesc.Size % 16u) != 0u) return {};

		auto findVar = [&](const char* nsName, const char* plainName, D3D11_SHADER_VARIABLE_DESC& outDesc)
			-> ID3D11ShaderReflectionType* {
			for (const char* name : { nsName, plainName }) {
				if (!name) continue;
				if (auto* v = cb->GetVariableByName(name)) {
					D3D11_SHADER_VARIABLE_DESC vd{};
					if (SUCCEEDED(v->GetDesc(&vd)) && vd.Size > 0 &&
						vd.StartOffset + vd.Size <= cbDesc.Size) {
						outDesc = vd;
						return v->GetType();
					}
				}
			}
			return nullptr;
		};
		auto memberOff = [](ID3D11ShaderReflectionType* type, const char* name, unsigned blockSize) -> std::optional<unsigned> {
			if (!type || !name) return {};
			auto* m = type->GetMemberTypeByName(name);
			if (!m) return {};
			D3D11_SHADER_TYPE_DESC td{};
			if (FAILED(m->GetDesc(&td)) || td.Offset + 4u > blockSize) return {};
			return td.Offset;
		};

		Layout l{};
		l.bufferSize = cbDesc.Size;
		l.reflected = true;
		l.hasIBL = false;
		l.hasIblPreserveFog = false;
		l.hasIblUseStatic = false;
		l.hasIblScales = false;
		l.hasIblDalcMode = false;
		l.hasIblExtraFlag = false;
		l.hasUtility = false;
		l.hasLinear = false;
		l.hasLinearFlag2 = false;
		l.hasLinearMult0 = false;
		l.hasLinearAmbientMult = false;
		l.hasFog = false;
		l.hasFogVolume = false;
		l.hasFogMists = false;
		l.snow = 0;

		unsigned foundBlocks = 0;
		D3D11_SHADER_VARIABLE_DESC vd{};

		if (auto* t = findVar("SharedData::wetnessEffectsSettings", "wetnessEffectsSettings", vd)) {
			const auto tOff = memberOff(t, "Time", vd.Size);
			const auto rOff = memberOff(t, "Raining", vd.Size);
			const auto wOff = memberOff(t, "Wetness", vd.Size);
			const auto pOff = memberOff(t, "PuddleWetness", vd.Size);
			const auto eOff = memberOff(t, "EnableWetnessEffects", vd.Size);
			if (tOff && rOff && wOff && pOff && eOff) {
				l.wetness.offset = vd.StartOffset;
				l.wetness.size = vd.Size;
				l.wetness.time = *tOff;
				l.wetness.raining = *rOff;
				l.wetness.wetness = *wOff;
				l.wetness.puddleWetness = *pOff;
				l.wetness.enable = *eOff;
				if (const auto mr = memberOff(t, "MaxRainWetness", vd.Size)) {
					l.wetness.maxRain = *mr;
					l.wetness.hasMaxRain = true;
				}
				if (const auto mp = memberOff(t, "MaxPuddleWetness", vd.Size)) {
					l.wetness.maxPuddle = *mp;
					l.wetness.hasMaxPuddle = true;
				}
				++foundBlocks;
			}
		}

		if (auto* t = findVar("SharedData::iblSettings", "iblSettings", vd)) {
			if (const auto en = memberOff(t, "EnableIBL", vd.Size)) {
				l.hasIBL = true;
				l.iblOffset = vd.StartOffset;
				l.iblSize = vd.Size;
				l.iblEnable = *en;
				if (const auto pf = memberOff(t, "PreserveFogLuminance", vd.Size)) {
					l.iblPreserveFog = *pf;
					l.hasIblPreserveFog = true;
				}
				if (const auto us = memberOff(t, "UseStaticIBL", vd.Size)) {
					l.iblUseStatic = *us;
					l.hasIblUseStatic = true;
				}
				const auto es = memberOff(t, "EnvIBLScale", vd.Size);
				const auto ss = memberOff(t, "SkyIBLScale", vd.Size);
				if (es && ss) {
					l.iblEnvScale = *es;
					l.iblSkyScale = *ss;
					l.hasIblScales = true;
				}
				if (const auto dm = memberOff(t, "DALCMode", vd.Size)) {
					l.iblDalcMode = *dm;
					l.hasIblDalcMode = true;
				}
				++foundBlocks;
			}
		}

		if (findVar("SharedData::csUtilitySettings", "csUtilitySettings", vd)) {
			l.hasUtility = true;
			l.utility = vd.StartOffset;
			l.utilityLen = vd.Size;
			++foundBlocks;
		}

		if (auto* t = findVar("SharedData::linearLightingSettings", "linearLightingSettings", vd)) {
			auto en = memberOff(t, "enableLinearLighting", vd.Size);
			if (!en) en = memberOff(t, "EnableLinearLighting", vd.Size);
			auto ac = memberOff(t, "enableACEScg", vd.Size);
			if (!ac) ac = memberOff(t, "EnableACEScg", vd.Size);
			const auto gm = memberOff(t, "diffuseGamma", vd.Size);
			if (en && ac && gm) {
				l.hasLinear = true;
				l.linear = vd.StartOffset;
				l.linearLen = vd.Size;
				l.linearEnable = *en;
				l.linearAces = *ac;
				l.linearGamma = *gm;
				if (const auto am = memberOff(t, "ambientMult", vd.Size)) {
					l.linearAmbientMult = *am;
					l.hasLinearAmbientMult = true;
				}
				++foundBlocks;
			}
		}

		if (auto* t = findVar("SharedData::exponentialHeightFogSettings", "exponentialHeightFogSettings", vd)) {
			const auto en = memberOff(t, "enabled", vd.Size);
			const auto h1 = memberOff(t, "fogHeight", vd.Size);
			const auto h2 = memberOff(t, "fogHeight2", vd.Size);
			if (en && h1 && h2) {
				l.hasFog = true;
				l.fog = vd.StartOffset;
				l.fogSize = vd.Size;
				l.fogEnable = *en;
				l.fogHeight = *h1;
				l.fogHeight2 = *h2;
				if (const auto vf = memberOff(t, "volumetricFogEnabled", vd.Size)) {
					l.fogVolume = *vf;
					l.hasFogVolume = true;
				}
				if (const auto mf = memberOff(t, "mistsEnabled", vd.Size)) {
					l.mists = *mf;
					l.hasFogMists = true;
				}
				++foundBlocks;
			}
		}

		if (auto* t = findVar("SharedData::rainRefractionSettings", "rainRefractionSettings", vd)) {
			if (const auto en = memberOff(t, "Enable", vd.Size)) {
				l.rainRefraction = RainRefractionBlock{ vd.StartOffset, vd.Size, *en };
				++foundBlocks;
			}
		}

		if (auto* t = findVar("SharedData::snowCoverSettings", "snowCoverSettings", vd)) {
			const auto sh = memberOff(t, "SnowHeightOffset", vd.Size);
			const auto se = memberOff(t, "EnableSnowCover", vd.Size);
			const auto ms = memberOff(t, "mapScale", vd.Size);
			const auto mo = memberOff(t, "mapOffset", vd.Size);
			const auto fc = memberOff(t, "FireMeltCount", vd.Size);
			const auto lm = memberOff(t, "LandscapeMaterialMode", vd.Size);
			if (sh && se && ms && mo && fc && lm && *ms + 8u <= vd.Size && *mo + 8u <= vd.Size) {
				l.snow = vd.StartOffset;
				l.snowLen = vd.Size;
				l.snowHeightOff = *sh;
				l.snowEnableOff = *se;
				l.snowMapScaleOff = *ms;
				l.snowMapOffsetOff = *mo;
				l.snowFireCountOff = *fc;
				l.snowLandscapeOff = *lm;
				++foundBlocks;
			}
		}

		if (foundBlocks == 0) return {};
		return l;
	}

	inline bool ValidateLayout(const Layout& l, Bytes bytes, bool strict227 = false) noexcept
	{
		if (bytes.size() < 0x100u || bytes.size() > 65536u || (bytes.size() % 16u) != 0u) return false;
		if (l.bufferSize && bytes.size() != l.bufferSize) return false;
		if (!l.bufferSize && bytes.size() < 0xCE0u) return false;

		const auto inBounds = [&](unsigned pos, unsigned len = 4u) {
			return pos <= bytes.size() && len <= bytes.size() - pos;
		};
		const auto flag = [&](unsigned pos) { return inBounds(pos) && Read(bytes, pos) <= 1u; };
		const auto range = [&](unsigned pos, float low, float high) {
			if (!inBounds(pos)) return false;
			const auto value = Read<float>(bytes, pos);
			return std::isfinite(value) && value >= low && value <= high;
		};

		if (l.hasIBL) {
			if (!inBounds(l.iblOffset, l.iblSize)) return false;
			if (!flag(l.iblOffset + l.iblEnable)) return false;
			if (l.hasIblPreserveFog && !flag(l.iblOffset + l.iblPreserveFog)) return false;
			if (l.hasIblUseStatic && !flag(l.iblOffset + l.iblUseStatic)) return false;
			if (l.hasIblDalcMode && (!inBounds(l.iblOffset + l.iblDalcMode) || Read(bytes, l.iblOffset + l.iblDalcMode) > 4u)) return false;
			if (l.hasIblScales && (!range(l.iblOffset + l.iblEnvScale, 0.f, 100.f) ||
				!range(l.iblOffset + l.iblSkyScale, 0.f, 100.f))) return false;
			if (strict227 && l.hasIblExtraFlag && !flag(l.iblOffset + l.iblExtraFlag)) return false;
		}
		if (l.hasUtility && !inBounds(l.utility, l.utilityLen)) return false;
		if (l.hasLinear) {
			if (!inBounds(l.linear, l.linearLen)) return false;
			if (!flag(l.linear + l.linearEnable) || !flag(l.linear + l.linearAces)) return false;
			if (l.hasLinearFlag2 && !flag(l.linear + l.linearFlag2)) return false;
			if (l.hasLinearMult0 && !range(l.linear + l.linearMult0, 0.f, 100.f)) return false;
			if (!range(l.linear + l.linearGamma, 0.1f, 10.f)) return false;
			if (l.hasLinearAmbientMult && !range(l.linear + l.linearAmbientMult, 0.f, 100.f)) return false;
		}
		if (l.snow) {
			if (!inBounds(l.snow, l.snowLen)) return false;
			if (!flag(l.snow + l.snowEnableOff) ||
				Read(bytes, l.snow + l.snowFireCountOff) > 8u ||
				Read(bytes, l.snow + l.snowLandscapeOff) > 4u) return false;
		}
		if (l.hasFog) {
			if (!inBounds(l.fog, l.fogSize)) return false;
			if (strict227 || l.reflected) {
				if (!flag(l.fog + l.fogEnable)) return false;
				if (l.hasFogVolume && !flag(l.fog + l.fogVolume)) return false;
				if (l.hasFogMists && !flag(l.fog + l.mists)) return false;
				if (!std::isfinite(Read<float>(bytes, l.fog + l.fogHeight)) ||
					!std::isfinite(Read<float>(bytes, l.fog + l.fogHeight2))) return false;
			}
		}
		if (l.wetness.Valid()) {
			if (!inBounds(l.wetness.offset, l.wetness.size)) return false;
			if (!flag(l.wetness.offset + l.wetness.enable)) return false;
			if (!std::isfinite(Read<float>(bytes, l.wetness.offset + l.wetness.time)) ||
				!std::isfinite(Read<float>(bytes, l.wetness.offset + l.wetness.raining)) ||
				!std::isfinite(Read<float>(bytes, l.wetness.offset + l.wetness.wetness)) ||
				!std::isfinite(Read<float>(bytes, l.wetness.offset + l.wetness.puddleWetness))) return false;
		}
		if (l.rainRefraction.Valid()) {
			if (!inBounds(l.rainRefraction.offset, l.rainRefraction.size)) return false;
			if (!flag(l.rainRefraction.offset + l.rainRefraction.enable)) return false;
		}
		return true;
	}

	inline const Layout* Validate(Profile profile, Bytes bytes) noexcept
	{
		const auto* l = Identify(profile, bytes.size());
		if (!l) return nullptr;
		return ValidateLayout(*l, bytes, profile == Profile::os227) ? l : nullptr;
	}

	struct Inputs
	{
		float dx{}, dy{}, dz{};
		bool  world{}, iblTextures{}, snowTextures{}, differentWeather{};
		bool  targetRainy{};
		float rainIntensity{};
	};

	struct Result
	{
		bool  valid{}, outdoor{}, useIBL{}, useSnow{};
		float snowZ{}, mapX{}, mapY{};
		bool  useWetness{}, disabledRainRefraction{};
	};

	// Modify only the scratch copy. Preserve every unselected feature and the host's post processing.
	inline Result BuildWithLayout(
		const Layout& l,
		const Layout* src,
		bool          modern,
		Mutable       local,
		Bytes         outside,
		Inputs        input) noexcept
	{
		if (!ValidateLayout(l, local, modern && !l.reflected)) return {};
		const bool srcValid = src && !outside.empty() && ValidateLayout(*src, outside, modern && !src->reflected);
		const bool outdoor = srcValid && (modern ? input.world : outside.size() == local.size());
		Result res{ true, outdoor };
		auto copySpan = [&](unsigned dstPos, unsigned srcPos, unsigned count) {
			std::memcpy(local.data() + dstPos, outside.data() + srcPos, count);
		};
		auto put = [&](unsigned pos, auto value) {
			std::memcpy(local.data() + pos, &value, sizeof(value));
		};

		// A previous storm can supply outdoor rendering settings but not today's sky irradiance.
		const bool borrowLight = outdoor && (!modern || !input.differentWeather);
		if (outdoor) {
			if (l.hasUtility && src->hasUtility) {
				copySpan(l.utility, src->utility, std::min(l.utilityLen, src->utilityLen));
			}
			if (l.hasLinear && src->hasLinear) {
				copySpan(l.linear, src->linear, std::min(l.linearLen, src->linearLen));
			}
		}

		// IBL: Lighting.hlsl only uses UseStaticIBL for !inWorld menus/inventory; in-world draws always
		// sample t76/t77 (EnvIBLTexture / SkyIBLTexture). Do NOT reject IBL when UseStaticIBL == 1.
		if (l.hasIBL) {
			if (borrowLight && input.iblTextures && src->hasIBL && Read(outside, src->iblOffset + src->iblEnable)) {
				copySpan(l.iblOffset, src->iblOffset, std::min(l.iblSize, src->iblSize));
				if (l.hasIblUseStatic) put(l.iblOffset + l.iblUseStatic, 0u);
				res.useIBL = true;
			} else if (!outdoor || modern) {
				put(l.iblOffset + l.iblEnable, 0u);
			}
		}

		// WetnessEffects: restore outdoor wet sheen/puddles/ripples while preserving live frame Time so
		// ripples animate continuously; synthesize from target weather on cold loads or weather changes.
		if (l.wetness.Valid()) {
			const float liveTime = Read<float>(local, l.wetness.offset + l.wetness.time);
			const bool  userEnabled = Read(local, l.wetness.offset + l.wetness.enable) != 0u;
			if (borrowLight && src->wetness.Valid()) {
				copySpan(l.wetness.offset, src->wetness.offset, std::min(l.wetness.size, src->wetness.size));
				put(l.wetness.offset + l.wetness.time, liveTime);
				const bool copiedOn = Read(local, l.wetness.offset + l.wetness.enable) != 0u;
				res.useWetness = copiedOn && (
					Read<float>(local, l.wetness.offset + l.wetness.wetness) > 0.001f ||
					Read<float>(local, l.wetness.offset + l.wetness.raining) > 0.001f);
			} else if (userEnabled && input.targetRainy && input.rainIntensity > 0.01f) {
				const float intensity = std::clamp(input.rainIntensity, 0.0f, 1.0f);
				float maxRain = 0.85f;
				if (l.wetness.hasMaxRain) {
					const float cfgRain = Read<float>(local, l.wetness.offset + l.wetness.maxRain);
					if (std::isfinite(cfgRain) && cfgRain > 0.05f) maxRain = std::clamp(cfgRain, 0.1f, 1.0f);
				}
				float maxPuddle = 0.85f;
				if (l.wetness.hasMaxPuddle) {
					const float cfgPuddle = Read<float>(local, l.wetness.offset + l.wetness.maxPuddle);
					if (std::isfinite(cfgPuddle) && cfgPuddle > 0.05f) maxPuddle = std::clamp(cfgPuddle, 0.1f, 1.0f);
				}
				put(l.wetness.offset + l.wetness.raining, intensity);
				put(l.wetness.offset + l.wetness.wetness, maxRain * intensity);
				put(l.wetness.offset + l.wetness.puddleWetness, maxPuddle * intensity);
				res.useWetness = true;
			} else {
				put(l.wetness.offset + l.wetness.raining, 0.0f);
				put(l.wetness.offset + l.wetness.wetness, 0.0f);
				put(l.wetness.offset + l.wetness.puddleWetness, 0.0f);
			}
		}

		// RainRefraction: indoors Open Shaders does not initialize the half-res rain RT or CompositeRainCS;
		// zeroing rainRefractionSettings cleanly falls back to Particle.hlsl's lit rain streak path.
		if (l.rainRefraction.Valid()) {
			std::memset(local.data() + l.rainRefraction.offset, 0, l.rainRefraction.size);
			res.disabledRainRefraction = true;
		}

		if (l.hasFog) {
			if (borrowLight && src->hasFog && std::isfinite(input.dz)) {
				copySpan(l.fog, src->fog, std::min(l.fogSize, src->fogSize));
				const float s1 = Read<float>(outside, src->fog + src->fogHeight) + input.dz;
				const float s2 = Read<float>(outside, src->fog + src->fogHeight2) + input.dz;
				if (std::isfinite(s1)) put(l.fog + l.fogHeight, s1);
				if (std::isfinite(s2)) put(l.fog + l.fogHeight2, s2);
			} else {
				put(l.fog + l.fogEnable, 0u);
			}
			if (l.hasFogVolume) put(l.fog + l.fogVolume, 0u);
			if (l.hasFogMists) put(l.fog + l.mists, 0u);
		}

		if (!l.snow) return res;
		if (outdoor && src->snow && input.world && input.snowTextures &&
			Read(outside, src->snow + src->snowEnableOff) && std::isfinite(input.dz)) {
			const auto snow = l.snow;
			const float z = Read<float>(outside, src->snow + src->snowHeightOff) + input.dz;
			const float x = Read<float>(outside, src->snow + src->snowMapOffsetOff) +
				input.dx * Read<float>(outside, src->snow + src->snowMapScaleOff);
			const float y = Read<float>(outside, src->snow + src->snowMapOffsetOff + 4u) +
				input.dy * Read<float>(outside, src->snow + src->snowMapScaleOff + 4u);
			if (std::isfinite(z) && std::isfinite(x) && std::isfinite(y)) {
				copySpan(snow, src->snow, std::min(l.snowLen, src->snowLen));
				put(snow + l.snowHeightOff, z);
				put(snow + l.snowMapOffsetOff, x);
				put(snow + l.snowMapOffsetOff + 4u, y);
				put(snow + l.snowFireCountOff, 0u);
				put(snow + l.snowLandscapeOff, 0u);
				res.useSnow = true;
				res.snowZ = input.dz;
				res.mapX = x;
				res.mapY = y;
			}
		}
		if (!res.useSnow && (!outdoor || modern)) put(l.snow + l.snowEnableOff, 0u);
		return res;
	}

	inline Result Build(Profile profile, Mutable local, Bytes outside, Inputs input) noexcept
	{
		const auto* l = Identify(profile, local.size());
		if (!l) return {};
		const auto* src = outside.empty() ? nullptr : Identify(profile, outside.size());
		return BuildWithLayout(*l, src, profile == Profile::os227, local, outside, input);
	}
}
