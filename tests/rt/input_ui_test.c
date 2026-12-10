// Синтетические модульные тесты консольного UI и управления (без игры):
// - радиальное колесо зелий (runtime/game/potion.c): маппинг слотов со swap 1 <-> 5, сбор секторов K=0,1,3,9,
//   выбор сектора по углу правого стика, мёртвая зона, переключение enabled;
// - примитивы оверлея (runtime/hle/overlay.c): ov_ring_sector, ov_disc, индикатор сохранения, подсказка пропуска;
// - чистые инварианты кривой камеры (0.25*k + 0.75*k^2 + turn-boost), гистерезиса AnalogWalk (0.48/0.58 + 0 при покое)
//   и дискретной навигации левого стика (0.50/0.30).
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "runtime/game/menu.h"
#include "runtime/game/potion.h"
#include "runtime/hle/overlay.h"

static int g_fails;

#define CHECK(cond, ...)                                                                                             \
    do {                                                                                                             \
        if (!(cond)) {                                                                                               \
            if (g_fails++ < 40) {                                                                                    \
                printf("FAIL (%s:%d): ", __FILE__, __LINE__);                                                        \
                printf(__VA_ARGS__);                                                                                 \
                printf("\n");                                                                                        \
            }                                                                                                        \
        }                                                                                                            \
    } while (0)

#define PI_F 3.14159265358979323846f

static void test_potion_slot_mapping(void)
{
    // Критический swap из SHGame.u: слот 1 = Potion6sh (Frog), слот 5 = Potion2sh (Shrink Self)
    static const char *const expected[GAME_POTION_COUNT] = {
        "Potion1sh", "Potion6sh", "Potion3sh", "Potion4sh", "Potion5sh",
        "Potion2sh", "Potion7sh", "Potion8sh", "Potion9sh",
    };
    for (int s = 0; s < GAME_POTION_COUNT; s++) {
        const char *cls = game_potion_class_of_slot(s);
        CHECK(cls != NULL && strcmp(cls, expected[s]) == 0, "slot %d: ожидалось %s, получено %s", s, expected[s],
              cls ? cls : "(null)");
        CHECK(game_potion_slot_from_class(expected[s]) == s, "class %s -> slot %d", expected[s], s);
    }
    // Регистронезависимость и ошибочные входы
    CHECK(game_potion_slot_from_class("potion6sh") == 1, "case-insensitive Potion6sh -> 1");
    CHECK(game_potion_slot_from_class("POTION2SH") == 5, "case-insensitive Potion2sh -> 5");
    CHECK(game_potion_slot_from_class("Coin") == -1, "не зелье -> -1");
    CHECK(game_potion_slot_from_class("") == -1 && game_potion_slot_from_class(NULL) == -1, "пустое имя -> -1");
    CHECK(game_potion_class_of_slot(-1) == NULL && game_potion_class_of_slot(9) == NULL, "границы слота -> NULL");
}

