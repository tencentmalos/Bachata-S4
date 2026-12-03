#version 450
layout(push_constant) uniform PC { vec4 rect; float z; } pc;
void main() {
    vec2 uv = vec2(float(gl_VertexIndex & 1), float(gl_VertexIndex >> 1));
    gl_Position = vec4(mix(pc.rect.xy, pc.rect.zw, uv), pc.z, 1.0);
}
