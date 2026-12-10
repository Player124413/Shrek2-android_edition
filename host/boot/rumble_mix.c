// Реализация 6-слотового микшера HD Rumble 2.0 (см. rumble_mix.h).
#include "host/boot/rumble_mix.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

#define AMP_EPS 0.02f
#define FREQ_EPS 10.0f
#define SDL_EPS 1024
#define SDL_KEEPALIVE_NS 60000000ull  // продлеваем 80 мс таймаут SDL при ровном плато

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// ---------------------------------------------------------------- чистые функции

int rumble_mix_priority(u8 kind)
{
    switch (kind) {
    case SNX_RMB_DEATH:      return 100;
    case SNX_RMB_DAMAGE:     return 90;
    case SNX_RMB_SLAM:       return 75;
    case SNX_RMB_HIT_ENEMY:  return 65;
    case SNX_RMB_LAND:       return 50;
    case SNX_RMB_HIT_PROP:   return 40;
    case SNX_RMB_JUMP:       return 30;
    case SNX_RMB_PICKUP:     return 20;
    case SNX_RMB_UI:         return 15;
    case SNX_RMB_CONT_SHAKE: return 60;
    case SNX_RMB_CONT_SLIDE: return 10;
    default:                 return 0;
    }
}

float rumble_mix_envelope(u64 elapsed_ms, u16 attack_ms, u16 hold_ms, u16 decay_ms)
{
    u64 att = attack_ms, hold = hold_ms, dec = decay_ms;
    if (att > 0 && elapsed_ms < att)
        return (float)elapsed_ms / (float)att;
    if (elapsed_ms < att + hold)
        return 1.0f;
    u64 dec_el = elapsed_ms - (att + hold);
    if (dec == 0 || dec_el >= dec)
        return 0.0f;
    float u = (float)dec_el / (float)dec;
    float rem = 1.0f - u;
    return rem * rem;  // гладкий квадратичный спад
}

void rumble_mix_collapse_mono(const rumble_mix_out *stereo, rumble_motor_out *mono)
{
    float al = stereo->left.amp_low > stereo->right.amp_low ? stereo->left.amp_low : stereo->right.amp_low;
    float ah = stereo->left.amp_high > stereo->right.amp_high ? stereo->left.amp_high : stereo->right.amp_high;
    mono->amp_low = al;
    mono->amp_high = ah;
    mono->freq_low = (stereo->left.amp_low >= stereo->right.amp_low) ? stereo->left.freq_low : stereo->right.freq_low;
    mono->freq_high =
        (stereo->left.amp_high >= stereo->right.amp_high) ? stereo->left.freq_high : stereo->right.freq_high;
}

void rumble_mix_to_sdl(const rumble_mix_out *stereo, u16 *low_out, u16 *high_out)
{
    // На ПК (SDL2) low_freq = левый тяжёлый мотор, high_freq = правый лёгкий: мягко учитываем стерео (до ±20%)
    float lo = 0.60f * stereo->left.amp_low + 0.40f * stereo->right.amp_low;
    float hi = 0.40f * stereo->left.amp_high + 0.60f * stereo->right.amp_high;
    *low_out = (u16)lroundf(clampf(lo, 0.0f, 1.0f) * 65535.0f);
    *high_out = (u16)lroundf(clampf(hi, 0.0f, 1.0f) * 65535.0f);
}

// ---------------------------------------------------------------- состояние микшера

typedef struct {
    int active;
    u64 start_ns;  // 0 — зафиксировать на ближайшем rumble_mix_tick(now_ns)
    snx_rumble_ev ev;
} mix_slot;

static pthread_mutex_t g_mix_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_active_hint;        // 0 — полный покой (fast-path без мьютекса и IPC)
static _Atomic int g_emergency_stopped;  // 1 — аварийная остановка в on_trap
static mix_slot g_slots[RUMBLE_MIX_SLOTS];
static int g_strength = 100;             // 0..150%
static int g_last_nonzero_strength = 100;
static int g_urgent;                     // новый импульс с attack_ms == 0: отправить немедленно

