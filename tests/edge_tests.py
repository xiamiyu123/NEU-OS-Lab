#!/usr/bin/env python3
"""Run on Linux after make. Only the Python standard library is required."""

import csv
import os
import resource
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

from verify import verify


BIN = Path(__file__).resolve().parents[1] / "shared_buffer"
CONFIG = "CONFIG 2 1 1 1 1\n"


def run_program(*args, preexec_fn=None):
    with subprocess.Popen(
        [BIN, *args],
        start_new_session=True,
        preexec_fn=preexec_fn,
        stderr=subprocess.PIPE,
        text=True,
    ) as proc:
        try:
            _, stderr = proc.communicate(timeout=15)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            _, stderr = proc.communicate()
            raise AssertionError(f"shared_buffer timed out after 15 s. {stderr}") from None
        return proc.returncode, stderr


def seq(rows, event, task_id):
    # verify() has already checked uniqueness and completeness for these tasks.
    return next(int(r["seq"]) for r in rows if r["event"] == event and r["id"] == str(task_id))


class EdgeTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.input = Path(tmp.name) / "input.txt"
        self.output = Path(tmp.name) / "output.csv"

    def valid(self, content):
        self.input.write_bytes(content.encode())
        self.output.unlink(missing_ok=True)
        status, stderr = run_program(self.input, self.output)
        self.assertEqual(status, 0, stderr)
        errors = verify(self.input, self.output)
        self.assertFalse(errors, "\n".join(errors[:10]))
        with self.output.open(newline="", encoding="utf-8") as f:
            rows = sorted(csv.DictReader(f), key=lambda r: int(r["seq"]))

        # This implementation forks every child before reaping any of them.
        reaps = [r["pid"] for r in rows if r["event"] == "REAP"]
        self.assertEqual(len(set(reaps)), len(reaps), "actors share a REAP PID")
        pending = set()
        for r in rows:
            if r["event"] == "REQ_GET":
                self.assertNotIn(r["actor"], pending, f"duplicate REQ_GET without GET: {r}")
                pending.add(r["actor"])
            elif r["event"] == "GET":
                self.assertIn(r["actor"], pending, f"GET without its own request: {r}")
                pending.remove(r["actor"])
        return rows

    def rejected(self, *args):
        status, stderr = run_program(*args)
        self.assertGreater(status, 0, f"expected a normal error exit, got {status}. {stderr}")

    def test_arguments_and_paths(self):
        self.input.write_text(CONFIG)
        hardlink = self.input.with_name("hardlink.txt")
        os.link(self.input, hardlink)
        for args in [(), (self.input,), (self.input, self.output, "extra"),
                     (self.input.with_name("missing"), self.output),
                     (self.input, self.input.parent),
                     (self.input, self.input),
                     (self.input, hardlink)]:
            with self.subTest(args=args):
                self.rejected(*args)
        self.assertEqual(self.input.read_text(), CONFIG)

    def test_inherited_sigchld_ignored(self):
        self.input.write_text(CONFIG)
        self.output.unlink(missing_ok=True)
        status, stderr = run_program(
            self.input,
            self.output,
            preexec_fn=lambda: signal.signal(signal.SIGCHLD, signal.SIG_IGN),
        )
        self.assertEqual(status, 0, stderr)
        errors = verify(self.input, self.output)
        self.assertFalse(errors, "\n".join(errors[:10]))

    def test_invalid_files(self):
        cases = {
            "empty": "", "blanks": " \t\r\n\n", "missing CONFIG": "TASK 1 A 1 0\n",
            "early DELAY": "DELAY CA1 0 0\n" + CONFIG, "two CONFIGs": CONFIG * 2,
            "missing CONFIG field": "CONFIG 2 1 1 1", "extra CONFIG field": CONFIG.rstrip() + " 1",
            "joined CONFIG fields": "CONFIG 2+1 1 1 1",
            "overflow K to 2": "CONFIG 4294967298 1 1 1 1",
        }
        for k in (1, 33):
            cases[f"K={k}"] = f"CONFIG {k} 1 1 1 1"
        for i, role in enumerate(("PA", "PB", "CA", "CB")):
            for n in (0, 9):
                counts = ["1"] * 4
                counts[i] = str(n)
                cases[f"{role}={n}"] = "CONFIG 2 " + " ".join(counts)
        bad_records = [
            *(f"DELAY {actor} 0 0" for actor in ("PA0", "PA9", "PC1", "PA1x", "PB2")),
            "DELAY PA1 -1 0", "DELAY PA1 3001 0", "DELAY CA1 0 -1", "DELAY CB1 0 3001",
            "DELAY PA1 4294967296 0", "DELAY PA1 0", "DELAY PA1 0 0 extra",
            "TASK 0 A 1 0", "TASK -1 B 1 0", "TASK 7 A 1 0\nTASK 7 B 1 0",
            "TASK 1 C 1 0", "TASK 1 AA 1 0", "TASK 1 A 0 0", "TASK 1 B 0 0",
            "TASK 1 A 2 0", "TASK 1 B 2 0", "TASK 1 A 1 -1001", "TASK 1 B 1 1001",
            "TASK 1 A 1", "TASK 1 A 1 0 extra", "TASK 1 A 1 0x", "TASK 1A 1 0",
            "TASK 1 A 1 0\x00 extra", "TASK 4294967297 A 1 0", "TASK 1 A 4294967297 0",
            "TASK 1 A 1 -4294967296", "TASK 1 B 1 " + "9" * 80, "UNKNOWN 1",
        ]
        for record in bad_records:
            cases[repr(record)] = CONFIG + record + "\n"
        cases["101 tasks"] = CONFIG + "".join(f"TASK {i} A 1 0\n" for i in range(1, 102))
        for name, content in cases.items():
            with self.subTest(case=name):
                self.input.write_bytes(content.encode())
                self.rejected(self.input, self.output)

    def test_whitespace_and_idle_producers(self):
        self.valid("\t\r\n CONFIG\t4  3\t2 2 1 \r\n\r\n"
                   "\tTASK  9 A\t2 -1000\r\nTASK  4\tB 2 1000")

    def test_long_legal_whitespace(self):
        self.valid(CONFIG + "TASK 1 A" + " " * 1100 + "1 0\n")

    def test_a_at_limit_b_uses_last_slot(self):
        content = (
            "CONFIG 6 1 1 1 1\nDELAY PB1 400 0\nDELAY CA1 1600 0\n"
            + "".join(f"TASK {i} A 1 0\n" for i in range(1, 7))
            + "TASK 7 B 1 0\n"
        )
        observed = False
        for _ in range(3):
            rows = self.valid(content)
            b = next(r for r in rows if r["event"] == "PUT" and r["id"] == "7")
            first_ca = next(r for r in rows if r["actor"] == "CA1" and r["event"] == "REQ_GET")
            if ((b["na"], b["nb"]) == ("5", "1")
                    and seq(rows, "REQ_PUT", 6) < int(b["seq"])
                    and int(b["seq"]) < int(first_ca["seq"])):
                observed = True
                break
        self.assertTrue(observed, "did not observe B entering last slot while A was at K-1")

    def test_release_before_work(self):
        # B holds the other physical slot throughout the observed A handoff.
        content = (
            CONFIG + "DELAY CA1 450 1200\nDELAY CB1 2200 0\n"
            "TASK 1 A 1 0\nTASK 2 A 1 0\nTASK 3 B 1 0\n"
        )
        observed = False
        for _ in range(3):
            rows = self.valid(content)
            get1, put2 = seq(rows, "GET", 1), seq(rows, "PUT", 2)
            if (seq(rows, "REQ_PUT", 2) < get1
                    and seq(rows, "PUT", 3) < get1
                    and get1 < put2
                    and put2 < seq(rows, "GET", 3)
                    and put2 < seq(rows, "DONE", 1)):
                observed = True
                break
        self.assertTrue(observed, "did not observe slot release before consumer work completion")

    def test_fifo_and_delay_override(self):
        # The last CA1 record makes it start first and finish last.
        content = (
            "CONFIG 3 1 1 2 1\nDELAY CA1 2400 0\nDELAY CA1 0 1600\n"
            "DELAY CA2 500 0\nTASK 8 A 1 7\nTASK 3 A 1 7\n"
        )
        observed = False
        for _ in range(3):
            rows = self.valid(content)
            gets = [(r["id"], r["actor"]) for r in rows
                    if r["event"] == "GET" and int(r["id"]) > 0]
            self.assertEqual([tid for tid, _ in gets], ["8", "3"])
            if gets == [("8", "CA1"), ("3", "CA2")] and seq(rows, "DONE", 3) < seq(rows, "DONE", 8):
                observed = True
                break
        self.assertTrue(observed, "did not observe CA1 delay override and overlapping DONE order")

    def test_zero_tasks(self):
        self.valid("CONFIG 32 8 8 8 8\n")

    def test_one_active_type(self):
        for active, idle in (("A", "B"), ("B", "A")):
            with self.subTest(active=active):
                rows = self.valid(f"CONFIG 2 3 3 3 3\nDELAY P{active}2 700 0\n" +
                                  "".join(f"TASK {i} {active} 2 0\n" for i in range(1, 101)))
                ops = [r["event"] for r in rows
                       if r["event"] in ("PUT", "GET") and int(r["id"]) > 0]
                self.assertEqual(ops, ["PUT", "GET"] * 100)
                idle_reaps = [r["actor"] for r in rows
                              if r["event"] == "REAP" and r["actor"].startswith("C" + idle)]
                self.assertEqual(len(idle_reaps), 3, "all idle consumers must be reaped")

    def test_k2_contention(self):
        tasks = []
        for i in range(100):
            kind = "AB"[i % 2]
            producer = (i // 2) % 8 + 1
            value = (-1000, 1000, 1000, -1000)[i % 4]
            tasks.append(f"TASK {i + 1} {kind} {producer} {value}\n")
        content = "CONFIG 2 8 8 8 8\n" + "".join(tasks)
        for run in range(5):
            with self.subTest(run=run + 1):
                self.valid(content)

    def test_producer_skips_last_work_delay(self):
        content = CONFIG + "DELAY PA1 0 3000\nTASK 1 A 1 42\n"
        t0 = time.monotonic()
        self.valid(content)
        elapsed = time.monotonic() - t0
        self.assertLess(elapsed, 1.5, f"producer waited unnecessary trailing work_delay ({elapsed:.2f}s)")

    def test_rlimit_fsize_clean_error_exit(self):
        self.input.write_text(
            CONFIG + "".join(f"TASK {i} A 1 {i}\n" for i in range(1, 11)),
            encoding="utf-8",
        )
        self.output.unlink(missing_ok=True)

        def limit_fsize():
            resource.setrlimit(resource.RLIMIT_FSIZE, (80, 80))

        status, stderr = run_program(self.input, self.output, preexec_fn=limit_fsize)
        self.assertGreater(
            status, 0, f"expected clean non-zero exit (not signal termination), got {status}. {stderr}"
        )

    def test_ignores_foreign_inherited_child(self):
        self.input.write_text(CONFIG + "TASK 1 A 1 10\n", encoding="utf-8")
        self.output.unlink(missing_ok=True)
        launcher = (
            "import os, sys, time\n"
            "pid = os.fork()\n"
            "if pid == 0:\n"
            "    time.sleep(0.05)\n"
            "    os._exit(0)\n"
            "os.execv(sys.argv[1], [sys.argv[1], sys.argv[2], sys.argv[3]])\n"
        )
        with subprocess.Popen(
            [sys.executable, "-c", launcher, str(BIN), str(self.input), str(self.output)],
            start_new_session=True,
            stderr=subprocess.PIPE,
            text=True,
        ) as proc:
            try:
                _, stderr = proc.communicate(timeout=15)
            except subprocess.TimeoutExpired:
                os.killpg(proc.pid, signal.SIGKILL)
                _, stderr = proc.communicate()
                raise AssertionError(f"timed out with inherited child: {stderr}") from None
            self.assertEqual(proc.returncode, 0, stderr)

        errors = verify(self.input, self.output)
        self.assertFalse(errors, "\n".join(errors[:10]))
        text = self.output.read_text(encoding="utf-8")
        self.assertNotIn("UNKNOWN", text)


if __name__ == "__main__":
    if not sys.platform.startswith("linux") or not os.access(BIN, os.X_OK):
        sys.exit("Build shared_buffer with make on Linux before running this suite.")
    unittest.main(verbosity=2)
