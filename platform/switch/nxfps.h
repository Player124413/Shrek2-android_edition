// Отдача FPS и времён кадра в SharedMemory SaltyNX / NX-FPS для системного оверлея Status Monitor Overlay на Switch.
//
// Спецификация бинарного протокола совместимости:
// - SaltyNX / NX-FPS / Status-Monitor-Overlay (порт IPC "SaltySD", окно SharedMemory 4 КБ, упакованная структура
//   NxFpsSharedBlock с сигнатурой 0x465053 "FPS", тиками системного счётчика ARM 19.2 МГц и флагом pluginActive);
// - Horizon OS IPC / CMIF (switchbrew IPC Marshalling: HIPC-заголовок, 16-байтное выравнивание, сигнатуры SFCI/SFCO).
// Реализация написана с нуля.
//
// Архитектура:
// - Чистое кроссплатформенное ядро (трекер FPS, поиск/инициализация блока в 4 КБ окне, маршалер CMIF) собирается и
//   тестируется на хосте (macOS/Linux, в том числе под ASan+UBSan).
// - На Switch (#ifdef __SWITCH__) подключение к порту "SaltySD" выполняется лениво один раз при первом plat_swap(),
//   сразу после маппинга SharedMemory сессия IPC закрывается (команда 0 + svcCloseHandle), чтобы не занимать слот
//   порта у оверлеев. Если SaltyNX не запущен — мгновенный переход в отключённое состояние без повторов и задержек.
// - На каждом кадре (nxfps_on_present в потоке рендера): 0 системных вызовов и 0 IPC, только расчёт дельты и запись
//   нескольких полей в отображённую SharedMemory.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Константы бинарного протокола SaltyNX / NX-FPS.
#define NXFPS_MAGIC 0x00465053u           // ASCII "FPS\0" (little-endian)
#define NXFPS_SHMEM_SIZE 0x1000u          // размер страницы SharedMemory SaltyNX (4 КБ)
#define NXFPS_TICK_FREQ 19200000ull       // частота аппаратного системного счётчика ARM Switch (19.2 МГц)
#define NXFPS_TICKS_LEN 10u               // длина буфера последних времён кадра FPSticks[10]
#define NXFPS_RES_SLOTS 8u                // число слотов статистики разрешений renderCalls / viewportCalls
#define NXFPS_BLOCK_SIZE 174u             // полный упакованный размер NxFpsSharedBlock
#define NXFPS_FALLBACK_MIN_OFF 0x40u      // отступ при резервном поиске пустого места (бережем начало страницы SaltyNX)
#define NXFPS_MAX_FRAME_DT_NS 1000000000ull  // дельта > 1 с считается паузой/загрузкой и сбрасывает окно

// Идентификаторы графического API в поле NxFpsSharedBlock.API.
#define NXFPS_API_UNKNOWN 0u
#define NXFPS_API_NVN 1u
#define NXFPS_API_OPENGL 2u
#define NXFPS_API_VULKAN 3u

// Команды IPC порта "SaltySD" и сигнатуры CMIF (Horizon OS).
#define NXFPS_SALTYSD_CMD_TERM 0u
#define NXFPS_SALTYSD_CMD_CHECK_SHMEM 6u
#define NXFPS_SALTYSD_CMD_GET_SHMEM 7u
#define NXFPS_CMIF_IN_MAGIC 0x49434653u   // "SFCI"
#define NXFPS_CMIF_OUT_MAGIC 0x4F434653u  // "SFCO"

// Статистика вызовов рендера/вьюпорта по разрешению (6 байт, без выравнивания).
typedef struct __attribute__((packed)) {
    uint16_t width;
    uint16_t height;
    uint16_t calls;
} NxFpsResCalls;

// Упакованная структура телеметрии в SharedMemory SaltyNX (174 байта).
// Критичные смещения (читаются Status-Monitor-Overlay):
//   +0x00 MAGIC, +0x04 FPS, +0x05 FPSavg, +0x09 pluginActive, +0x0E API, +0x0F FPSticks[10].
// Поскольку часть многобайтовых полей не выровнена (FPSavg на +5, FPSticks на +15, frameNumber на +0xA5),
// запись в них выполняется через memcpy — без UB под UBSan и за одну инструкцию на ARM64.
typedef struct __attribute__((packed)) {
    uint32_t MAGIC;
    uint8_t FPS;
    float FPSavg;
    bool pluginActive;
    uint8_t FPSlocked;
    uint8_t FPSmode;
    uint8_t ZeroSync;
    uint8_t patchApplied;
    uint8_t API;
    uint32_t FPSticks[NXFPS_TICKS_LEN];
    uint8_t Buffers;
    uint8_t SetBuffers;
    uint8_t ActiveBuffers;
    uint8_t SetActiveBuffers;
    uint8_t displaySync;
    NxFpsResCalls renderCalls[NXFPS_RES_SLOTS];
    NxFpsResCalls viewportCalls[NXFPS_RES_SLOTS];
    bool forceOriginalRefreshRate;
    bool dontForce60InDocked;
    bool forceSuspend;
    uint8_t currentRefreshRate;
    float readSpeedPerSecond;
    uint8_t FPSlockedDocked;
    uint64_t frameNumber;
    uint8_t reserved_tail;
} NxFpsSharedBlock;

