"""Exercise the actual CLI and example against a private, simulated desktop.

For independent schema checks run with jsonschema installed, e.g.
uv run --with jsonschema src/cli/agent_test.py build/debug/ssg
"""

import json
import os
from pathlib import Path
import pty
import select
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
import unittest

try:
    from jsonschema import Draft202012Validator
except ImportError:
    Draft202012Validator = None

SSG = Path("build/debug/ssg").absolute()
EXAMPLE = Path(__file__).resolve().parents[2] / "examples/space.py"


class Desktop(socketserver.StreamRequestHandler):
    def handle(self):
        for line in self.rfile:
            request = json.loads(line)
            state = self.server.state
            if request["method"] == "state":
                result = state
            elif request["method"] == "apply":
                plan = request["params"]
                result = dict(complete=True, dry_run=plan.get("dry_run", False), changes=[],
                              revision=state["revision"])
                if not result["dry_run"]:
                    self.server.writes.append(plan)
                    for frame in plan["frames"]:
                        window = next(w for w in state["windows"] if w["id"] == frame["id"])
                        target = {k: frame[k] for k in ("x", "y", "w", "h")}
                        window["frame"] = target.copy()
                        status = getattr(self.server, "outcome", "settled")
                        change = dict(id=frame["id"], generation=frame["generation"], status=status,
                                      action="resize", target=target)
                        if status == "timeout":
                            result["complete"] = False
                        else:
                            if status == "adjusted":
                                window["frame"]["w"] -= 2
                            change["actual"] = window["frame"]
                        result["changes"].append(change)
                    state["revision"] += 1
            else:
                raise AssertionError(request)
            response = dict(jsonrpc="2.0", id=request["id"], result=result)
            self.wfile.write((json.dumps(response) + "\n").encode())


