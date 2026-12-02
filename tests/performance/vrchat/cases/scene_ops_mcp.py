"""Measure fixed-size object and RNA operations in scenes of varying size."""

import bpy

from cases.base import object_signature, require_finished, target
from harness.monitor import current_memory


def run(spec, measurement):
    scene = bpy.context.scene
    layer = bpy.context.view_layer
    obj = target()
    sandbox = bpy.data.collections.new("Benchmark changes")
    scene.collection.children.link(sandbox)
    parent = bpy.data.objects.new("Benchmark parent", None)
    sandbox.objects.link(parent)
    parent.location.x = .125
    prefs = bpy.context.preferences.edit
    prefs.use_global_undo = True
    prefs.undo_steps = 32
    require_finished(bpy.ops.ed.undo_push(message="Benchmark initial state"))

    def transform():
        obj.location.x += .001
        layer.update()

    def change_parent():
        obj.parent = parent
        layer.update()
        obj.parent = None
        layer.update()

    def duplicate():
        copy = obj.copy()
        sandbox.objects.link(copy)
        return copy

    def lookup():
        for _ in range(256):
            if bpy.data.objects.get(obj.name) != obj or sandbox.objects.get(parent.name) != parent:
                raise RuntimeError("RNA lookup returned unexpected data")

    measurement.validation["scene_object_count"] = len(scene.objects)
    bpy.context.view_layer.update()
    measurement.warmed()
    for _ in range(spec.repeats):
        measurement.call("transform_update", transform)
        measurement.call("parenting", change_parent)
        copy = measurement.call("duplicate_and_link", duplicate)
        measurement.call("collection_unlink", sandbox.objects.unlink, copy)
        bpy.data.objects.remove(copy)
        measurement.call("rna_lookup_256", lookup)
        measurement.cleaned()

    measurement.phases["undo_push_memory"] = {"before": current_memory()}
    for _ in range(spec.repeats):
        transform()
        require_finished(measurement.call("undo_push", bpy.ops.ed.undo_push, message="Benchmark transform"))
    measurement.phases["undo_push_memory"]["after"] = current_memory()
    measurement.validation["final_target"] = object_signature(obj)
    return measurement.summary("transform_update")
