#!/usr/bin/env python3
"""Unit tests for tests/verify.py (positive and negative regression cases)."""

import tempfile
import unittest
from pathlib import Path

from verify import EXPECTED_HEADER, verify


HEADER = ",".join(EXPECTED_HEADER)


class VerifySelfTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)

    def _run_verify(self, inp_data, out_data):
        inp = self.dir / "in.txt"
        out = self.dir / "out.csv"
        if isinstance(inp_data, bytes):
            inp.write_bytes(inp_data)
        else:
            inp.write_text(inp_data, encoding="utf-8")
        if isinstance(out_data, bytes):
            out.write_bytes(out_data)
        else:
            out.write_text(out_data, encoding="utf-8")
        return verify(str(inp), str(out))

    def _csv(self, rows, eol="\n"):
        return HEADER + eol + "".join(f"{i},{r}{eol}" for i, r in enumerate(rows, start=1))

    def test_accepts_crlf_and_leading_zeros(self):
        inp = f"CONFIG {'0' * 5000}3 1 1 1 1\n"
        rows = [
            "REAP,PA1,101,-,-,-,-,0",
            "REAP,PB1,102,-,-,-,-,0",
            "REAP,CA1,103,-,-,-,-,0",
            "REAP,CB1,104,-,-,-,-,0",
        ]
        self.assertEqual(self._run_verify(inp, self._csv(rows, eol="\r\n")), [])

    def test_accepts_negative_sentinel_and_parent(self):
        inp = "CONFIG 3 2 1 2 1\nTASK 7 A 2 10\n"
        rows = [
            "REQ_PUT,PARENT,100,-1,A,-,-,-",
            "PUT,PARENT,100,-1,A,1,0,-",
            "REQ_GET,CA1,201,-,A,-,-,-",
            "GET,CA1,201,-1,A,0,0,-",
            "REAP,CA1,201,-,-,-,-,0",
            "REQ_PUT,PA2,102,7,A,-,-,-",
            "PUT,PA2,102,7,A,1,0,-",
            "PUT,PARENT,100,-2,A,2,0,-",
            "REQ_GET,CA2,202,-,A,-,-,-",
            "GET,CA2,202,7,A,1,0,-",
            "DONE,CA2,202,7,A,-,-,21",
            "REQ_GET,CA2,202,-,A,-,-,-",
            "GET,CA2,202,-2,A,0,0,-",
            "PUT,PARENT,100,-3,B,0,1,-",
            "REQ_GET,CB1,203,-,B,-,-,-",
            "GET,CB1,203,-3,B,0,0,-",
            "REAP,PA1,101,-,-,-,-,0",
            "REAP,PA2,102,-,-,-,-,0",
            "REAP,PB1,103,-,-,-,-,0",
            "REAP,CA2,202,-,-,-,-,0",
            "REAP,CB1,203,-,-,-,-,0",
        ]
        self.assertEqual(self._run_verify(inp, self._csv(rows)), [])

    def test_rejects_protocol_violations(self):
        # 1. Duplicate REQ_PUT before PUT
        inp = "CONFIG 3 1 1 1 1\nTASK 1 A 1 1\nTASK 2 A 1 2\n"
        rows = [
            "REQ_PUT,PA1,101,1,A,-,-,-",
            "REQ_PUT,PA1,101,2,A,-,-,-",
            "PUT,PA1,101,1,A,1,0,-",
            "PUT,PA1,101,2,A,2,0,-",
            "REQ_GET,CA1,201,-,A,-,-,-",
            "GET,CA1,201,1,A,1,0,-",
            "DONE,CA1,201,1,A,-,-,3",
            "REQ_GET,CA1,201,-,A,-,-,-",
            "GET,CA1,201,2,A,0,0,-",
            "DONE,CA1,201,2,A,-,-,5",
            "REAP,PA1,101,-,-,-,-,0",
            "REAP,PB1,102,-,-,-,-,0",
            "REAP,CA1,201,-,-,-,-,0",
            "REAP,CB1,202,-,-,-,-,0",
        ]
        self.assertTrue(self._run_verify(inp, self._csv(rows)))

        # 2. Consumer GETs second task before DONE on first task
        rows2 = [
            "REQ_PUT,PA1,101,1,A,-,-,-",
            "PUT,PA1,101,1,A,1,0,-",
            "REQ_PUT,PA1,101,2,A,-,-,-",
            "PUT,PA1,101,2,A,2,0,-",
            "REQ_GET,CA1,201,-,A,-,-,-",
            "GET,CA1,201,1,A,1,0,-",
            "REQ_GET,CA1,201,-,A,-,-,-",
            "GET,CA1,201,2,A,0,0,-",
            "DONE,CA1,201,1,A,-,-,3",
            "DONE,CA1,201,2,A,-,-,5",
            "REAP,PA1,101,-,-,-,-,0",
            "REAP,PB1,102,-,-,-,-,0",
            "REAP,CA1,201,-,-,-,-,0",
            "REAP,CB1,202,-,-,-,-,0",
        ]
        self.assertTrue(self._run_verify(inp, self._csv(rows2)))

        # 3. Consumer REAPed while normal task is still buffered (no sentinel)
        inp3 = "CONFIG 3 1 1 2 1\nTASK 1 A 1 1\n"
        rows3 = [
            "REQ_PUT,PA1,101,1,A,-,-,-",
            "PUT,PA1,101,1,A,1,0,-",
            "REQ_GET,CA1,201,-,A,-,-,-",
            "REAP,CA1,201,-,-,-,-,0",
            "REQ_GET,CA2,202,-,A,-,-,-",
            "GET,CA2,202,1,A,0,0,-",
            "DONE,CA2,202,1,A,-,-,3",
            "REAP,PA1,101,-,-,-,-,0",
            "REAP,PB1,102,-,-,-,-,0",
            "REAP,CA2,202,-,-,-,-,0",
            "REAP,CB1,203,-,-,-,-,0",
        ]
        self.assertTrue(self._run_verify(inp3, self._csv(rows3)))

        # 4. Sentinel REQ_PUT type mismatch
        inp4 = "CONFIG 3 1 1 1 1\n"
        rows4 = [
            "REQ_PUT,PARENT,100,-1,B,-,-,-",
            "PUT,PARENT,100,-1,A,1,0,-",
            "REQ_GET,CA1,201,-,A,-,-,-",
            "GET,CA1,201,-1,A,0,0,-",
            "REAP,PA1,101,-,-,-,-,0",
            "REAP,PB1,102,-,-,-,-,0",
            "REAP,CA1,201,-,-,-,-,0",
            "REAP,CB1,202,-,-,-,-,0",
        ]
        self.assertTrue(self._run_verify(inp4, self._csv(rows4)))

    def test_rejects_corrupt_csv_and_bad_inputs_without_raising(self):
        good_inp = "CONFIG 2 1 1 1 1\n"
        good_rows = [
            "REAP,PA1,101,-,-,-,-,0",
            "REAP,PB1,102,-,-,-,-,0",
            "REAP,CA1,103,-,-,-,-,0",
            "REAP,CB1,104,-,-,-,-,0",
        ]
        # Vertical tab separator, unclosed quote, underscore digit, huge int, bad UTF-8
        self.assertTrue(self._run_verify(good_inp, self._csv(good_rows, eol="\x0b")))
        self.assertTrue(
            self._run_verify(good_inp, self._csv(good_rows[:-1] + ['REAP,CB1,104,-,-,-,-,"0']))
        )
        self.assertTrue(
            self._run_verify(good_inp, self._csv(good_rows[:-1] + ["REAP,CB1,1_04,-,-,-,-,0"]))
        )
        self.assertTrue(
            self._run_verify(good_inp, self._csv(good_rows[:-1] + [f"REAP,CB1,104,-,-,-,-,{'9'*5000}"]))
        )
        self.assertTrue(self._run_verify(good_inp, b"\xff\xfe\xfd"))

        # Invalid input files must return error list rather than passing or raising
        good_csv = self._csv(good_rows)
        for bad_inp in [
            "CONFIG 1 1 1 1 1\n",
            "CONFIG 2 1 1 1 1\nDELAY XX9 0 0\n",
            "CONFIG 2 1 1 1 1\nDELAY PA1 3001 0\n",
            "CONFIG 2 1 1 1 1\nUNKNOWN\n",
            "CONFIG 2\n",
            b"\xff\xfe",
        ]:
            with self.subTest(bad_inp=bad_inp):
                self.assertTrue(self._run_verify(bad_inp, good_csv))


if __name__ == "__main__":
    unittest.main(verbosity=2)
