#version 450

layout(set = 0, binding = 0) uniform sampler2D u_tex;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(push_constant) uniform PC {
    vec4 params0; // x=inv_w, y=inv_h, z=threshold, w=mode (0=extract, 1=blur_h, 2=blur_v)
    vec4 params1; // x=spread, y=unused, z=unused, w=unused
} pc;

void main() {
    vec2 texel = pc.params0.xy;
    int mode = int(pc.params0.w + 0.5);

    if (mode == 0) {
        // 4-tap downsample + soft-knee bright-pass extraction
        vec3 c = 0.25 * (
            texture(u_tex, v_uv + vec2(-0.5, -0.5) * texel).rgb +
            texture(u_tex, v_uv + vec2( 0.5, -0.5) * texel).rgb +
            texture(u_tex, v_uv + vec2(-0.5,  0.5) * texel).rgb +
            texture(u_tex, v_uv + vec2( 0.5,  0.5) * texel).rgb
        );
        float thresh = pc.params0.z;
        float knee = 0.20;
        // Weight luminance + max channel so saturated torches/lava/spells bloom nicely
        float br = max(max(c.r, c.g), c.b) * 0.7 + dot(c, vec3(0.2126, 0.7152, 0.0722)) * 0.3;
        float soft = clamp(br - thresh + knee, 0.0, 2.0 * knee);
        soft = (soft * soft) / max(4.0 * knee, 1e-5);
        float contrib = max(soft, br - thresh) / max(br, 1e-5);
        out_color = vec4(c * max(contrib, 0.0), 1.0);
        return;
    }

    // Separable 9-tap Gaussian blur (horizontal or vertical)
    vec2 dir = (mode == 1) ? vec2(texel.x * pc.params1.x, 0.0) : vec2(0.0, texel.y * pc.params1.x);
    const float w[5] = float[5](0.227027, 0.1945946, 0.1216216, 0.054054, 0.016216);
    vec3 sum = texture(u_tex, v_uv).rgb * w[0];
    for (int i = 1; i < 5; i++) {
        vec2 off = dir * float(i);
        sum += texture(u_tex, clamp(v_uv + off, vec2(0.001), vec2(0.999))).rgb * w[i];
        sum += texture(u_tex, clamp(v_uv - off, vec2(0.001), vec2(0.999))).rgb * w[i];
    }
    out_color = vec4(sum, 1.0);
}
