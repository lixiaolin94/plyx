/*
 * pico_alsa_bridge.c — Clean-room ALSA libasound.so.2 bridge for PLyx (Stage S4/S5)
 *
 * Zero-dependency C11 implementation exporting all 38 snd_* symbols dynamically
 * loaded by Valve's ARM64 libSDL2.so. Streams 48 kHz stereo float32 PCM lock-free
 * into pico_xr_shm_t::audio for the Bionic AAudio consumer in org.plyx.runtime.
 */

#define _GNU_SOURCE
#include "pico_xr_protocol.h"
#include "pico_xr_ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define ALSA_EXPORT __attribute__((visibility("default")))

#ifndef ESTRPIPE
#define ESTRPIPE 86
#endif

/* Standard Linux ALSA ABI types & enum values */
typedef unsigned long snd_pcm_uframes_t;
typedef long          snd_pcm_sframes_t;
typedef int           snd_pcm_stream_t;
typedef int           snd_pcm_access_t;
typedef int           snd_pcm_format_t;

enum {
    PICO_ALSA_STREAM_PLAYBACK = 0,
    PICO_ALSA_STREAM_CAPTURE  = 1,
};

enum {
    PICO_ALSA_ACCESS_RW_INTERLEAVED = 3,
};

enum {
    PICO_ALSA_FMT_S8       = 0,
    PICO_ALSA_FMT_U8       = 1,
    PICO_ALSA_FMT_S16_LE   = 2,
    PICO_ALSA_FMT_S16_BE   = 3,
    PICO_ALSA_FMT_U16_LE   = 4,
    PICO_ALSA_FMT_S32_LE   = 10,
    PICO_ALSA_FMT_FLOAT_LE = 14,
};

enum {
    PICO_CHMAP_UNKNOWN = 0,
    PICO_CHMAP_FL      = 3,
    PICO_CHMAP_FR      = 4,
};

typedef struct snd_pcm_chmap {
    unsigned int channels;
    unsigned int pos[0];
} snd_pcm_chmap_t;

typedef struct snd_pcm_hw_params {
    snd_pcm_access_t  access;
    snd_pcm_format_t  format;
    unsigned int      channels;
    unsigned int      rate;
    snd_pcm_uframes_t period_size;
    unsigned int      periods;
    snd_pcm_uframes_t buffer_size;
    uint32_t          _reserved[8];
} snd_pcm_hw_params_t;

typedef struct snd_pcm_sw_params {
    snd_pcm_uframes_t start_threshold;
    snd_pcm_uframes_t avail_min;
    uint32_t          _reserved[6];
} snd_pcm_sw_params_t;

typedef struct snd_pcm {
    snd_pcm_stream_t   stream;
    int                nonblock;
    int                prepared;

    /* Negotiated stream configuration */
    snd_pcm_access_t   access;
    snd_pcm_format_t   format;
    unsigned int       channels;
    unsigned int       rate;
    snd_pcm_uframes_t  period_size;
    unsigned int       periods;
    snd_pcm_uframes_t  buffer_size;
    snd_pcm_uframes_t  start_threshold;
    snd_pcm_uframes_t  avail_min;

    /* Shared memory mapping (host AAudio ring) or local fallback */
    pico_xr_shm_t     *shm;
    pico_audio_ring_t *ring;
    pico_audio_ring_t  local_ring;
    int                owns_shm_map;
    int                local_mode;

    /* Monotonic clock pacing state for local/offline mode & overrun guard */
    int64_t            clock_origin_ns;
    uint64_t           clock_origin_read;
    uint64_t           total_written_frames;
} snd_pcm_t;

/* ----------------------------------------------------------------------------
 * Internal helpers
 * ---------------------------------------------------------------------------- */

static void sleep_us(int64_t us) {
    if (us <= 0) return;
    struct timespec req;
    req.tv_sec = (time_t)(us / 1000000LL);
    req.tv_nsec = (long)((us % 1000000LL) * 1000LL);
    nanosleep(&req, NULL);
}

