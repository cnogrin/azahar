// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <cmath>
#include <cstddef>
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
    // While the speed correction slows emulation down, the level falls on purpose. Shift the
    // earlier low points by that much, so the fall counts neither as a dip nor as the level to
    // return to. A speed-up isn't certain (it needs host time the emulation may not have), and a
    // rising level never reads as a dip.
    const double slowdown = std::min(system.frame_limiter.GetAudioClockCorrection(), 0.0);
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
    system.frame_limiter.SetAudioClockCorrection(
        std::clamp(-excess_seconds / response_time, -max_correction, max_correction));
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
        frames_written += fifo.Pop(buffer, num_frames - frames_written);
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
