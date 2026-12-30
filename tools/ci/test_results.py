#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# One table of the JUnit reports the Catch2 programs left in the jobs of a run, with what failed and the slowest cases:
# in the log, on the page of the run ($GITHUB_STEP_SUMMARY) and, for the failed cases, as messages there
#
#   tools/ci/test_results.py catch2-*.xml
import os
import sys
import xml.etree.ElementTree as ET

table, failed, slowest = [], [], []
for path in sorted(sys.argv[1:]):
    job = os.path.basename(path)[len("catch2-"):-len(".xml")]
    try:
        entries = list(ET.parse(path).iter("testcase"))
    except ET.ParseError:   # Catch2 writes the report at the end
        table.append(f"| {job} | the program did not end | | | |")
        failed.append((job, "the program did not end", "It left no report: see the log of its job."))
        continue
    cases = {}   # a case has one entry per section
    for entry in entries:
        case = cases.setdefault(entry.get("name").split("/")[0], {"seconds": 0.0, "errors": [], "skipped": False})
        case["seconds"] += float(entry.get("time"))
        skipped = entry.find("skipped")
        case["skipped"] = case["skipped"] or skipped is not None
        if skipped is None or "!mayfail" not in skipped.get("message", ""):   # so Catch2 marks a known failure
            case["errors"] += [e.text.strip() for e in entry if e.tag in ("failure", "error")]
    bad = [name for name, case in cases.items() if case["errors"]]
    skipped = sum(case["skipped"] and not case["errors"] for case in cases.values())
    table.append(f"| {job} | {len(cases) - len(bad) - skipped} | {len(bad)} | {skipped} | "
                 f"{sum(case['seconds'] for case in cases.values()):.0f} s |")
    failed += [(job, name, "\n\n".join(cases[name]["errors"])[:2000]) for name in bad]
    slowest += [(case["seconds"], name, job) for name, case in cases.items()]

page = ["## Catch2 tests", "", "| Job | Passed | Failed | Skipped or known to fail | Time |", "|---|---|---|---|---|"] + table
for job, name, text in failed:
    page += ["", f"**{job}: {name}**", "", "```", text, "```"]
page += ["", "Slowest: " + ", ".join(f"{name} ({job}) {seconds:.0f} s"
                                     for seconds, name, job in sorted(slowest, reverse=True)[:10])]
print("\n".join(page))
if "GITHUB_STEP_SUMMARY" in os.environ:
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
        f.write("\n".join(page) + "\n")
for job, name, text in failed[:10]:   # GitHub shows ten of a step
    print(f"::error title={job}::" + f"{name}\n{text}".replace("%", "%25").replace("\n", "%0A"))
