#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hexview.h"
#include "sb.h"
#include "term.h"
#include "u8path.h"

/* 64 位文件定位（读取 :set <path> 的源文件用） */
#ifdef _WIN32
#define f_seek64 _fseeki64
#define f_tell64 _ftelli64
#else
#define f_seek64 fseeko
#define f_tell64 ftello
#endif

#define MAX_CMDBUF 256
#define MAX_MSG 512
#define MAX_UTF8_LEN 4096

typedef enum {
    MODE_NORMAL,
    MODE_COMMAND
} Mode;

/* ------------------------------------------------------------------ 帮助 */

/* 帮助文本：-h 输出它，交互式 help 页也显示它（可滚动） */
static const char HELP_TEXT[] =
    "usage: ihex [-o <offset>] [-n <length>] [-s <lines>] <file>\n"
    "\n"
    "options:\n"
    "  -o, --offset <off>  start offset (decimal or 0xhex, default 0);\n"
    "                      in interactive mode the cursor starts here\n"
    "  -n, --length <len>  non-interactive: dump <len> bytes from\n"
    "                      <offset> to stdout, then exit\n"
    "  -s, --step <n>      up/down key moves <n> lines per press (default 1)\n"
    "  -h, --help          show this help\n"
    "\n"
    "keys:\n"
    "  up / down        move cursor by <step> lines\n"
    "  left / right     move cursor by 1 byte\n"
    "  page up / down   scroll one screen\n"
    "  home / end       start / end of current line\n"
    "  s                toggle signed / unsigned in the status bar\n"
    "  e                toggle big / little endian\n"
    "  v                store cursor offset into register v\n"
    "  n / alt+n        search next / previous match (N also works)\n"
    "  :                enter command mode (vi style, bottom-left)\n"
    "  /                enter search command (vi style)\n"
    "  q                quit; warns first if there are unsaved\n"
    "                   changes (q! discards them)\n"
    "  ctrl-c           quit immediately\n"
    "\n"
    "commands:\n"
    "  goto <offset>    jump to offset:\n"
    "                     10, 0x10   absolute (decimal / hex)\n"
    "                     +10, -10   relative to cursor\n"
    "                     $, &&      end of file\n"
    "                     &v         register v\n"
    "                     &+m, &-m   next / previous mark\n"
    "                     &i1 &i2 &u1 &u2 &i4 &u4\n"
    "                                jump to the integer stored at the\n"
    "                                cursor (current byte order)\n"
    "  /<pattern>       search forward from the cursor (ASCII is\n"
    "                   case-insensitive); stops at end of file\n"
    "                   (or Alt+N: start of file) and reports it;\n"
    "                   0xFF8899 searches hex bytes, /abc searches an\n"
    "                   ASCII string\n"
    "  set <values>     overwrite bytes at the cursor (unsaved changes\n"
    "                   stay highlighted until :save). The argument's\n"
    "                   prefix picks the meaning:\n"
    "                     x656667...  continuous hex bytes\n"
    "                     x65 100 x85 hex / decimal mixed (0..255)\n"
    "                     &v          fill the mark under the cursor\n"
    "                                 with v's low byte\n"
    "                     -s <text>   ASCII bytes of a string\n"
    "                     -f <file>   overwrite with a file's content\n"
    "                   names / strings with spaces need quotes:\n"
    "                     :set -s \"hello world\"\n"
    "                     :set -f \"my patch.bin\"\n"
    "  save [file]      write the changes back to disk (default:\n"
    "                   the current file, in place)\n"
    "  export <length>  save bytes from cursor to offset_<length>.ihex\n"
    "                   (<length> may be &v)\n"
    "  mark <length>    highlight the region starting at the cursor\n"
    "  unmark           remove the mark under the cursor\n"
    "  v [value]        set register v: no arg = cursor, &i4 = integer\n"
    "                   at cursor, otherwise a literal number\n"
    "  utf8 <length>    decode <length> bytes after cursor as UTF-8\n"
    "  help             show this help page (scroll with up / down)\n"
    "  q / quit         quit (waits while changes are unsaved;\n"
    "                   q! quits and discards them)\n";

static void usage(FILE *f)
{
    fputs(HELP_TEXT, f);
}

/* help 页的总行数（末尾换行不计作空行） */
static int text_lines(const char *s)
{
    if (!s || !*s)
        return 0;
    int n = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '\n')
            n++;
    }
    if (s[strlen(s) - 1] != '\n')
        n++;
    return n;
}

/* help 页最多可以往下滚到的首行号（最后一行留给提示语） */
static int help_max_top(int rows)
{
    int body = (rows > 1) ? rows - 1 : 0;
    int max = text_lines(HELP_TEXT) - body;
    return max > 0 ? max : 0;
}

/* ------------------------------------------------------------------ UTF-8 */

/* 解码一个 UTF-8 序列，返回消耗的字节数；非法序列返回 0 */
static int utf8_decode(const uint8_t *s, int n, uint32_t *cp)
{
    if (n <= 0)
        return 0;

    uint8_t c = s[0];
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
        return 0;
    }

    if (n < need + 1)
        return 0;
    for (int i = 1; i <= need; i++) {
        if ((s[i] & 0xC0) != 0x80)
            return 0;
        v = (v << 6) | (uint32_t)(s[i] & 0x3F);
    }
    if (v < minv || v > 0x10FFFFu || (v >= 0xD800u && v <= 0xDFFFu))
        return 0;

    *cp = v;
    return need + 1;
}

static size_t utf8_encode(uint32_t cp, char *out)
{
    if (cp < 0x80u) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800u) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    out[0] = (char)(0xF0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (char)(0x80u | (cp & 0x3Fu));
    return 4;
}

/* ------------------------------------------------------------------ 解析 */

static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int is_hexstr(const char *s)
{
    if (!*s)
        return 0;
    for (; *s; s++) {
        if (hexval(*s) < 0)
            return 0;
    }
    return 1;
}

/* 解析 &i1/&i2/&i4/&u1/&u2/&u4：按当前字节序读取光标处的整数 */
static int parse_cursor_value(const char *s, HexView *v, int64_t *out, char *err,
                              size_t errsz)
{
    const char *p = s;
    while (isspace((unsigned char)*p))
        p++;
    if (p[0] != '&') {
        snprintf(err, errsz, "bad value spec '%s'", s);
        return 0;
    }
    p++;

    int is_signed = 0;
    int nbytes = 0;
    if ((p[0] == 'i' || p[0] == 'u') && p[1] && p[2] == '\0') {
        is_signed = (p[0] == 'i');
        if (p[1] == '1')
            nbytes = 1;
        else if (p[1] == '2')
            nbytes = 2;
        else if (p[1] == '4')
            nbytes = 4;
    }
    if (nbytes == 0) {
        snprintf(err, errsz,
                 "bad value type '%s' (use &i1 &i2 &i4 &u1 &u2 &u4)", s);
        return 0;
    }
    if (!hv_read_int(v, nbytes, is_signed, out)) {
        snprintf(err, errsz, "not enough bytes at cursor (need %d)", nbytes);
        return 0;
    }
    return 1;
}

