#!/usr/bin/env python3
# Copyright 2026, Monado contributors.
# SPDX-License-Identifier: BSL-1.0
"""App frame cadence from a service.log run with U_PACING_APP_LOG=debug.

Reads the app pacer's "Predicted frame" lines (one per xrWaitFrame) and
reports the spacing of predicted display times in display periods, how
long the app slept, how many frames were delivered late, and, when the
service ran with XRT_APP_FRAME_LAG_LOG_AS_LEVEL=warn, how many app frames
the compositor showed at a different refresh than predicted.

Usage: tools/vblank/app_pacing.py <run_dir> [--skip-s 3]
Writes <run_dir>/app_pacing.txt and prints it.
"""

import argparse
import os
import re
import sys

PREDICT_RE = re.compile(
    r"Predicted frame (\d+): display (\d+) \((-?\d+) ns after the last\), "
    r"wake up (\d+), now (\d+), app period (\d+), display period (\d+)"
)
DELIVERED_RE = re.compile(r"Delivered frame ([\d.]+)ms (late|early)")
LAG_RE = re.compile(r"Frame (late|early) by ([\d.]+)ms")


def pct(values, p):
    if not values:
        return float("nan")
    s = sorted(values)
    i = min(len(s) - 1, max(0, int(round(p / 100.0 * (len(s) - 1)))))
    return s[i]


def analyze(run_dir, skip_s):
    path = os.path.join(run_dir, "service.log")
    frames = []
    delivered = {"late": [], "early": []}
    lag = {"late": [], "early": []}
    with open(path, errors="replace") as f:
        for line in f:
            m = PREDICT_RE.search(line)
            if m:
                frames.append(tuple(int(x) for x in m.groups()))
                continue
            m = DELIVERED_RE.search(line)
            if m:
                delivered[m.group(2)].append(float(m.group(1)))
                continue
            m = LAG_RE.search(line)
            if m:
                lag[m.group(1)].append(float(m.group(2)))

    out = []
    if len(frames) < 3:
        return "no 'Predicted frame' lines, run with U_PACING_APP_LOG=debug\n"

    t0 = frames[0][4] + int(skip_s * 1e9)
    use = [fr for fr in frames if fr[4] >= t0]
    if len(use) < 3:
        return "too few frames after --skip-s\n"

    display_period = use[-1][6]
    app_period = use[-1][5]
    divisor = app_period / display_period
    span_s = (use[-1][1] - use[0][1]) / 1e9
    out.append("frames: %d total, %d after %.1f s skip, span %.1f s" % (len(frames), len(use), skip_s, span_s))
    out.append(
        "display period %.3f ms (%.2f Hz), app period %.3f ms = %.2f display periods"
        % (display_period / 1e6, 1e9 / display_period, app_period / 1e6, divisor)
    )
    out.append("app frame rate: %.2f fps (target %.2f)" % ((len(use) - 1) / span_s, 1e9 / app_period))

    # Spacing of consecutive predicted display times, in display periods.
    hist = {}
    resid_us = []
    for a, b in zip(use, use[1:]):
        d = b[1] - a[1]
        k = int(round(d / display_period))
        hist[k] = hist.get(k, 0) + 1
        resid_us.append(abs(d - k * display_period) / 1e3)
    total = sum(hist.values())
    out.append("display time spacing (display periods: count):")
    for k in sorted(hist):
        out.append("  %2d: %6d  %6.2f%%" % (k, hist[k], 100.0 * hist[k] / total))
    want = int(round(divisor))
    out.append("on cadence (spacing == %d): %.3f%%" % (want, 100.0 * hist.get(want, 0) / total))
    out.append(
        "spacing off the refresh grid, us: p50 %.1f  p99 %.1f  max %.1f"
        % (pct(resid_us, 50), pct(resid_us, 99), max(resid_us))
    )

    # How long xrWaitFrame slept (wake - now), and how close to display.
    sleep_ms = [(fr[3] - fr[4]) / 1e6 for fr in use]
    lead_ms = [(fr[1] - fr[3]) / 1e6 for fr in use]
    no_sleep = sum(1 for s in sleep_ms if s <= 0)
    out.append(
        "wait sleep, ms: p1 %.2f  p50 %.2f  p99 %.2f  (no sleep: %d)"
        % (pct(sleep_ms, 1), pct(sleep_ms, 50), pct(sleep_ms, 99), no_sleep)
    )
    out.append(
        "wake to display, ms: p1 %.2f  p50 %.2f  p99 %.2f" % (pct(lead_ms, 1), pct(lead_ms, 50), pct(lead_ms, 99))
    )

    n_del = len(delivered["late"]) + len(delivered["early"])
    if n_del:
        out.append(
            "gpu done vs predicted: %d late of %d (late p50 %.2f ms, max %.2f ms)"
            % (
                len(delivered["late"]),
                n_del,
                pct(delivered["late"], 50) if delivered["late"] else 0.0,
                max(delivered["late"]) if delivered["late"] else 0.0,
            )
        )
    n_lag = len(lag["late"]) + len(lag["early"])
    out.append(
        "compositor showed a frame off its predicted refresh: %d late, %d early%s"
        % (
            len(lag["late"]),
            len(lag["early"]),
            "" if n_lag else " (needs XRT_APP_FRAME_LAG_LOG_AS_LEVEL=warn to be logged)",
        )
    )
    return "\n".join(out) + "\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir")
    ap.add_argument("--skip-s", type=float, default=3.0, help="seconds to skip at the start")
    args = ap.parse_args()
    text = analyze(args.run_dir, args.skip_s)
    with open(os.path.join(args.run_dir, "app_pacing.txt"), "w") as f:
        f.write(text)
    sys.stdout.write(text)


if __name__ == "__main__":
    main()
