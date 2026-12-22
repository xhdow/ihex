#define _FILE_OFFSET_BITS 64

/* glibc 只在 __USE_MISC（_DEFAULT_SOURCE）或 XSI（_XOPEN_SOURCE >= 500）
 * 命名空间里声明 realpath()，而单独定义 _POSIX_C_SOURCE 反而会关掉默认的
 * _DEFAULT_SOURCE，导致 hv_same_file 里的 realpath 隐式声明告警。
 * Linux（glibc / musl）上显式打开完整接口最稳妥，且只会增加声明、不会隐藏。 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif

#include "hexview.h"

#include "u8path.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define hv_fseek _fseeki64
#define hv_ftell _ftelli64
#else
#define hv_fseek fseeko
#define hv_ftell ftello
#endif

/* ------------------------------------------------------------------ 基础 */

static int edit_find(const HexView *v, uint64_t off);

static char *dup_str(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}

static int cache_fill(HexView *v, uint64_t off)
{
    uint64_t start = off & ~((uint64_t)HV_CACHE_SIZE - 1);
    if (hv_fseek(v->fp, (int64_t)start, SEEK_SET) != 0)
        return 0;
    size_t n = fread(v->cache, 1, HV_CACHE_SIZE, v->fp);
    v->cache_start = start;
    v->cache_len = n;
    return 1;
}

int hv_byte(HexView *v, uint64_t off, uint8_t *out)
{
    if (off >= v->file_size)
        return 0;
    /* 未保存的修改覆盖磁盘内容 */
    int e = edit_find(v, off);
    if (e >= 0) {
        *out = v->edits[e].data[off - v->edits[e].start];
        return 1;
    }
    if (off < v->cache_start || off >= v->cache_start + v->cache_len) {
        if (!cache_fill(v, off))
            return 0;
        if (off < v->cache_start || off >= v->cache_start + v->cache_len)
            return 0;
    }
    *out = v->cache[off - v->cache_start];
    return 1;
}

/* ------------------------------------------------------------------ 生命周期 */

int hv_open(HexView *v, const char *path, int step)
{
    memset(v, 0, sizeof(*v));

    v->fp = u8path_fopen(path, "rb");
    if (!v->fp)
        return -1;

    if (hv_fseek(v->fp, 0, SEEK_END) != 0) {
        fclose(v->fp);
        v->fp = NULL;
        return -1;
    }
    int64_t sz = hv_ftell(v->fp);
    if (sz < 0) {
        fclose(v->fp);
        v->fp = NULL;
        return -1;
    }
    hv_fseek(v->fp, 0, SEEK_SET);

    v->path = dup_str(path);
    v->file_size = (uint64_t)sz;
    v->cursor = 0;
    v->view_start = 0;
    v->step = step > 0 ? step : 1;
    v->rows = 24;
    v->cols = 80;
    v->data_rows = 21;
    v->signed_mode = 1;

    v->cache = (uint8_t *)malloc(HV_CACHE_SIZE);
    if (!v->path || !v->cache) {
        hv_close(v);
        return -1;
    }
    v->cache_start = 0;
    v->cache_len = 0;
    return 0;
}

void hv_close(HexView *v)
{
    if (v->fp) {
        fclose(v->fp);
        v->fp = NULL;
    }
    free(v->path);
    v->path = NULL;
    free(v->cache);
    v->cache = NULL;
    v->cache_len = 0;
    free(v->marks);
    v->marks = NULL;
    v->nmarks = 0;
    v->marks_cap = 0;
    for (int i = 0; i < v->nedits; i++)
        free(v->edits[i].data);
    free(v->edits);
    v->edits = NULL;
    v->nedits = 0;
    v->edits_cap = 0;
}

/* ------------------------------------------------------------------ 修改 */

