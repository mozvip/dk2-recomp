#version 450

layout(set = 0, binding = 0) uniform sampler2D u_tex;
layout(set = 0, binding = 1) uniform sampler2D u_nrm;

layout(location = 0) in vec4 v_col;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in float v_z;
layout(location = 3) in vec3 v_vpos;

layout(location = 0) out vec4 out_color;

layout(push_constant) uniform PC {
    vec4  inv_fb_and_fog;
    vec4  tfactor;
    vec4  fog_color;
    uvec4 state_bits;
    vec4  pbr_params;   // x=bump_strength, y=spec_strength, z=has_normal, w=fb_aspect
    vec4  water_params; // x=water_strength, y=time_sec
    vec4  water_up;     // xyz=flat water plane normal in v_vpos space, w=1 if valid
} pc;

vec3 pick_rgb(uint arg, vec4 tex) {
    uint a = arg & 0xFu;
    if (a == 2u) return tex.rgb;
    if (a == 3u) return pc.tfactor.rgb;
    return v_col.rgb;
}

float pick_alpha(uint arg, vec4 tex) {
    uint a = arg & 0xFu;
    if (a == 2u) return tex.a;
    if (a == 3u) return pc.tfactor.a;
    return v_col.a;
}

bool alpha_test_pass(float a, uint func, float ref) {
    if (func == 1u) return false;
    if (func == 2u) return a <  ref;
    if (func == 3u) return abs(a - ref) < (0.5 / 255.0);
    if (func == 4u) return a <= ref + (0.5 / 255.0);
    if (func == 5u) return a >  ref;
    if (func == 6u) return abs(a - ref) >= (0.5 / 255.0);
    if (func == 7u) return a >= ref - (0.5 / 255.0);
    return true;
}

