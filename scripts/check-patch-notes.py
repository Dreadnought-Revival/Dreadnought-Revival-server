#!/usr/bin/env python3
"""Check a commit message's "Patch notes:" block before committing.

The Page repository's patch-notes workflow reads these blocks by machine and
refuses a whole batch when one line does not fit (2026-12-13: the line
"- General: none for players (...)" made it drop that push's real notes).
So the block has exactly one of two forms:

  Patch notes: none (internal)

or

  Patch notes:
  - <Area>: <what a player notices>
  - <Area>: <...>

with <Area> one of AREAS, one area per line, and no bullet that says there
is nothing to note. Rules: CONTRIBUTING.md, "The Patch notes: block".

Usage: scripts/check-patch-notes.py <message file>   (or the message on stdin)
       scripts/check-patch-notes.py --commit <rev>    (check a commit)
Exit 0 = fine, 1 = a problem (printed).
"""
import re
import subprocess
import sys

AREAS = [
    "Team Deathmatch", "Team Elimination", "Conquest", "Onslaught", "Ceres Awakens",
    "Proving Grounds", "Havoc", "Turbo TDM", "Escalation", "All game modes",
    "Launcher", "Hangar", "Market", "Tech tree", "Social", "General",
]
NONE_LINE = "Patch notes: none (internal)"
# A bullet that only says there is nothing to note.
NOTHING_RE = re.compile(r"\b(none|nothing|no (player[- ]facing |visible |player )?changes?)\b"
                        r"( (for|to) players?)?", re.I)


def check(message):
    lines = message.rstrip("\n").split("\n")
    starts = [i for i, l in enumerate(lines) if l.startswith("Patch notes:")]
    if not starts:
        return ['no "Patch notes:" block (every commit ends with one)']
    if len(starts) > 1:
        return ['more than one "Patch notes:" line']
    i = starts[0]
    head = lines[i].rstrip()
    body = []
    for l in lines[i + 1:]:
        if re.match(r"^(Co-Authored-By|Claude-Session|Signed-off-by):", l):
            break
        body.append(l)
    while body and not body[-1].strip():
        body.pop()
    problems = []
    if head != "Patch notes:":
        if head != NONE_LINE:
            problems.append(f'"{head}": write exactly "{NONE_LINE}" or "Patch notes:" followed by bullets')
        if any(b.strip() for b in body):
            problems.append(f'"{NONE_LINE}" takes no bullets after it')
        return problems
    # A bullet may wrap onto indented continuation lines.
    bullets = []
    for b in body:
        if not b.strip():
            continue
        if b[:1] in (" ", "\t") and bullets:
            bullets[-1] += " " + b.strip()
        else:
            bullets.append(b.rstrip())
    if not bullets:
        problems.append(f'"Patch notes:" with no bullets; for internal work write "{NONE_LINE}"')
    for b in bullets:
        m = re.match(r"^- ([^:]+): (\S.*)$", b)
        if not m:
            problems.append(f'"{b}": a bullet is "- <Area>: <text>"')
            continue
        area, text = m.group(1), m.group(2)
        if area not in AREAS:
            hint = " (one area per line)" if "," in area or "/" in area or " and " in area else ""
            problems.append(f'"{area}" is not an area{hint}; areas: ' + ", ".join(AREAS))
        stripped = re.sub(r"\(.*?\)", "", text).strip(" .;-")
        if NOTHING_RE.fullmatch(stripped) or re.match(r"^(none|nothing|no change)", stripped, re.I):
            problems.append(f'"{b}": a bullet that says nothing changed; write "{NONE_LINE}" instead')
    return problems


def main():
    args = sys.argv[1:]
    if args[:1] == ["--commit"] and len(args) == 2:
        message = subprocess.run(["git", "log", "-1", "--format=%B", args[1]], capture_output=True, text=True, check=True).stdout
    elif args:
        message = open(args[0], encoding="utf-8").read()
    else:
        message = sys.stdin.read()
    problems = check(message)
    for p in problems:
        print("patch notes:", p)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
