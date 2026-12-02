// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>
#include "common/list.h"
#include "common/mem.h"
#include "config/rcxml.h"
#include "fx_anim.h"
#include "fx_config.h"
#include "fx_switcher.h"
#include "fx_vk.h"
#include "labwc.h"
#include "layers.h"
#include "node.h"
#include "output.h"
#include "plugin.h"
#include "ssd.h"
#include "view.h"
#include "workspaces.h"

struct fx_plugin {
	struct lab_plugin_host host;
	struct fx_config cfg;
	struct fx_vk_ctx *vk;
	struct fx_anim_state anim;
	struct fx_switcher_state switcher;
	bool saved_direct_scanout;
};

static bool
node_has_transparency(struct fx_vk_ctx *vk, struct wlr_scene_node *node)
{
	if (!node || !node->enabled) {
		return false;
	}
	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &tree->children, link) {
			if (node_has_transparency(vk, child)) {
				return true;
			}
		}
		return false;
	}
	if (node->type == WLR_SCENE_NODE_BUFFER) {
		struct wlr_scene_buffer *sb = wlr_scene_buffer_from_node(node);
		if (sb->opacity < 0.995f) {
			return true;
		}
		VkImageView iv = VK_NULL_HANDLE;
		VkImageLayout il = VK_IMAGE_LAYOUT_UNDEFINED;
		bool has_alpha = false;
		if (fx_vk_acquire_scene_buffer_view(vk, sb, &iv, &il, &has_alpha)
				&& has_alpha) {
			int w = sb->dst_width > 0 ? sb->dst_width
				: (sb->buffer ? sb->buffer->width : 0);
			int h = sb->dst_height > 0 ? sb->dst_height
				: (sb->buffer ? sb->buffer->height : 0);
			if (w > 0 && h > 0) {
				pixman_box32_t *ext =
					pixman_region32_extents(&sb->opaque_region);
				int ow = ext->x2 - ext->x1;
				int oh = ext->y2 - ext->y1;
				/*
				 * CSD / rounded-corner opaque apps (Electron, Chrome,
				 * GTK4, Qt6) inset opaque_region by corner/shadow margins.
				 * Treat >=85% opaque interior as opaque to avoid wasted
				 * fullscreen blur & overdraw behind opaque windows.
				 */
				bool mostly_opaque = !pixman_region32_empty(&sb->opaque_region)
					&& ow >= (int)(w * 0.85f) && oh >= (int)(h * 0.85f);
				if (!mostly_opaque) {
					return true;
				}
			}
		}
	}
	return false;
}

static bool
view_has_transparency(struct fx_vk_ctx *vk, struct view *view)
{
	if (!view || !view->content_tree) {
		return false;
	}
	return node_has_transparency(vk, &view->content_tree->node);
}

static void
render_generic_tree(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		struct wlr_scene_node *node, int ox, int oy,
		const struct wlr_box *out_box, float scale,
		float corner_radius, float opacity, bool force_opaque)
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
			render_generic_tree(vk, vo, child, nx, ny, out_box,
				scale, corner_radius, opacity, force_opaque);
		}
		break;
	}
	case WLR_SCENE_NODE_RECT: {
		struct wlr_scene_rect *r = wlr_scene_rect_from_node(node);
		if (r->width <= 0 || r->height <= 0 || r->color[3] <= 0.001f) {
			break;
		}
		float a = r->color[3];
		float col[4] = {
			a > 0.0001f ? r->color[0] / a : 0.0f,
			a > 0.0001f ? r->color[1] / a : 0.0f,
			a > 0.0001f ? r->color[2] / a : 0.0f,
			force_opaque ? 1.0f : a,
		};
		double x1 = floor((nx - out_box->x) * scale + 0.5);
		double y1 = floor((ny - out_box->y) * scale + 0.5);
		double x2 = floor((nx + r->width - out_box->x) * scale + 0.5);
		double y2 = floor((ny + r->height - out_box->y) * scale + 0.5);
		struct wlr_fbox rect = {
			.x = x1,
			.y = y1,
			.width = fmax(x2 - x1, 1.0),
			.height = fmax(y2 - y1, 1.0),
		};
		fx_vk_draw_solid_rounded(vk, vo, rect, NULL, corner_radius,
			opacity, 0.0f, col, 0.0f, NULL);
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
		double x1 = floor((nx - out_box->x) * scale + 0.5);
		double y1 = floor((ny - out_box->y) * scale + 0.5);
		double x2 = floor((nx + dw - out_box->x) * scale + 0.5);
		double y2 = floor((ny + dh - out_box->y) * scale + 0.5);
		struct fx_surface_params sp = {
			.rect = {
				.x = x1,
				.y = y1,
				.width = fmax(x2 - x1, 1.0),
				.height = fmax(y2 - y1, 1.0),
			},
			.corner_radius = corner_radius,
			.opacity = opacity,
			.force_opaque = force_opaque,
		};
		fx_vk_draw_scene_buffer(vk, vo, sb, &sp);
		break;
	}
	}
}

/* Rigidly map a sub-rect into vis_phys, rotating its center around vis_phys when tilted */
static void
map_sub_rect_rigid(const struct wlr_fbox *vis_phys,
		const struct wlr_box *base_ext, int nx, int ny, int w, int h,
		float tilt_rad, struct wlr_fbox *out_rect,
		struct wlr_fbox *out_clip)
{
	double sx = vis_phys->width / fmax((double)base_ext->width, 1.0);
	double sy = vis_phys->height / fmax((double)base_ext->height, 1.0);

	out_rect->x = vis_phys->x + (nx - base_ext->x) * sx;
	out_rect->y = vis_phys->y + (ny - base_ext->y) * sy;
	out_rect->width = w * sx;
	out_rect->height = h * sy;
	*out_clip = *vis_phys;

	if (fabsf(tilt_rad) > 0.0001f) {
		double wcx = vis_phys->x + vis_phys->width * 0.5;
		double wcy = vis_phys->y + vis_phys->height * 0.5;
		double scx = out_rect->x + out_rect->width * 0.5;
		double scy = out_rect->y + out_rect->height * 0.5;
		double dx = scx - wcx;
		double dy = scy - wcy;
		double c = cos((double)tilt_rad);
		double s = sin((double)tilt_rad);
		double shift_x = (dx * c - dy * s) - dx;
		double shift_y = (dx * s + dy * c) - dy;
		out_rect->x += shift_x;
		out_rect->y += shift_y;
		out_clip->x += shift_x;
		out_clip->y += shift_y;
	} else {
		/* Snap stationary sub-rects to integer physical pixels for sharp text */
		double x1 = floor(out_rect->x + 0.5);
		double y1 = floor(out_rect->y + 0.5);
		double x2 = floor(out_rect->x + out_rect->width + 0.5);
		double y2 = floor(out_rect->y + out_rect->height + 0.5);
		out_rect->x = x1;
		out_rect->y = y1;
		out_rect->width = fmax(x2 - x1, 1.0);
		out_rect->height = fmax(y2 - y1, 1.0);
	}
}

