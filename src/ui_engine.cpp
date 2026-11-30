#include "ui_engine.h"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace tml::uikit {

namespace {

// ============================================================================
// Theme Colors & Constants
// ============================================================================
constexpr Color kColWindowBg(20, 23, 31, 240);
constexpr Color kColWindowBorder(58, 74, 102, 255);
constexpr Color kColTitleBg(38, 52, 76, 255);
constexpr Color kColChildBg(16, 19, 26, 220);
constexpr Color kColChildBorder(50, 62, 84, 255);
constexpr Color kColFrameBg(36, 41, 54, 255);
constexpr Color kColFrameHovered(50, 60, 79, 255);
constexpr Color kColFrameActive(60, 74, 98, 255);
constexpr Color kColFrameBorder(70, 84, 110, 255);
constexpr Color kColAccent(76, 184, 230, 255);
constexpr Color kColAccentBright(115, 217, 255, 255);
constexpr Color kColButton(46, 71, 107, 230);
constexpr Color kColButtonHovered(64, 102, 153, 255);
constexpr Color kColButtonActive(82, 128, 191, 255);
constexpr Color kColTab(31, 38, 54, 245);
constexpr Color kColTabHovered(61, 97, 143, 255);
constexpr Color kColTabSelected(51, 87, 133, 255);
constexpr Color kColHeaderLine(68, 96, 136, 200);
constexpr Color kColSeparator(64, 76, 98, 200);
constexpr Color kColText(224, 230, 240, 255);
constexpr Color kColTextDisabled(128, 136, 152, 255);
constexpr Color kColScrollTrack(24, 28, 36, 200);
constexpr Color kColScrollThumb(72, 88, 114, 220);
constexpr Color kColScrollThumbHover(98, 122, 156, 255);
constexpr Color kColPopupBg(26, 30, 40, 252);
constexpr Color kColTooltipBg(22, 26, 36, 246);

// ============================================================================
// FNV-1a Hashing & Label Display Parsing
// ============================================================================
uint32_t HashBytes(uint32_t seed, const void* data, size_t len) {
    uint32_t h = seed;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

uint32_t HashStr(uint32_t seed, const char* s) {
    if (!s) return seed;
    return HashBytes(seed, s, std::strlen(s));
}

std::string VisibleLabel(const char* raw) {
    if (!raw) return "";
    const char* hashPos = std::strstr(raw, "##");
    if (!hashPos) return std::string(raw);
    return std::string(raw, static_cast<size_t>(hashPos - raw));
}

// ============================================================================
// Font Atlas Builder via Win32 GDI (Zero External Libraries)
// ============================================================================
FontAtlasData g_fontAtlas;
bool g_fontBuilt = false;

void BuildFallbackAtlas(FontAtlasData& atlas) {
    atlas.width = 512;
    atlas.height = 128;
    atlas.rgbaPixels.assign(static_cast<size_t>(atlas.width) * atlas.height * 4, 0);
    atlas.baseLineHeight = 16.0f;

    // Top-left 4x4 opaque white block
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            size_t idx = (static_cast<size_t>(y) * atlas.width + x) * 4;
            atlas.rgbaPixels[idx + 0] = 255;
            atlas.rgbaPixels[idx + 1] = 255;
            atlas.rgbaPixels[idx + 2] = 255;
            atlas.rgbaPixels[idx + 3] = 255;
        }
    }
    atlas.whiteU = 2.0f / static_cast<float>(atlas.width);
    atlas.whiteV = 2.0f / static_cast<float>(atlas.height);

    // Simple procedural crisp glyphs fallback if GDI ever fails
    for (int ch = 32; ch <= 126; ++ch) {
        GlyphInfo& g = atlas.glyphs[ch];
        g.offsetX = 0.0f;
        g.widthPx = 7.0f;
        g.heightPx = 12.0f;
        g.advanceX = (ch == ' ') ? 5.0f : 8.0f;
        g.u0 = atlas.whiteU;
        g.v0 = atlas.whiteV;
        g.u1 = atlas.whiteU;
        g.v1 = atlas.whiteV;
    }
}

void BuildSystemFontAtlas() {
    if (g_fontBuilt) return;
    g_fontBuilt = true;

    constexpr int kAtlasW = 512;
    constexpr int kAtlasH = 256;

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) {
        BuildFallbackAtlas(g_fontAtlas);
        return;
    }

    HDC memDc = CreateCompatibleDC(screenDc);
    ReleaseDC(nullptr, screenDc);
    if (!memDc) {
        BuildFallbackAtlas(g_fontAtlas);
        return;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kAtlasW;
    bmi.bmiHeader.biHeight = -kAtlasH; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dibBits = nullptr;
    HBITMAP dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    if (!dib || !dibBits) {
        if (dib) DeleteObject(dib);
        DeleteDC(memDc);
        BuildFallbackAtlas(g_fontAtlas);
        return;
    }

    HGDIOBJ oldBmp = SelectObject(memDc, dib);

    HFONT font = CreateFontW(
        -18, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        ANSI_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    bool ownsFont = (font != nullptr);
    if (!font) {
        font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    }
    HGDIOBJ oldFont = SelectObject(memDc, font);

    std::memset(dibBits, 0, static_cast<size_t>(kAtlasW) * kAtlasH * 4);
    SetBkMode(memDc, OPAQUE);
    SetBkColor(memDc, RGB(0, 0, 0));
    SetTextColor(memDc, RGB(255, 255, 255));

    TEXTMETRICW tm{};
    GetTextMetricsW(memDc, &tm);
    int lineH = std::max(14, static_cast<int>(tm.tmHeight));

    g_fontAtlas.width = kAtlasW;
    g_fontAtlas.height = kAtlasH;
    g_fontAtlas.baseLineHeight = static_cast<float>(lineH);

    // Reserve top-left 8x8 area for the 4x4 white UV pixel block
    int penX = 10;
    int penY = 2;
    constexpr int kPad = 2;

    for (int ch = 32; ch <= 126; ++ch) {
        wchar_t wch = static_cast<wchar_t>(ch);
        ABC abc{};
        int cellW = 8;
        int offX = 0;
        float adv = 8.0f;
        if (GetCharABCWidthsW(memDc, static_cast<UINT>(ch), static_cast<UINT>(ch), &abc)) {
            int glyphW = std::max(1, static_cast<int>(abc.abcB));
            offX = (abc.abcA < 0) ? 0 : abc.abcA;
            int total = abc.abcA + static_cast<int>(abc.abcB) + abc.abcC;
            adv = static_cast<float>(std::max(3, total));
            cellW = std::max(glyphW + 2, static_cast<int>(total) + 2);
            (void)offX;
        } else {
            SIZE sz{};
            if (GetTextExtentPoint32W(memDc, &wch, 1, &sz)) {
                cellW = std::max(2, static_cast<int>(sz.cx));
                adv = static_cast<float>(cellW);
            }
        }

        if (penX + cellW + kPad * 2 + 2 >= kAtlasW) {
            penX = 2;
            penY += lineH + kPad * 2 + 2;
        }
        if (penY + lineH + kPad * 2 >= kAtlasH) {
            break;
        }

        int drawX = penX + kPad;
        int drawY = penY + kPad;

        // Draw single character cleanly without negative overhang clipping
        int drawOriginX = drawX;
        if (abc.abcA < 0) {
            drawOriginX -= abc.abcA;
            cellW += (-abc.abcA);
        }

        RECT clipRc{drawX, drawY, drawX + cellW, drawY + lineH};
        ExtTextOutW(memDc, drawOriginX, drawY, ETO_CLIPPED, &clipRc, &wch, 1, nullptr);

        GlyphInfo& g = g_fontAtlas.glyphs[ch];
        g.u0 = static_cast<float>(drawX) / static_cast<float>(kAtlasW);
        g.v0 = static_cast<float>(drawY) / static_cast<float>(kAtlasH);
        g.u1 = static_cast<float>(drawX + cellW) / static_cast<float>(kAtlasW);
        g.v1 = static_cast<float>(drawY + lineH) / static_cast<float>(kAtlasH);
        g.offsetX = (abc.abcA < 0) ? static_cast<float>(abc.abcA) : 0.0f;
        g.widthPx = static_cast<float>(cellW);
        g.heightPx = static_cast<float>(lineH);
        g.advanceX = adv;

        penX += cellW + kPad * 2 + 2;
    }

    GdiFlush();

    g_fontAtlas.rgbaPixels.resize(static_cast<size_t>(kAtlasW) * kAtlasH * 4);
    const auto* src = static_cast<const uint8_t*>(dibBits);
    for (int i = 0; i < kAtlasW * kAtlasH; ++i) {
        uint8_t b = src[i * 4 + 0];
        uint8_t g = src[i * 4 + 1];
        uint8_t r = src[i * 4 + 2];
        uint8_t lum = std::max(r, std::max(g, b));
        g_fontAtlas.rgbaPixels[static_cast<size_t>(i) * 4 + 0] = 255;
        g_fontAtlas.rgbaPixels[static_cast<size_t>(i) * 4 + 1] = 255;
        g_fontAtlas.rgbaPixels[static_cast<size_t>(i) * 4 + 2] = 255;
        g_fontAtlas.rgbaPixels[static_cast<size_t>(i) * 4 + 3] = lum;
    }

    // Solid 4x4 opaque white block at top-left
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            size_t idx = (static_cast<size_t>(y) * kAtlasW + x) * 4;
            g_fontAtlas.rgbaPixels[idx + 0] = 255;
            g_fontAtlas.rgbaPixels[idx + 1] = 255;
            g_fontAtlas.rgbaPixels[idx + 2] = 255;
            g_fontAtlas.rgbaPixels[idx + 3] = 255;
        }
    }
    g_fontAtlas.whiteU = 2.0f / static_cast<float>(kAtlasW);
    g_fontAtlas.whiteV = 2.0f / static_cast<float>(kAtlasH);

    SelectObject(memDc, oldFont);
    if (ownsFont) DeleteObject(font);
    SelectObject(memDc, oldBmp);
    DeleteObject(dib);
    DeleteDC(memDc);
}

// ============================================================================
// Two-Layer Draw Builder
// ============================================================================
struct DrawBuffer {
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<DrawCmd> cmds;
    std::vector<Rect> clipStack;

    void Clear(const Rect& fullClip) {
        vertices.clear();
        indices.clear();
        cmds.clear();
        clipStack.clear();
        clipStack.push_back(fullClip);
    }

    Rect CurrentClip() const {
        return clipStack.empty() ? Rect{0, 0, 16384, 16384} : clipStack.back();
    }

    void PushClipRect(const Rect& r) {
        clipStack.push_back(CurrentClip().Intersect(r));
    }

    void PopClipRect() {
        if (clipStack.size() > 1) clipStack.pop_back();
    }

    void EnsureCmd() {
        Rect cur = CurrentClip();
        if (!cmds.empty()) {
            const Rect& last = cmds.back().clipRect;
            if (std::fabs(last.x0 - cur.x0) < 0.5f &&
                std::fabs(last.y0 - cur.y0) < 0.5f &&
                std::fabs(last.x1 - cur.x1) < 0.5f &&
                std::fabs(last.y1 - cur.y1) < 0.5f) {
                return;
            }
        }
        DrawCmd c{};
        c.clipRect = cur;
        c.indexOffset = static_cast<uint32_t>(indices.size());
        c.indexCount = 0;
        cmds.push_back(c);
    }

    void AddQuadUV(
        float x0, float y0, float x1, float y1,
        float u0, float v0, float u1, float v1,
        Color col) {
        if (x1 <= x0 || y1 <= y0 || col.a == 0) return;
        EnsureCmd();
        uint32_t packed = col.PackRGBA();
        uint32_t base = static_cast<uint32_t>(vertices.size());
        vertices.push_back({x0, y0, u0, v0, packed});
        vertices.push_back({x1, y0, u1, v0, packed});
        vertices.push_back({x1, y1, u1, v1, packed});
        vertices.push_back({x0, y1, u0, v1, packed});
        indices.push_back(base + 0);
        indices.push_back(base + 1);
        indices.push_back(base + 2);
        indices.push_back(base + 0);
        indices.push_back(base + 2);
        indices.push_back(base + 3);
        cmds.back().indexCount += 6;
    }

    void AddRectFilled(const Rect& r, Color col) {
        AddQuadUV(r.x0, r.y0, r.x1, r.y1, g_fontAtlas.whiteU, g_fontAtlas.whiteV, g_fontAtlas.whiteU, g_fontAtlas.whiteV, col);
    }

    void AddRectBorder(const Rect& r, Color col, float thickness = 1.0f) {
        if (col.a == 0 || thickness <= 0.0f) return;
        AddRectFilled({r.x0, r.y0, r.x1, r.y0 + thickness}, col);
        AddRectFilled({r.x0, r.y1 - thickness, r.x1, r.y1}, col);
        AddRectFilled({r.x0, r.y0 + thickness, r.x0 + thickness, r.y1 - thickness}, col);
        AddRectFilled({r.x1 - thickness, r.y0 + thickness, r.x1, r.y1 - thickness}, col);
    }

    void AddTriangleFilled(float x0, float y0, float x1, float y1, float x2, float y2, Color col) {
        if (col.a == 0) return;
        EnsureCmd();
        uint32_t packed = col.PackRGBA();
        uint32_t base = static_cast<uint32_t>(vertices.size());
        float wu = g_fontAtlas.whiteU;
        float wv = g_fontAtlas.whiteV;
        vertices.push_back({x0, y0, wu, wv, packed});
        vertices.push_back({x1, y1, wu, wv, packed});
        vertices.push_back({x2, y2, wu, wv, packed});
        indices.push_back(base + 0);
        indices.push_back(base + 1);
        indices.push_back(base + 2);
        cmds.back().indexCount += 3;
    }

