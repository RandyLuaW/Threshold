#pragma once

#include "CityGate.h"
#include <RE/Skyrim.h>
#include <cmath>

namespace Portal::CityGate
{
    // Resolve the pair again at activation and at crossing. Do not retain REFR pointers.
    [[nodiscard]] inline bool Resolve(RE::PlayerCharacter* player, RE::TESObjectREFR* door,
                                      RE::TESWorldSpace* target, std::int16_t x, std::int16_t y, Link& key)
    {
        key = {};
        auto* host = player ? player->GetParentCell() : nullptr;
        auto* world = host ? host->GetRuntimeData().worldSpace : nullptr;
        if (!host || host->IsInteriorCell() || !world || !target || !door ||
            !WorldPair(world->GetFormID(), target->GetFormID()) || player->GetWorldspace() != world ||
            door->GetWorldspace() != world || !door->Get3D(false) || door->IsDisabled() ||
            door->IsDeleted() || door->IsLocked() || door->IsActivationBlocked()) return false;
        auto* outgoing = door->extraList.GetByType<RE::ExtraTeleport>();
        if (!outgoing || !outgoing->teleportData) return false;
        auto linked = outgoing->teleportData->linkedDoor.get();
        if (!linked || linked->IsDisabled() || linked->IsDeleted() ||
            linked->GetWorldspace() != target || !linked->GetParentCell() ||
            linked->GetParentCell()->IsInteriorCell()) return false;
        auto* incoming = linked->extraList.GetByType<RE::ExtraTeleport>();
        if (!incoming || !incoming->teleportData) return false;
        auto back = incoming->teleportData->linkedDoor.get();
        if (!back || back.get() != door) return false;
        const auto& pos = outgoing->teleportData->position;
        const auto& reverse = incoming->teleportData->position;
        if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z) ||
            !std::isfinite(reverse.x) || !std::isfinite(reverse.y) || !std::isfinite(reverse.z) ||
            std::floor(pos.x / 4096.0f) != x || std::floor(pos.y / 4096.0f) != y) return false;
        auto* src = door->GetBaseObject();
        auto* dst = linked->GetBaseObject();
        if (!src || !dst || src->IsNot(RE::FormType::Door) || dst->IsNot(RE::FormType::Door)) return false;
        const Link resolved{ world->GetFormID(), target->GetFormID(), door->GetFormID(), linked->GetFormID(), x, y };
        if (!Eligible(resolved, src->GetFormID(), dst->GetFormID(), back->GetFormID())) return false;
        key = resolved;
        return true;
    }
}
