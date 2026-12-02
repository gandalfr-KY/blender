"""Semantic manifests for Blend reloads and interchange round trips."""

from array import array
from collections import Counter
import hashlib
from pathlib import Path
import re
import sys

import bpy

from cases.base import digest
from harness.equivalence import Tolerances, compare_numeric


SUFFIX = re.compile(r"\.\d{3,}$")


def vector(values, digits=5):
    # Canonical integers avoid signed zero and float JSON formatting differences.
    return tuple(round(value * 10 ** digits) for value in values)


def material_name(material, interchange):
    if material is None:
        return ""
    return SUFFIX.sub("", material.name) if interchange else material.name


def decoded_pixels(image):
    pixels = array("f", [0.0]) * len(image.pixels)
    if not pixels:
        raise RuntimeError(f"Image decoding failed: {image.name}")
    image.pixels.foreach_get(pixels)
    if sys.byteorder != "little":
        pixels.byteswap()
    return {"size": tuple(image.size), "decoded_pixels_sha256": hashlib.sha256(pixels).hexdigest()}


def material_images(material, interchange, pixel_cache):
    if not material or not material.node_tree:
        return []
    images = {node.image for node in material.node_tree.nodes
              if node.type == "TEX_IMAGE" and node.image is not None}
    if not interchange:
        return sorted(image.name for image in images)
    entries = []
    for image in images:
        if image not in pixel_cache:
            pixel_cache[image] = decoded_pixels(image)
        name = Path(SUFFIX.sub("", image.name)).stem
        entries.append({"name": name, **pixel_cache[image]})
    return sorted(entries, key=lambda item: (item["name"], item["size"], item["decoded_pixels_sha256"]))


def mesh_manifest(obj, interchange, check_normals, pixel_cache):
    mesh = obj.data
    mesh.calc_loop_triangles()
    positions = [vector(vertex.co) for vertex in mesh.vertices]
    uv = mesh.uv_layers.active
    uv = uv.data if uv else None
    normals = mesh.corner_normals
    material_slots = [slot.material for slot in obj.material_slots]
    normal_rows, uv_rows, assigned, faces = [], [], [], []
    raw_normals = {}
    edges = set()
    for triangle in mesh.loop_triangles:
        coords = [positions[index] for index in triangle.vertices]
        key = tuple(sorted(coords))
        faces.append(key)
        for i in range(3):
            edges.add(tuple(sorted((coords[i - 1], coords[i]))))
        corners = sorted((co, tuple(normals[loop].vector)) for co, loop in zip(coords, triangle.loops))
        normal_rows.append(tuple((co, vector(normal, 3)) for co, normal in corners))
        if check_normals:
            raw_normals[key] = [normal for _, normal in corners]
        if uv is not None:
            uv_rows.append(tuple(sorted((co, vector(uv[loop].uv, 4))
                                        for co, loop in zip(coords, triangle.loops))))
        index = triangle.material_index
        slot = material_slots[index] if index < len(material_slots) else None
        assigned.append((key, material_name(slot, interchange)))
    materials = {
        material_name(mat, interchange): material_images(mat, interchange, pixel_cache)
        for mat in material_slots
    }
    result = {
        "vertices": len(set(positions)) if interchange else len(mesh.vertices),
        "edges": len(edges) if interchange else len(mesh.edges),
        "faces": len(faces) if interchange else len(mesh.polygons),
        "positions_sha256": digest(sorted(set(positions) if interchange else positions)),
        "triangles_sha256": digest(sorted(faces)),
        "corner_normals_sha256": digest(sorted(normal_rows)),
        "uv_sha256": digest(sorted(uv_rows)) if uv is not None else None,
        "materials_and_images": materials,
        "material_assignments": dict(Counter(material for _, material in assigned)),
        "assignments_sha256": digest(sorted(assigned)),
    }
    if check_normals:
        result["_normals"] = raw_normals
    return result


