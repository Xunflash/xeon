// SPDX-License-Identifier: GPL-2.0-only
#version 450

layout(push_constant) uniform PC {
	vec4 dst_rect;   /* x, y, w, h in physical output pixels */
	vec4 src_uv;     /* u0, v0, u1, v1 */
	vec4 xform;      /* out_w, out_h, tilt_rad, tex_transform */
	vec4 p0;
	vec4 p1;
	vec4 p2;
	vec4 p3;
	vec4 p4;
} pc;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec2 v_screen_uv;
layout(location = 2) out vec2 v_local_px;

vec2
transform_uv(vec2 uv, int t)
{
	/* Matches enum wl_output_transform (0..7) */
	if (t == 1) {
		return vec2(1.0 - uv.y, uv.x);
	} else if (t == 2) {
		return vec2(1.0 - uv.x, 1.0 - uv.y);
	} else if (t == 3) {
		return vec2(uv.y, 1.0 - uv.x);
	} else if (t == 4) {
		return vec2(1.0 - uv.x, uv.y);
	} else if (t == 5) {
		return vec2(1.0 - uv.y, 1.0 - uv.x);
	} else if (t == 6) {
		return vec2(uv.x, 1.0 - uv.y);
	} else if (t == 7) {
		return vec2(uv.y, uv.x);
	}
	return uv;
}

void
main(void)
{
	/* 4-vertex triangle strip: TL, TR, BL, BR */
	vec2 corner = vec2(float(gl_VertexIndex & 1), float((gl_VertexIndex >> 1) & 1));
	vec2 local = corner * pc.dst_rect.zw;
	vec2 center = pc.dst_rect.xy + pc.dst_rect.zw * 0.5;
	vec2 rel = local - pc.dst_rect.zw * 0.5;

	float angle = pc.xform.z;
	if (abs(angle) > 0.0001) {
		float c = cos(angle);
		float s = sin(angle);
		rel = vec2(rel.x * c - rel.y * s, rel.x * s + rel.y * c);
	}

	vec2 pos_px = center + rel;
	vec2 screen_uv = pos_px / max(pc.xform.xy, vec2(1.0));
	int packed = int(pc.xform.w + 0.5);
	int tex_t = packed & 7;
	int out_t = (packed >> 3) & 7;
	vec2 phys_uv = transform_uv(screen_uv, out_t);
	vec2 ndc = phys_uv * 2.0 - 1.0;

	gl_Position = vec4(ndc, 0.0, 1.0);

	vec2 t_corner = transform_uv(corner, tex_t);
	v_uv = mix(pc.src_uv.xy, pc.src_uv.zw, t_corner);
	v_screen_uv = screen_uv;
	v_local_px = local;
}
