// Синтетический тест INI-парсера и записи (host/boot/config.c: boot_ini_set / boot_ini_get):
// переводы строк CRLF и LF, новые секции и ключи, регистронезависимость, отсутствие лишней перезаписи,
// пустой файл, пустые значения и усечение буфера.
// Запуск: config_test <временный каталог>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "host/boot/config.h"
#include "runtime/abi.h"
#include "runtime/hle/vfs.h"

static int g_fails;

#define CHECK(cond, ...)                                                                                             \
    do {                                                                                                             \
        if (!(cond)) {                                                                                               \
            if (g_fails++ < 32) {                                                                                    \
                printf("FAIL (%s:%d): ", __FILE__, __LINE__);                                                        \
                printf(__VA_ARGS__);                                                                                 \
                printf("\n");                                                                                        \
            }                                                                                                        \
        }                                                                                                            \
    } while (0)

static void write_str(const char *path, const char *s)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL, "создание %s", path);
    if (f) {
        size_t n = strlen(s);
        CHECK(fwrite(s, 1, n, f) == n, "запись %s", path);
        fclose(f);
    }
}

static char *read_str(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n + 1);
    if (buf) {
        size_t got = fread(buf, 1, (size_t)n, f);
        buf[got] = 0;
    }
    fclose(f);
    return buf;
}

static void test_missing_file(const char *dir)
{
    char path[1100], val[64];
    snprintf(path, sizeof path, "%s/no_such.ini", dir);
    remove(path);
    CHECK(boot_ini_get(path, "Sec", "Key", val, sizeof val) == 0, "get отсутствующего файла");
    CHECK(boot_ini_set(path, "Sec", "Key", "1") == -1, "set отсутствующего файла");
}

static void test_crlf_and_no_rewrite(const char *dir)
{
    char path[1100], val[64];
    snprintf(path, sizeof path, "%s/crlf.ini", dir);
    const char *orig =
        "[Alpha]\r\n"
        "FirstKey=One\r\n"
        "FirstKey2=Two\r\n"
        "\r\n"
        "[Beta]\r\n"
        "Flag=True\r\n";
    write_str(path, orig);

    // Чтение без учёта регистра и проверка границ имён ключей/секций
    CHECK(boot_ini_get(path, "alpha", "firstkey", val, sizeof val) == 1 && strcmp(val, "One") == 0,
          "get alpha/firstkey: \"%s\"", val);
    CHECK(boot_ini_get(path, "ALPHA", "FIRSTKEY2", val, sizeof val) == 1 && strcmp(val, "Two") == 0,
          "get ALPHA/FIRSTKEY2: \"%s\"", val);
    CHECK(boot_ini_get(path, "Alpha", "First", val, sizeof val) == 0, "префикс ключа не должен совпадать");
    CHECK(boot_ini_get(path, "Alpha", "Flag", val, sizeof val) == 0, "ключ из другой секции");
    CHECK(boot_ini_get(path, "beta", "flag", val, sizeof val) == 1 && strcmp(val, "True") == 0, "get beta/flag");

    // Без лишней перезаписи при совпадении значения
    struct stat st0, st1;
    CHECK(stat(path, &st0) == 0, "stat до set");
    CHECK(boot_ini_set(path, "ALPHA", "firstkey", "One") == 0, "повторный set того же значения должен вернуть 0");
    CHECK(stat(path, &st1) == 0 && st0.st_ino == st1.st_ino && st0.st_size == st1.st_size,
          "файл не должен перезаписываться при неизменном значении");
    char *raw = read_str(path);
    CHECK(raw && strcmp(raw, orig) == 0, "содержимое изменилось после холостого set");
    free(raw);

    // Изменение существующего ключа: сохраняет регистр имени ключа и CRLF
    CHECK(boot_ini_set(path, "alpha", "firstkey", "Updated") == 1, "обновление FirstKey");
    raw = read_str(path);
    CHECK(raw && strstr(raw, "FirstKey=Updated\r\n") != NULL && strstr(raw, "FirstKey2=Two\r\n") != NULL,
          "после обновления ключа: %s", raw ? raw : "(null)");
    free(raw);

    // Вставка нового ключа в существующую первую секцию (до пустой строки и [Beta])
    CHECK(boot_ini_set(path, "Alpha", "AddedKey", "123") == 1, "добавление AddedKey в [Alpha]");
    CHECK(boot_ini_get(path, "Alpha", "AddedKey", val, sizeof val) == 1 && strcmp(val, "123") == 0, "чтение AddedKey");
    CHECK(boot_ini_get(path, "Beta", "AddedKey", val, sizeof val) == 0, "AddedKey не должен попасть в [Beta]");
    raw = read_str(path);
    CHECK(raw && strstr(raw, "FirstKey2=Two\r\nAddedKey=123\r\n\r\n[Beta]\r\n") != NULL,
          "позиция вставки в [Alpha] с CRLF: %s", raw ? raw : "(null)");
    free(raw);

    // Добавление новой секции в конец с CRLF
    CHECK(boot_ini_set(path, "Gamma", "Mode", "Fast") == 1, "добавление новой секции [Gamma]");
    CHECK(boot_ini_get(path, "gamma", "mode", val, sizeof val) == 1 && strcmp(val, "Fast") == 0, "чтение [Gamma]");
    raw = read_str(path);
    CHECK(raw && strstr(raw, "[Gamma]\r\nMode=Fast\r\n") != NULL, "формат новой секции CRLF: %s", raw ? raw : "(null)");
    free(raw);
}

