#include "pico_pose_math.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>

static float clampf_local(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

pico_quat_t pico_quat_normalize(pico_quat_t q) {
    float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (n2 < 1e-12f) {
        pico_quat_t id = {0.0f, 0.0f, 0.0f, 1.0f};
        return id;
    }
    float inv = 1.0f / sqrtf(n2);
    pico_quat_t out = {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
    return out;
}

pico_quat_t pico_quat_conj(pico_quat_t q) {
    pico_quat_t out = {-q.x, -q.y, -q.z, q.w};
    return out;
}

pico_quat_t pico_quat_mul(pico_quat_t a, pico_quat_t b) {
    pico_quat_t out;
    out.x = a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y;
    out.y = a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x;
    out.z = a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w;
    out.w = a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z;
    return out;
}

pico_vec3_t pico_vec3_cross(pico_vec3_t a, pico_vec3_t b) {
    pico_vec3_t out;
    out.x = a.y * b.z - a.z * b.y;
    out.y = a.z * b.x - a.x * b.z;
    out.z = a.x * b.y - a.y * b.x;
    return out;
}

pico_vec3_t pico_quat_rotate(pico_quat_t q, pico_vec3_t v) {
    pico_vec3_t u = {q.x, q.y, q.z};
    pico_vec3_t t = pico_vec3_cross(u, v);
    t.x *= 2.0f; t.y *= 2.0f; t.z *= 2.0f;
    pico_vec3_t uxt = pico_vec3_cross(u, t);
    pico_vec3_t out;
    out.x = v.x + q.w * t.x + uxt.x;
    out.y = v.y + q.w * t.y + uxt.y;
    out.z = v.z + q.w * t.z + uxt.z;
    return out;
}

static pico_vec3_t quat_delta_to_omega(pico_quat_t q_prev, pico_quat_t q_curr, float dt) {
    pico_vec3_t zero = {0.0f, 0.0f, 0.0f};
    if (dt <= 1e-5f) return zero;

    /* q_delta = q_curr * conj(q_prev) gives world-space rotation increment */
    pico_quat_t d = pico_quat_mul(q_curr, pico_quat_conj(q_prev));
    if (d.w < 0.0f) {
        d.x = -d.x; d.y = -d.y; d.z = -d.z; d.w = -d.w;
    }
    float sin_half = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
    if (sin_half < 1e-6f) {
        /* Small-angle linear approximation */
        float s = 2.0f / dt;
        pico_vec3_t out = {d.x * s, d.y * s, d.z * s};
        return out;
    }
    float half_angle = atan2f(sin_half, d.w);
    float scale = (2.0f * half_angle) / (dt * sin_half);
    pico_vec3_t out = {d.x * scale, d.y * scale, d.z * scale};
    return out;
}

void pico_pose_history_init(pico_hand_pose_history_t *hist) {
    if (!hist) return;
    memset(hist, 0, sizeof(*hist));
    hist->grip_lever_offset.x = 0.0f;
    hist->grip_lever_offset.y = 0.0f;
    hist->grip_lever_offset.z = 0.0f;      /* xrizer computes exact rigid-body lever arm */
    hist->velocity_window_ns = 35000000LL; /* 35 ms for crisp Gravity Gloves wrist flicks */
    hist->runtime_vel_blend = 0.30f;
}

void pico_pose_history_reset(pico_hand_pose_history_t *hist) {
    if (!hist) return;
    hist->count = 0;
    hist->write_idx = 0;
    hist->warmup_zero_remaining = 3;
}

void pico_pose_history_push(pico_hand_pose_history_t *hist,
                            int64_t timestamp_ns,
                            const pico_pose_t *raw_pose) {
    if (!hist || !raw_pose) return;

    /* Reset history whenever tracking is lost or pose is not fully valid+tracked
     * so reconnect/wake transitions never produce fake finite-difference velocity spikes. */
    const uint32_t kTrackedMask =
        PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID |
        PICO_POSE_POSITION_TRACKED | PICO_POSE_ORIENTATION_TRACKED;
    if ((raw_pose->flags & kTrackedMask) != kTrackedMask) {
        hist->count = 0;
        hist->write_idx = 0;
        hist->warmup_zero_remaining = 3;
        return;
    }

    if (hist->count > 0) {
        uint32_t prev_idx = (hist->write_idx + PICO_POSE_HISTORY_LEN - 1u) % PICO_POSE_HISTORY_LEN;
        const pico_pose_sample_t *prev = &hist->samples[prev_idx];
        float dx = raw_pose->position.x - prev->position.x;
        float dy = raw_pose->position.y - prev->position.y;
        float dz = raw_pose->position.z - prev->position.z;
        float dist_sq = dx * dx + dy * dy + dz * dz;

        /* Opus N-M1: >15 cm single-frame position snap (e.g. (0,0,0) -> desk wake) resets
         * history to ONLY the new sample and suppresses velocity for 3 warmup frames. */
        if (dist_sq > (0.15f * 0.15f)) {
            pico_pose_sample_t *s0 = &hist->samples[0];
            s0->timestamp_ns = timestamp_ns;
            s0->position = raw_pose->position;
            s0->orientation = pico_quat_normalize(raw_pose->orientation);
            s0->runtime_lin_vel = raw_pose->linear_velocity;
            s0->runtime_ang_vel = raw_pose->angular_velocity;
            s0->flags = raw_pose->flags;
            hist->count = 1;
            hist->write_idx = 1;
            hist->warmup_zero_remaining = 3;
            return;
        }

        int64_t dt_ns = timestamp_ns - prev->timestamp_ns;
        if (dt_ns <= 0) {
            /* Duplicate or out-of-order timestamp: overwrite latest */
            hist->samples[prev_idx].position = raw_pose->position;
            hist->samples[prev_idx].orientation = pico_quat_normalize(raw_pose->orientation);
            hist->samples[prev_idx].runtime_lin_vel = raw_pose->linear_velocity;
            hist->samples[prev_idx].runtime_ang_vel = raw_pose->angular_velocity;
            hist->samples[prev_idx].flags = raw_pose->flags;
            return;
        }
        if (dt_ns > 80000000LL) {
            /* Gap > 80 ms (reconnect, sleep/wake, or stall): reset so new trajectory starts clean */
            pico_pose_sample_t *s0 = &hist->samples[0];
            s0->timestamp_ns = timestamp_ns;
            s0->position = raw_pose->position;
            s0->orientation = pico_quat_normalize(raw_pose->orientation);
            s0->runtime_lin_vel = raw_pose->linear_velocity;
            s0->runtime_ang_vel = raw_pose->angular_velocity;
            s0->flags = raw_pose->flags;
            hist->count = 1;
            hist->write_idx = 1;
            hist->warmup_zero_remaining = 3;
            return;
        }
        if (hist->warmup_zero_remaining > 0) {
            hist->warmup_zero_remaining--;
        }
    }

    pico_pose_sample_t *s = &hist->samples[hist->write_idx];
    s->timestamp_ns = timestamp_ns;
    s->position = raw_pose->position;
    s->orientation = pico_quat_normalize(raw_pose->orientation);
    s->runtime_lin_vel = raw_pose->linear_velocity;
    s->runtime_ang_vel = raw_pose->angular_velocity;
    s->flags = raw_pose->flags;

    hist->write_idx = (hist->write_idx + 1u) % PICO_POSE_HISTORY_LEN;
    if (hist->count < PICO_POSE_HISTORY_LEN) {
        hist->count++;
    }
}

void pico_pose_history_estimate_velocity(const pico_hand_pose_history_t *hist,
                                         pico_vec3_t *out_lin_vel,
                                         pico_vec3_t *out_ang_vel) {
    pico_vec3_t zero = {0.0f, 0.0f, 0.0f};
    if (!hist || hist->count == 0) {
        if (out_lin_vel) *out_lin_vel = zero;
        if (out_ang_vel) *out_ang_vel = zero;
        return;
    }

    const float max_sane_lin_speed = 25.0f;  /* 25 m/s ceiling rejects SLAM teleport glitches */
    const float max_sane_ang_speed = 60.0f;  /* 60 rad/s ceiling */

    uint32_t latest_idx = (hist->write_idx + PICO_POSE_HISTORY_LEN - 1u) % PICO_POSE_HISTORY_LEN;
    const pico_pose_sample_t *latest = &hist->samples[latest_idx];

    /* Require >= 3 consecutive valid tracked samples AND warmup_zero_remaining == 0 before
     * emitting non-zero velocity; do NOT pass through PICO runtime's unstabilized first-frame
     * XrSpaceVelocity (Opus M2 + N-M1: eliminates boot/wake & 15 cm snap spikes). */
    if (hist->count < 3 || hist->warmup_zero_remaining > 0) {
        if (out_lin_vel) *out_lin_vel = zero;
        if (out_ang_vel) *out_ang_vel = zero;
        return;
    }

    /* Recency-weighted finite difference over the smoothing window with spike rejection */
    float sum_w_lin = 0.0f;
    float sum_w_ang = 0.0f;
    pico_vec3_t acc_lin = {0.0f, 0.0f, 0.0f};
    pico_vec3_t acc_ang = {0.0f, 0.0f, 0.0f};
    bool latest_pair_rejected = false;

    const float tau_sec = 0.018f;            /* 18 ms exponential recency decay constant */

    uint32_t max_pairs = hist->count - 1u;
    for (uint32_t k = 0; k < max_pairs; ++k) {
        uint32_t idx_b = (hist->write_idx + PICO_POSE_HISTORY_LEN - 1u - k) % PICO_POSE_HISTORY_LEN;
        uint32_t idx_a = (hist->write_idx + PICO_POSE_HISTORY_LEN - 2u - k) % PICO_POSE_HISTORY_LEN;
        const pico_pose_sample_t *sb = &hist->samples[idx_b];
        const pico_pose_sample_t *sa = &hist->samples[idx_a];

        int64_t age_ns = latest->timestamp_ns - sb->timestamp_ns;
        if (age_ns > hist->velocity_window_ns) break;

        int64_t dt_ns = sb->timestamp_ns - sa->timestamp_ns;
        if (dt_ns < 2000000LL || dt_ns > 80000000LL) continue; /* [2ms, 80ms] */
        float dt = (float)dt_ns * 1e-9f;
        float age_sec = (float)age_ns * 1e-9f;
        float weight = expf(-age_sec / tau_sec);

        if ((sa->flags & PICO_POSE_POSITION_VALID) && (sb->flags & PICO_POSE_POSITION_VALID)) {
            pico_vec3_t v;
            v.x = (sb->position.x - sa->position.x) / dt;
            v.y = (sb->position.y - sa->position.y) / dt;
            v.z = (sb->position.z - sa->position.z) / dt;
            float speed = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
            if (speed <= max_sane_lin_speed) {
                acc_lin.x += v.x * weight;
                acc_lin.y += v.y * weight;
                acc_lin.z += v.z * weight;
                sum_w_lin += weight;
            } else if (k == 0) {
                latest_pair_rejected = true;
            }
        }

        if ((sa->flags & PICO_POSE_ORIENTATION_VALID) && (sb->flags & PICO_POSE_ORIENTATION_VALID)) {
            pico_vec3_t w = quat_delta_to_omega(sa->orientation, sb->orientation, dt);
            float wmag = sqrtf(w.x * w.x + w.y * w.y + w.z * w.z);
            if (wmag <= max_sane_ang_speed) {
                acc_ang.x += w.x * weight;
                acc_ang.y += w.y * weight;
                acc_ang.z += w.z * weight;
                sum_w_ang += weight;
            } else if (k == 0) {
                latest_pair_rejected = true;
            }
        }
    }

    /* Opus N-M1: If the newest sample pair violated the physical velocity ceiling, emit
     * {0,0,0} and NEVER fall back to or blend in runtime_lin_vel / runtime_ang_vel. */
    if (latest_pair_rejected) {
        if (out_lin_vel) *out_lin_vel = zero;
        if (out_ang_vel) *out_ang_vel = zero;
        return;
    }

    pico_vec3_t est_lin = zero;
    pico_vec3_t est_ang = zero;

    if (sum_w_lin > 1e-6f) {
        est_lin.x = acc_lin.x / sum_w_lin;
        est_lin.y = acc_lin.y / sum_w_lin;
        est_lin.z = acc_lin.z / sum_w_lin;
    } else if (latest->flags & PICO_POSE_LINEAR_VEL_VALID) {
        est_lin = latest->runtime_lin_vel;
    }

    if (sum_w_ang > 1e-6f) {
        est_ang.x = acc_ang.x / sum_w_ang;
        est_ang.y = acc_ang.y / sum_w_ang;
        est_ang.z = acc_ang.z / sum_w_ang;
    } else if (latest->flags & PICO_POSE_ANGULAR_VEL_VALID) {
        est_ang = latest->runtime_ang_vel;
    }

    /* Blend with runtime IMU velocity if valid (IMU captures high-frequency wrist snap),
     * guarded against bogus {0,0,0} runtime velocity with VALID flag set. */
    float b = clampf_local(hist->runtime_vel_blend, 0.0f, 1.0f);
    if ((latest->flags & PICO_POSE_LINEAR_VEL_VALID) && sum_w_lin > 1e-6f) {
        float rt_lin_sq = latest->runtime_lin_vel.x * latest->runtime_lin_vel.x +
                          latest->runtime_lin_vel.y * latest->runtime_lin_vel.y +
                          latest->runtime_lin_vel.z * latest->runtime_lin_vel.z;
        float est_lin_sq = est_lin.x * est_lin.x +
                           est_lin.y * est_lin.y +
                           est_lin.z * est_lin.z;
        if (rt_lin_sq > 1e-6f || est_lin_sq < 1e-4f) {
            est_lin.x = (1.0f - b) * est_lin.x + b * latest->runtime_lin_vel.x;
            est_lin.y = (1.0f - b) * est_lin.y + b * latest->runtime_lin_vel.y;
            est_lin.z = (1.0f - b) * est_lin.z + b * latest->runtime_lin_vel.z;
        }
    }
    if ((latest->flags & PICO_POSE_ANGULAR_VEL_VALID) && sum_w_ang > 1e-6f) {
        float rt_ang_sq = latest->runtime_ang_vel.x * latest->runtime_ang_vel.x +
                          latest->runtime_ang_vel.y * latest->runtime_ang_vel.y +
                          latest->runtime_ang_vel.z * latest->runtime_ang_vel.z;
        float est_ang_sq = est_ang.x * est_ang.x +
                           est_ang.y * est_ang.y +
                           est_ang.z * est_ang.z;
        if (rt_ang_sq > 1e-6f || est_ang_sq < 1e-3f) {
            est_ang.x = (1.0f - b) * est_ang.x + b * latest->runtime_ang_vel.x;
            est_ang.y = (1.0f - b) * est_ang.y + b * latest->runtime_ang_vel.y;
            est_ang.z = (1.0f - b) * est_ang.z + b * latest->runtime_ang_vel.z;
        }
    }

    /* Optional grip-to-CoM lever-arm compensation (zeroed by default; xrizer handles rigid-body arm) */
    if ((latest->flags & PICO_POSE_ORIENTATION_VALID) &&
        (hist->grip_lever_offset.x != 0.0f ||
         hist->grip_lever_offset.y != 0.0f ||
         hist->grip_lever_offset.z != 0.0f)) {
        pico_vec3_t r_world = pico_quat_rotate(latest->orientation, hist->grip_lever_offset);
        pico_vec3_t tangential = pico_vec3_cross(est_ang, r_world);
        est_lin.x += tangential.x;
        est_lin.y += tangential.y;
        est_lin.z += tangential.z;
    }

    if (out_lin_vel) *out_lin_vel = est_lin;
    if (out_ang_vel) *out_ang_vel = est_ang;
}

pico_vec3_t pico_lever_arm_velocity(pico_vec3_t origin_pos,
                                    pico_vec3_t origin_lin_vel,
                                    pico_vec3_t origin_ang_vel,
                                    pico_vec3_t target_pos) {
    pico_vec3_t r = {
        target_pos.x - origin_pos.x,
        target_pos.y - origin_pos.y,
        target_pos.z - origin_pos.z
    };
    pico_vec3_t tang = pico_vec3_cross(origin_ang_vel, r);
    pico_vec3_t out = {
        origin_lin_vel.x + tang.x,
        origin_lin_vel.y + tang.y,
        origin_lin_vel.z + tang.z
    };
    return out;
}

pico_pose_t pico_pose_predict(const pico_pose_t *base, float dt_sec) {
    pico_pose_t out;
    if (!base) {
        memset(&out, 0, sizeof(out));
        out.orientation.w = 1.0f;
        return out;
    }
    out = *base;
    dt_sec = clampf_local(dt_sec, -0.10f, 0.10f);
    if (fabsf(dt_sec) < 1e-6f) return out;

    if ((base->flags & PICO_POSE_POSITION_VALID) && (base->flags & PICO_POSE_LINEAR_VEL_VALID)) {
        out.position.x += base->linear_velocity.x * dt_sec;
        out.position.y += base->linear_velocity.y * dt_sec;
        out.position.z += base->linear_velocity.z * dt_sec;
    }
    if ((base->flags & PICO_POSE_ORIENTATION_VALID) && (base->flags & PICO_POSE_ANGULAR_VEL_VALID)) {
        pico_vec3_t w = base->angular_velocity;
        float wmag = sqrtf(w.x * w.x + w.y * w.y + w.z * w.z);
        if (wmag > 1e-5f) {
            float half_theta = 0.5f * wmag * dt_sec;
            float s = sinf(half_theta) / wmag;
            pico_quat_t dq = {w.x * s, w.y * s, w.z * s, cosf(half_theta)};
            out.orientation = pico_quat_normalize(pico_quat_mul(dq, base->orientation));
        }
    }
    return out;
}

int pico_project_gaze_to_eye_ndc_vergence(const pico_pose_t *gaze_view_space,
                                          const pico_fov_t *eye_fov,
                                          float eye_offset_x_m,
                                          float vergence_diopters,
                                          float *out_ndc_x,
                                          float *out_ndc_y) {
    if (!gaze_view_space || !eye_fov || !out_ndc_x || !out_ndc_y) return 0;
    if (!(gaze_view_space->flags & PICO_POSE_ORIENTATION_VALID)) {
        *out_ndc_x = 0.0f;
        *out_ndc_y = 0.0f;
        return 0;
    }

    /* OpenXR gaze pose orientation points along local -Z */
    pico_vec3_t fwd = {0.0f, 0.0f, -1.0f};
    pico_vec3_t dir = pico_quat_rotate(pico_quat_normalize(gaze_view_space->orientation), fwd);
    if (dir.z >= -1e-4f) {
        /* Gaze pointing backwards / invalid */
        *out_ndc_x = 0.0f;
        *out_ndc_y = 0.0f;
        return 0;
    }

    float d_clamp = clampf_local(vergence_diopters, 0.0f, 3.33f);
    float rel_x = dir.x - eye_offset_x_m * d_clamp;
    float px = rel_x / (-dir.z);
    float py = dir.y / (-dir.z);

    float tan_l = tanf(eye_fov->angle_left);
    float tan_r = tanf(eye_fov->angle_right);
    float tan_u = tanf(eye_fov->angle_up);
    float tan_d = tanf(eye_fov->angle_down);

    float dx = tan_r - tan_l;
    float dy = tan_u - tan_d;
    if (fabsf(dx) < 1e-5f || fabsf(dy) < 1e-5f) {
        *out_ndc_x = 0.0f;
        *out_ndc_y = 0.0f;
        return 0;
    }

    float ndc_x = (2.0f * px - (tan_r + tan_l)) / dx;
    float ndc_y = (2.0f * py - (tan_u + tan_d)) / dy;

    *out_ndc_x = clampf_local(ndc_x, -1.0f, 1.0f);
    *out_ndc_y = clampf_local(ndc_y, -1.0f, 1.0f);
    return 1;
}

int pico_project_gaze_to_eye_ndc(const pico_pose_t *gaze_view_space,
                                 const pico_fov_t *eye_fov,
                                 float *out_ndc_x,
                                 float *out_ndc_y) {
    return pico_project_gaze_to_eye_ndc_vergence(gaze_view_space, eye_fov, 0.0f, 0.0f,
                                                 out_ndc_x, out_ndc_y);
}

float pico_wrap_angle_pi(float rad) {
    const float kPi = 3.14159265358979323846f;
    const float kTwoPi = 6.28318530717958647692f;
    while (rad > kPi) rad -= kTwoPi;
    while (rad < -kPi) rad += kTwoPi;
    return rad;
}

float pico_quat_horizontal_yaw(pico_quat_t q) {
    pico_quat_t qn = pico_quat_normalize(q);
    pico_vec3_t fwd_local = {0.0f, 0.0f, -1.0f};
    pico_vec3_t fwd = pico_quat_rotate(qn, fwd_local);
    float horiz = sqrtf(fwd.x * fwd.x + fwd.z * fwd.z);
    if (horiz >= 0.05f) {
        /* Angle around +Y rotating (0,0,-1) to horizontal projection of fwd */
        return atan2f(-fwd.x, -fwd.z);
    }
    /* Near vertical pitch fallback: extract yaw from local +X right vector */
    pico_vec3_t right_local = {1.0f, 0.0f, 0.0f};
    pico_vec3_t right = pico_quat_rotate(qn, right_local);
    return atan2f(-right.z, right.x);
}

pico_recenter_xform_t pico_recenter_from_pose(pico_vec3_t pos, pico_quat_t ori) {
    pico_recenter_xform_t xf;
    xf.yaw_rad = pico_wrap_angle_pi(-pico_quat_horizontal_yaw(ori));
    xf.origin_x = pos.x;
    xf.origin_z = pos.z;
    return xf;
}

static pico_vec3_t rotate_vec_y(pico_vec3_t v, float c, float s) {
    pico_vec3_t out;
    out.x = v.x * c + v.z * s;
    out.y = v.y;
    out.z = -v.x * s + v.z * c;
    return out;
}

pico_pose_t pico_recenter_apply_pose(const pico_recenter_xform_t *xf,
                                     const pico_pose_t *raw_pose) {
    pico_pose_t out;
    if (!raw_pose) {
        memset(&out, 0, sizeof(out));
        out.orientation.w = 1.0f;
        return out;
    }
    if (!xf) return *raw_pose;

    out = *raw_pose;
    const float c = cosf(xf->yaw_rad);
    const float s = sinf(xf->yaw_rad);
    const float half = 0.5f * xf->yaw_rad;
    const pico_quat_t qy = {0.0f, sinf(half), 0.0f, cosf(half)};

    pico_vec3_t rel = {
        raw_pose->position.x - xf->origin_x,
        raw_pose->position.y,
        raw_pose->position.z - xf->origin_z
    };
    out.position = rotate_vec_y(rel, c, s);
    out.orientation = pico_quat_normalize(pico_quat_mul(qy, pico_quat_normalize(raw_pose->orientation)));
    out.linear_velocity = rotate_vec_y(raw_pose->linear_velocity, c, s);
    out.angular_velocity = rotate_vec_y(raw_pose->angular_velocity, c, s);
    return out;
}

pico_pose_t pico_recenter_unapply_pose(const pico_recenter_xform_t *xf,
                                       const pico_pose_t *recentered_pose) {
    pico_pose_t out;
    if (!recentered_pose) {
        memset(&out, 0, sizeof(out));
        out.orientation.w = 1.0f;
        return out;
    }
    if (!xf) return *recentered_pose;

    out = *recentered_pose;
    const float c = cosf(xf->yaw_rad);
    const float s = -sinf(xf->yaw_rad); /* R_y(-yaw) */
    const float half = -0.5f * xf->yaw_rad;
    const pico_quat_t qy_inv = {0.0f, sinf(half), 0.0f, cosf(half)};

    pico_vec3_t unrot = rotate_vec_y(recentered_pose->position, c, s);
    out.position.x = unrot.x + xf->origin_x;
    out.position.y = unrot.y;
    out.position.z = unrot.z + xf->origin_z;
    out.orientation = pico_quat_normalize(
        pico_quat_mul(qy_inv, pico_quat_normalize(recentered_pose->orientation)));
    out.linear_velocity = rotate_vec_y(recentered_pose->linear_velocity, c, s);
    out.angular_velocity = rotate_vec_y(recentered_pose->angular_velocity, c, s);
    return out;
}

static void quat_to_rot3x3_d(double x, double y, double z, double w, double R[3][3]) {
    double n2 = x * x + y * y + z * z + w * w;
    if (n2 < 1e-24) {
        x = 0.0; y = 0.0; z = 0.0; w = 1.0;
    } else {
        double inv = 1.0 / sqrt(n2);
        x *= inv; y *= inv; z *= inv; w *= inv;
    }
    double xx = x * x, yy = y * y, zz = z * z;
    double xy = x * y, xz = x * z, yz = y * z;
    double wx = w * x, wy = w * y, wz = w * z;

    R[0][0] = 1.0 - 2.0 * (yy + zz);
    R[0][1] = 2.0 * (xy - wz);
    R[0][2] = 2.0 * (xz + wy);

    R[1][0] = 2.0 * (xy + wz);
    R[1][1] = 1.0 - 2.0 * (xx + zz);
    R[1][2] = 2.0 * (yz - wx);

    R[2][0] = 2.0 * (xz - wy);
    R[2][1] = 2.0 * (yz + wx);
    R[2][2] = 1.0 - 2.0 * (xx + yy);
}

static double clampd_local(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

float pico_compute_eye_reproj_homography(const pico_view_t *prev_view,
                                         const pico_view_t *curr_view,
                                         float base_alpha,
                                         float out_h[9]) {
    if (out_h) {
        out_h[0] = 1.0f; out_h[1] = 0.0f; out_h[2] = 0.0f;
        out_h[3] = 0.0f; out_h[4] = 1.0f; out_h[5] = 0.0f;
        out_h[6] = 0.0f; out_h[7] = 0.0f; out_h[8] = 1.0f;
    }
    if (!prev_view || !curr_view || !out_h) return 0.0f;
    if (!isfinite(base_alpha) || base_alpha <= 0.0f) return 0.0f;

    const uint32_t kOriValid = PICO_POSE_ORIENTATION_VALID;
    if ((prev_view->pose.flags & kOriValid) != kOriValid ||
        (curr_view->pose.flags & kOriValid) != kOriValid) {
        return 0.0f;
    }

    const double al_p = prev_view->fov.angle_left;
    const double ar_p = prev_view->fov.angle_right;
    const double au_p = prev_view->fov.angle_up;
    const double ad_p = prev_view->fov.angle_down;
    const double al_c = curr_view->fov.angle_left;
    const double ar_c = curr_view->fov.angle_right;
    const double au_c = curr_view->fov.angle_up;
    const double ad_c = curr_view->fov.angle_down;

    if (!isfinite(al_p) || !isfinite(ar_p) || !isfinite(au_p) || !isfinite(ad_p) ||
        !isfinite(al_c) || !isfinite(ar_c) || !isfinite(au_c) || !isfinite(ad_c)) {
        return 0.0f;
    }
    const double kMaxAngle = 1.55; /* < 88.8 deg prevents tan() blow-up */
    if (fabs(al_p) >= kMaxAngle || fabs(ar_p) >= kMaxAngle ||
        fabs(au_p) >= kMaxAngle || fabs(ad_p) >= kMaxAngle ||
        fabs(al_c) >= kMaxAngle || fabs(ar_c) >= kMaxAngle ||
        fabs(au_c) >= kMaxAngle || fabs(ad_c) >= kMaxAngle) {
        return 0.0f;
    }

    const double tan_lp = tan(al_p), tan_rp = tan(ar_p), tan_up = tan(au_p), tan_dp = tan(ad_p);
    const double tan_lc = tan(al_c), tan_rc = tan(ar_c), tan_uc = tan(au_c), tan_dc = tan(ad_c);
    const double dx_p = tan_rp - tan_lp;
    const double dy_p = tan_up - tan_dp;
    const double dx_c = tan_rc - tan_lc;
    const double dy_c = tan_uc - tan_dc;
    if (dx_p < 1e-5 || dy_p < 1e-5 || dx_c < 1e-5 || dy_c < 1e-5) {
        return 0.0f;
    }

    double pqx = prev_view->pose.orientation.x;
    double pqy = prev_view->pose.orientation.y;
    double pqz = prev_view->pose.orientation.z;
    double pqw = prev_view->pose.orientation.w;
    double cqx = curr_view->pose.orientation.x;
    double cqy = curr_view->pose.orientation.y;
    double cqz = curr_view->pose.orientation.z;
    double cqw = curr_view->pose.orientation.w;
    double pn2 = pqx * pqx + pqy * pqy + pqz * pqz + pqw * pqw;
    double cn2 = cqx * cqx + cqy * cqy + cqz * cqz + cqw * cqw;
    if (!isfinite(pn2) || !isfinite(cn2) || pn2 < 1e-12 || cn2 < 1e-12) {
        return 0.0f;
    }
    double pinv = 1.0 / sqrt(pn2);
    double cinv = 1.0 / sqrt(cn2);
    pqx *= pinv; pqy *= pinv; pqz *= pinv; pqw *= pinv;
    cqx *= cinv; cqy *= cinv; cqz *= cinv; cqw *= cinv;

    double abs_dot = fabs(pqx * cqx + pqy * cqy + pqz * cqz + pqw * cqw);
    abs_dot = clampd_local(abs_dot, 0.0, 1.0);
    const double kRad2Deg = 57.2957795130823208768;
    double dtheta_deg = 2.0 * acos(abs_dot) * kRad2Deg;

    double dp_m = 0.0;
    if ((prev_view->pose.flags & PICO_POSE_POSITION_VALID) &&
        (curr_view->pose.flags & PICO_POSE_POSITION_VALID)) {
        double dpx = (double)curr_view->pose.position.x - (double)prev_view->pose.position.x;
        double dpy = (double)curr_view->pose.position.y - (double)prev_view->pose.position.y;
        double dpz = (double)curr_view->pose.position.z - (double)prev_view->pose.position.z;
        double dp2 = dpx * dpx + dpy * dpy + dpz * dpz;
        if (!isfinite(dp2)) return 0.0f;
        dp_m = sqrt(dp2);
    }

    if (dtheta_deg > 8.0 || dp_m > 0.025) {
        return 0.0f;
    }

    double R_prev[3][3], R_curr[3][3], M[3][3];
    quat_to_rot3x3_d(pqx, pqy, pqz, pqw, R_prev);
    quat_to_rot3x3_d(cqx, cqy, cqz, cqw, R_curr);

    /* M = R_prev^T * R_curr */
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            M[i][j] = R_prev[0][i] * R_curr[0][j] +
                      R_prev[1][i] * R_curr[1][j] +
                      R_prev[2][i] * R_curr[2][j];
        }
    }

    /* K_curr maps [u, v, 1]^T -> [tan_lc + u*dx_c, tan_uc - v*dy_c, -1]^T */
    double K_curr[3][3] = {
        { dx_c,   0.0,   tan_lc },
        {  0.0, -dy_c,   tan_uc },
        {  0.0,   0.0,    -1.0  }
    };

    /* K_prev_inv maps [Xp, Yp, Zp]^T -> [u_prev*w, v_prev*w, w]^T with w = -Zp */
    double K_prev_inv[3][3] = {
        { 1.0 / dx_p,        0.0,    tan_lp / dx_p },
        {        0.0, -1.0 / dy_p,  -tan_up / dy_p },
        {        0.0,        0.0,            -1.0  }
    };

    double MK[3][3];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            MK[i][j] = M[i][0] * K_curr[0][j] +
                       M[i][1] * K_curr[1][j] +
                       M[i][2] * K_curr[2][j];
        }
    }

    double H[3][3];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            H[i][j] = K_prev_inv[i][0] * MK[0][j] +
                      K_prev_inv[i][1] * MK[1][j] +
                      K_prev_inv[i][2] * MK[2][j];
            if (!isfinite(H[i][j])) return 0.0f;
        }
    }

    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            out_h[i * 3 + j] = (float)H[i][j];
        }
    }

    double rot_att = (dtheta_deg <= 0.8) ? 1.0 : clampd_local(1.0 - (dtheta_deg - 0.8) / (8.0 - 0.8), 0.0, 1.0);
    double pos_att = (dp_m <= 0.002) ? 1.0 : clampd_local(1.0 - (dp_m - 0.002) / (0.025 - 0.002), 0.0, 1.0);
    double eff = clampd_local((double)base_alpha, 0.0, 0.75) * rot_att * pos_att;
    return (float)eff;
}
