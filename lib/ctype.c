/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/ctype.h>
#include <linux/export.h>

const unsigned char _ctype[256] = {
    [0 ... 8] = _C, [9 ... 13] = _S | _C, [14 ... 31] = _C,
    [32] = _S | _SP, [33 ... 47] = _P, [48 ... 57] = _D, [58 ... 64] = _P,
    ['A' ... 'F'] = _U | _X, ['G' ... 'Z'] = _U, [91 ... 96] = _P,
    ['a' ... 'f'] = _L | _X, ['g' ... 'z'] = _L, [123 ... 126] = _P, [127] = _C,
    [160] = _S | _SP, [161 ... 191] = _P, [192 ... 214] = _U, [215] = _P,
    [216 ... 222] = _U, [223 ... 246] = _L, [247] = _P, [248 ... 255] = _L,
};
EXPORT_SYMBOL(_ctype);
