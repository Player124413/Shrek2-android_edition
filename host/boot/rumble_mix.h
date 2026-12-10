// Многоканальный микшер вибрации HD Rumble 2.0 (Switch libnx hid + SDL на ПК):
// 6 слотов (4 одноразовых с приоритетом вытеснения + 2 непрерывных с TTL 80 мс), ADSR-огибающая,
// мягкое сложение 1 - prod(1 - a) отдельно по L/R, стерео-панорама, выбор частот LRA по доминирующему слоту,
// жёсткий анти-IPC-спам (0 вызовов в покое, <= 60 Гц на Switch / <= 45 Гц на SDL) и безопасное гашение.
#pragma once
#include "runtime/abi.h"
#include "runtime/game/rumble.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RUMBLE_MIX_ONESHOT 4
#define RUMBLE_MIX_CONT 2
#define RUMBLE_MIX_SLOTS (RUMBLE_MIX_ONESHOT + RUMBLE_MIX_CONT)

#define RUMBLE_MIX_CONT_TTL_MS 80u
#define RUMBLE_MIX_NX_INTERVAL_NS 16000000ull   // не чаще 60 Гц на Switch
#define RUMBLE_MIX_SDL_INTERVAL_NS 22000000ull  // не чаще ~45 Гц на ПК (SDL)
#define RUMBLE_MIX_SDL_HOLD_MS 80u              // таймаут SDL_GameControllerRumble

typedef struct {
    float amp_low, freq_low;
    float amp_high, freq_high;
} rumble_motor_out;

typedef struct {
    rumble_motor_out left;
    rumble_motor_out right;
    int active;  // 1 — хотя бы один мотор ненулевой
} rumble_mix_out;

// Колбэк отправки в SDL_GameControllerRumble (вызывается вне внутреннего мьютекса микшера)
typedef int (*rumble_mix_sdl_fn)(u16 low, u16 high, u32 ms, void *ctx);
// Кастомный стерео-LRA приёмник (для модульных тестов; на Switch по умолчанию встроенный libnx hid)
typedef int (*rumble_mix_lra_fn)(const rumble_mix_out *out, void *ctx);

// Полный сброс состояния микшера (тесты / перезапуск)
void rumble_mix_reset(void);

// Регистрация приёмников (вызывается при инициализации хоста / в тестах)
void rumble_mix_set_sdl_sink(rumble_mix_sdl_fn fn, void *ctx);
void rumble_mix_set_lra_sink(rumble_mix_lra_fn fn, void *ctx);

// Сила вибрации 0..150% (шаг 10%, 0 = выкл, по умолчанию 100%)
void rumble_mix_set_strength(int percent);
int rumble_mix_strength(void);
// Совместимость с переключателем Вкл/Выкл: 0 -> 0%, 1 -> восстанавливает последнее ненулевое значение (по ум. 100%)
void rumble_mix_set_enabled(int on);
int rumble_mix_enabled(void);

// Подача событий (потокобезопасно из любого потока: гость, главный поток, UI)
void rumble_mix_push(const snx_rumble_ev *ev);
void rumble_mix_push_legacy(u16 low, u16 high, u32 ms);
void rumble_mix_ui_tick(int strong);  // 0 — навигация в Quick Menu, 1 — переключение / шаг ползунка

// Шаг микшера (главный поток, из input_tick): огибающие, микширование и троттлинг отправки
void rumble_mix_tick(u64 now_ns);

// Потокобезопасное гашение моторов (on_focus(0), boot_shutdown, qm_toggle(keep_ui=1))
void rumble_mix_stop_all(int keep_ui);
// Аварийное гашение без риска дедлока (on_trap, __libnx_exception_handler): trylock + немедленный 0 в libnx hid
void rumble_mix_emergency_stop(void);

// --- Чистые функции для модульных тестов ---
float rumble_mix_envelope(u64 elapsed_ms, u16 attack_ms, u16 hold_ms, u16 decay_ms);
int rumble_mix_priority(u8 kind);
void rumble_mix_collapse_mono(const rumble_mix_out *stereo, rumble_motor_out *mono);
void rumble_mix_to_sdl(const rumble_mix_out *stereo, u16 *low_out, u16 *high_out);

#ifdef __cplusplus
}
#endif
