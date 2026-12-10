// Слой интерфейса порта поверх кадра (см. overlay.h). Атлас R8 1024x1024: вверху — процедурные SDF-формы
// значков, 9-slice рамок, свечения, ромбиков, искорок и многослойных стеклянных колб зелий; ниже — глифы
// ASCII и кириллицы (U+0400..U+045F, включая Ё/ё, плюс × и —) кеглем 48. Все примитивы рисуются одним
// вызовом glDrawArrays без дополнительных шейдеров/FBO и с нулевой стоимостью в покое.
#include "runtime/hle/overlay.h"

#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#ifdef __SWITCH__
#include <switch.h>
#endif

#include "platform/gl.h"
// Все вызовы GL в этом файле выполняются внутри x_draw() (через cs_async в потоке рендера) — идём в GL напрямую
#define GL_CS_IMPL
#include "runtime/hle/gl_cs.h"
#include "runtime/rt.h"

#define ATLAS 1024
#define FONT_PX 48
#define MAX_VERTS (6 * 8192)

#define GL_ASCII_FIRST 32u
#define GL_ASCII_COUNT 95u  // ASCII 32..126
#define GL_CYR_FIRST 0x0400u
#define GL_CYR_COUNT 96u    // кириллица U+0400..U+045F (включая Ё/ё)
#define GL_EXTRA_MUL (GL_ASCII_COUNT + GL_CYR_COUNT)
#define GL_EXTRA_EMDASH (GL_EXTRA_MUL + 1u)
#define GL_TOTAL (GL_ASCII_COUNT + GL_CYR_COUNT + 2u)

typedef struct {
    float u0, v0, u1, v1;  // в атласе (доли)
    float w, h, bx, by;    // размер глифа, смещение от пера вправо и от базовой линии вверх (пиксели кегля 48)
    float adv;
    u8 valid;
} ov_glyph;

typedef struct {
    float x, y, u, v;
    u32 c;
} ov_vert;

typedef struct {
    u32 fbo;
    int w, h, n;
} ov_batch;  // за ним — n вершин

_Static_assert(sizeof(ov_batch) == 16 && sizeof(ov_vert) == 20, "ожидаемая плотная раскладка ov_batch/ov_vert");

enum {
    SH_WHITE,
    SH_DISC,
    SH_RING,
    SH_PILL,
    SH_CROSS,
    SH_RRECT,
    SH_RRECT_BORDER,
    SH_GLOW,
    SH_DIAMOND,
    SH_SPARKLE,
    SH_FLASK_ROUND_LIQUID,
    SH_FLASK_ROUND_GLASS,
    SH_FLASK_ROUND_CORK,
    SH_FLASK_ROUND_SHINE,
    SH_FLASK_VIAL_LIQUID,
    SH_FLASK_VIAL_GLASS,
    SH_FLASK_VIAL_CORK,
    SH_FLASK_VIAL_SHINE,
    SH_EDGE_GRAD,
    SH_SOFT_RING,
    SH_N
};

static const int g_sh_rect[SH_N][4] = {  // x, y, w, h в атласе (строка 0: y=0..95, строка 1: y=104..199)
    [SH_WHITE] = {0, 0, 4, 4},
    [SH_DISC] = {8, 0, 96, 96},
    [SH_RING] = {112, 0, 96, 96},
    [SH_PILL] = {216, 0, 176, 96},
    [SH_CROSS] = {400, 0, 96, 96},
    [SH_RRECT] = {504, 0, 96, 96},
    [SH_RRECT_BORDER] = {608, 0, 96, 96},
    [SH_GLOW] = {712, 0, 96, 96},
    [SH_DIAMOND] = {816, 0, 64, 64},
    [SH_SPARKLE] = {888, 0, 64, 64},
    [SH_FLASK_ROUND_LIQUID] = {8, 104, 96, 96},
    [SH_FLASK_ROUND_GLASS] = {112, 104, 96, 96},
    [SH_FLASK_ROUND_CORK] = {216, 104, 96, 96},
    [SH_FLASK_ROUND_SHINE] = {320, 104, 96, 96},
    [SH_FLASK_VIAL_LIQUID] = {424, 104, 96, 96},
    [SH_FLASK_VIAL_GLASS] = {528, 104, 96, 96},
    [SH_FLASK_VIAL_CORK] = {632, 104, 96, 96},
    [SH_FLASK_VIAL_SHINE] = {736, 104, 96, 96},
    [SH_EDGE_GRAD] = {840, 104, 64, 64},
    [SH_SOFT_RING] = {912, 104, 96, 96},
};

static u8 *g_atlas;
static int g_state;  // 0 — не готов, 1 — атлас есть, -1 — не вышло
static int g_have_font;
static ov_glyph g_gl[GL_TOTAL];
static float g_ascent, g_cap;  // высота над базовой линией строки и заглавных (пиксели кегля 48)
static struct {
    ov_batch hdr;
    ov_vert v[MAX_VERTS];
} g_batch;
static int g_nv;

typedef void (*ov_draw_hook_fn)(int w, int h);
static _Atomic ov_draw_hook_fn g_draw_hook;

// ---------------------------------------------------------------- UTF-8 и индекс глифа
static int glyph_idx(u32 cp)
{
    if (cp >= GL_ASCII_FIRST && cp < GL_ASCII_FIRST + GL_ASCII_COUNT)
        return (int)(cp - GL_ASCII_FIRST);
    if (cp >= GL_CYR_FIRST && cp < GL_CYR_FIRST + GL_CYR_COUNT)
        return (int)(GL_ASCII_COUNT + (cp - GL_CYR_FIRST));
    if (cp == 0x00D7u)
        return g_gl[GL_EXTRA_MUL].valid ? (int)GL_EXTRA_MUL : (int)('x' - GL_ASCII_FIRST);
    if (cp == 0x00A0u)
        return (int)(' ' - GL_ASCII_FIRST);
    if (cp == 0x2013u || cp == 0x2014u)
        return g_gl[GL_EXTRA_EMDASH].valid ? (int)GL_EXTRA_EMDASH : (int)('-' - GL_ASCII_FIRST);
    return -1;
}

