// Ввод хоста (SDL) -> гость; вызывается в главном потоке для каждого события (plat_on_event).
#pragma once

void input_event(const void *sdl_event);
// главный поток, до цикла событий: настройки порта и раскладка геймпада <user_dir>/System/Snx.ini (нет файла —
// пишется по умолчанию)
void input_init(const char *user_dir);
// главный поток, каждый проход цикла: стики геймпада -> клавиши и мышь
void input_tick(void);
// Вибрация геймпада (HD Rumble 2.0 / SDL; безопасно из любого потока, учитывает RumbleStrength в Snx.ini)
void input_rumble(unsigned short low_freq, unsigned short high_freq, unsigned int duration_ms);
int input_rumble_enabled(void);
void input_set_rumble_enabled(int on);
// Целевое разрешение в док-станции ([Video] DockedResolution: 720p / 900p / 1080p, по умолчанию 1920x1080)
void input_docked_res(int *w, int *h);
// Событие потери/возврата фокуса окна (главный поток): закрыть колесо зелий и сбросить slow-mo
void input_on_focus(int focused);
