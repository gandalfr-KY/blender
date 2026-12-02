"""Sample the Blender child process without adding host Python dependencies."""

import csv
from dataclasses import asdict, dataclass
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import threading
import time

from harness.pdh import WddmMemory


MIB = 1024 ** 2


@dataclass(frozen=True)
class ProcessMemory:
    rss_mb: float
    peak_rss_mb: float
    private_mb: float | None


if os.name == "nt":
    import ctypes
    from ctypes import wintypes

    class PROCESS_MEMORY_COUNTERS_EX(ctypes.Structure):
        _fields_ = [
            ("cb", wintypes.DWORD),
            ("PageFaultCount", wintypes.DWORD),
            *[(name, ctypes.c_size_t) for name in (
                "PeakWorkingSetSize", "WorkingSetSize", "QuotaPeakPagedPoolUsage",
                "QuotaPagedPoolUsage", "QuotaPeakNonPagedPoolUsage",
                "QuotaNonPagedPoolUsage", "PagefileUsage", "PeakPagefileUsage",
                "PrivateUsage",
            )],
        ]

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    psapi = ctypes.WinDLL("psapi", use_last_error=True)
    kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel32.CloseHandle.restype = wintypes.BOOL
    psapi.GetProcessMemoryInfo.argtypes = [
        wintypes.HANDLE, ctypes.POINTER(PROCESS_MEMORY_COUNTERS_EX), wintypes.DWORD,
    ]
    psapi.GetProcessMemoryInfo.restype = wintypes.BOOL


def query_process_memory(pid):
    if os.name == "nt":
        handle = kernel32.OpenProcess(0x1000 | 0x0010, False, pid)
        if not handle:
            return None
        try:
            counters = PROCESS_MEMORY_COUNTERS_EX()
            counters.cb = ctypes.sizeof(counters)
            if not psapi.GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb):
                return None
            return ProcessMemory(
                counters.WorkingSetSize / MIB,
                counters.PeakWorkingSetSize / MIB,
                counters.PrivateUsage / MIB,
            )
        finally:
            kernel32.CloseHandle(handle)
    try:
        values = {}
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            name, _, value = line.partition(":")
            if name in {"VmRSS", "VmHWM"}:
                values[name] = int(value.split()[0]) / 1024
        return ProcessMemory(values["VmRSS"], values.get("VmHWM", values["VmRSS"]), None)
    except (OSError, KeyError, ValueError):
        return None


def current_memory():
    memory = query_process_memory(os.getpid())
    result = asdict(memory) if memory else {}
    try:
        import bpy
    except ImportError:
        return result
    # The operator has no structured return value on versions where it only prints.
    stats = getattr(bpy.app, "memory_statistics", None)
    if callable(stats):
        stats = stats()
    if isinstance(stats, (str, int, float, dict)):
        result["blender_memory_statistics"] = stats
    return result


def _number(value):
    try:
        parsed = float(value.strip().removesuffix("MiB"))
        return parsed if 0 <= parsed < float("inf") else None
    except ValueError:
        return None


def parse_nvidia_process_memory(output, pid):
    """Sum the process's allocations across GPUs when all entries are visible."""
    matches = [
        _number(row[1]) for row in csv.reader(output.splitlines())
        if len(row) == 2 and row[0].strip() == str(pid)
    ]
    return sum(matches) if matches and None not in matches else None


def parse_nvidia_adapters(output):
    rows = [
        (_number(row[0]), _number(row[1]))
        for row in csv.reader(output.splitlines()) if len(row) == 2
    ]
    return rows if rows and all(None not in row and row[0] <= row[1] for row in rows) else None


def parse_nvidia_system_memory(output):
    rows = parse_nvidia_adapters(output)
    return tuple(map(sum, zip(*rows))) if rows else None


def _nvidia_query(fields):
    try:
        result = subprocess.run(
            ["nvidia-smi", fields, "--format=csv,noheader,nounits"],
            capture_output=True, text=True, errors="replace", timeout=2,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
        )
    except (OSError, subprocess.SubprocessError):
        return None
    return result.stdout if result.returncode == 0 else None


def _system_vram():
    return parse_nvidia_adapters(_nvidia_query("--query-gpu=memory.used,memory.total") or "")


def timed_query(query, *args):
    start = time.time_ns()
    value = query(*args)
    return {"interval_ns": [start, time.time_ns()], "value": value}


def _process_vram(pid):
    output = _nvidia_query("--query-compute-apps=pid,used_gpu_memory")
    return parse_nvidia_process_memory(output or "", pid)


