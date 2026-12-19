#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

#include <oboe/Oboe.h>

#include "ClickSynth.h"
#include "MetronomeTimingCore.h"

namespace monotonic {

/**
 * Low-latency Oboe output engine that schedules precomputed click bursts using a
 * sample-locked, jitter-proof clock filter anchored to CLOCK_MONOTONIC.
 */
class MetronomeEngine final : public oboe::AudioStreamDataCallback,
                              public oboe::AudioStreamErrorCallback {
public:
    MetronomeEngine() = default;
    ~MetronomeEngine() override;

    MetronomeEngine(const MetronomeEngine&) = delete;
    MetronomeEngine& operator=(const MetronomeEngine&) = delete;

    bool startStream();
    void stopStream();
    bool restartStream();
    void pollStreamHealth();

    void updateTransport(const TransportParams& params);

    void setAccentBitmask(uint32_t mask) noexcept {
        mAccentBitmask.store(mask, std::memory_order_relaxed);
    }

    void setSoundProfile(int32_t profileIndex) noexcept {
        constexpr int32_t kMaxProfile = static_cast<int32_t>(ClickSynth::kNumSoundProfiles) - 1;
        const int32_t clamped = profileIndex < 0 ? 0 : (profileIndex > kMaxProfile ? kMaxProfile : profileIndex);
        mSoundProfile.store(clamped, std::memory_order_relaxed);
    }

    int32_t getCurrentBeatIndex() const noexcept {
        return mTimingCore.getCurrentBeatIndex();
    }

    int64_t getBeatSequence() const noexcept {
        return mTimingCore.getBeatSequence();
    }

    double getMeasuredHardwareLatencyMs() const noexcept {
        return mTimingCore.getMeasuredHardwareLatencyMs();
    }

    int32_t getSampleRate() const noexcept {
        return mSampleRateAtomic.load(std::memory_order_relaxed);
    }

    bool isExclusiveSharingMode() const noexcept {
        return mIsExclusiveAtomic.load(std::memory_order_relaxed);
    }

    int32_t getAudioApi() const noexcept {
        return mAudioApiAtomic.load(std::memory_order_relaxed);
    }

    int32_t getPerformanceMode() const noexcept {
        return mPerformanceModeAtomic.load(std::memory_order_relaxed);
    }

    bool isUsingHardwareTimestamp() const noexcept {
        return mTimingCore.isUsingHardwareTimestamp();
    }

    double getTimestampJitterMs() const noexcept {
        return mTimingCore.getTimestampJitterMs();
    }

    int32_t getXRunCount() const noexcept {
        return mXRunCountAtomic.load(std::memory_order_relaxed);
    }

    int32_t getBufferSizeInFrames() const noexcept {
        return mBufferSizeInFramesAtomic.load(std::memory_order_relaxed);
    }

    int32_t getFramesPerBurst() const noexcept {
        return mFramesPerBurstAtomic.load(std::memory_order_relaxed);
    }

    oboe::DataCallbackResult onAudioReady(
        oboe::AudioStream* audioStream,
        void* audioData,
        int32_t numFrames
    ) override;

    void onErrorAfterClose(oboe::AudioStream* audioStream, oboe::Result error) override;

private:
    struct ActiveVoice {
        SoundProfile profile{SoundProfile::Classic};
        ClickType type{ClickType::Regular};
        size_t pos{0};
        bool active{false};
    };

    bool openAndStartLocked();
    void closeStreamLocked();
    void triggerClick(SoundProfile profile, ClickType type) noexcept;

    std::mutex mStreamMutex;
    std::mutex mControlMutex;
    std::shared_ptr<oboe::AudioStream> mStream;
    int32_t mLastXRunCountDuringPlayback{0};

    std::atomic<bool> mShouldBeRunning{false};
    std::atomic<bool> mIsDestroying{false};

    ClickSynth mClickSynth;
    MetronomeTimingCore mTimingCore;
    TransportParams mLastPublishedParams{};

    // Audio-thread-only active synthesis voices (reset while stream is stopped)
    static constexpr size_t kMaxVoices = 4;
    std::array<ActiveVoice, kMaxVoices> mVoices{};

    // Lock-free local sound & accent preferences
    std::atomic<uint32_t> mAccentBitmask{0x55555556u};
    std::atomic<int32_t> mSoundProfile{0};

    // Lock-free diagnostics and fallback latency configuration
    std::atomic<int32_t> mSampleRateAtomic{48000};
    std::atomic<bool> mIsExclusiveAtomic{false};
    std::atomic<int32_t> mAudioApiAtomic{0};
    std::atomic<int32_t> mPerformanceModeAtomic{static_cast<int32_t>(oboe::PerformanceMode::None)};
    std::atomic<int32_t> mXRunCountAtomic{0};
    std::atomic<int32_t> mBufferSizeInFramesAtomic{0};
    std::atomic<int32_t> mFramesPerBurstAtomic{0};
    std::atomic<int64_t> mFallbackLatencyNsAtomic{25000000LL};
};

}  // namespace monotonic