_Static_assert(sizeof(bool) == 1, "bool должен занимать 1 байт");
_Static_assert(sizeof(NxFpsResCalls) == 6, "NxFpsResCalls должен занимать 6 байт");
_Static_assert(sizeof(NxFpsSharedBlock) == NXFPS_BLOCK_SIZE, "NxFpsSharedBlock должен занимать 174 байта");
_Static_assert(offsetof(NxFpsSharedBlock, MAGIC) == 0x00, "смещение MAGIC");
_Static_assert(offsetof(NxFpsSharedBlock, FPS) == 0x04, "смещение FPS");
_Static_assert(offsetof(NxFpsSharedBlock, FPSavg) == 0x05, "смещение FPSavg");
_Static_assert(offsetof(NxFpsSharedBlock, pluginActive) == 0x09, "смещение pluginActive");
_Static_assert(offsetof(NxFpsSharedBlock, FPSlocked) == 0x0A, "смещение FPSlocked");
_Static_assert(offsetof(NxFpsSharedBlock, API) == 0x0E, "смещение API");
_Static_assert(offsetof(NxFpsSharedBlock, FPSticks) == 0x0F, "смещение FPSticks");
_Static_assert(offsetof(NxFpsSharedBlock, Buffers) == 0x37, "смещение Buffers");
_Static_assert(offsetof(NxFpsSharedBlock, renderCalls) == 0x3C, "смещение renderCalls");
_Static_assert(offsetof(NxFpsSharedBlock, viewportCalls) == 0x6C, "смещение viewportCalls");
_Static_assert(offsetof(NxFpsSharedBlock, frameNumber) == 0xA5, "смещение frameNumber");

// Состояние расчёта FPS и скользящего окна времён кадра (хранится локально, без обращения к ОС).
typedef struct {
    uint64_t last_ns;
    uint64_t sec_start_ns;
    uint32_t sec_frames;
    uint32_t ticks_ring[NXFPS_TICKS_LEN];
    uint32_t ticks_count;
    uint64_t ticks_sum;
    uint64_t frame_num;
    uint8_t last_fps;
} NxFpsTracker;

// ---- Кроссплатформенное ядро (доступно в юнит-тестах на macOS/Linux и в сборке Switch) ----

// Инициализировать трекер с нуля (начальное состояние до первого кадра).
void nxfps_tracker_init(NxFpsTracker *tr);

// Сбросить накопленное окно и метку времени после паузы/потери фокуса (счётчик frame_num сохраняется).
void nxfps_tracker_reset(NxFpsTracker *tr);

// Инициализировать блок в SharedMemory: обнулить поля, выставить API/FPS=255/pluginActive=true и записать MAGIC
// последним с release-барьером, чтобы оверлей не увидел полузаполненную структуру.
void nxfps_block_init(NxFpsSharedBlock *block, uint8_t api);

// Атомарно обновить heartbeat-флаг pluginActive (Status Monitor сбрасывает его в false для проверки живости).
void nxfps_block_set_active(NxFpsSharedBlock *block, bool active);

// Зафиксировать показ кадра с монотонной меткой времени now_ns (нс) и обновить NxFpsSharedBlock.
void nxfps_tracker_present(NxFpsTracker *tr, NxFpsSharedBlock *block, uint64_t now_ns);

// Найти существующий блок с MAGIC == NXFPS_MAGIC в окне SharedMemory (шаг 4 байта, проверка границ).
// Возвращает смещение в байтах или -1, если блок не найден.
ptrdiff_t nxfps_shmem_find(const void *base, size_t shmem_size);

// Резервный поиск свободной (полностью нулевой) 4-байтно-выровненной области длиной block_size
// в диапазоне [min_offset, shmem_size]. Возвращает смещение или -1.
ptrdiff_t nxfps_shmem_find_free(const void *base, size_t shmem_size, size_t min_offset, size_t block_size);

// Собрать CMIF/HIPC-запрос (CmifCommandType_Request) в TLS-буфере (64 слова uint32_t).
void nxfps_cmif_build_req(uint32_t *tls_words, uint32_t cmd_id, bool send_pid, const void *args, size_t args_size);

// Разобрать CMIF/HIPC-ответ из TLS-буфера (64 слова uint32_t).
// Возвращает 0 при валидной сигнатуре SFCO и границах буфера (код результата службы — в *out_result), иначе -1.
int nxfps_cmif_parse_resp(const uint32_t *tls_words, uint32_t *out_result, uint32_t *out_handle, void *out_data,
                          size_t out_data_size);

// ---- Точки подключения в хост / платформу ----

#ifdef __SWITCH__
// Вызывать из plat_swap() (поток рендера, ядро 2): ленивая однократная инициализация, далее 0 IPC и 0 SVC.
void nxfps_on_present(void);
// Вызывать при потере (paused != 0) или возврате (paused == 0) фокуса (on_applet_hook / plat_on_focus): 0 IPC.
void nxfps_pause(int paused);
// Вызывать при штатном завершении (boot_shutdown / plat_shutdown): сброс pluginActive и shmemClose.
void nxfps_exit(void);
#else
static inline void nxfps_on_present(void) {}
static inline void nxfps_pause(int paused) { (void)paused; }
static inline void nxfps_exit(void) {}
#endif

#ifdef __cplusplus
}
#endif
