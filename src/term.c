#include "term.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

static HANDLE g_in = INVALID_HANDLE_VALUE;
static HANDLE g_out = INVALID_HANDLE_VALUE;
static DWORD g_old_in_mode = 0;
static DWORD g_old_out_mode = 0;
static int g_have_in = 0;
static int g_have_out = 0;

void term_init(void)
{
    g_in = GetStdHandle(STD_INPUT_HANDLE);
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);

    DWORD mode;
    if (GetConsoleMode(g_in, &mode)) {
        g_old_in_mode = mode;
        g_have_in = 1;
        DWORD nm = mode;
        nm &= ~(ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT);
        SetConsoleMode(g_in, nm);
    }
    if (GetConsoleMode(g_out, &mode)) {
        g_old_out_mode = mode;
        g_have_out = 1;
        SetConsoleMode(g_out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
    SetConsoleOutputCP(CP_UTF8);
}

void term_shutdown(void)
{
    if (g_have_in)
        SetConsoleMode(g_in, g_old_in_mode);
    if (g_have_out)
        SetConsoleMode(g_out, g_old_out_mode);
    if (g_have_out) {
        DWORD written;
        WriteFile(g_out, "\x1b[?25h", 6, &written, NULL);
    }
    SetConsoleOutputCP(GetOEMCP());
}

void term_get_size(int *rows, int *cols)
{
    *rows = 24;
    *cols = 80;
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(g_out, &info)) {
        int r = info.srWindow.Bottom - info.srWindow.Top + 1;
        int c = info.srWindow.Right - info.srWindow.Left + 1;
        if (r > 0)
            *rows = r;
        if (c > 0)
            *cols = c;
    }
}

Key term_read_key(int *ch, unsigned *mods)
{
    if (ch)
        *ch = 0;
    if (mods)
        *mods = 0;

    for (;;) {
        INPUT_RECORD rec;
        DWORD n = 0;
        if (!ReadConsoleInputA(g_in, &rec, 1, &n) || n == 0)
            return KEY_NONE;
        if (rec.EventType != KEY_EVENT)
            continue;
        if (!rec.Event.KeyEvent.bKeyDown)
            continue;

        const KEY_EVENT_RECORD *ke = &rec.Event.KeyEvent;
        WORD vk = ke->wVirtualKeyCode;
        DWORD st = ke->dwControlKeyState;

        unsigned m = 0;
        if (st & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED))
            m |= MOD_ALT;
        if (st & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED))
            m |= MOD_CTRL;
        if (st & SHIFT_PRESSED)
            m |= MOD_SHIFT;
        if (mods)
            *mods = m;

        switch (vk) {
        case VK_UP:
            return KEY_UP;
        case VK_DOWN:
            return KEY_DOWN;
        case VK_LEFT:
            return KEY_LEFT;
        case VK_RIGHT:
            return KEY_RIGHT;
        case VK_PRIOR:
            return KEY_PGUP;
        case VK_NEXT:
            return KEY_PGDN;
        case VK_HOME:
            return KEY_HOME;
        case VK_END:
            return KEY_END;
        case VK_RETURN:
            return KEY_ENTER;
        case VK_ESCAPE:
            return KEY_ESC;
        case VK_BACK:
            return KEY_BACKSPACE;
        default:
            break;
        }

        if ((m & MOD_CTRL) && (vk == 'C' || vk == 'c'))
            return KEY_CTRL_C;

        int c = (unsigned char)ke->uChar.AsciiChar;
        if (c >= 32 && c < 127) {
            if (ch)
                *ch = c;
            return KEY_CHAR;
        }
        /* Alt + 字母：控制台下 Alt+n 的 AsciiChar 常为 0，改用虚拟键补出字符 */
        if ((m & MOD_ALT) && vk >= 'A' && vk <= 'Z') {
            if (ch)
                *ch = vk + ('a' - 'A');
            return KEY_CHAR;
        }
        return KEY_OTHER;
    }
}

void term_write(const char *data, size_t len)
{
    if (!data || len == 0)
        return;
    DWORD written = 0;
    while (written < (DWORD)len) {
        DWORD w = 0;
        if (!WriteFile(g_out, data + written, (DWORD)len - written, &w, NULL) || w == 0)
            break;
        written += w;
    }
}

#else /* POSIX */

#include <poll.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>

static struct termios g_old_tio;
static int g_have_tio = 0;

void term_init(void)
{
    if (!isatty(STDIN_FILENO))
        return;
    if (tcgetattr(STDIN_FILENO, &g_old_tio) != 0)
        return;

    struct termios raw = g_old_tio;
    raw.c_iflag &= ~(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
    raw.c_oflag &= ~OPOST;
    raw.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0)
        g_have_tio = 1;
}

void term_shutdown(void)
{
    if (g_have_tio)
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_old_tio);
    ssize_t w = write(STDOUT_FILENO, "\x1b[?25h", 6);
    (void)w;
}

void term_get_size(int *rows, int *cols)
{
    *rows = 24;
    *cols = 80;
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        if (ws.ws_row > 0)
            *rows = ws.ws_row;
        if (ws.ws_col > 0)
            *cols = ws.ws_col;
    }
}

static int read_byte(unsigned char *b, int timeout_ms)
{
    struct pollfd pfd;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    int r = poll(&pfd, 1, timeout_ms);
    if (r <= 0)
        return 0;
    ssize_t n = read(STDIN_FILENO, b, 1);
    return n == 1;
}

static Key read_escape(int *ch, unsigned *mods)
{
    unsigned char b;
    if (!read_byte(&b, 30))
        return KEY_ESC;
    if (b != '[' && b != 'O') {
        /* ESC + 可打印字符 = Alt + 字符 */
        if (b >= 32 && b < 127) {
            if (ch)
                *ch = b;
            if (mods)
                *mods = MOD_ALT;
            return KEY_CHAR;
        }
        if (mods)
            *mods = 0;
        return KEY_OTHER;
    }

    unsigned char seq[8];
    int len = 0;
    while (len < (int)sizeof(seq)) {
        if (!read_byte(&b, 30))
            break;
        seq[len++] = b;
        if (b >= 0x40 && b <= 0x7E)
            break;
    }
    if (len == 0)
        return KEY_OTHER;

    unsigned char last = seq[len - 1];
    switch (last) {
    case 'A':
        return KEY_UP;
    case 'B':
        return KEY_DOWN;
    case 'C':
        return KEY_RIGHT;
    case 'D':
        return KEY_LEFT;
    case 'H':
        return KEY_HOME;
    case 'F':
        return KEY_END;
    case '5':
        return KEY_PGUP;
    case '6':
        return KEY_PGDN;
    default:
        return KEY_OTHER;
    }
}

Key term_read_key(int *ch, unsigned *mods)
{
    if (ch)
        *ch = 0;
    if (mods)
        *mods = 0;

    unsigned char b;
    if (!read_byte(&b, -1))
        return KEY_NONE;

    if (b == 0x1b)
        return read_escape(ch, mods);
    if (b == '\r' || b == '\n')
        return KEY_ENTER;
    if (b == 0x7f || b == '\b')
        return KEY_BACKSPACE;
    if (b == 3)
        return KEY_CTRL_C;
    if (b >= 32 && b < 127) {
        if (ch)
            *ch = b;
        return KEY_CHAR;
    }
    return KEY_OTHER;
}

void term_write(const char *data, size_t len)
{
    if (!data || len == 0)
        return;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(STDOUT_FILENO, data + off, len - off);
        if (n <= 0)
            break;
        off += (size_t)n;
    }
}

#endif /* _WIN32 */