static int connect_host_audio_shm(snd_pcm_t *pcm) {
    /* Primary path: connect to org.plyx.runtime $PICO_AUDIO_SOCK and receive shm_fd */
    const char *sock_path = getenv("PICO_AUDIO_SOCK");
    if (sock_path && sock_path[0] != '\0') {
        int sfd = pico_ipc_connect(sock_path, 3000);
        if (sfd >= 0) {
            pico_ipc_ctrl_msg_t msg;
            int rx_fds[4] = {-1, -1, -1, -1};
            int nfds = 0;
            int r = pico_ipc_recv_msg(sfd, &msg, rx_fds, 4, &nfds, 0);
            close(sfd);
            if (r == 0 && msg.magic == PICO_XR_PROTOCOL_MAGIC &&
                msg.type == PICO_IPC_MSG_HELLO && nfds >= 1 && rx_fds[0] >= 0) {
                void *mapped = NULL;
                int mr = pico_shm_map_fd(rx_fds[0], sizeof(pico_xr_shm_t), &mapped);
                for (int i = 0; i < nfds; ++i) close(rx_fds[i]);
                if (mr == 0 && mapped) {
                    pcm->shm = (pico_xr_shm_t *)mapped;
                    pcm->ring = &pcm->shm->audio;
                    pcm->owns_shm_map = 1;
                    pcm->local_mode = 0;
                    return 0;
                }
            } else {
                for (int i = 0; i < nfds; ++i) {
                    if (rx_fds[i] >= 0) close(rx_fds[i]);
                }
            }
        }
    }

    /* Secondary path: direct file-backed shm (useful for offline/unit tests) */
    const char *shm_path = getenv("PICO_AUDIO_SHM_PATH");
    if (shm_path && shm_path[0] != '\0') {
        int fd = open(shm_path, O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            void *mapped = NULL;
            int mr = pico_shm_map_fd(fd, sizeof(pico_xr_shm_t), &mapped);
            close(fd);
            if (mr == 0 && mapped) {
                pcm->shm = (pico_xr_shm_t *)mapped;
                pcm->ring = &pcm->shm->audio;
                pcm->owns_shm_map = 1;
                pcm->local_mode = 0;
                return 0;
            }
        }
    }

    /* Fallback: local clock-paced ring so standalone processes remain stable */
    memset(&pcm->local_ring, 0, sizeof(pcm->local_ring));
    pcm->local_ring.sample_rate = PICO_AUDIO_SAMPLE_RATE;
    pcm->local_ring.channels = PICO_AUDIO_CHANNELS;
    pcm->shm = NULL;
    pcm->ring = &pcm->local_ring;
    pcm->owns_shm_map = 0;
    pcm->local_mode = 1;
    return 0;
}

static void advance_local_clock_consumer(snd_pcm_t *pcm) {
    if (!pcm || !pcm->local_mode || !pcm->ring) return;
    int64_t now = pico_now_ns();
    if (pcm->clock_origin_ns == 0) {
        pcm->clock_origin_ns = now;
        pcm->clock_origin_read = pico_atomic_load_u32(&pcm->ring->read_frame);
        return;
    }
    int64_t elapsed_ns = now - pcm->clock_origin_ns;
    if (elapsed_ns <= 0) return;
    uint64_t consumed = (uint64_t)((elapsed_ns * (int64_t)pcm->rate) / 1000000000LL);
    uint32_t w = pico_atomic_load_u32(&pcm->ring->write_frame);
    uint32_t target_r = (uint32_t)(pcm->clock_origin_read + consumed);
    uint32_t r = pico_atomic_load_u32(&pcm->ring->read_frame);
    if ((uint32_t)(w - r) > 0) {
        uint32_t max_adv = w - r;
        uint32_t want_adv = target_r - r;
        if (want_adv > max_adv) want_adv = max_adv;
        pico_atomic_store_u32(&pcm->ring->read_frame, r + want_adv);
    }
}

