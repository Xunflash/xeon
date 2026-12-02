// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#include "fx_vk.h"
#include <assert.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <wlr/render/allocator.h>
#include <wlr/render/dmabuf.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/pass.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/vulkan.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/addon.h>
#include <wlr/util/log.h>
#include <wlr/util/transform.h>
#include "common/list.h"
#include "common/macros.h"
#include "common/mem.h"
#include "fx_config.h"
#include "output.h"
#include "view.h"

/* Embedded SPIR-V shaders generated at build time by glslc (-mfmt=c emits braces) */
static const uint32_t spv_quad_vert[] =
#include "quad_vert.spv.h"
;
static const uint32_t spv_blur_down_frag[] =
#include "blur_down_frag.spv.h"
;
static const uint32_t spv_blur_up_frag[] =
#include "blur_up_frag.spv.h"
;
static const uint32_t spv_surface_rounded_frag[] =
#include "surface_rounded_frag.spv.h"
;
static const uint32_t spv_liquid_glass_frag[] =
#include "liquid_glass_frag.spv.h"
;
static const uint32_t spv_shadow_frag[] =
#include "shadow_frag.spv.h"
;

#define FX_BLUR_LEVELS 4
#define FX_FRAMES_IN_FLIGHT 3
#define FX_MAX_DESC_SETS 1024
#define FX_SCENE_FORMAT VK_FORMAT_B8G8R8A8_UNORM

struct fx_push_constants {
	float dst_rect[4];
	float src_uv[4];
	float xform[4];
	float p0[4];
	float p1[4];
	float p2[4];
	float p3[4];
	float p4[4];
};

static_assert(sizeof(struct fx_push_constants) == 128,
	"push constants must stay within Vulkan 128-byte guaranteed minimum");

struct fx_vk_image_target {
	VkImage image;
	VkDeviceMemory memory;
	VkImageView view;
	VkFramebuffer fb_load;
	VkFramebuffer fb_clear;
	int width;
	int height;
};

struct fx_vk_export_slot {
	struct wlr_buffer *buf;
	struct wlr_texture *tex;
	VkImage img;
	VkDeviceMemory mem;
	VkImageView view;
	VkFramebuffer fb_clear;
	VkFramebuffer fb_load;
};

struct fx_swap_cache {
	struct wl_list link;
	struct fx_vk_ctx *vk;
	struct wlr_addon addon;
	VkImage img;
	VkDeviceMemory mem;
	VkImageView view;
	VkFramebuffer fb_clear;
	VkFramebuffer fb_load;
	int width;
	int height;
	uint64_t modifier;
};

struct fx_vk_output {
	struct wl_list link;
	struct output *output;
	int width;
	int height;

	/* Direct-to-swapchain fast path (zero extra blit, zero extra VRAM) */
	struct wlr_buffer *cur_out_buf;
	struct fx_swap_cache *cur_swap;
	int swap_phys_w;
	int swap_phys_h;
	int out_transform_inv;
	bool logged_swap_direct;

	/* Fallback direct-render triple-buffered DMA-BUF bridge back to wlroots */
	struct fx_vk_export_slot exports[FX_FRAMES_IN_FLIGHT];
	bool export_is_dmabuf;
	bool export_direct;
	uint32_t active_slot;

	/* Fallback offscreen scene target (only used when !export_direct && !cur_swap) */
	struct fx_vk_image_target scene;

	/* Ultra-fast 1/4-res Dual Kawase blur pyramid (zero full-res copy) */
	struct fx_vk_image_target blur_raw;
	struct fx_vk_image_target blur[FX_BLUR_LEVELS];

	/* Software fallback staging (used if allocator cannot export DMA-BUF) */
	VkBuffer staging_buf;
	VkDeviceMemory staging_mem;
	void *staging_map;
	size_t staging_size;

	/* Per-frame transient state */
	bool in_scene_pass;
	bool scene_cleared;
	bool backdrop_dirty;
	bool has_blur_this_frame;
	bool has_valid_blur;
	bool dirty_blur_valid;
	struct wlr_fbox dirty_blur_box;
	bool has_clip;
	struct wlr_box clip_box_upright;
	VkRect2D clip_scissor;
};

struct fx_buf_cache {
	struct wl_list link;
	struct fx_vk_ctx *vk;
	struct wlr_addon addon;
	struct wlr_texture *owned_tex;
	VkImage vk_image;
	VkFormat vk_format;
	VkImageView vk_view;
	bool is_dmabuf;
	bool dmabuf_checked;
	uint32_t last_seq;
};

struct fx_retired_view {
	struct wl_list link;
	VkImageView view;
	VkImage image;
	VkDeviceMemory mem;
	struct wlr_texture *tex;
};

struct fx_vk_ctx {
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;

	VkInstance instance;
	VkPhysicalDevice phys_dev;
	VkDevice device;
	uint32_t queue_family;
	VkQueue queue;
	VkPhysicalDeviceMemoryProperties mem_props;
	PFN_vkGetSemaphoreFdKHR get_sem_fd;

	VkCommandPool cmd_pool;
	VkCommandBuffer cmds[FX_FRAMES_IN_FLIGHT];
	VkFence fences[FX_FRAMES_IN_FLIGHT];
	VkSemaphore sync_sems[FX_FRAMES_IN_FLIGHT];
	VkDescriptorPool desc_pools[FX_FRAMES_IN_FLIGHT];

	/* Dedicated synchronous utility submission path (snapshots/init) */
	VkCommandBuffer cmd_util;
	VkFence fence_util;
	VkDescriptorPool desc_pool_util;

	/* Active command buffer / descriptor pool pointer for draw helpers */
	VkCommandBuffer cmd;
	VkDescriptorPool desc_pool;
	uint32_t frame_slot;
	uint32_t active_slot;
	uint32_t last_submitted_slot;
	uint64_t frame_count;
	bool in_frame;
	bool device_lost;

	/* Buffers locked for in-flight GPU reads per frame slot + async util path */
	struct wlr_buffer **pinned_bufs[FX_FRAMES_IN_FLIGHT];
	size_t pinned_count[FX_FRAMES_IN_FLIGHT];
	size_t pinned_cap[FX_FRAMES_IN_FLIGHT];
	struct wlr_buffer **util_pinned_bufs;
	size_t util_pinned_count;
	size_t util_pinned_cap;
	bool pinning_util;
	VkFramebuffer util_retire_fbs[2];
	VkBuffer util_retire_sbuf;
	VkDeviceMemory util_retire_smem;

	VkDescriptorSetLayout desc_layout;
	VkPipelineLayout pipe_layout;
	VkSampler sampler_linear;
	VkSampler sampler_nearest;

	VkRenderPass rp_scene_clear;
	VkRenderPass rp_scene_load;
	VkRenderPass rp_blur;

	VkPipeline pipe_blur_down;
	VkPipeline pipe_blur_up;
	VkPipeline pipe_surface;
	VkPipeline pipe_surface_opaque;
	VkPipeline pipe_liquid_glass;
	VkPipeline pipe_shadow;

	/* 1x1 opaque white fallback texture for unused sampler slots */
	VkImage dummy_img;
	VkDeviceMemory dummy_mem;
	VkImageView dummy_view;

	/* Persistent descriptor set for solid/border quads (zero per-draw update) */
	VkDescriptorPool solid_desc_pool;
	VkDescriptorSet solid_desc_set;

	/* Last-bound 1-texture descriptor cache (reused across clipped sub-rects) */
	VkImageView cached_ds_view;
	VkSampler cached_ds_sampler;
	VkImageLayout cached_ds_layout;
	VkDescriptorSet cached_ds;

	/* Owned copy of active software cursor texture (immune to cursor destroy) */
	VkImage cursor_src_img;
	VkImage cursor_img;
	VkDeviceMemory cursor_mem;
	VkImageView cursor_view;
	VkFormat cursor_fmt;
	int cursor_w;
	int cursor_h;

	/* Tiny 4x4 buffer used to flush wlroots Vulkan stage.cb SHM uploads */
	struct wlr_buffer *flush_buf;
	bool need_shm_flush;

	/* Optional XEON_FX_PROFILE=1 hardware GPU + CPU profiler */
	bool prof_enabled;
	VkQueryPool ts_pool;
	double ts_period_ns;
	bool slot_ts_written[FX_FRAMES_IN_FLIGHT];
	uint64_t prof_frame_start_ns;
	uint64_t prof_last_present_ns;
	uint64_t prof_window_start_ns;
	double prof_cur_wait_us;
	uint32_t prof_cur_blurs;
	uint32_t prof_cur_blur_skips;
	uint32_t prof_cur_sh;
	uint32_t prof_cur_gl;
	uint32_t prof_cur_so;
	uint32_t prof_cur_tx;
	uint32_t prof_cur_descs;
	int prof_cur_views;
	int prof_cur_cull_b;
	int prof_cur_cull_s;
	int prof_n;
	int prof_gpu_n;
	int prof_drops;
	double prof_ft_us[256];
	double prof_gpu_us[256];
	double prof_sum_cpu_us;
	double prof_sum_wait_us;
	double prof_sum_rec_us;
	double prof_sum_shm_us;
	double prof_sum_sub_us;
	double prof_sum_gpu_us;
	uint64_t prof_sum_blurs;
	uint64_t prof_sum_blur_skips;
	uint64_t prof_sum_sh;
	uint64_t prof_sum_gl;
	uint64_t prof_sum_so;
	uint64_t prof_sum_tx;
	uint64_t prof_sum_descs;
	uint64_t prof_sum_views;
	uint64_t prof_sum_cull_b;
	uint64_t prof_sum_cull_s;

	struct wl_list outputs;                        /* struct fx_vk_output.link */
	struct wl_list buf_caches;                     /* struct fx_buf_cache.link */
	struct wl_list swap_caches;                    /* struct fx_swap_cache.link */
	struct wl_list retired_views[FX_FRAMES_IN_FLIGHT];
	struct wl_list pending_retire;                 /* retired between frames */
};

static uint64_t
vk_now_ns(void)
{
	struct timespec ts = {0};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int
cmp_double(const void *a, const void *b)
{
	double da = *(const double *)a;
	double db = *(const double *)b;
	return (da > db) - (da < db);
}

static void
prof_flush_report(struct fx_vk_ctx *vk, uint64_t now_ns)
{
	int n = vk->prof_n;
	if (n <= 0) {
		return;
	}
	double secs = (double)(now_ns - vk->prof_window_start_ns) * 1e-9;
	double fps = secs > 0.001 ? (double)n / secs : 0.0;

	qsort(vk->prof_ft_us, (size_t)n, sizeof(double), cmp_double);
	double ft_p50 = vk->prof_ft_us[(n - 1) * 50 / 100] * 1e-3;
	double ft_p95 = vk->prof_ft_us[(n - 1) * 95 / 100] * 1e-3;
	double ft_p99 = vk->prof_ft_us[(n - 1) * 99 / 100] * 1e-3;
	double ft_max = vk->prof_ft_us[n - 1] * 1e-3;

	double gpu_avg = 0.0, gpu_p95 = 0.0, gpu_max = 0.0;
	if (vk->prof_gpu_n > 0) {
		qsort(vk->prof_gpu_us, (size_t)vk->prof_gpu_n, sizeof(double),
			cmp_double);
		gpu_avg = (vk->prof_sum_gpu_us / (double)vk->prof_gpu_n) * 1e-3;
		gpu_p95 = vk->prof_gpu_us[(vk->prof_gpu_n - 1) * 95 / 100] * 1e-3;
		gpu_max = vk->prof_gpu_us[vk->prof_gpu_n - 1] * 1e-3;
	}

	double dn = (double)n;
	wlr_log(WLR_INFO,
		"FX_PROF n=%d fps=%.2f drops=%d ft_ms(p50=%.2f p95=%.2f p99=%.2f max=%.2f) "
		"gpu_ms(avg=%.2f p95=%.2f max=%.2f) "
		"cpu_ms(tot=%.2f wait=%.2f rec=%.2f shm=%.2f sub=%.2f) "
		"blur=%.2f(skip=%.2f) draws(sh=%.1f gl=%.1f so=%.1f tx=%.1f) "
		"desc=%.1f views=%.1f(cb=%.1f cs=%.1f)",
		n, fps, vk->prof_drops, ft_p50, ft_p95, ft_p99, ft_max,
		gpu_avg, gpu_p95, gpu_max,
		(vk->prof_sum_cpu_us / dn) * 1e-3,
		(vk->prof_sum_wait_us / dn) * 1e-3,
		(vk->prof_sum_rec_us / dn) * 1e-3,
		(vk->prof_sum_shm_us / dn) * 1e-3,
		(vk->prof_sum_sub_us / dn) * 1e-3,
		(double)vk->prof_sum_blurs / dn,
		(double)vk->prof_sum_blur_skips / dn,
		(double)vk->prof_sum_sh / dn,
		(double)vk->prof_sum_gl / dn,
		(double)vk->prof_sum_so / dn,
		(double)vk->prof_sum_tx / dn,
		(double)vk->prof_sum_descs / dn,
		(double)vk->prof_sum_views / dn,
		(double)vk->prof_sum_cull_b / dn,
		(double)vk->prof_sum_cull_s / dn);

	vk->prof_n = 0;
	vk->prof_gpu_n = 0;
	vk->prof_drops = 0;
	vk->prof_sum_cpu_us = 0.0;
	vk->prof_sum_wait_us = 0.0;
	vk->prof_sum_rec_us = 0.0;
	vk->prof_sum_shm_us = 0.0;
	vk->prof_sum_sub_us = 0.0;
	vk->prof_sum_gpu_us = 0.0;
	vk->prof_sum_blurs = 0;
	vk->prof_sum_blur_skips = 0;
	vk->prof_sum_sh = 0;
	vk->prof_sum_gl = 0;
	vk->prof_sum_so = 0;
	vk->prof_sum_tx = 0;
	vk->prof_sum_descs = 0;
	vk->prof_sum_views = 0;
	vk->prof_sum_cull_b = 0;
	vk->prof_sum_cull_s = 0;
	vk->prof_window_start_ns = now_ns;
}

void
fx_vk_prof_views(struct fx_vk_ctx *vk, int total, int cull_body,
		int cull_shadow)
{
	if (!vk || !vk->prof_enabled) {
		return;
	}
	vk->prof_cur_views = total;
	vk->prof_cur_cull_b = cull_body;
	vk->prof_cur_cull_s = cull_shadow;
}

static uint32_t
find_mem_type(const struct fx_vk_ctx *vk, uint32_t type_bits,
		VkMemoryPropertyFlags req)
{
	for (uint32_t i = 0; i < vk->mem_props.memoryTypeCount; i++) {
		if ((type_bits & (1u << i))
				&& (vk->mem_props.memoryTypes[i].propertyFlags & req) == req) {
			return i;
		}
	}
	return UINT32_MAX;
}

static void
pin_buffer_for_util(struct fx_vk_ctx *vk, struct wlr_buffer *buf)
{
	if (!vk || !buf) {
		return;
	}
	for (size_t i = 0; i < vk->util_pinned_count; i++) {
		if (vk->util_pinned_bufs[i] == buf) {
			return;
		}
	}
	if (vk->util_pinned_count == vk->util_pinned_cap) {
		size_t new_cap = vk->util_pinned_cap ? vk->util_pinned_cap * 2 : 16;
		vk->util_pinned_bufs = xrealloc(vk->util_pinned_bufs,
			new_cap * sizeof(vk->util_pinned_bufs[0]));
		vk->util_pinned_cap = new_cap;
	}
	wlr_buffer_lock(buf);
	vk->util_pinned_bufs[vk->util_pinned_count++] = buf;
}

static void
util_release_completed(struct fx_vk_ctx *vk, bool wait)
{
	if (!vk || vk->device == VK_NULL_HANDLE || vk->fence_util == VK_NULL_HANDLE) {
		return;
	}
	if (wait) {
		vkWaitForFences(vk->device, 1, &vk->fence_util, VK_TRUE, UINT64_MAX);
	} else if (vkGetFenceStatus(vk->device, vk->fence_util) != VK_SUCCESS) {
		return;
	}
	for (size_t i = 0; i < vk->util_pinned_count; i++) {
		wlr_buffer_unlock(vk->util_pinned_bufs[i]);
	}
	vk->util_pinned_count = 0;
	for (int i = 0; i < 2; i++) {
		if (vk->util_retire_fbs[i] != VK_NULL_HANDLE) {
			vkDestroyFramebuffer(vk->device, vk->util_retire_fbs[i], NULL);
			vk->util_retire_fbs[i] = VK_NULL_HANDLE;
		}
	}
	if (vk->util_retire_sbuf != VK_NULL_HANDLE) {
		vkDestroyBuffer(vk->device, vk->util_retire_sbuf, NULL);
		vk->util_retire_sbuf = VK_NULL_HANDLE;
	}
	if (vk->util_retire_smem != VK_NULL_HANDLE) {
		vkFreeMemory(vk->device, vk->util_retire_smem, NULL);
		vk->util_retire_smem = VK_NULL_HANDLE;
	}
}

static void
retire_view_deferred(struct fx_vk_ctx *vk, struct fx_retired_view *rv)
{
	if (vk->in_frame) {
		wl_list_append(&vk->retired_views[vk->active_slot], &rv->link);
	} else {
		wl_list_append(&vk->pending_retire, &rv->link);
	}
}

static void
pin_buffer_for_slot(struct fx_vk_ctx *vk, uint32_t slot,
		struct wlr_buffer *buf)
{
	if (!vk || !buf) {
		return;
	}
	if (vk->pinning_util) {
		pin_buffer_for_util(vk, buf);
		return;
	}
	if (!vk->in_frame) {
		return;
	}
	for (size_t i = 0; i < vk->pinned_count[slot]; i++) {
		if (vk->pinned_bufs[slot][i] == buf) {
			return;
		}
	}
	if (vk->pinned_count[slot] == vk->pinned_cap[slot]) {
		size_t new_cap = vk->pinned_cap[slot] ? vk->pinned_cap[slot] * 2 : 32;
		vk->pinned_bufs[slot] = xrealloc(vk->pinned_bufs[slot],
			new_cap * sizeof(vk->pinned_bufs[slot][0]));
		vk->pinned_cap[slot] = new_cap;
	}
	wlr_buffer_lock(buf);
	vk->pinned_bufs[slot][vk->pinned_count[slot]++] = buf;
}

static void
flush_retired_list(struct fx_vk_ctx *vk, struct wl_list *list)
{
	struct fx_retired_view *rv, *tmp;
	wl_list_for_each_safe(rv, tmp, list, link) {
		wl_list_remove(&rv->link);
		if (rv->view != VK_NULL_HANDLE) {
			vkDestroyImageView(vk->device, rv->view, NULL);
		}
		if (rv->image != VK_NULL_HANDLE) {
			vkDestroyImage(vk->device, rv->image, NULL);
		}
		if (rv->mem != VK_NULL_HANDLE) {
			vkFreeMemory(vk->device, rv->mem, NULL);
		}
		if (rv->tex) {
			wlr_texture_destroy(rv->tex);
		}
		free(rv);
	}
}

static void
flush_retired_views_slot(struct fx_vk_ctx *vk, uint32_t slot)
{
	flush_retired_list(vk, &vk->retired_views[slot]);
	for (size_t i = 0; i < vk->pinned_count[slot]; i++) {
		wlr_buffer_unlock(vk->pinned_bufs[slot][i]);
	}
	vk->pinned_count[slot] = 0;
}

static void
flush_all_retired_views(struct fx_vk_ctx *vk)
{
	flush_retired_list(vk, &vk->pending_retire);
	for (uint32_t i = 0; i < FX_FRAMES_IN_FLIGHT; i++) {
		flush_retired_views_slot(vk, i);
	}
}

static void
buf_cache_destroy(struct fx_buf_cache *cache, bool immediate)
{
	struct fx_vk_ctx *vk = cache->vk;
	wl_list_remove(&cache->link);
	wlr_addon_finish(&cache->addon);
	if (immediate) {
		if (cache->vk_view != VK_NULL_HANDLE) {
			vkDestroyImageView(vk->device, cache->vk_view, NULL);
		}
		if (cache->owned_tex) {
			wlr_texture_destroy(cache->owned_tex);
		}
	} else if (cache->vk_view != VK_NULL_HANDLE || cache->owned_tex) {
		struct fx_retired_view *rv = znew(*rv);
		rv->view = cache->vk_view;
		rv->tex = cache->owned_tex;
		retire_view_deferred(vk, rv);
	}
	free(cache);
}

static void
handle_buf_addon_destroy(struct wlr_addon *addon)
{
	struct fx_buf_cache *cache = wl_container_of(addon, cache, addon);
	buf_cache_destroy(cache, /*immediate*/ false);
}

static const struct wlr_addon_interface fx_buf_addon_impl = {
	.name = "xeon-fx-vk-buf",
	.destroy = handle_buf_addon_destroy,
};

static void
swap_cache_destroy(struct fx_swap_cache *sc, bool immediate)
{
	struct fx_vk_ctx *vk = sc->vk;
	wl_list_remove(&sc->link);
	wlr_addon_finish(&sc->addon);
	if (!immediate && vk->device != VK_NULL_HANDLE) {
		vkWaitForFences(vk->device, FX_FRAMES_IN_FLIGHT, vk->fences,
			VK_TRUE, UINT64_MAX);
	}
	if (sc->fb_clear != VK_NULL_HANDLE) {
		vkDestroyFramebuffer(vk->device, sc->fb_clear, NULL);
	}
	if (sc->fb_load != VK_NULL_HANDLE) {
		vkDestroyFramebuffer(vk->device, sc->fb_load, NULL);
	}
	if (sc->view != VK_NULL_HANDLE) {
		vkDestroyImageView(vk->device, sc->view, NULL);
	}
	if (sc->img != VK_NULL_HANDLE) {
		vkDestroyImage(vk->device, sc->img, NULL);
	}
	if (sc->mem != VK_NULL_HANDLE) {
		vkFreeMemory(vk->device, sc->mem, NULL);
	}
	free(sc);
}

static void
handle_swap_addon_destroy(struct wlr_addon *addon)
{
	struct fx_swap_cache *sc = wl_container_of(addon, sc, addon);
	swap_cache_destroy(sc, /*immediate*/ false);
}

static const struct wlr_addon_interface fx_swap_addon_impl = {
	.name = "xeon-fx-vk-swap",
	.destroy = handle_swap_addon_destroy,
};

static VkShaderModule
create_shader_module(VkDevice device, const uint32_t *code, size_t size)
{
	VkShaderModuleCreateInfo ci = {
		.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = size,
		.pCode = code,
	};
	VkShaderModule mod = VK_NULL_HANDLE;
	if (vkCreateShaderModule(device, &ci, NULL, &mod) != VK_SUCCESS) {
		return VK_NULL_HANDLE;
	}
	return mod;
}

static VkRenderPass
create_render_pass(VkDevice device, VkFormat format, VkAttachmentLoadOp load_op,
		VkImageLayout initial_layout, VkImageLayout final_layout)
{
	VkAttachmentDescription att = {
		.format = format,
		.samples = VK_SAMPLE_COUNT_1_BIT,
		.loadOp = load_op,
		.storeOp = VK_ATTACHMENT_STORE_OP_STORE,
		.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
		.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
		.initialLayout = initial_layout,
		.finalLayout = final_layout,
	};
	VkAttachmentReference color_ref = {
		.attachment = 0,
		.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	};
	VkSubpassDescription subpass = {
		.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
		.colorAttachmentCount = 1,
		.pColorAttachments = &color_ref,
	};
	VkSubpassDependency deps[2] = {
		{
			.srcSubpass = VK_SUBPASS_EXTERNAL,
			.dstSubpass = 0,
			.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
				| VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
				| VK_PIPELINE_STAGE_TRANSFER_BIT,
			.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
				| VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
				| VK_ACCESS_TRANSFER_WRITE_BIT,
			.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
				| VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
				| VK_ACCESS_SHADER_READ_BIT,
		},
		{
			.srcSubpass = 0,
			.dstSubpass = VK_SUBPASS_EXTERNAL,
			.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
				| VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
				| VK_PIPELINE_STAGE_TRANSFER_BIT,
			.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			.dstAccessMask = VK_ACCESS_SHADER_READ_BIT
				| VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
				| VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
				| VK_ACCESS_TRANSFER_READ_BIT,
		},
	};
	VkRenderPassCreateInfo ci = {
		.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
		.attachmentCount = 1,
		.pAttachments = &att,
		.subpassCount = 1,
		.pSubpasses = &subpass,
		.dependencyCount = 2,
		.pDependencies = deps,
	};
	VkRenderPass rp = VK_NULL_HANDLE;
	if (vkCreateRenderPass(device, &ci, NULL, &rp) != VK_SUCCESS) {
		return VK_NULL_HANDLE;
	}
	return rp;
}

static VkPipeline
create_quad_pipeline(struct fx_vk_ctx *vk, VkShaderModule vert_mod,
		const uint32_t *frag_code, size_t frag_size, bool blend_premul)
{
	VkShaderModule frag_mod = create_shader_module(vk->device,
		frag_code, frag_size);
	if (frag_mod == VK_NULL_HANDLE) {
		return VK_NULL_HANDLE;
	}

	VkPipelineShaderStageCreateInfo stages[2] = {
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			.stage = VK_SHADER_STAGE_VERTEX_BIT,
			.module = vert_mod,
			.pName = "main",
		},
		{
			.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			.stage = VK_SHADER_STAGE_FRAGMENT_BIT,
			.module = frag_mod,
			.pName = "main",
		},
	};

	VkPipelineVertexInputStateCreateInfo vi = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
	};
	VkPipelineInputAssemblyStateCreateInfo ia = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
		.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
	};
	VkPipelineViewportStateCreateInfo vp = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
		.viewportCount = 1,
		.scissorCount = 1,
	};
	VkPipelineRasterizationStateCreateInfo rs = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
		.polygonMode = VK_POLYGON_MODE_FILL,
		.cullMode = VK_CULL_MODE_NONE,
		.frontFace = VK_FRONT_FACE_CLOCKWISE,
		.lineWidth = 1.0f,
	};
	VkPipelineMultisampleStateCreateInfo ms = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
		.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
	};
	VkPipelineColorBlendAttachmentState cb_att = {
		.blendEnable = blend_premul ? VK_TRUE : VK_FALSE,
		.srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
		.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
		.colorBlendOp = VK_BLEND_OP_ADD,
		.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
		.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
		.alphaBlendOp = VK_BLEND_OP_ADD,
		.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
			| VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
	};
	VkPipelineColorBlendStateCreateInfo cb = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
		.attachmentCount = 1,
		.pAttachments = &cb_att,
	};
	VkDynamicState dyn_states[2] = {
		VK_DYNAMIC_STATE_VIEWPORT,
		VK_DYNAMIC_STATE_SCISSOR,
	};
	VkPipelineDynamicStateCreateInfo dyn = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
		.dynamicStateCount = 2,
		.pDynamicStates = dyn_states,
	};

	VkGraphicsPipelineCreateInfo pci = {
		.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
		.stageCount = 2,
		.pStages = stages,
		.pVertexInputState = &vi,
		.pInputAssemblyState = &ia,
		.pViewportState = &vp,
		.pRasterizationState = &rs,
		.pMultisampleState = &ms,
		.pColorBlendState = &cb,
		.pDynamicState = &dyn,
		.layout = vk->pipe_layout,
		.renderPass = vk->rp_scene_load,
		.subpass = 0,
	};

	VkPipeline pipe = VK_NULL_HANDLE;
	VkResult res = vkCreateGraphicsPipelines(vk->device, VK_NULL_HANDLE,
		1, &pci, NULL, &pipe);
	vkDestroyShaderModule(vk->device, frag_mod, NULL);
	if (res != VK_SUCCESS) {
		return VK_NULL_HANDLE;
	}
	return pipe;
}

