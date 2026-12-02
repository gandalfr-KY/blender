"""Blender-side execution and validation shared by the cases."""

from contextlib import contextmanager
from dataclasses import asdict
import hashlib
import json
import gc
import sys
import os
from pathlib import Path
import time
import traceback

import bpy

from harness.metrics import Metrics, write_json
from harness.monitor import current_memory
from scenes.common import TARGET


class SkipCase(RuntimeError):
    pass


class Measurement:
    def __init__(self, spec):
        self.spec = spec
        self.output = Path(spec.artifact_dir)
        self.phases = {}
        self.validation = {}
        self.images = {}
        self.metadata = {}
        self.memory = {}

    def checkpoint(self, name):
        self.memory.setdefault(name, []).append({"time_ns": time.time_ns(), **current_memory()})

    def warmed(self):
        if "warmed_pre_loop" not in self.memory:
            self.checkpoint("warmed_pre_loop")

    def cleaned(self):
        self.checkpoint("post_repetition_cleanup")

    @contextmanager
    def phase(self, name):
        if name not in self.phases:
            self.phases[name] = {"ms": [], "windows_ns": [], "first_memory_before": current_memory()}
        phase = self.phases[name]
        if os.getenv("VRCHAT_BENCH_TRACE") == "1":
            print(f"Phase: {name}", flush=True)
        wall_start = time.time_ns()
        started = time.perf_counter()
        yield
        phase["ms"].append((time.perf_counter() - started) * 1000)
        phase["windows_ns"].append((wall_start, time.time_ns()))
        phase["last_memory_after"] = current_memory()

    def call(self, name, callback, *args, **kwargs):
        with self.phase(name):
            return callback(*args, **kwargs)

    def image(self, key):
        path = self.output / f"{key}.png"
        self.images[key] = path.name
        return path

    def summary(self, cold_phase, warm_phase=None):
        cold = self.phases[cold_phase]["ms"]
        warm = self.phases[warm_phase]["ms"] if warm_phase else cold[1:]
        return asdict(Metrics.from_timings(cold[0], warm))


def require_finished(result):
    if "FINISHED" not in result:
        raise RuntimeError(f"Blender operator did not finish: {result}")
    return result


def choose_engine(scene, engine):
    candidates = {
        "workbench": ("BLENDER_WORKBENCH",),
        "eevee": ("BLENDER_EEVEE", "BLENDER_EEVEE_NEXT"),
        "cycles": ("CYCLES",),
    }
    for name in candidates[engine]:
        try:
            scene.render.engine = name
        except (TypeError, ValueError):
            continue
        return name
    raise SkipCase(f"Render engine unavailable: {engine}")


def setup_cycles(scene, device):
    choose_engine(scene, "cycles")
    scene.cycles.samples = 4
    scene.cycles.use_denoising = False
    scene.cycles.seed = 17
    if device == "cpu":
        scene.cycles.device = "CPU"
        return
    preferences = bpy.context.preferences.addons["cycles"].preferences
    try:
        preferences.compute_device_type = device.upper()
        preferences.refresh_devices()
    except (TypeError, ValueError, RuntimeError) as exc:
        raise SkipCase(f"Cycles {device} backend unavailable: {exc}") from exc
    for item in preferences.devices:
        item.use = item.type == device.upper()
    if not any(item.use for item in preferences.devices):
        raise SkipCase(f"No Cycles {device} device available")
    scene.cycles.device = "GPU"


def target(single_user=False):
    obj = bpy.data.objects[TARGET]
    if single_user and obj.data.users > 1:
        obj.data = obj.data.copy()
    return obj


def activate(obj):
    bpy.ops.object.select_all(action="DESELECT")
    obj.select_set(True)
    bpy.context.view_layer.objects.active = obj


def digest(data):
    return hashlib.sha256(json.dumps(data, separators=(",", ":")).encode()).hexdigest()