static uint32_t ring_writable_frames(snd_pcm_t *pcm) {
    if (!pcm || !pcm->ring) return 0;
    advance_local_clock_consumer(pcm);

    uint32_t w = pico_atomic_load_u32(&pcm->ring->write_frame);
    uint32_t r = pico_atomic_load_u32(&pcm->ring->read_frame);
    uint32_t used = w - r;

    /* Effective ring watermark: keep up to min(buffer_size, PICO_AUDIO_RING_FRAMES - 64)
     * frames buffered so host AAudio has 32-64 ms of cushion with 0 underruns. */
    uint32_t target_cap = (uint32_t)pcm->buffer_size;
    if (target_cap < 1536u) target_cap = 1536u;
    if (target_cap > PICO_AUDIO_RING_FRAMES - 64u) {
        target_cap = PICO_AUDIO_RING_FRAMES - 64u;
    }
    return (used < target_cap) ? (target_cap - used) : 0u;
}

static void convert_chunk_to_stereo_f32(snd_pcm_format_t fmt, unsigned int ch,
                                        const uint8_t *src, uint32_t frames,
                                        float *dst_lr) {
    const float inv_s16 = 1.0f / 32768.0f;
    const float inv_s32 = 1.0f / 2147483648.0f;
    const float inv_u8  = 1.0f / 128.0f;

    switch (fmt) {
        case PICO_ALSA_FMT_FLOAT_LE: {
            const float *in = (const float *)src;
            if (ch == 2) {
                memcpy(dst_lr, in, (size_t)frames * 2 * sizeof(float));
            } else {
                for (uint32_t i = 0; i < frames; ++i) {
                    float v = in[i * ch];
                    dst_lr[i * 2 + 0] = v;
                    dst_lr[i * 2 + 1] = v;
                }
            }
            break;
        }
        case PICO_ALSA_FMT_S16_LE: {
            const int16_t *in = (const int16_t *)src;
            if (ch == 2) {
                for (uint32_t i = 0; i < frames; ++i) {
                    dst_lr[i * 2 + 0] = (float)in[i * 2 + 0] * inv_s16;
                    dst_lr[i * 2 + 1] = (float)in[i * 2 + 1] * inv_s16;
                }
            } else {
                for (uint32_t i = 0; i < frames; ++i) {
                    float v = (float)in[i * ch] * inv_s16;
                    dst_lr[i * 2 + 0] = v;
                    dst_lr[i * 2 + 1] = v;
                }
            }
            break;
        }
        case PICO_ALSA_FMT_S16_BE: {
            for (uint32_t i = 0; i < frames; ++i) {
                const uint8_t *p = src + (size_t)i * ch * 2;
                int16_t l = (int16_t)(((uint16_t)p[0] << 8) | p[1]);
                int16_t r = (ch >= 2) ? (int16_t)(((uint16_t)p[2] << 8) | p[3]) : l;
                dst_lr[i * 2 + 0] = (float)l * inv_s16;
                dst_lr[i * 2 + 1] = (float)r * inv_s16;
            }
            break;
        }
        case PICO_ALSA_FMT_S32_LE: {
            const int32_t *in = (const int32_t *)src;
            if (ch == 2) {
                for (uint32_t i = 0; i < frames; ++i) {
                    dst_lr[i * 2 + 0] = (float)in[i * 2 + 0] * inv_s32;
                    dst_lr[i * 2 + 1] = (float)in[i * 2 + 1] * inv_s32;
                }
            } else {
                for (uint32_t i = 0; i < frames; ++i) {
                    float v = (float)in[i * ch] * inv_s32;
                    dst_lr[i * 2 + 0] = v;
                    dst_lr[i * 2 + 1] = v;
                }
            }
            break;
        }
        case PICO_ALSA_FMT_U8: {
            for (uint32_t i = 0; i < frames; ++i) {
                float l = ((float)src[i * ch] - 128.0f) * inv_u8;
                float r = (ch >= 2) ? (((float)src[i * ch + 1] - 128.0f) * inv_u8) : l;
                dst_lr[i * 2 + 0] = l;
                dst_lr[i * 2 + 1] = r;
            }
            break;
        }
        case PICO_ALSA_FMT_S8: {
            const int8_t *in = (const int8_t *)src;
            for (uint32_t i = 0; i < frames; ++i) {
                float l = (float)in[i * ch] * inv_u8;
                float r = (ch >= 2) ? ((float)in[i * ch + 1] * inv_u8) : l;
                dst_lr[i * 2 + 0] = l;
                dst_lr[i * 2 + 1] = r;
            }
            break;
        }
        default:
            memset(dst_lr, 0, (size_t)frames * 2 * sizeof(float));
            break;
    }
}

