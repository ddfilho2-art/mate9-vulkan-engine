#version 450

layout(set = 0, binding = 0) uniform sampler2D u_texture;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

void main() {
    vec4 sampled = texture(u_texture, v_uv);
    out_color = vec4(sampled.rgb, 0.5);
}