def manifest(objects, interchange=False, check_normals=False):
    entries = {}
    pixel_cache = {}
    for obj in objects:
        item = {
            "type": obj.type,
            "parent": obj.parent.name if obj.parent else None,
            "world_transform": [tuple(row) for row in obj.matrix_world],
        }
        if obj.type == "MESH":
            item["mesh"] = mesh_manifest(obj, interchange, check_normals, pixel_cache)
        if obj.instance_collection is not None:
            item["instance_collection"] = obj.instance_collection.name
        entries[obj.name] = item
    if not any(item["type"] == "MESH" for item in entries.values()):
        raise RuntimeError("Semantic manifest contains no meshes")
    return {"object_count": len(entries), "objects": entries}


def blend_manifest(scene):
    objects = set(scene.objects)
    for obj in scene.objects:
        if obj.instance_collection:
            objects.update(obj.instance_collection.all_objects)
    return manifest(objects)


def validate_manifest(label, before, after):
    differences = compare_numeric(before, after, Tolerances(numeric_abs=2e-5))
    if differences:
        raise RuntimeError(f"{label} semantic mismatch at {', '.join(differences[:12])}")


def validate_roundtrip(label, before, after):
    # glTF's triangles and FBX's packed normal encoding can slightly perturb normals.
    # Pair corresponding triangle corners by position before applying an absolute tolerance.
    for name, item in before["objects"].items():
        if "mesh" not in item:
            continue
        expected = item["mesh"]
        actual = after["objects"].get(name, {}).get("mesh")
        if actual is None:
            raise RuntimeError(f"{label} lost mesh {name}")
        a, b = expected.pop("_normals"), actual.pop("_normals")
        if a.keys() != b.keys() or any(
            abs(x - y) > .002 for key in a for left, right in zip(a[key], b[key])
            for x, y in zip(left, right)
        ):
            raise RuntimeError(f"{label} changed corner normals for {name}")
        expected["corner_normals_sha256"] = actual["corner_normals_sha256"]
    validate_manifest(label, before, after)


def stage_interchange():
    """Realize the fixture's evaluated meshes and collection instances for both exporters."""
    depsgraph = bpy.context.evaluated_depsgraph_get()
    scene = bpy.context.scene
    records = {}
    for instance in depsgraph.object_instances:
        obj = instance.object
        if obj.type not in {"MESH", "EMPTY"}:
            continue
        original = obj.original
        if instance.is_instance:
            parent = instance.parent.original.name
            key = (parent, original.name, tuple(instance.persistent_id))
            parent_key = (parent, "", ())
        else:
            key = (original.name, "", ())
            parent_key = (original.parent.name, "", ()) if original.parent else None
        # The iterator owns obj and can invalidate it on the next step.
        matrix = instance.matrix_world.copy()
        mesh = None
        if obj.type == "MESH":
            mesh = bpy.data.meshes.new_from_object(obj, preserve_all_data_layers=True, depsgraph=depsgraph)
            # Linked fixture meshes may override mesh materials per object.
            for i, slot in enumerate(obj.material_slots):
                mesh.materials[i] = slot.material
        records[key] = (mesh, matrix, parent_key)

    staged, matrices = {}, {}
    for index, key in enumerate(sorted(records)):
        mesh, matrix, parent_key = records[key]
        copy = bpy.data.objects.new(f"BenchmarkInterchange_{index:06d}", mesh)
        staged[key] = copy
        matrices[key] = matrix
    for key, copy in staged.items():
        scene.collection.objects.link(copy)
        copy.parent = staged.get(records[key][2])
    # Derive local transforms from the original instance matrices.
    for key, copy in staged.items():
        parent_key = records[key][2]
        copy.matrix_basis = matrices[parent_key].inverted() @ matrices[key] if copy.parent else matrices[key]
    bpy.context.view_layer.update()
    bpy.ops.object.select_all(action="DESELECT")
    for copy in staged.values():
        copy.select_set(True)
    return list(staged.values())

