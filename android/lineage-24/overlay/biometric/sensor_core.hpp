// SPDX-License-Identifier: Apache-2.0
//
// What the fingerprint sensor decides, with every outside thing behind a port:
// the framework's session callbacks (Events), KeyMint's two token calls
// (Tokens), the host's approval (Host), the timers (Timers), the clock, the
// random source and the record store. Every method runs on the one worker
// thread (worker.hpp), so nothing here is locked, and every answer that comes
// back from a port carries the generation of the operation that asked, so an
// answer that arrives after the operation was cancelled, replaced or timed out
// changes nothing.
//
// One session is open at a time. One operation runs in it at a time: the
// framework starts the next one after the terminal callback of the last. An
// enrolment is: the challenge the proof carries is one this sensor issued and
// has not revoked or expired, KeyMint verifies the password token against it,
// progress (new template id, one remaining) is reported at once, because
// Settings' find-sensor screen cancels on the first progress and enrols again
// with the same proof, then the host is asked, and only a match commits the
// record. An authentication asks the host and, on a match, has KeyMint mint
// the fingerprint token. Failures are counted and persisted before they are
// reported; the fifth, tenth and fifteenth end in a timed lockout of five
// minutes and the twentieth in a permanent one, which only a verified password
// token clears.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "biometric_wire.hpp"
#include "fp_store.hpp"

namespace andarium::biometric {
inline constexpr int32_t type_password = 1;
inline constexpr int32_t type_fingerprint = 2;
inline constexpr int64_t challenge_lifetime_ms = 10 * 60 * 1000;
inline constexpr int64_t attempt_timeout_ms = 60 * 1000;
inline constexpr int64_t timed_lockout_ms = 300 * 1000;
inline constexpr int64_t lockout_retry_ms = 5 * 1000;
inline constexpr uint32_t permanent_lockout_failures = 20;
inline constexpr uint32_t timed_lockout_every = 5;
inline constexpr std::size_t max_challenges = 8;

enum class Err { hw_unavailable, unable_to_process, timeout, canceled, unable_to_remove };

struct AuthToken {
    int64_t challenge = 0;
    int64_t user_id = 0;
    int64_t authenticator_id = 0;
    int32_t authenticator_type = 0;
    int64_t timestamp_ms = 0;
    std::vector<uint8_t> mac;
};

// The session callback of the framework. Called on the worker thread only.
class Events {
public:
    virtual ~Events() = default;
    virtual void challenge_generated(int64_t challenge) = 0;
    virtual void challenge_revoked(int64_t challenge) = 0;
    virtual void error(Err error) = 0;
    virtual void enrollment_progress(int32_t template_id, int32_t remaining) = 0;
    virtual void authentication_succeeded(int32_t template_id, const AuthToken& token) = 0;
    virtual void authentication_failed() = 0;
    virtual void lockout_timed(int64_t milliseconds) = 0;
    virtual void lockout_permanent() = 0;
    virtual void lockout_cleared() = 0;
    virtual void enrollments_enumerated(const std::vector<int32_t>& ids) = 0;
    virtual void enrollments_removed(const std::vector<int32_t>& ids) = 0;
    virtual void authenticator_id_retrieved(int64_t id) = 0;
    virtual void authenticator_id_invalidated(int64_t id) = 0;
    virtual void session_closed() = 0;
};

// KeyMint's two private calls. Each `done` runs exactly once, on the worker
// thread: with the answer, or with nothing when the call failed or was
// abandoned.
class Tokens {
public:
    virtual ~Tokens() = default;
    // The secure user id of a valid password token for this challenge.
    virtual void verify(const AuthToken& token, int64_t expected_challenge,
                        std::function<void(std::optional<int64_t>)> done) = 0;
    virtual void mint(int64_t sid, int64_t authenticator_id, int64_t operation_id,
                      std::function<void(std::optional<AuthToken>)> done) = 0;
};

// The host's approval. A request number is returned (zero: no request could be
// sent); the answer arrives as Sensor::host_result.
class Host {
public:
    virtual ~Host() = default;
    virtual bool ready() = 0;
    virtual uint64_t enrol(uint32_t user, uint32_t template_id, const Secret& nonce) = 0;
    virtual uint64_t auth(uint32_t user, uint32_t template_id, const Secret& nonce, const Secret& tag) = 0;
    virtual void cancel(uint64_t number) = 0;
};

class Timers {
public:
    virtual ~Timers() = default;
    virtual uint64_t after(int64_t milliseconds, std::function<void()> task) = 0;
    virtual void cancel(uint64_t id) = 0;
};

class Clock {
public:
    virtual ~Clock() = default;
    virtual int64_t boottime_ms() = 0;
};

class Random {
public:
    virtual ~Random() = default;
    virtual void fill(uint8_t* bytes, std::size_t size) = 0;
};

struct Env {
    Store& store;
    Host& host;
    Tokens& tokens;
    Timers& timers;
    Clock& clock;
    Random& random;
};

class Sensor {
public:
    explicit Sensor(Env env) : env_(env) {}

