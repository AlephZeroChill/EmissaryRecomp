// Headless Dolphin .dff FIFO runner & microbenchmark built directly on Aurora's hardware FIFO path.
#include <aurora/aurora.h>
#include <aurora/dff_file.hpp>
#include <aurora/gfx.h>
#include <dolphin/gx/GXAurora.h>
#include <dolphin/gx/GXTexture.h>
#include <dolphin/gx/GXVert.h>

#include "gfx/common.hpp"
#include "gx/gx.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

extern "C" void aurora_gx_sync();
extern "C" void aurora_gx_order_point();
extern "C" void aurora_gx_keep_efb_once();

namespace {

// Minimal zero-dependency valid RGBA8 PNG writer (uncompressed zlib stored blocks).
uint32_t Crc32(const uint8_t* data, size_t len) {
  static uint32_t table[256];
  static bool init = false;
  if (!init) {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      table[i] = c;
    }
    init = true;
  }
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i) c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
  return c ^ 0xFFFFFFFFu;
}

void AppendBe32(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back(static_cast<uint8_t>(v >> 24));
  out.push_back(static_cast<uint8_t>(v >> 16));
  out.push_back(static_cast<uint8_t>(v >> 8));
  out.push_back(static_cast<uint8_t>(v));
}

void AppendChunk(std::vector<uint8_t>& png, const char type[4], const uint8_t* data, size_t len) {
  AppendBe32(png, static_cast<uint32_t>(len));
  const size_t start = png.size();
  png.insert(png.end(), type, type + 4);
  if (len > 0) png.insert(png.end(), data, data + len);
  AppendBe32(png, Crc32(png.data() + start, 4 + len));
}

bool WritePngRgba(const std::string& path, const uint8_t* rgba, uint32_t w, uint32_t h) {
  std::vector<uint8_t> raw;
  const size_t rowBytes = static_cast<size_t>(w) * 4u;
  raw.reserve(static_cast<size_t>(h) * (1u + rowBytes));
  for (uint32_t y = 0; y < h; ++y) {
    raw.push_back(0u);  // filter type 0 (None)
    const uint8_t* row = rgba + static_cast<size_t>(y) * rowBytes;
    raw.insert(raw.end(), row, row + rowBytes);
  }

  // Adler-32 over raw scanlines
  uint32_t s1 = 1u, s2 = 0u;
  for (uint8_t b : raw) {
    s1 = (s1 + b) % 65521u;
    s2 = (s2 + s1) % 65521u;
  }
  const uint32_t adler = (s2 << 16) | s1;

  // Zlib stream with stored (non-compressed) deflate blocks (max 65535 bytes per block)
  std::vector<uint8_t> z;
  z.reserve(raw.size() + (raw.size() / 65535u + 1u) * 5u + 6u);
  z.push_back(0x78u);
  z.push_back(0x01u);
  size_t off = 0;
  while (off < raw.size()) {
    const size_t blk = std::min<size_t>(65535u, raw.size() - off);
    const bool finalBlk = (off + blk == raw.size());
    z.push_back(finalBlk ? 0x01u : 0x00u);
    const uint16_t len16 = static_cast<uint16_t>(blk);
    const uint16_t nlen16 = static_cast<uint16_t>(~len16);
    z.push_back(static_cast<uint8_t>(len16 & 0xFFu));
    z.push_back(static_cast<uint8_t>(len16 >> 8));
    z.push_back(static_cast<uint8_t>(nlen16 & 0xFFu));
    z.push_back(static_cast<uint8_t>(nlen16 >> 8));
    z.insert(z.end(), raw.begin() + static_cast<ptrdiff_t>(off), raw.begin() + static_cast<ptrdiff_t>(off + blk));
    off += blk;
  }
  AppendBe32(z, adler);

  std::vector<uint8_t> png;
  static constexpr uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  png.insert(png.end(), kSig, kSig + 8);
  std::vector<uint8_t> ihdr;
  AppendBe32(ihdr, w);
  AppendBe32(ihdr, h);
  ihdr.push_back(8u);  // bit depth
  ihdr.push_back(6u);  // RGBA
  ihdr.push_back(0u);
  ihdr.push_back(0u);
  ihdr.push_back(0u);
  AppendChunk(png, "IHDR", ihdr.data(), ihdr.size());
  AppendChunk(png, "IDAT", z.data(), z.size());
  AppendChunk(png, "IEND", nullptr, 0);

  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  const bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
  std::fclose(f);
  return ok;
}

