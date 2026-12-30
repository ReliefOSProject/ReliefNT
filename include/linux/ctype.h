/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_CTYPE_H
#define _LINUX_CTYPE_H

extern const unsigned char _ctype[];
#define _U  0x01
#define _L  0x02
#define _D  0x04
#define _C  0x08
#define _P  0x10
#define _S  0x20
#define _X  0x40
#define _SP 0x80
#define __ismask(c) (_ctype[(unsigned char)(c)])
#define isalnum(c)  (!!(__ismask(c) & (_D | _L | _U)))
#define isalpha(c)  (!!(__ismask(c) & (_L | _U)))
#define iscntrl(c)  (!!(__ismask(c) & _C))
#define isdigit(c)  ((unsigned int)(c) - '0' < 10)
#define isgraph(c)  (!!(__ismask(c) & (_P | _L | _U | _D)))
#define islower(c)  (!!(__ismask(c) & _L))
#define isprint(c)  (!!(__ismask(c) & (_SP | _P | _D | _L | _U)))
#define ispunct(c)  (!!(__ismask(c) & _P))
#define isspace(c)  (!!(__ismask(c) & _S))
#define isupper(c)  (!!(__ismask(c) & _U))
#define isxdigit(c) (!!(__ismask(c) & (_D | _X)))
#define isascii(c)  ((unsigned char)(c) < 128)
#define toascii(c)  ((c) & 127)
static inline unsigned char __tolower(unsigned char c) { return isupper(c) ? c + 32 : c; }
static inline unsigned char __toupper(unsigned char c) { return islower(c) ? c - 32 : c; }
static inline char _tolower(const char c) { return c | 32; }
#define tolower(c) __tolower(c)
#define toupper(c) __toupper(c)
#endif
