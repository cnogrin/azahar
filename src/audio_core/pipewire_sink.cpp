// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <fmt/format.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include "audio_core/audio_types.h"
#include "audio_core/pipewire_sink.h"
#include "common/dynamic_library.h"
#include "common/logging/log.h"

namespace AudioCore {

namespace {

constexpr u32 frame_size = 2 * sizeof(s16);

// Buffer size asked of the PipeWire graph, in frames at 48 kHz: 256 = 5.3 ms. It's a request: the
// graph runs at the smallest size any of its streams asks for, within the limits the system
// configured, and PIPEWIRE_LATENCY overrides it. Other apps ask for this much too (cubeb's pulse
// stream already pulls the graph to 256), and if the graph keeps missing cycles the sink asks for
// twice as much, up to max_latency_frames.
constexpr u32 initial_latency_frames = 256;
constexpr u32 max_latency_frames = 2048;

// Missed graph cycles within missed_cycles_window that make the sink ask for a larger buffer.
constexpr int missed_cycles_limit = 3;
constexpr u64 missed_cycles_window_ns = 10'000'000'000;

// libpipewire is loaded at runtime, so builds don't depend on it and fall back to other sinks on
// systems without it.
struct PipeWireApi {
    Common::DynamicLibrary library{"pipewire-0.3", 0};

    decltype(&::pw_init) init;
    decltype(&::pw_main_loop_new) main_loop_new;
    decltype(&::pw_main_loop_get_loop) main_loop_get_loop;
    decltype(&::pw_main_loop_run) main_loop_run;
    decltype(&::pw_main_loop_quit) main_loop_quit;
    decltype(&::pw_main_loop_destroy) main_loop_destroy;
    decltype(&::pw_thread_loop_new) thread_loop_new;
    decltype(&::pw_thread_loop_get_loop) thread_loop_get_loop;
    decltype(&::pw_thread_loop_start) thread_loop_start;
    decltype(&::pw_thread_loop_stop) thread_loop_stop;
    decltype(&::pw_thread_loop_destroy) thread_loop_destroy;
    decltype(&::pw_thread_loop_lock) thread_loop_lock;
    decltype(&::pw_thread_loop_unlock) thread_loop_unlock;
    decltype(&::pw_context_new) context_new;
    decltype(&::pw_context_connect) context_connect;
    decltype(&::pw_context_destroy) context_destroy;
    decltype(&::pw_core_disconnect) core_disconnect;
    decltype(&::pw_proxy_destroy) proxy_destroy;
    decltype(&::pw_properties_new) properties_new;
    decltype(&::pw_properties_set) properties_set;
    decltype(&::pw_stream_new_simple) stream_new_simple;
    decltype(&::pw_stream_connect) stream_connect;
    decltype(&::pw_stream_destroy) stream_destroy;
    decltype(&::pw_stream_set_active) stream_set_active;
    decltype(&::pw_stream_dequeue_buffer) stream_dequeue_buffer;
    decltype(&::pw_stream_queue_buffer) stream_queue_buffer;
    decltype(&::pw_stream_state_as_string) stream_state_as_string;
    decltype(&::pw_stream_update_properties) stream_update_properties;

