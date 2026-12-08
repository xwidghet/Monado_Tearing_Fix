#!/usr/bin/env python3
# Copyright 2026, Monado contributors.
# SPDX-License-Identifier: BSL-1.0
"""Kernel DRM vblank timestamps for the HMD CRTC, independent of the Vulkan stack.

Opens /dev/dri/cardN as a plain (non-master) client, finds the CRTC driving the HMD
connector (the one with a Valve "VLV" EDID unless --connector is given) and uses
DRM_IOCTL_CRTC_GET_SEQUENCE / DRM_IOCTL_CRTC_QUEUE_SEQUENCE. Read only: no mode setting,
no master.

  drm_vblank.py probe [--connector DP-3] [--wait S]
      ids, kernel mode timings, connector/CRTC properties, a burst of GET_SEQUENCE reads
  drm_vblank.py log SECONDS OUT.csv [--connector DP-3] [--wait S]
      every vblank event of the CRTC: seq, time_ns (kernel), read_ns (when read)

--wait S: wait up to S seconds for the CRTC to become active (HMD lit by the service).
Times are CLOCK_MONOTONIC ns when DRM_CAP_TIMESTAMP_MONOTONIC is 1, the clock Monado uses.
Stdlib only.
"""

import ctypes
import errno
import fcntl
import glob
import os
import select
import sys
import time

c_u16 = ctypes.c_uint16
c_u32 = ctypes.c_uint32
c_u64 = ctypes.c_uint64
c_s64 = ctypes.c_int64


def iowr(nr, struct):
    return (3 << 30) | (ctypes.sizeof(struct) << 16) | (ord("d") << 8) | nr


class GetCap(ctypes.Structure):
    _fields_ = [("capability", c_u64), ("value", c_u64)]


class CardRes(ctypes.Structure):
    _fields_ = [("fb_id_ptr", c_u64), ("crtc_id_ptr", c_u64), ("connector_id_ptr", c_u64),
                ("encoder_id_ptr", c_u64), ("count_fbs", c_u32), ("count_crtcs", c_u32),
                ("count_connectors", c_u32), ("count_encoders", c_u32), ("min_width", c_u32),
                ("max_width", c_u32), ("min_height", c_u32), ("max_height", c_u32)]


class ModeInfo(ctypes.Structure):
    _fields_ = [("clock", c_u32), ("hdisplay", c_u16), ("hsync_start", c_u16), ("hsync_end", c_u16),
                ("htotal", c_u16), ("hskew", c_u16), ("vdisplay", c_u16), ("vsync_start", c_u16),
                ("vsync_end", c_u16), ("vtotal", c_u16), ("vscan", c_u16), ("vrefresh", c_u32),
                ("flags", c_u32), ("type", c_u32), ("name", ctypes.c_char * 32)]


class Crtc(ctypes.Structure):
    _fields_ = [("set_connectors_ptr", c_u64), ("count_connectors", c_u32), ("crtc_id", c_u32),
                ("fb_id", c_u32), ("x", c_u32), ("y", c_u32), ("gamma_size", c_u32),
                ("mode_valid", c_u32), ("mode", ModeInfo)]


class Encoder(ctypes.Structure):
    _fields_ = [("encoder_id", c_u32), ("encoder_type", c_u32), ("crtc_id", c_u32),
                ("possible_crtcs", c_u32), ("possible_clones", c_u32)]


class Connector(ctypes.Structure):
    _fields_ = [("encoders_ptr", c_u64), ("modes_ptr", c_u64), ("props_ptr", c_u64),
                ("prop_values_ptr", c_u64), ("count_modes", c_u32), ("count_props", c_u32),
                ("count_encoders", c_u32), ("encoder_id", c_u32), ("connector_id", c_u32),
                ("connector_type", c_u32), ("connector_type_id", c_u32), ("connection", c_u32),
                ("mm_width", c_u32), ("mm_height", c_u32), ("subpixel", c_u32), ("pad", c_u32)]


class ObjGetProps(ctypes.Structure):
    _fields_ = [("props_ptr", c_u64), ("prop_values_ptr", c_u64), ("count_props", c_u32),
                ("obj_id", c_u32), ("obj_type", c_u32)]


class GetProperty(ctypes.Structure):
    _fields_ = [("values_ptr", c_u64), ("enum_blob_ptr", c_u64), ("prop_id", c_u32), ("flags", c_u32),
                ("name", ctypes.c_char * 32), ("count_values", c_u32), ("count_enum_blobs", c_u32)]