/* Recursively draw a view's scene tree mapped into its animated visual box */
static void
render_view_tree_mapped(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		struct wlr_scene_node *node, int ox, int oy,
		const struct wlr_box *base_ext, const struct wlr_fbox *vis_phys,
		float corner_radius, float opacity, float tilt_rad)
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
			render_view_tree_mapped(vk, vo, child, nx, ny, base_ext,
				vis_phys, corner_radius, opacity, tilt_rad);
		}
		break;
	}
	case WLR_SCENE_NODE_RECT: {
		struct wlr_scene_rect *r = wlr_scene_rect_from_node(node);
		if (r->width <= 0 || r->height <= 0 || r->color[3] <= 0.001f) {
			break;
		}
		float a = r->color[3];
		float col[4] = {
			a > 0.0001f ? r->color[0] / a : 0.0f,
			a > 0.0001f ? r->color[1] / a : 0.0f,
			a > 0.0001f ? r->color[2] / a : 0.0f,
			a,
		};
		struct wlr_fbox rect, clip;
		map_sub_rect_rigid(vis_phys, base_ext, nx, ny,
			r->width, r->height, tilt_rad, &rect, &clip);
		/* Clip SSD/rect pieces against the unified window rounded-rect! */
		fx_vk_draw_solid_rounded(vk, vo, rect,
			corner_radius > 0.0f ? &clip : NULL,
			corner_radius, opacity, tilt_rad, col, 0.0f, NULL);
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
		struct wlr_fbox rect, clip;
		map_sub_rect_rigid(vis_phys, base_ext, nx, ny,
			dw, dh, tilt_rad, &rect, &clip);
		struct fx_surface_params sp = {
			.rect = rect,
			.clip_rect = corner_radius > 0.0f
				? clip : (struct wlr_fbox){0},
			.corner_radius = corner_radius,
			.opacity = opacity,
			.tilt_rad = tilt_rad,
		};
		fx_vk_draw_scene_buffer(vk, vo, sb, &sp);
		break;
	}
	}
}

static void
render_snap_preview_box(struct fx_plugin *fx, struct fx_vk_output *vo,
		struct output *output, const struct wlr_box *out_box, float scale)
{
	struct fx_snap_overlay *s = &fx->anim.snap;
	if (!s->visible || s->output != output || s->opacity.val <= 0.005f) {
		return;
	}

	double cx = (s->x.val - out_box->x + s->w.val * 0.5) * scale;
	double cy = (s->y.val - out_box->y + s->h.val * 0.5) * scale;
	double bw = s->w.val * s->scale.val * scale;
	double bh = s->h.val * s->scale.val * scale;
	double inset = 6.0 * scale;
	struct wlr_fbox rect = {
		.x = cx - bw * 0.5 + inset,
		.y = cy - bh * 0.5 + inset,
		.width = fmax(bw - inset * 2.0, 4.0),
		.height = fmax(bh - inset * 2.0, 4.0),
	};
	float radius = (float)(fx->cfg.corner_radius + 4) * scale;

	if (fx->cfg.blur_enabled) {
		if (!fx_vk_output_has_blur_this_frame(vo)) {
			fx_vk_ensure_backdrop_blur_rect(fx->vk, vo, fx->cfg.blur_passes,
				fx->cfg.blur_offset, &rect);
		}
		struct fx_glass_params gp = {
			.rect = rect,
			.corner_radius = radius,
			.opacity = s->opacity.val,
			.refraction_px = (fx->cfg.liquid_glass
				? fx->cfg.glass_refraction * 1.15f : 0.0f) * scale,
			.dispersion_px = (fx->cfg.liquid_glass
				? fx->cfg.glass_dispersion * 1.2f : 0.0f) * scale,
			.specular_strength = fx->cfg.glass_specular * 1.35f,
			.saturation = fx->cfg.glass_saturation,
			.thickness_px = fx->cfg.glass_thickness * 1.15f * scale,
			.noise = fx->cfg.glass_noise,
			.tint = {
				fx->cfg.snap_preview_tint[0],
				fx->cfg.snap_preview_tint[1],
				fx->cfg.snap_preview_tint[2],
				fx->cfg.snap_preview_tint[3],
			},
			.rim = {
				fx->cfg.snap_preview_rim[0],
				fx->cfg.snap_preview_rim[1],
				fx->cfg.snap_preview_rim[2],
				fx->cfg.snap_preview_rim[3],
			},
		};
		fx_vk_draw_liquid_glass(fx->vk, vo, &gp);
	} else {
		fx_vk_draw_solid_rounded(fx->vk, vo, rect, NULL, radius,
			s->opacity.val, 0.0f, fx->cfg.snap_preview_tint,
			2.0f * scale, fx->cfg.snap_preview_rim);
	}
}

static void
render_layer_node_blur(struct fx_plugin *fx, struct fx_vk_output *vo,
		struct wlr_scene_node *node, int ox, int oy,
		const struct wlr_box *out_box, float scale)
{
	if (!node || !node->enabled) {
		return;
	}
	int nx = ox + node->x;
	int ny = oy + node->y;

	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &tree->children, link) {
			render_layer_node_blur(fx, vo, child, nx, ny, out_box, scale);
		}
		return;
	}
	if (node->type != WLR_SCENE_NODE_BUFFER) {
		return;
	}

	struct wlr_scene_buffer *sb = wlr_scene_buffer_from_node(node);
	int dw = sb->dst_width > 0 ? sb->dst_width
		: (sb->buffer ? sb->buffer->width : 0);
	int dh = sb->dst_height > 0 ? sb->dst_height
		: (sb->buffer ? sb->buffer->height : 0);
	if (dw <= 0 || dh <= 0) {
		return;
	}

	VkImageView mask_v = VK_NULL_HANDLE;
	VkImageLayout mask_l = VK_IMAGE_LAYOUT_UNDEFINED;
	bool has_alpha = false;
	if (!fx_vk_acquire_scene_buffer_view(fx->vk, sb,
			&mask_v, &mask_l, &has_alpha) || !has_alpha) {
		return;
	}

	/* Skip mostly-opaque layer surfaces */
	pixman_box32_t *ext = pixman_region32_extents(&sb->opaque_region);
	int ow = ext->x2 - ext->x1;
	int oh = ext->y2 - ext->y1;
	if (!pixman_region32_empty(&sb->opaque_region)
			&& ow >= (int)(dw * 0.90f) && oh >= (int)(dh * 0.90f)) {
		return;
	}

	double x1 = floor((nx - out_box->x) * scale + 0.5);
	double y1 = floor((ny - out_box->y) * scale + 0.5);
	double x2 = floor((nx + dw - out_box->x) * scale + 0.5);
	double y2 = floor((ny + dh - out_box->y) * scale + 0.5);
	struct wlr_fbox rect = {
		.x = x1,
		.y = y1,
		.width = fmax(x2 - x1, 1.0),
		.height = fmax(y2 - y1, 1.0),
	};

	fx_vk_ensure_backdrop_blur_rect(fx->vk, vo,
		fx->cfg.blur_passes, fx->cfg.blur_offset, &rect);

	struct wlr_fbox mask_uv = { 0.0, 0.0, 1.0, 1.0 };
	if (sb->buffer && sb->buffer->width > 0 && sb->buffer->height > 0
			&& !wlr_fbox_empty(&sb->src_box)) {
		mask_uv.x = sb->src_box.x / (double)sb->buffer->width;
		mask_uv.y = sb->src_box.y / (double)sb->buffer->height;
		mask_uv.width = sb->src_box.width / (double)sb->buffer->width;
		mask_uv.height = sb->src_box.height / (double)sb->buffer->height;
	}

	struct fx_glass_params gp = {
		.rect = rect,
		.corner_radius = 0.0f, /* masked accurately by surface alpha */
		.opacity = sb->opacity,
		.refraction_px = (fx->cfg.liquid_glass
			? fx->cfg.glass_refraction * 0.45f : 0.0f) * scale,
		.dispersion_px = (fx->cfg.liquid_glass
			? fx->cfg.glass_dispersion * 0.45f : 0.0f) * scale,
		.specular_strength = fx->cfg.liquid_glass
			? fx->cfg.glass_specular * 0.45f : 0.0f,
		.saturation = fx->cfg.glass_saturation,
		.thickness_px = fx->cfg.glass_thickness * 0.7f * scale,
		.noise = fx->cfg.glass_noise,
		.tint = {
			fx->cfg.glass_tint[0],
			fx->cfg.glass_tint[1],
			fx->cfg.glass_tint[2],
			fx->cfg.glass_tint[3] * 0.45f,
		},
		.rim = {
			fx->cfg.glass_rim[0],
			fx->cfg.glass_rim[1],
			fx->cfg.glass_rim[2],
			0.0f,
		},
		.mask_view = mask_v,
		.mask_layout = (mask_l == VK_IMAGE_LAYOUT_GENERAL)
			? VK_IMAGE_LAYOUT_GENERAL
			: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		.mask_uv = mask_uv,
		.mask_transform = sb->transform,
		.mask_alpha_thresh = fx->cfg.blur_alpha_threshold,
	};
	fx_vk_draw_liquid_glass(fx->vk, vo, &gp);
}

