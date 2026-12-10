// Синтетический тест честного 16:9 HUD (UCanvas::DrawTile, WrappedPrint, MasterProcessPostRender),
// хука сохранения snx_save_notify_hook, сброса состояния d3d8 (vs/ps/base_vertex/light_set),
// режима 1600x900 в EnumAdapterModes и дебаунса смены режима экрана (plat_poll_mode_change).
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "platform/platform.h"
#include "runtime/abi.h"
#include "runtime/heap.h"
#include "runtime/hle/bink.h"
#include "runtime/hle/d3d8.h"
#include "runtime/hle/d3d8_int.h"
#include "runtime/rt.h"
#include "runtime/vmem.h"

extern void ovr_engine_master_post_render(CPU *c);
extern void ovr_engine_canvas_draw_tile(CPU *c);
extern void ovr_engine_canvas_wrapped_print(CPU *c);
extern void ovr_engine_save_game(CPU *c);
extern void (*snx_save_notify_hook)(void);
extern void d3d8_dev_reset_defaults(d3ddev *d);
extern void hle_d3d8_Direct3DCreate8(CPU *c);

static int g_fails;

#define CHECK(cond, ...)                                                                                             \
    do {                                                                                                             \
        if (!(cond)) {                                                                                               \
            if (g_fails++ < 48) {                                                                                    \
                printf("FAIL (%s:%d): ", __FILE__, __LINE__);                                                        \
                printf(__VA_ARGS__);                                                                                 \
                printf("\n");                                                                                        \
            }                                                                                                        \
        }                                                                                                            \
    } while (0)

#define NEAR(a, b, eps) (fabsf((a) - (b)) <= (eps))

#define CANVAS_CURX 0x48u
#define CANVAS_SIZEX 0x64u
#define CANVAS_SIZEY 0x68u