    // The one session. A session still open when another is opened is dropped without a callback.
    void open_session(uint64_t id, int user, std::shared_ptr<Events> events) {
        abort_operation();
        session_ = Session{id, user, std::move(events)};
    }

    // The framework closes the session; the callback is told even when the session was replaced.
    void close_session(uint64_t id, Events& events) {
        if (session_ && session_->id == id) {
            abort_operation();
            session_.reset();
        }
        events.session_closed();
    }

    // The framework's process died, or the session's callback did.
    void session_died(uint64_t id) {
        if (session_ && session_->id == id) {
            abort_operation();
            session_.reset();
        }
    }

    void generate_challenge(uint64_t id) {
        Session* session = current(id);
        if (!session) return;
        auto& challenges = users_[session->user].challenges;
        prune(challenges);
        if (challenges.size() >= max_challenges) challenges.erase(challenges.begin());
        int64_t value;
        do {
            value = random_nonzero_i64();
        } while (is_live(challenges, value));
        challenges.push_back({value, env_.clock.boottime_ms() + challenge_lifetime_ms});
        session->events->challenge_generated(value);
    }

    void revoke_challenge(uint64_t id, int64_t challenge) {
        Session* session = current(id);
        if (!session) return;
        auto& challenges = users_[session->user].challenges;
        for (auto it = challenges.begin(); it != challenges.end(); ++it) {
            if (it->value == challenge) {
                challenges.erase(it);
                break;
            }
        }
        session->events->challenge_revoked(challenge);
    }

    void enroll(uint64_t id, uint64_t seq, const AuthToken& hat) {
        Session* session = current(id);
        if (!session || !begin(*session, Op::Kind::enrol, seq)) return;
        UserData& data = user_data(session->user);
        if (data.presence != Presence::absent || !env_.host.ready() || hat.challenge == 0 ||
            !live_challenge(data, hat.challenge)) {
            fail(Err::unable_to_process);
            return;
        }
        op_.challenge = hat.challenge;
        const uint64_t generation = op_.generation;
        env_.tokens.verify(hat, hat.challenge, [this, generation](std::optional<int64_t> sid) {
            enrol_verified(generation, sid);
        });
    }

    void authenticate(uint64_t id, uint64_t seq, int64_t operation_id) {
        Session* session = current(id);
        if (!session || !begin(*session, Op::Kind::auth, seq)) return;
        UserData& data = user_data(session->user);
        if (data.presence != Presence::present) {
            fail(Err::unable_to_process);
            return;
        }
        if (data.record.lockout == LockoutKind::permanent) {
            session->events->lockout_permanent();
            end_operation();
            return;
        }
        if (data.record.lockout == LockoutKind::timed) {
            const int64_t left = data.lockout_expiry - env_.clock.boottime_ms();
            if (left > 0) {
                session->events->lockout_timed(left);
                end_operation();
                return;
            }
            // The penalty is over and its timer has not run yet: clear it on the disk, as the timer would.
            cancel_lockout_timer(data);
            lockout_timer_fired(session->user);
            if (data.record.lockout == LockoutKind::timed) {
                session->events->lockout_timed(lockout_retry_ms);
                end_operation();
                return;
            }
        }
        if (!env_.host.ready()) {
            fail(Err::unable_to_process);
            return;
        }
        op_.operation_id = operation_id;
        ask_host_to_authenticate(data);
    }

