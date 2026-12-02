/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_FX_CONFIG_H
#define LABWC_FX_CONFIG_H

#include <stdbool.h>
#include "plugin.h"

struct fx_config {
	/* Blur & Liquid Glass */
	bool blur_enabled;
	int blur_passes;
	float blur_offset;
	bool blur_windows;
	bool blur_layers;
	float blur_alpha_threshold;
	char *blur_layer_exclude;
	char *blur_window_exclude;

	bool liquid_glass;
	bool glass_light_mode;
	float glass_refraction;
	float glass_dispersion;
	float glass_specular;
	float glass_saturation;
	float glass_thickness;
	float glass_noise;
	float glass_tint[4];
	float glass_rim[4];

	/* Rounded corners & shadows */
	int corner_radius; /* -1 inherits rc.corner_radius */
	bool round_csd;
	bool round_maximized;
	bool shadows_enabled;
	float shadow_sigma;
	float shadow_offset_y;
	float shadow_opacity;
	float border_width;
	float active_border_color[4];
	float inactive_border_color[4];

	/* Animations */
	bool animations_enabled;
	float spring_stiffness;
	float spring_damping;
	float open_scale;
	float close_scale;
	float minimize_scale;

	bool drag_animation;
	float drag_scale;
	float drag_tilt_max_deg;
	bool drag_inertia;

	bool snap_preview_animation;
	float snap_preview_tint[4];
	float snap_preview_rim[4];

	/* Denial-style Alt+Tab Switcher */
	bool switcher_enabled;
	bool switcher_backdrop_blur;
	float switcher_backdrop_dim;
	float switcher_card_radius;
	float switcher_active_scale;
	float switcher_inactive_scale;
	float switcher_accent[4];
};

void fx_config_load(struct fx_config *cfg, const struct lab_plugin_host *host,
	const struct lab_plugin_config *pcfg);
void fx_config_finish(struct fx_config *cfg);
bool fx_config_layer_excluded(const struct fx_config *cfg,
	const char *namespace);
bool fx_config_window_excluded(const struct fx_config *cfg,
	const char *app_id);

#endif /* LABWC_FX_CONFIG_H */
