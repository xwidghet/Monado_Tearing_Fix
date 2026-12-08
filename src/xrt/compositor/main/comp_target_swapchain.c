// Copyright 2019-2026, Collabora, Ltd.
// Copyright 2024-2026, NVIDIA CORPORATION.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Target Vulkan swapchain code.
 * @author Lubosz Sarnecki <lubosz.sarnecki@collabora.com>
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup comp_main
 */

#include "os/os_threading.h"

#include "util/u_misc.h"
#include "util/u_pacing.h"
#include "util/u_debug.h"
#include "util/u_pretty_print.h"
#include "util/u_thread_priority.h"

#include "vk/vk_surface_info.h"

#include "main/comp_compositor.h"
#include "main/comp_target_swapchain.h"
#include "main/comp_vblank_log.h"

#include <assert.h>
#include <stdlib.h>


/*
 *
 * Vulkan functions.
 *
 */

/*
 * For all direct mode outputs 2 is what we want since we want to run
 * lockstep with the display. Most direct mode swapchains only supports
 * FIFO mode, and since there is no commonly available Vulkan API to
 * wait for a specific VBLANK event, even just the latest, we can set
 * the number of images to two and then acquire immediately after
 * present. Since the old images are being displayed and the new can't
 * be flipped this will block until the flip has gone through. Crude but
 * works well enough on both AMD(Mesa) and Nvidia(Blob).
 *
 * When not in direct mode and display to a composited window we
 * probably want 3, but most compositors on Linux sets the minImageCount
 * to 3 anyways so we get what we want.
 */
DEBUG_GET_ONCE_NUM_OPTION(preferred_at_least_image_count, "XRT_COMPOSITOR_PREFERRED_IMAGE_COUNT", 2)
DEBUG_GET_ONCE_BOOL_OPTION(use_present_wait, "XRT_COMPOSITOR_USE_PRESENT_WAIT", false)
DEBUG_GET_ONCE_BOOL_OPTION(use_display_timing, "XRT_COMPOSITOR_USE_DISPLAY_TIMING", true)

static inline struct vk_bundle *
get_vk(struct comp_target_swapchain *cts)
{
	return &cts->base.c->base.vk;
}

//! Frames stream of the timing log, call from the compositor thread only. No-op when logging is off.
static inline void
log_frame_event(
    struct comp_target_swapchain *cts, int64_t frame_id, enum comp_vblank_log_event event, int64_t t_ns, int64_t value)
{
	comp_vblank_log_push(cts->vblank_log.log, COMP_VBLANK_LOG_STREAM_FRAMES, frame_id, event, t_ns, value);
}

static inline bool
is_shared_present_mode(struct vk_bundle *vk, VkPresentModeKHR present_mode)
{
#ifdef VK_KHR_shared_presentable_image
	return vk->has_KHR_shared_presentable_image &&                           //
	       (present_mode == VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR || //
	        present_mode == VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR);      //
#else
	(void)present_mode;
	return false;
#endif
}

static inline bool
is_shared_presentable_image(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);
	return is_shared_present_mode(vk, cts->present_mode);
}

static void
destroy_old(struct comp_target_swapchain *cts, VkSwapchainKHR old)
{
	struct vk_bundle *vk = get_vk(cts);

	if (old != VK_NULL_HANDLE) {
		vk->vkDestroySwapchainKHR(vk->device, old, NULL);
	}
}

/*!
 * Only the first call creates the pacer, so a failed first swapchain creation
 * locks in a pacer picked without any swapchain properties.
 */
static void
ensure_pacer(struct comp_target_swapchain *cts, bool use_display_timing_if_available)
{
	struct vk_bundle *vk = get_vk(cts);

	int64_t now_ns = os_monotonic_get_ns();
	if (cts->upc == NULL && use_display_timing_if_available && vk->has_GOOGLE_display_timing) {
		struct u_pc_display_timing_config config = u_pc_display_timing_get_default_config();
		u_pc_display_timing_create(cts->base.c->frame_interval_ns, &config, &cts->upc);
	} else if (cts->upc == NULL) {
		u_pc_fake_create(cts->base.c->frame_interval_ns, now_ns, &cts->upc);
	}
}

static void
destroy_image_views(struct comp_target_swapchain *cts)
{
	if (cts->base.images == NULL) {
		return;
	}

	struct vk_bundle *vk = get_vk(cts);

	for (uint32_t i = 0; i < cts->base.image_count; i++) {
		if (cts->base.images[i].view == VK_NULL_HANDLE) {
			continue;
		}

		vk->vkDestroyImageView(vk->device, cts->base.images[i].view, NULL);
		cts->base.images[i].view = VK_NULL_HANDLE;
	}

	free(cts->base.images);
	cts->base.images = NULL;
}

static void
create_image_views(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);
	uint32_t image_count = 0;
	VkImage *images = NULL;
	VkResult ret;

	// Destroy old images first.
	destroy_image_views(cts);

	ret = vk_enumerate_swapchain_images( //
	    vk,                              // vk_bundle
	    cts->swapchain.handle,           // swapchain
	    &image_count,                    // out_image_count
	    &images);                        // out_images
	VK_CHK_WITH_GOTO(ret, "vk_enumerate_swapchain_images", err);


	/*
	 * Create image views.
	 */

	cts->base.image_count = image_count;
	cts->base.images = U_TYPED_ARRAY_CALLOC(struct comp_target_image, cts->base.image_count);

	VkImageSubresourceRange subresource_range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .baseMipLevel = 0,
	    .levelCount = 1,
	    .baseArrayLayer = 0,
	    .layerCount = 1,
	};

	for (uint32_t i = 0; i < cts->base.image_count; i++) {
		cts->base.images[i].handle = images[i];
		vk_create_view(                 //
		    vk,                         // vk_bundle
		    cts->base.images[i].handle, // image
		    VK_IMAGE_VIEW_TYPE_2D,      // type
		    cts->surface.format.format, // format
		    subresource_range,          // subresource_range
		    &cts->base.images[i].view); // out_view


		VK_NAME_IMAGE_VIEW(vk, cts->base.images[i].view, "comp_target_swapchain image view");
	}

	free(images);

	return;

err:
	cts->base.image_count = 0;
}

static VkExtent2D
select_extent(struct comp_target_swapchain *cts, VkSurfaceCapabilitiesKHR caps, VkExtent2D preferred)
{
	/*
	 * A sub-class wants us to use these extents over the ones the
	 * compositor preferred, this is probably due to the target only
	 * supporting this size so we better respect those wishes.
	 */
	if (cts->override.compositor_extent) {
		preferred.width = cts->override.extent.width;
		preferred.height = cts->override.extent.height;
	}

	// If width (and height) equals the special value 0xFFFFFFFF,
	// the size of the surface will be set by the swapchain
	if (caps.currentExtent.width == (uint32_t)-1) {
		assert(preferred.width > 0 && preferred.height > 0);

		VkExtent2D extent = {
		    .width = preferred.width,
		    .height = preferred.height,
		};
		return extent;
	}

	if (caps.currentExtent.width != preferred.width || //
	    caps.currentExtent.height != preferred.height) {
		COMP_DEBUG(cts->base.c, "Using swap chain extent dimensions %dx%d instead of requested %dx%d.",
		           caps.currentExtent.width,  //
		           caps.currentExtent.height, //
		           preferred.width,           //
		           preferred.height);         //
	}

	return caps.currentExtent;
}

static uint32_t
select_image_count(struct comp_target_swapchain *cts,
                   VkSurfaceCapabilitiesKHR caps,
                   uint32_t preferred_at_least_image_count)
{
	if (is_shared_presentable_image(cts)) {
		/*!
		 * Ignore caps.minImageCount as it was observed one android device
		 * it's value was still > 1 for non-shared present modes.
		 */
		return 1;
	}

	// Min is equals to or greater to what we prefer, pick min then.
	if (caps.minImageCount >= preferred_at_least_image_count) {
		return caps.minImageCount;
	}

	// Any max is good, so pick the one we want.
	if (caps.maxImageCount == 0) {
		return preferred_at_least_image_count;
	}

	// Clamp to max.
	if (caps.maxImageCount < preferred_at_least_image_count) {
		return caps.maxImageCount;
	}

	// More then min less the max, pick what we want.
	return preferred_at_least_image_count;
}