static void
render_layer_tree_with_fx(struct fx_plugin *fx, struct fx_vk_output *vo,
		struct wlr_scene_tree *layer_tree, const struct wlr_box *out_box,
		float scale, bool allow_blur)
{
	if (!layer_tree || !layer_tree->node.enabled) {
		return;
	}

	int base_x = 0, base_y = 0;
	wlr_scene_node_coords(&layer_tree->node, &base_x, &base_y);

	/*
	 * Pass 1: Draw all alpha-masked glass backdrops for this layer together so
	 * sibling panels/docks/widgets (DMS bar + dock + OSD) share a single blur
	 * capture instead of triggering redundant full-screen blur rebuilds.
	 */
	if (allow_blur && fx->cfg.blur_enabled && fx->cfg.blur_layers) {
		struct wlr_scene_node *child;
		wl_list_for_each(child, &layer_tree->children, link) {
			if (!child->enabled) {
				continue;
			}
			bool excluded = false;
			if (child->data) {
				struct node_descriptor *desc = child->data;
				if (desc->type == LAB_NODE_LAYER_SURFACE && desc->data) {
					struct lab_layer_surface *ls = desc->data;
					if (ls->scene_layer_surface
							&& ls->scene_layer_surface->layer_surface) {
						struct wlr_layer_surface_v1 *wlr_ls =
							ls->scene_layer_surface->layer_surface;
						excluded = fx_config_layer_excluded(&fx->cfg,
							wlr_ls->namespace);
					}
				}
			}
			if (!excluded) {
				render_layer_node_blur(fx, vo, child, base_x, base_y,
					out_box, scale);
			}
		}
	}

	/* Pass 2: Draw all foreground layer surface pixels */
	struct wlr_scene_node *child;
	wl_list_for_each(child, &layer_tree->children, link) {
		if (!child->enabled) {
			continue;
		}
		render_generic_tree(fx->vk, vo, child, base_x, base_y, out_box,
			scale, 0.0f, 1.0f, !allow_blur);
	}
}

#define FX_MAX_WS_ITEMS 64
#define FX_MAX_VIS_RECTS 6

struct fx_ws_item {
	struct wlr_scene_node *node;
	struct view *view;
	struct wlr_box base_ext;
	struct wlr_fbox vis_phys;
	float opacity;
	float tilt_rad;
	float shadow_boost;
	float corner_radius;
	bool want_shadow;
	bool want_blur;
	bool allow_blur_rebuild;
	bool is_opaque;
	bool skip_shadow;
	bool skip_body;
	bool vis_clipped;
	int n_vis_rects;
	struct wlr_box vis_rects[FX_MAX_VIS_RECTS];
	bool sh_clipped;
	int n_sh_rects;
	struct wlr_box sh_rects[FX_MAX_VIS_RECTS];
};

static bool
prepare_ws_view(struct fx_plugin *fx, struct fx_vk_output *vo,
		struct view *view, const struct wlr_box *out_box, float scale,
		struct fx_ws_item *item)
{
	if (!view || !view->scene_tree || !view->scene_tree->node.enabled) {
		return false;
	}
	struct wlr_box base_ext = ssd_max_extents(view);
	if (base_ext.width <= 0 || base_ext.height <= 0) {
		base_ext = view->current;
	}
	if (base_ext.width <= 0 || base_ext.height <= 0) {
		return false;
	}

	struct wlr_fbox vis_log = {0};
	float opacity = 1.0f;
	float tilt_rad = 0.0f;
	float shadow_boost = 0.0f;
	fx_anim_eval_view(&fx->anim, view, &base_ext, &vis_log,
		&opacity, &tilt_rad, &shadow_boost);

	struct wlr_fbox vis_phys = {
		.x = (vis_log.x - out_box->x) * scale,
		.y = (vis_log.y - out_box->y) * scale,
		.width = vis_log.width * scale,
		.height = vis_log.height * scale,
	};

	/* Skip views completely outside this output */
	int phys_w = 0, phys_h = 0;
	fx_vk_output_size(vo, &phys_w, &phys_h);
	if (vis_phys.x + vis_phys.width < -64 || vis_phys.x > phys_w + 64
			|| vis_phys.y + vis_phys.height < -64
			|| vis_phys.y > phys_h + 64) {
		return false;
	}

	bool is_max = (view->maximized != VIEW_AXIS_NONE);
	bool want_round = !view->fullscreen
		&& (!is_max || fx->cfg.round_maximized)
		&& (view->ssd_mode != LAB_SSD_MODE_NONE || fx->cfg.round_csd);
	bool has_alpha_bg = !fx_config_window_excluded(&fx->cfg, view->app_id)
		&& view_has_transparency(fx->vk, view);

	memset(item, 0, sizeof(*item));
	item->view = view;
	item->base_ext = base_ext;
	item->vis_phys = vis_phys;
	item->opacity = opacity;
	item->tilt_rad = tilt_rad;
	item->shadow_boost = shadow_boost;
	item->corner_radius = want_round ? (float)fx->cfg.corner_radius * scale : 0.0f;
	item->want_shadow = fx->cfg.shadows_enabled && !view->fullscreen && !is_max;
	item->want_blur = fx->cfg.blur_enabled && fx->cfg.blur_windows
		&& !view->fullscreen && has_alpha_bg;
	item->allow_blur_rebuild = true;
	item->is_opaque = opacity >= 0.995f && fabsf(tilt_rad) < 0.001f
		&& !has_alpha_bg;
	return true;
}

