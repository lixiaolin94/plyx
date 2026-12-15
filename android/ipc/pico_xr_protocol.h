#ifndef PICO_XR_PROTOCOL_H
#define PICO_XR_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * PLyx Stage S4 Cross-Process OpenXR IPC Protocol
 *
 * Transport:
 *   1. AF_UNIX SOCK_SEQPACKET control socket ($PICO_XR_SOCK) for handshake
 *      and SCM_RIGHTS file descriptor passing:
 *        - Shared memory fd (pico_xr_shm_t)
 *        - 6 stereo AHardwareBuffer DMA-BUF fds (3 triple-buffered slots x 2 eyes)
 *        - Per-frame optional sync_file fence fds (VK_KHR_external_semaphore_fd)
 *   2. Shared memory (pico_xr_shm_t) with C11/atomic futex-backed sequence
 *      counters for sub-10us frame pacing, exact Submit_TextureWithPose parity,
 *      per-eye NDC gaze center (XR_EXT_eye_gaze_interaction -> IVRSystem_026
 *      slot 36), PICO controller actions + synthesized 31-bone hand skeleton,
 *      haptics, and lock-free 48 kHz float32 stereo AAudio ring buffer.
 * ============================================================================ */

#define PICO_XR_PROTOCOL_MAGIC    0x50585234u /* "PXR4" */
#define PICO_XR_PROTOCOL_VERSION  2u

#define PICO_EYE_LEFT             0
#define PICO_EYE_RIGHT            1
#define PICO_EYE_COUNT            2

#define PICO_HAND_LEFT            0
#define PICO_HAND_RIGHT           1
#define PICO_HAND_COUNT           2

#define PICO_SWAPCHAIN_SLOTS      3
#define PICO_RING_SLOTS           8  /* Power of 2 */
#define PICO_RING_MASK            (PICO_RING_SLOTS - 1)

#define PICO_SKELETON_BONE_COUNT  31 /* Standard OpenVR VRBoneTransform_t count */

/* Audio ring: 48 kHz stereo float32, 4096 frames (~85.3 ms buffer) */
#define PICO_AUDIO_SAMPLE_RATE    48000u
#define PICO_AUDIO_CHANNELS       2u
#define PICO_AUDIO_RING_FRAMES    4096u
#define PICO_AUDIO_RING_MASK      (PICO_AUDIO_RING_FRAMES - 1u)

/* Controller digital button & capacitive touch bitmasks (PICO 4 / Space Pro) */
enum pico_button_bits {
    PICO_BTN_SYSTEM          = (1u << 0),
    PICO_BTN_MENU            = (1u << 1),  /* Left menu / Right screenshot */
    PICO_BTN_A_OR_X          = (1u << 2),  /* Left X / Right A */
    PICO_BTN_B_OR_Y          = (1u << 3),  /* Left Y / Right B */
    PICO_BTN_THUMBSTICK      = (1u << 4),
    PICO_BTN_TRIGGER_CLICK   = (1u << 5),
    PICO_BTN_GRIP_CLICK      = (1u << 6),
    PICO_TOUCH_A_OR_X        = (1u << 16),
    PICO_TOUCH_B_OR_Y        = (1u << 17),
    PICO_TOUCH_THUMBSTICK    = (1u << 18),
    PICO_TOUCH_TRIGGER       = (1u << 19),
    PICO_TOUCH_THUMBREST     = (1u << 20),
};

/* Pose validity flags (mirrors OpenXR XrSpaceLocationFlags / VelocityFlags) */
enum pico_pose_flags {
    PICO_POSE_ORIENTATION_VALID    = (1u << 0),
    PICO_POSE_POSITION_VALID       = (1u << 1),
    PICO_POSE_ORIENTATION_TRACKED  = (1u << 2),
    PICO_POSE_POSITION_TRACKED     = (1u << 3),
    PICO_POSE_LINEAR_VEL_VALID     = (1u << 4),
    PICO_POSE_ANGULAR_VEL_VALID    = (1u << 5),
};

/* Host session state flags */
enum pico_host_flags {
    PICO_HOST_SESSION_RUNNING      = (1u << 0),
    PICO_HOST_SESSION_FOCUSED      = (1u << 1),
    PICO_HOST_EYE_GAZE_SUPPORTED   = (1u << 2),
    PICO_HOST_REFRESH_72HZ_ACTIVE  = (1u << 3),
    PICO_HOST_SHUTDOWN_REQUESTED   = (1u << 4),
};

/* Guest state flags (written atomically by guest into pico_xr_shm_t.guest_flags) */
enum pico_guest_flags {
    PICO_GUEST_FLAG_LOADING        = (1u << 0),
};

