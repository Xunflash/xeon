// SPDX-License-Identifier: GPL-2.0-only
#version 450

layout(set = 0, binding = 0) uniform sampler2D u_src;

layout(push_constant) uniform PC {
	vec4 dst_rect;
	vec4 src_uv;     /* inv_w, inv_h, offset, unused */
	vec4 xform;
	vec4 p0;
	vec4 p1;
	vec4 p2;
	vec4 p3;
	vec4 p4;
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec2 v_screen_uv;
layout(location = 2) in vec2 v_local_px;

layout(location = 0) out vec4 out_color;

void
main(void)
{
	vec2 hp = pc.p0.xy * pc.p0.z;
	vec2 uv = v_uv;

	vec4 sum = texture(u_src, uv + vec2(-hp.x * 2.0, 0.0));
	sum += texture(u_src, uv + vec2(-hp.x, hp.y)) * 2.0;
	sum += texture(u_src, uv + vec2(0.0, hp.y * 2.0));
	sum += texture(u_src, uv + vec2(hp.x, hp.y)) * 2.0;
	sum += texture(u_src, uv + vec2(hp.x * 2.0, 0.0));
	sum += texture(u_src, uv + vec2(hp.x, -hp.y)) * 2.0;
	sum += texture(u_src, uv + vec2(0.0, -hp.y * 2.0));
	sum += texture(u_src, uv + vec2(-hp.x, -hp.y)) * 2.0;

	out_color = vec4(sum.rgb / 12.0, 1.0);
}
