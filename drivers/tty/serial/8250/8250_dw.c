/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/clk.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include "8250_dwlib.h"

#define DW_UART_USR 0x1f

struct dw8250_data {
    struct dw8250_port_data data;
    struct clk *clk, *pclk;
    void (*write)(struct uart_port *, int, int);
};

static struct dw8250_data *to_dw8250_data(struct uart_port *port)
{
    return container_of(port->private_data, struct dw8250_data, data);
}

static void dw8250_serial_out(struct uart_port *port, int reg, int value)
{
    struct dw8250_data *dw = to_dw8250_data(port);
    struct uart_8250_port *up = up_to_u8250p(port);
    dw->write(port, reg, value);
    if (reg != UART_LCR) return;

    /* Busy detect can discard LCR writes. Quiesce RX before retrying,
     * avoiding reads from an empty FIFO on APB error-response parts. */
    for (int retries = 1000; retries; retries--) {
        if (!((serial_port_in(port, UART_LCR) ^ value) & ~UART_LCR_SPAR)) break;
        serial8250_clear_and_reinit_fifos(up);
        if (!(up->fcr & UART_FCR_ENABLE_FIFO) || (serial_port_in(port, UART_LSR) & UART_LSR_DR))
            (void)serial_port_in(port, UART_RX);
        dw->write(port, reg, value);
    }
}

static int dw8250_handle_irq(struct uart_port *port)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    unsigned int iir = serial_port_in(port, UART_IIR);
    if (!up->dma && (iir & 0x3f) == UART_IIR_RX_TIMEOUT) {
        unsigned long flags;
        uart_port_lock_irqsave(port, &flags);
        if (!(serial_lsr_in(up) & (UART_LSR_BI | UART_LSR_DR)))
            (void)serial_port_in(port, UART_RX);
        uart_port_unlock_irqrestore(port, flags);
    }
    if (serial8250_handle_irq(port, iir)) return 1;
    if ((iir & UART_IIR_BUSY) != UART_IIR_BUSY) return 0;
    (void)serial_port_in(port, DW_UART_USR);
    return 1;
}

static void dw8250_set_termios(struct uart_port *port, struct ktermios *termios,
                               const struct ktermios *old)
{
    struct clk *clk = to_dw8250_data(port)->clk;
    unsigned long rate = 16UL * tty_termios_baud_rate(termios);
    if (clk && rate) {
        clk_disable_unprepare(clk);
        long rounded = clk_round_rate(clk, rate);
        if (rounded > 0 && !clk_set_rate(clk, rate)) port->uartclk = rounded;
        if (clk_prepare_enable(clk)) return;
    }
    dw8250_do_set_termios(port, termios, old);
}

static void dw8250_do_pm(struct uart_port *port, unsigned int state, unsigned int old)
{
    if (state == UART_PM_STATE_ON) pm_runtime_get_sync(port->dev);
    serial8250_do_pm(port, state, old);
    if (state == UART_PM_STATE_OFF) pm_runtime_put_sync_suspend(port->dev);
}

static int dw8250_runtime_suspend(struct device *dev)
{
    struct dw8250_data *dw = dev_get_drvdata(dev);
    clk_disable_unprepare(dw->clk);
    clk_disable_unprepare(dw->pclk);
    return 0;
}

static int dw8250_runtime_resume(struct device *dev)
{
    struct dw8250_data *dw = dev_get_drvdata(dev);
    int ret = clk_prepare_enable(dw->pclk);
    if (ret) return ret;
    ret = clk_prepare_enable(dw->clk);
    if (ret) clk_disable_unprepare(dw->pclk);
    return ret;
}

static const struct dev_pm_ops dw8250_pm_ops = {
    RUNTIME_PM_OPS(dw8250_runtime_suspend, dw8250_runtime_resume, NULL)
};

static const struct acpi_device_id dw8250_acpi_match[] = {
    { .id = "80860F0A" }, { .id = "8086228A" }, { .id = "AMD0020" }, { .id = "AMDI0020" }, { .id = "AMDI0022" },
    { .id = "APMC0D08", .driver_data = 1 }, { .id = "BRCM2032" }, { .id = "HISI0031" }, { .id = "INT33C4" },
    { .id = "INT33C5" }, { .id = "INT3434" }, { .id = "INT3435" }, { .id = "INTC10EE" }, {}
};
MODULE_DEVICE_TABLE(acpi, dw8250_acpi_match);

