#include "pico_xr_protocol.h"
#include "pico_xr_ipc.h"
#include "pico_pose_math.h"
#include "pico_hand_skeleton.h"

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int approx(float a, float b, float eps) {
    return fabsf(a - b) <= eps;
}

static void test_pose_math_and_throwing(void) {
    pico_hand_pose_history_t hist;
    pico_pose_history_init(&hist);
    hist.runtime_vel_blend = 0.0f; /* Test pure history estimator first */

    /* 1. Constant linear velocity: +2.0 m/s along X, -1.5 m/s along Z at 72 Hz */
    const int64_t dt_ns = 13888889LL;
    for (int i = 0; i < 6; ++i) {
        pico_pose_t p;
        memset(&p, 0, sizeof(p));
        float t = (float)i * ((float)dt_ns * 1e-9f);
        p.orientation.w = 1.0f;
        p.position.x = 2.0f * t;
        p.position.y = 1.2f;
        p.position.z = -1.5f * t;
        p.flags = PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID |
                  PICO_POSE_POSITION_TRACKED | PICO_POSE_ORIENTATION_TRACKED;
        pico_pose_history_push(&hist, 1000000000LL + i * dt_ns, &p);
    }
    pico_vec3_t lv, av;
    pico_pose_history_estimate_velocity(&hist, &lv, &av);
    assert(approx(lv.x, 2.0f, 0.02f));
    assert(approx(lv.y, 0.0f, 0.02f));
    assert(approx(lv.z, -1.5f, 0.02f));
    assert(approx(av.x, 0.0f, 0.02f));

    /* 2. Inject a single-frame SLAM teleport glitch (+100 m!) and verify Opus N-M1
     *    15 cm snap reset zeroes velocity cleanly for 3 warmup frames */
    pico_pose_t glitch;
    memset(&glitch, 0, sizeof(glitch));
    glitch.orientation.w = 1.0f;
    glitch.position.x = 100.0f;
    glitch.linear_velocity.x = -5.0f;
    glitch.flags = PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID |
                   PICO_POSE_POSITION_TRACKED | PICO_POSE_ORIENTATION_TRACKED |
                   PICO_POSE_LINEAR_VEL_VALID;
    pico_pose_history_push(&hist, 1000000000LL + 6 * dt_ns, &glitch);
    assert(hist.count == 1 && hist.warmup_zero_remaining == 3);
    pico_pose_history_estimate_velocity(&hist, &lv, &av);
    assert(approx(lv.x, 0.0f, 1e-6f) && approx(lv.y, 0.0f, 1e-6f) && approx(lv.z, 0.0f, 1e-6f));
    assert(approx(av.x, 0.0f, 1e-6f) && approx(av.y, 0.0f, 1e-6f) && approx(av.z, 0.0f, 1e-6f));

    /* 3. Pure wrist flick rotation around +X axis (omega_x = +10 rad/s) with explicit grip lever arm (0, 0, -0.035):
     *    omega x r = (10, 0, 0) x (0, 0, -0.035) = (0, +0.35, 0) m/s tangential! */
    pico_pose_history_init(&hist);
    assert(approx(hist.grip_lever_offset.x, 0.0f, 1e-6f));
    assert(approx(hist.grip_lever_offset.y, 0.0f, 1e-6f));
    assert(approx(hist.grip_lever_offset.z, 0.0f, 1e-6f));
    hist.grip_lever_offset.z = -0.035f;
    hist.runtime_vel_blend = 0.0f;
    for (int i = 0; i < 5; ++i) {
        pico_pose_t p;
        memset(&p, 0, sizeof(p));
        float t = (float)i * ((float)dt_ns * 1e-9f);
        float ang = 10.0f * t;
        p.orientation.x = sinf(ang * 0.5f);
        p.orientation.w = cosf(ang * 0.5f);
        p.flags = PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID |
                  PICO_POSE_POSITION_TRACKED | PICO_POSE_ORIENTATION_TRACKED;
        pico_pose_history_push(&hist, 2000000000LL + i * dt_ns, &p);
    }
    pico_pose_history_estimate_velocity(&hist, &lv, &av);
    assert(approx(av.x, 10.0f, 0.1f));
    /* Tangential velocity magnitude should be ~0.35 m/s */
    float tang_mag = sqrtf(lv.x * lv.x + lv.y * lv.y + lv.z * lv.z);
    assert(approx(tang_mag, 0.35f, 0.03f));

    /* 4. Bogus {0,0,0} runtime velocity with LINEAR_VEL_VALID | ANGULAR_VEL_VALID set
     *    must NOT damp a 2.0 m/s finite-difference throw or 8.0 rad/s rotation! */
    pico_pose_history_init(&hist);
    /* Keep default runtime_vel_blend (0.30f) active to verify zero-velocity guard */
    for (int i = 0; i < 6; ++i) {
        pico_pose_t p;
        memset(&p, 0, sizeof(p));
        float t = (float)i * ((float)dt_ns * 1e-9f);
        float ang = 8.0f * t;
        p.position.x = 2.0f * t;
        p.position.y = 1.1f;
        p.orientation.x = sinf(ang * 0.5f);
        p.orientation.w = cosf(ang * 0.5f);
        /* Runtime sets VALID flags but reports bogus all-zero velocities */
        p.linear_velocity.x = 0.0f;
        p.linear_velocity.y = 0.0f;
        p.linear_velocity.z = 0.0f;
        p.angular_velocity.x = 0.0f;
        p.angular_velocity.y = 0.0f;
        p.angular_velocity.z = 0.0f;
        p.flags = PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID |
                  PICO_POSE_POSITION_TRACKED | PICO_POSE_ORIENTATION_TRACKED |
                  PICO_POSE_LINEAR_VEL_VALID | PICO_POSE_ANGULAR_VEL_VALID;
        pico_pose_history_push(&hist, 3000000000LL + i * dt_ns, &p);
    }
    pico_pose_history_estimate_velocity(&hist, &lv, &av);
    assert(approx(lv.x, 2.0f, 0.05f));
    assert(approx(av.x, 8.0f, 0.1f));

    printf("[PASS] test_pose_math_and_throwing (v_tang=%.3f m/s, throw_x=%.2f m/s, omega_x=%.2f rad/s)\n",
           tang_mag, lv.x, av.x);
}

