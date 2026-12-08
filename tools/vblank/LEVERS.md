# Timing and presentation levers: inventory for the vblank/tearing work

Source: inventory from a Claude Chat session the user ran (2026-12-08), saved here so it
survives context compaction. The "Status" column is ours, from measurements in this repo.
**Nothing here is assumed to work**: check each item, log it, and record the result in
`NOTES.md` (supported / works / numbers / caveats).

The open question all of this serves: **when does a flip actually reach the panel, relative
to the panel's real vblank, and can we control that?**

Plan of record (section 4 below): recon every lever on the *actual HMD surface*, log every
available source on one CLOCK_MONOTONIC timeline in the same run, compare, and only then
pick the control mechanism.

---

## Status summary (2026-12-08 ~04:35)

| Lever | Status | Evidence / notes |
|---|---|---|
| `VK_EXT_present_timing` | **in use: the control mechanism** | HMD surface: `presentTimingSupported=1`, absolute 1, relative 0, stages `QUEUE_OPERATIONS_END` + `IMAGE_FIRST_PIXEL_OUT`. `refreshInterval` = UINT64_MAX (VRR) after the first present. Experiment 1: without a target, FPO = flip time for tearing flips and = scanout start (event + ~1.41 ms) for flips in blanking. Experiment 2: **absolute targets are honored, FPO - target 0.18 us p50 at every phase**. `XRT_COMPOSITOR_VBLANK_LOCK=1` targets event + 150 us: 99.26-99.56% of flips in blanking, the rest are GPU memory clock stalls. See NOTES Phase 2b. |
| `VK_KHR_present_id2` / `present_wait2` | in use | device features true; HMD swapchain meta `present_id2=1 present_wait2=1`. |
| `VK_EXT_display_control` FPO event | in use | Monado's pacer vblank thread (one event per present) + our log thread (every event). Wake jitter: fit residual p50 ~4 us, p99 ~20-26 us. Fitted period 8332140 ns vs EDID 8332012 / Monado nominal 8332014 (-128 ns/frame). **Fires at blanking start** (present timing: latched flips show at event + 1.400-1.425 ms = EDID vblank; NOTES Phase 2b). Confirmed in the headset: a flip targeted at event + 4600 us tore at the predicted row (~735, center). |
| `vkGetSwapchainCounterEXT` (VBLANK) | in use (log) | increments at the same phase as the FPO event (within 50 us); delta disagrees with the FPO grid on ~3-4% of frame pairs. |
| `present_wait` | in use | CPU wake time; latency is **phase-dependent** (800 vs 1360 us) and presents are blocked by the driver near the event, so it can't locate the flip. Usable for latency/queue depth only. |
| Present call blocking | measured | `vkQueuePresentKHR` blocks from ~380 us before to ~1250 us after the FPO event (sweep in `-033606`). A driver behavior to explain, possibly the driver's own "don't flip in vblank" rule. Irrelevant with absolute targets: the present is issued ~2.8 ms ahead. |
| GPU power management | **cause of the remaining tears** | `nvidia-smi` during runs: near-idle load drops to P5 / 810 MHz memory for ~0.5 s every 3-9 s; submit/present stall for ms and those flips miss blanking. Driver setting, user's call. |
| `VK_EXT/KHR_present_mode_fifo_latest_ready` | device ext present | listed on the desktop `VK_KHR_display` surface; HMD surface untested. |
| Present modes | FIFO used | Monado picks FIFO, 2 images. Desktop display surface offers FIFO, IMMEDIATE, FIFO_LATEST_READY, SHARED_DEMAND, SHARED_CONTINUOUS (no MAILBOX). HMD surface list: check service log (`XRT_COMPOSITOR_PRINT_MODES`/surface info). |
| `VK_KHR/EXT_calibrated_timestamps` | device ext present | not used yet. |
| `VK_EXT_acquire_drm_display` | instance ext present | not our path: backend is `x11_direct_nvidia` (`vkAcquireXlibDisplayEXT` via KWin lease); Monado holds no DRM fd. |
| DRM `drmCrtcGetSequence` | **unavailable** | `tools/vblank/drm_vblank.py probe` (plain client on `/dev/dri/card1`, works without master): `CRTC_GET_SEQUENCE` returns **EOPNOTSUPP on every CRTC**, even the active 120 Hz desktop CRTC: nvidia-drm has no DRM vblank support. While the HMD is lit, DP-3 still shows encoder 0 / CRTC 0 and no CRTC has a 2880x1600 mode: NVIDIA direct mode drives the head through NVKMS, outside DRM state. |
| DRM tracepoints | skipped | no DRM vblank in nvidia-drm (above), so `drm_vblank_event` can't fire; not worth root. |
| EDID mode timings | done | `tools/vblank/edid.py`; 120 Hz: pclk 686 MHz, htotal 2960, vtotal 1931, vblank 331 lines (front porch 321, sync 6, back porch 4), line 4.3149 us, vblank 1.4282 ms, period 8.332012 ms. |
| `vrr_capable` / `VRR_ENABLED` | **HMD connector `vrr_capable=0`** | `drm_vblank.py probe`: DP-3 props `non-desktop=1`, `vrr_capable=0`, `link-status=0`. The HMD CRTC isn't in DRM state, so `VRR_ENABLED` can't be read for it. (`drm_info` not installed; `modetest` is.) |
| Tear test mode | partial | `XRT_COMPOSITOR_TEAR_TEST_COLOR_FLIP=1` (+ `XRT_COMPOSITOR_COMPUTE=0`, `XRT_COMPOSITOR_TEAR_TEST=1`): full-screen red/cyan per frame. **No row ruler yet.** A static tear is invisible to the eye at 120 Hz (every row still alternates); only tear *movement* and drops show. Ruler + high-speed video makes the boundary readable. |
| High-speed phone video | not done | user action. |

