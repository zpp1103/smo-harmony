#version 450
/* T26-E（2026-11-25）：真实 Location 1 UV + 同一个 sampler 采样，一次回读。
 * 输入：
 *   location 1 = 游戏 VS 写出的 UV（真实插值值，不是固定网格）；
 *   set=1,binding=32 = 游戏 FS 真实 t0 描述符（同一个 view + 同一个 sampler）。
 * 输出 RGBA8：
 *   R = max(sampleRGB)，>0 表示该真实 UV 采样到非黑；
 *   G/B = clamp(uv,0,1)，仅作 8-bit 范围佐证；
 *   A = flags/255；清色为 255，所以 A!=255 表示该像素被 debug draw 覆盖。
 * flags: bit0 x 非有限, bit1 y 非有限, bit2 x<0, bit3 x>1, bit4 y<0, bit5 y>1。
 */
layout(location = 1) in vec4 v1;
layout(set = 1, binding = 32) uniform sampler2D u_src;
layout(location = 0) out vec4 o_col;

void main() {
    vec2 uv = v1.xy;
    vec3 s = texture(u_src, uv).rgb;
    float m = max(s.r, max(s.g, s.b));
    bool xbad = isnan(uv.x) || isinf(uv.x);
    bool ybad = isnan(uv.y) || isinf(uv.y);
    float flags = 0.0;
    if (xbad) flags += 1.0;
    if (ybad) flags += 2.0;
    if (!xbad && uv.x < 0.0) flags += 4.0;
    if (!xbad && uv.x > 1.0) flags += 8.0;
    if (!ybad && uv.y < 0.0) flags += 16.0;
    if (!ybad && uv.y > 1.0) flags += 32.0;
    o_col = vec4(m, clamp(uv.x, 0.0, 1.0), clamp(uv.y, 0.0, 1.0), flags / 255.0);
}