// Следующий кодовый пункт UTF-8; некорректные байты пропускаются безопасно без чтения за '\0'.
static u32 utf8_next(const char **ps)
{
    const u8 *p = (const u8 *)*ps;
    u8 b0 = p[0];
    if (b0 < 0x80u) {
        *ps = (const char *)(p + 1);
        return b0;
    }
    if ((b0 & 0xE0u) == 0xC0u && (p[1] & 0xC0u) == 0x80u) {
        u32 cp = ((u32)(b0 & 0x1Fu) << 6) | (u32)(p[1] & 0x3Fu);
        *ps = (const char *)(p + 2);
        return cp >= 0x80u ? cp : 0xFFFDu;
    }
    if ((b0 & 0xF0u) == 0xE0u && (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u) {
        u32 cp = ((u32)(b0 & 0x0Fu) << 12) | ((u32)(p[1] & 0x3Fu) << 6) | (u32)(p[2] & 0x3Fu);
        *ps = (const char *)(p + 3);
        return (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) ? cp : 0xFFFDu;
    }
    if ((b0 & 0xF8u) == 0xF0u && (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u && (p[3] & 0xC0u) == 0x80u) {
        u32 cp = ((u32)(b0 & 0x07u) << 18) | ((u32)(p[1] & 0x3Fu) << 12) | ((u32)(p[2] & 0x3Fu) << 6) |
                 (u32)(p[3] & 0x3Fu);
        *ps = (const char *)(p + 4);
        return (cp >= 0x10000u && cp <= 0x10FFFFu) ? cp : 0xFFFDu;
    }
    *ps = (const char *)(p + 1);
    return 0xFFFDu;
}

// ---------------------------------------------------------------- SDF-хелперы и генерация атласа
static float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }
static float ov_clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static float sd_rbox(float px, float py, float cx, float cy, float hx, float hy, float r)
{
    float qx = fabsf(px - cx) - (hx - r);
    float qy = fabsf(py - cy) - (hy - r);
    return hypotf(fmaxf(qx, 0.0f), fmaxf(qy, 0.0f)) + fminf(fmaxf(qx, qy), 0.0f) - r;
}

static float sd_smin(float a, float b, float k)
{
    float h = clamp01(0.5f + 0.5f * (b - a) / k);
    return b * (1.0f - h) + a * h - k * h * (1.0f - h);
}

// Трапеция с вертикальной осью симметрии: y0..y1 (y0 < y1), полуширина w0 сверху и w1 снизу, скругление r
static float sd_trapezoid(float px, float py, float cx, float y0, float w0, float y1, float w1, float r)
{
    float dx = fabsf(px - cx);
    float h = y1 - y0;
    float t = clamp01((py - y0) / (h > 1e-4f ? h : 1.0f));
    float hw = w0 + (w1 - w0) * t;
    float nx = h, ny = w0 - w1;
    float inv = 1.0f / hypotf(nx, ny);
    float d_side = (dx - hw) * (nx * inv);
    float d_top = y0 - py;
    float d_bot = py - y1;
    float d_out = hypotf(fmaxf(d_side, 0.0f), fmaxf(fmaxf(d_top, d_bot), 0.0f));
    float d_in = fminf(fmaxf(d_side, fmaxf(d_top, d_bot)), 0.0f);
    return d_out + d_in - r;
}

// Расстояние до сглаженной круглой питьевой колбы (в координатах 0..96)
static void flask_round_sdf(float px, float py, float *out_body, float *out_bottle)
{
    float d_bulb = hypotf(px - 48.0f, py - 61.0f) - 26.5f;
    // Слегка уплощённое устойчивое донышко с плавным переходом
    float d_flat = py - 84.5f;
    float d_base = -sd_smin(-d_bulb, -d_flat, 4.5f);
    float d_neck = sd_rbox(px, py, 48.0f, 30.0f, 8.2f, 11.5f, 2.4f);
    float d_body = sd_smin(d_base, d_neck, 6.8f);
    float d_lip = sd_rbox(px, py, 48.0f, 20.5f, 12.6f, 3.0f, 2.6f);
    *out_body = d_body;
    *out_bottle = fminf(d_body, d_lip);
}

// Расстояние до гранёного метательного флакона-бомбочки (в координатах 0..96)
static void flask_vial_sdf(float px, float py, float *out_body, float *out_bottle)
{
    // Повёрнутый на 45° скруглённый ромб с вытянутым нижним остриём — чётко отличается от круглой колбы
    float rx = (px - 48.0f) * 0.70710678f + (py - 59.0f) * 0.70710678f;
    float ry = -(px - 48.0f) * 0.70710678f + (py - 59.0f) * 0.70710678f;
    float d_gem = sd_rbox(rx, ry, 0.0f, 0.0f, 21.5f, 21.5f, 6.5f);
    float d_neck = sd_rbox(px, py, 48.0f, 29.0f, 8.0f, 10.5f, 2.2f);
    float d_body = sd_smin(d_gem, d_neck, 5.2f);
    float d_lip = sd_rbox(px, py, 48.0f, 20.0f, 13.0f, 3.1f, 2.5f);
    *out_body = d_body;
    *out_bottle = fminf(d_body, d_lip);
}

// Генерация процедурных SDF-форм атласа (значение пикселя — альфа 0..255)
static void shape(int id)
{
    const int *r = g_sh_rect[id];
    for (int y = 0; y < r[3]; y++) {
        for (int x = 0; x < r[2]; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float cx = (float)r[2] * 0.5f, cy = (float)r[3] * 0.5f, R = (float)r[3] * 0.5f - 2.0f;
            float alpha = 0.0f;
            switch (id) {
            case SH_DISC:
                alpha = clamp01(0.5f - (hypotf(px - cx, py - cy) - R));
                break;
            case SH_RING:
                alpha = clamp01(0.5f - (fabsf(hypotf(px - cx, py - cy) - (R - 5.0f)) - 5.0f));
                break;
            case SH_PILL: {
                float hx = (float)r[2] * 0.5f - 2.0f - R, qx = fabsf(px - cx) - hx;
                float d = (qx > 0.0f ? hypotf(qx, py - cy) : fabsf(py - cy)) - R;
                alpha = clamp01(0.5f - d);
                break;
            }
            case SH_CROSS: {
                float a = R, b = R * 0.36f, rr = b * 0.5f;
                float d1 = sd_rbox(px, py, cx, cy, a, b, rr);
                float d2 = sd_rbox(px, py, cx, cy, b, a, rr);
                alpha = clamp01(0.5f - fminf(d1, d2));
                break;
            }
            case SH_RRECT: {
                // 9-slice скруглённый прямоугольник: отступ 1.5px, радиус угла 24px (ровная середина 26..70)
                float d = sd_rbox(px, py, 48.0f, 48.0f, 46.5f, 46.5f, 24.0f);
                alpha = clamp01(0.5f - d);
                break;
            }
            case SH_RRECT_BORDER: {
                // Полая 9-slice скруглённая рамка толщиной 4.0px по внешнему краю SH_RRECT
                float d_box = sd_rbox(px, py, 48.0f, 48.0f, 46.5f, 46.5f, 24.0f);
                float d = fabsf(d_box + 2.0f) - 2.0f;
                alpha = clamp01(0.5f - d);
                break;
            }
            case SH_GLOW: {
                float t = hypotf(px - cx, py - cy) / (R - 1.0f);
                if (t < 1.0f) {
                    float s = 1.0f - t;
                    float sm = s * s * (3.0f - 2.0f * s);
                    alpha = sm * sm;
                }
                break;
            }
            case SH_DIAMOND: {
                float dx = fabsf(px - cx), dy = fabsf(py - cy);
                float d = (dx + dy - (R - 2.0f)) * 0.70710678f;
                alpha = clamp01(0.5f - d);
                break;
            }
            case SH_SPARKLE: {
                float nx = fabsf(px - cx) / (R - 1.0f);
                float ny = fabsf(py - cy) / (R - 1.0f);
                float dist = hypotf(nx, ny);
                float ray_x = expf(-ny * 9.0f) * clamp01(1.0f - nx);
                float ray_y = expf(-nx * 9.0f) * clamp01(1.0f - ny);
                float core = clamp01(1.0f - dist * 2.1f);
                core *= core;
                alpha = clamp01(fmaxf(fmaxf(ray_x, ray_y), core) * clamp01((1.0f - dist) * 3.0f));
                break;
            }
            case SH_EDGE_GRAD: {
                float t = clamp01((px - 1.5f) / ((float)r[2] - 3.0f));
                float s = 1.0f - t;
                alpha = s * s;
                break;
            }
            case SH_SOFT_RING: {
                float t = fabsf(hypotf(px - cx, py - cy) - 36.0f) / 10.0f;
                alpha = t < 1.0f ? (1.0f - t) * (1.0f - t) : 0.0f;
                break;
            }
            case SH_FLASK_ROUND_LIQUID: {
                float d_body, d_bottle;
                flask_round_sdf(px, py, &d_body, &d_bottle);
                float y_lvl = 48.0f + 1.4f * cosf((px - 48.0f) * 0.13f);
                float d_liq = fmaxf(d_body + 4.0f, y_lvl - py);
                alpha = clamp01(0.5f - d_liq);
                break;
            }
            case SH_FLASK_ROUND_GLASS: {
                float d_body, d_bottle;
                flask_round_sdf(px, py, &d_body, &d_bottle);
                float rim = clamp01(0.5f - (fabsf(d_bottle + 2.2f) - 2.3f));
                float fill = clamp01(0.5f - d_bottle) * 0.20f;
                alpha = fmaxf(rim, fill);
                break;
            }
            case SH_FLASK_ROUND_CORK: {
                float d_cork = sd_trapezoid(px, py, 48.0f, 8.5f, 7.6f, 19.0f, 5.8f, 1.8f);
                alpha = clamp01(0.5f - d_cork);
                break;
            }
            case SH_FLASK_ROUND_SHINE: {
                // Изогнутый верхне-левый блик стекла + пара пузырьков в зелье + блик на горлышке
                float rr = hypotf(px - 48.0f, py - 61.0f);
                float ang = atan2f(py - 61.0f, px - 48.0f);  // -PI..PI; верх-лево ~ -2.35
                float d_arc_r = fabsf(rr - 18.8f) - 2.2f;
                float d_arc_a = fabsf(ang + 2.28f) - 0.42f;
                float d_arc = fmaxf(d_arc_r, d_arc_a * 18.8f);
                float d_b1 = hypotf(px - 37.5f, py - 70.0f) - 2.5f;
                float d_b2 = hypotf(px - 56.0f, py - 72.5f) - 2.0f;
                float d_n = sd_rbox(px, py, 43.2f, 29.5f, 1.4f, 5.2f, 1.2f);
                float d = fminf(fminf(d_arc, d_n), fminf(d_b1, d_b2));
                alpha = clamp01(0.5f - d);
                break;
            }
            case SH_FLASK_VIAL_LIQUID: {
                float d_body, d_bottle;
                flask_vial_sdf(px, py, &d_body, &d_bottle);
                float y_lvl = 49.5f + 1.2f * cosf((px - 48.0f) * 0.14f);
                float d_liq = fmaxf(d_body + 4.0f, y_lvl - py);
                alpha = clamp01(0.5f - d_liq);
                break;
            }
            case SH_FLASK_VIAL_GLASS: {
                float d_body, d_bottle;
                flask_vial_sdf(px, py, &d_body, &d_bottle);
                float rim = clamp01(0.5f - (fabsf(d_bottle + 2.2f) - 2.3f));
                float fill = clamp01(0.5f - d_bottle) * 0.20f;
                alpha = fmaxf(rim, fill);
                break;
            }
            case SH_FLASK_VIAL_CORK: {
                float d_cork = sd_trapezoid(px, py, 48.0f, 8.0f, 8.4f, 18.8f, 6.4f, 1.6f);
                float d_band = sd_rbox(px, py, 48.0f, 27.5f, 10.6f, 2.2f, 1.5f);
                alpha = clamp01(0.5f - fminf(d_cork, d_band));
                break;
            }
            case SH_FLASK_VIAL_SHINE: {
                // Гранёный диагональный блик вдоль верхней левой грани ромба + пузырьки + горлышко
                float u = (px - 37.5f) * 0.70710678f + (py - 49.0f) * 0.70710678f;
                float v = -(px - 37.5f) * 0.70710678f + (py - 49.0f) * 0.70710678f;
                float d_glint = sd_rbox(u, v, 0.0f, 0.0f, 2.1f, 9.5f, 1.8f);
                float d_b1 = hypotf(px - 42.5f, py - 69.0f) - 2.4f;
                float d_b2 = hypotf(px - 53.5f, py - 63.0f) - 2.0f;
                float d_n = sd_rbox(px, py, 43.2f, 29.0f, 1.3f, 4.5f, 1.1f);
                float d = fminf(fminf(d_glint, d_n), fminf(d_b1, d_b2));
                alpha = clamp01(0.5f - d);
                break;
            }
            default:
                break;
            }
            g_atlas[(r[1] + y) * ATLAS + r[0] + x] = (u8)(clamp01(alpha) * 255.0f + 0.5f);
        }
    }
}

static FT_Face open_font(FT_Library ft, int *pl_inited)
{
    FT_Face face = NULL;
    const char *env = getenv("SNX_FONT");
    if (env && !FT_New_Face(ft, env, 0, &face))
        return face;
#ifdef __SWITCH__
    // Системный шрифт Switch PlSharedFontType_Standard включает латиницу и кириллицу [проверить на железе Switch]
    PlFontData fd;
    if (R_SUCCEEDED(plInitialize(PlServiceType_User))) {
        *pl_inited = 1;
        if (R_SUCCEEDED(plGetSharedFontByType(&fd, PlSharedFontType_Standard)) &&
            !FT_New_Memory_Face(ft, (const FT_Byte *)fd.address, (FT_Long)fd.size, 0, &face))
            return face;
        plExit();
        *pl_inited = 0;
    }
#else
    (void)pl_inited;
    typedef struct {
        const char *path;
        FT_Long index;
    } font_cand;
#ifdef __APPLE__
    // Сказочно-книжные антиквы macOS с полной кириллицей U+0400..U+045F (ближе к SHBigInkFont книги Shrek 2)
    static const font_cand cands[] = {
        {"/System/Library/Fonts/Supplemental/Georgia Bold.ttf", 0},
        {"/System/Library/Fonts/Palatino.ttc", 2},
        {"/System/Library/Fonts/Supplemental/Times New Roman Bold.ttf", 0},
        {"/System/Library/Fonts/Supplemental/Baskerville.ttc", 1},
        {"/System/Library/Fonts/Supplemental/Arial Bold.ttf", 0},
        {"/System/Library/Fonts/Helvetica.ttc", 0},
        {"/System/Library/Fonts/SFCompactRounded.ttf", 0},
    };
#elif defined(__ANDROID__)
    // системные шрифты Android разных лет: Roboto (5+, на 12+ — переменный и RobotoStatic), Droid Sans (старые)
    // (сначала антиквы с засечками — ближе к книжному шрифту Shrek 2: Noto Serif на 7+, Droid Serif на старых)
    static const font_cand cands[] = {
        {"/system/fonts/NotoSerif-Bold.ttf", 0},   {"/system/fonts/DroidSerif-Bold.ttf", 0},
        {"/system/fonts/Roboto-Bold.ttf", 0},      {"/system/fonts/RobotoStatic-Regular.ttf", 0},
        {"/system/fonts/Roboto-Regular.ttf", 0},   {"/system/fonts/DroidSans-Bold.ttf", 0},
        {"/system/fonts/DroidSans.ttf", 0},        {"/system/fonts/NotoSans-Regular.ttf", 0},
    };
#else
    static const font_cand cands[] = {
        {"/usr/share/fonts/truetype/dejavu/DejaVuSerif-Bold.ttf", 0},
        {"/usr/share/fonts/truetype/liberation/LiberationSerif-Bold.ttf", 0},
        {"/usr/share/fonts/truetype/freefont/FreeSerifBold.ttf", 0},
        {"/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 0},
        {"/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf", 0},
        {"/usr/share/fonts/truetype/freefont/FreeSansBold.ttf", 0},
    };
#endif
    FT_Face fallback = NULL;
    for (size_t i = 0; i < sizeof cands / sizeof cands[0]; i++) {
        FT_Face cand = NULL;
        if (FT_New_Face(ft, cands[i].path, cands[i].index, &cand))
            continue;
        if (FT_Get_Char_Index(cand, 0x0410u) != 0 && FT_Get_Char_Index(cand, 0x0451u) != 0) {
            if (fallback)
                FT_Done_Face(fallback);
            return cand;
        }
        if (!fallback)
            fallback = cand;
        else
            FT_Done_Face(cand);
    }
    return fallback;
#endif
    return NULL;
}

static void pack_glyph(FT_Face face, u32 cp, int idx, int *px, int *py, int *row)
{
    if (idx < 0 || idx >= (int)GL_TOTAL)
        return;
    if (cp != ' ' && !FT_Get_Char_Index(face, (FT_ULong)cp))
        return;
    if (FT_Load_Char(face, (FT_ULong)cp, FT_LOAD_RENDER))
        return;
    FT_GlyphSlot g = face->glyph;
    int w = (int)g->bitmap.width, h = (int)g->bitmap.rows;
    if (w < 0 || h < 0 || w + 2 > ATLAS || h + 2 > ATLAS)
        return;
    if (*px + w + 2 > ATLAS) {
        *px = 0;
        *py += *row + 2;
        *row = 0;
    }
    if (*py + h > ATLAS)
        return;
    for (int y = 0; y < h; y++) {
        const u8 *src = g->bitmap.pitch >= 0 ? g->bitmap.buffer + (size_t)y * (size_t)g->bitmap.pitch
                                             : g->bitmap.buffer + (size_t)(h - 1 - y) * (size_t)(-g->bitmap.pitch);
        memcpy(g_atlas + (size_t)(*py + y) * ATLAS + (size_t)*px, src, (size_t)w);
    }
    ov_glyph *o = &g_gl[idx];
    o->u0 = (float)*px / ATLAS;
    o->v0 = (float)*py / ATLAS;
    o->u1 = (float)(*px + w) / ATLAS;
    o->v1 = (float)(*py + h) / ATLAS;
    o->w = (float)w;
    o->h = (float)h;
    o->bx = (float)g->bitmap_left;
    o->by = (float)g->bitmap_top;
    o->adv = (float)(g->advance.x >> 6);
    o->valid = 1;
    *px += w + 2;
    if (h > *row)
        *row = h;
}

static void build_atlas(void)
{
    g_atlas = calloc(ATLAS, ATLAS);
    if (!g_atlas) {
        g_state = -1;
        return;
    }
    for (int i = 0; i < 4 * 4; i++)
        g_atlas[(i / 4) * ATLAS + i % 4] = 255;
    for (int s = SH_DISC; s < SH_N; s++)
        shape(s);
    FT_Library ft = NULL;
    FT_Face face = NULL;
    int ft_ok = !FT_Init_FreeType(&ft), pl_inited = 0;
    if (ft_ok && (face = open_font(ft, &pl_inited)) && !FT_Set_Pixel_Sizes(face, 0, FONT_PX)) {
        g_ascent = (float)(face->size->metrics.ascender >> 6);
        int px = 0, py = 208, row = 0;
        for (u32 cp = GL_ASCII_FIRST; cp < GL_ASCII_FIRST + GL_ASCII_COUNT; cp++)
            pack_glyph(face, cp, (int)(cp - GL_ASCII_FIRST), &px, &py, &row);
        for (u32 cp = GL_CYR_FIRST; cp < GL_CYR_FIRST + GL_CYR_COUNT; cp++)
            pack_glyph(face, cp, (int)(GL_ASCII_COUNT + (cp - GL_CYR_FIRST)), &px, &py, &row);
        pack_glyph(face, 0x00D7u, (int)GL_EXTRA_MUL, &px, &py, &row);
        pack_glyph(face, 0x2014u, (int)GL_EXTRA_EMDASH, &px, &py, &row);
        int hi = glyph_idx('H');
        g_cap = (hi >= 0 && g_gl[hi].by > 0) ? g_gl[hi].by : g_ascent * 0.7f;
        g_have_font = 1;
        fprintf(stderr, "[overlay] font %s %s (atlas used y=%d/%d)\n", face->family_name ? face->family_name : "?",
                face->style_name ? face->style_name : "", py + row, ATLAS);
    } else {
        fprintf(stderr, "[overlay] no font: icons without letters, no text\n");
    }
    if (face)
        FT_Done_Face(face);
    if (ft_ok)
        FT_Done_FreeType(ft);
#ifdef __SWITCH__
    if (pl_inited)
        plExit();
#endif
    g_state = 1;
}

static void ensure_atlas(void)
{
    if (!g_state)
        build_atlas();
}

// ---------------------------------------------------------------- список вершин
static u32 scale_alpha(u32 rgba, float k)
{
    u32 a = (u32)((float)((rgba >> 24) & 0xFFu) * ov_clampf(k, 0.0f, 1.0f) + 0.5f);
    return (rgba & 0x00FFFFFFu) | (a << 24);
}

static void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, u32 c)
{
    if (g_nv + 6 > MAX_VERTS || (c >> 24) == 0u)
        return;
    ov_vert *v = g_batch.v + g_nv;
    v[0] = (ov_vert){x0, y0, u0, v0, c};
    v[1] = (ov_vert){x1, y0, u1, v0, c};
    v[2] = (ov_vert){x0, y1, u0, v1, c};
    v[3] = v[1];
    v[4] = (ov_vert){x1, y1, u1, v1, c};
    v[5] = v[2];
    g_nv += 6;
}

static void quad4(float x0, float y0, float u0, float v0, float x1, float y1, float u1, float v1, float x2, float y2,
                  float u2, float v2, float x3, float y3, float u3, float v3, u32 c)
{
    if (g_nv + 6 > MAX_VERTS || (c >> 24) == 0u)
        return;
    ov_vert *v = g_batch.v + g_nv;
    v[0] = (ov_vert){x0, y0, u0, v0, c};
    v[1] = (ov_vert){x1, y1, u1, v1, c};
    v[2] = (ov_vert){x2, y2, u2, v2, c};
    v[3] = v[1];
    v[4] = (ov_vert){x3, y3, u3, v3, c};
    v[5] = v[2];
    g_nv += 6;
}

static void sprite(int id, float x, float y, float w, float h, u32 c)
{
    const int *r = g_sh_rect[id];
    if (id == SH_WHITE)  // середина сплошного квадрата
        quad(x, y, x + w, y + h, 2.0f / ATLAS, 2.0f / ATLAS, 2.0f / ATLAS, 2.0f / ATLAS, c);
    else
        quad(x, y, x + w, y + h, (float)r[0] / ATLAS, (float)r[1] / ATLAS, (float)(r[0] + r[2]) / ATLAS,
             (float)(r[1] + r[3]) / ATLAS, c);
}

// 9-slice отрисовка SH_RRECT / SH_RRECT_BORDER с точным радиусом угла r и без искажения пропорций
static void draw_rrect_9slice(int id, float x, float y, float w, float h, float r, u32 rgba, int skip_center)
{
    if (w <= 0.0f || h <= 0.0f || (rgba >> 24) == 0u)
        return;
    float max_r = fminf(w, h) * 0.5f;
    r = ov_clampf(r, 0.0f, max_r);
    if (r < 1.5f) {
        if (!skip_center)
            sprite(SH_WHITE, x, y, w, h, rgba);
        return;
    }
    const int *sr = g_sh_rect[id];
    // В спрайте 96x96: 1.5px внешний отступ AA, 24.0px дуга угла (итого 25.5px), середина 26.5..69.5 полностью плоская
    const float pad_t = 1.5f, arc_t = 24.0f, split_t = 26.5f;
    float s = r / arc_t;
    float pad = pad_t * s;
    float cs = (split_t - pad_t) * s;  // чуть больше r (~1.04*r), зажимаем в половину стороны
    if (cs > max_r)
        cs = max_r;

    float sx[4] = {x - pad, x + cs, x + w - cs, x + w + pad};
    float sy[4] = {y - pad, y + cs, y + h - cs, y + h + pad};
    float su[4] = {
        (float)sr[0] / ATLAS,
        ((float)sr[0] + split_t) / ATLAS,
        ((float)(sr[0] + sr[2]) - split_t) / ATLAS,
        (float)(sr[0] + sr[2]) / ATLAS,
    };
    float sv[4] = {
        (float)sr[1] / ATLAS,
        ((float)sr[1] + split_t) / ATLAS,
        ((float)(sr[1] + sr[3]) - split_t) / ATLAS,
        (float)(sr[1] + sr[3]) / ATLAS,
    };
    for (int iy = 0; iy < 3; iy++) {
        if (sy[iy + 1] <= sy[iy] + 1e-4f)
            continue;
        for (int ix = 0; ix < 3; ix++) {
            if (skip_center && ix == 1 && iy == 1)
                continue;
            if (sx[ix + 1] <= sx[ix] + 1e-4f)
                continue;
            quad(sx[ix], sy[iy], sx[ix + 1], sy[iy + 1], su[ix], sv[iy], su[ix + 1], sv[iy + 1], rgba);
        }
    }
}

void ov_begin(void)
{
    ensure_atlas();
    g_nv = 0;
}

void ov_rect(float x, float y, float w, float h, u32 rgba)
{
    ensure_atlas();
    if (g_state > 0 && w > 0.0f && h > 0.0f)
        sprite(SH_WHITE, x, y, w, h, rgba);
}

void ov_disc(float cx, float cy, float r, u32 rgba)
{
    ensure_atlas();
    if (g_state > 0 && r > 0.0f)
        sprite(SH_DISC, cx - r, cy - r, r * 2.0f, r * 2.0f, rgba);
}

void ov_rrect(float x, float y, float w, float h, float r, u32 rgba)
{
    ensure_atlas();
    if (g_state > 0)
        draw_rrect_9slice(SH_RRECT, x, y, w, h, r, rgba, 0);
}

void ov_rrect_border(float x, float y, float w, float h, float r, float thick, u32 rgba)
{
    ensure_atlas();
    if (g_state <= 0 || w <= 0.0f || h <= 0.0f || thick <= 0.0f)
        return;
    if (r < 2.0f) {
        ov_rect(x, y, w, thick, rgba);
        ov_rect(x, y + h - thick, w, thick, rgba);
        ov_rect(x, y + thick, thick, h - 2.0f * thick, rgba);
        ov_rect(x + w - thick, y + thick, thick, h - 2.0f * thick, rgba);
        return;
    }
    draw_rrect_9slice(SH_RRECT_BORDER, x, y, w, h, r, rgba, 1);
    // При запрошенной увеличенной толщине усиливаем рамку вторым вложенным проходом
    float base_t = r * (4.0f / 24.0f);
    if (thick > base_t * 1.45f && w > 4.0f && h > 4.0f) {
        float ins = fminf(thick - base_t, base_t * 0.85f);
        draw_rrect_9slice(SH_RRECT_BORDER, x + ins, y + ins, w - 2.0f * ins, h - 2.0f * ins, fmaxf(r - ins, 1.5f), rgba,
                          1);
    }
}

void ov_glow(float cx, float cy, float rx, float ry, u32 rgba)
{
    ensure_atlas();
    if (g_state > 0 && rx > 0.0f && ry > 0.0f)
        sprite(SH_GLOW, cx - rx, cy - ry, rx * 2.0f, ry * 2.0f, rgba);
}

void ov_diamond(float cx, float cy, float r, u32 rgba)
{
    ensure_atlas();
    if (g_state > 0 && r > 0.0f)
        sprite(SH_DIAMOND, cx - r, cy - r, r * 2.0f, r * 2.0f, rgba);
}

void ov_sparkle(float cx, float cy, float r, u32 rgba)
{
    ensure_atlas();
    if (g_state > 0 && r > 0.0f)
        sprite(SH_SPARKLE, cx - r, cy - r, r * 2.0f, r * 2.0f, rgba);
}

void ov_ring_sector(float cx, float cy, float r_in, float r_out, float a0, float a1, int segs, u32 rgba)
{
    ensure_atlas();
    if (g_state <= 0 || r_out <= 0.0f || r_out <= r_in || (rgba >> 24) == 0u)
        return;
    if (r_in < 0.0f)
        r_in = 0.0f;
    float da = a1 - a0;
    if (fabsf(da) < 1e-5f)
        return;
    if (segs <= 0) {
        segs = (int)ceilf(fabsf(da) / 0.14f);  // ~8 градусов на сегмент
        if (segs < 3)
            segs = 3;
        if (segs > 48)
            segs = 48;
    } else if (segs > 96) {
        segs = 96;
    }
    const float u = 2.0f / ATLAS;  // центр сплошного белого квадрата SH_WHITE
    float prev_c = cosf(a0), prev_s = sinf(a0);
    for (int i = 1; i <= segs; i++) {
        if (g_nv + 6 > MAX_VERTS)
            return;
        float a = a0 + da * ((float)i / (float)segs);
        float cur_c = cosf(a), cur_s = sinf(a);
        float ix0 = cx + r_in * prev_c, iy0 = cy + r_in * prev_s;
        float ox0 = cx + r_out * prev_c, oy0 = cy + r_out * prev_s;
        float ix1 = cx + r_in * cur_c, iy1 = cy + r_in * cur_s;
        float ox1 = cx + r_out * cur_c, oy1 = cy + r_out * cur_s;
        ov_vert *v = g_batch.v + g_nv;
        v[0] = (ov_vert){ix0, iy0, u, u, rgba};
        v[1] = (ov_vert){ox0, oy0, u, u, rgba};
        v[2] = (ov_vert){ix1, iy1, u, u, rgba};
        v[3] = v[1];
        v[4] = (ov_vert){ox1, oy1, u, u, rgba};
        v[5] = v[2];
        g_nv += 6;
        prev_c = cur_c;
        prev_s = cur_s;
    }
}

// ---------------------------------------------------------------- сказочно-тавернные композитные примитивы Shrek 2
float ov_text_vcenter_y(float cy, float h)
{
    ensure_atlas();
    if (!g_have_font)
        return cy - h * 0.50f;
    float k = h / FONT_PX;
    // Оптический центр строки (чуть ниже середины прописных, чтобы строчные и «×» сидели ровно в плашках)
    return cy + g_cap * k * 0.44f - g_ascent * k;
}

float ov_text_storybook(float x, float y, float h, u32 rgba, float alpha, const char *s)
{
    if (!s || alpha <= 0.01f)
        return 0.0f;
    float sh = fmaxf(h * 0.075f, 1.0f);
    // Глубокая двойная тень эспрессо (#140A04) + тёплая кайма красного дерева (#2A0E06, в духе KWHud)
    ov_text(x + sh * 1.25f, y + sh * 1.45f, h, scale_alpha(OV_RGBA(20, 10, 4, 155), alpha), s);
    ov_text(x + sh * 0.55f, y + sh * 0.70f, h, scale_alpha(OV_RGBA(36, 14, 6, 225), alpha), s);
    return ov_text(x, y, h, scale_alpha(rgba, alpha), s);
}

float ov_text_storybook_centered(float cx, float cy, float h, u32 rgba, float alpha, const char *s)
{
    if (!s || alpha <= 0.01f)
        return 0.0f;
    float tw = ov_text_width(h, s);
    return ov_text_storybook(cx - tw * 0.5f, ov_text_vcenter_y(cy, h), h, rgba, alpha, s);
}

void ov_wood_panel(float x, float y, float w, float h, float r, float alpha, u32 accent_rgba, int rivets)
{
    ensure_atlas();
    if (g_state <= 0 || w <= 2.0f || h <= 2.0f || alpha <= 0.01f)
        return;
    float rr = ov_clampf(r, 4.0f, fminf(w, h) * 0.45f);
    u32 rim = accent_rgba ? accent_rgba : OV_RGBA(218, 174, 84, 244);

    // 1. Мягкая многослойная тёплая тень под табличкой
    ov_rrect(x - 4.0f, y + 2.5f, w + 8.0f, h + 8.0f, rr + 4.0f, scale_alpha(OV_RGBA(14, 7, 2, 105), alpha));
    ov_rrect(x - 1.5f, y + 1.5f, w + 3.0f, h + 4.0f, rr + 1.5f, scale_alpha(OV_RGBA(18, 9, 3, 145), alpha));

    // 2. Тёмно-дубовая основа (#26170C) и тёплый внутренний срез древесины (#3B2414)
    ov_rrect(x, y, w, h, rr, scale_alpha(OV_RGBA(38, 23, 12, 242), alpha));
    if (w > 10.0f && h > 10.0f) {
        ov_rrect(x + 2.5f, y + 2.5f, w - 5.0f, h - 5.0f, fmaxf(rr - 2.0f, 2.0f),
                 scale_alpha(OV_RGBA(56, 35, 19, 224), alpha));
        // Тёплый верхний отблеск лакированного дерева
        float sheen_h = fminf(h * 0.34f, 44.0f);
        if (sheen_h > 4.0f)
            ov_rrect(x + 4.0f, y + 3.5f, w - 8.0f, sheen_h, fmaxf(rr - 3.0f, 2.0f),
                     scale_alpha(OV_RGBA(126, 86, 46, 38), alpha));
    }

    // 3. Внутренняя орехово-пергаментная фаска
    if (w > 16.0f && h > 16.0f) {
        float ins = fminf(5.0f, fminf(w, h) * 0.14f);
        ov_rrect_border(x + ins, y + ins, w - 2.0f * ins, h - 2.0f * ins, fmaxf(rr - ins * 0.7f, 2.0f), 1.4f,
                        scale_alpha(OV_RGBA(136, 98, 52, 165), alpha));
    }

    // 4. Двойная латунно-золотая окантовка (тёмная бронзовая подложка + основной золотой обод)
    ov_rrect_border(x - 0.8f, y - 0.8f, w + 1.6f, h + 1.6f, rr + 0.8f, 2.4f,
                    scale_alpha(OV_RGBA(96, 64, 24, 220), alpha));
    ov_rrect_border(x, y, w, h, rr, 2.2f, scale_alpha(rim, alpha));

    // 5. Аккуратные латунные ромбики-заклёпки по углам
    if (rivets && w >= 48.0f && h >= 28.0f) {
        float off = ov_clampf(rr * 0.62f + 3.0f, 8.0f, 15.0f);
        float rv = ov_clampf(fminf(rr * 0.30f, h * 0.095f), 3.0f, 5.6f);
        float cx[2] = {x + off, x + w - off};
        float cy[2] = {y + off, y + h - off};
        u32 riv_dark = scale_alpha(OV_RGBA(82, 52, 18, 235), alpha);
        u32 riv_gold = scale_alpha(OV_RGBA(246, 214, 128, 250), alpha);
        for (int iy = 0; iy < 2; iy++)
            for (int ix = 0; ix < 2; ix++) {
                ov_diamond(cx[ix], cy[iy], rv, riv_dark);
                ov_diamond(cx[ix], cy[iy], rv * 0.62f, riv_gold);
            }
    }
}

void ov_pill_badge(float x, float y, float w, float h, u32 fill_rgba, u32 border_rgba, float alpha)
{
    ensure_atlas();
    if (g_state <= 0 || w <= 2.0f || h <= 2.0f || alpha <= 0.01f)
        return;
    float r = fminf(h * 0.44f, w * 0.44f);
    ov_rrect(x, y + 1.0f, w, h, r, scale_alpha(OV_RGBA(16, 8, 3, 120), alpha));
    ov_rrect(x, y, w, h, r, scale_alpha(fill_rgba, alpha));
    if ((border_rgba >> 24) != 0u)
        ov_rrect_border(x, y, w, h, r, 1.5f, scale_alpha(border_rgba, alpha));
}

void ov_vignette(int win_w, int win_h, float edge_px, u32 dark_rgba, u32 glow_rgba, float alpha)
{
    ensure_atlas();
    if (g_state <= 0 || win_w <= 0 || win_h <= 0 || edge_px <= 1.0f || alpha <= 0.01f)
        return;
    const int *sr = g_sh_rect[SH_EDGE_GRAD];
    float u0 = ((float)sr[0] + 1.5f) / ATLAS;            // alpha = 1.0
    float u1 = ((float)(sr[0] + sr[2]) - 1.5f) / ATLAS;  // alpha = 0.0
    float vm = ((float)sr[1] + (float)sr[3] * 0.5f) / ATLAS;
    float W = (float)win_w, H = (float)win_h;

    if ((dark_rgba >> 24) != 0u) {
        float ex = fminf(edge_px, W * 0.48f), ey = fminf(edge_px, H * 0.48f);
        u32 dc = scale_alpha(dark_rgba, alpha);
        // Левый, правый, верхний и нижний края градиентом к центру
        quad4(0, 0, u0, vm, ex, 0, u1, vm, 0, H, u0, vm, ex, H, u1, vm, dc);
        quad4(W - ex, 0, u1, vm, W, 0, u0, vm, W - ex, H, u1, vm, W, H, u0, vm, dc);
        quad4(0, 0, u0, vm, W, 0, u0, vm, 0, ey, u1, vm, W, ey, u1, vm, dc);
        quad4(0, H - ey, u1, vm, W, H - ey, u1, vm, 0, H, u0, vm, W, H, u0, vm, dc);
    }
    if ((glow_rgba >> 24) != 0u) {
        float gx = fminf(edge_px * 0.56f, W * 0.35f), gy = fminf(edge_px * 0.56f, H * 0.35f);
        u32 gc = scale_alpha(glow_rgba, alpha);
        quad4(0, 0, u0, vm, gx, 0, u1, vm, 0, H, u0, vm, gx, H, u1, vm, gc);
        quad4(W - gx, 0, u1, vm, W, 0, u0, vm, W - gx, H, u1, vm, W, H, u0, vm, gc);
        quad4(0, 0, u0, vm, W, 0, u0, vm, 0, gy, u1, vm, W, gy, u1, vm, gc);
        quad4(0, H - gy, u1, vm, W, H - gy, u1, vm, 0, H, u0, vm, W, H, u0, vm, gc);
    }
}

void ov_potion_flask(float cx, float cy, float size, int is_drink, u32 liquid_rgba, float alpha, int selected)
{
    ensure_atlas();
    if (g_state <= 0 || size <= 2.0f || alpha <= 0.01f)
        return;
    int sh_liq = is_drink ? SH_FLASK_ROUND_LIQUID : SH_FLASK_VIAL_LIQUID;
    int sh_gls = is_drink ? SH_FLASK_ROUND_GLASS : SH_FLASK_VIAL_GLASS;
    int sh_crk = is_drink ? SH_FLASK_ROUND_CORK : SH_FLASK_VIAL_CORK;
    int sh_shn = is_drink ? SH_FLASK_ROUND_SHINE : SH_FLASK_VIAL_SHINE;

    float x = cx - size * 0.5f, y = cy - size * 0.5f;
    // 1. Мягкая магическая аура в цвет зелья позади колбы
    float glow_r = size * (selected ? 0.72f : 0.54f);
    u32 glow_c = (liquid_rgba & 0x00FFFFFFu) | ((u32)(selected ? 128u : 68u) << 24);
    ov_glow(cx, cy + size * 0.08f, glow_r, glow_r, scale_alpha(glow_c, alpha));

    // 2. Тёплая падающая тень силуэта колбы
    float sh_off = fmaxf(size * 0.045f, 1.2f);
    u32 sh_col = scale_alpha(OV_RGBA(16, 8, 3, 150), alpha);
    sprite(sh_liq, x + sh_off, y + sh_off * 1.2f, size, size, sh_col);
    sprite(sh_gls, x + sh_off, y + sh_off * 1.2f, size, size, sh_col);

    // 3. Цветная жидкость + светящееся ядро зелья внутри колбы
    sprite(sh_liq, x, y, size, size, scale_alpha(liquid_rgba, alpha));
    u32 core_r = ((liquid_rgba & 0xFFu) + 255u) / 2u;
    u32 core_g = (((liquid_rgba >> 8) & 0xFFu) + 255u) / 2u;
    u32 core_b = (((liquid_rgba >> 16) & 0xFFu) + 255u) / 2u;
    ov_glow(cx, cy + size * 0.14f, size * 0.24f, size * 0.20f,
            scale_alpha(OV_RGBA(core_r, core_g, core_b, selected ? 145 : 95), alpha));

    // 4. Деревянная пробка и верёвочка на горлышке
    sprite(sh_crk, x, y, size, size, scale_alpha(OV_RGBA(192, 136, 74, 255), alpha));

    // 5. Хрустальный контур стекла и лёгкий объём горлышка
    u32 glass_c = selected ? OV_RGBA(255, 248, 228, 250) : OV_RGBA(242, 232, 210, 228);
    sprite(sh_gls, x, y, size, size, scale_alpha(glass_c, alpha));

    // 6. Яркий блик стекла и магические пузырьки
    sprite(sh_shn, x, y, size, size, scale_alpha(OV_RGBA(255, 253, 244, selected ? 250 : 215), alpha));
}

// ---------------------------------------------------------------- индикатор сохранения и подсказка пропуска
static _Atomic u64 g_save_start_ns;
static _Atomic u64 g_save_until_ns;
static _Atomic u64 g_skip_bump_ns;
static int g_skip_was_active;
static u64 g_skip_start_ns;

void ov_notify_save(void)
{
    u64 now = rt_ticks_ns();
    atomic_store_explicit(&g_save_start_ns, now, memory_order_relaxed);
    atomic_store_explicit(&g_save_until_ns, now + 1800000000ull, memory_order_release);
}

void ov_draw_save_badge(int win_w, int win_h, int rus)
{
    u64 until = atomic_load_explicit(&g_save_until_ns, memory_order_acquire);
    if (!until || win_w <= 0 || win_h <= 0)
        return;
    u64 now = rt_ticks_ns();
    if (now >= until) {
        atomic_compare_exchange_strong_explicit(&g_save_until_ns, &until, 0ull, memory_order_relaxed,
                                                memory_order_relaxed);
        return;
    }
    u64 start = atomic_load_explicit(&g_save_start_ns, memory_order_relaxed);
    float elapsed = now > start ? (float)(now - start) * 1e-9f : 0.0f;
    float left = (float)(until - now) * 1e-9f;
    float alpha = left < 0.45f ? left / 0.45f : 1.0f;
    alpha = ov_clampf(alpha, 0.0f, 1.0f);
    if (alpha <= 0.01f)
        return;

    const char *label = rus ? "Сохранение..." : "Saving...";
    float sc = ov_clampf((float)win_h / 720.0f, 0.65f, 1.55f);
    float th = 19.0f * sc;
    float ring_r = 10.5f * sc;
    float pad_x = 22.0f * sc, pad_y = 10.5f * sc, gap = 11.0f * sc;
    float tw = ov_text_width(th, label);
    float bw = pad_x * 2.0f + ring_r * 2.0f + gap + tw;
    float bh = (ring_r * 2.0f > th ? ring_r * 2.0f : th) + pad_y * 2.0f;
    float margin_x = (float)win_w * 0.022f;
    float margin_y = (float)win_h * 0.022f;
    float bx = (float)win_w - margin_x - bw;
    float by = (float)win_h - margin_y - bh;

    // Сказочная деревянная табличка-свиток с золотой рамкой и угловыми заклёпками
    ov_wood_panel(bx, by, bw, bh, 10.0f * sc, alpha, OV_RGBA(222, 178, 86, 245), 1);

    // Вращающееся золотисто-изумрудное магическое кольцо с искорками
    float rcx = bx + pad_x + ring_r, rcy = by + bh * 0.5f;
    float a0 = 0.85f + elapsed * 4.8f;
    ov_glow(rcx, rcy, ring_r * 1.55f, ring_r * 1.55f, scale_alpha(OV_RGBA(126, 204, 72, 95), alpha));
    ov_ring_sector(rcx, rcy, ring_r * 0.62f, ring_r, 0.0f, 6.2831853f, 22,
                   scale_alpha(OV_RGBA(146, 108, 46, 90), alpha));
    ov_ring_sector(rcx, rcy, ring_r * 0.60f, ring_r, a0, a0 + 2.4f, 14,
                   scale_alpha(OV_RGBA(146, 218, 84, 245), alpha));
    ov_ring_sector(rcx, rcy, ring_r * 0.60f, ring_r, a0 + 1.5f, a0 + 2.6f, 8,
                   scale_alpha(OV_RGBA(248, 216, 118, 255), alpha));

    // Две мерцающие магические искорки на орбите кольца
    float sp1 = 0.55f + 0.45f * sinf(elapsed * 7.5f);
    float sp2 = 0.55f + 0.45f * cosf(elapsed * 6.2f);
    float head_x = rcx + cosf(a0 + 2.55f) * ring_r * 0.85f;
    float head_y = rcy + sinf(a0 + 2.55f) * ring_r * 0.85f;
    ov_sparkle(head_x, head_y, (5.5f + 2.2f * sp1) * sc, scale_alpha(OV_RGBA(255, 244, 184, 250), alpha));
    ov_sparkle(rcx - ring_r * 0.72f, rcy - ring_r * 0.72f, (4.2f + 1.8f * sp2) * sc,
               scale_alpha(OV_RGBA(182, 238, 118, 220), alpha * sp2));

    float tx = rcx + ring_r + gap;
    ov_text_storybook(tx, ov_text_vcenter_y(rcy, th), th, OV_RGBA(250, 240, 214, 255), alpha, label);
}

void ov_notify_skip_activity(void)
{
    atomic_store_explicit(&g_skip_bump_ns, rt_ticks_ns(), memory_order_release);
}

void ov_draw_skip_hint(int win_w, int win_h, int active, int rus)
{
    if (!active) {
        g_skip_was_active = 0;
        return;
    }
    if (win_w <= 0 || win_h <= 0)
        return;
    u64 now = rt_ticks_ns();
    if (!g_skip_was_active) {
        g_skip_was_active = 1;
        g_skip_start_ns = now;
    }
    float age_start = now > g_skip_start_ns ? (float)(now - g_skip_start_ns) * 1e-9f : 0.0f;
    u64 bump = atomic_load_explicit(&g_skip_bump_ns, memory_order_acquire);
    float age_bump = (bump >= g_skip_start_ns && now >= bump) ? (float)(now - bump) * 1e-9f : 1e9f;

    float a_start = age_start < 3.0f ? (age_start > 2.5f ? (3.0f - age_start) * 2.0f : 1.0f) : 0.0f;
    float a_bump = age_bump < 2.5f ? (age_bump > 2.0f ? (2.5f - age_bump) * 2.0f : 1.0f) : 0.0f;
    float alpha = a_start > a_bump ? a_start : a_bump;
    alpha = ov_clampf(alpha, 0.0f, 1.0f);
    if (alpha <= 0.01f)
        return;

    const char *label = rus ? "Пропустить" : "Skip";
    float ih = ov_clampf((float)win_h * 0.034f, 18.0f, 44.0f);
    float th = ih * 0.82f, gap = ih * 0.34f;
    float margin_x = (float)win_w * 0.024f, margin_y = (float)win_h * 0.024f;
    float iw = ov_icon_width(ih, OV_MINUS);
    float tw = ov_text_width(th, label);
    float x = (float)win_w - margin_x - (iw + gap + tw);
    float cy = (float)win_h - margin_y - ih * 0.5f;

    x += ov_icon_alpha(x, cy - ih * 0.5f, ih, OV_MINUS, alpha) + gap;
    ov_text_storybook(x, ov_text_vcenter_y(cy, th), th, OV_RGBA(250, 240, 214, 255), alpha, label);
}

// ---------------------------------------------------------------- текст и тёплые книжные значки кнопок Switch
float ov_text_width(float h, const char *s)
{
    if (!s)
        return 0;
    ensure_atlas();
    float k = h / FONT_PX, w = 0;
    while (g_have_font && *s) {
        int idx = glyph_idx(utf8_next(&s));
        if (idx >= 0 && g_gl[idx].valid)
            w += g_gl[idx].adv * k;
    }
    return w;
}

float ov_text(float x, float y, float h, u32 rgba, const char *s)
{
    if (!s || (rgba >> 24) == 0u)
        return 0;
    ensure_atlas();
    if (g_state <= 0 || !g_have_font)
        return 0;
    float k = h / FONT_PX, pen = x, base = y + g_ascent * k;
    while (*s) {
        int idx = glyph_idx(utf8_next(&s));
        if (idx < 0 || !g_gl[idx].valid)
            continue;
        const ov_glyph *g = &g_gl[idx];
        if (g->w > 0)
            quad(pen + g->bx * k, base - g->by * k, pen + (g->bx + g->w) * k, base + (g->h - g->by) * k, g->u0, g->v0,
                 g->u1, g->v1, rgba);
        pen += g->adv * k;
    }
    return pen - x;
}

// надпись по центру (cx, cy): по ширине и по высоте заглавных
static void text_centered(float cx, float cy, float h, u32 rgba, const char *s)
{
    float k = h / FONT_PX, base = cy + g_cap * k / 2.0f;
    ov_text(cx - ov_text_width(h, s) / 2.0f, base - g_ascent * k, h, rgba, s);
}

static const struct {
    const char *label;
    float w;  // ширина в долях высоты
} g_btn[OV_BUTTON_N] = {
    [OV_A] = {"A", 1}, [OV_B] = {"B", 1}, [OV_X] = {"X", 1}, [OV_Y] = {"Y", 1}, [OV_L] = {"L", 1.6f},
    [OV_R] = {"R", 1.6f}, [OV_ZL] = {"ZL", 1.9f}, [OV_ZR] = {"ZR", 1.9f}, [OV_PLUS] = {"", 1}, [OV_MINUS] = {"", 1},
    [OV_LSTICK] = {"L", 1}, [OV_RSTICK] = {"R", 1}, [OV_DPAD] = {"", 1}, [OV_DPAD_UP] = {"", 1},
    [OV_DPAD_DOWN] = {"", 1}, [OV_DPAD_LEFT] = {"", 1}, [OV_DPAD_RIGHT] = {"", 1},
};

float ov_icon_width(float h, ov_button b) { return b < OV_BUTTON_N ? g_btn[b].w * h : 0; }

float ov_icon_alpha(float x, float y, float h, ov_button b, float alpha)
{
    ensure_atlas();
    if (g_state <= 0 || b >= OV_BUTTON_N || h <= 0.0f)
        return 0;
    float w = g_btn[b].w * h;
    alpha = ov_clampf(alpha, 0.0f, 1.0f);
    if (alpha <= 0.01f)
        return w;

    // Сказочно-пергаментная кнопка: мягкая тень эспрессо, тёплый бронзово-латунный ободок, кремово-пергаментная
    // шапка (#F4E8CE), чернила тёмного ореха (#28180B) и янтарно-золотой акцент
    const u32 shadow = scale_alpha(OV_RGBA(20, 10, 4, 170), alpha);
    const u32 rim = scale_alpha(OV_RGBA(154, 114, 48, 255), alpha);
    const u32 face = scale_alpha(OV_RGBA(244, 232, 206, 255), alpha);
    const u32 hi = scale_alpha(OV_RGBA(255, 250, 238, 125), alpha);
    const u32 ink = scale_alpha(OV_RGBA(40, 24, 11, 255), alpha);
    const u32 accent = scale_alpha(OV_RGBA(232, 162, 34, 255), alpha);

    float cx = x + w * 0.5f, cy = y + h * 0.5f;
    float sh = fmaxf(h * 0.06f, 1.0f);
    float bdr = fmaxf(h * 0.065f, 1.1f);

    switch (b) {
    case OV_L: case OV_R: case OV_ZL: case OV_ZR:
        sprite(SH_PILL, x + sh * 0.7f, y + sh, w, h, shadow);
        sprite(SH_PILL, x, y, w, h, rim);
        sprite(SH_PILL, x + bdr, y + bdr, w - 2.0f * bdr, h - 2.0f * bdr, face);
        sprite(SH_PILL, x + bdr * 1.4f, y + bdr * 1.15f, w - 2.8f * bdr, (h - 2.0f * bdr) * 0.46f, hi);
        text_centered(cx, cy, h * 0.56f, ink, g_btn[b].label);
        break;
    case OV_PLUS: case OV_MINUS:
        sprite(SH_DISC, x + sh * 0.7f, y + sh, h, h, shadow);
        sprite(SH_DISC, x, y, h, h, rim);
        sprite(SH_DISC, x + bdr, y + bdr, h - 2.0f * bdr, h - 2.0f * bdr, face);
        ov_rect(cx - h * 0.24f, cy - h * 0.065f, h * 0.48f, h * 0.13f, ink);
        if (b == OV_PLUS)
            ov_rect(cx - h * 0.065f, cy - h * 0.24f, h * 0.13f, h * 0.48f, ink);
        break;
    case OV_LSTICK: case OV_RSTICK:
        sprite(SH_DISC, x + sh * 0.7f, y + sh, h, h, shadow);
        sprite(SH_DISC, x, y, h, h, rim);
        sprite(SH_DISC, x + bdr, y + bdr, h - 2.0f * bdr, h - 2.0f * bdr, face);
        sprite(SH_RING, x + h * 0.16f, y + h * 0.16f, h * 0.68f, h * 0.68f, scale_alpha(OV_RGBA(120, 84, 34, 225), alpha));
        text_centered(cx, cy, h * 0.40f, ink, g_btn[b].label);
        break;
    case OV_DPAD: case OV_DPAD_UP: case OV_DPAD_DOWN: case OV_DPAD_LEFT: case OV_DPAD_RIGHT: {
        sprite(SH_CROSS, x + sh * 0.7f, y + sh, h, h, shadow);
        sprite(SH_CROSS, x, y, h, h, rim);
        sprite(SH_CROSS, x + bdr * 0.75f, y + bdr * 0.75f, h - 1.5f * bdr, h - 1.5f * bdr, face);
        // Центральная ямочка крестовины
        sprite(SH_DISC, cx - h * 0.09f, cy - h * 0.09f, h * 0.18f, h * 0.18f,
               scale_alpha(OV_RGBA(176, 146, 98, 175), alpha));
        static const float off[5][2] = {{0, 0}, {0, -0.30f}, {0, 0.30f}, {-0.30f, 0}, {0.30f, 0}};
        const float *o = off[b - OV_DPAD];
        if (b != OV_DPAD) {
            sprite(SH_DISC, cx + o[0] * h - h * 0.13f, cy + o[1] * h - h * 0.13f, h * 0.26f, h * 0.26f, ink);
            sprite(SH_DISC, cx + o[0] * h - h * 0.10f, cy + o[1] * h - h * 0.10f, h * 0.20f, h * 0.20f, accent);
        }
        break;
    }
    default:
        sprite(SH_DISC, x + sh * 0.7f, y + sh, h, h, shadow);
        sprite(SH_DISC, x, y, h, h, rim);
        sprite(SH_DISC, x + bdr, y + bdr, h - 2.0f * bdr, h - 2.0f * bdr, face);
        sprite(SH_DISC, x + h * 0.18f, y + bdr * 1.15f, h * 0.64f, h * 0.34f, hi);
        text_centered(cx, cy, h * 0.58f, ink, g_btn[b].label);
        break;
    }
    return w;
}

float ov_icon(float x, float y, float h, ov_button b) { return ov_icon_alpha(x, y, h, b, 1.0f); }

// ---------------------------------------------------------------- рисование (поток рендера)
static GLuint g_prog, g_vao, g_vbo, g_tex;
static GLint g_loc_size, g_loc_flip_y;
static int g_gl_inited;

static GLuint shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    const char *srcs[3] = {SNX_GLSL_HEADER, SNX_GLSL_PRECISION, src};
    glShaderSource(s, 3, srcs, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "[overlay] shader: %s\n", log);
    }
    return s;
}

