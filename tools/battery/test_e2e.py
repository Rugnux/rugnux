# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only

"""Tests of e2e.py's comparisons, no data and no run needed: `python3 test_e2e.py` (gemmi, numpy, h5py)."""
import os
import sys
import tempfile
import unittest
from unittest import mock

import gemmi
import numpy as np

import e2e

LIMITS = {"key_relative": 1e-3, "keys": {"LOOSE": 0.1}, "ignore": ["PEAK_"]}


def write_mtz(path, scale=1.0, drop=0, sg="P 21 21 21"):
    hkl = gemmi.make_miller_array(gemmi.UnitCell(40, 50, 60, 90, 90, 90), gemmi.SpaceGroup("P 21 21 21"), 3.0)
    hkl = hkl[:len(hkl) - drop]
    mtz = gemmi.Mtz(with_base=True)
    mtz.spacegroup = gemmi.SpaceGroup(sg)
    mtz.set_cell_for_all(gemmi.UnitCell(40, 50, 60, 90, 90, 90))
    mtz.add_dataset("d")
    for name, kind in (("IMEAN", "J"), ("SIGIMEAN", "Q"), ("FreeR_flag", "I")):
        mtz.add_column(name, kind)
    n = np.arange(len(hkl))
    i = 100.0 + (n * 37) % 91
    i[5] *= scale
    mtz.set_data(np.column_stack([hkl, i, np.full(len(hkl), 2.0), n % 20]).astype(np.float32))
    mtz.write_to_file(path)


class Limits(unittest.TestCase):
    def test_equal(self):
        self.assertTrue(e2e.within("P 21 21 21", {"value": "P 21 21 21"})[0])
        self.assertFalse(e2e.within("P 21 21 2", {"value": "P 21 21 21"})[0])

    def test_every_number_of_a_line_is_held(self):
        spec = {"value": "40.00 50.00 60.00", "tol": 0.02}
        self.assertEqual(e2e.within("40.01 50.00 60.00", spec), (True, 0.5))
        self.assertFalse(e2e.within("40.00 50.00 60.03", spec)[0])
        self.assertFalse(e2e.within("40.00 50.00", spec)[0])

    def test_a_missing_value_fails(self):
        for spec in ({"value": 1}, {"value": 1, "tol": 5}, {"min": 0}, {"max": 9}):
            self.assertFalse(e2e.within(None, spec)[0])
            self.assertFalse(e2e.within("NONE", spec)[0])

    def test_known_defect_does_not_fail_the_run(self):
        self.assertEqual(e2e.failed({"cli": [{"ok": False, "known_defect": "x"}]}), [])
        self.assertEqual(len(e2e.failed({"cli": [{"ok": False}]})), 1)

    def test_the_manifests(self):
        """Every limit can fail: a tolerance above 0, a value that is there."""
        for which in e2e.SETS:
            for name, step in e2e.load(which)["steps"].items():
                for spec in list(step["right"].values()) + list(step.get("blessed", {}).values()):
                    self.assertTrue({"min", "max"} & set(spec) or spec["value"] not in (None, ""), (which, name))
                    self.assertGreater(spec.get("tol", 1), 0, (which, name))


class Parity(unittest.TestCase):
    def test_keys(self):
        a = {"ISA": "38.54", "SG": "P 21", "LOOSE": "1.00", "DATE": "x"}
        self.assertEqual(e2e.keys_apart(a, dict(a, DATE="y"), LIMITS), "NONE")
        self.assertEqual(e2e.keys_apart(a, dict(a, ISA="38.55"), LIMITS), "NONE")     # the last digit
        self.assertIn("ISA", e2e.keys_apart(a, dict(a, ISA="38.64"), LIMITS))
        self.assertEqual(e2e.keys_apart(a, dict(a, LOOSE="1.08"), LIMITS), "NONE")
        self.assertEqual(e2e.keys_apart(a, dict(a, PEAK_01="x"), LIMITS), "NONE")
        self.assertIn("SG", e2e.keys_apart(a, dict(a, SG="P 2"), LIMITS))
        self.assertIn("SG", e2e.keys_apart(a, {k: v for k, v in a.items() if k != "SG"}, LIMITS))

    def test_merges(self):
        with tempfile.TemporaryDirectory() as d:
            paths = [os.path.join(d, x) for x in ("a.mtz", "b.mtz", "c.mtz")]
            write_mtz(paths[0])
            write_mtz(paths[1], scale=1.05)
            write_mtz(paths[2], drop=3)
            same = e2e.merges_apart(paths[0], paths[0])
            self.assertEqual((same["reflections_apart"], same["i_over_sigma_apart"], same["cc"]), (0, 0, 1))
            self.assertGreater(e2e.merges_apart(paths[0], paths[1])["i_over_sigma_apart"], 1)
            self.assertEqual(e2e.merges_apart(paths[0], paths[2])["reflections_apart"], 3)


class CommandLine(unittest.TestCase):
    @unittest.skipIf(os.name == "nt", "the program is a script")
    def test_the_right_message_and_then_a_hang_fails(self):
        case = {"name": "no_input", "args": [], "fails": True, "says": "Usage: rugnux", "writes": [], "bare": True}
        for ending, ok in (("sys.exit(1)", True), ("time.sleep(30)", False)):
            with tempfile.TemporaryDirectory() as d, mock.patch.object(e2e, "load", return_value=dict(e2e.load(), cli=[case])):
                program = os.path.join(d, "program")
                with open(program, "w") as f:
                    f.write(f"#!{sys.executable}\nimport sys, time\nprint('Usage: rugnux', flush=True)\n{ending}\n")
                os.chmod(program, 0o700)
                self.assertEqual(e2e.run_cli(program, d, "none", [], 2)[0]["ok"], ok)


class Files(unittest.TestCase):
    def test_a_shelx_file_with_other_intensities_fails(self):
        with tempfile.TemporaryDirectory() as d:
            write_mtz(os.path.join(d, "p.mtz"))
            mtz = gemmi.read_mtz_file(os.path.join(d, "p.mtz"))
            f = np.sqrt(mtz.column_with_label("IMEAN").array)
            data = np.column_stack([mtz.array, f, 0.1 * f])
            mtz.add_column("F", "F")
            mtz.add_column("SIGF", "Q")
            mtz.set_data(data)
            mtz.write_to_file(os.path.join(d, "p.mtz"))
            with open(os.path.join(d, "p.cif"), "w") as cif:
                cif.write(gemmi.MtzToCif().write_cif_to_string(mtz))
            rep = {"UNIT_CELL_CONSTANTS": "40 50 60 90 90 90", "EXPERIMENT_TYPE": "STILLS",
                   "SPACE_GROUP_NAME": "P 21 21 21", "UNIQUE_REFLECTIONS": str(mtz.nreflections),
                   "INCLUDE_RESOLUTION_RANGE": f"40 {mtz.resolution_high()}"}
            i = mtz.column_with_label("IMEAN").array
            for values, right in ((i, True), (i[::-1], False), (i * 0, False)):
                with open(os.path.join(d, "p.hkl"), "w") as hkl:
                    for h, x in zip(mtz.make_miller_array(), values):
                        hkl.write("%4d%4d%4d%8.2f%8.2f\n" % (*h, x, 2))
                    hkl.write("%4d%4d%4d%8.2f%8.2f\n" % (0, 0, 0, 0, 0))
                with np.errstate(invalid="ignore"):
                    self.assertEqual(e2e.file_problems(d, rep) == [], right)


if __name__ == "__main__":
    unittest.main()
