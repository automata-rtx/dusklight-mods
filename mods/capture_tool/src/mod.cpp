// Capture Tool (development only, never released).
//
// Freezes the game while it keeps drawing, saves the scene colour, depth and normals at a chosen
// resolution, then re-renders the same frame at a much larger size and averages it down to a
// ground-truth image. The files are for measuring antialiasing (tools/smaa_harness).
//
// What it captures is exactly what SMAA reads: the scene snapshot at GFX_STAGE_SCENE_AFTER_OPAQUE,
// before translucents, bloom and the HUD, at the game's internal resolution, with no downscaling.
//
// The sequence (one state per step, driven from the scene stage hook so every step sees the frame
// it is waiting for):
//   countdown -> freeze (aurora_set_timescale 0) -> [probe the size-to-scale relation] -> set the
//   base resolution -> arm (colour + depth + normals) -> copy -> map and save -> [choose the largest
//   whole multiplier that fits, set it, copy colour, map, average, save] -> return to the base size
//   -> second colour capture (freeze check) -> restore the resolution and the time scale.
// Every step has a timeout. Any failure, and mod_shutdown, restore the resolution and the time scale.
//
// Threads: the stage hook, mod_update and the UI run on the game thread and do all the game calls
// and WebGPU resource creation. on_capture_compute runs on the render worker and only records
// copies. Buffer-map callbacks may run on any thread and only copy bytes. PNG encoding and file
// writing run on one background thread of our own; it never touches game state, and its log lines
// are queued for mod_update to print.
//
// Why aurora_set_timescale(0) freezes the game but keeps drawing: with a time scale other than 1
// the game runs "separate presentation", and a stopped scale gives it zero simulation ticks while
// presentation still happens every frame (src/dusk/game_clock.cpp).

// Standard headers first, before global.h: the game's headers redefine nullptr, which breaks MSVC's
// <stop_token> (pulled in by <thread>) if it is included afterwards.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "global.h"

#include "mods/service.hpp"
#include "mods/svc/config.h"
#include "mods/svc/gfx.h"
#include "mods/svc/host.h"
#include "mods/svc/log.h"
#include "mods/svc/ui.h"

#include "gfx_normal_compat.h"
#include "capture_logic.hpp"
#include "png_writer.hpp"

#include <aurora/aurora.h>
#include <dolphin/vi.h>

#include <webgpu/webgpu.h>

// If anything above pulled in <windows.h> without NOMINMAX, its min/max macros would break std::min
// and std::max calls.
#ifdef min
#undef min
#endif
#ifdef max
#undef max
#endif

DEFINE_MOD();
IMPORT_SERVICE(LogService, svc_log);
IMPORT_SERVICE(ConfigService, svc_config);
IMPORT_SERVICE(UiService, svc_ui);
IMPORT_SERVICE(GfxService, svc_gfx);
IMPORT_SERVICE(HostService, svc_host);

namespace fs = std::filesystem;

namespace {

constexpr const char* kModVersion = "0.1.0-dev.1";

// ---------------------------------------------------------------------------------------------
// Options
// ---------------------------------------------------------------------------------------------

ConfigVarHandle g_cvarResolution = 0;
ConfigVarHandle g_cvarCountdown = 0;
ConfigVarHandle g_cvarGroundTruth = 0;
ConfigVarHandle g_cvarMaxMultiplier = 0;
ConfigVarHandle g_cvarMaxMegapixels = 0;
ConfigVarHandle g_cvarKeepFullFrame = 0;
ConfigVarHandle g_cvarRestoreScale = 0;

// Resolution choices. 0 is the display's own size; the others set the image height and take the
// window's shape for the width.
constexpr uint32_t kResolutionHeights[] = {0, 720, 1080, 1440, 2160};
constexpr const char* kResolutionNames[] = {"Auto", "720p", "1080p", "1440p", "4K"};

int64_t get_int_option(ConfigVarHandle handle, int64_t fallback) {
    int64_t value = fallback;
    if (handle == 0 || svc_config->get_int(mod_ctx, handle, &value) != MOD_OK) {
        return fallback;
    }
    return value;
}

bool get_bool_option(ConfigVarHandle handle, bool fallback) {
    bool value = fallback;
    if (handle == 0 || svc_config->get_bool(mod_ctx, handle, &value) != MOD_OK) {
        return fallback;
    }
    return value;
}

// ---------------------------------------------------------------------------------------------
// Logging from our own thread: queued, printed by mod_update on the game thread.
// ---------------------------------------------------------------------------------------------

std::mutex g_logMutex;
std::deque<std::pair<int, std::string>> g_logQueue;  // 0 info, 1 warn, 2 error

void post_log(int level, std::string message) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logQueue.emplace_back(level, std::move(message));
}

void log_now(int level, const std::string& message) {  // game thread only
    const std::string line = "[capture] " + message;
    if (level == 2) {
        svc_log->error(mod_ctx, line.c_str());
    } else if (level == 1) {
        svc_log->warn(mod_ctx, line.c_str());
    } else {
        svc_log->info(mod_ctx, line.c_str());
    }
}

void drain_log() {  // game thread only
    std::deque<std::pair<int, std::string>> local;
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        local.swap(g_logQueue);
    }
    for (const auto& entry : local) {
        log_now(entry.first, entry.second);
    }
}

// ---------------------------------------------------------------------------------------------
// Background worker: one thread, tasks run in the order they were queued.
// ---------------------------------------------------------------------------------------------

class Worker {
public:
    void start() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (thread_.joinable()) {
            return;
        }
        stop_ = false;
        thread_ = std::thread([this] { run(); });
    }
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
    }
    void post(std::function<void()> task) {
        pending_.fetch_add(1);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tasks_.push_back(std::move(task));
        }
        cv_.notify_one();
    }
    uint32_t pending() const { return pending_.load(); }

private:
    void run() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return stop_ || !tasks_.empty(); });
                if (tasks_.empty()) {
                    return;  // stopping, and nothing left to do
                }
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            task();
            pending_.fetch_sub(1);
        }
    }
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> tasks_;
    std::thread thread_;
    bool stop_ = false;
    std::atomic<uint32_t> pending_{0};
};

Worker g_worker;

// ---------------------------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------------------------

std::string path_utf8(const fs::path& p) {
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

fs::path path_from_utf8(const std::string& s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

// Writes a new file. Never replaces one: an existing file is a failure.
bool write_new_file(const fs::path& path, const void* data, size_t size, std::string* error) {
    std::error_code ec;
    if (fs::exists(path, ec)) {
        if (error) {
            *error = "already exists: " + path_utf8(path);
        }
        return false;
    }
    std::ofstream file(path, std::ios::binary);
    if (!file) {
        if (error) {
            *error = "cannot create: " + path_utf8(path);
        }
        return false;
    }
    file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    file.close();
    if (!file) {
        if (error) {
            *error = "write failed: " + path_utf8(path);
        }
        return false;
    }
    return true;
}

// The info file is created empty when the capture number is claimed and rewritten at the end. It is
// ours, so this is the one place a file is overwritten.
bool overwrite_own_file(const fs::path& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        return false;
    }
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    file.close();
    return static_cast<bool>(file);
}

using capture::capture_prefix;
using capture::highest_capture_number;

// Reserves the next free capture number by creating its (empty) info file.
bool claim_capture_number(const fs::path& dir, uint32_t& outNumber, std::string& error) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    uint32_t number = highest_capture_number(dir) + 1;
    for (int attempt = 0; attempt < 50; ++attempt, ++number) {
        const fs::path info = dir / (capture_prefix(number) + "-info.json");
        std::string err;
        if (write_new_file(info, "{}", 2, &err)) {
            outNumber = number;
            return true;
        }
        error = err;
    }
    return false;
}

