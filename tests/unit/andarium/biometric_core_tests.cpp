// SPDX-License-Identifier: GPL-2.0-or-later
//
// What the fingerprint sensor decides (overlay/biometric/sensor_core.hpp), with
// the framework's callback, KeyMint, the host, the timers and the disk behind
// fakes: the challenge rules, the order of an enrolment, what an authentication
// asks of the host and of KeyMint, the lockout ladder and its persistence, a
// host that is gone or silent, a record that cannot be read or written, and an
// operation that is cancelled while an answer is on its way.
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "biometric_fakes.hpp"
#include "require.hpp"
#include "sensor_core.hpp"

using namespace andarium::biometric;
using namespace andarium::biometric::testing;
using uml::testing::require;

namespace {
constexpr int user = 10;
constexpr uint64_t session_id = 1;

const char* name_of(Err error) {
    switch (error) {
    case Err::hw_unavailable:
        return "hw_unavailable";
    case Err::unable_to_process:
        return "unable_to_process";
    case Err::timeout:
        return "timeout";
    case Err::canceled:
        return "canceled";
    case Err::unable_to_remove:
        return "unable_to_remove";
    }
    return "?";
}

struct Recorder final : Events {
    std::vector<std::string> log;
    int64_t last_challenge = 0;
    int32_t last_template = 0;
    int64_t last_authenticator = 0;
    std::optional<AuthToken> last_token;
    std::function<void()> on_failed;

    void challenge_generated(int64_t challenge) override {
        last_challenge = challenge;
        log.push_back("challenge");
    }
    void challenge_revoked(int64_t) override {
        log.push_back("revoked");
    }
    void error(Err error) override {
        log.push_back(std::string("error:") + name_of(error));
    }
    void enrollment_progress(int32_t template_id, int32_t remaining) override {
        last_template = template_id;
        log.push_back("progress:" + std::to_string(remaining));
    }
    void authentication_succeeded(int32_t template_id, const AuthToken& token) override {
        last_template = template_id;
        last_token = token;
        log.push_back("success");
    }
    void authentication_failed() override {
        log.push_back("failed");
        if (on_failed)
            on_failed();
    }
    void lockout_timed(int64_t milliseconds) override {
        log.push_back("lockout_timed:" + std::to_string(milliseconds));
    }
    void lockout_permanent() override {
        log.push_back("lockout_permanent");
    }
    void lockout_cleared() override {
        log.push_back("lockout_cleared");
    }
    void enrollments_enumerated(const std::vector<int32_t>& ids) override {
        log.push_back("enumerated:" + std::to_string(ids.size()));
        if (!ids.empty())
            last_template = ids[0];
    }
    void enrollments_removed(const std::vector<int32_t>& ids) override {
        log.push_back("removed:" + std::to_string(ids.size()));
    }
    void authenticator_id_retrieved(int64_t id) override {
        last_authenticator = id;
        log.push_back("authenticator_id");
    }
    void authenticator_id_invalidated(int64_t id) override {
        last_authenticator = id;
        log.push_back("authenticator_id_invalidated");
    }
    void session_closed() override {
        log.push_back("closed");
    }

    std::size_t count(const std::string& entry) const {
        std::size_t n = 0;
        for (const auto& line : log)
            n += line == entry;
        return n;
    }
    std::string last() const {
        return log.empty() ? "" : log.back();
    }
    void clear() {
        log.clear();
    }
};

struct FakeTokens final : Tokens {
    struct Verify {
        AuthToken token;
        int64_t challenge;
        std::function<void(std::optional<int64_t>)> done;
    };
    struct Mint {
        int64_t sid, authenticator_id, operation_id;
        std::function<void(std::optional<AuthToken>)> done;
    };
    std::vector<Verify> verifies;
    std::vector<Mint> mints;

