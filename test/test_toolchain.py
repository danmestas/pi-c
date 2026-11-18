"""Tests for the S0 MC/DC qualification and informational benchmark.

The Python modules are pure: toolchain.py parses/evaluates llvm-cov export
JSON, benchmark.py summarizes measurement metadata. Compilation, process
spawning, and timing belong to tools/mcdc.sh, tools/benchmark.sh, and
bench/measure.c.

Run with: python3 -I test/test_toolchain.py
"""
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLCHAIN = os.path.join(ROOT, "tools", "toolchain.py")
BENCHMARK = os.path.join(ROOT, "tools", "benchmark.py")
MCDC_SH = os.path.join(ROOT, "tools", "mcdc.sh")
BENCH_SH = os.path.join(ROOT, "tools", "benchmark.sh")
RUN_BOUNDED = os.path.join(ROOT, "tools", "run-bounded.c")
NATIVE = os.path.join(ROOT, "bench", "native.c")
MEASURE = os.path.join(ROOT, "bench", "measure.c")

WARN = ["-std=c11", "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-Wshadow",
        "-Wconversion", "-Wstrict-prototypes", "-Wmissing-prototypes",
        "-Wvla", "-Wcast-qual"]
CLANG = shutil.which("clang")


def load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run(args, timeout=300):
    return subprocess.run(
        [sys.executable, "-I", *args],
        cwd=ROOT,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


def payload(records, filename="x.c"):
    return {"data": [{"files": [{"filename": filename,
                                 "mcdc_records": records}]}]}


def compile_fixture(out, extra=()):
    return subprocess.run(
        [CLANG, *WARN, "-O2", NATIVE, *extra, "-o", out],
        capture_output=True, text=True, timeout=120)


class ToolchainParseTests(unittest.TestCase):
    """Pure-parser tests: these must not need a compiler."""

    @classmethod
    def setUpClass(cls):
        cls.rtk = load(TOOLCHAIN, "toolchain_mod")

    def test_literal_record_shape(self):
        decisions = self.rtk.parse_report(payload([
            [16, 7, 16, 30, 1, 2, 0, 0, 5, [True, True]]], "probe.c"))
        self.assertEqual(len(decisions), 1)
        d = decisions[0]
        self.assertEqual(d.file, "probe.c")
        self.assertEqual((d.line, d.column), (16, 7))
        self.assertEqual(d.conditions, 2)
        self.assertEqual(d.independence, [True, True])

    def test_invalid_empty_payload_rejected(self):
        for bad in ({}, {"data": []}, {"data": [{}]}, {"data": [{"files": []}]}):
            with self.assertRaises(self.rtk.InvalidEvidence):
                self.rtk.parse_report(bad)

    def test_non_boolean_independence_rejected(self):
        with self.assertRaises(self.rtk.InvalidEvidence):
            self.rtk.parse_report(payload([[1, 1, 1, 9, 1, 3, 0, 0, 5, ["yes", 1]]]))

    def test_malformed_record_rejected(self):
        for record in ([1, 2, 3], [1, 1, 1, 9, 1, 3, 0, 0, 5, "x"]):
            with self.assertRaises(self.rtk.InvalidEvidence):
                self.rtk.parse_report(payload([record]))

    def test_gate_rejects_incomplete_condition_coverage(self):
        decisions = self.rtk.parse_report(
            payload([[1, 1, 1, 9, 1, 2, 0, 0, 5, [True, False]]]))
        status, reasons = self.rtk.evaluate(decisions, expected_decisions=1)
        self.assertEqual(status, "FAIL")
        self.assertTrue(any("condition" in r for r in reasons), reasons)

    def test_gate_rejects_shrunk_denominator(self):
        decisions = self.rtk.parse_report(
            payload([[1, 1, 1, 9, 1, 2, 0, 0, 5, [True, True]]]))
        status, reasons = self.rtk.evaluate(decisions, expected_decisions=2)
        self.assertEqual(status, "FAIL")
        self.assertTrue(any("decision count" in r for r in reasons), reasons)

    def test_gate_rejects_missing_mcdc_section(self):
        with self.assertRaises(self.rtk.InvalidEvidence):
            self.rtk.parse_report({"data": [{"files": [{"filename": "x.c"}]}]})

    def test_toolchain_module_owns_no_subprocesses(self):
        # toolchain.py is a pure parser/evaluator.
        self.assertFalse(hasattr(self.rtk, "subprocess"))


class ToolchainEvaluatorTests(unittest.TestCase):
    """The evaluator CLI works on synthetic evidence, with no compiler."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="pi-c-eval-")
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def write_export(self, records, name="export.json"):
        path = os.path.join(self.tmp, name)
        with open(path, "w", encoding="utf-8") as fh:
            json.dump(payload(records), fh)
        return path

    def test_complete_export_passes_and_writes_summary(self):
        export = self.write_export([[1, 1, 1, 9, 1, 2, 0, 0, 5, [True, True]]])
        out = os.path.join(self.tmp, "out")
        proc = run([TOOLCHAIN, "--export", export, "--out", out,
                    "--expected-decisions", "1"])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        with open(os.path.join(out, "summary.json")) as fh:
            data = json.load(fh)
        self.assertEqual(data["status"], "PASS")
        self.assertEqual(data["decisions_evaluated"], 1)
        self.assertEqual(data["conditions_covered"], 2)
        self.assertEqual(data["artifacts"]["export_json"], os.path.abspath(export))

    def test_incomplete_export_fails(self):
        export = self.write_export([[1, 1, 1, 9, 1, 2, 0, 0, 5, [True, False]]])
        out = os.path.join(self.tmp, "out")
        proc = run([TOOLCHAIN, "--export", export, "--out", out,
                    "--expected-decisions", "1"])
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        with open(os.path.join(out, "summary.json")) as fh:
            data = json.load(fh)
        self.assertEqual(data["status"], "FAIL")
        self.assertEqual(data["conditions_covered"], 1)
        self.assertEqual(data["conditions_detected"], 2)

    def test_context_file_is_merged_into_summary(self):
        export = self.write_export([[1, 1, 1, 9, 1, 1, 0, 0, 5, [True]]])
        context = os.path.join(self.tmp, "context.txt")
        with open(context, "w", encoding="utf-8") as fh:
            fh.write("compiler=/usr/bin/clang\n"
                     "probe_binary=/tmp/probe\n")
        out = os.path.join(self.tmp, "out")
        proc = run([TOOLCHAIN, "--export", export, "--out", out,
                    "--context", context])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        with open(os.path.join(out, "summary.json")) as fh:
            data = json.load(fh)
        self.assertEqual(data["context"]["compiler"], "/usr/bin/clang")
        self.assertEqual(data["context"]["probe_binary"], "/tmp/probe")

    def test_missing_export_is_invalid_evidence(self):
        out = os.path.join(self.tmp, "out")
        proc = run([TOOLCHAIN, "--export", os.path.join(self.tmp, "nope.json"),
                    "--out", out])
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        with open(os.path.join(out, "summary.json")) as fh:
            self.assertEqual(json.load(fh)["status"], "FAIL")

    def test_gate_mode_writes_gated_summary(self):
        out = os.path.join(self.tmp, "gated")
        proc = run([TOOLCHAIN, "--out", out, "--gate", "llvm-cov not found"])
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        with open(os.path.join(out, "summary.json")) as fh:
            data = json.load(fh)
        self.assertEqual(data["status"], "GATED")
        self.assertIn("llvm-cov", data["reasons"][0])


class McdcScriptTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="pi-c-mcdc-")
        self.addCleanup(shutil.rmtree, self.tmp, True)

    @unittest.skipUnless(CLANG, "clang not installed")
    def test_complete_probe_passes_and_retains_evidence(self):
        out = os.path.join(self.tmp, "out")
        proc = subprocess.run(["sh", MCDC_SH, "--out", out],
                              capture_output=True, text=True, timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("PASS", proc.stdout)
        with open(os.path.join(out, "summary.json")) as fh:
            data = json.load(fh)
        self.assertEqual(data["status"], "PASS")
        self.assertEqual(data["decisions_evaluated"], 2)
        self.assertEqual(data["conditions_detected"], 6)
        self.assertEqual(data["conditions_covered"], 6)
        # Exact probe binary and profile artifacts are retained.
        for name in ("probe", "probe.profraw", "probe.profdata", "export.json"):
            self.assertTrue(os.path.isfile(os.path.join(out, name)), name)
        with open(os.path.join(out, "export.json")) as fh:
            exported = json.load(fh)
        files = exported["data"][0]["files"]
        records = [r for f in files for r in f.get("mcdc_records", [])]
        self.assertGreaterEqual(len(records), 2)

    @unittest.skipUnless(CLANG, "clang not installed")
    def test_incomplete_vector_run_fails_gate(self):
        out = os.path.join(self.tmp, "negative")
        proc = subprocess.run(
            ["sh", MCDC_SH, "--out", out, "--define", "PROBE_OMIT_VECTORS=1"],
            capture_output=True, text=True, timeout=300)
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        self.assertIn("FAIL", proc.stdout)
        with open(os.path.join(out, "summary.json")) as fh:
            data = json.load(fh)
        self.assertEqual(data["status"], "FAIL")
        self.assertLess(data["conditions_covered"],
                        data["conditions_detected"])

    def test_missing_compiler_gates_not_fails(self):
        out = os.path.join(self.tmp, "gated")
        proc = subprocess.run(
            ["sh", MCDC_SH, "--out", out, "--cc", "/nonexistent/clang-xyz"],
            capture_output=True, text=True, timeout=120)
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("GATED", proc.stdout)
        with open(os.path.join(out, "summary.json")) as fh:
            self.assertEqual(json.load(fh)["status"], "GATED")

    def test_bad_arguments_rejected(self):
        proc = subprocess.run(["sh", MCDC_SH, "--out"], capture_output=True,
                              text=True, timeout=60)
        self.assertNotEqual(proc.returncode, 0)


class MeasureTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="pi-c-measure-")
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.native = os.path.join(self.tmp, "native")
        self.measure = os.path.join(self.tmp, "measure")

    @unittest.skipUnless(CLANG, "clang not installed")
    def test_fixture_builds_with_strict_warnings(self):
        built = compile_fixture(self.native)
        self.assertEqual(built.returncode, 0, built.stderr)

    @unittest.skipUnless(CLANG, "clang not installed")
    def test_fixture_rejects_invalid_iterations(self):
        self.assertEqual(compile_fixture(self.native).returncode, 0)
        for bad in ("0", "-1", "+5", "abc", "12x", "", "100000001",
                    "99999999999999999999999"):
            proc = subprocess.run([self.native, "--work", bad],
                                  capture_output=True, text=True, timeout=30)
            self.assertEqual(proc.returncode, 2,
                             f"iterations {bad!r} accepted: {proc.stdout}")
        proc = subprocess.run([self.native, "--work"], capture_output=True,
                              text=True, timeout=30)
        self.assertEqual(proc.returncode, 2)

    @unittest.skipUnless(CLANG, "clang not installed")
    def test_fixture_reports_exact_iterations_and_checksum(self):
        self.assertEqual(compile_fixture(self.native).returncode, 0)
        proc = subprocess.run([self.native, "--work", "1000"],
                              capture_output=True, text=True, timeout=30)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        fields = dict(part.split("=", 1) for part in proc.stdout.split()[1:])
        self.assertEqual(int(fields["iterations"]), 1000)
        self.assertNotEqual(int(fields["checksum"]), 0)
        startup = subprocess.run([self.native, "--startup"],
                                 capture_output=True, text=True, timeout=30)
        self.assertEqual(startup.returncode, 0, startup.stderr)
        self.assertIn("checksum=", startup.stdout)

    @unittest.skipUnless(CLANG, "clang not installed")
    def test_measure_emits_bounded_samples_and_json(self):
        self.assertEqual(compile_fixture(self.native).returncode, 0)
        built = subprocess.run([CLANG, *WARN, "-O2", MEASURE, "-o", self.measure],
                               capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stderr)
        out = os.path.join(self.tmp, "measure.json")
        proc = subprocess.run(
            [self.measure, "--binary", self.native, "--samples", "20",
             "--iterations", "2000", "--deadline", "120", "--out", out],
            capture_output=True, text=True, timeout=120)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        with open(out) as fh:
            data = json.load(fh)
        self.assertEqual(data["status"], "ok")
        self.assertEqual(data["samples"], 20)
        self.assertEqual(len(data["startup_ms"]), 20)
        self.assertEqual(len(data["work_ms"]), 20)
        self.assertEqual(data["work_iterations"], 2000)
        self.assertGreater(data["checksum"], 0)
        self.assertGreater(data["startup_median_ms"], 0.0)

    def test_measure_reports_requested_iterations_not_sample_count(self):
        self.assertEqual(compile_fixture(self.native).returncode, 0)
        built = subprocess.run([CLANG, *WARN, "-O2", MEASURE, "-o", self.measure],
                               capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stderr)
        out = os.path.join(self.tmp, "iter.json")
        proc = subprocess.run(
            [self.measure, "--binary", self.native, "--samples", "20",
             "--iterations", "5", "--deadline", "60", "--out", out],
            capture_output=True, text=True, timeout=120)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        with open(out) as fh:
            data = json.load(fh)
        # samples=20 and iterations=5 differ deliberately: the old bug printed
        # the sample count in both fields.
        self.assertEqual(data["samples"], 20)
        self.assertEqual(data["iterations"], 5)
        self.assertEqual(data["work_iterations"], 5)

    @unittest.skipUnless(CLANG, "clang not installed")
    def test_measure_rejects_invalid_bounds(self):
        self.assertEqual(compile_fixture(self.native).returncode, 0)
        built = subprocess.run([CLANG, *WARN, "-O2", MEASURE, "-o", self.measure],
                               capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stderr)
        out = os.path.join(self.tmp, "m.json")
        base = [self.measure, "--binary", self.native, "--out", out]
        for extra in (["--samples", "0"], ["--samples", "-1"],
                      ["--samples", "201"], ["--iterations", "0"],
                      ["--iterations", "-5"], ["--iterations", "100000001"],
                      ["--deadline", "0"], ["--deadline", "1801"]):
            proc = subprocess.run([*base, *extra], capture_output=True,
                                  text=True, timeout=60)
            self.assertEqual(proc.returncode, 2, f"{extra} accepted")

    def test_measure_kills_a_hung_child_within_deadline(self):
        if not CLANG:
            self.skipTest("clang not installed")
        built = subprocess.run([CLANG, *WARN, "-O2", MEASURE, "-o", self.measure],
                               capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stderr)
        hung = os.path.join(self.tmp, "hang.sh")
        with open(hung, "w", encoding="utf-8") as fh:
            fh.write("#!/bin/sh\nsleep 60\n")
        os.chmod(hung, 0o755)
        out = os.path.join(self.tmp, "hung.json")
        started = time.monotonic()
        proc = subprocess.run(
            [self.measure, "--binary", hung, "--samples", "20", "--iterations",
             "1", "--deadline", "4", "--out", out],
            capture_output=True, text=True, timeout=30)
        elapsed = time.monotonic() - started
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        self.assertLess(elapsed, 10.0, "measure did not bound the child")
        with open(out) as fh:
            self.assertEqual(json.load(fh)["status"], "fail")

    def test_measure_reaps_descendants_of_an_exiting_leader(self):
        if not CLANG:
            self.skipTest("clang not installed")
        built = subprocess.run([CLANG, *WARN, "-O2", MEASURE, "-o", self.measure],
                               capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stderr)
        marker = os.path.join(self.tmp, "descendant-alive")
        spawner = os.path.join(self.tmp, "spawner.sh")
        with open(spawner, "w", encoding="utf-8") as fh:
            fh.write("#!/bin/sh\n"
                     f"(sleep 30; touch {marker}) &\n"
                     'printf "work iterations=%s checksum=1\\n" "$2"\n')
        os.chmod(spawner, 0o755)
        out = os.path.join(self.tmp, "spawn.json")
        subprocess.run([self.measure, "--binary", spawner, "--samples", "20",
                        "--iterations", "1000", "--deadline", "10", "--out",
                        out], capture_output=True, text=True, timeout=40)
        time.sleep(1.0)
        self.assertFalse(os.path.isfile(marker),
                         "a descendant outlived the measured child")

    def test_measure_escapes_untrusted_paths_and_diagnostics(self):
        if not CLANG:
            self.skipTest("clang not installed")
        built = subprocess.run([CLANG, *WARN, "-O2", MEASURE, "-o", self.measure],
                               capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stderr)
        # A path with a quote lands in the success JSON; a failing child's
        # stderr with a quote and newline lands in the failure JSON.
        weird = os.path.join(self.tmp, 'nat"ive')
        self.assertEqual(compile_fixture(weird).returncode, 0)
        good = os.path.join(self.tmp, "good.json")
        self.assertEqual(subprocess.run(
            [self.measure, "--binary", weird, "--samples", "20", "--iterations",
             "100", "--deadline", "30", "--out", good],
            capture_output=True, text=True, timeout=60).returncode, 0)
        with open(good) as fh:
            self.assertEqual(json.load(fh)["status"], "ok")
        noisy = os.path.join(self.tmp, "noisy.sh")
        with open(noisy, "w", encoding="utf-8") as fh:
            fh.write('#!/bin/sh\nprintf \'bad "quote"\\nline2\\n\' >&2\nexit 1\n')
        os.chmod(noisy, 0o755)
        bad = os.path.join(self.tmp, "bad.json")
        subprocess.run([self.measure, "--binary", noisy, "--samples", "20",
                        "--iterations", "1", "--deadline", "20", "--out", bad],
                       capture_output=True, text=True, timeout=40)
        with open(bad) as fh:
            data = json.load(fh)
        self.assertEqual(data["status"], "fail")
        self.assertIn('"quote"', data["reason"])

    def test_measure_requires_at_least_twenty_samples(self):
        if not CLANG:
            self.skipTest("clang not installed")
        built = subprocess.run([CLANG, *WARN, "-O2", MEASURE, "-o", self.measure],
                               capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stderr)
        self.assertEqual(compile_fixture(self.native).returncode, 0)
        for value in ("0", "1", "19", "201", "-1", "abc", ""):
            proc = subprocess.run(
                [self.measure, "--binary", self.native, "--out",
                 os.path.join(self.tmp, "x.json"), "--samples", value],
                capture_output=True, text=True, timeout=30)
            self.assertEqual(proc.returncode, 2,
                             f"samples {value!r} accepted")

    def test_fixture_honours_its_own_deadline(self):
        if not CLANG:
            self.skipTest("clang not installed")
        self.assertEqual(compile_fixture(self.native).returncode, 0)
        started = time.monotonic()
        proc = subprocess.run(
            [self.native, "--work", "100000000", "--deadline", "50"],
            capture_output=True, text=True, timeout=30)
        elapsed = time.monotonic() - started
        self.assertEqual(proc.returncode, 3, proc.stdout + proc.stderr)
        self.assertLess(elapsed, 6.0, "fixture ignored its own deadline")
        self.assertEqual(proc.stdout, "", "partial run must not print a checksum")


class RunBoundedTests(unittest.TestCase):
    """The shared helper is the only deadline/process-group owner in shell."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="pi-c-bounded-")
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.helper = os.path.join(self.tmp, "run-bounded")

    def build(self):
        if not CLANG:
            self.skipTest("clang not installed")
        built = subprocess.run(
            [CLANG, *WARN, "-O2", RUN_BOUNDED, "-o", self.helper],
            capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stderr)

    def test_returns_child_status(self):
        self.build()
        proc = subprocess.run([self.helper, "5", "--", "/bin/sh", "-c",
                               "exit 7"], capture_output=True, text=True,
                              timeout=30)
        self.assertEqual(proc.returncode, 7)

    def test_times_out_with_124_and_reaps_group(self):
        self.build()
        marker = os.path.join(self.tmp, "grandchild-alive")
        script = os.path.join(self.tmp, "bg.sh")
        with open(script, "w", encoding="utf-8") as fh:
            fh.write("#!/bin/sh\n"
                     f"(sleep 20; touch {marker}) &\n"
                     "sleep 20\n")
        os.chmod(script, 0o755)
        started = time.monotonic()
        proc = subprocess.run([self.helper, "2", "--", script],
                              capture_output=True, text=True, timeout=30)
        self.assertEqual(proc.returncode, 124, proc.stderr)
        self.assertLess(time.monotonic() - started, 10.0)
        time.sleep(0.5)
        self.assertFalse(os.path.isfile(marker),
                         "a descendant outlived the deadline")

    def test_reaps_descendants_after_normal_exit(self):
        self.build()
        marker = os.path.join(self.tmp, "orphan-alive")
        script = os.path.join(self.tmp, "bg2.sh")
        with open(script, "w", encoding="utf-8") as fh:
            fh.write("#!/bin/sh\n"
                     f"(sleep 20; touch {marker}) &\n"
                     "exit 0\n")
        os.chmod(script, 0o755)
        self.assertEqual(subprocess.run([self.helper, "5", "--", script],
                                        capture_output=True, text=True,
                                        timeout=30).returncode, 0)
        time.sleep(0.5)
        self.assertFalse(os.path.isfile(marker),
                         "a descendant outlived a normal exit")

    def test_sigterm_interrupts_and_kills_the_child_group(self):
        self.build()
        marker = os.path.join(self.tmp, "sigterm-grandchild-alive")
        script = os.path.join(self.tmp, "long.sh")
        with open(script, "w", encoding="utf-8") as fh:
            fh.write("#!/bin/sh\n"
                     f"(sleep 20; touch {marker}) &\n"
                     "sleep 20\n")
        os.chmod(script, 0o755)
        proc = subprocess.Popen([self.helper, "60", "--", script],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                text=True)
        time.sleep(1.0)
        proc.send_signal(subprocess.signal.SIGTERM)
        try:
            stdout, stderr = proc.communicate(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            self.fail("run-bounded did not exit after SIGTERM")
        self.assertEqual(proc.returncode, 128 + 15, stdout + stderr)
        time.sleep(0.5)
        self.assertFalse(os.path.isfile(marker),
                         "a descendant outlived the SIGTERM cleanup")

    def test_sigterm_between_fork_and_registration_leaves_no_orphan(self):
        # A test-only seam widens the fork->registration window by N ms so a
        # SIGTERM arrives deterministically inside it. The helper must still
        # kill the child it created rather than orphan it.
        if not CLANG:
            self.skipTest("clang not installed")
        helper = os.path.join(self.tmp, "run-bounded")
        window = os.path.join(self.tmp, "in-window")
        built = subprocess.run(
            [CLANG, *WARN, "-O2", "-DRUN_BOUNDED_TEST_FORK_DELAY_MS=2000",
             f'-DRUN_BOUNDED_TEST_WINDOW_MARKER="{window}"',
             RUN_BOUNDED, "-o", helper],
            capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stderr)
        marker = os.path.join(self.tmp, "race-alive")
        script = os.path.join(self.tmp, "race.sh")
        with open(script, "w", encoding="utf-8") as fh:
            fh.write("#!/bin/sh\n"
                     f"(sleep 20; touch %s) &\n"
                     "sleep 20\n" % marker)
        os.chmod(script, 0o755)
        started = time.monotonic()
        proc = subprocess.Popen([helper, "60", "--", script],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                text=True)
        # Wait for the helper to prove it is inside the fork->registration
        # window; polling here is bounded and does not load the machine.
        deadline = time.monotonic() + 10.0
        while not os.path.isfile(window) and time.monotonic() < deadline:
            if proc.poll() is not None:
                self.fail("helper exited before entering the test window")
            time.sleep(0.01)
        self.assertTrue(os.path.isfile(window), "helper never entered the window")
        proc.send_signal(subprocess.signal.SIGTERM)
        try:
            proc.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            self.fail("run-bounded exited too late after the in-window SIGTERM")
        self.assertEqual(proc.returncode, 128 + 15)
        self.assertGreaterEqual(time.monotonic() - started, 2.0,
                                "the 2000 ms registration seam did not actually delay")
        time.sleep(1.0)
        self.assertFalse(os.path.isfile(marker),
                         "a child forked before registration was orphaned")

    def test_retained_helper_path_is_used_by_both_drivers(self):
        with open(MCDC_SH, encoding="utf-8") as fh:
            mcdc = fh.read()
        with open(BENCH_SH, encoding="utf-8") as fh:
            bench = fh.read()
        for text in (mcdc, bench):
            self.assertIn('BOUNDED="$ROOT/build/qualification/run-bounded"', text)
            self.assertNotIn('"$OUT/run-bounded"', text)

    def test_usage_and_spawn_failures(self):
        self.build()
        for args in (["0", "--", "/bin/sh", "-c", "exit 0"],
                     ["611", "--", "/bin/sh", "-c", "exit 0"],
                     ["5", "/bin/sh"]):
            self.assertEqual(subprocess.run([self.helper, *args],
                                            capture_output=True, text=True,
                                            timeout=30).returncode, 126, args)
        self.assertEqual(subprocess.run(
            [self.helper, "5", "--", "/nonexistent/binary"],
            capture_output=True, text=True, timeout=30).returncode, 127)

    def test_drivers_share_one_helper_no_local_watchdog(self):
        for path in (MCDC_SH, BENCH_SH):
            with open(path, encoding="utf-8") as fh:
                text = fh.read()
            self.assertIn("run-bounded", text, path)
            self.assertNotIn("kill -0", text, path)
            self.assertNotIn("kill -TERM", text, path)
            self.assertNotIn("/tmp/mcdc-help-$$", text, path)


class BenchmarkScriptTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="pi-c-bench-")
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def test_rejects_unbounded_arguments(self):
        for extra in (["--samples", "0"], ["--samples", "19"],
                      ["--samples", "10000000"], ["--iterations", "0"],
                      ["--iterations", "999999999999"], ["--deadline", "0"]):
            proc = subprocess.run(["sh", BENCH_SH, "--out", self.tmp, *extra],
                                  capture_output=True, text=True, timeout=60)
            self.assertNotEqual(proc.returncode, 0, f"{extra} accepted")

    def test_deadline_cap_is_compatible_with_the_bounded_helper(self):
        # The driver cap must not exceed what run-bounded accepts, or a legal
        # --deadline value would fail only after work started.
        out = os.path.join(self.tmp, "cap")
        proc = subprocess.run(["sh", BENCH_SH, "--out", out, "--deadline",
                               "601"], capture_output=True, text=True,
                              timeout=60)
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("deadline", proc.stderr.lower())
        self.assertEqual(
            subprocess.run(["sh", BENCH_SH, "--out", out, "--deadline",
                            "600", "--samples", "0"], capture_output=True,
                           text=True, timeout=60).returncode, 2)
        self.assertFalse(os.path.exists(os.path.join(out, "results.json")),
                         "range rejection must happen before any run")

    def test_leading_zero_deadline_is_normalised_not_octal(self):
        # Shell arithmetic treats 008 as invalid octal; the driver must
        # normalise leading zeros before computing its outer grace.
        if not CLANG:
            self.skipTest("clang not installed")
        out = os.path.join(self.tmp, "zero")
        proc = subprocess.run(["sh", BENCH_SH, "--out", out, "--deadline",
                               "008", "--iterations", "5", "--samples", "20"],
                              capture_output=True, text=True, timeout=180)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertNotIn("octal", (proc.stdout + proc.stderr).lower())
        with open(os.path.join(out, "metadata.txt")) as fh:
            metadata = fh.read()
        self.assertIn("deadline=8\n", metadata)
        with open(os.path.join(out, "results.json")) as fh:
            self.assertEqual(json.load(fh)["args"]["deadline"], 8)

    def test_leading_zero_zero_deadline_is_rejected(self):
        # 000 normalises to 0 and must be rejected, not treated as unset or
        # as a passed boundary.
        out = os.path.join(self.tmp, "zeros")
        proc = subprocess.run(["sh", BENCH_SH, "--out", out, "--deadline",
                               "000"], capture_output=True, text=True,
                              timeout=60)
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)

    def test_measure_deadline_cap_matches_the_driver(self):
        if not CLANG:
            self.skipTest("clang not installed")
        measure = os.path.join(self.tmp, "measure")
        built = subprocess.run([CLANG, *WARN, "-O2", MEASURE, "-o", measure],
                               capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stderr)
        native = os.path.join(self.tmp, "native")
        self.assertEqual(compile_fixture(native).returncode, 0)
        for value in ("601", "1800"):
            proc = subprocess.run(
                [measure, "--binary", native, "--out",
                 os.path.join(self.tmp, "c.json"), "--deadline", value],
                capture_output=True, text=True, timeout=30)
            self.assertEqual(proc.returncode, 2, f"deadline {value} accepted")
        # Sanity: the accepted boundary still parses (rejected only by work).
        proc = subprocess.run(
            [measure, "--binary", "/nonexistent/bin", "--out",
             os.path.join(self.tmp, "d.json"), "--deadline", "600",
             "--samples", "20"],
            capture_output=True, text=True, timeout=30)
        self.assertNotEqual(proc.returncode, 2, "600 must be in range")

    def test_helper_grace_cap_exceeds_the_driver(self):
        if not CLANG:
            self.skipTest("clang not installed")
        helper = os.path.join(self.tmp, "run-bounded")
        built = subprocess.run([CLANG, *WARN, "-O2", RUN_BOUNDED, "-o", helper],
                               capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stderr)
        self.assertEqual(subprocess.run([helper, "610", "--", "/bin/sh", "-c",
                                         "exit 0"], capture_output=True,
                                        text=True, timeout=60).returncode, 0)
        self.assertEqual(subprocess.run([helper, "611", "--", "/bin/sh", "-c",
                                         "exit 0"], capture_output=True,
                                        text=True, timeout=60).returncode, 126)

    def test_missing_compiler_gates(self):
        out = os.path.join(self.tmp, "gated")
        proc = subprocess.run(
            ["sh", BENCH_SH, "--out", out, "--cc", "/nonexistent/clang-xyz"],
            capture_output=True, text=True, timeout=120)
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        with open(os.path.join(out, "results.json")) as fh:
            data = json.load(fh)
        self.assertEqual(data["status"], "GATED")

    @unittest.skipUnless(CLANG, "clang not installed")
    def test_full_benchmark_records_honest_evidence(self):
        out = os.path.join(self.tmp, "bench")
        proc = subprocess.run(
            ["sh", BENCH_SH, "--out", out, "--iterations", "2000",
             "--deadline", "180"],
            capture_output=True, text=True, timeout=300)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        with open(os.path.join(out, "results.json")) as fh:
            data = json.load(fh)
        self.assertEqual(data["status"], "PASS")
        self.assertTrue(data["informational"])
        names = [c["name"] for c in data["candidates"]]
        self.assertIn("o2", names)
        self.assertIn("o3", names)
        self.assertIn("lto", names)
        self.assertEqual(data["args"]["samples"], 20)
        measured = [c for c in data["candidates"] if c["status"] == "PASS"]
        self.assertGreaterEqual(len(measured), 2)
        self.assertEqual(len({c["checksum"] for c in measured}), 1)
        for cand in data["candidates"]:
            self.assertEqual(cand["binary_sha256"],
                             cand["binary_sha256_verified"])
            self.assertEqual(cand["source_sha256"],
                             cand["source_sha256_verified"])
            if cand["status"] == "PASS":
                self.assertEqual(len(cand["startup_ms"]), 20)
                self.assertEqual(len(cand["work_ms"]), 20)
                self.assertIn("median", cand["startup_summary"])
                self.assertTrue(os.path.isfile(cand["binary"]))
                self.assertTrue(os.path.isfile(cand["raw"]))
        lto = [c for c in data["candidates"] if c["name"] == "lto"][0]
        self.assertIn(lto["status"], ("PASS", "GATED", "FAIL"))
        self.assertTrue(os.path.isfile(os.path.join(out, "report.csv")))
        self.assertTrue(data["disclaimers"])


