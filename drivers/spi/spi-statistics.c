/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/sysfs.h>
#include "internals.h"

struct spi_stat_attr {
    struct device_attribute dev_attr;
    size_t offset;
};

static ssize_t stat_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    size_t offset = container_of(attr, struct spi_stat_attr, dev_attr)->offset;
    struct spi_statistics *stats = dev->bus == &spi_bus_type ?
        to_spi_device(dev)->pcpu_statistics :
        container_of(dev, struct spi_controller, dev)->pcpu_statistics;
    u64 sum = 0;
    unsigned int cpu;
    for_each_possible_cpu(cpu) {
        const char *base = (const char *)per_cpu_ptr(stats, cpu);
        sum += u64_stats_read((const u64_stats_t *)(base + offset));
    }
    return sysfs_emit(buf, "%llu\n", (unsigned long long)sum);
}

#define SPI_STAT(label, field) { \
    .dev_attr = { .attr = { .name = label, .mode = 0444 }, .show = stat_show }, \
    .offset = offsetof(struct spi_statistics, field) }
static struct spi_stat_attr spi_stats[] = {
    SPI_STAT("messages", messages),
    SPI_STAT("transfers", transfers),
    SPI_STAT("errors", errors),
    SPI_STAT("timedout", timedout),
    SPI_STAT("spi_sync", spi_sync),
    SPI_STAT("spi_sync_immediate", spi_sync_immediate),
    SPI_STAT("spi_async", spi_async),
    SPI_STAT("bytes", bytes),
    SPI_STAT("bytes_rx", bytes_rx),
    SPI_STAT("bytes_tx", bytes_tx),
    SPI_STAT("transfers_split_maxsize", transfers_split_maxsize),
    SPI_STAT("transfer_bytes_histo_0-1", transfer_bytes_histo[0]),
    SPI_STAT("transfer_bytes_histo_2-3", transfer_bytes_histo[1]),
    SPI_STAT("transfer_bytes_histo_4-7", transfer_bytes_histo[2]),
    SPI_STAT("transfer_bytes_histo_8-15", transfer_bytes_histo[3]),
    SPI_STAT("transfer_bytes_histo_16-31", transfer_bytes_histo[4]),
    SPI_STAT("transfer_bytes_histo_32-63", transfer_bytes_histo[5]),
    SPI_STAT("transfer_bytes_histo_64-127", transfer_bytes_histo[6]),
    SPI_STAT("transfer_bytes_histo_128-255", transfer_bytes_histo[7]),
    SPI_STAT("transfer_bytes_histo_256-511", transfer_bytes_histo[8]),
    SPI_STAT("transfer_bytes_histo_512-1023", transfer_bytes_histo[9]),
    SPI_STAT("transfer_bytes_histo_1024-2047", transfer_bytes_histo[10]),
    SPI_STAT("transfer_bytes_histo_2048-4095", transfer_bytes_histo[11]),
    SPI_STAT("transfer_bytes_histo_4096-8191", transfer_bytes_histo[12]),
    SPI_STAT("transfer_bytes_histo_8192-16383", transfer_bytes_histo[13]),
    SPI_STAT("transfer_bytes_histo_16384-32767", transfer_bytes_histo[14]),
    SPI_STAT("transfer_bytes_histo_32768-65535", transfer_bytes_histo[15]),
    SPI_STAT("transfer_bytes_histo_65536+", transfer_bytes_histo[16]),
};

static struct attribute *spi_stat_attrs[] = {
    &spi_stats[0].dev_attr.attr,
    &spi_stats[1].dev_attr.attr,
    &spi_stats[2].dev_attr.attr,
    &spi_stats[3].dev_attr.attr,
    &spi_stats[4].dev_attr.attr,
    &spi_stats[5].dev_attr.attr,
    &spi_stats[6].dev_attr.attr,
    &spi_stats[7].dev_attr.attr,
    &spi_stats[8].dev_attr.attr,
    &spi_stats[9].dev_attr.attr,
    &spi_stats[10].dev_attr.attr,
    &spi_stats[11].dev_attr.attr,
    &spi_stats[12].dev_attr.attr,
    &spi_stats[13].dev_attr.attr,
    &spi_stats[14].dev_attr.attr,
    &spi_stats[15].dev_attr.attr,
    &spi_stats[16].dev_attr.attr,
    &spi_stats[17].dev_attr.attr,
    &spi_stats[18].dev_attr.attr,
    &spi_stats[19].dev_attr.attr,
    &spi_stats[20].dev_attr.attr,
    &spi_stats[21].dev_attr.attr,
    &spi_stats[22].dev_attr.attr,
    &spi_stats[23].dev_attr.attr,
    &spi_stats[24].dev_attr.attr,
    &spi_stats[25].dev_attr.attr,
    &spi_stats[26].dev_attr.attr,
    &spi_stats[27].dev_attr.attr,
    NULL,
};
const struct attribute_group spi_controller_statistics_group = {
    .name = "statistics", .attrs = spi_stat_attrs,
};
const struct attribute_group spi_device_statistics_group = {
    .name = "statistics", .attrs = spi_stat_attrs,
};
