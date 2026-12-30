// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "bbport_startup_screen.h"
#include "shim/bb_env.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <numbers>
#include <string>
#include <thread>

#include "common/thread.h"
#include "imgui.h"
#include "imgui_internal.h" // RegisterUserTexture
#include "render/shader_scanner.h"

// The art is a JPEG (214 KB; the PNG is 2.2 MB): stb_image's JPEG decoder alone, private to here.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_image.h"
#pragma GCC diagnostic pop

// The art and the two OFL typefaces, embedded as the menu's font is (bbport_overlay.cpp).
#ifdef _WIN32
#define BB_SCREEN_SECTION ".section .rdata,\"dr\"\n"
#define BB_SCREEN_HIDDEN(name) ""
#define BB_SCREEN_END ".text\n"
#else
#define BB_SCREEN_SECTION ".section .rodata\n"
#define BB_SCREEN_HIDDEN(name) ".hidden " name "\n"
#define BB_SCREEN_END ".previous\n"
#endif
#define BB_SCREEN_BLOB(name, path)                                                                \
    asm(BB_SCREEN_SECTION ".balign 16\n" BB_SCREEN_HIDDEN(#name) ".global " #name "\n" #name     \
                                                                  ":\n"                           \
                                                                  ".incbin \"" path "\"\n"        \
        BB_SCREEN_HIDDEN(#name "_end") ".global " #name "_end\n" #name "_end:\n" BB_SCREEN_END); \
    extern "C" const unsigned char name[];                                                        \
    extern "C" const unsigned char name##_end[];
BB_SCREEN_BLOB(bb_screen_art, BB_STARTUP_ART_PATH)
BB_SCREEN_BLOB(bb_screen_display_ttf, BB_STARTUP_DISPLAY_FONT_PATH)
BB_SCREEN_BLOB(bb_screen_serif_ttf, BB_STARTUP_SERIF_FONT_PATH)

namespace BbStartupScreen {

namespace {

using Clock = std::chrono::steady_clock;
using u64 = std::uint64_t;

// The design's numbers (gpu/assets/startup_screen/README.md): fractions of the art's viewport
// (`w` x `h`, 16:10 to 16:9 of the window), sRGB colours blended as they are (UNORM swapchain).
constexpr double AspectMin = 1.6, AspectMax = 16.0 / 9.0, EdgeFade = 0.06;
constexpr const char* Title = "Preparing the Hunt";
constexpr const char* Hint =
    "The first run after an install or driver update takes longer. Please keep the game open.";
/// Shown only when the precompile is still running after this: a warm start (0.7 s on the Atlas)
/// never sees it.
constexpr auto ShowAfter = std::chrono::milliseconds(1500);
constexpr auto FrameInterval = std::chrono::milliseconds(33);
/// The time left is a guess until this long and this many entries into the work. The first
/// entries go faster than the rest (Arc B390, a new Mesa: 9 a second over the first 20 s, 3.6 on
/// average): an estimate at 20 s said 10 minutes for 25.
constexpr double EstimateAfterSeconds = 60.0;
constexpr u64 EstimateAfterDone = 20;

constexpr ImU32 Rgb(std::uint32_t hex, int alpha = 255) {
    return IM_COL32((hex >> 16) & 0xff, (hex >> 8) & 0xff, hex & 0xff, alpha);
}
constexpr ImU32 Matte = Rgb(0x040607);

int Px(double value) {
    return int(std::floor(value + 0.5));
}

std::atomic<bool> visible{false};
std::atomic<bool> finished{false};
/// BB_STARTUP_SCREEN_TEST: made-up progress over this many ms (0: the real one).
std::atomic<long long> simulate_ms{0};
std::atomic<long long> shown_ns{0}; ///< steady clock when the screen came up

// Present thread (under the overlay's lock) from here on.
/// A typeface and its ImGui size per em: ImGui sizes a font by its line height (hhea ascent -
/// descent), the design by the em (FreeType's pixel size).
struct Face {
    ImFont* font = nullptr;
    float per_em = 1.0f;
};
Face display, serif;
ImTextureData* art = nullptr;
ImTextureData* glow = nullptr;
ImTextureData* fog = nullptr;
bool art_failed = false;

struct Estimate {
    Clock::time_point first{};
    u64 first_done = 0;
    Clock::time_point updated{};
    double remaining = -1.0;
};
Estimate estimate;

long long NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

double SecondsShown() {
    return double(NowNs() - shown_ns.load(std::memory_order_relaxed)) / 1e9;
}

struct Progress {
    u64 done = 0;
    u64 total = 0;
    double remaining = -1.0; ///< seconds; negative: not known yet
    bool complete = false;
};

Progress Current() {
    Progress p;
    if (const long long length = simulate_ms.load(std::memory_order_relaxed); length > 0) {
        // As the design's preview (9,847 entries over 23 minutes), played back in `length`.
        const double f = std::clamp(SecondsShown() * 1000.0 / double(length), 0.0, 1.0);
        p.total = 9847;
        p.done = u64(Px(double(p.total) * f));
        p.remaining = p.done ? 1380.0 * (1.0 - f) : -1.0;
        p.complete = p.done == p.total;
        return p;
    }
    const auto& progress = Vulkan::ShaderV2::ShaderScanner::Progress();
    p.total = progress.total.load(std::memory_order_relaxed);
    p.done = std::min(progress.done.load(std::memory_order_relaxed), p.total);
    p.complete = finished.load(std::memory_order_relaxed) || (p.total != 0 && p.done == p.total);
    // The average rate since the first entry done, refreshed every 2 s so the minutes hold still.
    const auto now = Clock::now();
    if (p.done != 0 && estimate.first == Clock::time_point{}) {
        estimate.first = now;
        estimate.first_done = p.done;
    }
    const double seconds = std::chrono::duration<double>(now - estimate.first).count();
    if (estimate.first != Clock::time_point{} && seconds >= EstimateAfterSeconds &&
        p.done >= estimate.first_done + EstimateAfterDone &&
        now - estimate.updated >= std::chrono::seconds(2)) {
        const double rate = double(p.done - estimate.first_done) / seconds;
        estimate.remaining = double(p.total - p.done) / rate;
        estimate.updated = now;
    }
    p.remaining = estimate.remaining;
    return p;
}

/// 9847 -> "9,847".
std::string Grouped(u64 value) {
    std::string digits = std::to_string(value);
    for (int at = int(digits.size()) - 3; at > 0; at -= 3) {
        digits.insert(std::size_t(at), ",");
    }
    return digits;
}

/// (hhea ascent - descent) / head unitsPerEm of a TrueType font; 1 when it cannot be read.
float LineHeightPerEm(const unsigned char* ttf, std::size_t length) {
    const auto u16 = [&](std::size_t at) {
        return at + 2 <= length ? unsigned(ttf[at] << 8 | ttf[at + 1]) : 0u;
    };
    const auto u32 = [&](std::size_t at) { return std::uint32_t(u16(at) << 16 | u16(at + 2)); };
    std::uint32_t head = 0, hhea = 0;
    for (unsigned i = 0, tables = u16(4); i < tables; ++i) {
        const std::size_t record = 12 + 16 * std::size_t(i);
        if (record + 16 > length) {
            break;
        }
        if (std::memcmp(ttf + record, "head", 4) == 0) {
            head = u32(record + 8);
        } else if (std::memcmp(ttf + record, "hhea", 4) == 0) {
            hhea = u32(record + 8);
        }
    }
    const unsigned units = head ? u16(head + 18) : 0;
    const int ascent = hhea ? std::int16_t(u16(hhea + 4)) : 0;
    const int descent = hhea ? std::int16_t(u16(hhea + 6)) : 0;
    return units && ascent > descent ? float(ascent - descent) / float(units) : 1.0f;
}

ImTextureData* MakeTexture(int width, int height) {
    auto* texture = IM_NEW(ImTextureData)();
    texture->Create(ImTextureFormat_RGBA32, width, height);
    return texture;
}

void LoadArt() {
    if (art || art_failed) {
        return;
    }
    int width = 0, height = 0, channels = 0;
    unsigned char* pixels = stbi_load_from_memory(bb_screen_art, int(bb_screen_art_end - bb_screen_art),
                                                  &width, &height, &channels, 4);
    if (!pixels) {
        std::printf("Startup screen: the art could not be decoded (%s); a plain background\n",
                    stbi_failure_reason());
        art_failed = true;
        return;
    }
    art = MakeTexture(width, height);
    for (int y = 0; y < height; ++y) {
        std::memcpy(art->GetPixelsAt(0, y), pixels + std::size_t(y) * width * 4, std::size_t(width) * 4);
    }
    stbi_image_free(pixels);
    ImGui::RegisterUserTexture(art);
}

/// The ember's glow, `max(0, 1 - d/R)^3`, white: tinted when drawn.
void MakeGlow(int radius) {
    const int size = 2 * radius + 1;
    glow = MakeTexture(size, size);
    for (int y = 0; y < size; ++y) {
        auto* row = static_cast<unsigned char*>(glow->GetPixelsAt(0, y));
        for (int x = 0; x < size; ++x) {
            const double d = std::hypot(x - radius, y - radius) / radius;
            const double a = std::pow(std::max(0.0, 1.0 - d), 3.0);
            row[x * 4 + 0] = row[x * 4 + 1] = row[x * 4 + 2] = 255;
            row[x * 4 + 3] = static_cast<unsigned char>(Px(255.0 * a));
        }
    }
    ImGui::RegisterUserTexture(glow);
}

/// The drifting fog's one soft sprite (128 x 32), white: tinted when drawn.
void MakeFog() {
    fog = MakeTexture(128, 32);
    for (int j = 0; j < 32; ++j) {
        auto* row = static_cast<unsigned char*>(fog->GetPixelsAt(0, j));
        const double v = 2.0 * j / 31.0 - 1.0;
        for (int i = 0; i < 128; ++i) {
            const double u = 2.0 * i / 127.0 - 1.0;
            const double s = v + 0.18 * std::sin(6.0 * u);
            const double a = std::pow(std::max(0.0, 1.0 - u * u - s * s), 2.0);
            row[i * 4 + 0] = row[i * 4 + 1] = row[i * 4 + 2] = 255;
            row[i * 4 + 3] = static_cast<unsigned char>(Px(255.0 * a));
        }
    }
    ImGui::RegisterUserTexture(fog);
}

/// `text` with its baseline at `baseline`; `anchor` -1 left, 0 middle, 1 right of its advance.
/// Returns its left edge.
float Text(ImDrawList* draw, const Face& face, int em, float x, float baseline, int anchor, ImU32 colour,
           const char* text) {
    ImFont* font = face.font;
    const float size = float(std::max(1, em)) * face.per_em;
    const float advance = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text).x;
    const float left = std::floor(anchor < 0 ? x : anchor == 0 ? x - advance * 0.5f : x - advance);
    const float top = baseline - std::floor(font->GetFontBaked(size)->Ascent + 0.5f);
    draw->AddText(font, size, {left, top}, colour, text);
    return left;
}

/// A polygon in clockwise order (ImGui's anti-aliased fill wants it).
void Polygon(ImDrawList* draw, ImVec2* points, int count, ImU32 colour) {
    double area = 0.0;
    for (int i = 0; i < count; ++i) {
        const ImVec2& a = points[i];
        const ImVec2& b = points[(i + 1) % count];
        area += double(a.x) * b.y - double(b.x) * a.y;
    }
    if (area < 0.0) {
        std::reverse(points, points + count);
    }
    draw->AddConcavePolyFilled(points, count, colour);
}

/// The small ornaments either side of the title, from its ink box's left and right edges.
void Ornaments(ImDrawList* draw, float oy, int h, float ink_left, float ink_right) {
    struct Shape {
        ImU32 colour;
        int count;
        float uv[5][2];
    };
    constexpr ImU32 Gold = Rgb(0x9F9F98), Light = Rgb(0xD7D7CF), Shade = Rgb(0x656764);
    static constexpr Shape shapes[] = {
        {Shade, 5, {{0.18f, -0.06f}, {0.92f, -0.06f}, {1.0f, 0.0f}, {0.92f, 0.06f}, {0.18f, 0.06f}}},
        {Gold, 5, {{0.22f, -0.08f}, {0.28f, -0.22f}, {0.82f, 0.0f}, {0.28f, 0.22f}, {0.22f, 0.08f}}},
        {Gold, 4, {{0.0f, 0.0f}, {0.065f, -0.21f}, {0.09f, 0.0f}, {0.065f, 0.21f}}},
        {Light, 4, {{0.078f, 0.0f}, {0.153f, -0.82f}, {0.228f, 0.0f}, {0.153f, 0.82f}}},
        {Matte, 4, {{0.098f, 0.0f}, {0.153f, -0.59f}, {0.208f, 0.0f}, {0.153f, 0.59f}}},
        {Gold, 4, {{0.126f, 0.0f}, {0.153f, -0.25f}, {0.18f, 0.0f}, {0.153f, 0.25f}}},
        {Shade, 4, {{0.188f, -0.74f}, {0.274f, -0.38f}, {0.43f, -0.44f}, {0.275f, -0.52f}}},
        {Shade, 4, {{0.188f, 0.74f}, {0.274f, 0.38f}, {0.43f, 0.44f}, {0.275f, 0.52f}}},
    };
    const float y = oy + Px(h * 0.642);
    const float gap = Px(h * 0.028), length = Px(h * 0.15), half = Px(h * 0.009);
    for (const int side : {-1, 1}) {
        const float tip = side < 0 ? ink_left - gap : ink_right + gap;
        for (const Shape& shape : shapes) {
            ImVec2 points[5];
            for (int i = 0; i < shape.count; ++i) {
                points[i] = {tip + side * shape.uv[i][0] * length, y + shape.uv[i][1] * half};
            }
            Polygon(draw, points, shape.count, shape.colour);
        }
    }
}

void Bar(ImDrawList* draw, float ox, float oy, int w, int h, const Progress& p, double t) {
    const int cx = Px(0.5 * w), cy = Px(0.779 * h);
    const int width = std::max(1, Px(w * 0.6)), height = std::max(1, Px(h * 0.01833));
    const float l = ox + cx - width / 2, top = oy + cy - height / 2;
    const float r = l + width, bottom = top + height;
    const int border = std::min((height - 1) / 2, std::max(1, Px(h * 0.001667)));
    const int inset = std::min((height - 1) / 2, border + Px(h * 0.001667));
    constexpr ImU32 Rim = Rgb(0x8D908C), Track = Rgb(0x060708);
    draw->AddRectFilled({l, top}, {r, bottom}, Rim);
    draw->AddRectFilled({l + border, top + border}, {r - border, bottom - border}, Track);
    const float y = oy + cy;
    const float offset = Px(h * 0.0125);
    for (const float x : {l - offset, r + offset}) {
        for (const auto& [radius, colour] :
             {std::pair{Px(h * 0.00583), Rim}, std::pair{Px(h * 0.00333), Track}}) {
            const float a = float(radius);
            draw->AddQuadFilled({x - a, y}, {x, y - a}, {x + a, y}, {x, y + a}, colour);
        }
    }
    if (p.done == 0 || p.total == 0) {
        return;
    }
    const int length = std::max(1, Px((width - 2 * inset) * double(p.done) / double(p.total)));
    const float x = l + inset;
    constexpr ImU32 FillStart = Rgb(0x7A1418), FillEnd = Rgb(0xA3201F);
    draw->AddRectFilledMultiColor({x, top + inset}, {x + length, bottom - inset}, FillStart, FillEnd, FillEnd,
                                  FillStart);
    draw->AddRectFilled({x, top + inset}, {x + length, top + inset + std::max(1, border / 2)}, Rgb(0xC45B56));
    if (p.done >= p.total) {
        return;
    }
    // The ember at the leading edge: the glow, pulsing, and a pale glint.
    const int radius = std::max(1, Px(h * 0.04));
    if (!glow) {
        MakeGlow(radius);
    }
    const float ex = x + length;
    const double pulse = 0.47 + 0.17 * std::sin(2.0 * std::numbers::pi * t / 3.6);
    draw->AddImage(glow->GetTexRef(), {ex - radius, y - radius}, {ex + radius + 1, y + radius + 1}, {0, 0}, {1, 1},
                   Rgb(0xB53430, Px(255.0 * pulse)));
    const int gw = std::max(1, Px(h * 0.0025)), gh = std::max(1, Px(h * 0.02333));
    draw->AddRectFilled({ex - gw / 2, y - gh / 2}, {ex - gw / 2 + gw, y - gh / 2 + gh}, Rgb(0xE2D4CE));
}

} // namespace

bool Enabled() {
    static const bool on = !bb_env_off("BB_STARTUP_SCREEN");
    return on;
}

bool Visible() {
    return visible.load(std::memory_order_acquire);
}

void AddFonts(ImFontAtlas* atlas) {
    if (!Enabled()) {
        return;
    }
    ImFontConfig config;
    config.FontDataOwnedByAtlas = false;
    const auto add = [&](const unsigned char* begin, const unsigned char* end) {
        const int length = int(end - begin);
        return Face{atlas->AddFontFromMemoryTTF(const_cast<unsigned char*>(begin), length, 48.0f, &config),
                    LineHeightPerEm(begin, std::size_t(length))};
    };
    display = add(bb_screen_display_ttf, bb_screen_display_ttf_end);
    serif = add(bb_screen_serif_ttf, bb_screen_serif_ttf_end);
}

void Draw(float width, float height) {
    const int W = int(width), H = int(height);
    if (W <= 0 || H <= 0 || !display.font || !serif.font) {
        return;
    }
    const int w = std::min(W, Px(H * AspectMax)), h = std::min(H, Px(W / AspectMin));
    const float ox = std::floor((W - w) / 2.0f), oy = std::floor((H - h) / 2.0f);
    const double t = SecondsShown();
    const Progress p = Current();
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    draw->AddRectFilled({0, 0}, {width, height}, Matte);

    // The art, scaled to cover the viewport and cropped equally; faded into the matte where the
    // window is wider than 16:9 or taller than 16:10.
    LoadArt();
    if (art) {
        const double scale = std::max(double(w) / art->Width, double(h) / art->Height);
        const double u = (1.0 - w / scale / art->Width) * 0.5, v = (1.0 - h / scale / art->Height) * 0.5;
        draw->AddImage(art->GetTexRef(), {ox, oy}, {ox + w, oy + h}, {float(u), float(v)},
                       {float(1.0 - u), float(1.0 - v)});
        const float fade = std::max(1, Px(h * EdgeFade));
        const ImU32 clear = Rgb(0x040607, 0);
        if (w < W) {
            draw->AddRectFilledMultiColor({ox, oy}, {ox + fade, oy + h}, Matte, clear, clear, Matte);
            draw->AddRectFilledMultiColor({ox + w - fade, oy}, {ox + w, oy + h}, clear, Matte, Matte, clear);
        }
        if (h < H) {
            draw->AddRectFilledMultiColor({ox, oy}, {ox + w, oy + fade}, Matte, Matte, clear, clear);
            draw->AddRectFilledMultiColor({ox, oy + h - fade}, {ox + w, oy + h}, clear, clear, Matte, Matte);
        }
    }

    // Two layers of fog drifting slowly across the bridge and the gates, above the lettering.
    if (!fog) {
        MakeFog();
    }
    struct Drift {
        double cx, cy, sx, sy, dx, period, alpha;
    };
    for (const Drift& d : {Drift{0.43, 0.427, 0.46, 0.103, 0.115, 67.0, 0.095},
                           Drift{0.58, 0.524, 0.54, 0.119, -0.13, 93.0, 0.075}}) {
        const float x = ox + Px(w * (d.cx + d.dx * std::sin(2.0 * std::numbers::pi * t / d.period)));
        const float y = oy + Px(h * d.cy);
        const int sw = Px(w * d.sx), sh = Px(h * d.sy);
        draw->AddImage(fog->GetTexRef(), {x - sw / 2, y - sh / 2}, {x - sw / 2 + sw, y - sh / 2 + sh}, {0, 0}, {1, 1},
                       Rgb(0x959A94, Px(255.0 * d.alpha)));
    }

    // The title and its ornaments, measured on the glyphs' ink.
    const int title_em = Px(h * 0.075);
    const float title_left = Text(draw, display, title_em, ox + Px(w * 0.5), oy + Px(h * 0.663), 0,
                                  Rgb(0xEEEDE5), Title);
    {
        const float title_size = float(std::max(1, title_em)) * display.per_em;
        ImFontBaked* baked = display.font->GetFontBaked(title_size);
        const float advance = display.font->CalcTextSizeA(title_size, FLT_MAX, 0.0f, Title).x;
        const ImFontGlyph* first = baked->FindGlyph(ImWchar(Title[0]));
        const ImFontGlyph* last = baked->FindGlyph(ImWchar(Title[std::strlen(Title) - 1]));
        const float ink_left = title_left + (first ? first->X0 : 0.0f);
        const float ink_right = title_left + advance - (last ? last->AdvanceX - last->X1 : 0.0f);
        Ornaments(draw, oy, h, ink_left, ink_right);
    }

    // The count, the share done, the time left and the hint.
    const int percent = p.total == 0 ? 0
                        : p.complete ? 100
                                     : std::min(99, Px(100.0 * double(p.done) / double(p.total)));
    const std::string status =
        p.total == 0 ? std::string("Compiling shaders")
                     : "Compiling shaders \u2014 " + Grouped(p.done) + " / " + Grouped(p.total);
    const std::string share = std::to_string(percent) + " %";
    std::string wait;
    if (p.complete) {
        wait = "Starting the game\u2026";
    } else if (p.remaining < 0.0) {
        wait = "Estimating time left\u2026";
    } else if (p.remaining < 60.0) {
        wait = "Less than a minute left";
    } else {
        wait = "About " + std::to_string(Px(p.remaining / 60.0)) + " min left";
    }
    Text(draw, serif, Px(h * 0.036), ox + Px(w * 0.2), oy + Px(h * 0.743), -1, Rgb(0xE4E6E2),
         status.c_str());
    Text(draw, serif, Px(h * 0.04), ox + Px(w * 0.8), oy + Px(h * 0.743), 1, Rgb(0xEEEDE5),
         share.c_str());
    Text(draw, serif, Px(h * 0.03333), ox + Px(w * 0.5), oy + Px(h * 0.845), 0, Rgb(0xD7D7CF),
         wait.c_str());
    Text(draw, serif, Px(h * 0.03), ox + Px(w * 0.5), oy + Px(h * 0.917), 0, Rgb(0xBFC4C2), Hint);

    Bar(draw, ox, oy, w, h, p, t);
}

void Run(const std::function<void()>& work, const std::function<void()>& present) {
    if (!Enabled()) {
        work();
        return;
    }
    const auto show = [&] {
        shown_ns.store(NowNs(), std::memory_order_relaxed);
        visible.store(true, std::memory_order_release);
    };
    const auto frames_until = [&](const auto& done) {
        auto next = Clock::now();
        while (!done()) {
            present();
            next += FrameInterval;
            std::this_thread::sleep_until(std::max(next, Clock::now()));
        }
    };
    // BB_STARTUP_SCREEN_TEST=N (checks, screenshots): the screen with made-up progress for N s
    // before the real work, whatever the caches hold.
    if (const long long test = bb_env_int("BB_STARTUP_SCREEN_TEST", 0); test > 0) {
        std::printf("Startup screen: test, made-up progress for %lld s\n", test);
        simulate_ms.store(test * 1000, std::memory_order_relaxed);
        show();
        const auto end = Clock::now() + std::chrono::seconds(test);
        frames_until([&] { return Clock::now() >= end; });
        present(); // 100 %
        visible.store(false, std::memory_order_release);
        simulate_ms.store(0, std::memory_order_relaxed);
    }
    finished.store(false, std::memory_order_relaxed);
    std::atomic<bool> work_done{false};
    std::thread screen([&] {
        Common::SetCurrentThreadName("bb:StartupScreen");
        const auto start = Clock::now();
        while (!work_done.load(std::memory_order_acquire) && Clock::now() - start < ShowAfter) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (work_done.load(std::memory_order_acquire)) {
            return; // a warm start: nothing to show
        }
        const auto& progress = Vulkan::ShaderV2::ShaderScanner::Progress();
        std::printf("Startup screen: shown (%llu of %llu done)\n",
                    (unsigned long long)progress.done.load(), (unsigned long long)progress.total.load());
        std::fflush(stdout);
        show();
        frames_until([&] { return work_done.load(std::memory_order_acquire); });
        finished.store(true, std::memory_order_relaxed);
        present(); // "Starting the game": it stays up until the game's first frame
        visible.store(false, std::memory_order_release);
        std::printf("Startup screen: hidden after %.1f s\n", SecondsShown());
        std::fflush(stdout);
    });
    work();
    work_done.store(true, std::memory_order_release);
    screen.join();
}

} // namespace BbStartupScreen
