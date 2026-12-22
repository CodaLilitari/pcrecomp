#version 450
// d3d_sdlgpu.c's vertices to clip space: x and y in the target's pixels, z,
// and 1/w, which the C side has made a positive number. SDL's y runs up on
// every back end.
layout(location = 0) in vec4 p;
layout(location = 1) in vec4 dif;
layout(location = 2) in vec4 spec;
layout(location = 3) in vec2 uv;
layout(set = 1, binding = 0) uniform V { vec4 size; } v;
layout(location = 0) out vec4 o_dif;
layout(location = 1) out vec4 o_spec;
layout(location = 2) out vec2 o_uv;
void main() {
    float w = 1.0 / p.w;
    gl_Position = vec4((p.x / v.size.x * 2.0 - 1.0) * w, (1.0 - p.y / v.size.y * 2.0) * w, p.z * w, w);
    o_dif = dif, o_spec = spec, o_uv = uv;
}
