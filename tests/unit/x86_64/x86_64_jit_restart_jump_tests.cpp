// SPDX-License-Identifier: GPL-2.0-or-later
/* The jump the x86-64 JIT restarts a compile with, FEXCore's SetJump, returns
 * a second time from LongJump. A value its caller computed before the first
 * return and reads after both must still be there the second time. Unless the
 * header declares that second return, the compiler may give the stack slot of
 * such a value to one the first pass makes later, once no code of the first
 * pass reads it again. The probe holds more values across the jump than there
 * are registers to keep them in, then makes as many new ones before it jumps
 * back. */
#include <FEXCore/Utils/LongJump.h>

#include "require.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

namespace {

namespace jump = FEXCore::UncheckedLongJump;

#define VALUES(X) \
	X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) \
	X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) \
	X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) \
	X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)

constexpr std::size_t value_count = 32;

void nothing() {}
/* A call the compiler cannot see into: what is live across it has to be in a
 * saved register or a stack slot. */
void (*volatile opaque_call)() = nothing;

__attribute__((noinline)) void probe(jump::JumpBuf &buffer,
	const volatile std::uint64_t *in, volatile std::uint64_t *out)
{
#define LOAD_EARLY(i) const std::uint64_t early##i = in[i];
	VALUES(LOAD_EARLY)
	const std::uint64_t pass = jump::SetJump(buffer);
#define STORE_EARLY(i) out[i] = early##i;
	VALUES(STORE_EARLY)
	if (pass != 0)
		return;
#define LOAD_LATE(i) const std::uint64_t late##i = in[value_count + i];
	VALUES(LOAD_LATE)
	opaque_call();
#define STORE_LATE(i) out[value_count + i] = late##i;
	VALUES(STORE_LATE)
	jump::LongJump(buffer, 1);
}

} // namespace

int main()
{
	std::uint64_t in[2 * value_count];
	std::uint64_t out[2 * value_count] {};
	for (std::size_t i = 0; i < 2 * value_count; ++i)
		in[i] = 0x5eed000000000000 + i;

	jump::JumpBuf buffer {};
	probe(buffer, in, out);

	/* The second pass stores the early values over the first pass's. */
	for (std::size_t i = 0; i < 2 * value_count; ++i)
		uml::testing::require(out[i] == in[i],
			"value " + std::to_string(i) + " changed across the jump");
}
