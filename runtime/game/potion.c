// Радиальное колесо зелий на удержание ZL (см. potion.h).
// Инвентарь зелий Shrek 2 (подтверждено по SHGame.u: ShHeroController.DoIHaveThisPotion / UsePotion /
// DriveThroughMenu.SetInventoryDisplay и KWGame.u: KWPawn.GetInventoryCount):
//   ShHeroController -> Actor.Level (LevelInfo) -> InventoryCarrierPawn -> Actor.Inventory (связный список
//   KWInventoryCollection, шаг по Actor.Inventory; PickupClass = Potion1sh..Potion9sh, iNumItems = количество).
// ВАЖНО: в скриптах SHGame слоты 1 и 5 переставлены относительно номеров классов PotionNsh:
//   slot 0 -> Potion1sh, slot 1 -> Potion6sh (Frog), slot 2 -> Potion3sh, slot 3 -> Potion4sh,
//   slot 4 -> Potion5sh, slot 5 -> Potion2sh (Shrink Self), slot 6 -> Potion7sh, slot 7 -> Potion8sh,
//   slot 8 -> Potion9sh.
// В обычном геймплейном кадре (колесо закрыто и аура slow-mo погашена) game_potion_frame() и
// game_potion_draw_overlay() делают чтение атомиков и мгновенно выходят (0,000 мс).
#include "runtime/game/potion.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "runtime/game/menu.h"
#include "runtime/game/uobj.h"
#include "runtime/hle/overlay.h"
#include "runtime/rt.h"

#define POTION_PI 3.14159265358979323846f
#define POTION_TWO_PI 6.28318530717958647692f
#define POTION_DEADZONE 0.30f

typedef struct {
    const char *cls_name;      // имя PickupClass ('Potion1sh'..'Potion9sh')
    const char *name[2];       // [0] EN, [1] RU (название для центрального медальона)
    const char *short_name[2]; // читаемая короткая подпись сектора
    const char *short_tag[2];  // ультракомпактная подпись при 7..9 секторах
    int is_drink;              // 1 — Drink (круглая колба), 0 — Throw (гранёный флакон)
    u32 color;                 // цвет жидкости в колбе и акцента сектора
} potion_desc;

static const potion_desc g_desc[GAME_POTION_COUNT] = {
    // 0: клавиша 1 — Ka-Pow Extra Strength Potion / Зелье силы «Богатырь»
    {"Potion1sh", {"Strength", "Сила"}, {"Strength", "Сила"}, {"STR", "СИЛ"}, 1, OV_RGBA(242, 92, 46, 255)},
    // 1: клавиша 2 — Frog Nog Supreme / Жабья вода «Ква-ква» (SWAP: Potion6sh!)
    {"Potion6sh", {"Frog", "Лягушка"}, {"Frog", "Лягушка"}, {"FRG", "ЛЯГ"}, 0, OV_RGBA(94, 222, 76, 255)},
    // 2: клавиша 3 — See Me Not Invisibility Cream / Крем «Невидимка»
    {"Potion3sh", {"Invisibility", "Невидимость"}, {"Invis.", "Невид."}, {"INV", "НЕВ"}, 1, OV_RGBA(182, 226, 255, 255)},
    // 3: клавиша 4 — 40 Winks Sleeping Gas / Сонный газ «7-й сон»
    {"Potion4sh", {"Sleep", "Сон"}, {"Sleep", "Сон"}, {"SLP", "СОН"}, 0, OV_RGBA(178, 118, 248, 255)},
    // 4: клавиша 5 — BO Noxious Stink Potion / Вонючее зелье «Пот ядрёный»
    {"Potion5sh", {"Stink", "Вонь"}, {"Stink", "Вонь"}, {"STK", "ВОН"}, 0, OV_RGBA(196, 214, 58, 255)},
    // 5: клавиша 6 — Wee Me Shrink Drink / Зелье «Мальчик-с-пальчик» (SWAP: Potion2sh!)
    {"Potion2sh", {"Shrink Self", "Уменьш. себя"}, {"Shrink", "Малец"}, {"SHR", "МАЛ"}, 1, OV_RGBA(82, 158, 252, 255)},
    // 6: клавиша 7 — Itsy Bitsy Dust / Пыльца «Для мальца»
    {"Potion7sh", {"Shrink Foes", "Уменьш. врагов"}, {"Dust", "Пыльца"}, {"DST", "ПЫЛ"}, 0, OV_RGBA(64, 222, 202, 255)},
    // 7: клавиша 8 — Flash Freeze Frosty Flakes / Морозные хлопья «Замерзайка»
    {"Potion8sh", {"Freeze", "Заморозка"}, {"Freeze", "Лёд"}, {"FRZ", "ЛЁД"}, 0, OV_RGBA(112, 232, 255, 255)},
    // 8: клавиша 9 — Sweetest Delights Love Potion / Приворотное зелье «Очаровашка»
    {"Potion9sh", {"Love", "Любовь"}, {"Love", "Любовь"}, {"LOV", "ЛЮБ"}, 0, OV_RGBA(248, 108, 178, 255)},
};

