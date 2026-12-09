// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <numbers>
#include <vector>
#include "audio_core/dsp_interface.h"
#include "audio_core/sink.h"
#include "audio_core/sink_details.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/dumping/backend.h"

namespace AudioCore {

namespace {
/// Amount of CSND frames to wait until they are outputted on their own
/// because DSP is not producing any output.
constexpr u32 CsndFramesBeforeDspIdle = 2;
/// Max amount of CSND pending samples.
constexpr std::size_t MaxCsndPendingSamples = samples_per_frame * 4;
} // namespace

DspInterface::DspInterface(Core::System& system_) : system(system_) {}

DspInterface::~DspInterface() = default;

void DspInterface::SetSink(AudioCore::SinkType sink_type, std::string_view audio_device) {
    std::scoped_lock lock{sink_mutex};

    // Dispose of the current sink first to avoid contention.
    sink.reset();
    system.frame_limiter.SetAudioClockCorrection(0.0);

    sink = AudioCore::GetSinkDetails(sink_type).create_sink(audio_device);
    sink->SetCallback(
        [this](s16* buffer, std::size_t num_frames) { OutputCallback(buffer, num_frames); });
    time_stretcher.SetOutputSampleRate(sink->GetNativeSampleRate());
    if (output_paused) {
        sink->SetPaused(true);
    }
}

Sink& DspInterface::GetSink() {
    ASSERT(sink);
    return *sink.get();
}

void DspInterface::EnableStretching(bool enable) {
    enable_time_stretching = enable;
}

void DspInterface::SetOutputPaused(bool paused) {
    std::scoped_lock lock{sink_mutex};
    if (output_paused == paused) {
        return;
    }
    output_paused = paused;
    if (sink) {
        sink->SetPaused(paused);
    }
    if (paused) {
        system.frame_limiter.SetAudioClockCorrection(0.0);
    }
}

void DspInterface::OutputFrame(StereoFrame16 frame) {
    std::scoped_lock lock{csnd_mutex};
    MixCsnd(frame);
    PushSamples(frame);
}

void DspInterface::OutputSample(std::array<s16, 2> sample) {
    std::scoped_lock lock{csnd_mutex};
    MixCsnd({&sample, 1});
    PushSamples({&sample, 1});
}

void DspInterface::OutputCsndFrame(const StereoFrame16& frame) {
    std::scoped_lock lock{csnd_mutex};

    if (dsp_samples_since_csnd_frame == 0) {
        csnd_frames_without_dsp++;
    } else {
        csnd_frames_without_dsp = 0;
    }
    dsp_samples_since_csnd_frame = 0;

    csnd_pending.insert(csnd_pending.end(), frame.begin(), frame.end());

    if (csnd_frames_without_dsp >= CsndFramesBeforeDspIdle) {
        // The DSP is not running, CSND is the only output.
        const std::vector<std::array<s16, 2>> samples(csnd_pending.begin(), csnd_pending.end());
        csnd_pending.clear();
        PushSamples(samples);
        return;
    }

    // The two clocks may drift a little, don't let CSND fall too far behind the DSP output.
    while (csnd_pending.size() > MaxCsndPendingSamples) {
        csnd_pending.pop_front();
    }
}

void DspInterface::MixCsnd(std::span<std::array<s16, 2>> samples) {
    // TODO(PabloMK7): Implement SIMD mixing here if possible.
    dsp_samples_since_csnd_frame += samples.size();
    for (auto& sample : samples) {
        if (csnd_pending.empty()) {
            break;
        }
        const auto& csnd = csnd_pending.front();
        for (std::size_t i = 0; i < 2; i++) {
            sample[i] = static_cast<s16>(std::clamp(sample[i] + csnd[i], -0x8000, 0x7FFF));
        }
        csnd_pending.pop_front();
    }
}

void DspInterface::PushSamples(std::span<const std::array<s16, 2>> samples) {
    if (!sink) {
        return;
    }

    if (sink->ImmediateSubmission()) {
        sink->PushSamples(samples.data(), samples.size());
    } else {
        fifo.Push(samples.data(), samples.size());
        fifo_pushed.store(true, std::memory_order_relaxed);
    }

    auto video_dumper = system.GetVideoDumper();
    if (video_dumper && video_dumper->IsDumping()) {
        for (const auto& sample : samples) {
            video_dumper->AddAudioSample(sample);
        }
    }
}

void DspInterface::DrainFifoBacklog(std::size_t num_frames, std::size_t missing_frames) {
    // The emulation thread produces a video frame of audio at a time, so the FIFO only needs enough
    // headroom to smooth those bursts. Audio that stays in the FIFO for a whole window without
    // being needed remains queued during a stall or at stream start. That extra data delays all
    // later audio by its length, for the entire session. A backlog more than 20 ms above the
    // headroom (the frame limiter catches up to 25 ms after a stall) is cut to 10 ms at once, and
    // the speed steering below drains the rest.
    constexpr std::size_t window_frames = native_sample_rate;
    constexpr s64 kept_frames = native_sample_rate / 100;

    // While the FIFO is dry, count how far below empty it would have gone.
    if (missing_frames == 0) {
        fifo_deficit = 0;
        fifo_flowing = true;
    } else if (fifo_flowing) {
        fifo_deficit += static_cast<s64>(missing_frames);
    }
    fifo_low_fill = std::min(fifo_low_fill, static_cast<s64>(fifo.Size()) - fifo_deficit);
    backlog_window_frames += num_frames;
    if (backlog_window_frames < window_frames) {
        return;
    }
    const bool pushed = fifo_pushed.exchange(false, std::memory_order_relaxed);
    // While the speed correction slows emulation down (or display sync's resampling reads faster),
    // the level falls on purpose. Shift the earlier low points by that much, so the fall counts
    // neither as a dip nor as the level to return to. A speed-up isn't certain (it needs host time
    // the emulation may not have), and a rising level never reads as a dip.
    const double slowdown =
        std::min(system.frame_limiter.GetAudioClockCorrection() - resample_trim.load(), 0.0);
    const s64 steered = std::llround(slowdown * static_cast<double>(backlog_window_frames));
    for (s64& low : previous_low_fills) {
        low += steered;
    }
    s64 lowest_fill = fifo_low_fill;
    if (pushed) {
        LearnFifoHeadroom(lowest_fill);
    }
    if (lowest_fill > fifo_headroom + 2 * kept_frames) {
        const s64 excess = lowest_fill - fifo_headroom - kept_frames;
        fifo.Pop(static_cast<std::size_t>(excess));
        // Dropping frames lowers the level for good: move the earlier low points down with it.
        lowest_fill -= excess;
        for (s64& low : previous_low_fills) {
            low -= excess;
        }
        LOG_DEBUG(Audio, "Dropped {} frames of audio backlog", excess);
    }
    if (pushed) {
        // Steer by the level the FIFO returns to between hiccups: the headroom covers those.
        FollowSinkClock(previous_low_count > 0 ? std::max(lowest_fill, previous_low_fills[0])
                                               : lowest_fill);
        previous_low_fills = {lowest_fill, previous_low_fills[0]};
        previous_low_count = std::min<std::size_t>(previous_low_count + 1, 2);
    } else {
        // Nothing came from the emulated DSP in this window (not started, or no sound at all):
        // there is no clock to follow, and the empty FIFO would read as emulation running behind.
        system.frame_limiter.SetAudioClockCorrection(0.0);
        previous_low_count = 0;
        fifo_flowing = false;
        fifo_deficit = 0;
    }
    fifo_low_fill = std::numeric_limits<s64>::max();
    backlog_window_frames = 0;
}

void DspInterface::LearnFifoHeadroom(s64 lowest_fill) {
    // A host hiccup (a slow frame, the emulation thread descheduled) delays the next burst of
    // audio, and the FIFO dips below the level it otherwise returns to. The headroom covers the
    // dips this host makes, the way WebRTC's NetEQ jitter buffer sizes itself: each sample is the
    // delay against the best of the last 2 s, and the target is the 95th percentile of a histogram
    // that forgets 1.7% per 0.5 s sample (about 30 s of memory), with a start weight of 2 (the
    // first samples count more until there is a history). Dips are capped at 25 ms, the lag the
    // frame limiter catches up on. 1 ms buckets round a dip up by less than a millisecond.
    constexpr s64 bucket_frames = native_sample_rate / 1000;
    constexpr double quantile = 0.95;
    constexpr double forget_factor = 0.983 * 0.983; // NetEQ's per 0.5 s, for 1 s windows
    if (previous_low_count < 2) {
        return;
    }
    const s64 reference = std::max(previous_low_fills[0], previous_low_fills[1]);
    const s64 dip = std::max<s64>(reference - lowest_fill, 0);
    const std::size_t bucket =
        std::min(static_cast<std::size_t>((dip + bucket_frames - 1) / bucket_frames),
                 dip_histogram.size() - 1);
    dip_count++;
    const double forget =
        std::clamp(1.0 - 2.0 / static_cast<double>(dip_count + 1), 0.0, forget_factor);
    for (double& share : dip_histogram) {
        share *= forget;
    }
    dip_histogram[bucket] += 1.0 - forget;
    std::size_t needed = 0;
    double share = dip_histogram[0];
    while (share < quantile && needed + 1 < dip_histogram.size()) {
        share += dip_histogram[++needed];
    }
    fifo_headroom = base_headroom + static_cast<s64>(needed) * bucket_frames;
}

void DspInterface::FollowSinkClock(s64 lowest_fill) {
    // The emulator is paced by the host's clock, the sink plays at the sound device's. They always
    // differ a little (tens of ppm), so on its own the FIFO slowly drains (short underruns, where
    // the last frame is held) or fills up (more latency until the backlog is dropped). On hardware
    // the CPU, the screens and the DSP share one clock, so here one of the host's clocks has to
    // lead. The sound device's can't be adjusted and its gaps are audible (media players time
    // video to audio for the same reason), and following it leaves the game's samples untouched.
    // So nudge the emulation speed until the lowest point of the FIFO in each window sits at the
    // headroom. This changes only how fast emulation runs in real time, never what it computes,
    // and the steady correction is the clocks' difference: about a typical crystal's tolerance.
    // Each 1 s window removes half of the remaining error: settled within a few seconds, without
    // overshooting on the window-to-window noise of the low points.
    constexpr double response_time = 2.0; // seconds
    // The limit RetroArch's and DuckStation's audio rate control use. Far above any clock
    // difference, so it is only reached while the level recovers from a stall or a backlog: the
    // game then runs up to 0.5% faster or slower for a few seconds, at unchanged pitch.
    constexpr double max_correction = 0.005;
    const double excess_seconds =
        static_cast<double>(lowest_fill - fifo_headroom) / native_sample_rate;
    const double correction =
        std::clamp(-excess_seconds / response_time, -max_correction, max_correction);
    if (system.frame_limiter.GetDisplaySyncSpeed() > 0.0) {
        // Display sync makes the display the clock emulation follows, so follow the sound device
        // by resampling instead (as video players do when they time video to the display).
        system.frame_limiter.SetAudioClockCorrection(0.0);
        resample_trim = -correction;
        return;
    }
    resample_trim = 0.0;
    system.frame_limiter.SetAudioClockCorrection(correction);
}

namespace {
// Windowed-sinc resampler for small rate changes (display sync: ratio within 0.6% of 1). The
// fractional read position cycles quickly (every ~350 frames at +0.29%), and near Nyquist a short
// filter's response depends on it, which dulls and modulates the top of the band (16 taps: up to
// -4 dB at 15 kHz). With 96 taps, sines up to 15 kHz come out at 16-bit accuracy (93 dB SNR
// against the ideal resampled sine; 64 taps: 56 dB at 15 kHz). That is all a host passes on when it
// resamples to 48 kHz at usual quality (PipeWire's default cuts above ~15.1 kHz), so the result
// sounds like the game's own output played 0.29% faster; 128 taps measured no better there. The
// filter reads 48 frames ahead: 1.5 ms of delay.
constexpr std::size_t ResampleTaps = 96;
constexpr std::size_t ResampleHistory = ResampleTaps / 2 - 1; ///< Frames kept before position 0
/// Table rows; positions in between are interpolated (more rows measured no better).
constexpr std::size_t ResamplePhases = 256;

/// Kaiser-windowed sinc, cutoff at the input's Nyquist frequency, one row per fractional position,
/// each row normalised to unity gain.
const auto& ResampleTable() {
    static const auto table = [] {
        std::array<std::array<float, ResampleTaps>, ResamplePhases + 1> rows{};
        // Kaiser's formula for a stopband as deep as 16-bit audio's range (96.3 dB).
        constexpr double beta = 0.1102 * (96.3 - 8.7);
        const auto bessel_i0 = [](double x) {
            double sum = 1.0;
            double term = 1.0;
            for (int k = 1; k < 32; k++) {
                term *= (x / (2.0 * k)) * (x / (2.0 * k));
                sum += term;
            }
            return sum;
        };
        constexpr double half = ResampleTaps / 2.0;
        for (std::size_t p = 0; p <= ResamplePhases; p++) {
            const double frac = static_cast<double>(p) / ResamplePhases;
            double sum = 0.0;
            std::array<double, ResampleTaps> w{};
            for (std::size_t k = 0; k < ResampleTaps; k++) {
                const double d =
                    static_cast<double>(k) - static_cast<double>(ResampleHistory) - frac;
                const double sinc =
                    d == 0.0 ? 1.0 : std::sin(std::numbers::pi * d) / (std::numbers::pi * d);
                const double r = d / half;
                const double window =
                    std::abs(r) >= 1.0 ? 0.0 : bessel_i0(beta * std::sqrt(1.0 - r * r));
                w[k] = sinc * window;
                sum += w[k];
            }
            for (std::size_t k = 0; k < ResampleTaps; k++) {
                rows[p][k] = static_cast<float>(w[k] / sum);
            }
        }
        return rows;
    }();
    return table;
}
} // namespace

std::size_t DspInterface::ResampleFromFifo(s16* out, std::size_t num_frames, double ratio) {
    // resample_buf holds ResampleHistory frames before the read position (0), then the frame at it
    // and later ones. Output frame i is at position resample_pos + i * ratio.
    if (num_frames == 0) {
        return 0;
    }
    const auto& table = ResampleTable();
    const double end = resample_pos + static_cast<double>(num_frames) * ratio;
    const std::size_t needed =
        static_cast<std::size_t>(resample_pos + static_cast<double>(num_frames - 1) * ratio) +
        ResampleTaps;
    const std::size_t have = resample_buf.size() / 2;
    if (have < needed) {
        resample_buf.resize(2 * needed);
        const std::size_t popped = fifo.Pop(resample_buf.data() + 2 * have, needed - have);
        if (popped < needed - have) {
            // Underrun: play what there is unchanged and start over after it.
            const std::size_t total = have + popped;
            const std::size_t played = std::min(total - ResampleHistory, num_frames);
            std::memcpy(out, resample_buf.data() + 2 * ResampleHistory, played * 2 * sizeof(s16));
            const std::size_t last = ResampleHistory + played - 1;
            const std::array<s16, 2> frame{resample_buf[2 * last], resample_buf[2 * last + 1]};
            resample_buf.clear();
            for (std::size_t k = 0; k <= ResampleHistory; k++) {
                resample_buf.insert(resample_buf.end(), frame.begin(), frame.end());
            }
            resample_pos = 0.0;
            return played;
        }
    }
    for (std::size_t i = 0; i < num_frames; i++) {
        const double x = resample_pos + static_cast<double>(i) * ratio;
        const auto j = static_cast<std::size_t>(x);
        const double phase = (x - static_cast<double>(j)) * ResamplePhases;
        const auto p = static_cast<std::size_t>(phase);
        const auto pf = static_cast<float>(phase - static_cast<double>(p));
        const s16* in = resample_buf.data() + 2 * j;
        float left = 0.0f;
        float right = 0.0f;
        for (std::size_t k = 0; k < ResampleTaps; k++) {
            const float w = table[p][k] + (table[p + 1][k] - table[p][k]) * pf;
            left += w * in[2 * k];
            right += w * in[2 * k + 1];
        }
        out[2 * i] = static_cast<s16>(std::clamp(std::lround(left), -0x8000l, 0x7FFFl));
        out[2 * i + 1] = static_cast<s16>(std::clamp(std::lround(right), -0x8000l, 0x7FFFl));
    }
    const auto consumed = static_cast<std::size_t>(end);
    resample_pos = end - static_cast<double>(consumed);
    resample_buf.erase(resample_buf.begin(), resample_buf.begin() + 2 * consumed);
    return num_frames;
}

void DspInterface::OutputCallback(s16* buffer, std::size_t num_frames) {
    // Determine if we should stretch based on the current emulation speed.
    // TODO: Only activate audio stretching when emulation speed goes below 95% threshold
    //       (see #2487) -OS
    if (performing_time_stretching && !enable_time_stretching) {
        // If we just stopped stretching, flush the stretcher before returning to normal output.
        flushing_time_stretcher = true;
    }
    performing_time_stretching = enable_time_stretching.load();

    std::size_t frames_written = 0;
    if (performing_time_stretching) {
        // The stretcher absorbs any clock difference.
        system.frame_limiter.SetAudioClockCorrection(0.0);
        const std::vector<s16> in{fifo.Pop()};
        const std::size_t num_in{in.size() / 2};
        frames_written = time_stretcher.Process(in.data(), num_in, buffer, num_frames);
    } else {
        if (flushing_time_stretcher) {
            time_stretcher.Flush();
            frames_written = time_stretcher.Process(nullptr, 0, buffer, num_frames);
            flushing_time_stretcher = false;

            // Make sure any frames that did not fit are cleared from the time stretcher,
            // so that they do not bleed into the next time the stretcher is enabled.
            time_stretcher.Clear();
        }
        const double sync_speed = system.frame_limiter.GetDisplaySyncSpeed();
        if (sync_speed > 0.0) {
            if (!resampling) {
                resampling = true;
                resample_pos = 0.0;
                resample_buf.clear();
                for (std::size_t k = 0; k <= ResampleHistory; k++) {
                    resample_buf.insert(resample_buf.end(), last_frame.begin(), last_frame.end());
                }
            }
            frames_written +=
                ResampleFromFifo(buffer + 2 * frames_written, num_frames - frames_written,
                                 sync_speed * (1.0 + resample_trim.load()));
        } else {
            resampling = false;
            frames_written += fifo.Pop(buffer, num_frames - frames_written);
        }
        DrainFifoBacklog(num_frames, num_frames - frames_written);
    }

    if (frames_written > 0) {
        std::memcpy(&last_frame[0], buffer + 2 * (frames_written - 1), 2 * sizeof(s16));
    }

    // Hold last emitted frame; this prevents popping.
    for (std::size_t i = frames_written; i < num_frames; i++) {
        std::memcpy(buffer + 2 * i, &last_frame[0], 2 * sizeof(s16));
    }

    // Implementation of the hardware volume slider
    // A cubic curve is used to approximate a linear change in human-perceived loudness
    const float linear_volume = std::clamp(Settings::Volume(), 0.0f, 1.0f);
    if (linear_volume != 1.0) {
        const float volume_scale_factor = linear_volume * linear_volume * linear_volume;
        for (std::size_t i = 0; i < num_frames; i++) {
            buffer[i * 2 + 0] = static_cast<s16>(buffer[i * 2 + 0] * volume_scale_factor);
            buffer[i * 2 + 1] = static_cast<s16>(buffer[i * 2 + 1] * volume_scale_factor);
        }
    }
}

} // namespace AudioCore
