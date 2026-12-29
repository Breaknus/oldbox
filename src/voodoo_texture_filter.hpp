#pragma once

#include "common.hpp"

#include <algorithm>
#include <cmath>

#if defined(__aarch64__) && defined(__ARM_NEON) && \
    defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define OLDBOX_VOODOO_NEON 1
#include <arm_neon.h>
#elif ((defined(__x86_64__) && defined(__SSE2__)) || defined(_M_X64)) && \
    !defined(__FMA__) && !(defined(_MSC_VER) && defined(__AVX2__))
// SSE2 is part of the x86-64 baseline. On custom FMA-enabled targets the
// scalar compiler may contract the interpolation; keep its own arithmetic.
#define OLDBOX_VOODOO_SSE2 1
#include <emmintrin.h>
#endif

namespace oldbox::voodoo_texture_filter {

inline u8 bilinear_scalar_channel(u8 a, u8 b, u8 c, u8 d, float fu, float fv) {
#if defined(OLDBOX_VOODOO_NEON)
    // Preserve the fused interpolation used on arm64, also when SIMD is
    // disabled for comparison or the texture format uses the scalar path.
    const float top = std::fma(float(b) - float(a), fu, float(a));
    const float bottom = std::fma(float(d) - float(c), fu, float(c));
    const float result = std::fma(bottom - top, fv, top);
#else
    const float top = float(a) + (float(b) - float(a)) * fu;
    const float bottom = float(c) + (float(d) - float(c)) * fu;
    const float result = top + (bottom - top) * fv;
#endif
    return u8(std::clamp(int(std::lround(result)), 0, 255));
}

#if defined(OLDBOX_VOODOO_NEON)
inline uint8x16_t load_bgra_taps(const std::array<u32, 4>& taps) {
    return vreinterpretq_u8_u32(vld1q_u32(taps.data()));
}

// Interleave two byte pairs per tap into B, G, R, A.
inline uint8x16_t interleave_texture_channels(uint8x8_t br, uint8x8_t ga) {
    return vzip1q_u8(vcombine_u8(br, vdup_n_u8(0)), vcombine_u8(ga, vdup_n_u8(0)));
}

inline uint8x16_t expand_rgb565_taps(const std::array<u16, 4>& packed) {
    const auto taps = vld1_u16(packed.data());
    // Align the high bits of each component with the top of its output byte,
    // then copy them into the low bits as expand5 and expand6 do.
    const auto blue = vand_u16(vshl_n_u16(taps, 3), vdup_n_u16(0x00f8));
    const auto red = vand_u16(taps, vdup_n_u16(0xf800));
    const auto br = vreinterpret_u8_u16(vorr_u16(blue, red));
    const auto ga = vreinterpret_u8_u16(vand_u16(vshr_n_u16(taps, 3), vdup_n_u16(0x00fc)));
    return interleave_texture_channels(vsri_n_u8(br, br, 5), vsri_n_u8(ga, ga, 6));
}

inline uint8x16_t expand_argb1555_taps(const std::array<u16, 4>& packed) {
    const auto taps = vld1_u16(packed.data());
    // Put each color in the high five bits of its byte. Replicating the
    // high bits below also preserves the all-zero or all-one alpha byte.
    const auto br = vsli_n_u16(vshl_n_u16(taps, 3), vshr_n_u16(taps, 7), 8);
    const auto alpha = vcltz_s16(vreinterpret_s16_u16(taps));
    const auto ga = vsli_n_u16(vshr_n_u16(taps, 2), alpha, 8);
    const auto bgra = interleave_texture_channels(vreinterpret_u8_u16(br), vreinterpret_u8_u16(ga));
    return vsriq_n_u8(bgra, bgra, 5);
}

inline uint8x16_t expand_argb4444_taps(const std::array<u16, 4>& packed) {
    const auto bytes = vreinterpret_u8_u16(vld1_u16(packed.data()));
    const auto br = vand_u8(bytes, vdup_n_u8(0x0f));
    const auto ga = vshr_n_u8(bytes, 4);
    const auto bgra = interleave_texture_channels(br, ga);
    return vsliq_n_u8(bgra, bgra, 4);
}

inline u32 bilinear_bgra(uint8x16_t taps, float fu, float fv) {
    const auto row0 = vmovl_u8(vget_low_u8(taps));
    const auto row1 = vmovl_high_u8(taps);
    const auto c00 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(row0)));
    const auto c10 = vcvtq_f32_u32(vmovl_high_u16(row0));
    const auto c01 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(row1)));
    const auto c11 = vcvtq_f32_u32(vmovl_high_u16(row1));

    // Same two fused interpolation stages and lround's ties-away rule.
    const auto top = vfmaq_n_f32(c00, vsubq_f32(c10, c00), fu);
    const auto bottom = vfmaq_n_f32(c01, vsubq_f32(c11, c01), fu);
    const auto result = vfmaq_n_f32(top, vsubq_f32(bottom, top), fv);
    const auto rounded = vcvtaq_s32_f32(result);
    const auto clamped = vqmovn_u16(vcombine_u16(vqmovun_s32(rounded), vdup_n_u16(0)));
    return vget_lane_u32(vreinterpret_u32_u8(clamped), 0);
}
#elif defined(OLDBOX_VOODOO_SSE2)
inline __m128i load_bgra_taps(const std::array<u32, 4>& taps) {
    return _mm_loadu_si128(reinterpret_cast<const __m128i*>(taps.data()));
}