    void verify(const AuthToken& token, int64_t expected,
        std::function<void(std::optional<int64_t>)> done) override {
        verifies.push_back({token, expected, std::move(done)});
    }
    void mint(int64_t sid, int64_t authenticator_id, int64_t operation_id,
        std::function<void(std::optional<AuthToken>)> done) override {
        mints.push_back({sid, authenticator_id, operation_id, std::move(done)});
    }
    // Answers the latest call.
    void answer_verify(std::optional<int64_t> sid) {
        require(!verifies.empty(), "a verify is waiting");
        auto done = std::move(verifies.back().done);
        done(sid);
    }
    void answer_mint(std::optional<AuthToken> token) {
        require(!mints.empty(), "a mint is waiting");
        auto done = std::move(mints.back().done);
        done(std::move(token));
    }
};

struct FakeHost final : Host {
    struct Request {
        uint64_t number;
        uint32_t user, template_id;
        Secret nonce, tag;
        bool is_enrol;
    };
    bool ready_flag = true;
    bool can_send = true;
    uint64_t next = 1;
    std::vector<Request> requests;
    std::vector<uint64_t> cancelled;

    bool ready() override {
        return ready_flag;
    }
    uint64_t enrol(uint32_t u, uint32_t t, const Secret& nonce) override {
        if (!can_send)
            return 0;
        requests.push_back({next, u, t, nonce, {}, true});
        return next++;
    }
    uint64_t auth(uint32_t u, uint32_t t, const Secret& nonce, const Secret& tag) override {
        if (!can_send)
            return 0;
        requests.push_back({next, u, t, nonce, tag, false});
        return next++;
    }
    void cancel(uint64_t number) override {
        cancelled.push_back(number);
    }
    uint64_t last() const {
        return requests.empty() ? 0 : requests.back().number;
    }
};

Secret tag_of(uint8_t seed) {
    Secret tag;
    for (std::size_t i = 0; i < tag.size(); i++)
        tag[i] = uint8_t(seed + i);
    return tag;
}

struct Rig {
    MemoryFiles files;
    Store store{files, "/data/vendor_de"};
    FakeHost host;
    FakeTokens tokens;
    FakeClock clock;
    FakeRandom random;
    std::unique_ptr<Sensor> sensor;
    std::shared_ptr<Recorder> events = std::make_shared<Recorder>();
    uint64_t seq = 0;

    Rig() {
        restart();
    }

    // A new process over the same disk, with a session open for `user`.
    void restart() {
        clock.clear();
        sensor = std::make_unique<Sensor>(Env{store, host, tokens, clock, clock, random});
        sensor->open_session(session_id, user, events);
        tokens = {};
        host.requests.clear();
        host.cancelled.clear();
        events->clear();
    }

    int64_t new_challenge() {
        sensor->generate_challenge(session_id);
        return events->last_challenge;
    }
    AuthToken proof(int64_t challenge) {
        AuthToken token;
        token.challenge = challenge;
        token.user_id = 77;
        token.authenticator_type = type_password;
        return token;
    }

