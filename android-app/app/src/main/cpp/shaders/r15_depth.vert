#version 450
layout(location = 0) out vec3 v_color;
const vec2 near_positions[3] = vec2[](
    vec2(-0.35, -0.35), vec2(0.35, -0.35), vec2(0.0, 0.35)
);
const vec2 far_positions[3] = vec2[](
    vec2(-0.90, -0.80), vec2(0.90, -0.80), vec2(0.0, 0.90)
);
void main() {
    int vertex = gl_VertexIndex;
    bool near_layer = (gl_InstanceIndex == 0);
    vec2 position = near_layer ? near_positions[vertex] : far_positions[vertex];
    float depth = near_layer ? 0.25 : 0.75;
    v_color = near_layer ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    gl_Position = vec4(position, depth, 1.0);
}