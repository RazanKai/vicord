#include "icons.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

namespace vicord {

namespace {

inline uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}
inline void put_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v >> 24));
    out.push_back(static_cast<uint8_t>(v >> 16));
    out.push_back(static_cast<uint8_t>(v >> 8));
    out.push_back(static_cast<uint8_t>(v));
}
inline void put_le16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>(v >> 8));
}

// ---------------------------------------------------------------------------
// DEFLATE / zlib inflate (RFC 1951 / 1950), output bounded.
// ---------------------------------------------------------------------------

struct BitReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
    uint32_t buf = 0;
    int bits = 0;

    bool need(int n) {
        while (bits < n) {
            if (pos >= size) return false;
            buf |= static_cast<uint32_t>(data[pos++]) << bits;
            bits += 8;
        }
        return true;
    }
    bool read(int n, uint32_t& out) {
        if (n == 0) {
            out = 0;
            return true;
        }
        if (!need(n)) return false;
        out = buf & ((1u << n) - 1u);
        buf >>= n;
        bits -= n;
        return true;
    }
    void align_byte() {
        buf = 0;
        bits = 0;
    }
};

struct Huffman {
    int counts[16] = {0};
    std::vector<int> symbols;

    bool build(const uint8_t* lens, int n) {
        std::memset(counts, 0, sizeof(counts));
        for (int i = 0; i < n; ++i) {
            if (lens[i] > 15) return false;
            ++counts[lens[i]];
        }
        counts[0] = 0;
        int offsets[16] = {0};
        int sum = 0;
        for (int len = 1; len <= 15; ++len) {
            offsets[len] = sum;
            sum += counts[len];
        }
        symbols.assign(static_cast<size_t>(sum), 0);
        for (int i = 0; i < n; ++i) {
            if (lens[i] != 0) symbols[static_cast<size_t>(offsets[lens[i]]++)] = i;
        }
        return true;
    }

    int decode(BitReader& r) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= 15; ++len) {
            uint32_t b = 0;
            if (!r.read(1, b)) return -1;
            code |= static_cast<int>(b);
            int count = counts[len];
            if (code - count < first) {
                size_t at = static_cast<size_t>(index + (code - first));
                if (at >= symbols.size()) return -1;
                return symbols[at];
            }
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return -1;
    }
};

void build_fixed(Huffman& lit, Huffman& dist) {
    uint8_t ll[288];
    for (int i = 0; i < 144; ++i) ll[i] = 8;
    for (int i = 144; i < 256; ++i) ll[i] = 9;
    for (int i = 256; i < 280; ++i) ll[i] = 7;
    for (int i = 280; i < 288; ++i) ll[i] = 8;
    lit.build(ll, 288);
    uint8_t dl[32];
    for (int i = 0; i < 32; ++i) dl[i] = 5;
    dist.build(dl, 32);
}

