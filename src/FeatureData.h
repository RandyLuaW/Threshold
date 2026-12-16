#pragma once

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace Portal::FeatureData
{
	using Bytes = std::span<const std::uint8_t>;
	using Mutable = std::span<std::uint8_t>;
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

	// SharedData::FeatureData (PS b6). Buffer lengths include the optional snow tail.
	struct Layout
	{
		unsigned iblSize, utility, linear, fog, fogSize, mists, snow;
	};
	inline constexpr Layout old{ 0x30, 0x460, 0x5A0, 0x800, 0x180, 0x150, 0xB80 };
	inline constexpr Layout full{ 0x40, 0x470, 0x5B0, 0x810, 0x150, 0x120, 0xDE0 };
	inline constexpr Layout compact{ 0x40, 0x470, 0x5B0, 0x810, 0x150, 0x120, 0 };
	constexpr unsigned ibl = 0x420, utilitySize = 0x130, linearSize = 0x40, snowSize = 0x160;
	constexpr unsigned height = 0x0C, height2 = 0x18, volume = 0x64;
	constexpr unsigned snowHeight = 0x14, snowEnable = 0x30, mapScale = 0x60, mapOffset = 0x68;
	constexpr unsigned fireCount = 0xC0, landscape = 0x15C;
	static_assert(full.mists + 4 <= full.fogSize && full.snow + snowSize == 0xF40);
	static_assert(old.snow + snowSize == 0xCE0 && landscape + 4 == snowSize);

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

	inline const Layout* Validate(Profile profile, Bytes bytes) noexcept
	{
		const auto* l = Identify(profile, bytes.size());
		if (!l) return nullptr;
		const auto flag = [&](unsigned pos) { return Read(bytes, pos) <= 1u; };
		const auto range = [&](unsigned pos, float low, float high) {
			const auto value = Read<float>(bytes, pos);
			return value >= low && value <= high;
		};
		if (!flag(ibl) || !flag(ibl + 4) || !flag(ibl + 8) || Read(bytes, ibl + 0x24) > 4 ||
			!range(ibl + 0x10, 0, 100) || !range(ibl + 0x14, 0, 100) ||
			!flag(l->linear) || !flag(l->linear + 4) || !flag(l->linear + 8) ||
			!range(l->linear + 0x0C, 0, 100) || !range(l->linear + 0x10, 0.1f, 10) ||
			!range(l->linear + 0x2C, 0, 100)) return nullptr;
		if (l->snow && (!flag(l->snow + snowEnable) || Read(bytes, l->snow + fireCount) > 8 ||
			Read(bytes, l->snow + landscape) > 4)) return nullptr;
		if (profile == Profile::os227 && (!flag(ibl + 0x28) || !flag(l->fog) ||
			!flag(l->fog + volume) || !flag(l->fog + l->mists) ||
			!std::isfinite(Read<float>(bytes, l->fog + height)) ||
			!std::isfinite(Read<float>(bytes, l->fog + height2)))) return nullptr;
		return l;
	}

	struct Inputs
	{
		float dx{}, dy{}, dz{};
		bool world{}, iblTextures{}, snowTextures{}, differentWeather{};
	};
	struct Result
	{
		bool valid{}, outdoor{}, useIBL{}, useSnow{};
		float snowZ{}, mapX{}, mapY{};
	};

	// Modify only the scratch copy. Preserve every unselected feature and the host's post processing.
	inline Result Build(Profile profile, Mutable local, Bytes outside, Inputs input) noexcept
	{
		const auto* l = Validate(profile, local);
		if (!l) return {};
		const bool modern = profile == Profile::os227;
		const auto* src = Validate(profile, outside);
		const bool outdoor = src && (modern ? input.world : outside.size() == local.size());
		Result res{ true, outdoor };
		auto copy = [&](unsigned pos, unsigned count) {
			std::memcpy(local.data() + pos, outside.data() + pos, count);
		};
		auto put = [&](unsigned pos, auto value) {
			std::memcpy(local.data() + pos, &value, sizeof(value));
		};
		// A previous storm can supply outdoor rendering settings but not today's sky irradiance.
		const bool borrowLight = outdoor && (!modern || !input.differentWeather);
		if (outdoor) {
			copy(l->utility, utilitySize);
			copy(l->linear, linearSize);
		}
		if (borrowLight && input.iblTextures && Read(outside, ibl) &&
			(!modern || !Read(outside, ibl + 8))) {
			copy(ibl, l->iblSize);
			res.useIBL = true;
		} else if (!outdoor || modern) {
			put(ibl, 0u);
		}
		if (borrowLight && std::isfinite(input.dz)) {
			copy(l->fog, l->fogSize);
			for (auto field : { height, height2 }) {
				const float shifted = Read<float>(outside, l->fog + field) + input.dz;
				if (std::isfinite(shifted)) put(l->fog + field, shifted);
			}
		} else {
			put(l->fog, 0u);
		}
		put(l->fog + volume, 0u);
		put(l->fog + l->mists, 0u);
		if (!l->snow) return res;
		if (outdoor && src->snow && input.world && input.snowTextures &&
			Read(outside, src->snow + snowEnable) && std::isfinite(input.dz)) {
			const auto snow = l->snow;
			const float z = Read<float>(outside, snow + snowHeight) + input.dz;
			const float x = Read<float>(outside, snow + mapOffset) + input.dx * Read<float>(outside, snow + mapScale);
			const float y = Read<float>(outside, snow + mapOffset + 4) + input.dy * Read<float>(outside, snow + mapScale + 4);
			if (std::isfinite(z) && std::isfinite(x) && std::isfinite(y)) {
				copy(snow, snowSize);
				put(snow + snowHeight, z);
				put(snow + mapOffset, x);
				put(snow + mapOffset + 4, y);
				put(snow + fireCount, 0u);
				put(snow + landscape, 0u);
				res.useSnow = true;
				res.snowZ = input.dz;
				res.mapX = x;
				res.mapY = y;
			}
		}
		if (!res.useSnow && (!outdoor || modern)) put(l->snow + snowEnable, 0u);
		return res;
	}
}