// Последнее отправленное состояние (для анти-IPC-спама)
static int g_lra_on;
static u64 g_lra_last_ns;
static rumble_mix_out g_lra_last;

static int g_sdl_on;
static u64 g_sdl_last_ns;
static u16 g_sdl_last_lo, g_sdl_last_hi;

static rumble_mix_sdl_fn g_sdl_sink;
static void *g_sdl_ctx;
static rumble_mix_lra_fn g_lra_sink;
static void *g_lra_ctx;

#ifdef __SWITCH__
// Прямой вывод вибрации через libnx hid (защищён g_mix_lock; Поправка #4).
// NpadHandheld и NpadJoyDual имеют 2 мотора: h[0] левый Joy-Con, h[1] правый.
// NpadFullKey (Pro Controller) и одиночный Joy-Con — 1 дескриптор (схлопываем стерео в моно).
typedef struct {
    u32 style;
    int n;
    HidVibrationDeviceHandle h[2];
} nx_vib;
static nx_vib g_vib[2];  // [0] портатив, [1] игрок 1

static int nx_vib_prepare(nx_vib *v, HidNpadIdType id)
{
    u32 st = hidGetNpadStyleSet(id);
    if (st == v->style)
        return v->n;
    v->style = st;
    v->n = 0;
    HidNpadStyleTag tag;
    int n;
    if (st & HidNpadStyleTag_NpadHandheld)
        tag = HidNpadStyleTag_NpadHandheld, n = 2;
    else if (st & HidNpadStyleTag_NpadFullKey)
        tag = HidNpadStyleTag_NpadFullKey, n = 1;
    else if (st & HidNpadStyleTag_NpadJoyDual)
        tag = HidNpadStyleTag_NpadJoyDual, n = 2;
    else if (st & HidNpadStyleTag_NpadJoyLeft)
        tag = HidNpadStyleTag_NpadJoyLeft, n = 1;
    else if (st & HidNpadStyleTag_NpadJoyRight)
        tag = HidNpadStyleTag_NpadJoyRight, n = 1;
    else
        return 0;
    if (R_SUCCEEDED(hidInitializeVibrationDevices(v->h, n, id, tag)))
        v->n = n;
    return v->n;
}

static HidVibrationValue make_nx_val(const rumble_motor_out *m)
{
    float fl = clampf(m->freq_low > 0.0f ? m->freq_low : 160.0f, 41.0f, 320.0f);
    float fh = clampf(m->freq_high > 0.0f ? m->freq_high : 320.0f, 82.0f, 640.0f);
    return (HidVibrationValue){
        .amp_low = clampf(m->amp_low, 0.0f, 1.0f),
        .freq_low = fl,
        .amp_high = clampf(m->amp_high, 0.0f, 1.0f),
        .freq_high = fh,
    };
}

// Вызывается строго под g_mix_lock
static int nx_vib_send_locked(const rumble_mix_out *out)
{
    static const HidNpadIdType ids[2] = {HidNpadIdType_Handheld, HidNpadIdType_No1};
    HidVibrationValue stereo[2] = {make_nx_val(&out->left), make_nx_val(&out->right)};
    rumble_motor_out mono_m;
    rumble_mix_collapse_mono(out, &mono_m);
    HidVibrationValue mono[1] = {make_nx_val(&mono_m)};
    int sent = 0;
    for (int i = 0; i < 2; i++) {
        int n = nx_vib_prepare(&g_vib[i], ids[i]);
        if (!n)
            continue;
        const HidVibrationValue *vals = (n >= 2) ? stereo : mono;
        if (R_SUCCEEDED(hidSendVibrationValues(g_vib[i].h, vals, n)))
            sent += n;
    }
    return sent;
}