bool inflate_raw(const uint8_t* data, size_t size, size_t expected, std::vector<uint8_t>& out) {
    static const int kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11, 13, 15, 17, 19, 23, 27,
                                     31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const int kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                      2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const int kDistBase[30] = {1,    2,    3,    4,    5,    7,     9,     13,    17,    25,
                                      33,   49,   65,   97,   129,  193,   257,   385,   513,   769,
                                      1025, 1537, 2049, 3073, 4097, 6145,  8193,  12289, 16385, 24577};
    static const int kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                       6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

    BitReader r;
    r.data = data;
    r.size = size;
    out.clear();
    if (expected > 0) out.reserve(expected + 64);

    bool final_block = false;
    while (!final_block) {
        uint32_t bfinal = 0, btype = 0;
        if (!r.read(1, bfinal) || !r.read(2, btype)) return false;
        final_block = bfinal != 0;
        if (btype == 0) {
            r.align_byte();
            if (r.pos + 4 > r.size) return false;
            uint16_t len = static_cast<uint16_t>(r.data[r.pos] | (r.data[r.pos + 1] << 8));
            uint16_t nlen = static_cast<uint16_t>(r.data[r.pos + 2] | (r.data[r.pos + 3] << 8));
            r.pos += 4;
            if (static_cast<uint16_t>(len ^ 0xFFFF) != nlen) return false;
            if (r.pos + len > r.size) return false;
            out.insert(out.end(), r.data + r.pos, r.data + r.pos + len);
            r.pos += len;
        } else if (btype == 1 || btype == 2) {
            Huffman lit, dist;
            if (btype == 1) {
                build_fixed(lit, dist);
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!r.read(5, hlit) || !r.read(5, hdist) || !r.read(4, hclen)) return false;
                int nlit = static_cast<int>(hlit) + 257;
                int ndist = static_cast<int>(hdist) + 1;
                int nclen = static_cast<int>(hclen) + 4;
                if (nlit > 286 || ndist > 30) return false;
                static const int kOrder[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                               11, 4,  12, 3, 13, 2, 14, 1, 15};
                uint8_t clen[19] = {0};
                for (int i = 0; i < nclen; ++i) {
                    uint32_t v = 0;
                    if (!r.read(3, v)) return false;
                    clen[kOrder[i]] = static_cast<uint8_t>(v);
                }
                Huffman clh;
                if (!clh.build(clen, 19)) return false;
                std::vector<uint8_t> lens(static_cast<size_t>(nlit + ndist), 0);
                int i = 0;
                while (i < nlit + ndist) {
                    int sym = clh.decode(r);
                    if (sym < 0) return false;
                    if (sym < 16) {
                        lens[static_cast<size_t>(i++)] = static_cast<uint8_t>(sym);
                    } else if (sym == 16) {
                        if (i == 0) return false;
                        uint32_t rep = 0;
                        if (!r.read(2, rep)) return false;
                        uint8_t prev = lens[static_cast<size_t>(i - 1)];
                        int n = static_cast<int>(rep) + 3;
                        while (n-- > 0 && i < nlit + ndist) lens[static_cast<size_t>(i++)] = prev;
                    } else if (sym == 17) {
                        uint32_t rep = 0;
                        if (!r.read(3, rep)) return false;
                        int n = static_cast<int>(rep) + 3;
                        while (n-- > 0 && i < nlit + ndist) lens[static_cast<size_t>(i++)] = 0;
                    } else if (sym == 18) {
                        uint32_t rep = 0;
                        if (!r.read(7, rep)) return false;
                        int n = static_cast<int>(rep) + 11;
                        while (n-- > 0 && i < nlit + ndist) lens[static_cast<size_t>(i++)] = 0;
                    } else {
                        return false;
                    }
                }
                if (!lit.build(lens.data(), nlit)) return false;
                if (!dist.build(lens.data() + nlit, ndist)) return false;
            }
            while (true) {
                int sym = lit.decode(r);
                if (sym < 0) return false;
                if (sym < 256) {
                    out.push_back(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else {
                    int li = sym - 257;
                    if (li < 0 || li >= 29) return false;
                    uint32_t ex = 0;
                    if (!r.read(kLenExtra[li], ex)) return false;
                    int len = kLenBase[li] + static_cast<int>(ex);
                    int dsym = dist.decode(r);
                    if (dsym < 0 || dsym >= 30) return false;
                    uint32_t dex = 0;
                    if (!r.read(kDistExtra[dsym], dex)) return false;
                    int distance = kDistBase[dsym] + static_cast<int>(dex);
                    if (distance <= 0 || static_cast<size_t>(distance) > out.size()) return false;
                    size_t src = out.size() - static_cast<size_t>(distance);
                    for (int k = 0; k < len; ++k) out.push_back(out[src + static_cast<size_t>(k)]);
                }
                if (out.size() > 64u * 1024u * 1024u) return false;
            }
        } else {
            return false;
        }
    }
    return true;
}

bool zlib_inflate(const uint8_t* data, size_t size, size_t expected, std::vector<uint8_t>& out) {
    if (size < 6) return false;
    uint8_t cmf = data[0], flg = data[1];
    if ((cmf & 0x0F) != 8) return false;
    if (((static_cast<int>(cmf) << 8) | flg) % 31 != 0) return false;
    if (flg & 0x20) return false;  // preset dictionary unsupported
    return inflate_raw(data + 2, size - 6, expected, out);  // last 4 bytes are adler32
}

// ---------------------------------------------------------------------------
// PNG
// ---------------------------------------------------------------------------

bool read_binary(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    std::streamoff len = in.tellg();
    if (len <= 0 || len > 64 * 1024 * 1024) return false;
    in.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(len));
    in.read(reinterpret_cast<char*>(out.data()), len);
    return static_cast<bool>(in);
}

inline uint8_t paeth(uint8_t a, uint8_t b, uint8_t c) {
    int p = static_cast<int>(a) + b - c;
    int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t n = 0; n < 256; ++n) {
            uint32_t c = n;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[n] = c;
        }
        ready = true;
    }
    crc = crc ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

