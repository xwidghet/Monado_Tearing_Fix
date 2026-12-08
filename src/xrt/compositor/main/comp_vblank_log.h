// Copyright 2026, Monado contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Optional CSV log of compositor present and vblank timing.
 *
 * Enabled with `XRT_COMPOSITOR_VBLANK_LOG=1`, written to the directory given
 * by `XRT_COMPOSITOR_VBLANK_LOG_DIR` (default: current directory). Each
 * producer thread gets its own lock-free single-producer ring, drained to
 * disk by a low priority writer thread, so logging never blocks the
 * compositor or vblank threads on file I/O.
 *
 * @ingroup comp_main
 */

#pragma once

#include "xrt/xrt_compiler.h"

#include <stdint.h>


#ifdef __cplusplus
extern "C" {
#endif

/*!
 * One stream per producer thread, each stream is written to its own file.
 */
enum comp_vblank_log_stream
{
	//! Compositor thread, `frames.csv`.
	COMP_VBLANK_LOG_STREAM_FRAMES = 0,
	//! Vblank logging thread, `vblank.csv`.
	COMP_VBLANK_LOG_STREAM_VBLANK = 1,

	COMP_VBLANK_LOG_STREAM_COUNT,
};

/*!
 * Event kinds, see @ref comp_vblank_log_event_name for the CSV names.
 */
enum comp_vblank_log_event
{
	// Pacer output, frames stream.
	COMP_VBLANK_LOG_PREDICT_NOW,       //!< t: now passed to the pacer.
	COMP_VBLANK_LOG_WAKE_UP,           //!< t: predicted wake up.
	COMP_VBLANK_LOG_DESIRED_PRESENT,   //!< t: desired present, value: slop.
	COMP_VBLANK_LOG_PREDICTED_DISPLAY, //!< t: predicted display, value: period.

	// Timing points, frames stream.
	COMP_VBLANK_LOG_MARK_WAKE_UP,
	COMP_VBLANK_LOG_MARK_BEGIN,
	COMP_VBLANK_LOG_MARK_SUBMIT_BEGIN,
	COMP_VBLANK_LOG_MARK_SUBMIT_END,

	// Present and present wait, frames stream.
	COMP_VBLANK_LOG_PRESENT_BEGIN,   //!< t: before vkQueuePresentKHR, value: present id.
	COMP_VBLANK_LOG_PRESENT_END,     //!< t: after vkQueuePresentKHR, value: VkResult.
	COMP_VBLANK_LOG_PRESENT_COUNTER, //!< t: when read, value: swapchain vblank counter.
	COMP_VBLANK_LOG_WAIT_BEGIN,      //!< t: before vkWaitForPresent*KHR, value: present id.
	COMP_VBLANK_LOG_WAIT_END,        //!< t: after vkWaitForPresent*KHR, value: VkResult.

	// Feedback, frames stream.
	COMP_VBLANK_LOG_PACER_VBLANK, //!< t: vblank time fed to the pacer.
	COMP_VBLANK_LOG_GPU_START,    //!< t: GPU start, value: when reported.
	COMP_VBLANK_LOG_GPU_END,      //!< t: GPU end, value: when reported.

	// VK_EXT_present_timing results, frames stream, frame_id is the present id.
	COMP_VBLANK_LOG_PT_QUEUE_END,       //!< t: stage time (monotonic), value: raw driver time.
	COMP_VBLANK_LOG_PT_DEQUEUED,        //!< t: stage time (monotonic), value: raw driver time.
	COMP_VBLANK_LOG_PT_FIRST_PIXEL_OUT, //!< t: stage time (monotonic), value: raw driver time.
	COMP_VBLANK_LOG_PT_FIRST_PIXEL_VIS, //!< t: stage time (monotonic), value: raw driver time.
	COMP_VBLANK_LOG_PT_TARGET,          //!< t: target time sent (monotonic), value: raw target time.
	COMP_VBLANK_LOG_PT_REFRESH,         //!< t: refreshDuration, value: refreshInterval.
	COMP_VBLANK_LOG_PT_CALIB,           //!< t: when, value: driver time domain to monotonic offset.

	// Vblank stream, frame_id column holds the event sequence number.
	COMP_VBLANK_LOG_FPO,       //!< t: first pixel out wake, value: when registered.
	COMP_VBLANK_LOG_FPO_ERROR, //!< t: when failed, value: VkResult.

	COMP_VBLANK_LOG_EVENT_COUNT,
};

struct comp_vblank_log;

/*!
 * Is logging requested by the environment.
 */
bool
comp_vblank_log_is_enabled(void);

/*!
 * Create the log and start its writer thread. Returns NULL if logging is
 * disabled or the files could not be opened.
 */
struct comp_vblank_log *
comp_vblank_log_create(void);

/*!
 * Stop the writer thread, flush everything and close the files. All producer
 * threads must have stopped before calling this.
 */
void
comp_vblank_log_destroy(struct comp_vblank_log **log_ptr);

/*!
 * Push one record, only call from the stream's single producer thread.
 * Never blocks; drops (and counts) the record if the ring is full.
 */
void
comp_vblank_log_push(struct comp_vblank_log *log,
                     enum comp_vblank_log_stream stream,
                     int64_t frame_id,
                     enum comp_vblank_log_event event,
                     int64_t t_ns,
                     int64_t value);

/*!
 * Append a `key=value` line to `meta.txt`, not real-time safe.
 */
void
comp_vblank_log_meta(struct comp_vblank_log *log, const char *fmt, ...) XRT_PRINTF_FORMAT(2, 3);


#ifdef __cplusplus
}
#endif