static void
render_prepared_view_body(struct fx_plugin *fx, struct fx_vk_output *vo,
		const struct fx_ws_item *item, float scale)
{
	struct view *view = item->view;
	bool is_max = (view->maximized != VIEW_AXIS_NONE);
	bool is_active = (view == server.active_view);
	float radius = item->corner_radius;

	/* 2. Liquid Glass behind translucent windows */
	if (item->want_blur) {
		struct fx_glass_params gp = {
			.rect = item->vis_phys,
			.corner_radius = radius,
			.opacity = item->opacity,
			.refraction_px = (fx->cfg.liquid_glass
				? fx->cfg.glass_refraction : 0.0f) * scale,
			.dispersion_px = (fx->cfg.liquid_glass
				? fx->cfg.glass_dispersion : 0.0f) * scale,
			.specular_strength = fx->cfg.liquid_glass
				? fx->cfg.glass_specular * (is_active ? 1.1f : 0.75f) : 0.0f,
			.saturation = fx->cfg.glass_saturation,
			.thickness_px = fx->cfg.glass_thickness * scale,
			.noise = fx->cfg.glass_noise,
			.tint = {
				fx->cfg.glass_tint[0],
				fx->cfg.glass_tint[1],
				fx->cfg.glass_tint[2],
				fx->cfg.glass_tint[3],
			},
			.rim = {
				fx->cfg.glass_rim[0],
				fx->cfg.glass_rim[1],
				fx->cfg.glass_rim[2],
				fx->cfg.glass_rim[3] * (is_active ? 1.15f : 0.65f),
			},
			.tilt_rad = item->tilt_rad,
		};
		fx_vk_draw_liquid_glass(fx->vk, vo, &gp);
	}

	/* 3. Render window SSD + client content with unified rounded-corner clip */
	int vlx = 0, vly = 0;
	wlr_scene_node_coords(&view->scene_tree->node, &vlx, &vly);
	int base_ox = vlx - view->scene_tree->node.x;
	int base_oy = vly - view->scene_tree->node.y;
	render_view_tree_mapped(fx->vk, vo, &view->scene_tree->node,
		base_ox, base_oy, &item->base_ext, &item->vis_phys,
		radius, item->opacity, item->tilt_rad);

	/* 4. Subtle anti-aliased hairline glass border around floating windows */
	if (fx->cfg.border_width > 0.05f && !view->fullscreen && !is_max) {
		float clear_col[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		fx_vk_draw_solid_rounded(fx->vk, vo, item->vis_phys, NULL, radius,
			item->opacity, item->tilt_rad, clear_col,
			fx->cfg.border_width * scale,
			is_active ? fx->cfg.active_border_color
				: fx->cfg.inactive_border_color);
	}
}

static void
render_prepared_view(struct fx_plugin *fx, struct fx_vk_output *vo,
		const struct fx_ws_item *item, float scale)
{
	struct view *view = item->view;
	if (!view || (item->skip_shadow && item->skip_body)) {
		return;
	}

	bool is_active = (view == server.active_view);
	float radius = item->corner_radius;

	/* 1. Soft Gaussian drop shadow (elevated dynamically while dragging!) */
	if (item->want_shadow && !item->skip_shadow) {
		struct fx_shadow_params sh = {
			.box = item->vis_phys,
			.corner_radius = radius,
			.sigma = (fx->cfg.shadow_sigma + 10.0f * item->shadow_boost
				+ (is_active ? 4.0f : 0.0f)) * scale,
			.offset_y = (fx->cfg.shadow_offset_y
				+ 8.0f * item->shadow_boost) * scale,
			.spread = (1.0f + 2.0f * item->shadow_boost) * scale,
			.opacity = item->opacity * fx->cfg.shadow_opacity
				* (is_active ? 1.12f : 0.78f)
				* (1.0f + 0.25f * item->shadow_boost),
			.tilt_rad = item->tilt_rad,
			.color = { 0.0f, 0.0f, 0.0f, 1.0f },
		};
		if (item->sh_clipped && item->n_sh_rects > 0) {
			for (int r = 0; r < item->n_sh_rects; r++) {
				fx_vk_set_clip_rect(fx->vk, vo, &item->sh_rects[r]);
				fx_vk_draw_shadow(fx->vk, vo, &sh);
			}
			fx_vk_set_clip_rect(fx->vk, vo, NULL);
		} else {
			fx_vk_draw_shadow(fx->vk, vo, &sh);
		}
	}

	if (item->skip_body) {
		return;
	}

	if (item->want_blur) {
		if (item->allow_blur_rebuild || !fx_vk_output_has_valid_blur(vo)) {
			fx_vk_ensure_backdrop_blur_rect(fx->vk, vo,
				fx->cfg.blur_passes, fx->cfg.blur_offset,
				&item->vis_phys);
		}
	}

	if (item->vis_clipped && item->n_vis_rects > 0) {
		for (int r = 0; r < item->n_vis_rects; r++) {
			fx_vk_set_clip_rect(fx->vk, vo, &item->vis_rects[r]);
			render_prepared_view_body(fx, vo, item, scale);
		}
		fx_vk_set_clip_rect(fx->vk, vo, NULL);
	} else {
		render_prepared_view_body(fx, vo, item, scale);
	}
}

static void
render_one_view(struct fx_plugin *fx, struct fx_vk_output *vo,
		struct view *view, const struct wlr_box *out_box, float scale)
{
	struct fx_ws_item item;
	if (prepare_ws_view(fx, vo, view, out_box, scale, &item)) {
		render_prepared_view(fx, vo, &item, scale);
	}
}

static void
collect_workspace_items(struct fx_plugin *fx, struct fx_vk_output *vo,
		const struct wlr_box *out_box, float scale,
		struct wlr_scene_node *node, struct fx_ws_item *items,
		int *count, bool *overflow)
{
	if (!node || !node->enabled || *overflow) {
		return;
	}

	if (node->data) {
		struct node_descriptor *desc = node->data;
		if (desc->type == LAB_NODE_VIEW && desc->view) {
			struct fx_ws_item tmp;
			if (!prepare_ws_view(fx, vo, desc->view, out_box, scale, &tmp)) {
				return;
			}
			if (*count >= FX_MAX_WS_ITEMS) {
				*overflow = true;
				return;
			}
			items[(*count)++] = tmp;
			return;
		}
	}

	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &tree->children, link) {
			collect_workspace_items(fx, vo, out_box, scale, child,
				items, count, overflow);
			if (*overflow) {
				return;
			}
		}
		return;
	}

	if (*count >= FX_MAX_WS_ITEMS) {
		*overflow = true;
		return;
	}
	memset(&items[*count], 0, sizeof(items[*count]));
	items[*count].node = node;
	(*count)++;
}

static void
clamp_pixman_box(pixman_box32_t *b, int max_w, int max_h)
{
	if (b->x1 < 0) {
		b->x1 = 0;
	}
	if (b->y1 < 0) {
		b->y1 = 0;
	}
	if (b->x2 > max_w) {
		b->x2 = max_w;
	}
	if (b->y2 > max_h) {
		b->y2 = max_h;
	}
}