static bool
check_surface_present_mode(struct comp_target_swapchain *cts,
                           const struct vk_surface_info *info,
                           VkImageUsageFlags image_usage,
                           VkPresentModeKHR present_mode)
{
	struct vk_bundle *vk = get_vk(cts);

	bool image_usage_supported = true;
	for (uint32_t i = 0; i < info->present_mode_count; i++) {
		if (info->present_modes[i] != present_mode) {
			continue;
		}

#ifdef VK_KHR_shared_presentable_image
		if (!is_shared_present_mode(vk, present_mode)) {
			return true;
		}

		const VkImageUsageFlags supported_image_usage =
		    info->shared_present_caps.sharedPresentSupportedUsageFlags;
		if ((supported_image_usage & image_usage) != image_usage) {
			image_usage_supported = false;
			break;
		}
#endif
		// Everything checked out!
		return true;
	}

	struct u_pp_sink_stack_only sink;
	u_pp_delegate_t dg = u_pp_sink_stack_only_init(&sink);

	u_pp(dg, "Present mode %s not supported, available:", vk_str_present_mode(present_mode));

	if (!image_usage_supported) {
		u_pp(dg, "Requested image_usage 0x%x not supported for present mode %s.", image_usage,
		     vk_str_present_mode(present_mode));
	}

	for (uint32_t i = 0; i < info->present_mode_count; i++) {
		u_pp(dg, "\n\t%s", vk_str_present_mode(info->present_modes[i]));
	}

	COMP_ERROR(cts->base.c, "%s", sink.buffer);

	return false;
}

static bool
pick_first_matching_surface_format(const struct comp_target_create_images_info *create_info,
                                   VkSurfaceFormatKHR *surface_formats,
                                   uint32_t surface_format_count,
                                   VkSurfaceFormatKHR *out_surface_format)
{
	for (uint32_t i = 0; i < create_info->format_count; i++) {
		// Format to check against.
		VkFormat format = create_info->formats[i];

		for (uint32_t k = 0; k < surface_format_count; k++) {
			if (surface_formats[k].format == format) {
				// Perfect match.
				*out_surface_format = surface_formats[k];
				return true;
			}
		}
	}

	return false;
}

static bool
find_surface_format(struct comp_target_swapchain *cts,
                    const struct comp_target_create_images_info *create_info,
                    const struct vk_surface_info *info,
                    VkSurfaceFormatKHR *out_surface_format)
{
	VkSurfaceFormatKHR *colorspace_matches = NULL;
	uint32_t colorspace_match_count = 0;
	bool bret = false;


	/*
	 * Gather surface formats that match our color space,
	 * we will select from these in preference to others.
	 */
	colorspace_matches = U_TYPED_ARRAY_CALLOC(VkSurfaceFormatKHR, info->format_count);
	for (uint32_t i = 0; i < info->format_count; i++) {
		if (info->formats[i].colorSpace == cts->preferred.color_space) {
			colorspace_matches[colorspace_match_count++] = info->formats[i];
		}
	}

	/*
	 * We first try the list of surface formats with
	 * a matching color space, if any, to the one we want.
	 */
	bret = pick_first_matching_surface_format( //
	    create_info,                           //
	    colorspace_matches,                    //
	    colorspace_match_count,                //
	    out_surface_format);                   //

	// Always free these formats.
	free(colorspace_matches);

	// Check result.
	if (bret) {
		// Done now.
		goto done;
	}

	/*
	 * Try to find any surface format that at least has a matching
	 * Vulkan format to one of the formats the compositor can use.
	 */
	bret = pick_first_matching_surface_format( //
	    create_info,                           //
	    info->formats,                         //
	    info->format_count,                    //
	    out_surface_format);                   //
	if (!bret) {
		COMP_ERROR(cts->base.c, "Could not find any matching surface formats!");
		return false;
	}

	COMP_WARN(cts->base.c,
	          "Returning VkSurfaceFormat with known-wrong color space!\n"
	          "\tVkSurfaceFormat::format matched one we wanted.\n"
	          "\tBut color shift will probably be happening.");

done:
	COMP_DEBUG(cts->base.c,
	           "VkSurfaceFormatKHR"
	           "\n\tpicked: [format = %s, colorSpace = %s]"
	           "\n\tpreferred: [format = %s, colorSpace = %s]",
	           vk_str_format(out_surface_format->format),          //
	           vk_str_color_space(out_surface_format->colorSpace), //
	           vk_str_format(create_info->formats[0]),             //
	           vk_str_color_space(cts->preferred.color_space));    //

	return true;
}

static void
do_update_timings_google_display_timing(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);

	if (!vk->has_GOOGLE_display_timing) {
		return;
	}

	if (cts->swapchain.handle == VK_NULL_HANDLE) {
		return;
	}

	uint32_t count = 0;
	vk->vkGetPastPresentationTimingGOOGLE( //
	    vk->device,                        //
	    cts->swapchain.handle,             //
	    &count,                            //
	    NULL);                             //
	if (count <= 0) {
		return;
	}

	VkPastPresentationTimingGOOGLE *timings = U_TYPED_ARRAY_CALLOC(VkPastPresentationTimingGOOGLE, count);
	vk->vkGetPastPresentationTimingGOOGLE( //
	    vk->device,                        //
	    cts->swapchain.handle,             //
	    &count,                            //
	    timings);                          //
	int64_t now_ns = os_monotonic_get_ns();
	for (uint32_t i = 0; i < count; i++) {
		u_pc_info(cts->upc,                       //
		          timings[i].presentID,           //
		          timings[i].desiredPresentTime,  //
		          timings[i].actualPresentTime,   //
		          timings[i].earliestPresentTime, //
		          timings[i].presentMargin,       //
		          now_ns);                        //
	}

	free(timings);
}

static void
do_update_timings_vblank_thread(struct comp_target_swapchain *cts)
{
	if (!cts->vblank.thread_running) {
		return;
	}

	int64_t last_vblank_ns;

	os_thread_helper_lock(&cts->vblank.event_thread);
	last_vblank_ns = cts->vblank.last_vblank_ns;
	cts->vblank.last_vblank_ns = 0;
	os_thread_helper_unlock(&cts->vblank.event_thread);

	if (last_vblank_ns) {
		u_pc_update_vblank_from_display_control(cts->upc, last_vblank_ns);

		if (cts->vblank_log.log != NULL) {
			log_frame_event(cts, cts->current_frame_id, COMP_VBLANK_LOG_PACER_VBLANK,
			                (int64_t)last_vblank_ns, os_monotonic_get_ns());
		}
	}
}

/*
 *
 * VK_EXT_present_timing, opt-in with XRT_COMPOSITOR_PRESENT_TIMING (stage
 * times for the vblank log) or XRT_COMPOSITOR_VBLANK_LOCK (timed flips).
 *
 */

#ifdef VK_EXT_present_timing

//! Results the driver keeps for us, drained every frame.
#define PRESENT_TIMING_QUEUE_SIZE 16
//! Recalibrate a non-monotonic driver time domain this often, in frames.
#define PRESENT_TIMING_CALIB_FRAMES 64

//! Frames each offset is held for by XRT_COMPOSITOR_FLIP_OFFSET_SWEEP_US.
#define FLIP_OFFSET_SWEEP_FRAMES 60

DEBUG_GET_ONCE_NUM_OPTION(flip_offset_sweep_us, "XRT_COMPOSITOR_FLIP_OFFSET_SWEEP_US", 0)

/*!
 * Flip time relative to the desired present time, which the display control
 * pacer puts on the vblank event, the start of vertical blanking.
 *
 * Early in blanking is best: a late flip (a stalled submit or present) still
 * has the rest of blanking to land in, and short blanking must be hit at all
 * (Index at 144 Hz: 12 lines, 52 us). The event is seen after blanking has
 * started, so the offset only has to cover the pacer's early jitter (~7 us).
 *
 * The sweep is a measurement aid: it steps the offset through
 * [-period / 4, period / 2) around the configured offset, which keeps the held
 * flip ahead of the next frame's wake up, so one run shows how the driver
 * responds at nearly every phase of the frame.
 */
static int64_t
present_timing_target_offset_ns(struct comp_target_swapchain *cts)
{
	int64_t offset_ns = cts->base.c->settings.flip_offset_ns;
	int64_t step_ns = debug_get_num_option_flip_offset_sweep_us() * 1000;
	int64_t period_ns = cts->base.c->frame_interval_ns;

	if (step_ns <= 0 || period_ns <= 0) {
		return offset_ns;
	}

	int64_t steps = ((period_ns * 3) / 4) / step_ns;
	if (steps < 1) {
		return offset_ns;
	}

	int64_t step = (cts->current_frame_id / FLIP_OFFSET_SWEEP_FRAMES) % steps;
	return offset_ns - period_ns / 4 + step * step_ns;
}

