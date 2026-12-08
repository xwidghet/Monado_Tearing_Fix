#!/usr/bin/env python3
# Copyright 2026, Monado contributors.
# SPDX-License-Identifier: BSL-1.0
"""Log DRM connector state changes (status, enabled, dpms, EDID) from sysfs.

Usage: drm_watch.py OUT_FILE [SECONDS]

Polls every 100 ms for SECONDS (default 600) and appends one line per change,
with CLOCK_MONOTONIC and wall time, so it can be lined up with service logs.
Read only.
"""

import glob
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import edid  # noqa: E402


def snapshot():
    state = {}
    for conn in sorted(glob.glob("/sys/class/drm/card*-*")):
        if not os.path.exists(os.path.join(conn, "status")):
            continue
        with open(os.path.join(conn, "edid"), "rb") as f:
            e = f.read()
        ident = f"{edid.manufacturer(e)}/{len(e)}" if len(e) >= 128 else "none"
        state[os.path.basename(conn)] = (
            f"status={edid.read_text(os.path.join(conn, 'status'))} "
            f"enabled={edid.read_text(os.path.join(conn, 'enabled'))} "
            f"dpms={edid.read_text(os.path.join(conn, 'dpms'))} edid={ident}"
        )
    return state


def main(argv):
    if not argv:
        print(__doc__, file=sys.stderr)
        return 2
    out_path = argv[0]
    duration = float(argv[1]) if len(argv) > 1 else 600.0
    end = time.monotonic() + duration
    prev = {}
    with open(out_path, "a") as out:
        while time.monotonic() < end:
            cur = snapshot()
            for name in sorted(set(cur) | set(prev)):
                if cur.get(name) != prev.get(name):
                    out.write(f"{time.monotonic():.3f} {time.strftime('%H:%M:%S')} {name}: {cur.get(name, 'gone')}\n")
            out.flush()
            prev = cur
            time.sleep(0.1)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
