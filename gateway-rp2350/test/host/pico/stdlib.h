/* Host stand-in for the pico-sdk (test/can_sim.c provides the functions). */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
uint32_t time_us_32(void);
void busy_wait_us_32(uint32_t us);
void sleep_us(uint64_t us);
void sleep_ms(uint32_t ms);
static inline void tight_loop_contents(void) {}
#define GPIO_OUT 1
#define GPIO_IN 0
#define GPIO_FUNC_SPI 1
void gpio_init(unsigned pin);
void gpio_set_dir(unsigned pin, bool out);
void gpio_pull_up(unsigned pin);
void gpio_set_function(unsigned pin, int fn);
void gpio_put(unsigned pin, bool v);
bool gpio_get(unsigned pin);