    // Holds until it is cancelled: no sheet and no match.
    void detect_interaction(uint64_t id, uint64_t seq) {
        Session* session = current(id);
        if (!session) return;
        begin(*session, Op::Kind::detect, seq);
    }

    void enumerate_enrollments(uint64_t id) {
        Session* session = current(id);
        if (!session) return;
        users_[session->user].stale = true;
        const UserData& data = user_data(session->user);
        if (data.presence == Presence::unreadable) {
            session->events->error(Err::unable_to_process);
        } else if (data.presence == Presence::present) {
            session->events->enrollments_enumerated({data.record.template_id});
        } else {
            session->events->enrollments_enumerated({});
        }
    }

    void remove_enrollments(uint64_t id, const std::vector<int32_t>& ids) {
        Session* session = current(id);
        if (!session) return;
        UserData& data = user_data(session->user);
        if (data.presence == Presence::unreadable) {
            session->events->error(Err::unable_to_remove);
            return;
        }
        bool selected = false;
        for (int32_t template_id : ids) selected = selected || (data.presence == Presence::present && template_id == data.record.template_id);
        if (selected) {
            if (!env_.store.remove(session->user)) {
                data.stale = true;
                session->events->error(Err::unable_to_remove);
                return;
            }
            data.presence = Presence::absent;
            data.record = {};
            cancel_lockout_timer(data);
        }
        session->events->enrollments_removed(ids);
    }

    void get_authenticator_id(uint64_t id) {
        Session* session = current(id);
        if (!session) return;
        const UserData& data = user_data(session->user);
        if (data.presence == Presence::unreadable) {
            session->events->error(Err::unable_to_process);
            return;
        }
        session->events->authenticator_id_retrieved(data.presence == Presence::present ? data.record.authenticator_id : 0);
    }

    // A new authenticator id keeps the template and ends the keys bound to the old one.
    void invalidate_authenticator_id(uint64_t id) {
        Session* session = current(id);
        if (!session) return;
        UserData& data = user_data(session->user);
        if (data.presence == Presence::unreadable) {
            session->events->error(Err::unable_to_process);
            return;
        }
        if (data.presence == Presence::absent) {
            session->events->authenticator_id_invalidated(0);
            return;
        }
        Record record = data.record;
        record.authenticator_id = random_nonzero_i64();
        if (!save(session->user, data, record)) {
            session->events->error(Err::unable_to_process);
            return;
        }
        session->events->authenticator_id_invalidated(record.authenticator_id);
    }

    // The proof is a password token for challenge zero under the record's secure user id.
    void reset_lockout(uint64_t id, const AuthToken& hat) {
        Session* session = current(id);
        if (!session || !begin(*session, Op::Kind::reset, 0)) return;
        const uint64_t generation = op_.generation;
        env_.tokens.verify(hat, 0, [this, generation](std::optional<int64_t> sid) {
            reset_verified(generation, sid);
        });
    }

    // The cancellation signal of operation `seq`: it ends that operation and no other.
    void cancel(uint64_t id, uint64_t seq) {
        Session* session = current(id);
        if (!session || op_.kind == Op::Kind::none || op_.kind == Op::Kind::reset || op_.seq != seq) return;
        abort_operation();
        session->events->error(Err::canceled);
    }

    // The host answered request `number`.
    void host_result(uint64_t number, Outcome outcome, const std::optional<Secret>& tag) {
        if (op_.host_number == 0 || op_.host_number != number) return;
        env_.timers.cancel(op_.timer);
        op_.timer = 0;
        op_.host_number = 0;
        if (op_.kind == Op::Kind::enrol) {
            enrol_answered(outcome, tag);
        } else if (op_.kind == Op::Kind::auth) {
            auth_answered(outcome);
        }
    }