static void test_potion_sectors_and_angles(void)
{
    int counts[GAME_POTION_COUNT];
    int slots[GAME_POTION_COUNT];

    // K = 0 (пустой инвентарь и отрицательные значения)
    memset(counts, 0, sizeof counts);
    counts[2] = -3;
    CHECK(game_potion_build_sectors(counts, slots) == 0, "K=0 с отрицательным значением");
    CHECK(game_potion_pick_sector(0, 1.0f, 0.0f, 0.30f) == -1, "K=0 -> -1");

    // K = 1 (одно зелье: любой угол >= deadzone даёт 0, центр -> -1)
    counts[2] = 0;
    counts[5] = 2;  // Shrink Self (Potion2sh)
    int n = game_potion_build_sectors(counts, slots);
    CHECK(n == 1 && slots[0] == 5, "K=1: n=%d slot=%d", n, slots[0]);
    CHECK(game_potion_pick_sector(1, 0.1f, 0.1f, 0.30f) == -1, "K=1 в мёртвой зоне -> -1");
    CHECK(game_potion_pick_sector(1, 0.0f, -0.8f, 0.30f) == 0, "K=1 вверх -> 0");
    CHECK(game_potion_pick_sector(1, 0.0f, 0.8f, 0.30f) == 0, "K=1 вниз -> 0");
    CHECK(game_potion_pick_sector(1, -0.8f, 0.0f, 0.30f) == 0, "K=1 влево -> 0");

    // K = 3 (слоты 0, 1, 8: верх = 0, право-низ ~120° = 1, лево-низ ~240° = 2)
    memset(counts, 0, sizeof counts);
    counts[0] = 3;
    counts[1] = 1;
    counts[8] = 5;
    n = game_potion_build_sectors(counts, slots);
    CHECK(n == 3 && slots[0] == 0 && slots[1] == 1 && slots[2] == 8, "K=3 слоты");
    CHECK(game_potion_pick_sector(3, 0.0f, -1.0f, 0.30f) == 0, "K=3 верх -> 0");
    CHECK(game_potion_pick_sector(3, 0.866f, 0.5f, 0.30f) == 1, "K=3 право-низ -> 1");
    CHECK(game_potion_pick_sector(3, -0.866f, 0.5f, 0.30f) == 2, "K=3 лево-низ -> 2");
    CHECK(game_potion_pick_sector(3, 0.05f, -0.05f, 0.30f) == -1, "K=3 центр -> -1");

    // K = 9 (все 9 зелий: центр каждого сектора i на угле -PI/2 + 2*PI*i/9)
    for (int i = 0; i < GAME_POTION_COUNT; i++)
        counts[i] = i + 1;
    n = game_potion_build_sectors(counts, slots);
    CHECK(n == 9, "K=9: n=%d", n);
    for (int i = 0; i < 9; i++) {
        CHECK(slots[i] == i, "K=9 slots[%d]=%d", i, slots[i]);
        float a = -PI_F * 0.5f + (2.0f * PI_F * (float)i) / 9.0f;
        float rx = cosf(a) * 0.9f, ry = sinf(a) * 0.9f;
        int got = game_potion_pick_sector(9, rx, ry, 0.30f);
        CHECK(got == i, "K=9 сектор %d (rx=%.2f ry=%.2f) -> получено %d", i, rx, ry, got);
    }
}

static void test_potion_toggle_and_state(void)
{
    CHECK(game_potion_enabled() == 1, "колесо зелий по умолчанию включено");
    game_potion_set_enabled(0);
    CHECK(game_potion_enabled() == 0, "отключение колеса зелий");
    game_potion_set_wheel(1, 0.0f, -1.0f);
    CHECK(game_potion_selected_slot() == -1, "при отключённом колесе слот всегда -1");
    game_potion_set_enabled(1);
    game_potion_set_wheel(0, 0.0f, 0.0f);
    CHECK(game_potion_selected_slot() == -1, "при закрытом колесе слот -1");

    // Аура замедления времени: ограничение [0..1] и точность
    game_potion_set_slowmo_aura(-0.5f);
    CHECK(game_potion_slowmo_aura() == 0.0f, "slowmo aura < 0 зажимается к 0");
    game_potion_set_slowmo_aura(1.8f);
    CHECK(fabsf(game_potion_slowmo_aura() - 1.0f) < 1e-4f, "slowmo aura > 1 зажимается к 1");
    game_potion_set_slowmo_aura(0.5f);
    CHECK(fabsf(game_potion_slowmo_aura() - 0.5f) < 0.01f, "slowmo aura 0.5");
    game_potion_set_slowmo_aura(0.0f);
    CHECK(game_potion_can_use() == 0, "без снимка инвентаря game_potion_can_use() == 0");
}

