// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/x86_64/jit/translated_code_files.hpp"
#include "cpu/x86_64/jit/translated_code_files_format.hpp"

#include <CommonCrypto/CommonCryptor.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <future>
#include <initializer_list>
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

/* What a test does to a file at the moment the files map or open it, set
 * before the flag that arms it. */
struct Hooks {
	std::string cut;            /* truncated at the next mapping of a file */
	std::string watched;        /* counted opens of this path */
	bool suffix{};              /* or of any path that ends so */
	std::string replacement;    /* renamed over it at its open `swap_at` */
	std::atomic_uint swap_at{};
	std::atomic_bool cutting{}, watching{}, holding{}, released{};
	std::atomic_uint opens{};
	bool hold{};                /* the first open waits until released */
};
Hooks hooks;

/* The sizes of this thread's mappings of plain memory, while asked for. */
thread_local std::vector<std::size_t> *mapped_memory{};

} // namespace

extern "C" void *mmap(void *hint, std::size_t length, int protection,
	int flags, int descriptor, off_t offset)
{
	static auto *real_map = reinterpret_cast<decltype(&mmap)>(dlsym(RTLD_NEXT, "mmap"));
	/* Only a mapping of a file for reading: between the look at its size
	 * and here, the file is cut. */
	if (descriptor >= 0 && protection == PROT_READ && flags == MAP_PRIVATE && hooks.cutting.exchange(false) &&
	    ::ftruncate(descriptor, 0) != 0)
		(void)::truncate(hooks.cut.c_str(), 0);
	if (mapped_memory != nullptr && descriptor < 0 && flags == (MAP_PRIVATE | MAP_ANON))
		mapped_memory->push_back(length);
	return real_map(hint, length, protection, flags, descriptor, offset);
}

extern "C" int open(const char *path, int flags, ...)
{
	static auto *real_open = reinterpret_cast<int (*)(const char *, int, ...)>(dlsym(RTLD_NEXT, "open"));
	int mode{};
	if ((flags & O_CREAT) != 0) {
		va_list arguments;
		va_start(arguments, flags);
		mode = va_arg(arguments, int);
		va_end(arguments);
	}
	if (hooks.watching.load() && (hooks.suffix ?
	    std::string_view{path}.ends_with(hooks.watched) : hooks.watched == path)) {
		const auto number = ++hooks.opens;
		if (hooks.hold && number == 1) {
			hooks.holding = true;
			while (!hooks.released.load())
				::usleep(1000);
		}
		if (number == hooks.swap_at.load() && !hooks.replacement.empty())
			(void)::rename(hooks.replacement.c_str(), path);
	}
	return real_open(path, flags, mode);
}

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

std::atomic<int> signals_taken{0};

void on_process_signal(int)
{
	signals_taken.fetch_add(1);
}

/* The writer's thread takes none of the process's signals: the guest's clock
 * and interrupts are host signals, and a terminating one must reach a thread
 * that answers it. A signal sent to the process while every other thread
 * blocks it stays pending only if the writer blocks it too. */
