// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/x86_64/jit/translated_code_files.hpp"
#include "cpu/x86_64/jit/translated_code_files_format.hpp"

#include <CommonCrypto/CommonCryptor.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <libproc.h>
#include <mach/mach.h>
#include <memory>
#include <pthread.h>
#include <string>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

namespace jit = uml::cpu::x86_64::jit;
namespace files = uml::cpu::x86_64::jit::files;
namespace fs = std::filesystem;
using namespace FEXCore::Context;
using namespace std::chrono_literals;

constexpr std::size_t mib = 1024U * 1024U;

fs::path root;

void require(bool condition, const char *message)
{
	if (!condition) {
		std::fprintf(stderr, "%s\n", message);
		std::exit(1);
	}
}

void remove_root()
{
	std::error_code error;
	for (const auto &entry : fs::directory_iterator{root, error})
		::chmod(entry.path().c_str(), 0700);
	fs::remove_all(root, error);
}

std::string folder(const char *name)
{
	const auto path = root / name;
	fs::remove_all(path);
	return path.string();
}

jit::TranslatedFilesKey random_key()
{
	jit::TranslatedFilesKey key;
	arc4random_buf(key.data(), key.size());
	return key;
}

constexpr jit::ImageIdentity test_image{1, 2, 3, 4};

jit::TranslatedFilesConfig config(const std::string &directory, const jit::TranslatedFilesKey &key)
{
	jit::TranslatedFilesConfig result;
	result.directory = directory;
	result.key = key;
	result.flush_interval = 60s; /* the tests say when to write */
	result.image = test_image;
	return result;
}

std::unique_ptr<jit::TranslatedCodeFiles> open_files(const jit::TranslatedFilesConfig &settings)
{
	auto result = jit::TranslatedCodeFiles::open(settings);
	require(result != nullptr, "the folder could not be opened");
	result->wait_open();
	return result;
}

/* One translation of made-up guest bytes: what FEX would hand the store. */
struct Piece {
	jit::StoreRequest request{};
	std::array<std::uint8_t, StorePageSize> page{};
	std::vector<StoreByte> bytes;
	std::vector<StoreSite> sites;
	std::vector<std::uint8_t> code;
	std::uint32_t entry_offset{};
	bool shared_stubs{};
	std::uint64_t hash{};
};

