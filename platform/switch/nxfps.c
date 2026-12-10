// Отдача FPS и времён кадра в SharedMemory SaltyNX / NX-FPS для Status Monitor Overlay (Nintendo Switch).
// Реализовано с нуля по бинарной спецификации протокола SaltyNX / NX-FPS и Horizon OS CMIF/HIPC.
#include "platform/switch/nxfps.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#ifdef __SWITCH__
#include <switch.h>

#include "runtime/rt.h"
#endif

// ---------------------------------------------------------------- кроссплатформенное ядро

void nxfps_tracker_init(NxFpsTracker *tr)
{
    if (!tr)
        return;
    memset(tr, 0, sizeof *tr);
    tr->last_fps = 255u;
}

void nxfps_tracker_reset(NxFpsTracker *tr)
{
    if (!tr)
        return;
    uint64_t saved_frame = tr->frame_num;
    memset(tr, 0, sizeof *tr);
    tr->frame_num = saved_frame;
    tr->last_fps = 255u;
}

void nxfps_block_init(NxFpsSharedBlock *block, uint8_t api)
{
    if (!block)
        return;
    memset(block, 0, sizeof *block);
    block->FPS = 255u;
    float zero_fps = 0.0f;
    memcpy(&block->FPSavg, &zero_fps, sizeof zero_fps);
    block->API = api;
    __atomic_store_n(&block->pluginActive, true, __ATOMIC_RELAXED);
    // Сначала все поля блока видны другому ядру, и только затем публикуем MAGIC.
    atomic_thread_fence(memory_order_release);
    uint32_t magic = NXFPS_MAGIC;
    memcpy(&block->MAGIC, &magic, sizeof magic);
    atomic_thread_fence(memory_order_release);
}

void nxfps_block_set_active(NxFpsSharedBlock *block, bool active)
{
    if (!block)
        return;
    __atomic_store_n(&block->pluginActive, active, __ATOMIC_RELEASE);
}

// Перевод длительности кадра из наносекунд в тики аппаратного счётчика Switch (19.2 МГц) с округлением.
// При dt_ns <= NXFPS_MAX_FRAME_DT_NS (10^9) произведение <= 1.92e16 < UINT64_MAX (1.84e19), переполнения нет.
static uint32_t ns_to_switch_ticks(uint64_t dt_ns)
{
    uint64_t ticks = (dt_ns * NXFPS_TICK_FREQ + 500000000ull) / 1000000000ull;
    if (ticks < 1u)
        ticks = 1u;
    if (ticks > UINT32_MAX)
        ticks = UINT32_MAX;
    return (uint32_t)ticks;
}

