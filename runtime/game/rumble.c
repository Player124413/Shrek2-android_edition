// Вибрация по событиям игры (см. rumble.h): O(1) чтение состояния пешки, камеры BaseCam, инвентаря и попаданий
// локального игрока -> события snx_rumble_ev в хостовый микшер (host/boot/rumble_mix.c).
#include "runtime/game/rumble.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime/game/menu.h"
#include "runtime/game/uobj.h"
#include "runtime/rt.h"

extern void (*hle_rumble_hook)(u16 low, u16 high, u32 ms);      // runtime/hle/misc.c (совместимость)
extern void (*hle_rumble_ev_hook)(const snx_rumble_ev *ev);     // runtime/hle/misc.c (HD Rumble 2.0)

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// ---------------------------------------------------------------- чистые расчётные функции

int game_rumble_from_health(float prev, float cur, float max, game_rumble_pulse *out)
{
    if (!(max > 0.0f) || !isfinite(max))
        max = 100.0f;
    if (!isfinite(prev) || !isfinite(cur) || !(prev > 0.0f))
        return 0;  // мусор или пешка уже мертва
    if (cur <= 0.0f) {  // гибель — длинный сильный импульс
        *out = (game_rumble_pulse){0xFFFFu, 0xFFFFu, 600u};
        return 1;
    }
    float d = prev - cur;
    if (d < max * 0.01f)  // рост здоровья, шум float, медленное убывание
        return 0;
    float frac = d / max;
    if (frac > 1.0f)
        frac = 1.0f;
    float s = 0.45f + 2.2f * frac;  // лёгкий удар ощутим, четверть полоски и больше — во всю силу
    if (s > 1.0f)
        s = 1.0f;
    float ms = 140.0f + 500.0f * frac;
    if (ms > 400.0f)
        ms = 400.0f;
    out->high = (u16)(s * 65535.0f);
    out->low = (u16)(s * 0.75f * 65535.0f);
    out->ms = (u32)ms;
    return 1;
}

int game_rumble_from_hits(int pawns, int props, game_rumble_pulse *out)
{
    if (pawns > 0) {  // враг: короткий плотный толчок, по нескольким сразу — чуть сильнее
        float s = pawns > 1 ? 0.75f : 0.6f;
        *out = (game_rumble_pulse){(u16)(s * 0.8f * 65535.0f), (u16)(s * 65535.0f), pawns > 1 ? 110u : 90u};
        return 1;
    }
    if (props > 0) {  // ящик, бочка, физический предмет — лёгкий щелчок
        *out = (game_rumble_pulse){(u16)(0.3f * 65535.0f), (u16)(0.45f * 65535.0f), 60u};
        return 1;
    }
    return 0;
}

float game_rumble_max_health(int shamrocks, int is_hero_pawn, float pawn_max_health)
{
    // По SHGame.u (Shamrock/EnergyBar/BoxOfEnergyBars/EnergyKeg.AnnouncePickup):
    // MaxHealth = min(1000, 100 * (GetInventoryCount('Shamrock') + 1)); KWPawn.MaxHealth не обновляется.
    if (is_hero_pawn && shamrocks >= 0) {
        float m = (float)(shamrocks + 1) * 100.0f;
        return clampf(m, 100.0f, 1000.0f);
    }
    if (isfinite(pawn_max_health) && pawn_max_health > 0.0f)
        return pawn_max_health;
    return 100.0f;
}

float game_rumble_cam_shake_amp(float simple_time, float simple_total, float simple_mag, float simple_decay,
                                float off_x, float off_y, float off_z, float off_time,
                                float max_roll, float roll_time, int train_on, float train_roll)
{
    float best = 0.0f;
    // 1. BaseCam.SimpleShakeView (Shrek.SpecialAttackCameraShake, BossPib, Mongo шаги, AppleTree, KWAction_Shake)
    if (isfinite(simple_time) && isfinite(simple_mag) && simple_time > 0.0f && simple_mag > 0.0f) {
        float amp = 0.0f;
        if (isfinite(simple_decay) && simple_decay > 0.0f) {
            amp = simple_mag;  // фаза плато до перехода в затухание (BaseCam.ViewShake @017f)
        } else if (isfinite(simple_total) && simple_total > 1e-4f) {
            // Защита от деления на ноль (Поправка #3)
            float r = clampf(simple_time / simple_total, 0.0f, 1.0f);
            amp = simple_mag * r;
        }
        float s = clampf(amp / 160.0f, 0.0f, 1.0f);
        if (s > best)
            best = s;
    }
    // 2. BaseCam.ClientShake (ShakeOffset / MaxShakeRoll, например Pawn.TakeFallingDamage)
    if (isfinite(off_time) && off_time > 0.0f && isfinite(off_x) && isfinite(off_y) && isfinite(off_z)) {
        float mag = sqrtf(off_x * off_x + off_y * off_y + off_z * off_z);
        float s = clampf(mag / 12.0f, 0.0f, 1.0f);
        if (s > best)
            best = s;
    }
    if (isfinite(roll_time) && roll_time > 0.0f && isfinite(max_roll)) {
        float s = clampf(fabsf(max_roll) / 1200.0f, 0.0f, 1.0f);
        if (s > best)
            best = s;
    }
    // 3. BaseCam.bDoTrainShake (тряска кареты/поезда, мягкий басовый фон)
    if (train_on && isfinite(train_roll)) {
        float s = clampf(fabsf(train_roll) / 200.0f * 0.45f, 0.0f, 0.45f);
        if (s > best)
            best = s;
    }
    return clampf(best, 0.0f, 1.0f);
}

int game_rumble_from_landing(float min_vz, int was_air_attack, snx_rumble_ev *out)
{
    if (!out)
        return 0;
    if (was_air_attack) {
        *out = (snx_rumble_ev){
            .kind = SNX_RMB_SLAM,
            .amp_low = 0.72f,
            .amp_high = 0.60f,
            .freq_low = 90.0f,
            .freq_high = 210.0f,
            .attack_ms = 0,
            .hold_ms = 40,
            .decay_ms = 110,
        };
        return 1;
    }
    if (!isfinite(min_vz) || min_vz >= -450.0f)
        return 0;  // обычный шаг / ступенька не вибрируют
    float t = clampf((-min_vz - 450.0f) / 650.0f, 0.0f, 1.0f);
    float s = 0.18f + 0.57f * t;
    *out = (snx_rumble_ev){
        .kind = SNX_RMB_LAND,
        .amp_low = s,
        .amp_high = s * 0.65f,
        .freq_low = 95.0f,
        .freq_high = 185.0f,
        .attack_ms = 0,
        .hold_ms = (u16)(15.0f + 20.0f * t),
        .decay_ms = (u16)(40.0f + 40.0f * t),
    };
    return 1;
}