---

## 1. Vulkan: on Monado's VkDisplayKHR swapchain

### VK_EXT_present_timing (+ prerequisite VK_KHR_present_id2)
- Spec finalized Nov 2025; NVIDIA engineers authored it and NVIDIA ships driver support
  (installed driver confirmed: see status table).
- What it can give:
  - per-present feedback at stages: `QUEUE_OPERATIONS_END` (always), `REQUEST_DEQUEUED`,
    `IMAGE_FIRST_PIXEL_OUT`, `IMAGE_FIRST_PIXEL_VISIBLE`. **`IMAGE_FIRST_PIXEL_OUT` is the
    best candidate for a measured flip time** if the driver supports it on this surface,
  - present at an absolute or relative target time (driver-side scheduling),
  - refresh duration and swapchain time-domain properties.
- Check, in order: device features `presentTiming` and `presentId2`; then
  `VkPresentTimingSurfaceCapabilitiesEXT` **for the display surface Monado actually uses**
  (`presentTimingSupported`, `presentAtAbsoluteTimeSupported`,
  `presentAtRelativeTimeSupported`, `presentStageQueries`). Support can differ per surface;
  desktop-window results don't count.
- Swapchain needs `VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT`.
- Time domain: query the swapchain's time domains and correlate with CLOCK_MONOTONIC via
  calibrated timestamps before comparing against other sources.
- Also log `vkGetSwapchainTimingPropertiesEXT` (`refreshDuration`, `refreshInterval`): a
  variable refresh interval would show the driver treats the Index as VRR.
- Key experiments:
  1. With immediate/tearing flips, what does FIRST_PIXEL_OUT report: the actual
     mid-scanout flip time, or the next vblank? Compare against the vblank sources below.
     If it is the actual flip time, the calibration problem is mostly solved.
  2. Does an absolute target time make the driver land the flip at that time, and does
     that hold up under the VRR-caps condition? It might fix the tearing in the driver
     itself, or it might be ignored the same way vblank latching appears to be.
  3. (ours) Repeat the hold sweep from `comp_flip_lock` with FIRST_PIXEL_OUT logged: the
     transfer function present time -> first pixel out, across the whole period.

### VK_EXT_display_control
- `vkRegisterDisplayEventEXT(VK_DISPLAY_EVENT_TYPE_FIRST_PIXEL_OUT_EXT)` gives a fence that
  signals at first pixel out (per spec: vblank end; on this driver unverified), and
  `vkGetSwapchainCounterEXT(VK_SURFACE_COUNTER_VBLANK_BIT_EXT)` gives a vblank counter.
  Only for VkDisplayKHR, which is Monado's case.
- Measures vblank, not flips. The timestamp is the CPU wake time of whoever waits on the
  fence, so expect thread-wake jitter; use a dedicated realtime thread and log the jitter.
- Monado already has a vblank-event thread using this (`comp_target_swapchain.c`,
  `run_vblank_event_thread`); our log thread (`XRT_COMPOSITOR_VBLANK_LOG`) catches every event.

### VK_KHR_present_id / VK_KHR_present_wait (and the _2 variants)
- Tells you when a given present was "presented". Again CPU wake time, so expect jitter and
  an unknown offset to the real flip. Good for queue depth and latency, weak for scanline
  position. (Confirmed weak: latency depends on present phase.)

