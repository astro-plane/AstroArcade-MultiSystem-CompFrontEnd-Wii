// SPDX-License-Identifier: GPL-3.0-only
// The Wii launcher: a 4:3 front end that lists the games, shows their art, keeps the settings and DIP switches, and starts
// the chosen game's program (sd:/cps2/games/<id>.dol). Drawn with GX in 640x480; no scanline effects (the screen is a CRT).
//   art:      sd:/cps2/art/<id>/logo.png|jpg and shot1..shot4.png|jpg
//   settings: sd:/cps2/cps2.cfg (video, filter, renderer: read by the games too), sd:/cps2/launcher.cfg (favourites)
//   DIP:      sd:/cps2/<rom set>.dip (three hex bytes, read by the games)
#include <fat.h>
#include <gccore.h>
#include <malloc.h>
#include <ogc/cache.h>
#include <ogc/conf.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/usb.h>
#include <asndlib.h>
#include "../astropad.h"
#if __has_include("sfx.h")
#include "sfx.h"
#define HAVE_SFX 1
#endif
#include <ogc/lwp.h>
#include <unistd.h>
#include <sys/stat.h>
#include <wiiuse/wpad.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_SIMD
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include "stb_image.h"

#include "catalog.h"
#include "cheats.h"
#include "font.h"

#define HOME "sd:/cps2"

static void Log(const char *m) {
    if (FILE *f = fopen("sd:/cps2/launcher.log", "a")) {
        fprintf(f, "%s\n", m);
        fflush(f);
        fclose(f);
    }
}
// ---------------------------------------------------------------- video and drawing

static GXRModeObj *g_rmode;
static void *g_xfb[2];
static int g_fb;
static GXTexObj g_fontTex;
static int g_mode = -1; // what the TEV is set up for: 0 colour only, 1 font, 2 image

typedef u32 Col; // 0xRRGGBBAA
static inline Col C(u32 r, u32 g, u32 b, u32 a = 255) { return (r << 24) | (g << 16) | (b << 8) | a; }
static inline Col Alpha(Col c, u32 a) { return (c & 0xFFFFFF00u) | (a & 255); }
static inline Col Mix(Col a, Col b, int t /*0-255*/) {
    auto ch = [&](int s) { return (u32)((((a >> s) & 255) * (255 - t) + ((b >> s) & 255) * t) / 255); };
    return (ch(24) << 24) | (ch(16) << 16) | (ch(8) << 8) | ch(0);
}

static void GxInit() {
    VIDEO_Init();
    g_rmode = VIDEO_GetPreferredMode(nullptr);
    g_xfb[0] = SYS_AllocateFramebuffer(g_rmode);
    g_xfb[1] = SYS_AllocateFramebuffer(g_rmode);
    VIDEO_Configure(g_rmode);
    VIDEO_ClearFrameBuffer(g_rmode, g_xfb[0], COLOR_BLACK);
    VIDEO_ClearFrameBuffer(g_rmode, g_xfb[1], COLOR_BLACK);
    VIDEO_SetNextFramebuffer(g_xfb[0]);
    VIDEO_SetBlack(FALSE);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    if (g_rmode->viTVMode & VI_NON_INTERLACE) VIDEO_WaitVSync();

    void *fifo = memalign(32, 256 * 1024);
    memset(fifo, 0, 256 * 1024);
    GX_Init(fifo, 256 * 1024);
    GXColor bg = {8, 11, 18, 255};
    GX_SetCopyClear(bg, GX_MAX_Z24);
    GX_SetViewport(0, 0, g_rmode->fbWidth, g_rmode->efbHeight, 0, 1);
    const f32 yscale = GX_GetYScaleFactor(g_rmode->efbHeight, g_rmode->xfbHeight);
    const u32 xfbh = GX_SetDispCopyYScale(yscale);
    GX_SetScissor(0, 0, g_rmode->fbWidth, g_rmode->efbHeight);
    GX_SetDispCopySrc(0, 0, g_rmode->fbWidth, g_rmode->efbHeight);
    GX_SetDispCopyDst(g_rmode->fbWidth, xfbh);
    GX_SetCopyFilter(g_rmode->aa, g_rmode->sample_pattern, GX_TRUE, g_rmode->vfilter);
    GX_SetFieldMode(g_rmode->field_rendering, (g_rmode->viHeight == 2 * g_rmode->xfbHeight) ? GX_ENABLE : GX_DISABLE);
    GX_SetCullMode(GX_CULL_NONE);
    GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
    GX_SetColorUpdate(GX_TRUE);
    GX_SetDispCopyGamma(GX_GM_1_0);
    GX_SetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_CLEAR);

    GX_ClearVtxDesc();
    GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XY, GX_F32, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
    GX_SetNumChans(1);
    GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
    GX_SetNumTexGens(1);
    GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
    Mtx44 proj;
    guOrtho(proj, 0, 480, 0, 640, 0, 1);
    GX_LoadProjectionMtx(proj, GX_ORTHOGRAPHIC);
    Mtx mv;
    guMtxIdentity(mv);
    GX_LoadPosMtxImm(mv, GX_PNMTX0);

    DCFlushRange((void *)kFont, sizeof kFont);
    GX_InitTexObj(&g_fontTex, (void *)kFont, kFontW, kFontH, GX_TF_IA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
    GX_InitTexObjFilterMode(&g_fontTex, GX_LINEAR, GX_LINEAR);
    GX_InvalidateTexAll();
}

static void SetMode(int m) {
    if (g_mode == m) return;
    g_mode = m;
    if (m == 0) {
        GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0);
        GX_SetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
    } else {
        GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR0A0);
        GX_SetTevOp(GX_TEVSTAGE0, GX_MODULATE);
        if (m == 1) GX_LoadTexObj(&g_fontTex, GX_TEXMAP0);
    }
}

static inline void V(float x, float y, Col c, float u = 0, float v = 0) {
    GX_Position2f32(x, y);
    GX_Color4u8(c >> 24, (c >> 16) & 255, (c >> 8) & 255, c & 255);
    GX_TexCoord2f32(u, v);
}

static void RectV(float x, float y, float w, float h, Col top, Col bottom) {
    SetMode(0);
    GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
    V(x, y, top);
    V(x + w, y, top);
    V(x + w, y + h, bottom);
    V(x, y + h, bottom);
    GX_End();
}
static void Rect(float x, float y, float w, float h, Col c) { RectV(x, y, w, h, c, c); }

// a rounded rectangle filled top to bottom: the corners follow a quarter circle, one pixel row at a time
static void RoundFill(float x, float y, float w, float h, float r, Col top, Col bot) {
    if (w <= 0 || h <= 0) return;
    int n = (int)r;
    if (n * 2 > (int)h) n = (int)h / 2;
    if (n < 1) {
        RectV(x, y, w, h, top, bot);
        return;
    }
    auto at = [&](float yy) { int t = (int)(255.0f * (yy - y) / h); return Mix(top, bot, t < 0 ? 0 : t > 255 ? 255 : t); };
    for (int i = 0; i < n; i++) {
        const float dy = n - i - 0.5f;
        const float inset = n - sqrtf((float)n * n - dy * dy);
        RectV(x + inset, y + i, w - 2 * inset, 1, at(y + i), at(y + i + 1));
        RectV(x + inset, y + h - 1 - i, w - 2 * inset, 1, at(y + h - 1 - i), at(y + h - i));
    }
    RectV(x, y + n, w, h - 2 * n, at(y + n), at(y + h - n));
}
// a panel with rounded corners, a border and a vertical fill
static void Panel(float x, float y, float w, float h, Col top, Col bottom, Col border, float r = 5) {
    if (border & 255) {
        RoundFill(x, y, w, h, r, border, border);
        RoundFill(x + 2, y + 2, w - 4, h - 4, std::max(1.0f, r - 2), top, bottom);
    } else {
        RoundFill(x, y, w, h, r, top, bottom);
    }
}

static float TextW(const char *s, float size) {
    const float k = size / 23.0f;
    float w = 0;
    for (; *s; s++) {
        const int c = (unsigned char)*s;
        w += (c >= 32 && c < 127 ? kFontAdv[c - 32] : 8) * k;
    }
    return w;
}
static void Text(float x, float y, float size, Col c, const char *s) {
    SetMode(1);
    const float k = size / 23.0f;
    x -= k;
    y -= 2 * k;
    GX_Begin(GX_QUADS, GX_VTXFMT0, 4 * (int)strlen(s));
    for (; *s; s++) {
        const int ch = (unsigned char)*s;
        if (ch < 32 || ch >= 127) {
            x += 8 * k;
            continue;
        }
        const int i = ch - 32;
        const float u0 = ((i % kFontCols) * kFontCellW + 0.5f) / kFontW, u1 = ((i % kFontCols + 1) * kFontCellW - 0.5f) / kFontW;
        const float v0 = ((i / kFontCols) * kFontCellH + 0.5f) / kFontH, v1 = ((i / kFontCols + 1) * kFontCellH - 0.5f) / kFontH;
        const float w = kFontCellW * k, h = kFontCellH * k;
        V(x, y, c, u0, v0);
        V(x + w, y, c, u1, v0);
        V(x + w, y + h, c, u1, v1);
        V(x, y + h, c, u0, v1);
        x += kFontAdv[i] * k;
    }
    GX_End();
}
static void TextR(float xr, float y, float size, Col c, const char *s) { Text(xr - TextW(s, size), y, size, c, s); }
static void TextC(float xc, float y, float size, Col c, const char *s) { Text(xc - TextW(s, size) / 2, y, size, c, s); }
// the string cut to a width
static std::string Fit(const char *s, float size, float maxw) {
    std::string t = s;
    if (TextW(t.c_str(), size) <= maxw) return t;
    while (!t.empty() && TextW((t + "..").c_str(), size) > maxw) t.pop_back();
    return t + "..";
}
// wrapped text; returns the next y
static float Wrap(float x, float y, float w, float size, float lineH, Col c, const char *s, int maxLines = 99) {
    std::string line, word;
    int lines = 0;
    auto flush = [&]() {
        if (line.empty()) return;
        Text(x, y, size, c, line.c_str());
        y += lineH;
        lines++;
        line.clear();
    };
    for (const char *p = s;; p++) {
        if (*p == ' ' || !*p) {
            const std::string t = line.empty() ? word : line + " " + word;
            if (TextW(t.c_str(), size) > w && !line.empty()) {
                flush();
                if (lines >= maxLines) return y;
                line = word;
            } else {
                line = t;
            }
            word.clear();
            if (!*p) break;
        } else {
            word += *p;
        }
    }
    if (lines < maxLines) flush();
    return y;
}

// ---------------------------------------------------------------- art

struct Img {
    void *buf = nullptr;
    int w = 0, h = 0;
    GXTexObj tex;
};
static Img g_logo, g_shot[4];
static int g_shots;
static int g_artFor = -1, g_artStep, g_artWait;