    bool Load() {
        if (!library.IsLoaded()) {
            LOG_INFO(Audio_Sink, "PipeWire library not available: {}", library.GetLoadError());
            return false;
        }
        bool ok = true;
        const auto get = [&](auto& function, const char* name) {
            function = library.GetSymbol<std::remove_reference_t<decltype(function)>>(name);
            if (!function) {
                LOG_ERROR(Audio_Sink, "PipeWire library has no {}", name);
                ok = false;
            }
        };
        get(init, "pw_init");
        get(main_loop_new, "pw_main_loop_new");
        get(main_loop_get_loop, "pw_main_loop_get_loop");
        get(main_loop_run, "pw_main_loop_run");
        get(main_loop_quit, "pw_main_loop_quit");
        get(main_loop_destroy, "pw_main_loop_destroy");
        get(thread_loop_new, "pw_thread_loop_new");
        get(thread_loop_get_loop, "pw_thread_loop_get_loop");
        get(thread_loop_start, "pw_thread_loop_start");
        get(thread_loop_stop, "pw_thread_loop_stop");
        get(thread_loop_destroy, "pw_thread_loop_destroy");
        get(thread_loop_lock, "pw_thread_loop_lock");
        get(thread_loop_unlock, "pw_thread_loop_unlock");
        get(context_new, "pw_context_new");
        get(context_connect, "pw_context_connect");
        get(context_destroy, "pw_context_destroy");
        get(core_disconnect, "pw_core_disconnect");
        get(proxy_destroy, "pw_proxy_destroy");
        get(properties_new, "pw_properties_new");
        get(properties_set, "pw_properties_set");
        get(stream_new_simple, "pw_stream_new_simple");
        get(stream_connect, "pw_stream_connect");
        get(stream_destroy, "pw_stream_destroy");
        get(stream_set_active, "pw_stream_set_active");
        get(stream_dequeue_buffer, "pw_stream_dequeue_buffer");
        get(stream_queue_buffer, "pw_stream_queue_buffer");
        get(stream_state_as_string, "pw_stream_state_as_string");
        get(stream_update_properties, "pw_stream_update_properties");
        if (!ok) {
            return false;
        }

        // pw_buffer::requested, which says how much audio each cycle needs, exists since 0.3.49.
        const auto get_version =
            library.GetSymbol<decltype(&::pw_get_library_version)>("pw_get_library_version");
        int major = 0, minor = 0, micro = 0;
        if (!get_version || std::sscanf(get_version(), "%d.%d.%d", &major, &minor, &micro) != 3 ||
            std::tuple{major, minor, micro} < std::tuple{0, 3, 49}) {
            LOG_INFO(Audio_Sink, "PipeWire library {} is too old, 0.3.49 or newer is needed",
                     get_version ? get_version() : "(unknown version)");
            return false;
        }

        init(nullptr, nullptr);
        return true;
    }
};

/// Returns the PipeWire functions, or nullptr if libpipewire couldn't be loaded.
const PipeWireApi* GetApi() {
    static PipeWireApi api;
    static const bool loaded = api.Load();
    return loaded ? &api : nullptr;
}

struct OutputDevice {
    std::string name;        ///< node.name, which target.object accepts
    std::string description; ///< node.description, shown to the user
};

/// Connects to the PipeWire server and lists its audio outputs. Returns false if no server answers.
bool ListOutputDevices(const PipeWireApi& pw, std::vector<OutputDevice>& devices) {
    struct State {
        const PipeWireApi* pw;
        pw_main_loop* loop;
        std::vector<OutputDevice>* devices;
        int pending;
    };

    static constexpr pw_registry_events registry_events = {
        .version = PW_VERSION_REGISTRY_EVENTS,
        .global =
            [](void* data, u32 id, u32 permissions, const char* type, u32 version,
               const spa_dict* props) {
                auto* state = static_cast<State*>(data);
                if (!props || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) {
                    return;
                }
                const char* media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
                const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
                if (!media_class || !name || std::strcmp(media_class, "Audio/Sink") != 0) {
                    return;
                }
                const char* description = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
                state->devices->push_back({name, description ? description : name});
            },
    };
    static constexpr pw_core_events core_events = {
        .version = PW_VERSION_CORE_EVENTS,
        .done =
            [](void* data, u32 id, int seq) {
                auto* state = static_cast<State*>(data);
                if (id == PW_ID_CORE && seq == state->pending) {
                    state->pw->main_loop_quit(state->loop);
                }
            },
        .error =
            [](void* data, u32 id, int seq, int res, const char* message) {
                auto* state = static_cast<State*>(data);
                if (id == PW_ID_CORE) {
                    state->pw->main_loop_quit(state->loop);
                }
            },
    };

    pw_main_loop* loop = pw.main_loop_new(nullptr);
    if (!loop) {
        return false;
    }
    pw_context* context = pw.context_new(pw.main_loop_get_loop(loop), nullptr, 0);
    pw_core* core = context ? pw.context_connect(context, nullptr, 0) : nullptr;
    const bool connected = core != nullptr;
    if (connected) {
        State state{&pw, loop, &devices, 0};
        spa_hook core_listener{};
        spa_hook registry_listener{};
        pw_registry* registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
        pw_registry_add_listener(registry, &registry_listener, &registry_events, &state);
        pw_core_add_listener(core, &core_listener, &core_events, &state);
        // The server answers the sync after it has sent every existing object.
        state.pending = pw_core_sync(core, PW_ID_CORE, 0);
        pw.main_loop_run(loop);
        spa_hook_remove(&registry_listener);
        spa_hook_remove(&core_listener);
        pw.proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
        pw.core_disconnect(core);
    }
    if (context) {
        pw.context_destroy(context);
    }
    pw.main_loop_destroy(loop);
    return connected;
}

} // Anonymous namespace

struct PipeWireSink::Impl {
    const PipeWireApi* pw = nullptr;
    pw_thread_loop* loop = nullptr;
    pw_stream* stream = nullptr;
    bool paused = false;

    // Graph timing, used on the realtime thread to notice missed cycles (xruns).
    spa_io_position* position = nullptr;
    u64 last_cycle_ns = 0;
    u64 last_cycle_length_ns = 0;
    u64 missed_window_start_ns = 0;
    int missed_cycles = 0;
    std::atomic<bool> raising_latency = false;
    bool adapt_latency = true;
    std::atomic<u32> latency_frames = initial_latency_frames;

    std::function<void(s16*, std::size_t)> cb;

