#!/usr/bin/env python3
# Copyright 2026, Monado contributors.
# SPDX-License-Identifier: BSL-1.0
"""Analyze a vblank timing log written with XRT_COMPOSITOR_VBLANK_LOG=1.

Usage: analyze.py RUN_DIR [--skip SECONDS] [--bin SECONDS] [--hidden-rows N]
                  [--scanout-us US] [--nvsmi CSV] [--quiet]

--nvsmi CSV: nvidia-smi --query-gpu=timestamp,pstate,clocks.gr,clocks.mem,...
--format=csv -lms 50 -f CSV, recorded during the run; lined up with the log
through meta.txt's clock_pair_ns.

--hidden-rows N: rows at the top and at the bottom of the panel that are
outside the lens view (Index: ~10-15%, 160-240 rows); a flip there or in
vblank is not visible.

--scanout-us US: phase of the scanout start (row 0) after the display event,
used by the tear model on the driver's flip time (present timing). Default:
the EDID vblank duration, as the event fires at blanking start.

Reads RUN_DIR/{meta.txt,frames.csv,vblank.csv} and, if present,
RUN_DIR/hmd-edid.bin (saved by run.sh) for the mode's line time and vblank
duration. Prints a summary, writes it to RUN_DIR/analysis.txt and writes
per-frame phases to RUN_DIR/analysis-frames.csv.

Phases are measured against a linear fit of the first-pixel-out (FPO) event
times: phase 0 is FPO (first active row starts scanning out), the active area
scans during [0, vactive * line_time), and the blanking interval is the
vblank duration before the next FPO. A flip at phase p < active time tears at
row p / line_time; a flip inside blanking does not tear.

Flip time is not observed directly. Two proxies bracket it:
  earliest = max(present_end, gpu_end), the flip cannot happen before both,
  complete = vkWaitForPresent2KHR return, after the flip plus wake up latency.

Measured later (VK_EXT_present_timing on NVIDIA): the display event fires at
blanking start, not at scanout start. The proxy tear models above keep the
original layout for comparison with older runs; the model on the driver's
flip time uses --scanout-us.
"""

import csv
import datetime
import math
import os
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import edid  # noqa: E402


# --- small stats helpers (stdlib only) ---------------------------------------


def pct(values, p):
    if not values:
        return float("nan")
    s = sorted(values)
    k = (len(s) - 1) * p / 100.0
    lo, hi = math.floor(k), math.ceil(k)
    return s[lo] + (s[hi] - s[lo]) * (k - lo)


def linfit(xs, ys):
    """Least squares y = a + b x, returns (a, b)."""
    n = len(xs)
    mx = sum(xs) / n
    my = sum(ys) / n
    sxx = sum((x - mx) ** 2 for x in xs)
    sxy = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    b = sxy / sxx
    return my - b * mx, b


def fmt_dist(values, unit_div=1e3, unit="us"):
    if not values:
        return "n/a"
    return (
        f"p1 {pct(values, 1) / unit_div:9.3f}  p50 {pct(values, 50) / unit_div:9.3f}  "
        f"p99 {pct(values, 99) / unit_div:9.3f}  max {max(values) / unit_div:9.3f} {unit}  (n={len(values)})"
    )


def unwrap(phases, period):
    out = []
    offset = 0.0
    prev = None
    for p in phases:
        if prev is not None:
            d = p - prev
            if d > period / 2:
                offset -= period
            elif d < -period / 2:
                offset += period
        out.append(p + offset)
        prev = p
    return out


# --- loading -----------------------------------------------------------------


def best_window(phases, period, width):
    """Max fraction of circular phases inside any window of `width`, and its start phase."""
    s = sorted(phases)
    n = len(s)
    doubled = s + [p + period for p in s]
    best, best_start, j = 0, 0.0, 0
    for i in range(n):
        if j < i:
            j = i
        while j < i + n and doubled[j] < doubled[i] + width:
            j += 1
        if j - i > best:
            best, best_start = j - i, s[i]
    return best / n, best_start


def load_meta(path):
    meta = {}
    with open(path) as f:
        for line in f:
            if "=" in line:
                k, v = line.strip().split("=", 1)
                meta[k] = v  # last value wins (swapchain may be recreated)
    return meta


def gpu_clock_report(say, path, meta, rows, late):
    """Line nvidia-smi samples (wall clock) up with the log (monotonic) and the late flips."""
    if "clock_pair_ns" not in meta:
        say("nvidia-smi: meta.txt has no clock_pair_ns, cannot align")
        return
    mono, real = (int(x) for x in meta["clock_pair_ns"].split())
    samples = []
    with open(path) as f:
        rd = csv.reader(f, skipinitialspace=True)
        header = next(rd)
        for rec in rd:
            if len(rec) < len(header):
                continue
            wall = datetime.datetime.strptime(rec[0], "%Y/%m/%d %H:%M:%S.%f").timestamp()
            samples.append((int(wall * 1e9) - real + mono, rec[1:]))
    t0, t1 = rows[0]["t"], rows[-1]["t"]
    samples = [s for s in samples if t0 <= s[0] <= t1]
    say(f"== GPU clocks (nvidia-smi, {len(samples)} samples during the run) ==")
    say("columns: " + ", ".join(header[1:]))
    if not samples:
        say()
        return
    states = defaultdict(int)
    for _, v in samples:
        states[(v[0], v[2])] += 1
    say("samples per (pstate, memory clock):")
    for k, n in sorted(states.items(), key=lambda x: -x[1]):
        say(f"  {n:5d}  {k[0]} {k[1]}")
    late_t = [r["t"] for r in late]
    say("pstate or memory clock changes (s after the first frame), late flips within 0.5 s:")
    prev = None
    shown = 0
    for t, v in samples:
        if (v[0], v[2]) != prev and shown < 80:
            near = sum(1 for lt in late_t if abs(lt - t) < 500e6)
            say(f"  {(t - t0) / 1e9:7.2f}  {' / '.join(v)}  late {near}")
            shown += 1
        prev = (v[0], v[2])
    say()