    // The link ended: the request in flight fails, and no later one is sent.
    void host_lost() {
        if (op_.host_number == 0) return;
        op_.host_number = 0;
        fail(Err::hw_unavailable);
    }

private:
    struct Challenge {
        int64_t value;
        int64_t expiry;
    };
    struct UserData {
        bool loaded = false;
        bool stale = false;
        Presence presence = Presence::absent;
        Record record;
        int64_t lockout_expiry = 0;
        uint64_t lockout_timer = 0;
        std::vector<Challenge> challenges;
    };
    struct Session {
        uint64_t id;
        int user;
        std::shared_ptr<Events> events;
    };
    struct Op {
        enum class Kind { none, enrol, auth, detect, reset } kind = Kind::none;
        uint64_t seq = 0;
        uint64_t generation = 0;
        uint64_t host_number = 0;
        uint64_t timer = 0;
        int64_t challenge = 0;
        int64_t operation_id = 0;
        int64_t sid = 0;
        int32_t template_id = 0;
        Secret nonce{};
    };

    Session* current(uint64_t id) { return session_ && session_->id == id ? &*session_ : nullptr; }

    int64_t random_nonzero_i64() {
        for (;;) {
            uint8_t bytes[8];
            env_.random.fill(bytes, sizeof(bytes));
            const int64_t value = int64_t(detail::get64(bytes));
            if (value != 0) return value;
        }
    }

    int32_t random_positive_i32() {
        for (;;) {
            uint8_t bytes[4];
            env_.random.fill(bytes, sizeof(bytes));
            const int32_t value = int32_t(detail::get32(bytes) & 0x7fffffffu);
            if (value > 0) return value;
        }
    }

    static bool is_live(const std::vector<Challenge>& challenges, int64_t value) {
        for (const auto& challenge : challenges) {
            if (challenge.value == value) return true;
        }
        return false;
    }

    void prune(std::vector<Challenge>& challenges) {
        const int64_t now = env_.clock.boottime_ms();
        std::erase_if(challenges, [now](const Challenge& challenge) { return challenge.expiry <= now; });
    }

    bool live_challenge(UserData& data, int64_t value) {
        prune(data.challenges);
        return is_live(data.challenges, value);
    }

    // The user's record, loaded from disk when it was never loaded or a write left its state unknown.
    UserData& user_data(int user) {
        UserData& data = users_[user];
        if (data.loaded && !data.stale) return data;
        const Loaded loaded = env_.store.load(user);
        data.loaded = true;
        data.stale = false;
        data.presence = loaded.presence;
        data.record = loaded.presence == Presence::present ? loaded.record : Record{};
        if (data.presence == Presence::present && data.record.lockout == LockoutKind::timed) {
            // A penalty still pending starts again after a restart.
            if (data.lockout_timer == 0) arm_lockout_timer(user, data, env_.clock.boottime_ms() + timed_lockout_ms);
        } else {
            cancel_lockout_timer(data);
        }
        return data;
    }

    bool save(int user, UserData& data, const Record& record) {
        if (!env_.store.save(user, record)) {
            data.stale = true;
            return false;
        }
        data.presence = Presence::present;
        data.record = record;
        return true;
    }

    void arm_lockout_timer(int user, UserData& data, int64_t expiry) {
        env_.timers.cancel(data.lockout_timer);
        data.lockout_expiry = expiry;
        const int64_t wait = expiry - env_.clock.boottime_ms();
        data.lockout_timer = env_.timers.after(wait, [this, user] { lockout_timer_fired(user); });
    }

    void cancel_lockout_timer(UserData& data) {
        if (data.lockout_timer != 0) env_.timers.cancel(data.lockout_timer);
        data.lockout_timer = 0;
    }

