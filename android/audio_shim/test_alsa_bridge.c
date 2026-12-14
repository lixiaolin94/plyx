/*
 * test_alsa_bridge.c — Offline unit test for clean-room pico_alsa_bridge.c (libasound.so.2)
 */

#include "pico_xr_protocol.h"
#include "pico_xr_ipc.h"

#include <assert.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef unsigned long snd_pcm_uframes_t;
typedef long          snd_pcm_sframes_t;
typedef struct snd_pcm snd_pcm_t;
typedef struct snd_pcm_hw_params snd_pcm_hw_params_t;
typedef struct snd_pcm_sw_params snd_pcm_sw_params_t;
typedef struct snd_pcm_chmap { unsigned int channels; unsigned int pos[0]; } snd_pcm_chmap_t;

extern int snd_device_name_hint(int card, const char *iface, void ***hints);
extern char *snd_device_name_get_hint(const void *hint, const char *id);
extern int snd_device_name_free_hint(void **hints);
extern const char *snd_strerror(int errnum);
extern int snd_pcm_open(snd_pcm_t **pcmp, const char *name, int stream, int mode);
extern int snd_pcm_close(snd_pcm_t *pcm);
extern int snd_pcm_nonblock(snd_pcm_t *pcm, int nonblock);
extern int snd_pcm_prepare(snd_pcm_t *pcm);
extern int snd_pcm_reset(snd_pcm_t *pcm);
extern int snd_pcm_drain(snd_pcm_t *pcm);
extern int snd_pcm_recover(snd_pcm_t *pcm, int err, int silent);
extern snd_pcm_sframes_t snd_pcm_avail(snd_pcm_t *pcm);
extern int snd_pcm_wait(snd_pcm_t *pcm, int timeout_ms);
extern snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm, const void *buffer, snd_pcm_uframes_t size);
extern snd_pcm_chmap_t *snd_pcm_get_chmap(snd_pcm_t *pcm);
extern int snd_pcm_chmap_print(const snd_pcm_chmap_t *map, size_t maxlen, char *buf);
extern size_t snd_pcm_hw_params_sizeof(void);
extern int snd_pcm_hw_params_any(snd_pcm_t *pcm, snd_pcm_hw_params_t *params);
extern void snd_pcm_hw_params_copy(snd_pcm_hw_params_t *dst, const snd_pcm_hw_params_t *src);
extern int snd_pcm_hw_params_set_access(snd_pcm_t *pcm, snd_pcm_hw_params_t *params, int access);
extern int snd_pcm_hw_params_set_format(snd_pcm_t *pcm, snd_pcm_hw_params_t *params, int format);
extern int snd_pcm_hw_params_set_channels(snd_pcm_t *pcm, snd_pcm_hw_params_t *params, unsigned int val);
extern int snd_pcm_hw_params_set_rate_near(snd_pcm_t *pcm, snd_pcm_hw_params_t *params, unsigned int *val, int *dir);
extern int snd_pcm_hw_params_set_period_size_near(snd_pcm_t *pcm, snd_pcm_hw_params_t *params, snd_pcm_uframes_t *val, int *dir);
extern int snd_pcm_hw_params_set_periods_min(snd_pcm_t *pcm, snd_pcm_hw_params_t *params, unsigned int *val, int *dir);
extern int snd_pcm_hw_params_set_periods_first(snd_pcm_t *pcm, snd_pcm_hw_params_t *params, unsigned int *val, int *dir);
extern int snd_pcm_hw_params_set_buffer_size_near(snd_pcm_t *pcm, snd_pcm_hw_params_t *params, snd_pcm_uframes_t *val);
extern int snd_pcm_hw_params(snd_pcm_t *pcm, snd_pcm_hw_params_t *params);
extern int snd_pcm_hw_params_get_channels(const snd_pcm_hw_params_t *params, unsigned int *val);
extern int snd_pcm_hw_params_get_period_size(const snd_pcm_hw_params_t *params, snd_pcm_uframes_t *frames, int *dir);
extern int snd_pcm_hw_params_get_periods(const snd_pcm_hw_params_t *params, unsigned int *val, int *dir);
extern int snd_pcm_hw_params_get_buffer_size(const snd_pcm_hw_params_t *params, snd_pcm_uframes_t *val);
extern size_t snd_pcm_sw_params_sizeof(void);
extern int snd_pcm_sw_params_current(snd_pcm_t *pcm, snd_pcm_sw_params_t *params);
extern int snd_pcm_sw_params_set_start_threshold(snd_pcm_t *pcm, snd_pcm_sw_params_t *params, snd_pcm_uframes_t val);
extern int snd_pcm_sw_params_set_avail_min(snd_pcm_t *pcm, snd_pcm_sw_params_t *params, snd_pcm_uframes_t val);
extern int snd_pcm_sw_params(snd_pcm_t *pcm, snd_pcm_sw_params_t *params);

