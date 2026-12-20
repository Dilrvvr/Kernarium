// SPDX-License-Identifier: Apache-2.0
//
// The sensor's one record per Android user: the secure user id that the
// enrolment was made under, the template id, the authenticator id that keys
// bound to a scan carry, the pairing nonce and tag the host returned, the count
// of failed scans and the kind of lockout. It lives in one versioned file in the
// user's fpdata directory (/data/vendor_de/<user>/fpdata, which vold creates
// for the sensor's user). A record reaches the disk by a temporary file in the
// same directory that is synced, renamed over the record and followed by a
// directory sync, so a cut leaves the old record or the new one whole; the
// call returns success only after the directory sync. A file that is not a
// whole, checked record is "unreadable", which is different from "absent": only a
// missing file in a readable directory is absent. The file operations are the
// caller's (Files), so that tests can cut each of them. No Android dependency.
//
// File layout, big endian: "AFP1", u8 version (1), u8 lockout (0 none, 1 timed,
// 2 permanent), u16 zero, u64 secure user id, u32 template id, u64 authenticator
// id, 32-byte enrolment nonce, 32-byte tag, u32 failed scans, u32 CRC-32 of the
// bytes before it.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "biometric_wire.hpp"

namespace andarium::biometric {
enum class LockoutKind : uint8_t { none = 0, timed = 1, permanent = 2 };
enum class Presence { absent, present, unreadable };

struct Record {
    uint64_t sid = 0;
    int32_t template_id = 0;
    int64_t authenticator_id = 0;
    Secret nonce{};
    Secret tag{};
    uint32_t failures = 0;
    LockoutKind lockout = LockoutKind::none;
    bool operator==(const Record&) const = default;
};

struct Loaded {
    Presence presence = Presence::absent;
    Record record;
};

inline constexpr std::size_t record_size = 4 + 1 + 1 + 2 + 8 + 4 + 8 + secret_size + secret_size + 4 + 4;

namespace detail {
inline uint32_t crc32(std::span<const uint8_t> bytes) {
    uint32_t crc = 0xffffffffu;
    for (uint8_t byte : bytes) {
        crc ^= byte;
        for (int bit = 0; bit < 8; bit++) crc = crc >> 1 ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}
inline void put64(std::vector<uint8_t>& out, uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) out.push_back(uint8_t(value >> shift));
}
inline uint32_t get32(const uint8_t* bytes) {
    return uint32_t(bytes[0]) << 24 | uint32_t(bytes[1]) << 16 | uint32_t(bytes[2]) << 8 | bytes[3];
}
}  // namespace detail

inline std::vector<uint8_t> encode_record(const Record& record) {
    std::vector<uint8_t> out = {'A', 'F', 'P', '1', 1, uint8_t(record.lockout), 0, 0};
    detail::put64(out, record.sid);
    detail::put32(out, uint32_t(record.template_id));
    detail::put64(out, uint64_t(record.authenticator_id));
    out.insert(out.end(), record.nonce.begin(), record.nonce.end());
    out.insert(out.end(), record.tag.begin(), record.tag.end());
    detail::put32(out, record.failures);
    detail::put32(out, detail::crc32(out));
    return out;
}

// The record, or nothing when the bytes are not a whole, valid one.
inline std::optional<Record> decode_record(std::span<const uint8_t> bytes) {
    if (bytes.size() != record_size) return std::nullopt;
    if (bytes[0] != 'A' || bytes[1] != 'F' || bytes[2] != 'P' || bytes[3] != '1' || bytes[4] != 1 ||
        bytes[5] > uint8_t(LockoutKind::permanent) || bytes[6] != 0 || bytes[7] != 0) {
        return std::nullopt;
    }
    if (detail::crc32(bytes.first(record_size - 4)) != detail::get32(bytes.data() + record_size - 4)) {
        return std::nullopt;
    }
    Record record;
    record.lockout = LockoutKind(bytes[5]);
    record.sid = detail::get64(bytes.data() + 8);
    record.template_id = int32_t(detail::get32(bytes.data() + 16));
    record.authenticator_id = int64_t(detail::get64(bytes.data() + 20));
    std::copy_n(bytes.begin() + 28, secret_size, record.nonce.begin());
    std::copy_n(bytes.begin() + 28 + secret_size, secret_size, record.tag.begin());
    record.failures = detail::get32(bytes.data() + 28 + 2 * secret_size);
    if (record.sid == 0 || record.template_id <= 0 || record.authenticator_id == 0) return std::nullopt;
    return record;
}

// The file system calls of a save and a load.
class Files {
public:
    virtual ~Files() = default;
    // Reads the whole file. absent: the file does not exist in a directory that can be read; unreadable: any other failure.
    virtual Presence read(const std::string& path, std::vector<uint8_t>& out) = 0;
    // Creates or truncates the file, writes every byte and syncs it.
    virtual bool write_synced(const std::string& path, std::span<const uint8_t> data) = 0;
    virtual bool rename(const std::string& from, const std::string& to) = 0;
    // True when the file is gone afterwards, also when it never existed.
    virtual bool unlink(const std::string& path) = 0;
    virtual bool sync_dir(const std::string& dir) = 0;
};

class Store {
public:
    Store(Files& files, std::string root) : files_(files), root_(std::move(root)) {}

    Loaded load(int user) {
        std::vector<uint8_t> bytes;
        Loaded loaded;
        loaded.presence = files_.read(record_path(user), bytes);
        if (loaded.presence != Presence::present) return loaded;
        if (const auto record = decode_record(bytes)) {
            loaded.record = *record;
        } else {
            loaded.presence = Presence::unreadable;
        }
        return loaded;
    }

    // True only when the record is on the disk and the directory entry is synced.
    bool save(int user, const Record& record) {
        const auto bytes = encode_record(record);
        const std::string temporary = record_path(user) + ".tmp";
        return files_.write_synced(temporary, bytes) && files_.rename(temporary, record_path(user)) &&
               files_.sync_dir(directory(user));
    }

    // True only when the record is gone and the directory is synced.
    bool remove(int user) {
        return files_.unlink(record_path(user)) && files_.unlink(record_path(user) + ".tmp") &&
               files_.sync_dir(directory(user));
    }

    std::string directory(int user) const { return root_ + "/" + std::to_string(user) + "/fpdata"; }
    std::string record_path(int user) const { return directory(user) + "/andarium.fp"; }

private:
    Files& files_;
    std::string root_;
};
}  // namespace andarium::biometric
