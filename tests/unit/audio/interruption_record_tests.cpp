// SPDX-License-Identifier: GPL-2.0-or-later

#include "interruption_record.hpp"

#include "require.hpp"

#include <cstdint>

namespace {

using uml::audio::session::Client;
using uml::audio::session::Interrupted;
using uml::audio::session::InterruptionRecord;
using uml::testing::require;

// What the first output's observer and the output itself do when the system
// takes the session: the observer counts the interruption in the notification,
// and the output absorbs it later, on its own thread.
std::uint64_t systemTakesTheSession(InterruptionRecord& record)
{
    return record.posted(Client::playback);
}

// An output made while the other one is interrupted is interrupted as that one
// is: it asks for no session during the interruption.
void anOutputMadeDuringAnInterruptionJoinsIt()
{
    InterruptionRecord record;
    Interrupted first(record, Client::playback);
    const auto number = systemTakesTheSession(record);
    first.began(number);
    require(first.value(), "the first output is interrupted");

    const Interrupted second(record, Client::playbackSecond, Client::playback);
    require(second.value(),
        "an output made during the interruption knows it");
}

// The system's word that an interruption is over reaches an output made after
// that word, which joins the interruption the first output has not dealt with.
// A newer interruption is not over.
void anOutputMadeAfterTheEndJoinsAnInterruptionThatIsOver()
{
    InterruptionRecord record;
    Interrupted first(record, Client::playback);
    first.began(systemTakesTheSession(record));
    require(!first.over(), "no end has come");
    record.ended();
    require(first.value() && first.over(),
        "the first output is interrupted, and the interruption is over");
    const Interrupted second(record, Client::playbackSecond, Client::playback);
    require(second.value() && second.over(),
        "an output made after the end joins it and knows that it is over");

    const auto newer = systemTakesTheSession(record);
    const Interrupted third(record, Client::playbackSecond, Client::playback);
    require(third.value() && !third.over(), "a newer interruption is not over");
    first.began(newer);
    require(!first.over(), "and not for the first output");
}

// The end is read where it is on record, not copied: an output made between the
// beginning and the end learns of it.
void anOutputMadeBeforeTheEndLearnsOfIt()
{
    InterruptionRecord record;
    Interrupted first(record, Client::playback);
    first.began(systemTakesTheSession(record));
    const Interrupted second(record, Client::playbackSecond, Client::playback);
    require(second.value() && !second.over(), "no end has come");
    record.ended();
    require(second.over(), "the output made before the end knows of it");
}

// The knowledge that an interruption is over outlasts the settling, which only
// says that the session was taken back, and is used up by sound.
void theEndIsKeptUntilTheOutputPlays()
{
    InterruptionRecord record;
    Interrupted first(record, Client::playback);
    first.began(systemTakesTheSession(record));
    first.played();
    record.ended();
    require(first.over(), "sound during the interruption uses nothing up");
    first.played();
    require(first.value() && first.over(),
        "nor after its end, while the output has not dealt with it");
    first.settle();
    require(!first.value() && first.over(),
        "the settled output still knows that it is over");
    first.played();
    require(!first.over(), "the output that plays has used it up");
}

// An end that came before any output looked ends what it says it ends, and
// nothing that began after it.
void anOldEndNeverEndsANewerBeginning()
{
    InterruptionRecord record;
    Interrupted first(record, Client::playback);
    const auto older = systemTakesTheSession(record);
    record.ended();
    const auto newer = systemTakesTheSession(record);
    first.began(older);
    require(!first.over(), "the newer interruption is not over");
    first.began(newer);
    require(!first.over(), "also once it has been looked at");
}

// The notification is counted when it is posted, not when the first output
// looks at it: an output made in between still finds the interruption.
void anInterruptionNotYetAbsorbedIsJoinedToo()
{
    InterruptionRecord record;
    Interrupted first(record, Client::playback);
    (void)systemTakesTheSession(record);
    require(!first.value(), "the first output has not looked yet");

    const Interrupted second(record, Client::playbackSecond, Client::playback);
    require(second.value(),
        "the output joins an interruption that is posted and not absorbed");
}

// What the first output has dealt with is over: an output made after it joins
// nothing.
void anOutputMadeAfterTheInterruptionEndedJoinsNothing()
{
    InterruptionRecord record;
    Interrupted first(record, Client::playback);
    first.began(systemTakesTheSession(record));
    first.settle();
    require(!first.value() && !record.open(Client::playback),
        "the first output settled the interruption");

    const Interrupted second(record, Client::playbackSecond, Client::playback);
    require(!second.value(), "an interruption that is over is not joined");
}

// A newer interruption that the first output has not absorbed stays open when
// it settles the older one.
void aNewerInterruptionStaysOpenWhenAnOlderOneIsSettled()
{
    InterruptionRecord record;
    Interrupted first(record, Client::playback);
    first.began(systemTakesTheSession(record));
    // Another app takes the session again before the first output has dealt
    // with the first interruption.
    const auto newer = systemTakesTheSession(record);
    first.settle();
    require(record.open(Client::playback),
        "the interruption posted after the one settled is still open");

    const Interrupted second(record, Client::playbackSecond, Client::playback);
    require(second.value(), "it is joined");
    first.began(newer);
    first.settle();
    require(!record.open(Client::playback));
}

// The first output joins nothing: what it does is what it always did, whatever
// the second one has seen.
void theFirstOutputJoinsNothing()
{
    InterruptionRecord record;
    (void)record.posted(Client::playbackSecond);
    (void)record.posted(Client::playback);
    const Interrupted first(record, Client::playback);
    require(!first.value(),
        "an output made without a reference is not interrupted");
    // And what began before it was made is not its own.
    require(!record.open(Client::playback),
        "the interruptions before the output are not its own");
}

// An output that settles has settled only what it has been told of.
void anOutputSettlesOnlyWhatItHasAbsorbed()
{
    InterruptionRecord record;
    Interrupted first(record, Client::playback);
    first.began(systemTakesTheSession(record));
    const auto unseen = systemTakesTheSession(record);
    first.settle();
    require(record.open(Client::playback));
    first.began(unseen);
    first.settle();
    require(!record.open(Client::playback));
}

} // namespace

int main()
{
    anOutputMadeDuringAnInterruptionJoinsIt();
    anOutputMadeAfterTheEndJoinsAnInterruptionThatIsOver();
    anOutputMadeBeforeTheEndLearnsOfIt();
    theEndIsKeptUntilTheOutputPlays();
    anOldEndNeverEndsANewerBeginning();
    anInterruptionNotYetAbsorbedIsJoinedToo();
    anOutputMadeAfterTheInterruptionEndedJoinsNothing();
    aNewerInterruptionStaysOpenWhenAnOlderOneIsSettled();
    theFirstOutputJoinsNothing();
    anOutputSettlesOnlyWhatItHasAbsorbed();
    return 0;
}