    void AddLine(float x0, float y0, float x1, float y1, Color col, float thickness = 1.5f) {
        if (col.a == 0) return;
        float dx = x1 - x0;
        float dy = y1 - y0;
        float len = std::sqrt(dx * dx + dy * dy);
        if (len < 0.001f) return;
        float nx = (-dy / len) * (thickness * 0.5f);
        float ny = (dx / len) * (thickness * 0.5f);
        EnsureCmd();
        uint32_t packed = col.PackRGBA();
        uint32_t base = static_cast<uint32_t>(vertices.size());
        float wu = g_fontAtlas.whiteU;
        float wv = g_fontAtlas.whiteV;
        vertices.push_back({x0 + nx, y0 + ny, wu, wv, packed});
        vertices.push_back({x1 + nx, y1 + ny, wu, wv, packed});
        vertices.push_back({x1 - nx, y1 - ny, wu, wv, packed});
        vertices.push_back({x0 - nx, y0 - ny, wu, wv, packed});
        indices.push_back(base + 0);
        indices.push_back(base + 1);
        indices.push_back(base + 2);
        indices.push_back(base + 0);
        indices.push_back(base + 2);
        indices.push_back(base + 3);
        cmds.back().indexCount += 6;
    }

    void AddCircleFilled(float cx, float cy, float radius, Color col) {
        if (col.a == 0 || radius <= 0.1f) return;
        constexpr int kSegs = 12;
        EnsureCmd();
        uint32_t packed = col.PackRGBA();
        uint32_t base = static_cast<uint32_t>(vertices.size());
        float wu = g_fontAtlas.whiteU;
        float wv = g_fontAtlas.whiteV;
        vertices.push_back({cx, cy, wu, wv, packed});
        for (int i = 0; i < kSegs; ++i) {
            float ang = static_cast<float>(i) * (2.0f * 3.14159265f / static_cast<float>(kSegs));
            vertices.push_back({cx + std::cos(ang) * radius, cy + std::sin(ang) * radius, wu, wv, packed});
        }
        for (int i = 0; i < kSegs; ++i) {
            uint32_t next = static_cast<uint32_t>((i + 1) % kSegs);
            indices.push_back(base);
            indices.push_back(base + 1 + static_cast<uint32_t>(i));
            indices.push_back(base + 1 + next);
        }
        cmds.back().indexCount += static_cast<uint32_t>(kSegs * 3);
    }

    void AddCheckmark(const Rect& box, Color col) {
        float w = box.Width();
        float h = box.Height();
        float x0 = box.x0 + w * 0.20f;
        float y0 = box.y0 + h * 0.52f;
        float x1 = box.x0 + w * 0.43f;
        float y1 = box.y0 + h * 0.76f;
        float x2 = box.x0 + w * 0.82f;
        float y2 = box.y0 + h * 0.25f;
        float thick = std::max(1.8f, w * 0.12f);
        AddLine(x0, y0, x1, y1, col, thick);
        AddLine(x1, y1, x2, y2, col, thick);
    }
};

// Decode next UTF-8 character, collapsing printable ASCII and mapping non-ASCII to '?'
int NextUtf8AsciiChar(const char* s, size_t len, size_t& idx) {
    if (idx >= len) return 0;
    uint8_t c = static_cast<uint8_t>(s[idx]);
    if (c < 0x80) {
        ++idx;
        return static_cast<int>(c);
    }
    // Consume continuation bytes
    ++idx;
    while (idx < len && (static_cast<uint8_t>(s[idx]) & 0xC0) == 0x80) {
        ++idx;
    }
    return '?';
}

float MeasureTextWidth(const char* text, size_t len, float scale) {
    if (!text || len == 0) return 0.0f;
    float w = 0.0f;
    size_t i = 0;
    while (i < len) {
        int ch = NextUtf8AsciiChar(text, len, i);
        if (ch < 32 || ch > 126) ch = '?';
        w += g_fontAtlas.glyphs[ch].advanceX * scale;
    }
    return w;
}

float MeasureTextWidthStr(const std::string& s, float scale) {
    return MeasureTextWidth(s.data(), s.size(), scale);
}

void DrawTextRange(DrawBuffer& db, float x, float y, Color col, const char* text, size_t len, float scale) {
    if (!text || len == 0 || col.a == 0) return;
    float px = std::floor(x);
    float py = std::floor(y);
    size_t i = 0;
    while (i < len) {
        int ch = NextUtf8AsciiChar(text, len, i);
        if (ch < 32 || ch > 126) ch = '?';
        const GlyphInfo& g = g_fontAtlas.glyphs[ch];
        if (ch != ' ' && g.widthPx > 0.0f && g.heightPx > 0.0f) {
            float gx0 = px + g.offsetX * scale;
            float gy0 = py;
            float gx1 = gx0 + g.widthPx * scale;
            float gy1 = gy0 + g.heightPx * scale;
            db.AddQuadUV(gx0, gy0, gx1, gy1, g.u0, g.v0, g.u1, g.v1, col);
        }
        px += g.advanceX * scale;
    }
}

void DrawTextClipped(DrawBuffer& db, const Rect& clip, float x, float y, Color col, const char* text, size_t len, float scale) {
    if (clip.Width() <= 1.0f || clip.Height() <= 1.0f) return;
    db.PushClipRect(clip);
    DrawTextRange(db, x, y, col, text, len, scale);
    db.PopClipRect();
}

// ============================================================================
// UI Context State
// ============================================================================
struct GroupState {
    float startX = 0.0f;
    float startY = 0.0f;
    float maxX = 0.0f;
    float maxY = 0.0f;
};

struct ContainerFrame {
    uint32_t id = 0;
    Rect outerRect{};
    Rect innerRect{};
    float curX = 0.0f;
    float curY = 0.0f;
    float startY = 0.0f;
    float maxContentX = 0.0f;
    float maxContentY = 0.0f;
    float scrollY = 0.0f;
    bool isChild = false;
    bool autoScrollBottom = false;

    bool nextSameLine = false;
    float sameLineX = 0.0f;
    float sameLineY = 0.0f;
    Rect lastItemRect{};
    bool lastItemHovered = false;
    std::vector<GroupState> groups;
};

struct TabBarState {
    uint32_t id = 0;
    float barY = 0.0f;
    float curTabX = 0.0f;
    float tabH = 0.0f;
    uint32_t selectedTabId = 0;
    bool firstTabSeenThisFrame = false;
    bool activeTabOpen = false;
};

struct OpenComboState {
    uint32_t id = 0;
    Rect anchorRect{};
    int selectedIdx = 0;
    std::vector<std::string> items;
    float scrollY = 0.0f;
    bool openedThisFrame = false;
};

struct UiContext {
    // Timing
    LARGE_INTEGER qpcFreq{};
    LARGE_INTEGER lastQpc{};
    float deltaTime = 1.0f / 60.0f;
    float elapsedTime = 0.0f;

    // Viewport & scaling
    float uiScale = 1.0f;
    float windowAlpha = 0.94f;
    float displayW = 1280.0f;
    float displayH = 720.0f;
    bool drawCursor = false;

    // Input state
    float mouseX = 0.0f;
    float mouseY = 0.0f;
    float prevMouseX = 0.0f;
    float prevMouseY = 0.0f;
    float mouseWheel = 0.0f;
    bool mouseDown[3]{};
    bool mouseClicked[3]{};
    bool mouseReleased[3]{};
    bool keyDown[256]{};
    bool keyPressed[256]{};
    std::string textInput;

    // Persistent main window geometry
    bool winGeomInitialized = false;
    float winX = 60.0f;
    float winY = 60.0f;
    float winW = 700.0f;
    float winH = 500.0f;
    bool draggingWindow = false;
    bool resizingWindow = false;
    float dragOffsetX = 0.0f;
    float dragOffsetY = 0.0f;

    // Active / focus widget state
    uint32_t activeWidgetId = 0;
    uint32_t focusedInputId = 0;
    std::string editBuf;
    size_t editCaret = 0;
    bool editSelectAll = false;
    float editScrollX = 0.0f;
    uint32_t lastAppliedInputId = 0;

    // Scrollable child states
    std::unordered_map<uint32_t, float> childScrollY;
    std::unordered_map<uint32_t, float> childMaxScroll;
    std::unordered_map<uint32_t, bool> childPinnedBottom;
    uint32_t activeScrollbarId = 0;
    float scrollbarDragOffset = 0.0f;

    // Tabs state
    std::unordered_map<uint32_t, uint32_t> selectedTabs;
    std::vector<TabBarState> tabBarStack;

    // Dropdown popup & commit state
    OpenComboState openCombo;
    Rect openComboPopupRect{};
    bool hasOpenComboPopupRect = false;
    uint32_t comboCommitId = 0;
    int comboCommitIdx = -1;

    // Tooltip state
    bool hasTooltip = false;
    std::string tooltipText;

    // Per-frame HUD overlay stacking state (corners: 0=TL, 1=TR, 2=BL, 3=BR)
    float hudCornerY[4]{};
    bool insideHud = false;
    int hudActiveCorner = 1;
    float hudPadX = 0.0f;
    float hudPadY = 0.0f;
    float hudStartY = 0.0f;
    size_t hudVertStart = 0;
    size_t hudIdxStart = 0;
    size_t hudCmdStart = 0;
    uint32_t hudPrevBackIdxCount = 0;

    // Per-frame building stacks
    std::vector<uint32_t> idStack;
    std::vector<ContainerFrame> containers;
    int disabledDepth = 0;
    float nextItemWidth = -1.0f;
    bool insideWindow = false;
    bool popupHoverBlocked = false;

    // Output layers
    DrawBuffer mainLayer;
    DrawBuffer overlayLayer;
    DrawData finalDrawData;
};

UiContext* g_ctx = nullptr;