/* 第一个 start > off 的修改区间下标（二分） */
static int edit_upper(const HexView *v, uint64_t off)
{
    int lo = 0, hi = v->nedits;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (v->edits[mid].start <= off)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* 覆盖 off 的修改区间下标，不存在返回 -1 */
static int edit_find(const HexView *v, uint64_t off)
{
    int i = edit_upper(v, off) - 1;
    if (i < 0)
        return -1;
    if (off >= v->edits[i].start + v->edits[i].len)
        return -1;
    return i;
}

int hv_modified_at(const HexView *v, uint64_t off)
{
    return edit_find(v, off) >= 0;
}

int hv_modified(const HexView *v)
{
    return v->nedits;
}

/* 把 [lo, hi) 写入修改区：data 非 NULL 时拷贝 data，否则填充值 val。
 * 与已有区间重叠或相邻时合并成一个区间，保持列表有序且紧凑。 */
static int edit_put(HexView *v, uint64_t lo, uint64_t hi,
                    const uint8_t *data, uint8_t val, char *err, size_t errsz)
{
    if (hi <= lo)
        return 1;
    if (v->file_size == 0 || lo >= v->file_size || hi > v->file_size) {
        uint64_t avail = (v->file_size > lo) ? v->file_size - lo : 0;
        snprintf(err, errsz,
                 "exceeds end of file (%llu bytes, only %llu left)",
                 (unsigned long long)(hi - lo), (unsigned long long)avail);
        return 0;
    }

    /* 找出与 [lo, hi) 重叠或相邻的区间，同时得到合并后的范围 */
    uint64_t nlo = lo, nhi = hi;
    int first = -1, last = -1;
    for (int i = 0; i < v->nedits; i++) {
        uint64_t s = v->edits[i].start;
        uint64_t e = s + v->edits[i].len;
        if (s <= hi && lo <= e) {
            if (first < 0)
                first = i;
            last = i;
            if (s < nlo)
                nlo = s;
            if (e > nhi)
                nhi = e;
        }
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)(nhi - nlo));
    if (!buf) {
        snprintf(err, errsz, "out of memory");
        return 0;
    }

    /* 先铺旧数据，再用新数据覆盖，保证“后写的覆盖先写的” */
    for (int i = first; i >= 0 && i <= last; i++) {
        const Edit *e = &v->edits[i];
        memcpy(buf + (e->start - nlo), e->data, (size_t)e->len);
        free(v->edits[i].data);
        v->edits[i].data = NULL;
    }
    if (data)
        memcpy(buf + (lo - nlo), data, hi - lo);
    else
        memset(buf + (lo - nlo), val, (size_t)(hi - lo));

    if (first < 0) {
        /* 无重叠：插入到按 start 排序的位置 */
        if (v->nedits == v->edits_cap) {
            int cap = v->edits_cap ? v->edits_cap * 2 : 8;
            Edit *p = (Edit *)realloc(v->edits, (size_t)cap * sizeof(Edit));
            if (!p) {
                free(buf);
                snprintf(err, errsz, "out of memory");
                return 0;
            }
            v->edits = p;
            v->edits_cap = cap;
        }
        int pos = edit_upper(v, lo);
        memmove(&v->edits[pos + 1], &v->edits[pos],
                (size_t)(v->nedits - pos) * sizeof(Edit));
        v->nedits++;
        v->edits[pos].start = nlo;
        v->edits[pos].len = nhi - nlo;
        v->edits[pos].data = buf;
        return 1;
    }

    /* 合并：[first, last] 被替换成一个新区间 */
    v->edits[first].start = nlo;
    v->edits[first].len = nhi - nlo;
    v->edits[first].data = buf;
    int extra = last - first;
    for (int i = last + 1; i < v->nedits; i++)
        v->edits[i - extra] = v->edits[i];
    v->nedits -= extra;
    return 1;
}

int hv_write(HexView *v, uint64_t off, const uint8_t *data, size_t len,
             char *err, size_t errsz)
{
    if (len == 0)
        return 1;
    if (!data) {
        snprintf(err, errsz, "no data");
        return 0;
    }
    if (off > UINT64_MAX - (uint64_t)len) {
        snprintf(err, errsz, "bad offset");
        return 0;
    }
    return edit_put(v, off, off + (uint64_t)len, data, 0, err, errsz);
}

int hv_fill(HexView *v, uint64_t off, uint64_t len, uint8_t val, char *err,
            size_t errsz)
{
    if (len == 0)
        return 1;
    if (off > UINT64_MAX - len) {
        snprintf(err, errsz, "bad offset");
        return 0;
    }
    return edit_put(v, off, off + len, NULL, val, err, errsz);
}

/* 两个路径是否指向同一个文件：先比字符串，再比规范化后的绝对路径 */
int hv_same_file(const HexView *v, const char *path)
{
    if (!path || !*path)
        return 1;
    if (!v->path)
        return 0;
    if (!strcmp(path, v->path))
        return 1;

    char a[4096], b[4096];
    if (!u8path_fullpath(path, a, sizeof(a)) ||
        !u8path_fullpath(v->path, b, sizeof(b)))
        return 0;
#ifdef _WIN32
    return _stricmp(a, b) == 0;
#else
    return strcmp(a, b) == 0;
#endif
}

/* 把修改写回磁盘 */
static int save_in_place(HexView *v, char *err, size_t errsz)
{
    FILE *f = u8path_fopen(v->path, "r+b");
    if (!f) {
        snprintf(err, errsz, "cannot open %s for writing", v->path);
        return 0;
    }

    int ok = 1;
    for (int i = 0; i < v->nedits && ok; i++) {
        const Edit *e = &v->edits[i];
        if (hv_fseek(f, (int64_t)e->start, SEEK_SET) != 0 ||
            fwrite(e->data, 1, (size_t)e->len, f) != (size_t)e->len)
            ok = 0;
    }
    if (fclose(f) != 0)
        ok = 0;
    if (!ok) {
        snprintf(err, errsz, "write error on %s", v->path);
        return 0;
    }

    /* 磁盘内容已更新：清空修改标记并让缓存失效（下次读取重新加载） */
    for (int i = 0; i < v->nedits; i++)
        free(v->edits[i].data);
    free(v->edits);
    v->edits = NULL;
    v->nedits = 0;
    v->edits_cap = 0;
    v->cache_start = 0;
    v->cache_len = 0;
    return 1;
}