void put_chunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data) {
    put_be32(out, static_cast<uint32_t>(data.size()));
    std::vector<uint8_t> body;
    body.reserve(4 + data.size());
    body.insert(body.end(), type, type + 4);
    body.insert(body.end(), data.begin(), data.end());
    out.insert(out.end(), body.begin(), body.end());
    uint32_t crc = crc32_update(0, body.data(), body.size());
    put_be32(out, crc);
}

}  // namespace

bool decode_png(const uint8_t* data, size_t size, Image& out, std::string& err) {
    out = Image{};
    static const uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (size < 8 || std::memcmp(data, kSig, 8) != 0) {
        err = "not a PNG";
        return false;
    }
    int width = 0, height = 0, depth = 0, color_type = 0, interlace = 0;
    std::vector<uint8_t> palette;
    std::vector<uint8_t> trns;
    std::vector<uint8_t> idat;
    size_t pos = 8;
    bool have_ihdr = false;
    while (pos + 12 <= size) {
        uint32_t len = be32(data + pos);
        const char* type = reinterpret_cast<const char*>(data + pos + 4);
        const uint8_t* chunk = data + pos + 8;
        if (pos + 12 + len > size) {
            err = "truncated PNG chunk";
            return false;
        }
        if (std::memcmp(type, "IHDR", 4) == 0) {
            if (len < 13) {
                err = "bad IHDR";
                return false;
            }
            width = static_cast<int>(be32(chunk));
            height = static_cast<int>(be32(chunk + 4));
            depth = chunk[8];
            color_type = chunk[9];
            interlace = chunk[12];
            if (chunk[10] != 0 || chunk[11] != 0) {
                err = "unsupported PNG compression/filter";
                return false;
            }
            have_ihdr = true;
        } else if (std::memcmp(type, "PLTE", 4) == 0) {
            palette.assign(chunk, chunk + len);
        } else if (std::memcmp(type, "tRNS", 4) == 0) {
            trns.assign(chunk, chunk + len);
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            idat.insert(idat.end(), chunk, chunk + len);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + static_cast<size_t>(len);
    }
    if (!have_ihdr || width <= 0 || height <= 0 || width > 4096 || height > 4096) {
        err = "bad PNG dimensions";
        return false;
    }
    if (depth != 8 || interlace != 0) {
        err = "unsupported PNG (need 8-bit, non-interlaced)";
        return false;
    }
    int channels = 0;
    switch (color_type) {
        case 0: channels = 1; break;
        case 2: channels = 3; break;
        case 3: channels = 1; break;
        case 4: channels = 2; break;
        case 6: channels = 4; break;
        default:
            err = "unsupported PNG color type";
            return false;
    }
    if (color_type == 3 && palette.size() < 3) {
        err = "palette PNG missing PLTE";
        return false;
    }
    size_t stride = static_cast<size_t>(width) * channels;
    size_t expected = static_cast<size_t>(height) * (stride + 1);
    std::vector<uint8_t> raw;
    if (!zlib_inflate(idat.data(), idat.size(), expected, raw) || raw.size() < expected) {
        err = "PNG inflate failed";
        return false;
    }
    // Unfilter scanlines.
    std::vector<uint8_t> pixels(static_cast<size_t>(height) * stride);
    const uint8_t* prev = nullptr;
    for (int y = 0; y < height; ++y) {
        const uint8_t* src = raw.data() + static_cast<size_t>(y) * (stride + 1);
        uint8_t filter = src[0];
        const uint8_t* in = src + 1;
        uint8_t* dst = pixels.data() + static_cast<size_t>(y) * stride;
        for (size_t x = 0; x < stride; ++x) {
            int a = x >= static_cast<size_t>(channels) ? dst[x - channels] : 0;
            int b = prev ? prev[x] : 0;
            int c = (prev && x >= static_cast<size_t>(channels)) ? prev[x - channels] : 0;
            int v = in[x];
            switch (filter) {
                case 0: break;
                case 1: v += a; break;
                case 2: v += b; break;
                case 3: v += (a + b) / 2; break;
                case 4: v += paeth(static_cast<uint8_t>(a), static_cast<uint8_t>(b), static_cast<uint8_t>(c)); break;
                default:
                    err = "bad PNG filter";
                    return false;
            }
            dst[x] = static_cast<uint8_t>(v & 0xFF);
        }
        prev = dst;
    }
    out.width = width;
    out.height = height;
    out.rgba.assign(static_cast<size_t>(width) * height * 4, 0);
    for (int y = 0; y < height; ++y) {
        const uint8_t* src = pixels.data() + static_cast<size_t>(y) * stride;
        uint8_t* dst = out.rgba.data() + static_cast<size_t>(y) * width * 4;
        for (int x = 0; x < width; ++x) {
            uint8_t* p = dst + static_cast<size_t>(x) * 4;
            switch (color_type) {
                case 6:
                    std::memcpy(p, src + static_cast<size_t>(x) * 4, 4);
                    break;
                case 2:
                    p[0] = src[x * 3 + 0];
                    p[1] = src[x * 3 + 1];
                    p[2] = src[x * 3 + 2];
                    p[3] = 255;
                    break;
                case 0: {
                    uint8_t g = src[x];
                    p[0] = p[1] = p[2] = g;
                    p[3] = 255;
                    break;
                }
                case 4: {
                    uint8_t g = src[x * 2];
                    p[0] = p[1] = p[2] = g;
                    p[3] = src[x * 2 + 1];
                    break;
                }
                case 3: {
                    size_t idx = src[x];
                    size_t pal = idx * 3;
                    if (pal + 2 >= palette.size()) {
                        p[0] = p[1] = p[2] = 0;
                        p[3] = 0;
                    } else {
                        p[0] = palette[pal];
                        p[1] = palette[pal + 1];
                        p[2] = palette[pal + 2];
                        p[3] = idx < trns.size() ? trns[idx] : 255;
                    }
                    break;
                }
                default: break;
            }
        }
    }
    return true;
}

bool load_png_file(const std::string& path, Image& out, std::string& err) {
    std::vector<uint8_t> bytes;
    if (!read_binary(path, bytes)) {
        err = "cannot read " + path;
        return false;
    }
    return decode_png(bytes.data(), bytes.size(), out, err);
}

bool write_png_file(const std::string& path, int width, int height, const uint8_t* rgba) {
    if (width <= 0 || height <= 0 || !rgba) return false;
    std::vector<uint8_t> png;
    static const uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    png.insert(png.end(), kSig, kSig + 8);
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, static_cast<uint32_t>(width));
    put_be32(ihdr, static_cast<uint32_t>(height));
    ihdr.push_back(8);  // bit depth
    ihdr.push_back(6);  // RGBA
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    put_chunk(png, "IHDR", ihdr);

    std::vector<uint8_t> raw;
    raw.reserve(static_cast<size_t>(height) * (static_cast<size_t>(width) * 4 + 1));
    for (int y = 0; y < height; ++y) {
        raw.push_back(0);  // filter none
        const uint8_t* row = rgba + static_cast<size_t>(y) * width * 4;
        raw.insert(raw.end(), row, row + static_cast<size_t>(width) * 4);
    }
    std::vector<uint8_t> z;
    z.push_back(0x78);
    z.push_back(0x01);
    size_t pos = 0;
    while (pos < raw.size() || pos == 0) {
        size_t n = std::min<size_t>(65535, raw.size() - pos);
        bool last = pos + n >= raw.size();
        z.push_back(last ? 1 : 0);
        put_le16(z, static_cast<uint16_t>(n));
        put_le16(z, static_cast<uint16_t>(~n & 0xFFFF));
        z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                 raw.begin() + static_cast<std::ptrdiff_t>(pos + n));
        pos += n;
        if (last) break;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    uint32_t adler = (b << 16) | a;
    put_be32(z, adler);
    put_chunk(png, "IDAT", z);
    put_chunk(png, "IEND", {});
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    return static_cast<bool>(out);
}

