/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_PLUGIN_H
#define LABWC_PLUGIN_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/util/box.h>

#define LAB_PLUGIN_API_VERSION 1
#define LAB_PLUGIN_ENTRY_SYMBOL "lab_plugin_get_descriptor"

struct output;
struct rcxml;
struct seat;
struct server;
struct view;
struct wlr_output_state;
struct wlr_scene_output;

enum input_mode;

enum lab_plugin_geometry_reason {
	LAB_PLUGIN_GEO_RESIZE = 0,
	LAB_PLUGIN_GEO_MAXIMIZE,
	LAB_PLUGIN_GEO_TILE,
	LAB_PLUGIN_GEO_MOVE,
};

struct lab_plugin_option {
	struct wl_list link; /* struct lab_plugin_config.options */
	char *key;
	char *value;
};

struct lab_plugin_config {
	struct wl_list link; /* struct rcxml.plugins */
	char *name;
	char *path;
	bool enabled;
	struct wl_list options; /* struct lab_plugin_option.link */
};

struct lab_plugin_hooks {
	/* Output rendering hooks */
	bool (*output_needs_frame)(void *data, struct output *output);
	bool (*output_render)(void *data, struct wlr_scene_output *scene_output,
		struct wlr_output_state *state);
	void (*output_destroy)(void *data, struct output *output);
	void (*renderer_lost)(void *data);

	/* View lifecycle & geometry hooks */
	void (*view_map)(void *data, struct view *view);
	void (*view_unmap)(void *data, struct view *view);
	void (*view_destroy)(void *data, struct view *view);
	void (*view_minimize)(void *data, struct view *view, bool minimized);
	void (*view_focus)(void *data, struct view *view, bool activated);
	void (*view_geometry)(void *data, struct view *view,
		const struct wlr_box *old_geo, const struct wlr_box *new_geo,
		enum lab_plugin_geometry_reason reason);

	/* Interactive move/resize hooks */
	void (*interactive_begin)(void *data, struct view *view,
		enum input_mode mode);
	void (*interactive_motion)(void *data, struct view *view,
		enum input_mode mode, double cursor_x, double cursor_y);
	void (*interactive_end)(void *data, struct view *view);

	/* Screen-edge / region snap preview overlay hooks */
	bool (*overlay_show)(void *data, struct seat *seat,
		struct output *output, const struct wlr_box *box,
		bool is_region);
	bool (*overlay_hide)(void *data, struct seat *seat);

	/* Window switcher (Alt+Tab) hooks */
	bool (*cycle_begin)(void *data);
	void (*cycle_update)(void *data);
	void (*cycle_finish)(void *data, bool switch_focus);
	bool (*cycle_pointer_motion)(void *data, double lx, double ly);
	bool (*cycle_pointer_button)(void *data, double lx, double ly,
		uint32_t button, bool pressed);
};

struct lab_plugin_host {
	uint32_t api_version;
	struct server *server;
	struct rcxml *rc;
	const char *(*get_option)(const struct lab_plugin_config *cfg,
		const char *key, const char *fallback);
	void (*schedule_all_outputs)(void);
};

struct lab_plugin_descriptor {
	uint32_t api_version;
	const char *name;
	const char *version;
	void *(*init)(const struct lab_plugin_host *host,
		const struct lab_plugin_config *cfg,
		struct lab_plugin_hooks *hooks);
	void (*fini)(void *data);
};

typedef const struct lab_plugin_descriptor *(*lab_plugin_get_descriptor_fn)(void);
const struct lab_plugin_descriptor *lab_plugin_get_descriptor(void);

/* Plugin config helpers (used by rcxml.c) */
void plugin_config_free(struct lab_plugin_config *cfg);
const char *plugin_config_get_option(const struct lab_plugin_config *cfg,
	const char *key, const char *fallback);

/* Plugin manager lifecycle */
void plugin_manager_init(void);
void plugin_manager_reload(void);
void plugin_manager_finish(void);

/* Output & renderer dispatch */
bool plugin_output_needs_frame(struct output *output);
bool plugin_output_render(struct wlr_scene_output *scene_output,
	struct wlr_output_state *state);
void plugin_notify_output_destroy(struct output *output);
void plugin_notify_renderer_lost(void);

/* View event dispatch */
void plugin_notify_view_map(struct view *view);
void plugin_notify_view_unmap(struct view *view);
void plugin_notify_view_destroy(struct view *view);
void plugin_notify_view_minimize(struct view *view, bool minimized);
void plugin_notify_view_focus(struct view *view, bool activated);
void plugin_notify_view_geometry(struct view *view,
	const struct wlr_box *old_geo, const struct wlr_box *new_geo,
	enum lab_plugin_geometry_reason reason);

/* Interactive move/resize & snap overlay dispatch */
void plugin_notify_interactive_begin(struct view *view, enum input_mode mode);
void plugin_notify_interactive_motion(struct view *view, enum input_mode mode,
	double cursor_x, double cursor_y);
void plugin_notify_interactive_end(struct view *view);
bool plugin_overlay_show(struct seat *seat, struct output *output,
	const struct wlr_box *box, bool is_region);
bool plugin_overlay_hide(struct seat *seat);

/* Window switcher (Alt+Tab) dispatch */
bool plugin_cycle_begin(void);
void plugin_cycle_update(void);
void plugin_cycle_finish(bool switch_focus);
bool plugin_cycle_pointer_motion(double lx, double ly);
bool plugin_cycle_pointer_button(double lx, double ly, uint32_t button,
	bool pressed);

#endif /* LABWC_PLUGIN_H */
