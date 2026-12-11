#!/usr/bin/env python3
"""Checks that the specification is consistent with itself. Needs PyYAML.

It does not test any implementation.
"""
import json
import re
import sys
from pathlib import Path

import yaml

ROOT = Path(__file__).parent


def load(path):
    return yaml.safe_load(path.read_text(encoding="utf-8"))


def main():
    spec = load(ROOT / "nmnw.yaml")
    rules = load(ROOT / "rules.yaml")
    problems = []
    covered = set()
    seen = set()
    count = 0

    version = tuple(map(int, spec["version"].split(".")))
    limits = spec["limits"]

    for name, numbers in spec["enums"].items():
        if len(set(numbers.values())) != len(numbers):
            problems.append(f"enum {name}: a number is used twice")

    for path in sorted((ROOT / "cases").glob("*.yaml")):
        document = load(path)
        for case in document["cases"]:
            count += 1
            case_id = case.get("id", "?")
            where = f"{path.name}: {case_id}"
            if case_id in seen:
                problems.append(f"{where}: duplicate id")
            seen.add(case_id)
            if case.get("rule") not in rules:
                problems.append(f"{where}: unknown rule {case.get('rule')}")
            covered.add(case.get("rule"))
            since = tuple(map(int, str(case.get("since", "1.0")).split(".")))
            if since > version:
                problems.append(f"{where}: since is newer than the spec")

            if document["kind"] == "topic":
                template = spec["topics"]["paths"][case["name"]]["path"]
                relative = template.format(device=case["device"], resource=case.get("resource"))
                prefix = ""
                if case["namespace"]:
                    prefix = spec["topics"]["prefix"].format(**case)
                if prefix + relative != case["topic"]:
                    problems.append(f"{where}: topic does not match the template")
                fits = len(case["topic"].encode()) <= limits["topic_bytes"]
                if fits != case.get("valid", True):
                    problems.append(f"{where}: valid does not match the topic length")

            if document["kind"] == "name":
                if case["what"] == "namespace":
                    pattern = spec["names"]["namespace_pattern"]
                    valid = case["input"] == "" or re.fullmatch(pattern, case["input"]) is not None
                else:
                    text = case["input"]
                    valid = (
                        0 < len(text.encode()) <= limits["name_bytes"]
                        and not any(c in spec["names"]["forbidden_chars"] for c in text)
                        and not any(ord(c) < spec["names"]["forbid_control_below"] for c in text)
                        and not (case["what"] == "device"
                                 and text in spec["names"]["reserved_device_addresses"])
                    )
                if valid != case["valid"]:
                    problems.append(f"{where}: valid does not match the rules in nmnw.yaml")

            if document["kind"] == "behaviour":
                given = case.get("given")
                if given and given not in document["resources"]:
                    problems.append(f"{where}: unknown resource {given}")
                payload = case["when"].get("receive", {}).get("payload", "")
                if payload.startswith("{"):
                    json.loads(payload)

    for rule_id, rule in rules.items():
        if rule["level"] != "MAY" and rule_id not in covered:
            problems.append(f"{rule_id}: no case")

    for problem in problems:
        print(problem)
    print(f"spec {spec['version']}: {len(rules)} rules, {count} cases, {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
