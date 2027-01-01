// Batched 2D renderer for UI panels (rendered into per-window textures).
// Coordinates are panel pixels, origin top-left.
#pragma once

#include <unordered_map>
#include <string>
#include <vector>

#include "gl.h"
#include "math.h"

namespace rv {

class Assets;

struct Color {
    float r = 1, g = 1, b = 1, a = 1;
    constexpr Color() = default;
    constexpr Color(float r_, float g_, float b_, float a_ = 1) : r(r_), g(g_), b(b_), a(a_) {}
    static constexpr Color Hex(uint32_t rgb, float a = 1) {
        return {((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a};
    }
    Color WithAlpha(float na) const { return {r, g, b, a * na}; }
};
Color Mix(const Color& a, const Color& b, float t);

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool Contains(Vec2 p) const { return p.x >= x && p.y >= y && p.x < x + w && p.y < y + h; }
    Rect Inset(float d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
    Rect Inset(float dx, float dy) const { return {x + dx, y + dy, w - 2 * dx, h - 2 * dy}; }
    float Right() const { return x + w; }
    float Bottom() const { return y + h; }
};

// Keys: the keyboard's own face (Noto Sans Medium and its script fonts, assets/keyboard/text.*),
// measured like Pillow measures text: size is the em size, and there's no kerning.
enum class Face { Medium = 0, SemiBold = 1, Keys = 2 };
enum class Align { Left, Center, Right };

struct GlyphInfo {
    float x, y, w, h, xoff, yoff, advance;
};

class Font {
   public:
    bool Load(Assets& assets);
    void Shutdown();
    float Measure(const std::string& text, float size, Face face) const;
    float Ascent(float size, Face face) const;
    float Descent(float size, Face face) const;  // negative: below the baseline
    const GlyphInfo* Glyph(uint32_t codepoint, Face face) const;
    const GlyphInfo* Icon(const std::string& name) const;
    float Kerning(uint32_t a, uint32_t b, Face face) const;
    float BakeSize(Face face = Face::Medium) const { return face == Face::Keys ? m_keysSize : m_size; }
    float IconBakeSize() const { return m_iconSize; }
    float Padding() const { return m_padding; }
    Texture& TextAtlas(Face face = Face::Medium) { return face == Face::Keys && m_keys.id ? m_keys : m_text; }
    Texture& IconAtlas() { return m_icons; }

   private:
    Texture m_text, m_icons, m_keys;
    float m_size = 56, m_iconSize = 64, m_padding = 8, m_keysSize = 56;
    float m_ascent[3] = {}, m_descent[3] = {};
    std::unordered_map<uint32_t, GlyphInfo> m_glyphs[3];
    std::unordered_map<uint32_t, float> m_kerning[3];
    std::unordered_map<std::string, GlyphInfo> m_iconMap;
};

// Decodes the next UTF-8 code point.
uint32_t NextCodepoint(const std::string& s, size_t& i);

class UiRenderer {
   public:
    bool Init(Assets& assets);
    void Shutdown();
    Font& GetFont() { return m_font; }

    // `scale` maps logical px (what callers use) to target px (supersampling).
    void Begin(int width, int height, float scale = 1.f);
    void End();  // flushes

    void RectFill(const Rect& r, const Color& c, float radius = 0);
    void RectBorder(const Rect& r, const Color& fill, float radius, const Color& border, float borderWidth);
    void Shadow(const Rect& r, float radius, float blur, const Color& c);
    void Gradient(const Rect& r, const Color& top, const Color& bottom, float radius = 0);
    void Text(const std::string& text, float x, float y, float size, const Color& c, Face face = Face::Medium,
              Align align = Align::Left);
    // Draws text vertically centred in `r`, truncated with an ellipsis to fit.
    void TextIn(const std::string& text, const Rect& r, float size, const Color& c, Face face = Face::Medium,
                Align align = Align::Left);
    float WrapText(const std::string& text, const Rect& r, float size, const Color& c, Face face, float lineHeight,
                   Align align = Align::Left);
    std::vector<std::string> WrapLines(const std::string& text, float maxWidth, float size, Face face, float lineHeight,
                                       float maxHeight = 0.f) const;
    float DrawWrappedLines(const std::vector<std::string>& lines, const Rect& r, float size, const Color& c, Face face,
                           float lineHeight, Align align = Align::Left);
    void Icon(const std::string& name, float cx, float cy, float size, const Color& c);
    void Image(GLuint texture, const Rect& r, float radius, const Color& tint = {});
    // Part of an image (uv 0..1), tinted: icons and emoji from a sheet.
    void ImageRegion(GLuint texture, const Rect& r, float u0, float v0, float u1, float v1, const Color& tint = {});
    const Font& Fonts() const { return m_font; }
    void Circle(float cx, float cy, float radius, const Color& c) { RectFill({cx - radius, cy - radius, radius * 2, radius * 2}, c, radius); }
    void Arc(float cx, float cy, float radius, float thickness, float start, float sweep, const Color& c);

    void PushClip(const Rect& r);
    void PopClip();

    float Measure(const std::string& text, float size, Face face = Face::Medium) const {
        return m_font.Measure(text, size, face);
    }
    std::string Ellipsize(const std::string& text, float maxWidth, float size, Face face) const;

   private:
    struct Vertex {
        float x, y;        // panel px
        float u, v;        // atlas / image uv
        float lx, ly;      // local position within the shape
        float sw, sh;      // shape size
        float radius, border;
        float kind;        // 0 shape, 1 text, 2 icon, 3 image, 4 shadow, 5 arc
        float extra;       // shadow blur / sdf scale / arc thickness
        float c0[4];       // fill
        float c1[4];       // border / gradient bottom
        float arc[2];      // start, sweep
    };
    void Quad(const Rect& r, float u0, float v0, float u1, float v1, float kind, const Color& c0, const Color& c1,
              float radius, float border, float extra, float arcStart = 0, float arcSweep = 0);
    void QuadLinear(const Rect& r, float u0, float v0, float u1, float v1, float kind, const float lc0[4],
                    const float lc1[4], float radius, float border, float extra, float arcStart = 0, float arcSweep = 0);
    void Flush();
    void SetTexture(GLuint tex);

    Font m_font;
    Program m_program;
    GLuint m_vao = 0, m_vbo = 0;
    std::vector<Vertex> m_vertices;
    GLuint m_texture = 0;
    int m_width = 0, m_height = 0;
    float m_scale = 1.f;
    std::vector<Rect> m_clips;
};

}  // namespace rv
