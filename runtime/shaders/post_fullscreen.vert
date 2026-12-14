#version 450

layout(location = 0) out vec2 v_uv;

void main() {
    // Fullscreen triangle covering NDC [-1, 1] x [-1, 1] with UV [0, 1] x [0, 1]
    vec2 pos = vec2((gl_VertexIndex == 2) ? 3.0 : -1.0,
                    (gl_VertexIndex == 1) ? 3.0 : -1.0);
    v_uv = pos * 0.5 + 0.5;
    gl_Position = vec4(pos, 0.0, 1.0);
}