void nxfps_tracker_present(NxFpsTracker *tr, NxFpsSharedBlock *block, uint64_t now_ns)
{
    if (!tr || !block)
        return;

    tr->frame_num++;
    memcpy(&block->frameNumber, &tr->frame_num, sizeof tr->frame_num);
    __atomic_store_n(&block->pluginActive, true, __ATOMIC_RELEASE);

    if (tr->last_ns == 0) {
        tr->last_ns = now_ns;
        tr->sec_start_ns = now_ns;
        tr->sec_frames = 0;
        return;
    }

    if (now_ns <= tr->last_ns)
        return;

    uint64_t dt_ns = now_ns - tr->last_ns;
    tr->last_ns = now_ns;

    // Длительная пауза / загрузка уровня / сон консоли (> 1 с): не вносим выброс в скользящее окно.
    if (dt_ns > NXFPS_MAX_FRAME_DT_NS) {
        tr->ticks_count = 0;
        tr->ticks_sum = 0;
        memset(tr->ticks_ring, 0, sizeof tr->ticks_ring);
        tr->sec_start_ns = now_ns;
        tr->sec_frames = 0;
        return;
    }

    uint32_t ticks = ns_to_switch_ticks(dt_ns);

    // Держим FPSticks[10] в хронологическом порядке (от более старого к самому свежему, 40 байт).
    if (tr->ticks_count < NXFPS_TICKS_LEN) {
        tr->ticks_ring[tr->ticks_count++] = ticks;
        tr->ticks_sum += ticks;
    } else {
        tr->ticks_sum -= tr->ticks_ring[0];
        memmove(&tr->ticks_ring[0], &tr->ticks_ring[1], (NXFPS_TICKS_LEN - 1u) * sizeof(uint32_t));
        tr->ticks_ring[NXFPS_TICKS_LEN - 1u] = ticks;
        tr->ticks_sum += ticks;
    }

    float fps_avg = 0.0f;
    if (tr->ticks_sum > 0 && tr->ticks_count > 0)
        fps_avg = (float)((double)tr->ticks_count * (double)NXFPS_TICK_FREQ / (double)tr->ticks_sum);

    tr->sec_frames++;
    uint64_t sec_elapsed = now_ns - tr->sec_start_ns;
    if (sec_elapsed >= 1000000000ull) {
        if (sec_elapsed < 2000000000ull) {
            uint32_t f = tr->sec_frames;
            tr->last_fps = (uint8_t)(f > 255u ? 255u : f);
            tr->sec_start_ns += 1000000000ull;
            // Если набежал заметный сдвиг, выравниваем эпоху на текущее время.
            if (now_ns - tr->sec_start_ns >= 1000000000ull)
                tr->sec_start_ns = now_ns;
        } else {
            uint32_t approx = (uint32_t)(fps_avg + 0.5f);
            tr->last_fps = (uint8_t)(approx > 255u ? 255u : approx);
            tr->sec_start_ns = now_ns;
        }
        tr->sec_frames = 0;
    }

    uint8_t out_fps = tr->last_fps;
    if (out_fps == 255u && fps_avg > 0.0f) {
        // До завершения первой полной секунды отдаём округлённое среднее, чтобы оверлей сразу показывал FPS.
        uint32_t approx = (uint32_t)(fps_avg + 0.5f);
        if (approx < 1u)
            approx = 1u;
        if (approx > 254u)
            approx = 254u;
        out_fps = (uint8_t)approx;
    }

    memcpy(&block->FPSavg, &fps_avg, sizeof fps_avg);
    memcpy(block->FPSticks, tr->ticks_ring, sizeof tr->ticks_ring);
    __atomic_store_n(&block->FPS, out_fps, __ATOMIC_RELEASE);
    __atomic_store_n(&block->pluginActive, true, __ATOMIC_RELEASE);
}

ptrdiff_t nxfps_shmem_find(const void *base, size_t shmem_size)
{
    if (!base || shmem_size < sizeof(NxFpsSharedBlock))
        return -1;
    const uint8_t *p = (const uint8_t *)base;
    size_t limit = shmem_size - sizeof(NxFpsSharedBlock);
    for (size_t off = 0; off <= limit; off += 4u) {
        uint32_t magic = 0;
        memcpy(&magic, p + off, sizeof magic);
        if (magic == NXFPS_MAGIC)
            return (ptrdiff_t)off;
    }
    return -1;
}

ptrdiff_t nxfps_shmem_find_free(const void *base, size_t shmem_size, size_t min_offset, size_t block_size)
{
    if (!base || block_size == 0 || block_size > shmem_size)
        return -1;
    size_t start = (min_offset + 3u) & ~(size_t)3u;
    if (start > shmem_size - block_size)
        return -1;
    const uint8_t *p = (const uint8_t *)base;
    size_t limit = shmem_size - block_size;
    for (size_t off = start; off <= limit; off += 4u) {
        bool zero = true;
        for (size_t i = 0; i < block_size; i++) {
            if (p[off + i] != 0) {
                zero = false;
                // Перепрыгиваем сразу за занятый байт, выровнявшись на 4.
                off = ((off + i + 1u + 3u) & ~(size_t)3u);
                if (off >= 4u)
                    off -= 4u;
                break;
            }
        }
        if (zero)
            return (ptrdiff_t)off;
    }
    return -1;
}

// ---------------------------------------------------------------- маршалер CMIF/HIPC (Horizon OS)

#define NXFPS_TLS_WORDS 64u  // 256 байт буфера IPC в TLS потока Horizon OS

