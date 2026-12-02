#include "exclusive_mode.hpp"

#include <gtest/gtest.h>

#include <vector>

namespace {

SDL_DisplayMode Mode(int w, int h, float hz) {
  SDL_DisplayMode mode{};
  mode.w = w;
  mode.h = h;
  mode.pixel_density = 1.0f;
  mode.refresh_rate = hz;
  return mode;
}

float Pick(const std::vector<SDL_DisplayMode>& list, float desktopHz, float targetHz) {
  std::vector<const SDL_DisplayMode*> modes;
  for (const SDL_DisplayMode& mode : list) {
    modes.push_back(&mode);
  }
  const SDL_DisplayMode desktop = Mode(1920, 1080, desktopHz);
  return aurora::window::pick_exclusive_mode(modes.data(), static_cast<int>(modes.size()), desktop, targetHz)
      .refresh_rate;
}

} // namespace

// Bug report #429: no 120 Hz mode; the mode closest to 120 was faster than the desktop's and the screen went black.
TEST(ExclusiveMode, NeverFasterThanTheDesktop) {
  const std::vector<SDL_DisplayMode> modes = {Mode(1920, 1080, 60.010f), Mode(1920, 1080, 60.0f),
                                              Mode(1920, 1080, 59.94f), Mode(1920, 1080, 50.0f)};
  EXPECT_FLOAT_EQ(Pick(modes, 60.0f, 120.0f), 60.0f);
  EXPECT_FLOAT_EQ(Pick(modes, 60.0f, 180.0f), 60.0f);
  EXPECT_FLOAT_EQ(Pick(modes, 60.0f, 60.0f), 60.0f);
  const std::vector<SDL_DisplayMode> fast = {Mode(1920, 1080, 144.0f), Mode(1920, 1080, 120.0f),
                                             Mode(1920, 1080, 60.0f)};
  EXPECT_FLOAT_EQ(Pick(fast, 60.0f, 120.0f), 60.0f);
}

// Bug report #419: a 240 Hz G-Sync screen keeps 240 Hz for 60 and 120 frames.
TEST(ExclusiveMode, FastestWholeMultiple) {
  const std::vector<SDL_DisplayMode> modes = {Mode(1920, 1080, 239.76f), Mode(1920, 1080, 200.0f),
                                              Mode(1920, 1080, 144.0f), Mode(1920, 1080, 120.0f),
                                              Mode(1920, 1080, 60.0f)};
  EXPECT_FLOAT_EQ(Pick(modes, 239.76f, 120.0f), 239.76f);
  EXPECT_FLOAT_EQ(Pick(modes, 239.76f, 60.0f), 239.76f);
  EXPECT_FLOAT_EQ(Pick(modes, 239.76f, 180.0f), 200.0f);
}

TEST(ExclusiveMode, SlowerModesStillTaken) {
  const std::vector<SDL_DisplayMode> modes = {Mode(1920, 1080, 144.0f), Mode(1920, 1080, 120.0f),
                                              Mode(1920, 1080, 100.0f), Mode(1920, 1080, 60.0f)};
  EXPECT_FLOAT_EQ(Pick(modes, 144.0f, 60.0f), 120.0f);
  EXPECT_FLOAT_EQ(Pick(modes, 144.0f, 120.0f), 120.0f);
  EXPECT_FLOAT_EQ(Pick(modes, 144.0f, 180.0f), 144.0f);
}

TEST(ExclusiveMode, DesktopWhenNothingElse) {
  EXPECT_FLOAT_EQ(Pick({}, 75.0f, 60.0f), 75.0f);
  EXPECT_FLOAT_EQ(Pick({Mode(2560, 1440, 60.0f)}, 75.0f, 60.0f), 75.0f);
  const SDL_DisplayMode desktop = Mode(1920, 1080, 59.94f);
  EXPECT_FLOAT_EQ(aurora::window::pick_exclusive_mode(nullptr, 0, desktop, 60.0f).refresh_rate, 59.94f);
}