    // The penalty is over: the clear is persisted before the framework hears of it.
    void lockout_timer_fired(int user) {
        UserData& data = users_[user];
        data.lockout_timer = 0;
        if (data.presence != Presence::present || data.record.lockout != LockoutKind::timed) return;
        const int64_t now = env_.clock.boottime_ms();
        if (now < data.lockout_expiry) {
            arm_lockout_timer(user, data, data.lockout_expiry);
            return;
        }
        Record record = data.record;
        record.lockout = LockoutKind::none;
        if (!save(user, data, record)) {
            // The record keeps its penalty until the clear is on the disk.
            data.lockout_expiry = now + lockout_retry_ms;
            data.lockout_timer = env_.timers.after(lockout_retry_ms, [this, user] { lockout_timer_fired(user); });
            return;
        }
        if (session_ && session_->user == user) session_->events->lockout_cleared();
    }

    // Starts operation `kind` in the session; false (and the framework told) when one is running.
    bool begin(Session& session, Op::Kind kind, uint64_t seq) {
        if (op_.kind != Op::Kind::none) {
            session.events->error(Err::unable_to_process);
            return false;
        }
        op_ = Op{};
        op_.kind = kind;
        op_.seq = seq;
        op_.generation = ++generation_;
        return true;
    }

    // Ends the running operation without a word to the framework.
    void abort_operation() {
        if (op_.host_number != 0) env_.host.cancel(op_.host_number);
        end_operation();
    }

    void end_operation() {
        if (op_.timer != 0) env_.timers.cancel(op_.timer);
        op_ = Op{};
    }

    void fail(Err error) {
        if (op_.host_number != 0) env_.host.cancel(op_.host_number);
        end_operation();
        if (session_) session_->events->error(error);
    }

    bool running(uint64_t generation, Op::Kind kind) const {
        return session_ && op_.kind == kind && op_.generation == generation;
    }

    void arm_attempt_timer() {
        const uint64_t generation = op_.generation;
        op_.timer = env_.timers.after(attempt_timeout_ms, [this, generation] { attempt_timed_out(generation); });
    }

    void attempt_timed_out(uint64_t generation) {
        if (!session_ || op_.generation != generation || op_.host_number == 0) return;
        op_.timer = 0;
        fail(Err::timeout);
    }

    void enrol_verified(uint64_t generation, std::optional<int64_t> sid) {
        if (!running(generation, Op::Kind::enrol)) return;
        UserData& data = user_data(session_->user);
        if (!sid || *sid == 0 || data.presence != Presence::absent || !live_challenge(data, op_.challenge) ||
            !env_.host.ready()) {
            fail(Err::unable_to_process);
            return;
        }
        op_.sid = *sid;
        op_.template_id = random_positive_i32();
        env_.random.fill(op_.nonce.data(), op_.nonce.size());
        // Before the host is asked: a screen that cancels on the first progress costs the host nothing.
        session_->events->enrollment_progress(op_.template_id, 1);
        op_.host_number = env_.host.enrol(uint32_t(session_->user), uint32_t(op_.template_id), op_.nonce);
        if (op_.host_number == 0) {
            fail(Err::hw_unavailable);
            return;
        }
        arm_attempt_timer();
    }

    void enrol_answered(Outcome outcome, const std::optional<Secret>& tag) {
        switch (outcome) {
            case Outcome::match:
                break;
            case Outcome::cancel:
                fail(Err::canceled);
                return;
            case Outcome::timeout:
                fail(Err::timeout);
                return;
            default:
                fail(Err::unable_to_process);
                return;
        }
        const int user = session_->user;
        UserData& data = user_data(user);
        // The proof must still stand, and the record must still be absent, when the match commits.
        if (!tag || data.presence != Presence::absent || !live_challenge(data, op_.challenge)) {
            fail(Err::unable_to_process);
            return;
        }
        Record record;
        record.sid = uint64_t(op_.sid);
        record.template_id = op_.template_id;
        record.authenticator_id = random_nonzero_i64();
        record.nonce = op_.nonce;
        record.tag = *tag;
        const int32_t template_id = op_.template_id;
        if (!save(user, data, record)) {
            fail(Err::unable_to_process);
            return;
        }
        end_operation();
        session_->events->enrollment_progress(template_id, 0);
    }

    void ask_host_to_authenticate(UserData& data) {
        op_.host_number = env_.host.auth(uint32_t(session_->user), uint32_t(data.record.template_id), data.record.nonce,
                                         data.record.tag);
        if (op_.host_number == 0) {
            fail(Err::hw_unavailable);
            return;
        }
        arm_attempt_timer();
    }

