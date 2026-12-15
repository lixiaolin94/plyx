#include "xr_session.h"
#include "audio_consumer.h"
#include "pico_xr_ipc.h"

#include <android/log.h>
#include <android_native_app_glue.h>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <jni.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#define HLOGI(...) __android_log_print(ANDROID_LOG_INFO, "PicoXRHost", __VA_ARGS__)
#define HLOGW(...) __android_log_print(ANDROID_LOG_WARN, "PicoXRHost", __VA_ARGS__)
#define HLOGE(...) __android_log_print(ANDROID_LOG_ERROR, "PicoXRHost", __VA_ARGS__)

namespace {

struct AppPaths {
    std::string files_dir;
    std::string native_lib_dir;
    bool        eye_tracking_granted = false;
    jclass      activity_cls = nullptr; /* Global ref to PicoHostActivity */
};

AppPaths query_app_paths(JavaVM *vm, jobject activity) {
    AppPaths out;
    JNIEnv *env = nullptr;
    bool attached = false;
    if (vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return out;
        attached = true;
    }

    jclass act_cls = env->GetObjectClass(activity);
    if (act_cls) {
        out.activity_cls = static_cast<jclass>(env->NewGlobalRef(act_cls));
    }
    jmethodID m_files = env->GetMethodID(act_cls, "getFilesDir", "()Ljava/io/File;");
    if (m_files) {
        jobject fobj = env->CallObjectMethod(activity, m_files);
        if (fobj) {
            jclass fcls = env->GetObjectClass(fobj);
            jmethodID m_abs = env->GetMethodID(fcls, "getAbsolutePath", "()Ljava/lang/String;");
            auto jstr = static_cast<jstring>(env->CallObjectMethod(fobj, m_abs));
            if (jstr) {
                const char *s = env->GetStringUTFChars(jstr, nullptr);
                if (s) { out.files_dir = s; env->ReleaseStringUTFChars(jstr, s); }
                env->DeleteLocalRef(jstr);
            }
            env->DeleteLocalRef(fcls);
            env->DeleteLocalRef(fobj);
        }
    }

    jmethodID m_ai = env->GetMethodID(act_cls, "getApplicationInfo",
                                      "()Landroid/content/pm/ApplicationInfo;");
    if (m_ai) {
        jobject ai = env->CallObjectMethod(activity, m_ai);
        if (ai) {
            jclass aicls = env->GetObjectClass(ai);
            jfieldID f_nld = env->GetFieldID(aicls, "nativeLibraryDir", "Ljava/lang/String;");
            if (f_nld) {
                auto jstr = static_cast<jstring>(env->GetObjectField(ai, f_nld));
                if (jstr) {
                    const char *s = env->GetStringUTFChars(jstr, nullptr);
                    if (s) { out.native_lib_dir = s; env->ReleaseStringUTFChars(jstr, s); }
                    env->DeleteLocalRef(jstr);
                }
            }
            env->DeleteLocalRef(aicls);
            env->DeleteLocalRef(ai);
        }
    }

    /* Check pre-granted com.picovr.permission.EYE_TRACKING (via adb shell pm grant) */
    jmethodID m_perm = env->GetMethodID(act_cls, "checkSelfPermission", "(Ljava/lang/String;)I");
    if (m_perm) {
        jstring jp = env->NewStringUTF("com.picovr.permission.EYE_TRACKING");
        jint granted = env->CallIntMethod(activity, m_perm, jp);
        out.eye_tracking_granted = (granted == 0);
        env->DeleteLocalRef(jp);
    }
    env->DeleteLocalRef(act_cls);

    if (attached) vm->DetachCurrentThread();
    return out;
}

void release_activity_cls_ref(JavaVM *vm, jclass cls) {
    if (!vm || !cls) return;
    JNIEnv *env = nullptr;
    bool attached = false;
    if (vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    }
    env->DeleteGlobalRef(cls);
    if (attached) vm->DetachCurrentThread();
}

uint32_t read_u32_file(const std::string &path, uint32_t def_val) {
    FILE *f = std::fopen(path.c_str(), "r");
    if (!f) return def_val;
    unsigned int v = def_val;
    if (std::fscanf(f, "%u", &v) != 1) v = def_val;
    std::fclose(f);
    return static_cast<uint32_t>(v);
}

std::string read_trimmed_file(const std::string &path, const std::string &def_val) {
    FILE *f = std::fopen(path.c_str(), "r");
    if (!f) return def_val;
    char buf[256] = {};
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    std::string s(buf, n);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) i++;
    s.erase(0, i);
    return s.empty() ? def_val : s;
}

