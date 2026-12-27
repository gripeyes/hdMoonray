// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace hdMoonray {

inline bool
isOlderArrasFrame(std::uint32_t imageId, std::uint32_t latestUpdateId)
{
    // Serial-number comparison, with fewer than half the IDs in flight.
    const std::uint32_t age = latestUpdateId - imageId;
    return age != 0 && age < (std::uint32_t{1} << 31);
}

// The local sender streams ordered deltas. Only a STARTED snapshot establishes
// the decoder state for a new revision. A newer submission leaves the
// previously decoded revision available while its replacement is rendered.
class ArrasFramePolicy
{
public:
    void setSession(std::string_view session)
    {
        mSession = session;
        mFirstSubmitted.reset();
        mPublished.reset();
    }

    void submitted(std::uint32_t revision)
    {
        if (!mFirstSubmitted) mFirstSubmitted = revision;
    }

    bool accepts(std::string_view session, bool hasImage, bool started,
                 std::uint32_t revision, std::uint32_t snapshot,
                 std::uint32_t latestSubmitted) const
    {
        if (mSession.empty() || session != mSession) return false;
        if (!hasImage) return true; // Active-session aux messages carry stats only.
        if (!mFirstSubmitted ||
            (revision != latestSubmitted && !isOlderArrasFrame(revision, latestSubmitted))) {
            return false;
        }

        if (!mPublished) {
            return started && (revision == *mFirstSubmitted ||
                               isOlderArrasFrame(*mFirstSubmitted, revision));
        }
        if (revision == mPublished->revision) {
            // A skipped or repeated delta cannot be applied to this decoder state.
            return snapshot == mPublished->snapshot + std::uint32_t{1};
        }
        return started && isOlderArrasFrame(mPublished->revision, revision);
    }

    void published(std::uint32_t revision, std::uint32_t snapshot)
    {
        mPublished = Image{revision, snapshot};
    }

private:
    struct Image {
        std::uint32_t revision;
        std::uint32_t snapshot;
    };

    std::string mSession;
    std::optional<std::uint32_t> mFirstSubmitted;
    std::optional<Image> mPublished;
};

} // namespace hdMoonray
