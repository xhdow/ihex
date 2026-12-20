#ifndef IHEX_SB_H
#define IHEX_SB_H

#include <stddef.h>

/* 简单的动态字符串缓冲区（string builder） */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} SB;

void sb_init(SB *sb);
void sb_free(SB *sb);
void sb_clear(SB *sb);
void sb_putc(SB *sb, char c);
void sb_puts(SB *sb, const char *s);
void sb_putn(SB *sb, const char *s, size_t n);
void sb_printf(SB *sb, const char *fmt, ...);

#endif /* IHEX_SB_H */
