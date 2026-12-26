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


def check_identity(case, spec, types):
    """Works each identity case out from the data and rules, and compares."""
    pattern = spec["names"]["software_id_pattern"]
    what = case["what"]
    if what == "software_id":
        valid = re.fullmatch(pattern, case["input"]) is not None
        return None if valid == case["valid"] else "valid does not match the pattern"
    if what == "status":
        document = case["document"]
        valid = "address" in document and "online" in document
        if "host" in document:
            valid = valid and document["host"] != document["address"] and "software" not in document
            valid = valid and "target" not in document
        kind = document.get("kind")
        valid = valid and (kind is None or kind in spec["documents"]["status"]["kinds"])
        valid = valid and ("target" in document) == (kind == "service")
        if "asleep" in document:
            valid = valid and document["online"] and document["asleep"].get("ttl_s", 1) > 0
        if "software" in document:
            valid = valid and re.fullmatch(pattern, document["software"]["id"]) is not None
        return None if valid == case["valid"] else "valid does not match the status rules"
    if what in ("info", "telemetry"):
        required = spec["documents"]["info" if what == "info" else "telemetry_system"].get("required", {})
        valid = set(required) <= set(case["document"])
        return None if valid == case["valid"] else "valid does not match nmnw.yaml"
    if what == "presence":
        document, asleep = case["document"], case["document"].get("asleep")
        if not document["online"]:
            shows = "offline"
        elif asleep is not None:
            limit = spec["timing"]["offline_after_ttls"] * asleep.get("ttl_s", float("inf"))
            passed = case["now"] - asleep.get("since", case["received"])
            shows = "asleep" if passed < limit else "offline"
        elif document.get("target", {}).get("reachable", True):
            shows = "online"
        else:
            shows = "target_unreachable"
        return None if shows == case["shows"] else f"shows does not match: {shows}"
    if what == "tree":
        nodes = case["nodes"]

        def parent_of(address):
            node = nodes[address]
            return node.get("host") or node.get("via", {}).get("gateway")

        reachable = nodes[case["ask"]]["online"]
        current, seen, depth = case["ask"], {case["ask"]}, 0
        while depth < spec["tree"]["max_depth"]:
            above = parent_of(current)
            if above is None or above not in nodes or above in seen:
                break
            reachable = reachable and nodes[above]["online"]
            seen.add(above)
            current, depth = above, depth + 1
        if parent_of(case["ask"]) != case["parent"]:
            return "parent does not match"
        return None if reachable == case["reachable"] else "reachable does not match"
    if what == "type":
        have = set(case["resources"])
        valid = True
        for name in case["types"]:
            definition = types["types"].get(name)
            if definition is None:
                continue
            valid = valid and set(definition.get("required", {})) <= have
            if "any_of" in definition:
                valid = valid and bool(set(definition["any_of"]) & have)
        return None if valid == case["valid"] else "valid does not match types.yaml"
    if what == "behaviour":
        return None if case.get("when") and case.get("then") else "needs when and then"
    return f"unknown what: {what}"


def main():
    spec = load(ROOT / "nmnw.yaml")
    rules = load(ROOT / "rules.yaml")
    problems = []
    covered = set()
    seen = set()
    count = 0

    types = load(ROOT / "types.yaml")
    for type_name, definition in types["types"].items():
        for group in ("required", "any_of", "optional"):
            for resource, shape in definition.get(group, {}).items():
                if shape["kind"] != "action" and shape["type"] not in spec["enums"]["type"]:
                    problems.append(f"types.yaml: {type_name}: {resource} has an unknown value type")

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
                relative = template.format(device=case["device"], resource=case.get("resource"),
                                           caller=case.get("caller"))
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

            if document["kind"] == "identity":
                problem = check_identity(case, spec, types)
                if problem:
                    problems.append(f"{where}: {problem}")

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
