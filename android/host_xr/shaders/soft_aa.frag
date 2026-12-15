#version 450

layout(set = 0, binding = 0) uniform sampler2D uSrc;
layout(set = 0, binding = 1) uniform sampler2D uHistory;

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outSwapchainColor;
layout(location = 1) out vec4 outHistoryColor;

layout(push_constant) uniform Push {
    vec4 uv_xform;       // xy = offset, zw = scale (maps dst [0..1] -> active src UV)
    vec4 reproj_row0;    // xyz = H[0..2], w = taa_alpha
    vec4 reproj_row1;    // xyz = H[3..5], w = cas_strength
    vec4 reproj_row2;    // xyz = H[6..8], w = periph_smooth
    vec2 src_texel;      // (1.0 / src_w, 1.0 / src_h)
    vec2 hist_texel;     // (1.0 / hist_w, 1.0 / hist_h)
    vec2 active_uv_max;  // ((sx1 - 0.5) / src_w, (sy1 - 0.5) / src_h)
    vec2 gaze_uv;        // [0..1] active viewport gaze center
    float aspect;        // active_w / active_h
    float edge_soft;     // 1.0 (soft), 1.25 (ultra_soft)
    uint flags;          // bit0: dst_is_srgb, bit1: firefly_clamp, bit2: taa_valid
    float foveal_r;      // active 1x1->2x2 FDM radius in UV units [0.20..0.38] (aligned at byte 108)
    vec2 hist_uv_scale;  // (view_w / hist_w, view_h / hist_h)
    vec2 hist_uv_max;    // ((view_w - 0.5) / hist_w, (view_h - 0.5) / hist_h) (total 128 bytes)
} pc;

float luma(vec3 rgb) {
    return dot(rgb, vec3(0.299, 0.587, 0.114));
}

vec3 srgb_to_linear(vec3 c) {
    vec3 s = clamp(c, 0.0, 1.0);
    bvec3 lo = lessThanEqual(s, vec3(0.04045));
    vec3 lin_lo = s / 12.92;
    vec3 lin_hi = pow((s + 0.055) / 1.055, vec3(2.4));
    return mix(lin_hi, lin_lo, lo);
}

vec3 sampleSrc(vec2 uv, vec2 uv_lo, vec2 uv_hi) {
    return texture(uSrc, clamp(uv, uv_lo, uv_hi)).rgb;
}

vec3 rgbToYCoCg(vec3 c) {
    float y  =  0.25 * c.r + 0.50 * c.g + 0.25 * c.b;
    float co =  0.50 * c.r              - 0.50 * c.b;
    float cg = -0.25 * c.r + 0.50 * c.g - 0.25 * c.b;
    return vec3(y, co, cg);
}

vec3 ycocgToRgb(vec3 c) {
    float t = c.x - c.z;
    return vec3(t + c.y, c.x + c.z, t - c.y);
}

// Ray-box clip from box center toward history sample in YCoCg space (preserves hue/chroma)
vec3 clipAABB(vec3 aabbMin, vec3 aabbMax, vec3 center, vec3 hist) {
    vec3 boxCenter = 0.5 * (aabbMax + aabbMin);
    vec3 boxExtents = max(0.5 * (aabbMax - aabbMin), vec3(1e-5));
    vec3 vClip = hist - boxCenter;
    vec3 vUnit = vClip / boxExtents;
    vec3 aUnit = abs(vUnit);
    float maUnit = max(aUnit.x, max(aUnit.y, aUnit.z));
    if (maUnit > 1.0) {
        return boxCenter + vClip / maUnit;
    }
    return hist;
}