/* 另存为：整文件流式复制，修改区间用新数据顶替（原文件的修改保留） */
static int save_copy(HexView *v, const char *path, char *err, size_t errsz)
{
    FILE *out = u8path_fopen(path, "wb");
    if (!out) {
        snprintf(err, errsz, "cannot create %s", path);
        return 0;
    }

    enum { COPY_CHUNK = 64 * 1024 };
    uint8_t *buf = (uint8_t *)malloc(COPY_CHUNK);
    if (!buf) {
        fclose(out);
        snprintf(err, errsz, "out of memory");
        return 0;
    }

    int ok = 1;
    uint64_t off = 0;
    while (off < v->file_size && ok) {
        int cur = edit_find(v, off);
        if (cur >= 0) {
            /* 当前位置在修改区间内：直接写出修改后的数据 */
            const Edit *e = &v->edits[cur];
            uint64_t n = e->start + e->len - off;
            if (fwrite(e->data + (off - e->start), 1, (size_t)n, out) !=
                (size_t)n)
                ok = 0;
            off += n;
            continue;
        }

        /* 下一个修改区间之前的部分照抄源文件 */
        uint64_t next = v->file_size;
        for (int i = 0; i < v->nedits; i++) {
            if (v->edits[i].start > off && v->edits[i].start < next)
                next = v->edits[i].start;
        }
        uint64_t n = next - off;
        if (n > (uint64_t)COPY_CHUNK)
            n = COPY_CHUNK;
        if (hv_fseek(v->fp, (int64_t)off, SEEK_SET) != 0 ||
            fread(buf, 1, (size_t)n, v->fp) != (size_t)n ||
            fwrite(buf, 1, (size_t)n, out) != (size_t)n)
            ok = 0;
        off += n;
    }

    free(buf);
    if (fclose(out) != 0)
        ok = 0;
    if (!ok) {
        snprintf(err, errsz, "write error on %s", path);
        return 0;
    }
    return 1;
}

int hv_save(HexView *v, const char *path, char *err, size_t errsz)
{
    const char *target = (path && *path) ? path : v->path;
    if (!target) {
        snprintf(err, errsz, "no file to save");
        return 0;
    }
    if (hv_same_file(v, target))
        return save_in_place(v, err, errsz);
    return save_copy(v, target, err, errsz);
}

/* 返回当前缓存块 [cache_start, cache_start + cache_len) 的逻辑数据
 * （即叠加上未保存的修改）：无修改时直接返回缓存指针；有修改时把内容
 * 复制到 *tmp，由调用者负责 free。 *tmp 初始为 NULL。 */
static const uint8_t *block_data(HexView *v, uint8_t **tmp)
{
    *tmp = NULL;
    if (v->nedits == 0 || v->cache_len == 0)
        return v->cache;

    uint64_t lo = v->cache_start;
    uint64_t hi = v->cache_start + v->cache_len;
    int touch = 0;
    for (int i = 0; i < v->nedits; i++) {
        uint64_t s = v->edits[i].start;
        uint64_t e = s + v->edits[i].len;
        if (s < hi && lo < e) {
            touch = 1;
            break;
        }
    }
    if (!touch)
        return v->cache;

    uint8_t *b = (uint8_t *)malloc(v->cache_len);
    if (!b)
        return v->cache; /* 内存不足时退回磁盘内容，保证搜索仍可用 */
    memcpy(b, v->cache, v->cache_len);
    for (int i = 0; i < v->nedits; i++) {
        uint64_t s = v->edits[i].start;
        uint64_t e = s + v->edits[i].len;
        if (e <= lo || s >= hi)
            continue;
        uint64_t from = (s > lo) ? s : lo;
        uint64_t to = (e < hi) ? e : hi;
        memcpy(b + (from - lo), v->edits[i].data + (from - s),
               (size_t)(to - from));
    }
    *tmp = b;
    return b;
}

/* ------------------------------------------------------------------ mark / 搜索 */

int hv_mark(HexView *v, uint64_t len)
{
    if (v->file_size == 0 || v->cursor >= v->file_size)
        return -1;
    uint64_t remain = v->file_size - v->cursor;
    if (len == 0)
        return -1;
    if (len > remain)
        len = remain;

    if (v->nmarks == v->marks_cap) {
        int cap = v->marks_cap ? v->marks_cap * 2 : 8;
        Mark *p = (Mark *)realloc(v->marks, (size_t)cap * sizeof(Mark));
        if (!p)
            return -1;
        v->marks = p;
        v->marks_cap = cap;
    }
    v->marks[v->nmarks].start = v->cursor;
    v->marks[v->nmarks].len = len;
    v->nmarks++;
    return v->nmarks;
}

int hv_unmark(HexView *v)
{
    int removed = 0;
    for (int i = 0; i < v->nmarks;) {
        uint64_t s = v->marks[i].start;
        uint64_t e = s + v->marks[i].len; /* 半开区间 [s, e) */
        if (v->cursor >= s && v->cursor < e) {
            v->marks[i] = v->marks[v->nmarks - 1];
            v->nmarks--;
            removed++;
        } else {
            i++;
        }
    }
    return removed;
}

int hv_mark_at(const HexView *v, uint64_t off)
{
    for (int i = 0; i < v->nmarks; i++) {
        uint64_t s = v->marks[i].start;
        if (off >= s && off < s + v->marks[i].len)
            return 1;
    }
    return 0;
}

int hv_next_mark(const HexView *v, int forward, uint64_t *out)
{
    int found = -1;
    for (int i = 0; i < v->nmarks; i++) {
        uint64_t s = v->marks[i].start;
        if (forward) {
            if (s > v->cursor && (found < 0 || s < v->marks[found].start))
                found = i;
        } else {
            if (s < v->cursor && (found < 0 || s > v->marks[found].start))
                found = i;
        }
    }
    if (found < 0)
        return 0;
    *out = v->marks[found].start;
    return 1;
}

/* nocase 比较用的小写映射表（惰性初始化一次，替代逐字节调用 tolower()） */
static const uint8_t *lower_table(void)
{
    static uint8_t tab[256];
    static int ready = 0;
    if (!ready) {
        for (int i = 0; i < 256; i++)
            tab[i] = (uint8_t)tolower((unsigned char)i);
        ready = 1;
    }
    return tab;
}