static void
cmd_barrier_image(VkCommandBuffer cmd, VkImage img,
		VkImageLayout old_layout, VkImageLayout new_layout,
		VkAccessFlags src_access, VkAccessFlags dst_access,
		VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage)
{
	VkImageMemoryBarrier bar = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
		.srcAccessMask = src_access,
		.dstAccessMask = dst_access,
		.oldLayout = old_layout,
		.newLayout = new_layout,
		.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
		.image = img,
		.subresourceRange = {
			.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
			.baseMipLevel = 0,
			.levelCount = 1,
			.baseArrayLayer = 0,
			.layerCount = 1,
		},
	};
	vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0,
		0, NULL, 0, NULL, 1, &bar);
}

static bool
create_image_target(struct fx_vk_ctx *vk, struct fx_vk_image_target *t,
		int w, int h, VkImageUsageFlags usage, bool need_fbs)
{
	memset(t, 0, sizeof(*t));
	t->width = w > 0 ? w : 1;
	t->height = h > 0 ? h : 1;

	VkImageCreateInfo ici = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		.imageType = VK_IMAGE_TYPE_2D,
		.format = FX_SCENE_FORMAT,
		.extent = { (uint32_t)t->width, (uint32_t)t->height, 1 },
		.mipLevels = 1,
		.arrayLayers = 1,
		.samples = VK_SAMPLE_COUNT_1_BIT,
		.tiling = VK_IMAGE_TILING_OPTIMAL,
		.usage = usage,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	if (vkCreateImage(vk->device, &ici, NULL, &t->image) != VK_SUCCESS) {
		return false;
	}

	VkMemoryRequirements req = {0};
	vkGetImageMemoryRequirements(vk->device, t->image, &req);
	uint32_t mt = find_mem_type(vk, req.memoryTypeBits,
		VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (mt == UINT32_MAX) {
		mt = find_mem_type(vk, req.memoryTypeBits, 0);
	}
	if (mt == UINT32_MAX) {
		vkDestroyImage(vk->device, t->image, NULL);
		t->image = VK_NULL_HANDLE;
		return false;
	}

	VkMemoryAllocateInfo mai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = req.size,
		.memoryTypeIndex = mt,
	};
	if (vkAllocateMemory(vk->device, &mai, NULL, &t->memory) != VK_SUCCESS) {
		vkDestroyImage(vk->device, t->image, NULL);
		t->image = VK_NULL_HANDLE;
		return false;
	}
	if (vkBindImageMemory(vk->device, t->image, t->memory, 0) != VK_SUCCESS) {
		vkFreeMemory(vk->device, t->memory, NULL);
		vkDestroyImage(vk->device, t->image, NULL);
		memset(t, 0, sizeof(*t));
		return false;
	}

	VkImageViewCreateInfo ivci = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
		.image = t->image,
		.viewType = VK_IMAGE_VIEW_TYPE_2D,
		.format = FX_SCENE_FORMAT,
		.subresourceRange = {
			.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
			.levelCount = 1,
			.layerCount = 1,
		},
	};
	if (vkCreateImageView(vk->device, &ivci, NULL, &t->view) != VK_SUCCESS) {
		vkFreeMemory(vk->device, t->memory, NULL);
		vkDestroyImage(vk->device, t->image, NULL);
		memset(t, 0, sizeof(*t));
		return false;
	}

	if (need_fbs) {
		VkFramebufferCreateInfo fbci = {
			.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
			.renderPass = vk->rp_scene_load,
			.attachmentCount = 1,
			.pAttachments = &t->view,
			.width = (uint32_t)t->width,
			.height = (uint32_t)t->height,
			.layers = 1,
		};
		if (vkCreateFramebuffer(vk->device, &fbci, NULL, &t->fb_load) != VK_SUCCESS) {
			return false;
		}
		fbci.renderPass = vk->rp_scene_clear;
		if (vkCreateFramebuffer(vk->device, &fbci, NULL, &t->fb_clear) != VK_SUCCESS) {
			return false;
		}
	}
	return true;
}

static void
destroy_image_target(struct fx_vk_ctx *vk, struct fx_vk_image_target *t)
{
	if (t->fb_clear != VK_NULL_HANDLE) {
		vkDestroyFramebuffer(vk->device, t->fb_clear, NULL);
	}
	if (t->fb_load != VK_NULL_HANDLE) {
		vkDestroyFramebuffer(vk->device, t->fb_load, NULL);
	}
	if (t->view != VK_NULL_HANDLE) {
		vkDestroyImageView(vk->device, t->view, NULL);
	}
	if (t->image != VK_NULL_HANDLE) {
		vkDestroyImage(vk->device, t->image, NULL);
	}
	if (t->memory != VK_NULL_HANDLE) {
		vkFreeMemory(vk->device, t->memory, NULL);
	}
	memset(t, 0, sizeof(*t));
}

static VkFormat
drm_format_to_vk(uint32_t drm_fmt)
{
	switch (drm_fmt) {
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XRGB8888:
		return VK_FORMAT_B8G8R8A8_UNORM;
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_XBGR8888:
		return VK_FORMAT_R8G8B8A8_UNORM;
	default:
		return VK_FORMAT_UNDEFINED;
	}
}

static void
destroy_export_slot(struct fx_vk_ctx *vk, struct fx_vk_export_slot *s)
{
	if (s->fb_clear != VK_NULL_HANDLE) {
		vkDestroyFramebuffer(vk->device, s->fb_clear, NULL);
	}
	if (s->fb_load != VK_NULL_HANDLE) {
		vkDestroyFramebuffer(vk->device, s->fb_load, NULL);
	}
	if (s->view != VK_NULL_HANDLE) {
		vkDestroyImageView(vk->device, s->view, NULL);
	}
	if (s->tex) {
		wlr_texture_destroy(s->tex);
	}
	if (s->img != VK_NULL_HANDLE) {
		vkDestroyImage(vk->device, s->img, NULL);
	}
	if (s->mem != VK_NULL_HANDLE) {
		vkFreeMemory(vk->device, s->mem, NULL);
	}
	if (s->buf) {
		wlr_buffer_drop(s->buf);
	}
	memset(s, 0, sizeof(*s));
}

static bool
try_import_dmabuf_slot(struct fx_vk_ctx *vk, struct wlr_buffer *buf,
		int w, int h, bool want_direct, struct fx_vk_export_slot *out,
		uint64_t *out_mod)
{
	struct wlr_dmabuf_attributes dmabuf = {0};
	if (!wlr_buffer_get_dmabuf(buf, &dmabuf) || dmabuf.n_planes < 1
			|| dmabuf.n_planes > 4) {
		return false;
	}

	VkFormat vk_fmt = drm_format_to_vk(dmabuf.format);
	if (vk_fmt == VK_FORMAT_UNDEFINED) {
		return false;
	}
	if (want_direct && vk_fmt != FX_SCENE_FORMAT) {
		return false;
	}

	VkSubresourceLayout plane_layouts[4] = {0};
	for (int i = 0; i < dmabuf.n_planes; i++) {
		plane_layouts[i].offset = dmabuf.offset[i];
		plane_layouts[i].rowPitch = dmabuf.stride[i];
	}

	VkImageDrmFormatModifierExplicitCreateInfoEXT mod_ci = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
		.drmFormatModifier = dmabuf.modifier,
		.drmFormatModifierPlaneCount = (uint32_t)dmabuf.n_planes,
		.pPlaneLayouts = plane_layouts,
	};
	VkExternalMemoryImageCreateInfo ext_ci = {
		.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
		.pNext = (dmabuf.modifier != DRM_FORMAT_MOD_INVALID) ? &mod_ci : NULL,
		.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
	};
	VkImageUsageFlags usage = want_direct
		? (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)
		: (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);

	VkImageCreateInfo ici = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		.pNext = &ext_ci,
		.imageType = VK_IMAGE_TYPE_2D,
		.format = vk_fmt,
		.extent = { (uint32_t)w, (uint32_t)h, 1 },
		.mipLevels = 1,
		.arrayLayers = 1,
		.samples = VK_SAMPLE_COUNT_1_BIT,
		.tiling = (dmabuf.modifier != DRM_FORMAT_MOD_INVALID)
			? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT
			: VK_IMAGE_TILING_OPTIMAL,
		.usage = usage,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};

	VkImage img = VK_NULL_HANDLE;
	if (vkCreateImage(vk->device, &ici, NULL, &img) != VK_SUCCESS) {
		return false;
	}

	VkMemoryRequirements req = {0};
	vkGetImageMemoryRequirements(vk->device, img, &req);

	PFN_vkGetMemoryFdPropertiesKHR get_fd_props =
		(PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(vk->device,
			"vkGetMemoryFdPropertiesKHR");
	uint32_t mem_bits = req.memoryTypeBits;
	if (get_fd_props) {
		VkMemoryFdPropertiesKHR fd_props = {
			.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,
		};
		if (get_fd_props(vk->device,
				VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
				dmabuf.fd[0], &fd_props) == VK_SUCCESS) {
			mem_bits &= fd_props.memoryTypeBits;
		}
	}
	uint32_t mt = find_mem_type(vk, mem_bits, 0);
	if (mt == UINT32_MAX) {
		vkDestroyImage(vk->device, img, NULL);
		return false;
	}

	int dup_fd = fcntl(dmabuf.fd[0], F_DUPFD_CLOEXEC, 0);
	if (dup_fd < 0) {
		vkDestroyImage(vk->device, img, NULL);
		return false;
	}

	VkMemoryDedicatedAllocateInfo ded_ai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
		.image = img,
	};
	VkImportMemoryFdInfoKHR imp_fd = {
		.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
		.pNext = &ded_ai,
		.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
		.fd = dup_fd,
	};
	VkMemoryAllocateInfo mai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.pNext = &imp_fd,
		.allocationSize = req.size,
		.memoryTypeIndex = mt,
	};
	VkDeviceMemory mem = VK_NULL_HANDLE;
	if (vkAllocateMemory(vk->device, &mai, NULL, &mem) != VK_SUCCESS) {
		close(dup_fd);
		vkDestroyImage(vk->device, img, NULL);
		return false;
	}
	if (vkBindImageMemory(vk->device, img, mem, 0) != VK_SUCCESS) {
		vkFreeMemory(vk->device, mem, NULL);
		vkDestroyImage(vk->device, img, NULL);
		return false;
	}

	VkImageView iv = VK_NULL_HANDLE;
	VkFramebuffer fb_load = VK_NULL_HANDLE;
	VkFramebuffer fb_clear = VK_NULL_HANDLE;
	if (want_direct) {
		VkImageViewCreateInfo ivci = {
			.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
			.image = img,
			.viewType = VK_IMAGE_VIEW_TYPE_2D,
			.format = vk_fmt,
			.subresourceRange = {
				.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
				.levelCount = 1,
				.layerCount = 1,
			},
		};
		if (vkCreateImageView(vk->device, &ivci, NULL, &iv) != VK_SUCCESS) {
			vkFreeMemory(vk->device, mem, NULL);
			vkDestroyImage(vk->device, img, NULL);
			return false;
		}
		VkFramebufferCreateInfo fbci = {
			.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
			.renderPass = vk->rp_scene_load,
			.attachmentCount = 1,
			.pAttachments = &iv,
			.width = (uint32_t)w,
			.height = (uint32_t)h,
			.layers = 1,
		};
		if (vkCreateFramebuffer(vk->device, &fbci, NULL, &fb_load) != VK_SUCCESS) {
			vkDestroyImageView(vk->device, iv, NULL);
			vkFreeMemory(vk->device, mem, NULL);
			vkDestroyImage(vk->device, img, NULL);
			return false;
		}
		fbci.renderPass = vk->rp_scene_clear;
		if (vkCreateFramebuffer(vk->device, &fbci, NULL, &fb_clear) != VK_SUCCESS) {
			vkDestroyFramebuffer(vk->device, fb_load, NULL);
			vkDestroyImageView(vk->device, iv, NULL);
			vkFreeMemory(vk->device, mem, NULL);
			vkDestroyImage(vk->device, img, NULL);
			return false;
		}
	}

	struct wlr_texture *tex = wlr_texture_from_buffer(vk->renderer, buf);
	if (!tex) {
		if (fb_clear) {
			vkDestroyFramebuffer(vk->device, fb_clear, NULL);
		}
		if (fb_load) {
			vkDestroyFramebuffer(vk->device, fb_load, NULL);
		}
		if (iv) {
			vkDestroyImageView(vk->device, iv, NULL);
		}
		vkFreeMemory(vk->device, mem, NULL);
		vkDestroyImage(vk->device, img, NULL);
		return false;
	}

	out->buf = buf;
	out->tex = tex;
	out->img = img;
	out->mem = mem;
	out->view = iv;
	out->fb_load = fb_load;
	out->fb_clear = fb_clear;
	if (out_mod) {
		*out_mod = dmabuf.modifier;
	}
	return true;
}

