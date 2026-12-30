/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/tty.h>

static const uint32_t rates[] = {
    0, 50, 75, 110, 134, 150, 200, 300, 600, 1200, 1800, 2400,
    4800, 9600, 19200, 38400, 0, 57600, 115200, 230400, 460800,
    500000, 576000, 921600, 1000000, 1152000, 1500000, 2000000,
    2500000, 3000000, 3500000, 4000000,
};

static speed_t decode_baud(tcflag_t encoding, speed_t custom)
{
    if (encoding == BOTHER) return custom;
    unsigned int index = encoding & 15;
    if (encoding & CBAUDEX) index += 16;
    return rates[index];
}

speed_t tty_termios_baud_rate(const struct ktermios *termios)
{
    return decode_baud(termios->c_cflag & CBAUD, termios->c_ospeed);
}
EXPORT_SYMBOL(tty_termios_baud_rate);

speed_t tty_termios_input_baud_rate(const struct ktermios *termios)
{
    tcflag_t input = (termios->c_cflag & CIBAUD) >> IBSHIFT;
    return input ? decode_baud(input, termios->c_ispeed) : tty_termios_baud_rate(termios);
}
EXPORT_SYMBOL(tty_termios_input_baud_rate);

static tcflag_t baud_code(speed_t speed, bool exact)
{
    unsigned int tolerance = exact ? 0 : speed / 50;
    for (unsigned int i = 0; i < sizeof(rates) / sizeof(rates[0]); ++i) {
        unsigned int diff = speed > rates[i] ? speed - rates[i] : rates[i] - speed;
        if (diff <= tolerance) return i < 16 ? i : (i - 16) | CBAUDEX;
    }
    return BOTHER;
}

void tty_termios_encode_baud_rate(struct ktermios *termios, speed_t input, speed_t output)
{
    tcflag_t old = termios->c_cflag;
    if (!output) input = 0;
    termios->c_ospeed = output;
    termios->c_ispeed = input;
    tcflag_t in = baud_code(input, (old & CIBAUD) == (BOTHER << IBSHIFT));
    tcflag_t out = baud_code(output, (old & CBAUD) == BOTHER);
    termios->c_cflag = (old & ~(CBAUD | CIBAUD)) | out;
    if (input != output || (old & CIBAUD)) termios->c_cflag |= in << IBSHIFT;
}
EXPORT_SYMBOL_GPL(tty_termios_encode_baud_rate);

void tty_encode_baud_rate(struct tty_struct *tty, speed_t input, speed_t output)
{
    tty_termios_encode_baud_rate(&tty->termios, input, output);
}
EXPORT_SYMBOL_GPL(tty_encode_baud_rate);