static void test_eye_gaze_ndc(void) {
    pico_fov_t left_fov = { -0.90f, 0.75f, 0.82f, -0.82f };
    pico_pose_t gaze;
    memset(&gaze, 0, sizeof(gaze));
    gaze.orientation.w = 1.0f; /* Straight ahead (0, 0, -1) */
    gaze.flags = PICO_POSE_ORIENTATION_VALID;

    float nx = 0.0f, ny = 0.0f;
    assert(pico_project_gaze_to_eye_ndc(&gaze, &left_fov, &nx, &ny) == 1);
    /* Asymmetric horizontal FOV means straight ahead is slightly right of NDC center */
    float expected_nx = -(tanf(left_fov.angle_right) + tanf(left_fov.angle_left)) /
                         (tanf(left_fov.angle_right) - tanf(left_fov.angle_left));
    assert(approx(nx, expected_nx, 1e-4f));
    assert(approx(ny, 0.0f, 1e-4f));

    /* Rotate gaze 20 deg right (yaw around +Y = -20 deg) */
    float yaw = -20.0f * (3.14159265f / 180.0f);
    gaze.orientation.y = sinf(yaw * 0.5f);
    gaze.orientation.w = cosf(yaw * 0.5f);
    assert(pico_project_gaze_to_eye_ndc(&gaze, &left_fov, &nx, &ny) == 1);
    assert(nx > expected_nx + 0.2f && nx <= 1.0f);

    printf("[PASS] test_eye_gaze_ndc (straight_nx=%.4f, right20_nx=%.4f)\n", expected_nx, nx);
}

static void test_hand_skeleton(void) {
    float curls[5], splays[4];
    pico_bone_transform_t bones[PICO_SKELETON_BONE_COUNT];

    /* Open hand */
    pico_synthesize_hand_skeleton(PICO_HAND_RIGHT, 0, 0.0f, 0.0f, 0.0f, 0.0f,
                                  curls, splays, bones);
    assert(curls[0] < 0.1f && curls[1] < 0.1f && curls[2] < 0.15f);

    /* Full fist + trigger pull */
    pico_synthesize_hand_skeleton(PICO_HAND_RIGHT,
                                  PICO_BTN_A_OR_X | PICO_BTN_TRIGGER_CLICK | PICO_BTN_GRIP_CLICK,
                                  1.0f, 1.0f, 0.0f, 0.0f,
                                  curls, splays, bones);
    assert(curls[0] >= 0.85f && curls[1] >= 0.99f && curls[2] >= 0.99f && curls[4] >= 0.99f);
    /* Verify unit quaternion on index proximal bone */
    float qn = bones[7].rot[0] * bones[7].rot[0] + bones[7].rot[1] * bones[7].rot[1] +
               bones[7].rot[2] * bones[7].rot[2] + bones[7].rot[3] * bones[7].rot[3];
    assert(approx(qn, 1.0f, 1e-4f));

    printf("[PASS] test_hand_skeleton (fist curls=%.2f,%.2f,%.2f,%.2f,%.2f)\n",
           curls[0], curls[1], curls[2], curls[3], curls[4]);
}