static const char *
time_domain_str(VkTimeDomainKHR domain)
{
	switch (domain) {
	case VK_TIME_DOMAIN_DEVICE_KHR: return "DEVICE";
	case VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR: return "CLOCK_MONOTONIC";
	case VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR: return "CLOCK_MONOTONIC_RAW";
	case VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR: return "QUERY_PERFORMANCE_COUNTER";
	case VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT: return "PRESENT_STAGE_LOCAL";
	case VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT: return "SWAPCHAIN_LOCAL";
	default: return "?";
	}
}

static void
present_timing_calibrate(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);
	VkTimeDomainKHR domain = (VkTimeDomainKHR)cts->present_timing.time_domain;

	if (domain == VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) {
		cts->present_timing.to_monotonic_ns = 0;
		return;
	}

	VkSwapchainCalibratedTimestampInfoEXT swapchain_info = {
	    .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT,
	    .swapchain = cts->swapchain.handle,
	    .presentStage = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT,
	    .timeDomainId = cts->present_timing.time_domain_id,
	};

	// Converting zero gives the offset from the driver domain to the host clock.
	uint64_t zero = 0;
	VkResult ret = vk_convert_swapchain_timestamps_to_host(vk, domain, &swapchain_info, 1, &zero);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(cts->base.c, "Present timing: calibrating %s failed: %s", time_domain_str(domain),
		           vk_str_result(ret));
		return;
	}

	cts->present_timing.to_monotonic_ns = (int64_t)zero;
	log_frame_event(cts, cts->current_frame_id, COMP_VBLANK_LOG_PT_CALIB, os_monotonic_get_ns(),
	                cts->present_timing.to_monotonic_ns);
}

static void
present_timing_update_domains(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);

	VkTimeDomainKHR domains[8];
	uint64_t ids[8];
	VkSwapchainTimeDomainPropertiesEXT props = {
	    .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT,
	    .timeDomainCount = ARRAY_SIZE(domains),
	    .pTimeDomains = domains,
	    .pTimeDomainIds = ids,
	};
	uint64_t counter = 0;

	VkResult ret = vk->vkGetSwapchainTimeDomainPropertiesEXT(vk->device, cts->swapchain.handle, &props, &counter);
	if (ret != VK_SUCCESS && ret != VK_INCOMPLETE) {
		COMP_ERROR(cts->base.c, "vkGetSwapchainTimeDomainPropertiesEXT: %s", vk_str_result(ret));
		return;
	}

	// Prefer the clock Monado uses, then the per stage clock, then whatever there is.
	uint32_t best = 0;
	int best_rank = -1;
	for (uint32_t i = 0; i < props.timeDomainCount && i < ARRAY_SIZE(domains); i++) {
		int rank = 0;
		switch (domains[i]) {
		case VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR: rank = 3; break;
		case VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT: rank = 2; break;
		case VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT: rank = 1; break;
		default: rank = 0; break;
		}
		COMP_INFO(cts->base.c, "Present timing: time domain %s id %" PRIu64, time_domain_str(domains[i]),
		          ids[i]);
		if (rank > best_rank) {
			best_rank = rank;
			best = i;
		}
	}

	if (best_rank < 0) {
		COMP_ERROR(cts->base.c, "Present timing: no time domains, disabling");
		cts->present_timing.enabled = false;
		return;
	}

	cts->present_timing.time_domain = (int32_t)domains[best];
	cts->present_timing.time_domain_id = ids[best];
	cts->present_timing.domains_counter = counter;
	COMP_INFO(cts->base.c, "Present timing: using time domain %s", time_domain_str(domains[best]));

	present_timing_calibrate(cts);
}

static void
present_timing_update_properties(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);

	VkSwapchainTimingPropertiesEXT props = {
	    .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT,
	};
	uint64_t counter = 0;

	VkResult ret = vk->vkGetSwapchainTimingPropertiesEXT(vk->device, cts->swapchain.handle, &props, &counter);
	if (ret == VK_NOT_READY) {
		return; // Not known yet, the counter changes when it is.
	}
	if (ret != VK_SUCCESS) {
		COMP_ERROR(cts->base.c, "vkGetSwapchainTimingPropertiesEXT: %s", vk_str_result(ret));
		return;
	}

	cts->present_timing.timing_counter = counter;
	COMP_INFO(cts->base.c, "Present timing: refreshDuration %" PRIu64 " ns, refreshInterval %" PRIu64 " ns",
	          props.refreshDuration, props.refreshInterval);
	log_frame_event(cts, cts->current_frame_id, COMP_VBLANK_LOG_PT_REFRESH, (int64_t)props.refreshDuration,
	                (int64_t)props.refreshInterval);
}

//! After the swapchain is created with VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT.
static void
present_timing_setup(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);

	if (!cts->present_timing.enabled) {
		return;
	}

	VkResult ret =
	    vk->vkSetSwapchainPresentTimingQueueSizeEXT(vk->device, cts->swapchain.handle, PRESENT_TIMING_QUEUE_SIZE);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(cts->base.c, "vkSetSwapchainPresentTimingQueueSizeEXT: %s, disabling present timing",
		           vk_str_result(ret));
		cts->present_timing.enabled = false;
		return;
	}

	present_timing_update_domains(cts);
	present_timing_update_properties(cts);
}

static void
present_timing_log_stage(struct comp_target_swapchain *cts, uint64_t present_id, const VkPresentStageTimeEXT *st)
{
	enum comp_vblank_log_event event;
	switch (st->stage) {
	case VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT: event = COMP_VBLANK_LOG_PT_QUEUE_END; break;
	case VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT: event = COMP_VBLANK_LOG_PT_DEQUEUED; break;
	case VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT: event = COMP_VBLANK_LOG_PT_FIRST_PIXEL_OUT; break;
	case VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT: event = COMP_VBLANK_LOG_PT_FIRST_PIXEL_VIS; break;
	default: return;
	}

	int64_t t_ns = (int64_t)st->time + cts->present_timing.to_monotonic_ns;
	log_frame_event(cts, (int64_t)present_id, event, t_ns, (int64_t)st->time);
}

//! Fetch finished results, the queue must not fill up or presents fail.
static void
present_timing_drain(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);

	if (!cts->present_timing.enabled) {
		return;
	}

	if ((cts->current_frame_id % PRESENT_TIMING_CALIB_FRAMES) == 0 &&
	    cts->present_timing.time_domain != VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR) {
		present_timing_calibrate(cts);
	}

	VkPresentStageTimeEXT stages[PRESENT_TIMING_QUEUE_SIZE][4];
	VkPastPresentationTimingEXT timings[PRESENT_TIMING_QUEUE_SIZE];
	for (uint32_t i = 0; i < PRESENT_TIMING_QUEUE_SIZE; i++) {
		timings[i] = (VkPastPresentationTimingEXT){
		    .sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT,
		    .presentStageCount = ARRAY_SIZE(stages[i]),
		    .pPresentStages = stages[i],
		};
	}

	VkPastPresentationTimingPropertiesEXT props = {
	    .sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT,
	    .presentationTimingCount = PRESENT_TIMING_QUEUE_SIZE,
	    .pPresentationTimings = timings,
	};
	VkPastPresentationTimingInfoEXT info = {
	    .sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT,
	    .flags = 0,
	    .swapchain = cts->swapchain.handle,
	};

	VkResult ret = vk->vkGetPastPresentationTimingEXT(vk->device, &info, &props);
	if (ret != VK_SUCCESS && ret != VK_INCOMPLETE) {
		COMP_ERROR(cts->base.c, "vkGetPastPresentationTimingEXT: %s", vk_str_result(ret));
		return;
	}

	for (uint32_t i = 0; i < props.presentationTimingCount && i < PRESENT_TIMING_QUEUE_SIZE; i++) {
		const VkPastPresentationTimingEXT *t = &timings[i];
		for (uint32_t s = 0; s < t->presentStageCount && s < ARRAY_SIZE(stages[i]); s++) {
			present_timing_log_stage(cts, t->presentId, &t->pPresentStages[s]);
		}
	}

	if (props.timeDomainsCounter != cts->present_timing.domains_counter) {
		present_timing_update_domains(cts);
	}
	if (props.timingPropertiesCounter != cts->present_timing.timing_counter) {
		present_timing_update_properties(cts);
	}
}

#endif // VK_EXT_present_timing

