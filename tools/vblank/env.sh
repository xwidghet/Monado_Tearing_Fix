# Copyright 2026, Monado contributors.
# SPDX-License-Identifier: BSL-1.0
#
# Service environment, sourced by run.sh. Mirrors the selected Envision profile
# cc760a89 "FBT Lighthouse Driver_UNFUCK_MONADO" (~/.config/envision/envision.json),
# which is identical to profile a2fb48d7 apart from LD_LIBRARY_PATH.
#
# Not copied: LD_LIBRARY_PATH (points at an Envision prefix; we run from ./build).

# Profile "environment" block.
export XRT_CURATED_GUI=1
export U_PACING_COMP_TIME_FRACTION_PERCENT=90
export XRT_COMPOSITOR_DESIRED_MODE=2
export XRT_COMPOSITOR_SCALE_PERCENTAGE=140
export XRT_COMPOSITOR_FORCE_NVIDIA=1
export XRT_COMPOSITOR_USE_PRESENT_WAIT=1
export U_PACING_APP_MIN_TIME_MS=10
export XRT_JSON_LOG=1
export XRT_COMPOSITOR_PRINT_MODES=1
export XRT_DEBUG_GUI=1
export U_PACING_APP_IMMEDIATE_WAIT_FRAME_RETURN=1
export U_PACING_LIVE_STATS=1
export XRT_COMPOSITOR_COMPUTE=1
export U_PACING_APP_USE_MIN_FRAME_PERIOD=1

# Envision global_preferences.env_vars.
export LH_DISCOVER_WAIT_MS=15000

# Envision adds these at launch for lighthouse_driver = "SteamVR".
export LH_DRIVER=steamvr
export STEAMVR_LH_ENABLE=1

# Fork additions, not in the Envision profile.
# Pin the HMD to its 120 Hz-only EDID (edid_id 10). It has a single mode, so
# XRT_COMPOSITOR_DESIRED_MODE is not needed (index 2 would only log an error).
export LH_SETTINGS="driver_lighthouse/forceSoloEdid=1;steamvr/preferredRefreshRate=120"
unset XRT_COMPOSITOR_DESIRED_MODE
# LH_EDID_RECOVER defaults to 1: if the GPU only has NVIDIA's fallback EDID for
# the HMD, the service makes the HMD re-plug its display link at startup (see
# NOTES.md, "Headset init failure").
