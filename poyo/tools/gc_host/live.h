// SPDX-License-Identifier: GPL-2.0-or-later
//
// gc_host's live front end: a window drawn by Aurora from the GX FIFO, sound through SDL, controllers and the
// keyboard through Aurora's PAD.
#pragma once

#include "machine.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace gc {

struct LiveOptions {
    bool vsync = false;
    bool fullscreen = false;
    double scale = 1.5;  // the window, in multiples of 640x480
    std::vector<std::pair<uint64_t, std::string>> shots;  // (frame, .bmp): the presented picture, saved
    std::string wav;  // what is played, also written here
};

// Null (with the reason printed) when no window or graphics device can be had.
std::unique_ptr<Frontend> MakeLiveFrontend(const LiveOptions& options, uint8_t* mem1, const char* title);

}  // namespace gc