/* 解析 goto 的目标偏移：
 *   10 / 0x10      十进制 / 十六进制绝对偏移
 *   +10 / -10      相对光标前进 / 后退
 *   $ / &&         跳到文件末尾
 *   &+m / &-m      跳到光标后 / 前一个 mark
 *   &i1 &i2 &i4    按光标处的小端有符号整数跳转（1/2/4 字节）
 *   &u1 &u2 &u4    按光标处的小端无符号整数跳转
 */
static int parse_offset(const char *s, HexView *v, uint64_t *out, char *err,
                        size_t errsz)
{
    while (isspace((unsigned char)*s))
        s++;
    if (!*s) {
        snprintf(err, errsz, "empty offset");
        return 0;
    }

    /* 相对偏移 */
    if (*s == '+' || *s == '-') {
        char *end = NULL;
        long long d = strtoll(s, &end, 0);
        if (end == s) {
            snprintf(err, errsz, "bad relative offset '%s'", s);
            return 0;
        }
        while (isspace((unsigned char)*end))
            end++;
        if (*end) {
            snprintf(err, errsz, "bad relative offset '%s'", s);
            return 0;
        }

        int64_t nc = (int64_t)v->cursor + d;
        if (nc < 0)
            nc = 0;
        if (v->file_size > 0 && (uint64_t)nc > v->file_size - 1)
            nc = (int64_t)(v->file_size - 1);
        *out = (uint64_t)nc;
        return 1;
    }

    /* 文件末尾：$ 或 && */
    if (*s == '$' || (s[0] == '&' && s[1] == '&')) {
        const char *p = (*s == '$') ? s + 1 : s + 2;
        while (isspace((unsigned char)*p))
            p++;
        if (*p) {
            snprintf(err, errsz, "bad offset '%s'", s);
            return 0;
        }
        *out = (v->file_size > 0) ? v->file_size - 1 : 0;
        return 1;
    }

    /* mark 跳转：&+m / &-m */
    if (s[0] == '&' && (s[1] == '+' || s[1] == '-') && s[2] == 'm') {
        const char *p = s + 3;
        while (isspace((unsigned char)*p))
            p++;
        if (*p) {
            snprintf(err, errsz, "bad offset '%s'", s);
            return 0;
        }
        uint64_t m = 0;
        if (!hv_next_mark(v, s[1] == '+', &m)) {
            snprintf(err, errsz, "no mark %s cursor",
                     s[1] == '+' ? "after" : "before");
            return 0;
        }
        *out = m;
        return 1;
    }

    /* 暂存器 &v */
    if (s[0] == '&' && (s[1] == 'v' || s[1] == 'V') && s[2] == '\0') {
        int64_t nv = v->v_reg;
        if (nv < 0)
            nv = 0;
        if (v->file_size > 0 && (uint64_t)nv > v->file_size - 1)
            nv = (int64_t)(v->file_size - 1);
        *out = (uint64_t)nv;
        return 1;
    }

    /* 按光标处的整数跳转：&i1/&i2/&i4/&u1/&u2/&u4（按当前字节序） */
    if (s[0] == '&') {
        int64_t val = 0;
        if (!parse_cursor_value(s, v, &val, err, errsz))
            return 0;
        if (val < 0)
            val = 0;
        *out = (uint64_t)val;
        return 1;
    }

    char *end = NULL;
    unsigned long long val = strtoull(s, &end, 0);
    if (end == s) {
        snprintf(err, errsz, "bad offset '%s'", s);
        return 0;
    }
    while (isspace((unsigned char)*end))
        end++;
    if (*end) {
        snprintf(err, errsz, "bad offset '%s'", s);
        return 0;
    }

    *out = (uint64_t)val;
    return 1;
}

static int parse_int(const char *s, long *out)
{
    while (isspace((unsigned char)*s))
        s++;
    if (!*s)
        return 0;
    char *end = NULL;
    long v = strtol(s, &end, 0);
    if (end == s)
        return 0;
    while (isspace((unsigned char)*end))
        end++;
    if (*end)
        return 0;
    *out = v;
    return 1;
}

/* 解析命令的数值参数（非负整数），支持用 &v 引用暂存器 */
static int parse_num(HexView *v, const char *s, uint64_t *out)
{
    while (isspace((unsigned char)*s))
        s++;
    if (!*s)
        return 0;

    if (s[0] == '&' && (s[1] == 'v' || s[1] == 'V') && s[2] == '\0') {
        if (v->v_reg < 0)
            return 0; /* 负数不能作为长度 */
        *out = (uint64_t)v->v_reg;
        return 1;
    }

    char *end = NULL;
    long long n = strtoll(s, &end, 0);
    if (end == s || n < 0)
        return 0;
    while (isspace((unsigned char)*end))
        end++;
    if (*end)
        return 0;
    *out = (uint64_t)n;
    return 1;
}

/* 解析命令行数值：十进制或 0x 开头的十六进制（不接受八进制与负数） */
static int parse_size(const char *s, uint64_t *out)
{
    if (!s)
        return 0;
    while (isspace((unsigned char)*s))
        s++;
    if (!*s || *s == '-' || *s == '+')
        return 0;

    int base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s += 2;
        if (!*s)
            return 0;
    }

    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, base);
    if (end == s || errno != 0)
        return 0;
    while (isspace((unsigned char)*end))
        end++;
    if (*end)
        return 0;
    *out = (uint64_t)v;
    return 1;
}

/* ------------------------------------------------------------------ set 解析 */

/* s[0..n) 是否全为十六进制数字 */
static int is_hexstr_n(const char *s, size_t n)
{
    if (n == 0)
        return 0;
    for (size_t i = 0; i < n; i++) {
        if (hexval(s[i]) < 0)
            return 0;
    }
    return 1;
}

/* 第一个 token 是否像数值（x<hex> / 0x<hex> / 十进制）。
 * :set 用它区分“数值列表”和“文件路径” */
