// Синтетический тест телеметрии NX-FPS / SaltyNX (platform/switch/nxfps.c):
// - проверка размеров и побайтовых смещений упакованной структуры NxFpsSharedBlock (спецификация Status Monitor);
// - точность расчёта FPS, FPSavg и FPSticks[10] на 60 FPS, 30 FPS, смешанном фреймрейте и при паузах/загрузках;
// - heartbeat-протокол pluginActive (сброс оверлеем -> восстановление на следующем кадре);
// - поиск существующего блока и резервный поиск свободного слота в 4 КБ окне SharedMemory;
// - побайтовая проверка CMIF/HIPC-маршалера для команд SaltySD (7, 6, 0) и разбора ответов (copy/move handles).
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "platform/switch/nxfps.h"

static int g_fails;

#define CHECK(cond, ...)                                                                                             \
    do {                                                                                                             \
        if (!(cond)) {                                                                                               \
            if (++g_fails <= 32) {                                                                                   \
                printf("FAIL (%s:%d): ", __FILE__, __LINE__);                                                        \
                printf(__VA_ARGS__);                                                                                 \
                printf("\n");                                                                                        \
            }                                                                                                        \
        }                                                                                                            \
    } while (0)

static float read_fps_avg(const NxFpsSharedBlock *blk)
{
    float v = 0.0f;
    memcpy(&v, &blk->FPSavg, sizeof v);
    return v;
}

static uint32_t read_magic(const NxFpsSharedBlock *blk)
{
    uint32_t v = 0;
    memcpy(&v, &blk->MAGIC, sizeof v);
    return v;
}

static uint32_t read_tick(const NxFpsSharedBlock *blk, size_t idx)
{
    uint32_t v = 0;
    memcpy(&v, &blk->FPSticks[idx], sizeof v);
    return v;
}

static uint64_t read_frame_num(const NxFpsSharedBlock *blk)
{
    uint64_t v = 0;
    memcpy(&v, &blk->frameNumber, sizeof v);
    return v;
}

// 1. Проверка раскладки NxFpsSharedBlock по спецификации Status-Monitor-Overlay / NX-FPS.
static void test_layout(void)
{
    CHECK(sizeof(NxFpsResCalls) == 6u, "sizeof(NxFpsResCalls)=%zu", sizeof(NxFpsResCalls));
    CHECK(sizeof(NxFpsSharedBlock) == 174u, "sizeof(NxFpsSharedBlock)=%zu", sizeof(NxFpsSharedBlock));
    CHECK(offsetof(NxFpsSharedBlock, MAGIC) == 0x00u, "offset MAGIC=%zu", offsetof(NxFpsSharedBlock, MAGIC));
    CHECK(offsetof(NxFpsSharedBlock, FPS) == 0x04u, "offset FPS=%zu", offsetof(NxFpsSharedBlock, FPS));
    CHECK(offsetof(NxFpsSharedBlock, FPSavg) == 0x05u, "offset FPSavg=%zu", offsetof(NxFpsSharedBlock, FPSavg));
    CHECK(offsetof(NxFpsSharedBlock, pluginActive) == 0x09u, "offset pluginActive=%zu",
          offsetof(NxFpsSharedBlock, pluginActive));
    CHECK(offsetof(NxFpsSharedBlock, FPSlocked) == 0x0Au, "offset FPSlocked=%zu",
          offsetof(NxFpsSharedBlock, FPSlocked));
    CHECK(offsetof(NxFpsSharedBlock, FPSmode) == 0x0Bu, "offset FPSmode=%zu", offsetof(NxFpsSharedBlock, FPSmode));
    CHECK(offsetof(NxFpsSharedBlock, ZeroSync) == 0x0Cu, "offset ZeroSync=%zu", offsetof(NxFpsSharedBlock, ZeroSync));
    CHECK(offsetof(NxFpsSharedBlock, patchApplied) == 0x0Du, "offset patchApplied=%zu",
          offsetof(NxFpsSharedBlock, patchApplied));
    CHECK(offsetof(NxFpsSharedBlock, API) == 0x0Eu, "offset API=%zu", offsetof(NxFpsSharedBlock, API));
    CHECK(offsetof(NxFpsSharedBlock, FPSticks) == 0x0Fu, "offset FPSticks=%zu", offsetof(NxFpsSharedBlock, FPSticks));
    CHECK(offsetof(NxFpsSharedBlock, Buffers) == 0x37u, "offset Buffers=%zu", offsetof(NxFpsSharedBlock, Buffers));
    CHECK(offsetof(NxFpsSharedBlock, displaySync) == 0x3Bu, "offset displaySync=%zu",
          offsetof(NxFpsSharedBlock, displaySync));
    CHECK(offsetof(NxFpsSharedBlock, renderCalls) == 0x3Cu, "offset renderCalls=%zu",
          offsetof(NxFpsSharedBlock, renderCalls));
    CHECK(offsetof(NxFpsSharedBlock, viewportCalls) == 0x6Cu, "offset viewportCalls=%zu",
          offsetof(NxFpsSharedBlock, viewportCalls));
    CHECK(offsetof(NxFpsSharedBlock, frameNumber) == 0xA5u, "offset frameNumber=%zu",
          offsetof(NxFpsSharedBlock, frameNumber));

    // Проверяем байты MAGIC в памяти: 0x465053 -> little-endian 0x53, 0x50, 0x46, 0x00.
    NxFpsSharedBlock blk;
    memset(&blk, 0xAA, sizeof blk);
    nxfps_block_init(&blk, NXFPS_API_OPENGL);
    const uint8_t *raw = (const uint8_t *)&blk;
    CHECK(raw[0] == 0x53u && raw[1] == 0x50u && raw[2] == 0x46u && raw[3] == 0x00u,
          "байты MAGIC: %02x %02x %02x %02x", raw[0], raw[1], raw[2], raw[3]);
    CHECK(read_magic(&blk) == NXFPS_MAGIC, "MAGIC=%#x", read_magic(&blk));
    CHECK(blk.FPS == 255u, "начальный FPS=%u", blk.FPS);
    CHECK(read_fps_avg(&blk) == 0.0f, "начальный FPSavg=%f", read_fps_avg(&blk));
    CHECK(blk.pluginActive == true, "начальный pluginActive=%d", blk.pluginActive);
    CHECK(blk.API == NXFPS_API_OPENGL, "API=%u", blk.API);
    CHECK(blk.FPSlocked == 0u && blk.patchApplied == 0u, "флаги FPSLocker не обнулены");
}

