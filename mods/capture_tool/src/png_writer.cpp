#include "png_writer.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>

namespace capture {
namespace {

// ---- checksums ------------------------------------------------------------------------------

const std::array<uint32_t, 256>& crc_table() {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t n = 0; n < 256; ++n) {
            uint32_t c = n;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[n] = c;
        }
        return t;
    }();
    return table;
}

uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t size) {
    const auto& table = crc_table();
    crc = ~crc;
    for (size_t i = 0; i < size; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return ~crc;
}

uint32_t adler32(const uint8_t* data, size_t size) {
    uint32_t a = 1, b = 0;
    constexpr uint32_t kMod = 65521;
    while (size > 0) {
        const size_t chunk = std::min<size_t>(size, 5552);  // the most that cannot overflow b
        for (size_t i = 0; i < chunk; ++i) {
            a += data[i];
            b += a;
        }
        a %= kMod;
        b %= kMod;
        data += chunk;
        size -= chunk;
    }
    return (b << 16) | a;
}

void put_u32_be(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v >> 24));
    out.push_back(static_cast<uint8_t>(v >> 16));
    out.push_back(static_cast<uint8_t>(v >> 8));
    out.push_back(static_cast<uint8_t>(v));
}

void put_chunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t size) {
    put_u32_be(out, static_cast<uint32_t>(size));
    const size_t typeAt = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data, data + size);
    put_u32_be(out, crc32_update(0, out.data() + typeAt, size + 4));
}

// ---- deflate --------------------------------------------------------------------------------

struct BitWriter {
    std::vector<uint8_t>& out;
    uint64_t acc = 0;
    int bits = 0;
    explicit BitWriter(std::vector<uint8_t>& o) : out(o) {}
    // Appends `count` bits, least significant first (the deflate bit order).
    void put(uint32_t value, int count) {
        acc |= static_cast<uint64_t>(value) << bits;
        bits += count;
        while (bits >= 8) {
            out.push_back(static_cast<uint8_t>(acc));
            acc >>= 8;
            bits -= 8;
        }
    }
    // Huffman codes are written most significant bit first.
    void put_code(uint32_t code, int length) {
        uint32_t reversed = 0;
        for (int i = 0; i < length; ++i) {
            reversed |= ((code >> i) & 1u) << (length - 1 - i);
        }
        put(reversed, length);
    }
    void flush() {
        if (bits > 0) {
            out.push_back(static_cast<uint8_t>(acc));
            acc = 0;
            bits = 0;
        }
    }
};

// Fixed Huffman code for a literal/length symbol (RFC 1951 3.2.6).
inline void put_literal_length(BitWriter& bw, uint32_t symbol) {
    if (symbol < 144) {
        bw.put_code(0x30 + symbol, 8);
    } else if (symbol < 256) {
        bw.put_code(0x190 + (symbol - 144), 9);
    } else if (symbol < 280) {
        bw.put_code(symbol - 256, 7);
    } else {
        bw.put_code(0xC0 + (symbol - 280), 8);
    }
}

constexpr uint16_t kLengthBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35,
    43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr uint8_t kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4,
    4, 4, 4, 5, 5, 5, 5, 0};
constexpr uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257,
    385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9,
    10, 10, 11, 11, 12, 12, 13, 13};

inline void put_match(BitWriter& bw, uint32_t length, uint32_t distance) {
    uint32_t li = 28;
    while (kLengthBase[li] > length) {
        --li;
    }
    put_literal_length(bw, 257 + li);
    if (kLengthExtra[li] != 0) {
        bw.put(length - kLengthBase[li], kLengthExtra[li]);
    }
    uint32_t di = 29;
    while (kDistBase[di] > distance) {
        --di;
    }
    bw.put_code(di, 5);  // fixed distance codes are 5 bits
    if (kDistExtra[di] != 0) {
        bw.put(distance - kDistBase[di], kDistExtra[di]);
    }
}

// zlib stream: header, one fixed-Huffman deflate block, Adler-32.
std::vector<uint8_t> zlib_fixed(const uint8_t* data, size_t size) {
    constexpr uint32_t kWindow = 32768;
    constexpr uint32_t kHashBits = 15;
    constexpr uint32_t kMaxChain = 24;
    constexpr uint32_t kMinMatch = 4;
    constexpr uint32_t kMaxMatch = 258;

    std::vector<uint8_t> out;
    out.reserve(size / 3 + 64);
    out.push_back(0x78);
    out.push_back(0x01);  // (0x78 * 256 + 0x01) % 31 == 0
    BitWriter bw(out);
    bw.put(1, 1);  // BFINAL
    bw.put(1, 2);  // BTYPE = fixed Huffman

    std::vector<int32_t> head(1u << kHashBits, -1);
    std::vector<int32_t> prev(kWindow, -1);
    const auto hash = [&](size_t i) {
        uint32_t v;
        std::memcpy(&v, data + i, 4);
        return (v * 2654435761u) >> (32 - kHashBits);
    };
    const auto insert = [&](size_t i) {
        const uint32_t h = hash(i);
        prev[i & (kWindow - 1)] = head[h];
        head[h] = static_cast<int32_t>(i);
    };

    size_t i = 0;
    while (i < size) {
        uint32_t bestLen = 0, bestDist = 0;
        if (i + kMinMatch <= size && i + 4 <= size) {
            const uint32_t limit = static_cast<uint32_t>(std::min<size_t>(kMaxMatch, size - i));
            int32_t candidate = head[hash(i)];
            uint32_t chain = kMaxChain;
            while (candidate >= 0 && chain-- > 0) {
                const size_t dist = i - static_cast<size_t>(candidate);
                if (dist == 0 || dist > kWindow) {
                    break;
                }
                if (data[candidate + bestLen] == data[i + bestLen] || bestLen == 0) {
                    uint32_t len = 0;
                    while (len < limit && data[candidate + len] == data[i + len]) {
                        ++len;
                    }
                    if (len > bestLen) {
                        bestLen = len;
                        bestDist = static_cast<uint32_t>(dist);
                        if (len >= limit) {
                            break;
                        }
                    }
                }
                const int32_t next = prev[static_cast<size_t>(candidate) & (kWindow - 1)];
                if (next >= candidate) {
                    break;  // the ring slot was overwritten by a newer position
                }
                candidate = next;
            }
        }
        if (bestLen >= kMinMatch) {
            put_match(bw, bestLen, bestDist);
            const size_t end = i + bestLen;
            for (; i < end; ++i) {
                if (i + 4 <= size) {
                    insert(i);
                }
            }
        } else {
            put_literal_length(bw, data[i]);
            if (i + 4 <= size) {
                insert(i);
            }
            ++i;
        }
    }
    put_literal_length(bw, 256);  // end of block
    bw.flush();
    put_u32_be(out, adler32(data, size));
    return out;
}