// ============================================================================
// Clipboard & Caret Helpers
// ============================================================================
std::string GetClipboardUtf8() {
    if (!OpenClipboard(nullptr)) return "";
    std::string out;
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData) {
        const wchar_t* wstr = static_cast<const wchar_t*>(GlobalLock(hData));
        if (wstr) {
            out = WideToUtf8(wstr);
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();
    // Strip newlines for single-line inputs
    std::string clean;
    clean.reserve(out.size());
    for (char c : out) {
        if (static_cast<unsigned char>(c) >= 32 && c != 127) clean.push_back(c);
    }
    return clean;
}

void SetClipboardUtf8(const std::string& text) {
    if (!OpenClipboard(nullptr)) return;
    EmptyClipboard();
    std::wstring w = Utf8ToWide(text);
    size_t bytes = (w.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        void* dst = GlobalLock(hMem);
        if (dst) {
            std::memcpy(dst, w.data(), w.size() * sizeof(wchar_t));
            static_cast<wchar_t*>(dst)[w.size()] = L'\0';
            GlobalUnlock(hMem);
            if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
                GlobalFree(hMem);
            }
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
}

// Step one UTF-8 character left/right
size_t StepUtf8Left(const std::string& s, size_t pos) {
    if (pos == 0) return 0;
    --pos;
    while (pos > 0 && (static_cast<uint8_t>(s[pos]) & 0xC0) == 0x80) --pos;
    return pos;
}

size_t StepUtf8Right(const std::string& s, size_t pos) {
    if (pos >= s.size()) return s.size();
    ++pos;
    while (pos < s.size() && (static_cast<uint8_t>(s[pos]) & 0xC0) == 0x80) ++pos;
    return pos;
}

// ============================================================================
// Layout Helpers
// ============================================================================
float Scale() { return g_ctx ? g_ctx->uiScale : 1.0f; }
float LineH() { return g_fontAtlas.baseLineHeight * Scale(); }
float FramePadX() { return 8.0f * Scale(); }
float FramePadY() { return 4.0f * Scale(); }
float FrameH() { return LineH() + FramePadY() * 2.0f; }
float ItemSpX() { return 8.0f * Scale(); }
float ItemSpY() { return 6.0f * Scale(); }

uint32_t MakeId(const char* label) {
    uint32_t seed = g_ctx->idStack.empty() ? 0x811C9DC5u : g_ctx->idStack.back();
    return HashStr(seed, label ? label : "");
}

ContainerFrame& CurContainer() {
    return g_ctx->containers.back();
}

void GetNextItemPos(float& outX, float& outY) {
    ContainerFrame& c = CurContainer();
    if (c.nextSameLine) {
        outX = c.sameLineX;
        outY = c.sameLineY;
    } else {
        outX = c.groups.empty() ? c.innerRect.x0 : c.groups.back().startX;
        outY = c.curY;
    }
}

void CommitItemRect(const Rect& r, bool trackHover = true) {
    ContainerFrame& c = CurContainer();
    c.lastItemRect = r;
    if (trackHover) {
        Rect hitClip = g_ctx->mainLayer.CurrentClip();
        c.lastItemHovered = (g_ctx->disabledDepth == 0) &&
                            !g_ctx->popupHoverBlocked &&
                            hitClip.Contains(g_ctx->mouseX, g_ctx->mouseY) &&
                            r.Contains(g_ctx->mouseX, g_ctx->mouseY);
    } else {
        c.lastItemHovered = false;
    }
    c.nextSameLine = false;

    if (r.x1 > c.maxContentX) c.maxContentX = r.x1;
    if (r.y1 > c.maxContentY) c.maxContentY = r.y1;

    float nextY = r.y1 + ItemSpY();
    if (nextY > c.curY) c.curY = nextY;

    if (!c.groups.empty()) {
        GroupState& g = c.groups.back();
        if (r.x1 > g.maxX) g.maxX = r.x1;
        if (r.y1 > g.maxY) g.maxY = r.y1;
    }
}

float ConsumeItemWidth(float defaultWidth) {
    float w = defaultWidth;
    if (g_ctx->nextItemWidth > 0.0f) {
        w = g_ctx->nextItemWidth;
        g_ctx->nextItemWidth = -1.0f;
    }
    ContainerFrame& c = CurContainer();
    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float maxAvail = std::max(60.0f * Scale(), c.innerRect.x1 - x);
    return std::min(w, maxAvail);
}

bool IsRectHovered(const Rect& r) {
    if (!g_ctx || g_ctx->disabledDepth > 0 || g_ctx->popupHoverBlocked) return false;
    return g_ctx->mainLayer.CurrentClip().Contains(g_ctx->mouseX, g_ctx->mouseY) &&
           r.Contains(g_ctx->mouseX, g_ctx->mouseY);
}

// Shared text editing interaction inside a given box rect
// Returns: bit 0 = text changed, bit 1 = enter pressed / submitted, bit 2 = focus lost
int RunTextBoxLogic(
    uint32_t id,
    const Rect& box,
    const std::string& externalText,
    std::string& inOutBuffer,
    bool numericFilter,
    bool allowFloat,
    const char* hint) {
    bool hovered = IsRectHovered(box);
    bool isFocused = (g_ctx->focusedInputId == id);
    int result = 0;

    if (g_ctx->mouseClicked[0]) {
        if (hovered && g_ctx->disabledDepth == 0) {
            if (!isFocused) {
                g_ctx->focusedInputId = id;
                g_ctx->editBuf = externalText;
                g_ctx->editCaret = g_ctx->editBuf.size();
                g_ctx->editSelectAll = true;
                g_ctx->editScrollX = 0.0f;
                isFocused = true;
            } else {
                // Position caret near click
                float relX = g_ctx->mouseX - (box.x0 + FramePadX() - g_ctx->editScrollX);
                float acc = 0.0f;
                size_t bestPos = g_ctx->editBuf.size();
                size_t i = 0;
                while (i < g_ctx->editBuf.size()) {
                    size_t charStart = i;
                    int ch = NextUtf8AsciiChar(g_ctx->editBuf.data(), g_ctx->editBuf.size(), i);
                    if (ch < 32 || ch > 126) ch = '?';
                    float adv = g_fontAtlas.glyphs[ch].advanceX * Scale();
                    if (relX < acc + adv * 0.5f) {
                        bestPos = charStart;
                        break;
                    }
                    acc += adv;
                }
                g_ctx->editCaret = bestPos;
                g_ctx->editSelectAll = false;
            }
        } else if (isFocused) {
            inOutBuffer = g_ctx->editBuf;
            g_ctx->focusedInputId = 0;
            g_ctx->editSelectAll = false;
            isFocused = false;
            result |= 4; // focus lost -> commit
        }
    }

    if (isFocused) {
        bool ctrlDown = g_ctx->keyDown[VK_CONTROL];
        if (g_ctx->keyPressed[VK_ESCAPE]) {
            g_ctx->editBuf = externalText;
            g_ctx->focusedInputId = 0;
            g_ctx->editSelectAll = false;
            isFocused = false;
        } else if (g_ctx->keyPressed[VK_RETURN]) {
            inOutBuffer = g_ctx->editBuf;
            g_ctx->focusedInputId = 0;
            g_ctx->editSelectAll = false;
            isFocused = false;
            result |= 2;
        } else {
            if (ctrlDown && g_ctx->keyPressed['A']) {
                g_ctx->editSelectAll = true;
                g_ctx->editCaret = g_ctx->editBuf.size();
            }
            if (ctrlDown && g_ctx->keyPressed['C']) {
                SetClipboardUtf8(g_ctx->editBuf);
            }
            if (ctrlDown && g_ctx->keyPressed['V']) {
                std::string paste = GetClipboardUtf8();
                if (!paste.empty()) {
                    if (g_ctx->editSelectAll) {
                        g_ctx->editBuf.clear();
                        g_ctx->editCaret = 0;
                        g_ctx->editSelectAll = false;
                    }
                    if (numericFilter) {
                        std::string filtered;
                        for (char ch : paste) {
                            if ((ch >= '0' && ch <= '9') || ch == '-' || (allowFloat && (ch == '.' || ch == 'e' || ch == 'E' || ch == '+'))) {
                                filtered.push_back(ch);
                            }
                        }
                        paste = filtered;
                    }
                    g_ctx->editBuf.insert(g_ctx->editCaret, paste);
                    g_ctx->editCaret += paste.size();
                    result |= 1;
                }
            }
            if (g_ctx->keyPressed[VK_LEFT]) {
                g_ctx->editSelectAll = false;
                g_ctx->editCaret = StepUtf8Left(g_ctx->editBuf, g_ctx->editCaret);
            }
            if (g_ctx->keyPressed[VK_RIGHT]) {
                g_ctx->editSelectAll = false;
                g_ctx->editCaret = StepUtf8Right(g_ctx->editBuf, g_ctx->editCaret);
            }
            if (g_ctx->keyPressed[VK_HOME]) {
                g_ctx->editSelectAll = false;
                g_ctx->editCaret = 0;
            }
            if (g_ctx->keyPressed[VK_END]) {
                g_ctx->editSelectAll = false;
                g_ctx->editCaret = g_ctx->editBuf.size();
            }
            if (g_ctx->keyPressed[VK_BACK]) {
                if (g_ctx->editSelectAll) {
                    g_ctx->editBuf.clear();
                    g_ctx->editCaret = 0;
                    g_ctx->editSelectAll = false;
                    result |= 1;
                } else if (g_ctx->editCaret > 0) {
                    size_t prev = StepUtf8Left(g_ctx->editBuf, g_ctx->editCaret);
                    g_ctx->editBuf.erase(prev, g_ctx->editCaret - prev);
                    g_ctx->editCaret = prev;
                    result |= 1;
                }
            }
            if (g_ctx->keyPressed[VK_DELETE]) {
                if (g_ctx->editSelectAll) {
                    g_ctx->editBuf.clear();
                    g_ctx->editCaret = 0;
                    g_ctx->editSelectAll = false;
                    result |= 1;
                } else if (g_ctx->editCaret < g_ctx->editBuf.size()) {
                    size_t next = StepUtf8Right(g_ctx->editBuf, g_ctx->editCaret);
                    g_ctx->editBuf.erase(g_ctx->editCaret, next - g_ctx->editCaret);
                    result |= 1;
                }
            }
            if (!ctrlDown && !g_ctx->textInput.empty()) {
                std::string ins;
                for (char ch : g_ctx->textInput) {
                    if (numericFilter) {
                        bool ok = (ch >= '0' && ch <= '9') || ch == '-' || (allowFloat && (ch == '.' || ch == 'e' || ch == 'E' || ch == '+'));
                        if (!ok) continue;
                    }
                    ins.push_back(ch);
                }
                if (!ins.empty()) {
                    if (g_ctx->editSelectAll) {
                        g_ctx->editBuf.clear();
                        g_ctx->editCaret = 0;
                        g_ctx->editSelectAll = false;
                    }
                    g_ctx->editBuf.insert(g_ctx->editCaret, ins);
                    g_ctx->editCaret += ins.size();
                    result |= 1;
                }
            }
            inOutBuffer = g_ctx->editBuf;
        }
    }

    // Draw box
    Color bg = isFocused ? kColFrameActive : (hovered ? kColFrameHovered : kColFrameBg);
    Color border = isFocused ? kColAccent : kColFrameBorder;
    g_ctx->mainLayer.AddRectFilled(box, bg);
    g_ctx->mainLayer.AddRectBorder(box, border, 1.0f);

    const std::string& dispStr = isFocused ? g_ctx->editBuf : externalText;
    float innerW = std::max(8.0f, box.Width() - FramePadX() * 2.0f);

    if (isFocused) {
        size_t clampedCaret = std::min(g_ctx->editCaret, dispStr.size());
        float caretXOffset = MeasureTextWidth(dispStr.data(), clampedCaret, Scale());
        if (caretXOffset - g_ctx->editScrollX > innerW - 2.0f) {
            g_ctx->editScrollX = caretXOffset - innerW + 2.0f;
        } else if (caretXOffset - g_ctx->editScrollX < 0.0f) {
            g_ctx->editScrollX = caretXOffset;
        }
        g_ctx->editScrollX = std::max(0.0f, g_ctx->editScrollX);
    }

    float textX = box.x0 + FramePadX() - (isFocused ? g_ctx->editScrollX : 0.0f);
    float textY = box.y0 + (box.Height() - LineH()) * 0.5f;
    Rect textClip{box.x0 + 2.0f, box.y0 + 1.0f, box.x1 - 2.0f, box.y1 - 1.0f};

    g_ctx->mainLayer.PushClipRect(textClip);
    if (isFocused && g_ctx->editSelectAll && !dispStr.empty()) {
        float selW = std::min(innerW, MeasureTextWidthStr(dispStr, Scale()));
        g_ctx->mainLayer.AddRectFilled({box.x0 + FramePadX(), textY, box.x0 + FramePadX() + selW, textY + LineH()},
                                       kColAccent.WithAlpha(90));
    }
    if (dispStr.empty() && !isFocused && hint && hint[0] != '\0') {
        DrawTextRange(g_ctx->mainLayer, box.x0 + FramePadX(), textY, kColTextDisabled, hint, std::strlen(hint), Scale());
    } else if (!dispStr.empty()) {
        Color tcol = (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText;
        DrawTextRange(g_ctx->mainLayer, textX, textY, tcol, dispStr.data(), dispStr.size(), Scale());
    }
    if (isFocused) {
        // Blink every 0.5s
        if (std::fmod(g_ctx->elapsedTime, 1.0f) < 0.65f) {
            size_t clampedCaret = std::min(g_ctx->editCaret, dispStr.size());
            float caretX = box.x0 + FramePadX() - g_ctx->editScrollX + MeasureTextWidth(dispStr.data(), clampedCaret, Scale());
            g_ctx->mainLayer.AddRectFilled({caretX, textY + 1.0f, caretX + 1.5f, textY + LineH() - 1.0f}, kColAccentBright);
        }
    }
    g_ctx->mainLayer.PopClipRect();

    return result;
}

} // namespace

// ============================================================================
// Public Lifecycle & Input API
// ============================================================================
void CreateContext() {
    BuildSystemFontAtlas();
    if (!g_ctx) {
        g_ctx = new UiContext();
        QueryPerformanceFrequency(&g_ctx->qpcFreq);
        QueryPerformanceCounter(&g_ctx->lastQpc);
    }
}

void DestroyContext() {
    delete g_ctx;
    g_ctx = nullptr;
}

bool HasContext() {
    return g_ctx != nullptr;
}

const FontAtlasData& GetFontAtlas() {
    BuildSystemFontAtlas();
    return g_fontAtlas;
}

bool HandleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    (void)hwnd;
    if (!g_ctx) return false;

    switch (msg) {
        case WM_MOUSEMOVE: {
            g_ctx->mouseX = static_cast<float>(static_cast<int>(static_cast<short>(LOWORD(lParam))));
            g_ctx->mouseY = static_cast<float>(static_cast<int>(static_cast<short>(HIWORD(lParam))));
            return true;
        }
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: {
            g_ctx->mouseX = static_cast<float>(static_cast<int>(static_cast<short>(LOWORD(lParam))));
            g_ctx->mouseY = static_cast<float>(static_cast<int>(static_cast<short>(HIWORD(lParam))));
            if (!g_ctx->mouseDown[0]) g_ctx->mouseClicked[0] = true;
            g_ctx->mouseDown[0] = true;
            return true;
        }
        case WM_LBUTTONUP: {
            g_ctx->mouseX = static_cast<float>(static_cast<int>(static_cast<short>(LOWORD(lParam))));
            g_ctx->mouseY = static_cast<float>(static_cast<int>(static_cast<short>(HIWORD(lParam))));
            g_ctx->mouseDown[0] = false;
            g_ctx->mouseReleased[0] = true;
            return true;
        }
        case WM_RBUTTONDOWN:
        case WM_RBUTTONDBLCLK: {
            if (!g_ctx->mouseDown[1]) g_ctx->mouseClicked[1] = true;
            g_ctx->mouseDown[1] = true;
            return true;
        }
        case WM_RBUTTONUP: {
            g_ctx->mouseDown[1] = false;
            g_ctx->mouseReleased[1] = true;
            return true;
        }
        case WM_MBUTTONDOWN: {
            if (!g_ctx->mouseDown[2]) g_ctx->mouseClicked[2] = true;
            g_ctx->mouseDown[2] = true;
            return true;
        }
        case WM_MBUTTONUP: {
            g_ctx->mouseDown[2] = false;
            g_ctx->mouseReleased[2] = true;
            return true;
        }
        case WM_MOUSEWHEEL: {
            float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wParam)) / static_cast<float>(WHEEL_DELTA);
            g_ctx->mouseWheel += delta;
            return true;
        }
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            size_t vk = static_cast<size_t>(wParam);
            if (vk < 256) {
                g_ctx->keyDown[vk] = true;
                g_ctx->keyPressed[vk] = true;
            }
            return true;
        }
        case WM_KEYUP:
        case WM_SYSKEYUP: {
            size_t vk = static_cast<size_t>(wParam);
            if (vk < 256) {
                g_ctx->keyDown[vk] = false;
            }
            return true;
        }
        case WM_CHAR: {
            uint32_t cp = static_cast<uint32_t>(wParam);
            if (cp >= 32 && cp != 127 && cp < 0x10000) {
                wchar_t w = static_cast<wchar_t>(cp);
                g_ctx->textInput += WideToUtf8(std::wstring(1, w));
            }
            return true;
        }
        case WM_KILLFOCUS: {
            std::memset(g_ctx->mouseDown, 0, sizeof(g_ctx->mouseDown));
            std::memset(g_ctx->keyDown, 0, sizeof(g_ctx->keyDown));
            g_ctx->draggingWindow = false;
            g_ctx->resizingWindow = false;
            g_ctx->activeWidgetId = 0;
            g_ctx->activeScrollbarId = 0;
            return true;
        }
        default:
            return false;
    }
}

