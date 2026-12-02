"""Measure compressed Blend, interchange round trips and texture residency."""

from contextlib import contextmanager, nullcontext
import os
from pathlib import Path
from tempfile import TemporaryDirectory
import time

import bpy

from cases.base import SkipCase, background_gpu_available, require_finished, viewport_context
from cases.interchange import (
    blend_manifest, decoded_pixels, manifest, stage_interchange, validate_manifest, validate_roundtrip,
)
from harness.config import SCALES


def operator_or_none(module, name):
    operator = getattr(module, name)
    try:
        operator.get_rna_type()
    except (KeyError, RuntimeError):
        return None
    return operator


def supported_kwargs(operator, kwargs):
    properties = operator.get_rna_type().properties
    return {key: value for key, value in kwargs.items() if key in properties}


def invoke(measurement, phase, operator, **kwargs):
    require_finished(measurement.call(phase, operator, **supported_kwargs(operator, kwargs)))


def load_images(paths, images):
    for path in paths:
        image = bpy.data.images.load(str(path), check_existing=False)
        images.append(image)
        if not len(image.pixels):
            raise RuntimeError(f"Image decoding failed: {path}")
        _ = image.pixels[0]


def bind_images(images):
    from gpu import texture

    return [texture.from_image(image) for image in images]


@contextmanager
def operator_context():
    context = None if bpy.app.background else viewport_context()
    if context:
        with bpy.context.temp_override(**context):
            yield
    else:
        yield


def interchange_roundtrip(measurement, kind, path, exporter, importer, options):
    pools = (bpy.data.objects, bpy.data.meshes, bpy.data.materials, bpy.data.images, bpy.data.collections)
    original = set().union(*pools)
    try:
        staged = stage_interchange()
        expected = manifest(staged, interchange=True, check_normals=True)
        invoke(measurement, f"{kind}_export", exporter, filepath=str(path), **options)
        size = path.stat().st_size
        bpy.data.batch_remove(staged)
        before_import = set(bpy.data.objects)
        invoke(measurement, f"{kind}_import", importer, filepath=str(path),
               use_custom_normals=True, use_image_search=False)
        bpy.context.view_layer.update()
        actual = manifest(set(bpy.data.objects) - before_import, interchange=True, check_normals=True)
        validate_roundtrip(kind.upper(), expected, actual)
        return actual, size
    finally:
        bpy.data.batch_remove(set().union(*pools) - original)


def run(spec, measurement):
    scene_path = Path(spec.scene_file)
    paths = [
        scene_path.parent / "textures" / f"vrchat_{index:02d}.png"
        for index in range(SCALES[spec.scale].textures)
    ]
    if not all(path.is_file() for path in paths):
        raise RuntimeError("No procedural textures found. Regenerate the scene fixtures.")
    fbx_export = operator_or_none(bpy.ops.export_scene, "fbx")
    fbx_import = operator_or_none(bpy.ops.wm, "fbx_import") or operator_or_none(bpy.ops.import_scene, "fbx")
    gltf_export = operator_or_none(bpy.ops.export_scene, "gltf")
    gltf_import = operator_or_none(bpy.ops.import_scene, "gltf")
    if not all((fbx_export, fbx_import, gltf_export, gltf_import)):
        raise SkipCase("Both FBX and glTF import and export operators are required")
    for key, operator in (("fbx_import", fbx_import), ("fbx_export", fbx_export),
                          ("gltf_export", gltf_export), ("gltf_import", gltf_import)):
        measurement.metadata[key + "_operator"] = operator.idname_py()
    gpu_bind = background_gpu_available()
    measurement.metadata["gpu_texture_bind"] = gpu_bind
    bpy.context.preferences.filepaths.save_version = 0
    bpy.context.view_layer.update()
    expected_blend = blend_manifest(bpy.context.scene)
    measurement.validation["blend"] = expected_blend
    measurement.metadata["output_sizes_bytes"] = sizes = {}
    measurement.warmed()

    for index in range(spec.repeats):
        if spec.keep_artifacts:
            work = measurement.output / f"interchange_{index:02d}"
            work.mkdir()
            workspace = nullcontext(work)
        else:
            workspace = TemporaryDirectory(prefix="interchange-", dir=os.environ["TEMP"])
        with workspace as directory:
            folder = Path(directory)
            saved = folder / "compressed.blend"
            invoke(measurement, "compressed_save", bpy.ops.wm.save_as_mainfile,
                   filepath=str(saved), compress=True, relative_remap=True, copy=True)
            sizes[f"{index}/blend"] = saved.stat().st_size
            invoke(measurement, "compressed_reload", bpy.ops.wm.open_mainfile, filepath=str(saved), load_ui=False)
            bpy.context.view_layer.update()
            validate_manifest("Blend reload", expected_blend, blend_manifest(bpy.context.scene))
            # The temporary Blend remaps image paths through parent directories.
            # Normalize them before the FBX exporter opens the PNGs for embedding.
            for image in bpy.data.images:
                if image.source == "FILE" and image.filepath:
                    image.filepath_raw = os.path.normpath(
                        bpy.path.abspath(image.filepath, library=image.library)
                    )
            if not spec.keep_artifacts:
                saved.unlink()

            formats = (
                ("fbx", "fbx", fbx_export, fbx_import, {
                    "use_selection": True, "axis_forward": "-Z", "axis_up": "Y",
                    "apply_unit_scale": True, "use_space_transform": True,
                    "bake_anim": False, "object_types": {"MESH", "EMPTY"},
                    "use_mesh_modifiers": True, "path_mode": "COPY", "embed_textures": True,
                }),
                ("gltf", "glb", gltf_export, gltf_import, {
                    "use_selection": True, "export_format": "GLB", "export_apply": True,
                    "export_animations": False,
                }),
            )
            with operator_context():
                for kind, extension, exporter, importer, options in formats:
                    path = folder / f"unity.{extension}"
                    actual, sizes[f"{index}/{kind}"] = interchange_roundtrip(
                        measurement, kind, path, exporter, importer, options,
                    )
                    previous = measurement.validation.setdefault(kind, actual)
                    validate_manifest(kind, previous, actual)
                    if not spec.keep_artifacts:
                        path.unlink()

        images, textures = [], []
        try:
            measurement.call("texture_load", load_images, paths, images)
            if gpu_bind:
                textures = measurement.call("texture_bind", bind_images, images)
                measurement.call("texture_resident_sampling", time.sleep, .35)
                measurement.checkpoint("textures_resident")
            decoded = {path.name: decoded_pixels(image) for path, image in zip(paths, images)}
            validate_manifest("Decoded textures", measurement.validation.setdefault("textures", decoded), decoded)
        finally:
            textures.clear()
            for image in images:
                bpy.data.images.remove(image)
        measurement.cleaned()
        if index + 1 < spec.repeats:
            require_finished(bpy.ops.wm.open_mainfile(filepath=str(scene_path), load_ui=False))
    return measurement.summary("compressed_save")
