#include "ui/nvg_util.hpp"
#include "app.hpp"
#include "log.hpp"
#include <cstddef>
#include <cstdio>
#include <cstdarg>
#include <array>
#include <utility>
#include <algorithm>
#include <cmath>

namespace sphaira::ui::gfx {
namespace {

constexpr auto ALIGN_HOR = NVG_ALIGN_LEFT|NVG_ALIGN_CENTER|NVG_ALIGN_RIGHT;
constexpr auto ALIGN_VER = NVG_ALIGN_TOP|NVG_ALIGN_MIDDLE|NVG_ALIGN_BOTTOM|NVG_ALIGN_BASELINE;

constexpr std::array buttons = {
    std::pair{Button::A, "\uE0E0"},
    std::pair{Button::B, "\uE0E1"},
    std::pair{Button::X, "\uE0E2"},
    std::pair{Button::Y, "\uE0E3"},
    std::pair{Button::L, "\uE0E4"},
    std::pair{Button::R, "\uE0E5"},
    std::pair{Button::L2, "\uE0E6"},
    std::pair{Button::R2, "\uE0E7"},
    std::pair{Button::UP, "\uE0EB"},
    std::pair{Button::DOWN, "\uE0EC"},
    std::pair{Button::LEFT, "\uE0ED"},
    std::pair{Button::RIGHT, "\uE0EE"},
    std::pair{Button::START, "\uE0EF"},
    std::pair{Button::SELECT, "\uE0F0"},
    // std::pair{Button::LS, "\uE101"},
    // std::pair{Button::RS, "\uE102"},
    std::pair{Button::L3, "\uE104"},
    std::pair{Button::R3, "\uE105"},
};

// software based clipping, saves a few cpu cycles.
bool ClipRect(float x, float y) {
    return x >= SCREEN_WIDTH || y >= SCREEN_HEIGHT;
}

bool ClipText(float x, float y, int align) {
    if ((!(align & ALIGN_HOR) || (align & NVG_ALIGN_LEFT)) && x >= SCREEN_WIDTH) {
        return true;
    }

    if ((!(align & ALIGN_VER) || (align & NVG_ALIGN_TOP)) && y >= SCREEN_HEIGHT) {
        return true;
    }

    return false;
}

// NEW ---------------------
void drawRectIntenal(NVGcontext* vg, const Vec4& v, const NVGcolor& c, float rounded) {
    if (ClipRect(v.x, v.y)) {
        return;
    }

    const bool sharp = rounded < 0.1f;
    if (sharp) {
        nvgShapeAntiAlias(vg, 0);
    }

    nvgBeginPath(vg);
    if (sharp) {
        nvgRect(vg, v.x, v.y, v.w, v.h);
    } else {
        nvgRoundedRect(vg, v.x, v.y, v.w, v.h, rounded);
    }
    nvgFillColor(vg, c);
    nvgFill(vg);

    if (sharp) {
        nvgShapeAntiAlias(vg, 1);
    }
}

void drawRectIntenal(NVGcontext* vg, const Vec4& v, const NVGpaint& p, float rounded) {
    if (ClipRect(v.x, v.y)) {
        return;
    }

    const bool sharp = rounded < 0.1f;
    if (sharp) {
        nvgShapeAntiAlias(vg, 0);
    }

    nvgBeginPath(vg);
    if (sharp) {
        nvgRect(vg, v.x, v.y, v.w, v.h);
    } else {
        nvgRoundedRect(vg, v.x, v.y, v.w, v.h, rounded);
    }
    nvgFillPaint(vg, p);
    nvgFill(vg);

    if (sharp) {
        nvgShapeAntiAlias(vg, 1);
    }
}

// Switch 2 cursor, matching Ultrahand's colour wheel (libultrahand makeSwitch2Wheel):
// four anchors a quarter turn apart, the wheel turning clockwise once every 6s.
// Anchor 1 (ice) and 3 (pink) pulse between a bright and a deep value four times
// a turn; anchor 0 (blue) and 2 (periwinkle) stay fixed.
// Values are Ultrahand's s2_highlight_color_* defaults.
struct S2Rgb { float r, g, b; };
constexpr S2Rgb S2_BLUE        {0x00, 0x66, 0xFF}; // s2_highlight_color_1
constexpr S2Rgb S2_PERIWINKLE  {0x88, 0x77, 0xFF}; // s2_highlight_color_2
constexpr S2Rgb S2_ICE         {0xEE, 0xFF, 0xFF}; // s2_highlight_color_3
constexpr S2Rgb S2_ICE_DEEP    {0xAA, 0xEE, 0xFF}; // s2_highlight_color_3_deep
constexpr S2Rgb S2_PINK        {0xFF, 0xDD, 0xDD}; // s2_highlight_color_4
constexpr S2Rgb S2_PINK_DEEP   {0xFF, 0xBB, 0xBB}; // s2_highlight_color_4_deep
constexpr double S2_TURN_SECONDS = 6.0;
constexpr double S2_PINK_LAG = 0.2;

struct S2Wheel {
    S2Rgb c[4]; // [0] blue, [1] ice, [2] periwinkle, [3] pink
    float rot;  // [0, 1)
};

S2Rgb s2Lerp(const S2Rgb& a, const S2Rgb& b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

S2Wheel s2MakeWheel() {
    const double t_s = armTicksToNs(armGetSystemTick()) / 1'000'000'000.0;
    const double rot = std::fmod(t_s, S2_TURN_SECONDS) / S2_TURN_SECONDS;
    const float ice_t = (std::cos(2.0 * M_PI * (4.0 * rot)) + 1.0) * 0.5;
    const float pink_t = (std::cos(2.0 * M_PI * (4.0 * rot - S2_PINK_LAG)) + 1.0) * 0.5;

    S2Wheel w;
    w.c[0] = S2_BLUE;
    w.c[1] = s2Lerp(S2_ICE, S2_ICE_DEEP, ice_t);
    w.c[2] = S2_PERIWINKLE;
    w.c[3] = s2Lerp(S2_PINK, S2_PINK_DEEP, pink_t);
    w.rot = (float)rot;
    return w;
}

// s runs clockwise round the ring: 0 top left corner, .25 top right,
// .5 bottom right, .75 bottom left; every side gets an equal quarter.
S2Rgb s2At(const S2Wheel& w, float s) {
    s -= w.rot;
    s -= std::floor(s);
    const float seg = s * 4.F;
    const int i = (int)seg & 3;
    const float f = seg - std::floor(seg);
    return s2Lerp(w.c[(i + 3) & 3], w.c[i], f);
}

NVGcolor s2Colour(const S2Rgb& c, float alpha = 1.F) {
    return nvgRGBAf(c.r / 255.F, c.g / 255.F, c.b / 255.F, alpha);
}

// One straight side of the ring, from s0 at (ax,ay) to s0+.25 at (bx,by).
// The wheel's piecewise linear, so split the side where it crosses an anchor.
void s2DrawSide(NVGcontext* vg, const S2Wheel& w, float s0, float ax, float ay, float bx, float by, bool horizontal, float band0, float band1) {
    float cut = 0.25F - std::fmod(s0 - w.rot + 4.F, 0.25F);
    if (cut <= 0.0001F || cut >= 0.2499F) {
        cut = 0.25F;
    }
    const float stops[3] = {0.F, cut, 0.25F};
    for (int k = 0; k < 2; k++) {
        const float u0 = stops[k] / 0.25F, u1 = stops[k + 1] / 0.25F;
        if (u1 - u0 <= 0.F) {
            continue;
        }
        const float px0 = ax + (bx - ax) * u0, py0 = ay + (by - ay) * u0;
        const float px1 = ax + (bx - ax) * u1, py1 = ay + (by - ay) * u1;
        const auto paint = nvgLinearGradient(vg, px0, py0, px1, py1,
            s2Colour(s2At(w, s0 + stops[k])), s2Colour(s2At(w, s0 + stops[k + 1] - 0.00001F)));

        nvgShapeAntiAlias(vg, 0);
        nvgBeginPath(vg);
        if (horizontal) {
            nvgRect(vg, std::min(px0, px1), band0, std::abs(px1 - px0), band1 - band0);
        } else {
            nvgRect(vg, band0, std::min(py0, py1), band1 - band0, std::abs(py1 - py0));
        }
        nvgFillPaint(vg, paint);
        nvgFill(vg);
        nvgShapeAntiAlias(vg, 1);
    }
}

// A rounded corner: Ultrahand gives the arc its corner's colour throughout.
// When an opaque card covers the interior, a convex pie wedge avoids NanoVG's
// 3-pass stencil fill with identical visible pixels.
void s2DrawCorner(NVGcontext* vg, float cx, float cy, float r_in, float r_out, float a0, float a1, const NVGcolor& c, bool convex_wedge) {
    nvgBeginPath(vg);
    if (convex_wedge) {
        nvgMoveTo(vg, cx, cy);
        nvgArc(vg, cx, cy, r_out, a0, a1, NVG_CW);
    } else {
        nvgArc(vg, cx, cy, r_out, a0, a1, NVG_CW);
        nvgArc(vg, cx, cy, r_in, a1, a0, NVG_CCW);
    }
    nvgClosePath(vg);
    nvgFillColor(vg, c);
    nvgFill(vg);
}

// The classic sphaira cursor: theme highlight colours with two travelling glints.
void drawCursorDefault(NVGcontext* vg, const Theme* theme, float size, const Vec4& v, bool opaque_fill) {
    float gradientX, gradientY, color;
    getHighlightAnimation(&gradientX, &gradientY, &color);

    const auto strokeWidth = size;
    // const auto strokeWidth = 5.F;
    auto v2 = v;
    v2.x -= strokeWidth / 2.F;
    v2.y -= strokeWidth / 2.F;
    v2.w += strokeWidth;
    v2.h += strokeWidth;
    const auto corner_radius = CURSOR_RADIUS + strokeWidth / 2.F;

    const auto shadow_width = 2.F;
    const auto shadow_offset = 10.F;
    const auto shadow_feather = 10.F;
    const auto shadow_opacity = 128.F;

    // Shadow: skip NVG_HOLE stencil pass when opaque stroke + card fill cover v2.
    NVGpaint shadowPaint = nvgBoxGradient(vg,
        v2.x, v2.y + shadow_width,
        v2.w, v2.h,
        corner_radius * 2, shadow_feather,
        nvgRGBA(0, 0, 0, shadow_opacity * 1.f), nvgRGBA(0, 0, 0, 0));

    nvgBeginPath(vg);
    nvgRect(vg, v2.x - shadow_offset, v2.y - shadow_offset,
        v2.w + shadow_offset * 2, v2.h + shadow_offset * 3);
    if (!opaque_fill) {
        nvgRoundedRect(vg, v2.x, v2.y, v2.w, v2.h, corner_radius);
        nvgPathWinding(vg, NVG_HOLE);
    }
    nvgFillPaint(vg, shadowPaint);
    nvgFill(vg);

    const auto color1 = theme->GetColour(ThemeEntryID_HIGHLIGHT_1);
    const auto color2 = theme->GetColour(ThemeEntryID_HIGHLIGHT_2);
    const auto borderColor = nvgRGBAf(color2.r, color2.g, color2.b, 0.5);
    const auto transparent = nvgRGBA(0, 0, 0, 0);

    const auto pulsationColor = nvgRGBAf((color * color1.r) + (1 - color) * color2.r,
        (color * color1.g) + (1 - color) * color2.g,
        (color * color1.b) + (1 - color) * color2.b,
        1.f);

    const auto border1Paint = nvgRadialGradient(vg,
        v2.x + gradientX * v2.w, v2.y + gradientY * v2.h,
        strokeWidth * 10, strokeWidth * 40,
        borderColor, transparent);

    const auto border2Paint = nvgRadialGradient(vg,
        v2.x + (1 - gradientX) * v2.w, v2.y + (1 - gradientY) * v2.h,
        strokeWidth * 10, strokeWidth * 40,
        borderColor, transparent);

    nvgBeginPath(vg);
    nvgStrokeColor(vg, pulsationColor);
    nvgStrokeWidth(vg, strokeWidth);
    nvgRoundedRect(vg, v2.x, v2.y, v2.w, v2.h, corner_radius);
    nvgStroke(vg);

    nvgBeginPath(vg);
    nvgStrokePaint(vg, border1Paint);
    nvgStrokeWidth(vg, strokeWidth);
    nvgRoundedRect(vg, v2.x, v2.y, v2.w, v2.h, corner_radius);
    nvgStroke(vg);

    nvgBeginPath(vg);
    nvgStrokePaint(vg, border2Paint);
    nvgStrokeWidth(vg, strokeWidth);
    nvgRoundedRect(vg, v2.x, v2.y, v2.w, v2.h, corner_radius);
    nvgStroke(vg);
}

// The successor's cursor (theme: cursor_style = switch2).
void drawCursorSwitch2(NVGcontext* vg, const Vec4& v, bool opaque_fill) {
    const auto w = s2MakeWheel();
    const float T = CURSOR_STROKE;
    const float R = CURSOR_RADIUS;

    // ring hugs the item: inner edge on v (radius R), outer edge T further out.
    const float x0 = v.x, y0 = v.y, x1 = v.x + v.w, y1 = v.y + v.h;
    const float cxL = x0 + R, cxR = x1 - R, cyT = y0 + R, cyB = y1 - R;

    // Glow: the four anchors' average, fading out from the ring.
    S2Rgb avg{};
    for (const auto& c : w.c) {
        avg.r += c.r / 4; avg.g += c.g / 4; avg.b += c.b / 4;
    }
    const float glow_feather = 16.F;
    const float glow_spread = 22.F;
    const auto glowPaint = nvgBoxGradient(vg, x0 - T, y0 - T, v.w + T * 2, v.h + T * 2,
        R + T, glow_feather, s2Colour(avg, 0.45F), s2Colour(avg, 0.F));
    nvgBeginPath(vg);
    nvgRect(vg, x0 - T - glow_spread, y0 - T - glow_spread, v.w + (T + glow_spread) * 2, v.h + (T + glow_spread) * 2);
    if (!opaque_fill) {
        nvgRoundedRect(vg, x0 - T, y0 - T, v.w + T * 2, v.h + T * 2, R + T);
        nvgPathWinding(vg, NVG_HOLE);
    }
    nvgFillPaint(vg, glowPaint);
    nvgFill(vg);

    // straight sides, clockwise from the top left.
    s2DrawSide(vg, w, 0.00F, cxL, y0, cxR, y0, true,  y0 - T, y0);
    s2DrawSide(vg, w, 0.25F, x1, cyT, x1, cyB, false, x1, x1 + T);
    s2DrawSide(vg, w, 0.50F, cxR, y1, cxL, y1, true,  y1, y1 + T);
    s2DrawSide(vg, w, 0.75F, x0, cyB, x0, cyT, false, x0 - T, x0);

    // corners, overlapping the sides by half a pixel so no seam shows.
    const bool convex_corner = opaque_fill && v.w >= R * 2.F && v.h >= R * 2.F;
    const float o = 0.5F / R;
    s2DrawCorner(vg, cxL, cyT, R, R + T, NVG_PI - o,        NVG_PI * 1.5F + o, s2Colour(s2At(w, 0.00F)), convex_corner);
    s2DrawCorner(vg, cxR, cyT, R, R + T, NVG_PI * 1.5F - o, NVG_PI * 2.F + o,  s2Colour(s2At(w, 0.25F)), convex_corner);
    s2DrawCorner(vg, cxR, cyB, R, R + T, -o,                NVG_PI * 0.5F + o, s2Colour(s2At(w, 0.50F)), convex_corner);
    s2DrawCorner(vg, cxL, cyB, R, R + T, NVG_PI * 0.5F - o, NVG_PI + o,        s2Colour(s2At(w, 0.75F)), convex_corner);
}

void drawRectOutlineInternal(NVGcontext* vg, const Theme* theme, float size, const Vec4& v, bool opaque_fill) {
    if (theme->cursor_style == CursorStyle::Switch2) {
        drawCursorSwitch2(vg, v, opaque_fill);
    } else {
        drawCursorDefault(vg, theme, size, v, opaque_fill);
    }
}

void drawRectOutlineInternal(NVGcontext* vg, const Theme* theme, float size, const Vec4& v, const NVGcolor& c) {
    if (ClipRect(v.x, v.y)) {
        return;
    }

    const auto corner_radius = CURSOR_RADIUS;
    const bool opaque_fill = c.a >= 1.F;
    drawRectOutlineInternal(vg, theme, size, v, opaque_fill);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, v.x, v.y, v.w, v.h, corner_radius);
    nvgFillColor(vg, c);
    nvgFill(vg);
}

void drawTextIntenal(NVGcontext* vg, const Vec2& v, float size, const char* str, const char* end, int align, const NVGcolor& c) {
    if (ClipText(v.x, v.y, align)) {
        return;
    }

    nvgBeginPath(vg);
    nvgFontSize(vg, size);
    nvgTextAlign(vg, align);
    nvgFillColor(vg, c);
    nvgText(vg, v.x, v.y, str, end);
}

void drawTriangleInternal(NVGcontext* vg, float aX, float aY, float bX, float bY, float cX, float cY, const NVGcolor& c) {
    nvgBeginPath(vg);
    nvgMoveTo(vg, aX, aY);
    nvgLineTo(vg, bX, bY);
    nvgLineTo(vg, cX, cY);
    nvgFillColor(vg, c);
    nvgFill(vg);
}

void drawTriangleInternal(NVGcontext* vg, float aX, float aY, float bX, float bY, float cX, float cY, const NVGpaint& p) {
    nvgBeginPath(vg);
    nvgMoveTo(vg, aX, aY);
    nvgLineTo(vg, bX, bY);
    nvgLineTo(vg, cX, cY);
    nvgFillPaint(vg, p);
    nvgFill(vg);
}

} // namespace

const char* getButton(const Button want) {
    for (auto& [key, val] : buttons) {
        if (key == want) {
            return val;
        }
    }
    std::unreachable();
}

void drawTextArgs(NVGcontext* vg, float x, float y, float size, int align, const NVGcolor& c, const char* str, ...) {
    std::va_list v;
    va_start(v, str);
    char buffer[0x100];
    std::vsnprintf(buffer, sizeof(buffer), str, v);
    va_end(v);
    drawText(vg, x, y, size, buffer, nullptr, align, c);
}

void drawImage(NVGcontext* vg, const Vec4& v, int texture, float rounded, float alpha) {
    const auto paint = nvgImagePattern(vg, v.x, v.y, v.w, v.h, 0, texture, alpha);
    drawRect(vg, v, paint, rounded);
}

void drawImage(NVGcontext* vg, float x, float y, float w, float h, int texture, float rounded, float alpha) {
    drawImage(vg, Vec4(x, y, w, h), texture, rounded, alpha);
}

void drawTextBox(NVGcontext* vg, float x, float y, float size, float bound, const NVGcolor& c, const char* str, int align, const char* end) {
    if (ClipText(x, y, align)) {
        return;
    }

    nvgBeginPath(vg);
    nvgFontSize(vg, size);
    nvgTextAlign(vg, align);
    nvgFillColor(vg, c);
    nvgTextBox(vg, x, y, bound, str, end);
}

void textBounds(NVGcontext* vg, float x, float y, float *bounds, const char* str) {
    nvgTextBounds(vg, x, y, str, nullptr, bounds);
}

void textBoundsArgs(NVGcontext* vg, float x, float y, float *bounds, const char* str, ...) {
    char buf[0x100];
    va_list v;
    va_start(v, str);
    std::vsnprintf(buf, sizeof(buf), str, v);
    va_end(v);
    textBounds(vg, x, y, bounds, buf);
}

// NEW-----------

void dimBackground(NVGcontext* vg) {
    drawRectIntenal(vg, {0.f,0.f,SCREEN_WIDTH,SCREEN_HEIGHT}, nvgRGBA(0, 0, 0, 180), false);
}

void drawRect(NVGcontext* vg, float x, float y, float w, float h, const NVGcolor& c, float rounded) {
    drawRectIntenal(vg, {x,y,w,h}, c, rounded);
}

void drawRect(NVGcontext* vg, const Vec4& v, const NVGcolor& c, float rounded) {
    drawRectIntenal(vg, v, c, rounded);
}

void drawRect(NVGcontext* vg, float x, float y, float w, float h, const NVGpaint& p, float rounded) {
    drawRectIntenal(vg, {x,y,w,h}, p, rounded);
}

void drawRect(NVGcontext* vg, const Vec4& v, const NVGpaint& p, float rounded) {
    drawRectIntenal(vg, v, p, rounded);
}

void drawRectOutline(NVGcontext* vg, const Theme* theme, float size, float x, float y, float w, float h) {
    drawRectOutlineInternal(vg, theme, size, {x,y,w,h}, theme->GetColour(ThemeEntryID_SELECTED_BACKGROUND));
}

void drawRectOutline(NVGcontext* vg, const Theme* theme, float size, const Vec4& v) {
    drawRectOutlineInternal(vg, theme, size, v, theme->GetColour(ThemeEntryID_SELECTED_BACKGROUND));
}

void drawText(NVGcontext* vg, float x, float y, float size, const char* str, const char* end, int align, const NVGcolor& c) {
    drawTextIntenal(vg, {x,y}, size, str, end, align, c);
}

void drawText(NVGcontext* vg, float x, float y, float size, const NVGcolor& c, const char* str, int align, const char* end) {
    drawTextIntenal(vg, {x,y}, size, str, end, align, c);
}

void drawText(NVGcontext* vg, const Vec2& v, float size, const char* str, const char* end, int align, const NVGcolor& c) {
    drawTextIntenal(vg, v, size, str, end, align, c);
}

void drawText(NVGcontext* vg, const Vec2& v, float size, const NVGcolor& c, const char* str, int align, const char* end) {
    drawTextIntenal(vg, v, size, str, end, align, c);
}

void drawScrollbar(NVGcontext* vg, const Theme* theme, float x, float y, float h, u32 index_off, u32 count, u32 max_per_page) {
    const s64 SCROLL = index_off;
    const s64 max_entry_display = max_per_page;
    const s64 entry_total = count;
    const float scc2 = 8.0;
    const float scw = 2.0;

    // only draw scrollbar if needed
    if (entry_total > max_entry_display) {
        const float sb_h = 1.f / (float)entry_total * h;
        const float sb_y = SCROLL;
        gfx::drawRect(vg, x, y, scc2, h, theme->GetColour(ThemeEntryID_SCROLLBAR_BACKGROUND), 5);
        gfx::drawRect(vg, x + scw, y + scw + sb_h * sb_y, scc2 - scw * 2, sb_h * float(max_entry_display) - scw * 2, theme->GetColour(ThemeEntryID_SCROLLBAR), 5);
    }
}

void drawScrollbar(NVGcontext* vg, const Theme* theme, u32 index_off, u32 count, u32 max_per_page) {
    drawScrollbar(vg, theme, SCREEN_WIDTH - 50, 100, SCREEN_HEIGHT-200, index_off, count, max_per_page);
}

void drawScrollbar2(NVGcontext* vg, const Theme* theme, float x, float y, float h, s64 index_off, s64 count, s64 row, s64 page) {
    // round up
    if (count % row) {
        count = count + (row - count % row);
    }

    const float scc2 = 6.0;
    const float scw = 2.0;

    // only draw scrollbar if needed
    if (count > page) {
        const float sb_h = 1.f / (float)count * h;
        const float sb_y = index_off;
        gfx::drawRect(vg, x, y, scc2, h, theme->GetColour(ThemeEntryID_SCROLLBAR_BACKGROUND), 5);
        gfx::drawRect(vg, x + scw, y + scw + sb_h * sb_y, scc2 - scw * 2, sb_h * float(page) - scw * 2, theme->GetColour(ThemeEntryID_SCROLLBAR), 5);
    }
}

void drawScrollbar2(NVGcontext* vg, const Theme* theme, s64 index_off, s64 count, s64 row, s64 page) {
    drawScrollbar2(vg, theme, SCREEN_WIDTH - 50, 100, SCREEN_HEIGHT-200, index_off, count, row, page);
}

void drawTriangle(NVGcontext* vg, float aX, float aY, float bX, float bY, float cX, float cY, const NVGcolor& c) {
    drawTriangleInternal(vg, aX, aY, bX, bY, cX, cY, c);
}

void drawTriangle(NVGcontext* vg, float aX, float aY, float bX, float bY, float cX, float cY, const NVGpaint& p) {
    drawTriangleInternal(vg, aX, aY, bX, bY, cX, cY, p);
}

void drawAppLable(NVGcontext* vg, const Theme* theme, ScrollingText& st, float x, float y, float w, const char* name) {
    // todo: no more 5am code
    const float max_box_w = 392.f;
    const float box_h = 48.f;
    // used for adjusting the position of the box.
    const float clip_pad = 25.f;
    const float clip_left = clip_pad;
    const float clip_right = 1220.f - clip_pad;
    const float text_pad = 25.f;
    const float font_size = 22.f;

    nvgTextAlign(vg, NVG_ALIGN_LEFT);
    nvgFontSize(vg, font_size);
    float bounds[4]{};
    nvgTextBounds(vg, 0, 0, name, NULL, bounds);

    const float trinaglex = x + (w / 2.f) - 9.f;
    const float trinagley = y - 14.f;
    const float center_x = x + (w / 2.f);
    const float y_offset = y - 62.f; // top of box
    const float text_width = bounds[2];
    float box_w = text_width + text_pad * 2;
    if (box_w > max_box_w) {
        box_w = max_box_w;
    }

    float box_x = center_x - (box_w / 2.f);
    if (box_x < clip_left) {
        box_x = clip_left;
    }
    if ((box_x + box_w) > clip_right) {
        // box_x -= ((box_x + box_w) - clip_right) / 2;
        box_x = (clip_right - box_w);
    }

    const float text_x = box_x + text_pad;
    const float text_y = y_offset + (box_h / 2.f);

    nvgBeginPath(vg);
    nvgRoundedRect(vg, box_x, y_offset, box_w, box_h, 3.f);
    nvgFillColor(vg, theme->GetColour(ThemeEntryID_SELECTED_BACKGROUND));
    nvgFill(vg);

    drawTriangle(vg, trinaglex, trinagley, trinaglex + 18.f, trinagley, trinaglex + 9.f, trinagley + 12.f, theme->GetColour(ThemeEntryID_SELECTED_BACKGROUND));
    st.Draw(vg, true, text_x, text_y, box_w - text_pad * 2, font_size, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE, theme->GetColour(ThemeEntryID_TEXT_SELECTED), name);
}

void drawToggle(NVGcontext* vg, const Theme* theme, float cx, float cy, bool checked, bool enabled) {
    nvgSave(vg);
    const auto colour = theme->GetColour(checked && enabled ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT_INFO);
    if (!enabled) {
        nvgGlobalAlpha(vg, 0.55f);
    }

    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, TOGGLE_RADIUS);
    if (checked) {
        nvgFillColor(vg, colour);
        nvgFill(vg);

        const auto light = colour.r * 0.299f + colour.g * 0.587f + colour.b * 0.114f > 0.5f;
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx - 6.f, cy);
        nvgLineTo(vg, cx - 2.f, cy + 4.f);
        nvgLineTo(vg, cx + 6.f, cy - 4.f);
        nvgLineCap(vg, NVG_ROUND);
        nvgLineJoin(vg, NVG_ROUND);
        nvgStrokeWidth(vg, 2.6f);
        nvgStrokeColor(vg, light ? nvgRGB(20, 28, 36) : nvgRGB(255, 255, 255));
    } else {
        nvgStrokeWidth(vg, 1.6f);
        nvgStrokeColor(vg, colour);
    }
    nvgStroke(vg);
    nvgRestore(vg);
}