// Безопасная отправка 0 только в уже открытые дескрипторы (без hidGetNpadStyleSet/hidInitializeVibrationDevices)
static void nx_vib_zero_existing_locked(void)
{
    HidVibrationValue z = {.amp_low = 0.0f, .freq_low = 160.0f, .amp_high = 0.0f, .freq_high = 320.0f};
    HidVibrationValue vals[2] = {z, z};
    for (int i = 0; i < 2; i++) {
        if (g_vib[i].n > 0)
            (void)hidSendVibrationValues(g_vib[i].h, vals, g_vib[i].n);
    }
}
#endif

static int any_slot_active_locked(void)
{
    for (int i = 0; i < RUMBLE_MIX_SLOTS; i++)
        if (g_slots[i].active)
            return 1;
    return 0;
}

static void refresh_hint_locked(void)
{
    int busy = any_slot_active_locked() || g_lra_on || g_sdl_on || g_urgent;
    atomic_store_explicit(&g_active_hint, busy, memory_order_release);
}

void rumble_mix_reset(void)
{
    pthread_mutex_lock(&g_mix_lock);
    memset(g_slots, 0, sizeof g_slots);
    g_strength = 100;
    g_last_nonzero_strength = 100;
    g_urgent = 0;
    g_lra_on = 0;
    g_lra_last_ns = 0;
    memset(&g_lra_last, 0, sizeof g_lra_last);
    g_sdl_on = 0;
    g_sdl_last_ns = 0;
    g_sdl_last_lo = g_sdl_last_hi = 0;
    g_sdl_sink = NULL;
    g_sdl_ctx = NULL;
    g_lra_sink = NULL;
    g_lra_ctx = NULL;
    atomic_store_explicit(&g_emergency_stopped, 0, memory_order_relaxed);
    atomic_store_explicit(&g_active_hint, 0, memory_order_release);
    pthread_mutex_unlock(&g_mix_lock);
}

void rumble_mix_set_sdl_sink(rumble_mix_sdl_fn fn, void *ctx)
{
    pthread_mutex_lock(&g_mix_lock);
    g_sdl_sink = fn;
    g_sdl_ctx = ctx;
    pthread_mutex_unlock(&g_mix_lock);
}

void rumble_mix_set_lra_sink(rumble_mix_lra_fn fn, void *ctx)
{
    pthread_mutex_lock(&g_mix_lock);
    g_lra_sink = fn;
    g_lra_ctx = ctx;
    pthread_mutex_unlock(&g_mix_lock);
}

void rumble_mix_set_strength(int percent)
{
    if (percent < 0)
        percent = 0;
    if (percent > 150)
        percent = 150;
    int need_stop = 0;
    pthread_mutex_lock(&g_mix_lock);
    g_strength = percent;
    if (percent > 0)
        g_last_nonzero_strength = percent;
    else
        need_stop = 1;
    pthread_mutex_unlock(&g_mix_lock);
    if (need_stop)
        rumble_mix_stop_all(0);
}

int rumble_mix_strength(void)
{
    pthread_mutex_lock(&g_mix_lock);
    int s = g_strength;
    pthread_mutex_unlock(&g_mix_lock);
    return s;
}

void rumble_mix_set_enabled(int on)
{
    pthread_mutex_lock(&g_mix_lock);
    int pct = on ? (g_last_nonzero_strength > 0 ? g_last_nonzero_strength : 100) : 0;
    pthread_mutex_unlock(&g_mix_lock);
    rumble_mix_set_strength(pct);
}

int rumble_mix_enabled(void) { return rumble_mix_strength() > 0; }

