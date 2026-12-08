# Copyright 2026, Monado contributors.
# SPDX-License-Identifier: BSL-1.0
#
# Service environment, sourced by run.sh. Mirrors the selected Envision profile
# cc760a89 "FBT Lighthouse Driver_UNFUCK_MONADO" (~/.config/envision/envision.json)
# as of 2026-12-08 02:50, after the user applied the settings recommendations
# (no comp time fraction / app min time / immediate wait frame return, min
# frame period off, LH_REFRESH_RATE=120).
#
# Not copied: LD_LIBRARY_PATH (points at an Envision prefix; we run from ./build).

# Profile "environment" block.
export XRT_DEBUG_GUI=1
export XRT_COMPOSITOR_COMPUTE=1
export XRT_COMPOSITOR_FORCE_NVIDIA=1
export LH_REFRESH_RATE=120
export XRT_COMPOSITOR_SCALE_PERCENTAGE=140
export U_PACING_LIVE_STATS=1
export XRT_CURATED_GUI=1
export XRT_COMPOSITOR_PRINT_MODES=1
export U_PACING_APP_USE_MIN_FRAME_PERIOD=0
export XRT_COMPOSITOR_USE_PRESENT_WAIT=1
export XRT_JSON_LOG=1
# The profile still sets XRT_COMPOSITOR_DESIRED_MODE=2 (to be removed): with
# LH_REFRESH_RATE=120 the HMD exposes one mode, so index 2 only logs an error.

# Envision global_preferences.env_vars.
export LH_DISCOVER_WAIT_MS=15000

# Envision adds these at launch for lighthouse_driver = "SteamVR".
export LH_DRIVER=steamvr
export STEAMVR_LH_ENABLE=1

# Fork default, nothing to set: LH_EDID_RECOVER=1. If the GPU only has NVIDIA's
# fallback EDID for the HMD, the service makes the HMD re-plug its display link
# at startup (see NOTES.md, "Headset init failure").