static void
render_workspace_node(struct fx_plugin *fx, struct fx_vk_output *vo,
		struct output *output, const struct wlr_box *out_box,
		float scale, struct wlr_scene_node *node, bool *snap_drawn)
{
	if (!node || !node->enabled) {
		return;
	}

	if (node->data) {
		struct node_descriptor *desc = node->data;
		if (desc->type == LAB_NODE_VIEW && desc->view) {
			struct view *view = desc->view;
			if (!rc.snap_overlay_on_top && !*snap_drawn
					&& view == server.grabbed_view) {
				render_snap_preview_box(fx, vo, output, out_box, scale);
				*snap_drawn = true;
			}
			render_one_view(fx, vo, view, out_box, scale);
			return;
		}
	}

	if (node->type == WLR_SCENE_NODE_TREE) {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &tree->children, link) {
			render_workspace_node(fx, vo, output, out_box, scale,
				child, snap_drawn);
		}
		return;
	}

	int lx = 0, ly = 0;
	wlr_scene_node_coords(node, &lx, &ly);
	render_generic_tree(fx->vk, vo, node,
		lx - node->x, ly - node->y, out_box, scale, 0.0f, 1.0f, false);
}

static void
compute_visible_subrects(const pixman_box32_t *full_box,
		pixman_region32_t *occluded, bool *skip_out, bool *clipped_out,
		int *n_rects_out, struct wlr_box rects_out[FX_MAX_VIS_RECTS])
{
	*skip_out = false;
	*clipped_out = false;
	*n_rects_out = 0;
	if (full_box->x2 <= full_box->x1 || full_box->y2 <= full_box->y1) {
		*skip_out = true;
		return;
	}
	pixman_region_overlap_t ov = pixman_region32_contains_rectangle(
		occluded, (pixman_box32_t *)full_box);
	if (ov == PIXMAN_REGION_IN) {
		*skip_out = true;
		return;
	}
	if (ov == PIXMAN_REGION_OUT) {
		return;
	}

	pixman_region32_t vis;
	pixman_region32_init_rect(&vis, full_box->x1, full_box->y1,
		full_box->x2 - full_box->x1, full_box->y2 - full_box->y1);
	pixman_region32_subtract(&vis, &vis, occluded);
	int n = 0;
	pixman_box32_t *boxes = pixman_region32_rectangles(&vis, &n);
	if (n <= 0) {
		*skip_out = true;
	} else if (n <= FX_MAX_VIS_RECTS) {
		*clipped_out = true;
		*n_rects_out = n;
		for (int i = 0; i < n; i++) {
			rects_out[i] = (struct wlr_box){
				.x = boxes[i].x1,
				.y = boxes[i].y1,
				.width = boxes[i].x2 - boxes[i].x1,
				.height = boxes[i].y2 - boxes[i].y1,
			};
		}
	} else {
		pixman_box32_t *ext = pixman_region32_extents(&vis);
		if (ext->x2 > ext->x1 && ext->y2 > ext->y1) {
			*clipped_out = true;
			*n_rects_out = 1;
			rects_out[0] = (struct wlr_box){
				.x = ext->x1,
				.y = ext->y1,
				.width = ext->x2 - ext->x1,
				.height = ext->y2 - ext->y1,
			};
		} else {
			*skip_out = true;
		}
	}
	pixman_region32_fini(&vis);
}

struct fx_ws_plan {
	struct fx_ws_item items[FX_MAX_WS_ITEMS];
	int count;
	bool overflow;
	bool bg_skip;
	bool bg_clipped;
	int n_bg_rects;
	struct wlr_box bg_rects[FX_MAX_VIS_RECTS];
};

static void
add_rect_inset(pixman_region32_t *reg, const struct wlr_fbox *box, int inset)
{
	int x1 = (int)ceil(box->x) + inset;
	int y1 = (int)ceil(box->y) + inset;
	int x2 = (int)floor(box->x + box->width) - inset;
	int y2 = (int)floor(box->y + box->height) - inset;
	if (x2 > x1 && y2 > y1) {
		pixman_region32_union_rect(reg, reg, x1, y1, x2 - x1, y2 - y1);
	}
}

static void
subtract_rect_pad(pixman_region32_t *reg, const struct wlr_fbox *box, int pad)
{
	int x1 = (int)floor(box->x) - pad;
	int y1 = (int)floor(box->y) - pad;
	int x2 = (int)ceil(box->x + box->width) + pad;
	int y2 = (int)ceil(box->y + box->height) + pad;
	if (x2 <= x1 || y2 <= y1) {
		return;
	}
	pixman_region32_t tmp;
	pixman_region32_init_rect(&tmp, x1, y1, x2 - x1, y2 - y1);
	pixman_region32_subtract(reg, reg, &tmp);
	pixman_region32_fini(&tmp);
}

