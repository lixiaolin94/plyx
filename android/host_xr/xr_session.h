#pragma once

#include "vk_compositor.h"
#include "audio_consumer.h"
#include "pico_xr_protocol.h"
#include "pico_pose_math.h"

#include <jni.h>
#include <cstdint>
#include <string>
#include <vector>

namespace pico_host {

struct EyeSwapchain {
    XrSwapchain handle = XR_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<XrSwapchainImageVulkan2KHR> images;
};

struct TestInputEntry {
    int64_t  t_start_ms = 0;
    int64_t  t_end_ms = 0;
    int      hand = 0;
    uint32_t buttons = 0;
    float    trigger = 0.0f;
    float    grip = 0.0f;
    float    stick_x = 0.0f;
    float    stick_y = 0.0f;
    float    lin_vx = 0.0f;
    float    lin_vy = 0.0f;
    float    lin_vz = 0.0f;
    float    ang_wx = 0.0f;
    float    ang_wy = 0.0f;
    float    ang_wz = 0.0f;
};

class XrSessionHost {
public:
    XrSessionHost() = default;
    ~XrSessionHost();

    bool init(JavaVM *vm, jobject activity, jclass activity_cls,
              uint32_t target_eye_w_override, uint32_t target_eye_h_override,
              uint32_t render_percent,
              const std::string &sharpen_mode,
              bool allow_eye_gaze,
              bool eye_tracking_perm_granted,
              const std::string &launch_mode,
              const std::string &files_dir,
              const std::string &metrics_json_path,
              pico_xr_shm_t *shm);
    void shutdown();

    void poll_events(bool *out_exit_requested);
    bool is_session_running() const { return session_running_; }
    bool is_session_focused() const { return session_state_ == XR_SESSION_STATE_FOCUSED; }

    /* Run one OpenXR frame cycle (xrWaitFrame -> IPC publish -> wait guest -> 1-blit -> xrEndFrame) */
    void tick_frame(pico_xr_shm_t *shm, int ipc_conn_fd, bool guest_connected,
                    const AudioConsumer *audio = nullptr);

    void set_guest_wait_timeout_ns(int64_t ns) { guest_wait_timeout_ns_ = ns; }
    void set_target_refresh_hz(float hz) { target_refresh_hz_ = (hz >= 85.0f) ? 90.0f : 72.0f; }

    VkCompositor &compositor() { return compositor_; }
    uint32_t eye_width() const { return eye_width_; }
    uint32_t eye_height() const { return eye_height_; }
    float    refresh_rate_hz() const { return active_refresh_rate_; }
    bool     eye_gaze_supported() const { return eye_gaze_supported_; }
    bool     ever_had_submit() const { return ever_had_submit_; }
    void     notify_boot_error();

private:
    bool init_actions();
    void log_active_interaction_profiles(const char *reason);
    bool create_swapchains(uint32_t override_w, uint32_t override_h);
    void load_test_input_script();
    void load_qa_visual_harness();
    void flush_qa_burst_async();
    bool refresh_boot_hud(int64_t now_ns);
    bool refresh_loading_hud(int64_t now_ns);
    bool render_boot_hud_jni(const std::string &stage_line, int progress_pct, int elapsed_sec,
                             std::vector<uint8_t> *out_rgba);
    bool render_loading_hud_jni(const std::string &title_line, const std::string &subtitle_line,
                                int elapsed_sec, std::vector<uint8_t> *out_rgba);
    void render_boot_hud_fallback(int progress_pct, std::vector<uint8_t> *out_rgba);
    void apply_recenter_locked(pico_xr_shm_t *shm, const pico_recenter_xform_t &xf,
                               const char *reason);
    void check_and_update_recenter(pico_xr_shm_t *shm, XrTime display_time,
                                   const XrSpaceLocation &hmd_loc);
    void sample_inputs(XrTime predicted_time, pico_frame_state_t *out_fs);
    void apply_haptics(pico_xr_shm_t *shm);
    void write_late_pose_seqlock(pico_xr_shm_t *shm,
                                 int64_t sample_time_ns,
                                 int64_t predicted_display_time_ns,
                                 const pico_pose_t &hmd_pose,
                                 const pico_pose_t hand_grip[PICO_HAND_COUNT],
                                 const pico_pose_t hand_aim[PICO_HAND_COUNT],
                                 const uint32_t hand_connected[PICO_HAND_COUNT]);
    void publish_late_pose_snapshot(pico_xr_shm_t *shm, XrTime predicted_display_time,
                                    const pico_frame_state_t *from_fs = nullptr);
    void dump_stall_diagnostics(int64_t duration_ms);
    void publish_frame_state(pico_xr_shm_t *shm, XrTime display_time, XrDuration display_period,
                             int64_t t_pose_ns, XrView out_views[PICO_EYE_COUNT],
                             bool *out_gaze_valid);
    void drain_pending_gpu_fences();
    void enqueue_pending_gpu_fence(int src_sync_fd, uint64_t frame_seq,
                                   int64_t guest_render_start_ns, int64_t guest_submit_ns);
    void close_pending_gpu_fences();
    void record_metrics_and_flush(double pose_to_submit_ms, double host_added_ms,
                                  double host_wake_to_end_ms, double guest_render_ms,
                                  bool guest_ok, bool gaze_valid,
                                  const pico_xr_shm_t *shm,
                                  const AudioConsumer *audio);

