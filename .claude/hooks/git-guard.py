#!/usr/bin/env python3
"""PreToolUse hook for Bash: enforce HANDOFF.md's standing git constraints.

Denies (exit 2, reason on stderr):
  - git add -A / --all / . / :/   (stage explicit paths only)
  - git add of anything that would pick up an untracked VESTRA_*.md
    (the user's spec drafts must never be swept into a commit)
  - --no-verify anywhere, and git commit -n
  - git push --force / -f / --force-with-lease / --force-if-includes / +refspec
  - git commit -m whose message holds a backtick (use git commit -F)

Reads the hook JSON on stdin ({"tool_name", "tool_input": {"command"}, "cwd"}).
Anything it cannot parse is allowed: the guard is a net, not a sandbox.
"""

import json
import os
import re
import shlex
import subprocess
import sys

SEPARATORS = {";", "&&", "||", "|", "&", "\n", "(", ")", "|&", ";;"}
SHELLS = {"sh", "bash", "zsh", "/bin/sh", "/bin/bash", "/bin/zsh"}
# git options that take a separate value before the subcommand.
GIT_VALUE_OPTS = {"-C", "-c", "--git-dir", "--work-tree", "--namespace", "--exec-path"}
DRAFT = re.compile(r"(^|/)VESTRA_[^/]*\.md$")


def strip_heredocs(command):
    """Drop heredoc bodies so their text isn't parsed as commands."""
    out, lines, i = [], command.split("\n"), 0
    while i < len(lines):
        line = lines[i]
        out.append(line)
        tags = re.findall(r"<<-?\s*(['\"]?)([A-Za-z_][A-Za-z0-9_]*)\1", line)
        i += 1
        for _, tag in tags:
            while i < len(lines) and lines[i].strip() != tag:
                i += 1
            i += 1  # the terminator
    return "\n".join(out)


def tokenize(command):
    # Newlines separate commands; inside a quoted string the " ; " stays in the word.
    text = strip_heredocs(command).replace("\\\n", " ").replace("\n", " ; ")
    lexer = shlex.shlex(text, posix=True, punctuation_chars=";&|()")
    lexer.whitespace_split = True
    lexer.commenters = "#"
    try:
        return list(lexer)
    except ValueError:
        return command.split()


def simple_commands(tokens):
    cmd = []
    for tok in tokens:
        if tok in SEPARATORS or (tok and set(tok) <= set(";&|()\n")):
            if cmd:
                yield cmd
            cmd = []
        else:
            cmd.append(tok)
    if cmd:
        yield cmd


def git_invocation(cmd):
    """Return (git_options, subcommand, args) or None; follows sh -c and env."""
    i = 0
    while i < len(cmd) and (re.match(r"^[A-Za-z_][A-Za-z0-9_]*=", cmd[i]) or cmd[i] in ("env", "command", "exec", "sudo", "time", "nice")):
        i += 1
    if i >= len(cmd):
        return None
    head = cmd[i]
    if os.path.basename(head) in {os.path.basename(s) for s in SHELLS}:
        for j in range(i + 1, len(cmd) - 1):
            if cmd[j].startswith("-") and "c" in cmd[j][1:]:
                return ("nested", cmd[j + 1])
        return None
    if os.path.basename(head) != "git":
        return None
    opts, j = [], i + 1
    while j < len(cmd) and cmd[j].startswith("-"):
        opts.append(cmd[j])
        if cmd[j] in GIT_VALUE_OPTS and j + 1 < len(cmd):
            opts.append(cmd[j + 1])
            j += 1
        j += 1
    if j >= len(cmd):
        return None
    return (opts, cmd[j], cmd[j + 1:])


def git_dir_for(base_cwd, opts):
    cwd = base_cwd
    for k, opt in enumerate(opts):
        if opt == "-C" and k + 1 < len(opts):
            cwd = os.path.join(cwd, opts[k + 1])
    return cwd


def untracked_drafts(cwd, pathspecs):
    """Untracked VESTRA_*.md files the pathspecs would stage."""
    if not pathspecs:
        return []
    try:
        res = subprocess.run(
            ["git", "ls-files", "--others", "--exclude-standard", "--", *pathspecs],
            cwd=cwd, capture_output=True, text=True, timeout=10,
        )
    except (OSError, subprocess.SubprocessError):
        return []
    return [p for p in res.stdout.splitlines() if DRAFT.search(p)]