static int token_is_value(const char *s, size_t n)
{
    if (n == 0)
        return 0;
    if (s[0] == 'x' || s[0] == 'X')
        return is_hexstr_n(s + 1, n - 1);
    if (n > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        return is_hexstr_n(s + 2, n - 2);
    for (size_t i = 0; i < n; i++) {
        if (!isdigit((unsigned char)s[i]))
            return 0;
    }
    return 1;
}

/* 解析 :set 的数值列表，写入 out 并返回字节数；出错返回 0 并写入 err。
 * 每个 token 要么是十六进制（x65 / 0x65，可连续写多个字节，奇数位补
 * 前导 0），要么是 0..255 的十进制数，两者可以混排 */
static size_t parse_set_values(const char *s, uint8_t *out, size_t cap,
                               char *err, size_t errsz)
{
    size_t n = 0;
    const char *p = s;

    while (*p) {
        while (isspace((unsigned char)*p))
            p++;
        if (!*p)
            break;

        const char *t = p;
        while (*p && !isspace((unsigned char)*p))
            p++;
        size_t tn = (size_t)(p - t);

        const char *digits = t;
        size_t dn = tn;
        int hex = 0;
        if ((t[0] == 'x' || t[0] == 'X') && tn > 1) {
            hex = 1;
            digits = t + 1;
            dn = tn - 1;
        } else if (tn > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
            hex = 1;
            digits = t + 2;
            dn = tn - 2;
        }

        if (hex) {
            for (size_t k = 0; k < dn; k++) {
                if (hexval(digits[k]) < 0) {
                    snprintf(err, errsz, "bad hex value '%s'", t);
                    return 0;
                }
            }
            size_t nbytes = dn / 2 + dn % 2;
            if (n + nbytes > cap) {
                snprintf(err, errsz, "too many values (max %zu bytes)", cap);
                return 0;
            }
            /* 奇数位补前导 0：x656 -> 06 56 */
            size_t i = 0;
            if (dn % 2 == 1) {
                out[n++] = (uint8_t)hexval(digits[0]);
                i = 1;
            }
            for (; i + 1 < dn; i += 2)
                out[n++] =
                    (uint8_t)((hexval(digits[i]) << 4) | hexval(digits[i + 1]));
            continue;
        }

        if (dn == 0) {
            snprintf(err, errsz, "empty value");
            return 0;
        }
        if (n + 1 > cap) {
            snprintf(err, errsz, "too many values (max %zu bytes)", cap);
            return 0;
        }
        unsigned long long val = 0;
        for (size_t k = 0; k < dn; k++) {
            if (!isdigit((unsigned char)digits[k])) {
                snprintf(err, errsz, "bad value '%s' (use x<hex> or 0..255)",
                         t);
                return 0;
            }
            val = val * 10ull + (unsigned long long)(digits[k] - '0');
            if (val > 255) {
                snprintf(err, errsz, "value %s out of range (0..255)", t);
                return 0;
            }
        }
        out[n++] = (uint8_t)val;
    }

    if (n == 0)
        snprintf(err, errsz, "no values");
    return n;
}

/* ------------------------------------------------------------------ 指令 */

/* 执行一次搜索：记录模式供 n / alt+n 复用；
 * nocase=1 时不区分大小写（ASCII 模式）；backward=1 时找上一个匹配；
 * include_cursor=1 时正向搜索包含光标所在位置（首次 / 搜索用）。
 * 不回绕：向前搜到文件末尾、向后搜到文件头即停止并提示。 */
static void run_search(HexView *v, const uint8_t *pat, size_t plen, int nocase,
                       int hex, int backward, int include_cursor, char *msg,
                       size_t msgsz)
{
    if (plen == 0) {
        snprintf(msg, msgsz, "search: empty pattern");
        return;
    }
    if (v->file_size == 0) {
        snprintf(msg, msgsz, "search: empty file");
        return;
    }

    /* 记住模式（源可能就是 last_pat 自身，用 memmove 保证可重叠拷贝） */
    if (plen <= sizeof(v->last_pat)) {
        memmove(v->last_pat, pat, plen);
        v->last_pat_len = plen;
        v->last_pat_nocase = nocase;
        v->last_pat_hex = hex;
        v->has_last_pat = 1;
    }

    uint64_t found = 0;
    int hit = 0;
    if (!backward) {
        /* 重复搜索（n）从光标后一个字节开始，避免原地打转；
         * 首次搜索包含光标，光标处的匹配也能立刻命中 */
        uint64_t from = include_cursor ? v->cursor : v->cursor + 1;
        if (from < v->file_size)
            hit = hv_find(v, pat, plen, from, v->file_size, nocase, &found);
        /* 不回绕：搜到文件末尾就停下并提醒 */
    } else {
        if (v->cursor > 0)
            hit = hv_find_last(v, pat, plen, 0, v->cursor, nocase, &found);
        /* 不回绕：搜到文件头就停下并提醒 */
    }

    if (!hit) {
        if (!backward)
            snprintf(msg, msgsz,
                     "search%s: reached end of file, no more matches "
                     "(Alt+N searches backward)",
                     hex ? " (hex)" : "");
        else
            snprintf(msg, msgsz,
                     "search prev%s: reached start of file, no more matches "
                     "(n searches forward)",
                     hex ? " (hex)" : "");
        return;
    }
    hv_goto(v, found);
    snprintf(msg, msgsz, "search%s%s: found at 0x%08" PRIX64 " (%" PRIu64
                         " byte%s)",
             backward ? " prev" : "", hex ? " (hex)" : "", found,
             (uint64_t)plen, plen == 1 ? "" : "s");
}

/* 搜索：pattern 以 0x 开头且全为十六进制数字时按字节搜索（精确比较），
 * 否则按 ASCII 字符串搜索（不区分大小写）。 */
static void do_search(HexView *v, const char *pat, char *msg, size_t msgsz)
{
    while (isspace((unsigned char)*pat))
        pat++;
    if (!*pat) {
        snprintf(msg, msgsz, "search: empty pattern");
        return;
    }

    uint8_t buf[512];
    size_t plen = 0;
    int is_hex = 0;

    if (pat[0] == '0' && (pat[1] == 'x' || pat[1] == 'X') && is_hexstr(pat + 2)) {
        is_hex = 1;
        const char *h = pat + 2;
        size_t hn = strlen(h);
        char tmp[1024];
        size_t ti = 0;
        if (hn % 2 == 1)
            tmp[ti++] = '0';
        for (size_t i = 0; i < hn && ti + 1 < sizeof(tmp); i++)
            tmp[ti++] = h[i];
        tmp[ti] = '\0';

        for (size_t i = 0; i + 1 < ti && plen < sizeof(buf); i += 2) {
            int hi = hexval(tmp[i]);
            int lo = hexval(tmp[i + 1]);
            if (hi < 0 || lo < 0) {
                snprintf(msg, msgsz, "search: bad hex pattern '%s'", pat);
                return;
            }
            buf[plen++] = (uint8_t)((hi << 4) | lo);
        }
    } else {
        plen = strlen(pat);
        if (plen > sizeof(buf))
            plen = sizeof(buf);
        memcpy(buf, pat, plen);
    }

    if (plen == 0) {
        snprintf(msg, msgsz, "search: empty pattern");
        return;
    }
    run_search(v, buf, plen, is_hex ? 0 : 1, is_hex, 0, 1, msg, msgsz);
}

/* n / alt+n：用上次的模式继续向后 / 向前搜索 */
static void search_repeat(HexView *v, int backward, char *msg, size_t msgsz)
{
    if (!v->has_last_pat || v->last_pat_len == 0) {
        snprintf(msg, msgsz, "search: no previous pattern");
        return;
    }
    run_search(v, v->last_pat, v->last_pat_len, v->last_pat_nocase,
               v->last_pat_hex, backward, 0, msg, msgsz);
}

/* export <len>：把光标开始的 len 字节写入 offset_<len>.ihex */
static void cmd_export(HexView *v, const char *arg, char *msg, size_t msgsz)
{
    uint64_t n = 0;
    if (!arg || !parse_num(v, arg, &n) || n == 0) {
        snprintf(msg, msgsz, "export: need positive <length>");
        return;
    }
    if (v->cursor >= v->file_size) {
        snprintf(msg, msgsz, "export: at end of file");
        return;
    }

    uint64_t len = n;
    uint64_t remain = v->file_size - v->cursor;
    if (len > remain)
        len = remain;

    char fname[64];
    snprintf(fname, sizeof(fname), "offset_%" PRIu64 ".ihex", len);

    FILE *f = fopen(fname, "wb");
    if (!f) {
        snprintf(msg, msgsz, "export: cannot create %s", fname);
        return;
    }

    uint8_t chunk[4096];
    uint64_t done = 0;
    int ok = 1;
    while (done < len) {
        size_t ncopy = (len - done) > (uint64_t)sizeof(chunk)
                           ? sizeof(chunk)
                           : (size_t)(len - done);
        for (size_t i = 0; i < ncopy; i++) {
            if (!hv_byte(v, v->cursor + done + (uint64_t)i, &chunk[i])) {
                ok = 0;
                break;
            }
        }
        if (!ok)
            break;
        if (fwrite(chunk, 1, ncopy, f) != ncopy) {
            ok = 0;
            break;
        }
        done += ncopy;
    }
    fclose(f);

    if (!ok) {
        remove(fname);
        snprintf(msg, msgsz, "export: read/write error");
        return;
    }
    snprintf(msg, msgsz, "saved %" PRIu64 " bytes (0x%08" PRIX64 "..0x%08"
                         PRIX64 ") to %s",
             done, v->cursor, v->cursor + done - 1, fname);
}

/* ------------------------------------------------------------------ set / save */

/* 取出下一个参数：默认以空白分隔；以 " 或 ' 开头时读到配对引号（可含空格）。
 * 返回 1 = 取到（out 为 NUL 结尾，可能是空串），0 = 没有更多参数，-1 = 出错 */
static int next_arg(const char **pp, char *out, size_t outsz, char *err,
                   size_t errsz)
{
    const char *p = *pp;
    while (isspace((unsigned char)*p))
        p++;
    if (!*p)
        return 0;

    size_t n = 0;
    if (*p == '"' || *p == '\'') {
        char q = *p++;
        int closed = 0;
        while (*p) {
            if (*p == q) {
                closed = 1;
                p++;
                break;
            }
            if (n + 1 >= outsz) {
                snprintf(err, errsz, "argument too long");
                return -1;
            }
            out[n++] = *p++;
        }
        if (!closed) {
            snprintf(err, errsz, "unterminated quote");
            return -1;
        }
        /* 引号后紧挨着的非空白字符一并并入，避免静默丢弃 */
        while (*p && !isspace((unsigned char)*p)) {
            if (n + 1 >= outsz) {
                snprintf(err, errsz, "argument too long");
                return -1;
            }
            out[n++] = *p++;
        }
    } else {
        while (*p && !isspace((unsigned char)*p)) {
            if (n + 1 >= outsz) {
                snprintf(err, errsz, "argument too long");
                return -1;
            }
            out[n++] = *p++;
        }
    }
    out[n] = '\0';
    *pp = p;
    return 1;
}

/* 用文件内容从光标处覆盖（文件必须放得下剩余空间） */
static void cmd_set_file(HexView *v, const char *path, char *msg, size_t msgsz)
{
    FILE *f = u8path_fopen(path, "rb");
    if (!f) {
        snprintf(msg, msgsz, "set: cannot open %s", path);
        return;
    }

    int64_t sz = -1;
    if (f_seek64(f, 0, SEEK_END) == 0)
        sz = f_tell64(f);
    if (sz < 0 || f_seek64(f, 0, SEEK_SET) != 0) {
        fclose(f);
        snprintf(msg, msgsz, "set: cannot read %s", path);
        return;
    }

    uint64_t size = (uint64_t)sz;
    uint64_t avail = (v->file_size > v->cursor) ? v->file_size - v->cursor : 0;
    if (size == 0) {
        fclose(f);
        snprintf(msg, msgsz, "set: %s is empty", path);
        return;
    }
    if (size > avail) {
        fclose(f);
        snprintf(msg, msgsz,
                 "set: %s is too large (%llu bytes, only %llu left at cursor)",
                 path, (unsigned long long)size, (unsigned long long)avail);
        return;
    }
    if (size > (uint64_t)SIZE_MAX) {
        fclose(f);
        snprintf(msg, msgsz, "set: %s is too large", path);
        return;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)size);
    if (!buf) {
        fclose(f);
        snprintf(msg, msgsz, "set: out of memory");
        return;
    }
    if (fread(buf, 1, (size_t)size, f) != (size_t)size) {
        free(buf);
        fclose(f);
        snprintf(msg, msgsz, "set: read error on %s", path);
        return;
    }
    fclose(f);

    char err[192];
    if (!hv_write(v, v->cursor, buf, (size_t)size, err, sizeof(err))) {
        free(buf);
        snprintf(msg, msgsz, "set: %s", err);
        return;
    }
    free(buf);
    snprintf(msg, msgsz, "set %llu bytes from %s at 0x%08" PRIX64
                         " (unsaved)",
             (unsigned long long)size, path, v->cursor);
}

