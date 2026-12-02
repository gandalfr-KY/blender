"""Run these tests on host Python. Blender is required only for smoke tests."""

from base64 import b64decode
from contextlib import redirect_stdout
from dataclasses import asdict
from importlib import import_module
import json
import struct
import io
import math
import os
from pathlib import Path
import py_compile
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from compare import EXPECTED_PHASES, classify, compare_runs, delta_percent, markdown
from harness.config import parse_env
from harness.equivalence import PNG, Tolerances, compare_images, compare_numeric, decode_png, encode_png
from harness.metrics import CaseResult, Metrics, RunResult, percentile
from harness.monitor import (
    ProcessMonitor, parse_nvidia_process_memory, parse_nvidia_system_memory, query_process_memory,
)
from harness.pdh import WddmMemory, process_memory_mb
from harness.runner import fixture_hash, isolated_child_env, run_process
from run_benchmarks import main


# Windows GDI+ encoded these two RGBA pixels using System.Drawing.Bitmap.
REFERENCE_PNG = b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAIAAAABCAYAAAD0In+KAAAAAXNSR0IArs4c6QAAAARnQU1B"
    "AACxjwv8YQUAAAAJcEhZcwAADsMAAA7DAcdvqGQAAAARSURBVBhXY+ASkft/YlpKIgAMnwNf"
    "FzUDWgAAAABJRU5ErkJggg=="
)


def chunk(name, payload):
    return struct.pack(">I", len(payload)) + name + payload + struct.pack(">I", zlib.crc32(name + payload))


