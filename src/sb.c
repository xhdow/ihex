#include "sb.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int sb_reserve(SB *sb, size_t extra)
{
    if (sb->len + extra + 1 <= sb->cap)
        return 1;

    size_t cap = sb->cap ? sb->cap : 256;
    while (cap < sb->len + extra + 1)
        cap *= 2;

    char *p = (char *)realloc(sb->data, cap);
    if (!p)
        return 0;
    sb->data = p;
    sb->cap = cap;
    return 1;
}

void sb_init(SB *sb)
{
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

void sb_free(SB *sb)
{
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

void sb_clear(SB *sb)
{
    sb->len = 0;
    if (sb->data)
        sb->data[0] = '\0';
}

void sb_putc(SB *sb, char c)
{
    if (!sb_reserve(sb, 1))
        return;
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

void sb_putn(SB *sb, const char *s, size_t n)
{
    if (!s || n == 0)
        return;
    if (!sb_reserve(sb, n))
        return;
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

void sb_puts(SB *sb, const char *s)
{
    if (s)
        sb_putn(sb, s, strlen(s));
}

void sb_printf(SB *sb, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;

    if ((size_t)n < sizeof(tmp)) {
        sb_putn(sb, tmp, (size_t)n);
        return;
    }

    /* 输出超过临时缓冲区，分配足够空间后重试 */
    char *big = (char *)malloc((size_t)n + 1);
    if (!big)
        return;
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    sb_putn(sb, big, (size_t)n);
    free(big);
}