s8 game_rumble_stereo_pan(float hero_x, float hero_y, float tgt_x, float tgt_y, float fwd_x, float fwd_y)
{
    if (!isfinite(hero_x) || !isfinite(hero_y) || !isfinite(tgt_x) || !isfinite(tgt_y) ||
        !isfinite(fwd_x) || !isfinite(fwd_y))
        return 0;
    float dx = tgt_x - hero_x, dy = tgt_y - hero_y;
    float d = hypotf(dx, dy);
    float fl = hypotf(fwd_x, fwd_y);
    if (!(d > 1e-3f) || !(fl > 1e-3f))
        return 0;
    // Левосторонняя Z-up система UE2 (Core.dll!0x10110cd0 FCoords::operator/=): правый вектор R = (-fy, fx)
    float rx = -fwd_y / fl, ry = fwd_x / fl;
    float dot = clampf((dx * rx + dy * ry) / d, -1.0f, 1.0f);
    long p = lroundf(dot * 100.0f);
    if (p < -100)
        p = -100;
    if (p > 100)
        p = 100;
    return (s8)p;
}

int game_rumble_from_health_ev(float prev, float cur, float max, s8 pan, snx_rumble_ev *out)
{
    if (!out)
        return 0;
    if (!(max > 0.0f) || !isfinite(max))
        max = 100.0f;
    if (!isfinite(prev) || !isfinite(cur) || !(prev > 0.0f))
        return 0;
    if (cur <= 0.0f) {  // гибель героя — глубокий долгий импульс с плавным затуханием
        *out = (snx_rumble_ev){
            .kind = SNX_RMB_DEATH,
            .pan = 0,
            .amp_low = 0.95f,
            .amp_high = 0.85f,
            .freq_low = 65.0f,
            .freq_high = 160.0f,
            .attack_ms = 15,
            .hold_ms = 220,
            .decay_ms = 380,
        };
        return 1;
    }
    float d = prev - cur;
    if (d >= max * 0.01f) {  // урон игроку
        float frac = clampf(d / max, 0.0f, 1.0f);
        float s = clampf(0.42f + 2.2f * frac, 0.0f, 1.0f);
        *out = (snx_rumble_ev){
            .kind = SNX_RMB_DAMAGE,
            .pan = pan,
            .amp_low = s,
            .amp_high = s * 0.80f,
            .freq_low = 85.0f,
            .freq_high = 190.0f,
            .attack_ms = 0,
            .hold_ms = (u16)(40.0f + 80.0f * frac),
            .decay_ms = (u16)(100.0f + 160.0f * frac),
        };
        return 1;
    }
    if (cur - prev >= 10.0f) {  // резкое лечение (EnergyBar / BoxOfEnergyBars / EnergyKeg)
        *out = (snx_rumble_ev){
            .kind = SNX_RMB_PICKUP,
            .pan = 0,
            .amp_low = 0.16f,
            .amp_high = 0.26f,
            .freq_low = 120.0f,
            .freq_high = 260.0f,
            .attack_ms = 10,
            .hold_ms = 20,
            .decay_ms = 45,
        };
        return 1;
    }
    return 0;
}

