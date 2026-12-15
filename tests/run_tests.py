#!/usr/bin/env python3
"""Automated test suite for shared_buffer."""

import os
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

from verify import verify


ROOT = Path(__file__).resolve().parent.parent
BIN = ROOT / "shared_buffer"


def run_case(name, content, repeats=1, timeout=15):
    with tempfile.TemporaryDirectory() as tmp:
        in_path = Path(tmp) / "input.txt"
        out_path = Path(tmp) / "output.csv"
        in_path.write_text(content, encoding="utf-8")

        for i in range(repeats):
            out_path.unlink(missing_ok=True)
            with subprocess.Popen(
                [str(BIN), str(in_path), str(out_path)],
                start_new_session=True,
                stderr=subprocess.PIPE,
                text=True,
            ) as proc:
                try:
                    _, stderr = proc.communicate(timeout=timeout)
                except subprocess.TimeoutExpired:
                    os.killpg(proc.pid, signal.SIGKILL)
                    _, stderr = proc.communicate()
                    raise AssertionError(
                        f"[{name} run {i+1}] timed out after {timeout}s: {stderr}"
                    ) from None
                if proc.returncode != 0:
                    raise AssertionError(
                        f"[{name} run {i+1}] exited {proc.returncode}: {stderr}"
                    )
            errs = verify(str(in_path), str(out_path))
            if errs:
                raise AssertionError(
                    f"[{name} run {i+1}] verification failed:\n" + "\n".join(errs[:10])
                )
    print(f"PASS: {name} (x{repeats})")


def main():
    if not BIN.exists():
        print(f"Binary not found: {BIN}. Run `make` first.", file=sys.stderr)
        sys.exit(1)

    # 1. Spec example
    run_case(
        "spec_example",
        """
CONFIG 3 1 1 1 1

DELAY CA1 100 50

TASK 7 A 1 10
TASK 3 B 1 20
TASK 5 A 1 30
""",
        repeats=3,
    )

    # 2. Capacity boundary: K=6, A fills 5 slots while CA1 sleeps 300ms; B must still use 6th slot
    run_case(
        "capacity_boundary_no_block_b",
        """
CONFIG 6 2 1 1 1
DELAY CA1 300 20
DELAY PB1 50 0
DELAY CB1 80 10
TASK 1 A 1 1
TASK 2 A 1 2
TASK 3 A 1 3
TASK 4 A 2 4
TASK 5 A 2 5
TASK 6 A 2 6
TASK 7 B 1 100
TASK 8 B 1 200
""",
        repeats=3,
    )

    # 3. Zero tasks total
    run_case(
        "zero_tasks_all",
        """
CONFIG 2 3 2 4 2
DELAY PA1 20 0
DELAY CB2 10 10
""",
        repeats=5,
    )

    # 4. Only A tasks (B has 0 tasks)
    run_case(
        "zero_tasks_b_only",
        """
CONFIG 4 2 2 2 2
TASK 10 A 1 -1000
TASK 20 A 2 0
TASK 30 A 1 1000
""",
        repeats=5,
    )

    # 5. Only B tasks (A has 0 tasks)
    run_case(
        "zero_tasks_a_only",
        """
CONFIG 2 2 2 2 2
TASK 11 B 1 -500
TASK 12 B 2 500
TASK 13 B 1 123
""",
        repeats=5,
    )

    # 6. Minimum capacity K=2, max actors 8x8x8x8, 100 tasks, zero delay stress test (50 runs)
    lines = ["CONFIG 2 8 8 8 8"]
    for i in range(1, 101):
        ttype = "A" if i % 2 == 1 else "B"
        prod = ((i - 1) % 8) + 1
        val = ((i * 37) % 2001) - 1000
        lines.append(f"TASK {i} {ttype} {prod} {val}")
    run_case("stress_k2_max_actors_100tasks_zero_delay", "\n".join(lines) + "\n", repeats=50)

    # 7. Max capacity K=32, mixed delays, 100 tasks
    lines = [
        "CONFIG 32 4 4 4 4",
        "DELAY PA1 10 5",
        "DELAY PB2 5 5",
        "DELAY CA1 20 10",
        "DELAY CB3 15 8",
    ]
    for i in range(1, 101):
        ttype = "A" if i <= 70 else "B"
        prod = ((i - 1) % 4) + 1
        val = i - 50
        lines.append(f"TASK {1000 + i} {ttype} {prod} {val}")
    run_case("k32_skewed_ab_mixed_delays", "\n".join(lines) + "\n", repeats=5)

    print("ALL TESTS PASSED!")


if __name__ == "__main__":
    main()