static void FreeImg(Img &im) {
    free(im.buf);
    im.buf = nullptr;
    im.w = im.h = 0;
}
static bool LoadImg(const char *base, Img &im) {
    {   // a ready-made texture first (8 byte header: width, height as 32 bit big-endian; then RGB565 4x4 tiles): no decoding, so it shows at once
        char tp[160];
        snprintf(tp, sizeof tp, "%s.tex", base);
        FILE *f = fopen(tp, "rb");
        if (f) {
            u32 hd[2];
            if (fread(hd, 4, 2, f) == 2 && hd[0] >= 4 && hd[1] >= 4 && hd[0] <= 1024 && hd[1] <= 1024 && !(hd[0] & 3) && !(hd[1] & 3)) {
                const size_t n = (size_t)hd[0] * hd[1] * 2;
                im.buf = memalign(32, n);
                if (im.buf && fread(im.buf, 1, n, f) == n) {
                    fclose(f);
                    im.w = (int)hd[0];
                    im.h = (int)hd[1];
                    DCFlushRange(im.buf, (u32)n);
                    GX_InitTexObj(&im.tex, im.buf, im.w, im.h, GX_TF_RGB565, GX_CLAMP, GX_CLAMP, GX_FALSE);
                    GX_InitTexObjFilterMode(&im.tex, GX_LINEAR, GX_LINEAR);
                    return true;
                }
                free(im.buf);
                im.buf = nullptr;
            }
            fclose(f);
        }
    }
    static const char *ext[] = {".png", ".jpg"};
    for (const char *e : ext) {
        char path[160];
        snprintf(path, sizeof path, "%s%s", base, e);
        int w, h, n;
        unsigned char *px = stbi_load(path, &w, &h, &n, 4);
        if (!px) continue;
        const int cw = w & ~3, ch = h & ~3;
        if (cw < 4 || ch < 4 || cw > 1024 || ch > 1024) {
            stbi_image_free(px);
            continue;
        }
        im.buf = memalign(32, (size_t)cw * ch * 4);
        if (!im.buf) {
            stbi_image_free(px);
            return false;
        }
        for (int ty = 0; ty < ch; ty += 4) {
            for (int tx = 0; tx < cw; tx += 4) {
                u8 *d = (u8 *)im.buf + ((ty / 4) * (cw / 4) + (tx / 4)) * 64;
                for (int y = 0; y < 4; y++) {
                    for (int x = 0; x < 4; x++) {
                        const u8 *p = px + ((ty + y) * w + tx + x) * 4;
                        const int o = (y * 4 + x) * 2;
                        d[o] = p[3];
                        d[o + 1] = p[0];
                        d[32 + o] = p[1];
                        d[32 + o + 1] = p[2];
                    }
                }
            }
        }
        stbi_image_free(px);
        im.w = cw;
        im.h = ch;
        DCFlushRange(im.buf, (u32)cw * ch * 4);
        GX_InitTexObj(&im.tex, im.buf, cw, ch, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
        GX_InitTexObjFilterMode(&im.tex, GX_LINEAR, GX_LINEAR);
        return true;
    }
    return false;
}
// one image a frame, so that choosing a game does not stall
static void ArtStep(int game) {
    if (game != g_artFor) {
        if (g_artFor >= 0 || g_artStep) {
        }
        FreeImg(g_logo);
        for (Img &s : g_shot) FreeImg(s);
        g_shots = 0;
        g_artFor = game;
        g_artStep = 0;
        g_artWait = 4; // (a pause before decoding: scrolling through the list stays smooth)
        return;
    }
    if (g_artWait > 0) {
        g_artWait--;
        return;
    }
    if (g_artStep > 5 || game < 0) return;
    char base[160];
    if (g_artStep == 0) {
        snprintf(base, sizeof base, HOME "/art/%s/logo", kGames[game].id);
        LoadImg(base, g_logo);
    } else {
        snprintf(base, sizeof base, HOME "/art/%s/shot%d", kGames[game].id, g_artStep);
        if (LoadImg(base, g_shot[g_shots])) g_shots++;
    }
    g_artStep++;
    GX_InvalidateTexAll();
}
static void Image(Img &im, float x, float y, float w, float h, int alpha = 255) {
    SetMode(2);
    GX_LoadTexObj(&im.tex, GX_TEXMAP0);
    const Col c = C(255, 255, 255, alpha);
    GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
    V(x, y, c, 0, 1);
    V(x + w, y, c, 1, 1);
    V(x + w, y + h, c, 1, 0);
    V(x, y + h, c, 0, 0);
    GX_End();
}
// the image inside a box, whole and centred
static void ImageFit(Img &im, float bx, float by, float bw, float bh, int alpha = 255) {
    const float s = std::min(bw / im.w, bh / im.h);
    Image(im, bx + (bw - im.w * s) / 2, by + (bh - im.h * s) / 2, im.w * s, im.h * s, alpha);
}

// ---------------------------------------------------------------- input

enum {
    kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kA = 16, kB = 32, kX = 64, kY = 128, kL = 256, kR = 512, kTest = 1024, kStartB = 2048, kQuit = 4096
};
static int g_device; // 0 GameCube pad, 1 Classic Controller, 2 Wii Remote, 3 Astro City pad: the last one used
static bool Psx() { return g_device == 3 && astropad::g_kind == 5; } // (the USB pad in use is the PlayStation adapter: its buttons are named by the PlayStation symbols)
// button names in the on-screen hints, for the controller in use: {a} accept, {b} back, {x} moves/details, {y} favourite / reset
static const char *H(const char *t) {
    static char buf[4][160];
    static int n;
    char *o = buf[n = (n + 1) & 3];
    int k = 0;
    while (*t && k < 150) {
        if (t[0] == '{' && t[2] == '}') {
            const char *r = "?";
            if (t[1] == 'a') r = Psx() ? "CIRCLE" : g_device == 3 ? "E" : "A";
            else if (t[1] == 'b') r = Psx() ? "CROSS" : g_device == 3 ? "D" : "B";
            else if (t[1] == 'x') r = Psx() ? "SQUARE" : g_device == 3 ? "A" : "X";
            else if (t[1] == 'y') r = Psx() ? "TRIANGLE" : g_device == 3 ? "B" : "Y";
            while (*r && k < 150) o[k++] = *r++;
            t += 3;
        } else {
            o[k++] = *t++;
        }
    }
    o[k] = 0;
    return o;
}
static int g_repeat[4];
static unsigned g_prev;

static unsigned ReadPads() {
    PAD_ScanPads();
    WPAD_ScanPads();
    const u32 pd = PAD_ButtonsHeld(0);
    u32 wd = 0;
    for (int c = 0; c < 4; c++) {
        u32 type;
        if (WPAD_Probe(c, &type) == WPAD_ERR_NONE) wd |= WPAD_ButtonsHeld(c);
    }
    unsigned b = 0;
    int dev = -1;
    auto set = [&](bool cond, unsigned bit, int d) {
        if (cond) {
            b |= bit;
            dev = d;
        }
    };
    const int sy = PAD_StickY(0), sx = PAD_StickX(0);
    set((pd & PAD_BUTTON_UP) || sy > 40, kUp, 0);
    set((pd & PAD_BUTTON_DOWN) || sy < -40, kDown, 0);
    set((pd & PAD_BUTTON_LEFT) || sx < -40, kLeft, 0);
    set((pd & PAD_BUTTON_RIGHT) || sx > 40, kRight, 0);
    set(pd & PAD_BUTTON_A, kA, 0);
    set(pd & PAD_BUTTON_B, kB, 0);
    set(pd & PAD_BUTTON_X, kX, 0);
    set(pd & PAD_BUTTON_Y, kY, 0);
    set(pd & PAD_TRIGGER_L, kL, 0);
    set(pd & PAD_TRIGGER_R, kR, 0);
    set(pd & PAD_TRIGGER_Z, kTest, 0);
    set(pd & PAD_BUTTON_START, kStartB, 0);
    set(wd & WPAD_CLASSIC_BUTTON_UP, kUp, 1);
    set(wd & WPAD_CLASSIC_BUTTON_DOWN, kDown, 1);
    set(wd & WPAD_CLASSIC_BUTTON_LEFT, kLeft, 1);
    set(wd & WPAD_CLASSIC_BUTTON_RIGHT, kRight, 1);
    set(wd & WPAD_CLASSIC_BUTTON_A, kA, 1);
    set(wd & WPAD_CLASSIC_BUTTON_B, kB, 1);
    set(wd & WPAD_CLASSIC_BUTTON_X, kX, 1);
    set(wd & WPAD_CLASSIC_BUTTON_Y, kY, 1);
    set(wd & (WPAD_CLASSIC_BUTTON_FULL_L | WPAD_CLASSIC_BUTTON_ZL), kL, 1);
    set(wd & (WPAD_CLASSIC_BUTTON_FULL_R | WPAD_CLASSIC_BUTTON_ZR), kR, 1);
    set(wd & WPAD_CLASSIC_BUTTON_MINUS, kTest, 1);
    set(wd & WPAD_CLASSIC_BUTTON_PLUS, kStartB, 1);
    // a Wii Remote held sideways: its d-pad turned a quarter
    set(wd & WPAD_BUTTON_RIGHT, kUp, 2);
    set(wd & WPAD_BUTTON_LEFT, kDown, 2);
    set(wd & WPAD_BUTTON_UP, kLeft, 2);
    set(wd & WPAD_BUTTON_DOWN, kRight, 2);
    set(wd & (WPAD_BUTTON_A | WPAD_BUTTON_2), kA, 2);
    set(wd & WPAD_BUTTON_B, kB, 2);
    set(wd & WPAD_BUTTON_1, kX, 2);
    set(wd & WPAD_BUTTON_MINUS, kTest, 2);
    set(wd & WPAD_BUTTON_PLUS, kR, 2);
    const unsigned ap = astropad::Bits();
    set(ap & astropad::kUp, kUp, 3);
    set(ap & astropad::kDown, kDown, 3);
    set(ap & astropad::kLeft, kLeft, 3);
    set(ap & astropad::kRight, kRight, 3);
    set(ap & astropad::kB2, kA, 3); // (the pad's own letters: E accepts, D goes back, C and F flip the tabs, A is X, B is Y)
    set(ap & astropad::kB1, kB, 3);
    set(ap & astropad::kB4, kX, 3);
    set(ap & astropad::kB5, kY, 3);
    set(ap & astropad::kB6, kL, 3);
    set(ap & astropad::kB3, kR, 3);
    set(ap & astropad::kStart, kStartB, 3);
    set(ap & astropad::kCoin, kTest, 3);
    if (ap & astropad::kHome) b |= kQuit; // (Home leaves, as on the Wii Remote)
    if ((wd & (WPAD_CLASSIC_BUTTON_HOME | WPAD_BUTTON_HOME)) ||
        ((pd & (PAD_TRIGGER_L | PAD_TRIGGER_R | PAD_BUTTON_START)) == (PAD_TRIGGER_L | PAD_TRIGGER_R | PAD_BUTTON_START)))
        b |= kQuit;
    if (dev >= 0) g_device = dev;
    return b;
}
// the buttons newly pressed this frame, with the d-pad repeating while held
static unsigned Pressed(unsigned now) {
    unsigned p = now & ~g_prev;
    const unsigned dirs[4] = {kUp, kDown, kLeft, kRight};
    for (int i = 0; i < 4; i++) {
        if (now & dirs[i]) {
            if (++g_repeat[i] > 22 && (g_repeat[i] % 5) == 0) p |= dirs[i];
        } else {
            g_repeat[i] = 0;
        }
    }
    g_prev = now;
    return p;
}

// ---------------------------------------------------------------- settings

static int g_video = 1;   // 0 480i, 1 240p, 2 480p
static bool g_sharp;      // nearest-pixel scaling in the games
static bool g_gpu = true; // the GX renderer
static bool g_defl = true; // 480i deflicker filter (cps2.cfg "deflicker")
static void ApplyDeflicker() {
    if (g_rmode->viTVMode & VI_NON_INTERLACE) return; // (only 480i flickers)
    static const u8 on[7] = {8, 8, 10, 12, 10, 8, 8}, off[7] = {0, 0, 21, 22, 21, 0, 0};
    u8 v[7];
    memcpy(v, g_defl ? on : off, 7);
    GX_SetCopyFilter(g_rmode->aa, g_rmode->sample_pattern, GX_TRUE, v);
}
static int g_ax, g_ay; // screen alignment: the picture moved by this many pixels across and lines down (240p lines)
static void ApplyAlign() {
    const float f = g_rmode->efbHeight / 240.0f;
    GX_SetViewport((float)g_ax, g_ay * f, g_rmode->fbWidth, g_rmode->efbHeight, 0, 1);
}
static bool g_fav[kNumGames];
static int g_last = -1;

static bool g_music = true, g_sfx = true, g_aup;
static void ReadCfg() {
    char line[200];
    if (FILE *f = fopen(HOME "/cps2.cfg", "r")) {
        while (fgets(line, sizeof line, f)) {
            if (line[0] == '#') continue;
            if (strstr(line, "filter")) g_sharp = strstr(line, "sharp") != nullptr;
            if (!strncmp(line, "deflicker", 9)) { const char *q = strchr(line, '='); if (q) g_defl = atoi(q + 1) != 0; }
            if (!strncmp(line, "alignx", 6)) { const char *q = strchr(line, '='); if (q) g_ax = atoi(q + 1); }
            if (!strncmp(line, "aligny", 6)) { const char *q = strchr(line, '='); if (q) g_ay = atoi(q + 1); }
            if (strstr(line, "renderer")) g_gpu = strstr(line, "cpu") == nullptr;
            if (strstr(line, "video")) g_video = strstr(line, "480i") ? 0 : strstr(line, "240") ? 1 : strstr(line, "480p") ? 2 : g_video;
        }
        fclose(f);
    }
    if (FILE *f = fopen(HOME "/launcher.cfg", "r")) {
        while (fgets(line, sizeof line, f)) {
            char id[64];
            if (sscanf(line, "fav = %63s", id) == 1) {
                for (int i = 0; i < kNumGames; i++)
                    if (!strcmp(kGames[i].id, id)) g_fav[i] = true;
            } else if (!strncmp(line, "music = ", 8)) {
                g_music = atoi(line + 8) != 0;
            } else if (!strncmp(line, "sfx = ", 6)) {
                g_sfx = atoi(line + 6) != 0;
            } else if (sscanf(line, "last = %63s", id) == 1) {
                for (int i = 0; i < kNumGames; i++)
                    if (!strcmp(kGames[i].id, id)) g_last = i;
            }
        }
        fclose(f);
    }
}

// ---- menu music: sd:/cps2/theme.pcm (32 kHz, 16-bit, stereo, big-endian), looped, streamed by a thread
static void AudioUp() { if (!g_aup) { ASND_Init(); ASND_Pause(0); g_aup = true; } }
static void AudioDown() { if (g_aup) { ASND_End(); g_aup = false; } }
static void Sfx(int i) {
#ifdef HAVE_SFX
    if (!g_sfx || !g_aup) return;
    static bool fl;
    if (!fl) { for (int k = 0; k < 10; k++) DCFlushRange((void *)kSfxD[k], kSfxN[k]); fl = true; }
    ASND_SetVoice(1 + i, VOICE_MONO_16BIT, 48000, 0, (void *)kSfxD[i], kSfxN[i], 255, 255, nullptr);
#else
    (void)i;
#endif
}
static const int kMusBuf = 16384;
static u8 *g_mbuf[4], *g_msil;
static volatile int g_mfilled, g_mplayed;
static volatile bool g_mstop, g_mon;
static lwp_t g_mthr;
static volatile int g_mcb;
static void MusCb(s32 v) {
    g_mcb = g_mcb + 1;
    if (g_mfilled > g_mplayed) {
        if (ASND_AddVoice(v, g_mbuf[g_mplayed & 3], kMusBuf) == SND_OK) g_mplayed = g_mplayed + 1;
    } else {
        ASND_AddVoice(v, g_msil, kMusBuf);
    }
}
static void *MusThread(void *) {
    Log("music: thread start");
    FILE *f = fopen(HOME "/theme.pcm", "rb");
    if (!f) { Log("music: cannot open theme.pcm"); return nullptr; }
    Log("music: theme.pcm open");
    auto fill = [&](u8 *b) {
        int got = 0;
        while (got < kMusBuf) {
            size_t n = fread(b + got, 1, kMusBuf - got, f);
            if (n == 0) {
                if (ftell(f) == 0) { memset(b + got, 0, kMusBuf - got); break; }
                fseek(f, 0, SEEK_SET);
                continue;
            }
            got += (int)n;
        }
        DCFlushRange(b, kMusBuf);
    };
    fill(g_mbuf[0]);
    fill(g_mbuf[1]);
    g_mfilled = 2;
    g_mplayed = 1;
    { char b[64]; snprintf(b, sizeof b, "music: SetVoice -> %d", (int)ASND_SetVoice(0, VOICE_STEREO_16BIT, 32000, 0, g_mbuf[0], kMusBuf, 200, 200, MusCb)); Log(b); }
    if (ASND_AddVoice(0, g_mbuf[1], kMusBuf) == SND_OK) g_mplayed = 2; // (the queue starts full: the callback goes on from there)
    int lastcb = 0, logs = 0;
    while (!g_mstop) {
        if (g_mcb - lastcb >= 16 && logs < 6) {
            lastcb = g_mcb; logs++;
            char lb[96]; snprintf(lb, sizeof lb, "music: cb %d played %d filled %d status %d", (int)g_mcb, (int)g_mplayed, (int)g_mfilled, (int)ASND_StatusVoice(0)); Log(lb);
        }
        if (g_mfilled - g_mplayed < 2) {
            fill(g_mbuf[g_mfilled & 3]);
            g_mfilled = g_mfilled + 1;
        } else {
            usleep(4000);
        }
    }
    ASND_StopVoice(0);
    fclose(f);
    return nullptr;
}
static void MusicStart() {
    if (g_mon || !g_music) return;
    if (!g_mbuf[0]) {
        for (auto &b : g_mbuf) b = (u8 *)memalign(32, kMusBuf);
        g_msil = (u8 *)memalign(32, kMusBuf);
        memset(g_msil, 0, kMusBuf);
        DCFlushRange(g_msil, kMusBuf);
    }
    g_mstop = false;
    g_mon = LWP_CreateThread(&g_mthr, MusThread, nullptr, nullptr, 32768, 64) == 0;
    Log(g_mon ? "music: started" : "music: thread create failed");
}
static void MusicStop() {
    if (!g_mon) return;
    g_mstop = true;
    LWP_JoinThread(g_mthr, nullptr);
    g_mon = false;
}
static void WriteCfg() {
    if (FILE *f = fopen(HOME "/cps2.cfg", "w")) {
        fprintf(f, "video = %s\nfilter = %s\nrenderer = %s\nframeskip = 0\nalignx = %d\naligny = %d\ndeflicker = %d\n", g_video == 0 ? "480i" : g_video == 1 ? "240p" : "480p", g_sharp ? "sharp" : "smooth", g_gpu ? "gx" : "cpu", g_ax, g_ay, g_defl ? 1 : 0);
        fclose(f);
    }
}
static void WriteFav(int last) {
    if (FILE *f = fopen(HOME "/launcher.cfg", "w")) {
        for (int i = 0; i < kNumGames; i++)
            if (g_fav[i]) fprintf(f, "fav = %s\n", kGames[i].id);
        fprintf(f, "music = %d\nsfx = %d\n", g_music ? 1 : 0, g_sfx ? 1 : 0);
        if (last >= 0) fprintf(f, "last = %s\n", kGames[last].id);
        fclose(f);
    }
}
static void LoadDip(const Game &g, u8 *dip) {
    memcpy(dip, g.dip, 3);
    char path[128];
    snprintf(path, sizeof path, HOME "/%s.dip", g.romset);
    unsigned a, b, c;
    if (FILE *f = fopen(path, "r")) {
        if (fscanf(f, "%x %x %x", &a, &b, &c) == 3) {
            dip[0] = a;
            dip[1] = b;
            dip[2] = c;
        }
        fclose(f);
    }
}
static void SaveDip(const Game &g, const u8 *dip) {
    char path[128];
    snprintf(path, sizeof path, HOME "/%s.dip", g.romset);
    if (FILE *f = fopen(path, "w")) {
        fprintf(f, "%02X %02X %02X\n", dip[0], dip[1], dip[2]);
        fclose(f);
    }
}
static bool Installed(int i) {
    char path[128];
    snprintf(path, sizeof path, HOME "/games/%s.dol", kGames[i].id);
    struct stat st;
    if (stat(path, &st) != 0) return false;
    // the game's ROM set has to be on the card too: a folder, or a .zip or .7z
    const char *ext[3] = {"", ".zip", ".7z"};
    for (int e = 0; e < 3; e++) {
        snprintf(path, sizeof path, HOME "/rom/%s%s", kGames[i].romset, ext[e]);
        if (stat(path, &st) == 0) return true;
    }
    return false;
}

// ---------------------------------------------------------------- starting a game's program

#include "../bootdol.h"
static void *ArenaAlloc(u32 n) {
    u8 *p = (u8 *)(((u32)SYS_GetArena2Lo() + 31) & ~31u);
    if ((u32)p + n > (u32)SYS_GetArena2Hi()) return nullptr;
    SYS_SetArena2Lo(p + n);
    return p;
}

// ---------------------------------------------------------------- the screens

static std::vector<int> g_list;
static int g_tab; // 0 all, 1 CPS-1, 2 CPS-2, 3 favourites
static int g_sel, g_top;
static int g_installedCount;
static bool g_inst[kNumGames];
static unsigned g_frame;
static char g_toast[160];
static int g_toastT;

static void Rebuild(int keep = -1) {
    g_list.clear();
    for (int i = 0; i < kNumGames; i++) {
        if (g_tab == 1 && kGames[i].cps != 1) continue;
        if (g_tab == 2 && kGames[i].cps != 2) continue;
        if (g_tab == 3 && !g_fav[i]) continue;
        g_list.push_back(i);
    }
    std::stable_sort(g_list.begin(), g_list.end(), [](int a, int b) { return g_inst[a] > g_inst[b]; });
    g_sel = 0;
    for (size_t k = 0; k < g_list.size(); k++)
        if ((int)g_list[k] == keep) g_sel = (int)k;
    g_top = std::max(0, std::min(g_sel - 3, (int)g_list.size() - 7));
}
static void Toast(const char *s) {
    snprintf(g_toast, sizeof g_toast, "%s", s);
    g_toastT = 600;
}

static const Col kMint = 0x00d285ff, kPink = 0xff3e8aff, kAmber = 0xffb703ff, kCyan = 0x00b4d8ff, kInk = 0x0b132bff;
static const Col kAcc[6][2] = {{0x00d285ff, 0xff3e8aff}, {0xffb703ff, 0xef4444ff}, {0x00b4d8ff, 0xffb703ff},
                               {0xa855f7ff, 0x38bdf8ff}, {0x22c55eff, 0xeab308ff}, {0xf97316ff, 0x00d285ff}};
static const Col *Accent(int game) {
    unsigned h = 0;
    for (const char *p = kGames[game].id; *p; p++) h = h * 31 + (unsigned char)*p;
    return kAcc[h % 6];
}

static void Pill(float x, float y, const char *s, Col fill, Col text, float size = 11) {
    const float w = TextW(s, size) + 10;
    Panel(x, y, w, size + 8, fill, fill, 0, 3);
    Text(x + 5, y + 4, size, text, s);
}
static float PillW(const char *s, float size = 11) { return TextW(s, size) + 10; }

static const Col kIvT = 0xfbf9f3ff, kIvM = 0xf2ede2ff, kIvB = 0xe3dccdff, kIvBd = 0xc5bdaeff;
static const Col kGreen = 0x00b86bff, kBlue = 0x0095d9ff, kYel = 0xf5b800ff, kRose = 0xe62e7aff, kDk = 0x181d29ff;

static void Stripes(float x, float y, float w, float h) {
    const float q = w / 4;
    Rect(x, y, q, h, kGreen);
    Rect(x + q, y, q, h, kBlue);
    Rect(x + 2 * q, y, q, h, kYel);
    Rect(x + 3 * q, y, q, h, kRose);
}
// a moulded white badge / pill with a border
static void WPill(float x, float y, float w, float h, const char *s, Col fill, Col text, float size = 11) {
    Panel(x, y, w, h, fill, Mix(fill, 0x000000ff, 25), 0x8e8677ff, 5);
    TextC(x + w / 2, y + (h - size) / 2 - 1, size, text, s);
}
static float WPillW(const char *s, float size = 11) { return TextW(s, size) + 14; }

static int Buttons(const Game &g) {
    if (!strcmp(g.id, "cybots")) return 4;
    if (!strcmp(g.id, "pocket_fighter")) return 3;
    if (!strcmp(g.genre, "Fighting")) return 6;
    return 2;
}

static void DrawHeader() {
    RectV(0, 0, 640, 68, kIvT, kIvB);
    Rect(0, 60, 640, 1, kIvBd);
    Stripes(0, 63, 640, 5);
    Text(22, 17, 28, 0x111111ff, "ASTRO ARCADE");
    char b[64];
    snprintf(b, sizeof b, "%d / %d", g_installedCount, kNumGames);
    Panel(506, 12, 116, 42, kDk, 0x232c40ff, 0x232c40ff, 6);
    TextC(564, 16, 9, 0x8f9bb3ff, "INSTALLED");
    TextC(564, 29, 18, kGreen, b);
}

static void DrawTabs() {
    static const char *names[4] = {"ALL", "CPS1", "CPS2", "FAV"};
    // the list's ivory panel
    Panel(15, 78, 274, 324, kIvT, kIvM, kIvBd, 10);
    WPill(23, 86, 20, 22, Psx() ? "L1" : g_device == 3 ? "C" : "L", 0xffffffff, kDk, 11);
    WPill(261, 86, 20, 22, Psx() ? "R1" : g_device == 3 ? "F" : "R", 0xffffffff, kDk, 11);
    float x = 46;
    for (int i = 0; i < 4; i++) {
        const bool on = i == g_tab;
        Panel(x, 86, 50, 22, on ? kDk : 0xe5dfd2ff, on ? kDk : 0xe5dfd2ff, on ? kDk : 0xbfb7a7ff, 5);
        TextC(x + 25, 91, 11, on ? 0xffffffff : 0x485060ff, names[i]);
        x += 53;
    }
    Rect(23, 113, 258, 2, 0xd5cebfff);
    char b[24];
    snprintf(b, sizeof b, "%02d/%02d", g_list.empty() ? 0 : g_sel + 1, (int)g_list.size());
    TextR(281, 386, 10, 0x6b7385ff, b);
}

static void DrawList() {
    const float x = 23, y0 = 119, w = 250, rh = 37;
    if (g_list.empty()) {
        TextC(x + w / 2, y0 + 60, 13, 0x485060ff, "NO FAVOURITES YET");
        TextC(x + w / 2, y0 + 80, 11, 0x6b7385ff, "PRESS Y ON A GAME");
        return;
    }
    for (int r = 0; r < 7; r++) {
        const int k = g_top + r;
        if (k >= (int)g_list.size()) break;
        const int gi = g_list[k];
        const Game &g = kGames[gi];
        const bool on = k == g_sel;
        const float y = y0 + r * rh;
        if (on) Panel(x, y, w, rh - 3, 0x121826ff, 0x1d273dff, kGreen, 6);
        else Panel(x, y, w, rh - 3, 0xfaf7efff, 0xefeadfff, 0xd5cebfff, 6);
        if (on) Text(x + 6, y + 8, 12, kGreen, ">");
        const Col nameC = !g_inst[gi] ? (on ? 0x8f9bb3ff : 0x9a9486ff) : on ? 0xffffffff : 0x1e2433ff;
        Text(x + 18, y + 4, 13, nameC, Fit(g.name, 13, w - 88).c_str());
        char sub[64];
        snprintf(sub, sizeof sub, "%s  %s", g.year ? std::to_string(g.year).c_str() : "----", g.genre);
        Text(x + 18, y + 19, 9, on ? 0x93c5fdff : 0x6b7385ff, Fit(sub, 9, w - 88).c_str());
        const char *sys = g.cps == 1 ? "CPS1" : "CPS2";
        const float pw = PillW(sys, 9);
        Col pf, pt;
        if (g.cps == 1) { pf = on ? kBlue : 0xd8effaff; pt = on ? 0xffffffff : 0x005b87ff; }
        else { pf = on ? kGreen : 0xd6f5e6ff; pt = on ? 0x071710ff : 0x00663bff; }
        Pill(x + w - pw - 6, y + 4, sys, pf, pt, 9);
        if (g_fav[gi]) Text(x + w - pw - 20, y + 5, 14, kYel, "*");
        Rect(x + w - 14, y + 21, 7, 7, g_inst[gi] ? kGreen : (on ? 0x475569ff : 0xc5bdaeff));
    }
    if ((int)g_list.size() > 7) {
        const float th = rh * 7 * 7.0f / g_list.size();
        const float ty = y0 + (rh * 7 - th) * g_top / (g_list.size() - 7);
        Rect(x + w + 3, ty, 4, th, 0x9f9787ff);
    }
}

static void DrawScreenBox(int gi) {
    const float x = 304, y = 82, w = 317, h = 162;
    const Col *ac = Accent(gi);
    Panel(x - 4, y - 4, w + 8, h + 8, 0x161e31ff, 0x090d16ff, 0x232c40ff, 10);
    Rect(x, y, w, h, 0x000000ff);
    if (g_shots > 0) {
        const int phase = (g_frame / 200) % g_shots;
        const int into = g_frame % 200;
        ImageFit(g_shot[phase], x, y, w, h);
        if (g_shots > 1 && into > 170) ImageFit(g_shot[(phase + 1) % g_shots], x, y, w, h, (into - 170) * 255 / 30);
    } else {
        RectV(x, y, w, h, Mix(0x000000ff, ac[0], 50), Mix(0x000000ff, ac[1], 40));
        TextC(x + w / 2, y + h / 2 - 20, 22, 0xffffffdd, Fit(kGames[gi].name, 22, w - 20).c_str());
        char b[96];
        snprintf(b, sizeof b, "ADD ART: sd:/cps2/art/%s/", kGames[gi].id);
        TextC(x + w / 2, y + h / 2 + 10, 10, 0xffffff99, b);
    }
    if (g_logo.buf) {
        const float s = std::min(130.0f / g_logo.w, 50.0f / g_logo.h);
        Rect(x, y + h - g_logo.h * s - 8, g_logo.w * s + 16, g_logo.h * s + 8, 0x00000099);
        Image(g_logo, x + 8, y + h - g_logo.h * s - 4, g_logo.w * s, g_logo.h * s);
    }
    const Game &g = kGames[gi];
    Pill(x + 6, y + 6, g.cps == 1 ? "CPS-1" : "CPS-2", 0x000000b0, kGreen, 10);
    char b[48];
    snprintf(b, sizeof b, "%s  %sP", g.year ? std::to_string(g.year).c_str() : "----", g.players);
    const float bw = PillW(b, 10);
    Pill(x + w - bw - 6, y + 6, b, 0x000000b0, 0xf9a8d4ff, 10);
    if (!g_inst[gi]) Pill(x + w - 98, y + h - 24, "NOT INSTALLED", 0xb91c1cff, 0xffffffff, 10);
}

static void Dot(float x, float y, const char *s, Col c, Col t) {
    Panel(x, y, 24, 24, c, c, 0xffffffff, 10);
    TextC(x + 12, y + 7, 9, t, s);
}
static void DrawCard(int gi) {
    const float x = 300, y = 254, w = 325, h = 148;
    const Game &g = kGames[gi];
    Panel(x, y, w, h, 0xfcfaf5ff, 0xefe9dcff, kIvBd, 8);
    Text(x + 12, y + 9, 13, 0x111111ff, Fit(g.name, 13, w - 130).c_str());
    WPill(x + w - 108, y + 7, 98, 18, "INST. CARD", kRose, 0xffffffff, 9);
    Rect(x + 10, y + 29, w - 20, 2, kDk);
    char b[48];
    snprintf(b, sizeof b, "%s  *  CPS%d  *  %sP", g.year ? std::to_string(g.year).c_str() : "----", g.cps, g.players);
    Text(x + 12, y + 35, 9, 0x525b6eff, b);
    // the button diagram
    const int nb = Buttons(g);
    const float dx = x + 10, dy = y + 54;
    Panel(dx, dy, nb == 6 ? 100 : 78, nb == 6 ? 66 : 66, 0xe2dacbff, 0xd9d0bfff, 0xbfb6a4ff, 6);
    if (nb == 6) {
        Dot(dx + 8, dy + 8, "LP", kGreen, 0x051b11ff); Dot(dx + 38, dy + 8, "MP", kGreen, 0x051b11ff); Dot(dx + 68, dy + 8, "HP", kGreen, 0x051b11ff);
        Dot(dx + 8, dy + 34, "LK", kRose, 0xffffffff); Dot(dx + 38, dy + 34, "MK", kRose, 0xffffffff); Dot(dx + 68, dy + 34, "HK", kRose, 0xffffffff);
    } else if (nb == 4) {
        Dot(dx + 10, dy + 8, "A", kGreen, 0x051b11ff); Dot(dx + 42, dy + 8, "W", kBlue, 0xffffffff);
        Dot(dx + 10, dy + 34, "B", kYel, 0x1f1600ff); Dot(dx + 42, dy + 34, "S", kRose, 0xffffffff);
    } else if (nb == 3) {
        Dot(dx + 4, dy + 21, "P", kGreen, 0x051b11ff); Dot(dx + 28, dy + 21, "K", kRose, 0xffffffff); Dot(dx + 52, dy + 21, "S", kYel, 0x1f1600ff);
    } else {
        Dot(dx + 10, dy + 21, "1", kGreen, 0x051b11ff); Dot(dx + 42, dy + 21, "2", kRose, 0xffffffff);
    }
    // the signature moves
    const float mx = nb == 6 ? x + 118 : x + 96;
    const float mw = x + w - 10 - mx;
    for (int i = 0; i < g.nmoves && i < 4; i++) {
        const float my = y + 54 + i * 21;
        Panel(mx, my, mw, 19, 0xf8f5ecff, 0xf3efe4ff, 0xd4ccbcff, 4);
        Text(mx + 6, my + 4, 10, 0x1e2433ff, Fit(g.moves[i].name, 10, mw * 0.5f).c_str());
        TextR(mx + mw - 6, my + 5, 9, 0xb81d5bff, Fit(g.moves[i].input, 9, mw * 0.5f - 8).c_str());
    }
    if (!g.nmoves) Text(mx + 6, y + 70, 10, 0x6b7385ff, H("Press {x} for the game's details"));
}

static void PromptPill(float &x, float y, const char *btn, const char *what, Col fill, Col text) {
    const float pw = WPillW(btn, 11) < 26 ? 26 : WPillW(btn, 11);
    WPill(x, y, pw, 20, btn, fill, text, 11);
    x += pw + 5;
    Text(x, y + 4, 11, 0x252c3dff, what);
    x += TextW(what, 11) + 14;
}
static void DrawFooter() {
    RectV(0, 408, 640, 72, kIvM, kIvB);
    Rect(0, 408, 640, 2, kIvBd);
    float x = 18;
    const float y = 424;
    if (g_device == 2) {
        PromptPill(x, y, "A/2", "START", kGreen, 0x041c11ff);
        PromptPill(x, y, "1", "MOVES", kRose, 0xffffffff);
        PromptPill(x, y, "+", "TAB", 0xffffffff, kDk);
        PromptPill(x, y, "-", "OPTIONS", 0xffffffff, kDk);
    } else if (Psx()) {
        PromptPill(x, y, "CIRCLE", "START", kGreen, 0x041c11ff);
        PromptPill(x, y, "SQUARE", "MOVES", kRose, 0xffffffff);
        PromptPill(x, y, "TRIANGLE", "FAV", 0xffffffff, kDk);
        PromptPill(x, y, "L1/R1", "TAB", 0xffffffff, kDk);
        PromptPill(x, y, "SELECT", "OPTIONS", 0xffffffff, kDk);
    } else if (g_device == 3) {
        PromptPill(x, y, "E", "START", kGreen, 0x041c11ff);
        PromptPill(x, y, "A", "MOVES", kRose, 0xffffffff);
        PromptPill(x, y, "B", "FAV", 0xffffffff, kDk);
        PromptPill(x, y, "C/F", "TAB", 0xffffffff, kDk);
        PromptPill(x, y, "CREDIT", "OPTIONS", 0xffffffff, kDk);
    } else {
        PromptPill(x, y, "A", "START", kGreen, 0x041c11ff);
        PromptPill(x, y, "X", "MOVES", kRose, 0xffffffff);
        PromptPill(x, y, "Y", "FAV", 0xffffffff, kDk);
        PromptPill(x, y, "L/R", "TAB", 0xffffffff, kDk);
        PromptPill(x, y, g_device == 1 ? "-" : "Z", "OPTIONS", 0xffffffff, kDk);
    }
    const char *vm = g_video == 0 ? "480i" : g_video == 1 ? "240p" : "480p";
    WPill(576, y, 48, 20, vm, 0xffffffff, 0x00663bff, 11);
}

static void DrawMoves(int gi) {
    const Game &g = kGames[gi];
    Rect(0, 0, 640, 480, 0x000000c8);
    Panel(110, 84, 420, 300, 0x0f172aff, 0x0b1020ff, kPink, 8);
    Pill(124, 96, g.cps == 1 ? "CPS-1 HARDWARE" : "CPS-2 HARDWARE", 0x500724ff, 0xf9a8d4ff, 10);
    char b[96];
    snprintf(b, sizeof b, "%s  (%s)", g.name, g.year ? std::to_string(g.year).c_str() : "----");
    Text(124, 116, 18, 0xffffffff, Fit(b, 18, 392).c_str());
    Text(124, 140, 10, 0x94a3b8ff, g.cps == 1 ? "68000  *  YM2151 + OKI MSM6295" : "68000 @ 16MHz  *  Z80 + QSound");
    float y = Wrap(124, 160, 392, 12, 16, 0xcbd5e1ff, g.desc, 4) + 6;
    Text(124, y, 11, kMint, "SIGNATURE COMMANDS");
    y += 20;
    for (int i = 0; i < g.nmoves; i++) {
        Rect(124, y - 2, 392, 20, i % 2 ? 0x111827ff : 0x0b1220ff);
        Text(130, y + 1, 12, 0xe2e8f0ff, Fit(g.moves[i].name, 12, 200).c_str());
        TextR(510, y + 1, 11, kMint, Fit(g.moves[i].input, 11, 170).c_str());
        y += 22;
    }
    TextC(320, 362, 10, 0x64748bff, H("{b}: BACK"));
}

static int g_rot; // the open game's screen: 0 normal, 1 rotated right, 2 rotated left (sd:/cps2/<rom set>.rot)
static const char *kRotNames[3] = {"NORMAL", "ROTATE RIGHT", "ROTATE LEFT"};
static void LoadRot(const Game &g) {
    char path[128];
    snprintf(path, sizeof path, HOME "/%s.rot", g.romset);
    int v;
    g_rot = 0;
    if (FILE *f = fopen(path, "r")) {
        if (fscanf(f, "%d", &v) == 1 && v >= 0 && v <= 2) g_rot = v;
        fclose(f);
    }
}
static void SaveRot(const Game &g) {
    char path[128];
    snprintf(path, sizeof path, HOME "/%s.rot", g.romset);
    if (FILE *f = fopen(path, "w")) {
        fprintf(f, "%d\n", g_rot);
        fclose(f);
    }
}

// the USB devices the Wii sees (a pad on the Wii's USB port): listed when the settings open, and written to the log
static char g_usbInfo[120] = "USB: NOT SCANNED";
static usb_device_entry g_usbList[8] ATTRIBUTE_ALIGN(32);
static int g_usbCnt;
static void ScanUsb() {
    if (astropad::g_started) { snprintf(g_usbInfo, sizeof g_usbInfo, "USB: %s: %s", astropad::g_kind == 5 ? "PS1/PS2 ADAPTER" : astropad::g_kind ? "USB PAD" : "ASTRO CITY PAD", astropad::g_status); return; }
    static bool done;
    if (done) return; // once per run: scanning again (and closing USB) crashed the launcher
    done = true;
    g_usbInfo[0] = 0;
    u8 cnt = 0;
    if (USB_Initialize() < 0) {
        snprintf(g_usbInfo, sizeof g_usbInfo, "USB: NOT AVAILABLE");
        Log(g_usbInfo);
        return;
    }
    memset(g_usbList, 0, sizeof g_usbList);
    const s32 r = USB_GetDeviceList(g_usbList, 8, 0, &cnt);
    char b[160];
    snprintf(b, sizeof b, "USB scan: result %d, %d device(s)", (int)r, (int)cnt);
    Log(b);
    g_usbCnt = cnt;
    snprintf(g_usbInfo, sizeof g_usbInfo, "USB: %d DEVICE(S)", (int)cnt);
    for (int i = 0; i < cnt && i < 8; i++) {
        snprintf(b, sizeof b, "USB device %d: vid %04X pid %04X", i, g_usbList[i].vid, g_usbList[i].pid);
        Log(b);
        char t[24];
        snprintf(t, sizeof t, "  %04X:%04X", g_usbList[i].vid, g_usbList[i].pid);
        if (strlen(g_usbInfo) + strlen(t) < sizeof g_usbInfo) strcat(g_usbInfo, t);
    }
}
// player assignment: which controller is player 1..4 (sd:/cps2/players.cfg: "p1 = gc0", "p2 = cl1", "p3 = none"); the games read it
struct Slot { int kind, idx; }; // kind 0 none, 1 GameCube pad (port idx), 2 Classic Controller (Wii Remote slot idx), 3 Astro City pad
static Slot g_slot[4];
static void LoadAssign() {
    for (auto &x : g_slot) x = {0, 0};
    if (FILE *f = fopen(HOME "/players.cfg", "r")) {
        char line[64];
        while (fgets(line, sizeof line, f)) {
            int n = 0, idx = 0;
            char kind[8] = {};
            if (sscanf(line, "p%d = %2s%d", &n, kind, &idx) == 3 && n >= 1 && n <= 4) {
                if (!strcmp(kind, "gc")) g_slot[n - 1] = {1, idx};
                if (!strcmp(kind, "cl")) g_slot[n - 1] = {2, idx};
                if (!strcmp(kind, "as")) g_slot[n - 1] = {3, 0};
            }
        }
        fclose(f);
    }
}
static void SaveAssign() {
    bool any = false;
    for (auto &x : g_slot) any |= x.kind != 0;
    if (!any) { remove(HOME "/players.cfg"); return; } // nothing assigned: the games use their default order
    if (FILE *f = fopen(HOME "/players.cfg", "w")) {
        for (int i = 0; i < 4; i++) {
            if (g_slot[i].kind == 1) fprintf(f, "p%d = gc%d\n", i + 1, g_slot[i].idx);
            else if (g_slot[i].kind == 2) fprintf(f, "p%d = cl%d\n", i + 1, g_slot[i].idx);
            else if (g_slot[i].kind == 3) fprintf(f, "p%d = as0\n", i + 1);
            else fprintf(f, "p%d = none\n", i + 1);
        }
        fclose(f);
    }
}
static bool Assigned(int kind, int idx) {
    for (auto &x : g_slot) if (x.kind == kind && x.idx == idx) return true;
    return false;
}
// L+R (ZL+ZR on a Classic Controller) on a controller not yet assigned takes the next free player slot
static void AssignStep() {
    int next = -1;
    for (int i = 0; i < 4; i++) if (!g_slot[i].kind) { next = i; break; }
    if (next < 0) return;
    if ((astropad::Bits() & (astropad::kB6 | astropad::kB3)) == (astropad::kB6 | astropad::kB3) && !Assigned(3, 0)) { g_slot[next] = {3, 0}; Sfx(5); return; }
    for (int c = 0; c < 4; c++) {
        if (PAD_ButtonsHeld(c) & PAD_TRIGGER_L && PAD_ButtonsHeld(c) & PAD_TRIGGER_R && !Assigned(1, c)) { g_slot[next] = {1, c}; Sfx(5); return; }
        u32 type;
        if (WPAD_Probe(c, &type) == WPAD_ERR_NONE && type == WPAD_EXP_CLASSIC) {
            const u32 w = WPAD_ButtonsHeld(c);
            if ((w & (WPAD_CLASSIC_BUTTON_FULL_L | WPAD_CLASSIC_BUTTON_ZL)) && (w & (WPAD_CLASSIC_BUTTON_FULL_R | WPAD_CLASSIC_BUTTON_ZR)) && !Assigned(2, c)) { g_slot[next] = {2, c}; Sfx(5); return; }
        }
    }
}
static void DrawAssign() {
    Rect(0, 0, 640, 480, 0x000000e0);
    Panel(90, 70, 460, 340, kIvT, kIvM, kIvBd, 10);
    Text(106, 82, 16, kDk, "CONTROLLER ORDER");
    Text(106, 104, 10, 0x555e70ff, "PRESS L+R (ZL+ZR CLASSIC, BUTTONS C+F ASTRO PAD) ON EACH CONTROLLER, PLAYER 1 FIRST");
    int next = -1;
    for (int i = 0; i < 4; i++) if (!g_slot[i].kind) { next = i; break; }
    for (int i = 0; i < 4; i++) {
        const float y = 130 + i * 50;
        const bool on = i == next;
        Panel(106, y, 428, 42, on ? 0x121826ff : 0xfaf7efff, on ? 0x1d273dff : 0xefeadfff, on ? kGreen : 0xd5cebfff, 8);
        char b[32];
        snprintf(b, sizeof b, "PLAYER %d", i + 1);
        Text(122, y + 13, 15, on ? 0xffffffff : kDk, b);
        const char *v;
        char t[40];
        if (g_slot[i].kind == 1) { snprintf(t, sizeof t, "GAMECUBE PAD %d", g_slot[i].idx + 1); v = t; }
        else if (g_slot[i].kind == 2) { snprintf(t, sizeof t, "CLASSIC CONTROLLER %d", g_slot[i].idx + 1); v = t; }
        else if (g_slot[i].kind == 3) { snprintf(t, sizeof t, astropad::g_kind == 5 ? "PS1/PS2 PAD" : astropad::g_kind ? "USB PAD" : "ASTRO CITY PAD"); v = t; }
        else v = on ? "PRESS L+R..." : "EMPTY";
        TextR(520, y + 14, 13, g_slot[i].kind ? (on ? kMint : 0x00663bff) : (on ? kAmber : 0x6b7385ff), v);
    }
    Text(106, 342, 10, 0x555e70ff, "NOTHING ASSIGNED: THE GAMES USE THE DEFAULT ORDER (CLASSIC FIRST, THEN GAMECUBE).");
    Text(106, 386, 10, 0x555e70ff, H("{y}: CLEAR ALL    {x}: PAD TEST    {a} / {b}: SAVE AND BACK"));
}
// the Astro City pad (USB 0CA3:0027): see astropad.h
static char g_padMsg[80] = "NOT OPENED";
static void PadOpen() {}
static void PadPoll() {
    if (!astropad::g_found) snprintf(g_padMsg, sizeof g_padMsg, "PAD NOT FOUND (PLUG IT IN BEFORE STARTING)");
    else snprintf(g_padMsg, sizeof g_padMsg, "PAD OPEN: %d REPORTS", (int)astropad::g_reports);
}
static void DrawPadTest() {
    Rect(0, 0, 640, 480, 0x000000e0);
    Panel(90, 70, 460, 340, kIvT, kIvM, kIvBd, 10);
    Text(106, 82, 16, kDk, "PAD TEST");
    Text(106, 104, 10, 0x555e70ff, "ASTRO CITY PAD (USB 0CA3:0027). PRESS BUTTONS TO SEE THEM.");
    Text(106, 130, 12, 0x252c3dff, g_padMsg);
    char b[100], t[8];
    strcpy(b, "REPORT:");
    for (int i = 0; i < 8; i++) { snprintf(t, sizeof t, " %02X", astropad::g_raw[i]); strcat(b, t); }
    Text(106, 160, 16, kDk, b);
    const unsigned v = astropad::Bits();
    snprintf(b, sizeof b, "%s%s%s%s  %s%s%s%s%s%s  %s%s", v & astropad::kUp ? "UP " : "", v & astropad::kDown ? "DOWN " : "", v & astropad::kLeft ? "LEFT " : "", v & astropad::kRight ? "RIGHT " : "",
             astropad::g_kind == 5 ? (v & astropad::kB4 ? "SQ " : "") : v & astropad::kB4 ? "A " : "", astropad::g_kind == 5 ? (v & astropad::kB5 ? "TRI " : "") : v & astropad::kB5 ? "B " : "", astropad::g_kind == 5 ? (v & astropad::kB6 ? "L1 " : "") : v & astropad::kB6 ? "C " : "",
             astropad::g_kind == 5 ? (v & astropad::kB1 ? "X " : "") : v & astropad::kB1 ? "D " : "", astropad::g_kind == 5 ? (v & astropad::kB2 ? "O " : "") : v & astropad::kB2 ? "E " : "", astropad::g_kind == 5 ? (v & astropad::kB3 ? "R1 " : "") : v & astropad::kB3 ? "F " : "",
             v & astropad::kStart ? "START " : "", v & astropad::kCoin ? (astropad::g_kind == 5 ? "SELECT" : "CREDIT") : "");
    Text(106, 200, 16, 0x00663bff, b);
    Text(106, 386, 10, 0x555e70ff, H("{b}: BACK"));
}
static int g_testSel;
static bool g_dipEdit;
static u8 g_dip[3];
static int g_dipRow, g_dipCol;

static void DrawAlign() {
    const Col edge = 0xfde047ff, dim = 0x64748bff;
    Rect(0, 0, 640, 480, 0x000000ff);
    for (int i = 0; i < 640; i += 40) Rect(i, 0, i % 160 ? 2 : 3, 480, i % 160 ? 0x6b7280ff : 0xd1d5dbff); // (a grid of squares, the bigger ones brighter)
    for (int i = 0; i < 480; i += 40) Rect(0, i, 640, i % 160 ? 2 : 3, i % 160 ? 0x6b7280ff : 0xd1d5dbff);
    Rect(0, 0, 640, 4, edge); Rect(0, 476, 640, 4, edge);
    Rect(0, 0, 4, 480, edge); Rect(636, 0, 4, 480, edge);
    Rect(300, 239, 40, 2, dim); Rect(319, 220, 2, 40, dim);
    TextC(320, 150, 20, 0xffffffff, "SCREEN ALIGNMENT");
    TextC(320, 184, 12, 0x93c5fdff, "MOVE THE PICTURE UNTIL THE YELLOW BORDER SITS ON THE EDGE OF YOUR SCREEN");
    char b[48];
    snprintf(b, sizeof b, "ACROSS %+d     DOWN %+d", g_ax, g_ay);
    TextC(320, 280, 16, kAmber, b);
    TextC(320, 316, 11, 0x94a3b8ff, H("D-PAD: MOVE     {y}: RESET     {a} OR {b}: DONE"));
}

static int g_vidSel;
static void DrawTest(int gi) {
    Rect(0, 0, 640, 480, 0x000000d8);
    Panel(90, 70, 460, 340, 0x070d24ff, 0x050814ff, 0x3b82f6ff, 8);
    Text(106, 82, 16, 0x67e8f9ff, "CAPCOM SYSTEM TEST / SETTINGS");
    Text(106, 104, 10, 0x93c5fdff, "SAVED TO sd:/cps2");
    static const char *items[8] = {"VIDEO", "GAME SETTINGS", "SCREEN (THIS GAME)", "ARCADE MENU (THIS GAME)", "CONTROLLER ORDER", "MENU MUSIC", "UI SOUNDS", "SAVE & EXIT"};
    const char *vals[8] = {g_video == 0 ? "480i" : g_video == 1 ? "240p CRT" : "480p", "EDIT...", kRotNames[g_rot], "OPEN...", "SET UP...", g_music ? "ON" : "OFF", g_sfx ? "ON" : "OFF", ""};
    for (int i = 0; i < 8; i++) {
        const float y = 116 + i * 29;
        const bool on = i == g_testSel;
        Panel(106, y, 428, 26, on ? 0x1e3a8aff : 0x0b1230ff, on ? 0x172554ff : 0x0b1230ff, on ? kCyan : 0x1e3a8aff, 5);
        char b[48];
        snprintf(b, sizeof b, "%d. %s", i + 1, items[i]);
        Text(118, y + 6, 13, 0x67e8f9ff, b);
        if (i < 7) {
            if (on && (i == 2 || i == 5 || i == 6)) Text(346, y + 9, 13, 0x93c5fdff, "<");
            TextC(450, y + 9, 13, kAmber, vals[i]);
            if (on && (i == 2 || i == 5 || i == 6)) Text(536, y + 9, 13, 0x93c5fdff, ">");
        }
    }
    char b[96];
    snprintf(b, sizeof b, "OPTIONS FOR: %s", kGames[gi].name);
    Text(106, 354, 10, 0x93c5fdff, Fit(b, 10, 420).c_str());
    Text(106, 368, 10, 0x64748bff, "VIDEO, MUSIC, SOUNDS: ALL GAMES. SCREEN AND ARCADE MENU: THIS GAME.");
    Text(106, 398, 9, 0x94a3b8ff, g_usbInfo);
    Text(106, 386, 10, 0x64748bff, H("UP/DOWN: ITEM    LEFT/RIGHT: CHANGE    {a}: SELECT    {b}: BACK"));
}
static void DrawVideo() {
    Rect(0, 0, 640, 480, 0x000000d8);
    Panel(90, 70, 460, 340, 0x070d24ff, 0x050814ff, 0x3b82f6ff, 8);
    Text(106, 82, 16, 0x67e8f9ff, "VIDEO");
    Text(106, 104, 10, 0x93c5fdff, "SAVED TO sd:/cps2/cps2.cfg: ALL GAMES AND THIS FRONT END");
    static const char *items[5] = {"VIDEO OUTPUT", "PICTURE SCALING", "DEFLICKER (480i ONLY)", "SCREEN ALIGNMENT", "BACK"};
    static char alignTxt[24];
    snprintf(alignTxt, sizeof alignTxt, "X%+d  Y%+d", g_ax, g_ay);
    const char *vals[5] = {g_video == 0 ? "480i" : g_video == 1 ? "240p CRT" : "480p", g_sharp ? "SHARP PIXELS" : "SMOOTH", g_defl ? "ON" : "OFF", alignTxt, ""};
    for (int i = 0; i < 5; i++) {
        const float y = 116 + i * 29;
        const bool on = i == g_vidSel;
        Panel(106, y, 428, 26, on ? 0x1e3a8aff : 0x0b1230ff, on ? 0x172554ff : 0x0b1230ff, on ? kCyan : 0x1e3a8aff, 5);
        char b[48];
        snprintf(b, sizeof b, "%d. %s", i + 1, items[i]);
        Text(118, y + 6, 13, 0x67e8f9ff, b);
        if (i < 4) {
            if (on && i < 3) Text(346, y + 9, 13, 0x93c5fdff, "<");
            TextC(450, y + 9, 13, kAmber, vals[i]);
            if (on && i < 3) Text(536, y + 9, 13, 0x93c5fdff, ">");
        }
    }
    Text(106, 276, 10, 0x64748bff, "240P CRT: NO FLICKER, SO DEFLICKER DOES NOTHING THERE. 480I: DEFLICKER SOFTENS THIN LINES.");
    Text(106, 292, 10, 0x64748bff, "SCREEN ALIGNMENT: MOVE THE PICTURE UP, DOWN, LEFT OR RIGHT TO FIT YOUR CRT.");
    Text(106, 386, 10, 0x64748bff, H("UP/DOWN: ITEM    LEFT/RIGHT: CHANGE    {a}: SELECT    {b}: BACK"));
}

// ---- the game's options (its DIP switches, by name) and presets
static int NCh(const Opt &o) { int n = 0; while (n < 8 && o.ch[n].label) n++; return n; }
static int OptVal(const Opt &o, const u8 *dip) { return (dip[o.bank] >> o.lo) & ((1 << (o.hi - o.lo + 1)) - 1); }
static void SetOpt(const Opt &o, u8 *dip, int v) {
    const int m = ((1 << (o.hi - o.lo + 1)) - 1) << o.lo;
    dip[o.bank] = (u8)((dip[o.bank] & ~m) | ((v << o.lo) & m));
}
static int OptIdx(const Opt &o, const u8 *dip) {
    const int v = OptVal(o, dip);
    for (int i = 0; i < NCh(o); i++)
        if (o.ch[i].value == v) return i;
    return -1;
}
static bool Has(const char *s, const char *t) {
    for (; *s; s++) {
        const char *a = s, *b = t;
        while (*a && *b && (*a | 32) == (*b | 32)) a++, b++;
        if (!*b) return true;
    }
    return false;
}
static int FindCh(const Opt &o, const char *a, const char *b = nullptr) {
    for (int i = 0; i < NCh(o); i++)
        if (Has(o.ch[i].label, a)) return i;
    if (b)
        for (int i = 0; i < NCh(o); i++)
            if (Has(o.ch[i].label, b)) return i;
    return -1;
}
static int MostLives(const Opt &o) {
    int best = 0;
    for (int i = 0; i < NCh(o); i++)
        if (atoi(o.ch[i].label) > atoi(o.ch[best].label)) best = i;
    return best;
}
static const char *kPresets[4] = {"STANDARD", "EASY", "MORE LIVES", "HARD"};
static void ApplyPreset(const Game &g, u8 *dip, int p) {
    memcpy(dip, g.dip, 3);
    for (int i = 0; i < g.nopts; i++) {
        const Opt &o = g.opts[i];
        int c = -1;
        if (p == 1 || p == 3) {
            if (Has(o.id, "difficulty")) c = p == 1 ? FindCh(o, "easiest", "easy") : FindCh(o, "hardest", "hard");
        }
        if (p == 1 || p == 2) {
            if (Has(o.id, "lives")) c = MostLives(o);
            if (Has(o.id, "continue")) c = FindCh(o, "yes");
        }
        if (c >= 0) SetOpt(o, dip, o.ch[c].value);
    }
}
static int g_preset;
// cheats (RetroArch's FBNeo cheat files): the ones switched on are written to sd:/cps2/<rom set>.cheats as "index address value" lines
static unsigned g_cheatOn;
static const CheatSet *CheatsOf(int gi) {
    for (int i = 0; i < kNumCheatSets; i++)
        if (!strcmp(kCheats[i].game, kGames[gi].id)) return &kCheats[i];
    return nullptr;
}
static void LoadCheats(int gi) {
    char path[128];
    snprintf(path, sizeof path, HOME "/%s.cheats", kGames[gi].romset);
    g_cheatOn = 0;
    if (FILE *f = fopen(path, "r")) {
        unsigned i, a, v;
        while (fscanf(f, "%u %u %u", &i, &a, &v) == 3)
            if (i < 16) g_cheatOn |= 1u << i;
        fclose(f);
    }
}
static void SaveCheats(int gi) {
    const CheatSet *cs = CheatsOf(gi);
    char path[128];
    snprintf(path, sizeof path, HOME "/%s.cheats", kGames[gi].romset);
    if (FILE *f = fopen(path, "w")) {
        if (cs)
            for (int i = 0; i < cs->n; i++)
                if (g_cheatOn & (1u << i)) fprintf(f, "%d %u %u\n", i, cs->c[i].addr, (unsigned)cs->c[i].value);
        fclose(f);
    }
}
static int g_dipTop;
static int DipRows(int gi) {
    const CheatSet *cs = CheatsOf(gi);
    return (kGames[gi].nopts ? kGames[gi].nopts + 1 : 0) + (cs ? cs->n : 0);
}

static void DrawDip(int gi) {
    const Game &g = kGames[gi];
    Rect(0, 0, 640, 480, 0x000000e0);
    Panel(90, 60, 460, 360, kIvT, kIvM, kIvBd, 10);
    Text(106, 72, 16, kDk, "GAME SETTINGS");
    Text(106, 94, 11, 0x555e70ff, Fit(g.name, 11, 420).c_str());
    const CheatSet *cs = CheatsOf(gi);
    const int ndip = g.nopts ? g.nopts + 1 : 0, total = DipRows(gi);
    if (!total) {
        Wrap(106, 150, 420, 13, 18, 0x252c3dff, "This game has no adjustable settings yet. It runs with its standard arcade settings.");
        TextC(320, 390, 10, 0x555e70ff, H("{b}: BACK"));
        return;
    }
    if (g_dipRow < g_dipTop) g_dipTop = g_dipRow;
    if (g_dipRow >= g_dipTop + 7) g_dipTop = g_dipRow - 6;
    for (int k = 0; k < 7 && g_dipTop + k < total; k++) {
        const int r = g_dipTop + k;
        const float y = 114 + k * 38;
        const bool on = r == g_dipRow;
        Panel(106, y, 428, 34, on ? 0x121826ff : 0xfaf7efff, on ? 0x1d273dff : 0xefeadfff, on ? kGreen : 0xd5cebfff, 6);
        const bool cheat = r >= ndip;
        const char *name, *val;
        if (cheat) {
            const int ci = r - ndip;
            name = cs->c[ci].name;
            val = (g_cheatOn >> ci) & 1 ? "ON" : "OFF";
        } else if (r == 0) {
            name = "PRESET";
            val = kPresets[g_preset];
        } else {
            name = g.opts[r - 1].title;
            const int i = OptIdx(g.opts[r - 1], g_dip);
            val = i >= 0 ? g.opts[r - 1].ch[i].label : "CUSTOM";
        }
        Text(118, y + 10, 13, on ? 0xffffffff : kDk, Fit(name, 13, 250).c_str());
        if (on) {
            Text(396, y + 10, 13, kGreen, "<");
            Text(516, y + 10, 13, kGreen, ">");
        }
        const bool isOn = cheat && ((g_cheatOn >> (r - ndip)) & 1);
        Col vc = cheat ? (isOn ? (on ? kMint : 0x00663bff) : (on ? 0x94a3b8ff : 0x6b7385ff)) : r == 0 ? (on ? kMint : 0x00663bff) : (on ? kAmber : 0x9a5b00ff);
        TextC(460, y + 10, 13, vc, Fit(val, 13, 100).c_str());
    }
    if (total > 7) {
        const float th = 266.0f * 7 / total, ty = 114 + (266.0f - th) * g_dipTop / (total - 7);
        Rect(538, ty, 4, th, 0x9f9787ff);
    }
    Text(106, 392, 10, 0x555e70ff, H("UP/DOWN: SETTING   LEFT/RIGHT: CHANGE   {b}: SAVE AND BACK"));
}

static void DrawBackground() {
    RectV(0, 0, 640, 480, 0x0b0f1aff, 0x070a10ff);
}

static void EndFrame() {
    GX_DrawDone();
    g_fb ^= 1;
    GX_CopyDisp(g_xfb[g_fb], GX_TRUE);
    GX_Flush();
    VIDEO_SetNextFramebuffer(g_xfb[g_fb]);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    g_frame++;
}

static void Loading(const char *name) {
    DrawBackground();
    TextC(320, 200, 26, 0xffffffff, "LOADING");
    TextC(320, 240, 16, kMint, Fit(name, 16, 560).c_str());
    EndFrame();
    EndFrame();
}

static void Stage(u32 color) {
    static GXRModeObj *m;
    static void *x;
    if (!m) {
        VIDEO_Init();
        m = VIDEO_GetPreferredMode(nullptr);
        x = SYS_AllocateFramebuffer(m);
        VIDEO_Configure(m);
        VIDEO_SetNextFramebuffer(x);
        VIDEO_SetBlack(FALSE);
    }
    VIDEO_ClearFrameBuffer(m, x, color);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    VIDEO_WaitVSync();
}
int main() {
    const int iosWas = IOS_GetVersion(); // (IOS 58 has the USB 2.0 driver: if the channel started this on another IOS, it is reloaded, before the SD card is opened)
    int iosRet = 0;
    if (iosWas != 58) iosRet = IOS_ReloadIOS(58);
    Stage(COLOR_RED);
    fatInitDefault();
    Stage(COLOR_YELLOW);
    mkdir("sd:/cps2", 0777);
    Log("---- launcher start");
    { char ib[96]; snprintf(ib, sizeof ib, "ios: started on %d, reload 58 -> %d, now %d", iosWas, iosRet, (int)IOS_GetVersion()); Log(ib); }
    CONF_Init();
    PAD_Init();
    WPAD_Init();
    Log("pads ok");
    GxInit();
    Log("gx ok");
    Stage(COLOR_BLUE);
    mkdir(HOME, 0777);
    mkdir(HOME "/games", 0777);
    mkdir(HOME "/art", 0777);
    ReadCfg();
    astropad::Start();
    { char b[96]; snprintf(b, sizeof b, "astro pad: %s", astropad::g_status); Log(b); }
    { char b[200]; snprintf(b, sizeof b, "pad endpoints: %s -> using %02X/%d reports %d", astropad::g_epInfo, astropad::g_ep, astropad::g_epSize, (int)astropad::g_reports); Log(b); }
    ApplyAlign();
    ApplyDeflicker();
    for (int i = 0; i < kNumGames; i++) {
        g_inst[i] = Installed(i);
        g_installedCount += g_inst[i];
    }
    Log("cfg ok");
    Rebuild(g_last);
    Log("list ok");
    AudioUp();
    MusicStart();
    int overlay = 0; // 0 none, 1 moves, 2 test
    bool quit = false;
    while (!quit) {
        { static bool once; if (astropad::g_found && !once) { once = true; char eb[160]; snprintf(eb, sizeof eb, "pad endpoints: %s -> using %02X/%d", astropad::g_epInfo, astropad::g_ep, astropad::g_epSize); Log(eb); } }
        { static int le; if (astropad::g_found && astropad::g_err != le) { le = astropad::g_err; char eb[96]; snprintf(eb, sizeof eb, "pad read error: %d (ok reads %d)", le, (int)astropad::g_okReads); Log(eb); } }
        {   // (calibration) every change of the pad's report goes in the log as "raw: ..."
            static unsigned char last[16]; static int n;
            if (astropad::g_found && memcmp(last, astropad::g_raw, 16) && n < 600) {
                memcpy(last, astropad::g_raw, 16); n++;
                char rb[96]; snprintf(rb, sizeof rb, "raw:"); for (int i = 0; i < 12; i++) { char t[8]; snprintf(t, sizeof t, " %02X", last[i]); strcat(rb, t); }
                Log(rb);
            }
        }
        if (astropad::Poll()) { char pb[96]; snprintf(pb, sizeof pb, "astro pad: %s", astropad::g_status); Log(pb); }
        const unsigned now = ReadPads();
        const unsigned p = Pressed(now);
        if (now & kQuit) break;
        const int gi = g_list.empty() ? -1 : g_list[g_sel];
        if (overlay == 0 && (p & kTest)) Sfx(7);
        else if (overlay == 0 && gi >= 0 && (p & kY) && g_device != 2) Sfx(9);
        else if (overlay == 0 && gi >= 0 && (p & (kA | kStartB))) Sfx(g_inst[gi] ? 8 : 4);
        else if (overlay == 2 && !g_dipEdit && ((p & (kB | kTest)) || ((p & kA) && g_testSel == 7))) Sfx(6);
        else if (p & (kUp | kDown | kLeft | kRight)) Sfx(0);
        else if (p & (kL | kR)) Sfx(3);
        else if (p & kA) Sfx(1);
        else if (p & kB) Sfx(2);
        if (overlay == 0 && gi >= 0 && g_inst[gi] && (p & (kA | kStartB))) usleep(700000);
        if (overlay == 0) {
            if ((p & kDown) && !g_list.empty()) {
                g_sel = (g_sel + 1) % (int)g_list.size();
            }
            if ((p & kUp) && !g_list.empty()) {
                g_sel = (g_sel + (int)g_list.size() - 1) % (int)g_list.size();
            }
            if (g_sel < g_top) g_top = g_sel;
            if (g_sel > g_top + 6) g_top = g_sel - 6;
            if (p & kR) {
                g_tab = (g_tab + 1) % 4;
                Rebuild();
            }
            if (p & kL) {
                g_tab = (g_tab + 3) % 4;
                Rebuild();
            }
            if ((p & kRight) && !g_list.empty()) g_sel = std::min(g_sel + 7, (int)g_list.size() - 1);
            if ((p & kLeft) && !g_list.empty()) g_sel = std::max(g_sel - 7, 0);
            if (gi >= 0 && (p & kY) && g_device != 2) {
                g_fav[gi] = !g_fav[gi];
                WriteFav(-1);
                if (g_tab == 3) Rebuild();
            }
            if (gi >= 0 && (p & kX)) overlay = 1;
            if (p & kTest) {
                overlay = 2;
                ScanUsb();
                g_testSel = 0;
                if (gi >= 0) LoadRot(kGames[gi]);
                g_dipEdit = false;
            }
            if (gi >= 0 && (p & (kA | kStartB))) {
                if (!g_inst[gi]) {
                    char b[160];
                    snprintf(b, sizeof b, "NOT INSTALLED: build it with  GAME=%s wii/build.sh", kGames[gi].id);
                    Toast(b);
                } else {
                    char path[128];
                    WriteCfg();
                    WriteFav(gi);
                    snprintf(path, sizeof path, HOME "/games/%s.dol", kGames[gi].id);
                    Loading(kGames[gi].name);
                    Log(path);
                    MusicStop();
                    AudioDown();
                    astropad::Stop(); // (let the pad go before the game starts: a read left waiting would write into the game)
                    const char *err = BootDol(path, ArenaAlloc);
                    AudioUp();
                    astropad::Start(); // (the game did not start: the pad again)
                    MusicStart();
                    char b[160];
                    snprintf(b, sizeof b, "COULD NOT START: %s", err);
                    Log(b);
                    Toast(b);
                    VIDEO_SetBlack(FALSE);
                }
            }
        } else if (overlay == 5) {
            if (p & kLeft) g_ax = std::max(g_ax - 1, -64);
            if (p & kRight) g_ax = std::min(g_ax + 1, 64);
            if (p & kUp) g_ay = std::max(g_ay - 1, -32);
            if (p & kDown) g_ay = std::min(g_ay + 1, 32);
            if (p & kY) { g_ax = 0; g_ay = 0; }
            ApplyAlign();
            if (p & (kA | kB | kTest)) {
                WriteCfg();
                overlay = 6;
            }
        } else if (overlay == 4) {
            PadOpen();
            PadPoll();
            if (p & kB) overlay = 3;
        } else if (overlay == 3) {
            AssignStep();
            if (p & kX) overlay = 4;
            if (p & kY) for (auto &x : g_slot) x = {0, 0};
            if (p & (kB | kA)) {
                SaveAssign();
                overlay = 2;
            }
        } else if (overlay == 1) {
            if (p & (kB | kX | kA)) overlay = 0;
        } else if (overlay == 2 && !g_dipEdit) {
            if (p & kDown) g_testSel = (g_testSel + 1) % 8;
            if (p & kUp) g_testSel = (g_testSel + 7) % 8;
            const int d = ((p & kRight) ? 1 : 0) - ((p & kLeft) ? 1 : 0);
            if (d) {
                if (g_testSel == 2) g_rot = (g_rot + 3 + d) % 3;
                if (g_testSel == 5) { g_music = !g_music; if (g_music) MusicStart(); else MusicStop(); WriteFav(g_last); }
                if (g_testSel == 6) { g_sfx = !g_sfx; WriteFav(g_last); }
            }
            if (p & kA) {
                if (g_testSel == 0) {
                    overlay = 6;
                    g_vidSel = 0;
                } else if (g_testSel == 1 && gi >= 0) {
                    LoadDip(kGames[gi], g_dip);
                    LoadCheats(gi);
                    g_dipTop = 0;
                    g_dipEdit = true;
                    g_dipRow = 0;
                    g_preset = 0;
                } else if (g_testSel == 2) {
                    g_rot = (g_rot + 1) % 3;
                } else if (g_testSel == 3 && gi >= 0) {
                    if (!g_inst[gi]) {
                        Toast("NOT INSTALLED");
                    } else {
                        // start the game with its board's test switch on: its own settings (NVRAM) menu
                        char path[128];
                        SaveRot(kGames[gi]);
                        WriteCfg();
                        WriteFav(gi);
                        if (FILE *tf = fopen(HOME "/testmenu.flag", "w")) { fputs("1\n", tf); fclose(tf); }
                        snprintf(path, sizeof path, HOME "/games/%s.dol", kGames[gi].id);
                        Loading(kGames[gi].name);
                        MusicStop();
                    AudioDown();
                    astropad::Stop(); // (let the pad go before the game starts: a read left waiting would write into the game)
                    const char *err = BootDol(path, ArenaAlloc);
                    AudioUp();
                    astropad::Start(); // (the game did not start: the pad again)
                    MusicStart();
                        char b[160];
                        snprintf(b, sizeof b, "COULD NOT START: %s", err);
                        Log(b);
                        Toast(b);
                        remove(HOME "/testmenu.flag");
                        VIDEO_SetBlack(FALSE);
                    }
                } else if (g_testSel == 4) {
                    overlay = 3;
                    LoadAssign();
                } else if (g_testSel == 5) {
                    g_music = !g_music;
                    if (g_music) MusicStart(); else MusicStop();
                    WriteFav(g_last);
                } else if (g_testSel == 6) {
                    g_sfx = !g_sfx;
                    WriteFav(g_last);
                } else if (g_testSel == 7) {
                    if (gi >= 0) SaveRot(kGames[gi]);
                    WriteCfg();
                    overlay = 0;
                }
            }
            if (p & (kB | kTest)) {
                if (gi >= 0) SaveRot(kGames[gi]);
                WriteCfg();
                overlay = 0;
            }
        } else if (overlay == 6) {
            if (p & kDown) g_vidSel = (g_vidSel + 1) % 5;
            if (p & kUp) g_vidSel = (g_vidSel + 4) % 5;
            const int d = ((p & kRight) ? 1 : 0) - ((p & kLeft) ? 1 : 0);
            if (d) {
                if (g_vidSel == 0) g_video = (g_video + 3 + d) % 3;
                if (g_vidSel == 1) g_sharp = !g_sharp;
                if (g_vidSel == 2) { g_defl = !g_defl; ApplyDeflicker(); }
            }
            if (p & kA) {
                if (g_vidSel == 0) g_video = (g_video + 1) % 3;
                else if (g_vidSel == 1) g_sharp = !g_sharp;
                else if (g_vidSel == 2) { g_defl = !g_defl; ApplyDeflicker(); }
                else if (g_vidSel == 3) overlay = 5;
                else { WriteCfg(); overlay = 2; }
            }
            if (p & (kB | kTest)) {
                WriteCfg();
                overlay = 2;
            }
        } else if (overlay == 2 && g_dipEdit && gi >= 0) {
            const Game &g = kGames[gi];
            const int rows = DipRows(gi), ndip = g.nopts ? g.nopts + 1 : 0;
            if (rows) {
                if (p & kUp) g_dipRow = (g_dipRow + rows - 1) % rows;
                if (p & kDown) g_dipRow = (g_dipRow + 1) % rows;
                const int d = ((p & (kRight | kA)) ? 1 : 0) - ((p & kLeft) ? 1 : 0);
                if (d && g_dipRow >= ndip) {
                    g_cheatOn ^= 1u << (g_dipRow - ndip);
                } else if (d && g_dipRow == 0) {
                    g_preset = (g_preset + 4 + d) % 4;
                    ApplyPreset(g, g_dip, g_preset);
                } else if (d) {
                    const Opt &o = g.opts[g_dipRow - 1];
                    const int n = NCh(o), i = OptIdx(o, g_dip);
                    SetOpt(o, g_dip, o.ch[i < 0 ? 0 : (i + n + d) % n].value);
                }
            }
            if (p & kB) {
                if (g.nopts) SaveDip(g, g_dip);
                SaveCheats(gi);
                g_dipEdit = false;
            }
        }

        ArtStep(overlay == 0 ? gi : g_artFor);
        if (g_frame < 3) Log("frame start");

        DrawBackground();
        DrawHeader();
        DrawTabs();
        DrawList();
        if (gi >= 0) {
            DrawScreenBox(gi);
            DrawCard(gi);
        } else {
            Panel(276, 92, 336, 308, 0x0b1220ff, 0x070b14ff, 0x1e293bff, 7);
        }
        DrawFooter();
        if (overlay == 1 && gi >= 0) DrawMoves(gi);
        if (overlay == 3 || overlay == 4) {
            if (gi >= 0) DrawTest(gi);
            DrawAssign();
            if (overlay == 4) DrawPadTest();
        }
        if (overlay == 2 && gi >= 0) {
            DrawTest(gi);
            if (g_dipEdit) DrawDip(gi);
        }
        if (overlay == 6 && gi >= 0) {
            DrawTest(gi);
            DrawVideo();
        }
        if (overlay == 5) DrawAlign();
        if (g_toastT > 0) {
            g_toastT--;
            Panel(60, 372, 520, 26, 0x7f1d1dff, 0x450a0aff, 0xf87171ff, 5);
            TextC(320, 378, 12, 0xffffffff, Fit(g_toast, 12, 500).c_str());
        }
        if (g_frame < 3) Log("drawn");
        EndFrame();
        if (g_frame < 3) Log("presented");
    }
    return 0;
}