// 5-tap Catmull-Rom bicubic history lookup (eliminates recursive bilinear softening)
vec3 sampleHistoryCatmullRom(vec2 uv, vec2 invSize, vec2 hhi_override) {
    vec2 texSize = 1.0 / invSize;
    vec2 samplePos = uv * texSize;
    vec2 texPos1 = floor(samplePos - 0.5) + 0.5;
    vec2 f = samplePos - texPos1;

    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);

    vec2 w12 = w1 + w2;
    vec2 offset12 = w2 / max(w12, vec2(1e-5));

    vec2 hlo = invSize * 0.5;
    vec2 hhi = max(hlo, min(1.0 - hlo, hhi_override));
    vec2 texPos0  = clamp((texPos1 - 1.0) * invSize, hlo, hhi);
    vec2 texPos3  = clamp((texPos1 + 2.0) * invSize, hlo, hhi);
    vec2 texPos12 = clamp((texPos1 + offset12) * invSize, hlo, hhi);

    vec3 result = vec3(0.0);
    float w01 = w12.x * w0.y;
    float w10 = w0.x  * w12.y;
    float w11 = w12.x * w12.y;
    float w21 = w3.x  * w12.y;
    float w12y = w12.x * w3.y;

    result += texture(uHistory, vec2(texPos12.x, texPos0.y)).rgb  * w01;
    result += texture(uHistory, vec2(texPos0.x,  texPos12.y)).rgb * w10;
    result += texture(uHistory, vec2(texPos12.x, texPos12.y)).rgb * w11;
    result += texture(uHistory, vec2(texPos3.x,  texPos12.y)).rgb * w21;
    result += texture(uHistory, vec2(texPos12.x, texPos3.y)).rgb  * w12y;
    float wSum = w01 + w10 + w11 + w21 + w12y;
    return clamp(result / max(wSum, 1e-5), 0.0, 1.0);
}

