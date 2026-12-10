// HLE binkw32 (RAD Bink 1.x): ролики (Movies/*.bik) и звук в формате Bink внутри пакетов (диалоги — Engine
// перегоняет их в WAV через BinkGetTrackData). Контейнер разбирается полностью: кадры, частота, дорожки,
// размеры PCM каждого кадра (первый dword аудиопакета). Файловые ролики читаются потоково (в памяти только
// заголовок, таблица смещений и переиспользуемый буфер одного кадра); BINKFROMMEMORY держит копию буфера.
// Декодирование звука — bink_audio.c (если нет — тишина той же длины; у звуков в пакетах весь PCM — в кадре 0,
// у роликов — покадрово, декодированное совпадает с заявленным до последнего кадра, где хвост блока лишний).
// Видео — bink_video.c (libavcodec): BinkDoFrame декодирует текущий кадр (пропущенные — догоняются от ключевого),
// BinkCopyToBuffer переводит его в формат поверхности; время и номера кадров — как у SDK.
// Структуры SDK в гостевой памяти: BINK (Width, Height, Frames, FrameNum (с 1), LastFrameNum, FrameRate,
// FrameRateDiv, ...), BINKTRACK (Frequency, Bits, Channels, MaxSize, bink, ...), BINKSUMMARY.
#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "runtime/heap.h"
#include "runtime/hle/bink.h"
#include "runtime/hle/d3d8.h"
#include "runtime/hle/hle.h"
#include "runtime/hle/vfs.h"
#include "runtime/rt.h"

#define BINKFROMMEMORY 0x04000000u
#define MAX_BINK 64
#define MAX_BINK_MEM (256u << 20)
#define MAX_BINK_DIM 16384u

typedef struct {
    u32 obj;               // гостевой BINK
    u8 *data;              // копия данных (только для BINKFROMMEMORY)
    FILE *fp;              // открытый файл (потоковый режим, иначе NULL)
    u8 *frame_buf;         // переиспользуемый буфер одного кадра (растёт до max_frame_size)
    u32 frame_cap;         // выделенная ёмкость frame_buf
    u32 frame_loaded;      // индекс кадра в frame_buf (~0u — нет)
    u32 frame_len;         // длина кадра в frame_buf
    u32 size;              // полный размер файла/буфера
    u32 sig;               // первые 4 байта ("BIKi")
    u32 video_flags;       // dword заголовка по смещению 36
    u32 frames, w, h, fps, fpsdiv, ntracks;
    u32 rate[4], flags[4], maxsize[4];
    u32 *offs;             // frames + 1 смещений
    u8 *key;               // ключевые кадры (бит 0 смещения)
    u32 frame;             // текущий, с 0
    u32 tracks[4];         // гостевые BINKTRACK
    bink_audio *dec[4];
    u32 dec_next[4];       // кадр, который декодер ждёт следующим (иначе — сброс хвоста перекрытия)
    bink_video *vid;
    u32 vid_frame;         // последний декодированный кадр видео (~0u — нет)
    int movie;             // ролик из файла (Movies/*.bik), не звук в пакете
    u32 do_frame;          // кадр последнего BinkDoFrame (~0u — не было)
    u64 tick_ns;           // последний вызов игры по этому ролику (кадр, звук, копия)
    u64 stats_ns, copy_ns; // статистика (movie_stats): начало отрезка, время перевода кадров
    u32 copy_n;
    int is_video_file;     // 1 — открыт файловый видеоролик (не BINKFROMMEMORY и w/h > 0)
} bink;

static bink *g_bink[MAX_BINK];
static _Atomic int g_video_active;

int bink_is_playing(void) { return atomic_load_explicit(&g_video_active, memory_order_relaxed) > 0; }

static bink *by_obj(u32 obj)
{
    if (!obj)
        return NULL;
    for (int i = 0; i < MAX_BINK; i++)
        if (g_bink[i] && g_bink[i]->obj == obj)
            return g_bink[i];
    return NULL;
}

