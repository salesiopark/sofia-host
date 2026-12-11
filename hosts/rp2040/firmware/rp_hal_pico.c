/* Pico SDK Hardware Abstraction Layer implementation for RP2040 (v3: Pin, Adc, Pwm). */
#include <string.h>
#include "pico/stdlib.h"
#include "pico/flash.h"
#include "pico/rand.h"
#include "pico/unique_id.h"
#include "hardware/adc.h"
#include "hardware/clocks.h"
#include "hardware/flash.h"
#include "hardware/gpio.h"
#include "hardware/pwm.h"
#include "hardware/sync.h"
#include "hardware/timer.h"

#ifdef CYW43_WL_GPIO_LED_PIN
#include "pico/cyw43_arch.h"
#endif

#include "rp_hal.h"
#include "rp_seed.h"

extern volatile uint8_t g_rp_stop_flag;

/* Lock-free SPSC ring buffer for GPIO IRQ events (ISR producer -> Core 0 consumer, valid cap = 63) */
#define PIN_EV_CAP 64u
static rp_PinEvent g_ev_ring[PIN_EV_CAP];
static volatile uint32_t g_ev_head = 0;
static volatile uint32_t g_ev_tail = 0;
static volatile uint32_t g_ev_drops = 0;
static volatile uint32_t g_isr_pin_gen[30];

static void gpio_irq_cb(uint gpio, uint32_t events) {
    uint32_t head = g_ev_head;
    uint32_t next = (head + 1u) & (PIN_EV_CAP - 1u);
    if (gpio >= 30u)
        return;
    if (next == g_ev_tail) {
        g_ev_drops++;
        return; /* never block inside ISR */
    }
    g_ev_ring[head].pin = (uint8_t)gpio;
    g_ev_ring[head].events = (uint8_t)(events & (GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL));
    g_ev_ring[head].level = gpio_get(gpio) ? 1u : 0u;
    g_ev_ring[head].pad = 0;
    g_ev_ring[head].gen = g_isr_pin_gen[gpio];
    __dmb();
    g_ev_head = next;
}

uint32_t rp2040_seed(void) {
    return get_rand_32();
}

uint64_t rp_hal_millis(void) {
    return time_us_64() / 1000u; /* 64-bit: avoids 49.7-day wrap of to_ms_since_boot() */
}

uint64_t rp_hal_micros(void) {
    return time_us_64();
}

void rp_hal_sleep_ms_step(uint32_t ms) {
    uint64_t end = time_us_64() + (uint64_t)ms * 1000u;
    while (!g_rp_stop_flag && time_us_64() < end) {
        tight_loop_contents();
        if (time_us_64() + 1000u < end)
            sleep_us(500);
    }
}

int rp_hal_stop_requested(void) {
    return g_rp_stop_flag != 0;
}

/* ---------------- Board LED ---------------- */

#ifdef CYW43_WL_GPIO_LED_PIN
static int g_cyw43_ok = 0;
void rp_hal_cyw43_mark_ready(int ok) { g_cyw43_ok = ok; }
#endif

void rp_hal_led_restore(void) {
#if !defined(CYW43_WL_GPIO_LED_PIN) && defined(PICO_DEFAULT_LED_PIN)
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
    gpio_put(PICO_DEFAULT_LED_PIN, 0);
#endif
}

void rp_hal_led(int on) {
#ifdef CYW43_WL_GPIO_LED_PIN
    if (g_cyw43_ok)
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, on ? 1 : 0);
#elif defined(PICO_DEFAULT_LED_PIN)
    if (gpio_get_function(PICO_DEFAULT_LED_PIN) != GPIO_FUNC_SIO) {
        gpio_init(PICO_DEFAULT_LED_PIN);
        gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
    }
    gpio_put(PICO_DEFAULT_LED_PIN, on ? 1 : 0);
#else
    (void)on;
#endif
}

/* ---------------- ADC & Temperature ---------------- */

