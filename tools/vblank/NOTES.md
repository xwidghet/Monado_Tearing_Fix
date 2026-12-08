# vblank phase lock: working notes

## Phase 0: recon (2026-12-08), in progress

### Machine
- Session: KDE Plasma **Wayland** (`XDG_SESSION_TYPE=wayland`, XWayland on `:1`).
- GPU: RTX 3090, NVIDIA Vulkan driver 615.78.8.0.
- DRM connectors (card1): `DP-3` = Valve `Index HMD` (EDID VLV 0x91a8), `HDMI-A-1` = Samsung
  Odyssey G90XF (the VRR desktop monitor).
- `VK_KHR_display` on the 3090 enumerates only `Samsung Odyssey G90XF (HDMI-0)`. The Index is
  **not** listed.
- Device extensions present: `VK_EXT_display_control`, `VK_EXT_display_surface_counter` (inst),
  `VK_KHR_present_id`, `VK_KHR_present_wait`, `VK_KHR_present_id2`, `VK_KHR_present_wait2`,
  `VK_EXT_present_timing` (rev 3), `VK_EXT_acquire_drm_display`, `VK_EXT_acquire_xlib_display`.
  Not present: `VK_GOOGLE_display_timing`. (Device-level only; per-surface support still to be
  queried on the leased display surface.)
- Tools available: `vulkaninfo`, `/usr/bin/hello_xr`, python3 + numpy 2.5.4.

### Envision
- Profiles under `~/.local/share/envision/`: `a2fb48d7…` (xrservice @ `cdfc873450f8`, built
  2026-12-04), `47475bb5…` and `37674b80…` (both @ `01c1f6b23ab7`, 2026-08-20). The standalone
  `~/.local/share/envision/monado` checkout is also at `01c1f6b`.
- Active profile **not yet confirmed**: `~/.config/envision/envision.json` is not readable from
  this session yet. `a2fb48d7` is the most recently built.
- `a2fb48d7` build: RelWithDebInfo, `XRT_BUILD_DRIVER_STEAMVR_LIGHTHOUSE=ON`,
  `XRT_FEATURE_OPENXR_XDEV_SPACE=ON`, `XRT_HAVE_WAYLAND_DIRECT=ON`, `XRT_HAVE_OPENCV=ON`
  (OpenCV 5, `/usr/lib/cmake/opencv5`). Full list frozen in `configure.sh`.

### This clone vs Envision
- This clone: `v25.1.0` = `3b450e37b624` (2025-12-09). Envision `a2fb48d7`: `cdfc873450f8`
  (2026-12-04). **1256 commits apart**; `cdfc873` is not in this clone.
- Relevant upstream changes in that range: vblank thread raised to RT priority (`68c8240a7`),
  skip first vblank event (`a1d263698`), fake pacer O(1) predict (`244c0797d`),
  `present_id2`/`present_wait2` (`11a8535e5`, `2d10d0e79`), `XRT_COMPOSITOR_DESIRED_PRESENT_MODE`
  (`defb9f824`), `XRT_COMPOSITOR_USE_DISPLAY_TIMING` (`b1dd2ec08`), front-buffer rendering
  (`ad3a4b8ce`), scanout compensation (`95b320d41`), pacer API split into
  allocate_frame/predict_frame, `vk_convert_swapchain_timestamps_to_host` for present_timing.
- **`v25.1.0` does not configure with Envision's options on this system**: `XRT_HAVE_OPENCV=ON`
  fails because Arch ships OpenCV 5 and `v25.1.0` predates `e53d05955` "cmake: Support OpenCV 5".

### Compositor code (v25.1.0; same structure at cdfc873)
- Target selection: `XRT_COMPOSITOR_FORCE_*` env, then `detect()` loop. Only `direct_nvidia`
  has a real detect (NVIDIA + allowlisted name in `VK_KHR_display`), and the Index is not
  enumerated, so expect the fallback loop to pick **`direct_wayland` (KWin DRM lease,
  `vkAcquireDrmDisplayEXT`)**. To be confirmed from the service log.
- Present mode: `VK_PRESENT_MODE_FIFO_KHR` (`comp_settings.c`), 2 swapchain images.
- Pacer: `direct_wayland` and `direct_nvidia` force `COMP_TARGET_FORCE_FAKE_DISPLAY_TIMING`, so
  **`u_pc_fake`** (`u_pacing_compositor_fake.c`). Period = `1e12 / refreshRate(mHz)` from the
  chosen `VkDisplayModePropertiesKHR`.
- vblank thread **already exists** (`comp_target_swapchain.c`): after each present it
  registers one `VK_DISPLAY_EVENT_TYPE_FIRST_PIXEL_OUT_EXT` fence, waits on it, and stamps
  `os_monotonic_get_ns()` on wake. `update_timings` hands that to
  `u_pc_update_vblank_from_display_control`, which sets `last_present_time_ns = vblank`.
  So the fake pacer is **re-anchored to the vblank event every frame**, not purely open-loop.
  Started only when `has_EXT_display_control && cts->display != VK_NULL_HANDLE` (true for
  direct_wayland). `vkGetSwapchainCounterEXT` code exists but is `#if 0`.