void nxfps_cmif_build_req(uint32_t *tls_words, uint32_t cmd_id, bool send_pid, const void *args, size_t args_size)
{
    if (!tls_words)
        return;
    // Защита от переполнения TLS-буфера при некорректном вызове.
    if (args_size > 128u)
        args_size = 128u;
    memset(tls_words, 0, 32u * sizeof(uint32_t));

    size_t pos = 2u;
    if (send_pid) {
        tls_words[pos++] = 1u;  // HipcSpecialHeader: send_pid = 1, copy = 0, move = 0
        pos += 2u;              // 8 байт под PID, заполняется ядром Horizon OS
    }

    size_t pre_pad = (4u - (pos & 3u)) & 3u;
    size_t aligned = pos + pre_pad;
    size_t args_words = (args_size + 3u) / 4u;
    // По спецификации CMIF (libnx): raw_data_words включает 4 слова выравнивания (pre_pad + post_pad == 4).
    size_t raw_words = 4u + args_words + 4u;

    tls_words[0] = 4u;  // CmifCommandType_Request, без дескрипторов X/A/B/W
    tls_words[1] = (uint32_t)(raw_words & 0x3FFu) | (send_pid ? (1u << 31) : 0u);

    tls_words[aligned + 0u] = NXFPS_CMIF_IN_MAGIC;  // "SFCI"
    tls_words[aligned + 1u] = 0u;                   // version
    tls_words[aligned + 2u] = cmd_id;               // command_id
    tls_words[aligned + 3u] = 0u;                   // token

    if (args && args_size > 0)
        memcpy(&tls_words[aligned + 4u], args, args_size);
}

int nxfps_cmif_parse_resp(const uint32_t *tls_words, uint32_t *out_result, uint32_t *out_handle, void *out_data,
                          size_t out_data_size)
{
    if (!tls_words)
        return -1;

    uint32_t h0 = tls_words[0];
    uint32_t h1 = tls_words[1];
    uint32_t num_x = (h0 >> 16) & 0xFu;
    uint32_t num_a = (h0 >> 20) & 0xFu;
    uint32_t num_b = (h0 >> 24) & 0xFu;
    uint32_t num_w = (h0 >> 28) & 0xFu;
    uint32_t raw_words = h1 & 0x3FFu;
    uint32_t has_special = (h1 >> 31) & 1u;

    size_t pos = 2u;
    uint32_t handle = 0u;
    if (has_special) {
        if (pos >= NXFPS_TLS_WORDS)
            return -1;
        uint32_t sh = tls_words[pos++];
        uint32_t has_pid = sh & 1u;
        uint32_t num_copy = (sh >> 1) & 0xFu;
        uint32_t num_move = (sh >> 5) & 0xFu;
        if (has_pid)
            pos += 2u;
        if (pos > NXFPS_TLS_WORDS || (size_t)num_copy + (size_t)num_move > NXFPS_TLS_WORDS - pos)
            return -1;
        if (num_copy > 0)
            handle = tls_words[pos];
        pos += num_copy;
        if (num_copy == 0 && num_move > 0)
            handle = tls_words[pos];
        pos += num_move;
    }

    size_t desc_words = (size_t)num_x * 2u + ((size_t)num_a + (size_t)num_b + (size_t)num_w) * 3u;
    if (desc_words > NXFPS_TLS_WORDS - pos)
        return -1;
    pos += desc_words;

    if (raw_words > NXFPS_TLS_WORDS - pos)
        return -1;
    size_t data_end = pos + raw_words;
    size_t aligned = (pos + 3u) & ~(size_t)3u;
    if (aligned + 4u > data_end)
        return -1;

    if (tls_words[aligned + 0u] != NXFPS_CMIF_OUT_MAGIC)
        return -1;

    if (out_result)
        *out_result = tls_words[aligned + 2u];
    if (out_handle)
        *out_handle = handle;

    if (out_data && out_data_size > 0) {
        size_t avail_bytes = (data_end - (aligned + 4u)) * sizeof(uint32_t);
        if (avail_bytes < out_data_size)
            return -1;
        memcpy(out_data, &tls_words[aligned + 4u], out_data_size);
    }
    return 0;
}

// ---------------------------------------------------------------- интеграция с SaltyNX на Nintendo Switch

#ifdef __SWITCH__

// Состояние подсистемы:
//   0 — не инициализирована; 2 — выполняется однократное подключение;
//   1 — активна (g_block валиден); -1 — отключена (нет SaltyNX, ошибка или вызван nxfps_exit).
static _Atomic int g_state;
static _Atomic int g_paused;
static _Atomic int g_need_reset;
static _Atomic int g_in_present;

