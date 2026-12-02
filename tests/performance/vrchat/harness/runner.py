"""Launch isolated Blender cases and merge internal timings with host telemetry."""

from contextlib import contextmanager
from dataclasses import replace
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
from tempfile import TemporaryDirectory, gettempdir

from harness.config import CaseSpec, Mode, ROOT, SCALES, STRESS_CASE, collect_metadata
from harness.metrics import CaseResult, Metrics, RunResult, write_json
from harness.monitor import MIB, ProcessMonitor


BLENDER_PEAK_MEMORY = re.compile(rb"\(Peak\s+([\d.]+)M\)")


def blender_allocator_peak(log):
    """Read Blender's own allocator peak when a render engine reports it."""
    with log.open("rb") as stream:
        return max(
            (float(match[1]) for line in stream for match in BLENDER_PEAK_MEMORY.finditer(line)),
            default=None,
        )


def planned_specs(config, run_dir):
    sequence = 0
    for scene in config.scenes:
        cases = (*config.cases, STRESS_CASE) if config.vram_stress else config.cases
        for case in cases:
            variants = ((None, None),)
            if case == "render_multiview":
                variants = (
                    (engine, path) for engine in config.engines for path in config.render_paths
                    if engine != "cycles" or path == "camera_render"
                )
            for engine, path in variants:
                sequence += 1
                yield CaseSpec(
                    case, scene, config.mode.value, config.scale, config.repeats,
                    config.cycles_device, str(config.scene_dir / f"{scene}.blend"),
                    str(run_dir / f"{sequence:03d}_{case}"), engine, path,
                    keep_artifacts=config.keep_artifacts,
                )


def blender_command(config, spec):
    command = [str(config.blender), "--factory-startup"]
    if config.mode == Mode.BACKGROUND:
        command.append("--background")
    if config.gpu_backend:
        command.extend(("--gpu-backend", config.gpu_backend))
    return command + [
        spec.scene_file, "--python-exit-code", "1", "--python", str(ROOT / "cases" / "dispatch.py"),
        "--", "--spec", str(Path(spec.artifact_dir) / "spec.json"),
    ]


def format_command(command):
    return subprocess.list2cmdline(command) if os.name == "nt" else shlex.join(command)


@contextmanager
def isolated_child_env(overrides=None):
    with TemporaryDirectory(prefix="vrchat-blender-") as temporary:
        root = Path(temporary).resolve()
        env = os.environ | (overrides or {})
        isolated = dict.fromkeys(("TEMP", "TMP", "TMPDIR"), str(root))
        for kind in ("CONFIG", "CACHE", "DATAFILES", "SCRIPTS", "EXTENSIONS", "RESOURCES"):
            folder = root / kind.lower()
            folder.mkdir()
            isolated[f"BLENDER_USER_{kind}"] = str(folder)
        # Windows treats environment keys case-insensitively, including CLI overrides.
        env = {key: value for key, value in env.items() if key.upper() not in isolated}
        yield env | isolated, root


def fixture_hash(scene_file, scale):
    scene = Path(scene_file)
    paths = [scene, *(scene.parent / "textures" / f"vrchat_{i:02d}.png"
                      for i in range(SCALES[scale].textures))]
    digest = hashlib.sha256()
    for path in paths:
        digest.update(path.name.encode() + b"\0")
        if not path.is_file():
            digest.update(b"missing")
            continue
        part = hashlib.sha256()
        with path.open("rb") as stream:
            for block in iter(lambda: stream.read(MIB), b""):
                part.update(block)
        digest.update(part.digest())
    return digest.hexdigest()


def run_process(command, env, monitor, timeout, stdout, stderr):
    with stdout.open("wb") as out, stderr.open("wb") as err:
        try:
            with subprocess.Popen(command, env=env, stdout=out, stderr=err) as process:
                try:
                    monitor.start(process.pid)
                    return process.wait(timeout=timeout), None
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
                    return process.returncode, f"Case exceeded {timeout:g} s"
                except BaseException:
                    process.kill()
                    raise
        except OSError as exc:
            return None, f"Could not execute Blender: {exc}"


