#!/usr/bin/env python3
"""Convert one memory .md file to JSON for rfm search results.
Uses OpenHarness parse_memory_file / parse_memory_index_titles."""

import json
import os
import sys
from datetime import datetime
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)) + "/src")

from openharness.memory.scan import parse_memory_file, parse_memory_index_titles


def _fmt_time(ts: float) -> str:
    return datetime.fromtimestamp(ts).strftime("%Y-%m-%d %H:%M")


def _get_cwd(memory_path: Path) -> str:
    """Derive project cwd from memory path via matching sessions dir."""
    project_dir = memory_path.parent.name
    data_dir = memory_path.parent.parent.parent
    latest = data_dir / "sessions" / project_dir / "latest.json"
    if latest.exists():
        try:
            return json.loads(latest.read_text(encoding="utf-8")).get("cwd", "")
        except (json.JSONDecodeError, OSError):
            pass
    return ""


def main() -> None:
    path = Path(sys.argv[1])
    basename = path.name
    cwd = _get_cwd(path)

    if basename == "MEMORY.md":
        text = path.read_text(encoding="utf-8")
        title = "MEMORY.md"
        for line in text.splitlines():
            if line.startswith("# "):
                title = line[2:].strip()
                break
        n = sum(1 for _ in parse_memory_index_titles(path))
        print(json.dumps({
            "User": f"[Memory] {title} {n} entries",
            "time": _fmt_time(path.stat().st_mtime),
            "cwd": cwd,
        }))
        return

    titles = parse_memory_index_titles(path.parent / "MEMORY.md")
    header = parse_memory_file(path, path.read_text(encoding="utf-8"))
    title = titles.get(basename, header.title)
    desc = header.description or header.body_preview[:120]
    print(json.dumps({
        "User": f"[Memory] {title} :: {desc}",
        "time": _fmt_time(header.modified_at),
        "cwd": cwd,
    }))


if __name__ == "__main__":
    main()
