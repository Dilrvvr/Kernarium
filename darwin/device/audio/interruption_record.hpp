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
 * looked at it. An output settles the interruptions it has dealt with (the
 * system gave the session back, or nobody plays any more). A client has an
 * interruption open while it has counted more than its output has settled.
 * For any thread. */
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
        auto& done = settled_[slot(client)];
        auto seen = done.load(std::memory_order_acquire);
        while (seen < through &&
            !done.compare_exchange_weak(
                seen, through, std::memory_order_acq_rel)) {
        }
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

    std::array<std::atomic<std::uint64_t>, clients> posted_ {};
    std::array<std::atomic<std::uint64_t>, clients> settled_ {};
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
 * is over. An output with no reference joins nothing, and what began before
 * it was made is not its own. */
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
    }

    [[nodiscard]] bool value() const noexcept { return value_; }
    operator bool() const noexcept { return value_; }

    /* An interruption begins: the number its notification was given. */
    void began(std::uint64_t number) noexcept
    {
        value_ = true;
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
};

} // namespace uml::audio::session