static void ensure_adc_init(void) {
    static int adc_ready = 0;
    if (!adc_ready) {
        adc_init();
        adc_set_temp_sensor_enabled(true);
        adc_ready = 1;
    }
}

double rp_hal_temp_c(void) {
    uint16_t raw;
    double voltage;
    ensure_adc_init();
    adc_select_input(4);
    raw = adc_read();
    voltage = (double)raw * (3.3 / 4096.0);
    return 27.0 - (voltage - 0.706) / 0.001721;
}

void rp_hal_board_id(char out_hex[17]) {
    pico_get_unique_board_id_string(out_hex, 17);
}

int rp_hal_adc_init(uint32_t pin) {
    if (pin < 26u || pin > 28u)
        return -1;
    ensure_adc_init();
    adc_gpio_init(pin);
    return 0;
}

void rp_hal_adc_deinit(uint32_t pin) {
    if (pin < 26u || pin > 28u)
        return;
    gpio_deinit(pin);
    gpio_pull_down(pin);
}

uint16_t rp_hal_adc_read_raw(uint32_t pin) {
    if (pin < 26u || pin > 28u)
        return 0;
    adc_select_input(pin - 26u);
    return adc_read();
}

/* ---------------- GPIO ---------------- */

int rp_hal_gpio_init(uint32_t pin, int mode, int initial_out) {
    if (pin >= 30u)
        return -1;
    gpio_init(pin);
    gpio_disable_pulls(pin);
    if (mode == RP_PIN_OUT) {
        /* Set output latch BEFORE enabling output driver to prevent active-low glitch */
        gpio_put(pin, initial_out ? 1 : 0);
        gpio_set_dir(pin, GPIO_OUT);
    } else {
        gpio_set_dir(pin, GPIO_IN);
        if (mode == RP_PIN_IN_PULL_UP)
            gpio_pull_up(pin);
        else if (mode == RP_PIN_IN_PULL_DOWN)
            gpio_pull_down(pin);
    }
    return 0;
}

void rp_hal_gpio_deinit(uint32_t pin) {
    if (pin >= 30u)
        return;
    gpio_set_irq_enabled(pin, GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL, false);
    gpio_deinit(pin);
    gpio_pull_down(pin); /* restore RP2040 reset state */
}

int rp_hal_gpio_read(uint32_t pin) {
    return gpio_get(pin) ? 1 : 0;
}

int rp_hal_gpio_get_out_level(uint32_t pin) {
    return gpio_get_out_level(pin) ? 1 : 0;
}

void rp_hal_gpio_write(uint32_t pin, int value) {
    gpio_put(pin, value ? 1 : 0);
}

int rp_hal_gpio_irq_enable(uint32_t pin, int enable) {
    if (pin >= 30u)
        return -1;
    if (enable) {
        gpio_set_irq_enabled_with_callback(pin, GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL, true, gpio_irq_cb);
    } else {
        gpio_set_irq_enabled(pin, GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL, false);
    }
    return 0;
}

void rp_hal_gpio_set_gen(uint32_t pin, uint32_t gen) {
    if (pin < 30u) {
        g_isr_pin_gen[pin] = gen;
        __dmb();
    }
}

int rp_hal_pin_event_pop(rp_PinEvent *out) {
    uint32_t tail = g_ev_tail;
    if (tail == g_ev_head)
        return 0;
    __dmb();
    *out = g_ev_ring[tail];
    g_ev_tail = (tail + 1u) & (PIN_EV_CAP - 1u);
    return 1;
}

void rp_hal_pin_event_clear(void) {
    g_ev_tail = g_ev_head;
    g_ev_drops = 0;
}

uint32_t rp_hal_pin_event_drops(void) {
    return g_ev_drops;
}

/* ---------------- PWM ---------------- */

uint32_t rp_hal_pwm_sys_hz(void) {
    return clock_get_hz(clk_sys);
}