void BeginFrame(HWND hwnd, float renderW, float renderH, bool drawSoftwareCursor) {
    if (!g_ctx) CreateContext();

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (g_ctx->qpcFreq.QuadPart > 0) {
        float dt = static_cast<float>(now.QuadPart - g_ctx->lastQpc.QuadPart) /
                   static_cast<float>(g_ctx->qpcFreq.QuadPart);
        g_ctx->deltaTime = std::clamp(dt, 0.0001f, 0.1f);
    }
    g_ctx->lastQpc = now;
    g_ctx->elapsedTime += g_ctx->deltaTime;

    g_ctx->displayW = std::max(1.0f, renderW);
    g_ctx->displayH = std::max(1.0f, renderH);
    g_ctx->drawCursor = drawSoftwareCursor;

    // Poll cursor position and map client coordinates -> render coordinates
    if (hwnd && IsWindow(hwnd)) {
        RECT crc{};
        if (GetClientRect(hwnd, &crc)) {
            int cw = crc.right - crc.left;
            int ch = crc.bottom - crc.top;
            if (GetForegroundWindow() == hwnd) {
                POINT pt{};
                if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt)) {
                    g_ctx->mouseX = static_cast<float>(pt.x);
                    g_ctx->mouseY = static_cast<float>(pt.y);
                }
            }
            if (cw > 0 && ch > 0) {
                g_ctx->mouseX = g_ctx->mouseX * (g_ctx->displayW / static_cast<float>(cw));
                g_ctx->mouseY = g_ctx->mouseY * (g_ctx->displayH / static_cast<float>(ch));
            }
        }
    }

    // Update modifier key states from GetKeyState
    g_ctx->keyDown[VK_CONTROL] = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    g_ctx->keyDown[VK_SHIFT] = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    g_ctx->keyDown[VK_MENU] = (GetKeyState(VK_MENU) & 0x8000) != 0;

    Rect fullClip{0.0f, 0.0f, g_ctx->displayW, g_ctx->displayH};
    g_ctx->mainLayer.Clear(fullClip);
    g_ctx->overlayLayer.Clear(fullClip);
    g_ctx->idStack.clear();
    g_ctx->containers.clear();
    g_ctx->tabBarStack.clear();
    g_ctx->disabledDepth = 0;
    g_ctx->nextItemWidth = -1.0f;
    g_ctx->insideWindow = false;
    g_ctx->insideHud = false;
    for (int i = 0; i < 4; ++i) {
        g_ctx->hudCornerY[i] = 14.0f * Scale();
    }
    g_ctx->hasTooltip = false;
    g_ctx->tooltipText.clear();
    g_ctx->openCombo.openedThisFrame = false;

    // Block background hover if an open combo popup currently sits under the mouse
    g_ctx->popupHoverBlocked = (g_ctx->openCombo.id != 0 && g_ctx->hasOpenComboPopupRect &&
                                g_ctx->openComboPopupRect.Contains(g_ctx->mouseX, g_ctx->mouseY));
}

void EndFrame() {
    if (!g_ctx) return;

    // Release active widget / scrollbar if LMB went up
    if (!g_ctx->mouseDown[0]) {
        g_ctx->activeWidgetId = 0;
        g_ctx->activeScrollbarId = 0;
        g_ctx->draggingWindow = false;
        g_ctx->resizingWindow = false;
    }

    // Render and handle open Combo dropdown popup in overlayLayer
    g_ctx->hasOpenComboPopupRect = false;
    if (g_ctx->openCombo.id != 0) {
        OpenComboState& oc = g_ctx->openCombo;
        size_t maxVis = std::min<size_t>(8, std::max<size_t>(1, oc.items.size()));
        float rowH = FrameH();
        float popW = std::max(oc.anchorRect.Width(), 140.0f * Scale());
        float popH = static_cast<float>(maxVis) * rowH + 6.0f;
        float popX = oc.anchorRect.x0;
        float popY = oc.anchorRect.y1 + 2.0f;
        if (popY + popH > g_ctx->displayH - 4.0f) {
            float aboveY = oc.anchorRect.y0 - popH - 2.0f;
            if (aboveY >= 4.0f) popY = aboveY;
        }
        if (popX + popW > g_ctx->displayW - 4.0f) {
            popX = std::max(4.0f, g_ctx->displayW - 4.0f - popW);
        }

        Rect popRect{popX, popY, popX + popW, popY + popH};
        g_ctx->openComboPopupRect = popRect;
        g_ctx->hasOpenComboPopupRect = true;

        bool needScroll = oc.items.size() > maxVis;
        float sbW = needScroll ? (10.0f * Scale()) : 0.0f;
        float totalH = static_cast<float>(oc.items.size()) * rowH;
        float viewH = popH - 6.0f;
        float maxScroll = std::max(0.0f, totalH - viewH);
        if (popRect.Contains(g_ctx->mouseX, g_ctx->mouseY) && std::fabs(g_ctx->mouseWheel) > 0.001f) {
            oc.scrollY -= g_ctx->mouseWheel * rowH * 2.0f;
            g_ctx->mouseWheel = 0.0f;
        }
        oc.scrollY = std::clamp(oc.scrollY, 0.0f, maxScroll);

        g_ctx->overlayLayer.AddRectFilled(popRect, kColPopupBg);
        g_ctx->overlayLayer.AddRectBorder(popRect, kColAccent, 1.0f);

        Rect listClip{popRect.x0 + 2.0f, popRect.y0 + 3.0f, popRect.x1 - 2.0f - sbW, popRect.y1 - 3.0f};
        g_ctx->overlayLayer.PushClipRect(listClip);
        int clickedItem = -1;
        for (size_t i = 0; i < oc.items.size(); ++i) {
            float ry0 = popRect.y0 + 3.0f + static_cast<float>(i) * rowH - oc.scrollY;
            float ry1 = ry0 + rowH;
            if (ry1 < listClip.y0 || ry0 > listClip.y1) continue;
            Rect rowRect{listClip.x0, ry0, listClip.x1, ry1};
            bool rowHov = listClip.Contains(g_ctx->mouseX, g_ctx->mouseY) && rowRect.Contains(g_ctx->mouseX, g_ctx->mouseY);
            bool isSel = (static_cast<int>(i) == oc.selectedIdx);
            if (rowHov) {
                g_ctx->overlayLayer.AddRectFilled(rowRect, kColButtonHovered);
            } else if (isSel) {
                g_ctx->overlayLayer.AddRectFilled(rowRect, kColTabSelected);
            }
            float ty = ry0 + (rowH - LineH()) * 0.5f;
            DrawTextRange(g_ctx->overlayLayer, rowRect.x0 + FramePadX(), ty, kColText,
                          oc.items[i].data(), oc.items[i].size(), Scale());
            if (rowHov && g_ctx->mouseClicked[0]) {
                clickedItem = static_cast<int>(i);
            }
        }
        g_ctx->overlayLayer.PopClipRect();

        if (needScroll && maxScroll > 0.0f) {
            Rect track{popRect.x1 - sbW, popRect.y0 + 3.0f, popRect.x1 - 2.0f, popRect.y1 - 3.0f};
            g_ctx->overlayLayer.AddRectFilled(track, kColScrollTrack);
            float frac = viewH / totalH;
            float thumbH = std::max(16.0f, track.Height() * frac);
            float thumbY = track.y0 + (oc.scrollY / maxScroll) * (track.Height() - thumbH);
            g_ctx->overlayLayer.AddRectFilled({track.x0 + 1.0f, thumbY, track.x1 - 1.0f, thumbY + thumbH}, kColScrollThumb);
        }

        if (clickedItem >= 0) {
            g_ctx->comboCommitId = oc.id;
            g_ctx->comboCommitIdx = clickedItem;
            oc.id = 0;
        } else if (g_ctx->mouseClicked[0] && !oc.openedThisFrame &&
                   !popRect.Contains(g_ctx->mouseX, g_ctx->mouseY) &&
                   !oc.anchorRect.Contains(g_ctx->mouseX, g_ctx->mouseY)) {
            oc.id = 0;
        } else if (g_ctx->keyPressed[VK_ESCAPE]) {
            oc.id = 0;
        }
    }

    // Render tooltip in overlayLayer
    if (g_ctx->hasTooltip && !g_ctx->tooltipText.empty()) {
        float maxTipW = 340.0f * Scale();
        float pad = 8.0f * Scale();
        // Split / wrap tooltip text
        std::vector<std::string> lines;
        std::string cur;
        size_t pos = 0;
        while (pos < g_ctx->tooltipText.size()) {
            size_t sp = g_ctx->tooltipText.find_first_of(" \n", pos);
            std::string word = (sp == std::string::npos)
                ? g_ctx->tooltipText.substr(pos)
                : g_ctx->tooltipText.substr(pos, sp - pos);
            bool isNl = (sp != std::string::npos && g_ctx->tooltipText[sp] == '\n');
            std::string cand = cur.empty() ? word : (cur + " " + word);
            if (!cur.empty() && MeasureTextWidthStr(cand, Scale()) > maxTipW) {
                lines.push_back(cur);
                cur = word;
            } else {
                cur = cand;
            }
            if (isNl) {
                lines.push_back(cur);
                cur.clear();
            }
            pos = (sp == std::string::npos) ? g_ctx->tooltipText.size() : (sp + 1);
        }
        if (!cur.empty()) lines.push_back(cur);

        float tipW = 0.0f;
        for (const auto& l : lines) {
            tipW = std::max(tipW, MeasureTextWidthStr(l, Scale()));
        }
        tipW += pad * 2.0f;
        float tipH = static_cast<float>(lines.size()) * (LineH() + 2.0f) + pad * 2.0f;
        float tx = g_ctx->mouseX + 16.0f * Scale();
        float ty = g_ctx->mouseY + 18.0f * Scale();
        if (tx + tipW > g_ctx->displayW - 6.0f) tx = std::max(6.0f, g_ctx->displayW - 6.0f - tipW);
        if (ty + tipH > g_ctx->displayH - 6.0f) ty = std::max(6.0f, g_ctx->mouseY - tipH - 6.0f);

        Rect tr{tx, ty, tx + tipW, ty + tipH};
        g_ctx->overlayLayer.AddRectFilled(tr, kColTooltipBg);
        g_ctx->overlayLayer.AddRectBorder(tr, kColAccent, 1.0f);
        float ly = ty + pad;
        for (const auto& l : lines) {
            DrawTextRange(g_ctx->overlayLayer, tx + pad, ly, kColText, l.data(), l.size(), Scale());
            ly += LineH() + 2.0f;
        }
    }

    // Software cursor for in-game overlays
    if (g_ctx->drawCursor) {
        float mx = g_ctx->mouseX;
        float my = g_ctx->mouseY;
        float s = std::clamp(Scale(), 0.85f, 1.75f);
        // Dark shadow / outline triangles slightly larger, then crisp white inner arrow
        g_ctx->overlayLayer.AddTriangleFilled(mx - 1.0f, my - 1.0f, mx + 14.0f * s, my + 10.5f * s, mx + 5.5f * s, my + 12.0f * s, Color(10, 12, 16, 230));
        g_ctx->overlayLayer.AddTriangleFilled(mx - 1.0f, my - 1.0f, mx + 5.5f * s, my + 12.0f * s, mx - 1.0f, my + 17.5f * s, Color(10, 12, 16, 230));

        g_ctx->overlayLayer.AddTriangleFilled(mx, my, mx + 12.0f * s, my + 9.5f * s, mx + 5.0f * s, my + 10.8f * s, Color(245, 248, 255, 255));
        g_ctx->overlayLayer.AddTriangleFilled(mx, my, mx + 5.0f * s, my + 10.8f * s, mx, my + 15.2f * s, Color(245, 248, 255, 255));
    }

    // Merge mainLayer + overlayLayer into finalDrawData
    DrawData& dd = g_ctx->finalDrawData;
    dd.displayW = g_ctx->displayW;
    dd.displayH = g_ctx->displayH;
    dd.vertices = g_ctx->mainLayer.vertices;
    dd.indices = g_ctx->mainLayer.indices;
    dd.cmds = g_ctx->mainLayer.cmds;

    uint32_t vBase = static_cast<uint32_t>(dd.vertices.size());
    uint32_t iBase = static_cast<uint32_t>(dd.indices.size());
    dd.vertices.insert(dd.vertices.end(), g_ctx->overlayLayer.vertices.begin(), g_ctx->overlayLayer.vertices.end());
    for (uint32_t idx : g_ctx->overlayLayer.indices) {
        dd.indices.push_back(vBase + idx);
    }
    for (const DrawCmd& cmd : g_ctx->overlayLayer.cmds) {
        if (cmd.indexCount == 0) continue;
        DrawCmd shifted = cmd;
        shifted.indexOffset += iBase;
        dd.cmds.push_back(shifted);
    }

    // Remove empty commands
    dd.cmds.erase(std::remove_if(dd.cmds.begin(), dd.cmds.end(), [](const DrawCmd& c) { return c.indexCount == 0; }),
                  dd.cmds.end());

    // Clear per-frame input edges
    g_ctx->prevMouseX = g_ctx->mouseX;
    g_ctx->prevMouseY = g_ctx->mouseY;
    g_ctx->mouseWheel = 0.0f;
    std::memset(g_ctx->mouseClicked, 0, sizeof(g_ctx->mouseClicked));
    std::memset(g_ctx->mouseReleased, 0, sizeof(g_ctx->mouseReleased));
    std::memset(g_ctx->keyPressed, 0, sizeof(g_ctx->keyPressed));
    g_ctx->textInput.clear();
}