    void auth_answered(Outcome outcome) {
        switch (outcome) {
            case Outcome::match: {
                const UserData& data = user_data(session_->user);
                if (data.presence != Presence::present) {
                    fail(Err::unable_to_process);
                    return;
                }
                const uint64_t generation = op_.generation;
                // Held in the operation until KeyMint answers; the host's request is over.
                env_.tokens.mint(int64_t(data.record.sid), data.record.authenticator_id, op_.operation_id,
                                 [this, generation, template_id = data.record.template_id](std::optional<AuthToken> token) {
                                     minted(generation, template_id, std::move(token));
                                 });
                return;
            }
            case Outcome::miss:
                failed_attempt();
                return;
            case Outcome::cancel:
                fail(Err::canceled);
                return;
            case Outcome::timeout:
                fail(Err::timeout);
                return;
            default:
                fail(Err::unable_to_process);
                return;
        }
    }

    // A miss counts once and is persisted before it is reported; a write error denies.
    void failed_attempt() {
        const int user = session_->user;
        UserData& data = user_data(user);
        if (data.presence != Presence::present) {
            fail(Err::unable_to_process);
            return;
        }
        Record record = data.record;
        record.failures++;
        LockoutKind kind = LockoutKind::none;
        if (record.failures >= permanent_lockout_failures) {
            kind = LockoutKind::permanent;
        } else if (record.failures % timed_lockout_every == 0) {
            kind = LockoutKind::timed;
        }
        record.lockout = kind;
        if (!save(user, data, record)) {
            fail(Err::unable_to_process);
            return;
        }
        if (kind == LockoutKind::permanent) {
            end_operation();
            session_->events->lockout_permanent();
        } else if (kind == LockoutKind::timed) {
            arm_lockout_timer(user, data, env_.clock.boottime_ms() + timed_lockout_ms);
            end_operation();
            session_->events->lockout_timed(timed_lockout_ms);
        } else {
            session_->events->authentication_failed();
            // The operation goes on: the host is asked again, with a new request number.
            if (running(op_.generation, Op::Kind::auth)) ask_host_to_authenticate(data);
        }
    }

    void minted(uint64_t generation, int32_t template_id, std::optional<AuthToken> token) {
        if (!running(generation, Op::Kind::auth)) return;
        const int user = session_->user;
        UserData& data = user_data(user);
        // The record must be the one the match was for.
        if (!token || data.presence != Presence::present || data.record.template_id != template_id) {
            fail(Err::unable_to_process);
            return;
        }
        if (data.record.failures != 0 || data.record.lockout != LockoutKind::none) {
            Record record = data.record;
            record.failures = 0;
            record.lockout = LockoutKind::none;
            if (!save(user, data, record)) {
                fail(Err::unable_to_process);
                return;
            }
            cancel_lockout_timer(data);
        }
        end_operation();
        session_->events->authentication_succeeded(template_id, *token);
    }

    void reset_verified(uint64_t generation, std::optional<int64_t> sid) {
        if (!running(generation, Op::Kind::reset)) return;
        const int user = session_->user;
        UserData& data = user_data(user);
        if (!sid || *sid == 0 || data.presence == Presence::unreadable ||
            (data.presence == Presence::present && uint64_t(*sid) != data.record.sid)) {
            fail(Err::unable_to_process);
            return;
        }
        if (data.presence == Presence::present && (data.record.failures != 0 || data.record.lockout != LockoutKind::none)) {
            Record record = data.record;
            record.failures = 0;
            record.lockout = LockoutKind::none;
            // The clear is on the disk before the framework hears of it.
            if (!save(user, data, record)) {
                fail(Err::unable_to_process);
                return;
            }
            cancel_lockout_timer(data);
        }
        end_operation();
        session_->events->lockout_cleared();
    }

    Env env_;
    std::optional<Session> session_;
    Op op_;
    uint64_t generation_ = 0;
    std::map<int, UserData> users_;
};
}  // namespace andarium::biometric
