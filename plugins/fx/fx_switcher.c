// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#include "fx_switcher.h"
#include <cairo/cairo.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include "common/list.h"
#include "common/mem.h"
#include "cycle.h"
#include "fx_vk.h"
#include "labwc.h"
#include "output.h"
#include "ssd.h"
#include "view.h"

static void
card_destroy(struct fx_switcher_state *sw, struct fx_switcher_card *c)
{
	wl_list_remove(&c->link);
	if (c->owns_snapshot && c->snapshot && sw->vk) {
		fx_vk_snapshot_destroy(sw->vk, c->snapshot);
	}
	if (c->label_tex && sw->vk) {
		fx_vk_snapshot_destroy(sw->vk, c->label_tex);
	}
	free(c);
}

static void
clear_cards(struct fx_switcher_state *sw)
{
	struct fx_switcher_card *c, *tmp;
	wl_list_for_each_safe(c, tmp, &sw->cards, link) {
		card_destroy(sw, c);
	}
	sw->card_count = 0;
	sw->selected_index = 0;
	sw->hovered_index = -1;
}

void
fx_switcher_init(struct fx_switcher_state *sw, const struct fx_config *cfg,
		struct fx_vk_ctx *vk, struct fx_anim_state *anim)
{
	memset(sw, 0, sizeof(*sw));
	sw->cfg = cfg;
	sw->vk = vk;
	sw->anim = anim;
	sw->hovered_index = -1;
	wl_list_init(&sw->cards);
	fx_spring_init(&sw->backdrop_opacity, 0.0f, 0.0f,
		cfg->spring_stiffness * 1.1f, cfg->spring_damping * 1.05f, 0.005f);
	sw->last_tick_ns = fx_now_ns();
}

void
fx_switcher_drop_gpu_resources(struct fx_switcher_state *sw)
{
	clear_cards(sw);
	sw->active = false;
	sw->dismissing = false;
	sw->backdrop_opacity.val = 0.0f;
	sw->backdrop_opacity.target = 0.0f;
}

void
fx_switcher_finish(struct fx_switcher_state *sw)
{
	clear_cards(sw);
}

void
fx_switcher_on_view_destroy(struct fx_switcher_state *sw, struct view *view)
{
	struct fx_switcher_card *c;
	wl_list_for_each(c, &sw->cards, link) {
		if (c->view == view) {
			c->view = NULL;
			if (!c->owns_snapshot) {
				c->snapshot = NULL;
			}
		}
	}
}