static void test_lf_and_no_trailing_newline(const char *dir)
{
    char path[1100], val[64];
    snprintf(path, sizeof path, "%s/lf.ini", dir);
    // Файл только с LF и без завершающего перевода строки
    write_str(path, "[Main]\nA=1");

    // Добавление ключа в последнюю секцию без завершающего \n — должно сохранить LF и не добавлять \r
    CHECK(boot_ini_set(path, "main", "B", "2") == 1, "добавление B в LF-файл без \\n");
    char *raw = read_str(path);
    CHECK(raw && strchr(raw, '\r') == NULL && strcmp(raw, "[Main]\nA=1\nB=2\n") == 0,
          "LF-файл после вставки B: \"%s\"", raw ? raw : "(null)");
    free(raw);

    // Снова убираем завершающий \n и добавляем новую секцию
    write_str(path, "[Main]\nA=1");
    CHECK(boot_ini_set(path, "Next", "C", "3") == 1, "добавление [Next] в LF-файл без \\n");
    raw = read_str(path);
    CHECK(raw && strchr(raw, '\r') == NULL && strcmp(raw, "[Main]\nA=1\n[Next]\nC=3\n") == 0,
          "LF-файл после новой секции: \"%s\"", raw ? raw : "(null)");
    free(raw);

    CHECK(boot_ini_get(path, "Main", "A", val, sizeof val) == 1 && strcmp(val, "1") == 0, "get A");
    CHECK(boot_ini_get(path, "Next", "C", val, sizeof val) == 1 && strcmp(val, "3") == 0, "get C");
}

static void test_empty_special_and_truncation(const char *dir)
{
    char path[1100], val[64];
    snprintf(path, sizeof path, "%s/empty.ini", dir);
    write_str(path, "");

    CHECK(boot_ini_get(path, "Sec", "K", val, sizeof val) == 0, "get из пустого файла");
    CHECK(boot_ini_set(path, "Sec", "EmptyVal", "") == 1, "запись пустого значения");
    CHECK(boot_ini_get(path, "Sec", "EmptyVal", val, sizeof val) == 1 && strcmp(val, "") == 0, "чтение пустого значения");
    CHECK(boot_ini_set(path, "Sec", "EmptyVal", "") == 0, "повтор пустого значения -> 0");

    // Значение со знаком '=' и проверка усечения выходного буфера
    CHECK(boot_ini_set(path, "Sec", "Expr", "Axis aBaseY Invert=-1") == 1, "запись значения с '='");
    CHECK(boot_ini_get(path, "Sec", "Expr", val, sizeof val) == 1 && strcmp(val, "Axis aBaseY Invert=-1") == 0,
          "чтение значения с '=': \"%s\"", val);

    char small[5];
    memset(small, 0x5A, sizeof small);
    CHECK(boot_ini_get(path, "Sec", "Expr", small, sizeof small) == 1 && strcmp(small, "Axis") == 0,
          "усечение буфера cap=5: \"%s\"", small);
}

