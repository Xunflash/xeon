/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_FX_ANIM_H
#define LABWC_FX_ANIM_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/util/box.h>
#include "fx_config.h"

struct fx_vk_ctx;
struct fx_vk_snapshot;
struct output;
struct view;

struct fx_spring {
	float val;
	float vel;
	float target;
	float stiffness;
	float damping;
	float eps;
};

struct fx_view_anim {
	struct wl_list link;
	struct view *view;

	struct fx_spring scale;
	struct fx_spring opacity;
	struct fx_spring offset_x;
	struct fx_spring offset_y;

	/* Smooth geometry morph (maximize / unmaximize / tile) */
	bool geo_morphing;
	struct fx_spring geo_x;
	struct fx_spring geo_y;
	struct fx_spring geo_w;
	struct fx_spring geo_h;

	/* Interactive drag / resize state */
	bool dragging;
	bool resizing;
	uint64_t last_resize_end_ns;
	double last_cursor_x;
	double last_cursor_y;
	uint64_t last_cursor_ns;
	struct fx_spring drag_scale;
	struct fx_spring drag_tilt; /* radians */
	struct fx_spring drag_lag_x;
	struct fx_spring drag_lag_y;
	struct fx_spring shadow_boost;

	/* Cached snapshot for minimized preview / Alt+Tab */
	struct fx_vk_snapshot *min_snapshot;
	struct wlr_box min_snapshot_geo;
};

/* Detached ghost for close / minimize-out animations */
struct fx_ghost {
	struct wl_list link;
	struct output *output;
	struct fx_vk_snapshot *snapshot;
	struct wlr_box base_geo;
	float corner_radius;
	struct fx_spring scale;
	struct fx_spring opacity;
	struct fx_spring offset_x;
	struct fx_spring offset_y;
};

struct fx_snap_overlay {
	bool active;
	bool visible;
	bool is_region;
	struct output *output;
	struct fx_spring x;
	struct fx_spring y;
	struct fx_spring w;
	struct fx_spring h;
	struct fx_spring opacity;
	struct fx_spring scale;
};

struct fx_anim_state {
	const struct fx_config *cfg;
	struct fx_vk_ctx *vk;
	struct wl_list views;  /* struct fx_view_anim.link */
	struct wl_list ghosts; /* struct fx_ghost.link */
	struct fx_snap_overlay snap;
	uint64_t last_tick_ns;
};

/* Spring math helpers (also reused by fx_switcher.c) */
void fx_spring_init(struct fx_spring *s, float val, float target,
	float stiffness, float damping, float eps);
void fx_spring_set_target(struct fx_spring *s, float target);
bool fx_spring_step(struct fx_spring *s, float dt);
bool fx_spring_is_settled(const struct fx_spring *s);
uint64_t fx_now_ns(void);

/* Animation state lifecycle */
void fx_anim_init(struct fx_anim_state *anim, const struct fx_config *cfg,
	struct fx_vk_ctx *vk);
void fx_anim_finish(struct fx_anim_state *anim);
void fx_anim_drop_gpu_resources(struct fx_anim_state *anim);

/* Tick all active springs; returns true if more frames are needed */
bool fx_anim_tick(struct fx_anim_state *anim);
bool fx_anim_is_active(const struct fx_anim_state *anim);

/* View event hooks */
struct fx_view_anim *fx_anim_get_view(struct fx_anim_state *anim,
	struct view *view, bool create);
void fx_anim_on_view_map(struct fx_anim_state *anim, struct view *view);
void fx_anim_on_view_unmap(struct fx_anim_state *anim, struct view *view);
void fx_anim_on_view_destroy(struct fx_anim_state *anim, struct view *view);
void fx_anim_on_view_minimize(struct fx_anim_state *anim, struct view *view,
	bool minimized);
void fx_anim_on_view_geometry(struct fx_anim_state *anim, struct view *view,
	const struct wlr_box *old_geo, const struct wlr_box *new_geo,
	enum lab_plugin_geometry_reason reason);

/* Interactive drag / resize hooks */
void fx_anim_on_drag_begin(struct fx_anim_state *anim, struct view *view);
void fx_anim_on_drag_motion(struct fx_anim_state *anim, struct view *view,
	double cursor_x, double cursor_y);
void fx_anim_on_drag_end(struct fx_anim_state *anim, struct view *view);
void fx_anim_on_resize_begin(struct fx_anim_state *anim, struct view *view);
void fx_anim_on_resize_end(struct fx_anim_state *anim, struct view *view);

/* Screen-edge / region snap preview box hooks */
void fx_anim_snap_show(struct fx_anim_state *anim, struct output *output,
	const struct wlr_box *target_box, const struct wlr_box *from_box,
	bool is_region);
void fx_anim_snap_hide(struct fx_anim_state *anim);

/* Compute current animated visual box, opacity, tilt, and shadow boost */
void fx_anim_eval_view(struct fx_anim_state *anim, struct view *view,
	const struct wlr_box *logical_box, struct wlr_fbox *out_box,
	float *out_opacity, float *out_tilt_rad, float *out_shadow_boost);

#endif /* LABWC_FX_ANIM_H */