    XrInstance      instance_ = XR_NULL_HANDLE;
    XrSystemId      system_id_ = XR_NULL_SYSTEM_ID;
    XrSession       session_ = XR_NULL_HANDLE;
    XrSessionState  session_state_ = XR_SESSION_STATE_UNKNOWN;
    bool            session_running_ = false;

    XrSpace         app_space_ = XR_NULL_HANDLE;   /* STAGE (preferred) or LOCAL fallback */
    XrSpace         local_space_ = XR_NULL_HANDLE; /* LOCAL (for PICO OS 6 recenter delta detection) */
    XrSpace         view_space_ = XR_NULL_HANDLE;  /* VIEW */
    bool            app_space_is_stage_ = false;

    /* Actions (PICO 4 / Space Pro controllers + optional eye gaze) */
    XrActionSet     action_set_ = XR_NULL_HANDLE;
    XrPath          hand_paths_[PICO_HAND_COUNT]{};
    XrAction        grip_pose_action_ = XR_NULL_HANDLE;
    XrAction        aim_pose_action_ = XR_NULL_HANDLE;
    XrAction        trigger_val_action_ = XR_NULL_HANDLE;
    XrAction        trigger_touch_action_ = XR_NULL_HANDLE;
    XrAction        grip_val_action_ = XR_NULL_HANDLE;
    XrAction        stick_x_action_ = XR_NULL_HANDLE;
    XrAction        stick_y_action_ = XR_NULL_HANDLE;
    XrAction        stick_click_action_ = XR_NULL_HANDLE;
    XrAction        stick_touch_action_ = XR_NULL_HANDLE;
    XrAction        btn_ax_action_ = XR_NULL_HANDLE;
    XrAction        btn_ax_touch_action_ = XR_NULL_HANDLE;
    XrAction        btn_by_action_ = XR_NULL_HANDLE;
    XrAction        btn_by_touch_action_ = XR_NULL_HANDLE;
    XrAction        btn_menu_action_ = XR_NULL_HANDLE;
    XrAction        haptic_action_ = XR_NULL_HANDLE;
    XrSpace         grip_spaces_[PICO_HAND_COUNT]{};
    XrSpace         aim_spaces_[PICO_HAND_COUNT]{};

    XrAction        gaze_action_ = XR_NULL_HANDLE;
    XrSpace         gaze_space_ = XR_NULL_HANDLE;

