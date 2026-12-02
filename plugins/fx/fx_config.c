// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#include "fx_config.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "common/mem.h"
#include "config/rcxml.h"

static bool
parse_bool_opt(const char *val, bool fallback)
{
	if (!val || !val[0]) {
		return fallback;
	}
	if (!strcasecmp(val, "yes") || !strcasecmp(val, "true")
			|| !strcmp(val, "1") || !strcasecmp(val, "on")) {
		return true;
	}
	if (!strcasecmp(val, "no") || !strcasecmp(val, "false")
			|| !strcmp(val, "0") || !strcasecmp(val, "off")) {
		return false;
	}
	return fallback;
}

static int
parse_int_opt(const char *val, int fallback, int min_v, int max_v)
{
	if (!val || !val[0]) {
		return fallback;
	}
	char *end = NULL;
	long n = strtol(val, &end, 10);
	if (end == val) {
		return fallback;
	}
	if (n < min_v) {
		return min_v;
	}
	if (n > max_v) {
		return max_v;
	}
	return (int)n;
}

static float
parse_float_opt(const char *val, float fallback, float min_v, float max_v)
{
	if (!val || !val[0]) {
		return fallback;
	}
	char *end = NULL;
	float f = strtof(val, &end);
	if (end == val) {
		return fallback;
	}
	if (f < min_v) {
		return min_v;
	}
	if (f > max_v) {
		return max_v;
	}
	return f;
}

static void
parse_hex_rgba(const char *val, float out[4])
{
	if (!val || val[0] != '#') {
		return;
	}
	size_t len = strlen(val + 1);
	if (len != 6 && len != 8) {
		return;
	}
	char *end = NULL;
	unsigned long hex = strtoul(val + 1, &end, 16);
	if (!end || *end != '\0') {
		return;
	}
	if (len == 6) {
		out[0] = ((hex >> 16) & 0xff) / 255.0f;
		out[1] = ((hex >> 8) & 0xff) / 255.0f;
		out[2] = (hex & 0xff) / 255.0f;
	} else {
		out[0] = ((hex >> 24) & 0xff) / 255.0f;
		out[1] = ((hex >> 16) & 0xff) / 255.0f;
		out[2] = ((hex >> 8) & 0xff) / 255.0f;
		out[3] = (hex & 0xff) / 255.0f;
	}
}