static bool
init_output_dmabuf_slot(struct fx_vk_ctx *vk, int w, int h,
		bool want_direct, struct fx_vk_export_slot *out, uint64_t *out_mod)
{
	/*
	 * Prefer B8G8R8A8 (ARGB8888/XRGB8888) and native tiled/UBWC modifiers first
	 * so Adreno/Turnip can render directly into the export buffer with zero copy
	 * and full UBWC bandwidth compression.
	 */
	uint32_t candidates[] = { DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888,
		DRM_FORMAT_ABGR8888, DRM_FORMAT_XBGR8888 };
	const struct wlr_drm_format_set *fmts =
		wlr_renderer_get_texture_formats(vk->renderer, WLR_BUFFER_CAP_DMABUF);

	for (size_t i = 0; i < ARRAY_SIZE(candidates); i++) {
		const struct wlr_drm_format *rf = fmts
			? wlr_drm_format_set_get(fmts, candidates[i]) : NULL;
		if (!rf) {
			continue;
		}
		/* 1. Try optimal/UBWC tiled modifier list first */
		struct wlr_buffer *buf = wlr_allocator_create_buffer(
			vk->allocator, w, h, rf);
		if (buf) {
			if (try_import_dmabuf_slot(vk, buf, w, h, want_direct,
					out, out_mod)) {
				return true;
			}
			wlr_buffer_drop(buf);
		}
		/* 2. Fall back to explicit LINEAR modifier */
		bool has_linear = false;
		for (size_t m = 0; m < rf->len; m++) {
			if (rf->modifiers[m] == DRM_FORMAT_MOD_LINEAR) {
				has_linear = true;
				break;
			}
		}
		if (has_linear) {
			uint64_t lin = DRM_FORMAT_MOD_LINEAR;
			struct wlr_drm_format linear_fmt = {
				.format = candidates[i],
				.len = 1,
				.capacity = 1,
				.modifiers = &lin,
			};
			buf = wlr_allocator_create_buffer(vk->allocator, w, h, &linear_fmt);
			if (buf) {
				if (try_import_dmabuf_slot(vk, buf, w, h, want_direct,
						out, out_mod)) {
					return true;
				}
				wlr_buffer_drop(buf);
			}
		}
	}
	return false;
}

static bool
init_output_dmabuf_export(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		int w, int h)
{
	uint64_t mod = DRM_FORMAT_MOD_INVALID;

	/* Try direct-render triple-buffered DMA-BUF first (zero full-screen copy!) */
	bool all_direct = true;
	for (int s = 0; s < FX_FRAMES_IN_FLIGHT; s++) {
		if (!init_output_dmabuf_slot(vk, w, h, true, &vo->exports[s], &mod)) {
			all_direct = false;
			break;
		}
	}
	if (all_direct) {
		vo->export_is_dmabuf = true;
		vo->export_direct = true;
		wlr_log(WLR_INFO,
			"fx_vk: output %dx%d using direct-render triple DMA-BUF (mod=0x%llx)",
			w, h, (unsigned long long)mod);
		return true;
	}
	for (int s = 0; s < FX_FRAMES_IN_FLIGHT; s++) {
		destroy_export_slot(vk, &vo->exports[s]);
	}

	/* Fall back to blit-export triple-buffered DMA-BUF */
	bool all_blit = true;
	for (int s = 0; s < FX_FRAMES_IN_FLIGHT; s++) {
		if (!init_output_dmabuf_slot(vk, w, h, false, &vo->exports[s], &mod)) {
			all_blit = false;
			break;
		}
	}
	if (all_blit) {
		vo->export_is_dmabuf = true;
		vo->export_direct = false;
		wlr_log(WLR_INFO,
			"fx_vk: output %dx%d using blit triple DMA-BUF (mod=0x%llx)",
			w, h, (unsigned long long)mod);
		return true;
	}
	for (int s = 0; s < FX_FRAMES_IN_FLIGHT; s++) {
		destroy_export_slot(vk, &vo->exports[s]);
	}
	return false;
}

static bool
init_output_staging_fallback(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		int w, int h)
{
	size_t sz = (size_t)w * (size_t)h * 4;
	VkBufferCreateInfo bci = {
		.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.size = sz,
		.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	if (vkCreateBuffer(vk->device, &bci, NULL, &vo->staging_buf) != VK_SUCCESS) {
		return false;
	}
	VkMemoryRequirements req = {0};
	vkGetBufferMemoryRequirements(vk->device, vo->staging_buf, &req);
	uint32_t mt = find_mem_type(vk, req.memoryTypeBits,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	if (mt == UINT32_MAX) {
		vkDestroyBuffer(vk->device, vo->staging_buf, NULL);
		vo->staging_buf = VK_NULL_HANDLE;
		return false;
	}
	VkMemoryAllocateInfo mai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = req.size,
		.memoryTypeIndex = mt,
	};
	if (vkAllocateMemory(vk->device, &mai, NULL, &vo->staging_mem) != VK_SUCCESS) {
		vkDestroyBuffer(vk->device, vo->staging_buf, NULL);
		vo->staging_buf = VK_NULL_HANDLE;
		return false;
	}
	vkBindBufferMemory(vk->device, vo->staging_buf, vo->staging_mem, 0);
	if (vkMapMemory(vk->device, vo->staging_mem, 0, sz, 0, &vo->staging_map) != VK_SUCCESS) {
		vkFreeMemory(vk->device, vo->staging_mem, NULL);
		vkDestroyBuffer(vk->device, vo->staging_buf, NULL);
		vo->staging_buf = VK_NULL_HANDLE;
		vo->staging_mem = VK_NULL_HANDLE;
		return false;
	}
	vo->staging_size = sz;
	vo->export_is_dmabuf = false;
	wlr_log(WLR_INFO, "fx_vk: output %dx%d using staging upload fallback", w, h);
	return true;
}

static void
destroy_output_targets(struct fx_vk_ctx *vk, struct fx_vk_output *vo)
{
	vkDeviceWaitIdle(vk->device);

	destroy_image_target(vk, &vo->scene);
	destroy_image_target(vk, &vo->blur_raw);
	for (int i = 0; i < FX_BLUR_LEVELS; i++) {
		destroy_image_target(vk, &vo->blur[i]);
	}
	for (int s = 0; s < FX_FRAMES_IN_FLIGHT; s++) {
		destroy_export_slot(vk, &vo->exports[s]);
	}
	vo->export_is_dmabuf = false;
	vo->export_direct = false;

	if (vo->staging_map) {
		vkUnmapMemory(vk->device, vo->staging_mem);
		vo->staging_map = NULL;
	}
	if (vo->staging_buf != VK_NULL_HANDLE) {
		vkDestroyBuffer(vk->device, vo->staging_buf, NULL);
		vo->staging_buf = VK_NULL_HANDLE;
	}
	if (vo->staging_mem != VK_NULL_HANDLE) {
		vkFreeMemory(vk->device, vo->staging_mem, NULL);
		vo->staging_mem = VK_NULL_HANDLE;
	}
	vo->width = 0;
	vo->height = 0;
	vo->has_valid_blur = false;
}

static struct fx_swap_cache *
acquire_swap_cache(struct fx_vk_ctx *vk, struct wlr_buffer *buf)
{
	if (!vk || !buf) {
		return NULL;
	}
	struct wlr_addon *addon = wlr_addon_find(&buf->addons, vk,
		&fx_swap_addon_impl);
	if (addon) {
		return wl_container_of(addon, (struct fx_swap_cache *)NULL, addon);
	}

	struct wlr_dmabuf_attributes dmabuf = {0};
	if (!wlr_buffer_get_dmabuf(buf, &dmabuf) || dmabuf.n_planes < 1
			|| dmabuf.n_planes > 4) {
		return NULL;
	}
	VkFormat vk_fmt = drm_format_to_vk(dmabuf.format);
	if (vk_fmt != FX_SCENE_FORMAT) {
		return NULL;
	}

	VkSubresourceLayout plane_layouts[4] = {0};
	for (int i = 0; i < dmabuf.n_planes; i++) {
		plane_layouts[i].offset = dmabuf.offset[i];
		plane_layouts[i].rowPitch = dmabuf.stride[i];
	}
	VkImageDrmFormatModifierExplicitCreateInfoEXT mod_ci = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
		.drmFormatModifier = dmabuf.modifier,
		.drmFormatModifierPlaneCount = (uint32_t)dmabuf.n_planes,
		.pPlaneLayouts = plane_layouts,
	};
	VkExternalMemoryImageCreateInfo ext_ci = {
		.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
		.pNext = (dmabuf.modifier != DRM_FORMAT_MOD_INVALID) ? &mod_ci : NULL,
		.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
	};
	VkImageCreateInfo ici = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		.pNext = &ext_ci,
		.imageType = VK_IMAGE_TYPE_2D,
		.format = vk_fmt,
		.extent = { (uint32_t)buf->width, (uint32_t)buf->height, 1 },
		.mipLevels = 1,
		.arrayLayers = 1,
		.samples = VK_SAMPLE_COUNT_1_BIT,
		.tiling = (dmabuf.modifier != DRM_FORMAT_MOD_INVALID)
			? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT
			: VK_IMAGE_TILING_OPTIMAL,
		.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};

	VkImage img = VK_NULL_HANDLE;
	if (vkCreateImage(vk->device, &ici, NULL, &img) != VK_SUCCESS) {
		return NULL;
	}

	VkMemoryRequirements req = {0};
	vkGetImageMemoryRequirements(vk->device, img, &req);
	PFN_vkGetMemoryFdPropertiesKHR get_fd_props =
		(PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(vk->device,
			"vkGetMemoryFdPropertiesKHR");
	uint32_t mem_bits = req.memoryTypeBits;
	if (get_fd_props) {
		VkMemoryFdPropertiesKHR fd_props = {
			.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,
		};
		if (get_fd_props(vk->device,
				VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
				dmabuf.fd[0], &fd_props) == VK_SUCCESS) {
			mem_bits &= fd_props.memoryTypeBits;
		}
	}
	uint32_t mt = find_mem_type(vk, mem_bits, 0);
	if (mt == UINT32_MAX) {
		vkDestroyImage(vk->device, img, NULL);
		return NULL;
	}
	int dup_fd = fcntl(dmabuf.fd[0], F_DUPFD_CLOEXEC, 0);
	if (dup_fd < 0) {
		vkDestroyImage(vk->device, img, NULL);
		return NULL;
	}
	VkMemoryDedicatedAllocateInfo ded_ai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
		.image = img,
	};
	VkImportMemoryFdInfoKHR imp_fd = {
		.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
		.pNext = &ded_ai,
		.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
		.fd = dup_fd,
	};
	VkMemoryAllocateInfo mai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.pNext = &imp_fd,
		.allocationSize = req.size,
		.memoryTypeIndex = mt,
	};
	VkDeviceMemory mem = VK_NULL_HANDLE;
	if (vkAllocateMemory(vk->device, &mai, NULL, &mem) != VK_SUCCESS) {
		close(dup_fd);
		vkDestroyImage(vk->device, img, NULL);
		return NULL;
	}
	if (vkBindImageMemory(vk->device, img, mem, 0) != VK_SUCCESS) {
		vkFreeMemory(vk->device, mem, NULL);
		vkDestroyImage(vk->device, img, NULL);
		return NULL;
	}

	VkImageView iv = VK_NULL_HANDLE;
	VkImageViewCreateInfo ivci = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
		.image = img,
		.viewType = VK_IMAGE_VIEW_TYPE_2D,
		.format = vk_fmt,
		.subresourceRange = {
			.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
			.levelCount = 1,
			.layerCount = 1,
		},
	};
	if (vkCreateImageView(vk->device, &ivci, NULL, &iv) != VK_SUCCESS) {
		vkFreeMemory(vk->device, mem, NULL);
		vkDestroyImage(vk->device, img, NULL);
		return NULL;
	}

	VkFramebuffer fb_load = VK_NULL_HANDLE;
	VkFramebuffer fb_clear = VK_NULL_HANDLE;
	VkFramebufferCreateInfo fbci = {
		.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
		.renderPass = vk->rp_scene_load,
		.attachmentCount = 1,
		.pAttachments = &iv,
		.width = (uint32_t)buf->width,
		.height = (uint32_t)buf->height,
		.layers = 1,
	};
	if (vkCreateFramebuffer(vk->device, &fbci, NULL, &fb_load) != VK_SUCCESS) {
		vkDestroyImageView(vk->device, iv, NULL);
		vkFreeMemory(vk->device, mem, NULL);
		vkDestroyImage(vk->device, img, NULL);
		return NULL;
	}
	fbci.renderPass = vk->rp_scene_clear;
	if (vkCreateFramebuffer(vk->device, &fbci, NULL, &fb_clear) != VK_SUCCESS) {
		vkDestroyFramebuffer(vk->device, fb_load, NULL);
		vkDestroyImageView(vk->device, iv, NULL);
		vkFreeMemory(vk->device, mem, NULL);
		vkDestroyImage(vk->device, img, NULL);
		return NULL;
	}

	struct fx_swap_cache *sc = znew(*sc);
	sc->vk = vk;
	sc->img = img;
	sc->mem = mem;
	sc->view = iv;
	sc->fb_load = fb_load;
	sc->fb_clear = fb_clear;
	sc->width = buf->width;
	sc->height = buf->height;
	sc->modifier = dmabuf.modifier;
	wlr_addon_init(&sc->addon, &buf->addons, vk, &fx_swap_addon_impl);
	wl_list_append(&vk->swap_caches, &sc->link);
	return sc;
}

static bool
ensure_blur_targets(struct fx_vk_ctx *vk, struct fx_vk_output *vo, int w, int h)
{
	if (vo->width == w && vo->height == h && vo->blur_raw.image != VK_NULL_HANDLE) {
		return true;
	}
	vkDeviceWaitIdle(vk->device);
	destroy_image_target(vk, &vo->blur_raw);
	for (int i = 0; i < FX_BLUR_LEVELS; i++) {
		destroy_image_target(vk, &vo->blur[i]);
	}

	vo->has_valid_blur = false;
	int bw = w > 4 ? w / 4 : 1;
	int bh = h > 4 ? h / 4 : 1;
	if (!create_image_target(vk, &vo->blur_raw, bw, bh,
			VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
			true)) {
		return false;
	}
	/* Start Kawase blur pyramid at 1/8-res for 4x faster creamy bokeh */
	bw = bw > 2 ? bw / 2 : 1;
	bh = bh > 2 ? bh / 2 : 1;
	for (int i = 0; i < FX_BLUR_LEVELS; i++) {
		if (i > 0) {
			bw = bw > 2 ? bw / 2 : 1;
			bh = bh > 2 ? bh / 2 : 1;
		}
		if (!create_image_target(vk, &vo->blur[i], bw, bh,
				VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
				true)) {
			return false;
		}
	}
	vo->width = w;
	vo->height = h;
	return true;
}

static bool
ensure_output_targets(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		int w, int h)
{
	if (vo->width == w && vo->height == h
			&& (vo->export_direct || vo->scene.image != VK_NULL_HANDLE)) {
		return true;
	}
	destroy_output_targets(vk, vo);

	if (!init_output_dmabuf_export(vk, vo, w, h)) {
		if (!init_output_staging_fallback(vk, vo, w, h)) {
			goto err;
		}
	}

	if (!vo->export_direct) {
		if (!create_image_target(vk, &vo->scene, w, h,
				VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
					| VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
				true)) {
			goto err;
		}
	}

	if (!ensure_blur_targets(vk, vo, w, h)) {
		goto err;
	}
	return true;

err:
	destroy_output_targets(vk, vo);
	return false;
}

static struct fx_vk_output *
get_or_create_output(struct fx_vk_ctx *vk, struct output *output)
{
	struct fx_vk_output *vo;
	wl_list_for_each(vo, &vk->outputs, link) {
		if (vo->output == output) {
			return vo;
		}
	}
	vo = znew(*vo);
	vo->output = output;
	wl_list_append(&vk->outputs, &vo->link);
	return vo;
}

static bool
create_dummy_texture(struct fx_vk_ctx *vk)
{
	VkImageCreateInfo ici = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
		.imageType = VK_IMAGE_TYPE_2D,
		.format = FX_SCENE_FORMAT,
		.extent = { 1, 1, 1 },
		.mipLevels = 1,
		.arrayLayers = 1,
		.samples = VK_SAMPLE_COUNT_1_BIT,
		.tiling = VK_IMAGE_TILING_OPTIMAL,
		.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
		.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
	};
	if (vkCreateImage(vk->device, &ici, NULL, &vk->dummy_img) != VK_SUCCESS) {
		return false;
	}
	VkMemoryRequirements req = {0};
	vkGetImageMemoryRequirements(vk->device, vk->dummy_img, &req);
	uint32_t mt = find_mem_type(vk, req.memoryTypeBits,
		VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (mt == UINT32_MAX) {
		mt = find_mem_type(vk, req.memoryTypeBits, 0);
	}
	VkMemoryAllocateInfo mai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = req.size,
		.memoryTypeIndex = mt,
	};
	if (vkAllocateMemory(vk->device, &mai, NULL, &vk->dummy_mem) != VK_SUCCESS) {
		return false;
	}
	vkBindImageMemory(vk->device, vk->dummy_img, vk->dummy_mem, 0);

	VkImageViewCreateInfo ivci = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
		.image = vk->dummy_img,
		.viewType = VK_IMAGE_VIEW_TYPE_2D,
		.format = FX_SCENE_FORMAT,
		.subresourceRange = {
			.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
			.levelCount = 1,
			.layerCount = 1,
		},
	};
	if (vkCreateImageView(vk->device, &ivci, NULL, &vk->dummy_view) != VK_SUCCESS) {
		return false;
	}

	/* Clear dummy image to opaque white and transition to SHADER_READ_ONLY_OPTIMAL */
	VkCommandBufferBeginInfo bi = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vkResetCommandBuffer(vk->cmd_util, 0);
	vkBeginCommandBuffer(vk->cmd_util, &bi);
	cmd_barrier_image(vk->cmd_util, vk->dummy_img,
		VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		0, VK_ACCESS_TRANSFER_WRITE_BIT,
		VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	VkClearColorValue white = { .float32 = { 1.0f, 1.0f, 1.0f, 1.0f } };
	VkImageSubresourceRange range = {
		.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
		.levelCount = 1,
		.layerCount = 1,
	};
	vkCmdClearColorImage(vk->cmd_util, vk->dummy_img,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &white, 1, &range);
	cmd_barrier_image(vk->cmd_util, vk->dummy_img,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	vkEndCommandBuffer(vk->cmd_util);

	vkResetFences(vk->device, 1, &vk->fence_util);
	VkSubmitInfo si = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.commandBufferCount = 1,
		.pCommandBuffers = &vk->cmd_util,
	};
	vkQueueSubmit(vk->queue, 1, &si, vk->fence_util);
	vkWaitForFences(vk->device, 1, &vk->fence_util, VK_TRUE, UINT64_MAX);
	return true;
}