std::string iso_time_utc() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &now);
#else
    gmtime_r(&now, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::string json_escape(const std::string& s) {
    std::string out;
    for (const char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out += c;
            }
        }
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Pixel formats
// ---------------------------------------------------------------------------------------------

using capture::ColorLayout;

ColorLayout color_layout(WGPUTextureFormat format) {
    switch (format) {
    case WGPUTextureFormat_RGBA8Unorm:
    case WGPUTextureFormat_RGBA8UnormSrgb:
        return ColorLayout::Rgba;
    case WGPUTextureFormat_BGRA8Unorm:
    case WGPUTextureFormat_BGRA8UnormSrgb:
        return ColorLayout::Bgra;
    default:
        return ColorLayout::Unsupported;
    }
}

const char* color_format_name(WGPUTextureFormat format) {
    switch (format) {
    case WGPUTextureFormat_RGBA8Unorm: return "RGBA8Unorm";
    case WGPUTextureFormat_RGBA8UnormSrgb: return "RGBA8UnormSrgb";
    case WGPUTextureFormat_BGRA8Unorm: return "BGRA8Unorm";
    case WGPUTextureFormat_BGRA8UnormSrgb: return "BGRA8UnormSrgb";
    default: return "unsupported";
    }
}

using capture::box_average_rgb;
using capture::to_rgb;

// A viewable depth picture. Depth is raw reversed Z (1 near, 0 far or sky); a log scale shows a
// long range. Only for looking at; the exact values are in the depth file.
std::vector<uint8_t> depth_view_rgb(const uint8_t* data, uint32_t w, uint32_t h) {
    std::vector<uint8_t> out(static_cast<size_t>(w) * h * 3);
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
        float d;
        std::memcpy(&d, data + i * 4, 4);
        float v = 0.0f;
        if (d > 0.0f) {
            v = 1.0f + std::log2(d) / 14.0f;
        }
        v = std::clamp(v, 0.0f, 1.0f);
        const uint8_t g = static_cast<uint8_t>(v * 255.0f + 0.5f);
        out[i * 3 + 0] = out[i * 3 + 1] = out[i * 3 + 2] = g;
    }
    return out;
}