- `present_id` is chained on every present when the present_wait feature is enabled;
  `vkWaitForPresentKHR` is only used if `XRT_COMPOSITOR_USE_PRESENT_WAIT=1` (default off).
- `direct_wayland` keeps the DRM lease fd open, so `drmCrtcGetSequence` /
  `drmCrtcQueueSequence` cross-checks are possible on this backend.

### Active profile and base (resolved)
- Selected Envision profile is **`cc760a89` "FBT Lighthouse Driver_UNFUCK_MONADO"**, with
  `xrservice_repo = file:///home/xwidghet/Development/Monado` (capital M, a path that does not
  exist; the clone is `~/Development/monado`). It has never been built. Its env and xrizer
  (`Mr-Zero88-FBT/xrizer` `experimental2`) are identical to `a2fb48d7`, which is the working
  reference build at `cdfc873`.
- Profile env (now in `env.sh`): `XRT_COMPOSITOR_FORCE_NVIDIA=1` (forces the
  `x11_direct_nvidia` target, overriding the auto-detect reasoning above),
  `XRT_COMPOSITOR_USE_PRESENT_WAIT=1`, `U_PACING_COMP_TIME_FRACTION_PERCENT=90`,
  `XRT_COMPOSITOR_DESIRED_MODE=2`, `XRT_COMPOSITOR_COMPUTE=1`, plus app-pacing and GUI vars.
  Envision also adds `LH_DRIVER=steamvr`, `STEAMVR_LH_ENABLE=1`, and global
  `LH_DISCOVER_WAIT_MS=15000`.
- **Since cleaned up by the user** (checked 2026-12-08 05:30): `cc760a89` now builds this
  branch from `~/Development/monado` and sets only `XRT_COMPOSITOR_PRINT_MODES=1`,
  `XRT_COMPOSITOR_USE_PRESENT_WAIT=1`, `LH_REFRESH_RATE=120`, `U_PACING_LIVE_STATS=1`,
  `XRT_COMPOSITOR_COMPUTE=1`, `XRT_JSON_LOG=1`, `XRT_COMPOSITOR_FORCE_NVIDIA=1`,
  `XRT_COMPOSITOR_SCALE_PERCENTAGE=140`, `XRT_CURATED_GUI=1`,
  `U_PACING_APP_USE_MIN_FRAME_PERIOD=0`, `XRT_DEBUG_GUI=1` (+ `LD_LIBRARY_PATH`). The
  audit below is about the old env, still present in unused profiles such as `a2fb48d7`.
- Branch `vblank-phase-lock` created at **`upstream/main` = `07c0fe1c9091`** (2026-12-07), at the
  user's request for the latest base. It is 2 commits past `cdfc873`, both in
  `t/constellation`, so no compositor or IPC difference.
- `configure.sh` options are byte-identical to `a2fb48d7`'s cache for all `XRT_*`,
  `BUILD_TESTING`, and `CMAKE_BUILD_TYPE` (verified with `diff`). `DRIVER_STEAMVR_LIGHTHOUSE: ON`.
  Build: 768/768 OK.

### Profile settings audit (source reading at 07c0fe1; to be confirmed with data)
User context: these were brute-force attempts at (a) tearing, (b) Monado not displaying
properly on the Index, (c) an app FPS limiter (lock VRChat to refresh/2).

| Variable | What the code does | Verdict |
|---|---|---|
| `XRT_COMPOSITOR_FORCE_NVIDIA=1` | target `x11_direct_nvidia`: XOpenDisplay (XWayland) + `vkAcquireXlibDisplayEXT`. Last-assigned `FORCE_*` wins (`comp_settings.c:180-214`). | Measure vs `FORCE_WAYLAND_DIRECT` (KWin lease). |
| `XRT_COMPOSITOR_DESIRED_MODE=2` | Raw index into the driver's mode list (`comp_window_direct.c:118-132`). Unset means most pixels, then highest refresh. Compositor period = 1e12/refreshRate(mHz) of that mode. | Fragile. Check which mode index 2 is in the log, and whether it matches SteamVR's configured frequency. |
| `XRT_COMPOSITOR_USE_PRESENT_WAIT=1` | Compositor blocks on `vkWaitForPresent(2)KHR` instead of the acquire-blocks trick (`comp_renderer.c:875-899`). | Probably keep, measure. |
| `U_PACING_COMP_TIME_FRACTION_PERCENT=90` | Fake pacer wakes 0.9·P before the predicted present (default max(20%, 3 ms)). FIFO-correct: ~7 ms extra latency at 90 Hz. Non-vblank-synced flips: flip lands ~10-25% down the scanout (tear near top). | Replace with the phase lock. |
| `U_PACING_APP_MIN_TIME_MS=10` | Min app time. With the 2 ms margin that's 12 ms > P at ≥90 Hz, so every prediction moves out one more frame (`u_pacing_app.c:346`). | Drop: +1 frame latency, does not limit FPS. |
| `U_PACING_APP_IMMEDIATE_WAIT_FRAME_RETURN=1` | `xrWaitFrame` returns immediately (`u_pacing_app.c:511`). Predictions step +P per call and run ahead; the app then blocks in `wait_for_scheduled_free` (multi comp). | Drop: adds latency and GPU waste. |
| `U_PACING_APP_USE_MIN_FRAME_PERIOD=1` | Disables Monado's automatic fallback to N·P when app cpu/draw/gpu > P (`u_pacing_app.c:302`). | Moot once a fixed divisor exists. |
| `XRT_COMPOSITOR_SCALE_PERCENTAGE=140` | Default is 140. | No-op. |
| `XRT_COMPOSITOR_COMPUTE=1` | Default is true on non-Android. | No-op. |
| `XRT_DEBUG_GUI`, `XRT_CURATED_GUI` | SDL debug window. | Preference. Costs desktop GPU/CPU. |
| `XRT_JSON_LOG`, `XRT_COMPOSITOR_PRINT_MODES`, `U_PACING_LIVE_STATS` | Logging only. | Harmless. |
| `LH_DISCOVER_WAIT_MS=15000` | Always waits the full window at startup (`steamvr_lh.cpp:376`). | Startup cost only. Keep if trackers need it. |

