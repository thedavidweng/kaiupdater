#include "framebuffer_renderer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace kaiupdater {

namespace {

const ThemePalette& palette_for(bool dark) {
    static constexpr ThemePalette kDark{
        {45, 45, 45, 255},     // background
        {50, 50, 50, 255},     // sidebar
        {255, 255, 255, 255},  // header_rule
        {78, 78, 78, 255},     // list_rule
        {255, 255, 255, 255},  // text_primary
        {163, 163, 163, 255},  // text_secondary
        {125, 125, 125, 255},  // text_faint
        {0, 255, 204, 255},    // accent
        {64, 200, 232, 255},   // highlight
        {31, 34, 39, 255},     // highlight_bg
        {0, 0, 0, 255},        // highlight_shadow
        {70, 70, 70, 255},     // dialog_bg
        {0, 0, 0, 178},        // modal_scrim
        {255, 196, 0, 255},    // warning
        {255, 92, 92, 255},    // error
        {255, 255, 255, 255},  // glyph_bg
        {45, 45, 45, 255},     // glyph_fg
    };
    static constexpr ThemePalette kLight{
        {235, 235, 235, 255},  // background
        {240, 240, 240, 255},  // sidebar
        {45, 45, 45, 255},     // header_rule
        {207, 207, 207, 255},  // list_rule
        {45, 45, 45, 255},     // text_primary
        {115, 115, 115, 255},  // text_secondary
        {150, 150, 150, 255},  // text_faint
        {50, 80, 240, 255},    // accent
        {20, 190, 214, 255},   // highlight
        {253, 255, 252, 255},  // highlight_bg
        {0, 0, 0, 255},        // highlight_shadow
        {240, 240, 240, 255},  // dialog_bg
        {0, 0, 0, 150},        // modal_scrim
        {214, 132, 0, 255},    // warning
        {214, 48, 48, 255},    // error
        {45, 45, 45, 255},     // glyph_bg
        {235, 235, 235, 255},  // glyph_fg
    };
    return dark ? kDark : kLight;
}

RgbaColor status_color(UpdateStatus st, const ThemePalette& pal) {
    switch (st) {
    case UpdateStatus::UpdateAvailable:
    case UpdateStatus::NotInstalled: return pal.accent;
    case UpdateStatus::AssetChanged:
    case UpdateStatus::LocalNewer:
    case UpdateStatus::UnknownVersion:
    case UpdateStatus::UnsupportedPackageType:
    case UpdateStatus::RateLimited: return pal.warning;
    case UpdateStatus::AmbiguousAsset:
    case UpdateStatus::MissingChecksumManifest:
    case UpdateStatus::UnauthorizedTarget:
    case UpdateStatus::CheckError: return pal.error;
    case UpdateStatus::UpToDate: return pal.text_secondary;
    case UpdateStatus::NotChecked: return pal.text_faint;
    }
    return pal.text_faint;
}

const char* primary_action_label(UpdateStatus st) {
    switch (st) {
    case UpdateStatus::UpdateAvailable: return "Update";
    case UpdateStatus::NotInstalled: return "Install";
    case UpdateStatus::AssetChanged: return "Reinstall Latest";
    case UpdateStatus::LocalNewer:
    case UpdateStatus::UnknownVersion: return "Overwrite";
    case UpdateStatus::UpToDate: return "Release Notes";
    default: return "Details";
    }
}

bool is_actionable(UpdateStatus st) {
    return st == UpdateStatus::UpdateAvailable || st == UpdateStatus::NotInstalled ||
           st == UpdateStatus::AssetChanged;
}

void fill_rect(const RenderSurface& s, int x, int y, int w, int h, RgbaColor c) {
    const int x0 = std::max(0, x);
    const int y0 = std::max(0, y);
    const int x1 = std::min(static_cast<int>(s.width), x + w);
    const int y1 = std::min(static_cast<int>(s.height), y + h);
    if (x0 >= x1 || y0 >= y1) return;

    if (c.a == 255) {
        const std::uint32_t px = c.packed();
        for (int py = y0; py < y1; ++py) {
            auto* row = reinterpret_cast<std::uint32_t*>(s.buffer + static_cast<std::size_t>(py) * s.stride);
            for (int p = x0; p < x1; ++p) row[p] = px;
        }
        return;
    }
    const std::uint32_t a = c.a;
    const std::uint32_t inv = 255u - a;
    for (int py = y0; py < y1; ++py) {
        auto* row = s.buffer + static_cast<std::size_t>(py) * s.stride;
        for (int p = x0; p < x1; ++p) {
            auto* dst = row + static_cast<std::size_t>(p) * 4;
            dst[0] = static_cast<std::uint8_t>((dst[0] * inv + c.r * a) / 255u);
            dst[1] = static_cast<std::uint8_t>((dst[1] * inv + c.g * a) / 255u);
            dst[2] = static_cast<std::uint8_t>((dst[2] * inv + c.b * a) / 255u);
            dst[3] = 255;
        }
    }
}

void fill_rect(const RenderSurface& s, const Rect& r, RgbaColor c) {
    fill_rect(s, r.x, r.y, r.w, r.h, c);
}

void blend_pixel(const RenderSurface& s, int x, int y, RgbaColor c, std::uint8_t cov) {
    if (x < 0 || y < 0 || x >= static_cast<int>(s.width) || y >= static_cast<int>(s.height) || cov == 0) {
        return;
    }
    const std::uint32_t a = (static_cast<std::uint32_t>(cov) * c.a + 127u) / 255u;
    if (a == 0) return;
    auto* dst = s.buffer + static_cast<std::size_t>(y) * s.stride + static_cast<std::size_t>(x) * 4;
    if (a == 255) {
        dst[0] = c.r;
        dst[1] = c.g;
        dst[2] = c.b;
        dst[3] = 255;
        return;
    }
    const std::uint32_t inv = 255u - a;
    dst[0] = static_cast<std::uint8_t>((dst[0] * inv + c.r * a) / 255u);
    dst[1] = static_cast<std::uint8_t>((dst[1] * inv + c.g * a) / 255u);
    dst[2] = static_cast<std::uint8_t>((dst[2] * inv + c.b * a) / 255u);
    dst[3] = 255;
}

float clamp01(float v) {
    return v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
}

std::uint8_t to_coverage(float v) {
    return static_cast<std::uint8_t>(clamp01(v) * 255.f + 0.5f);
}

RgbaColor with_alpha(RgbaColor c, std::uint8_t a) {
    c.a = a;
    return c;
}

float rounded_rect_sdf(float px, float py, const Rect& r, float radius) {
    const float hx = r.w * 0.5f;
    const float hy = r.h * 0.5f;
    const float qx = std::fabs(px - (r.x + hx)) - (hx - radius);
    const float qy = std::fabs(py - (r.y + hy)) - (hy - radius);
    const float ox = std::max(qx, 0.f);
    const float oy = std::max(qy, 0.f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.f) - radius;
}

void fill_rounded_rect(const RenderSurface& s, const Rect& r, int radius, RgbaColor c) {
    radius = std::min(radius, std::min(r.w, r.h) / 2);
    if (radius <= 0) {
        fill_rect(s, r, c);
        return;
    }
    fill_rect(s, r.x, r.y + radius, r.w, r.h - 2 * radius, c);
    for (int i = 0; i < radius; ++i) {
        for (const int py : {r.y + i, r.y + r.h - 1 - i}) {
            fill_rect(s, r.x + radius, py, r.w - 2 * radius, 1, c);
            for (int j = 0; j < radius; ++j) {
                for (const int px : {r.x + j, r.x + r.w - 1 - j}) {
                    const float d = rounded_rect_sdf(px + 0.5f, py + 0.5f, r, static_cast<float>(radius));
                    blend_pixel(s, px, py, c, to_coverage(0.5f - d));
                }
            }
        }
    }
}

void stroke_rounded_rect(const RenderSurface& s, const Rect& r, int radius, int thickness, RgbaColor c) {
    radius = std::min(radius, std::min(r.w, r.h) / 2);
    const int t = std::max(1, std::min(thickness, std::min(r.w, r.h) / 2));
    const int band = std::max(radius, t);
    fill_rect(s, r.x + band, r.y, r.w - 2 * band, t, c);
    fill_rect(s, r.x + band, r.y + r.h - t, r.w - 2 * band, t, c);
    fill_rect(s, r.x, r.y + band, t, r.h - 2 * band, c);
    fill_rect(s, r.x + r.w - t, r.y + band, t, r.h - 2 * band, c);

    const Rect inner{r.x + t, r.y + t, r.w - 2 * t, r.h - 2 * t};
    const float inner_radius = static_cast<float>(std::max(0, radius - t));
    for (int i = 0; i < band; ++i) {
        for (const int py : {r.y + i, r.y + r.h - 1 - i}) {
            for (int j = 0; j < band; ++j) {
                for (const int px : {r.x + j, r.x + r.w - 1 - j}) {
                    const float fx = px + 0.5f;
                    const float fy = py + 0.5f;
                    float cov = clamp01(0.5f - rounded_rect_sdf(fx, fy, r, static_cast<float>(radius)));
                    if (inner.w > 0 && inner.h > 0) {
                        cov -= clamp01(0.5f - rounded_rect_sdf(fx, fy, inner, inner_radius));
                    }
                    blend_pixel(s, px, py, c, to_coverage(cov));
                }
            }
        }
    }
}

void fill_circle(const RenderSurface& s, int cx, int cy, int diameter, RgbaColor c) {
    fill_rounded_rect(s, Rect{cx - diameter / 2, cy - diameter / 2, diameter, diameter}, diameter / 2, c);
}

void draw_segment(const RenderSurface& s, float x0, float y0, float x1, float y1, float thickness, RgbaColor c) {
    const float half = thickness * 0.5f;
    const int bx0 = static_cast<int>(std::floor(std::min(x0, x1) - half - 1.f));
    const int by0 = static_cast<int>(std::floor(std::min(y0, y1) - half - 1.f));
    const int bx1 = static_cast<int>(std::ceil(std::max(x0, x1) + half + 1.f));
    const int by1 = static_cast<int>(std::ceil(std::max(y0, y1) + half + 1.f));
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float len2 = dx * dx + dy * dy;
    for (int py = by0; py < by1; ++py) {
        for (int px = bx0; px < bx1; ++px) {
            const float fx = px + 0.5f;
            const float fy = py + 0.5f;
            const float t = len2 > 0.f ? clamp01(((fx - x0) * dx + (fy - y0) * dy) / len2) : 0.f;
            const float ex = fx - (x0 + t * dx);
            const float ey = fy - (y0 + t * dy);
            blend_pixel(s, px, py, c, to_coverage(half - std::sqrt(ex * ex + ey * ey) + 0.5f));
        }
    }
}

void draw_check_mark(const RenderSurface& s, int x, int y, int size, RgbaColor c) {
    const float sz = static_cast<float>(size);
    const float t = std::max(2.f, sz * 0.15f);
    draw_segment(s, x + sz * 0.08f, y + sz * 0.52f, x + sz * 0.38f, y + sz * 0.82f, t, c);
    draw_segment(s, x + sz * 0.38f, y + sz * 0.82f, x + sz * 0.94f, y + sz * 0.2f, t, c);
}

/// Download-into-tray glyph used in the header, mirroring the app icon.
void draw_update_icon(const RenderSurface& s, int cx, int cy, int radius, int thickness, RgbaColor c) {
    const float r = static_cast<float>(radius);
    const float t = static_cast<float>(thickness);
    const float x = static_cast<float>(cx);
    const float y = static_cast<float>(cy);
    draw_segment(s, x, y - r * 0.95f, x, y + r * 0.2f, t, c);
    draw_segment(s, x - r * 0.42f, y - r * 0.22f, x, y + r * 0.2f, t, c);
    draw_segment(s, x + r * 0.42f, y - r * 0.22f, x, y + r * 0.2f, t, c);
    draw_segment(s, x - r * 0.9f, y + r * 0.25f, x - r * 0.9f, y + r * 0.9f, t, c);
    draw_segment(s, x - r * 0.9f, y + r * 0.9f, x + r * 0.9f, y + r * 0.9f, t, c);
    draw_segment(s, x + r * 0.9f, y + r * 0.9f, x + r * 0.9f, y + r * 0.25f, t, c);
}

void draw_status_icon(const RenderSurface& s, int cx, int cy, int diameter, char symbol, RgbaColor c, RgbaColor symbol_color) {
    const float d = static_cast<float>(diameter);
    const float fx = static_cast<float>(cx);
    const float fy = static_cast<float>(cy);
    fill_circle(s, cx, cy, diameter, c);
    if (symbol == 'v') {
        const int size = static_cast<int>(d * 0.56f);
        draw_check_mark(s, cx - size / 2, cy - size / 2, size, symbol_color);
    } else if (symbol == '!') {
        draw_segment(s, fx, fy - d * 0.25f, fx, fy + d * 0.05f, d * 0.12f, symbol_color);
        fill_circle(s, cx, cy + static_cast<int>(d * 0.24f), std::max(2, static_cast<int>(d * 0.14f)), symbol_color);
    } else if (symbol == 'i') {
        fill_circle(s, cx, cy - static_cast<int>(d * 0.24f), std::max(2, static_cast<int>(d * 0.14f)), symbol_color);
        draw_segment(s, fx, fy - d * 0.05f, fx, fy + d * 0.25f, d * 0.12f, symbol_color);
    }
}

void blit_icon_scaled(const RenderSurface& s, const DecodedIcon& icon, const Rect& dst) {
    if (icon.width == 0 || icon.height == 0 || icon.rgba.size() < icon.width * icon.height * 4) {
        return;
    }
    // Box-filter downscale: NRO icons are 256x256 and rows show them at roughly a third of that.
    for (int dy = 0; dy < dst.h; ++dy) {
        const std::uint32_t sy0 = static_cast<std::uint32_t>(dy) * icon.height / static_cast<std::uint32_t>(dst.h);
        const std::uint32_t sy1 = std::max(sy0 + 1, static_cast<std::uint32_t>(dy + 1) * icon.height / static_cast<std::uint32_t>(dst.h));
        for (int dx = 0; dx < dst.w; ++dx) {
            const std::uint32_t sx0 = static_cast<std::uint32_t>(dx) * icon.width / static_cast<std::uint32_t>(dst.w);
            const std::uint32_t sx1 = std::max(sx0 + 1, static_cast<std::uint32_t>(dx + 1) * icon.width / static_cast<std::uint32_t>(dst.w));
            std::uint32_t acc[4] = {0, 0, 0, 0};
            for (std::uint32_t sy = sy0; sy < sy1; ++sy) {
                for (std::uint32_t sx = sx0; sx < sx1; ++sx) {
                    const std::size_t off = (static_cast<std::size_t>(sy) * icon.width + sx) * 4;
                    for (int k = 0; k < 4; ++k) acc[k] += icon.rgba[off + k];
                }
            }
            const std::uint32_t n = (sy1 - sy0) * (sx1 - sx0);
            const RgbaColor c{static_cast<std::uint8_t>(acc[0] / n), static_cast<std::uint8_t>(acc[1] / n),
                              static_cast<std::uint8_t>(acc[2] / n), static_cast<std::uint8_t>(acc[3] / n)};
            blend_pixel(s, dst.x + dx, dst.y + dy, c, 255);
        }
    }
}

std::uint32_t decode_utf8(std::string_view s, std::size_t& idx) {
    const auto b0 = static_cast<std::uint8_t>(s[idx]);
    if (b0 < 0x80) { ++idx; return b0; }
    if ((b0 & 0xE0) == 0xC0 && idx + 1 < s.size()) {
        const std::uint32_t cp = ((b0 & 0x1Fu) << 6) | (static_cast<std::uint8_t>(s[idx + 1]) & 0x3Fu);
        idx += 2;
        return cp;
    }
    if ((b0 & 0xF0) == 0xE0 && idx + 2 < s.size()) {
        const std::uint32_t cp = ((b0 & 0x0Fu) << 12) |
                                 ((static_cast<std::uint8_t>(s[idx + 1]) & 0x3Fu) << 6) |
                                 (static_cast<std::uint8_t>(s[idx + 2]) & 0x3Fu);
        idx += 3;
        return cp;
    }
    if ((b0 & 0xF8) == 0xF0 && idx + 3 < s.size()) {
        const std::uint32_t cp = ((b0 & 0x07u) << 18) |
                                 ((static_cast<std::uint8_t>(s[idx + 1]) & 0x3Fu) << 12) |
                                 ((static_cast<std::uint8_t>(s[idx + 2]) & 0x3Fu) << 6) |
                                 (static_cast<std::uint8_t>(s[idx + 3]) & 0x3Fu);
        idx += 4;
        return cp;
    }
    ++idx;
    return 0xFFFDu;
}

int centered_baseline(int y, int h, int pixel_size) {
    return y + (h + pixel_size * 7 / 10) / 2;
}

// Compact 5x7 bitmap font used only when FreeType could not load any face.
const std::uint8_t* fallback_glyph_5x7(char ch) {
    if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    struct Entry { char ch; std::uint8_t cols[5]; };
    static constexpr Entry kTable[] = {
        {' ', {0x00, 0x00, 0x00, 0x00, 0x00}}, {'-', {0x08, 0x08, 0x08, 0x08, 0x08}},
        {'.', {0x00, 0x60, 0x60, 0x00, 0x00}}, {':', {0x00, 0x36, 0x36, 0x00, 0x00}},
        {'+', {0x08, 0x08, 0x3E, 0x08, 0x08}}, {'_', {0x40, 0x40, 0x40, 0x40, 0x40}},
        {'0', {0x3E, 0x51, 0x49, 0x45, 0x3E}}, {'1', {0x00, 0x42, 0x7F, 0x40, 0x00}},
        {'2', {0x42, 0x61, 0x51, 0x49, 0x46}}, {'3', {0x21, 0x41, 0x45, 0x4B, 0x31}},
        {'4', {0x18, 0x14, 0x12, 0x7F, 0x10}}, {'5', {0x27, 0x45, 0x45, 0x45, 0x39}},
        {'6', {0x3C, 0x4A, 0x49, 0x49, 0x30}}, {'7', {0x01, 0x71, 0x09, 0x05, 0x03}},
        {'8', {0x36, 0x49, 0x49, 0x49, 0x36}}, {'9', {0x06, 0x49, 0x49, 0x29, 0x1E}},
        {'A', {0x7E, 0x11, 0x11, 0x11, 0x7E}}, {'B', {0x7F, 0x49, 0x49, 0x49, 0x36}},
        {'C', {0x3E, 0x41, 0x41, 0x41, 0x22}}, {'D', {0x7F, 0x41, 0x41, 0x22, 0x1C}},
        {'E', {0x7F, 0x49, 0x49, 0x49, 0x41}}, {'F', {0x7F, 0x09, 0x09, 0x09, 0x01}},
        {'G', {0x3E, 0x41, 0x49, 0x49, 0x7A}}, {'H', {0x7F, 0x08, 0x08, 0x08, 0x7F}},
        {'I', {0x00, 0x41, 0x7F, 0x41, 0x00}}, {'J', {0x20, 0x40, 0x41, 0x3F, 0x01}},
        {'K', {0x7F, 0x08, 0x14, 0x22, 0x41}}, {'L', {0x7F, 0x40, 0x40, 0x40, 0x40}},
        {'M', {0x7F, 0x02, 0x0C, 0x02, 0x7F}}, {'N', {0x7F, 0x04, 0x08, 0x10, 0x7F}},
        {'O', {0x3E, 0x41, 0x41, 0x41, 0x3E}}, {'P', {0x7F, 0x09, 0x09, 0x09, 0x06}},
        {'Q', {0x3E, 0x41, 0x51, 0x21, 0x5E}}, {'R', {0x7F, 0x09, 0x19, 0x29, 0x46}},
        {'S', {0x46, 0x49, 0x49, 0x49, 0x31}}, {'T', {0x01, 0x01, 0x7F, 0x01, 0x01}},
        {'U', {0x3F, 0x40, 0x40, 0x40, 0x3F}}, {'V', {0x1F, 0x20, 0x40, 0x20, 0x1F}},
        {'W', {0x3F, 0x40, 0x38, 0x40, 0x3F}}, {'X', {0x63, 0x14, 0x08, 0x14, 0x63}},
        {'Y', {0x07, 0x08, 0x70, 0x08, 0x07}}, {'Z', {0x61, 0x51, 0x49, 0x45, 0x43}},
    };
    static constexpr std::uint8_t kBox[5] = {0x7F, 0x41, 0x41, 0x41, 0x7F};
    for (const auto& e : kTable) {
        if (e.ch == ch) return e.cols;
    }
    return kBox;
}

void draw_text_fallback(const RenderSurface& s, int x, int y, int scale, std::string_view text, RgbaColor c) {
    int px = x;
    const int sc = std::max(2, scale);
    for (char ch : text) {
        const std::uint8_t* cols = fallback_glyph_5x7(ch);
        for (int col = 0; col < 5; ++col) {
            for (int row = 0; row < 7; ++row) {
                if ((cols[col] & (1u << row)) != 0) {
                    fill_rect(s, px + col * sc, y + row * sc, sc, sc, c);
                }
            }
        }
        px += 6 * sc;
    }
}

std::string format_bytes(std::uint64_t b) {
    char buf[48];
    if (b >= 1024u * 1024u) {
        std::snprintf(buf, sizeof(buf), "%.2f MiB", static_cast<double>(b) / (1024.0 * 1024.0));
    } else if (b >= 1024u) {
        std::snprintf(buf, sizeof(buf), "%.1f KiB", static_cast<double>(b) / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(b));
    }
    return std::string(buf);
}

std::vector<std::string> split_lines(std::string_view text) {
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t nl = text.find('\n', pos);
        std::string_view line = text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        out.emplace_back(line);
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return out;
}

} // namespace

