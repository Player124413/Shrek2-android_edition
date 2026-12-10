// Модульная проверка вибрации HD Rumble 2.0 (runtime/game/rumble.c и host/boot/rumble_mix.c):
// базовые формулы урона/попаданий, реальный MaxHealth от клеверов, тряска BaseCam (вкл. TotalTime == 0),
// приземление/Ground Slam, стерео-панорама UE2, 6-слотовый микшер, приоритеты вытеснения, ADSR-огибающая,
// мягкое сложение 1-prod(1-a), анти-IPC-спам <= 60 Гц / 0 вызовов в покое, RumbleStrength 0..150%, stop_all.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "host/boot/rumble_mix.h"
#include "runtime/game/rumble.h"

static int g_fail;
#define CHECK(x)                                                         \
    do {                                                                 \
        if (!(x)) {                                                      \
            fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #x); \
            g_fail++;                                                    \
        }                                                                \
    } while (0)

typedef struct {
    int calls;
    rumble_mix_out last;
} lra_spy;

static int spy_lra(const rumble_mix_out *out, void *ctx)
{
    lra_spy *s = (lra_spy *)ctx;
    s->calls++;
    s->last = *out;
    return 2;
}

typedef struct {
    int calls;
    u16 lo, hi;
    u32 ms;
} sdl_spy;

static int spy_sdl(u16 lo, u16 hi, u32 ms, void *ctx)
{
    sdl_spy *s = (sdl_spy *)ctx;
    s->calls++;
    s->lo = lo;
    s->hi = hi;
    s->ms = ms;
    return 1;
}

static void test_legacy_rumble(void)
{
    game_rumble_pulse p = {0};
    // рост, без изменений, шум float и медленное убывание (< 1% максимума за кадр) — тишина
    CHECK(!game_rumble_from_health(50.0f, 60.0f, 100.0f, &p));
    CHECK(!game_rumble_from_health(50.0f, 50.0f, 100.0f, &p));
    CHECK(!game_rumble_from_health(50.0f, 49.9999f, 100.0f, &p));
    CHECK(!game_rumble_from_health(50.0f, 49.5f, 100.0f, &p));
    // мёртвая пешка и мусор
    CHECK(!game_rumble_from_health(0.0f, -10.0f, 100.0f, &p));
    CHECK(!game_rumble_from_health(NAN, 10.0f, 100.0f, &p));
    CHECK(!game_rumble_from_health(10.0f, INFINITY, 100.0f, &p));
    // лёгкий удар
    CHECK(game_rumble_from_health(100.0f, 95.0f, 100.0f, &p));
    game_rumble_pulse light = p;
    CHECK(light.high >= 0x7000 && light.high < 0xFFFF && light.low < light.high && light.ms >= 140 && light.ms < 400);
    // четверть полоски
    CHECK(game_rumble_from_health(100.0f, 75.0f, 100.0f, &p));
    CHECK(p.high == 0xFFFF && p.ms <= 400 && p.ms > light.ms);
    // гибель
    CHECK(game_rumble_from_health(10.0f, 0.0f, 100.0f, &p));
    CHECK(p.low == 0xFFFF && p.high == 0xFFFF && p.ms == 600);
    // максимум неизвестен -> 100
    CHECK(game_rumble_from_health(100.0f, 95.0f, 0.0f, &p) && p.high == light.high);
    CHECK(game_rumble_from_health(100.0f, 95.0f, NAN, &p) && p.high == light.high);
    // масштаб по максимуму: 5 из 1000 < 1%
    CHECK(!game_rumble_from_health(1000.0f, 995.0f, 1000.0f, &p));
    // попадания героя
    CHECK(!game_rumble_from_hits(0, 0, &p));
    CHECK(game_rumble_from_hits(0, 1, &p));
    game_rumble_pulse prop = p;
    CHECK(game_rumble_from_hits(1, 0, &p));
    game_rumble_pulse one = p;
    CHECK(game_rumble_from_hits(3, 2, &p));
    CHECK(prop.high < one.high && prop.ms < one.ms && one.high < p.high && one.ms <= p.ms);
    CHECK(p.high < light.high || p.ms < light.ms);
    CHECK(one.low < one.high && p.ms <= 150);
}

