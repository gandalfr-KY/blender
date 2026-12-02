#!/usr/bin/env python3
"""Compare matching VRChat benchmark workloads and check their outputs."""

import argparse
from pathlib import Path
import statistics
import sys
import zlib

from harness.equivalence import Tolerances, compare_images, compare_numeric
from harness.metrics import METRIC_NAMES, RunResult, percentile, write_json


ADOPTION_THRESHOLD = 5.0
ZERO_MEMORY_MIB = 32
PAIR_FIELDS = ("scene", "scale", "case", "mode", "engine", "render_path", "cycles_device", "repeats")
EXPECTED_PHASES = {
    "render_multiview": ("cold", "first_visit", "warm", "warm_edit_control", "edit", "post_edit"),
    "scene_ops_mcp": ("transform_update", "parenting", "duplicate_and_link", "collection_unlink",
                      "rna_lookup_256", "undo_push", "undo_push_memory"),
    "mesh_edit_undo": ("vertex_move", "extrude_face", "remove_doubles", "update_edit_mesh",
                       "undo", "redo", "modifier_evaluation"),
    "uv_bake": ("unwrap_conformal", "unwrap_angle_based", "pack_merge_true", "pack_merge_false",
                "bake_ao", "bake_diffuse"),
    "io_textures": ("compressed_save", "compressed_reload", "fbx_export", "fbx_import",
                    "gltf_export", "gltf_import", "texture_load"),
    "vram_budget": ("stress_warmup_sampling", "texture_allocate", "texture_resident_sampling"),
}
PRIMARY_PHASES = {
    "scene_ops_mcp": ("transform_update", "parenting", "duplicate_and_link", "collection_unlink",
                      "rna_lookup_256", "undo_push"),
    "mesh_edit_undo": ("undo", "redo", "modifier_evaluation"),
    "uv_bake": ("bake_ao", "bake_diffuse"),
    "io_textures": EXPECTED_PHASES["io_textures"],
    "vram_budget": ("texture_allocate",),
}
PID_VRAM_SOURCES = ("wddm_pdh_dedicated", "nvidia_smi_pid")
VRAM_SOURCES = (*PID_VRAM_SOURCES, "gpu_wide_delta")


def delta_percent(baseline, candidate):
    if baseline is None or candidate is None:
        return None
    if baseline == candidate:
        return 0.0
    return (candidate - baseline) / abs(baseline) * 100 if baseline > 0 else None


def classify(deltas, equivalent, threshold=ADOPTION_THRESHOLD, *, guardrails=(), vram_ok=True):
    if not equivalent:
        return "EQUIVALENCE FAILURE"
    values = [delta for delta in deltas if delta is not None]
    if not values:
        return "NO_DATA"
    improvement = any(delta <= -threshold + 1e-9 for delta in values)
    regression = any(delta >= threshold - 1e-9 for delta in (*values, *guardrails))
    if improvement and regression:
        return "TRADEOFF"
    if regression:
        return "REGRESSION"
    if not vram_ok:
        return "NO_VRAM_EVIDENCE"
    if improvement:
        return "ADOPT (>=5%)"
    return "MINOR (<5%)"


def case_key(row):
    return tuple(row.spec.get(field) for field in PAIR_FIELDS)


def paired_metric(left, right, unit):
    def distribution(values):
        if None in values:
            return {"median": None, "iqr": [None, None], "run_count": len(values)}
        return {"median": statistics.median(values), "run_count": len(values),
                "iqr": [percentile(values, .25), percentile(values, .75)]}

    a, b = distribution(left), distribution(right)
    old, new = a["median"], b["median"]
    return {
        "baseline": old, "candidate": new, "delta_pct": delta_percent(old, new), "unit": unit,
        "delta_absolute": new - old if old is not None and new is not None else None,
        "baseline_distribution": a, "candidate_distribution": b,
    }


def decision_delta(metric, *, higher_is_better=False):
    direction = -1 if higher_is_better else 1
    absolute = metric["delta_absolute"]
    if absolute is None:
        return None
    if metric["baseline"] <= 0:
        threshold = ZERO_MEMORY_MIB if metric["unit"] == "MiB" else 1.0
        return direction * ADOPTION_THRESHOLD * (1 if absolute > 0 else -1) if abs(absolute) >= threshold else 0
    return direction * metric["delta_pct"]


