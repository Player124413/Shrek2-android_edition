// Слой интерфейса порта поверх кадра игры: текст (FreeType; на Switch — системный шрифт), значки кнопок
// геймпада Switch и процедурные сказочно-книжные примитивы в духе Shrek 2 (деревянные таблички, пергамент,
// стеклянные колбы зелий, мягкая виньетка). Список прямоугольников строит поток гостя при показе кадра
// (d3d8_present), рисует поток рендера поверх пост-прохода прямо в окно (fbo=0, квадратные пиксели 1:1) или в
// заданный FBO — один вызов glDrawArrays, 0 новых шейдеров/FBO, 0 мс в покое.
#pragma once
#include "runtime/abi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OV_A, OV_B, OV_X, OV_Y, OV_L, OV_R, OV_ZL, OV_ZR, OV_PLUS, OV_MINUS, OV_LSTICK, OV_RSTICK,
    OV_DPAD, OV_DPAD_UP, OV_DPAD_DOWN, OV_DPAD_LEFT, OV_DPAD_RIGHT, OV_BUTTON_N
} ov_button;

void ov_begin(void);                                                   // новый список (поток гостя)
float ov_text(float x, float y, float h, u32 rgba, const char *s);     // UTF-8 (ASCII + кириллица); y — верх, h — кегль; -> ширина
float ov_text_width(float h, const char *s);
// Книжный текст с тёплой двойной тенью эспрессо (#140A04) и общей прозрачностью alpha (0..1); -> ширина
float ov_text_storybook(float x, float y, float h, u32 rgba, float alpha, const char *s);
// То же, но оптически отцентрировано по (cx, cy) по реальным метрикам шрифта (g_ascent / g_cap)
float ov_text_storybook_centered(float cx, float cy, float h, u32 rgba, float alpha, const char *s);
// Верхняя координата y для оптического вертикального центрирования строки кегля h вокруг линии cy
float ov_text_vcenter_y(float cy, float h);
float ov_icon(float x, float y, float h, ov_button b);                 // тёплый книжный значок высотой h; -> ширина
float ov_icon_alpha(float x, float y, float h, ov_button b, float alpha);  // то же с прозрачностью alpha (0..1)
float ov_icon_width(float h, ov_button b);
void ov_rect(float x, float y, float w, float h, u32 rgba);            // залитый прямоугольник
void ov_disc(float cx, float cy, float r, u32 rgba);                   // сглаженный круг радиуса r
// Сглаженный скруглённый прямоугольник (9-slice SDF) и его контурная рамка
void ov_rrect(float x, float y, float w, float h, float r, u32 rgba);
void ov_rrect_border(float x, float y, float w, float h, float r, float thick, u32 rgba);
void ov_glow(float cx, float cy, float rx, float ry, u32 rgba);        // мягкое радиальное свечение / тёплая тень
void ov_diamond(float cx, float cy, float r, u32 rgba);                // декоративный ромб / латунная заклёпка
void ov_sparkle(float cx, float cy, float r, u32 rgba);                // четырёхлучевая магическая искорка
// Дуговой сектор кольца (cx, cy), радиусы r_in..r_out, углы a0..a1 (радианы: 0 вправо, -PI/2 вверх);
// segs <= 0 — автоподбор числа сегментов.
void ov_ring_sector(float cx, float cy, float r_in, float r_out, float a0, float a1, int segs, u32 rgba);

// Многослойная сказочная деревянная табличка Shrek 2: мягкая тень, тёмный дуб (#26170C..#3B2414), тёплая ореховая
// фаска, двойная латунно-золотая окантовка (или акцент accent_rgba != 0) и угловые латунные ромбики (rivets != 0).
void ov_wood_panel(float x, float y, float w, float h, float r, float alpha, u32 accent_rgba, int rivets);
// Компактная скруглённая плашка-шильдик (строки Quick Menu, бейджи Вкл/Выкл, «×N», FPS-шильдик)
void ov_pill_badge(float x, float y, float w, float h, u32 fill_rgba, u32 border_rgba, float alpha);
// Мягкая виньетка и золотисто-изумрудное свечение по краям экрана (edge_px — ширина полосы градиента)
void ov_vignette(int win_w, int win_h, float edge_px, u32 dark_rgba, u32 glow_rgba, float alpha);
// Стеклянная колба зелья в атласе (is_drink: 1 — круглая питьевая, 0 — гранёный метательный флакон):
// послойно мягкое свечение, цветная жидкость, стеклянный контур с горлышком, пробка и блик.
void ov_potion_flask(float cx, float cy, float size, int is_drink, u32 liquid_rgba, float alpha, int selected);

// Индикатор сохранения (правый нижний угол, 1,8 с с плавным затуханием; потокобезопасно)
void ov_notify_save(void);
void ov_draw_save_badge(int win_w, int win_h, int rus);

// Подсказка пропуска ролика/катсцены («⊖ Пропустить» / «⊖ Skip»): первые 3 с начала и 2,5 с после нажатия кнопки
void ov_notify_skip_activity(void);
void ov_draw_skip_hint(int win_w, int win_h, int active, int rus);

// Дополнительная отрисовка поверх слоя меню (например, Quick Menu порта); вызывается в потоке гостя из ov_flush.
void ov_set_draw_hook(void (*fn)(int w, int h));
// Нарисовать список в FBO fbo размером w x h (поток гостя ставит в очередь рендера; пустой — ничего).
void ov_flush(u32 fbo, int w, int h);

// rgba: 0xAABBGGRR (байты R, G, B, A по возрастанию адреса)
#define OV_RGBA(r, g, b, a) ((u32)(r) | (u32)(g) << 8 | (u32)(b) << 16 | (u32)(a) << 24)

#ifdef __cplusplus
}
#endif
