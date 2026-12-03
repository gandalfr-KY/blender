/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <cstdlib>
#include <cstring>
#include <limits>

#include "eevee_lightprobe_planar.hh"
#include "eevee_instance.hh"

namespace blender::eevee {

using namespace blender::math;

/* -------------------------------------------------------------------- */
/** \name Planar Probe
 * \{ */

void PlanarProbe::set_view(const draw::View &view, int layer_id)
{
  /* Invert the up axis to avoid changing handedness (see #137022). */
  this->viewmat = from_scale<float4x4>(float3(1, -1, 1)) * view.viewmat() *
                  reflection_matrix_get();
  this->winmat = view.winmat();
  /* Invert Y offset in the projection matrix to compensate the flip above (see #141112). */
  this->winmat[2][1] = -this->winmat[2][1];

  this->wininv = invert(this->winmat);

  this->world_to_object_transposed = float3x4(transpose(world_to_plane));
  this->normal = normalize(plane_to_world.z_axis());

  float3 view_vec = view.is_persp() ? view.location() - plane_to_world.location() : view.forward();
  bool view_is_below_plane = dot(view_vec, plane_to_world.z_axis()) < 0.0;
  if (view_is_below_plane) {
    this->normal = -this->normal;
  }
  this->layer_id = layer_id;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Planar Probe Module
 * \{ */

void PlanarProbeModule::init()
{
  /* This triggers the compilation of clipped shader only if we can detect light-probe planes. */
  if (inst_.is_viewport() && !inst_.is_image_render) {
    /* This check needs to happen upfront before sync, so we use the previous sync result. */
    update_probes_ = !inst_.light_probes.planar_map_.is_empty();
  }
  else {
    /* TODO(jbakker): should we check on the subtype as well? Now it also populates even when
     * there are other light probes in the scene. */
    update_probes_ = DEG_id_type_any_exists(inst_.depsgraph, ID_LP);
  }

  do_display_draw_ = false;

  eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ;
  /* Tag the end of the array. */
  dummy_resources.dummy_probe_planar_buf_[0].layer_id = -1;
  dummy_resources.dummy_probe_planar_buf_.push_update();
  dummy_resources.dummy_radiance_tx_.ensure_2d_array(
      gpu::TextureFormat::UFLOAT_11_11_10, int2(1), 1, usage);
  dummy_resources.dummy_depth_tx_.ensure_2d_array(
      gpu::TextureFormat::SFLOAT_32_DEPTH, int2(1), 1, usage);
}

void PlanarProbeModule::end_sync()
{
  /* When first planar probes are enabled it can happen that the first sample is off. */
  if (!update_probes_ && !inst_.light_probes.planar_map_.is_empty()) {
    DRW_viewport_request_redraw();
  }
}

static bool planar_probe_frustum_enabled()
{
  const char *env = std::getenv("BLENDER_VRCHAT_OPT_EEVEE_PLANAR_PROBE_FRUSTUM");
  return !(env && std::strcmp(env, "0") == 0);
}

static bool planar_influence_outside_frustum(const PlanarProbe &probe,
                                             const std::array<float4, 6> &planes)
{
  /* Recover the volume from the same inverse transform the shader uses. Keep singular
   * probes because the shader's test need not describe a bounded volume in that case. */
  bool invertible;
  const double4x4 transform = invert(double4x4(probe.world_to_plane), invertible);
  if (!invertible) {
    return false;
  }
  for (const float4 &plane : planes) {
    const double3 normal(plane.xyz());
    const double3 center = transform.location();
    /* The shader tests abs(world_to_plane * position) < 1 on all axes. The Z axis
     * already includes influence distance. The reflection clip offset only affects capture. */
    const double radius = abs(dot(normal, transform.x_axis())) +
                         abs(dot(normal, transform.y_axis())) +
                         abs(dot(normal, transform.z_axis()));
    const double distance = dot(normal, center) + plane.w;
    const double magnitude = dot(abs(normal),
                                 abs(center) + abs(transform.x_axis()) + abs(transform.y_axis()) +
                                     abs(transform.z_axis())) +
                             abs(plane.w);
    const double tolerance = 32.0f * std::numeric_limits<float>::epsilon() * magnitude;
    if (distance + radius < -tolerance) {
      return true;
    }
  }
  return false;
}

void PlanarProbeModule::set_view(const draw::View &main_view, int2 main_view_extent)
{
  GBuffer &gbuf = inst_.gbuffer;

  Vector<PlanarProbe *, PLANAR_PROBE_MAX> visible_probes;
  const bool cull = planar_probe_frustum_enabled();
  const auto frustum_planes = main_view.frustum_planes_get();
  int probe_index = 0;
  for (PlanarProbe &probe : inst_.light_probes.planar_map_.values()) {
    /* Preserve the original probe limit and selection order. */
    if (probe_index++ == PLANAR_PROBE_MAX) {
      break;
    }
    /* The viewport overlay applies a depth bias to its plane. */
    if (!cull || (inst_.draw_overlays && probe.viewport_display) ||
        !planar_influence_outside_frustum(probe, frustum_planes))
    {
      visible_probes.append(&probe);
    }
  }
  const int num_probes = int(visible_probes.size());

  /* TODO resolution percentage. */
  int2 extent = main_view_extent;
  int layer_count = cull ? num_probes : int(inst_.light_probes.planar_map_.size());

  const gpu::TextureFormat depth_format = gpu::TextureFormat::SFLOAT_32_DEPTH;

  if (num_probes == 0) {
    /* Create valid dummy texture. */
    extent = int2(1);
    layer_count = 1;
  }
  else {
    inst_.render_buffers.acquire(extent, depth_format);
  }

  eGPUTextureUsage usage = GPU_TEXTURE_USAGE_ATTACHMENT | GPU_TEXTURE_USAGE_SHADER_READ;
  radiance_tx_.ensure_2d_array(gpu::TextureFormat::UFLOAT_11_11_10, extent, layer_count, usage);
  depth_tx_.ensure_2d_array(depth_format, extent, layer_count, usage);
  depth_tx_.ensure_layer_views();

  do_display_draw_ = inst_.draw_overlays && num_probes > 0;

  int resource_index = 0;
  int display_index = 0;
  for (PlanarProbe *visible_probe : visible_probes) {
    PlanarProbe &probe = *visible_probe;
    PlanarResources &res = resources_[resource_index];

    probe.set_view(main_view, resource_index);
    probe_planar_buf_[resource_index] = probe;

    res.view.sync(probe.viewmat, probe.winmat);

    world_clip_buf_.plane = probe.reflection_clip_plane_get();
    world_clip_buf_.push_update();

    RenderBuffers &rbufs = inst_.render_buffers;
    const bool with_raycast = inst_.pipelines.has_raycast;

    res.prepass_fb.ensure(
        GPU_ATTACHMENT_TEXTURE_LAYER(depth_tx_, resource_index),
        with_raycast ? GPU_ATTACHMENT_TEXTURE(rbufs.prepass_normal_tx) : GPU_ATTACHMENT_NONE,
        with_raycast ? GPU_ATTACHMENT_TEXTURE(rbufs.object_id_tx) : GPU_ATTACHMENT_NONE,
        GPU_ATTACHMENT_NONE /* motion vectors */);

    if (with_raycast) {
      rbufs.object_id_tx.clear(uint4(0));
      rbufs.prepass_normal_tx.clear(float4(0.0f));
    }

    gbuf.acquire(extent,
                 inst_.pipelines.deferred.header_layer_count(),
                 inst_.pipelines.deferred.closure_layer_count(),
                 inst_.pipelines.deferred.normal_layer_count());

    res.combined_fb.ensure(GPU_ATTACHMENT_TEXTURE_LAYER(depth_tx_, resource_index),
                           GPU_ATTACHMENT_TEXTURE_LAYER(radiance_tx_, resource_index));

    res.gbuffer_fb.ensure(GPU_ATTACHMENT_TEXTURE_LAYER(depth_tx_, resource_index),
                          GPU_ATTACHMENT_TEXTURE_LAYER(radiance_tx_, resource_index),
                          GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.header_tx.layer_view(0), 0),
                          GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.normal_tx.layer_view(0), 0),
                          GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.closure_tx.layer_view(0), 0),
                          GPU_ATTACHMENT_TEXTURE_LAYER(gbuf.closure_tx.layer_view(1), 0));

    inst_.pipelines.planar.render(res.view,
                                  depth_tx_.layer_view(resource_index),
                                  res.prepass_fb,
                                  res.gbuffer_fb,
                                  res.combined_fb,
                                  extent);

    if (do_display_draw_ && probe.viewport_display) {
      display_data_buf_.get_or_resize(display_index++) = {probe.plane_to_world, resource_index};
    }

    resource_index++;
  }