def conservative_delta(metric):
    candidate_upper = metric["candidate_distribution"]["iqr"][1]
    baseline_lower = metric["baseline_distribution"]["iqr"][0]
    return decision_delta(paired_metric([baseline_lower], [candidate_upper], metric["unit"]))


def phase_median(row, name):
    values = row.phases.get(name, {}).get("ms")
    return statistics.median(values) if values else None


def expected_phases(row):
    phases = set(EXPECTED_PHASES.get(row.spec["case"], ()))
    if row.spec["case"] == "io_textures" and row.metadata.get("gpu_texture_bind"):
        phases.update(("texture_bind", "texture_resident_sampling"))
    return phases


def primary_ms(row):
    case = row.spec["case"]
    if case == "render_multiview":
        return row.metrics.warm_median_ms
    phases = PRIMARY_PHASES.get(case, ())
    if case == "io_textures" and row.metadata.get("gpu_texture_bind"):
        phases += ("texture_bind",)
    values = [phase_median(row, phase) for phase in phases]
    return sum(values) if values and None not in values else None


def gpu_phases(row):
    case = row.spec["case"]
    cycles_device = row.metadata.get("effective_cycles_device") or (row.spec.get("cycles_device") or "").upper()
    if case == "render_multiview":
        if (row.spec.get("engine") == "cycles" and cycles_device == "CPU"
                and row.spec.get("render_path") == "camera_render"):
            return ()
        return ("warm",)
    if case == "uv_bake" and cycles_device in {"GPU", "CUDA", "OPTIX"}:
        return ("bake_ao", "bake_diffuse")
    if case == "io_textures" and row.metadata.get("gpu_texture_bind"):
        return ("texture_resident_sampling",)
    if case == "vram_budget":
        return ("texture_resident_sampling",)
    return ()


def scoped_vram(row):
    return [row.phases.get(name, {}).get("vram", {}) for name in gpu_phases(row)]


def vram_value(scopes, source, field):
    if not scopes:
        return None
    values = []
    for scope in scopes:
        stats = scope.get("vram_sources", {}).get(source, {})
        if not stats.get("sample_count") or stats.get(field) is None:
            return None
        values.append(stats[field])
    return max(values)


def vram_comparison(left, right):
    scopes = [[scoped_vram(row) for row in rows] for rows in (left, right)]
    if not scopes[0][0] and not scopes[1][0]:
        return None, {}
    metrics = {}
    selected = None
    for source in VRAM_SOURCES:
        for field in ("peak_mb", "steady_mb"):
            a, b = ([vram_value(scope, source, field) for scope in side] for side in scopes)
            metric = paired_metric(a, b, "MiB")
            if metric["delta_absolute"] is not None:
                metrics[f"{source}_{field}"] = metric
                if field == "peak_mb" and source in PID_VRAM_SOURCES:
                    selected = selected or source
    # Compare each phase separately so a different phase's maximum cannot hide spill pressure.
    shared_phases = sorted(set().union(*(gpu_phases(row) for row in (*left, *right))))
    for phase in shared_phases:
        shared = [[row.phases.get(phase, {}).get("vram", {}).get("wddm_pdh_shared", {})
                   for row in side] for side in (left, right)]
        for field in ("peak_mb", "steady_mb"):
            a, b = ([stats.get(field) if stats.get("sample_count") else None for stats in side]
                    for side in shared)
            metric = paired_metric(a, b, "MiB")
            if metric["delta_absolute"] is not None:
                metrics[f"wddm_pdh_shared_{phase}_{field}"] = metric
    headrooms = []
    for side in scopes:
        values = []
        for group in side:
            samples = [item.get("min_headroom_mb") for item in group]
            values.append(min(samples) if samples and None not in samples else None)
        headrooms.append(values)
    headroom = paired_metric(*headrooms, "MiB")
    if headroom["delta_absolute"] is not None:
        metrics["min_headroom_mb"] = headroom
    return selected, metrics