// 2. Проверка точности на 60 FPS, 30 FPS, heartbeat и длительной паузе.
static void test_fps_tracking(void)
{
    NxFpsSharedBlock blk;
    NxFpsTracker tr;
    nxfps_block_init(&blk, NXFPS_API_OPENGL);
    nxfps_tracker_init(&tr);

    // 60 FPS: 65 кадров с точным шагом 1/60 с (остаток накапливаем точно через i * 1e9 / 60).
    uint64_t t0 = 10000000000ull;  // 10 с
    for (uint64_t i = 0; i <= 65u; i++) {
        uint64_t now = t0 + (i * 1000000000ull) / 60ull;
        // Имитируем проверку живости оверлеем (сброс pluginActive перед кадром)
        if (i == 15u || i == 60u)
            nxfps_block_set_active(&blk, false);
        nxfps_tracker_present(&tr, &blk, now);
        CHECK(blk.pluginActive == true, "pluginActive не восстановился на кадре %llu", (unsigned long long)i);
    }
    float avg60 = read_fps_avg(&blk);
    CHECK(fabsf(avg60 - 60.0f) < 0.05f, "60 FPS: FPSavg=%.4f", avg60);
    CHECK(blk.FPS == 60u, "60 FPS: целый FPS=%u (ожидали 60)", blk.FPS);
    CHECK(read_frame_num(&blk) == 66ull, "frameNumber=%llu", (unsigned long long)read_frame_num(&blk));
    for (size_t k = 0; k < NXFPS_TICKS_LEN; k++) {
        uint32_t tk = read_tick(&blk, k);
        CHECK(tk >= 319999u && tk <= 320001u, "60 FPS: FPSticks[%zu]=%u (ожидали ~320000)", k, tk);
    }

    // Переход на 30 FPS: первые ~0.92 с добивают переходную секунду (5 кадров по 60 + 28 по 30 = 33),
    // затем полная чистая секунда (30 кадров) — итого прогоняем 65 кадров с шагом 1/30 с.
    uint64_t t1 = t0 + (65ull * 1000000000ull) / 60ull;
    for (uint64_t i = 1; i <= 65u; i++) {
        uint64_t now = t1 + (i * 1000000000ull) / 30ull;
        nxfps_tracker_present(&tr, &blk, now);
    }
    float avg30 = read_fps_avg(&blk);
    CHECK(fabsf(avg30 - 30.0f) < 0.05f, "30 FPS: FPSavg=%.4f", avg30);
    CHECK(blk.FPS == 30u, "30 FPS: целый FPS=%u (ожидали 30)", blk.FPS);
    for (size_t k = 0; k < NXFPS_TICKS_LEN; k++) {
        uint32_t tk = read_tick(&blk, k);
        CHECK(tk >= 639999u && tk <= 640001u, "30 FPS: FPSticks[%zu]=%u (ожидали ~640000)", k, tk);
    }

    // Длительная пауза (5 секунд — сон консоли / загрузка уровня): не должна уронить FPSavg после возобновления!
    uint64_t t2 = t1 + (65ull * 1000000000ull) / 30ull + 5000000000ull;
    nxfps_tracker_present(&tr, &blk, t2);
    CHECK(blk.pluginActive == true, "pluginActive после паузы");
    CHECK(tr.ticks_count == 0u, "окно тиков не сбросилось после паузы > 1 с");

    // 10 кадров по 60 FPS после паузы должны сразу дать чистые 60.0 без хвоста 5-секундной задержки.
    for (uint64_t i = 1; i <= 10u; i++) {
        uint64_t now = t2 + (i * 1000000000ull) / 60ull;
        nxfps_tracker_present(&tr, &blk, now);
    }
    float avg_after = read_fps_avg(&blk);
    CHECK(fabsf(avg_after - 60.0f) < 0.05f, "после паузы 60 FPS: FPSavg=%.4f", avg_after);

    // Немонотонное время (dt == 0 и откат) и явный reset при потере фокуса.
    uint64_t t_now = t2 + (10ull * 1000000000ull) / 60ull;
    nxfps_tracker_present(&tr, &blk, t_now);
    nxfps_tracker_present(&tr, &blk, t_now - 1000ull);
    CHECK(fabsf(read_fps_avg(&blk) - 60.0f) < 0.05f, "немонотонное время испортило FPSavg=%.4f", read_fps_avg(&blk));

    nxfps_block_set_active(&blk, false);
    CHECK(blk.pluginActive == false, "сброс pluginActive при паузе");
    nxfps_tracker_reset(&tr);
    CHECK(tr.last_ns == 0 && tr.ticks_count == 0 && tr.last_fps == 255u, "nxfps_tracker_reset");
}

