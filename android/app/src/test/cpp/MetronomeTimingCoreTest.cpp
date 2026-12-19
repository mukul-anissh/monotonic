#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "MetronomeTimingCore.h"

namespace {

using monotonic::ClickType;
using monotonic::ClockObservation;
using monotonic::MetronomeTimingCore;
using monotonic::TransportParams;
using monotonic::TriggerEvent;

constexpr int32_t kSampleRate = 48000;
constexpr int32_t kFramesPerCallback = 192;  // 4 ms per callback
constexpr uint32_t kDefaultAccentMask = 0x55555556u;  // Beat 0 accent, rest regular
constexpr double kNsPerSecD = 1000000000.0;
constexpr double kNsPerMsD = 1000000.0;

struct RecordedTrigger {
    int64_t renderedSample;
    int64_t stepIndex;
    int32_t beatIndex;
    bool isMainBeat;
    ClickType clickType;
};

void assertTrue(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << "\n";
        std::exit(1);
    }
}

void assertNear(double actual, double expected, double tolerance, const std::string& message) {
    if (std::abs(actual - expected) > tolerance) {
        std::cerr << "FAIL: " << message << " (actual=" << actual
                  << ", expected=" << expected
                  << ", tol=" << tolerance << ")\n";
        std::exit(1);
    }
}

void testNoisyOemHardwareTimestampJitter25ms() {
    MetronomeTimingCore core;
    std::mt19937 rng(12345u);
    std::uniform_real_distribution<double> jitterDistMs(-25.0, 25.0);

    const int64_t baseEpochNs = 100000000000LL;
    const int64_t hwLatencyNs = 12000000LL;  // 12 ms true hardware latency
    const int64_t trueOriginNs = baseEpochNs + hwLatencyNs;
    const int64_t startTimeNs = trueOriginNs + 500000000LL;  // 500 ms pre-roll

    TransportParams tp;
    tp.isPlaying = true;
    tp.localStartTimeNs = startTimeNs;
    tp.bpm = 120.0;  // 500 ms beat period
    tp.beatsPerBar = 4;
    tp.subdivision = 1;
    tp.manualOffsetNs = 0;
    tp.volume = 0.85f;
    tp.stateVersion = 1;
    core.publishTransport(tp);

    std::vector<RecordedTrigger> recorded;
    std::array<TriggerEvent, MetronomeTimingCore::kMaxTriggersPerCallback> triggers{};
    const int totalCallbacks = 2500;  // 10 seconds -> ~19 beats

    for (int cb = 0; cb < totalCallbacks; ++cb) {
        const int64_t renderedFrame = static_cast<int64_t>(cb) * kFramesPerCallback;
        const int64_t cbNowNs = baseEpochNs + static_cast<int64_t>(
            std::llround((static_cast<double>(renderedFrame) * kNsPerSecD) / kSampleRate)
        );

        double jitterMs = jitterDistMs(rng);
        // Inject periodic extreme outlier spikes (+120 ms / -90 ms)
        if (cb > 20 && cb % 130 == 0) {
            jitterMs = 120.0;
        } else if (cb > 20 && cb % 130 == 65) {
            jitterMs = -90.0;
        }

        const int64_t tsPos = std::max<int64_t>(1, renderedFrame + 64);
        const int64_t tsTimeNs = trueOriginNs + static_cast<int64_t>(
            std::llround((static_cast<double>(tsPos) * kNsPerSecD) / kSampleRate + jitterMs * kNsPerMsD)
        );

        ClockObservation obs;
        obs.nowNs = cbNowNs;
        obs.sampleRate = kSampleRate;
        obs.numFrames = kFramesPerCallback;
        obs.streamFramesWritten = renderedFrame;
        obs.hasHardwareTimestamp = true;
        obs.tsFramePosition = tsPos;
        obs.tsTimeNs = tsTimeNs;
        obs.fallbackLatencyNs = hwLatencyNs;

        size_t triggerCount = 0;
        float volume = 0.0f;
        core.processCallback(obs, kDefaultAccentMask, triggers, triggerCount, volume);

        for (size_t t = 0; t < triggerCount; ++t) {
            recorded.push_back(RecordedTrigger{
                renderedFrame + triggers[t].frameOffset,
                triggers[t].stepIndex,
                triggers[t].beatIndex,
                triggers[t].isMainBeat,
                triggers[t].clickType
            });
        }
    }

    assertTrue(core.isAnchorLocked(), "Anchor should be locked");
    assertTrue(core.isUsingHardwareTimestamp(), "Should use hardware timestamp anchor");
    assertTrue(core.getTimestampJitterMs() > 5.0, "Smoothed jitter diagnostic should exceed 5 ms");
    assertTrue(recorded.size() >= 18, "Should render at least 18 beats in 10 seconds");

    for (size_t i = 1; i < recorded.size(); ++i) {
        assertTrue(
            recorded[i].stepIndex == recorded[i - 1].stepIndex + 1,
            "Step indices must increment strictly by +1 (no double triggers or skips)"
        );
        const double intervalMs =
            (static_cast<double>(recorded[i].renderedSample - recorded[i - 1].renderedSample) * 1000.0) /
            static_cast<double>(kSampleRate);
        assertNear(intervalMs, 500.0, 0.5, "Consecutive beat interval under +/-25ms jitter");
    }

    std::cout << "PASS: testNoisyOemHardwareTimestampJitter25ms (beats=" << recorded.size()
              << ", jitterMs=" << core.getTimestampJitterMs() << ")\n";
}

