/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <immintrin.h>

#include "BLI_math_color.h"
#include "BLI_math_vector_types.hh"

namespace blender::imbuf::detail {

static __m256i load_bytes(const uchar *src)
{
  return _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(src)));
}

static void store_bytes(uchar *dst, __m256i values)
{
  const __m128i words = _mm_packus_epi32(_mm256_castsi256_si128(values),
                                         _mm256_extracti128_si256(values, 1));
  _mm_storel_epi64(reinterpret_cast<__m128i *>(dst), _mm_packus_epi16(words, words));
}

template<bool Unpremultiply> static __m256i quantize_normalized(__m256 input)
{
  if constexpr (Unpremultiply) {
    const __m256 alpha = _mm256_permute_ps(input, _MM_SHUFFLE(3, 3, 3, 3));
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256 denominator = _mm256_blendv_ps(
        alpha, one, _mm256_cmp_ps(alpha, _mm256_setzero_ps(), _CMP_EQ_OQ));
    input = _mm256_blend_ps(_mm256_mul_ps(input, _mm256_div_ps(one, denominator)), input, 0x88);
  }
  const __m256 scaled = _mm256_add_ps(_mm256_mul_ps(input, _mm256_set1_ps(255.0f)),
                                      _mm256_set1_ps(0.5f));
  const __m256 limit = _mm256_set1_ps(1.0f - 0.5f / 255.0f);
  const __m256 saturated = _mm256_blendv_ps(
      scaled, _mm256_set1_ps(255.0f), _mm256_cmp_ps(input, limit, _CMP_GT_OQ));
  return _mm256_cvttps_epi32(_mm256_max_ps(saturated, _mm256_setzero_ps()));
}

template<bool Unpremultiply> static int float_to_byte(uchar *dst, const float *src, int width)
{
  int i = 0;
  for (; i + 3 < width; i += 4, src += 16, dst += 16) {
    const __m256i a = quantize_normalized<Unpremultiply>(_mm256_loadu_ps(src));
    const __m256i b = quantize_normalized<Unpremultiply>(_mm256_loadu_ps(src + 8));
    const __m128i lo = _mm_packus_epi32(_mm256_castsi256_si128(a),
                                       _mm256_extracti128_si256(a, 1));
    const __m128i hi = _mm_packus_epi32(_mm256_castsi256_si128(b),
                                       _mm256_extracti128_si256(b, 1));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(dst), _mm_packus_epi16(lo, hi));
  }
  return i;
}

int float_to_byte_avx2(uchar *dst, const float *src, int width)
{
  return float_to_byte<false>(dst, src, width);
}

int unpremultiply_float_to_byte_avx2(uchar *dst, const float *src, int width)
{
  return float_to_byte<true>(dst, src, width);
}

int byte_to_float_avx2(float *dst, const uchar *src, int width)
{
  const __m256 scale = _mm256_set1_ps(1.0f / 255.0f);
  int i = 0;
  for (; i + 1 < width; i += 2, src += 8, dst += 8) {
    _mm256_storeu_ps(dst, _mm256_mul_ps(_mm256_cvtepi32_ps(load_bytes(src)), scale));
  }
  return i;
}

int premultiply_byte_avx2(uchar *dst, const uchar *src, int width)
{
  int i = 0;
  for (; i + 1 < width; i += 2, src += 8, dst += 8) {
    const __m256i rgba = load_bytes(src);
    const __m256i alpha = _mm256_shuffle_epi32(rgba, _MM_SHUFFLE(3, 3, 3, 3));
    const __m256i premul = _mm256_srli_epi32(_mm256_mullo_epi32(rgba, alpha), 8);
    store_bytes(dst, _mm256_blend_epi32(premul, rgba, 0x88));
  }
  return i;
}