    // Starts an enrolment up to the host's request; returns its request number.
    uint64_t begin_enrolment(int64_t sid = 77) {
        const int64_t challenge = new_challenge();
        sensor->enroll(session_id, ++seq, proof(challenge));
        require(tokens.verifies.size() == 1, "KeyMint is asked to check the proof");
        tokens.answer_verify(sid);
        require(!host.requests.empty(), "the host is asked");
        return host.last();
    }
    void enrol_fully(int64_t sid = 77) {
        const uint64_t number = begin_enrolment(sid);
        sensor->host_result(number, Outcome::match, tag_of(0x40));
        require(events->last() == "progress:0", "the enrolment completes");
        tokens.verifies.clear();
    }
    uint64_t begin_auth(int64_t operation_id = 4242) {
        sensor->authenticate(session_id, ++seq, operation_id);
        return host.requests.empty() ? 0 : host.last();
    }
    // One failed scan, answered at once.
    void miss() {
        const uint64_t number = begin_auth();
        require(number != 0 && !host.requests.back().is_enrol, "the host is asked to authenticate");
        sensor->host_result(number, Outcome::miss, std::nullopt);
    }
    Loaded disk() {
        return store.load(user);
    }
};

// The numbers that the framework and the user can feel.
void test_constants() {
    require(attempt_timeout_ms == 60 * 1000, "a scan waits a minute for the host");
    require(timed_lockout_ms == 5 * 60 * 1000 && timed_lockout_every == 5 &&
            permanent_lockout_failures == 20,
        "five misses lock out for five minutes, twenty for good");
    require(challenge_lifetime_ms == 10 * 60 * 1000 && max_challenges == 8,
        "a challenge lives ten minutes, eight at a time");
}

void test_challenges() {
    Rig rig;
    const int64_t first = rig.new_challenge();
    require(first != 0, "a challenge is never zero");
    require(rig.new_challenge() != first, "challenges differ");
    rig.sensor->revoke_challenge(session_id, first);
    require(rig.events->count("revoked") == 1, "the framework hears of the revoke");
    // A revoked challenge no longer admits an enrolment.
    rig.sensor->enroll(session_id, 1, rig.proof(first));
    require(rig.events->last() == "error:unable_to_process" && rig.tokens.verifies.empty(),
        "a revoked challenge is refused before KeyMint is asked");
    // At most eight live challenges: the oldest is dropped.
    Rig many;
    std::vector<int64_t> issued;
    for (int i = 0; i < 9; i++)
        issued.push_back(many.new_challenge());
    many.sensor->enroll(session_id, 1, many.proof(issued[0]));
    require(
        many.events->last() == "error:unable_to_process", "the ninth challenge dropped the first");
    many.sensor->enroll(session_id, 2, many.proof(issued[8]));
    require(many.tokens.verifies.size() == 1, "the newest challenge is live");
    // A challenge expires after ten minutes.
    Rig aging;
    const int64_t old = aging.new_challenge();
    aging.clock.advance(challenge_lifetime_ms - 1);
    aging.sensor->enroll(session_id, 1, aging.proof(old));
    require(aging.tokens.verifies.size() == 1, "a challenge just under ten minutes old is live");
    aging.sensor->cancel(session_id, 1);
    aging.clock.advance(2);
    aging.sensor->enroll(session_id, 2, aging.proof(old));
    require(aging.events->last() == "error:unable_to_process" && aging.tokens.verifies.size() == 1,
        "a challenge ten minutes old is refused");
    // Zero is never a challenge.
    Rig zero;
    zero.sensor->enroll(session_id, 1, zero.proof(0));
    require(zero.events->last() == "error:unable_to_process", "challenge zero is refused");
}

void test_enrolment() {
    Rig rig;
    const int64_t challenge = rig.new_challenge();
    rig.sensor->enroll(session_id, 1, rig.proof(challenge));
    require(rig.tokens.verifies.size() == 1 && rig.tokens.verifies[0].challenge == challenge,
        "KeyMint checks the proof against the challenge it carries");
    require(rig.host.requests.empty() && rig.events->count("progress:1") == 0,
        "nothing is asked before KeyMint answers");
    rig.tokens.answer_verify(77);
    // Progress goes out before the host is asked, and the host is asked for this user and template.
    require(rig.events->log.size() == 2 && rig.events->log[1] == "progress:1",
        "progress (1 remaining) is reported");
    require(rig.host.requests.size() == 1 && rig.host.requests[0].is_enrol &&
            rig.host.requests[0].user == uint32_t(user) &&
            rig.host.requests[0].template_id == uint32_t(rig.events->last_template),
        "the host is asked to enrol the template that was reported");
    require(rig.events->last_template > 0, "template ids are positive");
    require(rig.disk().presence == Presence::absent, "nothing is stored before the host matches");
    rig.sensor->host_result(rig.host.last(), Outcome::match, tag_of(0x40));
    require(rig.events->last() == "progress:0", "the match completes the enrolment");
    const Loaded loaded = rig.disk();
    require(loaded.presence == Presence::present && loaded.record.sid == 77 &&
            loaded.record.tag == tag_of(0x40) &&
            loaded.record.nonce == rig.host.requests[0].nonce &&
            loaded.record.template_id == rig.events->last_template &&
            loaded.record.authenticator_id != 0 && loaded.record.failures == 0,
        "the record holds the secure user id, template, nonce, tag and an authenticator id");

    // One template per user.
    rig.events->clear();
    rig.sensor->enumerate_enrollments(session_id);
    require(rig.events->last() == "enumerated:1", "the enrolment is listed");
    const int64_t again = rig.new_challenge();
    rig.sensor->enroll(session_id, 2, rig.proof(again));
    require(rig.events->last() == "error:unable_to_process" && rig.host.requests.size() == 1,
        "a second enrolment is refused without asking anyone");
    rig.sensor->get_authenticator_id(session_id);
    require(rig.events->last() == "authenticator_id" &&
            rig.events->last_authenticator == loaded.record.authenticator_id,
        "the authenticator id is the record's");
}

void test_enrolment_refusals() {
    {
        Rig rig;
        const uint64_t number = rig.begin_enrolment();
        rig.sensor->host_result(number, Outcome::miss, std::nullopt);
        require(rig.events->last() == "error:unable_to_process" &&
                rig.disk().presence == Presence::absent,
            "a host that does not match ends the enrolment with no record");
    }
    for (const auto outcome : {Outcome::cancel, Outcome::timeout, Outcome::unavailable}) {
        Rig rig;
        const uint64_t number = rig.begin_enrolment();
        rig.sensor->host_result(number, outcome, std::nullopt);
        const char* expected = outcome == Outcome::cancel ? "error:canceled"
            : outcome == Outcome::timeout                 ? "error:timeout"
                                                          : "error:unable_to_process";
        require(rig.events->last() == expected && rig.disk().presence == Presence::absent,
            "a host that cancels, times out or is unavailable leaves no record");
    }
    {
        Rig rig;
        rig.host.ready_flag = false;
        rig.sensor->enroll(session_id, 1, rig.proof(rig.new_challenge()));
        require(rig.events->last() == "error:unable_to_process" && rig.tokens.verifies.empty(),
            "with no host the enrolment fails at once, before KeyMint is asked");
    }
    {
        Rig rig;
        rig.sensor->enroll(session_id, 1, rig.proof(rig.new_challenge()));
        rig.tokens.answer_verify(std::nullopt);
        require(rig.events->last() == "error:unable_to_process" && rig.host.requests.empty() &&
                rig.events->count("progress:1") == 0,
            "a proof that KeyMint refuses stops the enrolment before progress or the host");
    }
    {
        Rig rig;
        rig.sensor->enroll(session_id, 1, rig.proof(rig.new_challenge()));
        rig.tokens.answer_verify(0);
        require(rig.events->last() == "error:unable_to_process" && rig.host.requests.empty(),
            "a zero secure user id is refused");
    }
    {
        Rig rig;
        rig.host.can_send = false;
        rig.sensor->enroll(session_id, 1, rig.proof(rig.new_challenge()));
        rig.tokens.answer_verify(77);
        require(
            rig.events->last() == "error:hw_unavailable" && rig.disk().presence == Presence::absent,
            "a request that cannot be sent is an unavailable sensor");
    }
    {
        // The write of the record fails: the enrolment fails and nothing is claimed.
        Rig rig;
        const uint64_t number = rig.begin_enrolment();
        rig.files.cut_after(1);
        rig.sensor->host_result(number, Outcome::match, tag_of(0x40));
        require(
            rig.events->last() == "error:unable_to_process" && rig.events->count("progress:0") == 0,
            "a record that could not be written is no enrolment");
        rig.files.restore_power();
        rig.sensor->enumerate_enrollments(session_id);
        require(rig.events->last() == "enumerated:0", "the sensor reloads and sees none");
    }
    {
        // The revoke of the challenge between the proof and the host's match fails the enrolment.
        Rig rig;
        const int64_t challenge = rig.new_challenge();
        rig.sensor->enroll(session_id, 1, rig.proof(challenge));
        rig.tokens.answer_verify(77);
        rig.sensor->revoke_challenge(session_id, challenge);
        rig.sensor->host_result(rig.host.last(), Outcome::match, tag_of(0x40));
        require(rig.events->last() == "error:unable_to_process" &&
                rig.disk().presence == Presence::absent,
            "a challenge revoked before the match leaves no record");
    }
}

void test_enrolment_cancel_and_timeout() {
    Rig rig;
    const uint64_t number = rig.begin_enrolment();
    rig.sensor->cancel(session_id, 1);
    require(rig.host.cancelled == std::vector<uint64_t>{number} &&
            rig.events->last() == "error:canceled",
        "a cancel withdraws the host's request and ends with CANCELED");
    rig.sensor->host_result(number, Outcome::match, tag_of(0x40));
    require(rig.disk().presence == Presence::absent && rig.events->last() == "error:canceled",
        "a match that arrives after the cancel changes nothing");

    // Cancelling while KeyMint's answer is on its way.
    Rig late;
    late.sensor->enroll(session_id, 5, late.proof(late.new_challenge()));
    late.sensor->cancel(session_id, 5);
    late.tokens.answer_verify(77);
    require(late.host.requests.empty() && late.events->count("progress:1") == 0,
        "a late proof answer starts nothing");

    // A cancel of another operation's number does nothing.
    Rig other;
    other.begin_enrolment();
    other.events->clear();
    other.sensor->cancel(session_id, 99);
    require(other.events->log.empty() && other.host.cancelled.empty(),
        "a cancel of another operation is ignored");

    // The host is silent for a minute.
    Rig silent;
    const uint64_t asked = silent.begin_enrolment();
    silent.clock.advance(attempt_timeout_ms - 1);
    require(silent.events->last() == "progress:1", "no timeout before a minute");
    silent.clock.advance(1);
    require(silent.events->last() == "error:timeout" &&
            silent.host.cancelled == std::vector<uint64_t>{asked},
        "a minute of silence times out and withdraws the request");
}

void test_authentication() {
    Rig rig;
    rig.enrol_fully();
    const Record record = rig.disk().record;
    rig.events->clear();
    const uint64_t number = rig.begin_auth(4242);
    require(number != 0 && rig.host.requests.back().template_id == uint32_t(record.template_id) &&
            rig.host.requests.back().nonce == record.nonce &&
            rig.host.requests.back().tag == record.tag &&
            rig.host.requests.back().user == uint32_t(user),
        "the host gets the user, the template and the pairing nonce and tag");
    require(rig.tokens.mints.empty(), "nothing is minted before the host matches");
    rig.sensor->host_result(number, Outcome::match, std::nullopt);
    require(rig.tokens.mints.size() == 1 && rig.tokens.mints[0].sid == 77 &&
            rig.tokens.mints[0].authenticator_id == record.authenticator_id &&
            rig.tokens.mints[0].operation_id == 4242,
        "KeyMint mints the token for the record's secure user id, authenticator id and the operation");
    AuthToken token;
    token.user_id = 77;
    token.authenticator_type = type_fingerprint;
    token.mac = {1, 2, 3};
    rig.tokens.answer_mint(token);
    require(rig.events->last() == "success" && rig.events->last_template == record.template_id &&
            rig.events->last_token->mac == token.mac,
        "the token reaches the framework");
    // Another scan can follow.
    rig.events->clear();
    require(rig.begin_auth() != 0, "the next operation starts");

    // A mint that fails is no success.
    Rig refused;
    refused.enrol_fully();
    refused.events->clear();
    refused.sensor->host_result(refused.begin_auth(), Outcome::match, std::nullopt);
    refused.tokens.answer_mint(std::nullopt);
    require(refused.events->last() == "error:unable_to_process" &&
            refused.events->count("success") == 0,
        "no token, no success");

    // Cancel while the mint is on its way.
    Rig racing;
    racing.enrol_fully();
    racing.events->clear();
    racing.sensor->host_result(racing.begin_auth(), Outcome::match, std::nullopt);
    racing.sensor->cancel(session_id, racing.seq);
    racing.tokens.answer_mint(token);
    require(racing.events->count("success") == 0 && racing.events->last() == "error:canceled",
        "a token that arrives after the cancel is not delivered");
}

void test_no_host_and_no_enrolment() {
    Rig rig;
    rig.sensor->authenticate(session_id, 1, 1);
    require(rig.events->last() == "error:unable_to_process" && rig.host.requests.empty(),
        "with no enrolment a scan fails at once");
    Rig gone;
    gone.enrol_fully();
    gone.host.ready_flag = false;
    gone.events->clear();
    gone.sensor->authenticate(session_id, 9, 1);
    require(gone.events->log == std::vector<std::string>{"error:unable_to_process"} &&
            gone.host.requests.size() == 1,
        "with no host a scan fails at once and asks no one");
    // The link ends with a request in flight.
    Rig lost;
    lost.enrol_fully();
    lost.events->clear();
    lost.begin_auth();
    lost.sensor->host_lost();
    require(lost.events->last() == "error:hw_unavailable",
        "a request in flight fails when the link ends");
    lost.events->clear();
    lost.sensor->host_lost();
    require(lost.events->log.empty(), "the end of the link is reported once");
    // A host that cannot be written to.
    Rig dead;
    dead.enrol_fully();
    dead.host.can_send = false;
    dead.events->clear();
    dead.sensor->authenticate(session_id, 9, 1);
    require(dead.events->last() == "error:hw_unavailable",
        "an unsendable request is an unavailable sensor");
    // A host that never answers.
    Rig silent;
    silent.enrol_fully();
    silent.events->clear();
    const uint64_t number = silent.begin_auth();
    silent.clock.advance(attempt_timeout_ms);
    require(silent.events->last() == "error:timeout" &&
            silent.host.cancelled == std::vector<uint64_t>{number},
        "a silent host times the scan out after a minute");
    silent.sensor->host_result(number, Outcome::match, std::nullopt);
    require(silent.tokens.mints.empty(), "and its late answer mints nothing");
}

void test_lockout_ended_before_its_timer() {
    Rig rig;
    rig.enrol_fully();
    for (uint32_t i = 1; i <= 5; i++) {
        rig.miss();
        if (i < 5)
            rig.sensor->cancel(session_id, rig.seq);
    }
    require(rig.disk().record.lockout == LockoutKind::timed, "the fifth miss locks out");
    rig.events->clear();
    // The clock is past the end of the penalty but the timer has not run.
    rig.clock.now += timed_lockout_ms + 1;
    const std::size_t asked = rig.host.requests.size();
    rig.sensor->authenticate(session_id, 60, 1);
    require(rig.disk().record.lockout == LockoutKind::none, "the clear is on the disk");
    require(rig.events->count("lockout_cleared") == 1, "the framework hears of the clear once");
    require(rig.host.requests.size() == asked + 1, "the scan goes on to the host");
}

void test_lockout_ladder() {
    Rig rig;
    rig.enrol_fully();
    rig.events->clear();
    for (uint32_t i = 1; i <= 4; i++) {
        bool persisted_before_report = false;
        rig.events->on_failed = [&] { persisted_before_report = rig.disk().record.failures == i; };
        const std::size_t asked_before = rig.host.requests.size();
        rig.miss();
        require(rig.events->count("failed") == 1, "a miss is reported");
        require(
            persisted_before_report, "the failure is on the disk before the framework hears of it");
        require(rig.host.requests.size() == asked_before + 2 && !rig.host.requests.back().is_enrol,
            "the host is asked again after a miss");
        // The operation continues: a cancel ends it.
        rig.sensor->cancel(session_id, rig.seq);
        rig.events->clear();
    }
    rig.events->on_failed = nullptr;
    // The fifth miss: a timed lockout of five minutes, on the disk before it is reported.
    rig.miss();
    require(rig.events->last() == "lockout_timed:300000",
        "the fifth miss starts the five-minute lockout");
    require(rig.disk().record.lockout == LockoutKind::timed && rig.disk().record.failures == 5,
        "persisted");
    const std::size_t asked = rig.host.requests.size();
    rig.events->clear();
    rig.clock.advance(120000);
    rig.sensor->authenticate(session_id, 50, 1);
    require(rig.events->last() == "lockout_timed:180000" && rig.host.requests.size() == asked,
        "during the lockout a scan is refused with the time left, and the host is not asked");
    rig.events->clear();
    rig.clock.advance(180000);
    require(rig.events->last() == "lockout_cleared" &&
            rig.disk().record.lockout == LockoutKind::none && rig.disk().record.failures == 5,
        "the end of the penalty is persisted and reported; the count stays");
    rig.events->clear();
    require(rig.begin_auth() != 0, "scans are accepted again");
    rig.sensor->cancel(session_id, rig.seq);
    // The sixth to ninth misses are plain misses, the tenth another lockout.
    for (int i = 6; i <= 9; i++) {
        rig.miss();
        rig.sensor->cancel(session_id, rig.seq);
        require(rig.disk().record.lockout == LockoutKind::none,
            "no lockout at a miss that is not a multiple of five");
    }
    rig.miss();
    require(rig.events->last() == "lockout_timed:300000" && rig.disk().record.failures == 10,
        "the tenth miss locks out again");
    rig.clock.advance(timed_lockout_ms);
    for (int i = 11; i <= 14; i++) {
        rig.miss();
        rig.sensor->cancel(session_id, rig.seq);
    }
    rig.miss();
    require(rig.disk().record.failures == 15 && rig.disk().record.lockout == LockoutKind::timed,
        "the fifteenth locks out");
    rig.clock.advance(timed_lockout_ms);
    for (int i = 16; i <= 19; i++) {
        rig.miss();
        rig.sensor->cancel(session_id, rig.seq);
    }
    rig.events->clear();
    rig.miss();
    require(rig.events->last() == "lockout_permanent" &&
            rig.disk().record.lockout == LockoutKind::permanent && rig.disk().record.failures == 20,
        "the twentieth miss is a permanent lockout");
    // Time does not end it.
    const std::size_t before = rig.host.requests.size();
    rig.clock.advance(24 * 3600 * 1000);
    rig.events->clear();
    rig.sensor->authenticate(session_id, 90, 1);
    require(rig.events->last() == "lockout_permanent" && rig.host.requests.size() == before,
        "time never ends a permanent lockout and the host is not asked");
    // Only a verified password token for the record's secure user id does.
    rig.events->clear();
    rig.tokens = {};
    rig.sensor->reset_lockout(session_id, rig.proof(0));
    require(rig.tokens.verifies.size() == 1 && rig.tokens.verifies[0].challenge == 0,
        "the proof is checked against challenge zero");
    rig.tokens.answer_verify(78);
    require(rig.events->last() == "error:unable_to_process" &&
            rig.disk().record.lockout == LockoutKind::permanent,
        "a proof for another secure user id clears nothing");
    rig.sensor->reset_lockout(session_id, rig.proof(0));
    rig.tokens.answer_verify(std::nullopt);
    require(rig.disk().record.lockout == LockoutKind::permanent,
        "a proof that KeyMint refuses clears nothing");
    rig.sensor->reset_lockout(session_id, rig.proof(0));
    rig.tokens.answer_verify(77);
    require(rig.events->last() == "lockout_cleared" &&
            rig.disk().record.lockout == LockoutKind::none && rig.disk().record.failures == 0,
        "the right proof clears the lockout and the count, on the disk first");
}

void test_success_clears_failures() {
    Rig rig;
    rig.enrol_fully();
    rig.miss();
    rig.sensor->host_result(rig.host.last(), Outcome::match, std::nullopt);
    AuthToken token;
    token.user_id = 77;
    rig.tokens.answer_mint(token);
    require(rig.events->last() == "success" && rig.disk().record.failures == 0,
        "a success resets the count");
}

void test_restart_keeps_the_penalty() {
    Rig rig;
    rig.enrol_fully();
    for (int i = 0; i < 5; i++) {
        rig.miss();
        if (i < 4)
            rig.sensor->cancel(session_id, rig.seq);
    }
    require(rig.disk().record.lockout == LockoutKind::timed, "a timed lockout is on the disk");
    rig.restart();
    rig.sensor->authenticate(session_id, 1, 1);
    require(rig.events->last().rfind("lockout_timed:", 0) == 0 && rig.host.requests.empty(),
        "after a restart the penalty still holds");
    rig.clock.advance(timed_lockout_ms);
    require(
        rig.events->last() == "lockout_cleared" && rig.disk().record.lockout == LockoutKind::none,
        "and ends by itself, on the disk first");
}

void test_unreadable_and_unwritable_disk() {
    {
        Rig rig;
        rig.enrol_fully();
        rig.files.files[rig.store.record_path(user)][50] ^= 1;
        rig.restart();
        rig.sensor->enumerate_enrollments(session_id);
        require(rig.events->last() == "error:unable_to_process",
            "a record that does not check is an error, not an empty list");
        rig.sensor->authenticate(session_id, 1, 1);
        require(rig.events->last() == "error:unable_to_process" && rig.host.requests.empty(),
            "no scan");
        rig.sensor->enroll(session_id, 2, rig.proof(rig.new_challenge()));
        require(rig.events->last() == "error:unable_to_process" && rig.tokens.verifies.empty(),
            "and no enrolment over a record that cannot be read");
        rig.sensor->get_authenticator_id(session_id);
        require(rig.events->last() == "error:unable_to_process", "and no authenticator id");
        rig.sensor->remove_enrollments(session_id, {1});
        require(rig.events->last() == "error:unable_to_remove", "and nothing is removed blindly");
    }
    {
        Rig rig;
        rig.files.directory_readable = false;
        rig.sensor->enumerate_enrollments(session_id);
        require(rig.events->last() == "error:unable_to_process",
            "an unreadable directory is not an empty list");
    }
    {
        // A miss whose count cannot be written denies the scan and reports no ordinary failure.
        Rig rig;
        rig.enrol_fully();
        const uint64_t number = rig.begin_auth();
        rig.files.cut_after(1);
        rig.sensor->host_result(number, Outcome::miss, std::nullopt);
        require(rig.events->last() == "error:unable_to_process" && rig.events->count("failed") == 0,
            "a count that cannot be persisted ends the scan with an error");
    }
}

void test_remove_and_invalidate() {
    Rig rig;
    rig.enrol_fully();
    const Record record = rig.disk().record;
    rig.sensor->remove_enrollments(session_id, {record.template_id + 1});
    require(rig.events->last() == "removed:1" && rig.disk().presence == Presence::present,
        "another template id removes nothing");
    rig.sensor->invalidate_authenticator_id(session_id);
    require(rig.events->last() == "authenticator_id_invalidated" &&
            rig.events->last_authenticator != record.authenticator_id &&
            rig.events->last_authenticator != 0 &&
            rig.disk().record.authenticator_id == rig.events->last_authenticator &&
            rig.disk().record.template_id == record.template_id,
        "an invalidated authenticator id is new, persisted, and keeps the template");
    rig.files.cut_after(1);
    rig.sensor->remove_enrollments(session_id, {record.template_id});
    require(
        rig.events->last() == "error:unable_to_remove" && rig.disk().presence == Presence::present,
        "a remove that fails leaves the record");
    rig.files.restore_power();
    rig.sensor->remove_enrollments(session_id, {record.template_id});
    require(
        rig.events->last() == "removed:1" && rig.disk().presence == Presence::absent, "the remove");
    rig.sensor->get_authenticator_id(session_id);
    require(rig.events->last_authenticator == 0, "with no template the authenticator id is zero");
    rig.sensor->invalidate_authenticator_id(session_id);
    require(rig.events->last_authenticator == 0, "and invalidating it gives zero");
    rig.sensor->enumerate_enrollments(session_id);
    require(rig.events->last() == "enumerated:0", "the list is empty");
}

void test_detect_and_sessions() {
    Rig rig;
    rig.enrol_fully();
    rig.events->clear();
    rig.sensor->detect_interaction(session_id, 1);
    require(rig.events->log.empty() && rig.host.requests.size() == 1,
        "a detect asks no one and says nothing");
    rig.sensor->authenticate(session_id, 2, 1);
    require(rig.events->last() == "error:unable_to_process", "one operation at a time");
    rig.sensor->cancel(session_id, 1);
    require(rig.events->last() == "error:canceled", "a cancel ends the detect");
    // A session that is replaced is dead: its calls change nothing.
    rig.events->clear();
    auto second = std::make_shared<Recorder>();
    rig.sensor->open_session(2, user, second);
    rig.sensor->enumerate_enrollments(session_id);
    require(rig.events->log.empty() && second->log.empty(), "the replaced session gets nothing");
    rig.sensor->enumerate_enrollments(2);
    require(second->last() == "enumerated:1", "the new session works");
    rig.sensor->close_session(session_id, *rig.events);
    require(rig.events->last() == "closed",
        "the framework is told of a close, also of a replaced session");
    rig.sensor->enumerate_enrollments(2);
    require(second->count("enumerated:1") == 2, "the close of the old session leaves the new one");
    // A died session withdraws the host's request.
    second->clear();
    rig.sensor->authenticate(2, 5, 1);
    const uint64_t number = rig.host.last();
    rig.sensor->session_died(2);
    require(rig.host.cancelled.back() == number && second->log.empty(),
        "a dead session withdraws the host's request quietly");
}
} // namespace

int main() {
    test_constants();
    test_challenges();
    test_enrolment();
    test_enrolment_refusals();
    test_enrolment_cancel_and_timeout();
    test_authentication();
    test_no_host_and_no_enrolment();
    test_lockout_ladder();
    test_lockout_ended_before_its_timer();
    test_success_clears_failures();
    test_restart_keeps_the_penalty();
    test_unreadable_and_unwritable_disk();
    test_remove_and_invalidate();
    test_detect_and_sessions();
    std::puts("biometric core tests passed");
    return 0;
}
