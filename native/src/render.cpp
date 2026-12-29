#include "render.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

namespace vicord {

namespace {

inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
inline uint8_t lerp_u8(uint8_t a, uint8_t b, float t) {
    return static_cast<uint8_t>(clampf(std::round(a + (b - a) * t), 0.0f, 255.0f));
}

struct RectF {
    float x, y, w, h;
};

// How much of pixel (x, y) a rounded rectangle covers, corners radius tall and radius * squeeze
// wide. Matches PengTube's canvas drawing so shapes and text look right on the phone.
float rounded_cover(const RectF& r, float radius, float x, float y) {
    const float cx = x + 0.5f, cy = y + 0.5f;
    const float rx = radius * SCREEN_SQUEEZE, ry = radius;
    if (cx < r.x - 1.0f || cx > r.x + r.w + 1.0f) return 0.0f;
    if (cy < r.y - 1.0f || cy > r.y + r.h + 1.0f) return 0.0f;
    float inside_x = clampf(std::min(cx - r.x, r.x + r.w - cx) + 0.5f, 0.0f, 1.0f);
    float inside_y = clampf(std::min(cy - r.y, r.y + r.h - cy) + 0.5f, 0.0f, 1.0f);
    if (radius <= 0.0f) return inside_x * inside_y;
    float dx = std::max(std::max(r.x + rx - cx, cx - (r.x + r.w - rx)), 0.0f) / rx;
    float dy = std::max(std::max(r.y + ry - cy, cy - (r.y + r.h - ry)), 0.0f) / ry;
    float edge = (std::sqrt(dx * dx + dy * dy) - 1.0f) * ry;
    return clampf(0.5f - edge, 0.0f, 1.0f) * inside_x * inside_y;
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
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

// Premultiplied bilinear texel fetch; output straight-alpha RGBA in 0..1.
inline void sample_premul(const Image& img, float fx, float fy, float& r, float& g, float& b,
                          float& a) {
    // fx, fy are in texel-center coordinates (pixel centers at integer + 0.5).
    float x = fx - 0.5f;
    float y = fy - 0.5f;
    int x0 = static_cast<int>(std::floor(x));
    int y0 = static_cast<int>(std::floor(y));
    float tx = x - static_cast<float>(x0);
    float ty = y - static_cast<float>(y0);
    int w = img.width, h = img.height;
    float pr = 0, pg = 0, pb = 0, pa = 0;
    for (int j = 0; j < 2; ++j) {
        int sy = std::min(std::max(y0 + j, 0), h - 1);
        float wy = j == 0 ? (1.0f - ty) : ty;
        for (int i = 0; i < 2; ++i) {
            int sx = std::min(std::max(x0 + i, 0), w - 1);
            float wx = i == 0 ? (1.0f - tx) : tx;
            const uint8_t* p = &img.rgba[(static_cast<size_t>(sy) * w + sx) * 4];
            float aa = static_cast<float>(p[3]) / 255.0f;
            float wt = wx * wy;
            pr += static_cast<float>(p[0]) * aa * wt;
            pg += static_cast<float>(p[1]) * aa * wt;
            pb += static_cast<float>(p[2]) * aa * wt;
            pa += aa * wt;
        }
    }
    if (pa > 0.0001f) {
        r = pr / pa;
        g = pg / pa;
        b = pb / pa;
    } else {
        r = g = b = 0;
    }
    a = pa;
}

}  // namespace

Canvas::Canvas(int w, int h, Color fill)
    : width(w), height(h), rgba(static_cast<size_t>(w) * h * 4), clip_x1(w), clip_y1(h) {
    for (int i = 0; i < w * h; ++i) {
        rgba[i * 4 + 0] = fill.r;
        rgba[i * 4 + 1] = fill.g;
        rgba[i * 4 + 2] = fill.b;
        rgba[i * 4 + 3] = fill.a;
    }
}

void Canvas::set_clip(int x0, int y0, int x1, int y1) {
    clip_x0 = std::max(0, x0);
    clip_y0 = std::max(0, y0);
    clip_x1 = std::min(width, x1);
    clip_y1 = std::min(height, y1);
}

void Canvas::reset_clip() {
    clip_x0 = 0;
    clip_y0 = 0;
    clip_x1 = width;
    clip_y1 = height;
}

void Canvas::blend_pixel(int x, int y, Color color, float cover) {
    if (x < clip_x0 || y < clip_y0 || x >= clip_x1 || y >= clip_y1) return;
    if (x < 0 || y < 0 || x >= width || y >= height) return;
    float alpha = clampf(cover, 0.0f, 1.0f) * static_cast<float>(color.a) / 255.0f;
    if (alpha <= 0.0f) return;
    uint8_t* p = &rgba[static_cast<size_t>((y * width + x) * 4)];
    if (alpha >= 1.0f) {
        p[0] = color.r;
        p[1] = color.g;
        p[2] = color.b;
        p[3] = 255;
        return;
    }
    const float inv = 1.0f - alpha;
    p[0] = static_cast<uint8_t>(clampf(std::round(p[0] * inv + color.r * alpha), 0, 255));
    p[1] = static_cast<uint8_t>(clampf(std::round(p[1] * inv + color.g * alpha), 0, 255));
    p[2] = static_cast<uint8_t>(clampf(std::round(p[2] * inv + color.b * alpha), 0, 255));
    p[3] = std::max(p[3], static_cast<uint8_t>(std::round(alpha * 255.0f)));
}

void Canvas::fill(int ix, int iy, int w, int h, Color color) {
    int x0 = std::max({0, clip_x0, ix}), y0 = std::max({0, clip_y0, iy});
    int x1 = std::min({width, clip_x1, ix + w}), y1 = std::min({height, clip_y1, iy + h});
    for (int y = y0; y < y1; ++y) {
        uint8_t* row = &rgba[static_cast<size_t>(y * width * 4)];
        for (int x = x0; x < x1; ++x) {
            uint8_t* p = row + x * 4;
            if (color.a == 255) {
                p[0] = color.r;
                p[1] = color.g;
                p[2] = color.b;
                p[3] = 255;
            } else {
                blend_pixel(x, y, color, 1.0f);
            }
        }
    }
}

void Canvas::dim(float alpha, Color tint) {
    float a = clampf(alpha, 0.0f, 1.0f);
    for (int i = 0; i < width * height; ++i) {
        uint8_t* p = &rgba[i * 4];
        p[0] = static_cast<uint8_t>(std::round(p[0] * (1 - a) + tint.r * a));
        p[1] = static_cast<uint8_t>(std::round(p[1] * (1 - a) + tint.g * a));
        p[2] = static_cast<uint8_t>(std::round(p[2] * (1 - a) + tint.b * a));
        p[3] = 255;
    }
}

void fill_rounded(Canvas& canvas, float x, float y, float w, float h, float radius, Color color) {
    if (w <= 0.0f || h <= 0.0f) return;
    RectF rect{x, y, w, h};
    int y0 = static_cast<int>(std::floor(y)) - 1;
    int y1 = static_cast<int>(std::ceil(y + h)) + 1;
    int x0 = static_cast<int>(std::floor(x)) - 1;
    int x1 = static_cast<int>(std::ceil(x + w)) + 1;
    y0 = std::max(y0, 0);
    y1 = std::min(y1, canvas.height);
    x0 = std::max(x0, 0);
    x1 = std::min(x1, canvas.width);
    for (int py = y0; py < y1; ++py) {
        // Find the wholly covered middle of this row to skip expensive edge math.
        int start = -1, end = -1;
        for (int px = x0; px < x1; ++px) {
            if (rounded_cover(rect, radius, static_cast<float>(px), static_cast<float>(py)) >= 1.0f) {
                start = px;
                break;
            }
        }
        if (start >= 0) {
            for (int px = x1 - 1; px >= start; --px) {
                if (rounded_cover(rect, radius, static_cast<float>(px), static_cast<float>(py)) >= 1.0f) {
                    end = px;
                    break;
                }
            }
        }
        for (int px = x0; px < x1; ++px) {
            if (px >= start && px <= end) {
                canvas.blend_pixel(px, py, color, 1.0f);
            } else {
                float cover = rounded_cover(rect, radius, static_cast<float>(px), static_cast<float>(py));
                if (cover > 0.0f) canvas.blend_pixel(px, py, color, cover);
            }
        }
    }
}

void outline_rounded(Canvas& canvas, float x, float y, float w, float h, float radius, float width,
                     Color color) {
    if (w <= 0.0f || h <= 0.0f || width <= 0.0f) return;
    RectF outer{x, y, w, h};
    RectF inner{x + width * SCREEN_SQUEEZE, y + width, w - 2.0f * width * SCREEN_SQUEEZE,
                h - 2.0f * width};
    float inner_radius = std::max(0.0f, radius - width);
    int y0 = std::max(0, static_cast<int>(std::floor(y)) - 1);
    int y1 = std::min(canvas.height, static_cast<int>(std::ceil(y + h)) + 1);
    int x0 = std::max(0, static_cast<int>(std::floor(x)) - 1);
    int x1 = std::min(canvas.width, static_cast<int>(std::ceil(x + w)) + 1);
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            float fx = static_cast<float>(px), fy = static_cast<float>(py);
            float cover = rounded_cover(outer, radius, fx, fy);
            if (inner.w > 0.0f && inner.h > 0.0f)
                cover -= rounded_cover(inner, inner_radius, fx, fy);
            if (cover > 0.0f) canvas.blend_pixel(px, py, color, cover);
        }
    }
}

