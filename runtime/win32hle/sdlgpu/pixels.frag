#version 450
// A picture of the CPU's laid over the target, each of its pixels over the
// rectangle it scales to (enh_sync's, in d3d.c). Only those with an alpha.
layout(location = 0) out vec4 col;
layout(set = 2, binding = 0) uniform sampler2D tx;
// at: its left edge and width in the target, the target's height, 0;
// sz: its own width and height, 0, 0
layout(set = 3, binding = 0) uniform U { ivec4 at; ivec4 sz; } u;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    ivec2 t = ivec2(((p.x - u.at.x + 1) * u.sz.x - 1) / u.at.y, ((p.y + 1) * u.sz.y - 1) / u.at.z);
    vec4 c = texelFetch(tx, clamp(t, ivec2(0), u.sz.xy - 1), 0);
    if (c.w < 0.5) discard;
    col = vec4(c.xyz, 1);
}