#if defined(VK_EXT_display_surface_counter) && defined(VK_EXT_display_control)
static bool
check_surface_counter_caps(struct comp_target *ct, struct vk_bundle *vk, struct comp_target_swapchain *cts)
{
	if (!vk->has_EXT_display_surface_counter) {
		return true;
	}

	VkSurfaceCapabilities2EXT caps = {
	    .sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES2_EXT,
	};

	VkResult ret = vk->vkGetPhysicalDeviceSurfaceCapabilities2EXT(vk->physical_device, cts->surface.handle, &caps);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(ct->c, "vkGetPhysicalDeviceSurfaceCapabilities2EXT: %s", vk_str_result(ret));
		return false;
	}

	cts->surface.surface_counter_flags = caps.supportedSurfaceCounters;
	COMP_DEBUG(ct->c, "Supported surface counter flags: %d", caps.supportedSurfaceCounters);

	return true;
}

static uint64_t
get_surface_counter_val(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	struct vk_bundle *vk = get_vk(cts);
	VkResult ret;

	if ((cts->surface.surface_counter_flags & VK_SURFACE_COUNTER_VBLANK_EXT) == 0) {
		return 0;
	}

	uint64_t counter_val = 0;
	ret = vk->vkGetSwapchainCounterEXT( //
	    vk->device,                     // device
	    cts->swapchain.handle,          // swapchain
	    VK_SURFACE_COUNTER_VBLANK_EXT,  // counter
	    &counter_val);                  // pCounterValue

	if (ret == VK_SUCCESS) {
		COMP_SPEW(cts->base.c, "vkGetSwapchainCounterEXT: %" PRIu64, counter_val);
	} else if (ret == VK_ERROR_OUT_OF_DATE_KHR) {
		COMP_ERROR(cts->base.c, "vkGetSwapchainCounterEXT: Swapchain out of date!");
	} else {
		COMP_ERROR(cts->base.c, "vkGetSwapchainCounterEXT: %s", vk_str_result(ret));
	}

	return counter_val;
}

static bool
vblank_event_func(struct comp_target *ct, int64_t *out_timestamp_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	struct vk_bundle *vk = get_vk(cts);
	VkResult ret;


	VkDisplayEventInfoEXT event_info = {
	    .sType = VK_STRUCTURE_TYPE_DISPLAY_EVENT_INFO_EXT,
	    .displayEvent = VK_DISPLAY_EVENT_TYPE_FIRST_PIXEL_OUT_EXT,
	};

	VkFence vblank_event_fence = VK_NULL_HANDLE;
	ret = vk->vkRegisterDisplayEventEXT(vk->device, cts->display, &event_info, NULL, &vblank_event_fence);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(ct->c, "vkRegisterDisplayEventEXT: %s", vk_str_result(ret));
		return false;
	}

	// Name for debugging.
	VK_NAME_FENCE(vk, vblank_event_fence, "Comp VBlank");

	// Not scoped to not effect timing.
	COMP_TRACE_IDENT(vblank);

	// Do the wait
	ret = vk->vkWaitForFences(vk->device, 1, &vblank_event_fence, true, time_s_to_ns(1));

	// As quickly as possible after the fence has fired.
	int64_t now_ns = os_monotonic_get_ns();

	bool valid = false;
	if (ret == VK_SUCCESS) {
		/*
		 * Causes a lot of multiple thread access validation warnings
		 * and is currently not used by the code so skip for now.
		 */
#if 0
		uint64_t counter_val = get_surface_counter_val(ct);

		static uint64_t last_ns = 0;
		uint64_t diff_ns = now_ns - last_ns;
		last_ns = now_ns;

		double now_ms_f = time_ns_to_ms_f(now_ns);
		double diff_ms_f = time_ns_to_ms_f(diff_ns);

		COMP_DEBUG(ct->c, "vblank event at os time %fms, diff: %fms, vblank: #%lu", now_ms_f, diff_ms_f,
		           counter_val);
#else
		(void)&get_surface_counter_val;
#endif

		*out_timestamp_ns = now_ns;
		valid = true;

	} else if (ret == VK_TIMEOUT) {
		COMP_WARN(ct->c, "vkWaitForFences: VK_TIMEOUT");
	} else {
		COMP_ERROR(ct->c, "vkWaitForFences: %s", vk_str_result(ret));
	}

	vk->vkDestroyFence(vk->device, vblank_event_fence, NULL);

	return valid;
}

static void *
run_vblank_event_thread(void *ptr)
{
	struct comp_target *ct = (struct comp_target *)ptr;
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	COMP_DEBUG(ct->c, "Surface thread starting");

	os_thread_name_self("VBlank Events");
	U_TRACE_SET_THREAD_NAME("VBlank Events");

	// Try to raise priority of this thread.
	u_try_to_set_realtime_priority_on_thread(U_LOGGING_INFO, "VBlank Events");

	os_thread_helper_lock(&cts->vblank.event_thread);

	while (os_thread_helper_is_running_locked(&cts->vblank.event_thread)) {

		if (!cts->vblank.should_wait) {
			// Wait to be woken up.
			os_thread_helper_wait_locked(&cts->vblank.event_thread);

			/*
			 * Loop back to the top to check if we should stop,
			 * also handles spurious wakeups by re-checking the
			 * condition in the if case. Essentially two loops.
			 */
			continue;
		}

		// We should wait for a vblank event.
		cts->vblank.should_wait = false;

		if (!cts->vblank.event_active) {
			cts->vblank.event_active = true;
			continue;
		}

		// Unlock while waiting.
		os_thread_helper_unlock(&cts->vblank.event_thread);

		int64_t when_ns = 0;
		bool valid = vblank_event_func(ct, &when_ns);

		// Just keep swimming.
		os_thread_helper_lock(&cts->vblank.event_thread);

		if (valid) {
			cts->vblank.last_vblank_ns = when_ns;
		}
	}

	os_thread_helper_unlock(&cts->vblank.event_thread);

	return NULL;
}

static bool
create_vblank_event_thread(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	if (cts->display == VK_NULL_HANDLE) {
		return true;
	}

	int thread_ret = os_thread_helper_start(&cts->vblank.event_thread, run_vblank_event_thread, ct);
	if (thread_ret != 0) {
		COMP_ERROR(ct->c, "Failed to start vblank (first pixel out) event thread");
		return false;
	}

	COMP_DEBUG(ct->c, "Started vblank (first pixel out) event thread.");

	// Set this here.
	cts->vblank.thread_running = true;

	return true;
}

/*!
 * Timing log only: registers first pixel out events back to back so every
 * vblank is recorded, independent of the pacer's thread above.
 */
static void *
run_vblank_log_thread(void *ptr)
{
	struct comp_target *ct = (struct comp_target *)ptr;
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	struct comp_vblank_log *log = cts->vblank_log.log;

	os_thread_name_self("VBlank Log");
	U_TRACE_SET_THREAD_NAME("VBlank Log");

	// Same priority as the pacer's vblank thread, so wake up latency is comparable.
	u_try_to_set_realtime_priority_on_thread(U_LOGGING_INFO, "VBlank Log");

	int64_t seq = 0;

	os_thread_helper_lock(&cts->vblank_log.thread);

	while (os_thread_helper_is_running_locked(&cts->vblank_log.thread)) {
		if (!cts->vblank_log.listening) {
			os_thread_helper_wait_locked(&cts->vblank_log.thread);
			continue;
		}

		os_thread_helper_unlock(&cts->vblank_log.thread);

		int64_t registered_ns = os_monotonic_get_ns();
		int64_t when_ns = 0;
		if (vblank_event_func(ct, &when_ns)) {
			comp_vblank_log_push(log, COMP_VBLANK_LOG_STREAM_VBLANK, seq, COMP_VBLANK_LOG_FPO, when_ns,
			                     registered_ns);
		} else {
			comp_vblank_log_push(log, COMP_VBLANK_LOG_STREAM_VBLANK, seq, COMP_VBLANK_LOG_FPO_ERROR,
			                     os_monotonic_get_ns(), 0);
			// Don't spin if events keep failing.
			os_nanosleep(U_TIME_1MS_IN_NS);
		}
		seq++;

		os_thread_helper_lock(&cts->vblank_log.thread);
	}

	os_thread_helper_unlock(&cts->vblank_log.thread);

	return NULL;
}

static bool
create_vblank_log_thread(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	int thread_ret = os_thread_helper_start(&cts->vblank_log.thread, run_vblank_log_thread, ct);
	if (thread_ret != 0) {
		COMP_ERROR(ct->c, "Failed to start vblank log thread");
		return false;
	}

	cts->vblank_log.thread_running = true;

	return true;
}
#endif

