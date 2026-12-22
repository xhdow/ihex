#ifndef IHEX_U8PATH_H
#define IHEX_U8PATH_H

#include <stddef.h>
#include <stdio.h>

/* 路径统一按 UTF-8 处理。
 *
 * Windows 下 CRT 交给 main() 的 argv 是「系统 ANSI 代码页」编码（中文 Windows
 * 为 GBK），而程序的控制台输出是 UTF-8，直接显示 argv 里的文件名就是乱码；
 * 而且 ACP 装不下的字符在 argv 阶段就已经丢了。所以这里：
 *   1. u8path_argv()      从宽字符命令行重新解析参数，就地改写成 UTF-8；
 *   2. u8path_fopen()     按 UTF-8 路径打开文件（内部走宽字符接口）；
 *   3. u8path_fullpath()  按 UTF-8 路径求绝对路径。
 * POSIX 上文件名本来就是字节串，三个函数都是直接透传。 */

/* 把 argv[1..argc-1] 就地改写为 UTF-8（argv[0] 不用，保持原样）。
 * 必须在解析参数之前调用；改写后的字符串由进程持有到退出。 */
void u8path_argv(int argc, char **argv);

/* 按 UTF-8 路径打开文件；路径不是合法 UTF-8 时退回系统 ANSI 编码（fopen） */
FILE *u8path_fopen(const char *path, const char *mode);

/* UTF-8 路径的绝对路径：成功写入 buf 并返回 buf，失败返回 NULL */
char *u8path_fullpath(const char *path, char *buf, size_t sz);

#endif