void drawWarning(NVGcontext* vg, float x, float y, float size) {
    nvgSave(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, x + size / 2.f, y);
    nvgLineTo(vg, x + size, y + size);
    nvgLineTo(vg, x, y + size);
    nvgClosePath(vg);
    nvgFillColor(vg, nvgRGB(255, 196, 0));
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGBA(0, 0, 0, 220));
    nvgStrokeWidth(vg, std::max(1.f, size * 0.06f));
    nvgLineJoin(vg, NVG_ROUND);
    nvgStroke(vg);

    const auto black = nvgRGB(0, 0, 0);
    drawRect(vg, x + size * 0.45f, y + size * 0.34f,
        size * 0.1f, size * 0.3f, black, size * 0.04f);
    nvgBeginPath(vg);
    nvgCircle(vg, x + size / 2.f, y + size * 0.79f, size * 0.06f);
    nvgFillColor(vg, black);
    nvgFill(vg);
    nvgRestore(vg);
}

void drawCloud(NVGcontext* vg, float cx, float cy, float w, const NVGcolor& c)
{
    const auto h = w * 0.62f;
    const auto base_h = h * 0.5f;
    const auto base_y = cy + h / 2 - base_h;

    nvgBeginPath(vg);
    nvgRoundedRect(vg, cx - w / 2, base_y, w, base_h, base_h / 2);
    nvgCircle(vg, cx - w * 0.2f, base_y + base_h * 0.15f, w * 0.2f);
    nvgCircle(vg, cx + w * 0.06f, cy - h / 2 + w * 0.27f, w * 0.27f);
    nvgCircle(vg, cx + w * 0.3f, base_y + base_h * 0.3f, w * 0.17f);
    nvgFillColor(vg, c);
    nvgFill(vg);
}