Older profiles: `FORCE_XCB=1` + `FORCE_WAYLAND_DIRECT=1` (`47475bb5`) means XCB *windowed*,
not direct mode. `XRT_COMPOSITOR_FORCE_NVIDIA_DISPLAY="Valve Index"` is a prefix match against
`"Valve Corporation Index HMD"` and never matches. The `\"Valve Index\"` variant also contains
literal quote characters.

### FPS limiter: feasibility
- The multi compositor only moves a frame from scheduled to delivered once the system
  display time is ≥ the frame's predicted display time - 0.5 ms
  (`comp_multi_compositor.c:947`), and reprojects the latest delivered frame every refresh.
  So a limiter only needs app pacing to predict every Nth vblank at a fixed phase. No IPC or
  state-tracker change is needed.
- Existing pieces: `calc_app_period` (N·P), `U_PACING_APP_ALIGN_PREDICTED_DISPLAY_TIME_TO_APP_PERIOD`.

### Baseline run (unmodified 07c0fe1, profile env), `vblank-logs/20261208-010539`
- Backend: **NVIDIA Direct-Mode** (`x11_direct_nvidia`, XWayland + `vkAcquireXlibDisplayEXT`).
  The Index *is* enumerated by `VK_KHR_display` once the service has powered the HMD on (it is
  absent from `vulkaninfo` while idle). So Monado holds **no DRM fd** on this backend, and the
  `drmCrtcGetSequence` cross-check is unavailable.
- Surface 2880x1600, `VK_FORMAT_A2B10G10R10_UNORM_PACK32`, **FIFO**, 2 images, swapchain created
  with `PRESENT_ID_2` + `PRESENT_WAIT_2` flags.
- `DESIRED_MODE=2` = **120 Hz**: pacer `estimated_frame_period` 8.332014 ms (refreshRate ≈
  120019 mHz). `comp_time` 7.498812 ms (90%).
- vblank event thread started. `VBlank Events` and `Multi Client Module` threads on
  SCHED_FIFO 99 (CAP_SYS_NICE works).
- Compositor timing (live stats): gpu median 0.099 ms / worst 0.471 ms, total_frame median
  0.294 ms / worst 3.236 ms. One "missed frame by 80 ms" at startup only.
- hello_xr reached FOCUSED; clean shutdown (`Server exiting: '0'`).
- Harness gotchas fixed in run.sh: `XRT_NO_STDIN=1` (epoll rejects /dev/null stdin), the client's
  stdin is a FIFO (hello_xr quits on EOF), and stale socket files are left to the service
  (it removes them itself under its pidfile lock).

### Environment fixes
- The user's global `~/.gitconfig` has `core.autocrlf=true`, which checked this clone out with
  CRLF. Set repo-local `core.autocrlf=input` and re-checked out every tracked file as LF.
  Content was verified identical, so a full rebuild is needed (mtimes changed).

- CAP_SYS_NICE without per-build sudo: Monado needs it for SCHED_FIFO threads **and** for
  `VK_QUEUE_GLOBAL_PRIORITY_REALTIME_EXT` (baseline got REALTIME; `vk_bundle_init.c:890`), so
  an rtprio limit alone would change GPU scheduling. Relinking drops file caps. Fix:
  `tools/vblank/bin/setpriv-sysnice` (a private copy of util-linux `setpriv`, git-excluded)
  gets `cap_sys_nice=p` once, and `run.sh` launches the service through it with
  `--inh-caps +sys_nice --ambient-caps +sys_nice`. Ambient caps survive exec of the uncapped,
  freshly built binary. `run.sh` verifies `CapEff` bit 23 on the running service and refuses
  to collect otherwise. This deviates from CLAUDE.md's per-build `setcap` step (user asked for
  a better solution); the file-caps path is kept as a fallback.

## Phase 1: instrumentation (2026-12-08), **result contradicts the diagnosis, stopped**