// zlib stream made of stored blocks only.
std::vector<uint8_t> zlib_stored(const uint8_t* data, size_t size) {
    std::vector<uint8_t> out;
    out.reserve(size + size / 65535 * 5 + 16);
    out.push_back(0x78);
    out.push_back(0x01);
    size_t pos = 0;
    do {
        const size_t chunk = std::min<size_t>(size - pos, 65535);
        const bool last = pos + chunk >= size;
        out.push_back(last ? 1 : 0);
        out.push_back(static_cast<uint8_t>(chunk));
        out.push_back(static_cast<uint8_t>(chunk >> 8));
        out.push_back(static_cast<uint8_t>(~chunk));
        out.push_back(static_cast<uint8_t>((~chunk) >> 8));
        out.insert(out.end(), data + pos, data + pos + chunk);
        pos += chunk;
    } while (pos < size);
    put_u32_be(out, adler32(data, size));
    return out;
}

// ---- PNG row filters -------------------------------------------------------------------------

inline uint8_t paeth(uint8_t a, uint8_t b, uint8_t c) {
    const int p = int(a) + int(b) - int(c);
    const int pa = std::abs(p - int(a)), pb = std::abs(p - int(b)), pc = std::abs(p - int(c));
    if (pa <= pb && pa <= pc) {
        return a;
    }
    return pb <= pc ? b : c;
}

}  // namespace

std::vector<uint8_t> encode_png(
    const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t channels) {
    const size_t rowBytes = static_cast<size_t>(width) * channels;
    std::vector<uint8_t> filtered(static_cast<size_t>(height) * (rowBytes + 1));
    std::vector<uint8_t> trial[5];
    for (auto& t : trial) {
        t.resize(rowBytes);
    }
    const std::vector<uint8_t> zeroRow(rowBytes, 0);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* row = pixels + y * rowBytes;
        const uint8_t* up = y > 0 ? row - rowBytes : zeroRow.data();
        for (size_t x = 0; x < rowBytes; ++x) {
            const uint8_t left = x >= channels ? row[x - channels] : 0;
            const uint8_t upLeft = x >= channels ? up[x - channels] : 0;
            trial[0][x] = row[x];
            trial[1][x] = static_cast<uint8_t>(row[x] - left);
            trial[2][x] = static_cast<uint8_t>(row[x] - up[x]);
            trial[3][x] = static_cast<uint8_t>(row[x] - ((int(left) + int(up[x])) >> 1));
            trial[4][x] = static_cast<uint8_t>(row[x] - paeth(left, up[x], upLeft));
        }
        int best = 0;
        uint64_t bestScore = ~0ull;
        for (int f = 0; f < 5; ++f) {
            uint64_t score = 0;
            for (size_t x = 0; x < rowBytes; ++x) {
                const int v = static_cast<int8_t>(trial[f][x]);
                score += static_cast<uint64_t>(v < 0 ? -v : v);
            }
            if (score < bestScore) {
                bestScore = score;
                best = f;
            }
        }
        uint8_t* dst = filtered.data() + y * (rowBytes + 1);
        dst[0] = static_cast<uint8_t>(best);
        std::memcpy(dst + 1, trial[best].data(), rowBytes);
    }

    std::vector<uint8_t> idat = zlib_fixed(filtered.data(), filtered.size());
    if (idat.size() >= filtered.size()) {
        idat = zlib_stored(filtered.data(), filtered.size());
    }

    std::vector<uint8_t> png;
    png.reserve(idat.size() + 128);
    static const uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    png.insert(png.end(), kSignature, kSignature + 8);
    uint8_t ihdr[13];
    ihdr[0] = static_cast<uint8_t>(width >> 24);
    ihdr[1] = static_cast<uint8_t>(width >> 16);
    ihdr[2] = static_cast<uint8_t>(width >> 8);
    ihdr[3] = static_cast<uint8_t>(width);
    ihdr[4] = static_cast<uint8_t>(height >> 24);
    ihdr[5] = static_cast<uint8_t>(height >> 16);
    ihdr[6] = static_cast<uint8_t>(height >> 8);
    ihdr[7] = static_cast<uint8_t>(height);
    ihdr[8] = 8;                                     // bit depth
    ihdr[9] = channels == 4 ? 6 : 2;                 // RGBA or RGB
    ihdr[10] = 0;                                    // deflate
    ihdr[11] = 0;                                    // adaptive filtering
    ihdr[12] = 0;                                    // no interlace
    put_chunk(png, "IHDR", ihdr, sizeof(ihdr));
    put_chunk(png, "IDAT", idat.data(), idat.size());
    put_chunk(png, "IEND", nullptr, 0);
    return png;
}

}  // namespace capture