void drawGameCard(NVGcontext* vg, float cx, float cy, float h, const NVGcolor& c)
{
    const auto w = h * 0.72f;
    const auto l = cx - w / 2;
    const auto t = cy - h / 2;
    const auto rr = h * 0.08f;
    const auto cut = w * 0.3f;

    nvgBeginPath(vg);
    nvgMoveTo(vg, l + rr, t);
    nvgLineTo(vg, l + w - cut, t);
    nvgLineTo(vg, l + w, t + cut);
    nvgArcTo(vg, l + w, t + h, l, t + h, rr);
    nvgArcTo(vg, l, t + h, l, t, rr);
    nvgArcTo(vg, l, t, l + w, t, rr);
    nvgClosePath(vg);

    const auto pad = w * 0.18f;
    nvgRoundedRect(vg, l + pad, t + h * 0.38f, w - pad * 2, h * 0.46f, rr / 2);
    nvgPathWinding(vg, NVG_HOLE);

    nvgFillColor(vg, c);
    nvgFill(vg);
}

// https://github.com/memononen/nanovg/blob/f93799c078fa11ed61c078c65a53914c8782c00b/example/demo.c#L500
void drawSpinner(NVGcontext* vg, const Theme* theme, float cx, float cy, float r, float t)
{
    App::RequestActiveFrame();
    float a0 = 0.0f + t*6;
    float a1 = NVG_PI + t*6;
    float r0 = r;
    float r1 = r * 0.75f;
    float ax,ay, bx,by;
    NVGpaint paint;

    nvgSave(vg);

    auto colourb = theme->GetColour(ThemeEntryID_PROGRESSBAR);
    colourb.a = 0.5;

    nvgBeginPath(vg);
    nvgArc(vg, cx,cy, r0, a0, a1, NVG_CW);
    nvgArc(vg, cx,cy, r1, a1, a0, NVG_CCW);
    nvgClosePath(vg);
    ax = cx + cosf(a0) * (r0+r1)*0.5f;
    ay = cy + sinf(a0) * (r0+r1)*0.5f;
    bx = cx + cosf(a1) * (r0+r1)*0.5f;
    by = cy + sinf(a1) * (r0+r1)*0.5f;
    paint = nvgLinearGradient(vg, ax,ay, bx,by, nvgRGBA(0,0,0,0), colourb);
    nvgFillPaint(vg, paint);
    nvgFill(vg);

    nvgRestore(vg);
}