static void
prepare_workspace_plan(struct fx_plugin *fx, struct fx_vk_output *vo,
		const struct wlr_box *out_box, float scale, struct fx_ws_plan *plan)
{
	memset(plan, 0, sizeof(*plan));
	if (!server.workspace_tree) {
		return;
	}
	collect_workspace_items(fx, vo, out_box, scale,
		&server.workspace_tree->node, plan->items, &plan->count,
		&plan->overflow);
	if (plan->overflow) {
		return;
	}

	int count = plan->count;
	int phys_w = 0, phys_h = 0;
	fx_vk_output_size(vo, &phys_w, &phys_h);

	/*
	 * Pre-pass: assign per-window blur rebuild budget before occlusion culling
	 * so stacked full-opacity glass windows sharing the same blur capture can
	 * safely occlude lower glass windows with bit-exact visuals.
	 */
	int first_glass_idx = -1;
	int active_glass_idx = -1;
	int glass_count = 0;
	for (int i = 0; i < count; i++) {
		struct fx_ws_item *it = &plan->items[i];
		if (it->view && it->want_blur) {
			if (first_glass_idx < 0) {
				first_glass_idx = i;
			}
			glass_count++;
			if (it->view == server.active_view
					|| it->view == server.grabbed_view) {
				active_glass_idx = i;
			}
		}
	}
	if (glass_count >= 2) {
		for (int i = 0; i < count; i++) {
			struct fx_ws_item *it = &plan->items[i];
			if (it->view && it->want_blur) {
				it->allow_blur_rebuild = (i == first_glass_idx
					|| (active_glass_idx >= 0 && i == active_glass_idx));
			}
		}
	}

	/*
	 * Single top-to-bottom occlusion region:
	 * - Opaque views and full-opacity non-rebuilding glass views both overwrite
	 *   dst pixels with alpha=1, so they occlude lower views in the same layer.
	 * - Whenever a view triggers a backdrop blur rebuild right before itself,
	 *   subtract its blur sampling footprint (vis_phys + 32px) from `occ` so
	 *   every view underneath that blur footprint renders cleanly for the blur!
	 */
	pixman_region32_t occ;
	pixman_region32_t occ_bg;
	pixman_region32_init(&occ);
	pixman_region32_init(&occ_bg);

	for (int i = count - 1; i >= 0; i--) {
		struct fx_ws_item *it = &plan->items[i];
		if (!it->view) {
			continue;
		}
		bool axis_aligned = fabsf(it->tilt_rad) < 0.001f;

		pixman_box32_t body_box = {
			.x1 = (int)floor(it->vis_phys.x),
			.y1 = (int)floor(it->vis_phys.y),
			.x2 = (int)ceil(it->vis_phys.x + it->vis_phys.width),
			.y2 = (int)ceil(it->vis_phys.y + it->vis_phys.height),
		};
		clamp_pixman_box(&body_box, phys_w, phys_h);
		if (axis_aligned) {
			compute_visible_subrects(&body_box, &occ,
				&it->skip_body, &it->vis_clipped,
				&it->n_vis_rects, it->vis_rects);
		} else if (body_box.x2 <= body_box.x1
				|| body_box.y2 <= body_box.y1
				|| pixman_region32_contains_rectangle(&occ,
					&body_box) == PIXMAN_REGION_IN) {
			it->skip_body = true;
		}

		if (!it->want_shadow) {
			it->skip_shadow = true;
		} else {
			bool is_active = (it->view == server.active_view);
			float sigma = (fx->cfg.shadow_sigma
				+ 10.0f * it->shadow_boost
				+ (is_active ? 4.0f : 0.0f)) * scale;
			float off_y = (fx->cfg.shadow_offset_y
				+ 8.0f * it->shadow_boost) * scale;
			float spread = (1.0f + 2.0f * it->shadow_boost) * scale;
			float pad = sigma * 2.4f + fabsf(spread) + 4.0f;
			pixman_box32_t sh_box = {
				.x1 = (int)floor(it->vis_phys.x - pad),
				.y1 = (int)floor(it->vis_phys.y + off_y - pad),
				.x2 = (int)ceil(it->vis_phys.x
					+ it->vis_phys.width + pad),
				.y2 = (int)ceil(it->vis_phys.y + off_y
					+ it->vis_phys.height + pad),
			};
			clamp_pixman_box(&sh_box, phys_w, phys_h);
			if (axis_aligned) {
				compute_visible_subrects(&sh_box, &occ,
					&it->skip_shadow, &it->sh_clipped,
					&it->n_sh_rects, it->sh_rects);
			} else {
				bool sh_empty = sh_box.x2 <= sh_box.x1
					|| sh_box.y2 <= sh_box.y1;
				if (sh_empty || pixman_region32_contains_rectangle(
						&occ, &sh_box) == PIXMAN_REGION_IN) {
					it->skip_shadow = true;
				}
			}
		}

		if (it->is_opaque) {
			int inset = it->corner_radius > 0.5f
				? (int)ceilf(it->corner_radius) + 4 : 0;
			add_rect_inset(&occ, &it->vis_phys, inset);
			add_rect_inset(&occ_bg, &it->vis_phys, inset + 28);
		} else if (it->want_blur && !it->skip_body) {
			if (it->allow_blur_rebuild) {
				/* Blur runs right before this view: views below feed the blur */
				pixman_region32_clear(&occ);
			} else if (it->opacity >= 0.995f && axis_aligned) {
				int inset = it->corner_radius > 0.5f
					? (int)ceilf(it->corner_radius) + 4 : 0;
				add_rect_inset(&occ, &it->vis_phys, inset);
			}
		}
	}

	/* Ensure wallpaper always draws cleanly beneath any visible glass window */
	for (int i = 0; i < count; i++) {
		if (plan->items[i].view && plan->items[i].want_blur
				&& !plan->items[i].skip_body) {
			subtract_rect_pad(&occ_bg, &plan->items[i].vis_phys, 32);
		}
	}

	/* Compute visible wallpaper sub-rects (subtract blur-safe opaque regions) */
	pixman_box32_t screen_box = { 0, 0, phys_w, phys_h };
	compute_visible_subrects(&screen_box, &occ_bg,
		&plan->bg_skip, &plan->bg_clipped, &plan->n_bg_rects, plan->bg_rects);

	pixman_region32_fini(&occ);
	pixman_region32_fini(&occ_bg);
}

static void
render_workspace_views(struct fx_plugin *fx, struct fx_vk_output *vo,
		struct output *output, const struct wlr_box *out_box, float scale,
		const struct fx_ws_plan *plan)
{
	bool snap_drawn = false;

	if (server.workspace_tree) {
		if (!plan || plan->overflow) {
			render_workspace_node(fx, vo, output, out_box, scale,
				&server.workspace_tree->node, &snap_drawn);
		} else {
			int v_tot = 0, v_cb = 0, v_cs = 0;
			for (int i = 0; i < plan->count; i++) {
				const struct fx_ws_item *it = &plan->items[i];
				if (it->view) {
					v_tot++;
					if (it->skip_body) {
						v_cb++;
					}
					if (it->skip_shadow) {
						v_cs++;
					}
					if (!rc.snap_overlay_on_top && !snap_drawn
							&& it->view == server.grabbed_view) {
						render_snap_preview_box(fx, vo, output,
							out_box, scale);
						snap_drawn = true;
					}
					render_prepared_view(fx, vo, it, scale);
				} else if (it->node) {
					int lx = 0, ly = 0;
					wlr_scene_node_coords(it->node, &lx, &ly);
					render_generic_tree(fx->vk, vo, it->node,
						lx - it->node->x, ly - it->node->y,
						out_box, scale, 0.0f, 1.0f, false);
				}
			}
			fx_vk_prof_views(fx->vk, v_tot, v_cb, v_cs);
		}
	}

	/* Render detached closing / minimizing ghosts smoothly on top of views */
	struct fx_ghost *g;
	wl_list_for_each(g, &fx->anim.ghosts, link) {
		if (g->output != output || !g->snapshot
				|| g->snapshot->view == VK_NULL_HANDLE
				|| g->opacity.val <= 0.01f) {
			continue;
		}
		double cx = (g->base_geo.x - out_box->x + g->base_geo.width * 0.5
			+ g->offset_x.val) * scale;
		double cy = (g->base_geo.y - out_box->y + g->base_geo.height * 0.5
			+ g->offset_y.val) * scale;
		double gw = g->base_geo.width * g->scale.val * scale;
		double gh = g->base_geo.height * g->scale.val * scale;
		struct wlr_fbox rect = {
			.x = cx - gw * 0.5,
			.y = cy - gh * 0.5,
			.width = gw,
			.height = gh,
		};
		float r = g->corner_radius * g->scale.val * scale;
		if (fx->cfg.shadows_enabled && r > 0.0f) {
			struct fx_shadow_params sh = {
				.box = rect,
				.corner_radius = r,
				.sigma = fx->cfg.shadow_sigma * scale,
				.offset_y = fx->cfg.shadow_offset_y * scale,
				.opacity = g->opacity.val * fx->cfg.shadow_opacity,
				.color = { 0.0f, 0.0f, 0.0f, 1.0f },
			};
			fx_vk_draw_shadow(fx->vk, vo, &sh);
		}
		struct fx_surface_params sp = {
			.rect = rect,
			.src_uv = { 0.0, 0.0, 1.0, 1.0 },
			.clip_rect = rect,
			.corner_radius = r,
			.opacity = g->opacity.val,
		};
		fx_vk_draw_texture_rounded(fx->vk, vo, g->snapshot->view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &sp);
	}

	if (!snap_drawn) {
		render_snap_preview_box(fx, vo, output, out_box, scale);
	}
}

/* ---- Plugin Hook Implementations ---- */

