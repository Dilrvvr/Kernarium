// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef UML_DEVICE_BLOCK_ANDROID_RELEASE_IDENTITY_HPP
#define UML_DEVICE_BLOCK_ANDROID_RELEASE_IDENTITY_HPP

#include "android_layout.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace uml::android {

/* What a release says it is, by the two files that name it: the ID and the
 * SHA-256 of release-manifest.json, and the SHA-256 the layout gives the
 * system partition (lowercase hex). An ahead-of-time blob (cpu/arm64/aot)
 * names the release it was made from the same way and runs only with it.
 * The manifest of an unsigned proof that staging completed for the
 * application may also state the SHA-256 of the proof's own manifest as
 * built (`proof_staging.original_manifest_sha256`), the file an artifact of
 * the proof is made from: `asBuiltManifestSha256` holds it, and a blob that
 * names it is as welcome as one that names the staged file. No other
 * manifest can state one, and a proof's statement counts only when staging
 * recorded it under its rule (staging verified the disk it staged: the
 * record `proof_staging.staged_disk_sha256` equals the proof's own
 * `producer.system_disk_sha256` and the layout's system disk digest). */
struct ReleaseIdentity {
	std::string id;
	std::string manifestSha256;
	std::string systemSha256;
	/* Empty unless a staged proof states one. */
	std::string asBuiltManifestSha256{};
};

/* The raw text of the top-level member `key` of the JSON object `text` when
 * it is an object, braces included; empty when there is none, it is not an
 * object, it repeats or the document is malformed. Exposed for its test. */
std::optional<std::string_view> topLevelObject(std::string_view text,
					       std::string_view key) noexcept;

/* The identity of the release rooted at `release`, whose system partition
 * `layout` describes. Empty when the manifest cannot be read, is not a
 * regular file of at most 4 MiB, states no valid top-level release_id, or
 * states a staged-from digest that is no digest, or the layout has no digest
 * for the system partition, or it is a staged unsigned proof that records a
 * whole-disk digest (`producer.system_disk_sha256` or
 * `proof_staging.staged_disk_sha256`) that the layout's system disk digest
 * contradicts: a release without an identity gets no ahead-of-time code. */
std::optional<ReleaseIdentity> readReleaseIdentity(
	const std::filesystem::path &release, const Layout &layout) noexcept;

/* The top-level string member `key` of the JSON object `text`, which may hold
 * any JSON; empty when there is none, it is not a string with no escape, it
 * repeats (whatever either value is) or the document is malformed. Exposed
 * for its test. */
std::optional<std::string> topLevelString(std::string_view text,
					  std::string_view key) noexcept;

} // namespace uml::android

#endif