#ifdef CONFIG_SERIAL_8250_DMA
static bool dw8250_idma_filter(struct dma_chan *chan, void *parent)
{
    return parent && chan->device->dev == parent;
}
#endif

static int dw8250_probe(struct platform_device *pdev)
{
    struct device *dev = &pdev->dev;
    struct resource *mem = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (!mem) return -EINVAL;
    struct dw8250_data *dw = devm_kzalloc(dev, sizeof(*dw), GFP_KERNEL);
    if (!dw) return -ENOMEM;
    struct uart_8250_port uart = {
        .port = {
            .dev = dev, .type = PORT_8250, .flags = UPF_FIXED_PORT,
            .mapbase = mem->start, .mapsize = resource_size(mem),
            .set_termios = dw8250_set_termios, .pm = dw8250_do_pm,
            .private_data = &dw->data,
        },
    };
    struct uart_port *port = &uart.port;
    int ret = uart_read_port_properties(port);
    if (ret && ret != -ENXIO) return ret;
    bool compatible = device_property_read_bool(dev, "snps,uart-16550-compatible");
    if (device_get_match_data(dev)) {
        port->iotype = UPIO_MEM32;
        port->regshift = 2;
        compatible = true;
    }
    if (port->iotype == UPIO_UNKNOWN || port->iotype == UPIO_MEM16) return -EINVAL;
    unsigned int last = compatible ? UART_SCR : DW_UART_USR;
    if (port->mapsize < ((u64)last << port->regshift) + (port->iotype == UPIO_MEM ? 1 : 4))
        return -EINVAL;
    port->membase = devm_ioremap(dev, port->mapbase, port->mapsize);
    if (!port->membase) return -ENOMEM;
    serial8250_set_io_from_upio(port);
    if (!compatible) {
        dw->write = port->serial_out;
        port->serial_out = dw8250_serial_out;
        port->handle_irq = dw8250_handle_irq;
    }

    dw->clk = devm_clk_get_optional_enabled(dev, "baudclk");
    if (!dw->clk) dw->clk = devm_clk_get_optional_enabled(dev, NULL);
    if (IS_ERR(dw->clk)) return PTR_ERR(dw->clk);
    if (dw->clk) port->uartclk = clk_get_rate(dw->clk);
    if (!port->uartclk) return -EINVAL;
    dw->pclk = devm_clk_get_optional_enabled(dev, "apb_pclk");
    if (IS_ERR(dw->pclk)) return PTR_ERR(dw->pclk);
    dw8250_setup_port(port);
#ifdef CONFIG_SERIAL_8250_DMA
    if (port->fifosize) {
        struct uart_8250_dma *dma = &dw->data.dma;
        dma->fn = dw8250_idma_filter;
        if (platform_get_resource_byname(pdev, IORESOURCE_MEM, "lpss_priv"))
            dma->rx_param = dma->tx_param = dev->parent;
        dma->rxconf.src_maxburst = port->fifosize / 4;
        dma->txconf.dst_maxburst = port->fifosize / 4;
        uart.dma = dma;
    }
#endif
    platform_set_drvdata(pdev, dw);
    ret = pm_runtime_set_active(dev);
    if (ret) return ret;
    pm_runtime_enable(dev);
    dw->data.line = serial8250_register_8250_port(&uart);
    if (dw->data.line >= 0) return 0;
    pm_runtime_get_sync(dev);
    pm_runtime_disable(dev);
    pm_runtime_put_noidle(dev);
    return dw->data.line;
}

static void dw8250_remove(struct platform_device *pdev)
{
    struct dw8250_data *dw = platform_get_drvdata(pdev);
    pm_runtime_get_sync(&pdev->dev);
    serial8250_unregister_port(dw->data.line);
    pm_runtime_disable(&pdev->dev);
    pm_runtime_put_noidle(&pdev->dev);
}

static struct platform_driver dw8250_platform_driver = {
    .probe = dw8250_probe, .remove = dw8250_remove,
    .driver = { .name = "dw-apb-uart", .acpi_match_table = dw8250_acpi_match,
                .pm = pm_ptr(&dw8250_pm_ops) },
};
module_platform_driver(dw8250_platform_driver);
