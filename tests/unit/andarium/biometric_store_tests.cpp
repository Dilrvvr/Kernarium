// SPDX-License-Identifier: GPL-2.0-or-later
//
// The fingerprint sensor's record file (overlay/biometric/fp_store.hpp): the
// layout, what is refused as unreadable, and what a power cut at each file
// operation of a save leaves behind (the old record or the new one whole, never
// a half record that reads as present).
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "biometric_fakes.hpp"
#include "fp_store.hpp"
#include "require.hpp"

using namespace andarium::biometric;
using namespace andarium::biometric::testing;
using uml::testing::require;

namespace {
Record sample(uint32_t failures = 0) {
    Record record;
    record.sid = 0x0102030405060708ull;
    record.template_id = 0x11223344;
    record.authenticator_id = int64_t(0x8877665544332211ull);
    for (std::size_t i = 0; i < secret_size; i++) {
        record.nonce[i] = uint8_t(0x20 + i);
        record.tag[i] = uint8_t(0x40 + i);
    }
    record.failures = failures;
    return record;
}

void test_layout() {
    const Bytes bytes = encode_record(sample(7));
    require(bytes.size() == record_size && record_size == 100, "the record is 100 bytes");
    const Bytes head = {
        'A', 'F', 'P', '1', 1, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 0x11, 0x22, 0x33, 0x44};
    require(Bytes(bytes.begin(), bytes.begin() + head.size()) == head,
        "magic, version, lockout, sid and template id");
    require(bytes[20] == 0x88 && bytes[27] == 0x11, "the authenticator id follows, big endian");
    require(bytes[28] == 0x20 && bytes[59] == 0x3f && bytes[60] == 0x40 && bytes[91] == 0x5f,
        "the nonce, then the tag");
    require(bytes[92] == 0 && bytes[95] == 7, "the failure count");
    const auto decoded = decode_record(bytes);
    require(decoded.has_value() && *decoded == sample(7), "the record decodes to what was encoded");
    Record locked = sample(5);
    locked.lockout = LockoutKind::timed;
    require(decode_record(encode_record(locked))->lockout == LockoutKind::timed,
        "a timed lockout round-trips");
    locked.lockout = LockoutKind::permanent;
    require(decode_record(encode_record(locked))->lockout == LockoutKind::permanent,
        "a permanent lockout round-trips");
}

void test_refusals() {
    const Bytes good = encode_record(sample());
    const auto refuse = [&](const char* what, auto change) {
        Bytes bytes = good;
        change(bytes);
        // A changed byte is refused because the CRC no longer fits; a refusal on its own
        // ground is tested with a valid CRC below.
        require(!decode_record(bytes).has_value(), std::string(what) + " is refused");
    };
    refuse("a flipped bit", [](Bytes& b) { b[40] ^= 1; });
    refuse("a flipped bit in the CRC", [](Bytes& b) { b[99] ^= 1; });
    refuse("a short record", [](Bytes& b) { b.pop_back(); });
    refuse("a long record", [](Bytes& b) { b.push_back(0); });
    refuse("an empty record", [](Bytes& b) { b.clear(); });
    require(!decode_record(Bytes(record_size, 0)).has_value(), "zeros are refused");

    // Fields that are wrong under a valid CRC.
    const auto reseal = [](Bytes bytes) {
        bytes.resize(record_size - 4);
        detail::put32(bytes, detail::crc32(bytes));
        return bytes;
    };
    const auto refuse_sealed = [&](const char* what, auto change) {
        Bytes bytes = good;
        change(bytes);
        require(!decode_record(reseal(bytes)).has_value(),
            std::string(what) + " is refused under a good CRC");
    };
    refuse_sealed("version 2", [](Bytes& b) { b[4] = 2; });
    refuse_sealed("lockout kind 3", [](Bytes& b) { b[5] = 3; });
    refuse_sealed("a nonzero reserved byte", [](Bytes& b) { b[6] = 1; });
    refuse_sealed(
        "a zero secure user id", [](Bytes& b) { std::fill(b.begin() + 8, b.begin() + 16, 0); });
    refuse_sealed(
        "a zero template id", [](Bytes& b) { std::fill(b.begin() + 16, b.begin() + 20, 0); });
    refuse_sealed("a negative template id", [](Bytes& b) { b[16] = 0x80; });
    refuse_sealed(
        "a zero authenticator id", [](Bytes& b) { std::fill(b.begin() + 20, b.begin() + 28, 0); });
    require(decode_record(reseal(good)).has_value(),
        "the control: the same bytes resealed are accepted");
}

void test_load_and_remove() {
    MemoryFiles files;
    Store store(files, "/data/vendor_de");
    require(store.record_path(10) == "/data/vendor_de/10/fpdata/andarium.fp", "the record's path");
    require(store.load(10).presence == Presence::absent, "no file is absent");
    files.directory_readable = false;
    require(
        store.load(10).presence == Presence::unreadable, "an unreadable directory is not absent");
    files.directory_readable = true;
    require(store.save(10, sample()), "a save");
    require(store.load(10).presence == Presence::present && store.load(10).record == sample(),
        "a load returns it");
    require(store.load(11).presence == Presence::absent, "another user has none");
    files.files[store.record_path(10)][3] = '2';
    require(store.load(10).presence == Presence::unreadable,
        "a record that does not check is unreadable, not absent");
    files.files[store.record_path(10)] = Bytes{1, 2, 3};
    require(store.load(10).presence == Presence::unreadable, "a short file is unreadable");
    require(store.remove(10), "a remove");
    require(store.load(10).presence == Presence::absent, "it is gone");
    require(store.remove(10), "removing what is not there succeeds");
    files.files[store.record_path(10) + ".tmp"] = Bytes{9};
    require(store.remove(10) && files.files.empty(), "a remove also takes the temporary file");
}

// A power cut at each operation of a save over an old record, and of a first save.
void test_cuts() {
    for (const bool had_old : {false, true}) {
        for (const bool lose_unsynced : {false, true}) {
            for (int cut = 1; cut <= 3; cut++) {
                MemoryFiles files;
                Store store(files, "/data/vendor_de");
                if (had_old) {
                    require(store.save(10, sample(1)), "the old record is saved");
                    files.restore_power();
                }
                files.lose_unsynced = lose_unsynced;
                files.cut_at = cut;
                const bool saved = store.save(10, sample(2));
                require(!saved, "a save that was cut does not report success");
                files.restore_power();
                const Loaded loaded = store.load(10);
                const std::string where = std::string(had_old ? "with" : "without") +
                    " an old record, cut " + std::to_string(cut) +
                    (lose_unsynced ? " losing the rename" : "");
                if (loaded.presence == Presence::present) {
                    require(loaded.record == sample(2) || (had_old && loaded.record == sample(1)),
                        "what loads is the old record or the new one whole (" + where + ")");
                } else {
                    require(loaded.presence == Presence::absent && !had_old,
                        "a first record that was cut is absent, and an old one is never lost (" +
                            where + ")");
                }
            }
        }
    }
    // A save that succeeds is whole after a power cut right after it.
    MemoryFiles files;
    Store store(files, "/data/vendor_de");
    require(store.save(10, sample(3)), "a save");
    files.restore_power();
    files.lose_unsynced = true;
    files.cut_at = 1;
    require(!files.sync_dir(""), "the power goes at the next directory sync");
    files.restore_power();
    require(store.load(10).record == sample(3), "a record whose save returned is on the disk");
}

void test_failures_of_each_operation() {
    MemoryFiles files;
    Store store(files, "/data/vendor_de");
    require(store.save(10, sample(1)), "the old record");
    files.restore_power();
    files.cut_at = 2;
    require(!store.save(10, sample(2)), "a failed rename fails the save");
    files.restore_power();
    require(store.load(10).record == sample(1), "the old record stays");
    files.cut_at = 1;
    require(!store.remove(10), "a failed unlink fails the remove");
    files.restore_power();
    require(store.load(10).presence == Presence::present, "the record is still there");
}
}  // namespace

int main() {
    test_layout();
    test_refusals();
    test_load_and_remove();
    test_cuts();
    test_failures_of_each_operation();
    std::puts("biometric store tests passed");
    return 0;
}