static size_t format_sample_bytes(snd_pcm_format_t fmt) {
    switch (fmt) {
        case PICO_ALSA_FMT_S8:
        case PICO_ALSA_FMT_U8:
            return 1;
        case PICO_ALSA_FMT_S16_LE:
        case PICO_ALSA_FMT_S16_BE:
        case PICO_ALSA_FMT_U16_LE:
            return 2;
        case PICO_ALSA_FMT_S32_LE:
        case PICO_ALSA_FMT_FLOAT_LE:
            return 4;
        default:
            return 2;
    }
}

/* ============================================================================
 * Exported ALSA API (38 symbols required by Valve libSDL2.so)
 * ============================================================================ */

static const char *kDefaultHintToken = "PICO_XR_DEFAULT_PCM";

ALSA_EXPORT int snd_device_name_hint(int card, const char *iface, void ***hints) {
    (void)card;
    if (!hints) return -EINVAL;
    if (iface && strcmp(iface, "pcm") != 0) {
        void **empty = (void **)calloc(1, sizeof(void *));
        if (!empty) return -ENOMEM;
        *hints = empty;
        return 0;
    }
    void **arr = (void **)calloc(2, sizeof(void *));
    if (!arr) return -ENOMEM;
    arr[0] = strdup(kDefaultHintToken);
    if (!arr[0]) {
        free(arr);
        return -ENOMEM;
    }
    arr[1] = NULL;
    *hints = arr;
    return 0;
}

ALSA_EXPORT char *snd_device_name_get_hint(const void *hint, const char *id) {
    if (!hint || !id) return NULL;
    if (strcmp(id, "NAME") == 0) return strdup("default");
    if (strcmp(id, "DESC") == 0) return strdup("PICO XR Shared-Memory Audio Bridge");
    if (strcmp(id, "IOID") == 0) return strdup("Output");
    return NULL;
}

ALSA_EXPORT int snd_device_name_free_hint(void **hints) {
    if (!hints) return 0;
    for (size_t i = 0; hints[i] != NULL; ++i) {
        free(hints[i]);
    }
    free(hints);
    return 0;
}

ALSA_EXPORT const char *snd_strerror(int errnum) {
    int code = (errnum < 0) ? -errnum : errnum;
    return strerror(code);
}

ALSA_EXPORT int snd_pcm_open(snd_pcm_t **pcmp, const char *name,
                             snd_pcm_stream_t stream, int mode) {
    (void)name;
    if (!pcmp) return -EINVAL;
    *pcmp = NULL;
    if (stream != PICO_ALSA_STREAM_PLAYBACK) {
        return -ENODEV;
    }

    snd_pcm_t *pcm = (snd_pcm_t *)calloc(1, sizeof(*pcm));
    if (!pcm) return -ENOMEM;

    pcm->stream = stream;
    pcm->nonblock = (mode & 0x0001) ? 1 : 0; /* SND_PCM_NONBLOCK = 1 */
    pcm->access = PICO_ALSA_ACCESS_RW_INTERLEAVED;
    pcm->format = PICO_ALSA_FMT_FLOAT_LE;
    pcm->channels = PICO_AUDIO_CHANNELS;
    pcm->rate = PICO_AUDIO_SAMPLE_RATE;
    pcm->period_size = 512;
    pcm->periods = 4;
    pcm->buffer_size = 2048;
    pcm->start_threshold = 1024;
    pcm->avail_min = 512;
    pcm->prepared = 1;

    connect_host_audio_shm(pcm);
    *pcmp = pcm;
    return 0;
}

