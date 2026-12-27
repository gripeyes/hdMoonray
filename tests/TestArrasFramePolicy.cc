// SPDX-License-Identifier: Apache-2.0

#include "../plugin/hd_moonray/ArrasFramePolicy.h"
#include "../plugin/hd_moonray/ArrasUpdateSlot.h"

#include <cstdlib>
#include <iostream>
#include <limits>

namespace {

void require(bool condition, const char* description)
{
    if (!condition) {
        std::cerr << description << '\n';
        std::exit(1);
    }
}

void testRapidUpdates()
{
    hdMoonray::ArrasFramePolicy policy;
    policy.setSession("first");
    require(!policy.accepts("first", true, true, 0, 0, 0), "No publication before submission");
    policy.submitted(1);
    policy.submitted(2);
    policy.submitted(3);

    require(!policy.accepts("first", true, true, 0, 0, 3), "Reject pre-submission images");
    require(!policy.accepts("first", true, true, 4, 0, 3), "Reject unsent future images");
    require(!policy.accepts("first", true, false, 1, 1, 3), "Wait for the first STARTED");
    require(policy.accepts("first", true, true, 1, 0, 3), "Show the first intermediate image");
    policy.published(1, 0);
    require(!policy.accepts("first", true, true, 1, 0, 3), "Reject repeated snapshots");
    require(!policy.accepts("first", true, false, 1, 2, 3), "Reject a delta with a missing predecessor");
    require(policy.accepts("first", true, false, 1, 1, 3), "Refine the current image during an edit");
    policy.published(1, 1);

    require(!policy.accepts("first", true, false, 2, 1, 3), "A new delta needs its own STARTED");
    require(policy.accepts("first", true, true, 2, 0, 3), "Show a newer intermediate image");
    require(policy.accepts("first", true, false, 1, 2, 3),
            "An accepted STARTED only advances the policy after decoding");
    policy.published(2, 0);
    require(!policy.accepts("first", true, false, 1, 2, 3), "Reject images older than publication");
    require(policy.accepts("first", false, false, 1, 0, 3), "Keep active-session stats");
    require(policy.accepts("first", true, false, 2, 1, 3), "Stats do not alter snapshot sequence");
    require(policy.accepts("first", true, true, 3, 0, 3), "Show the latest requested image");
}

void testSessionReplacement()
{
    hdMoonray::ArrasFramePolicy policy;
    policy.setSession("old");
    policy.submitted(10);
    require(policy.accepts("old", true, true, 10, 0, 10), "Initial session accepts its own image");
    policy.published(10, 0);
    policy.setSession({});
    require(!policy.accepts("old", false, false, 10, 0, 10), "Drop stats from retired sessions");
    require(!policy.accepts("", true, true, 10, 0, 10), "Require a real session ID");

    policy.setSession("new");
    policy.submitted(10);
    require(!policy.accepts("old", true, true, 10, 0, 10), "Session identity outlives reused revisions");
    require(!policy.accepts("old", false, false, 10, 0, 10), "Drop old session aux messages");
    require(policy.accepts("new", true, true, 10, 0, 10), "Replacement can start at a reused revision");
}

void testWrap()
{
    constexpr auto maxId = std::numeric_limits<std::uint32_t>::max();
    hdMoonray::ArrasFramePolicy policy;
    policy.setSession("wrap");
    policy.submitted(maxId);
    policy.submitted(0);
    policy.submitted(1);
    require(policy.accepts("wrap", true, true, maxId, 0, 1), "Accept pre-wrap intermediate revision");
    policy.published(maxId, maxId);
    require(policy.accepts("wrap", true, false, maxId, 0, 1), "Accept wrapped snapshot sequence");
    require(policy.accepts("wrap", true, true, 0, 0, 1), "Accept wrapped revision");
    policy.published(0, 0);
    require(!policy.accepts("wrap", true, true, maxId, 0, 1), "Reject late pre-wrap images");
    require(!policy.accepts("wrap", true, true, std::uint32_t{1} << 31, 0, 1),
            "Reject ambiguous half-range revision");
}


void testCoalescedUpdates()
{
    hdMoonray::ArrasUpdateSlot slot;
    require(!slot.waitingForPublication(), "The first viewport edit can be submitted");

    slot.reserve(1);
    require(slot.waitingForPublication(), "Further edits must stay pending as one update");
    slot.publishedPicture(1);
    require(slot.waitingForPublication(), "A progress-only frame cannot release the submission");
    slot.receivedPicture(0);
    slot.publishedPicture(0);
    require(slot.needsPicture(1), "An older picture cannot release the submission");

    slot.receivedPicture(1);
    require(slot.waitingForPublication(), "Decoded intermediate image still needs a viewport copy");
    require(!slot.needsPicture(1), "The ready picture survives while the viewport is paused");
    slot.publishedPicture(1);
    require(!slot.waitingForPublication(), "Publishing after resume permits the coalesced edit");
    // An empty pending delta reserves no slot, so a final picture already
    // displayed can remain converged and the next real edit can submit.
    require(!slot.waitingForPublication(), "An empty delta leaves the submission slot open");

    slot.reserve(2);
    slot.receivedPicture(2);
    slot.abandon();
    require(!slot.waitingForPublication(), "Reconnect abandons the old in-flight revision");
    slot.reserve(3);
    slot.publishedPicture(2);
    require(slot.needsPicture(3), "A retired revision cannot release the new submission");
    slot.receivedPicture(3);
    slot.publishedPicture(3);
    require(!slot.waitingForPublication(), "The replacement scene can make progress");
}

} // namespace

int main()
{
    testRapidUpdates();
    testSessionReplacement();
    testWrap();
    testCoalescedUpdates();
    return 0;
}
