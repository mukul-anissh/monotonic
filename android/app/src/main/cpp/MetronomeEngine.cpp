#include "MetronomeEngine.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <ctime>

#include <android/log.h>

namespace monotonic {

namespace {
constexpr const char* kLogTag = "MonotonicEngine";
constexpr int64_t kNsPerSec = 1000000000LL;
constexpr double kDefaultFallbackLatencyMs = 25.0;

inline int64_t readClockMonotonicNs() noexcept {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * kNsPerSec + static_cast<int64_t>(ts.tv_nsec);
}

inline int64_t computeFallbackLatencyNs(int32_t bufferSizeInFrames, int32_t sampleRate) noexcept {
    const double latencyMs = bufferSizeInFrames > 0
        ? std::clamp(
              static_cast<double>(bufferSizeInFrames) * 1000.0 / static_cast<double>(sampleRate),
              10.0,
              200.0
          )
        : kDefaultFallbackLatencyMs;
    return static_cast<int64_t>(std::llround(latencyMs * 1000000.0));
}
}  // namespace

MetronomeEngine::~MetronomeEngine() {
    mIsDestroying.store(true, std::memory_order_release);
    mShouldBeRunning.store(false, std::memory_order_release);
    stopStream();
}

bool MetronomeEngine::startStream() {
    std::lock_guard<std::mutex> lock(mStreamMutex);
    if (mIsDestroying.load(std::memory_order_acquire)) {
        return false;
    }
    mShouldBeRunning.store(true, std::memory_order_release);
    if (mStream && mStream->getState() == oboe::StreamState::Started) {
        return true;
    }
    closeStreamLocked();
    return openAndStartLocked();
}

void MetronomeEngine::stopStream() {
    mShouldBeRunning.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(mStreamMutex);
    closeStreamLocked();
}

bool MetronomeEngine::restartStream() {
    std::lock_guard<std::mutex> lock(mStreamMutex);
    if (mIsDestroying.load(std::memory_order_acquire) ||
        !mShouldBeRunning.load(std::memory_order_acquire)) {
        return false;
    }
    closeStreamLocked();
    return openAndStartLocked();
}

void MetronomeEngine::pollStreamHealth() {
    std::lock_guard<std::mutex> lock(mStreamMutex);
    if (!mStream || mStream->getState() != oboe::StreamState::Started) {
        return;
    }

    const int32_t sampleRate = std::max(mStream->getSampleRate(), 8000);
    const int32_t framesPerBurst = std::max(mStream->getFramesPerBurst(), 0);
    const int32_t capacityInFrames = mStream->getBufferCapacityInFrames();
    int32_t currentBufferSize = mStream->getBufferSizeInFrames();
    if (currentBufferSize > 0) {
        mBufferSizeInFramesAtomic.store(currentBufferSize, std::memory_order_relaxed);
    }

    if (!mStream->isXRunCountSupported()) {
        return;
    }

    const auto xRunResult = mStream->getXRunCount();
    if (xRunResult != oboe::Result::OK) {
        return;
    }

    const int32_t xRuns = std::max(0, xRunResult.value());
    mXRunCountAtomic.store(xRuns, std::memory_order_relaxed);

    if (mTimingCore.isActivelyPlaying()) {
        if (xRuns > mLastXRunCountDuringPlayback) {
            mLastXRunCountDuringPlayback = xRuns;
            if (framesPerBurst > 0 && capacityInFrames > 0) {
                const int32_t targetBuffer = std::min(capacityInFrames, framesPerBurst * 3);
                if (targetBuffer > currentBufferSize) {
                    const auto setRes = mStream->setBufferSizeInFrames(targetBuffer);
                    const int32_t updatedBuffer = (setRes == oboe::Result::OK && setRes.value() > 0)
                        ? setRes.value()
                        : mStream->getBufferSizeInFrames();
                    if (updatedBuffer > 0) {
                        currentBufferSize = updatedBuffer;
                        mBufferSizeInFramesAtomic.store(updatedBuffer, std::memory_order_relaxed);
                        mFallbackLatencyNsAtomic.store(
                            computeFallbackLatencyNs(updatedBuffer, sampleRate),
                            std::memory_order_relaxed
                        );
                    }
                    __android_log_print(
                        ANDROID_LOG_WARN,
                        kLogTag,
                        "XRun detected (total=%d); increased buffer size to %d frames (burst=%d, cap=%d)",
                        xRuns,
                        currentBufferSize,
                        framesPerBurst,
                        capacityInFrames
                    );
                }
            }
        }
    } else {
        mLastXRunCountDuringPlayback = xRuns;
    }
}

void MetronomeEngine::updateTransport(const TransportParams& params) {
    std::lock_guard<std::mutex> lock(mControlMutex);
    mLastPublishedParams = params;
    mTimingCore.publishTransport(params);
}

bool MetronomeEngine::openAndStartLocked() {
    oboe::AudioStreamBuilder builder;
    builder.setDirection(oboe::Direction::Output);
    builder.setPerformanceMode(oboe::PerformanceMode::LowLatency);
    builder.setSharingMode(oboe::SharingMode::Exclusive);
    builder.setFormat(oboe::AudioFormat::Float);
    builder.setChannelCount(oboe::ChannelCount::Mono);
    builder.setUsage(oboe::Usage::Media);
    builder.setContentType(oboe::ContentType::Music);
    builder.setDataCallback(this);
    builder.setErrorCallback(this);

    oboe::Result result = builder.openStream(mStream);
    if (result != oboe::Result::OK || !mStream) {
        __android_log_print(
            ANDROID_LOG_ERROR,
            kLogTag,
            "Failed to open Oboe stream: %s",
            oboe::convertToText(result)
        );
        mStream.reset();
        return false;
    }

    const int32_t sampleRate = std::max(mStream->getSampleRate(), 8000);
    const int32_t framesPerBurst = std::max(mStream->getFramesPerBurst(), 0);
    const int32_t capacityInFrames = mStream->getBufferCapacityInFrames();
    int32_t actualBufferSize = mStream->getBufferSizeInFrames();
    if (framesPerBurst > 0) {
        int32_t targetBuffer = framesPerBurst * 2;
        if (capacityInFrames > 0) {
            targetBuffer = std::min(capacityInFrames, targetBuffer);
        }
        const auto setRes = mStream->setBufferSizeInFrames(targetBuffer);
        if (setRes == oboe::Result::OK && setRes.value() > 0) {
            actualBufferSize = setRes.value();
        } else {
            actualBufferSize = mStream->getBufferSizeInFrames();
        }
    }

    mClickSynth.generate(sampleRate);

    // Reset audio-thread timing & voice state while stream is stopped and re-publish transport
    mTimingCore.resetStream();
    mVoices.fill(ActiveVoice{});
    {
        std::lock_guard<std::mutex> controlLock(mControlMutex);
        mTimingCore.publishTransport(mLastPublishedParams);
    }

    mSampleRateAtomic.store(sampleRate, std::memory_order_relaxed);
    mFramesPerBurstAtomic.store(framesPerBurst, std::memory_order_relaxed);
    mBufferSizeInFramesAtomic.store(std::max(0, actualBufferSize), std::memory_order_relaxed);
    mPerformanceModeAtomic.store(
        static_cast<int32_t>(mStream->getPerformanceMode()),
        std::memory_order_relaxed
    );
    mIsExclusiveAtomic.store(
        mStream->getSharingMode() == oboe::SharingMode::Exclusive,
        std::memory_order_relaxed
    );
    mAudioApiAtomic.store(static_cast<int32_t>(mStream->getAudioApi()), std::memory_order_relaxed);
    mXRunCountAtomic.store(0, std::memory_order_relaxed);
    mLastXRunCountDuringPlayback = 0;
    mFallbackLatencyNsAtomic.store(
        computeFallbackLatencyNs(actualBufferSize, sampleRate),
        std::memory_order_relaxed
    );

    result = mStream->requestStart();
    if (result != oboe::Result::OK) {
        __android_log_print(
            ANDROID_LOG_ERROR,
            kLogTag,
            "Failed to start Oboe stream: %s",
            oboe::convertToText(result)
        );
        closeStreamLocked();
        return false;
    }

    __android_log_print(
        ANDROID_LOG_INFO,
        kLogTag,
        "Oboe stream started: rate=%d Hz, burst=%d, buf=%d/%d, perf=%s, sharing=%s, api=%s",
        sampleRate,
        framesPerBurst,
        actualBufferSize,
        capacityInFrames,
        oboe::convertToText(mStream->getPerformanceMode()),
        oboe::convertToText(mStream->getSharingMode()),
        oboe::convertToText(mStream->getAudioApi())
    );
    return true;
}

void MetronomeEngine::closeStreamLocked() {
    if (mStream) {
        mStream->requestStop();
        mStream->close();
        mStream.reset();
    }
    mTimingCore.resetStream();
}

void MetronomeEngine::onErrorAfterClose(oboe::AudioStream* /*audioStream*/, oboe::Result error) {
    if (error == oboe::Result::ErrorDisconnected &&
        mShouldBeRunning.load(std::memory_order_acquire) &&
        !mIsDestroying.load(std::memory_order_acquire)) {
        __android_log_print(
            ANDROID_LOG_WARN,
            kLogTag,
            "Oboe stream disconnected; restarting stream"
        );
        restartStream();
    }
}

void MetronomeEngine::triggerClick(SoundProfile profile, ClickType type) noexcept {
    size_t targetIdx = 0;
    size_t maxPos = 0;

    for (size_t i = 0; i < kMaxVoices; ++i) {
        if (!mVoices[i].active) {
            targetIdx = i;
            break;
        }
        if (mVoices[i].pos >= maxPos) {
            maxPos = mVoices[i].pos;
            targetIdx = i;
        }
    }

    mVoices[targetIdx].profile = profile;
    mVoices[targetIdx].type = type;
    mVoices[targetIdx].pos = 0;
    mVoices[targetIdx].active = true;
}

oboe::DataCallbackResult MetronomeEngine::onAudioReady(
    oboe::AudioStream* audioStream,
    void* audioData,
    int32_t numFrames
) {
    // STRICT REAL-TIME CALLBACK:
    // No heap allocations, no mutex locks, no JNI, no logging, and no calculateLatencyMillis().
    auto* out = static_cast<float*>(audioData);
    if (!out || numFrames <= 0) {
        return oboe::DataCallbackResult::Continue;
    }
    std::fill(out, out + numFrames, 0.0f);

    const int64_t nowNs = readClockMonotonicNs();
    const int32_t sampleRate = std::max(audioStream->getSampleRate(), 8000);
    const int64_t streamFramesWritten = audioStream->getFramesWritten();

    int64_t timestampFramePosition = 0;
    int64_t timestampTimeNs = 0;
    const oboe::Result tsResult = audioStream->getTimestamp(
        CLOCK_MONOTONIC,
        &timestampFramePosition,
        &timestampTimeNs
    );

    ClockObservation obs;
    obs.nowNs = nowNs;
    obs.sampleRate = sampleRate;
    obs.numFrames = numFrames;
    obs.streamFramesWritten = streamFramesWritten;
    obs.hasHardwareTimestamp =
        (tsResult == oboe::Result::OK && timestampFramePosition > 0 && timestampTimeNs > 0);
    obs.tsFramePosition = timestampFramePosition;
    obs.tsTimeNs = timestampTimeNs;
    obs.fallbackLatencyNs = mFallbackLatencyNsAtomic.load(std::memory_order_relaxed);

    const uint32_t accentBitmask = mAccentBitmask.load(std::memory_order_relaxed);
    std::array<TriggerEvent, MetronomeTimingCore::kMaxTriggersPerCallback> triggers{};
    size_t triggerCount = 0;
    float activeVolume = 0.0f;

    mTimingCore.processCallback(obs, accentBitmask, triggers, triggerCount, activeVolume);

    const int32_t rawProfile = mSoundProfile.load(std::memory_order_relaxed);
    constexpr int32_t kMaxProfile = static_cast<int32_t>(ClickSynth::kNumSoundProfiles) - 1;
    const SoundProfile activeProfile = static_cast<SoundProfile>(
        rawProfile < 0 ? 0 : (rawProfile > kMaxProfile ? kMaxProfile : rawProfile)
    );

    size_t nextTriggerIdx = 0;
    for (int32_t i = 0; i < numFrames; ++i) {
        while (nextTriggerIdx < triggerCount && triggers[nextTriggerIdx].frameOffset == i) {
            triggerClick(activeProfile, triggers[nextTriggerIdx].clickType);
            ++nextTriggerIdx;
        }

        float mix = 0.0f;
        for (size_t v = 0; v < kMaxVoices; ++v) {
            ActiveVoice& voice = mVoices[v];
            if (!voice.active) continue;

            const std::vector<float>& buf = mClickSynth.getBuffer(voice.profile, voice.type);
            if (voice.pos < buf.size()) {
                mix += buf[voice.pos];
                ++voice.pos;
            }
            if (voice.pos >= buf.size()) {
                voice.active = false;
            }
        }

        mix *= activeVolume;
        out[i] = std::max(-1.0f, std::min(1.0f, mix));
    }

    return oboe::DataCallbackResult::Continue;
}

}  // namespace monotonic