static struct fx_vk_snapshot *
render_card_label(struct fx_vk_ctx *vk, struct view *view,
		int max_w_px, float scale, int *out_w, int *out_h)
{
	if (!vk || !view || max_w_px < 40) {
		return NULL;
	}
	const char *title = (view->title && view->title[0])
		? view->title : (view->app_id && view->app_id[0] ? view->app_id : "Window");
	const char *app = (view->app_id && view->app_id[0]) ? view->app_id : "";

	int h = (int)lroundf(42.0f * scale);
	int w = max_w_px;
	if (w > 900) {
		w = 900;
	}

	cairo_surface_t *surf = cairo_image_surface_create(
		CAIRO_FORMAT_ARGB32, w, h);
	if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surf);
		return NULL;
	}

	cairo_t *cr = cairo_create(surf);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	/* App badge dot / initial on the left */
	double pad_x = 14.0 * scale;
	double badge_r = 11.0 * scale;
	double badge_cx = pad_x + badge_r;
	double badge_cy = h * 0.5;

	/* Subtle hash hue from app_id for distinct visual identity */
	uint32_t hash = 2166136261u;
	for (const char *p = app[0] ? app : title; *p; p++) {
		hash = (hash ^ (uint8_t)*p) * 16777619u;
	}
	double r_col = 0.35 + ((hash & 0xff) / 255.0) * 0.45;
	double g_col = 0.40 + (((hash >> 8) & 0xff) / 255.0) * 0.45;
	double b_col = 0.50 + (((hash >> 16) & 0xff) / 255.0) * 0.45;

	cairo_arc(cr, badge_cx, badge_cy, badge_r, 0, 2.0 * 3.14159265358979);
	cairo_set_source_rgba(cr, r_col, g_col, b_col, 0.92);
	cairo_fill(cr);

	/* Draw initial letter inside badge */
	char initial[2] = { 'W', '\0' };
	const char *src_name = app[0] ? app : title;
	for (const char *p = src_name; *p; p++) {
		if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')
				|| (*p >= '0' && *p <= '9')) {
			initial[0] = (*p >= 'a' && *p <= 'z')
				? (char)(*p - 'a' + 'A') : *p;
			break;
		}
	}

	PangoLayout *badge_layout = pango_cairo_create_layout(cr);
	PangoFontDescription *badge_fd = pango_font_description_new();
	pango_font_description_set_family(badge_fd, "Sans");
	pango_font_description_set_weight(badge_fd, PANGO_WEIGHT_BOLD);
	pango_font_description_set_absolute_size(badge_fd, 12.0 * scale * PANGO_SCALE);
	pango_layout_set_font_description(badge_layout, badge_fd);
	pango_layout_set_text(badge_layout, initial, 1);
	int bw = 0, bh = 0;
	pango_layout_get_pixel_size(badge_layout, &bw, &bh);
	cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.96);
	cairo_move_to(cr, badge_cx - bw * 0.5, badge_cy - bh * 0.5);
	pango_cairo_show_layout(cr, badge_layout);
	pango_font_description_free(badge_fd);
	g_object_unref(badge_layout);

	/* Window title text */
	double text_x = badge_cx + badge_r + 10.0 * scale;
	double text_max_w = (double)w - text_x - pad_x;
	if (text_max_w < 20.0) {
		text_max_w = 20.0;
	}

	PangoLayout *layout = pango_cairo_create_layout(cr);
	PangoFontDescription *fd = pango_font_description_new();
	pango_font_description_set_family(fd, "Sans");
	pango_font_description_set_weight(fd, PANGO_WEIGHT_SEMIBOLD);
	pango_font_description_set_absolute_size(fd, 13.0 * scale * PANGO_SCALE);
	pango_layout_set_font_description(layout, fd);
	pango_layout_set_width(layout, (int)(text_max_w * PANGO_SCALE));
	pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
	pango_layout_set_single_paragraph_mode(layout, TRUE);
	pango_layout_set_text(layout, title, -1);

	int tw = 0, th = 0;
	pango_layout_get_pixel_size(layout, &tw, &th);
	cairo_set_source_rgba(cr, 0.96, 0.97, 1.0, 0.96);
	cairo_move_to(cr, text_x, (h - th) * 0.5);
	pango_cairo_show_layout(cr, layout);

	pango_font_description_free(fd);
	g_object_unref(layout);
	cairo_destroy(cr);

	struct fx_vk_snapshot *snap = fx_vk_snapshot_from_cairo(vk, surf);
	cairo_surface_destroy(surf);
	if (snap) {
		*out_w = w;
		*out_h = h;
	}
	return snap;
}