// A viewable normal picture: the stored n * 0.5 + 0.5 colours. Pixels with no normal are black.
std::vector<uint8_t> normal_view_rgb(const uint8_t* data, uint32_t w, uint32_t h) {
    std::vector<uint8_t> out(static_cast<size_t>(w) * h * 3);
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
        uint32_t word;
        std::memcpy(&word, data + i * 4, 4);
        if ((word >> 30) == 0) {
            out[i * 3 + 0] = out[i * 3 + 1] = out[i * 3 + 2] = 0;
            continue;
        }
        out[i * 3 + 0] = static_cast<uint8_t>(((word >> 0) & 1023u) * 255u / 1023u);
        out[i * 3 + 1] = static_cast<uint8_t>(((word >> 10) & 1023u) * 255u / 1023u);
        out[i * 3 + 2] = static_cast<uint8_t>(((word >> 20) & 1023u) * 255u / 1023u);
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// GPU readback planes
// ---------------------------------------------------------------------------------------------

constexpr uint64_t kBandBytes = 64ull * 1024 * 1024;  // one read buffer per band
constexpr uint32_t kRowAlign = 256;                   // copyTextureToBuffer row pitch

// A texture copied to the CPU in horizontal bands, because one read buffer is limited to 256 MiB.
struct Plane {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t bytesPerRow = 0;  // padded
    WGPUTextureFormat format = WGPUTextureFormat_Undefined;
    std::vector<WGPUBuffer> buffers;
    std::vector<uint32_t> rowStart;
    std::vector<uint32_t> rowCount;
    std::vector<uint8_t> data;  // tightly packed, width * height * 4
    std::atomic<uint32_t> bandsDone{0};
    std::atomic<int> failed{0};
    bool mapRequested = false;
};

bool create_plane(WGPUDevice device, Plane& plane, uint32_t width, uint32_t height) {
    plane.width = width;
    plane.height = height;
    plane.bytesPerRow = (width * 4 + kRowAlign - 1) / kRowAlign * kRowAlign;
    const uint32_t rowsPerBand =
        static_cast<uint32_t>(std::max<uint64_t>(1, kBandBytes / plane.bytesPerRow));
    for (uint32_t row = 0; row < height; row += rowsPerBand) {
        const uint32_t rows = std::min(rowsPerBand, height - row);
        WGPUBufferDescriptor desc = WGPU_BUFFER_DESCRIPTOR_INIT;
        desc.label = {"capture readback", WGPU_STRLEN};
        desc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
        desc.size = static_cast<uint64_t>(plane.bytesPerRow) * rows;
        WGPUBuffer buffer = wgpuDeviceCreateBuffer(device, &desc);
        if (buffer == nullptr) {
            return false;
        }
        plane.buffers.push_back(buffer);
        plane.rowStart.push_back(row);
        plane.rowCount.push_back(rows);
    }
    plane.data.assign(static_cast<size_t>(width) * height * 4, 0);
    return true;
}

void release_plane_buffers(Plane& plane) {
    for (WGPUBuffer buffer : plane.buffers) {
        if (buffer != nullptr) {
            wgpuBufferDestroy(buffer);
            wgpuBufferRelease(buffer);
        }
    }
    plane.buffers.clear();
}

// Render worker: records the texture-to-buffer copies on the frame encoder.
void record_plane_copy(WGPUCommandEncoder encoder, WGPUTexture texture, const Plane& plane) {
    for (size_t band = 0; band < plane.buffers.size(); ++band) {
        WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        src.texture = texture;
        src.mipLevel = 0;
        src.origin = {0, plane.rowStart[band], 0};
        src.aspect = WGPUTextureAspect_All;
        WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
        dst.buffer = plane.buffers[band];
        dst.layout.offset = 0;
        dst.layout.bytesPerRow = plane.bytesPerRow;
        dst.layout.rowsPerImage = plane.rowCount[band];
        const WGPUExtent3D extent = {plane.width, plane.rowCount[band], 1};
        wgpuCommandEncoderCopyTextureToBuffer(encoder, &src, &dst, &extent);
    }
}

// May run on any thread: copies one mapped band into the tight CPU copy.
struct MapTarget {
    Plane* plane;
    size_t band;
};

void on_buffer_mapped(WGPUMapAsyncStatus status, WGPUStringView, void* userdata1, void*) {
    auto* target = static_cast<MapTarget*>(userdata1);
    Plane& plane = *target->plane;
    const size_t band = target->band;
    if (status != WGPUMapAsyncStatus_Success) {
        plane.failed.store(1);
    } else {
        const uint64_t size = static_cast<uint64_t>(plane.bytesPerRow) * plane.rowCount[band];
        const auto* src = static_cast<const uint8_t*>(
            wgpuBufferGetConstMappedRange(plane.buffers[band], 0, static_cast<size_t>(size)));
        if (src == nullptr) {
            plane.failed.store(1);
        } else {
            const size_t rowBytes = static_cast<size_t>(plane.width) * 4;
            for (uint32_t r = 0; r < plane.rowCount[band]; ++r) {
                std::memcpy(plane.data.data() + static_cast<size_t>(plane.rowStart[band] + r) * rowBytes,
                    src + static_cast<size_t>(r) * plane.bytesPerRow, rowBytes);
            }
        }
    }
    plane.bandsDone.fetch_add(1);
}

std::vector<std::unique_ptr<MapTarget>> g_mapTargets;  // live until the planes are released

void request_plane_map(Plane& plane) {
    plane.mapRequested = true;
    for (size_t band = 0; band < plane.buffers.size(); ++band) {
        g_mapTargets.push_back(std::make_unique<MapTarget>(MapTarget{&plane, band}));
        WGPUBufferMapCallbackInfo info = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        info.mode = WGPUCallbackMode_AllowSpontaneous;
        info.callback = on_buffer_mapped;
        info.userdata1 = g_mapTargets.back().get();
        wgpuBufferMapAsync(plane.buffers[band], WGPUMapMode_Read, 0,
            static_cast<size_t>(static_cast<uint64_t>(plane.bytesPerRow) * plane.rowCount[band]), info);
    }
}

bool plane_ready(const Plane& plane) {
    return plane.mapRequested && plane.bandsDone.load() == plane.buffers.size();
}

void finish_plane_maps(Plane& plane) {  // game thread, after plane_ready
    for (WGPUBuffer buffer : plane.buffers) {
        wgpuBufferUnmap(buffer);
    }
    release_plane_buffers(plane);
}

// A copy request: which planes to fill from the textures of the frame being resolved. Written by the
// game thread before push_compute and read by the render worker once; `recorded` says the copies
// have been put on the frame encoder.
struct Job {
    uint64_t id = 0;
    Plane* color = nullptr;
    Plane* depth = nullptr;
    Plane* normal = nullptr;
    std::atomic<int> recorded{0};
};
Job g_job;
GfxComputeTypeHandle g_computeType = 0;
GfxStageHookHandle g_stageHook = 0;
UiWindowHandle g_window = 0;

struct ComputePayload {
    uint64_t jobId;
    WGPUTexture color;
    WGPUTexture depth;
    WGPUTexture normal;
};
static_assert(sizeof(ComputePayload) <= GFX_INLINE_DRAW_PAYLOAD_SIZE);
static_assert(std::is_trivially_copyable_v<ComputePayload>);

void on_capture_compute(
    ModContext*, const GfxComputeContext* ctx, const void* payload, size_t payloadSize, void*) {
    if (payloadSize != sizeof(ComputePayload)) {
        return;
    }
    ComputePayload data;
    std::memcpy(&data, payload, sizeof(data));
    if (data.jobId != g_job.id || g_job.recorded.load() != 0) {
        return;
    }
    if (g_job.color != nullptr && data.color != nullptr) {
        record_plane_copy(ctx->encoder, data.color, *g_job.color);
    }
    if (g_job.depth != nullptr && data.depth != nullptr) {
        record_plane_copy(ctx->encoder, data.depth, *g_job.depth);
    }
    if (g_job.normal != nullptr && data.normal != nullptr) {
        record_plane_copy(ctx->encoder, data.normal, *g_job.normal);
    }
    g_job.recorded.store(1);
}

// ---------------------------------------------------------------------------------------------
// The capture
// ---------------------------------------------------------------------------------------------

enum class Step {
    Idle,
    Countdown,
    FreezeSettle,
    ProbeSet,
    ProbeWait,
    BaseSet,
    BaseWait,
    BaseArm,
    BaseCopy,
    BaseMap,
    TruthPlan,
    TruthSet,
    TruthWait,
    TruthCopy,
    TruthMap,
    ReturnSet,
    ReturnWait,
    CheckCopy,
    CheckMap,
    RestoreSet,
    RestoreWait,
};

constexpr uint32_t kSettleFrames = 8;      // after freezing, before reading anything
constexpr uint32_t kStableFrames = 3;      // frames with an unchanged size before it is trusted
constexpr uint32_t kMapDelayFrames = 4;    // after recording a copy, before mapping its buffers
constexpr uint32_t kStepTimeout = 900;     // frames any one step may take
constexpr uint32_t kWatchdogUpdates = 400; // mod_update frames without a stage hook call

// Shared with the worker; written by the game thread before the task is queued and by one task
// before the next reads it (tasks run in order).
struct Report {
    uint32_t number = 0;
    std::string prefix;
    std::string folder;
    std::string startedAt;
    std::string finishedAt;
    std::string resolutionName;
    uint32_t targetHeight = 0;
    bool baseHeightExact = true;
    uint32_t displayW = 0, displayH = 0;  // the size the game was rendering at before the capture
    uint32_t baseW = 0, baseH = 0;
    float baseScale = 0;
    std::string colorFormat;
    bool normalsSaved = false;
    bool truthRequested = false;
    uint32_t multiplier = 0;
    uint32_t truthW = 0, truthH = 0;
    float truthScale = 0;
    bool truthSaved = false;
    std::string truthNote;
    bool fullFrameSaved = false;
    std::string fullFrameName;
    uint32_t maxTextureDimension = 0;
    uint32_t maxMultiplierSetting = 0;
    uint32_t maxMegapixelsSetting = 0;
    float restoreScale = 0;
    double timeScaleBefore = 1.0;
    // Freeze check: the first colour image against a second one taken at the end.
    bool checkDone = false;
    double checkMeanDiff = 0, checkPercentDiffering = 0;
    uint32_t checkMaxDiff = 0;
    std::string checkNote;
    std::string error;
    std::vector<std::string> files;
    std::mutex mutex;
};
std::shared_ptr<Report> g_report;

struct Capture {
    Step step = Step::Idle;
    uint32_t stepFrames = 0;       // frames spent in the current step
    uint32_t frame = 0;            // stage-hook frames since the capture began
    uint32_t updateFramesSinceTick = 0;
    std::chrono::steady_clock::time_point countdownEnd;

    // size watching
    uint32_t seenW = 0, seenH = 0, stableFrames = 0;
    uint32_t waitFrames = 0;
    uint32_t sizeBeforeW = 0, sizeBeforeH = 0;
    bool expectChange = false;

    // settings, read once at the start
    int resolution = 0;
    uint32_t targetHeight = 0;
    bool truthOn = true;
    uint32_t maxMultiplier = 8;
    uint32_t maxMegapixels = 128;
    bool keepFullFrame = false;
    float restoreScale = 0.0f;

    // game state to give back
    bool frozen = false;
    float timeScaleBefore = 1.0f;
    bool scaleChanged = false;

    // measured
    uint32_t displayW = 0, displayH = 0;
    double baseHeightPerScale = 0;  // the frame height at scale 1.0, from the probe
    float baseScale = 0;
    uint32_t baseW = 0, baseH = 0;
    int baseAttempts = 0;
    WGPUTextureFormat colorFormat = WGPUTextureFormat_Undefined;
    ColorLayout layout = ColorLayout::Unsupported;
    uint32_t multiplier = 0;
    float truthScale = 0;
    int truthAttempts = 0;
    uint32_t maxTexture = 16384;

    // readback
    std::unique_ptr<Plane> colorPlane, depthPlane, normalPlane;
    uint32_t recordedFrames = 0;
    bool jobPushed = false;

    // the first capture's colour, kept for the freeze check
    std::shared_ptr<std::vector<uint8_t>> baseColorData;

    fs::path dir;
};
Capture g_cap;
uint64_t g_nextJobId = 1;  // never reused, so a stale payload can never match a new job

WGPUDevice g_device = nullptr;

void set_step(Step step) {
    g_cap.step = step;
    g_cap.stepFrames = 0;
    g_cap.jobPushed = false;
}

uint32_t clamp_u32(int64_t v, int64_t lo, int64_t hi) {
    return static_cast<uint32_t>(std::clamp<int64_t>(v, lo, hi));
}

void set_scale(float scale) {
    VISetFrameBufferScale(scale);
    g_cap.scaleChanged = true;
}

// Starts waiting for the render size to settle after a scale change.
void begin_size_wait(bool expectChange) {
    g_cap.waitFrames = 0;
    g_cap.stableFrames = 0;
    g_cap.sizeBeforeW = g_cap.seenW;
    g_cap.sizeBeforeH = g_cap.seenH;
    g_cap.expectChange = expectChange;
}

// Call once per frame with the observed size. True once the size has been unchanged for
// kStableFrames frames and, if a change was expected, has changed (or enough frames have passed
// that no change is coming).
bool size_settled(uint32_t w, uint32_t h) {
    ++g_cap.waitFrames;
    if (w == g_cap.seenW && h == g_cap.seenH) {
        ++g_cap.stableFrames;
    } else {
        g_cap.seenW = w;
        g_cap.seenH = h;
        g_cap.stableFrames = 0;
    }
    if (g_cap.stableFrames < kStableFrames || g_cap.waitFrames < 4) {
        return false;
    }
    if (g_cap.expectChange && w == g_cap.sizeBeforeW && h == g_cap.sizeBeforeH &&
        g_cap.waitFrames < 90) {
        return false;
    }
    return true;
}

uint32_t choose_multiplier(uint32_t start) {
    return capture::pick_multiplier(start, g_cap.baseW, g_cap.baseH, g_cap.maxTexture, g_cap.maxMegapixels);
}

std::string build_info_json(Report& r) {
    std::lock_guard<std::mutex> lock(r.mutex);
    std::string j = "{\n";
    const auto str = [&](const char* key, const std::string& v, bool comma = true) {
        j += "  \"" + std::string(key) + "\": \"" + json_escape(v) + "\"" + (comma ? ",\n" : "\n");
    };
    const auto num = [&](const char* key, double v, bool comma = true) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.6g", v);
        j += "  \"" + std::string(key) + "\": " + buf + (comma ? ",\n" : "\n");
    };
    const auto boolean = [&](const char* key, bool v, bool comma = true) {
        j += "  \"" + std::string(key) + "\": " + (v ? "true" : "false") + (comma ? ",\n" : "\n");
    };
    str("capture", r.prefix);
    str("started_utc", r.startedAt);
    str("finished_utc", r.finishedAt);
    str("mod", std::string("capture_tool ") + kModVersion);
    str("folder", r.folder);
    str("result", r.error.empty() ? "ok" : "failed");
    str("error", r.error);
    str("resolution_setting", r.resolutionName);
    num("target_height", r.targetHeight);
    boolean("base_height_exact", r.baseHeightExact);
    num("display_width_before", r.displayW);
    num("display_height_before", r.displayH);
    num("width", r.baseW);
    num("height", r.baseH);
    num("base_scale_argument", r.baseScale);
    str("color_format", r.colorFormat);
    str("color_bytes", "color.png is RGB from the scene colour snapshot, gamma encoded, as SMAA reads it");
    str("depth_bytes",
        "depth.png: each pixel's four bytes (R,G,B,A) are the little-endian bytes of one float32; raw reversed-Z, 1 near, 0 sky");
    str("normal_bytes",
        "normal.png: each pixel's four bytes (R,G,B,A) are the little-endian bytes of one RGB10A2 word: x in bits 0-9, y 10-19, z 20-29 as n*0.5+0.5, alpha bits 30-31 nonzero = valid normal");
    boolean("normals_saved", r.normalsSaved);
    boolean("ground_truth_requested", r.truthRequested);
    boolean("ground_truth_saved", r.truthSaved);
    num("multiplier", r.multiplier);
    num("samples_per_pixel", static_cast<double>(r.multiplier) * r.multiplier);
    num("truth_render_width", r.truthW);
    num("truth_render_height", r.truthH);
    num("truth_scale_argument", r.truthScale);
    str("truth_note", r.truthNote);
    str("truth_method",
        "truth.png: the multiplier-times-larger render of the same frozen frame, each multiplier x multiplier block averaged into one pixel in gamma space (the box filter)");
    boolean("full_frame_saved", r.fullFrameSaved);
    str("full_frame_file", r.fullFrameName);
    num("max_texture_dimension", r.maxTextureDimension);
    num("max_multiplier_setting", r.maxMultiplierSetting);
    num("max_megapixels_setting", r.maxMegapixelsSetting);
    num("restore_scale_setting", r.restoreScale);
    num("time_scale_before", r.timeScaleBefore);
    boolean("freeze_check_done", r.checkDone);
    num("freeze_check_mean_abs_diff_0_255", r.checkMeanDiff);
    num("freeze_check_percent_pixels_differing", r.checkPercentDiffering);
    num("freeze_check_max_diff", r.checkMaxDiff);
    str("freeze_check_note", r.checkNote);
    j += "  \"files\": [";
    for (size_t i = 0; i < r.files.size(); ++i) {
        j += (i ? ", \"" : "\"") + json_escape(r.files[i]) + "\"";
    }
    j += "]\n}\n";
    return j;
}