void rumble_mix_push(const snx_rumble_ev *ev)
{
    if (!ev || atomic_load_explicit(&g_emergency_stopped, memory_order_relaxed))
        return;
    if (ev->flags & SNX_RMB_FLAG_STOP) {
        rumble_mix_stop_all(1);  // игровые слоты гасим, UI-тики Quick Menu оставляем
        return;
    }
    snx_rumble_ev e = *ev;
    if (e.freq_low <= 0.0f)
        e.freq_low = 160.0f;
    if (e.freq_high <= 0.0f)
        e.freq_high = 320.0f;
    e.amp_low = clampf(isfinite(e.amp_low) ? e.amp_low : 0.0f, 0.0f, 1.0f);
    e.amp_high = clampf(isfinite(e.amp_high) ? e.amp_high : 0.0f, 0.0f, 1.0f);
    if (e.amp_low <= 0.0f && e.amp_high <= 0.0f)
        return;
    if ((u32)e.attack_ms + (u32)e.hold_ms + (u32)e.decay_ms == 0)
        return;

    pthread_mutex_lock(&g_mix_lock);
    if (g_strength <= 0) {
        pthread_mutex_unlock(&g_mix_lock);
        return;
    }

    if ((e.flags & SNX_RMB_FLAG_CONT) || e.kind == SNX_RMB_CONT_SHAKE || e.kind == SNX_RMB_CONT_SLIDE) {
        int idx = (e.kind == SNX_RMB_CONT_SLIDE) ? (RUMBLE_MIX_ONESHOT + 1) : RUMBLE_MIX_ONESHOT;
        int was_active = g_slots[idx].active;
        g_slots[idx].active = 1;
        g_slots[idx].start_ns = 0;  // обновить TTL на ближайшем тике без перезапуска атаки
        g_slots[idx].ev = e;
        if (g_slots[idx].ev.hold_ms == 0)
            g_slots[idx].ev.hold_ms = RUMBLE_MIX_CONT_TTL_MS;
        if (!was_active && e.attack_ms == 0)
            g_urgent = 1;
        refresh_hint_locked();
        pthread_mutex_unlock(&g_mix_lock);
        return;
    }

    // Одноразовые слоты [0..RUMBLE_MIX_ONESHOT-1]: ищем свободный или слот того же типа, либо вытесняем
    // слот с наименьшим приоритетом (только если наш приоритет >= приоритета жертвы).
    int dst = -1;
    for (int i = 0; i < RUMBLE_MIX_ONESHOT; i++) {
        if (!g_slots[i].active) {
            dst = i;
            break;
        }
    }
    if (dst < 0) {
        // Если уже есть слот того же kind (например, частые монеты) — обновляем его
        for (int i = 0; i < RUMBLE_MIX_ONESHOT; i++) {
            if (g_slots[i].ev.kind == e.kind) {
                dst = i;
                break;
            }
        }
    }
    if (dst < 0) {
        int my_prio = rumble_mix_priority(e.kind);
        int low_prio = my_prio + 1;
        for (int i = 0; i < RUMBLE_MIX_ONESHOT; i++) {
            int p = rumble_mix_priority(g_slots[i].ev.kind);
            if (p < low_prio) {
                low_prio = p;
                dst = i;
            }
        }
        if (low_prio > my_prio)
            dst = -1;  // все слоты заняты более приоритетными событиями (урон/гибель не вытесняются!)
    }
    if (dst >= 0) {
        g_slots[dst].active = 1;
        g_slots[dst].start_ns = 0;
        g_slots[dst].ev = e;
        if (e.attack_ms == 0)
            g_urgent = 1;
        refresh_hint_locked();
    }
    pthread_mutex_unlock(&g_mix_lock);
}

void rumble_mix_push_legacy(u16 low, u16 high, u32 ms)
{
    if (!low && !high) {
        rumble_mix_stop_all(0);
        return;
    }
    if (!ms)
        return;
    u16 hold = (u16)(ms > 800u ? 400u : ms / 2u);
    u16 dec = (u16)(ms > 800u ? 400u : ms - hold);
    snx_rumble_ev ev = {
        .kind = ms >= 450u ? SNX_RMB_DEATH : (ms >= 130u ? SNX_RMB_DAMAGE : SNX_RMB_HIT_ENEMY),
        .amp_low = (float)low / 65535.0f,
        .amp_high = (float)high / 65535.0f,
        .freq_low = 160.0f,
        .freq_high = 320.0f,
        .attack_ms = 0,
        .hold_ms = hold,
        .decay_ms = dec,
    };
    rumble_mix_push(&ev);
}