// ---------------------------------------------------------------- чистая логика (маппинг и геометрия)
int game_potion_slot_from_class(const char *class_name)
{
    if (!class_name || !*class_name)
        return -1;
    for (int i = 0; i < GAME_POTION_COUNT; i++)
        if (!strcasecmp(g_desc[i].cls_name, class_name))
            return i;
    return -1;
}

const char *game_potion_class_of_slot(int slot)
{
    return (slot >= 0 && slot < GAME_POTION_COUNT) ? g_desc[slot].cls_name : NULL;
}

int game_potion_build_sectors(const int counts[GAME_POTION_COUNT], int out_slots[GAME_POTION_COUNT])
{
    if (!counts || !out_slots)
        return 0;
    int k = 0;
    for (int i = 0; i < GAME_POTION_COUNT; i++)
        if (counts[i] > 0)
            out_slots[k++] = i;
    return k;
}

int game_potion_pick_sector(int n_sectors, float rx, float ry, float deadzone)
{
    if (n_sectors <= 0)
        return -1;
    if (deadzone < 0.0f)
        deadzone = 0.0f;
    float mag = hypotf(rx, ry);
    if (mag < deadzone || mag < 1e-5f)
        return -1;
    if (n_sectors == 1)
        return 0;
    // Угол по часовой стрелке от верха (rx=0, ry=-1 -> 0; rx=1, ry=0 -> PI/2; rx=0, ry=1 -> PI)
    float theta = atan2f(rx, -ry);
    if (theta < 0.0f)
        theta += POTION_TWO_PI;
    float step = POTION_TWO_PI / (float)n_sectors;
    int idx = (int)floorf((theta + step * 0.5f) / step) % n_sectors;
    if (idx < 0)
        idx += n_sectors;
    return idx;
}

// ---------------------------------------------------------------- состояние хоста и снимка гостя
static _Atomic int g_enabled = 1;
static _Atomic int g_want_vis;
static _Atomic int g_can_use;
static _Atomic u64 g_open_ns;
static _Atomic u32 g_slowmo_aura_u8;  // 0..255 — интенсивность магической ауры замедления времени
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static float g_rx, g_ry;
static int g_counts[GAME_POTION_COUNT];
static int g_in_use;
static int g_have_snapshot;
static int g_sel_slot = -1;  // выбранный слот 0..8 (-1 — ничего не выбрано)

static void recompute_selection_locked(void)
{
    if (!atomic_load_explicit(&g_want_vis, memory_order_relaxed) || !g_have_snapshot || g_in_use) {
        g_sel_slot = -1;
        return;
    }
    int slots[GAME_POTION_COUNT];
    int n = game_potion_build_sectors(g_counts, slots);
    int idx = game_potion_pick_sector(n, g_rx, g_ry, POTION_DEADZONE);
    g_sel_slot = (idx >= 0 && idx < n) ? slots[idx] : -1;
}

void game_potion_set_enabled(int on) { atomic_store_explicit(&g_enabled, on ? 1 : 0, memory_order_relaxed); }
int game_potion_enabled(void) { return atomic_load_explicit(&g_enabled, memory_order_relaxed); }

void game_potion_set_slowmo_aura(float intensity)
{
    if (intensity < 0.0f)
        intensity = 0.0f;
    else if (intensity > 1.0f)
        intensity = 1.0f;
    u32 v = (u32)(intensity * 255.0f + 0.5f);
    atomic_store_explicit(&g_slowmo_aura_u8, v, memory_order_relaxed);
}