FramebufferRenderer::~FramebufferRenderer() {
    clear_fonts();
}

void FramebufferRenderer::set_dimensions(std::uint32_t width, std::uint32_t height) {
    width_ = width;
    height_ = height;
}

void FramebufferRenderer::set_font_face(FontSlot slot, FT_Face face) {
    const std::size_t idx = static_cast<std::size_t>(slot);
    if (idx >= faces_.size()) return;
    if (hb_fonts_[idx]) {
        hb_font_destroy(hb_fonts_[idx]);
        hb_fonts_[idx] = nullptr;
    }
    faces_[idx] = face;
    if (face) {
        hb_fonts_[idx] = hb_ft_font_create_referenced(face);
    }
}

void FramebufferRenderer::clear_fonts() {
    for (auto*& hbf : hb_fonts_) {
        if (hbf) {
            hb_font_destroy(hbf);
            hbf = nullptr;
        }
    }
    faces_.fill(nullptr);
}

bool FramebufferRenderer::has_any_face() const {
    for (FT_Face f : faces_) {
        if (f) return true;
    }
    return false;
}

FT_Face FramebufferRenderer::find_face_for_cp(std::uint32_t cp, FontSlot& out_slot) const {
    static constexpr FontSlot kOrder[] = {
        FontSlot::Standard,
        FontSlot::FallbackSans,
        FontSlot::ChineseSimplified,
        FontSlot::ExtChineseSimplified,
        FontSlot::ChineseTraditional,
        FontSlot::Korean,
        FontSlot::FallbackThai,
        FontSlot::NintendoExt,
    };
    for (FontSlot slot : kOrder) {
        FT_Face f = faces_[static_cast<std::size_t>(slot)];
        if (f && FT_Get_Char_Index(f, cp) != 0) {
            out_slot = slot;
            return f;
        }
    }
    for (FontSlot slot : kOrder) {
        FT_Face f = faces_[static_cast<std::size_t>(slot)];
        if (f) {
            out_slot = slot;
            return f;
        }
    }
    return nullptr;
}

