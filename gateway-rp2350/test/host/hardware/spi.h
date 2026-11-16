#pragma once
#include "pico/stdlib.h"
typedef struct spi_inst spi_inst_t;
extern spi_inst_t *const spi1;
#define SPI_CPOL_0 0
#define SPI_CPHA_0 0
#define SPI_MSB_FIRST 1
unsigned spi_init(spi_inst_t *spi, unsigned hz);
unsigned spi_set_baudrate(spi_inst_t *spi, unsigned hz);
void spi_set_format(spi_inst_t *spi, unsigned bits, int cpol, int cpha, int order);
int spi_write_read_blocking(spi_inst_t *spi, const uint8_t *tx, uint8_t *rx, size_t n);
int spi_write_blocking(spi_inst_t *spi, const uint8_t *tx, size_t n);
