/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <algorithm>
#include <cmath>

#include "BLI_math_vector.hh"
#include "BLI_simd_vec.hh"

namespace blender::geometry::uv_pack {

struct TriangleDistance {
  struct Edge {
    float2 start;
    float2 direction;
    float length_squared;

    Edge(const float2 start, const float2 end)
        : start(start), direction(end - start), length_squared(math::length_squared(direction))
    {
    }

    float distance_squared(float2 probe) const;

    float nearest_x(const float xmin, const float xmax) const
    {
      return std::clamp(start.x, xmin, xmax);
    }

    float lower_bound_squared(const float y, const float xmin, const float xmax) const
    {
      /* Signed edge distance is monotonic in X on each row. A degenerate edge uses
       * distance to its start vertex instead. */
      const float x = length_squared < 1e-40f ? nearest_x(xmin, xmax) :
                                                (direction.y < 0.0f ? xmin : xmax);
      return distance_squared(float2(x, y));
    }
  };

  Edge edge01, edge12, edge20;

  float finish_distance(const float edge_distance,
                        const float2 probe0,
                        const float2 probe1,
                        const float2 probe2) const
  {
    if (edge_distance < 0.0f) {
      return -sqrtf(-edge_distance);
    }
    BLI_assert(edge_distance >= 0.0f);
    float result = std::min(edge_distance, math::length_squared(probe0 - edge01.start));
    result = std::min(result, math::length_squared(probe1 - edge12.start));
    result = std::min(result, math::length_squared(probe2 - edge20.start));
    BLI_assert(result >= 0.0f);
    return sqrtf(result);
  }

  float distance(const float2 probe) const
  {
    return finish_distance(std::max({edge01.distance_squared(probe),
                                     edge12.distance_squared(probe),
                                     edge20.distance_squared(probe)}),
                           probe,
                           probe,
                           probe);
  }

  float lower_bound(const float y, const float xmin, const float xmax) const
  {
    /* Bound each edge and vertex term independently over the row segment. */
    return finish_distance(std::max({edge01.lower_bound_squared(y, xmin, xmax),
                                     edge12.lower_bound_squared(y, xmin, xmax),
                                     edge20.lower_bound_squared(y, xmin, xmax)}),
                           float2(edge01.nearest_x(xmin, xmax), y),
                           float2(edge12.nearest_x(xmin, xmax), y),
                           float2(edge20.nearest_x(xmin, xmax), y));
  }
};

/* Match the scalar signed distance, including its final square root. */
template<typename Float> static Float triangle_distances(const TriangleDistance &triangle,
                                                        const int x,
                                                        const int y)
{
  const float offsets[8] = {0, 1, 2, 3, 4, 5, 6, 7};
  const Float px = Float::set1(float(x)).add(Float::loadu(offsets));
  const Float py = Float::set1(float(y));
  const Float zero = Float::set1(0.0f);

  const auto vertex_squared = [&](const TriangleDistance::Edge &edge) {
    const Float dx = px.sub(Float::set1(edge.start.x));
    const Float dy = py.sub(Float::set1(edge.start.y));
    return dx.mul(dx).add(dy.mul(dy));
  };
  const auto edge_squared = [&](const TriangleDistance::Edge &edge) {
    if (edge.length_squared < 1e-40f) {
      return vertex_squared(edge);
    }
    const Float dx = px.sub(Float::set1(edge.start.x));
    const Float dy = py.sub(Float::set1(edge.start.y));
    const Float numerator = Float::set1(edge.direction.x).mul(dy).sub(
        Float::set1(edge.direction.y).mul(dx));
    const Float square = numerator.mul(numerator);
    return square.blend(square.mul(Float::set1(-1.0f)), numerator.cmp_lt(zero))
        .div(Float::set1(edge.length_squared));
  };

  /* Ordered selections retain the first value on ties, as std::min/max do. */
  Float edge = edge_squared(triangle.edge01);
  const Float edge12 = edge_squared(triangle.edge12);
  const Float edge20 = edge_squared(triangle.edge20);
  edge = edge.blend(edge12, edge.cmp_lt(edge12));
  edge = edge.blend(edge20, edge.cmp_lt(edge20));
  Float outside = edge;
  for (const TriangleDistance::Edge *vertex : {&triangle.edge01, &triangle.edge12, &triangle.edge20}) {
    const Float squared = vertex_squared(*vertex);
    outside = outside.blend(squared, squared.cmp_lt(outside));
  }
  const Float inside = edge.cmp_lt(zero);
  const Float distance = outside.blend(zero.sub(edge), inside).sqrt();
  return distance.blend(zero.sub(distance), inside);
}

/* With a hotspot row, return the hit mask and retain the exact extents for witness selection. */
template<typename Float>
static unsigned int trace_triangle_lanes(const TriangleDistance &triangle,
                                         const int x,
                                         const int y,
                                         const float epsilon,
                                         const float *hotspots,
                                         float *values)
{
  const Float distance = triangle_distances<Float>(triangle, x, y);
  if (hotspots == nullptr) {
    distance.storeu(values);
    return 0;
  }
  const Float threshold = Float::set1(epsilon);
  const Float hotspot = Float::loadu(hotspots);
  const Float extent = threshold.sub(distance).sub(hotspot);
  extent.storeu(values);
  return unsigned(Float::set1(0.0f).cmp_lt(extent).movemask() &
                  ~threshold.cmp_lt(hotspot).movemask());
}

#ifdef WITH_BLI_AVX2
unsigned int trace_triangle_lanes_avx2(const TriangleDistance &triangle,
                                       int x,
                                       int y,
                                       float epsilon,
                                       const float *hotspots,
                                       float *values);
#endif

}  // namespace blender::geometry::uv_pack