static void gl_init(void)
{
    static const char vs[] = "layout(location = 0) in vec2 p;\n"
                             "layout(location = 1) in vec2 t;\n"
                             "layout(location = 2) in vec4 c;\n"
                             "uniform vec2 size;\n"
                             "uniform float flip_y;\n"
                             "out vec2 vt;\n"
                             "out vec4 vc;\n"
                             "void main() { vt = t; vc = c;\n"
                             "  gl_Position = vec4(p.x / size.x * 2.0 - 1.0, (p.y / size.y * 2.0 - 1.0) * flip_y, 0.0, 1.0); }\n";
    static const char fs[] = "in vec2 vt;\n"
                             "in vec4 vc;\n"
                             "uniform sampler2D tex;\n"
                             "out vec4 o;\n"
                             "void main() { o = vec4(vc.rgb, vc.a * texture(tex, vt).r); }\n";
    g_prog = glCreateProgram();
    GLuint v = shader(GL_VERTEX_SHADER, vs), f = shader(GL_FRAGMENT_SHADER, fs);
    glAttachShader(g_prog, v);
    glAttachShader(g_prog, f);
    glLinkProgram(g_prog);
    glDeleteShader(v);
    glDeleteShader(f);
    g_loc_size = glGetUniformLocation(g_prog, "size");
    g_loc_flip_y = glGetUniformLocation(g_prog, "flip_y");
    glGenVertexArrays(1, &g_vao);
    glGenBuffers(1, &g_vbo);
    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(ov_vert), (void *)0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(ov_vert), (void *)8);
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(ov_vert), (void *)16);
    glGenTextures(1, &g_tex);
    glBindTexture(GL_TEXTURE_2D, g_tex);
    GLint unpack_al = 4, unpack_row = 0;
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack_al);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &unpack_row);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, ATLAS, ATLAS, 0, GL_RED, GL_UNSIGNED_BYTE, g_atlas);
    glPixelStorei(GL_UNPACK_ALIGNMENT, unpack_al);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, unpack_row);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    free(g_atlas);
    g_atlas = NULL;
}