/* set：从光标处开始覆盖数据，参数的前缀决定语义：
 *   x656667 / x65 100   字节值（连续十六进制 / 十六进制与十进制混排）
 *   &v                  用 v 的低 8 位填充光标所在的 mark 区域
 *   -s <text>           写入字符串的 ASCII 字节
 *   -f <file>           用文件内容覆盖
 * 文件名与字符串含空格时用引号包起来。修改只写进内存，:save 之后才落盘 */
static void cmd_set(HexView *v, const char *arg, char *msg, size_t msgsz)
{
    char err[192];
    char tok[512];
    const char *p = arg;
    while (p && isspace((unsigned char)*p))
        p++;
    if (!p || !*p) {
        snprintf(msg, msgsz,
                 "set: usage: <values> | &v | -s <text> | -f <file>");
        return;
    }

    /* &v：填充光标所在的 mark 区域 */
    if (p[0] == '&') {
        if (!strncmp(p, "&file", 5)) {
            snprintf(msg, msgsz,
                     "set: use '-f <file>' to overwrite with a file's "
                     "content");
            return;
        }
        if ((p[1] != 'v' && p[1] != 'V') || p[2] != '\0') {
            snprintf(msg, msgsz, "set: unknown spec '%s' (only &v)", p);
            return;
        }
        int idx = -1;
        for (int i = 0; i < v->nmarks; i++) {
            uint64_t s = v->marks[i].start;
            if (v->cursor >= s && v->cursor < s + v->marks[i].len) {
                idx = i;
                break;
            }
        }
        if (idx < 0) {
            snprintf(msg, msgsz, "set: no mark at cursor");
            return;
        }
        uint64_t mlen = v->marks[idx].len;
        uint8_t val = (uint8_t)(v->v_reg & 0xFF);
        if (!hv_fill(v, v->marks[idx].start, mlen, val, err, sizeof(err))) {
            snprintf(msg, msgsz, "set: %s", err);
            return;
        }
        snprintf(msg, msgsz,
                 "set: filled mark #%d (%llu bytes) with 0x%02X (unsaved)",
                 idx + 1, (unsigned long long)mlen, val);
        return;
    }

    /* -f <file> / -s <text>：前缀决定语义，参数可用引号包住含空格的内容 */
    if (p[0] == '-' && (p[1] == 'f' || p[1] == 's') &&
        (p[2] == '\0' || isspace((unsigned char)p[2]))) {
        int from_file = (p[1] == 'f');
        const char *rest = p + 2;
        int r = next_arg(&rest, tok, sizeof(tok), err, sizeof(err));
        if (r == 0) {
            snprintf(msg, msgsz, "set: need a %s after -%c",
                     from_file ? "file name" : "string", p[1]);
            return;
        }
        if (r < 0) {
            snprintf(msg, msgsz, "set: %s", err);
            return;
        }
        while (isspace((unsigned char)*rest))
            rest++;
        if (*rest) {
            snprintf(msg, msgsz,
                     "set: unexpected text after -%c '%s' "
                     "(quote names with spaces)",
                     p[1], tok);
            return;
        }

        if (from_file) {
            cmd_set_file(v, tok, msg, msgsz);
            return;
        }
        size_t n = strlen(tok);
        if (n == 0) {
            snprintf(msg, msgsz, "set: empty string");
            return;
        }
        if (!hv_write(v, v->cursor, (const uint8_t *)tok, n, err,
                      sizeof(err))) {
            snprintf(msg, msgsz, "set: %s", err);
            return;
        }
        snprintf(msg, msgsz,
                 "set %zu bytes of string at 0x%08" PRIX64 " (unsaved)", n,
                 v->cursor);
        return;
    }

    /* 其它以 - 开头的参数：明确报错，避免被当成路径 */
    if (p[0] == '-') {
        snprintf(msg, msgsz,
                 "set: unknown option '%s' (use -s <text>, -f <file> or "
                 "values like x656667)",
                 p);
        return;
    }

    /* 数值列表：x656667 / x65 100 x85 / 100 */
    const char *t = p;
    while (*t && !isspace((unsigned char)*t))
        t++;
    if (!token_is_value(p, (size_t)(t - p))) {
        snprintf(msg, msgsz,
                 "set: bad argument '%s' (use values like x656667, "
                 "-s <text>, -f <file> or &v)",
                 p);
        return;
    }

    uint8_t vals[512];
    size_t n = parse_set_values(p, vals, sizeof(vals), err, sizeof(err));
    if (n == 0) {
        snprintf(msg, msgsz, "set: %s", err);
        return;
    }
    if (!hv_write(v, v->cursor, vals, n, err, sizeof(err))) {
        snprintf(msg, msgsz, "set: %s", err);
        return;
    }
    snprintf(msg, msgsz, "set %zu bytes at 0x%08" PRIX64 " (unsaved)", n,
             v->cursor);
}

