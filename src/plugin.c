// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#include "plugin.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>
#include "common/list.h"
#include "common/macros.h"
#include "common/mem.h"
#include "config/rcxml.h"
#include "labwc.h"
#include "output.h"

#ifndef XEON_PLUGIN_DIR
#define XEON_PLUGIN_DIR "/usr/local/lib/xeon/plugins"
#endif

struct loaded_plugin {
	struct wl_list link;
	char *name;
	char *source_path;
	char *staged_path;
	void *dl_handle;
	const struct lab_plugin_descriptor *desc;
	void *data;
	struct lab_plugin_hooks hooks;
};

static struct wl_list loaded_plugins = { &loaded_plugins, &loaded_plugins };
static bool manager_initialized;
static uint64_t reload_generation;
static char stage_dir[PATH_MAX];

static void
schedule_all_outputs(void)
{
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		if (output_is_usable(output)) {
			wlr_output_schedule_frame(output->wlr_output);
		}
	}
}

void
plugin_config_free(struct lab_plugin_config *cfg)
{
	if (!cfg) {
		return;
	}
	struct lab_plugin_option *opt, *tmp;
	wl_list_for_each_safe(opt, tmp, &cfg->options, link) {
		wl_list_remove(&opt->link);
		zfree(opt->key);
		zfree(opt->value);
		free(opt);
	}
	zfree(cfg->name);
	zfree(cfg->path);
	free(cfg);
}

const char *
plugin_config_get_option(const struct lab_plugin_config *cfg,
		const char *key, const char *fallback)
{
	if (!cfg || !key) {
		return fallback;
	}
	struct lab_plugin_option *opt;
	wl_list_for_each(opt, &cfg->options, link) {
		if (opt->key && !strcasecmp(opt->key, key)) {
			return opt->value ? opt->value : fallback;
		}
	}
	return fallback;
}

static bool
ensure_stage_dir(void)
{
	if (stage_dir[0]) {
		return true;
	}
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	if (!runtime || !runtime[0]) {
		runtime = "/tmp";
	}
	int n = snprintf(stage_dir, sizeof(stage_dir),
		"%s/xeon-plugins-%ld", runtime, (long)getpid());
	if (n < 0 || (size_t)n >= sizeof(stage_dir)) {
		stage_dir[0] = '\0';
		return false;
	}
	if (mkdir(stage_dir, 0700) < 0 && errno != EEXIST) {
		wlr_log_errno(WLR_ERROR, "failed to create plugin stage dir %s",
			stage_dir);
		stage_dir[0] = '\0';
		return false;
	}
	return true;
}

/*
 * Copy the shared object to a per-generation path before dlopen() so that
 * rebuilding a plugin in-place and triggering hot-reload always loads the new
 * binary instead of hitting ld.so's cached inode/soname handle or SIGBUS.
 */
static bool
stage_plugin_binary(const char *src_path, const char *name,
		char *dst_path, size_t dst_size)
{
	if (!ensure_stage_dir()) {
		return false;
	}

	const char *safe_name = (name && name[0]) ? name : "plugin";
	reload_generation++;
	int n = snprintf(dst_path, dst_size, "%s/%s-%llu.so",
		stage_dir, safe_name, (unsigned long long)reload_generation);
	if (n < 0 || (size_t)n >= dst_size) {
		return false;
	}

	int src_fd = open(src_path, O_RDONLY | O_CLOEXEC);
	if (src_fd < 0) {
		wlr_log_errno(WLR_ERROR, "failed to open plugin %s", src_path);
		return false;
	}

	int dst_fd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
		0700);
	if (dst_fd < 0) {
		wlr_log_errno(WLR_ERROR, "failed to create staged plugin %s",
			dst_path);
		close(src_fd);
		return false;
	}

	char buf[16384];
	ssize_t r;
	bool ok = true;
	while ((r = read(src_fd, buf, sizeof(buf))) > 0) {
		ssize_t written = 0;
		while (written < r) {
			ssize_t w = write(dst_fd, buf + written,
				(size_t)(r - written));
			if (w < 0) {
				if (errno == EINTR) {
					continue;
				}
				ok = false;
				break;
			}
			written += w;
		}
		if (!ok) {
			break;
		}
	}
	if (r < 0) {
		ok = false;
	}

	close(src_fd);
	close(dst_fd);
	if (!ok) {
		unlink(dst_path);
	}
	return ok;
}