float game_potion_slowmo_aura(void)
{
    return (float)atomic_load_explicit(&g_slowmo_aura_u8, memory_order_relaxed) / 255.0f;
}

void game_potion_set_wheel(int visible, float rx, float ry)
{
    int vis = visible && game_potion_enabled();
    int prev = atomic_exchange_explicit(&g_want_vis, vis, memory_order_acq_rel);
    if (vis && !prev)
        atomic_store_explicit(&g_open_ns, rt_ticks_ns(), memory_order_relaxed);
    pthread_mutex_lock(&g_lock);
    g_rx = vis ? rx : 0.0f;
    g_ry = vis ? ry : 0.0f;
    recompute_selection_locked();
    pthread_mutex_unlock(&g_lock);
}

int game_potion_selected_slot(void)
{
    pthread_mutex_lock(&g_lock);
    int s = g_sel_slot;
    pthread_mutex_unlock(&g_lock);
    return s;
}

int game_potion_can_use(void) { return atomic_load_explicit(&g_can_use, memory_order_relaxed); }

// ---------------------------------------------------------------- чтение инвентаря в потоке гостя (только при открытом колесе)
static u32 g_epoch;
static u32 g_pc_cls, g_pc;
static u32 g_potion_cls[GAME_POTION_COUNT];
static u32 g_open_frames;
static struct {
    uo_prop player, level, carrier, inv, pickup_cls, num_items, potion_in_use;
    int pc_ok, inv_ok;
} g_off;

static int alive(u32 o) { return o && uo_at(rd32(g_mem, o + 4)) == o; }

static void reset_cache(void)
{
    g_pc = g_pc_cls = 0;
    memset(g_potion_cls, 0, sizeof g_potion_cls);
    memset(&g_off, 0, sizeof g_off);
}

static u32 find_local_pc(void)
{
    g_pc_cls = uo_find_class("PlayerController");
    if (!g_pc_cls || !uo_find_prop(g_pc_cls, "Player", &g_off.player) || !uo_find_prop(g_pc_cls, "Level", &g_off.level))
        return 0;
    for (u32 i = 0, n = uo_count(); i < n; i++) {
        u32 o = uo_at(i);
        if (o && uo_is_a_class(o, g_pc_cls) && rd32(g_mem, o + g_off.player.offset))
            return o;
    }
    return 0;
}