std::vector<FramebufferRenderer::ShapedGlyph> FramebufferRenderer::shape_text(
    std::string_view text, int pixel_size) const {
    std::vector<ShapedGlyph> out;
    if (text.empty() || !has_any_face()) return out;

    // Group contiguous codepoints sharing the same font slot for HarfBuzz shaping.
    std::size_t i = 0;
    while (i < text.size()) {
        const std::size_t run_start = i;
        FontSlot run_slot = FontSlot::Standard;
        const std::uint32_t first_cp = decode_utf8(text, i);
        FT_Face run_face = find_face_for_cp(first_cp, run_slot);
        if (!run_face) continue;

        while (i < text.size()) {
            const std::size_t next_i = i;
            FontSlot next_slot = run_slot;
            const std::uint32_t cp = decode_utf8(text, i);
            FT_Face next_face = find_face_for_cp(cp, next_slot);
            if (next_face != run_face) {
                i = next_i;
                break;
            }
        }

        const std::size_t slot_idx = static_cast<std::size_t>(run_slot);
        FT_Set_Pixel_Sizes(run_face, 0, static_cast<FT_UInt>(pixel_size));
        hb_font_t* hbf = hb_fonts_[slot_idx];
        if (!hbf) continue;
        hb_ft_font_changed(hbf);

        hb_buffer_t* buf = hb_buffer_create();
        hb_buffer_add_utf8(buf, text.data() + run_start, static_cast<int>(i - run_start), 0, -1);
        hb_buffer_guess_segment_properties(buf);
        hb_shape(hbf, buf, nullptr, 0);

        unsigned count = 0;
        const hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(buf, &count);
        const hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &count);
        for (unsigned g = 0; g < count; ++g) {
            out.push_back({
                run_face,
                infos[g].codepoint,
                pos[g].x_advance >> 6,
                pos[g].x_offset >> 6,
                pos[g].y_offset >> 6,
            });
        }
        hb_buffer_destroy(buf);
    }
    return out;
}