static bool
hook_output_needs_frame(void *data, struct output *output)
{
	(void)output;
	struct fx_plugin *fx = data;
	return fx_anim_is_active(&fx->anim) || fx_switcher_is_active(&fx->switcher);
}

static bool
node_belongs_to_other_output(struct wlr_scene_node *node, struct output *cur)
{
	struct output *o;
	wl_list_for_each(o, &server.outputs, link) {
		if (o == cur) {
			continue;
		}
		for (int i = 0; i < 4; i++) {
			if (o->layer_tree[i] && node == &o->layer_tree[i]->node) {
				return true;
			}
		}
		if (o->layer_popup_tree && node == &o->layer_popup_tree->node) {
			return true;
		}
		if (o->workspace_osd && node == &o->workspace_osd->node) {
			return true;
		}
		if (o->cycle_osd_tree && node == &o->cycle_osd_tree->node) {
			return true;
		}
	}
	return false;
}

static bool
hook_output_render(void *data, struct wlr_scene_output *scene_output,
		struct wlr_output_state *state)
{
	struct fx_plugin *fx = data;
	if (!fx->vk) {
		return false;
	}
	struct output *output = scene_output->output->data;
	if (!output) {
		return false;
	}

	bool anim_active = fx_anim_tick(&fx->anim);
	bool sw_active = fx_switcher_tick(&fx->switcher);
	bool hide_stock_cycle = fx_switcher_is_active(&fx->switcher);

	struct fx_vk_output *vo = fx_vk_begin_frame(fx->vk, output, state,
		&fx->cfg);
	if (!vo) {
		return false;
	}

	struct wlr_box out_box = {0};
	wlr_output_layout_get_box(server.output_layout,
		output->wlr_output, &out_box);
	float scale = output->wlr_output->scale;

	/*
	 * Fast path: while Alt+Tab Deck Carousel is fully opaque over its
	 * full-screen blurred backdrop, reuse the captured backdrop blur directly
	 * and skip re-rendering the entire obscured desktop scene tree & blurs.
	 */
	bool sw_reuse_bg = fx_switcher_has_opaque_backdrop(&fx->switcher, output)
		&& fx_vk_output_has_valid_blur(vo);
	if (sw_reuse_bg) {
		fx_vk_mark_backdrop_blur_reused(vo);
	} else {
		struct fx_ws_plan ws_plan;
		prepare_workspace_plan(fx, vo, &out_box, scale, &ws_plan);

		/*
		 * Walk the live root scene tree in exact Z-order so EVERY top-level
		 * tree is preserved automatically (layer-shell, workspace views, XDG &
		 * layer popups, XWayland unmanaged, menus, OSDs, drag icons, and fcitx5 /
		 * IME input-method popups raised to the top of server.scene->tree).
		 */
		struct wlr_scene_node *node;
		wl_list_for_each(node, &server.scene->tree.children, link) {
			if (!node->enabled) {
				continue;
			}
			if (output->layer_tree[0] && node == &output->layer_tree[0]->node) {
				if (ws_plan.bg_skip) {
					continue;
				}
				if (ws_plan.bg_clipped && ws_plan.n_bg_rects > 0) {
					for (int r = 0; r < ws_plan.n_bg_rects; r++) {
						fx_vk_set_clip_rect(fx->vk, vo,
							&ws_plan.bg_rects[r]);
						render_layer_tree_with_fx(fx, vo,
							output->layer_tree[0], &out_box,
							scale, /*allow_blur*/ false);
					}
					fx_vk_set_clip_rect(fx->vk, vo, NULL);
				} else {
					render_layer_tree_with_fx(fx, vo, output->layer_tree[0],
						&out_box, scale, /*allow_blur*/ false);
				}
			} else if (output->layer_tree[1] && node == &output->layer_tree[1]->node) {
				render_layer_tree_with_fx(fx, vo, output->layer_tree[1],
					&out_box, scale, /*allow_blur*/ true);
			} else if (output->layer_tree[2] && node == &output->layer_tree[2]->node) {
				render_layer_tree_with_fx(fx, vo, output->layer_tree[2],
					&out_box, scale, /*allow_blur*/ true);
			} else if (output->layer_tree[3] && node == &output->layer_tree[3]->node) {
				render_layer_tree_with_fx(fx, vo, output->layer_tree[3],
					&out_box, scale, /*allow_blur*/ true);
			} else if (server.workspace_tree && node == &server.workspace_tree->node) {
				render_workspace_views(fx, vo, output, &out_box, scale,
					&ws_plan);
			} else if (hide_stock_cycle
					&& ((output->cycle_osd_tree
						&& node == &output->cycle_osd_tree->node)
					|| (server.cycle_preview_tree
						&& node == &server.cycle_preview_tree->node))) {
				continue;
			} else if (node_belongs_to_other_output(node, output)) {
				continue;
			} else {
				render_generic_tree(fx->vk, vo, node, 0, 0, &out_box,
					scale, 0.0f, 1.0f, false);
			}
		}
	}

	/* Denial-style Alt+Tab Switcher on top */
	fx_switcher_render(&fx->switcher, vo, output);

	bool ok = fx_vk_end_frame_and_present(fx->vk, vo, scene_output, state);
	if (ok && (anim_active || sw_active)) {
		wlr_output_schedule_frame(output->wlr_output);
	}
	return ok;
}

static void
hook_output_destroy(void *data, struct output *output)
{
	struct fx_plugin *fx = data;
	if (fx->vk) {
		fx_vk_destroy_output(fx->vk, output);
	}
	if (fx->anim.snap.output == output) {
		fx->anim.snap.visible = false;
		fx->anim.snap.active = false;
		fx->anim.snap.output = NULL;
	}
	if (fx->switcher.output == output) {
		fx_switcher_drop_gpu_resources(&fx->switcher);
	}
}

static void
hook_renderer_lost(void *data)
{
	struct fx_plugin *fx = data;
	fx_anim_drop_gpu_resources(&fx->anim);
	fx_switcher_drop_gpu_resources(&fx->switcher);
	if (fx->vk) {
		fx_vk_destroy(fx->vk);
		fx->vk = NULL;
	}
	fx->vk = fx_vk_create(server.renderer, server.allocator);
	fx->anim.vk = fx->vk;
	fx->switcher.vk = fx->vk;
}

static void
hook_view_map(void *data, struct view *view)
{
	struct fx_plugin *fx = data;
	fx_anim_on_view_map(&fx->anim, view);
	fx->host.schedule_all_outputs();
}

static void
hook_view_unmap(void *data, struct view *view)
{
	struct fx_plugin *fx = data;
	fx_anim_on_view_unmap(&fx->anim, view);
	fx->host.schedule_all_outputs();
}

static void
hook_view_destroy(void *data, struct view *view)
{
	struct fx_plugin *fx = data;
	fx_switcher_on_view_destroy(&fx->switcher, view);
	fx_anim_on_view_destroy(&fx->anim, view);
}

static void
hook_view_minimize(void *data, struct view *view, bool minimized)
{
	struct fx_plugin *fx = data;
	fx_anim_on_view_minimize(&fx->anim, view, minimized);
	fx->host.schedule_all_outputs();
}

static void
hook_view_focus(void *data, struct view *view, bool activated)
{
	(void)view;
	(void)activated;
	struct fx_plugin *fx = data;
	fx->host.schedule_all_outputs();
}