class ProcessMonitor:
    def __init__(self, interval=0.1):
        self.interval = interval
        self._workers = []
        self._stop = threading.Event()
        self.ram = []
        self.wddm = []
        self.nvidia_pid = []
        self.adapters = []
        self.gpu_baseline = timed_query(_system_vram)

    def start(self, pid):
        self._start_worker(lambda: self._sample_ram(pid))
        if os.name == "nt":
            self._start_worker(self._sample_wddm, polling=False, args=(pid,))
        if self.gpu_baseline["value"] or shutil.which("nvidia-smi"):
            self._start_worker(lambda: self._record(self.nvidia_pid, _process_vram, pid))
            self._start_worker(lambda: self._record(self.adapters, _system_vram))

    def _start_worker(self, sample, polling=True, args=()):
        worker = threading.Thread(target=self._poll if polling else sample,
                                  args=(sample,) if polling else args, daemon=True)
        self._workers.append(worker)
        worker.start()

    def _poll(self, sample):
        while not self._stop.is_set():
            started = time.monotonic()
            sample()
            self._stop.wait(max(0, self.interval - (time.monotonic() - started)))

    def _sample_ram(self, pid):
        sample = query_process_memory(pid)
        if sample is not None:
            self.ram.append(sample)

    def _record(self, destination, query, *args):
        sample = timed_query(query, *args)
        if not self._stop.is_set():
            destination.append(sample)

    def _sample_wddm(self, pid):
        with WddmMemory() as query:
            if query.counters:
                self._poll(lambda: self._record(self.wddm, query.sample, pid))

    def finish(self):
        self._stop.set()
        for worker in self._workers:
            worker.join()
        private = [sample.private_mb for sample in self.ram if sample.private_mb is not None]
        baseline = self.gpu_baseline["value"]
        return {
            "peak_ram_mb": max((sample.peak_rss_mb for sample in self.ram), default=None),
            "last_polled_rss_mb": self.ram[-1].rss_mb if self.ram else None,
            "peak_private_mb": max(private, default=None),
            "last_polled_private_mb": private[-1] if private else None,
            "ram_samples": len(self.ram),
            **self.phase_vram(),
            "gpu_baseline": self.gpu_baseline,
            "vram_queries": {"wddm_pdh": self.wddm, "nvidia_smi_pid": self.nvidia_pid,
                             "nvidia_smi_adapters": self.adapters},
            "system_vram_total_mb": sum(total for _, total in baseline) if baseline else None,
        }

    def phase_vram(self, windows=None):
        def select(samples, value):
            return [
                (sample["interval_ns"], measured)
                for sample in samples
                if (measured := value(sample["value"])) is not None
                and (windows is None or any(
                    start <= sample["interval_ns"][1] and sample["interval_ns"][0] <= end
                    for start, end in windows
                ))
            ]

        def summary(samples):
            values = [value for _, value in samples]
            return {
                "peak_mb": max(values, default=None),
                "steady_mb": statistics.median(values[-5:]) if values else None,
                "sample_count": len(values),
                "intervals_ns": [interval for interval, _ in samples],
            }

        baseline = self.gpu_baseline["value"]
        baseline_used = sum(used for used, _ in baseline) if baseline else None

        adapters = select(self.adapters, lambda rows: rows)
        delta = summary([
            (interval, sum(used for used, _ in rows) - baseline_used) for interval, rows in adapters
            if baseline and [total for _, total in rows] == [total for _, total in baseline]
        ])
        headrooms = [min(total - used for used, total in rows) for _, rows in adapters]
        sources = {
            "wddm_pdh_dedicated": summary(select(self.wddm, lambda value: value.get("dedicated_mb"))),
            "nvidia_smi_pid": summary(select(self.nvidia_pid, lambda value: value)),
            "gpu_wide_delta": delta,
        }
        source = next((name for name, stats in sources.items() if stats["sample_count"]), "unavailable")
        selected = sources.get(source, summary([]))
        return {
            "vram_source": source,
            "sample_count": selected["sample_count"],
            "peak_vram_mb": selected["peak_mb"],
            "steady_vram_mb": selected["steady_mb"],
            "vram_sources": sources,
            "wddm_pdh_shared": summary(select(self.wddm, lambda value: value.get("shared_mb"))),
            "system_vram_peak_delta_mb": delta["peak_mb"],
            "system_vram_steady_delta_mb": delta["steady_mb"],
            "min_headroom_mb": min(headrooms, default=None),
            "headroom_sample_count": len(adapters),
            "headroom_intervals_ns": [interval for interval, _ in adapters],
        }
