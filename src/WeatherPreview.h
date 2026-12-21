#pragma once

#include "WeatherPolicy.h"
#include <RE/Skyrim.h>

namespace Portal::WeatherPreview
{
	// Immutable copies of the fields used by the preview interpolator plus the resolved outdoor form.
	struct Lighting
	{
		RE::FormID       id{}, host{};
		RE::TESWeather*  weather{};
		decltype(RE::TESWeather::colorData) colorData{};
		decltype(RE::TESWeather::directionalAmbientLightingColors) directionalAmbientLightingColors{};
		decltype(RE::TESWeather::fogData) fogData{};
		RE::FormID GetFormID() const noexcept { return id; }
	};

	void Initialize();
	const Lighting* Find(RE::FormID host) noexcept;
	const Lighting* FindOutside(RE::FormID outside) noexcept;
	bool IsKnownOutside(RE::FormID outside) noexcept;
	State Read(const RE::Sky* sky) noexcept;

	// Trip state belongs to the existing travel and player update callbacks.
	void Start(RE::PlayerCharacter* player, std::uint32_t view, RE::FormID door, RE::FormID dest);
	void Sample(RE::PlayerCharacter* player, const char* phase);
	void Poll(RE::PlayerCharacter* player);
	void Cancel() noexcept;
}