bool file_executable(const std::string &p) {
    return !p.empty() && access(p.c_str(), X_OK) == 0;
}

bool file_exists(const std::string &p) {
    return !p.empty() && access(p.c_str(), R_OK) == 0;
}

void write_file_atomic(const std::string &path, const std::string &content) {
    std::string tmp = path + ".host." + std::to_string((long)getpid()) + ".tmp";
    FILE *f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
        f = std::fopen(path.c_str(), "wb");
        if (!f) return;
        std::fwrite(content.data(), 1, content.size(), f);
        std::fclose(f);
        return;
    }
    std::fwrite(content.data(), 1, content.size(), f);
    std::fflush(f);
    fsync(fileno(f));
    std::fclose(f);
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        unlink(tmp.c_str());
    }
}

std::string resolve_launch_mode(const AppPaths &paths) {
    std::string explicit_mode = read_trimmed_file(paths.files_dir + "/launch_mode", "");
    if (!explicit_mode.empty()) return explicit_mode;
    /* Default to hlvr whenever open-source PLyx runtime (xrizer vrclient.so + run_plyx.sh) is extracted.
     * run_plyx.sh stages Valve's unmodified ARM64 binaries from /sdcard/PLyx/game/ on first launch. */
    bool has_hlvr = file_exists(paths.files_dir + "/guest_runtime/xrizer/bin/linuxarm64/vrclient.so") &&
                    file_exists(paths.files_dir + "/guest_runtime/run_plyx.sh");
    return has_hlvr ? "hlvr" : "synth_10ms";
}

pid_t spawn_hlvr_guest(const AppPaths &paths, const std::string &sock_path,
                       const std::string &audio_sock_path,
                       uint32_t eye_w, uint32_t eye_h,
                       uint32_t refresh_hz) {
    std::string script_path = paths.files_dir + "/guest_runtime/run_plyx.sh";
    std::string log_path = paths.files_dir + "/hlvr.log";

    if (!file_exists(script_path)) {
        HLOGE("PLyx launch script missing at %s", script_path.c_str());
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        HLOGE("fork() for hlvr failed: %d", errno);
        return -1;
    }
    if (pid == 0) {
        int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (log_fd >= 0) {
            dup2(log_fd, STDOUT_FILENO);
            dup2(log_fd, STDERR_FILENO);
            close(log_fd);
        }
        setenv("PICO_FILES_DIR", paths.files_dir.c_str(), 1);
        setenv("PICO_NATIVE_LIB_DIR", paths.native_lib_dir.c_str(), 1);
        setenv("PICO_XR_SOCK", sock_path.c_str(), 1);
        setenv("PICO_AUDIO_SOCK", audio_sock_path.c_str(), 1);
        setenv("PICO_EYE_WIDTH", std::to_string(eye_w).c_str(), 1);
        setenv("PICO_EYE_HEIGHT", std::to_string(eye_h).c_str(), 1);
        setenv("PICO_REFRESH_HZ", std::to_string(refresh_hz).c_str(), 1);

        char *argv[] = {
            const_cast<char *>("/system/bin/sh"),
            const_cast<char *>(script_path.c_str()),
            nullptr
        };
        execv("/system/bin/sh", argv);
        _exit(127);
    }

    HLOGI("Spawned S5 Half-Life: Alyx guest pid=%d via %s (log=%s)",
          (int)pid, script_path.c_str(), log_path.c_str());
    return pid;
}

