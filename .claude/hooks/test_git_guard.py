#!/usr/bin/env python3
"""Pipe sample PreToolUse JSON through git-guard.py and check each verdict.

Run: python3 .claude/hooks/test_git_guard.py
Uses a scratch git repository holding an untracked VESTRA_DRAFT_9.md.
"""

import json
import os
import subprocess
import sys
import tempfile

HOOK = os.path.join(os.path.dirname(os.path.abspath(__file__)), "git-guard.py")

# (command, expected exit code)
CASES = [
    ("git status", 0),
    ("git add src/sema.cpp tests/CMakeLists.txt", 0),
    ("git add src include tests selfhost examples", 0),
    ("git add -A", 2),
    ("git add --all", 2),
    ("git add .", 2),
    ("git add -Av", 2),
    ("cd build && git add -A", 2),
    ("git -C . add -A", 2),
    ("git add VESTRA_DRAFT_9.md", 2),
    ("git add 'VESTRA_*.md'", 2),
    ("git add '*.md'", 2),
    ("git add HANDOFF.md", 0),
    ("git commit --no-verify -F /tmp/msg", 2),
    ("git commit -n -F /tmp/msg", 2),
    ("git commit -m 'sema: plain message'", 0),
    ("git commit -m 'codegen: lower `as` casts'", 2),
    ("git commit -am \"codegen: lower `as` casts\"", 2),
    ("git commit --message='x `y`'", 2),
    ("git commit -m 'sema: mention -n in text'", 0),
    ("git commit -F - <<'EOF'\ncodegen: lower `as` casts\n\ngit add -A in a body is text\nEOF", 0),
    ("git push", 0),
    ("git push origin main", 0),
    ("git push --force origin main", 2),
    ("git push -f", 2),
    ("git push --force-with-lease", 2),
    ("git push origin +main", 2),
    ("bash -lc 'git add -A'", 2),
    ("echo 'git add -A'", 0),
    ("grep -n 'git push --force' HANDOFF.md", 0),
    ("ctest --test-dir build/debug -j8 && git add tests/e2e/sema/x_ok.vst", 0),
]


def run(command, cwd):
    payload = json.dumps({"tool_name": "Bash", "tool_input": {"command": command}, "cwd": cwd})
    res = subprocess.run([sys.executable, HOOK], input=payload, capture_output=True, text=True)
    return res.returncode, res.stderr.strip()


def main():
    with tempfile.TemporaryDirectory() as repo:
        subprocess.run(["git", "init", "-q", repo], check=True)
        for name in ("VESTRA_DRAFT_9.md", "HANDOFF.md"):
            with open(os.path.join(repo, name), "w") as f:
                f.write("x\n")
        failures = 0
        for command, expected in CASES:
            code, err = run(command, repo)
            ok = code == expected
            failures += not ok
            print(f"{'ok  ' if ok else 'FAIL'} exit={code} want={expected}  {command.splitlines()[0]}")
            if not ok and err:
                print(f"     {err}")
        # Non-Bash tools pass through.
        res = subprocess.run([sys.executable, HOOK], input=json.dumps({"tool_name": "Edit", "tool_input": {}}),
                             capture_output=True, text=True)
        failures += res.returncode != 0
        print(f"{'ok  ' if res.returncode == 0 else 'FAIL'} non-Bash tool passes")
        print(f"{failures} failure(s)")
        return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
