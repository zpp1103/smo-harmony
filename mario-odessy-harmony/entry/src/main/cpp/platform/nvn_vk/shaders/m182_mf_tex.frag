#version 460
/* M182 ③（2026-11-21）：材质分叉探针 —— 档 2「只输出采样 texel」（不含 c3 乘加）。 */
layout(set = 1, binding = 32) uniform sampler2D t0;
layout(location = 1) in vec4 v1;
layout(location = 0) out vec4 c0;
void main() {
    c0 = vec4(texture(t0, v1.xy).rgb, 1.0);
}