void testHalResetAfterTenConsecutiveOutliers() {
    MetronomeTimingCore core;
    const int64_t baseEpochNs = 200000000000LL;
    const int64_t hwLatencyNs = 10000000LL;
    const int64_t initialOriginNs = baseEpochNs + hwLatencyNs;
    const int64_t shiftedOriginNs = initialOriginNs + 65000000LL;  // +65 ms genuine HAL reset

    std::array<TriggerEvent, MetronomeTimingCore::kMaxTriggersPerCallback> triggers{};
    auto runCb = [&](int cb, int64_t originNs) {
        const int64_t renderedFrame = static_cast<int64_t>(cb) * kFramesPerCallback;
        const int64_t cbNowNs = baseEpochNs + static_cast<int64_t>(
            std::llround((static_cast<double>(renderedFrame) * kNsPerSecD) / kSampleRate)
        );
        const int64_t tsPos = renderedFrame + 48;
        const int64_t tsTimeNs = originNs + static_cast<int64_t>(
            std::llround((static_cast<double>(tsPos) * kNsPerSecD) / kSampleRate)
        );

        ClockObservation obs;
        obs.nowNs = cbNowNs;
        obs.sampleRate = kSampleRate;
        obs.numFrames = kFramesPerCallback;
        obs.streamFramesWritten = renderedFrame;
        obs.hasHardwareTimestamp = true;
        obs.tsFramePosition = tsPos;
        obs.tsTimeNs = tsTimeNs;
        obs.fallbackLatencyNs = hwLatencyNs;

        size_t triggerCount = 0;
        float volume = 0.0f;
        core.processCallback(obs, kDefaultAccentMask, triggers, triggerCount, volume);
    };

    // Warmup & stabilize
    for (int cb = 0; cb < 20; ++cb) {
        runCb(cb, initialOriginNs);
    }
    assertNear(
        static_cast<double>(core.getSmoothedOriginTimeNs() - initialOriginNs) / kNsPerMsD,
        0.0,
        0.1,
        "Initial anchor should match initialOriginNs"
    );

    // 5 outlier readings should be ignored (less than 10 consecutive)
    for (int cb = 20; cb < 25; ++cb) {
        runCb(cb, shiftedOriginNs);
    }
    assertNear(
        static_cast<double>(core.getSmoothedOriginTimeNs() - initialOriginNs) / kNsPerMsD,
        0.0,
        0.1,
        "5 outliers must not move smoothed origin"
    );

    // One clean reading resets the outlier streak
    runCb(25, initialOriginNs);
    // 9 consecutive outliers still ignored
    for (int cb = 26; cb < 35; ++cb) {
        runCb(cb, shiftedOriginNs);
    }
    assertNear(
        static_cast<double>(core.getSmoothedOriginTimeNs() - initialOriginNs) / kNsPerMsD,
        0.0,
        0.1,
        "9 consecutive outliers must not snap anchor yet"
    );

    // 10th consecutive agreeing outlier confirms genuine HAL reset
    runCb(35, shiftedOriginNs);
    assertNear(
        static_cast<double>(core.getSmoothedOriginTimeNs() - shiftedOriginNs) / kNsPerMsD,
        0.0,
        0.5,
        "10 consecutive agreeing readings must re-anchor to shiftedOriginNs"
    );

    std::cout << "PASS: testHalResetAfterTenConsecutiveOutliers\n";
}