const DrawData& GetDrawData() {
    static DrawData empty;
    return g_ctx ? g_ctx->finalDrawData : empty;
}

void SetUiScale(float scale) {
    if (g_ctx) g_ctx->uiScale = std::clamp(scale, 0.75f, 2.5f);
}

void SetWindowAlpha(float alpha) {
    if (g_ctx) g_ctx->windowAlpha = std::clamp(alpha, 0.35f, 1.0f);
}

Color ColorFromHex(uint32_t hexRgbOrArgb, uint8_t defaultAlpha) {
    uint8_t a = (hexRgbOrArgb > 0xFFFFFFu)
        ? static_cast<uint8_t>((hexRgbOrArgb >> 24) & 0xFFu)
        : defaultAlpha;
    return Color(
        static_cast<uint8_t>((hexRgbOrArgb >> 16) & 0xFFu),
        static_cast<uint8_t>((hexRgbOrArgb >> 8) & 0xFFu),
        static_cast<uint8_t>(hexRgbOrArgb & 0xFFu),
        a);
}

bool BeginHudPanel(const char* id, int corner, float alpha, float widthUnscaled) {
    if (!g_ctx || g_ctx->insideHud) return false;

    int cIdx = std::clamp(corner, 0, 3);
    float marginX = 14.0f * Scale();
    float panelW = std::min(std::max(160.0f, widthUnscaled) * Scale(),
                            std::max(160.0f, g_ctx->displayW - marginX * 2.0f));
    float x0 = (cIdx == 1 || cIdx == 3) ? std::max(marginX, g_ctx->displayW - marginX - panelW) : marginX;
    float x1 = x0 + panelW;
    float padX = 10.0f * Scale();
    float padY = 8.0f * Scale();

    g_ctx->hudActiveCorner = cIdx;
    g_ctx->hudPadX = padX;
    g_ctx->hudPadY = padY;
    g_ctx->hudStartY = padY;
    g_ctx->hudVertStart = g_ctx->mainLayer.vertices.size();
    g_ctx->hudIdxStart = g_ctx->mainLayer.indices.size();
    g_ctx->hudCmdStart = g_ctx->mainLayer.cmds.size();
    g_ctx->hudPrevBackIdxCount = g_ctx->mainLayer.cmds.empty() ? 0 : g_ctx->mainLayer.cmds.back().indexCount;

    // Isolate HUD draw commands within its horizontal span so final Y relocation is exact
    g_ctx->mainLayer.PushClipRect({x0, 0.0f, x1, g_ctx->displayH});

    uint8_t bgA = static_cast<uint8_t>(std::clamp(alpha * 255.0f, 30.0f, 250.0f));
    uint8_t borderA = static_cast<uint8_t>(std::min<int>(255, static_cast<int>(bgA) + 25));
    // Placeholder height 100px; vertices [0..19] patched to measured panelH in EndHudPanel
    g_ctx->mainLayer.AddRectFilled({x0, 0.0f, x1, 100.0f}, Color(13, 17, 25, bgA));
    g_ctx->mainLayer.AddRectBorder({x0, 0.0f, x1, 100.0f}, Color(72, 118, 178, borderA), 1.0f);

    ContainerFrame hud{};
    hud.id = HashStr(0x811C9DC5u, id ? id : "HudPanel");
    hud.outerRect = {x0, 0.0f, x1, g_ctx->displayH};
    hud.innerRect = {x0 + padX, padY, x1 - padX, g_ctx->displayH};
    hud.curX = hud.innerRect.x0;
    hud.curY = padY;
    hud.startY = padY;
    hud.maxContentX = hud.innerRect.x0;
    hud.maxContentY = padY;
    hud.isChild = false;

    g_ctx->containers.push_back(hud);
    g_ctx->insideHud = true;
    return true;
}

void EndHudPanel() {
    if (!g_ctx || !g_ctx->insideHud) return;
    g_ctx->mainLayer.PopClipRect();
    ContainerFrame hud = g_ctx->containers.back();
    g_ctx->containers.pop_back();
    g_ctx->insideHud = false;

    if (hud.maxContentY <= g_ctx->hudStartY + 0.5f) {
        g_ctx->mainLayer.vertices.resize(g_ctx->hudVertStart);
        g_ctx->mainLayer.indices.resize(g_ctx->hudIdxStart);
        g_ctx->mainLayer.cmds.resize(g_ctx->hudCmdStart);
        if (!g_ctx->mainLayer.cmds.empty()) {
            g_ctx->mainLayer.cmds.back().indexCount = g_ctx->hudPrevBackIdxCount;
        }
        return;
    }

    float panelH = std::floor((hud.maxContentY - g_ctx->hudStartY) + g_ctx->hudPadY * 2.0f);
    size_t v0 = g_ctx->hudVertStart;
    if (v0 + 20 <= g_ctx->mainLayer.vertices.size()) {
        auto& verts = g_ctx->mainLayer.vertices;
        // Fill rect bottom
        verts[v0 + 2].y = panelH;
        verts[v0 + 3].y = panelH;
        // Bottom border quad ([8..11])
        verts[v0 + 8].y = panelH - 1.0f;
        verts[v0 + 9].y = panelH - 1.0f;
        verts[v0 + 10].y = panelH;
        verts[v0 + 11].y = panelH;
        // Left border quad ([12..15]) bottom vertices
        verts[v0 + 14].y = panelH - 1.0f;
        verts[v0 + 15].y = panelH - 1.0f;
        // Right border quad ([16..19]) bottom vertices
        verts[v0 + 18].y = panelH - 1.0f;
        verts[v0 + 19].y = panelH - 1.0f;
    }

    int cIdx = g_ctx->hudActiveCorner;
    float finalY0 = (cIdx <= 1)
        ? g_ctx->hudCornerY[cIdx]
        : std::max(6.0f, g_ctx->displayH - g_ctx->hudCornerY[cIdx] - panelH);
    g_ctx->hudCornerY[cIdx] += panelH + 8.0f * Scale();

    for (size_t k = v0; k < g_ctx->mainLayer.vertices.size(); ++k) {
        g_ctx->mainLayer.vertices[k].y += finalY0;
    }
    for (size_t ci = g_ctx->hudCmdStart; ci < g_ctx->mainLayer.cmds.size(); ++ci) {
        Rect& cr = g_ctx->mainLayer.cmds[ci].clipRect;
        cr.y0 = std::max(finalY0, cr.y0 + finalY0);
        cr.y1 = std::min(finalY0 + panelH, cr.y1 + finalY0);
    }
}

// ============================================================================
// Window Container
// ============================================================================
bool BeginWindow(const char* title, bool isPopupFullscreen, bool* outCloseClicked) {
    if (outCloseClicked) *outCloseClicked = false;
    if (!g_ctx) return false;

    float padX = 12.0f * Scale();
    float padY = 10.0f * Scale();
    Rect winRect{};

    if (isPopupFullscreen) {
        winRect = {0.0f, 0.0f, g_ctx->displayW, g_ctx->displayH};
        Color bg = kColWindowBg.WithAlpha(255);
        g_ctx->mainLayer.AddRectFilled(winRect, bg);
    } else {
        if (!g_ctx->winGeomInitialized) {
            g_ctx->winW = std::min(700.0f, std::max(420.0f, g_ctx->displayW - 40.0f));
            g_ctx->winH = std::min(500.0f, std::max(300.0f, g_ctx->displayH - 40.0f));
            g_ctx->winX = std::max(10.0f, (g_ctx->displayW - g_ctx->winW) * 0.5f);
            g_ctx->winY = std::max(10.0f, (g_ctx->displayH - g_ctx->winH) * 0.5f);
            g_ctx->winGeomInitialized = true;
        }

        float minW = std::min(460.0f * Scale(), g_ctx->displayW);
        float minH = std::min(320.0f * Scale(), g_ctx->displayH);
        float titleH = LineH() + 10.0f * Scale();
        float gripSz = 16.0f * Scale();

        Rect curRect{g_ctx->winX, g_ctx->winY, g_ctx->winX + g_ctx->winW, g_ctx->winY + g_ctx->winH};
        Rect titleBar{curRect.x0, curRect.y0, curRect.x1, curRect.y0 + titleH};
        Rect closeBtn{curRect.x1 - titleH + 3.0f, curRect.y0 + 3.0f, curRect.x1 - 4.0f, curRect.y0 + titleH - 3.0f};
        Rect resizeGrip{curRect.x1 - gripSz, curRect.y1 - gripSz, curRect.x1, curRect.y1};

        bool closeHov = !g_ctx->popupHoverBlocked && closeBtn.Contains(g_ctx->mouseX, g_ctx->mouseY);
        if (g_ctx->mouseClicked[0] && !g_ctx->popupHoverBlocked) {
            if (closeHov) {
                if (outCloseClicked) *outCloseClicked = true;
            } else if (titleBar.Contains(g_ctx->mouseX, g_ctx->mouseY)) {
                g_ctx->draggingWindow = true;
                g_ctx->dragOffsetX = g_ctx->mouseX - g_ctx->winX;
                g_ctx->dragOffsetY = g_ctx->mouseY - g_ctx->winY;
            } else if (resizeGrip.Contains(g_ctx->mouseX, g_ctx->mouseY)) {
                g_ctx->resizingWindow = true;
                g_ctx->dragOffsetX = g_ctx->winW - g_ctx->mouseX;
                g_ctx->dragOffsetY = g_ctx->winH - g_ctx->mouseY;
            }
        }

        if (g_ctx->draggingWindow && g_ctx->mouseDown[0]) {
            g_ctx->winX = g_ctx->mouseX - g_ctx->dragOffsetX;
            g_ctx->winY = g_ctx->mouseY - g_ctx->dragOffsetY;
        }
        if (g_ctx->resizingWindow && g_ctx->mouseDown[0]) {
            g_ctx->winW = std::max(minW, g_ctx->mouseX + g_ctx->dragOffsetX);
            g_ctx->winH = std::max(minH, g_ctx->mouseY + g_ctx->dragOffsetY);
        }

        g_ctx->winW = std::clamp(g_ctx->winW, minW, std::max(minW, g_ctx->displayW));
        g_ctx->winH = std::clamp(g_ctx->winH, minH, std::max(minH, g_ctx->displayH));
        g_ctx->winX = std::clamp(g_ctx->winX, 0.0f, std::max(0.0f, g_ctx->displayW - g_ctx->winW));
        g_ctx->winY = std::clamp(g_ctx->winY, 0.0f, std::max(0.0f, g_ctx->displayH - g_ctx->winH));

        winRect = {g_ctx->winX, g_ctx->winY, g_ctx->winX + g_ctx->winW, g_ctx->winY + g_ctx->winH};
        titleBar = {winRect.x0, winRect.y0, winRect.x1, winRect.y0 + titleH};
        closeBtn = {winRect.x1 - titleH + 3.0f, winRect.y0 + 3.0f, winRect.x1 - 4.0f, winRect.y0 + titleH - 3.0f};

        uint8_t bgA = static_cast<uint8_t>(std::clamp(g_ctx->windowAlpha * 255.0f, 90.0f, 255.0f));
        g_ctx->mainLayer.AddRectFilled(winRect, kColWindowBg.WithAlpha(bgA));
        g_ctx->mainLayer.AddRectFilled(titleBar, kColTitleBg);
        g_ctx->mainLayer.AddRectBorder(winRect, kColWindowBorder, 1.0f);

        std::string dispTitle = VisibleLabel(title);
        DrawTextClipped(g_ctx->mainLayer,
                        {titleBar.x0 + padX, titleBar.y0, closeBtn.x0 - 6.0f, titleBar.y1},
                        titleBar.x0 + padX, titleBar.y0 + (titleH - LineH()) * 0.5f,
                        kColText, dispTitle.data(), dispTitle.size(), Scale());

        // Close button X
        if (closeHov) {
            g_ctx->mainLayer.AddRectFilled(closeBtn, Color(190, 64, 64, 230));
        }
        float cp = 6.0f * Scale();
        g_ctx->mainLayer.AddLine(closeBtn.x0 + cp, closeBtn.y0 + cp, closeBtn.x1 - cp, closeBtn.y1 - cp, kColText, 1.8f);
        g_ctx->mainLayer.AddLine(closeBtn.x0 + cp, closeBtn.y1 - cp, closeBtn.x1 - cp, closeBtn.y0 + cp, kColText, 1.8f);

        // Resize grip corner triangle
        g_ctx->mainLayer.AddTriangleFilled(
            winRect.x1 - gripSz, winRect.y1,
            winRect.x1, winRect.y1 - gripSz,
            winRect.x1, winRect.y1,
            Color(82, 114, 158, 190));

        winRect.y0 += titleH;
    }

    ContainerFrame root{};
    root.id = HashStr(0x811C9DC5u, title ? title : "Window");
    root.outerRect = winRect;
    root.innerRect = {
        winRect.x0 + padX,
        winRect.y0 + padY,
        winRect.x1 - padX,
        winRect.y1 - padY
    };
    root.curX = root.innerRect.x0;
    root.curY = root.innerRect.y0;
    root.startY = root.innerRect.y0;
    root.isChild = false;

    g_ctx->containers.push_back(root);
    g_ctx->mainLayer.PushClipRect(winRect);
    g_ctx->insideWindow = true;
    return true;
}