struct fx_vk_ctx *
fx_vk_create(struct wlr_renderer *renderer, struct wlr_allocator *allocator)
{
	if (!renderer || !allocator || !wlr_renderer_is_vk(renderer)) {
		wlr_log(WLR_INFO,
			"fx_vk: renderer is not Vulkan; GPU FX pipeline disabled");
		return NULL;
	}

	struct fx_vk_ctx *vk = znew(*vk);
	vk->renderer = renderer;
	vk->allocator = allocator;
	wl_list_init(&vk->outputs);
	wl_list_init(&vk->buf_caches);
	wl_list_init(&vk->swap_caches);
	wl_list_init(&vk->pending_retire);
	for (uint32_t i = 0; i < FX_FRAMES_IN_FLIGHT; i++) {
		wl_list_init(&vk->retired_views[i]);
	}

	vk->instance = wlr_vk_renderer_get_instance(renderer);
	vk->phys_dev = wlr_vk_renderer_get_physical_device(renderer);
	vk->device = wlr_vk_renderer_get_device(renderer);
	vk->queue_family = wlr_vk_renderer_get_queue_family(renderer);
	vkGetDeviceQueue(vk->device, vk->queue_family, 0, &vk->queue);
	vkGetPhysicalDeviceMemoryProperties(vk->phys_dev, &vk->mem_props);
	vk->get_sem_fd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(
		vk->device, "vkGetSemaphoreFdKHR");

	VkCommandPoolCreateInfo cpci = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		.queueFamilyIndex = vk->queue_family,
	};
	if (vkCreateCommandPool(vk->device, &cpci, NULL, &vk->cmd_pool) != VK_SUCCESS) {
		goto err;
	}

	VkCommandBuffer all_cmds[FX_FRAMES_IN_FLIGHT + 1] = {0};
	VkCommandBufferAllocateInfo cbai = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = vk->cmd_pool,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = FX_FRAMES_IN_FLIGHT + 1,
	};
	if (vkAllocateCommandBuffers(vk->device, &cbai, all_cmds) != VK_SUCCESS) {
		goto err;
	}
	for (uint32_t i = 0; i < FX_FRAMES_IN_FLIGHT; i++) {
		vk->cmds[i] = all_cmds[i];
	}
	vk->cmd_util = all_cmds[FX_FRAMES_IN_FLIGHT];
	vk->cmd = vk->cmds[0];

	VkFenceCreateInfo fci = {
		.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
		.flags = VK_FENCE_CREATE_SIGNALED_BIT,
	};
	for (uint32_t i = 0; i < FX_FRAMES_IN_FLIGHT; i++) {
		if (vkCreateFence(vk->device, &fci, NULL, &vk->fences[i]) != VK_SUCCESS) {
			goto err;
		}
	}
	if (vkCreateFence(vk->device, &fci, NULL, &vk->fence_util) != VK_SUCCESS) {
		goto err;
	}

	if (vk->get_sem_fd) {
		VkExportSemaphoreCreateInfo esci = {
			.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
			.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
		};
		VkSemaphoreCreateInfo semci = {
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
			.pNext = &esci,
		};
		for (uint32_t i = 0; i < FX_FRAMES_IN_FLIGHT; i++) {
			if (vkCreateSemaphore(vk->device, &semci, NULL,
					&vk->sync_sems[i]) != VK_SUCCESS) {
				vk->get_sem_fd = NULL;
				break;
			}
		}
	}

	VkSamplerCreateInfo sci = {
		.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
		.magFilter = VK_FILTER_LINEAR,
		.minFilter = VK_FILTER_LINEAR,
		.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
		.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
		.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
		.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
		.maxLod = 1.0f,
	};
	if (vkCreateSampler(vk->device, &sci, NULL, &vk->sampler_linear) != VK_SUCCESS) {
		goto err;
	}
	sci.magFilter = VK_FILTER_NEAREST;
	sci.minFilter = VK_FILTER_NEAREST;
	sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	if (vkCreateSampler(vk->device, &sci, NULL, &vk->sampler_nearest) != VK_SUCCESS) {
		goto err;
	}

	VkDescriptorSetLayoutBinding bindings[3];
	for (uint32_t i = 0; i < 3; i++) {
		bindings[i] = (VkDescriptorSetLayoutBinding) {
			.binding = i,
			.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			.descriptorCount = 1,
			.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
		};
	}
	VkDescriptorSetLayoutCreateInfo dslci = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
		.bindingCount = 3,
		.pBindings = bindings,
	};
	if (vkCreateDescriptorSetLayout(vk->device, &dslci, NULL,
			&vk->desc_layout) != VK_SUCCESS) {
		goto err;
	}

	VkDescriptorPoolSize pool_sz = {
		.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		.descriptorCount = FX_MAX_DESC_SETS * 3,
	};
	VkDescriptorPoolCreateInfo dpci = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		.maxSets = FX_MAX_DESC_SETS,
		.poolSizeCount = 1,
		.pPoolSizes = &pool_sz,
	};
	for (uint32_t i = 0; i < FX_FRAMES_IN_FLIGHT; i++) {
		if (vkCreateDescriptorPool(vk->device, &dpci, NULL,
				&vk->desc_pools[i]) != VK_SUCCESS) {
			goto err;
		}
	}
	if (vkCreateDescriptorPool(vk->device, &dpci, NULL,
			&vk->desc_pool_util) != VK_SUCCESS) {
		goto err;
	}
	vk->desc_pool = vk->desc_pools[0];

	VkPushConstantRange pcr = {
		.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
		.offset = 0,
		.size = sizeof(struct fx_push_constants),
	};
	VkPipelineLayoutCreateInfo plci = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		.setLayoutCount = 1,
		.pSetLayouts = &vk->desc_layout,
		.pushConstantRangeCount = 1,
		.pPushConstantRanges = &pcr,
	};
	if (vkCreatePipelineLayout(vk->device, &plci, NULL,
			&vk->pipe_layout) != VK_SUCCESS) {
		goto err;
	}

	vk->rp_scene_clear = create_render_pass(vk->device, FX_SCENE_FORMAT,
		VK_ATTACHMENT_LOAD_OP_CLEAR, VK_IMAGE_LAYOUT_UNDEFINED,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	vk->rp_scene_load = create_render_pass(vk->device, FX_SCENE_FORMAT,
		VK_ATTACHMENT_LOAD_OP_LOAD, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	vk->rp_blur = create_render_pass(vk->device, FX_SCENE_FORMAT,
		VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	if (!vk->rp_scene_clear || !vk->rp_scene_load || !vk->rp_blur) {
		goto err;
	}

	VkShaderModule vert_mod = create_shader_module(vk->device,
		spv_quad_vert, sizeof(spv_quad_vert));
	if (vert_mod == VK_NULL_HANDLE) {
		goto err;
	}

	vk->pipe_blur_down = create_quad_pipeline(vk, vert_mod,
		spv_blur_down_frag, sizeof(spv_blur_down_frag), false);
	vk->pipe_blur_up = create_quad_pipeline(vk, vert_mod,
		spv_blur_up_frag, sizeof(spv_blur_up_frag), false);
	vk->pipe_surface = create_quad_pipeline(vk, vert_mod,
		spv_surface_rounded_frag, sizeof(spv_surface_rounded_frag), true);
	vk->pipe_surface_opaque = create_quad_pipeline(vk, vert_mod,
		spv_surface_rounded_frag, sizeof(spv_surface_rounded_frag), false);
	vk->pipe_liquid_glass = create_quad_pipeline(vk, vert_mod,
		spv_liquid_glass_frag, sizeof(spv_liquid_glass_frag), true);
	vk->pipe_shadow = create_quad_pipeline(vk, vert_mod,
		spv_shadow_frag, sizeof(spv_shadow_frag), true);

	vkDestroyShaderModule(vk->device, vert_mod, NULL);

	if (!vk->pipe_blur_down || !vk->pipe_blur_up || !vk->pipe_surface
			|| !vk->pipe_surface_opaque || !vk->pipe_liquid_glass
			|| !vk->pipe_shadow) {
		goto err;
	}

	if (!create_dummy_texture(vk)) {
		goto err;
	}

	/* Pre-allocate one persistent descriptor set for solid/border draws */
	VkDescriptorPoolSize solid_pool_sz = {
		.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		.descriptorCount = 3,
	};
	VkDescriptorPoolCreateInfo solid_dpci = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		.maxSets = 1,
		.poolSizeCount = 1,
		.pPoolSizes = &solid_pool_sz,
	};
	if (vkCreateDescriptorPool(vk->device, &solid_dpci, NULL,
			&vk->solid_desc_pool) != VK_SUCCESS) {
		goto err;
	}
	VkDescriptorSetAllocateInfo solid_ai = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
		.descriptorPool = vk->solid_desc_pool,
		.descriptorSetCount = 1,
		.pSetLayouts = &vk->desc_layout,
	};
	if (vkAllocateDescriptorSets(vk->device, &solid_ai,
			&vk->solid_desc_set) != VK_SUCCESS) {
		goto err;
	}
	VkDescriptorImageInfo solid_img = {
		.sampler = vk->sampler_linear,
		.imageView = vk->dummy_view,
		.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	};
	VkWriteDescriptorSet solid_writes[3];
	for (uint32_t i = 0; i < 3; i++) {
		solid_writes[i] = (VkWriteDescriptorSet) {
			.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			.dstSet = vk->solid_desc_set,
			.dstBinding = i,
			.descriptorCount = 1,
			.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			.pImageInfo = &solid_img,
		};
	}
	vkUpdateDescriptorSets(vk->device, 3, solid_writes, 0, NULL);

	/* Allocate tiny 4x4 buffer for flushing wlroots' Vulkan SHM staging queue */
	const struct wlr_drm_format_set *rfmts =
		wlr_renderer_get_texture_formats(vk->renderer, WLR_BUFFER_CAP_DMABUF);
	if (rfmts) {
		uint32_t f_cands[] = { DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888,
			DRM_FORMAT_ABGR8888, DRM_FORMAT_XBGR8888 };
		for (size_t i = 0; i < ARRAY_SIZE(f_cands) && !vk->flush_buf; i++) {
			const struct wlr_drm_format *rf =
				wlr_drm_format_set_get(rfmts, f_cands[i]);
			if (rf) {
				vk->flush_buf = wlr_allocator_create_buffer(
					vk->allocator, 4, 4, rf);
			}
		}
	}

	const char *prof_env = getenv("XEON_FX_PROFILE");
	if (!prof_env || !prof_env[0]) {
		prof_env = getenv("LABWC_FX_PROFILE");
	}
	if (prof_env && prof_env[0] && strcmp(prof_env, "0") != 0) {
		vk->prof_enabled = true;
		VkPhysicalDeviceProperties props = {0};
		vkGetPhysicalDeviceProperties(vk->phys_dev, &props);
		vk->ts_period_ns = (double)props.limits.timestampPeriod;
		if (vk->ts_period_ns > 0.0) {
			VkQueryPoolCreateInfo qpci = {
				.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
				.queryType = VK_QUERY_TYPE_TIMESTAMP,
				.queryCount = FX_FRAMES_IN_FLIGHT * 2,
			};
			if (vkCreateQueryPool(vk->device, &qpci, NULL,
					&vk->ts_pool) != VK_SUCCESS) {
				vk->ts_pool = VK_NULL_HANDLE;
			}
		}
		vk->prof_window_start_ns = vk_now_ns();
		wlr_log(WLR_INFO,
			"fx_vk: profiler enabled (gpu_ts=%s period=%.2fns)",
			vk->ts_pool ? "yes" : "no", vk->ts_period_ns);
	}

	wlr_log(WLR_INFO, "fx_vk: initialized native Vulkan FX pipeline");
	return vk;

err:
	wlr_log(WLR_ERROR, "fx_vk: failed to initialize Vulkan FX pipeline");
	fx_vk_destroy(vk);
	return NULL;
}

void
fx_vk_destroy(struct fx_vk_ctx *vk)
{
	if (!vk) {
		return;
	}
	if (vk->device != VK_NULL_HANDLE) {
		vkDeviceWaitIdle(vk->device);
	}

	struct fx_vk_output *vo, *otmp;
	wl_list_for_each_safe(vo, otmp, &vk->outputs, link) {
		wl_list_remove(&vo->link);
		destroy_output_targets(vk, vo);
		free(vo);
	}

	struct fx_buf_cache *cache, *ctmp;
	wl_list_for_each_safe(cache, ctmp, &vk->buf_caches, link) {
		buf_cache_destroy(cache, /*immediate*/ true);
	}
	struct fx_swap_cache *sc, *stmp;
	wl_list_for_each_safe(sc, stmp, &vk->swap_caches, link) {
		swap_cache_destroy(sc, /*immediate*/ true);
	}
	util_release_completed(vk, /*wait*/ true);
	free(vk->util_pinned_bufs);
	flush_all_retired_views(vk);
	for (uint32_t i = 0; i < FX_FRAMES_IN_FLIGHT; i++) {
		free(vk->pinned_bufs[i]);
	}

	if (vk->cursor_view) {
		vkDestroyImageView(vk->device, vk->cursor_view, NULL);
	}
	if (vk->cursor_img) {
		vkDestroyImage(vk->device, vk->cursor_img, NULL);
	}
	if (vk->cursor_mem) {
		vkFreeMemory(vk->device, vk->cursor_mem, NULL);
	}
	if (vk->flush_buf) {
		wlr_buffer_drop(vk->flush_buf);
	}
	if (vk->ts_pool) {
		vkDestroyQueryPool(vk->device, vk->ts_pool, NULL);
	}
	for (uint32_t i = 0; i < FX_FRAMES_IN_FLIGHT; i++) {
		if (vk->sync_sems[i]) {
			vkDestroySemaphore(vk->device, vk->sync_sems[i], NULL);
		}
	}

	if (vk->dummy_view) {
		vkDestroyImageView(vk->device, vk->dummy_view, NULL);
	}
	if (vk->dummy_img) {
		vkDestroyImage(vk->device, vk->dummy_img, NULL);
	}
	if (vk->dummy_mem) {
		vkFreeMemory(vk->device, vk->dummy_mem, NULL);
	}
	if (vk->pipe_blur_down) {
		vkDestroyPipeline(vk->device, vk->pipe_blur_down, NULL);
	}
	if (vk->pipe_blur_up) {
		vkDestroyPipeline(vk->device, vk->pipe_blur_up, NULL);
	}
	if (vk->pipe_surface) {
		vkDestroyPipeline(vk->device, vk->pipe_surface, NULL);
	}
	if (vk->pipe_surface_opaque) {
		vkDestroyPipeline(vk->device, vk->pipe_surface_opaque, NULL);
	}
	if (vk->pipe_liquid_glass) {
		vkDestroyPipeline(vk->device, vk->pipe_liquid_glass, NULL);
	}
	if (vk->pipe_shadow) {
		vkDestroyPipeline(vk->device, vk->pipe_shadow, NULL);
	}
	if (vk->rp_scene_clear) {
		vkDestroyRenderPass(vk->device, vk->rp_scene_clear, NULL);
	}
	if (vk->rp_scene_load) {
		vkDestroyRenderPass(vk->device, vk->rp_scene_load, NULL);
	}
	if (vk->rp_blur) {
		vkDestroyRenderPass(vk->device, vk->rp_blur, NULL);
	}
	if (vk->pipe_layout) {
		vkDestroyPipelineLayout(vk->device, vk->pipe_layout, NULL);
	}
	for (uint32_t i = 0; i < FX_FRAMES_IN_FLIGHT; i++) {
		if (vk->desc_pools[i]) {
			vkDestroyDescriptorPool(vk->device, vk->desc_pools[i], NULL);
		}
	}
	if (vk->desc_pool_util) {
		vkDestroyDescriptorPool(vk->device, vk->desc_pool_util, NULL);
	}
	if (vk->solid_desc_pool) {
		vkDestroyDescriptorPool(vk->device, vk->solid_desc_pool, NULL);
	}
	if (vk->desc_layout) {
		vkDestroyDescriptorSetLayout(vk->device, vk->desc_layout, NULL);
	}
	if (vk->sampler_linear) {
		vkDestroySampler(vk->device, vk->sampler_linear, NULL);
	}
	if (vk->sampler_nearest) {
		vkDestroySampler(vk->device, vk->sampler_nearest, NULL);
	}
	for (uint32_t i = 0; i < FX_FRAMES_IN_FLIGHT; i++) {
		if (vk->fences[i]) {
			vkDestroyFence(vk->device, vk->fences[i], NULL);
		}
	}
	if (vk->fence_util) {
		vkDestroyFence(vk->device, vk->fence_util, NULL);
	}
	if (vk->cmd_pool) {
		vkDestroyCommandPool(vk->device, vk->cmd_pool, NULL);
	}
	free(vk);
}

void
fx_vk_destroy_output(struct fx_vk_ctx *vk, struct output *output)
{
	if (!vk || !output) {
		return;
	}
	struct fx_vk_output *vo, *tmp;
	wl_list_for_each_safe(vo, tmp, &vk->outputs, link) {
		if (vo->output == output) {
			wl_list_remove(&vo->link);
			destroy_output_targets(vk, vo);
			free(vo);
		}
	}
}

static VkDescriptorSet
alloc_desc_set_ex(struct fx_vk_ctx *vk, VkSampler s0,
		VkImageView v0, VkImageLayout l0,
		VkImageView v1, VkImageLayout l1,
		VkImageView v2, VkImageLayout l2)
{
	VkDescriptorSetAllocateInfo ai = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
		.descriptorPool = vk->desc_pool,
		.descriptorSetCount = 1,
		.pSetLayouts = &vk->desc_layout,
	};
	VkDescriptorSet ds = VK_NULL_HANDLE;
	if (vkAllocateDescriptorSets(vk->device, &ai, &ds) != VK_SUCCESS) {
		return VK_NULL_HANDLE;
	}

	VkDescriptorImageInfo imgs[3] = {
		{
			.sampler = s0 ? s0 : vk->sampler_linear,
			.imageView = v0 ? v0 : vk->dummy_view,
			.imageLayout = v0 ? l0 : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		},
		{
			.sampler = vk->sampler_linear,
			.imageView = v1 ? v1 : vk->dummy_view,
			.imageLayout = v1 ? l1 : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		},
		{
			.sampler = vk->sampler_linear,
			.imageView = v2 ? v2 : vk->dummy_view,
			.imageLayout = v2 ? l2 : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		},
	};
	VkWriteDescriptorSet writes[3];
	for (uint32_t i = 0; i < 3; i++) {
		writes[i] = (VkWriteDescriptorSet) {
			.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			.dstSet = ds,
			.dstBinding = i,
			.descriptorCount = 1,
			.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			.pImageInfo = &imgs[i],
		};
	}
	vkUpdateDescriptorSets(vk->device, 3, writes, 0, NULL);
	if (vk->prof_enabled) {
		vk->prof_cur_descs++;
	}
	return ds;
}