/* save [file]：把未保存的修改写回磁盘，默认写回当前文件（原地修改）；
 * 指定其它文件时整文件另存，原文件的修改标记保留 */
static void cmd_save(HexView *v, const char *arg, char *msg, size_t msgsz)
{
    while (arg && isspace((unsigned char)*arg))
        arg++;
    if (arg && !*arg)
        arg = NULL;

    if (arg) {
        /* 旧的 :save <length> 已改成 :export <length>，这里给出提示 */
        const char *t = arg;
        while (*t && !isspace((unsigned char)*t))
            t++;
        size_t tn = (size_t)(t - arg);
        int reg = (tn == 2 && arg[0] == '&' &&
                   (arg[1] == 'v' || arg[1] == 'V'));
        if (reg || token_is_value(arg, tn)) {
            snprintf(msg, msgsz,
                     "save: use 'export <length>' to export a range, "
                     "':save [file]' writes changes back");
            return;
        }
    }

    char err[192];
    int in_place = hv_same_file(v, arg);
    int n = hv_modified(v);
    if (in_place && n == 0) {
        snprintf(msg, msgsz, "save: no modifications");
        return;
    }

    if (!hv_save(v, arg, err, sizeof(err))) {
        snprintf(msg, msgsz, "save: %s", err);
        return;
    }

    const char *target = arg ? arg : v->path;
    if (in_place)
        snprintf(msg, msgsz, "saved %d change(s) to %s", n, target);
    else if (n > 0)
        snprintf(msg, msgsz,
                 "saved to %s (original file still has %d unsaved change(s))",
                 target, n);
    else
        snprintf(msg, msgsz, "copied to %s (no modifications)", target);
}