### What is logged (`XRT_COMPOSITOR_VBLANK_LOG=1`, commit `bc5420d31`)
- `frames.csv`: pacer predictions (now, wake, desired present + slop, predicted display +
  period), the 4 timing points, CPU time before/after `vkQueuePresentKHR`, swapchain vblank
  counter right after present, before/after `vkWaitForPresent2KHR`, the vblank time handed to
  the pacer, GPU start/end.
- `vblank.csv`: every FPO event (`vkRegisterDisplayEventEXT` back to back on a separate
  SCHED_FIFO log thread, so the pacer's own vblank thread is untouched).
- `meta.txt`: mode/swapchain facts. Lock-free per-thread rings, writer thread does the I/O.
- The surface supports `VK_SURFACE_COUNTER_VBLANK_EXT`; the swapchain gets
  `VkSwapchainCounterCreateInfoEXT` only when logging. Counter reads stay on the compositor
  thread (present and present wait externally synchronize the swapchain).
- Logs go to `<repo>/vblank-logs/<timestamp>/` (git-excluded) rather than
  `~/Development/monado-vblank-logs/`, per the user's "stay in dir".

### Index mode timings (EDID DisplayID Type I, `edid.py`)
All modes: 686 MHz pixel clock, htotal 2960, line 4.3149 us; only the vertical front porch changes.

| mode | vtotal | vblank lines | vblank | period |
|---|---|---|---|---|
| 120 Hz (in use) | 1931 | 331 | 1.428 ms | 8.332012 ms |
| 144 Hz | 1612 | 12 | 0.052 ms | 6.944433 ms |
| 90 Hz | 2575 | 975 | 4.207 ms | 11.110787 ms |
| 80 Hz | 2897 | 1297 | 5.596 ms | 12.500175 ms |

### Runs (hello_xr, profile env, 120 Hz, CAP_SYS_NICE, REALTIME queue)
`20261208-013231`: 120 s, `COMP_TIME_FRACTION=90` (profile). `20261208-013532`: 60 s, `=20`
(upstream default). First 5 s skipped.

| | fraction 90 | fraction 20 |
|---|---|---|
| fitted FPO period | 8332128.3 ns | 8332134.0 ns |
| error vs nominal 8332014 | -114 ns/frame | -120 ns/frame |
| open-loop crossing time | 607 s | 579 s |
| FPO fit residual p50/p99 | 6.1 / 33.9 us | 4.1 / 27.5 us |
| pacer desired present vs FPO p50/p99 | -2.1 / +33 us | -2.9 / +28 us |
| flip phase, earliest proxy p50 | 1.98 ms | 6.37 ms |
| flip phase, wait-return proxy p50 | 3.05 ms | 6.70 ms |
| slope (wait ret - earliest) vs phase | +0.006 | -0.159 |
| tear rows (most flips) | 400-800 | 1400-1600 |
| flips in vblank | 0.2-0.8% | 11-24% |
| best case with a pure phase shift | 88.5-89.4% | 88.6-92.2% |
| present_begin -> next FPO p50 | 7.10 ms | 2.67 ms |
| `vkQueuePresentKHR` duration p50/p99/max | 0.69 / 2.61 / 5.94 ms | 0.71 / 2.98 / 6.67 ms |
| tear row drift (unwrap fit) | -6 / -47 rows/s | +25 / +78 rows/s |

Per-second medians of the flip phase wander within ~1 ms with no monotonic trend in either run;
the unwrap-fit "drift" numbers are jitter, not a scroll.

### Conclusions
1. **Confirmed:** flips on the HMD head are not vblank-synced despite FIFO. Present wait returns
   a short time after the present at any phase (slope ~0), never pinned to FPO.
2. **Confirmed (causal):** the tear row follows the present phase. Changing only the
   compositor wake phase moved the tear from rows 400-800 to rows 1400-1600.
3. **Refuted:** "pacing runs open-loop from a nominal period". The existing vblank thread
   re-anchors the fake pacer to FPO every frame; desired present sits within tens of us of
   the real FPO grid for the whole run. The real period error (-114..-120 ns/frame, scanout
   slightly slower than nominal) never accumulates.
4. **Not reproduced:** a steadily scrolling tear. Envision's working build (`cdfc873`) has the
   same anchoring, so an old build doesn't explain it either.
5. The obstacle to "no tear" is **jitter, not drift**: even a perfect static phase shift puts
   only ~89-92% of flips inside the 1.43 ms vblank at 120 Hz. The main jitter source is the
   `vkQueuePresentKHR` call itself. At 144 Hz (52 us vblank) only the top-rows fallback is
   possible; at 90 Hz the 4.2 ms window is far easier.
6. Side finding: `COMP_TIME_FRACTION=90` costs ~4.4 ms latency vs the default and puts the
   tear in the middle of the view.
7. The swapchain vblank counter disagrees with the FPO grid on 2-3% of frame pairs; not
   investigated yet.

## Headset init failure reproduced (2026-12-08 02:01)
- Runs `20261208-020121` and `-020318`: headset LED stays blue, display off, service log
  `NVIDIA could not find any HMDs.` (`comp_window_direct_nvidia_init_swapchain`) at startup and
  again on the lazy retry when hello_xr connects; no frames presented.
- At the same time `card1-DP-3` (the Index's connector) carries a 128 byte **generic EDID**,
  manufacturer `NVD`, product 0, no name, no detailed timings, only 640x480@60 established
  (saved as `20261208-020318/dp3-edid.bin`). Normally DP-3 has the Index's 256 byte `VLV`
  EDID, including between runs with no service running (seen at 01:27).
- Reading: HPD says a sink is connected but the EDID read failed, so the NVIDIA driver uses
  a fallback EDID, and VK_KHR_display has nothing that matches an HMD. Kernel log has no
  entries. KWin also lost the connector's non-desktop flag and lit DP-3 up as a 640x480
  desktop output (the main display blanking briefly); `kscreen-doctor output.DP-3.disable`
  stored "disabled" for that fallback output.

### Cause and software fix (2026-12-08 02:21-02:28)
- `drm_watch.py` (sysfs poll, 100 ms) shows the Index **drops and re-establishes its DP link
  every time the service exits** (~1.5-2 s disconnected), and on every video config change.
  Each re-plug makes the GPU read the EDID again; when that read fails, the NVD fallback
  sticks until the next re-plug. The bad state seen at 02:01 came from such an exit.
- The lighthouse driver's `SelectVideoConfig` picks one of the HMD's 5 EDIDs (9 = 80 Hz,
  4 = 90, 10 = 120, 11 = 144 solo; 5 = combined) plus an HDCP 1.4 legacy flag, from
  settings Monado's shim answered 0/false for. If the choice differs from the HMD's current
  one it calls `SetVideoConfig`, and the HMD re-plugs. The HMD remembers its config across
  sessions. (It then waits ~10 s for "Direct Mode Display" and logs error 1807; harmless,
  Monado doesn't answer whatever it polls.)
- Run `20261208-022112` with `driver_lighthouse/forceSoloEdid=1`: DP-3 went NVD -> none ->
  **VLV** in 1.8 s; headset LED green, displays on. No power cycle.
- Fix, in the `steamvr_lh` settings shim (a driver: deliberate exception to the "compositor
  only" rule). `LH_EDID_RECOVER` is **on by default** (user's call: Index-only fork; the
  `VLV` check would re-plug other lighthouse HMDs on every start). `LH_SETTINGS` is opt-in:
  - `LH_SETTINGS="section/key=value;..."` overrides driver settings. Used to pin
    `driver_lighthouse/forceSoloEdid=1;steamvr/preferredRefreshRate=120` = edid 10, a
    120 Hz-only EDID (period 8.332014 ms), which replaces `XRT_COMPOSITOR_DESIRED_MODE=2`.
    Shorthand: `LH_REFRESH_RATE=120` (80/90/120/144; 0 = combined EDID, the default).
  - `LH_EDID_RECOVER=1`: the shim reads the HMD's current config from the driver's
    `Current VideoMode EdidId=.. HDCP14LegacyCompat=..` log line. If no DRM connector has a
    `VLV` EDID it answers the HDCP 1.4 legacy flag inverted, so the HMD re-plugs with the
    same EDID and refresh rate. Otherwise it keeps the current flag (no needless re-plug).
    `=2` forces the flip (testing).
- Verified: forced flip (`-022714`): 0 -> 1, re-plug, VLV back, 120 Hz, present OK.
  Normal start (`-022807`): "no change needed", no re-plug at start, hello_xr at 120 Hz
  (FPO period 8332131 ns, frame interval p50 8332.9 us, 0 present-wait failures) with the
  HDCP legacy flag on.
- Remaining: a re-plug can itself fail the EDID read; then that session still has no HMD and
  the next service start flips again. Not yet seen in practice.
- `run.sh` checks for a `VLV` EDID; without one it continues unless `LH_EDID_RECOVER=0`.

## Phase 2: flip lock, first attempt (2026-12-08 03:36), `vblank-logs/20261208-033606`

### Frame stages with the REALTIME queue (run `-030718`, before the lock)
- Normal frames: vkQueueSubmit p50 402 / p99 697 us, vkQueuePresentKHR p50 663 / p99 1308 us,
  our code (wake -> submit) ~16 us, GPU 31 us. MEDIUM priority (`-031358`): submit 5 us,
  present 75 us, but the flip becomes GPU-gated (~1.2 ms jitter) and preemption is lost.
- GPU clock-down bursts every few seconds (0.5-2 s): submit p50 1231 / p99 4045 us, present
  p50 955 / p99 4354 us. These push the flip past the period: the cyan flashes in the color
  flip test.
- `u_wait_until` is plain nanosleep aimed 50 us early (wakes 35 us early p50, 14 us spread).

### What was built (`comp_flip_lock.c`, `XRT_COMPOSITOR_VBLANK_LOCK=1`)
- PLL grid on FPO events (phase gain 1/8, period gain 1/128).
- Present hold before `vk_queue_lock`: nanosleep to target - 150 us, then spin.
  **Precision: present start - target p50 0.2 us, p99 0.4 us, max 2.8 us.**
- Self calibration from present-wait "snapping": sweep the hold offset across the period
  (50 us steps), take the completion-phase histogram peak as "flip in blanking", hold at the
  centre of the offsets that snap.

### Result: the snap model is wrong, lock unusable
- Sweeps found different "snap" phases each time (1932, 6091, 2907, 2687, 2826 us); in LOCKED
  only 14% of flips matched; the lock re-swept every ~3 s and finally failed.
- The first sweep (no GPU burst, GPU 46 us) is a clean transfer function. Present phase p
  (after FPO) -> wait return w:
  - p 5622-7475: call ~620 us, w = p + ~800 us (linear, tearing flip).
  - p 7525-7922: call ~640 us, w = p + ~1360 us (still linear, +560 us).
  - p 7971-134 (wrapping): **call blocks ~1200 us**, w = p + ~1900 us (linear).
  - p 187-688: **call blocks until ~phase 1250**, w ~1940 constant (the "snap" the sweep
    found: a driver-blocked present, not a flip held for scanout).
  - p 738-2038: call ~650 us, w = p + ~1360 us (linear).
- So the driver **blocks vkQueuePresentKHR from ~380 us before the FPO event until ~1250 us
  after it**, and present-wait latency changes with phase (800 vs 1360 us). Present-wait
  return cannot say where the flip landed; the earlier "S ~ 1375 us = scanout start" claim
  (run `-030718`) came from the same blocked-present effect and is withdrawn.
- The FPO event's position in the blanking interval is unknown again (spec: first pixel of
  the next refresh; earlier inference: blanking start).

### Next: VK_EXT_present_timing
- The 615.78 driver exposes `VK_EXT_present_timing` rev 3. On `VK_KHR_display` surfaces:
  `presentTimingSupported`, `presentAtAbsoluteTimeSupported`, stage queries
  `QUEUE_OPERATIONS_END` and **`IMAGE_FIRST_PIXEL_OUT`** (vulkaninfo, desktop display).
  A per-present first-pixel-out timestamp from the driver is the ground truth the lock needs.

## Phase 2b: present timing (2026-12-08 04:04-04:33)

Monado support added (`XRT_COMPOSITOR_PRESENT_TIMING=1`: extension, feature, surface caps,
swapchain flag, per-present stage queries, `vkGetPastPresentationTimingEXT` drained every
frame into the log). The CPU-hold `comp_flip_lock` was superseded (see below) and deleted;
it was never committed.

### On the HMD swapchain (driver 615.78.08)
- `presentTimingSupported=1`, absolute 1, relative 0, stages `QUEUE_OPERATIONS_END` +
  `IMAGE_FIRST_PIXEL_OUT`. Time domains DEVICE, SWAPCHAIN_LOCAL, PRESENT_STAGE_LOCAL (used),
  calibrated to CLOCK_MONOTONIC with `vk_convert_swapchain_timestamps_to_host`, re-done every
  64 frames (~14 ppm drift).
- **`refreshInterval` = UINT64_MAX (VRR) from the first present on** (8332014 at swapchain
  creation). The driver treats the HMD head as VRR: direct evidence for the root cause, even
  though the DP-3 connector says `vrr_capable=0`.

### Where blanking is (runs `-040452`, `-040727`, no target)
- Presents ~0..+900 us after the display event get first-pixel-out at **event + 1.400-1.425
  ms** (25 us histogram peak), = the EDID vblank 1.428 ms. Outside that window the flip is
  immediate (FPO = present + ~500 us) and tears.
- So the `FIRST_PIXEL_OUT` display event fires at **blanking start**; scanout of row 0 starts
  one vblank later. Supported independently by the swapchain VBLANK counter incrementing at
  the event. A narrow cluster at exactly the vblank length has no explanation if the event
  were the scanout start. Still to confirm in the headset (one look, not a calibration).

### Absolute target time: the driver flips exactly when asked (`-041005`, `-041459`)
- `targetTime` with stage FIRST_PIXEL_OUT: FPO - target **p50 0.18 us, p99 0.27 us**;
  present-wait returns 11 us after it. Sweep over -2.1..+4.0 ms (100 us steps, 60 frames
  each): FPO = target at every phase (p10/p50/p90 all 0 us), the vblank grid unchanged.
- In target mode FPO reports the flip time even inside blanking (no snap to scanout start),
  so it can't locate blanking by itself; the location comes from the runs above.

### Vblank lock (`XRT_COMPOSITOR_VBLANK_LOCK=1`, `XRT_COMPOSITOR_FLIP_OFFSET_US`, default 150)
- target = desired present (the pacer puts it on the display event, -12 us p50, +-20 us) +
  offset. No PLL needed: the display-control pacer already tracks the real period/phase.
- Default near the **start** of blanking: an early miss is pacer jitter (tens of us) and
  would tear in the last rows; a late flip (stall) has the rest of blanking left
  (offset 150: ~1.29 ms of slack, offset 700: ~0.73 ms).

| run | offset | frames | in blanking | late > 10 us | position in blanking p1/p50/p99 |
|---|---|---|---|---|---|
| `-041850` | 700 | 12135 | 99.143% | 109 | 686 / 698 / 724 us |
| `-042242` | 700 | 12155 | 99.284% | 94 | 689 / 699 / 725 us |
| `-042929` | 150 | 12166 | 99.260% | 97 | 137 / 147 / 171 us |
| `-043330` | 150 | 4974 | 99.558% | 22 | 135 / 144 / 171 us |

- On-time flips: zero drift, +-20 us around the target. Tear-row drift is gone.
- Latency: present -> flip ~2.8 ms (the flip waits for blanking instead of tearing at once);
  the frame's first fully visible scanout is the same as upstream's, whose rows above the
  tear also waited for the next scanout. No added frame.

### What's left: late flips = GPU memory clock switches
- Late flips come in 0.1-0.2 s clusters every 5-14 s. Their GPU work is done ~2.5-2.9 ms
  before the target, but vkQueueSubmit and vkQueuePresentKHR stall for ms; the present's
  queue operation ends p50 +1.4..+2.2 ms after the target, so the flip tears (mostly rows
  0-300).
- `nvidia-smi` at 50 ms (`--nvsmi` in analyze.py, aligned via `clock_pair_ns`): GPU idles at
  P3 / 5001 MHz memory and drops to **P5 / 810 MHz memory for ~0.5 s every 3-9 s**; the late
  clusters sit on those switches (e.g. 42.25 s: 13+6 late, 75.24 s: 16+9). GPU time rises
  4x (88 -> 370 us) during the dip. This is hello_xr's near-idle load; a real game keeps the
  memory clock up. The extra slack of offset 150 doesn't help: stalls are longer than blanking.
- Options (driver settings, user's call): PowerMizer "Prefer Maximum Performance" while in VR,
  or test with a heavier client.

### PowerMizer "Prefer Maximum Performance" (2026-12-08 04:39-04:47), offset 150

| run | condition | frames | in blanking | late | late pattern |
|---|---|---|---|---|---|
| `-043915` | set in GUI, not applied (query: 0) | 12149 | 99.523% | 61 | on P3 -> P5 / 810 MHz switches |
| `-044234` | GUI open, P0 / 9751 MHz all run | 12119 | 99.488% | 78 | **every ~1.00 s**, GPU 51 us, submit stalls up to 30 ms |
| `-044550` | GUI closed | 12141 | 99.440% | 72 | on memory clock switches again |

- With the GUI open the clocks stayed pinned (2036/2036 samples P0 / 9751 MHz, no bursts,
  drift -0.008 us/s), but a new 1 Hz driver stall appeared, also visible as missed display
  events 1 s apart. The nvidia-settings window refreshing GPU status is the likely source
  (only new 1 Hz thing; unproven).
- Closing the GUI dropped the GPU back to P5 idle and the switches returned: the setting
  behaved as if held only while the GUI was connected; `nvidia-settings -q` from another
  client read 0 the whole time.
### Memory clock locked (`sudo nvidia-smi --lock-memory-clocks=9751,9751`, user), `-045258`
- 2032/2032 samples P0 / 9751 MHz, no bursts (GPU 84 us p50), submit p99 404 us, present
  p99 1198 us.
- **12228 / 12229 flips in blanking = 99.992%**, drift -0.025 us/s, position in blanking
  p1/p50/p99 139 / 150 / 174 us. Meets the >= 99.9% criterion.
- 2 late: one 333 us late (still in blanking); one 30 ms submit stall at 101.93 s, the last
  ~0.1 s of the run with a missed display event at 101.89 s, most likely client shutdown;
  it tore at row ~1050.
- So the remaining tears were entirely GPU memory clock switching. Undo the lock with
  `sudo nvidia-smi --reset-memory-clocks` (also reset by reboot).
- Next: headset confirmation (normal content, head motion), then 90 / 144 Hz.

### Headset confirmation (2026-12-08 04:56-05:00, hello_xr, memory clock locked)
- `-045611`, lock on, default offset 150 us: 8621 / 8622 flips in blanking (99.988%).
  **User: no tear.**
- `-045830`, `XRT_COMPOSITOR_FLIP_OFFSET_US=4600`: model (event = blanking start, row 0 at
  +1428 us, 4.3149 us/row) predicts row ~735; the log puts all 8623 flips in rows 700-799,
  0 late, drift +0.01 rows/s. **User: tear at the center, almost zero jitter.** (Had the
  event been the scanout start, it would have been at row ~1065.)
- The blanking location and the default offset are confirmed. No per-user calibration needed.

### 90 / 144 Hz (2026-12-08 05:04-05:12, `LH_REFRESH_RATE`, memory clock locked)
- **The saved EDID lags one run**: the Index swaps its EDID when the rate changes, after
  run.sh saved it. Use `analyze.py --edid` with an EDID saved after the change
  (`edid.py --find VLV --save FILE`).
- Index modes, all pclk ~686 MHz, htotal 2960, line ~4.31 us, only vtotal changes:

| rate | vtotal | vblank | blanking |
|---|---|---|---|
| 90 Hz | 2575 | 975 lines | 4.207 ms |
| 120 Hz | 1931 | 331 lines | 1.428 ms |
| 144 Hz | 1612 | **12 lines** (fp 3, sync 6, bp 3) | **51.7 us** |

- `-050428`, 90 Hz, offset 150: 4907 / 4908 in blanking (99.98%).
- `-050621`, 144 Hz, offset 150: **0%**: every flip at rows ~21-27 (blanking already over).
- `-050914`, 144 Hz, offset 10: 8179 / 8184 (99.94%), flips 3.5-24.5 us into the 52 us.
- **Default offset changed 150 -> 10 us.** The CPU sees the event after blanking has started,
  so the offset only has to cover the pacer's early jitter (desired present p1 ~ -7 us vs the
  event grid); everything later is slack for late flips.
- `-051059`, 120 Hz, offset 10: 6543 / 6546 (99.95%), 0 late; the 3 misses are a few us
  early, in the last rows, and probably inside blanking given the CPU's wake latency (the
  120 Hz latched-flip data put hardware blanking start ~16 us before the CPU-seen event).
- 90 Hz not re-run at offset 10 (4.2 ms of blanking).

## FPS limiter: `U_PACING_APP_REFRESH_DIVISOR` (2026-12-08 05:15-05:25)
- Option in `u_pacing_app.c` (service side, so it covers every IPC client: OpenXR apps,
  xrizer/OpenVR games, overlays). Default 1 is off: same code path as upstream, plus one
  debug-level log line. N >= 2: the app runs at refresh / N, the compositor keeps
  reprojecting at the full rate (like SteamVR's fixed throttling). Also a u_var
  ("Refresh divisor") under "App timing info" in the debug GUI.
- How it works:
  - `calc_app_period` starts at N·P instead of P. If the app can't make that, it still grows
    by one P at a time, e.g. 120/2 → 40 fps, not 30.
  - New `predict_display_time_divided`: next display = last returned + app period, snapped to
    the compositor's vblank grid (its last predicted display time). After a stall it catches
    up in whole app periods. If there isn't time for the app work, it skips a whole app period.
  - Upstream's `val <= last_returned + app_period/2` step gives 1P or 3P spacing at
    app_period = 2P, depending on µs jitter between the last sample and the last returned time.
  - Immediate wait-frame return is ignored while dividing: the wake-up time is the limiter.
- `-052000`, hello_xr, 120 Hz, N=2, `U_PACING_APP_LOG=debug`, analysed with
  `tools/vblank/app_pacing.py`:
  - 3351 frames, **60.01 fps** (target 60.01);
  - display-time spacing **exactly 2 refreshes for 3350/3350**;
  - spacing off the refresh grid p50 2.2 µs, p99 16.9 µs, max 60 µs;
  - app sleeps p50 16.1 ms per frame, never skipped sleep;
  - wakes 16.58 ms before display = 1 ms min app time + 2 ms margin + the compositor's
    wake→display (13.6 ms), the same budget as without the divisor, so **no added latency**.
  - Vblank lock unaffected: 6811/6823 flips in blanking (99.82%), 1 late (a 23 ms stall).
    The other 11 are 1–4 µs *early* (in the last rows), like the 3 in `-051059`, and probably
    inside real blanking (hardware blanking starts ~16 µs before the CPU-seen event).
- `-052216`, same, plus the old "FBT Lighthouse Driver" profile's (`a2fb48d7`, not the
  selected one) options `U_PACING_APP_IMMEDIATE_WAIT_FRAME_RETURN=1`,
  `U_PACING_APP_MIN_TIME_MS=10`, `U_PACING_APP_USE_MIN_FRAME_PERIOD=1`, and
  `XRT_APP_FRAME_LAG_LOG_AS_LEVEL=warn`, as a stress test:
  - 60.01 fps, 3283/3283 on cadence, 0 frames delivered late;
  - the multi compositor showed 4 frames off their predicted refresh, all in the first frames
    of the session, none after;
  - but `MIN_TIME_MS=10` makes the app wake **25.58 ms** before display instead of 16.58:
    +9 ms of latency for nothing. Drop it. The other two do nothing while dividing; with
    divisor 1, immediate return takes away xrWaitFrame's throttling.

### VRChat: game time per frame feels wrong, at 120 Hz with or without the divisor
- No tears, flat pacing in the debug GUI, and VRChat shows the right fps; motion still feels
  off. Not Monado and not the profile.
- The xrizer fork in the profile (`Mr-Zero88-FBT/xrizer` `experimental2`, last push
  2025-08-25) hard-codes `Prop_DisplayFrequency_Float = 90.0` and `GetFrameTiming`'s
  `m_flClientFrameIntervalMs = 11.1`. If VRChat steps its simulation at the reported rate, 90 Hz
  steps don't divide 120 or 60 fps evenly (0.75 and 1.5 steps per frame). Not verified inside
  VRChat; the user agrees it fits.
- Upstream `Supreeeme/xrizer` fixed it in `e7457db` (2026-02-17, "system, compositor: report
  actual refresh rate", via `XR_FB_display_refresh_rate`). It also has the FBT work:
  `XR_MNDX_xdev_space` (#244, 2025-12-22, the default `monado` cargo feature) and trackers
  registered by serial (`7b9b25d`). So the fork is likely no longer needed; FBT in VRChat
  still needs a check after switching.
