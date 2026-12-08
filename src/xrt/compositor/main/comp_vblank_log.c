// Copyright 2026, Monado contributors.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Optional CSV log of compositor present and vblank timing.
 * @ingroup comp_main
 */

#include "os/os_time.h"
#include "os/os_threading.h"

#include "util/u_misc.h"
#include "util/u_time.h"
#include "util/u_debug.h"
#include "util/u_logging.h"

#include "main/comp_vblank_log.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <inttypes.h>


DEBUG_GET_ONCE_BOOL_OPTION(vblank_log, "XRT_COMPOSITOR_VBLANK_LOG", false)
DEBUG_GET_ONCE_OPTION(vblank_log_dir, "XRT_COMPOSITOR_VBLANK_LOG_DIR", ".")

//! Records per stream ring, power of two. About 9 s of frames at 10 events/frame/120 Hz.
#define RING_SIZE (1 << 15)
#define RING_MASK (RING_SIZE - 1)

//! How often the writer thread drains the rings.
#define DRAIN_PERIOD_NS (50 * U_TIME_1MS_IN_NS)


struct record
{
	int64_t frame_id;
	int64_t t_ns;
	int64_t value;
	int32_t event;
	int32_t _pad;
};

struct ring
{
	//! Written by the producer only.
	xrt_atomic_s64_t head;
	//! Written by the consumer (writer thread) only.
	xrt_atomic_s64_t tail;
	//! Records dropped because the ring was full, producer only.
	xrt_atomic_s64_t dropped;

	struct record records[RING_SIZE];
};

struct comp_vblank_log
{
	struct os_thread_helper writer;

	FILE *files[COMP_VBLANK_LOG_STREAM_COUNT];
	FILE *meta;

	struct ring rings[COMP_VBLANK_LOG_STREAM_COUNT];
};

static const char *stream_file_names[COMP_VBLANK_LOG_STREAM_COUNT] = {
    [COMP_VBLANK_LOG_STREAM_FRAMES] = "frames.csv",
    [COMP_VBLANK_LOG_STREAM_VBLANK] = "vblank.csv",
};

static const char *event_names[COMP_VBLANK_LOG_EVENT_COUNT] = {
    [COMP_VBLANK_LOG_PREDICT_NOW] = "predict_now",
    [COMP_VBLANK_LOG_WAKE_UP] = "wake_up",
    [COMP_VBLANK_LOG_DESIRED_PRESENT] = "desired_present",
    [COMP_VBLANK_LOG_PREDICTED_DISPLAY] = "predicted_display",
    [COMP_VBLANK_LOG_MARK_WAKE_UP] = "mark_wake_up",
    [COMP_VBLANK_LOG_MARK_BEGIN] = "mark_begin",
    [COMP_VBLANK_LOG_MARK_SUBMIT_BEGIN] = "mark_submit_begin",
    [COMP_VBLANK_LOG_MARK_SUBMIT_END] = "mark_submit_end",
    [COMP_VBLANK_LOG_PRESENT_BEGIN] = "present_begin",
    [COMP_VBLANK_LOG_PRESENT_END] = "present_end",
    [COMP_VBLANK_LOG_PRESENT_COUNTER] = "present_counter",
    [COMP_VBLANK_LOG_WAIT_BEGIN] = "wait_begin",
    [COMP_VBLANK_LOG_WAIT_END] = "wait_end",
    [COMP_VBLANK_LOG_PACER_VBLANK] = "pacer_vblank",
    [COMP_VBLANK_LOG_GPU_START] = "gpu_start",
    [COMP_VBLANK_LOG_GPU_END] = "gpu_end",
    [COMP_VBLANK_LOG_PT_QUEUE_END] = "pt_queue_end",
    [COMP_VBLANK_LOG_PT_DEQUEUED] = "pt_dequeued",
    [COMP_VBLANK_LOG_PT_FIRST_PIXEL_OUT] = "pt_first_pixel_out",
    [COMP_VBLANK_LOG_PT_FIRST_PIXEL_VIS] = "pt_first_pixel_visible",
    [COMP_VBLANK_LOG_PT_TARGET] = "pt_target",
    [COMP_VBLANK_LOG_PT_REFRESH] = "pt_refresh",
    [COMP_VBLANK_LOG_PT_CALIB] = "pt_calib",
    [COMP_VBLANK_LOG_FPO] = "fpo",
    [COMP_VBLANK_LOG_FPO_ERROR] = "fpo_error",
};


/*
 *
 * Helpers.
 *
 */

static FILE *
open_in_dir(const char *dir, const char *name)
{
	char path[1024];
	int ret = snprintf(path, sizeof(path), "%s/%s", dir, name);
	if (ret < 0 || (size_t)ret >= sizeof(path)) {
		U_LOG_E("Vblank log path too long: '%s/%s'", dir, name);
		return NULL;
	}

	FILE *file = fopen(path, "w");
	if (file == NULL) {
		U_LOG_E("Failed to open vblank log file '%s'", path);
	}

	return file;
}

