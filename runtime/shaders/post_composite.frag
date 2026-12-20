#version 450

layout(set = 0, binding = 0) uniform sampler2D u_scene;
layout(set = 0, binding = 1) uniform sampler2D u_ao;
layout(set = 0, binding = 2) uniform sampler2D u_bloom;
layout(set = 0, binding = 3) uniform sampler2D u_rt;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(push_constant) uniform PC {
    vec4 params0; // x=ssao_strength, y=bloom_strength, z=rt_ao_strength, w=rt_gi_refl_enable
    vec4 params1;
} pc;

void main() {
    vec4 scene = texture(u_scene, v_uv);
    vec3 col = scene.rgb;
    float hud_mask   = clamp(scene.a, 0.0, 1.0);
    float trans_mask = clamp(-scene.a, 0.0, 1.0);

    if (hud_mask < 0.999) {
        if (trans_mask < 0.999) {
            if (pc.params0.x > 0.001) {
                float ao = texture(u_ao, v_uv).r;
                // Apply contact darkening smoothly
                col *= mix(1.0, ao, clamp(pc.params0.x, 0.0, 1.0));
            }

            if (pc.params0.z > 0.001 || pc.params0.w > 0.5) {
                vec4 rt = texture(u_rt, v_uv);
                if (pc.params0.w > 1.5) {
                    // Full Path Tracing mode with full-res albedo remodulation:
                    // rt.rgb = denoised lighting irradiance, rt.a = smooth DK2 vertex lighting luma.
                    // Miss pixels store (0,0,0,0), so bilinear filtering scales rt.rgb and rt.a
                    // identically and rt.rgb / rt.a stays coverage-invariant with zero black borders.
                    if (!any(isnan(rt)) && !any(isinf(rt)) && rt.a > 0.001) {
                        vec3 irrad_ratio = rt.rgb / max(rt.a, 0.001);
                        vec3 pt_hdr = col * min(irrad_ratio, vec3(6.0));
                        // Soft ACES-like filmic tone map preserving crisp HD textures and bright highlights
                        vec3 pt_tm = (pt_hdr * (2.51 * pt_hdr + 0.03)) / (pt_hdr * (2.43 * pt_hdr + 0.59) + 0.14);
                        float hit_cov = smoothstep(0.005, 0.08, rt.a);
                        col = mix(col, pt_tm, hit_cov);
                    }
                } else {
                    if (pc.params0.z > 0.001) {
                        col *= mix(1.0, clamp(rt.a, 0.0, 1.0), clamp(pc.params0.z, 0.0, 1.0));
                    }
                    if (pc.params0.w > 0.5) {
                        // Hybrid RT mode: soft HDR blend for NEE direct light + multi-bounce GI + reflections
                        col = col + rt.rgb * (1.0 - col * 0.25);
                    }
                }
            }

            // Translucent 3D geometry (portal crystals, chasm walls, wings, banners) is not in the
            // depth/RT buffers; restore its own shaded color by coverage before Bloom so background
            // wall/floor lighting & SSAO never bleed onto foreground translucent surfaces.
            if (trans_mask > 0.001) {
                col = mix(col, scene.rgb, trans_mask);
            }
        }

        if (pc.params0.y > 0.001) {
            vec3 bloom = texture(u_bloom, v_uv).rgb * (pc.params0.y * 1.6);
            // Soft screen-like highlight blend so bright torches/lava glow without harsh clipping
            col = col + bloom * (1.0 - col * 0.30);
        }

        if (hud_mask > 0.001) {
            col = mix(col, scene.rgb, hud_mask);
        }
    }

    out_color = vec4(clamp(col, 0.0, 1.0), 1.0);
}