int game_rumble_from_hits_ev(int pawns, int props, int strength_buff, s8 pan, snx_rumble_ev *out)
{
    if (!out)
        return 0;
    if (pawns > 0) {
        float s = pawns > 1 ? 0.72f : 0.56f;
        if (strength_buff)
            s = clampf(s * 1.15f, 0.0f, 1.0f);
        *out = (snx_rumble_ev){
            .kind = SNX_RMB_HIT_ENEMY,
            .pan = pan,
            .amp_low = clampf(s * 0.85f, 0.0f, 1.0f),
            .amp_high = s,
            .freq_low = strength_buff ? 110.0f : 125.0f,
            .freq_high = strength_buff ? 255.0f : 280.0f,
            .attack_ms = 0,
            .hold_ms = pawns > 1 ? 30u : 25u,
            .decay_ms = pawns > 1 ? 85u : 65u,
        };
        return 1;
    }
    if (props > 0) {
        *out = (snx_rumble_ev){
            .kind = SNX_RMB_HIT_PROP,
            .pan = pan,
            .amp_low = 0.25f,
            .amp_high = 0.42f,
            .freq_low = 165.0f,
            .freq_high = 350.0f,
            .attack_ms = 0,
            .hold_ms = 15,
            .decay_ms = 45,
        };
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------- состояние детекторов (поток гостя)

static _Atomic int g_in_cutscene_pub;  // для оверлея (подсказка пропуска катсцен)

int game_rumble_in_cutscene(void) { return atomic_load_explicit(&g_in_cutscene_pub, memory_order_relaxed); }

static int g_log = -1;
static double g_test_at = -1;      // SNX_RUMBLE_TEST=<с>
static double g_hit_test_at = -1;  // SNX_RUMBLE_HIT_TEST=<с>
static u64 g_start_ns;

static void emit_ev(const snx_rumble_ev *ev)
{
    if (hle_rumble_ev_hook) {
        hle_rumble_ev_hook(ev);
        return;
    }
    if (!hle_rumble_hook)
        return;
    if (ev->flags & SNX_RMB_FLAG_STOP) {
        hle_rumble_hook(0, 0, 0);
        return;
    }
    if (ev->kind == SNX_RMB_CONT_SLIDE || ev->kind == SNX_RMB_UI)
        return;  // легаси-слот без микшера не спамим фоновым скольжением
    u16 lo = (u16)(clampf(ev->amp_low, 0.0f, 1.0f) * 65535.0f);
    u16 hi = (u16)(clampf(ev->amp_high, 0.0f, 1.0f) * 65535.0f);
    u32 ms = (u32)ev->attack_ms + (u32)ev->hold_ms + (u32)ev->decay_ms;
    hle_rumble_hook(lo, hi, ms);
}

static void emit_stop_game(void)
{
    snx_rumble_ev ev = {.kind = SNX_RMB_UI, .flags = SNX_RMB_FLAG_STOP};
    emit_ev(&ev);
}

static int alive(u32 o) { return o >= 0x10000u && o < 0x3FFFFF00u && !(o & 3u) && uo_at(rd32(g_mem, o + 4)) == o; }

// Кеш классов, свойств и индексов FName (сбрасывается при смене rt_gc_epoch)
static u32 g_epoch, g_frames, g_map_frames;
static u32 g_pc_cls, g_pc, g_kw_cls, g_cam_cls, g_hud_cls, g_cut_cls, g_lvl_cls, g_pawn_cls, g_pawn;
static u32 g_cls_shheropawn, g_cls_mongo, g_cls_shrek, g_cls_inv_coll;
static int g_names_ready;

// Свойства PlayerController / KWHeroController
static uo_prop g_p_player, g_p_pawn, g_p_myhud, g_p_kwpawn, g_p_cam;
// Свойства BaseCam
static int g_cam_ok;
static uo_prop g_p_cam_mode, g_p_ss_time, g_p_ss_total, g_p_ss_mag, g_p_ss_decay;
static uo_prop g_p_sh_off, g_p_sh_off_time, g_p_sh_roll_max, g_p_sh_roll_time;
static uo_prop g_p_train_on, g_p_train_roll, g_p_vforward;
// Свойства KWHud / KWCutTextController
static uo_prop g_p_cut_ctrl, g_p_cut_prog;
// Свойства Actor / LevelInfo
static uo_prop g_p_loc, g_p_vel, g_p_phys, g_p_level, g_p_inv;
static uo_prop g_p_pauser, g_p_spec_pause, g_p_inv_carrier;
// Свойства Pawn / KWPawn / SHPawn / ShHeroPawn
static uo_prop g_p_health, g_p_max, g_p_djump, g_p_sliding, g_p_water, g_p_bounce, g_p_str_buff;
static int g_has_max, g_pawn_is_hero, g_pawn_is_shrek;
// Свойства KWInventoryCollection
static uo_prop g_p_inum, g_p_pickup_cls;

// Кешированные FName состояний и коллекций инвентаря
static s32 g_fn_atk[13];
static s32 g_fn_start_air, g_fn_cont_air, g_fn_special, g_fn_drink, g_fn_throw_pot, g_fn_throw_sw;
static s32 g_fn_up_front, g_fn_up_back, g_fn_movie;
static s32 g_fn_coin, g_fn_shamrock;
static s32 g_fn_potions[9];
static s32 g_fn_posters[12];

// Предыдущие значения для детекторов переходов
static int g_was_paused, g_resync;
static float g_health, g_min_vz;
static u8 g_prev_phys;
static int g_prev_djump, g_prev_bounce, g_prev_water, g_was_air_atk, g_atk_grace;
static s32 g_prev_state;

static void names_init(void)
{
    if (g_names_ready)
        return;
    static const char *const atk_names[13] = {
        "stateStartAttack",     "stateAttack1",       "stateAttack1End", "stateAttack2",
        "stateAttack2End",      "stateAttack3",       "stateAttack3Attack1", "stateRunAttack",
        "stateStartAirAttack",  "stateContinueAirAttack", "stateSpecialAttack", "stateBossPibAttack",
        "stateKickAttack",
    };
    for (int i = 0; i < 13; i++)
        g_fn_atk[i] = uo_find_fname(atk_names[i]);
    g_fn_start_air = g_fn_atk[8];
    g_fn_cont_air = g_fn_atk[9];
    g_fn_special = g_fn_atk[10];
    g_fn_drink = uo_find_fname("stateDrinkPotion");
    g_fn_throw_pot = uo_find_fname("stateThrowPotion");
    g_fn_throw_sw = uo_find_fname("stateThrowSwitch");
    g_fn_up_front = uo_find_fname("stateUpEndFront");
    g_fn_up_back = uo_find_fname("stateUpEndBack");
    g_fn_movie = uo_find_fname("statePlayerInMovie");

    g_fn_coin = uo_find_fname("Coin");
    g_fn_shamrock = uo_find_fname("Shamrock");
    static const char *const pot_names[9] = {
        "Potion1sh", "Potion2sh", "Potion3sh", "Potion4sh", "Potion5sh",
        "Potion6sh", "Potion7sh", "Potion8sh", "Potion9sh",
    };
    for (int i = 0; i < 9; i++)
        g_fn_potions[i] = uo_find_fname(pot_names[i]);
    static const char *const post_names[12] = {
        "ShrekPoster",     "ShrekPoster2sh",  "ShrekPoster3sh",  "ShrekPoster4sh",
        "ShrekPoster5sh",  "ShrekPoster6sh",  "ShrekPoster7sh",  "ShrekPoster8sh",
        "ShrekPoster9sh",  "ShrekPoster10sh", "ShrekPoster11sh", "ShrekPoster12sh",
    };
    for (int i = 0; i < 12; i++)
        g_fn_posters[i] = uo_find_fname(post_names[i]);

    g_cls_shheropawn = uo_find_class("ShHeroPawn");
    g_cls_mongo = uo_find_class("Mongo");
    g_cls_shrek = uo_find_class("Shrek");
    g_cls_inv_coll = uo_find_class("KWInventoryCollection");
    if (g_cls_inv_coll) {
        if (!uo_find_prop(g_cls_inv_coll, "iNumItems", &g_p_inum))
            g_p_inum.offset = 0;
        if (!uo_find_prop(g_cls_inv_coll, "PickupClass", &g_p_pickup_cls))
            g_p_pickup_cls.offset = 0;
    }
    u32 actor = uo_find_class("Actor");
    if (actor) {
        if (!uo_find_prop(actor, "Location", &g_p_loc))
            g_p_loc.offset = 0;
        if (!uo_find_prop(actor, "Velocity", &g_p_vel))
            g_p_vel.offset = 0;
        if (!uo_find_prop(actor, "Physics", &g_p_phys))
            g_p_phys.offset = 0;
        if (!uo_find_prop(actor, "Level", &g_p_level))
            g_p_level.offset = 0;
        if (!uo_find_prop(actor, "Inventory", &g_p_inv))
            g_p_inv.offset = 0;
    }
    g_names_ready = 1;
}

static int is_attack_state(s32 st)
{
    if (st < 0)
        return 0;
    for (int i = 0; i < 13; i++)
        if (g_fn_atk[i] >= 0 && st == g_fn_atk[i])
            return 1;
    return 0;
}

static int prop_bool(u32 obj, const uo_prop *p)
{
    return (p->offset && p->bitmask) ? ((rd32(g_mem, obj + p->offset) & p->bitmask) != 0) : 0;
}

// ---------------------------------------------------------------- инвентарь (O(1) чтение кешированных коллекций)
// Все счётчики лежат в коротком связном списке Level.InventoryCarrierPawn.Inventory (~10–25 узлов KWInventoryCollection).
static u32 g_inv_carrier;
static u32 g_inv_coin, g_inv_shamrock;
static u32 g_inv_pot[9], g_inv_post[12];
static int g_inv_snap;
static int g_prev_coins, g_prev_shamrocks, g_prev_potions, g_prev_posters;
static int g_cur_shamrocks = -1;

static void inv_reset(void)
{
    g_inv_carrier = g_inv_coin = g_inv_shamrock = 0;
    memset(g_inv_pot, 0, sizeof g_inv_pot);
    memset(g_inv_post, 0, sizeof g_inv_post);
    g_inv_snap = 0;
    g_cur_shamrocks = -1;
}

static void inv_refresh_ptrs(u32 carrier)
{
    g_inv_carrier = carrier;
    g_inv_coin = g_inv_shamrock = 0;
    memset(g_inv_pot, 0, sizeof g_inv_pot);
    memset(g_inv_post, 0, sizeof g_inv_post);
    if (!alive(carrier) || !g_p_inv.offset || !g_cls_inv_coll || !g_p_inum.offset || !g_p_pickup_cls.offset)
        return;
    u32 node = rd32(g_mem, carrier + g_p_inv.offset);
    for (int step = 0; alive(node) && step < 64; step++) {
        if (uo_is_a_class(node, g_cls_inv_coll)) {
            u32 pcls = rd32(g_mem, node + g_p_pickup_cls.offset);
            if (alive(pcls)) {
                s32 fn = (s32)rd32(g_mem, pcls + UO_NAME);
                if (g_fn_coin >= 0 && fn == g_fn_coin)
                    g_inv_coin = node;
                else if (g_fn_shamrock >= 0 && fn == g_fn_shamrock)
                    g_inv_shamrock = node;
                else {
                    for (int i = 0; i < 9; i++)
                        if (g_fn_potions[i] >= 0 && fn == g_fn_potions[i]) {
                            g_inv_pot[i] = node;
                            break;
                        }
                    for (int i = 0; i < 12; i++)
                        if (g_fn_posters[i] >= 0 && fn == g_fn_posters[i]) {
                            g_inv_post[i] = node;
                            break;
                        }
                }
            }
        }
        node = rd32(g_mem, node + g_p_inv.offset);
    }
}

static int inv_read_item(u32 *slot)
{
    if (!*slot)
        return 0;
    if (!alive(*slot)) {
        *slot = 0;
        return 0;
    }
    return (int)rd32(g_mem, *slot + g_p_inum.offset);
}

static void inv_frame(u32 level, int emit_allowed)
{
    if (!alive(level) || !g_p_inv_carrier.offset)
        return;
    u32 carrier = rd32(g_mem, level + g_p_inv_carrier.offset);
    if (!alive(carrier)) {
        g_cur_shamrocks = -1;
        return;
    }
    if (carrier != g_inv_carrier) {
        inv_refresh_ptrs(carrier);
        g_inv_snap = 0;
    } else if (g_frames % 60 == 2) {
        // Раз в ~1 с проверяем, не создалась ли новая коллекция при первом подборе (AddToInventoryCollection @0076)
        inv_refresh_ptrs(carrier);
    }
    int coins = inv_read_item(&g_inv_coin);
    int shamrocks = g_inv_shamrock ? inv_read_item(&g_inv_shamrock) : 0;
    int potions = 0;
    for (int i = 0; i < 9; i++)
        potions += inv_read_item(&g_inv_pot[i]);
    int posters = 0;
    for (int i = 0; i < 12; i++)
        posters += inv_read_item(&g_inv_post[i]);
    g_cur_shamrocks = shamrocks;

    if (!g_inv_snap || g_map_frames <= 5 || !emit_allowed) {
        g_prev_coins = coins;
        g_prev_shamrocks = shamrocks;
        g_prev_potions = potions;
        g_prev_posters = posters;
        g_inv_snap = 1;
        return;
    }
    if (coins > g_prev_coins) {
        int d = coins - g_prev_coins;
        int stack = d >= 5;  // CoinStack / крупный подбор
        snx_rumble_ev ev = {
            .kind = SNX_RMB_PICKUP,
            .amp_low = stack ? 0.14f : 0.08f,
            .amp_high = stack ? 0.34f : 0.24f,
            .freq_low = 210.0f,
            .freq_high = 420.0f,
            .attack_ms = 0,
            .hold_ms = stack ? 15u : 10u,
            .decay_ms = stack ? 35u : 25u,
        };
        if (g_log)
            fprintf(stderr, "[rumble] coins +%d (total %d)\n", d, coins);
        emit_ev(&ev);
    }
    if (shamrocks > g_prev_shamrocks) {
        snx_rumble_ev ev = {
            .kind = SNX_RMB_PICKUP,
            .amp_low = 0.35f,
            .amp_high = 0.45f,
            .freq_low = 130.0f,
            .freq_high = 320.0f,
            .attack_ms = 15,
            .hold_ms = 45,
            .decay_ms = 95,
        };
        if (g_log)
            fprintf(stderr, "[rumble] shamrock +%d (total %d)\n", shamrocks - g_prev_shamrocks, shamrocks);
        emit_ev(&ev);
    }
    if (potions > g_prev_potions) {
        snx_rumble_ev ev = {
            .kind = SNX_RMB_PICKUP,
            .amp_low = 0.10f,
            .amp_high = 0.26f,
            .freq_low = 180.0f,
            .freq_high = 380.0f,
            .attack_ms = 0,
            .hold_ms = 12,
            .decay_ms = 28,
        };
        if (g_log)
            fprintf(stderr, "[rumble] potion +%d (total %d)\n", potions - g_prev_potions, potions);
        emit_ev(&ev);
    }
    if (posters > g_prev_posters) {
        snx_rumble_ev ev = {
            .kind = SNX_RMB_PICKUP,
            .amp_low = 0.28f,
            .amp_high = 0.38f,
            .freq_low = 140.0f,
            .freq_high = 340.0f,
            .attack_ms = 10,
            .hold_ms = 35,
            .decay_ms = 75,
        };
        if (g_log)
            fprintf(stderr, "[rumble] poster +%d (total %d)\n", posters - g_prev_posters, posters);
        emit_ev(&ev);
    }
    g_prev_coins = coins;
    g_prev_shamrocks = shamrocks;
    g_prev_potions = potions;
    g_prev_posters = posters;
}

// ---------------------------------------------------------------- попадания героя (с фильтрацией и стерео-панорамой)
enum { HK_PAWN, HK_KARMA, HK_PROP, HK_N };
static const char *const g_hk_cls_name[HK_N] = {"shpawn", "KWKarmaActor", "ShPropsStatic"};
static const char *const g_hk_flag_name[HK_N] = {"bWasHitInThisAttack", "bWasHitInThisAttack",
                                                 "bSHPropsStaticWasHitInThisAttack"};
#define HIT_RADIUS 600.0f  // UU: дальность удара героя с запасом (HitSomebody: радиус + AttackDist + 200)
#define MAX_TGT 1024
#define SCAN_STEP 512u
#define SCAN_PERIOD 8u
#define KIND_CACHE_N 2048u
typedef struct {
    u32 obj;
    u8 kind, last;
} hit_tgt;
static hit_tgt g_tgt[MAX_TGT];
static int g_ntgt, g_hk_ready;
static u32 g_hk_cls[HK_N], g_scan_i, g_last_count;
static uo_prop g_hk_flag[HK_N];
static struct {
    u32 cls;
    int kind;
} g_kind_cache[KIND_CACHE_N];

static void hits_reset(void)
{
    g_ntgt = 0;
    g_scan_i = 0;
    g_last_count = 0;
    g_hk_ready = 0;
    memset(g_kind_cache, 0, sizeof g_kind_cache);
}

static int hits_init(void)
{
    if (!g_p_loc.offset)
        return 0;
    int any = 0;
    for (int k = 0; k < HK_N; k++) {
        g_hk_cls[k] = uo_find_class(g_hk_cls_name[k]);
        if (g_hk_cls[k] && !uo_find_prop(g_hk_cls[k], g_hk_flag_name[k], &g_hk_flag[k]))
            g_hk_cls[k] = 0;
        any |= g_hk_cls[k] != 0;
    }
    return any;
}

static int kind_of(u32 o)
{
    u32 cls = uo_class(o);
    unsigned h = (cls * 0x9E3779B1u) >> 21;
    if (g_kind_cache[h].cls == cls)
        return g_kind_cache[h].kind;
    int kind = -1;
    for (int k = 0; k < HK_N && kind < 0; k++)
        if (g_hk_cls[k] && uo_is_a_class(o, g_hk_cls[k]))
            kind = k;
    g_kind_cache[h].cls = cls;
    g_kind_cache[h].kind = kind;
    return kind;
}

static int flag_of(u32 o, int kind)
{
    const uo_prop *f = &g_hk_flag[kind];
    return (rd32(g_mem, o + f->offset) & f->bitmask) != 0;
}

static float dist2(u32 a, u32 b)
{
    float d2 = 0.0f;
    for (int i = 0; i < 3; i++) {
        float d = rdf32(g_mem, a + g_p_loc.offset + 4u * (u32)i) - rdf32(g_mem, b + g_p_loc.offset + 4u * (u32)i);
        d2 += d * d;
    }
    return d2;
}

static void hits_try_add(u32 o)
{
    if (!o || g_ntgt == MAX_TGT)
        return;
    int kind = kind_of(o);
    if (kind < 0)
        return;
    for (int i = 0; i < g_ntgt; i++)
        if (g_tgt[i].obj == o)
            return;
    g_tgt[g_ntgt++] = (hit_tgt){o, (u8)kind, (u8)flag_of(o, kind)};
}

static void hits_scan(void)
{
    u32 n = uo_count();
    if (n < g_last_count)
        g_last_count = 0;
    if (g_last_count < n) {
        u32 limit = g_last_count + 2048u;
        if (limit > n)
            limit = n;
        for (; g_last_count < limit; g_last_count++)
            hits_try_add(uo_at(g_last_count));
    }
    if ((g_frames & (SCAN_PERIOD - 1u)) != 0)
        return;
    if (g_scan_i >= n)
        g_scan_i = 0;
    for (u32 end = g_scan_i + SCAN_STEP; g_scan_i < n && g_scan_i < end; g_scan_i++)
        hits_try_add(uo_at(g_scan_i));
}

static void hits_frame(u32 pawn, int allow_enemy, int strength_buff, float fwd_x, float fwd_y, int has_fwd)
{
    if (!g_hk_ready) {
        if (g_frames % 60 != 1)
            return;
        if (!(g_hk_ready = hits_init()))
            return;
    }
    hits_scan();
    int hit_test_fired = 0;
    if (g_hit_test_at >= 0 && (double)(rt_ticks_ns() - g_start_ns) / 1e9 >= g_hit_test_at) {
        int best = -1;
        float bd = HIT_RADIUS * HIT_RADIUS;
        for (int i = 0; i < g_ntgt; i++) {
            float d = alive(g_tgt[i].obj) && g_tgt[i].obj != pawn && !g_tgt[i].last ? dist2(g_tgt[i].obj, pawn) : bd;
            if (d < bd)
                bd = d, best = i;
        }
        if (best >= 0) {
            g_hit_test_at = -1;
            hit_test_fired = 1;
            const uo_prop *f = &g_hk_flag[g_tgt[best].kind];
            u32 o = g_tgt[best].obj;
            wr32(g_mem, o + f->offset, rd32(g_mem, o + f->offset) | f->bitmask);
            fprintf(stderr, "[rumble] SNX_RUMBLE_HIT_TEST: %s hit flag set\n", uo_name(o));
        }
    }
    int hit[HK_N] = {0};
    float hx = rdf32(g_mem, pawn + g_p_loc.offset);
    float hy = rdf32(g_mem, pawn + g_p_loc.offset + 4u);
    float pan_sum = 0.0f;
    int pan_cnt = 0;
    for (int i = 0; i < g_ntgt;) {
        hit_tgt *t = &g_tgt[i];
        if (!alive(t->obj)) {
            *t = g_tgt[--g_ntgt];
            continue;
        }
        int f = flag_of(t->obj, t->kind);
        if (f && !t->last && t->obj != pawn && dist2(t->obj, pawn) < HIT_RADIUS * HIT_RADIUS) {
            // Защита от сторонних срабатываний на врагах (компаньон/скрипт), когда герой не в атаке
            if (t->kind != HK_PAWN || allow_enemy || hit_test_fired) {
                hit[t->kind]++;
                if (has_fwd) {
                    float tx = rdf32(g_mem, t->obj + g_p_loc.offset);
                    float ty = rdf32(g_mem, t->obj + g_p_loc.offset + 4u);
                    pan_sum += (float)game_rumble_stereo_pan(hx, hy, tx, ty, fwd_x, fwd_y);
                    pan_cnt++;
                }
                if (g_log)
                    fprintf(stderr, "[rumble] hero hit %s\n", uo_name(t->obj));
            }
        }
        t->last = (u8)f;
        i++;
    }
    s8 pan = pan_cnt > 0 ? (s8)lroundf(pan_sum / (float)pan_cnt) : 0;
    snx_rumble_ev ev;
    if (game_rumble_from_hits_ev(hit[HK_PAWN], hit[HK_KARMA] + hit[HK_PROP], strength_buff, pan, &ev))
        emit_ev(&ev);
}

// ---------------------------------------------------------------- поиск контроллера и кеш классов

static u32 find_local_pc(void)
{
    g_pc_cls = uo_find_class("PlayerController");
    if (!g_pc_cls || !uo_find_prop(g_pc_cls, "Player", &g_p_player) || !uo_find_prop(g_pc_cls, "Pawn", &g_p_pawn))
        return 0;
    if (!uo_find_prop(g_pc_cls, "myHUD", &g_p_myhud))
        g_p_myhud.offset = 0;
    for (u32 i = 0, n = uo_count(); i < n; i++) {
        u32 o = uo_at(i);
        if (o && uo_is_a_class(o, g_pc_cls) && rd32(g_mem, o + g_p_player.offset))
            return o;
    }
    return 0;
}

static void cam_bind(u32 cam)
{
    u32 cls = uo_class(cam);
    if (cls == g_cam_cls)
        return;
    g_cam_cls = cls;
    g_cam_ok = uo_find_prop(cls, "CameraMode", &g_p_cam_mode);
    if (!uo_find_prop(cls, "SimpleShakeTime", &g_p_ss_time))
        g_p_ss_time.offset = 0;
    if (!uo_find_prop(cls, "SimpleShakeTotalTime", &g_p_ss_total))
        g_p_ss_total.offset = 0;
    if (!uo_find_prop(cls, "SimpleShakeMag", &g_p_ss_mag))
        g_p_ss_mag.offset = 0;
    if (!uo_find_prop(cls, "SimpleShakeDecayTime", &g_p_ss_decay))
        g_p_ss_decay.offset = 0;
    if (!uo_find_prop(cls, "ShakeOffset", &g_p_sh_off))
        g_p_sh_off.offset = 0;
    if (!uo_find_prop(cls, "ShakeOffsetTime", &g_p_sh_off_time))
        g_p_sh_off_time.offset = 0;
    if (!uo_find_prop(cls, "MaxShakeRoll", &g_p_sh_roll_max))
        g_p_sh_roll_max.offset = 0;
    if (!uo_find_prop(cls, "ShakeRollTime", &g_p_sh_roll_time))
        g_p_sh_roll_time.offset = 0;
    if (!uo_find_prop(cls, "bDoTrainShake", &g_p_train_on))
        g_p_train_on.offset = 0;
    if (!uo_find_prop(cls, "fTrainRoll", &g_p_train_roll))
        g_p_train_roll.offset = 0;
    if (!uo_find_prop(cls, "vForward", &g_p_vforward))
        g_p_vforward.offset = 0;
}

static int read_cut_hud(u32 pc)
{
    if (!g_p_myhud.offset)
        return 0;
    u32 hud = rd32(g_mem, pc + g_p_myhud.offset);
    if (!alive(hud))
        return 0;
    u32 hcls = uo_class(hud);
    if (hcls != g_hud_cls) {
        g_hud_cls = hcls;
        if (!uo_find_prop(hcls, "CutTextController", &g_p_cut_ctrl))
            g_p_cut_ctrl.offset = 0;
    }
    if (!g_p_cut_ctrl.offset)
        return 0;
    u32 ctc = rd32(g_mem, hud + g_p_cut_ctrl.offset);
    if (!alive(ctc))
        return 0;
    u32 ccls = uo_class(ctc);
    if (ccls != g_cut_cls) {
        g_cut_cls = ccls;
        if (!uo_find_prop(ccls, "bCutSceneInProgress", &g_p_cut_prog))
            g_p_cut_prog.offset = 0;
    }
    return prop_bool(ctc, &g_p_cut_prog);
}

static void level_bind(u32 level)
{
    u32 lcls = uo_class(level);
    if (lcls == g_lvl_cls)
        return;
    g_lvl_cls = lcls;
    if (!uo_find_prop(lcls, "Pauser", &g_p_pauser))
        g_p_pauser.offset = 0;
    if (!uo_find_prop(lcls, "bInSpecialPauseMode", &g_p_spec_pause))
        g_p_spec_pause.offset = 0;
    if (!uo_find_prop(lcls, "InventoryCarrierPawn", &g_p_inv_carrier))
        g_p_inv_carrier.offset = 0;
}

static void cam_shake_frame(u32 cam)
{
    float ss_t = g_p_ss_time.offset ? rdf32(g_mem, cam + g_p_ss_time.offset) : 0.0f;
    float ss_tot = g_p_ss_total.offset ? rdf32(g_mem, cam + g_p_ss_total.offset) : 0.0f;
    float ss_mag = g_p_ss_mag.offset ? rdf32(g_mem, cam + g_p_ss_mag.offset) : 0.0f;
    float ss_dec = g_p_ss_decay.offset ? rdf32(g_mem, cam + g_p_ss_decay.offset) : 0.0f;
    float ox = 0.0f, oy = 0.0f, oz = 0.0f, ot = 0.0f;
    if (g_p_sh_off.offset && g_p_sh_off_time.offset) {
        ot = rdf32(g_mem, cam + g_p_sh_off_time.offset);
        if (ot > 0.0f) {
            ox = rdf32(g_mem, cam + g_p_sh_off.offset);
            oy = rdf32(g_mem, cam + g_p_sh_off.offset + 4u);
            oz = rdf32(g_mem, cam + g_p_sh_off.offset + 8u);
        }
    }
    float rm = g_p_sh_roll_max.offset ? rdf32(g_mem, cam + g_p_sh_roll_max.offset) : 0.0f;
    float rt = g_p_sh_roll_time.offset ? rdf32(g_mem, cam + g_p_sh_roll_time.offset) : 0.0f;
    int tr_on = prop_bool(cam, &g_p_train_on);
    float tr_r = (tr_on && g_p_train_roll.offset) ? rdf32(g_mem, cam + g_p_train_roll.offset) : 0.0f;

    float s = game_rumble_cam_shake_amp(ss_t, ss_tot, ss_mag, ss_dec, ox, oy, oz, ot, rm, rt, tr_on, tr_r);
    if (s > 0.01f) {
        snx_rumble_ev ev = {
            .kind = SNX_RMB_CONT_SHAKE,
            .flags = SNX_RMB_FLAG_CONT,
            .pan = 0,
            .amp_low = clampf(s * 0.85f, 0.0f, 1.0f),
            .amp_high = clampf(s * 0.45f, 0.0f, 1.0f),
            .freq_low = 95.0f - 40.0f * s,
            .freq_high = 210.0f - 60.0f * s,
            .attack_ms = 0,
            .hold_ms = 80,
            .decay_ms = 60,
        };
        emit_ev(&ev);
    }
}

void game_rumble_frame(void)
{
    if (g_log < 0) {
        g_log = getenv("SNX_LOG_RUMBLE") != NULL;
        const char *t = getenv("SNX_RUMBLE_TEST");
        g_test_at = t ? atof(t) : -1;
        t = getenv("SNX_RUMBLE_HIT_TEST");
        g_hit_test_at = t ? atof(t) : -1;
        g_start_ns = rt_ticks_ns();
    }
    if ((!hle_rumble_ev_hook && !hle_rumble_hook) || !uo_init())
        return;
    g_frames++;
    g_map_frames++;
    u32 ep = __atomic_load_n(&rt_gc_epoch, __ATOMIC_RELAXED);
    if (ep != g_epoch) {  // смена карты / сборка мусора: сбросить все кеши
        g_epoch = ep;
        g_map_frames = 0;
        g_pc = g_pawn = g_pawn_cls = g_kw_cls = g_cam_cls = g_hud_cls = g_cut_cls = g_lvl_cls = 0;
        g_names_ready = g_cam_ok = 0;
        g_resync = 1;
        inv_reset();
        hits_reset();
        atomic_store_explicit(&g_in_cutscene_pub, 0, memory_order_relaxed);
    }
    names_init();

    if (g_pc && (g_frames % 120 == 0) && (!alive(g_pc) || !rd32(g_mem, g_pc + g_p_player.offset)))
        g_pc = g_pawn = 0;
    if (!g_pc && g_frames % 60 == 1)
        g_pc = find_local_pc();
    if (!g_pc) {
        atomic_store_explicit(&g_in_cutscene_pub, 0, memory_order_relaxed);
        return;
    }

    // Свойства KWHeroController (Camera, KWPawn)
    u32 pc_cls = uo_class(g_pc);
    if (pc_cls != g_kw_cls) {
        g_kw_cls = pc_cls;
        if (!uo_find_prop(pc_cls, "KWPawn", &g_p_kwpawn))
            g_p_kwpawn.offset = 0;
        if (!uo_find_prop(pc_cls, "Camera", &g_p_cam))
            g_p_cam.offset = 0;
    }

    // Проверка паузы (меню игры или LevelInfo.Pauser / bInSpecialPauseMode)
    u32 level = g_p_level.offset ? rd32(g_mem, g_pc + g_p_level.offset) : 0;
    int lvl_paused = 0;
    if (alive(level)) {
        level_bind(level);
        if (g_p_pauser.offset && rd32(g_mem, level + g_p_pauser.offset))
            lvl_paused = 1;
        if (prop_bool(level, &g_p_spec_pause))
            lvl_paused = 1;
    }
    int menu_open = game_menu_open(NULL);
    if (menu_open || lvl_paused) {
        if (!g_was_paused)
            emit_stop_game();
        g_was_paused = 1;
        g_resync = 1;
        atomic_store_explicit(&g_in_cutscene_pub, 0, memory_order_relaxed);
        return;
    }
    if (g_was_paused) {
        g_was_paused = 0;
        g_resync = 1;
    }

    // Камера BaseCam (режим, тряска, vForward для стерео-панорамы)
    u32 cam = g_p_cam.offset ? rd32(g_mem, g_pc + g_p_cam.offset) : 0;
    u8 cam_mode = 3;  // CM_Standard по умолчанию
    float fwd_x = 1.0f, fwd_y = 0.0f;
    int has_fwd = 0;
    if (alive(cam)) {
        cam_bind(cam);
        if (g_cam_ok)
            cam_mode = g_mem[cam + g_p_cam_mode.offset];
        if (g_p_vforward.offset) {
            fwd_x = rdf32(g_mem, cam + g_p_vforward.offset);
            fwd_y = rdf32(g_mem, cam + g_p_vforward.offset + 4u);
            has_fwd = isfinite(fwd_x) && isfinite(fwd_y);
        }
        // Тряска камеры работает и в катсценах (кроме камеры главного меню CM_MenuCam = 13)
        if (cam_mode != 13)
            cam_shake_frame(cam);
    }

    // Пешка контроллера и определение катсцены
    u32 pc_pawn = rd32(g_mem, g_pc + g_p_pawn.offset);
    u32 kw_pawn = g_p_kwpawn.offset ? rd32(g_mem, g_pc + g_p_kwpawn.offset) : 0;
    u32 pawn = pc_pawn ? pc_pawn : kw_pawn;
    s32 cur_state = alive(pawn) ? uo_state_fname(pawn) : -1;
    int cut_hud = read_cut_hud(g_pc);
    int is_menu_cam = (cam_mode == 13);
    int real_cutscene = !is_menu_cam && (cam_mode == 7 || cut_hud || (g_fn_movie >= 0 && cur_state == g_fn_movie));
    int suppress_gameplay = real_cutscene || is_menu_cam || !pc_pawn;
    atomic_store_explicit(&g_in_cutscene_pub, real_cutscene ? 1 : 0, memory_order_relaxed);

    if (g_log && g_frames % 600 == 0) {
        fprintf(stderr, "[rumble] frame %u: pc %08x %s, pawn %08x %s, cam_mode %u, cut %d, tgts %d\n",
                g_frames, g_pc, uo_name(g_pc), pawn, uo_name(pawn), cam_mode, real_cutscene, g_ntgt);
    }

    // Обновляем кеш инвентаря (в катсцене только синхронизируем, не вибрируем)
    inv_frame(level, !suppress_gameplay && !g_resync);

    if (suppress_gameplay || !alive(pawn)) {
        g_resync = 1;
        return;
    }

    // Кеш свойств класса пешки (при смене героя Шрек <-> Осёл <-> Кот <-> Жеребец и т. д.)
    u32 cls = uo_class(pawn);
    if (cls != g_pawn_cls) {
        if (!uo_find_prop(cls, "Health", &g_p_health)) {
            g_pawn = 0;
            return;
        }
        g_has_max = uo_find_prop(cls, "MaxHealth", &g_p_max) || uo_find_prop(cls, "HealthMax", &g_p_max);
        if (!uo_find_prop(cls, "bDoingDoubleJump", &g_p_djump))
            g_p_djump.offset = 0;
        if (!uo_find_prop(cls, "bIsSliding", &g_p_sliding))
            g_p_sliding.offset = 0;
        if (!uo_find_prop(cls, "bInWater", &g_p_water))
            g_p_water.offset = 0;
        if (!uo_find_prop(cls, "bUseBouncePad", &g_p_bounce))
            g_p_bounce.offset = 0;
        if (!uo_find_prop(cls, "bHasStrengthPotion", &g_p_str_buff))
            g_p_str_buff.offset = 0;
        g_pawn_is_hero = g_cls_shheropawn && uo_is_a_class(pawn, g_cls_shheropawn) &&
                         !(g_cls_mongo && uo_is_a_class(pawn, g_cls_mongo));
        g_pawn_is_shrek = g_cls_shrek && uo_is_a_class(pawn, g_cls_shrek);
        g_pawn_cls = cls;
        g_resync = 1;
    }

    float h = rdf32(g_mem, pawn + g_p_health.offset);
    float pawn_max = g_has_max ? rdf32(g_mem, pawn + g_p_max.offset) : 100.0f;
    float max_hp = game_rumble_max_health(g_cur_shamrocks, g_pawn_is_hero, pawn_max);
    u8 cur_phys = g_p_phys.offset ? g_mem[pawn + g_p_phys.offset] : 1u;
    float vx = 0.0f, vy = 0.0f, vz = 0.0f;
    if (g_p_vel.offset) {
        vx = rdf32(g_mem, pawn + g_p_vel.offset);
        vy = rdf32(g_mem, pawn + g_p_vel.offset + 4u);
        vz = rdf32(g_mem, pawn + g_p_vel.offset + 8u);
    }
    int djump_now = prop_bool(pawn, &g_p_djump);
    int sliding_now = prop_bool(pawn, &g_p_sliding);
    int water_now = prop_bool(pawn, &g_p_water);
    int bounce_now = prop_bool(pawn, &g_p_bounce);
    int str_buff = prop_bool(pawn, &g_p_str_buff);

    if (pawn != g_pawn || g_resync) {  // смена пешки / выход из катсцены или паузы — тихо запомнить
        if (g_log && pawn != g_pawn)
            fprintf(stderr, "[rumble] player pawn %s health %.1f/%.1f (shamrocks %d)\n",
                    uo_name(pawn), h, max_hp, g_cur_shamrocks);
        g_pawn = pawn;
        g_health = h;
        g_prev_phys = cur_phys;
        g_min_vz = 0.0f;
        g_prev_djump = djump_now;
        g_prev_bounce = bounce_now;
        g_prev_water = water_now;
        g_prev_state = cur_state;
        g_was_air_atk = 0;
        g_atk_grace = 0;
        g_resync = 0;
        return;
    }

    // Состояние атаки героя (для фильтра попаданий и Ground Slam)
    if (is_attack_state(cur_state))
        g_atk_grace = 2;
    else if (g_atk_grace > 0)
        g_atk_grace--;
    int is_air_atk = (g_fn_start_air >= 0 && cur_state == g_fn_start_air) ||
                     (g_fn_cont_air >= 0 && cur_state == g_fn_cont_air);

    // 1. Попадания героя по врагам и предметам
    hits_frame(pawn, g_atk_grace > 0, str_buff, fwd_x, fwd_y, has_fwd);

    // Отладочный тест урона (SNX_RUMBLE_TEST)
    if (g_test_at >= 0 && (double)(rt_ticks_ns() - g_start_ns) / 1e9 >= g_test_at && h > 0.0f) {
        g_test_at = -1;
        h -= max_hp * 0.25f;
        wrf32(g_mem, pawn + g_p_health.offset, h);
        fprintf(stderr, "[rumble] SNX_RUMBLE_TEST: health -> %.1f of %.1f\n", h, max_hp);
    }

    // 2. Здоровье: урон / гибель / резкое лечение
    snx_rumble_ev ev;
    int dmg_fired = 0;
    if (game_rumble_from_health_ev(g_health, h, max_hp, 0, &ev)) {
        if (ev.kind == SNX_RMB_DAMAGE || ev.kind == SNX_RMB_DEATH)
            dmg_fired = 1;
        if (g_log)
            fprintf(stderr, "[rumble] health %.1f -> %.1f of %.1f (kind %u)\n", g_health, h, max_hp, ev.kind);
        emit_ev(&ev);
    }

    // 3. Падение, приземление, удар в падении (Ground Slam) и батут
    if (cur_phys == 2u /* PHYS_Falling */) {
        if (isfinite(vz) && vz < g_min_vz)
            g_min_vz = vz;
    } else if (g_prev_phys == 2u && cur_phys == 1u /* PHYS_Walking */) {
        if (!bounce_now && game_rumble_from_landing(g_min_vz, g_was_air_atk || is_air_atk, &ev)) {
            if (g_log)
                fprintf(stderr, "[rumble] land vz=%.0f air_atk=%d\n", g_min_vz, g_was_air_atk || is_air_atk);
            emit_ev(&ev);
        }
        g_min_vz = 0.0f;
    } else {
        g_min_vz = 0.0f;
    }
    if (bounce_now && !g_prev_bounce) {
        snx_rumble_ev bev = {
            .kind = SNX_RMB_LAND,
            .amp_low = 0.26f,
            .amp_high = 0.34f,
            .freq_low = 115.0f,
            .freq_high = 265.0f,
            .attack_ms = 0,
            .hold_ms = 20,
            .decay_ms = 70,
        };
        if (g_log)
            fprintf(stderr, "[rumble] bounce pad\n");
        emit_ev(&bev);
    }

    // 4. Двойной прыжок
    if (djump_now && !g_prev_djump) {
        snx_rumble_ev jev = {
            .kind = SNX_RMB_JUMP,
            .amp_low = 0.20f,
            .amp_high = 0.28f,
            .freq_low = 145.0f,
            .freq_high = 290.0f,
            .attack_ms = 0,
            .hold_ms = 15,
            .decay_ms = 35,
        };
        if (g_log)
            fprintf(stderr, "[rumble] double jump\n");
        emit_ev(&jev);
    }

    // 5. Вход в воду
    if (water_now && !g_prev_water) {
        snx_rumble_ev wev = {
            .kind = SNX_RMB_LAND,
            .amp_low = 0.22f,
            .amp_high = 0.30f,
            .freq_low = 90.0f,
            .freq_high = 220.0f,
            .attack_ms = 10,
            .hold_ms = 20,
            .decay_ms = 55,
        };
        if (g_log)
            fprintf(stderr, "[rumble] water splash\n");
        emit_ev(&wev);
    }

    // 6. Скольжение по горке (непрерывный канал; в прыжке Physics != 1 и канал сам затухает)
    if (sliding_now && cur_phys == 1u && isfinite(vx) && isfinite(vy)) {
        float spd = hypotf(vx, vy);
        if (spd > 250.0f) {
            float t = clampf((spd - 250.0f) / 1200.0f, 0.0f, 1.0f);
            float a = 0.04f + 0.10f * t;
            snx_rumble_ev sev = {
                .kind = SNX_RMB_CONT_SLIDE,
                .flags = SNX_RMB_FLAG_CONT,
                .amp_low = a * 0.70f,
                .amp_high = a,
                .freq_low = 135.0f,
                .freq_high = 295.0f,
                .attack_ms = 0,
                .hold_ms = 80,
                .decay_ms = 50,
            };
            emit_ev(&sev);
        }
    }

    // 7. Переходы состояний UnrealScript (зелья, рычаг, суператака, опрокидывание)
    if (cur_state >= 0 && cur_state != g_prev_state) {
        if (g_fn_drink >= 0 && cur_state == g_fn_drink) {
            snx_rumble_ev pev = {
                .kind = SNX_RMB_JUMP, .amp_low = 0.24f, .amp_high = 0.30f,
                .freq_low = 95.0f, .freq_high = 240.0f, .attack_ms = 30, .hold_ms = 25, .decay_ms = 85,
            };
            emit_ev(&pev);
        } else if (g_fn_throw_pot >= 0 && cur_state == g_fn_throw_pot) {
            snx_rumble_ev pev = {
                .kind = SNX_RMB_JUMP, .amp_low = 0.18f, .amp_high = 0.32f,
                .freq_low = 165.0f, .freq_high = 340.0f, .attack_ms = 0, .hold_ms = 12, .decay_ms = 33,
            };
            emit_ev(&pev);
        } else if (g_fn_throw_sw >= 0 && cur_state == g_fn_throw_sw) {
            snx_rumble_ev pev = {
                .kind = SNX_RMB_JUMP, .amp_low = 0.28f, .amp_high = 0.38f,
                .freq_low = 130.0f, .freq_high = 300.0f, .attack_ms = 0, .hold_ms = 18, .decay_ms = 47,
            };
            emit_ev(&pev);
        } else if (g_fn_special >= 0 && cur_state == g_fn_special && !g_pawn_is_shrek) {
            // У Шрека суператака вызывает SimpleShakeView; у Осла/Кота — свой импульс
            snx_rumble_ev pev = {
                .kind = SNX_RMB_SLAM, .amp_low = 0.55f, .amp_high = 0.50f,
                .freq_low = 105.0f, .freq_high = 240.0f, .attack_ms = 0, .hold_ms = 35, .decay_ms = 80,
            };
            emit_ev(&pev);
        } else if (!dmg_fired && ((g_fn_up_front >= 0 && cur_state == g_fn_up_front) ||
                                  (g_fn_up_back >= 0 && cur_state == g_fn_up_back))) {
            snx_rumble_ev kev = {
                .kind = SNX_RMB_DAMAGE, .amp_low = 0.55f, .amp_high = 0.45f,
                .freq_low = 75.0f, .freq_high = 165.0f, .attack_ms = 0, .hold_ms = 45, .decay_ms = 120,
            };
            emit_ev(&kev);
        }
    }

    g_health = h;
    g_prev_phys = cur_phys;
    g_prev_djump = djump_now;
    g_prev_bounce = bounce_now;
    g_prev_water = water_now;
    g_prev_state = cur_state;
    g_was_air_atk = is_air_atk;
}