pid_t spawn_hello_guest(const AppPaths &paths, const std::string &sock_path,
                        const std::string &audio_sock_path,
                        const std::string &launch_mode) {
    std::string pico_exec = paths.native_lib_dir + "/libpico_exec.so";
    std::string ld_linux  = paths.native_lib_dir + "/libld_linux.so";
    std::string guest_bin = paths.native_lib_dir + "/libhello_xr_guest.so";
    std::string rt_dir    = paths.files_dir + "/guest_runtime";
    std::string rt_lib    = rt_dir + "/lib";
    std::string icd_json  = rt_dir + "/turnip_icd.json";
    std::string log_path  = paths.files_dir + "/s4_guest.log";

    if (!file_executable(guest_bin)) {
        HLOGW("Guest binary not present/executable at %s; running host-only mode", guest_bin.c_str());
        return -1;
    }
    if (!file_executable(ld_linux)) {
        HLOGW("glibc dynamic linker not present at %s; cannot launch glibc guest", ld_linux.c_str());
        return -1;
    }

    std::string synth_ms = (launch_mode == "synth_10ms")
                               ? read_trimmed_file(paths.files_dir + "/s4_synth_gpu_ms", "10.5")
                               : "0";

    pid_t pid = fork();
    if (pid < 0) {
        HLOGE("fork() failed: %d", errno);
        return -1;
    }
    if (pid == 0) {
        int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (log_fd >= 0) {
            dup2(log_fd, STDOUT_FILENO);
            dup2(log_fd, STDERR_FILENO);
            close(log_fd);
        }

        setenv("PICO_XR_SOCK", sock_path.c_str(), 1);
        setenv("PICO_AUDIO_SOCK", audio_sock_path.c_str(), 1);
        setenv("PICO_S4_LOG", log_path.c_str(), 1);
        setenv("S4_SYNTH_GPU_MS", synth_ms.c_str(), 1);
        std::string g_metrics = paths.files_dir + "/s4_guest_gpu_metrics.json";
        setenv("S4_GUEST_METRICS_JSON", g_metrics.c_str(), 1);
        setenv("GLIBC_TUNABLES", "glibc.pthread.rseq=0", 1);

        std::string tmp_dir = paths.files_dir + "/tmp";
        std::string cache_dir = paths.files_dir + "/mesa_cache";
        mkdir(tmp_dir.c_str(), 0755);
        mkdir(cache_dir.c_str(), 0755);
        setenv("QUEST_TMP_DIR", tmp_dir.c_str(), 1);
        setenv("TMPDIR", tmp_dir.c_str(), 1);
        setenv("HOME", paths.files_dir.c_str(), 1);
        setenv("XDG_CACHE_HOME", cache_dir.c_str(), 1);
        setenv("XDG_RUNTIME_DIR", tmp_dir.c_str(), 1);
        if (file_exists(icd_json)) {
            setenv("VK_ICD_FILENAMES", icd_json.c_str(), 1);
            setenv("VK_DRIVER_FILES", icd_json.c_str(), 1);
        }
        std::string plat_so = rt_lib + "/libpico_platform.so";
        if (file_exists(plat_so)) {
            setenv("LD_PRELOAD", plat_so.c_str(), 1);
            setenv("PICO_NO_ASYNC_PIPE", "1", 1);
            setenv("PICO_NO_SDL_HEADLESS", "1", 1);
        }
        setenv("TU_DEBUG", "noconform,nolrz", 1);
        setenv("MESA_SHADER_CACHE_DIR", cache_dir.c_str(), 1);

        std::string lib_path = rt_lib + ":" + rt_dir;
        std::vector<char *> argv;
        if (file_executable(pico_exec)) {
            argv.push_back(const_cast<char *>(pico_exec.c_str()));
            argv.push_back(const_cast<char *>(ld_linux.c_str()));
            argv.push_back(const_cast<char *>("--library-path"));
            argv.push_back(const_cast<char *>(lib_path.c_str()));
            argv.push_back(const_cast<char *>(guest_bin.c_str()));
            argv.push_back(nullptr);
            execv(pico_exec.c_str(), argv.data());
        } else {
            argv.push_back(const_cast<char *>(ld_linux.c_str()));
            argv.push_back(const_cast<char *>("--library-path"));
            argv.push_back(const_cast<char *>(lib_path.c_str()));
            argv.push_back(const_cast<char *>(guest_bin.c_str()));
            argv.push_back(nullptr);
            execv(ld_linux.c_str(), argv.data());
        }
        _exit(127);
    }

    HLOGI("Spawned glibc guest pid=%d (mode=%s synth_ms=%s exec=%s)",
          (int)pid, launch_mode.c_str(), synth_ms.c_str(),
          file_executable(pico_exec) ? "libpico_exec.so" : "direct-ld-linux");
    return pid;
}

struct HostAppState {
    bool resumed = false;
    bool has_window = false;
    bool focused = false;
    bool destroy_requested = false;
};