void testMonotonicFallbackBurstyCallbacks() {
    MetronomeTimingCore core;
    std::mt19937 rng(67890u);
    std::uniform_real_distribution<double> delayDistMs(0.0, 18.0);

    const int64_t baseEpochNs = 300000000000LL;
    const int64_t fallbackLatencyNs = 24000000LL;
    const int64_t startTimeNs = baseEpochNs + fallbackLatencyNs + 500000000LL;

    TransportParams tp;
    tp.isPlaying = true;
    tp.localStartTimeNs = startTimeNs;
    tp.bpm = 120.0;
    tp.beatsPerBar = 4;
    tp.subdivision = 1;
    tp.volume = 0.85f;
    tp.stateVersion = 1;
    core.publishTransport(tp);

    std::vector<RecordedTrigger> recorded;
    std::array<TriggerEvent, MetronomeTimingCore::kMaxTriggersPerCallback> triggers{};
    int64_t prevNowNs = baseEpochNs;

    for (int cb = 0; cb < 2500; ++cb) {
        const int64_t renderedFrame = static_cast<int64_t>(cb) * kFramesPerCallback;
        const int64_t idealNowNs = baseEpochNs + static_cast<int64_t>(
            std::llround((static_cast<double>(renderedFrame) * kNsPerSecD) / kSampleRate)
        );

        // Simulate bursty OpenSL ES scheduling: double-bursts (0.2ms apart) and 0..18ms late arrivals
        int64_t noisyNowNs = idealNowNs;
        if (cb % 2 == 1) {
            noisyNowNs = std::max<int64_t>(prevNowNs + 200000LL, idealNowNs);
        } else {
            noisyNowNs = idealNowNs + static_cast<int64_t>(std::llround(delayDistMs(rng) * kNsPerMsD));
        }
        if (noisyNowNs < prevNowNs) {
            noisyNowNs = prevNowNs;
        }
        prevNowNs = noisyNowNs;

        ClockObservation obs;
        obs.nowNs = noisyNowNs;
        obs.sampleRate = kSampleRate;
        obs.numFrames = kFramesPerCallback;
        obs.streamFramesWritten = 0;  // Simulate broken OpenSL ES framesWritten counter
        obs.hasHardwareTimestamp = false;
        obs.fallbackLatencyNs = fallbackLatencyNs;

        size_t triggerCount = 0;
        float volume = 0.0f;
        core.processCallback(obs, kDefaultAccentMask, triggers, triggerCount, volume);

        for (size_t t = 0; t < triggerCount; ++t) {
            recorded.push_back(RecordedTrigger{
                renderedFrame + triggers[t].frameOffset,
                triggers[t].stepIndex,
                triggers[t].beatIndex,
                triggers[t].isMainBeat,
                triggers[t].clickType
            });
        }
    }

    assertTrue(core.isAnchorLocked(), "Fallback anchor should be locked");
    assertTrue(!core.isUsingHardwareTimestamp(), "Should report Monotonic Fallback");
    assertTrue(recorded.size() >= 18, "Should render at least 18 beats");

    for (size_t i = 1; i < recorded.size(); ++i) {
        assertTrue(
            recorded[i].stepIndex == recorded[i - 1].stepIndex + 1,
            "Fallback mode must never double trigger or skip"
        );
        const double intervalMs =
            (static_cast<double>(recorded[i].renderedSample - recorded[i - 1].renderedSample) * 1000.0) /
            static_cast<double>(kSampleRate);
        assertNear(intervalMs, 500.0, 0.5, "Consecutive beat interval under bursty OpenSL ES callbacks");
    }

    std::cout << "PASS: testMonotonicFallbackBurstyCallbacks (beats=" << recorded.size() << ")\n";
}