class AgentCLI(unittest.TestCase):
    def setUp(self):
        # Keep socket paths short even under macOS's deeply nested TMPDIR.
        directory = tempfile.TemporaryDirectory(dir="/tmp")
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name).resolve()
        self.socket = str(self.path / "test.sock")
        self.env = dict(os.environ, HOME=str(self.path), SSG_SOCKET=self.socket, PATH=str(SSG.parent) + os.pathsep + os.environ["PATH"])

    def command(self, *args, status=0, stdin=None):
        process = subprocess.run(args, input=stdin, text=True, capture_output=True, env=self.env,
                                 cwd=self.path, timeout=10)
        self.assertEqual(process.returncode, status, process)
        return process.stdout if status == 0 or "--json" in args or "api" in args else process.stderr

    def skill_home(self):
        home = self.path / "home"
        home.mkdir()
        for key in ("CODEX_HOME", "CLAUDE_CONFIG_DIR", "PI_CODING_AGENT_DIR", "XDG_CONFIG_HOME"):
            self.env.pop(key, None)
        self.env.update(HOME=str(home), PATH=str(self.path))
        return home

    def test_task_help(self):
        main = self.command(SSG, "--help")
        for task in ("space", "tile", "apply", "wait", "verify", "save", "restore", "forget"):
            help_text = self.command(SSG, task, "--help")
            self.assertIn(help_text.splitlines()[0], main)
            self.assertIn(f"ssg api describe {task}", help_text)
            self.assertEqual(help_text, self.command(SSG, task, "-h"))

    def test_task_arguments(self):
        for args in [("tile", "screen=1", "targets=2", "1@7"),
                     ("tile", "screen=1", "3@4", "also=2", "screen=2", "5@6"),
                     ("verify", "42@1", "frame=1,2,3"),
                     ("verify", "42@1", "frame=1,2,3,4x"),
                     ("wait", "frame", "42@1", "frame=1,2,3,4", "quiet_ms=1"),
                     ("wait", "settled", "quiet_ms=200", "timeout_ms=200"),
                     ("wait", "settled", "timeout_ms=90"),
                     ("restore", "--apply")]:
            error = json.loads(self.command(SSG, *args, "--json", status=2))
            self.assertEqual(error["error"]["data"]["code"], "invalid_params")

        invalid = dict(focus=dict(id=1, generation=0))
        for args in (("apply", "-"), ("api", "call", "apply", "-")):
            error = json.loads(self.command(SSG, *args, "--json", status=2, stdin=json.dumps(invalid)))
            self.assertEqual(error["error"]["data"]["code"], "invalid_params")

    def test_skill_selectors(self):
        home = self.skill_home()

        def skill(*args, status=0):
            return json.loads(self.command(SSG, "skill", *args, "--json", status=status))

        for args in [(), ("--auto", "--all"), ("--all", "codex"), ("claude", "unknown")]:
            error = skill("install", *args, status=2)
            self.assertEqual(error["error"]["data"]["code"], "invalid_params")
        self.assertEqual(skill("install", "--auto")["targets"], [])
        preview = skill("install", "--all", "--dry-run")["targets"]
        self.assertFalse(list(home.iterdir()))
        paths = {item["path"] for item in preview}
        self.assertEqual(len(paths), len(preview))
        self.assertIn(str(home / ".claude/skills/ssg/SKILL.md"), paths)
        self.assertIn(str(home / ".agents/skills/ssg/SKILL.md"), paths)
        self.assertTrue(all(Path(path).is_relative_to(home) for path in paths))
        installed = skill("install", "--all")["targets"]
        self.assertEqual({str(p) for p in home.rglob("SKILL.md")}, paths)
        self.assertTrue(all(item["action"] == "install" for item in installed))
        self.assertTrue(all(item["action"] == "none" for item in skill("install", "--all")["targets"]))
        skill("remove", "--all")
        self.assertFalse(list(home.rglob("SKILL.md")))
        project = skill("install", "--all", "--project")["targets"]
        self.assertEqual({Path(t["path"]) for t in project}, set(self.path.rglob("SKILL.md")))
        self.assertIn(self.path / ".agents/skills/ssg/SKILL.md", set(self.path.rglob("SKILL.md")))
        self.assertFalse(list(home.rglob("SKILL.md")))
        skill("remove", "--all", "--project")
        self.assertFalse(list(self.path.rglob("SKILL.md")))

    def test_skill_picker(self):
        home = self.skill_home()
        for binary in ("codex", "agy", "pi"):
            (self.path / binary).touch(mode=0o700)
        (home / ".claude").mkdir()
        automatic = json.loads(self.command(SSG, "skill", "install", "--auto", "--dry-run", "--json"))
        self.assertEqual([t["target"] for t in automatic["targets"]], ["shared", "claude"])
        self.assertEqual(set(automatic["targets"][0]["detected"]), {"codex", "agy", "pi"})

        def pick(keys):
            # A real tty exercises prompt detection, line editing and cancellation.
            master, slave = pty.openpty()
            try:
                with subprocess.Popen([SSG, "skill", "install"], stdin=slave, stdout=slave, stderr=slave,
                                      env=self.env, cwd=self.path) as process:
                    try:
                        self.assertTrue(select.select([master], [], [], 5)[0])
                        output = os.read(master, 4096)
                        os.write(master, keys)
                        deadline = time.monotonic() + 5
                        while process.poll() is None:
                            self.assertLess(time.monotonic(), deadline, output)
                            if select.select([master], [], [], 0.05)[0]:
                                output += os.read(master, 4096)
                        self.assertEqual(process.returncode, 0, output)
                        return output
                    finally:
                        if process.poll() is None:
                            process.kill()
            finally:
                os.close(slave)
                os.close(master)

        self.assertIn(b"SSG skill", pick(b"q\n"))
        pick(b"\x04")
        self.assertFalse(list(home.rglob("SKILL.md")))
        pick(b"codex unknown\n2\n")
        self.assertEqual(list(home.rglob("SKILL.md")), [home / ".claude/skills/ssg/SKILL.md"])
        pick(b"codex, agy pi\n")
        self.assertEqual(len(list(home.rglob("SKILL.md"))), 2)
        self.command(SSG, "skill", "remove", "shared", "claude")
        pick(b"\n")
        self.assertEqual(len(list(home.rglob("SKILL.md"))), 2)
        pick(b"list\nall\n")
        report = json.loads(self.command(SSG, "skill", "status", "--all", "--json"))
        self.assertTrue(all(t["state"] == "current" for t in report["targets"]))

    def test_wait_resync(self):
        class Updates(socketserver.StreamRequestHandler):
            def handle(self):
                request = json.loads(self.rfile.readline())
                self.server.calls.append(request["params"]["channel"])

                def emit(**message):
                    self.wfile.write((json.dumps(dict(jsonrpc="2.0", **message)) + "\n").encode())

                def event(seq, **fields):
                    emit(method="event", params=dict(type="delta", seq=seq, revision=900+seq, **fields))

                frame = dict(x=0, y=0, w=200, h=150)
                window = dict(id=42, generation=7, frame=frame, focused=True, standard=True)
                focus = dict(id=42, generation=7)
                emit(id=request["id"], result=dict(type="snapshot", seq=0, revision=900,
                     windows=[window], screens=[dict(id=2, frame=frame, visible=frame)], focus=focus))
                if len(self.server.calls) == 1:
                    event(2, focus=focus)  # lost seq 1, initial quiet interval is invalid
                    return
                event(1, focus=dict(id=0, generation=0))
                event(2, windows=dict(removed=[], upsert=[dict(window, focused=False, frame=dict(frame, x=10))]))
                event(3, focus=focus)
                event(4, windows=dict(removed=[], upsert=[dict(id=42, generation=7, frame=dict(frame, x=11),
                                                               standard=True)]))
                self.rfile.readline()

        server = socketserver.UnixStreamServer(self.socket, Updates)
        server.calls = []
        self.addCleanup(server.server_close)
        thread = threading.Thread(target=server.serve_forever, args=(0.05,), daemon=True)
        thread.start()
        self.addCleanup(thread.join)
        self.addCleanup(server.shutdown)
        result = json.loads(self.command(SSG, "wait", "42@7", "--focused", "--visible", "screen=2",
                                         "quiet_ms=30", "timeout_ms=1500", "--json"))
        self.assertEqual(result["resyncs"], 1)
        self.assertEqual(result["seq"], 4)
        self.assertEqual(result["actual"]["frame"]["x"], 11)
        self.assertEqual(server.calls, ["all", "all"])

        server.calls.clear()
        settled = json.loads(self.command(SSG, "wait", "settled", "quiet_ms=30", "--json"))
        self.assertEqual(settled["resyncs"], 1)
        self.assertEqual(settled["revision"], 904)

    def test_restore_readbacks(self):
        area = dict(x=0, y=0, w=1000, h=900)
        original = dict(area, w=800)
        window = dict(id=42, generation=7, frame=original, standard=True)
        server = socketserver.UnixStreamServer(self.socket, Desktop)
        server.state = dict(revision=20, paused=False, screens=[dict(id=1, frame=area, visible=area)], windows=[window])
        server.writes = []
        self.addCleanup(server.server_close)
        thread = threading.Thread(target=server.serve_forever, args=(0.05,), daemon=True)
        thread.start()
        self.addCleanup(thread.join)
        self.addCleanup(server.shutdown)

        def cli(*args, status=0, data=None):
            return json.loads(self.command(SSG, *args, "--json", status=status,
                                           stdin=json.dumps(data) if data is not None else None))

        plan = cli("tile", "screen=1", "42@7", "region=left")
        cli("save", "resize")
        cli("apply", "--task", "resize", "-", data=plan)
        server.outcome = "adjusted"
        report = cli("restore", "resize", "--apply", status=1)
        self.assertEqual(report["changes"][0]["actual"]["w"], 798)
        server.outcome = "settled"
        self.assertTrue(cli("restore", "resize", "--apply")["complete"])
        self.assertEqual(window["frame"], original)

        # The OS can land a move after reporting a timeout. Never infer its owner.
        server.outcome = "timeout"
        before = cli("save", "late")
        plan = cli("tile", "screen=1", "42@7", "region=left")
        receipt = cli("apply", "--task", "late", "-", data=plan, status=1)
        report = cli("restore", "late", "--apply", status=1)
        self.assertEqual(report["skipped"], [dict(ref="42@7", reason="apply_incomplete")])
        self.assertEqual(cli("restore", "late", status=1)["skipped"], report["skipped"])
        one = cli("api", "call", "restore", "-", status=1, data=dict(before=before, after=receipt))
        self.assertEqual(one["skipped"], report["skipped"])
        self.assertEqual(window["frame"]["w"], 500)
        cli("forget", "late")

    def test_space(self):
        area = dict(x=-1729, y=33, w=1729, h=1084)
        windows = [dict(id=i, app=app, generation=2**64-i, frame=area, standard=True, title="private")
                   for i, app in enumerate(("editor", "browser", "other"), 1)]
        server = socketserver.UnixStreamServer(self.socket, Desktop)
        server.writes = []
        server.state = dict(revision=901, paused=False, screens=[dict(id=1, frame=area, visible=area)], windows=windows)
        self.addCleanup(server.server_close)
        thread = threading.Thread(target=server.serve_forever, args=(0.05,), daemon=True)
        thread.start()
        self.addCleanup(thread.join)
        self.addCleanup(server.shutdown)

        # Transient zero-size and out-of-range windows cannot be restored.
        windows[2]["frame"] = dict(area, w=0)
        before = json.loads(self.command(SSG, "api", "call", "save"))
        self.assertNotIn("private", json.dumps(before))
        self.assertEqual(len(before["windows"]), 2)
        windows[2]["frame"] = dict(area, x=-100001)
        self.assertEqual(before, json.loads(self.command(SSG, "save", "--json")))
        windows[2]["frame"] = area
        before["windows"][0]["ref"] = f"001@00{2**64-1}"
        example = [sys.executable, EXAMPLE, "--screen", "1", "editor", "browser"]
        snapshot = json.loads(self.command(SSG, "space", "--json"))
        self.assertEqual(snapshot, json.loads(self.command(SSG, "api", "call", "space")))
        self.assertNotIn("private", self.command(SSG, "space"))
        refs = [w["ref"] for w in snapshot["windows"][:2]]
        plan = json.loads(self.command(*example))
        direct = self.command(SSG, "tile", "screen=1", "revision=901", *refs, "gap=10", "--json")
        self.assertEqual(plan, json.loads(direct))
        self.assertEqual(plan["revision"], 901)
        self.assertEqual([f["generation"] for f in plan["frames"]], [2**64-1, 2**64-2])
        self.assertEqual([f["w"] for f in plan["frames"]], [850, 849])
        saved = self.path / "saved plan.json"
        saved.write_text(direct)
        preview = self.command(SSG, "api", "call", "apply", "@" + str(saved))
        self.assertTrue(json.loads(preview)["dry_run"])
        self.assertEqual(preview, self.command(SSG, "api", "call", "apply", "-", stdin=direct))
        server.state["paused"] = True
        self.assertIn("paused", self.command(*example, "--apply", status=1))
        self.assertFalse(server.writes)
        server.state["paused"] = False
        self.assertTrue(json.loads(self.command(*example, "--apply"))["complete"])
        self.assertEqual(server.writes, [dict(plan, dry_run=False)])
        self.assertEqual(windows[2]["frame"], area)
        stale = self.command(SSG, "tile", "screen=1", "revision=901", *refs, "--json", status=1)
        self.assertEqual(json.loads(stale)["error"]["data"]["code"], "stale_revision")

        # A resized app can return a different frame. Compare with its actual
        # readback, and never reuse a window id after a generation change.
        receipt = dict(revision=901, dry_run=False, complete=True, changes=[])
        windows[0]["frame"]["w"] -= 3
        for w, frame in zip(windows, plan["frames"]):
            target = {k: frame[k] for k in ("x", "y", "w", "h")}
            receipt["changes"].append(dict(id=w["id"], generation=w["generation"], action="resize",
                                           status="adjusted" if w["id"] == 1 else "settled",
                                           target=target, actual=w["frame"]))
        windows[1]["generation"] = 8
        args = dict(before=before, after=receipt, dry_run=False)
        # The other display is new and can change Desktops without invalidating screen 1.
        other = dict(x=0, y=0, w=1920, h=1080)
        server.state["screens"].append(dict(id=2, space=17, frame=other, visible=other))
        server.state["screens"][0]["space"] = 99
        preview = json.loads(self.command(SSG, "api", "call", "restore", "-", status=1,
                                          stdin=json.dumps(dict(args, dry_run=True))))
        self.assertEqual(preview["skipped"][0]["reason"], "display_changed")
        server.state["screens"][0].pop("space")
        result = json.loads(self.command(SSG, "api", "call", "restore", "-", status=1, stdin=json.dumps(args)))
        self.assertEqual(result["skipped"], [dict(ref=refs[1], reason="unavailable")])
        self.assertEqual(len(server.writes), 2)
        self.assertEqual(server.writes[-1]["revision"], 902)
        self.assertEqual(server.writes[-1]["frames"], [dict(area, id=1, generation=2**64-1)])
        self.assertEqual(windows[0]["frame"], area)
        self.assertEqual(windows[1]["frame"]["w"], 849)

    @unittest.skipUnless(sys.platform == "darwin", "production daemon runs on macOS")
    def test_task_lifecycle(self):
        # Production SSG client, socket, daemon, Lua and reducer. Only the
        # operating system (two displays and three windows) is simulated.
        fixture = SSG.parent / "src/daemon/ssg_daemon_tests"
        with subprocess.Popen([fixture, "--no-intro"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              text=True, env=dict(self.env, SSG_TEST_DESKTOP="1")) as daemon:
            try:
                self.assertTrue(select.select([daemon.stdout], [], [], 8)[0])
                line = daemon.stdout.readline().strip()
                self.assertTrue(line.startswith("SSG_SOCKET=/tmp/ssg-desktop."), line)
                self.env["SSG_SOCKET"] = line.partition("=")[2]

                def cli(*args, status=0, data=None):
                    return json.loads(self.command(SSG, *args, "--json", status=status,
                                                   stdin=json.dumps(data) if data is not None else None))

                def api(operation, status=0, **kwargs):
                    return cli("api", "call", operation, "-", status=status, data=kwargs)

                initial = cli("space")
                self.assertEqual(initial, api("space"))
                self.assertEqual(len(initial["screens"]), 2)
                a, b, c = [w["ref"] for w in initial["windows"]]
                self.assertTrue(initial["windows"][0]["focused"])
                self.assertIn(cli("wait", "window", "app=com.example.Window")["ref"], (a, b, c))
                before = cli("save")
                self.assertEqual(before, api("save"))
                self.assertEqual(before["focus"], a)
                plan = cli("tile", "screen=6", a, b, "gap=10", "weights=3,2", "screen=5", c, f"focus={b}")
                self.assertEqual(plan, api("tile", screen=6, targets=[a, b], weights=[3, 2], gap=10,
                                           also=[dict(screen=5, targets=[c])], focus=b))
                self.assertEqual([f["w"] for f in plan["frames"]], [1019, 680, 1280])
                self.assertEqual(initial, cli("space"))
                after = cli("apply", "-", data=plan)
                self.assertTrue(after["complete"])
                self.assertEqual(api("wait", ref=b, condition="focus")["ref"], b)
                self.assertEqual(cli("wait", "settled", "quiet_ms=20")["revision"], cli("space")["revision"])
                frame = {k: plan["frames"][1][k] for k in ("x", "y", "w", "h")}
                self.assertEqual(api("wait", ref=b, condition="frame", frame=frame)["actual"], frame)
                self.assertEqual(cli("wait", "settled", b, "quiet_ms=20")["actual"], frame)
                checked = cli("verify", b, "--focused", "--visible", "screen=6", "frame=-690,43,680,1064")
                self.assertEqual(checked, api("verify", ref=b, focused=True, visible=True, screen=6, frame=frame))
                self.assertTrue(checked["complete"])
                self.assertEqual(api("verify", status=1, ref=b, screen=5)["mismatches"], ["screen"])
                self.assertTrue(cli("verify", b, "frame=-689,43,680,1064", "tolerance=1")["complete"])
                self.assertEqual(cli("verify", b, "frame=-689,43,680,1064", status=1)["mismatches"], ["frame"])
                self.assertTrue(api("restore", before=before, after=after)["dry_run"])
                self.assertTrue(cli("verify", b, "--focused")["complete"])
                saved = self.path / "before.json"
                saved.write_text(json.dumps(before))
                restored = cli("restore", saved, "-", "--apply", data=after)
                self.assertTrue(restored["complete"])
                self.assertEqual(initial, cli("space"))

                # Named steps span independent CLI processes and may mix API and direct calls.
                self.assertEqual(cli("save", "review"), before)
                self.assertEqual(api("save", name="review", status=1)["error"]["data"]["code"], "task_exists")
                self.assertTrue(cli("apply", "--task", "review", "-", data=plan)["complete"])
                self.assertTrue(cli("wait", b, "--focused", "--visible", "screen=6", "quiet_ms=20")["complete"])
                self.assertTrue(api("wait", condition="ready", ref=b, frame=frame, quiet_ms=15)["complete"])
                self.assertEqual(cli("verify", b, "--unobscured", "min_visible=10", "point=-500,80",
                                     status=1)["mismatches"], ["unobscured", "point", "min_visible"])
                self.assertEqual(api("verify", ref=b, revision=initial["revision"],
                                     status=1)["error"]["data"]["code"], "stale_revision")
                step = api("tile", screen=5, targets=[b, a, c], layout="master-stack", focus=c)
                self.assertEqual(step, cli("tile", "screen=5", b, a, c, "layout=master-stack", f"focus={c}"))
                self.assertTrue(api("apply", **step, task="review", dry_run=False)["complete"])
                self.assertTrue(api("restore", name="review")["dry_run"])
                self.assertTrue(cli("restore", "review", "--apply")["complete"])
                self.assertEqual(initial, cli("space"))
                self.assertEqual(cli("restore", "review", status=1)["error"]["data"]["code"], "no_task")
                api("save", name="empty")
                self.assertEqual(cli("forget", "empty"), {"forgotten": "empty"})
                self.assertEqual(initial, cli("space"))

                # Refuse to adopt a user move as a later task step. Tolerance is opt-in.
                cli("save", "edited")
                single = cli("tile", "screen=6", a, "region=right")
                self.assertTrue(cli("apply", "--task", "edited", "-", data=single)["complete"])
                target = single["frames"][0]
                api("window.frame", ref=a, x=target["x"]+1, **{k: target[k] for k in ("y", "w", "h")})
                newer = cli("tile", "screen=5", a)
                refused = api("apply", task="edited", dry_run=False, status=1, **newer)
                self.assertEqual(refused["error"]["data"]["code"], "frame_changed")
                report = cli("restore", "edited", "--apply", status=1)
                self.assertEqual(report["skipped"], [dict(ref=a, reason="frame_changed")])
                self.assertTrue(api("restore", name="edited", tolerance=1, dry_run=False)["complete"])
                self.assertEqual(initial, cli("space"))

                # Simulate losing the CLI after sending a step but before its receipt.
                cli("save", "interrupted")
                cli("apply", "--task", "interrupted", "-", data=single)
                journal = self.path / ".ssg-tasks" / "interrupted.json"
                self.assertEqual(journal.stat().st_mode & 0o777, 0o600)
                journal.write_text(json.dumps(dict(json.loads(journal.read_text()), pending=True)))
                self.assertEqual(api("apply", task="interrupted", **newer, status=1)["error"]["data"]["code"],
                                 "interrupted_task")
                self.assertTrue(cli("restore", "interrupted", "--apply", status=1)["interrupted"])
                self.assertEqual(initial, cli("space"))
                api("forget", name="interrupted")

                unknown = cli("wait", "frame", "101@999", "frame=40,60,600,420", status=1)
                self.assertEqual(unknown["error"]["data"]["code"], "stale_window")
                # The layout revision does not change when a user switches focus.
                # Never restore the earlier focus using the revision alone.
                api("window.focus", ref=c)
                after = api("apply", **plan, dry_run=False)
                self.assertEqual(after["previous_focus"]["id"], 103)
                report = api("restore", before=before, after=after, dry_run=False, status=1)
                self.assertEqual(report["skipped"], [dict(ref=b, reason="focus_changed_before_apply")])
                self.assertTrue(api("verify", ref=b, focused=True)["complete"])
                api("window.focus", ref=a)
                self.assertEqual(initial, cli("space"))

                # A previous restore may have completed focus before losing the CLI.
                api("save", name="returned")
                api("apply", task="returned", focus=plan["focus"], dry_run=False)
                api("window.focus", ref=a)
                recovered = api("restore", name="returned", dry_run=False)
                self.assertTrue(recovered["complete"])
                self.assertEqual(recovered["changes"], [])
                self.assertEqual(initial, cli("space"))

                # Simulate a user moving one of the task windows and switching focus.
                after = api("apply", **plan, dry_run=False)
                api("window.frame", ref=a, x=100, y=60, w=800, h=500)
                api("window.focus", ref=c)
                result = api("restore", status=1, before=before, after=after, dry_run=False)
                self.assertFalse(result["complete"])
                self.assertEqual({r["reason"] for r in result["skipped"]}, {"frame_changed", "focus_changed"})
                self.assertTrue(api("verify", ref=c, focused=True)["complete"])
                self.assertEqual(api("verify", ref=a)["actual"]["frame"]["x"], 100)
                self.assertTrue(api("verify", ref=b, frame=initial["windows"][1]["frame"])["complete"])
                for key, value in (("session", "other"), ("revision", 1), ("displays", 1)):
                    bad = dict(before, **{key: value})
                    error = api("restore", status=1, before=bad, after=after, dry_run=False)
                    self.assertEqual(error["error"]["data"]["code"], "stale_" + key)
            finally:
                daemon.stdin.close()
                daemon.wait(timeout=5)
                self.assertEqual(daemon.returncode, 0, daemon.stdout.read())

    @unittest.skipUnless(Draft202012Validator, "install jsonschema for independent schema validation")
    def test_published_schemas(self):
        # No socket exists here. Only valid calls should try to connect (exit 3).
        operations = json.loads(self.command(SSG, "api", "list"))["operations"]
        schemas = {}
        for op in operations:
            name = op["name"]
            schema = json.loads(self.command(SSG, "api", "describe", name))["inputSchema"]
            Draft202012Validator.check_schema(schema)
            schemas[name] = Draft202012Validator(schema)

        def check(name, args, valid):
            with self.subTest(operation=name, args=args):
                self.assertEqual(schemas[name].is_valid(args), valid)
                self.command(SSG, "api", "call", name, json.dumps(args), status=3 if valid else 2)

        frame = dict(x=-100000, y=0, w=1, h=100000)
        for name, extra in [("window.focus", {}), ("window.frame", frame), ("wait", {"condition": "focus"})]:
            for identity in [dict(id=1), dict(id=1, generation=2), dict(ref="1@2")]:
                check(name, dict(extra, **identity), True)
            for bad in [{}, dict(ref="1"), dict(ref="1@2", id=1), dict(ref="1@2", generation=2),
                        dict(id=1, generation=2, ref="1@2")]:
                check(name, dict(extra, **bad), False)
        check("wait", dict(condition="settled", quiet_ms=20), True)
        check("wait", dict(condition="settled", ref="1@2", quiet_ms=0), False)
        check("wait", dict(condition="window", app="editor", new=True), True)
        check("wait", dict(condition="focus", app="editor"), False)
        check("wait", dict(condition="frame", ref="1@2"), False)
        check("wait", dict(condition="frame", ref="1@2", frame=frame), True)
        check("verify", dict(ref="1@2", tolerance=1), False)
        check("verify", dict(ref="1@2", frame=frame, tolerance=1, focused=True), True)
        check("wait", dict(condition="ready", ref="1@2", screen=2, visible=True, quiet_ms=10), True)
        check("wait", dict(condition="ready", ref="1@2", tolerance=1), False)
        check("wait", dict(condition="ready", id=1), False)
        check("wait", dict(condition="ready", ref="1@2", point=dict(x=10, y=12)), False)
        check("tile", dict(screen=1, targets=["1@2", "3@4"], weights=[0.6, 0.4]), False)
        check("verify", dict(ref="1@2", point={"x": -200, "y": 50}, min_visible=100, revision=21), True)
        check("verify", dict(ref="1@2", min_visible=101), False)
        check("tile", dict(screen=1, targets=["1@2"], layout="master-stack", region="right"), True)
        check("tile", dict(screen=1, targets=["1@2"], region="unknown"), False)
        check("tile", dict(screen=1, targets=["1@2"], layout="master-stack", cols=1), False)
        check("apply", dict(task="review", focus=dict(id=1)), False)
        check("apply", dict(task="review", frames=[dict(frame, id=1)]), False)
        check("apply", dict(task="review", focus=dict(id=1, generation=2)), True)
        check("restore", dict(name="review", tolerance=1), True)
        check("save", dict(name="../test"), False)
        check("save", dict(name="test_123"), True)
        check("restore", dict(before={}, after={}), False)
        check("apply", {}, False)
        check("apply", dict(frames=[]), False)
        check("apply", dict(frames=[], focus=dict(id=1)), True)
        check("apply", dict(frames=[dict(frame, id=1, w=0)]), False)
        check("window.frame", dict(frame, id=1, x=-100001), False)
        check("summon", dict(app=""), False)
        for ref in ("4294967296@1", "1@18446744073709551616", "1@1\n"):
            check("verify", dict(ref=ref), False)
        check("verify", dict(ref="004294967295@018446744073709551615"), True)
        check("tile", dict(screen=1, targets=["app=\n"]), False)
        check("tile", dict(screen=1, targets=["42"]), False)
        check("tile", dict(screen=1, targets=["1@2", "app=editor"]), True)


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        SSG = Path(sys.argv.pop(1)).absolute()
    unittest.main()
