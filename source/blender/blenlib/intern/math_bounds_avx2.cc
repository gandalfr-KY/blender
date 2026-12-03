/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "BLI_bounds.hh"

namespace blender::bounds::detail {

Bounds<float3> min_max_avx2(Span<float3> values, const Bounds<float3> &init)
{
  static_assert(sizeof(float3) == 3 * sizeof(float));
  Bounds<float3> result = init;
  const __m256 inf = _mm256_set1_ps(std::numeric_limits<float>::infinity());
  const __m256 neg_inf = _mm256_set1_ps(-std::numeric_limits<float>::infinity());
  const __m256i neg_zero = _mm256_set1_epi32(std::numeric_limits<int32_t>::min());
  __m256 mins[3] = {inf, inf, inf};
  __m256 maxs[3] = {neg_inf, neg_inf, neg_inf};
  __m256i exceptional = _mm256_setzero_si256();
  int64_t i = 0;
  for (; i + 8 <= values.size(); i += 8) {
    const float *data = &values[i].x;
    /* Each lane has the same coordinate every eight points. */
    for (int block = 0; block < 3; block++) {
      const __m256 v = _mm256_loadu_ps(data + block * 8);
      const __m256i unordered = _mm256_castps_si256(_mm256_cmp_ps(v, v, _CMP_UNORD_Q));
      const __m256i signed_zero = _mm256_cmpeq_epi32(_mm256_castps_si256(v), neg_zero);
      exceptional = _mm256_or_si256(exceptional, _mm256_or_si256(unordered, signed_zero));
      mins[block] = _mm256_min_ps(v, mins[block]);
      maxs[block] = _mm256_max_ps(v, maxs[block]);
    }
  }
  /* Preserve scalar ordering for NaNs and signed zeros. */
  bool scalar = _mm256_movemask_epi8(exceptional) != 0;
  for (int axis = 0; axis < 3; axis++) {
    scalar |= std::isnan(init.min[axis]) || std::isnan(init.max[axis]) ||
              (init.min[axis] == 0.0f && std::signbit(init.min[axis])) ||
              (init.max[axis] == 0.0f && std::signbit(init.max[axis]));
  }
  if (scalar) {
    i = 0;
  }
  else if (i != 0) {
    for (int block = 0; block < 3; block++) {
      float lo[8], hi[8];
      _mm256_storeu_ps(lo, mins[block]);
      _mm256_storeu_ps(hi, maxs[block]);
      for (int lane = 0; lane < 8; lane++) {
        const int axis = (block * 8 + lane) % 3;
        result.min[axis] = std::min(result.min[axis], lo[lane]);
        result.max[axis] = std::max(result.max[axis], hi[lane]);
      }
    }
  }
  for (const float3 &v : values.drop_front(i)) {
    math::min_max(v, result.min, result.max);
  }
  return result;
}

}  // namespace blender::bounds::detail
