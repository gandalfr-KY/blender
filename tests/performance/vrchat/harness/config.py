"""Benchmark matrix and reproducibility metadata."""

from dataclasses import asdict, dataclass
from enum import Enum
import os
from pathlib import Path
import platform
import subprocess


ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / "output"
SCENES = ("prop_single", "room_interior", "world_walkthrough")
ENGINES = ("workbench", "eevee", "cycles")
RENDER_PATHS = ("camera_render", "offscreen_look_per_capture", "offscreen_reused")
CASES = ("render_multiview", "scene_ops_mcp", "mesh_edit_undo", "uv_bake", "io_textures")


STRESS_CASE = "vram_budget"


class Mode(str, Enum):
    BACKGROUND = "background"
    GUI = "gui"


@dataclass(frozen=True)
class SceneScale:
    furniture: int
    zones: int
    textures: int
    texture_size: int
    prop_duplicates: int
    edit_grid: int


SCALES = {
    "small": SceneScale(12, 4, 4, 128, 6, 16),
    "medium": SceneScale(96, 12, 12, 256, 64, 64),
    "large": SceneScale(480, 32, 32, 512, 256, 192),
}


@dataclass(frozen=True)
class RunConfig:
    blender: Path
    label: str
    scale: str
    mode: Mode
    scenes: tuple[str, ...]
    cases: tuple[str, ...]
    engines: tuple[str, ...]
    render_paths: tuple[str, ...]
    repeats: int
    env: dict[str, str]
    scene_dir: Path
    out_dir: Path
    timeout: float
    poll_interval: float
    cycles_device: str
    gpu_backend: str | None = None
    dry_run: bool = False
    keep_artifacts: bool = False
    min_free_mib: int = 512
    allow_skipped: bool = False
    vram_stress: bool = False


@dataclass(frozen=True)
class CaseSpec:
    case: str
    scene: str
    mode: str
    scale: str
    repeats: int
    cycles_device: str
    scene_file: str
    artifact_dir: str
    engine: str | None = None
    render_path: str | None = None

    fixture_hash: str | None = None
    keep_artifacts: bool = False
    initial_headroom_mb: float | None = None

    def to_dict(self):
        return asdict(self)


def parse_env(overrides):
    result = {}
    for override in overrides:
        key, separator, value = override.partition("=")
        if not separator or not key or key.strip() != key or "\0" in override:
            raise ValueError(f"Expected KEY=VALUE, got {override!r}")
        result[key] = value
    return result


def command_output(args, cwd=None, env=None):
    try:
        output = subprocess.check_output(
            args, cwd=cwd, env=env, timeout=10, stderr=subprocess.DEVNULL
        )
    except (OSError, subprocess.SubprocessError):
        return None
    return output.decode("utf-8", errors="replace").strip()


def collect_metadata(config):
    env = os.environ | config.env
    version = command_output([str(config.blender), "--version"], env=env)
    status = command_output(
        ["git", "status", "--porcelain", "--untracked-files=no"], cwd=ROOT
    )
    gpu = command_output([
        "nvidia-smi", "--query-gpu=name,driver_version,memory.total",
        "--format=csv,noheader,nounits",
    ])
    hardware = {
        "os": platform.platform(),
        "architecture": platform.machine(),
        "cpu": platform.processor() or platform.machine(),
        "logical_cpus": os.cpu_count(),
        "physical_ram_mb": None,
        "nvidia_gpus": gpu.splitlines() if gpu else [],
    }
    if os.name == "nt":
        hardware["cpu"] = command_output([
            "powershell.exe", "-NoProfile", "-Command",
            "(Get-CimInstance Win32_Processor).Name",
        ]) or hardware["cpu"]
        ram = command_output([
            "powershell.exe", "-NoProfile", "-Command",
            "(Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory",
        ])
        if ram and ram.isdigit():
            hardware["physical_ram_mb"] = int(ram) / (1024 ** 2)
    elif hasattr(os, "sysconf"):
        try:
            hardware["physical_ram_mb"] = (
                os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE") / (1024 ** 2)
            )
        except (OSError, ValueError):
            pass
    return {
        "git_commit": command_output(["git", "rev-parse", "HEAD"], cwd=ROOT),
        "git_tracked_dirty": bool(status) if status is not None else None,
        "blender_binary": str(config.blender),
        "blender_version": version.splitlines()[0] if version else None,
        "blender_build": version,
        "hardware": hardware,
        "env": config.env,
        "poll_interval_seconds": config.poll_interval,
        "gpu_backend_requested": config.gpu_backend,
    }
