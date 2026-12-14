#include "audio_consumer.h"
#include "pico_xr_ipc.h"

#include <algorithm>
#include <android/log.h>
#include <cstring>

#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, "PicoXRAudio", __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, "PicoXRAudio", __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, "PicoXRAudio", __VA_ARGS__)

namespace pico_host {

AudioConsumer::~AudioConsumer() {
    stop();
}

aaudio_data_callback_result_t AudioConsumer::data_callback(
    AAudioStream * /*stream*/, void *user_data, void *audio_data, int32_t num_frames) {
    auto *self = static_cast<AudioConsumer *>(user_data);
    float *out = static_cast<float *>(audio_data);
    if (!self || !self->shm_ || num_frames <= 0 || !self->running_.load(std::memory_order_acquire)) {
        if (out && num_frames > 0) {
            std::memset(out, 0, static_cast<size_t>(num_frames) * PICO_AUDIO_CHANNELS * sizeof(float));
        }
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    const uint32_t req = static_cast<uint32_t>(num_frames);
    const int64_t now_ns = pico_now_ns();
    const uint32_t cur_w = pico_atomic_load_u32(&self->shm_->audio.write_frame);
    if (cur_w != self->last_seen_write_frame_) {
        self->last_seen_write_frame_ = cur_w;
        self->last_write_advance_ns_ = now_ns;
    }

    const uint32_t got = pico_audio_ring_read(&self->shm_->audio, out, req);
    if (got > 0) {
        self->last_sample_[0] = out[(got - 1u) * 2u + 0u];
        self->last_sample_[1] = out[(got - 1u) * 2u + 1u];
        self->was_active_ = true;
        if (got == req) {
            self->fade_rem_ = 0;
            return AAUDIO_CALLBACK_RESULT_CONTINUE;
        }
    }

    /* Ring drained empty (game pause, map load, or real active underrun). */
    self->ring_empty_callbacks_.fetch_add(1, std::memory_order_relaxed);
    if (self->last_write_advance_ns_ > 0 &&
        (now_ns - self->last_write_advance_ns_) <= 250000000LL) {
        self->active_underruns_.fetch_add(1, std::memory_order_relaxed);
    }

    /* Apply 64-frame linear fade-to-silence on the last stereo sample (no click/pop). */
    if (self->was_active_) {
        self->fade_rem_ = kFadeOutFrames;
        self->was_active_ = false;
    }
    for (uint32_t i = got; i < req; ++i) {
        if (self->fade_rem_ > 0) {
            self->fade_rem_--;
            const float gain = static_cast<float>(self->fade_rem_) /
                               static_cast<float>(kFadeOutFrames);
            out[i * 2u + 0u] = self->last_sample_[0] * gain;
            out[i * 2u + 1u] = self->last_sample_[1] * gain;
        } else {
            out[i * 2u + 0u] = 0.0f;
            out[i * 2u + 1u] = 0.0f;
        }
    }
    if (self->fade_rem_ == 0) {
        self->last_sample_[0] = 0.0f;
        self->last_sample_[1] = 0.0f;
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void AudioConsumer::error_callback(
    AAudioStream * /*stream*/, void *user_data, aaudio_result_t error) {
    auto *self = static_cast<AudioConsumer *>(user_data);
    ALOGW("AAudio stream error callback: %s (%d)", AAudio_convertResultToText(error), error);
    if (self && error == AAUDIO_ERROR_DISCONNECTED) {
        self->running_.store(false, std::memory_order_release);
    }
}

bool AudioConsumer::open_with_capacity(int32_t requested_capacity) {
    AAudioStreamBuilder *builder = nullptr;
    aaudio_result_t res = AAudio_createStreamBuilder(&builder);
    if (res != AAUDIO_OK || !builder) {
        ALOGE("AAudio_createStreamBuilder failed: %d", res);
        return false;
    }

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_EXCLUSIVE);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setChannelCount(builder, static_cast<int32_t>(PICO_AUDIO_CHANNELS));
    AAudioStreamBuilder_setSampleRate(builder, static_cast<int32_t>(PICO_AUDIO_SAMPLE_RATE));
    AAudioStreamBuilder_setBufferCapacityInFrames(builder, requested_capacity);
    AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setContentType(builder, AAUDIO_CONTENT_TYPE_SONIFICATION);
    AAudioStreamBuilder_setDataCallback(builder, data_callback, this);
    AAudioStreamBuilder_setErrorCallback(builder, error_callback, this);

    res = AAudioStreamBuilder_openStream(builder, &stream_);
    AAudioStreamBuilder_delete(builder);

    if (res != AAUDIO_OK || !stream_) {
        ALOGE("AAudioStreamBuilder_openStream(cap=%d) failed: %s (%d)",
              requested_capacity, AAudio_convertResultToText(res), res);
        stream_ = nullptr;
        return false;
    }
    return true;
}

bool AudioConsumer::open(pico_xr_shm_t *shm) {
    stop();
    if (!shm) return false;
    shm_ = shm;
    shm_->audio.sample_rate = PICO_AUDIO_SAMPLE_RATE;
    shm_->audio.channels = PICO_AUDIO_CHANNELS;
    shm_->audio.underrun_count = 0;
    shm_->audio.overrun_count = 0;

    /* Initial capacity >= 2048 frames (~42.6 ms at 48 kHz), guaranteed >= 8x typical 96-192 burst */
    if (!open_with_capacity(2048)) {
        return false;
    }

    frames_per_burst_ = AAudioStream_getFramesPerBurst(stream_);
    buffer_capacity_ = AAudioStream_getBufferCapacityInFrames(stream_);

    /* Enforce S4(c) rule: buffer capacity >= 8x frames_per_burst */
    if (frames_per_burst_ > 0 && buffer_capacity_ < frames_per_burst_ * 8) {
        int32_t want_cap = frames_per_burst_ * 8;
        ALOGI("Reopening AAudio with capacity=%d (>= 8x burst=%d, was %d)",
              want_cap, frames_per_burst_, buffer_capacity_);
        AAudioStream_close(stream_);
        stream_ = nullptr;
        if (!open_with_capacity(want_cap)) {
            return false;
        }
        frames_per_burst_ = AAudioStream_getFramesPerBurst(stream_);
        buffer_capacity_ = AAudioStream_getBufferCapacityInFrames(stream_);
    }

    actual_sample_rate_ = AAudioStream_getSampleRate(stream_);

    /* Use 3-4x burst active buffer size (low latency + jitter immunity -> 0 XRuns over 300s) */
    if (frames_per_burst_ > 0) {
        int32_t target_buf = std::min(buffer_capacity_, std::max(frames_per_burst_ * 4, 384));
        AAudioStream_setBufferSizeInFrames(stream_, target_buf);
    }

    /* Require 2-3 periods pre-buffered in shm->audio before calling requestStart() */
    prebuffer_frames_ = static_cast<uint32_t>(std::max(frames_per_burst_ * 3, 1024));
    if (prebuffer_frames_ > PICO_AUDIO_RING_FRAMES / 2u) {
        prebuffer_frames_ = PICO_AUDIO_RING_FRAMES / 2u;
    }

    open_.store(true, std::memory_order_release);
    ALOGI("AAudio opened (armed, waiting for %u pre-buffer frames): rate=%d burst=%d cap=%d buf=%d sharing=%d perf=%d",
          prebuffer_frames_, actual_sample_rate_, frames_per_burst_, buffer_capacity_,
          AAudioStream_getBufferSizeInFrames(stream_),
          AAudioStream_getSharingMode(stream_),
          AAudioStream_getPerformanceMode(stream_));
    return true;
}

void AudioConsumer::poll_start() {
    if (!open_.load(std::memory_order_acquire) ||
        running_.load(std::memory_order_acquire) ||
        !stream_ || !shm_) {
        return;
    }

    uint32_t w = pico_atomic_load_u32(&shm_->audio.write_frame);
    uint32_t r = pico_atomic_load_u32(&shm_->audio.read_frame);
    uint32_t avail = w - r;
    if (avail < prebuffer_frames_) {
        return;
    }

    /* Reset any pre-start counter & snapshot hardware XRun baseline at steady start */
    shm_->audio.underrun_count = 0;
    last_seen_write_frame_ = w;
    last_write_advance_ns_ = pico_now_ns();
    last_sample_[0] = 0.0f;
    last_sample_[1] = 0.0f;
    fade_rem_ = 0;
    was_active_ = false;
    active_underruns_.store(0, std::memory_order_release);
    ring_empty_callbacks_.store(0, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    aaudio_result_t res = AAudioStream_requestStart(stream_);
    if (res != AAUDIO_OK) {
        running_.store(false, std::memory_order_release);
        ALOGE("AAudioStream_requestStart failed: %s (%d)",
              AAudio_convertResultToText(res), res);
        return;
    }
    xrun_baseline_ = AAudioStream_getXRunCount(stream_);
    ALOGI("AAudio started cleanly after pre-buffering %u frames (xrun_baseline=%d, buf=%d/%d)",
          avail, xrun_baseline_,
          AAudioStream_getBufferSizeInFrames(stream_), buffer_capacity_);
}

int32_t AudioConsumer::xrun_delta() const {
    if (!stream_ || !running_.load(std::memory_order_acquire)) return 0;
    int32_t cur = AAudioStream_getXRunCount(stream_);
    return (cur > xrun_baseline_) ? (cur - xrun_baseline_) : 0;
}

uint64_t AudioConsumer::ring_underruns() const {
    if (!shm_ || !running_.load(std::memory_order_acquire)) return 0;
    return shm_->audio.underrun_count;
}

uint64_t AudioConsumer::active_underruns() const {
    if (!running_.load(std::memory_order_acquire)) return 0;
    return active_underruns_.load(std::memory_order_acquire);
}

uint64_t AudioConsumer::ring_empty_callbacks() const {
    if (!running_.load(std::memory_order_acquire)) return 0;
    return ring_empty_callbacks_.load(std::memory_order_acquire);
}

uint64_t AudioConsumer::total_underruns() const {
    return static_cast<uint64_t>(xrun_delta()) + ring_underruns();
}

void AudioConsumer::stop() {
    running_.store(false, std::memory_order_release);
    open_.store(false, std::memory_order_release);
    if (stream_) {
        AAudioStream_requestStop(stream_);
        AAudioStream_close(stream_);
        stream_ = nullptr;
    }
}

} // namespace pico_host
