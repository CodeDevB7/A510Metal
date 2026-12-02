#version 450
layout(set = 0, binding = 0) readonly buffer PosBuf { vec2 pos[]; };
layout(location = 0) out vec4 v_color;
void main() {
    vec2 p = pos[gl_VertexIndex];
    gl_Position = vec4(p, 0.0, 1.0);
    v_color = vec4(1.0, 0.5, 0.25, 1.0);
}