// ---------------------------------------------------------------- моки оригиналов Engine.dll
#ifdef SNX_PIN
// В сборке с SNX_PIN (linux-arm64 / Switch) оверрайды вызывают ovr_orig_* через rt_pin_enter (runtime/rt.c),
// который грузит w19..w26 из CPU *c перед вызовом и записывает w19..w26 обратно в CPU *c после возврата.
// Обычный C-мок меняет поля c->esp в памяти и сохраняет старые w19..w26, поэтому нужен переходник.
#define DEFINE_PIN_MOCK(pin_fn, body_fn)                                                                              \
    extern void pin_fn(CPU *c);                                                                                       \
    __asm__(".text\n"                                                                                                 \
            ".global " #pin_fn "\n"                                                                                   \
            ".type " #pin_fn ", %function\n"                                                                          \
            ".p2align 2\n"                                                                                            \
            #pin_fn ":\n"                                                                                             \
            "    stp x29, x30, [sp, #-32]!\n"                                                                         \
            "    mov x29, sp\n"                                                                                       \
            "    str x0, [sp, #16]\n"                                                                                 \
            "    stp w19, w20, [x0]\n"                                                                                \
            "    stp w21, w22, [x0, #8]\n"                                                                            \
            "    stp w23, w24, [x0, #16]\n"                                                                           \
            "    stp w25, w26, [x0, #24]\n"                                                                           \
            "    bl " #body_fn "\n"                                                                                   \
            "    ldr x0, [sp, #16]\n"                                                                                 \
            "    ldp w19, w20, [x0]\n"                                                                                \
            "    ldp w21, w22, [x0, #8]\n"                                                                            \
            "    ldp w23, w24, [x0, #16]\n"                                                                           \
            "    ldp w25, w26, [x0, #24]\n"                                                                           \
            "    ldp x29, x30, [sp], #32\n"                                                                           \
            "    ret\n"                                                                                               \
            ".size " #pin_fn ", .-" #pin_fn "\n")
#define PIN_MOCK_SYM(pin_fn, body_fn) pin_fn
#else
#define DEFINE_PIN_MOCK(pin_fn, body_fn) extern void body_fn(CPU *c)
#define PIN_MOCK_SYM(pin_fn, body_fn) body_fn
#endif

static float g_got_x, g_got_y, g_got_xl, g_got_yl;
static int g_draw_tile_calls;

void mock_draw_tile_body(CPU *c)
{
    g_draw_tile_calls++;
    g_got_x = rdf32(g_mem, c->esp + 0x08u);
    g_got_y = rdf32(g_mem, c->esp + 0x0cu);
    g_got_xl = rdf32(g_mem, c->esp + 0x10u);
    g_got_yl = rdf32(g_mem, c->esp + 0x14u);
    c->esp += 0x4cu;  // thiscall: ret 0x48
}
DEFINE_PIN_MOCK(mock_draw_tile_pin, mock_draw_tile_body);

static s32 g_mock_measure_xl = 40;
static float g_mock_glyph_w = 16.0f;

static void call_draw_tile(u32 canvas, float x, float y, float xl, float yl);

void mock_wrapped_print_body(CPU *c)
{
    u32 canvas = c->ecx;
    u32 style = rd32(g_mem, c->esp + 0x04u);
    u32 xl_ptr = rd32(g_mem, c->esp + 0x08u);
    u32 yl_ptr = rd32(g_mem, c->esp + 0x0cu);
    if (style == 0u) {
        if (xl_ptr)
            wr32(g_mem, xl_ptr, (u32)g_mock_measure_xl);
        if (yl_ptr)
            wr32(g_mem, yl_ptr, 24u);
    } else {
        // Симулируем отрисовку первого глифа строки в позиции CurX через UCanvas::DrawTile
        float cur_x = rdf32(g_mem, canvas + CANVAS_CURX);
        call_draw_tile(canvas, cur_x, 50.0f, g_mock_glyph_w, 24.0f);
    }
    c->esp += 0x24u;  // thiscall: ret 0x20
}
DEFINE_PIN_MOCK(mock_wrapped_print_pin, mock_wrapped_print_body);

static int g_gui_draw_inside;
static float g_gui_in_x, g_gui_in_xl;

void mock_master_post_render_body(CPU *c)
{
    u32 canvas = rd32(g_mem, c->esp + 0x04u);
    if (g_gui_draw_inside)
        call_draw_tile(canvas, g_gui_in_x, 100.0f, g_gui_in_xl, 40.0f);
    c->esp += 0x08u;  // thiscall: ret 4
}
DEFINE_PIN_MOCK(mock_master_post_render_pin, mock_master_post_render_body);

static int g_save_seq;
static int g_save_orig_step;
static int g_save_hook_step;

void mock_save_game_body(CPU *c)
{
    g_save_orig_step = ++g_save_seq;
    c->esp += 0x08u;  // thiscall: ret 4
}
DEFINE_PIN_MOCK(mock_save_game_pin, mock_save_game_body);

static void on_save_notify(void) { g_save_hook_step = ++g_save_seq; }

void (*const ovr_orig_ovr_engine_canvas_draw_tile)(CPU *c) = PIN_MOCK_SYM(mock_draw_tile_pin, mock_draw_tile_body);
void (*const ovr_orig_ovr_engine_canvas_wrapped_print)(CPU *c) =
    PIN_MOCK_SYM(mock_wrapped_print_pin, mock_wrapped_print_body);
void (*const ovr_orig_ovr_engine_master_post_render)(CPU *c) =
    PIN_MOCK_SYM(mock_master_post_render_pin, mock_master_post_render_body);
void (*const ovr_orig_ovr_engine_save_game)(CPU *c) = PIN_MOCK_SYM(mock_save_game_pin, mock_save_game_body);
void (*const ovr_orig_ovr_engine_camera_matrices)(CPU *c) = PIN_MOCK_SYM(mock_save_game_pin, mock_save_game_body);
void (*const ovr_orig_ovr_engine_flush)(CPU *c) = PIN_MOCK_SYM(mock_save_game_pin, mock_save_game_body);

// ---------------------------------------------------------------- хелперы вызовов
static u32 g_stack_top = 0x00040000u;

static void set_canvas(u32 canvas, s32 w, s32 h, float cur_x)
{
    memset(g_mem + canvas, 0, 0x80u);
    wrf32(g_mem, canvas + CANVAS_CURX, cur_x);
    wr32(g_mem, canvas + CANVAS_SIZEX, (u32)w);
    wr32(g_mem, canvas + CANVAS_SIZEY, (u32)h);
}

static void wr_utf16(u32 va, const char *ascii)
{
    u32 i = 0;
    for (; ascii[i]; i++)
        wr16(g_mem, va + i * 2u, (u16)(u8)ascii[i]);
    wr16(g_mem, va + i * 2u, 0u);
}

static void call_draw_tile(u32 canvas, float x, float y, float xl, float yl)
{
    CPU c;
    memset(&c, 0, sizeof c);
    // Вложенные вызовы (из mock_wrapped_print / mock_master_post_render) сдвигают стек вниз
    u32 sp = g_stack_top - 0x80u;
    g_stack_top = sp;
    c.ecx = canvas;
    c.esp = sp;
    wr32(g_mem, sp + 0x00u, 0x12000001u);
    wr32(g_mem, sp + 0x04u, 0x00050000u);  // UMaterial*
    wrf32(g_mem, sp + 0x08u, x);
    wrf32(g_mem, sp + 0x0cu, y);
    wrf32(g_mem, sp + 0x10u, xl);
    wrf32(g_mem, sp + 0x14u, yl);
    ovr_engine_canvas_draw_tile(&c);
    CHECK(c.esp == sp + 0x4cu, "DrawTile esp mismatch: %08x != %08x", c.esp, sp + 0x4cu);
    g_stack_top = sp + 0x80u;
}

static void call_wrapped_print(u32 canvas, u32 style, u32 xl_ptr, u32 yl_ptr, u32 center, u32 text_va)
{
    CPU c;
    memset(&c, 0, sizeof c);
    u32 sp = g_stack_top - 0x80u;
    g_stack_top = sp;
    c.ecx = canvas;
    c.esp = sp;
    wr32(g_mem, sp + 0x00u, 0x12000002u);
    wr32(g_mem, sp + 0x04u, style);
    wr32(g_mem, sp + 0x08u, xl_ptr);
    wr32(g_mem, sp + 0x0cu, yl_ptr);
    wr32(g_mem, sp + 0x10u, 0x00060000u);  // UFont*
    wrf32(g_mem, sp + 0x14u, 1.0f);
    wrf32(g_mem, sp + 0x18u, 1.0f);
    wr32(g_mem, sp + 0x1cu, center);
    wr32(g_mem, sp + 0x20u, text_va);
    ovr_engine_canvas_wrapped_print(&c);
    CHECK(c.esp == sp + 0x24u, "WrappedPrint esp mismatch: %08x != %08x", c.esp, sp + 0x24u);
    g_stack_top = sp + 0x80u;
}

static void call_master_post_render(u32 master, u32 canvas)
{
    CPU c;
    memset(&c, 0, sizeof c);
    u32 sp = g_stack_top - 0x80u;
    g_stack_top = sp;
    c.ecx = master;
    c.esp = sp;
    wr32(g_mem, sp + 0x00u, 0x12000003u);
    wr32(g_mem, sp + 0x04u, canvas);
    ovr_engine_master_post_render(&c);
    CHECK(c.esp == sp + 0x08u, "MasterProcessPostRender esp mismatch: %08x != %08x", c.esp, sp + 0x08u);
    g_stack_top = sp + 0x80u;
}

// ---------------------------------------------------------------- тесты
static void test_hud_items_16x9(u32 canvas)
{
    const float W = 1280.0f, H = 720.0f, inv_k = 0.75f;
    set_canvas(canvas, 1280, 720, 0.0f);
    ovr_hud_frame_reset();
    rt_menu_aspect_4x3 = 0;
    d3d8_set_hud_aspect(1);

    // 1. HudItemHealthBar (LEFT): портрет 512/800 с прозрачным хвостом до 0.665*W и полоса здоровья
    float x = 0.025f * W, xl = 0.64f * W;
    call_draw_tile(canvas, x, 20.0f, xl, 128.0f);
    CHECK(NEAR(g_got_x, x * inv_k, 1e-3f) && NEAR(g_got_xl, xl * inv_k, 1e-3f),
          "HealthBar icon LEFT: got (%.2f, %.2f) want (%.2f, %.2f)", g_got_x, g_got_xl, x * inv_k, xl * inv_k);

    x = 0.11125f * W;
    xl = 0.30f * W;
    call_draw_tile(canvas, x, 40.0f, xl, 24.0f);
    CHECK(NEAR(g_got_x, x * inv_k, 1e-3f) && NEAR(g_got_xl, xl * inv_k, 1e-3f),
          "HealthBar bar LEFT: got (%.2f, %.2f)", g_got_x, g_got_xl);

    // 2. HudItemHealthBoss / HudItemHealthBossPib (LEFT): u0=0.10..0.175
    x = 0.10f * W;
    xl = 0.64f * W;
    call_draw_tile(canvas, x, 110.0f, xl, 96.0f);
    CHECK(NEAR(g_got_x, x * inv_k, 1e-3f) && NEAR(g_got_xl, xl * inv_k, 1e-3f),
          "HealthBoss icon LEFT: got (%.2f, %.2f)", g_got_x, g_got_xl);

    x = 0.175f * W;
    xl = 0.35375f * W;
    call_draw_tile(canvas, x, 130.0f, xl, 20.0f);
    CHECK(NEAR(g_got_x, x * inv_k, 1e-3f) && NEAR(g_got_xl, xl * inv_k, 1e-3f),
          "HealthBoss bar LEFT: got (%.2f, %.2f)", g_got_x, g_got_xl);

    // 3. Правый кластер: HudItemPotion (517/1024), SHHudPotionTimer / SHHudGameTimer (0.525), HudItemCoins (738/1024)
    float pot_x = (517.0f / 1024.0f) * W, pot_xl = (256.0f / 1024.0f) * W;
    call_draw_tile(canvas, pot_x, 16.0f, pot_xl, 96.0f);
    float pot_nx = g_got_x;
    float want_pot_x = W - (W - pot_x) * inv_k;
    CHECK(NEAR(g_got_x, want_pot_x, 1e-3f) && NEAR(g_got_xl, pot_xl * inv_k, 1e-3f),
          "HudItemPotion RIGHT: got (%.2f, %.2f) want (%.2f, %.2f)", g_got_x, g_got_xl, want_pot_x, pot_xl * inv_k);

    float tmr_x = 0.525f * W, tmr_xl = 0.18125f * W;
    call_draw_tile(canvas, tmr_x, 28.0f, tmr_xl, 18.0f);
    float tmr_nx = g_got_x;
    float want_tmr_x = W - (W - tmr_x) * inv_k;
    CHECK(NEAR(g_got_x, want_tmr_x, 1e-3f) && NEAR(g_got_xl, tmr_xl * inv_k, 1e-3f),
          "SHHudPotionTimer/GameTimer RIGHT: got (%.2f, %.2f)", g_got_x, g_got_xl);
    // Относительное смещение таймера внутри колбы должно сжаться ровно в inv_k раз
    CHECK(NEAR(tmr_nx - pot_nx, (tmr_x - pot_x) * inv_k, 1e-3f),
          "Выравнивание таймера внутри HudItemPotion нарушено: %.3f != %.3f", tmr_nx - pot_nx, (tmr_x - pot_x) * inv_k);

    float coin_x = (738.0f / 1024.0f) * W, coin_xl = (256.0f / 1024.0f) * W;
    call_draw_tile(canvas, coin_x, 16.0f, coin_xl, 96.0f);
    float want_coin_x = W - (W - coin_x) * inv_k;
    CHECK(NEAR(g_got_x, want_coin_x, 1e-3f) && NEAR(g_got_xl, coin_xl * inv_k, 1e-3f),
          "HudItemCoins RIGHT: got (%.2f, %.2f)", g_got_x, g_got_xl);

    // 4. CENTER: HudItemTimesUp, SHHud.DrawLevelAction (Loadimage/saveimage), SHCutTextController.Hourglass
    float cen_x = 0.34f * W, cen_xl = 0.32f * W;
    call_draw_tile(canvas, cen_x, 300.0f, cen_xl, 64.0f);
    float want_cen_x = 0.5f * W + (cen_x - 0.5f * W) * inv_k;
    CHECK(NEAR(g_got_x, want_cen_x, 1e-3f) && NEAR(g_got_xl, cen_xl * inv_k, 1e-3f),
          "TimesUp / DrawLevelAction CENTER: got (%.2f, %.2f) want (%.2f, %.2f)", g_got_x, g_got_xl, want_cen_x,
          cen_xl * inv_k);
    CHECK(NEAR(g_got_x + 0.5f * g_got_xl, 0.5f * W, 1e-3f), "Центр тайла сместился");

    float hg_xl = 64.0f * (W / 1024.0f), hg_x = 0.5f * W - 0.5f * hg_xl;
    call_draw_tile(canvas, hg_x, 600.0f, hg_xl, 64.0f);
    CHECK(NEAR(g_got_x + 0.5f * g_got_xl, 0.5f * W, 1e-3f) && NEAR(g_got_xl, hg_xl * inv_k, 1e-3f),
          "Hourglass CENTER: got (%.2f, %.2f)", g_got_x, g_got_xl);

    // 5. Full-width guard: blackimage и KWCutTextController.DrawBorder (верх/низ) НЕ сжимаются
    call_draw_tile(canvas, 0.0f, 0.0f, W, H);
    CHECK(NEAR(g_got_x, 0.0f, 1e-3f) && NEAR(g_got_xl, W, 1e-3f), "blackimage не должен сжиматься: (%.2f, %.2f)",
          g_got_x, g_got_xl);

    call_draw_tile(canvas, 0.0f, 0.0f, W, 80.0f);
    CHECK(NEAR(g_got_x, 0.0f, 1e-3f) && NEAR(g_got_xl, W, 1e-3f), "DrawBorder top не должен сжиматься");
    call_draw_tile(canvas, 0.0f, H - 80.0f, W, 80.0f);
    CHECK(NEAR(g_got_x, 0.0f, 1e-3f) && NEAR(g_got_xl, W, 1e-3f), "DrawBorder bottom не должен сжиматься");
}

static void test_draw_shadow_text_and_subtitles(u32 canvas)
{
    const float W = 1280.0f, inv_k = 0.75f;
    u32 str_42 = 0x00022000u, str_99 = 0x00022100u, str_sub = 0x00022200u;
    u32 out_xl = 0x00022300u, out_yl = 0x00022304u;
    wr_utf16(str_42, "42");
    wr_utf16(str_99, "99");
    wr_utf16(str_sub, "Subtitles centered");

    set_canvas(canvas, 1280, 720, 0.0f);
    ovr_hud_frame_reset();
    rt_menu_aspect_4x3 = 0;
    d3d8_set_hud_aspect(1);

    // 1. Canvas.DrawShadowText для счётчика монет: один TextSize (Style=0) + 2 прохода WrappedPrint (тень и текст)
    g_mock_measure_xl = 40;
    g_mock_glyph_w = 16.0f;
    call_wrapped_print(canvas, 0u, out_xl, out_yl, 0u, str_42);

    float coin_center_orig = 0.823f * W;
    float cur_x0 = coin_center_orig - 0.5f * 40.0f;

    // Проход 1 (тень CurX+1)
    wrf32(g_mem, canvas + CANVAS_CURX, cur_x0 + 1.0f);
    call_wrapped_print(canvas, 1u, out_xl, out_yl, 0u, str_42);
    float cx1 = (cur_x0 + 1.0f) + 20.0f;
    float want_dx1 = (W - (W - cx1) * inv_k) - cx1;
    CHECK(NEAR(g_got_x, (cur_x0 + 1.0f) + want_dx1, 1e-3f), "DrawShadowText проход 1 (тень): %.2f != %.2f", g_got_x,
          (cur_x0 + 1.0f) + want_dx1);
    CHECK(NEAR(g_got_xl, g_mock_glyph_w, 1e-3f), "Ширина глифа в проходе 1 не должна сжиматься: %.2f", g_got_xl);

    // Проход 2 (основной текст CurX) — кеш ширины должен сохраниться для той же строки "42"!
    wrf32(g_mem, canvas + CANVAS_CURX, cur_x0);
    call_wrapped_print(canvas, 1u, out_xl, out_yl, 0u, str_42);
    float cx2 = cur_x0 + 20.0f;
    float want_dx2 = (W - (W - cx2) * inv_k) - cx2;
    CHECK(NEAR(g_got_x, cur_x0 + want_dx2, 1e-3f), "DrawShadowText проход 2 (текст): %.2f != %.2f", g_got_x,
          cur_x0 + want_dx2);
    CHECK(NEAR(g_got_xl, g_mock_glyph_w, 1e-3f), "Ширина глифа в проходе 2 не должна сжиматься: %.2f", g_got_xl);

    // 2. Чужая строка "99" без своего TextSize не должна подхватить кешированное tw=40 от "42"
    wrf32(g_mem, canvas + CANVAS_CURX, cur_x0);
    call_wrapped_print(canvas, 1u, out_xl, out_yl, 0u, str_99);
    float want_dx_no_cache = (W - (W - cur_x0) * inv_k) - cur_x0;
    CHECK(NEAR(g_got_x, cur_x0 + want_dx_no_cache, 1e-3f),
          "Чужая строка не должна брать чужой кеш ширины: %.2f != %.2f", g_got_x, cur_x0 + want_dx_no_cache);

    // 3. Субтитры по центру экрана: dx == 0, ширина глифа 1:1
    g_mock_measure_xl = 320;
    call_wrapped_print(canvas, 0u, out_xl, out_yl, 0u, str_sub);
    float sub_x = 0.5f * (W - 320.0f);
    wrf32(g_mem, canvas + CANVAS_CURX, sub_x);
    call_wrapped_print(canvas, 1u, out_xl, out_yl, 0u, str_sub);
    CHECK(NEAR(g_got_x, sub_x, 1e-3f) && NEAR(g_got_xl, g_mock_glyph_w, 1e-3f),
          "Субтитры по центру не должны сдвигаться: got (%.2f, %.2f)", g_got_x, g_got_xl);
}

static void test_passthrough_and_gui_and_reset(u32 canvas)
{
    const float W = 1280.0f;
    set_canvas(canvas, 1280, 720, 0.0f);
    ovr_hud_frame_reset();
    rt_menu_aspect_4x3 = 0;
    d3d8_set_hud_aspect(1);

    // Внутри MasterProcessPostRender (GUI-меню) координаты НЕ меняются
    g_gui_draw_inside = 1;
    g_gui_in_x = 0.10f * W;
    g_gui_in_xl = 200.0f;
    call_master_post_render(0x00070000u, canvas);
    CHECK(NEAR(g_got_x, g_gui_in_x, 1e-3f) && NEAR(g_got_xl, g_gui_in_xl, 1e-3f),
          "GUI внутри MasterProcessPostRender не должен трансформироваться: (%.2f, %.2f)", g_got_x, g_got_xl);

    // После выхода из MasterProcessPostRender HUD снова работает
    call_draw_tile(canvas, 0.10f * W, 10.0f, 200.0f, 40.0f);
    CHECK(NEAR(g_got_x, 0.10f * W * 0.75f, 1e-3f) && NEAR(g_got_xl, 150.0f, 1e-3f),
          "HUD после выхода из GUI должен работать: (%.2f, %.2f)", g_got_x, g_got_xl);

    // 4:3 буфер (1024x768) — строго pass-through
    set_canvas(canvas, 1024, 768, 0.0f);
    call_draw_tile(canvas, 100.0f, 10.0f, 200.0f, 40.0f);
    CHECK(NEAR(g_got_x, 100.0f, 1e-3f) && NEAR(g_got_xl, 200.0f, 1e-3f), "4:3 pass-through нарушен");

    // Режим MenuAspect4x3=1 — pass-through
    set_canvas(canvas, 1280, 720, 0.0f);
    rt_menu_aspect_4x3 = 1;
    call_draw_tile(canvas, 100.0f, 10.0f, 200.0f, 40.0f);
    CHECK(NEAR(g_got_x, 100.0f, 1e-3f) && NEAR(g_got_xl, 200.0f, 1e-3f), "MenuAspect4x3 pass-through нарушен");
    rt_menu_aspect_4x3 = 0;

    // Выключение d3d8_set_hud_aspect(0) — pass-through
    d3d8_set_hud_aspect(0);
    CHECK(d3d8_hud_aspect() == 0, "d3d8_hud_aspect() должен быть 0");
    call_draw_tile(canvas, 100.0f, 10.0f, 200.0f, 40.0f);
    CHECK(NEAR(g_got_x, 100.0f, 1e-3f) && NEAR(g_got_xl, 200.0f, 1e-3f), "d3d8_set_hud_aspect(0) pass-through нарушен");
    d3d8_set_hud_aspect(1);
    CHECK(d3d8_hud_aspect() == 1, "d3d8_hud_aspect() должен быть 1");
}

static void test_save_notify_hook(void)
{
    g_save_seq = g_save_orig_step = g_save_hook_step = 0;
    snx_save_notify_hook = on_save_notify;
    CPU c;
    memset(&c, 0, sizeof c);
    u32 sp = 0x00038000u;
    c.ecx = 0x00050000u;
    c.esp = sp;
    wr32(g_mem, sp, 0x12100000u);
    wr32(g_mem, sp + 4u, 0u);
    ovr_engine_save_game(&c);
    snx_save_notify_hook = NULL;
    CHECK(g_save_orig_step == 1 && g_save_hook_step == 2,
          "snx_save_notify_hook должен вызываться ПОСЛЕ SaveGame (orig=%d, hook=%d)", g_save_orig_step,
          g_save_hook_step);
}

static void test_d3d8_reset_and_modes(void)
{
    // 1. Сброс vs, ps, base_vertex, light_set в set_defaults и x_reset_defaults (в direct-режиме gl_cs)
    d3ddev d;
    memset(&d, 0, sizeof d);
    d.bb_w = 1600;
    d.bb_h = 900;
    d.vs = D3D8_VS_HANDLE_BASE + 3u;
    d.ps = 9u;
    d.base_vertex = 42u;
    memset(d.light_set, 1, sizeof d.light_set);
    memset(d.light_on, 1, sizeof d.light_on);
    d.r.vs = D3D8_VS_HANDLE_BASE + 3u;
    d.r.ps = 9u;
    d.r.base_vertex = 42u;
    d.r.key_dirty = 0;
    d.r.decl_dirty = 0;

    d3d8_dev_reset_defaults(&d);
    CHECK(d.vs == 0u && d.ps == 0u && d.base_vertex == 0u, "Core 1: vs/ps/base_vertex не сброшены (%x/%x/%u)", d.vs,
          d.ps, d.base_vertex);
    for (int i = 0; i < MAX_LIGHTS; i++)
        CHECK(d.light_set[i] == 0u && d.light_on[i] == 0u, "light_set/on[%d] не сброшен", i);
    CHECK(d.r.vs == 0u && d.r.ps == 0u && d.r.base_vertex == 0u, "Core 2: r.vs/r.ps/r.base_vertex не сброшены");
    CHECK(d.r.key_dirty == 1 && d.r.decl_dirty == 1, "Core 2: key_dirty/decl_dirty не выставлены");

    // 2. Режим 1600x900 присутствует в IDirect3D8::EnumAdapterModes
    CPU c;
    memset(&c, 0, sizeof c);
    u32 sp = 0x00039000u;
    c.esp = sp;
    wr32(g_mem, sp, 0x11111111u);
    wr32(g_mem, sp + 4u, 220u);
    hle_d3d8_Direct3DCreate8(&c);
    u32 d3d = c.eax;
    CHECK(d3d != 0u, "Direct3DCreate8 вернул 0");
    if (d3d) {
        u32 vtbl = rd32(g_mem, d3d);
        guest_fn fn_cnt = NULL, fn_enum = NULL;
        // Вызываем методы vtable напрямую через rt_call нельзя без инициализации таблицы — используем rt_icall?
        // Проще проверить число режимов: трамплины COM зарегистрированы в rt_register_function -> читаем из rt_call.
        (void)fn_cnt;
        (void)fn_enum;
        u32 cnt_va = rd32(g_mem, vtbl + 6u * 4u);
        u32 enum_va = rd32(g_mem, vtbl + 7u * 4u);
        c.esp = sp;
        wr32(g_mem, sp, 0x22222222u);
        wr32(g_mem, sp + 4u, d3d);
        wr32(g_mem, sp + 8u, 0u);
        rt_call(&c, cnt_va);
        u32 nmodes = c.eax;
        CHECK(nmodes >= 20u, "Ожидалось >= 20 режимов (10 разрешений x 2 формата), получено %u", nmodes);
        int found_900p = 0;
        u32 dm_va = 0x00024000u;
        for (u32 m = 0; m < nmodes; m++) {
            c.esp = sp;
            wr32(g_mem, sp, 0x22222222u);
            wr32(g_mem, sp + 4u, d3d);
            wr32(g_mem, sp + 8u, 0u);
            wr32(g_mem, sp + 12u, m);
            wr32(g_mem, sp + 16u, dm_va);
            rt_call(&c, enum_va);
            if (c.eax == D3D_OK && rd32(g_mem, dm_va) == 1600u && rd32(g_mem, dm_va + 4u) == 900u &&
                rd32(g_mem, dm_va + 12u) == FMT_X8R8G8B8)
                found_900p = 1;
        }
        CHECK(found_900p == 1, "Режим 1600x900 X8R8G8B8 отсутствует в EnumAdapterModes");
        com_release(d3d);
    }

    // 3. Дебаунс смены режима экрана (250 мс), plat_is_docked, bink_is_playing и setres-готовность
    CHECK(plat_is_docked() == 0, "На ПК plat_is_docked() должен быть 0");
    CHECK(bink_is_playing() == 0, "Без роликов bink_is_playing() должен быть 0");
    unsigned bw = 99, bh = 99;
    CHECK(d3d8_frame_ready_for_setres(&bw, &bh) == 0, "Без устройства d3d8_frame_ready_for_setres должен вернуть 0");

    uint64_t t0 = rt_ticks_ns();
    plat_mark_mode_dirty();
    CHECK(plat_poll_mode_change(t0 + 100000000ull) == 0, "До 250 мс дебаунс не должен срабатывать");
    CHECK(plat_poll_mode_change(t0 + 400000000ull) == 1, "После 250 мс дебаунс должен сработать");
    CHECK(plat_poll_mode_change(t0 + 800000000ull) == 0, "Повторный опрос после сброса должен вернуть 0");
}

int main(void)
{
    CHECK(rt_mem_init() == 0, "rt_mem_init");
    vm_init();
    heap_init();
    CHECK(d3d8_hud_aspect() == 1, "HUD 16:9 по умолчанию должен быть включён");

    u32 canvas = 0x00021000u;
    test_hud_items_16x9(canvas);
    test_draw_shadow_text_and_subtitles(canvas);
    test_passthrough_and_gui_and_reset(canvas);
    test_save_notify_hook();
    test_d3d8_reset_and_modes();

    printf("hud_aspect_test: %d failed\n", g_fails);
    return g_fails != 0;
}