static bool
resolve_plugin_path(const struct lab_plugin_config *cfg,
		char *out_path, size_t out_size)
{
	if (cfg->path && cfg->path[0]) {
		if (cfg->path[0] == '~' && cfg->path[1] == '/') {
			const char *home = getenv("HOME");
			if (!home) {
				return false;
			}
			int n = snprintf(out_path, out_size, "%s/%s",
				home, cfg->path + 2);
			return n > 0 && (size_t)n < out_size
				&& access(out_path, R_OK) == 0;
		}
		int n = snprintf(out_path, out_size, "%s", cfg->path);
		return n > 0 && (size_t)n < out_size
			&& access(out_path, R_OK) == 0;
	}

	if (!cfg->name || !cfg->name[0]) {
		return false;
	}

	const char *env_dir = getenv("XEON_PLUGIN_DIR");
	if (!env_dir || !env_dir[0]) {
		env_dir = getenv("LABWC_PLUGIN_DIR");
	}
	const char *home = getenv("HOME");
	const char *search_dirs[10];
	size_t n_dirs = 0;

	char user_cfg_dir[PATH_MAX];
	char user_lib_dir[PATH_MAX];
	char legacy_cfg_dir[PATH_MAX];
	char legacy_lib_dir[PATH_MAX];

	if (env_dir && env_dir[0]) {
		search_dirs[n_dirs++] = env_dir;
	}
	if (home && home[0]) {
		if (snprintf(user_cfg_dir, sizeof(user_cfg_dir),
				"%s/.config/xeon/plugins", home)
				< (int)sizeof(user_cfg_dir)) {
			search_dirs[n_dirs++] = user_cfg_dir;
		}
		if (snprintf(user_lib_dir, sizeof(user_lib_dir),
				"%s/.local/lib/xeon/plugins", home)
				< (int)sizeof(user_lib_dir)) {
			search_dirs[n_dirs++] = user_lib_dir;
		}
		if (snprintf(legacy_cfg_dir, sizeof(legacy_cfg_dir),
				"%s/.config/labwc/plugins", home)
				< (int)sizeof(legacy_cfg_dir)) {
			search_dirs[n_dirs++] = legacy_cfg_dir;
		}
		if (snprintf(legacy_lib_dir, sizeof(legacy_lib_dir),
				"%s/.local/lib/labwc/plugins", home)
				< (int)sizeof(legacy_lib_dir)) {
			search_dirs[n_dirs++] = legacy_lib_dir;
		}
	}
	search_dirs[n_dirs++] = XEON_PLUGIN_DIR;
	search_dirs[n_dirs++] = "/usr/local/lib/xeon/plugins";
	search_dirs[n_dirs++] = "/usr/lib/xeon/plugins";

	static const char * const patterns[] = {
		"%s/libxeon-%s.so",
		"%s/xeon-%s.so",
		"%s/liblabwc-%s.so",
		"%s/labwc-%s.so",
		"%s/%s.so",
	};

	for (size_t i = 0; i < n_dirs; i++) {
		for (size_t j = 0; j < ARRAY_SIZE(patterns); j++) {
			int n = snprintf(out_path, out_size, patterns[j],
				search_dirs[i], cfg->name);
			if (n > 0 && (size_t)n < out_size
					&& access(out_path, R_OK) == 0) {
				return true;
			}
		}
	}
	return false;
}

static void
unload_plugin(struct loaded_plugin *plugin)
{
	if (plugin->desc && plugin->desc->fini) {
		plugin->desc->fini(plugin->data);
	}
	if (plugin->dl_handle) {
		dlclose(plugin->dl_handle);
	}
	if (plugin->staged_path) {
		unlink(plugin->staged_path);
	}
	wl_list_remove(&plugin->link);
	zfree(plugin->name);
	zfree(plugin->source_path);
	zfree(plugin->staged_path);
	free(plugin);
}

static void
unload_all_plugins(void)
{
	struct loaded_plugin *plugin, *tmp;
	wl_list_for_each_safe(plugin, tmp, &loaded_plugins, link) {
		wlr_log(WLR_INFO, "unloading plugin '%s'",
			plugin->name ? plugin->name : "unknown");
		unload_plugin(plugin);
	}
}