/* Compute Denial-style horizontal Deck Carousel target poses for every card */
static void
layout_deck_poses(struct fx_switcher_state *sw, bool snap_initial)
{
	if (!sw->output || !output_is_usable(sw->output) || sw->card_count <= 0) {
		return;
	}

	struct wlr_box out_box = {0};
	wlr_output_layout_get_box(server.output_layout,
		sw->output->wlr_output, &out_box);
	if (out_box.width <= 0 || out_box.height <= 0) {
		return;
	}

	double cx = out_box.x + out_box.width * 0.5;
	double cy = out_box.y + out_box.height * 0.48;

	/* Generous card stage dimensions scaled cleanly to output */
	double max_card_w = fmin(out_box.width * 0.40, 520.0);
	double max_card_h = fmin(out_box.height * 0.48, 360.0);
	if (sw->card_count == 1) {
		max_card_w = fmin(out_box.width * 0.46, 580.0);
		max_card_h = fmin(out_box.height * 0.52, 400.0);
	}
	double footer_h = 44.0;
	double step_x = max_card_w * 0.68;

	struct fx_switcher_card *c;
	wl_list_for_each(c, &sw->cards, link) {
		int rel = c->index - sw->selected_index;
		int dist = abs(rel);

		/* Fit window aspect ratio cleanly inside the card stage */
		double src_w = c->orig_geo.width > 0 ? c->orig_geo.width : 800.0;
		double src_h = c->orig_geo.height > 0 ? c->orig_geo.height : 500.0;
		double avail_w = max_card_w - 20.0;
		double avail_h = max_card_h - footer_h - 16.0;
		double fit = fmin(avail_w / src_w, avail_h / src_h);
		double card_w = fmax(src_w * fit + 20.0, max_card_w * 0.56);
		double card_h = fmax(src_h * fit + footer_h + 16.0, max_card_h * 0.58);

		/* Progressive perspective step-out for smooth Denial deck depth */
		double offset_x = 0.0;
		double sign = rel >= 0 ? 1.0 : -1.0;
		for (int s = 1; s <= dist; s++) {
			double factor = (s == 1) ? 1.0 : pow(0.76, s - 1);
			offset_x += sign * step_x * factor;
		}
		double offset_y = dist * 10.0;

		float target_scale;
		float target_alpha;
		if (dist == 0) {
			target_scale = sw->cfg->switcher_active_scale;
			target_alpha = 1.0f;
		} else if (dist == 1) {
			target_scale = sw->cfg->switcher_inactive_scale;
			target_alpha = 0.90f;
		} else if (dist == 2) {
			target_scale = sw->cfg->switcher_inactive_scale * 0.88f;
			target_alpha = 0.72f;
		} else if (dist == 3) {
			target_scale = sw->cfg->switcher_inactive_scale * 0.78f;
			target_alpha = 0.45f;
		} else {
			target_scale = sw->cfg->switcher_inactive_scale * 0.70f;
			target_alpha = 0.0f;
		}

		float tx = (float)(cx + offset_x - card_w * 0.5);
		float ty = (float)(cy + offset_y - card_h * 0.5);
		float tw = (float)card_w;
		float th = (float)card_h;

		if (snap_initial) {
			/* Launch card smoothly from its live desktop window rect! */
			struct wlr_box from = c->orig_geo;
			if (from.width <= 0 || from.height <= 0) {
				from = (struct wlr_box){
					.x = (int)(cx - card_w * 0.4),
					.y = (int)(cy - card_h * 0.4),
					.width = (int)(card_w * 0.8),
					.height = (int)(card_h * 0.8),
				};
			}
			float k = sw->cfg->spring_stiffness * 1.05f;
			float d = sw->cfg->spring_damping * 0.98f;
			fx_spring_init(&c->x, (float)from.x, tx, k, d, 0.5f);
			fx_spring_init(&c->y, (float)from.y, ty, k, d, 0.5f);
			fx_spring_init(&c->w, (float)from.width, tw, k, d, 0.5f);
			fx_spring_init(&c->h, (float)from.height, th, k, d, 0.5f);
			fx_spring_init(&c->scale, 0.92f, target_scale, k, d, 0.001f);
			fx_spring_init(&c->opacity, 0.0f, target_alpha,
				k * 1.3f, d * 1.15f, 0.006f);
			fx_spring_init(&c->highlight, dist == 0 ? 1.0f : 0.0f,
				dist == 0 ? 1.0f : 0.0f, k * 1.3f, d * 1.1f, 0.005f);
		} else {
			fx_spring_set_target(&c->x, tx);
			fx_spring_set_target(&c->y, ty);
			fx_spring_set_target(&c->w, tw);
			fx_spring_set_target(&c->h, th);
			fx_spring_set_target(&c->scale, target_scale);
			fx_spring_set_target(&c->opacity, target_alpha);
			fx_spring_set_target(&c->highlight,
				(dist == 0 || c->index == sw->hovered_index) ? 1.0f : 0.0f);
		}
	}
}