class GetSequence(ctypes.Structure):
    _fields_ = [("crtc_id", c_u32), ("active", c_u32), ("sequence", c_u64), ("sequence_ns", c_s64)]


class QueueSequence(ctypes.Structure):
    _fields_ = [("crtc_id", c_u32), ("flags", c_u32), ("sequence", c_u64), ("user_data", c_u64)]


IOCTL_GET_CAP = iowr(0x0C, GetCap)
IOCTL_CRTC_GET_SEQUENCE = iowr(0x3B, GetSequence)
IOCTL_CRTC_QUEUE_SEQUENCE = iowr(0x3C, QueueSequence)
IOCTL_MODE_GETRESOURCES = iowr(0xA0, CardRes)
IOCTL_MODE_GETCRTC = iowr(0xA1, Crtc)
IOCTL_MODE_GETENCODER = iowr(0xA6, Encoder)
IOCTL_MODE_GETCONNECTOR = iowr(0xA7, Connector)
IOCTL_MODE_GETPROPERTY = iowr(0xAA, GetProperty)
IOCTL_MODE_OBJ_GETPROPERTIES = iowr(0xB9, ObjGetProps)

CAP_TIMESTAMP_MONOTONIC = 0x6
CRTC_SEQUENCE_NEXT_ON_MISS = 0x2
EVENT_CRTC_SEQUENCE = 0x03
OBJECT_CRTC = 0xCCCCCCCC
OBJECT_CONNECTOR = 0xC0C0C0C0
CONNECTOR_NAMES = {1: "VGA", 2: "DVI-I", 3: "DVI-D", 10: "DP", 11: "HDMI-A", 14: "eDP"}


def ioctl(fd, req, arg):
    fcntl.ioctl(fd, req, arg, True)
    return arg


def find_hmd_connector():
    """card name and connector name of the first connector with a Valve (VLV) EDID."""
    for path in sorted(glob.glob("/sys/class/drm/card*-*/edid")):
        with open(path, "rb") as f:
            edid = f.read()
        if len(edid) >= 128 and edid[8] == 0x59 and edid[9] == 0x96:
            name = os.path.basename(os.path.dirname(path))  # card1-DP-3
            card, conn = name.split("-", 1)
            return card, conn
    return None, None


def u32_array(n):
    return (c_u32 * max(n, 1))()


def resources(fd):
    res = ioctl(fd, IOCTL_MODE_GETRESOURCES, CardRes())
    crtcs, conns, encs = u32_array(res.count_crtcs), u32_array(res.count_connectors), u32_array(res.count_encoders)
    res2 = CardRes(crtc_id_ptr=ctypes.addressof(crtcs), connector_id_ptr=ctypes.addressof(conns),
                   encoder_id_ptr=ctypes.addressof(encs), count_crtcs=res.count_crtcs,
                   count_connectors=res.count_connectors, count_encoders=res.count_encoders)
    ioctl(fd, IOCTL_MODE_GETRESOURCES, res2)
    return (list(crtcs[:res2.count_crtcs]), list(conns[:res2.count_connectors]), list(encs[:res2.count_encoders]))


def connector_name(c):
    return f"{CONNECTOR_NAMES.get(c.connector_type, str(c.connector_type))}-{c.connector_type_id}"


def properties(fd, obj_id, obj_type):
    p = ioctl(fd, IOCTL_MODE_OBJ_GETPROPERTIES, ObjGetProps(obj_id=obj_id, obj_type=obj_type))
    n = p.count_props
    ids, vals = u32_array(n), (c_u64 * max(n, 1))()
    p2 = ObjGetProps(props_ptr=ctypes.addressof(ids), prop_values_ptr=ctypes.addressof(vals), count_props=n,
                     obj_id=obj_id, obj_type=obj_type)
    ioctl(fd, IOCTL_MODE_OBJ_GETPROPERTIES, p2)
    out = []
    for i in range(min(n, p2.count_props)):
        gp = ioctl(fd, IOCTL_MODE_GETPROPERTY, GetProperty(prop_id=ids[i]))
        out.append((gp.name.decode(errors="replace"), vals[i]))
    return out


def crtc_by_mode(fd, crtcs, width, height):
    """A CRTC scanning out a width x height mode, for when the connector has no CRTC in
    DRM state (NVIDIA direct mode drives the head through NVKMS)."""
    for crtc_id in crtcs:
        crtc = ioctl(fd, IOCTL_MODE_GETCRTC, Crtc(crtc_id=crtc_id))
        if crtc.mode_valid and crtc.mode.hdisplay == width and crtc.mode.vdisplay == height:
            return crtc_id
    return 0