static SharedMemory g_shmem;
static NxFpsSharedBlock *g_block;
static NxFpsTracker g_tracker;

static Result saltysd_get_shmem_handle(Handle port, Handle *out_handle)
{
    uint32_t *tls = (uint32_t *)armGetTls();
    nxfps_cmif_build_req(tls, NXFPS_SALTYSD_CMD_GET_SHMEM, true, NULL, 0);
    Result rc = svcSendSyncRequest(port);
    if (R_FAILED(rc))
        return rc;
    uint32_t srv_rc = 0;
    uint32_t h = INVALID_HANDLE;
    if (nxfps_cmif_parse_resp(tls, &srv_rc, &h, NULL, 0) != 0)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (R_FAILED((Result)srv_rc))
        return (Result)srv_rc;
    if (h == INVALID_HANDLE)
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    *out_handle = (Handle)h;
    return 0;
}

static Result saltysd_reserve_shmem(Handle port, uint64_t req_size, ptrdiff_t *out_offset)
{
    uint32_t *tls = (uint32_t *)armGetTls();
    nxfps_cmif_build_req(tls, NXFPS_SALTYSD_CMD_CHECK_SHMEM, false, &req_size, sizeof req_size);
    Result rc = svcSendSyncRequest(port);
    if (R_FAILED(rc))
        return rc;
    uint32_t srv_rc = 0;
    uint32_t off32 = 0;
    if (nxfps_cmif_parse_resp(tls, &srv_rc, NULL, &off32, sizeof off32) != 0)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (R_FAILED((Result)srv_rc))
        return (Result)srv_rc;
    *out_offset = (ptrdiff_t)off32;
    return 0;
}

static void saltysd_term_and_close(Handle port)
{
    if (port == INVALID_HANDLE)
        return;
    // Порт "SaltySD" принимает одно активное соединение одновременно: корректно закрываем сессию (команда 0),
    // чтобы Status Monitor Overlay мог свободно подключаться после нас.
    uint32_t *tls = (uint32_t *)armGetTls();
    nxfps_cmif_build_req(tls, NXFPS_SALTYSD_CMD_TERM, false, NULL, 0);
    (void)svcSendSyncRequest(port);
    svcCloseHandle(port);
}

static void nxfps_lazy_init(void)
{
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&g_state, &expected, 2, memory_order_acq_rel, memory_order_acquire))
        return;

    Handle port = INVALID_HANDLE;
    // Одиночная неблокирующая попытка без повторов: если SaltyNX не установлен, уходим мгновенно.
    Result rc = svcConnectToNamedPort(&port, "SaltySD");
    if (R_FAILED(rc)) {
        fprintf(stderr, "[nxfps] SaltySD недоступен (%#x), телеметрия отключена\n", rc);
        atomic_store_explicit(&g_state, -1, memory_order_release);
        return;
    }

    Handle shmem_h = INVALID_HANDLE;
    rc = saltysd_get_shmem_handle(port, &shmem_h);
    if (R_FAILED(rc)) {
        fprintf(stderr, "[nxfps] не удалось получить SharedMemory SaltySD (%#x)\n", rc);
        saltysd_term_and_close(port);
        atomic_store_explicit(&g_state, -1, memory_order_release);
        return;
    }

    shmemLoadRemote(&g_shmem, shmem_h, NXFPS_SHMEM_SIZE, Perm_Rw);
    rc = shmemMap(&g_shmem);
    if (R_FAILED(rc) || !shmemGetAddr(&g_shmem)) {
        fprintf(stderr, "[nxfps] shmemMap не удался (%#x)\n", rc);
        shmemClose(&g_shmem);
        saltysd_term_and_close(port);
        atomic_store_explicit(&g_state, -1, memory_order_release);
        return;
    }

    void *base = shmemGetAddr(&g_shmem);
    const char *src = "переиспользован";
    ptrdiff_t off = nxfps_shmem_find(base, NXFPS_SHMEM_SIZE);

    if (off < 0) {
        // Сначала пробуем штатную резервацию через SaltySD (выравнивание размера на 4 байта).
        ptrdiff_t res_off = -1;
        uint64_t aligned_sz = (uint64_t)((sizeof(NxFpsSharedBlock) + 3u) & ~(size_t)3u);
        if (R_SUCCEEDED(saltysd_reserve_shmem(port, aligned_sz, &res_off)) && res_off >= 0 &&
            (res_off & 3) == 0 && (size_t)res_off + sizeof(NxFpsSharedBlock) <= NXFPS_SHMEM_SIZE) {
            off = res_off;
            src = "выделен SaltySD";
        } else {
            // Резервный вариант (например, если в SaltyNX 2.0+ команда 6 ограничена для hbloader):
            // ищем полностью нулевой 4-байтно-выровненный слот вдали от начала страницы.
            off = nxfps_shmem_find_free(base, NXFPS_SHMEM_SIZE, NXFPS_FALLBACK_MIN_OFF, sizeof(NxFpsSharedBlock));
            src = "свободный слот";
        }
    }

    // Всегда освобождаем IPC-порт сразу после получения и размещения блока — дальше 0 IPC.
    saltysd_term_and_close(port);

    if (off < 0 || (size_t)off + sizeof(NxFpsSharedBlock) > NXFPS_SHMEM_SIZE) {
        fprintf(stderr, "[nxfps] нет места в 4 КБ SharedMemory SaltySD\n");
        shmemClose(&g_shmem);
        atomic_store_explicit(&g_state, -1, memory_order_release);
        return;
    }

    NxFpsSharedBlock *blk = (NxFpsSharedBlock *)((uint8_t *)base + off);
    nxfps_block_init(blk, NXFPS_API_OPENGL);
    nxfps_tracker_init(&g_tracker);
    g_block = blk;

    fprintf(stderr, "[nxfps] SaltyNX SharedMemory подключена (смещение +%td, %s)\n", off, src);
    atomic_store_explicit(&g_state, 1, memory_order_release);
}

