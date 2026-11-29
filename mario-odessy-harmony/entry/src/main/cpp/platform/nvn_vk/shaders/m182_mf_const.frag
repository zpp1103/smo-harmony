#version 460
/* M182 ③（2026-11-21 修订）：材质分叉探针 —— 档 1「常量色」（与描述符完全无关）。
   为什么不用 CB3 系数：目标 key 0c70f5be9430cba7（scene world）的 cbuf_mask 未必含 bit3，
   若绑不上 b3，读出来是未定义值 ⇒ 档 1 必须不碰任何描述符。品红 (1,0,1,1) 一眼可辨。
   再生：glslangValidator -V --target-env vulkan1.3 -S frag m182_mf_const.frag -o m182_mf_const.spv
        && xxd -i -n m182_mf_const_spv m182_mf_const.spv   （产物嵌进 ../m182_matfork_spv.h） */
layout(location = 0) out vec4 c0;
void main() {
    c0 = vec4(1.0, 0.0, 1.0, 1.0);
}