// ---- worker tasks ---------------------------------------------------------------------------

void save_png(const std::shared_ptr<Report>& report, const std::string& name,
    const std::vector<uint8_t>& pixels, uint32_t w, uint32_t h, uint32_t channels) {
    const std::vector<uint8_t> png = capture::encode_png(pixels.data(), w, h, channels);
    std::string error;
    if (write_new_file(path_from_utf8(report->folder) / name, png.data(), png.size(), &error)) {
        std::lock_guard<std::mutex> lock(report->mutex);
        report->files.push_back(name);
        post_log(0, "saved " + name + " (" + std::to_string(png.size() / 1024) + " KiB)");
    } else {
        post_log(2, "could not save " + name + ": " + error);
        std::lock_guard<std::mutex> lock(report->mutex);
        if (report->error.empty()) {
            report->error = "could not save " + name + ": " + error;
        }
    }
}

void task_save_base(std::shared_ptr<Report> report, std::shared_ptr<std::vector<uint8_t>> color,
    std::shared_ptr<std::vector<uint8_t>> depth, std::shared_ptr<std::vector<uint8_t>> normal,
    uint32_t w, uint32_t h, ColorLayout layout) {
    save_png(report, report->prefix + "-color.png", to_rgb(color->data(), w, h, layout), w, h, 3);
    if (depth) {
        save_png(report, report->prefix + "-depth.png", *depth, w, h, 4);
        save_png(report, report->prefix + "-depth-view.png", depth_view_rgb(depth->data(), w, h), w, h, 3);
    }
    if (normal) {
        save_png(report, report->prefix + "-normal.png", *normal, w, h, 4);
        save_png(report, report->prefix + "-normal-view.png", normal_view_rgb(normal->data(), w, h), w, h, 3);
    }
}

void task_save_truth(std::shared_ptr<Report> report, std::shared_ptr<std::vector<uint8_t>> big,
    uint32_t bigW, uint32_t bigH, uint32_t w, uint32_t h, uint32_t k, ColorLayout layout,
    bool keepFull) {
    save_png(report, report->prefix + "-truth.png", box_average_rgb(big->data(), bigW, w, h, k, layout), w, h, 3);
    {
        std::lock_guard<std::mutex> lock(report->mutex);
        report->truthSaved = true;
    }
    if (keepFull) {
        const std::string name = report->prefix + "-" + std::to_string(k) + "x.png";
        save_png(report, name, to_rgb(big->data(), bigW, bigH, layout), bigW, bigH, 3);
        std::lock_guard<std::mutex> lock(report->mutex);
        report->fullFrameSaved = true;
        report->fullFrameName = name;
    }
}

void task_check(std::shared_ptr<Report> report, std::shared_ptr<std::vector<uint8_t>> first,
    std::shared_ptr<std::vector<uint8_t>> second, uint32_t w, uint32_t h, ColorLayout layout) {
    const std::vector<uint8_t> a = to_rgb(first->data(), w, h, layout);
    const std::vector<uint8_t> b = to_rgb(second->data(), w, h, layout);
    uint64_t sum = 0, differing = 0;
    uint32_t maxDiff = 0;
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
        uint32_t pixelMax = 0;
        for (int c = 0; c < 3; ++c) {
            const int d = std::abs(int(a[i * 3 + c]) - int(b[i * 3 + c]));
            sum += static_cast<uint64_t>(d);
            pixelMax = std::max<uint32_t>(pixelMax, static_cast<uint32_t>(d));
        }
        if (pixelMax > 0) {
            ++differing;
        }
        maxDiff = std::max(maxDiff, pixelMax);
    }
    const double pixels = static_cast<double>(w) * h;
    std::lock_guard<std::mutex> lock(report->mutex);
    report->checkDone = true;
    report->checkMeanDiff = static_cast<double>(sum) / (pixels * 3.0);
    report->checkPercentDiffering = 100.0 * static_cast<double>(differing) / pixels;
    report->checkMaxDiff = maxDiff;
    report->checkNote = differing == 0 ? "the two captures are identical: the freeze held" :
                                         "the two captures differ: something kept moving";
    post_log(0, "freeze check: " + report->checkNote);
}

void task_write_info(std::shared_ptr<Report> report) {
    {
        std::lock_guard<std::mutex> lock(report->mutex);
        report->finishedAt = iso_time_utc();
    }
    const std::string json = build_info_json(*report);
    const fs::path path = path_from_utf8(report->folder) / (report->prefix + "-info.json");
    if (!overwrite_own_file(path, json)) {
        post_log(2, "could not write " + path_utf8(path));
    } else {
        post_log(0, "finished " + report->prefix + (report->error.empty() ? "" : " with an error: " + report->error));
    }
}

// ---- finishing and aborting -----------------------------------------------------------------

// Planes whose buffer maps were requested but have not all called back yet. A callback writes into
// the plane, so the plane must outlive it; mod_update frees these once every callback has run.
std::vector<std::unique_ptr<Plane>> g_pendingPlanes;

void retire_plane(std::unique_ptr<Plane>& plane) {
    if (!plane) {
        return;
    }
    if (!plane->mapRequested) {
        release_plane_buffers(*plane);
        plane.reset();
    } else if (plane_ready(*plane)) {
        if (!plane->buffers.empty()) {
            finish_plane_maps(*plane);
        }
        plane.reset();
    } else {
        g_pendingPlanes.push_back(std::move(plane));
    }
}

void release_cap_planes() {
    retire_plane(g_cap.colorPlane);
    retire_plane(g_cap.depthPlane);
    retire_plane(g_cap.normalPlane);
}

