// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

namespace hdMoonray {

inline bool
isOlderArrasFrame(std::uint32_t imageId, std::uint32_t latestUpdateId)
{
    // Serial-number comparison, with fewer than half the IDs in flight.
    const std::uint32_t age = latestUpdateId - imageId;
    return age != 0 && age < (std::uint32_t{1} << 31);
}

inline bool
isStaleLocalImage(bool localSession, float progress, std::uint32_t imageId, std::uint32_t latestUpdateId)
{
    // Negative progress denotes aux-only messages. Distributed merge output can
    // contain tiles from multiple sync IDs and must retain its delta history.
    return localSession && progress >= 0.0f && isOlderArrasFrame(imageId, latestUpdateId);
}

} // namespace hdMoonray
