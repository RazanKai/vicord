#pragma once

// Native 2D rendering for Vicord's 512x1024 phone screen: rounded shapes, anti-aliased text
// through stb_truetype, image blitting (masks/tints), gradients and the Vicord app icon.

#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace vicord {

constexpr int SCREEN_W = 512;
constexpr int SCREEN_H = 1024;
constexpr float SCREEN_SQUEEZE = 75.0f / 85.0f;  // phone display is slightly stretched in x

struct Color {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint8_t a = 255;
};

inline Color rgb(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) { return Color{r, g, b, a}; }

// Decoded RGBA image (top-down rows, 4 bytes per pixel).
struct Image {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;

    bool valid() const { return width > 0 && height > 0 && rgba.size() >= static_cast<size_t>(width) * height * 4; }
};

struct ClipRect {
    int x0 = 0;
    int y0 = 0;
    int x1 = SCREEN_W;
    int y1 = SCREEN_H;
};

struct Canvas {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;
    // Active clip rectangle (all pixels written through blend_pixel / fill are clipped to it).
    int clip_x0 = 0;
    int clip_y0 = 0;
    int clip_x1 = 0;
    int clip_y1 = 0;

    Canvas() = default;
    Canvas(int w, int h, Color fill);

    void set_clip(int x0, int y0, int x1, int y1);
    void reset_clip();
    void blend_pixel(int x, int y, Color color, float cover);
    void fill(int x, int y, int w, int h, Color color);
    void dim(float alpha, Color tint = Color{0, 0, 0, 255});
};

void fill_rounded(Canvas& canvas, float x, float y, float w, float h, float radius, Color color);
void outline_rounded(Canvas& canvas, float x, float y, float w, float h, float radius, float width,
                     Color color);
void fill_circle(Canvas& canvas, float cx, float cy, float radius, Color color);
void outline_circle(Canvas& canvas, float cx, float cy, float radius, float width, Color color);

// Vertical gradient inside a rounded rectangle (top color -> bottom color, alpha interpolated).
void fill_rounded_gradient(Canvas& canvas, float x, float y, float w, float h, float radius,
                           Color top, Color bottom);
// Filled line with round caps.
void draw_line(Canvas& canvas, float x0, float y0, float x1, float y1, float width, Color color);

// Blits an image into the destination pixel rect (x,y,w,h) with bilinear filtering. radius >= 0
// applies a rounded-rect mask using the same squeezed-corner geometry as fill_rounded (pass
// radius = h/2 with a box of width 2*r*SCREEN_SQUEEZE for a circle); radius < 0 = square blit.
// clip (optional) restricts destination pixels.
void blit_image(Canvas& canvas, const Image& img, float x, float y, float w, float h, float radius,
                float opacity = 1.0f, const ClipRect* clip = nullptr);
// Blits an image using its alpha (and luminance) as a mask tinted with `color` (for the white
// Phosphor icon atlas). No rounded mask.
void blit_image_tinted(Canvas& canvas, const Image& img, float x, float y, float w, float h,
                       Color tint, float opacity = 1.0f, const ClipRect* clip = nullptr);

class TextRenderer {
public:
    static constexpr int REGULAR = 0;
    static constexpr int BOLD = 1;    // Inter SemiBold (kept for Pingu-era call sites)
    static constexpr int MEDIUM = 2;  // Inter Medium

    // Legacy two-font loader: regular + bold (medium falls back to bold).
    bool load(const std::string& regular_path, const std::string& bold_path, std::string& err);
    // Three-weight loader used by Vicord: regular, medium, semibold.
    bool load_full(const std::string& regular_path, const std::string& medium_path,
                   const std::string& bold_path, std::string& err);

    float width(int font_id, float size, const std::string& text) const;
    // clip_top/clip_bottom are vertical pixel limits; clip_left/clip_right horizontal limits.
    // skew > 0 slants glyphs to the right for synthetic italics.
    float draw(Canvas& canvas, int font_id, float size, const std::string& text, float x,
               float baseline, Color color, int clip_top = 0, int clip_bottom = SCREEN_H,
               int clip_left = 0, int clip_right = SCREEN_W, float skew = 0.0f) const;
    std::string ellipsize(int font_id, float size, const std::string& text, float max_width) const;
    std::vector<std::string> wrap(int font_id, float size, const std::string& text,
                                  float max_width) const;

private:
    struct FontData {
        std::vector<uint8_t> bytes;
        void* info = nullptr;  // stbtt_fontinfo*
        float scale_for(float size) const;
        float advance_px(uint32_t cp, float scale) const;
        float kern_px(uint32_t a, uint32_t b, float scale) const;
    };
    struct Glyph {
        float x0 = 0;
        float y0 = 0;
        float advance = 0;  // already squeezed
        int drawn_w = 0;
        int height = 0;
        std::vector<float> cover;
    };
    FontData fonts_[3];
    mutable std::map<std::tuple<int, int, uint32_t>, Glyph> glyphs_;
    const Glyph& glyph(int font_id, float size, uint32_t cp) const;
};

// Vicord's round blurple chat-bubble app icon (RGBA, size x size, transparent outside).
std::vector<uint8_t> make_app_icon(int size);

// UTF-8 helpers used by the renderer and UI.
std::vector<uint32_t> decode_utf8(const std::string& text);
std::string encode_utf8(uint32_t cp);

}  // namespace vicord
