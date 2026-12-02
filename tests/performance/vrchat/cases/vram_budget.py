"""Opt-in GPU texture allocation around the measured adapter headroom."""

import math
import time

from cases.base import SkipCase, background_gpu_available


def run(spec, measurement):
    if spec.initial_headroom_mb is None:
        raise SkipCase("VRAM stress requires a single NVIDIA adapter with telemetry")
    if not background_gpu_available():
        raise SkipCase("GPU initialization unavailable for VRAM stress")
    import gpu
    import numpy as np

    size = 4096
    allocation_mib = 64
    # Use nonuniform data to avoid driver fast-clear/compression shortcuts.
    rng = np.random.default_rng(17)
    pixels = rng.random(size * size * 4, dtype=np.float32)
    buffer = gpu.types.Buffer("FLOAT", len(pixels), pixels)
    del pixels
    # Cross the pre-launch budget by up to two textures. Cap the requested total at 8 GiB.
    count = min(128, math.ceil((spec.initial_headroom_mb + 128) / allocation_mib))
    measurement.metadata["planned_texture_mib"] = count * allocation_mib
    warmup = gpu.types.GPUTexture((size, size), format="RGBA8", data=buffer)
    del warmup
    measurement.call("stress_warmup_sampling", time.sleep, .35)
    measurement.warmed()
    attempts = []
    for _ in range(spec.repeats):
        textures = []
        try:
            with measurement.phase("texture_allocate"):
                for index in range(count):
                    buffer[0] = index / count
                    try:
                        textures.append(gpu.types.GPUTexture((size, size), format="RGBA8", data=buffer))
                    except (RuntimeError, SystemError, MemoryError) as exc:
                        measurement.metadata["allocation_error"] = str(exc)
                        break
            attempts.append(len(textures) * allocation_mib)
            if not textures:
                raise RuntimeError("GPU stress could not allocate the first texture")
            measurement.call("texture_resident_sampling", time.sleep, .75)
        finally:
            textures.clear()
        measurement.cleaned()
    measurement.validation["allocated_texture_mib"] = attempts
    return measurement.summary("texture_allocate")
