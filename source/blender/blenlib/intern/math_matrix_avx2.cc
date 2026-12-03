/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "BLI_math_matrix.hh"

namespace blender::math::detail {

/* Select lanes from three contiguous vectors. Indices 0-7 select the first
 * vector, 8-15 the second, and 16-23 the third. */
template<int... Indices>
static __m256 select_lanes(__m256 a, __m256 b, __m256 c)
{
  constexpr int indices[] = {Indices...};
  static_assert(sizeof...(Indices) == 8);
  constexpr int from_b = [] {
    constexpr int lanes[] = {Indices...};
    int mask = 0;
    for (int i = 0; i < 8; i++) {
      if (lanes[i] >= 8 && lanes[i] < 16) {
        mask |= 1 << i;
      }
    }
    return mask;
  }();
  constexpr int from_c = [] {
    constexpr int lanes[] = {Indices...};
    int mask = 0;
    for (int i = 0; i < 8; i++) {
      if (lanes[i] >= 16) {
        mask |= 1 << i;
      }
    }
    return mask;
  }();
  const __m256i order = _mm256_setr_epi32(indices[0] & 7,
                                         indices[1] & 7,
                                         indices[2] & 7,
                                         indices[3] & 7,
                                         indices[4] & 7,
                                         indices[5] & 7,
                                         indices[6] & 7,
                                         indices[7] & 7);
  const __m256 ab = _mm256_blend_ps(_mm256_permutevar8x32_ps(a, order),
                                    _mm256_permutevar8x32_ps(b, order),
                                    from_b);
  return _mm256_blend_ps(ab, _mm256_permutevar8x32_ps(c, order), from_c);
}

void transform_batch_avx2(Span<float3> src,
                          const float3x3 &matrix,
                          const float3 *translation,
                          bool normalize_result,
                          MutableSpan<float3> dst)
{
  const bool add_translation = translation != nullptr;
  const float3 offset = add_translation ? *translation : float3(0.0f);
  const __m256 zero = _mm256_setzero_ps();
  int64_t i = 0;
  for (; i + 8 <= src.size(); i += 8) {
    const float *input = &src[i].x;
    const __m256 a = _mm256_loadu_ps(input);
    const __m256 b = _mm256_loadu_ps(input + 8);
    const __m256 c = _mm256_loadu_ps(input + 16);
    const __m256 x = select_lanes<0, 3, 6, 9, 12, 15, 18, 21>(a, b, c);
    const __m256 y = select_lanes<1, 4, 7, 10, 13, 16, 19, 22>(a, b, c);
    const __m256 z = select_lanes<2, 5, 8, 11, 14, 17, 20, 23>(a, b, c);
    __m256 result[3];
    for (int axis = 0; axis < 3; axis++) {
      __m256 v = _mm256_add_ps(zero, _mm256_mul_ps(x, _mm256_set1_ps(matrix[0][axis])));
      v = _mm256_add_ps(v, _mm256_mul_ps(y, _mm256_set1_ps(matrix[1][axis])));
      v = _mm256_add_ps(v, _mm256_mul_ps(z, _mm256_set1_ps(matrix[2][axis])));
      result[axis] = add_translation ? _mm256_add_ps(v, _mm256_set1_ps(offset[axis])) : v;
    }
    float *output = &dst[i].x;
    _mm256_storeu_ps(
        output, select_lanes<0, 8, 16, 1, 9, 17, 2, 10>(result[0], result[1], result[2]));
    _mm256_storeu_ps(
        output + 8, select_lanes<18, 3, 11, 19, 4, 12, 20, 5>(result[0], result[1], result[2]));
    _mm256_storeu_ps(
        output + 16, select_lanes<13, 21, 6, 14, 22, 7, 15, 23>(result[0], result[1], result[2]));
  }
  for (; i < src.size(); i++) {
    float3 point = matrix * src[i];
    if (add_translation) {
      point += offset;
    }
    dst[i] = point;
  }
  if (normalize_result) {
    for (float3 &point : dst.take_front(src.size())) {
      point = math::normalize(point);
    }
  }
}

}  // namespace blender::math::detail
