#version 450

layout(location = 0) in vec4 in_pos;   // sx, sy, sz, rhw
layout(location = 1) in vec4 in_col;   // rgba 0..1
layout(location = 2) in vec2 in_uv;    // u, v

layout(location = 0) out vec4 v_col;
layout(location = 1) out vec2 v_uv;
layout(location = 2) out float v_z;
layout(location = 3) out vec3 v_vpos;

layout(push_constant) uniform PC {
    vec4  inv_fb_and_fog;
    vec4  tfactor;
    vec4  fog_color;
    uvec4 state_bits;
    vec4  pbr_params;   // x=bump_strength, y=spec_strength, z=has_normal, w=fb_aspect
    vec4  water_params; // x=water_strength, y=time_sec, z=inv_k, w=has_world_basis
    vec4  water_wx;     // xyz=world X covector in v_vpos space, w=cam_pos.x
    vec4  water_wy;     // xyz=world Y covector in v_vpos space, w=cam_pos.y
} pc;

void main() {
    float rhw = in_pos.w;
    float w = (rhw > 1e-6 && rhw < 1e6) ? (1.0 / rhw) : 1.0;
    vec2 ndc = in_pos.xy * pc.inv_fb_and_fog.xy - 1.0;
    float z = clamp(in_pos.z, 0.0, 1.0);
    gl_Position = vec4(ndc * w, z * w, w);
    v_col  = in_col;
    v_uv   = in_uv;
    v_z    = z;
    v_vpos = vec3(ndc.x * pc.pbr_params.w * w, -ndc.y * w, -w);
}