void fill_circle(Canvas& canvas, float cx, float cy, float radius, Color color) {
    fill_rounded(canvas, cx - radius * SCREEN_SQUEEZE, cy - radius, radius * 2.0f * SCREEN_SQUEEZE,
                 radius * 2.0f, radius, color);
}

void outline_circle(Canvas& canvas, float cx, float cy, float radius, float width, Color color) {
    outline_rounded(canvas, cx - radius * SCREEN_SQUEEZE, cy - radius, radius * 2.0f * SCREEN_SQUEEZE,
                    radius * 2.0f, radius, width, color);
}

void fill_rounded_gradient(Canvas& canvas, float x, float y, float w, float h, float radius,
                           Color top, Color bottom) {
    if (w <= 0.0f || h <= 0.0f) return;
    RectF rect{x, y, w, h};
    int y0 = std::max(0, static_cast<int>(std::floor(y)) - 1);
    int y1 = std::min(canvas.height, static_cast<int>(std::ceil(y + h)) + 1);
    int x0 = std::max(0, static_cast<int>(std::floor(x)) - 1);
    int x1 = std::min(canvas.width, static_cast<int>(std::ceil(x + w)) + 1);
    for (int py = y0; py < y1; ++py) {
        float t = clampf((static_cast<float>(py) + 0.5f - y) / h, 0.0f, 1.0f);
        Color c{lerp_u8(top.r, bottom.r, t), lerp_u8(top.g, bottom.g, t),
                lerp_u8(top.b, bottom.b, t), lerp_u8(top.a, bottom.a, t)};
        for (int px = x0; px < x1; ++px) {
            float cover = rounded_cover(rect, radius, static_cast<float>(px), static_cast<float>(py));
            if (cover > 0.0f) canvas.blend_pixel(px, py, c, cover);
        }
    }
}