static VkDescriptorSet
alloc_desc_set(struct fx_vk_ctx *vk,
		VkImageView v0, VkImageLayout l0,
		VkImageView v1, VkImageLayout l1,
		VkImageView v2, VkImageLayout l2)
{
	return alloc_desc_set_ex(vk, vk->sampler_linear,
		v0, l0, v1, l1, v2, l2);
}

static void
set_viewport_scissor(VkCommandBuffer cmd, int w, int h)
{
	VkViewport vp = {
		.x = 0.0f,
		.y = 0.0f,
		.width = (float)w,
		.height = (float)h,
		.minDepth = 0.0f,
		.maxDepth = 1.0f,
	};
	VkRect2D sc = {
		.offset = { 0, 0 },
		.extent = { (uint32_t)w, (uint32_t)h },
	};
	vkCmdSetViewport(cmd, 0, 1, &vp);
	vkCmdSetScissor(cmd, 0, 1, &sc);
}

static float
pack_xform_w(int tex_transform, int out_transform_inv)
{
	return (float)((tex_transform & 7) | ((out_transform_inv & 7) << 3));
}

static VkImage
active_scene_image(const struct fx_vk_output *vo)
{
	if (vo->cur_swap) {
		return vo->cur_swap->img;
	}
	return vo->export_direct
		? vo->exports[vo->active_slot].img : vo->scene.image;
}

static VkImageView
active_scene_view(const struct fx_vk_output *vo)
{
	if (vo->cur_swap) {
		return vo->cur_swap->view;
	}
	return vo->export_direct
		? vo->exports[vo->active_slot].view : vo->scene.view;
}

static void
transform_uv_pt(double u, double v, int t, double *ou, double *ov)
{
	switch (t) {
	case 1:
		*ou = 1.0 - v;
		*ov = u;
		break;
	case 2:
		*ou = 1.0 - u;
		*ov = 1.0 - v;
		break;
	case 3:
		*ou = v;
		*ov = 1.0 - u;
		break;
	case 4:
		*ou = 1.0 - u;
		*ov = v;
		break;
	case 5:
		*ou = 1.0 - v;
		*ov = 1.0 - u;
		break;
	case 6:
		*ou = u;
		*ov = 1.0 - v;
		break;
	case 7:
		*ou = v;
		*ov = u;
		break;
	default:
		*ou = u;
		*ov = v;
		break;
	}
}

static void
active_fb_size(const struct fx_vk_output *vo, int *fb_w, int *fb_h)
{
	if (vo->cur_swap) {
		*fb_w = vo->swap_phys_w;
		*fb_h = vo->swap_phys_h;
	} else {
		*fb_w = vo->width;
		*fb_h = vo->height;
	}
}

void
fx_vk_set_clip_rect(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		const struct wlr_box *rect)
{
	if (!vk || !vo) {
		return;
	}
	int fb_w = 0, fb_h = 0;
	active_fb_size(vo, &fb_w, &fb_h);
	if (!rect || rect->width <= 0 || rect->height <= 0
			|| vo->width <= 0 || vo->height <= 0) {
		vo->has_clip = false;
		if (vo->in_scene_pass) {
			VkRect2D sc = {
				.offset = { 0, 0 },
				.extent = { (uint32_t)fb_w, (uint32_t)fb_h },
			};
			vkCmdSetScissor(vk->cmd, 0, 1, &sc);
		}
		return;
	}

	double u1 = (double)rect->x / (double)vo->width;
	double v1 = (double)rect->y / (double)vo->height;
	double u2 = (double)(rect->x + rect->width) / (double)vo->width;
	double v2 = (double)(rect->y + rect->height) / (double)vo->height;
	double pu1, pv1, pu2, pv2;
	transform_uv_pt(u1, v1, vo->out_transform_inv, &pu1, &pv1);
	transform_uv_pt(u2, v2, vo->out_transform_inv, &pu2, &pv2);

	int px1 = (int)floor(fmin(pu1, pu2) * (double)fb_w);
	int py1 = (int)floor(fmin(pv1, pv2) * (double)fb_h);
	int px2 = (int)ceil(fmax(pu1, pu2) * (double)fb_w);
	int py2 = (int)ceil(fmax(pv1, pv2) * (double)fb_h);
	if (px1 < 0) {
		px1 = 0;
	}
	if (py1 < 0) {
		py1 = 0;
	}
	if (px2 > fb_w) {
		px2 = fb_w;
	}
	if (py2 > fb_h) {
		py2 = fb_h;
	}
	if (px2 < px1) {
		px2 = px1;
	}
	if (py2 < py1) {
		py2 = py1;
	}

	vo->has_clip = true;
	vo->clip_box_upright = *rect;
	vo->clip_scissor = (VkRect2D){
		.offset = { px1, py1 },
		.extent = { (uint32_t)(px2 - px1), (uint32_t)(py2 - py1) },
	};
	if (vo->in_scene_pass) {
		vkCmdSetScissor(vk->cmd, 0, 1, &vo->clip_scissor);
	}
}

bool
fx_vk_output_has_valid_blur(const struct fx_vk_output *vo)
{
	return vo && vo->has_valid_blur;
}

bool
fx_vk_output_has_blur_this_frame(const struct fx_vk_output *vo)
{
	return vo && vo->has_blur_this_frame;
}

void
fx_vk_mark_backdrop_blur_reused(struct fx_vk_output *vo)
{
	if (!vo) {
		return;
	}
	vo->backdrop_dirty = false;
	vo->has_blur_this_frame = true;
	vo->dirty_blur_valid = false;
}