void on_app_cmd(struct android_app *app, int32_t cmd) {
    auto *st = static_cast<HostAppState *>(app->userData);
    if (!st) return;
    switch (cmd) {
        case APP_CMD_RESUME:
            st->resumed = true;
            HLOGI("APP_CMD_RESUME");
            break;
        case APP_CMD_PAUSE:
            st->resumed = false;
            HLOGI("APP_CMD_PAUSE");
            break;
        case APP_CMD_INIT_WINDOW:
            st->has_window = (app->window != nullptr);
            HLOGI("APP_CMD_INIT_WINDOW (window=%p)", (void *)app->window);
            break;
        case APP_CMD_TERM_WINDOW:
            st->has_window = false;
            HLOGI("APP_CMD_TERM_WINDOW");
            break;
        case APP_CMD_GAINED_FOCUS:
            st->focused = true;
            HLOGI("APP_CMD_GAINED_FOCUS");
            break;
        case APP_CMD_LOST_FOCUS:
            st->focused = false;
            HLOGI("APP_CMD_LOST_FOCUS");
            break;
        case APP_CMD_DESTROY:
            st->destroy_requested = true;
            HLOGI("APP_CMD_DESTROY");
            break;
        default:
            break;
    }
}

} // namespace

void android_main(struct android_app *app) {
    HostAppState app_state{};
    app->userData = &app_state;
    app->onAppCmd = on_app_cmd;

    JavaVM *vm = app->activity->vm;
    jobject activity = app->activity->clazz;
    AppPaths paths = query_app_paths(vm, activity);
    std::string launch_mode = resolve_launch_mode(paths);
    HLOGI("org.plyx.runtime (PLyx) starting: mode=%s eye_perm=%d filesDir=%s nativeLibDir=%s",
          launch_mode.c_str(), (int)paths.eye_tracking_granted,
          paths.files_dir.c_str(), paths.native_lib_dir.c_str());

    /* Wait briefly for NativeActivity RESUME + INIT_WINDOW so Pico XRRuntime binds cleanly */
    int64_t wait_deadline = pico_now_ns() + 3000000000LL;
    while (!app_state.destroy_requested && !(app_state.resumed && app_state.has_window) &&
           pico_now_ns() < wait_deadline) {
        int events = 0;
        struct android_poll_source *source = nullptr;
        if (ALooper_pollOnce(20, nullptr, &events, reinterpret_cast<void **>(&source)) >= 0) {
            if (source) source->process(app, source);
            if (app->destroyRequested) app_state.destroy_requested = true;
        }
    }
    if (app_state.destroy_requested) {
        release_activity_cls_ref(vm, paths.activity_cls);
        return;
    }

    /* 1. Create cross-process shared memory */
    int shm_fd = -1;
    void *shm_raw = nullptr;
    std::string shm_fallback = paths.files_dir + "/pico_xr_shm.bin";
    if (pico_shm_create(shm_fallback.c_str(), sizeof(pico_xr_shm_t), &shm_fd, &shm_raw) != 0) {
        HLOGE("pico_shm_create failed");
        release_activity_cls_ref(vm, paths.activity_cls);
        return;
    }
    auto *shm = static_cast<pico_xr_shm_t *>(shm_raw);
    shm->magic = PICO_XR_PROTOCOL_MAGIC;
    shm->version = PICO_XR_PROTOCOL_VERSION;

    /* 2. Initialize OpenXR Host & Vulkan AHardwareBuffer surfaces */
    uint32_t eye_w_override = read_u32_file(paths.files_dir + "/s4_eye_width", 0);
    uint32_t eye_h_override = read_u32_file(paths.files_dir + "/s4_eye_height", 0);
    uint32_t refresh_hz_cfg = file_exists(paths.files_dir + "/refresh_hz")
                                  ? read_u32_file(paths.files_dir + "/refresh_hz", 72)
                                  : read_u32_file("/sdcard/PLyx/refresh_hz", 72);
    uint32_t target_refresh_hz = (refresh_hz_cfg >= 85) ? 90u : 72u;

    uint32_t render_percent = read_u32_file(paths.files_dir + "/render_percent", 84);
    if (!file_exists(paths.files_dir + "/render_percent")) {
        if (file_exists("/sdcard/PLyx/render_percent")) {
            render_percent = read_u32_file("/sdcard/PLyx/render_percent", render_percent);
        } else if (target_refresh_hz == 90u) {
            render_percent = 58u;
        }
    }
    if (render_percent < 40) render_percent = 40;
    if (render_percent > 100) render_percent = 100;
    std::string sharpen_mode = read_trimmed_file(paths.files_dir + "/sharpen_mode", "off");
    bool allow_eye_gaze = paths.eye_tracking_granted ||
                          (read_u32_file(paths.files_dir + "/s4_enable_eye_gaze", 0) != 0);
    std::string metrics_path = paths.files_dir + "/s4_host_metrics.json";

    pico_host::XrSessionHost xr_host;
    xr_host.set_target_refresh_hz(static_cast<float>(target_refresh_hz));
    if (!xr_host.init(vm, activity, paths.activity_cls,
                      eye_w_override, eye_h_override,
                      render_percent, sharpen_mode,
                      allow_eye_gaze, paths.eye_tracking_granted,
                      launch_mode, paths.files_dir, metrics_path, shm)) {
        HLOGE("XrSessionHost::init failed — exiting");
        close(shm_fd);
        pico_shm_unmap(shm_raw, sizeof(pico_xr_shm_t));
        release_activity_cls_ref(vm, paths.activity_cls);
        return;
    }

    int64_t default_timeout_ns = (target_refresh_hz >= 85u) ? 9600000LL : 13000000LL;
    if (file_exists(paths.files_dir + "/s4_guest_timeout_ms")) {
        uint32_t timeout_ms_cfg = read_u32_file(paths.files_dir + "/s4_guest_timeout_ms", 13);
        if (timeout_ms_cfg < 5) timeout_ms_cfg = 5;
        if (timeout_ms_cfg > 50) timeout_ms_cfg = 50;
        xr_host.set_guest_wait_timeout_ns(static_cast<int64_t>(timeout_ms_cfg) * 1000000LL);
    } else {
        xr_host.set_guest_wait_timeout_ns(default_timeout_ns);
    }

    /* 3. Open AAudio low-latency consumer (armed; starts cleanly after 2-3 periods pre-buffered!) */
    pico_host::AudioConsumer audio;
    audio.open(shm);

    /* 4. Dedicated audio SHM handoff socket ($PICO_AUDIO_SOCK) for clean-room libasound.so.2 */
    std::string audio_sock_path = paths.files_dir + "/pico_audio.sock";
    int audio_listen_fd = pico_ipc_listen(audio_sock_path.c_str());
    std::atomic<bool> audio_srv_stop{false};
    std::thread audio_srv_thread;
    if (audio_listen_fd >= 0) {
        audio_srv_thread = std::thread([audio_listen_fd, shm_fd, &audio_srv_stop]() {
            while (!audio_srv_stop.load(std::memory_order_acquire)) {
                int cfd = pico_ipc_accept(audio_listen_fd, 100);
                if (cfd < 0) continue;
                pico_ipc_ctrl_msg_t hello{};
                hello.magic = PICO_XR_PROTOCOL_MAGIC;
                hello.type = PICO_IPC_MSG_HELLO;
                hello.num_fds = 1;
                hello.param0 = PICO_AUDIO_SAMPLE_RATE;
                hello.param1 = PICO_AUDIO_CHANNELS;
                if (pico_ipc_send_msg(cfd, &hello, &shm_fd, 1) == 0) {
                    HLOGI("Served shm_fd to libasound.so.2 audio bridge client");
                }
                close(cfd);
            }
        });
    }

    /* 5. Open AF_UNIX XR IPC server & spawn selected guest mode */
    std::string sock_path = paths.files_dir + "/pico_xr.sock";
    int listen_fd = pico_ipc_listen(sock_path.c_str());
    int conn_fd = -1;
    bool guest_ready = false;
    bool in_fatal_boot_error = false;
    bool finishing_activity = false;
    pid_t guest_pid = -1;

    if (listen_fd >= 0) {
        HLOGI("IPC server listening on %s (audio=%s)", sock_path.c_str(), audio_sock_path.c_str());
        std::string pre_stage = read_trimmed_file(paths.files_dir + "/boot_stage.txt", "");
        if (launch_mode == "hlvr") {
            if (pre_stage.rfind("ERR:RUNTIME_CORRUPT", 0) == 0) {
                HLOGE("Runtime extraction failed prior to spawn (%s); displaying error HUD",
                      pre_stage.c_str());
                in_fatal_boot_error = true;
                xr_host.notify_boot_error();
            } else {
                guest_pid = spawn_hlvr_guest(paths, sock_path, audio_sock_path,
                                             xr_host.eye_width(), xr_host.eye_height(),
                                             static_cast<uint32_t>(xr_host.refresh_rate_hz() + 0.5f));
                if (guest_pid < 0) {
                    if (pre_stage.rfind("ERR:", 0) != 0) {
                        write_file_atomic(paths.files_dir + "/boot_stage.txt",
                                          "ERR:RUNTIME_CORRUPT|spawn_failed\n");
                    }
                    in_fatal_boot_error = true;
                    xr_host.notify_boot_error();
                }
            }
        } else {
            guest_pid = spawn_hello_guest(paths, sock_path, audio_sock_path, launch_mode);
        }
    } else {
        HLOGE("pico_ipc_listen(%s) failed: %d", sock_path.c_str(), listen_fd);
        write_file_atomic(paths.files_dir + "/boot_stage.txt",
                          "ERR:RUNTIME_CORRUPT|ipc_listen_failed\n");
        in_fatal_boot_error = true;
        xr_host.notify_boot_error();
    }

    /* 6. Main Android + OpenXR 72 Hz loop */
    bool xr_exit = false;
    while (!app_state.destroy_requested && !xr_exit) {
        int events = 0;
        struct android_poll_source *source = nullptr;
        int timeout_ms = xr_host.is_session_running() ? 0 : 10;
        while (ALooper_pollOnce(timeout_ms, nullptr, &events,
                                reinterpret_cast<void **>(&source)) >= 0) {
            if (source) source->process(app, source);
            if (app->destroyRequested) {
                app_state.destroy_requested = true;
                break;
            }
            timeout_ms = 0;
        }

        /* Start AAudio cleanly as soon as guest has pre-buffered 2-3 periods */
        audio.poll_start();

        /* Non-blocking accept of glibc guest IPC client */
        if (listen_fd >= 0 && conn_fd < 0) {
            int cfd = pico_ipc_accept(listen_fd, 0);
            if (cfd >= 0) {
                conn_fd = cfd;
                guest_ready = false;
                HLOGI("Accepted glibc guest IPC connection (fd=%d)", conn_fd);

                pico_ipc_ctrl_msg_t hello{};
                hello.magic = PICO_XR_PROTOCOL_MAGIC;
                hello.type = PICO_IPC_MSG_HELLO;
                hello.num_fds = 1;
                hello.param0 = xr_host.eye_width();
                hello.param1 = xr_host.eye_height();
                if (pico_ipc_send_msg(conn_fd, &hello, &shm_fd, 1) != 0) {
                    HLOGE("Failed sending HELLO+shm_fd to guest");
                    close(conn_fd);
                    conn_fd = -1;
                } else {
                    int dmabuf_fds[PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT];
                    if (xr_host.compositor().dup_dmabuf_fds(dmabuf_fds)) {
                        pico_ipc_ctrl_msg_t db_msg{};
                        db_msg.magic = PICO_XR_PROTOCOL_MAGIC;
                        db_msg.type = PICO_IPC_MSG_DMABUF_SLOTS;
                        db_msg.num_fds = PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT;
                        int sr = pico_ipc_send_msg(conn_fd, &db_msg, dmabuf_fds,
                                                   PICO_SWAPCHAIN_SLOTS * PICO_EYE_COUNT);
                        for (int fd : dmabuf_fds) close(fd);
                        if (sr != 0) {
                            HLOGE("Failed sending DMABUF_SLOTS to guest");
                            close(conn_fd);
                            conn_fd = -1;
                        } else {
                            HLOGI("Sent 6 AHardwareBuffer DMA-BUF fds to guest");
                        }
                    }
                }
            }
        }

        /* Wait non-blocking for GUEST_READY handshake */
        if (conn_fd >= 0 && !guest_ready) {
            pico_ipc_ctrl_msg_t ctrl{};
            int nfds = 0;
            int r = pico_ipc_recv_msg(conn_fd, &ctrl, nullptr, 0, &nfds, 1);
            if (r == 0 && ctrl.magic == PICO_XR_PROTOCOL_MAGIC &&
                ctrl.type == PICO_IPC_MSG_GUEST_READY) {
                guest_ready = true;
                HLOGI("Guest reported READY (mode=%u)!", ctrl.param0);
            } else if (r == -EPIPE) {
                HLOGW("Guest disconnected before READY");
                close(conn_fd);
                conn_fd = -1;
            }
        }

        /* Monitor guest child process exit without blocking */
        if (guest_pid > 0) {
            int st = 0;
            pid_t wp = waitpid(guest_pid, &st, WNOHANG);
            if (wp == guest_pid) {
                std::string exit_detail;
                bool clean_exit = false;
                if (WIFEXITED(st)) {
                    int code = WEXITSTATUS(st);
                    clean_exit = (code == 0);
                    exit_detail = "code=" + std::to_string(code);
                    HLOGE("Guest pid=%d exited with status=%d", (int)guest_pid, code);
                } else if (WIFSIGNALED(st)) {
                    int sig = WTERMSIG(st);
                    exit_detail = "signal=" + std::to_string(sig);
                    HLOGE("Guest pid=%d killed by signal=%d", (int)guest_pid, sig);
                } else {
                    exit_detail = "unknown";
                    HLOGE("Guest pid=%d exited (raw status=%d)", (int)guest_pid, st);
                }
                guest_pid = -1;
                if (conn_fd >= 0) { close(conn_fd); conn_fd = -1; }
                guest_ready = false;

                if (xr_host.ever_had_submit() && clean_exit) {
                    HLOGI("Guest exited cleanly after gameplay; requesting activity finish");
                    if (!finishing_activity) {
                        ANativeActivity_finish(app->activity);
                        finishing_activity = true;
                    }
                } else if (launch_mode == "hlvr") {
                    std::string cur_stage = read_trimmed_file(paths.files_dir + "/boot_stage.txt", "");
                    if (cur_stage.rfind("ERR:", 0) != 0) {
                        std::string err_prefix = xr_host.ever_had_submit()
                                                     ? "ERR:GUEST_CRASHED|"
                                                     : "ERR:GUEST_EXITED|";
                        write_file_atomic(paths.files_dir + "/boot_stage.txt",
                                          err_prefix + exit_detail + "\n");
                        HLOGE("Watchdog promoted silent guest exit to %s%s",
                              err_prefix.c_str(), exit_detail.c_str());
                    }
                    in_fatal_boot_error = true;
                    xr_host.notify_boot_error();
                }
            }
        }

        /* When sitting on a fatal preflight/error card and user presses Home (APP_CMD_PAUSE),
         * finish this activity cleanly so relaunching PLyx after fixing permissions/assets runs
         * a fresh onCreate() + preflight check instead of resuming the stale error card. */
        if (in_fatal_boot_error && !finishing_activity && !app_state.resumed) {
            HLOGI("Activity paused while in fatal error state; finishing for clean relaunch");
            ANativeActivity_finish(app->activity);
            finishing_activity = true;
        }

        xr_host.poll_events(&xr_exit);
        if (xr_host.is_session_running()) {
            xr_host.tick_frame(shm, conn_fd, guest_ready, &audio);
        }
    }

    /* Clean shutdown */
    HLOGI("Shutting down org.plyx.runtime (PLyx)");
    pico_atomic_store_u32(&shm->host_flags, PICO_HOST_SHUTDOWN_REQUESTED);
    pico_futex_wake_u32(&shm->host_frame_seq32, 4);

    audio_srv_stop.store(true, std::memory_order_release);
    if (audio_listen_fd >= 0) {
        shutdown(audio_listen_fd, SHUT_RDWR);
        close(audio_listen_fd);
    }
    if (audio_srv_thread.joinable()) audio_srv_thread.join();
    unlink(audio_sock_path.c_str());

    if (conn_fd >= 0) {
        pico_ipc_ctrl_msg_t bye{};
        bye.magic = PICO_XR_PROTOCOL_MAGIC;
        bye.type = PICO_IPC_MSG_SHUTDOWN;
        pico_ipc_send_msg(conn_fd, &bye, nullptr, 0);
        close(conn_fd);
    }
    if (listen_fd >= 0) close(listen_fd);
    unlink(sock_path.c_str());

    if (guest_pid > 0) {
        kill(guest_pid, SIGTERM);
        int status = 0;
        waitpid(guest_pid, &status, WNOHANG);
    }

    audio.stop();
    xr_host.shutdown();
    release_activity_cls_ref(vm, paths.activity_cls);
    close(shm_fd);
    pico_shm_unmap(shm_raw, sizeof(pico_xr_shm_t));
}
