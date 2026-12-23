#version 450

layout(set = 0, binding = 0) uniform sampler2D u_lin_depth;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out float out_ao;

layout(push_constant) uniform PC {
    vec4 params0; // x=ao_w, y=ao_h, z=radius_px (full-res), w=bias
    vec4 params1; // x=full_h, y=unused, z=unused, w=unused
} pc;

float fetch_z(ivec2 p, ivec2 sz) {
    return texelFetch(u_lin_depth, clamp(p, ivec2(0), sz - ivec2(1)), 0).r;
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
    ivec2 sz  = ivec2(pc.params0.xy);
    ivec2 pix = ivec2(gl_FragCoord.xy);
    float z0  = fetch_z(pix, sz);
    if (z0 <= 0.0) {
        out_ao = 1.0;
        return;
    }

    // Reconstruct screen-space linear depth gradient (+/-1 half-res px = +/-2 full-res px)
    float zr = fetch_z(pix + ivec2( 1, 0), sz);
    float zl = fetch_z(pix + ivec2(-1, 0), sz);
    float zd = fetch_z(pix + ivec2( 0, 1), sz);
    float zu = fetch_z(pix + ivec2( 0,-1), sz);
    float dz_dx   = (zr > 0.0) ? (zr - z0) : 0.0;
    float dz_dx_l = (zl > 0.0) ? (z0 - zl) : 0.0;
    float dz_dy   = (zd > 0.0) ? (zd - z0) : 0.0;
    float dz_dy_d = (zu > 0.0) ? (z0 - zu) : 0.0;
    float gx = (abs(dz_dx) < abs(dz_dx_l)) ? dz_dx : dz_dx_l;
    float gy = (abs(dz_dy) < abs(dz_dy_d)) ? dz_dy : dz_dy_d;

    float angle = ign(gl_FragCoord.xy) * 6.2831853;
    float ca = cos(angle), sa = sin(angle);
    mat2 rot = mat2(ca, -sa, sa, ca);

    // Resolution-scaled screen-space sample radius (in half-res texels)
    float res_scale   = max(pc.params1.x / 768.0, 0.5);
    float radius_half = pc.params0.z * res_scale * 0.5;
    float bias        = pc.params0.w * z0;
    float range_max   = max(z0 * 0.65, 0.5);
    float inv_denom   = 1.0 / max(z0 * 0.06, 0.025);

    float occ = 0.0;
    for (int i = 0; i < 16; i++) {
        vec2 px_off = (rot * kOffsets[i]) * radius_half;
        float zs = fetch_z(pix + ivec2(round(px_off)), sz);
        if (zs <= 0.0) continue;

        float z_plane = z0 + gx * px_off.x + gy * px_off.y;
        float diff = z_plane - zs;

        if (diff > bias && diff < range_max) {
            float falloff = 1.0 - smoothstep(range_max * 0.35, range_max, diff);
            float contrib = clamp((diff - bias) * inv_denom, 0.0, 1.0);
            occ += contrib * falloff;
        }
    }

    float ao = pow(clamp(1.0 - (occ / 16.0) * 1.5, 0.0, 1.0), 1.6);
    out_ao = clamp(ao, 0.0, 1.0);
}