void main() {
    vec2 uv_lo = min(pc.uv_xform.xy, pc.uv_xform.xy + pc.uv_xform.zw) + pc.src_texel * 0.5;
    vec2 uv_hi = max(pc.uv_xform.xy, pc.uv_xform.xy + pc.uv_xform.zw) - pc.src_texel * 0.5;
    uv_hi = max(uv_lo, min(uv_hi, pc.active_uv_max));

    vec2 uv = clamp(pc.uv_xform.xy + vUv * pc.uv_xform.zw, uv_lo, uv_hi);
    vec2 tx = pc.src_texel;

    // Un-aspected UV radius aligned to Source 2 default 0.22 1x1->2x2 FDM boundary
    // (for custom fove_radial_inner/outer overrides, host estimates midpoint pending calibration)
    float r_edge = clamp(pc.foveal_r, 0.20, 0.38);
    float r_fdm = length(vUv - pc.gaze_uv);
    float periph = smoothstep(r_edge - 0.025, r_edge + 0.015, r_fdm);

    // Stage A: Strictly 9 source taps at +-1 texel across 100% of pixels + isolated firefly clamp
    vec3 M  = sampleSrc(uv, uv_lo, uv_hi);
    vec3 N  = sampleSrc(uv + vec2( 0.0, -tx.y), uv_lo, uv_hi);
    vec3 S  = sampleSrc(uv + vec2( 0.0,  tx.y), uv_lo, uv_hi);
    vec3 W  = sampleSrc(uv + vec2(-tx.x,  0.0), uv_lo, uv_hi);
    vec3 E  = sampleSrc(uv + vec2( tx.x,  0.0), uv_lo, uv_hi);
    vec3 NW = sampleSrc(uv + vec2(-tx.x, -tx.y), uv_lo, uv_hi);
    vec3 NE = sampleSrc(uv + vec2( tx.x, -tx.y), uv_lo, uv_hi);
    vec3 SW = sampleSrc(uv + vec2(-tx.x,  tx.y), uv_lo, uv_hi);
    vec3 SE = sampleSrc(uv + vec2( tx.x,  tx.y), uv_lo, uv_hi);

    float lM = luma(M);
    float lN = luma(N);
    float lS = luma(S);
    float lW = luma(W);
    float lE = luma(E);

    float lMaxNb = max(max(lN, lS), max(lW, lE));
    float lMinNb = min(min(lN, lS), min(lW, lE));
    float lMax = max(lM, lMaxNb);
    float lMin = min(lM, lMinNb);
    float range = lMax - lMin;

    vec3 baseRgb = M;
    bool fireflyClamped = false;
    if ((pc.flags & 2u) != 0u && lM > lMaxNb + 0.20) {
        vec3 nbMin = min(min(N, S), min(W, E));
        vec3 nbMax = max(max(N, S), max(W, E));
        vec3 clamped = clamp(M, nbMin, nbMax + vec3(0.14));
        baseRgb = mix(M, clamped, 0.65);
        lM = luma(baseRgb);
        fireflyClamped = true;
    }

    // Stage B1: Pre-TAA phase-invariant 2x2->1x1 bilinear de-blocking ([1 2 1]x[1 2 1]/16).
    // Equivalent to bilinear interpolation on aligned 2x2 FDM blocks with 0 extra texture taps;
    // at r_fdm <= r_edge - 0.025 (1x1 fovea), deblock_w == 0.0 so fovea is 100% untouched.
    float periph_smooth = pc.reproj_row2.w;
    float deblock_w = periph * clamp(0.92 * periph_smooth, 0.0, 1.0);
    vec3 rgb_deblock = (4.0 * baseRgb + 2.0 * (N + S + W + E) + (NW + NE + SW + SE)) * (1.0 / 16.0);
    vec3 rgb_pre = mix(baseRgb, rgb_deblock, deblock_w);

    // Stage B2: 10-step dual-direction FXAA 3.11 Quality with phase-invariant 2.0*tx peripheral walk
    // Early-out leaves smooth regions and dark-toe 1..32 gradients 100% untouched.
    vec3 rgb_spatial = rgb_pre;
    if (range >= max(0.028, lMax * 0.085)) {
        float lNW = luma(NW);
        float lNE = luma(NE);
        float lSW = luma(SW);
        float lSE = luma(SE);

        float edgeHorz = abs(-2.0 * lW + lNW + lSW)
                       + 2.0 * abs(-2.0 * lM + lN + lS)
                       + abs(-2.0 * lE + lNE + lSE);
        float edgeVert = abs(-2.0 * lN + lNW + lNE)
                       + 2.0 * abs(-2.0 * lM + lW + lE)
                       + abs(-2.0 * lS + lSW + lSE);
        bool isHorz = (edgeHorz >= edgeVert);

        float l1 = isHorz ? lN : lW;
        float l2 = isHorz ? lS : lE;
        float grad1 = abs(l1 - lM);
        float grad2 = abs(l2 - lM);
        bool is1Steepest = (grad1 >= grad2);
        float gradScaled = 0.25 * max(grad1, grad2);

        float stepLen = isHorz ? tx.y : tx.x;
        float lLocalAvg;
        if (is1Steepest) {
            stepLen = -stepLen;
            lLocalAvg = 0.5 * (l1 + lM);
        } else {
            lLocalAvg = 0.5 * (l2 + lM);
        }

        vec2 curUv = uv;
        if (isHorz) {
            curUv.y += stepLen * 0.5;
        } else {
            curUv.x += stepLen * 0.5;
        }

        vec2 walkTx = tx * mix(1.0, 2.0, periph);
        vec2 offset = isHorz ? vec2(walkTx.x, 0.0) : vec2(0.0, walkTx.y);
        vec2 uv1 = curUv - offset;
        vec2 uv2 = curUv + offset;

        float lEnd1 = luma(sampleSrc(uv1, uv_lo, uv_hi)) - lLocalAvg;
        float lEnd2 = luma(sampleSrc(uv2, uv_lo, uv_hi)) - lLocalAvg;
        bool reached1 = abs(lEnd1) >= gradScaled;
        bool reached2 = abs(lEnd2) >= gradScaled;

        const float kSteps[10] = float[10](1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 3.0, 4.0, 6.0);
        for (int i = 1; i < 10; ++i) {
            if (reached1 && reached2) break;
            if (!reached1) {
                uv1 -= offset * kSteps[i];
                lEnd1 = luma(sampleSrc(uv1, uv_lo, uv_hi)) - lLocalAvg;
                reached1 = abs(lEnd1) >= gradScaled;
            }
            if (!reached2) {
                uv2 += offset * kSteps[i];
                lEnd2 = luma(sampleSrc(uv2, uv_lo, uv_hi)) - lLocalAvg;
                reached2 = abs(lEnd2) >= gradScaled;
            }
        }

        float dist1 = isHorz ? (uv.x - uv1.x) : (uv.y - uv1.y);
        float dist2 = isHorz ? (uv2.x - uv.x) : (uv2.y - uv.y);
        bool isDir1 = dist1 < dist2;
        float distFinal = min(dist1, dist2);
        float edgeThickness = max(dist1 + dist2, 1e-6);

        bool isLumaCenterSmaller = lM < lLocalAvg;
        bool correctVar = ((isDir1 ? lEnd1 : lEnd2) < 0.0) != isLumaCenterSmaller;
        float pixelOffset = correctVar ? (-distFinal / edgeThickness + 0.5) : 0.0;

        float lAvg = (1.0 / 12.0) * (2.0 * (lN + lS + lW + lE) + (lNW + lNE + lSW + lSE));
        float subpix1 = clamp(abs(lAvg - lM) / max(range, 1e-5), 0.0, 1.0);
        float subpix2 = (-2.0 * subpix1 + 3.0) * subpix1 * subpix1;
        float subpixCap = mix(0.25, 0.40, periph) * pc.edge_soft;
        float subpixFinal = subpix2 * subpix2 * clamp(subpixCap, 0.0, 0.48);
        float finalOffset = max(pixelOffset, subpixFinal);

        if (finalOffset > 0.001) {
            vec2 finalUv = uv;
            if (isHorz) {
                finalUv.y += finalOffset * stepLen;
            } else {
                finalUv.x += finalOffset * stepLen;
            }
            vec3 fxaaSample = sampleSrc(finalUv, uv_lo, uv_hi);
            if (fireflyClamped) {
                fxaaSample = min(fxaaSample, baseRgb);
            }
            rgb_spatial = mix(fxaaSample, 0.5 * (fxaaSample + rgb_deblock), 0.5 * deblock_w);
        }
    }

    // Stage C: Rotational-homography VR-TAA AFTER spatial de-blocking & FXAA (zero post-TAA leak,
    // steady-state fixed point H = rgb_spatial without recursive spatial blur compounding).
    // Scales taa_alpha proportionally in periphery so translational parallax damping (0.0) holds.
    vec3 rgb_taa = rgb_spatial;
    float taa_alpha = pc.reproj_row0.w;
    if ((pc.flags & 4u) != 0u && taa_alpha > 0.001) {
        vec3 hp = vec3(
            dot(pc.reproj_row0.xyz, vec3(vUv, 1.0)),
            dot(pc.reproj_row1.xyz, vec3(vUv, 1.0)),
            dot(pc.reproj_row2.xyz, vec3(vUv, 1.0))
        );
        if (hp.z > 1e-4) {
            vec2 uv_prev = hp.xy / hp.z;
            vec2 vp_texel = pc.hist_texel / max(pc.hist_uv_scale, vec2(1e-5));
            if (uv_prev.x >= vp_texel.x && uv_prev.x <= 1.0 - vp_texel.x &&
                uv_prev.y >= vp_texel.y && uv_prev.y <= 1.0 - vp_texel.y) {
                vec2 uv_hist = uv_prev * pc.hist_uv_scale;
                vec3 histRgb = sampleHistoryCatmullRom(uv_hist, pc.hist_texel, pc.hist_uv_max);

                vec3 yM  = rgbToYCoCg(baseRgb);
                vec3 yN  = rgbToYCoCg(N);
                vec3 yS  = rgbToYCoCg(S);
                vec3 yW  = rgbToYCoCg(W);
                vec3 yE  = rgbToYCoCg(E);
                vec3 yNW = rgbToYCoCg(NW);
                vec3 yNE = rgbToYCoCg(NE);
                vec3 ySW = rgbToYCoCg(SW);
                vec3 ySE = rgbToYCoCg(SE);
                vec3 ySp = rgbToYCoCg(rgb_spatial);

                vec3 m1 = yM + yN + yS + yW + yE + yNW + yNE + ySW + ySE;
                vec3 m2 = yM*yM + yN*yN + yS*yS + yW*yW + yE*yE
                        + yNW*yNW + yNE*yNE + ySW*ySW + ySE*ySE;
                vec3 mu = m1 * (1.0 / 9.0);
                vec3 sigma = sqrt(max(m2 * (1.0 / 9.0) - mu * mu, vec3(0.0)));

                vec3 cmin = min(ySp, min(yM, min(min(min(yN, yS), min(yW, yE)),
                                                 min(min(yNW, yNE), min(ySW, ySE)))));
                vec3 cmax = max(ySp, max(yM, max(max(max(yN, yS), max(yW, yE)),
                                                 max(max(yNW, yNE), max(ySW, ySE)))));

                float eff_taa_alpha = min(0.60, taa_alpha * mix(1.0, 2.10, periph));
                float sigma_k = mix(1.18, 1.28, periph);

                vec3 aabbMin = max(cmin, mu - sigma_k * sigma);
                vec3 aabbMax = min(cmax, mu + sigma_k * sigma);
                aabbMin = min(aabbMin, aabbMax);

                vec3 yHist = rgbToYCoCg(histRgb);
                vec3 yClipped = clipAABB(aabbMin, aabbMax, ySp, yHist);
                vec3 histClamped = clamp(ycocgToRgb(yClipped), 0.0, 1.0);
                rgb_taa = mix(rgb_spatial, histClamped, eff_taa_alpha);
            }
        }
    }

    // Attachment 1 ALWAYS stores un-sharpened temporally-stabilized perceptual sRGB
    outHistoryColor = vec4(rgb_taa, 1.0);

    // Foveal Contrast-Adaptive Sharpening (strictly inside 1x1 gaze core where deblock_w == 0)
    vec3 rgb_final = rgb_taa;
    float cas_s = pc.reproj_row1.w;
    if (cas_s > 0.001) {
        float fovea_w = 1.0 - smoothstep(r_edge - 0.070, r_edge - 0.025, r_fdm);
        float non_edge = 1.0 - smoothstep(0.035, 0.10, range);
        float eff_cas = clamp(cas_s, 0.0, 1.0) * fovea_w * non_edge;
        if (eff_cas > 0.001) {
            vec3 min5 = min(rgb_taa, min(min(N, S), min(W, E)));
            vec3 max5 = max(rgb_taa, max(max(N, S), max(W, E)));
            vec3 amp = sqrt(clamp(min(min5, 1.0 - max5) / max(max5, vec3(1e-4)), 0.0, 1.0));
            vec3 w_cas = (-0.20 * eff_cas) * amp;
            vec3 rgb_cas = (rgb_taa + w_cas * (N + S + W + E)) / (1.0 + 4.0 * w_cas);
            rgb_final = clamp(rgb_cas, min5, max5);
        }
    }

    // Exact IEEE-754 fp32 sRGB -> linear output when swapchain attachment is R8G8B8A8_SRGB
    if ((pc.flags & 1u) != 0u) {
        rgb_final = srgb_to_linear(rgb_final);
    }

    outSwapchainColor = vec4(rgb_final, 1.0);
}