void nxfps_on_present(void)
{
    int st = atomic_load_explicit(&g_state, memory_order_acquire);
    if (__builtin_expect(st != 1, 0)) {
        if (st == 0) {
            nxfps_lazy_init();
            st = atomic_load_explicit(&g_state, memory_order_acquire);
        }
        if (st != 1)
            return;
    }

    if (atomic_load_explicit(&g_paused, memory_order_acquire))
        return;

    // Защита от гонки с nxfps_exit() без мьютексов и системных вызовов на горячем пути (счётчик активных читателей).
    atomic_fetch_add_explicit(&g_in_present, 1, memory_order_seq_cst);
    if (atomic_load_explicit(&g_state, memory_order_seq_cst) == 1 && g_block) {
        if (atomic_exchange_explicit(&g_need_reset, 0, memory_order_acq_rel))
            nxfps_tracker_reset(&g_tracker);
        nxfps_tracker_present(&g_tracker, g_block, rt_ticks_ns());
    }
    atomic_fetch_sub_explicit(&g_in_present, 1, memory_order_release);
}

void nxfps_pause(int paused)
{
    if (paused) {
        atomic_store_explicit(&g_paused, 1, memory_order_release);
        atomic_store_explicit(&g_need_reset, 1, memory_order_release);
        atomic_fetch_add_explicit(&g_in_present, 1, memory_order_seq_cst);
        if (atomic_load_explicit(&g_state, memory_order_seq_cst) == 1 && g_block)
            nxfps_block_set_active(g_block, false);
        atomic_fetch_sub_explicit(&g_in_present, 1, memory_order_release);
    } else {
        atomic_store_explicit(&g_need_reset, 1, memory_order_release);
        atomic_store_explicit(&g_paused, 0, memory_order_release);
    }
}

void nxfps_exit(void)
{
    for (;;) {
        int st = atomic_load_explicit(&g_state, memory_order_acquire);
        if (st == -1)
            return;
        if (st == 2)
            continue;  // дожидаемся завершения однократного nxfps_lazy_init()
        if (atomic_compare_exchange_strong_explicit(&g_state, &st, -1, memory_order_seq_cst, memory_order_acquire)) {
            if (st != 1)
                return;
            break;
        }
    }

    // Дождаться окончания короткой записи в g_block из потока рендера (если он ещё не остановлен).
    while (atomic_load_explicit(&g_in_present, memory_order_seq_cst)) {
    }

    if (g_block) {
        nxfps_block_set_active(g_block, false);
        g_block = NULL;
    }
    shmemClose(&g_shmem);
}

#endif
