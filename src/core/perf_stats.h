// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <limits>
#include <mutex>
#include <vector>
#include "common/bit_field.h"
#include "common/common_types.h"
#include "common/thread.h"

namespace Core {

/**
 * Class to manage and query performance/timing statistics. All public functions of this class are
 * thread-safe unless stated otherwise.
 */
class PerfStats {
public:
    explicit PerfStats(u64 title_id);
    ~PerfStats();

    using Clock = std::chrono::high_resolution_clock;

    enum class PerfArticEventBits {
        NONE = 0,
        ARTIC_SAVE_DATA = (1 << 0),
        ARTIC_EXT_DATA = (1 << 1),
        ARTIC_BOSS_EXT_DATA = (1 << 2),
        ARTIC_SHARED_EXT_DATA = (1 << 3),
        ARTIC_SYSTEM_SAVE_DATA = (1 << 4),
    };
    union PerfArticEvents {
        u32 raw{};
        BitField<0, 1, u32> artic_save_data;
        BitField<1, 1, u32> artic_ext_data;
        BitField<2, 1, u32> artic_boss_ext_data;
        BitField<3, 1, u32> artic_shared_ext_data;

        void Set(PerfArticEventBits event, bool set) {
            raw = (raw & ~static_cast<u32>(event)) | (set ? static_cast<u32>(event) : 0);
        }
        bool Get(PerfArticEventBits event) {
            return (raw & static_cast<u32>(event)) != 0;
        }
    };

    struct Results {
        /// System FPS (LCD VBlanks) in Hz
        double system_fps;
        /// Game FPS (GSP frame submissions) in Hz
        double game_fps;
        /// Walltime in seconds, between guest vblank events
        double time_vblank_interval;
        // Walltime in seconds of the vblank interval spent in SVC processing, excluding GPU and IPC
        double time_hle_svc;
        // Walltime in seconds of the vblank interval spent in IPC processing, excluding GPU
        double time_hle_ipc;
        // Walltime in seconds of the vblank interval spent in GPU command processing
        double time_gpu;
        // Walltime in seconds of the vblank interval spent in Renderer::SwapBuffers (includes
        // waiting for host GPU to finish)
        double time_swap;
        // Walltime in seconds of the vblank interval spent in other operations
        double time_remaining;
        /// Ratio of walltime / emulated time elapsed
        double emulation_speed;
        /// Artic base bytes per second
        double artic_transmitted = 0;
        /// Artic base events
        PerfArticEvents artic_events{};
    };

    void BeginSVCProcessing();
    void EndSVCProcessing();
    void BeginIPCProcessing();
    void EndIPCProcessing();
    void BeginGPUProcessing();
    void EndGPUProcessing();
    void StartSwap();
    void EndSwap();
    void BeginSystemFrame();
    void EndSystemFrame();
    void EndGameFrame();

    Results GetAndResetStats(std::chrono::microseconds current_system_time_us);

    Results GetLastStats();

    /**
     * Returns the arithmetic mean of all frametime values stored in the performance history.
     */
    double GetMeanFrametime() const;

    /// Gets the host time spent on the last system frame, without the frame limiter wait.
    Clock::duration GetLastSystemFrameTime() const;

    /// Gets the number of game frames since the emulation started.
    u64 GetGameFrameCount() const;

    /**
     * Gets the ratio between walltime and the emulated time of the previous system frame. This is
     * useful for scaling inputs or outputs moving between the two time domains.
     */
    double GetLastFrameTimeScale() const;

    /**
     * Has the same functionality as GetLastFrameTimeScale, but uses the mean frame time over the
     * last 2 frames rather than only the frame time of the previous frame.
     */
    double GetStableFrameTimeScale() const;

    void AddArticBaseTraffic(u32 bytes) {
        artic_transmitted += bytes;
    }

    void ReportPerfArticEvent(PerfArticEventBits event, bool set) {
        if (set) {
            artic_events.Set(event, set);
            prev_artic_event.Set(event, set);
        } else {
            artic_events.Set(event, set);
        }
    }
    /// Boolean representing whether game_frames has been updated since last time it was presented
    static bool game_frames_updated;

private:
    mutable std::mutex object_mutex;