static void
ensure_scene_pass(struct fx_vk_ctx *vk, struct fx_vk_output *vo)
{
	if (vo->in_scene_pass) {
		return;
	}
	VkFramebuffer fb_load;
	VkFramebuffer fb_clear;
	int fb_w, fb_h;
	if (vo->cur_swap) {
		fb_load = vo->cur_swap->fb_load;
		fb_clear = vo->cur_swap->fb_clear;
		fb_w = vo->swap_phys_w;
		fb_h = vo->swap_phys_h;
	} else if (vo->export_direct) {
		fb_load = vo->exports[vo->active_slot].fb_load;
		fb_clear = vo->exports[vo->active_slot].fb_clear;
		fb_w = vo->width;
		fb_h = vo->height;
	} else {
		fb_load = vo->scene.fb_load;
		fb_clear = vo->scene.fb_clear;
		fb_w = vo->width;
		fb_h = vo->height;
	}

	VkClearValue clear = { .color = { .float32 = { 0.04f, 0.05f, 0.07f, 1.0f } } };
	VkRenderPassBeginInfo rpbi = {
		.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
		.renderPass = vo->scene_cleared ? vk->rp_scene_load : vk->rp_scene_clear,
		.framebuffer = vo->scene_cleared ? fb_load : fb_clear,
		.renderArea = { { 0, 0 }, { (uint32_t)fb_w, (uint32_t)fb_h } },
		.clearValueCount = vo->scene_cleared ? 0 : 1,
		.pClearValues = vo->scene_cleared ? NULL : &clear,
	};
	vkCmdBeginRenderPass(vk->cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
	set_viewport_scissor(vk->cmd, fb_w, fb_h);
	if (vo->has_clip) {
		vkCmdSetScissor(vk->cmd, 0, 1, &vo->clip_scissor);
	}
	vo->in_scene_pass = true;
	vo->scene_cleared = true;
}

static void
pause_scene_pass(struct fx_vk_ctx *vk, struct fx_vk_output *vo)
{
	if (!vo->in_scene_pass) {
		return;
	}
	vkCmdEndRenderPass(vk->cmd);
	vo->in_scene_pass = false;
}

struct fx_vk_output *
fx_vk_begin_frame(struct fx_vk_ctx *vk, struct output *output,
		struct wlr_output_state *state, const struct fx_config *cfg)
{
	(void)cfg;
	if (!vk || vk->device_lost || !output || !output->wlr_output || !state) {
		return NULL;
	}
	struct wlr_output *wo = output->wlr_output;
	/*
	 * Use exact native hardware pixel dimensions (swapped for 90/270
	 * transforms) rather than round(eff_w * scale) so fractional scales
	 * like 1.5x on 1600x2560 render 1:1 native 2560x1600 instead of 2559x1599.
	 */
	int phys_w = wo->width;
	int phys_h = wo->height;
	if (wo->transform & WL_OUTPUT_TRANSFORM_90) {
		int tmp = phys_w;
		phys_w = phys_h;
		phys_h = tmp;
	}
	if (phys_w <= 0 || phys_h <= 0) {
		return NULL;
	}

	struct fx_vk_output *vo = get_or_create_output(vk, output);
	vo->cur_out_buf = NULL;
	vo->cur_swap = NULL;
	vo->out_transform_inv = 0;

	/*
	 * Zero-blit direct-to-swapchain fast path: render straight into the DRM
	 * output swapchain buffer (rotating NDC in quad.vert) and attach GPU
	 * completion via sync_file ioctl — 1 pass, 1 submit, 0 extra blit!
	 */
	if (vk->get_sem_fd && wlr_output_configure_primary_swapchain(
			wo, state, &wo->swapchain)) {
		struct wlr_buffer *out_buf = wlr_swapchain_acquire(wo->swapchain);
		if (out_buf) {
			struct fx_swap_cache *sc = acquire_swap_cache(vk, out_buf);
			if (sc && ensure_blur_targets(vk, vo, phys_w, phys_h)) {
				vo->cur_out_buf = out_buf;
				vo->cur_swap = sc;
				vo->swap_phys_w = sc->width;
				vo->swap_phys_h = sc->height;
				vo->out_transform_inv =
					wlr_output_transform_invert(wo->transform);
				if (!vo->logged_swap_direct) {
					vo->logged_swap_direct = true;
					wlr_log(WLR_INFO,
						"fx_vk: output %dx%d (buf %dx%d) zero-blit direct swapchain (mod=0x%llx)",
						phys_w, phys_h, sc->width, sc->height,
						(unsigned long long)sc->modifier);
				}
			} else {
				wlr_buffer_unlock(out_buf);
			}
		}
	}

	if (!vo->cur_swap && !ensure_output_targets(vk, vo, phys_w, phys_h)) {
		return NULL;
	}

	uint32_t slot = vk->frame_slot;
	uint64_t t_begin = vk->prof_enabled ? vk_now_ns() : 0;
	VkFence wait_fences[2] = {
		vk->fences[slot],
		vk->fences[(slot + 1) % FX_FRAMES_IN_FLIGHT],
	};
	uint32_t wait_n = (!vo->cur_swap && vk->frame_count >= 2) ? 2 : 1;
	VkResult wres = vkWaitForFences(vk->device, wait_n, wait_fences,
		VK_TRUE, UINT64_MAX);
	if (wres != VK_SUCCESS) {
		if (wres == VK_ERROR_DEVICE_LOST) {
			vk->device_lost = true;
		}
		if (vo->cur_out_buf) {
			wlr_buffer_unlock(vo->cur_out_buf);
			vo->cur_out_buf = NULL;
			vo->cur_swap = NULL;
		}
		return NULL;
	}
	if (vk->prof_enabled) {
		uint64_t t_after_wait = vk_now_ns();
		vk->prof_frame_start_ns = t_begin;
		vk->prof_cur_wait_us = (double)(t_after_wait - t_begin) * 1e-3;
		vk->prof_cur_blurs = 0;
		vk->prof_cur_blur_skips = 0;
		vk->prof_cur_sh = 0;
		vk->prof_cur_gl = 0;
		vk->prof_cur_so = 0;
		vk->prof_cur_tx = 0;
		vk->prof_cur_descs = 0;
		vk->prof_cur_views = 0;
		vk->prof_cur_cull_b = 0;
		vk->prof_cur_cull_s = 0;
		if (vk->ts_pool && vk->slot_ts_written[slot]) {
			uint64_t ts[2] = {0};
			if (vkGetQueryPoolResults(vk->device, vk->ts_pool,
					slot * 2, 2, sizeof(ts), ts, sizeof(uint64_t),
					VK_QUERY_RESULT_64_BIT) == VK_SUCCESS
					&& ts[1] >= ts[0]) {
				double gpu_us = (double)(ts[1] - ts[0])
					* vk->ts_period_ns * 1e-3;
				if (vk->prof_gpu_n < 256) {
					vk->prof_gpu_us[vk->prof_gpu_n++] = gpu_us;
					vk->prof_sum_gpu_us += gpu_us;
				}
			}
			vk->slot_ts_written[slot] = false;
		}
	}
	flush_retired_views_slot(vk, slot);
	/* Splice between-frame retired items onto this slot (freed after this submit) */
	if (!wl_list_empty(&vk->pending_retire)) {
		wl_list_insert_list(&vk->retired_views[slot], &vk->pending_retire);
		wl_list_init(&vk->pending_retire);
	}
	util_release_completed(vk, /*wait*/ false);
	/* Eagerly release pinned client buffers from any other completed slots */
	for (uint32_t i = 0; i < FX_FRAMES_IN_FLIGHT; i++) {
		if (i != slot && vkGetFenceStatus(vk->device,
				vk->fences[i]) == VK_SUCCESS) {
			flush_retired_views_slot(vk, i);
		}
	}

	vk->cmd = vk->cmds[slot];
	vk->desc_pool = vk->desc_pools[slot];
	vk->active_slot = slot;
	vk->in_frame = true;
	vo->active_slot = slot;

	vkResetDescriptorPool(vk->device, vk->desc_pool, 0);
	vk->cached_ds = VK_NULL_HANDLE;
	vk->cached_ds_view = VK_NULL_HANDLE;
	vkResetCommandBuffer(vk->cmd, 0);

	VkCommandBufferBeginInfo bi = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	if (vkBeginCommandBuffer(vk->cmd, &bi) != VK_SUCCESS) {
		vk->in_frame = false;
		if (vo->cur_out_buf) {
			wlr_buffer_unlock(vo->cur_out_buf);
			vo->cur_out_buf = NULL;
			vo->cur_swap = NULL;
		}
		return NULL;
	}
	if (vk->prof_enabled && vk->ts_pool) {
		vkCmdResetQueryPool(vk->cmd, vk->ts_pool, slot * 2, 2);
		vkCmdWriteTimestamp(vk->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			vk->ts_pool, slot * 2);
	}

	vo->in_scene_pass = false;
	vo->scene_cleared = false;
	vo->backdrop_dirty = true;
	vo->has_blur_this_frame = false;
	vo->dirty_blur_valid = false;
	vo->has_clip = false;

	ensure_scene_pass(vk, vo);
	return vo;
}

static void
draw_blur_pass(struct fx_vk_ctx *vk, VkPipeline pipe,
		VkImageView src_view, int src_w, int src_h, int src_transform,
		struct fx_vk_image_target *dst, float offset)
{
	VkRenderPassBeginInfo rpbi = {
		.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
		.renderPass = vk->rp_blur,
		.framebuffer = dst->fb_load,
		.renderArea = { { 0, 0 }, { (uint32_t)dst->width, (uint32_t)dst->height } },
	};
	vkCmdBeginRenderPass(vk->cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
	set_viewport_scissor(vk->cmd, dst->width, dst->height);
	vkCmdBindPipeline(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);

	VkDescriptorSet ds = alloc_desc_set(vk,
		src_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED,
		VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED);
	if (ds != VK_NULL_HANDLE) {
		vkCmdBindDescriptorSets(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
			vk->pipe_layout, 0, 1, &ds, 0, NULL);
		struct fx_push_constants pc = {0};
		pc.dst_rect[2] = (float)dst->width;
		pc.dst_rect[3] = (float)dst->height;
		pc.src_uv[2] = 1.0f;
		pc.src_uv[3] = 1.0f;
		pc.xform[0] = (float)dst->width;
		pc.xform[1] = (float)dst->height;
		pc.xform[3] = pack_xform_w(src_transform, 0);
		pc.p0[0] = 0.5f / (float)src_w;
		pc.p0[1] = 0.5f / (float)src_h;
		pc.p0[2] = offset;
		vkCmdPushConstants(vk->cmd, vk->pipe_layout,
			VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
			0, sizeof(pc), &pc);
		vkCmdDraw(vk->cmd, 4, 1, 0, 0);
	}
	vkCmdEndRenderPass(vk->cmd);
}

static void
mark_backdrop_dirty(struct fx_vk_output *vo, const struct wlr_fbox *rect,
		float tilt_rad)
{
	vo->backdrop_dirty = true;
	if (!rect || rect->width <= 0.0 || rect->height <= 0.0) {
		vo->dirty_blur_box = (struct wlr_fbox){
			0.0, 0.0, (double)vo->width, (double)vo->height,
		};
		vo->dirty_blur_valid = true;
		return;
	}
	double pad = fabsf(tilt_rad) > 0.0001f
		? (double)fabsf(tilt_rad) * fmax(rect->width, rect->height) * 0.5
		: 0.0;
	double x1 = rect->x - pad;
	double y1 = rect->y - pad;
	double x2 = rect->x + rect->width + pad;
	double y2 = rect->y + rect->height + pad;
	if (!vo->dirty_blur_valid) {
		vo->dirty_blur_box.x = x1;
		vo->dirty_blur_box.y = y1;
		vo->dirty_blur_box.width = x2 - x1;
		vo->dirty_blur_box.height = y2 - y1;
		vo->dirty_blur_valid = true;
	} else {
		double ox1 = vo->dirty_blur_box.x;
		double oy1 = vo->dirty_blur_box.y;
		double ox2 = ox1 + vo->dirty_blur_box.width;
		double oy2 = oy1 + vo->dirty_blur_box.height;
		double nx1 = x1 < ox1 ? x1 : ox1;
		double ny1 = y1 < oy1 ? y1 : oy1;
		double nx2 = x2 > ox2 ? x2 : ox2;
		double ny2 = y2 > oy2 ? y2 : oy2;
		vo->dirty_blur_box.x = nx1;
		vo->dirty_blur_box.y = ny1;
		vo->dirty_blur_box.width = nx2 - nx1;
		vo->dirty_blur_box.height = ny2 - ny1;
	}
}

void
fx_vk_ensure_backdrop_blur_rect(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		int passes, float offset, const struct wlr_fbox *rect)
{
	if (vo->has_blur_this_frame) {
		if (!vo->backdrop_dirty) {
			if (vk->prof_enabled) {
				vk->prof_cur_blur_skips++;
			}
			return;
		}
		if (rect && rect->width > 0.0 && rect->height > 0.0) {
			if (!vo->dirty_blur_valid) {
				if (vk->prof_enabled) {
					vk->prof_cur_blur_skips++;
				}
				return;
			}
			const double margin = 32.0;
			double dx1 = vo->dirty_blur_box.x - margin;
			double dy1 = vo->dirty_blur_box.y - margin;
			double dx2 = vo->dirty_blur_box.x + vo->dirty_blur_box.width + margin;
			double dy2 = vo->dirty_blur_box.y + vo->dirty_blur_box.height + margin;
			if (rect->x + rect->width <= dx1 || rect->x >= dx2
					|| rect->y + rect->height <= dy1 || rect->y >= dy2) {
				if (vk->prof_enabled) {
					vk->prof_cur_blur_skips++;
				}
				return;
			}
		}
	}
	if (vk->prof_enabled) {
		vk->prof_cur_blurs++;
	}

	if (passes < 1) {
		passes = 1;
	}
	if (passes > FX_BLUR_LEVELS) {
		passes = FX_BLUR_LEVELS;
	}

	pause_scene_pass(vk, vo);

	VkImage s_img = active_scene_image(vo);
	VkImageView s_view = active_scene_view(vo);
	int src0_w = vo->cur_swap ? vo->swap_phys_w : vo->width;
	int src0_h = vo->cur_swap ? vo->swap_phys_h : vo->height;

	/* Transition active scene directly to SHADER_READ_ONLY (zero 2560x1600 copy!) */
	cmd_barrier_image(vk->cmd, s_img,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

	/* 1. Direct 1/4-res upright capture into blur_raw (also used for bezel refraction) */
	draw_blur_pass(vk, vk->pipe_blur_down, s_view, src0_w, src0_h,
		vo->out_transform_inv, &vo->blur_raw, offset * 1.25f);

	/* 2. Dual Kawase pyramid at 1/8-res (blur[0]) -> 1/16 -> ... -> back to blur[0] */
	if (passes == 1) {
		draw_blur_pass(vk, vk->pipe_blur_down, vo->blur_raw.view,
			vo->blur_raw.width, vo->blur_raw.height, 0,
			&vo->blur[0], offset);
	} else {
		VkImageView src_view = vo->blur_raw.view;
		int src_w = vo->blur_raw.width;
		int src_h = vo->blur_raw.height;
		for (int i = 0; i < passes; i++) {
			draw_blur_pass(vk, vk->pipe_blur_down, src_view, src_w, src_h,
				0, &vo->blur[i], offset);
			src_view = vo->blur[i].view;
			src_w = vo->blur[i].width;
			src_h = vo->blur[i].height;
		}
		/* 3. Dual Kawase Upsample back up to blur[0] (1/8-res creamy bokeh) */
		for (int i = passes - 2; i >= 0; i--) {
			struct fx_vk_image_target *src = &vo->blur[i + 1];
			draw_blur_pass(vk, vk->pipe_blur_up, src->view,
				src->width, src->height, 0, &vo->blur[i], offset);
		}
	}

	/* Transition active scene back to COLOR_ATTACHMENT_OPTIMAL */
	cmd_barrier_image(vk->cmd, s_img,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_ACCESS_SHADER_READ_BIT,
		VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

	vo->backdrop_dirty = false;
	vo->has_blur_this_frame = true;
	vo->has_valid_blur = true;
	vo->dirty_blur_valid = false;
	ensure_scene_pass(vk, vo);
}

void
fx_vk_ensure_backdrop_blur(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		int passes, float offset)
{
	fx_vk_ensure_backdrop_blur_rect(vk, vo, passes, offset, NULL);
}

static bool
rect_outside_clip(const struct fx_vk_output *vo, const struct wlr_fbox *r,
		float tilt_rad)
{
	if (!vo->has_clip || fabsf(tilt_rad) > 0.0001f) {
		return false;
	}
	const struct wlr_box *c = &vo->clip_box_upright;
	return r->x + r->width <= (double)c->x
		|| r->x >= (double)(c->x + c->width)
		|| r->y + r->height <= (double)c->y
		|| r->y >= (double)(c->y + c->height);
}

static void
emit_shadow_strip(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		const struct fx_shadow_params *p, const struct wlr_fbox *strip)
{
	if (strip->width <= 0.5 || strip->height <= 0.5
			|| rect_outside_clip(vo, strip, p->tilt_rad)) {
		return;
	}
	struct fx_push_constants pc = {0};
	pc.dst_rect[0] = (float)strip->x;
	pc.dst_rect[1] = (float)strip->y;
	pc.dst_rect[2] = (float)strip->width;
	pc.dst_rect[3] = (float)strip->height;
	pc.xform[0] = (float)vo->width;
	pc.xform[1] = (float)vo->height;
	pc.xform[2] = p->tilt_rad;
	pc.xform[3] = pack_xform_w(0, vo->out_transform_inv);
	pc.p0[0] = (float)p->box.width;
	pc.p0[1] = (float)p->box.height;
	pc.p0[2] = p->corner_radius;
	pc.p0[3] = p->sigma;
	pc.p1[0] = (float)(p->box.x - strip->x);
	pc.p1[1] = (float)(p->box.y + p->offset_y - strip->y);
	pc.p1[2] = p->spread;
	pc.p1[3] = p->opacity;
	memcpy(pc.p2, p->color, sizeof(pc.p2));
	pc.p3[0] = (float)(p->box.x - strip->x);
	pc.p3[1] = (float)(p->box.y - strip->y);

	vkCmdPushConstants(vk->cmd, vk->pipe_layout,
		VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
		0, sizeof(pc), &pc);
	vkCmdDraw(vk->cmd, 4, 1, 0, 0);
}

void
fx_vk_draw_shadow(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		const struct fx_shadow_params *p)
{
	if (p->opacity <= 0.001f || p->sigma <= 0.5f
			|| p->box.width <= 0.5 || p->box.height <= 0.5) {
		return;
	}
	ensure_scene_pass(vk, vo);

	float pad = p->sigma * 2.4f + fabsf(p->spread);
	struct wlr_fbox quad = {
		.x = p->box.x - pad,
		.y = p->box.y + p->offset_y - pad,
		.width = p->box.width + pad * 2.0f,
		.height = p->box.height + pad * 2.0f,
	};

	vkCmdBindPipeline(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk->pipe_shadow);

	/*
	 * For axis-aligned windows, split into 4 outer border strips around the
	 * window's interior hole so the hardware rasterizer never even shades the
	 * ~85% interior pixels covered by the window body.
	 */
	double inset = ceil((double)p->corner_radius) + 3.0;
	double hx1 = p->box.x + inset;
	double hy1 = p->box.y + inset;
	double hx2 = p->box.x + p->box.width - inset;
	double hy2 = p->box.y + p->box.height - inset;
	double qx1 = quad.x;
	double qy1 = quad.y;
	double qx2 = quad.x + quad.width;
	double qy2 = quad.y + quad.height;

	if (fabsf(p->tilt_rad) < 0.0001f && hx2 > hx1 + 8.0 && hy2 > hy1 + 8.0
			&& hx1 > qx1 && hy1 > qy1 && hx2 < qx2 && hy2 < qy2) {
		struct wlr_fbox strips[4] = {
			{ qx1, qy1, qx2 - qx1, hy1 - qy1 }, /* top */
			{ qx1, hy2, qx2 - qx1, qy2 - hy2 }, /* bottom */
			{ qx1, hy1, hx1 - qx1, hy2 - hy1 }, /* left */
			{ hx2, hy1, qx2 - hx2, hy2 - hy1 }, /* right */
		};
		for (int i = 0; i < 4; i++) {
			emit_shadow_strip(vk, vo, p, &strips[i]);
		}
	} else {
		emit_shadow_strip(vk, vo, p, &quad);
	}

	if (vk->prof_enabled) {
		vk->prof_cur_sh++;
	}
	mark_backdrop_dirty(vo, &quad, p->tilt_rad);
}

void
fx_vk_draw_liquid_glass(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		const struct fx_glass_params *p)
{
	if (p->opacity <= 0.001f || p->rect.width <= 0.5 || p->rect.height <= 0.5) {
		return;
	}
	ensure_scene_pass(vk, vo);

	VkDescriptorSet ds = alloc_desc_set(vk,
		vo->blur[0].view,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		vo->blur_raw.view,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		p->mask_view, p->mask_layout);
	if (ds == VK_NULL_HANDLE) {
		return;
	}

	vkCmdBindPipeline(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
		vk->pipe_liquid_glass);
	vkCmdBindDescriptorSets(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
		vk->pipe_layout, 0, 1, &ds, 0, NULL);

	struct fx_push_constants pc = {0};
	pc.dst_rect[0] = (float)p->rect.x;
	pc.dst_rect[1] = (float)p->rect.y;
	pc.dst_rect[2] = (float)p->rect.width;
	pc.dst_rect[3] = (float)p->rect.height;
	if (p->mask_view != VK_NULL_HANDLE) {
		pc.src_uv[0] = (float)p->mask_uv.x;
		pc.src_uv[1] = (float)p->mask_uv.y;
		pc.src_uv[2] = (float)(p->mask_uv.x + p->mask_uv.width);
		pc.src_uv[3] = (float)(p->mask_uv.y + p->mask_uv.height);
	} else {
		pc.src_uv[2] = 1.0f;
		pc.src_uv[3] = 1.0f;
	}
	pc.xform[0] = (float)vo->width;
	pc.xform[1] = (float)vo->height;
	pc.xform[2] = p->tilt_rad;
	pc.xform[3] = pack_xform_w(p->mask_transform, vo->out_transform_inv);

	pc.p0[0] = (float)p->rect.width;
	pc.p0[1] = (float)p->rect.height;
	pc.p0[2] = p->corner_radius;
	pc.p0[3] = p->opacity;

	pc.p1[0] = p->refraction_px;
	pc.p1[1] = p->dispersion_px;
	pc.p1[2] = p->specular_strength;
	pc.p1[3] = p->saturation;

	memcpy(pc.p2, p->tint, sizeof(pc.p2));
	memcpy(pc.p3, p->rim, sizeof(pc.p3));

	pc.p4[0] = p->mask_view != VK_NULL_HANDLE ? 1.0f : 0.0f;
	pc.p4[1] = p->mask_alpha_thresh;
	pc.p4[2] = p->thickness_px;
	pc.p4[3] = p->noise;

	vkCmdPushConstants(vk->cmd, vk->pipe_layout,
		VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
		0, sizeof(pc), &pc);
	vkCmdDraw(vk->cmd, 4, 1, 0, 0);
	if (vk->prof_enabled) {
		vk->prof_cur_gl++;
	}
	mark_backdrop_dirty(vo, &p->rect, p->tilt_rad);
}

static void
emit_solid_quad(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		const struct wlr_fbox *quad, const struct wlr_fbox *clip_rect,
		float corner_radius, float opacity, float tilt_rad,
		const float color[4], float border_width,
		const float border_color[4])
{
	if (quad->width <= 0.5 || quad->height <= 0.5
			|| rect_outside_clip(vo, quad, tilt_rad)) {
		return;
	}
	struct fx_push_constants pc = {0};
	pc.dst_rect[0] = (float)quad->x;
	pc.dst_rect[1] = (float)quad->y;
	pc.dst_rect[2] = (float)quad->width;
	pc.dst_rect[3] = (float)quad->height;
	pc.src_uv[2] = 1.0f;
	pc.src_uv[3] = 1.0f;
	pc.xform[0] = (float)vo->width;
	pc.xform[1] = (float)vo->height;
	pc.xform[2] = tilt_rad;
	pc.xform[3] = pack_xform_w(0, vo->out_transform_inv);

	if (clip_rect && clip_rect->width > 0.5 && clip_rect->height > 0.5) {
		pc.p0[0] = (float)clip_rect->width;
		pc.p0[1] = (float)clip_rect->height;
		pc.p1[0] = (float)(clip_rect->x - quad->x);
		pc.p1[1] = (float)(clip_rect->y - quad->y);
	} else {
		pc.p0[0] = (float)quad->width;
		pc.p0[1] = (float)quad->height;
	}
	pc.p0[2] = corner_radius;
	pc.p0[3] = opacity;
	pc.p1[3] = 1.0f; /* solid_mode */
	if (border_color) {
		memcpy(pc.p2, border_color, sizeof(pc.p2));
	}
	pc.p3[0] = border_width;
	if (color) {
		memcpy(pc.p4, color, sizeof(pc.p4));
	}

	vkCmdPushConstants(vk->cmd, vk->pipe_layout,
		VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
		0, sizeof(pc), &pc);
	vkCmdDraw(vk->cmd, 4, 1, 0, 0);
}

void
fx_vk_draw_solid_rounded(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		struct wlr_fbox rect, const struct wlr_fbox *clip_rect,
		float corner_radius, float opacity, float tilt_rad,
		const float color[4], float border_width,
		const float border_color[4])
{
	if (opacity <= 0.001f || rect.width <= 0.5 || rect.height <= 0.5) {
		return;
	}
	ensure_scene_pass(vk, vo);

	VkDescriptorSet ds = vk->solid_desc_set;
	if (ds == VK_NULL_HANDLE) {
		return;
	}

	bool opaque_fast = color && color[3] >= 0.995f
		&& opacity >= 0.995f && corner_radius < 0.25f
		&& border_width <= 0.05f && fabsf(tilt_rad) < 0.0001f
		&& (!clip_rect || clip_rect->width <= 0.5);
	vkCmdBindPipeline(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
		opaque_fast ? vk->pipe_surface_opaque : vk->pipe_surface);
	vkCmdBindDescriptorSets(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
		vk->pipe_layout, 0, 1, &ds, 0, NULL);

	/*
	 * Border-only quad (empty transparent interior): split into 4 razor-thin
	 * edge strips so the hardware rasterizer skips ~95% of window interior px.
	 */
	bool border_only = (!color || color[3] <= 0.001f)
		&& border_width > 0.05f && !clip_rect && fabsf(tilt_rad) < 0.0001f;
	if (border_only) {
		double tb = ceil(fmax((double)corner_radius, (double)border_width)) + 2.0;
		double lr = ceil((double)border_width) + 2.0;
		if (rect.height > tb * 2.0 + 4.0 && rect.width > lr * 2.0 + 4.0) {
			struct wlr_fbox strips[4] = {
				{ rect.x, rect.y, rect.width, tb },
				{ rect.x, rect.y + rect.height - tb, rect.width, tb },
				{ rect.x, rect.y + tb, lr, rect.height - tb * 2.0 },
				{ rect.x + rect.width - lr, rect.y + tb, lr,
					rect.height - tb * 2.0 },
			};
			for (int i = 0; i < 4; i++) {
				emit_solid_quad(vk, vo, &strips[i], &rect, corner_radius,
					opacity, 0.0f, color, border_width, border_color);
			}
			if (vk->prof_enabled) {
				vk->prof_cur_so++;
			}
			mark_backdrop_dirty(vo, &rect, tilt_rad);
			return;
		}
	}

	emit_solid_quad(vk, vo, &rect, clip_rect, corner_radius, opacity,
		tilt_rad, color, border_width, border_color);
	if (vk->prof_enabled) {
		vk->prof_cur_so++;
	}
	mark_backdrop_dirty(vo, &rect, tilt_rad);
}

void
fx_vk_draw_texture_rounded(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		VkImageView view, VkImageLayout layout,
		const struct fx_surface_params *p)
{
	if (!view || p->opacity <= 0.001f
			|| p->rect.width <= 0.5 || p->rect.height <= 0.5
			|| rect_outside_clip(vo, &p->rect, p->tilt_rad)) {
		return;
	}
	ensure_scene_pass(vk, vo);

	VkImageLayout sample_layout = (layout == VK_IMAGE_LAYOUT_GENERAL)
		? VK_IMAGE_LAYOUT_GENERAL
		: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	VkSampler smp = p->nearest_filter ? vk->sampler_nearest : vk->sampler_linear;

	VkDescriptorSet ds = VK_NULL_HANDLE;
	if (vk->cached_ds != VK_NULL_HANDLE && vk->cached_ds_view == view
			&& vk->cached_ds_sampler == smp
			&& vk->cached_ds_layout == sample_layout) {
		ds = vk->cached_ds;
	} else {
		ds = alloc_desc_set_ex(vk, smp, view, sample_layout,
			VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED,
			VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED);
		if (ds == VK_NULL_HANDLE) {
			return;
		}
		vk->cached_ds = ds;
		vk->cached_ds_view = view;
		vk->cached_ds_sampler = smp;
		vk->cached_ds_layout = sample_layout;
	}

	bool opaque_fast = p->force_opaque && p->opacity >= 0.995f
		&& p->corner_radius < 0.25f && p->border_width <= 0.05f
		&& fabsf(p->tilt_rad) < 0.0001f
		&& (p->clip_rect.width <= 0.5 || p->clip_rect.height <= 0.5);
	vkCmdBindPipeline(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
		opaque_fast ? vk->pipe_surface_opaque : vk->pipe_surface);
	vkCmdBindDescriptorSets(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
		vk->pipe_layout, 0, 1, &ds, 0, NULL);

	struct fx_push_constants pc = {0};
	pc.dst_rect[0] = (float)p->rect.x;
	pc.dst_rect[1] = (float)p->rect.y;
	pc.dst_rect[2] = (float)p->rect.width;
	pc.dst_rect[3] = (float)p->rect.height;

	pc.src_uv[0] = (float)p->src_uv.x;
	pc.src_uv[1] = (float)p->src_uv.y;
	pc.src_uv[2] = (float)(p->src_uv.x + p->src_uv.width);
	pc.src_uv[3] = (float)(p->src_uv.y + p->src_uv.height);
	if (p->src_uv.width <= 0.0 || p->src_uv.height <= 0.0) {
		pc.src_uv[0] = 0.0f;
		pc.src_uv[1] = 0.0f;
		pc.src_uv[2] = 1.0f;
		pc.src_uv[3] = 1.0f;
	}

	pc.xform[0] = (float)vo->width;
	pc.xform[1] = (float)vo->height;
	pc.xform[2] = p->tilt_rad;
	pc.xform[3] = pack_xform_w(p->transform, vo->out_transform_inv);

	if (p->clip_rect.width > 0.5 && p->clip_rect.height > 0.5) {
		pc.p0[0] = (float)p->clip_rect.width;
		pc.p0[1] = (float)p->clip_rect.height;
		pc.p1[0] = (float)(p->clip_rect.x - p->rect.x);
		pc.p1[1] = (float)(p->clip_rect.y - p->rect.y);
	} else {
		pc.p0[0] = (float)p->rect.width;
		pc.p0[1] = (float)p->rect.height;
		pc.p1[0] = 0.0f;
		pc.p1[1] = 0.0f;
	}
	pc.p0[2] = p->corner_radius;
	pc.p0[3] = p->opacity;
	pc.p1[2] = p->force_opaque ? 1.0f : 0.0f;
	pc.p1[3] = 0.0f; /* textured mode */
	memcpy(pc.p2, p->border_color, sizeof(pc.p2));
	pc.p3[0] = p->border_width;
	pc.p3[1] = p->tint_amount;
	memcpy(pc.p4, p->tint_color, sizeof(pc.p4));

	vkCmdPushConstants(vk->cmd, vk->pipe_layout,
		VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
		0, sizeof(pc), &pc);
	vkCmdDraw(vk->cmd, 4, 1, 0, 0);
	if (vk->prof_enabled) {
		vk->prof_cur_tx++;
	}
	mark_backdrop_dirty(vo, &p->rect, p->tilt_rad);
}

bool
fx_vk_acquire_scene_buffer_view(struct fx_vk_ctx *vk,
		struct wlr_scene_buffer *sb, VkImageView *out_view,
		VkImageLayout *out_layout, bool *out_has_alpha)
{
	if (!vk || !sb || !sb->buffer) {
		return false;
	}

	struct wlr_addon *addon = wlr_addon_find(&sb->buffer->addons, vk,
		&fx_buf_addon_impl);
	struct fx_buf_cache *cache = addon
		? wl_container_of(addon, cache, addon) : NULL;

	/*
	 * Never sample sb->WLR_PRIVATE.texture directly: it is owned by the scene
	 * node and destroyed immediately on wlr_scene_buffer_set_buffer() even when
	 * sb->buffer is locked. Always use cb->texture (owned by sb->buffer) or
	 * cache->owned_tex (deferred-destroyed on fence completion) and lock
	 * sb->buffer for the lifetime of this GPU submission!
	 */
	struct wlr_texture *tex = NULL;
	struct wlr_client_buffer *cb = wlr_client_buffer_get(sb->buffer);
	if (cb) {
		tex = cb->texture;
	}
	if (!tex && cache && cache->owned_tex) {
		tex = cache->owned_tex;
	}
	if (!tex) {
		tex = wlr_texture_from_buffer(vk->renderer, sb->buffer);
		if (!tex) {
			return false;
		}
		if (!cache) {
			cache = znew(*cache);
			cache->vk = vk;
			wlr_addon_init(&cache->addon, &sb->buffer->addons, vk,
				&fx_buf_addon_impl);
			wl_list_append(&vk->buf_caches, &cache->link);
		}
		cache->owned_tex = tex;
	}

	if (!wlr_texture_is_vk(tex)) {
		return false;
	}

	struct wlr_vk_image_attribs attribs = {0};
	wlr_vk_texture_get_image_attribs(tex, &attribs);
	if (attribs.image == VK_NULL_HANDLE || attribs.format == VK_FORMAT_UNDEFINED) {
		return false;
	}

	if (!cache) {
		cache = znew(*cache);
		cache->vk = vk;
		wlr_addon_init(&cache->addon, &sb->buffer->addons, vk,
			&fx_buf_addon_impl);
		wl_list_append(&vk->buf_caches, &cache->link);
	}
	if (!cache->dmabuf_checked) {
		struct wlr_dmabuf_attributes dmabuf = {0};
		cache->is_dmabuf = wlr_buffer_get_dmabuf(sb->buffer, &dmabuf);
		cache->dmabuf_checked = true;
		if (!cache->is_dmabuf) {
			vk->need_shm_flush = true;
		}
	}
	if (!cache->is_dmabuf) {
		struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(sb);
		if (ss && ss->surface && ss->surface->current.seq != cache->last_seq) {
			cache->last_seq = ss->surface->current.seq;
			vk->need_shm_flush = true;
		}
	}

	if (cache->vk_view == VK_NULL_HANDLE || cache->vk_image != attribs.image
			|| cache->vk_format != attribs.format) {
		if (cache->vk_view != VK_NULL_HANDLE) {
			struct fx_retired_view *rv = znew(*rv);
			rv->view = cache->vk_view;
			retire_view_deferred(vk, rv);
			cache->vk_view = VK_NULL_HANDLE;
		}
		VkImageViewCreateInfo ivci = {
			.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
			.image = attribs.image,
			.viewType = VK_IMAGE_VIEW_TYPE_2D,
			.format = attribs.format,
			.subresourceRange = {
				.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
				.levelCount = 1,
				.layerCount = 1,
			},
		};
		if (vkCreateImageView(vk->device, &ivci, NULL,
				&cache->vk_view) != VK_SUCCESS) {
			return false;
		}
		cache->vk_image = attribs.image;
		cache->vk_format = attribs.format;
	}

	pin_buffer_for_slot(vk, vk->active_slot, sb->buffer);

	*out_view = cache->vk_view;
	*out_layout = attribs.layout;
	if (out_has_alpha) {
		*out_has_alpha = wlr_vk_texture_has_alpha(tex);
	}
	return true;
}

void
fx_vk_draw_scene_buffer(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		struct wlr_scene_buffer *sb, const struct fx_surface_params *p)
{
	if (!sb) {
		return;
	}
	if (sb->WLR_PRIVATE.is_single_pixel_buffer) {
		const uint32_t *c = sb->WLR_PRIVATE.single_pixel_buffer_color;
		float rgba[4] = {
			(float)c[0] / (float)UINT32_MAX,
			(float)c[1] / (float)UINT32_MAX,
			(float)c[2] / (float)UINT32_MAX,
			(float)c[3] / (float)UINT32_MAX,
		};
		fx_vk_draw_solid_rounded(vk, vo, p->rect, &p->clip_rect,
			p->corner_radius, p->opacity * sb->opacity, p->tilt_rad, rgba,
			p->border_width, p->border_color);
		return;
	}

	VkImageView view = VK_NULL_HANDLE;
	VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
	bool has_alpha = true;
	if (!fx_vk_acquire_scene_buffer_view(vk, sb, &view, &layout, &has_alpha)) {
		return;
	}

	struct fx_surface_params sp = *p;
	sp.opacity *= sb->opacity;
	sp.force_opaque = sp.force_opaque || !has_alpha;
	sp.transform = sb->transform;

	if (sb->buffer && sb->buffer->width > 0 && sb->buffer->height > 0
			&& !wlr_fbox_empty(&sb->src_box)) {
		sp.src_uv.x = sb->src_box.x / (double)sb->buffer->width;
		sp.src_uv.y = sb->src_box.y / (double)sb->buffer->height;
		sp.src_uv.width = sb->src_box.width / (double)sb->buffer->width;
		sp.src_uv.height = sb->src_box.height / (double)sb->buffer->height;
	} else {
		sp.src_uv = (struct wlr_fbox){ 0.0, 0.0, 1.0, 1.0 };
	}

	/* Use nearest sampling on exact 1:1 unrotated pixel-aligned text/UI buffers */
	if (sb->buffer && fabsf(sp.tilt_rad) < 0.0001f) {
		double sw = !wlr_fbox_empty(&sb->src_box)
			? sb->src_box.width : (double)sb->buffer->width;
		double sh = !wlr_fbox_empty(&sb->src_box)
			? sb->src_box.height : (double)sb->buffer->height;
		if (sb->transform & WL_OUTPUT_TRANSFORM_90) {
			double tmp = sw;
			sw = sh;
			sh = tmp;
		}
		if (fabs(sp.rect.width - sw) < 0.75 && fabs(sp.rect.height - sh) < 0.75
				&& fabs(sp.rect.x - round(sp.rect.x)) < 0.05
				&& fabs(sp.rect.y - round(sp.rect.y)) < 0.05) {
			sp.nearest_filter = true;
		}
	}

	fx_vk_draw_texture_rounded(vk, vo, view, layout, &sp);
}

static void
flush_wlr_shm_uploads(struct fx_vk_ctx *vk);

static bool
update_cursor_copy(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		VkImage src_img, VkImageLayout src_layout, VkFormat fmt,
		int w, int h)
{
	if (vk->cursor_view != VK_NULL_HANDLE && vk->cursor_src_img == src_img
			&& vk->cursor_fmt == fmt && vk->cursor_w == w
			&& vk->cursor_h == h) {
		return true;
	}

	/* Ensure wlroots has uploaded any pending SHM cursor pixels first */
	flush_wlr_shm_uploads(vk);

	VkImageViewCreateInfo sivci = {
		.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
		.image = src_img,
		.viewType = VK_IMAGE_VIEW_TYPE_2D,
		.format = fmt,
		.subresourceRange = {
			.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
			.levelCount = 1,
			.layerCount = 1,
		},
	};
	VkImageView src_view = VK_NULL_HANDLE;
	if (vkCreateImageView(vk->device, &sivci, NULL, &src_view) != VK_SUCCESS) {
		return false;
	}

	struct fx_vk_image_target target = {0};
	if (!create_image_target(vk, &target, w, h,
			VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
			true)) {
		vkDestroyImageView(vk->device, src_view, NULL);
		return false;
	}

	/* Synchronously render cursor into our owned image via SAMPLED_BIT */
	util_release_completed(vk, /*wait*/ true);
	VkCommandBuffer saved_cmd = vk->cmd;
	VkDescriptorPool saved_pool = vk->desc_pool;
	vk->cmd = vk->cmd_util;
	vk->desc_pool = vk->desc_pool_util;

	vkResetDescriptorPool(vk->device, vk->desc_pool, 0);
	vk->cached_ds = VK_NULL_HANDLE;
	vk->cached_ds_view = VK_NULL_HANDLE;
	vkResetCommandBuffer(vk->cmd, 0);

	VkCommandBufferBeginInfo bi = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vkBeginCommandBuffer(vk->cmd, &bi);

	VkClearValue clear = { .color = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } } };
	VkRenderPassBeginInfo rpbi = {
		.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
		.renderPass = vk->rp_scene_clear,
		.framebuffer = target.fb_clear,
		.renderArea = { { 0, 0 }, { (uint32_t)w, (uint32_t)h } },
		.clearValueCount = 1,
		.pClearValues = &clear,
	};
	vkCmdBeginRenderPass(vk->cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
	set_viewport_scissor(vk->cmd, w, h);

	VkImageLayout sl = (src_layout == VK_IMAGE_LAYOUT_GENERAL)
		? VK_IMAGE_LAYOUT_GENERAL
		: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	VkDescriptorSet ds = alloc_desc_set_ex(vk, vk->sampler_nearest,
		src_view, sl,
		VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED,
		VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED);
	if (ds != VK_NULL_HANDLE) {
		vkCmdBindPipeline(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
			vk->pipe_surface);
		vkCmdBindDescriptorSets(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
			vk->pipe_layout, 0, 1, &ds, 0, NULL);
		struct fx_push_constants pc = {0};
		pc.dst_rect[2] = (float)w;
		pc.dst_rect[3] = (float)h;
		pc.src_uv[2] = 1.0f;
		pc.src_uv[3] = 1.0f;
		pc.xform[0] = (float)w;
		pc.xform[1] = (float)h;
		pc.p0[0] = (float)w;
		pc.p0[1] = (float)h;
		pc.p0[3] = 1.0f;
		vkCmdPushConstants(vk->cmd, vk->pipe_layout,
			VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
			0, sizeof(pc), &pc);
		vkCmdDraw(vk->cmd, 4, 1, 0, 0);
	}
	vkCmdEndRenderPass(vk->cmd);
	cmd_barrier_image(vk->cmd, target.image,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	vkEndCommandBuffer(vk->cmd);

	vkResetFences(vk->device, 1, &vk->fence_util);
	VkSubmitInfo si = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.commandBufferCount = 1,
		.pCommandBuffers = &vk->cmd,
	};
	bool ok = vkQueueSubmit(vk->queue, 1, &si, vk->fence_util) == VK_SUCCESS;
	if (ok) {
		vkWaitForFences(vk->device, 1, &vk->fence_util, VK_TRUE, UINT64_MAX);
	}

	vk->cmd = saved_cmd;
	vk->desc_pool = saved_pool;
	vkDestroyImageView(vk->device, src_view, NULL);
	vkDestroyFramebuffer(vk->device, target.fb_clear, NULL);
	vkDestroyFramebuffer(vk->device, target.fb_load, NULL);

	if (!ok) {
		vkDestroyImageView(vk->device, target.view, NULL);
		vkDestroyImage(vk->device, target.image, NULL);
		vkFreeMemory(vk->device, target.memory, NULL);
		return false;
	}

	if (vk->cursor_view != VK_NULL_HANDLE) {
		struct fx_retired_view *rv = znew(*rv);
		rv->view = vk->cursor_view;
		rv->image = vk->cursor_img;
		rv->mem = vk->cursor_mem;
		wl_list_append(&vk->retired_views[vo->active_slot], &rv->link);
	}
	vk->cursor_src_img = src_img;
	vk->cursor_img = target.image;
	vk->cursor_mem = target.memory;
	vk->cursor_view = target.view;
	vk->cursor_fmt = fmt;
	vk->cursor_w = w;
	vk->cursor_h = h;
	return true;
}

static void
draw_software_cursors(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		struct wlr_output *wo)
{
	struct wlr_output_cursor *cursor;
	wl_list_for_each(cursor, &wo->cursors, link) {
		if (!cursor->enabled || !cursor->visible
				|| cursor == wo->hardware_cursor
				|| !cursor->texture
				|| !wlr_texture_is_vk(cursor->texture)
				|| cursor->width == 0 || cursor->height == 0
				|| cursor->texture->width == 0
				|| cursor->texture->height == 0) {
			continue;
		}
		struct wlr_vk_image_attribs attribs = {0};
		wlr_vk_texture_get_image_attribs(cursor->texture, &attribs);
		if (attribs.image == VK_NULL_HANDLE
				|| attribs.format == VK_FORMAT_UNDEFINED) {
			continue;
		}
		if (!update_cursor_copy(vk, vo, attribs.image, attribs.layout,
				attribs.format, (int)cursor->texture->width,
				(int)cursor->texture->height)) {
			continue;
		}
		struct wlr_fbox src_uv = { 0.0, 0.0, 1.0, 1.0 };
		if (!wlr_fbox_empty(&cursor->src_box)) {
			src_uv.x = cursor->src_box.x / (double)cursor->texture->width;
			src_uv.y = cursor->src_box.y / (double)cursor->texture->height;
			src_uv.width = cursor->src_box.width / (double)cursor->texture->width;
			src_uv.height = cursor->src_box.height / (double)cursor->texture->height;
		}
		struct fx_surface_params sp = {
			.rect = {
				.x = floor(cursor->x - cursor->hotspot_x + 0.5),
				.y = floor(cursor->y - cursor->hotspot_y + 0.5),
				.width = (double)cursor->width,
				.height = (double)cursor->height,
			},
			.src_uv = src_uv,
			.opacity = 1.0f,
			.transform = cursor->transform,
			.nearest_filter = true,
		};
		fx_vk_draw_texture_rounded(vk, vo, vk->cursor_view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &sp);
	}
}

static void
flush_wlr_shm_uploads(struct fx_vk_ctx *vk)
{
	if (!vk || !vk->flush_buf) {
		return;
	}
	struct wlr_render_pass *pass =
		wlr_renderer_begin_buffer_pass(vk->renderer, vk->flush_buf, NULL);
	if (!pass) {
		return;
	}
	wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
		.box = { 0, 0, 1, 1 },
		.color = { 0.0f, 0.0f, 0.0f, 0.0f },
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
	});
	wlr_render_pass_submit(pass);
}

bool
fx_vk_end_frame_and_present(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		struct wlr_scene_output *scene_output,
		struct wlr_output_state *state)
{
	struct wlr_output *wo = scene_output->output;
	uint32_t slot = vo->active_slot;

	if (vo->cur_swap && vo->cur_out_buf) {
		fx_vk_set_clip_rect(vk, vo, NULL);
		draw_software_cursors(vk, vo, wo);
		pause_scene_pass(vk, vo);

		cmd_barrier_image(vk->cmd, vo->cur_swap->img,
			VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			VK_IMAGE_LAYOUT_GENERAL,
			VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			VK_ACCESS_MEMORY_READ_BIT,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

		if (vk->prof_enabled && vk->ts_pool) {
			vkCmdWriteTimestamp(vk->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
				vk->ts_pool, slot * 2 + 1);
		}

		if (vkEndCommandBuffer(vk->cmd) != VK_SUCCESS) {
			vk->in_frame = false;
			wlr_buffer_unlock(vo->cur_out_buf);
			vo->cur_out_buf = NULL;
			vo->cur_swap = NULL;
			return false;
		}

		uint64_t t_pre_shm = vk->prof_enabled ? vk_now_ns() : 0;

		/*
		 * Flush wlroots' Vulkan SHM staging queue (stage.cb) onto vk->queue
		 * ONLY when an SHM buffer was newly uploaded/updated this frame,
		 * avoiding an extra vkQueueSubmit + DRM submit ioctl on pure GPU frames.
		 */
		if (vk->need_shm_flush) {
			flush_wlr_shm_uploads(vk);
			vk->need_shm_flush = false;
		}

		uint64_t t_pre_sub = vk->prof_enabled ? vk_now_ns() : 0;

		vkResetFences(vk->device, 1, &vk->fences[slot]);
		VkSubmitInfo si = {
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			.commandBufferCount = 1,
			.pCommandBuffers = &vk->cmd,
			.signalSemaphoreCount = 1,
			.pSignalSemaphores = &vk->sync_sems[slot],
		};
		VkResult sres = vkQueueSubmit(vk->queue, 1, &si, vk->fences[slot]);
		vk->in_frame = false;
		if (sres != VK_SUCCESS) {
			if (sres == VK_ERROR_DEVICE_LOST) {
				vk->device_lost = true;
			}
			wlr_buffer_unlock(vo->cur_out_buf);
			vo->cur_out_buf = NULL;
			vo->cur_swap = NULL;
			return false;
		}
		if (vk->prof_enabled && vk->ts_pool) {
			vk->slot_ts_written[slot] = true;
		}
		vk->last_submitted_slot = slot;
		vk->frame_slot = (slot + 1) % FX_FRAMES_IN_FLIGHT;
		vk->frame_count++;

		/* Export GPU completion sync_file into out_buf dma_resv for DRM KMS */
		int sync_fd = -1;
		VkSemaphoreGetFdInfoKHR get_fd = {
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
			.semaphore = vk->sync_sems[slot],
			.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
		};
		if (vk->get_sem_fd(vk->device, &get_fd, &sync_fd) == VK_SUCCESS
				&& sync_fd >= 0) {
			struct wlr_dmabuf_attributes dmabuf = {0};
			if (wlr_buffer_get_dmabuf(vo->cur_out_buf, &dmabuf)
					&& dmabuf.n_planes > 0) {
				struct dma_buf_import_sync_file imp = {
					.flags = DMA_BUF_SYNC_WRITE,
					.fd = sync_fd,
				};
				if (ioctl(dmabuf.fd[0], DMA_BUF_IOCTL_IMPORT_SYNC_FILE,
						&imp) != 0) {
					vkWaitForFences(vk->device, 1, &vk->fences[slot],
						VK_TRUE, UINT64_MAX);
				}
			}
			close(sync_fd);
		} else {
			vkWaitForFences(vk->device, 1, &vk->fences[slot],
				VK_TRUE, UINT64_MAX);
		}

		wlr_output_state_set_buffer(state, vo->cur_out_buf);
		wlr_buffer_unlock(vo->cur_out_buf);
		vo->cur_out_buf = NULL;
		vo->cur_swap = NULL;

		pixman_region32_clear(&scene_output->WLR_PRIVATE.pending_commit_damage);

		if (vk->prof_enabled) {
			uint64_t t_end = vk_now_ns();
			double cpu_us = (double)(t_end - vk->prof_frame_start_ns) * 1e-3;
			double shm_us = (double)(t_pre_sub - t_pre_shm) * 1e-3;
			double sub_us = (double)(t_end - t_pre_sub) * 1e-3;
			double rec_us = cpu_us - vk->prof_cur_wait_us - shm_us - sub_us;
			if (rec_us < 0.0) {
				rec_us = 0.0;
			}
			double ft_us = vk->prof_last_present_ns > 0
				? (double)(t_end - vk->prof_last_present_ns) * 1e-3
				: 8333.0;
			vk->prof_last_present_ns = t_end;
			if (vk->prof_n < 256) {
				vk->prof_ft_us[vk->prof_n++] = ft_us;
				if (ft_us > 9500.0) {
					vk->prof_drops++;
				}
				vk->prof_sum_cpu_us += cpu_us;
				vk->prof_sum_wait_us += vk->prof_cur_wait_us;
				vk->prof_sum_rec_us += rec_us;
				vk->prof_sum_shm_us += shm_us;
				vk->prof_sum_sub_us += sub_us;
				vk->prof_sum_blurs += vk->prof_cur_blurs;
				vk->prof_sum_blur_skips += vk->prof_cur_blur_skips;
				vk->prof_sum_sh += vk->prof_cur_sh;
				vk->prof_sum_gl += vk->prof_cur_gl;
				vk->prof_sum_so += vk->prof_cur_so;
				vk->prof_sum_tx += vk->prof_cur_tx;
				vk->prof_sum_descs += vk->prof_cur_descs;
				vk->prof_sum_views += (uint64_t)vk->prof_cur_views;
				vk->prof_sum_cull_b += (uint64_t)vk->prof_cur_cull_b;
				vk->prof_sum_cull_s += (uint64_t)vk->prof_cur_cull_s;
			}
			if (vk->prof_n >= 120
					|| (t_end - vk->prof_window_start_ns) >= 1000000000ULL) {
				prof_flush_report(vk, t_end);
			}
		}
		return true;
	}

	struct fx_vk_export_slot *es = &vo->exports[slot];

	pause_scene_pass(vk, vo);

	if (vo->export_is_dmabuf && vo->export_direct) {
		/* Zero-copy direct path: transition export attachment for wlroots read */
		cmd_barrier_image(vk->cmd, es->img,
			VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			VK_IMAGE_LAYOUT_GENERAL,
			VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
	} else if (vo->export_is_dmabuf) {
		cmd_barrier_image(vk->cmd, vo->scene.image,
			VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT);
		cmd_barrier_image(vk->cmd, es->img,
			VK_IMAGE_LAYOUT_UNDEFINED,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			0, VK_ACCESS_TRANSFER_WRITE_BIT,
			VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT);

		VkImageBlit blit = {
			.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
			.srcOffsets = { { 0, 0, 0 }, { vo->width, vo->height, 1 } },
			.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
			.dstOffsets = { { 0, 0, 0 }, { vo->width, vo->height, 1 } },
		};
		vkCmdBlitImage(vk->cmd,
			vo->scene.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			es->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			1, &blit, VK_FILTER_NEAREST);

		cmd_barrier_image(vk->cmd, es->img,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			VK_IMAGE_LAYOUT_GENERAL,
			VK_ACCESS_TRANSFER_WRITE_BIT,
			VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
	} else {
		cmd_barrier_image(vk->cmd, vo->scene.image,
			VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT);
		VkBufferImageCopy bic = {
			.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
			.imageExtent = { (uint32_t)vo->width, (uint32_t)vo->height, 1 },
		};
		vkCmdCopyImageToBuffer(vk->cmd, vo->scene.image,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vo->staging_buf, 1, &bic);
	}

	if (vkEndCommandBuffer(vk->cmd) != VK_SUCCESS) {
		vk->in_frame = false;
		return false;
	}

	vkResetFences(vk->device, 1, &vk->fences[slot]);
	VkSubmitInfo si = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.commandBufferCount = 1,
		.pCommandBuffers = &vk->cmd,
	};
	VkResult sres = vkQueueSubmit(vk->queue, 1, &si, vk->fences[slot]);
	vk->in_frame = false;
	if (sres != VK_SUCCESS) {
		if (sres == VK_ERROR_DEVICE_LOST) {
			vk->device_lost = true;
		}
		return false;
	}
	vk->last_submitted_slot = slot;
	vk->frame_slot = (slot + 1) % FX_FRAMES_IN_FLIGHT;
	vk->frame_count++;

	/*
	 * On the DMA-BUF path, DO NOT call vkWaitForFences here: wlroots submits
	 * its swapchain blit onto the same graphics queue (vk->queue) right below,
	 * so the GPU pipelines frames back-to-back at full 120Hz with zero CPU stall.
	 */
	struct wlr_texture *present_tex = es->tex;
	struct wlr_texture *tmp_tex = NULL;
	if (!vo->export_is_dmabuf) {
		vkWaitForFences(vk->device, 1, &vk->fences[slot], VK_TRUE, UINT64_MAX);
		tmp_tex = wlr_texture_from_pixels(vk->renderer, DRM_FORMAT_ARGB8888,
			(uint32_t)vo->width * 4, (uint32_t)vo->width,
			(uint32_t)vo->height, vo->staging_map);
		present_tex = tmp_tex;
	}
	if (!present_tex) {
		return false;
	}

	if (!wlr_output_configure_primary_swapchain(wo, state, &wo->swapchain)) {
		if (tmp_tex) {
			wlr_texture_destroy(tmp_tex);
		}
		return false;
	}

	struct wlr_buffer *out_buf = wlr_swapchain_acquire(wo->swapchain);
	if (!out_buf) {
		if (tmp_tex) {
			wlr_texture_destroy(tmp_tex);
		}
		return false;
	}

	struct wlr_render_pass *pass =
		wlr_renderer_begin_buffer_pass(vk->renderer, out_buf, NULL);
	if (!pass) {
		wlr_buffer_unlock(out_buf);
		if (tmp_tex) {
			wlr_texture_destroy(tmp_tex);
		}
		return false;
	}

	/*
	 * 1:1 native-resolution rotation into physical output swapchain with
	 * NEAREST filter (zero subpixel softening on 2560x1600 @ 270deg).
	 */
	wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
		.texture = present_tex,
		.dst_box = { 0, 0, out_buf->width, out_buf->height },
		.transform = wo->transform,
		.filter_mode = WLR_SCALE_FILTER_NEAREST,
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
	});
	wlr_output_add_software_cursors_to_render_pass(wo, pass, NULL);

	bool ok = wlr_render_pass_submit(pass);
	if (tmp_tex) {
		wlr_texture_destroy(tmp_tex);
	}
	if (!ok) {
		wlr_buffer_unlock(out_buf);
		return false;
	}

	wlr_output_state_set_buffer(state, out_buf);
	wlr_buffer_unlock(out_buf);

	/* Keep wlr_scene_output damage state clean so idle outputs sleep at 0% GPU */
	pixman_region32_clear(&scene_output->WLR_PRIVATE.pending_commit_damage);
	return true;
}

static void
snapshot_draw_node(struct fx_vk_ctx *vk, struct wlr_scene_node *node,
		int ox, int oy, int snap_w, int snap_h, float scale)
{
	if (!node || !node->enabled) {
		return;
	}
	int nx = ox + node->x;
	int ny = oy + node->y;

	switch (node->type) {
	case WLR_SCENE_NODE_TREE: {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &tree->children, link) {
			snapshot_draw_node(vk, child, nx, ny, snap_w, snap_h, scale);
		}
		break;
	}
	case WLR_SCENE_NODE_RECT: {
		struct wlr_scene_rect *r = wlr_scene_rect_from_node(node);
		if (r->width <= 0 || r->height <= 0 || r->color[3] <= 0.001f) {
			break;
		}
		VkDescriptorSet ds = vk->solid_desc_set;
		if (ds == VK_NULL_HANDLE) {
			break;
		}
		vkCmdBindPipeline(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
			vk->pipe_surface);
		vkCmdBindDescriptorSets(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
			vk->pipe_layout, 0, 1, &ds, 0, NULL);
		struct fx_push_constants pc = {0};
		pc.dst_rect[0] = (float)nx * scale;
		pc.dst_rect[1] = (float)ny * scale;
		pc.dst_rect[2] = (float)r->width * scale;
		pc.dst_rect[3] = (float)r->height * scale;
		pc.xform[0] = (float)snap_w;
		pc.xform[1] = (float)snap_h;
		pc.p0[0] = pc.dst_rect[2];
		pc.p0[1] = pc.dst_rect[3];
		pc.p0[3] = 1.0f;
		pc.p1[3] = 1.0f;
		/* wlr_scene_rect stores premultiplied RGBA; unpremultiply for straight p4 */
		float a = r->color[3];
		pc.p4[0] = a > 0.0001f ? r->color[0] / a : 0.0f;
		pc.p4[1] = a > 0.0001f ? r->color[1] / a : 0.0f;
		pc.p4[2] = a > 0.0001f ? r->color[2] / a : 0.0f;
		pc.p4[3] = a;
		vkCmdPushConstants(vk->cmd, vk->pipe_layout,
			VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
			0, sizeof(pc), &pc);
		vkCmdDraw(vk->cmd, 4, 1, 0, 0);
		break;
	}
	case WLR_SCENE_NODE_BUFFER: {
		struct wlr_scene_buffer *sb = wlr_scene_buffer_from_node(node);
		int dw = sb->dst_width > 0 ? sb->dst_width
			: (sb->buffer ? sb->buffer->width : 0);
		int dh = sb->dst_height > 0 ? sb->dst_height
			: (sb->buffer ? sb->buffer->height : 0);
		if (dw <= 0 || dh <= 0) {
			break;
		}
		VkImageView iv = VK_NULL_HANDLE;
		VkImageLayout il = VK_IMAGE_LAYOUT_UNDEFINED;
		bool has_alpha = true;
		if (!fx_vk_acquire_scene_buffer_view(vk, sb, &iv, &il, &has_alpha)) {
			break;
		}
		VkImageLayout sl = (il == VK_IMAGE_LAYOUT_GENERAL)
			? VK_IMAGE_LAYOUT_GENERAL
			: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		VkDescriptorSet ds = alloc_desc_set(vk, iv, sl,
			VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED,
			VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED);
		if (ds == VK_NULL_HANDLE) {
			break;
		}
		vkCmdBindPipeline(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
			vk->pipe_surface);
		vkCmdBindDescriptorSets(vk->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
			vk->pipe_layout, 0, 1, &ds, 0, NULL);
		struct fx_push_constants pc = {0};
		pc.dst_rect[0] = (float)nx * scale;
		pc.dst_rect[1] = (float)ny * scale;
		pc.dst_rect[2] = (float)dw * scale;
		pc.dst_rect[3] = (float)dh * scale;
		if (sb->buffer && sb->buffer->width > 0 && sb->buffer->height > 0
				&& !wlr_fbox_empty(&sb->src_box)) {
			double bw = sb->buffer->width;
			double bh = sb->buffer->height;
			pc.src_uv[0] = (float)(sb->src_box.x / bw);
			pc.src_uv[1] = (float)(sb->src_box.y / bh);
			pc.src_uv[2] = (float)((sb->src_box.x + sb->src_box.width) / bw);
			pc.src_uv[3] = (float)((sb->src_box.y + sb->src_box.height) / bh);
		} else {
			pc.src_uv[2] = 1.0f;
			pc.src_uv[3] = 1.0f;
		}
		pc.xform[0] = (float)snap_w;
		pc.xform[1] = (float)snap_h;
		pc.xform[3] = (float)sb->transform;
		pc.p0[0] = pc.dst_rect[2];
		pc.p0[1] = pc.dst_rect[3];
		pc.p0[3] = sb->opacity;
		pc.p1[2] = has_alpha ? 0.0f : 1.0f;
		vkCmdPushConstants(vk->cmd, vk->pipe_layout,
			VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
			0, sizeof(pc), &pc);
		vkCmdDraw(vk->cmd, 4, 1, 0, 0);
		break;
	}
	}
}