static bink *by_track(u32 tr, int *index)
{
    if (!tr)
        return NULL;
    for (int i = 0; i < MAX_BINK; i++)
        for (int t = 0; g_bink[i] && t < 4; t++)
            if (g_bink[i]->tracks[t] == tr) {
                *index = t;
                return g_bink[i];
            }
    return NULL;
}

static u32 le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

static void sync_obj(bink *b)
{
    wr32(g_mem, b->obj + 12, b->frame + 1);  // FrameNum
}

static void bink_destroy(bink *b)
{
    if (!b)
        return;
    if (b->is_video_file) {
        b->is_video_file = 0;
        atomic_fetch_sub_explicit(&g_video_active, 1, memory_order_relaxed);
    }
    for (int t = 0; t < 4; t++) {
        if (b->tracks[t])
            heap_free(heap_process(), b->tracks[t]);
        bink_audio_free(b->dec[t]);
    }
    if (b->obj)
        heap_free(heap_process(), b->obj);
    bink_video_free(b->vid);
    if (b->fp)
        fclose(b->fp);
    free(b->frame_buf);
    free(b->key);
    free(b->offs);
    free(b->data);
    free(b);
}

// Разбор заголовка (44 байта), метаданных дорожек и таблицы смещений кадров.
// Источник — либо буфер в памяти (d != NULL, fp == NULL), либо поток FILE* (fp != NULL, позиция 44).
// При ошибке закрывает fp и освобождает d, если bink не создан.
static bink *parse(const u8 hdr[44], u8 *d, FILE *fp, u32 size)
{
    if (size < 44 || memcmp(hdr, "BIK", 3) != 0)
        return NULL;
    u32 frames = le32(hdr + 8);
    u32 ntracks = le32(hdr + 40);
    if (ntracks > 4 || frames == 0)
        return NULL;
    u64 tracks_bytes = (u64)ntracks * 12ull;
    u64 offs_bytes = ((u64)frames + 1ull) * 4ull;
    u64 hdr_total = 44ull + tracks_bytes + offs_bytes;
    if (hdr_total > (u64)size)
        return NULL;

    bink *b = calloc(1, sizeof *b);
    if (!b)
        return NULL;
    b->data = d;
    b->fp = fp;
    b->frame_loaded = ~0u;
    b->vid_frame = ~0u;
    b->size = size;
    b->sig = le32(hdr);
    b->frames = frames;
    b->w = le32(hdr + 20);
    b->h = le32(hdr + 24);
    b->fps = le32(hdr + 28);
    b->fpsdiv = le32(hdr + 32);
    b->video_flags = le32(hdr + 36);
    b->ntracks = ntracks;
    if (!b->fpsdiv)
        b->fpsdiv = 1;

    u8 tbuf[48];
    const u8 *tp = NULL;
    if (tracks_bytes > 0) {
        if (d) {
            tp = d + 44;
        } else {
            if (fread(tbuf, 1, (size_t)tracks_bytes, fp) != (size_t)tracks_bytes)
                goto fail;
            tp = tbuf;
        }
        u32 o = 0;
        for (u32 t = 0; t < ntracks; t++, o += 4)
            b->maxsize[t] = le32(tp + o);
        for (u32 t = 0; t < ntracks; t++, o += 4) {
            b->rate[t] = (u32)tp[o] | (u32)tp[o + 1] << 8;
            b->flags[t] = (u32)tp[o + 2] | (u32)tp[o + 3] << 8;
        }
    }

    b->offs = malloc((size_t)offs_bytes);
    b->key = malloc((size_t)frames + 1u);
    if (!b->offs || !b->key)
        goto fail;

    if (d) {
        const u8 *op = d + 44u + (u32)tracks_bytes;
        for (u32 i = 0; i <= frames; i++) {
            u32 raw = le32(op + (size_t)i * 4u);
            b->offs[i] = raw & ~1u;
            b->key[i] = (u8)(raw & 1u);
        }
    } else {
        // читаем таблицу смещений прямо в b->offs и переводим из LE на месте
        u8 *raw_buf = (u8 *)b->offs;
        if (fread(raw_buf, 1, (size_t)offs_bytes, fp) != (size_t)offs_bytes)
            goto fail;
        for (u32 i = 0; i <= frames; i++) {
            u32 raw = le32(raw_buf + (size_t)i * 4u);
            b->offs[i] = raw & ~1u;
            b->key[i] = (u8)(raw & 1u);
        }
    }
    b->key[0] = 1;

    // проверяем границы и монотонность смещений кадров
    if (b->offs[0] < (u32)hdr_total || b->offs[0] > size)
        goto fail;
    for (u32 i = 1; i <= frames; i++) {
        if (b->offs[i] < b->offs[i - 1] || b->offs[i] > size)
            goto fail;
    }
    return b;

fail:
    // d и fp освободит вызывающий при возврате NULL
    b->data = NULL;
    b->fp = NULL;
    bink_destroy(b);
    return NULL;
}