ALSA_EXPORT int snd_pcm_close(snd_pcm_t *pcm) {
    if (!pcm) return 0;
    if (pcm->owns_shm_map && pcm->shm) {
        pico_shm_unmap(pcm->shm, sizeof(pico_xr_shm_t));
        pcm->shm = NULL;
        pcm->ring = NULL;
    }
    free(pcm);
    return 0;
}

ALSA_EXPORT int snd_pcm_nonblock(snd_pcm_t *pcm, int nonblock) {
    if (!pcm) return -EINVAL;
    pcm->nonblock = nonblock ? 1 : 0;
    return 0;
}

ALSA_EXPORT int snd_pcm_prepare(snd_pcm_t *pcm) {
    if (!pcm) return -EINVAL;
    pcm->prepared = 1;
    return 0;
}

ALSA_EXPORT int snd_pcm_reset(snd_pcm_t *pcm) {
    if (!pcm) return -EINVAL;
    if (pcm->local_mode && pcm->ring) {
        uint32_t w = pico_atomic_load_u32(&pcm->ring->write_frame);
        pico_atomic_store_u32(&pcm->ring->read_frame, w);
        pcm->clock_origin_ns = pico_now_ns();
        pcm->clock_origin_read = w;
    }
    return 0;
}

ALSA_EXPORT int snd_pcm_drain(snd_pcm_t *pcm) {
    if (!pcm || !pcm->ring) return -EINVAL;
    int64_t deadline = pico_now_ns() + 120000000LL; /* 120 ms max drain wait */
    while (pico_now_ns() < deadline) {
        advance_local_clock_consumer(pcm);
        uint32_t w = pico_atomic_load_u32(&pcm->ring->write_frame);
        uint32_t r = pico_atomic_load_u32(&pcm->ring->read_frame);
        if ((w - r) == 0) break;
        sleep_us(2000);
    }
    return 0;
}

ALSA_EXPORT int snd_pcm_recover(snd_pcm_t *pcm, int err, int silent) {
    (void)silent;
    if (!pcm) return -EINVAL;
    if (err == -EINTR || err == -EPIPE || err == -ESTRPIPE) {
        pcm->prepared = 1;
        return 0;
    }
    return err;
}

ALSA_EXPORT snd_pcm_chmap_t *snd_pcm_get_chmap(snd_pcm_t *pcm) {
    if (!pcm) return NULL;
    unsigned int ch = (pcm->channels == 1) ? 1u : 2u;
    snd_pcm_chmap_t *map = (snd_pcm_chmap_t *)calloc(1, sizeof(snd_pcm_chmap_t) + ch * sizeof(unsigned int));
    if (!map) return NULL;
    map->channels = ch;
    map->pos[0] = PICO_CHMAP_FL;
    if (ch >= 2) map->pos[1] = PICO_CHMAP_FR;
    return map;
}

ALSA_EXPORT int snd_pcm_chmap_print(const snd_pcm_chmap_t *map, size_t maxlen, char *buf) {
    if (!map || !buf || maxlen == 0) return -EINVAL;
    const char *text = (map->channels == 1) ? "MONO" : "FL FR";
    int n = snprintf(buf, maxlen, "%s", text);
    return (n < 0 || (size_t)n >= maxlen) ? -ENOMEM : n;
}

/* ---- Hardware Parameters ---- */

ALSA_EXPORT size_t snd_pcm_hw_params_sizeof(void) {
    return sizeof(snd_pcm_hw_params_t);
}

ALSA_EXPORT int snd_pcm_hw_params_any(snd_pcm_t *pcm, snd_pcm_hw_params_t *params) {
    if (!pcm || !params) return -EINVAL;
    memset(params, 0, sizeof(*params));
    params->access = PICO_ALSA_ACCESS_RW_INTERLEAVED;
    params->format = PICO_ALSA_FMT_FLOAT_LE;
    params->channels = PICO_AUDIO_CHANNELS;
    params->rate = PICO_AUDIO_SAMPLE_RATE;
    params->period_size = 512;
    params->periods = 4;
    params->buffer_size = 2048;
    return 0;
}

