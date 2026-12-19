#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "ClickSynth.h"

namespace monotonic {

struct TransportParams {
    bool isPlaying{false};
    int64_t localStartTimeNs{0};
    double bpm{120.0};
    int32_t beatsPerBar{4};
    int32_t subdivision{1};
    int64_t manualOffsetNs{0};
    float volume{0.85f};
    int64_t stateVersion{0};
};

/**
 * Single-producer, single-consumer wait-free triple buffer for passing transport
 * snapshots from JNI control calls to the real-time audio callback without locks.
 */
template <typename T>
class TripleBuffer {
public:
    TripleBuffer() {
        mMiddle.store(static_cast<uint8_t>(2u << 1u), std::memory_order_relaxed);
    }

    void publish(const T& value) noexcept {
        mSlots[mWriterIdx] = value;
        const uint8_t nextMiddle = static_cast<uint8_t>((mWriterIdx << 1u) | 1u);
        const uint8_t prev = mMiddle.exchange(nextMiddle, std::memory_order_acq_rel);
        mWriterIdx = static_cast<uint8_t>(prev >> 1u);
    }

    bool consume(T& out) noexcept {
        const uint8_t curr = mMiddle.load(std::memory_order_acquire);
        if ((curr & 1u) == 0u) {
            return false;
        }
        const uint8_t nextMiddle = static_cast<uint8_t>(mReaderIdx << 1u);
        const uint8_t prev = mMiddle.exchange(nextMiddle, std::memory_order_acq_rel);
        mReaderIdx = static_cast<uint8_t>(prev >> 1u);
        out = mSlots[mReaderIdx];
        return true;
    }

private:
    std::array<T, 3> mSlots{};
    uint8_t mWriterIdx{0};
    uint8_t mReaderIdx{1};
    std::atomic<uint8_t> mMiddle{0};
};

struct ClockObservation {
    int64_t nowNs{0};
    int32_t sampleRate{48000};
    int32_t numFrames{0};
    int64_t streamFramesWritten{0};
    bool hasHardwareTimestamp{false};
    int64_t tsFramePosition{0};
    int64_t tsTimeNs{0};
    int64_t fallbackLatencyNs{25000000LL};
};

struct TriggerEvent {
    int32_t frameOffset{0};
    int64_t stepIndex{0};
    int32_t beatIndex{0};
    bool isMainBeat{false};
    ClickType clickType{ClickType::Regular};
};

/**
 * Pure C++17, real-time safe, sample-locked timing core.
 *
 * Zero heap allocations, zero locks, zero JNI calls, zero logging, and zero
 * Android/Oboe dependencies so it can be exercised directly by host unit tests.
 */
class MetronomeTimingCore {
public:
    static constexpr size_t kMaxTriggersPerCallback = 16;

    MetronomeTimingCore() = default;

    /**
     * Resets stream-relative anchor and playback state. Call only while the audio
     * stream is stopped (or before the first callback in tests).
     */
    void resetStream() noexcept;

    /**
     * Publishes a transport snapshot from the serialized producer side.
     */
    void publishTransport(const TransportParams& params) noexcept {
        mTransportBuffer.publish(params);
    }

    /**
     * Advances the sample-locked clock filter, consumes any pending transport update,
     * slews active network offset corrections, and emits audible click triggers for
     * the current audio callback buffer.
     */
    void processCallback(
        const ClockObservation& obs,
        uint32_t accentBitmask,
        std::array<TriggerEvent, kMaxTriggersPerCallback>& outTriggers,
        size_t& outTriggerCount,
        float& outActiveVolume
    ) noexcept;

    // Lock-free diagnostics exposed to MetronomeEngine / Kotlin UI
    int32_t getCurrentBeatIndex() const noexcept {
        return mCurrentBeatIndex.load(std::memory_order_relaxed);
    }

    int64_t getBeatSequence() const noexcept {
        return mBeatSequence.load(std::memory_order_relaxed);
    }

    double getMeasuredHardwareLatencyMs() const noexcept {
        return mMeasuredHardwareLatencyMsAtomic.load(std::memory_order_relaxed);
    }

    bool isUsingHardwareTimestamp() const noexcept {
        return mUsingHardwareTimestampAtomic.load(std::memory_order_relaxed);
    }

    double getTimestampJitterMs() const noexcept {
        return mTimestampJitterMsAtomic.load(std::memory_order_relaxed);
    }

    bool isActivelyPlaying() const noexcept {
        return mIsPlayingAtomic.load(std::memory_order_relaxed);
    }

    // Audio-thread / test inspection helpers
    int64_t getRenderedFrames() const noexcept { return mRenderedFrames; }
    int64_t getSmoothedOriginTimeNs() const noexcept;
    double getStartSlewResidualNs() const noexcept { return mStartSlewResidualNs; }
    bool isAnchorLocked() const noexcept { return mAnchorLocked; }

private:
    static constexpr size_t kMaxWarmupSamples = 9;
    static constexpr int32_t kWarmupMinCallbacks = 8;
    static constexpr int32_t kWarmupTargetHwSamples = 5;
    static constexpr int32_t kOutlierConfirmCount = 10;
    static constexpr int32_t kFallbackSwitchFailureThreshold = 25;

    static double computeMedian(const std::array<double, kMaxWarmupSamples>& values, size_t count) noexcept;
    static double computeMin(const std::array<double, kMaxWarmupSamples>& values, size_t count) noexcept;

    void updateClockAnchor(
        const ClockObservation& obs,
        int32_t sampleRate,
        double callbackDurationSec,
        double renderedDurationNs
    ) noexcept;

    void updateOutlierTracker(double candidateOriginRelNs, double errorNs) noexcept;
    void consumeTransport(double currentPlayRelNs, double nowRelNs) noexcept;

    TripleBuffer<TransportParams> mTransportBuffer;

    // Audio-thread-only clock filter state (epoch-relative double for sub-ns precision)
    bool mEpochInitialized{false};
    int64_t mEpochNs{0};
    int64_t mRenderedFrames{0};
    double mSmoothedOriginRelNs{0.0};
    double mSmoothedJitterMs{0.0};
    double mSmoothedLatencyMs{0.0};
    bool mLatencyInitialized{false};

    bool mAnchorLocked{false};
    bool mUsingHardwareTimestamp{false};
    int32_t mWarmupCallbackCount{0};
    size_t mWarmupHwCount{0};
    size_t mWarmupFallbackCount{0};
    std::array<double, kMaxWarmupSamples> mWarmupHwSamples{};
    std::array<double, kMaxWarmupSamples> mWarmupFallbackSamples{};
    int32_t mConsecutiveHwFailures{0};
    int32_t mOutlierStreak{0};
    double mOutlierRefOriginRelNs{0.0};

    // Audio-thread-only playback and slew state
    TransportParams mActiveSchedule{};
    TransportParams mPendingSchedule{};
    bool mHasPending{false};
    int64_t mLastAppliedStateVersion{-1};
    int64_t mTargetStartTimeNs{0};
    double mStartSlewResidualNs{0.0};
    int64_t mLastTriggeredStep{-1};
    bool mSawPreStart{false};

    // Lock-free diagnostics
    std::atomic<int32_t> mCurrentBeatIndex{-1};
    std::atomic<int64_t> mBeatSequence{0};
    std::atomic<double> mMeasuredHardwareLatencyMsAtomic{0.0};
    std::atomic<bool> mUsingHardwareTimestampAtomic{false};
    std::atomic<double> mTimestampJitterMsAtomic{0.0};
    std::atomic<bool> mIsPlayingAtomic{false};
};

}  // namespace monotonic