static void
log_present(struct comp_target_swapchain *cts, int64_t begin_ns, int64_t end_ns, VkResult ret)
{
	int64_t frame_id = cts->current_frame_id;

	log_frame_event(cts, frame_id, COMP_VBLANK_LOG_PRESENT_BEGIN, begin_ns, frame_id);
	log_frame_event(cts, frame_id, COMP_VBLANK_LOG_PRESENT_END, end_ns, ret);

#if defined(VK_EXT_display_surface_counter) && defined(VK_EXT_display_control)
	// Same thread as present and present wait, which externally synchronize the swapchain.
	if (cts->vblank_log.counter_enabled && ret == VK_SUCCESS) {
		uint64_t counter = get_surface_counter_val(&cts->base);
		log_frame_event(cts, frame_id, COMP_VBLANK_LOG_PRESENT_COUNTER, os_monotonic_get_ns(),
		                (int64_t)counter);
	}
#endif

	// Start the log thread after the second present, like the pacer thread skips its first event.
	cts->vblank_log.present_count++;
	if (cts->vblank_log.thread_running && cts->vblank_log.present_count == 2) {
		os_thread_helper_lock(&cts->vblank_log.thread);
		cts->vblank_log.listening = true;
		os_thread_helper_signal_locked(&cts->vblank_log.thread);
		os_thread_helper_unlock(&cts->vblank_log.thread);
	}
}

static void
target_fini_semaphores(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);

	if (cts->base.semaphores.present_complete != VK_NULL_HANDLE) {
		vk->vkDestroySemaphore(vk->device, cts->base.semaphores.present_complete, NULL);
		cts->base.semaphores.present_complete = VK_NULL_HANDLE;
	}

	if (cts->base.semaphores.render_complete != VK_NULL_HANDLE) {
		vk->vkDestroySemaphore(vk->device, cts->base.semaphores.render_complete, NULL);
		cts->base.semaphores.render_complete = VK_NULL_HANDLE;
	}
}

static void
target_init_semaphores(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);
	VkResult ret;

	target_fini_semaphores(cts);

	VkSemaphoreCreateInfo info = {
	    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
	};

	ret = vk->vkCreateSemaphore(vk->device, &info, NULL, &cts->base.semaphores.present_complete);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(cts->base.c, "vkCreateSemaphore: %s", vk_str_result(ret));
	}

	VK_NAME_SEMAPHORE(vk, cts->base.semaphores.present_complete,
	                  "comp_target_swapchain semaphore present complete");

	cts->base.semaphores.render_complete_is_timeline = false;
	ret = vk->vkCreateSemaphore(vk->device, &info, NULL, &cts->base.semaphores.render_complete);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(cts->base.c, "vkCreateSemaphore: %s", vk_str_result(ret));
	}

	VK_NAME_SEMAPHORE(vk, cts->base.semaphores.render_complete, "comp_target_swapchain semaphore render complete");
}


/*
 *
 * Member functions.
 *
 */

static void
comp_target_swapchain_create_images(struct comp_target *ct,
                                    const struct comp_target_create_images_info *create_info,
                                    struct vk_bundle_queue *present_queue)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	struct vk_bundle *vk = get_vk(cts);
	VkBool32 supported;
	VkResult ret;

	assert(present_queue != NULL);

	// Some platforms really don't like the pacing_compositor code.
	bool use_display_timing_if_available =
	    debug_get_bool_option_use_display_timing() && cts->timing_usage == COMP_TARGET_USE_DISPLAY_IF_AVAILABLE;

	// Free old image views.
	destroy_image_views(cts);

	target_init_semaphores(cts);

	VkSwapchainKHR old_swapchain_handle = cts->swapchain.handle;

	cts->base.image_count = 0;
	cts->swapchain.handle = VK_NULL_HANDLE;
	cts->present_mode = create_info->present_mode;
	cts->preferred.color_space = create_info->color_space;


	/*
	 * Checking for support and selecting some properties.
	 */

	// Get information.
	struct vk_surface_info info = {0};
	ret = vk_surface_info_fill_in(vk, &info, cts->surface.handle);
	if (ret != VK_SUCCESS) {
		VK_ERROR(vk, "vk_surface_info_fill_in: %s", vk_str_result(ret));
		destroy_old(cts, old_swapchain_handle);
		ensure_pacer(cts, use_display_timing_if_available);
		return;
	}

#ifdef VK_KHR_present_id2
	cts->surface.present_id2_supported = vk->features.present_id2 && info.present_id2_caps.presentId2Supported;
#endif
#ifdef VK_KHR_present_wait2
	cts->surface.present_wait2_supported =
	    vk->features.present_wait2 && info.present_wait2_caps.presentWait2Supported;
#endif
#ifdef VK_EXT_present_timing
	// Only possible if XRT_COMPOSITOR_PRESENT_TIMING or XRT_COMPOSITOR_VBLANK_LOCK enabled the extension.
	cts->present_timing.enabled = vk->features.present_timing && cts->surface.present_id2_supported &&
	                              info.present_timing_caps.presentTimingSupported;
	cts->present_timing.stages = info.present_timing_caps.presentStageQueries;
	cts->present_timing.absolute_supported =
	    vk->features.present_at_absolute_time && info.present_timing_caps.presentAtAbsoluteTimeSupported;
	if (vk->has_EXT_present_timing) {
		COMP_INFO(ct->c,
		          "Present timing: feature %d, surface supported %d, absolute %d, relative %d, stages 0x%x",
		          vk->features.present_timing, info.present_timing_caps.presentTimingSupported,
		          info.present_timing_caps.presentAtAbsoluteTimeSupported,
		          info.present_timing_caps.presentAtRelativeTimeSupported,
		          info.present_timing_caps.presentStageQueries);
	}
#endif

	// If we have the present wait extension, mark it as supported now
	ct->wait_for_present_supported =
	    ((vk->features.present_id && vk->features.present_wait) ||
	     (cts->surface.present_id2_supported && cts->surface.present_wait2_supported)) &&
	    debug_get_bool_option_use_present_wait();

	// Can we create swapchains from the surface on this device and queue.
	ret = comp_target_queue_supports_present(ct, present_queue, &supported);
	VK_CHK_WITH_GOTO(ret, "comp_target_queue_supports_present", error_print_and_free);
	if (!supported) {
		/*
		 * As the code is written now this won't actually fail in this
		 * function, we can happily create the images. But when trying
		 * to present the images it will fail.
		 */
		COMP_ERROR(ct->c, "Queue family (index: %u) does not support presentation ops for %s surfaces.",
		           present_queue->family_index, ct->name);
		goto error_print_and_free;
	}

	// Check that the present mode is supported.
	bool bret = check_surface_present_mode( //
	    cts,                                //
	    &info,                              //
	    create_info->image_usage,           //
	    cts->present_mode);                 //
	if (!bret) {
		goto error_print_and_free;
	}

	// Find the correct format.
	if (!find_surface_format(cts, create_info, &info, &cts->surface.format)) {
		goto error_print_and_free;
	}

	// Always print the first one.
	enum u_logging_level print_log_level = U_LOGGING_DEBUG;
	if (!cts->has_logged_info) {
		print_log_level = U_LOGGING_INFO;
		cts->has_logged_info = true;
	}

	// Print info about the surface.
	vk_print_surface_info(vk, &info, print_log_level);

	// Get the caps first.
	VkSurfaceCapabilitiesKHR surface_caps = info.caps;

	// Now we can free the info.
	vk_surface_info_destroy(&info);


	/*
	 * Non-failable selections.
	 */

	// Get the extents of the swapchain.
	VkExtent2D extent = select_extent(cts, surface_caps, create_info->extent);

	if (surface_caps.currentTransform & VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR ||
	    surface_caps.currentTransform & VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR) {
		COMP_DEBUG(ct->c, "Swapping width and height, since we are going to pre rotate");
		uint32_t w2 = extent.width;
		uint32_t h2 = extent.height;
		extent.width = h2;
		extent.height = w2;
	}

	const uint32_t preferred_at_least_image_count = debug_get_num_option_preferred_at_least_image_count();

	// Get the image count.
	uint32_t image_count = select_image_count(cts, surface_caps, preferred_at_least_image_count);

	/*
	 * VUID-VkSwapchainCreateInfoKHR-compositeAlpha-01280
	 * compositeAlpha must be one of the bits present in the supportedCompositeAlpha member of the
	 * VkSurfaceCapabilitiesKHR structure returned by vkGetPhysicalDeviceSurfaceCapabilitiesKHR for the surface.
	 */
	VkCompositeAlphaFlagsKHR composite_alpha = 0;
	if (surface_caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
		composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	} else if (surface_caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
		composite_alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
	} else {
		COMP_ERROR(ct->c, "Unsupported composite alpha");
		goto error_print_and_free;
	}

	/*
	 * Do the creation.
	 */

	// Create the swapchain now.
	VkSwapchainCreateInfoKHR swapchain_info = {
	    .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
	    .surface = cts->surface.handle,
	    .minImageCount = image_count,
	    .imageFormat = cts->surface.format.format,
	    .imageColorSpace = cts->surface.format.colorSpace,
	    .imageExtent =
	        {
	            .width = extent.width,
	            .height = extent.height,
	        },
	    .imageArrayLayers = 1,
	    .imageUsage = create_info->image_usage,
	    .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
	    .queueFamilyIndexCount = 0,
	    .preTransform = surface_caps.currentTransform,
	    .compositeAlpha = composite_alpha,
	    .presentMode = cts->present_mode,
	    .clipped = VK_TRUE,
	    .oldSwapchain = old_swapchain_handle,
	};