/* Guest submit flags */
enum pico_submit_flags {
    PICO_SUBMIT_VALID              = (1u << 0),
    PICO_SUBMIT_HAS_SYNC_FD        = (1u << 1),
    PICO_SUBMIT_SRGB               = (1u << 2),
    PICO_SUBMIT_POSE_WITH_TEXTURE  = (1u << 3), /* Submit_TextureWithPose parity */
    PICO_SUBMIT_FLIP_Y             = (1u << 4),
};

typedef struct pico_vec3 {
    float x, y, z;
} pico_vec3_t;

typedef struct pico_quat {
    float x, y, z, w;
} pico_quat_t;

typedef struct pico_pose {
    pico_quat_t orientation;
    pico_vec3_t position;
    uint32_t    flags;
    pico_vec3_t linear_velocity;
    float       _pad0;
    pico_vec3_t angular_velocity;
    float       _pad1;
} pico_pose_t;

typedef struct pico_fov {
    float angle_left;   /* radians, negative left */
    float angle_right;  /* radians, positive right */
    float angle_up;     /* radians, positive up */
    float angle_down;   /* radians, negative down */
} pico_fov_t;

typedef struct pico_view {
    pico_pose_t pose;
    pico_fov_t  fov;
} pico_view_t;

/* Eye gaze from XR_EXT_eye_gaze_interaction, pre-projected to per-eye NDC */
typedef struct pico_eye_gaze {
    uint32_t    valid;
    uint32_t    tracked;
    float       confidence;
    float       _pad0;
    pico_pose_t gaze_pose_view_space; /* Ray origin + orientation in VIEW space */
    /* Per-eye normalized device coordinates [-1, 1] (+X right, +Y up),
     * ready for IVRSystem_026::GetEyeTrackedFoveationCenterForProjection */
    float       ndc_x[PICO_EYE_COUNT];
    float       ndc_y[PICO_EYE_COUNT];
    int64_t     sample_time_ns;
} pico_eye_gaze_t;

/* Single OpenVR bone transform (position + quaternion, matches VRBoneTransform_t) */
typedef struct pico_bone_transform {
    float pos[4];  /* x, y, z, 1.0 */
    float rot[4];  /* w, x, y, z (OpenVR HmdQuaternionf_t layout) */
} pico_bone_transform_t;

/* Complete per-hand controller state + filtered velocity + synthesized skeleton */
typedef struct pico_hand_state {
    uint32_t    connected;
    uint32_t    buttons;          /* enum pico_button_bits */
    float       trigger;          /* [0, 1] */
    float       grip;             /* [0, 1] */
    float       thumbstick_x;     /* [-1, 1] */
    float       thumbstick_y;     /* [-1, 1] */
    pico_pose_t grip_pose;        /* Filtered velocity from pose history queue */
    pico_pose_t aim_pose;
    /* Synthesized OpenVR skeletal summary */
    float       finger_curl[5];   /* thumb, index, middle, ring, pinky [0, 1] */
    float       finger_splay[4];  /* thumb-index .. ring-pinky [0, 1] */
    float       _pad0[3];
    pico_bone_transform_t bones[PICO_SKELETON_BONE_COUNT];
} pico_hand_state_t;

/* Shared DMA-BUF descriptor for each (slot, eye) AHardwareBuffer */
typedef struct pico_dmabuf_desc {
    uint32_t width;
    uint32_t height;
    uint32_t stride_pixels;       /* AHardwareBuffer_Desc.stride */
    uint32_t row_pitch_bytes;     /* stride_pixels * 4 for RGBA8 */
    uint32_t vk_format;           /* VK_FORMAT_R8G8B8A8_SRGB / UNORM */
    uint32_t ahb_format;          /* AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM */
    uint64_t allocation_size;     /* lseek(fd, 0, SEEK_END) or gralloc size */
    uint64_t drm_format_modifier; /* 0 = DRM_FORMAT_MOD_LINEAR */
} pico_dmabuf_desc_t;

/* Host -> Guest per-frame state slot */
typedef struct pico_frame_state {
    uint64_t         frame_seq;
    int64_t          predicted_display_time_ns;
    int64_t          predicted_display_period_ns;
    int64_t          host_wait_frame_done_ns;  /* CLOCK_MONOTONIC */
    uint32_t         host_flags;               /* enum pico_host_flags */
    uint32_t         recommended_slot;         /* frame_seq % PICO_SWAPCHAIN_SLOTS */
    uint32_t         eye_width;
    uint32_t         eye_height;
    uint32_t         refresh_rate_hz_x100;     /* e.g. 7200 */
    uint32_t         last_gpu_us;              /* Last completed Guest+Host GPU frame duration in us (0 = unavailable) */
    pico_pose_t      hmd_pose;
    pico_view_t      views[PICO_EYE_COUNT];
    pico_eye_gaze_t  gaze;
    pico_hand_state_t hands[PICO_HAND_COUNT];
} pico_frame_state_t;