struct RamWriteTracker {
  std::vector<uint8_t> blocks1;  // 32-byte cache-line blocks for MEM1 (lifetime)
  std::vector<uint8_t> blocks2;  // 32-byte cache-line blocks for MEM2 (lifetime)
  std::vector<uint8_t> frameWritten1;   // byte-level written flag in current frame
  std::vector<uint8_t> frameWritten2;
  std::vector<uint8_t> frameDeferred1;  // byte-level deferred flag in current frame
  std::vector<uint8_t> frameDeferred2;
  std::vector<std::pair<bool, std::pair<uint32_t, uint32_t>>> frameTouchedRanges;

  RamWriteTracker(uint32_t m1, uint32_t m2)
      : blocks1((m1 + 31u) >> 5, 0),
        blocks2((m2 + 31u) >> 5, 0),
        frameWritten1(m1, 0),
        frameWritten2(m2, 0),
        frameDeferred1(m1, 0),
        frameDeferred2(m2, 0) {}

  void clearFrameMarks() {
    for (const auto& entry : frameTouchedRanges) {
      auto& fw = entry.first ? frameWritten2 : frameWritten1;
      auto& fd = entry.first ? frameDeferred2 : frameDeferred1;
      const uint32_t off = entry.second.first;
      const uint32_t len = entry.second.second;
      std::memset(fw.data() + off, 0, len);
      std::memset(fd.data() + off, 0, len);
    }
    frameTouchedRanges.clear();
  }

  // Dolphin's FifoRecorder records TextureMap/TMEM MemoryUpdates inside Draw/Flush, so mu.fifoPosition
  // is AFTER the draw (or batch of draws) that first read the memory. Dolphin's FifoPlayer enables
  // EarlyMemoryUpdates by default: any update whose byte range does not conflict with an earlier
  // different write in the same frame is applied at frame start before the frame's FIFO executes.
  bool tryApplyEarly(std::vector<uint8_t>& mem1, std::vector<uint8_t>& mem2,
                     const aurora::dff::MemoryUpdate& mu, bool& changed, bool& overwroteLifetime) {
    changed = false;
    overwroteLifetime = false;
    if (mu.data.empty()) return true;
    const bool isMem2 = (mu.address & 0x10000000u) != 0;
    auto& mem = isMem2 ? mem2 : mem1;
    auto& fw = isMem2 ? frameWritten2 : frameWritten1;
    auto& fd = isMem2 ? frameDeferred2 : frameDeferred1;
    const uint32_t off = mu.address & 0x0FFFFFFFu;
    if (off >= mem.size()) return true;
    const size_t n = std::min<size_t>(mu.data.size(), mem.size() - off);

    // Check if any byte in this range was already deferred or already written with different content this frame.
    bool conflict = false;
    for (size_t k = 0; k < n; ++k) {
      if (fd[off + k] || (fw[off + k] && mem[off + k] != mu.data[k])) {
        conflict = true;
        break;
      }
    }
    if (conflict) {
      std::memset(fd.data() + off, 1, n);
      frameTouchedRanges.push_back({isMem2, {off, static_cast<uint32_t>(n)}});
      return false;
    }

    changed = apply(mem1, mem2, mu, overwroteLifetime);
    std::memset(fw.data() + off, 1, n);
    frameTouchedRanges.push_back({isMem2, {off, static_cast<uint32_t>(n)}});
    return true;
  }

