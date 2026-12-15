#ifndef PICO_POSE_MATH_H
#define PICO_POSE_MATH_H

#include "pico_xr_protocol.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Clean-room independent per-hand pose/velocity history queue & throwing math
 * (inspired by opencomposite-inversa's throwing / gravity-gloves physics)
 *
 * Why this matters for Half-Life: Alyx:
 *   Raw runtime controller velocities on mobile inside-out SLAM headsets often
 *   contain 1-frame optical jitter or lag spikes when flicking the wrist for
 *   Russells (gravity gloves) or throwing grenades/xen grenades. Maintaining
 *   an independent per-hand history ring (35 ms recency-weighted estimator +
 *   outlier rejection + grip lever-arm v = v_raw + omega x r) yields crisp,
 *   predictable throws and gravity-glove flicks at 72 Hz.
 * ============================================================================ */

#define PICO_POSE_HISTORY_LEN 16

typedef struct pico_pose_sample {
    int64_t     timestamp_ns;
    pico_vec3_t position;
    pico_quat_t orientation;
    pico_vec3_t runtime_lin_vel;
    pico_vec3_t runtime_ang_vel;
    uint32_t    flags;
} pico_pose_sample_t;

typedef struct pico_hand_pose_history {
    pico_pose_sample_t samples[PICO_POSE_HISTORY_LEN];
    uint32_t           write_idx;
    uint32_t           count;
    /* Opus N-M1: remaining frames to suppress velocity to {0,0,0} after tracking
     * loss, >80 ms gap, or >15 cm single-frame position snap. */
    uint32_t           warmup_zero_remaining;
    /* Optional controller grip-to-CoM lever arm in controller-local meters.
     * Intentionally initialized to {0, 0, 0} because guest xrizer computes the
     * exact OpenVR rigid-body lever arm when transforming poses. */
    pico_vec3_t        grip_lever_offset;
    /* Smoothing window in nanoseconds (default 35 ms ~= 2.5 frames @ 72 Hz) */
    int64_t            velocity_window_ns;
    /* Blend factor between history-estimated velocity and runtime velocity
     * (0.0 = 100% history, 1.0 = 100% runtime; default 0.30) */
    float              runtime_vel_blend;
} pico_hand_pose_history_t;

/* Floor-preserving horizontal rigid transform (STAGE -> recentered world):
 *   p' = R_y(yaw_rad) * (p - (origin_x, 0, origin_z))
 *   q' = q_y(yaw_rad) * q
 *   v' = R_y(yaw_rad) * v
 *   w' = R_y(yaw_rad) * w
 * Keeps Y 100% anchored to physical floor (Y = 0). */
typedef struct pico_recenter_xform {
    float yaw_rad;
    float origin_x;
    float origin_z;
} pico_recenter_xform_t;

void pico_pose_history_init(pico_hand_pose_history_t *hist);

/* Clear queued pose samples without changing estimator configuration */
void pico_pose_history_reset(pico_hand_pose_history_t *hist);

/* Push a new timestamped pose sample into the independent per-hand ring */
void pico_pose_history_push(pico_hand_pose_history_t *hist,
                            int64_t timestamp_ns,
                            const pico_pose_t *raw_pose);

/* Compute filtered linear & angular velocity with lever-arm compensation */
void pico_pose_history_estimate_velocity(const pico_hand_pose_history_t *hist,
                                         pico_vec3_t *out_lin_vel,
                                         pico_vec3_t *out_ang_vel);

/* Rigid-body lever-arm velocity transfer (Opus L1):
 *   v_target = v_origin + omega_origin x (p_target - p_origin) */
pico_vec3_t pico_lever_arm_velocity(pico_vec3_t origin_pos,
                                    pico_vec3_t origin_lin_vel,
                                    pico_vec3_t origin_ang_vel,
                                    pico_vec3_t target_pos);

/* Extrapolate a pose forward/backward by dt_sec using its linear & angular vel */
pico_pose_t pico_pose_predict(const pico_pose_t *base, float dt_sec);

/* Project a VIEW-space gaze pose onto an asymmetric OpenXR eye FOV to compute
 * per-eye NDC gaze coordinates in [-1, 1] (+X right, +Y up) for
 * IVRSystem_026::GetEyeTrackedFoveationCenterForProjection. */
int pico_project_gaze_to_eye_ndc(const pico_pose_t *gaze_view_space,
                                 const pico_fov_t *eye_fov,
                                 float *out_ndc_x,
                                 float *out_ndc_y);

/* Finite-vergence projection (XR-3): accounts for eye X offset (m, e.g. -0.032 L / +0.032 R)
 * relative to cyclopean VIEW origin at vergence diopters D = 1/distance_m clamped to [0, 3.33].
 * D == 0 reduces identically to infinite-distance projection. */
int pico_project_gaze_to_eye_ndc_vergence(const pico_pose_t *gaze_view_space,
                                          const pico_fov_t *eye_fov,
                                          float eye_offset_x_m,
                                          float vergence_diopters,
                                          float *out_ndc_x,
                                          float *out_ndc_y);

/* Horizontal floor-preserving recenter helpers (raw STAGE <-> recentered world) */
float                 pico_wrap_angle_pi(float rad);
float                 pico_quat_horizontal_yaw(pico_quat_t q);
pico_recenter_xform_t pico_recenter_from_pose(pico_vec3_t pos, pico_quat_t ori);
pico_pose_t           pico_recenter_apply_pose(const pico_recenter_xform_t *xf,
                                               const pico_pose_t *raw_pose);
pico_pose_t           pico_recenter_unapply_pose(const pico_recenter_xform_t *xf,
                                                 const pico_pose_t *recentered_pose);

/* Wave 14: Exact 3x3 OpenXR per-eye rotational homography mapping current swapchain UV
 * [u, v, 1] -> previous swapchain homogeneous UV [u_prev * w, v_prev * w, w] (row-major).
 * Returns effective temporal blend alpha attenuated for large rotation (>0.8 deg) or
 * translation (>2 mm), or 0.0f on invalid/discontinuous pose (>8 deg or >25 mm). */
float pico_compute_eye_reproj_homography(const pico_view_t *prev_view,
                                         const pico_view_t *curr_view,
                                         float base_alpha,
                                         float out_h[9]);

/* Quaternion / vector helpers */
pico_quat_t pico_quat_normalize(pico_quat_t q);
pico_quat_t pico_quat_mul(pico_quat_t a, pico_quat_t b);
pico_quat_t pico_quat_conj(pico_quat_t q);
pico_vec3_t pico_quat_rotate(pico_quat_t q, pico_vec3_t v);
pico_vec3_t pico_vec3_cross(pico_vec3_t a, pico_vec3_t b);

#ifdef __cplusplus
}
#endif

#endif /* PICO_POSE_MATH_H */
