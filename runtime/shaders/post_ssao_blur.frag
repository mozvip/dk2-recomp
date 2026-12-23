#version 450

layout(set = 0, binding = 0) uniform sampler2D u_ao;
layout(set = 0, binding = 1) uniform sampler2D u_lin_depth;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out float out_ao;

layout(push_constant) uniform PC {
    vec4 params0; // x=ao_w, y=ao_h, z=unused, w=unused
    vec4 params1; // x=dir_x, y=dir_y, z=unused, w=unused
} pc;

void main() {
    ivec2 sz  = ivec2(pc.params0.xy);
    ivec2 pix = ivec2(gl_FragCoord.xy);
    float z0  = texelFetch(u_lin_depth, clamp(pix, ivec2(0), sz - ivec2(1)), 0).r;
    if (z0 <= 0.0) {
        out_ao = 1.0;
        return;
    }

    float center_ao = texelFetch(u_ao, clamp(pix, ivec2(0), sz - ivec2(1)), 0).r;
    ivec2 step_px   = ivec2(round(pc.params1.xy));

    const float weights[5] = float[5](0.227027, 0.1945946, 0.1216216, 0.054054, 0.016216);
    float sum  = center_ao * weights[0];
    float wsum = weights[0];
    float inv_sigma = 1.0 / max(z0 * 0.08, 0.04);

    for (int i = 1; i < 5; i++) {
        ivec2 qp = clamp(pix + step_px * i, ivec2(0), sz - ivec2(1));
        ivec2 qn = clamp(pix - step_px * i, ivec2(0), sz - ivec2(1));

        float zp = texelFetch(u_lin_depth, qp, 0).r;
        float zn = texelFetch(u_lin_depth, qn, 0).r;
        float wp = (zp > 0.0) ? (weights[i] * exp(-abs(zp - z0) * inv_sigma)) : 0.0;
        float wn = (zn > 0.0) ? (weights[i] * exp(-abs(zn - z0) * inv_sigma)) : 0.0;

        sum  += texelFetch(u_ao, qp, 0).r * wp + texelFetch(u_ao, qn, 0).r * wn;
        wsum += wp + wn;
    }

    out_ao = clamp(sum / max(wsum, 1e-5), 0.0, 1.0);
}