static void cmd_utf8(HexView *v, const char *arg, char *msg, size_t msgsz)
{
    uint64_t n = 0;
    if (!arg || !*arg || !parse_num(v, arg, &n) || n == 0) {
        snprintf(msg, msgsz, "utf8: need positive <length>");
        return;
    }
    uint64_t len = n;
    uint64_t remain = (v->cursor < v->file_size) ? (v->file_size - v->cursor) : 0;
    if (remain == 0) {
        snprintf(msg, msgsz, "utf8: at end of file");
        return;
    }
    if (len > remain)
        len = remain;
    if (len > MAX_UTF8_LEN)
        len = MAX_UTF8_LEN;

    char text[400];
    char cps[240];
    size_t tn = 0, cn = 0;
    int invalid = 0;
    int nonascii = 0; /* 非 ASCII 字符数 */
    int listed = 0;   /* 已列入码点列表的字符数 */
    int truncated = 0;
    text[0] = '\0';
    cps[0] = '\0';

    uint64_t i = 0;
    while (i < len) {
        uint8_t bb[4];
        int avail = 0;
        while (avail < 4 && i + (uint64_t)avail < len) {
            if (!hv_byte(v, v->cursor + i + (uint64_t)avail, &bb[avail]))
                break;
            avail++;
        }
        if (avail == 0)
            break;

        uint32_t cp = 0;
        int used = utf8_decode(bb, avail, &cp);
        if (used == 0 || used > avail) {
            cp = 0xFFFDu;
            used = 1;
            invalid++;
        }
        i += (uint64_t)used;

        if (tn < sizeof(text) - 8) {
            char enc[4];
            size_t en = utf8_encode(cp, enc);
            if (tn + en < sizeof(text)) {
                memcpy(text + tn, enc, en);
                tn += en;
                text[tn] = '\0';
            }
        } else {
            truncated = 1;
        }

        /* 码点列表只收录非 ASCII 字符：ASCII 字符从文本本身就能看出，
         * 全部列出只会把提示行占满（纯 ASCII 文本因此不再附带码点列表） */
        if (cp > 0x7Fu) {
            nonascii++;
            if (listed < 10 && cn < sizeof(cps) - 16) {
                int w = snprintf(cps + cn, sizeof(cps) - cn, " U+%04" PRIX32,
                                 cp);
                if (w > 0)
                    cn += (size_t)w;
                listed++;
            }
        }
    }

    /* 非 ASCII 字符超出列表上限时用 ... 表示还有更多 */
    if (nonascii > listed && cn + 5 < sizeof(cps)) {
        memcpy(cps + cn, " ...", 5);
        cn += 4;
    }

    char extra[64];
    extra[0] = '\0';
    size_t e = 0;
    if (invalid)
        e += (size_t)snprintf(extra + e, sizeof(extra) - e, "  invalid=%d", invalid);
    if (truncated && e < sizeof(extra))
        snprintf(extra + e, sizeof(extra) - e, "  ...");

    snprintf(msg, msgsz, "utf8[%" PRIu64 "]: \"%s\"%s%s", len, text, cps, extra);
}

/* 写暂存器 v 并生成提示信息 */
static void v_store(HexView *v, int64_t val, char *msg, size_t msgsz)
{
    v->v_reg = val;
    if (val >= 0)
        snprintf(msg, msgsz, "v = %lld  (0x%llX)", (long long)val,
                 (unsigned long long)val);
    else
        snprintf(msg, msgsz, "v = %lld", (long long)val);
}

static void exec_command(HexView *v, const char *line, char *msg, size_t msgsz,
                         int *quit)
{
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", line ? line : "");

    char *p = buf;
    while (isspace((unsigned char)*p))
        p++;
    if (!*p)
        return; /* 空指令 */

    /* /pattern —— vi 风格的直接搜索 */
    if (*p == '/') {
        do_search(v, p + 1, msg, msgsz);
        return;
    }

    char *cmd = p;
    while (*p && !isspace((unsigned char)*p))
        p++;

    char *arg = NULL;
    if (*p) {
        *p++ = '\0';
        while (isspace((unsigned char)*p))
            p++;
        arg = p;
        /* 去掉尾部空白 */
        size_t n = strlen(arg);
        while (n > 0 && isspace((unsigned char)arg[n - 1]))
            arg[--n] = '\0';
        if (!*arg)
            arg = NULL;
    }

    /* q! / quit! 强制退出；q / quit 在有未保存修改时拦截一次 */
    if (!strcmp(cmd, "q!") || !strcmp(cmd, "quit!")) {
        *quit = 1;
        return;
    }
    if (!strcmp(cmd, "q") || !strcmp(cmd, "quit")) {
        if (hv_modified(v) > 0) {
            snprintf(msg, msgsz,
                     "unsaved changes: ':save' writes them, 'q!' discards "
                     "them");
            return;
        }
        *quit = 1;
        return;
    }

    if (!strcmp(cmd, "help") || !strcmp(cmd, "?")) {
        snprintf(msg, msgsz,
                 "set <vals>/&v/-s/-f | save [file] | export <n> | "
                 "goto <off> | /<pat> | mark <n> | unmark | v [val] | "
                 "utf8 <n> | help | q");
        return;
    }

    if (!strcmp(cmd, "goto")) {
        if (!arg) {
            snprintf(msg, msgsz,
                     "goto: need <off> (+n -n && $ &+m &-m &i1..&u4 0x..)");
            return;
        }
        uint64_t off = 0;
        char err[160];
        if (!parse_offset(arg, v, &off, err, sizeof(err))) {
            snprintf(msg, msgsz, "goto: %s", err);
            return;
        }
        hv_goto(v, off);
        snprintf(msg, msgsz, "goto 0x%08" PRIX64 "  (cursor 0x%08" PRIX64 ")",
                 off, v->cursor);
        return;
    }

    if (!strcmp(cmd, "utf8")) {
        cmd_utf8(v, arg, msg, msgsz);
        return;
    }

    if (!strcmp(cmd, "set")) {
        cmd_set(v, arg, msg, msgsz);
        return;
    }

    if (!strcmp(cmd, "save")) {
        cmd_save(v, arg, msg, msgsz);
        return;
    }

    if (!strcmp(cmd, "export")) {
        cmd_export(v, arg, msg, msgsz);
        return;
    }

    if (!strcmp(cmd, "mark")) {
        uint64_t n = 0;
        if (!arg || !parse_num(v, arg, &n) || n == 0) {
            snprintf(msg, msgsz, "mark: need positive <len>");
            return;
        }
        int idx = hv_mark(v, n);
        if (idx < 0) {
            snprintf(msg, msgsz, "mark: no data at cursor");
            return;
        }
        const Mark *m = &v->marks[idx - 1];
        snprintf(msg, msgsz,
                 "mark #%d: 0x%08" PRIX64 "..0x%08" PRIX64 " (%" PRIu64
                 " bytes), %d total",
                 idx, m->start, m->start + m->len - 1, m->len, v->nmarks);
        return;
    }

    if (!strcmp(cmd, "unmark")) {
        int r = hv_unmark(v);
        if (r == 0) {
            snprintf(msg, msgsz, "unmark: no mark at cursor");
            return;
        }
        snprintf(msg, msgsz, "removed %d mark(s), %d left", r, v->nmarks);
        return;
    }

    /* v：写暂存器。不带参数 = 存光标位置（等价于快捷键 v）；
     * 带 &i1/&u4 等 = 存光标处读到的整数；否则存字面值 */
    if (!strcmp(cmd, "v") || !strcmp(cmd, "let")) {
        if (!arg) {
            v->v_reg = (int64_t)v->cursor;
        } else if (arg[0] == '&') {
            int64_t val = 0;
            char err[160];
            if (!parse_cursor_value(arg, v, &val, err, sizeof(err))) {
                snprintf(msg, msgsz, "v: %s", err);
                return;
            }
            v->v_reg = val;
        } else {
            char *end = NULL;
            long long val = strtoll(arg, &end, 0);
            if (end == arg) {
                snprintf(msg, msgsz, "v: bad value '%s'", arg);
                return;
            }
            while (isspace((unsigned char)*end))
                end++;
            if (*end) {
                snprintf(msg, msgsz, "v: bad value '%s'", arg);
                return;
            }
            v->v_reg = (int64_t)val;
        }

        v_store(v, v->v_reg, msg, msgsz);
        return;
    }

    if (!strcmp(cmd, "search") || !strcmp(cmd, "find")) {
        do_search(v, arg ? arg : "", msg, msgsz);
        return;
    }

    snprintf(msg, msgsz, "unknown command: %s   (try: help)", cmd);
}

