#!/usr/bin/env python3
"""S0 MC/DC evidence evaluator.

Pure parsing and evaluation: this module never compiles, runs, or spawns a
process. tools/mcdc.sh produces the llvm-cov export; this script decides
whether the report is complete MC/DC evidence.

A decision is complete only when every condition has an independence pair in
the report. A missing mcdc_records section, a non-boolean condition vector, or
a decision count below the declaration is invalid evidence, never a pass.

Exit codes: 0 PASS, 1 FAIL (incomplete or invalid evidence), 2 GATED (a
required tool is unavailable; the caller reports why).

Usage: python3 -I tools/toolchain.py --export FILE --out DIR
                                     [--context FILE] [--expected-decisions N]
       python3 -I tools/toolchain.py --gate REASON --out DIR
"""
import argparse
import json
import os
import platform
import sys
from typing import NamedTuple

PASS, FAIL, GATED = "PASS", "FAIL", "GATED"
EXIT = {PASS: 0, FAIL: 1, GATED: 2}


class InvalidEvidence(Exception):
    """The coverage document is missing required MC/DC structure."""


class Decision(NamedTuple):
    file: str
    line: int
    column: int
    independence: list

    @property
    def conditions(self):
        return len(self.independence)

    @property
    def covered_conditions(self):
        return sum(self.independence)

    @property
    def complete(self):
        return all(self.independence)


def parse_report(payload):
    """Extract every MC/DC decision from an llvm-cov export document.

    Record layout, verified against LLVM 21 export JSON:
    [line_start, col_start, line_end, col_end, executed,
     independence_pairs, false_covered, true_covered, sentinel,
     [condition_independence...]]
    """
    if not isinstance(payload, dict):
        raise InvalidEvidence("export payload is not an object")
    data = payload.get("data")
    if not isinstance(data, list) or not data or not isinstance(data[0], dict):
        raise InvalidEvidence("export payload has no data entries")
    files = data[0].get("files")
    if not isinstance(files, list) or not files:
        raise InvalidEvidence("export payload has no files")

    decisions = []
    for entry in files:
        if not isinstance(entry, dict):
            raise InvalidEvidence("file entry is not an object")
        name = entry.get("filename")
        if not isinstance(name, str) or not name:
            raise InvalidEvidence("file entry missing filename")
        records = entry.get("mcdc_records")
        # A build claiming MC/DC but emitting no records is invalid evidence,
        # not a zero-decision pass.
        if records is None:
            raise InvalidEvidence(f"{name}: no mcdc_records section")
        if not isinstance(records, list):
            raise InvalidEvidence(f"{name}: mcdc_records is not a list")
        for record in records:
            if not isinstance(record, list) or len(record) < 10:
                raise InvalidEvidence(f"{name}: malformed mcdc record {record!r}")
            vector = record[9]
            if not isinstance(vector, list) or not vector:
                raise InvalidEvidence(f"{name}: record has no condition vector")
            if not all(isinstance(c, bool) for c in vector):
                raise InvalidEvidence(
                    f"{name}: condition vector must be booleans, got {vector!r}")
            decisions.append(Decision(name, int(record[0]), int(record[1]),
                                      list(vector)))
    return decisions


def evaluate(decisions, expected_decisions=None):
    """Return (status, reasons) for the MC/DC gate."""
    if not decisions:
        return FAIL, ["no MC/DC decisions found; denominator cannot be empty"]
    reasons = []
    if expected_decisions is not None and len(decisions) != expected_decisions:
        reasons.append(
            f"decision count {len(decisions)} != expected {expected_decisions}; "
            "coverage denominator cannot shrink silently")
    for d in decisions:
        if not d.complete:
            missing = [i for i, c in enumerate(d.independence) if not c]
            reasons.append(
                f"{os.path.basename(d.file)}:{d.line}:{d.column}: condition "
                f"independence missing for indexes {missing} "
                f"({d.covered_conditions}/{d.conditions} conditions covered); "
                "reachable critical condition is not independently covered")
    return (FAIL, reasons) if reasons else (PASS, [])


def read_context(path):
    """Read the shell-written key=value record; keep every value verbatim."""
    if not path:
        return {}
    context = {}
    with open(path, encoding="utf-8") as fh:
        for line in fh:
            line = line.rstrip("\n")
            if not line or "=" not in line:
                continue
            key, value = line.split("=", 1)
            context[key] = value
    return context


def write_summary(out_dir, summary):
    os.makedirs(out_dir, exist_ok=True)
    path = os.path.join(out_dir, "summary.json")
    with open(path, "w", encoding="utf-8") as fh:
        json.dump(summary, fh, indent=2, sort_keys=True)
        fh.write("\n")
    return path


def emit(out_dir, status, reasons, detail):
    summary = {
        "status": status,
        "reasons": reasons,
        "host": {"platform": platform.platform(), "machine": platform.machine()},
        **detail,
    }
    path = write_summary(out_dir, summary)
    if status == PASS:
        print(f"{PASS}: {detail.get('decisions_evaluated', 0)} decisions, "
              f"{detail.get('conditions_covered', 0)}/"
              f"{detail.get('conditions_detected', 0)} conditions "
              "independently covered")
    else:
        print(f"{status}: {reasons[0] if reasons else 'gate not satisfied'}")
        for reason in reasons[1:]:
            print(f"  - {reason}")
    print(f"evidence: {path}")
    return EXIT[status]


def evaluate_export(args, out_dir):
    try:
        with open(args.export, encoding="utf-8") as fh:
            payload = json.load(fh)
        decisions = parse_report(payload)
    except (OSError, json.JSONDecodeError, InvalidEvidence) as exc:
        return emit(out_dir, FAIL, [f"invalid coverage evidence: {exc}"],
                    {"decisions_evaluated": 0, "conditions_detected": 0,
                     "conditions_covered": 0, "decisions": [],
                     "context": read_context(args.context),
                     "artifacts": {"export_json": os.path.abspath(args.export)}})

    status, reasons = evaluate(decisions, args.expected_decisions or None)
    return emit(out_dir, status, reasons, {
        "decisions_evaluated": len(decisions),
        "decisions_expected": args.expected_decisions or None,
        "conditions_detected": sum(d.conditions for d in decisions),
        "conditions_covered": sum(d.covered_conditions for d in decisions),
        "decisions": [dict(file=os.path.basename(d.file), line=d.line,
                           column=d.column, conditions=d.conditions,
                           independence=d.independence) for d in decisions],
        "context": read_context(args.context),
        "artifacts": {"export_json": os.path.abspath(args.export)},
    })


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", required=True, help="evidence directory")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--export", help="llvm-cov export JSON to evaluate")
    mode.add_argument("--gate", help="record a GATED result with this reason")
    parser.add_argument("--context", help="shell-written key=value context")
    parser.add_argument("--expected-decisions", type=int, default=0,
                        help="declared decision count; 0 means unchecked")
    args = parser.parse_args(argv)

    if args.expected_decisions < 0:
        parser.error("--expected-decisions must be >= 0")

    out_dir = os.path.abspath(args.out)
    if args.gate is not None:
        return emit(out_dir, GATED, [args.gate], {"context": {}})
    return evaluate_export(args, out_dir)


if __name__ == "__main__":
    sys.exit(main())