struct fx_vk_snapshot *
fx_vk_snapshot_view(struct fx_vk_ctx *vk, struct view *view,
		const struct wlr_box *extents)
{
	if (!vk || !view || !view->scene_tree || !extents
			|| extents->width <= 0 || extents->height <= 0) {
		return NULL;
	}

	float scale = (view->output && view->output->wlr_output)
		? view->output->wlr_output->scale : 1.0f;
	int w = (int)lroundf((float)extents->width * scale);
	int h = (int)lroundf((float)extents->height * scale);
	/* Cap snapshot resolution to keep VRAM small & async capture sub-ms */
	if (w > 960) {
		scale *= 960.0f / (float)w;
		w = (int)lroundf((float)extents->width * scale);
		h = (int)lroundf((float)extents->height * scale);
	}
	if (h > 600) {
		scale *= 600.0f / (float)h;
		w = (int)lroundf((float)extents->width * scale);
		h = (int)lroundf((float)extents->height * scale);
	}
	if (w <= 0 || h <= 0) {
		return NULL;
	}

	struct fx_vk_image_target target = {0};
	if (!create_image_target(vk, &target, w, h,
			VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
			true)) {
		return NULL;
	}

	util_release_completed(vk, /*wait*/ true);

	VkCommandBuffer saved_cmd = vk->cmd;
	VkDescriptorPool saved_pool = vk->desc_pool;
	vk->cmd = vk->cmd_util;
	vk->desc_pool = vk->desc_pool_util;
	vk->pinning_util = true;

	vkResetDescriptorPool(vk->device, vk->desc_pool, 0);
	vk->cached_ds = VK_NULL_HANDLE;
	vk->cached_ds_view = VK_NULL_HANDLE;
	vkResetCommandBuffer(vk->cmd, 0);

	VkCommandBufferBeginInfo bi = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vkBeginCommandBuffer(vk->cmd, &bi);

	VkClearValue clear = { .color = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } } };
	VkRenderPassBeginInfo rpbi = {
		.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
		.renderPass = vk->rp_scene_clear,
		.framebuffer = target.fb_clear,
		.renderArea = { { 0, 0 }, { (uint32_t)w, (uint32_t)h } },
		.clearValueCount = 1,
		.pClearValues = &clear,
	};
	vkCmdBeginRenderPass(vk->cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
	set_viewport_scissor(vk->cmd, w, h);

	int lx = 0, ly = 0;
	wlr_scene_node_coords(&view->scene_tree->node, &lx, &ly);
	int base_ox = lx - extents->x - view->scene_tree->node.x;
	int base_oy = ly - extents->y - view->scene_tree->node.y;
	snapshot_draw_node(vk, &view->scene_tree->node,
		base_ox, base_oy, w, h, scale);

	vkCmdEndRenderPass(vk->cmd);
	cmd_barrier_image(vk->cmd, target.image,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	vkEndCommandBuffer(vk->cmd);

	vk->pinning_util = false;
	vk->cmd = saved_cmd;
	vk->desc_pool = saved_pool;

	if (vk->need_shm_flush) {
		flush_wlr_shm_uploads(vk);
		vk->need_shm_flush = false;
	}

	vkResetFences(vk->device, 1, &vk->fence_util);
	VkSubmitInfo si = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.commandBufferCount = 1,
		.pCommandBuffers = &vk->cmd_util,
	};
	vkQueueSubmit(vk->queue, 1, &si, vk->fence_util);

	/* Defer framebuffer destroy until fence_util signals (zero pipeline stall!) */
	vk->util_retire_fbs[0] = target.fb_clear;
	vk->util_retire_fbs[1] = target.fb_load;

	struct fx_vk_snapshot *snap = znew(*snap);
	snap->image = target.image;
	snap->memory = target.memory;
	snap->view = target.view;
	snap->width = w;
	snap->height = h;
	return snap;
}