void service_pending_planes() {  // game thread, every frame
    for (auto it = g_pendingPlanes.begin(); it != g_pendingPlanes.end();) {
        if (plane_ready(**it)) {
            if (!(*it)->buffers.empty()) {
                finish_plane_maps(**it);
            }
            it = g_pendingPlanes.erase(it);
        } else {
            ++it;
        }
    }
    if (g_pendingPlanes.empty() && g_cap.step == Step::Idle) {
        g_mapTargets.clear();
    }
}

// Gives the game back its resolution and its time scale. Safe to call at any point.
void restore_game_state() {
    if (g_cap.scaleChanged) {
        VISetFrameBufferScale(g_cap.restoreScale);
        g_cap.scaleChanged = false;
    }
    if (g_cap.frozen) {
        aurora_set_timescale(g_cap.timeScaleBefore);
        g_cap.frozen = false;
    }
}

void finish_capture(const std::string& error) {
    restore_game_state();
    if (g_report) {
        if (!error.empty()) {
            std::lock_guard<std::mutex> lock(g_report->mutex);
            if (g_report->error.empty()) {
                g_report->error = error;
            }
        }
        g_worker.post([report = g_report] { task_write_info(report); });
    }
    if (!error.empty()) {
        log_now(2, "capture stopped: " + error + ". The game's resolution and time scale were restored.");
    } else {
        log_now(0, "capture finished. The game's resolution and time scale were restored.");
    }
    release_cap_planes();
    g_cap.baseColorData.reset();
    g_cap.step = Step::Idle;
    g_report.reset();
}

void abort_capture(const std::string& why) {
    finish_capture(why);
}

// ---- starting -------------------------------------------------------------------------------

fs::path capture_folder() {
    const char* dataDir = nullptr;
    if (svc_host->data_dir(mod_ctx, &dataDir) != MOD_OK || dataDir == nullptr) {
        return {};
    }
    return path_from_utf8(dataDir) / "captures";
}

void start_capture() {
    if (g_cap.step != Step::Idle) {
        log_now(1, "a capture is already running");
        return;
    }
    if (g_worker.pending() != 0) {
        log_now(1, "the previous capture is still being written to disk; try again in a moment");
        return;
    }
    if (std::abs(aurora_get_timescale() - 1.0f) > 1e-4f) {
        log_now(1, "the game's time scale is not normal (turbo or a custom speed is on); capture refused");
        return;
    }
    const fs::path dir = capture_folder();
    if (dir.empty()) {
        log_now(2, "no data folder available; capture refused");
        return;
    }

    g_cap = Capture{};
    g_cap.dir = dir;
    g_cap.resolution = static_cast<int>(clamp_u32(get_int_option(g_cvarResolution, 0), 0, 4));
    g_cap.targetHeight = kResolutionHeights[g_cap.resolution];
    g_cap.truthOn = get_bool_option(g_cvarGroundTruth, true);
    g_cap.maxMultiplier = clamp_u32(get_int_option(g_cvarMaxMultiplier, 8), 2, 16);
    g_cap.maxMegapixels = clamp_u32(get_int_option(g_cvarMaxMegapixels, 128), 8, 2000);
    g_cap.keepFullFrame = get_bool_option(g_cvarKeepFullFrame, false);
    g_cap.restoreScale = static_cast<float>(clamp_u32(get_int_option(g_cvarRestoreScale, 0), 0, 12));

    WGPULimits limits = WGPU_LIMITS_INIT;
    if (g_device != nullptr && wgpuDeviceGetLimits(g_device, &limits) == WGPUStatus_Success &&
        limits.maxTextureDimension2D != 0 && limits.maxTextureDimension2D != WGPU_LIMIT_U32_UNDEFINED) {
        g_cap.maxTexture = limits.maxTextureDimension2D;
    }

    std::string error;
    uint32_t number = 0;
    if (!claim_capture_number(dir, number, error)) {
        log_now(2, "could not reserve a capture number in " + path_utf8(dir) + ": " + error);
        g_cap = Capture{};
        return;
    }
    g_report = std::make_shared<Report>();
    g_report->number = number;
    g_report->prefix = capture_prefix(number);
    g_report->folder = path_utf8(dir);
    g_report->startedAt = iso_time_utc();
    g_report->resolutionName = kResolutionNames[g_cap.resolution];
    g_report->targetHeight = g_cap.targetHeight;
    g_report->truthRequested = g_cap.truthOn;
    g_report->maxTextureDimension = g_cap.maxTexture;
    g_report->maxMultiplierSetting = g_cap.maxMultiplier;
    g_report->maxMegapixelsSetting = g_cap.maxMegapixels;
    g_report->restoreScale = g_cap.restoreScale;
    {
        std::lock_guard<std::mutex> lock(g_report->mutex);
        g_report->files.push_back(g_report->prefix + "-info.json");
    }

    const int64_t seconds = std::clamp<int64_t>(get_int_option(g_cvarCountdown, 3), 0, 30);
    g_cap.countdownEnd = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    set_step(Step::Countdown);
    log_now(0, g_report->prefix + ": starting in " + std::to_string(seconds) + " s at " +
                   kResolutionNames[g_cap.resolution] + ". Folder: " + path_utf8(dir));
}

void cancel_capture() {
    if (g_cap.step == Step::Idle) {
        return;
    }
    abort_capture("cancelled");
}

// ---- the state machine -----------------------------------------------------------------------

struct Frame {
    bool have = false;
    uint32_t width = 0, height = 0;
    WGPUTextureFormat colorFormat = WGPUTextureFormat_Undefined;
    WGPUTexture colorTexture = nullptr;
    WGPUTexture depthTexture = nullptr;
    WGPUTexture normalTexture = nullptr;
    WGPUTextureView normalView = nullptr;
};

bool step_needs_resolve(Step s) {
    switch (s) {
    case Step::FreezeSettle:
    case Step::ProbeWait:
    case Step::BaseWait:
    case Step::BaseArm:
    case Step::BaseCopy:
    case Step::TruthWait:
    case Step::TruthCopy:
    case Step::ReturnWait:
    case Step::CheckCopy:
    case Step::RestoreWait:
        return true;
    default:
        return false;
    }
}

// Queues the copies for the planes set up in g_job. Game thread, with the frame just resolved.
bool push_copy_job(const Frame& frame, Plane* color, Plane* depth, Plane* normal) {
    g_job.id = g_nextJobId++;
    g_job.color = color;
    g_job.depth = depth;
    g_job.normal = normal;
    g_job.recorded.store(0);
    ComputePayload payload{g_job.id, frame.colorTexture, frame.depthTexture, frame.normalTexture};
    return svc_gfx->push_compute(mod_ctx, g_computeType, &payload, sizeof(payload)) == MOD_OK;
}

// Common wait for a copy to be recorded, mapped and read. Returns true when the planes are ready;
// aborts on failure or timeout (and then returns false with the step reset to Idle).
bool poll_readback(std::initializer_list<Plane*> planes) {
    if (g_job.recorded.load() == 0) {
        return false;
    }
    ++g_cap.recordedFrames;
    if (g_cap.recordedFrames < kMapDelayFrames) {
        return false;
    }
    for (Plane* p : planes) {
        if (p != nullptr && !p->mapRequested) {
            request_plane_map(*p);
        }
    }
    for (Plane* p : planes) {
        if (p == nullptr) {
            continue;
        }
        if (p->failed.load() != 0) {
            abort_capture("reading the image back from the GPU failed");
            return false;
        }
        if (!plane_ready(*p)) {
            return false;
        }
    }
    for (Plane* p : planes) {
        if (p != nullptr) {
            finish_plane_maps(*p);
        }
    }
    return true;
}

bool make_plane(std::unique_ptr<Plane>& slot, uint32_t w, uint32_t h) {
    slot = std::make_unique<Plane>();
    slot->format = WGPUTextureFormat_Undefined;
    if (!create_plane(g_device, *slot, w, h)) {
        release_plane_buffers(*slot);
        slot.reset();
        return false;
    }
    return true;
}

