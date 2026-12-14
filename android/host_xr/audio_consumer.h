#pragma once

#include "pico_xr_protocol.h"
#include <aaudio/AAudio.h>
#include <atomic>
#include <cstdint>

namespace pico_host {

class AudioConsumer {
public:
    AudioConsumer() = default;
    ~AudioConsumer();

    /* Open AAudio stream (capacity >= 8x burst), deferring start until ring is pre-buffered */
    bool open(pico_xr_shm_t *shm);
    /* Legacy wrapper calling open(); stream starts automatically once pre-buffered */
    bool start(pico_xr_shm_t *shm) { return open(shm); }
    /* Call periodically from host loop; starts stream once 2-3 periods are pre-buffered */
    void poll_start();
    void stop();

    bool     is_open() const { return open_.load(std::memory_order_acquire); }
    bool     is_running() const { return running_.load(std::memory_order_acquire); }
    int32_t  sample_rate() const { return actual_sample_rate_; }
    int32_t  frames_per_burst() const { return frames_per_burst_; }
    int32_t  buffer_capacity() const { return buffer_capacity_; }
    int32_t  xrun_delta() const;
    uint64_t ring_underruns() const;
    uint64_t active_underruns() const;
    uint64_t ring_empty_callbacks() const;
    uint64_t total_underruns() const;

private:
    bool open_with_capacity(int32_t requested_capacity);

    static aaudio_data_callback_result_t data_callback(
        AAudioStream *stream, void *user_data, void *audio_data, int32_t num_frames);
    static void error_callback(
        AAudioStream *stream, void *user_data, aaudio_result_t error);

    pico_xr_shm_t *shm_ = nullptr;
    AAudioStream  *stream_ = nullptr;
    std::atomic<bool> open_{false};
    std::atomic<bool> running_{false};
    int32_t  actual_sample_rate_ = PICO_AUDIO_SAMPLE_RATE;
    int32_t  frames_per_burst_ = 0;
    int32_t  buffer_capacity_ = 0;
    uint32_t prebuffer_frames_ = 1024;
    int32_t  xrun_baseline_ = 0;

    /* Pause / map-load smoothing & active vs idle underrun classification */
    static constexpr uint32_t kFadeOutFrames = 64;
    uint32_t last_seen_write_frame_ = 0;
    int64_t  last_write_advance_ns_ = 0;
    float    last_sample_[PICO_AUDIO_CHANNELS] = {0.0f, 0.0f};
    uint32_t fade_rem_ = 0;
    bool     was_active_ = false;
    std::atomic<uint64_t> active_underruns_{0};
    std::atomic<uint64_t> ring_empty_callbacks_{0};
};

} // namespace pico_host