// Указатель на сырые байты кадра f и его длина (*out_len). В потоковом режиме читает кадр в frame_buf.
static const u8 *frame_data(bink *b, u32 f, u32 *out_len)
{
    if (!b || f >= b->frames)
        return NULL;
    u32 start = b->offs[f], end = b->offs[f + 1];
    if (start > end || end > b->size)
        return NULL;
    u32 len = end - start;
    if (b->data) {
        *out_len = len;
        return b->data + start;
    }
    if (!b->fp)
        return NULL;
    if (b->frame_loaded == f) {
        *out_len = b->frame_len;
        return b->frame_buf ? b->frame_buf : (const u8 *)"";
    }
    if (len > b->frame_cap) {
        u8 *nb = realloc(b->frame_buf, len);
        if (!nb)
            return NULL;
        b->frame_buf = nb;
        b->frame_cap = len;
    }
    if (len > 0) {
        if (fseek(b->fp, (long)start, SEEK_SET) != 0 || fread(b->frame_buf, 1, len, b->fp) != len) {
            b->frame_loaded = ~0u;
            b->frame_len = 0;
            return NULL;
        }
    }
    b->frame_loaded = f;
    b->frame_len = len;
    *out_len = len;
    return b->frame_buf ? b->frame_buf : (const u8 *)"";
}

// Аудиопакет дорожки t в кадре f: указатель и размер (NULL — нет)
static const u8 *audio_packet(bink *b, u32 f, u32 t, u32 *len)
{
    if (!b || t >= b->ntracks)
        return NULL;
    u32 flen;
    const u8 *fd = frame_data(b, f, &flen);
    if (!fd)
        return NULL;
    u32 off = 0;
    for (u32 i = 0; i < b->ntracks; i++) {
        if (flen - off < 4u)
            return NULL;
        u32 n = le32(fd + off);
        off += 4u;
        if (n > flen - off)
            return NULL;
        if (i == t) {
            *len = n;
            return fd + off;
        }
        off += n;
    }
    return NULL;
}

// Видеопакет кадра f: всё после аудиопакетов дорожек
static const u8 *video_packet(bink *b, u32 f, u32 *len)
{
    if (!b)
        return NULL;
    u32 flen;
    const u8 *fd = frame_data(b, f, &flen);
    if (!fd)
        return NULL;
    u32 off = 0;
    for (u32 i = 0; i < b->ntracks; i++) {
        if (flen - off < 4u)
            return NULL;
        u32 n = le32(fd + off);
        off += 4u;
        if (n > flen - off)
            return NULL;
        off += n;
    }
    *len = flen - off;
    return fd + off;
}

