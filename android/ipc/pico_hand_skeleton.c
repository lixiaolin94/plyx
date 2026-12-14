#include "pico_hand_skeleton.h"

#include <math.h>
#include <string.h>

static float clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static void set_bone(pico_bone_transform_t *b, float x, float y, float z,
                     float pitch_rad, float yaw_rad) {
    b->pos[0] = x;
    b->pos[1] = y;
    b->pos[2] = z;
    b->pos[3] = 1.0f;

    /* Euler X (curl pitch) * Y (splay yaw) -> OpenVR quaternion (w, x, y, z) */
    float cx = cosf(pitch_rad * 0.5f);
    float sx = sinf(pitch_rad * 0.5f);
    float cy = cosf(yaw_rad * 0.5f);
    float sy = sinf(yaw_rad * 0.5f);

    b->rot[0] = cx * cy;  /* w */
    b->rot[1] = sx * cy;  /* x */
    b->rot[2] = cx * sy;  /* y */
    b->rot[3] = sx * sy;  /* z */
}

/* OpenVR 31-bone layout:
 *  0: Root
 *  1: Wrist
 *  2..5:   Thumb  (0, 1, 2, 3-tip)
 *  6..10:  Index  (0-metacarpal, 1, 2, 3, 4-tip)
 * 11..15:  Middle (0-metacarpal, 1, 2, 3, 4-tip)
 * 16..20:  Ring   (0-metacarpal, 1, 2, 3, 4-tip)
 * 21..25:  Pinky  (0-metacarpal, 1, 2, 3, 4-tip)
 * 26..30:  Aux tips (Thumb..Pinky)
 */
void pico_synthesize_hand_skeleton(int hand_index,
                                   uint32_t buttons,
                                   float trigger,
                                   float grip,
                                   float thumbstick_x,
                                   float thumbstick_y,
                                   float out_finger_curl[5],
                                   float out_finger_splay[4],
                                   pico_bone_transform_t out_bones[PICO_SKELETON_BONE_COUNT]) {
    float side = (hand_index == PICO_HAND_LEFT) ? -1.0f : 1.0f;
    float trig = clamp01(trigger);
    float grp  = clamp01(grip);

    /* Thumb curl from capacitive touch / press / stick deflection */
    float thumb_curl = 0.05f;
    if (buttons & (PICO_TOUCH_THUMBSTICK | PICO_TOUCH_A_OR_X | PICO_TOUCH_B_OR_Y | PICO_TOUCH_THUMBREST)) {
        thumb_curl = 0.50f;
    }
    if (buttons & (PICO_BTN_THUMBSTICK | PICO_BTN_A_OR_X | PICO_BTN_B_OR_Y)) {
        thumb_curl = 0.90f;
    } else {
        float stick_mag = sqrtf(thumbstick_x * thumbstick_x + thumbstick_y * thumbstick_y);
        if (stick_mag > 0.15f && thumb_curl < 0.65f) {
            thumb_curl = 0.45f + 0.30f * clamp01(stick_mag);
        }
    }

    /* Index curl from trigger capacitive touch + analog pull */
    float index_curl = (buttons & PICO_TOUCH_TRIGGER) ? 0.20f : 0.05f;
    index_curl = clamp01(index_curl + trig * (1.0f - index_curl));
    if (buttons & PICO_BTN_TRIGGER_CLICK) index_curl = 1.0f;

    /* Middle, ring, pinky driven by analog grip with slight natural cascade */
    float middle_curl = clamp01(0.08f + grp * 0.92f);
    float ring_curl   = clamp01(0.10f + grp * 0.95f);
    float pinky_curl  = clamp01(0.12f + grp * 0.98f);
    if (buttons & PICO_BTN_GRIP_CLICK) {
        middle_curl = 1.0f;
        ring_curl = 1.0f;
        pinky_curl = 1.0f;
    }

    if (out_finger_curl) {
        out_finger_curl[0] = thumb_curl;
        out_finger_curl[1] = index_curl;
        out_finger_curl[2] = middle_curl;
        out_finger_curl[3] = ring_curl;
        out_finger_curl[4] = pinky_curl;
    }
    if (out_finger_splay) {
        /* Relaxed open hand splays slightly; closed fist pulls fingers together */
        out_finger_splay[0] = 0.25f * (1.0f - thumb_curl);
        out_finger_splay[1] = 0.15f * (1.0f - index_curl);
        out_finger_splay[2] = 0.12f * (1.0f - middle_curl);
        out_finger_splay[3] = 0.15f * (1.0f - ring_curl);
    }

    if (!out_bones) return;
    memset(out_bones, 0, sizeof(pico_bone_transform_t) * PICO_SKELETON_BONE_COUNT);

    /* Root & Wrist */
    set_bone(&out_bones[0], 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    set_bone(&out_bones[1], 0.0f, -0.02f, 0.04f, 0.0f, 0.0f);

    /* Thumb (bones 2..5) */
    float t_ang = thumb_curl * 0.95f;
    set_bone(&out_bones[2], -0.028f * side, -0.010f, -0.025f, t_ang * 0.35f, -0.55f * side);
    set_bone(&out_bones[3], 0.0f, 0.0f, -0.036f, t_ang * 0.55f, 0.0f);
    set_bone(&out_bones[4], 0.0f, 0.0f, -0.028f, t_ang * 0.70f, 0.0f);
    set_bone(&out_bones[5], 0.0f, 0.0f, -0.022f, 0.0f, 0.0f);

    /* 4 main fingers: Index(6), Middle(11), Ring(16), Pinky(21) */
    const float curls[4] = {index_curl, middle_curl, ring_curl, pinky_curl};
    const float base_x[4] = {-0.022f, -0.006f, 0.011f, 0.027f};
    const float seg_len[4][4] = {
        {0.068f, 0.040f, 0.025f, 0.020f}, /* Index */
        {0.070f, 0.045f, 0.028f, 0.021f}, /* Middle */
        {0.066f, 0.041f, 0.026f, 0.020f}, /* Ring */
        {0.058f, 0.032f, 0.020f, 0.018f}, /* Pinky */
    };

    for (int f = 0; f < 4; ++f) {
        int base_idx = 6 + f * 5;
        float c = curls[f];
        float splay = (f - 1.5f) * 0.04f * (1.0f - c) * side;
        /* Metacarpal */
        set_bone(&out_bones[base_idx + 0], base_x[f] * side, 0.0f, -0.015f, 0.0f, splay);
        /* Proximal, intermediate, distal, tip */
        set_bone(&out_bones[base_idx + 1], 0.0f, 0.0f, -seg_len[f][0], c * 1.35f, 0.0f);
        set_bone(&out_bones[base_idx + 2], 0.0f, 0.0f, -seg_len[f][1], c * 1.45f, 0.0f);
        set_bone(&out_bones[base_idx + 3], 0.0f, 0.0f, -seg_len[f][2], c * 1.05f, 0.0f);
        set_bone(&out_bones[base_idx + 4], 0.0f, 0.0f, -seg_len[f][3], 0.0f, 0.0f);
    }

    /* Aux bones (26..30): mirror fingertip reference positions */
    out_bones[26] = out_bones[5];
    out_bones[27] = out_bones[10];
    out_bones[28] = out_bones[15];
    out_bones[29] = out_bones[20];
    out_bones[30] = out_bones[25];
}