static void
drain_ring(struct ring *r, FILE *file)
{
	int64_t head = xrt_atomic_s64_load(&r->head);
	int64_t tail = xrt_atomic_s64_load(&r->tail);

	for (; tail < head; tail++) {
		const struct record *rec = &r->records[tail & RING_MASK];
		const char *name = "unknown";
		if (rec->event >= 0 && rec->event < COMP_VBLANK_LOG_EVENT_COUNT) {
			name = event_names[rec->event];
		}

		fprintf(file, "%" PRId64 ",%s,%" PRId64 ",%" PRId64 "\n", rec->frame_id, name, rec->t_ns, rec->value);
	}

	// Release the slots back to the producer.
	xrt_atomic_s64_store(&r->tail, tail);
}

static void
drain_all(struct comp_vblank_log *log)
{
	for (int i = 0; i < COMP_VBLANK_LOG_STREAM_COUNT; i++) {
		drain_ring(&log->rings[i], log->files[i]);
		fflush(log->files[i]);
	}
}

static void *
run_writer_thread(void *ptr)
{
	struct comp_vblank_log *log = (struct comp_vblank_log *)ptr;

	os_thread_name_self("VBlank Log");

	while (os_thread_helper_is_running(&log->writer)) {
		drain_all(log);
		os_nanosleep(DRAIN_PERIOD_NS);
	}

	return NULL;
}


/*
 *
 * 'Exported' functions.
 *
 */

bool
comp_vblank_log_is_enabled(void)
{
	return debug_get_bool_option_vblank_log();
}

struct comp_vblank_log *
comp_vblank_log_create(void)
{
	if (!comp_vblank_log_is_enabled()) {
		return NULL;
	}

	const char *dir = debug_get_option_vblank_log_dir();

	struct comp_vblank_log *log = U_TYPED_CALLOC(struct comp_vblank_log);
	if (log == NULL) {
		return NULL;
	}

	os_thread_helper_init(&log->writer);

	bool ok = true;
	for (int i = 0; i < COMP_VBLANK_LOG_STREAM_COUNT; i++) {
		log->files[i] = open_in_dir(dir, stream_file_names[i]);
		ok = ok && log->files[i] != NULL;
	}
	log->meta = open_in_dir(dir, "meta.txt");
	ok = ok && log->meta != NULL;

	if (!ok) {
		comp_vblank_log_destroy(&log);
		return NULL;
	}

	for (int i = 0; i < COMP_VBLANK_LOG_STREAM_COUNT; i++) {
		fprintf(log->files[i], "frame_id,event,t_ns,value\n");
	}

	if (os_thread_helper_start(&log->writer, run_writer_thread, log) != 0) {
		U_LOG_E("Failed to start vblank log writer thread");
		comp_vblank_log_destroy(&log);
		return NULL;
	}

	U_LOG_I("Vblank timing log enabled, writing to '%s'", dir);

	return log;
}

void
comp_vblank_log_destroy(struct comp_vblank_log **log_ptr)
{
	struct comp_vblank_log *log = *log_ptr;
	if (log == NULL) {
		return;
	}

	// Stops and joins the writer thread, fine if it never started.
	if (log->writer.initialized) {
		os_thread_helper_destroy(&log->writer);
	}

	for (int i = 0; i < COMP_VBLANK_LOG_STREAM_COUNT; i++) {
		if (log->files[i] == NULL) {
			continue;
		}

		drain_ring(&log->rings[i], log->files[i]);
		fclose(log->files[i]);

		int64_t dropped = xrt_atomic_s64_load(&log->rings[i].dropped);
		if (dropped > 0) {
			U_LOG_W("Vblank log dropped %" PRId64 " records from %s", dropped, stream_file_names[i]);
		}
		if (log->meta != NULL) {
			fprintf(log->meta, "dropped_%s=%" PRId64 "\n", stream_file_names[i], dropped);
		}
	}

	if (log->meta != NULL) {
		fclose(log->meta);
	}

	free(log);
	*log_ptr = NULL;
}

void
comp_vblank_log_push(struct comp_vblank_log *log,
                     enum comp_vblank_log_stream stream,
                     int64_t frame_id,
                     enum comp_vblank_log_event event,
                     int64_t t_ns,
                     int64_t value)
{
	if (log == NULL) {
		return;
	}

	struct ring *r = &log->rings[stream];

	// Only the producer writes head, so a relaxed read of our own value is fine.
	int64_t head = xrt_atomic_s64_load(&r->head);
	int64_t tail = xrt_atomic_s64_load(&r->tail);

	if (head - tail >= RING_SIZE) {
		xrt_atomic_s64_inc_return(&r->dropped);
		return;
	}

	struct record *rec = &r->records[head & RING_MASK];
	rec->frame_id = frame_id;
	rec->t_ns = t_ns;
	rec->value = value;
	rec->event = (int32_t)event;

	// Publish, seq_cst store orders the record writes before it.
	xrt_atomic_s64_store(&r->head, head + 1);
}

void
comp_vblank_log_meta(struct comp_vblank_log *log, const char *fmt, ...)
{
	if (log == NULL) {
		return;
	}

	va_list args;
	va_start(args, fmt);
	vfprintf(log->meta, fmt, args);
	va_end(args);

	fputc('\n', log->meta);
	fflush(log->meta);
}
