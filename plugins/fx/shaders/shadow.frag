// SPDX-License-Identifier: GPL-2.0-only
#version 450

/*
 * Fast single-pass analytical Gaussian rounded-rectangle drop shadow
 * (based on Evan Wallace's erf approximation).
 */

layout(push_constant) uniform PC {
	vec4 dst_rect;
	vec4 src_uv;
	vec4 xform;
	vec4 p0;  /* box_w, box_h, corner_radius, sigma */
	vec4 p1;  /* box_origin_x_in_quad, box_origin_y_in_quad, spread, opacity */
	vec4 p2;  /* shadow_r, shadow_g, shadow_b, shadow_a */
	vec4 p3;  /* win_origin_x_in_quad, win_origin_y_in_quad, unused, unused */
	vec4 p4;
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

vec4
erf_approx(vec4 x)
{
	vec4 s = sign(x);
	vec4 a = abs(x);
	x = 1.0 + (0.278393 + (0.230389 + 0.078108 * (a * a)) * a) * a;
	x *= x;
	return s - s / (x * x);
}

float
rounded_box_shadow_x(float x, float y, float sigma, float corner, vec2 half_size)
{
	float delta = min(half_size.y - corner - abs(y), 0.0);
	float curved = half_size.x - corner + sqrt(max(0.0, corner * corner - delta * delta));
	vec2 integral = 0.5 + 0.5 * erf_approx(vec4(x + curved, x - curved, 0.0, 0.0)
		* (0.70710678 / max(sigma, 0.5))).xy;
	return integral.x - integral.y;
}

float
rounded_box_shadow(vec2 lower, vec2 upper, vec2 pt, float sigma, float corner)
{
	vec2 center = (lower + upper) * 0.5;
	vec2 half_size = (upper - lower) * 0.5;
	pt -= center;

	float low = pt.y - half_size.y;
	float high = pt.y + half_size.y;
	float start = clamp(-3.0 * sigma, low, high);
	float end = clamp(3.0 * sigma, low, high);

	float step_sz = (end - start) * 0.25;
	float y = start + step_sz * 0.5;
	float value = 0.0;
	for (int i = 0; i < 4; i++) {
		value += rounded_box_shadow_x(pt.x, pt.y - y, sigma, corner, half_size)
			* exp(-(y * y) / (2.0 * sigma * sigma)) * step_sz;
		y += step_sz;
	}
	return value / max(sqrt(6.2831853) * sigma, 0.001);
}

void
main(void)
{
	float corner = clamp(pc.p0.z, 0.0, min(pc.p0.x, pc.p0.y) * 0.5);
	/*
	 * Discard shadow fragments covered by the window's own interior:
	 * cuts ~85% of expensive erf() shadow shading & overdraw on multi-window
	 * desktops and prevents drop shadows from muddying translucent glass.
	 */
	vec2 win_p = (v_local_px - pc.p3.xy) - pc.p0.xy * 0.5;
	if (sd_rounded_box(win_p, pc.p0.xy * 0.5, corner) < -3.0) {
		discard;
	}

	vec2 lower = pc.p1.xy - vec2(pc.p1.z);
	vec2 upper = pc.p1.xy + pc.p0.xy + vec2(pc.p1.z);
	float sigma = max(pc.p0.w, 1.0);

	float a = rounded_box_shadow(lower, upper, v_local_px, sigma, corner);
	float alpha = clamp(a * pc.p2.a * pc.p1.w, 0.0, 1.0);
	out_color = vec4(pc.p2.rgb * alpha, alpha);
}