void tick(const Frame& frame) {
    Capture& c = g_cap;
    ++c.frame;
    ++c.stepFrames;
    c.updateFramesSinceTick = 0;
    if (c.step != Step::Idle && c.step != Step::Countdown && c.stepFrames > kStepTimeout) {
        abort_capture("a step took too long and was given up on");
        return;
    }

    switch (c.step) {
    case Step::Idle:
        return;

    case Step::Countdown:
        if (std::chrono::steady_clock::now() < c.countdownEnd) {
            return;
        }
        c.timeScaleBefore = aurora_get_timescale();
        aurora_set_timescale(0.0f);
        c.frozen = true;
        g_report->timeScaleBefore = c.timeScaleBefore;
        log_now(0, "froze the game; waiting for the picture to settle");
        set_step(Step::FreezeSettle);
        return;

    case Step::FreezeSettle:
        if (!frame.have) {
            return;
        }
        if (c.stepFrames == 1) {
            c.seenW = frame.width;
            c.seenH = frame.height;
            c.stableFrames = 0;
        }
        if (frame.width == c.seenW && frame.height == c.seenH) {
            ++c.stableFrames;
        } else {
            c.seenW = frame.width;
            c.seenH = frame.height;
            c.stableFrames = 0;
        }
        if (c.stepFrames < kSettleFrames || c.stableFrames < kStableFrames) {
            return;
        }
        c.displayW = frame.width;
        c.displayH = frame.height;
        g_report->displayW = c.displayW;
        g_report->displayH = c.displayH;
        c.colorFormat = frame.colorFormat;
        c.layout = color_layout(frame.colorFormat);
        g_report->colorFormat = color_format_name(frame.colorFormat);
        if (c.layout == ColorLayout::Unsupported) {
            abort_capture(std::string("the scene colour format is not one this tool can save: ") +
                          color_format_name(frame.colorFormat));
            return;
        }
        if (c.resolution == 0 && !c.truthOn) {
            c.baseScale = 0.0f;
            c.baseW = c.displayW;
            c.baseH = c.displayH;
            begin_size_wait(false);
            set_step(Step::BaseArm);
        } else {
            set_step(Step::ProbeSet);
        }
        return;

    case Step::ProbeSet:
        // The frame size is proportional to the scale argument, so one reading at a known scale
        // gives the size for any other.
        set_scale(4.0f);
        begin_size_wait(true);
        set_step(Step::ProbeWait);
        return;

    case Step::ProbeWait:
        if (!frame.have || !size_settled(frame.width, frame.height)) {
            return;
        }
        c.baseHeightPerScale = static_cast<double>(frame.height) / 4.0;
        log_now(0, "probe: scale 4 renders " + std::to_string(frame.width) + "x" + std::to_string(frame.height));
        set_step(Step::BaseSet);
        return;

    case Step::BaseSet: {
        if (c.resolution == 0 || c.targetHeight == c.displayH) {
            c.baseScale = 0.0f;
        } else {
            c.baseScale = static_cast<float>(static_cast<double>(c.targetHeight) / c.baseHeightPerScale);
        }
        set_scale(c.baseScale);
        begin_size_wait(true);
        set_step(Step::BaseWait);
        return;
    }

    case Step::BaseWait:
        if (!frame.have || !size_settled(frame.width, frame.height)) {
            return;
        }
        if (c.resolution != 0 && c.baseScale > 0.0f && frame.height != c.targetHeight && c.baseAttempts < 3) {
            ++c.baseAttempts;
            c.baseScale *= static_cast<float>(c.targetHeight) / static_cast<float>(frame.height);
            set_scale(c.baseScale);
            begin_size_wait(true);
            return;
        }
        c.baseW = frame.width;
        c.baseH = frame.height;
        g_report->baseHeightExact = c.resolution == 0 || c.baseH == c.targetHeight;
        log_now(0, "base size " + std::to_string(c.baseW) + "x" + std::to_string(c.baseH) +
                       (g_report->baseHeightExact ? "" : " (not exactly the requested height)"));
        begin_size_wait(false);
        set_step(Step::BaseArm);
        return;

    case Step::BaseArm:
        if (!frame.have || !size_settled(frame.width, frame.height)) {
            return;
        }
        if (frame.colorTexture == nullptr || frame.depthTexture == nullptr) {
            abort_capture("this build of the game does not give mods the scene textures (needs GfxService 1.4)");
            return;
        }
        if (frame.normalView == nullptr || frame.normalTexture == nullptr) {
            return;  // the normal snapshot latches: it arrives a frame or two after the first request
        }
        if (frame.width != c.baseW || frame.height != c.baseH) {
            c.baseW = frame.width;
            c.baseH = frame.height;
        }
        g_report->baseW = c.baseW;
        g_report->baseH = c.baseH;
        g_report->baseScale = c.baseScale;
        set_step(Step::BaseCopy);
        return;

    case Step::BaseCopy:
        if (!frame.have || frame.width != c.baseW || frame.height != c.baseH) {
            return;
        }
        if (!make_plane(c.colorPlane, c.baseW, c.baseH) || !make_plane(c.depthPlane, c.baseW, c.baseH) ||
            !make_plane(c.normalPlane, c.baseW, c.baseH)) {
            abort_capture("could not allocate the read-back buffers");
            return;
        }
        c.recordedFrames = 0;
        if (!push_copy_job(frame, c.colorPlane.get(), c.depthPlane.get(), c.normalPlane.get())) {
            abort_capture("could not queue the copy to the GPU");
            return;
        }
        set_step(Step::BaseMap);
        return;

    case Step::BaseMap: {
        if (!poll_readback({c.colorPlane.get(), c.depthPlane.get(), c.normalPlane.get()})) {
            return;
        }
        auto color = std::make_shared<std::vector<uint8_t>>(std::move(c.colorPlane->data));
        auto depth = std::make_shared<std::vector<uint8_t>>(std::move(c.depthPlane->data));
        auto normal = std::make_shared<std::vector<uint8_t>>(std::move(c.normalPlane->data));
        c.baseColorData = color;
        g_report->normalsSaved = true;
        g_worker.post([report = g_report, color, depth, normal, w = c.baseW, h = c.baseH, layout = c.layout] {
            task_save_base(report, color, depth, normal, w, h, layout);
        });
        c.colorPlane.reset();
        c.depthPlane.reset();
        c.normalPlane.reset();
        log_now(0, "base capture read back; saving in the background");
        set_step(c.truthOn ? Step::TruthPlan : Step::CheckCopy);
        return;
    }

    case Step::TruthPlan:
        c.multiplier = choose_multiplier(c.maxMultiplier);
        c.truthAttempts = 0;
        if (c.multiplier < 2) {
            g_report->truthNote = "no whole multiplier of 2 or more fits the GPU's texture limit and the megapixel budget at this size";
            log_now(1, "ground truth skipped: " + g_report->truthNote);
            set_step(Step::ReturnSet);
            return;
        }
        set_step(Step::TruthSet);
        return;

    case Step::TruthSet:
        c.truthScale = static_cast<float>(static_cast<double>(c.multiplier) * c.baseH / c.baseHeightPerScale);
        set_scale(c.truthScale);
        begin_size_wait(true);
        log_now(0, "rendering the same frame at " + std::to_string(c.multiplier) + "x (" +
                       std::to_string(c.baseW * c.multiplier) + "x" + std::to_string(c.baseH * c.multiplier) + ")");
        set_step(Step::TruthWait);
        return;

    case Step::TruthWait: {
        if (!frame.have || !size_settled(frame.width, frame.height)) {
            return;
        }
        const uint32_t wantW = c.baseW * c.multiplier;
        const uint32_t wantH = c.baseH * c.multiplier;
        if (frame.width == wantW && frame.height == wantH) {
            set_step(Step::TruthCopy);
            return;
        }
        if (c.truthAttempts < 3) {
            ++c.truthAttempts;
            c.truthScale *= static_cast<float>(wantH) / static_cast<float>(frame.height);
            set_scale(c.truthScale);
            begin_size_wait(true);
            return;
        }
        log_now(1, std::to_string(c.multiplier) + "x did not come out as an exact multiple (got " +
                       std::to_string(frame.width) + "x" + std::to_string(frame.height) + "); trying a lower one");
        c.multiplier = choose_multiplier(c.multiplier - 1);
        c.truthAttempts = 0;
        if (c.multiplier < 2) {
            g_report->truthNote = "the game would not render an exact whole multiple of the base size";
            set_step(Step::ReturnSet);
            return;
        }
        set_step(Step::TruthSet);
        return;
    }

    case Step::TruthCopy: {
        if (!frame.have || frame.colorTexture == nullptr) {
            return;
        }
        const uint32_t bigW = c.baseW * c.multiplier;
        const uint32_t bigH = c.baseH * c.multiplier;
        if (frame.width != bigW || frame.height != bigH) {
            return;
        }
        if (!make_plane(c.colorPlane, bigW, bigH)) {
            g_report->truthNote = "could not allocate the read-back buffers for the large frame";
            log_now(1, g_report->truthNote);
            set_step(Step::ReturnSet);
            return;
        }
        c.recordedFrames = 0;
        // Colour only: the large frame needs no depth or normals.
        if (!push_copy_job(frame, c.colorPlane.get(), nullptr, nullptr)) {
            abort_capture("could not queue the copy to the GPU");
            return;
        }
        g_report->multiplier = c.multiplier;
        g_report->truthW = bigW;
        g_report->truthH = bigH;
        g_report->truthScale = c.truthScale;
        set_step(Step::TruthMap);
        return;
    }

    case Step::TruthMap: {
        if (!poll_readback({c.colorPlane.get()})) {
            return;
        }
        auto big = std::make_shared<std::vector<uint8_t>>(std::move(c.colorPlane->data));
        c.colorPlane.reset();
        g_worker.post([report = g_report, big, bigW = c.baseW * c.multiplier, bigH = c.baseH * c.multiplier,
                          w = c.baseW, h = c.baseH, k = c.multiplier, layout = c.layout, keep = c.keepFullFrame] {
            task_save_truth(report, big, bigW, bigH, w, h, k, layout, keep);
        });
        log_now(0, "large frame read back; averaging and saving in the background");
        set_step(Step::ReturnSet);
        return;
    }

    case Step::ReturnSet:
        set_scale(c.baseScale);
        begin_size_wait(true);
        set_step(Step::ReturnWait);
        return;

    case Step::ReturnWait:
        if (!frame.have || !size_settled(frame.width, frame.height)) {
            return;
        }
        set_step(Step::CheckCopy);
        return;

    case Step::CheckCopy: {
        if (!frame.have || frame.colorTexture == nullptr) {
            return;
        }
        if (!c.truthOn && c.stepFrames < 45) {
            return;  // with no truth step in between, let some time pass before the second capture
        }
        if (frame.width != c.baseW || frame.height != c.baseH) {
            g_report->checkNote = "the size at the end did not match the first capture, so no check was made";
            set_step(Step::RestoreSet);
            return;
        }
        if (!make_plane(c.colorPlane, c.baseW, c.baseH)) {
            g_report->checkNote = "could not allocate the buffers for the check";
            set_step(Step::RestoreSet);
            return;
        }
        c.recordedFrames = 0;
        if (!push_copy_job(frame, c.colorPlane.get(), nullptr, nullptr)) {
            g_report->checkNote = "could not queue the check copy";
            set_step(Step::RestoreSet);
            return;
        }
        set_step(Step::CheckMap);
        return;
    }

    case Step::CheckMap: {
        if (!poll_readback({c.colorPlane.get()})) {
            return;
        }
        auto second = std::make_shared<std::vector<uint8_t>>(std::move(c.colorPlane->data));
        c.colorPlane.reset();
        g_worker.post([report = g_report, first = c.baseColorData, second, w = c.baseW, h = c.baseH,
                          layout = c.layout] { task_check(report, first, second, w, h, layout); });
        c.baseColorData.reset();
        set_step(Step::RestoreSet);
        return;
    }

    case Step::RestoreSet:
        if (c.scaleChanged && c.baseScale != c.restoreScale) {
            VISetFrameBufferScale(c.restoreScale);
            begin_size_wait(false);
            set_step(Step::RestoreWait);
        } else {
            finish_capture("");
        }
        return;

    case Step::RestoreWait:
        if (!frame.have || !size_settled(frame.width, frame.height)) {
            return;
        }
        c.scaleChanged = false;  // already restored, nothing more to undo
        finish_capture("");
        return;
    }
}