void draw_line(Canvas& canvas, float x0, float y0, float x1, float y1, float width, Color color) {
    float half = width * 0.5f;
    int minx = std::max(0, static_cast<int>(std::floor(std::min(x0, x1) - half)) - 1);
    int maxx = std::min(canvas.width, static_cast<int>(std::ceil(std::max(x0, x1) + half)) + 2);
    int miny = std::max(0, static_cast<int>(std::floor(std::min(y0, y1) - half)) - 1);
    int maxy = std::min(canvas.height, static_cast<int>(std::ceil(std::max(y0, y1) + half)) + 2);
    float dx = x1 - x0, dy = y1 - y0;
    float len2 = dx * dx + dy * dy;
    for (int py = miny; py < maxy; ++py) {
        for (int px = minx; px < maxx; ++px) {
            float fx = static_cast<float>(px) + 0.5f - x0;
            float fy = static_cast<float>(py) + 0.5f - y0;
            float t = len2 > 0.0001f ? clampf((fx * dx + fy * dy) / len2, 0.0f, 1.0f) : 0.0f;
            float ex = fx - dx * t, ey = fy - dy * t;
            float dist = std::sqrt(ex * ex + ey * ey);
            float cover = clampf(half + 0.5f - dist, 0.0f, 1.0f);
            if (cover > 0.0f) canvas.blend_pixel(px, py, color, cover);
        }
    }
}