    bool            eye_gaze_perm_granted_ = false;
    bool            eye_gaze_enabled_ = false;
    bool            eye_gaze_supported_ = false;
    bool            refresh_rate_enabled_ = false;
    bool            thread_settings_enabled_ = false;
    bool            perf_settings_enabled_ = false;
    bool            layer_settings_enabled_ = false;
    XrCompositionLayerSettingsFlagsFB layer_settings_flags_ = 0;
    float           target_refresh_hz_ = 72.0f;
    float           active_refresh_rate_ = 72.0f;

    uint32_t        render_percent_ = 84;
    std::string     sharpen_mode_ = "off";
    int             soft_aa_mode_ = 1;
    std::string     soft_aa_mode_str_ = "soft";
    uint32_t        host_upscale_percent_ = 0;
    float           taa_alpha_ = 0.32f;
    float           cas_strength_ = 0.25f;
    pico_view_t     prev_taa_view_[PICO_EYE_COUNT]{};
    uint64_t        prev_taa_seq_[PICO_EYE_COUNT]{0, 0};
    uint32_t        prev_taa_recenter_seq_[PICO_EYE_COUNT]{0, 0};
    uint32_t        prev_taa_w_[PICO_EYE_COUNT]{0, 0};
    uint32_t        prev_taa_h_[PICO_EYE_COUNT]{0, 0};
    bool            taa_hist_valid_[PICO_EYE_COUNT]{false, false};
    int             taa_ping_[PICO_EYE_COUNT]{0, 0};
    uint32_t        eye_width_ = 2176;
    uint32_t        eye_height_ = 2016;
    uint32_t        rec_eye_w_ = 2592;
    uint32_t        rec_eye_h_ = 2400;
    float           last_gaze_ndc_x_[PICO_EYE_COUNT]{0.0f, 0.0f};
    float           last_gaze_ndc_y_[PICO_EYE_COUNT]{0.0f, 0.0f};
    EyeSwapchain    swapchains_[PICO_EYE_COUNT]{};
    VkCompositor    compositor_;

    /* In-VR Chinese loading HUD quad (XrCompositionLayerQuad, 0 overhead once gameplay starts) */
    static constexpr uint32_t kHudWidth = 1024;
    static constexpr uint32_t kHudHeight = 512;
    static constexpr int64_t  kHudRefreshIntervalNs = 40000000LL;     /* 40 ms = 25 Hz breathing */
    static constexpr int64_t  kBootStageReadIntervalNs = 500000000LL; /* 500 ms disk poll */
    JavaVM         *vm_ = nullptr;
    jclass          activity_cls_ = nullptr;
    jmethodID       m_render_hud_ = nullptr;
    jmethodID       m_render_loading_hud_ = nullptr;
    std::string     files_dir_;
    EyeSwapchain    hud_swapchain_{};
    int64_t         hud_start_ns_ = 0;
    int64_t         last_hud_refresh_ns_ = 0;
    int64_t         last_boot_stage_read_ns_ = 0;
    std::string     cached_boot_stage_line_;
    std::string     last_logged_boot_stage_;
    bool            hud_uploaded_once_ = false;
    bool            hud_disabled_logged_ = false;
    bool            guest_fatal_error_ = false;
    bool            boot_quad_needs_anchor_ = true;
    XrPosef         boot_quad_pose_{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.55f, -1.75f}};
    std::vector<uint8_t> hud_rgba_buf_;