/* 逐字节比较（缓存未覆盖时的兜底路径；low = NULL 表示区分大小写） */
static int match_at(HexView *v, const uint8_t *pat, size_t plen, uint64_t off,
                    const uint8_t *low)
{
    for (size_t k = 0; k < plen; k++) {
        uint8_t b = 0;
        if (!hv_byte(v, off + (uint64_t)k, &b))
            return 0;
        if (b == pat[k])
            continue;
        if (!low || low[b] != low[pat[k]])
            return 0;
    }
    return 1;
}

/* 缓冲区内比较：模式完整落在 h[0..plen) 内（low = NULL 表示区分大小写） */
static int match_buf(const uint8_t *h, const uint8_t *pat, size_t plen,
                     const uint8_t *low)
{
    if (!low)
        return memcmp(h, pat, plen) == 0;
    for (size_t k = 0; k < plen; k++)
        if (low[h[k]] != low[pat[k]])
            return 0;
    return 1;
}

/* 在 buf 中查找首个匹配：count 为候选起始位置个数（保证每个候选的
 * 完整模式都落在 buf 内），找到返回 1 并输出其下标 */
static int find_in_buf(const uint8_t *buf, size_t count, const uint8_t *pat,
                       size_t plen, const uint8_t *low, size_t *hit)
{
    if (count == 0)
        return 0;

    if (plen == 1) {
        if (!low) {
            const uint8_t *p = (const uint8_t *)memchr(buf, pat[0], count);
            if (!p)
                return 0;
            *hit = (size_t)(p - buf);
            return 1;
        }
        uint8_t want = low[pat[0]];
        for (size_t i = 0; i < count; i++) {
            if (low[buf[i]] == want) {
                *hit = i;
                return 1;
            }
        }
        return 0;
    }

    if (!low) {
        /* 首字节 memchr 过滤 + memcmp 确认：跳过绝大多数候选位置 */
        uint8_t first = pat[0];
        for (size_t i = 0; i < count;) {
            const uint8_t *p =
                (const uint8_t *)memchr(buf + i, first, count - i);
            if (!p)
                return 0;
            i = (size_t)(p - buf);
            if (memcmp(buf + i, pat, plen) == 0) {
                *hit = i;
                return 1;
            }
            i++;
        }
        return 0;
    }

    /* nocase：首字节查表过滤 + 逐字节查表确认 */
    uint8_t want = low[pat[0]];
    for (size_t i = 0; i < count; i++) {
        if (low[buf[i]] != want)
            continue;
        size_t k = 1;
        while (k < plen && low[buf[i + k]] == low[pat[k]])
            k++;
        if (k == plen) {
            *hit = i;
            return 1;
        }
    }
    return 0;
}

/* 扫描专用读取：把 [off, off + HV_CACHE_SIZE) 读入缓存。
 * 不对齐到块边界，保证候选模式完整落在缓存内；返回 0 表示读失败 */
static int cache_fill_scan(HexView *v, uint64_t off)
{
    if (hv_fseek(v->fp, (int64_t)off, SEEK_SET) != 0)
        return 0;
    size_t n = fread(v->cache, 1, HV_CACHE_SIZE, v->fp);
    v->cache_start = off;
    v->cache_len = n;
    return n > 0;
}

/* 逐字节兜底路径（模式超过扫描缓冲时使用） */
static int find_bytewise(HexView *v, const uint8_t *pat, size_t plen,
                         uint64_t start, uint64_t last, const uint8_t *low,
                         uint64_t *out)
{
    for (uint64_t off = start; off <= last; off++) {
        if (match_at(v, pat, plen, off, low)) {
            *out = off;
            return 1;
        }
        if (off == UINT64_MAX)
            break;
    }
    return 0;
}

static int find_bytewise_last(HexView *v, const uint8_t *pat, size_t plen,
                              uint64_t start, uint64_t last, const uint8_t *low,
                              uint64_t *out)
{
    for (uint64_t off = last;; off--) {
        if (match_at(v, pat, plen, off, low)) {
            *out = off;
            return 1;
        }
        if (off == start)
            break;
    }
    return 0;
}

/* 规整搜索区间，返回可匹配的起始范围；不可匹配返回 0 */
static int find_range(HexView *v, uint64_t *start, uint64_t *end, size_t plen)
{
    if (plen == 0)
        return 0;
    if (*end > v->file_size)
        *end = v->file_size;
    if (*start >= *end || (uint64_t)plen > *end - *start)
        return 0;
    return 1;
}

int hv_find(HexView *v, const uint8_t *pat, size_t plen, uint64_t start,
            uint64_t end, int nocase, uint64_t *out)
{
    if (!find_range(v, &start, &end, plen))
        return 0;

    const uint8_t *low = nocase ? lower_table() : NULL;
    uint64_t last = end - (uint64_t)plen;

    if ((uint64_t)plen > (uint64_t)HV_CACHE_SIZE)
        return find_bytewise(v, pat, plen, start, last, low, out);

    /* 块扫描：每次读入一段文件，在缓存内用指针 + memchr 直接匹配，
     * 不再逐字节走 hv_byte（大文件搜索的主要瓶颈） */
    while (start <= last) {
        if (!cache_fill_scan(v, start))
            return 0;
        uint64_t block_end = v->cache_start + v->cache_len;
        if (block_end - start < (uint64_t)plen)
            return 0; /* 读到的数据不足一个模式（I/O 错误） */

        /* 只扫描完整落在本块内的候选，跨界部分由下一轮读取后覆盖 */
        uint64_t stop = block_end - (uint64_t)plen;
        if (stop > last)
            stop = last;

        uint8_t *tmp = NULL;
        const uint8_t *base = block_data(v, &tmp);
        const uint8_t *buf = base + (start - v->cache_start);
        size_t count = (size_t)(stop - start) + 1;
        size_t idx;
        int hit = find_in_buf(buf, count, pat, plen, low, &idx);
        free(tmp);
        if (hit) {
            *out = start + (uint64_t)idx;
            return 1;
        }

        if (stop == UINT64_MAX)
            break;
        start = stop + 1;
    }
    return 0;
}