/* 非交互式输出：把 [offset, offset+length) 按 hexdump 格式写到 out（无 ANSI） */
static void dump_range(HexView *v, uint64_t offset, uint64_t length, FILE *out)
{
    if (length == 0 || offset >= v->file_size)
        return;

    uint64_t end = offset + length;
    if (end < offset || end > v->file_size) /* 溢出或超出文件末尾 */
        end = v->file_size;

    for (uint64_t base = offset; base < end; base += HV_BYTES_PER_LINE) {
        fprintf(out, "%08" PRIX64 "  ", base);
        for (int i = 0; i < HV_BYTES_PER_LINE; i++) {
            uint64_t o = base + (uint64_t)i;
            uint8_t b = 0;
            if (o < end && hv_byte(v, o, &b))
                fprintf(out, "%02X ", b);
            else
                fputs("   ", out);
            if (i == HV_BYTES_PER_LINE / 2 - 1)
                fputc(' ', out);
        }
        fputs(" |", out);
        for (int i = 0; i < HV_BYTES_PER_LINE; i++) {
            uint64_t o = base + (uint64_t)i;
            uint8_t b = 0;
            if (o < end && hv_byte(v, o, &b))
                fputc((b >= 0x20 && b < 0x7e) ? (char)b : '.', out);
            else
                fputc(' ', out); /* 未请求的字节留空，区别于内容里的 0x00 */
        }
        fputs("|\n", out);
    }
}

/* ------------------------------------------------------------------ 主循环 */

