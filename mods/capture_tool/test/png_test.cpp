// Writes a few test images through capture::encode_png, plus the raw pixels they came from, for
// png_verify.js to decode and compare. Not built by CMake:
//   g++ -O2 -std=c++20 -I../src png_test.cpp ../src/png_writer.cpp -o png_test && ./png_test <out-dir>
//   node png_verify.js <out-dir>
#include "png_writer.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

static void write_file(const std::string& path, const void* data, size_t size) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) { std::perror(path.c_str()); std::exit(1); }
    std::fwrite(data, 1, size, f);
    std::fclose(f);
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: png_test <out-dir>\n"); return 2; }
    const std::string dir = argv[1];
    struct Case { const char* name; uint32_t w, h, ch; int kind; };
    const Case cases[] = {
        {"flat", 257, 129, 3, 0},       // one colour: long matches
        {"gradient", 640, 360, 4, 1},   // smooth ramps: the filters matter
        {"noise", 301, 203, 4, 2},      // incompressible: must fall back to stored blocks
        {"scene", 1720, 720, 3, 3},     // flat regions plus hard edges, like a render
        {"tiny", 1, 1, 3, 1},
        {"onerow", 1000, 1, 4, 3},
    };
    uint32_t seed = 12345;
    const auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    for (const auto& c : cases) {
        std::vector<uint8_t> px(size_t(c.w) * c.h * c.ch);
        for (uint32_t y = 0; y < c.h; ++y) {
            for (uint32_t x = 0; x < c.w; ++x) {
                for (uint32_t k = 0; k < c.ch; ++k) {
                    uint8_t v = 0;
                    switch (c.kind) {
                    case 0: v = uint8_t(40 + 50 * k); break;
                    case 1: v = uint8_t((x * 255 / (c.w > 1 ? c.w - 1 : 1) + y + 37 * k) & 255); break;
                    case 2: v = uint8_t(rnd()); break;
                    default: {
                        const bool bar = ((x / 37) + (y / 29)) % 5 == 0;
                        const bool diag = int(x) - int(y) * 2 > 300 && int(x) - int(y) * 2 < 306;
                        v = uint8_t(bar ? 200 - 20 * k : (diag ? 255 : 70 + 5 * k));
                    }
                    }
                    px[(size_t(y) * c.w + x) * c.ch + k] = v;
                }
            }
        }
        const auto t0 = std::chrono::steady_clock::now();
        const auto png = capture::encode_png(px.data(), c.w, c.h, c.ch);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        write_file(dir + "/" + c.name + ".png", png.data(), png.size());
        write_file(dir + "/" + c.name + ".raw", px.data(), px.size());
        std::printf("%-9s %5ux%-5u ch%u  raw %9zu  png %9zu  (%.1f%%)  %.0f ms\n", c.name, c.w, c.h, c.ch,
            px.size(), png.size(), 100.0 * png.size() / px.size(), ms);
    }
    return 0;
}
