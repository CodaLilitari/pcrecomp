#version 450
// A picture of the CPU's laid over the target. Each of its pixels covers as
// much of the target as it scales to: at 2.25 to one, two of the target's and
// a quarter, so that all are of one size, and only where two meet inside a
// pixel are their colours mixed. Those without an alpha leave what is there.
layout(location = 0) out vec4 col;                       // times its alpha: blended with one, 1 - alpha
layout(set = 2, binding = 0) uniform sampler2D tx;
// at: its left edge and width in the target, the target's height, 1 for whole
// pixels of the target (enh_sync's rectangles, in d3d.c); sz: its own width
// and height, 0, 0; part: the left, top, right and bottom of what is in it
layout(set = 3, binding = 0) uniform U { ivec4 at; ivec4 sz; ivec4 part; } u;
void main() {
    // One pixel of the target is `own` of these steps wide and high, one of the picture's `to`: all sums are exact.
    ivec2 own = u.sz.xy, to = u.at.yz;
    ivec2 a = (ivec2(gl_FragCoord.xy) - ivec2(u.at.x, 0)) * own, b = a + own;
    ivec2 end = (b - 1) / to, first = u.at.w != 0 ? end : max(a / to, u.part.xy), last = min(end, u.part.zw - 1);
    vec4 sum = vec4(0);
    for (int y = first.y; y <= last.y; y++)
        for (int x = first.x; x <= last.x; x++) {
            vec4 c = texelFetch(tx, ivec2(x, y), 0);
            ivec2 share = u.at.w != 0 ? own : min(b, (ivec2(x, y) + 1) * to) - max(a, ivec2(x, y) * to);
            if (c.w >= 0.5) sum += vec4(c.xyz, 1) * float(share.x * share.y);
        }
    if (sum.w == 0) discard;
    col = sum / float(own.x * own.y);
}