def load_events(path):
    rows = []
    with open(path) as f:
        for r in csv.DictReader(f):
            rows.append((int(r["frame_id"]), r["event"], int(r["t_ns"]), int(r["value"])))
    return rows


# --- analysis ----------------------------------------------------------------


class Grid:
    """Fitted FPO grid: t(n) = t0 + n * period."""

    def __init__(self, fpo_times, nominal_period):
        t_first = fpo_times[0]
        self.n = [round((t - t_first) / nominal_period) for t in fpo_times]
        # Refine once with the fitted period, so long runs index correctly.
        a, b = linfit(self.n, fpo_times)
        self.n = [round((t - a) / b) for t in fpo_times]
        self.t0, self.period = linfit(self.n, fpo_times)
        self.residuals = [t - (self.t0 + n * self.period) for n, t in zip(self.n, fpo_times)]

    def phase(self, t):
        return (t - self.t0) % self.period

    def index(self, t):
        return (t - self.t0) / self.period

    def next_fpo(self, t):
        return self.t0 + math.ceil((t - self.t0) / self.period) * self.period


LOCK_STATES = ["LEARN", "SCAN", "LOCKED", "FAILED"]
LOCK_RESULTS = ["none", "snapped", "late", "early"]
SNAP_TOL_NS = 100000