int hv_find_last(HexView *v, const uint8_t *pat, size_t plen, uint64_t start,
                 uint64_t end, int nocase, uint64_t *out)
{
    if (!find_range(v, &start, &end, plen))
        return 0;

    const uint8_t *low = nocase ? lower_table() : NULL;
    uint64_t last = end - (uint64_t)plen;

    if ((uint64_t)plen > (uint64_t)HV_CACHE_SIZE)
        return find_bytewise_last(v, pat, plen, start, last, low, out);

    /* 反向块扫描：自后向前分块读取，块内倒序逐候选匹配 */
    uint64_t hi = last;
    while (hi >= start) {
        /* 读取 [bs, bs + HV_CACHE_SIZE)：bs 的选取保证 hi 处的完整
         * 模式（[hi, hi+plen)）落在缓存内 */
        uint64_t bs = (hi + (uint64_t)plen >= (uint64_t)HV_CACHE_SIZE)
                          ? hi + (uint64_t)plen - (uint64_t)HV_CACHE_SIZE
                          : 0;
        if (!cache_fill_scan(v, bs))
            return 0;
        uint64_t block_end = v->cache_start + v->cache_len;
        if (block_end - v->cache_start < (uint64_t)plen)
            return 0;
        uint64_t hi_in = block_end - (uint64_t)plen; /* 缓存内最大候选 */
        uint64_t lo = (v->cache_start > start) ? v->cache_start : start;
        uint64_t from = (hi < hi_in) ? hi : hi_in;

        if (lo <= from) {
            uint8_t *tmp = NULL;
            const uint8_t *buf = block_data(v, &tmp);
            for (uint64_t c = from;; c--) {
                if (match_buf(buf + (c - v->cache_start), pat, plen, low)) {
                    *out = c;
                    free(tmp);
                    return 1;
                }
                if (c == lo)
                    break;
            }
            free(tmp);
        }

        if (lo <= start)
            break;
        hi = lo - 1;
    }
    return 0;
}

int hv_read_int(HexView *v, int nbytes, int is_signed, int64_t *out)
{
    if (nbytes < 1 || nbytes > 4)
        return 0;
    if (v->cursor >= v->file_size ||
        v->file_size - v->cursor < (uint64_t)nbytes)
        return 0;

    uint64_t u = 0;
    for (int i = 0; i < nbytes; i++) {
        uint8_t b = 0;
        hv_byte(v, v->cursor + (uint64_t)i, &b);
        int shift = v->big_endian ? 8 * (nbytes - 1 - i) : 8 * i;
        u |= (uint64_t)b << shift;
    }

    if (!is_signed) {
        *out = (int64_t)u;
        return 1;
    }
    if (nbytes == 1)
        *out = (int8_t)u;
    else if (nbytes == 2)
        *out = (int16_t)u;
    else
        *out = (int32_t)u;
    return 1;
}

/* ------------------------------------------------------------------ 视口/光标 */

void hv_resize(HexView *v, int rows, int cols)
{
    v->rows = rows > 0 ? rows : 1;
    v->cols = cols > 0 ? cols : 1;
    int dr = v->rows - 3;
    v->data_rows = dr > 0 ? dr : 0;
    hv_ensure_visible(v);
}

static void clamp_cursor(HexView *v)
{
    if (v->file_size == 0) {
        v->cursor = 0;
        return;
    }
    if (v->cursor > v->file_size - 1)
        v->cursor = v->file_size - 1;
}

static void move_cursor(HexView *v, int64_t delta)
{
    if (v->file_size == 0) {
        v->cursor = 0;
        return;
    }
    clamp_cursor(v);
    uint64_t max = v->file_size - 1;
    if (delta < 0) {
        uint64_t d = (uint64_t)(-delta);
        v->cursor = (d > v->cursor) ? 0 : v->cursor - d;
    } else {
        uint64_t d = (uint64_t)delta;
        v->cursor = (d > max - v->cursor) ? max : v->cursor + d;
    }
}

void hv_ensure_visible(HexView *v)
{
    clamp_cursor(v);
    if (v->data_rows <= 0) {
        v->view_start = v->cursor & ~((uint64_t)HV_BYTES_PER_LINE - 1);
        return;
    }
    uint64_t line = v->cursor / HV_BYTES_PER_LINE;
    uint64_t first = v->view_start / HV_BYTES_PER_LINE;
    if (line < first)
        first = line;
    else if (line >= first + (uint64_t)v->data_rows)
        first = line - (uint64_t)(v->data_rows - 1);
    v->view_start = first * HV_BYTES_PER_LINE;
}

void hv_move_cursor(HexView *v, int64_t delta)
{
    move_cursor(v, delta);
    hv_ensure_visible(v);
}