static void test_audio_ring(void) {
    pico_audio_ring_t ring;
    memset(&ring, 0, sizeof(ring));
    ring.sample_rate = PICO_AUDIO_SAMPLE_RATE;
    ring.channels = PICO_AUDIO_CHANNELS;

    float in_buf[512 * 2];
    float out_buf[512 * 2];
    for (int iter = 0; iter < 20; ++iter) {
        for (int i = 0; i < 512; ++i) {
            in_buf[i * 2 + 0] = (float)(iter * 512 + i);
            in_buf[i * 2 + 1] = -(float)(iter * 512 + i);
        }
        uint32_t w = pico_audio_ring_write(&ring, in_buf, 512);
        assert(w == 512);
        uint32_t r = pico_audio_ring_read(&ring, out_buf, 512);
        assert(r == 512);
        assert(approx(out_buf[0], (float)(iter * 512), 1e-3f));
        assert(approx(out_buf[511 * 2 + 1], -(float)(iter * 512 + 511), 1e-3f));
    }
    assert(ring.underrun_count == 0 && ring.overrun_count == 0);
    printf("[PASS] test_audio_ring (20x512 wraparound frames, 0 underruns)\n");
}

struct client_ctx {
    const char *sock_path;
};

static void *sim_guest_thread(void *arg) {
    struct client_ctx *ctx = (struct client_ctx *)arg;
    int fd = pico_ipc_connect(ctx->sock_path, 2000);
    assert(fd >= 0);

    pico_ipc_ctrl_msg_t msg;
    int rx_fds[8];
    int nfds = 0;
    assert(pico_ipc_recv_msg(fd, &msg, rx_fds, 8, &nfds, 0) == 0);
    assert(msg.magic == PICO_XR_PROTOCOL_MAGIC && msg.type == PICO_IPC_MSG_HELLO);
    assert(nfds == 1);

    void *shm_ptr = NULL;
    assert(pico_shm_map_fd(rx_fds[0], sizeof(pico_xr_shm_t), &shm_ptr) == 0);
    close(rx_fds[0]);
    pico_xr_shm_t *shm = (pico_xr_shm_t *)shm_ptr;
    assert(shm->magic == PICO_XR_PROTOCOL_MAGIC);

    /* Send GUEST_READY */
    pico_ipc_ctrl_msg_t ready;
    memset(&ready, 0, sizeof(ready));
    ready.magic = PICO_XR_PROTOCOL_MAGIC;
    ready.type = PICO_IPC_MSG_GUEST_READY;
    assert(pico_ipc_send_msg(fd, &ready, NULL, 0) == 0);

    /* Process 10 frames */
    uint32_t last_seq = 0;
    for (int f = 0; f < 10; ++f) {
        while (pico_atomic_load_u32(&shm->host_frame_seq32) == last_seq) {
            pico_futex_wait_u32(&shm->host_frame_seq32, last_seq, 50000000LL);
        }
        uint32_t seq = pico_atomic_load_u32(&shm->host_frame_seq32);
        last_seq = seq;

        const pico_frame_state_t *fs = &shm->frame_ring[seq & PICO_RING_MASK];
        pico_submit_state_t *sub = &shm->submit_ring[seq & PICO_RING_MASK];
        sub->frame_seq = fs->frame_seq;
        sub->predicted_display_time_ns = fs->predicted_display_time_ns;
        sub->slot_idx = fs->recommended_slot;
        sub->flags = PICO_SUBMIT_VALID | PICO_SUBMIT_POSE_WITH_TEXTURE;
        sub->render_views[0] = fs->views[0];
        sub->render_views[1] = fs->views[1];
        sub->guest_submit_ns = pico_now_ns();

        pico_atomic_store_u64(&shm->guest_submit_seq64, fs->frame_seq);
        pico_atomic_store_u32(&shm->guest_submit_seq32, seq);
        pico_futex_wake_u32(&shm->guest_submit_seq32, 1);
    }

    pico_shm_unmap(shm_ptr, sizeof(pico_xr_shm_t));
    close(fd);
    return NULL;
}