def snap_phase(phases, period):
    """Phase where present-wait returns pile up: flips inside blanking."""
    hist = defaultdict(int)
    for p in phases:
        hist[int(p // 50000)] += 1
    nbins = int(math.ceil(period / 50000))
    peak = max(range(nbins), key=lambda b: hist[(b - 1) % nbins] + hist[b] + hist[(b + 1) % nbins])
    ref = peak * 50000 + 25000
    near = [((p - ref + period / 2) % period) - period / 2 for p in phases]
    near = [d for d in near if abs(d) <= 125000]
    return (ref + sum(near) / max(1, len(near))) % period, len(near)


def signed_phase(grid, t):
    p = grid.phase(t)
    return p - grid.period if p > grid.period / 2 else p


def target_response(say, tgt, grid):
    """Where the driver puts first pixel out for each target phase (absolute present time)."""
    say("-- response to target phase (100 us bins of signed phase(target), us; on = |fpo - target| < 10 us) --")
    say("  target    n  late  burst    on   fpo-target p10/p50/p90    phase(fpo) p10/p50/p90   wait-fpo p50")
    tb = defaultdict(list)
    for r in tgt:
        tb[int(math.floor(signed_phase(grid, r["pt_target"]) / 100e3))].append(r)
    for b in sorted(tb):
        rs = tb[b]
        d = [r["pt_fpo"] - r["pt_target"] for r in rs]
        ph = [signed_phase(grid, r["pt_fpo"]) for r in rs]
        w = [r["wait_end"] - r["pt_fpo"] for r in rs]
        late = sum(1 for r in rs if r["present_begin"] > r["pt_target"])
        burst = sum(1 for r in rs if r["gpu_dur"] > 150e3)
        on = sum(1 for x in d if abs(x) < 10e3)
        say(f"  {b * 100:6d} {len(rs):4d} {late:5d} {burst:6d} {on:5d}   {pct(d, 10) / 1e3:7.0f} {pct(d, 50) / 1e3:7.0f} "
            f"{pct(d, 90) / 1e3:7.0f}   {pct(ph, 10) / 1e3:7.0f} {pct(ph, 50) / 1e3:7.0f} {pct(ph, 90) / 1e3:7.0f}"
            f"   {pct(w, 50) / 1e3:7.0f}")


def fpo_tear_model(say, rows, grid, mode, scanout_ns, hidden_rows):
    """Tear model on the driver's flip time (present timing first pixel out).

    scanout_ns is the phase of row 0 after the display event. The event fires at
    blanking start, so by default scanout begins one vblank duration later.
    """
    P = grid.period
    pt = [r for r in rows if r["pt_fpo"]]
    late = []
    if len(pt) < 10 or not mode:
        return late
    active_ns = mode.vactive * mode.line_time_ns
    rel = [(grid.phase(r["pt_fpo"]) - scanout_ns) % P for r in pt]
    say(f"== Tear model using the driver flip time (scanout start {scanout_ns / 1e3:.0f} us after the event) ==")
    times_s = [(r["t"] - pt[0]["t"]) / 1e9 for r in pt]
    _, slope = linfit(times_s, unwrap(rel, P))
    say(f"phase drift {slope / 1e3:+.3f} us/s, row drift {slope / mode.line_time_ns:+.2f} rows/s")
    tgt = [r for r in pt if r["pt_target"]]
    if tgt:
        late = [r for r in tgt if r["pt_fpo"] - r["pt_target"] > 10e3]
        say(f"flips later than the target by > 10 us: {len(late)}/{len(tgt)}")
        if late:
            # Which stage ate the slack: times relative to the target, in us.
            say("  late flips, relative to the target:")
            for label, key in (("woke", "woke"), ("submit begin", "submit_begin"), ("submit end", "submit_end"),
                               ("present begin", "present_begin"), ("present end", "present_end"),
                               ("gpu end", "gpu_end"), ("queue ops end", "pt_qend"), ("flip", "pt_fpo")):
                say(f"    {label:14s} {fmt_dist([r[key] - r['pt_target'] for r in late if r[key]])}")
            say(f"    {'gpu time':14s} {fmt_dist([r['gpu_dur'] for r in late])}")
            say("  late flips, signed phase after the event:")
            for label, key in (("submit end", "submit_end"), ("queue ops end", "pt_qend"),
                               ("present end", "present_end")):
                say(f"    {label:14s} {fmt_dist([signed_phase(grid, r[key]) for r in late if r[key]])}")
            # Do stalls come in clusters? Gaps between late flips, in frames.
            ids = [r["frame_id"] for r in late]
            gaps = [b - a for a, b in zip(ids, ids[1:])]
            if gaps:
                say(f"  frames between late flips {fmt_dist([g * 1e3 for g in gaps])} (x1000)")
                t0 = rows[0]["t"]
                say("  late flip times (s): " + " ".join(f"{(r['t'] - t0) / 1e9:.2f}" for r in late[:60]))
            ok = [r for r in tgt if r["pt_fpo"] - r["pt_target"] <= 10e3]
            say("  on time flips, relative to the target:")
            for label, key in (("present end", "present_end"), ("gpu end", "gpu_end"), ("queue ops end", "pt_qend")):
                say(f"    {label:14s} {fmt_dist([r[key] - r['pt_target'] for r in ok if r[key]])}")
    blank = [p - active_ns for p in rel if p >= active_ns]
    say(f"flips in blanking (no tear): {len(blank)}/{len(rel)} = {100.0 * len(blank) / len(rel):.3f}%")
    if blank:
        margin = [min(b, mode.vblank_ns - b) for b in blank]
        say(f"  margin to the nearer blanking edge {fmt_dist(margin)}")
        say(f"  position in blanking               {fmt_dist(blank)}")
    if hidden_rows > 0:
        hid_ns = hidden_rows * mode.line_time_ns
        hidden = sum(1 for p in rel if p >= active_ns - hid_ns or p < hid_ns)
        say(f"flips in blanking or within {hidden_rows} rows of it: {hidden}/{len(rel)}")
    torn = [p / mode.line_time_ns for p in rel if p < active_ns]
    if torn:
        bins = [0] * 16
        for row in torn:
            bins[min(int(row * 16 / mode.vactive), 15)] += 1
        say("tear row histogram of the torn flips (16 bands of %d rows):" % (mode.vactive // 16))
        for i, c in enumerate(bins):
            lo = i * mode.vactive // 16
            say(f"  rows {lo:4d}-{lo + mode.vactive // 16 - 1:4d} {c:7d} {'#' * int(60 * c / max(1, max(bins)))}")
    say()
    return late


def present_timing_report(say, frames, rows, grid):
    P = grid.period
    say("== Present timing (VK_EXT_present_timing, driver stage times) ==")
    for fid in sorted(frames):
        if "pt_refresh" in frames[fid]:
            dur, interval = frames[fid]["pt_refresh"]
            kind = "VRR (UINT64_MAX)" if interval in (-1, 2**64 - 1) else f"{interval} ns"
            say(f"  frame {fid}: refreshDuration {dur} ns, refreshInterval {kind}")
    pt = [r for r in rows if r["pt_fpo"]]
    say(f"frames with a first-pixel-out result: {len(pt)}/{len(rows)}")
    if len(pt) < 10:
        say()
        return
    say(f"first pixel out - present_begin {fmt_dist([r['pt_fpo'] - r['present_begin'] for r in pt])}")
    say(f"first pixel out - queue end     {fmt_dist([r['pt_fpo'] - r['pt_qend'] for r in pt if r['pt_qend']])}")
    say(f"present_end - first pixel out   {fmt_dist([r['present_end'] - r['pt_fpo'] for r in pt])}")
    say(f"wait_end - first pixel out      {fmt_dist([r['wait_end'] - r['pt_fpo'] for r in pt])}")
    say(f"phase(first pixel out)          {fmt_dist([grid.phase(r['pt_fpo']) for r in pt])}")
    tgt = [r for r in pt if r["pt_target"]]
    if tgt:
        say(f"first pixel out - target time   {fmt_dist([r['pt_fpo'] - r['pt_target'] for r in tgt])}")
        target_response(say, tgt, grid)
    say("-- response to present phase (250 us bins of phase(present_begin), us) --")
    say("  phase(pres_beg)    n   fpo-pres_beg p10/p50/p90   phase(fpo) p10/p50/p90   wait-fpo p50")
    sb = defaultdict(list)
    for r in pt:
        sb[int(grid.phase(r["present_begin"]) // 250000)].append(r)
    for b in sorted(sb):
        rs = sb[b]
        k = [r["pt_fpo"] - r["present_begin"] for r in rs]
        ph = [grid.phase(r["pt_fpo"]) for r in rs]
        w = [r["wait_end"] - r["pt_fpo"] for r in rs]
        say(f"  {b * 250:5d}-{b * 250 + 250:5d}  {len(rs):4d}   {pct(k, 10) / 1e3:7.0f} {pct(k, 50) / 1e3:7.0f} "
            f"{pct(k, 90) / 1e3:7.0f}   {pct(ph, 10) / 1e3:7.0f} {pct(ph, 50) / 1e3:7.0f} {pct(ph, 90) / 1e3:7.0f}"
            f"   {pct(w, 50) / 1e3:7.0f}")
    # Around the event: where does the first pixel out land, per 100 us of present phase?
    say("-- presents near the event (100 us bins, signed phase): first pixel out phase classes --")
    say("  pres_beg   n burst  call p50   fpo<1000  1000-1350  1350-1500  1500-2000  other   fpo p50")
    nb = defaultdict(list)
    for r in pt:
        ph_pb = grid.phase(r["present_begin"])
        s = ph_pb - P if ph_pb > P / 2 else ph_pb
        if -1500e3 <= s < 1500e3:
            nb[int(math.floor(s / 100e3))].append(r)
    for b in sorted(nb):
        rs = nb[b]
        ph = [grid.phase(r["pt_fpo"]) for r in rs]
        cls = [sum(1 for p in ph if lo <= p < hi) for lo, hi in
               ((0, 1000e3), (1000e3, 1350e3), (1350e3, 1500e3), (1500e3, 2000e3))]
        other = len(rs) - sum(cls)
        call = pct([r["present_end"] - r["present_begin"] for r in rs], 50) / 1e3
        burst = sum(1 for r in rs if r["gpu_dur"] > 150e3)
        say(f"  {b * 100:5d}  {len(rs):4d} {burst:4d}  {call:8.0f}   {cls[0]:8d}  {cls[1]:9d}  {cls[2]:9d}  "
            f"{cls[3]:9d}  {other:5d}  {pct(ph, 50) / 1e3:7.0f}")
    # Flips held for the end of blanking pile up at the scanout start.
    early = [grid.phase(r["pt_fpo"]) for r in pt if grid.phase(r["pt_fpo"]) < 3000000]
    if early:
        say(f"phase(first pixel out) in 0..3000 us: {len(early)}, 25 us histogram:")
        hist = defaultdict(int)
        for p in early:
            hist[int(p // 25000)] += 1
        top = max(hist.values())
        for b in sorted(hist):
            say(f"  {b * 25:5d}-{b * 25 + 25:5d} {hist[b]:5d} {'#' * int(60 * hist[b] / top)}")
    say()


def lock_report(say, frames, rows, grid, mode, t0, run_dir):
    P = grid.period

    say("== Flip lock ==")
    # Timeline over all frames, including the skipped start.
    state = None
    for fid in sorted(frames):
        f = frames[fid]
        if "lock_result" not in f or "wait_end" not in f:
            continue
        t_s = (f["wait_end"][0] - t0) / 1e9
        s = f["lock_result"][1] >> 8
        if s != state:
            say(f"  {t_s:7.2f} s  state {LOCK_STATES[s]}")
            state = s
        if "lock_window" in f:
            h1, h2 = f["lock_window"][0], f["lock_window"][1]
            say(f"  {t_s:7.2f} s  sweep: snap phase {f['lock_snap'][0] / 1e3:.1f} us, present window "
                f"{h1 / 1e3:.1f} .. {h2 / 1e3:.1f} us ({(h2 - h1) / 1e3:.0f} us wide), hold at "
                f"{(h1 + h2) / 2e3:.1f} us")

    # Sweep frames are presented at exact times across the period: the driver's
    # response to present phase, without any other change.
    scan = [r for r in rows if r["lock"] is not None and (r["lock"] >> 8) == 1 and r["hold_target"]]
    if scan:
        say(f"-- Sweep frames ({len(scan)}): response to present phase (250 us bins, us) --")
        say("  phase(pres_beg)    n  burst  present call p50   wait-pres_beg p10/p50/p90   "
            "phase(wait) p10/p50/p90")
        sb = defaultdict(list)
        for r in scan:
            sb[int(grid.phase(r["present_begin"]) // 250000)].append(r)
        for b in sorted(sb):
            rs = sb[b]
            k = [r["wait_end"] - r["present_begin"] for r in rs]
            pw = [r["ph_wait_end"] for r in rs]
            call = [r["present_end"] - r["present_begin"] for r in rs]
            burst = sum(1 for r in rs if r["gpu_dur"] > 150e3)
            say(f"  {b * 250:5d}-{b * 250 + 250:5d}  {len(rs):4d}  {burst:5d}  {pct(call, 50) / 1e3:16.1f}   "
                f"{pct(k, 10) / 1e3:7.0f} {pct(k, 50) / 1e3:7.0f} {pct(k, 90) / 1e3:7.0f}   "
                f"{pct(pw, 10) / 1e3:7.0f} {pct(pw, 50) / 1e3:7.0f} {pct(pw, 90) / 1e3:7.0f}")
        say()
        with open(os.path.join(run_dir, "analysis-sweep.csv"), "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["t_s", "h_us", "ph_pres_beg_us", "call_us", "ph_pres_end_us", "wait_minus_pb_us",
                        "ph_wait_us", "gpu_us"])
            for r in scan:
                w.writerow([f"{(r['t'] - t0) / 1e9:.3f}", f"{r['hold_h'] / 1e3:.0f}",
                            f"{grid.phase(r['present_begin']) / 1e3:.0f}",
                            f"{(r['present_end'] - r['present_begin']) / 1e3:.0f}",
                            f"{grid.phase(r['present_end']) / 1e3:.0f}",
                            f"{(r['wait_end'] - r['present_begin']) / 1e3:.0f}",
                            f"{r['ph_wait_end'] / 1e3:.0f}", f"{r['gpu_dur'] / 1e3:.0f}"])

    locked = [r for r in rows if r["lock"] is not None and (r["lock"] >> 8) == 2]
    say(f"analyzed frames LOCKED: {len(locked)}/{len(rows)}")
    if len(locked) < 10:
        say()
        return

    counts = defaultdict(int)
    for r in locked:
        counts[r["lock"] & 0xf] += 1
    on_time = [r for r in locked if (r["lock"] >> 4) & 1]
    say("lock classification: " + ", ".join(f"{LOCK_RESULTS[k]} {counts[k]}" for k in sorted(counts)) +
        f"; held on time {len(on_time)}")
    held = [r for r in locked if r["hold_target"]]
    say(f"present start - hold target  {fmt_dist([r['present_begin'] - r['hold_target'] for r in held])}")
    not_held = len(locked) - len(held)
    say(f"not held (frame ready after target): {not_held}")
    say(f"hold offset                  {fmt_dist([r['hold_h'] for r in locked])}")
    tq = len(locked) // 4
    say(f"hold offset median first/last quarter: {pct([r['hold_h'] for r in locked[:tq]], 50) / 1e3:.1f} / "
        f"{pct([r['hold_h'] for r in locked[-tq:]], 50) / 1e3:.1f} us")

    ph_pb = [grid.phase(r["present_begin"]) for r in locked]
    times_s = [(r["t"] - locked[0]["t"]) / 1e9 for r in locked]
    _, slope = linfit(times_s, unwrap(ph_pb, P))
    say(f"present start phase drift {slope / 1e3:+.3f} us/s (0 when locked)")

    # Independent of the lock: snap phase from the data, tear row from wait return.
    ph_wait = [r["ph_wait_end"] for r in locked]
    S, n_near = snap_phase(ph_wait, P)
    say(f"snap phase from data {S / 1e3:.1f} us ({n_near} frames within 125 us)")
    say()

    say("-- Tear model using the snap phase (LOCKED frames) --")
    say("snapped wait return = flip inside blanking, otherwise tear row = (phase(wait) - snap) / line")
    d_all = [((p - S + P / 2) % P) - P / 2 for p in ph_wait]
    snapped = sum(1 for d in d_all if abs(d) <= SNAP_TOL_NS)
    say(f"flips in blanking (snapped within {SNAP_TOL_NS / 1e3:.0f} us): {snapped}/{len(locked)} = "
        f"{100.0 * snapped / len(locked):.2f}%")
    for name, sel in (("normal", lambda r: r["gpu_dur"] <= 150e3), ("burst", lambda r: r["gpu_dur"] > 150e3)):
        rs = [(r, d) for r, d in zip(locked, d_all) if sel(r)]
        if rs:
            ok = sum(1 for _, d in rs if abs(d) <= SNAP_TOL_NS)
            say(f"  {name:6s} frames: {ok}/{len(rs)} = {100.0 * ok / len(rs):.2f}% snapped")
    late = [d for d in d_all if d > SNAP_TOL_NS]
    early = [d for d in d_all if d < -SNAP_TOL_NS]
    say(f"late flips {len(late)}, early flips {len(early)}")
    if mode:
        rows_hit = [(d % P) / mode.line_time_ns for d in d_all if abs(d) > SNAP_TOL_NS]
        rows_hit = [x for x in rows_hit if x < mode.vactive]
        for top in (25, 50, 100):
            say(f"  tears in the top {top} rows: {sum(1 for x in rows_hit if x < top)}, "
                f"bottom {top} rows: {sum(1 for x in rows_hit if x >= mode.vactive - top)}")
        bins = [0] * 16
        for x in rows_hit:
            bins[min(int(x * 16 / mode.vactive), 15)] += 1
        say("tear row histogram of non-snapped flips (16 bands of %d rows):" % (mode.vactive // 16))
        for i, c in enumerate(bins):
            lo = i * mode.vactive // 16
            bar = "#" * int(60 * c / max(1, max(bins)))
            say(f"  rows {lo:4d}-{lo + mode.vactive // 16 - 1:4d} {c:7d} {bar}")
    say()


def analyze(run_dir, skip_s, bin_s=1.0, quiet=False, hidden_rows=0, scanout_ns=None, nvsmi=None):
    out = []

    def say(s=""):
        out.append(s)
        if not quiet:
            print(s)

    meta = load_meta(os.path.join(run_dir, "meta.txt"))
    nominal = int(meta["frame_interval_ns"])

    mode = None
    edid_path = os.path.join(run_dir, "hmd-edid.bin")
    if os.path.exists(edid_path):
        with open(edid_path, "rb") as f:
            mode = edid.closest_mode(edid.parse_modes(f.read()), nominal)

    vblank_rows = load_events(os.path.join(run_dir, "vblank.csv"))
    frame_rows = load_events(os.path.join(run_dir, "frames.csv"))

    fpo_all = [t for (_, ev, t, _) in vblank_rows if ev == "fpo"]
    fpo_reg = {t: v for (_, ev, t, v) in vblank_rows if ev == "fpo"}
    fpo_errors = sum(1 for (_, ev, _, _) in vblank_rows if ev == "fpo_error")
    if len(fpo_all) < 10:
        say("not enough FPO events")
        return out

    t_start = fpo_all[0] + int(skip_s * 1e9)
    fpo = [t for t in fpo_all if t >= t_start]

    say(f"run: {run_dir}")
    say(f"present mode {meta.get('present_mode')}, images {meta.get('image_count')}, extent {meta.get('extent')}")
    if mode:
        say("mode: " + mode.describe())
    else:
        say("mode: no hmd-edid.bin, rows and vblank window unavailable")
    say(f"skipped first {skip_s:.1f} s; FPO events {len(fpo)} (errors {fpo_errors})")
    say()

    # --- 1. vblank stream: true period, wake jitter, gaps ---
    grid = Grid(fpo, nominal)
    span_s = (fpo[-1] - fpo[0]) / 1e9
    intervals = [b - a for a, b in zip(fpo, fpo[1:])]
    missed = sum(round(d / grid.period) - 1 for d in intervals if d > 1.5 * grid.period)
    reg_to_fpo = [t - fpo_reg[t] for t in fpo]
    resid_abs = [abs(r) for r in grid.residuals]

    say("== Vblank (first pixel out) stream ==")
    say(f"span {span_s:.1f} s, fitted period {grid.period:.1f} ns ({1e9 / grid.period:.5f} Hz)")
    say(f"Monado nominal {nominal} ns: error {nominal - grid.period:+.1f} ns/frame")
    if mode:
        say(f"EDID period {mode.period_ns:.1f} ns: error {mode.period_ns - grid.period:+.1f} ns/frame")
    err = nominal - grid.period
    if abs(err) > 0.01:
        crossing_s = grid.period**2 / abs(err) / 1e9
        say(f"open loop drift from nominal error: {err / grid.period * 1e9 / 1e6:+.4f} ms/s, "
            f"full period crossing every {crossing_s:.1f} s")
    say(f"interval        {fmt_dist(intervals)}")
    say(f"fit residual    {fmt_dist(resid_abs)}  (CPU wake jitter around the grid)")
    say(f"register->FPO   {fmt_dist(reg_to_fpo)}")
    say(f"missed FPO events (gaps > 1.5 periods): {missed}")
    say()

    # --- 2. per frame ---
    frames = defaultdict(dict)
    for fid, ev, t, v in frame_rows:
        frames[fid][ev] = (t, v)

    rows = []
    for fid in sorted(frames):
        f = frames[fid]
        if not all(k in f for k in ("present_begin", "present_end", "wait_end", "gpu_end", "desired_present")):
            continue
        if f["present_begin"][0] < t_start or f["wait_end"][0] > fpo[-1]:
            continue
        pb, pe = f["present_begin"][0], f["present_end"][0]
        we, wres = f["wait_end"]
        ge = f["gpu_end"][0]
        earliest = max(pe, ge)
        rows.append({
            "frame_id": fid,
            "t": pb,
            "present_begin": pb,
            "present_end": pe,
            "gpu_end": ge,
            "earliest": earliest,
            "wait_begin": f.get("wait_begin", (we, 0))[0],
            "wait_end": we,
            "wait_result": wres,
            "desired": f["desired_present"][0],
            "wake_pred": f.get("wake_up", (0, 0))[0],
            "woke": f.get("mark_wake_up", (0, 0))[0],
            "pacer_vblank": f.get("pacer_vblank", (0, 0))[0],
            "counter": f.get("present_counter", (0, None))[1],
            "counter_t": f.get("present_counter", (0, None))[0],
            "begin": f.get("mark_begin", (0, 0))[0],
            "submit_begin": f.get("mark_submit_begin", (0, 0))[0],
            "submit_end": f.get("mark_submit_end", (pb, 0))[0],
            "gpu_dur": ge - f["gpu_start"][0] if "gpu_start" in f else 0,
            "pt_fpo": f.get("pt_first_pixel_out", (0, 0))[0],
            "pt_qend": f.get("pt_queue_end", (0, 0))[0],
            "pt_target": f.get("pt_target", (0, 0))[0],
            "hold_target": f.get("lock_hold", (0, 0))[0],
            "hold_h": f.get("lock_hold", (0, 0))[1],
            "lock": f.get("lock_result", (0, None))[1],
        })

    if len(rows) < 10:
        say("not enough complete frames")
        return out

    P = grid.period
    for r in rows:
        r["ph_earliest"] = grid.phase(r["earliest"])
        r["ph_wait_end"] = grid.phase(r["wait_end"])
        r["ph_present_end"] = grid.phase(r["present_end"])
        r["ph_desired"] = grid.phase(r["desired"])
        r["complete_lat"] = r["wait_end"] - r["earliest"]
        r["present_to_fpo"] = grid.next_fpo(r["wait_end"]) - r["present_begin"]
        if r["pacer_vblank"]:
            r["pacer_anchor_err"] = r["pacer_vblank"] - (grid.t0 + round(grid.index(r["pacer_vblank"])) * P)

    def signed(ph):
        return ph - P if ph > P / 2 else ph

    frame_dt = [b["t"] - a["t"] for a, b in zip(rows, rows[1:])]
    say("== Frames ==")
    say(f"frames analyzed {len(rows)}, interval {fmt_dist(frame_dt)}")
    bad_wait = sum(1 for r in rows if r["wait_result"] != 0)
    long_wait = sum(1 for r in rows if r["wait_end"] - r["wait_begin"] > P)
    say(f"present wait non-success {bad_wait}, waits longer than a period {long_wait}")
    say()

    say("-- Is the flip tied to vblank or to the present? --")
    say("phase = time after the fitted FPO grid, in us (period %.1f us)" % (P / 1e3))
    say(f"phase(earliest flip)   {fmt_dist([r['ph_earliest'] for r in rows])}")
    say(f"phase(wait return)     {fmt_dist([r['ph_wait_end'] for r in rows])}")
    say(f"wait return - earliest {fmt_dist([r['complete_lat'] for r in rows])}")
    _, sync_slope = linfit([r["ph_earliest"] for r in rows], [r["complete_lat"] for r in rows])
    say(f"slope of (wait return - earliest) vs phase(earliest): {sync_slope:+.3f}")
    say("  vblank-synced FIFO: wait returns just after an FPO (phase near 0), slope near -1")
    say("  immediate flip:     wait returns a short time after earliest at any phase, slope near 0")
    say()

    say(f"-- Medians per {bin_s:g} s (phase in us after FPO) --")
    say("     t  frames   submit  pres_beg  pres_end  wait_ret  earliest  gpu_dur  desired")
    by_bin = defaultdict(list)
    for r in rows:
        by_bin[int((r["t"] - rows[0]["t"]) // int(bin_s * 1e9))].append(r)

    def med_ph(rs, key):
        return pct([grid.phase(r[key]) for r in rs], 50) / 1e3

    for b in sorted(by_bin):
        rs = by_bin[b]
        say(f"  {b * bin_s:6.2f}  {len(rs):4d}  {med_ph(rs, 'submit_end'):7.1f}  {med_ph(rs, 'present_begin'):8.1f}  "
            f"{med_ph(rs, 'present_end'):8.1f}  {med_ph(rs, 'wait_end'):8.1f}  {med_ph(rs, 'earliest'):8.1f}  "
            f"{pct([r['gpu_dur'] for r in rs], 50) / 1e3:7.1f}  "
            f"{pct([signed(r['ph_desired']) for r in rs], 50) / 1e3:7.1f}")
    say()

    # Where the time between wake-up and flip goes (comp_renderer_draw order).
    # begin -> submit covers vkAcquireNextImageKHR, command recording and the
    # previous frame's fence wait.
    say("-- Frame stages: normal frames vs. bursts (GPU time > 150 us) --")
    stages = [
        ("woke -> begin", "woke", "begin"),
        ("begin -> submit", "begin", "submit_begin"),
        ("vkQueueSubmit", "submit_begin", "submit_end"),
        ("submit -> present", "submit_end", "present_begin"),
        ("vkQueuePresentKHR", "present_begin", "present_end"),
    ]
    for name, rs in (("normal", [r for r in rows if r["gpu_dur"] <= 150e3]),
                     ("burst", [r for r in rows if r["gpu_dur"] > 150e3])):
        say(f"{name}: {len(rs)} frames")
        if not rs:
            continue
        for label, a, b in stages:
            say(f"  {label:18s} {fmt_dist([r[b] - r[a] for r in rs if r[a] and r[b]])}")
        say(f"  {'GPU time':18s} {fmt_dist([r['gpu_dur'] for r in rs])}")
    say()

    if missed:
        gaps = [(a, b - a) for a, b in zip(fpo, fpo[1:]) if b - a > 1.5 * grid.period]
        say("FPO gaps (s after start, ms): " +
            ", ".join(f"{(a - fpo[0]) / 1e9:.2f}:{d / 1e6:.1f}" for a, d in gaps[:20]))
        say()

    say("-- Pacer --")
    say(f"phase(desired present) signed {fmt_dist([signed(r['ph_desired']) for r in rows])}")
    anchor = [r["pacer_anchor_err"] for r in rows if "pacer_anchor_err" in r]
    say(f"pacer anchor vs grid signed   {fmt_dist(anchor)}")
    woke_late = [r["woke"] - r["wake_pred"] for r in rows if r["woke"] and r["wake_pred"]]
    say(f"woke - predicted wake         {fmt_dist(woke_late)}")
    say()

    # Swapchain counter consistency: counter delta vs FPO index delta.
    cnt = [(r["present_end"], r["counter"]) for r in rows if r["counter"]]
    if len(cnt) > 10:
        mism = 0
        for (ta, ca), (tb, cb) in zip(cnt, cnt[1:]):
            if (cb - ca) != round(grid.index(tb)) - round(grid.index(ta)):
                mism += 1
        say(f"swapchain vblank counter: delta disagrees with FPO grid on {mism}/{len(cnt) - 1} frame pairs")

        # Phase at which the counter increments: the boundary that makes
        # counter - grid index constant for the most reads. Only resolvable
        # where the read phases straddle it.
        cnt_t = [(r["counter_t"], r["counter"]) for r in rows if r["counter"] and r["counter_t"]]
        agree_by_phase = []
        for phi in range(0, int(P), 50000):
            offs = defaultdict(int)
            for t, c in cnt_t:
                offs[c - math.floor((t - grid.t0 - phi) / P)] += 1
            agree_by_phase.append((phi, max(offs.values())))
        best = max(a for _, a in agree_by_phase)
        good = [phi for phi, a in agree_by_phase if a == best]
        read_ph = [grid.phase(t) for t, _ in cnt_t]
        say(f"counter read phase {fmt_dist(read_ph)}")
        say(f"counter increment phase consistent with {best}/{len(cnt_t)} reads for phase "
            f"{min(good) / 1e3:.0f}..{max(good) / 1e3:.0f} us ({len(good)} of {len(agree_by_phase)} 50 us steps)")
        say()

    # vkWaitForPresentKHR returns once presentation of the image has begun. A
    # flip during active scanout shows at once; a flip in the blanking interval
    # only at the next scanout start. A phase range where the wait return snaps
    # to one phase marks the real blanking interval.
    say("-- Present-wait return vs present phase (250 us bins of phase(present_begin), medians in us) --")
    say("   phase(pres_beg)  frames  wait-pres_beg  wait-pres_end  phase(wait)")
    pb_bins = defaultdict(list)
    for r in rows:
        pb_bins[int(grid.phase(r["present_begin"]) // 250000)].append(r)
    for b in sorted(pb_bins):
        rs = pb_bins[b]
        if len(rs) < 5:
            continue
        say(f"  {b * 250:5d}-{b * 250 + 250:5d}  {len(rs):6d}  "
            f"{pct([r['wait_end'] - r['present_begin'] for r in rs], 50) / 1e3:13.1f}  "
            f"{pct([r['wait_end'] - r['present_end'] for r in rs], 50) / 1e3:13.1f}  "
            f"{pct([grid.phase(r['wait_end']) for r in rs], 50) / 1e3:11.1f}")
    # Wait returns that landed early in the next period: flips held back to
    # the scanout start pile up at one phase.
    early = [grid.phase(r["wait_end"]) for r in rows if grid.phase(r["wait_end"]) < 3000000]
    if early:
        say(f"wait returns in phase 0..3000 us: {len(early)}, 50 us histogram:")
        hist = defaultdict(int)
        for p in early:
            hist[int(p // 50000)] += 1
        for b in sorted(hist):
            say(f"  {b * 50:5d}-{b * 50 + 50:5d} {hist[b]:5d} {'#' * min(60, hist[b])}")
    say()

    late = []
    if any(r["pt_fpo"] for r in rows):
        present_timing_report(say, frames, rows, grid)
        if mode:
            late = fpo_tear_model(say, rows, grid, mode, mode.vblank_ns if scanout_ns is None else scanout_ns,
                                  hidden_rows)
    if nvsmi:
        gpu_clock_report(say, nvsmi, meta, rows, late)

    if any(r["lock"] is not None for r in rows):
        lock_report(say, frames, rows, grid, mode, fpo_all[0], run_dir)

    # --- 3. tear row, drift, vblank hits ---
    for proxy in ("ph_earliest", "ph_wait_end"):
        phases = [r[proxy] for r in rows]
        times_s = [(r["t"] - rows[0]["t"]) / 1e9 for r in rows]
        unwrapped = unwrap(phases, P)
        _, slope = linfit(times_s, unwrapped)  # ns of phase per second
        say(f"== Tear model using {proxy} ==")
        say(f"phase drift {slope / 1e3:+.3f} us/s  ({slope / P:+.5f} periods/s)")
        if mode:
            active_ns = mode.vactive * mode.line_time_ns
            in_vblank = sum(1 for p in phases if p >= active_ns)
            say(f"row drift {slope / mode.line_time_ns:+.2f} rows/s")
            say(f"flips in vblank (no tear): {in_vblank}/{len(phases)} = {100.0 * in_vblank / len(phases):.2f}%")
            frac, start = best_window(phases, P, mode.vblank_ns)
            shift = (active_ns - start) % P
            say(f"best case with a pure phase shift: {100.0 * frac:.2f}% inside a {mode.vblank_ns / 1e3:.0f} us "
                f"window (shift flips by {shift / 1e3:+.0f} us mod period)")
            if hidden_rows > 0:
                # Rows outside the lens view: bottom rows + vblank + top rows of the next scanout.
                hid_ns = hidden_rows * mode.line_time_ns
                hid_start = active_ns - hid_ns
                in_hidden = sum(1 for p in phases if p >= hid_start or p < hid_ns)
                width = mode.vblank_ns + 2 * hid_ns
                frac_h, start_h = best_window(phases, P, width)
                shift_h = (hid_start - start_h) % P
                say(f"hidden window ({hidden_rows} rows top and bottom + vblank = {width / 1e3:.0f} us, "
                    f"phase {hid_start / 1e3:.0f} us..{(hid_start + width - P) / 1e3:.0f} us next frame):")
                say(f"  flips hidden now: {in_hidden}/{len(phases)} = {100.0 * in_hidden / len(phases):.2f}%")
                say(f"  best case with a pure phase shift: {100.0 * frac_h:.2f}% "
                    f"(shift flips by {shift_h / 1e3:+.0f} us mod period)")
            rows_hit = [p / mode.line_time_ns for p in phases if p < active_ns]
            bins = [0] * 16
            for row in rows_hit:
                bins[min(int(row * 16 / mode.vactive), 15)] += 1
            say("tear row histogram (16 bands of %d rows):" % (mode.vactive // 16))
            for i, c in enumerate(bins):
                lo = i * mode.vactive // 16
                bar = "#" * int(60 * c / max(1, max(bins)))
                say(f"  rows {lo:4d}-{lo + mode.vactive // 16 - 1:4d} {c:7d} {bar}")
        say()

    say("== Latency ==")
    say(f"present_begin -> next FPO after wait return {fmt_dist([r['present_to_fpo'] for r in rows])}")
    say(f"present call duration {fmt_dist([r['present_end'] - r['present_begin'] for r in rows])}")

    with open(os.path.join(run_dir, "analysis-frames.csv"), "w", newline="") as f:
        keys = ["frame_id", "t", "ph_earliest", "ph_wait_end", "ph_present_end", "ph_desired",
                "complete_lat", "present_to_fpo", "wait_result", "counter"]
        w = csv.writer(f)
        w.writerow(keys)
        for r in rows:
            w.writerow([r[k] for k in keys])

    return out


def main(argv):
    if not argv:
        print(__doc__, file=sys.stderr)
        return 2
    run_dir = argv[0]
    skip_s = 2.0
    if "--skip" in argv:
        skip_s = float(argv[argv.index("--skip") + 1])
    bin_s = 1.0
    if "--bin" in argv:
        bin_s = float(argv[argv.index("--bin") + 1])
    quiet = "--quiet" in argv
    hidden_rows = 0
    if "--hidden-rows" in argv:
        hidden_rows = int(argv[argv.index("--hidden-rows") + 1])
    scanout_ns = None
    if "--scanout-us" in argv:
        scanout_ns = float(argv[argv.index("--scanout-us") + 1]) * 1e3
    nvsmi = None
    if "--nvsmi" in argv:
        nvsmi = argv[argv.index("--nvsmi") + 1]
    out = analyze(run_dir, skip_s, bin_s, quiet, hidden_rows, scanout_ns, nvsmi)
    path = os.path.join(run_dir, "analysis.txt")
    with open(path, "w") as f:
        f.write("\n".join(out) + "\n")
    if quiet:
        print(f"wrote {path} ({len(out)} lines)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