int main(int argc, char **argv)
{
    /* Windows 的 argv 是系统 ANSI 代码页编码，先统一成 UTF-8（含中文文件名）；
     * 输出代码页也切到 UTF-8，之后打印的路径才不会乱码 */
    u8path_argv(argc, argv);
    term_output_utf8();

    int step = 1;
    const char *path = NULL;
    uint64_t start_offset = 0;
    uint64_t dump_len = 0;
    int have_length = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(stdout);
            return 0;
        }
        if (!strcmp(a, "-o") || !strcmp(a, "--offset")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "ihex: %s needs an argument\n", a);
                return 1;
            }
            if (!parse_size(argv[++i], &start_offset)) {
                fprintf(stderr, "ihex: bad offset value (use 1234 or 0x4D2)\n");
                return 1;
            }
            continue;
        }
        if (!strcmp(a, "-n") || !strcmp(a, "--length")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "ihex: %s needs an argument\n", a);
                return 1;
            }
            if (!parse_size(argv[++i], &dump_len)) {
                fprintf(stderr, "ihex: bad length value (use 64 or 0x40)\n");
                return 1;
            }
            have_length = 1;
            continue;
        }
        if (!strcmp(a, "-s") || !strcmp(a, "--step")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "ihex: %s needs an argument\n", a);
                return 1;
            }
            long n = 0;
            if (!parse_int(argv[++i], &n) || n < 1) {
                fprintf(stderr, "ihex: bad step value\n");
                return 1;
            }
            step = (int)n;
            continue;
        }
        if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "ihex: unknown option '%s'\n", a);
            usage(stderr);
            return 1;
        }
        if (path) {
            fprintf(stderr, "ihex: only one file is supported\n");
            return 1;
        }
        path = a;
    }

    if (!path) {
        usage(stderr);
        return 1;
    }

    HexView hv;
    if (hv_open(&hv, path, step) != 0) {
        fprintf(stderr, "ihex: cannot open '%s'\n", path);
        return 1;
    }

    /* 非交互式：直接按 hexdump 格式输出指定范围后退出（不初始化终端） */
    if (have_length) {
        if (dump_len > 0 &&
            (start_offset >= hv.file_size ||
             dump_len > hv.file_size - start_offset))
            fprintf(stderr,
                    "ihex: warning: requested range exceeds end of file, "
                    "output truncated\n");
        dump_range(&hv, start_offset, dump_len, stdout);
        hv_close(&hv);
        return 0;
    }

    /* 交互式：光标从 -o 指定的偏移开始 */
    hv_goto(&hv, start_offset);

    SB sb;
    sb_init(&sb);

    term_init();
    term_write("\x1b[2J\x1b[?25l", 10); /* 清屏并隐藏硬件光标 */

    int rows = 0, cols = 0;
    term_get_size(&rows, &cols);
    hv_resize(&hv, rows, cols);

    Mode mode = MODE_NORMAL;
    char cmdbuf[MAX_CMDBUF];
    char msg[MAX_MSG];
    cmdbuf[0] = '\0';
    msg[0] = '\0';
    int quit = 0;
    int help_mode = 0; /* help 独占一页，覆盖常规视图 */
    int help_top = 0;  /* help 页首个可见行号 */

    while (!quit) {
        int r = 0, c = 0;
        term_get_size(&r, &c);
        if (r != rows || c != cols) {
            rows = r;
            cols = c;
            hv_resize(&hv, rows, cols);
        }

        sb_clear(&sb);
        if (help_mode) {
            hv_render_text(&hv, &sb, HELP_TEXT, help_top,
                           " help page   esc / enter / q closes   "
                           "up/down/pgup/pgdn scroll");
        } else {
            hv_render(&hv, &sb, mode == MODE_COMMAND, cmdbuf, msg);
        }
        term_write(sb.data, sb.len);

        int ch = 0;
        unsigned mods = 0;
        Key k = term_read_key(&ch, &mods);
        if (k == KEY_NONE)
            break; /* 输入流不可用或已关闭（EOF） */
        msg[0] = '\0'; /* 每次按键后清除提示信息 */

        /* help 页：方向键 / 翻页键滚动，Esc / Enter / q 关闭。
         * 只认这几个明确的关闭键，其余一律忽略（包括解析异常的
         * KEY_OTHER 和转义序列的尾巴），避免误读的字节把页面关掉 */
        if (help_mode) {
            switch (k) {
            case KEY_UP:
                help_top--;
                break;
            case KEY_DOWN:
                help_top++;
                break;
            case KEY_PGUP:
                help_top -= rows > 0 ? rows : 1;
                break;
            case KEY_PGDN:
                help_top += rows > 0 ? rows : 1;
                break;
            case KEY_HOME:
                help_top = 0;
                break;
            case KEY_END:
                help_top = help_max_top(rows);
                break;
            case KEY_CTRL_C:
                quit = 1;
                break;
            case KEY_ESC:
            case KEY_ENTER:
                help_mode = 0;
                break;
            case KEY_CHAR:
                if ((ch == 'q' || ch == 'Q') && !(mods & MOD_ALT))
                    help_mode = 0;
                break;
            default: /* KEY_OTHER、←/→ 等：忽略 */
                break;
            }
            if (help_top < 0)
                help_top = 0;
            if (help_top > help_max_top(rows))
                help_top = help_max_top(rows);
            continue;
        }

        if (mode == MODE_NORMAL) {
            switch (k) {
            case KEY_UP:
                hv_move_lines(&hv, -1);
                break;
            case KEY_DOWN:
                hv_move_lines(&hv, 1);
                break;
            case KEY_LEFT:
                hv_move_cursor(&hv, -1);
                break;
            case KEY_RIGHT:
                hv_move_cursor(&hv, 1);
                break;
            case KEY_PGUP:
                hv_page(&hv, -1);
                break;
            case KEY_PGDN:
                hv_page(&hv, 1);
                break;
            case KEY_HOME:
                hv_line_home(&hv);
                break;
            case KEY_END:
                hv_line_end(&hv);
                break;
            case KEY_CTRL_C:
                quit = 1;
                break;
            case KEY_CHAR:
                if (mods & MOD_ALT) {
                    /* Alt+n：搜索上一个匹配 */
                    if (ch == 'n')
                        search_repeat(&hv, 1, msg, sizeof(msg));
                } else if (ch == 'q') {
                    /* 有未保存修改时先提示一次，q! 才直接丢弃退出 */
                    if (hv_modified(&hv) > 0)
                        snprintf(msg, sizeof(msg),
                                 "unsaved changes: ':save' writes them, "
                                 "'q!' discards them");
                    else
                        quit = 1;
                } else if (ch == ':') {
                    mode = MODE_COMMAND;
                    cmdbuf[0] = '\0';
                } else if (ch == '/') {
                    mode = MODE_COMMAND;
                    cmdbuf[0] = '/';
                    cmdbuf[1] = '\0';
                } else if (ch == 's') {
                    hv.signed_mode = !hv.signed_mode;
                    snprintf(msg, sizeof(msg), "status bar: %s int16/int32",
                             hv.signed_mode ? "signed" : "unsigned");
                } else if (ch == 'e') {
                    hv.big_endian = !hv.big_endian;
                    snprintf(msg, sizeof(msg), "byte order: %s endian",
                             hv.big_endian ? "big" : "little");
                } else if (ch == 'v') {
                    v_store(&hv, (int64_t)hv.cursor, msg, sizeof(msg));
                } else if (ch == 'n') {
                    search_repeat(&hv, 0, msg, sizeof(msg));
                } else if (ch == 'N') {
                    /* N 等价于 Alt+n：搜索上一个 */
                    search_repeat(&hv, 1, msg, sizeof(msg));
                }
                break;
            default:
                break;
            }
        } else { /* MODE_COMMAND */
            switch (k) {
            case KEY_ENTER: {
                /* :help / :? 打开独立帮助页；其余指令走 exec_command */
                char hbuf[MAX_CMDBUF];
                snprintf(hbuf, sizeof(hbuf), "%s", cmdbuf);
                size_t hn = strlen(hbuf);
                while (hn > 0 && isspace((unsigned char)hbuf[hn - 1]))
                    hbuf[--hn] = '\0';
                const char *hp = hbuf;
                while (isspace((unsigned char)*hp))
                    hp++;
                if (!strcmp(hp, "help") || !strcmp(hp, "?")) {
                    help_mode = 1;
                    help_top = 0;
                } else {
                    exec_command(&hv, cmdbuf, msg, sizeof(msg), &quit);
                }
                mode = MODE_NORMAL;
                cmdbuf[0] = '\0';
                break;
            }
            case KEY_ESC:
                mode = MODE_NORMAL;
                cmdbuf[0] = '\0';
                break;
            case KEY_BACKSPACE: {
                size_t n = strlen(cmdbuf);
                if (n > 0)
                    cmdbuf[n - 1] = '\0';
                break;
            }
            case KEY_CTRL_C:
                quit = 1;
                break;
            case KEY_CHAR: {
                if (mods & MOD_ALT)
                    break; /* 忽略 Alt+字符，避免把快捷键混进指令行 */
                size_t n = strlen(cmdbuf);
                if (n + 1 < sizeof(cmdbuf)) {
                    cmdbuf[n] = (char)ch;
                    cmdbuf[n + 1] = '\0';
                }
                break;
            }
            default:
                break;
            }
        }
    }

    term_write("\x1b[?25h\x1b[0m", 10);
    term_shutdown();
    sb_free(&sb);
    hv_close(&hv);
    return 0;
}
