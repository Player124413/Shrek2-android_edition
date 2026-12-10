// Радиальное колесо зелий на удержание ZL (runtime/game/potion.c): чтение инвентаря гостя только при открытом
// колесе (0 мс в обычном кадре), динамические сектора по имеющимся зельям, плавное раскрытие и отрисовка в
// сказочном стиле Shrek 2 (деревянно-латунный медальон, стеклянные колбы, аура замедления) через overlay.h.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define GAME_POTION_COUNT 9

// Включение/выключение колеса зелий (по умолчанию 1; меняется из Quick Menu и Snx.ini)
void game_potion_set_enabled(int on);
int game_potion_enabled(void);

// Главный поток (host/boot/input.c): открыть/закрыть колесо и передать отклонение правого стика (-1..1).
void game_potion_set_wheel(int visible, float rx, float ry);
// Текущий выбранный слот (0..8 — соответствует SelectPotion 0..8 / клавише '1' + slot), либо -1 если не выбран / нет зелий / активно.
int game_potion_selected_slot(void);
// 1, если по последнему снимку инвентаря у игрока есть хотя бы 1 зелье и сейчас не действует другое (lock-free).
int game_potion_can_use(void);

// Интенсивность магической ауры замедления времени (0.0 — обычная скорость, 1.0 — полное slow-mo);
// потокобезопасно: вызывается хостом/интегратором по текущему rt_clock_scale().
void game_potion_set_slowmo_aura(float intensity);
float game_potion_slowmo_aura(void);

// Поток гостя (d3d8_present): при закрытом колесе мгновенный return (0 мс); при открытом — чтение инвентаря раз в 8 кадров.
void game_potion_frame(void);
// Поток гостя (d3d8_present, внутри ov_begin/ov_flush): отрисовка колеса и магической виньетки поверх кадра.
void game_potion_draw_overlay(int win_w, int win_h);

// Чистые функции маппинга и геометрии (используются и в модульных тестах tests/rt/input_ui_test.c):
// Класс инвентаря ('Potion1sh'..'Potion9sh') <-> слот SelectPotion 0..8 (с учётом swap 1 <-> 5 в SHGame.u).
int game_potion_slot_from_class(const char *class_name);
const char *game_potion_class_of_slot(int slot);
// Собрать слоты с counts[s] > 0 в out_slots[0..K-1]; возвращает K (0..9).
int game_potion_build_sectors(const int counts[GAME_POTION_COUNT], int out_slots[GAME_POTION_COUNT]);
// По отклонению стика (rx вправо, ry вниз) и числу секторов n_sectors выбрать индекс 0..n_sectors-1 (или -1 в центре).
int game_potion_pick_sector(int n_sectors, float rx, float ry, float deadzone);

#ifdef __cplusplus
}
#endif