bool
fx_switcher_begin(struct fx_switcher_state *sw)
{
	if (!sw->cfg->switcher_enabled || !sw->vk) {
		return false;
	}
	if (wl_list_empty(&server.cycle.views)) {
		return false;
	}

	clear_cards(sw);

	struct output *out = NULL;
	if (server.active_view && output_is_usable(server.active_view->output)) {
		out = server.active_view->output;
	} else {
		out = output_nearest_to_cursor();
	}
	if (!out || !output_is_usable(out)) {
		return false;
	}

	sw->output = out;
	sw->active = true;
	sw->dismissing = false;
	sw->hovered_index = -1;

	float out_scale = out->wlr_output ? out->wlr_output->scale : 1.0f;
	struct wlr_box out_box = {0};
	wlr_output_layout_get_box(server.output_layout, out->wlr_output, &out_box);
	int label_w_px = (int)lroundf((float)fmin(out_box.width * 0.36, 480.0) * out_scale);

	int idx = 0;
	struct view *view;
	wl_list_for_each(view, &server.cycle.views, cycle_link) {
		struct fx_switcher_card *c = znew(*c);
		c->view = view;
		c->index = idx;

		struct wlr_box ext = ssd_max_extents(view);
		if (ext.width <= 0 || ext.height <= 0) {
			ext = view->current;
		}
		c->orig_geo = ext;

		/* Grab minimized snapshot if available, else live view renders dynamically */
		if (view->minimized && sw->anim) {
			struct fx_view_anim *va = fx_anim_get_view(sw->anim, view, false);
			if (va && va->min_snapshot) {
				c->snapshot = va->min_snapshot;
				c->owns_snapshot = false;
				if (c->orig_geo.width <= 0 || c->orig_geo.height <= 0) {
					c->orig_geo = va->min_snapshot_geo;
				}
			}
		}

		c->label_tex = render_card_label(sw->vk, view, label_w_px,
			out_scale, &c->label_w, &c->label_h);

		if (view == server.cycle.selected_view) {
			sw->selected_index = idx;
		}
		wl_list_append(&sw->cards, &c->link);
		idx++;
	}
	sw->card_count = idx;

	fx_spring_set_target(&sw->backdrop_opacity, 1.0f);
	layout_deck_poses(sw, /*snap_initial*/ true);
	sw->last_tick_ns = fx_now_ns();
	return true;
}

void
fx_switcher_update(struct fx_switcher_state *sw)
{
	if (!sw->active) {
		return;
	}
	struct fx_switcher_card *c;
	wl_list_for_each(c, &sw->cards, link) {
		if (c->view == server.cycle.selected_view) {
			sw->selected_index = c->index;
			break;
		}
	}
	layout_deck_poses(sw, /*snap_initial*/ false);
}

void
fx_switcher_finish_cycle(struct fx_switcher_state *sw, bool switch_focus)
{
	if (!sw->active) {
		return;
	}
	(void)switch_focus;
	sw->active = false;
	sw->dismissing = true;
	fx_spring_set_target(&sw->backdrop_opacity, 0.0f);

	/* Fly cards smoothly back toward their desktop positions while fading out */
	struct fx_switcher_card *c;
	wl_list_for_each(c, &sw->cards, link) {
		if (c->view && !c->view->minimized && c->orig_geo.width > 0
				&& c->orig_geo.height > 0) {
			fx_spring_set_target(&c->x, (float)c->orig_geo.x);
			fx_spring_set_target(&c->y, (float)c->orig_geo.y);
			fx_spring_set_target(&c->w, (float)c->orig_geo.width);
			fx_spring_set_target(&c->h, (float)c->orig_geo.height);
		}
		fx_spring_set_target(&c->scale,
			c->index == sw->selected_index ? 1.0f : 0.82f);
		fx_spring_set_target(&c->opacity, 0.0f);
		fx_spring_set_target(&c->highlight, 0.0f);
	}
}

static struct fx_switcher_card *
hit_test_card(struct fx_switcher_state *sw, double lx, double ly)
{
	/* Test selected card first (frontmost), then outward by distance */
	struct fx_switcher_card *best = NULL;
	int best_dist = INT32_MAX;

	struct fx_switcher_card *c;
	wl_list_for_each(c, &sw->cards, link) {
		if (c->opacity.val < 0.15f) {
			continue;
		}
		double cx = c->x.val + c->w.val * 0.5;
		double cy = c->y.val + c->h.val * 0.5;
		double hw = c->w.val * c->scale.val * 0.5;
		double hh = c->h.val * c->scale.val * 0.5;
		if (lx >= cx - hw && lx <= cx + hw && ly >= cy - hh && ly <= cy + hh) {
			int dist = abs(c->index - sw->selected_index);
			if (dist < best_dist) {
				best_dist = dist;
				best = c;
			}
		}
	}
	return best;
}

bool
fx_switcher_pointer_motion(struct fx_switcher_state *sw, double lx, double ly)
{
	if (!sw->active) {
		return false;
	}
	struct fx_switcher_card *hit = hit_test_card(sw, lx, ly);
	int new_hover = hit ? hit->index : -1;
	if (new_hover != sw->hovered_index) {
		sw->hovered_index = new_hover;
		layout_deck_poses(sw, false);
	}
	return true;
}