#if defined(VK_KHR_present_id2) && defined(VK_KHR_present_wait2)
	if (cts->surface.present_id2_supported && cts->surface.present_wait2_supported) {
		swapchain_info.flags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
		swapchain_info.flags |= VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
	}
#endif

#ifdef VK_EXT_present_timing
	if (cts->present_timing.enabled) {
		swapchain_info.flags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT;
	}
#endif

#if defined(VK_EXT_display_surface_counter) && defined(VK_EXT_display_control)
	// Timing log only: the vblank counter must be requested at swapchain creation.
	VkSwapchainCounterCreateInfoEXT counter_info = {
	    .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_COUNTER_CREATE_INFO_EXT,
	    .surfaceCounters = VK_SURFACE_COUNTER_VBLANK_EXT,
	};

	cts->vblank_log.counter_enabled = false;
	if (cts->vblank_log.log != NULL && vk->has_EXT_display_control && vk->has_EXT_display_surface_counter &&
	    check_surface_counter_caps(ct, vk, cts) &&
	    (cts->surface.surface_counter_flags & VK_SURFACE_COUNTER_VBLANK_EXT) != 0) {
		vk_append_to_pnext_chain((VkBaseInStructure *)&swapchain_info, (VkBaseInStructure *)&counter_info);
		cts->vblank_log.counter_enabled = true;
	}
#endif

	// Print what we are creating.
	vk_print_swapchain_create_info(vk, &swapchain_info, print_log_level);

	// Everything decided and logged, do the creation.
	ret = vk->vkCreateSwapchainKHR(vk->device, &swapchain_info, NULL, &cts->swapchain.handle);

	// Always destroy the old.
	destroy_old(cts, old_swapchain_handle);

	if (ret != VK_SUCCESS) {
		COMP_ERROR(ct->c, "vkCreateSwapchainKHR: %s", vk_str_result(ret));
		ensure_pacer(cts, use_display_timing_if_available);
		return;
	}

	VK_NAME_SWAPCHAIN(vk, cts->swapchain.handle, "comp_target_swapchain swapchain");

#ifdef VK_EXT_present_timing
	present_timing_setup(cts);
#endif


	/*
	 * Set target info.
	 */

	cts->base.width = extent.width;
	cts->base.height = extent.height;
	cts->base.format = cts->surface.format.format;
	cts->base.final_layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	cts->base.surface_transform = surface_caps.currentTransform;
	cts->base.present_load_op = VK_ATTACHMENT_LOAD_OP_CLEAR;

#ifdef VK_KHR_shared_presentable_image
	if (is_shared_presentable_image(cts)) {
		cts->base.present_load_op = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		cts->base.final_layout = VK_IMAGE_LAYOUT_SHARED_PRESENT_KHR;
	}
#endif

	create_image_views(cts);

#ifdef VK_EXT_display_control
	if (!check_surface_counter_caps(ct, vk, cts)) {
		COMP_ERROR(ct->c, "Failed to query surface counter capabilities");
	}

	if (vk->has_EXT_display_control && cts->display != VK_NULL_HANDLE) {
		if (cts->vblank.thread_running) {
			// Already running.
		} else if (create_vblank_event_thread(ct)) {
			COMP_INFO(ct->c, "Started vblank event thread!");
		} else {
			COMP_ERROR(ct->c, "Failed to start vblank event thread!");
		}
	} else {
		COMP_INFO(ct->c, "Not using vblank event thread!");
	}

	if (cts->vblank_log.log != NULL && vk->has_EXT_display_control && cts->display != VK_NULL_HANDLE &&
	    !cts->vblank_log.thread_running) {
		cts->vblank_log.listening = cts->vblank_log.present_count >= 2;
		create_vblank_log_thread(ct);
	}
#endif

#ifdef VK_EXT_present_timing
	/*
	 * The flip time is relative to the desired present time, which the pacer
	 * only puts on the start of blanking when it gets the vblank events.
	 */
	cts->present_timing.vblank_lock = false;
	if (ct->c->settings.vblank_lock) {
		if (cts->present_timing.enabled && cts->present_timing.absolute_supported &&
		    cts->vblank.thread_running) {
			cts->present_timing.vblank_lock = true;
			COMP_INFO(ct->c, "Vblank lock: flips land %" PRId64 " us after blanking starts",
			          ct->c->settings.flip_offset_ns / 1000);
		} else {
			COMP_INFO(ct->c,
			          "Vblank lock not used: needs VK_EXT_present_timing with absolute present times and "
			          "the vblank event thread (present timing %d, absolute %d, vblank thread %d)",
			          cts->present_timing.enabled, cts->present_timing.absolute_supported,
			          cts->vblank.thread_running);
		}
	}
#endif

	ensure_pacer(cts, use_display_timing_if_available);

	if (cts->vblank_log.log != NULL) {
		struct comp_vblank_log *log = cts->vblank_log.log;
		comp_vblank_log_meta(log, "swapchain_created_ns=%" PRId64, os_monotonic_get_ns());
		// Back to back clock pair, to line the log up with wall clock tools.
		comp_vblank_log_meta(log, "clock_pair_ns=%" PRId64 " %" PRId64, os_monotonic_get_ns(),
		                     os_realtime_get_ns());
		comp_vblank_log_meta(log, "frame_interval_ns=%" PRId64, ct->c->frame_interval_ns);
		comp_vblank_log_meta(log, "present_mode=%s", vk_str_present_mode(cts->present_mode));
		comp_vblank_log_meta(log, "image_count=%u", cts->base.image_count);
		comp_vblank_log_meta(log, "extent=%ux%u", extent.width, extent.height);
		comp_vblank_log_meta(log, "surface_counter_flags=0x%x", (unsigned)cts->surface.surface_counter_flags);
		comp_vblank_log_meta(log, "counter_enabled=%d", cts->vblank_log.counter_enabled);
		comp_vblank_log_meta(log, "present_id2=%d", cts->surface.present_id2_supported);
		comp_vblank_log_meta(log, "present_wait2=%d", cts->surface.present_wait2_supported);
		comp_vblank_log_meta(log, "display_control=%d", vk->has_EXT_display_control);
		comp_vblank_log_meta(log, "pacer_vblank_thread=%d", cts->vblank.thread_running);
		comp_vblank_log_meta(log, "log_vblank_thread=%d", cts->vblank_log.thread_running);
		comp_vblank_log_meta(log, "present_timing=%d", cts->present_timing.enabled);
		comp_vblank_log_meta(log, "present_timing_stages=0x%x", cts->present_timing.stages);
		comp_vblank_log_meta(log, "present_timing_absolute=%d", cts->present_timing.absolute_supported);
		comp_vblank_log_meta(log, "present_timing_time_domain=%d", cts->present_timing.time_domain);
		comp_vblank_log_meta(log, "vblank_lock=%d", cts->present_timing.vblank_lock);
		comp_vblank_log_meta(log, "flip_offset_ns=%" PRId64, ct->c->settings.flip_offset_ns);
	}

	// Done now.
	return;

error_print_and_free:
	vk_print_surface_info(vk, &info, U_LOGGING_ERROR);
	destroy_old(cts, old_swapchain_handle);
	vk_surface_info_destroy(&info);
	ensure_pacer(cts, use_display_timing_if_available);
}

static bool
comp_target_swapchain_has_images(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	return cts->surface.handle != VK_NULL_HANDLE && cts->swapchain.handle != VK_NULL_HANDLE;
}

static VkResult
comp_target_swapchain_acquire_next_image(struct comp_target *ct, uint32_t *out_index)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	struct vk_bundle *vk = get_vk(cts);

	if (!comp_target_swapchain_has_images(ct)) {
		//! @todo what error to return here?
		return VK_ERROR_INITIALIZATION_FAILED;
	}

#ifdef VK_KHR_shared_presentable_image
	const bool is_shared_presentable = is_shared_presentable_image(cts);

	if (is_shared_presentable && cts->shared_present_acquired) {
		*out_index = 0;
		return vk->vkGetSwapchainStatusKHR(vk->device, cts->swapchain.handle);
	}