void runSlewDirectionTest(int64_t offsetDeltaNs, const std::string& label) {
    MetronomeTimingCore core;
    const int64_t baseEpochNs = 400000000000LL;
    const int64_t hwLatencyNs = 10000000LL;
    const int64_t trueOriginNs = baseEpochNs + hwLatencyNs;
    const int64_t initialStartNs = trueOriginNs + 500000000LL;  // 0.5s pre-roll

    TransportParams tp;
    tp.isPlaying = true;
    tp.localStartTimeNs = initialStartNs;
    tp.bpm = 120.0;
    tp.beatsPerBar = 4;
    tp.subdivision = 1;
    tp.volume = 0.85f;
    tp.stateVersion = 1;
    core.publishTransport(tp);

    std::vector<RecordedTrigger> recorded;
    std::array<TriggerEvent, MetronomeTimingCore::kMaxTriggersPerCallback> triggers{};
    const int shiftCallback = 625;  // 2.5 seconds in (after ~4 beats)
    const int totalCallbacks = 5000;  // 20 seconds total

    for (int cb = 0; cb < totalCallbacks; ++cb) {
        if (cb == shiftCallback) {
            tp.localStartTimeNs = initialStartNs + offsetDeltaNs;
            // Same stateVersion -> background SNTP resync update
            core.publishTransport(tp);
        }

        const int64_t renderedFrame = static_cast<int64_t>(cb) * kFramesPerCallback;
        const int64_t cbNowNs = baseEpochNs + static_cast<int64_t>(
            std::llround((static_cast<double>(renderedFrame) * kNsPerSecD) / kSampleRate)
        );
        const int64_t tsPos = std::max<int64_t>(1, renderedFrame + 64);
        const int64_t tsTimeNs = trueOriginNs + static_cast<int64_t>(
            std::llround((static_cast<double>(tsPos) * kNsPerSecD) / kSampleRate)
        );

        ClockObservation obs;
        obs.nowNs = cbNowNs;
        obs.sampleRate = kSampleRate;
        obs.numFrames = kFramesPerCallback;
        obs.streamFramesWritten = renderedFrame;
        obs.hasHardwareTimestamp = true;
        obs.tsFramePosition = tsPos;
        obs.tsTimeNs = tsTimeNs;
        obs.fallbackLatencyNs = hwLatencyNs;

        size_t triggerCount = 0;
        float volume = 0.0f;
        core.processCallback(obs, kDefaultAccentMask, triggers, triggerCount, volume);

        for (size_t t = 0; t < triggerCount; ++t) {
            recorded.push_back(RecordedTrigger{
                renderedFrame + triggers[t].frameOffset,
                triggers[t].stepIndex,
                triggers[t].beatIndex,
                triggers[t].isMainBeat,
                triggers[t].clickType
            });
        }
    }

    assertTrue(recorded.size() >= 35, label + ": expected >= 35 beats");
    double maxDeviationMs = 0.0;
    for (size_t i = 1; i < recorded.size(); ++i) {
        assertTrue(
            recorded[i].stepIndex == recorded[i - 1].stepIndex + 1,
            label + ": step indices must increment strictly by +1"
        );
        const double intervalMs =
            (static_cast<double>(recorded[i].renderedSample - recorded[i - 1].renderedSample) * 1000.0) /
            static_cast<double>(kSampleRate);
        const double devMs = std::abs(intervalMs - 500.0);
        maxDeviationMs = std::max(maxDeviationMs, devMs);
        assertTrue(devMs <= 1.0, label + ": single beat jumped by " + std::to_string(devMs) + " ms");
    }

    // Verify phase converged to new target by the final beat (~17.5s after shift)
    const RecordedTrigger& last = recorded.back();
    const double lastBeatPlayNs =
        static_cast<double>(trueOriginNs) +
        (static_cast<double>(last.renderedSample) * kNsPerSecD) / static_cast<double>(kSampleRate);
    const double expectedTargetPlayNs =
        static_cast<double>(initialStartNs + offsetDeltaNs) +
        static_cast<double>(last.stepIndex) * 500.0 * kNsPerMsD;
    const double finalErrorMs = (lastBeatPlayNs - expectedTargetPlayNs) / kNsPerMsD;
    assertNear(finalErrorMs, 0.0, 0.5, label + ": final phase should converge to shifted target");
    assertNear(core.getStartSlewResidualNs(), 0.0, 1.0, label + ": slew residual should reach 0");

    std::cout << "PASS: " << label << " (maxBeatDevMs=" << maxDeviationMs
              << ", finalErrorMs=" << finalErrorMs << ")\n";
}

