// Minimal lossless PNG encoder with its own deflate, because mods have no compression library.
//
// Row filters (None/Sub/Up/Average/Paeth, chosen per row by the usual minimum-sum heuristic), then
// LZ77 with hash chains and one fixed-Huffman block. If that does not beat plain stored blocks the
// stored form is used, so the output is never meaningfully larger than the input.
//
// No game, GPU or service code in here, so it can be tested on its own (tools/ has the test).

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace capture {

// `pixels` is `width * height * channels` bytes, tightly packed, top row first. channels is 3 (RGB)
// or 4 (RGBA), 8 bits per channel.
std::vector<uint8_t> encode_png(
    const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t channels);

}  // namespace capture