static void test_overlay_primitives_and_badges(void)
{
    // Проверяем отсутствие UB, переполнений и корректный быстрый выход при закрытом состоянии
    ov_begin();
    ov_disc(640.0f, 360.0f, 80.0f, OV_RGBA(20, 30, 40, 200));
    ov_ring_sector(640.0f, 360.0f, 60.0f, 140.0f, 0.0f, PI_F, 0, OV_RGBA(120, 200, 80, 220));
    ov_ring_sector(640.0f, 360.0f, 140.0f, 60.0f, 0.0f, PI_F, 8, OV_RGBA(255, 0, 0, 255));  // вырожденный: игнор
    ov_ring_sector(640.0f, 360.0f, -10.0f, 50.0f, 0.0f, 2.0f * PI_F, 200, OV_RGBA(255, 255, 255, 128));

    // Новые сказочно-книжные примитивы: 9-slice, деревянные таблички, шильдики, колбы, виньетка, прозрачные иконки
    ov_rrect(100.0f, 100.0f, 240.0f, 90.0f, 14.0f, OV_RGBA(44, 27, 14, 235));
    ov_rrect(100.0f, 100.0f, 10.0f, 10.0f, 40.0f, OV_RGBA(44, 27, 14, 235));  // r > min(w,h)/2 — безопасное усечение
    ov_rrect_border(100.0f, 100.0f, 240.0f, 90.0f, 14.0f, 2.2f, OV_RGBA(218, 174, 84, 240));
    ov_rrect_border(100.0f, 100.0f, 240.0f, 90.0f, 0.5f, 2.0f, OV_RGBA(218, 174, 84, 240));
    ov_wood_panel(200.0f, 150.0f, 480.0f, 360.0f, 14.0f, 1.0f, 0, 1);
    ov_wood_panel(16.0f, 16.0f, 88.0f, 34.0f, 8.0f, 0.9f, OV_RGBA(150, 215, 85, 235), 0);
    ov_pill_badge(240.0f, 200.0f, 96.0f, 28.0f, OV_RGBA(66, 118, 42, 220), OV_RGBA(172, 224, 102, 240), 1.0f);
    ov_glow(640.0f, 360.0f, 180.0f, 180.0f, OV_RGBA(16, 8, 2, 140));
    ov_diamond(640.0f, 360.0f, 6.0f, OV_RGBA(246, 214, 128, 255));
    ov_sparkle(650.0f, 350.0f, 8.0f, OV_RGBA(255, 244, 184, 250));
    ov_vignette(1280, 720, 120.0f, OV_RGBA(18, 10, 4, 145), OV_RGBA(148, 206, 86, 80), 0.85f);
    ov_potion_flask(500.0f, 360.0f, 48.0f, 1, OV_RGBA(242, 92, 46, 255), 1.0f, 1);
    ov_potion_flask(560.0f, 360.0f, 42.0f, 0, OV_RGBA(94, 222, 76, 255), 0.8f, 0);
    float tw_ru = ov_text_storybook(300.0f, 220.0f, 20.0f, OV_RGBA(250, 240, 214, 255), 1.0f, "Зелья \xC3\x97" "3 — Ёж");
    float tw_c = ov_text_storybook_centered(640.0f, 360.0f, 18.0f, OV_RGBA(250, 240, 214, 255), 0.9f, "Выпить");
    CHECK(tw_ru >= 0.0f && tw_c >= 0.0f && ov_text_vcenter_y(360.0f, 20.0f) < 360.0f,
          "ov_text_storybook / centered / vcenter_y с кириллицей и ×");
    for (int b = 0; b < OV_BUTTON_N; b++) {
        float iw = ov_icon_alpha(10.0f + (float)b * 24.0f, 10.0f, 20.0f, (ov_button)b, 0.75f);
        CHECK(iw > 0.0f, "ov_icon_alpha кнопка %d -> ширина %.1f", b, iw);
    }

    // Индикатор сохранения (EN и RU)
    ov_notify_save();
    ov_draw_save_badge(1280, 720, 0);
    ov_draw_save_badge(1280, 720, 1);

    // Подсказка пропуска (выкл -> вкл -> активность -> выкл)
    ov_draw_skip_hint(1280, 720, 0, 0);
    ov_draw_skip_hint(1280, 720, 1, 0);
    ov_notify_skip_activity();
    ov_draw_skip_hint(1280, 720, 1, 1);
    ov_draw_skip_hint(1280, 720, 0, 1);

    // Отрисовка колеса зелий при открытом состоянии и при затухании ауры замедления
    game_menu_set_language("rus");
    game_potion_set_slowmo_aura(0.85f);
    game_potion_set_wheel(1, 0.0f, -0.9f);
    game_potion_draw_overlay(1280, 720);
    game_potion_set_wheel(0, 0.0f, 0.0f);
    game_potion_draw_overlay(1280, 720);  // затухающая виньетка после закрытия
    game_potion_set_slowmo_aura(0.0f);
    game_menu_set_language("int");

    // Стресс-тест на переполнение MAX_VERTS в ov_ring_sector (не должен писать за границу буфера)
    for (int i = 0; i < 600; i++)
        ov_ring_sector(100.0f, 100.0f, 10.0f, 40.0f, 0.0f, 2.0f * PI_F, 48, OV_RGBA(255, 255, 255, 255));
    CHECK(1, "стресс-тест ov_ring_sector без вылета");
}