// Наибольший заявленный размер PCM дорожки t по всем кадрам (для потокового файла читает только заголовки аудио)
static u32 scan_track_maxsize(bink *b, u32 t)
{
    u32 mx = b->maxsize[t];
    if (b->data) {
        for (u32 f = 0; f < b->frames; f++) {
            u32 n;
            const u8 *p = audio_packet(b, f, t, &n);
            if (p && n >= 4 && le32(p) > mx)
                mx = le32(p);
        }
        return mx;
    }
    if (!b->fp)
        return mx;
    for (u32 f = 0; f < b->frames; f++) {
        u32 start = b->offs[f], end = b->offs[f + 1];
        if (start >= end || end > b->size)
            continue;
        u32 rem = end - start;
        if (fseek(b->fp, (long)start, SEEK_SET) != 0)
            break;
        for (u32 i = 0; i <= t; i++) {
            if (rem < 4u)
                break;
            u8 buf[8];
            if (i == t) {
                u32 want = rem >= 8u ? 8u : 4u;
                if (fread(buf, 1, want, b->fp) != want)
                    break;
                u32 n = le32(buf);
                rem -= 4u;
                if (n <= rem && n >= 4u && want == 8u) {
                    u32 pcm = le32(buf + 4);
                    if (pcm > mx)
                        mx = pcm;
                }
            } else {
                if (fread(buf, 1, 4, b->fp) != 4)
                    break;
                u32 n = le32(buf);
                rem -= 4u;
                if (n > rem)
                    break;
                rem -= n;
                if (n > 0 && fseek(b->fp, (long)n, SEEK_CUR) != 0)
                    break;
            }
        }
    }
    return mx;
}

// Раз в 2 с, пока ролик идёт: скорость декодирования и перевода кадра в snx.log
static void movie_stats(bink *b)
{
    u64 now = rt_ticks_ns();
    if (!b->movie || !b->vid)
        return;
    if (!b->stats_ns) {
        b->stats_ns = now;
        return;
    }
    if (now - b->stats_ns < 2000000000ull)
        return;
    double dec, wait;
    u32 n;
    bink_video_stats(b->vid, &dec, &wait, &n);
    fprintf(stderr, "[bink] movie %ux%u: %u frames in %.1f s, decode %.1f ms/frame (waited %.1f), copy %.1f ms\n",
            b->w, b->h, n, (double)(now - b->stats_ns) / 1e9, dec, wait,
            b->copy_n ? (double)b->copy_ns / 1e6 / (double)b->copy_n : 0.0);
    b->stats_ns = now;
    b->copy_ns = 0;
    b->copy_n = 0;
}

// Декодировать кадр f; если он не следующий — с ближайшего ключевого (или с последнего декодированного)
static void video_decode_to(bink *b, u32 f)
{
    if (!b->vid || f >= b->frames || f == b->vid_frame)
        return;
    u32 start = f;
    while (start > 0 && !b->key[start] && start != b->vid_frame + 1)
        start--;
    if (start != b->vid_frame + 1)
        bink_video_flush(b->vid);
    for (u32 i = start; i <= f; i++) {
        u32 n;
        const u8 *p = video_packet(b, i, &n);
        if (p && n)
            bink_video_decode(b->vid, p, n, b->key[i]);
    }
    b->vid_frame = f;
    if (f + 1 < b->frames) {  // следующий кадр — в фоне, пока игра выводит этот
        u32 n;
        const u8 *p = video_packet(b, f + 1, &n);
        if (p && n)
            bink_video_prefetch(b->vid, p, n, b->key[f + 1]);
    }
    movie_stats(b);
}

// При высоте заднего буфера >= 768 (900p/1080p) пробуем заменить <stem>.bik на <stem>1024.bik через vfs_find:
// скрипты SHMovieManager / ResolutionBasedMovieTrigger проверяют точное равенство FullscreenViewportX == 1024
// и на 900p/1080p падают в 800x600 (640x480 для KWLogo). В 720p (bb_h < 768) НЕ апгрейдим, т.к.
// FBinkMovie::RenderToNative (D3DDrv.dll!0x128244b3) пропускает BinkCopyToBuffer при bink->Height > desc.Height.
static int try_upgrade_1024(const char *rel, char *host, size_t host_cap)
{
#ifdef __ANDROID__
    // телефоны: ролик 1024p декодируется в 1,6 раза дольше 800x600 (реклама зелья и так проседала), а ролик
    // больше кадра порт всё равно выводит сам (bink_movie_overlay) — остаёмся на обычных
    (void)rel;
    (void)host;
    (void)host_cap;
    return 0;
#endif
    u32 bb_w = 0, bb_h = 0;
    if (!d3d8_backbuffer_size(&bb_w, &bb_h) || bb_h < 768u)
        return 0;
    size_t len = strlen(rel);
    if (len < 5 || tolower((unsigned char)rel[len - 4]) != '.' || tolower((unsigned char)rel[len - 3]) != 'b' ||
        tolower((unsigned char)rel[len - 2]) != 'i' || tolower((unsigned char)rel[len - 1]) != 'k')
        return 0;
    size_t stem = len - 4;
    if (stem >= 4 && memcmp(rel + stem - 4, "1024", 4) == 0)
        return 0;
    if (len + 5 > 512)
        return 0;
    char alt_rel[512];
    memcpy(alt_rel, rel, stem);
    memcpy(alt_rel + stem, "1024.bik", 9);
    return vfs_find(alt_rel, host, host_cap);
}

