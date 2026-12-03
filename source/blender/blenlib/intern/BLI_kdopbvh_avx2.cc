// SPDX-FileCopyrightText: 2026 Blender Authors
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include "BLI_kdopbvh_internal.hh"

namespace blender::kdopbvh {

void find_nearest_avx2(const BVH8Node *nodes,
                       const float proj[3],
                       const float co[3],
                       BVHTreeNearest &nearest,
                       BVHTree_NearestPointCallback callback,
                       void *userdata)
{
  find_nearest<simd::SimdFloat8>(nodes, proj, co, nearest, callback, userdata);
}

void ray_cast_avx2(const BVH8Node *nodes,
                   const RaySlabs &slabs,
                   const BVHTreeRay &ray,
                   BVHTreeRayHit &hit,
                   BVHTree_RayCastCallback callback,
                   void *userdata,
                   bool all)
{
  if (all) {
    ray_cast<simd::SimdFloat8, true>(nodes, slabs, ray, hit, callback, userdata);
  }
  else {
    ray_cast<simd::SimdFloat8, false>(nodes, slabs, ray, hit, callback, userdata);
  }
}

int range_query_avx2(const BVH8Node *nodes,
                     const float co[3],
                     float radius_sq,
                     BVHTree_RangeQuery callback,
                     void *userdata)
{
  return range_query<simd::SimdFloat8>(nodes, co, radius_sq, callback, userdata);
}

}  // namespace blender::kdopbvh