int srgb_byte_to_float_avx2(
    float *dst, const uchar *src, int width, const float *table, bool premultiply)
{
  const __m256 scale = _mm256_set1_ps(1.0f / 255.0f);
  int i = 0;
  for (; i + 1 < width; i += 2, src += 8, dst += 8) {
    const __m256i rgba = load_bytes(src);
    const __m256i alpha = _mm256_shuffle_epi32(rgba, _MM_SHUFFLE(3, 3, 3, 3));
    const __m256 opacity = _mm256_mul_ps(_mm256_cvtepi32_ps(alpha), scale);
    __m256 linear = _mm256_setr_ps(
        table[src[0]], table[src[1]], table[src[2]], 0.0f,
        table[src[4]], table[src[5]], table[src[6]], 0.0f);
    if (premultiply) {
      linear = _mm256_mul_ps(linear, opacity);
    }
    _mm256_storeu_ps(dst, _mm256_blend_ps(linear, opacity, 0x88));
  }
  return i;
}

static __m256 load_scale_pixels(const uchar4 *src)
{
  return _mm256_cvtepi32_ps(load_bytes(reinterpret_cast<const uchar *>(src)));
}

static __m256 load_scale_pixels(const float4 *src)
{
  return _mm256_loadu_ps(&src->x);
}

static void store_scale_pixels(uchar4 *dst, __m256 value)
{
  const __m256i whole = _mm256_cvttps_epi32(value);
  const __m256 fraction = _mm256_sub_ps(value, _mm256_cvtepi32_ps(whole));
  const __m256i rounded = _mm256_sub_epi32(
      whole, _mm256_castps_si256(_mm256_cmp_ps(fraction, _mm256_set1_ps(0.5f), _CMP_GE_OQ)));
  store_bytes(reinterpret_cast<uchar *>(dst), rounded);
}

static void store_scale_pixels(float4 *dst, __m256 value)
{
  _mm256_storeu_ps(&dst->x, value);
}

template<typename T>
static int scale_up_row(const T *a, const T *b, float weight, T *dst, int width)
{
  const __m256 w = _mm256_set1_ps(weight);
  const int end = width & ~1;
  for (int x = 0; x < end; x += 2) {
    const __m256 value = load_scale_pixels(a + x);
    const __m256 diff = _mm256_sub_ps(load_scale_pixels(b + x), value);
    store_scale_pixels(dst + x, _mm256_add_ps(value, _mm256_mul_ps(w, diff)));
  }
  return end;
}

template<typename T>
static int scale_down_row(const T *previous,
                          const T *full,
                          const T *last,
                          int count,
                          float sample,
                          float fraction,
                          float inverse,
                          T *dst,
                          int width)
{
  const __m256 w = _mm256_set1_ps(sample);
  const __m256 f = _mm256_set1_ps(fraction);
  const __m256 inv = _mm256_set1_ps(inverse);
  const __m256 neg_one = _mm256_set1_ps(-1.0f);
  const int end = width & ~1;
  for (int x = 0; x < end; x += 2) {
    const __m256 prev = previous ? load_scale_pixels(previous + x) : _mm256_setzero_ps();
    __m256 sum = _mm256_mul_ps(w, _mm256_mul_ps(prev, neg_one));
    for (int row = 0; row < count; row++) {
      sum = _mm256_add_ps(sum, load_scale_pixels(full + int64_t(row) * width + x));
    }
    if (last) {
      sum = _mm256_add_ps(sum, _mm256_mul_ps(f, load_scale_pixels(last + x)));
    }
    store_scale_pixels(dst + x, _mm256_mul_ps(sum, inv));
  }
  return end;
}

int scale_up_row_avx2(const uchar4 *a, const uchar4 *b, float weight, uchar4 *dst, int width)
{
  return scale_up_row(a, b, weight, dst, width);
}

int scale_down_row_avx2(const uchar4 *previous,
                        const uchar4 *full,
                        const uchar4 *last,
                        int count,
                        float sample,
                        float fraction,
                        float inverse,
                        uchar4 *dst,
                        int width)
{
  return scale_down_row(previous, full, last, count, sample, fraction, inverse, dst, width);
}

int scale_up_row_avx2(const float4 *a, const float4 *b, float weight, float4 *dst, int width)
{
  return scale_up_row(a, b, weight, dst, width);
}

int scale_down_row_avx2(const float4 *previous,
                        const float4 *full,
                        const float4 *last,
                        int count,
                        float sample,
                        float fraction,
                        float inverse,
                        float4 *dst,
                        int width)
{
  return scale_down_row(previous, full, last, count, sample, fraction, inverse, dst, width);
}

}  // namespace blender::imbuf::detail