static void
load_one_plugin(const struct lab_plugin_config *cfg)
{
	if (!cfg->enabled) {
		return;
	}

	char resolved[PATH_MAX];
	if (!resolve_plugin_path(cfg, resolved, sizeof(resolved))) {
		wlr_log(WLR_ERROR, "plugin '%s' not found (path='%s')",
			cfg->name ? cfg->name : "(unnamed)",
			cfg->path ? cfg->path : "");
		return;
	}

	char staged[PATH_MAX];
	if (!stage_plugin_binary(resolved, cfg->name, staged, sizeof(staged))) {
		wlr_log(WLR_ERROR, "failed to stage plugin binary %s", resolved);
		return;
	}

	void *handle = dlopen(staged, RTLD_NOW | RTLD_LOCAL);
	if (!handle) {
		wlr_log(WLR_ERROR, "dlopen(%s) failed: %s", resolved, dlerror());
		unlink(staged);
		return;
	}

	dlerror();
	lab_plugin_get_descriptor_fn get_desc =
		(lab_plugin_get_descriptor_fn)dlsym(handle,
			LAB_PLUGIN_ENTRY_SYMBOL);
	const char *sym_err = dlerror();
	if (sym_err || !get_desc) {
		wlr_log(WLR_ERROR, "plugin %s missing symbol %s: %s",
			resolved, LAB_PLUGIN_ENTRY_SYMBOL,
			sym_err ? sym_err : "null");
		dlclose(handle);
		unlink(staged);
		return;
	}

	const struct lab_plugin_descriptor *desc = get_desc();
	if (!desc || desc->api_version != LAB_PLUGIN_API_VERSION) {
		wlr_log(WLR_ERROR,
			"plugin %s ABI mismatch (got %u, expected %u)",
			resolved, desc ? desc->api_version : 0,
			LAB_PLUGIN_API_VERSION);
		dlclose(handle);
		unlink(staged);
		return;
	}

	struct loaded_plugin *entry = znew(*entry);
	entry->name = xstrdup(desc->name ? desc->name
		: (cfg->name ? cfg->name : "plugin"));
	entry->source_path = xstrdup(resolved);
	entry->staged_path = xstrdup(staged);
	entry->dl_handle = handle;
	entry->desc = desc;

	struct lab_plugin_host host = {
		.api_version = LAB_PLUGIN_API_VERSION,
		.server = &server,
		.rc = &rc,
		.get_option = plugin_config_get_option,
		.schedule_all_outputs = schedule_all_outputs,
	};

	if (desc->init) {
		entry->data = desc->init(&host, cfg, &entry->hooks);
		if (!entry->data) {
			wlr_log(WLR_ERROR, "plugin '%s' init failed", entry->name);
			dlclose(handle);
			unlink(staged);
			zfree(entry->name);
			zfree(entry->source_path);
			zfree(entry->staged_path);
			free(entry);
			return;
		}
	}

	wl_list_append(&loaded_plugins, &entry->link);
	wlr_log(WLR_INFO, "loaded plugin '%s' v%s from %s",
		entry->name, desc->version ? desc->version : "0", resolved);
}

static void
load_configured_plugins(void)
{
	if (!rc.plugins_enabled) {
		return;
	}

	struct lab_plugin_config *cfg;
	wl_list_for_each(cfg, &rc.plugins, link) {
		load_one_plugin(cfg);
	}
}

void
plugin_manager_init(void)
{
	if (manager_initialized) {
		return;
	}
	wl_list_init(&loaded_plugins);
	manager_initialized = true;
	load_configured_plugins();
	schedule_all_outputs();
}

void
plugin_manager_reload(void)
{
	if (!manager_initialized) {
		return;
	}
	wlr_log(WLR_INFO, "hot-reloading xeon plugins");
	unload_all_plugins();
	load_configured_plugins();
	schedule_all_outputs();
}

void
plugin_manager_finish(void)
{
	if (!manager_initialized) {
		return;
	}
	unload_all_plugins();
	if (stage_dir[0]) {
		rmdir(stage_dir);
		stage_dir[0] = '\0';
	}
	manager_initialized = false;
}