ALSA_EXPORT void snd_pcm_hw_params_copy(snd_pcm_hw_params_t *dst, const snd_pcm_hw_params_t *src) {
    if (dst && src) memcpy(dst, src, sizeof(*dst));
}

ALSA_EXPORT int snd_pcm_hw_params_set_access(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                                             snd_pcm_access_t access) {
    if (!pcm || !params) return -EINVAL;
    if (access != PICO_ALSA_ACCESS_RW_INTERLEAVED) return -EINVAL;
    params->access = access;
    return 0;
}

ALSA_EXPORT int snd_pcm_hw_params_set_format(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                                             snd_pcm_format_t format) {
    if (!pcm || !params) return -EINVAL;
    switch (format) {
        case PICO_ALSA_FMT_FLOAT_LE:
        case PICO_ALSA_FMT_S16_LE:
        case PICO_ALSA_FMT_S16_BE:
        case PICO_ALSA_FMT_S32_LE:
        case PICO_ALSA_FMT_U8:
        case PICO_ALSA_FMT_S8:
            params->format = format;
            return 0;
        default:
            return -EINVAL;
    }
}

ALSA_EXPORT int snd_pcm_hw_params_set_channels(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                                               unsigned int val) {
    if (!pcm || !params) return -EINVAL;
    if (val < 1 || val > 2) return -EINVAL;
    params->channels = val;
    return 0;
}

ALSA_EXPORT int snd_pcm_hw_params_set_rate_near(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                                                unsigned int *val, int *dir) {
    if (!pcm || !params || !val) return -EINVAL;
    params->rate = PICO_AUDIO_SAMPLE_RATE;
    *val = PICO_AUDIO_SAMPLE_RATE;
    if (dir) *dir = 0;
    return 0;
}

ALSA_EXPORT int snd_pcm_hw_params_set_period_size_near(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                                                       snd_pcm_uframes_t *val, int *dir) {
    if (!pcm || !params || !val) return -EINVAL;
    snd_pcm_uframes_t ps = *val;
    if (ps < 128) ps = 128;
    if (ps > 1024) ps = 1024;
    params->period_size = ps;
    if (params->periods < 3) params->periods = 4;
    params->buffer_size = params->period_size * params->periods;
    if (params->buffer_size > PICO_AUDIO_RING_FRAMES - 64u) {
        params->buffer_size = PICO_AUDIO_RING_FRAMES - 64u;
        params->periods = (unsigned int)(params->buffer_size / params->period_size);
        if (params->periods < 2) params->periods = 2;
    }
    *val = params->period_size;
    if (dir) *dir = 0;
    return 0;
}

ALSA_EXPORT int snd_pcm_hw_params_set_periods_min(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                                                  unsigned int *val, int *dir) {
    if (!pcm || !params || !val) return -EINVAL;
    unsigned int p = *val;
    if (p < 3) p = 3;
    if (p > 8) p = 8;
    params->periods = p;
    params->buffer_size = params->period_size * params->periods;
    if (params->buffer_size > PICO_AUDIO_RING_FRAMES - 64u) {
        params->buffer_size = PICO_AUDIO_RING_FRAMES - 64u;
    }
    *val = params->periods;
    if (dir) *dir = 0;
    return 0;
}

ALSA_EXPORT int snd_pcm_hw_params_set_periods_first(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                                                    unsigned int *val, int *dir) {
    if (!pcm || !params || !val) return -EINVAL;
    unsigned int p = params->periods ? params->periods : 4;
    if (p < 3) p = 4;
    if (params->period_size * p > PICO_AUDIO_RING_FRAMES - 64u) {
        p = (unsigned int)((PICO_AUDIO_RING_FRAMES - 64u) / (params->period_size ? params->period_size : 512));
        if (p < 2) p = 2;
    }
    params->periods = p;
    params->buffer_size = params->period_size * params->periods;
    *val = p;
    if (dir) *dir = 0;
    return 0;
}