static void test_ipc_loopback(void) {
    char sock_path[128];
    char shm_path[128];
    snprintf(sock_path, sizeof(sock_path), "/tmp/pico_xr_test_%d.sock", (int)getpid());
    snprintf(shm_path, sizeof(shm_path), "/tmp/pico_xr_test_%d.shm", (int)getpid());

    int listen_fd = pico_ipc_listen(sock_path);
    assert(listen_fd >= 0);

    int shm_fd = -1;
    void *shm_ptr = NULL;
    assert(pico_shm_create(shm_path, sizeof(pico_xr_shm_t), &shm_fd, &shm_ptr) == 0);
    pico_xr_shm_t *shm = (pico_xr_shm_t *)shm_ptr;
    shm->magic = PICO_XR_PROTOCOL_MAGIC;
    shm->version = PICO_XR_PROTOCOL_VERSION;
    shm->eye_width = 1296;
    shm->eye_height = 1200;
    shm->swapchain_slots = PICO_SWAPCHAIN_SLOTS;

    struct client_ctx ctx = { sock_path };
    pthread_t th;
    assert(pthread_create(&th, NULL, sim_guest_thread, &ctx) == 0);

    int conn_fd = pico_ipc_accept(listen_fd, 2000);
    assert(conn_fd >= 0);

    pico_ipc_ctrl_msg_t hello;
    memset(&hello, 0, sizeof(hello));
    hello.magic = PICO_XR_PROTOCOL_MAGIC;
    hello.type = PICO_IPC_MSG_HELLO;
    hello.num_fds = 1;
    assert(pico_ipc_send_msg(conn_fd, &hello, &shm_fd, 1) == 0);

    pico_ipc_ctrl_msg_t ready;
    int nfds = 0;
    assert(pico_ipc_recv_msg(conn_fd, &ready, NULL, 0, &nfds, 0) == 0);
    assert(ready.type == PICO_IPC_MSG_GUEST_READY);

    double total_rtt_us = 0.0;
    for (uint32_t seq = 1; seq <= 10; ++seq) {
        int64_t t0 = pico_now_ns();
        pico_frame_state_t *fs = &shm->frame_ring[seq & PICO_RING_MASK];
        fs->frame_seq = seq;
        fs->predicted_display_time_ns = 10000000000LL + (int64_t)seq * 13888889LL;
        fs->recommended_slot = seq % PICO_SWAPCHAIN_SLOTS;
        fs->views[0].pose.position.x = -0.032f + 0.001f * (float)seq;
        fs->views[1].pose.position.x = +0.032f + 0.001f * (float)seq;

        pico_atomic_store_u64(&shm->host_frame_seq64, seq);
        pico_atomic_store_u32(&shm->host_frame_seq32, seq);
        pico_futex_wake_u32(&shm->host_frame_seq32, 1);

        while (pico_atomic_load_u32(&shm->guest_submit_seq32) < seq) {
            pico_futex_wait_u32(&shm->guest_submit_seq32, seq - 1, 50000000LL);
        }
        int64_t t1 = pico_now_ns();
        total_rtt_us += (double)(t1 - t0) / 1000.0;

        const pico_submit_state_t *sub = &shm->submit_ring[seq & PICO_RING_MASK];
        assert(sub->frame_seq == seq);
        assert(sub->predicted_display_time_ns == fs->predicted_display_time_ns);
        assert(approx(sub->render_views[0].pose.position.x, fs->views[0].pose.position.x, 1e-6f));
    }

    pthread_join(th, NULL);
    close(conn_fd);
    close(listen_fd);
    close(shm_fd);
    pico_shm_unmap(shm_ptr, sizeof(pico_xr_shm_t));
    unlink(sock_path);
    printf("[PASS] test_ipc_loopback (10 frames SCM_RIGHTS + shm ring, avg RTT=%.1f us, sizeof(shm)=%zu)\n",
           total_rtt_us / 10.0, sizeof(pico_xr_shm_t));
}

