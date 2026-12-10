// HLE Direct3D 8: общее для d3d8/ddraw (профиль видеокарты, который видит игра).
#pragma once
#include "runtime/abi.h"

#ifdef __cplusplus
extern "C" {
#endif

u32 d3d8_vidmem_total(void);   // байт видеопамяти (DirectDraw GetAvailableVidMem, GetAvailableTextureMem)
void d3d8_fill_caps(u32 caps);  // D3DCAPS8 (0xD4 байт) по гостевому адресу
// Точка окна (доли его ширины/высоты) -> пиксель заднего буфера с учётом вписывания кадра. 0 — устройства нет.
int d3d8_window_to_target(float u, float v, int *x, int *y);
int d3d8_target_to_window(float x, float y, float *u, float *v);  // обратное
// BinkCopyToBuffer положил кадр w x h в (x, y) от гостевого адреса dest с шагом pitch: если это залоченная цель
// рендера, при Unlock кадр растягивается на неё с сохранением пропорций (ролики 640x480/800x600 в 1080p).
void d3d8_movie_frame(u32 dest, u32 pitch, u32 x, u32 y, u32 w, u32 h);
// Счётчик кадров поверх картинки (Snx.ini [Overlay] ShowFPS, на ходу — кнопкой)
void d3d8_set_fps_overlay(int on);
int d3d8_fps_overlay(void);
// Режим 4:3-pillarbox для страниц меню на широком экране (выключен по умолчанию; согласован с 3D-камерой и вводом)
void d3d8_set_menu_aspect(int on);
int d3d8_menu_aspect(void);
// Честный 16:9 для игрового 2D HUD без растяжения (включён по умолчанию; SNX_HUD_ASPECT=0 отключает принудительно)
void d3d8_set_hud_aspect(int on);
int d3d8_hud_aspect(void);
// Сброс _Thread_local контекста HUD/GUI в конце кадра (вызывается из d3d8_present на Core 1)
void ovr_hud_frame_reset(void);
// Текущий размер заднего буфера устройства (0 — устройства нет)
int d3d8_backbuffer_size(u32 *w, u32 *h);
// Готовность устройства к живой смене разрешения SETRES (>= 5 кадров, вне записи StateBlock)
int d3d8_frame_ready_for_setres(unsigned *bb_w, unsigned *bb_h);
// Заставка загрузки до создания устройства: картинка BGRX w x h, строки снизу вверх с шагом stride
void d3d8_splash(const u8 *bgrx, int w, int h, u32 stride);

#ifdef __cplusplus
}
#endif