// UTF-8 -> файл UTF-16LE с BOM (формат .int / .rus игры)
static void write_utf16le(const char *path, const char *utf8)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL, "создание UTF-16LE %s", path);
    if (!f)
        return;
    u8 bom[2] = {0xFF, 0xFE};
    CHECK(fwrite(bom, 1, 2, f) == 2, "BOM %s", path);
    for (const u8 *p = (const u8 *)utf8; *p;) {
        u16 ch = 0;
        if (*p < 0x80u) {
            ch = *p++;
        } else if ((*p & 0xE0u) == 0xC0u && p[1]) {
            ch = (u16)(((p[0] & 0x1Fu) << 6) | (p[1] & 0x3Fu));
            p += 2;
        } else if ((*p & 0xF0u) == 0xE0u && p[1] && p[2]) {
            ch = (u16)(((p[0] & 0x0Fu) << 12) | ((p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu));
            p += 3;
        } else {
            p++;
            continue;
        }
        u8 b[2] = {(u8)(ch & 0xFFu), (u8)(ch >> 8)};
        CHECK(fwrite(b, 1, 2, f) == 2, "данные UTF-16LE %s", path);
    }
    fclose(f);
}

// Файл UTF-16LE с BOM -> строка UTF-8 (освободить через free)
static char *read_utf16le_as_utf8(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 2) {
        fclose(f);
        return NULL;
    }
    u8 *raw = malloc((size_t)n);
    if (!raw || fread(raw, 1, (size_t)n, f) != (size_t)n) {
        free(raw);
        fclose(f);
        return NULL;
    }
    fclose(f);
    if (raw[0] != 0xFF || raw[1] != 0xFE) {
        free(raw);
        return NULL;
    }
    char *out = malloc((size_t)n * 2 + 1);
    size_t k = 0;
    for (long i = 2; i + 1 < n; i += 2) {
        u16 ch = (u16)raw[i] | ((u16)raw[i + 1] << 8);
        if (ch < 0x80u) {
            out[k++] = (char)ch;
        } else if (ch < 0x800u) {
            out[k++] = (char)(0xC0u | (ch >> 6));
            out[k++] = (char)(0x80u | (ch & 0x3Fu));
        } else {
            out[k++] = (char)(0xE0u | (ch >> 12));
            out[k++] = (char)(0x80u | ((ch >> 6) & 0x3Fu));
            out[k++] = (char)(0x80u | (ch & 0x3Fu));
        }
    }
    out[k] = 0;
    free(raw);
    return out;
}

