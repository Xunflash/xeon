// SPDX-License-Identifier: GPL-2.0-only
#version 450

/*
 * Frosted Dual-Kawase Blur + Liquid Glass optical shader.
 * Combines blurred backdrop, curved-bezel UV refraction, subtle chromatic
 * dispersion, saturation vibrancy, Fresnel specular catch-lights, and
 * optional surface-alpha masking for 100% compatibility with floating
 * layer-shell panels/docks (DMS, Waybar, Quickshell, etc.).
 */

layout(set = 0, binding = 0) uniform sampler2D u_blur;
layout(set = 0, binding = 1) uniform sampler2D u_raw;
layout(set = 0, binding = 2) uniform sampler2D u_mask;

layout(push_constant) uniform PC {
	vec4 dst_rect;
	vec4 src_uv;
	vec4 xform;      /* out_w, out_h, tilt_rad, tex_transform */
	vec4 p0;         /* box_w, box_h, corner_radius, opacity */
	vec4 p1;         /* refraction_px, dispersion_px, specular_strength, saturation */
	vec4 p2;         /* tint_r, tint_g, tint_b, tint_alpha */
	vec4 p3;         /* rim_r, rim_g, rim_b, rim_strength */
	vec4 p4;         /* use_mask_tex, mask_alpha_thresh, glass_thickness_px, noise */
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec2 v_screen_uv;
layout(location = 2) in vec2 v_local_px;

layout(location = 0) out vec4 out_color;

float
sd_rounded_box(vec2 p, vec2 half_size, float r)
{
	float rad = clamp(r, 0.0, min(half_size.x, half_size.y));
	vec2 q = abs(p) - half_size + vec2(rad);
	return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - rad;
}

vec2
sd_rounded_box_grad(vec2 p, vec2 half_size, float r)
{
	float eps = 1.0;
	float gx = sd_rounded_box(p + vec2(eps, 0.0), half_size, r)
		- sd_rounded_box(p - vec2(eps, 0.0), half_size, r);
	float gy = sd_rounded_box(p + vec2(0.0, eps), half_size, r)
		- sd_rounded_box(p - vec2(0.0, eps), half_size, r);
	vec2 g = vec2(gx, gy);
	float len = length(g);
	return len > 0.0001 ? (g / len) : vec2(0.0, -1.0);
}

float
hash12(vec2 p)
{
	vec3 p3 = fract(vec3(p.xyx) * 0.1031);
	p3 += dot(p3, p3.yzx + 33.33);
	return fract((p3.x + p3.y) * p3.z);
}

vec3
adjust_saturation(vec3 rgb, float sat)
{
	float luma = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
	return mix(vec3(luma), rgb, sat);
}

void
main(void)
{
	vec2 box_size = pc.p0.xy;
	float radius = pc.p0.z;
	float opacity = pc.p0.w;

	vec2 p = v_local_px - box_size * 0.5;
	float d = sd_rounded_box(p, box_size * 0.5, radius);
	float shape_mask = smoothstep(0.75, -0.75, d);

	if (shape_mask <= 0.001 || opacity <= 0.001) {
		discard;
	}

	/* Optional surface-alpha mask so floating layer-shell transparent margins never blur */
	if (pc.p4.x > 0.5) {
		float surf_a = texture(u_mask, v_uv).a;
		float thresh = max(pc.p4.y, 0.005);
		float alpha_mask = smoothstep(thresh * 0.25, thresh, surf_a);
		shape_mask *= alpha_mask;
		if (shape_mask <= 0.001) {
			discard;
		}
	}

	vec2 inv_out = 1.0 / max(pc.xform.xy, vec2(1.0));
	float thickness = max(pc.p4.z, 2.0);
	float edge_dist = max(-d, 0.0);
	float rim_t = clamp(1.0 - edge_dist / thickness, 0.0, 1.0);

	/* Liquid glass curved-bezel refraction + subtle chromatic dispersion */
	float refract_px = pc.p1.x;
	float disp_px = pc.p1.y;
	vec2 n = vec2(0.0, -1.0);
	vec3 blurred;
	if (rim_t > 0.001 && (refract_px > 0.05 || disp_px > 0.05)) {
		n = sd_rounded_box_grad(p, box_size * 0.5, radius);

		float bend = rim_t * rim_t * (3.0 - 2.0 * rim_t);
		vec2 base_offset = -n * (bend * refract_px) * inv_out;
		vec2 disp_offset = -n * (rim_t * rim_t * disp_px) * inv_out;

		vec2 uv_r = clamp(v_screen_uv + base_offset + disp_offset, vec2(0.001), vec2(0.999));
		vec2 uv_g = clamp(v_screen_uv + base_offset, vec2(0.001), vec2(0.999));
		vec2 uv_b = clamp(v_screen_uv + base_offset - disp_offset, vec2(0.001), vec2(0.999));

		blurred = vec3(
			texture(u_blur, uv_r).r,
			texture(u_blur, uv_g).g,
			texture(u_blur, uv_b).b
		);

		/* Blend subtle crisp refracted detail right along the curved optical bezel */
		if (refract_px > 0.25) {
			vec3 raw_refract = vec3(
				texture(u_raw, uv_r).r,
				texture(u_raw, uv_g).g,
				texture(u_raw, uv_b).b
			);
			float lens_clarity = clamp(pow(rim_t, 2.6) * 0.42, 0.0, 0.45);
			blurred = mix(blurred, raw_refract, lens_clarity);
		}
	} else {
		/* Interior fast path: 1 texture tap instead of 6 + 4 SDF calls */
		blurred = texture(u_blur, v_screen_uv).rgb;
	}

	/* Saturation vibrancy boost + adaptive dark/light glass tint */
	vec3 glass = adjust_saturation(blurred, pc.p1.w);
	glass = mix(glass, pc.p2.rgb, pc.p2.a);

	/* Fresnel specular catch-light & luminous inner bevel */
	float spec_strength = pc.p1.z;
	float rim_strength = pc.p3.w;
	if ((spec_strength > 0.001 || rim_strength > 0.001) && edge_dist < thickness * 1.6) {
		if (rim_t <= 0.001 || (refract_px <= 0.05 && disp_px <= 0.05)) {
			n = sd_rounded_box_grad(p, box_size * 0.5, radius);
		}
		vec2 key_dir = normalize(vec2(-0.62, -0.78));
		float dir_light = clamp(dot(n, key_dir), 0.0, 1.0);
		float bounce_light = clamp(dot(n, -key_dir), 0.0, 1.0);

		/* Crisp outer 1.5px optical edge highlight */
		float edge_bevel = exp(-edge_dist * 0.55);
		/* Soft inner glass depth sheen */
		float inner_sheen = exp(-edge_dist / max(thickness * 0.38, 2.0));

		float spec = edge_bevel * (0.30 + 0.70 * dir_light + 0.22 * bounce_light)
			+ inner_sheen * (0.14 * dir_light + 0.06 * bounce_light);
		glass += pc.p3.rgb * (spec * spec_strength);

		/* Dedicated border accent glow (e.g., active Alt+Tab card / snap box) */
		if (rim_strength > 0.001) {
			float border_line = smoothstep(-2.4, -0.3, d) * shape_mask;
			glass = mix(glass, pc.p3.rgb, clamp(border_line * rim_strength, 0.0, 0.9));
		}
	}

	/* Subtle film-grain dither to eliminate 8-bit banding */
	if (pc.p4.w > 0.0001) {
		float grain = (hash12(gl_FragCoord.xy) - 0.5) * pc.p4.w;
		glass += vec3(grain);
	}

	glass = clamp(glass, 0.0, 1.0);
	float final_alpha = shape_mask * opacity;
	out_color = vec4(glass * final_alpha, final_alpha);
}
