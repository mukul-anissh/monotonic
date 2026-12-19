#include "MetronomeTimingCore.h"

#include <algorithm>
#include <cmath>

namespace monotonic {

namespace {
constexpr double kNsPerSecD = 1000000000.0;
constexpr double kNsPerMsD = 1000000.0;
constexpr double kNsPerMinuteD = 60000000000.0;

constexpr double kTimestampAlpha = 0.015;
constexpr double kMaxClockCorrectionRateNsPerSec = 500000.0;  // 0.5 ms/s

constexpr double kFallbackAlphaDown = 0.05;
constexpr double kFallbackAlphaUp = 0.002;
constexpr double kFallbackMaxUpRateNsPerSec = 125000.0;  // 0.125 ms/s (<= 0.5 ms/s)

constexpr double kOutlierThresholdNs = 40000000.0;       // 40 ms
constexpr double kOutlierAgreeToleranceNs = 20000000.0;  // 20 ms

constexpr double kMaxOffsetSlewRateNsPerSec = 1500000.0;  // 1.5 ms/s
constexpr double kHardSnapThresholdNs = 80000000.0;       // 80 ms

constexpr double kJitterEmaAlpha = 0.05;
constexpr double kMaxLoggedJitterMs = 250.0;
constexpr double kLatencyEmaAlpha = 0.05;

// Wide gross sanity window so zero-mean +/-25 ms OEM jitter on low-latency streams
// is never clipped asymmetrically.
constexpr double kGrossMinLatencyNs = -100000000.0;  // -100 ms
constexpr double kGrossMaxLatencyNs = 500000000.0;   // +500 ms

constexpr double kLateJoinGraceNs = 20000000.0;  // 20 ms
}  // namespace

void MetronomeTimingCore::resetStream() noexcept {
    mEpochInitialized = false;
    mEpochNs = 0;
    mRenderedFrames = 0;
    mSmoothedOriginRelNs = 0.0;
    mSmoothedJitterMs = 0.0;
    mSmoothedLatencyMs = 0.0;
    mLatencyInitialized = false;

    mAnchorLocked = false;
    mUsingHardwareTimestamp = false;
    mWarmupCallbackCount = 0;
    mWarmupHwCount = 0;
    mWarmupFallbackCount = 0;
    mWarmupHwSamples.fill(0.0);
    mWarmupFallbackSamples.fill(0.0);
    mConsecutiveHwFailures = 0;
    mOutlierStreak = 0;
    mOutlierRefOriginRelNs = 0.0;

    mActiveSchedule = TransportParams{};
    mPendingSchedule = TransportParams{};
    mHasPending = false;
    mLastAppliedStateVersion = -1;
    mTargetStartTimeNs = 0;
    mStartSlewResidualNs = 0.0;
    mLastTriggeredStep = -1;
    mSawPreStart = false;

    mCurrentBeatIndex.store(-1, std::memory_order_relaxed);
    mMeasuredHardwareLatencyMsAtomic.store(0.0, std::memory_order_relaxed);
    mUsingHardwareTimestampAtomic.store(false, std::memory_order_relaxed);
    mTimestampJitterMsAtomic.store(0.0, std::memory_order_relaxed);
    mIsPlayingAtomic.store(false, std::memory_order_relaxed);
}

int64_t MetronomeTimingCore::getSmoothedOriginTimeNs() const noexcept {
    if (!mEpochInitialized) return 0;
    return mEpochNs + static_cast<int64_t>(std::llround(mSmoothedOriginRelNs));
}

double MetronomeTimingCore::computeMedian(
    const std::array<double, kMaxWarmupSamples>& values,
    size_t count
) noexcept {
    if (count == 0) return 0.0;
    std::array<double, kMaxWarmupSamples> sorted{};
    const size_t n = std::min(count, kMaxWarmupSamples);
    for (size_t i = 0; i < n; ++i) {
        const double key = values[i];
        size_t j = i;
        while (j > 0 && sorted[j - 1] > key) {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = key;
    }
    const size_t mid = n / 2;
    if ((n % 2) == 1) {
        return sorted[mid];
    }
    return 0.5 * (sorted[mid - 1] + sorted[mid]);
}

double MetronomeTimingCore::computeMin(
    const std::array<double, kMaxWarmupSamples>& values,
    size_t count
) noexcept {
    if (count == 0) return 0.0;
    const size_t n = std::min(count, kMaxWarmupSamples);
    double minVal = values[0];
    for (size_t i = 1; i < n; ++i) {
        if (values[i] < minVal) {
            minVal = values[i];
        }
    }
    return minVal;
}

void MetronomeTimingCore::updateOutlierTracker(
    double candidateOriginRelNs,
    double errorNs
) noexcept {
    (void)errorNs;
    if (mOutlierStreak == 0 ||
        std::abs(candidateOriginRelNs - mOutlierRefOriginRelNs) > kOutlierAgreeToleranceNs) {
        mOutlierRefOriginRelNs = candidateOriginRelNs;
        mOutlierStreak = 1;
    } else {
        ++mOutlierStreak;
        mOutlierRefOriginRelNs += 0.2 * (candidateOriginRelNs - mOutlierRefOriginRelNs);
    }

    if (mOutlierStreak >= kOutlierConfirmCount) {
        // Genuine HAL / stream reset after sustained agreement
        mSmoothedOriginRelNs = mOutlierRefOriginRelNs;
        mOutlierStreak = 0;
    }
}

void MetronomeTimingCore::updateClockAnchor(
    const ClockObservation& obs,
    int32_t sampleRate,
    double callbackDurationSec,
    double renderedDurationNs
) noexcept {
    const double nowRelNs = static_cast<double>(obs.nowNs - mEpochNs);
    const double sampleRateD = static_cast<double>(sampleRate);
    const double fallbackLatencyNs = static_cast<double>(std::max<int64_t>(0, obs.fallbackLatencyNs));
    const double candidateFallbackOriginRelNs = nowRelNs + fallbackLatencyNs - renderedDurationNs;

    bool hwTsValid = false;
    double measuredOriginRelNs = 0.0;
    if (obs.hasHardwareTimestamp && obs.tsFramePosition > 0 && obs.tsTimeNs > 0) {
        const int64_t maxReasonableOffset = static_cast<int64_t>(sampleRate) * 2;
        int64_t frameOffset = 0;
        if (obs.streamFramesWritten >= mRenderedFrames &&
            (obs.streamFramesWritten - mRenderedFrames) <= maxReasonableOffset) {
            frameOffset = obs.streamFramesWritten - mRenderedFrames;
        }
        measuredOriginRelNs =
            static_cast<double>(obs.tsTimeNs - mEpochNs) -
            (static_cast<double>(obs.tsFramePosition - frameOffset) * kNsPerSecD) / sampleRateD;
        const double predictedBufPlayRelNs = measuredOriginRelNs + renderedDurationNs;
        const double grossLatencyNs = predictedBufPlayRelNs - nowRelNs;
        if (grossLatencyNs >= kGrossMinLatencyNs && grossLatencyNs <= kGrossMaxLatencyNs) {
            hwTsValid = true;
        }
    }

    if (!mAnchorLocked) {
        ++mWarmupCallbackCount;
        if (hwTsValid && mWarmupHwCount < kMaxWarmupSamples) {
            mWarmupHwSamples[mWarmupHwCount++] = measuredOriginRelNs;
        }
        if (mWarmupFallbackCount < kMaxWarmupSamples) {
            mWarmupFallbackSamples[mWarmupFallbackCount++] = candidateFallbackOriginRelNs;
        }

        const bool readyToLock =
            (static_cast<int32_t>(mWarmupHwCount) >= kWarmupTargetHwSamples) ||
            (mWarmupCallbackCount >= kWarmupMinCallbacks);

        if (readyToLock) {
            if (mWarmupHwCount >= 3 ||
                (mWarmupCallbackCount >= kWarmupMinCallbacks && mWarmupHwCount >= 1)) {
                mSmoothedOriginRelNs = computeMedian(mWarmupHwSamples, mWarmupHwCount);
                mUsingHardwareTimestamp = true;
                mUsingHardwareTimestampAtomic.store(true, std::memory_order_relaxed);
                mConsecutiveHwFailures = 0;
                mOutlierStreak = 0;
            } else {
                mSmoothedOriginRelNs = computeMin(mWarmupFallbackSamples, mWarmupFallbackCount);
                mUsingHardwareTimestamp = false;
                mUsingHardwareTimestampAtomic.store(false, std::memory_order_relaxed);
                mWarmupHwCount = 0;
                mOutlierStreak = 0;
            }
            mAnchorLocked = true;
        } else {
            // During warmup before locking, maintain a smooth initial estimate
            mSmoothedOriginRelNs = hwTsValid
                ? computeMedian(mWarmupHwSamples, mWarmupHwCount)
                : computeMin(mWarmupFallbackSamples, mWarmupFallbackCount);
        }
    } else if (mUsingHardwareTimestamp) {
        if (hwTsValid) {
            mConsecutiveHwFailures = 0;
            const double errorNs = measuredOriginRelNs - mSmoothedOriginRelNs;
            const double absErrMs = std::min(std::abs(errorNs) / kNsPerMsD, kMaxLoggedJitterMs);
            mSmoothedJitterMs += kJitterEmaAlpha * (absErrMs - mSmoothedJitterMs);
            mTimestampJitterMsAtomic.store(mSmoothedJitterMs, std::memory_order_relaxed);

            if (std::abs(errorNs) > kOutlierThresholdNs) {
                updateOutlierTracker(measuredOriginRelNs, errorNs);
            } else {
                mOutlierStreak = 0;
                const double maxStepNs = kMaxClockCorrectionRateNsPerSec * callbackDurationSec;
                const double desiredStepNs = kTimestampAlpha * errorNs;
                mSmoothedOriginRelNs += std::max(-maxStepNs, std::min(maxStepNs, desiredStepNs));
            }
        } else {
            ++mConsecutiveHwFailures;
            if (mConsecutiveHwFailures >= kFallbackSwitchFailureThreshold) {
                mUsingHardwareTimestamp = false;
                mUsingHardwareTimestampAtomic.store(false, std::memory_order_relaxed);
                mWarmupHwCount = 0;
                mOutlierStreak = 0;
            }
            // Freewheel on mSmoothedOriginRelNs during transient failures
        }
    } else {
        // Locked monotonic fallback path (e.g., OpenSL ES or HAL without timestamps)
        if (hwTsValid) {
            if (mWarmupHwCount < kMaxWarmupSamples) {
                mWarmupHwSamples[mWarmupHwCount++] = measuredOriginRelNs;
            }
            if (static_cast<int32_t>(mWarmupHwCount) >= kWarmupTargetHwSamples) {
                const double hwMedian = computeMedian(mWarmupHwSamples, mWarmupHwCount);
                mUsingHardwareTimestamp = true;
                mUsingHardwareTimestampAtomic.store(true, std::memory_order_relaxed);
                mConsecutiveHwFailures = 0;
                mOutlierStreak = 0;
                if (!mActiveSchedule.isPlaying || mLastTriggeredStep < 0) {
                    mSmoothedOriginRelNs = hwMedian;
                }
            }
        } else {
            mWarmupHwCount = 0;
        }

        if (!mUsingHardwareTimestamp) {
            const double errorNs = candidateFallbackOriginRelNs - mSmoothedOriginRelNs;
            const double absErrMs = std::min(std::abs(errorNs) / kNsPerMsD, kMaxLoggedJitterMs);
            mSmoothedJitterMs += kJitterEmaAlpha * (absErrMs - mSmoothedJitterMs);
            mTimestampJitterMsAtomic.store(mSmoothedJitterMs, std::memory_order_relaxed);

            if (std::abs(errorNs) > kOutlierThresholdNs) {
                updateOutlierTracker(candidateFallbackOriginRelNs, errorNs);
            } else {
                mOutlierStreak = 0;
                const double maxDownNs = kMaxClockCorrectionRateNsPerSec * callbackDurationSec;
                const double maxUpNs = kFallbackMaxUpRateNsPerSec * callbackDurationSec;
                if (errorNs < 0.0) {
                    const double step = std::max(-maxDownNs, kFallbackAlphaDown * errorNs);
                    mSmoothedOriginRelNs += step;
                } else if (errorNs > 0.0) {
                    const double step = std::min(maxUpNs, kFallbackAlphaUp * errorNs);
                    mSmoothedOriginRelNs += step;
                }
            }
        }
    }

    const double instantLatencyMs =
        std::max(0.0, (mSmoothedOriginRelNs + renderedDurationNs - nowRelNs) / kNsPerMsD);
    if (!mLatencyInitialized) {
        mSmoothedLatencyMs = instantLatencyMs;
        mLatencyInitialized = true;
    } else {
        mSmoothedLatencyMs += kLatencyEmaAlpha * (instantLatencyMs - mSmoothedLatencyMs);
    }
    mMeasuredHardwareLatencyMsAtomic.store(mSmoothedLatencyMs, std::memory_order_relaxed);
}

void MetronomeTimingCore::consumeTransport(double currentPlayRelNs, double /*nowRelNs*/) noexcept {
    TransportParams incoming{};
    if (!mTransportBuffer.consume(incoming)) {
        return;
    }

    if (incoming.stateVersion != mLastAppliedStateVersion) {
        if (!incoming.isPlaying) {
            mActiveSchedule.isPlaying = false;
            mHasPending = false;
            mTargetStartTimeNs = 0;
            mStartSlewResidualNs = 0.0;
            mLastTriggeredStep = -1;
            mSawPreStart = false;
            mCurrentBeatIndex.store(-1, std::memory_order_relaxed);
        } else {
            const int64_t currentPlayNs = mEpochNs + static_cast<int64_t>(std::llround(currentPlayRelNs));
            const int64_t incomingEffective =
                incoming.localStartTimeNs + incoming.manualOffsetNs;
            const int64_t activeEffective =
                mTargetStartTimeNs +
                static_cast<int64_t>(std::llround(mStartSlewResidualNs)) +
                mActiveSchedule.manualOffsetNs;

            if (mActiveSchedule.isPlaying &&
                incomingEffective > currentPlayNs &&
                incomingEffective > activeEffective) {
                mPendingSchedule = incoming;
                mHasPending = true;
            } else {
                mActiveSchedule = incoming;
                mTargetStartTimeNs = incoming.localStartTimeNs;
                mStartSlewResidualNs = 0.0;
                mHasPending = false;
                mLastTriggeredStep = -1;
                mSawPreStart = false;
            }
        }
        mLastAppliedStateVersion = incoming.stateVersion;
    } else {
        // Same stateVersion: SNTP drift correction, manual calibration, or focus ducking
        const bool activelyPlayingPastPreRoll =
            mActiveSchedule.isPlaying && (mLastTriggeredStep >= 0);

        int64_t deltaNs = 0;
        if (mHasPending) {
            deltaNs = incoming.localStartTimeNs - mPendingSchedule.localStartTimeNs;
            mPendingSchedule.localStartTimeNs = incoming.localStartTimeNs;
            mPendingSchedule.manualOffsetNs = incoming.manualOffsetNs;
            mPendingSchedule.volume = incoming.volume;
            mTargetStartTimeNs += deltaNs;
        } else {
            deltaNs = incoming.localStartTimeNs - mTargetStartTimeNs;
            mTargetStartTimeNs = incoming.localStartTimeNs;
        }

        if (deltaNs != 0) {
            if (activelyPlayingPastPreRoll) {
                mStartSlewResidualNs -= static_cast<double>(deltaNs);
                if (std::abs(mStartSlewResidualNs) > kHardSnapThresholdNs) {
                    // Hard snap only for large phase jumps (> 80 ms), e.g., reconnect recovery
                    mStartSlewResidualNs = 0.0;
                }
            } else {
                // Stopped or inside the initial pre-roll before Beat 1: apply immediately
                mStartSlewResidualNs = 0.0;
            }
        }

        mActiveSchedule.manualOffsetNs = incoming.manualOffsetNs;
        mActiveSchedule.volume = incoming.volume;
    }

    mIsPlayingAtomic.store(mActiveSchedule.isPlaying, std::memory_order_relaxed);
}

void MetronomeTimingCore::processCallback(
    const ClockObservation& obs,
    uint32_t accentBitmask,
    std::array<TriggerEvent, kMaxTriggersPerCallback>& outTriggers,
    size_t& outTriggerCount,
    float& outActiveVolume
) noexcept {
    outTriggerCount = 0;
    if (obs.numFrames <= 0) {
        outActiveVolume = mActiveSchedule.volume;
        return;
    }

    const int32_t sampleRate = std::max(obs.sampleRate, 8000);
    const double sampleRateD = static_cast<double>(sampleRate);
    const double nsPerFrame = kNsPerSecD / sampleRateD;
    const double callbackDurationSec = static_cast<double>(obs.numFrames) / sampleRateD;
    const double renderedDurationNs = static_cast<double>(mRenderedFrames) * nsPerFrame;

    if (!mEpochInitialized) {
        mEpochNs = obs.nowNs;
        mEpochInitialized = true;
        mSmoothedOriginRelNs = static_cast<double>(std::max<int64_t>(0, obs.fallbackLatencyNs));
    }

    updateClockAnchor(obs, sampleRate, callbackDurationSec, renderedDurationNs);

    const double bufferStartPlayRelNs = mSmoothedOriginRelNs + renderedDurationNs;
    const double nowRelNs = static_cast<double>(obs.nowNs - mEpochNs);
    consumeTransport(bufferStartPlayRelNs, nowRelNs);

    outActiveVolume = mActiveSchedule.volume;

    // Linearly ramp residual SNTP offset slew across this callback (<= 1.5 ms/s)
    const double slewStartNs = mStartSlewResidualNs;
    double slewEndNs = slewStartNs;
    if (mActiveSchedule.isPlaying && slewStartNs != 0.0) {
        const double maxSlewNs = kMaxOffsetSlewRateNsPerSec * callbackDurationSec;
        if (std::abs(slewStartNs) <= maxSlewNs) {
            slewEndNs = 0.0;
        } else if (slewStartNs > 0.0) {
            slewEndNs = slewStartNs - maxSlewNs;
        } else {
            slewEndNs = slewStartNs + maxSlewNs;
        }
    }
    const double slewSlopeNs = (slewEndNs - slewStartNs) / static_cast<double>(obs.numFrames);

    for (int32_t i = 0; i < obs.numFrames; ++i) {
        const double framePlayRelNs = bufferStartPlayRelNs + static_cast<double>(i) * nsPerFrame;
        const double slewAtFrameNs = slewStartNs + slewSlopeNs * static_cast<double>(i);

        if (mHasPending) {
            const double pendingEffectiveRelNs =
                static_cast<double>(mPendingSchedule.localStartTimeNs - mEpochNs) +
                slewAtFrameNs +
                static_cast<double>(mPendingSchedule.manualOffsetNs);
            if (framePlayRelNs >= pendingEffectiveRelNs) {
                mActiveSchedule = mPendingSchedule;
                mTargetStartTimeNs = mPendingSchedule.localStartTimeNs;
                mHasPending = false;
                mLastTriggeredStep = -1;
                mSawPreStart = true;
                outActiveVolume = mActiveSchedule.volume;
            }
        }

        if (!mActiveSchedule.isPlaying ||
            mActiveSchedule.bpm < 20.0 || mActiveSchedule.bpm > 500.0 ||
            mActiveSchedule.beatsPerBar < 1 || mActiveSchedule.beatsPerBar > 16 ||
            mActiveSchedule.subdivision < 1 || mActiveSchedule.subdivision > 4) {
            continue;
        }

        const double effectiveStartRelNs =
            static_cast<double>(mTargetStartTimeNs - mEpochNs) +
            slewAtFrameNs +
            static_cast<double>(mActiveSchedule.manualOffsetNs);

        if (framePlayRelNs < effectiveStartRelNs) {
            if (mLastTriggeredStep < 0) {
                mSawPreStart = true;
                mCurrentBeatIndex.store(-1, std::memory_order_relaxed);
            }
            continue;
        }

        const double elapsedNs = framePlayRelNs - effectiveStartRelNs;
        const double stepDurationNs =
            (kNsPerMinuteD / mActiveSchedule.bpm) /
            static_cast<double>(mActiveSchedule.subdivision);
        const int64_t stepIndex = static_cast<int64_t>(std::floor(elapsedNs / stepDurationNs));

        bool shouldTrigger = false;
        if (mLastTriggeredStep < 0) {
            if (stepIndex == 0 && (mSawPreStart || elapsedNs < kLateJoinGraceNs)) {
                shouldTrigger = true;
            } else {
                // Joined mid-stream: align step state silently until next beat edge
                mLastTriggeredStep = stepIndex;
                const int32_t beatIdx = static_cast<int32_t>(
                    (stepIndex / mActiveSchedule.subdivision) % mActiveSchedule.beatsPerBar
                );
                mCurrentBeatIndex.store(beatIdx, std::memory_order_relaxed);
            }
        } else if (stepIndex > mLastTriggeredStep) {
            shouldTrigger = true;
        }

        if (shouldTrigger) {
            mLastTriggeredStep = stepIndex;
            const int32_t beatIdx = static_cast<int32_t>(
                (stepIndex / mActiveSchedule.subdivision) % mActiveSchedule.beatsPerBar
            );
            const uint32_t accentLevel = (beatIdx >= 0 && beatIdx < 16)
                ? ((accentBitmask >> (static_cast<uint32_t>(beatIdx) * 2u)) & 0x3u)
                : 1u;
            const bool isMainBeat = (stepIndex % mActiveSchedule.subdivision == 0);

            if (accentLevel != 0u && outTriggerCount < kMaxTriggersPerCallback) {
                TriggerEvent ev;
                ev.frameOffset = i;
                ev.stepIndex = stepIndex;
                ev.beatIndex = beatIdx;
                ev.isMainBeat = isMainBeat;
                if (isMainBeat) {
                    ev.clickType = accentLevel >= 2u ? ClickType::Accent : ClickType::Regular;
                } else {
                    ev.clickType = ClickType::Subdivision;
                }
                outTriggers[outTriggerCount++] = ev;
            }

            if (isMainBeat) {
                mCurrentBeatIndex.store(beatIdx, std::memory_order_relaxed);
                mBeatSequence.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    mStartSlewResidualNs = slewEndNs;
    mRenderedFrames += static_cast<int64_t>(obs.numFrames);
}

}  // namespace monotonic