#endif

	VkResult ret = vk->vkAcquireNextImageKHR(  //
	    vk->device,                            // device
	    cts->swapchain.handle,                 // swapchain
	    UINT64_MAX,                            // timeout
	    cts->base.semaphores.present_complete, // semaphore
	    VK_NULL_HANDLE,                        // fence
	    out_index);                            // pImageIndex
	VK_CHK_AND_RET(ret, "vkAcquireNextImageKHR");

#ifdef VK_KHR_shared_presentable_image
	if (is_shared_presentable) {
		assert(*out_index == 0);
		cts->shared_present_acquired = true;
	}
#endif

	return ret;
}

static VkResult
comp_target_swapchain_present(struct comp_target *ct,
                              struct vk_bundle_queue *present_queue,
                              uint32_t index,
                              uint64_t timeline_semaphore_value,
                              int64_t desired_present_time_ns,
                              int64_t present_slop_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	struct vk_bundle *vk = get_vk(cts);

	assert(present_queue != NULL);
	assert(cts->current_frame_id > 0);
	assert(cts->current_frame_id <= UINT32_MAX);

	VkPresentInfoKHR present_info = {
	    .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
	    .pNext = NULL,
	    .waitSemaphoreCount = 1,
	    .pWaitSemaphores = &cts->base.semaphores.render_complete,
	    .swapchainCount = 1,
	    .pSwapchains = &cts->swapchain.handle,
	    .pImageIndices = &index,
	};

#ifdef VK_GOOGLE_display_timing
	VkPresentTimeGOOGLE times = {
	    .presentID = (uint32_t)cts->current_frame_id,
	    .desiredPresentTime = desired_present_time_ns - present_slop_ns,
	};

	VkPresentTimesInfoGOOGLE timings = {
	    .sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE,
	    .swapchainCount = 1,
	    .pTimes = &times,
	};

	if (vk->has_GOOGLE_display_timing) {
		vk_append_to_pnext_chain((VkBaseInStructure *)&present_info, (VkBaseInStructure *)&timings);
	}
#endif

#if defined(VK_KHR_present_id) || defined(VK_KHR_present_id2)
	uint64_t present_id = (uint64_t)cts->current_frame_id;

#ifdef VK_KHR_present_id2
	VkPresentId2KHR vk_present_id2 = {
	    .sType = VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR,
	    .swapchainCount = 1,
	    .pPresentIds = &present_id,
	};
#endif

#ifdef VK_KHR_present_id
	VkPresentIdKHR vk_present_id = {
	    .sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR,
	    .swapchainCount = 1,
	    .pPresentIds = &present_id,
	};
#endif

#ifdef VK_KHR_present_id2
	if (cts->surface.present_id2_supported && cts->surface.present_wait2_supported) {
		vk_append_to_pnext_chain((VkBaseInStructure *)&present_info, (VkBaseInStructure *)&vk_present_id2);
	} else
#endif

	{
#ifdef VK_KHR_present_id
		if (vk->features.present_id && vk->features.present_wait) {
			vk_append_to_pnext_chain((VkBaseInStructure *)&present_info,
			                         (VkBaseInStructure *)&vk_present_id);
		}
#endif
	}
#endif


#ifdef VK_EXT_present_timing
	VkPresentTimingInfoEXT pt_info = {
	    .sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT,
	    .timeDomainId = cts->present_timing.time_domain_id,
	    .presentStageQueries = cts->present_timing.stages,
	};
	VkPresentTimingsInfoEXT pt_infos = {
	    .sType = VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT,
	    .swapchainCount = 1,
	    .pTimingInfos = &pt_info,
	};

	if (cts->present_timing.enabled) {
		// Let the driver time the flip, so it lands in vertical blanking.
		if (cts->present_timing.vblank_lock && desired_present_time_ns > 0) {
			int64_t target_ns = desired_present_time_ns + present_timing_target_offset_ns(cts);
			pt_info.targetTime = (uint64_t)(target_ns - cts->present_timing.to_monotonic_ns);
			pt_info.targetTimeDomainPresentStage = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;
			log_frame_event(cts, cts->current_frame_id, COMP_VBLANK_LOG_PT_TARGET, target_ns,
			                (int64_t)pt_info.targetTime);
		}
		vk_append_to_pnext_chain((VkBaseInStructure *)&present_info, (VkBaseInStructure *)&pt_infos);
	}
#endif

	// Need to take the queue lock for present.
	vk_queue_lock(present_queue);
	int64_t present_begin_ns = cts->vblank_log.log != NULL ? os_monotonic_get_ns() : 0;
	VkResult ret = vk->vkQueuePresentKHR(present_queue->queue, &present_info);
	int64_t present_end_ns = cts->vblank_log.log != NULL ? os_monotonic_get_ns() : 0;
	vk_queue_unlock(present_queue);

	if (cts->vblank_log.log != NULL) {
		log_present(cts, present_begin_ns, present_end_ns, ret);
	}


#ifdef VK_EXT_display_control
	if (cts->vblank.thread_running) {
		os_thread_helper_lock(&cts->vblank.event_thread);
		if (!cts->vblank.should_wait) {
			cts->vblank.should_wait = true;
			os_thread_helper_signal_locked(&cts->vblank.event_thread);
		}
		os_thread_helper_unlock(&cts->vblank.event_thread);
	}
#endif

	return ret;
}

static VkResult
do_wait_for_present(struct comp_target_swapchain *cts, time_duration_ns timeout_ns)
{
	struct vk_bundle *vk = get_vk(cts);

#ifdef VK_KHR_present_wait2
	if (cts->surface.present_wait2_supported) {
		VkPresentWait2InfoKHR info2 = {
		    .sType = VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR,
		    .pNext = NULL,
		    .presentId = (uint64_t)cts->current_frame_id,
		    .timeout = timeout_ns,
		};

		return vk->vkWaitForPresent2KHR(vk->device, cts->swapchain.handle, &info2);
	}

#endif

#ifdef VK_KHR_present_wait
	if (!vk->features.present_wait) {
		return VK_ERROR_EXTENSION_NOT_PRESENT;
	}

	// @note current frame ID is incremented by 1 to match the ID given to Vulkan, see comp_target_swapchain_present
	return vk->vkWaitForPresentKHR(vk->device, cts->swapchain.handle, (uint64_t)cts->current_frame_id, timeout_ns);
#else
	return VK_ERROR_EXTENSION_NOT_PRESENT;
#endif
}

static VkResult
comp_target_swapchain_wait_for_present(struct comp_target *ct, time_duration_ns timeout_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	if (cts->vblank_log.log == NULL) {
		return do_wait_for_present(cts, timeout_ns);
	}

	int64_t frame_id = cts->current_frame_id;
	log_frame_event(cts, frame_id, COMP_VBLANK_LOG_WAIT_BEGIN, os_monotonic_get_ns(), frame_id);
	VkResult ret = do_wait_for_present(cts, timeout_ns);
	log_frame_event(cts, frame_id, COMP_VBLANK_LOG_WAIT_END, os_monotonic_get_ns(), ret);

	return ret;
}

static bool
comp_target_swapchain_check_ready(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	return cts->surface.handle != VK_NULL_HANDLE;
}

static inline bool
comp_target_swapchain_is_shared_presentable_image(struct comp_target *ct)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	return is_shared_presentable_image(cts);
}


/*
 *
 * Timing member functions.
 *
 */

static void
comp_target_swapchain_allocate_frame(struct comp_target *ct, int64_t *out_frame_id)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	int64_t frame_id = -1;
	u_pc_allocate_frame(cts->upc, &frame_id);

	cts->current_frame_id = frame_id;

	*out_frame_id = frame_id;
}

static void
comp_target_swapchain_update_present_offset(struct comp_target *ct,
                                            int64_t frame_id,
                                            int64_t present_to_display_offset_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	u_pc_update_present_offset(cts->upc, frame_id, present_to_display_offset_ns);
}