void rumble_mix_ui_tick(int strong)
{
    snx_rumble_ev ev = {
        .kind = SNX_RMB_UI,
        .amp_low = strong ? 0.10f : 0.05f,
        .amp_high = strong ? 0.24f : 0.16f,
        .freq_low = 200.0f,
        .freq_high = 400.0f,
        .attack_ms = 0,
        .hold_ms = strong ? 15u : 12u,
        .decay_ms = strong ? 20u : 15u,
    };
    rumble_mix_push(&ev);
}

static int lra_changed(const rumble_mix_out *a, const rumble_mix_out *b)
{
    if (fabsf(a->left.amp_low - b->left.amp_low) >= AMP_EPS ||
        fabsf(a->left.amp_high - b->left.amp_high) >= AMP_EPS ||
        fabsf(a->right.amp_low - b->right.amp_low) >= AMP_EPS ||
        fabsf(a->right.amp_high - b->right.amp_high) >= AMP_EPS)
        return 1;
    if ((a->left.amp_low > 0.0f && fabsf(a->left.freq_low - b->left.freq_low) >= FREQ_EPS) ||
        (a->left.amp_high > 0.0f && fabsf(a->left.freq_high - b->left.freq_high) >= FREQ_EPS) ||
        (a->right.amp_low > 0.0f && fabsf(a->right.freq_low - b->right.freq_low) >= FREQ_EPS) ||
        (a->right.amp_high > 0.0f && fabsf(a->right.freq_high - b->right.freq_high) >= FREQ_EPS))
        return 1;
    return 0;
}