void hv_move_lines(HexView *v, int dir)
{
    int64_t lines = (int64_t)dir * (int64_t)v->step;
    move_cursor(v, lines * HV_BYTES_PER_LINE);
    hv_ensure_visible(v);
}

void hv_page(HexView *v, int dir)
{
    if (v->data_rows <= 0 || v->file_size == 0)
        return;

    uint64_t cur_line = v->view_start / HV_BYTES_PER_LINE;
    uint64_t new_line;
    if (dir > 0) {
        uint64_t last_line = (v->file_size - 1) / HV_BYTES_PER_LINE;
        uint64_t max_start = (last_line >= (uint64_t)v->data_rows)
                                 ? last_line - (uint64_t)(v->data_rows - 1)
                                 : 0;
        if (cur_line >= max_start) {
            /* 已经显示到文件末尾，只能把光标放到最后 */
            move_cursor(v, (int64_t)v->file_size);
            hv_ensure_visible(v);
            return;
        }
        new_line = cur_line + (uint64_t)v->data_rows;
        if (new_line > max_start)
            new_line = max_start;
    } else {
        new_line = (cur_line >= (uint64_t)v->data_rows)
                       ? cur_line - (uint64_t)v->data_rows
                       : 0;
    }

    if (new_line == cur_line) {
        /* 已到头/尾：光标直接跳到文件末尾（或开头） */
        move_cursor(v, dir > 0 ? (int64_t)v->file_size : -(int64_t)v->file_size);
    } else {
        int64_t dl = (int64_t)new_line - (int64_t)cur_line;
        move_cursor(v, dl * HV_BYTES_PER_LINE);
        v->view_start = new_line * HV_BYTES_PER_LINE;
    }
    hv_ensure_visible(v);
}

void hv_goto(HexView *v, uint64_t offset)
{
    v->cursor = offset;
    clamp_cursor(v);

    if (v->data_rows > 0) {
        uint64_t line = v->cursor / HV_BYTES_PER_LINE;
        uint64_t half = (uint64_t)v->data_rows / 2;
        uint64_t start_line = (line > half) ? (line - half) : 0;
        v->view_start = start_line * HV_BYTES_PER_LINE;
    }
    hv_ensure_visible(v);
}

void hv_line_home(HexView *v)
{
    v->cursor &= ~((uint64_t)HV_BYTES_PER_LINE - 1);
    hv_ensure_visible(v);
}

void hv_line_end(HexView *v)
{
    if (v->file_size == 0) {
        v->cursor = 0;
        return;
    }
    uint64_t line_end = (v->cursor & ~((uint64_t)HV_BYTES_PER_LINE - 1)) +
                        (HV_BYTES_PER_LINE - 1);
    v->cursor = (line_end < v->file_size - 1) ? line_end : v->file_size - 1;
    hv_ensure_visible(v);
}

/* ------------------------------------------------------------------ 渲染 */

/* ------------------------------------------------------------------ UTF-8 / 显示宽度 */

/* 跳过一个 ANSI 转义序列（p[0] 必为 ESC），返回其字节长度 */
static size_t esc_len(const char *p, size_t n)
{
    size_t i = 1;
    if (i < n && p[i] == '[') { /* CSI: ESC [ ... 结束字节(@-~) */
        i++;
        while (i < n) {
            unsigned char d = (unsigned char)p[i];
            i++;
            if (d >= 0x40 && d <= 0x7E)
                break;
        }
    } else if (i < n) { /* ESC + 可选中间字节 + 结束字节 */
        i++;
        while (i < n) {
            unsigned char d = (unsigned char)p[i];
            if (d >= 0x20 && d <= 0x2F)
                i++;
            else
                break;
        }
    }
    return i;
}

/* 从 p 处解码一个 UTF-8 字符，返回消耗的字节数；非法序列按 1 字节 / U+FFFD 处理 */
static int utf8_step(const char *p, size_t n, uint32_t *cp)
{
    if (n == 0)
        return 0;
    unsigned char c = (unsigned char)p[0];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }

    int need;
    uint32_t v;
    uint32_t minv;
    if ((c & 0xE0) == 0xC0) {
        need = 1;
        v = c & 0x1Fu;
        minv = 0x80u;
    } else if ((c & 0xF0) == 0xE0) {
        need = 2;
        v = c & 0x0Fu;
        minv = 0x800u;
    } else if ((c & 0xF8) == 0xF0) {
        need = 3;
        v = c & 0x07u;
        minv = 0x10000u;
    } else {
        *cp = 0xFFFDu;
        return 1;
    }
    if (n < (size_t)need + 1) {
        *cp = 0xFFFDu;
        return 1;
    }
    for (int i = 1; i <= need; i++) {
        unsigned char d = (unsigned char)p[i];
        if ((d & 0xC0) != 0x80) {
            *cp = 0xFFFDu;
            return 1;
        }
        v = (v << 6) | (uint32_t)(d & 0x3F);
    }
    if (v < minv || v > 0x10FFFFu || (v >= 0xD800u && v <= 0xDFFFu)) {
        *cp = 0xFFFDu;
        return 1;
    }
    *cp = v;
    return need + 1;
}