Piece make_piece(unsigned n, std::size_t code_size = 64)
{
	Piece piece;
	const auto offset = static_cast<std::uint16_t>(64 + (n % 16) * 32);
	piece.request = {0x40'0000 + (std::uint64_t{n} << 12) + offset, n % 2, {}};
	piece.request.config.Words[0] = 0x1122;
	for (std::uint16_t i = 0; i < 12; ++i) {
		const auto at = static_cast<std::uint16_t>(offset + (i < 8 ? i : i + 8));
		piece.page[at] = static_cast<std::uint8_t>(n * 7 + i);
		piece.bytes.push_back({at, piece.page[at]});
	}
	piece.code.resize(code_size);
	for (std::size_t i = 0; i < code_size; ++i)
		piece.code[i] = static_cast<std::uint8_t>(n + i * 3);
	piece.sites = {{.Offset = 4, .Kind = StoreSiteKind::RIP64},
		{.Offset = 16, .Kind = StoreSiteKind::Move32, .Register = 17},
		{.Offset = static_cast<std::uint32_t>(code_size - 4), .Kind = StoreSiteKind::BudgetStub}};
	piece.entry_offset = 8;
	piece.shared_stubs = (n & 1) != 0;
	piece.hash = (std::uint64_t{n} + 1) * 0x9e3779b97f4a7c15ULL;
	return piece;
}

void append(jit::TranslatedCodeFiles &store, const Piece &piece)
{
	store.append(piece.hash, piece.request, piece.bytes,
		{piece.entry_offset, piece.shared_stubs, piece.sites, piece.code});
}

struct Lookup {
	std::unique_ptr<jit::StoreCopy> copy{std::make_unique<jit::StoreCopy>()};
	StoredCode unit;
};

/* Whether the files hand out a translation for `piece` asked at `request`; one
 * that is handed out must be the one appended. */
bool hit(jit::TranslatedCodeFiles &store, const Piece &piece, const jit::StoreRequest &request, Lookup &out)
{
	if (!store.lookup(piece.hash, request, piece.page, *out.copy, out.unit))
		return false;
	const auto &unit = out.unit;
	require(unit.SourceRIP == piece.request.rip, "a piece lost the address it was translated at");
	require(unit.EntryOffset == piece.entry_offset && unit.SharedStubs == piece.shared_stubs,
		"a piece lost its entry");
	require(std::ranges::equal(unit.Code, piece.code), "a piece's code changed");
	require(std::ranges::equal(unit.Bytes, piece.bytes), "a piece's guest bytes changed");
	require(unit.Sites.size() == piece.sites.size() && std::ranges::equal(unit.Sites, piece.sites,
			[](const StoreSite &a, const StoreSite &b) {
				return a.Offset == b.Offset && a.Kind == b.Kind && a.Register == b.Register;
			}),
		"a piece's sites changed");
	return true;
}

bool hit(jit::TranslatedCodeFiles &store, const Piece &piece)
{
	Lookup out;
	return hit(store, piece, piece.request, out);
}

/* The segment files of a folder. */
std::vector<fs::path> segments(const std::string &directory)
{
	std::vector<fs::path> result;
	for (const auto &entry : fs::directory_iterator{directory})
		if (entry.path().extension() == ".seg")
			result.push_back(entry.path());
	std::ranges::sort(result);
	return result;
}

std::uint64_t segment_total(const std::string &directory)
{
	std::uint64_t total{};
	for (const auto &path : segments(directory))
		total += fs::file_size(path);
	return total;
}

std::vector<std::uint8_t> read_file(const fs::path &path)
{
	std::vector<std::uint8_t> result(fs::file_size(path));
	const int fd = ::open(path.c_str(), O_RDONLY);
	require(fd >= 0 && ::pread(fd, result.data(), result.size(), 0) == static_cast<ssize_t>(result.size()),
		"could not read a segment");
	(void)::close(fd);
	return result;
}

void write_file(const fs::path &path, std::span<const std::uint8_t> data)
{
	const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
	require(fd >= 0 && ::pwrite(fd, data.data(), data.size(), 0) == static_cast<ssize_t>(data.size()),
		"could not write a segment");
	(void)::close(fd);
}

/* One folder holding `pieces`, in one segment, written by a first run. */
std::string filled(const char *name, const jit::TranslatedFilesKey &key, std::span<const Piece> pieces)
{
	const auto directory = folder(name);
	auto store = open_files(config(directory, key));
	for (const auto &piece : pieces)
		append(*store, piece);
	store.reset();
	require(segments(directory).size() == 1, "one run did not leave one segment");
	return directory;
}

/* The subkey and tags as the format states them, computed apart from it. */
std::array<std::uint8_t, 32> hmac(std::span<const std::uint8_t> key, std::initializer_list<std::span<const std::uint8_t>> parts)
{
	CCHmacContext context;
	CCHmacInit(&context, kCCHmacAlgSHA256, key.data(), key.size());
	for (const auto part : parts)
		CCHmacUpdate(&context, part.data(), part.size());
	std::array<std::uint8_t, 32> result;
	CCHmacFinal(&context, result.data());
	return result;
}

std::array<std::uint8_t, 32> subkey(const jit::TranslatedFilesKey &key, const char *label)
{
	return hmac(key, {std::span{reinterpret_cast<const std::uint8_t *>(label), std::strlen(label)},
		std::span<const std::uint8_t>{test_image}});
}

void aes_block(std::span<const std::uint8_t, 16> key, const std::uint8_t *in, std::uint8_t *out)
{
	std::size_t moved{};
	require(CCCrypt(kCCEncrypt, kCCAlgorithmAES, kCCOptionECBMode, key.data(), key.size(), nullptr,
			in, 16, out, 16, &moved) == kCCSuccess && moved == 16,
		"AES failed");
}

/* GHASH as NIST SP 800-38D writes it, one bit at a time. */
std::array<std::uint8_t, 16> reference_gmac(std::span<const std::uint8_t, 16> key,
	std::span<const std::uint8_t, 12> nonce, std::span<const std::uint8_t> data)
{
	using Block = std::array<std::uint8_t, 16>;
	Block h{}, zero{};
	aes_block(key, zero.data(), h.data());
	const auto multiply = [&](const Block &x, const Block &y) {
		Block z{}, v = y;
		for (unsigned bit = 0; bit < 128; ++bit) {
			if (x[bit / 8] & (0x80U >> (bit % 8)))
				for (int i = 0; i < 16; ++i)
					z[i] ^= v[i];
			const bool low = v[15] & 1;
			for (int i = 15; i > 0; --i)
				v[i] = static_cast<std::uint8_t>(v[i] >> 1 | v[i - 1] << 7);
			v[0] >>= 1;
			if (low)
				v[0] ^= 0xe1;
		}
		return z;
	};
	Block y{};
	const auto absorb = [&](const Block &block) {
		for (int i = 0; i < 16; ++i)
			y[i] ^= block[i];
		y = multiply(y, h);
	};
	for (std::size_t at = 0; at < data.size(); at += 16) {
		Block block{};
		std::memcpy(block.data(), data.data() + at, std::min<std::size_t>(16, data.size() - at));
		absorb(block);
	}
	Block lengths{};
	const std::uint64_t bits = data.size() * 8;
	for (int i = 0; i < 8; ++i)
		lengths[i] = static_cast<std::uint8_t>(bits >> (56 - 8 * i));
	absorb(lengths);
	Block counter{}, mask{};
	std::memcpy(counter.data(), nonce.data(), nonce.size());
	counter[15] = 1;
	aes_block(key, counter.data(), mask.data());
	for (int i = 0; i < 16; ++i)
		mask[i] ^= y[i];
	return mask;
}

void gmac_known_answers()
{
	/* McGrew and Viega, test case 1: no data at all. */
	const std::array<std::uint8_t, 16> zero_key{};
	const std::array<std::uint8_t, 12> zero_nonce{};
	std::array<std::uint8_t, 16> tag;
	jit::Gmac{zero_key}.tag(zero_nonce, {}, tag);
	constexpr std::array<std::uint8_t, 16> expected{0x58, 0xe2, 0xfc, 0xce, 0xfa, 0x7e, 0x30, 0x61,
		0x36, 0x7f, 0x1d, 0x57, 0xa4, 0xe7, 0x45, 0x5a};
	require(tag == expected, "GMAC of nothing is wrong");

	std::array<std::uint8_t, 16> key;
	std::array<std::uint8_t, 12> nonce;
	std::vector<std::uint8_t> data(8192);
	arc4random_buf(key.data(), key.size());
	arc4random_buf(nonce.data(), nonce.size());
	arc4random_buf(data.data(), data.size());
	const jit::Gmac gmac{key};
	std::vector<std::size_t> lengths;
	for (std::size_t length = 0; length <= 400; ++length)
		lengths.push_back(length);
	lengths.insert(lengths.end(), {511, 512, 513, 1023, 1024, 4096, 8191, 8192});
	for (const auto length : lengths) {
		gmac.tag(nonce, std::span{data}.first(length), tag);
		require(tag == reference_gmac(key, nonce, std::span{data}.first(length)),
			"GMAC differs from the bitwise reference");
	}
	std::puts("translated files GMAC matches the reference passed");
}

void tags_as_stated()
{
	const auto key = random_key();
	const std::array pieces{make_piece(1), make_piece(2, 200)};
	const auto directory = filled("stated", key, pieces);
	const auto data = read_file(segments(directory).front());
	files::Header header;
	std::memcpy(&header, data.data(), sizeof(header));
	require(header.magic == files::magic && header.version == files::format_version &&
		header.image == test_image && header.entries == 2,
		"the header does not say what it holds");
	/* The header and the index are written again as the segment grows:
	 * their tag takes no nonce. */
	auto untagged = header;
	untagged.tag = {};
	const auto rows = std::span{data}.subspan(header.index_offset);
	const auto stated = hmac(subkey(key, "uml x86 code files 1 header"),
		{std::span{reinterpret_cast<const std::uint8_t *>(&untagged), sizeof(untagged)}, rows});
	require(std::memcmp(stated.data(), header.tag.data(), 16) == 0, "the header's tag is not its HMAC");

	const auto entry_key = subkey(key, "uml x86 code files 1 entry");
	for (std::size_t i = 0; i < header.entries; ++i) {
		files::Row row;
		std::memcpy(&row, rows.data() + i * sizeof(row), sizeof(row));
		std::array<std::uint8_t, 12> nonce;
		std::memcpy(nonce.data(), header.segment.data(), 8);
		std::memcpy(nonce.data() + 8, &row.offset, 4);
		const auto tag = reference_gmac(std::span<const std::uint8_t, 16>{entry_key.data(), 16}, nonce,
			std::span{data}.subspan(row.offset + 16, row.size - 16));
		require(std::memcmp(tag.data(), data.data() + row.offset, 16) == 0,
			"an entry's tag is not GMAC under the segment and its place");
	}
	std::puts("translated files tags as stated passed");
}

void round_trip_across_runs()
{
	const auto key = random_key();
	std::vector<Piece> pieces;
	for (unsigned n = 0; n < 40; ++n)
		pieces.push_back(make_piece(n, 64 + n * 40));
	const auto directory = folder("round");
	{
		auto first = open_files(config(directory, key));
		for (const auto &piece : pieces)
			append(*first, piece);
		require(first->counts().appended == pieces.size(), "a translation was not taken");
	}
	require(segments(directory).size() == 1, "one run did not leave one segment");
	auto second = open_files(config(directory, key));
	require(second->counts().entries == pieces.size() && second->counts().removed == 0,
		"the next run did not index what the first wrote");
	for (const auto &piece : pieces) {
		Lookup out;
		require(hit(*second, piece, piece.request, out), "a written translation was not found");
		/* The same bytes at another page: found, and it says where it
		 * was translated. */
		auto elsewhere = piece.request;
		elsewhere.rip += 0x7000;
		require(hit(*second, piece, elsewhere, out), "a shifted address missed");
		auto misaligned = piece.request;
		++misaligned.rip;
		require(!hit(*second, piece, misaligned, out), "another offset in the page was served");
		auto other = piece;
		other.page[piece.bytes.back().Offset] ^= 1;
		require(!hit(*second, other), "changed guest bytes were served");
		auto mode = piece.request;
		mode.mode ^= 1ULL << 7;
		require(!hit(*second, piece, mode, out), "another mode was served");
		auto configuration = piece.request;
		configuration.config.Words[4] ^= 1;
		require(!hit(*second, piece, configuration, out), "another configuration was served");
	}
	/* What is known is not written again. */
	for (const auto &piece : pieces)
		append(*second, piece);
	require(second->counts().known == pieces.size() && second->counts().appended == 0,
		"a translation already in a file was taken again");
	second.reset();
	require(segments(directory).size() == 1, "a run with nothing new wrote a segment");
	std::puts("translated files round trip across runs passed");
}

void another_image_or_key()
{
	const auto key = random_key();
	const std::array pieces{make_piece(3)};
	auto directory = filled("image", key, pieces);
	{
		auto settings = config(directory, key);
		settings.image = jit::ImageIdentity{9};
		auto other = open_files(settings);
		require(!hit(*other, pieces[0]), "another build was served");
		require(other->counts().removed == 1 && segments(directory).empty(),
			"another build's segment was kept");
	}
	directory = filled("key", key, pieces);
	{
		auto other = open_files(config(directory, random_key()));
		require(!hit(*other, pieces[0]), "another key was served");
		require(other->counts().removed == 1, "a segment no key opens was kept");
	}
	std::puts("translated files another image and key passed");
}

/* A power loss leaves a file short or its end unwritten: never a wrong
 * translation, never a fault. */
void cut_anywhere()
{
	const auto key = random_key();
	std::vector<Piece> pieces;
	/* Enough rows that some cuts fall inside the index. */
	for (unsigned n = 0; n < 80; ++n)
		pieces.push_back(make_piece(n, 100));
	const auto directory = filled("cut", key, pieces);
	const auto name = segments(directory).front();
	const auto whole = read_file(name);
	for (std::size_t cut = 0; cut < whole.size(); cut += 512) {
		for (const bool zeroed : {false, true}) {
			auto damaged = whole;
			if (zeroed)
				std::fill(damaged.begin() + static_cast<std::ptrdiff_t>(cut), damaged.end(), 0);
			else
				damaged.resize(cut);
			write_file(name, damaged);
			auto store = open_files(config(directory, key));
			for (const auto &piece : pieces)
				(void)hit(*store, piece);
			/* The index ends the file: losing any of it loses the
			 * segment. */
			require(store->counts().entries == 0, "a cut segment was indexed");
		}
	}
	std::puts("translated files cut anywhere passed");
}

void every_byte_flipped()
{
	const auto key = random_key();
	const std::array pieces{make_piece(5)};
	const auto directory = filled("flip", key, pieces);
	const auto name = segments(directory).front();
	const auto whole = read_file(name);
	files::Header header;
	std::memcpy(&header, whole.data(), sizeof(header));
	for (std::size_t at = 0; at < whole.size(); ++at) {
		auto damaged = whole;
		damaged[at] ^= 0x10;
		write_file(name, damaged);
		auto store = open_files(config(directory, key));
		const bool served = hit(*store, pieces[0]); /* checks what is served */
		const bool covered = at < sizeof(files::Header) || at >= files::header_bytes;
		require(!(covered && served), "a flipped byte under a tag was served");
	}
	write_file(name, whole);
	auto store = open_files(config(directory, key));
	require(hit(*store, pieces[0]), "the whole file stopped serving");
	std::puts("translated files every byte flipped passed");
}

/* Two translations of one hash, differing past the prefix, exchange their
 * entries' places. */
void swapped_entries()
{
	const auto key = random_key();
	auto first = make_piece(7);
	auto second = first;
	second.page[first.bytes.back().Offset] ^= 1;
	second.bytes.back().Value ^= 1;
	second.code.back() ^= 1;
	const std::array pieces{first, second};
	const auto directory = filled("swap", key, pieces);
	const auto name = segments(directory).front();
	auto data = read_file(name);
	files::Header header;
	std::memcpy(&header, data.data(), sizeof(header));
	std::array<files::Row, 2> rows;
	std::memcpy(rows.data(), data.data() + header.index_offset, sizeof(rows));
	require(rows[0].size == rows[1].size, "the two entries differ in size");
	std::swap_ranges(data.begin() + rows[0].offset, data.begin() + rows[0].offset + rows[0].size,
		data.begin() + rows[1].offset);
	write_file(name, data);
	auto store = open_files(config(directory, key));
	require(!hit(*store, first) && !hit(*store, second), "an entry was served out of its place");
	require(store->counts().damaged != 0, "the swap was not seen");
	std::puts("translated files swapped entries passed");
}

/* A row or a size that points outside, in a file that is otherwise tagged. */
void out_of_bounds()
{
	const auto key = random_key();
	const std::array pieces{make_piece(11)};
	const auto directory = filled("bounds", key, pieces);
	const auto name = segments(directory).front();
	const auto whole = read_file(name);
	files::Header header;
	std::memcpy(&header, whole.data(), sizeof(header));
	const files::Keys keys{key, test_image};
	for (const auto offset : {std::uint32_t{0}, std::uint32_t{8}, header.index_offset,
		     header.index_offset + 0x80'0000U, std::uint32_t{0xffff'fff8}}) {
		auto data = whole;
		files::Row row;
		std::memcpy(&row, data.data() + header.index_offset, sizeof(row));
		row.offset = offset;
		std::memcpy(data.data() + header.index_offset, &row, sizeof(row));
		auto tagged = header;
		keys.header_tag(tagged, std::span<const files::Row>{&row, 1}, tagged.tag);
		std::memcpy(data.data(), &tagged, sizeof(tagged));
		write_file(name, data);
		auto store = open_files(config(directory, key));
		require(!hit(*store, pieces[0]), "a row outside the entries was served");
		require(store->counts().damaged == 1, "a row outside the entries was not refused");
	}
	for (const auto size : {std::uint32_t{0}, std::uint32_t{39}, std::uint32_t{0x1'0000}, std::uint32_t{0x10'0000},
		     std::uint32_t{0xffff'ffff}}) {
		auto data = whole;
		std::memcpy(data.data() + files::header_bytes + offsetof(files::Entry, size), &size, sizeof(size));
		write_file(name, data);
		auto store = open_files(config(directory, key));
		require(!hit(*store, pieces[0]), "an entry of an impossible size was served");
		require(store->counts().damaged == 1, "an impossible size was not refused");
	}
	std::puts("translated files out of bounds passed");
}

/* The mapping this process holds of the file at `name`. */
std::uint8_t *mapping_of(const fs::path &name)
{
	const auto wanted = fs::canonical(name);
	std::uint64_t address{};
	proc_regionwithpathinfo info{};
	/* The kernel answers with the region at the address or the next one. */
	while (::proc_pidinfo(::getpid(), PROC_PIDREGIONPATHINFO, address, &info, sizeof(info)) ==
	       static_cast<int>(sizeof(info))) {
		if (wanted == info.prp_vip.vip_path)
			return reinterpret_cast<std::uint8_t *>(info.prp_prinfo.pri_address);
		address = info.prp_prinfo.pri_address + info.prp_prinfo.pri_size;
	}
	return nullptr;
}

/* A guest page that faults when first read, and a byte of a mapping that the
 * fault changes. */
struct Trap {
	std::uint8_t *guest;
	std::uint8_t *target;
	std::uint8_t value;
	volatile std::sig_atomic_t taken;
};
Trap trap;

void on_guest_read(int signal, siginfo_t *info, void *)
{
	const auto size = static_cast<std::size_t>(::getpagesize());
	const auto *address = static_cast<const std::uint8_t *>(info->si_addr);
	if (address < trap.guest || address >= trap.guest + size) {
		(void)std::signal(signal, SIG_DFL);
		return;
	}
	auto *page = trap.target - reinterpret_cast<std::uintptr_t>(trap.target) % size;
	if (::mprotect(page, size, PROT_READ | PROT_WRITE) != 0 || ::mprotect(trap.guest, size, PROT_READ) != 0)
		::_exit(3);
	*trap.target = trap.value;
	trap.taken = 1;
}

/* The tag is checked over the caller's copy. A lookup compares the guest's
 * bytes after it has copied an entry and before it checks the tag, so a fault
 * on the guest's page is the moment between the two, and the mapping changes
 * there. A write to the file does not reach a private mapping on this host,
 * so the fault writes the mapping itself. */
void changing_under_a_lookup()
{
	const auto key = random_key();
	const std::array pieces{make_piece(13, 600)};
	const auto directory = filled("race", key, pieces);
	const auto name = segments(directory).front();
	const auto whole = read_file(name);
	const std::size_t at = files::header_bytes + sizeof(files::Entry) + 2 * sizeof(files::Run) + 3 * 4 + 100;
	require(whole[at] == pieces[0].code[100], "the changed byte is not in the code");
	const auto size = static_cast<std::size_t>(::getpagesize());
	auto *guest = static_cast<std::uint8_t *>(
		::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
	require(guest != MAP_FAILED, "no guest page");
	std::memcpy(guest, pieces[0].page.data(), StorePageSize);

	struct sigaction action{}, old_bus{}, old_segv{};
	action.sa_sigaction = &on_guest_read;
	action.sa_flags = SA_SIGINFO;
	require(::sigaction(SIGBUS, &action, &old_bus) == 0 && ::sigaction(SIGSEGV, &action, &old_segv) == 0,
		"no fault handler");
	/* First the file holds other code and the mapping turns into what was
	 * tagged; then the file is sound and the mapping turns into other code. */
	for (const bool other_in_the_file : {true, false}) {
		const auto other = static_cast<std::uint8_t>(whole[at] ^ 1);
		auto data = whole;
		if (other_in_the_file)
			data[at] = other;
		write_file(name, data);
		auto store = open_files(config(directory, key));
		auto *mapped = mapping_of(name);
		require(mapped != nullptr && std::memcmp(mapped, files::magic.data(), files::magic.size()) == 0 &&
				mapped[at] == data[at],
			"the segment is not mapped");
		trap = {guest, mapped + at, other_in_the_file ? whole[at] : other, 0};
		require(::mprotect(guest, size, PROT_NONE) == 0, "could not arm the guest page");
		Lookup out;
		const bool served = store->lookup(pieces[0].hash, pieces[0].request,
			jit::TranslatedCodeFiles::Page{guest, StorePageSize}, *out.copy, out.unit);
		require(trap.taken == 1, "the lookup did not read the guest page");
		if (other_in_the_file)
			require(!served && store->counts().damaged == 1, "code that no tag covered was served");
		else
			require(served && std::ranges::equal(out.unit.Code, pieces[0].code),
				"the copy that was tagged was not served");
	}
	require(::sigaction(SIGBUS, &old_bus, nullptr) == 0 && ::sigaction(SIGSEGV, &old_segv, nullptr) == 0,
		"could not restore the fault handlers");
	require(::munmap(guest, size) == 0, "could not free the guest page");
	std::puts("translated files changing under a lookup passed");
}

/* Two processes' writers in one folder need no lock. */
void two_writers()
{
	const auto key = random_key();
	const auto directory = folder("two");
	std::vector<Piece> pieces;
	for (unsigned n = 0; n < 400; ++n)
		pieces.push_back(make_piece(n, 5000));
	{
		auto first = open_files(config(directory, key));
		auto second = open_files(config(directory, key));
		std::jthread other([&] {
			for (unsigned n = 1; n < pieces.size(); n += 2) {
				append(*second, pieces[n]);
				if (n % 64 == 1)
					second->flush();
			}
		});
		for (unsigned n = 0; n < pieces.size(); n += 2) {
			append(*first, pieces[n]);
			if (n % 64 == 0)
				first->flush();
		}
		other.join();
	}
	auto reader = open_files(config(directory, key));
	for (const auto &piece : pieces)
		require(hit(*reader, piece), "one writer's translation is gone");
	require(reader->counts().removed == 0, "a segment of two writers was refused");
	std::puts("translated files two writers passed");
}

void writes_stop_at_the_limit()
{
	const auto key = random_key();
	const auto directory = folder("limit");
	auto settings = config(directory, key);
	settings.limit_bytes = 3 * mib;
	{
		auto store = open_files(settings);
		for (unsigned n = 0; n < 200; ++n) {
			auto piece = make_piece(n, 60000);
			/* Seen twice, so that admission is not what stops it. */
			append(*store, piece);
			append(*store, piece);
			if (n % 8 == 7)
				store->flush();
		}
		store->flush();
		require(store->counts().dropped != 0, "writing did not stop");
		require(store->counts().disk_bytes <= settings.limit_bytes, "the files passed their limit");
	}
	require(segment_total(directory) <= settings.limit_bytes, "the folder passed its limit");
	require(segment_total(directory) > settings.limit_bytes / 2, "the folder stayed nearly empty");
	/* The next run makes room. */
	auto next = open_files(settings);
	require(next->counts().removed != 0 && next->counts().disk_bytes <= settings.limit_bytes / 8 * 7,
		"an open did not make room");
	require(segment_total(directory) <= settings.limit_bytes / 8 * 7, "the folder was not cut back");
	std::puts("translated files limit passed");
}

/* The least recently served go first, by the time a run marks them. */
void eviction_takes_the_least_recently_served()
{
	const auto key = random_key();
	const auto directory = folder("evict");
	std::array<Piece, 3> pieces{make_piece(21, 40000), make_piece(22, 40000), make_piece(23, 40000)};
	std::vector<fs::path> names;
	for (std::size_t i = 0; i < pieces.size(); ++i) {
		{
			auto store = open_files(config(directory, key));
			append(*store, pieces[i]);
		}
		for (const auto &path : segments(directory))
			if (std::ranges::find(names, path) == names.end())
				names.push_back(path);
		require(names.size() == i + 1, "a run did not leave its own segment");
		/* Each a minute older than the next. */
		std::array<timespec, 2> times{};
		times[0].tv_sec = times[1].tv_sec = std::time(nullptr) - 600 + static_cast<long>(i) * 60;
		require(::utimensat(AT_FDCWD, names[i].c_str(), times.data(), 0) == 0, "could not age a segment");
	}
	{
		auto store = open_files(config(directory, key));
		require(hit(*store, pieces[0]), "the oldest segment did not serve");
		store->flush();
	}
	auto settings = config(directory, key);
	/* Room for two of the three in seven eighths. */
	settings.limit_bytes = (fs::file_size(names[0]) * 2 + fs::file_size(names[0]) / 2) * 8 / 7;
	auto store = open_files(settings);
	require(store->counts().removed == 1, "the open did not take one segment");
	require(hit(*store, pieces[0]), "the segment that served was taken");
	require(!hit(*store, pieces[1]), "the least recently served stayed");
	require(hit(*store, pieces[2]), "a newer segment was taken");
	std::puts("translated files eviction passed");
}

/* What served first and served again last is the more recent, both across the
 * writer's looks and within one. */
void eviction_goes_by_the_last_service()
{
	const auto key = random_key();
	const std::array<Piece, 2> pieces{make_piece(31, 40000), make_piece(32, 40000)};
	for (const bool looks : {true, false}) {
		const auto directory = folder(looks ? "order-looks" : "order-once");
		for (std::size_t i = 0; i < pieces.size(); ++i) {
			auto store = open_files(config(directory, key));
			append(*store, pieces[i]);
		}
		{
			auto store = open_files(config(directory, key));
			require(hit(*store, pieces[0]), "the first piece did not serve");
			if (looks)
				store->flush();
			require(hit(*store, pieces[1]), "the second piece did not serve");
			if (looks) {
				store->flush();
				require(hit(*store, pieces[0]), "the first piece did not serve again");
			}
		}
		auto settings = config(directory, key);
		/* Room for one of the two in seven eighths. */
		settings.limit_bytes = (fs::file_size(segments(directory).front()) / 7 * 3 / 2) * 8;
		auto store = open_files(settings);
		require(store->counts().removed == 1, "the open did not take one segment");
		require(hit(*store, pieces[looks ? 0 : 1]), "the segment that served last was taken");
		require(!hit(*store, pieces[looks ? 1 : 0]), "the segment that served before it stayed");
	}
	std::puts("translated files order of service passed");
}

/* Everything until the files are half full, after that what comes twice, and
 * that is remembered across runs. */
void admission()
{
	const auto key = random_key();
	const auto directory = folder("admit");
	auto settings = config(directory, key);
	settings.limit_bytes = 8 * mib;
	const auto once = make_piece(1000, 60000);
	{
		auto store = open_files(settings);
		for (unsigned n = 0; n < 200 && store->counts().disk_bytes < settings.limit_bytes / 2; ++n) {
			append(*store, make_piece(n, 60000));
			store->flush();
		}
		const auto before = store->counts();
		require(before.refused == 0 && before.disk_bytes >= settings.limit_bytes / 2, "the files did not pass half");
		append(*store, once);
		require(store->counts().refused == 1, "a translation seen once was written when half full");
		const auto twice = make_piece(1001, 60000);
		append(*store, twice);
		append(*store, twice);
		require(store->counts().refused == 2 && store->counts().appended == before.appended + 1,
			"a translation seen twice was not written");
	}
	auto next = open_files(settings);
	append(*next, once);
	require(next->counts().refused == 0 && next->counts().appended == 1,
		"the filter forgot what an earlier run saw");
	std::puts("translated files admission passed");
}

/* No space: nothing partial stays and nothing fails. */
void full_disk()
{
	const auto key = random_key();
	const auto directory = folder("full");
	auto store = open_files(config(directory, key));
	struct rlimit old{};
	require(::getrlimit(RLIMIT_FSIZE, &old) == 0, "no file size limit to read");
	(void)std::signal(SIGXFSZ, SIG_IGN);
	/* Room for a segment's header and part of its first entry. */
	const struct rlimit small{6000, old.rlim_max};
	require(::setrlimit(RLIMIT_FSIZE, &small) == 0, "could not limit file size");
	for (unsigned n = 0; n < 40; ++n) {
		append(*store, make_piece(n, 4000));
		store->flush();
	}
	require(::setrlimit(RLIMIT_FSIZE, &old) == 0, "could not restore the file size limit");
	require(store->counts().dropped != 0, "writing to a full disk went on");
	store.reset();
	for (const auto &entry : fs::directory_iterator{directory})
		require(entry.path().extension() != ".seg" && entry.path().extension() != ".tmp",
			"a failed write left a file");
	std::puts("translated files full disk passed");
}

void read_only_folder()
{
	const auto key = random_key();
	const std::array pieces{make_piece(31)};
	const auto directory = filled("readonly", key, pieces);
	require(::chmod(directory.c_str(), 0500) == 0, "could not make the folder read only");
	{
		auto store = open_files(config(directory, key));
		require(hit(*store, pieces[0]), "a read only folder did not serve");
		for (unsigned n = 32; n < 40; ++n) {
			append(*store, make_piece(n));
			store->flush();
		}
	}
	require(segments(directory).size() == 1, "a read only folder gained a file");
	require(::chmod(directory.c_str(), 0700) == 0, "could not restore the folder");
	std::puts("translated files read only folder passed");
}

/* The writer's thread, by the name it takes. */
thread_t writer_thread()
{
	thread_act_array_t threads;
	mach_msg_type_number_t count;
	require(task_threads(mach_task_self(), &threads, &count) == KERN_SUCCESS, "no thread list");
	thread_t found = MACH_PORT_NULL;
	for (mach_msg_type_number_t i = 0; i < count; ++i) {
		const auto thread = pthread_from_mach_thread_np(threads[i]);
		std::array<char, 64> name{};
		if (thread != nullptr && pthread_getname_np(thread, name.data(), name.size()) == 0 &&
		    std::strcmp(name.data(), "x86-code-files") == 0)
			found = threads[i];
	}
	(void)vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), count * sizeof(thread_t));
	require(found != MACH_PORT_NULL, "no writer thread");
	return found;
}

/* A writer that does not run costs translations: no append waits, and what
 * it holds is bounded. */
void a_stalled_writer_drops()
{
	const auto key = random_key();
	auto store = open_files(config(folder("stall"), key));
	std::this_thread::sleep_for(200ms); /* into its wait */
	const auto writer = writer_thread();
	require(thread_suspend(writer) == KERN_SUCCESS, "could not stop the writer");
	std::size_t taken{};
	for (unsigned n = 0; n < 200; ++n)
		append(*store, make_piece(n, 60000));
	const auto counts = store->counts();
	require(thread_resume(writer) == KERN_SUCCESS, "could not start the writer");
	require(counts.dropped != 0, "a stalled writer dropped nothing");
	taken = counts.appended * 60000;
	require(taken <= 5 * mib && taken >= 3 * mib, "the writer's buffers are not four and one");
	std::puts("translated files stalled writer passed");
}

void stale_temporaries()
{
	const auto key = random_key();
	const auto directory = folder("stale");
	{
		auto store = open_files(config(directory, key));
	}
	const auto stale = fs::path{directory} / "old.seg.tmp";
	const auto live = fs::path{directory} / "new.seg.tmp";
	write_file(stale, std::array<std::uint8_t, 4>{1, 2, 3, 4});
	write_file(live, std::array<std::uint8_t, 4>{1, 2, 3, 4});
	std::array<timespec, 2> times{};
	times[0].tv_sec = times[1].tv_sec = std::time(nullptr) - 120;
	require(::utimensat(AT_FDCWD, stale.c_str(), times.data(), 0) == 0, "could not age a file");
	auto store = open_files(config(directory, key));
	require(!fs::exists(stale), "a stale temporary stayed");
	require(fs::exists(live), "a writer's temporary was taken");
	std::puts("translated files stale temporaries passed");
}

/* A process killed while it writes leaves files a later run reads whole. */
void killed_while_writing()
{
	const auto key = random_key();
	const auto directory = folder("killed");
	std::uint64_t served{};
	for (unsigned round = 0; round < 24; ++round) {
		const auto child = ::fork();
		require(child >= 0, "could not fork");
		if (child == 0) {
			auto store = open_files(config(directory, key));
			for (unsigned n = 0; n < 4000; ++n) {
				append(*store, make_piece(round * 4000 + n, 3000));
				if (n % 16 == 15)
					store->flush();
			}
			::_exit(0);
		}
		::usleep(2000 + arc4random_uniform(30000));
		(void)::kill(child, SIGKILL);
		int status{};
		require(::waitpid(child, &status, 0) == child, "lost the child");
		require(WIFSIGNALED(status) || (WIFEXITED(status) && WEXITSTATUS(status) == 0),
			"the child failed before it was killed");
		auto reader = open_files(config(directory, key));
		require(reader->counts().removed == 0, "a killed writer left a file that was refused");
		require(reader->counts().damaged == 0, "a killed writer left a damaged entry");
		for (unsigned n = 0; n < 4000; n += 7)
			served += hit(*reader, make_piece(round * 4000 + n, 3000));
	}
	require(served != 0, "no killed run left anything");
	std::puts("translated files killed while writing passed");
}

/* The store asks memory first and the files second, and a folder that cannot
 * be used leaves it as it is without one. */
void under_the_store()
{
	const auto key = random_key();
	const auto directory = folder("store");
	const auto settings = config(directory, key);
	const auto piece = make_piece(41, 128);
	const auto elsewhere = jit::StoreRequest{piece.request.rip + 0x3000, piece.request.mode, piece.request.config};
	StoreReadRecord reads;
	for (const auto &byte : piece.bytes)
		reads.Observe(byte.Offset, byte.Value);
	const StoreEmission emission{piece.entry_offset, piece.shared_stubs, piece.sites, piece.code};
	auto copy = std::make_unique<jit::StoreCopy>();
	StoredCode unit;
	jit::StorePlacement placement;
	jit::StoreRecordedBytes recorded;
	{
		jit::TranslatedCodeStore first{&settings};
		require(first.available() && first.files() != nullptr, "the store took no folder");
		first.files()->wait_open();
		first.compiled(piece.request, piece.page, reads, emission, recorded);
		require(first.files()->counts().appended == 1, "the store did not hand the translation on");
		require(first.lookup(piece.request, piece.page, *copy, unit, placement) && placement.ticket != 0,
			"memory did not answer first");
		require(first.files()->counts().hits == 0, "the files answered before memory");
		/* Kept in memory already: not handed on again. */
		first.compiled(piece.request, piece.page, reads, emission, recorded);
		require(first.files()->counts().appended == 1 && first.files()->counts().known == 0,
			"a translation in memory was handed on again");
	}
	{
		jit::TranslatedCodeStore next{&settings};
		require(next.files() != nullptr, "the next store took no folder");
		next.files()->wait_open();
		require(next.lookup(elsewhere, piece.page, *copy, unit, placement), "the files did not answer");
		require(unit.SourceRIP == piece.request.rip && placement.ticket == 0 &&
			std::ranges::equal(unit.Code, piece.code),
			"the files' answer lost where it was translated");
		next.placed(placement);
		require(next.files()->counts().hits == 1, "the files did not count their answer");
		/* Once it is in memory too, memory answers, and the file that
		 * holds it gets no second copy. */
		next.compiled(piece.request, piece.page, reads, emission, recorded);
		require(next.files()->counts().known == 1 && next.files()->counts().appended == 0,
			"a translation a file holds was written again");
		require(next.lookup(piece.request, piece.page, *copy, unit, placement) && placement.ticket != 0 &&
			next.files()->counts().hits == 1,
			"the files answered before memory");
	}
	for (const auto *bad : {"", "relative/folder", "/dev/null/folder"}) {
		auto unusable = settings;
		unusable.directory = bad;
		jit::TranslatedCodeStore store{&unusable};
		require(store.available() && store.files() == nullptr, "an unusable folder was used");
		store.compiled(piece.request, piece.page, reads, emission, recorded);
		require(store.lookup(piece.request, piece.page, *copy, unit, placement), "the store lost its memory");
	}
	jit::TranslatedCodeStore plain;
	require(plain.available() && plain.files() == nullptr, "a store without a folder made one");
	std::puts("translated files under the store passed");
}

/* Lookups and appends while the folder is still being read. */
void opening_beside_vcpus()
{
	const auto key = random_key();
	const auto directory = folder("beside");
	std::vector<Piece> pieces;
	for (unsigned n = 0; n < 3000; ++n)
		pieces.push_back(make_piece(n, 1500));
	for (unsigned run = 0; run < 4; ++run) {
		auto store = open_files(config(directory, key));
		for (unsigned n = run * 600; n < (run + 1) * 600; ++n)
			append(*store, pieces[n]);
	}
	auto settings = config(directory, key);
	settings.flush_interval = 1ms;
	auto store = jit::TranslatedCodeFiles::open(settings);
	require(store != nullptr, "the folder could not be opened");
	std::vector<std::jthread> threads;
	for (unsigned thread = 0; thread < 4; ++thread)
		threads.emplace_back([&, thread] {
			Lookup out;
			for (unsigned i = 0; i < 1500; ++i) {
				const auto &piece = pieces[(i * 7 + thread * 701) % pieces.size()];
				if (!hit(*store, piece, piece.request, out))
					append(*store, piece);
			}
		});
	threads.clear();
	store->wait_open();
	for (unsigned n = 0; n < 2400; ++n)
		require(hit(*store, pieces[n]), "an earlier run's translation is gone");
	std::puts("translated files opening beside lookups passed");
}

} // namespace