static void
hook_view_geometry(void *data, struct view *view,
		const struct wlr_box *old_geo, const struct wlr_box *new_geo,
		enum lab_plugin_geometry_reason reason)
{
	struct fx_plugin *fx = data;
	fx_anim_on_view_geometry(&fx->anim, view, old_geo, new_geo, reason);
	fx->host.schedule_all_outputs();
}

static void
hook_interactive_begin(void *data, struct view *view, enum input_mode mode)
{
	struct fx_plugin *fx = data;
	if (mode == LAB_INPUT_STATE_MOVE) {
		fx_anim_on_drag_begin(&fx->anim, view);
		fx->host.schedule_all_outputs();
	} else if (mode == LAB_INPUT_STATE_RESIZE) {
		fx_anim_on_resize_begin(&fx->anim, view);
	}
}

static void
hook_interactive_motion(void *data, struct view *view, enum input_mode mode,
		double cursor_x, double cursor_y)
{
	struct fx_plugin *fx = data;
	if (mode == LAB_INPUT_STATE_MOVE) {
		fx_anim_on_drag_motion(&fx->anim, view, cursor_x, cursor_y);
		fx->host.schedule_all_outputs();
	}
}

static void
hook_interactive_end(void *data, struct view *view)
{
	struct fx_plugin *fx = data;
	fx_anim_on_drag_end(&fx->anim, view);
	fx_anim_on_resize_end(&fx->anim, view);
	fx->host.schedule_all_outputs();
}

static bool
hook_overlay_show(void *data, struct seat *seat, struct output *output,
		const struct wlr_box *box, bool is_region)
{
	(void)seat;
	struct fx_plugin *fx = data;
	if (!fx->vk || !fx->cfg.snap_preview_animation) {
		return false;
	}
	struct wlr_box from = {0};
	if (server.grabbed_view) {
		from = ssd_max_extents(server.grabbed_view);
		if (from.width <= 0 || from.height <= 0) {
			from = server.grabbed_view->current;
		}
	}
	fx_anim_snap_show(&fx->anim, output, box, &from, is_region);
	fx->host.schedule_all_outputs();
	return true;
}

static bool
hook_overlay_hide(void *data, struct seat *seat)
{
	(void)seat;
	struct fx_plugin *fx = data;
	if (!fx->vk || !fx->cfg.snap_preview_animation) {
		return false;
	}
	fx_anim_snap_hide(&fx->anim);
	fx->host.schedule_all_outputs();
	return true;
}

static bool
hook_cycle_begin(void *data)
{
	struct fx_plugin *fx = data;
	if (!fx->vk || !fx->cfg.switcher_enabled) {
		return false;
	}
	bool ok = fx_switcher_begin(&fx->switcher);
	if (ok) {
		fx->host.schedule_all_outputs();
	}
	return ok;
}

static void
hook_cycle_update(void *data)
{
	struct fx_plugin *fx = data;
	fx_switcher_update(&fx->switcher);
	fx->host.schedule_all_outputs();
}

static void
hook_cycle_finish(void *data, bool switch_focus)
{
	struct fx_plugin *fx = data;
	fx_switcher_finish_cycle(&fx->switcher, switch_focus);
	fx->host.schedule_all_outputs();
}

static bool
hook_cycle_pointer_motion(void *data, double lx, double ly)
{
	struct fx_plugin *fx = data;
	bool handled = fx_switcher_pointer_motion(&fx->switcher, lx, ly);
	if (handled) {
		fx->host.schedule_all_outputs();
	}
	return handled;
}

static bool
hook_cycle_pointer_button(void *data, double lx, double ly,
		uint32_t button, bool pressed)
{
	struct fx_plugin *fx = data;
	return fx_switcher_pointer_button(&fx->switcher, lx, ly, button, pressed);
}

static void *
fx_plugin_init(const struct lab_plugin_host *host,
		const struct lab_plugin_config *cfg,
		struct lab_plugin_hooks *hooks)
{
	struct fx_plugin *fx = znew(*fx);
	fx->host = *host;
	fx_config_load(&fx->cfg, host, cfg);

	fx->vk = fx_vk_create(server.renderer, server.allocator);
	if (!fx->vk) {
		wlr_log(WLR_ERROR,
			"xeon-fx: Vulkan renderer required (set WLR_RENDERER=vulkan)");
		fx_config_finish(&fx->cfg);
		free(fx);
		return NULL;
	}

	fx_anim_init(&fx->anim, &fx->cfg, fx->vk);
	fx_switcher_init(&fx->switcher, &fx->cfg, fx->vk, &fx->anim);

	/* Ensure direct scanout doesn't bypass rounded corners / blur / animations */
	fx->saved_direct_scanout = server.scene->WLR_PRIVATE.direct_scanout;
	server.scene->WLR_PRIVATE.direct_scanout = false;

	hooks->output_needs_frame = hook_output_needs_frame;
	hooks->output_render = hook_output_render;
	hooks->output_destroy = hook_output_destroy;
	hooks->renderer_lost = hook_renderer_lost;

	hooks->view_map = hook_view_map;
	hooks->view_unmap = hook_view_unmap;
	hooks->view_destroy = hook_view_destroy;
	hooks->view_minimize = hook_view_minimize;
	hooks->view_focus = hook_view_focus;
	hooks->view_geometry = hook_view_geometry;

	hooks->interactive_begin = hook_interactive_begin;
	hooks->interactive_motion = hook_interactive_motion;
	hooks->interactive_end = hook_interactive_end;

	hooks->overlay_show = hook_overlay_show;
	hooks->overlay_hide = hook_overlay_hide;

	hooks->cycle_begin = hook_cycle_begin;
	hooks->cycle_update = hook_cycle_update;
	hooks->cycle_finish = hook_cycle_finish;
	hooks->cycle_pointer_motion = hook_cycle_pointer_motion;
	hooks->cycle_pointer_button = hook_cycle_pointer_button;

	wlr_log(WLR_INFO,
		"xeon-fx initialized (blur=%s passes=%d glass=%s radius=%d switcher=%s)",
		fx->cfg.blur_enabled ? "yes" : "no", fx->cfg.blur_passes,
		fx->cfg.liquid_glass ? "yes" : "no", fx->cfg.corner_radius,
		fx->cfg.switcher_enabled ? "yes" : "no");
	return fx;
}

static void
fx_plugin_fini(void *data)
{
	struct fx_plugin *fx = data;
	if (!fx) {
		return;
	}
	if (server.scene) {
		server.scene->WLR_PRIVATE.direct_scanout = fx->saved_direct_scanout;
	}
	fx_switcher_finish(&fx->switcher);
	fx_anim_finish(&fx->anim);
	if (fx->vk) {
		fx_vk_destroy(fx->vk);
	}
	fx_config_finish(&fx->cfg);
	free(fx);
}

static const struct lab_plugin_descriptor fx_descriptor = {
	.api_version = LAB_PLUGIN_API_VERSION,
	.name = "fx",
	.version = "0.1.0",
	.init = fx_plugin_init,
	.fini = fx_plugin_fini,
};

const struct lab_plugin_descriptor *
lab_plugin_get_descriptor(void)
{
	return &fx_descriptor;
}
