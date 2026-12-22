#ifndef IHEX_TERM_H
#define IHEX_TERM_H

#include <stddef.h>

typedef enum {
    KEY_NONE = 0,
    KEY_CHAR,       /* 可打印字符，通过 *ch 返回 */
    KEY_UP,
    KEY_DOWN,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_PGUP,
    KEY_PGDN,
    KEY_HOME,
    KEY_END,
    KEY_ENTER,
    KEY_ESC,
    KEY_BACKSPACE,
    KEY_CTRL_C,
    KEY_OTHER
} Key;

/* 修饰键（term_read_key 的 *mods 位标志） */
#define MOD_ALT   0x01u
#define MOD_CTRL  0x02u
#define MOD_SHIFT 0x04u

/* 初始化终端（原始输入模式、ANSI 输出、UTF-8 代码页） */
void term_init(void);
void term_shutdown(void);

/* 把控制台输出代码页切到 UTF-8（POSIX 下为空操作），保证带路径的错误信息
 * 也能正确显示中文；原代码页在退出时还原。可在 term_init 之前调用。 */
void term_output_utf8(void);

/* 获取当前终端可见区域尺寸 */
void term_get_size(int *rows, int *cols);

/* 阻塞读取一个按键；
 * 若为 KEY_CHAR 则 *ch 为可打印字符，*mods 为修饰键位（可为 NULL） */
Key term_read_key(int *ch, unsigned *mods);

/* 一次性写出一帧画面 */
void term_write(const char *data, size_t len);

#endif /* IHEX_TERM_H */
