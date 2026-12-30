/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __8250_DWLIB_H
#define __8250_DWLIB_H
#include "8250.h"

struct dw8250_port_data {
    int line;
    struct uart_8250_dma dma;
    u32 cpr_value;
    u8 dlf_size;
};

void dw8250_setup_port(struct uart_port *port);
void dw8250_do_set_termios(struct uart_port *port, struct ktermios *termios,
                            const struct ktermios *old);
#endif
