// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include "common/common_types.h"

namespace AudioCore {

class Sink;

enum class SinkType : u32 {
    Auto = 0,
    Null = 1,
    Cubeb = 2,
    OpenAL = 3,
    SDL2 = 4,
#ifdef HAVE_LIBRETRO
    LibRetro = 5,
#endif
    PipeWire = 6,
};

struct SinkDetails {
    using FactoryFn = std::unique_ptr<Sink> (*)(std::string_view);
    using ListDevicesFn = std::vector<std::string> (*)();
    using IsAvailableFn = bool (*)();

    /// Type of this sink.
    SinkType type;
    /// Name for this sink.
    std::string_view name;
    /// A method to call to construct an instance of this type of sink.
    FactoryFn create_sink;
    /// A method to call to list available devices.
    ListDevicesFn list_devices;
    /// A method to call to check whether the sink can be used here, or nullptr if it always can.
    /// Auto-select skips sinks that can't.
    IsAvailableFn is_available = nullptr;
};

/// Lists all available sink types.
std::vector<SinkDetails> ListSinks();

/// Gets the details of an sink type.
const SinkDetails& GetSinkDetails(SinkType input_type);

} // namespace AudioCore
