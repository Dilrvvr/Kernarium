// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* AES-128-GMAC (NIST SP 800-38D) with a 96-bit nonce, on the arm64 AES and
 * PMULL instructions. A nonce must never be used for two different messages
 * under one key. */

#include <arm_neon.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <strings.h>

namespace uml::cpu::x86_64::jit {

/* Erases key material in a way the compiler keeps. */
inline void wipe(void *data, std::size_t size) noexcept
{
	bzero(data, size);
	__asm__ volatile("" ::"r"(data) : "memory");
}

class Gmac final {
public:
	static constexpr std::size_t tag_bytes = 16;

	Gmac(const Gmac &) = default;
	Gmac &operator=(const Gmac &) = default;
	~Gmac()
	{
		wipe(round_.data(), sizeof(round_));
		wipe(power_.data(), sizeof(power_));
	}

	explicit Gmac(std::span<const std::uint8_t, 16> key) noexcept
	{
		static constexpr std::array<std::uint8_t, 10> rcon{1, 2, 4, 8, 16, 32, 64, 128, 0x1b, 0x36};
		std::array<std::uint32_t, 44> word;
		std::memcpy(word.data(), key.data(), 16);
		for (std::size_t i = 4; i < word.size(); ++i) {
			auto last = word[i - 1];
			if (i % 4 == 0)
				last = substitute(last >> 8U | last << 24U) ^ rcon[i / 4 - 1];
			word[i] = word[i - 4] ^ last;
		}
		for (std::size_t i = 0; i < round_.size(); ++i)
			round_[i] = vreinterpretq_u8_u32(vld1q_u32(&word[i * 4]));
		wipe(word.data(), sizeof(word));
		/* GHASH reads a block's bits from the other end: reversing
		 * them makes the field ordinary polynomials. */
		power_[0] = vrbitq_u8(encrypt(vdupq_n_u8(0)));
		for (std::size_t i = 1; i < power_.size(); ++i) {
			Product product;
			product.add(power_[i - 1], power_[0]);
			power_[i] = product.reduce();
		}
	}

	void tag(std::span<const std::uint8_t, 12> nonce, std::span<const std::uint8_t> data,
		std::span<std::uint8_t, tag_bytes> out) const noexcept
	{
		auto state = vdupq_n_u8(0);
		auto at = data.data();
		auto left = data.size();
		for (; left >= 128; left -= 128, at += 128) {
			Product product;
			product.add(veorq_u8(state, load(at)), power_[7]);
			for (std::size_t i = 1; i < 8; ++i)
				product.add(load(at + i * 16), power_[7 - i]);
			state = product.reduce();
		}
		/* The rest and the block of lengths take one reduction. */
		std::array<uint8x16_t, 9> rest;
		std::size_t blocks{};
		for (; left >= 16; left -= 16, at += 16)
			rest[blocks++] = load(at);
		if (left != 0) {
			std::array<std::uint8_t, 16> last{};
			std::memcpy(last.data(), at, left);
			rest[blocks++] = load(last.data());
		}
		const auto bits = __builtin_bswap64(std::uint64_t{data.size()} * 8);
		rest[blocks++] = vrbitq_u8(vreinterpretq_u8_u64(vcombine_u64(vcreate_u64(bits), vcreate_u64(0))));
		rest[0] = veorq_u8(rest[0], state);
		if (blocks == rest.size()) {
			Product product;
			product.add(rest[0], power_[0]);
			rest[1] = veorq_u8(rest[1], product.reduce());
			for (std::size_t i = 1; i < blocks; ++i)
				rest[i - 1] = rest[i];
			--blocks;
		}
		Product product;
		for (std::size_t i = 0; i < blocks; ++i)
			product.add(rest[i], power_[blocks - 1 - i]);
		std::array<std::uint8_t, 16> counter{};
		std::memcpy(counter.data(), nonce.data(), nonce.size());
		counter[15] = 1;
		vst1q_u8(out.data(), veorq_u8(vrbitq_u8(product.reduce()), encrypt(vld1q_u8(counter.data()))));
	}

private:
	struct Product {
		uint8x16_t low{vdupq_n_u8(0)}, middle{vdupq_n_u8(0)}, high{vdupq_n_u8(0)};

		static uint8x16_t multiply(uint64_t a, uint64_t b) noexcept
		{
			return vreinterpretq_u8_p128(vmull_p64(a, b));
		}

		void add(uint8x16_t a, uint8x16_t b) noexcept
		{
			const auto x = vreinterpretq_p64_u8(a), y = vreinterpretq_p64_u8(b);
			const auto swapped = vextq_p64(y, y, 1);
			low = veorq_u8(low, vreinterpretq_u8_p128(vmull_p64(vgetq_lane_p64(x, 0), vgetq_lane_p64(y, 0))));
			high = veorq_u8(high, vreinterpretq_u8_p128(vmull_high_p64(x, y)));
			middle = veorq_u8(middle, veorq_u8(
				vreinterpretq_u8_p128(vmull_p64(vgetq_lane_p64(x, 0), vgetq_lane_p64(swapped, 0))),
				vreinterpretq_u8_p128(vmull_high_p64(x, swapped))));
		}

		/* Modulo x^128 + x^7 + x^2 + x + 1. */
		[[nodiscard]] uint8x16_t reduce() const noexcept
		{
			const auto zero = vdupq_n_u8(0);
			auto bottom = veorq_u8(low, vextq_u8(zero, middle, 8));
			auto top = veorq_u8(high, vextq_u8(middle, zero, 8));
			const auto fold = vreinterpretq_u8_p128(
				vmull_high_p64(vreinterpretq_p64_u8(top), vdupq_n_p64(0x87)));
			bottom = veorq_u8(bottom, vextq_u8(zero, fold, 8));
			top = veorq_u8(top, vextq_u8(fold, zero, 8));
			return veorq_u8(bottom, multiply(vgetq_lane_u64(vreinterpretq_u64_u8(top), 0), 0x87));
		}
	};

	static uint8x16_t load(const std::uint8_t *data) noexcept
	{
		return vrbitq_u8(vld1q_u8(data));
	}

	static std::uint32_t substitute(std::uint32_t word) noexcept
	{
		/* One round on four equal columns: the row shift changes nothing. */
		return vgetq_lane_u32(vreinterpretq_u32_u8(
			vaeseq_u8(vreinterpretq_u8_u32(vdupq_n_u32(word)), vdupq_n_u8(0))), 0);
	}

	[[nodiscard]] uint8x16_t encrypt(uint8x16_t block) const noexcept
	{
		for (std::size_t i = 0; i < 9; ++i)
			block = vaesmcq_u8(vaeseq_u8(block, round_[i]));
		return veorq_u8(vaeseq_u8(block, round_[9]), round_[10]);
	}

	std::array<uint8x16_t, 11> round_;
	std::array<uint8x16_t, 8> power_;
};

} // namespace uml::cpu::x86_64::jit
