#!/usr/bin/env python3
"""Preview an ordered layout. Add --apply to move only those windows."""

import argparse
import json
import subprocess
import sys


def call(operation, **arguments):
    # No shell interpolation. Python preserves integer window generations.
    process = subprocess.run(
        ["ssg", "api", "call", operation, "-"],
        input=json.dumps(arguments),
        text=True,
        capture_output=True,
    )
    if not process.stdout:
        sys.exit(process.stderr.strip() or "SSG did not return a result")
    result = json.loads(process.stdout)
    if process.returncode:
        # A partial apply has changes to inspect. Never silently repeat it.
        print(json.dumps(result), file=sys.stderr)
        sys.exit(process.returncode)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("apps", nargs="+", help="bundle IDs in left-to-right order")
    parser.add_argument("--screen", required=True, type=int, help="screen ID from ssg space")
    parser.add_argument("--gap", type=int, default=10)
    parser.add_argument("--region", choices=("full", "left", "right", "top", "bottom"), default="full")
    parser.add_argument("--layout", choices=("grid", "master-stack"), default="grid")
    parser.add_argument("--task", help="save a named restore point before moving windows")
    parser.add_argument("--apply", action="store_true", help="commit the checked layout")
    args = parser.parse_args()

    if args.task and not args.apply:
        parser.error("--task requires --apply")
    snapshot = call("space")
    refs = []
    for app in args.apps:
        matches = [w for w in snapshot["windows"] if w.get("app") == app]
        if len(matches) != 1:
            sys.exit(f"Expected one window for {app}, found {len(matches)}")
        if "blocked" in matches[0]:
            sys.exit(f"{app} is {matches[0]['blocked']}")
        refs.append(matches[0]["ref"])

    plan = call("tile", screen=args.screen, revision=snapshot["revision"],
                targets=refs, gap=args.gap, region=args.region, layout=args.layout)
    if not args.apply:
        print(json.dumps(plan, indent=2))
        return
    if snapshot["paused"]:
        sys.exit("SSG is paused. No windows were moved.")

    if args.task:
        call("save", name=args.task)
        plan["task"] = args.task
        print(f"Preview restore with ssg restore {args.task}", file=sys.stderr)
    result = call("apply", **plan, dry_run=False)
    print(json.dumps(result, indent=2))
    for ref, target in zip(refs, plan["frames"]):
        expected = dict(ref=ref, screen=args.screen, visible=True,
                        frame={key: target[key] for key in ("x", "y", "w", "h")})
        if args.task:
            call("wait", condition="ready", quiet_ms=150, **expected)
        call("verify", **expected)


if __name__ == "__main__":
    main()