// BinkOpen(name, flags): имя файла гостя или (BINKFROMMEMORY) указатель на данные
void hle_binkw32__BinkOpen_8(CPU *c)
{
    HLE_ENTER("BinkOpen", 2);
    u32 src = ARG(0), flags = ARG(1);
    u8 *d = NULL;
    FILE *fp = NULL;
    u32 size = 0;
    u8 hdr[44];
    if (flags & BINKFROMMEMORY) {
        if (src < 0x10000u || src > RT_WINDOW - 44u)
            RET(2, 0);
        if (memcmp(g_mem + src, "BIK", 3) != 0)
            RET(2, 0);
        u32 body = le32(g_mem + src + 4);
        if (body < 44u - 8u || body > MAX_BINK_MEM - 8u)
            RET(2, 0);
        size = body + 8u;
        if ((u64)src + size > RT_WINDOW)
            RET(2, 0);
        d = malloc(size);
        if (!d)
            RET(2, 0);
        memcpy(d, g_mem + src, size);
        memcpy(hdr, d, 44);
    } else {
        char rel[512], host[1024];
        const char *name = hle_cstr(src);
        if (!name[0] || !vfs_rel(name, rel, sizeof rel) || !vfs_find(rel, host, sizeof host)) {
            fprintf(stderr, "[bink] BinkOpen(%s): not found\n", name);
            RET(2, 0);
        }
        int upgraded = try_upgrade_1024(rel, host, sizeof host);
        fp = fopen(host, "rb");
        if (!fp)
            RET(2, 0);
        if (fseek(fp, 0, SEEK_END) != 0) {
            fclose(fp);
            RET(2, 0);
        }
        long fsz = ftell(fp);
        if (fsz < 44 || (unsigned long)fsz > 0xFFFFFFFFul || fseek(fp, 0, SEEK_SET) != 0) {
            fclose(fp);
            RET(2, 0);
        }
        size = (u32)fsz;
        if (fread(hdr, 1, 44, fp) != 44) {
            fclose(fp);
            RET(2, 0);
        }
        fprintf(stderr, "[bink] BinkOpen(%s)%s %u bytes (stream)\n", name, upgraded ? " [1024p]" : "", size);
    }
    int from_file = !(flags & BINKFROMMEMORY);
    int slot = -1;
    for (int i = 0; i < MAX_BINK && slot < 0; i++)
        if (!g_bink[i])
            slot = i;
    bink *b = slot >= 0 ? parse(hdr, d, fp, size) : NULL;
    if (!b) {
        if (fp)
            fclose(fp);
        free(d);
        RET(2, 0);
    }
    b->obj = heap_alloc(heap_process(), HEAP_ZERO_MEMORY, 0x200);
    if (!b->obj) {
        bink_destroy(b);
        RET(2, 0);
    }
    u32 o = b->obj;
    wr32(g_mem, o + 0, b->w);
    wr32(g_mem, o + 4, b->h);
    wr32(g_mem, o + 8, b->frames);
    wr32(g_mem, o + 16, 0);  // LastFrameNum
    wr32(g_mem, o + 20, b->fps);
    wr32(g_mem, o + 24, b->fpsdiv);
    wr32(g_mem, o + 32, flags);
    wr32(g_mem, o + 40, size);
    g_bink[slot] = b;
    b->do_frame = ~0u;
    b->movie = from_file && b->w && b->h;
    b->tick_ns = rt_ticks_ns();
    if (b->movie)
        fprintf(stderr, "[bink] movie %ux%u, %u frames\n", b->w, b->h, b->frames);
    if (!(flags & BINKFROMMEMORY) && b->w > 0 && b->h > 0) {
        b->is_video_file = 1;
        atomic_fetch_add_explicit(&g_video_active, 1, memory_order_relaxed);
    }
    if (b->w > 0 && b->h > 0 && b->w <= MAX_BINK_DIM && b->h <= MAX_BINK_DIM) {
        b->vid = bink_video_new(b->sig, b->video_flags, b->w, b->h);
        if (!b->vid)
            fprintf(stderr, "[bink] no video decoder: frames will be black\n");
    }
    sync_obj(b);
    RET(2, b->obj);
}

