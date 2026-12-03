// Checks the plain computation in capture_logic.hpp: capture numbering, multiplier choice and the
// box average. Not built by CMake:
//   g++ -O2 -std=c++20 -I../src logic_test.cpp -o logic_test && ./logic_test
#include "capture_logic.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>

static int g_failed = 0;
#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            std::printf("FAIL line %d: %s\n", __LINE__, #cond);                       \
            ++g_failed;                                                               \
        }                                                                             \
    } while (0)

static void touch(const std::filesystem::path& p) { std::ofstream(p).put('x'); }

int main() {
    namespace fs = std::filesystem;
    // --- numbering ---
    const fs::path dir = fs::temp_directory_path() / "capture_logic_test";
    fs::remove_all(dir);
    fs::create_directories(dir);
    CHECK(capture::highest_capture_number(dir) == 0);
    touch(dir / "cap001-color.png");
    touch(dir / "cap003-info.json");
    touch(dir / "cap002-truth.png");
    touch(dir / "capture.txt");     // not ours
    touch(dir / "cap-color.png");   // no number
    touch(dir / "cap77.txt");       // number but no dash
    touch(dir / "notes-cap900-x");  // does not start with cap
    CHECK(capture::highest_capture_number(dir) == 3);
    touch(dir / "cap1000-info.json");
    CHECK(capture::highest_capture_number(dir) == 1000);
    CHECK(capture::capture_prefix(1) == "cap001");
    CHECK(capture::capture_prefix(42) == "cap042");
    CHECK(capture::capture_prefix(999) == "cap999");
    CHECK(capture::capture_prefix(1000) == "cap1000");
    fs::remove_all(dir);
    CHECK(capture::highest_capture_number(dir) == 0);  // missing folder

    // --- multiplier: 16384 texture limit, 128 megapixel budget, the ultrawide sizes ---
    CHECK(capture::pick_multiplier(8, 1720, 720, 16384, 128) == 8);    // 13760x5760
    CHECK(capture::pick_multiplier(16, 1720, 720, 16384, 128) == 9);   // 15480x6480
    CHECK(capture::pick_multiplier(8, 2580, 1080, 16384, 128) == 6);   // 15480x6480; 7x is 18060 wide
    CHECK(capture::pick_multiplier(8, 3440, 1440, 16384, 128) == 4);   // 13760x5760; 5x is 17200 wide
    CHECK(capture::pick_multiplier(8, 5160, 2160, 16384, 128) == 3);   // 15480x6480
    CHECK(capture::pick_multiplier(4, 1720, 720, 16384, 128) == 4);    // the cap wins
    CHECK(capture::pick_multiplier(8, 1720, 720, 16384, 50) == 6);     // budget: 8x=79MP, 7x=61MP, 6x=45MP
    CHECK(capture::pick_multiplier(8, 1720, 720, 8192, 128) == 4);     // an 8192 limit: 4x is 6880 wide, 5x 8600
    CHECK(capture::pick_multiplier(8, 9000, 9000, 16384, 128) == 0);   // nothing fits
    CHECK(capture::pick_multiplier(1, 100, 100, 16384, 128) == 0);     // below 2 is never chosen

    // --- box average ---
    // 4x2 big image, k=2 -> 2x1. BGRA bytes. Block 1: (0,0,0,1)/4, block 2: (255 x4).
    {
        const uint8_t big[4 * 2 * 4] = {
            // row 0: px0 px1 px2 px3 (B,G,R,A)
            0, 0, 0, 255,  1, 1, 1, 255,   255, 200, 100, 255,  255, 200, 100, 255,
            // row 1
            0, 0, 0, 255,  0, 0, 0, 255,   255, 200, 100, 255,  255, 200, 100, 255,
        };
        const auto out = capture::box_average_rgb(big, 4, 2, 1, 2, capture::ColorLayout::Bgra);
        CHECK(out.size() == 6);
        CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0);       // (0+1+0+0)/4 = 0.25 -> 0
        CHECK(out[3] == 100 && out[4] == 200 && out[5] == 255);  // BGRA -> RGB swap, uniform block
    }
    // Rounding: sum 2 over 4 samples is 0.5, which rounds up to 1; 0.75 -> 1; 0.25 -> 0.
    {
        const uint8_t a[16] = {1, 1, 1, 0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};  // RGBA: two ones
        const uint8_t b[16] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0};  // three ones in R
        const uint8_t c[16] = {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};  // one
        CHECK(capture::box_average_rgb(a, 2, 1, 1, 2, capture::ColorLayout::Rgba)[0] == 1);
        CHECK(capture::box_average_rgb(b, 2, 1, 1, 2, capture::ColorLayout::Rgba)[0] == 1);
        CHECK(capture::box_average_rgb(c, 2, 1, 1, 2, capture::ColorLayout::Rgba)[0] == 0);
    }
    // A random image against a direct per-pixel computation, odd and even k.
    for (const uint32_t k : {2u, 3u, 5u, 8u}) {
        const uint32_t w = 7, h = 5, bigW = w * k, bigH = h * k;
        std::vector<uint8_t> big(static_cast<size_t>(bigW) * bigH * 4);
        uint32_t seed = 99 + k;
        for (auto& v : big) { seed = seed * 1664525u + 1013904223u; v = uint8_t(seed >> 24); }
        const auto out = capture::box_average_rgb(big.data(), bigW, w, h, k, capture::ColorLayout::Rgba);
        bool same = true;
        for (uint32_t y = 0; y < h && same; ++y) {
            for (uint32_t x = 0; x < w && same; ++x) {
                for (int c = 0; c < 3; ++c) {
                    uint64_t sum = 0;
                    for (uint32_t sy = 0; sy < k; ++sy)
                        for (uint32_t sx = 0; sx < k; ++sx)
                            sum += big[((y * k + sy) * bigW + x * k + sx) * 4 + c];
                    const uint32_t expect = uint32_t((sum * 2 + k * k) / (2ull * k * k));  // round half up
                    if (out[(y * w + x) * 3 + c] != expect) same = false;
                }
            }
        }
        CHECK(same);
    }
    // to_rgb swizzle
    {
        const uint8_t px[8] = {10, 20, 30, 255, 1, 2, 3, 255};  // BGRA: B=10 G=20 R=30
        const auto rgb = capture::to_rgb(px, 2, 1, capture::ColorLayout::Bgra);
        CHECK(rgb[0] == 30 && rgb[1] == 20 && rgb[2] == 10 && rgb[3] == 3 && rgb[4] == 2 && rgb[5] == 1);
    }
    std::printf(g_failed ? "%d FAILED\n" : "all ok\n", g_failed);
    return g_failed ? 1 : 0;
}
