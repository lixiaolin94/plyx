#include "xr_session.h"
#include "pico_xr_ipc.h"
#include "pico_hand_skeleton.h"

#include <android/log.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#if __has_include(<linux/sync_file.h>)
#include <linux/sync_file.h>
#else
struct sync_fence_info {
    char     obj_name[32];
    char     driver_name[32];
    int32_t  status;
    uint32_t flags;
    uint64_t timestamp_ns;
};
struct sync_file_info {
    char     name[32];
    int32_t  status;
    uint32_t flags;
    uint32_t num_fences;
    uint32_t pad;
    uint64_t sync_fence_info;
};
#define SYNC_IOC_MAGIC '>'
#define SYNC_IOC_FILE_INFO _IOWR(SYNC_IOC_MAGIC, 4, struct sync_file_info)
#endif

#define XLOGI(...) __android_log_print(ANDROID_LOG_INFO, "PicoXRHost", __VA_ARGS__)
#define XLOGW(...) __android_log_print(ANDROID_LOG_WARN, "PicoXRHost", __VA_ARGS__)
#define XLOGE(...) __android_log_print(ANDROID_LOG_ERROR, "PicoXRHost", __VA_ARGS__)

namespace pico_host {

namespace {

inline pico_pose_t xr_loc_to_pico_pose(const XrSpaceLocation &loc, const XrSpaceVelocity *vel) {
    pico_pose_t p{};
    p.orientation = {loc.pose.orientation.x, loc.pose.orientation.y,
                     loc.pose.orientation.z, loc.pose.orientation.w};
    p.position = {loc.pose.position.x, loc.pose.position.y, loc.pose.position.z};
    if (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)
        p.flags |= PICO_POSE_ORIENTATION_VALID;
    if (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
        p.flags |= PICO_POSE_POSITION_VALID;
    if (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT)
        p.flags |= PICO_POSE_ORIENTATION_TRACKED;
    if (loc.locationFlags & XR_SPACE_LOCATION_POSITION_TRACKED_BIT)
        p.flags |= PICO_POSE_POSITION_TRACKED;
    if (vel) {
        if (vel->velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) {
            p.linear_velocity = {vel->linearVelocity.x, vel->linearVelocity.y, vel->linearVelocity.z};
            p.flags |= PICO_POSE_LINEAR_VEL_VALID;
        }
        if (vel->velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT) {
            p.angular_velocity = {vel->angularVelocity.x, vel->angularVelocity.y, vel->angularVelocity.z};
            p.flags |= PICO_POSE_ANGULAR_VEL_VALID;
        }
    }
    return p;
}

inline XrPosef pico_pose_to_xr(const pico_pose_t &p) {
    XrPosef out{};
    out.orientation = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
    out.position = {p.position.x, p.position.y, p.position.z};
    return out;
}

inline XrFovf pico_fov_to_xr(const pico_fov_t &f) {
    return XrFovf{f.angle_left, f.angle_right, f.angle_up, f.angle_down};
}

double percentile(std::vector<double> vals, double p) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    double idx = p * static_cast<double>(vals.size() - 1);
    size_t lo = static_cast<size_t>(idx);
    size_t hi = std::min(lo + 1, vals.size() - 1);
    double frac = idx - static_cast<double>(lo);
    return vals[lo] * (1.0 - frac) + vals[hi] * frac;
}

std::string read_first_line_trimmed(const std::string &path, const std::string &def_val) {
    FILE *f = std::fopen(path.c_str(), "r");
    if (!f) return def_val;
    char buf[512] = {};
    const char *res = std::fgets(buf, sizeof(buf), f);
    std::fclose(f);
    if (!res) return def_val;
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
    s.erase(0, i);
    return s.empty() ? def_val : s;
}

XrCompositionLayerSettingsFlagsFB parse_sharpen_flags(const std::string &mode,
                                                      std::string *canonical_out) {
    if (mode == "quality") {
        if (canonical_out) *canonical_out = "quality";
        return XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB |
               XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
    }
    if (mode == "supersample_only") {
        if (canonical_out) *canonical_out = "supersample_only";
        return XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB;
    }
    if (mode == "off") {
        if (canonical_out) *canonical_out = "off";
        /* Always keep hardware polyphase lens supersampling enabled to avoid raw bilinear warp */
        return XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB;
    }
    if (mode == "raw_off") {
        if (canonical_out) *canonical_out = "raw_off";
        return 0;
    }
    if (canonical_out) *canonical_out = "normal";
    return XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB |
           XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB;
}

} // namespace

XrSessionHost::~XrSessionHost() {
    shutdown();
}

bool XrSessionHost::init(JavaVM *vm, jobject activity, jclass activity_cls,
                         uint32_t target_eye_w_override, uint32_t target_eye_h_override,
                         uint32_t render_percent,
                         const std::string &sharpen_mode,
                         bool allow_eye_gaze,
                         bool eye_tracking_perm_granted,
                         const std::string &launch_mode,
                         const std::string &files_dir,
                         const std::string &metrics_json_path,
                         pico_xr_shm_t *shm) {
    vm_ = vm;
    activity_cls_ = activity_cls;
    files_dir_ = files_dir;
    render_percent_ = std::max(40u, std::min(100u, render_percent));
    layer_settings_flags_ = parse_sharpen_flags(sharpen_mode, &sharpen_mode_);
    eye_gaze_perm_granted_ = eye_tracking_perm_granted;
    launch_mode_ = launch_mode;
    metrics_json_path_ = metrics_json_path;

    /* Resolve PicoHostActivity HUD JNI helpers once on main thread */
    m_render_hud_ = nullptr;
    m_render_loading_hud_ = nullptr;
    if (vm_ && activity_cls_) {
        JNIEnv *env = nullptr;
        bool attached = false;
        if (vm_->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
            if (vm_->AttachCurrentThread(&env, nullptr) == JNI_OK) attached = true;
        }
        if (env) {
            m_render_hud_ = env->GetStaticMethodID(
                activity_cls_, "renderBootHudRgba", "(Ljava/lang/String;II)[B");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                m_render_hud_ = nullptr;
            }
            m_render_loading_hud_ = env->GetStaticMethodID(
                activity_cls_, "renderLoadingHudRgba",
                "(Ljava/lang/String;Ljava/lang/String;I)[B");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                m_render_loading_hud_ = nullptr;
            }
            if (attached) vm_->DetachCurrentThread();
        }
    }

    /* Wave 5 Configurable Wake Lead (P4 + Opus H2):
     *   - files/s5_wake_lead_ms (default 14 ms full-period wake, configurable 4..14 ms).
     *   - Wave 5 4-point 2x MSAA Pareto sweep on PICO Space Pro (wl=8, 11, 12, 14):
     *     wl=8 cut host_added to 6.10 ms but starved 8.6-9.5 ms 2x MSAA frames (a2 fps_p50=66.2,
     *     startup 56.8 fps); wl=14 preserves maximum 72 Hz headroom while files/s5_wake_lead_ms
     *     remains tunable for lighter workloads.
     *   - synth_10ms: preserve 1.5 ms lead for S4 sync GPU validation. */
    wake_lead_ms_ = 14u;
    if (!files_dir_.empty()) {
        std::string wl_str = read_first_line_trimmed(files_dir_ + "/s5_wake_lead_ms", "");
        if (!wl_str.empty()) {
            char *endp = nullptr;
            long v = std::strtol(wl_str.c_str(), &endp, 10);
            if (endp != wl_str.c_str()) {
                if (v < 4) v = 4;
                if (v > 14) v = 14;
                wake_lead_ms_ = static_cast<uint32_t>(v);
            }
        }
    }
    running_start_ns_ = (launch_mode_ == "hlvr") ? 0LL : 1500000LL;
    early_published_seq_ = 0;
    first_guest_frame_ns_ = 0;
    hud_start_ns_ = pico_now_ns();
    last_hud_refresh_ns_ = 0;
    last_boot_stage_read_ns_ = 0;
    cached_boot_stage_line_.clear();
    last_logged_boot_stage_.clear();
    hud_uploaded_once_ = false;
    hud_disabled_logged_ = false;
    guest_fatal_error_ = false;
    ever_had_submit_ = false;
    last_fresh_submit_ns_ = 0;
    loading_transition_active_ = false;
    loading_transition_enter_ns_ = 0;
    loading_transition_reason_.clear();
    loading_stall_diag_dumped_ = false;
    last_loading_hud_refresh_ns_ = 0;
    loading_hud_uploaded_ = false;
    loading_quad_needs_anchor_ = false;
    last_raw_hmd_valid_ = false;
    recenter_xf_ = {0.0f, 0.0f, 0.0f};
    recenter_seq_ = 0;
    boot_recentered_ = false;
    pending_ref_space_recenter_ = false;
    pending_recenter_time_ = 0;
    pending_recenter_wait_frames_ = 0;
    has_prev_local_in_stage_ = false;
    prev_local_yaw_rad_ = 0.0f;
    prev_local_x_ = 0.0f;
    prev_local_z_ = 0.0f;
    recenter_local_cooldown_frames_ = 0;
    last_valid_sub_xform_ = {0.0f, 0.0f, 0.0f};
    for (int i = 0; i < PICO_RING_SLOTS; ++i) {
        recenter_ring_[i] = FrameRecenterSnapshot{};
    }
    for (int h = 0; h < PICO_HAND_COUNT; ++h) {
        trig_click_latched_[h] = false;
        grip_click_latched_[h] = false;
        logged_grip_aim_delta_[h] = false;
        last_inject_idx_[h] = -1;
    }
    load_test_input_script();
    load_qa_visual_harness();
    gaze_vergence_diopters_ = 0.85f;
    foveal_radius_ = 0.22f;
    gaze_deadband_deg_ = 0.8f;
    gaze_filter_has_state_ = false;
    gaze_last_sample_ns_ = 0;
    sess_gaze_age_ms_.clear();
    close_pending_gpu_fences();
    pending_gpu_fence_head_ = 0;
    last_gpu_done_ns_ = 0;
    ema_gpu_ms_ = 0.0;
    last_measured_gpu_us_ = 0;
    last_active_eye_w_ = 0;
    last_active_eye_h_ = 0;
    gpu_fence_ioctl_warned_ = false;
    win_gpu_ms_.clear();
    sess_gpu_ms_.clear();
    soft_aa_mode_ = 1;
    soft_aa_mode_str_ = "soft";
    host_upscale_percent_ = 0u;
    taa_alpha_ = 0.32f;
    cas_strength_ = 0.25f;
    for (int e = 0; e < PICO_EYE_COUNT; ++e) {
        prev_taa_view_[e] = pico_view_t{};
        prev_taa_seq_[e] = 0;
        prev_taa_recenter_seq_[e] = 0;
        prev_taa_w_[e] = 0;
        prev_taa_h_[e] = 0;
        taa_hist_valid_[e] = false;
        taa_ping_[e] = 0;
    }
    last_valid_sub_recenter_seq_ = 0;
    last_gaze_ndc_x_[0] = last_gaze_ndc_x_[1] = 0.0f;
    last_gaze_ndc_y_[0] = last_gaze_ndc_y_[1] = 0.0f;
    if (!files_dir_.empty()) {
        std::string sa = read_first_line_trimmed(files_dir_ + "/soft_aa_mode", "");
        if (sa == "off" || sa == "0") {
            soft_aa_mode_ = 0;
            soft_aa_mode_str_ = "off";
        } else if (sa == "ultra_soft" || sa == "2") {
            soft_aa_mode_ = 2;
            soft_aa_mode_str_ = "ultra_soft";
        } else if (sa == "soft" || sa == "1") {
            soft_aa_mode_ = 1;
            soft_aa_mode_str_ = "soft";
        }
        std::string hu = read_first_line_trimmed(files_dir_ + "/host_upscale_percent", "");
        if (!hu.empty()) {
            char *ep = nullptr;
            long v = std::strtol(hu.c_str(), &ep, 10);
            if (ep != hu.c_str()) {
                if (v <= 0) host_upscale_percent_ = 0u;
                else if (v > 100) host_upscale_percent_ = 100u;
                else host_upscale_percent_ = static_cast<uint32_t>(v);
            }
        } else if (soft_aa_mode_ == 0) {
            host_upscale_percent_ = 0u;
        }
        std::string ta = read_first_line_trimmed(files_dir_ + "/taa_alpha", "");
        if (!ta.empty()) {
            char *ep = nullptr;
            float v = std::strtof(ta.c_str(), &ep);
            if (ep != ta.c_str() && std::isfinite(v)) {
                taa_alpha_ = std::max(0.0f, std::min(0.75f, v));
            }
        }
        std::string cs = read_first_line_trimmed(files_dir_ + "/cas_strength", "");
        if (!cs.empty()) {
            char *ep = nullptr;
            float v = std::strtof(cs.c_str(), &ep);
            if (ep != cs.c_str() && std::isfinite(v)) {
                cas_strength_ = std::max(0.0f, std::min(1.0f, v));
            }
        }
        std::string vd = read_first_line_trimmed(files_dir_ + "/gaze_vergence_diopters", "");
        if (!vd.empty()) {
            char *ep = nullptr;
            float v = std::strtof(vd.c_str(), &ep);
            if (ep != vd.c_str() && std::isfinite(v)) {
                gaze_vergence_diopters_ = std::max(0.0f, std::min(3.33f, v));
            }
        }
        std::string gd = read_first_line_trimmed(files_dir_ + "/gaze_deadband_deg", "");
        if (!gd.empty()) {
            char *ep = nullptr;
            float v = std::strtof(gd.c_str(), &ep);
            if (ep != gd.c_str() && std::isfinite(v)) {
                gaze_deadband_deg_ = std::max(0.0f, std::min(5.0f, v));
            }
        }
        std::string fdm_opt = read_first_line_trimmed(files_dir_ + "/s5_fdm", "1");
        std::string fi_str = read_first_line_trimmed(files_dir_ + "/s5_fove_inner", "");
        std::string fo_str = read_first_line_trimmed(files_dir_ + "/s5_fove_outer", "");
        if (fdm_opt == "0" || fi_str == "def") {
            foveal_radius_ = 0.22f;
        } else if (!fi_str.empty() || !fo_str.empty()) {
            float fi_val = -1.0f, fo_val = -1.0f;
            if (!fi_str.empty() && fi_str != "def") {
                char *ep = nullptr;
                float v = std::strtof(fi_str.c_str(), &ep);
                if (ep != fi_str.c_str() && std::isfinite(v)) fi_val = v;
            }
            if (!fo_str.empty() && fo_str != "def") {
                char *ep = nullptr;
                float v = std::strtof(fo_str.c_str(), &ep);
                if (ep != fo_str.c_str() && std::isfinite(v)) fo_val = v;
            }
            if (fi_val > 0.0f && fo_val > 0.0f) {
                foveal_radius_ = std::max(0.20f, std::min(0.38f, 0.5f * (fi_val + fo_val)));
            } else if (fi_val > 0.0f) {
                foveal_radius_ = std::max(0.20f, std::min(0.38f, fi_val));
            } else if (fo_val > 0.0f) {
                foveal_radius_ = std::max(0.20f, std::min(0.38f, fo_val));
            }
        }
    }
    compositor_.set_soft_aa_mode(soft_aa_mode_);
    compositor_.set_cas_strength(cas_strength_);
    compositor_.set_foveal_radius(foveal_radius_);
    XLOGI("Frame pacing: mode=%s target_hz=%.1f wait_timeout=%.2fms wake_lead_ms=%u render_percent=%u sharpen_mode=%s soft_aa=%s host_up=%u%% taa=%.2f cas=%.2f gaze_D=%.2f fove_r=%.2f deadband=%.2fdeg qa=%d",
          launch_mode_.c_str(), target_refresh_hz_, guest_wait_timeout_ns_ / 1e6, wake_lead_ms_,
          render_percent_, sharpen_mode_.c_str(), soft_aa_mode_str_.c_str(), host_upscale_percent_,
          taa_alpha_, cas_strength_,
          gaze_vergence_diopters_, foveal_radius_, gaze_deadband_deg_, (int)qa_harness_enabled_);
    sess_pose_to_submit_.reserve(25000);
    sess_host_added_.reserve(25000);
    sess_host_wake_to_end_.reserve(25000);
    sess_guest_render_.reserve(25000);
    pico_pose_history_init(&hand_hist_[PICO_HAND_LEFT]);
    pico_pose_history_init(&hand_hist_[PICO_HAND_RIGHT]);

    /* 1. Initialize Khronos Android OpenXR Loader */
    PFN_xrInitializeLoaderKHR pfn_init_loader = nullptr;
    XrResult xr = xrGetInstanceProcAddr(
        XR_NULL_HANDLE, "xrInitializeLoaderKHR",
        reinterpret_cast<PFN_xrVoidFunction *>(&pfn_init_loader));
    if (XR_SUCCEEDED(xr) && pfn_init_loader) {
        XrLoaderInitInfoAndroidKHR loader_info{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
        loader_info.applicationVM = vm;
        loader_info.applicationContext = activity;
        xr = pfn_init_loader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR *>(&loader_info));
        if (XR_FAILED(xr)) {
            XLOGE("xrInitializeLoaderKHR failed: %d", xr);
            return false;
        }
        XLOGI("xrInitializeLoaderKHR succeeded");
    } else {
        XLOGW("xrInitializeLoaderKHR not present (xr=%d)", xr);
    }

    /* 2. Enumerate available OpenXR instance extensions */
    uint32_t ext_count = 0;
    xrEnumerateInstanceExtensionProperties(nullptr, 0, &ext_count, nullptr);
    std::vector<XrExtensionProperties> avail(ext_count, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, ext_count, &ext_count, avail.data());

    auto has_ext = [&](const char *name) {
        for (const auto &e : avail) {
            if (std::strcmp(e.extensionName, name) == 0) return true;
        }
        return false;
    };

    std::vector<const char *> enabled_exts;
    auto try_enable = [&](const char *name, bool required) -> bool {
        if (has_ext(name)) {
            enabled_exts.push_back(name);
            XLOGI("Enabling OpenXR ext: %s", name);
            return true;
        }
        if (required) {
            XLOGE("Missing REQUIRED OpenXR ext: %s", name);
        } else {
            XLOGW("Optional OpenXR ext not supported: %s", name);
        }
        return false;
    };

    if (!try_enable(XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME, true)) return false;
    if (!try_enable(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME, true)) return false;
    if (allow_eye_gaze) {
        eye_gaze_enabled_ = try_enable(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME, false);
    } else {
        eye_gaze_enabled_ = false;
        XLOGI("XR_EXT_eye_gaze_interaction available=%d (skipped because com.picovr.permission.EYE_TRACKING not granted; grant permission or set files/s4_enable_eye_gaze=1 to activate without triggering PICO privacy overlay)",
              (int)has_ext(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME));
    }
    refresh_rate_enabled_ = try_enable(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME, false);
    thread_settings_enabled_ = try_enable(XR_KHR_ANDROID_THREAD_SETTINGS_EXTENSION_NAME, false);
    perf_settings_enabled_ = try_enable(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME, false);
    layer_settings_enabled_ = try_enable(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME, false);
    try_enable("XR_BD_controller_interaction", false);
    try_enable("XR_BD_ultra_controller_interaction", false);

    /* 3. Create XrInstance */
    XrInstanceCreateInfoAndroidKHR android_ci{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    android_ci.applicationVM = vm;
    android_ci.applicationActivity = activity;

    XrInstanceCreateInfo inst_ci{XR_TYPE_INSTANCE_CREATE_INFO};
    inst_ci.next = &android_ci;
    std::strncpy(inst_ci.applicationInfo.applicationName, "PicoAlyxHost",
                 XR_MAX_APPLICATION_NAME_SIZE - 1);
    inst_ci.applicationInfo.applicationVersion = 1;
    std::strncpy(inst_ci.applicationInfo.engineName, "PicoAlyxS4",
                 XR_MAX_ENGINE_NAME_SIZE - 1);
    inst_ci.applicationInfo.engineVersion = 1;
    inst_ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    inst_ci.enabledExtensionCount = static_cast<uint32_t>(enabled_exts.size());
    inst_ci.enabledExtensionNames = enabled_exts.data();

    xr = xrCreateInstance(&inst_ci, &instance_);
    if (XR_FAILED(xr)) {
        XLOGE("xrCreateInstance failed: %d", xr);
        return false;
    }

    XrInstanceProperties inst_props{XR_TYPE_INSTANCE_PROPERTIES};
    if (XR_SUCCEEDED(xrGetInstanceProperties(instance_, &inst_props))) {
        XLOGI("OpenXR Runtime: %s v%u.%u.%u",
              inst_props.runtimeName,
              XR_VERSION_MAJOR(inst_props.runtimeVersion),
              XR_VERSION_MINOR(inst_props.runtimeVersion),
              XR_VERSION_PATCH(inst_props.runtimeVersion));
    }

    /* 4. Get HMD System & query Eye Gaze hardware capability */
    XrSystemGetInfo sys_gi{XR_TYPE_SYSTEM_GET_INFO};
    sys_gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    xr = xrGetSystem(instance_, &sys_gi, &system_id_);
    if (XR_FAILED(xr)) {
        XLOGE("xrGetSystem failed: %d", xr);
        return false;
    }

    XrSystemEyeGazeInteractionPropertiesEXT gaze_sys_props{
        XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
    XrSystemProperties sys_props{XR_TYPE_SYSTEM_PROPERTIES};
    if (eye_gaze_enabled_) {
        sys_props.next = &gaze_sys_props;
    }
    if (XR_SUCCEEDED(xrGetSystemProperties(instance_, system_id_, &sys_props))) {
        eye_gaze_supported_ = eye_gaze_enabled_ && (gaze_sys_props.supportsEyeGazeInteraction == XR_TRUE);
        XLOGI("OpenXR System: %s (vendor 0x%x, maxSwap=%ux%u, eyeGaze=%d)",
              sys_props.systemName, sys_props.vendorId,
              sys_props.graphicsProperties.maxSwapchainImageWidth,
              sys_props.graphicsProperties.maxSwapchainImageHeight,
              (int)eye_gaze_supported_);
    }

    /* 5. Initialize Vulkan Compositor via XR_KHR_vulkan_enable2 */
    if (!compositor_.init_with_openxr(instance_, system_id_)) {
        XLOGE("VkCompositor::init_with_openxr failed");
        return false;
    }

    /* 6. Create OpenXR Session */
    XrGraphicsBindingVulkan2KHR vk_bind{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
    vk_bind.instance = compositor_.instance();
    vk_bind.physicalDevice = compositor_.physical_device();
    vk_bind.device = compositor_.device();
    vk_bind.queueFamilyIndex = compositor_.queue_family_index();
    vk_bind.queueIndex = 0;

    XrSessionCreateInfo sess_ci{XR_TYPE_SESSION_CREATE_INFO};
    sess_ci.next = &vk_bind;
    sess_ci.systemId = system_id_;
    xr = xrCreateSession(instance_, &sess_ci, &session_);
    if (XR_FAILED(xr)) {
        XLOGE("xrCreateSession failed: %d", xr);
        return false;
    }

    /* 7. Request 72 Hz display refresh rate via XR_FB_display_refresh_rate */
    if (refresh_rate_enabled_) {
        PFN_xrEnumerateDisplayRefreshRatesFB pfn_enum_rr = nullptr;
        PFN_xrRequestDisplayRefreshRateFB pfn_req_rr = nullptr;
        PFN_xrGetDisplayRefreshRateFB pfn_get_rr = nullptr;
        xrGetInstanceProcAddr(instance_, "xrEnumerateDisplayRefreshRatesFB",
                              reinterpret_cast<PFN_xrVoidFunction *>(&pfn_enum_rr));
        xrGetInstanceProcAddr(instance_, "xrRequestDisplayRefreshRateFB",
                              reinterpret_cast<PFN_xrVoidFunction *>(&pfn_req_rr));
        xrGetInstanceProcAddr(instance_, "xrGetDisplayRefreshRateFB",
                              reinterpret_cast<PFN_xrVoidFunction *>(&pfn_get_rr));
        bool target_supported = false;
        if (pfn_enum_rr) {
            uint32_t rr_count = 0;
            pfn_enum_rr(session_, 0, &rr_count, nullptr);
            std::vector<float> rates(rr_count);
            if (rr_count > 0 && XR_SUCCEEDED(pfn_enum_rr(session_, rr_count, &rr_count, rates.data()))) {
                for (float r : rates) {
                    XLOGI("Supported display refresh rate: %.1f Hz", r);
                    if (std::fabs(r - target_refresh_hz_) < 1.5f) target_supported = true;
                }
            }
        }
        float req_hz = target_supported ? target_refresh_hz_ : 72.0f;
        XrResult rr_res = XR_ERROR_FUNCTION_UNSUPPORTED;
        if (pfn_req_rr) {
            rr_res = pfn_req_rr(session_, req_hz);
            XLOGI("xrRequestDisplayRefreshRateFB(%.1f) -> %d", req_hz, rr_res);
        }
        float hw_cur = req_hz;
        if (pfn_get_rr) {
            float q = req_hz;
            if (XR_SUCCEEDED(pfn_get_rr(session_, &q)) && q > 1.0f) {
                hw_cur = q;
            }
        }
        /* Keep active_refresh_rate_ locked to req_hz when request succeeded so asynchronous
         * Launcher 90->72Hz MCU ramp never leaks 90Hz into Source 2 TickRateLockedToDisplayRate. */
        active_refresh_rate_ = XR_SUCCEEDED(rr_res) ? req_hz : hw_cur;
        XLOGI("Active display refresh rate (effective): %.2f Hz (hw_current=%.2f Hz, requested=%.1f Hz)",
              active_refresh_rate_, hw_cur, req_hz);
    }

    /* 8. Thread & sustained performance hints */
    if (thread_settings_enabled_) {
        PFN_xrSetAndroidApplicationThreadKHR pfn_set_th = nullptr;
        xrGetInstanceProcAddr(instance_, "xrSetAndroidApplicationThreadKHR",
                              reinterpret_cast<PFN_xrVoidFunction *>(&pfn_set_th));
        if (pfn_set_th) {
            pfn_set_th(session_, XR_ANDROID_THREAD_TYPE_RENDERER_MAIN_KHR, gettid());
        }
    }
    if (perf_settings_enabled_) {
        PFN_xrPerfSettingsSetPerformanceLevelEXT pfn_perf = nullptr;
        xrGetInstanceProcAddr(instance_, "xrPerfSettingsSetPerformanceLevelEXT",
                              reinterpret_cast<PFN_xrVoidFunction *>(&pfn_perf));
        if (pfn_perf) {
            XrResult cpu_r = pfn_perf(session_, XR_PERF_SETTINGS_DOMAIN_CPU_EXT,
                                      XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
            std::string gpu_lvl = files_dir_.empty()
                                      ? "sustained"
                                      : read_first_line_trimmed(files_dir_ + "/gpu_perf_level", "sustained");
            XrPerfSettingsLevelEXT req_gpu = (gpu_lvl == "boost")
                                                 ? XR_PERF_SETTINGS_LEVEL_BOOST_EXT
                                                 : XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT;
            XrResult gpu_r = pfn_perf(session_, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, req_gpu);
            const char *gpu_tag = (req_gpu == XR_PERF_SETTINGS_LEVEL_BOOST_EXT) ? "BOOST" : "SUSTAINED_HIGH";
            if (XR_FAILED(gpu_r) && req_gpu == XR_PERF_SETTINGS_LEVEL_BOOST_EXT) {
                gpu_r = pfn_perf(session_, XR_PERF_SETTINGS_DOMAIN_GPU_EXT,
                                 XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
                gpu_tag = "SUSTAINED_HIGH_FALLBACK";
            }
            XLOGI("XR_EXT_performance_settings: CPU=SUSTAINED_HIGH(%d) GPU=%s(%d)",
                  (int)cpu_r, gpu_tag, (int)gpu_r);
        }
    }

    /* 9. Create Reference Spaces (STAGE preferred for floor Y=0, fallback LOCAL;
     *    plus dedicated LOCAL for PICO OS 6 recenter delta detection, and VIEW) */
    XrReferenceSpaceCreateInfo space_ci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    space_ci.poseInReferenceSpace.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    space_ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    if (XR_SUCCEEDED(xrCreateReferenceSpace(session_, &space_ci, &app_space_))) {
        app_space_is_stage_ = true;
        XLOGI("Reference app_space_ created: STAGE (floor Y=0 anchored)");
    } else {
        app_space_is_stage_ = false;
        space_ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        xr = xrCreateReferenceSpace(session_, &space_ci, &app_space_);
        if (XR_FAILED(xr)) {
            XLOGE("xrCreateReferenceSpace(LOCAL) failed: %d", xr);
            return false;
        }
        XLOGW("Reference app_space_ fell back to LOCAL");
    }
    space_ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    if (XR_FAILED(xrCreateReferenceSpace(session_, &space_ci, &local_space_))) {
        XLOGW("xrCreateReferenceSpace(LOCAL) for recenter monitor failed");
        local_space_ = XR_NULL_HANDLE;
    }
    space_ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    xr = xrCreateReferenceSpace(session_, &space_ci, &view_space_);
    if (XR_FAILED(xr)) {
        XLOGE("xrCreateReferenceSpace(VIEW) failed: %d", xr);
        return false;
    }

    /* 10. Create OpenXR Actions (PICO controllers + Eye Gaze) */
    if (!init_actions()) {
        XLOGW("init_actions encountered non-fatal error; continuing");
    }

    /* 11. Create Stereo OpenXR Swapchains, Loading HUD Swapchain & Shared AHardwareBuffer DMA-BUFs */
    if (!create_swapchains(target_eye_w_override, target_eye_h_override)) {
        XLOGE("create_swapchains failed");
        return false;
    }
    if (!compositor_.allocate_shared_surfaces(eye_width_, eye_height_, shm)) {
        XLOGE("allocate_shared_surfaces failed");
        return false;
    }
    if (shm) {
        shm->eye_width = eye_width_;
        shm->eye_height = eye_height_;
        shm->swapchain_slots = PICO_SWAPCHAIN_SLOTS;
        shm->frame_ring[0].refresh_rate_hz_x100 =
            static_cast<uint32_t>(std::lround(active_refresh_rate_ * 100.0f));
    }

    window_start_ns_ = pico_now_ns();
    XLOGI("XrSessionHost initialized cleanly: %ux%u (render_percent=%u%%, swapchain=%ux%u, soft_aa=%s) @ %.1f Hz "
          "(eye_gaze=%d, layer_settings=%d, sharpen=%s, hud_jni=%d)",
          eye_width_, eye_height_, render_percent_,
          swapchains_[0].width, swapchains_[0].height, soft_aa_mode_str_.c_str(),
          active_refresh_rate_,
          (int)eye_gaze_supported_, (int)layer_settings_enabled_,
          sharpen_mode_.c_str(), (int)(m_render_hud_ != nullptr));
    return true;
}

bool XrSessionHost::init_actions() {
    XrActionSetCreateInfo as_ci{XR_TYPE_ACTION_SET_CREATE_INFO};
    std::strcpy(as_ci.actionSetName, "pico_alyx_actions");
    std::strcpy(as_ci.localizedActionSetName, "PICO Alyx Actions");
    as_ci.priority = 0;
    if (XR_FAILED(xrCreateActionSet(instance_, &as_ci, &action_set_))) {
        return false;
    }

    xrStringToPath(instance_, "/user/hand/left", &hand_paths_[PICO_HAND_LEFT]);
    xrStringToPath(instance_, "/user/hand/right", &hand_paths_[PICO_HAND_RIGHT]);

    auto make_action = [&](const char *name, XrActionType type, bool two_hand, XrAction *out) {
        XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
        std::strncpy(ci.actionName, name, XR_MAX_ACTION_NAME_SIZE - 1);
        std::strncpy(ci.localizedActionName, name, XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
        ci.actionType = type;
        if (two_hand) {
            ci.countSubactionPaths = PICO_HAND_COUNT;
            ci.subactionPaths = hand_paths_;
        }
        return XR_SUCCEEDED(xrCreateAction(action_set_, &ci, out));
    };

    make_action("grip_pose", XR_ACTION_TYPE_POSE_INPUT, true, &grip_pose_action_);
    make_action("aim_pose", XR_ACTION_TYPE_POSE_INPUT, true, &aim_pose_action_);
    make_action("trigger_val", XR_ACTION_TYPE_FLOAT_INPUT, true, &trigger_val_action_);
    make_action("trigger_touch", XR_ACTION_TYPE_BOOLEAN_INPUT, true, &trigger_touch_action_);
    make_action("grip_val", XR_ACTION_TYPE_FLOAT_INPUT, true, &grip_val_action_);
    make_action("stick_x", XR_ACTION_TYPE_FLOAT_INPUT, true, &stick_x_action_);
    make_action("stick_y", XR_ACTION_TYPE_FLOAT_INPUT, true, &stick_y_action_);
    make_action("stick_click", XR_ACTION_TYPE_BOOLEAN_INPUT, true, &stick_click_action_);
    make_action("stick_touch", XR_ACTION_TYPE_BOOLEAN_INPUT, true, &stick_touch_action_);
    make_action("btn_ax", XR_ACTION_TYPE_BOOLEAN_INPUT, true, &btn_ax_action_);
    make_action("btn_ax_touch", XR_ACTION_TYPE_BOOLEAN_INPUT, true, &btn_ax_touch_action_);
    make_action("btn_by", XR_ACTION_TYPE_BOOLEAN_INPUT, true, &btn_by_action_);
    make_action("btn_by_touch", XR_ACTION_TYPE_BOOLEAN_INPUT, true, &btn_by_touch_action_);
    make_action("btn_menu", XR_ACTION_TYPE_BOOLEAN_INPUT, true, &btn_menu_action_);
    make_action("haptic_out", XR_ACTION_TYPE_VIBRATION_OUTPUT, true, &haptic_action_);

    if (eye_gaze_supported_) {
        make_action("eye_gaze", XR_ACTION_TYPE_POSE_INPUT, false, &gaze_action_);
    }

    auto suggest_profile = [&](const char *profile_str,
                               const std::vector<std::pair<XrAction, const char *>> &pairs) -> XrResult {
        XrPath profile_path = XR_NULL_PATH;
        if (XR_FAILED(xrStringToPath(instance_, profile_str, &profile_path))) return XR_ERROR_PATH_INVALID;
        std::vector<XrActionSuggestedBinding> bindings;
        for (const auto &kv : pairs) {
            if (kv.first == XR_NULL_HANDLE) continue;
            XrPath p = XR_NULL_PATH;
            if (XR_SUCCEEDED(xrStringToPath(instance_, kv.second, &p))) {
                bindings.push_back({kv.first, p});
            }
        }
        XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        sb.interactionProfile = profile_path;
        sb.countSuggestedBindings = static_cast<uint32_t>(bindings.size());
        sb.suggestedBindings = bindings.data();
        XrResult r = xrSuggestInteractionProfileBindings(instance_, &sb);
        XLOGI("Suggested profile %s (%zu bindings) -> %d", profile_str, bindings.size(), r);
        return r;
    };

    /* Suggest Oculus Touch + PICO 4 profiles (PICO runtime accepts pico4_controller & oculus/touch) */
    std::vector<std::pair<XrAction, const char *>> touch_bindings = {
        {grip_pose_action_, "/user/hand/left/input/grip/pose"},
        {grip_pose_action_, "/user/hand/right/input/grip/pose"},
        {aim_pose_action_, "/user/hand/left/input/aim/pose"},
        {aim_pose_action_, "/user/hand/right/input/aim/pose"},
        {trigger_val_action_, "/user/hand/left/input/trigger/value"},
        {trigger_val_action_, "/user/hand/right/input/trigger/value"},
        {trigger_touch_action_, "/user/hand/left/input/trigger/touch"},
        {trigger_touch_action_, "/user/hand/right/input/trigger/touch"},
        {grip_val_action_, "/user/hand/left/input/squeeze/value"},
        {grip_val_action_, "/user/hand/right/input/squeeze/value"},
        {stick_x_action_, "/user/hand/left/input/thumbstick/x"},
        {stick_x_action_, "/user/hand/right/input/thumbstick/x"},
        {stick_y_action_, "/user/hand/left/input/thumbstick/y"},
        {stick_y_action_, "/user/hand/right/input/thumbstick/y"},
        {stick_click_action_, "/user/hand/left/input/thumbstick/click"},
        {stick_click_action_, "/user/hand/right/input/thumbstick/click"},
        {stick_touch_action_, "/user/hand/left/input/thumbstick/touch"},
        {stick_touch_action_, "/user/hand/right/input/thumbstick/touch"},
        {btn_ax_action_, "/user/hand/left/input/x/click"},
        {btn_ax_action_, "/user/hand/right/input/a/click"},
        {btn_ax_touch_action_, "/user/hand/left/input/x/touch"},
        {btn_ax_touch_action_, "/user/hand/right/input/a/touch"},
        {btn_by_action_, "/user/hand/left/input/y/click"},
        {btn_by_action_, "/user/hand/right/input/b/click"},
        {btn_by_touch_action_, "/user/hand/left/input/y/touch"},
        {btn_by_touch_action_, "/user/hand/right/input/b/touch"},
        {btn_menu_action_, "/user/hand/left/input/menu/click"},
        {haptic_action_, "/user/hand/left/output/haptic"},
        {haptic_action_, "/user/hand/right/output/haptic"},
    };
    if (XR_FAILED(suggest_profile("/interaction_profiles/bytedance/pico_ultra_controller_bd", touch_bindings))) {
        std::vector<std::pair<XrAction, const char *>> no_menu_bindings;
        no_menu_bindings.reserve(touch_bindings.size());
        for (const auto &kv : touch_bindings) {
            if (std::strcmp(kv.second, "/user/hand/left/input/menu/click") != 0) {
                no_menu_bindings.push_back(kv);
            }
        }
        suggest_profile("/interaction_profiles/bytedance/pico_ultra_controller_bd", no_menu_bindings);
    }
    suggest_profile("/interaction_profiles/bytedance/pico4s_controller", touch_bindings);
    suggest_profile("/interaction_profiles/bytedance/pico4_controller", touch_bindings);
    suggest_profile("/interaction_profiles/oculus/touch_controller", touch_bindings);

    if (eye_gaze_supported_ && gaze_action_ != XR_NULL_HANDLE) {
        suggest_profile("/interaction_profiles/ext/eye_gaze_interaction", {
            {gaze_action_, "/user/eyes_ext/input/gaze_ext/pose"},
        });
    }

    XrSessionActionSetsAttachInfo attach_info{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attach_info.countActionSets = 1;
    attach_info.actionSets = &action_set_;
    if (XR_FAILED(xrAttachSessionActionSets(session_, &attach_info))) {
        XLOGW("xrAttachSessionActionSets failed");
        return false;
    }

    for (int h = 0; h < PICO_HAND_COUNT; ++h) {
        XrActionSpaceCreateInfo sci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        sci.poseInActionSpace.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
        sci.subactionPath = hand_paths_[h];
        sci.action = grip_pose_action_;
        xrCreateActionSpace(session_, &sci, &grip_spaces_[h]);
        sci.action = aim_pose_action_;
        xrCreateActionSpace(session_, &sci, &aim_spaces_[h]);
    }

    if (eye_gaze_supported_ && gaze_action_ != XR_NULL_HANDLE) {
        XrActionSpaceCreateInfo gci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        gci.action = gaze_action_;
        gci.poseInActionSpace.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
        xrCreateActionSpace(session_, &gci, &gaze_space_);
    }

    return true;
}

bool XrSessionHost::create_swapchains(uint32_t override_w, uint32_t override_h) {
    uint32_t view_count = 0;
    xrEnumerateViewConfigurationViews(instance_, system_id_,
                                      XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                      0, &view_count, nullptr);
    std::vector<XrViewConfigurationView> vc_views(view_count, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    xrEnumerateViewConfigurationViews(instance_, system_id_,
                                      XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                      view_count, &view_count, vc_views.data());
    if (view_count < PICO_EYE_COUNT) {
        XLOGE("Expected 2 stereo views, got %u", view_count);
        return false;
    }

    const uint32_t rec_w = vc_views[0].recommendedImageRectWidth;
    const uint32_t rec_h = vc_views[0].recommendedImageRectHeight;
    rec_eye_w_ = rec_w;
    rec_eye_h_ = rec_h;
    if (override_w > 0 && override_h > 0) {
        eye_width_ = override_w;
        eye_height_ = override_h;
    } else {
        /* XR-2a: Align to 32-pixel FDM texel grid so Source 2's scene RT matches swapchain 1:1
         * without non-integer horizontal stretch beat-frequency shimmer (e.g. 64% -> 1664x1536). */
        eye_width_ = (((rec_w * render_percent_ + 50u) / 100u) + 16u) & ~31u;
        eye_height_ = (((rec_h * render_percent_ + 50u) / 100u) + 16u) & ~31u;
        if (eye_width_ < 64u) eye_width_ = 64u;
        if (eye_height_ < 64u) eye_height_ = 64u;
    }
    XLOGI("OpenXR recommended eye=%ux%u; render_percent=%u%% -> target=%ux%u (override=%ux%u)",
          rec_w, rec_h, render_percent_, eye_width_, eye_height_, override_w, override_h);

    /* Pick swapchain format */
    uint32_t fmt_count = 0;
    xrEnumerateSwapchainFormats(session_, 0, &fmt_count, nullptr);
    std::vector<int64_t> fmts(fmt_count);
    xrEnumerateSwapchainFormats(session_, fmt_count, &fmt_count, fmts.data());

    int64_t chosen_fmt = VK_FORMAT_R8G8B8A8_SRGB;
    auto fmt_supported = [&](int64_t f) {
        return std::find(fmts.begin(), fmts.end(), f) != fmts.end();
    };
    if (!fmt_supported(VK_FORMAT_R8G8B8A8_SRGB)) {
        if (fmt_supported(VK_FORMAT_R8G8B8A8_UNORM)) {
            chosen_fmt = VK_FORMAT_R8G8B8A8_UNORM;
        } else if (!fmts.empty()) {
            chosen_fmt = fmts[0];
        }
    }
    compositor_.set_swapchain_format(static_cast<VkFormat>(chosen_fmt));
    XLOGI("Selected OpenXR Vulkan swapchain format: %lld", (long long)chosen_fmt);

    uint32_t sc_w = eye_width_;
    uint32_t sc_h = eye_height_;
    if (soft_aa_mode_ > 0 && host_upscale_percent_ > render_percent_ && override_w == 0 && override_h == 0) {
        sc_w = (((rec_w * host_upscale_percent_ + 50u) / 100u) + 16u) & ~31u;
        sc_h = (((rec_h * host_upscale_percent_ + 50u) / 100u) + 16u) & ~31u;
        if (sc_w < eye_width_) sc_w = eye_width_;
        if (sc_h < eye_height_) sc_h = eye_height_;
    }

    for (int e = 0; e < PICO_EYE_COUNT; ++e) {
        XrSwapchainCreateInfo sci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                         XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        sci.format = chosen_fmt;
        sci.sampleCount = 1;
        sci.width = sc_w;
        sci.height = sc_h;
        sci.faceCount = 1;
        sci.arraySize = 1;
        sci.mipCount = 1;

        XrResult xr = xrCreateSwapchain(session_, &sci, &swapchains_[e].handle);
        if (XR_FAILED(xr)) {
            XLOGE("xrCreateSwapchain(eye=%d) failed: %d", e, xr);
            return false;
        }
        swapchains_[e].width = sc_w;
        swapchains_[e].height = sc_h;

        uint32_t img_count = 0;
        xrEnumerateSwapchainImages(swapchains_[e].handle, 0, &img_count, nullptr);
        swapchains_[e].images.assign(img_count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
        xrEnumerateSwapchainImages(
            swapchains_[e].handle, img_count, &img_count,
            reinterpret_cast<XrSwapchainImageBaseHeader *>(swapchains_[e].images.data()));
        XLOGI("Eye %d swapchain created: %u images (%ux%u, guest_eye=%ux%u, soft_aa=%s)",
              e, img_count, sc_w, sc_h, eye_width_, eye_height_, soft_aa_mode_str_.c_str());
    }

    /* Create 1024x512 in-VR Chinese loading HUD quad swapchain */
    XrSwapchainCreateInfo hci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    hci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                     XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    hci.format = chosen_fmt;
    hci.sampleCount = 1;
    hci.width = kHudWidth;
    hci.height = kHudHeight;
    hci.faceCount = 1;
    hci.arraySize = 1;
    hci.mipCount = 1;
    XrResult hxr = xrCreateSwapchain(session_, &hci, &hud_swapchain_.handle);
    if (XR_SUCCEEDED(hxr)) {
        hud_swapchain_.width = kHudWidth;
        hud_swapchain_.height = kHudHeight;
        uint32_t himg_count = 0;
        xrEnumerateSwapchainImages(hud_swapchain_.handle, 0, &himg_count, nullptr);
        hud_swapchain_.images.assign(himg_count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
        xrEnumerateSwapchainImages(
            hud_swapchain_.handle, himg_count, &himg_count,
            reinterpret_cast<XrSwapchainImageBaseHeader *>(hud_swapchain_.images.data()));
        XLOGI("Boot HUD quad swapchain created: %u images (%ux%u)", himg_count, kHudWidth, kHudHeight);
    } else {
        XLOGW("xrCreateSwapchain(boot_hud) failed: %d (continuing without HUD)", hxr);
        hud_swapchain_.handle = XR_NULL_HANDLE;
    }

    return true;
}

void XrSessionHost::load_test_input_script() {
    test_input_entries_.clear();
    if (files_dir_.empty()) return;
    std::string path = files_dir_ + "/test_input_script";
    FILE *f = std::fopen(path.c_str(), "r");
    if (!f) return;

    char line[512];
    while (std::fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p && std::isspace(static_cast<unsigned char>(*p))) ++p;
        if (*p == '\0' || *p == '#') continue;

        long long t0 = 0, t1 = 0;
        int hand = 0;
        char btn_tok[64] = {};
        TestInputEntry e{};
        int n = std::sscanf(
            p, "%lld %lld %d %63s %f %f %f %f %f %f %f %f %f %f",
            &t0, &t1, &hand, btn_tok,
            &e.trigger, &e.grip, &e.stick_x, &e.stick_y,
            &e.lin_vx, &e.lin_vy, &e.lin_vz,
            &e.ang_wx, &e.ang_wy, &e.ang_wz);
        if (n >= 8 && (hand == 0 || hand == 1) && t1 >= t0) {
            e.t_start_ms = static_cast<int64_t>(t0);
            e.t_end_ms = static_cast<int64_t>(t1);
            e.hand = hand;
            e.buttons = static_cast<uint32_t>(std::strtoul(btn_tok, nullptr, 0));
            test_input_entries_.push_back(e);
        }
    }
    std::fclose(f);
    if (!test_input_entries_.empty()) {
        XLOGI("S4_TEST_INJECT loaded %zu entries from %s (t_ms anchored to S4_FIRST_GUEST_FRAME)",
              test_input_entries_.size(), path.c_str());
    }
}

bool XrSessionHost::render_boot_hud_jni(const std::string &stage_line, int progress_pct,
                                        int elapsed_sec, std::vector<uint8_t> *out_rgba) {
    if (!vm_ || !activity_cls_ || !m_render_hud_ || !out_rgba) return false;
    JNIEnv *env = nullptr;
    bool attached = false;
    if (vm_->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (vm_->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) return false;
        attached = true;
    }

    bool ok = false;
    jstring jstage = env->NewStringUTF(stage_line.c_str());
    if (jstage) {
        auto jarr = static_cast<jbyteArray>(
            env->CallStaticObjectMethod(activity_cls_, m_render_hud_, jstage,
                                        static_cast<jint>(progress_pct),
                                        static_cast<jint>(elapsed_sec)));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            jarr = nullptr;
        }
        if (jarr) {
            const jsize len = env->GetArrayLength(jarr);
            const size_t expected = static_cast<size_t>(kHudWidth) * kHudHeight * 4u;
            if (static_cast<size_t>(len) == expected) {
                out_rgba->resize(expected);
                env->GetByteArrayRegion(jarr, 0, len,
                                        reinterpret_cast<jbyte *>(out_rgba->data()));
                if (!env->ExceptionCheck()) {
                    ok = true;
                } else {
                    env->ExceptionClear();
                }
            }
            env->DeleteLocalRef(jarr);
        }
        env->DeleteLocalRef(jstage);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) vm_->DetachCurrentThread();
    return ok;
}

void XrSessionHost::render_boot_hud_fallback(int progress_pct, std::vector<uint8_t> *out_rgba) {
    (void)progress_pct;
    if (!out_rgba) return;
    const uint32_t w = kHudWidth;
    const uint32_t h = kHudHeight;
    out_rgba->assign(static_cast<size_t>(w) * h * 4u, 0u);
    auto set_px = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
        (*out_rgba)[idx + 0] = r;
        (*out_rgba)[idx + 1] = g;
        (*out_rgba)[idx + 2] = b;
        (*out_rgba)[idx + 3] = a;
    };
    /* 3 minimal centered #FFFFFF 8x8 px dots spaced 28 px apart on transparent pixels */
    const uint32_t cx = w / 2u;
    const uint32_t cy = h / 2u;
    const int32_t offsets[3] = {-28, 0, 28};
    for (int32_t dx : offsets) {
        uint32_t x0 = static_cast<uint32_t>(static_cast<int32_t>(cx) + dx - 4);
        uint32_t y0 = cy - 4u;
        for (uint32_t y = y0; y < y0 + 8u; ++y) {
            for (uint32_t x = x0; x < x0 + 8u; ++x) {
                set_px(x, y, 0xFF, 0xFF, 0xFF, 0xFF);
            }
        }
    }
}

void XrSessionHost::notify_boot_error() {
    guest_fatal_error_ = true;
    last_boot_stage_read_ns_ = 0;
    last_hud_refresh_ns_ = 0;
    cached_boot_stage_line_.clear();
    if (ever_had_submit_) {
        boot_quad_needs_anchor_ = true;
        loading_transition_active_ = false;
        loading_hud_uploaded_ = false;
    }
}

bool XrSessionHost::refresh_boot_hud(int64_t now_ns) {
    if (hud_swapchain_.handle == XR_NULL_HANDLE || hud_swapchain_.images.empty()) return false;
    if (hud_uploaded_once_ && (now_ns - last_hud_refresh_ns_) < kHudRefreshIntervalNs) {
        return true;
    }

    if (cached_boot_stage_line_.empty() ||
        last_boot_stage_read_ns_ == 0 ||
        (now_ns - last_boot_stage_read_ns_) >= kBootStageReadIntervalNs) {
        cached_boot_stage_line_ = read_first_line_trimmed(
            files_dir_ + "/boot_stage.txt",
            "1/5 运行时就绪，正在启动 OpenXR 宿主...");
        last_boot_stage_read_ns_ = now_ns;
    }
    const std::string &stage_line = cached_boot_stage_line_;

    int elapsed_sec = static_cast<int>(std::max<int64_t>(0, (now_ns - hud_start_ns_) / 1000000000LL));
    int base_pct = 20;
    int cap_pct = 35;
    if (!stage_line.empty() && stage_line[0] >= '0' && stage_line[0] <= '5') {
        int step = stage_line[0] - '0';
        static const int kBase[6] = {10, 22, 42, 62, 78, 96};
        static const int kCap[6]  = {20, 38, 58, 75, 95, 99};
        base_pct = kBase[step];
        cap_pct = kCap[step];
    }
    int progress_pct = std::min(cap_pct, base_pct + elapsed_sec / 2);

    bool used_jni = render_boot_hud_jni(stage_line, progress_pct, elapsed_sec, &hud_rgba_buf_);
    if (!used_jni) {
        render_boot_hud_fallback(progress_pct, &hud_rgba_buf_);
    }

    XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t img_idx = 0;
    if (XR_FAILED(xrAcquireSwapchainImage(hud_swapchain_.handle, &acq, &img_idx))) {
        return hud_uploaded_once_;
    }
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 100000000LL;
    XrResult wait_xr = xrWaitSwapchainImage(hud_swapchain_.handle, &wi);
    bool up_ok = false;
    if (wait_xr == XR_SUCCESS) {
        up_ok = compositor_.upload_rgba_to_image(
            hud_rgba_buf_.data(), kHudWidth, kHudHeight, hud_swapchain_.images[img_idx].image);
    } else {
        XLOGW("xrWaitSwapchainImage(boot_hud) returned %d; skipping upload", wait_xr);
    }

    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    XrResult rel_xr = xrReleaseSwapchainImage(hud_swapchain_.handle, &ri);
    if (XR_FAILED(rel_xr)) {
        XLOGW("xrReleaseSwapchainImage(boot_hud) failed: %d", rel_xr);
    }

    if (up_ok) {
        if (!hud_uploaded_once_ || stage_line != last_logged_boot_stage_) {
            if (stage_line.rfind("ERR:", 0) == 0) {
                XLOGE("S4_BOOT_HUD rendered error via %s (%ux%u, stage='%s')",
                      used_jni ? "JNI" : "fallback", kHudWidth, kHudHeight,
                      stage_line.c_str());
            } else {
                XLOGI("S4_BOOT_HUD rendered via %s (%ux%u, stage='%s', pct=%d%%)",
                      used_jni ? "JNI" : "fallback", kHudWidth, kHudHeight,
                      stage_line.c_str(), progress_pct);
            }
            last_logged_boot_stage_ = stage_line;
        }
        hud_uploaded_once_ = true;
        last_hud_refresh_ns_ = now_ns;
    }
    return hud_uploaded_once_;
}

bool XrSessionHost::render_loading_hud_jni(const std::string &title_line,
                                           const std::string &subtitle_line,
                                           int elapsed_sec,
                                           std::vector<uint8_t> *out_rgba) {
    if (!vm_ || !activity_cls_ || !m_render_loading_hud_ || !out_rgba) return false;
    JNIEnv *env = nullptr;
    bool attached = false;
    if (vm_->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (vm_->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) return false;
        attached = true;
    }

    bool ok = false;
    jstring jtitle = env->NewStringUTF(title_line.c_str());
    jstring jsub = env->NewStringUTF(subtitle_line.c_str());
    if (jtitle && jsub) {
        auto jarr = static_cast<jbyteArray>(
            env->CallStaticObjectMethod(activity_cls_, m_render_loading_hud_, jtitle, jsub,
                                        static_cast<jint>(elapsed_sec)));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            jarr = nullptr;
        }
        if (jarr) {
            const jsize len = env->GetArrayLength(jarr);
            const size_t expected = static_cast<size_t>(kHudWidth) * kHudHeight * 4u;
            if (static_cast<size_t>(len) == expected) {
                out_rgba->resize(expected);
                env->GetByteArrayRegion(jarr, 0, len,
                                        reinterpret_cast<jbyte *>(out_rgba->data()));
                if (!env->ExceptionCheck()) {
                    ok = true;
                } else {
                    env->ExceptionClear();
                }
            }
            env->DeleteLocalRef(jarr);
        }
    }
    if (jtitle) env->DeleteLocalRef(jtitle);
    if (jsub) env->DeleteLocalRef(jsub);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) vm_->DetachCurrentThread();
    return ok;
}

bool XrSessionHost::refresh_loading_hud(int64_t now_ns) {
    if (hud_swapchain_.handle == XR_NULL_HANDLE || hud_swapchain_.images.empty()) return false;
    if (loading_hud_uploaded_ && (now_ns - last_loading_hud_refresh_ns_) < kHudRefreshIntervalNs) {
        return true;
    }

    int64_t dur_ms = std::max<int64_t>(0, (now_ns - loading_transition_enter_ns_) / 1000000LL);
    int elapsed_sec = static_cast<int>(dur_ms / 1000LL);
    std::string title = "正在加载关卡与存档...";
    std::string subtitle = "Half-Life: Alyx · 请稍候";
    if (loading_transition_reason_ == "submit_stall_300ms" && dur_ms >= 20000LL) {
        title = "引擎响应超时（已等待 " + std::to_string(elapsed_sec) + "s）";
        subtitle = "若长时间未恢复，可长按 PICO Home 键返回主页重进";
    }

    bool used_jni = render_loading_hud_jni(title, subtitle, elapsed_sec, &hud_rgba_buf_);
    if (!used_jni) {
        used_jni = render_boot_hud_jni(title + "  " + subtitle, 50, elapsed_sec, &hud_rgba_buf_);
    }
    if (!used_jni) {
        render_boot_hud_fallback((elapsed_sec * 15) % 100, &hud_rgba_buf_);
    }

    XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t img_idx = 0;
    if (XR_FAILED(xrAcquireSwapchainImage(hud_swapchain_.handle, &acq, &img_idx))) {
        return loading_hud_uploaded_;
    }
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 100000000LL;
    XrResult wait_xr = xrWaitSwapchainImage(hud_swapchain_.handle, &wi);
    bool up_ok = false;
    if (wait_xr == XR_SUCCESS) {
        up_ok = compositor_.upload_rgba_to_image(
            hud_rgba_buf_.data(), kHudWidth, kHudHeight, hud_swapchain_.images[img_idx].image);
    } else {
        XLOGW("xrWaitSwapchainImage(loading_hud) returned %d; skipping upload", wait_xr);
    }

    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    XrResult rel_xr = xrReleaseSwapchainImage(hud_swapchain_.handle, &ri);
    if (XR_FAILED(rel_xr)) {
        XLOGW("xrReleaseSwapchainImage(loading_hud) failed: %d", rel_xr);
    }

    if (up_ok) {
        loading_hud_uploaded_ = true;
        last_loading_hud_refresh_ns_ = now_ns;
    }
    return loading_hud_uploaded_;
}

void XrSessionHost::apply_recenter_locked(pico_xr_shm_t *shm,
                                          const pico_recenter_xform_t &xf,
                                          const char *reason) {
    recenter_xf_ = xf;
    /* hand_hist_ stores raw app_space_ poses prior to recenter_xf_, so no reset needed.
     * Invalidate VR-TAA history because virtual scene yaw rotates relative to physical STAGE. */
    taa_hist_valid_[0] = false;
    taa_hist_valid_[1] = false;
    recenter_seq_++;
    if (shm) {
        pico_atomic_store_u32(&shm->recenter_seq, recenter_seq_);
    }
    boot_quad_needs_anchor_ = true;
    if (loading_transition_active_) {
        loading_quad_needs_anchor_ = true;
    }
    XLOGI("S4_RECENTER seq=%u yaw_deg=%.1f ox=%.3f oz=%.3f reason=%s",
          recenter_seq_,
          recenter_xf_.yaw_rad * 57.2957795f,
          recenter_xf_.origin_x,
          recenter_xf_.origin_z,
          reason);
}

void XrSessionHost::check_and_update_recenter(pico_xr_shm_t *shm,
                                              XrTime display_time,
                                              const XrSpaceLocation &hmd_loc) {
    if (!is_session_focused()) return;

    const XrSpaceLocationFlags kValidMask =
        XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    const XrSpaceLocationFlags kTrackedMask =
        kValidMask | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT |
        XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
    const bool hmd_valid = (hmd_loc.locationFlags & kValidMask) == kValidMask;
    const bool hmd_tracked = (hmd_loc.locationFlags & kTrackedMask) == kTrackedMask;

    /* Locate LOCAL inside app_space_ (STAGE) to detect silent PICO OS 6 worldspace recenters */
    XrSpaceLocation local_loc{XR_TYPE_SPACE_LOCATION};
    bool local_valid = false;
    float cur_local_yaw = 0.0f;
    float cur_local_x = 0.0f;
    float cur_local_z = 0.0f;
    if (local_space_ != XR_NULL_HANDLE &&
        XR_SUCCEEDED(xrLocateSpace(local_space_, app_space_, display_time, &local_loc)) &&
        (local_loc.locationFlags & kValidMask) == kValidMask) {
        local_valid = true;
        pico_quat_t lq = {local_loc.pose.orientation.x, local_loc.pose.orientation.y,
                          local_loc.pose.orientation.z, local_loc.pose.orientation.w};
        cur_local_yaw = pico_quat_horizontal_yaw(lq);
        cur_local_x = local_loc.pose.position.x;
        cur_local_z = local_loc.pose.position.z;
    }

    /* Trigger (a): First valid tracked HMD pose after entering FOCUSED (boot front-align) */
    if (!boot_recentered_) {
        if (!hmd_tracked) return;
        pico_vec3_t hp = {hmd_loc.pose.position.x, hmd_loc.pose.position.y, hmd_loc.pose.position.z};
        pico_quat_t hq = {hmd_loc.pose.orientation.x, hmd_loc.pose.orientation.y,
                          hmd_loc.pose.orientation.z, hmd_loc.pose.orientation.w};
        boot_recentered_ = true;
        pending_ref_space_recenter_ = false;
        pending_recenter_wait_frames_ = 0;
        if (local_valid) {
            prev_local_yaw_rad_ = cur_local_yaw;
            prev_local_x_ = cur_local_x;
            prev_local_z_ = cur_local_z;
            has_prev_local_in_stage_ = true;
        } else {
            has_prev_local_in_stage_ = false;
        }
        recenter_local_cooldown_frames_ = 8;
        apply_recenter_locked(shm, pico_recenter_from_pose(hp, hq), "boot_front_align");
        return;
    }

    /* Trigger (b): XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING */
    if (pending_ref_space_recenter_) {
        pending_recenter_wait_frames_++;
        bool time_ready = (pending_recenter_time_ <= 0) ||
                          (display_time >= pending_recenter_time_) ||
                          (pending_recenter_wait_frames_ >= 6);
        if (time_ready && (hmd_valid || local_valid)) {
            const XrPosef &src_pose = hmd_valid ? hmd_loc.pose : local_loc.pose;
            pico_vec3_t sp = {src_pose.position.x, src_pose.position.y, src_pose.position.z};
            pico_quat_t sq = {src_pose.orientation.x, src_pose.orientation.y,
                              src_pose.orientation.z, src_pose.orientation.w};
            if (local_valid) {
                prev_local_yaw_rad_ = cur_local_yaw;
                prev_local_x_ = cur_local_x;
                prev_local_z_ = cur_local_z;
                has_prev_local_in_stage_ = true;
            } else {
                has_prev_local_in_stage_ = false;
            }
            /* Prevent trigger (c) local_space_delta from double-firing while LOCAL settles */
            recenter_local_cooldown_frames_ = 8;
            pending_ref_space_recenter_ = false;
            pending_recenter_wait_frames_ = 0;
            apply_recenter_locked(shm, pico_recenter_from_pose(sp, sq), "ref_space_change_pending");
            return;
        }
    }

    /* Trigger (c): Live LOCAL-in-STAGE delta check (catches PICO Home long-press even
     * if PICO OS 6 runtime emits no REFERENCE_SPACE_CHANGE_PENDING event) */
    if (local_valid) {
        if (recenter_local_cooldown_frames_ > 0) {
            recenter_local_cooldown_frames_--;
            prev_local_yaw_rad_ = cur_local_yaw;
            prev_local_x_ = cur_local_x;
            prev_local_z_ = cur_local_z;
            has_prev_local_in_stage_ = true;
        } else if (!has_prev_local_in_stage_) {
            prev_local_yaw_rad_ = cur_local_yaw;
            prev_local_x_ = cur_local_x;
            prev_local_z_ = cur_local_z;
            has_prev_local_in_stage_ = true;
        } else {
            float dyaw = std::fabs(pico_wrap_angle_pi(cur_local_yaw - prev_local_yaw_rad_));
            float dxz = std::hypot(cur_local_x - prev_local_x_, cur_local_z - prev_local_z_);
            if (dyaw > 0.025f || dxz > 0.03f) {
                prev_local_yaw_rad_ = cur_local_yaw;
                prev_local_x_ = cur_local_x;
                prev_local_z_ = cur_local_z;
                recenter_local_cooldown_frames_ = 8;
                pico_vec3_t lp = {local_loc.pose.position.x, local_loc.pose.position.y,
                                  local_loc.pose.position.z};
                pico_quat_t lq = {local_loc.pose.orientation.x, local_loc.pose.orientation.y,
                                  local_loc.pose.orientation.z, local_loc.pose.orientation.w};
                pending_ref_space_recenter_ = false;
                pending_recenter_wait_frames_ = 0;
                apply_recenter_locked(shm, pico_recenter_from_pose(lp, lq), "local_space_delta");
            }
        }
    }
}

void XrSessionHost::log_active_interaction_profiles(const char *reason) {
    if (instance_ == XR_NULL_HANDLE || session_ == XR_NULL_HANDLE) return;
    const char *hand_names[PICO_HAND_COUNT] = {"/user/hand/left", "/user/hand/right"};
    for (int h = 0; h < PICO_HAND_COUNT; ++h) {
        if (hand_paths_[h] == XR_NULL_PATH) continue;
        XrInteractionProfileState st{XR_TYPE_INTERACTION_PROFILE_STATE};
        XrResult r = xrGetCurrentInteractionProfile(session_, hand_paths_[h], &st);
        if (XR_SUCCEEDED(r)) {
            if (st.interactionProfile != XR_NULL_PATH) {
                char buf[256] = {};
                uint32_t out_len = 0;
                if (XR_SUCCEEDED(xrPathToString(instance_, st.interactionProfile,
                                                sizeof(buf), &out_len, buf))) {
                    XLOGI("Active interaction profile (%s) %s -> %s",
                          reason, hand_names[h], buf);
                } else {
                    XLOGI("Active interaction profile (%s) %s -> path=%llu",
                          reason, hand_names[h], (unsigned long long)st.interactionProfile);
                }
            } else {
                XLOGI("Active interaction profile (%s) %s -> XR_NULL_PATH",
                      reason, hand_names[h]);
            }
        } else {
            XLOGW("xrGetCurrentInteractionProfile(%s, %s) failed: %d",
                  reason, hand_names[h], r);
        }
    }
}

void XrSessionHost::poll_events(bool *out_exit_requested) {
    if (out_exit_requested) *out_exit_requested = false;
    if (instance_ == XR_NULL_HANDLE) return;

    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(instance_, &ev) == XR_SUCCESS) {
        switch (ev.type) {
            case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
                const auto *sc = reinterpret_cast<const XrEventDataSessionStateChanged *>(&ev);
                session_state_ = sc->state;
                XLOGI("OpenXR session state -> %d", (int)session_state_);
                if (session_state_ == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                    bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    if (XR_SUCCEEDED(xrBeginSession(session_, &bi))) {
                        session_running_ = true;
                        XLOGI("xrBeginSession succeeded");
                        if (refresh_rate_enabled_) {
                            PFN_xrRequestDisplayRefreshRateFB pfn_req_rr = nullptr;
                            PFN_xrGetDisplayRefreshRateFB pfn_get_rr = nullptr;
                            xrGetInstanceProcAddr(instance_, "xrRequestDisplayRefreshRateFB",
                                                  reinterpret_cast<PFN_xrVoidFunction *>(&pfn_req_rr));
                            xrGetInstanceProcAddr(instance_, "xrGetDisplayRefreshRateFB",
                                                  reinterpret_cast<PFN_xrVoidFunction *>(&pfn_get_rr));
                            XrResult rr_res = XR_ERROR_FUNCTION_UNSUPPORTED;
                            if (pfn_req_rr) rr_res = pfn_req_rr(session_, target_refresh_hz_);
                            float hw_cur = active_refresh_rate_;
                            if (pfn_get_rr) {
                                float q = active_refresh_rate_;
                                if (XR_SUCCEEDED(pfn_get_rr(session_, &q)) && q > 1.0f) {
                                    hw_cur = q;
                                }
                            }
                            if (XR_SUCCEEDED(rr_res)) {
                                active_refresh_rate_ = target_refresh_hz_;
                            } else {
                                active_refresh_rate_ = hw_cur;
                            }
                            XLOGI("Post-begin display refresh rate (effective): %.2f Hz (hw_current=%.2f Hz, requested=%.1f Hz)",
                                  active_refresh_rate_, hw_cur, target_refresh_hz_);
                        }
                    }
                } else if (session_state_ == XR_SESSION_STATE_FOCUSED) {
                    if (!logged_focused_profiles_) {
                        logged_focused_profiles_ = true;
                        log_active_interaction_profiles("session_focused");
                    }
                } else if (session_state_ == XR_SESSION_STATE_STOPPING) {
                    session_running_ = false;
                    taa_hist_valid_[0] = false;
                    taa_hist_valid_[1] = false;
                    xrEndSession(session_);
                } else if (session_state_ == XR_SESSION_STATE_EXITING ||
                           session_state_ == XR_SESSION_STATE_LOSS_PENDING) {
                    session_running_ = false;
                    taa_hist_valid_[0] = false;
                    taa_hist_valid_[1] = false;
                    if (out_exit_requested) *out_exit_requested = true;
                }
                break;
            }
            case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING: {
                const auto *rc =
                    reinterpret_cast<const XrEventDataReferenceSpaceChangePending *>(&ev);
                XLOGI("OpenXR REFERENCE_SPACE_CHANGE_PENDING space=%d changeTime=%lld poseValid=%d",
                      (int)rc->referenceSpaceType, (long long)rc->changeTime, (int)rc->poseValid);
                pending_ref_space_recenter_ = true;
                pending_recenter_time_ = rc->changeTime;
                pending_recenter_wait_frames_ = 0;
                break;
            }
            case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED: {
                log_active_interaction_profiles("event_changed");
                break;
            }
            case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB: {
                const auto *rc = reinterpret_cast<const XrEventDataDisplayRefreshRateChangedFB *>(&ev);
                if (std::fabs(rc->toDisplayRefreshRate - target_refresh_hz_) < 1.5f) {
                    active_refresh_rate_ = rc->toDisplayRefreshRate;
                }
                XLOGI("Display refresh rate changed: %.2f -> %.2f Hz (effective=%.2f Hz)",
                      rc->fromDisplayRefreshRate, rc->toDisplayRefreshRate, active_refresh_rate_);
                break;
            }
            case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
                if (out_exit_requested) *out_exit_requested = true;
                break;
            default:
                break;
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

void XrSessionHost::sample_inputs(XrTime predicted_time, pico_frame_state_t *out_fs) {
    if (action_set_ != XR_NULL_HANDLE && session_state_ == XR_SESSION_STATE_FOCUSED) {
        XrActiveActionSet active{action_set_, XR_NULL_PATH};
        XrActionsSyncInfo sync_info{XR_TYPE_ACTIONS_SYNC_INFO};
        sync_info.countActiveActionSets = 1;
        sync_info.activeActionSets = &active;
        xrSyncActions(session_, &sync_info);
    }

    auto read_bool = [&](XrAction act, XrPath sub) -> bool {
        if (act == XR_NULL_HANDLE) return false;
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = act;
        gi.subactionPath = sub;
        XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
        if (XR_SUCCEEDED(xrGetActionStateBoolean(session_, &gi, &st)) && st.isActive) {
            return st.currentState == XR_TRUE;
        }
        return false;
    };

    auto read_float = [&](XrAction act, XrPath sub) -> float {
        if (act == XR_NULL_HANDLE) return 0.0f;
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = act;
        gi.subactionPath = sub;
        XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
        if (XR_SUCCEEDED(xrGetActionStateFloat(session_, &gi, &st)) && st.isActive) {
            return st.currentState;
        }
        return 0.0f;
    };

    for (int h = 0; h < PICO_HAND_COUNT; ++h) {
        pico_hand_state_t &hs = out_fs->hands[h];
        std::memset(&hs, 0, sizeof(hs));

        XrSpaceVelocity gvel{XR_TYPE_SPACE_VELOCITY};
        XrSpaceLocation gloc{XR_TYPE_SPACE_LOCATION};
        gloc.next = &gvel;
        if (grip_spaces_[h] != XR_NULL_HANDLE &&
            XR_SUCCEEDED(xrLocateSpace(grip_spaces_[h], app_space_, predicted_time, &gloc))) {
            uint32_t rt_vflags = static_cast<uint32_t>(gvel.velocityFlags);
            pico_pose_t raw_grip = xr_loc_to_pico_pose(gloc, &gvel);
            hs.connected = (raw_grip.flags & PICO_POSE_POSITION_VALID) ? 1u : 0u;
            /* Feed clean-room independent per-hand pose/velocity history queue in raw STAGE
             * space before applying horizontal recenter, avoiding recenter velocity spikes */
            pico_pose_history_push(&hand_hist_[h], predicted_time, &raw_grip);
            pico_pose_history_estimate_velocity(&hand_hist_[h],
                                                &raw_grip.linear_velocity,
                                                &raw_grip.angular_velocity);
            if (hs.connected) {
                raw_grip.flags |= PICO_POSE_LINEAR_VEL_VALID | PICO_POSE_ANGULAR_VEL_VALID;
            }
            hs.grip_pose = pico_recenter_apply_pose(&recenter_xf_, &raw_grip);

            float lin_sq = hs.grip_pose.linear_velocity.x * hs.grip_pose.linear_velocity.x +
                           hs.grip_pose.linear_velocity.y * hs.grip_pose.linear_velocity.y +
                           hs.grip_pose.linear_velocity.z * hs.grip_pose.linear_velocity.z;
            float ang_sq = hs.grip_pose.angular_velocity.x * hs.grip_pose.angular_velocity.x +
                           hs.grip_pose.angular_velocity.y * hs.grip_pose.angular_velocity.y +
                           hs.grip_pose.angular_velocity.z * hs.grip_pose.angular_velocity.z;
            if (lin_sq > 0.25f || ang_sq > 4.0f) {
                int64_t now_ns = pico_now_ns();
                if (now_ns - last_ctrl_vel_log_ns_ >= 5000000000LL) {
                    last_ctrl_vel_log_ns_ = now_ns;
                    XLOGI("S4_CTRL_VEL hand=%d conn=%u rt_vflags=0x%x pos=(%.3f,%.3f,%.3f) lin=(%.2f,%.2f,%.2f) ang=(%.2f,%.2f,%.2f)",
                          h, hs.connected, rt_vflags,
                          raw_grip.position.x,
                          raw_grip.position.y,
                          raw_grip.position.z,
                          hs.grip_pose.linear_velocity.x,
                          hs.grip_pose.linear_velocity.y,
                          hs.grip_pose.linear_velocity.z,
                          hs.grip_pose.angular_velocity.x,
                          hs.grip_pose.angular_velocity.y,
                          hs.grip_pose.angular_velocity.z);
                }
            }
        }

        XrSpaceVelocity avel{XR_TYPE_SPACE_VELOCITY};
        XrSpaceLocation aloc{XR_TYPE_SPACE_LOCATION};
        aloc.next = &avel;
        if (aim_spaces_[h] != XR_NULL_HANDLE &&
            XR_SUCCEEDED(xrLocateSpace(aim_spaces_[h], app_space_, predicted_time, &aloc))) {
            pico_pose_t raw_aim = xr_loc_to_pico_pose(aloc, &avel);
            hs.aim_pose = pico_recenter_apply_pose(&recenter_xf_, &raw_aim);
            /* Opus L1: True rigid-body lever-arm kinematics in recentered world space:
             *   v_aim = v_grip + omega_grip x (p_aim - p_grip), w_aim = w_grip. */
            if ((hs.grip_pose.flags & PICO_POSE_POSITION_VALID) &&
                (hs.aim_pose.flags & PICO_POSE_POSITION_VALID)) {
                hs.aim_pose.linear_velocity = pico_lever_arm_velocity(
                    hs.grip_pose.position,
                    hs.grip_pose.linear_velocity,
                    hs.grip_pose.angular_velocity,
                    hs.aim_pose.position);
            } else {
                hs.aim_pose.linear_velocity = hs.grip_pose.linear_velocity;
            }
            hs.aim_pose.angular_velocity = hs.grip_pose.angular_velocity;
            hs.aim_pose.flags |=
                (hs.grip_pose.flags & (PICO_POSE_LINEAR_VEL_VALID | PICO_POSE_ANGULAR_VEL_VALID));

            /* Log grip -> aim relative orientation delta once on first valid controller connection */
            const uint32_t pose_valid_mask = PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID;
            if (!logged_grip_aim_delta_[h] &&
                (hs.grip_pose.flags & pose_valid_mask) == pose_valid_mask &&
                (hs.aim_pose.flags & pose_valid_mask) == pose_valid_mask) {
                logged_grip_aim_delta_[h] = true;
                const pico_quat_t &qg = hs.grip_pose.orientation;
                const pico_quat_t &qa = hs.aim_pose.orientation;
                /* q_rel = conj(q_grip) * q_aim */
                pico_quat_t qg_inv = {-qg.x, -qg.y, -qg.z, qg.w};
                pico_quat_t qr = {
                    qg_inv.w * qa.x + qg_inv.x * qa.w + qg_inv.y * qa.z - qg_inv.z * qa.y,
                    qg_inv.w * qa.y - qg_inv.x * qa.z + qg_inv.y * qa.w + qg_inv.z * qa.x,
                    qg_inv.w * qa.z + qg_inv.x * qa.y - qg_inv.y * qa.x + qg_inv.z * qa.w,
                    qg_inv.w * qa.w - qg_inv.x * qa.x - qg_inv.y * qa.y - qg_inv.z * qa.z
                };
                float qnorm = std::sqrt(qr.x * qr.x + qr.y * qr.y + qr.z * qr.z + qr.w * qr.w);
                if (qnorm > 1e-6f) {
                    qr.x /= qnorm; qr.y /= qnorm; qr.z /= qnorm; qr.w /= qnorm;
                }
                const float rad2deg = 57.2957795f;
                float sinp = 2.0f * (qr.w * qr.x - qr.y * qr.z);
                float pitch_deg = std::asin(std::max(-1.0f, std::min(1.0f, sinp))) * rad2deg;
                float yaw_deg = std::atan2(2.0f * (qr.w * qr.y + qr.x * qr.z),
                                           1.0f - 2.0f * (qr.x * qr.x + qr.y * qr.y)) * rad2deg;
                float roll_deg = std::atan2(2.0f * (qr.w * qr.z + qr.x * qr.y),
                                            1.0f - 2.0f * (qr.x * qr.x + qr.z * qr.z)) * rad2deg;
                float angle_deg = 2.0f * std::acos(std::min(1.0f, std::fabs(qr.w))) * rad2deg;
                float dx = hs.aim_pose.position.x - hs.grip_pose.position.x;
                float dy = hs.aim_pose.position.y - hs.grip_pose.position.y;
                float dz = hs.aim_pose.position.z - hs.grip_pose.position.z;
                XLOGI("S4_CTRL_GRIP_AIM_DELTA hand=%d q_rel=(%.4f,%.4f,%.4f,%.4f) "
                      "dpos_world=(%.4f,%.4f,%.4f) pitch_deg=%.2f yaw_deg=%.2f roll_deg=%.2f angle_deg=%.2f",
                      h, qr.x, qr.y, qr.z, qr.w, dx, dy, dz,
                      pitch_deg, yaw_deg, roll_deg, angle_deg);
            }
        }

        hs.trigger = read_float(trigger_val_action_, hand_paths_[h]);
        hs.grip = read_float(grip_val_action_, hand_paths_[h]);
        hs.thumbstick_x = read_float(stick_x_action_, hand_paths_[h]);
        hs.thumbstick_y = read_float(stick_y_action_, hand_paths_[h]);

        uint32_t btns = 0;
        if (read_bool(btn_ax_action_, hand_paths_[h])) btns |= PICO_BTN_A_OR_X;
        if (read_bool(btn_by_action_, hand_paths_[h])) btns |= PICO_BTN_B_OR_Y;
        if (read_bool(stick_click_action_, hand_paths_[h])) btns |= PICO_BTN_THUMBSTICK;
        if (read_bool(btn_menu_action_, hand_paths_[h])) btns |= PICO_BTN_MENU;

        /* Schmitt-trigger hysteresis aligned with xrizer (0.70/0.55 trigger, 0.55/0.38 grip) */
        if (hs.trigger >= 0.70f) trig_click_latched_[h] = true;
        else if (hs.trigger <= 0.55f) trig_click_latched_[h] = false;
        if (trig_click_latched_[h]) btns |= PICO_BTN_TRIGGER_CLICK;

        if (hs.grip >= 0.55f) grip_click_latched_[h] = true;
        else if (hs.grip <= 0.38f) grip_click_latched_[h] = false;
        if (grip_click_latched_[h]) btns |= PICO_BTN_GRIP_CLICK;

        if (read_bool(btn_ax_touch_action_, hand_paths_[h])) btns |= PICO_TOUCH_A_OR_X;
        if (read_bool(btn_by_touch_action_, hand_paths_[h])) btns |= PICO_TOUCH_B_OR_Y;
        if (read_bool(stick_touch_action_, hand_paths_[h]) ||
            std::hypot(hs.thumbstick_x, hs.thumbstick_y) > 0.15f) {
            btns |= PICO_TOUCH_THUMBSTICK;
        }
        if (read_bool(trigger_touch_action_, hand_paths_[h])) btns |= PICO_TOUCH_TRIGGER;
        hs.buttons = btns;

        /* Automated controller test-injection hook (0 overhead when files/test_input_script absent) */
        if (!test_input_entries_.empty() && first_guest_frame_ns_ > 0) {
            int64_t t_ms = (pico_now_ns() - first_guest_frame_ns_) / 1000000LL;
            int active_idx = -1;
            for (size_t i = 0; i < test_input_entries_.size(); ++i) {
                const auto &e = test_input_entries_[i];
                if (e.hand == h && t_ms >= e.t_start_ms && t_ms <= e.t_end_ms) {
                    active_idx = static_cast<int>(i);
                    break;
                }
            }
            if (active_idx >= 0) {
                const auto &e = test_input_entries_[static_cast<size_t>(active_idx)];
                hs.connected = 1u;
                hs.buttons = e.buttons;
                hs.trigger = e.trigger;
                hs.grip = e.grip;
                hs.thumbstick_x = e.stick_x;
                hs.thumbstick_y = e.stick_y;
                if ((hs.grip_pose.flags & PICO_POSE_POSITION_VALID) == 0) {
                    hs.grip_pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
                    hs.grip_pose.position = {(h == 0) ? -0.25f : 0.25f, 1.15f, -0.35f};
                    hs.aim_pose.orientation = hs.grip_pose.orientation;
                    hs.aim_pose.position = hs.grip_pose.position;
                }
                hs.grip_pose.linear_velocity = {e.lin_vx, e.lin_vy, e.lin_vz};
                hs.grip_pose.angular_velocity = {e.ang_wx, e.ang_wy, e.ang_wz};
                hs.grip_pose.flags |= PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID |
                                      PICO_POSE_LINEAR_VEL_VALID | PICO_POSE_ANGULAR_VEL_VALID;
                hs.aim_pose.linear_velocity = hs.grip_pose.linear_velocity;
                hs.aim_pose.angular_velocity = hs.grip_pose.angular_velocity;
                hs.aim_pose.flags |= PICO_POSE_POSITION_VALID | PICO_POSE_ORIENTATION_VALID |
                                     PICO_POSE_LINEAR_VEL_VALID | PICO_POSE_ANGULAR_VEL_VALID;
                btns = hs.buttons;
                if (active_idx != last_inject_idx_[h]) {
                    last_inject_idx_[h] = active_idx;
                    XLOGI("S4_TEST_INJECT idx=%d hand=%d btn=0x%x trig=%.2f grip=%.2f stick=(%.2f,%.2f)",
                          active_idx, e.hand, e.buttons, e.trigger, e.grip, e.stick_x, e.stick_y);
                    float lin_sq = e.lin_vx * e.lin_vx + e.lin_vy * e.lin_vy + e.lin_vz * e.lin_vz;
                    float ang_sq = e.ang_wx * e.ang_wx + e.ang_wy * e.ang_wy + e.ang_wz * e.ang_wz;
                    if (lin_sq > 0.25f || ang_sq > 4.0f) {
                        XLOGI("S4_CTRL_VEL hand=%d conn=%u rt_vflags=0x3 pos=(%.3f,%.3f,%.3f) lin=(%.2f,%.2f,%.2f) ang=(%.2f,%.2f,%.2f)",
                              h, hs.connected,
                              hs.grip_pose.position.x,
                              hs.grip_pose.position.y,
                              hs.grip_pose.position.z,
                              hs.grip_pose.linear_velocity.x,
                              hs.grip_pose.linear_velocity.y,
                              hs.grip_pose.linear_velocity.z,
                              hs.grip_pose.angular_velocity.x,
                              hs.grip_pose.angular_velocity.y,
                              hs.grip_pose.angular_velocity.z);
                    }
                }
            } else {
                last_inject_idx_[h] = -1;
            }
        }

        pico_synthesize_hand_skeleton(h, btns, hs.trigger, hs.grip,
                                      hs.thumbstick_x, hs.thumbstick_y,
                                      hs.finger_curl, hs.finger_splay, hs.bones);
    }

    /* Sample XR_EXT_eye_gaze_interaction in VIEW space -> per-eye NDC */
    std::memset(&out_fs->gaze, 0, sizeof(out_fs->gaze));
    if (qa_harness_enabled_ && qa_frozen_valid_) {
        /* Step 0 QA harness: deterministic synthetic eye gaze in VIEW space */
        const float kDeg2Rad = 3.14159265358979323846f / 180.0f;
        float hy = 0.5f * (-qa_gaze_yaw_deg_ * kDeg2Rad);
        float hp = 0.5f * (qa_gaze_pitch_deg_ * kDeg2Rad);
        pico_quat_t qy = {0.0f, std::sin(hy), 0.0f, std::cos(hy)};
        pico_quat_t qp = {std::sin(hp), 0.0f, 0.0f, std::cos(hp)};
        out_fs->gaze.gaze_pose_view_space.orientation = pico_quat_normalize(pico_quat_mul(qy, qp));
        out_fs->gaze.gaze_pose_view_space.flags =
            PICO_POSE_ORIENTATION_VALID | PICO_POSE_ORIENTATION_TRACKED;
        int ok0 = pico_project_gaze_to_eye_ndc_vergence(&out_fs->gaze.gaze_pose_view_space,
                                                        &out_fs->views[0].fov, -0.032f,
                                                        gaze_vergence_diopters_,
                                                        &out_fs->gaze.ndc_x[0],
                                                        &out_fs->gaze.ndc_y[0]);
        int ok1 = pico_project_gaze_to_eye_ndc_vergence(&out_fs->gaze.gaze_pose_view_space,
                                                        &out_fs->views[1].fov, +0.032f,
                                                        gaze_vergence_diopters_,
                                                        &out_fs->gaze.ndc_x[1],
                                                        &out_fs->gaze.ndc_y[1]);
        if (ok0 && ok1) {
            out_fs->gaze.valid = 1;
            out_fs->gaze.tracked = 1;
            out_fs->gaze.confidence = 1.0f;
            out_fs->gaze.sample_time_ns = predicted_time;
        }
    } else if (eye_gaze_supported_ && gaze_space_ != XR_NULL_HANDLE && gaze_action_ != XR_NULL_HANDLE) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = gaze_action_;
        XrActionStatePose gaze_pose_state{XR_TYPE_ACTION_STATE_POSE};
        bool action_active = true;
        if (XR_SUCCEEDED(xrGetActionStatePose(session_, &gi, &gaze_pose_state))) {
            action_active = (gaze_pose_state.isActive == XR_TRUE);
        }
        XrEyeGazeSampleTimeEXT gaze_sample{XR_TYPE_EYE_GAZE_SAMPLE_TIME_EXT};
        XrSpaceLocation gaze_loc{XR_TYPE_SPACE_LOCATION};
        gaze_loc.next = &gaze_sample;
        if (action_active &&
            XR_SUCCEEDED(xrLocateSpace(gaze_space_, view_space_, predicted_time, &gaze_loc)) &&
            (gaze_loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
            pico_pose_t gaze_pose = xr_loc_to_pico_pose(gaze_loc, nullptr);
            pico_quat_t raw_q = pico_quat_normalize(gaze_pose.orientation);
            if (gaze_deadband_deg_ > 0.01f) {
                if (!gaze_filter_has_state_) {
                    gaze_filtered_ori_ = raw_q;
                    gaze_filter_has_state_ = true;
                } else {
                    float dot = raw_q.x * gaze_filtered_ori_.x + raw_q.y * gaze_filtered_ori_.y +
                                raw_q.z * gaze_filtered_ori_.z + raw_q.w * gaze_filtered_ori_.w;
                    if (dot < 0.0f) {
                        raw_q = {-raw_q.x, -raw_q.y, -raw_q.z, -raw_q.w};
                        dot = -dot;
                    }
                    dot = std::max(-1.0f, std::min(1.0f, dot));
                    float ang_deg = 2.0f * std::acos(dot) * (180.0f / 3.14159265358979323846f);
                    double dt_s = (gaze_last_sample_ns_ > 0 && predicted_time > gaze_last_sample_ns_)
                                      ? static_cast<double>(predicted_time - gaze_last_sample_ns_) / 1e9
                                      : (1.0 / std::max(60.0f, active_refresh_rate_));
                    float deg_per_s = (dt_s > 1e-4) ? static_cast<float>(ang_deg / dt_s) : 0.0f;
                    if (deg_per_s >= 25.0f || ang_deg >= 2.5f * gaze_deadband_deg_) {
                        gaze_filtered_ori_ = raw_q; /* Ballistic saccade: zero-lag bypass */
                    } else if (ang_deg >= gaze_deadband_deg_) {
                        const float alpha = 0.25f;
                        pico_quat_t blended{
                            gaze_filtered_ori_.x + alpha * (raw_q.x - gaze_filtered_ori_.x),
                            gaze_filtered_ori_.y + alpha * (raw_q.y - gaze_filtered_ori_.y),
                            gaze_filtered_ori_.z + alpha * (raw_q.z - gaze_filtered_ori_.z),
                            gaze_filtered_ori_.w + alpha * (raw_q.w - gaze_filtered_ori_.w)};
                        gaze_filtered_ori_ = pico_quat_normalize(blended);
                    }
                }
                gaze_last_sample_ns_ = predicted_time;
                gaze_pose.orientation = gaze_filtered_ori_;
            }
            out_fs->gaze.gaze_pose_view_space = gaze_pose;
            int ok0 = pico_project_gaze_to_eye_ndc_vergence(&out_fs->gaze.gaze_pose_view_space,
                                                            &out_fs->views[0].fov, -0.032f,
                                                            gaze_vergence_diopters_,
                                                            &out_fs->gaze.ndc_x[0],
                                                            &out_fs->gaze.ndc_y[0]);
            int ok1 = pico_project_gaze_to_eye_ndc_vergence(&out_fs->gaze.gaze_pose_view_space,
                                                            &out_fs->views[1].fov, +0.032f,
                                                            gaze_vergence_diopters_,
                                                            &out_fs->gaze.ndc_x[1],
                                                            &out_fs->gaze.ndc_y[1]);
            if (ok0 && ok1) {
                out_fs->gaze.valid = 1;
                out_fs->gaze.tracked =
                    (gaze_loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT) ? 1u : 0u;
                out_fs->gaze.confidence = out_fs->gaze.tracked ? 1.0f : 0.5f;
                out_fs->gaze.sample_time_ns = gaze_sample.time;
                if (gaze_sample.time > 0 && predicted_time > gaze_sample.time &&
                    sess_gaze_age_ms_.size() < 50000) {
                    sess_gaze_age_ms_.push_back(
                        static_cast<double>(predicted_time - gaze_sample.time) / 1e6);
                }
            }
        }
    }
}

void XrSessionHost::apply_haptics(pico_xr_shm_t *shm) {
    if (!shm || haptic_action_ == XR_NULL_HANDLE) return;
    for (int h = 0; h < PICO_HAND_COUNT; ++h) {
        uint32_t seq = pico_atomic_load_u32(&shm->haptics[h].seq);
        if (seq != last_haptic_seq_[h]) {
            last_haptic_seq_[h] = seq;
            XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
            vib.amplitude = shm->haptics[h].amplitude;
            vib.frequency = shm->haptics[h].frequency_hz;
            vib.duration = shm->haptics[h].duration_ns > 0
                               ? shm->haptics[h].duration_ns
                               : XR_MIN_HAPTIC_DURATION;
            XrHapticActionInfo hai{XR_TYPE_HAPTIC_ACTION_INFO};
            hai.action = haptic_action_;
            hai.subactionPath = hand_paths_[h];
            xrApplyHapticFeedback(session_, &hai,
                                  reinterpret_cast<const XrHapticBaseHeader *>(&vib));
        }
    }
}

void XrSessionHost::write_late_pose_seqlock(pico_xr_shm_t *shm,
                                            int64_t sample_time_ns,
                                            int64_t predicted_display_time_ns,
                                            const pico_pose_t &hmd_pose,
                                            const pico_pose_t hand_grip[PICO_HAND_COUNT],
                                            const pico_pose_t hand_aim[PICO_HAND_COUNT],
                                            const uint32_t hand_connected[PICO_HAND_COUNT]) {
    if (!shm) return;
    uint32_t prev = pico_atomic_load_u32(&shm->late_pose.seq);
    uint32_t odd = (prev + 1u) | 1u;
    pico_atomic_store_u32(&shm->late_pose.seq, odd);
    std::atomic_thread_fence(std::memory_order_release);

    shm->late_pose.valid = 1u;
    shm->late_pose.sample_time_ns = sample_time_ns;
    shm->late_pose.predicted_display_time_ns = predicted_display_time_ns;
    shm->late_pose.hmd_pose = hmd_pose;
    for (int h = 0; h < PICO_HAND_COUNT; ++h) {
        shm->late_pose.hand_grip[h] = hand_grip[h];
        shm->late_pose.hand_aim[h] = hand_aim[h];
        shm->late_pose.hand_connected[h] = hand_connected[h];
    }

    pico_atomic_store_u32(&shm->late_pose.seq, odd + 1u);
}

void XrSessionHost::publish_late_pose_snapshot(pico_xr_shm_t *shm,
                                               XrTime predicted_display_time,
                                               const pico_frame_state_t *from_fs) {
    if (!shm) return;
    if (from_fs) {
        pico_pose_t grips[PICO_HAND_COUNT] = {
            from_fs->hands[PICO_HAND_LEFT].grip_pose,
            from_fs->hands[PICO_HAND_RIGHT].grip_pose};
        pico_pose_t aims[PICO_HAND_COUNT] = {
            from_fs->hands[PICO_HAND_LEFT].aim_pose,
            from_fs->hands[PICO_HAND_RIGHT].aim_pose};
        uint32_t conns[PICO_HAND_COUNT] = {
            from_fs->hands[PICO_HAND_LEFT].connected,
            from_fs->hands[PICO_HAND_RIGHT].connected};
        write_late_pose_seqlock(shm,
                                from_fs->host_wait_frame_done_ns,
                                from_fs->predicted_display_time_ns,
                                from_fs->hmd_pose,
                                grips, aims, conns);
        return;
    }

    /* Lightweight mid-frame xrLocateSpace refresh (<80 us CPU, 0 ms guest stall) */
    int64_t t_sample_ns = pico_now_ns();
    pico_pose_t hmd_pose{};
    XrSpaceVelocity hmd_vel{XR_TYPE_SPACE_VELOCITY};
    XrSpaceLocation hmd_loc{XR_TYPE_SPACE_LOCATION};
    hmd_loc.next = &hmd_vel;
    if (view_space_ != XR_NULL_HANDLE && app_space_ != XR_NULL_HANDLE &&
        XR_SUCCEEDED(xrLocateSpace(view_space_, app_space_, predicted_display_time, &hmd_loc))) {
        pico_pose_t raw_hmd = xr_loc_to_pico_pose(hmd_loc, &hmd_vel);
        hmd_pose = pico_recenter_apply_pose(&recenter_xf_, &raw_hmd);
    }

    pico_pose_t grips[PICO_HAND_COUNT]{};
    pico_pose_t aims[PICO_HAND_COUNT]{};
    uint32_t conns[PICO_HAND_COUNT]{0, 0};

    for (int h = 0; h < PICO_HAND_COUNT; ++h) {
        XrSpaceVelocity gvel{XR_TYPE_SPACE_VELOCITY};
        XrSpaceLocation gloc{XR_TYPE_SPACE_LOCATION};
        gloc.next = &gvel;
        if (grip_spaces_[h] != XR_NULL_HANDLE &&
            XR_SUCCEEDED(xrLocateSpace(grip_spaces_[h], app_space_, predicted_display_time, &gloc))) {
            pico_pose_t raw_grip = xr_loc_to_pico_pose(gloc, &gvel);
            conns[h] = (raw_grip.flags & PICO_POSE_POSITION_VALID) ? 1u : 0u;
            /* Reuse filtered velocity from 72 Hz pose history without double-pushing */
            pico_pose_history_estimate_velocity(&hand_hist_[h],
                                                &raw_grip.linear_velocity,
                                                &raw_grip.angular_velocity);
            if (conns[h]) {
                raw_grip.flags |= PICO_POSE_LINEAR_VEL_VALID | PICO_POSE_ANGULAR_VEL_VALID;
            }
            grips[h] = pico_recenter_apply_pose(&recenter_xf_, &raw_grip);
        }

        XrSpaceVelocity avel{XR_TYPE_SPACE_VELOCITY};
        XrSpaceLocation aloc{XR_TYPE_SPACE_LOCATION};
        aloc.next = &avel;
        if (aim_spaces_[h] != XR_NULL_HANDLE &&
            XR_SUCCEEDED(xrLocateSpace(aim_spaces_[h], app_space_, predicted_display_time, &aloc))) {
            pico_pose_t raw_aim = xr_loc_to_pico_pose(aloc, &avel);
            aims[h] = pico_recenter_apply_pose(&recenter_xf_, &raw_aim);
            if ((grips[h].flags & PICO_POSE_POSITION_VALID) &&
                (aims[h].flags & PICO_POSE_POSITION_VALID)) {
                aims[h].linear_velocity = pico_lever_arm_velocity(
                    grips[h].position,
                    grips[h].linear_velocity,
                    grips[h].angular_velocity,
                    aims[h].position);
            } else {
                aims[h].linear_velocity = grips[h].linear_velocity;
            }
            aims[h].angular_velocity = grips[h].angular_velocity;
            aims[h].flags |=
                (grips[h].flags & (PICO_POSE_LINEAR_VEL_VALID | PICO_POSE_ANGULAR_VEL_VALID));
        }
    }

    write_late_pose_seqlock(shm, t_sample_ns, predicted_display_time,
                            hmd_pose, grips, aims, conns);
}

void XrSessionHost::dump_stall_diagnostics(int64_t duration_ms) {
    const std::string diag_path = files_dir_.empty()
                                      ? std::string("/tmp/stall_diag.txt")
                                      : (files_dir_ + "/stall_diag.txt");
    const std::string tmp_path = diag_path + ".tmp";
    FILE *out = std::fopen(tmp_path.c_str(), "w");
    if (!out) {
        XLOGW("S4_STALL_DIAG_DUMPED failed to open %s (errno=%d)", tmp_path.c_str(), errno);
        return;
    }

    const uid_t my_uid = getuid();
    std::fprintf(out, "# PLyx submit_stall_300ms diagnostic dump\n");
    std::fprintf(out, "# duration_ms=%lld uid=%u host_pid=%d frame_seq=%llu guest_frames=%llu\n",
                 (long long)duration_ms,
                 static_cast<unsigned int>(my_uid),
                 static_cast<int>(getpid()),
                 (unsigned long long)frame_seq_,
                 (unsigned long long)guest_frames_);

    auto read_proc_file = [](const std::string &path) -> std::string {
        FILE *f = std::fopen(path.c_str(), "rb");
        if (!f) return "<unreadable>";
        char buf[1024] = {};
        size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
        std::fclose(f);
        for (size_t i = 0; i < n; ++i) {
            if (buf[i] == '\0' || buf[i] == '\n' || buf[i] == '\r') buf[i] = ' ';
        }
        std::string s(buf, n);
        while (!s.empty() && s.back() == ' ') s.pop_back();
        return s.empty() ? "<empty>" : s;
    };

    int matched_procs = 0;
    DIR *proc_dir = opendir("/proc");
    if (proc_dir) {
        struct dirent *de = nullptr;
        while ((de = readdir(proc_dir)) != nullptr) {
            const char *name = de->d_name;
            if (!name || !std::isdigit(static_cast<unsigned char>(name[0]))) continue;
            bool all_digits = true;
            for (const char *p = name; *p; ++p) {
                if (!std::isdigit(static_cast<unsigned char>(*p))) {
                    all_digits = false;
                    break;
                }
            }
            if (!all_digits) continue;

            std::string pdir = std::string("/proc/") + name;
            struct stat st{};
            if (stat(pdir.c_str(), &st) != 0 || st.st_uid != my_uid) continue;

            std::string comm = read_proc_file(pdir + "/comm");
            std::string cmdline = read_proc_file(pdir + "/cmdline");
            if (comm.find("hlvr") == std::string::npos &&
                cmdline.find("hlvr") == std::string::npos &&
                comm.find("libld_linux.so") == std::string::npos &&
                cmdline.find("libld_linux.so") == std::string::npos) {
                continue;
            }

            matched_procs++;
            std::fprintf(out, "\n=== PID %s comm=%s cmdline=%s ===\n",
                         name, comm.c_str(), cmdline.c_str());

            std::string task_path = pdir + "/task";
            DIR *tdir = opendir(task_path.c_str());
            if (tdir) {
                struct dirent *tde = nullptr;
                while ((tde = readdir(tdir)) != nullptr) {
                    const char *tname = tde->d_name;
                    if (!tname || !std::isdigit(static_cast<unsigned char>(tname[0]))) continue;
                    std::string tid_dir = task_path + "/" + tname;
                    std::string tcomm = read_proc_file(tid_dir + "/comm");
                    std::string twchan = read_proc_file(tid_dir + "/wchan");
                    std::string tstat = read_proc_file(tid_dir + "/stat");
                    std::fprintf(out, "  TID=%s comm=%s wchan=%s stat=%s\n",
                                 tname, tcomm.c_str(), twchan.c_str(), tstat.c_str());
                }
                closedir(tdir);
            }
        }
        closedir(proc_dir);
    }

    std::fclose(out);
    std::rename(tmp_path.c_str(), diag_path.c_str());
    XLOGW("S4_STALL_DIAG_DUMPED path=%s duration_ms=%lld matched_procs=%d",
          diag_path.c_str(), (long long)duration_ms, matched_procs);
}

void XrSessionHost::load_qa_visual_harness() {
    qa_harness_enabled_ = false;
    qa_anchor_frame_ = 0;
    qa_burst_frames_ = 0;
    qa_amp_yaw_deg_ = 0.12;
    qa_amp_pitch_deg_ = 0.09;
    qa_gaze_yaw_deg_ = 0.0f;
    qa_gaze_pitch_deg_ = 0.0f;
    qa_frozen_valid_ = false;
    qa_start_seq_ = 0;
    qa_captured_count_ = 0;
    qa_flushed_ = false;
    qa_ram_ring_.clear();
    qa_captured_meta_.clear();

    if (files_dir_.empty()) return;
#if !defined(PLYX_DEBUG_APK) || (PLYX_DEBUG_APK == 0)
    return; /* Release APKs never activate head-freezing QA capture harness */
#else
    std::string path = files_dir_ + "/qa_visual_harness";
    FILE *f = std::fopen(path.c_str(), "r");
    if (!f) return;

    char buf[256] = {};
    if (std::fgets(buf, sizeof(buf), f)) {
        unsigned long long anchor = 0;
        unsigned int burst = 0;
        double yaw_deg = 0.12;
        double pitch_deg = 0.09;
        float gaze_yaw = 0.0f;
        float gaze_pitch = 0.0f;
        int n = std::sscanf(buf, "%llu %u %lf %lf %f %f",
                            &anchor, &burst, &yaw_deg, &pitch_deg, &gaze_yaw, &gaze_pitch);
        if (n >= 2 && burst > 0) {
            qa_harness_enabled_ = true;
            qa_anchor_frame_ = static_cast<uint64_t>(anchor);
            qa_burst_frames_ = std::min<uint32_t>(burst, 32u);
            qa_amp_yaw_deg_ = std::max(0.0, std::min(5.0, yaw_deg));
            qa_amp_pitch_deg_ = std::max(0.0, std::min(5.0, pitch_deg));
            qa_gaze_yaw_deg_ = std::max(-35.0f, std::min(35.0f, gaze_yaw));
            qa_gaze_pitch_deg_ = std::max(-35.0f, std::min(35.0f, gaze_pitch));
            XLOGI("S4_QA_HARNESS enabled anchor=%llu burst=%u amp=(%.3f,%.3f)deg gaze=(%.1f,%.1f)deg",
                  (unsigned long long)qa_anchor_frame_, qa_burst_frames_,
                  qa_amp_yaw_deg_, qa_amp_pitch_deg_, qa_gaze_yaw_deg_, qa_gaze_pitch_deg_);
        }
    }
    std::fclose(f);
#endif
}

void XrSessionHost::flush_qa_burst_async() {
    if (qa_flushed_ || qa_captured_meta_.empty()) return;
    qa_flushed_ = true;

    std::string out_dir = files_dir_ + "/qa_burst";
    std::vector<uint8_t> ring = std::move(qa_ram_ring_);
    std::vector<QaCapturedFrameMeta> metas = std::move(qa_captured_meta_);
    uint32_t stride_w = eye_width_;
    uint32_t stride_h = eye_height_;
    float fov_l = qa_frozen_views_[0].fov.angleLeft;
    float fov_r = qa_frozen_views_[0].fov.angleRight;
    float fov_u = qa_frozen_views_[0].fov.angleUp;
    float fov_d = qa_frozen_views_[0].fov.angleDown;
    float vergence_d = gaze_vergence_diopters_;
    float refresh_hz = active_refresh_rate_;

    std::thread([out_dir, ring = std::move(ring), metas = std::move(metas),
                 stride_w, stride_h, fov_l, fov_r, fov_u, fov_d, vergence_d, refresh_hz]() {
        mkdir(out_dir.c_str(), 0755);
        const size_t slot_bytes = static_cast<size_t>(stride_w) * static_cast<size_t>(stride_h) * 4u;
        std::string manifest_tmp = out_dir + "/manifest.json.tmp";
        std::string manifest_path = out_dir + "/manifest.json";
        FILE *mf = std::fopen(manifest_tmp.c_str(), "w");
        if (mf) {
            std::fprintf(mf,
                "{\n"
                "  \"eye_width\": %u,\n"
                "  \"eye_height\": %u,\n"
                "  \"refresh_hz\": %.2f,\n"
                "  \"gaze_vergence_diopters\": %.3f,\n"
                "  \"fov\": {\"left\": %.6f, \"right\": %.6f, \"up\": %.6f, \"down\": %.6f},\n"
                "  \"frames\": [\n",
                stride_w, stride_h, refresh_hz, vergence_d, fov_l, fov_r, fov_u, fov_d);
        }
        for (size_t i = 0; i < metas.size(); ++i) {
            const auto &m = metas[i];
            size_t frame_bytes = static_cast<size_t>(m.width) * static_cast<size_t>(m.height) * 4u;
            size_t off = i * slot_bytes;
            char fname[64];
            std::snprintf(fname, sizeof(fname), "frame_%02zu.raw", i);
            std::string fpath = out_dir + "/" + fname;
            if (off + frame_bytes <= ring.size()) {
                FILE *rf = std::fopen(fpath.c_str(), "wb");
                if (rf) {
                    std::fwrite(ring.data() + off, 1, frame_bytes, rf);
                    std::fclose(rf);
                }
            }
            if (mf) {
                std::fprintf(mf,
                    "    {\"file\": \"%s\", \"frame_seq\": %llu, \"width\": %u, \"height\": %u, "
                    "\"guest_width\": %u, \"guest_height\": %u, "
                    "\"delta_yaw_rad\": %.9f, \"delta_pitch_rad\": %.9f, "
                    "\"gaze_ndc_x\": %.5f, \"gaze_ndc_y\": %.5f}%s\n",
                    fname, (unsigned long long)m.frame_seq, m.width, m.height,
                    m.guest_width > 0 ? m.guest_width : m.width,
                    m.guest_height > 0 ? m.guest_height : m.height,
                    m.delta_yaw_rad, m.delta_pitch_rad, m.gaze_ndc_x, m.gaze_ndc_y,
                    (i + 1 < metas.size()) ? "," : "");
            }
        }
        if (mf) {
            std::fprintf(mf, "  ]\n}\n");
            std::fclose(mf);
            std::rename(manifest_tmp.c_str(), manifest_path.c_str());
        }
        std::string done_path = out_dir + "/DONE";
        FILE *df = std::fopen(done_path.c_str(), "w");
        if (df) {
            std::fprintf(df, "%zu\n", metas.size());
            std::fclose(df);
        }
        XLOGI("S4_QA_BURST_FLUSHED count=%zu dir=%s", metas.size(), out_dir.c_str());
    }).detach();
}

void XrSessionHost::publish_frame_state(pico_xr_shm_t *shm, XrTime display_time,
                                        XrDuration display_period, int64_t t_pose_ns,
                                        XrView out_views[PICO_EYE_COUNT],
                                        bool *out_gaze_valid) {
    frame_seq_++;
    uint32_t seq32 = static_cast<uint32_t>(frame_seq_);

    /* Locate stereo views & HMD pose for the target predicted display time */
    XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
    vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    vli.displayTime = display_time;
    vli.space = app_space_;
    XrViewState view_state{XR_TYPE_VIEW_STATE};
    out_views[0] = {XR_TYPE_VIEW};
    out_views[1] = {XR_TYPE_VIEW};
    uint32_t view_count = PICO_EYE_COUNT;
    xrLocateViews(session_, &vli, &view_state, PICO_EYE_COUNT, &view_count, out_views);

    XrSpaceVelocity hmd_vel{XR_TYPE_SPACE_VELOCITY};
    XrSpaceLocation hmd_loc{XR_TYPE_SPACE_LOCATION};
    hmd_loc.next = &hmd_vel;
    xrLocateSpace(view_space_, app_space_, display_time, &hmd_loc);

    if ((hmd_loc.locationFlags &
         (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT)) ==
        (XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
        last_raw_hmd_pose_ = hmd_loc.pose;
        last_raw_hmd_valid_ = true;
    }

    /* P1: Check boot front-alignment, REFERENCE_SPACE_CHANGE_PENDING, and live LOCAL delta */
    check_and_update_recenter(shm, display_time, hmd_loc);

    /* Snapshot exact recenter_xf_ for this frame_seq_ so xrEndFrame can inverse-transform
     * render_views[e].pose back to raw app_space_ even if a recenter occurs mid-flight! */
    recenter_ring_[seq32 & PICO_RING_MASK] = {frame_seq_, recenter_seq_, recenter_xf_};

    /* D1 3-slot ownership invariant:
     *   - last_presented_slot_ is pinned by host for ATW repeat (NEVER recommended to guest).
     *   - During a timeout streak, in_flight_slot_ may still be written by guest, so hold
     *     recommended_slot fixed on the 3rd disjoint slot until a new frame arrives.
     *   - In steady state, advance past both last_recommended_slot_ and last_presented_slot_. */
    int32_t rec_slot = 0;
    if (last_presented_slot_ < 0) {
        rec_slot = (last_recommended_slot_ < 0) ? 0 : last_recommended_slot_;
    } else if (in_timeout_streak_) {
        int32_t third = 0;
        for (int32_t cand = 0; cand < PICO_SWAPCHAIN_SLOTS; ++cand) {
            if (cand != last_presented_slot_ && cand != in_flight_slot_) {
                third = cand;
                break;
            }
        }
        rec_slot = third;
    } else {
        int32_t base = (last_recommended_slot_ >= 0) ? last_recommended_slot_ : last_presented_slot_;
        rec_slot = (base + 1) % PICO_SWAPCHAIN_SLOTS;
        if (rec_slot == last_presented_slot_) {
            rec_slot = (rec_slot + 1) % PICO_SWAPCHAIN_SLOTS;
        }
    }
    last_recommended_slot_ = rec_slot;

    pico_frame_state_t local_fs{};
    local_fs.frame_seq = frame_seq_;
    local_fs.predicted_display_time_ns = display_time;
    local_fs.predicted_display_period_ns = display_period;
    local_fs.host_wait_frame_done_ns = t_pose_ns;
    local_fs.recommended_slot = static_cast<uint32_t>(rec_slot);
    local_fs.eye_width = eye_width_;
    local_fs.eye_height = eye_height_;
    local_fs.refresh_rate_hz_x100 = static_cast<uint32_t>(active_refresh_rate_ * 100.0f);
    local_fs.last_gpu_us = last_measured_gpu_us_;
    local_fs.host_flags = PICO_HOST_SESSION_RUNNING |
                          (is_session_focused() ? PICO_HOST_SESSION_FOCUSED : 0u) |
                          (eye_gaze_supported_ ? PICO_HOST_EYE_GAZE_SUPPORTED : 0u) |
                          (active_refresh_rate_ >= 71.5f && active_refresh_rate_ <= 72.5f
                               ? PICO_HOST_REFRESH_72HZ_ACTIVE : 0u);
    pico_pose_t raw_hmd = xr_loc_to_pico_pose(hmd_loc, &hmd_vel);

    /* Step 0: Optional deterministic QA pose freeze + pure-rotation micro-jitter */
    double qa_dyaw = 0.0;
    double qa_dpitch = 0.0;
    if (qa_harness_enabled_ && guest_frames_ >= qa_anchor_frame_) {
        if (!qa_frozen_valid_) {
            qa_frozen_valid_ = true;
            qa_start_seq_ = frame_seq_;
            qa_frozen_hmd_ = raw_hmd;
            qa_frozen_views_[0] = out_views[0];
            qa_frozen_views_[1] = out_views[1];
            const size_t need = static_cast<size_t>(qa_burst_frames_) *
                                static_cast<size_t>(eye_width_) *
                                static_cast<size_t>(eye_height_) * 4u;
            qa_ram_ring_.assign(need, 0u);
            qa_captured_meta_.clear();
            qa_captured_meta_.reserve(qa_burst_frames_);
            XLOGI("S4_QA_HARNESS frozen at frame_seq=%llu guest_frames=%llu ring_mb=%.1f",
                  (unsigned long long)frame_seq_, (unsigned long long)guest_frames_,
                  static_cast<double>(need) / (1024.0 * 1024.0));
        }
        const double kPi = 3.14159265358979323846;
        const double k = static_cast<double>(frame_seq_ - qa_start_seq_);
        qa_dyaw = (qa_amp_yaw_deg_ * kPi / 180.0) * std::sin(2.0 * kPi * k / 12.0);
        qa_dpitch = (qa_amp_pitch_deg_ * kPi / 180.0) * std::cos(2.0 * kPi * k / 16.0);
        pico_quat_t qy = {0.0f, static_cast<float>(std::sin(0.5 * qa_dyaw)), 0.0f,
                          static_cast<float>(std::cos(0.5 * qa_dyaw))};
        pico_quat_t qp = {static_cast<float>(std::sin(0.5 * qa_dpitch)), 0.0f, 0.0f,
                          static_cast<float>(std::cos(0.5 * qa_dpitch))};
        pico_quat_t q_delta = pico_quat_normalize(pico_quat_mul(qy, qp));

        raw_hmd = qa_frozen_hmd_;
        raw_hmd.orientation = pico_quat_normalize(pico_quat_mul(q_delta, qa_frozen_hmd_.orientation));
        raw_hmd.linear_velocity = {0.0f, 0.0f, 0.0f};
        raw_hmd.angular_velocity = {0.0f, 0.0f, 0.0f};
        for (int e = 0; e < PICO_EYE_COUNT; ++e) {
            out_views[e] = qa_frozen_views_[e];
            pico_quat_t eq = {qa_frozen_views_[e].pose.orientation.x,
                              qa_frozen_views_[e].pose.orientation.y,
                              qa_frozen_views_[e].pose.orientation.z,
                              qa_frozen_views_[e].pose.orientation.w};
            pico_quat_t neq = pico_quat_normalize(pico_quat_mul(q_delta, eq));
            out_views[e].pose.orientation = {neq.x, neq.y, neq.z, neq.w};
            pico_vec3_t rel = {
                qa_frozen_views_[e].pose.position.x - qa_frozen_hmd_.position.x,
                qa_frozen_views_[e].pose.position.y - qa_frozen_hmd_.position.y,
                qa_frozen_views_[e].pose.position.z - qa_frozen_hmd_.position.z};
            pico_vec3_t rot = pico_quat_rotate(q_delta, rel);
            out_views[e].pose.position = {
                qa_frozen_hmd_.position.x + rot.x,
                qa_frozen_hmd_.position.y + rot.y,
                qa_frozen_hmd_.position.z + rot.z};
        }
    }

    local_fs.hmd_pose = pico_recenter_apply_pose(&recenter_xf_, &raw_hmd);

    for (int e = 0; e < PICO_EYE_COUNT; ++e) {
        pico_pose_t raw_eye{};
        raw_eye.orientation = {
            out_views[e].pose.orientation.x, out_views[e].pose.orientation.y,
            out_views[e].pose.orientation.z, out_views[e].pose.orientation.w};
        raw_eye.position = {
            out_views[e].pose.position.x, out_views[e].pose.position.y,
            out_views[e].pose.position.z};
        raw_eye.flags = PICO_POSE_ORIENTATION_VALID | PICO_POSE_POSITION_VALID;
        local_fs.views[e].pose = pico_recenter_apply_pose(&recenter_xf_, &raw_eye);
        local_fs.views[e].fov = {
            out_views[e].fov.angleLeft, out_views[e].fov.angleRight,
            out_views[e].fov.angleUp, out_views[e].fov.angleDown};
    }

    sample_inputs(display_time, &local_fs);
    for (int e = 0; e < PICO_EYE_COUNT; ++e) {
        if (local_fs.gaze.valid != 0) {
            last_gaze_ndc_x_[e] = local_fs.gaze.ndc_x[e];
            last_gaze_ndc_y_[e] = local_fs.gaze.ndc_y[e];
        } else {
            last_gaze_ndc_x_[e] = 0.0f;
            last_gaze_ndc_y_[e] = 0.0f;
        }
    }
    gaze_ring_[seq32 & PICO_RING_MASK] = {
        frame_seq_,
        {last_gaze_ndc_x_[0], last_gaze_ndc_x_[1]},
        {last_gaze_ndc_y_[0], last_gaze_ndc_y_[1]}};
    if (qa_harness_enabled_ && qa_frozen_valid_) {
        qa_pose_ring_[seq32 & PICO_RING_MASK] = {
            frame_seq_, qa_dyaw, qa_dpitch,
            local_fs.gaze.ndc_x[0], local_fs.gaze.ndc_y[0]};
    }
    apply_haptics(shm);
    if (out_gaze_valid) *out_gaze_valid = (local_fs.gaze.valid != 0);

    if (shm) {
        pico_atomic_store_u32(&shm->host_flags, local_fs.host_flags);
        shm->frame_ring[seq32 & PICO_RING_MASK] = local_fs;
        publish_late_pose_snapshot(shm, display_time, &local_fs);
        pico_atomic_store_u64(&shm->host_frame_seq64, frame_seq_);
        pico_atomic_store_u32(&shm->host_frame_seq32, seq32);
        pico_futex_wake_u32(&shm->host_frame_seq32, 1);
    }
}

void XrSessionHost::close_pending_gpu_fences() {
    for (int i = 0; i < kPendingGpuFenceSlots; ++i) {
        if (pending_gpu_fences_[i].fd >= 0) {
            close(pending_gpu_fences_[i].fd);
            pending_gpu_fences_[i].fd = -1;
        }
        pending_gpu_fences_[i].frame_seq = 0;
        pending_gpu_fences_[i].guest_render_start_ns = 0;
        pending_gpu_fences_[i].guest_submit_ns = 0;
    }
}

void XrSessionHost::enqueue_pending_gpu_fence(int src_sync_fd, uint64_t frame_seq,
                                              int64_t guest_render_start_ns,
                                              int64_t guest_submit_ns) {
    if (src_sync_fd < 0) return;
    int dup_fd = fcntl(src_sync_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) return;
    int slot = pending_gpu_fence_head_;
    pending_gpu_fence_head_ = (pending_gpu_fence_head_ + 1) % kPendingGpuFenceSlots;
    if (pending_gpu_fences_[slot].fd >= 0) {
        close(pending_gpu_fences_[slot].fd);
    }
    pending_gpu_fences_[slot].fd = dup_fd;
    pending_gpu_fences_[slot].frame_seq = frame_seq;
    pending_gpu_fences_[slot].guest_render_start_ns = guest_render_start_ns;
    pending_gpu_fences_[slot].guest_submit_ns = guest_submit_ns;
}

void XrSessionHost::drain_pending_gpu_fences() {
    /* Process in chronological order (oldest slot first) so last_gpu_done_ns_ advances monotonically */
    for (int step = 0; step < kPendingGpuFenceSlots; ++step) {
        int slot = (pending_gpu_fence_head_ + step) % kPendingGpuFenceSlots;
        auto &s = pending_gpu_fences_[slot];
        if (s.fd < 0) continue;

        struct pollfd pfd{};
        pfd.fd = s.fd;
        pfd.events = POLLIN;
        int prc = poll(&pfd, 1, 0);
        if (prc <= 0) continue;
        if ((pfd.revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) == 0) continue;

        if ((pfd.revents & POLLIN) != 0) {
            struct sync_file_info info{};
            if (ioctl(s.fd, SYNC_IOC_FILE_INFO, &info) == 0) {
                uint64_t max_ts_ns = 0;
                if (info.num_fences > 0 && info.num_fences <= 16u) {
                    struct sync_fence_info finfos[16]{};
                    struct sync_file_info info2{};
                    info2.num_fences = info.num_fences;
                    info2.sync_fence_info = reinterpret_cast<uintptr_t>(finfos);
                    if (ioctl(s.fd, SYNC_IOC_FILE_INFO, &info2) == 0) {
                        const uint32_t got = std::min<uint32_t>(info2.num_fences, 16u);
                        for (uint32_t i = 0; i < got; ++i) {
                            if (finfos[i].status > 0 && finfos[i].timestamp_ns > max_ts_ns) {
                                max_ts_ns = finfos[i].timestamp_ns;
                            }
                        }
                    }
                }
                if (max_ts_ns > 0 && max_ts_ns <= static_cast<uint64_t>(INT64_MAX)) {
                    /* With vulkan_batch_submits 1, Source 2 submits the frame's GPU batch right
                     * before IVRCompositor::Submit (guest_submit_ns), so exclude CPU recording time
                     * and avoid double-counting compositor headroom already reserved by Source 2's
                     * 87% target GPU ceiling. */
                    const int64_t submit_est_ns =
                        (s.guest_submit_ns > s.guest_render_start_ns)
                            ? std::max<int64_t>(s.guest_render_start_ns,
                                                s.guest_submit_ns - 350000LL)
                            : s.guest_render_start_ns;
                    const int64_t start_ns =
                        std::max<int64_t>(submit_est_ns, last_gpu_done_ns_);
                    if (submit_est_ns > 0 && start_ns > 0 &&
                        max_ts_ns > static_cast<uint64_t>(start_ns)) {
                        const double guest_gpu_ms =
                            static_cast<double>(max_ts_ns - static_cast<uint64_t>(start_ns)) * 1e-6;
                        if (guest_gpu_ms >= 0.3 && guest_gpu_ms <= 80.0) {
                            const double total_gpu_ms = guest_gpu_ms;
                            ema_gpu_ms_ = (ema_gpu_ms_ > 0.1)
                                              ? (0.35 * total_gpu_ms + 0.65 * ema_gpu_ms_)
                                              : total_gpu_ms;
                            const double clamped_ms = std::max(1.0, std::min(50.0, ema_gpu_ms_));
                            last_measured_gpu_us_ =
                                static_cast<uint32_t>(std::lround(clamped_ms * 1000.0));
                            win_gpu_ms_.push_back(total_gpu_ms);
                            if (sess_gpu_ms_.size() < 100000) {
                                sess_gpu_ms_.push_back(total_gpu_ms);
                            }
                        }
                    }
                    if (static_cast<int64_t>(max_ts_ns) > last_gpu_done_ns_) {
                        last_gpu_done_ns_ = static_cast<int64_t>(max_ts_ns);
                    }
                }
            } else if (!gpu_fence_ioctl_warned_) {
                gpu_fence_ioctl_warned_ = true;
                XLOGW("SYNC_IOC_FILE_INFO failed (errno=%d); falling back to guest active_ms timing",
                      errno);
            }
        }

        close(s.fd);
        s.fd = -1;
        s.frame_seq = 0;
        s.guest_render_start_ns = 0;
        s.guest_submit_ns = 0;
    }
}

void XrSessionHost::tick_frame(pico_xr_shm_t *shm, int ipc_conn_fd, bool guest_connected,
                               const AudioConsumer *audio) {
    if (!session_running_) return;
    drain_pending_gpu_fences();

    XrFrameWaitInfo wait_info{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState frame_state{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(session_, &wait_info, &frame_state))) {
        return;
    }
    int64_t t_wait_done = pico_now_ns();
    if (session_start_ns_ == 0) {
        session_start_ns_ = t_wait_done;
        window_start_ns_ = t_wait_done;
    }

    XrFrameBeginInfo begin_info{XR_TYPE_FRAME_BEGIN_INFO};
    if (XR_FAILED(xrBeginFrame(session_, &begin_info))) {
        return;
    }

    if (!frame_state.shouldRender) {
        early_published_seq_ = 0;
        taa_hist_valid_[0] = false;
        taa_hist_valid_[1] = false;
        XrFrameEndInfo end_info{XR_TYPE_FRAME_END_INFO};
        end_info.displayTime = frame_state.predictedDisplayTime;
        end_info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        XrResult end_xr = xrEndFrame(session_, &end_info);
        if (XR_FAILED(end_xr)) {
            XLOGW("xrEndFrame(shouldRender=false) failed: %d", end_xr);
        }
        return;
    }

    const int64_t period_ns =
        (frame_state.predictedDisplayPeriod > 5000000LL &&
         frame_state.predictedDisplayPeriod < 50000000LL)
            ? frame_state.predictedDisplayPeriod
            : 13888889LL;

    /* Reset repeat-slot & loading-transition state if guest disconnected or freshly connected */
    if (!guest_connected && prev_guest_connected_) {
        has_last_valid_sub_ = false;
        last_presented_slot_ = -1;
        last_recommended_slot_ = -1;
        in_flight_slot_ = -1;
        in_timeout_streak_ = false;
        early_published_seq_ = 0;
        ever_had_submit_ = false;
        last_fresh_submit_ns_ = 0;
        taa_hist_valid_[0] = false;
        taa_hist_valid_[1] = false;
        prev_taa_seq_[0] = 0;
        prev_taa_seq_[1] = 0;
        prev_taa_w_[0] = 0;
        prev_taa_w_[1] = 0;
        prev_taa_h_[0] = 0;
        prev_taa_h_[1] = 0;
        for (int i = 0; i < PICO_RING_SLOTS; ++i) {
            gaze_ring_[i] = {};
        }
        close_pending_gpu_fences();
        last_gpu_done_ns_ = 0;
        ema_gpu_ms_ = 0.0;
        last_measured_gpu_us_ = 0;
        if (loading_transition_active_) {
            int64_t dur_ms = (t_wait_done - loading_transition_enter_ns_) / 1000000LL;
            XLOGI("S4_LOADING_TRANSITION state=exit reason=guest_disconnect duration_ms=%lld",
                  (long long)dur_ms);
            loading_transition_active_ = false;
            loading_stall_diag_dumped_ = false;
            loading_hud_uploaded_ = false;
        }
        last_consumed_submit_seq32_ = shm ? pico_atomic_load_u32(&shm->guest_submit_seq32) : 0u;
        last_consumed_submit_seq64_ = shm ? pico_atomic_load_u64(&shm->guest_submit_seq64) : 0u;
    } else if (guest_connected && !prev_guest_connected_) {
        early_published_seq_ = 0;
        last_consumed_submit_seq32_ = shm ? pico_atomic_load_u32(&shm->guest_submit_seq32) : 0u;
        last_consumed_submit_seq64_ = shm ? pico_atomic_load_u64(&shm->guest_submit_seq64) : 0u;
    }
    prev_guest_connected_ = guest_connected;

    /* Use pre-published frame state from W3-D8 running-start if available, else publish now */
    XrView xr_views[PICO_EYE_COUNT] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    bool gaze_valid = false;
    if (early_published_seq_ != 0 && early_published_seq_ == frame_seq_) {
        xr_views[0] = early_xr_views_[0];
        xr_views[1] = early_xr_views_[1];
        gaze_valid = early_gaze_valid_;
        early_published_seq_ = 0;
    } else {
        early_published_seq_ = 0;
        publish_frame_state(shm, frame_state.predictedDisplayTime, period_ns,
                            t_wait_done, xr_views, &gaze_valid);
    }
    uint32_t seq32 = static_cast<uint32_t>(frame_seq_);

    bool guest_submitted = false;
    bool using_repeat_frame = false;
    int64_t t_guest_submit_wake = 0;
    pico_submit_state_t present_sub{};
    pico_recenter_xform_t present_xform = recenter_xf_;
    uint32_t present_recenter_seq = recenter_seq_;
    int sync_fds[PICO_EYE_COUNT] = {-1, -1};

    if (shm) {
        if (guest_connected) {
            /* W3-D5: Wait up to guest_wait_timeout_ns_ for the CURRENT tick's frame
             * (cur >= seq32) so a late prior frame never permanently latches the pipeline
             * 1 full frame (+13.9 ms) behind. Only if the deadline expires before seq32
             * arrives do we fall back to any newer unconsumed late frame
             * (cur > last_consumed_submit_seq32_), preserving D1 zero-black-flash while
             * snapping back to 0-frame lag on the next tick. */
            const int64_t deadline = t_wait_done + guest_wait_timeout_ns_;
            const int64_t period_ms = std::max<int64_t>(8LL, (period_ns + 500000LL) / 1000000LL);
            const int64_t late_refresh_margin_ns =
                std::min<int64_t>(5500000LL, (period_ns * 40LL) / 100LL);
            const int64_t late_refresh_at = deadline - late_refresh_margin_ns;
            const bool enable_late_refresh =
                (launch_mode_ == "hlvr") &&
                (static_cast<int64_t>(wake_lead_ms_) >= period_ms - 2LL) &&
                !loading_transition_active_ && test_input_entries_.empty() &&
                (late_refresh_at > t_wait_done + 1000000LL);
            bool did_late_refresh = false;
            for (;;) {
                uint32_t cur = pico_atomic_load_u32(&shm->guest_submit_seq32);
                if (static_cast<int32_t>(cur - seq32) >= 0) {
                    break;
                }
                int64_t now = pico_now_ns();
                int64_t rem = deadline - now;
                if (rem <= 0) break;
                if (enable_late_refresh && !did_late_refresh) {
                    if (now >= late_refresh_at) {
                        publish_late_pose_snapshot(shm, frame_state.predictedDisplayTime);
                        did_late_refresh = true;
                        continue;
                    }
                    int64_t wait_ns = late_refresh_at - now;
                    if (wait_ns > rem) wait_ns = rem;
                    pico_futex_wait_u32(&shm->guest_submit_seq32, cur, wait_ns);
                } else {
                    pico_futex_wait_u32(&shm->guest_submit_seq32, cur, rem);
                }
            }

            uint32_t cur_sub = pico_atomic_load_u32(&shm->guest_submit_seq32);
            if (static_cast<int32_t>(cur_sub - last_consumed_submit_seq32_) > 0) {
                t_guest_submit_wake = pico_now_ns();
                pico_submit_state_t cand = shm->submit_ring[cur_sub & PICO_RING_MASK];
                if ((cand.flags & PICO_SUBMIT_VALID) &&
                    cand.frame_seq > last_consumed_submit_seq64_ &&
                    cand.frame_seq <= frame_seq_ &&
                    cand.slot_idx < PICO_SWAPCHAIN_SLOTS) {
                    guest_submitted = true;
                    present_sub = cand;
                    const auto &snap =
                        recenter_ring_[static_cast<uint32_t>(cand.frame_seq) & PICO_RING_MASK];
                    const bool snap_ok = (snap.frame_seq == cand.frame_seq);
                    present_xform = snap_ok ? snap.xform : recenter_xf_;
                    present_recenter_seq = snap_ok ? snap.recenter_seq : recenter_seq_;
                    last_valid_sub_xform_ = present_xform;
                    last_valid_sub_recenter_seq_ = present_recenter_seq;
                    last_consumed_submit_seq32_ = cur_sub;
                    last_consumed_submit_seq64_ = cand.frame_seq;
                    last_valid_sub_ = cand;
                    has_last_valid_sub_ = true;
                    last_presented_slot_ = static_cast<int32_t>(cand.slot_idx);
                    in_timeout_streak_ = false;
                    in_flight_slot_ = -1;
                    guest_frames_++;
                    ever_had_submit_ = true;
                    last_fresh_submit_ns_ = t_guest_submit_wake;
                    if (cand.frame_seq < frame_seq_) {
                        late_frames_++;
                    }
                    if (guest_frames_ == 1) {
                        first_guest_frame_ns_ = t_guest_submit_wake;
                        XLOGI("S4_FIRST_GUEST_FRAME seq=%llu (host=%llu) slot=%u flags=0x%x",
                              (unsigned long long)cand.frame_seq,
                              (unsigned long long)frame_seq_, cand.slot_idx, cand.flags);
                    }
                } else {
                    guest_timeouts_++;
                    if (!in_timeout_streak_) {
                        in_timeout_streak_ = true;
                        in_flight_slot_ = (last_recommended_slot_ != last_presented_slot_)
                                              ? last_recommended_slot_
                                              : -1;
                    }
                }
            } else {
                guest_timeouts_++;
                if (!in_timeout_streak_) {
                    in_timeout_streak_ = true;
                    in_flight_slot_ = (last_recommended_slot_ != last_presented_slot_)
                                          ? last_recommended_slot_
                                          : -1;
                }
            }

            /* Drain pending sync_file fds from AF_UNIX socket, matching accepted present_sub.frame_seq */
            if (ipc_conn_fd >= 0) {
                pico_ipc_ctrl_msg_t ctrl{};
                int rx_fds[4] = {-1, -1, -1, -1};
                int nfds = 0;
                while (pico_ipc_recv_msg(ipc_conn_fd, &ctrl, rx_fds, 4, &nfds, 1) == 0) {
                    if (guest_submitted && ctrl.type == PICO_IPC_MSG_SUBMIT_SYNC_FD &&
                        ctrl.frame_seq == present_sub.frame_seq) {
                        if (nfds >= 1) {
                            if (sync_fds[0] >= 0) close(sync_fds[0]);
                            sync_fds[0] = rx_fds[0];
                        }
                        if (nfds >= 2) {
                            if (sync_fds[1] >= 0) close(sync_fds[1]);
                            sync_fds[1] = rx_fds[1];
                        }
                        for (int k = 2; k < nfds; ++k) close(rx_fds[k]);
                    } else {
                        for (int k = 0; k < nfds; ++k) close(rx_fds[k]);
                    }
                }
            }
        }
    }

    /* P5: Detect map/save loading transition so we never submit a dizzying frozen 3DoF
     * menu plane during >300 ms stalls or when guest sets PICO_GUEST_FLAG_LOADING. */
    const int64_t now_after_wait = pico_now_ns();
    const uint32_t guest_flags = shm ? pico_atomic_load_u32(&shm->guest_flags) : 0u;
    const bool guest_loading_flag = (guest_flags & PICO_GUEST_FLAG_LOADING) != 0;
    const bool submit_stalled = ever_had_submit_ && (last_fresh_submit_ns_ > 0) &&
                                ((now_after_wait - last_fresh_submit_ns_) > 300000000LL);
    const bool in_loading_transition = !guest_fatal_error_ && ever_had_submit_ &&
                                       (guest_loading_flag || submit_stalled);

    if (in_loading_transition && !loading_transition_active_) {
        loading_transition_active_ = true;
        taa_hist_valid_[0] = false;
        taa_hist_valid_[1] = false;
        loading_transition_enter_ns_ = now_after_wait;
        loading_transition_reason_ = guest_loading_flag ? "guest_flag" : "submit_stall_300ms";
        loading_stall_diag_dumped_ = false;
        loading_hud_uploaded_ = false;
        last_loading_hud_refresh_ns_ = 0;
        loading_quad_needs_anchor_ = true;
        XLOGI("S4_LOADING_TRANSITION state=enter reason=%s duration_ms=0",
              loading_transition_reason_.c_str());
    } else if (!in_loading_transition && loading_transition_active_) {
        int64_t dur_ms = (now_after_wait - loading_transition_enter_ns_) / 1000000LL;
        XLOGI("S4_LOADING_TRANSITION state=exit reason=%s duration_ms=%lld",
              loading_transition_reason_.c_str(), (long long)dur_ms);
        loading_transition_active_ = false;
        taa_hist_valid_[0] = false;
        taa_hist_valid_[1] = false;
        loading_stall_diag_dumped_ = false;
        loading_hud_uploaded_ = false;
        compositor_.release_hud_staging();
        hud_rgba_buf_.clear();
        hud_rgba_buf_.shrink_to_fit();
    }

    /* Opus N-H3: One-shot /proc thread-stack diagnostic dump when submit stall hits 20s */
    if (loading_transition_active_ &&
        loading_transition_reason_ == "submit_stall_300ms" &&
        !loading_stall_diag_dumped_) {
        int64_t dur_ms = (now_after_wait - loading_transition_enter_ns_) / 1000000LL;
        if (dur_ms >= 20000LL) {
            loading_stall_diag_dumped_ = true;
            dump_stall_diagnostics(dur_ms);
        }
    }

    if (loading_transition_active_ && loading_quad_needs_anchor_) {
        XrPosef hmd = last_raw_hmd_valid_ ? last_raw_hmd_pose_
                                          : XrPosef{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.55f, 0.0f}};
        pico_quat_t hq = {hmd.orientation.x, hmd.orientation.y,
                          hmd.orientation.z, hmd.orientation.w};
        float yaw = pico_quat_horizontal_yaw(hq);
        float fx = -std::sin(yaw);
        float fz = -std::cos(yaw);
        loading_quad_pose_.position = {
            hmd.position.x + fx * 1.65f,
            hmd.position.y,
            hmd.position.z + fz * 1.65f};
        float half = 0.5f * yaw;
        loading_quad_pose_.orientation = {0.0f, std::sin(half), 0.0f, std::cos(half)};
        loading_quad_needs_anchor_ = false;
    }

    /* D1: On brief guest timeout outside loading transition, re-blit the pinned last valid
     * slot with its OWN render pose so PICO ATW reprojects smoothly without black flashes. */
    if (shm && guest_connected && !guest_submitted && has_last_valid_sub_ && !in_loading_transition) {
        present_sub = last_valid_sub_;
        present_xform = last_valid_sub_xform_;
        present_recenter_seq = last_valid_sub_recenter_seq_;
        using_repeat_frame = true;
        repeated_frames_++;
    }

    /* Acquire OpenXR swapchain images, 1-blit from guest DMA-BUF (or ATW repeat / calm clear), release */
    XrCompositionLayerProjectionView proj_views[PICO_EYE_COUNT]{};
    bool blit_ok = true;
    const bool present_stereo = !guest_fatal_error_ && !in_loading_transition &&
                                (guest_submitted || using_repeat_frame);

    if (present_stereo && guest_submitted) {
        const int src_sfd = (sync_fds[1] >= 0) ? sync_fds[1] : sync_fds[0];
        if (src_sfd >= 0) {
            enqueue_pending_gpu_fence(src_sfd, present_sub.frame_seq,
                                      present_sub.guest_render_start_ns,
                                      present_sub.guest_submit_ns);
        }
    }

    for (int e = 0; e < PICO_EYE_COUNT; ++e) {
        XrSwapchainImageAcquireInfo acq_info{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        uint32_t img_idx = 0;
        if (XR_FAILED(xrAcquireSwapchainImage(swapchains_[e].handle, &acq_info, &img_idx))) {
            blit_ok = false;
            if (sync_fds[e] >= 0) { close(sync_fds[e]); sync_fds[e] = -1; }
            continue;
        }

        XrSwapchainImageWaitInfo wait_img{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait_img.timeout = 100000000LL; /* 100 ms */
        XrResult wait_xr = xrWaitSwapchainImage(swapchains_[e].handle, &wait_img);

        int32_t active_w = static_cast<int32_t>(swapchains_[e].width);
        int32_t active_h = static_cast<int32_t>(swapchains_[e].height);

        if (wait_xr != XR_SUCCESS) {
            XLOGW("xrWaitSwapchainImage(eye=%d) returned %d; skipping write", e, wait_xr);
            blit_ok = false;
            if (sync_fds[e] >= 0) { close(sync_fds[e]); sync_fds[e] = -1; }
        } else {
            VkImage dst_img = swapchains_[e].images[img_idx].image;
            bool eye_ok = false;
            if (present_stereo) {
                const float *b = (e == 0) ? present_sub.bounds_left : present_sub.bounds_right;
                bool flip_y = (present_sub.flags & PICO_SUBMIT_FLIP_Y) != 0;
                int sfd = guest_submitted ? sync_fds[e] : -1;
                if (!guest_submitted && sync_fds[e] >= 0) {
                    close(sync_fds[e]);
                }

                /* Wave 15.1: Match shader gaze_uv to the exact gaze NDC sent for present_sub.frame_seq
                 * so the shader fovea/periphery ring stays 1:1 aligned with hardware FDM during saccades. */
                const auto &gsnap =
                    gaze_ring_[static_cast<uint32_t>(present_sub.frame_seq) & PICO_RING_MASK];
                const float eff_gx = (gsnap.frame_seq == present_sub.frame_seq)
                                         ? gsnap.ndc_x[e]
                                         : last_gaze_ndc_x_[e];
                const float eff_gy = (gsnap.frame_seq == present_sub.frame_seq)
                                         ? gsnap.ndc_y[e]
                                         : last_gaze_ndc_y_[e];
                const float gaze_u = std::max(0.05f, std::min(0.95f, eff_gx * 0.5f + 0.5f));
                const float gaze_v = std::max(0.05f, std::min(0.95f, 0.5f - eff_gy * 0.5f));
                const bool use_soft_aa_view = compositor_.soft_aa_ready();
                const VkFormat sc_fmt = compositor_.swapchain_format();
                const bool sc_rgba8 = (sc_fmt == VK_FORMAT_R8G8B8A8_SRGB ||
                                       sc_fmt == VK_FORMAT_R8G8B8A8_UNORM);
                const bool want_upscale_floor =
                    use_soft_aa_view && (host_upscale_percent_ > 0u);
                int32_t raw_cap_w = static_cast<int32_t>(eye_width_);
                int32_t raw_cap_h = static_cast<int32_t>(eye_height_);
                if (!flip_y && sc_rgba8 && b && b[2] > b[0] && b[3] > b[1]) {
                    int32_t sx0 = static_cast<int32_t>(std::lround(b[0] * eye_width_));
                    int32_t sy0 = static_cast<int32_t>(std::lround(b[1] * eye_height_));
                    int32_t sx1 = static_cast<int32_t>(std::lround(b[2] * eye_width_));
                    int32_t sy1 = static_cast<int32_t>(std::lround(b[3] * eye_height_));
                    if (sx0 == 0 && sy0 == 0 && sx1 > 0 && sy1 > 0 &&
                        sx1 <= static_cast<int32_t>(eye_width_) &&
                        sy1 <= static_cast<int32_t>(eye_height_)) {
                        raw_cap_w = sx1;
                        raw_cap_h = sy1;
                        if (want_upscale_floor) {
                            uint32_t floor_w = (((rec_eye_w_ * host_upscale_percent_ + 50u) / 100u) + 16u) & ~31u;
                            uint32_t floor_h = (((rec_eye_h_ * host_upscale_percent_ + 50u) / 100u) + 16u) & ~31u;
                            floor_w = std::min<uint32_t>(swapchains_[e].width, std::max<uint32_t>(64u, floor_w));
                            floor_h = std::min<uint32_t>(swapchains_[e].height, std::max<uint32_t>(64u, floor_h));
                            active_w = std::min<int32_t>(static_cast<int32_t>(swapchains_[e].width),
                                                         std::max<int32_t>(sx1, static_cast<int32_t>(floor_w)));
                            active_h = std::min<int32_t>(static_cast<int32_t>(swapchains_[e].height),
                                                         std::max<int32_t>(sy1, static_cast<int32_t>(floor_h)));
                        } else if (sx1 <= active_w && sy1 <= active_h) {
                            active_w = sx1;
                            active_h = sy1;
                        }
                    }
                }
                if (e == 0) {
                    /* Always log true guest render dimensions in S4_PERF res=WxH */
                    last_active_eye_w_ = static_cast<uint32_t>(raw_cap_w);
                    last_active_eye_h_ = static_cast<uint32_t>(raw_cap_h);
                }

                /* Wave 14: Build exact physical STAGE eye view & compute 3x3 rotational homography
                 * for VR-TAA. On ATW repeat frames (!is_fresh_frame), disable TAA and preserve
                 * prev_taa_view_ / taa_ping_ untouched so history stays uncorrupted. */
                pico_view_t curr_view{};
                if (present_sub.flags & PICO_SUBMIT_POSE_WITH_TEXTURE) {
                    curr_view.pose = pico_recenter_unapply_pose(&present_xform,
                                                                &present_sub.render_views[e].pose);
                    curr_view.pose.flags |= (PICO_POSE_ORIENTATION_VALID | PICO_POSE_POSITION_VALID);
                    curr_view.fov = present_sub.render_views[e].fov;
                } else {
                    curr_view.pose.orientation = {
                        xr_views[e].pose.orientation.x, xr_views[e].pose.orientation.y,
                        xr_views[e].pose.orientation.z, xr_views[e].pose.orientation.w};
                    curr_view.pose.position = {
                        xr_views[e].pose.position.x, xr_views[e].pose.position.y,
                        xr_views[e].pose.position.z};
                    curr_view.pose.flags = PICO_POSE_ORIENTATION_VALID | PICO_POSE_POSITION_VALID;
                    curr_view.fov = {
                        xr_views[e].fov.angleLeft, xr_views[e].fov.angleRight,
                        xr_views[e].fov.angleUp, xr_views[e].fov.angleDown};
                }

                const bool is_fresh_frame = guest_submitted && (present_sub.frame_seq != prev_taa_seq_[e]);
                float reproj_h[9] = {1.0f, 0.0f, 0.0f,
                                     0.0f, 1.0f, 0.0f,
                                     0.0f, 0.0f, 1.0f};
                float eff_taa_alpha = 0.0f;
                bool taa_valid = false;
                const int read_ping = taa_ping_[e] & 1;
                const int write_ping = read_ping ^ 1;
                const uint32_t cur_view_w = static_cast<uint32_t>(active_w);
                const uint32_t cur_view_h = static_cast<uint32_t>(active_h);
                if (cur_view_w != prev_taa_w_[e] || cur_view_h != prev_taa_h_[e]) {
                    taa_hist_valid_[e] = false;
                }
                if (is_fresh_frame && use_soft_aa_view && taa_alpha_ > 0.001f &&
                    taa_hist_valid_[e] && present_recenter_seq == prev_taa_recenter_seq_[e]) {
                    eff_taa_alpha = pico_compute_eye_reproj_homography(
                        &prev_taa_view_[e], &curr_view, taa_alpha_, reproj_h);
                    taa_valid = (eff_taa_alpha > 0.001f);
                }

                /* Step 0 / Wave 15: Zero-disk-I/O RAM-ring capture of left eye before sync_fd moves.
                 * Captures exact 1:1 active viewport [0..active_w, 0..active_h] post-(FXAA10+TAA+CAS)
                 * without mutating the live taa_hist_ ping-pong buffer. */
                if (e == 0 && guest_submitted && qa_harness_enabled_ && qa_frozen_valid_ &&
                    !qa_flushed_ && present_sub.frame_seq >= qa_start_seq_ + 2u &&
                    qa_captured_count_ < qa_burst_frames_) {
                    const size_t slot_bytes = static_cast<size_t>(eye_width_) *
                                              static_cast<size_t>(eye_height_) * 4u;
                    const size_t off = static_cast<size_t>(qa_captured_count_) * slot_bytes;
                    const uint32_t cap_w = std::min<uint32_t>(cur_view_w, eye_width_);
                    const uint32_t cap_h = std::min<uint32_t>(cur_view_h, eye_height_);
                    if (off + static_cast<size_t>(cap_w) * static_cast<size_t>(cap_h) * 4u <=
                        qa_ram_ring_.size()) {
                        bool cap_ok = use_soft_aa_view
                            ? compositor_.render_qa_post_rgba(
                                  present_sub.slot_idx, 0, sfd, b, flip_y, gaze_u, gaze_v,
                                  reproj_h, eff_taa_alpha, read_ping, taa_valid,
                                  swapchains_[0].width, swapchains_[0].height,
                                  cur_view_w, cur_view_h,
                                  cap_w, cap_h, qa_ram_ring_.data() + off)
                            : compositor_.readback_eye_slot_rgba(
                                  present_sub.slot_idx, 0, sfd,
                                  static_cast<uint32_t>(raw_cap_w), static_cast<uint32_t>(raw_cap_h),
                                  qa_ram_ring_.data() + off);
                        if (cap_ok) {
                            const auto &qp = qa_pose_ring_[static_cast<uint32_t>(present_sub.frame_seq) & PICO_RING_MASK];
                            QaCapturedFrameMeta meta{};
                            meta.frame_seq = present_sub.frame_seq;
                            meta.width = use_soft_aa_view ? cap_w : static_cast<uint32_t>(raw_cap_w);
                            meta.height = use_soft_aa_view ? cap_h : static_cast<uint32_t>(raw_cap_h);
                            meta.guest_width = static_cast<uint32_t>(raw_cap_w);
                            meta.guest_height = static_cast<uint32_t>(raw_cap_h);
                            if (qp.frame_seq == present_sub.frame_seq) {
                                meta.delta_yaw_rad = qp.delta_yaw_rad;
                                meta.delta_pitch_rad = qp.delta_pitch_rad;
                                meta.gaze_ndc_x = qp.gaze_ndc_x;
                                meta.gaze_ndc_y = qp.gaze_ndc_y;
                            }
                            qa_captured_meta_.push_back(meta);
                            qa_captured_count_++;
                            if (qa_captured_count_ >= qa_burst_frames_) {
                                flush_qa_burst_async();
                                /* Auto-unfreeze head pose and remove trigger file once burst completes */
                                qa_harness_enabled_ = false;
                                qa_frozen_valid_ = false;
                                if (!files_dir_.empty()) {
                                    std::remove((files_dir_ + "/qa_visual_harness").c_str());
                                }
                            }
                        }
                    }
                }

                bool wrote_taa_hist = false;
                eye_ok = compositor_.blit_slot_to_swapchain(
                    present_sub.slot_idx, e, dst_img,
                    swapchains_[e].width, swapchains_[e].height,
                    b, flip_y, sfd, gaze_u, gaze_v,
                    reproj_h, eff_taa_alpha, read_ping, write_ping, taa_valid,
                    &wrote_taa_hist, cur_view_w, cur_view_h);
                sync_fds[e] = -1; /* Ownership transferred */
                if (eye_ok && is_fresh_frame && wrote_taa_hist) {
                    taa_ping_[e] = write_ping;
                    prev_taa_view_[e] = curr_view;
                    prev_taa_seq_[e] = present_sub.frame_seq;
                    prev_taa_recenter_seq_[e] = present_recenter_seq;
                    prev_taa_w_[e] = cur_view_w;
                    prev_taa_h_[e] = cur_view_h;
                    taa_hist_valid_[e] = true;
                }
            } else if (in_loading_transition) {
                if (sync_fds[e] >= 0) { close(sync_fds[e]); sync_fds[e] = -1; }
                /* Pure-black (#000000) void with zero binocular disparity conflict */
                eye_ok = compositor_.clear_image(dst_img, 0x00, 0x00, 0x00, 0xFF);
            } else {
                if (sync_fds[e] >= 0) { close(sync_fds[e]); sync_fds[e] = -1; }
                eye_ok = compositor_.clear_swapchain_image(e, dst_img,
                                                           swapchains_[e].width, swapchains_[e].height,
                                                           frame_seq_);
            }
            if (!eye_ok) {
                blit_ok = false;
            }
        }

        XrSwapchainImageReleaseInfo rel_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        XrResult rel_xr = xrReleaseSwapchainImage(swapchains_[e].handle, &rel_info);
        if (XR_FAILED(rel_xr)) {
            XLOGW("xrReleaseSwapchainImage(eye=%d) failed: %d", e, rel_xr);
            blit_ok = false;
        }

        proj_views[e].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
        /* Submit_TextureWithPose parity: inverse-transform recentered render pose back into
         * raw app_space_ (STAGE) using the frame's exact recenter snapshot so PICO ATW never
         * warps sideways by recenter_yaw! */
        if (present_stereo && (present_sub.flags & PICO_SUBMIT_POSE_WITH_TEXTURE)) {
            pico_pose_t raw_pose =
                pico_recenter_unapply_pose(&present_xform, &present_sub.render_views[e].pose);
            proj_views[e].pose = pico_pose_to_xr(raw_pose);
            proj_views[e].fov = pico_fov_to_xr(present_sub.render_views[e].fov);
        } else {
            proj_views[e].pose = xr_views[e].pose;
            proj_views[e].fov = xr_views[e].fov;
        }
        proj_views[e].subImage.swapchain = swapchains_[e].handle;
        proj_views[e].subImage.imageRect.offset = {0, 0};
        proj_views[e].subImage.imageRect.extent = {active_w, active_h};
        proj_views[e].subImage.imageArrayIndex = 0;
    }

    int64_t t_before_end = pico_now_ns();
    /* W3-D6: Anchor pose_to_submit_ms to the presented frame's actual pose timestamp
     * (host_wait_frame_done_ns in frame_ring) so late frames report their true age
     * rather than a faux-low delta against the current tick's t_wait_done. */
    int64_t t_pose_origin = t_wait_done;
    if (guest_submitted && shm) {
        const pico_frame_state_t &pfs =
            shm->frame_ring[static_cast<uint32_t>(present_sub.frame_seq) & PICO_RING_MASK];
        if (pfs.frame_seq == present_sub.frame_seq &&
            pfs.host_wait_frame_done_ns > 0 &&
            t_before_end >= pfs.host_wait_frame_done_ns) {
            t_pose_origin = pfs.host_wait_frame_done_ns;
        }
    }
    double pose_to_submit_ms = static_cast<double>(t_before_end - t_pose_origin) / 1e6;
    double guest_render_ms = guest_submitted
                                 ? static_cast<double>(present_sub.guest_submit_ns -
                                                       present_sub.guest_render_start_ns) / 1e6
                                 : 0.0;

    XrCompositionLayerSettingsFB layer_settings{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    if (layer_settings_enabled_ && layer_settings_flags_ != 0) {
        layer_settings.layerFlags = layer_settings_flags_;
        layer.next = &layer_settings;
    }
    layer.space = app_space_;
    layer.viewCount = PICO_EYE_COUNT;
    layer.views = proj_views;

    XrCompositionLayerQuad hud_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    bool submit_hud_quad = false;
    if (in_loading_transition) {
        if (refresh_loading_hud(now_after_wait)) {
            hud_quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                                  XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
            hud_quad.space = app_space_; /* 6DoF world-locked for comfortable head parallax */
            hud_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            hud_quad.subImage.swapchain = hud_swapchain_.handle;
            hud_quad.subImage.imageRect.offset = {0, 0};
            hud_quad.subImage.imageRect.extent = {
                static_cast<int32_t>(kHudWidth), static_cast<int32_t>(kHudHeight)};
            hud_quad.subImage.imageArrayIndex = 0;
            hud_quad.pose = loading_quad_pose_;
            hud_quad.size = {1.16f, 0.58f};
            submit_hud_quad = true;
        }
    } else if (!present_stereo) {
        if (refresh_boot_hud(t_wait_done)) {
            hud_quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                                  XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
            hud_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            hud_quad.subImage.swapchain = hud_swapchain_.handle;
            hud_quad.subImage.imageRect.offset = {0, 0};
            hud_quad.subImage.imageRect.extent = {
                static_cast<int32_t>(kHudWidth), static_cast<int32_t>(kHudHeight)};
            hud_quad.subImage.imageArrayIndex = 0;
            if (last_raw_hmd_valid_) {
                if (boot_quad_needs_anchor_) {
                    const XrPosef &hmd = last_raw_hmd_pose_;
                    pico_quat_t hq = {hmd.orientation.x, hmd.orientation.y,
                                      hmd.orientation.z, hmd.orientation.w};
                    float yaw = pico_quat_horizontal_yaw(hq);
                    float fx = -std::sin(yaw);
                    float fz = -std::cos(yaw);
                    boot_quad_pose_.position = {
                        hmd.position.x + fx * 1.75f,
                        hmd.position.y,
                        hmd.position.z + fz * 1.75f};
                    float half = 0.5f * yaw;
                    boot_quad_pose_.orientation = {0.0f, std::sin(half), 0.0f, std::cos(half)};
                    boot_quad_needs_anchor_ = false;
                }
                hud_quad.space = app_space_; /* 6DoF world-locked for comfortable head parallax */
                hud_quad.pose = boot_quad_pose_;
                hud_quad.size = {1.16f, 0.58f};
            } else {
                hud_quad.space = view_space_;
                hud_quad.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
                hud_quad.pose.position = {0.0f, 0.0f, -1.75f};
                hud_quad.size = {1.16f, 0.58f};
            }
            submit_hud_quad = true;
        }
    } else if (!hud_disabled_logged_) {
        hud_disabled_logged_ = true;
        compositor_.release_hud_staging();
        hud_rgba_buf_.clear();
        hud_rgba_buf_.shrink_to_fit();
        XLOGI("S4_BOOT_HUD disabled on first guest frame (0 HUD overhead in gameplay)");
    }

    const XrCompositionLayerBaseHeader *layers[2] = {
        reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer),
        reinterpret_cast<const XrCompositionLayerBaseHeader *>(&hud_quad)};
    uint32_t layer_count = blit_ok ? (submit_hud_quad ? 2u : 1u) : 0u;

    XrFrameEndInfo end_info{XR_TYPE_FRAME_END_INFO};
    end_info.displayTime = frame_state.predictedDisplayTime;
    end_info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    end_info.layerCount = layer_count;
    end_info.layers = (layer_count > 0) ? layers : nullptr;
    XrResult end_xr = xrEndFrame(session_, &end_info);
    if (XR_FAILED(end_xr)) {
        XLOGW("xrEndFrame(seq=%llu, layers=%u) failed: %d",
              (unsigned long long)frame_seq_, layer_count, end_xr);
    }
    int64_t t_xrEndFrame_done = pico_now_ns();

    /* D2: Gated S4(a) metric includes futex wakeup (guest submit -> xrEndFrame done);
     * keep wake -> xrEndFrame done alongside as a host-CPU diagnostic. */
    double host_wake_to_end_ms = (guest_submitted && t_guest_submit_wake > 0)
                                     ? static_cast<double>(t_xrEndFrame_done - t_guest_submit_wake) / 1e6
                                     : 0.0;
    double host_added_ms = 0.0;
    if (guest_submitted) {
        if (present_sub.guest_submit_ns > 0 && t_xrEndFrame_done >= present_sub.guest_submit_ns) {
            host_added_ms = static_cast<double>(t_xrEndFrame_done - present_sub.guest_submit_ns) / 1e6;
        } else {
            host_added_ms = host_wake_to_end_ms;
        }
    }

    if (shm) {
        pico_atomic_store_u32(&shm->host_release_seq32, seq32);
        pico_futex_wake_u32(&shm->host_release_seq32, 1);
    }

    record_metrics_and_flush(pose_to_submit_ms, host_added_ms, host_wake_to_end_ms,
                             guest_render_ms, guest_submitted, gaze_valid,
                             shm, audio);

    /* Wave 5 Configurable Wake Lead (P4 + Opus H2):
     *   - hlvr: Default wake_lead_ms_ = 14 ms (full-period immediate wake) per Wave 5 4-point
     *     2x MSAA Pareto sweep (wl=8/11/12/14) so 8.6-9.5 ms 2x MSAA frames never starve.
     *     Setting files/s5_wake_lead_ms (4..13 ms) sleeps before wake to trade headroom for lower p2s.
     *   - synth_10ms: keep S4 1.5 ms running-start lead intact. */
    if (launch_mode_ == "hlvr") {
        if (shm && guest_connected && is_session_focused() &&
            !in_loading_transition &&
            last_consumed_submit_seq64_ > 0 &&
            frame_seq_ <= last_consumed_submit_seq64_ + 2) {
            const int64_t wake_lead_ns = static_cast<int64_t>(wake_lead_ms_) * 1000000LL;
            if (wake_lead_ns > 0 && wake_lead_ns + 500000LL < period_ns) {
                int64_t t_early = t_wait_done + (period_ns - wake_lead_ns);
                int64_t now = pico_now_ns();
                if (t_early > now) {
                    struct timespec ts;
                    ts.tv_sec = static_cast<time_t>(t_early / 1000000000LL);
                    ts.tv_nsec = static_cast<long>(t_early % 1000000000LL);
                    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
                }
            }
            int64_t t_pose_early = pico_now_ns();
            publish_frame_state(shm, frame_state.predictedDisplayTime + period_ns, period_ns,
                                t_pose_early, early_xr_views_, &early_gaze_valid_);
            early_published_seq_ = frame_seq_;
        }
    } else if (shm && guest_connected && guest_submitted && present_sub.frame_seq == frame_seq_ &&
               running_start_ns_ > 0 && running_start_ns_ < period_ns && is_session_focused()) {
        int64_t t_early = t_wait_done + (period_ns - running_start_ns_);
        int64_t now = pico_now_ns();
        if (t_early > now) {
            struct timespec ts;
            ts.tv_sec = static_cast<time_t>(t_early / 1000000000LL);
            ts.tv_nsec = static_cast<long>(t_early % 1000000000LL);
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
        }
        int64_t t_pose_early = pico_now_ns();
        publish_frame_state(shm, frame_state.predictedDisplayTime + period_ns, period_ns,
                            t_pose_early, early_xr_views_, &early_gaze_valid_);
        early_published_seq_ = frame_seq_;
    }
}

void XrSessionHost::record_metrics_and_flush(double pose_to_submit_ms, double host_added_ms,
                                             double host_wake_to_end_ms, double guest_render_ms,
                                             bool guest_ok, bool gaze_valid,
                                             const pico_xr_shm_t *shm,
                                             const AudioConsumer *audio) {
    if (gaze_valid) gaze_valid_frames_++;
    if (guest_ok) {
        window_guest_frames_++;
        win_pose_to_submit_.push_back(pose_to_submit_ms);
        if (sess_pose_to_submit_.size() < 100000) sess_pose_to_submit_.push_back(pose_to_submit_ms);
        win_host_added_.push_back(host_added_ms);
        win_host_wake_to_end_.push_back(host_wake_to_end_ms);
        win_guest_render_.push_back(guest_render_ms);
        if (sess_host_added_.size() < 100000) sess_host_added_.push_back(host_added_ms);
        if (sess_host_wake_to_end_.size() < 100000) sess_host_wake_to_end_.push_back(host_wake_to_end_ms);
        if (sess_guest_render_.size() < 100000) sess_guest_render_.push_back(guest_render_ms);
    }
    window_frames_++;

    const uint64_t flush_frames = static_cast<uint64_t>(std::max(60, static_cast<int>(std::lround(active_refresh_rate_))));
    if (window_frames_ < flush_frames) return;

    int64_t now = pico_now_ns();
    double win_dt_s = static_cast<double>(now - window_start_ns_) / 1e9;
    double win_fps = (win_dt_s > 0.01) ? (static_cast<double>(window_frames_) / win_dt_s) : 0.0;
    double win_guest_fps = (win_dt_s > 0.01) ? (static_cast<double>(window_guest_frames_) / win_dt_s) : 0.0;
    double sess_dt_s = (session_start_ns_ > 0) ? static_cast<double>(now - session_start_ns_) / 1e9 : win_dt_s;
    double sess_fps = (sess_dt_s > 0.01) ? (static_cast<double>(frame_seq_) / sess_dt_s) : win_fps;

    /* Window stats for live logcat monitoring */
    double wp50 = percentile(win_pose_to_submit_, 0.50);
    double wp99 = percentile(win_pose_to_submit_, 0.99);
    double wh50 = percentile(win_host_added_, 0.50);
    double wh99 = percentile(win_host_added_, 0.99);
    double wg50 = percentile(win_guest_render_, 0.50);
    double wgpu50 = percentile(win_gpu_ms_, 0.50);
    double sgpu50 = percentile(sess_gpu_ms_, 0.50);
    const uint32_t rep_active_w = (last_active_eye_w_ > 0) ? last_active_eye_w_ : eye_width_;
    const uint32_t rep_active_h = (last_active_eye_h_ > 0) ? last_active_eye_h_ : eye_height_;

    /* Full-session stats for S4(a)-(c) 300s JSON audit */
    double sp50 = percentile(sess_pose_to_submit_, 0.50);
    double sp90 = percentile(sess_pose_to_submit_, 0.90);
    double sp95 = percentile(sess_pose_to_submit_, 0.95);
    double sp99 = percentile(sess_pose_to_submit_, 0.99);
    double spmax = percentile(sess_pose_to_submit_, 1.00);

    double sh50 = percentile(sess_host_added_, 0.50);
    double sh95 = percentile(sess_host_added_, 0.95);
    double sh99 = percentile(sess_host_added_, 0.99);
    double shmax = percentile(sess_host_added_, 1.00);

    double sw50 = percentile(sess_host_wake_to_end_, 0.50);
    double sw95 = percentile(sess_host_wake_to_end_, 0.95);
    double sw99 = percentile(sess_host_wake_to_end_, 0.99);
    double swmax = percentile(sess_host_wake_to_end_, 1.00);

    double sg50 = percentile(sess_guest_render_, 0.50);
    double sg95 = percentile(sess_guest_render_, 0.95);
    double sg99 = percentile(sess_guest_render_, 0.99);

    uint64_t ring_underruns = audio ? audio->ring_underruns() : (shm ? shm->audio.underrun_count : 0);
    uint64_t active_underruns = audio ? audio->active_underruns() : 0;
    uint64_t ring_empty_cbs = audio ? audio->ring_empty_callbacks() : 0;
    int32_t aaudio_xruns = audio ? audio->xrun_delta() : 0;
    uint64_t total_underruns = ring_underruns + static_cast<uint64_t>(aaudio_xruns);
    double gaze_pct = (frame_seq_ > 0)
                          ? (100.0 * static_cast<double>(gaze_valid_frames_) / static_cast<double>(frame_seq_))
                          : 0.0;
    double gaze_age_p50 = percentile(sess_gaze_age_ms_, 0.50);

    XLOGI("S4_PERF mode=%s fps=%.2f (sess=%.2f %.1fs) host_added_ms[p50=%.2f p99=%.2f sess_p99=%.2f wake_p99=%.2f] "
          "p2s_ms[p50=%.2f p99=%.2f] guest_ms_p50=%.2f gpu_ms_p50=%.2f res=%ux%u frames=%llu/%llu timeouts=%llu repeated=%llu late=%llu "
          "guest_fps=%.2f gaze=%.1f%% (%llu age=%.1fms) audio_active_underruns=%llu empty=%llu (ring=%llu xrun=%d)",
          launch_mode_.c_str(), win_fps, sess_fps, sess_dt_s,
          wh50, wh99, sh99, sw99, wp50, wp99, wg50, wgpu50,
          rep_active_w, rep_active_h,
          (unsigned long long)guest_frames_, (unsigned long long)frame_seq_,
          (unsigned long long)guest_timeouts_, (unsigned long long)repeated_frames_,
          (unsigned long long)late_frames_,
          win_guest_fps,
          gaze_pct, (unsigned long long)gaze_valid_frames_, gaze_age_p50,
          (unsigned long long)active_underruns, (unsigned long long)ring_empty_cbs,
          (unsigned long long)ring_underruns, aaudio_xruns);

    if (!metrics_json_path_.empty()) {
        bool host_gate = (sess_fps >= static_cast<double>(active_refresh_rate_) - 0.5 &&
                          sh99 <= 2.0 && guest_timeouts_ == 0 && guest_frames_ > 0);
        std::string tmp = metrics_json_path_ + ".tmp";
        FILE *f = std::fopen(tmp.c_str(), "w");
        if (f) {
            std::fprintf(f,
                "{\n"
                "  \"package\": \"org.plyx.runtime\",\n"
                "  \"launch_mode\": \"%s\",\n"
                "  \"eye_width\": %u,\n"
                "  \"eye_height\": %u,\n"
                "  \"active_eye_width\": %u,\n"
                "  \"active_eye_height\": %u,\n"
                "  \"render_percent\": %u,\n"
                "  \"wake_lead_ms\": %u,\n"
                "  \"sharpen_mode\": \"%s\",\n"
                "  \"layer_settings_enabled\": %s,\n"
                "  \"target_refresh_hz\": %.2f,\n"
                "  \"delivered_fps\": %.2f,\n"
                "  \"window_fps\": %.2f,\n"
                "  \"window_guest_fps\": %.2f,\n"
                "  \"duration_s\": %.2f,\n"
                "  \"host_added_latency_ms\": {\"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f, \"count\": %zu},\n"
                "  \"host_wake_to_endframe_ms\": {\"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f, \"count\": %zu},\n"
                "  \"pose_to_submit_ms\": {\"p50\": %.3f, \"p90\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f, \"count\": %zu},\n"
                "  \"guest_render_ms_p50\": %.3f,\n"
                "  \"guest_render_ms\": {\"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f},\n"
                "  \"gpu_render_ms_p50\": %.3f,\n"
                "  \"total_frames\": %llu,\n"
                "  \"guest_frames\": %llu,\n"
                "  \"guest_timeouts\": %llu,\n"
                "  \"repeated_frames\": %llu,\n"
                "  \"late_frames\": %llu,\n"
                "  \"eye_gaze_permission_granted\": %s,\n"
                "  \"eye_gaze_supported\": %s,\n"
                "  \"eye_gaze_valid_frames\": %llu,\n"
                "  \"eye_gaze_valid_frames_pct\": %.2f,\n"
                "  \"gaze_age_ms_p50\": %.3f,\n"
                "  \"gaze_vergence_diopters\": %.3f,\n"
                "  \"gaze_deadband_deg\": %.3f,\n"
                "  \"audio_aaudio_started\": %s,\n"
                "  \"audio_ring_underruns\": %llu,\n"
                "  \"audio_active_underruns\": %llu,\n"
                "  \"audio_ring_empty_callbacks\": %llu,\n"
                "  \"audio_aaudio_xruns_delta\": %d,\n"
                "  \"audio_underruns\": %llu,\n"
                "  \"s4_host_latency_gate_pass\": %s,\n"
                "  \"s4_latency_gate_pass\": %s\n"
                "}\n",
                launch_mode_.c_str(),
                eye_width_, eye_height_, rep_active_w, rep_active_h,
                render_percent_, wake_lead_ms_, sharpen_mode_.c_str(),
                layer_settings_enabled_ ? "true" : "false",
                active_refresh_rate_, sess_fps, win_fps, win_guest_fps, sess_dt_s,
                sh50, sh95, sh99, shmax, sess_host_added_.size(),
                sw50, sw95, sw99, swmax, sess_host_wake_to_end_.size(),
                sp50, sp90, sp95, sp99, spmax, sess_pose_to_submit_.size(),
                sg50, sg50, sg95, sg99,
                sgpu50,
                (unsigned long long)frame_seq_,
                (unsigned long long)guest_frames_,
                (unsigned long long)guest_timeouts_,
                (unsigned long long)repeated_frames_,
                (unsigned long long)late_frames_,
                eye_gaze_perm_granted_ ? "true" : "false",
                eye_gaze_supported_ ? "true" : "false",
                (unsigned long long)gaze_valid_frames_,
                gaze_pct,
                gaze_age_p50,
                gaze_vergence_diopters_,
                gaze_deadband_deg_,
                (audio && audio->is_running()) ? "true" : "false",
                (unsigned long long)ring_underruns,
                (unsigned long long)active_underruns,
                (unsigned long long)ring_empty_cbs,
                aaudio_xruns,
                (unsigned long long)total_underruns,
                host_gate ? "true" : "false",
                host_gate ? "true" : "false");
            std::fclose(f);
            std::rename(tmp.c_str(), metrics_json_path_.c_str());
        }
    }

    win_pose_to_submit_.clear();
    win_host_added_.clear();
    win_host_wake_to_end_.clear();
    win_guest_render_.clear();
    win_gpu_ms_.clear();
    window_frames_ = 0;
    window_guest_frames_ = 0;
    window_start_ns_ = now;
}

void XrSessionHost::shutdown() {
    close_pending_gpu_fences();
    /* Destroy VkFramebuffer/VkImageView wrappers referencing OpenXR swapchain images BEFORE xrDestroySwapchain */
    compositor_.release_swapchain_targets();
    if (hud_swapchain_.handle != XR_NULL_HANDLE) {
        xrDestroySwapchain(hud_swapchain_.handle);
        hud_swapchain_.handle = XR_NULL_HANDLE;
    }
    for (int e = 0; e < PICO_EYE_COUNT; ++e) {
        if (swapchains_[e].handle != XR_NULL_HANDLE) {
            xrDestroySwapchain(swapchains_[e].handle);
            swapchains_[e].handle = XR_NULL_HANDLE;
        }
    }
    for (int h = 0; h < PICO_HAND_COUNT; ++h) {
        if (grip_spaces_[h] != XR_NULL_HANDLE) xrDestroySpace(grip_spaces_[h]);
        if (aim_spaces_[h] != XR_NULL_HANDLE) xrDestroySpace(aim_spaces_[h]);
        grip_spaces_[h] = XR_NULL_HANDLE;
        aim_spaces_[h] = XR_NULL_HANDLE;
    }
    if (gaze_space_ != XR_NULL_HANDLE) { xrDestroySpace(gaze_space_); gaze_space_ = XR_NULL_HANDLE; }
    if (action_set_ != XR_NULL_HANDLE) { xrDestroyActionSet(action_set_); action_set_ = XR_NULL_HANDLE; }
    if (app_space_ != XR_NULL_HANDLE) { xrDestroySpace(app_space_); app_space_ = XR_NULL_HANDLE; }
    if (local_space_ != XR_NULL_HANDLE) { xrDestroySpace(local_space_); local_space_ = XR_NULL_HANDLE; }
    if (view_space_ != XR_NULL_HANDLE) { xrDestroySpace(view_space_); view_space_ = XR_NULL_HANDLE; }
    if (session_ != XR_NULL_HANDLE) { xrDestroySession(session_); session_ = XR_NULL_HANDLE; }
    compositor_.shutdown();
    if (instance_ != XR_NULL_HANDLE) { xrDestroyInstance(instance_); instance_ = XR_NULL_HANDLE; }
    session_running_ = false;
}

} // namespace pico_host