void blit_image(Canvas& canvas, const Image& img, float x, float y, float w, float h, float radius,
                float opacity, const ClipRect* clip) {
    if (!img.valid() || w <= 0.0f || h <= 0.0f || opacity <= 0.0f) return;
    RectF rect{x, y, w, h};
    int x0 = std::max(0, static_cast<int>(std::floor(x)) - 1);
    int x1 = std::min(canvas.width, static_cast<int>(std::ceil(x + w)) + 1);
    int y0 = std::max(0, static_cast<int>(std::floor(y)) - 1);
    int y1 = std::min(canvas.height, static_cast<int>(std::ceil(y + h)) + 1);
    if (clip) {
        x0 = std::max(x0, clip->x0);
        x1 = std::min(x1, clip->x1);
        y0 = std::max(y0, clip->y0);
        y1 = std::min(y1, clip->y1);
    }
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            float mask = 1.0f;
            if (radius >= 0.0f) {
                mask = rounded_cover(rect, radius, static_cast<float>(px), static_cast<float>(py));
                if (mask <= 0.0f) continue;
            }
            float sr = 0, sg = 0, sb = 0, sa = 0;
            // 2x2 supersampling inside the destination pixel for clean downscales.
            static const float offs[2] = {0.25f, 0.75f};
            for (int j = 0; j < 2; ++j) {
                for (int i = 0; i < 2; ++i) {
                    float u = ((static_cast<float>(px) + offs[i] - x) / w) * static_cast<float>(img.width);
                    float v = ((static_cast<float>(py) + offs[j] - y) / h) * static_cast<float>(img.height);
                    float r, g, b, a;
                    sample_premul(img, u, v, r, g, b, a);
                    sr += r * a;
                    sg += g * a;
                    sb += b * a;
                    sa += a;
                }
            }
            float alpha = (sa * 0.25f) * mask * opacity;
            if (alpha <= 0.001f) continue;
            float inv = 1.0f / (sa > 0.0001f ? sa : 1.0f);
            Color c{static_cast<uint8_t>(clampf(sr * inv, 0.0f, 255.0f)),
                    static_cast<uint8_t>(clampf(sg * inv, 0.0f, 255.0f)),
                    static_cast<uint8_t>(clampf(sb * inv, 0.0f, 255.0f)), 255};
            canvas.blend_pixel(px, py, c, alpha);
        }
    }
}

void blit_image_tinted(Canvas& canvas, const Image& img, float x, float y, float w, float h,
                       Color tint, float opacity, const ClipRect* clip) {
    if (!img.valid() || w <= 0.0f || h <= 0.0f || opacity <= 0.0f) return;
    int x0 = std::max(0, static_cast<int>(std::floor(x)));
    int x1 = std::min(canvas.width, static_cast<int>(std::ceil(x + w)));
    int y0 = std::max(0, static_cast<int>(std::floor(y)));
    int y1 = std::min(canvas.height, static_cast<int>(std::ceil(y + h)));
    if (clip) {
        x0 = std::max(x0, clip->x0);
        x1 = std::min(x1, clip->x1);
        y0 = std::max(y0, clip->y0);
        y1 = std::min(y1, clip->y1);
    }
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            float sr = 0, sg = 0, sb = 0, sa = 0;
            static const float offs[2] = {0.25f, 0.75f};
            for (int j = 0; j < 2; ++j) {
                for (int i = 0; i < 2; ++i) {
                    float u = ((static_cast<float>(px) + offs[i] - x) / w) * static_cast<float>(img.width);
                    float v = ((static_cast<float>(py) + offs[j] - y) / h) * static_cast<float>(img.height);
                    float r, g, b, a;
                    sample_premul(img, u, v, r, g, b, a);
                    sr += r * a;
                    sg += g * a;
                    sb += b * a;
                    sa += a;
                }
            }
            if (sa <= 0.0001f) continue;
            float inv = 1.0f / sa;
            float luma = std::max(sr * inv, std::max(sg * inv, sb * inv)) / 255.0f;
            float cover = (sa * 0.25f) * luma * opacity;
            if (cover > 0.001f) canvas.blend_pixel(px, py, tint, cover);
        }
    }
}

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------