void testSlewRateLimitedOffsetChange20msMidPlayback() {
    runSlewDirectionTest(20000000LL, "testSlewRateLimitedOffsetChange20msMidPlayback(+20ms)");
    runSlewDirectionTest(-20000000LL, "testSlewRateLimitedOffsetChange20msMidPlayback(-20ms)");
}

void testPreRollOffsetSnapsImmediately() {
    MetronomeTimingCore core;
    const int64_t baseEpochNs = 500000000000LL;
    const int64_t hwLatencyNs = 10000000LL;
    const int64_t trueOriginNs = baseEpochNs + hwLatencyNs;
    const int64_t initialStartNs = trueOriginNs + 1500000000LL;  // 1.5s pre-roll
    const int64_t shiftedStartNs = initialStartNs + 20000000LL;  // +20 ms during pre-roll

    TransportParams tp;
    tp.isPlaying = true;
    tp.localStartTimeNs = initialStartNs;
    tp.bpm = 120.0;
    tp.beatsPerBar = 4;
    tp.subdivision = 1;
    tp.volume = 0.85f;
    tp.stateVersion = 1;
    core.publishTransport(tp);

    std::vector<RecordedTrigger> recorded;
    std::array<TriggerEvent, MetronomeTimingCore::kMaxTriggersPerCallback> triggers{};

    for (int cb = 0; cb < 500; ++cb) {  // 2.0s total
        if (cb == 100) {  // 0.4s in, still in pre-roll
            tp.localStartTimeNs = shiftedStartNs;
            core.publishTransport(tp);
        }

        const int64_t renderedFrame = static_cast<int64_t>(cb) * kFramesPerCallback;
        const int64_t cbNowNs = baseEpochNs + static_cast<int64_t>(
            std::llround((static_cast<double>(renderedFrame) * kNsPerSecD) / kSampleRate)
        );
        const int64_t tsPos = std::max<int64_t>(1, renderedFrame + 48);
        const int64_t tsTimeNs = trueOriginNs + static_cast<int64_t>(
            std::llround((static_cast<double>(tsPos) * kNsPerSecD) / kSampleRate)
        );

        ClockObservation obs;
        obs.nowNs = cbNowNs;
        obs.sampleRate = kSampleRate;
        obs.numFrames = kFramesPerCallback;
        obs.streamFramesWritten = renderedFrame;
        obs.hasHardwareTimestamp = true;
        obs.tsFramePosition = tsPos;
        obs.tsTimeNs = tsTimeNs;
        obs.fallbackLatencyNs = hwLatencyNs;

        size_t triggerCount = 0;
        float volume = 0.0f;
        core.processCallback(obs, kDefaultAccentMask, triggers, triggerCount, volume);

        for (size_t t = 0; t < triggerCount; ++t) {
            recorded.push_back(RecordedTrigger{
                renderedFrame + triggers[t].frameOffset,
                triggers[t].stepIndex,
                triggers[t].beatIndex,
                triggers[t].isMainBeat,
                triggers[t].clickType
            });
        }
    }

    assertTrue(!recorded.empty(), "Beat 0 should have fired");
    assertTrue(recorded[0].stepIndex == 0, "First trigger should be step 0");
    const double beat0PlayNs =
        static_cast<double>(trueOriginNs) +
        (static_cast<double>(recorded[0].renderedSample) * kNsPerSecD) / static_cast<double>(kSampleRate);
    const double beat0ErrorMs = (beat0PlayNs - static_cast<double>(shiftedStartNs)) / kNsPerMsD;
    assertNear(beat0ErrorMs, 0.0, 0.5, "Pre-roll offset update must snap Beat 0 immediately");
    assertNear(core.getStartSlewResidualNs(), 0.0, 0.1, "Pre-roll snap leaves zero slew residual");

    std::cout << "PASS: testPreRollOffsetSnapsImmediately (beat0ErrorMs=" << beat0ErrorMs << ")\n";
}