auto drawQrCode(NVGcontext* vg, float x, float y, float max_size, const qr::Matrix& matrix) -> float {
    if (matrix.IsEmpty() || ClipRect(x, y)) {
        return 0.F;
    }

    // the quiet zone is part of the code, without it scanners struggle.
    constexpr int QUIET = 4;
    const auto count = matrix.GetSize();
    const auto total = count + QUIET * 2;

    // whole pixels per module, otherwise the edges land between pixels and
    // the whole thing turns into a blurry mess.
    const auto scale = std::max(1.F, std::floor(max_size / total));
    const auto size = scale * total;

    // deliberately not themed, a QR code has to be dark on light to scan.
    drawRect(vg, x, y, size, size, nvgRGB(0xFF, 0xFF, 0xFF), 4.F);

    // one path for the lot, merging each row into as few rects as possible.
    nvgBeginPath(vg);
    for (int my = 0; my < count; my++) {
        int run = 0;
        for (int mx = 0; mx <= count; mx++) {
            if (mx < count && matrix.IsDark(mx, my)) {
                run++;
                continue;
            }

            if (run) {
                nvgRect(vg, x + (QUIET + mx - run) * scale, y + (QUIET + my) * scale, run * scale, scale);
                run = 0;
            }
        }
    }

    nvgFillColor(vg, nvgRGB(0, 0, 0));
    nvgFill(vg);

    return size;
}

#define HIGHLIGHT_SPEED 350.0

static double highlightGradientX = 0;
static double highlightGradientY = 0;
static double highlightColor     = 0;

void updateHighlightAnimation() {
    // in ms, the tick rate differs on Switch 2.
    const auto currentTime = armTicksToNs(armGetSystemTick()) / 1'000'000;

    // Update variables
    highlightGradientX = (std::cos((double)currentTime / HIGHLIGHT_SPEED / 3.0) + 1.0) / 2.0;
    highlightGradientY = (std::sin((double)currentTime / HIGHLIGHT_SPEED / 3.0) + 1.0) / 2.0;
    highlightColor     = (std::sin((double)currentTime / HIGHLIGHT_SPEED * 2.0) + 1.0) / 2.0;
}

void getHighlightAnimation(float* gradientX, float* gradientY, float* color) {
    if (gradientX)
        *gradientX = (float)highlightGradientX;

    if (gradientY)
        *gradientY = (float)highlightGradientY;

    if (color)
        *color = (float)highlightColor;
}

} // namespace sphaira::ui::gfx
