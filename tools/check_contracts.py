#!/usr/bin/env python3
"""Validate development metadata; fixture evidence never qualifies product contracts."""
import argparse
import hashlib
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
EXPECTED = {f"{prefix}{n:02}" for prefix, count in (("H", 30), ("D", 22),
                                                ("P", 17), ("C", 10))
            for n in range(1, count + 1)}
STATUSES = {"NOT RUN", "PASS", "FAIL", "GATED", "DEFERRED", "DEVIATION"}
ARCHIVE = "docs/archive/2026-11-s0"
MAPS = {"H": f"{ARCHIVE}/harness-features.md", "D": f"{ARCHIVE}/durability-contracts.md",
        "P": f"{ARCHIVE}/provider-contracts.md", "C": f"{ARCHIVE}/context-boundary.md"}
SHA256 = re.compile(r"[0-9a-f]{64}")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def local_path(root, relative):
    require(isinstance(relative, str) and relative, "Missing relative path")
    require(not Path(relative).is_absolute(), "Absolute evidence path")
    path = (root / relative).resolve()
    require(path.is_relative_to(root.resolve()), "Path escapes project")
    require(path.is_file(), f"Missing file: {relative}")
    return path


def hashed_files(items, root):
    require(isinstance(items, list) and items, "Missing hashed files")
    for item in items:
        require(isinstance(item, dict), "Invalid file record")
        path = local_path(root, item.get("path"))
        digest = item.get("sha256")
        require(isinstance(digest, str) and SHA256.fullmatch(digest), "Invalid SHA-256")
        require(path.stat().st_size <= 64 * 1024 * 1024, "Evidence file exceeds 64 MiB")
        require(hashlib.sha256(path.read_bytes()).hexdigest() == digest,
                f"Hash mismatch: {item['path']}")


def validate_evidence(data, root):
    require(isinstance(data, dict) and data.get("version") == 1, "Evidence version")
    require(data.get("status") in STATUSES, "Invalid evidence status")
    require(data.get("scope") in ("qualification_fixture", "product_contract"), "Evidence scope")
    require(isinstance(data.get("reason"), str) and data["reason"].strip(), "Evidence reason")
    if data["status"] != "PASS":
        return
    hashed_files(data.get("sources"), root)
    hashed_files(data.get("binaries"), root)
    hashed_files(data.get("artifacts"), root)
    command = data.get("command")
    require(isinstance(command, list) and command and
            all(isinstance(value, str) and value for value in command), "Evidence command")
    require(isinstance(data.get("host"), str) and data["host"].strip(), "Evidence host")
    toolchain = data.get("toolchain")
    require(isinstance(toolchain, dict) and
            all(isinstance(toolchain.get(key), str) and toolchain[key].strip()
                for key in ("compiler", "version")) and
            isinstance(toolchain.get("flags"), list) and
            all(isinstance(flag, str) for flag in toolchain["flags"]), "Evidence toolchain")
    for name in ("workload_sha256", "dependencies_sha256"):
        require(isinstance(data.get(name), str) and SHA256.fullmatch(data[name]), name)
    require(type(data.get("samples")) is int and data["samples"] > 0, "Evidence samples")
    for name in ("durability_policy", "failure_model"):
        require(isinstance(data.get(name), str) and data[name].strip(), name)
    cleanup = data.get("teardown")
    require(isinstance(cleanup, dict) and cleanup.get("status") in ("cleaned", "not-required")
            and cleanup.get("resources") == [], "Unresolved teardown")
    require(isinstance(data.get("contract_ids"), list) and
            all(value in EXPECTED for value in data["contract_ids"]), "Evidence contract IDs")
    if data["scope"] == "product_contract":
        require(data["contract_ids"], "Product evidence must identify contracts")


def validate_registry(data, root):
    require(isinstance(data, dict) and data.get("version") == 1, "Registry version")
    pin = json.loads((root / "reference/pi.lock.json").read_text())["commit"]
    require(data.get("reference_commit") == pin, "Reference commit mismatch")
    rows = data.get("contracts")
    require(isinstance(rows, list), "Missing contracts")
    ids = [row.get("id") if isinstance(row, dict) else None for row in rows]
    require(len(ids) == len(EXPECTED) and len(set(ids)) == len(ids)
            and set(ids) == EXPECTED, "Expected all 79 unique mapped contract IDs")
    catalog = (root / ARCHIVE / "acceptance-catalog.md").read_text()
    cases = set(re.findall(r"^\| (A\d{2}) \|", catalog, re.MULTILINE))
    for row in rows:
        id_ = row["id"]
        require(isinstance(row.get("title"), str) and row["title"].strip(), f"{id_}: title")
        require(row.get("stage") in {f"S{n}" for n in range(11)}, f"{id_}: stage")
        require(row.get("disposition") in ("required", "decision-required", "deferred",
                                           "deviation"), f"{id_}: disposition")
        require(row.get("status") in STATUSES, f"{id_}: status")
        linked = row.get("cases")
        require(isinstance(linked, list) and all(case in cases for case in linked)
                and len(linked) == len(set(linked)), f"{id_}: case IDs")
        citation = row.get("citation", {})
        require(citation.get("path") == MAPS[id_[0]], f"{id_}: map citation")
        lines = local_path(root, citation["path"]).read_text().splitlines()
        line = citation.get("line")
        require(type(line) is int and 1 <= line <= len(lines), f"{id_}: citation line")
        require(re.search(rf"\b{re.escape(id_)}\b", lines[line - 1]), f"{id_}: citation drift")
        evidence = row.get("evidence")
        require(isinstance(evidence, list), f"{id_}: evidence list")
        accepted = False
        for relative in evidence:
            result = json.loads(local_path(root, relative).read_text())
            validate_evidence(result, root)
            accepted |= (result["status"] == "PASS" and result["scope"] == "product_contract"
                         and id_ in result["contract_ids"])
        require(row["status"] != "PASS" or accepted, f"{id_}: no passing product evidence")
        if row["status"] in ("DEFERRED", "DEVIATION"):
            require(row.get("decision"), f"{id_}: missing reviewed decision")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    if args.evidence:
        validate_evidence(json.loads(args.evidence.read_text()), ROOT)
        print("PASS: evidence metadata and hashes validated (not a test execution)")
    else:
        data = json.loads((ROOT / "contracts/registry.json").read_text())
        validate_registry(data, ROOT)
        passed = sum(row["status"] == "PASS" for row in data["contracts"])
        print(f"PASS: 79 mapped IDs; {passed} production contracts have accepted PASS evidence")


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, KeyError, TypeError) as error:
        raise SystemExit(f"FAIL: {error}")