/* 码点的终端显示宽度：CJK / 全角 / Emoji 等按 2 列，其余按 1 列 */
static int cp_width(uint32_t cp)
{
    if (cp == 0)
        return 0;
    if (cp < 0x1100u)
        return 1;
    if ((cp >= 0x1100u && cp <= 0x115Fu) ||   /* Hangul Jamo */
        (cp >= 0x2E80u && cp <= 0x303Eu) ||   /* CJK 部首、标点 */
        (cp >= 0x3041u && cp <= 0x33FFu) ||   /* 假名、注音、兼容 */
        (cp >= 0x3400u && cp <= 0x4DBFu) ||   /* CJK 扩展 A */
        (cp >= 0x4E00u && cp <= 0x9FFFu) ||   /* CJK 统一表意 */
        (cp >= 0xA000u && cp <= 0xA4CFu) ||   /* 彝文 */
        (cp >= 0xAC00u && cp <= 0xD7A3u) ||   /* Hangul 音节 */
        (cp >= 0xF900u && cp <= 0xFAFFu) ||   /* CJK 兼容表意 */
        (cp >= 0xFE10u && cp <= 0xFE19u) ||
        (cp >= 0xFE30u && cp <= 0xFE6Fu) ||
        (cp >= 0xFF00u && cp <= 0xFF60u) ||   /* 全角形式 */
        (cp >= 0xFFE0u && cp <= 0xFFE6u) ||
        (cp >= 0x1F300u && cp <= 0x1F64Fu) || /* Emoji */
        (cp >= 0x1F900u && cp <= 0x1F9FFu) ||
        (cp >= 0x20000u && cp <= 0x3FFFDu))   /* CJK 扩展 B+ */
        return 2;
    return 1;
}

int hv_str_width(const char *s)
{
    if (!s)
        return 0;
    size_t n = strlen(s);
    size_t i = 0;
    int w = 0;
    while (i < n) {
        if (s[i] == '\x1b') {
            i += esc_len(s + i, n - i);
            continue;
        }
        uint32_t cp = 0;
        int k = utf8_step(s + i, n - i, &cp);
        w += cp_width(cp);
        i += (size_t)k;
    }
    return w;
}

/* 把 sb 中从 mark 开始的一行按“显示宽度”裁剪到 cols 列，避免终端折行：
 * ANSI 转义宽度按 0，CJK 按 2 列，且不会截断在字符或转义序列中间。 */
static void truncate_row(SB *sb, size_t mark, int cols)
{
    if (cols <= 0)
        return;

    size_t i = mark;
    int visible = 0;
    while (i < sb->len) {
        if (sb->data[i] == '\x1b') {
            i += esc_len(sb->data + i, sb->len - i);
            continue;
        }
        uint32_t cp = 0;
        int k = utf8_step(sb->data + i, sb->len - i, &cp);
        int w = cp_width(cp);
        if (visible + w > cols) {
            sb->len = i;
            sb->data[sb->len] = '\0';
            return;
        }
        visible += w;
        i += (size_t)k;
    }
}

static const char *file_base(const char *path)
{
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\')
            base = p + 1;
    }
    return base;
}

static void render_header(HexView *v, SB *sb)
{
    sb_printf(sb, " ihex  %s  size=%" PRIu64 "  view=0x%08" PRIX64 "  step=%d",
              file_base(v->path), v->file_size, v->view_start, v->step);
    if (v->nedits > 0)
        sb_printf(sb, "  modified=%d", v->nedits);
}

/* 切换属性：0=无, 1=光标反显, 2=mark 黄底黑字, 3=未保存修改 红底黑字
 * （总是先关闭旧属性，且每次只用一个属性，避免背景色叠加混乱） */
static void attr_out(SB *sb, int *cur, int want)
{
    if (*cur == want)
        return;
    if (*cur == 1)
        sb_puts(sb, "\x1b[27m");
    else if (*cur == 2 || *cur == 3)
        sb_puts(sb, "\x1b[49;39m"); /* 恢复默认背景与前景 */
    *cur = 0;

    if (want == 1)
        sb_puts(sb, "\x1b[7m");
    else if (want == 2)
        sb_puts(sb, "\x1b[43;30m"); /* mark：黄底黑字 */
    else if (want == 3)
        sb_puts(sb, "\x1b[41;30m"); /* 修改：红底黑字 */
    *cur = want;
}

/* 单个字节的显示属性：光标 > 未保存修改 > mark */
static int byte_attr(HexView *v, uint64_t o, int has, int is_cur)
{
    if (!has)
        return 0;
    if (is_cur)
        return 1;
    if (hv_modified_at(v, o))
        return 3;
    if (hv_mark_at(v, o))
        return 2;
    return 0;
}

static void render_data_line(HexView *v, SB *sb, uint64_t off)
{
    sb_printf(sb, "%08" PRIX64 "  ", off);

    int attr = 0;
    for (int i = 0; i < HV_BYTES_PER_LINE; i++) {
        uint64_t o = off + (uint64_t)i;
        uint8_t b = 0;
        int has = (o < v->file_size) && hv_byte(v, o, &b);

        attr_out(sb, &attr, byte_attr(v, o, has, has && (o == v->cursor)));
        if (has)
            sb_printf(sb, "%02X ", b);
        else
            sb_puts(sb, "   ");
        if (i == HV_BYTES_PER_LINE / 2 - 1)
            sb_putc(sb, ' ');
    }
    attr_out(sb, &attr, 0);

    sb_puts(sb, " |");
    for (int i = 0; i < HV_BYTES_PER_LINE; i++) {
        uint64_t o = off + (uint64_t)i;
        uint8_t b = 0;
        int has = (o < v->file_size) && hv_byte(v, o, &b);
        char c = (has && b >= 0x20 && b < 0x7e) ? (char)b : '.';

        attr_out(sb, &attr, byte_attr(v, o, has, has && (o == v->cursor)));
        sb_putc(sb, c);
    }
    attr_out(sb, &attr, 0);
    sb_putc(sb, '|');
}

