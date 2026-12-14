#version 450

layout(set = 0, binding = 0) uniform sampler2D u_scene;
layout(set = 0, binding = 1) uniform sampler2D u_ao;
layout(set = 0, binding = 2) uniform sampler2D u_bloom;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(push_constant) uniform PC {
    vec4 params0; // x=ssao_strength, y=bloom_strength, z=unused, w=unused
    vec4 params1;
} pc;

void main() {
    vec3 col = texture(u_scene, v_uv).rgb;

    if (pc.params0.x > 0.001) {
        float ao = texture(u_ao, v_uv).r;
        // Apply contact darkening smoothly
        col *= mix(1.0, ao, clamp(pc.params0.x, 0.0, 1.0));
    }

    if (pc.params0.y > 0.001) {
        vec3 bloom = texture(u_bloom, v_uv).rgb * (pc.params0.y * 1.6);
        // Soft screen-like highlight blend so bright torches/lava glow without harsh clipping
        col = col + bloom * (1.0 - col * 0.30);
    }

    out_color = vec4(clamp(col, 0.0, 1.0), 1.0);
}
