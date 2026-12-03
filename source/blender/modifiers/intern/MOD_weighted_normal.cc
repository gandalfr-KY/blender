/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup modifiers
 */

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "BLI_array.hh"
#include "BLI_enumerable_thread_specific.hh"
#include "BLI_math_vector.h"
#include "BLI_task.hh"
#include "BLI_vector.hh"

#include "BLT_translation.hh"

#include "DNA_mesh_types.h"
#include "DNA_meshdata_types.h"
#include "DNA_screen_types.h"

#include "BKE_attribute.hh"
#include "BKE_context.hh"
#include "BKE_deform.hh"
#include "BKE_lib_id.hh"
#include "BKE_mesh.hh"
#include "BKE_screen.hh"

#include "UI_interface_layout.hh"
#include "UI_resources.hh"

#include "RNA_access.hh"
#include "RNA_prototypes.hh"

#include "MOD_modifiertypes.hh"
#include "MOD_ui_common.hh"
#include "MOD_util.hh"

#include "bmesh.hh"

namespace blender {

#define CLNORS_VALID_VEC_LEN (1e-6f)

struct ModePair {
  float val; /* Contains mode based value (face area / corner angle). */
  int index; /* Index value per face or per loop. */
};

/* Sorting function used in modifier, sorts in decreasing order. */
static int modepair_cmp_by_val_inverse(const void *p1, const void *p2)
{
  const ModePair *r1 = static_cast<const ModePair *>(p1);
  const ModePair *r2 = static_cast<const ModePair *>(p2);

  return (r1->val < r2->val) ? 1 : ((r1->val > r2->val) ? -1 : 0);
}

/* There will be one of those per vertex
 * (simple case, computing one normal per vertex), or per smooth fan. */
struct WeightedNormalDataAggregateItem {
  float normal[3];

  int loops_num;     /* Count number of loops using this item so far. */
  float curr_val;    /* Current max val for this item. */
  int curr_strength; /* Current max strength encountered for this item. */
};

#define NUM_CACHED_INVERSE_POWERS_OF_WEIGHT 128

struct WeightedNormalData {
  int verts_num;

  Span<float3> vert_positions;
  Span<float3> vert_normals;
  MutableSpan<bool> sharp_edges;

  Span<int> corner_verts;
  Span<int> corner_edges;
  GroupedSpan<int> vert_to_face_map;
  GroupedSpan<int> vert_to_corner_map;
  Span<int> loop_to_face;
  MutableSpan<short2> clnors;

  OffsetIndices<int> faces;
  Span<float3> face_normals;
  VArraySpan<bool> sharp_faces;
  VArray<int> face_strength;

  const MDeformVert *dvert;
  int defgrp_index;
  bool use_invert_vgroup;

  float weight;
  short mode;
};

struct InversePowerCache {
  float values[NUM_CACHED_INVERSE_POWERS_OF_WEIGHT];
  bool computed[NUM_CACHED_INVERSE_POWERS_OF_WEIGHT] = {};

