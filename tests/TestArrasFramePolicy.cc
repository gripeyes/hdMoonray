// SPDX-License-Identifier: Apache-2.0

#include "../plugin/hd_moonray/ArrasFramePolicy.h"

#include <iostream>
#include <limits>

int main()
{
    using hdMoonray::isStaleLocalImage;
    constexpr auto maxId = std::numeric_limits<std::uint32_t>::max();
    if (!isStaleLocalImage(true, 0.0f, 4, 5) ||
        !isStaleLocalImage(true, 1.0f, 4, 5) ||
         isStaleLocalImage(true, 0.0f, 5, 5) ||
         isStaleLocalImage(true, 0.5f, 6, 5) ||
         isStaleLocalImage(true, -1.0f, 0, 5) ||
         isStaleLocalImage(false, 0.5f, 4, 5) ||
        !isStaleLocalImage(true, 0.5f, maxId, 0) ||
         isStaleLocalImage(true, 0.5f, 0, maxId)) {
        std::cerr << "Incorrect Arras stale-image classification\n";
        return 1;
    }
    return 0;
}
