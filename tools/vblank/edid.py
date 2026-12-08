#!/usr/bin/env python3
# Copyright 2026, Monado contributors.
# SPDX-License-Identifier: BSL-1.0
"""Parse detailed timings from an EDID: line time, vblank duration, period.

Usage:
  edid.py EDID_FILE                 list every detailed timing in the EDID
  edid.py --find [MFG]              list DRM connectors with an EDID
                                    (optionally only manufacturer MFG, e.g. VLV;
                                    then exits 1 if there is none)
  edid.py --find MFG --save OUT     copy the first matching EDID to OUT
  edid.py --state                   every DRM connector: status, enabled,
                                    dpms, EDID and modes (sysfs, read only)

Covers the base block DTDs, CTA-861 extension DTDs, and DisplayID
Type I (1.3, tag 0x03) and Type VII (2.0, tag 0x22) detailed timings.
"""

import glob
import os
import sys


class Mode:
    def __init__(self, source, pclk_hz, hactive, hblank, vactive, vblank, vfp, vsync):
        self.source = source
        self.pclk_hz = pclk_hz
        self.hactive = hactive
        self.htotal = hactive + hblank
        self.vactive = vactive
        self.vblank_lines = vblank
        self.vtotal = vactive + vblank
        self.vfp = vfp
        self.vsync = vsync
        self.vbp = vblank - vfp - vsync

    @property
    def line_time_ns(self):
        return self.htotal * 1e9 / self.pclk_hz

    @property
    def period_ns(self):
        return self.vtotal * self.line_time_ns

    @property
    def refresh_hz(self):
        return 1e9 / self.period_ns

    @property
    def vblank_ns(self):
        return self.vblank_lines * self.line_time_ns

    def describe(self):
        return (
            f"{self.source:10s} {self.hactive}x{self.vactive} @ {self.refresh_hz:8.4f} Hz  "
            f"pclk {self.pclk_hz / 1e6:8.3f} MHz  htotal {self.htotal}  vtotal {self.vtotal}  "
            f"vblank {self.vblank_lines} lines (fp {self.vfp}, sync {self.vsync}, bp {self.vbp})  "
            f"line {self.line_time_ns / 1e3:.4f} us  vblank {self.vblank_ns / 1e6:.4f} ms  "
            f"period {self.period_ns / 1e6:.6f} ms"
        )


def le16(b, i):
    return b[i] | (b[i + 1] << 8)


def le24(b, i):
    return b[i] | (b[i + 1] << 8) | (b[i + 2] << 16)


def parse_dtd(d, source):
    """18 byte VESA detailed timing descriptor, None for display descriptors."""
    pclk = le16(d, 0) * 10_000
    if pclk == 0:
        return None
    hactive = d[2] | ((d[4] & 0xF0) << 4)
    hblank = d[3] | ((d[4] & 0x0F) << 8)
    vactive = d[5] | ((d[7] & 0xF0) << 4)
    vblank = d[6] | ((d[7] & 0x0F) << 8)
    vfp = (d[10] >> 4) | ((d[11] & 0x0C) << 2)
    vsync = (d[10] & 0x0F) | ((d[11] & 0x03) << 4)
    return Mode(source, pclk, hactive, hblank, vactive, vblank, vfp, vsync)


def parse_displayid_timing(d, source, pclk_unit_hz):
    """20 byte DisplayID Type I / Type VII detailed timing, fields stored minus one."""
    pclk = (le24(d, 0) + 1) * pclk_unit_hz
    hactive = le16(d, 4) + 1
    hblank = le16(d, 6) + 1
    vactive = le16(d, 12) + 1
    vblank = le16(d, 14) + 1
    vfp = (le16(d, 16) & 0x7FFF) + 1
    vsync = le16(d, 18) + 1
    return Mode(source, pclk, hactive, hblank, vactive, vblank, vfp, vsync)


def parse_displayid(block, source):
    modes = []
    section_len = block[2]
    i = 5
    end = min(5 + section_len, len(block) - 1)
    while i + 3 <= end:
        tag, length = block[i], block[i + 2]
        payload = block[i + 3 : i + 3 + length]
        if tag in (0x03, 0x22):
            unit = 10_000 if tag == 0x03 else 1_000
            name = "DisplayID-I" if tag == 0x03 else "DisplayID-VII"
            for j in range(0, len(payload) - 19, 20):
                modes.append(parse_displayid_timing(payload[j : j + 20], f"{source}:{name}", unit))
        if tag == 0 and length == 0:
            break
        i += 3 + length
    return modes