    /// Title ID for the game that is running. 0 if there is no game running yet
    u64 title_id{0};
    /// Current index for writing to the perf_history array
    std::size_t current_index{0};
    /// Stores an hour of historical frametime data useful for processing and tracking performance
    /// regressions with code changes.
    std::array<double, 216000> perf_history{};

    /// Point when the cumulative counters were reset
    Clock::time_point reset_point = Clock::now();
    /// System time when the cumulative counters were reset
    std::chrono::microseconds reset_point_system_us{0};

    /// Cumulative duration (excluding v-sync/frame-limiting) of frames since last reset
    Clock::duration accumulated_frametime = Clock::duration::zero();
    /// Cumulative number of system frames (LCD VBlanks) presented since last reset
    u32 system_frames = 0;
    /// Cumulative number of game frames (GSP frame submissions) since last reset
    u32 game_frames = 0;
    /// Number of game frames since the emulation started, without resets.
    u64 total_game_frames = 0;
    /// Cumulative number of transmitted artic base traffic
    std::atomic<u32> artic_transmitted = 0;
    // System events that affect performance
    PerfArticEvents artic_events;

    PerfArticEvents prev_artic_event;

    /// Point when the previous system frame ended
    Clock::time_point previous_frame_end = reset_point;
    /// Point when the current system frame began
    Clock::time_point frame_begin = reset_point;
    /// Total visible duration (including frame-limiting, etc.) of the previous system frame
    Clock::duration previous_frame_length = Clock::duration::zero();
    /// Duration of the last system frame, from BeginSystemFrame to EndSystemFrame
    Clock::duration last_system_frame_time = Clock::duration::zero();
    /// Visible duration for the frame prior to previous_frame_length
    Clock::duration previous_previous_frame_length = Clock::duration::zero();

    Clock::time_point start_svc_time = reset_point;
    Clock::duration accumulated_svc_time = Clock::duration::zero();

    Clock::time_point start_ipc_time = reset_point;
    Clock::duration accumulated_ipc_time = Clock::duration::zero();

    Clock::time_point start_gpu_time = reset_point;
    Clock::duration accumulated_gpu_time = Clock::duration::zero();

    Clock::time_point start_swap_time = reset_point;
    Clock::duration accumulated_swap_time = Clock::duration::zero();

    /// Last recorded performance statistics.
    Results last_stats;
};

class FrameLimiter {
public:
    // Intervals need a steady clock: high_resolution_clock is the adjustable wall clock in
    // libstdc++ (Linux, MinGW builds), and a clock change would make the limiter stall or rush.
    using Clock = std::chrono::steady_clock;

    void DoFrameLimiting(std::chrono::microseconds current_system_time_us);

    /**
     * Makes emulation run slightly faster (positive) or slower (negative) than real time, as a
     * fraction (1e-4 = 0.01%). Only applies while the speed limit is 100%. The audio output uses
     * it to follow the sound device's clock, which always drifts a little from the host's. It
     * changes only the pacing against real time, not the emulation itself.
     * Safe to call from any thread.
     */
    void SetAudioClockCorrection(double correction);
    double GetAudioClockCorrection() const;

    /**
     * Display sync: the renderer reports when a present was queued and when it reached the screen
     * (0 if it never did), and the display's refresh period, in steady_clock nanoseconds. Safe to
     * call from any thread.
     */
    void ReportPresentTiming(s64 queued, s64 shown, s64 refresh);

    /// The emulation speed display sync runs at (e.g. 1.0029 for the 3DS's 59.83 fps on a 60 Hz
    /// display), or 0 when it isn't active. Safe to call from any thread.
    double GetDisplaySyncSpeed() const;

    bool IsFrameAdvancing() const;
    /**
     * Sets whether frame advancing is enabled or not.
     * Note: The frontend must cancel frame advancing before shutting down in order
     *       to resume the emu_thread.
     */
    void SetFrameAdvancing(bool value);
    void AdvanceFrame();
    void WaitOnce();
    /// Whether the emulation thread is stopped until the next frame advance.
    bool IsWaitingForFrameAdvance() const;

    using WaitCallback = std::function<void(std::chrono::steady_clock::time_point deadline)>;

