// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include "audio_core/sink.h"

namespace AudioCore {

/// Plays audio through a native PipeWire stream.
class PipeWireSink final : public Sink {
public:
    explicit PipeWireSink(std::string_view device_id);
    ~PipeWireSink() override;

    unsigned int GetNativeSampleRate() const override;

    void SetCallback(std::function<void(s16*, std::size_t)> cb) override;

    void SetPaused(bool paused) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

/// Returns true if libpipewire can be loaded and a PipeWire server answers.
bool IsPipeWireAvailable();

std::vector<std::string> ListPipeWireSinkDevices();

} // namespace AudioCore
