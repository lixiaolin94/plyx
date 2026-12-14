#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

layout(push_constant) uniform SynthPush {
    float time;
    uint  eye;
    uint  iterations;
    float gaze_x;
    float gaze_y;
    float trigger;
} pc;

float hash31(vec3 p) {
    p = fract(p * vec3(443.8975, 397.2973, 491.1871));
    p += dot(p.zxy, p.yxz + 19.19);
    return fract(p.x * p.y * p.z);
}

float value_noise(vec3 x) {
    vec3 i = floor(x);
    vec3 f = fract(x);
    f = f * f * (3.0 - 2.0 * f);

    float n000 = hash31(i + vec3(0.0, 0.0, 0.0));
    float n100 = hash31(i + vec3(1.0, 0.0, 0.0));
    float n010 = hash31(i + vec3(0.0, 1.0, 0.0));
    float n110 = hash31(i + vec3(1.0, 1.0, 0.0));
    float n001 = hash31(i + vec3(0.0, 0.0, 1.0));
    float n101 = hash31(i + vec3(1.0, 0.0, 1.0));
    float n011 = hash31(i + vec3(0.0, 1.0, 1.0));
    float n111 = hash31(i + vec3(1.0, 1.0, 1.0));

    float nx00 = mix(n000, n100, f.x);
    float nx10 = mix(n010, n110, f.x);
    float nx01 = mix(n001, n101, f.x);
    float nx11 = mix(n011, n111, f.x);
    float nxy0 = mix(nx00, nx10, f.y);
    float nxy1 = mix(nx01, nx11, f.y);
    return mix(nxy0, nxy1, f.z);
}

float fbm5(vec3 p) {
    float acc = 0.0;
    float amp = 0.5;
    for (int o = 0; o < 5; ++o) {
        acc += amp * value_noise(p);
        p = p * 2.03 + vec3(13.1, 7.7, 5.3);
        amp *= 0.5;
    }
    return acc;
}

void main() {
    float eye_shift = (pc.eye == 0u) ? -0.035 : 0.035;
    vec2 ndc = v_uv * 2.0 - 1.0;
    vec3 p = vec3((ndc.x + eye_shift) * 3.2, ndc.y * 3.2, pc.time * 0.35);

    /* Loop-carried domain-warped FBM passes calibrated via VK_QUERY_TYPE_TIMESTAMP
     * so Adreno 840 spends >= 10.0 ms GPU per stereo frame at 2x 1296x1200. */
    vec3 acc = vec3(0.0);
    float warp = 0.0;
    uint n_iters = max(pc.iterations, 1u);
    for (uint k = 0u; k < n_iters; ++k) {
        float fk = float(k) * 0.17;
        vec3 q = p + vec3(sin(warp + fk), cos(warp - fk), fk * 0.25);
        float f = fbm5(q);
        warp = f * 2.4 + 0.15 * sin(warp + f * 3.14159);
        acc += vec3(f * 0.65,
                    abs(sin(warp + fk * 0.5)) * 0.55,
                    abs(cos(warp - fk * 0.3)) * 0.85);
    }
    vec3 col = acc / float(n_iters);

    /* Subtle stereo tint + trigger accent */
    vec3 tint = (pc.eye == 0u) ? vec3(0.85, 1.05, 1.15) : vec3(0.95, 0.90, 1.20);
    col = clamp(col * tint + vec3(0.18 * pc.trigger, 0.04, 0.08), 0.0, 1.0);

    /* Gaze-tracked reticle overlay */
    vec2 g_uv = vec2(pc.gaze_x * 0.5 + 0.5, -pc.gaze_y * 0.5 + 0.5);
    vec2 d = v_uv - g_uv;
    float dist = length(d);
    if ((dist >= 0.020 && dist <= 0.025) ||
        (abs(d.x) < 0.002 && abs(d.y) < 0.015) ||
        (abs(d.y) < 0.002 && abs(d.x) < 0.015)) {
        col = vec3(0.0, 0.95, 1.0);
    }

    o_color = vec4(col, 1.0);
}
