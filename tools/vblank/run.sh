#!/usr/bin/env bash
# Copyright 2026, Monado contributors.
# SPDX-License-Identifier: BSL-1.0
#
# Run the dev build of monado-service plus one OpenXR client for N seconds,
# collecting logs, then stop both cleanly.
#
# Usage: tools/vblank/run.sh [seconds] [KEY=VALUE ...]
#
# KEY=VALUE arguments are exported for the service and client after
# tools/vblank/env.sh, so they override it (e.g. XRT_COMPOSITOR_VBLANK_LOG=1).
#
# Environment knobs:
#   VBLANK_LOG_ROOT  where per-run log dirs go (default: <repo>/vblank-logs)
#   VBLANK_CLIENT    client command line (default: "hello_xr -g Vulkan2")
#   Anything else already in the environment also overrides env.sh.

set -euo pipefail

DURATION="${1:-30}"
shift || true

SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${SRC_DIR}/build"
SERVICE="${BUILD_DIR}/src/xrt/targets/service/monado-service"
RUNTIME_JSON="${BUILD_DIR}/openxr_monado-dev.json"
LOG_ROOT="${VBLANK_LOG_ROOT:-${SRC_DIR}/vblank-logs}"
SOCKET="${XDG_RUNTIME_DIR:?XDG_RUNTIME_DIR not set}/monado_comp_ipc"

die() {
	echo "run.sh: $*" >&2
	exit 1
}

socket_is_listening() {
	ss -xlH | grep -q -F "${SOCKET} "
}

# 1. No other service may be running: two services fight over the HMD.
#    A leftover socket file with no listener is fine: the service removes
#    stale sockets itself (ipc_server_mainloop_linux.c, pidfile-guarded).
if pgrep -a -x monado-service; then
	die "another monado-service is running (see above); stop it first"
fi
if socket_is_listening; then
	die "something is listening on ${SOCKET} (systemd socket unit?); stop it first"
fi

# 2. Binary present, and a way to give it CAP_SYS_NICE (SCHED_FIFO threads and
#    a REALTIME GPU queue; timing data without it is invalid).
#    Preferred: a stable copy of setpriv with cap_sys_nice in its permitted set
#    hands the capability to the service as an *ambient* capability. Rebuilds
#    relink monado-service and drop its file caps, but never touch this
#    launcher, so no sudo is needed per build. One-time setup:
#      sudo setcap cap_sys_nice=p tools/vblank/bin/setpriv-sysnice
#    Fallback: file caps on monado-service itself (re-apply after every build).
[ -x "${SERVICE}" ] || die "service not built: ${SERVICE}"
[ -f "${RUNTIME_JSON}" ] || die "runtime manifest missing: ${RUNTIME_JSON}"
LAUNCHER="${SRC_DIR}/tools/vblank/bin/setpriv-sysnice"
if [ -x "${LAUNCHER}" ] && getcap "${LAUNCHER}" | grep -q 'cap_sys_nice=p'; then
	SERVICE_CMD=("${LAUNCHER}" --inh-caps +sys_nice --ambient-caps +sys_nice -- "${SERVICE}")
	CAP_METHOD="ambient via ${LAUNCHER}"
elif getcap "${SERVICE}" | grep -q 'cap_sys_nice=eip'; then
	SERVICE_CMD=("${SERVICE}")
	CAP_METHOD="file caps on ${SERVICE}"
else
	die "no CAP_SYS_NICE source; one-time fix: sudo setcap cap_sys_nice=p ${LAUNCHER}"
fi

# 3. Environment. Values already set by the caller win over env.sh.
CALLER_ENV="$(export -p)"
# shellcheck source=tools/vblank/env.sh
source "${SRC_DIR}/tools/vblank/env.sh"
# Harness-only: the backgrounded service's stdin is /dev/null, which epoll rejects.
export XRT_NO_STDIN=1
eval "${CALLER_ENV}"
for kv in "$@"; do
	case "${kv}" in
	[A-Za-z_]*=*) export "${kv?}" ;;
	*) die "expected KEY=VALUE argument, got '${kv}'" ;;
	esac
done
CLIENT="${VBLANK_CLIENT:-hello_xr -g Vulkan2}"

# The Index re-plugs its DP link when the service stops. If the GPU then fails
# to read its EDID, NVIDIA keeps a generic fallback EDID (manufacturer NVD)
# and direct mode fails with "NVIDIA could not find any HMDs". With
# LH_EDID_RECOVER=1 the service makes the HMD re-plug again at startup.
if [ "${VBLANK_SKIP_EDID_CHECK:-0}" != 1 ] && ! python3 -I "${SRC_DIR}/tools/vblank/edid.py" --find VLV > /dev/null; then
	python3 -I "${SRC_DIR}/tools/vblank/edid.py" --state >&2
	if [ "${LH_EDID_RECOVER:-0}" -ge 1 ]; then
		echo "run.sh: no Index EDID on the HMD connector; LH_EDID_RECOVER=${LH_EDID_RECOVER} will re-plug the HMD" >&2
	else
		die "no Index EDID on the HMD connector (see above); set LH_EDID_RECOVER=1 or VBLANK_SKIP_EDID_CHECK=1"
	fi