int main(int argc, char **argv)
{
	std::string base = (fs::temp_directory_path() / "uml-x86-code-files-XXXXXX").string();
	require(::mkdtemp(base.data()) != nullptr, "no temporary directory");
	root = base;
	std::atexit(remove_root);

	struct Case {
		const char *name;
		void (*run)();
	};
	/* The killed writer first: it forks, while this process has one thread. */
	constexpr std::array cases{
		Case{"killed", &killed_while_writing},
		Case{"gmac", &gmac_known_answers},
		Case{"stated", &tags_as_stated},
		Case{"round-trip", &round_trip_across_runs},
		Case{"image-key", &another_image_or_key},
		Case{"cut", &cut_anywhere},
		Case{"flip", &every_byte_flipped},
		Case{"swap", &swapped_entries},
		Case{"bounds", &out_of_bounds},
		Case{"race", &changing_under_a_lookup},
		Case{"two-writers", &two_writers},
		Case{"limit", &writes_stop_at_the_limit},
		Case{"evict", &eviction_takes_the_least_recently_served},
		Case{"order", &eviction_goes_by_the_last_service},
		Case{"admission", &admission},
		Case{"full", &full_disk},
		Case{"read-only", &read_only_folder},
		Case{"stall", &a_stalled_writer_drops},
		Case{"stale", &stale_temporaries},
		Case{"store", &under_the_store},
		Case{"beside", &opening_beside_vcpus},
	};
	bool ran{};
	for (const auto &test : cases) {
		if (argc > 1 && std::strcmp(argv[1], test.name) != 0)
			continue;
		test.run();
		ran = true;
	}
	require(ran, "no such case");
	return 0;
}