void testHardSnapAbove80msError() {
    MetronomeTimingCore core;
    const int64_t baseEpochNs = 600000000000LL;
    const int64_t hwLatencyNs = 10000000LL;
    const int64_t trueOriginNs = baseEpochNs + hwLatencyNs;
    const int64_t initialStartNs = trueOriginNs + 500000000LL;
    const int64_t shiftedStartNs = initialStartNs + 100000000LL;  // +100 ms (> 80 ms threshold)

    TransportParams tp;
    tp.isPlaying = true;
    tp.localStartTimeNs = initialStartNs;
    tp.bpm = 120.0;
    tp.beatsPerBar = 4;
    tp.subdivision = 1;
    tp.volume = 0.85f;
    tp.stateVersion = 1;
    core.publishTransport(tp);

    std::vector<RecordedTrigger> recorded;
    std::array<TriggerEvent, MetronomeTimingCore::kMaxTriggersPerCallback> triggers{};

    for (int cb = 0; cb < 1000; ++cb) {  // 4.0 seconds
        if (cb == 400) {  // 1.6s in (after beat 0, 1, 2)
            tp.localStartTimeNs = shiftedStartNs;
            core.publishTransport(tp);
        }

        const int64_t renderedFrame = static_cast<int64_t>(cb) * kFramesPerCallback;
        const int64_t cbNowNs = baseEpochNs + static_cast<int64_t>(
            std::llround((static_cast<double>(renderedFrame) * kNsPerSecD) / kSampleRate)
        );
        const int64_t tsPos = std::max<int64_t>(1, renderedFrame + 48);
        const int64_t tsTimeNs = trueOriginNs + static_cast<int64_t>(
            std::llround((static_cast<double>(tsPos) * kNsPerSecD) / kSampleRate)
        );

        ClockObservation obs;
        obs.nowNs = cbNowNs;
        obs.sampleRate = kSampleRate;
        obs.numFrames = kFramesPerCallback;
        obs.streamFramesWritten = renderedFrame;
        obs.hasHardwareTimestamp = true;
        obs.tsFramePosition = tsPos;
        obs.tsTimeNs = tsTimeNs;
        obs.fallbackLatencyNs = hwLatencyNs;

        size_t triggerCount = 0;
        float volume = 0.0f;
        core.processCallback(obs, kDefaultAccentMask, triggers, triggerCount, volume);

        for (size_t t = 0; t < triggerCount; ++t) {
            recorded.push_back(RecordedTrigger{
                renderedFrame + triggers[t].frameOffset,
                triggers[t].stepIndex,
                triggers[t].beatIndex,
                triggers[t].isMainBeat,
                triggers[t].clickType
            });
        }
    }

    assertTrue(recorded.size() >= 6, "Expected >= 6 beats");
    for (size_t i = 1; i < recorded.size(); ++i) {
        assertTrue(
            recorded[i].stepIndex == recorded[i - 1].stepIndex + 1,
            "Hard snap must never double trigger or skip"
        );
    }
    assertNear(core.getStartSlewResidualNs(), 0.0, 0.1, "Error > 80 ms must hard-snap cleanly");

    const RecordedTrigger& last = recorded.back();
    const double lastBeatPlayNs =
        static_cast<double>(trueOriginNs) +
        (static_cast<double>(last.renderedSample) * kNsPerSecD) / static_cast<double>(kSampleRate);
    const double expectedTargetPlayNs =
        static_cast<double>(shiftedStartNs) +
        static_cast<double>(last.stepIndex) * 500.0 * kNsPerMsD;
    assertNear((lastBeatPlayNs - expectedTargetPlayNs) / kNsPerMsD, 0.0, 0.5, "Hard-snapped beat alignment");

    std::cout << "PASS: testHardSnapAbove80msError\n";
}

