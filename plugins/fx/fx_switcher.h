/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_FX_SWITCHER_H
#define LABWC_FX_SWITCHER_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/util/box.h>
#include "fx_anim.h"
#include "fx_config.h"

struct fx_vk_ctx;
struct fx_vk_output;
struct fx_vk_snapshot;
struct output;
struct view;

struct fx_switcher_card {
	struct wl_list link;
	struct view *view; /* NULL once view destroyed during dismiss */
	int index;

	/* Cached snapshot (used during dismiss or for minimized views) */
	struct fx_vk_snapshot *snapshot;
	bool owns_snapshot;
	struct wlr_box orig_geo;

	/* Cairo-rendered title + app_id label pill */
	struct fx_vk_snapshot *label_tex;
	int label_w;
	int label_h;

	/* Denial-style spring _CardPose */
	struct fx_spring x;
	struct fx_spring y;
	struct fx_spring w;
	struct fx_spring h;
	struct fx_spring scale;
	struct fx_spring opacity;
	struct fx_spring highlight;
};

struct fx_switcher_state {
	const struct fx_config *cfg;
	struct fx_vk_ctx *vk;
	struct fx_anim_state *anim;

	bool active;
	bool dismissing;
	struct output *output;
	struct wl_list cards; /* struct fx_switcher_card.link */
	int card_count;
	int selected_index;
	int hovered_index;

	struct fx_spring backdrop_opacity;
	uint64_t last_tick_ns;
};

void fx_switcher_init(struct fx_switcher_state *sw,
	const struct fx_config *cfg, struct fx_vk_ctx *vk,
	struct fx_anim_state *anim);
void fx_switcher_finish(struct fx_switcher_state *sw);
void fx_switcher_drop_gpu_resources(struct fx_switcher_state *sw);
void fx_switcher_on_view_destroy(struct fx_switcher_state *sw,
	struct view *view);

bool fx_switcher_begin(struct fx_switcher_state *sw);
void fx_switcher_update(struct fx_switcher_state *sw);
void fx_switcher_finish_cycle(struct fx_switcher_state *sw, bool switch_focus);

bool fx_switcher_pointer_motion(struct fx_switcher_state *sw,
	double lx, double ly);
bool fx_switcher_pointer_button(struct fx_switcher_state *sw,
	double lx, double ly, uint32_t button, bool pressed);

bool fx_switcher_tick(struct fx_switcher_state *sw);
bool fx_switcher_is_active(const struct fx_switcher_state *sw);
bool fx_switcher_has_opaque_backdrop(const struct fx_switcher_state *sw,
	const struct output *output);

void fx_switcher_render(struct fx_switcher_state *sw,
	struct fx_vk_output *vo, struct output *output);

#endif /* LABWC_FX_SWITCHER_H */