static void test_config_apply_and_prompts(const char *dir)
{
    char gdir[1100], udir[1100], gsys[1200], usys[1200], p[1300];
    snprintf(gdir, sizeof gdir, "%s/game", dir);
    snprintf(udir, sizeof udir, "%s/user", dir);
    snprintf(gsys, sizeof gsys, "%s/System", gdir);
    snprintf(usys, sizeof usys, "%s/System", udir);
    mkdir(gdir, 0755);
    mkdir(gsys, 0755);
    mkdir(udir, 0755);
    mkdir(usys, 0755);

    snprintf(p, sizeof p, "%s/Default.ini", gsys);
    write_str(p, "[Engine.Engine]\r\nLanguage=int\r\n[D3DDrv.D3DRenderDevice]\r\nReduceMouseLag=True\r\n"
                 "[WinDrv.WindowsClient]\r\nUseJoystick=False\r\n");
    snprintf(p, sizeof p, "%s/DefUser.ini", gsys);
    write_str(p, "[Engine.Input]\r\nW=MoveForward\r\nS=MoveBackward\r\nA=StrafeLeft\r\nD=StrafeRight\r\n"
                 "Ctrl=Jump\r\nLeftMouse=Fire\r\nJoy1=\r\nJoy7=\r\nJoyU=\r\n");
    snprintf(p, sizeof p, "%s/HpMenu.int", gsys);
    write_utf16le(p, "[all]\r\nOptions_0013=Mouse Speed\r\nOptions_0035=Invert Mouse\r\nmenuitems_24=MOUSE SPEED\r\n");
    snprintf(p, sizeof p, "%s/HpDialog.int", gsys);
    write_utf16le(p, "[all]\r\n"
                     "d1=Use a potion quickly by hitting the key on your number pad that corresponds to that potion.\r\n"
                     "d2=You can also use the 1-9 numbers on your keyboard to use a potion, but you have to be smart enough "
                     "to know which number corresponds to which potion.\r\n");
    snprintf(p, sizeof p, "%s/HpMenu.rus", gsys);
    write_utf16le(p, "[all]\r\nOptions_0013=Скорость мыши\r\nOptions_0035=Invert Mouse\r\n");
    snprintf(p, sizeof p, "%s/HpDialog.rus", gsys);
    write_utf16le(p, "[all]\r\n"
                     "r1=Щелкните по зелью, которое хотите купить.\r\n"
                     "r2=Ты подпрыгни, а пока я в воздухе буду, щелкни правой кнопкой мыши.\r\n"
                     "r3=Чтоб за рычаг дернуть, ты к нему подойди да левой кнопкой мыши щелкни.\r\n"
                     "r4=Все зелья пронумерованы. Каждому соответствует клавиша с цифрой. Одно нажатие — и вы его используете!\r\n"
                     "r5=Для использования зелий можете нажимать на клавиши с цифрами, только запомните хорошенько, какой цифре какое зелье соответствует.\r\n");

    // Удаляем старые выходные файлы, если каталог переиспользуется
    snprintf(p, sizeof p, "%s/User.ini", usys);
    remove(p);
    snprintf(p, sizeof p, "%s/game.ini", usys);
    remove(p);

    vfs_init(gdir, udir, "C:\\Shrek2");
    boot_config_apply(1280, 720);

    // Проверяем User.ini: Joy7=Walking и [Engine.PlayerInput] MouseSmoothingMode=0 / MouseAccelThreshold=0.0
    char val[128] = "";
    snprintf(p, sizeof p, "%s/User.ini", usys);
    CHECK(boot_ini_get(p, "Engine.Input", "Joy7", val, sizeof val) == 1 && strcmp(val, "Walking") == 0,
          "Joy7 должен быть Walking, получено \"%s\"", val);
    CHECK(boot_ini_get(p, "Engine.PlayerInput", "MouseSmoothingMode", val, sizeof val) == 1 && strcmp(val, "0") == 0,
          "MouseSmoothingMode=0, получено \"%s\"", val);
    CHECK(boot_ini_get(p, "Engine.PlayerInput", "MouseAccelThreshold", val, sizeof val) == 1 && strcmp(val, "0.0") == 0,
          "MouseAccelThreshold=0.0, получено \"%s\"", val);

    // Проверяем EN подсказки
    snprintf(p, sizeof p, "%s/HpMenu.int", usys);
    char *s = read_utf16le_as_utf8(p);
    CHECK(s && strstr(s, "Options_0013=Look Speed") && strstr(s, "Options_0035=Invert Camera"),
          "HpMenu.int замены: %s", s ? s : "(null)");
    free(s);

    snprintf(p, sizeof p, "%s/HpDialog.int", usys);
    s = read_utf16le_as_utf8(p);
    CHECK(s && strstr(s, "holding ZL and pointing the right stick") && strstr(s, "pick a potion from the wheel"),
          "HpDialog.int замены колеса зелий: %s", s ? s : "(null)");
    free(s);

    // Проверяем RU подсказки (все пропущенные фразы и колесо зелий)
    snprintf(p, sizeof p, "%s/HpMenu.rus", usys);
    s = read_utf16le_as_utf8(p);
    CHECK(s && strstr(s, "Options_0013=Скорость камеры") && strstr(s, "Options_0035=Инверсия камеры"),
          "HpMenu.rus замены: %s", s ? s : "(null)");
    free(s);

    snprintf(p, sizeof p, "%s/HpDialog.rus", usys);
    s = read_utf16le_as_utf8(p);
    CHECK(s && strstr(s, "Выберите зелье, которое хотите купить.") && strstr(s, "нажми B.") &&
              strstr(s, "подойди да нажми A.") && strstr(s, "выберите зелье правым стиком") &&
              strstr(s, "выбрать зелье правым стиком на колесе"),
          "HpDialog.rus замены: %s", s ? s : "(null)");
    free(s);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: %s <tmp_dir>\n", argv[0]);
        return 2;
    }
    mkdir(argv[1], 0755);
    test_missing_file(argv[1]);
    test_crlf_and_no_rewrite(argv[1]);
    test_lf_and_no_trailing_newline(argv[1]);
    test_empty_special_and_truncation(argv[1]);
    test_config_apply_and_prompts(argv[1]);
    printf("config_test: %d failed\n", g_fails);
    return g_fails != 0;
}
