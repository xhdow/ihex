#ifndef IHEX_HEXVIEW_H
#define IHEX_HEXVIEW_H

#include <stdint.h>
#include <stdio.h>

#include "sb.h"

#define HV_BYTES_PER_LINE 16

/* 按需加载的块缓存大小（2 的幂）：既用于 hv_byte 的块缓存，
 * 也作为搜索时的扫描缓冲（一次读入一段，块内用指针直接匹配） */
#define HV_CACHE_SIZE (1024u * 1024u)

/* 标记区域：从 start 开始的 len 个字节 */
typedef struct {
    uint64_t start;
    uint64_t len;
} Mark;

/* 未保存的修改：data 覆盖文件中 [start, start+len) 的内容。
 * 列表按 start 排序、互不重叠、互不相邻（相邻区间会被合并） */
typedef struct {
    uint64_t start;
    uint64_t len;
    uint8_t *data;
} Edit;

typedef struct {
    FILE *fp;
    char *path;
    uint64_t file_size;
    uint64_t cursor;      /* 光标所在字节偏移 */
    uint64_t view_start;  /* 首个可见字节偏移（16 字节对齐） */
    int step;             /* 上下键每次移动的行数 */
    int rows, cols;       /* 终端尺寸 */
    int data_rows;        /* 数据区行数 = rows - 3 */
    int signed_mode;      /* 状态栏 int16/int32 显示有符号(1)/无符号(0) */
    int big_endian;       /* 字节序：0 = little endian（默认），1 = big endian */
    int64_t v_reg;        /* 暂存器 v（命令可用 &v 引用） */

    /* 上次搜索的模式，供 n / alt+n 重复搜索 */
    uint8_t last_pat[512];
    size_t last_pat_len;
    int last_pat_nocase;
    int last_pat_hex;
    int has_last_pat;

    /* mark 列表 */
    Mark *marks;
    int nmarks;
    int marks_cap;

    /* 未保存的修改（原地覆盖，不改变文件长度） */
    Edit *edits;
    int nedits;
    int edits_cap;

    /* 按需加载的块缓存（不整文件读入内存） */
    uint8_t *cache;
    uint64_t cache_start;
    size_t cache_len;
} HexView;

int hv_open(HexView *v, const char *path, int step);
void hv_close(HexView *v);

void hv_resize(HexView *v, int rows, int cols);
void hv_ensure_visible(HexView *v);

/* 按字节移动光标（可为负） */
void hv_move_cursor(HexView *v, int64_t delta);
/* 按 step 行数移动光标（dir = -1 / +1） */
void hv_move_lines(HexView *v, int dir);
/* 翻页（光标随视口一起移动） */
void hv_page(HexView *v, int dir);
/* 跳转到指定偏移（视口居中显示该位置） */
void hv_goto(HexView *v, uint64_t offset);
/* 行首 / 行尾 */
void hv_line_home(HexView *v);
void hv_line_end(HexView *v);

/* 读取偏移 off 处的一个字节；超出文件返回 0 */
int hv_byte(HexView *v, uint64_t off, uint8_t *out);

/* ---- mark ---- */
/* 在光标处标记 len 个字节，返回新 mark 序号（1 起），失败返回 -1 */
int hv_mark(HexView *v, uint64_t len);
/* 清除包含光标的所有 mark，返回清除数量 */
int hv_unmark(HexView *v);
/* 偏移 off 是否落在某个 mark 内 */
int hv_mark_at(const HexView *v, uint64_t off);
/* 找到第一个 start > / < cursor 的 mark，返回 1 并输出其起始偏移 */
int hv_next_mark(const HexView *v, int forward, uint64_t *out);

/* ---- 修改 / 保存 ---- */
/* 用 data 覆盖 [off, off+len)（不改变文件长度）。数据只写入内存中的
 * 修改区，需 :save 才落到磁盘。越界或内存不足返回 0 并写入 err */
int hv_write(HexView *v, uint64_t off, const uint8_t *data, size_t len,
             char *err, size_t errsz);
/* 用 val 填充 [off, off+len)，语义同 hv_write */
int hv_fill(HexView *v, uint64_t off, uint64_t len, uint8_t val, char *err,
            size_t errsz);
/* 偏移 off 是否落在未保存的修改内 */
int hv_modified_at(const HexView *v, uint64_t off);
/* 未保存的修改区间数（0 = 与磁盘一致） */
int hv_modified(const HexView *v);
/* path 与当前文件是否指向同一个文件（NULL = 当前文件） */
int hv_same_file(const HexView *v, const char *path);
/* 把修改写入 path（NULL = 当前文件）。写入当前文件成功后清除修改标记；
 * 写入其它文件时保留标记（原文件仍未保存）。失败返回 0 并写入 err */
int hv_save(HexView *v, const char *path, char *err, size_t errsz);

/* ---- 搜索 ---- */
/* 在 [start, end) 内查找 pat，找到返回 1 并输出偏移；
 * nocase = 1 时按不区分大小写比较（仅用于 ASCII 模式） */
int hv_find(HexView *v, const uint8_t *pat, size_t plen, uint64_t start,
            uint64_t end, int nocase, uint64_t *out);
/* 同上，但返回 [start, end) 内最后一个（偏移最大的）匹配 */
int hv_find_last(HexView *v, const uint8_t *pat, size_t plen, uint64_t start,
                 uint64_t end, int nocase, uint64_t *out);

/* ---- 整数读取 ---- */
/* 从光标处按当前字节序读取 nbytes（1/2/4）字节的整数；
 * is_signed 时做符号扩展。字节不足返回 0 */
int hv_read_int(HexView *v, int nbytes, int is_signed, int64_t *out);

/* ---- 显示宽度 ---- */
/* 计算 UTF-8 字符串的终端显示宽度（ANSI 转义宽度按 0，CJK 按 2 列） */
int hv_str_width(const char *s);

/* 渲染一帧到 sb（含 ANSI 控制序列） */
void hv_render(HexView *v, SB *sb, int cmd_mode, const char *cmd, const char *msg);

/* 渲染一页纯文本（help 用）：从 text 的第 first_line 行开始，
 * 每行按显示宽度裁剪到 cols；footer 非 NULL 时独占最后一行 */
void hv_render_text(HexView *v, SB *sb, const char *text, int first_line,
                    const char *footer);

#endif /* IHEX_HEXVIEW_H */