def parse_modes(edid):
    if len(edid) < 128 or edid[0:8] != b"\x00\xff\xff\xff\xff\xff\xff\x00":
        raise ValueError("not an EDID")
    modes = []
    for k, off in enumerate((54, 72, 90, 108)):
        m = parse_dtd(edid[off : off + 18], f"base-dtd{k}")
        if m:
            modes.append(m)
    for e in range(1, edid[126] + 1):
        block = edid[128 * e : 128 * (e + 1)]
        if len(block) < 128:
            break
        if block[0] == 0x02:  # CTA-861
            d = block[2]
            for off in range(d, 127 - 17, 18):
                m = parse_dtd(block[off : off + 18], f"cta{e}")
                if m is None:
                    break
                modes.append(m)
        elif block[0] == 0x70:  # DisplayID
            modes.extend(parse_displayid(block, f"ext{e}"))
    return modes


def manufacturer(edid):
    v = (edid[8] << 8) | edid[9]
    return "".join(chr(((v >> s) & 0x1F) + ord("A") - 1) for s in (10, 5, 0))


def monitor_name(edid):
    for off in (54, 72, 90, 108):
        d = edid[off : off + 18]
        if d[0:3] == b"\x00\x00\x00" and d[3] == 0xFC:
            return d[5:18].split(b"\n")[0].decode("ascii", "replace").strip()
    return ""


def closest_mode(modes, period_ns):
    return min(modes, key=lambda m: abs(m.period_ns - period_ns))


def read_text(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError:
        return "?"


def print_drm_state():
    """Every DRM connector: status, enabled, dpms, EDID summary, modes (sysfs, read only)."""
    for conn in sorted(glob.glob("/sys/class/drm/card*-*")):
        if not os.path.exists(os.path.join(conn, "status")):
            continue
        with open(os.path.join(conn, "edid"), "rb") as f:
            edid = f.read()
        ident = f"{manufacturer(edid)} '{monitor_name(edid)}' {len(edid)} bytes" if len(edid) >= 128 else "no EDID"
        modes = read_text(os.path.join(conn, "modes")).split()
        print(f"{os.path.basename(conn)}: status={read_text(os.path.join(conn, 'status'))} "
              f"enabled={read_text(os.path.join(conn, 'enabled'))} dpms={read_text(os.path.join(conn, 'dpms'))} "
              f"edid={ident} modes={len(modes)} {' '.join(modes[:4])}")


def find_connectors(mfg=None):
    found = []
    for path in sorted(glob.glob("/sys/class/drm/card*-*/edid")):
        with open(path, "rb") as f:
            edid = f.read()
        if len(edid) < 128:
            continue
        if mfg and manufacturer(edid) != mfg:
            continue
        found.append((path, edid))
    return found


def main(argv):
    if len(argv) >= 1 and argv[0] == "--state":
        print_drm_state()
        return 0

    if len(argv) >= 1 and argv[0] == "--find":
        mfg = argv[1] if len(argv) >= 2 and not argv[1].startswith("--") else None
        found = find_connectors(mfg)
        if "--save" in argv:
            out = argv[argv.index("--save") + 1]
            if not found:
                print(f"edid.py: no connector with manufacturer {mfg}", file=sys.stderr)
                return 1
            with open(out, "wb") as f:
                f.write(found[0][1])
            print(f"saved {found[0][0]} -> {out}")
            return 0
        for path, edid in found:
            print(f"{os.path.dirname(path)}: {manufacturer(edid)} '{monitor_name(edid)}' {len(edid)} bytes")
        # With a manufacturer given, exit status tells whether one was found.
        return 0 if found or not mfg else 1

    if len(argv) != 1:
        print(__doc__, file=sys.stderr)
        return 2

    with open(argv[0], "rb") as f:
        edid = f.read()
    print(f"{manufacturer(edid)} '{monitor_name(edid)}'")
    for m in parse_modes(edid):
        print(m.describe())
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
