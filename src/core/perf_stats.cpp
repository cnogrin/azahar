// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iterator>
#include <mutex>
#include <numeric>
#include <sstream>
#include <thread>
#include <fmt/chrono.h>
#include <fmt/format.h>
#include "common/file_util.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "core/core_timing.h"
#include "core/perf_stats.h"
#include "video_core/gpu.h"

using namespace std::chrono_literals;
using DoubleSecs = std::chrono::duration<double, std::chrono::seconds::period>;
using std::chrono::duration_cast;
using std::chrono::microseconds;
using std::chrono::nanoseconds;

constexpr double FRAME_LENGTH = 1.0 / SCREEN_REFRESH_RATE;
// Purposefully ignore the first five frames, as there's a significant amount of overhead in
// booting that we shouldn't account for
constexpr std::size_t IgnoreFrames = 5;

namespace Core {

bool PerfStats::game_frames_updated = true;

PerfStats::PerfStats(u64 title_id) : title_id(title_id) {}

PerfStats::~PerfStats() {
    if (!Settings::values.record_frame_times || title_id == 0) {
        return;
    }

    const std::time_t t = std::time(nullptr);
    std::ostringstream stream;
    std::copy(perf_history.begin() + IgnoreFrames, perf_history.begin() + current_index,
              std::ostream_iterator<double>(stream, "\n"));
    const std::string& path = FileUtil::GetUserPath(FileUtil::UserPath::LogDir);
    // %F Date format expanded is "%Y-%m-%d"
    const std::string filename =
        fmt::format("{}/{:%F-%H-%M}_{:016X}.csv", path, *std::localtime(&t), title_id);
    FileUtil::IOFile file(filename, "w");
    file.WriteString(stream.str());
}

void PerfStats::BeginSVCProcessing() {
    start_svc_time = Clock::now();
}

void PerfStats::EndSVCProcessing() {
    accumulated_svc_time += (Clock::now() - start_svc_time);
}

void PerfStats::BeginIPCProcessing() {
    start_ipc_time = Clock::now();
}

void PerfStats::EndIPCProcessing() {
    accumulated_ipc_time += (Clock::now() - start_ipc_time);
}

void PerfStats::BeginGPUProcessing() {
    start_gpu_time = Clock::now();
}

void PerfStats::EndGPUProcessing() {
    accumulated_gpu_time += (Clock::now() - start_gpu_time);
}

void PerfStats::StartSwap() {
    start_swap_time = Clock::now();
}

void PerfStats::EndSwap() {
    accumulated_swap_time += (Clock::now() - start_swap_time);
}

void PerfStats::BeginSystemFrame() {
    std::scoped_lock lock{object_mutex};

    frame_begin = Clock::now();
}

void PerfStats::EndSystemFrame() {
    std::scoped_lock lock{object_mutex};

    auto frame_end = Clock::now();
    const auto frame_time = frame_end - frame_begin;
    if (current_index < perf_history.size()) {
        perf_history[current_index++] =
            std::chrono::duration<double, std::milli>(frame_time).count();
    }
    accumulated_frametime += frame_time;
    last_system_frame_time = frame_time;
    system_frames += 1;

    // TODO: Track previous frame times in a less stupid way. -OS
    previous_previous_frame_length = previous_frame_length;

    previous_frame_length = frame_end - previous_frame_end;
    previous_frame_end = frame_end;
}

void PerfStats::EndGameFrame() {
    std::scoped_lock lock{object_mutex};

    game_frames += 1;
    total_game_frames += 1;
    PerfStats::game_frames_updated = true;
}

double PerfStats::GetMeanFrametime() const {
    std::scoped_lock lock{object_mutex};

    if (current_index <= IgnoreFrames) {
        return 0;
    }

    const double sum = std::accumulate(perf_history.begin() + IgnoreFrames,
                                       perf_history.begin() + current_index, 0.0);
    return sum / static_cast<double>(current_index - IgnoreFrames);
}

PerfStats::Clock::duration PerfStats::GetLastSystemFrameTime() const {
    std::scoped_lock lock{object_mutex};
    return last_system_frame_time;
}

u64 PerfStats::GetGameFrameCount() const {
    std::scoped_lock lock{object_mutex};
    return total_game_frames;
}

PerfStats::Results PerfStats::GetAndResetStats(microseconds current_system_time_us) {
    std::scoped_lock lock{object_mutex};

    const auto now = Clock::now();
    // Walltime elapsed since stats were reset
    const auto interval = duration_cast<DoubleSecs>(now - reset_point).count();

    const auto system_us_per_second = (current_system_time_us - reset_point_system_us) / interval;

    last_stats.system_fps = static_cast<double>(system_frames) / interval;
    last_stats.game_fps = static_cast<double>(game_frames) / interval;
    last_stats.time_vblank_interval =
        system_frames ? (duration_cast<DoubleSecs>(accumulated_frametime).count() /
                         static_cast<double>(system_frames))
                      : 0;
    last_stats.time_hle_svc =
        system_frames
            ? (duration_cast<DoubleSecs>(accumulated_svc_time - accumulated_ipc_time).count() /
               static_cast<double>(system_frames))
            : 0;
    last_stats.time_hle_ipc =
        system_frames
            ? (duration_cast<DoubleSecs>(accumulated_ipc_time - accumulated_gpu_time).count() /
               static_cast<double>(system_frames))
            : 0;
    last_stats.time_gpu = system_frames ? (duration_cast<DoubleSecs>(accumulated_gpu_time).count() /
                                           static_cast<double>(system_frames))
                                        : 0;
    last_stats.time_swap = system_frames
                               ? (duration_cast<DoubleSecs>(accumulated_swap_time).count() /
                                  static_cast<double>(system_frames))
                               : 0;

    last_stats.time_remaining =
        system_frames ? (duration_cast<DoubleSecs>((accumulated_frametime - accumulated_svc_time) -
                                                   accumulated_swap_time)
                             .count() /
                         static_cast<double>(system_frames))
                      : 0;
    last_stats.emulation_speed = system_us_per_second.count() / 1'000'000.0;
    last_stats.artic_transmitted = static_cast<double>(artic_transmitted) / interval;
    last_stats.artic_events.raw = artic_events.raw | prev_artic_event.raw;

    // Reset counters
    reset_point = now;
    reset_point_system_us = current_system_time_us;
    accumulated_frametime = Clock::duration::zero();
    system_frames = 0;
    accumulated_svc_time = Clock::duration::zero();
    accumulated_ipc_time = Clock::duration::zero();
    accumulated_gpu_time = Clock::duration::zero();
    accumulated_swap_time = Clock::duration::zero();
    game_frames = 0;
    artic_transmitted = 0;
    prev_artic_event.raw &= artic_events.raw;

    return last_stats;
}

PerfStats::Results PerfStats::GetLastStats() {
    std::scoped_lock lock{object_mutex};

    return last_stats;
}

double PerfStats::GetLastFrameTimeScale() const {
    std::scoped_lock lock{object_mutex};

    return duration_cast<DoubleSecs>(previous_frame_length).count() / FRAME_LENGTH;
}

double PerfStats::GetStableFrameTimeScale() const {
    std::scoped_lock lock{object_mutex};

    const double stable_previous_frame_length =
        (duration_cast<DoubleSecs>(previous_frame_length).count() +
         duration_cast<DoubleSecs>(previous_previous_frame_length).count()) /
        2;
    return stable_previous_frame_length / FRAME_LENGTH;
}

void FrameLimiter::WaitForFrameAdvance() {
    waiting_for_frame_advance = true;
    if (pause_callback) {
        pause_callback(true);
    }
    if (wait_callback) {
        // Let the callback wait in short steps, checking for the frame advance in between
        constexpr auto check_interval = std::chrono::milliseconds(2);
        while (!frame_advance_event.IsSet()) {
            wait_callback(std::chrono::steady_clock::now() + check_interval);
        }
    }
    frame_advance_event.Wait();
    frame_advance_event.Reset();
    waiting_for_frame_advance = false;
    if (pause_callback) {
        pause_callback(false);
    }
}

bool FrameLimiter::IsWaitingForFrameAdvance() const {
    return waiting_for_frame_advance;
}

void FrameLimiter::SetWaitCallback(WaitCallback callback) {
    wait_callback = std::move(callback);
}

void FrameLimiter::SetPauseCallback(PauseCallback callback) {
    pause_callback = std::move(callback);
}

void FrameLimiter::WaitOnce() {
    if (frame_advancing_enabled) {
        // Frame advancing is enabled: wait on event instead of doing framelimiting
        WaitForFrameAdvance();
    }
}

void FrameLimiter::DoFrameLimiting(microseconds current_system_time_us) {
    if (frame_advancing_enabled) {
        // Frame advancing is enabled: wait on event instead of doing framelimiting
        WaitForFrameAdvance();
        return;
    }

    auto now = Clock::now();
    const double frame_limit = Settings::GetFrameLimit();

    if (Settings::values.use_display_sync.GetValue()) {
        if (frame_limit == 100 && DisplaySyncWait(current_system_time_us, now)) {
            return;
        }
        display_sync_speed.store(0.0, std::memory_order_relaxed);
    }

    if (frame_limit == 0) {
        return;
    }

    double sleep_scale = frame_limit / 100.0;
    if (frame_limit == 100) {
        sleep_scale *= 1.0 + audio_clock_correction.load(std::memory_order_relaxed);
    }

    // Max lag caused by slow frames. Shouldn't be more than the length of a frame at the current
    // speed percent or it will clamp too much and prevent this from properly limiting to that
    // percent. High values means it'll take longer after a slow frame to recover and start limiting
    const nanoseconds max_lag_time = duration_cast<nanoseconds>(
        std::chrono::duration<double, std::nano>(nanoseconds{25ms}.count() / sleep_scale));
    frame_limiting_delta_err += duration_cast<nanoseconds>(std::chrono::duration<double, std::nano>(
        nanoseconds{current_system_time_us - previous_system_time_us}.count() / sleep_scale));
    frame_limiting_delta_err -= duration_cast<nanoseconds>(now - previous_walltime);
    frame_limiting_delta_err = std::clamp(frame_limiting_delta_err, -max_lag_time, max_lag_time);

    if (frame_limiting_delta_err > nanoseconds::zero()) {
        if (wait_callback) {
            wait_callback(std::chrono::steady_clock::now() + frame_limiting_delta_err);
        } else {
            std::this_thread::sleep_for(frame_limiting_delta_err);
        }
        auto now_after_sleep = Clock::now();
        frame_limiting_delta_err -= duration_cast<nanoseconds>(now_after_sleep - now);
        now = now_after_sleep;
    }

    previous_system_time_us = current_system_time_us;
    previous_walltime = now;
    if (Settings::values.use_display_sync.GetValue()) {
        DisplaySyncRecordWake(duration_cast<nanoseconds>(now.time_since_epoch()).count(), 0);
    }
}

void FrameLimiter::ReportPresentTiming(s64 queued, s64 shown, s64 refresh) {
    std::scoped_lock lock{display_sync.mutex};
    // Taken once per frame by the emulation thread. Don't grow without bound while it is stopped
    // (256 = about 4 s of presents at 60 Hz).
    if (display_sync.pending.size() < 256) {
        display_sync.pending.push_back({queued, shown});
    }
    if (refresh > 0) {
        display_sync.pending_refresh = refresh;
    }
}

void FrameLimiter::DisplaySyncRecordWake(s64 wake, s64 target) {
    DisplaySync& ds = display_sync;
    ds.frames[ds.frame_pos++ % ds.frames.size()] = {wake, target};
    ds.target = target;
}

bool FrameLimiter::DisplaySyncWait(microseconds current_system_time_us, Clock::time_point now) {
    DisplaySync& ds = display_sync;
    const s64 now_ns = duration_cast<nanoseconds>(now.time_since_epoch()).count();

    // The margin: how long before its vblank a present has to be queued. The compositor's deadline
    // isn't known up front and it moves, so the margin is found by probing. Steps measured with
    // KWin at 60 and 240 Hz:
    // - Probing: 20 us closer per on-time frame (a third of a 60 Hz refresh in ~5 s).
    constexpr s64 probe_step = 20'000;
    // - After a miss, the margin stays 0.75 ms above the slack of the frame that missed. A miss
    //   itself moves KWin's deadline, and frames with up to ~1 ms more slack missed too, so a run
    //   of misses raises the margin 1 ms at a time.
    constexpr s64 miss_safety = 750'000;
    constexpr s64 miss_raise = 1'000'000;
    // - Then 1 us closer per on-time frame back down to that floor (1 ms in ~17 s at 60 fps), while
    //   the floor itself wears off by 50 ns per frame (the 0.75 ms in ~4 min), so a deadline that
    //   really dropped is found again.
    constexpr s64 creep_step = 1'000;
    constexpr s64 floor_decay = 50;
    // - Never below 0.5 ms. Only a bound for the probe: KWin needed 5-6 ms.
    constexpr s64 min_margin = 500'000;
    // - KWin raises its render time estimate at once and lets it fall back with a 6 s time
    //   constant (RenderJournal), see the re-probe below.
    constexpr s64 reprobe_delay = 6'000'000'000;

    // Learn from the presents that reached the screen (or were dropped) since the last frame.
    {
        std::scoped_lock lock{ds.mutex};
        ds.reports.clear();
        ds.reports.swap(ds.pending);
        if (ds.pending_refresh > 0) {
            ds.period = ds.pending_refresh;
        }
    }
    // The frame is the one whose emulation started last before the present was queued.
    const auto frame_of = [&ds](s64 queued) -> const DisplaySync::Frame* {
        const DisplaySync::Frame* frame = nullptr;
        for (const auto& f : ds.frames) {
            if (f.wake != 0 && f.wake <= queued && (!frame || f.wake > frame->wake)) {
                frame = &f;
            }
        }
        // A present is queued within a frame or two of its frame's start; one more than 100 ms
        // later belongs to none of the frames kept.
        return frame && queued - frame->wake <= 100'000'000 ? frame : nullptr;
    };
    const auto judge = [&](const DisplaySync::Frame& frame, s64 queued, s64 shown) {
        if (frame.target == 0) {
            if (shown != 0) {
                ds.warmup_reports++;
            }
            return;
        }
        // How long before the compositor's deadline it stops taking frames is not known (and it
        // moves): start early, lower the margin until a frame misses its vblank, then keep it a
        // bit above that frame's slack, and only let it creep back down very slowly.
        const s64 slack = frame.target - queued;
        // Shown at the targeted vblank (half a refresh of tolerance for timestamp noise).
        const bool on_time = shown != 0 && shown <= frame.target + ds.period / 2;
        if (on_time) {
            ds.hits++;
            // A run of misses that took more than one raise: the compositor's deadline jumped
            // (a window opening or moving, a slow composite), it wasn't this margin being a
            // little short. KWin raises its render time estimate at once and lets it fall back
            // with a 6 s time constant (RenderJournal), so after that long without a miss, forget
            // the floor that run set and probe down again. A miss itself makes KWin's deadline
            // jump, so a re-probe usually ends in such a run too: probe again only if this one
            // found the deadline lower by more than a raise.
            if (ds.streak_raises > 1 &&
                (!ds.streak_reprobing || ds.streak_edge < ds.reprobe_edge - miss_raise)) {
                ds.reprobe_at = now_ns + reprobe_delay;
                ds.reprobe_floor = ds.streak_floor;
                ds.reprobe_edge = ds.streak_edge;
            }
            ds.streak_misses = 0;
            ds.streak_raises = 0;
            if (ds.reprobe_at != 0 && now_ns >= ds.reprobe_at) {
                ds.margin_floor = ds.reprobe_floor;
                ds.probing = true;
                ds.reprobing = true;
                ds.reprobe_at = 0;
            }
            ds.margin_floor -= floor_decay;
            ds.margin =
                std::max(ds.margin - (ds.probing ? probe_step : creep_step), ds.margin_floor);
            if (ds.margin == ds.margin_floor) {
                ds.reprobing = false; // Back down to the old floor without a miss
            }
        } else if (slack <= 0) {
            // Queued after its vblank: emulation ran longer than planned. The queue delay (the
            // slowest recent frame) covers that, the margin is only for the compositor's deadline.
            ds.misses++;
        } else {
            ds.misses++;
            if (ds.streak_misses++ == 0) {
                ds.streak_floor = ds.margin_floor;
                ds.streak_edge = slack;
                ds.streak_reprobing = ds.reprobing;
                ds.reprobing = false;
            }
            ds.reprobe_at = 0;
            ds.probing = false;
            ds.margin_floor = std::max(ds.margin_floor, slack + miss_safety);
            // Frames started before the last raise were timed with the old margin.
            if (frame.wake > ds.last_raise) {
                ds.margin = std::max(ds.margin + miss_raise, ds.margin_floor);
                ds.last_raise = now_ns;
                ds.streak_raises++;
            }
        }
        ds.margin = std::max(ds.margin, min_margin);
    };
    for (const auto& report : ds.reports) {
        if (report.shown != 0) {
            ds.vblank = std::max(ds.vblank, report.shown);
            ds.last_shown = now_ns;
        }
        const DisplaySync::Frame* frame = frame_of(report.queued);
        // A present that was never shown was replaced by the next one, this one. It missed its
        // vblank only if this one is a later frame's and was shown. A later present of the same
        // frame (early frame presentation, or a second swap in the frame) tells itself whether the
        // frame made its vblank, and while nothing is shown (window hidden) there is no deadline.
        if (ds.replaced != 0) {
            const DisplaySync::Frame* replaced_frame = frame_of(ds.replaced);
            if (replaced_frame && replaced_frame != frame && report.shown != 0) {
                judge(*replaced_frame, ds.replaced, 0);
            }
            ds.replaced = 0;
        }
        if (!frame) {
            continue;
        }
        ds.queue_delays[ds.queue_delay_pos++ % ds.queue_delays.size()] =
            report.queued - frame->wake;
        if (report.shown == 0) {
            ds.replaced = report.queued;
            continue;
        }
        judge(*frame, report.queued, report.shown);
    }

    constexpr double content_ns = 1e9 * static_cast<double>(VideoCore::FRAME_TICKS) /
                                  static_cast<double>(BASE_CLOCK_RATE_ARM11);
    const s64 emulated_ns = (current_system_time_us - previous_system_time_us).count() * 1000;
    // Sync only while presents reach the screen (nothing shown for 250 ms: the window is hidden),
    // after a second of shown presents (the vblank grid and the queue delays need a history), and
    // for frames of the 3DS's normal length (within 1 ms; the first after frame advancing spans
    // several).
    bool can_sync = ds.period > 0 && ds.vblank != 0 && now_ns - ds.last_shown < 250'000'000 &&
                    ds.warmup_reports >= 60 &&
                    std::abs(static_cast<double>(emulated_ns) - content_ns) < 1e6;
    s64 frame_period = 0;
    double speed = 0.0;
    if (can_sync) {
        const s64 k = std::max<s64>(1, std::llround(content_ns / static_cast<double>(ds.period)));
        frame_period = k * ds.period;
        speed = content_ns / static_cast<double>(frame_period);
        // A whole number of refreshes per frame, if that is within 0.6% of the 3DS's rate:
        // 60/120/240 Hz need +0.29%, and displays a little off nominal still fit (mpv's display
        // sync allows 1%). The speed and audio pitch change by that much.
        can_sync = std::abs(speed - 1.0) < 0.006;
    }
    const s64 queue_delay = *std::max_element(ds.queue_delays.begin(), ds.queue_delays.end());
    if (can_sync && ds.target == 0 && ds.margin == 0) {
        // Start a third of a refresh early (5.6 ms at 60 Hz, about what KWin needed), then probe.
        ds.margin = ds.period / 3;
    }
    const s64 lead = queue_delay + ds.margin;
    // Emulating a frame plus the margin has to fit in a frame period, with 1 ms to spare.
    can_sync = can_sync && lead < frame_period - 1'000'000;
    if (!can_sync) {
        if (ds.target != 0) {
            LOG_INFO(Frontend, "Display sync off: hits {} misses {} restarts {}", ds.hits,
                     ds.misses, ds.restarts);
        }
        return false;
    }
    if (ds.target == 0) {
        LOG_INFO(Frontend,
                 "Display sync on: refresh {} ns, frame {} ns, speed {:.5f}, margin {} ns, "
                 "queue delay {} ns",
                 ds.period, frame_period, speed, ds.margin, queue_delay);
    }

    const auto first_vblank_after = [&](s64 t) {
        const double n = std::ceil(static_cast<double>(t - ds.vblank) / ds.period);
        return ds.vblank + static_cast<s64>(n) * ds.period;
    };
    s64 target;
    if (ds.target == 0) {
        target = first_vblank_after(now_ns + lead);
    } else {
        const double n =
            std::round(static_cast<double>(ds.target + frame_period - ds.vblank) / ds.period);
        target = ds.vblank + static_cast<s64>(n) * ds.period;
        if (target - lead < now_ns - ds.period / 4 ||
            target - lead > now_ns + frame_period + ds.period / 2) {
            // Emulation fell behind by more than a quarter refresh (more than the margin absorbs),
            // or the vblank grid moved by more than half a refresh: start over at the next vblank
            // that can still be made.
            target = first_vblank_after(now_ns + lead);
            ds.restarts++;
        }
    }

    const s64 wake = target - lead;
    if (wake > now_ns) {
        const auto deadline = now + nanoseconds{wake - now_ns};
        if (wait_callback) {
            wait_callback(deadline);
        } else {
            std::this_thread::sleep_until(deadline);
        }
        now = Clock::now();
    }

    display_sync_speed.store(speed, std::memory_order_relaxed);
    frame_limiting_delta_err = nanoseconds::zero();
    previous_system_time_us = current_system_time_us;
    previous_walltime = now;
    const s64 woke = duration_cast<nanoseconds>(now.time_since_epoch()).count();
    DisplaySyncRecordWake(woke, target);
    return true;
}
double FrameLimiter::GetDisplaySyncSpeed() const {
    return display_sync_speed.load(std::memory_order_relaxed);
}

void FrameLimiter::SetAudioClockCorrection(double correction) {
    audio_clock_correction.store(correction, std::memory_order_relaxed);
}

double FrameLimiter::GetAudioClockCorrection() const {
    return audio_clock_correction.load(std::memory_order_relaxed);
}

bool FrameLimiter::IsFrameAdvancing() const {
    return frame_advancing_enabled;
}

void FrameLimiter::SetFrameAdvancing(bool value) {
    const bool was_enabled = frame_advancing_enabled.exchange(value);
    if (was_enabled && !value) {
        // Set the event to let emulation continue
        frame_advance_event.Set();
    }
}

void FrameLimiter::AdvanceFrame() {
    frame_advance_event.Set();
}

} // namespace Core
