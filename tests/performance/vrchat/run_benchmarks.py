#!/usr/bin/env python3
"""Generate, run and compare Blender benchmarks for VRChat world creation."""

import argparse
from pathlib import Path
import subprocess
import sys

from harness.config import CASES, ENGINES, Mode, OUTPUT, RENDER_PATHS, ROOT, SCALES, SCENES, RunConfig, parse_env
from harness.runner import isolated_child_env, run_benchmarks


def positive_int(value):
    value = int(value)
    if value < 1:
        raise argparse.ArgumentTypeError("Expected a positive integer")
    return value


def positive_float(value):
    value = float(value)
    if not 0 < value < float("inf"):
        raise argparse.ArgumentTypeError("Expected a positive, finite number")
    return value


def blender_path(value):
    path = Path(value).expanduser()
    return path.resolve() if path.parent != Path(".") or path.is_file() else path


def parser():
    root = argparse.ArgumentParser(description=__doc__)
    sub = root.add_subparsers(dest="command", required=True)
    sub.add_parser("list", help="List fixtures, benchmarks, engines and modes")
    generate = sub.add_parser("generate-scenes", help="Generate deterministic Blend fixtures")
    run = sub.add_parser("run", help="Run the selected benchmark matrix")
    for command in (generate, run):
        command.add_argument("--blender", required=True, type=blender_path)
        command.add_argument("--scale", choices=SCALES, default="small")
        command.add_argument("--scenes", nargs="+", choices=SCENES, default=SCENES)
        command.add_argument("--out-dir", type=Path)
    run.add_argument("--scene-dir", type=Path)
    run.add_argument("--cases", nargs="+", choices=CASES, default=CASES)
    run.add_argument("--engines", nargs="+", choices=ENGINES, default=ENGINES)
    run.add_argument("--render-paths", nargs="+", choices=RENDER_PATHS, default=("camera_render",))
    run.add_argument("--mode", type=Mode, choices=list(Mode), default=Mode.BACKGROUND,
                     metavar="{background,gui}")
    run.add_argument("--label", default="run")
    run.add_argument("--repeats", default=3, type=positive_int)
    run.add_argument("--env", action="append", default=[], metavar="KEY=VALUE")
    run.add_argument("--timeout", default=600, type=positive_float, help="Per-case timeout in seconds")
    run.add_argument("--poll-interval", default=.1, type=positive_float, help="Telemetry interval in seconds")
    run.add_argument("--cycles-device", choices=("cpu", "cuda", "optix"), default="cpu")
    run.add_argument("--gpu-backend", choices=("opengl", "vulkan"))
    run.add_argument("--keep-artifacts", action="store_true")
    run.add_argument("--min-free-mib", type=positive_int, default=512)
    run.add_argument("--allow-skipped", action="store_true")
    run.add_argument("--vram-stress", action="store_true", help="Add a GPU texture budget workload")
    run.add_argument("--dry-run", action="store_true")
    sub.add_parser("compare", help="Compare two result JSON files")
    return root


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv and argv[0] == "compare":
        from compare import main as compare_main

        return compare_main(argv[1:])
    argument_parser = parser()
    args = argument_parser.parse_args(argv)
    try:
        if args.command == "list":
            print("Scenes: " + ", ".join(SCENES))
            print("Cases: " + ", ".join(CASES))
            print("Scales: " + ", ".join(SCALES))
            print("Modes: " + ", ".join(mode.value for mode in Mode))
            print("Engines: " + ", ".join(ENGINES))
            print("Render paths: " + ", ".join(RENDER_PATHS))
            return 0
        if args.command == "generate-scenes":
            out = (args.out_dir or OUTPUT / "scenes" / args.scale).resolve()
            with isolated_child_env() as (env, _):
                return subprocess.call([
                    str(args.blender), "--background", "--factory-startup", "--python-exit-code", "1",
                    "--python", str(ROOT / "scenes" / "generate_scenes.py"),
                    "--", "--scale", args.scale, "--out-dir", str(out), "--scenes", *dict.fromkeys(args.scenes),
                ], env=env)
        return run_benchmarks(RunConfig(
            blender=args.blender, label=args.label, scale=args.scale, mode=args.mode,
            scenes=tuple(dict.fromkeys(args.scenes)), cases=tuple(dict.fromkeys(args.cases)),
            engines=tuple(dict.fromkeys(args.engines)), render_paths=tuple(dict.fromkeys(args.render_paths)),
            repeats=args.repeats, env=parse_env(args.env),
            scene_dir=(args.scene_dir or OUTPUT / "scenes" / args.scale).resolve(),
            out_dir=(args.out_dir or OUTPUT / "runs").resolve(), timeout=args.timeout,
            poll_interval=args.poll_interval, cycles_device=args.cycles_device,
            gpu_backend=args.gpu_backend, dry_run=args.dry_run,
            keep_artifacts=args.keep_artifacts, min_free_mib=args.min_free_mib,
            allow_skipped=args.allow_skipped, vram_stress=args.vram_stress,
        ))
    except (ValueError, OSError) as exc:
        argument_parser.error(str(exc))


if __name__ == "__main__":
    sys.exit(main())