float water_hash(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

// Smooth non-periodic 2D value noise with analytic derivatives (vec3(value, d/dx, d/dy))
vec3 water_noise_d(vec2 x) {
    vec2 i = floor(x);
    vec2 f = fract(x);
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    vec2 du = 30.0 * f * f * (f * (f - 2.0) + 1.0);

    float a = water_hash(i + vec2(0.0, 0.0));
    float b = water_hash(i + vec2(1.0, 0.0));
    float c = water_hash(i + vec2(0.0, 1.0));
    float d = water_hash(i + vec2(1.0, 1.0));

    float k0 = a;
    float k1 = b - a;
    float k2 = c - a;
    float k3 = a - b - c + d;

    float val = k0 + k1 * u.x + k2 * u.y + k3 * u.x * u.y;
    vec2 grad = du * vec2(k1 + k3 * u.y, k2 + k3 * u.x);
    return vec3(val, grad);
}

// 4-octave non-periodic domain-warped water FBM with analytic slope (zero tile repetition)
vec3 water_fbm_d(vec2 p, float t) {
    // Rotate octaves by golden-ish angles so zero axis-aligned grid artifacts can ever form
    const mat2 rot1 = mat2( 0.80,  0.60, -0.60,  0.80);
    const mat2 rot2 = mat2(-0.50,  0.866, -0.866, -0.50);

    vec2 p1 = p;
    vec3 n1 = water_noise_d(p1 + vec2( t * 0.28,  t * 0.18));

    vec2 p2 = rot1 * (p * 1.85) + n1.yz * 0.30;
    vec3 n2 = water_noise_d(p2 + vec2(-t * 0.34,  t * 0.22));

    vec2 p3 = rot2 * (p * 3.50) - n2.yz * 0.18;
    vec3 n3 = water_noise_d(p3 + vec2( t * 0.40, -t * 0.32));

    vec2 p4 = rot1 * (p * 6.50);
    vec3 n4 = water_noise_d(p4 + vec2(-t * 0.46, -t * 0.38));

    float h = n1.x * 0.48 + n2.x * 0.28 + n3.x * 0.16 + n4.x * 0.08;
    vec2 g = n1.yz * 0.52
           + (transpose(rot1) * n2.yz) * (0.30 * 1.25)
           + (transpose(rot2) * n3.yz) * (0.14 * 1.45)
           + (transpose(rot1) * n4.yz) * (0.06 * 1.60);
    return vec3(h, g);
}

void main() {
    uint sb = pc.state_bits.x;
    bool use_tex = (sb & 1u) != 0u;
    vec4 col = v_col;

    vec4 tex_cached = vec4(1.0);
    if (use_tex) {
        vec4 tex = texture(u_tex, v_uv);
        tex_cached = tex;
        uint c_op   = (sb >> 4u)  & 0xFu;
        uint c_arg1 = (sb >> 8u)  & 0xFu;
        uint c_arg2 = (sb >> 12u) & 0xFu;
        uint a_op   = (sb >> 16u) & 0xFu;
        uint a_arg1 = (sb >> 20u) & 0xFu;
        uint a_arg2 = (sb >> 24u) & 0xFu;

        if (c_op == 2u) {
            col.rgb = pick_rgb(c_arg1, tex);
        } else if (c_op == 3u) {
            col.rgb = pick_rgb(c_arg2, tex);
        } else if (c_op == 7u) {
            col.rgb = min(pick_rgb(c_arg1, tex) + pick_rgb(c_arg2, tex), vec3(1.0));
        } else {
            col.rgb = pick_rgb(c_arg1, tex) * pick_rgb(c_arg2, tex);
        }

        if (a_op == 1u) {
            col.a = v_col.a;
        } else if (a_op == 2u) {
            col.a = pick_alpha(a_arg1, tex);
        } else if (a_op == 3u) {
            col.a = pick_alpha(a_arg2, tex);
        } else {
            col.a = pick_alpha(a_arg1, tex) * pick_alpha(a_arg2, tex);
        }
    }

    uint ab = pc.state_bits.y;
    if ((ab & 1u) != 0u) {
        uint afunc = (ab >> 4u) & 0xFu;
        float aref = float((ab >> 8u) & 0xFFu) / 255.0;
        if (!alpha_test_pass(col.a, afunc, aref)) {
            discard;
        }
    }
    // Discard completely transparent pixels on standard SRC_ALPHA/INV_SRC_ALPHA draws
    // so billboard/icon cutouts never write invisible depth into SSAO.
    if ((pc.state_bits.w & 2u) != 0u && col.a <= (0.5 / 255.0)) {
        discard;
    }

    if (use_tex && pc.pbr_params.z > 0.5 && (pc.pbr_params.x > 0.001 || pc.pbr_params.y > 0.001)) {
        vec3 dp1  = dFdx(v_vpos);
        vec3 dp2  = dFdy(v_vpos);
        vec2 duv1 = dFdx(v_uv);
        vec2 duv2 = dFdy(v_uv);

        vec3 Nraw = cross(dp1, dp2);
        float nlen2 = dot(Nraw, Nraw);
        if (nlen2 > 1e-12) {
            vec3 N = Nraw * inversesqrt(nlen2);
            vec3 V = normalize(-v_vpos);
            if (dot(N, V) < 0.0) N = -N;

            vec3 dp2perp = cross(dp2, N);
            vec3 dp1perp = cross(N, dp1);
            vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
            vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
            float tb_max = max(dot(T, T), dot(B, B));
            if (tb_max > 1e-12) {
                float invmax = inversesqrt(tb_max);
                mat3 TBN = mat3(T * invmax, B * invmax, N);

                vec4 nrm_s = texture(u_nrm, v_uv);
                vec3 tn = nrm_s.xyz * 2.0 - 1.0;
                tn.xy *= pc.pbr_params.x;
                vec3 Nw = normalize(TBN * normalize(tn));
                float roughness = clamp(nrm_s.a, 0.18, 0.96);

                // Estimate local light direction: overhead key light tilted toward
                // the screen-space gradient of DK2's vertex lighting (torches/lava)
                float v_luma = dot(v_col.rgb, vec3(0.299, 0.587, 0.114));
                vec2 lgrad = vec2(dFdx(v_luma), -dFdy(v_luma)) * 18.0;
                float lglen = length(lgrad);
                if (lglen > 0.65) lgrad *= (0.65 / lglen);
                vec3 L = normalize(vec3(0.22 + lgrad.x, 0.48 + lgrad.y, 0.84));

                // Energy-preserving diffuse relief around 1.0 (preserves DK2's atmosphere)
                float ndl_geom = max(dot(N, L), 0.18);
                float ndl_bump = max(dot(Nw, L), 0.0);
                float relief = clamp(ndl_bump / ndl_geom, 0.35, 1.55);
                col.rgb *= mix(1.0, relief, clamp(pc.pbr_params.x * 0.72, 0.0, 1.0));

                // Microfacet Blinn-Phong + Fresnel specular tinted by local DK2 vertex light
                vec3 H = normalize(L + V);
                float ndh = max(dot(Nw, H), 0.0);
                float ndv = max(dot(Nw, V), 0.0);
                float shininess = mix(96.0, 6.0, roughness * roughness);
                float spec_norm = (shininess + 8.0) / 36.0;
                float fresnel = 0.04 + 0.96 * pow(1.0 - ndv, 4.0);
                float spec = pow(ndh, shininess) * spec_norm * (1.0 - roughness * 0.72) * (0.35 + fresnel * 1.4);
                col.rgb += v_col.rgb * spec * pc.pbr_params.y;
            }
        }
    }

    /* Realistic procedural animated water (domain-warped FBM ripples, physical Fresnel,
     * subtle caustics, and crisp torch specular glints).
     * Triggered on DK2's translucent water surface pass (SRC_ALPHA/INV_SRC_ALPHA, z_write=0,
     * v_col.a ~ 0.70, opaque non-black texels — excludes black creature shadows & UI). */
    if (use_tex && pc.water_params.x > 0.001 &&
        v_col.a > 0.62 && v_col.a < 0.78 &&
        tex_cached.a > 0.85 &&
        max(tex_cached.r, max(tex_cached.g, tex_cached.b)) > 0.04) {
        vec3 dp1  = dFdx(v_vpos);
        vec3 dp2  = dFdy(v_vpos);
        vec3 Nraw = cross(dp1, dp2);
        float nlen2 = dot(Nraw, Nraw);
        if (nlen2 > 1e-12 || pc.water_up.w > 0.5) {
            vec3 N = (pc.water_up.w > 0.5) ? normalize(pc.water_up.xyz) : (Nraw * inversesqrt(nlen2));
            vec3 V = normalize(-v_vpos);
            if (dot(N, V) < 0.0) N = -N;

            // Build seam-free orthonormal tangent frame directly from geometric normal N
            // (avoids 1-pixel dFdx(v_uv) spikes along UV tile wrap boundaries)
            vec3 up_ref = (abs(N.y) < 0.92) ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
            vec3 T = normalize(cross(up_ref, N));
            vec3 B = cross(N, T);
            mat3 TBN = mat3(T, B, N);

            float t  = pc.water_params.y;
            float ws = pc.water_params.x;

            // Rock-solid isotropic 3D water coordinates directly from v_vpos
            // (independent of per-triangle normal wobble, balanced X vs Y/Z so ripples are round, not stretched)
            vec2 plane_p = vec2(v_vpos.x * 0.85, v_vpos.z * 1.45 + v_vpos.y * 1.25) * 1.45 + pc.water_params.zw;

            // Balanced, ultra-gentle opposing ripple layers (zero net current -> calm subterranean pool)
            vec2 plane_p_rot = vec2(-plane_p.y, plane_p.x);
            vec3 wA = water_fbm_d(plane_p, t * 0.045);
            vec3 wB = water_fbm_d(plane_p_rot * 1.11 + vec2(13.7, 29.3), -t * 0.045);

            float wave_h = (wA.x + wB.x) * 0.5;
            vec2 slope = (wA.yz + wB.yz) * (0.45 * ws);
            vec3 Nw = normalize(TBN * normalize(vec3(-slope.x, -slope.y, 1.0)));

            // Deep, glassy subterranean water tint (no baked-in low-res tile grid from u_tex)
            vec3 deep_water    = vec3(0.015, 0.085, 0.105);
            vec3 shallow_water = vec3(0.045, 0.165, 0.195);
            vec3 water_body = mix(deep_water, shallow_water, smoothstep(0.28, 0.74, wave_h)) * v_col.rgb;

            // Delicate, subtle caustic filaments (no bright white smears)
            float ridge = 1.0 - abs(wA.x - wB.x) * 2.6;
            float caustics = pow(clamp(ridge, 0.0, 1.0), 7.5) * 0.18 * clamp(ws, 0.0, 1.5);
            water_body += vec3(0.08, 0.24, 0.26) * v_col.rgb * caustics;

            // Local light direction tilted toward nearby DK2 torches/vertex lighting
            float v_luma = dot(v_col.rgb, vec3(0.299, 0.587, 0.114));
            vec2 lgrad = vec2(dFdx(v_luma), -dFdy(v_luma)) * 14.0;
            float lglen = length(lgrad);
            if (lglen > 0.55) lgrad *= (0.55 / lglen);
            vec3 L1 = normalize(vec3(0.22 + lgrad.x, 0.54 + lgrad.y, 0.81));
            vec3 L2 = normalize(vec3(-0.32, 0.36, 0.88));

            // Physical Schlick Fresnel for water (F0 = 0.02, power = 5)
            float ndv = max(dot(Nw, V), 0.0);
            float fresnel = 0.02 + 0.98 * pow(1.0 - ndv, 5.0);

            // Dark moody cavern reflection tinted by local vertex lighting
            vec3 R = reflect(-V, Nw);
            float sky_grad = clamp(R.y * 0.5 + 0.5, 0.0, 1.0);
            vec3 env_refl = mix(vec3(0.02, 0.06, 0.08), v_col.rgb * vec3(0.22, 0.34, 0.35), sky_grad);
            water_body = mix(water_body, env_refl, clamp(fresnel * 0.75, 0.0, 0.72));

            // Subtle, tinted glassy specular highlights on wave crests (reduced white glare)
            vec3 H1 = normalize(L1 + V);
            vec3 H2 = normalize(L2 + V);
            float spec = pow(max(dot(Nw, H1), 0.0), 140.0) * 0.60 +
                         pow(max(dot(Nw, H2), 0.0),  95.0) * 0.22 +
                         pow(max(dot(Nw, H1), 0.0),  36.0) * 0.06;
            vec3 spec_col = mix(vec3(0.55, 0.78, 0.82), v_col.rgb * 0.95, 0.55);
            water_body += spec_col * spec * (0.25 + fresnel * 1.2) * clamp(ws, 0.0, 1.8);

            col.rgb = water_body;
            // Clear when looking down into riverbed, glossy & opaque at grazing angles
            col.a   = clamp(mix(0.36, 0.82, fresnel), 0.30, 0.84);
        }
    }

    if (pc.fog_color.a > 0.5) {
        float fstart = pc.inv_fb_and_fog.z;
        float fend   = pc.inv_fb_and_fog.w;
        float f = clamp((fend - v_z) / max(fend - fstart, 1e-6), 0.0, 1.0);
        col.rgb = mix(pc.fog_color.rgb, col.rgb, f);
    }

    // For non-blended draws in the 3D pass, encode 2D HUD mask in destination alpha
    // (1.0 = 2D HUD/UI untouched by PT/SSAO/Bloom, 0.0 = 3D scene)
    if ((pc.state_bits.w & 1u) == 0u) {
        col.a = (pc.state_bits.z != 0u) ? 1.0 : 0.0;
    }

    out_color = col;
}