struct fx_vk_snapshot *
fx_vk_snapshot_from_cairo(struct fx_vk_ctx *vk, cairo_surface_t *surface)
{
	if (!vk || !surface) {
		return NULL;
	}
	cairo_surface_flush(surface);
	int w = cairo_image_surface_get_width(surface);
	int h = cairo_image_surface_get_height(surface);
	int stride = cairo_image_surface_get_stride(surface);
	unsigned char *data = cairo_image_surface_get_data(surface);
	if (w <= 0 || h <= 0 || !data) {
		return NULL;
	}

	size_t sz = (size_t)w * (size_t)h * 4;
	VkBuffer sbuf = VK_NULL_HANDLE;
	VkDeviceMemory smem = VK_NULL_HANDLE;
	VkBufferCreateInfo bci = {
		.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.size = sz,
		.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	if (vkCreateBuffer(vk->device, &bci, NULL, &sbuf) != VK_SUCCESS) {
		return NULL;
	}
	VkMemoryRequirements sreq = {0};
	vkGetBufferMemoryRequirements(vk->device, sbuf, &sreq);
	uint32_t smt = find_mem_type(vk, sreq.memoryTypeBits,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	if (smt == UINT32_MAX) {
		vkDestroyBuffer(vk->device, sbuf, NULL);
		return NULL;
	}
	VkMemoryAllocateInfo smai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = sreq.size,
		.memoryTypeIndex = smt,
	};
	if (vkAllocateMemory(vk->device, &smai, NULL, &smem) != VK_SUCCESS) {
		vkDestroyBuffer(vk->device, sbuf, NULL);
		return NULL;
	}
	vkBindBufferMemory(vk->device, sbuf, smem, 0);

	void *mapped = NULL;
	if (vkMapMemory(vk->device, smem, 0, sz, 0, &mapped) != VK_SUCCESS) {
		vkFreeMemory(vk->device, smem, NULL);
		vkDestroyBuffer(vk->device, sbuf, NULL);
		return NULL;
	}
	for (int y = 0; y < h; y++) {
		memcpy((unsigned char *)mapped + (size_t)y * (size_t)w * 4,
			data + (size_t)y * (size_t)stride, (size_t)w * 4);
	}
	vkUnmapMemory(vk->device, smem);

	struct fx_vk_image_target target = {0};
	if (!create_image_target(vk, &target, w, h,
			VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
			false)) {
		vkFreeMemory(vk->device, smem, NULL);
		vkDestroyBuffer(vk->device, sbuf, NULL);
		return NULL;
	}

	util_release_completed(vk, /*wait*/ true);
	vkResetCommandBuffer(vk->cmd_util, 0);
	VkCommandBufferBeginInfo bi = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vkBeginCommandBuffer(vk->cmd_util, &bi);
	cmd_barrier_image(vk->cmd_util, target.image,
		VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		0, VK_ACCESS_TRANSFER_WRITE_BIT,
		VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	VkBufferImageCopy bic = {
		.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
		.imageExtent = { (uint32_t)w, (uint32_t)h, 1 },
	};
	vkCmdCopyBufferToImage(vk->cmd_util, sbuf, target.image,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
	cmd_barrier_image(vk->cmd_util, target.image,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	vkEndCommandBuffer(vk->cmd_util);

	vkResetFences(vk->device, 1, &vk->fence_util);
	VkSubmitInfo si = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.commandBufferCount = 1,
		.pCommandBuffers = &vk->cmd_util,
	};
	vkQueueSubmit(vk->queue, 1, &si, vk->fence_util);

	/* Defer staging buffer free until next fence_util check (zero stall!) */
	vk->util_retire_sbuf = sbuf;
	vk->util_retire_smem = smem;

	struct fx_vk_snapshot *snap = znew(*snap);
	snap->image = target.image;
	snap->memory = target.memory;
	snap->view = target.view;
	snap->width = w;
	snap->height = h;
	return snap;
}

void
fx_vk_snapshot_destroy(struct fx_vk_ctx *vk, struct fx_vk_snapshot *snap)
{
	if (!vk || !snap) {
		return;
	}
	if (snap->view != VK_NULL_HANDLE || snap->image != VK_NULL_HANDLE
			|| snap->memory != VK_NULL_HANDLE) {
		struct fx_retired_view *rv = znew(*rv);
		rv->view = snap->view;
		rv->image = snap->image;
		rv->mem = snap->memory;
		retire_view_deferred(vk, rv);
	}
	free(snap);
}

void
fx_vk_output_size(const struct fx_vk_output *vo, int *w, int *h)
{
	*w = vo ? vo->width : 0;
	*h = vo ? vo->height : 0;
}