    static void OnStateChanged(void* data, pw_stream_state old, pw_stream_state state,
                               const char* error);
    static void OnIoChanged(void* data, u32 id, void* area, u32 size);
    static void OnProcess(void* data);

    void CheckMissedCycles();
    void RaiseLatency();
};

PipeWireSink::PipeWireSink(std::string_view device_id) : impl(std::make_unique<Impl>()) {
    impl->pw = GetApi();
    if (!impl->pw) {
        LOG_CRITICAL(Audio_Sink, "PipeWire is not available");
        return;
    }
    const PipeWireApi& pw = *impl->pw;

    std::string target;
    if (device_id != auto_device_name && !device_id.empty()) {
        std::vector<OutputDevice> devices;
        ListOutputDevices(pw, devices);
        const auto it = std::find_if(devices.begin(), devices.end(), [&](const auto& device) {
            return device.description == device_id;
        });
        if (it != devices.end()) {
            target = it->name;
        } else {
            LOG_WARNING(Audio_Sink, "PipeWire output device '{}' not found, using the default",
                        device_id);
        }
    }

    // libpipewire applies PIPEWIRE_LATENCY over node.latency; leave that choice alone.
    impl->adapt_latency = std::getenv("PIPEWIRE_LATENCY") == nullptr;

    impl->loop = pw.thread_loop_new("AzaharAudio", nullptr);
    if (!impl->loop) {
        LOG_CRITICAL(Audio_Sink, "pw_thread_loop_new failed");
        return;
    }

    pw_properties* props = pw.properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback", PW_KEY_MEDIA_ROLE, "Game",
        PW_KEY_APP_NAME, "Azahar", PW_KEY_NODE_NAME, "Azahar", PW_KEY_NODE_LATENCY,
        fmt::format("{}/48000", initial_latency_frames).c_str(), nullptr);
    if (!target.empty()) {
        pw.properties_set(props, PW_KEY_TARGET_OBJECT, target.c_str());
    }

    static constexpr pw_stream_events stream_events = {
        .version = PW_VERSION_STREAM_EVENTS,
        .state_changed = &Impl::OnStateChanged,
        .io_changed = &Impl::OnIoChanged,
        .process = &Impl::OnProcess,
    };
    // Takes ownership of props.
    impl->stream = pw.stream_new_simple(pw.thread_loop_get_loop(impl->loop), "AzaharAudio", props,
                                        &stream_events, impl.get());
    if (!impl->stream) {
        LOG_CRITICAL(Audio_Sink, "pw_stream_new_simple failed");
        return;
    }

    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_S16;
    info.rate = native_sample_rate;
    info.channels = 2;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;

    std::array<u8, 1024> pod_buffer;
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, pod_buffer.data(), static_cast<u32>(pod_buffer.size()));
    const spa_pod* params[] = {
        spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info),
    };

    // The stream stays inactive until SetCallback, so the callback isn't replaced while it runs.
    // RT_PROCESS: the graph's realtime thread asks for each block when it needs it, with no extra
    // hop through the thread loop.
    const auto flags =
        static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                     PW_STREAM_FLAG_RT_PROCESS | PW_STREAM_FLAG_INACTIVE);
    if (pw.stream_connect(impl->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, params, 1) < 0) {
        LOG_CRITICAL(Audio_Sink, "pw_stream_connect failed");
        pw.stream_destroy(impl->stream);
        impl->stream = nullptr;
        return;
    }

    if (pw.thread_loop_start(impl->loop) < 0) {
        LOG_CRITICAL(Audio_Sink, "pw_thread_loop_start failed");
        pw.stream_destroy(impl->stream);
        impl->stream = nullptr;
        return;
    }
}

PipeWireSink::~PipeWireSink() {
    if (!impl->pw) {
        return;
    }
    const PipeWireApi& pw = *impl->pw;
    if (impl->loop) {
        pw.thread_loop_stop(impl->loop);
    }
    if (impl->stream) {
        pw.stream_destroy(impl->stream);
    }
    if (impl->loop) {
        pw.thread_loop_destroy(impl->loop);
    }
}

unsigned int PipeWireSink::GetNativeSampleRate() const {
    return native_sample_rate;
}

void PipeWireSink::SetCallback(std::function<void(s16*, std::size_t)> cb) {
    if (!impl->stream) {
        impl->cb = std::move(cb);
        return;
    }
    const PipeWireApi& pw = *impl->pw;
    // The stream is connected inactive and only activated here, so the realtime thread isn't
    // running the callback while it's assigned.
    pw.thread_loop_lock(impl->loop);
    pw.stream_set_active(impl->stream, false);
    impl->cb = std::move(cb);
    pw.stream_set_active(impl->stream, !impl->paused);
    pw.thread_loop_unlock(impl->loop);
}