void EndWindow() {
    if (!g_ctx || !g_ctx->insideWindow) return;
    g_ctx->mainLayer.PopClipRect();
    if (!g_ctx->containers.empty()) g_ctx->containers.pop_back();
    g_ctx->insideWindow = false;
}

// ============================================================================
// ID Stack / Disable / Width
// ============================================================================
void PushId(int id) {
    if (!g_ctx) return;
    uint32_t seed = g_ctx->idStack.empty() ? 0x811C9DC5u : g_ctx->idStack.back();
    g_ctx->idStack.push_back(HashBytes(seed, &id, sizeof(id)));
}

void PushId(const char* strId) {
    if (!g_ctx) return;
    g_ctx->idStack.push_back(MakeId(strId));
}

void PopId() {
    if (!g_ctx || g_ctx->idStack.empty()) return;
    g_ctx->idStack.pop_back();
}

void BeginDisabled(bool disabled) {
    if (!g_ctx) return;
    if (disabled) ++g_ctx->disabledDepth;
}

void EndDisabled() {
    if (!g_ctx) return;
    if (g_ctx->disabledDepth > 0) --g_ctx->disabledDepth;
}

void SetNextItemWidth(float widthUnscaled) {
    if (!g_ctx) return;
    g_ctx->nextItemWidth = widthUnscaled * Scale();
}

// ============================================================================
// Layout Helpers
// ============================================================================
void SameLine(float spacingUnscaled) {
    if (!g_ctx || g_ctx->containers.empty()) return;
    ContainerFrame& c = CurContainer();
    float sp = (spacingUnscaled < 0.0f) ? ItemSpX() : (spacingUnscaled * Scale());
    c.nextSameLine = true;
    c.sameLineX = c.lastItemRect.x1 + sp;
    c.sameLineY = c.lastItemRect.y0;
}

void Spacing() {
    if (!g_ctx || g_ctx->containers.empty()) return;
    ContainerFrame& c = CurContainer();
    c.nextSameLine = false;
    c.curY += ItemSpY() * 1.2f;
    if (c.curY > c.maxContentY) c.maxContentY = c.curY;
}

void Separator() {
    if (!g_ctx || g_ctx->containers.empty()) return;
    ContainerFrame& c = CurContainer();
    c.nextSameLine = false;
    float y = c.curY + 2.0f * Scale();
    g_ctx->mainLayer.AddRectFilled({c.innerRect.x0, y, c.innerRect.x1, y + 1.0f}, kColSeparator);
    CommitItemRect({c.innerRect.x0, c.curY, c.innerRect.x1, y + 4.0f * Scale()}, false);
}

void SeparatorText(const char* label) {
    if (!g_ctx || g_ctx->containers.empty()) return;
    ContainerFrame& c = CurContainer();
    c.nextSameLine = false;
    std::string disp = VisibleLabel(label);
    float y = c.curY + 2.0f * Scale();
    float textW = MeasureTextWidthStr(disp, Scale());
    float textX = c.innerRect.x0 + 18.0f * Scale();
    float lineY = y + LineH() * 0.5f;

    g_ctx->mainLayer.AddRectFilled({c.innerRect.x0, lineY, textX - 6.0f * Scale(), lineY + 1.5f}, kColHeaderLine);
    DrawTextRange(g_ctx->mainLayer, textX, y, kColAccentBright, disp.data(), disp.size(), Scale());
    float afterX = textX + textW + 8.0f * Scale();
    if (afterX < c.innerRect.x1) {
        g_ctx->mainLayer.AddRectFilled({afterX, lineY, c.innerRect.x1, lineY + 1.5f}, kColHeaderLine);
    }
    CommitItemRect({c.innerRect.x0, y, c.innerRect.x1, y + LineH() + 2.0f * Scale()}, false);
}

void BeginGroup() {
    if (!g_ctx || g_ctx->containers.empty()) return;
    ContainerFrame& c = CurContainer();
    float gx = 0.0f, gy = 0.0f;
    GetNextItemPos(gx, gy);
    c.nextSameLine = false;
    c.curY = gy;
    c.groups.push_back({gx, gy, gx, gy});
}

void EndGroup() {
    if (!g_ctx || g_ctx->containers.empty()) return;
    ContainerFrame& c = CurContainer();
    if (c.groups.empty()) return;
    GroupState g = c.groups.back();
    c.groups.pop_back();
    CommitItemRect({g.startX, g.startY, g.maxX, g.maxY}, true);
}

// ============================================================================
// Tabs & Scrollable Children
// ============================================================================
bool BeginTabBar(const char* id) {
    if (!g_ctx || g_ctx->containers.empty()) return false;
    ContainerFrame& c = CurContainer();
    c.nextSameLine = false;

    TabBarState tb{};
    tb.id = MakeId(id);
    tb.barY = c.curY;
    tb.curTabX = c.innerRect.x0;
    tb.tabH = LineH() + 10.0f * Scale();
    auto it = g_ctx->selectedTabs.find(tb.id);
    tb.selectedTabId = (it != g_ctx->selectedTabs.end()) ? it->second : 0;
    g_ctx->tabBarStack.push_back(tb);

    // Reserve tab bar area + bottom border line
    g_ctx->mainLayer.AddRectFilled({c.innerRect.x0, tb.barY + tb.tabH - 1.5f, c.innerRect.x1, tb.barY + tb.tabH}, kColAccent);
    c.curY = tb.barY + tb.tabH + ItemSpY();
    return true;
}

bool BeginTabItem(const char* label) {
    if (!g_ctx || g_ctx->tabBarStack.empty() || g_ctx->containers.empty()) return false;
    TabBarState& tb = g_ctx->tabBarStack.back();
    uint32_t tabId = HashStr(tb.id, label ? label : "");
    if (!tb.firstTabSeenThisFrame) {
        tb.firstTabSeenThisFrame = true;
        if (tb.selectedTabId == 0) {
            tb.selectedTabId = tabId;
            g_ctx->selectedTabs[tb.id] = tabId;
        }
    }

    std::string disp = VisibleLabel(label);
    float padX = 12.0f * Scale();
    float w = MeasureTextWidthStr(disp, Scale()) + padX * 2.0f;
    Rect r{tb.curTabX, tb.barY, tb.curTabX + w, tb.barY + tb.tabH - 1.5f};
    tb.curTabX = r.x1 + 3.0f * Scale();

    bool hovered = IsRectHovered(r);
    if (hovered && g_ctx->mouseClicked[0]) {
        tb.selectedTabId = tabId;
        g_ctx->selectedTabs[tb.id] = tabId;
        g_ctx->focusedInputId = 0;
    }

    bool selected = (tb.selectedTabId == tabId);
    Color bg = selected ? kColTabSelected : (hovered ? kColTabHovered : kColTab);
    g_ctx->mainLayer.AddRectFilled(r, bg);
    if (selected) {
        g_ctx->mainLayer.AddRectFilled({r.x0, r.y0, r.x1, r.y0 + 2.0f}, kColAccentBright);
    }
    float ty = r.y0 + (r.Height() - LineH()) * 0.5f;
    DrawTextRange(g_ctx->mainLayer, r.x0 + padX, ty, kColText, disp.data(), disp.size(), Scale());

    tb.activeTabOpen = selected;
    return selected;
}

void EndTabItem() {
    if (!g_ctx || g_ctx->tabBarStack.empty()) return;
    g_ctx->tabBarStack.back().activeTabOpen = false;
}

void EndTabBar() {
    if (!g_ctx || g_ctx->tabBarStack.empty()) return;
    g_ctx->tabBarStack.pop_back();
}

bool BeginChild(const char* id, float width, float height, bool border) {
    if (!g_ctx || g_ctx->containers.empty()) return false;
    ContainerFrame& parent = CurContainer();
    uint32_t cid = MakeId(id);

    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float w = (width <= 0.0f) ? std::max(40.0f, parent.innerRect.x1 - x) : (width * Scale());
    float h = (height <= 0.0f) ? std::max(40.0f, parent.innerRect.y1 - y) : (height * Scale());
    Rect outer{x, y, x + w, y + h};

    if (border) {
        g_ctx->mainLayer.AddRectFilled(outer, kColChildBg);
        g_ctx->mainLayer.AddRectBorder(outer, kColChildBorder, 1.0f);
    }

    float pad = border ? (8.0f * Scale()) : (2.0f * Scale());
    float sbW = 11.0f * Scale();
    float curScroll = g_ctx->childScrollY[cid];
    float maxScroll = g_ctx->childMaxScroll[cid];

    // Mouse wheel scroll when cursor is over child region (if no combo popup is open on top)
    if (!g_ctx->popupHoverBlocked &&
        g_ctx->mainLayer.CurrentClip().Contains(g_ctx->mouseX, g_ctx->mouseY) &&
        outer.Contains(g_ctx->mouseX, g_ctx->mouseY) &&
        std::fabs(g_ctx->mouseWheel) > 0.001f) {
        curScroll -= g_ctx->mouseWheel * LineH() * 2.5f;
        g_ctx->mouseWheel = 0.0f;
    }
    curScroll = std::clamp(curScroll, 0.0f, std::max(0.0f, maxScroll));
    g_ctx->childScrollY[cid] = curScroll;

    ContainerFrame child{};
    child.id = cid;
    child.outerRect = outer;
    child.innerRect = {
        outer.x0 + pad,
        outer.y0 + pad,
        std::max(outer.x0 + pad + 10.0f, outer.x1 - pad - sbW),
        std::max(outer.y0 + pad + 10.0f, outer.y1 - pad)
    };
    child.startY = child.innerRect.y0 - curScroll;
    child.curX = child.innerRect.x0;
    child.curY = child.startY;
    child.maxContentX = child.innerRect.x0;
    child.maxContentY = child.startY;
    child.scrollY = curScroll;
    child.isChild = true;

    g_ctx->containers.push_back(child);
    g_ctx->mainLayer.PushClipRect({outer.x0 + 1.0f, outer.y0 + 1.0f, outer.x1 - 1.0f, outer.y1 - 1.0f});
    return true;
}

void ScrollToBottomIfPinned(bool autoScroll) {
    if (!g_ctx || g_ctx->containers.size() < 2) return;
    ContainerFrame& child = CurContainer();
    if (!child.isChild) return;
    if (!autoScroll) {
        g_ctx->childPinnedBottom[child.id] = false;
        return;
    }
    float totalH = std::max(0.0f, child.maxContentY - child.startY);
    float viewH = child.innerRect.Height();
    float prevMax = g_ctx->childMaxScroll[child.id];
    bool wasNearBottom = (child.scrollY >= prevMax - 24.0f * Scale());
    if (wasNearBottom && totalH > viewH) {
        g_ctx->childPinnedBottom[child.id] = true;
    } else {
        g_ctx->childPinnedBottom[child.id] = false;
    }
}

void EndChild() {
    if (!g_ctx || g_ctx->containers.size() < 2) return;
    ContainerFrame child = CurContainer();
    g_ctx->containers.pop_back();
    g_ctx->mainLayer.PopClipRect();

    float totalH = std::max(0.0f, child.maxContentY - child.startY);
    float viewH = child.innerRect.Height();
    float maxScroll = std::max(0.0f, totalH - viewH);
    g_ctx->childMaxScroll[child.id] = maxScroll;

    float scrollY = std::clamp(g_ctx->childScrollY[child.id], 0.0f, maxScroll);
    if (g_ctx->childPinnedBottom[child.id]) {
        scrollY = maxScroll;
        g_ctx->childPinnedBottom[child.id] = false;
    }

    // Draw & handle interactive scrollbar if content overflows
    if (maxScroll > 1.0f) {
        float sbW = 9.0f * Scale();
        Rect track{child.outerRect.x1 - sbW - 3.0f, child.outerRect.y0 + 3.0f,
                   child.outerRect.x1 - 3.0f, child.outerRect.y1 - 3.0f};
        g_ctx->mainLayer.AddRectFilled(track, kColScrollTrack);

        float frac = std::clamp(viewH / std::max(1.0f, totalH), 0.08f, 1.0f);
        float thumbH = std::max(20.0f * Scale(), track.Height() * frac);
        float travel = std::max(1.0f, track.Height() - thumbH);
        float thumbY = track.y0 + (scrollY / maxScroll) * travel;
        Rect thumb{track.x0 + 1.0f, thumbY, track.x1 - 1.0f, thumbY + thumbH};

        bool thumbHov = !g_ctx->popupHoverBlocked && thumb.Contains(g_ctx->mouseX, g_ctx->mouseY);
        if (g_ctx->mouseClicked[0] && !g_ctx->popupHoverBlocked) {
            if (thumbHov) {
                g_ctx->activeScrollbarId = child.id;
                g_ctx->scrollbarDragOffset = g_ctx->mouseY - thumbY;
            } else if (track.Contains(g_ctx->mouseX, g_ctx->mouseY)) {
                float targetY = std::clamp(g_ctx->mouseY - thumbH * 0.5f, track.y0, track.y0 + travel);
                scrollY = ((targetY - track.y0) / travel) * maxScroll;
                g_ctx->activeScrollbarId = child.id;
                g_ctx->scrollbarDragOffset = thumbH * 0.5f;
            }
        }
        if (g_ctx->activeScrollbarId == child.id && g_ctx->mouseDown[0]) {
            float targetY = std::clamp(g_ctx->mouseY - g_ctx->scrollbarDragOffset, track.y0, track.y0 + travel);
            scrollY = ((targetY - track.y0) / travel) * maxScroll;
            thumbY = track.y0 + (scrollY / maxScroll) * travel;
            thumb.y0 = thumbY;
            thumb.y1 = thumbY + thumbH;
        }
        bool active = (g_ctx->activeScrollbarId == child.id);
        g_ctx->mainLayer.AddRectFilled(thumb, (thumbHov || active) ? kColScrollThumbHover : kColScrollThumb);
    }

    g_ctx->childScrollY[child.id] = std::clamp(scrollY, 0.0f, maxScroll);
    CommitItemRect(child.outerRect, false);
}