int FramebufferRenderer::measure_text_width(std::string_view text, int pixel_size) const {
    if (!has_any_face()) {
        return static_cast<int>(text.size()) * 6 * std::max(2, pixel_size / 10);
    }
    int w = 0;
    for (const auto& g : shape_text(text, pixel_size)) w += g.x_advance;
    return w;
}

void FramebufferRenderer::draw_text(const RenderSurface& surface,
                                    int x,
                                    int baseline_y,
                                    int pixel_size,
                                    std::string_view text,
                                    RgbaColor color,
                                    int max_width) const {
    if (text.empty()) return;
    if (!has_any_face()) {
        const int scale = std::max(2, pixel_size / 10);
        draw_text_fallback(surface, x, baseline_y - 7 * scale, scale, text, color);
        return;
    }
    int pen_x = x;
    for (const auto& g : shape_text(text, pixel_size)) {
        if (max_width > 0 && (pen_x - x + g.x_advance) > max_width) {
            break;
        }
        if (g.glyph_index != 0 &&
            FT_Load_Glyph(g.face, g.glyph_index, FT_LOAD_RENDER | FT_LOAD_NO_BITMAP) == 0 &&
            g.face->glyph->bitmap.pixel_mode == FT_PIXEL_MODE_GRAY) {
            const FT_GlyphSlot slot = g.face->glyph;
            const int gx = pen_x + g.x_offset + slot->bitmap_left;
            const int gy = baseline_y - g.y_offset - slot->bitmap_top;
            for (unsigned row = 0; row < slot->bitmap.rows; ++row) {
                const auto* src = slot->bitmap.buffer + row * static_cast<unsigned>(std::abs(slot->bitmap.pitch));
                for (unsigned col = 0; col < slot->bitmap.width; ++col) {
                    blend_pixel(surface, gx + static_cast<int>(col), gy + static_cast<int>(row), color, src[col]);
                }
            }
        }
        pen_x += g.x_advance;
    }
}

void FramebufferRenderer::draw_text_centered(const RenderSurface& surface,
                                             int center_x,
                                             int baseline_y,
                                             int pixel_size,
                                             std::string_view text,
                                             RgbaColor color,
                                             int max_width) const {
    const int w = std::min(measure_text_width(text, pixel_size), max_width);
    draw_text(surface, center_x - w / 2, baseline_y, pixel_size, text, color, max_width);
}

std::vector<std::string> FramebufferRenderer::wrap_text(std::string_view text,
                                                        int pixel_size,
                                                        int max_width) const {
    std::vector<std::string> lines;
    for (const std::string& para : split_lines(text)) {
        if (para.empty()) {
            lines.emplace_back();
            continue;
        }
        std::string current;
        std::size_t wpos = 0;
        while (wpos < para.size()) {
            const std::size_t sp = para.find(' ', wpos);
            const std::string word = para.substr(wpos, sp == std::string::npos ? std::string::npos : sp - wpos);
            std::string candidate = current.empty() ? word : (current + " " + word);
            if (!current.empty() && measure_text_width(candidate, pixel_size) > max_width) {
                lines.push_back(std::move(current));
                current = word;
            } else {
                current = std::move(candidate);
            }
            if (sp == std::string::npos) break;
            wpos = sp + 1;
        }
        if (!current.empty()) lines.push_back(std::move(current));
    }
    return lines;
}

int FramebufferRenderer::key_glyph_width(char key, int diameter) const {
    return (key == 'L' || key == 'R') ? diameter * 3 / 2 : diameter;
}

void FramebufferRenderer::draw_key_glyph(const RenderSurface& surface,
                                         int x,
                                         int cy,
                                         int diameter,
                                         char key,
                                         const ThemePalette& pal) const {
    const int w = key_glyph_width(key, diameter);
    const float d = static_cast<float>(diameter);
    const int cx = x + w / 2;
    if (key == 'L' || key == 'R') {
        fill_rounded_rect(surface, Rect{x, cy - diameter / 2, w, diameter}, diameter / 3, pal.glyph_bg);
    } else {
        fill_circle(surface, cx, cy, diameter, pal.glyph_bg);
    }
    if (key == '+') {
        const float fx = static_cast<float>(cx);
        const float fy = static_cast<float>(cy);
        draw_segment(surface, fx - d * 0.26f, fy, fx + d * 0.26f, fy, d * 0.12f, pal.glyph_fg);
        draw_segment(surface, fx, fy - d * 0.26f, fx, fy + d * 0.26f, d * 0.12f, pal.glyph_fg);
        return;
    }
    const char label[2] = {key, '\0'};
    const int px = static_cast<int>(d * 0.62f);
    const int lw = measure_text_width(label, px);
    draw_text(surface, cx - lw / 2, cy + px * 36 / 100, px, label, pal.glyph_fg);
}

