// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "audio_session.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace uml::audio::session {

/* The interruptions the system has put the audio session in, as every
 * playback output can read them. An output learns of an interruption from its
 * own observer of the system's notifications, so one made while another app
 * holds the session never heard it begin; the record is where it finds out.
 *
 * Each client's observer counts the interruptions it saw begin, in the
 * notification itself, so a beginning is on record before any output has
 * looked at it, and notes there that the system said one is over, so that the
 * two are on record in the order the system said them. An output settles the
 * interruptions it has dealt with (the system gave the session back, or nobody
 * plays any more). A client has an
 * interruption open while it has counted more than its output has settled.
 * An open one may already be over by the system's word, which an output may
 * wait out (an app plays on). For any thread. */
class InterruptionRecord final {
public:
    static constexpr std::size_t clients = 3;

    /* The client's observer saw an interruption begin: its number. */
    [[nodiscard]] std::uint64_t posted(Client client) noexcept
    {
        return posted_[slot(client)].fetch_add(
                   1, std::memory_order_acq_rel) + 1U;
    }

    /* How many interruptions the client's observer has counted. */
    [[nodiscard]] std::uint64_t count(Client client) const noexcept
    {
        return posted_[slot(client)].load(std::memory_order_acquire);
    }

    /* The client's output has dealt with the interruptions up to `through`. */
    void settled(Client client, std::uint64_t through) noexcept
    {
        raise(settled_[slot(client)], through);
    }

    /* The system said that an interruption is over: said by the observer in
     * the notification itself, it covers every beginning counted so far, for
     * every client, and none that is counted later. */
    void ended() noexcept
    {
        for (std::size_t index = 0; index < clients; ++index)
            raise(ended_[index],
                posted_[index].load(std::memory_order_acquire));
    }

    /* Whether it said so of every interruption the client has counted. */
    [[nodiscard]] bool over(Client client) const noexcept
    {
        return ended_[slot(client)].load(std::memory_order_acquire) >=
            count(client);
    }

    /* Whether the client has counted an interruption its output has not
     * settled. */
    [[nodiscard]] bool open(Client client) const noexcept
    {
        return count(client) >
            settled_[slot(client)].load(std::memory_order_acquire);
    }

private:
    [[nodiscard]] static constexpr std::size_t slot(Client client) noexcept
    {
        return static_cast<std::size_t>(client);
    }

    static void raise(
        std::atomic<std::uint64_t>& value, std::uint64_t through) noexcept
    {
        auto seen = value.load(std::memory_order_acquire);
        while (seen < through &&
            !value.compare_exchange_weak(
                seen, through, std::memory_order_acq_rel)) {
        }
    }

    std::array<std::atomic<std::uint64_t>, clients> posted_ {};
    std::array<std::atomic<std::uint64_t>, clients> settled_ {};
    std::array<std::atomic<std::uint64_t>, clients> ended_ {};
};

/* The process's record. */
[[nodiscard]] inline InterruptionRecord& interruptions() noexcept
{
    static InterruptionRecord record;
    return record;
}

/* An output's memory of whether the system has the audio session. Every call
 * is for the thread that owns the output.
 *
 * An output made while the output of `reference` is interrupted joins that
 * interruption, as one that was there when it began would have: it asks for
 * no session until the system, or the end of the other app's audio, says it
 * is over, and it reads the record for what the system said of it. An output
 * with no reference joins nothing, and what began before it was made is not
 * its own. */
class Interrupted final {
public:
    Interrupted(InterruptionRecord& record, Client client,
        std::optional<Client> reference = {}) noexcept
        : record_(record)
        , client_(client)
        , through_(record.count(client))
    {
        record_.settled(client_, through_);
        value_ = reference && record_.open(*reference);
        if (value_)
            waitsOn_ = reference;
    }

    [[nodiscard]] bool value() const noexcept { return value_; }
    operator bool() const noexcept { return value_; }

    /* Whether the system has said that the last interruption this output knows
     * of is over, and the output has not dealt with it and played since. It
     * stays so while the output has the session and not yet its sound. */
    [[nodiscard]] bool over() const noexcept
    {
        return waitsOn_ && record_.over(*waitsOn_);
    }

    /* The output plays: an end it could read is used up, if the interruption
     * has been dealt with (settle()). Until then nothing the output does uses
     * it up, though it may look as if it played: a thread that was starting
     * the engine when the interruption began has not handed it back. */
    void played() noexcept
    {
        if (!value_ && over())
            waitsOn_.reset();
    }

    /* An interruption begins: the number its notification was given. */
    void began(std::uint64_t number) noexcept
    {
        value_ = true;
        waitsOn_ = client_;
        through_ = std::max(through_, number);
    }

    /* The session is the output's again, or the output ends its wait for it:
     * what began so far is dealt with. */
    void settle() noexcept
    {
        if (!value_)
            return;
        value_ = false;
        record_.settled(client_, through_);
    }

private:
    InterruptionRecord& record_;
    Client client_;
    std::uint64_t through_;
    bool value_ {};
    // Whose count of beginnings the output's last interruption is in.
    std::optional<Client> waitsOn_;
};

} // namespace uml::audio::session