static void
comp_target_swapchain_calc_frame_pacing(struct comp_target *ct,
                                        int64_t frame_id,
                                        int64_t *out_wake_up_time_ns,
                                        int64_t *out_desired_present_time_ns,
                                        int64_t *out_present_slop_ns,
                                        int64_t *out_predicted_display_time_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	int64_t wake_up_time_ns = 0;
	int64_t desired_present_time_ns = 0;
	int64_t present_slop_ns = 0;
	int64_t predicted_display_time_ns = 0;
	int64_t predicted_display_period_ns = 0;
	int64_t min_display_period_ns = 0;
	int64_t now_ns = os_monotonic_get_ns();

	u_pc_predict_frame(cts->upc,                     //
	                   frame_id,                     //
	                   now_ns,                       //
	                   &wake_up_time_ns,             //
	                   &desired_present_time_ns,     //
	                   &present_slop_ns,             //
	                   &predicted_display_time_ns,   //
	                   &predicted_display_period_ns, //
	                   &min_display_period_ns);      //

	*out_wake_up_time_ns = wake_up_time_ns;
	*out_desired_present_time_ns = desired_present_time_ns;
	*out_predicted_display_time_ns = predicted_display_time_ns;
	*out_present_slop_ns = present_slop_ns;

	if (cts->vblank_log.log != NULL) {
		log_frame_event(cts, frame_id, COMP_VBLANK_LOG_PREDICT_NOW, now_ns, 0);
		log_frame_event(cts, frame_id, COMP_VBLANK_LOG_WAKE_UP, wake_up_time_ns, 0);
		log_frame_event(cts, frame_id, COMP_VBLANK_LOG_DESIRED_PRESENT, desired_present_time_ns,
		                present_slop_ns);
		log_frame_event(cts, frame_id, COMP_VBLANK_LOG_PREDICTED_DISPLAY, predicted_display_time_ns,
		                predicted_display_period_ns);
	}
}

static void
comp_target_swapchain_mark_timing_point(struct comp_target *ct,
                                        enum comp_target_timing_point point,
                                        int64_t frame_id,
                                        int64_t when_ns)
{
	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	assert(frame_id == cts->current_frame_id);

	switch (point) {
	case COMP_TARGET_TIMING_POINT_WAKE_UP:
		u_pc_mark_point(cts->upc, U_TIMING_POINT_WAKE_UP, cts->current_frame_id, when_ns);
		break;
	case COMP_TARGET_TIMING_POINT_BEGIN:
		u_pc_mark_point(cts->upc, U_TIMING_POINT_BEGIN, cts->current_frame_id, when_ns);
		break;
	case COMP_TARGET_TIMING_POINT_SUBMIT_BEGIN:
		u_pc_mark_point(cts->upc, U_TIMING_POINT_SUBMIT_BEGIN, cts->current_frame_id, when_ns);
		break;
	case COMP_TARGET_TIMING_POINT_SUBMIT_END:
		u_pc_mark_point(cts->upc, U_TIMING_POINT_SUBMIT_END, cts->current_frame_id, when_ns);
		break;
	default: assert(false);
	}

	if (cts->vblank_log.log != NULL) {
		enum comp_vblank_log_event event = COMP_VBLANK_LOG_MARK_WAKE_UP;
		switch (point) {
		case COMP_TARGET_TIMING_POINT_WAKE_UP: event = COMP_VBLANK_LOG_MARK_WAKE_UP; break;
		case COMP_TARGET_TIMING_POINT_BEGIN: event = COMP_VBLANK_LOG_MARK_BEGIN; break;
		case COMP_TARGET_TIMING_POINT_SUBMIT_BEGIN: event = COMP_VBLANK_LOG_MARK_SUBMIT_BEGIN; break;
		case COMP_TARGET_TIMING_POINT_SUBMIT_END: event = COMP_VBLANK_LOG_MARK_SUBMIT_END; break;
		default: break;
		}
		log_frame_event(cts, frame_id, event, when_ns, 0);
	}
}

static VkResult
comp_target_swapchain_update_timings(struct comp_target *ct)
{
	COMP_TRACE_MARKER();

	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	do_update_timings_google_display_timing(cts);
	do_update_timings_vblank_thread(cts);
#ifdef VK_EXT_present_timing
	present_timing_drain(cts);
#endif

	return VK_SUCCESS;
}

static void
comp_target_swapchain_info_gpu(
    struct comp_target *ct, int64_t frame_id, int64_t gpu_start_ns, int64_t gpu_end_ns, int64_t when_ns)
{
	COMP_TRACE_MARKER();

	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;

	u_pc_info_gpu(cts->upc, frame_id, gpu_start_ns, gpu_end_ns, when_ns);

	log_frame_event(cts, frame_id, COMP_VBLANK_LOG_GPU_START, gpu_start_ns, when_ns);
	log_frame_event(cts, frame_id, COMP_VBLANK_LOG_GPU_END, gpu_end_ns, when_ns);
}


/*
 *
 * 'Exported' functions.
 *
 */

void
comp_target_swapchain_override_extents(struct comp_target_swapchain *cts, VkExtent2D extent)
{
	VkExtent2D old = cts->override.extent;

	COMP_INFO(                                                                  //
	    cts->base.c,                                                            //
	    "Target '%s' overrides compositor extents with (%ux%u) was (%ux%u %s)", //
	    cts->base.name,                                                         //
	    extent.width,                                                           //
	    extent.height,                                                          //
	    old.width,                                                              //
	    old.height,                                                             //
	    cts->override.compositor_extent ? "true" : "false");                    //

	cts->override.compositor_extent = true;
	cts->override.extent = extent;
}

void
comp_target_swapchain_cleanup(struct comp_target_swapchain *cts)
{
	struct vk_bundle *vk = get_vk(cts);

	// Thread if it has been started must be stopped first.
	if (cts->vblank.thread_running) {
		// Destroy also stops the thread.
		os_thread_helper_destroy(&cts->vblank.event_thread);
		cts->vblank.thread_running = false;
	}

	if (cts->vblank_log.log != NULL) {
		// Destroy also stops the thread, then no producers are left.
		os_thread_helper_destroy(&cts->vblank_log.thread);
		cts->vblank_log.thread_running = false;
		comp_vblank_log_destroy(&cts->vblank_log.log);
	}

	destroy_image_views(cts);

	if (cts->swapchain.handle != VK_NULL_HANDLE) {
		vk->vkDestroySwapchainKHR( //
		    vk->device,            // device
		    cts->swapchain.handle, // swapchain
		    NULL);                 //
		cts->swapchain.handle = VK_NULL_HANDLE;
	}

	if (cts->surface.handle != VK_NULL_HANDLE) {
		vk->vkDestroySurfaceKHR( //
		    vk->instance,        // instance
		    cts->surface.handle, // surface
		    NULL);               //
		cts->surface.handle = VK_NULL_HANDLE;
	}

	target_fini_semaphores(cts);

	u_pc_destroy(&cts->upc);
}

static VkResult
comp_target_swapchain_queue_supports_present(struct comp_target *ct,
                                             struct vk_bundle_queue *queue,
                                             VkBool32 *out_supported)
{
	COMP_TRACE_MARKER();

	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)ct;
	struct vk_bundle *vk = get_vk(cts);

	VkResult ret = vk->vkGetPhysicalDeviceSurfaceSupportKHR( //
	    vk->physical_device,                                 // physicalDevice
	    queue->family_index,                                 // queueFamilyIndex
	    cts->surface.handle,                                 // surface
	    out_supported);                                      // pSupported

	VK_CHK_AND_RET(ret, "vkGetPhysicalDeviceSurfaceSupportKHR");
	return VK_SUCCESS;
}

void
comp_target_swapchain_init_and_set_fnptrs(struct comp_target_swapchain *cts,
                                          enum comp_target_display_timing_usage timing_usage)
{
	cts->timing_usage = timing_usage;
	cts->base.check_ready = comp_target_swapchain_check_ready;
	cts->base.is_shared_presentable_image = comp_target_swapchain_is_shared_presentable_image;
	cts->base.create_images = comp_target_swapchain_create_images;
	cts->base.has_images = comp_target_swapchain_has_images;
	cts->base.acquire = comp_target_swapchain_acquire_next_image;
	cts->base.present = comp_target_swapchain_present;
	cts->base.wait_for_present = comp_target_swapchain_wait_for_present;
	cts->base.allocate_frame = comp_target_swapchain_allocate_frame;
	cts->base.update_present_offset = comp_target_swapchain_update_present_offset;
	cts->base.calc_frame_pacing = comp_target_swapchain_calc_frame_pacing;
	cts->base.mark_timing_point = comp_target_swapchain_mark_timing_point;
	cts->base.update_timings = comp_target_swapchain_update_timings;
	cts->base.info_gpu = comp_target_swapchain_info_gpu;
	cts->base.queue_supports_present = comp_target_swapchain_queue_supports_present;

	os_thread_helper_init(&cts->vblank.event_thread);

	// NULL unless XRT_COMPOSITOR_VBLANK_LOG is set.
	cts->vblank_log.log = comp_vblank_log_create();
	if (cts->vblank_log.log != NULL) {
		os_thread_helper_init(&cts->vblank_log.thread);
	}
}