void hle_binkw32__BinkClose_4(CPU *c)
{
    HLE_ENTER("BinkClose", 1);
    u32 obj = ARG(0);
    for (int i = 0; i < MAX_BINK; i++) {
        bink *b = g_bink[i];
        if (b && b->obj == obj) {
            g_bink[i] = NULL;
            bink_destroy(b);
            break;
        }
    }
    RET(1, 0);
}

// BinkOpenTrack(bink, trackindex) -> BINKTRACK: Frequency, Bits, Channels, MaxSize, bink, sndcomp, trackindex
void hle_binkw32__BinkOpenTrack_8(CPU *c)
{
    HLE_ENTER("BinkOpenTrack", 2);
    bink *b = by_obj(ARG(0));
    u32 t = ARG(1);
    if (!b || t >= b->ntracks)
        RET(2, 0);
    if (!b->tracks[t]) {
        u32 tr = heap_alloc(heap_process(), HEAP_ZERO_MEMORY, 32);
        if (!tr)
            RET(2, 0);
        u32 ch = (b->flags[t] & 0x2000) ? 2 : 1, bits = (b->flags[t] & 0x4000) ? 16 : 8;
        wr32(g_mem, tr, b->rate[t]);
        wr32(g_mem, tr + 4, bits);
        wr32(g_mem, tr + 8, ch);
        // MaxSize: наибольший PCM кадра (заголовок даёт его не всегда точно — проверим все кадры)
        u32 mx = scan_track_maxsize(b, t);
        wr32(g_mem, tr + 12, mx);
        wr32(g_mem, tr + 16, b->obj);
        wr32(g_mem, tr + 24, t);
        b->tracks[t] = tr;
        b->dec[t] = bink_audio_new(b->rate[t], ch, (b->flags[t] & 0x1000) != 0, (int)(b->sig >> 24));
    }
    RET(2, b->tracks[t]);
}

void hle_binkw32__BinkCloseTrack_4(CPU *c)
{
    HLE_ENTER("BinkCloseTrack", 1);
    RET(1, 0);  // освобождается вместе с BINK
}

// BinkGetTrackData(track, dest): PCM текущего кадра; байт записано
void hle_binkw32__BinkGetTrackData_8(CPU *c)
{
    HLE_ENTER("BinkGetTrackData", 2);
    int t;
    u32 tr = ARG(0), dst = ARG(1);
    bink *b = by_track(tr, &t);
    u32 n;
    const u8 *p = b ? audio_packet(b, b->frame, (u32)t, &n) : NULL;
    if (!p || n < 4)
        RET(2, 0);
    u32 bytes = le32(p);
    u32 cap = rd32(g_mem, tr + 12);
    if (bytes > cap)
        bytes = cap;
    if (bytes == 0 || dst < 0x10000u || dst >= RT_WINDOW || (u64)dst + bytes > RT_WINDOW)
        RET(2, 0);
    b->tick_ns = rt_ticks_ns();
    if (b->frame != b->dec_next[t])
        bink_audio_reset(b->dec[t]);
    b->dec_next[t] = b->frame + 1;
    u32 got = 0, bits8 = rd32(g_mem, tr + 4) == 8;
    if (bits8) {  // 8 бит без знака
        s16 *tmp = malloc((size_t)bytes * 2u + 2u);
        if (!tmp)
            RET(2, 0);
        got = bink_audio_decode(b->dec[t], p + 4, n - 4, tmp, bytes);
        for (u32 i = 0; i < got; i++)
            g_mem[dst + i] = (u8)((tmp[i] >> 8) + 128);
        free(tmp);
    } else if (dst & 1u) {
        // невыровненный адрес гостя: декодируем во временный буфер s16 без UB
        u32 samples = bytes / 2u;
        s16 *tmp = samples ? malloc((size_t)samples * 2u) : NULL;
        if (samples && !tmp)
            RET(2, 0);
        if (tmp) {
            got = bink_audio_decode(b->dec[t], p + 4, n - 4, tmp, samples) * 2u;
            if (got)
                memcpy(g_mem + dst, tmp, got);
            free(tmp);
        }
    } else {
        got = bink_audio_decode(b->dec[t], p + 4, n - 4, (s16 *)(g_mem + dst), bytes / 2u) * 2u;
    }
    if (got < bytes)
        memset(g_mem + dst + got, bits8 ? 0x80 : 0, bytes - got);
    RET(2, bytes);
}