### VK_EXT_present_mode_fifo_latest_ready
- NVIDIA-authored FIFO variant (latest ready image at each vblank). Still depends on the
  driver latching at vblank, so it probably won't help if flips aren't latched. Cheap to test
  if the display surface reports it.

### Present modes in general
- Log which mode Monado picks for the HMD swapchain and what the surface supports. Test
  FIFO vs MAILBOX vs IMMEDIATE under the VRR-caps condition. Tearing in FIFO is the
  bug signature; behavior in IMMEDIATE tells you how flips land when unmanaged.

### VK_KHR_calibrated_timestamps (or EXT)
- Correlates GPU timestamps with CLOCK_MONOTONIC. Needed to put render-complete GPU
  timestamps on the same timeline as vblank and present feedback.

### VK_EXT_acquire_drm_display / vkGetDrmDisplayEXT
- Present when Monado takes the Wayland DRM lease path. Tells you which backend is active
  and maps the VkDisplayKHR to a DRM connector. (Ours: Xlib/NVIDIA path, HMD on DRM
  connector `card1-DP-3`.)

---

## 2. Kernel / DRM

### drmCrtcGetSequence / drmCrtcQueueSequence (CRTC_GET_SEQUENCE / CRTC_QUEUE_SEQUENCE)
- Nanosecond kernel vblank timestamps (first pixel out) with a 64-bit counter. Independent
  of NVIDIA's Vulkan stack, so the best vblank reference if reachable.
- **Wayland lease backend:** call them on the lease fd Monado receives; the HMD CRTC is in
  the lease. Should work.
- **NVIDIA/Xlib backend (ours):** Monado has no DRM fd. Try opening `/dev/dri/cardN`
  separately and querying the HMD CRTC id; whether a non-master fd can see a
  leased/acquired CRTC is untested. Record the result.
- Whether nvidia-drm produces precise (scanout-position based) or interrupt-time
  timestamps is unknown: compare jitter against display_control.

### DRM tracepoints (tracefs: needs root, so ask the user)
- `drm:drm_vblank_event`, `drm:drm_vblank_event_queued`, `drm:drm_vblank_event_delivered`
  give a kernel-side vblank log with no userspace in the path. Whether nvidia-drm fires them
  for this CRTC is unknown; one short capture answers it.

### Mode timings
- Vulkan doesn't expose vertical total. Parse the detailed timing descriptor from the
  Index's EDID in `/sys/class/drm/card*-*/edid`: vactive, vblank lines, pixel clock, htotal,
  then line time, vblank duration, exact period. (Done: `edid.py`.) Compare that exact
  period with what Vulkan / present_timing report as the refresh duration; a mismatch would
  explain drift on its own. (Monado nominal vs measured: -128 ns/frame.)

### Connector/CRTC properties
- `drm_info`, if already installed (it isn't; don't install it), shows `vrr_capable` on each
  connector and `VRR_ENABLED` on each CRTC. Check the HMD's CRTC has VRR_ENABLED=0 and
  whether the HMD connector reports vrr_capable. Alternative: `modetest` (installed), or
  read the properties with libdrm in a small helper.

---

## 3. Ground truth (needs the user)

Nothing above measures the panel directly. Two cheap ways to get real data:

- **Tear test mode in the compositor:** an env-var-gated debug mode where Monado ignores
  clients and fills each eye with full-screen alternating colors per frame (e.g. red/blue)
  plus a row ruler (tick marks every 50 lines with numbers). Any tear shows up as a sharp
  color boundary at a readable row. Use it for every experiment the user looks at.
  (Have: color flip without ruler. To add: the ruler.)
- **High-speed phone video:** the user films through a lens at 240 fps (or higher) slow
  motion with the tear test mode running. Gives the tear row versus time without trusting
  any driver timestamp; use it to calibrate the logged timestamps against reality once.

---

## 4. How to use this

1. Recon: check support for every item in sections 1 and 2 on the actual HMD
   surface and display. One table in NOTES.md: extension / feature, supported, notes.
2. Log all available sources together on one timeline (CLOCK_MONOTONIC) for the same run:
   kernel vblank, display_control vblank, present_timing stages, present_wait, present
   call times, GPU completion.
3. Compare: agreement between vblank sources (offset, jitter); what each present-side
   stage reports relative to vblank; whether any of them moves with the visible tear row
   (check with tear test mode + the user's eyes or phone video).
4. Only then pick the control mechanism: present_timing absolute targets if the driver
   honors them; otherwise the userspace phase lock from CLAUDE.md (`comp_flip_lock`, whose
   present hold already works to 0.2 us p50), using the most trustworthy vblank source
   found here.
