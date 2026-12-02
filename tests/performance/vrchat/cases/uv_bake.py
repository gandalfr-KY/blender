"""Compare isolated UV islands and small Cycles bake targets."""

import os

import bpy

from cases.base import activate, mesh_signature, require_finished, setup_cycles, target


def bake(scene, obj, measurement, name, bake_type, passes):
    material = obj.active_material
    nodes = material.node_tree.nodes
    image = bpy.data.images.new(f"Bake {name}", width=128, height=128, alpha=False)
    node = nodes.new("ShaderNodeTexImage")
    node.image = image
    nodes.active = node
    try:
        with measurement.phase(f"bake_{bake_type.lower()}"):
            require_finished(bpy.ops.object.bake(
                type=bake_type, pass_filter=passes, margin=4, margin_type="EXTEND",
            ))
            image.filepath_raw = str(measurement.image(name))
            image.file_format = "PNG"
            image.save()
    finally:
        nodes.remove(node)
        bpy.data.images.remove(image)


def run(spec, measurement):
    scene = bpy.context.scene
    setup_cycles(scene, spec.cycles_device)
    measurement.metadata["effective_cycles_device"] = scene.cycles.device
    obj = target(single_user=True)
    activate(obj)
    scene.tool_settings.use_uv_select_sync = True
    mesh_signature_before = mesh_signature(obj.data, coordinates=True)
    measurement.validation["before"] = mesh_signature_before

    bpy.context.view_layer.update()
    measurement.warmed()
    for index in range(spec.repeats):
        for method in ("CONFORMAL", "ANGLE_BASED"):
            require_finished(bpy.ops.object.mode_set(mode="EDIT"))
            require_finished(bpy.ops.mesh.select_all(action="SELECT"))
            require_finished(measurement.call(f"unwrap_{method.lower()}", bpy.ops.uv.unwrap, method=method))
            require_finished(bpy.ops.object.mode_set(mode="OBJECT"))
            unwrapped = [loop.uv.copy() for loop in obj.data.uv_layers.active.data]
            measurement.validation[f"{index}_{method}_unwrap"] = mesh_signature(obj.data, coordinates=True)
            # Stack the equal-sized top and bottom islands before testing each packing policy.
            bottom, top = obj.data.polygons[0], obj.data.polygons[-1]
            for source, destination in zip(bottom.loop_indices, top.loop_indices):
                unwrapped[destination] = unwrapped[source].copy()
            for merge_overlap in (True, False):
                for loop, coordinate in zip(obj.data.uv_layers.active.data, unwrapped):
                    loop.uv = coordinate
                require_finished(bpy.ops.object.mode_set(mode="EDIT"))
                name = f"pack_merge_{str(merge_overlap).lower()}"
                require_finished(measurement.call(
                    name, bpy.ops.uv.pack_islands, merge_overlap=merge_overlap, margin=.03,
                ))
                require_finished(bpy.ops.object.mode_set(mode="OBJECT"))
                measurement.validation[f"{index}_{method}_{name}"] = mesh_signature(obj.data, coordinates=True)

    # Bake into the unmodified low-poly target with its final packed UVs.
    for modifier in obj.modifiers:
        modifier.show_render = False
    obj.active_material = obj.active_material.copy()
    if os.name == "nt" and bpy.app.version[:2] == (4, 3) and spec.cycles_device == "cpu":
        # The Windows 4.3 CPU bake can crash in tbbmalloc with multiple workers.
        scene.render.threads_mode = "FIXED"
        scene.render.threads = 1
    measurement.validation["bake_threads_mode"] = scene.render.threads_mode
    for index in range(spec.repeats):
        bake(scene, obj, measurement, f"ao_{index:02d}", "AO", set())
        bake(scene, obj, measurement, f"lightmap_{index:02d}", "DIFFUSE", {"DIRECT", "INDIRECT", "COLOR"})
        measurement.cleaned()
    return measurement.summary("unwrap_conformal")
