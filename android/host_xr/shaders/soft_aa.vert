#version 450

layout(location = 0) out vec2 vUv;

void main() {
    // Fullscreen triangle covering NDC [-1, 1] x [-1, 1] without vertex buffers
    vec2 uv = vec2((gl_VertexIndex == 1) ? 2.0 : 0.0,
                   (gl_VertexIndex == 2) ? 2.0 : 0.0);
    vUv = uv;
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
