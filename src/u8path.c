/* 与 hexview.c 同理：Linux 上显式打开完整接口，保证 realpath() 有声明。
 * 特征测试宏必须写在任何系统头文件之前。 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif

#include "u8path.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <shellapi.h>

/* UTF-8 -> UTF-16。不是合法 UTF-8 或内存不足返回 0（*out 保持 NULL） */
static int u8_to_wide(const char *s, wchar_t **out)
{
    *out = NULL;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    if (n <= 0)
        return 0;
    wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!w)
        return 0;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n) <= 0) {
        free(w);
        return 0;
    }
    *out = w;
    return 1;
}

/* UTF-16 -> UTF-8，失败返回 NULL */
static char *wide_to_u8(const wchar_t *w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0)
        return NULL;
    char *s = (char *)malloc((size_t)n);
    if (!s)
        return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL) <= 0) {
        free(s);
        return NULL;
    }
    return s;
}

void u8path_argv(int argc, char **argv)
{
    if (argc <= 1)
        return;

    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv)
        return;

    /* 两套解析结果不一致时保持原样，宁可显示乱码也不能让参数错位 */
    if (wargc == argc) {
        for (int i = 1; i < argc; i++) {
            char *u8 = wide_to_u8(wargv[i]);
            if (u8)
                argv[i] = u8; /* 旧字符串由 CRT 持有，无需释放 */
        }
    }
    LocalFree(wargv);
}

FILE *u8path_fopen(const char *path, const char *mode)
{
    if (!path || !mode)
        return NULL;

    wchar_t *wp = NULL;
    wchar_t *wm = NULL;
    if (u8_to_wide(path, &wp) && u8_to_wide(mode, &wm)) {
        FILE *f = _wfopen(wp, wm);
        free(wp);
        free(wm);
        return f;
    }
    free(wp);
    free(wm);
    /* 不是合法 UTF-8：按调用方原本的字节（系统 ANSI 编码）打开 */
    return fopen(path, mode);
}

char *u8path_fullpath(const char *path, char *buf, size_t sz)
{
    if (!path || !buf || sz == 0)
        return NULL;

    wchar_t *wp = NULL;
    if (u8_to_wide(path, &wp)) {
        wchar_t *wabs = _wfullpath(NULL, wp, 0);
        free(wp);
        if (!wabs)
            return NULL;
        char *u8 = wide_to_u8(wabs);
        free(wabs);
        if (!u8)
            return NULL;
        size_t n = strlen(u8);
        if (n >= sz) { /* 放不下：按失败处理，调用方会退化成「不是同一个文件」 */
            free(u8);
            return NULL;
        }
        memcpy(buf, u8, n + 1);
        free(u8);
        return buf;
    }
    /* 非法 UTF-8：按系统 ANSI 编码解析 */
    return _fullpath(buf, path, sz);
}

#else /* POSIX */

void u8path_argv(int argc, char **argv)
{
    (void)argc;
    (void)argv;
}

FILE *u8path_fopen(const char *path, const char *mode)
{
    return fopen(path, mode);
}

char *u8path_fullpath(const char *path, char *buf, size_t sz)
{
    if (!path || !buf || sz == 0)
        return NULL;

    /* realpath(path, NULL) 由 POSIX.1-2008 提供：返回 malloc 的绝对路径。
     * 不直接用 realpath(path, buf) —— 它最多写 PATH_MAX 字节，不看 sz，
     * 调用方给的缓冲区比 PATH_MAX 小时会越界 */
    char *abs = realpath(path, NULL);
    if (!abs)
        return NULL;
    size_t n = strlen(abs);
    if (n >= sz) { /* 放不下：与 Windows 分支一致，按失败处理 */
        free(abs);
        return NULL;
    }
    memcpy(buf, abs, n + 1);
    free(abs);
    return buf;
}

#endif
