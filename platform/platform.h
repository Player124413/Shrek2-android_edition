// Платформенные хуки (Switch / хост): режим ускорения CPU FastLoad, понижение приоритета фоновых потоков.
// На хосте (macOS/Linux) — пустые inline-заглушки, чтобы цели без platform/window.c (тесты snx_runtime)
// линковались без дополнительных зависимостей.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __SWITCH__
// Включить/выключить ускорение CPU (ApmCpuBoostMode_FastLoad: 1785 МГц на время загрузок/сохранений).
// Поддерживает вложенные вызовы по счётчику ссылок; безопасно вызывать из любого потока.
void rt_platform_cpu_boost(int on);
// Принудительно вернуть обычный режим CPU (выход, ловушка, аварийное завершение).
void rt_platform_cpu_boost_reset(void);
// Привязать текущий фоновый поток (ввод-вывод, подкачка) к ядру 0 с пониженным приоритетом.
void rt_platform_thread_background(void);
#else
static inline void rt_platform_cpu_boost(int on) { (void)on; }
static inline void rt_platform_cpu_boost_reset(void) {}
static inline void rt_platform_thread_background(void) {}
#endif

// Смена режима экрана (Switch OnOperationMode или выбор разрешения в Quick Menu, реализовано в platform/window.c):
// пометить режим изменённым и запомнить текущую метку времени для дебаунса 250 мс;
void plat_mark_mode_dirty(void);
// проверить, истёк ли дебаунс 250 мс (1 — пора применить SETRES, флаг атомарно сброшен);
int plat_poll_mode_change(uint64_t now_ns);
// работает ли консоль в док-станции (Switch: AppletOperationMode_Console; на ПК всегда 0).
int plat_is_docked(void);

#ifdef __cplusplus
}
#endif