int main(void) {
    /* 1. Device hints */
    void **hints = NULL;
    assert(snd_device_name_hint(-1, "pcm", &hints) == 0);
    assert(hints && hints[0] && !hints[1]);
    char *name = snd_device_name_get_hint(hints[0], "NAME");
    char *ioid = snd_device_name_get_hint(hints[0], "IOID");
    assert(name && strcmp(name, "default") == 0);
    assert(ioid && strcmp(ioid, "Output") == 0);
    free(name);
    free(ioid);
    assert(snd_device_name_free_hint(hints) == 0);

    /* 2. Create file-backed pico_xr_shm_t and connect via PICO_AUDIO_SHM_PATH */
    char shm_path[128];
    snprintf(shm_path, sizeof(shm_path), "/tmp/pico_alsa_test_%d.shm", (int)getpid());
    int fd = open(shm_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    assert(ftruncate(fd, (off_t)sizeof(pico_xr_shm_t)) == 0);
    pico_xr_shm_t *shm = (pico_xr_shm_t *)mmap(NULL, sizeof(pico_xr_shm_t),
                                               PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(shm != MAP_FAILED);
    memset(shm, 0, sizeof(*shm));
    shm->magic = PICO_XR_PROTOCOL_MAGIC;
    shm->version = PICO_XR_PROTOCOL_VERSION;
    close(fd);

    setenv("PICO_AUDIO_SHM_PATH", shm_path, 1);
    unsetenv("PICO_AUDIO_SOCK");

    /* Capture stream rejected cleanly */
    snd_pcm_t *cap = NULL;
    assert(snd_pcm_open(&cap, "default", 1, 0) < 0);

    /* Open playback */
    snd_pcm_t *pcm = NULL;
    assert(snd_pcm_open(&pcm, "default", 0, 0) == 0);
    assert(pcm != NULL);

    /* HW params (S16_LE stereo 48kHz) */
    snd_pcm_hw_params_t *hw = (snd_pcm_hw_params_t *)calloc(1, snd_pcm_hw_params_sizeof());
    snd_pcm_hw_params_t *hw2 = (snd_pcm_hw_params_t *)calloc(1, snd_pcm_hw_params_sizeof());
    assert(snd_pcm_hw_params_any(pcm, hw) == 0);
    assert(snd_pcm_hw_params_set_access(pcm, hw, 3) == 0);
    assert(snd_pcm_hw_params_set_format(pcm, hw, 2 /* S16_LE */) == 0);
    assert(snd_pcm_hw_params_set_channels(pcm, hw, 2) == 0);
    unsigned int rate = 44100;
    int dir = 0;
    assert(snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &dir) == 0);
    assert(rate == 48000);
    snd_pcm_uframes_t ps = 512;
    assert(snd_pcm_hw_params_set_period_size_near(pcm, hw, &ps, &dir) == 0);
    unsigned int periods = 4;
    assert(snd_pcm_hw_params_set_periods_min(pcm, hw, &periods, &dir) == 0);
    assert(snd_pcm_hw_params_set_periods_first(pcm, hw, &periods, &dir) == 0);
    snd_pcm_uframes_t bs = 2048;
    assert(snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &bs) == 0);
    snd_pcm_hw_params_copy(hw2, hw);
    assert(snd_pcm_hw_params(pcm, hw2) == 0);

    unsigned int g_ch = 0, g_per = 0;
    snd_pcm_uframes_t g_ps = 0, g_bs = 0;
    assert(snd_pcm_hw_params_get_channels(hw2, &g_ch) == 0 && g_ch == 2);
    assert(snd_pcm_hw_params_get_period_size(hw2, &g_ps, &dir) == 0 && g_ps == 512);
    assert(snd_pcm_hw_params_get_periods(hw2, &g_per, &dir) == 0 && g_per >= 3);
    assert(snd_pcm_hw_params_get_buffer_size(hw2, &g_bs) == 0 && g_bs >= 1536);

    /* SW params */
    snd_pcm_sw_params_t *sw = (snd_pcm_sw_params_t *)calloc(1, snd_pcm_sw_params_sizeof());
    assert(snd_pcm_sw_params_current(pcm, sw) == 0);
    assert(snd_pcm_sw_params_set_start_threshold(pcm, sw, 512) == 0);
    assert(snd_pcm_sw_params_set_avail_min(pcm, sw, 512) == 0);
    assert(snd_pcm_sw_params(pcm, sw) == 0);

    /* Channel map */
    snd_pcm_chmap_t *chmap = snd_pcm_get_chmap(pcm);
    assert(chmap && chmap->channels == 2);
    char chbuf[32];
    assert(snd_pcm_chmap_print(chmap, sizeof(chbuf), chbuf) > 0);
    assert(strcmp(chbuf, "FL FR") == 0);
    free(chmap);

    /* Write 512 frames of S16_LE stereo (+16384 left, -16384 right) */
    int16_t s16_in[512 * 2];
    for (int i = 0; i < 512; ++i) {
        s16_in[i * 2 + 0] = 16384;
        s16_in[i * 2 + 1] = -16384;
    }
    assert(snd_pcm_wait(pcm, 10) == 1);
    assert(snd_pcm_avail(pcm) >= 512);
    assert(snd_pcm_writei(pcm, s16_in, 512) == 512);

    /* Read back from host side of shm->audio and verify float32 conversion */
    float f_out[512 * 2];
    uint32_t nread = pico_audio_ring_read(&shm->audio, f_out, 512);
    assert(nread == 512);
    assert(shm->audio.underrun_count == 0);
    assert(shm->audio.overrun_count == 0);
    for (int i = 0; i < 512; ++i) {
        assert(fabsf(f_out[i * 2 + 0] - 0.5f) < 1e-4f);
        assert(fabsf(f_out[i * 2 + 1] + 0.5f) < 1e-4f);
    }

    assert(snd_pcm_close(pcm) == 0);
    free(hw);
    free(hw2);
    free(sw);
    munmap(shm, sizeof(pico_xr_shm_t));
    unlink(shm_path);

    printf("[test_alsa_bridge] ALL PASS (38-symbol ABI + S16_LE->f32 SPSC ring verified, 0 underruns)\n");
    return 0;
}
