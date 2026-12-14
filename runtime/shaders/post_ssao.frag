#version 450

#ifdef USE_MSAA_DEPTH
layout(set = 0, binding = 0) uniform sampler2DMS u_depth_ms;
#else
layout(set = 0, binding = 0) uniform sampler2D u_depth;
#endif

layout(location = 0) in vec2 v_uv;
layout(location = 0) out float out_ao;

layout(push_constant) uniform PC {
    vec4 params0; // x=full_w, y=full_h, z=radius_px, w=bias
    vec4 params1; // x=strength, y=unused, z=unused, w=unused
} pc;

float fetch_depth(vec2 uv) {
    ivec2 sz = ivec2(pc.params0.xy);
    ivec2 p = clamp(ivec2(uv * pc.params0.xy), ivec2(0), sz - ivec2(1));
#ifdef USE_MSAA_DEPTH
    return texelFetch(u_depth_ms, p, 0).r;
#else
    return texelFetch(u_depth, p, 0).r;
#endif
}

// Convert D3D perspective depth [0..1] to monotonic linear view distance
float linearize_depth(float d) {
    return 1.0 / max(1.0 - d * 0.9992, 0.0008);
}

// Interleaved gradient noise (Jimenez 2014) for flicker-free kernel rotation
float ign(vec2 p) {
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

// 16-tap Vogel disk offsets
const vec2 kOffsets[16] = vec2[16](
    vec2( 0.1768,  0.0000), vec2(-0.2279,  0.2071),
    vec2( 0.0329, -0.3941), vec2( 0.3054,  0.3490),
    vec2(-0.5177, -0.0445), vec2( 0.3910, -0.4258),
    vec2( 0.0170,  0.6322), vec2(-0.4648, -0.4910),
    vec2( 0.7209,  0.0888), vec2(-0.5624,  0.5425),
    vec2( 0.0457, -0.8226), vec2( 0.5567,  0.6594),
    vec2(-0.8858, -0.1558), vec2( 0.7130, -0.6258),
    vec2(-0.1235,  0.9609), vec2(-0.6267, -0.7793)
);

void main() {
    float d0 = fetch_depth(v_uv);
    // Sky / cleared background (depth >= 0.9995) gets no occlusion
    if (d0 >= 0.9995 || d0 <= 0.0001) {
        out_ao = 1.0;
        return;
    }

    float z0 = linearize_depth(d0);
    vec2 inv_full = 1.0 / max(pc.params0.xy, vec2(1.0));

    // Reconstruct approximate screen-space depth gradient to avoid self-occlusion on sloped walls/floors
    float dz_dx = linearize_depth(fetch_depth(v_uv + vec2(inv_full.x * 2.0, 0.0))) - z0;
    float dz_dy = linearize_depth(fetch_depth(v_uv + vec2(0.0, inv_full.y * 2.0))) - z0;
    float dz_dx_l = z0 - linearize_depth(fetch_depth(v_uv - vec2(inv_full.x * 2.0, 0.0)));
    float dz_dy_d = z0 - linearize_depth(fetch_depth(v_uv - vec2(0.0, inv_full.y * 2.0)));
    // Pick the smaller-magnitude one-sided derivative to stay crisp across silhouettes
    float gx = (abs(dz_dx) < abs(dz_dx_l)) ? dz_dx : dz_dx_l;
    float gy = (abs(dz_dy) < abs(dz_dy_d)) ? dz_dy : dz_dy_d;

    float angle = ign(gl_FragCoord.xy) * 6.2831853;
    float ca = cos(angle), sa = sin(angle);
    mat2 rot = mat2(ca, -sa, sa, ca);

    // Resolution-scaled screen-space sample radius (directly controlled by AO Radius slider)
    float res_scale = max(pc.params0.y / 768.0, 0.5);
    float radius_px = pc.params0.z * res_scale;
    vec2 radius_uv = radius_px * inv_full;
    float bias = pc.params0.w * z0;
    float range_max = max(z0 * 0.65, 0.5);

    float occ = 0.0;
    for (int i = 0; i < 16; i++) {
        vec2 off = rot * kOffsets[i];
        vec2 suv = clamp(v_uv + off * radius_uv, vec2(0.001), vec2(0.999));
        float ds = fetch_depth(suv);
        float zs = linearize_depth(ds);

        // Expected depth along the local tangent plane at sample offset
        vec2 px_off = off * radius_px * 0.5;
        float z_plane = z0 + gx * px_off.x + gy * px_off.y;
        float diff = z_plane - zs;

        if (diff > bias && diff < range_max) {
            float falloff = 1.0 - smoothstep(range_max * 0.35, range_max, diff);
            float contrib = clamp((diff - bias) / max(z0 * 0.06, 0.025), 0.0, 1.0);
            occ += contrib * falloff;
        }
    }

    float ao = pow(clamp(1.0 - (occ / 16.0) * 1.5, 0.0, 1.0), 1.6);
    out_ao = clamp(ao, 0.0, 1.0);
}
