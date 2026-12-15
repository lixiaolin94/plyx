#include "pico_pose_math.h"
#include "pico_xr_protocol.h"

#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static int approx(float a, float b, float eps) {
    return fabsf(a - b) <= eps;
}

static int vec3_approx(pico_vec3_t a, pico_vec3_t b, float eps) {
    return approx(a.x, b.x, eps) && approx(a.y, b.y, eps) && approx(a.z, b.z, eps);
}

static int quat_equiv(pico_quat_t a, pico_quat_t b, float eps) {
    float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (dot < 0.0f) {
        b.x = -b.x; b.y = -b.y; b.z = -b.z; b.w = -b.w;
    }
    return approx(a.x, b.x, eps) && approx(a.y, b.y, eps) &&
           approx(a.z, b.z, eps) && approx(a.w, b.w, eps);
}

static pico_quat_t quat_from_axis_angle(pico_vec3_t axis, float angle_rad) {
    float n = sqrtf(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
    if (n < 1e-6f) {
        pico_quat_t id = {0.0f, 0.0f, 0.0f, 1.0f};
        return id;
    }
    float half = 0.5f * angle_rad;
    float s = sinf(half) / n;
    pico_quat_t q = {axis.x * s, axis.y * s, axis.z * s, cosf(half)};
    return pico_quat_normalize(q);
}

static void test_shm_abi_offsets(void) {
    assert(PICO_XR_PROTOCOL_VERSION == 2u);
    assert(offsetof(pico_xr_shm_t, recenter_seq) == 24);
    assert(offsetof(pico_xr_shm_t, guest_flags) == 28);
    assert(offsetof(pico_xr_shm_t, host_frame_seq32) == 64);
    assert(offsetof(pico_xr_shm_t, audio) == 24560);
    assert(offsetof(pico_xr_shm_t, late_pose) == 57408);
    assert(sizeof(pico_frame_state_t) == 2768);
    assert(offsetof(pico_frame_state_t, last_gpu_us) ==
           offsetof(pico_frame_state_t, refresh_rate_hz_x100) + 4);
    assert(sizeof(pico_late_pose_snapshot_t) == 352);
    assert(sizeof(pico_xr_shm_t) == 57760);
    assert(PICO_GUEST_FLAG_LOADING == 1u);
    printf("  [PASS] shm v2 ABI offsets (recenter_seq=24, guest_flags=28, host_frame_seq32=64, audio=24560, late_pose=57408, last_gpu_us=%zu, size=%zu)\n",
           offsetof(pico_frame_state_t, last_gpu_us), sizeof(pico_xr_shm_t));
}

/* Opus M2: tracking loss + 500 ms gap + reconnect at +0.2 m must produce 0.0 m/s spike */
static void test_tracking_loss_reconnect_no_spike(void) {
    pico_hand_pose_history_t hist;
    pico_pose_history_init(&hist);
    assert(vec3_approx(hist.grip_lever_offset, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));

    const uint32_t kTracked =
        PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID |
        PICO_POSE_POSITION_TRACKED | PICO_POSE_ORIENTATION_TRACKED;
    const int64_t kFrameNs = 13888889LL; /* 72 Hz */

    pico_pose_t p;
    memset(&p, 0, sizeof(p));
    p.orientation = (pico_quat_t){0.0f, 0.0f, 0.0f, 1.0f};
    p.position = (pico_vec3_t){0.10f, 1.10f, -0.35f};
    p.flags = kTracked;

    int64_t t = 1000000000LL;
    for (int i = 0; i < 5; ++i) {
        pico_pose_history_push(&hist, t, &p);
        t += kFrameNs;
    }
    assert(hist.count == 5);

    /* Case 1: Tracking lost -> history immediately cleared */
    pico_pose_t lost = p;
    lost.flags = PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID; /* NOT TRACKED */
    pico_pose_history_push(&hist, t, &lost);
    assert(hist.count == 0);

    pico_vec3_t lin = {99.0f, 99.0f, 99.0f};
    pico_vec3_t ang = {99.0f, 99.0f, 99.0f};
    pico_pose_history_estimate_velocity(&hist, &lin, &ang);
    assert(vec3_approx(lin, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));
    assert(vec3_approx(ang, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));

    /* 500 ms gap + reconnect jumped by +0.2 m on X, with unstabilized PICO runtime XrSpaceVelocity */
    t += 500000000LL;
    pico_pose_t reconn = p;
    reconn.position.x += 0.20f;
    reconn.linear_velocity = (pico_vec3_t){-1.66f, -1.59f, 1.23f};
    reconn.angular_velocity = (pico_vec3_t){0.50f, -0.40f, 0.30f};
    reconn.flags = kTracked | PICO_POSE_LINEAR_VEL_VALID | PICO_POSE_ANGULAR_VEL_VALID;
    pico_pose_history_push(&hist, t, &reconn);
    assert(hist.count == 1);

    pico_pose_history_estimate_velocity(&hist, &lin, &ang);
    assert(vec3_approx(lin, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));
    assert(vec3_approx(ang, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));

    /* Second frame after reconnect: count == 2 (< 3), still suppresses runtime boot/wake spike */
    t += kFrameNs;
    pico_pose_history_push(&hist, t, &reconn);
    assert(hist.count == 2);
    pico_pose_history_estimate_velocity(&hist, &lin, &ang);
    assert(vec3_approx(lin, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));
    assert(vec3_approx(ang, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));

    /* Case 2: Direct 500 ms gap while tracked (no intervening untracked sample) + +0.2 m jump */
    t += kFrameNs;
    pico_pose_history_push(&hist, t, &reconn);
    assert(hist.count == 3);

    t += 500000000LL;
    reconn.position.x += 0.20f;
    pico_pose_history_push(&hist, t, &reconn);
    assert(hist.count == 1);
    pico_pose_history_estimate_velocity(&hist, &lin, &ang);
    assert(vec3_approx(lin, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));
    assert(vec3_approx(ang, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));

    printf("  [PASS] M2 tracking loss + 500ms gap + +0.2m reconnect + runtime boot spike suppressed to 0.0 m/s\n");
}

/* Opus L2: synthetic 35 ms wrist flick matches analytic linear & angular velocity within < 5% */
static void test_wrist_flick_velocity_accuracy(void) {
    pico_hand_pose_history_t hist;
    pico_pose_history_init(&hist);

    const uint32_t kTrackedWithBogusRt =
        PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID |
        PICO_POSE_POSITION_TRACKED | PICO_POSE_ORIENTATION_TRACKED |
        PICO_POSE_LINEAR_VEL_VALID | PICO_POSE_ANGULAR_VEL_VALID;

    const pico_vec3_t v_true = {1.50f, 2.20f, -2.80f}; /* m/s */
    const pico_vec3_t w_true = {1.20f, -6.00f, 3.00f}; /* rad/s */
    const float w_mag = sqrtf(w_true.x * w_true.x + w_true.y * w_true.y + w_true.z * w_true.z);

    const int64_t kFrameNs = 13888889LL; /* 72 Hz (~13.89 ms) */
    const int64_t t0 = 5000000000LL;
    const pico_vec3_t p0 = {0.25f, 1.05f, -0.40f};
    const pico_quat_t q0 = quat_from_axis_angle((pico_vec3_t){0.2f, 0.9f, -0.3f}, 0.6f);

    /* Push 5 frames (~55.6 ms covering the 35 ms smoothing window) */
    for (int i = 0; i < 5; ++i) {
        int64_t ti = t0 + i * kFrameNs;
        float dt = (float)(ti - t0) * 1e-9f;
        pico_pose_t p;
        memset(&p, 0, sizeof(p));
        p.position.x = p0.x + v_true.x * dt;
        p.position.y = p0.y + v_true.y * dt;
        p.position.z = p0.z + v_true.z * dt;
        pico_quat_t dq = quat_from_axis_angle(w_true, w_mag * dt);
        p.orientation = pico_quat_normalize(pico_quat_mul(dq, q0));
        /* Bogus zero runtime velocity with VALID bit set (simulates PICO runtime quirk) */
        p.linear_velocity = (pico_vec3_t){0.0f, 0.0f, 0.0f};
        p.angular_velocity = (pico_vec3_t){0.0f, 0.0f, 0.0f};
        p.flags = kTrackedWithBogusRt;
        pico_pose_history_push(&hist, ti, &p);
    }

    pico_vec3_t est_lin, est_ang;
    pico_pose_history_estimate_velocity(&hist, &est_lin, &est_ang);

    float lin_err = sqrtf((est_lin.x - v_true.x) * (est_lin.x - v_true.x) +
                          (est_lin.y - v_true.y) * (est_lin.y - v_true.y) +
                          (est_lin.z - v_true.z) * (est_lin.z - v_true.z));
    float lin_mag = sqrtf(v_true.x * v_true.x + v_true.y * v_true.y + v_true.z * v_true.z);
    float lin_rel = lin_err / lin_mag;

    float ang_err = sqrtf((est_ang.x - w_true.x) * (est_ang.x - w_true.x) +
                          (est_ang.y - w_true.y) * (est_ang.y - w_true.y) +
                          (est_ang.z - w_true.z) * (est_ang.z - w_true.z));
    float ang_rel = ang_err / w_mag;

    assert(lin_rel < 0.05f);
    assert(ang_rel < 0.05f);
    printf("  [PASS] L2 35ms wrist flick accuracy (lin_err=%.3f%%, ang_err=%.3f%%)\n",
           lin_rel * 100.0f, ang_rel * 100.0f);
}

/* P1: horizontal recenter aligns front/-Z & (X,Z)=(0,0), preserves floor Y=0,
 * and round-trips recenter -> inverse_recenter == identity */
static void test_recenter_floor_and_roundtrip(void) {
    const float kDeg2Rad = 3.14159265358979323846f / 180.0f;

    /* HMD standing at (1.35, 1.68, -2.10), turned +127 deg yaw, -22 deg pitch, +8 deg roll */
    pico_quat_t q_yaw   = quat_from_axis_angle((pico_vec3_t){0.0f, 1.0f, 0.0f}, 127.0f * kDeg2Rad);
    pico_quat_t q_pitch = quat_from_axis_angle((pico_vec3_t){1.0f, 0.0f, 0.0f}, -22.0f * kDeg2Rad);
    pico_quat_t q_roll  = quat_from_axis_angle((pico_vec3_t){0.0f, 0.0f, 1.0f}, 8.0f * kDeg2Rad);
    pico_quat_t hmd_ori = pico_quat_normalize(pico_quat_mul(q_yaw, pico_quat_mul(q_pitch, q_roll)));

    pico_pose_t hmd_raw;
    memset(&hmd_raw, 0, sizeof(hmd_raw));
    hmd_raw.position = (pico_vec3_t){1.35f, 1.68f, -2.10f};
    hmd_raw.orientation = hmd_ori;
    hmd_raw.linear_velocity = (pico_vec3_t){0.4f, -0.1f, 0.7f};
    hmd_raw.angular_velocity = (pico_vec3_t){0.2f, 1.3f, -0.5f};
    hmd_raw.flags = PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID |
                    PICO_POSE_POSITION_TRACKED | PICO_POSE_ORIENTATION_TRACKED |
                    PICO_POSE_LINEAR_VEL_VALID | PICO_POSE_ANGULAR_VEL_VALID;

    pico_recenter_xform_t xf = pico_recenter_from_pose(hmd_raw.position, hmd_raw.orientation);
    pico_pose_t hmd_rec = pico_recenter_apply_pose(&xf, &hmd_raw);

    /* Recentered HMD sits at X=0, Z=0, Y=1.68 (exact floor height preserved!) */
    assert(approx(hmd_rec.position.x, 0.0f, 1e-5f));
    assert(approx(hmd_rec.position.y, 1.68f, 1e-6f));
    assert(approx(hmd_rec.position.z, 0.0f, 1e-5f));

    /* Recentered HMD horizontal forward points dead-ahead along -Z */
    pico_vec3_t fwd = pico_quat_rotate(hmd_rec.orientation, (pico_vec3_t){0.0f, 0.0f, -1.0f});
    assert(approx(fwd.x, 0.0f, 1e-5f));
    assert(fwd.z < -0.90f);

    /* Floor anchor check: a point on physical floor (Y=0) stays at Y=0 */
    pico_pose_t floor_pt = hmd_raw;
    floor_pt.position = (pico_vec3_t){-0.5f, 0.0f, 3.2f};
    pico_pose_t floor_rec = pico_recenter_apply_pose(&xf, &floor_pt);
    assert(approx(floor_rec.position.y, 0.0f, 1e-6f));

    /* Round-trip check for HMD, offset stereo eye, and controller poses */
    const pico_pose_t cases[3] = {
        hmd_raw,
        {
            .orientation = pico_quat_normalize(pico_quat_mul(
                quat_from_axis_angle((pico_vec3_t){0.0f, 1.0f, 0.0f}, -63.0f * kDeg2Rad),
                quat_from_axis_angle((pico_vec3_t){1.0f, 0.0f, 0.0f}, 15.0f * kDeg2Rad))),
            .position = {1.31f, 1.67f, -2.07f},
            .flags = hmd_raw.flags,
            .linear_velocity = {-1.2f, 0.3f, 2.1f},
            .angular_velocity = {-0.8f, 2.4f, 1.1f},
        },
        {
            .orientation = quat_from_axis_angle((pico_vec3_t){0.4f, -0.7f, 0.5f}, 2.1f),
            .position = {0.82f, 0.95f, -1.73f},
            .flags = hmd_raw.flags,
            .linear_velocity = {3.1f, -1.4f, -2.2f},
            .angular_velocity = {4.0f, -3.5f, 2.2f},
        },
    };

    for (int i = 0; i < 3; ++i) {
        pico_pose_t rec = pico_recenter_apply_pose(&xf, &cases[i]);
        assert(approx(rec.position.y, cases[i].position.y, 1e-6f));
        pico_pose_t rt = pico_recenter_unapply_pose(&xf, &rec);
        assert(vec3_approx(rt.position, cases[i].position, 1e-5f));
        assert(quat_equiv(rt.orientation, cases[i].orientation, 1e-5f));
        assert(vec3_approx(rt.linear_velocity, cases[i].linear_velocity, 1e-5f));
        assert(vec3_approx(rt.angular_velocity, cases[i].angular_velocity, 1e-5f));
        assert(rt.flags == cases[i].flags);
    }

    /* Near-vertical pitch gimbal-lock fallback check (+89 deg pitch) */
    pico_quat_t q_up = pico_quat_normalize(pico_quat_mul(
        quat_from_axis_angle((pico_vec3_t){0.0f, 1.0f, 0.0f}, -45.0f * kDeg2Rad),
        quat_from_axis_angle((pico_vec3_t){1.0f, 0.0f, 0.0f}, 89.0f * kDeg2Rad)));
    pico_recenter_xform_t xf_up = pico_recenter_from_pose((pico_vec3_t){0.5f, 1.7f, 0.5f}, q_up);
    assert(approx(xf_up.yaw_rad, 45.0f * kDeg2Rad, 1e-3f));
    pico_pose_t up_pose = hmd_raw;
    up_pose.orientation = q_up;
    pico_pose_t up_rec = pico_recenter_apply_pose(&xf_up, &up_pose);
    pico_pose_t up_back = pico_recenter_unapply_pose(&xf_up, &up_rec);
    assert(vec3_approx(up_back.position, up_pose.position, 1e-5f));
    assert(quat_equiv(up_back.orientation, up_pose.orientation, 1e-5f));

    printf("  [PASS] P1 horizontal recenter preserves Y=0 & round-trips identically (<1e-5)\n");
}

/* Opus N-M1: 5 steady frames at (0,0,0), then 1-frame snap to (0.35,-0.40,-0.55) with
 * unstabilized runtime_lin_vel = (-1.66,-1.59,1.23) -> must output {0,0,0} for 3 frames!
 * Also verify latest_pair_rejected suppresses angular velocity glitches with zero runtime fallback. */
static void test_nm1_15cm_snap_zeroes_3_frames(void) {
    pico_hand_pose_history_t hist;
    pico_pose_history_init(&hist);

    const uint32_t kTrackedWithVel =
        PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID |
        PICO_POSE_POSITION_TRACKED | PICO_POSE_ORIENTATION_TRACKED |
        PICO_POSE_LINEAR_VEL_VALID | PICO_POSE_ANGULAR_VEL_VALID;
    const int64_t kFrameNs = 13888889LL; /* 72 Hz */
    int64_t t = 2000000000LL;

    pico_pose_t steady;
    memset(&steady, 0, sizeof(steady));
    steady.orientation = (pico_quat_t){0.0f, 0.0f, 0.0f, 1.0f};
    steady.position = (pico_vec3_t){0.0f, 0.0f, 0.0f};
    steady.flags = kTrackedWithVel;

    for (int i = 0; i < 5; ++i) {
        pico_pose_history_push(&hist, t, &steady);
        t += kFrameNs;
    }
    assert(hist.count == 5);
    assert(hist.warmup_zero_remaining == 0);

    /* 1-frame snap to desk position (> 15 cm jump) with bogus runtime velocity spike */
    pico_pose_t snap = steady;
    snap.position = (pico_vec3_t){0.35f, -0.40f, -0.55f};
    snap.linear_velocity = (pico_vec3_t){-1.66f, -1.59f, 1.23f};
    snap.angular_velocity = (pico_vec3_t){2.40f, -1.80f, 0.90f};
    pico_pose_history_push(&hist, t, &snap);
    assert(hist.count == 1);
    assert(hist.write_idx == 1);
    assert(hist.warmup_zero_remaining == 3);

    pico_vec3_t lin = {99.0f, 99.0f, 99.0f};
    pico_vec3_t ang = {99.0f, 99.0f, 99.0f};
    /* Frame 1 of 3 after snap -> {0,0,0} */
    pico_pose_history_estimate_velocity(&hist, &lin, &ang);
    assert(vec3_approx(lin, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));
    assert(vec3_approx(ang, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));

    /* Frame 2 of 3 after snap -> still {0,0,0} */
    t += kFrameNs;
    pico_pose_history_push(&hist, t, &snap);
    assert(hist.count == 2);
    assert(hist.warmup_zero_remaining == 2);
    pico_pose_history_estimate_velocity(&hist, &lin, &ang);
    assert(vec3_approx(lin, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));
    assert(vec3_approx(ang, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));

    /* Frame 3 of 3 after snap -> count==3 but warmup_zero_remaining==1 -> STILL {0,0,0}! */
    t += kFrameNs;
    pico_pose_history_push(&hist, t, &snap);
    assert(hist.count == 3);
    assert(hist.warmup_zero_remaining == 1);
    pico_pose_history_estimate_velocity(&hist, &lin, &ang);
    assert(vec3_approx(lin, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));
    assert(vec3_approx(ang, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));

    /* Frame 4 after snap: normal smooth motion resumes cleanly */
    t += kFrameNs;
    pico_pose_t moving = snap;
    moving.position.x += 1.0f * ((float)kFrameNs * 1e-9f);
    moving.linear_velocity = (pico_vec3_t){1.0f, 0.0f, 0.0f};
    moving.angular_velocity = (pico_vec3_t){0.0f, 0.0f, 0.0f};
    pico_pose_history_push(&hist, t, &moving);
    assert(hist.warmup_zero_remaining == 0);
    pico_pose_history_estimate_velocity(&hist, &lin, &ang);
    assert(lin.x > 0.3f && lin.x < 1.5f);

    /* Case 2: latest_pair_rejected on angular speed > 60 rad/s (180 deg flip in 1 frame)
     * must output {0,0,0} and NEVER fall back to runtime_lin_vel / runtime_ang_vel. */
    t += kFrameNs;
    pico_pose_t ang_glitch = moving;
    ang_glitch.orientation = quat_from_axis_angle((pico_vec3_t){0.0f, 1.0f, 0.0f}, 3.0f);
    ang_glitch.linear_velocity = (pico_vec3_t){-3.0f, 4.0f, -2.0f};
    ang_glitch.angular_velocity = (pico_vec3_t){5.0f, -5.0f, 5.0f};
    pico_pose_history_push(&hist, t, &ang_glitch);
    pico_pose_history_estimate_velocity(&hist, &lin, &ang);
    assert(vec3_approx(lin, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));
    assert(vec3_approx(ang, (pico_vec3_t){0.0f, 0.0f, 0.0f}, 1e-6f));

    printf("  [PASS] N-M1 15cm snap zeroes velocity for 3 frames & latest_pair_rejected suppresses fallback\n");
}

/* Opus L1: Rigid-body aim lever-arm velocity v_aim = v_grip + omega_grip x (p_aim - p_grip) */
static void test_l1_aim_lever_arm_velocity(void) {
    pico_vec3_t p_grip = {0.20f, 1.10f, -0.35f};
    pico_vec3_t p_aim  = {0.22f, 1.13f, -0.43f}; /* r = (0.02, 0.03, -0.08) */
    pico_vec3_t v_grip = {0.50f, -0.25f, 1.20f};
    pico_vec3_t w_grip = {4.00f, -6.00f, 2.00f};

    /* Analytic: w x r = ( (-6)*(-0.08) - 2*(0.03), 2*(0.02) - 4*(-0.08), 4*(0.03) - (-6)*(0.02) )
     *                 = ( 0.48 - 0.06, 0.04 + 0.32, 0.12 + 0.12 )
     *                 = ( 0.42, 0.36, 0.24 )
     * v_aim = v_grip + w x r = (0.92, 0.11, 1.44) */
    pico_vec3_t v_aim = pico_lever_arm_velocity(p_grip, v_grip, w_grip, p_aim);
    assert(vec3_approx(v_aim, (pico_vec3_t){0.92f, 0.11f, 1.44f}, 1e-5f));
    printf("  [PASS] L1 rigid-body aim lever-arm velocity exact (%.3f, %.3f, %.3f)\n",
           v_aim.x, v_aim.y, v_aim.z);
}

/* XR-3: Finite diopter vergence shifts Left eye nasal-right (+ndc_x) and Right eye
 * nasal-left (-ndc_x) symmetrically without ever diverging for negative inputs. */
static void test_xr3_gaze_vergence_convergence(void) {
    pico_pose_t gaze;
    memset(&gaze, 0, sizeof(gaze));
    gaze.orientation = (pico_quat_t){0.0f, 0.0f, 0.0f, 1.0f};
    gaze.flags = PICO_POSE_ORIENTATION_VALID;
    pico_fov_t sym = {-0.829f, 0.829f, 0.750f, -0.750f}; /* tan ~ +-1.0913 */

    float lx0 = 0.0f, ly0 = 0.0f, rx0 = 0.0f, ry0 = 0.0f;
    assert(pico_project_gaze_to_eye_ndc_vergence(&gaze, &sym, -0.032f, 0.0f, &lx0, &ly0) == 1);
    assert(pico_project_gaze_to_eye_ndc_vergence(&gaze, &sym, +0.032f, 0.0f, &rx0, &ry0) == 1);
    assert(approx(lx0, 0.0f, 1e-6f) && approx(rx0, 0.0f, 1e-6f));

    /* Near target at 0.5m (D = 2.0): L shifts nasal (+X), R shifts nasal (-X) */
    float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
    assert(pico_project_gaze_to_eye_ndc_vergence(&gaze, &sym, -0.032f, 2.0f, &lx, &ly) == 1);
    assert(pico_project_gaze_to_eye_ndc_vergence(&gaze, &sym, +0.032f, 2.0f, &rx, &ry) == 1);
    assert(lx > 0.05f && lx < 0.07f);
    assert(approx(rx, -lx, 1e-5f));
    assert(approx(ly, 0.0f, 1e-6f) && approx(ry, 0.0f, 1e-6f));

    /* Negative diopters must clamp to 0 (never diverge!) */
    float lneg = 0.0f, rneg = 0.0f;
    assert(pico_project_gaze_to_eye_ndc_vergence(&gaze, &sym, -0.032f, -5.0f, &lneg, &ly) == 1);
    assert(pico_project_gaze_to_eye_ndc_vergence(&gaze, &sym, +0.032f, -5.0f, &rneg, &ry) == 1);
    assert(approx(lneg, 0.0f, 1e-6f) && approx(rneg, 0.0f, 1e-6f));
    printf("  [PASS] XR-3 diopter vergence gaze parallax exact (D=2.0 -> L=+%.4f R=%.4f)\n", lx, rx);
}

static void project_world_dir_to_uv(const pico_view_t *view, pico_vec3_t world_dir,
                                    float *out_u, float *out_v) {
    pico_vec3_t eye_ray = pico_quat_rotate(pico_quat_conj(pico_quat_normalize(view->pose.orientation)),
                                           world_dir);
    assert(eye_ray.z < -1e-4f);
    float px = eye_ray.x / (-eye_ray.z);
    float py = eye_ray.y / (-eye_ray.z);
    float tl = tanf(view->fov.angle_left);
    float tr = tanf(view->fov.angle_right);
    float tu = tanf(view->fov.angle_up);
    float td = tanf(view->fov.angle_down);
    *out_u = (px - tl) / (tr - tl);
    *out_v = (tu - py) / (tu - td);
}

static void apply_homography(const float H[9], float u, float v, float *out_u, float *out_v) {
    float x = H[0] * u + H[1] * v + H[2];
    float y = H[3] * u + H[4] * v + H[5];
    float w = H[6] * u + H[7] * v + H[8];
    assert(fabsf(w) > 1e-5f);
    *out_u = x / w;
    *out_v = y / w;
}

/* Wave 14: Exact 3x3 OpenXR rotational homography for VR-TAA */
static void test_w14_eye_reproj_homography(void) {
    const float kDeg2Rad = 3.14159265358979323846f / 180.0f;
    const uint32_t kTracked = PICO_POSE_ORIENTATION_VALID | PICO_POSE_POSITION_VALID |
                              PICO_POSE_ORIENTATION_TRACKED | PICO_POSE_POSITION_TRACKED;

    /* Asymmetric stereo left-eye FOV (wider temporal/left than nasal/right) */
    pico_fov_t asym_fov = {-0.92f, 0.78f, 0.84f, -0.88f};

    pico_view_t v_prev;
    memset(&v_prev, 0, sizeof(v_prev));
    v_prev.pose.orientation = (pico_quat_t){0.0f, 0.0f, 0.0f, 1.0f};
    v_prev.pose.position = (pico_vec3_t){-0.032f, 1.65f, 0.0f};
    v_prev.pose.flags = kTracked;
    v_prev.fov = asym_fov;

    /* Case 1: Identity view -> exact 3x3 identity (<1e-6) and full base_alpha */
    float H[9];
    float alpha = pico_compute_eye_reproj_homography(&v_prev, &v_prev, 0.34f, H);
    assert(approx(alpha, 0.34f, 1e-6f));
    const float kId[9] = {1,0,0, 0,1,0, 0,0,1};
    for (int i = 0; i < 9; ++i) {
        assert(approx(H[i], kId[i], 1e-6f));
    }

    /* Case 2: Pure +0.18 deg yaw */
    pico_view_t v_yaw = v_prev;
    v_yaw.pose.orientation = quat_from_axis_angle((pico_vec3_t){0.0f, 1.0f, 0.0f}, 0.18f * kDeg2Rad);
    alpha = pico_compute_eye_reproj_homography(&v_prev, &v_yaw, 0.34f, H);
    assert(approx(alpha, 0.34f, 1e-6f));
    {
        pico_vec3_t wdir = {0.0f, 0.0f, -1.0f};
        float u_c, v_c, u_p_gt, v_p_gt, u_p, v_p;
        project_world_dir_to_uv(&v_yaw, wdir, &u_c, &v_c);
        project_world_dir_to_uv(&v_prev, wdir, &u_p_gt, &v_p_gt);
        apply_homography(H, u_c, v_c, &u_p, &v_p);
        assert(approx(u_p, u_p_gt, 1e-5f) && approx(v_p, v_p_gt, 1e-5f));
    }

    /* Case 3: Pure -0.14 deg pitch */
    pico_view_t v_pitch = v_prev;
    v_pitch.pose.orientation = quat_from_axis_angle((pico_vec3_t){1.0f, 0.0f, 0.0f}, -0.14f * kDeg2Rad);
    alpha = pico_compute_eye_reproj_homography(&v_prev, &v_pitch, 0.34f, H);
    assert(approx(alpha, 0.34f, 1e-6f));
    {
        pico_vec3_t wdir = {0.15f, -0.20f, -1.0f};
        float u_c, v_c, u_p_gt, v_p_gt, u_p, v_p;
        project_world_dir_to_uv(&v_pitch, wdir, &u_c, &v_c);
        project_world_dir_to_uv(&v_prev, wdir, &u_p_gt, &v_p_gt);
        apply_homography(H, u_c, v_c, &u_p, &v_p);
        assert(approx(u_p, u_p_gt, 1e-5f) && approx(v_p, v_p_gt, 1e-5f));
    }

    /* Case 4: Combined 3-axis rotation with asymmetric stereo FOV across 5 world points */
    pico_view_t v_base = v_prev;
    v_base.pose.orientation = pico_quat_normalize(pico_quat_mul(
        quat_from_axis_angle((pico_vec3_t){0.0f, 1.0f, 0.0f}, 37.0f * kDeg2Rad),
        quat_from_axis_angle((pico_vec3_t){1.0f, 0.0f, 0.0f}, -12.0f * kDeg2Rad)));
    pico_quat_t dq = pico_quat_normalize(pico_quat_mul(
        quat_from_axis_angle((pico_vec3_t){0.0f, 1.0f, 0.0f}, 0.35f * kDeg2Rad),
        pico_quat_mul(
            quat_from_axis_angle((pico_vec3_t){1.0f, 0.0f, 0.0f}, -0.28f * kDeg2Rad),
            quat_from_axis_angle((pico_vec3_t){0.0f, 0.0f, 1.0f}, 0.22f * kDeg2Rad))));
    pico_view_t v_curr = v_base;
    v_curr.pose.orientation = pico_quat_normalize(pico_quat_mul(dq, v_base.pose.orientation));
    alpha = pico_compute_eye_reproj_homography(&v_base, &v_curr, 0.34f, H);
    assert(alpha > 0.30f && alpha <= 0.34f + 1e-6f);

    const pico_vec3_t local_pts[5] = {
        { 0.00f,  0.00f, -1.0f},
        {-0.45f,  0.38f, -1.0f},
        { 0.42f,  0.35f, -1.0f},
        {-0.48f, -0.40f, -1.0f},
        { 0.38f, -0.42f, -1.0f},
    };
    float max_uv_err = 0.0f;
    for (int i = 0; i < 5; ++i) {
        pico_vec3_t world_dir = pico_quat_rotate(v_base.pose.orientation, local_pts[i]);
        float u_c, v_c, u_p_gt, v_p_gt, u_p, v_p;
        project_world_dir_to_uv(&v_curr, world_dir, &u_c, &v_c);
        project_world_dir_to_uv(&v_base, world_dir, &u_p_gt, &v_p_gt);
        apply_homography(H, u_c, v_c, &u_p, &v_p);
        float err = fmaxf(fabsf(u_p - u_p_gt), fabsf(v_p - v_p_gt));
        if (err > max_uv_err) max_uv_err = err;
        assert(err < 1e-5f);
    }

    /* Case 5: 5 cm translation snap -> alpha == 0.0f */
    pico_view_t v_snap = v_base;
    v_snap.pose.position.x += 0.05f;
    float alpha_snap = pico_compute_eye_reproj_homography(&v_base, &v_snap, 0.34f, H);
    assert(approx(alpha_snap, 0.0f, 1e-6f));

    /* Case 6: > 8 deg rotation snap -> alpha == 0.0f */
    pico_view_t v_rot_snap = v_base;
    v_rot_snap.pose.orientation = pico_quat_normalize(pico_quat_mul(
        quat_from_axis_angle((pico_vec3_t){0.0f, 1.0f, 0.0f}, 9.5f * kDeg2Rad),
        v_base.pose.orientation));
    float alpha_rot_snap = pico_compute_eye_reproj_homography(&v_base, &v_rot_snap, 0.34f, H);
    assert(approx(alpha_rot_snap, 0.0f, 1e-6f));

    printf("  [PASS] W14 3x3 eye reproj homography exact (5-pt max_uv_err=%.2e, 5cm/9.5deg snaps -> alpha=0)\n",
           max_uv_err);
}

int main(void) {
    printf("Running android/tests/test_pose_math...\n");
    test_shm_abi_offsets();
    test_tracking_loss_reconnect_no_spike();
    test_wrist_flick_velocity_accuracy();
    test_recenter_floor_and_roundtrip();
    test_nm1_15cm_snap_zeroes_3_frames();
    test_l1_aim_lever_arm_velocity();
    test_xr3_gaze_vergence_convergence();
    test_w14_eye_reproj_homography();
    printf("ALL POSE MATH TESTS PASSED!\n");
    return 0;
}
