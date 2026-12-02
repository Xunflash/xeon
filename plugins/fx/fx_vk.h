/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_FX_VK_H
#define LABWC_FX_VK_H

#include <stdbool.h>
#include <stdint.h>
#include <cairo/cairo.h>
#include <vulkan/vulkan.h>
#include <wayland-server-core.h>
#include <wlr/util/box.h>

struct fx_config;
struct output;
struct view;
struct wlr_allocator;
struct wlr_buffer;
struct wlr_output_state;
struct wlr_renderer;
struct wlr_scene_buffer;
struct wlr_scene_node;
struct wlr_scene_output;
struct wlr_texture;

struct fx_vk_ctx;
struct fx_vk_output;

/* Owned device-local GPU texture (used for window snapshots & Cairo labels) */
struct fx_vk_snapshot {
	VkImage image;
	VkDeviceMemory memory;
	VkImageView view;
	int width;
	int height;
};

struct fx_glass_params {
	struct wlr_fbox rect;      /* upright physical output pixels */
	float corner_radius;       /* physical pixels */
	float opacity;
	float refraction_px;
	float dispersion_px;
	float specular_strength;
	float saturation;
	float thickness_px;
	float noise;
	float tint[4];             /* straight RGBA */
	float rim[4];              /* straight RGB + rim border strength */
	float tilt_rad;
	/* Optional surface-alpha mask (for floating layer-shell panels/docks) */
	VkImageView mask_view;
	VkImageLayout mask_layout;
	struct wlr_fbox mask_uv;
	int mask_transform;
	float mask_alpha_thresh;
};

struct fx_surface_params {
	struct wlr_fbox rect;      /* upright physical output pixels */
	struct wlr_fbox src_uv;    /* normalized 0..1 */
	struct wlr_fbox clip_rect; /* whole-window clip rect in upright physical px */
	float corner_radius;       /* physical pixels */
	float opacity;
	float tilt_rad;
	int transform;             /* enum wl_output_transform */
	bool force_opaque;
	bool nearest_filter;
	float border_width;
	float border_color[4];     /* straight RGBA */
	float tint_amount;
	float tint_color[4];
};

struct fx_shadow_params {
	struct wlr_fbox box;       /* window rect in upright physical px */
	float corner_radius;       /* physical pixels */
	float sigma;               /* physical pixels */
	float offset_y;            /* physical pixels */
	float spread;              /* physical pixels */
	float opacity;
	float tilt_rad;
	float color[4];            /* straight RGBA */
};

struct fx_vk_ctx *fx_vk_create(struct wlr_renderer *renderer,
	struct wlr_allocator *allocator);
void fx_vk_destroy(struct fx_vk_ctx *vk);

/* Output frame lifecycle */
struct fx_vk_output *fx_vk_begin_frame(struct fx_vk_ctx *vk,
	struct output *output, struct wlr_output_state *state,
	const struct fx_config *cfg);
bool fx_vk_end_frame_and_present(struct fx_vk_ctx *vk,
	struct fx_vk_output *vo, struct wlr_scene_output *scene_output,
	struct wlr_output_state *state);
void fx_vk_destroy_output(struct fx_vk_ctx *vk, struct output *output);

/* Drawing operations (only valid between begin_frame and end_frame) */
void fx_vk_set_clip_rect(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
	const struct wlr_box *rect);
bool fx_vk_output_has_valid_blur(const struct fx_vk_output *vo);
bool fx_vk_output_has_blur_this_frame(const struct fx_vk_output *vo);
void fx_vk_mark_backdrop_blur_reused(struct fx_vk_output *vo);
void fx_vk_ensure_backdrop_blur(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
	int passes, float offset);
void fx_vk_ensure_backdrop_blur_rect(struct fx_vk_ctx *vk,
	struct fx_vk_output *vo, int passes, float offset,
	const struct wlr_fbox *rect);
void fx_vk_draw_shadow(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
	const struct fx_shadow_params *p);
void fx_vk_draw_liquid_glass(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
	const struct fx_glass_params *p);
void fx_vk_draw_solid_rounded(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
	struct wlr_fbox rect, const struct wlr_fbox *clip_rect,
	float corner_radius, float opacity, float tilt_rad,
	const float color[4], float border_width, const float border_color[4]);
void fx_vk_draw_texture_rounded(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
	VkImageView view, VkImageLayout layout,
	const struct fx_surface_params *p);
void fx_vk_draw_scene_buffer(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
	struct wlr_scene_buffer *sb, const struct fx_surface_params *p);

/* Helper to resolve a wlr_scene_buffer to a VkImageView (for mask or draw) */
bool fx_vk_acquire_scene_buffer_view(struct fx_vk_ctx *vk,
	struct wlr_scene_buffer *sb, VkImageView *out_view,
	VkImageLayout *out_layout, bool *out_has_alpha);

/* Snapshots & Cairo texture uploads */
struct fx_vk_snapshot *fx_vk_snapshot_view(struct fx_vk_ctx *vk,
	struct view *view, const struct wlr_box *extents);
struct fx_vk_snapshot *fx_vk_snapshot_from_cairo(struct fx_vk_ctx *vk,
	cairo_surface_t *surface);
void fx_vk_snapshot_destroy(struct fx_vk_ctx *vk,
	struct fx_vk_snapshot *snap);

/* Query upright physical dimensions of current frame */
void fx_vk_output_size(const struct fx_vk_output *vo, int *w, int *h);

/* Optional env-gated profiling counters (XEON_FX_PROFILE=1) */
void fx_vk_prof_views(struct fx_vk_ctx *vk, int total, int cull_body,
	int cull_shadow);

#endif /* LABWC_FX_VK_H */