float TextRenderer::FontData::scale_for(float size) const {
    if (!info) return 1.0f;
    return stbtt_ScaleForPixelHeight(static_cast<const stbtt_fontinfo*>(info), size);
}

float TextRenderer::FontData::advance_px(uint32_t cp, float scale) const {
    if (!info) return 0.0f;
    int adv = 0, lsb = 0;
    stbtt_GetCodepointHMetrics(static_cast<const stbtt_fontinfo*>(info), static_cast<int>(cp), &adv, &lsb);
    return static_cast<float>(adv) * scale;
}

float TextRenderer::FontData::kern_px(uint32_t a, uint32_t b, float scale) const {
    if (!info) return 0.0f;
    int kern = stbtt_GetCodepointKernAdvance(static_cast<const stbtt_fontinfo*>(info),
                                             static_cast<int>(a), static_cast<int>(b));
    return static_cast<float>(kern) * scale;
}

namespace {
bool load_font_slot(std::vector<uint8_t>& bytes, void*& info_slot, const std::string& path,
                    std::string& err) {
    if (!read_file(path, bytes)) {
        err = "cannot read font: " + path;
        return false;
    }
    auto* info = new stbtt_fontinfo();
    int offset = stbtt_GetFontOffsetForIndex(bytes.data(), 0);
    if (offset < 0 || !stbtt_InitFont(info, bytes.data(), offset)) {
        delete info;
        err = "invalid font: " + path;
        return false;
    }
    info_slot = info;
    return true;
}
}  // namespace

bool TextRenderer::load(const std::string& regular_path, const std::string& bold_path,
                        std::string& err) {
    if (!load_font_slot(fonts_[REGULAR].bytes, fonts_[REGULAR].info, regular_path, err)) return false;
    if (!load_font_slot(fonts_[BOLD].bytes, fonts_[BOLD].info, bold_path, err)) return false;
    // Medium falls back to the bold font (shares the parsed font info, which points into BOLD bytes).
    fonts_[MEDIUM].info = fonts_[BOLD].info;
    fonts_[MEDIUM].bytes.clear();
    return true;
}

bool TextRenderer::load_full(const std::string& regular_path, const std::string& medium_path,
                             const std::string& bold_path, std::string& err) {
    if (!load_font_slot(fonts_[REGULAR].bytes, fonts_[REGULAR].info, regular_path, err)) return false;
    if (!load_font_slot(fonts_[MEDIUM].bytes, fonts_[MEDIUM].info, medium_path, err)) return false;
    if (!load_font_slot(fonts_[BOLD].bytes, fonts_[BOLD].info, bold_path, err)) return false;
    return true;
}