ALSA_EXPORT int snd_pcm_hw_params_set_buffer_size_near(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                                                       snd_pcm_uframes_t *val) {
    if (!pcm || !params || !val) return -EINVAL;
    snd_pcm_uframes_t bs = *val;
    if (bs < 1536) bs = 1536;
    if (bs > PICO_AUDIO_RING_FRAMES - 64u) bs = PICO_AUDIO_RING_FRAMES - 64u;
    params->buffer_size = bs;
    if (params->period_size > 0) {
        unsigned int p = (unsigned int)(bs / params->period_size);
        if (p < 2) p = 2;
        params->periods = p;
    }
    *val = params->buffer_size;
    return 0;
}

ALSA_EXPORT int snd_pcm_hw_params(snd_pcm_t *pcm, snd_pcm_hw_params_t *params) {
    if (!pcm || !params) return -EINVAL;
    pcm->access = params->access;
    pcm->format = params->format;
    pcm->channels = params->channels ? params->channels : 2;
    pcm->rate = params->rate ? params->rate : PICO_AUDIO_SAMPLE_RATE;
    pcm->period_size = params->period_size ? params->period_size : 512;
    pcm->periods = params->periods ? params->periods : 4;
    pcm->buffer_size = params->buffer_size ? params->buffer_size : (pcm->period_size * pcm->periods);
    if (pcm->buffer_size > PICO_AUDIO_RING_FRAMES - 64u) {
        pcm->buffer_size = PICO_AUDIO_RING_FRAMES - 64u;
    }
    pcm->avail_min = pcm->period_size;
    pcm->prepared = 1;
    if (pcm->ring) {
        pcm->ring->sample_rate = PICO_AUDIO_SAMPLE_RATE;
        pcm->ring->channels = PICO_AUDIO_CHANNELS;
    }
    return 0;
}

ALSA_EXPORT int snd_pcm_hw_params_get_channels(const snd_pcm_hw_params_t *params, unsigned int *val) {
    if (!params || !val) return -EINVAL;
    *val = params->channels;
    return 0;
}

ALSA_EXPORT int snd_pcm_hw_params_get_period_size(const snd_pcm_hw_params_t *params,
                                                  snd_pcm_uframes_t *frames, int *dir) {
    if (!params || !frames) return -EINVAL;
    *frames = params->period_size;
    if (dir) *dir = 0;
    return 0;
}

ALSA_EXPORT int snd_pcm_hw_params_get_periods(const snd_pcm_hw_params_t *params,
                                              unsigned int *val, int *dir) {
    if (!params || !val) return -EINVAL;
    *val = params->periods;
    if (dir) *dir = 0;
    return 0;
}

ALSA_EXPORT int snd_pcm_hw_params_get_buffer_size(const snd_pcm_hw_params_t *params,
                                                  snd_pcm_uframes_t *val) {
    if (!params || !val) return -EINVAL;
    *val = params->buffer_size;
    return 0;
}

/* ---- Software Parameters ---- */

ALSA_EXPORT size_t snd_pcm_sw_params_sizeof(void) {
    return sizeof(snd_pcm_sw_params_t);
}

ALSA_EXPORT int snd_pcm_sw_params_current(snd_pcm_t *pcm, snd_pcm_sw_params_t *params) {
    if (!pcm || !params) return -EINVAL;
    memset(params, 0, sizeof(*params));
    params->start_threshold = pcm->start_threshold;
    params->avail_min = pcm->avail_min;
    return 0;
}

ALSA_EXPORT int snd_pcm_sw_params_set_start_threshold(snd_pcm_t *pcm, snd_pcm_sw_params_t *params,
                                                      snd_pcm_uframes_t val) {
    if (!pcm || !params) return -EINVAL;
    params->start_threshold = val;
    return 0;
}

ALSA_EXPORT int snd_pcm_sw_params_set_avail_min(snd_pcm_t *pcm, snd_pcm_sw_params_t *params,
                                                snd_pcm_uframes_t val) {
    if (!pcm || !params) return -EINVAL;
    params->avail_min = val;
    return 0;
}