void
fx_config_load(struct fx_config *cfg, const struct lab_plugin_host *host,
		const struct lab_plugin_config *pcfg)
{
	memset(cfg, 0, sizeof(*cfg));

	/* Defaults tailored for dark modern glass + 120Hz tablet/desktop */
	cfg->blur_enabled = true;
	cfg->blur_passes = 3;
	cfg->blur_offset = 2.0f;
	cfg->blur_windows = true;
	cfg->blur_layers = true;
	cfg->blur_alpha_threshold = 0.04f;
	cfg->blur_layer_exclude = xstrdup("wallpaper,swww-daemon,hyprpaper,mpvpaper");
	cfg->blur_window_exclude = xstrdup(
		"chrome,chromium,firefox,brave,vivaldi,electron,code,vscode,"
		"mpv,vlc,obs,libreoffice,gimp,blender,steam");

	cfg->liquid_glass = true;
	cfg->glass_light_mode = false;
	cfg->glass_refraction = 10.0f;
	cfg->glass_dispersion = 2.2f;
	cfg->glass_specular = 0.42f;
	cfg->glass_saturation = 1.18f;
	cfg->glass_thickness = 26.0f;
	cfg->glass_noise = 0.014f;

	cfg->glass_tint[0] = 0.09f;
	cfg->glass_tint[1] = 0.11f;
	cfg->glass_tint[2] = 0.15f;
	cfg->glass_tint[3] = 0.28f;

	cfg->glass_rim[0] = 0.86f;
	cfg->glass_rim[1] = 0.93f;
	cfg->glass_rim[2] = 1.00f;
	cfg->glass_rim[3] = 0.24f;

	cfg->corner_radius = host && host->rc ? host->rc->corner_radius : 12;
	if (cfg->corner_radius <= 0) {
		cfg->corner_radius = 12;
	}
	cfg->round_csd = true;
	cfg->round_maximized = false;
	cfg->shadows_enabled = true;
	cfg->shadow_sigma = 18.0f;
	cfg->shadow_offset_y = 8.0f;
	cfg->shadow_opacity = 0.42f;
	cfg->border_width = 1.0f;
	cfg->active_border_color[0] = 0.72f;
	cfg->active_border_color[1] = 0.84f;
	cfg->active_border_color[2] = 1.00f;
	cfg->active_border_color[3] = 0.32f;
	cfg->inactive_border_color[0] = 1.00f;
	cfg->inactive_border_color[1] = 1.00f;
	cfg->inactive_border_color[2] = 1.00f;
	cfg->inactive_border_color[3] = 0.12f;

	cfg->animations_enabled = true;
	cfg->spring_stiffness = 360.0f;
	cfg->spring_damping = 30.0f;
	cfg->open_scale = 0.88f;
	cfg->close_scale = 0.88f;
	cfg->minimize_scale = 0.28f;

	cfg->drag_animation = true;
	cfg->drag_scale = 1.016f;
	cfg->drag_tilt_max_deg = 2.6f;
	cfg->drag_inertia = true;

	cfg->snap_preview_animation = true;
	cfg->snap_preview_tint[0] = 0.24f;
	cfg->snap_preview_tint[1] = 0.54f;
	cfg->snap_preview_tint[2] = 0.96f;
	cfg->snap_preview_tint[3] = 0.22f;
	cfg->snap_preview_rim[0] = 0.62f;
	cfg->snap_preview_rim[1] = 0.83f;
	cfg->snap_preview_rim[2] = 1.00f;
	cfg->snap_preview_rim[3] = 0.72f;

	cfg->switcher_enabled = true;
	cfg->switcher_backdrop_blur = true;
	cfg->switcher_backdrop_dim = 0.42f;
	cfg->switcher_card_radius = 16.0f;
	cfg->switcher_active_scale = 1.06f;
	cfg->switcher_inactive_scale = 0.86f;
	cfg->switcher_accent[0] = 0.52f;
	cfg->switcher_accent[1] = 0.78f;
	cfg->switcher_accent[2] = 1.00f;
	cfg->switcher_accent[3] = 0.88f;

	if (!host || !host->get_option || !pcfg) {
		return;
	}

	const char *v;

	v = host->get_option(pcfg, "blur", NULL);
	if (v) {
		cfg->blur_enabled = parse_bool_opt(v, cfg->blur_enabled);
	}
	v = host->get_option(pcfg, "blur_passes", NULL);
	if (v) {
		cfg->blur_passes = parse_int_opt(v, cfg->blur_passes, 1, 4);
	}
	v = host->get_option(pcfg, "blur_offset", NULL);
	if (v) {
		cfg->blur_offset = parse_float_opt(v, cfg->blur_offset, 0.5f, 5.0f);
	}
	v = host->get_option(pcfg, "blur_windows", NULL);
	if (v) {
		cfg->blur_windows = parse_bool_opt(v, cfg->blur_windows);
	}
	v = host->get_option(pcfg, "blur_layers", NULL);
	if (v) {
		cfg->blur_layers = parse_bool_opt(v, cfg->blur_layers);
	}
	v = host->get_option(pcfg, "blur_alpha_threshold", NULL);
	if (v) {
		cfg->blur_alpha_threshold = parse_float_opt(v,
			cfg->blur_alpha_threshold, 0.005f, 0.5f);
	}
	v = host->get_option(pcfg, "blur_layer_exclude", NULL);
	if (v) {
		xstrdup_replace(cfg->blur_layer_exclude, v);
	}
	v = host->get_option(pcfg, "blur_window_exclude", NULL);
	if (v) {
		xstrdup_replace(cfg->blur_window_exclude, v);
	}

	v = host->get_option(pcfg, "liquid_glass", NULL);
	if (v) {
		cfg->liquid_glass = parse_bool_opt(v, cfg->liquid_glass);
	}
	v = host->get_option(pcfg, "glass_mode", NULL);
	if (v && !strcasecmp(v, "light")) {
		cfg->glass_light_mode = true;
		cfg->glass_tint[0] = 0.94f;
		cfg->glass_tint[1] = 0.96f;
		cfg->glass_tint[2] = 0.99f;
		cfg->glass_tint[3] = 0.24f;
		cfg->glass_rim[0] = 1.00f;
		cfg->glass_rim[1] = 1.00f;
		cfg->glass_rim[2] = 1.00f;
		cfg->glass_rim[3] = 0.42f;
	}
	v = host->get_option(pcfg, "glass_refraction", NULL);
	if (v) {
		cfg->glass_refraction = parse_float_opt(v, cfg->glass_refraction, 0.0f, 32.0f);
	}
	v = host->get_option(pcfg, "glass_dispersion", NULL);
	if (v) {
		cfg->glass_dispersion = parse_float_opt(v, cfg->glass_dispersion, 0.0f, 10.0f);
	}
	v = host->get_option(pcfg, "glass_specular", NULL);
	if (v) {
		cfg->glass_specular = parse_float_opt(v, cfg->glass_specular, 0.0f, 1.5f);
	}
	v = host->get_option(pcfg, "glass_saturation", NULL);
	if (v) {
		cfg->glass_saturation = parse_float_opt(v, cfg->glass_saturation, 0.5f, 2.0f);
	}
	v = host->get_option(pcfg, "glass_thickness", NULL);
	if (v) {
		cfg->glass_thickness = parse_float_opt(v, cfg->glass_thickness, 4.0f, 80.0f);
	}
	v = host->get_option(pcfg, "glass_tint", NULL);
	if (v) {
		parse_hex_rgba(v, cfg->glass_tint);
	}
	v = host->get_option(pcfg, "glass_rim", NULL);
	if (v) {
		parse_hex_rgba(v, cfg->glass_rim);
	}

	v = host->get_option(pcfg, "corner_radius", NULL);
	if (v) {
		cfg->corner_radius = parse_int_opt(v, cfg->corner_radius, 0, 64);
	}
	v = host->get_option(pcfg, "round_csd", NULL);
	if (v) {
		cfg->round_csd = parse_bool_opt(v, cfg->round_csd);
	}
	v = host->get_option(pcfg, "round_maximized", NULL);
	if (v) {
		cfg->round_maximized = parse_bool_opt(v, cfg->round_maximized);
	}
	v = host->get_option(pcfg, "shadows", NULL);
	if (v) {
		cfg->shadows_enabled = parse_bool_opt(v, cfg->shadows_enabled);
	}
	v = host->get_option(pcfg, "shadow_sigma", NULL);
	if (v) {
		cfg->shadow_sigma = parse_float_opt(v, cfg->shadow_sigma, 2.0f, 64.0f);
	}
	v = host->get_option(pcfg, "shadow_opacity", NULL);
	if (v) {
		cfg->shadow_opacity = parse_float_opt(v, cfg->shadow_opacity, 0.0f, 1.0f);
	}
	v = host->get_option(pcfg, "border_width", NULL);
	if (v) {
		cfg->border_width = parse_float_opt(v, cfg->border_width, 0.0f, 6.0f);
	}

	v = host->get_option(pcfg, "animations", NULL);
	if (v) {
		cfg->animations_enabled = parse_bool_opt(v, cfg->animations_enabled);
	}
	v = host->get_option(pcfg, "spring_stiffness", NULL);
	if (v) {
		cfg->spring_stiffness = parse_float_opt(v, cfg->spring_stiffness, 60.0f, 1200.0f);
	}
	v = host->get_option(pcfg, "spring_damping", NULL);
	if (v) {
		cfg->spring_damping = parse_float_opt(v, cfg->spring_damping, 5.0f, 120.0f);
	}
	v = host->get_option(pcfg, "open_scale", NULL);
	if (v) {
		cfg->open_scale = parse_float_opt(v, cfg->open_scale, 0.3f, 1.0f);
	}
	v = host->get_option(pcfg, "close_scale", NULL);
	if (v) {
		cfg->close_scale = parse_float_opt(v, cfg->close_scale, 0.3f, 1.0f);
	}
	v = host->get_option(pcfg, "minimize_scale", NULL);
	if (v) {
		cfg->minimize_scale = parse_float_opt(v, cfg->minimize_scale, 0.05f, 0.9f);
	}
	v = host->get_option(pcfg, "drag_animation", NULL);
	if (v) {
		cfg->drag_animation = parse_bool_opt(v, cfg->drag_animation);
	}
	v = host->get_option(pcfg, "drag_scale", NULL);
	if (v) {
		cfg->drag_scale = parse_float_opt(v, cfg->drag_scale, 1.0f, 1.08f);
	}
	v = host->get_option(pcfg, "drag_tilt", NULL);
	if (v) {
		cfg->drag_tilt_max_deg = parse_float_opt(v, cfg->drag_tilt_max_deg, 0.0f, 10.0f);
	}
	v = host->get_option(pcfg, "drag_inertia", NULL);
	if (v) {
		cfg->drag_inertia = parse_bool_opt(v, cfg->drag_inertia);
	}
	v = host->get_option(pcfg, "snap_preview_animation", NULL);
	if (v) {
		cfg->snap_preview_animation = parse_bool_opt(v, cfg->snap_preview_animation);
	}
	v = host->get_option(pcfg, "snap_preview_tint", NULL);
	if (v) {
		parse_hex_rgba(v, cfg->snap_preview_tint);
	}
	v = host->get_option(pcfg, "snap_preview_rim", NULL);
	if (v) {
		parse_hex_rgba(v, cfg->snap_preview_rim);
	}

	v = host->get_option(pcfg, "switcher", NULL);
	if (v) {
		cfg->switcher_enabled = parse_bool_opt(v, cfg->switcher_enabled);
	}
	v = host->get_option(pcfg, "switcher_backdrop_blur", NULL);
	if (v) {
		cfg->switcher_backdrop_blur = parse_bool_opt(v, cfg->switcher_backdrop_blur);
	}
	v = host->get_option(pcfg, "switcher_backdrop_dim", NULL);
	if (v) {
		cfg->switcher_backdrop_dim = parse_float_opt(v,
			cfg->switcher_backdrop_dim, 0.0f, 0.9f);
	}
	v = host->get_option(pcfg, "switcher_card_radius", NULL);
	if (v) {
		cfg->switcher_card_radius = parse_float_opt(v,
			cfg->switcher_card_radius, 0.0f, 40.0f);
	}
	v = host->get_option(pcfg, "switcher_accent", NULL);
	if (v) {
		parse_hex_rgba(v, cfg->switcher_accent);
	}
}

