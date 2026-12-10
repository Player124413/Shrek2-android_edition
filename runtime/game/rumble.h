// Вибрация геймпада по событиям игры (HD Rumble 2.0 + SDL). На ПК Shrek 2 отдачи нет: IFC23 без устройства,
// скрипты SHGame ForceFeedback не вызывают. Порт читает за O(1) в кадр состояние героя, камеры BaseCam,
// инвентаря (монеты/клеверы/зелья/постеры), физики и попаданий, формируя богатые события snx_rumble_ev
// с профилями частот LRA, огибающей и стерео-панорамой для хостового микшера (host/boot/rumble_mix.c).
#pragma once
#include "runtime/abi.h"

#ifdef __cplusplus
extern "C" {
#endif

// Совместимая структура простого импульса (для ifc23 и базовых тестов)
typedef struct {
    u16 low, high;  // сила низко- и высокочастотного мотора, 0..0xFFFF
    u32 ms;         // длительность
} game_rumble_pulse;

// Типы тактильных событий (определяют приоритет вытеснения и канал микшера)
typedef enum {
    SNX_RMB_DAMAGE = 0,     // урон игроку / нокбэк
    SNX_RMB_DEATH,          // гибель героя (высший приоритет)
    SNX_RMB_HIT_ENEMY,      // удар героя по врагу
    SNX_RMB_HIT_PROP,       // удар по ящику / карма-предмету
    SNX_RMB_SLAM,           // удар в падении (Air Attack) / спецатака
    SNX_RMB_LAND,           // приземление с высоты / батут / всплеск воды
    SNX_RMB_JUMP,           // двойной прыжок / зелье / рычаг
    SNX_RMB_PICKUP,         // монета / клевер / зелье / постер / лечение
    SNX_RMB_UI,             // лёгкий тик интерфейса (Quick Menu)
    SNX_RMB_CONT_SHAKE,     // непрерывный канал: тряска камеры BaseCam
    SNX_RMB_CONT_SLIDE,     // непрерывный канал: скольжение по горке
    SNX_RMB_KIND_COUNT
} snx_rumble_kind;

#define SNX_RMB_FLAG_CONT 1u  // непрерывный канал (обновляет слот без перезапуска атаки)
#define SNX_RMB_FLAG_STOP 2u  // команда остановки игровых слотов (пауза/меню; UI не трогается)

typedef struct {
    u8 kind;          // snx_rumble_kind
    u8 flags;         // SNX_RMB_FLAG_*
    s8 pan;           // стерео-панорама: -100 (левый) .. 0 (центр) .. +100 (правый)
    u8 _pad;
    float amp_low;    // базовая амплитуда НЧ-диапазона (0..1)
    float amp_high;   // базовая амплитуда ВЧ-диапазона (0..1)
    float freq_low;   // частота НЧ LRA, Гц (~41..320, по умолчанию 160)
    float freq_high;  // частота ВЧ LRA, Гц (~82..640, по умолчанию 320)
    u16 attack_ms;    // линейное нарастание огибающей, мс
    u16 hold_ms;      // плато (для непрерывных — TTL до начала спада), мс
    u16 decay_ms;     // квадратичное затухание огибающей, мс
    u16 _pad2;
} snx_rumble_ev;

// --- Совместимые чистые функции (сохранены для существующих тестов и обёрток) ---
int game_rumble_from_health(float prev, float cur, float max, game_rumble_pulse *out);
int game_rumble_from_hits(int pawns, int props, game_rumble_pulse *out);

// --- Чистые функции HD Rumble 2.0 (покрываются модульными тестами в tests/rt/rumble_test.c) ---
// Реальный максимум здоровья героя: SHGame.u (Shamrock.AnnouncePickup) считает clamp((shamrocks+1)*100, 100, 1000);
// KWPawn.MaxHealth скриптами не обновляется. Для не-ShHeroPawn / Mongo — fallback на pawn_max_health / 100.
float game_rumble_max_health(int shamrocks, int is_hero_pawn, float pawn_max_health);

// Нормированная амплитуда тряски камеры BaseCam [0..1] по полям BaseCam.ViewShake (KWGame.u).
// Безопасна при SimpleShakeTotalTime == 0 и NaN/Inf.
float game_rumble_cam_shake_amp(float simple_time, float simple_total, float simple_mag, float simple_decay,
                                float off_x, float off_y, float off_z, float off_time,
                                float max_roll, float roll_time, int train_on, float train_roll);

// Импульс приземления по минимальной вертикальной скорости падения min_vz (< 0) и флагу удара в падении.
int game_rumble_from_landing(float min_vz, int was_air_attack, snx_rumble_ev *out);

// Стерео-панорама [-100..+100] по позиции цели относительно героя и вектору взгляда камеры BaseCam.vForward
// (левосторонняя система UE2: правый вектор R = (-fwd_y, fwd_x), Core.dll!0x10110cd0 FCoords::operator/=).
s8 game_rumble_stereo_pan(float hero_x, float hero_y, float tgt_x, float tgt_y, float fwd_x, float fwd_y);

// События урона/гибели/лечения и попаданий по врагам/предметам (с учётом баффа bHasStrengthPotion и панорамы).
int game_rumble_from_health_ev(float prev, float cur, float max, s8 pan, snx_rumble_ev *out);
int game_rumble_from_hits_ev(int pawns, int props, int strength_buff, s8 pan, snx_rumble_ev *out);

// Потокобезопасный признак активной катсцены (для подсказки пропуска на оверлее); 0 — геймплей или меню.
int game_rumble_in_cutscene(void);

// Раз в кадр в потоке гостя (d3d8_present): O(1) чтение контроллера, камеры BaseCam, пешки, инвентаря -> события.
void game_rumble_frame(void);

#ifdef __cplusplus
}
#endif
