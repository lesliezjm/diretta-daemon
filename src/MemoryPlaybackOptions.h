#pragma once

#include <optional>
#include <string>

struct MemoryPlaybackOptions {
    bool enabled = false;
    int loadingBufferMaxSize = 2048;
};

bool parseMemoryPlaybackOptions(const std::string& json, std::optional<MemoryPlaybackOptions>& options);
