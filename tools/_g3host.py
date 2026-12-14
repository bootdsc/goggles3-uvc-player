"""Resolve the goggles' network-shell host for the PC-side tools.

Order: the G3_HOST environment variable, then a one-line .goggles_ip file in the
repo root or the current directory. find_goggles.py --save writes that file.
"""
import os
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
IPFILE = REPO / ".goggles_ip"


def goggles_host():
    h = os.environ.get("G3_HOST", "").strip()
    if h:
        return h
    for p in (IPFILE, Path.cwd() / ".goggles_ip"):
        if p.exists():
            return p.read_text().strip()
    raise SystemExit("no goggles host: set G3_HOST, or run find_goggles.py --save first")