void testPrimingFramesOffsetParity() {
    MetronomeTimingCore core;
    const int64_t baseEpochNs = 700000000000LL;
    const int64_t primingFrames = 384;  // 8 ms primed ahead of first callback
    const int64_t hwLatencyNs = 16000000LL;
    const int64_t firstRenderedFramePlayNs = baseEpochNs + hwLatencyNs;
    const int64_t startTimeNs = firstRenderedFramePlayNs + 500000000LL;

    TransportParams tp;
    tp.isPlaying = true;
    tp.localStartTimeNs = startTimeNs;
    tp.bpm = 120.0;
    tp.beatsPerBar = 4;
    tp.subdivision = 1;
    tp.volume = 0.85f;
    tp.stateVersion = 1;
    core.publishTransport(tp);

    std::vector<RecordedTrigger> recorded;
    std::array<TriggerEvent, MetronomeTimingCore::kMaxTriggersPerCallback> triggers{};

    for (int cb = 0; cb < 1500; ++cb) {  // 6 seconds
        const int64_t renderedFrame = static_cast<int64_t>(cb) * kFramesPerCallback;
        const int64_t streamFramesWritten = renderedFrame + primingFrames;
        const int64_t cbNowNs = baseEpochNs + static_cast<int64_t>(
            std::llround((static_cast<double>(renderedFrame) * kNsPerSecD) / kSampleRate)
        );
        const int64_t tsPos = streamFramesWritten + 32;
        const int64_t tsTimeNs = firstRenderedFramePlayNs + static_cast<int64_t>(
            std::llround((static_cast<double>(tsPos - primingFrames) * kNsPerSecD) / kSampleRate)
        );

        ClockObservation obs;
        obs.nowNs = cbNowNs;
        obs.sampleRate = kSampleRate;
        obs.numFrames = kFramesPerCallback;
        obs.streamFramesWritten = streamFramesWritten;
        obs.hasHardwareTimestamp = true;
        obs.tsFramePosition = tsPos;
        obs.tsTimeNs = tsTimeNs;
        obs.fallbackLatencyNs = hwLatencyNs;

        size_t triggerCount = 0;
        float volume = 0.0f;
        core.processCallback(obs, kDefaultAccentMask, triggers, triggerCount, volume);

        for (size_t t = 0; t < triggerCount; ++t) {
            recorded.push_back(RecordedTrigger{
                renderedFrame + triggers[t].frameOffset,
                triggers[t].stepIndex,
                triggers[t].beatIndex,
                triggers[t].isMainBeat,
                triggers[t].clickType
            });
        }
    }

    assertTrue(recorded.size() >= 10, "Should render >= 10 beats");
    const double beat0PlayNs =
        static_cast<double>(firstRenderedFramePlayNs) +
        (static_cast<double>(recorded[0].renderedSample) * kNsPerSecD) / static_cast<double>(kSampleRate);
    assertNear(
        (beat0PlayNs - static_cast<double>(startTimeNs)) / kNsPerMsD,
        0.0,
        0.5,
        "Primed stream beat 0 must align with startTimeNs"
    );

    for (size_t i = 1; i < recorded.size(); ++i) {
        const double intervalMs =
            (static_cast<double>(recorded[i].renderedSample - recorded[i - 1].renderedSample) * 1000.0) /
            static_cast<double>(kSampleRate);
        assertNear(intervalMs, 500.0, 0.5, "Primed stream beat intervals");
    }

    std::cout << "PASS: testPrimingFramesOffsetParity (beats=" << recorded.size() << ")\n";
}

}  // namespace

int main() {
    testNoisyOemHardwareTimestampJitter25ms();
    testHalResetAfterTenConsecutiveOutliers();
    testMonotonicFallbackBurstyCallbacks();
    testSlewRateLimitedOffsetChange20msMidPlayback();
    testPreRollOffsetSnapsImmediately();
    testHardSnapAbove80msError();
    testPrimingFramesOffsetParity();
    std::cout << "ALL C++ TIMING TESTS PASSED\n";
    return 0;
}
