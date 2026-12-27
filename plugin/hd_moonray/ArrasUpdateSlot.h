// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <optional>

namespace hdMoonray {

// Local viewport updates wait for a rough picture, while the scene owner
// continues to accumulate changes in its authoritative SceneContext.
class ArrasUpdateSlot
{
public:
    bool waitingForPublication() const { return mRevision.has_value(); }

    void reserve(std::uint32_t revision)
    {
        mRevision = revision;
        mPictureReceived = false;
    }

    bool needsPicture(std::uint32_t revision) const
    {
        return mRevision == revision && !mPictureReceived;
    }

    void receivedPicture(std::uint32_t revision)
    {
        if (mRevision == revision) mPictureReceived = true;
    }

    void publishedPicture(std::uint32_t revision)
    {
        if (mRevision == revision && mPictureReceived) abandon();
    }

    void abandon()
    {
        mRevision.reset();
        mPictureReceived = false;
    }

private:
    std::optional<std::uint32_t> mRevision;
    bool mPictureReceived = false;
};

} // namespace hdMoonray