fi

RUN_DIR="${LOG_ROOT}/$(date +%Y%m%d-%H%M%S)"
mkdir -p "${RUN_DIR}"
export XRT_COMPOSITOR_VBLANK_LOG_DIR="${XRT_COMPOSITOR_VBLANK_LOG_DIR:-${RUN_DIR}}"

{
	echo "date: $(date -Is)"
	echo "commit: $(git -C "${SRC_DIR}" rev-parse HEAD)"
	echo "dirty: $(git -C "${SRC_DIR}" status --porcelain --untracked-files=no | wc -l) files"
	echo "duration_s: ${DURATION}"
	echo "client: ${CLIENT}"
	echo "cap_sys_nice: ${CAP_METHOD}"
	echo "--- env ---"
	env | grep -E '^(XRT_|U_PACING_|LH_|STEAMVR_)' | sort
} > "${RUN_DIR}/run-info.txt"

SERVICE_PID=""
CLIENT_PID=""

stop_pid() {
	local pid="$1" name="$2"
	[ -n "${pid}" ] || return 0
	kill -0 "${pid}" 2>/dev/null || return 0
	kill -INT "${pid}" 2>/dev/null || true
	for _ in $(seq 50); do
		kill -0 "${pid}" 2>/dev/null || return 0
		sleep 0.1
	done
	echo "run.sh: ${name} did not exit on SIGINT, sending SIGTERM" >&2
	kill -TERM "${pid}" 2>/dev/null || true
	for _ in $(seq 30); do
		kill -0 "${pid}" 2>/dev/null || return 0
		sleep 0.1
	done
	echo "run.sh: ${name} did not exit on SIGTERM, sending SIGKILL" >&2
	kill -KILL "${pid}" 2>/dev/null || true
}

stop_client() {
	[ -n "${CLIENT_PID}" ] || return 0
	# hello_xr exits cleanly on "any key" from stdin; try that first.
	if kill -0 "${CLIENT_PID}" 2>/dev/null; then
		printf '\n' >&3 2>/dev/null || true
		for _ in $(seq 50); do
			kill -0 "${CLIENT_PID}" 2>/dev/null || break
			sleep 0.1
		done
	fi
	stop_pid "${CLIENT_PID}" client
}

cleanup() {
	stop_client
	stop_pid "${SERVICE_PID}" service
	wait 2>/dev/null || true
	exec 3>&- 2>/dev/null || true
	rm -f "${RUN_DIR}/client.stdin"
}
trap cleanup EXIT INT TERM

# 4. Start the service and wait for its IPC socket.
"${SERVICE_CMD[@]}" > "${RUN_DIR}/service.log" 2>&1 &
SERVICE_PID=$!
echo "service pid ${SERVICE_PID} (${CAP_METHOD}), logs in ${RUN_DIR}"

for _ in $(seq 600); do
	socket_is_listening && break
	kill -0 "${SERVICE_PID}" 2>/dev/null || die "service exited during startup, see ${RUN_DIR}/service.log"
	sleep 0.1
done
socket_is_listening || die "service did not start listening within 60 s"

# Verify the running service really holds CAP_SYS_NICE (bit 23) in CapEff.
CAP_EFF="$(sed -n 's/^CapEff:[[:space:]]*//p' "/proc/${SERVICE_PID}/status")"
if (((0x${CAP_EFF} >> 23) & 1)); then
	echo "service CapEff=${CAP_EFF}: CAP_SYS_NICE present" | tee -a "${RUN_DIR}/run-info.txt"
else
	die "service CapEff=${CAP_EFF} lacks CAP_SYS_NICE; timing data would be invalid"
fi

# The HMD's EDID (mode timings for analyze.py), readable now that it is powered.
python3 -I "${SRC_DIR}/tools/vblank/edid.py" --find VLV --save "${RUN_DIR}/hmd-edid.bin" ||
	echo "run.sh: could not save the HMD EDID" >&2

# 5. Start the client against the dev runtime. Its stdin is a FIFO we hold
#    open (fd 3): hello_xr quits on EOF/keypress, so /dev/null won't do.
mkfifo "${RUN_DIR}/client.stdin"
exec 3<>"${RUN_DIR}/client.stdin"
# shellcheck disable=SC2086
XR_RUNTIME_JSON="${RUNTIME_JSON}" ${CLIENT} <&3 > "${RUN_DIR}/client.log" 2>&1 &
CLIENT_PID=$!
echo "client pid ${CLIENT_PID}, collecting for ${DURATION} s"

# 6. Collect.
for _ in $(seq "${DURATION}"); do
	kill -0 "${SERVICE_PID}" 2>/dev/null || die "service died, see ${RUN_DIR}/service.log"
	kill -0 "${CLIENT_PID}" 2>/dev/null || die "client died, see ${RUN_DIR}/client.log"
	sleep 1
done

# 7. Stop both (trap does the work).
cleanup
trap - EXIT INT TERM
echo "done: ${RUN_DIR}"