bool
plugin_output_needs_frame(struct output *output)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.output_needs_frame
				&& plugin->hooks.output_needs_frame(plugin->data, output)) {
			return true;
		}
	}
	return false;
}

bool
plugin_output_render(struct wlr_scene_output *scene_output,
		struct wlr_output_state *state)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.output_render
				&& plugin->hooks.output_render(plugin->data,
					scene_output, state)) {
			return true;
		}
	}
	return false;
}

void
plugin_notify_output_destroy(struct output *output)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.output_destroy) {
			plugin->hooks.output_destroy(plugin->data, output);
		}
	}
}

void
plugin_notify_renderer_lost(void)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.renderer_lost) {
			plugin->hooks.renderer_lost(plugin->data);
		}
	}
}

void
plugin_notify_view_map(struct view *view)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.view_map) {
			plugin->hooks.view_map(plugin->data, view);
		}
	}
}

void
plugin_notify_view_unmap(struct view *view)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.view_unmap) {
			plugin->hooks.view_unmap(plugin->data, view);
		}
	}
}

void
plugin_notify_view_destroy(struct view *view)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.view_destroy) {
			plugin->hooks.view_destroy(plugin->data, view);
		}
	}
}

void
plugin_notify_view_minimize(struct view *view, bool minimized)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.view_minimize) {
			plugin->hooks.view_minimize(plugin->data, view, minimized);
		}
	}
}

void
plugin_notify_view_focus(struct view *view, bool activated)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.view_focus) {
			plugin->hooks.view_focus(plugin->data, view, activated);
		}
	}
}

void
plugin_notify_view_geometry(struct view *view,
		const struct wlr_box *old_geo, const struct wlr_box *new_geo,
		enum lab_plugin_geometry_reason reason)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.view_geometry) {
			plugin->hooks.view_geometry(plugin->data, view,
				old_geo, new_geo, reason);
		}
	}
}

void
plugin_notify_interactive_begin(struct view *view, enum input_mode mode)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.interactive_begin) {
			plugin->hooks.interactive_begin(plugin->data, view, mode);
		}
	}
}

void
plugin_notify_interactive_motion(struct view *view, enum input_mode mode,
		double cursor_x, double cursor_y)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.interactive_motion) {
			plugin->hooks.interactive_motion(plugin->data, view, mode,
				cursor_x, cursor_y);
		}
	}
}

void
plugin_notify_interactive_end(struct view *view)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.interactive_end) {
			plugin->hooks.interactive_end(plugin->data, view);
		}
	}
}

bool
plugin_overlay_show(struct seat *seat, struct output *output,
		const struct wlr_box *box, bool is_region)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.overlay_show
				&& plugin->hooks.overlay_show(plugin->data, seat,
					output, box, is_region)) {
			return true;
		}
	}
	return false;
}

bool
plugin_overlay_hide(struct seat *seat)
{
	bool handled = false;
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.overlay_hide
				&& plugin->hooks.overlay_hide(plugin->data, seat)) {
			handled = true;
		}
	}
	return handled;
}

bool
plugin_cycle_begin(void)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.cycle_begin
				&& plugin->hooks.cycle_begin(plugin->data)) {
			return true;
		}
	}
	return false;
}

void
plugin_cycle_update(void)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.cycle_update) {
			plugin->hooks.cycle_update(plugin->data);
		}
	}
}

void
plugin_cycle_finish(bool switch_focus)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.cycle_finish) {
			plugin->hooks.cycle_finish(plugin->data, switch_focus);
		}
	}
}

bool
plugin_cycle_pointer_motion(double lx, double ly)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.cycle_pointer_motion
				&& plugin->hooks.cycle_pointer_motion(plugin->data,
					lx, ly)) {
			return true;
		}
	}
	return false;
}

bool
plugin_cycle_pointer_button(double lx, double ly, uint32_t button,
		bool pressed)
{
	struct loaded_plugin *plugin;
	wl_list_for_each(plugin, &loaded_plugins, link) {
		if (plugin->hooks.cycle_pointer_button
				&& plugin->hooks.cycle_pointer_button(plugin->data,
					lx, ly, button, pressed)) {
			return true;
		}
	}
	return false;
}
