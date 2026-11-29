#version 450
/* M162A a2：present_clear GPU quad 的顶点着色器。
   letterbox 顶点数据由 CPU 按 win_fill.c:288-295 的整数几何换算成 NDC 后经 push constant 传入：
   rect = (x0, y0, x1, y1)，Vulkan NDC y 向下（行 0 = 屏顶），内容区左上/右下。
   四个角由 gl_VertexIndex 展开（tri_spv.h 的 gl_VertexIndex 套路，无顶点缓冲）。
   UV 恒为源图全幅 0..1（NO CROP，与 present_offscreen/CPU 路径同语义：缩放交给采样器）。 */
layout(push_constant) uniform a2rect { vec4 rect; } pc;
layout(location = 0) out vec2 v_uv;
void main() {
    bool rx = (gl_VertexIndex & 1u) != 0u;
    bool ry = (gl_VertexIndex & 2u) != 0u;
    v_uv = vec2(rx ? 1.0 : 0.0, ry ? 1.0 : 0.0);
    gl_Position = vec4(rx ? pc.rect.z : pc.rect.x,
                       ry ? pc.rect.w : pc.rect.y, 0.0, 1.0);
}
