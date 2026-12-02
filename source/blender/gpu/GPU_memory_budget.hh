/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <cstdint>

namespace blender {

struct GPUMemoryBudget {
  bool valid = false;
  uint64_t budget_bytes = 0;
  uint64_t usage_bytes = 0;
  uint64_t headroom_bytes = 0;
};

/** Query the active device's local memory budget at an allocation or cache boundary. */
GPUMemoryBudget GPU_memory_budget_query();
/** Query available physical memory. */
GPUMemoryBudget GPU_memory_budget_query_system();

}  // namespace blender