bool
fx_switcher_pointer_button(struct fx_switcher_state *sw, double lx, double ly,
		uint32_t button, bool pressed)
{
	if (!sw->active) {
		return false;
	}
	(void)button;
	if (pressed) {
		return true;
	}
	struct fx_switcher_card *hit = hit_test_card(sw, lx, ly);
	if (hit && hit->view) {
		server.cycle.selected_view = hit->view;
		cycle_finish(/*switch_focus*/ true);
	} else {
		cycle_finish(/*switch_focus*/ false);
	}
	return true;
}

bool
fx_switcher_tick(struct fx_switcher_state *sw)
{
	if (!sw->active && !sw->dismissing) {
		return false;
	}
	uint64_t now = fx_now_ns();
	float dt = (float)(now - sw->last_tick_ns) * 1e-9f;
	sw->last_tick_ns = now;
	if (dt <= 0.0f) {
		dt = 1.0f / 120.0f;
	} else if (dt > 0.05f) {
		dt = 0.05f;
	}

	bool running = fx_spring_step(&sw->backdrop_opacity, dt);
	struct fx_switcher_card *c;
	wl_list_for_each(c, &sw->cards, link) {
		running |= fx_spring_step(&c->x, dt);
		running |= fx_spring_step(&c->y, dt);
		running |= fx_spring_step(&c->w, dt);
		running |= fx_spring_step(&c->h, dt);
		running |= fx_spring_step(&c->scale, dt);
		running |= fx_spring_step(&c->opacity, dt);
		running |= fx_spring_step(&c->highlight, dt);
	}

	if (sw->dismissing && (!running || sw->backdrop_opacity.val <= 0.01f)) {
		sw->dismissing = false;
		clear_cards(sw);
		return false;
	}
	return running || sw->active;
}

bool
fx_switcher_is_active(const struct fx_switcher_state *sw)
{
	return sw->active || sw->dismissing;
}

bool
fx_switcher_has_opaque_backdrop(const struct fx_switcher_state *sw,
		const struct output *output)
{
	return sw->active && !sw->dismissing && sw->output == output
		&& sw->cfg && sw->cfg->switcher_backdrop_blur
		&& sw->cfg->blur_enabled && sw->backdrop_opacity.val >= 0.995f;
}