inline __m128i expand_rgb565_taps(const std::array<u16, 4>& packed) {
    const auto taps = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(packed.data()));
    const auto blue = _mm_and_si128(_mm_slli_epi16(taps, 3), _mm_set1_epi16(0x00f8));
    const auto red = _mm_and_si128(taps, _mm_set1_epi16(-2048)); // 0xf800
    const auto br = _mm_or_si128(blue, red);
    const auto ga = _mm_and_si128(_mm_srli_epi16(taps, 3), _mm_set1_epi16(0x00fc));
    // The masks make the right shift act separately on each byte.
    const auto br8 = _mm_or_si128(br, _mm_and_si128(_mm_srli_epi16(br, 5), _mm_set1_epi16(0x0707)));
    const auto ga8 = _mm_or_si128(ga, _mm_and_si128(_mm_srli_epi16(ga, 6), _mm_set1_epi16(0x0303)));
    return _mm_unpacklo_epi8(br8, ga8);
}

inline __m128i expand_argb1555_taps(const std::array<u16, 4>& packed) {
    const auto taps = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(packed.data()));
    const auto blue = _mm_and_si128(_mm_slli_epi16(taps, 3), _mm_set1_epi16(0x00f8));
    const auto red = _mm_and_si128(_mm_slli_epi16(taps, 1), _mm_set1_epi16(-2048)); // 0xf800
    const auto green = _mm_and_si128(_mm_srli_epi16(taps, 2), _mm_set1_epi16(0x00f8));
    const auto alpha = _mm_slli_epi16(_mm_srai_epi16(taps, 15), 8);
    const auto bgra = _mm_unpacklo_epi8(_mm_or_si128(blue, red), _mm_or_si128(green, alpha));
    return _mm_or_si128(bgra, _mm_and_si128(_mm_srli_epi16(bgra, 5), _mm_set1_epi16(0x0707)));
}

inline __m128i expand_argb4444_taps(const std::array<u16, 4>& packed) {
    const auto taps = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(packed.data()));
    const auto br = _mm_and_si128(taps, _mm_set1_epi16(0x0f0f));
    const auto ga = _mm_and_si128(_mm_srli_epi16(taps, 4), _mm_set1_epi16(0x0f0f));
    const auto bgra = _mm_unpacklo_epi8(br, ga);
    return _mm_or_si128(bgra, _mm_slli_epi16(bgra, 4));
}

inline u32 bilinear_bgra(__m128i taps, float fu, float fv) {
    const auto zero = _mm_setzero_si128();
    const auto row0 = _mm_unpacklo_epi8(taps, zero);
    const auto row1 = _mm_unpackhi_epi8(taps, zero);
    const auto c00 = _mm_cvtepi32_ps(_mm_unpacklo_epi16(row0, zero));
    const auto c10 = _mm_cvtepi32_ps(_mm_unpackhi_epi16(row0, zero));
    const auto c01 = _mm_cvtepi32_ps(_mm_unpacklo_epi16(row1, zero));
    const auto c11 = _mm_cvtepi32_ps(_mm_unpackhi_epi16(row1, zero));

    const auto u = _mm_set1_ps(fu);
    const auto v = _mm_set1_ps(fv);
    const auto top = _mm_add_ps(c00, _mm_mul_ps(_mm_sub_ps(c10, c00), u));
    const auto bottom = _mm_add_ps(c01, _mm_mul_ps(_mm_sub_ps(c11, c01), u));
    const auto result = _mm_add_ps(top, _mm_mul_ps(_mm_sub_ps(bottom, top), v));

    // All channels are nonnegative. Compare the fractional part directly:
    // adding 0.5f can round a value just below the tie up to the next integer.
    const auto whole = _mm_cvttps_epi32(result);
    const auto fraction = _mm_sub_ps(result, _mm_cvtepi32_ps(whole));
    const auto up = _mm_castps_si128(_mm_cmpge_ps(fraction, _mm_set1_ps(0.5f)));
    const auto rounded = _mm_sub_epi32(whole, up); // True lanes contain -1.
    const auto clamped = _mm_packus_epi16(_mm_packs_epi32(rounded, zero), zero);
    return u32(_mm_cvtsi128_si32(clamped));
}
#endif

} // namespace oldbox::voodoo_texture_filter