const TextRenderer::Glyph& TextRenderer::glyph(int font_id, float size, uint32_t cp) const {
    if (font_id < 0 || font_id > 2) font_id = 0;
    int size_key = static_cast<int>(std::lround(size * 100.0f));
    auto key = std::make_tuple(font_id, size_key, cp);
    auto found = glyphs_.find(key);
    if (found != glyphs_.end()) return found->second;

    Glyph g;
    const FontData& font = fonts_[font_id];
    const float scale = font.scale_for(size);
    g.advance = font.advance_px(cp, scale) * SCREEN_SQUEEZE;
    if (font.info) {
        const auto* info = static_cast<const stbtt_fontinfo*>(font.info);
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        stbtt_GetCodepointBitmapBox(info, static_cast<int>(cp), scale, scale, &x0, &y0, &x1, &y1);
        int w = x1 - x0, h = y1 - y0;
        if (w > 0 && h > 0) {
            std::vector<uint8_t> raw(static_cast<size_t>(w) * h);
            stbtt_MakeCodepointBitmap(info, raw.data(), w, h, w, scale, scale, static_cast<int>(cp));
            int drawn = static_cast<int>(std::ceil(w * SCREEN_SQUEEZE));
            g.x0 = static_cast<float>(x0);
            g.y0 = static_cast<float>(y0);
            g.drawn_w = drawn;
            g.height = h;
            g.cover.assign(static_cast<size_t>(drawn) * h, 0.0f);
            for (int gy = 0; gy < h; ++gy) {
                const uint8_t* row = &raw[static_cast<size_t>(gy) * w];
                for (int dx = 0; dx < drawn; ++dx) {
                    float from = static_cast<float>(dx) / SCREEN_SQUEEZE;
                    float to = static_cast<float>(dx + 1) / SCREEN_SQUEEZE;
                    float sum = 0.0f;
                    int col = static_cast<int>(std::floor(from));
                    while (static_cast<float>(col) < to && col < w) {
                        float overlap = std::max(
                            0.0f, std::min(to, static_cast<float>(col + 1)) -
                                      std::max(from, static_cast<float>(col)));
                        if (col >= 0) sum += static_cast<float>(row[col]) / 255.0f * overlap;
                        ++col;
                    }
                    g.cover[static_cast<size_t>(gy) * drawn + dx] = sum * SCREEN_SQUEEZE;
                }
            }
        }
    }
    auto inserted = glyphs_.emplace(key, std::move(g));
    return inserted.first->second;
}

float TextRenderer::width(int font_id, float size, const std::string& text) const {
    if (font_id < 0 || font_id > 2) font_id = 0;
    float pen = 0.0f;
    uint32_t prev = 0;
    bool has_prev = false;
    const FontData& font = fonts_[font_id];
    float scale = font.scale_for(size);
    for (uint32_t cp : decode_utf8(text)) {
        if (cp == '\n') continue;
        if (has_prev) pen += font.kern_px(prev, cp, scale) * SCREEN_SQUEEZE;
        pen += font.advance_px(cp, scale) * SCREEN_SQUEEZE;
        prev = cp;
        has_prev = true;
    }
    return pen;
}

float TextRenderer::draw(Canvas& canvas, int font_id, float size, const std::string& text, float x,
                         float baseline, Color color, int clip_top, int clip_bottom, int clip_left,
                         int clip_right, float skew) const {
    if (font_id < 0 || font_id > 2) font_id = 0;
    float pen = x;
    uint32_t prev = 0;
    bool has_prev = false;
    const FontData& font = fonts_[font_id];
    float scale = font.scale_for(size);
    for (uint32_t cp : decode_utf8(text)) {
        if (cp == '\n') continue;
        if (has_prev) pen += font.kern_px(prev, cp, scale) * SCREEN_SQUEEZE;
        const Glyph& g = glyph(font_id, size, cp);
        if (g.height > 0 && g.drawn_w > 0) {
            float left = pen + g.x0 * SCREEN_SQUEEZE;
            int ix = static_cast<int>(std::lround(left));
            int top = static_cast<int>(std::floor(baseline + g.y0));
            for (int gy = 0; gy < g.height; ++gy) {
                int cy = top + gy;
                if (cy < clip_top || cy >= clip_bottom || cy < 0 || cy >= canvas.height) continue;
                int shift = 0;
                if (skew != 0.0f) {
                    shift = static_cast<int>(std::lround(skew * (baseline - (cy + 0.5f))));
                }
                const float* row = &g.cover[static_cast<size_t>(gy) * g.drawn_w];
                for (int dx = 0; dx < g.drawn_w; ++dx) {
                    float c = row[dx];
                    if (c <= 0.0f) continue;
                    int cx = ix + dx + shift;
                    if (cx < clip_left || cx >= clip_right) continue;
                    canvas.blend_pixel(cx, cy, color, c);
                }
            }
        }
        pen += g.advance;
        prev = cp;
        has_prev = true;
    }
    return pen - x;
}