static void test_game_detectors(void)
{
    // 1. MaxHealth от клеверов (SHGame.u Shamrock.AnnouncePickup)
    CHECK(fabsf(game_rumble_max_health(0, 1, 100.0f) - 100.0f) < 1e-3f);
    CHECK(fabsf(game_rumble_max_health(3, 1, 100.0f) - 400.0f) < 1e-3f);
    CHECK(fabsf(game_rumble_max_health(15, 1, 100.0f) - 1000.0f) < 1e-3f);  // потолок 1000
    CHECK(fabsf(game_rumble_max_health(5, 0, 100.0f) - 100.0f) < 1e-3f);    // Mongo / не-ShHeroPawn
    CHECK(fabsf(game_rumble_max_health(-1, 1, 250.0f) - 250.0f) < 1e-3f);   // инвентарь ещё не готов
    CHECK(fabsf(game_rumble_max_health(-1, 0, NAN) - 100.0f) < 1e-3f);

    // 2. Тряска камеры BaseCam (включая Поправку #3: SimpleShakeTotalTime == 0 и NaN)
    CHECK(game_rumble_cam_shake_amp(0.0f, 0.0f, 150.0f, 0.0f, 0, 0, 0, 0, 0, 0, 0, 0) == 0.0f);
    // фаза плато (SimpleShakeDecayTime > 0): mag=150 -> 150/160
    float s_plateau = game_rumble_cam_shake_amp(0.1f, 0.2f, 150.0f, 0.5f, 0, 0, 0, 0, 0, 0, 0, 0);
    CHECK(fabsf(s_plateau - 150.0f / 160.0f) < 1e-3f);
    // фаза затухания (SimpleShakeDecayTime == 0): линейный спад
    float s_half = game_rumble_cam_shake_amp(0.25f, 0.5f, 160.0f, 0.0f, 0, 0, 0, 0, 0, 0, 0, 0);
    CHECK(fabsf(s_half - 0.5f) < 1e-3f);
    // TotalTime == 0 при DecayTime == 0 — безопасно 0, без NaN/Inf!
    float s_zero_tot = game_rumble_cam_shake_amp(0.1f, 0.0f, 150.0f, 0.0f, 0, 0, 0, 0, 0, 0, 0, 0);
    CHECK(isfinite(s_zero_tot) && s_zero_tot == 0.0f);
    CHECK(isfinite(game_rumble_cam_shake_amp(NAN, NAN, NAN, NAN, NAN, 0, 0, 1, NAN, 1, 1, NAN)));
    // ClientShake (ShakeOffset / MaxShakeRoll) и TrainShake
    float s_off = game_rumble_cam_shake_amp(0, 0, 0, 0, 0, 0, 6.0f, 0.2f, 0, 0, 0, 0);
    CHECK(fabsf(s_off - 0.5f) < 1e-3f);
    float s_train = game_rumble_cam_shake_amp(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, -200.0f);
    CHECK(fabsf(s_train - 0.45f) < 1e-3f);

    // 3. Приземление и Ground Slam (Air Attack)
    snx_rumble_ev ev = {0};
    CHECK(!game_rumble_from_landing(-300.0f, 0, &ev));  // обычная ступенька — тишина
    CHECK(!game_rumble_from_landing(NAN, 0, &ev));
    CHECK(game_rumble_from_landing(-550.0f, 0, &ev) && ev.kind == SNX_RMB_LAND);
    float land_lo = ev.amp_low;
    CHECK(game_rumble_from_landing(-1100.0f, 0, &ev) && ev.kind == SNX_RMB_LAND && ev.amp_low > land_lo);
    CHECK(game_rumble_from_landing(-100.0f, 1, &ev) && ev.kind == SNX_RMB_SLAM && ev.amp_low > 0.6f);

    // 4. Стерео-панорама UE2 (R = (-fwd_y, fwd_x))
    // Камера смотрит вдоль +X (1, 0) -> справа +Y (0, 1), слева -Y (0, -1)
    CHECK(game_rumble_stereo_pan(0, 0, 0, 100, 1, 0) == 100);
    CHECK(game_rumble_stereo_pan(0, 0, 0, -100, 1, 0) == -100);
    CHECK(game_rumble_stereo_pan(0, 0, 100, 0, 1, 0) == 0);
    // Камера смотрит вдоль +Y (0, 1) -> справа -X (-1, 0), слева +X (1, 0)
    CHECK(game_rumble_stereo_pan(0, 0, -100, 0, 0, 1) == 100);
    CHECK(game_rumble_stereo_pan(0, 0, 100, 0, 0, 1) == -100);
    CHECK(game_rumble_stereo_pan(0, 0, 0, 0, 1, 0) == 0);
    CHECK(game_rumble_stereo_pan(NAN, 0, 10, 0, 1, 0) == 0);

    // 5. События здоровья (урон, гибель, лечение) и попаданий (с баффом силы)
    CHECK(game_rumble_from_health_ev(100.0f, 75.0f, 400.0f, -50, &ev) && ev.kind == SNX_RMB_DAMAGE && ev.pan == -50);
    float dmg_400 = ev.amp_low;
    CHECK(game_rumble_from_health_ev(100.0f, 75.0f, 100.0f, 0, &ev) && ev.kind == SNX_RMB_DAMAGE && ev.amp_low > dmg_400);
    CHECK(game_rumble_from_health_ev(50.0f, 75.0f, 200.0f, 0, &ev) && ev.kind == SNX_RMB_PICKUP);  // лечение
    CHECK(game_rumble_from_health_ev(10.0f, 0.0f, 200.0f, 0, &ev) && ev.kind == SNX_RMB_DEATH);

    CHECK(game_rumble_from_hits_ev(1, 0, 0, 80, &ev) && ev.kind == SNX_RMB_HIT_ENEMY && ev.pan == 80);
    float norm_hit = ev.amp_high;
    CHECK(game_rumble_from_hits_ev(1, 0, 1, 80, &ev) && ev.amp_high > norm_hit);  // бафф силы ×1.15
}