// Game thread, once per frame at the scene stage.
void on_scene_after_opaque(ModContext*, const GfxStageContext* stageCtx, void*) {
    if (g_cap.step == Step::Idle) {
        return;
    }
    if (stageCtx == nullptr || stageCtx->struct_size < sizeof(GfxStageContext)) {
        return;
    }
    Frame frame;
    if (step_needs_resolve(g_cap.step)) {
        GfxResolveDesc desc = GFX_RESOLVE_DESC_INIT;
        desc.color = true;
        desc.depth = g_cap.step == Step::BaseArm || g_cap.step == Step::BaseCopy;
        const bool wantNormal = g_cap.step == Step::BaseArm || g_cap.step == Step::BaseCopy;
        gfx_compat::request_normal(desc, wantNormal);
        GfxResolvedTargets targets = GFX_RESOLVED_TARGETS_INIT;
        if (svc_gfx->resolve_pass(mod_ctx, &desc, &targets) == MOD_OK && targets.color != nullptr) {
            frame.have = true;
            frame.width = targets.width;
            frame.height = targets.height;
            frame.colorFormat = targets.color_format;
            frame.colorTexture = targets.colorTexture;
            frame.depthTexture = desc.depth ? targets.depthTexture : nullptr;
            frame.normalView = gfx_compat::resolved_normal(targets);
            frame.normalTexture = wantNormal ? targets.normalTexture : nullptr;
        }
    }
    tick(frame);
}

// ---------------------------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------------------------

void add_control(UiElementHandle pane, const UiControlDesc& desc) {
    svc_ui->pane_add_control(mod_ctx, pane, &desc, nullptr);
}

void add_toggle(UiElementHandle pane, const char* label, ConfigVarHandle cvar, const char* help) {
    UiControlDesc control = UI_CONTROL_DESC_INIT;
    control.kind = UI_CONTROL_TOGGLE;
    control.label = label;
    control.help_rml = help;
    control.binding = UI_BINDING_CONFIG_VAR;
    control.config_var = cvar;
    add_control(pane, control);
}

void add_number(UiElementHandle pane, const char* label, ConfigVarHandle cvar, const char* help,
    int64_t min, int64_t max, int64_t step, const char* suffix) {
    UiControlDesc control = UI_CONTROL_DESC_INIT;
    control.kind = UI_CONTROL_NUMBER;
    control.label = label;
    control.help_rml = help;
    control.binding = UI_BINDING_CONFIG_VAR;
    control.config_var = cvar;
    control.min = min;
    control.max = max;
    control.step = step;
    control.suffix = suffix;
    add_control(pane, control);
}

void add_button(UiElementHandle pane, const char* label, const char* help, UiPressedFn fn) {
    UiControlDesc control = UI_CONTROL_DESC_INIT;
    control.kind = UI_CONTROL_BUTTON;
    control.label = label;
    control.help_rml = help;
    control.on_pressed = fn;
    add_control(pane, control);
}

void on_capture_pressed(ModContext*, void*) {
    start_capture();
}

void on_cancel_pressed(ModContext*, void*) {
    cancel_capture();
}

