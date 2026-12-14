#version 450

layout(location = 0) in vec4 in_pos;   // sx, sy, sz, rhw
layout(location = 1) in vec4 in_col;   // rgba 0..1
layout(location = 2) in vec2 in_uv;    // u, v

layout(location = 0) out vec4 v_col;
layout(location = 1) out vec2 v_uv;
layout(location = 2) out float v_z;

layout(push_constant) uniform PC {
    vec4  inv_fb_and_fog;
    vec4  tfactor;
    vec4  fog_color;
    uvec4 state_bits;
} pc;

void main() {
    float rhw = in_pos.w;
    float w = (rhw > 1e-6 && rhw < 1e6) ? (1.0 / rhw) : 1.0;
    vec2 ndc = in_pos.xy * pc.inv_fb_and_fog.xy - 1.0;
    float z = clamp(in_pos.z, 0.0, 1.0);
    gl_Position = vec4(ndc * w, z * w, w);
    v_col = in_col;
    v_uv  = in_uv;
    v_z   = z;
}