def find_crtc(fd, want_conn, width=2880, height=1600):
    crtcs, conns, _ = resources(fd)
    for cid in conns:
        c = ioctl(fd, IOCTL_MODE_GETCONNECTOR, Connector(connector_id=cid))
        if connector_name(c) != want_conn:
            continue
        crtc_id = 0
        if c.encoder_id:
            enc = ioctl(fd, IOCTL_MODE_GETENCODER, Encoder(encoder_id=c.encoder_id))
            crtc_id = enc.crtc_id
        if not crtc_id:
            crtc_id = crtc_by_mode(fd, crtcs, width, height)
        return cid, c, crtc_id, crtcs
    return None, None, 0, crtcs


def print_all_crtcs(fd, crtcs):
    for crtc_id in crtcs:
        crtc = ioctl(fd, IOCTL_MODE_GETCRTC, Crtc(crtc_id=crtc_id))
        line = f"  CRTC {crtc_id}: mode_valid {crtc.mode_valid} fb {crtc.fb_id}"
        if crtc.mode_valid:
            m = crtc.mode
            line += f" {m.hdisplay}x{m.vdisplay} clock {m.clock} vtotal {m.vtotal} vrefresh {m.vrefresh}"
        try:
            s = get_sequence(fd, crtc_id)
            line += f"  GET_SEQUENCE active {s.active} seq {s.sequence} ts {s.sequence_ns}"
        except OSError as e:
            line += f"  GET_SEQUENCE {errno.errorcode.get(e.errno, e.errno)}"
        print(line)


def get_sequence(fd, crtc_id):
    return ioctl(fd, IOCTL_CRTC_GET_SEQUENCE, GetSequence(crtc_id=crtc_id))


def open_card(card):
    fd = os.open(f"/dev/dri/{card}", os.O_RDWR | os.O_CLOEXEC)
    mono = ioctl(fd, IOCTL_GET_CAP, GetCap(capability=CAP_TIMESTAMP_MONOTONIC)).value
    return fd, mono


def wait_active(fd, crtc_id, wait_s):
    deadline = time.monotonic() + wait_s
    while True:
        try:
            s = get_sequence(fd, crtc_id)
            if s.active:
                return True
        except OSError:
            pass
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.2)


def describe_mode(m):
    period_ns = m.htotal * m.vtotal * 1e6 / m.clock if m.clock else 0
    line_us = m.htotal * 1e3 / m.clock if m.clock else 0
    vblank = m.vtotal - m.vdisplay
    return (f"{m.name.decode(errors='replace')} clock {m.clock} kHz  h {m.hdisplay}/{m.hsync_start}/{m.hsync_end}/"
            f"{m.htotal}  v {m.vdisplay}/{m.vsync_start}/{m.vsync_end}/{m.vtotal}  vrefresh {m.vrefresh}  "
            f"flags 0x{m.flags:x}\n    period {period_ns:.1f} ns, line {line_us:.4f} us, vblank {vblank} lines "
            f"= {vblank * line_us:.1f} us (front porch {m.vsync_start - m.vdisplay}, sync "
            f"{m.vsync_end - m.vsync_start}, back porch {m.vtotal - m.vsync_end})")


def resolve(argv):
    card, conn = find_hmd_connector()
    if "--connector" in argv:
        conn = argv[argv.index("--connector") + 1]
        card = card or "card1"
    wait_s = float(argv[argv.index("--wait") + 1]) if "--wait" in argv else 0.0
    if not conn:
        raise SystemExit("no connector with a VLV EDID; pass --connector")
    return card, conn, wait_s