// Эталонные формулы из плана #9 для сверки кривой камеры и гистерезиса ходьбы
static float cam_curve(float m, float deadzone, float *boost_t, float dt)
{
    if (m <= deadzone) {
        *boost_t = 0.0f;
        return 0.0f;
    }
    float k = (m - deadzone) / (1.0f - deadzone);
    if (k > 1.0f)
        k = 1.0f;
    float base = 0.25f * k + 0.75f * k * k;
    if (m > 0.92f) {
        *boost_t += dt;
        if (*boost_t > 0.25f)
            *boost_t = 0.25f;
    } else {
        *boost_t = 0.0f;
    }
    float mult = 1.0f + 0.35f * (*boost_t / 0.25f);
    return base * mult;
}

static int analog_walk_step(float m, int prev_walk)
{
    if (m <= 0.0f)
        return 0;  // строгий сброс в 0 в покое (защита стелса Кота PIB)
    if (prev_walk)
        return m < 0.58f;
    return m < 0.48f;
}

static void test_stick_curves_and_hysteresis(void)
{
    float bt = 0.0f;
    CHECK(cam_curve(0.10f, 0.15f, &bt, 0.016f) == 0.0f, "внутри мёртвой зоны -> 0");
    float low = cam_curve(0.32f, 0.15f, &bt, 0.016f);  // k = 0.2 -> 0.25*0.2 + 0.75*0.04 = 0.08
    CHECK(fabsf(low - 0.08f) < 0.005f, "малый наклон k=0.2 должен быть ~0.08 (не 0.04/0.004), получено %.4f", low);
    float mid = cam_curve(0.575f, 0.15f, &bt, 0.016f);  // k = 0.5 -> 0.125 + 0.1875 = 0.3125
    CHECK(fabsf(mid - 0.3125f) < 0.005f, "средний наклон k=0.5 -> 0.3125, получено %.4f", mid);
    // Удержание у края > 0.92 за 0.25 с разгоняет до 1.35
    bt = 0.0f;
    float edge0 = cam_curve(1.0f, 0.15f, &bt, 0.0f);
    float edge1 = cam_curve(1.0f, 0.15f, &bt, 0.25f);
    CHECK(fabsf(edge0 - 1.0f) < 1e-4f && fabsf(edge1 - 1.35f) < 1e-4f, "turn-boost 1.0 -> 1.35 (%.3f -> %.3f)", edge0,
          edge1);
    float drop = cam_curve(0.80f, 0.15f, &bt, 0.016f);
    CHECK(bt == 0.0f && drop < 1.0f, "сброс turn-boost при уходе с края");

    // Гистерезис AnalogWalk: вход < 0.48, удержание до 0.58, сброс в 0 при m == 0
    int w = 0;
    w = analog_walk_step(0.0f, w);
    CHECK(w == 0, "покой -> бег/норма (0)");
    w = analog_walk_step(0.35f, w);
    CHECK(w == 1, "наклон 0.35 -> шаг (1)");
    w = analog_walk_step(0.54f, w);
    CHECK(w == 1, "гистерезис 0.54 остаётся в шаге (1)");
    w = analog_walk_step(0.60f, w);
    CHECK(w == 0, "наклон 0.60 -> переход на бег (0)");
    w = analog_walk_step(0.52f, w);
    CHECK(w == 0, "гистерезис 0.52 остаётся в беге (0)");
    w = analog_walk_step(0.45f, w);
    CHECK(w == 1, "наклон 0.45 -> возврат на шаг (1)");
    w = analog_walk_step(0.0f, w);
    CHECK(w == 0, "отпускание стика 0.0 -> строгий сброс шага в 0");
}

int main(void)
{
    test_potion_slot_mapping();
    test_potion_sectors_and_angles();
    test_potion_toggle_and_state();
    test_overlay_primitives_and_badges();
    test_stick_curves_and_hysteresis();
    printf("input_ui_test: %d failed\n", g_fails);
    return g_fails != 0;
}