  float get(const float weight, const int loops_num)
  {
    if (loops_num < NUM_CACHED_INVERSE_POWERS_OF_WEIGHT) {
      if (!computed[loops_num]) {
        values[loops_num] = 1.0f / powf(weight, loops_num);
        computed[loops_num] = true;
      }
      return values[loops_num];
    }
    return 1.0f / powf(weight, loops_num);
  }
};

/**
 * Check strength of given face compared to those found so far for that given item
 * (vertex or smooth fan), and reset matching item_data in case we get a stronger new strength.
 */
static bool check_item_face_strength(const WeightedNormalData *wn_data,
                                     WeightedNormalDataAggregateItem *item_data,
                                     const int face_index)
{
  const int mp_strength = wn_data->face_strength[face_index];

  if (mp_strength > item_data->curr_strength) {
    item_data->curr_strength = mp_strength;
    item_data->curr_val = 0.0f;
    item_data->loops_num = 0;
    zero_v3(item_data->normal);
  }

  return mp_strength == item_data->curr_strength;
}

static void aggregate_item_normal(const WeightedNormalModifierData *wnmd,
                                  const WeightedNormalData *wn_data,
                                  InversePowerCache &inv_power_cache,
                                  WeightedNormalDataAggregateItem *item_data,
                                  const int face_index,
                                  const float curr_val,
                                  const bool use_face_influence)
{
  const Span<float3> face_normals = wn_data->face_normals;

  if (use_face_influence && !check_item_face_strength(wn_data, item_data, face_index)) {
    return;
  }

  /* If item's curr_val is 0 init it to present value. */
  if (item_data->curr_val == 0.0f) {
    item_data->curr_val = curr_val;
  }
  if (!compare_ff(item_data->curr_val, curr_val, wnmd->thresh)) {
    /* item's curr_val and present value differ more than threshold, update. */
    item_data->loops_num++;
    item_data->curr_val = curr_val;
  }

  const float inverted_n_weight = inv_power_cache.get(wn_data->weight, item_data->loops_num);

  madd_v3_v3fl(item_data->normal, face_normals[face_index], curr_val * inverted_n_weight);
}

static bool has_nan_values(const Span<ModePair> pairs)
{
  return threading::parallel_reduce(
      pairs.index_range(),
      4096,
      false,
      [&](const IndexRange range, const bool found) {
        if (found) {
          return true;
        }
        for (const int i : range) {
          if (std::isnan(pairs[i].val)) {
            return true;
          }
        }
        return false;
      },
      [](const bool a, const bool b) { return a || b; });
}

static void apply_weights_vertex_normal(const WeightedNormalModifierData *wnmd,
                                        const WeightedNormalData *wn_data,
                                        Array<ModePair> &mode_pairs)
{
  const int verts_num = wn_data->verts_num;
  const Span<float3> positions = wn_data->vert_positions;
  const OffsetIndices faces = wn_data->faces;
  const Span<int> corner_verts = wn_data->corner_verts;
  const Span<int> corner_edges = wn_data->corner_edges;
  const Span<int> corner_to_face = wn_data->loop_to_face;
  const Span<float3> face_normals = wn_data->face_normals;
  const MutableSpan<short2> clnors = wn_data->clnors;

  const bool keep_sharp = (wnmd->flag & MOD_WEIGHTEDNORMAL_KEEP_SHARP) != 0;
  const bool use_face_influence = (wnmd->flag & MOD_WEIGHTEDNORMAL_FACE_INFLUENCE) != 0 &&
                                  bool(wn_data->face_strength);
  const bool has_vgroup = wn_data->dvert != nullptr;
  const bool use_face_area = wn_data->mode == MOD_WEIGHTEDNORMAL_MODE_FACE;

  bke::mesh::CornerNormalSpaceArray lnors_spacearr;
  Array<float3> corner_normals;
  if (keep_sharp || has_vgroup) {
    lnors_spacearr.create_corners_by_space = true;
    corner_normals.reinitialize(corner_verts.size());
    bke::mesh::normals_calc_corners(positions,
                                    faces,
                                    corner_verts,
                                    corner_edges,
                                    wn_data->vert_to_face_map,
                                    face_normals,
                                    wn_data->sharp_edges,
                                    wn_data->sharp_faces,
                                    clnors,
                                    &lnors_spacearr,
                                    corner_normals);
  }

  Array<float3> weighted_normals(keep_sharp ? lnors_spacearr.spaces.size() : verts_num);
  const bool any_nan = has_nan_values(mode_pairs);

  auto aggregate_by_global_ranks = [&](const Span<int> item_indices,
                                       const Span<int> rank_by_index) {
    threading::parallel_for(item_indices.index_range(), 256, [&](const IndexRange range) {
      InversePowerCache inv_power_cache;
      Vector<int, 16> ranks;
      for (const int idx : range) {
        const int i = item_indices[idx];
        const Span<int> corners = keep_sharp ? lnors_spacearr.corners_by_space[i].as_span() :
                                               wn_data->vert_to_corner_map[i];
        if (corners.is_empty()) {
          weighted_normals[i] = float3(0.0f);
          continue;
        }
        if (has_vgroup) {
          const int vert = keep_sharp ? corner_verts[corners.first()] : i;
          const bool vert_of_group = BKE_defvert_find_index(&wn_data->dvert[vert],
                                                            wn_data->defgrp_index) != nullptr;
          if (vert_of_group == wn_data->use_invert_vgroup) {
            weighted_normals[i] = float3(0.0f);
            continue;
          }
        }

        ranks.clear();
        for (const int corner : corners) {
          ranks.append(rank_by_index[use_face_area ? corner_to_face[corner] : corner]);
        }
        std::sort(ranks.begin(), ranks.end());

        WeightedNormalDataAggregateItem item{};
        item.curr_strength = FACE_STRENGTH_WEAK;
        for (const int rank : ranks) {
          const ModePair &pair = mode_pairs[rank];
          const int face = use_face_area ? pair.index : corner_to_face[pair.index];
          aggregate_item_normal(
              wnmd, wn_data, inv_power_cache, &item, face, pair.val, use_face_influence);
        }
        if (normalize_v3(item.normal) < CLNORS_VALID_VEC_LEN) {
          zero_v3(item.normal);
        }
        copy_v3_v3(weighted_normals[i], item.normal);
      }
    });
  };

  if (any_nan) {
    qsort(mode_pairs.data(), mode_pairs.size(), sizeof(ModePair), modepair_cmp_by_val_inverse);
    Array<int> rank_by_index(mode_pairs.size());
    threading::parallel_for(mode_pairs.index_range(), 4096, [&](const IndexRange range) {
      for (const int rank : range) {
        rank_by_index[mode_pairs[rank].index] = rank;
      }
    });
    Array<int> all_items(weighted_normals.size());
    threading::parallel_for(all_items.index_range(), 4096, [&](const IndexRange range) {
      for (const int i : range) {
        all_items[i] = i;
      }
    });
    aggregate_by_global_ranks(all_items, rank_by_index);
  }
  else {
    /* Fast path: sort each item's small local neighborhood directly without any global sort.
     * Any item with equal local values falls back to a single legacy qsort to guarantee exact
     * tie-order parity without double-sorting or duplicating the ModePair array. */
    threading::EnumerableThreadSpecific<Vector<int>> tied_items_tls;
    threading::parallel_for(weighted_normals.index_range(), 256, [&](const IndexRange range) {
      InversePowerCache inv_power_cache;
      Vector<ModePair, 16> local_pairs;
      Vector<int> &local_tied = tied_items_tls.local();
      for (const int i : range) {
        const Span<int> corners = keep_sharp ? lnors_spacearr.corners_by_space[i].as_span() :
                                               wn_data->vert_to_corner_map[i];
        if (corners.is_empty()) {
          weighted_normals[i] = float3(0.0f);
          continue;
        }
        if (has_vgroup) {
          const int vert = keep_sharp ? corner_verts[corners.first()] : i;
          const bool vert_of_group = BKE_defvert_find_index(&wn_data->dvert[vert],
                                                            wn_data->defgrp_index) != nullptr;
          if (vert_of_group == wn_data->use_invert_vgroup) {
            weighted_normals[i] = float3(0.0f);
            continue;
          }
        }

        local_pairs.clear();
        for (const int corner : corners) {
          local_pairs.append(mode_pairs[use_face_area ? corner_to_face[corner] : corner]);
        }
        std::sort(local_pairs.begin(),
                  local_pairs.end(),
                  [](const ModePair &a, const ModePair &b) { return a.val > b.val; });

        bool has_local_tie = false;
        for (int k = 1; k < local_pairs.size(); k++) {
          if (local_pairs[k - 1].val == local_pairs[k].val) {
            has_local_tie = true;
            break;
          }
        }
        if (has_local_tie) {
          local_tied.append(i);
          continue;
        }

        WeightedNormalDataAggregateItem item{};
        item.curr_strength = FACE_STRENGTH_WEAK;
        for (const ModePair &pair : local_pairs) {
          const int face = use_face_area ? pair.index : corner_to_face[pair.index];
          aggregate_item_normal(
              wnmd, wn_data, inv_power_cache, &item, face, pair.val, use_face_influence);
        }
        if (normalize_v3(item.normal) < CLNORS_VALID_VEC_LEN) {
          zero_v3(item.normal);
        }
        copy_v3_v3(weighted_normals[i], item.normal);
      }
    });

    Vector<int> tied_items;
    for (const Vector<int> &local_tied : tied_items_tls) {
      tied_items.extend(local_tied);
    }
    if (!tied_items.is_empty()) {
      qsort(mode_pairs.data(), mode_pairs.size(), sizeof(ModePair), modepair_cmp_by_val_inverse);
      Array<int> rank_by_index(mode_pairs.size());
      threading::parallel_for(mode_pairs.index_range(), 4096, [&](const IndexRange range) {
        for (const int rank : range) {
          rank_by_index[mode_pairs[rank].index] = rank;
        }
      });
      aggregate_by_global_ranks(tied_items, rank_by_index);
    }
  }

  if (keep_sharp || has_vgroup) {
    /* Keep the previously decoded custom normals when the weighted normal is zero. */
    threading::parallel_for(corner_verts.index_range(), 4096, [&](const IndexRange range) {
      for (const int corner : range) {
        const int i = keep_sharp ? lnors_spacearr.corner_space_indices[corner] :
                                   corner_verts[corner];
        if (!is_zero_v3(weighted_normals[i])) {
          corner_normals[corner] = weighted_normals[i];
        }
      }
    });
    bke::mesh::normals_corner_custom_set_with_spaces(positions,
                                                     faces,
                                                     corner_verts,
                                                     corner_edges,
                                                     wn_data->vert_to_face_map,
                                                     face_normals,
                                                     wn_data->sharp_faces,
                                                     wn_data->sharp_edges,
                                                     corner_normals,
                                                     clnors,
                                                     lnors_spacearr);
  }
  else {
    bke::mesh::normals_corner_custom_set_from_verts(positions,
                                                    faces,
                                                    corner_verts,
                                                    corner_edges,
                                                    wn_data->vert_to_face_map,
                                                    wn_data->vert_normals,
                                                    face_normals,
                                                    wn_data->sharp_faces,
                                                    wn_data->sharp_edges,
                                                    weighted_normals,
                                                    clnors);
  }
}

static void wn_face_area(const WeightedNormalModifierData *wnmd, const WeightedNormalData *wn_data)
{
  const Span<float3> positions = wn_data->vert_positions;
  const OffsetIndices faces = wn_data->faces;
  const Span<int> corner_verts = wn_data->corner_verts;
  Array<ModePair> face_area(faces.size());

  threading::parallel_for(faces.index_range(), 512, [&](const IndexRange range) {
    for (const int i : range) {
      face_area[i] = {bke::mesh::face_area_calc(positions, corner_verts.slice(faces[i])), i};
    }
  });
  apply_weights_vertex_normal(wnmd, wn_data, face_area);
}

static void wn_corner_angle(const WeightedNormalModifierData *wnmd,
                            const WeightedNormalData *wn_data)
{
  const Span<float3> positions = wn_data->vert_positions;
  const OffsetIndices faces = wn_data->faces;
  const Span<int> corner_verts = wn_data->corner_verts;
  Array<ModePair> corner_angle(corner_verts.size());

  threading::parallel_for(faces.index_range(), 512, [&](const IndexRange range) {
    Vector<float, 16> angles;
    for (const int i : range) {
      const IndexRange face = faces[i];
      angles.resize(face.size());
      bke::mesh::face_angles_calc(positions, corner_verts.slice(face), angles);
      for (const int corner : face) {
        corner_angle[corner] = {float(M_PI) - angles[corner - face.start()], corner};
      }
    }
  });
  apply_weights_vertex_normal(wnmd, wn_data, corner_angle);
}

static void wn_face_with_angle(const WeightedNormalModifierData *wnmd,
                               const WeightedNormalData *wn_data)
{
  const Span<float3> positions = wn_data->vert_positions;
  const OffsetIndices faces = wn_data->faces;
  const Span<int> corner_verts = wn_data->corner_verts;
  Array<ModePair> combined(corner_verts.size());

  threading::parallel_for(faces.index_range(), 512, [&](const IndexRange range) {
    Vector<float, 16> angles;
    for (const int i : range) {
      const IndexRange face = faces[i];
      const Span<int> face_verts = corner_verts.slice(face);
      const float face_area = bke::mesh::face_area_calc(positions, face_verts);
      angles.resize(face.size());
      bke::mesh::face_angles_calc(positions, face_verts, angles);
      for (const int corner : face) {
        combined[corner] = {(float(M_PI) - angles[corner - face.start()]) * face_area, corner};
      }
    }
  });
  apply_weights_vertex_normal(wnmd, wn_data, combined);
}

static Mesh *modify_mesh(ModifierData *md, const ModifierEvalContext *ctx, Mesh *mesh)
{
  WeightedNormalModifierData *wnmd = reinterpret_cast<WeightedNormalModifierData *>(md);

  Mesh *result;
  result = id_cast<Mesh *>(BKE_id_copy_ex(nullptr, &mesh->id, nullptr, LIB_ID_COPY_LOCALIZE));

  const int verts_num = result->verts_num;
  const Span<float3> positions = mesh->vert_positions();
  const OffsetIndices faces = result->faces();
  const Span<int> corner_verts = mesh->corner_verts();
  const Span<int> corner_edges = mesh->corner_edges();

  /* Right now:
   * If weight = 50 then all faces are given equal weight.
   * If weight > 50 then more weight given to faces with larger values (face area / corner angle).
   * If weight < 50 then more weight given to faces with lesser values. However current calculation
   * does not converge to min/max.
   */
  float weight = float(wnmd->weight) / 50.0f;
  if (wnmd->weight == 100) {
    weight = float(SHRT_MAX);
  }
  else if (wnmd->weight == 1) {
    weight = 1 / float(SHRT_MAX);
  }
  else if ((weight - 1) * 25 > 1) {
    weight = (weight - 1) * 25;
  }

  const MDeformVert *dvert;
  int defgrp_index;
  MOD_get_vgroup(ctx->object, mesh, wnmd->defgrp_name, &dvert, &defgrp_index);

  const Span<int> loop_to_face_map = result->corner_to_face_map();

  bke::MutableAttributeAccessor attributes = result->attributes_for_write();
  bke::SpanAttributeWriter<bool> sharp_edges = attributes.lookup_or_add_for_write_span<bool>(
      "sharp_edge", bke::AttrDomain::Edge);
  bke::SpanAttributeWriter clnors = attributes.lookup_or_add_for_write_span<short2>(
      "custom_normal", bke::AttrDomain::Corner);
  if (!clnors) {
    return result;
  }

  WeightedNormalData wn_data{};
  wn_data.verts_num = verts_num;

  wn_data.vert_positions = positions;
  wn_data.vert_normals = result->vert_normals();
  wn_data.sharp_edges = sharp_edges.span;

  wn_data.corner_verts = corner_verts;
  wn_data.corner_edges = corner_edges;
  if (!(wnmd->flag & MOD_WEIGHTEDNORMAL_KEEP_SHARP)) {
    wn_data.vert_to_corner_map = result->vert_to_corner_map();
  }
  wn_data.vert_to_face_map = result->vert_to_face_map();
  wn_data.loop_to_face = loop_to_face_map;
  wn_data.clnors = clnors.span;

  wn_data.faces = faces;
  wn_data.face_normals = mesh->face_normals_true();
  wn_data.sharp_faces = *attributes.lookup<bool>("sharp_face", bke::AttrDomain::Face);
  wn_data.face_strength = *attributes.lookup<int>(MOD_WEIGHTEDNORMALS_FACEWEIGHT_CDLAYER_ID,
                                                  bke::AttrDomain::Face);

  wn_data.dvert = dvert;
  wn_data.defgrp_index = defgrp_index;
  wn_data.use_invert_vgroup = (wnmd->flag & MOD_WEIGHTEDNORMAL_INVERT_VGROUP) != 0;

  wn_data.weight = weight;
  wn_data.mode = wnmd->mode;

  switch (wnmd->mode) {
    case MOD_WEIGHTEDNORMAL_MODE_FACE:
      wn_face_area(wnmd, &wn_data);
      break;
    case MOD_WEIGHTEDNORMAL_MODE_ANGLE:
      wn_corner_angle(wnmd, &wn_data);
      break;
    case MOD_WEIGHTEDNORMAL_MODE_FACE_ANGLE:
      wn_face_with_angle(wnmd, &wn_data);
      break;
  }

  result->runtime->is_original_bmesh = false;

  sharp_edges.finish();
  clnors.finish();

  return result;
}

static void init_data(ModifierData *md)
{
  WeightedNormalModifierData *wnmd = reinterpret_cast<WeightedNormalModifierData *>(md);
  INIT_DEFAULT_STRUCT_AFTER(wnmd, modifier);
}

static void required_data_mask(ModifierData *md, CustomData_MeshMasks *r_cddata_masks)
{
  WeightedNormalModifierData *wnmd = reinterpret_cast<WeightedNormalModifierData *>(md);

  if (wnmd->defgrp_name[0] != '\0') {
    r_cddata_masks->vmask |= CD_MASK_MDEFORMVERT;
  }

  if (wnmd->flag & MOD_WEIGHTEDNORMAL_FACE_INFLUENCE) {
    r_cddata_masks->pmask |= CD_MASK_PROP_INT32;
  }
}

static void panel_draw(const bContext * /*C*/, Panel *panel)
{
  ui::Layout &layout = *panel->layout;

  PointerRNA ob_ptr;
  PointerRNA *ptr = modifier_panel_get_property_pointers(panel, &ob_ptr);

  layout.use_property_split_set(true);

  layout.prop(ptr, "mode", UI_ITEM_NONE, std::nullopt, ICON_NONE);

  layout.prop(ptr, "weight", UI_ITEM_NONE, IFACE_("Weight"), ICON_NONE);
  layout.prop(ptr, "thresh", UI_ITEM_NONE, IFACE_("Threshold"), ICON_NONE);

  ui::Layout &col = layout.column(false);
  col.prop(ptr, "keep_sharp", UI_ITEM_NONE, std::nullopt, ICON_NONE);
  col.prop(ptr, "use_face_influence", UI_ITEM_NONE, std::nullopt, ICON_NONE);

  modifier_vgroup_ui(layout, ptr, &ob_ptr, "vertex_group", "invert_vertex_group", std::nullopt);

  modifier_error_message_draw(layout, ptr);
}

static void panel_register(ARegionType *region_type)
{
  modifier_panel_register(region_type, eModifierType_WeightedNormal, panel_draw);
}

ModifierTypeInfo modifierType_WeightedNormal = {
    /*idname*/ "WeightedNormal",
    /*name*/ N_("WeightedNormal"),
    /*struct_name*/ "WeightedNormalModifierData",
    /*struct_size*/ sizeof(WeightedNormalModifierData),
    /*srna*/ &RNA_WeightedNormalModifier,
    /*type*/ ModifierTypeType::Constructive,
    /*flags*/ eModifierTypeFlag_AcceptsMesh | eModifierTypeFlag_SupportsMapping |
        eModifierTypeFlag_SupportsEditmode | eModifierTypeFlag_EnableInEditmode,
    /*icon*/ ICON_MOD_NORMALEDIT,

    /*copy_data*/ BKE_modifier_copydata_generic,

    /*deform_verts*/ nullptr,
    /*deform_matrices*/ nullptr,
    /*deform_verts_EM*/ nullptr,
    /*deform_matrices_EM*/ nullptr,
    /*modify_mesh*/ modify_mesh,
    /*modify_geometry_set*/ nullptr,

    /*init_data*/ init_data,
    /*required_data_mask*/ required_data_mask,
    /*free_data*/ nullptr,
    /*is_disabled*/ nullptr,
    /*update_depsgraph*/ nullptr,
    /*depends_on_time*/ nullptr,
    /*depends_on_normals*/ nullptr,
    /*foreach_ID_link*/ nullptr,
    /*foreach_tex_link*/ nullptr,
    /*free_runtime_data*/ nullptr,
    /*panel_register*/ panel_register,
    /*blend_write*/ nullptr,
    /*blend_read*/ nullptr,
    /*foreach_cache*/ nullptr,
    /*foreach_working_space_color*/ nullptr,
};

}  // namespace blender