void PipeWireSink::SetPaused(bool paused) {
    if (!impl->stream) {
        return;
    }
    const PipeWireApi& pw = *impl->pw;
    pw.thread_loop_lock(impl->loop);
    impl->paused = paused;
    if (impl->cb) {
        pw.stream_set_active(impl->stream, !paused);
    }
    pw.thread_loop_unlock(impl->loop);
}

void PipeWireSink::Impl::OnStateChanged(void* data, pw_stream_state old, pw_stream_state state,
                                        const char* error) {
    auto* impl = static_cast<Impl*>(data);
    if (state == PW_STREAM_STATE_ERROR) {
        LOG_CRITICAL(Audio_Sink, "PipeWire stream error: {}", error ? error : "unknown");
    } else {
        LOG_INFO(Audio_Sink, "PipeWire stream {}", impl->pw->stream_state_as_string(state));
    }
}

void PipeWireSink::Impl::OnIoChanged(void* data, u32 id, void* area, u32 size) {
    auto* impl = static_cast<Impl*>(data);
    if (id == SPA_IO_Position) {
        impl->position = static_cast<spa_io_position*>(area);
    }
}

void PipeWireSink::Impl::CheckMissedCycles() {
    if (!position || !adapt_latency || latency_frames >= max_latency_frames) {
        return;
    }
    const spa_io_clock& clock = position->clock;
    const u64 now = clock.nsec;
    const u64 length = clock.rate.denom == 0
                           ? 0
                           : clock.duration * 1'000'000'000ULL * clock.rate.num / clock.rate.denom;
    if (last_cycle_ns != 0 && now > last_cycle_ns && last_cycle_length_ns != 0) {
        const u64 gap = now - last_cycle_ns;
        // A gap of 1.5 to 20 cycles means the graph missed a cycle. Longer gaps are pauses.
        if (gap > last_cycle_length_ns * 3 / 2 && gap < last_cycle_length_ns * 20) {
            if (missed_cycles == 0 || now - missed_window_start_ns > missed_cycles_window_ns) {
                missed_window_start_ns = now;
                missed_cycles = 0;
            }
            if (++missed_cycles >= missed_cycles_limit && !raising_latency.exchange(true)) {
                missed_cycles = 0;
                // Properties can't be changed from the realtime thread.
                pw_loop_invoke(
                    pw->thread_loop_get_loop(loop),
                    [](spa_loop*, bool, u32, const void*, size_t, void* user_data) {
                        static_cast<Impl*>(user_data)->RaiseLatency();
                        return 0;
                    },
                    0, nullptr, 0, false, this);
            }
        }
    }
    last_cycle_ns = now;
    last_cycle_length_ns = length;
}

void PipeWireSink::Impl::RaiseLatency() {
    latency_frames = std::min(latency_frames.load() * 2, max_latency_frames);
    const std::string latency = fmt::format("{}/48000", latency_frames.load());
    LOG_WARNING(Audio_Sink, "PipeWire graph is missing cycles, asking for {} frames instead",
                latency);
    const spa_dict_item item{PW_KEY_NODE_LATENCY, latency.c_str()};
    const spa_dict dict{0, 1, &item};
    pw->stream_update_properties(stream, &dict);
    raising_latency = false;
}

void PipeWireSink::Impl::OnProcess(void* data) {
    auto* impl = static_cast<Impl*>(data);
    impl->CheckMissedCycles();
    pw_buffer* buffer = impl->pw->stream_dequeue_buffer(impl->stream);
    if (!buffer) {
        return;
    }
    spa_data& out = buffer->buffer->datas[0];
    if (out.data) {
        // Fill exactly what this graph cycle needs, so no audio waits in the stream.
        std::size_t num_frames = out.maxsize / frame_size;
        if (buffer->requested != 0) {
            num_frames = std::min<std::size_t>(num_frames, buffer->requested);
        }
        auto* samples = static_cast<s16*>(out.data);
        if (impl->cb) {
            impl->cb(samples, num_frames);
        } else {
            std::memset(samples, 0, num_frames * frame_size);
        }
        out.chunk->offset = 0;
        out.chunk->stride = frame_size;
        out.chunk->size = static_cast<u32>(num_frames * frame_size);
    }
    impl->pw->stream_queue_buffer(impl->stream, buffer);
}

bool IsPipeWireAvailable() {
    const PipeWireApi* pw = GetApi();
    std::vector<OutputDevice> devices;
    return pw && ListOutputDevices(*pw, devices);
}

std::vector<std::string> ListPipeWireSinkDevices() {
    const PipeWireApi* pw = GetApi();
    std::vector<OutputDevice> devices;
    if (pw) {
        ListOutputDevices(*pw, devices);
    }
    std::vector<std::string> names;
    for (const auto& device : devices) {
        names.push_back(device.description);
    }
    return names;
}

} // namespace AudioCore
