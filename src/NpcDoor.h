#pragma once

namespace RE { class PlayerCharacter; class TESObjectREFR; }

namespace Portal::NpcDoor
{
	// Called from the existing player update after remote readiness is known.
	void Tick(RE::PlayerCharacter* player, float dt, bool blocked);
	void Reset(const char* reason);
	bool Active() noexcept;
	void CheckLandingSupport();
	bool WantsDoor(RE::PlayerCharacter* player, RE::TESObjectREFR* door, float distance, float detach);
	bool PlayerUse() noexcept;
	bool MayCross(float depth, float threshold) noexcept;
}