def validate_outputs(left, right, left_dir, right_dir, tolerances):
    differences = compare_numeric(left.validation, right.validation, tolerances)
    images = {}
    for key in sorted(left.images.keys() | right.images.keys()):
        if key not in left.images or key not in right.images:
            images[key] = {"equivalent": False, "reason": "Missing image in one result"}
            continue
        try:
            images[key] = compare_images(left_dir / left.images[key], right_dir / right.images[key], tolerances)
        except (OSError, ValueError, zlib.error) as exc:
            images[key] = {"equivalent": False, "reason": str(exc)}
    return {
        "equivalent": not differences and all(image["equivalent"] for image in images.values()),
        "numeric_differences": differences,
        "images": images,
    }


def index_run(run):
    indexed = {}
    for row in run.cases:
        key = case_key(row)
        if key in indexed:
            raise ValueError(f"Duplicate workload in {run.label}: {key}")
        indexed[key] = row
    return indexed


def compare_runs(baseline_path, candidate_path, tolerances=Tolerances(), *,
                 baseline_additional=(), candidate_additional=()):
    paths = [[Path(path) for path in group] for group in (
        (baseline_path, *baseline_additional), (candidate_path, *candidate_additional),
    )]
    runs = [[RunResult.read(path) for path in group] for group in paths]
    indexed = [[index_run(run) for run in side] for side in runs]
    report = {
        name: {"label": side[0].label, "metadata": side[0].metadata, "run_count": len(side)}
        for name, side in zip(("baseline", "candidate"), runs)
    }
    report["rows"] = []
    for key in sorted(set().union(*(run for side in indexed for run in side)), key=str):
        row = {"workload": dict(zip(PAIR_FIELDS, key))}
        report["rows"].append(row)
        groups = [[run.get(key) for run in side] for side in indexed]
        all_rows = [item for side in groups for item in side]
        if None in all_rows:
            row.update(classification="INCOMPLETE", reason="Workload missing in one or more runs")
            continue
        if all(item.status == "skipped" for item in all_rows):
            row.update(classification="SKIPPED", reason="; ".join(sorted({item.reason or "skipped" for item in all_rows})))
            continue
        if any(item.status != "ok" for item in all_rows):
            statuses = [f"{item.status} ({item.reason})" for item in all_rows]
            row.update(classification="INCOMPLETE", reason=", ".join(statuses))
            continue
        fixtures = {item.spec.get("fixture_hash") for item in all_rows}
        backends = {item.telemetry.get("gpu_backend") for item in all_rows}
        if len(fixtures) != 1 or None in fixtures or "" in fixtures:
            row.update(classification="INCOMPLETE", reason="Fixture identity missing or different")
            continue
        if len(backends) != 1 or None in backends or "UNKNOWN" in backends or (
            "NONE" in backends and all_rows[0].spec["case"] == "render_multiview"
            and all_rows[0].spec.get("engine") != "cycles"
        ):
            row.update(classification="INCOMPLETE", reason="Effective GPU backend missing or different")
            continue
        phase_sets = [set(item.phases) for item in all_rows]
        required = set().union(*(expected_phases(item) for item in all_rows))
        phase_problems = []
        for index, phases in enumerate(phase_sets):
            expected = required if required else phase_sets[0]
            empty = sorted(name for name in (phases & required) - {"undo_push_memory"}
                           if phase_median(all_rows[index], name) is None)
            if phases != expected or empty:
                phase_problems.append({"run_index": index, "missing": sorted(expected - phases),
                                       "extra": sorted(phases - expected), "empty": empty})
        if phase_problems:
            row.update(classification="INCOMPLETE", reason="Unexpected phase set", phase_problems=phase_problems)
            continue

        baseline, candidate = groups
        metrics = {
            name: paired_metric(*([getattr(item.metrics, name) for item in side] for side in groups),
                                "ms" if name.endswith("_ms") else "MiB")
            for name in METRIC_NAMES if name not in {"peak_vram_mb", "steady_vram_mb"}
        }
        phases = {
            name: paired_metric(*([phase_median(item, name) for item in side] for side in groups), "ms")
            for name in sorted(phase_sets[0]) if any(phase_median(item, name) is not None for item in all_rows)
        }
        a, a_path = baseline[0], paths[0][0]
        checks = [validate_outputs(a, item, a_path.parent, path.parent, tolerances)
                  for side, side_paths in zip(groups, paths) for item, path in zip(side, side_paths)
                  if item is not a]
        # Surface the first failed check. Every independent result must match the reference output.
        outputs = next((check for check in checks if not check["equivalent"]), checks[0])
        primary = paired_metric(*([primary_ms(item) for item in side] for side in groups), "ms")
        source, vram = vram_comparison(baseline, candidate)
        for name, field in (("peak_vram_mb", "peak_mb"), ("steady_vram_mb", "steady_mb")):
            metrics[name] = vram.get(f"{source}_{field}", paired_metric([None], [None], "MiB"))
        primary_metrics = {"workload_ms": primary, "steady_ram_mb": metrics["steady_ram_mb"]}
        if source is not None:
            primary_metrics["steady_vram_mb"] = metrics["steady_vram_mb"]
        memory = [metrics[name] for name in ("peak_ram_mb", "steady_ram_mb")]
        memory.extend(metric for name, metric in vram.items() if name != "min_headroom_mb"
                      and name.startswith(("gpu_wide_delta_", "wddm_pdh_shared_", f"{source}_")))
        guardrails = [decision_delta(metric) for metric in memory]
        if "min_headroom_mb" in vram:
            guardrails.append(decision_delta(vram["min_headroom_mb"], higher_is_better=True))
        needs_vram = any(gpu_phases(item) for item in all_rows)
        primary_deltas = [decision_delta(metric) for metric in primary_metrics.values()]
        decision = classify(
            primary_deltas if primary_deltas[0] is not None else [], outputs["equivalent"],
            guardrails=[delta for delta in guardrails if delta is not None],
            vram_ok=not needs_vram or source is not None,
        )
        if decision.startswith("ADOPT") and any(len(side) > 1 for side in groups):
            conservative = [
                conservative_delta(metric) for metric in primary_metrics.values()
                if metric["delta_absolute"] is not None
            ]
            if min(conservative) > -ADOPTION_THRESHOLD + 1e-9:
                decision = "HOLD_VARIABILITY"
                row["reason"] = "Primary-metric IQR crosses the 5% improvement boundary"
        if needs_vram and source is None:
            row["vram_note"] = "No comparable PID-scoped VRAM samples across GPU workload phases"
        row.update(metrics=metrics, primary=primary, primary_metrics=primary_metrics, phases=phases,
                   equivalence=outputs,
                   vram=vram, vram_source=source, classification=decision)
    if not report["rows"] or all(row["classification"] == "SKIPPED" for row in report["rows"]):
        report["status"] = "NO_COVERAGE"
    elif any(row["classification"] in {"INCOMPLETE", "NO_DATA", "EQUIVALENCE FAILURE", "REGRESSION"}
             for row in report["rows"]):
        report["status"] = "ERROR"
    else:
        report["status"] = "OK"
    return report


