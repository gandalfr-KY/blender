"""Deterministic scene construction helpers. This module runs inside Blender."""

from pathlib import Path
import random

import bpy
from mathutils import Vector

from harness.equivalence import encode_png


TARGET = "BenchmarkTarget"
EDIT_TARGET = "BenchmarkEditGrid"


def seeded_rng(seed):
    return random.Random(f"vrchat-benchmark-v1/{seed}")


def make_textures(out_dir, count, size):
    texture_dir = Path(out_dir) / "textures"
    texture_dir.mkdir(parents=True, exist_ok=True)
    palette = [(154, 99, 66), (83, 111, 125), (189, 176, 148), (62, 115, 101)]
    textures = []
    for index in range(count):
        rng = seeded_rng(index)
        color = palette[index % len(palette)]
        grain = (
            max(0, min(255, channel + ((x // 8 + y // 8) % 2) * 18 + rng.randrange(-12, 13)))
            for y in range(size)
            for x in range(size)
            for channel in color
        )
        path = texture_dir / f"vrchat_{index:02d}.png"
        path.write_bytes(encode_png(size, size, 3, bytes(grain)))
        textures.append((path, color))
    return textures


def make_materials(textures):
    materials = []
    for index, (path, color) in enumerate(textures):
        image = bpy.data.images.load(str(path), check_existing=True)
        material = bpy.data.materials.new(f"Surface_{index:02d}")
        material.use_nodes = True
        material.diffuse_color = (*(value / 255 for value in color), 1)
        nodes = material.node_tree.nodes
        shader = nodes.get("Principled BSDF")
        shader.inputs["Roughness"].default_value = 0.38 + 0.1 * (index % 5)
        texture = nodes.new("ShaderNodeTexImage")
        texture.image = image
        material.node_tree.links.new(texture.outputs["Color"], shader.inputs["Base Color"])
        materials.append(material)
    return materials


def collection(name, parent=None):
    result = bpy.data.collections.new(name)
    if parent is not None:
        parent.children.link(result)
    return result


def box(name, location, dimensions, material, parent):
    x, y, z = (side / 2 for side in dimensions)
    vertices = [
        (-x, -y, -z), (x, -y, -z), (x, y, -z), (-x, y, -z),
        (-x, -y, z), (x, -y, z), (x, y, z), (-x, y, z),
    ]
    faces = [(3, 2, 1, 0), (0, 1, 5, 4), (1, 2, 6, 5), (2, 3, 7, 6), (3, 0, 4, 7), (4, 5, 6, 7)]
    mesh = bpy.data.meshes.new(name)
    mesh.from_pydata(vertices, [], faces)
    mesh.update()
    mesh.materials.append(material)
    uv = mesh.uv_layers.new(name="UVMap")
    for face in mesh.polygons:
        u, v = (face.index % 3) / 3, (face.index // 3) / 2
        corners = [(u + .02, v + .02), (u + .31, v + .02), (u + .31, v + .48), (u + .02, v + .48)]
        for loop_index, corner in zip(face.loop_indices, corners):
            uv.data[loop_index].uv = corner
    for edge in mesh.edges:
        edge.use_seam = True
    obj = bpy.data.objects.new(name, mesh)
    obj.location = location
    parent.objects.link(obj)
    return obj


def edit_grid(scene, divisions):
    # Keep this independent mesh outside the scene graph until the EditMesh case links it.
    stride = divisions + 1
    vertices = [(x * .04, y * .04, 0) for y in range(stride) for x in range(stride)]
    faces = [(i, i + 1, i + stride + 1, i + stride)
             for y in range(divisions) for x in range(divisions) for i in (y * stride + x,)]
    mesh = bpy.data.meshes.new(EDIT_TARGET)
    mesh.from_pydata(vertices, [], faces)
    mesh.update()
    mesh.use_fake_user = True
    scene["benchmark_edit_grid"] = divisions


def linked_duplicate(source, name, location, parent):
    duplicate = source.copy()
    duplicate.name = name
    duplicate.location = location
    parent.objects.link(duplicate)
    return duplicate


def collection_instance(source, name, location, parent):
    instance = bpy.data.objects.new(name, None)
    instance.instance_type = "COLLECTION"
    instance.instance_collection = source
    instance.location = location
    parent.objects.link(instance)
    return instance


def camera_rig(views, parent):
    for index, (name, eye, interest) in enumerate(views):
        data = bpy.data.cameras.new(name)
        data.lens = 35
        camera = bpy.data.objects.new(name, data)
        parent.objects.link(camera)
        camera.location = eye
        camera.rotation_euler = (Vector(interest) - Vector(eye)).to_track_quat("-Z", "Y").to_euler()
        camera["benchmark_view_index"] = index
        if index == 0:
            bpy.context.scene.camera = camera


def area_light(name, location, interest, power, size, parent):
    data = bpy.data.lights.new(name, "AREA")
    data.energy = power
    data.shape = "DISK"
    data.size = size
    light = bpy.data.objects.new(name, data)
    parent.objects.link(light)
    light.location = location
    light.rotation_euler = (Vector(interest) - Vector(location)).to_track_quat("-Z", "Y").to_euler()