// Сразу после ov_flush в d3d8_present перебиндивается DRAW_FRAMEBUFFER=0, сбрасываются scissor/colorMask/clearColor
// и инвалидируется кеш состояния кадра (g_applied_gen = 0xFFFFFFFFu), поэтому 22 glGet*/glIsEnabled на каждый кадр
// не нужны. Сохраняем только привязки VAO/программы/текстуры и явно выключаем смешивание, чтобы не мешать выводу кадра.
static void x_draw(void *arg)
{
    const ov_batch *b = arg;
    GLint prog, vao, active, tex, samp;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    glGetIntegerv(GL_SAMPLER_BINDING, &samp);

    if (!g_gl_inited) {
        gl_init();
        g_gl_inited = 1;
    }
    if (g_prog) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, b->fbo);
        glViewport(0, 0, b->w, b->h);
        glUseProgram(g_prog);
        glUniform2f(g_loc_size, (float)b->w, (float)b->h);
        // FBO игры хранится сверху вниз (flip_y=+1), окно GL (fbo=0) — снизу вверх (flip_y=-1)
        glUniform1f(g_loc_flip_y, b->fbo == 0 ? -1.0f : 1.0f);
        glBindVertexArray(g_vao);
        glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(sizeof(ov_vert) * (size_t)b->n), b + 1, GL_STREAM_DRAW);
        glBindTexture(GL_TEXTURE_2D, g_tex);
        glBindSampler(0, 0);
        glEnable(GL_BLEND);
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        glBlendEquation(GL_FUNC_ADD);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_POLYGON_OFFSET_FILL);
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDrawArrays(GL_TRIANGLES, 0, b->n);
        glDisable(GL_BLEND);
    }

    glBindSampler(0, (GLuint)samp);
    glBindTexture(GL_TEXTURE_2D, (GLuint)tex);
    glActiveTexture((GLenum)active);
    glBindVertexArray((GLuint)vao);
    glUseProgram((GLuint)prog);
}

void ov_set_draw_hook(void (*fn)(int w, int h))
{
    atomic_store_explicit(&g_draw_hook, fn, memory_order_release);
}

void ov_flush(u32 fbo, int w, int h)
{
    ov_draw_hook_fn hook = atomic_load_explicit(&g_draw_hook, memory_order_acquire);
    if (hook)
        hook(w, h);
    if (g_state <= 0 || !g_nv)
        return;
    g_batch.hdr = (ov_batch){fbo, w, h, g_nv};
    size_t size = sizeof(ov_batch) + sizeof(ov_vert) * (size_t)g_nv;
    cs_async(x_draw, &g_batch, size);
    g_nv = 0;
}