def mesh_signature(mesh, coordinates=False):
    verts = [tuple(v.co) for v in mesh.vertices]
    topology = ([tuple(edge.vertices) for edge in mesh.edges], [tuple(face.vertices) for face in mesh.polygons])
    result = {
        "vertices": len(verts),
        "edges": len(mesh.edges),
        "faces": len(mesh.polygons),
        "topology_sha256": digest(topology),
        "bounds": [(min(axis), max(axis)) for axis in zip(*verts)],
        "coordinate_checksum": [sum((i + 1) * value for i, value in enumerate(axis)) for axis in zip(*verts)],
    }
    if coordinates:
        result["coordinates"] = verts
    if mesh.uv_layers.active is not None:
        uv = [tuple(item.uv) for item in mesh.uv_layers.active.data]
        result["uv_checksum"] = [sum((i + 1) * value for i, value in enumerate(axis)) for axis in zip(*uv)]
        if coordinates:
            result["uv_coordinates"] = uv
    return result


def object_signature(obj):
    return {
        "matrix_world": [tuple(row) for row in obj.matrix_world],
        "mesh": mesh_signature(obj.data, coordinates=True),
    }


def viewport_context():
    for window in bpy.context.window_manager.windows:
        for area in window.screen.areas:
            if area.type == "VIEW_3D":
                for region in area.regions:
                    if region.type == "WINDOW" and region.width > 1 and region.height > 1:
                        return {"window": window, "area": area, "region": region}
    return None


def background_gpu_available():
    import gpu

    if not bpy.app.background:
        return True
    initialize = getattr(gpu, "init", None)
    try:
        if initialize is not None:
            initialize()
        return effective_gpu_backend() not in {"NONE", "UNKNOWN"}
    except (RuntimeError, SystemError):
        return False


def effective_gpu_backend():
    from gpu import platform

    try:
        return platform.backend_type_get()
    except (AttributeError, RuntimeError, SystemError):
        if bpy.app.background:
            return "NONE"
        raise


def run_case(spec, callback):
    measurement = Measurement(spec)
    try:
        scene = bpy.context.scene
        if scene.name != spec.scene or scene.get("benchmark_scale") != spec.scale:
            raise RuntimeError("Scene fixture identity mismatch. Regenerate the selected scene and scale.")
        metrics = callback(spec, measurement)
        result = {"status": "ok", "metrics": metrics}
    except SkipCase as exc:
        result = {"status": "skipped", "reason": str(exc)}
    gpu_backend = effective_gpu_backend()
    gc.collect()
    for _ in range(3):
        time.sleep(.1)
        measurement.checkpoint("quiescent_before_exit")
    return result | {
        "phases": measurement.phases,
        "validation": measurement.validation,
        "images": measurement.images,
        "metadata": measurement.metadata,
        "memory_checkpoints": measurement.memory,
        "blender_version": bpy.app.version_string,
        "blender_build_hash": bpy.app.build_hash.decode(errors="replace"),
        "gpu_backend": gpu_backend,
    }


def dispatch_case(spec, callback):
    result_file = Path(spec.artifact_dir) / "blender_result.json"

    def quit_after_case():
        print(f"Benchmark Blender temp directory: {bpy.app.tempdir}", flush=True)
        try:
            context = viewport_context()
            if context:
                with bpy.context.temp_override(**context):
                    bpy.ops.wm.quit_blender()
                return None
        except Exception:
            traceback.print_exc(file=sys.stderr)
        bpy.ops.wm.quit_blender()
        return None

    deadline = time.monotonic() + 20

    def execute():
        try:
            context = None if bpy.app.background else viewport_context()
            if not bpy.app.background and context is None:
                if time.monotonic() < deadline:
                    return .2
                raise RuntimeError("VIEW_3D initialization timed out")
            # File reload replaces the window context. The I/O case reacquires it as needed.
            if context and spec.case != "io_textures":
                with bpy.context.temp_override(**context):
                    result = run_case(spec, callback)
            else:
                result = run_case(spec, callback)
            write_json(result_file, result)
        except Exception as exc:
            traceback.print_exc(file=sys.stderr)
            try:
                write_json(result_file, {"status": "error", "reason": f"{type(exc).__name__}: {exc}"})
            except Exception:
                traceback.print_exc(file=sys.stderr)
                try:
                    result_file.write_text(json.dumps({"status": "error", "reason": str(exc)}), encoding="utf-8")
                except OSError:
                    traceback.print_exc(file=sys.stderr)
        if not bpy.app.background:
            bpy.app.timers.register(quit_after_case, first_interval=.1)
        return None

    if bpy.app.background:
        execute()
    else:
        bpy.app.timers.register(execute, first_interval=.5)