    /* P5: World-locked VR loading transition screen (eliminates frozen 3DoF menu disparity) */
    bool            ever_had_submit_ = false;
    int64_t         last_fresh_submit_ns_ = 0;
    bool            loading_transition_active_ = false;
    int64_t         loading_transition_enter_ns_ = 0;
    std::string     loading_transition_reason_;
    bool            loading_stall_diag_dumped_ = false;
    int64_t         last_loading_hud_refresh_ns_ = 0;
    bool            loading_hud_uploaded_ = false;
    bool            loading_quad_needs_anchor_ = false;
    XrPosef         loading_quad_pose_{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.55f, -1.65f}};
    XrPosef         last_raw_hmd_pose_{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.55f, 0.0f}};
    bool            last_raw_hmd_valid_ = false;

    /* P1: Floor-preserving horizontal recenter state + per-frame snapshot ring */
    struct FrameRecenterSnapshot {
        uint64_t              frame_seq = 0;
        uint32_t              recenter_seq = 0;
        pico_recenter_xform_t xform{0.0f, 0.0f, 0.0f};
    };
    pico_recenter_xform_t recenter_xf_{0.0f, 0.0f, 0.0f};
    uint32_t              recenter_seq_ = 0;
    bool                  boot_recentered_ = false;
    bool                  pending_ref_space_recenter_ = false;
    XrTime                pending_recenter_time_ = 0;
    int                   pending_recenter_wait_frames_ = 0;
    bool                  has_prev_local_in_stage_ = false;
    float                 prev_local_yaw_rad_ = 0.0f;
    float                 prev_local_x_ = 0.0f;
    float                 prev_local_z_ = 0.0f;
    int                   recenter_local_cooldown_frames_ = 0;
    FrameRecenterSnapshot recenter_ring_[PICO_RING_SLOTS]{};
    struct FrameGazeSnapshot {
        uint64_t frame_seq = 0;
        float    ndc_x[PICO_EYE_COUNT]{0.0f, 0.0f};
        float    ndc_y[PICO_EYE_COUNT]{0.0f, 0.0f};
    };
    FrameGazeSnapshot     gaze_ring_[PICO_RING_SLOTS]{};
    pico_recenter_xform_t last_valid_sub_xform_{0.0f, 0.0f, 0.0f};
    uint32_t              last_valid_sub_recenter_seq_ = 0;

    /* Clean-room per-hand pose/velocity history queues & button hysteresis */
    pico_hand_pose_history_t hand_hist_[PICO_HAND_COUNT]{};
    uint32_t                 last_haptic_seq_[PICO_HAND_COUNT]{0, 0};
    bool                     trig_click_latched_[PICO_HAND_COUNT]{false, false};
    bool                     grip_click_latched_[PICO_HAND_COUNT]{false, false};
    bool                     logged_grip_aim_delta_[PICO_HAND_COUNT]{false, false};
    bool                     logged_focused_profiles_ = false;
    int64_t                  last_ctrl_vel_log_ns_ = 0;

    /* Gaze stereo vergence (XR-3) & fixation deadband smoothing */
    float           gaze_vergence_diopters_ = 0.85f;
    float           foveal_radius_ = 0.22f;
    float           gaze_deadband_deg_ = 0.8f;
    bool            gaze_filter_has_state_ = false;
    pico_quat_t     gaze_filtered_ori_{0.0f, 0.0f, 0.0f, 1.0f};
    int64_t         gaze_last_sample_ns_ = 0;
    std::vector<double> sess_gaze_age_ms_;

    /* Step 0: Optional deterministic visual QA micro-jitter + RAM-ring DMA-BUF burst capture */
    struct QaPoseSnapshot {
        uint64_t frame_seq = 0;
        double   delta_yaw_rad = 0.0;
        double   delta_pitch_rad = 0.0;
        float    gaze_ndc_x = 0.0f;
        float    gaze_ndc_y = 0.0f;
    };
    struct QaCapturedFrameMeta {
        uint64_t frame_seq = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t guest_width = 0;
        uint32_t guest_height = 0;
        double   delta_yaw_rad = 0.0;
        double   delta_pitch_rad = 0.0;
        float    gaze_ndc_x = 0.0f;
        float    gaze_ndc_y = 0.0f;
    };
    bool            qa_harness_enabled_ = false;
    uint64_t        qa_anchor_frame_ = 0;
    uint32_t        qa_burst_frames_ = 0;
    double          qa_amp_yaw_deg_ = 0.12;
    double          qa_amp_pitch_deg_ = 0.09;
    float           qa_gaze_yaw_deg_ = 0.0f;
    float           qa_gaze_pitch_deg_ = 0.0f;
    bool            qa_frozen_valid_ = false;
    uint64_t        qa_start_seq_ = 0;
    pico_pose_t     qa_frozen_hmd_{};
    XrView          qa_frozen_views_[PICO_EYE_COUNT] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    QaPoseSnapshot  qa_pose_ring_[PICO_RING_SLOTS]{};
    std::vector<uint8_t> qa_ram_ring_;
    std::vector<QaCapturedFrameMeta> qa_captured_meta_;
    uint32_t        qa_captured_count_ = 0;
    bool            qa_flushed_ = false;

    /* Optional automated controller test-injection script (0 overhead when absent) */
    std::vector<TestInputEntry> test_input_entries_;
    int64_t                     first_guest_frame_ns_ = 0;
    int                         last_inject_idx_[PICO_HAND_COUNT]{-1, -1};

    /* Frame pacing, ATW repeat-slot ownership & telemetry */
    std::string     launch_mode_ = "synth_10ms";
    int64_t         guest_wait_timeout_ns_ = 13000000LL; /* 13.0 ms */
    uint32_t        wake_lead_ms_ = 14u;                 /* P4+H2: files/s5_wake_lead_ms (4..14ms; 14=full-period default) */
    int64_t         running_start_ns_ = 0;               /* W3-D8: early wake lead before vsync */
    uint64_t        early_published_seq_ = 0;            /* != 0 when frame_seq_ published pre-wait */
    XrView          early_xr_views_[PICO_EYE_COUNT] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    bool            early_gaze_valid_ = false;
    uint64_t        frame_seq_ = 0;
    uint64_t        guest_frames_ = 0;
    uint64_t        guest_timeouts_ = 0;
    uint64_t        repeated_frames_ = 0;
    uint64_t        late_frames_ = 0;
    uint64_t        gaze_valid_frames_ = 0;

    /* D1: Slot-safe ATW repeat state (never re-recommend last_presented_slot_ or in_flight_slot_) */
    int32_t             last_recommended_slot_ = -1;
    int32_t             last_presented_slot_ = -1;
    int32_t             in_flight_slot_ = -1;
    bool                in_timeout_streak_ = false;
    bool                has_last_valid_sub_ = false;
    pico_submit_state_t last_valid_sub_{};
    uint32_t            last_consumed_submit_seq32_ = 0;
    uint64_t            last_consumed_submit_seq64_ = 0;
    bool                prev_guest_connected_ = false;

    int64_t         session_start_ns_ = 0;
    int64_t         window_start_ns_ = 0;
    uint64_t        window_frames_ = 0;
    uint64_t        window_guest_frames_ = 0;

    std::vector<double> win_pose_to_submit_;
    std::vector<double> win_host_added_;          /* Gated: t_xrEndFrame_done - guest_submit_ns */
    std::vector<double> win_host_wake_to_end_;    /* Diagnostic: t_xrEndFrame_done - t_guest_submit_wake */
    std::vector<double> win_guest_render_;

    std::vector<double> sess_pose_to_submit_;
    std::vector<double> sess_host_added_;
    std::vector<double> sess_host_wake_to_end_;
    std::vector<double> sess_guest_render_;

    /* Wave 15: Hardware sync_file GPU completion timer for true Guest+Host GPU load */
    struct PendingGpuFenceSample {
        int      fd = -1;
        uint64_t frame_seq = 0;
        int64_t  guest_render_start_ns = 0;
        int64_t  guest_submit_ns = 0;
    };
    static constexpr int kPendingGpuFenceSlots = 4;
    PendingGpuFenceSample pending_gpu_fences_[kPendingGpuFenceSlots]{};
    int                   pending_gpu_fence_head_ = 0;
    int64_t               last_gpu_done_ns_ = 0;
    double                ema_gpu_ms_ = 0.0;
    uint32_t              last_measured_gpu_us_ = 0;
    uint32_t              last_active_eye_w_ = 0;
    uint32_t              last_active_eye_h_ = 0;
    bool                  gpu_fence_ioctl_warned_ = false;
    std::vector<double>   win_gpu_ms_;
    std::vector<double>   sess_gpu_ms_;

    std::string     metrics_json_path_;
};

} // namespace pico_host
