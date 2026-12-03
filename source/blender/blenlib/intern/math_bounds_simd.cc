/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "BLI_bounds.hh"
#include "BLI_system.h"

namespace blender::bounds {

template<> std::optional<Bounds<float3>> min_max(Span<float3> values)
{
  if (values.is_empty()) {
    return std::nullopt;
  }
  const Bounds<float3> init{values.first(), values.first()};
#ifdef WITH_BLI_AVX2
  const bool use_avx2 = values.size() >= 8 && BLI_cpu_support_avx2();
#endif
  return threading::parallel_reduce(
      values.index_range(),
      4096,
      init,
      [&](IndexRange range, const Bounds<float3> &initial) {
#ifdef WITH_BLI_AVX2
        if (use_avx2) {
          return detail::min_max_avx2(values.slice(range), initial);
        }
#endif
        return detail::min_max_vectors<simd::SimdFloat4>(values.slice(range), initial);
      },
      [](const Bounds<float3> &a, const Bounds<float3> &b) { return merge(a, b); });
}

}  // namespace blender::bounds