def cmd_probe(argv):
    card, conn, wait_s = resolve(argv)
    fd, mono = open_card(card)
    print(f"/dev/dri/{card} opened (plain client), DRM_CAP_TIMESTAMP_MONOTONIC={mono}")
    cid, c, crtc_id, crtcs = find_crtc(fd, conn)
    if cid is None:
        raise SystemExit(f"connector {conn} not found")
    print(f"connector {conn}: id {cid}, connection {c.connection}, encoder {c.encoder_id}, CRTC {crtc_id}, "
          f"{c.mm_width}x{c.mm_height} mm, all CRTCs {crtcs}")
    for name, val in properties(fd, cid, OBJECT_CONNECTOR):
        print(f"    connector prop {name} = {val}")
    if wait_s and not crtc_id:
        deadline = time.monotonic() + wait_s
        while not crtc_id and time.monotonic() < deadline:
            time.sleep(0.2)
            cid, c, crtc_id, crtcs = find_crtc(fd, conn)
    print("all CRTCs:")
    print_all_crtcs(fd, crtcs)
    if not crtc_id:
        print("no CRTC for the connector, none with a 2880x1600 mode")
        return 1
    if wait_s and not wait_active(fd, crtc_id, wait_s):
        print(f"CRTC {crtc_id} not active after {wait_s} s")
    crtc = ioctl(fd, IOCTL_MODE_GETCRTC, Crtc(crtc_id=crtc_id))
    print(f"CRTC {crtc_id}: mode_valid {crtc.mode_valid}, fb {crtc.fb_id}")
    if crtc.mode_valid:
        print("    " + describe_mode(crtc.mode))
    for name, val in properties(fd, crtc_id, OBJECT_CRTC):
        print(f"    CRTC prop {name} = {val}")
    try:
        prev = None
        for _ in range(40):
            now = time.monotonic_ns()
            s = get_sequence(fd, crtc_id)
            if prev is None or s.sequence != prev[0]:
                d = f"  +{s.sequence - prev[0]} seq in {(s.sequence_ns - prev[1]) / 1e3:.1f} us" if prev else ""
                print(f"    GET_SEQUENCE active {s.active} seq {s.sequence} ts {s.sequence_ns} "
                      f"(now - ts {(now - s.sequence_ns) / 1e3:.1f} us){d}")
                prev = (s.sequence, s.sequence_ns)
            time.sleep(0.003)
    except OSError as e:
        print(f"GET_SEQUENCE failed: {errno.errorcode.get(e.errno, e.errno)} {e.strerror}")
        return 1
    return 0


def queue(fd, crtc_id, seq, tag):
    ioctl(fd, IOCTL_CRTC_QUEUE_SEQUENCE,
          QueueSequence(crtc_id=crtc_id, flags=CRTC_SEQUENCE_NEXT_ON_MISS, sequence=seq, user_data=tag))


def cmd_log(argv):
    seconds, out = float(argv[0]), argv[1]
    card, conn, wait_s = resolve(argv[2:])
    fd, mono = open_card(card)
    cid, _, crtc_id, _ = find_crtc(fd, conn)
    if not crtc_id and wait_s:
        deadline = time.monotonic() + wait_s
        while not crtc_id and time.monotonic() < deadline:
            time.sleep(0.2)
            cid, _, crtc_id, _ = find_crtc(fd, conn)
    if not crtc_id:
        raise SystemExit(f"{conn}: no CRTC")
    if wait_s and not wait_active(fd, crtc_id, wait_s):
        raise SystemExit(f"CRTC {crtc_id} not active")
    s = get_sequence(fd, crtc_id)
    queue(fd, crtc_id, s.sequence + 1, 0)
    queue(fd, crtc_id, s.sequence + 2, 0)
    end = time.monotonic_ns() + int(seconds * 1e9)
    n = 0
    with open(out, "w") as f:
        f.write(f"# card {card} connector {conn} crtc {crtc_id} monotonic {mono}\n")
        f.write("seq,time_ns,read_ns\n")
        while time.monotonic_ns() < end:
            r, _, _ = select.select([fd], [], [], 0.5)
            if not r:
                continue
            buf = os.read(fd, 4096)
            read_ns = time.monotonic_ns()
            off = 0
            while off + 8 <= len(buf):
                etype = int.from_bytes(buf[off:off + 4], "little")
                elen = int.from_bytes(buf[off + 4:off + 8], "little")
                if etype == EVENT_CRTC_SEQUENCE and elen >= 32:
                    t_ns = int.from_bytes(buf[off + 16:off + 24], "little", signed=True)
                    seq = int.from_bytes(buf[off + 24:off + 32], "little")
                    f.write(f"{seq},{t_ns},{read_ns}\n")
                    n += 1
                    queue(fd, crtc_id, seq + 2, 0)
                off += max(elen, 8)
    print(f"drm_vblank: {n} events from CRTC {crtc_id} ({conn}) -> {out}")
    return 0


def main(argv):
    if not argv or argv[0] not in ("probe", "log"):
        print(__doc__, file=sys.stderr)
        return 2
    try:
        return cmd_probe(argv[1:]) if argv[0] == "probe" else cmd_log(argv[1:])
    except OSError as e:
        print(f"drm_vblank: {errno.errorcode.get(e.errno, e.errno)} {e.strerror}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