std::string TextRenderer::ellipsize(int font_id, float size, const std::string& text,
                                    float max_width) const {
    if (width(font_id, size, text) <= max_width) return text;
    const std::string dots = "...";
    float room = max_width - width(font_id, size, dots);
    if (room <= 0.0f) return dots;
    std::vector<uint32_t> cps = decode_utf8(text);
    std::string out;
    for (uint32_t cp : cps) {
        std::string next = out + encode_utf8(cp);
        if (width(font_id, size, next) > room) break;
        out = next;
    }
    // Trim trailing spaces before the dots.
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out + dots;
}

std::vector<std::string> TextRenderer::wrap(int font_id, float size, const std::string& text,
                                            float max_width) const {
    std::vector<std::string> lines;
    if (max_width < 8.0f) max_width = 8.0f;
    size_t start = 0;
    while (start <= text.size()) {
        size_t nl = text.find('\n', start);
        std::string para = text.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        // Greedy word wrap, falling back to character breaks for long words.
        std::string line;
        size_t i = 0;
        while (i < para.size()) {
            // Skip leading spaces except keep one between words.
            while (i < para.size() && para[i] == ' ') ++i;
            if (i >= para.size()) break;
            size_t j = i;
            while (j < para.size() && para[j] != ' ') ++j;
            std::string word = para.substr(i, j - i);
            std::string candidate = line.empty() ? word : line + " " + word;
            if (width(font_id, size, candidate) <= max_width) {
                line = candidate;
            } else {
                if (!line.empty()) {
                    lines.push_back(line);
                    line.clear();
                }
                if (width(font_id, size, word) <= max_width) {
                    line = word;
                } else {
                    // Break the long word by UTF-8 code points.
                    std::string part;
                    for (uint32_t cp : decode_utf8(word)) {
                        std::string next = part + encode_utf8(cp);
                        if (!part.empty() && width(font_id, size, next) > max_width) {
                            lines.push_back(part);
                            part = encode_utf8(cp);
                        } else {
                            part = next;
                        }
                    }
                    line = part;
                }
            }
            i = j;
        }
        lines.push_back(line);
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    if (lines.empty()) lines.push_back("");
    return lines;
}

std::vector<uint32_t> decode_utf8(const std::string& text) {
    std::vector<uint32_t> out;
    size_t i = 0;
    while (i < text.size()) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        uint32_t cp = 0;
        int len = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < text.size()) {
            cp = c & 0x1F;
            len = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < text.size()) {
            cp = c & 0x0F;
            len = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < text.size()) {
            cp = c & 0x07;
            len = 4;
        } else {
            cp = 0xFFFD;
        }
        for (int k = 1; k < len; ++k) cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
        out.push_back(cp);
        i += len;
    }
    return out;
}

