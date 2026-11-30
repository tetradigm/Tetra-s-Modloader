#pragma once

#include "common.h"

namespace tml::uikit {

struct Color {
    uint8_t r = 255;
    uint8_t g = 255;
    uint8_t b = 255;
    uint8_t a = 255;

    constexpr Color() = default;
    constexpr Color(uint8_t rr, uint8_t gg, uint8_t bb, uint8_t aa = 255)
        : r(rr), g(gg), b(bb), a(aa) {}

    uint32_t PackRGBA() const {
        return static_cast<uint32_t>(r) |
               (static_cast<uint32_t>(g) << 8) |
               (static_cast<uint32_t>(b) << 16) |
               (static_cast<uint32_t>(a) << 24);
    }

    Color WithAlpha(uint8_t aa) const {
        return Color(r, g, b, aa);
    }

    static Color Float(float fr, float fg, float fb, float fa = 1.0f) {
        auto clampU8 = [](float x) -> uint8_t {
            if (x <= 0.0f) return 0;
            if (x >= 1.0f) return 255;
            return static_cast<uint8_t>(x * 255.0f + 0.5f);
        };
        return Color(clampU8(fr), clampU8(fg), clampU8(fb), clampU8(fa));
    }
};

struct Rect {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;

    float Width() const { return (x1 > x0) ? (x1 - x0) : 0.0f; }
    float Height() const { return (y1 > y0) ? (y1 - y0) : 0.0f; }

    bool Contains(float x, float y) const {
        return x >= x0 && x < x1 && y >= y0 && y < y1;
    }

    Rect Intersect(const Rect& o) const {
        Rect r;
        r.x0 = (x0 > o.x0) ? x0 : o.x0;
        r.y0 = (y0 > o.y0) ? y0 : o.y0;
        r.x1 = (x1 < o.x1) ? x1 : o.x1;
        r.y1 = (y1 < o.y1) ? y1 : o.y1;
        if (r.x1 < r.x0) r.x1 = r.x0;
        if (r.y1 < r.y0) r.y1 = r.y0;
        return r;
    }
};

struct Vertex {
    float x = 0.0f;
    float y = 0.0f;
    float u = 0.0f;
    float v = 0.0f;
    uint32_t col = 0xFFFFFFFFu;
};

struct DrawCmd {
    Rect clipRect{};
    uint32_t indexOffset = 0;
    uint32_t indexCount = 0;
};

struct DrawData {
    float displayW = 0.0f;
    float displayH = 0.0f;
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<DrawCmd> cmds;
};

struct GlyphInfo {
    float u0 = 0.0f;
    float v0 = 0.0f;
    float u1 = 0.0f;
    float v1 = 0.0f;
    float offsetX = 0.0f;
    float widthPx = 0.0f;
    float heightPx = 0.0f;
    float advanceX = 8.0f;
};

struct FontAtlasData {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgbaPixels;
    float whiteU = 0.0f;
    float whiteV = 0.0f;
    float baseLineHeight = 18.0f;
    GlyphInfo glyphs[128]{}; // ASCII 32..126 populated
};

// Context & font lifecycle
void CreateContext();
void DestroyContext();
bool HasContext();
const FontAtlasData& GetFontAtlas();

// Win32 input integration & per-frame lifecycle
bool HandleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
void BeginFrame(HWND hwnd, float renderW, float renderH, bool drawSoftwareCursor);
void EndFrame();
const DrawData& GetDrawData();

// Appearance & color helpers
void SetUiScale(float scale);
void SetWindowAlpha(float alpha);
Color ColorFromHex(uint32_t hexRgbOrArgb, uint8_t defaultAlpha = 255);

// Main window container
bool BeginWindow(const char* title, bool isPopupFullscreen, bool* outCloseClicked = nullptr);
void EndWindow();

// Corner-anchored pass-through HUD overlay panel (does not capture input)
bool BeginHudPanel(const char* id, int corner = 1, float alpha = 0.82f, float widthUnscaled = 290.0f);
void EndHudPanel();

// ID stack, enable/disable, width override
void PushId(int id);
void PushId(const char* strId);
void PopId();
void BeginDisabled(bool disabled = true);
void EndDisabled();
void SetNextItemWidth(float widthUnscaled);

// Layout helpers
void SameLine(float spacingUnscaled = -1.0f);
void Spacing();
void Separator();
void SeparatorText(const char* label);
void BeginGroup();
void EndGroup();

// Tab bars
bool BeginTabBar(const char* id);
bool BeginTabItem(const char* label);
void EndTabItem();
void EndTabBar();

// Scrollable child regions
bool BeginChild(const char* id, float width, float height, bool border = false);
void ScrollToBottomIfPinned(bool autoScroll);
void EndChild();

// Text & Widgets
void Text(const char* fmt, ...);
void TextUnformatted(const char* text);
void TextWrapped(const char* text);
void TextWrappedColored(Color col, const char* text);
void TextColored(Color col, const char* text);
void TextDisabled(const char* text);
void BulletText(const char* text);
void ProgressBar(float fraction, const char* overlayText = nullptr, Color fillCol = Color(68, 138, 224, 230), float heightUnscaled = 0.0f);

bool Button(const char* label);
bool Checkbox(const char* label, bool* v);
bool SliderInt(const char* label, int* v, int minV, int maxV, const char* fmt = "%d");
bool SliderFloat(const char* label, float* v, float minV, float maxV, const char* fmt = "%.2f");
bool InputInt(const char* label, int* v, int step = 1);
bool InputFloat(const char* label, float* v, float step = 0.1f, const char* fmt = "%.3f");
bool InputText(const char* label, char* buf, size_t bufSize, bool commitOnEnterOnly = false, const char* hint = nullptr);
bool Combo(const char* label, int* currentIdx, const std::vector<std::string>& items);

bool IsItemHovered();
void SetTooltip(const char* text);

} // namespace tml::uikit