def run_one(config, spec, run_dir):
    artifact = Path(spec.artifact_dir)
    artifact.mkdir()
    stdout, stderr = (artifact / name for name in ("stdout.log", "stderr.log"))
    monitor = ProcessMonitor(config.poll_interval)
    baseline = monitor.gpu_baseline["value"]
    if spec.case == STRESS_CASE and baseline and len(baseline) == 1:
        used, total = baseline[0]
        spec = replace(spec, initial_headroom_mb=total - used)
    write_json(artifact / "spec.json", spec.to_dict())
    with isolated_child_env(config.env) as (env, temporary):
        try:
            return_code, reason = run_process(
                blender_command(config, spec), env, monitor, config.timeout, stdout, stderr,
            )
        finally:
            telemetry = monitor.finish()
        recovery = temporary / "quit.blend"
        telemetry["isolated_temp_dir"] = str(temporary)
        telemetry["recovery_file"] = str(recovery) if recovery.is_file() else None
    telemetry["isolated_temp_removed"] = not temporary.exists()

    internal = artifact / "blender_result.json"
    data = {}
    if internal.is_file():
        try:
            data = json.loads(internal.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            reason = reason or f"Invalid Blender-side results: {exc}"
        else:
            internal.unlink()
    if not reason and return_code != 0:
        reason = data.get("reason") or f"Blender exited with code {return_code}"
    if not reason and not data:
        reason = "Blender did not write a result"
    status = "error" if reason else data["status"]
    telemetry["exit_code"] = return_code
    telemetry["blender_version"] = data.get("blender_version")
    telemetry["blender_build_hash"] = data.get("blender_build_hash")
    telemetry["gpu_backend"] = data.get("gpu_backend")
    telemetry["peak_blender_allocated_mb"] = blender_allocator_peak(stdout)
    telemetry["memory_checkpoints"] = data.get("memory_checkpoints", {})
    phases = data.get("phases", {})
    for phase in phases.values():
        if "windows_ns" in phase:
            phase["vram"] = monitor.phase_vram(phase["windows_ns"])
    if spec.case == STRESS_CASE and "stress_warmup_sampling" in phases and "texture_resident_sampling" in phases:
        warmup = phases["stress_warmup_sampling"]["vram"]
        resident = phases["texture_resident_sampling"]["vram"]
        initial_shared = warmup["wddm_pdh_shared"]["steady_mb"]
        peak_shared = resident["wddm_pdh_shared"]["peak_mb"]
        telemetry["vram_budget"] = {
            "initial_adapter_headroom_mb": spec.initial_headroom_mb,
            "resident_min_headroom_mb": resident["min_headroom_mb"],
            "shared_peak_increase_mb": (
                peak_shared - initial_shared if None not in (peak_shared, initial_shared) else None
            ),
        }
    metrics = Metrics(**data.get("metrics", {}))
    quiescent = telemetry["memory_checkpoints"].get("quiescent_before_exit", [])
    internal_steady = quiescent[-1].get("rss_mb") if quiescent else None
    internal_peak = quiescent[-1].get("peak_rss_mb") if quiescent else None
    telemetry["steady_private_mb"] = quiescent[-1].get("private_mb") if quiescent else None
    peaks = [peak for peak in (internal_peak, telemetry["peak_ram_mb"]) if peak is not None]
    metrics.peak_ram_mb = max(peaks, default=None)
    metrics.steady_ram_mb = internal_steady
    metrics.peak_vram_mb = telemetry["peak_vram_mb"]
    metrics.steady_vram_mb = telemetry["steady_vram_mb"]

    return CaseResult(
        spec=spec.to_dict(),
        status=status,
        metrics=metrics,
        phases=phases,
        validation=data.get("validation", {}),
        images={
            key: (artifact / filename).relative_to(run_dir).as_posix()
            for key, filename in data.get("images", {}).items()
        },
        telemetry=telemetry,
        metadata=data.get("metadata", {}),
        reason=reason or data.get("reason"),
        logs={name: path.relative_to(run_dir).as_posix() for name, path in (
            ("stdout", stdout), ("stderr", stderr),
        )},
    )


def run_benchmarks(config):
    now = datetime.now(timezone.utc)
    safe_label = re.sub(r"[^\w.-]+", "_", config.label).strip("._")[:32] or "run"
    run_dir = config.out_dir / f"{now:%Y%m%dT%H%M%S%fZ}_{safe_label}"
    specs = list(planned_specs(config, run_dir))
    if config.dry_run:
        for spec in specs:
            print(f"{spec.case} [{spec.scene}/{spec.mode}/{spec.engine or '-'}"
                  f"/{spec.render_path or '-'}]")
            if config.env:
                print("  env " + ", ".join(f"{key}={value}" for key, value in config.env.items()))
            print("  " + format_command(blender_command(config, spec)))
        return 0

    missing = sorted({spec.scene_file for spec in specs if not Path(spec.scene_file).is_file()})
    if missing:
        raise ValueError("Generate the selected scene fixtures first. Missing: " + ", ".join(missing))
    run_dir.mkdir(parents=True)
    result = RunResult(config.label, now.isoformat(), collect_metadata(config))
    result_file = run_dir / "result.json"
    hashes = {path: fixture_hash(path, config.scale) for path in {spec.scene_file for spec in specs}}
    for spec in specs:
        free_mib = min(shutil.disk_usage(path).free for path in (run_dir, gettempdir())) / MIB
        if free_mib < config.min_free_mib:
            reason = f"Only {free_mib:.0f} MiB free (requires {config.min_free_mib} MiB)"
            result.cases.append(CaseResult(spec.to_dict(), "error", reason=reason))
            print(reason, flush=True)
            break
        spec = replace(spec, fixture_hash=hashes[spec.scene_file])
        variant = f"/{spec.engine}/{spec.render_path}" if spec.engine else ""
        print(f"Running {spec.scene}/{spec.case}{variant} ({spec.mode})", flush=True)
        row = run_one(config, spec, run_dir)
        result.cases.append(row)
        result.status = run_status(result.cases)
        result.write(result_file)
        print(f"  {row.status}" + (f" - {row.reason}" if row.reason else ""), flush=True)
    result.status = run_status(result.cases)
    result.write(result_file)
    print(f"{result.status} {result_file}")
    return result.exit_code(config.allow_skipped)


def run_status(rows):
    if any(row.status == "error" for row in rows):
        return "ERROR"
    return "OK" if any(row.status == "ok" for row in rows) else "NO_COVERAGE"