void rumble_mix_tick(u64 now_ns)
{
    if (!atomic_load_explicit(&g_active_hint, memory_order_acquire))
        return;  // полный покой: 0 мьютексов, 0 IPC

    rumble_mix_out out;
    memset(&out, 0, sizeof out);
    out.left.freq_low = out.right.freq_low = 160.0f;
    out.left.freq_high = out.right.freq_high = 320.0f;

    int send_lra = 0, send_sdl = 0;
    rumble_mix_lra_fn lra_fn = NULL;
    void *lra_ctx = NULL;
    rumble_mix_sdl_fn sdl_fn = NULL;
    void *sdl_ctx = NULL;
    u16 sdl_lo = 0, sdl_hi = 0;
    u32 sdl_ms = 0;

    pthread_mutex_lock(&g_mix_lock);
    if (atomic_load_explicit(&g_emergency_stopped, memory_order_relaxed)) {
        pthread_mutex_unlock(&g_mix_lock);
        return;
    }

    float scale = (float)g_strength / 100.0f;
    // Мягкое сложение 1 - prod(1 - a) отдельно по L/R и НЧ/ВЧ; частоты — от энергетически доминирующего слота
    float prod_ll = 1.0f, prod_lh = 1.0f, prod_rl = 1.0f, prod_rh = 1.0f;
    float dom_ll = 0.0f, dom_lh = 0.0f, dom_rl = 0.0f, dom_rh = 0.0f;

    for (int i = 0; i < RUMBLE_MIX_SLOTS; i++) {
        mix_slot *s = &g_slots[i];
        if (!s->active)
            continue;
        if (s->start_ns == 0)
            s->start_ns = now_ns;
        u64 elapsed_ms = (now_ns >= s->start_ns) ? (now_ns - s->start_ns) / 1000000ull : 0;
        u16 att = (i >= RUMBLE_MIX_ONESHOT) ? 0u : s->ev.attack_ms;
        float env = rumble_mix_envelope(elapsed_ms, att, s->ev.hold_ms, s->ev.decay_ms);
        if (env <= 0.0f) {
            s->active = 0;
            continue;
        }
        float pan = clampf((float)s->ev.pan / 100.0f, -1.0f, 1.0f);
        float gl = pan > 0.0f ? (1.0f - 0.55f * pan) : 1.0f;
        float gr = pan < 0.0f ? (1.0f + 0.55f * pan) : 1.0f;
        float al_l = clampf(s->ev.amp_low * env * gl * scale, 0.0f, 1.0f);
        float ah_l = clampf(s->ev.amp_high * env * gl * scale, 0.0f, 1.0f);
        float al_r = clampf(s->ev.amp_low * env * gr * scale, 0.0f, 1.0f);
        float ah_r = clampf(s->ev.amp_high * env * gr * scale, 0.0f, 1.0f);

        prod_ll *= (1.0f - al_l);
        prod_lh *= (1.0f - ah_l);
        prod_rl *= (1.0f - al_r);
        prod_rh *= (1.0f - ah_r);

        if (al_l > dom_ll) { dom_ll = al_l; out.left.freq_low = s->ev.freq_low; }
        if (ah_l > dom_lh) { dom_lh = ah_l; out.left.freq_high = s->ev.freq_high; }
        if (al_r > dom_rl) { dom_rl = al_r; out.right.freq_low = s->ev.freq_low; }
        if (ah_r > dom_rh) { dom_rh = ah_r; out.right.freq_high = s->ev.freq_high; }
    }

    out.left.amp_low = clampf(1.0f - prod_ll, 0.0f, 1.0f);
    out.left.amp_high = clampf(1.0f - prod_lh, 0.0f, 1.0f);
    out.right.amp_low = clampf(1.0f - prod_rl, 0.0f, 1.0f);
    out.right.amp_high = clampf(1.0f - prod_rh, 0.0f, 1.0f);
    out.active = (out.left.amp_low > 0.005f || out.left.amp_high > 0.005f ||
                  out.right.amp_low > 0.005f || out.right.amp_high > 0.005f);
    if (!out.active) {
        out.left.amp_low = out.left.amp_high = 0.0f;
        out.right.amp_low = out.right.amp_high = 0.0f;
    }

    int urgent = g_urgent;
    g_urgent = 0;

    // --- LRA (Switch libnx hid и/или тестовый lra_sink): 0 вызовов в покое, <= 60 Гц при изменении ---
    int lra_stop = g_lra_on && !out.active;
    int lra_due = !g_lra_on || now_ns < g_lra_last_ns || (now_ns - g_lra_last_ns) >= RUMBLE_MIX_NX_INTERVAL_NS;
    int lra_want = lra_stop || (out.active && ((urgent && lra_changed(&out, &g_lra_last)) ||
                                               (urgent && !g_lra_on) ||
                                               (lra_due && lra_changed(&out, &g_lra_last))));
    if (lra_want) {
#ifdef __SWITCH__
        static int logged;
        int ok = nx_vib_send_locked(&out);
        if (out.active && logged < 3) {
            logged++;
            fprintf(stderr, "[pad] hd rumble L=%.2f@%.0f/%.2f@%.0f R=%.2f@%.0f/%.2f@%.0f: %d motors (hid)\n",
                    out.left.amp_low, out.left.freq_low, out.left.amp_high, out.left.freq_high,
                    out.right.amp_low, out.right.freq_low, out.right.amp_high, out.right.freq_high, ok);
        }
#endif
        if (g_lra_sink) {
            send_lra = 1;
            lra_fn = g_lra_sink;
            lra_ctx = g_lra_ctx;
        }
        g_lra_on = out.active;
        g_lra_last = out;
        g_lra_last_ns = now_ns;
    }

    // --- SDL (ПК): <= 45 Гц при изменении >= SDL_EPS или keep-alive 60 мс ---
    if (g_sdl_sink) {
        rumble_mix_to_sdl(&out, &sdl_lo, &sdl_hi);
        int sdl_active = (sdl_lo || sdl_hi);
        int sdl_stop = g_sdl_on && !sdl_active;
        int sdl_due = !g_sdl_on || now_ns < g_sdl_last_ns || (now_ns - g_sdl_last_ns) >= RUMBLE_MIX_SDL_INTERVAL_NS;
        int sdl_keep = g_sdl_on && sdl_active && now_ns >= g_sdl_last_ns && (now_ns - g_sdl_last_ns) >= SDL_KEEPALIVE_NS;
        int dlo = (int)sdl_lo - (int)g_sdl_last_lo;
        int dhi = (int)sdl_hi - (int)g_sdl_last_hi;
        if (dlo < 0) dlo = -dlo;
        if (dhi < 0) dhi = -dhi;
        int sdl_diff = (dlo >= SDL_EPS || dhi >= SDL_EPS || !g_sdl_on);
        if (sdl_stop || (sdl_active && (urgent || sdl_keep || (sdl_due && sdl_diff)))) {
            send_sdl = 1;
            sdl_fn = g_sdl_sink;
            sdl_ctx = g_sdl_ctx;
            sdl_ms = sdl_active ? RUMBLE_MIX_SDL_HOLD_MS : 0u;
            g_sdl_on = sdl_active;
            g_sdl_last_lo = sdl_lo;
            g_sdl_last_hi = sdl_hi;
            g_sdl_last_ns = now_ns;
        }
    }

    refresh_hint_locked();
    pthread_mutex_unlock(&g_mix_lock);

    // Колбэки хоста (SDL / тесты) зовутся строго вне g_mix_lock — исключаем инверсию блокировок
    if (send_lra && lra_fn)
        (void)lra_fn(&out, lra_ctx);
    if (send_sdl && sdl_fn)
        (void)sdl_fn(sdl_lo, sdl_hi, sdl_ms, sdl_ctx);
}

