"""Result schema and timing summaries."""

from dataclasses import asdict, dataclass, field
import json
from pathlib import Path
import statistics


SCHEMA_VERSION = 2
METRIC_NAMES = (
    "cold_ms", "warm_median_ms", "warm_p95_ms",
    "peak_ram_mb", "steady_ram_mb", "peak_vram_mb", "steady_vram_mb",
)


def percentile(values, fraction):
    """Linearly interpolate on rank (n - 1) * fraction."""
    if not 0 <= fraction <= 1:
        raise ValueError("Percentile fraction must be in [0, 1]")
    ordered = sorted(values)
    if not ordered:
        return None
    rank = (len(ordered) - 1) * fraction
    lower = int(rank)
    upper = min(lower + 1, len(ordered) - 1)
    return ordered[lower] + (rank - lower) * (ordered[upper] - ordered[lower])


@dataclass
class Metrics:
    cold_ms: float | None = None
    warm_ms_list: list[float] = field(default_factory=list)
    warm_median_ms: float | None = None
    warm_p95_ms: float | None = None
    warm_mean_ms: float | None = None
    peak_ram_mb: float | None = None
    steady_ram_mb: float | None = None
    peak_vram_mb: float | None = None
    steady_vram_mb: float | None = None

    @classmethod
    def from_timings(cls, cold, warm):
        warm = list(warm)
        return cls(
            cold_ms=cold,
            warm_ms_list=warm,
            warm_median_ms=statistics.median(warm) if warm else None,
            warm_p95_ms=percentile(warm, 0.95),
            warm_mean_ms=statistics.fmean(warm) if warm else None,
        )


@dataclass
class CaseResult:
    spec: dict
    status: str
    metrics: Metrics = field(default_factory=Metrics)
    phases: dict = field(default_factory=dict)
    validation: dict = field(default_factory=dict)
    images: dict[str, str] = field(default_factory=dict)
    telemetry: dict = field(default_factory=dict)
    reason: str | None = None
    metadata: dict = field(default_factory=dict)
    logs: dict[str, str] = field(default_factory=dict)


@dataclass
class RunResult:
    label: str
    timestamp: str
    metadata: dict
    cases: list[CaseResult] = field(default_factory=list)
    schema_version: int = SCHEMA_VERSION
    status: str = "OK"

    def exit_code(self, allow_skipped=False):
        if self.status == "NO_COVERAGE":
            return 0 if allow_skipped else 2
        return int(self.status == "ERROR")

    def write(self, path):
        write_json(path, asdict(self))

    @classmethod
    def read(cls, path):
        data = json.loads(Path(path).read_text(encoding="utf-8"))
        if data.get("schema_version") != SCHEMA_VERSION:
            raise ValueError(f"Unsupported result schema in {path}")
        cases = data.pop("cases")
        return cls(**data, cases=[
            CaseResult(**(item | {"metrics": Metrics(**item["metrics"])}))
            for item in cases
        ])


def write_json(path, data):
    path = Path(path)
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(
        json.dumps(data, indent=2, ensure_ascii=False, allow_nan=False) + "\n",
        encoding="utf-8",
    )
    temporary.replace(path)