// ---------------------------------------------------------------------------
// Icon atlas
// ---------------------------------------------------------------------------

bool IconAtlas::load(const std::string& mod_dir, std::string& err) {
    icons_.clear();
    loaded_ = false;
    Image atlas;
    if (!load_png_file(mod_dir + "/assets/icons/atlas.png", atlas, err)) return false;
    std::ifstream idx(mod_dir + "/assets/icons/index.tsv");
    if (!idx) {
        err = "cannot read icons index";
        return false;
    }
    const int kCell = 64, kCols = 8;
    std::string line;
    while (std::getline(idx, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        size_t tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string name = line.substr(0, tab);
        int cell = std::atoi(line.c_str() + tab + 1);
        if (cell < 0) continue;
        int cx = (cell % kCols) * kCell;
        int cy = (cell / kCols) * kCell;
        if (cx + kCell > atlas.width || cy + kCell > atlas.height) continue;
        Image img;
        img.width = kCell;
        img.height = kCell;
        img.rgba.resize(static_cast<size_t>(kCell) * kCell * 4);
        for (int y = 0; y < kCell; ++y) {
            const uint8_t* src = &atlas.rgba[(static_cast<size_t>(cy + y) * atlas.width + cx) * 4];
            std::memcpy(&img.rgba[static_cast<size_t>(y) * kCell * 4], src, static_cast<size_t>(kCell) * 4);
        }
        icons_.emplace(std::move(name), std::move(img));
    }
    if (icons_.empty()) {
        err = "icon atlas index is empty";
        return false;
    }
    loaded_ = true;
    return true;
}

bool IconAtlas::has(const std::string& name) const { return icons_.find(name) != icons_.end(); }

const Image* IconAtlas::icon(const std::string& name) const {
    auto it = icons_.find(name);
    return it == icons_.end() ? nullptr : &it->second;
}

// ---------------------------------------------------------------------------
// Emoji store
// ---------------------------------------------------------------------------

namespace {
std::string hex_key(const std::vector<uint32_t>& cps, size_t start, size_t end) {
    std::string key;
    char buf[16];
    for (size_t i = start; i < end; ++i) {
        if (cps[i] == 0xFE0F) continue;
        if (!key.empty()) key.push_back('-');
        std::snprintf(buf, sizeof buf, "%x", static_cast<unsigned>(cps[i]));
        key += buf;
    }
    return key;
}
}  // namespace

bool EmojiStore::load(const std::string& mod_dir, std::string& err) {
    entries_.clear();
    lookup_.clear();
    clear_cache();
    dir_ = mod_dir + "/assets/emoji";
    std::ifstream idx(dir_ + "/index.tsv");
    if (!idx) {
        err = "cannot read emoji index";
        return false;
    }
    std::string line;
    while (std::getline(idx, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // Comments are lines without a tab; a keycap entry like "#️⃣<TAB>23-20e3" starts
        // with '#' as its emoji sequence and must still be loaded.
        size_t tab = line.find('\t');
        if (line.empty() || tab == std::string::npos) continue;
        if (line[0] == '#' && tab == 0) continue;
        Entry e;
        e.seq = line.substr(0, tab);
        e.key = line.substr(tab + 1);
        if (e.seq.empty() || e.key.empty()) continue;
        lookup_[e.key] = entries_.size();
        entries_.push_back(std::move(e));
    }
    if (entries_.empty()) {
        err = "emoji index is empty";
        return false;
    }
    return true;
}

void EmojiStore::clear_cache() {
    cache_.clear();
    cache_index_.clear();
    cache_bytes_ = 0;
}

const EmojiStore::Cached& EmojiStore::cached(const std::string& key) {
    auto found = cache_index_.find(key);
    if (found != cache_index_.end()) {
        cache_.splice(cache_.begin(), cache_, found->second);
        return cache_.front();
    }
    Cached node;
    node.key = key;
    std::string e;
    node.ok = load_png_file(dir_ + "/" + key + ".png", node.img, e);
    if (!node.ok) node.img = Image{};
    size_t bytes = node.img.rgba.size();
    cache_.push_front(std::move(node));
    cache_index_[key] = cache_.begin();
    cache_bytes_ += bytes;
    while ((cache_.size() > 160 || cache_bytes_ > 2u * 1024u * 1024u) && cache_.size() > 1) {
        auto last = std::prev(cache_.end());
        cache_bytes_ -= last->img.rgba.size();
        cache_index_.erase(last->key);
        cache_.erase(last);
    }
    return cache_.front();
}

const Image* EmojiStore::picker_image(size_t index) {
    if (index >= entries_.size()) return nullptr;
    const Cached& c = cached(entries_[index].key);
    return c.ok ? &c.img : nullptr;
}

const Image* EmojiStore::lookup_key(const std::string& key) {
    const Cached& c = cached(key);
    return c.ok ? &c.img : nullptr;
}

const Image* EmojiStore::lookup_cluster(const std::vector<uint32_t>& cps, size_t start, size_t& consumed) {
    consumed = 0;
    if (start >= cps.size() || lookup_.empty()) return nullptr;
    auto is_ri = [](uint32_t cp) { return cp >= 0x1F1E6 && cp <= 0x1F1FF; };
    auto is_mod = [](uint32_t cp) {
        return cp == 0xFE0F || cp == 0x20E3 || (cp >= 0x1F3FB && cp <= 0x1F3FF) ||
               (cp >= 0xE0020 && cp <= 0xE007F);  // emoji tag sequences (subdivision flags)
    };
    size_t i = start;
    if (is_ri(cps[start]) && start + 1 < cps.size() && is_ri(cps[start + 1])) {
        i = start + 2;
    } else {
        ++i;
        while (i < cps.size()) {
            uint32_t c = cps[i];
            if (is_mod(c)) {
                ++i;
                continue;
            }
            if (c == 0x200D && i + 1 < cps.size()) {
                i += 2;
                continue;
            }
            break;
        }
    }
    std::string key = hex_key(cps, start, i);
    auto it = lookup_.find(key);
    if (it != lookup_.end()) {
        consumed = i - start;
        const Image* img = picker_image(it->second);
        return img;  // nullptr (with consumed set) if the PNG is missing on disk
    }
    // Fall back to the base codepoint (e.g. an unsupported ZWJ sequence still shows its base emoji).
    if (i - start > 1) {
        std::string base = hex_key(cps, start, start + 1);
        auto bit = lookup_.find(base);
        if (bit != lookup_.end()) {
            const Image* img = picker_image(bit->second);
            if (img) {
                consumed = 1;
                return img;
            }
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Image cache (LRU bounded by count and bytes)
// ---------------------------------------------------------------------------

ImageCache::ImageCache(size_t max_count, size_t max_bytes)
    : max_count_(max_count), max_bytes_(max_bytes) {}

void ImageCache::set_limits(size_t max_count, size_t max_bytes) {
    max_count_ = max_count;
    max_bytes_ = max_bytes;
    while (!list_.empty() && (list_.size() > max_count_ || bytes_ > max_bytes_)) {
        auto last = std::prev(list_.end());
        bytes_ -= last->bytes;
        index_.erase(last->id);
        list_.erase(last);
    }
}

bool ImageCache::put(uint32_t id, int width, int height, const std::vector<uint8_t>& rgba) {
    if (width <= 0 || height <= 0) return false;
    size_t need = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    if (rgba.size() < need) return false;
    if (need > max_bytes_ || max_count_ == 0) return false;
    Image img;
    img.width = width;
    img.height = height;
    img.rgba.assign(rgba.begin(), rgba.begin() + static_cast<std::ptrdiff_t>(need));
    return put_image(id, img);
}

bool ImageCache::put_image(uint32_t id, const Image& img) {
    if (!img.valid()) return false;
    size_t need = static_cast<size_t>(img.width) * static_cast<size_t>(img.height) * 4u;
    if (need > max_bytes_ || max_count_ == 0) return false;
    erase(id);
    Node node;
    node.id = id;
    node.img.width = img.width;
    node.img.height = img.height;
    node.img.rgba.assign(img.rgba.begin(), img.rgba.begin() + static_cast<std::ptrdiff_t>(need));
    node.bytes = need;
    list_.push_front(std::move(node));
    index_[id] = list_.begin();
    bytes_ += need;
    while (!list_.empty() && (list_.size() > max_count_ || bytes_ > max_bytes_)) {
        auto last = std::prev(list_.end());
        bytes_ -= last->bytes;
        index_.erase(last->id);
        list_.erase(last);
    }
    return true;
}

const Image* ImageCache::get(uint32_t id) {
    auto it = index_.find(id);
    if (it == index_.end()) return nullptr;
    list_.splice(list_.begin(), list_, it->second);
    it->second = list_.begin();
    return &list_.front().img;
}

const Image* ImageCache::peek(uint32_t id) const {
    auto it = index_.find(id);
    if (it == index_.end()) return nullptr;
    return &it->second->img;
}

void ImageCache::erase(uint32_t id) {
    auto it = index_.find(id);
    if (it == index_.end()) return;
    bytes_ -= it->second->bytes;
    list_.erase(it->second);
    index_.erase(it);
}

void ImageCache::clear() {
    list_.clear();
    index_.clear();
    bytes_ = 0;
}

std::vector<uint32_t> ImageCache::ids_lru_order() const {
    std::vector<uint32_t> out;
    out.reserve(list_.size());
    for (const auto& n : list_) out.push_back(n.id);
    return out;
}

}  // namespace vicord