  gbuf.release();

  if (resource_index < PLANAR_PROBE_MAX) {
    /* Tag the end of the array. */
    probe_planar_buf_[resource_index].layer_id = -1;
  }
  probe_planar_buf_.push_update();

  do_display_draw_ = display_index > 0;
  if (do_display_draw_) {
    display_data_buf_.resize(display_index);
    display_data_buf_.push_update();
  }
}

void PlanarProbeModule::viewport_draw(View &view, gpu::FrameBuffer *view_fb)
{
  if (!do_display_draw_) {
    return;
  }

  viewport_display_ps_.init();
  viewport_display_ps_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH |
                                 DRW_STATE_CLIP_CONTROL_UNIT_RANGE | inst_.film.depth.test_state |
                                 DRW_STATE_CULL_BACK);
  viewport_display_ps_.framebuffer_set(&view_fb);
  viewport_display_ps_.shader_set(inst_.shaders.static_shader_get(DISPLAY_PROBE_PLANAR));
  SphereProbeData &world_data = *static_cast<SphereProbeData *>(&inst_.light_probes.world_sphere_);
  viewport_display_ps_.push_constant("world_coord_packed",
                                     reinterpret_cast<int4 *>(&world_data.atlas_coord));
  viewport_display_ps_.bind_resources(*this);
  viewport_display_ps_.bind_resources(inst_.sphere_probes);
  viewport_display_ps_.bind_ssbo("display_data_buf", display_data_buf_);
  viewport_display_ps_.draw_procedural(GPU_PRIM_TRIS, 1, display_data_buf_.size() * 6);

  inst_.manager->submit(viewport_display_ps_, view);
}

/** \} */

}  // namespace blender::eevee
