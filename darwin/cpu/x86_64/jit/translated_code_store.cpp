// SPDX-License-Identifier: GPL-2.0-or-later
#include "translated_code_store.hpp"
#include "translated_code_files.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <new>
#include <sys/mman.h>

namespace uml::cpu::x86_64::jit {
namespace {

using namespace FEXCore::Context;
constexpr auto segment_bytes = translated_unit_bytes;
constexpr unsigned segments_per_shard = 15;
constexpr std::size_t shards_count = 64;
constexpr std::size_t buckets_count = 1024;
constexpr std::size_t candidates_count = 4;

std::uint64_t mix(std::uint64_t hash, std::uint64_t word) noexcept
{
	return (hash ^ word) * 0x100000001b3ULL;
}

std::uint64_t identity(const StoreRequest &request) noexcept
{
	auto hash = mix(request.mode, request.rip % StorePageSize);
	for (const auto word : request.config.Words)
		hash = mix(hash, word);
	return hash;
}

std::uint64_t prefix(const StoreRequest &request, TranslatedCodeStore::Page page) noexcept
{
	auto hash = identity(request);
	const std::size_t start = request.rip % StorePageSize;
	for (auto byte = start; byte < std::min(start + 16, page.size()); ++byte)
		hash = mix(hash, __atomic_load_n(page.data() + byte, __ATOMIC_RELAXED));
	// Mix the high bits into the shard and bucket selectors.
	hash ^= hash >> 32;
	hash *= 0xd6e8feb86659fd93ULL;
	return hash ^ (hash >> 32);
}

std::size_t aligned_size(std::size_t bytes) noexcept
{
	return (bytes + 7U) & ~std::size_t{7};
}

struct Entry {
	std::uint64_t hash;
	std::uint64_t ticket;
	StoreRequest source;
	std::uint32_t size;
	std::uint32_t code_size;
	std::uint32_t entry_offset;
	std::uint16_t observations;
	std::uint16_t sites;
	bool shared_stubs;
	bool served{};
	bool reinserted{};

	const StoreByte *bytes() const noexcept
	{
		return reinterpret_cast<const StoreByte *>(this + 1);
	}

	const StoreSite *relocations() const noexcept
	{
		return reinterpret_cast<const StoreSite *>(bytes() + observations);
	}

	const std::uint8_t *code() const noexcept
	{
		return reinterpret_cast<const std::uint8_t *>(relocations() + sites);
	}
};
static_assert(alignof(Entry) <= 8 && sizeof(StoreByte) == 4 && alignof(StoreSite) == 4);

struct IndexSlot {
	std::uint64_t hash{};
	std::uint32_t offset_plus_one{};
};
static_assert(sizeof(IndexSlot) == 16);

struct Shard {
	std::mutex mutex;
	std::byte *arena{};
	std::uint64_t next_ticket{};
	std::array<std::array<IndexSlot, candidates_count>, buckets_count> index{};
	std::array<std::uint32_t, segments_per_shard> end{};
	unsigned head{};

	auto &bucket(std::uint64_t hash) noexcept
	{
		return index[(hash / shards_count) % buckets_count];
	}

	Entry *entry(const IndexSlot &slot) noexcept
	{
		return reinterpret_cast<Entry *>(arena + slot.offset_plus_one - 1);
	}
};

bool matches(const StoreRequest &source, const StoreRequest &destination) noexcept
{
	return source.mode == destination.mode && source.config == destination.config &&
		source.rip % StorePageSize == destination.rip % StorePageSize;
}

bool proves(const Entry &entry, TranslatedCodeStore::Page page) noexcept
{
	const auto bytes = std::span{entry.bytes(), entry.observations};
	return std::ranges::all_of(bytes, [&](StoreByte byte) {
		return __atomic_load_n(page.data() + byte.Offset, __ATOMIC_RELAXED) == byte.Value;
	});
}

} // namespace

struct TranslatedCodeStore::Impl {
	std::array<Shard, shards_count> shards;
	unsigned per_shard{segments_per_shard};
	/* The first this many have one segment less: without files the first,
	 * which gives its own to the index and its owner. */
	std::size_t short_shards{1};

	unsigned segments(std::size_t shard) const noexcept
	{
		return shard < short_shards ? per_shard - 1 : per_shard;
	}