// 3. Поиск существующего блока и размещение в 4 КБ окне SharedMemory.
static void test_shmem_search_and_alloc(void)
{
    uint8_t page[NXFPS_SHMEM_SIZE];
    memset(page, 0, sizeof page);

    // Пустая страница: существующего блока нет, свободный слот находится на NXFPS_FALLBACK_MIN_OFF (0x40).
    CHECK(nxfps_shmem_find(page, sizeof page) == -1, "find на пустой странице");
    ptrdiff_t free_off = nxfps_shmem_find_free(page, sizeof page, NXFPS_FALLBACK_MIN_OFF, sizeof(NxFpsSharedBlock));
    CHECK(free_off == (ptrdiff_t)NXFPS_FALLBACK_MIN_OFF, "свободный слот на пустой странице: %td", free_off);

    // Заполняем первые 0x40 байт (служебные данные SaltyNX) и чужой блок на 0x40..0x8F:
    // свободный слот должен переместиться на 0x90 (выровненный на 4).
    memset(page, 0x11, 0x40u);
    memset(page + 0x40u, 0x22, 0x4Du);  // 0x40 + 0x4D = 0x8D -> выравнивание до 0x90
    free_off = nxfps_shmem_find_free(page, sizeof page, NXFPS_FALLBACK_MIN_OFF, sizeof(NxFpsSharedBlock));
    CHECK(free_off == 0x90, "свободный слот после чужого блока: %td (ожидали 0x90)", free_off);

    // Инициализируем наш блок по найденному смещению и проверяем, что nxfps_shmem_find его находит.
    NxFpsSharedBlock *blk = (NxFpsSharedBlock *)(page + free_off);
    nxfps_block_init(blk, NXFPS_API_OPENGL);
    CHECK(nxfps_shmem_find(page, sizeof page) == 0x90, "find после init: %td", nxfps_shmem_find(page, sizeof page));

    // Ложный MAGIC у самого конца страницы (не влезает NxFpsSharedBlock) должен игнорироваться.
    memset(page, 0, sizeof page);
    uint32_t magic = NXFPS_MAGIC;
    memcpy(page + NXFPS_SHMEM_SIZE - 16u, &magic, sizeof magic);
    CHECK(nxfps_shmem_find(page, sizeof page) == -1, "find должен игнорировать блок, выходящий за 4 КБ");

    // Переполненная страница: нет свободного места.
    memset(page, 0xFF, sizeof page);
    CHECK(nxfps_shmem_find_free(page, sizeof page, NXFPS_FALLBACK_MIN_OFF, sizeof(NxFpsSharedBlock)) == -1,
          "find_free на занятой странице должен вернуть -1");
}