void FramebufferRenderer::draw_hints(const RenderSurface& surface,
                                     const Rect& footer,
                                     const std::vector<Hint>& hints,
                                     const ThemePalette& pal) const {
    const auto sc = [&surface](int v) { return scale_px(v, surface.height); };
    const int d = sc(36);
    const int gap = sc(10);
    const int spacing = sc(44);
    const int px = sc(28);
    const int cy = footer.y + footer.h / 2;
    int right = footer.x + footer.w - sc(66);
    for (auto it = hints.rbegin(); it != hints.rend(); ++it) {
        const int label_w = measure_text_width(it->label, px);
        const int gw = key_glyph_width(it->key, d);
        const int x0 = right - label_w - gap - gw;
        draw_key_glyph(surface, x0, cy, d, it->key, pal);
        draw_text(surface, x0 + gw + gap, centered_baseline(footer.y, footer.h, px), px, it->label, pal.text_primary);
        right = x0 - spacing;
    }
}

void FramebufferRenderer::draw_dialog_content(const RenderSurface& surface,
                                              const Rect& area,
                                              const std::vector<DialogItem>& items,
                                              const ThemePalette& pal,
                                              RgbaColor surface_color,
                                              float progress) const {
    const auto sc = [&surface](int v) { return scale_px(v, surface.height); };
    const int icon_d = sc(72);
    const int title_px = sc(36);
    const int title_lh = sc(52);
    const int note_px = sc(24);
    const int note_lh = sc(36);
    const int bar_h = sc(12);
    const int max_w = area.w - 2 * sc(64);
    const int cx = area.x + area.w / 2;

    std::vector<std::vector<std::string>> wrapped(items.size());
    int total_h = 0;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const DialogItem& item = items[i];
        switch (item.kind) {
        case DialogItem::Kind::Icon: total_h += icon_d + sc(24); break;
        case DialogItem::Kind::Title:
            wrapped[i] = wrap_text(item.text, title_px, max_w);
            total_h += static_cast<int>(wrapped[i].size()) * title_lh;
            break;
        case DialogItem::Kind::Note:
            wrapped[i] = wrap_text(item.text, note_px, max_w);
            total_h += static_cast<int>(wrapped[i].size()) * note_lh;
            break;
        case DialogItem::Kind::Progress: total_h += bar_h; break;
        case DialogItem::Kind::Gap: total_h += item.gap; break;
        }
    }

    int y = area.y + std::max(sc(24), (area.h - total_h) / 2);
    for (std::size_t i = 0; i < items.size(); ++i) {
        const DialogItem& item = items[i];
        switch (item.kind) {
        case DialogItem::Kind::Icon:
            draw_status_icon(surface, cx, y + icon_d / 2, icon_d, item.symbol, item.color, surface_color);
            y += icon_d + sc(24);
            break;
        case DialogItem::Kind::Title:
            for (const std::string& line : wrapped[i]) {
                draw_text_centered(surface, cx, centered_baseline(y, title_lh, title_px), title_px, line, pal.text_primary, max_w);
                y += title_lh;
            }
            break;
        case DialogItem::Kind::Note:
            for (const std::string& line : wrapped[i]) {
                draw_text_centered(surface, cx, centered_baseline(y, note_lh, note_px), note_px, line, item.color, max_w);
                y += note_lh;
            }
            break;
        case DialogItem::Kind::Progress: {
            const Rect track{cx - max_w / 2, y, max_w, bar_h};
            fill_rounded_rect(surface, track, bar_h / 2, pal.list_rule);
            const int fill_w = static_cast<int>(static_cast<float>(track.w) * clamp01(progress));
            if (fill_w > 0) {
                fill_rounded_rect(surface, Rect{track.x, track.y, std::max(bar_h, fill_w), bar_h}, bar_h / 2, pal.accent);
            }
            y += bar_h;
            break;
        }
        case DialogItem::Kind::Gap: y += item.gap; break;
        }
    }
}

void FramebufferRenderer::draw_dialog_frame(const RenderSurface& surface, const Rect& box, const ThemePalette& pal) const {
    const auto sc = [&surface](int v) { return scale_px(v, surface.height); };
    fill_rect(surface, 0, 0, static_cast<int>(surface.width), static_cast<int>(surface.height), pal.modal_scrim);
    const int radius = sc(10);
    const int spread = sc(18);
    for (int i = 1; i <= spread; ++i) {
        const float k = 1.f - static_cast<float>(i) / static_cast<float>(spread + 1);
        const Rect ring{box.x - i, box.y - i + sc(4), box.w + 2 * i, box.h + 2 * i};
        stroke_rounded_rect(surface, ring, radius + i, 1, with_alpha(pal.highlight_shadow, static_cast<std::uint8_t>(60.f * k * k)));
    }
    fill_rounded_rect(surface, box, radius, pal.dialog_bg);
}

void FramebufferRenderer::draw_dialog_button(const RenderSurface& surface,
                                             const Rect& rect,
                                             std::string_view label,
                                             bool focused,
                                             const ThemePalette& pal) const {
    const auto sc = [&surface](int v) { return scale_px(v, surface.height); };
    if (focused) {
        const int inset = sc(8);
        const Rect frame{rect.x + inset, rect.y + inset, rect.w - 2 * inset, rect.h - 2 * inset};
        fill_rounded_rect(surface, frame, sc(6), pal.highlight_bg);
        stroke_rounded_rect(surface, frame, sc(6), sc(5), pal.highlight);
    }
    const int px = sc(30);
    draw_text_centered(surface, rect.x + rect.w / 2, centered_baseline(rect.y, rect.h, px), px, label, pal.accent, rect.w - sc(48));
}

void FramebufferRenderer::render_header(const RenderSurface& s,
                                        const UpdaterView& view,
                                        const ThemePalette& pal,
                                        const UiLayout& lay) const {
    const auto sc = [&s](int v) { return scale_px(v, s.height); };
    const int w = static_cast<int>(s.width);
    const int rule_t = std::max(1, sc(1));

    draw_update_icon(s, sc(92), sc(68), sc(24), std::max(2, sc(4)), pal.text_primary);
    draw_text(s, sc(140), sc(88), sc(42), "KaiUpdater", pal.text_primary);

    const std::string version = "v" + view.app_version;
    const int version_px = sc(24);
    const int version_w = measure_text_width(version, version_px);
    draw_text(s, w - sc(66) - version_w, sc(88), version_px, version, pal.text_faint);

    fill_rect(s, sc(45), lay.header.y + lay.header.h - rule_t, w - sc(90), rule_t, pal.header_rule);
}