ALSA_EXPORT int snd_pcm_sw_params(snd_pcm_t *pcm, snd_pcm_sw_params_t *params) {
    if (!pcm || !params) return -EINVAL;
    pcm->start_threshold = params->start_threshold;
    pcm->avail_min = params->avail_min ? params->avail_min : pcm->period_size;
    return 0;
}

/* ---- Real-Time Stream I/O ---- */

ALSA_EXPORT snd_pcm_sframes_t snd_pcm_avail(snd_pcm_t *pcm) {
    if (!pcm || !pcm->ring) return -EINVAL;
    return (snd_pcm_sframes_t)ring_writable_frames(pcm);
}

ALSA_EXPORT int snd_pcm_wait(snd_pcm_t *pcm, int timeout_ms) {
    if (!pcm || !pcm->ring) return -EINVAL;
    uint32_t need = (uint32_t)(pcm->avail_min ? pcm->avail_min : pcm->period_size);
    if (need == 0) need = 256;
    if (need > PICO_AUDIO_RING_FRAMES / 2u) need = PICO_AUDIO_RING_FRAMES / 2u;

    int64_t deadline = (timeout_ms >= 0) ? (pico_now_ns() + (int64_t)timeout_ms * 1000000LL) : INT64_MAX;
    for (;;) {
        uint32_t avail = ring_writable_frames(pcm);
        if (avail >= need) return 1;
        int64_t now = pico_now_ns();
        if (now >= deadline) return 0;
        /* Sleep proportional to missing frames (at 48 kHz: 48 frames/ms), capped to 2 ms */
        uint32_t missing = need - avail;
        int64_t wait_us = (int64_t)missing * 1000000LL / (int64_t)(pcm->rate ? pcm->rate : 48000u);
        if (wait_us < 500) wait_us = 500;
        if (wait_us > 2000) wait_us = 2000;
        int64_t rem_us = (deadline - now) / 1000LL;
        if (wait_us > rem_us) wait_us = rem_us;
        sleep_us(wait_us);
    }
}

ALSA_EXPORT snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm, const void *buffer,
                                             snd_pcm_uframes_t size) {
    if (!pcm || !pcm->ring || (!buffer && size > 0)) return -EINVAL;
    if (size == 0) return 0;

    const size_t frame_bytes = format_sample_bytes(pcm->format) * (size_t)pcm->channels;
    const uint8_t *src = (const uint8_t *)buffer;
    float tmp_lr[512 * 2];

    snd_pcm_uframes_t total_written = 0;
    int64_t block_deadline = pico_now_ns() + 250000000LL; /* 250 ms safety cap */

    while (total_written < size) {
        uint32_t avail = ring_writable_frames(pcm);
        if (avail == 0) {
            if (pcm->nonblock) {
                return (total_written > 0) ? (snd_pcm_sframes_t)total_written : -EAGAIN;
            }
            if (pico_now_ns() >= block_deadline) {
                return (total_written > 0) ? (snd_pcm_sframes_t)total_written : -EAGAIN;
            }
            sleep_us(1000);
            continue;
        }

        uint32_t rem = (uint32_t)(size - total_written);
        uint32_t chunk = (rem < avail) ? rem : avail;
        if (chunk > 512u) chunk = 512u;

        convert_chunk_to_stereo_f32(pcm->format, pcm->channels,
                                    src + (size_t)total_written * frame_bytes,
                                    chunk, tmp_lr);
        uint32_t wrote = pico_audio_ring_write(pcm->ring, tmp_lr, chunk);
        if (wrote == 0) {
            if (pcm->nonblock) {
                return (total_written > 0) ? (snd_pcm_sframes_t)total_written : -EAGAIN;
            }
            sleep_us(500);
            continue;
        }
        total_written += wrote;
        pcm->total_written_frames += wrote;
    }

    return (snd_pcm_sframes_t)total_written;
}

ALSA_EXPORT snd_pcm_sframes_t snd_pcm_readi(snd_pcm_t *pcm, void *buffer,
                                            snd_pcm_uframes_t size) {
    (void)pcm;
    if (buffer && size > 0) {
        memset(buffer, 0, (size_t)size * 4);
    }
    return -EINVAL;
}