class BenchmarkReportTests(unittest.TestCase):
    """benchmark.py is a report-only summarizer: no subprocesses, no timing."""

    @classmethod
    def setUpClass(cls):
        cls.reporter = load(BENCHMARK, "benchmark_mod")

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="pi-c-report-")
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def write_measurement(self, name, checksum=7, status="ok"):
        path = os.path.join(self.tmp, f"{name}.json")
        if status in ("missing", "timed_out"):
            # No JSON survives: the driver records status in metadata only.
            if os.path.exists(path):
                os.unlink(path)
            return path
        if status != "ok":
            data = {"status": "fail", "reason": "compile failed"}
        else:
            data = {"status": "ok", "binary": name, "samples": 20,
                    "iterations": 2000, "startup_ms": [3.0, 4.0],
                    "work_ms": [5.0, 6.0], "checksum": checksum,
                    "work_iterations": 2000}
        with open(path, "w", encoding="utf-8") as fh:
            json.dump(data, fh)
        return path

    def write_metadata(self, candidates, compiler_available=1,
                       measurement_exit=None):
        source = os.path.join(self.tmp, "native.c")
        with open(source, "w", encoding="utf-8") as fh:
            fh.write("int main(void){return 0;}\n")
        line = self.reporter.sha256_file
        meta = os.path.join(self.tmp, "metadata.txt")
        with open(meta, "w", encoding="utf-8") as fh:
            fh.write(f"samples=20\niterations=2000\ndeadline=180\n")
            fh.write(f"source={source}\nsource_sha256={line(source)}\n")
            fh.write(f"compiler=/usr/bin/clang\n")
            fh.write(f"compiler_version=test\n")
            fh.write(f"host_platform=test\nhost_machine=test\n")
            fh.write(f"compiler_available={compiler_available}\n")
            for name, required, status, checksum in candidates:
                raw = self.write_measurement(name, checksum, status)
                binary = os.path.join(self.tmp, name)
                with open(binary, "w", encoding="utf-8") as bfh:
                    bfh.write(name)
                fh.write(f"candidate_begin={name}\n")
                fh.write(f"required={required}\nflags=-O2\n")
                fh.write(f"binary={binary}\n")
                fh.write(f"binary_sha256={line(binary)}\n")
                fh.write(f"raw={raw}\n")
                fh.write(f"source_sha256={line(source)}\n")
                fh.write(f"candidate_status={status}\n")
                if measurement_exit and name in measurement_exit:
                    fh.write(f"measurement_exit={measurement_exit[name]}\n")
                fh.write("candidate_end\n")
        return meta

    def report(self, candidates, compiler_available=1, measurement_exit=None):
        meta = self.write_metadata(candidates, compiler_available,
                                   measurement_exit)
        out = os.path.join(self.tmp, "results.json")
        csv = os.path.join(self.tmp, "report.csv")
        proc = run([BENCHMARK, "--metadata", meta, "--report-json", out,
                    "--report-csv", csv])
        data = None
        if os.path.isfile(out):
            with open(out) as fh:
                data = json.load(fh)
        return proc, data, csv

    def test_reporter_owns_no_subprocesses_or_timing(self):
        for name in ("subprocess", "time", "platform"):
            self.assertFalse(hasattr(self.reporter, name), name)

    def test_complete_candidates_pass_with_verified_hashes(self):
        proc, data, csv = self.report(
            [("o2", 1, "ok", 7), ("o3", 1, "ok", 7),
             ("lto", 0, "gated", 7)])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(data["status"], "PASS")
        self.assertTrue(data["checksums_consistent"])
        self.assertEqual({c["name"] for c in data["candidates"]},
                         {"o2", "o3", "lto"})
        with open(csv) as fh:
            rows = fh.read().strip().splitlines()
        self.assertEqual(len(rows), 4)
        self.assertIn("candidate", rows[0])

    def test_required_candidate_failure_fails_report(self):
        proc, data, _ = self.report(
            [("o2", 1, "failed", 7), ("o3", 1, "ok", 7)])
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        self.assertEqual(data["status"], "FAIL")

    def test_missing_required_candidate_fails_report(self):
        proc, data, _ = self.report([("o2", 1, "ok", 7)])
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        self.assertIn("o3", " ".join(data["reasons"]))

    def test_timed_out_or_failed_measurement_is_fail_not_gated(self):
        # A required candidate whose measurement never produced JSON, or ran
        # past its deadline, is a FAIL — never GATED (which would excuse it).
        for token in ("timed_out", "failed", "missing"):
            proc, data, _ = self.report(
                [("o2", 1, token, 7), ("o3", 1, "ok", 7)])
            self.assertEqual(proc.returncode, 1, f"{token}: {proc.stdout}")
            self.assertEqual(data["status"], "FAIL")
            statuses = {c["name"]: c["status"] for c in data["candidates"]}
            self.assertEqual(statuses["o2"], "FAIL", token)
            self.assertNotEqual(statuses["o2"], "GATED", token)

    def test_exit_status_recorded_and_timeout_classified(self):
        proc, data, _ = self.report(
            [("o2", 1, "ok", 7), ("o3", 1, "timed_out", 7)],
            measurement_exit={"o2": "0", "o3": "124"})
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        by_name = {c["name"]: c for c in data["candidates"]}
        self.assertEqual(by_name["o2"]["measurement_exit"], 0)
        self.assertEqual(by_name["o3"]["measurement_exit"], 124)
        self.assertEqual(by_name["o3"]["status"], "FAIL")
        self.assertIn("deadline", by_name["o3"]["reason"].lower())

    def test_checksum_drift_fails_report(self):
        proc, data, _ = self.report(
            [("o2", 1, "ok", 7), ("o3", 1, "ok", 8)])
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        self.assertFalse(data["checksums_consistent"])

    def test_hash_mismatch_fails_report(self):
        meta = self.write_metadata([("o2", 1, "ok", 7),
                                    ("o3", 1, "ok", 7)])
        binary = os.path.join(self.tmp, "o2")
        with open(binary, "w", encoding="utf-8") as fh:
            fh.write("tampered")
        out = os.path.join(self.tmp, "results.json")
        proc = run([BENCHMARK, "--metadata", meta, "--report-json", out])
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)

    def test_optional_candidate_failure_does_not_flip_required_gate(self):
        proc, data, _ = self.report(
            [("o2", 1, "ok", 7), ("o3", 1, "ok", 7),
             ("lto", 0, "failed", 7)])
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(data["status"], "PASS")

    def test_no_compiler_gates(self):
        proc, data, _ = self.report([], compiler_available=0)
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertEqual(data["status"], "GATED")

    def test_bad_arguments_rejected(self):
        self.assertNotEqual(run([BENCHMARK, "--nonsense"], timeout=60).returncode, 0)
        self.assertNotEqual(run([BENCHMARK, "--metadata"], timeout=60).returncode, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
