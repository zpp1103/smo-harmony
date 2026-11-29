#version 460
/* M182 ③（2026-11-21）：材质分叉探针 —— 档 3「只输出 UV」（fract 到 [0,1)，肉眼可判 UV 是否合理）。 */
layout(location = 1) in vec4 v1;
layout(location = 0) out vec4 c0;
void main() {
    c0 = vec4(fract(v1.xy), 0.0, 1.0);
}
