#pragma once

// Vicord image helpers: PNG decode/encode (zlib inflate/deflate, no external deps), the Phosphor
// icon atlas, bundled Twemoji picker store and a bounded LRU image cache for avatars/server icons.

#include <cstdint>
#include <list>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "render.hpp"

namespace vicord {

// Minimal PNG codec: decode supports 8-bit non-interlaced gray/RGB/palette(+tRNS)/gray+alpha/RGBA.
bool decode_png(const uint8_t* data, size_t size, Image& out, std::string& err);
bool load_png_file(const std::string& path, Image& out, std::string& err);
// Encoder writes uncompressed (stored-deflate) 8-bit RGBA PNGs; used by tests/demo render.
bool write_png_file(const std::string& path, int width, int height, const uint8_t* rgba);

// Phosphor "Fill" icon atlas (assets/icons/atlas.png + index.tsv, 64x64 cells, 8 columns).
// Icons are white glyphs with alpha; tint them at draw time with blit_image_tinted().
class IconAtlas {
public:
    bool load(const std::string& mod_dir, std::string& err);
    bool loaded() const { return loaded_; }
    bool has(const std::string& name) const;
    const Image* icon(const std::string& name) const;  // nullptr if missing
    size_t count() const { return icons_.size(); }

private:
    bool loaded_ = false;
    std::map<std::string, Image> icons_;
};

// Twemoji subset (assets/emoji/index.tsv + 72x72 PNGs). Images load lazily into a bounded LRU.
class EmojiStore {
public:
    struct Entry {
        std::string seq;  // UTF-8 emoji sequence as inserted into text
        std::string key;  // hex codepoints without U+FE0F, also the PNG basename
    };

    bool load(const std::string& mod_dir, std::string& err);
    size_t count() const { return entries_.size(); }
    const std::vector<Entry>& entries() const { return entries_; }

    // Picker grid image by entry index (lazy load + LRU); nullptr if the file is missing.
    const Image* picker_image(size_t index);
    // Looks up the emoji cluster starting at cps[start]. On success sets consumed (number of
    // codepoints consumed, including U+FE0F/ZWJ/skin-tone modifiers) and returns the image, or
    // nullptr with consumed set to the cluster length when the sequence is simply not bundled.
    // Returns nullptr with consumed == 0 when cps[start] does not begin a bundled emoji.
    const Image* lookup_cluster(const std::vector<uint32_t>& cps, size_t start, size_t& consumed);
    const Image* lookup_key(const std::string& key);
    bool has_key(const std::string& key) const { return lookup_.find(key) != lookup_.end(); }
    void clear_cache();

private:
    struct Cached {
        std::string key;
        Image img;
        bool ok = false;
    };
    const Cached& cached(const std::string& key);

    std::string dir_;
    std::vector<Entry> entries_;
    std::unordered_map<std::string, size_t> lookup_;
    std::list<Cached> cache_;  // front = most recently used
    std::unordered_map<std::string, std::list<Cached>::iterator> cache_index_;
    size_t cache_bytes_ = 0;
};

// Bounded LRU cache of RGBA images keyed by helper image_id (avatars, server icons).
// Evicts least-recently-used entries whenever count > max_count or bytes > max_bytes.
class ImageCache {
public:
    explicit ImageCache(size_t max_count = 128, size_t max_bytes = 4u * 1024u * 1024u);

    void set_limits(size_t max_count, size_t max_bytes);
    // Stores a copy of rgba; validates dimensions. Oversized single images are rejected.
    bool put(uint32_t id, int width, int height, const std::vector<uint8_t>& rgba);
    bool put_image(uint32_t id, const Image& img);
    const Image* get(uint32_t id);         // touches the LRU entry
    const Image* peek(uint32_t id) const;  // does not touch
    bool contains(uint32_t id) const { return index_.find(id) != index_.end(); }
    void erase(uint32_t id);
    void clear();

    size_t count() const { return list_.size(); }
    size_t bytes() const { return bytes_; }
    size_t max_count() const { return max_count_; }
    size_t max_bytes() const { return max_bytes_; }
    std::vector<uint32_t> ids_lru_order() const;  // most-recent first

private:
    struct Node {
        uint32_t id = 0;
        Image img;
        size_t bytes = 0;
    };
    std::list<Node> list_;  // front = MRU
    std::unordered_map<uint32_t, std::list<Node>::iterator> index_;
    size_t max_count_ = 128;
    size_t max_bytes_ = 4u * 1024u * 1024u;
    size_t bytes_ = 0;
};

}  // namespace vicord
