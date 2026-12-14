#version 450

layout(set = 0, binding = 0) uniform sampler2D u_tex;

layout(location = 0) in vec4 v_col;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in float v_z;

layout(location = 0) out vec4 out_color;

layout(push_constant) uniform PC {
    vec4  inv_fb_and_fog;
    vec4  tfactor;
    vec4  fog_color;
    uvec4 state_bits;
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

    if (pc.fog_color.a > 0.5) {
        float fstart = pc.inv_fb_and_fog.z;
        float fend   = pc.inv_fb_and_fog.w;
        float f = clamp((fend - v_z) / max(fend - fstart, 1e-6), 0.0, 1.0);
        col.rgb = mix(pc.fog_color.rgb, col.rgb, f);
    }

    out_color = col;
}
