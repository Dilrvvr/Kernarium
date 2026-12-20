// SPDX-License-Identifier: Apache-2.0
//
// The sensor's side of the host stream as a state machine, with no descriptor
// in it (biometric_wire.hpp describes the frames). It holds the boot nonce, whether the
// host has answered the HELLO, the one outstanding request and the numbers of
// requests that were withdrawn, and judges every frame the host sends: a frame
// that the wire does not allow now returns false, and the link then ends for
// the rest of the boot. A RESULT for a withdrawn request is ignored once, if it
// is shaped for what the request was, which is what a host that answers just
// before it sees the CANCEL does; a second one is an error.
#pragma once

#include <deque>
#include <optional>
#include <vector>

#include "biometric_wire.hpp"

namespace andarium::biometric {
class HostProtocol {
public:
    struct Event {
        enum class Kind { none, ready, result } kind = Kind::none;
        uint64_t number = 0;
        Outcome outcome{};
        std::optional<Secret> tag;
    };

    explicit HostProtocol(const BootNonce& nonce) : nonce_(nonce) {}

    std::vector<uint8_t> hello() const { return encode(Frame{Kind::hello, nonce_, 0, {}}); }
    bool ready() const { return ready_; }
    uint64_t outstanding() const { return outstanding_; }

    // One frame from the host. False: the frame is not allowed and the link ends.
    bool on_frame(const Frame& frame, Event& event) {
        event = {};
        if (frame.nonce != nonce_) return false;
        if (frame.kind == Kind::ready) {
            if (ready_) return false;
            ready_ = true;
            event.kind = Event::Kind::ready;
            return true;
        }
        if (frame.kind != Kind::result || !ready_) return false;
        const bool with_tag = frame.payload.size() == 1 + secret_size;
        const auto outcome = Outcome(frame.payload[0]);
        if (frame.number != outstanding_ || outstanding_ == 0) {
            // A late answer to a request that was withdrawn is ignored, once; any other number is an error.
            for (auto late = withdrawn_.begin(); late != withdrawn_.end(); ++late) {
                if (late->number != frame.number) continue;
                const bool fits = tag_fits(late->kind, outcome, with_tag);
                withdrawn_.erase(late);
                return fits;
            }
            return false;
        }
        if (!tag_fits(outstanding_kind_, outcome, with_tag)) return false;
        event.kind = Event::Kind::result;
        event.number = outstanding_;
        event.outcome = outcome;
        if (with_tag) {
            Secret tag;
            std::copy_n(frame.payload.begin() + 1, secret_size, tag.begin());
            event.tag = tag;
        }
        outstanding_ = 0;
        return true;
    }

    // A request: its number, and the bytes to send. Zero when the host has not
    // answered the HELLO or a request is outstanding.
    uint64_t enrol(uint32_t user, uint32_t template_id, const Secret& nonce, std::vector<uint8_t>& frame) {
        return begin(Kind::enrol, enrol_payload(user, template_id, nonce), frame);
    }
    uint64_t auth(uint32_t user, uint32_t template_id, const Secret& nonce, const Secret& tag,
                  std::vector<uint8_t>& frame) {
        return begin(Kind::auth, auth_payload(user, template_id, nonce, tag), frame);
    }

    // Withdraws the outstanding request `number`; false when it is not the outstanding one.
    bool cancel(uint64_t number, std::vector<uint8_t>& frame) {
        if (number == 0 || number != outstanding_) return false;
        outstanding_ = 0;
        withdrawn_.push_back({number, outstanding_kind_});
        if (withdrawn_.size() > 32) withdrawn_.pop_front();
        frame = encode(Frame{Kind::cancel, nonce_, number, {}});
        return true;
    }

private:
    // The tag goes only with the match of an enrolment, and an enrolment's match has one.
    static bool tag_fits(Kind request, Outcome outcome, bool with_tag) {
        return with_tag == (request == Kind::enrol && outcome == Outcome::match);
    }

    struct Withdrawn {
        uint64_t number;
        Kind kind;
    };

    uint64_t begin(Kind kind, std::vector<uint8_t> payload, std::vector<uint8_t>& frame) {
        if (!ready_ || outstanding_ != 0) return 0;
        outstanding_ = next_++;
        outstanding_kind_ = kind;
        frame = encode(Frame{kind, nonce_, outstanding_, std::move(payload)});
        return outstanding_;
    }

    BootNonce nonce_;
    bool ready_ = false;
    uint64_t next_ = 1;
    uint64_t outstanding_ = 0;
    Kind outstanding_kind_ = Kind::enrol;
    std::deque<Withdrawn> withdrawn_;
};
}  // namespace andarium::biometric