static void refresh_inventory(void)
{
    int counts[GAME_POTION_COUNT] = {0};
    int in_use = 0;
    int valid = 0;

    if (!uo_init())
        return;

    u32 ep = __atomic_load_n(&rt_gc_epoch, __ATOMIC_RELAXED);
    if (ep != g_epoch) {
        g_epoch = ep;
        reset_cache();
    }
    if (g_pc && (!alive(g_pc) || !rd32(g_mem, g_pc + g_off.player.offset))) {
        g_pc = 0;
        g_off.pc_ok = 0;
    }
    if (!g_pc)
        g_pc = find_local_pc();
    if (!g_pc)
        goto publish;

    u32 pc_cls = uo_class(g_pc);
    if (!g_off.pc_ok) {
        uo_find_prop(pc_cls, "bPotionInUse", &g_off.potion_in_use);
        g_off.pc_ok = 1;
    }
    if (g_off.potion_in_use.bitmask)
        in_use = (rd32(g_mem, g_pc + g_off.potion_in_use.offset) & g_off.potion_in_use.bitmask) != 0;

    u32 lvl = rd32(g_mem, g_pc + g_off.level.offset);
    if (!alive(lvl))
        goto publish;

    if (!g_off.carrier.offset) {
        u32 lvl_cls = uo_class(lvl);
        if (!uo_find_prop(lvl_cls, "InventoryCarrierPawn", &g_off.carrier))
            goto publish;
    }
    u32 carrier = rd32(g_mem, lvl + g_off.carrier.offset);
    if (!alive(carrier))
        goto publish;

    if (!g_off.inv.offset) {
        if (!uo_find_prop(uo_class(carrier), "Inventory", &g_off.inv))
            goto publish;
    }

    valid = 1;
    u32 inv = rd32(g_mem, carrier + g_off.inv.offset);
    for (int guard = 0; inv && guard < 128 && alive(inv); guard++) {
        if (!g_off.inv_ok) {
            u32 icls = uo_class(inv);
            uo_prop p_cls, p_num;
            if (uo_find_prop(icls, "PickupClass", &p_cls) && uo_find_prop(icls, "iNumItems", &p_num)) {
                g_off.pickup_cls = p_cls;
                g_off.num_items = p_num;
                g_off.inv_ok = 1;
            }
        }
        if (g_off.inv_ok) {
            u32 pcls = rd32(g_mem, inv + g_off.pickup_cls.offset);
            if (pcls) {
                int slot = -1;
                for (int s = 0; s < GAME_POTION_COUNT; s++) {
                    if (g_potion_cls[s] == pcls) {
                        slot = s;
                        break;
                    }
                }
                if (slot < 0 && alive(pcls)) {
                    slot = game_potion_slot_from_class(uo_name(pcls));
                    if (slot >= 0)
                        g_potion_cls[slot] = pcls;
                }
                if (slot >= 0) {
                    s32 cnt = (s32)rd32(g_mem, inv + g_off.num_items.offset);
                    if (cnt > 0)
                        counts[slot] = cnt;
                }
            }
        }
        u32 next = rd32(g_mem, inv + g_off.inv.offset);
        if (next == inv)
            break;
        inv = next;
    }

publish:
    // SNX_POTION_TEST=1: подставить тестовый набор из 5 зелий, если реальный инвентарь пуст (отладка UI)
    {
        static int test_env = -1;
        if (test_env < 0)
            test_env = getenv("SNX_POTION_TEST") != NULL;
        if (test_env) {
            int any = 0;
            for (int i = 0; i < GAME_POTION_COUNT; i++)
                any |= counts[i] > 0;
            if (!any) {
                counts[0] = 3;  // Strength (Drink)
                counts[1] = 2;  // Frog (Throw)
                counts[2] = 1;  // Invisibility (Drink)
                counts[3] = 4;  // Sleep (Throw)
                counts[7] = 2;  // Freeze (Throw)
                valid = 1;
            }
        }
    }
    int any_ready = 0;
    if (valid && !in_use) {
        for (int i = 0; i < GAME_POTION_COUNT; i++)
            if (counts[i] > 0) {
                any_ready = 1;
                break;
            }
    }
    atomic_store_explicit(&g_can_use, any_ready, memory_order_relaxed);
    pthread_mutex_lock(&g_lock);
    memcpy(g_counts, counts, sizeof counts);
    g_in_use = in_use;
    g_have_snapshot = valid;
    recompute_selection_locked();
    pthread_mutex_unlock(&g_lock);
}

void game_potion_frame(void)
{
    if (!atomic_load_explicit(&g_want_vis, memory_order_acquire)) {
        g_open_frames = 0;
        return;
    }
    if ((g_open_frames & 7u) == 0u)
        refresh_inventory();
    g_open_frames++;
}

// ---------------------------------------------------------------- сказочная отрисовка колеса поверх кадра (overlay.h)
static float p_clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static u32 p_alpha(u32 rgba, float k)
{
    u32 a = (u32)((float)((rgba >> 24) & 0xFFu) * p_clampf(k, 0.0f, 1.0f) + 0.5f);
    return (rgba & 0x00FFFFFFu) | (a << 24);
}

static u32 p_blend(u32 base, u32 tint, float t, u8 out_a)
{
    t = p_clampf(t, 0.0f, 1.0f);
    float r = (float)(base & 0xFFu) * (1.0f - t) + (float)(tint & 0xFFu) * t;
    float g = (float)((base >> 8) & 0xFFu) * (1.0f - t) + (float)((tint >> 8) & 0xFFu) * t;
    float b = (float)((base >> 16) & 0xFFu) * (1.0f - t) + (float)((tint >> 16) & 0xFFu) * t;
    return OV_RGBA((u32)(r + 0.5f), (u32)(g + 0.5f), (u32)(b + 0.5f), out_a);
}

static void draw_centered_storybook(float cx, float cy, float h, u32 rgba, float alpha, const char *s)
{
    ov_text_storybook_centered(cx, cy, h, rgba, alpha, s);
}

