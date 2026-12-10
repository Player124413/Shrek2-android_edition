package com.shreknx.game

import android.content.Context
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

// Раскладка экранного управления: элементы и их положение (доли экрана — не зависит от разрешения).
// Файл filesDir/touch_layout.json правят и лаунчер (редактор), и игра (редактор поверх игры) — поэтому файл, а не
// SharedPreferences (у тех свой кеш в каждом процессе). Сохраняются только изменяемые поля по id: новые элементы
// из будущих версий появляются со значениями по умолчанию.
enum class Kind { BUTTON, STICK }

class Control(
    val id: String,
    val kind: Kind,
    val label: String,
    var x: Float,              // центр: доля ширины экрана
    var y: Float,              // центр: доля высоты экрана
    var size: Float,           // диаметр: доля высоты экрана
    var visible: Boolean = true,
    var opacity: Float = 1f,   // множитель общей прозрачности
    val button: Int = -1,      // бит кнопки геймпада (SnxNative.*) или -1
    var floating: Boolean = false,  // стик появляется там, где коснулись (в своей половине экрана)
    var toggle: Boolean = false,    // кнопка залипает: нажал — держится до следующего нажатия
) {
    fun copy() = Control(id, kind, label, x, y, size, visible, opacity, button, floating, toggle)
}

object TouchLayout {
    private const val FILE = "touch_layout.json"
    // 2: стики по умолчанию статичные (в 1 левый был плавающим); 3: Minus был виден («Пропуск»); 4: снова скрыт;
    // 5: на экране только нужное — стик, «Удар», «Прыжок», «Зелья» со слотом и «Меню» (крестовина, правый стик,
    // ZR, «−», «Центр», Esc, «Ввод» и зелья 1–9 убраны: из старых раскладок их id просто не читаются)
    private const val VERSION = 5

    // По умолчанию — как на геймпаде Switch (docs/CONSOLE.md, «Раскладка»): A — удар, B — прыжок, Plus — меню,
    // ZL — «Зелья» (короткое нажатие — выпить зелье слота, стрелки — сменить слот; с A/B — слой ZL). Камера —
    // пальцем по свободному месту экрана, шестерёнка ☼ в левом верхнем углу — редактор раскладки
    fun defaults(): List<Control> = listOf(
        Control("lstick", Kind.STICK, "", 0.14f, 0.70f, 0.38f),  // статичный: не ездит под пальцем
        Control("a", Kind.BUTTON, L.t("Удар", "Attack"), 0.915f, 0.66f, 0.17f, button = SnxNative.A),
        Control("b", Kind.BUTTON, L.t("Прыжок", "Jump"), 0.825f, 0.83f, 0.17f, button = SnxNative.B),
        Control("zl", Kind.BUTTON, L.t("Зелья", "Potions"), 0.64f, 0.86f, 0.12f, button = SnxNative.ZL),
        Control("plus", Kind.BUTTON, L.t("Меню", "Menu"), 0.58f, 0.07f, 0.10f, button = SnxNative.PLUS),
    )

    fun load(ctx: Context): MutableList<Control> {
        val list = defaults().map { it.copy() }.toMutableList()
        val f = File(ctx.filesDir, FILE)
        if (!f.exists()) return list
        try {
            val root = JSONObject(f.readText())
            val arr = root.optJSONArray("controls") ?: return list
            val ver = root.optInt("version", 1)
            val byId = list.associateBy { it.id }
            for (i in 0 until arr.length()) {
                val o = arr.getJSONObject(i)
                val c = byId[o.optString("id")] ?: continue
                c.x = o.optDouble("x", c.x.toDouble()).toFloat().coerceIn(0f, 1f)
                c.y = o.optDouble("y", c.y.toDouble()).toFloat().coerceIn(0f, 1f)
                c.size = o.optDouble("size", c.size.toDouble()).toFloat().coerceIn(MIN_SIZE, MAX_SIZE)
                c.visible = o.optBoolean("visible", c.visible)
                c.opacity = o.optDouble("opacity", c.opacity.toDouble()).toFloat().coerceIn(0.1f, 1f)
                if (ver >= 2) c.floating = o.optBoolean("floating", c.floating)
                c.toggle = o.optBoolean("toggle", c.toggle)
            }
        } catch (e: Exception) {
            // повреждённый файл — раскладка по умолчанию
        }
        return list
    }

    fun save(ctx: Context, list: List<Control>) {
        val arr = JSONArray()
        for (c in list) {
            arr.put(JSONObject().apply {
                put("id", c.id)
                put("x", c.x.toDouble())
                put("y", c.y.toDouble())
                put("size", c.size.toDouble())
                put("visible", c.visible)
                put("opacity", c.opacity.toDouble())
                put("floating", c.floating)
                put("toggle", c.toggle)
            })
        }
        val root = JSONObject().put("version", VERSION).put("controls", arr)
        val f = File(ctx.filesDir, FILE)
        val tmp = File(ctx.filesDir, "$FILE.tmp")
        tmp.writeText(root.toString(1))
        tmp.renameTo(f)
    }

    fun reset(ctx: Context) {
        File(ctx.filesDir, FILE).delete()
    }

    const val MIN_SIZE = 0.06f
    const val MAX_SIZE = 0.55f
}