static void render_cmd_line(HexView *v, SB *sb, int cmd_mode,
                            const char *cmd, const char *msg)
{
    if (cmd_mode) {
        sb_putc(sb, ':');
        sb_puts(sb, cmd ? cmd : "");
        return;
    }
    if (msg && msg[0]) {
        sb_puts(sb, msg);
        return;
    }
    sb_printf(sb, " :command   up/down:+-%d   lr:byte   s:sign e:endian   "
                  "/:search n:next   q:quit",
              v->step);
}

static void render_status(HexView *v, SB *sb, int cmd_mode)
{
    if (v->file_size == 0) {
        sb_puts(sb, " (empty file)");
        return;
    }
    if (v->cursor >= v->file_size) {
        sb_puts(sb, " (no data)");
        return;
    }

    /* 光标处的 int16 / int32：signed_mode 决定显示有符号还是无符号，
     * big_endian 决定按哪种字节序解读 */
    char s16[24] = "i16=--";
    char s32[32] = "i32=--";
    int64_t val = 0;
    if (hv_read_int(v, 2, 0, &val)) {
        if (v->signed_mode)
            snprintf(s16, sizeof(s16), "i16=%" PRId16, (int16_t)val);
        else
            snprintf(s16, sizeof(s16), "u16=%" PRIu16, (uint16_t)val);
    }
    if (hv_read_int(v, 4, 0, &val)) {
        if (v->signed_mode)
            snprintf(s32, sizeof(s32), "i32=%" PRId32, (int32_t)val);
        else
            snprintf(s32, sizeof(s32), "u32=%" PRIu32, (uint32_t)val);
    }

    uint8_t cur = 0;
    hv_byte(v, v->cursor, &cur);
    char c = (cur >= 0x20 && cur < 0x7e) ? (char)cur : '.';

    /* v 的值，以及光标相对 v 的差值（正数表示光标在 v 之后） */
    int64_t d = (int64_t)v->cursor - v->v_reg;

    /* 模式放在行首：显示宽度不足被截断时优先保留模式信息 */
    sb_printf(sb, "[%s] 0x%08" PRIX64 "  %3u '%c'  %s %s  v=%" PRId64
                  " d=%+" PRId64 "  [%s][%s]",
              cmd_mode ? "COMMAND" : "NORMAL", v->cursor, (unsigned)cur, c,
              s16, s32, v->v_reg, d, v->big_endian ? "BE" : "LE",
              v->signed_mode ? "s" : "u");
}

void hv_render(HexView *v, SB *sb, int cmd_mode, const char *cmd, const char *msg)
{
    int rows = v->rows;
    int cols = v->cols;
    int dr = v->data_rows;
    if (dr > rows - 1)
        dr = rows - 1;
    if (dr < 0)
        dr = 0;

    sb_puts(sb, "\x1b[H"); /* 光标回到左上角 */

    for (int r = 0; r < rows; r++) {
        size_t mark = sb->len;

        if (r == 0) {
            render_header(v, sb);
        } else if (r >= 1 && r <= dr) {
            uint64_t off = v->view_start + (uint64_t)(r - 1) * HV_BYTES_PER_LINE;
            if (v->file_size == 0) {
                if (r == 1)
                    sb_puts(sb, " (empty file)");
            } else if (off < v->file_size) {
                render_data_line(v, sb, off);
            }
        } else if (r == rows - 2 && r > dr) {
            render_cmd_line(v, sb, cmd_mode, cmd, msg);
        } else if (r == rows - 1 && r > dr) {
            render_status(v, sb, cmd_mode);
        }

        truncate_row(sb, mark, cols);
        sb_puts(sb, "\x1b[K");
        if (r != rows - 1)
            sb_puts(sb, "\r\n");
    }
}

/* 渲染一页纯文本（help 页）：行布局与 hv_render 一致（每行裁剪 + 清行尾），
 * 从 text 的第 first_line 行开始显示，footer 独占最后一行 */
void hv_render_text(HexView *v, SB *sb, const char *text, int first_line,
                    const char *footer)
{
    int rows = v->rows;
    int cols = v->cols;
    int body = rows;
    if (footer)
        body = (rows > 1) ? rows - 1 : 0;

    if (first_line < 0)
        first_line = 0;
    sb_puts(sb, "\x1b[H");

    int line = 0;
    int shown = 0;
    const char *p = text ? text : "";
    while (*p && shown < body) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (line >= first_line) {
            size_t mark = sb->len;
            sb_putn(sb, p, len);
            truncate_row(sb, mark, cols);
            sb_puts(sb, "\x1b[K");
            shown++;
            if (shown < body)
                sb_puts(sb, "\r\n");
        }
        line++;
        if (!nl)
            break;
        p = nl + 1;
    }
    /* 文本不足一屏时把剩余行清空，避免残留上一帧内容 */
    while (shown < body) {
        sb_puts(sb, "\x1b[K");
        shown++;
        if (shown < body)
            sb_puts(sb, "\r\n");
    }

    if (footer) {
        if (shown > 0)
            sb_puts(sb, "\r\n");
        size_t mark = sb->len;
        sb_puts(sb, footer);
        truncate_row(sb, mark, cols);
        sb_puts(sb, "\x1b[K");
    }
}
