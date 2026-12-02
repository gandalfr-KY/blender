"""Edit a fixed mesh and verify real EditMesh undo/redo restores each state."""

import bmesh
import bpy

from cases.base import activate, digest, mesh_signature, require_finished
from harness.config import SCALES
from scenes.common import EDIT_TARGET


def target():
    return bpy.data.objects[EDIT_TARGET]


def edit_signature():
    mesh = bmesh.from_edit_mesh(target().data)
    mesh.verts.index_update()
    return {
        "vertices": len(mesh.verts),
        "edges": len(mesh.edges),
        "faces": len(mesh.faces),
        "coordinates_sha256": digest([tuple(vert.co) for vert in mesh.verts]),
        "topology_sha256": digest((
            [tuple(v.index for v in edge.verts) for edge in mesh.edges],
            [tuple(v.index for v in face.verts) for face in mesh.faces],
        )),
    }


def move_vertex(vertex):
    vertex.co.x += .002


def extrude_face(mesh, face):
    result = bmesh.ops.extrude_discrete_faces(mesh, faces=[face])
    for vertex in result["faces"][0].verts:
        vertex.co.z += .003
    return list(result["faces"][0].verts)


def merge_subset(mesh, vertices):
    duplicate = mesh.verts.new(vertices[0].co)
    bmesh.ops.remove_doubles(mesh, verts=[*vertices, duplicate], dist=.00001)


def run(spec, measurement):
    scene = bpy.context.scene
    divisions = SCALES[spec.scale].edit_grid
    if scene.get("benchmark_edit_grid") != divisions:
        raise RuntimeError("Missing scaled EditMesh fixture. Regenerate the selected scene.")
    pristine_mesh = bpy.data.meshes[EDIT_TARGET]
    obj = bpy.data.objects.new(EDIT_TARGET, pristine_mesh.copy())
    scene.collection.objects.link(obj)
    modifier = obj.modifiers.new("EditMesh subdivision", "SUBSURF")
    modifier.levels = 1
    measurement.validation["initial_mesh"] = {
        "vertices": len(obj.data.vertices), "faces": len(obj.data.polygons),
        "edited_vertex_index": 0, "extruded_face_index": 0,
    }
    activate(obj)
    prefs = bpy.context.preferences.edit
    prefs.use_global_undo = True
    prefs.undo_steps = 32
    require_finished(bpy.ops.ed.undo_push(message="Initial object state"))
    require_finished(bpy.ops.object.mode_set(mode="EDIT"))
    require_finished(bpy.ops.ed.undo_push(message="Initial edit state"))
    measurement.warmed()
    for index in range(spec.repeats):
        before = edit_signature()
        mesh = bmesh.from_edit_mesh(target().data)
        mesh.verts.ensure_lookup_table()
        mesh.faces.ensure_lookup_table()
        measurement.call("vertex_move", move_vertex, mesh.verts[0])
        vertices = measurement.call("extrude_face", extrude_face, mesh, mesh.faces[0])
        measurement.call("remove_doubles", merge_subset, mesh, vertices)
        measurement.call("update_edit_mesh", bmesh.update_edit_mesh, target().data)
        edited = edit_signature()
        require_finished(bpy.ops.ed.undo_push(message="Edited mesh"))
        require_finished(measurement.call("undo", bpy.ops.ed.undo))
        if edit_signature() != before:
            raise RuntimeError(f"Undo did not restore the initial mesh at iteration {index}")
        require_finished(measurement.call("redo", bpy.ops.ed.redo))
        if edit_signature() != edited:
            raise RuntimeError(f"Redo did not restore the edited mesh at iteration {index}")

        with measurement.phase("modifier_evaluation"):
            require_finished(bpy.ops.object.mode_set(mode="OBJECT"))
            depsgraph = bpy.context.evaluated_depsgraph_get()
            evaluated = target().evaluated_get(depsgraph)
            evaluated_mesh = evaluated.to_mesh()
        try:
            measurement.validation[f"evaluated_iteration_{index}"] = mesh_signature(evaluated_mesh)
        finally:
            evaluated.to_mesh_clear()
        measurement.validation[f"edit_iteration_{index}"] = edited
        del before, edited, vertices, mesh
        measurement.cleaned()
        if index + 1 < spec.repeats:
            obj = target()
            edited_mesh = obj.data
            obj.data = pristine_mesh.copy()
            if not edited_mesh.users:
                bpy.data.meshes.remove(edited_mesh)
            require_finished(bpy.ops.object.mode_set(mode="EDIT"))
            require_finished(bpy.ops.ed.undo_push(message="Next edit baseline"))
    measurement.validation["final"] = mesh_signature(target().data)
    return measurement.summary("modifier_evaluation")