// 4. Проверка CMIF/HIPC-маршалера для команд SaltySD (7, 6, 0) и разбора ответов.
static void test_cmif_wire_format(void)
{
    uint32_t tls[64];

    // Команда 7 (GetSharedMemoryHandle): send_pid=true, 0 аргументов.
    nxfps_cmif_build_req(tls, NXFPS_SALTYSD_CMD_GET_SHMEM, true, NULL, 0);
    CHECK(tls[0] == 4u, "cmd7 h0=%#x", tls[0]);
    CHECK(tls[1] == (0x80000000u | 8u), "cmd7 h1=%#x", tls[1]);
    CHECK(tls[2] == 1u, "cmd7 special=%#x", tls[2]);
    CHECK(tls[8] == NXFPS_CMIF_IN_MAGIC && tls[9] == 0u && tls[10] == 7u && tls[11] == 0u,
          "cmd7 CMIF in-header: %#x %#x %#x %#x", tls[8], tls[9], tls[10], tls[11]);

    // Команда 6 (CheckIfSharedMemoryAvailable): send_pid=false, аргумент u64 size = 176.
    uint64_t sz = 176ull;
    nxfps_cmif_build_req(tls, NXFPS_SALTYSD_CMD_CHECK_SHMEM, false, &sz, sizeof sz);
    CHECK(tls[0] == 4u, "cmd6 h0=%#x", tls[0]);
    CHECK(tls[1] == 10u, "cmd6 h1=%#x", tls[1]);
    CHECK(tls[4] == NXFPS_CMIF_IN_MAGIC && tls[5] == 0u && tls[6] == 6u && tls[7] == 0u, "cmd6 CMIF in-header");
    CHECK(tls[8] == 176u && tls[9] == 0u, "cmd6 arg size=%u:%u", tls[8], tls[9]);

    // Команда 0 (Term): send_pid=false, 0 аргументов.
    nxfps_cmif_build_req(tls, NXFPS_SALTYSD_CMD_TERM, false, NULL, 0);
    CHECK(tls[0] == 4u && tls[1] == 8u, "cmd0 header: %#x %#x", tls[0], tls[1]);
    CHECK(tls[4] == NXFPS_CMIF_IN_MAGIC && tls[6] == 0u, "cmd0 CMIF");

    // Имитация ответа cmd 7 с copy_handle = 0x12345.
    memset(tls, 0, sizeof tls);
    tls[0] = 0u;
    tls[1] = 0x80000000u | 8u;  // has_special=1, raw_words=8 (pos=4, aligned=4, data_end=12)
    tls[2] = (1u << 1);         // num_copy_handles=1
    tls[3] = 0x00012345u;       // copy_handle[0]
    tls[4] = NXFPS_CMIF_OUT_MAGIC;
    tls[5] = 0u;
    tls[6] = 0u;  // Result = OK
    tls[7] = 0u;
    uint32_t res = 1u, h = 0u;
    CHECK(nxfps_cmif_parse_resp(tls, &res, &h, NULL, 0) == 0, "parse copy_handle");
    CHECK(res == 0u && h == 0x00012345u, "copy_handle res=%#x h=%#x", res, h);

    // Имитация ответа cmd 7 с move_handle = 0x54321.
    memset(tls, 0, sizeof tls);
    tls[0] = 0u;
    tls[1] = 0x80000000u | 8u;
    tls[2] = (1u << 5);    // num_move_handles=1
    tls[3] = 0x00054321u;  // move_handle[0]
    tls[4] = NXFPS_CMIF_OUT_MAGIC;
    tls[6] = 0u;
    res = 1u;
    h = 0u;
    CHECK(nxfps_cmif_parse_resp(tls, &res, &h, NULL, 0) == 0, "parse move_handle");
    CHECK(res == 0u && h == 0x00054321u, "move_handle res=%#x h=%#x", res, h);

    // Имитация ответа cmd 6 с возвращаемым смещением offset = 0x120.
    memset(tls, 0, sizeof tls);
    tls[0] = 0u;
    tls[1] = 10u;  // pos=2, pre_pad=2 -> aligned=4, data_end=12, out_data на tls[8]
    tls[4] = NXFPS_CMIF_OUT_MAGIC;
    tls[6] = 0u;
    tls[8] = 0x120u;
    uint32_t off32 = 0u;
    CHECK(nxfps_cmif_parse_resp(tls, &res, NULL, &off32, sizeof off32) == 0, "parse cmd6 offset");
    CHECK(res == 0u && off32 == 0x120u, "cmd6 res=%#x off=%#x", res, off32);

    // Неверная сигнатура ответа должна отвергаться.
    tls[4] = 0xDEADBEEFu;
    CHECK(nxfps_cmif_parse_resp(tls, &res, NULL, &off32, sizeof off32) == -1, "parse плохой SFCO должен вернуть -1");
}

int main(void)
{
    test_layout();
    test_fps_tracking();
    test_shmem_search_and_alloc();
    test_cmif_wire_format();
    printf("nxfps_test: %d failed\n", g_fails);
    return g_fails != 0;
}