/* Guest -> Host per-frame submit slot (carries exact render pose for ATW!) */
typedef struct pico_submit_state {
    uint64_t    frame_seq;
    int64_t     predicted_display_time_ns;
    int64_t     guest_render_start_ns;     /* CLOCK_MONOTONIC */
    int64_t     guest_submit_ns;           /* CLOCK_MONOTONIC */
    uint32_t    slot_idx;                  /* 0 .. PICO_SWAPCHAIN_SLOTS-1 */
    uint32_t    flags;                     /* enum pico_submit_flags */
    float       bounds_left[4];            /* uMin, vMin, uMax, vMax */
    float       bounds_right[4];           /* uMin, vMin, uMax, vMax */
    pico_view_t render_views[PICO_EYE_COUNT];
} pico_submit_state_t;

/* Guest -> Host haptic pulse request */
typedef struct pico_haptic_req {
    uint32_t seq;         /* Monotonically incremented by guest */
    uint32_t _pad0;
    float    amplitude;   /* [0, 1] */
    float    frequency_hz;/* 0 = runtime default */
    int64_t  duration_ns;
} pico_haptic_req_t;

/* Lock-free SPSC float32 stereo PCM audio ring (Guest writes, Host AAudio reads) */
typedef struct pico_audio_ring {
    uint32_t write_frame;   /* Atomic: total frames written by guest */
    uint32_t read_frame;    /* Atomic: total frames consumed by host */
    uint32_t sample_rate;
    uint32_t channels;
    uint64_t underrun_count;
    uint64_t overrun_count;
    float    samples[PICO_AUDIO_RING_FRAMES * PICO_AUDIO_CHANNELS];
} pico_audio_ring_t;

/* Lock-free seqlock latest-pose snapshot for sub-5ms late controller pose resample (Opus H2) */
typedef struct pico_late_pose_snapshot {
    uint32_t    seq;           /* Even = stable, odd = writer active (seqlock) */
    uint32_t    valid;         /* Non-zero once populated */
    int64_t     sample_time_ns;
    int64_t     predicted_display_time_ns;
    pico_pose_t hmd_pose;
    pico_pose_t hand_grip[PICO_HAND_COUNT];
    pico_pose_t hand_aim[PICO_HAND_COUNT];
    uint32_t    hand_connected[PICO_HAND_COUNT];
} pico_late_pose_snapshot_t;

/* Shared-memory top-level layout mapped by both Host and Guest */
typedef struct pico_xr_shm {
    uint32_t magic;
    uint32_t version;
    uint32_t eye_width;
    uint32_t eye_height;
    uint32_t swapchain_slots;
    uint32_t host_flags;    /* Atomic mirror of enum pico_host_flags */

    /* Futex-signaled 32-bit sequence counters (aligned to 64-byte cache lines) */
    uint32_t recenter_seq;        /* Host increments atomically on boot front-align / Home recenter */
    uint32_t guest_flags;         /* Guest writes enum pico_guest_flags atomically */
    uint32_t _pad_cl0[8];
    uint32_t host_frame_seq32;    /* Host increments & FUTEX_WAKEs after writing frame_ring */
    uint32_t _pad_cl1[15];
    uint32_t guest_submit_seq32;  /* Guest increments & FUTEX_WAKEs after writing submit_ring */
    uint32_t _pad_cl2[15];
    uint32_t host_release_seq32;  /* Host increments after blit/release of a slot */
    uint32_t _pad_cl3[15];

    uint64_t host_frame_seq64;
    uint64_t guest_submit_seq64;

    /* Per-(slot, eye) DMA-BUF layout metadata */
    pico_dmabuf_desc_t dmabufs[PICO_SWAPCHAIN_SLOTS][PICO_EYE_COUNT];

    /* Ring buffers */
    pico_frame_state_t  frame_ring[PICO_RING_SLOTS];
    pico_submit_state_t submit_ring[PICO_RING_SLOTS];

    /* Haptics & Audio */
    pico_haptic_req_t   haptics[PICO_HAND_COUNT];
    pico_audio_ring_t   audio;

    /* Cache-line-aligned seqlock latest-pose block (offset 57408, 64B aligned; Opus H2) */
    uint32_t                  _pad_late_pose[12];
    pico_late_pose_snapshot_t late_pose;
} pico_xr_shm_t;