static void test_mixer_and_throttling(void)
{
    // 1. ADSR-огибающая: атака, плато, квадратичный спад
    CHECK(fabsf(rumble_mix_envelope(0, 20, 40, 100) - 0.0f) < 1e-4f);
    CHECK(fabsf(rumble_mix_envelope(10, 20, 40, 100) - 0.5f) < 1e-4f);
    CHECK(fabsf(rumble_mix_envelope(20, 20, 40, 100) - 1.0f) < 1e-4f);
    CHECK(fabsf(rumble_mix_envelope(59, 20, 40, 100) - 1.0f) < 1e-4f);
    CHECK(fabsf(rumble_mix_envelope(110, 20, 40, 100) - 0.25f) < 1e-4f);  // (1 - 0.5)^2
    CHECK(rumble_mix_envelope(160, 20, 40, 100) == 0.0f);

    // 2. Покой: 0 вызовов IPC/LRA и SDL
    rumble_mix_reset();
    lra_spy lra = {0};
    sdl_spy sdl = {0};
    rumble_mix_set_lra_sink(spy_lra, &lra);
    rumble_mix_set_sdl_sink(spy_sdl, &sdl);
    for (u64 t = 0; t < 500000000ull; t += 5000000ull)
        rumble_mix_tick(t);
    CHECK(lra.calls == 0 && sdl.calls == 0);

    // 3. Приоритет и смешивание: лёгкий удар по ящику после урона НЕ обрывает урон!
    snx_rumble_ev dmg = {
        .kind = SNX_RMB_DAMAGE, .pan = 0, .amp_low = 0.80f, .amp_high = 0.60f,
        .freq_low = 85.0f, .freq_high = 190.0f, .attack_ms = 0, .hold_ms = 100, .decay_ms = 200,
    };
    snx_rumble_ev prop = {
        .kind = SNX_RMB_HIT_PROP, .pan = 100, .amp_low = 0.25f, .amp_high = 0.40f,
        .freq_low = 165.0f, .freq_high = 350.0f, .attack_ms = 0, .hold_ms = 15, .decay_ms = 45,
    };
    rumble_mix_push(&dmg);
    rumble_mix_tick(1000000000ull);  // t = 1000 мс: мгновенная отправка (attack == 0)
    CHECK(lra.calls == 1 && lra.last.active && fabsf(lra.last.left.amp_low - 0.80f) < 1e-3f);
    CHECK(fabsf(lra.last.left.freq_low - 85.0f) < 1e-3f);
    CHECK(sdl.calls == 1 && sdl.lo > 0 && sdl.ms == RUMBLE_MIX_SDL_HOLD_MS);

    // Через 20 мс — удар по ящику справа: амплитуда должна вырасти по 1-prod(1-a), а справа > слева!
    rumble_mix_push(&prop);
    rumble_mix_tick(1020000000ull);
    CHECK(lra.last.right.amp_low > 0.80f && lra.last.right.amp_low > lra.last.left.amp_low);
    // Доминирующая частота НЧ всё ещё 85 Гц (от урона), а не 165 Гц (от ящика)
    CHECK(fabsf(lra.last.left.freq_low - 85.0f) < 1e-3f);

    // Заполняем все 4 одноразовых слота уроном и пытаемся вытеснить монетой — монета не должна вытеснить урон!
    for (int k = 0; k < 4; k++) {
        snx_rumble_ev d2 = dmg;
        d2.kind = (u8)(k == 0 ? SNX_RMB_DEATH : SNX_RMB_DAMAGE);
        rumble_mix_push(&d2);
    }
    snx_rumble_ev coin = {
        .kind = SNX_RMB_PICKUP, .amp_low = 0.08f, .amp_high = 0.24f,
        .freq_low = 210.0f, .freq_high = 420.0f, .attack_ms = 0, .hold_ms = 10, .decay_ms = 25,
    };
    rumble_mix_push(&coin);
    rumble_mix_tick(1040000000ull);
    CHECK(lra.last.left.amp_low >= 0.80f && fabsf(lra.last.left.freq_low - 85.0f) < 25.0f);

    // 4. Анти-IPC-спам на Switch (<= 60 Гц) при 200 Гц вызовах rumble_mix_tick (шаг 5 мс)
    rumble_mix_reset();
    lra = (lra_spy){0};
    sdl = (sdl_spy){0};
    rumble_mix_set_lra_sink(spy_lra, &lra);
    rumble_mix_set_sdl_sink(spy_sdl, &sdl);
    snx_rumble_ev dec_ev = {
        .kind = SNX_RMB_LAND, .amp_low = 0.70f, .amp_high = 0.50f,
        .freq_low = 95.0f, .freq_high = 185.0f, .attack_ms = 0, .hold_ms = 20, .decay_ms = 160,
    };
    rumble_mix_push(&dec_ev);
    // Тикаем 250 мс с шагом 5 мс (50 тиков) — на Switch не более ~12 отправок (1 старт + ~10 спад + 1 стоп)
    for (u64 ms = 0; ms <= 250; ms += 5)
        rumble_mix_tick(2000000000ull + ms * 1000000ull);
    CHECK(lra.calls >= 4 && lra.calls <= 14);
    CHECK(!lra.last.active && lra.last.left.amp_low == 0.0f && lra.last.right.amp_high == 0.0f);
    CHECK(sdl.calls >= 3 && sdl.calls <= 12 && sdl.lo == 0 && sdl.hi == 0 && sdl.ms == 0);

    // После остановки — снова 0 вызовов!
    int c_after = lra.calls, s_after = sdl.calls;
    for (u64 ms = 260; ms <= 400; ms += 5)
        rumble_mix_tick(2000000000ull + ms * 1000000ull);
    CHECK(lra.calls == c_after && sdl.calls == s_after);

    // 5. Непрерывный канал (CONT_SHAKE) с автозатуханием по TTL 80 мс
    snx_rumble_ev sh = {
        .kind = SNX_RMB_CONT_SHAKE, .flags = SNX_RMB_FLAG_CONT, .amp_low = 0.60f, .amp_high = 0.30f,
        .freq_low = 70.0f, .freq_high = 170.0f, .attack_ms = 0, .hold_ms = 80, .decay_ms = 60,
    };
    rumble_mix_push(&sh);
    rumble_mix_tick(3000000000ull);
    CHECK(lra.last.active && fabsf(lra.last.left.amp_low - 0.60f) < 1e-3f);
    // Через 60 мс (в пределах TTL 80 мс) — ещё держит плато
    rumble_mix_tick(3060000000ull);
    CHECK(lra.last.active && fabsf(lra.last.left.amp_low - 0.60f) < 1e-3f);
    // Через 160 мс без обновлений (> 80 + 60 мс) — автоматически погасло
    rumble_mix_tick(3160000000ull);
    CHECK(!lra.last.active);

    // 6. RumbleStrength 0..150% и stop_all(keep_ui)
    rumble_mix_set_strength(150);
    CHECK(rumble_mix_strength() == 150 && rumble_mix_enabled() == 1);
    snx_rumble_ev half = {
        .kind = SNX_RMB_LAND, .amp_low = 0.50f, .amp_high = 0.80f,
        .freq_low = 95.0f, .freq_high = 185.0f, .attack_ms = 0, .hold_ms = 50, .decay_ms = 50,
    };
    rumble_mix_push(&half);
    rumble_mix_tick(4000000000ull);
    CHECK(fabsf(lra.last.left.amp_low - 0.75f) < 1e-3f);   // 0.50 * 1.5
    CHECK(fabsf(lra.last.left.amp_high - 1.00f) < 1e-3f);  // 0.80 * 1.5 -> clamp 1.0

    // Открытие Quick Menu: stop_all(keep_ui=1) гасит игровой слот, но не трогает UI-тик
    rumble_mix_ui_tick(1);
    rumble_mix_stop_all(1);
    rumble_mix_tick(4020000000ull);
    CHECK(lra.last.active && fabsf(lra.last.left.freq_high - 400.0f) < 1e-3f);

    // Полная остановка (потеря фокуса / выкл)
    rumble_mix_set_enabled(0);
    CHECK(rumble_mix_strength() == 0 && !rumble_mix_enabled() && !lra.last.active);
    rumble_mix_set_enabled(1);
    CHECK(rumble_mix_strength() == 150);  // восстановило последнее ненулевое значение!

    // 7. Схлопывание стерео в моно (Pro Controller / одиночный Joy-Con)
    rumble_mix_out st = {
        .left = {0.20f, 100.0f, 0.80f, 300.0f},
        .right = {0.70f, 80.0f, 0.30f, 200.0f},
        .active = 1,
    };
    rumble_motor_out mono;
    rumble_mix_collapse_mono(&st, &mono);
    CHECK(fabsf(mono.amp_low - 0.70f) < 1e-4f && fabsf(mono.freq_low - 80.0f) < 1e-4f);
    CHECK(fabsf(mono.amp_high - 0.80f) < 1e-4f && fabsf(mono.freq_high - 300.0f) < 1e-4f);

    // 8. Аварийная остановка (on_trap)
    rumble_mix_push(&dmg);
    rumble_mix_tick(5000000000ull);
    rumble_mix_emergency_stop();
    int before = lra.calls;
    rumble_mix_push(&dmg);
    rumble_mix_tick(5020000000ull);
    CHECK(lra.calls == before);
}

int main(void)
{
    test_legacy_rumble();
    test_game_detectors();
    test_mixer_and_throttling();
    if (g_fail)
        return 1;
    printf("rumble_test: OK\n");
    return 0;
}
