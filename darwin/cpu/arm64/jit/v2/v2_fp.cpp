// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_fp.hpp"

#include "cpu/arm64/detail/bfloat_conversion.hpp"
#include "cpu/arm64/detail/bfloat_dot.hpp"
#include "cpu/arm64/detail/bfloat_matrix.hpp"
#include "cpu/arm64/detail/bfloat_multiply.hpp"
#include "cpu/arm64/detail/floating_arithmetic.hpp"
#include "cpu/arm64/detail/floating_compare.hpp"
#include "cpu/arm64/detail/floating_complex.hpp"
#include "cpu/arm64/detail/floating_fused.hpp"
#include "cpu/arm64/detail/floating_horizontal.hpp"
#include "cpu/arm64/detail/floating_integer_conversion.hpp"
#include "cpu/arm64/detail/floating_reciprocal.hpp"
#include "cpu/arm64/detail/floating_round.hpp"
#include "cpu/arm64/detail/half_fused_long.hpp"
#include "cpu/arm64/detail/instruction_primitives.hpp"
#include "cpu/arm64/detail/simd_floating_classes.hpp"

#include <bit>

namespace uml::cpu::arm64::jit::v2 {

namespace {

namespace detail = ::uml::cpu::arm64::detail;
using ::uml::cpu::ArmFeature;
using ::uml::cpu::HostCapabilities;
using General = FpForm::General;

/* The decision of decode_fp(): the word is not lowered, or it is, with the
 * register field that names a general register. */
using Form = std::optional<FpForm>;

[[nodiscard]] Form none() noexcept
{
	return std::nullopt;
}

[[nodiscard]] Form yes(General general = General::none) noexcept
{
	return FpForm{general};
}

[[nodiscard]] Form when(bool ok, General general = General::none) noexcept
{
	return ok ? yes(general) : none();
}

/* JitCompilerFamilies::host_supports_floating_type. */
[[nodiscard]] bool floating_type_ok(const HostCapabilities &host,
				    std::uint32_t w) noexcept
{
	const unsigned type = (w >> 22) & 3U;
	return type != 2U && host.floating_point && (type != 3U || host.fp16);
}

/* emit_floating_unary: scalar FABS and FNEG, the half and the single and
 * double vector forms. */
[[nodiscard]] bool floating_unary_ok(const HostCapabilities &host,
				     std::uint32_t w) noexcept
{
	if (!host.floating_point)
		return false;
	bool valid = false;
	bool vector = false;
	bool fp16 = false;
	if ((w & 0xff20'7c00U) == 0x1e20'4000U) {
		const unsigned operation = (w >> 15) & 63U;
		const unsigned type = (w >> 22) & 3U;
		valid = (operation == 1U || operation == 2U) && type != 2U;
		fp16 = type == 3U;
	} else {
		vector = true;
		const bool q = (w & 0x4000'0000U) != 0;
		const auto half_operation = w & 0xbfff'fc00U;
		const auto ordinary_operation = w & 0xbf3f'fc00U;
		if (half_operation == 0x0ef8'f800U || half_operation == 0x2ef8'f800U) {
			valid = true;
			fp16 = true;
		} else if (ordinary_operation == 0x0e20'f800U ||
			   ordinary_operation == 0x2e20'f800U ||
			   ordinary_operation == 0x2e21'f800U) {
			const bool is_double = (w & 0x0040'0000U) != 0;
			valid = (w & 0x0080'0000U) != 0 && (!is_double || q);
		}
	}
	return valid && !(vector && !host.advanced_simd) && !(fp16 && !host.fp16);
}

/* emit_floating_precision_convert: the BF16 conversions, the vector FCVTN,
 * FCVTL and FCVTXN, and the scalar FCVT between precisions. */
[[nodiscard]] bool precision_convert_ok(const HostCapabilities &host,
					std::uint32_t w) noexcept
{
	if (detail::decode_bfloat_conversion(w).recognized)
		return host.has(ArmFeature::bf16);
	const auto vector = detail::decode_simd_floating_precision_vector(w);
	if (vector.recognized)
		return vector.valid && host.advanced_simd;
	if ((w & 0xff20'7c00U) != 0x1e20'4000U)
		return false;
	const unsigned operation = (w >> 15) & 63U;
	if (operation < 4U || operation > 7U)
		return false;
	const unsigned source_type = (w >> 22) & 3U;
	const unsigned destination_type = (w >> 15) & 3U;
	return !(source_type == 2U || destination_type == 2U ||
		 source_type == destination_type || !host.floating_point ||
		 ((source_type == 3U || destination_type == 3U) && !host.fp16));
}

/* emit_simd_shift_immediate. */
[[nodiscard]] bool shift_immediate_ok(const HostCapabilities &host,
				      std::uint32_t w) noexcept
{
	if (!host.advanced_simd)
		return false;
	const bool vector = (w & 0x9f00'0400U) == 0x0f00'0400U;
	const bool scalar = (w & 0xdf00'0400U) == 0x5f00'0400U;
	if (!vector && !scalar)
		return false;
	const unsigned opcode = (w >> 11) & 31U;
	const bool alternate = (w & 0x2000'0000U) != 0;
	if (opcode != 0U && opcode != 2U && opcode != 4U && opcode != 6U &&
	    opcode != 8U && opcode != 10U && opcode != 12U && opcode != 14U &&
	    opcode != 16U && opcode != 17U && opcode != 18U && opcode != 19U)
		return false;
	if ((opcode == 8U || opcode == 12U) && !alternate)
		return false;
	const unsigned encoded = (w >> 16) & 0x7fU;
	if (encoded < 8U)
		return false;
	const unsigned lane_bits = std::bit_floor(encoded);
	if (lane_bits > 64U)
		return false;
	const bool q = (w & 0x4000'0000U) != 0;
	const bool narrow = opcode >= 16U;
	const bool saturating_left = opcode == 12U || opcode == 14U;
	if (narrow) {
		return !(encoded >= 64U || (scalar && opcode <= 17U && !alternate));
	}
	if (scalar && !saturating_left && lane_bits != 64U)
		return false;
	const unsigned vector_bits = scalar ? lane_bits : q ? 128U : 64U;
	if (lane_bits > vector_bits || (!scalar && lane_bits == 64U && !q))
		return false;
	const bool shift_left = opcode == 10U || opcode == 12U || opcode == 14U;
	const unsigned shift =
		shift_left ? encoded - lane_bits : 2U * lane_bits - encoded;
	return !((shift_left && shift >= lane_bits) ||
		 (!shift_left && (shift == 0U || shift > lane_bits)));
}

/* valid_simd_three_same_integer. */
[[nodiscard]] bool three_same_integer_valid(std::uint32_t w) noexcept
{
	const bool vector = (w & 0x9f20'0400U) == 0x0e20'0400U;
	const bool scalar = (w & 0xdf20'0400U) == 0x5e20'0400U;
	if (!vector && !scalar)
		return false;
	const unsigned opcode = (w >> 11) & 31U;
	if (opcode >= 24U)
		return false;
	const bool q = (w & 0x4000'0000U) != 0;
	const bool unsigned_group = (w & 0x2000'0000U) != 0;
	const unsigned size = (w >> 22) & 3U;
	if (scalar) {
		if (opcode == 1U || opcode == 5U || opcode == 9U || opcode == 11U)
			return true;
		if (opcode == 6U || opcode == 7U || opcode == 8U || opcode == 10U ||
		    opcode == 16U || opcode == 17U)
			return size == 3U;
		return opcode == 22U && (size == 1U || size == 2U);
	}
	if (opcode == 3U)
		return true;
	if (!q && size == 3U)
		return false;
	if (size == 3U)
		return opcode == 1U || opcode == 5U || opcode == 6U || opcode == 7U ||
		       opcode == 8U || opcode == 9U || opcode == 10U || opcode == 11U ||
		       opcode == 16U || opcode == 17U ||
		       (opcode == 23U && !unsigned_group);
	if (opcode == 19U && unsigned_group)
		return size == 0U;
	if (opcode == 22U)
		return size == 1U || size == 2U;
	if (opcode == 23U)
		return !unsigned_group;
	return true;
}

/* The two-register integer miscellaneous class: recognized, then valid. */
[[nodiscard]] bool two_register_integer_valid(std::uint32_t w) noexcept
{
	const bool vector = (w & 0x9f3e'0c00U) == 0x0e20'0800U;
	const bool scalar = (w & 0xdf3e'0c00U) == 0x5e20'0800U;
	const unsigned opcode = (w >> 12) & 31U;
	const bool unsigned_group = (w & 0x2000'0000U) != 0;
	const bool q = (w & 0x4000'0000U) != 0;
	const unsigned size = (w >> 22) & 3U;
	switch (opcode) {
	case 2:
	case 4:
	case 6:
		return vector && size < 3U;
	case 3:
	case 7:
		return scalar || q || size < 3U;
	case 11:
		return scalar ? size == 3U : q || size < 3U;
	case 18:
		return size < 3U && (unsigned_group || vector);
	case 19:
		return size < 3U && unsigned_group && vector;
	case 20:
		return size < 3U;
	default:
		return false;
	}
}

/* emit_simd_general_move's classes and its checks; `to_general` says that
 * the destination is a general register. */
[[nodiscard]] std::optional<General> general_move(
	const HostCapabilities &host, std::uint32_t w) noexcept
{
	const auto opcode = w & 0xffff'fc00U;
	bool to_general = (w & 0xbfe0'fc00U) == 0x0e00'3c00U ||
			  (w & 0xbfe0'fc00U) == 0x0e00'2c00U;
	if (to_general) {
		const bool signed_move = (w & 0x1000U) == 0;
		const auto lane = detail::decode_simd_lane_index((w >> 16) & 31U);
		const bool wide = (w & 0x4000'0000U) != 0;
		if (!lane ||
		    (signed_move ? lane->element_shift >= (wide ? 3U : 2U)
				 : (wide ? lane->element_shift != 3U
					 : lane->element_shift >= 3U)))
			return std::nullopt;
	} else {
		switch (opcode) {
		case 0x1ee6'0000U:
		case 0x9ee6'0000U:
		case 0x9e66'0000U:
		case 0x1e26'0000U:
		case 0x9eae'0000U:
			to_general = true;
			break;
		case 0x9e67'0000U:
		case 0x1ee7'0000U:
		case 0x9ee7'0000U:
		case 0x1e27'0000U:
		case 0x9eaf'0000U:
			break;
		default:
			return std::nullopt;
		}
		if ((opcode == 0x1ee6'0000U || opcode == 0x9ee6'0000U ||
		     opcode == 0x1ee7'0000U || opcode == 0x9ee7'0000U) &&
		    !host.fp16)
			return std::nullopt;
	}
	return to_general ? General::destination : General::source;
}

} // namespace

/* The legacy decoder's chain (JitCompiler::emit_instruction, from its first
 * floating-point class to its last), in its order, because the classes
 * overlap and the first that recognizes a word owns it: a word the legacy
 * decoder rejects, or has no native form for, ends the chain with no form,
 * and a class that the legacy emitters lower as the host's own word ends it
 * with one. */
std::optional<FpForm> decode_fp(std::uint32_t w,
				const HostCapabilities &host) noexcept
{
	/* The scalar floating-point and Advanced SIMD data-processing class. */
	if ((w & 0x0e00'0000U) != 0x0e00'0000U ||
	    detail::unallocated_simd_floating_class(w))
		return none();
	/* FJCVTZS leaves the flags to a correction on some hosts. */
	if ((w & 0xffff'fc00U) == 0x1e7e'0000U)
		return none();
	if (const auto d = detail::decode_floating_to_integer(w); d.recognized)
		return when(d.valid &&
				       !((d.destination_gpr && !host.floating_point) ||
					 (!d.destination_gpr && !host.advanced_simd) ||
					 (d.source_width == 16U && !host.fp16)),
			       d.destination_gpr ? General::destination
						 : General::none);
	/* FEAT_FP8 is not implemented by the virtual CPU. */
	if ((w & 0xbf3f'fc00U) == 0x2e21'7800U || (w & 0xbfa0'fc00U) == 0x0e00'f400U ||
	    (w & 0xbf80'f400U) == 0x0f00'0000U || (w & 0xbfa0'fc00U) == 0x0e00'fc00U ||
	    (w & 0xbfc0'f400U) == 0x0fc0'0000U || (w & 0xbfe0'fc00U) == 0x0ec0'fc00U ||
	    (w & 0xbf80'f400U) == 0x2f00'8000U || (w & 0xbfa0'fc00U) == 0x0e00'c400U ||
	    (w & 0xff60'fc00U) == 0x6e00'ec00U)
		return none();
	/* FCADD and FCMLA stay on the legacy backend. */
	if (detail::decode_floating_complex(w).recognized)
		return none();
	const unsigned reduce_opcode = (w >> 12) & 31U;
	if ((w & 0x9f3e'0c00U) == 0x0e30'0800U &&
	    (reduce_opcode == 3U || reduce_opcode == 10U || reduce_opcode == 26U ||
	     reduce_opcode == 27U)) {
		const bool unsigned_group = (w & 0x2000'0000U) != 0;
		const bool q = (w & 0x4000'0000U) != 0;
		const unsigned size = (w >> 22) & 3U;
		return when(!(size > 2U || (!q && size == 2U) ||
				 (reduce_opcode == 27U && unsigned_group)) &&
			       host.advanced_simd);
	}
	if ((w & 0xff20'fc00U) == 0x1e20'2000U) {
		const unsigned type = (w >> 22) & 3U;
		const bool compare_zero = (w & 8U) != 0U;
		if (type == 2U || (w & 7U) != 0U ||
		    (compare_zero && ((w >> 16) & 31U) != 0U))
			return none();
		return when(floating_type_ok(host, w));
	}
	if ((w & 0xff20'0c00U) == 0x1e20'0400U || (w & 0xff20'0c00U) == 0x1e20'0c00U ||
	    (w & 0xff20'1fe0U) == 0x1e20'1000U || (w & 0xff3f'fc00U) == 0x1e20'4000U)
		return when(floating_type_ok(host, w));
	if (const auto d = detail::decode_simd_floating_compare(w); d.recognized)
		return when(d.valid && host.advanced_simd &&
			       !(d.width == 16U && !host.fp16));
	const bool scalar_precision_allocation =
		(w & 0xff20'7c00U) == 0x1e20'4000U && ((w >> 15) & 0x3fU) >= 4U &&
		((w >> 15) & 0x3fU) <= 7U;
	if (scalar_precision_allocation) {
		const unsigned source_type = (w >> 22) & 3U;
		const unsigned destination_type = (w >> 15) & 3U;
		const bool separate = source_type == 1U && destination_type == 2U;
		if (!separate && (source_type == 2U || destination_type == 2U ||
				  source_type == destination_type))
			return none();
		if (!separate)
			return when(precision_convert_ok(host, w));
	}
	if (precision_convert_ok(host, w))
		return yes();
	if (const auto d = detail::decode_floating_round(w); d.recognized)
		return when(d.valid && host.floating_point &&
			       (d.scalar || host.advanced_simd) &&
			       !(d.width == 16U && !host.fp16) &&
			       !(detail::is_sized_round(d.operation) &&
				 !host.has(ArmFeature::frintts)));
	const auto scalar_sign_operation = w & 0xff3f'fc00U;
	const auto half_sign_operation = w & 0xbfff'fc00U;
	const auto vector_sign_operation = w & 0xbf3f'fc00U;
	const bool scalar_sign = scalar_sign_operation == 0x1e20'c000U ||
				 scalar_sign_operation == 0x1e21'4000U;
	const bool half_sign = half_sign_operation == 0x0ef8'f800U ||
			       half_sign_operation == 0x2ef8'f800U;
	const bool vector_sign = vector_sign_operation == 0x0e20'f800U ||
				 vector_sign_operation == 0x2e20'f800U;
	if (scalar_sign || half_sign || vector_sign) {
		const unsigned type = (w >> 22) & 3U;
		const bool q = (w & 0x4000'0000U) != 0;
		const bool valid = scalar_sign
					   ? type != 2U
					   : half_sign || ((w & 0x0080'0000U) != 0 &&
							   ((w & 0x0040'0000U) == 0 || q));
		return when(valid && floating_unary_ok(host, w));
	}
	if (floating_unary_ok(host, w))
		return yes();
	if (const auto d = detail::decode_floating_horizontal(w); d.recognized) {
		const bool scalar_fp =
			d.form == detail::FloatingHorizontalForm::scalar_binary &&
			d.operation !=
				detail::FloatingHorizontalOperation::absolute_difference;
		return when(d.valid &&
			       !(scalar_fp ? !host.floating_point : !host.advanced_simd) &&
			       !(d.width == 16U && !host.fp16));
	}
	if (const auto d = detail::decode_floating_reciprocal(w); d.recognized)
		return when(d.valid && host.advanced_simd &&
			       !(d.width == 16U && !host.fp16));
	/* FSCALE belongs to FEAT_FP8. */
	if ((w & 0xbfe0'fc00U) == 0x2ec0'3c00U || (w & 0xbfa0'fc00U) == 0x2ea0'fc00U)
		return none();
	if (const auto d = detail::decode_integer_to_floating(w); d.recognized)
		return when(d.valid &&
			       !((d.source_gpr && !host.floating_point) ||
				 (!d.source_gpr && !host.advanced_simd) ||
				 (d.destination_width == 16U && !host.fp16)),
			       d.source_gpr ? General::source : General::none);
	/* FEAT_F16F32DOT is not implemented: FDOT is undefined. */
	if (((w & 0xafe0'fc00U) == 0x0e80'fc00U || (w & 0xafc0'f400U) == 0x0f40'9000U) &&
	    ((w & 0x1000'0000U) == 0U ||
	     !detail::decode_fused_floating_arithmetic(w).recognized))
		return none();
	if (detail::decode_half_fused_long(w).recognized)
		return when(host.has(ArmFeature::fhm));
	if ((w & 0x9fe0'fc00U) == 0x0ec0'ec00U || (w & 0xbfe0'fc00U) == 0x0e40'ec00U ||
	    detail::reserved_half_fused_long(w))
		return none();
	if (const auto d = detail::decode_fused_floating_arithmetic(w); d.recognized)
		return when(d.valid && host.floating_point &&
			       (d.scalar || host.advanced_simd) &&
			       !(d.width == 16U && !host.fp16));
	if (const auto d = detail::decode_basic_floating_arithmetic(w); d.recognized)
		return when(d.valid && host.floating_point &&
			       (d.scalar || host.advanced_simd) &&
			       !(d.width == 16U && !host.fp16));
	if (detail::decode_bfloat_dot(w).recognized ||
	    detail::decode_bfloat_matrix_multiply(w) ||
	    detail::decode_bfloat_multiply_long(w).recognized)
		return when(host.has(ArmFeature::bf16));
	/* The reduced-precision cells next to them. */
	if ((w & 0xbf20'fc00U) == 0x2e00'fc00U) {
		const unsigned size = (w >> 22) & 3U;
		if (size == 0U || size == 2U)
			return none();
	}
	if ((w & 0xbf20'fc00U) == 0x2e00'ec00U) {
		const bool q = (w & 0x4000'0000U) != 0U;
		const unsigned size = (w >> 22) & 3U;
		if ((!q && size == 1U) || (q && size == 3U))
			return none();
	}
	if ((w & 0xbfe0'8400U) == 0x2e00'0000U) {
		const bool q = (w & 0x4000'0000U) != 0;
		const unsigned offset = (w >> 11) & 15U;
		return when(!(!q && offset >= 8U) && host.advanced_simd);
	}
	/* FEAT_LUT is not implemented. */
	if ((w & 0xff20'8c00U) == 0x4e00'0000U && (w & 0x00c0'0000U) != 0U)
		return none();
	if ((w & 0xbfe0'8c00U) == 0x0e00'0000U)
		return when(host.advanced_simd);
	const auto permute_operation = w & 0xbf20'fc00U;
	if (permute_operation == 0x0e00'1800U || permute_operation == 0x0e00'2800U ||
	    permute_operation == 0x0e00'3800U || permute_operation == 0x0e00'5800U ||
	    permute_operation == 0x0e00'6800U || permute_operation == 0x0e00'7800U) {
		const bool q = (w & 0x4000'0000U) != 0;
		return when(!(!q && ((w >> 22) & 3U) == 3U) && host.advanced_simd);
	}
	if ((w & 0xffff'8c00U) == 0x4e28'0800U) {
		const unsigned operation = (w >> 12) & 7U;
		return when(operation >= 4U && host.advanced_simd && host.aes);
	}
	if ((w & 0xbf20'fc00U) == 0x0e20'e000U) {
		const unsigned size = (w >> 22) & 3U;
		return when((size == 0U || size == 3U) && host.advanced_simd &&
			       !(size == 3U && !host.pmull));
	}
	const bool sha_three = (w & 0xffe0'8c00U) == 0x5e00'0000U;
	const bool sha_two = (w & 0xffff'cc00U) == 0x5e28'0800U;
	if (sha_three || sha_two) {
		const unsigned operation = (w >> 12) & (sha_three ? 7U : 3U);
		if ((sha_three && operation == 7U) || (sha_two && operation == 3U))
			return none();
		const bool sha1 = sha_three ? operation <= 3U : operation <= 1U;
		const bool sha2 =
			sha_three ? operation >= 4U && operation <= 6U : operation == 2U;
		return when((sha1 || sha2) && !(sha1 && !host.sha1) &&
			       !(sha2 && !host.sha2));
	}
	const auto sha512_operation = w & 0xffe0'fc00U;
	if (sha512_operation == 0xce60'8000U || sha512_operation == 0xce60'8400U ||
	    sha512_operation == 0xce60'8800U || (w & 0xffff'fc00U) == 0xcec0'8000U)
		return when(host.sha512);
	if ((w & 0xffe0'f000U) == 0xce60'c000U || (w & 0xffe0'8000U) == 0xce40'0000U ||
	    (w & 0xffe0'c000U) == 0xce40'8000U || (w & 0xffe0'8000U) == 0xce60'0000U ||
	    (w & 0xffff'fc00U) == 0xcec0'8400U || (w & 0xffff'fc00U) == 0xcec0'8800U ||
	    (w & 0xffff'fc00U) == 0xcec0'8c00U)
		return none();
	if ((w & 0xffe0'8000U) == 0xce00'0000U || (w & 0xffe0'8000U) == 0xce20'0000U ||
	    sha512_operation == 0xce60'8c00U || (w & 0xffe0'0000U) == 0xce80'0000U)
		return when(host.sha3);
	const auto high_narrow = w & 0x9f20'fc00U;
	if (high_narrow == 0x0e20'4000U || high_narrow == 0x0e20'6000U)
		return when(((w >> 22) & 3U) != 3U && host.advanced_simd);
	const bool widening_vector = (w & 0x9f20'0c00U) == 0x0e20'0000U;
	const bool widening_scalar = (w & 0xdf20'0c00U) == 0x5e20'0000U;
	const unsigned widening_operation = (w >> 12) & 15U;
	if ((widening_vector || widening_scalar) && widening_operation != 4U &&
	    widening_operation != 6U && widening_operation != 14U) {
		const bool unsigned_values = (w & 0x2000'0000U) != 0;
		const unsigned size = (w >> 22) & 3U;
		const bool saturating = widening_operation == 9U ||
					widening_operation == 11U ||
					widening_operation == 13U;
		const bool valid =
			size < 3U &&
			(widening_scalar
				 ? saturating && !unsigned_values && size != 0U
			 : saturating ? !unsigned_values && size != 0U
				      : widening_operation <= 3U || widening_operation == 5U ||
					widening_operation == 7U || widening_operation == 8U ||
					widening_operation == 10U || widening_operation == 12U);
		return when(valid && host.advanced_simd);
	}
	if ((w & 0xbf3f'fc00U) == 0x0e21'2800U && ((w >> 22) & 3U) != 3U)
		return when(host.advanced_simd);
	const bool two_register_vector = (w & 0x9f3e'0c00U) == 0x0e20'0800U;
	const bool two_register_scalar = (w & 0xdf3e'0c00U) == 0x5e20'0800U;
	const unsigned two_register_opcode = (w >> 12) & 31U;
	if ((two_register_vector || two_register_scalar) &&
	    (two_register_opcode == 2U || two_register_opcode == 3U ||
	     two_register_opcode == 4U || two_register_opcode == 6U ||
	     two_register_opcode == 7U || two_register_opcode == 11U ||
	     two_register_opcode == 18U || two_register_opcode == 19U ||
	     two_register_opcode == 20U))
		return when(two_register_integer_valid(w) && host.advanced_simd);
	if (two_register_scalar && (two_register_opcode == 0U ||
				    two_register_opcode == 1U || two_register_opcode == 5U))
		return none();
	if ((w & 0x9fbf'fc00U) == 0x0ea1'c800U)
		return when((w & 0x0040'0000U) == 0 && host.advanced_simd);
	/* FMULX. */
	if ((w & 0xbfe0'fc00U) == 0x0e40'1c00U || (w & 0xffe0'fc00U) == 0x5e40'1c00U ||
	    (w & 0xbfa0'fc00U) == 0x0e20'dc00U || (w & 0xffa0'fc00U) == 0x5e20'dc00U) {
		const bool vector = (w & 0x1000'0000U) == 0;
		const bool half = (w & 0x00e0'0000U) == 0x0040'0000U;
		const bool double_precision = !half && (w & 0x0040'0000U) != 0;
		const bool q = (w & 0x4000'0000U) != 0;
		return when((!vector || !double_precision || q) &&
			       host.advanced_simd && !(half && !host.fp16));
	}
	/* The dot products. */
	{
		const bool vector_ordinary = (w & 0x9f20'fc00U) == 0x0e00'9400U;
		const bool vector_mixed = (w & 0xbf20'fc00U) == 0x0e00'9c00U;
		const bool scalar_ordinary = (w & 0xdf20'fc00U) == 0x5e00'9400U;
		const bool scalar_mixed = (w & 0xff20'fc00U) == 0x5e00'9c00U;
		const bool indexed_vector = (w & 0x9f00'0400U) == 0x0f00'0000U;
		const bool indexed_scalar = (w & 0xdf00'0400U) == 0x5f00'0000U;
		const bool unsigned_group = (w & 0x2000'0000U) != 0U;
		const unsigned size = (w >> 22) & 3U;
		const unsigned operation = (w >> 12) & 15U;
		const bool recognized =
			vector_ordinary || vector_mixed || scalar_ordinary || scalar_mixed ||
			((indexed_vector || indexed_scalar) &&
			 (operation == 14U ||
			  (!unsigned_group && operation == 15U && (size == 0U || size == 2U))));
		if (recognized) {
			if ((w & 0x1000'0000U) != 0U)
				return none();
			const bool indexed = indexed_vector;
			if (!(indexed ? operation == 15U || size == 2U : size == 2U))
				return none();
			const bool mixed = indexed ? operation == 15U : vector_mixed;
			return when(host.advanced_simd &&
				       host.has(mixed ? ArmFeature::i8mm : ArmFeature::dotprod));
		}
	}
	if ((w & 0x9f20'f400U) == 0x0e00'a400U) {
		const bool q = (w & 0x4000'0000U) != 0;
		const bool unsigned_group = (w & 0x2000'0000U) != 0;
		const unsigned size = (w >> 22) & 3U;
		const bool alternate = (w & 0x800U) != 0;
		return when(q && size == 2U && !(unsigned_group && alternate) &&
			       host.advanced_simd && host.has(ArmFeature::i8mm));
	}
	{
		const bool vector = (w & 0x9f00'0400U) == 0x0f00'0000U;
		const bool scalar = (w & 0xdf00'0400U) == 0x5f00'0000U;
		if (vector || scalar) {
			const bool extended = (w & 0x2000'0000U) != 0;
			const unsigned size = (w >> 22) & 3U;
			const unsigned operation = (w >> 12) & 15U;
			const bool floating = operation == 9U ||
					      (!extended && (operation == 1U || operation == 5U));
			if (floating && !(vector && size == 1U && !extended &&
					  operation == 9U)) {
				const bool q = (w & 0x4000'0000U) != 0;
				const bool valid =
					size != 1U && !(size == 3U && vector && !q) &&
					!(size == 3U && (w & 0x0020'0000U) != 0);
				return when(valid && host.floating_point &&
					       host.advanced_simd &&
					       !(size == 0U && !host.fp16));
			}
			const bool unsigned_group = extended;
			const bool integer =
				unsigned_group
					? operation == 0U || operation == 2U || operation == 4U ||
						  operation == 6U || operation == 10U ||
						  operation == 13U || operation == 15U
					: operation == 2U || operation == 3U || operation == 6U ||
						  operation == 7U || operation == 8U ||
						  operation == 10U || operation == 11U ||
						  operation == 12U || operation == 13U;
			if (integer) {
				bool valid = size == 1U || size == 2U;
				if (valid && scalar)
					valid = unsigned_group
							? operation == 13U || operation == 15U
							: operation == 3U || operation == 7U ||
								  operation == 11U || operation == 12U ||
								  operation == 13U;
				return when(valid && host.advanced_simd &&
					       !(unsigned_group &&
						 (operation == 13U || operation == 15U) &&
						 !host.has(ArmFeature::rdm)));
			}
		}
	}
	if ((w & 0xbf20'f400U) == 0x2e00'8400U || (w & 0xff20'f400U) == 0x7e00'8400U) {
		const unsigned size = (w >> 22) & 3U;
		return when((size == 1U || size == 2U) && host.advanced_simd &&
			       host.has(ArmFeature::rdm));
	}
	if ((w & 0x9f20'fc00U) == 0x0e20'1c00U)
		return when(host.advanced_simd);
	if (((w & 0x9f20'0400U) == 0x0e20'0400U || (w & 0xdf20'0400U) == 0x5e20'0400U) &&
	    ((w >> 11) & 31U) < 24U)
		return when(three_same_integer_valid(w) && host.advanced_simd);
	if ((w & 0x9ff8'0400U) == 0x0f00'0400U)
		return when(detail::decode_simd_modified_immediate(w).has_value() &&
			       host.advanced_simd);
	if ((w & 0xbfe0'fc00U) == 0x0e00'0c00U) {
		const auto lane = detail::decode_simd_lane_index((w >> 16) & 31U);
		const bool q = (w & 0x4000'0000U) != 0;
		return when(lane && !(!q && lane->element_shift == 3U) &&
				       host.advanced_simd,
			       General::source);
	}
	if ((w & 0xffe0'fc00U) == 0x4e00'1c00U || (w & 0xffe0'8400U) == 0x6e00'0400U) {
		const bool general = (w & 0xffe0'fc00U) == 0x4e00'1c00U;
		return when(detail::decode_simd_lane_index((w >> 16) & 31U).has_value() &&
				       host.advanced_simd,
			       general ? General::source : General::none);
	}
	if ((w & 0xbfe0'fc00U) == 0x0e00'0400U || (w & 0xffe0'fc00U) == 0x5e00'0400U) {
		const bool vector = (w & 0xbfe0'fc00U) == 0x0e00'0400U;
		const auto lane = detail::decode_simd_lane_index((w >> 16) & 31U);
		const bool q = (w & 0x4000'0000U) != 0;
		return when(lane && !(vector && !q && lane->element_shift == 3U) &&
			       host.advanced_simd);
	}
	const auto bit_unary = w & 0x9f3f'fc00U;
	if (bit_unary == 0x0e20'0800U || bit_unary == 0x0e20'1800U ||
	    bit_unary == 0x0e20'5800U) {
		const bool alternate = (w & 0x2000'0000U) != 0;
		const unsigned size = (w >> 22) & 3U;
		const bool valid = bit_unary == 0x0e20'0800U
					   ? (alternate ? size < 2U : size < 3U)
				   : bit_unary == 0x0e20'1800U ? !alternate && size == 0U
				   : alternate                 ? size <= 1U
							       : size == 0U;
		return when(valid && host.advanced_simd);
	}
	if ((w & 0xffff'fc00U) == 0x5ef1'b800U)
		return when(host.advanced_simd);
	if ((w & 0x9f80'fc00U) == 0x0f00'a400U) {
		const unsigned encoded = (w >> 16) & 0x7fU;
		const unsigned source_bits = std::bit_floor(encoded);
		return when(!(source_bits < 8U || source_bits > 32U ||
				 encoded - source_bits >= source_bits) &&
			       host.advanced_simd);
	}
	if (shift_immediate_ok(host, w))
		return yes();
	const bool vector_shift_immediate =
		(w & 0x9f00'0400U) == 0x0f00'0400U && ((w >> 16) & 0x7fU) >= 8U;
	const bool scalar_shift_immediate = (w & 0xdf00'0400U) == 0x5f00'0400U;
	const unsigned shift_opcode = (w >> 11) & 31U;
	const bool reserved_shift_opcode =
		shift_opcode < 20U || (shift_opcode >= 21U && shift_opcode <= 27U) ||
		shift_opcode == 29U || shift_opcode == 30U ||
		(scalar_shift_immediate && shift_opcode == 20U);
	if ((vector_shift_immediate || scalar_shift_immediate) && reserved_shift_opcode)
		return none();
	const auto compare_zero_class = w & 0x9f3f'fc00U;
	const auto scalar_compare_zero_class = w & 0xdf3f'fc00U;
	if (compare_zero_class == 0x0e20'8800U || compare_zero_class == 0x0e20'9800U ||
	    compare_zero_class == 0x0e20'a800U || scalar_compare_zero_class == 0x5e20'8800U ||
	    scalar_compare_zero_class == 0x5e20'9800U ||
	    scalar_compare_zero_class == 0x5e20'a800U) {
		const unsigned opcode = (w >> 12) & 31U;
		const bool alternate = (w & 0x2000'0000U) != 0;
		const bool scalar = (w & 0x1000'0000U) != 0;
		const bool q = (w & 0x4000'0000U) != 0;
		const unsigned size = (w >> 22) & 3U;
		const bool valid_opcode =
			opcode == 8U || opcode == 9U || (opcode == 10U && !alternate);
		const bool valid_shape =
			(!scalar || size == 3U) && (scalar || q || size != 3U);
		return when(valid_opcode && valid_shape && host.advanced_simd);
	}
	const auto general_opcode = w & 0xffff'fc00U;
	if ((w & 0xbfe0'fc00U) == 0x0e00'3c00U || (w & 0xbfe0'fc00U) == 0x0e00'2c00U ||
	    general_opcode == 0x1ee6'0000U || general_opcode == 0x9ee6'0000U ||
	    general_opcode == 0x1ee7'0000U || general_opcode == 0x9ee7'0000U ||
	    general_opcode == 0x9e66'0000U || general_opcode == 0x9e67'0000U ||
	    general_opcode == 0x1e26'0000U || general_opcode == 0x1e27'0000U ||
	    general_opcode == 0x9eae'0000U || general_opcode == 0x9eaf'0000U) {
		if (!host.advanced_simd)
			return none();
		const auto general = general_move(host, w);
		return general ? yes(*general) : none();
	}
	return none();
}

void lower_fp(UnitBuilder &unit, std::uint32_t word, const FpForm &form) noexcept
{
	unit.note_fp_environment();
	if (form.general == General::source) {
		const unsigned rn = (word >> 5) & 31U;
		unsigned reg = host_zero;
		if (rn != 31U) {
			reg = rn;
			if (!guest_in_host(rn)) {
				unit.load_guest(scratch0, rn);
				reg = scratch0;
			}
		}
		unit.emit((word & ~(31U << 5)) | (reg << 5));
		return;
	}
	if (form.general == General::destination) {
		const unsigned rd = word & 31U;
		if (rd == 31U || guest_in_host(rd)) {
			unit.emit(word);
			return;
		}
		unit.emit((word & ~31U) | scratch0);
		unit.store_guest(scratch0, rd);
		return;
	}
	unit.emit(word);
}

} // namespace uml::cpu::arm64::jit::v2
