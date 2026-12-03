/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "uv_pack_internal.hh"

namespace blender::geometry::uv_pack {

unsigned int trace_triangle_lanes_avx2(const TriangleDistance &triangle,
                                       const int x,
                                       const int y,
                                       const float epsilon,
                                       const float *hotspots,
                                       float *values)
{
  return trace_triangle_lanes<simd::SimdFloat8>(triangle, x, y, epsilon, hotspots, values);
}

}  // namespace blender::geometry::uv_pack
