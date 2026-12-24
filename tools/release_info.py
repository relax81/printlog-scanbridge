#!/usr/bin/env python3
"""Reads VERSION and CHANGELOG.md.

  release_info.py            JSON: {"version": "1.0.0", "changes": [{"v": ..., "date": ..., "items": [...]}, ...]}
  release_info.py --notes    Markdown notes for the newest entry (GitHub release text)
"""
import json
import os
import re
import sys

root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
version = open(os.path.join(root, "VERSION")).read().strip()
changes = []
for line in open(os.path.join(root, "CHANGELOG.md"), encoding="utf-8"):
    m = re.match(r"##\s+(\d+\.\d+\.\d+)(?:\s*-\s*(\S+))?", line)
    if m:
        changes.append({"v": m.group(1), "date": m.group(2) or "", "items": []})
    elif changes and line.startswith("- "):
        changes[-1]["items"].append(line[2:].strip())

if not changes or changes[0]["v"] != version:
    sys.exit("CHANGELOG.md must start with an entry for the version in VERSION (%s)" % version)

if "--notes" in sys.argv:
    print("\n".join("- " + i for i in changes[0]["items"]))
else:
    print(json.dumps({"version": version, "changes": changes[:10]}))