static int read_late_pose_seqlock(const pico_late_pose_snapshot_t *slot,
                                  pico_late_pose_snapshot_t *out) {
    for (int retry = 0; retry < 4; ++retry) {
        uint32_t seq0 = pico_atomic_load_u32(&slot->seq);
        if ((seq0 & 1u) != 0u) continue;
        pico_late_pose_snapshot_t tmp;
        memcpy(&tmp, slot, sizeof(tmp));
        tmp.seq = seq0;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t seq1 = pico_atomic_load_u32(&slot->seq);
        if (seq0 == seq1) {
            if (tmp.valid == 0u) return 0;
            *out = tmp;
            return 1;
        }
    }
    return 0;
}

static void write_late_pose_seqlock(pico_late_pose_snapshot_t *slot,
                                    const pico_late_pose_snapshot_t *src) {
    uint32_t prev = pico_atomic_load_u32(&slot->seq);
    uint32_t odd = (prev + 1u) | 1u;
    pico_atomic_store_u32(&slot->seq, odd);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    slot->valid = src->valid;
    slot->sample_time_ns = src->sample_time_ns;
    slot->predicted_display_time_ns = src->predicted_display_time_ns;
    slot->hmd_pose = src->hmd_pose;
    slot->hand_grip[0] = src->hand_grip[0];
    slot->hand_grip[1] = src->hand_grip[1];
    slot->hand_aim[0] = src->hand_aim[0];
    slot->hand_aim[1] = src->hand_aim[1];
    slot->hand_connected[0] = src->hand_connected[0];
    slot->hand_connected[1] = src->hand_connected[1];
    pico_atomic_store_u32(&slot->seq, odd + 1u);
}

static void test_late_pose_seqlock(void) {
    pico_xr_shm_t *shm = (pico_xr_shm_t *)calloc(1, sizeof(pico_xr_shm_t));
    assert(shm != NULL);
    pico_late_pose_snapshot_t out;
    memset(&out, 0, sizeof(out));

    /* 1. Unpopulated (valid == 0) must return 0 */
    assert(read_late_pose_seqlock(&shm->late_pose, &out) == 0);

    /* 2. Publish valid snapshot -> even seq == 2, exact payload read */
    pico_late_pose_snapshot_t w;
    memset(&w, 0, sizeof(w));
    w.valid = 1u;
    w.sample_time_ns = 1234567890LL;
    w.predicted_display_time_ns = 1250000000LL;
    w.hmd_pose.orientation.w = 1.0f;
    w.hmd_pose.position = (pico_vec3_t){0.0f, 1.65f, 0.0f};
    w.hand_connected[PICO_HAND_RIGHT] = 1u;
    w.hand_grip[PICO_HAND_RIGHT].position = (pico_vec3_t){0.31f, 1.12f, -0.44f};
    w.hand_grip[PICO_HAND_RIGHT].flags = PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID;
    write_late_pose_seqlock(&shm->late_pose, &w);

    assert(read_late_pose_seqlock(&shm->late_pose, &out) == 1);
    assert(out.seq == 2u);
    assert(out.sample_time_ns == 1234567890LL);
    assert(approx(out.hand_grip[PICO_HAND_RIGHT].position.x, 0.31f, 1e-6f));

    /* 3. Odd seq (writer active) must return 0 after 4 bounded retries */
    pico_atomic_store_u32(&shm->late_pose.seq, 3u);
    assert(read_late_pose_seqlock(&shm->late_pose, &out) == 0);

    /* 4. Freshness update recovers cleanly from odd seq=3 -> odd=5 -> even=6 and advances timestamp */
    w.sample_time_ns = 1240000000LL;
    w.hand_grip[PICO_HAND_RIGHT].position.x = 0.38f;
    write_late_pose_seqlock(&shm->late_pose, &w);
    assert(read_late_pose_seqlock(&shm->late_pose, &out) == 1);
    assert((out.seq & 1u) == 0u && out.seq == 6u);
    assert(out.sample_time_ns > 1234567890LL);
    assert(approx(out.hand_grip[PICO_HAND_RIGHT].position.x, 0.38f, 1e-6f));

    free(shm);
    printf("[PASS] test_late_pose_seqlock (valid/odd-retry/freshness, offset=%zu, size=%zu)\n",
           offsetof(pico_xr_shm_t, late_pose), sizeof(pico_late_pose_snapshot_t));
}

int main(void) {
    test_pose_math_and_throwing();
    test_eye_gaze_ndc();
    test_hand_skeleton();
    test_audio_ring();
    test_late_pose_seqlock();
    test_ipc_loopback();
    printf("ALL S4 IPC PROTOCOL & MATH TESTS PASSED!\n");
    return 0;
}
