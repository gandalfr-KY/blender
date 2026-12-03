/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "BLI_simd.hh"

#if defined(__AVX2__) || defined(_M_X64)
#  include <immintrin.h>
#endif

namespace blender::simd {

#if BLI_HAVE_SSE2 || defined(_M_X64)
struct SimdInt4 {
  __m128i value;
  static SimdInt4 loadu(const int *ptr)
  {
    return {_mm_loadu_si128(reinterpret_cast<const __m128i *>(ptr))};
  }
  void storeu(int *ptr) const
  {
    _mm_storeu_si128(reinterpret_cast<__m128i *>(ptr), value);
  }
  static SimdInt4 set1(int x)
  {
    return {_mm_set1_epi32(x)};
  }
};

struct SimdFloat4 {
  static constexpr int width = 4;
  __m128 value;

  static SimdFloat4 loadu(const float *ptr)
  {
    return {_mm_loadu_ps(ptr)};
  }
  void storeu(float *ptr) const
  {
    _mm_storeu_ps(ptr, value);
  }
  static SimdFloat4 set1(float x)
  {
    return {_mm_set1_ps(x)};
  }
  SimdFloat4 min(SimdFloat4 b) const
  {
    return {_mm_min_ps(value, b.value)};
  }
  SimdFloat4 max(SimdFloat4 b) const
  {
    return {_mm_max_ps(value, b.value)};
  }
  SimdFloat4 add(SimdFloat4 b) const
  {
    return {_mm_add_ps(value, b.value)};
  }
  SimdFloat4 sub(SimdFloat4 b) const
  {
    return {_mm_sub_ps(value, b.value)};
  }
  SimdFloat4 mul(SimdFloat4 b) const
  {
    return {_mm_mul_ps(value, b.value)};
  }
  SimdFloat4 div(SimdFloat4 b) const
  {
    return {_mm_div_ps(value, b.value)};
  }
  SimdFloat4 sqrt() const
  {
    return {_mm_sqrt_ps(value)};
  }
  SimdFloat4 cmp_lt(SimdFloat4 b) const
  {
    return {_mm_cmplt_ps(value, b.value)};
  }
  SimdFloat4 cmp_le(SimdFloat4 b) const
  {
    return {_mm_cmple_ps(value, b.value)};
  }
  SimdFloat4 blend(SimdFloat4 b, SimdFloat4 mask) const
  {
    const __m128 m = _mm_castsi128_ps(_mm_srai_epi32(_mm_castps_si128(mask.value), 31));
    return {_mm_or_ps(_mm_and_ps(m, b.value), _mm_andnot_ps(m, value))};
  }
  int movemask() const
  {
    return _mm_movemask_ps(value);
  }
  SimdFloat4 fma(SimdFloat4 b, SimdFloat4 c) const
  {
    float a_values[4], b_values[4], c_values[4];
    storeu(a_values);
    b.storeu(b_values);
    c.storeu(c_values);
    for (int i = 0; i < 4; i++) {
      c_values[i] = std::fma(a_values[i], b_values[i], c_values[i]);
    }
    return loadu(c_values);
  }
  float hmin() const
  {
    float lanes[width];
    storeu(lanes);
    return *std::min_element(lanes, lanes + width);
  }
};
#else
struct SimdInt4 {
  int value[4];
  static SimdInt4 loadu(const int *ptr)
  {
    SimdInt4 result;
    std::memcpy(result.value, ptr, sizeof(result.value));
    return result;
  }
  void storeu(int *ptr) const
  {
    std::memcpy(ptr, value, sizeof(value));
  }
  static SimdInt4 set1(int x)
  {
    return {{x, x, x, x}};
  }
};

struct SimdFloat4 {
  static constexpr int width = 4;
  float value[width];

