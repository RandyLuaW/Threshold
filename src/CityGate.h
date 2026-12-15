#pragma once

#include <cmath>
#include <cstdint>

namespace Portal::CityGate
{
    // A grid coordinate alone cannot identify a gate. Both sides of Whiterun use (4, -2).
    struct Link
    {
        std::uint32_t sourceWorld, destinationWorld, sourceDoor, linkedDoor;
        std::int16_t x, y;
        bool operator==(const Link&) const = default;
    };

    inline constexpr std::uint32_t kTamriel = 0x0000003C;

    [[nodiscard]] constexpr bool IsCity(std::uint32_t world) noexcept
    {
        switch (world) {
        case 0x0001A26F:  // Whiterun
        case 0x0001691D:  // Windhelm
        case 0x00016BB4:  // Riften
        case 0x00016D71:  // Markarth
        case 0x00037EDF:  // Solitude
            return true;
        default:
            return false;
        }
    }

    [[nodiscard]] constexpr bool WorldPair(std::uint32_t from, std::uint32_t to) noexcept
    {
        return (from == kTamriel && IsCity(to)) || (to == kTamriel && IsCity(from));
    }

    // Base door forms, not placed references. Riften also has a minimum-use variant.
    [[nodiscard]] constexpr bool GateBase(std::uint32_t city, std::uint32_t base) noexcept
    {
        switch (city) {
        case 0x0001A26F: return base == 0x00050973;
        case 0x0001691D: return base == 0x0009F27C;
        case 0x00016BB4: return base == 0x0008A1F9 || base == 0x000713DE;
        case 0x00016D71: return base == 0x0006597B;
        case 0x00037EDF: return base == 0x00097BE6;
        default: return false;
        }
    }

    // Only main gate models need the longer approach distance in an exterior.
    [[nodiscard]] constexpr bool CandidateBase(std::uint32_t world, std::uint32_t base) noexcept
    {
        if (world != kTamriel) return GateBase(world, base);
        return GateBase(0x0001A26F, base) || GateBase(0x0001691D, base) ||
               GateBase(0x00016BB4, base) || GateBase(0x00016D71, base) || GateBase(0x00037EDF, base);
    }

    [[nodiscard]] constexpr bool Eligible(const Link& link, std::uint32_t sourceBase,
                                          std::uint32_t targetBase, std::uint32_t returnDoor) noexcept
    {
        const auto city = link.sourceWorld == kTamriel ? link.destinationWorld : link.sourceWorld;
        return WorldPair(link.sourceWorld, link.destinationWorld) &&
               link.sourceDoor && link.linkedDoor && link.sourceDoor != link.linkedDoor &&
               returnDoor == link.sourceDoor && GateBase(city, sourceBase) && GateBase(city, targetBase);
    }

    // Only the measured reciprocal Whiterun pair. Other gates may put their
    // landing markers on steps or on a different level from the doorway.
    [[nodiscard]] constexpr bool WhiterunMainGate(const Link& held, std::uint32_t door, std::uint32_t peer) noexcept
    {
        if (held.sourceDoor != door || held.linkedDoor != peer) return false;
        return (held.sourceWorld == 0x1A26F && held.destinationWorld == kTamriel && door == 0x1B1F3 && peer == 0x1B1F1) ||
               (held.sourceWorld == kTamriel && held.destinationWorld == 0x1A26F && door == 0x1B1F1 && peer == 0x1B1F3);
    }

    struct Landing
    {
        float z{}, sillZ{}, distanceSquared{};
        bool measured{};

        [[nodiscard]] bool NearSill() const noexcept
        {
            return measured && std::isfinite(z) && std::isfinite(sillZ) &&
                   distanceSquared >= 0.0f && distanceSquared <= 256.0f * 256.0f &&
                   std::abs(z - sillZ) <= 16.0f;
        }
    };

    // Destination -> host preview only. Preserve the center transform on
    // uncertain data. Reject an excessive correction instead of clipping it.
    [[nodiscard]] inline bool AlignPreviewZ(const Landing& host, const Landing& remote, float& previewZ) noexcept
    {
        const float offset = host.z - remote.z;
        if (!host.NearSill() || !remote.NearSill() || !std::isfinite(previewZ) ||
            std::abs(offset - previewZ) > 32.0f) return false;
        previewZ = offset;
        return true;
    }

    // Measured Whiterun leaves span 424 units outside and 466 at the 1.1x city scale.
    // Only decoded vertices of this pair qualify. Keep the ordinary sphere fallback.
    [[nodiscard]] constexpr float VertexHalfWidthLimit(const Link& held, std::uint32_t door,
                                                        float ordinary) noexcept
    {
        return door && held.sourceDoor && held.linkedDoor &&
               WorldPair(held.sourceWorld, held.destinationWorld) &&
               (door == held.sourceDoor || door == held.linkedDoor) ? 256.0f : ordinary;
    }

    // Only the reciprocal door at the landing cell already has a synchronous
    // READY path. An early host fallback must not inherit a speculative Load3D.
    [[nodiscard]] constexpr bool DeferLinkedLoad(const Link& held, std::uint32_t ref, std::uint32_t base,
                                                  bool enabled, bool cold, bool center, bool loaded) noexcept
    {
        const auto city = held.sourceWorld == kTamriel ? held.destinationWorld : held.sourceWorld;
        return enabled && cold && center && !loaded && WorldPair(held.sourceWorld, held.destinationWorld) &&
               ref && held.linkedDoor == ref && held.sourceDoor && held.sourceDoor != ref && GateBase(city, base);
    }

    [[nodiscard]] constexpr bool MayOpen(const Link& current, const Link& held, bool ready,
                                         bool cold, bool linkedInPreview) noexcept
    {
        return ready && cold && linkedInPreview && current == held &&
               WorldPair(current.sourceWorld, current.destinationWorld) && current.sourceDoor && current.linkedDoor;
    }
}
