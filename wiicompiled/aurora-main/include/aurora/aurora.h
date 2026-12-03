#ifndef AURORA_AURORA_H
#define AURORA_AURORA_H

#ifdef __cplusplus
#include <cstddef>
#include <cstdint>

extern "C" {
#else
#include "stdbool.h"
#include "stddef.h"
#include "stdint.h"
#endif

typedef enum {
  BACKEND_AUTO,
  BACKEND_D3D11,
  BACKEND_D3D12,
  BACKEND_METAL,
  BACKEND_VULKAN,
  BACKEND_OPENGL,
  BACKEND_OPENGLES,
  BACKEND_WEBGPU,
  BACKEND_NULL,
} AuroraBackend;

typedef enum {
  LOG_DEBUG,
  LOG_INFO,
  LOG_WARNING,
  LOG_ERROR,
  LOG_FATAL,
} AuroraLogLevel;

typedef enum {
  AURORA_DISPLAY_MODE_WINDOWED,
  AURORA_DISPLAY_MODE_BORDERLESS,
  AURORA_DISPLAY_MODE_EXCLUSIVE,
} AuroraDisplayMode;

typedef struct {
  int32_t x;
  int32_t y;
} AuroraWindowPos;

typedef struct {
  uint32_t width;
  uint32_t height;

  /**
   * Width of the main GX framebuffer.
   */
  uint32_t fb_width;

  /**
   * Height of the main GX framebuffer.
   */
  uint32_t fb_height;

  /**
   * The size of the framebuffer used to present to the operating system.
   * May differ from fb_width if Aurora is instructed to force an aspect ratio or resolution configuration.
   */
  uint32_t native_fb_width;

  /**
   * The size of the framebuffer used to present to the operating system.
   * May differ from fb_height if Aurora is instructed to force an aspect ratio or resolution configuration.
   */
  uint32_t native_fb_height;
  float scale;
} AuroraWindowSize;

typedef struct SDL_Window SDL_Window;
typedef struct AuroraEvent AuroraEvent;

typedef void (*AuroraLogCallback)(AuroraLogLevel level, const char* module, const char* message, unsigned int len);
typedef void (*AuroraImGuiInitCallback)(const AuroraWindowSize* size);

// GPU driver workarounds. AUTO picks them from the graphics adapter in use (see AuroraInfo.gpuName);
// ON and OFF force them, for a device the detection gets wrong.
typedef enum {
  AURORA_GPU_COMPAT_AUTO = 0,
  AURORA_GPU_COMPAT_ON = 1,
  AURORA_GPU_COMPAT_OFF = 2,
} AuroraGpuCompat;

typedef struct {
  const char* appName;
  const char* userPath;
  const char* cachePath;
  // Read-only application resources. Defaults to SDL_GetBasePath().
  const char* resourcesPath;
  AuroraBackend desiredBackend;
  uint32_t msaa;
  uint16_t maxTextureAnisotropy;
  // No vsync knob exists: the swapchain is always configured for a
  // non-blocking present mode (Immediate, else Mailbox). See best_present_mode.
  bool startFullscreen;
  bool allowJoystickBackgroundEvents;
  bool pauseOnFocusLost;
  bool allowTextureReplacements;
  bool allowTextureDumps;
  bool disableCopyFilter;
  // When false, Aurora centers the first window. When true, windowPosX/Y are restored verbatim,
  // including negative coordinates on monitors left of or above the primary display.
  bool hasWindowPosition;
  int32_t windowPosX;
  int32_t windowPosY;
  uint32_t windowWidth;
  uint32_t windowHeight;
  void* iconRGBA8;
  uint32_t iconWidth;
  uint32_t iconHeight;
  AuroraLogCallback logCallback;
  AuroraLogLevel logLevel;
  AuroraImGuiInitCallback imGuiInitCallback;

  /*
   * The size of the GameCube's main memory, or MEM1 on the Wii.
   * Note that it will not be allocated at the exact 0x80000000 address, as that cannot be guaranteed.
   * This can be set to 0 to disable allocating this region.
   */
  uint32_t mem1Size;

  /*
   * The size of the GameCube's ARAM, or MEM2 on the Wii.
   * This can be set to 0 to disable allocating this region.
   */
  uint32_t mem2Size;

  // Optional directory for the portable GX pipeline database. When null, the
  // database is stored in cachePath with Dawn's machine-specific cache.
  const char* pipelineCachePath;

  AuroraGpuCompat gpuCompat;
} AuroraConfig;

typedef enum {
  AURORA_INITIALIZATION_SUCCESS = 0,
  AURORA_INITIALIZATION_GRAPHICS_UNAVAILABLE = 1,
} AuroraInitializationStatus;

typedef struct {
  AuroraBackend backend;
  const char* userPath;
  const char* cachePath;
  SDL_Window* window;
  AuroraWindowSize windowSize;
  AuroraInitializationStatus initializationStatus;
  // On failure, owned by SDL on the calling thread. Copy before another SDL call.
  const char* initializationError;
  // The graphics adapter ("Adreno (TM) 840") and whether the GPU driver workarounds are on.
  const char* gpuName;
  bool gpuCompatActive;
  bool gpuIntegrated;  // an integrated GPU: shares the CPU's memory, so high render scales cost far more
  uint64_t gpuMemoryBytes;  // the GPU's memory (its largest device-local heap); 0 when unknown
} AuroraInfo;

AuroraInfo aurora_initialize(int argc, char* argv[], const AuroraConfig* config);
void aurora_shutdown();
const AuroraEvent* aurora_update();
bool aurora_begin_frame();
void aurora_end_frame();
// aurora_end_frame for a frame nobody sees (a frame rollback replays to catch up): sealed, rendered and submitted the
// same way, so its frame-latent EFB readbacks land on the same schedule, but no presentation image, present or capture.
void aurora_end_frame_unpresented();
typedef void (*AuroraFrameWorkerWaitCallback)();
// Called from the producer thread at bounded intervals while Aurora waits for
// the asynchronous frame worker. The callback must not enter Aurora.
void aurora_set_frame_worker_wait_callback(AuroraFrameWorkerWaitCallback callback);
void aurora_wait_for_frame_worker();
bool aurora_wait_for_frame_worker_for(uint32_t timeoutMicros);
// Absolute schedule for the next sealed frame, on steady_clock: baseNanos anchors the group and
// intervalNanos is the period, so slot k of N+1 fires at base + k*interval/(N+1). Zeros clear it.
void aurora_set_present_schedule(uint64_t baseNanos, uint64_t intervalNanos);
// Reports whether the frame about to be sealed met its display boundary. Interpolation sizes its
// slot group from this, backing off after misses. Only paced presents may report.
void aurora_report_producer_paced(bool paced);
void aurora_request_frame_capture(uint32_t frame, const char* outputPath);
// Diagnostics: with AURORA_DRAW_DUMP=<dir> set, the next whole frame's draws (decoded state per draw) go to <dir>/<name>.
void aurora_request_draw_dump(const char* name);
bool aurora_flush_efb_copies_to_ram();
bool aurora_flush_efb_copy_to_ram(void* dest);
// The frame on screen (the last display copy), scaled to width x height RGBA8. False when there is none yet.
bool aurora_read_display_copy(uint8_t* rgba, uint32_t width, uint32_t height);

// Hardware-FIFO GpuBackend hooks & full register snapshot load/save (for .dff replay/recording).
typedef void (*AuroraCopyTexCallback)(uint32_t physAddr, uint32_t sizeBytes);
typedef void (*AuroraCopyDispCallback)(uint32_t physAddr, bool clear);
void aurora_set_copy_tex_callback(AuroraCopyTexCallback cb);
void aurora_set_copy_disp_callback(AuroraCopyDispCallback cb);
void aurora_gx_copy_disp_clear_only_once();
void aurora_gx_set_discard_draws(bool discard);
uint16_t aurora_gx_read_pe_token();
void aurora_gx_read_bounding_box(uint16_t out[4]);
void aurora_gx_load_hardware_state(const uint32_t bpMem[256], const uint32_t cpMem[256],
                                   const uint32_t xfMem[4096], const uint32_t xfRegs[88],
                                   const uint8_t* texMem, uint32_t texMemSize);
void aurora_gx_save_hardware_state(uint32_t bpMem[256], uint32_t cpMem[256],
                                   uint32_t xfMem[4096], uint32_t xfRegs[88],
                                   uint8_t* texMem, uint32_t texMemSize);
// Button prompt textures for the controller in use: 0 xbox, 1 playstation, 2 nintendo, -1 the game's own.
void aurora_set_button_icon_style(int style);
// The icon set in use (-1 = the game's own), and whether a texture from button_icons/<style>/marker<id> was drawn
// in the last couple of frames.
int aurora_button_icon_style();
bool aurora_button_icon_marker(int id);

void aurora_set_log_level(AuroraLogLevel level);
void aurora_set_pause_on_focus_lost(bool value);
void aurora_set_background_input(bool value);
void aurora_set_display_mode(AuroraDisplayMode mode);
AuroraDisplayMode aurora_get_display_mode();

typedef enum {
  AURORA_METALFX_DISABLED,
  AURORA_METALFX_UNSUPPORTED,
  AURORA_METALFX_NOT_UPSCALING,
  AURORA_METALFX_ACTIVE,
  AURORA_METALFX_ERROR,
} AuroraMetalFXStatus;

// Changes are consumed at the next sealed frame boundary. MetalFX only applies
// when both source dimensions are smaller than the aspect-fitted output.
void aurora_set_metalfx_spatial(bool enabled);
bool aurora_get_metalfx_spatial();
bool aurora_is_metalfx_spatial_supported();
AuroraMetalFXStatus aurora_get_metalfx_status();

AuroraBackend aurora_get_backend();
const AuroraBackend* aurora_get_available_backends(size_t* count);

// A lost graphics device (a driver reset or a GPU fault) is replaced by a new one at the next frame, at most 3 times a
// run; on Windows the second loss on Vulkan moves to Direct3D 12, which Automatic then picks first on this PC.
// How many times a new device was made: a caller that shows it polls this.
uint32_t aurora_get_device_recoveries();
// The game is closing because the graphics device was lost for good (the 4th time, or no new one could be made).
bool aurora_closing_for_lost_device();

#ifdef __cplusplus
}
#endif

#endif
