/* Hardware Abstraction Layer (HAL) for RP2040 firmware and PC simulator (v3: Pin, Adc, Pwm). */
#ifndef RP_HAL_H
#define RP_HAL_H

#include <stddef.h>
#include <stdint.h>

/* Flash geometry (defaults: 2 MB board, top 512 KB split into Slot A / Slot B) */
#ifndef RP_FLASH_TOTAL_BYTES
#define RP_FLASH_TOTAL_BYTES (2u * 1024u * 1024u)
#endif
#define RP_FLASH_SECTOR_SIZE 4096u
#define RP_FLASH_PAGE_SIZE   256u
#define RP_SLOT_SIZE         (256u * 1024u)
#define RP_SLOT_A_OFFSET     (RP_FLASH_TOTAL_BYTES - 2u * RP_SLOT_SIZE)
#define RP_SLOT_B_OFFSET     (RP_FLASH_TOTAL_BYTES - 1u * RP_SLOT_SIZE)

/* Allowed user GPIO bitmask (board-customizable; Pico / Pico W default: GP0..22, GP26..28;
   reserves internal board pins GP23, GP24, GP25, GP29) */
#ifndef RP_USER_GPIO_MASK
#define RP_USER_GPIO_MASK 0x1C7FFFFFu
#endif

/* Combined GPIO mode constants (matching rp2040.* Sofia constants, zero value overlap) */
#define RP_PIN_OUT          0
#define RP_PIN_IN           1
#define RP_PIN_IN_PULL_UP   2
#define RP_PIN_IN_PULL_DOWN 3

/* GPIO IRQ edge bitmask (matches Pico SDK GPIO_IRQ_EDGE_FALL=0x4 / RISE=0x8) */
#define RP_EDGE_FALL 0x04u
#define RP_EDGE_RISE 0x08u

/* GPIO IRQ event pushed from ISR into lock-free SPSC ring buffer */
typedef struct rp_PinEvent {
    uint8_t  pin;
    uint8_t  events; /* RP_EDGE_RISE / RP_EDGE_FALL bits */
    uint8_t  level;  /* sampled gpio_get(pin) inside ISR */
    uint8_t  pad;
    uint32_t gen;    /* pin generation counter at ISR time */
} rp_PinEvent;

/* Time & stop coordination */
uint64_t rp_hal_millis(void);           /* 64-bit ms (time_us_64() / 1000, no 49.7-day wrap) */
uint64_t rp_hal_micros(void);
void rp_hal_sleep_ms_step(uint32_t ms); /* sleeps up to ms, waking early if stop requested */
int rp_hal_stop_requested(void);

/* Board LED & info */
void rp_hal_led(int on);
void rp_hal_led_restore(void);
double rp_hal_temp_c(void);
void rp_hal_board_id(char out_hex[17]);

/* GPIO & IRQ ring buffer (Core 0 only) */
int rp_hal_gpio_init(uint32_t pin, int mode, int initial_out);
void rp_hal_gpio_deinit(uint32_t pin); /* disables IRQ, deinits pin, restores pull-down */
int rp_hal_gpio_read(uint32_t pin);
int rp_hal_gpio_get_out_level(uint32_t pin);
void rp_hal_gpio_write(uint32_t pin, int value);
int rp_hal_gpio_irq_enable(uint32_t pin, int enable);
void rp_hal_gpio_set_gen(uint32_t pin, uint32_t gen);
int rp_hal_pin_event_pop(rp_PinEvent *out);
void rp_hal_pin_event_clear(void);
uint32_t rp_hal_pin_event_drops(void);

/* PWM (8 slices x 2 channels, 64-bit divider calculation, TOP <= 65534) */
uint32_t rp_hal_pwm_sys_hz(void);
int rp_hal_pwm_calc(double req_hz, uint32_t *out_div16, uint16_t *out_top, double *out_actual_hz);
int rp_hal_pwm_channel_open(uint32_t pin, uint8_t slice, uint8_t chan,
                            uint32_t div16, uint16_t top, int first_on_slice);
void rp_hal_pwm_slice_set_freq(uint8_t slice, uint32_t div16, uint16_t top);
void rp_hal_pwm_channel_set_level(uint8_t slice, uint8_t chan, uint16_t level);
void rp_hal_pwm_channel_close(uint32_t pin, uint8_t slice, uint8_t chan, int stop_slice);

/* ADC (GP26..28 -> channels 0..2) */
int rp_hal_adc_init(uint32_t pin);
void rp_hal_adc_deinit(uint32_t pin);
uint16_t rp_hal_adc_read_raw(uint32_t pin);

/* Flash HAL (offset relative to external Flash start, 0 .. RP_FLASH_TOTAL_BYTES) */
const uint8_t *rp_hal_flash_xip_ptr(uint32_t flash_offset);
int rp_hal_flash_erase_sector(uint32_t flash_offset); /* 4 KB aligned */
int rp_hal_flash_program_page(uint32_t flash_offset, const uint8_t *data, size_t len); /* 256 B aligned */

#endif