def escape(value):
    return str(value).replace("|", "\\|").replace("\n", " ")


def show_delta(value):
    return f"{value:+.2f}%" if value is not None else "n/a"


def show_metric(metric):
    if metric.get("delta_pct") is not None:
        return show_delta(metric["delta_pct"])
    if metric.get("delta_absolute") is not None:
        return f"{metric['baseline']:.2f} to {metric['candidate']:.2f} {metric['unit']}"
    return "n/a"


def markdown(report):
    lines = [
        f"## {escape(report['baseline']['label'])} to {escape(report['candidate']['label'])}",
        "",
        f"Status **{report['status']}**. Negative deltas indicate lower time or memory use.",
        "",
        "| Workload | Decision | Primary | Cold | Warm p50 | Warm p95 | Peak RAM | Steady RAM | Peak VRAM | Steady VRAM |",
        "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    notes = []
    for row in report["rows"]:
        workload = escape("/".join(str(value) for value in row["workload"].values() if value is not None))
        values = row.get("metrics", {})
        deltas = [show_metric(values.get(name, {})) for name in METRIC_NAMES]
        lines.append("| " + " | ".join([workload, row["classification"], show_metric(row.get("primary", {})), *deltas]) + " |")
        if row.get("reason"):
            notes.append(f"- **{workload}** - {escape(row['reason'])}")
        for issue in row.get("phase_problems", []):
            notes.append(f"- **{workload}** - run {issue['run_index'] + 1} "
                         f"missing {issue['missing']}, extra {issue['extra']}, empty {issue['empty']}")
        if row.get("vram_note"):
            notes.append(f"- **{workload}** - {row['vram_note']}")
        if row.get("vram"):
            details = ", ".join(f"{name} {show_metric(metric)}" for name, metric in row["vram"].items())
            notes.append(f"- **{workload}** - VRAM ({row['vram_source'] or 'no selected source'}), {details}")
        for name, primary in row.get("primary_metrics", {}).items():
            if primary["delta_absolute"] is None:
                continue
            a, b = (primary[label + "_distribution"] for label in ("baseline", "candidate"))
            if max(a["run_count"], b["run_count"]) > 1:
                notes.append(f"- **{workload}** - {name} IQR {a['iqr'][0]:.2f}-{a['iqr'][1]:.2f} {primary['unit']} "
                             f"(n={a['run_count']}) to {b['iqr'][0]:.2f}-{b['iqr'][1]:.2f} "
                             f"{primary['unit']} (n={b['run_count']})")
        equivalence = row.get("equivalence")
        if equivalence is None:
            continue
        if equivalence["numeric_differences"]:
            notes.append(f"- **{workload}** - numeric differences at "
                         + ", ".join(equivalence["numeric_differences"][:8]))
        images = equivalence["images"]
        measured = [image for image in images.values() if "ssim" in image]
        if measured:
            psnr = min((image["psnr_db"] for image in measured if image["psnr_db"] is not None), default=None)
            notes.append(
                f"- **{workload}** - PNG exact {sum(image['bit_exact'] for image in measured)}/{len(images)}, "
                f"lowest PSNR {f'{psnr:.2f} dB' if psnr is not None else 'infinite'}, "
                f"lowest SSIM {min(image['ssim'] for image in measured):.6f}, "
                f"largest byte delta {max(image['max_abs_diff'] for image in measured)}"
            )
        problems = [
            f"{key} ({escape(image.get('reason', 'threshold violation'))})"
            for key, image in images.items() if not image["equivalent"]
        ]
        if problems:
            notes.append(f"- **{workload}** - image differences in " + ", ".join(problems))
    return "\n".join(lines + (["", *notes] if notes else [])) + "\n"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--psnr-db", type=float, default=Tolerances.psnr_db)
    parser.add_argument("--ssim", type=float, default=Tolerances.ssim)
    parser.add_argument("--max-abs-diff", type=int, default=Tolerances.max_abs_diff)
    parser.add_argument("--numeric-rel", type=float, default=Tolerances.numeric_rel)
    parser.add_argument("--numeric-abs", type=float, default=Tolerances.numeric_abs)
    parser.add_argument("--baseline-run", type=Path, action="append", default=[])
    parser.add_argument("--candidate-run", type=Path, action="append", default=[])
    parser.add_argument("--allow-skipped", action="store_true")
    parser.add_argument("--bit-exact", action="store_true", help="Require identical PNG file bytes")
    parser.add_argument("--md", type=Path, help="Write a Markdown report")
    parser.add_argument("--json", type=Path, help="Write machine-readable comparison data")
    args = parser.parse_args(argv)
    tolerances = Tolerances(
        args.psnr_db, args.ssim, args.max_abs_diff, args.numeric_rel, args.numeric_abs, args.bit_exact,
    )
    if not (
        0 <= args.psnr_db < float("inf") and -1 <= args.ssim <= 1
        and 0 <= args.max_abs_diff <= 255 and 0 <= args.numeric_rel < float("inf")
        and 0 <= args.numeric_abs < float("inf")
    ):
        parser.error("Invalid equivalence threshold")
    try:
        report = compare_runs(args.baseline, args.candidate, tolerances,
                              baseline_additional=args.baseline_run, candidate_additional=args.candidate_run)
        rendered = markdown(report)
        if args.md:
            args.md.write_text(rendered, encoding="utf-8")
        if args.json:
            write_json(args.json, report)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    encoding = sys.stdout.encoding or "utf-8"
    print(rendered.encode(encoding, errors="backslashreplace").decode(encoding), end="")
    if report["status"] == "NO_COVERAGE":
        return 0 if args.allow_skipped else 2
    return int(report["status"] == "ERROR")


if __name__ == "__main__":
    sys.exit(main())