// ============================================================================
// Text Widgets
// ============================================================================
void TextColored(Color col, const char* text) {
    if (!g_ctx || g_ctx->containers.empty() || !text) return;
    ContainerFrame& c = CurContainer();
    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    size_t len = std::strlen(text);
    float w = MeasureTextWidth(text, len, Scale());
    float h = LineH();

    if (y + h >= c.outerRect.y0 - 2.0f && y <= c.outerRect.y1 + 2.0f) {
        DrawTextRange(g_ctx->mainLayer, x, y, col, text, len, Scale());
    }
    CommitItemRect({x, y, x + w, y + h}, true);
}

void TextUnformatted(const char* text) {
    TextColored((g_ctx && g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText, text);
}

void TextDisabled(const char* text) {
    TextColored(kColTextDisabled, text);
}

void Text(const char* fmt, ...) {
    if (!fmt) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    TextUnformatted(buf);
}

void TextWrappedColored(Color col, const char* text) {
    if (!g_ctx || g_ctx->containers.empty() || !text) return;
    ContainerFrame& c = CurContainer();
    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float availW = std::max(60.0f * Scale(), c.innerRect.x1 - x);
    std::string src(text);

    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= src.size()) {
        size_t nl = src.find('\n', pos);
        std::string para = (nl == std::string::npos) ? src.substr(pos) : src.substr(pos, nl - pos);
        if (para.empty()) {
            lines.push_back("");
        } else {
            std::string cur;
            size_t wp = 0;
            while (wp < para.size()) {
                size_t sp = para.find(' ', wp);
                std::string word = (sp == std::string::npos) ? para.substr(wp) : para.substr(wp, sp - wp);
                std::string cand = cur.empty() ? word : (cur + " " + word);
                if (!cur.empty() && MeasureTextWidthStr(cand, Scale()) > availW) {
                    lines.push_back(cur);
                    cur = word;
                } else {
                    cur = cand;
                }
                wp = (sp == std::string::npos) ? para.size() : (sp + 1);
            }
            if (!cur.empty()) lines.push_back(cur);
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }

    float maxLineW = 0.0f;
    float curY = y;
    for (const auto& ln : lines) {
        maxLineW = std::max(maxLineW, MeasureTextWidthStr(ln, Scale()));
        if (curY + LineH() >= c.outerRect.y0 - 2.0f && curY <= c.outerRect.y1 + 2.0f) {
            DrawTextRange(g_ctx->mainLayer, x, curY, col, ln.data(), ln.size(), Scale());
        }
        curY += LineH() + 2.0f * Scale();
    }
    float totalH = lines.empty() ? LineH() : (curY - y - 2.0f * Scale());
    CommitItemRect({x, y, x + maxLineW, y + totalH}, true);
}

void TextWrapped(const char* text) {
    Color col = (g_ctx && g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText;
    TextWrappedColored(col, text);
}

void ProgressBar(float fraction, const char* overlayText, Color fillCol, float heightUnscaled) {
    if (!g_ctx || g_ctx->containers.empty()) return;
    ContainerFrame& c = CurContainer();
    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float w = ConsumeItemWidth(std::max(50.0f * Scale(), c.innerRect.x1 - x));
    float h = (heightUnscaled > 0.0f) ? (heightUnscaled * Scale()) : (LineH() + 4.0f * Scale());
    Rect box{x, y, x + w, y + h};

    float frac = std::clamp(fraction, 0.0f, 1.0f);
    g_ctx->mainLayer.AddRectFilled(box, Color(18, 22, 32, 220));
    float innerW = std::max(0.0f, w - 2.0f) * frac;
    if (innerW >= 1.0f) {
        g_ctx->mainLayer.AddRectFilled({box.x0 + 1.0f, box.y0 + 1.0f, box.x0 + 1.0f + innerW, box.y1 - 1.0f}, fillCol);
    }
    g_ctx->mainLayer.AddRectBorder(box, kColFrameBorder, 1.0f);

    if (overlayText && overlayText[0] != '\0') {
        size_t len = std::strlen(overlayText);
        float tw = MeasureTextWidth(overlayText, len, Scale());
        float tx = std::max(box.x0 + 4.0f * Scale(), box.x0 + (w - tw) * 0.5f);
        float ty = box.y0 + (h - LineH()) * 0.5f;
        Rect clip{box.x0 + 2.0f, box.y0 + 1.0f, box.x1 - 2.0f, box.y1 - 1.0f};
        DrawTextClipped(g_ctx->mainLayer, clip, tx + 1.0f, ty + 1.0f, Color(0, 0, 0, 210), overlayText, len, Scale());
        DrawTextClipped(g_ctx->mainLayer, clip, tx, ty, kColText, overlayText, len, Scale());
    }

    CommitItemRect(box, true);
}

void BulletText(const char* text) {
    if (!g_ctx || g_ctx->containers.empty() || !text) return;
    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float r = 2.8f * Scale();
    float textOff = 14.0f * Scale();
    Color col = (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText;
    g_ctx->mainLayer.AddCircleFilled(x + 5.0f * Scale(), y + LineH() * 0.52f, r, col);
    size_t len = std::strlen(text);
    float tw = MeasureTextWidth(text, len, Scale());
    DrawTextRange(g_ctx->mainLayer, x + textOff, y, col, text, len, Scale());
    CommitItemRect({x, y, x + textOff + tw, y + LineH()}, true);
}

// ============================================================================
// Interactive Widgets
// ============================================================================
bool Button(const char* label) {
    if (!g_ctx || g_ctx->containers.empty()) return false;
    uint32_t id = MakeId(label);
    std::string disp = VisibleLabel(label);

    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float h = FrameH();
    float w = std::max(40.0f * Scale(), MeasureTextWidthStr(disp, Scale()) + FramePadX() * 2.5f);
    if (g_ctx->nextItemWidth > 0.0f) w = ConsumeItemWidth(w);

    Rect r{x, y, x + w, y + h};
    bool hovered = IsRectHovered(r);
    if (hovered && g_ctx->mouseClicked[0]) {
        g_ctx->activeWidgetId = id;
    }
    bool clicked = (g_ctx->activeWidgetId == id && g_ctx->mouseReleased[0] && hovered);

    Color bg = (g_ctx->disabledDepth > 0)
        ? Color(35, 42, 56, 180)
        : ((g_ctx->activeWidgetId == id && g_ctx->mouseDown[0]) ? kColButtonActive
           : (hovered ? kColButtonHovered : kColButton));
    g_ctx->mainLayer.AddRectFilled(r, bg);
    g_ctx->mainLayer.AddRectBorder(r, hovered ? kColAccent : kColFrameBorder, 1.0f);

    float tw = MeasureTextWidthStr(disp, Scale());
    float tx = r.x0 + (w - tw) * 0.5f;
    float ty = r.y0 + (h - LineH()) * 0.5f;
    DrawTextClipped(g_ctx->mainLayer, r, tx, ty,
                    (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText,
                    disp.data(), disp.size(), Scale());

    CommitItemRect(r, true);
    return clicked;
}

bool Checkbox(const char* label, bool* v) {
    if (!g_ctx || g_ctx->containers.empty() || !v) return false;
    (void)MakeId(label);
    std::string disp = VisibleLabel(label);

    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float boxSz = LineH() + 2.0f * Scale();
    float h = FrameH();
    float boxY = y + (h - boxSz) * 0.5f;
    float labelW = MeasureTextWidthStr(disp, Scale());
    float totalW = boxSz + (disp.empty() ? 0.0f : (8.0f * Scale() + labelW));

    Rect hitRect{x, y, x + totalW, y + h};
    Rect boxRect{x, boxY, x + boxSz, boxY + boxSz};
    bool hovered = IsRectHovered(hitRect);
    bool changed = false;
    if (hovered && g_ctx->mouseClicked[0]) {
        *v = !(*v);
        changed = true;
    }

    Color boxBg = hovered ? kColFrameHovered : kColFrameBg;
    g_ctx->mainLayer.AddRectFilled(boxRect, boxBg);
    g_ctx->mainLayer.AddRectBorder(boxRect, (*v) ? kColAccent : kColFrameBorder, 1.0f);
    if (*v) {
        g_ctx->mainLayer.AddCheckmark(boxRect, (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColAccentBright);
    }

    if (!disp.empty()) {
        float ty = y + (h - LineH()) * 0.5f;
        DrawTextRange(g_ctx->mainLayer, boxRect.x1 + 8.0f * Scale(), ty,
                      (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText,
                      disp.data(), disp.size(), Scale());
    }

    CommitItemRect(hitRect, true);
    return changed;
}

bool SliderInt(const char* label, int* v, int minV, int maxV, const char* fmt) {
    if (!g_ctx || g_ctx->containers.empty() || !v) return false;
    uint32_t id = MakeId(label);
    std::string disp = VisibleLabel(label);

    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float sliderW = ConsumeItemWidth(220.0f * Scale());
    float h = FrameH();
    Rect box{x, y, x + sliderW, y + h};

    bool hovered = IsRectHovered(box);
    if (hovered && g_ctx->mouseClicked[0]) {
        g_ctx->activeWidgetId = id;
    }

    bool changed = false;
    if (g_ctx->activeWidgetId == id && g_ctx->mouseDown[0] && maxV > minV) {
        float pad = 5.0f * Scale();
        float usable = std::max(1.0f, sliderW - pad * 2.0f);
        float t = std::clamp((g_ctx->mouseX - (box.x0 + pad)) / usable, 0.0f, 1.0f);
        int nv = minV + static_cast<int>(std::round(t * static_cast<float>(maxV - minV)));
        nv = std::clamp(nv, minV, maxV);
        if (nv != *v) {
            *v = nv;
            changed = true;
        }
    }

    g_ctx->mainLayer.AddRectFilled(box, hovered ? kColFrameHovered : kColFrameBg);
    g_ctx->mainLayer.AddRectBorder(box, (g_ctx->activeWidgetId == id) ? kColAccent : kColFrameBorder, 1.0f);

    float frac = (maxV > minV) ? std::clamp(static_cast<float>(*v - minV) / static_cast<float>(maxV - minV), 0.0f, 1.0f) : 0.0f;
    float grabW = 10.0f * Scale();
    float pad = 3.0f * Scale();
    float grabX = box.x0 + pad + frac * std::max(0.0f, sliderW - pad * 2.0f - grabW);
    g_ctx->mainLayer.AddRectFilled({box.x0 + 1.0f, box.y0 + 1.0f, grabX + grabW * 0.5f, box.y1 - 1.0f},
                                   kColAccent.WithAlpha(60));
    g_ctx->mainLayer.AddRectFilled({grabX, box.y0 + 2.0f, grabX + grabW, box.y1 - 2.0f},
                                   (g_ctx->activeWidgetId == id) ? kColAccentBright : kColAccent);

    char valBuf[64];
    _snprintf_s(valBuf, sizeof(valBuf), _TRUNCATE, (fmt && fmt[0]) ? fmt : "%d", *v);
    float vw = MeasureTextWidth(valBuf, std::strlen(valBuf), Scale());
    DrawTextClipped(g_ctx->mainLayer, box, box.x0 + (sliderW - vw) * 0.5f, box.y0 + (h - LineH()) * 0.5f,
                    (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText,
                    valBuf, std::strlen(valBuf), Scale());

    float totalW = sliderW;
    if (!disp.empty()) {
        float lx = box.x1 + 8.0f * Scale();
        float ly = y + (h - LineH()) * 0.5f;
        DrawTextRange(g_ctx->mainLayer, lx, ly,
                      (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText,
                      disp.data(), disp.size(), Scale());
        totalW += 8.0f * Scale() + MeasureTextWidthStr(disp, Scale());
    }

    CommitItemRect({x, y, x + totalW, y + h}, true);
    return changed;
}

bool SliderFloat(const char* label, float* v, float minV, float maxV, const char* fmt) {
    if (!g_ctx || g_ctx->containers.empty() || !v) return false;
    uint32_t id = MakeId(label);
    std::string disp = VisibleLabel(label);

    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float sliderW = ConsumeItemWidth(220.0f * Scale());
    float h = FrameH();
    Rect box{x, y, x + sliderW, y + h};

    bool hovered = IsRectHovered(box);
    if (hovered && g_ctx->mouseClicked[0]) {
        g_ctx->activeWidgetId = id;
    }

    bool changed = false;
    if (g_ctx->activeWidgetId == id && g_ctx->mouseDown[0] && maxV > minV) {
        float pad = 5.0f * Scale();
        float usable = std::max(1.0f, sliderW - pad * 2.0f);
        float t = std::clamp((g_ctx->mouseX - (box.x0 + pad)) / usable, 0.0f, 1.0f);
        float nv = std::clamp(minV + t * (maxV - minV), minV, maxV);
        if (std::fabs(nv - *v) > 1e-6f) {
            *v = nv;
            changed = true;
        }
    }

    g_ctx->mainLayer.AddRectFilled(box, hovered ? kColFrameHovered : kColFrameBg);
    g_ctx->mainLayer.AddRectBorder(box, (g_ctx->activeWidgetId == id) ? kColAccent : kColFrameBorder, 1.0f);

    float frac = (maxV > minV) ? std::clamp((*v - minV) / (maxV - minV), 0.0f, 1.0f) : 0.0f;
    float grabW = 10.0f * Scale();
    float pad = 3.0f * Scale();
    float grabX = box.x0 + pad + frac * std::max(0.0f, sliderW - pad * 2.0f - grabW);
    g_ctx->mainLayer.AddRectFilled({box.x0 + 1.0f, box.y0 + 1.0f, grabX + grabW * 0.5f, box.y1 - 1.0f},
                                   kColAccent.WithAlpha(60));
    g_ctx->mainLayer.AddRectFilled({grabX, box.y0 + 2.0f, grabX + grabW, box.y1 - 2.0f},
                                   (g_ctx->activeWidgetId == id) ? kColAccentBright : kColAccent);

    char valBuf[64];
    _snprintf_s(valBuf, sizeof(valBuf), _TRUNCATE, (fmt && fmt[0]) ? fmt : "%.2f", *v);
    float vw = MeasureTextWidth(valBuf, std::strlen(valBuf), Scale());
    DrawTextClipped(g_ctx->mainLayer, box, box.x0 + (sliderW - vw) * 0.5f, box.y0 + (h - LineH()) * 0.5f,
                    (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText,
                    valBuf, std::strlen(valBuf), Scale());

    float totalW = sliderW;
    if (!disp.empty()) {
        float lx = box.x1 + 8.0f * Scale();
        float ly = y + (h - LineH()) * 0.5f;
        DrawTextRange(g_ctx->mainLayer, lx, ly,
                      (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText,
                      disp.data(), disp.size(), Scale());
        totalW += 8.0f * Scale() + MeasureTextWidthStr(disp, Scale());
    }

    CommitItemRect({x, y, x + totalW, y + h}, true);
    return changed;
}

bool InputInt(const char* label, int* v, int step) {
    if (!g_ctx || g_ctx->containers.empty() || !v) return false;
    uint32_t id = MakeId(label);
    std::string disp = VisibleLabel(label);

    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float totalCtrlW = ConsumeItemWidth(180.0f * Scale());
    float h = FrameH();
    float btnW = (step > 0) ? h : 0.0f;
    float gap = (step > 0) ? (2.0f * Scale()) : 0.0f;
    float boxW = std::max(40.0f * Scale(), totalCtrlW - (step > 0 ? (btnW * 2.0f + gap * 2.0f) : 0.0f));

    Rect box{x, y, x + boxW, y + h};
    char fmtBuf[64];
    _snprintf_s(fmtBuf, sizeof(fmtBuf), _TRUNCATE, "%d", *v);

    std::string editOut = fmtBuf;
    int status = RunTextBoxLogic(id, box, fmtBuf, editOut, true, false, nullptr);
    bool changed = false;
    if (status & (2 | 4)) {
        if (!editOut.empty()) {
            char* endp = nullptr;
            long parsed = std::strtol(editOut.c_str(), &endp, 0);
            if (endp != editOut.c_str()) {
                int nv = static_cast<int>(parsed);
                if (nv != *v) {
                    *v = nv;
                    changed = true;
                }
            }
        }
    }

    float curRight = box.x1;
    if (step > 0) {
        int effStep = g_ctx->keyDown[VK_SHIFT] ? (step * 10) : step;
        Rect minusBtn{curRight + gap, y, curRight + gap + btnW, y + h};
        Rect plusBtn{minusBtn.x1 + gap, y, minusBtn.x1 + gap + btnW, y + h};

        bool mHov = IsRectHovered(minusBtn);
        bool pHov = IsRectHovered(plusBtn);
        if (mHov && g_ctx->mouseClicked[0]) {
            *v -= effStep;
            g_ctx->focusedInputId = 0;
            changed = true;
        }
        if (pHov && g_ctx->mouseClicked[0]) {
            *v += effStep;
            g_ctx->focusedInputId = 0;
            changed = true;
        }

        g_ctx->mainLayer.AddRectFilled(minusBtn, mHov ? kColButtonHovered : kColButton);
        g_ctx->mainLayer.AddRectBorder(minusBtn, kColFrameBorder, 1.0f);
        float mw = MeasureTextWidth("-", 1, Scale());
        DrawTextRange(g_ctx->mainLayer, minusBtn.x0 + (btnW - mw) * 0.5f, minusBtn.y0 + (h - LineH()) * 0.5f,
                      (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText, "-", 1, Scale());

        g_ctx->mainLayer.AddRectFilled(plusBtn, pHov ? kColButtonHovered : kColButton);
        g_ctx->mainLayer.AddRectBorder(plusBtn, kColFrameBorder, 1.0f);
        float pw = MeasureTextWidth("+", 1, Scale());
        DrawTextRange(g_ctx->mainLayer, plusBtn.x0 + (btnW - pw) * 0.5f, plusBtn.y0 + (h - LineH()) * 0.5f,
                      (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText, "+", 1, Scale());
        curRight = plusBtn.x1;
    }

    if (!disp.empty()) {
        float lx = curRight + 8.0f * Scale();
        DrawTextRange(g_ctx->mainLayer, lx, y + (h - LineH()) * 0.5f,
                      (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText,
                      disp.data(), disp.size(), Scale());
        curRight = lx + MeasureTextWidthStr(disp, Scale());
    }

    CommitItemRect({x, y, curRight, y + h}, true);
    return changed;
}

bool InputFloat(const char* label, float* v, float step, const char* fmt) {
    if (!g_ctx || g_ctx->containers.empty() || !v) return false;
    uint32_t id = MakeId(label);
    std::string disp = VisibleLabel(label);

    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float totalCtrlW = ConsumeItemWidth(180.0f * Scale());
    float h = FrameH();
    float btnW = (step > 0.0f) ? h : 0.0f;
    float gap = (step > 0.0f) ? (2.0f * Scale()) : 0.0f;
    float boxW = std::max(40.0f * Scale(), totalCtrlW - (step > 0.0f ? (btnW * 2.0f + gap * 2.0f) : 0.0f));

    Rect box{x, y, x + boxW, y + h};
    char fmtBuf[64];
    _snprintf_s(fmtBuf, sizeof(fmtBuf), _TRUNCATE, (fmt && fmt[0]) ? fmt : "%.3f", *v);

    std::string editOut = fmtBuf;
    int status = RunTextBoxLogic(id, box, fmtBuf, editOut, true, true, nullptr);
    bool changed = false;
    if (status & (2 | 4)) {
        if (!editOut.empty()) {
            char* endp = nullptr;
            double parsed = std::strtod(editOut.c_str(), &endp);
            if (endp != editOut.c_str()) {
                float nv = static_cast<float>(parsed);
                if (std::fabs(nv - *v) > 1e-6f) {
                    *v = nv;
                    changed = true;
                }
            }
        }
    }

    float curRight = box.x1;
    if (step > 0.0f) {
        float effStep = g_ctx->keyDown[VK_SHIFT] ? (step * 10.0f) : step;
        Rect minusBtn{curRight + gap, y, curRight + gap + btnW, y + h};
        Rect plusBtn{minusBtn.x1 + gap, y, minusBtn.x1 + gap + btnW, y + h};

        bool mHov = IsRectHovered(minusBtn);
        bool pHov = IsRectHovered(plusBtn);
        if (mHov && g_ctx->mouseClicked[0]) {
            *v -= effStep;
            g_ctx->focusedInputId = 0;
            changed = true;
        }
        if (pHov && g_ctx->mouseClicked[0]) {
            *v += effStep;
            g_ctx->focusedInputId = 0;
            changed = true;
        }

        g_ctx->mainLayer.AddRectFilled(minusBtn, mHov ? kColButtonHovered : kColButton);
        g_ctx->mainLayer.AddRectBorder(minusBtn, kColFrameBorder, 1.0f);
        float mw = MeasureTextWidth("-", 1, Scale());
        DrawTextRange(g_ctx->mainLayer, minusBtn.x0 + (btnW - mw) * 0.5f, minusBtn.y0 + (h - LineH()) * 0.5f,
                      (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText, "-", 1, Scale());

        g_ctx->mainLayer.AddRectFilled(plusBtn, pHov ? kColButtonHovered : kColButton);
        g_ctx->mainLayer.AddRectBorder(plusBtn, kColFrameBorder, 1.0f);
        float pw = MeasureTextWidth("+", 1, Scale());
        DrawTextRange(g_ctx->mainLayer, plusBtn.x0 + (btnW - pw) * 0.5f, plusBtn.y0 + (h - LineH()) * 0.5f,
                      (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText, "+", 1, Scale());
        curRight = plusBtn.x1;
    }

    if (!disp.empty()) {
        float lx = curRight + 8.0f * Scale();
        DrawTextRange(g_ctx->mainLayer, lx, y + (h - LineH()) * 0.5f,
                      (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText,
                      disp.data(), disp.size(), Scale());
        curRight = lx + MeasureTextWidthStr(disp, Scale());
    }

    CommitItemRect({x, y, curRight, y + h}, true);
    return changed;
}

bool InputText(const char* label, char* buf, size_t bufSize, bool commitOnEnterOnly, const char* hint) {
    if (!g_ctx || g_ctx->containers.empty() || !buf || bufSize == 0) return false;
    uint32_t id = MakeId(label);
    std::string disp = VisibleLabel(label);

    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float boxW = ConsumeItemWidth(220.0f * Scale());
    float h = FrameH();
    Rect box{x, y, x + boxW, y + h};

    std::string ext(buf);
    std::string editOut = ext;
    int status = RunTextBoxLogic(id, box, ext, editOut, false, false, hint);

    bool commit = false;
    if (commitOnEnterOnly) {
        commit = (status & 2) != 0;
    } else {
        commit = (status & (1 | 2 | 4)) != 0;
    }
    if (commit) {
        _snprintf_s(buf, bufSize, _TRUNCATE, "%s", editOut.c_str());
    }

    float curRight = box.x1;
    if (!disp.empty()) {
        float lx = curRight + 8.0f * Scale();
        DrawTextRange(g_ctx->mainLayer, lx, y + (h - LineH()) * 0.5f,
                      (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText,
                      disp.data(), disp.size(), Scale());
        curRight = lx + MeasureTextWidthStr(disp, Scale());
    }

    CommitItemRect({x, y, curRight, y + h}, true);
    return commit;
}

bool Combo(const char* label, int* currentIdx, const std::vector<std::string>& items) {
    if (!g_ctx || g_ctx->containers.empty() || !currentIdx) return false;
    uint32_t id = MakeId(label);
    std::string disp = VisibleLabel(label);

    bool changed = false;
    if (g_ctx->comboCommitId == id) {
        int ni = g_ctx->comboCommitIdx;
        g_ctx->comboCommitId = 0;
        g_ctx->comboCommitIdx = -1;
        if (ni >= 0 && static_cast<size_t>(ni) < items.size() && ni != *currentIdx) {
            *currentIdx = ni;
            changed = true;
        }
    }

    float x = 0.0f, y = 0.0f;
    GetNextItemPos(x, y);
    float boxW = ConsumeItemWidth(220.0f * Scale());
    float h = FrameH();
    Rect box{x, y, x + boxW, y + h};

    bool hovered = IsRectHovered(box);
    bool isOpen = (g_ctx->openCombo.id == id);
    if (hovered && g_ctx->mouseClicked[0]) {
        if (isOpen) {
            g_ctx->openCombo.id = 0;
            isOpen = false;
        } else {
            g_ctx->openCombo.id = id;
            g_ctx->openCombo.anchorRect = box;
            g_ctx->openCombo.selectedIdx = *currentIdx;
            g_ctx->openCombo.items = items;
            g_ctx->openCombo.scrollY = 0.0f;
            g_ctx->openCombo.openedThisFrame = true;
            isOpen = true;
        }
    } else if (isOpen) {
        // Keep popup anchor synced with scroll/window motion
        g_ctx->openCombo.anchorRect = box;
        g_ctx->openCombo.selectedIdx = *currentIdx;
    }

    g_ctx->mainLayer.AddRectFilled(box, isOpen ? kColFrameActive : (hovered ? kColFrameHovered : kColFrameBg));
    g_ctx->mainLayer.AddRectBorder(box, isOpen ? kColAccent : kColFrameBorder, 1.0f);

    float arrowZone = h;
    if (!items.empty() && *currentIdx >= 0 && static_cast<size_t>(*currentIdx) < items.size()) {
        const std::string& preview = items[static_cast<size_t>(*currentIdx)];
        Rect textClip{box.x0 + 2.0f, box.y0 + 1.0f, box.x1 - arrowZone, box.y1 - 1.0f};
        DrawTextClipped(g_ctx->mainLayer, textClip, box.x0 + FramePadX(), box.y0 + (h - LineH()) * 0.5f,
                        (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText,
                        preview.data(), preview.size(), Scale());
    }

    // Downward triangle on right
    float cx = box.x1 - arrowZone * 0.5f;
    float cy = box.y0 + h * 0.52f;
    float tw = 4.5f * Scale();
    float th = 3.5f * Scale();
    g_ctx->mainLayer.AddTriangleFilled(cx - tw, cy - th * 0.6f, cx + tw, cy - th * 0.6f, cx, cy + th, kColText);

    float curRight = box.x1;
    if (!disp.empty()) {
        float lx = curRight + 8.0f * Scale();
        DrawTextRange(g_ctx->mainLayer, lx, y + (h - LineH()) * 0.5f,
                      (g_ctx->disabledDepth > 0) ? kColTextDisabled : kColText,
                      disp.data(), disp.size(), Scale());
        curRight = lx + MeasureTextWidthStr(disp, Scale());
    }

    CommitItemRect({x, y, curRight, y + h}, true);
    return changed;
}

bool IsItemHovered() {
    if (!g_ctx || g_ctx->containers.empty()) return false;
    return CurContainer().lastItemHovered;
}

void SetTooltip(const char* text) {
    if (!g_ctx || !text || text[0] == '\0') return;
    g_ctx->hasTooltip = true;
    g_ctx->tooltipText = text;
}

} // namespace tml::uikit