ModResult build_capture_tab(
    ModContext*, UiWindowHandle, UiElementHandle left, UiElementHandle right, void*, ModError*) {
    (void)right;

    svc_ui->pane_add_section(mod_ctx, left, "Capture");
    add_button(left, "Capture",
        "Freezes the game (it keeps drawing but nothing moves), saves the scene's colour, depth and "
        "normals, then draws the same frame much larger and averages it down into a ground-truth "
        "image. Everything is put back afterwards.<br/><br/>"
        "<b>Turn SMAA and VBAO off first</b>, or their effect can end up in the capture. Choose the "
        "framing before you press the button.",
        on_capture_pressed);
    add_button(left, "Cancel and restore",
        "Stops a capture in progress and gives the game its resolution and speed back. A capture "
        "also restores everything by itself if it fails or takes too long.",
        on_cancel_pressed);

    svc_ui->pane_add_section(mod_ctx, left, "Image");
    static const char* kResolutionOptions[] = {"Auto", "720p", "1080p", "1440p", "4K"};
    {
        UiControlDesc control = UI_CONTROL_DESC_INIT;
        control.kind = UI_CONTROL_SELECT;
        control.label = "Resolution";
        control.help_rml =
            "The size of the saved image. <b>Auto</b> is your display's own resolution. The others set "
            "the image height to 720, 1080, 1440 or 2160 pixels, and the width follows the shape of "
            "your window, so an ultrawide window gives a wide image. The game's own resolution "
            "setting is put back afterwards.";
        control.binding = UI_BINDING_CONFIG_VAR;
        control.config_var = g_cvarResolution;
        control.options = kResolutionOptions;
        control.option_count = 5;
        add_control(left, control);
    }
    add_number(left, "Countdown", g_cvarCountdown,
        "Seconds to wait after you press Capture before the game freezes, so you can close the "
        "menu. 0 captures right away.",
        0, 30, 1, " s");

    svc_ui->pane_add_section(mod_ctx, left, "Ground truth");
    add_toggle(left, "Ground Truth", g_cvarGroundTruth,
        "<b>On:</b> after the normal capture, also render the same frame at several times the "
        "resolution and average it down into a clean reference image (capNNN-truth.png). "
        "<b>Off:</b> only the normal capture, which is quicker and a good first test.");
    add_number(left, "Max Multiplier", g_cvarMaxMultiplier,
        "The most times larger, in each direction, the reference render may be. 8 means 8 times the "
        "width and height, so 64 samples per pixel. The tool uses the biggest whole number up to this "
        "that your GPU can handle.",
        2, 16, 1, "x");
    add_number(left, "Max Megapixels", g_cvarMaxMegapixels,
        "A memory safety limit for the large render, in millions of pixels. Lower it if capturing "
        "ever stutters or crashes the game. A higher number allows a bigger multiplier.",
        8, 2000, 8, " MP");
    add_toggle(left, "Keep Full Frame", g_cvarKeepFullFrame,
        "Also save the large render itself (capNNN-Nx.png, where N is the multiplier used) before it "
        "is averaged. It is a very large file. Only needed to check the averaging.");

    svc_ui->pane_add_section(mod_ctx, left, "After the capture");
    add_number(left, "Restore Scale", g_cvarRestoreScale,
        "The game's Internal Resolution setting to go back to afterwards. 0 is Auto, which is what "
        "most people use. Change it only if you normally play at a fixed internal resolution.",
        0, 12, 1, nullptr);

    const fs::path dir = capture_folder();
    const std::string where = dir.empty() ? "Captures are saved in the mod's data folder." :
                                            "Captures are saved to: " + path_utf8(dir);
    svc_ui->pane_add_text(mod_ctx, left, where.c_str(), nullptr);
    return MOD_OK;
}

void on_window_closed(ModContext*, UiWindowHandle, void*) {
    g_window = 0;
}

void on_open_window(ModContext*, void*) {
    if (g_window != 0) {
        return;
    }
    UiTabDesc tabs[1] = {UI_TAB_DESC_INIT};
    tabs[0].title = "Capture";
    tabs[0].build = build_capture_tab;
    UiWindowDesc desc = UI_WINDOW_DESC_INIT;
    desc.tabs = tabs;
    desc.tab_count = 1;
    desc.on_closed = on_window_closed;
    if (svc_ui->window_push(mod_ctx, &desc, &g_window) != MOD_OK) {
        log_now(2, "failed to open the capture window");
    }
}

ModResult build_panel(ModContext*, UiElementHandle panel, void*, ModError*) {
    UiControlDesc control = UI_CONTROL_DESC_INIT;
    control.kind = UI_CONTROL_BUTTON;
    control.label = "Open Capture Tool";
    control.on_pressed = on_open_window;
    add_control(panel, control);
    return MOD_OK;
}

ModResult register_bool_option(const char* name, bool defaultValue, ConfigVarHandle& out, ModError* error) {
    ConfigVarDesc desc = CONFIG_VAR_DESC_INIT;
    desc.name = name;
    desc.type = CONFIG_VAR_BOOL;
    desc.default_bool = defaultValue;
    if (svc_config->register_var(mod_ctx, &desc, &out) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register a capture option");
    }
    return MOD_OK;
}

ModResult register_int_option(const char* name, int64_t defaultValue, ConfigVarHandle& out, ModError* error) {
    ConfigVarDesc desc = CONFIG_VAR_DESC_INIT;
    desc.name = name;
    desc.type = CONFIG_VAR_INT;
    desc.default_int = defaultValue;
    if (svc_config->register_var(mod_ctx, &desc, &out) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register a capture option");
    }
    return MOD_OK;
}

}  // namespace

extern "C" {

MOD_EXPORT ModResult mod_initialize(ModError* error) {
    if (register_int_option("resolution", 0, g_cvarResolution, error) != MOD_OK ||
        register_int_option("countdownSeconds", 3, g_cvarCountdown, error) != MOD_OK ||
        register_bool_option("groundTruth", true, g_cvarGroundTruth, error) != MOD_OK ||
        register_int_option("maxMultiplier", 8, g_cvarMaxMultiplier, error) != MOD_OK ||
        register_int_option("maxMegapixels", 128, g_cvarMaxMegapixels, error) != MOD_OK ||
        register_bool_option("keepFullFrame", false, g_cvarKeepFullFrame, error) != MOD_OK ||
        register_int_option("restoreScale", 0, g_cvarRestoreScale, error) != MOD_OK) {
        return MOD_ERROR;
    }

    GfxDeviceInfo info = GFX_DEVICE_INFO_INIT;
    if (svc_gfx->get_device_info(mod_ctx, &info) != MOD_OK || info.device == nullptr) {
        return mods::set_error(error, MOD_ERROR, "failed to query the GPU device");
    }
    g_device = info.device;

    GfxComputeTypeDesc computeDesc = GFX_COMPUTE_TYPE_DESC_INIT;
    computeDesc.label = "capture copy";
    computeDesc.callback = on_capture_compute;
    if (svc_gfx->register_compute_type(mod_ctx, &computeDesc, &g_computeType) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register the capture compute type");
    }
    GfxStageHookDesc stageDesc = GFX_STAGE_HOOK_DESC_INIT;
    stageDesc.callback = on_scene_after_opaque;
    if (svc_gfx->register_stage_hook(mod_ctx, GFX_STAGE_SCENE_AFTER_OPAQUE, &stageDesc, &g_stageHook) != MOD_OK) {
        return mods::set_error(error, MOD_ERROR, "failed to register the capture stage hook");
    }

    UiModsPanelDesc panelDesc = UI_MODS_PANEL_DESC_INIT;
    panelDesc.build = build_panel;
    svc_ui->register_mods_panel(mod_ctx, &panelDesc);

    g_worker.start();
    log_now(0, std::string("capture tool ") + kModVersion + " ready (development only)");
    return MOD_OK;
}

MOD_EXPORT ModResult mod_update(ModError*) {
    drain_log();
    service_pending_planes();
    if (g_cap.step != Step::Idle && g_cap.step != Step::Countdown) {
        // The scene stage hook only runs while a world scene is being drawn. If it stops (a menu,
        // a cutscene screen), give the game its settings back instead of waiting forever.
        if (++g_cap.updateFramesSinceTick > kWatchdogUpdates) {
            abort_capture("the scene stopped being drawn, so the capture could not continue");
        }
    }
    return MOD_OK;
}

MOD_EXPORT ModResult mod_shutdown(ModError*) {
    if (g_cap.step != Step::Idle) {
        restore_game_state();
        g_cap.step = Step::Idle;
    }
    g_worker.stop();
    drain_log();
    release_cap_planes();
    // Give any map still in flight a moment to call back before the planes it writes into go away.
    for (int i = 0; i < 200 && !g_pendingPlanes.empty(); ++i) {
        service_pending_planes();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!g_pendingPlanes.empty()) {
        // A callback never came. Leaking the plane is safer than freeing memory it may still write.
        for (auto& plane : g_pendingPlanes) {
            (void)plane.release();
        }
        g_pendingPlanes.clear();
    } else {
        g_mapTargets.clear();
    }
    g_report.reset();

    g_cvarResolution = g_cvarCountdown = g_cvarGroundTruth = g_cvarMaxMultiplier = 0;
    g_cvarMaxMegapixels = g_cvarKeepFullFrame = g_cvarRestoreScale = 0;
    g_computeType = 0;
    g_stageHook = 0;
    g_window = 0;
    g_device = nullptr;
    return MOD_OK;
}

}  // extern "C"