# git commit short options that take a value (the rest of the cluster, or the next word).
COMMIT_VALUE_SHORTS = set("mFCct")
COMMIT_VALUE_LONGS = {"--message", "--file", "--reuse-message", "--reedit-message",
                      "--template", "--author", "--date", "--fixup", "--squash", "--cleanup"}


def parse_commit(args):
    """Return (messages given with -m/--message, whether -n was given)."""
    msgs, no_verify, i = [], False, 0
    while i < len(args):
        a = args[i]
        if a == "--":
            break
        if a.startswith("--"):
            name, eq, value = a.partition("=")
            if name in COMMIT_VALUE_LONGS:
                if not eq and i + 1 < len(args):
                    value = args[i + 1]; i += 1
                if name == "--message":
                    msgs.append(value)
        elif a.startswith("-") and len(a) > 1:
            for k, c in enumerate(a[1:], start=1):
                if c == "n":
                    no_verify = True
                if c in COMMIT_VALUE_SHORTS:
                    value = a[k + 1:]
                    if not value and i + 1 < len(args):
                        value = args[i + 1]; i += 1
                    if c == "m":
                        msgs.append(value)
                    break
        i += 1
    return msgs, no_verify


def short_flags(args):
    return {c for a in args if a.startswith("-") and not a.startswith("--") for c in a[1:]}


def check(command, cwd, depth=0):
    reasons = []
    for cmd in simple_commands(tokenize(command)):
        inv = git_invocation(cmd)
        if inv is None:
            continue
        if inv[0] == "nested":
            if depth < 3:
                reasons += check(inv[1], cwd, depth + 1)
            continue
        opts, sub, args = inv
        if "--no-verify" in args or "--no-verify" in opts:
            reasons.append("--no-verify is not allowed (HANDOFF, Standing constraints): fix what the hook reports instead.")
        if sub == "add":
            opt_args = [a for a in args if a.startswith("-") and a != "--"]
            paths = [a for a in args if not a.startswith("-")]
            if "--" in args:
                paths = args[args.index("--") + 1:]
            if "-A" in opt_args or "--all" in opt_args or "A" in short_flags(opt_args) or "--no-ignore-removal" in opt_args:
                reasons.append("git add -A/--all is not allowed: stage explicit paths (src include tests selfhost examples, or named files).")
            if any(p in (".", "./", ":/", ":", "*") for p in paths):
                reasons.append(f"git add {' '.join(paths)} sweeps in the whole tree: stage explicit paths. Untracked spec drafts must never be committed.")
            drafts = untracked_drafts(git_dir_for(cwd, opts), paths)
            if drafts:
                reasons.append("This git add would stage untracked spec drafts the user writes independently: " + ", ".join(drafts) + ". Leave them out.")
        elif sub == "commit":
            msgs, no_verify = parse_commit(args)
            if no_verify:
                reasons.append("git commit -n skips the hooks (it is --no-verify): not allowed.")
            if any("`" in m for m in msgs):
                reasons.append("The commit message holds backticks: write it to a file and use `git commit -F FILE` (or `-F -` with a quoted heredoc) so they survive.")
        elif sub == "push":
            flags = short_flags([a for a in args if a != "--"])
            if any(a in ("--force", "--force-with-lease", "--force-if-includes") or a.startswith("--force-with-lease=") for a in args) or "f" in flags:
                reasons.append("Force-push is not allowed (HANDOFF, Standing constraints).")
            elif any(a.startswith("+") for a in args if not a.startswith("-")):
                reasons.append("A +refspec force-pushes: not allowed (HANDOFF, Standing constraints).")
    return reasons


def main():
    try:
        data = json.load(sys.stdin)
    except (ValueError, OSError):
        return 0
    if data.get("tool_name") != "Bash":
        return 0
    command = (data.get("tool_input") or {}).get("command") or ""
    cwd = data.get("cwd") or os.getcwd()
    reasons = check(command, cwd)
    if reasons:
        print("git-guard: " + " ".join(dict.fromkeys(reasons)), file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