void FramebufferRenderer::render_sidebar(const RenderSurface& s,
                                         const UpdaterView& view,
                                         const ThemePalette& pal,
                                         const UiLayout& lay) const {
    const auto sc = [&s](int v) { return scale_px(v, s.height); };
    const int rule_t = std::max(1, sc(1));
    const Rect& tab = lay.sidebar_tab;

    fill_rect(s, lay.sidebar, pal.sidebar);

    fill_rounded_rect(s, Rect{tab.x, tab.y + sc(16), sc(6), tab.h - sc(32)}, sc(3), pal.accent);
    const int tab_px = sc(30);
    draw_text(s, tab.x + sc(26), centered_baseline(tab.y, tab.h, tab_px), tab_px, "Software Updates", pal.accent, tab.w - sc(30));

    const int rule_y = tab.y + tab.h + sc(24);
    fill_rect(s, tab.x, rule_y, tab.w, rule_t, pal.list_rule);

    const auto pending = view.update_count;
    const std::string apps_value = std::to_string(view.total_count) + " apps" +
        (pending > 0 ? "  ·  " + std::to_string(pending) + " updates" : "");

    struct Item { const char* label; std::string value; RgbaColor color; };
    const Item items[] = {
        {"Managed Apps", apps_value, pending > 0 ? pal.accent : pal.text_primary},
        {"Network", view.network_connected ? "Connected" : "Not connected",
         view.network_connected ? pal.text_primary : pal.warning},
        {"GitHub API", view.rate_limit_label.empty() ? "Not checked yet" : view.rate_limit_label,
         view.rate_limit_label.empty() ? pal.text_faint : pal.text_primary},
    };
    int y = rule_y + sc(64);
    for (const Item& item : items) {
        draw_text(s, tab.x, y, sc(24), item.label, pal.text_secondary, tab.w);
        draw_text(s, tab.x, y + sc(44), sc(30), item.value, item.color, tab.w);
        y += sc(104);
    }

    if (!view.banner.empty()) {
        const Rect& banner = lay.banner;
        fill_rect(s, banner.x, banner.y, banner.w, rule_t, pal.list_rule);
        const int icon_d = sc(32);
        const int text_x = banner.x + icon_d + sc(16);
        const int line_h = sc(34);
        const int text_px = sc(24);
        const int top = banner.y + sc(28);
        draw_status_icon(s, banner.x + icon_d / 2, top + line_h / 2, icon_d,
                         view.recovery_required ? '!' : 'i',
                         view.recovery_required ? pal.error : pal.accent, pal.sidebar);
        int line_top = top;
        for (const std::string& line : wrap_text(view.banner, text_px, banner.x + banner.w - text_x)) {
            if (line_top + line_h > banner.y + banner.h) break;
            draw_text(s, text_x, centered_baseline(line_top, line_h, text_px), text_px, line, pal.text_primary);
            line_top += line_h;
        }
    }
}

void FramebufferRenderer::render_list(const RenderSurface& s,
                                      const UpdaterView& view,
                                      const ThemePalette& pal,
                                      const UiLayout& lay) const {
    const auto sc = [&s](int v) { return scale_px(v, s.height); };
    const int rule_t = std::max(1, sc(1));
    const int inset = sc(24);
    const int small_px = sc(24);
    const int name_px = sc(30);
    const int sub_px = sc(22);

    const int header_baseline = lay.section_header.y + sc(34);
    for (std::size_t i = 0; i < static_cast<std::size_t>(InventoryFilter::Count); ++i) {
        const auto filter = static_cast<InventoryFilter>(i);
        const auto rect = lay.filter_rect(i);
        const bool active = view.active_filter == filter;
        if (active) fill_rounded_rect(s, {rect.x + sc(4), rect.y, rect.w - sc(8), rect.h}, sc(18), pal.highlight_bg);
        draw_text_centered(s, rect.x + rect.w / 2, header_baseline, small_px, inventory_filter_label(filter),
                           active ? pal.accent : pal.text_secondary, rect.w - sc(12));
    }

    if (view.rows.empty()) {
        std::vector<DialogItem> items;
        if (view.busy) {
            items = {{DialogItem::Kind::Title, "Loading apps...", {}, 0, 0}};
        } else {
            items = {
                {DialogItem::Kind::Icon, {}, pal.text_faint, 'i', 0},
                {DialogItem::Kind::Title, view.active_filter == InventoryFilter::All ?
                    "No apps to manage" : "No apps in this filter", {}, 0, 0},
                {DialogItem::Kind::Gap, {}, {}, 0, sc(8)},
                {DialogItem::Kind::Note, view.active_filter == InventoryFilter::All ?
                    "Press Minus to add an app from GitHub." : "Press L or R to change filters.",
                    pal.text_secondary, 0, 0},
            };
        }
        draw_dialog_content(s, lay.list_area, items, pal, pal.background, 0.f);
        return;
    }

    std::size_t shown = 0;
    for (std::size_t vi = 0; vi < lay.visible_rows && view.scroll_offset + vi < view.rows.size(); ++vi) {
        const Rect r = lay.row_rect(vi);
        fill_rect(s, r.x, r.y, r.w, rule_t, pal.list_rule);
        ++shown;
    }
    if (shown > 0) {
        const Rect last = lay.row_rect(shown - 1);
        fill_rect(s, last.x, last.y + last.h, last.w, rule_t, pal.list_rule);
    }

    for (std::size_t vi = 0; vi < shown; ++vi) {
        const std::size_t idx = view.scroll_offset + vi;
        const UiAppRow& row = view.rows[idx];
        const Rect r = lay.row_rect(vi);

        if (idx == view.selected) {
            const Rect frame{r.x - sc(4), r.y - sc(2), r.w + sc(8), r.h + sc(4)};
            const int radius = sc(4);
            const int spread = sc(12);
            const float peak = view.dark_theme ? 80.f : 34.f;
            for (int k = 1; k <= spread; ++k) {
                const float f = 1.f - static_cast<float>(k) / static_cast<float>(spread + 1);
                const Rect ring{frame.x - k, frame.y - k + sc(2), frame.w + 2 * k, frame.h + 2 * k};
                stroke_rounded_rect(s, ring, radius + k, 1, with_alpha(pal.highlight_shadow, static_cast<std::uint8_t>(peak * f * f)));
            }
            fill_rounded_rect(s, frame, radius, pal.highlight_bg);
            stroke_rounded_rect(s, frame, radius, sc(5), pal.highlight);
        }

        const int icon_sz = sc(76);
        const Rect icon_rect{r.x + inset, r.y + (r.h - icon_sz) / 2, icon_sz, icon_sz};
        if (row.icon && !row.icon->rgba.empty()) {
            blit_icon_scaled(s, *row.icon, icon_rect);
        } else {
            fill_rect(s, icon_rect, pal.list_rule);
            const std::string initial = row.name.empty() ? std::string("?") : row.name.substr(0, 1);
            draw_text_centered(s, icon_rect.x + icon_sz / 2, centered_baseline(icon_rect.y, icon_sz, sc(36)), sc(36),
                               initial, pal.text_secondary, icon_sz);
        }

        int right_edge = r.x + r.w - sc(30);
        const bool up_to_date = row.status == UpdateStatus::UpToDate &&
            (!row.catalog_status || *row.catalog_status == CatalogAppStatus::UpToDate);
        if (row.status == UpdateStatus::UpToDate) {
            const int check = sc(30);
            draw_check_mark(s, right_edge - check, r.y + (r.h - check) / 2, check, pal.accent);
            right_edge -= check + sc(18);
        }
        const char* label = up_to_date ? "" :
            row.catalog_status ? catalog_app_status_label(*row.catalog_status) : update_status_label(row.status);
        const int label_w = up_to_date ? 0 : measure_text_width(label, small_px);
        if (!up_to_date) {
            draw_text(s, right_edge - label_w, centered_baseline(r.y, r.h, small_px), small_px, label, status_color(row.status, pal));
        }

        const int text_x = icon_rect.x + icon_sz + sc(28);
        const int text_w = std::max(sc(160), right_edge - label_w - sc(32) - text_x);
        draw_text(s, text_x, r.y + sc(50), name_px, row.name, pal.text_primary, text_w);

        const auto local = row.local_version.empty() ?
            (row.installed ? (row.repo.empty() && !row.show_target_in_list ? row.target_rel : "Version unavailable") :
            "Not installed") : row.local_version;
        const auto& source = row.show_target_in_list ? row.target_rel : row.repo;
        const std::string from = (source.empty() || (row.local_hash_only && !row.show_target_in_list)
            ? "" : source + "  ·  ") + (row.local_hash_only ? std::string(kLocalHashOnlyLabel) : local);
        const int sub_y = r.y + sc(86);
        draw_text(s, text_x, sub_y, sub_px, from, row.local_hash_only ? pal.warning : pal.text_faint, text_w);
        if (!row.local_hash_only && !row.remote_version.empty() && is_actionable(row.status)) {
            const int from_w = measure_text_width(from, sub_px);
            const int arrow_w = sc(22);
            const float ax0 = static_cast<float>(text_x + from_w + sc(14));
            const float ay = static_cast<float>(sub_y - sub_px * 35 / 100);
            const float at = static_cast<float>(std::max(1, sc(2)));
            const float head = static_cast<float>(sc(6));
            draw_segment(s, ax0, ay, ax0 + arrow_w, ay, at, pal.text_faint);
            draw_segment(s, ax0 + arrow_w - head, ay - head, ax0 + arrow_w, ay, at, pal.text_faint);
            draw_segment(s, ax0 + arrow_w - head, ay + head, ax0 + arrow_w, ay, at, pal.text_faint);
            const int to_x = static_cast<int>(ax0) + arrow_w + sc(14);
            draw_text(s, to_x, sub_y, sub_px, row.remote_version, pal.text_secondary, std::max(0, text_x + text_w - to_x));
        }
    }

    if (view.rows.size() > lay.visible_rows && lay.visible_rows > 0) {
        const Rect& track = lay.scrollbar_track;
        const std::size_t total = view.rows.size();
        const int thumb_h = std::max(sc(48), static_cast<int>((static_cast<long long>(track.h) * lay.visible_rows) / total));
        const std::size_t max_scroll = total - lay.visible_rows;
        const int travel = track.h - thumb_h;
        const std::size_t offset = std::min(view.scroll_offset, max_scroll);
        const int thumb_y = track.y + static_cast<int>((static_cast<long long>(travel) * offset) / max_scroll);
        fill_rounded_rect(s, Rect{track.x, thumb_y, track.w, thumb_h}, track.w / 2, pal.text_faint);
    }
}

