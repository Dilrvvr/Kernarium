// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/x86_64/segments.hpp"
#include "require.hpp"
#include "scratch_backing.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <sys/mman.h>

namespace uml::test::x86_64_save_alias {

struct Dispatch {
	bool system_call;
	bool continued;
	std::size_t retired;
};

template<typename Space, typename Run, typename Held>
void check(bool alias_code, Run run, Held held)
{
	namespace x86 = uml::cpu::x86_64;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	constexpr std::uint64_t x = 0x1800'0000, w = 0x2800'0000, writer = 0x3800'0000;
	constexpr std::size_t xmm0_offset = 160;
	using ReturnCode = std::array<std::uint8_t, 7>;
	constexpr ReturnCode old_code{0xb8, 1, 0, 0, 0, 0x0f, 0x05};
	constexpr ReturnCode new_code{0xb8, 2, 0, 0, 0, 0x0f, 0x05};
	struct Form {
		const char *name;
		std::uint8_t opcode;
		std::uint8_t modrm;
	};
	constexpr Form forms[]{{"FXSAVE", 0xae, 0x03}, {"XSAVE", 0xae, 0x23},
		{"XSAVEOPT", 0xae, 0x33}, {"SLDT", 0x00, 0x03}};
	unsigned long generation = 9390;
	unsigned failures{};
	for (const auto &[name, opcode, modrm] : forms) {
		const bool save_image = opcode == 0xae;
		if (!alias_code && !save_image)
			continue;
		uml::testing::ScratchBacking frame{"uml-x86-save-frame-XXXXXX", page};
		uml::testing::ScratchBacking code{"uml-x86-save-code-XXXXXX", page};
		const std::array<std::uint8_t, 5> save{0x0f, opcode, modrm, 0x0f, 0x05};
		code.put(0, std::as_bytes(std::span(save)));
		frame.put(xmm0_offset, std::as_bytes(std::span(old_code)));
		Space space{generation++};
		space.map(writer, code, 0, PROT_READ | PROT_EXEC, 1);
		space.map(w, frame, 0, PROT_READ | PROT_WRITE, 0);
		x86::CpuState cpu{};
		cpu.segment_selectors = {0, 0x33, 0x2b, 0, 0, 0};
		(void)x86::enter_segments(cpu);
		if (alias_code) {
			space.map(x, frame, 0, PROT_READ | PROT_EXEC, 1);
			cpu.rip = x + xmm0_offset;
			uml::testing::require(run(space, cpu).system_call);
			uml::testing::require(cpu.gpr(x86::Register::rax) == 1);
			uml::testing::require(held(space, frame, x));
		}

		cpu.rip = writer;
		// SLDT without an LDT clears the low half of the immediate at X.
		cpu.gpr(x86::Register::rbx) = save_image ? w : w + xmm0_offset + 1;
		cpu.gpr(x86::Register::rax) = 2; // RFBM selects SSE.
		cpu.gpr(x86::Register::rdx) = 0;
		std::memcpy(cpu.vectors[0].data(), new_code.data(), new_code.size());
		const auto dispatch = run(space, cpu);
		if (alias_code) {
			const bool left = dispatch.continued && dispatch.retired == 1 && cpu.rip == writer + 3;
			cpu.rip = x + xmm0_offset;
			const auto next = run(space, cpu);
			const auto result = cpu.gpr(x86::Register::rax);
			const auto expected = save_image ? 2U : 0U;
			if ((save_image && !left) || !next.system_call || result != expected) {
				std::fprintf(stderr, "FAIL %s alias: left=%d, syscall=%d, RAX=%llu (expected %u)\n",
					name, left, next.system_call, static_cast<unsigned long long>(result), expected);
				++failures;
			}
		} else if (!dispatch.system_call || dispatch.retired != 2) {
			std::fprintf(stderr, "FAIL %s data: syscall=%d, retired=%zu (expected 2)\n",
				name, dispatch.system_call, dispatch.retired);
			++failures;
		}
	}
	uml::testing::require(failures == 0, "extended state save dispatch");
	std::puts(alias_code ? "PASS FXSAVE, XSAVE, XSAVEOPT and SLDT code alias" :
		"PASS FXSAVE, XSAVE, XSAVEOPT plain data");
}

} // namespace uml::test::x86_64_save_alias
