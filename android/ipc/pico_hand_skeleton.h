#ifndef PICO_HAND_SKELETON_H
#define PICO_HAND_SKELETON_H

#include "pico_xr_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Synthesized OpenVR 31-bone finger curl skeleton for PICO 4 / Space Pro
 * controllers (maps trigger, grip, capacitive touches & buttons into smooth
 * finger curls, splays, and 31-bone VRBoneTransform_t hierarchy).
 * ============================================================================ */

void pico_synthesize_hand_skeleton(int hand_index,
                                   uint32_t buttons,
                                   float trigger,
                                   float grip,
                                   float thumbstick_x,
                                   float thumbstick_y,
                                   float out_finger_curl[5],
                                   float out_finger_splay[4],
                                   pico_bone_transform_t out_bones[PICO_SKELETON_BONE_COUNT]);

#ifdef __cplusplus
}
#endif

#endif /* PICO_HAND_SKELETON_H */