void FramebufferRenderer::render_footer(const RenderSurface& s,
                                        const UpdaterView& view,
                                        const ThemePalette& pal,
                                        const UiLayout& lay) const {
    const auto sc = [&s](int v) { return scale_px(v, s.height); };
    fill_rect(s, sc(45), lay.footer.y, lay.footer.w - sc(90), std::max(1, sc(1)), pal.header_rule);

    std::vector<Hint> hints;
    switch (view.modal) {
    case ModalKind::SourceMenu:
    case ModalKind::AssetPicker:
    case ModalKind::ConfirmAction:
        hints = {{'A', "OK"}, {'B', "Cancel"}};
        break;
    case ModalKind::ReleaseNotes:
        hints = {{'B', "Close"}};
        break;
    case ModalKind::Diagnostics:
        hints = {{'X', "Verify"}, {'B', "Close"}};
        break;
    case ModalKind::LoadingInventory:
        hints = {{'+', "Exit"}};
        break;
    case ModalKind::Progress:
        hints = {{'B', "Cancel"}};
        break;
    case ModalKind::Error:
        hints = {{'A', "OK"}};
        break;
    case ModalKind::None:
        if (view.busy) {
            hints = {{'B', "Cancel"}, {'+', "Exit"}};
        } else {
            if (!view.rows.empty()) {
                const auto& row = view.rows[std::min(view.selected, view.rows.size() - 1)];
                hints.push_back({'A', row.catalog_status == CatalogAppStatus::SourceConfirmationRequired
                    ? "Confirm Source" : row.catalog_status == CatalogAppStatus::Unidentified
                    ? "Bind Source" : row.can_select_asset ? "Select Asset" : primary_action_label(row.status)});
            }
            hints.insert(hints.end(), {{'X', "Check All"}, {'Y', "Update All"}, {'-', "Manage Sources"}, {'+', "Exit"}});
        }
        break;
    }
    draw_hints(s, lay.footer, hints, pal);
}

void FramebufferRenderer::render_release_notes(const RenderSurface& s,
                                               const UpdaterView& view,
                                               const ThemePalette& pal,
                                               const UiLayout& lay) const {
    const auto sc = [&s](int v) { return scale_px(v, s.height); };
    const Rect& box = lay.notes_box;
    const Rect& button = lay.notes_close_btn;
    const int rule_t = std::max(1, sc(1));
    const RgbaColor rule = with_alpha(pal.text_faint, 110);
    const int pad = sc(56);
    const int title_px = sc(34);
    const int body_px = sc(24);
    const int line_h = sc(36);

    draw_text_centered(s, box.x + box.w / 2, box.y + sc(66), title_px, view.modal_title, pal.text_primary, box.w - 2 * pad);
    const int body_top = box.y + sc(100);
    fill_rect(s, box.x + pad, body_top, box.w - 2 * pad, rule_t, rule);

    struct Line { std::string text; bool heading; };
    std::vector<Line> lines;
    for (std::string para : split_lines(view.modal_body)) {
        bool heading = false;
        if (!para.empty() && para[0] == '#') {
            para.erase(0, para.find_first_not_of('#'));
            heading = true;
        } else if (para.rfind("- ", 0) == 0 || para.rfind("* ", 0) == 0) {
            para = "•  " + para.substr(2);
        }
        para.erase(0, std::min(para.find_first_not_of(' '), para.size()));
        if (para.empty()) {
            lines.push_back({{}, false});
            continue;
        }
        for (std::string& l : wrap_text(para, body_px, box.w - 2 * pad)) lines.push_back({std::move(l), heading});
    }

    const int area_top = body_top + sc(20);
    const int area_bottom = button.y - sc(16);
    const std::size_t per_page = static_cast<std::size_t>(std::max(1, (area_bottom - area_top) / line_h));
    const std::size_t max_start = lines.size() > per_page ? lines.size() - per_page : 0;
    const std::size_t start = std::min(static_cast<std::size_t>(std::max(0, view.notes_scroll)), max_start);
    int y = area_top;
    for (std::size_t i = start; i < lines.size() && i < start + per_page; ++i) {
        draw_text(s, box.x + pad, centered_baseline(y, line_h, body_px), body_px, lines[i].text,
                  lines[i].heading ? pal.text_primary : pal.text_secondary, box.w - 2 * pad);
        y += line_h;
    }
    if (max_start > 0) {
        const Rect track{box.x + box.w - sc(28), area_top, sc(6), area_bottom - area_top};
        const int thumb_h = std::max(sc(40), static_cast<int>((static_cast<long long>(track.h) * per_page) / lines.size()));
        const int thumb_y = track.y + static_cast<int>((static_cast<long long>(track.h - thumb_h) * start) / max_start);
        fill_rounded_rect(s, Rect{track.x, thumb_y, track.w, thumb_h}, track.w / 2, pal.text_faint);
    }

    fill_rect(s, box.x, button.y, box.w, rule_t, rule);
    draw_dialog_button(s, button, "Close", true, pal);
}

