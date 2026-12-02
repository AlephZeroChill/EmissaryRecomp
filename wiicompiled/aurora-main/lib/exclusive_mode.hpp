#pragma once

#include <SDL3/SDL_video.h>

#include <cmath>

namespace aurora::window {

// The mode Display EXCLUSIVE switches the screen to for targetHz frames a second, of `modes` (the display's
// fullscreen modes). Only modes at the desktop's size and no faster than the desktop's own refresh are candidates:
// the desktop's mode is the one the screen is known to show, and the system lists faster ones it may not (bug report
// #429, Linux Mint, GTX 1060, Frame rate 120 FPS on a 1920x1080 screen with no 120 Hz mode: Exclusive took the mode
// closest to 120, 60.010 Hz, the screen went black and stayed black until the game was closed).
//
// Of those, the fastest that is a whole multiple of the target (240 Hz for 120 or 60 on a 240 Hz screen), so each
// frame stays an equal number of refreshes on a fixed-rate screen. Switching to exactly the target put a G-Sync /
// FreeSync screen at its fastest refresh with the frames: there the screen goes in and out of following them and
// flickers (bug report #419, 240 Hz G-Sync screen set to 120 Hz for 120 fps). With no multiple, the one closest to
// the target (120 Hz for 120 on a 144 Hz screen), and the desktop's own mode when nothing else is nearer or the
// display lists no modes. The desktop's mode wins a tie: a mode as fast as it is the desktop's timing at best.
inline SDL_DisplayMode pick_exclusive_mode(const SDL_DisplayMode* const* modes, int count,
                                           const SDL_DisplayMode& desktop, float targetHz) {
  const auto isMultiple = [targetHz](float refresh) {
    // 239.76 Hz counts as 2 x 120, 59.94 Hz as 1 x 60.
    const float times = std::round(refresh / targetHz);
    return times >= 1.0f && std::fabs(refresh / targetHz - times) <= 0.01f * times;
  };
  const SDL_DisplayMode* multiple = isMultiple(desktop.refresh_rate) ? &desktop : nullptr;
  const SDL_DisplayMode* closest = &desktop;
  for (int i = 0; i < count && modes != nullptr; ++i) {
    const SDL_DisplayMode* mode = modes[i];
    if (mode == nullptr || mode->w != desktop.w || mode->h != desktop.h ||
        mode->pixel_density != desktop.pixel_density || mode->refresh_rate > desktop.refresh_rate) {
      continue;
    }
    if (isMultiple(mode->refresh_rate) && (multiple == nullptr || mode->refresh_rate > multiple->refresh_rate)) {
      multiple = mode;
    }
    if (std::fabs(mode->refresh_rate - targetHz) < std::fabs(closest->refresh_rate - targetHz)) {
      closest = mode;
    }
  }
  return multiple != nullptr ? *multiple : *closest;
}

} // namespace aurora::window