  bool apply(std::vector<uint8_t>& mem1, std::vector<uint8_t>& mem2,
             const aurora::dff::MemoryUpdate& mu, bool& overwroteExisting) {
    overwroteExisting = false;
    if (mu.data.empty()) return false;
    const bool isMem2 = (mu.address & 0x10000000u) != 0;
    auto& mem = isMem2 ? mem2 : mem1;
    auto& blocks = isMem2 ? blocks2 : blocks1;
    const uint32_t off = mu.address & 0x0FFFFFFFu;
    if (off >= mem.size()) return false;
    const size_t n = std::min<size_t>(mu.data.size(), mem.size() - off);
    const bool changed = std::memcmp(mem.data() + off, mu.data.data(), n) != 0;
    const uint32_t b0 = off >> 5;
    const uint32_t b1 = (off + static_cast<uint32_t>(n) - 1u) >> 5;
    for (uint32_t b = b0; b <= b1 && b < blocks.size(); ++b) {
      if (blocks[b]) overwroteExisting = true;
      blocks[b] = 1;
    }
    std::memcpy(mem.data() + off, mu.data.data(), n);
    return changed;
  }
};

void ReplayFrame(const aurora::dff::FrameInfo& frame, std::vector<uint8_t>& mem1, std::vector<uint8_t>& mem2,
                 RamWriteTracker& tracker) {
  const uint8_t* fifo = frame.fifoData.data();
  const uint32_t fifoLen = static_cast<uint32_t>(frame.fifoData.size());

  // Pre-apply non-conflicting memory updates at frame start (matching Dolphin FifoPlayer EarlyMemoryUpdates).
  tracker.clearFrameMarks();
  std::vector<uint8_t> appliedEarly(frame.memoryUpdates.size(), 0);
  bool earlyTouchedTex = false;
  bool earlyOverwroteVtx = false;
  for (size_t i = 0; i < frame.memoryUpdates.size(); ++i) {
    const auto& cur = frame.memoryUpdates[i];
    bool changed = false;
    bool overwrote = false;
    if (tracker.tryApplyEarly(mem1, mem2, cur, changed, overwrote)) {
      appliedEarly[i] = 1;
      if (changed) {
        if (cur.type == aurora::dff::MemoryUpdateType::TextureMap || cur.type == aurora::dff::MemoryUpdateType::TMEM) {
          earlyTouchedTex = true;
        } else if (cur.type == aurora::dff::MemoryUpdateType::VertexStream && overwrote) {
          earlyOverwroteVtx = true;
        }
      }
    }
  }
  if (earlyTouchedTex) GXInvalidateTexAll();
  if (earlyOverwroteVtx) GXInvalidateVtxCache();

  uint32_t pos = 0;
  size_t muIdx = 0;
  uint32_t frameVtxInvalidations = 0;
  while (muIdx < frame.memoryUpdates.size()) {
    if (appliedEarly[muIdx]) {
      ++muIdx;
      continue;
    }
    const auto& mu = frame.memoryUpdates[muIdx];
    const uint32_t target = std::min<uint32_t>(mu.fifoPosition, fifoLen);
    if (target > pos) {
      aurora_submit_guest_fifo(fifo + pos, target - pos);
      aurora_gx_sync();
      pos = target;
    }
    // Apply all deferred memory updates at this exact fifoPosition in one batch.
    bool touchedTex = false;
    bool overwroteVtx = false;
    while (muIdx < frame.memoryUpdates.size() && frame.memoryUpdates[muIdx].fifoPosition <= pos) {
      if (appliedEarly[muIdx]) {
        ++muIdx;
        continue;
      }
      const auto& cur = frame.memoryUpdates[muIdx];
      bool overwrote = false;
      if (tracker.apply(mem1, mem2, cur, overwrote)) {
        if (cur.type == aurora::dff::MemoryUpdateType::TextureMap || cur.type == aurora::dff::MemoryUpdateType::TMEM) {
          touchedTex = true;
        } else if (cur.type == aurora::dff::MemoryUpdateType::VertexStream && overwrote) {
          overwroteVtx = true;
        }
      }
      ++muIdx;
    }
    if (touchedTex) GXInvalidateTexAll();
    if (overwroteVtx && frameVtxInvalidations < 8u) {
      GXInvalidateVtxCache();
      ++frameVtxInvalidations;
    }
  }
  if (pos < fifoLen) {
    aurora_submit_guest_fifo(fifo + pos, fifoLen - pos);
  }
  aurora_gx_order_point();
  aurora_gx_sync();
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr,
                 "Usage: %s <input.dff> [--out-dir <dir>] [--width W] [--height H] [--bench-iters K] [--cache-dir <dir>]\n",
                 argv[0]);
    return 2;
  }
  const std::string dffPath = argv[1];
  std::string outDir;
  std::string cacheDir;
  uint32_t outW = 640u;
  uint32_t outH = 480u;
  bool customSize = false;
  uint32_t benchIters = 0u;

  for (int i = 2; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--out-dir" && i + 1 < argc) outDir = argv[++i];
    else if (arg == "--cache-dir" && i + 1 < argc) cacheDir = argv[++i];
    else if (arg == "--width" && i + 1 < argc) { outW = static_cast<uint32_t>(std::atoi(argv[++i])); customSize = true; }
    else if (arg == "--height" && i + 1 < argc) { outH = static_cast<uint32_t>(std::atoi(argv[++i])); customSize = true; }
    else if (arg == "--bench-iters" && i + 1 < argc) benchIters = static_cast<uint32_t>(std::atoi(argv[++i]));
  }
  if (cacheDir.empty()) {
    cacheDir = outDir.empty() ? "/tmp/aurora-dff-cache" : (outDir + "/.cache");
  }
  std::filesystem::create_directories(cacheDir);
  if (!outDir.empty()) {
    std::filesystem::create_directories(outDir);
  }

  aurora::dff::DffFile dff;
  std::string err;
  if (!dff.load(dffPath, &err)) {
    std::fprintf(stderr, "Failed to load %s: %s\n", dffPath.c_str(), err.c_str());
    return 1;
  }
  std::fprintf(stderr, "Loaded %s: v%u game=%s frames=%zu mem1=%uMiB mem2=%uMiB\n",
               dffPath.c_str(), dff.version, dff.gameId.c_str(), dff.frames.size(),
               dff.mem1Size >> 20, dff.mem2Size >> 20);

  // Use power-of-two friendly retail sizes (at least 24 MiB / 64 MiB on Wii; GameCube has no MEM2).
  const bool isWii = (dff.flags & aurora::dff::DffFile::kFlagIsWii) != 0;
  const uint32_t mem1Size = std::max<uint32_t>(dff.mem1Size, aurora::dff::kMem1RetailSize);
  const uint32_t mem2Size = isWii ? std::max<uint32_t>(dff.mem2Size, aurora::dff::kMem2RetailSize) : 0u;
  std::vector<uint8_t> mem1(mem1Size, 0);
  std::vector<uint8_t> mem2(mem2Size, 0);

  AuroraConfig config{};
  config.appName = "aurora_dff_runner";
  config.userPath = cacheDir.c_str();
  config.cachePath = cacheDir.c_str();
  config.resourcesPath = cacheDir.c_str();
  config.desiredBackend = BACKEND_VULKAN;
  config.windowWidth = outW;
  config.windowHeight = outH;
  config.msaa = 1;
  config.maxTextureAnisotropy = 1;
  config.logLevel = LOG_WARNING;
  config.logCallback = [](AuroraLogLevel level, const char* module, const char* msg, unsigned len) {
    if (level >= LOG_WARNING) {
      std::fprintf(stderr, "[aurora:%s] %.*s\n", module, static_cast<int>(len), msg);
    }
  };

  const AuroraInfo info = aurora_initialize(1, argv, &config);
  if (info.initializationStatus != AURORA_INITIALIZATION_SUCCESS) {
    std::fprintf(stderr, "aurora_initialize failed: %s\n",
                 info.initializationError ? info.initializationError : "unknown");
    return 3;
  }

  aurora_set_skip_unready_pipelines(false);
  aurora_set_guest_ram_banks(mem1.data(), mem1Size, mem2Size ? mem2.data() : nullptr, mem2Size);
  aurora::gx::g_gxState.viewportPolicy = AURORA_VIEWPORT_NATIVE;

  static bool s_frameHadDisplayCopy = false;
  aurora_set_copy_disp_callback([](uint32_t, bool) { s_frameHadDisplayCopy = true; });

  // Seed initial EFB clear color/depth from BP 0x4F..0x51 before Pass 0 begins (matching Dolphin FifoPlayer::ClearEfb).
  {
    const uint32_t ar = dff.bpMem[0x4F] & 0x00FFFFFFu;
    const uint32_t gb = dff.bpMem[0x50] & 0x00FFFFFFu;
    const uint32_t z = dff.bpMem[0x51] & 0x00FFFFFFu;
    aurora::gx::g_gxState.clearColor = {
        static_cast<float>(ar & 0xFFu) / 255.0f,
        static_cast<float>((gb >> 8) & 0xFFu) / 255.0f,
        static_cast<float>(gb & 0xFFu) / 255.0f,
        static_cast<float>((ar >> 8) & 0xFFu) / 255.0f,
    };
    aurora::gx::g_gxState.clearDepth = z;
  }

  if (!aurora_begin_frame()) {
    std::fprintf(stderr, "Initial aurora_begin_frame failed\n");
    aurora_shutdown();
    return 4;
  }

  // Replay once to render & dump PNGs (and warm pipelines for optional microbenchmark).
  aurora_gx_load_hardware_state(dff.bpMem.data(), dff.cpMem.data(), dff.xfMem.data(), dff.xfRegs.data(),
                                dff.texMem.data(), static_cast<uint32_t>(dff.texMem.size()));
  RamWriteTracker tracker(mem1Size, mem2Size);
  std::vector<uint8_t> rgba;
  for (size_t fi = 0; fi < dff.frames.size(); ++fi) {
    s_frameHadDisplayCopy = false;
    ReplayFrame(dff.frames[fi], mem1, mem2, tracker);
    aurora_end_frame_unpresented();
    // Real Flipper/Hollywood hardware never clears the EFB implicitly between frames; only
    // GXCopyDisp/GXCopyTex(clear=TRUE) clears it. Preserve EFB color+depth into the next frame.
    aurora_gx_keep_efb_once();
    // Begin the next frame so Aurora's async frame worker receives prepareAllowed and completes encoding.
    if (!aurora_begin_frame()) {
      std::fprintf(stderr, "aurora_begin_frame failed after frame %zu\n", fi);
      aurora_shutdown();
      return 4;
    }
    aurora_wait_for_frame_worker();

    if (!outDir.empty()) {
      if (!s_frameHadDisplayCopy) {
        std::fprintf(stderr, "Frame %zu: no display copy produced\n", fi + 1);
      } else {
        const uint32_t w = customSize ? outW : std::max<uint32_t>(aurora::gx::g_gxState.displayCopyWidth, 640u);
        const uint32_t h = customSize ? outH : std::max<uint32_t>(aurora::gx::g_gxState.displayCopyHeight, 480u);
        rgba.assign(static_cast<size_t>(w) * h * 4u, 0);
        if (aurora_read_display_copy(rgba.data(), w, h)) {
          const std::string outPath = outDir + "/frame_" + std::to_string(fi + 1) + ".png";
          if (!WritePngRgba(outPath, rgba.data(), w, h)) {
            std::fprintf(stderr, "Failed to write %s\n", outPath.c_str());
          } else {
            std::printf("Wrote %s (%ux%u)\n", outPath.c_str(), w, h);
          }
        } else {
          std::fprintf(stderr, "Frame %zu: display copy readback failed\n", fi + 1);
        }
      }
    }
  }

  if (benchIters > 0 && !dff.frames.empty()) {
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    uint64_t totalFrames = 0;
    for (uint32_t it = 0; it < benchIters; ++it) {
      aurora_gx_load_hardware_state(dff.bpMem.data(), dff.cpMem.data(), dff.xfMem.data(), dff.xfRegs.data(),
                                    dff.texMem.data(), static_cast<uint32_t>(dff.texMem.size()));
      for (const auto& frame : dff.frames) {
        ReplayFrame(frame, mem1, mem2, tracker);
        aurora_end_frame_unpresented();
        aurora_gx_keep_efb_once();
        if (!aurora_begin_frame()) break;
        ++totalFrames;
      }
    }
    aurora_wait_for_frame_worker();
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    std::printf("BENCH %llu frames in %.2f ms (%.3f ms/frame)\n",
                static_cast<unsigned long long>(totalFrames), ms, totalFrames ? ms / totalFrames : 0.0);
  }

  aurora_shutdown();
  return 0;
}
