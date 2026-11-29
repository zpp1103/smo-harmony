#version 450
/* M162A a2：全屏 quad 线性采样源 RT。
   采样器声明在 CPU 侧（VK_FILTER_LINEAR + VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE，a2_ensure_pipe）。
   源图 = present_offscreen 同源的那张 RT（a2_pick_src：当帧结论 / g_p_tex_key 自解析）。 */
layout(binding = 0) uniform sampler2D u_src;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_col;
void main() { o_col = texture(u_src, v_uv); }