/* Recursively draw a live view scene tree fitted into a card stage rect */
static void
draw_view_tree_fitted(struct fx_vk_ctx *vk, struct fx_vk_output *vo,
		struct wlr_scene_node *node, int ox, int oy,
		const struct wlr_box *src_ext, const struct wlr_fbox *dst_stage,
		float corner_radius, float opacity)
{
	if (!node || !node->enabled) {
		return;
	}
	int nx = ox + node->x;
	int ny = oy + node->y;
	double sx = dst_stage->width / fmax((double)src_ext->width, 1.0);
	double sy = dst_stage->height / fmax((double)src_ext->height, 1.0);

	switch (node->type) {
	case WLR_SCENE_NODE_TREE: {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &tree->children, link) {
			draw_view_tree_fitted(vk, vo, child, nx, ny, src_ext,
				dst_stage, corner_radius, opacity);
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
		struct wlr_fbox rect = {
			.x = dst_stage->x + (nx - src_ext->x) * sx,
			.y = dst_stage->y + (ny - src_ext->y) * sy,
			.width = r->width * sx,
			.height = r->height * sy,
		};
		fx_vk_draw_solid_rounded(vk, vo, rect, dst_stage, corner_radius,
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
		struct fx_surface_params sp = {
			.rect = {
				.x = dst_stage->x + (nx - src_ext->x) * sx,
				.y = dst_stage->y + (ny - src_ext->y) * sy,
				.width = dw * sx,
				.height = dh * sy,
			},
			.clip_rect = *dst_stage,
			.corner_radius = corner_radius,
			.opacity = opacity,
		};
		fx_vk_draw_scene_buffer(vk, vo, sb, &sp);
		break;
	}
	}
}

static void
draw_one_card(struct fx_switcher_state *sw, struct fx_vk_output *vo,
		struct fx_switcher_card *c, const struct wlr_box *out_box,
		float scale)
{
	if (c->opacity.val <= 0.01f) {
		return;
	}
	const struct fx_config *cfg = sw->cfg;
	bool is_sel = (c->index == sw->selected_index);
	float hl = c->highlight.val;

	double cx = (c->x.val - out_box->x + c->w.val * 0.5) * scale;
	double cy = (c->y.val - out_box->y + c->h.val * 0.5) * scale;
	double cw = c->w.val * c->scale.val * scale;
	double ch = c->h.val * c->scale.val * scale;
	struct wlr_fbox card_rect = {
		.x = cx - cw * 0.5,
		.y = cy - ch * 0.5,
		.width = cw,
		.height = ch,
	};
	float card_r = cfg->switcher_card_radius * scale;

	/* 1. Soft elevated drop shadow */
	struct fx_shadow_params sh = {
		.box = card_rect,
		.corner_radius = card_r,
		.sigma = (18.0f + 12.0f * hl) * scale,
		.offset_y = (8.0f + 6.0f * hl) * scale,
		.spread = 2.0f * scale,
		.opacity = c->opacity.val * (0.42f + 0.18f * hl),
		.color = { 0.0f, 0.0f, 0.0f, 1.0f },
	};
	fx_vk_draw_shadow(sw->vk, vo, &sh);

	/* 2. Liquid Glass card shell with luminous active rim */
	struct fx_glass_params gp = {
		.rect = card_rect,
		.corner_radius = card_r,
		.opacity = c->opacity.val,
		.refraction_px = (cfg->liquid_glass ? cfg->glass_refraction * 0.85f : 0.0f) * scale,
		.dispersion_px = (cfg->liquid_glass ? cfg->glass_dispersion * 0.8f : 0.0f) * scale,
		.specular_strength = cfg->glass_specular * (0.9f + 0.6f * hl),
		.saturation = cfg->glass_saturation,
		.thickness_px = cfg->glass_thickness * scale,
		.noise = cfg->glass_noise,
		.tint = {
			cfg->glass_tint[0] + 0.04f * hl,
			cfg->glass_tint[1] + 0.05f * hl,
			cfg->glass_tint[2] + 0.08f * hl,
			0.36f + 0.10f * hl,
		},
		.rim = {
			is_sel ? cfg->switcher_accent[0] : cfg->glass_rim[0],
			is_sel ? cfg->switcher_accent[1] : cfg->glass_rim[1],
			is_sel ? cfg->switcher_accent[2] : cfg->glass_rim[2],
			is_sel ? cfg->switcher_accent[3] : (0.20f + 0.35f * hl),
		},
	};
	fx_vk_draw_liquid_glass(sw->vk, vo, &gp);

	/* 3. Live window preview (or minimized GPU snapshot) inside rounded stage */
	double pad = 10.0 * scale;
	double footer_h = 42.0 * scale;
	struct wlr_fbox avail = {
		.x = card_rect.x + pad,
		.y = card_rect.y + pad,
		.width = fmax(card_rect.width - pad * 2.0, 4.0),
		.height = fmax(card_rect.height - footer_h - pad * 1.6, 4.0),
	};

	struct wlr_box src_ext = c->orig_geo;
	if (c->view && c->view->mapped && !c->view->minimized) {
		struct wlr_box live_ext = ssd_max_extents(c->view);
		if (live_ext.width > 0 && live_ext.height > 0) {
			src_ext = live_ext;
		}
	}
	double sw_f = src_ext.width > 0 ? src_ext.width : 800.0;
	double sh_f = src_ext.height > 0 ? src_ext.height : 500.0;
	double fit = fmin(avail.width / sw_f, avail.height / sh_f);
	double pw = sw_f * fit;
	double ph = sh_f * fit;
	struct wlr_fbox preview_rect = {
		.x = avail.x + (avail.width - pw) * 0.5,
		.y = avail.y + (avail.height - ph) * 0.5,
		.width = pw,
		.height = ph,
	};
	float inner_r = fmaxf(card_r - 5.0f * scale, 4.0f * scale);

	if (c->view && c->view->mapped && !c->view->minimized && c->view->scene_tree) {
		int vlx = 0, vly = 0;
		wlr_scene_node_coords(&c->view->scene_tree->node, &vlx, &vly);
		int base_ox = vlx - c->view->scene_tree->node.x;
		int base_oy = vly - c->view->scene_tree->node.y;
		draw_view_tree_fitted(sw->vk, vo, &c->view->scene_tree->node,
			base_ox, base_oy, &src_ext, &preview_rect,
			inner_r, c->opacity.val);
	} else if (c->snapshot && c->snapshot->view != VK_NULL_HANDLE) {
		struct fx_surface_params sp = {
			.rect = preview_rect,
			.src_uv = { 0.0, 0.0, 1.0, 1.0 },
			.clip_rect = preview_rect,
			.corner_radius = inner_r,
			.opacity = c->opacity.val,
		};
		fx_vk_draw_texture_rounded(sw->vk, vo, c->snapshot->view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &sp);
	}

	/* 4. Crisp title + app badge footer pill (aspect-preserved, never squished) */
	if (c->label_tex && c->label_tex->view != VK_NULL_HANDLE
			&& c->label_w > 0 && c->label_h > 0) {
		double max_lw = fmax(card_rect.width - pad * 1.4, 24.0);
		double max_lh = fmax(footer_h - 4.0 * scale, 16.0);
		double lfit = fmin(1.0, fmin(max_lw / (double)c->label_w,
			max_lh / (double)c->label_h));
		double lw = (double)c->label_w * lfit;
		double lh = (double)c->label_h * lfit;
		struct wlr_fbox label_rect = {
			.x = card_rect.x + pad * 0.7,
			.y = card_rect.y + card_rect.height - footer_h + (footer_h - lh) * 0.5,
			.width = lw,
			.height = lh,
		};
		struct fx_surface_params lsp = {
			.rect = label_rect,
			.src_uv = { 0.0, 0.0, 1.0, 1.0 },
			.clip_rect = label_rect,
			.corner_radius = 8.0f * scale,
			.opacity = c->opacity.val,
		};
		fx_vk_draw_texture_rounded(sw->vk, vo, c->label_tex->view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, &lsp);
	}
}

void
fx_switcher_render(struct fx_switcher_state *sw, struct fx_vk_output *vo,
		struct output *output)
{
	if ((!sw->active && !sw->dismissing) || output != sw->output) {
		return;
	}
	float bg_alpha = sw->backdrop_opacity.val;
	if (bg_alpha <= 0.005f) {
		return;
	}

	int phys_w = 0, phys_h = 0;
	fx_vk_output_size(vo, &phys_w, &phys_h);
	float scale = output->wlr_output ? output->wlr_output->scale : 1.0f;
	struct wlr_box out_box = {0};
	wlr_output_layout_get_box(server.output_layout,
		output->wlr_output, &out_box);

	/* 1. Full-screen blurred & dimmed backdrop (DesktopWindowSwitcherBackdrop) */
	if (sw->cfg->switcher_backdrop_blur && sw->cfg->blur_enabled) {
		fx_vk_ensure_backdrop_blur(sw->vk, vo, sw->cfg->blur_passes,
			sw->cfg->blur_offset * 1.15f);
		struct fx_glass_params bg = {
			.rect = { 0.0, 0.0, (double)phys_w, (double)phys_h },
			.corner_radius = 0.0f,
			.opacity = bg_alpha,
			.refraction_px = 0.0f,
			.dispersion_px = 0.0f,
			.specular_strength = 0.0f,
			.saturation = 1.06f,
			.thickness_px = 8.0f,
			.noise = sw->cfg->glass_noise,
			.tint = { 0.04f, 0.05f, 0.08f, sw->cfg->switcher_backdrop_dim },
		};
		fx_vk_draw_liquid_glass(sw->vk, vo, &bg);
		/* All cards share the captured backdrop blur (never rebuild mid-carousel) */
		fx_vk_mark_backdrop_blur_reused(vo);
	} else {
		float dim_col[4] = { 0.03f, 0.04f, 0.06f,
			sw->cfg->switcher_backdrop_dim * bg_alpha };
		fx_vk_draw_solid_rounded(sw->vk, vo,
			(struct wlr_fbox){ 0.0, 0.0, (double)phys_w, (double)phys_h },
			NULL, 0.0f, 1.0f, 0.0f, dim_col, 0.0f, NULL);
	}

	/* 2. Draw Deck Carousel cards back-to-front (largest |index - selected| first) */
	int max_dist = sw->card_count;
	for (int d = max_dist; d >= 0; d--) {
		struct fx_switcher_card *c;
		wl_list_for_each(c, &sw->cards, link) {
			if (abs(c->index - sw->selected_index) == d) {
				draw_one_card(sw, vo, c, &out_box, scale);
			}
		}
	}
}