void hle_binkw32__BinkDoFrame_4(CPU *c)
{
    HLE_ENTER("BinkDoFrame", 1);
    bink *b = by_obj(ARG(0));
    if (b) {
        video_decode_to(b, b->frame);
        b->do_frame = b->frame;
        b->tick_ns = rt_ticks_ns();
    }
    RET(1, 0);
}

void hle_binkw32__BinkNextFrame_4(CPU *c)
{
    HLE_ENTER("BinkNextFrame", 1);
    bink *b = by_obj(ARG(0));
    if (b) {
        b->tick_ns = rt_ticks_ns();
        wr32(g_mem, b->obj + 16, b->frame + 1);  // LastFrameNum
        b->frame = b->frame + 1 < b->frames ? b->frame + 1 : 0;  // как SDK: после последнего — первый
        sync_obj(b);
    }
    RET(1, 0);
}

// BinkCopyToBuffer(bink, dest, destpitch, destheight, destx, desty, flags): последний декодированный кадр
// (без декодера — чёрный)
void hle_binkw32__BinkCopyToBuffer_28(CPU *c)
{
    HLE_ENTER("BinkCopyToBuffer", 7);
    bink *b = by_obj(ARG(0));
    u32 dst = ARG(1), pitch = ARG(2), dst_h = ARG(3), x0 = ARG(4), y0 = ARG(5), flags = ARG(6);
    if (b && ((s32)x0 < 0 || (s32)y0 < 0)) {
        // ролик больше кадра, игра поставила его левее/выше начала: не писать мимо буфера (покажет
        // bink_movie_overlay)
        static int warned;
        if (!warned++)
            fprintf(stderr, "[bink] BinkCopyToBuffer at %d,%d: outside the frame, skipped\n", (s32)x0, (s32)y0);
    } else if (b && dst >= 0x10000u && dst < RT_WINDOW && pitch > 0 && b->w > 0 && b->h > 0) {
        b->tick_ns = rt_ticks_ns();
        u32 rows = dst_h < b->h ? dst_h : b->h;
        if (rows > 0) {
            u32 type = flags & 15u;
            u32 bpp = (type == 1 || type == 2) ? 3u : (type >= 7 && type <= 12) ? 2u : 4u;
            u64 last_row = (u64)y0 + (u64)(rows - 1u);
            if (b->vid && b->vid_frame != ~0u) {
                u64 row_end = ((u64)x0 + (u64)b->w) * bpp;
                if (last_row <= RT_WINDOW / pitch && (u64)dst + last_row * pitch + row_end <= RT_WINDOW) {
                    u64 t0 = rt_ticks_ns();
                    bink_video_copy(b->vid, g_mem + dst, pitch, rows, x0, y0, flags);
                    b->copy_ns += rt_ticks_ns() - t0;
                    b->copy_n++;
                    d3d8_movie_frame(dst, pitch, x0, y0, b->w, rows);
                }
            } else {
                if (last_row < RT_WINDOW / pitch && (u64)dst + (last_row + 1u) * pitch <= RT_WINDOW)
                    for (u32 y = 0; y < rows; y++)
                        memset(g_mem + dst + ((u64)y0 + y) * pitch, 0, pitch);
            }
        }
    }
    RET(7, 0);
}

