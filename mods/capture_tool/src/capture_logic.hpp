// The parts of the capture tool that are plain computation, kept free of game, GPU and service code
// so test/logic_test.cpp can check them on their own.

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace capture {

enum class ColorLayout { Unsupported, Rgba, Bgra };

// "cap001", "cap042", "cap1000": three digits, more when needed.
inline std::string capture_prefix(uint32_t number) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "cap%03u", number);
    return buf;
}

// The highest N among entries named cap<N>-... in the folder, or 0. Anything else is ignored.
inline uint32_t highest_capture_number(const std::filesystem::path& dir) {
    uint32_t highest = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const auto u8 = entry.path().filename().u8string();
        const std::string name(reinterpret_cast<const char*>(u8.data()), u8.size());
        if (name.size() < 5 || name.compare(0, 3, "cap") != 0) {
            continue;
        }
        size_t i = 3;
        uint64_t number = 0;
        while (i < name.size() && name[i] >= '0' && name[i] <= '9' && number < 100000000ull) {
            number = number * 10 + static_cast<uint64_t>(name[i] - '0');
            ++i;
        }
        if (i > 3 && i < name.size() && name[i] == '-') {
            highest = std::max<uint32_t>(highest, static_cast<uint32_t>(number));
        }
    }
    return highest;
}

// The largest whole multiplier from `start` down to 2 such that the enlarged frame fits the GPU's
// texture limit on each axis and the pixel budget overall. 0 if none does.
inline uint32_t pick_multiplier(uint32_t start, uint32_t baseW, uint32_t baseH, uint32_t maxTexture,
    uint32_t maxMegapixels) {
    for (uint32_t k = std::min<uint32_t>(start, 64); k >= 2; --k) {
        const uint64_t w = static_cast<uint64_t>(baseW) * k;
        const uint64_t h = static_cast<uint64_t>(baseH) * k;
        if (w > maxTexture || h > maxTexture) {
            continue;
        }
        if (w * h > static_cast<uint64_t>(maxMegapixels) * 1000000ull) {
            continue;
        }
        return k;
    }
    return 0;
}

// Tightly packed 4-byte pixels (as read back) to RGB, same top-to-bottom order.
inline std::vector<uint8_t> to_rgb(const uint8_t* src, uint32_t w, uint32_t h, ColorLayout layout) {
    std::vector<uint8_t> out(static_cast<size_t>(w) * h * 3);
    const size_t count = static_cast<size_t>(w) * h;
    const int r = layout == ColorLayout::Bgra ? 2 : 0;
    const int b = layout == ColorLayout::Bgra ? 0 : 2;
    for (size_t i = 0; i < count; ++i) {
        out[i * 3 + 0] = src[i * 4 + r];
        out[i * 3 + 1] = src[i * 4 + 1];
        out[i * 3 + 2] = src[i * 4 + b];
    }
    return out;
}

// The ground truth: every k x k block of the large frame is averaged into one output pixel. Values
// are averaged as stored (gamma encoded), the space the game and SMAA blend in. The sum is exact in
// integers and rounded once, to nearest.
inline std::vector<uint8_t> box_average_rgb(const uint8_t* big, uint32_t bigW, uint32_t w, uint32_t h,
    uint32_t k, ColorLayout layout) {
    std::vector<uint8_t> out(static_cast<size_t>(w) * h * 3);
    const int r = layout == ColorLayout::Bgra ? 2 : 0;
    const int b = layout == ColorLayout::Bgra ? 0 : 2;
    const uint32_t samples = k * k;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t sum[3] = {0, 0, 0};
            for (uint32_t sy = 0; sy < k; ++sy) {
                const uint8_t* row = big + (static_cast<size_t>(y * k + sy) * bigW + x * k) * 4;
                for (uint32_t sx = 0; sx < k; ++sx) {
                    sum[0] += row[sx * 4 + r];
                    sum[1] += row[sx * 4 + 1];
                    sum[2] += row[sx * 4 + b];
                }
            }
            uint8_t* dst = out.data() + (static_cast<size_t>(y) * w + x) * 3;
            dst[0] = static_cast<uint8_t>((sum[0] + samples / 2) / samples);
            dst[1] = static_cast<uint8_t>((sum[1] + samples / 2) / samples);
            dst[2] = static_cast<uint8_t>((sum[2] + samples / 2) / samples);
        }
    }
    return out;
}

}  // namespace capture