void the_writer_takes_no_signal()
{
	constexpr std::array sent{SIGALRM, SIGCHLD, SIGWINCH, SIGIO, SIGUSR1,
		SIGUSR2, SIGPIPE, SIGHUP, SIGINT, SIGQUIT, SIGTERM};
	struct sigaction action{};
	std::array<struct sigaction, sent.size()> before;
	action.sa_handler = on_process_signal;
	sigset_t every;
	sigemptyset(&every);
	for (std::size_t i = 0; i < sent.size(); ++i) {
		sigaddset(&every, sent[i]);
		require(::sigaction(sent[i], &action, &before[i]) == 0, "could not set a handler");
	}
	sigset_t mine;
	require(::pthread_sigmask(SIG_BLOCK, nullptr, &mine) == 0, "could not read the mask");

	const auto store = open_files(config(folder("signals"), random_key()));

	sigset_t after;
	require(::pthread_sigmask(SIG_BLOCK, nullptr, &after) == 0, "could not read the mask");
	for (const int signal : sent)
		require(sigismember(&after, signal) == sigismember(&mine, signal),
			"opening changed the caller's signal mask");
	require(::pthread_sigmask(SIG_BLOCK, &every, nullptr) == 0, "could not block");
	for (const int signal : sent) {
		require(::kill(::getpid(), signal) == 0, "could not send a signal");
		std::this_thread::sleep_for(10ms);
	}
	std::this_thread::sleep_for(100ms);
	const int taken = signals_taken.load();
	/* Ignoring discards what is still pending. */
	struct sigaction ignore{};
	ignore.sa_handler = SIG_IGN;
	for (const int signal : sent)
		(void)::sigaction(signal, &ignore, nullptr);
	(void)::pthread_sigmask(SIG_SETMASK, &mine, nullptr);
	for (std::size_t i = 0; i < sent.size(); ++i)
		(void)::sigaction(sent[i], &before[i], nullptr);
	require(taken == 0, "the writer's thread took a signal of the process");
	std::puts("translated files signals passed");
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
	piece.shared_stubs = true; /* FEX's buffers reach their stubs */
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

/* An entry's tag as the format states it, with the test's own GMAC: under
 * the key HMAC gives the whole segment id, the entry's offset the nonce. */
std::array<std::uint8_t, 16> stated_entry_tag(const jit::TranslatedFilesKey &key, const files::Header &header,
	std::span<const std::uint8_t> data, const files::Row &row)
{
	const auto entry_key = subkey(key, "uml x86 code files 1 entry");
	const auto segment_key = hmac(entry_key, {std::span{header.segment}});
	std::array<std::uint8_t, 12> nonce{};
	std::memcpy(nonce.data() + 8, &row.offset, 4);
	return reference_gmac(std::span<const std::uint8_t, 16>{segment_key.data(), 16}, nonce,
		data.subspan(row.offset + 16, row.size - 16));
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

	for (std::size_t i = 0; i < header.entries; ++i) {
		files::Row row;
		std::memcpy(&row, rows.data() + i * sizeof(row), sizeof(row));
		const auto tag = stated_entry_tag(key, header, data, row);
		require(std::memcmp(tag.data(), data.data() + row.offset, 16) == 0,
			"an entry's tag is not GMAC under its segment's key and its place");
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
		/* Nothing more is written, so no buffer stays. */
		for (unsigned i = 0; i < 2000 && store->counts().buffers != 0; ++i)
			::usleep(1000);
		require(store->counts().buffers == 0, "a buffer stayed after writing stopped");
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

/* The index names a bounded number of files; no file is written past it. */
void writes_stop_with_the_index()
{
	const auto directory = folder("index");
	auto store = open_files(config(directory, random_key()));
	/* A file takes 64 kinds, so these fill one with every 64 units. */
	for (unsigned n = 0; n < 2100 * 64; ++n) {
		auto piece = make_piece(n);
		piece.request.config.Words[0] = n % 65;
		append(*store, piece);
		if (n % 128 == 127)
			store->flush();
	}
	store->flush();
	require(store->counts().segments == 2048, "the index did not fill");
	require(store->counts().dropped != 0, "writing did not stop");
	require(segments(directory).size() == 2048, "a file was written that no index names");
	std::puts("translated files index passed");
}

/* Small translations fill the index below the limit; the next open makes room
 * there too, or nothing would be written again. */
void an_open_makes_room_in_the_index()
{
	const auto directory = folder("entries");
	const auto settings = config(directory, random_key());
	const auto slots =
		jit::translated_files_index_bytes(settings.limit_bytes) / sizeof(std::uint64_t);
	unsigned made{};
	const auto append_a_file = [&made](jit::TranslatedCodeFiles &store) {
		for (std::size_t i = 0; i < files::maximum_rows; ++i)
			append(store, make_piece(made++));
		store.flush();
	};
	std::uint64_t indexed{};
	{
		auto store = open_files(settings);
		while (store->counts().dropped == 0) {
			require(made < slots, "writing did not stop");
			append_a_file(*store);
		}
		indexed = store->counts().entries;
	}
	require(indexed + files::maximum_rows > slots / 10 * 7, "the index did not fill");
	require(segment_total(directory) < settings.limit_bytes / 2, "the files neared their limit");
	auto next = open_files(settings);
	const auto kept = segments(directory).size();
	append_a_file(*next);
	require(next->counts().dropped == 0 && segments(directory).size() == kept + 1,
		"nothing was written after the open");
	const auto newest = static_cast<unsigned>(indexed) - 1;
	require(!hit(*next, make_piece(0)) && hit(*next, make_piece(newest)),
		"the oldest did not go first");
	std::puts("translated files index room passed");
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

/* No space: nothing partial stays and nothing fails. Writing ends for the run,
 * and what the folder held is still served. */
void full_disk()
{
	const auto key = random_key();
	const std::array earlier{make_piece(500)};
	const auto directory = filled("full", key, earlier);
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
	require(hit(*store, earlier[0]), "a full disk stopped serving");
	/* Once writing has ended, space that comes back is not written to. */
	store->flush();
	const auto before = store->counts();
	append(*store, make_piece(501));
	store->flush();
	require(store->counts().appended == before.appended && store->counts().dropped == before.dropped + 1 &&
		store->counts().buffers == 0, "writing did not end");
	store.reset();
	require(segments(directory).size() == 1, "a failed write left a file");
	for (const auto &entry : fs::directory_iterator{directory})
		require(entry.path().extension() != ".tmp", "a failed write left a temporary file");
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

/* iOS may remove the folder, or files of it, while the application is not
 * running. What is gone is a miss, what is left is served and the next run
 * writes again: each file stands alone under the key. */
void folder_purged_between_runs()
{
	const auto key = random_key();
	const auto directory = folder("purge");
	const std::array pieces{make_piece(601), make_piece(602)};
	for (const auto &piece : pieces) /* a file each */
		append(*open_files(config(directory, key)), piece);
	require(segments(directory).size() == 2, "the runs did not leave a file each");
	fs::remove(segments(directory).front());
	{
		auto store = open_files(config(directory, key));
		const auto counts = store->counts();
		require(counts.segments == 1 && counts.entries == 1 && counts.removed == 0 && counts.damaged == 0,
			"a file that is gone upset the other");
		const bool first_left = hit(*store, pieces[0]);
		require(first_left != hit(*store, pieces[1]), "not exactly what was left was served");
		append(*store, pieces[first_left ? 1 : 0]);
		require(store->counts().appended == 1 && store->counts().known == 0,
			"what was removed was not written again");
	}
	{
		auto store = open_files(config(directory, key));
		require(hit(*store, pieces[0]) && hit(*store, pieces[1]), "the folder was not filled again");
	}
	fs::remove_all(directory);
	{
		auto store = open_files(config(directory, key));
		const auto counts = store->counts();
		require(counts.segments == 0 && counts.entries == 0 && counts.disk_bytes == 0 && counts.removed == 0 &&
			counts.damaged == 0, "a removed folder did not start empty");
		require(!hit(*store, pieces[0]) && !hit(*store, pieces[1]), "a removed folder served");
		append(*store, pieces[0]);
	}
	require(hit(*open_files(config(directory, key)), pieces[0]), "the new folder was not written");
	std::puts("translated files purged folder passed");
}

/* Nor may a folder that goes under a run stop it: what is mapped is served,
 * and writing ends. */
void folder_purged_under_a_run()
{
	const auto key = random_key();
	const std::array earlier{make_piece(610)};
	const auto directory = filled("purge-live", key, earlier);
	auto store = open_files(config(directory, key));
	require(hit(*store, earlier[0]), "the folder did not serve");
	fs::remove_all(directory);
	require(hit(*store, earlier[0]), "a removed folder took what was mapped with it");
	for (unsigned n = 611; n < 620; ++n) {
		append(*store, make_piece(n));
		store->flush();
	}
	const auto before = store->counts();
	append(*store, make_piece(620));
	store->flush();
	require(store->counts().appended == before.appended && store->counts().dropped == before.dropped + 1 &&
		store->counts().buffers == 0, "writing into a removed folder did not end");
	require(hit(*store, earlier[0]), "the end of writing stopped the serving");
	store.reset();
	require(!fs::exists(directory), "a removed folder came back under the run");
	std::puts("translated files folder removed under a run passed");
}

/* A measurement sets the limit in the environment. The index follows it, and
 * the store gives up exactly what the files take. */
void limit_set_for_a_measurement()
{
	static_assert(jit::translated_files_memory_bytes(256 * mib) == 14 * mib &&
		jit::translated_files_memory_bytes(512 * mib) == 22 * mib &&
		jit::translated_files_memory_bytes(1024 * mib) == 38 * mib);
	struct Setting {
		const char *value;
		std::size_t limit;
	};
	for (const auto &[value, limit] : {Setting{nullptr, 256 * mib}, Setting{"256", 256 * mib},
			Setting{"512", 512 * mib}, Setting{"1024", 1024 * mib}, Setting{"", 256 * mib},
			Setting{"2048", 256 * mib}, Setting{"512M", 256 * mib}, Setting{"0", 256 * mib}}) {
		if (value != nullptr)
			(void)::setenv(jit::translated_files_limit_variable, value, 1);
		else
			(void)::unsetenv(jit::translated_files_limit_variable);
		require(jit::TranslatedFilesConfig{}.limit_bytes == limit, "the environment's limit was not taken");
	}
	(void)::unsetenv(jit::translated_files_limit_variable);
	const auto key = random_key();
	const auto piece = make_piece(700);
	for (const auto limit : {256 * mib, 512 * mib, 1024 * mib}) {
		auto settings = config(folder("limits"), key);
		settings.limit_bytes = limit;
		std::vector<std::size_t> mapped;
		{
			mapped_memory = &mapped;
			jit::TranslatedCodeStore store{&settings};
			mapped_memory = nullptr;
			require(store.available() && store.files() != nullptr, "the store took no folder");
		}
		require(std::ranges::count(mapped, limit / 32) == 1, "the index does not follow the limit");
		require(std::ranges::count(mapped,
				jit::translated_store_bytes - jit::translated_files_memory_bytes(limit)) == 1,
			"the store does not give up what the files take");
		append(*open_files(settings), piece);
		require(hit(*open_files(settings), piece), "an index of this size lost a translation");
	}
	std::puts("translated files limit setting passed");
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
	require(taken <= 7 * mib / 2 && taken >= 2 * mib, "the writer's buffers are not two and one");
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

/* The entry's tag of `row` in `data`, as the format states it, computed with
 * the test's own GMAC, and put in place. */
void retag_entry(const jit::TranslatedFilesKey &key, const files::Header &header,
	std::vector<std::uint8_t> &data, const files::Row &row)
{
	const auto tag = stated_entry_tag(key, header, data, row);
	std::memcpy(data.data() + row.offset, tag.data(), tag.size());
}

/* The segment's id is in every entry's key, all 128 bits of it: a file whose
 * id changes, its header tagged again, serves nothing. */
void the_whole_id_keys_the_entries()
{
	const auto key = random_key();
	const std::array pieces{make_piece(61)};
	const auto directory = filled("segment-key", key, pieces);
	const auto name = segments(directory).front();
	auto data = read_file(name);
	files::Header header;
	std::memcpy(&header, data.data(), sizeof(header));
	header.segment[12] ^= 1;
	const files::Keys keys{key, test_image};
	keys.header_tag(header, std::span<const files::Row>{
		reinterpret_cast<const files::Row *>(data.data() + header.index_offset), header.entries}, header.tag);
	std::memcpy(data.data(), &header, sizeof(header));
	write_file(name, data);
	auto store = open_files(config(directory, key));
	require(!hit(*store, pieces[0]), "an entry verified under half of its segment's id");
	require(store->counts().damaged == 1, "the changed id was not seen");
	std::puts("translated files segment keys passed");
}

/* A file cut between the look at its size and its mapping must not leave a
 * mapping past its end, neither when it is read at open nor when the writer
 * maps what it wrote. A reader that faulted would end the process. */
void cut_under_the_mapping()
{
	const auto key = random_key();
	const std::array pieces{make_piece(62, 40000)};
	const auto directory = filled("cut-mapping", key, pieces);
	hooks.cut = segments(directory).front().string();
	hooks.cutting = true;
	{
		auto store = open_files(config(directory, key));
		require(!hooks.cutting, "the open mapped no file");
		require(!hit(*store, pieces[0]) && store->counts().entries == 0, "a cut file was indexed");
	}
	{
		/* The writer maps a segment it has filled: more than one holds. */
		auto store = open_files(config(folder("cut-writer"), key));
		hooks.cutting = true;
		for (unsigned n = 100; n < 120; ++n)
			append(*store, make_piece(n, 60000));
		for (unsigned i = 0; i < 5000 && hooks.cutting; ++i)
			::usleep(1000);
		store->flush();
		require(!hooks.cutting, "the writer mapped no file");
		require(!hit(*store, make_piece(100, 60000)) && store->counts().entries == 0,
			"a cut file was indexed");
	}
	std::puts("translated files cut under the mapping passed");
}

/* A writer that grows its segment while another run opens the folder loses
 * nothing: the other run reads what it opened, whether the writer's new file
 * took the name before the open or after it. */
void grown_while_opening()
{
	const auto key = random_key();
	const std::array pieces{make_piece(63), make_piece(64)};
	for (const unsigned swap_at : {1U, 2U}) {
		const auto directory = folder(swap_at == 1 ? "grown-before" : "grown-after");
		std::vector<std::uint8_t> short_form, long_form;
		fs::path name;
		{
			auto writer = open_files(config(directory, key));
			append(*writer, pieces[0]);
			writer->flush();
			name = segments(directory).front();
			short_form = read_file(name);
			append(*writer, pieces[1]);
			writer->flush();
			long_form = read_file(name);
		}
		require(long_form.size() > short_form.size(), "the segment did not grow");
		write_file(name, short_form);
		const auto aside = fs::path{directory} / "grown.bin";
		write_file(aside, long_form);
		hooks.watched = name.string();
		hooks.replacement = aside.string();
		hooks.swap_at = swap_at;
		hooks.opens = 0;
		hooks.watching = true;
		auto reader = open_files(config(directory, key));
		hooks.watching = false;
		require(reader->counts().removed == 0 && fs::exists(name), "a growing segment was deleted");
		require(hit(*reader, pieces[0]), "the segment's translation was not served");
	}
	std::puts("translated files grown while opening passed");
}

/* Only a segment whose header's tag holds counts against the limit: a newer
 * file anyone made up cannot push an older one out. */
void unverified_files_push_nothing_out()
{
	const auto key = random_key();
	const std::array pieces{make_piece(65, 40000), make_piece(66, 40000)};
	const auto directory = folder("unverified");
	std::vector<fs::path> names;
	for (std::size_t i = 0; i < pieces.size(); ++i) {
		{
			auto store = open_files(config(directory, key));
			append(*store, pieces[i]);
		}
		for (const auto &path : segments(directory))
			if (std::ranges::find(names, path) == names.end())
				names.push_back(path);
		std::array<timespec, 2> times{};
		times[0].tv_sec = times[1].tv_sec = std::time(nullptr) - 600 + static_cast<long>(i) * 60;
		require(::utimensat(AT_FDCWD, names[i].c_str(), times.data(), 0) == 0, "could not age a segment");
	}
	auto newer = read_file(names[1]);
	newer[offsetof(files::Header, tag)] ^= 1;
	write_file(names[1], newer);
	std::array<timespec, 2> times{};
	times[0].tv_sec = times[1].tv_sec = std::time(nullptr) - 60;
	require(::utimensat(AT_FDCWD, names[1].c_str(), times.data(), 0) == 0, "could not age a segment");
	auto settings = config(directory, key);
	settings.limit_bytes = (fs::file_size(names[0]) + fs::file_size(names[0]) / 2) * 8 / 7;
	auto store = open_files(settings);
	require(store->counts().removed == 1 && hit(*store, pieces[0]), "a file without a tag pushed one out");
	std::puts("translated files unverified files passed");
}

/* What a translation must prove, and each field's bounds: what the writer is
 * not given, and what a file that holds a tag cannot say. */
void no_empty_proof()
{
	const auto key = random_key();
	{
		auto store = open_files(config(folder("proof-append"), key));
		auto none = make_piece(67);
		none.bytes.clear();
		append(*store, none);
		auto past = make_piece(68);
		past.entry_offset = static_cast<std::uint32_t>(past.code.size());
		append(*store, past);
		auto odd = make_piece(69);
		odd.entry_offset = 6;
		append(*store, odd);
		auto short_code = make_piece(70, 66);
		append(*store, short_code);
		auto wide = make_piece(71);
		wide.sites.back() = {.Offset = static_cast<std::uint32_t>(wide.code.size() - 8), .Kind = StoreSiteKind::Move64};
		append(*store, wide);
		auto no_register = make_piece(72);
		no_register.sites[1].Register = 31;
		append(*store, no_register);
		auto unsorted = make_piece(73);
		std::swap(unsorted.bytes[0], unsorted.bytes[1]);
		append(*store, unsorted);
		require(store->counts().appended == 0, "a translation with no proof or a bad field was taken");
	}
	std::puts("translated files no empty proof passed");
}

/* The same bounds on what a file says, its tags holding. */
void no_entry_outside_bounds()
{
	const auto key = random_key();
	const auto piece = make_piece(74);
	const auto directory = filled("proof-parse", key, std::array{piece});
	const auto name = segments(directory).front();
	const auto whole = read_file(name);
	files::Header header;
	std::memcpy(&header, whole.data(), sizeof(header));
	files::Row row;
	std::memcpy(&row, whole.data() + header.index_offset, sizeof(row));
	files::Entry head;
	std::memcpy(&head, whole.data() + row.offset, sizeof(head));
	const auto runs_at = row.offset + sizeof(files::Entry);
	const auto sites_at = runs_at + (head.runs_and_stubs & 0x7fU) * sizeof(files::Run);
	const auto code_at = sites_at + head.sites * sizeof(std::uint32_t);
	/* The page each damaged form would be served on: its own bytes. */
	struct Form {
		const char *what;
		void (*damage)(std::vector<std::uint8_t> &, files::Entry &, std::size_t, std::size_t, std::size_t);
	};
	const std::array forms{
		Form{"no bytes to prove", [](std::vector<std::uint8_t> &d, files::Entry &e, std::size_t runs,
				std::size_t sites, std::size_t) {
			/* The sites and the code move up over the runs. */
			std::memmove(d.data() + runs, d.data() + sites, e.sites * 4U + e.code_size);
			e.runs_and_stubs = 0x80;
		}},
		Form{"a run of no bytes", [](std::vector<std::uint8_t> &d, files::Entry &, std::size_t runs, std::size_t,
				std::size_t) { d[runs + sizeof(files::Run) + 2] = d[runs + sizeof(files::Run) + 3] = 0; }},
		Form{"no stubs", [](std::vector<std::uint8_t> &, files::Entry &e, std::size_t, std::size_t,
				std::size_t) { e.runs_and_stubs &= 0x7f; }},
		Form{"an entry past the code", [](std::vector<std::uint8_t> &, files::Entry &e, std::size_t, std::size_t,
				std::size_t) { e.entry_offset = e.code_size; }},
		Form{"an entry between instructions", [](std::vector<std::uint8_t> &, files::Entry &e, std::size_t,
				std::size_t, std::size_t) { e.entry_offset = 6; }},
		Form{"runs that overlap", [](std::vector<std::uint8_t> &d, files::Entry &e, std::size_t runs,
				std::size_t, std::size_t code) {
			/* The second run starts inside the first, its values the
			 * page's there. */
			files::Run first;
			std::memcpy(&first, d.data() + runs, sizeof(first));
			const std::uint16_t offset = first.offset + 4;
			std::memcpy(d.data() + runs + sizeof(files::Run), &offset, sizeof(offset));
			for (unsigned k = 0; k < 4; ++k)
				d[code + e.code_size + 8 + k] = d[code + e.code_size + 4 + k];
		}},
		Form{"code that is no whole instructions", [](std::vector<std::uint8_t> &d, files::Entry &e,
				std::size_t, std::size_t sites, std::size_t code) {
			/* The stub's site moves off the end, the values up. */
			const std::uint32_t stub = 0 | 5U << 16;
			std::memcpy(d.data() + sites + 8, &stub, sizeof(stub));
			std::memmove(d.data() + code + e.code_size - 2, d.data() + code + e.code_size, 12);
			e.code_size -= 2;
		}},
		Form{"no code", [](std::vector<std::uint8_t> &d, files::Entry &e, std::size_t, std::size_t,
				std::size_t code) {
			/* The values move up to where the code began. */
			std::memmove(d.data() + code, d.data() + code + e.code_size, 12);
			e.code_size = 0;
			e.entry_offset = 0;
			e.sites = 0;
		}},
		Form{"a site over the end", [](std::vector<std::uint8_t> &d, files::Entry &e, std::size_t,
				std::size_t sites, std::size_t) {
			const std::uint32_t packed = (e.code_size - 4) / 4 | 2U << 16;
			std::memcpy(d.data() + sites, &packed, sizeof(packed));
		}},
		Form{"a site's register that is none", [](std::vector<std::uint8_t> &d, files::Entry &, std::size_t,
				std::size_t sites, std::size_t) {
			const std::uint32_t packed = 4 / 4 | 2U << 16 | 31U << 19;
			std::memcpy(d.data() + sites, &packed, sizeof(packed));
		}},
		Form{"a site's spare bits", [](std::vector<std::uint8_t> &d, files::Entry &, std::size_t,
				std::size_t sites, std::size_t) { d[sites + 3] |= 0x80; }},
	};
	for (const auto &form : forms) {
		auto data = whole;
		auto changed = head;
		form.damage(data, changed, runs_at, sites_at, code_at);
		std::memcpy(data.data() + row.offset, &changed, sizeof(changed));
		retag_entry(key, header, data, row);
		write_file(name, data);
		auto store = open_files(config(directory, key));
		Lookup out;
		const bool served = store->lookup(piece.hash, piece.request, piece.page, *out.copy, out.unit);
		if (served)
			std::fprintf(stderr, "served: %s\n", form.what);
		require(!served, "a file's entry outside its bounds was served");
	}
	auto data = whole;
	retag_entry(key, header, data, row);
	write_file(name, data);
	auto store = open_files(config(directory, key));
	require(hit(*store, piece), "the entry the forms are made from does not serve");
	std::puts("translated files entry bounds passed");
}

/* Only a unit that uses the shared stubs can be placed, so no other is kept:
 * one of each for one translation is one, and it is the one with the stubs. */
void shared_stubs_are_one_translation()
{
	const auto key = random_key();
	const auto directory = folder("stubs");
	const auto piece = make_piece(75);
	{
		auto store = open_files(config(directory, key));
		auto without = make_piece(75);
		without.shared_stubs = false;
		append(*store, without);
		append(*store, piece);
		require(store->counts().appended == 1, "a translation without the stubs was taken");
	}
	auto next = open_files(config(directory, key));
	require(hit(*next, piece), "the translation with the stubs was not served");
	std::puts("translated files shared stubs passed");
}

/* What the folder holds is not known until it is read, and nothing is written
 * before that. */
void nothing_written_while_opening()
{
	const auto key = random_key();
	const std::array pieces{make_piece(76)};
	const auto directory = filled("opening", key, pieces);
	hooks.watched = segments(directory).front().string();
	hooks.replacement.clear();
	hooks.opens = 0;
	hooks.hold = true;
	hooks.released = false;
	hooks.holding = false;
	hooks.watching = true;
	auto store = jit::TranslatedCodeFiles::open(config(directory, key));
	require(store != nullptr, "the folder could not be opened");
	for (unsigned i = 0; i < 5000 && !hooks.holding; ++i)
		::usleep(1000);
	require(hooks.holding, "the open did not reach the file");
	append(*store, pieces[0]);
	append(*store, make_piece(77));
	const auto counts = store->counts();
	hooks.released = true;
	store->wait_open();
	hooks.watching = false;
	hooks.hold = false;
	require(counts.appended == 0 && store->counts().appended == 0, "a file was written before it was read");
	require(hit(*store, pieces[0]), "the folder was not read");
	std::puts("translated files nothing written while opening passed");
}

/* A clock that went back leaves times in the future: they are taken as now,
 * so what serves later is the more recent, and a temporary file of that kind
 * is stale. */
void a_clock_that_went_back()
{
	const auto key = random_key();
	const auto directory = folder("clock");
	const std::array pieces{make_piece(78, 40000), make_piece(79, 40000)};
	std::vector<fs::path> names;
	for (std::size_t i = 0; i < pieces.size(); ++i) {
		{
			auto store = open_files(config(directory, key));
			append(*store, pieces[i]);
		}
		for (const auto &path : segments(directory))
			if (std::ranges::find(names, path) == names.end())
				names.push_back(path);
	}
	const auto set_time = [](const fs::path &path, long from_now) {
		std::array<timespec, 2> times{};
		times[0].tv_sec = times[1].tv_sec = std::time(nullptr) + from_now;
		require(::utimensat(AT_FDCWD, path.c_str(), times.data(), 0) == 0, "could not set a time");
	};
	set_time(names[0], -600);
	set_time(names[1], 86400);
	const auto future = fs::path{directory} / "future.seg.tmp";
	write_file(future, std::array<std::uint8_t, 4>{1, 2, 3, 4});
	set_time(future, 86400);
	{
		auto store = open_files(config(directory, key));
		require(!fs::exists(future), "a temporary from the future stayed");
		require(hit(*store, pieces[0]), "the older piece did not serve");
		store->flush();
	}
	auto settings = config(directory, key);
	settings.limit_bytes = (fs::file_size(names[0]) + fs::file_size(names[0]) / 2) * 8 / 7;
	auto store = open_files(settings);
	require(hit(*store, pieces[0]), "what served last was taken for a file from the future");
	require(!hit(*store, pieces[1]), "both stayed");
	std::puts("translated files clock that went back passed");
}

/* The writer's temporary names are not made from the segment's, which anyone
 * who sees the folder could open ahead of it. */
void temporaries_have_their_own_names()
{
	const auto key = random_key();
	const auto directory = folder("temporary");
	const std::array pieces{make_piece(80), make_piece(81)};
	auto store = open_files(config(directory, key));
	append(*store, pieces[0]);
	store->flush();
	const auto name = segments(directory).front();
	const auto taken = fs::path{name.string() + ".tmp"};
	const std::array<std::uint8_t, 4> mark{9, 8, 7, 6};
	write_file(taken, mark);
	append(*store, pieces[1]);
	store->flush();
	require(fs::exists(taken) && std::ranges::equal(read_file(taken), mark),
		"the writer used a name that could be foretold");
	store.reset();
	auto next = open_files(config(directory, key));
	require(hit(*next, pieces[1]), "the second piece was not written");
	std::puts("translated files temporary names passed");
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

/* A pipe where a file is read must not hold the writer: an open for reading
 * waits for the other end unless it is told not to. */
void a_pipe_where_a_file_is_read()
{
	const auto key = random_key();
	const auto directory = folder("pipe");
	fs::create_directories(directory);
	const auto filter = fs::path{directory} / "translated.seen";
	const auto mark = fs::path{directory} / "translated.opened";
	require(::mkfifo(filter.c_str(), 0600) == 0 && ::mkfifo(mark.c_str(), 0600) == 0,
		"could not make the pipes");
	/* A writer held in an open is let go from the other end (opening both
	 * ends at once frees one held for either), so that a failure ends the
	 * test. */
	const auto opens = [&](jit::TranslatedCodeFiles &store, std::initializer_list<fs::path> pipes) {
		auto opening = std::async(std::launch::async, [&store] { store.wait_open(); });
		const bool opened = opening.wait_for(2s) == std::future_status::ready;
		if (!opened)
			for (const auto &pipe : pipes) {
				const int ends = ::open(pipe.c_str(), O_RDWR | O_NONBLOCK);
				(void)opening.wait_for(1s);
				(void)::close(ends);
			}
		return opened;
	};
	{
		auto store = jit::TranslatedCodeFiles::open(config(directory, key));
		require(store != nullptr, "the folder could not be opened");
		require(opens(*store, {mark, filter}), "a pipe where the mark or the filter goes held the writer");
	}

	/* A segment replaced by a pipe after the folder was listed. */
	const std::array pieces{make_piece(82)};
	const auto filled_directory = filled("pipe-segment", key, pieces);
	const auto replacement = fs::path{filled_directory} / "replacement";
	require(::mkfifo(replacement.c_str(), 0600) == 0, "could not make the pipe");
	hooks.watched = segments(filled_directory).front().string();
	hooks.suffix = false;
	hooks.replacement = replacement.string();
	hooks.opens = 0;
	hooks.swap_at = 1;
	hooks.watching = true;
	auto store = jit::TranslatedCodeFiles::open(config(filled_directory, key));
	require(store != nullptr, "the folder could not be opened");
	const bool opened = opens(*store, {hooks.watched});
	hooks.watching = false;
	hooks.swap_at = 0;
	hooks.replacement.clear();
	require(opened, "a pipe where a segment is read held the writer");
	require(!hit(*store, pieces[0]), "a pipe served a translation");
	std::puts("translated files pipes passed");
}

/* The folder is marked before anything of it is read, so that the mark is there
 * whatever the folder does to the run. */
void the_folder_is_marked_before_it_is_read()
{
	const auto key = random_key();
	const std::array pieces{make_piece(83)};
	const auto directory = filled("marked", key, pieces);
	const auto mark = fs::path{directory} / "translated.opened";
	require(fs::exists(mark) && fs::file_size(mark) == 0, "a run that opened the folder left no mark");
	require(fs::remove(mark), "the mark could not be taken back");
	hooks.watched = segments(directory).front().string();
	hooks.suffix = false;
	hooks.replacement.clear();
	hooks.opens = 0;
	hooks.hold = true;
	hooks.released = false;
	hooks.holding = false;
	hooks.watching = true;
	auto store = jit::TranslatedCodeFiles::open(config(directory, key));
	require(store != nullptr, "the folder could not be opened");
	for (unsigned i = 0; i < 5000 && !hooks.holding; ++i)
		::usleep(1000);
	require(hooks.holding, "the open did not reach the file");
	const bool marked = fs::exists(mark);
	hooks.released = true;
	store->wait_open();
	hooks.watching = false;
	hooks.hold = false;
	require(marked, "the folder was read before it was marked");
	std::puts("translated files mark passed");
}

/* Ending the files waits for the writer only so long: one held in a call on a
 * file does not keep the guest from ending, and finishes with what it holds. */
void a_writer_that_does_not_return_is_left_behind()
{
	const auto key = random_key();
	const std::array pieces{make_piece(84)};
	const auto directory = folder("stuck");
	auto settings = config(directory, key);
	settings.stop_bound = 200ms;
	auto store = open_files(settings);
	append(*store, pieces[0]);
	hooks.watched = ".tmp";
	hooks.suffix = true;
	hooks.replacement.clear();
	hooks.opens = 0;
	hooks.hold = true;
	hooks.released = false;
	hooks.holding = false;
	hooks.watching = true;
	const auto before = std::chrono::steady_clock::now();
	auto ending = std::async(std::launch::async, [&store] { store.reset(); });
	const bool returned = ending.wait_for(5s) == std::future_status::ready;
	const auto took = std::chrono::steady_clock::now() - before;
	const bool held = hooks.holding;
	const auto written = segments(directory).size();
	hooks.released = true;
	hooks.watching = false;
	hooks.hold = false;
	hooks.suffix = false;
	require(held, "the writer was not held");
	require(returned, "the end waited for a writer that could not finish");
	require(took >= 200ms, "the end did not wait for the writer");
	require(written == 0, "the writer finished while it was held");
	for (unsigned i = 0; i < 5000 && segments(directory).empty(); ++i)
		::usleep(1000);
	require(segments(directory).size() == 1, "the writer left behind did not finish");
	/* It ends after its last file; this process must not leave before. */
	::usleep(200'000);
	auto next = open_files(config(directory, key));
	require(hit(*next, pieces[0]), "what the writer left behind held was not kept");
	std::puts("translated files writer left behind passed");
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
		Case{"signals", &the_writer_takes_no_signal},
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
		Case{"index", &writes_stop_with_the_index},
		Case{"index-room", &an_open_makes_room_in_the_index},
		Case{"evict", &eviction_takes_the_least_recently_served},
		Case{"order", &eviction_goes_by_the_last_service},
		Case{"admission", &admission},
		Case{"full", &full_disk},
		Case{"purge", &folder_purged_between_runs},
		Case{"purge-live", &folder_purged_under_a_run},
		Case{"limit-setting", &limit_set_for_a_measurement},
		Case{"read-only", &read_only_folder},
		Case{"stall", &a_stalled_writer_drops},
		Case{"stale", &stale_temporaries},
		Case{"store", &under_the_store},
		Case{"beside", &opening_beside_vcpus},
		Case{"segment-key", &the_whole_id_keys_the_entries},
		Case{"cut-mapping", &cut_under_the_mapping},
		Case{"grown", &grown_while_opening},
		Case{"unverified", &unverified_files_push_nothing_out},
		Case{"proof", &no_empty_proof},
		Case{"proof-file", &no_entry_outside_bounds},
		Case{"stubs", &shared_stubs_are_one_translation},
		Case{"opening", &nothing_written_while_opening},
		Case{"clock", &a_clock_that_went_back},
		Case{"temporary", &temporaries_have_their_own_names},
		Case{"pipe", &a_pipe_where_a_file_is_read},
		Case{"mark", &the_folder_is_marked_before_it_is_read},
		Case{"stuck", &a_writer_that_does_not_return_is_left_behind},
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
