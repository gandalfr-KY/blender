"""Measure first visits, revisits and a controlled local edit."""

from functools import partial

import bpy

from cases.base import SkipCase, choose_engine, object_signature, require_finished, setup_cycles, target


def camera_render(scene, camera, path):
    scene.camera = camera
    scene.render.filepath = str(path)
    require_finished(bpy.ops.render.render(write_still=True))


def offscreen_capture(allocate, reused, scene, camera, path):
    import numpy as np

    context = bpy.context
    region, space = context.region, context.space_data
    scene.camera = camera
    space.camera = camera
    region_view = space.region_3d
    region_view.update()
    offscreen = reused if reused is not None else allocate()
    width, height = offscreen.width, offscreen.height
    try:
        offscreen.draw_view3d(
            scene, context.view_layer, space, region,
            region_view.view_matrix, region_view.window_matrix, do_color_management=True,
        )
        buffer = offscreen.texture_color.read()
    finally:
        if reused is None:
            offscreen.free()
    buffer.dimensions = width * height * 4
    pixels = np.asarray(buffer, dtype=np.float32) / 255.0
    image = bpy.data.images.new("Benchmark look", width, height, alpha=True)
    try:
        image.pixels.foreach_set(pixels.ravel())
        image.filepath_raw = str(path)
        image.file_format = "PNG"
        image.save()
    finally:
        bpy.data.images.remove(image)


def render_views(scene, spec, measurement, capture):
    views = sorted(
        (obj for obj in scene.objects if "benchmark_view_index" in obj),
        key=lambda obj: obj["benchmark_view_index"],
    )
    obj = target(single_user=True)
    bpy.context.view_layer.update()
    measurement.validation["before_edit"] = object_signature(obj)
    measurement.validation["viewpoints"] = [camera.name for camera in views]
    timings = []
    measurement.metadata["view_timings"] = timings

    def visit(phase, repetition, index, key):
        measurement.call(phase, capture, scene, views[index], measurement.image(key))
        timings.append({"phase": phase, "repetition": repetition, "view": index,
                        "ms": measurement.phases[phase]["ms"][-1]})

    for index in range(len(views)):
        visit("cold" if index == 0 else "first_visit", 0, index, f"first_{index:02d}")
    measurement.warmed()
    for repetition in range(spec.repeats):
        for index in range(len(views)):
            visit("warm", repetition, index, f"warm_{repetition:02d}_{index:02d}")
        measurement.cleaned()

    visit("warm_edit_control", spec.repeats, 0, "warm_edit_control")
    with measurement.phase("edit"):
        obj.data.vertices[0].co.z += .025
        obj.data.update()
        bpy.context.view_layer.update()
    visit("post_edit", spec.repeats, 0, "post_edit")
    measurement.metadata["post_edit_penalty_ms"] = (
        measurement.phases["post_edit"]["ms"][0] - measurement.phases["warm_edit_control"]["ms"][0]
    )
    measurement.validation["after_edit"] = object_signature(obj)
    return measurement.summary("cold", "warm")


def run(spec, measurement):
    scene = bpy.context.scene
    camera_path = spec.render_path == "camera_render"
    if not camera_path and bpy.app.background:
        raise SkipCase("GPUOffScreen.draw_view3d requires a GUI VIEW_3D context")
    choose_engine(scene, spec.engine)
    if spec.engine == "cycles":
        setup_cycles(scene, spec.cycles_device)
        measurement.metadata["effective_cycles_device"] = scene.cycles.device
    scene.render.image_settings.file_format = "PNG"
    scene.render.image_settings.color_mode = "RGBA"
    scene.render.image_settings.color_depth = "8"

    if camera_path:
        scene.render.use_persistent_data = True
        measurement.metadata["warm_definition"] = "same-process repeated camera render"
        return render_views(scene, spec, measurement, camera_render)

    from gpu.types import GPUOffScreen

    context = bpy.context
    space = context.space_data
    space.overlay.show_overlays = False
    measurement.validation["viewport_engine"] = spec.engine
    space.shading.type = "SOLID" if spec.engine == "workbench" else "RENDERED"
    space.shading.color_type = "MATERIAL"
    space.region_3d.view_perspective = "CAMERA"
    space.region_3d.view_camera_zoom = 0
    space.region_3d.view_camera_offset = (0, 0)
    width, height = context.region.width, context.region.height
    scale = min(1, scene.render.resolution_x / max(width, height))

    def allocate():
        return GPUOffScreen(max(1, int(width * scale)), max(1, int(height * scale)))

    if spec.render_path == "offscreen_look_per_capture":
        return render_views(scene, spec, measurement, partial(offscreen_capture, allocate, None))
    offscreen = allocate()
    try:
        return render_views(scene, spec, measurement, partial(offscreen_capture, allocate, offscreen))
    finally:
        offscreen.free()