void game_potion_draw_overlay(int win_w, int win_h)
{
    int vis = atomic_load_explicit(&g_want_vis, memory_order_acquire);
    float slowmo = game_potion_slowmo_aura();
    if ((!vis && slowmo <= 0.01f) || win_w <= 0 || win_h <= 0)
        return;

    float base_sc = p_clampf((float)win_h / 720.0f, 0.65f, 1.55f);

    // Если колесо уже закрыто, но замедление времени ещё плавно затухает — дорисовываем только мягкую виньетку
    if (!vis) {
        ov_vignette(win_w, win_h, 118.0f * base_sc, OV_RGBA(16, 10, 4, 125), OV_RGBA(138, 198, 84, 78), slowmo);
        return;
    }

    // Плавное раскрытие колеса (~90 мс ease-out по масштабу и прозрачности)
    u64 now = rt_ticks_ns();
    u64 open_ns = atomic_load_explicit(&g_open_ns, memory_order_relaxed);
    float elapsed = (open_ns && now > open_ns) ? (float)(now - open_ns) * 1e-9f : 0.09f;
    float t_open = p_clampf(elapsed / 0.09f, 0.0f, 1.0f);
    float inv = 1.0f - t_open;
    float ease = 1.0f - inv * inv * inv;
    float alpha = ease;
    float anim_sc = 0.86f + 0.14f * ease;

    // Мягкая магическая виньетка и золотисто-изумрудная аура замедления времени по краям экрана
    float aura = slowmo > alpha * 0.62f ? slowmo : alpha * 0.62f;
    ov_vignette(win_w, win_h, 124.0f * base_sc, OV_RGBA(18, 10, 4, 150),
                OV_RGBA(148, 206, 86, slowmo > 0.05f ? 84 : 46), aura);

    int counts[GAME_POTION_COUNT];
    int in_use, sel_slot, have;
    pthread_mutex_lock(&g_lock);
    memcpy(counts, g_counts, sizeof counts);
    in_use = g_in_use;
    sel_slot = g_sel_slot;
    have = g_have_snapshot;
    pthread_mutex_unlock(&g_lock);

    int rus = game_menu_is_rus();
    int slots[GAME_POTION_COUNT];
    int n = have ? game_potion_build_sectors(counts, slots) : 0;

    float sc = base_sc * anim_sc;
    float cx = (float)win_w * 0.5f;
    float cy = (float)win_h * 0.5f;

    // Нет зелий — сказочная деревянная табличка с золотой рамкой, заклёпками и пустым силуэтом колбы
    if (n == 0) {
        const char *msg = rus ? "Нет зелий" : "No potions";
        float th = 22.0f * sc;
        float tw = ov_text_width(th, msg);
        float flask_s = 32.0f * sc;
        float bw = tw + flask_s + 58.0f * sc, bh = 58.0f * sc;
        float bx = cx - bw * 0.5f, by = cy - bh * 0.5f;
        ov_wood_panel(bx, by, bw, bh, 12.0f * sc, alpha, OV_RGBA(218, 174, 84, 240), 1);
        ov_potion_flask(bx + 26.0f * sc + flask_s * 0.5f, cy, flask_s, 1, OV_RGBA(92, 74, 52, 125), alpha * 0.72f, 0);
        ov_text_storybook(bx + 34.0f * sc + flask_s, ov_text_vcenter_y(cy, th), th, OV_RGBA(244, 232, 204, 255), alpha, msg);
        return;
    }

    float r_in = 80.0f * sc;
    float r_out = 186.0f * sc;
    float r_sel_out = 200.0f * sc;
    float step = POTION_TWO_PI / (float)n;
    float gap = n > 1 ? p_clampf(0.036f, 0.018f, step * 0.12f) : 0.0f;
    float dense = n >= 7 ? 0.85f : (n == 6 ? 0.93f : 1.0f);

    // 1. Тёплая падающая тень и деревянно-бронзовая основа медальона таверны
    ov_glow(cx, cy + 6.0f * sc, r_out * 1.28f, r_out * 1.28f, p_alpha(OV_RGBA(16, 8, 2, 170), alpha));
    ov_ring_sector(cx, cy, r_in - 3.0f * sc, r_out + 4.5f * sc, 0.0f, POTION_TWO_PI, 48,
                   p_alpha(OV_RGBA(26, 15, 7, 210), alpha));
    ov_ring_sector(cx, cy, r_out + 2.5f * sc, r_out + 5.0f * sc, 0.0f, POTION_TWO_PI, 48,
                   p_alpha(OV_RGBA(154, 114, 48, 195), alpha));

    // 2. Сектора зелий: тёмный дуб с латунной кромкой; выбранный раскрывается наружу с тёплой подсветкой
    for (int i = 0; i < n; i++) {
        int s = slots[i];
        int is_sel = (!in_use && s == sel_slot);
        float a_mid = -POTION_PI * 0.5f + step * (float)i;
        float a0 = n > 1 ? (a_mid - step * 0.5f + gap * 0.5f) : 0.0f;
        float a1 = n > 1 ? (a_mid + step * 0.5f - gap * 0.5f) : POTION_TWO_PI;
        float ro = is_sel ? r_sel_out : r_out;
        int segs = n == 1 ? 48 : 0;

        u32 pcol = g_desc[s].color;
        u32 bg;
        if (in_use)
            bg = p_alpha(OV_RGBA(44, 30, 18, 185), alpha);
        else if (is_sel)
            bg = p_alpha(p_blend(OV_RGBA(84, 52, 22, 255), pcol, 0.34f, 240), alpha);
        else
            bg = p_alpha(OV_RGBA(44, 27, 14, 226), alpha);

        // Основа сектора
        ov_ring_sector(cx, cy, r_in + 2.5f * sc, ro, a0, a1, segs, bg);
        // Внутренняя ореховая фаска сектора вдоль центрального кольца
        ov_ring_sector(cx, cy, r_in + 2.5f * sc, r_in + 7.0f * sc, a0, a1, segs,
                       p_alpha(is_sel ? OV_RGBA(228, 186, 94, 175) : OV_RGBA(94, 62, 32, 130), alpha));
        // Внешняя двойная кромка: латунь + акцент зелья (или сияющее золото при выборе)
        u32 inner_rim = in_use ? OV_RGBA(126, 96, 56, 150)
                               : (is_sel ? OV_RGBA(252, 226, 138, 255) : OV_RGBA(186, 142, 66, 210));
        u32 outer_rim = in_use ? OV_RGBA(110, 86, 54, 155) : (is_sel ? pcol : p_blend(pcol, OV_RGBA(226, 182, 86, 255), 0.30f, 245));
        ov_ring_sector(cx, cy, ro - (is_sel ? 8.0f : 5.5f) * sc, ro - (is_sel ? 4.2f : 2.8f) * sc, a0, a1, segs,
                       p_alpha(inner_rim, alpha));
        ov_ring_sector(cx, cy, ro - (is_sel ? 4.2f : 2.8f) * sc, ro, a0, a1, segs, p_alpha(outer_rim, alpha));

        // Координаты содержимого сектора
        float r_lbl = r_in + (ro - r_in) * (is_sel ? 0.50f : 0.49f);
        float sx = cx + r_lbl * cosf(a_mid);
        float sy = cy + r_lbl * sinf(a_mid);

        // Стеклянная колба зелья (круглая для Drink, гранёная для Throw)
        float flask_s = (is_sel ? 50.0f : 43.0f) * sc * dense;
        float flask_y = sy - 18.0f * sc * dense;
        u32 liq = in_use ? p_blend(pcol, OV_RGBA(112, 96, 78, 255), 0.65f, 215) : pcol;
        ov_potion_flask(sx, flask_y, flask_s, g_desc[s].is_drink, liq, alpha, is_sel);

        // Искорки вокруг выбранной колбы
        if (is_sel) {
            float tw = 0.65f + 0.35f * sinf(elapsed * 7.0f);
            ov_sparkle(sx - flask_s * 0.46f, flask_y - flask_s * 0.24f, 6.2f * sc * tw,
                       p_alpha(OV_RGBA(255, 244, 184, 245), alpha));
            ov_sparkle(sx + flask_s * 0.44f, flask_y + flask_s * 0.14f, 4.8f * sc * (1.25f - tw * 0.4f),
                       p_alpha(OV_RGBA(198, 242, 132, 230), alpha));
        }

        // Короткое имя сектора (подбираем читаемое имя, если помещается в хорду сектора, иначе 3-буквенный тег)
        float chord_w = n == 1 ? 120.0f * sc : 2.0f * r_lbl * sinf(step * 0.44f);
        float name_h = (is_sel ? 14.5f : 13.2f) * sc * dense;
        const char *lbl = g_desc[s].short_name[rus];
        float lw = ov_text_width(name_h, lbl);
        if (lw > chord_w) {
            lbl = g_desc[s].short_tag[rus];
            lw = ov_text_width(name_h, lbl);
            if (lw > chord_w && lw > 1.0f)
                name_h *= chord_w / lw;
        }
        u32 txt_col = in_use ? OV_RGBA(182, 166, 140, 215)
                             : (is_sel ? OV_RGBA(255, 248, 224, 255) : OV_RGBA(240, 226, 194, 245));
        draw_centered_storybook(sx, sy + 11.0f * sc * dense, name_h, txt_col, alpha, lbl);

        // Золотой шильдик количества «×N»
        char cnt_buf[16];
        snprintf(cnt_buf, sizeof cnt_buf, "\xC3\x97%d", counts[s]);
        float cnt_h = (is_sel ? 13.8f : 12.5f) * sc * dense;
        float cw = ov_text_width(cnt_h, cnt_buf) + 13.0f * sc * dense;
        float ch = cnt_h + 6.0f * sc * dense;
        float cy_b = sy + 29.5f * sc * dense;
        u32 badge_bg = is_sel ? OV_RGBA(120, 80, 24, 230) : OV_RGBA(30, 18, 9, 210);
        u32 badge_rim = is_sel ? OV_RGBA(248, 214, 118, 250) : OV_RGBA(168, 128, 58, 190);
        ov_pill_badge(sx - cw * 0.5f, cy_b - ch * 0.5f, cw, ch, badge_bg, badge_rim, alpha);
        draw_centered_storybook(sx, cy_b, cnt_h,
                                is_sel ? OV_RGBA(255, 244, 186, 255) : OV_RGBA(232, 206, 142, 245), alpha, cnt_buf);
    }

    // 3. Центральный пергаментно-деревянный гербовый медальон
    ov_disc(cx, cy, r_in + 1.0f * sc, p_alpha(OV_RGBA(28, 17, 9, 246), alpha));
    ov_disc(cx, cy, r_in - 4.0f * sc, p_alpha(OV_RGBA(48, 30, 16, 242), alpha));
    ov_ring_sector(cx, cy, r_in - 5.5f * sc, r_in - 1.0f * sc, 0.0f, POTION_TWO_PI, 44,
                   p_alpha(OV_RGBA(222, 178, 86, 248), alpha));
    ov_ring_sector(cx, cy, r_in - 9.0f * sc, r_in - 7.0f * sc, 0.0f, POTION_TWO_PI, 44,
                   p_alpha(OV_RGBA(136, 98, 44, 185), alpha));
    // 4 миниатюрные латунные заклёпки по сторонам света медальона
    for (int k = 0; k < 4; k++) {
        float a = (float)k * (POTION_PI * 0.5f);
        float rx = cx + cosf(a) * (r_in - 3.2f * sc);
        float ry = cy + sinf(a) * (r_in - 3.2f * sc);
        ov_diamond(rx, ry, 4.2f * sc, p_alpha(OV_RGBA(82, 52, 18, 240), alpha));
        ov_diamond(rx, ry, 2.5f * sc, p_alpha(OV_RGBA(252, 224, 140, 255), alpha));
    }

    if (in_use) {
        ov_glow(cx, cy, r_in * 0.72f, r_in * 0.72f, p_alpha(OV_RGBA(224, 170, 62, 64), alpha));
        const char *act = rus ? "Зелье активно" : "Potion active";
        float th = 16.5f * sc;
        float max_w = r_in * 1.62f;
        float tw = ov_text_width(th, act);
        if (tw > max_w && tw > 1.0f)
            th *= max_w / tw;
        draw_centered_storybook(cx, cy, th, OV_RGBA(248, 214, 120, 255), alpha, act);
    } else if (sel_slot >= 0 && sel_slot < GAME_POTION_COUNT) {
        const potion_desc *d = &g_desc[sel_slot];
        // Тёплая подсветка герба в цвет выбранного зелья
        ov_glow(cx, cy, r_in * 0.78f, r_in * 0.78f, p_alpha((d->color & 0x00FFFFFFu) | (58u << 24), alpha));

        float th = 19.0f * sc;
        float max_w = r_in * 1.66f;
        float tw = ov_text_width(th, d->name[rus]);
        if (tw > max_w && tw > 1.0f)
            th *= max_w / tw;
        draw_centered_storybook(cx, cy - 23.0f * sc, th, OV_RGBA(252, 242, 216, 255), alpha, d->name[rus]);

        // Ленточка действия «Выпить» / «Бросить»
        const char *kind = d->is_drink ? (rus ? "Выпить" : "Drink") : (rus ? "Бросить" : "Throw");
        float kh = 13.5f * sc;
        float kw = ov_text_width(kh, kind) + 22.0f * sc;
        float kbh = kh + 7.0f * sc;
        u32 kfill = d->is_drink ? OV_RGBA(66, 118, 42, 224) : OV_RGBA(146, 60, 28, 224);
        u32 krim = d->is_drink ? OV_RGBA(172, 224, 102, 240) : OV_RGBA(242, 176, 86, 240);
        ov_pill_badge(cx - kw * 0.5f, cy + 3.0f * sc - kbh * 0.5f, kw, kbh, kfill, krim, alpha);
        draw_centered_storybook(cx, cy + 3.0f * sc, kh, OV_RGBA(252, 244, 222, 255), alpha, kind);

        // Количество «×N»
        char cbuf[16];
        snprintf(cbuf, sizeof cbuf, "\xC3\x97%d", counts[sel_slot]);
        draw_centered_storybook(cx, cy + 28.0f * sc, 18.0f * sc, OV_RGBA(248, 216, 122, 255), alpha, cbuf);
    } else {
        ov_diamond(cx, cy - 30.0f * sc, 4.5f * sc, p_alpha(OV_RGBA(224, 180, 88, 225), alpha));
        draw_centered_storybook(cx, cy - 8.0f * sc, 19.0f * sc, OV_RGBA(248, 220, 138, 255), alpha,
                                rus ? "Зелья" : "Potions");
        float sh = 13.0f * sc;
        const char *sub = rus ? "Правый стик" : "Right Stick";
        float sw = ov_text_width(sh, sub);
        if (sw > r_in * 1.62f && sw > 1.0f)
            sh *= (r_in * 1.62f) / sw;
        draw_centered_storybook(cx, cy + 16.0f * sc, sh, OV_RGBA(218, 200, 168, 235), alpha, sub);
        ov_diamond(cx, cy + 35.0f * sc, 3.8f * sc, p_alpha(OV_RGBA(186, 144, 68, 200), alpha));
    }

    // 4. Тавернная плашка-подсказка под колесом (тёплые пергаментные иконки + книжная тень)
    float hy = cy + r_sel_out + 28.0f * sc;
    float ih = 19.0f * sc, hth = 15.0f * sc, hgap = 7.0f * sc, hitem = 20.0f * sc;
    const char *lbl_use = rus ? "Отпустить — Применить" : "Release — Use";
    const char *lbl_can = rus ? "Отмена" : "Cancel";
    float hw = ov_icon_width(ih, OV_ZL) + hgap + ov_text_width(hth, lbl_use) + hitem + ov_icon_width(ih, OV_B) + hgap +
               ov_text_width(hth, lbl_can);
    float bar_pad_x = 18.0f * sc, bar_h = ih + 12.0f * sc;
    ov_pill_badge(cx - hw * 0.5f - bar_pad_x, hy - bar_h * 0.5f, hw + 2.0f * bar_pad_x, bar_h,
                  OV_RGBA(38, 23, 12, 225), OV_RGBA(202, 158, 74, 220), alpha);

    float hx = cx - hw * 0.5f;
    float hty = ov_text_vcenter_y(hy, hth);
    hx += ov_icon_alpha(hx, hy - ih * 0.5f, ih, OV_ZL, alpha) + hgap;
    hx += ov_text_storybook(hx, hty, hth, OV_RGBA(250, 240, 214, 255), alpha, lbl_use) + hitem;
    hx += ov_icon_alpha(hx, hy - ih * 0.5f, ih, OV_B, alpha) + hgap;
    ov_text_storybook(hx, hty, hth, OV_RGBA(250, 240, 214, 255), alpha, lbl_can);
}