	void advance(Shard &shard, unsigned count, std::size_t request_bytes) noexcept
	{
		shard.head = (shard.head + 1) % count;
		const auto base = shard.head * segment_bytes;
		const auto limit = shard.end[shard.head];
		shard.end[shard.head] = 0;
		for (std::size_t offset = 0; offset < limit;) {
			auto *entry = reinterpret_cast<Entry *>(shard.arena + base + offset);
			const auto size = entry->size;
			for (auto &slot : shard.bucket(entry->hash)) {
				if (slot.offset_plus_one != base + offset + 1)
					continue;
				// Compact served entries on their first eviction pass, leaving
				// room for the request that opened this segment.
				const auto position = shard.end[shard.head];
				if (entry->served && !entry->reinserted &&
				    size + position + request_bytes <= segment_bytes) {
					entry->reinserted = true;
					std::memmove(shard.arena + base + position, entry, size);
					slot.offset_plus_one = static_cast<std::uint32_t>(base + position + 1);
					shard.end[shard.head] += size;
				} else {
					slot = {};
				}
				break;
			}
			offset += size;
		}
	}
};

TranslatedCodeStore::TranslatedCodeStore(const TranslatedFilesConfig *files) noexcept
{
	constexpr auto owner_bytes = (sizeof(Impl) + segment_bytes - 1) / segment_bytes * segment_bytes;
	static_assert(owner_bytes + (shards_count * segments_per_shard - 1) * segment_bytes <= translated_store_bytes);
	/* The files take their memory out of the store's, more for a larger
	 * limit. */
	static_assert(owner_bytes + translated_files_memory_bytes(translated_files_largest_limit_bytes) +
		shards_count * segment_bytes <= translated_store_bytes);
	const auto beside_files = (translated_store_bytes - owner_bytes -
		translated_files_memory_bytes(files != nullptr ? files->limit_bytes : translated_files_limit_bytes)) /
		segment_bytes;
	if (files != nullptr)
		files_ = TranslatedCodeFiles::open(*files);
	bytes_ = files_ ? owner_bytes + beside_files * segment_bytes : translated_store_bytes;
	auto *memory = ::mmap(nullptr, bytes_, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANON, -1, 0);
	if (memory == MAP_FAILED) {
		files_.reset();
		return;
	}
	impl_ = ::new (memory) Impl{};
	if (files_) {
		impl_->per_shard = (beside_files + shards_count - 1) / shards_count;
		impl_->short_shards = impl_->per_shard * shards_count - beside_files;
	}
	auto *arena = static_cast<std::byte *>(memory) + owner_bytes;
	for (std::size_t i = 0; i < shards_count; ++i) {
		impl_->shards[i].arena = arena;
		arena += impl_->segments(i) * segment_bytes;
	}
}

TranslatedCodeStore::~TranslatedCodeStore()
{
	files_.reset();
	if (impl_ != nullptr) {
		impl_->~Impl();
		(void)::munmap(impl_, bytes_);
	}
}

bool TranslatedCodeStore::lookup(const StoreRequest &request, Page page, StoreCopy &copy,
	StoredCode &unit, StorePlacement &placement) noexcept
{
	if (impl_ == nullptr)
		return false;
	const auto hash = prefix(request, page);
	if (lookup_memory(hash, request, page, copy, unit, placement))
		return true;
	if (!files_ || !files_->lookup(hash, request, page, copy, unit))
		return false;
	/* No entry in memory: placed() has nothing to mark. */
	placement = {hash, 0};
	return true;
}

bool TranslatedCodeStore::lookup_memory(std::uint64_t hash, const StoreRequest &request, Page page,
	StoreCopy &copy, StoredCode &unit, StorePlacement &placement) noexcept
{
	auto &shard = impl_->shards[hash % shards_count];
	std::lock_guard lock{shard.mutex};
	for (const auto &slot : shard.bucket(hash)) {
		if (slot.offset_plus_one == 0 || slot.hash != hash)
			continue;
		const auto *entry = shard.entry(slot);
		if (!matches(entry->source, request) || !proves(*entry, page))
			continue;
		const auto bytes = std::span{entry->bytes(), entry->observations};
		const auto sites = std::span{entry->relocations(), entry->sites};
		// The caller owns the copy, so neither eviction nor arena
		// compaction can revoke it after we release the shard.
		std::memcpy(copy.bytes.data(), bytes.data(), bytes.size_bytes());
		std::memcpy(copy.bytes.data() + bytes.size_bytes(), sites.data(), sites.size_bytes());
		auto *code = reinterpret_cast<std::uint8_t *>(copy.bytes.data() + bytes.size_bytes() + sites.size_bytes());
		std::memcpy(code, entry->code(), entry->code_size);
		unit = {
			.SourceRIP = entry->source.rip,
			.EntryOffset = entry->entry_offset,
			.SharedStubs = entry->shared_stubs,
			.Bytes = {reinterpret_cast<const StoreByte *>(copy.bytes.data()), bytes.size()},
			.Sites = {reinterpret_cast<const StoreSite *>(copy.bytes.data() + bytes.size_bytes()), sites.size()},
			.Code = {code, entry->code_size},
		};
		placement = {hash, entry->ticket};
		return true;
	}
	return false;
}

void TranslatedCodeStore::compiled(const StoreRequest &request, Page page,
	const StoreReadRecord &reads, const StoreEmission &emission,
	StoreRecordedBytes &recorded) noexcept
{
	/* Only a unit that uses the shared stubs can be placed again. */
	if (impl_ == nullptr || !reads.Valid || reads.End <= reads.First ||
	    emission.Code.empty() || emission.Code.size() > segment_bytes ||
	    emission.Sites.size_bytes() > segment_bytes || !emission.SharedStubs ||
	    emission.EntryOffset >= emission.Code.size() || emission.EntryOffset % 4 != 0)
		return;
	std::size_t count{};
	for (auto offset = reads.First; offset < reads.End; ++offset) {
		if (!reads.Read[offset])
			continue;
		const auto value = reads.Values[offset];
		if (__atomic_load_n(page.data() + offset, __ATOMIC_RELAXED) != value)
			return;
		recorded[count++] = {offset, value};
	}
	/* With no byte to compare, any page would be served it. */
	if (count == 0)
		return;
	const auto bytes = std::span{recorded.data(), count};
	const auto size = aligned_size(sizeof(Entry) + bytes.size_bytes() +
		emission.Sites.size_bytes() + emission.Code.size_bytes());
	if (size > segment_bytes)
		return;

	const auto hash = prefix(request, page);
	if (insert(hash, request, bytes, emission) && files_)
		files_->append(hash, request, bytes, emission);
}

/* Whether the translation was not in memory yet. */
bool TranslatedCodeStore::insert(std::uint64_t hash, const StoreRequest &request,
	std::span<const StoreByte> bytes, const StoreEmission &emission) noexcept
{
	const auto size = aligned_size(sizeof(Entry) + bytes.size_bytes() +
		emission.Sites.size_bytes() + emission.Code.size_bytes());
	const auto shard_number = hash % shards_count;
	auto &shard = impl_->shards[shard_number];
	std::lock_guard lock{shard.mutex};
	auto &bucket = shard.bucket(hash);
	auto free = bucket.end();
	for (auto it = bucket.begin(); it != bucket.end(); ++it) {
		if (!it->offset_plus_one) {
			free = it;
			continue;
		}
		const auto *entry = shard.entry(*it);
		if (it->hash == hash && matches(entry->source, request) &&
		    entry->shared_stubs == emission.SharedStubs &&
		    std::ranges::equal(std::span{entry->bytes(), entry->observations}, bytes))
			return false;
	}
	if (size + shard.end[shard.head] > segment_bytes) {
		impl_->advance(shard, impl_->segments(shard_number), size);
		free = std::ranges::find_if(bucket, [](const auto &slot) { return !slot.offset_plus_one; });
	}
	if (free == bucket.end())
		return true;

	const auto offset = shard.head * segment_bytes + shard.end[shard.head];
	auto *data = shard.arena + offset;
	const Entry entry{
		.hash = hash, .ticket = ++shard.next_ticket, .source = request,
		.size = static_cast<std::uint32_t>(size),
		.code_size = static_cast<std::uint32_t>(emission.Code.size()),
		.entry_offset = emission.EntryOffset,
		.observations = static_cast<std::uint16_t>(bytes.size()),
		.sites = static_cast<std::uint16_t>(emission.Sites.size()),
		.shared_stubs = emission.SharedStubs,
	};
	std::memcpy(data, &entry, sizeof(entry));
	data += sizeof(entry);
	std::memcpy(data, bytes.data(), bytes.size_bytes());
	data += bytes.size_bytes();
	if (!emission.Sites.empty())
		std::memcpy(data, emission.Sites.data(), emission.Sites.size_bytes());
	data += emission.Sites.size_bytes();
	std::memcpy(data, emission.Code.data(), emission.Code.size_bytes());
	*free = {hash, static_cast<std::uint32_t>(offset + 1)};
	shard.end[shard.head] += size;
	return true;
}

void TranslatedCodeStore::placed(StorePlacement placement) noexcept
{
	if (placement.ticket == 0)
		return;
	auto &shard = impl_->shards[placement.hash % shards_count];
	std::lock_guard lock{shard.mutex};
	for (const auto &slot : shard.bucket(placement.hash)) {
		if (!slot.offset_plus_one || slot.hash != placement.hash)
			continue;
		auto *entry = shard.entry(slot);
		if (entry->ticket == placement.ticket) {
			entry->served = true;
			return;
		}
	}
}

} // namespace uml::cpu::x86_64::jit