  static SimdFloat4 loadu(const float *ptr)
  {
    SimdFloat4 result;
    std::memcpy(result.value, ptr, sizeof(result.value));
    return result;
  }
  void storeu(float *ptr) const
  {
    std::memcpy(ptr, value, sizeof(value));
  }
  static SimdFloat4 set1(float x)
  {
    return {{x, x, x, x}};
  }
  SimdFloat4 min(SimdFloat4 b) const
  {
    return zip(b, [](float a, float b) { return a < b ? a : b; });
  }
  SimdFloat4 max(SimdFloat4 b) const
  {
    return zip(b, [](float a, float b) { return a > b ? a : b; });
  }
  SimdFloat4 add(SimdFloat4 b) const
  {
    return zip(b, [](float a, float b) { return a + b; });
  }
  SimdFloat4 sub(SimdFloat4 b) const
  {
    return zip(b, [](float a, float b) { return a - b; });
  }
  SimdFloat4 mul(SimdFloat4 b) const
  {
    return zip(b, [](float a, float b) { return a * b; });
  }
  SimdFloat4 div(SimdFloat4 b) const
  {
    return zip(b, [](float a, float b) { return a / b; });
  }
  SimdFloat4 cmp_lt(SimdFloat4 b) const
  {
    return zip(b, [](float a, float b) { return a < b ? -1.0f : 0.0f; });
  }
  SimdFloat4 cmp_le(SimdFloat4 b) const
  {
    return zip(b, [](float a, float b) { return a <= b ? -1.0f : 0.0f; });
  }
  SimdFloat4 sqrt() const
  {
    return zip(*this, [](float a, float) { return std::sqrt(a); });
  }
  SimdFloat4 blend(SimdFloat4 b, SimdFloat4 mask) const
  {
    SimdFloat4 result = *this;
    for (int i = 0; i < width; i++) {
      result.value[i] = std::signbit(mask.value[i]) ? b.value[i] : value[i];
    }
    return result;
  }
  int movemask() const
  {
    int result = 0;
    for (int i = 0; i < width; i++) {
      result |= int(std::signbit(value[i])) << i;
    }
    return result;
  }
  SimdFloat4 fma(SimdFloat4 b, SimdFloat4 c) const
  {
    for (int i = 0; i < width; i++) {
      c.value[i] = std::fma(value[i], b.value[i], c.value[i]);
    }
    return c;
  }
  float hmin() const
  {
    return *std::min_element(value, value + width);
  }

 private:
  template<typename Op> SimdFloat4 zip(SimdFloat4 other, Op op) const
  {
    SimdFloat4 result;
    for (int i = 0; i < width; i++) {
      result.value[i] = op(value[i], other.value[i]);
    }
    return result;
  }
};
#endif

#if defined(__AVX2__)
struct SimdInt8 {
  __m256i value;
  static SimdInt8 loadu(const int *ptr)
  {
    return {_mm256_loadu_si256(reinterpret_cast<const __m256i *>(ptr))};
  }
  void storeu(int *ptr) const
  {
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(ptr), value);
  }
  static SimdInt8 set1(int x)
  {
    return {_mm256_set1_epi32(x)};
  }
};

struct SimdFloat8 {
  static constexpr int width = 8;
  __m256 value;

  static SimdFloat8 loadu(const float *ptr)
  {
    return {_mm256_loadu_ps(ptr)};
  }
  void storeu(float *ptr) const
  {
    _mm256_storeu_ps(ptr, value);
  }
  static SimdFloat8 set1(float x)
  {
    return {_mm256_set1_ps(x)};
  }
  SimdFloat8 min(SimdFloat8 b) const
  {
    return {_mm256_min_ps(value, b.value)};
  }
  SimdFloat8 max(SimdFloat8 b) const
  {
    return {_mm256_max_ps(value, b.value)};
  }
  SimdFloat8 add(SimdFloat8 b) const
  {
    return {_mm256_add_ps(value, b.value)};
  }
  SimdFloat8 sub(SimdFloat8 b) const
  {
    return {_mm256_sub_ps(value, b.value)};
  }
  SimdFloat8 mul(SimdFloat8 b) const
  {
    return {_mm256_mul_ps(value, b.value)};
  }
  SimdFloat8 div(SimdFloat8 b) const
  {
    return {_mm256_div_ps(value, b.value)};
  }
  SimdFloat8 sqrt() const
  {
    return {_mm256_sqrt_ps(value)};
  }
  SimdFloat8 cmp_lt(SimdFloat8 b) const
  {
    return {_mm256_cmp_ps(value, b.value, _CMP_LT_OQ)};
  }
  SimdFloat8 cmp_le(SimdFloat8 b) const
  {
    return {_mm256_cmp_ps(value, b.value, _CMP_LE_OQ)};
  }
  SimdFloat8 blend(SimdFloat8 b, SimdFloat8 mask) const
  {
    return {_mm256_blendv_ps(value, b.value, mask.value)};
  }
  int movemask() const
  {
    return _mm256_movemask_ps(value);
  }
  SimdFloat8 fma(SimdFloat8 b, SimdFloat8 c) const
  {
    return {_mm256_fmadd_ps(value, b.value, c.value)};
  }
  float hmin() const
  {
    float lanes[width];
    storeu(lanes);
    return *std::min_element(lanes, lanes + width);
  }
};
#endif

}  // namespace blender::simd