int rp_hal_pwm_channel_open(uint32_t pin, uint8_t slice, uint8_t chan,
                            uint32_t div16, uint16_t top, int first_on_slice) {
    if (pin >= 30u || slice >= 8u || chan > 1u)
        return -1;

    if (first_on_slice) {
        pwm_config cfg = pwm_get_default_config();
        pwm_config_set_clkdiv_int_frac(&cfg, (uint8_t)(div16 >> 4), (uint8_t)(div16 & 0xFu));
        pwm_config_set_wrap(&cfg, top);
        pwm_init(slice, &cfg, true);
        pwm_set_chan_level(slice, chan, 0);
        gpio_set_function(pin, GPIO_FUNC_PWM);
    } else {
        /* Second channel on active slice: NEVER call pwm_init() (would reset 1st channel duty!) */
        pwm_set_chan_level(slice, chan, 0);
        gpio_set_function(pin, GPIO_FUNC_PWM);
    }
    return 0;
}

void rp_hal_pwm_slice_set_freq(uint8_t slice, uint32_t div16, uint16_t top) {
    if (slice >= 8u)
        return;
    pwm_set_clkdiv_int_frac(slice, (uint8_t)(div16 >> 4), (uint8_t)(div16 & 0xFu));
    pwm_set_wrap(slice, top);
}

void rp_hal_pwm_channel_set_level(uint8_t slice, uint8_t chan, uint16_t level) {
    if (slice >= 8u || chan > 1u)
        return;
    pwm_set_chan_level(slice, chan, level);
}

void rp_hal_pwm_channel_close(uint32_t pin, uint8_t slice, uint8_t chan, int stop_slice) {
    if (slice < 8u && chan <= 1u)
        pwm_set_chan_level(slice, chan, 0);
    if (pin < 30u) {
        gpio_deinit(pin);
        gpio_pull_down(pin);
    }
    if (stop_slice && slice < 8u)
        pwm_set_enabled(slice, false);
}

/* ---------------- Flash (flash_safe_execute for dual-core safety) ---------------- */

typedef struct FlashEraseArg {
    uint32_t offset;
} FlashEraseArg;

typedef struct FlashProgArg {
    uint32_t offset;
    const uint8_t *data;
    size_t len;
} FlashProgArg;

static void flash_erase_cb(void *param) {
    FlashEraseArg *a = (FlashEraseArg *)param;
    flash_range_erase(a->offset, RP_FLASH_SECTOR_SIZE);
}

static void flash_prog_cb(void *param) {
    FlashProgArg *a = (FlashProgArg *)param;
    flash_range_program(a->offset, a->data, a->len);
}

const uint8_t *rp_hal_flash_xip_ptr(uint32_t flash_offset) {
    if (flash_offset >= RP_FLASH_TOTAL_BYTES)
        return NULL;
    return (const uint8_t *)(XIP_BASE + flash_offset);
}

int rp_hal_flash_erase_sector(uint32_t flash_offset) {
    FlashEraseArg a;
    if ((flash_offset & (RP_FLASH_SECTOR_SIZE - 1u)) != 0u)
        return -1;
    if (flash_offset < RP_SLOT_A_OFFSET || flash_offset + RP_FLASH_SECTOR_SIZE > RP_FLASH_TOTAL_BYTES)
        return -1;
    a.offset = flash_offset;
    return flash_safe_execute(flash_erase_cb, &a, 2000u) == PICO_OK ? 0 : -1;
}

int rp_hal_flash_program_page(uint32_t flash_offset, const uint8_t *data, size_t len) {
    FlashProgArg a;
    if ((flash_offset & (RP_FLASH_PAGE_SIZE - 1u)) != 0u)
        return -1;
    if ((len & (RP_FLASH_PAGE_SIZE - 1u)) != 0u || len == 0)
        return -1;
    if (flash_offset < RP_SLOT_A_OFFSET || flash_offset + len > RP_FLASH_TOTAL_BYTES)
        return -1;
    a.offset = flash_offset;
    a.data = data;
    a.len = len;
    return flash_safe_execute(flash_prog_cb, &a, 2000u) == PICO_OK ? 0 : -1;
}