    /**
     * Sets a function the emulation thread calls instead of sleeping when the frame limiter
     * blocks (frame limiting sleeps and frame advance waits). It must return at the deadline,
     * and may do work on the emulation thread while waiting.
     */
    void SetWaitCallback(WaitCallback callback);

    using PauseCallback = std::function<void(bool paused)>;

    /// Sets a function the emulation thread calls when it starts and stops waiting for frame
    /// advance.
    void SetPauseCallback(PauseCallback callback);

private:
    void WaitForFrameAdvance();

    /// Display sync: each frame starts so that its present is queued just before the compositor's
    /// deadline for a vblank, and emulation runs at the display's rate.
    struct DisplaySync {
        struct Report {
            s64 queued;
            s64 shown;
        };
        struct Frame {
            s64 wake = 0;   ///< When the frame's emulation started (steady_clock ns)
            s64 target = 0; ///< Vblank the frame was timed for, 0 if not synced
        };
        std::mutex mutex;
        std::vector<Report> pending; ///< Guarded by mutex
        s64 pending_refresh = 0;     ///< Guarded by mutex

        std::vector<Report> reports;
        std::array<Frame, 8> frames{}; ///< Recent frames: results come 2-3 frames after the wake
        std::size_t frame_pos = 0;
        /// Present queued - frame start, last 32 frames (~0.5 s). The slowest sets the lead.
        std::array<s64, 32> queue_delays{};
        std::size_t queue_delay_pos = 0;
        s64 period = 0;     ///< Display refresh period
        s64 vblank = 0;     ///< Latest known vblank
        s64 last_shown = 0; ///< When the last present that reached the screen was reported
        u32 warmup_reports = 0;
        s64 margin = 0;                ///< Queued at least this long before the vblank
        s64 margin_floor = 0;          ///< Largest margin that missed a vblank, plus safety
        bool probing = true;           ///< Lowering the margin quickly until the first miss
        s64 last_raise = 0;            ///< When the margin was last raised (later frames use it)
        u32 streak_misses = 0;         ///< Misses since the last on-time frame
        u32 streak_raises = 0;         ///< Margin raises since the last on-time frame
        s64 streak_floor = 0;          ///< Floor before the current run of misses
        s64 streak_edge = 0;           ///< Slack of the run's first miss
        bool streak_reprobing = false; ///< The run ended a re-probe
        s64 reprobe_at = 0;     ///< When to drop the floor a deadline jump set, 0 if not pending
        s64 reprobe_floor = 0;  ///< Floor to go back to then
        s64 reprobe_edge = 0;   ///< Slack of the first miss of the run that set the re-probe
        bool reprobing = false; ///< Lowering the margin after a re-probe, no miss yet
        s64 replaced = 0; ///< Queued time of a present that was replaced, judged with the next
        s64 target = 0;   ///< Vblank targeted by the frame being emulated, 0 if not synced
        u64 hits = 0;
        u64 misses = 0;
        u64 restarts = 0;
    };
    bool DisplaySyncWait(std::chrono::microseconds current_system_time_us, Clock::time_point now);
    void DisplaySyncRecordWake(s64 wake, s64 target);
    DisplaySync display_sync;
    std::atomic<double> display_sync_speed{0.0};

    WaitCallback wait_callback;
    PauseCallback pause_callback;

    /// Emulated system time (in microseconds) at the last limiter invocation
    std::chrono::microseconds previous_system_time_us{0};
    /// Walltime at the last limiter invocation
    Clock::time_point previous_walltime = Clock::now();

    /// Accumulated difference between walltime and emulated time. Kept in nanoseconds: rounding
    /// each frame's times to whole microseconds lost ~1 us per frame (emulation ran ~70 ppm slow).
    std::chrono::nanoseconds frame_limiting_delta_err{0};

    /// See SetAudioClockCorrection.
    std::atomic<double> audio_clock_correction{0.0};

    /// Whether to use frame advancing (i.e. frame by frame)
    std::atomic_bool frame_advancing_enabled;

    /// Event to advance the frame when frame advancing is enabled
    Common::Event frame_advance_event;

    std::atomic_bool waiting_for_frame_advance{false};
};

} // namespace Core
