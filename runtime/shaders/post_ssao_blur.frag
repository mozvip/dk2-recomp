#version 450

layout(set = 0, binding = 0) uniform sampler2D u_ao;
#ifdef USE_MSAA_DEPTH
layout(set = 0, binding = 1) uniform sampler2DMS u_depth_ms;
#else
layout(set = 0, binding = 1) uniform sampler2D u_depth;
#endif

layout(location = 0) in vec2 v_uv;
layout(location = 0) out float out_ao;

layout(push_constant) uniform PC {
    vec4 params0; // x=ao_w, y=ao_h, z=full_w, w=full_h
    vec4 params1; // x=dir_x, y=dir_y, z=unused, w=unused
} pc;

float fetch_depth(vec2 uv) {
    ivec2 sz = ivec2(pc.params0.zw);
    ivec2 p = clamp(ivec2(uv * pc.params0.zw), ivec2(0), sz - ivec2(1));
#ifdef USE_MSAA_DEPTH
    return texelFetch(u_depth_ms, p, 0).r;
#else
    return texelFetch(u_depth, p, 0).r;
#endif
}

float linearize_depth(float d) {
    return 1.0 / max(1.0 - d * 0.9992, 0.0008);
}

void main() {
    float center_ao = texture(u_ao, v_uv).r;
    float d0 = fetch_depth(v_uv);
    if (d0 >= 0.9995 || d0 <= 0.0001) {
        out_ao = 1.0;
        return;
    }
    float z0 = linearize_depth(d0);
    vec2 texel = 1.0 / max(pc.params0.xy, vec2(1.0));
    vec2 step_uv = pc.params1.xy * texel;

    const float weights[5] = float[5](0.227027, 0.1945946, 0.1216216, 0.054054, 0.016216);
    float sum = center_ao * weights[0];
    float wsum = weights[0];
    float z_sigma = max(z0 * 0.08, 0.04);

    for (int i = 1; i < 5; i++) {
        vec2 off = step_uv * float(i);
        vec2 uv_p = clamp(v_uv + off, vec2(0.001), vec2(0.999));
        vec2 uv_n = clamp(v_uv - off, vec2(0.001), vec2(0.999));

        float zp = linearize_depth(fetch_depth(uv_p));
        float zn = linearize_depth(fetch_depth(uv_n));
        float wp = weights[i] * exp(-abs(zp - z0) / z_sigma);
        float wn = weights[i] * exp(-abs(zn - z0) / z_sigma);

        sum  += texture(u_ao, uv_p).r * wp + texture(u_ao, uv_n).r * wn;
        wsum += wp + wn;
    }

    out_ao = clamp(sum / max(wsum, 1e-5), 0.0, 1.0);
}
