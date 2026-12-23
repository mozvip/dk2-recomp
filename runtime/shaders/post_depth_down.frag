#version 450

#ifdef USE_MSAA_DEPTH
layout(set = 0, binding = 0) uniform sampler2DMS u_depth_ms;
#else
layout(set = 0, binding = 0) uniform sampler2D u_depth;
#endif

layout(location = 0) in vec2 v_uv;
layout(location = 0) out float out_lin_z;

layout(push_constant) uniform PC {
    vec4 params0; // x=full_w, y=full_h
    vec4 params1;
} pc;

void main() {
    ivec2 sz = ivec2(pc.params0.xy);
    ivec2 p = clamp(ivec2(v_uv * pc.params0.xy), ivec2(0), sz - ivec2(1));
#ifdef USE_MSAA_DEPTH
    float d = texelFetch(u_depth_ms, p, 0).r;
#else
    float d = texelFetch(u_depth, p, 0).r;
#endif
    // Encode sky/cleared background as 0.0; valid pixels as linear view distance
    out_lin_z = (d >= 0.9995 || d <= 0.0001) ? 0.0 : (1.0 / max(1.0 - d * 0.9992, 0.0008));
}
