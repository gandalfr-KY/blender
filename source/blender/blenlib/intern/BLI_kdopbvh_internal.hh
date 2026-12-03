// SPDX-FileCopyrightText: 2026 Blender Authors
//
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cstdint>

#include "BLI_kdopbvh.hh"
#include "BLI_math_vector.h"
#include "BLI_simd_vec.hh"
#include "BLI_vector.hh"

namespace blender::kdopbvh {

struct alignas(64) BVH8Node {
  float bounds[6][8];
  int child[8];
  int next_group = -1;
  uint8_t count = 0;
  uint8_t leaf_mask = 0;
};

static_assert(sizeof(BVH8Node) == 256);

struct RaySlabs {
  float origin[3];
  float inverse[3];
  float direction[3];
};

template<typename Simd>
inline int distance_lanes(const BVH8Node &node,
                          const int offset,
                          const float point[3],
                          const float limit,
                          float distances[8])
{
  Simd squared[3];
  for (int axis = 0; axis < 3; axis++) {
    const Simd query = Simd::set1(point[axis]);
    const Simd lo = Simd::loadu(node.bounds[2 * axis] + offset);
    const Simd hi = Simd::loadu(node.bounds[2 * axis + 1] + offset);
    /* Match the scalar clamp and subtraction, including their operand order. */
    const Simd delta = query.max(lo).min(hi).sub(query);
    squared[axis] = delta.mul(delta);
  }
  const Simd result = squared[0].add(squared[1]).add(squared[2]);
  result.storeu(distances + offset);
  return result.cmp_lt(Simd::set1(limit)).movemask() << offset;
}

template<typename Simd>
inline int ray_lanes(const BVH8Node &node,
                     const int offset,
                     const RaySlabs &ray,
                     const float limit,
                     float distances[8])
{
  Simd near[3], far[3];
  int misses = 0;
  for (int axis = 0; axis < 3; axis++) {
    const int sign = ray.inverse[axis] < 0.0f;
    const Simd origin = Simd::set1(ray.origin[axis]);
    if (ray.direction[axis] == 0.0f) {
      const Simd lo = Simd::loadu(node.bounds[2 * axis] + offset);
      const Simd hi = Simd::loadu(node.bounds[2 * axis + 1] + offset);
      misses |= ~(lo.cmp_le(origin).movemask() & origin.cmp_le(hi).movemask());
      near[axis] = Simd::set1(-FLT_MAX);
      far[axis] = Simd::set1(FLT_MAX);
      continue;
    }
    const Simd inverse = Simd::set1(ray.inverse[axis]);
    near[axis] = Simd::loadu(node.bounds[2 * axis + sign] + offset).sub(origin).mul(inverse);
    far[axis] = Simd::loadu(node.bounds[2 * axis + 1 - sign] + offset).sub(origin).mul(inverse);
  }

  /* Match the ordered interval comparisons in fast_ray_nearest_hit. */
  for (int axis = 0; axis < 3; axis++) {
    misses |= far[axis].cmp_lt(Simd::set1(0.0f)).movemask();
    misses |= Simd::set1(limit).cmp_lt(near[axis]).movemask();
    for (int other = axis + 1; other < 3; other++) {
      misses |= far[axis].cmp_lt(near[other]).movemask();
      misses |= far[other].cmp_lt(near[axis]).movemask();
    }
  }
  const Simd result = near[2].max(near[1].max(near[0]));
  result.storeu(distances + offset);
  return ((~misses) & ((1 << Simd::width) - 1)) << offset;
}

template<typename Test, typename Limit, typename Visit>
inline void traverse_sorted(const BVH8Node *nodes, Test test, Limit limit, Visit visit)
{
  struct Entry {
    int index;
    float distance;
    int parent;
    int lane;
  };

  Vector<Entry, 128> stack;
  stack.append({0, -FLT_MAX, -1, 0});
  while (!stack.is_empty()) {
    const Entry entry = stack.pop_last();
    if (entry.distance >= limit()) {
      continue;
    }
    if (entry.parent >= 0) {
      visit(nodes[entry.parent], entry.lane, entry.distance);
      continue;
    }

    const BVH8Node &node = nodes[entry.index];
    float distances[8];
    const int mask = test(node, limit(), distances) & ((1 << node.count) - 1);
    if (node.next_group >= 0) {
      stack.append({node.next_group, entry.distance, -1, 0});
    }
    int lanes[8];
    int count = 0;
    for (int lane = 0; lane < node.count; lane++) {
      if (!(mask & (1 << lane)) || distances[lane] >= limit()) {
        continue;
      }
      int i = count++;
      while (i > 0 && distances[lanes[i - 1]] > distances[lane]) {
        lanes[i] = lanes[i - 1];
        i--;
      }
      lanes[i] = lane;
    }
    while (count > 0) {
      const int lane = lanes[--count];
      const bool leaf = node.leaf_mask & (1 << lane);
      stack.append({node.child[lane], distances[lane], leaf ? entry.index : -1, lane});
    }
  }
}

template<typename Simd>
inline void find_nearest(const BVH8Node *nodes,
                         const float proj[3],
                         const float co[3],
                         BVHTreeNearest &nearest,
                         BVHTree_NearestPointCallback callback,
                         void *userdata)
{
  traverse_sorted(
      nodes,
      [&](const BVH8Node &node, float limit, float distances[8]) {
        int mask = 0;
        for (int offset = 0; offset < 8; offset += Simd::width) {
          mask |= distance_lanes<Simd>(node, offset, proj, limit, distances);
        }
        return mask;
      },
      [&]() { return nearest.dist_sq; },
      [&](const BVH8Node &node, int lane, float distance) {
        if (callback) {
          callback(userdata, node.child[lane], co, &nearest);
        }
        else {
          nearest.index = node.child[lane];
          nearest.dist_sq = distance;
          for (int axis = 0; axis < 3; axis++) {
            nearest.co[axis] = std::min(node.bounds[2 * axis + 1][lane],
                                        std::max(node.bounds[2 * axis][lane], proj[axis]));
          }
        }
      });
}

template<typename Simd, bool All>
inline void ray_cast(const BVH8Node *nodes,
                     const RaySlabs &slabs,
                     const BVHTreeRay &ray,
                     BVHTreeRayHit &hit,
                     BVHTree_RayCastCallback callback,
                     void *userdata)
{
  traverse_sorted(
      nodes,
      [&](const BVH8Node &node, float limit, float distances[8]) {
        int mask = 0;
        for (int offset = 0; offset < 8; offset += Simd::width) {
          mask |= ray_lanes<Simd>(node, offset, slabs, limit, distances);
        }
        return mask;
      },
      [&]() { return hit.dist; },
      [&](const BVH8Node &node, int lane, float distance) {
        if constexpr (All) {
          (void)distance;
          const float limit = hit.dist;
          callback(userdata, node.child[lane], &ray, &hit);
          hit.index = -1;
          hit.dist = limit;
        }
        else if (callback) {
          callback(userdata, node.child[lane], &ray, &hit);
        }
        else {
          hit.index = node.child[lane];
          hit.dist = distance;
          madd_v3_v3v3fl(hit.co, ray.origin, ray.direction, distance);
        }
      });
}

template<typename Simd>
inline int range_query(const BVH8Node *nodes,
                       const float co[3],
                       float radius_sq,
                       BVHTree_RangeQuery callback,
                       void *userdata)
{
  Vector<int32_t, 128> stack;
  stack.append(0);
  int hits = 0;
  while (!stack.is_empty()) {
    const BVH8Node &node = nodes[stack.pop_last()];
    float distances[8];
    uint32_t mask = 0;
    for (int offset = 0; offset < 8; offset += Simd::width) {
      mask |= distance_lanes<Simd>(node, offset, co, radius_sq, distances);
    }
    mask &= (1u << node.count) - 1;
    uint32_t leaf_hits = mask & node.leaf_mask;
    while (leaf_hits) {
      const int lane = std::countr_zero(leaf_hits);
      leaf_hits &= leaf_hits - 1;
      callback(userdata, node.child[lane], co, distances[lane]);
      hits++;
    }
    if (node.next_group >= 0) {
      stack.append(node.next_group);
    }
    uint32_t child_hits = mask & ~uint32_t(node.leaf_mask);
    while (child_hits) {
      const int lane = std::countr_zero(child_hits);
      child_hits &= child_hits - 1;
      stack.append(node.child[lane]);
    }
  }
  return hits;
}

#ifdef WITH_BLI_AVX2
void find_nearest_avx2(const BVH8Node *nodes,
                       const float proj[3],
                       const float co[3],
                       BVHTreeNearest &nearest,
                       BVHTree_NearestPointCallback callback,
                       void *userdata);

void ray_cast_avx2(const BVH8Node *nodes,
                   const RaySlabs &slabs,
                   const BVHTreeRay &ray,
                   BVHTreeRayHit &hit,
                   BVHTree_RayCastCallback callback,
                   void *userdata,
                   bool all);

int range_query_avx2(const BVH8Node *nodes,
                     const float co[3],
                     float radius_sq,
                     BVHTree_RangeQuery callback,
                     void *userdata);
#endif

}  // namespace blender::kdopbvh