void hle_binkw32__BinkGoto_12(CPU *c)
{
    HLE_ENTER("BinkGoto", 3);
    bink *b = by_obj(ARG(0));
    if (b && ARG(1) >= 1 && ARG(1) <= b->frames) {
        b->frame = ARG(1) - 1;
        sync_obj(b);
    }
    RET(3, 0);
}

void hle_binkw32__BinkPause_8(CPU *c)
{
    HLE_ENTER("BinkPause", 2);
    RET(2, ARG(1));
}

// BINKSUMMARY: Width, Height, TotalTime (мс), FileFrameRate, FileFrameRateDiv, FrameRate, FrameRateDiv,
// TotalOpenTime, TotalFrames, TotalPlayedFrames, ...
void hle_binkw32__BinkGetSummary_8(CPU *c)
{
    HLE_ENTER("BinkGetSummary", 2);
    bink *b = by_obj(ARG(0));
    u32 s = ARG(1);
    if (s < 0x10000u || (u64)s + 0x60u > RT_WINDOW)
        RET(2, 0);
    memset(g_mem + s, 0, 0x60);
    if (b) {
        wr32(g_mem, s, b->w);
        wr32(g_mem, s + 4, b->h);
        wr32(g_mem, s + 8, (u32)((u64)b->frames * b->fpsdiv * 1000 / (b->fps ? b->fps : 1)));
        wr32(g_mem, s + 12, b->fps);
        wr32(g_mem, s + 16, b->fpsdiv);
        wr32(g_mem, s + 20, b->fps);
        wr32(g_mem, s + 24, b->fpsdiv);
        wr32(g_mem, s + 32, b->frames);
        wr32(g_mem, s + 36, b->frame + 1);
    }
    RET(2, 0);
}

// Ролик, который игра крутит (вызовы по нему не старше 250 мс), — для показа самим портом, когда его кадр не попадает
// в задний буфер (d3d8_present). Игра (D3DDrv) копирует кадр Bink 1:1 в середину заднего буфера и только если он
// туда помещается: ролики игры — 800x600 и 640x480, а кадр порта на телефоне — экран x «Разрешение» (на 20:9 при
// 50 % — 1200x540, на 720p — 780x360). Тогда звук идёт, а экран чёрный. Кадр — RGBA (R,G,B,255), строки сверху
// вниз; буфер живёт до следующего вызова.
int bink_movie_overlay(const u8 **rgba, u32 *w, u32 *h)
{
    static u8 *buf;
    static u32 buf_size, last_obj, last_frame = ~0u;
    u64 now = rt_ticks_ns();
    bink *m = NULL;
    for (int i = 0; i < MAX_BINK; i++) {
        bink *b = g_bink[i];
        if (b && b->movie && b->vid && now - b->tick_ns < 250000000ull && (!m || b->tick_ns > m->tick_ns))
            m = b;
    }
    if (!m)
        return 0;
    u32 f = m->do_frame != ~0u ? m->do_frame : m->frame;
    video_decode_to(m, f);
    if (m->vid_frame == ~0u)
        return 0;
    u32 need = m->w * m->h * 4;
    if (need > buf_size) {
        u8 *nb = realloc(buf, need);
        if (!nb)
            return 0;
        buf = nb;
        buf_size = need;
        last_obj = 0;
    }
    if (m->obj != last_obj || m->vid_frame != last_frame) {
        if (m->obj != last_obj)
            memset(buf, 0, need);  // кадр декодера мог быть меньше заголовка
        u64 t0 = rt_ticks_ns();
        bink_video_copy(m->vid, buf, m->w * 4, m->h, 0, 0, 4 /* BINKSURFACE32R: R,G,B, альфа 255 */);
        m->copy_ns += rt_ticks_ns() - t0;
        m->copy_n++;
        last_obj = m->obj;
        last_frame = m->vid_frame;
    }
    *rgba = buf;
    *w = m->w;
    *h = m->h;
    return 1;
}