class FilesTest(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.folder = Path(directory.name)


class MetricsTest(FilesTest):
    def test_percentiles_and_summary(self):
        self.assertAlmostEqual(percentile([30, 0, 20, 10], .95), 28.5)
        self.assertEqual(percentile([7], .95), 7)
        self.assertIsNone(percentile([], .95))
        with self.assertRaises(ValueError):
            percentile([1], 1.1)
        metric = Metrics.from_timings(50, [3, 1, 8])
        self.assertEqual(metric.cold_ms, 50)
        self.assertEqual(metric.warm_ms_list, [3, 1, 8])
        self.assertEqual(metric.warm_median_ms, 3)
        self.assertEqual(metric.warm_mean_ms, 4)
        self.assertAlmostEqual(metric.warm_p95_ms, 7.5)
        self.assertIsNone(Metrics.from_timings(50, []).warm_p95_ms)

    def test_result_round_trip(self):
        path = self.folder / "result.json"
        run = RunResult("基準", "2026-12-02T00:00:00Z", {"env": {"FLAG": "1"}}, [
            CaseResult({"case": "demo"}, "ok", Metrics.from_timings(12, [10, 8])),
            CaseResult({"case": "viewport"}, "skipped", reason="No GUI context"),
        ])
        run.write(path)
        self.assertEqual(asdict(RunResult.read(path)), asdict(run))


class EquivalenceTest(FilesTest):
    def test_png_all_filters_and_color_types(self):
        for channels in (1, 3, 4):
            width, height = 7, 5
            pixels = bytes(i * 37 % 256 for i in range(width * height * channels))
            for png_filter in range(5):
                with self.subTest(channels=channels, png_filter=png_filter):
                    data = encode_png(width, height, channels, pixels, filter_type=png_filter)
                    self.assertEqual(decode_png(data), PNG(width, height, channels, pixels))
                    position = data.index(b"IDAT") + 4
                    length = int.from_bytes(data[position - 8:position - 4], "big")
                    filtered_bytes = zlib.decompress(data[position:position + length])
                    self.assertEqual(set(filtered_bytes[::1 + width * channels]), {png_filter})

    def test_png_rejects_bad_data(self):
        data = encode_png(1, 1, 1, b"\x01")
        for corrupt in (b"invalid", data[:-1], data[:16] + b"\xFF" + data[17:]):
            with self.assertRaises(ValueError):
                decode_png(corrupt)

    def test_independently_encoded_rgba_png(self):
        png = decode_png(REFERENCE_PNG)
        self.assertEqual((png.width, png.height, png.channels), (2, 1, 4))
        self.assertEqual(list(png.pixels), [10, 20, 30, 255, 200, 150, 100, 97])
        self.assertEqual(dict(png.color_profile)[b"sRGB"], b"\0")

    def test_png_rejects_transparency_order_and_oversized_stream(self):
        ihdr, iend = REFERENCE_PNG[:33], REFERENCE_PNG[-12:]
        good_idat = chunk(b"IDAT", zlib.compress(bytes(9)))
        invalid = (
            ihdr + chunk(b"tRNS", bytes(6)) + good_idat + iend,
            REFERENCE_PNG[:8] + good_idat + REFERENCE_PNG[8:],
            ihdr + good_idat + chunk(b"tEXt", b"k\0v") + good_idat + iend,
            ihdr + good_idat + chunk(b"gAMA", bytes(4)) + iend,
            ihdr + chunk(b"IDAT", zlib.compress(bytes(1_000_000))) + iend,
            ihdr + chunk(b"IDAT", zlib.compress(bytes(9)) * 2) + iend,
            REFERENCE_PNG + b"trailing",
        )
        for data in invalid:
            with self.assertRaises(ValueError):
                decode_png(data)

    def test_png_rejects_mismatched_color_profiles(self):
        a, b = self.folder / "a.png", self.folder / "b.png"
        data = encode_png(1, 1, 3, b"abc")
        a.write_bytes(data)
        for kind, payload in (
            (b"gAMA", struct.pack(">I", 55000)),
            (b"cHRM", struct.pack(">8I", 31270, 32900, 64000, 33000, 30000, 60000, 15000, 6000)),
            (b"sRGB", b"\0"),
            (b"iCCP", b"profile\0\0" + zlib.compress(b"profile data")),
        ):
            with self.subTest(kind=kind):
                b.write_bytes(data[:33] + chunk(kind, payload) + data[33:])
                self.assertIn("profile", compare_images(a, b)["reason"])

    def test_image_metrics(self):
        a, b = self.folder / "a.png", self.folder / "b.png"
        a.write_bytes(encode_png(2, 2, 1, bytes([100, 100, 100, 100])))
        equal = compare_images(a, a)
        self.assertTrue(equal["bit_exact"])
        self.assertIsNone(equal["psnr_db"])  # Perfect PSNR is +infinity in JSON.
        self.assertEqual(equal["ssim"], 1.0)
        b.write_bytes(encode_png(2, 2, 1, bytes([100, 100, 100, 100]), filter_type=1))
        self.assertTrue(compare_images(a, b)["equivalent"])
        self.assertFalse(compare_images(a, b, Tolerances(bit_exact=True))["equivalent"])
        b.write_bytes(encode_png(2, 2, 1, bytes([100, 100, 100, 104])))
        different = compare_images(a, b, Tolerances(ssim=.99))
        self.assertFalse(different["bit_exact"])
        self.assertEqual(different["max_abs_diff"], 4)
        self.assertEqual(different["mean_abs_diff"], 1)
        self.assertAlmostEqual(different["psnr_db"], 10 * math.log10(255 ** 2 / 4))
        expected_ssim = (2 * 100 * 101 + 6.5025) * 58.5225 / (
            (100 ** 2 + 101 ** 2 + 6.5025) * (3 + 58.5225)
        )
        self.assertAlmostEqual(different["ssim"], expected_ssim)
        self.assertFalse(different["equivalent"])

    def test_numeric_tolerances_and_exact_counts(self):
        base = {"vertices": 8, "bounds": [[0.0, 1.0]], "checksum": "abc"}
        near = {"vertices": 8, "bounds": [[1e-8, 1.0000005]], "checksum": "abc"}
        self.assertEqual(compare_numeric(base, near), [])
        near["vertices"] = 9
        near["checksum"] = "xyz"
        near["bounds"][0][1] += 1
        self.assertEqual(compare_numeric(base, near), ["bounds[0][1]", "checksum", "vertices"])


class MonitorTest(unittest.TestCase):
    def test_memory_of_current_process(self):
        memory = query_process_memory(os.getpid())
        if os.name == "nt":
            self.assertIsNotNone(memory)
            self.assertGreater(memory.private_mb, 0)
        if memory:
            self.assertGreater(memory.rss_mb, 0)
            self.assertGreaterEqual(memory.peak_rss_mb, memory.rss_mb)
        self.assertIsNone(query_process_memory(0))

    def test_nvidia_output(self):
        output = "123, 10 MiB\n555, 5\n123, 22\n456, [N/A]\n"
        self.assertEqual(parse_nvidia_process_memory(output, 123), 32)
        self.assertIsNone(parse_nvidia_process_memory(output, 456))
        self.assertIsNone(parse_nvidia_process_memory(output, 789))
        self.assertEqual(parse_nvidia_system_memory("200, 8192\n500 MiB, 4096 MiB"), (700, 12288))
        self.assertIsNone(parse_nvidia_system_memory("500, [N/A]"))

    def test_query_intervals_and_source_precedence(self):
        from harness.monitor import _process_vram, _system_vram

        with patch("harness.monitor._nvidia_query", side_effect=[
            "200, 8192", "987, 20", "240, 8192",
        ]), patch("harness.monitor.time.time_ns", side_effect=range(10, 18)):
            monitor = ProcessMonitor()
            monitor._record(monitor.nvidia_pid, _process_vram, 987)
            monitor._record(monitor.adapters, _system_vram)
            monitor._record(monitor.wddm, lambda: {"dedicated_mb": 23, "shared_mb": 5})
        stats = monitor.finish()
        self.assertEqual(stats["vram_source"], "wddm_pdh_dedicated")
        self.assertEqual(stats["peak_vram_mb"], 23)
        self.assertEqual(stats["system_vram_peak_delta_mb"], 40)
        self.assertEqual(stats["min_headroom_mb"], 7952)
        self.assertEqual(stats["wddm_pdh_shared"]["intervals_ns"], [[16, 17]])
        pid_phase = monitor.phase_vram([(12, 13)])
        self.assertEqual(pid_phase["vram_source"], "nvidia_smi_pid")
        self.assertEqual(pid_phase["sample_count"], 1)
        self.assertIsNone(pid_phase["min_headroom_mb"])
        adapter_phase = monitor.phase_vram([(14, 14)])
        self.assertEqual(adapter_phase["vram_source"], "gpu_wide_delta")
        self.assertEqual(monitor.phase_vram([(18, 19)])["vram_source"], "unavailable")

    def test_pdh_parser_exact_pid_multi_adapter_zero_and_invalid_status(self):
        first = "pid_987_luid_0x00000000_0x0000CD51_phys_0"
        second = "pid_987_luid_0x00000000_0x0000CD52_phys_0"
        rows = [(first, 0, 1 << 20), (second, 1, 2 << 20),
                (first.replace("987", "9870"), 0, 4 << 20), ("unexpected", 0, 1024)]
        self.assertEqual(process_memory_mb(rows, 987), 3)
        self.assertIsNone(process_memory_mb(rows, 98))
        self.assertEqual(process_memory_mb([(first, 1, 0)], 987), 0)
        self.assertIsNone(process_memory_mb(rows + [(second + "#1", 2, 50)], 987))

    def test_pdh_query_collection_and_handle_cleanup(self):
        with WddmMemory() as query:
            # GPU counters may be disabled or absent. A missing PID is always null.
            self.assertTrue(all(value is None for value in query.sample(0).values()))
        if os.name == "nt":
            with patch("harness.pdh.load_pdh") as load:
                pdh = load.return_value
                def open_query(_source, _data, handle):
                    handle._obj.value = 7
                    return 0
                pdh.PdhOpenQueryW.side_effect = open_query
                pdh.PdhAddEnglishCounterW.return_value = 0
                pdh.PdhCollectQueryData.return_value = 0
                instance = "pid_7_luid_0x00000000_0x0000CD51_phys_0"
                with WddmMemory() as query, patch.object(query, "_items", return_value=[(instance, 0, 1 << 20)]):
                    self.assertEqual(query.sample(7), {"dedicated_mb": 1, "shared_mb": 1})
                    self.assertEqual(pdh.PdhAddEnglishCounterW.call_count, 2)
                pdh.PdhCloseQuery.assert_called_once()

    def test_nvidia_missing_and_live_graceful(self):
        with patch("harness.monitor.subprocess.run", side_effect=FileNotFoundError):
            monitor = ProcessMonitor()
            stats = monitor.finish()
        self.assertIsNone(stats["system_vram_total_mb"])
        self.assertIsNone(stats["peak_vram_mb"])
        live = ProcessMonitor()
        live.start(os.getpid())
        stats = live.finish()
        total = stats["system_vram_total_mb"]
        self.assertTrue(total is None or total > 0)


class CompareTest(FilesTest):
    def test_decisions(self):
        self.assertEqual(classify([delta_percent(100, 95), None], True), "ADOPT (>=5%)")
        self.assertEqual(classify([-4.99, None], True), "MINOR (<5%)")
        self.assertEqual(classify([5.0, -0.1], True), "REGRESSION")
        self.assertEqual(classify([-5.0, 5.0], True), "TRADEOFF")
        self.assertEqual(classify([-99], False), "EQUIVALENCE FAILURE")
        self.assertIsNone(delta_percent(0, 1))

    def make_render(self, label, *, warm=100, cold=100, rss=None, backend="OPENGL",
                    fixture="hash", memory=None, shared_phases=None, memory_source="wddm_pdh_dedicated",
                    shared_memory=None, cpu_cycles=False):
        phases = {name: {"ms": [1]} for name in EXPECTED_PHASES["render_multiview"]}
        if shared_phases is not None:
            phases = shared_phases
        if memory is not None:
            phases["warm"]["vram"] = {"vram_sources": {memory_source: {
                "peak_mb": memory, "steady_mb": memory, "sample_count": 2,
            }}}
        if shared_memory is not None:
            phases["warm"].setdefault("vram", {})["wddm_pdh_shared"] = {
                "peak_mb": shared_memory, "steady_mb": shared_memory, "sample_count": 2,
            }
        spec = {"case": "render_multiview", "scene": "prop_single", "fixture_hash": fixture}
        metadata = {}
        if cpu_cycles:
            spec.update(mode="background", engine="cycles", render_path="camera_render", cycles_device="cpu")
            metadata["effective_cycles_device"] = "CPU"
        row = CaseResult(
            spec, "ok",
            Metrics(cold_ms=cold, warm_median_ms=warm, steady_ram_mb=rss),
            phases=phases, telemetry={"gpu_backend": backend}, metadata=metadata,
        )
        path = self.folder / f"{label}.json"
        RunResult(label, "", {}, [row]).write(path)
        return path

    def test_gpu_speed_is_reported_without_vram_and_prevents_adoption(self):
        report = compare_runs(self.make_render("A"), self.make_render("B", warm=80))
        row = report["rows"][0]
        self.assertEqual(row["classification"], "NO_VRAM_EVIDENCE")
        self.assertEqual(row["primary"]["delta_pct"], -20)

    def test_adapter_delta_alone_does_not_authorize_adoption(self):
        options = {"memory_source": "gpu_wide_delta"}
        report = compare_runs(self.make_render("A", memory=400, **options),
                              self.make_render("B", warm=80, memory=300, **options))
        row = report["rows"][0]
        self.assertEqual(row["classification"], "NO_VRAM_EVIDENCE")
        self.assertIsNone(row["vram_source"])
        self.assertIn("gpu_wide_delta_peak_mb", row["vram"])

    def test_cpu_cycles_can_adopt_without_gpu_samples(self):
        options = {"cpu_cycles": True, "backend": "NONE"}
        report = compare_runs(self.make_render("A", **options), self.make_render("B", warm=80, **options))
        self.assertEqual(report["rows"][0]["classification"], "ADOPT (>=5%)")

    def test_shared_memory_growth_blocks_adoption_when_dedicated_falls(self):
        report = compare_runs(self.make_render("A", memory=400, shared_memory=0),
                              self.make_render("B", memory=300, shared_memory=100))
        row = report["rows"][0]
        self.assertEqual(row["classification"], "TRADEOFF")
        for field in ("peak", "steady"):
            self.assertEqual(row["vram"][f"wddm_pdh_shared_warm_{field}_mb"]["delta_absolute"], 100)

    def test_zero_to_positive_memory_is_absolute_regression(self):
        report = compare_runs(self.make_render("A", rss=0, memory=0),
                              self.make_render("B", rss=48, memory=40))
        row = report["rows"][0]
        self.assertEqual(row["classification"], "REGRESSION")
        self.assertEqual(row["metrics"]["steady_ram_mb"]["delta_absolute"], 48)
        self.assertIn("0.00 to 48.00 MiB", markdown(report))

    def test_steady_pid_memory_can_qualify_but_a_cold_frame_cannot(self):
        row = compare_runs(self.make_render("A", memory=400),
                           self.make_render("B", memory=370))["rows"][0]
        self.assertEqual(row["classification"], "ADOPT (>=5%)")
        self.assertIn("steady_vram_mb", row["primary_metrics"])

    def test_diagnostic_cold_improvement_cannot_trigger_adopt(self):
        report = compare_runs(self.make_render("A", memory=200),
                              self.make_render("B", cold=50, memory=200))
        self.assertEqual(report["rows"][0]["classification"], "MINOR (<5%)")

    def test_missing_data_and_incompatible_runs(self):
        left = self.make_render("A")
        for options, message in (
            ({"backend": "VULKAN"}, "GPU backend"),
            ({"fixture": "other"}, "Fixture identity"),
            ({"shared_phases": {"imaginary": {"ms": [1]}}}, "Unexpected phase"),
        ):
            with self.subTest(message=message):
                result = compare_runs(left, self.make_render("B", **options))["rows"][0]
                self.assertEqual(result["classification"], "INCOMPLETE")
                self.assertIn(message, result["reason"])
                if "phase_problems" in result:
                    self.assertIn("warm", result["phase_problems"][0]["missing"])
                    self.assertEqual(result["phase_problems"][0]["extra"], ["imaginary"])
        right = self.make_render("B", warm=None, cold=None)
        self.assertEqual(compare_runs(left, right)["rows"][0]["classification"], "NO_DATA")
        old = json.loads(right.read_text())
        old["schema_version"] = 1
        right.write_text(json.dumps(old))
        with self.assertRaisesRegex(ValueError, "schema"):
            compare_runs(left, right)

    def test_independent_runs_with_variability_at_threshold(self):
        a = self.make_render("a", memory=300)
        b = self.make_render("b", warm=90, memory=300)
        c = self.make_render("c", warm=99, memory=300)
        self.assertEqual(compare_runs(a, b)["rows"][0]["classification"], "ADOPT (>=5%)")
        row = compare_runs(a, b, candidate_additional=[c])["rows"][0]
        self.assertEqual(row["classification"], "HOLD_VARIABILITY")
        self.assertEqual(row["primary"]["candidate_distribution"]["iqr"], [92.25, 96.75])

    def test_file_comparison_flags_missing_images_and_bad_geometry(self):
        before, after = self.folder / "baseline.json", self.folder / "candidate.json"
        image = self.folder / "view.png"
        image.write_bytes(encode_png(1, 1, 3, b"\x01\x02\x03"))
        spec = {"case": "test", "scene": "prop_single", "fixture_hash": "abc"}
        telemetry = {"gpu_backend": "NONE"}
        RunResult("A", "", {}, [
            CaseResult(spec, "ok", Metrics(cold_ms=100), validation={"vertices": 8}, images={"first": "view.png"}, telemetry=telemetry),
        ]).write(before)
        RunResult("B", "", {}, [
            CaseResult(spec, "ok", Metrics(cold_ms=70), validation={"vertices": 9}, telemetry=telemetry),
        ]).write(after)
        report = compare_runs(before, after)
        row = report["rows"][0]
        self.assertEqual(row["classification"], "EQUIVALENCE FAILURE")
        self.assertEqual(row["equivalence"]["numeric_differences"], ["vertices"])
        self.assertFalse(row["equivalence"]["images"]["first"]["equivalent"])
        self.assertIn("-30.00%", markdown(report))


class InterchangeTest(unittest.TestCase):
    def test_roundtrip_rejects_same_name_image_with_changed_pixels(self):
        class Pixels(list):
            def foreach_get(self, destination):
                for index, value in enumerate(self):
                    destination[index] = value

        class Image:
            name = "texture.png"
            size = (1, 1)

        def mesh(red):
            image = Image()
            image.pixels = Pixels([red, 0, 0, 1])
            node = SimpleNamespace(type="TEX_IMAGE", image=image)
            material = SimpleNamespace(name="Surface", node_tree=SimpleNamespace(nodes=[node]))
            data = SimpleNamespace(calc_loop_triangles=lambda: None, vertices=[], loop_triangles=[],
                                   uv_layers=SimpleNamespace(active=None), corner_normals=[])
            return SimpleNamespace(name="Mesh", type="MESH", parent=None, matrix_world=[],
                                   instance_collection=None, data=data,
                                   material_slots=[SimpleNamespace(material=material)])

        mathutils = ModuleType("mathutils")
        mathutils.Vector = tuple
        with patch.dict(sys.modules, {"bpy": ModuleType("bpy"), "mathutils": mathutils}):
            interchange = import_module("cases.interchange")
            for label in ("FBX", "GLB"):
                with self.subTest(format=label):
                    before = interchange.manifest([mesh(.25)], interchange=True, check_normals=True)
                    same = interchange.manifest([mesh(.25)], interchange=True, check_normals=True)
                    interchange.validate_roundtrip(label, before, same)
                    before = interchange.manifest([mesh(.25)], interchange=True, check_normals=True)
                    after = interchange.manifest([mesh(.5)], interchange=True, check_normals=True)
                    with self.assertRaisesRegex(RuntimeError, "decoded_pixels_sha256"):
                        interchange.validate_roundtrip(label, before, after)


class CLITest(FilesTest):
    def test_list_subcommand(self):
        stdout = io.StringIO()
        with redirect_stdout(stdout):
            self.assertEqual(main(["list"]), 0)
        self.assertIn("world_walkthrough", stdout.getvalue())
        self.assertIn("mesh_edit_undo", stdout.getvalue())

    def test_dry_run_without_blender_or_scenes(self):
        out = self.folder / "dry-run"
        output = subprocess.check_output([
            sys.executable, str(ROOT / "run_benchmarks.py"), "run",
            "--blender", "nonexistent-blender", "--dry-run", "--out-dir", str(out),
            "--scenes", "prop_single", "--cases", "render_multiview",
            "--engines", "workbench", "--env", "OPT=enabled", "--mode", "gui",
        ], text=True)
        self.assertFalse(out.exists())
        self.assertIn("OPT=enabled", output)
        self.assertIn("dispatch.py", output)
        self.assertNotIn("--background", output)

    def test_isolated_temp_handles_child_exit_timeout_and_launch_error(self):
        commands = (
            ([sys.executable, "-c", "import os,pathlib; pathlib.Path(os.environ['TEMP'], 'quit.blend').touch()"], 5),
            ([sys.executable, "-c", "import time; time.sleep(60)"], .1),
            ([str(self.folder / "no-such-executable")], 5),
        )
        with patch("harness.monitor._nvidia_query", return_value=None):
            for index, (command, timeout) in enumerate(commands):
                monitor = ProcessMonitor()
                with isolated_child_env({"temp": "personal", "BLENDER_SYSTEM_SCRIPTS": "system"}) as (env, path):
                    self.assertNotIn("temp", env)
                    self.assertEqual(env["TMP"], str(path))
                    for name in ("CONFIG", "CACHE", "DATAFILES"):
                        self.assertEqual(Path(env[f"BLENDER_USER_{name}"]).parent, path)
                    self.assertEqual(env["BLENDER_SYSTEM_SCRIPTS"], "system")
                    try:
                        code, reason = run_process(command, env, monitor, timeout,
                                                   self.folder / "out", self.folder / "err")
                    finally:
                        monitor.finish()
                    if index == 0:
                        self.assertEqual(code, 0)
                        self.assertTrue((path / "quit.blend").is_file())
                    else:
                        self.assertIsNotNone(reason)
                self.assertFalse(path.exists())

    def test_fixture_hash_includes_texture_content(self):
        scene = self.folder / "prop_single.blend"
        scene.write_bytes(b"blend")
        textures = self.folder / "textures"
        textures.mkdir()
        before = fixture_hash(scene, "small")
        (textures / "vrchat_00.png").write_bytes(b"pixels")
        self.assertNotEqual(before, fixture_hash(scene, "small"))

    def test_run_compare_zero_coverage_and_disk_check(self):
        out = self.folder / "runs"
        (self.folder / "prop_single.blend").touch()
        args = [
            "run", "--blender", "not-needed", "--scene-dir", str(self.folder), "--out-dir", str(out),
            "--scenes", "prop_single", "--cases", "render_multiview", "--engines", "cycles",
            "--render-paths", "offscreen_reused",
        ]
        with patch("harness.runner.collect_metadata", return_value={}), redirect_stdout(io.StringIO()):
            self.assertEqual(main(args), 2)
            self.assertEqual(main([*args, "--allow-skipped"]), 0)
            a, b = sorted(out.glob("*/result.json"))
            self.assertEqual(RunResult.read(a).status, "NO_COVERAGE")
            self.assertEqual(main(["compare", str(a), str(b)]), 2)
            self.assertEqual(main(["compare", str(a), str(b), "--allow-skipped"]), 0)
            # A nonempty all-skipped matrix takes the same coverage branch.
            with patch("harness.runner.run_one", side_effect=lambda _, spec, __: CaseResult(
                spec.to_dict(), "skipped", reason="Missing GPU context"
            )):
                self.assertEqual(main([*args, "--engines", "workbench"]), 2)
            with patch("harness.runner.shutil.disk_usage", return_value=type("Usage", (), {"free": 0})()):
                self.assertEqual(main([*args, "--render-paths", "camera_render"]), 1)

    def test_env_flags(self):
        self.assertEqual(parse_env(["A=old", "A=a=b", "EMPTY="]), {"A": "a=b", "EMPTY": ""})
        for bad in ("FLAG", "=x", " A=x", "N=\0"):
            with self.assertRaises(ValueError):
                parse_env([bad])

    def test_compile_all_sources(self):
        files = sorted(ROOT.rglob("*.py"))
        self.assertTrue(files)
        for index, path in enumerate(files):
            with self.subTest(path=path.relative_to(ROOT)):
                py_compile.compile(str(path), cfile=str(self.folder / f"{index}.pyc"), doraise=True)


if __name__ == "__main__":
    unittest.main()