/* AF_UNIX SOCK_SEQPACKET control messages (carried alongside SCM_RIGHTS fds) */
enum pico_ipc_msg_type {
    PICO_IPC_MSG_HELLO           = 1, /* Host -> Guest: 1 shm fd */
    PICO_IPC_MSG_DMABUF_SLOTS    = 2, /* Host -> Guest: 6 DMA-BUF fds [slot0_L, slot0_R, ...] */
    PICO_IPC_MSG_GUEST_READY     = 3, /* Guest -> Host: guest initialized & imported DMA-BUFs */
    PICO_IPC_MSG_SUBMIT_SYNC_FD  = 4, /* Guest -> Host: optional 1 or 2 sync_file fds for frame_seq */
    PICO_IPC_MSG_SHUTDOWN        = 5, /* Bidirectional clean shutdown */
};

typedef struct pico_ipc_ctrl_msg {
    uint32_t magic;
    uint32_t type;        /* enum pico_ipc_msg_type */
    uint64_t frame_seq;
    uint32_t slot_idx;
    uint32_t num_fds;
    uint32_t param0;
    uint32_t param1;
} pico_ipc_ctrl_msg_t;

#ifdef __cplusplus
static_assert(sizeof(pico_ipc_ctrl_msg_t) == 32, "pico_ipc_ctrl_msg_t must be 32 bytes");
static_assert(sizeof(pico_frame_state_t) == 2768, "pico_frame_state_t must be 2768 bytes");
static_assert(offsetof(pico_frame_state_t, last_gpu_us) == offsetof(pico_frame_state_t, refresh_rate_hz_x100) + 4,
              "last_gpu_us must occupy former _pad0 slot");
static_assert(sizeof(pico_late_pose_snapshot_t) == 352, "pico_late_pose_snapshot_t must be 352 bytes");
static_assert(offsetof(pico_xr_shm_t, recenter_seq) == 24, "recenter_seq must be at offset 24");
static_assert(offsetof(pico_xr_shm_t, guest_flags) == 28, "guest_flags must be at offset 28");
static_assert(offsetof(pico_xr_shm_t, host_frame_seq32) == 64, "host_frame_seq32 must be at offset 64");
static_assert(offsetof(pico_xr_shm_t, audio) == 24560, "audio must stay at offset 24560");
static_assert(offsetof(pico_xr_shm_t, late_pose) == 57408, "late_pose must be cache-line aligned at offset 57408");
static_assert(sizeof(pico_xr_shm_t) == 57760, "pico_xr_shm_t must be 57760 bytes");
static_assert((PICO_RING_SLOTS & (PICO_RING_SLOTS - 1)) == 0, "PICO_RING_SLOTS power of 2");
static_assert((PICO_AUDIO_RING_FRAMES & (PICO_AUDIO_RING_FRAMES - 1)) == 0, "PICO_AUDIO_RING_FRAMES power of 2");
#else
_Static_assert(sizeof(pico_ipc_ctrl_msg_t) == 32, "pico_ipc_ctrl_msg_t must be 32 bytes");
_Static_assert(sizeof(pico_frame_state_t) == 2768, "pico_frame_state_t must be 2768 bytes");
_Static_assert(offsetof(pico_frame_state_t, last_gpu_us) == offsetof(pico_frame_state_t, refresh_rate_hz_x100) + 4,
               "last_gpu_us must occupy former _pad0 slot");
_Static_assert(sizeof(pico_late_pose_snapshot_t) == 352, "pico_late_pose_snapshot_t must be 352 bytes");
_Static_assert(offsetof(pico_xr_shm_t, recenter_seq) == 24, "recenter_seq must be at offset 24");
_Static_assert(offsetof(pico_xr_shm_t, guest_flags) == 28, "guest_flags must be at offset 28");
_Static_assert(offsetof(pico_xr_shm_t, host_frame_seq32) == 64, "host_frame_seq32 must be at offset 64");
_Static_assert(offsetof(pico_xr_shm_t, audio) == 24560, "audio must stay at offset 24560");
_Static_assert(offsetof(pico_xr_shm_t, late_pose) == 57408, "late_pose must be cache-line aligned at offset 57408");
_Static_assert(sizeof(pico_xr_shm_t) == 57760, "pico_xr_shm_t must be 57760 bytes");
_Static_assert((PICO_RING_SLOTS & (PICO_RING_SLOTS - 1)) == 0, "PICO_RING_SLOTS power of 2");
_Static_assert((PICO_AUDIO_RING_FRAMES & (PICO_AUDIO_RING_FRAMES - 1)) == 0, "PICO_AUDIO_RING_FRAMES power of 2");
#endif

#ifdef __cplusplus
}
#endif

#endif /* PICO_XR_PROTOCOL_H */
