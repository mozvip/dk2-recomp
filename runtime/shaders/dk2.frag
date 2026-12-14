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
    vec4  pbr_params; // x=bump_strength, y=spec_strength, z=has_normal, w=fb_aspect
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

void main() {
    uint sb = pc.state_bits.x;
    bool use_tex = (sb & 1u) != 0u;
    vec4 col = v_col;

    if (use_tex) {
        vec4 tex = texture(u_tex, v_uv);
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

    if (pc.fog_color.a > 0.5) {
        float fstart = pc.inv_fb_and_fog.z;
        float fend   = pc.inv_fb_and_fog.w;
        float f = clamp((fend - v_z) / max(fend - fstart, 1e-6), 0.0, 1.0);
        col.rgb = mix(pc.fog_color.rgb, col.rgb, f);
    }

    out_color = col;
}