void FramebufferRenderer::render_modal(const RenderSurface& s,
                                       const UpdaterView& view,
                                       const ThemePalette& pal,
                                       const UiLayout& lay) const {
    const auto sc = [&s](int v) { return scale_px(v, s.height); };
    const Rect& box = lay.modal_box;
    const int rule_t = std::max(1, sc(1));
    const RgbaColor rule = with_alpha(pal.text_faint, 110);
    const DialogItem gap{DialogItem::Kind::Gap, {}, {}, 0, sc(14)};

    if (view.modal == ModalKind::ReleaseNotes || view.modal == ModalKind::Diagnostics) {
        draw_dialog_frame(s, lay.notes_box, pal);
        render_release_notes(s, view, pal, lay);
        return;
    }
    draw_dialog_frame(s, box, pal);

    std::vector<DialogItem> items;
    auto add_body = [&](RgbaColor color) {
        for (const std::string& line : split_lines(view.modal_body)) {
            if (line.empty()) continue;
            const bool warn = line.rfind("WARNING", 0) == 0;
            items.push_back({DialogItem::Kind::Note, line, warn ? pal.warning : color, 0, 0});
        }
    };

    const bool loading = view.modal == ModalKind::LoadingInventory;
    if (loading || view.modal == ModalKind::Progress) {
        const auto completed = loading ? view.progress_step : view.progress_bytes;
        const auto total = loading ? view.progress_steps : view.progress_total;
        const float frac = total > 0 ? static_cast<float>(completed) / static_cast<float>(total) : 0.f;
        items.push_back({DialogItem::Kind::Title, view.modal_title, {}, 0, 0});
        items.push_back({DialogItem::Kind::Gap, {}, {}, 0, sc(36)});
        items.push_back({DialogItem::Kind::Progress, {}, {}, 0, 0});
        items.push_back({DialogItem::Kind::Gap, {}, {}, 0, sc(20)});
        if (!loading) {
            const std::string stats = format_bytes(completed) + (total > 0 ? " / " + format_bytes(total) : "");
            items.push_back({DialogItem::Kind::Note, stats, pal.text_primary, 0, 0});
        }
        add_body(pal.text_secondary);
        draw_dialog_content(s, box, items, pal, pal.dialog_bg, frac);
        return;
    }

    if (view.modal == ModalKind::SourceMenu || view.modal == ModalKind::AssetPicker) {
        draw_text_centered(s, box.x + box.w / 2, box.y + sc(66), sc(36), view.modal_title, pal.text_primary, box.w);
        const auto first = view.menu_selected / UiLayout::menu_capacity * UiLayout::menu_capacity;
        for (std::size_t i = 0; i < UiLayout::menu_capacity && first + i < view.menu_items.size(); ++i) {
            const auto index = first + i;
            draw_dialog_button(s, lay.source_menu_item_rect(i), view.menu_items[index], view.menu_selected == index, pal);
        }
        if (view.menu_items.size() > UiLayout::menu_capacity) {
            const auto position = std::to_string(view.menu_selected + 1) + " / " + std::to_string(view.menu_items.size());
            draw_text(s, box.x + box.w - sc(110), box.y + sc(66), sc(23), position, pal.text_secondary, sc(85));
        }
        fill_rect(s, box.x, lay.modal_close_btn.y, box.w, rule_t, rule);
        draw_dialog_button(s, lay.modal_close_btn, "Close", false, pal);
        return;
    }

    if (view.modal == ModalKind::ConfirmAction) {
        const Rect& confirm = lay.modal_confirm_btn;
        const int pad = sc(52);
        const int title_px = sc(38);
        const int body_px = sc(25);
        const int top = box.y + sc(95);
        const int line_h = sc(34);
        const int capacity = std::max(1, (confirm.y - top - sc(16)) / line_h);
        draw_text_centered(s, box.x + box.w / 2, box.y + sc(65), title_px,
                           view.modal_title, pal.text_primary, box.w - 2 * pad);
        std::vector<std::string> lines;
        for (const auto& paragraph : split_lines(view.modal_body)) {
            for (auto& line : wrap_text(paragraph, body_px, box.w - 2 * pad)) lines.push_back(std::move(line));
        }
        const int last = std::max(0, static_cast<int>(lines.size()) - capacity);
        const int start = std::min(view.notes_scroll, last);
        for (int i = 0; i < capacity && start + i < static_cast<int>(lines.size()); ++i) {
            const auto& line = lines[start + i];
            draw_text(s, box.x + pad, centered_baseline(top + i * line_h, line_h, body_px), body_px,
                      line, (line.starts_with("WARNING") || line.find(kLocalHashOnlyLabel) != std::string::npos) ? pal.warning : pal.text_secondary, box.w - 2 * pad);
        }
        if (last > 0) {
            const int thumb_h = sc(36);
            const int track = capacity * line_h;
            fill_rounded_rect(s, {box.x + box.w - sc(24), top + (track - thumb_h) * start / last,
                                  sc(6), thumb_h}, sc(3), pal.text_faint);
        }
        fill_rect(s, box.x, confirm.y, box.w, rule_t, rule);
        fill_rect(s, confirm.x, confirm.y + sc(22), rule_t, confirm.h - sc(44), rule);
        draw_dialog_button(s, lay.modal_cancel_btn, "Cancel", !view.modal_focus_confirm, pal);
        draw_dialog_button(s, confirm, view.modal_confirm_label, view.modal_focus_confirm, pal);
        return;
    }

    const Rect& button = lay.modal_close_btn;
    items.push_back({DialogItem::Kind::Icon, {}, pal.error, '!', 0});
    items.push_back({DialogItem::Kind::Title, view.modal_title, {}, 0, 0});
    items.push_back(gap);
    add_body(pal.text_secondary);
    draw_dialog_content(s, Rect{box.x, box.y, box.w, button.y - box.y}, items, pal, pal.dialog_bg, 0.f);
    fill_rect(s, box.x, button.y, box.w, rule_t, rule);
    draw_dialog_button(s, button, "OK", true, pal);
}

void FramebufferRenderer::render_init_error(const RenderSurface& s, const UpdaterView& view) const {
    const ThemePalette& pal = palette_for(true);
    const UiLayout lay = compute_ui_layout(s.width, s.height);
    const auto sc = [&s](int v) { return scale_px(v, s.height); };
    const int w = static_cast<int>(s.width);
    const int h = static_cast<int>(s.height);

    fill_rect(s, 0, 0, w, h, pal.background);
    render_header(s, view, pal, lay);

    char detail[160] = {};
    std::snprintf(detail, sizeof(detail), "Stage: %s   Result: 0x%08X", view.init_error_stage.c_str(), view.init_error_code);
    const int cx = w / 2;
    const int cy = h / 2;
    draw_status_icon(s, cx, cy - sc(110), sc(72), '!', pal.error, pal.background);
    draw_text_centered(s, cx, cy + sc(12), sc(36), "Service initialization failed", pal.text_primary, w);
    draw_text_centered(s, cx, cy + sc(70), sc(26), detail, pal.text_secondary, w);

    fill_rect(s, sc(45), lay.footer.y, w - sc(90), std::max(1, sc(1)), pal.header_rule);
    draw_hints(s, lay.footer, {{'+', "Exit"}}, pal);
}

void FramebufferRenderer::render(std::uint8_t* buffer,
                                 std::uint32_t stride,
                                 const UpdaterView& view) const {
    if (!buffer || width_ == 0 || height_ == 0) return;
    const RenderSurface s{buffer, stride, width_, height_};
    if (view.init_error) {
        render_init_error(s, view);
        return;
    }

    const ThemePalette& pal = palette_for(view.dark_theme);
    const UiLayout lay = compute_ui_layout(width_, height_);

    fill_rect(s, 0, 0, static_cast<int>(width_), static_cast<int>(height_), pal.background);
    render_header(s, view, pal, lay);
    render_sidebar(s, view, pal, lay);
    render_list(s, view, pal, lay);
    render_footer(s, view, pal, lay);
    if (view.modal != ModalKind::None) {
        render_modal(s, view, pal, lay);
    }
}

} // namespace kaiupdater