void
fx_config_finish(struct fx_config *cfg)
{
	zfree(cfg->blur_layer_exclude);
	zfree(cfg->blur_window_exclude);
}

static bool
is_id_sep(char c)
{
	return c == '\0' || c == '.' || c == '-' || c == '_' || c == ' ';
}

static bool
token_matches_id(const char *tok, size_t tok_len, const char *value,
		size_t val_len, bool allow_segment)
{
	if (tok_len == val_len && strncasecmp(tok, value, tok_len) == 0) {
		return true;
	}
	if (!allow_segment || val_len < tok_len) {
		return false;
	}
	/* Match segment at start, or after '.', '-', '_', ' ' (e.g. com.example.App) */
	for (size_t i = 0; i + tok_len <= val_len; i++) {
		if (i > 0 && !is_id_sep(value[i - 1])) {
			continue;
		}
		if (strncasecmp(value + i, tok, tok_len) == 0
				&& (i + tok_len == val_len || is_id_sep(value[i + tok_len]))) {
			return true;
		}
	}
	return false;
}

static bool
csv_list_matches(const char *list, const char *value, bool allow_segment)
{
	if (!list || !list[0] || !value || !value[0]) {
		return false;
	}
	const char *p = list;
	size_t val_len = strlen(value);
	while (*p) {
		while (*p && (*p == ',' || isspace((unsigned char)*p))) {
			p++;
		}
		const char *start = p;
		while (*p && *p != ',') {
			p++;
		}
		const char *end = p;
		while (end > start && isspace((unsigned char)end[-1])) {
			end--;
		}
		size_t tok_len = (size_t)(end - start);
		if (tok_len == 0) {
			continue;
		}
		if (token_matches_id(start, tok_len, value, val_len, allow_segment)) {
			return true;
		}
	}
	return false;
}

bool
fx_config_layer_excluded(const struct fx_config *cfg, const char *namespace)
{
	return csv_list_matches(cfg->blur_layer_exclude, namespace, false);
}

bool
fx_config_window_excluded(const struct fx_config *cfg, const char *app_id)
{
	return csv_list_matches(cfg->blur_window_exclude, app_id, true);
}
