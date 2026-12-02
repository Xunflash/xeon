// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#include "fx_anim.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "common/list.h"
#include "common/mem.h"
#include "fx_vk.h"
#include "labwc.h"
#include "output.h"
#include "ssd.h"
#include "view.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

uint64_t
fx_now_ns(void)
{
	struct timespec ts = {0};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void
fx_spring_init(struct fx_spring *s, float val, float target,
		float stiffness, float damping, float eps)
{
	s->val = val;
	s->vel = 0.0f;
	s->target = target;
	s->stiffness = stiffness;
	s->damping = damping;
	s->eps = eps;
}

void
fx_spring_set_target(struct fx_spring *s, float target)
{
	s->target = target;
}

bool
fx_spring_is_settled(const struct fx_spring *s)
{
	return fabsf(s->val - s->target) <= s->eps
		&& fabsf(s->vel) <= s->eps * 8.0f;
}

/*
 * Semi-implicit Euler with sub-stepping for unconditional stability even at
 * low refresh rates or high spring stiffness.
 */
bool
fx_spring_step(struct fx_spring *s, float dt)
{
	if (fx_spring_is_settled(s)) {
		s->val = s->target;
		s->vel = 0.0f;
		return false;
	}

	const int substeps = 4;
	float h = dt / (float)substeps;
	for (int i = 0; i < substeps; i++) {
		float force = -s->stiffness * (s->val - s->target)
			- s->damping * s->vel;
		s->vel += force * h;
		s->val += s->vel * h;
	}

	if (fx_spring_is_settled(s)) {
		s->val = s->target;
		s->vel = 0.0f;
		return false;
	}
	return true;
}

static void
ghost_destroy(struct fx_anim_state *anim, struct fx_ghost *ghost)
{
	wl_list_remove(&ghost->link);
	if (ghost->snapshot && anim->vk) {
		fx_vk_snapshot_destroy(anim->vk, ghost->snapshot);
	}
	free(ghost);
}

static void
view_anim_destroy(struct fx_anim_state *anim, struct fx_view_anim *va)
{
	wl_list_remove(&va->link);
	if (va->min_snapshot && anim->vk) {
		fx_vk_snapshot_destroy(anim->vk, va->min_snapshot);
	}
	free(va);
}

void
fx_anim_init(struct fx_anim_state *anim, const struct fx_config *cfg,
		struct fx_vk_ctx *vk)
{
	memset(anim, 0, sizeof(*anim));
	anim->cfg = cfg;
	anim->vk = vk;
	wl_list_init(&anim->views);
	wl_list_init(&anim->ghosts);
	anim->last_tick_ns = fx_now_ns();
}

void
fx_anim_drop_gpu_resources(struct fx_anim_state *anim)
{
	struct fx_ghost *ghost, *gtmp;
	wl_list_for_each_safe(ghost, gtmp, &anim->ghosts, link) {
		ghost_destroy(anim, ghost);
	}
	struct fx_view_anim *va;
	wl_list_for_each(va, &anim->views, link) {
		if (va->min_snapshot && anim->vk) {
			fx_vk_snapshot_destroy(anim->vk, va->min_snapshot);
			va->min_snapshot = NULL;
		}
	}
}

void
fx_anim_finish(struct fx_anim_state *anim)
{
	struct fx_ghost *ghost, *gtmp;
	wl_list_for_each_safe(ghost, gtmp, &anim->ghosts, link) {
		ghost_destroy(anim, ghost);
	}
	struct fx_view_anim *va, *vtmp;
	wl_list_for_each_safe(va, vtmp, &anim->views, link) {
		view_anim_destroy(anim, va);
	}
}

struct fx_view_anim *
fx_anim_get_view(struct fx_anim_state *anim, struct view *view, bool create)
{
	if (!view) {
		return NULL;
	}
	struct fx_view_anim *va;
	wl_list_for_each(va, &anim->views, link) {
		if (va->view == view) {
			return va;
		}
	}
	if (!create) {
		return NULL;
	}

	float k = anim->cfg->spring_stiffness;
	float d = anim->cfg->spring_damping;

	va = znew(*va);
	va->view = view;
	fx_spring_init(&va->scale, 1.0f, 1.0f, k, d, 0.001f);
	fx_spring_init(&va->opacity, 1.0f, 1.0f, k * 1.1f, d * 1.05f, 0.004f);
	fx_spring_init(&va->offset_x, 0.0f, 0.0f, k, d, 0.3f);
	fx_spring_init(&va->offset_y, 0.0f, 0.0f, k, d, 0.3f);
	fx_spring_init(&va->geo_x, 0.0f, 0.0f, k * 1.15f, d * 1.1f, 0.4f);
	fx_spring_init(&va->geo_y, 0.0f, 0.0f, k * 1.15f, d * 1.1f, 0.4f);
	fx_spring_init(&va->geo_w, 0.0f, 0.0f, k * 1.15f, d * 1.1f, 0.4f);
	fx_spring_init(&va->geo_h, 0.0f, 0.0f, k * 1.15f, d * 1.1f, 0.4f);
	fx_spring_init(&va->drag_scale, 1.0f, 1.0f, k * 1.4f, d * 1.2f, 0.0008f);
	fx_spring_init(&va->drag_tilt, 0.0f, 0.0f, k * 0.9f, d * 0.85f, 0.0005f);
	fx_spring_init(&va->drag_lag_x, 0.0f, 0.0f, k * 1.6f, d * 1.3f, 0.25f);
	fx_spring_init(&va->drag_lag_y, 0.0f, 0.0f, k * 1.6f, d * 1.3f, 0.25f);
	fx_spring_init(&va->shadow_boost, 0.0f, 0.0f, k, d, 0.005f);

	wl_list_append(&anim->views, &va->link);
	return va;
}

static bool
view_anim_is_running(const struct fx_view_anim *va)
{
	if (!fx_spring_is_settled(&va->scale)
			|| !fx_spring_is_settled(&va->opacity)
			|| !fx_spring_is_settled(&va->offset_x)
			|| !fx_spring_is_settled(&va->offset_y)
			|| !fx_spring_is_settled(&va->drag_scale)
			|| !fx_spring_is_settled(&va->drag_tilt)
			|| !fx_spring_is_settled(&va->drag_lag_x)
			|| !fx_spring_is_settled(&va->drag_lag_y)
			|| !fx_spring_is_settled(&va->shadow_boost)) {
		return true;
	}
	if (va->geo_morphing && (!fx_spring_is_settled(&va->geo_x)
			|| !fx_spring_is_settled(&va->geo_y)
			|| !fx_spring_is_settled(&va->geo_w)
			|| !fx_spring_is_settled(&va->geo_h))) {
		return true;
	}
	return false;
}

static void
spawn_view_ghost(struct fx_anim_state *anim, struct view *view,
		float target_scale, float target_dx, float target_dy)
{
	if (!anim->cfg->animations_enabled || !anim->vk || !view
			|| !view->scene_tree || !view->output) {
		return;
	}

	struct wlr_box ext = ssd_max_extents(view);
	if (ext.width <= 0 || ext.height <= 0) {
		ext = view->current;
	}
	if (ext.width <= 0 || ext.height <= 0) {
		return;
	}

	struct fx_vk_snapshot *snap = fx_vk_snapshot_view(anim->vk, view, &ext);
	if (!snap) {
		return;
	}

	float k = anim->cfg->spring_stiffness * 1.1f;
	float d = anim->cfg->spring_damping * 1.05f;

	struct fx_ghost *g = znew(*g);
	g->output = view->output;
	g->snapshot = snap;
	g->base_geo = ext;
	g->corner_radius = (view->fullscreen || (view->maximized != VIEW_AXIS_NONE
		&& !anim->cfg->round_maximized)) ? 0.0f : (float)anim->cfg->corner_radius;

	fx_spring_init(&g->scale, 1.0f, target_scale, k, d, 0.002f);
	fx_spring_init(&g->opacity, 1.0f, 0.0f, k * 1.15f, d * 1.1f, 0.008f);
	fx_spring_init(&g->offset_x, 0.0f, target_dx, k, d, 0.5f);
	fx_spring_init(&g->offset_y, 0.0f, target_dy, k, d, 0.5f);

	wl_list_append(&anim->ghosts, &g->link);
}

void
fx_anim_on_view_map(struct fx_anim_state *anim, struct view *view)
{
	if (!anim->cfg->animations_enabled || !view || view->minimized) {
		return;
	}
	struct fx_view_anim *va = fx_anim_get_view(anim, view, true);
	if (!va) {
		return;
	}

	va->scale.val = anim->cfg->open_scale;
	va->scale.vel = 0.0f;
	va->scale.target = 1.0f;

	va->opacity.val = 0.0f;
	va->opacity.vel = 0.0f;
	va->opacity.target = 1.0f;

	va->offset_x.val = 0.0f;
	va->offset_x.target = 0.0f;
	va->offset_y.val = 18.0f;
	va->offset_y.vel = 0.0f;
	va->offset_y.target = 0.0f;
}

void
fx_anim_on_view_unmap(struct fx_anim_state *anim, struct view *view)
{
	if (!anim->cfg->animations_enabled || !view || view->minimized) {
		return;
	}
	spawn_view_ghost(anim, view, anim->cfg->close_scale, 0.0f, 14.0f);
}

void
fx_anim_on_view_destroy(struct fx_anim_state *anim, struct view *view)
{
	struct fx_view_anim *va = fx_anim_get_view(anim, view, false);
	if (va) {
		view_anim_destroy(anim, va);
	}
}

void
fx_anim_on_view_minimize(struct fx_anim_state *anim, struct view *view,
		bool minimized)
{
	if (!view) {
		return;
	}

	struct fx_view_anim *va = fx_anim_get_view(anim, view, true);
	struct wlr_box ext = ssd_max_extents(view);
	if (ext.width <= 0 || ext.height <= 0) {
		ext = view->current;
	}

	float dock_dx = 0.0f;
	float dock_dy = 220.0f;
	if (view->output && output_is_usable(view->output)) {
		struct wlr_box usable = output_usable_area_in_layout_coords(view->output);
		float win_cx = ext.x + ext.width * 0.5f;
		float win_cy = ext.y + ext.height * 0.5f;
		dock_dx = (usable.x + usable.width * 0.5f - win_cx) * 0.45f;
		dock_dy = (usable.y + usable.height - win_cy) * 0.72f;
	}

	if (minimized) {
		/* Save thumbnail snapshot for Denial-style Alt+Tab while minimized */
		if (va && anim->vk && ext.width > 0 && ext.height > 0) {
			if (va->min_snapshot) {
				fx_vk_snapshot_destroy(anim->vk, va->min_snapshot);
				va->min_snapshot = NULL;
			}
			va->min_snapshot = fx_vk_snapshot_view(anim->vk, view, &ext);
			va->min_snapshot_geo = ext;
		}
		spawn_view_ghost(anim, view, anim->cfg->minimize_scale,
			dock_dx, dock_dy);
	} else if (va && anim->cfg->animations_enabled) {
		va->scale.val = anim->cfg->minimize_scale;
		va->scale.vel = 0.0f;
		va->scale.target = 1.0f;

		va->opacity.val = 0.0f;
		va->opacity.vel = 0.0f;
		va->opacity.target = 1.0f;

		va->offset_x.val = dock_dx;
		va->offset_x.vel = 0.0f;
		va->offset_x.target = 0.0f;

		va->offset_y.val = dock_dy;
		va->offset_y.vel = 0.0f;
		va->offset_y.target = 0.0f;
	}
}

void
fx_anim_on_view_geometry(struct fx_anim_state *anim, struct view *view,
		const struct wlr_box *old_geo, const struct wlr_box *new_geo,
		enum lab_plugin_geometry_reason reason)
{
	if (!anim->cfg->animations_enabled || !view || !old_geo || !new_geo) {
		return;
	}
	/*
	 * Only spring-morph meaningful size/state jumps (maximize/tile/snap and
	 * drag-away unsnap/unmaximize restore), never interactive border resizing
	 * or plain pixel-by-pixel moves.
	 */
	if (reason == LAB_PLUGIN_GEO_MOVE) {
		return;
	}
	if (server.input_mode == LAB_INPUT_STATE_RESIZE
			&& server.grabbed_view == view) {
		return;
	}
	int dw = abs(new_geo->width - old_geo->width);
	int dh = abs(new_geo->height - old_geo->height);
	int dx = abs(new_geo->x - old_geo->x);
	int dy = abs(new_geo->y - old_geo->y);

	struct fx_view_anim *va = fx_anim_get_view(anim, view, true);
	if (!va) {
		return;
	}
	if (va->resizing) {
		return;
	}
	/* Suppress late client configure commits right after interactive border resize */
	if ((reason == LAB_PLUGIN_GEO_RESIZE
			|| (reason == LAB_PLUGIN_GEO_MAXIMIZE
				&& view->maximized != VIEW_AXIS_BOTH))
			&& va->last_resize_end_ns > 0
			&& (fx_now_ns() - va->last_resize_end_ns) < 220000000ULL) {
		return;
	}
	if (va->dragging) {
		/* During drag, only animate real unsnap/unmaximize size restores */
		if (dw < 24 && dh < 24) {
			return;
		}
	} else if (reason == LAB_PLUGIN_GEO_RESIZE
			&& dw < 48 && dh < 48 && dx < 48 && dy < 48) {
		return;
	}

	/*
	 * Store geo_x / geo_y as dynamic offsets relative to live view->current.x/y
	 * springing toward 0. This keeps position seamlessly continuous for both
	 * stationary snap/maximize AND active drag-away unsnap/unmaximize (where
	 * view->current.x/y keeps tracking the cursor 1:1 while size & anchor
	 * smoothly spring-morph under the pointer).
	 */
	float jump_x = (float)(old_geo->x - new_geo->x);
	float jump_y = (float)(old_geo->y - new_geo->y);
	if (!va->geo_morphing) {
		va->geo_x.val = jump_x;
		va->geo_y.val = jump_y;
		va->geo_w.val = (float)old_geo->width;
		va->geo_h.val = (float)old_geo->height;
		va->geo_x.vel = 0.0f;
		va->geo_y.vel = 0.0f;
		va->geo_w.vel = 0.0f;
		va->geo_h.vel = 0.0f;
	} else {
		va->geo_x.val += jump_x;
		va->geo_y.val += jump_y;
	}
	va->geo_x.target = 0.0f;
	va->geo_y.target = 0.0f;
	va->geo_w.target = (float)new_geo->width;
	va->geo_h.target = (float)new_geo->height;
	va->geo_morphing = true;
}

void
fx_anim_on_drag_begin(struct fx_anim_state *anim, struct view *view)
{
	if (!anim->cfg->animations_enabled || !anim->cfg->drag_animation || !view) {
		return;
	}
	struct fx_view_anim *va = fx_anim_get_view(anim, view, true);
	if (!va) {
		return;
	}
	va->dragging = true;
	va->last_cursor_ns = 0;
	fx_spring_set_target(&va->drag_scale, anim->cfg->drag_scale);
	fx_spring_set_target(&va->shadow_boost, 1.0f);
}

void
fx_anim_on_drag_motion(struct fx_anim_state *anim, struct view *view,
		double cursor_x, double cursor_y)
{
	if (!anim->cfg->animations_enabled || !anim->cfg->drag_animation || !view) {
		return;
	}
	struct fx_view_anim *va = fx_anim_get_view(anim, view, true);
	if (!va || !va->dragging) {
		return;
	}

	uint64_t now = fx_now_ns();
	if (va->last_cursor_ns > 0 && now > va->last_cursor_ns) {
		double dt = (double)(now - va->last_cursor_ns) * 1e-9;
		if (dt > 0.001 && dt < 0.1) {
			double vx = (cursor_x - va->last_cursor_x) / dt;
			double vy = (cursor_y - va->last_cursor_y) / dt;

			/* Gentle velocity-driven tilt (clamped to +/- max_deg) */
			float max_rad = anim->cfg->drag_tilt_max_deg * (float)M_PI / 180.0f;
			float tilt = (float)(vx / 2600.0) * max_rad;
			if (tilt > max_rad) {
				tilt = max_rad;
			} else if (tilt < -max_rad) {
				tilt = -max_rad;
			}
			va->drag_tilt.target = tilt;

			if (anim->cfg->drag_inertia) {
				float lag_x = (float)(-vx * 0.0065);
				float lag_y = (float)(-vy * 0.0065);
				if (lag_x > 14.0f) {
					lag_x = 14.0f;
				} else if (lag_x < -14.0f) {
					lag_x = -14.0f;
				}
				if (lag_y > 14.0f) {
					lag_y = 14.0f;
				} else if (lag_y < -14.0f) {
					lag_y = -14.0f;
				}
				va->drag_lag_x.target = lag_x;
				va->drag_lag_y.target = lag_y;
			}
		}
	}
	va->last_cursor_x = cursor_x;
	va->last_cursor_y = cursor_y;
	va->last_cursor_ns = now;
}

void
fx_anim_on_drag_end(struct fx_anim_state *anim, struct view *view)
{
	struct fx_view_anim *va = fx_anim_get_view(anim, view, false);
	if (!va) {
		return;
	}
	va->dragging = false;
	fx_spring_set_target(&va->drag_scale, 1.0f);
	fx_spring_set_target(&va->drag_tilt, 0.0f);
	fx_spring_set_target(&va->drag_lag_x, 0.0f);
	fx_spring_set_target(&va->drag_lag_y, 0.0f);
	fx_spring_set_target(&va->shadow_boost, 0.0f);
}

void
fx_anim_on_resize_begin(struct fx_anim_state *anim, struct view *view)
{
	if (!view) {
		return;
	}
	struct fx_view_anim *va = fx_anim_get_view(anim, view, true);
	if (!va) {
		return;
	}
	va->resizing = true;
	va->geo_morphing = false;
	va->geo_x.val = 0.0f;
	va->geo_x.vel = 0.0f;
	va->geo_y.val = 0.0f;
	va->geo_y.vel = 0.0f;
	va->geo_w.vel = 0.0f;
	va->geo_h.vel = 0.0f;
	va->drag_scale.val = 1.0f;
	va->drag_scale.vel = 0.0f;
	va->drag_scale.target = 1.0f;
	va->drag_tilt.val = 0.0f;
	va->drag_tilt.vel = 0.0f;
	va->drag_tilt.target = 0.0f;
	va->drag_lag_x.val = 0.0f;
	va->drag_lag_x.vel = 0.0f;
	va->drag_lag_x.target = 0.0f;
	va->drag_lag_y.val = 0.0f;
	va->drag_lag_y.vel = 0.0f;
	va->drag_lag_y.target = 0.0f;
}

void
fx_anim_on_resize_end(struct fx_anim_state *anim, struct view *view)
{
	struct fx_view_anim *va = fx_anim_get_view(anim, view, false);
	if (!va) {
		return;
	}
	if (va->resizing) {
		va->resizing = false;
		va->last_resize_end_ns = fx_now_ns();
	}
}

void
fx_anim_snap_show(struct fx_anim_state *anim, struct output *output,
		const struct wlr_box *target_box, const struct wlr_box *from_box,
		bool is_region)
{
	if (!target_box || !output) {
		return;
	}
	struct fx_snap_overlay *s = &anim->snap;
	float k = anim->cfg->spring_stiffness * 1.15f;
	float d = anim->cfg->spring_damping * 1.08f;

	s->output = output;
	s->is_region = is_region;

	if (!s->visible) {
		/* Start from dragged window bounds (or centered inset) for fluid morph */
		struct wlr_box init = (from_box && !wlr_box_empty(from_box))
			? *from_box : *target_box;
		fx_spring_init(&s->x, (float)init.x, (float)target_box->x, k, d, 0.5f);
		fx_spring_init(&s->y, (float)init.y, (float)target_box->y, k, d, 0.5f);
		fx_spring_init(&s->w, (float)init.width, (float)target_box->width, k, d, 0.5f);
		fx_spring_init(&s->h, (float)init.height, (float)target_box->height, k, d, 0.5f);
		fx_spring_init(&s->opacity, 0.0f, 1.0f, k * 1.3f, d * 1.15f, 0.005f);
		fx_spring_init(&s->scale, 0.96f, 1.0f, k, d, 0.001f);
		s->visible = true;
	} else {
		/* Smoothly glide from previous edge preview box to new target box */
		fx_spring_set_target(&s->x, (float)target_box->x);
		fx_spring_set_target(&s->y, (float)target_box->y);
		fx_spring_set_target(&s->w, (float)target_box->width);
		fx_spring_set_target(&s->h, (float)target_box->height);
		fx_spring_set_target(&s->opacity, 1.0f);
		fx_spring_set_target(&s->scale, 1.0f);
	}
	s->active = true;
}

void
fx_anim_snap_hide(struct fx_anim_state *anim)
{
	struct fx_snap_overlay *s = &anim->snap;
	if (!s->visible) {
		return;
	}
	s->active = false;
	fx_spring_set_target(&s->opacity, 0.0f);
	fx_spring_set_target(&s->scale, 0.96f);
}

bool
fx_anim_tick(struct fx_anim_state *anim)
{
	uint64_t now = fx_now_ns();
	float dt = (float)(now - anim->last_tick_ns) * 1e-9f;
	anim->last_tick_ns = now;
	if (dt <= 0.0f) {
		dt = 1.0f / 120.0f;
	} else if (dt > 0.05f) {
		dt = 0.05f;
	}

	bool active = false;

	struct fx_view_anim *va;
	wl_list_for_each(va, &anim->views, link) {
		/* While dragging with stationary mouse, gently decay tilt/lag back to 0 */
		if (va->dragging && va->last_cursor_ns > 0
				&& (now - va->last_cursor_ns) > 35000000ULL) {
			va->drag_tilt.target *= 0.72f;
			va->drag_lag_x.target *= 0.72f;
			va->drag_lag_y.target *= 0.72f;
		}

		active |= fx_spring_step(&va->scale, dt);
		active |= fx_spring_step(&va->opacity, dt);
		active |= fx_spring_step(&va->offset_x, dt);
		active |= fx_spring_step(&va->offset_y, dt);
		active |= fx_spring_step(&va->drag_scale, dt);
		active |= fx_spring_step(&va->drag_tilt, dt);
		active |= fx_spring_step(&va->drag_lag_x, dt);
		active |= fx_spring_step(&va->drag_lag_y, dt);
		active |= fx_spring_step(&va->shadow_boost, dt);

		if (va->geo_morphing) {
			bool gm = false;
			gm |= fx_spring_step(&va->geo_x, dt);
			gm |= fx_spring_step(&va->geo_y, dt);
			gm |= fx_spring_step(&va->geo_w, dt);
			gm |= fx_spring_step(&va->geo_h, dt);
			va->geo_morphing = gm;
			active |= gm;
		}
	}

	struct fx_ghost *g, *gtmp;
	wl_list_for_each_safe(g, gtmp, &anim->ghosts, link) {
		bool running = false;
		running |= fx_spring_step(&g->scale, dt);
		running |= fx_spring_step(&g->opacity, dt);
		running |= fx_spring_step(&g->offset_x, dt);
		running |= fx_spring_step(&g->offset_y, dt);
		if (!running || g->opacity.val <= 0.01f) {
			ghost_destroy(anim, g);
		} else {
			active = true;
		}
	}

	struct fx_snap_overlay *s = &anim->snap;
	if (s->visible) {
		bool running = false;
		running |= fx_spring_step(&s->x, dt);
		running |= fx_spring_step(&s->y, dt);
		running |= fx_spring_step(&s->w, dt);
		running |= fx_spring_step(&s->h, dt);
		running |= fx_spring_step(&s->opacity, dt);
		running |= fx_spring_step(&s->scale, dt);
		if (!s->active && s->opacity.val <= 0.01f) {
			s->visible = false;
			s->output = NULL;
		} else if (running) {
			active = true;
		}
	}

	return active;
}

bool
fx_anim_is_active(const struct fx_anim_state *anim)
{
	if (!wl_list_empty(&anim->ghosts)) {
		return true;
	}
	if (anim->snap.visible) {
		const struct fx_snap_overlay *s = &anim->snap;
		if (!fx_spring_is_settled(&s->x)
				|| !fx_spring_is_settled(&s->y)
				|| !fx_spring_is_settled(&s->w)
				|| !fx_spring_is_settled(&s->h)
				|| !fx_spring_is_settled(&s->opacity)
				|| !fx_spring_is_settled(&s->scale)) {
			return true;
		}
	}
	struct fx_view_anim *va;
	wl_list_for_each(va, &anim->views, link) {
		if (view_anim_is_running(va)) {
			return true;
		}
	}
	return false;
}

void
fx_anim_eval_view(struct fx_anim_state *anim, struct view *view,
		const struct wlr_box *logical_box, struct wlr_fbox *out_box,
		float *out_opacity, float *out_tilt_rad, float *out_shadow_boost)
{
	out_box->x = (double)logical_box->x;
	out_box->y = (double)logical_box->y;
	out_box->width = (double)logical_box->width;
	out_box->height = (double)logical_box->height;
	*out_opacity = 1.0f;
	*out_tilt_rad = 0.0f;
	*out_shadow_boost = 0.0f;

	struct fx_view_anim *va = fx_anim_get_view(anim, view, false);
	if (!va) {
		return;
	}

	double x = out_box->x;
	double y = out_box->y;
	double w = out_box->width;
	double h = out_box->height;

	if (va->geo_morphing && view->current.width > 0 && view->current.height > 0) {
		/* Preserve SSD margins proportionally while morphing client rect */
		double pad_l = view->current.x - logical_box->x;
		double pad_t = view->current.y - logical_box->y;
		double pad_r = (logical_box->x + logical_box->width)
			- (view->current.x + view->current.width);
		double pad_b = (logical_box->y + logical_box->height)
			- (view->current.y + view->current.height);
		x = view->current.x + va->geo_x.val - pad_l;
		y = view->current.y + va->geo_y.val - pad_t;
		w = va->geo_w.val + pad_l + pad_r;
		h = va->geo_h.val + pad_t + pad_b;
	}

	float total_scale = va->scale.val * va->drag_scale.val;
	double cx = x + w * 0.5 + va->offset_x.val + va->drag_lag_x.val;
	double cy = y + h * 0.5 + va->offset_y.val + va->drag_lag_y.val;
	double sw = w * total_scale;
	double sh = h * total_scale;

	out_box->x = cx - sw * 0.5;
	out_box->y = cy - sh * 0.5;
	out_box->width = sw;
	out_box->height = sh;
	*out_opacity = va->opacity.val < 0.0f ? 0.0f
		: (va->opacity.val > 1.0f ? 1.0f : va->opacity.val);
	*out_tilt_rad = va->drag_tilt.val;
	*out_shadow_boost = va->shadow_boost.val;
}