void rumble_mix_stop_all(int keep_ui)
{
    int send_lra = 0, send_sdl = 0;
    rumble_mix_lra_fn lra_fn = NULL;
    void *lra_ctx = NULL;
    rumble_mix_sdl_fn sdl_fn = NULL;
    void *sdl_ctx = NULL;
    rumble_mix_out zero;
    memset(&zero, 0, sizeof zero);
    zero.left.freq_low = zero.right.freq_low = 160.0f;
    zero.left.freq_high = zero.right.freq_high = 320.0f;

    pthread_mutex_lock(&g_mix_lock);
    for (int i = 0; i < RUMBLE_MIX_SLOTS; i++) {
        if (!keep_ui || g_slots[i].ev.kind != SNX_RMB_UI)
            g_slots[i].active = 0;
    }
    g_urgent = 0;
    int remain = any_slot_active_locked();
    if (!remain) {
        if (g_lra_on) {
#ifdef __SWITCH__
            (void)nx_vib_send_locked(&zero);
#endif
            if (g_lra_sink) {
                send_lra = 1;
                lra_fn = g_lra_sink;
                lra_ctx = g_lra_ctx;
            }
            g_lra_on = 0;
            g_lra_last = zero;
        }
        if (g_sdl_on && g_sdl_sink) {
            send_sdl = 1;
            sdl_fn = g_sdl_sink;
            sdl_ctx = g_sdl_ctx;
            g_sdl_on = 0;
            g_sdl_last_lo = g_sdl_last_hi = 0;
        }
    }
    refresh_hint_locked();
    pthread_mutex_unlock(&g_mix_lock);

    if (send_lra && lra_fn)
        (void)lra_fn(&zero, lra_ctx);
    if (send_sdl && sdl_fn)
        (void)sdl_fn(0, 0, 0, sdl_ctx);
}

// Безопасный путь для on_trap / __libnx_exception_handler (Поправка #4): никогда не ждёт мьютекс
void rumble_mix_emergency_stop(void)
{
    atomic_store_explicit(&g_emergency_stopped, 1, memory_order_release);
    if (pthread_mutex_trylock(&g_mix_lock) != 0)
        return;  // мьютекс занят другим потоком — не рискуем дедлоком
    for (int i = 0; i < RUMBLE_MIX_SLOTS; i++)
        g_slots[i].active = 0;
    g_urgent = 0;
#ifdef __SWITCH__
    if (g_lra_on)
        nx_vib_zero_existing_locked();
#endif
    g_lra_on = 0;
    g_sdl_on = 0;
    atomic_store_explicit(&g_active_hint, 0, memory_order_release);
    pthread_mutex_unlock(&g_mix_lock);
}
