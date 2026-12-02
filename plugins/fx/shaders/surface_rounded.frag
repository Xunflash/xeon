// SPDX-License-Identifier: GPL-2.0-only
#version 450

layout(set = 0, binding = 0) uniform sampler2D u_tex;

layout(push_constant) uniform PC {
	vec4 dst_rect;
	vec4 src_uv;
	vec4 xform;
	vec4 p0;  /* clip_w, clip_h, corner_radius, opacity */
	vec4 p1;  /* clip_origin_x_in_quad, clip_origin_y_in_quad, force_opaque, solid_mode */
	vec4 p2;  /* border_r, border_g, border_b, border_a (straight) */
	vec4 p3;  /* border_width, tint_amount, desaturate, unused */
	vec4 p4;  /* solid_or_tint_r, g, b, a (straight) */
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

void
main(void)
{
	vec4 color;
	if (pc.p1.w > 0.5) {
		color = vec4(pc.p4.rgb * pc.p4.a, pc.p4.a);
	} else {
		color = texture(u_tex, v_uv);
		if (pc.p1.z > 0.5) {
			color.a = 1.0;
		}
		if (pc.p3.y > 0.001) {
			color.rgb = mix(color.rgb, pc.p4.rgb * color.a, pc.p3.y);
		}
	}

	float mask = 1.0;
	float d = -1000.0;
	vec2 clip_size = pc.p0.xy;
	float radius = pc.p0.z;
	if (clip_size.x > 0.5 && clip_size.y > 0.5) {
		vec2 p = (v_local_px - pc.p1.xy) - clip_size * 0.5;
		d = sd_rounded_box(p, clip_size * 0.5, radius);
		if (radius > 0.25 || pc.p3.x > 0.05) {
			mask = smoothstep(0.65, -0.65, d);
		} else {
			mask = step(d, 0.0);
		}
	}

	/* Optional crisp anti-aliased inner hairline border */
	float bw = pc.p3.x;
	if (pc.p1.w > 0.5 && pc.p4.a <= 0.001) {
		/* Border-only quad: discard empty window interior before blending */
		if (bw <= 0.05 || pc.p2.a <= 0.001 || d < -(bw + 1.0) || mask <= 0.001) {
			discard;
		}
	}
	if (bw > 0.05 && pc.p2.a > 0.001) {
		float inner = smoothstep(-bw - 0.65, -bw + 0.65, d);
		float border_alpha = inner * mask * pc.p2.a;
		vec3 b_premul = pc.p2.rgb * border_alpha;
		color.rgb = b_premul + color.rgb * (1.0 - border_alpha);
		color.a = border_alpha + color.a * (1.0 - border_alpha);
	}

	float alpha_scale = mask * pc.p0.w;
	out_color = color * alpha_scale;
}