std::string encode_utf8(uint32_t cp) {
    std::string s;
    if (cp < 0x80) {
        s.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        s.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        s.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        s.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        s.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return s;
}

// ---------------------------------------------------------------------------
// App icon
// ---------------------------------------------------------------------------

namespace {

struct Rgba {
    float r, g, b, a;
};

bool in_triangle(float px, float py, float ax, float ay, float bx, float by, float cx, float cy) {
    float d1 = (px - bx) * (ay - by) - (ax - bx) * (py - by);
    float d2 = (px - cx) * (by - cy) - (bx - cx) * (py - cy);
    float d3 = (px - ax) * (cy - ay) - (cx - ax) * (py - ay);
    bool has_neg = (d1 < 0) || (d2 < 0) || (d3 < 0);
    bool has_pos = (d1 > 0) || (d2 > 0) || (d3 > 0);
    return !(has_neg && has_pos);
}

float dist_to_segment(float px, float py, float ax, float ay, float bx, float by) {
    float dx = bx - ax, dy = by - ay;
    float len2 = dx * dx + dy * dy;
    float t = len2 > 0.0001f ? clampf(((px - ax) * dx + (py - ay) * dy) / len2, 0.0f, 1.0f) : 0.0f;
    float ex = px - (ax + dx * t), ey = py - (ay + dy * t);
    return std::sqrt(ex * ex + ey * ey);
}

// Icon design in 64x64 art coordinates: blurple round tile, white rounded chat bubble with a
// blurple "V" mark cut into it. Returns straight RGBA with alpha 0 outside the circle.
Rgba icon_sample(float x, float y) {
    const float dx = x - 32.0f, dy = y - 32.0f;
    const float dist = std::sqrt(dx * dx + dy * dy);
    if (dist > 31.5f) return Rgba{0, 0, 0, 0};
    // Blurple vertical/diagonal gradient (#6B76F5 top-left -> #4752C4 bottom-right).
    float t = clampf((x + y - 16.0f) / 96.0f, 0.0f, 1.0f);
    Rgba bg{88 + (71 - 88) * t, 101 + (82 - 101) * t, 242 + (196 - 242) * t, 255};
    // Subtle inner highlight ring at the top-left.
    Rgba c = bg;
    const float bx = 15.0f, by = 16.5f, bw = 34.0f, bh = 24.0f, br = 9.5f;
    bool in_bubble = false;
    if (x >= bx && x <= bx + bw && y >= by && y <= by + bh) {
        float cx = std::min(std::max(x, bx + br), bx + bw - br);
        float cy = std::min(std::max(y, by + br), by + bh - br);
        float ex = x - cx, ey = y - cy;
        if (ex * ex + ey * ey <= br * br) in_bubble = true;
    }
    if (y >= by + bh - 2.0f && y <= by + bh + 8.5f &&
        in_triangle(x, y, 21.0f, by + bh - 2.0f, 20.0f, by + bh + 8.5f, 33.0f, by + bh - 1.0f)) {
        in_bubble = true;
    }
    if (in_bubble) {
        // V mark: two thick strokes with round caps.
        float d1 = dist_to_segment(x, y, 24.5f, 23.5f, 32.0f, 35.5f);
        float d2 = dist_to_segment(x, y, 32.0f, 35.5f, 39.5f, 23.5f);
        if (std::min(d1, d2) <= 2.9f) {
            c = Rgba{88, 101, 242, 255};
        } else {
            c = Rgba{244, 245, 250, 255};
        }
    }
    return c;
}

}  // namespace

std::vector<uint8_t> make_app_icon(int size) {
    if (size <= 0) return {};
    std::vector<uint8_t> out(static_cast<size_t>(size) * size * 4, 0);
    const int AA = 4;
    const float scale = 64.0f / static_cast<float>(size);
    for (int py = 0; py < size; ++py) {
        for (int px = 0; px < size; ++px) {
            float pr = 0, pg = 0, pb = 0, pa = 0;
            for (int sy = 0; sy < AA; ++sy) {
                for (int sx = 0; sx < AA; ++sx) {
                    float fx = (px + (sx + 0.5f) / AA) * scale;
                    float fy = (py + (sy + 0.5f) / AA) * scale;
                    Rgba c = icon_sample(fx, fy);
                    float a = c.a / 255.0f;
                    pr += c.r * a;
                    pg += c.g * a;
                    pb += c.b * a;
                    pa += a;
                }
            }
            const float n = static_cast<float>(AA * AA);
            float alpha = pa / n;
            float r = pa > 0 ? pr / pa : 0;
            float g = pa > 0 ? pg / pa : 0;
            float b = pa > 0 ? pb / pa : 0;
            size_t at = (static_cast<size_t>(py) * size + px) * 4;
            out[at + 0] = static_cast<uint8_t>(std::lround(std::min(255.0f, r)));
            out[at + 1] = static_cast<uint8_t>(std::lround(std::min(255.0f, g)));
            out[at + 2] = static_cast<uint8_t>(std::lround(std::min(255.0f, b)));
            out[at + 3] = static_cast<uint8_t>(std::lround(std::min(255.0f, alpha * 255.0f)));
        }
    }
    return out;
}

}  // namespace vicord
