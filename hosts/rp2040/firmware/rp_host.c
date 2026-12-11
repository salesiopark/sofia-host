/* RP2040 Sofia host module implementation (v3 final: Pin, Adc, Pwm).
   Implements every P0/P1/P2 safety contract verified by Codex & Claude:
   - Deterministic host-pinned lifetime (self_ref) for all ACTIVE objects until close()/exit
   - Object state machine (UNINIT=0, ACTIVE=1, CLOSED=2); double-init blocked; safe subclassing
   - Pin ownership table g_pin_owner[30] + RP_USER_GPIO_MASK board pin protection
   - GPIO IRQ generation counter + edge direction + OOM-safe ref swap & g_in_callback guard
   - PWM 8x2 (slice, chan) collision check, 64-bit divider calc, TOP<=65534, glitch-free 2nd channel */
#include <math.h>
#include <string.h>
#include "rp_crc.h"
#include "rp_hal.h"
#include "rp_host.h"

#define RP_MAX_PINS       30u
#define RP_PWM_SLICES     8u
#define RP_SLEEP_MAX_MS   86400000.0
#define RP_PWM_DEF_FREQ   1000.0
#define RP_PWM_MIN_FREQ   8.0
#define RP_PWM_MAX_FREQ   1000000.0
#define RP_DUTY_EPS       1e-9

enum {
    RP_OBJ_UNINIT = 0,
    RP_OBJ_ACTIVE = 1,
    RP_OBJ_CLOSED = 2
};

enum {
    RP_OWN_NONE = 0,
    RP_OWN_PIN  = 1,
    RP_OWN_ADC  = 2,
    RP_OWN_PWM  = 3
};

typedef struct rp_PinOwner {
    uint8_t kind;
    void *data;
} rp_PinOwner;

typedef struct rp_PinData {
    uint8_t state;
    uint8_t pin;
    uint8_t mode;
    int self_ref;
    int cb_ref;
} rp_PinData;

typedef struct rp_AdcData {
    uint8_t state;
    uint8_t pin;
    int self_ref;
} rp_AdcData;

typedef struct rp_PwmData {
    uint8_t state;
    uint8_t pin;
    uint8_t slice;
    uint8_t chan;
    double duty;
    int self_ref;
} rp_PwmData;

typedef struct rp_PwmSlice {
    uint8_t refcount;
    uint32_t div16;
    uint16_t top;
    double actual_hz;
    rp_PwmData *chan_owner[2];
} rp_PwmSlice;

/* Per-VM runtime tables (Core 0 single-threaded) */
static rp_PinOwner g_pin_owner[RP_MAX_PINS];
static uint32_t g_pin_gen[RP_MAX_PINS];
static rp_PwmSlice g_pwm_slices[RP_PWM_SLICES];
static int g_in_callback = 0;

/* Include shared registration tables AFTER forward declarations */
#include "rp_regs.h"

static const char *owner_kind_name(uint8_t kind) {
    switch (kind) {
    case RP_OWN_PIN: return "Pin";
    case RP_OWN_ADC: return "Adc";
    case RP_OWN_PWM: return "Pwm";
    default:         return "unknown";
    }
}

static int is_user_gpio(int64_t pin) {
    if (pin < 0 || pin >= (int64_t)RP_MAX_PINS)
        return 0;
    return (RP_USER_GPIO_MASK & (1u << (uint32_t)pin)) != 0u;
}

static void check_user_gpio(sf_Call *c, int arg_idx, int64_t pin) {
    if (!is_user_gpio(pin)) {
        if (pin >= 0 && pin < (int64_t)RP_MAX_PINS)
            sf_argerror(c, arg_idx, "GPIO %d is reserved by the board (use GP0..22 or GP26..28)", (int)pin);
        sf_argerror(c, arg_idx, "pin must be a user GPIO (GP0..22 or GP26..28)");
    }
}

static void check_pin_available(sf_Call *c, uint32_t pin) {
    if (g_pin_owner[pin].kind != RP_OWN_NONE) {
        sf_error(c, "GPIO %u is already in use by %s; reuse that object or call close() first",
                 (unsigned)pin, owner_kind_name(g_pin_owner[pin].kind));
    }
}

static void bump_pin_gen(uint32_t pin) {
    g_pin_gen[pin]++;
    rp_hal_gpio_set_gen(pin, g_pin_gen[pin]);
}

/* UTF-8 safe copy into dst[cap] without splitting a multi-byte sequence */
static size_t copy_utf8_safe(char *dst, size_t cap, const char *src, size_t len) {
    size_t n;
    if (cap == 0)
        return 0;
    n = len < cap - 1 ? len : cap - 1;
    if (n < len) {
        while (n > 0 && (((unsigned char)src[n] & 0xC0u) == 0x80u))
            n--;
    }
    if (n > 0)
        memcpy(dst, src, n);
    dst[n] = '\0';
    return n;
}

void rp_host_reset(void) {
    uint32_t p, s;
    for (p = 0; p < RP_MAX_PINS; p++) {
        if (g_pin_owner[p].kind == RP_OWN_PIN) {
            rp_hal_gpio_deinit(p);
        } else if (g_pin_owner[p].kind == RP_OWN_ADC) {
            rp_hal_adc_deinit(p);
        } else if (g_pin_owner[p].kind == RP_OWN_PWM) {
            uint8_t slice = (uint8_t)((p >> 1) & 7u);
            uint8_t chan = (uint8_t)(p & 1u);
            rp_hal_pwm_channel_close(p, slice, chan, 1);
        }
        g_pin_owner[p].kind = RP_OWN_NONE;
        g_pin_owner[p].data = NULL;
        bump_pin_gen(p);
    }
    for (s = 0; s < RP_PWM_SLICES; s++) {
        memset(&g_pwm_slices[s], 0, sizeof g_pwm_slices[s]);
    }
    g_in_callback = 0;
    rp_hal_pin_event_clear();
    rp_hal_led_restore();
}

/* ---------------- GPIO IRQ Dispatch ---------------- */

static void drain_pin_events(sf_Call *c) {
    sf_State *S = sf_state(c);
    rp_PinEvent ev;
    int budget = 32;

    if (g_in_callback)
        return;

    while (budget-- > 0 && !rp_hal_stop_requested() && rp_hal_pin_event_pop(&ev)) {
        rp_PinData *pd;
        sf_Value fn;
        int top, rc, high;

        if (ev.pin >= RP_MAX_PINS)
            continue;
        if (ev.gen != g_pin_gen[ev.pin])
            continue;
        if (g_pin_owner[ev.pin].kind != RP_OWN_PIN || g_pin_owner[ev.pin].data == NULL)
            continue;

        pd = (rp_PinData *)g_pin_owner[ev.pin].data;
        if (pd->state != RP_OBJ_ACTIVE || pd->cb_ref == 0)
            continue;

        fn = sf_getref(S, pd->cb_ref);
        if (sf_type(fn) != SF_TYPE_FUNC)
            continue;

        /* Single edge bit reports exact edge direction; simultaneous RISE|FALL reports sampled level once */
        if ((ev.events & (RP_EDGE_RISE | RP_EDGE_FALL)) == RP_EDGE_RISE)
            high = 1;
        else if ((ev.events & (RP_EDGE_RISE | RP_EDGE_FALL)) == RP_EDGE_FALL)
            high = 0;
        else
            high = ev.level != 0;

        /* Push arguments BEFORE setting g_in_callback so an OOM longjmp never leaves guard stuck */
        top = sf_gettop(S);
        sf_push(S, fn);
        sf_pushbool(S, high);

        g_in_callback = 1;
        rc = sf_pcall(S, 1);
        g_in_callback = 0;

        if (rc != SF_OK) {
            size_t elen = 0;
            const char *emsg = sf_tostring(sf_at(S, -1), &elen);
            char msg_copy[224];
            if (emsg != NULL) {
                /* Strip leading "file:line: " if already present to avoid double location prefix */
                const char *clean = emsg;
                size_t clen = elen;
                const char *colon1 = (const char *)memchr(emsg, ':', elen);
                if (colon1 != NULL) {
                    size_t rem = elen - (size_t)(colon1 + 1 - emsg);
                    const char *colon2 = (const char *)memchr(colon1 + 1, ':', rem);
                    if (colon2 != NULL && (size_t)(colon2 + 2 - emsg) <= elen && colon2[1] == ' ') {
                        clean = colon2 + 2;
                        clen = elen - (size_t)(clean - emsg);
                    }
                }
                copy_utf8_safe(msg_copy, sizeof msg_copy, clean, clen);
            } else {
                strcpy(msg_copy, "error in Pin.onChange callback");
            }
            sf_settop(S, top);
            sf_error(c, "%s", msg_copy);
        }
        sf_settop(S, top);
    }
}

/* ---------------- Module Functions ---------------- */

static void rp_fn_sleep(sf_Call *c) {
    double ms = sf_num(c, 0);
    uint64_t end_us;
    if (!isfinite(ms) || ms < 0.0 || ms > RP_SLEEP_MAX_MS)
        sf_argerror(c, 0, "must be a finite number from 0 to 86400000 ms");

    end_us = rp_hal_micros() + (uint64_t)(ms * 1000.0);
    drain_pin_events(c);
    while (!rp_hal_stop_requested()) {
        uint64_t now = rp_hal_micros();
        uint64_t rem_us;
        uint32_t step_ms;
        if (now >= end_us)
            break;
        rem_us = end_us - now;
        step_ms = rem_us > 10000u ? 10u : (uint32_t)((rem_us + 999u) / 1000u);
        if (step_ms == 0)
            step_ms = 1;
        rp_hal_sleep_ms_step(step_ms);
        drain_pin_events(c);
    }
}

static void rp_fn_poll(sf_Call *c) {
    drain_pin_events(c);
}

static void rp_fn_millis(sf_Call *c) {
    sf_retnum(c, (double)rp_hal_millis());
}

static void rp_fn_micros(sf_Call *c) {
    sf_retnum(c, (double)rp_hal_micros());
}

static void rp_fn_led(sf_Call *c) {
    rp_hal_led(sf_bool(c, 0) ? 1 : 0);
}

static void rp_fn_tempc(sf_Call *c) {
    sf_retnum(c, rp_hal_temp_c());
}

static void rp_fn_memused(sf_Call *c) {
    sf_retnum(c, (double)sf_memused(sf_state(c)));
}

/* ---------------- rp2040.Pin ---------------- */

static void pin_release(sf_State *S, rp_PinData *d) {
    if (d->cb_ref != 0) {
        if (d->state == RP_OBJ_ACTIVE && g_pin_owner[d->pin].data == d) {
            rp_hal_gpio_irq_enable(d->pin, 0);
            bump_pin_gen(d->pin);
        }
        sf_unref(S, d->cb_ref);
        d->cb_ref = 0;
    }
    if (d->state == RP_OBJ_ACTIVE && g_pin_owner[d->pin].data == d) {
        rp_hal_gpio_deinit(d->pin);
        bump_pin_gen(d->pin);
        g_pin_owner[d->pin].kind = RP_OWN_NONE;
        g_pin_owner[d->pin].data = NULL;
    }
    if (d->self_ref != 0) {
        sf_unref(S, d->self_ref);
        d->self_ref = 0;
    }
    if (d->state == RP_OBJ_ACTIVE)
        d->state = RP_OBJ_CLOSED;
}

static rp_PinData *pin_require_active(sf_Call *c) {
    rp_PinData *d = (rp_PinData *)sf_data(c);
    if (d == NULL || d->state != RP_OBJ_ACTIVE)
        sf_error(c, "Pin is not open (closed, or init did not run)");
    return d;
}

static void rp_pin_init(sf_Call *c) {
    rp_PinData *d = (rp_PinData *)sf_data(c);
    sf_State *S = sf_state(c);
    int64_t pin;
    int64_t mode = RP_PIN_IN;
    int initial_out = 0;
    int has_val = 0;

    if (d->state != RP_OBJ_UNINIT)
        sf_error(c, "Pin is already initialized");

    pin = sf_int(c, 0);
    check_user_gpio(c, 0, pin);

    if (!sf_isnil(c, 1)) {
        mode = sf_int(c, 1);
        if (mode < RP_PIN_OUT || mode > RP_PIN_IN_PULL_DOWN)
            sf_argerror(c, 1, "mode must be rp.OUT, rp.IN, rp.IN_PULL_UP, or rp.IN_PULL_DOWN");
    }
    if (!sf_isnil(c, 2)) {
        has_val = 1;
        initial_out = sf_bool(c, 2) ? 1 : 0;
        if (mode != RP_PIN_OUT)
            sf_argerror(c, 2, "initial value is only allowed for rp.OUT");
    }
    (void)has_val;

    check_pin_available(c, (uint32_t)pin);

    /* Acquire self_ref first and store immediately so OOM/init errors never leak it */
    d->self_ref = sf_ref(S, sf_self(c));

    if (rp_hal_gpio_init((uint32_t)pin, (int)mode, initial_out) != 0) {
        sf_unref(S, d->self_ref);
        d->self_ref = 0;
        sf_error(c, "failed to initialize GPIO %d", (int)pin);
    }

    bump_pin_gen((uint32_t)pin);
    d->pin = (uint8_t)pin;
    d->mode = (uint8_t)mode;
    d->cb_ref = 0;
    d->state = RP_OBJ_ACTIVE;
    g_pin_owner[pin].kind = RP_OWN_PIN;
    g_pin_owner[pin].data = d;
}

static void rp_pin_read(sf_Call *c) {
    rp_PinData *d = pin_require_active(c);
    sf_retbool(c, rp_hal_gpio_read(d->pin) != 0);
}

static void rp_pin_write(sf_Call *c) {
    rp_PinData *d = pin_require_active(c);
    int v = sf_bool(c, 0) ? 1 : 0;
    if (d->mode != RP_PIN_OUT)
        sf_error(c, "Pin %u is an input; call setMode(rp.OUT) first", (unsigned)d->pin);
    rp_hal_gpio_write(d->pin, v);
    sf_ret(c, sf_self(c));
}

static void rp_pin_toggle(sf_Call *c) {
    rp_PinData *d = pin_require_active(c);
    int cur;
    if (d->mode != RP_PIN_OUT)
        sf_error(c, "Pin %u is an input; call setMode(rp.OUT) first", (unsigned)d->pin);
    cur = rp_hal_gpio_get_out_level(d->pin);
    rp_hal_gpio_write(d->pin, cur ? 0 : 1);
    sf_ret(c, sf_self(c));
}

static void rp_pin_setmode(sf_Call *c) {
    rp_PinData *d = pin_require_active(c);
    int64_t mode = sf_int(c, 0);
    int has_val = !sf_isnil(c, 1);
    int initial_out = 0;

    if (mode < RP_PIN_OUT || mode > RP_PIN_IN_PULL_DOWN)
        sf_argerror(c, 0, "mode must be rp.OUT, rp.IN, rp.IN_PULL_UP, or rp.IN_PULL_DOWN");
    if (has_val) {
        initial_out = sf_bool(c, 1) ? 1 : 0;
        if (mode != RP_PIN_OUT)
            sf_argerror(c, 1, "initial value is only allowed for rp.OUT");
    } else if (mode == RP_PIN_OUT && d->mode == RP_PIN_OUT) {
        /* Preserve current output level when calling setMode(rp.OUT) on an already-OUT pin */
        initial_out = rp_hal_gpio_get_out_level(d->pin) ? 1 : 0;
    }

    if (mode == RP_PIN_OUT && d->cb_ref != 0)
        sf_error(c, "Pin %u has an active onChange callback; call onChange(nil) before switching to rp.OUT",
                 (unsigned)d->pin);

    if (rp_hal_gpio_init(d->pin, (int)mode, initial_out) != 0)
        sf_error(c, "failed to change mode on GPIO %u", (unsigned)d->pin);

    if (mode != RP_PIN_OUT)
        bump_pin_gen(d->pin);
    d->mode = (uint8_t)mode;
    sf_ret(c, sf_self(c));
}

static void rp_pin_getmode(sf_Call *c) {
    rp_PinData *d = pin_require_active(c);
    sf_retnum(c, (double)d->mode);
}

static void rp_pin_onchange(sf_Call *c) {
    rp_PinData *d = pin_require_active(c);
    sf_State *S = sf_state(c);

    if (sf_isnil(c, 0)) {
        if (d->cb_ref != 0) {
            rp_hal_gpio_irq_enable(d->pin, 0);
            bump_pin_gen(d->pin);
            sf_unref(S, d->cb_ref);
            d->cb_ref = 0;
        }
        sf_ret(c, sf_self(c));
        return;
    }

    if (d->mode == RP_PIN_OUT)
        sf_error(c, "Pin %u is an output; onChange() is only allowed on input pins", (unsigned)d->pin);

    /* Acquire new ref BEFORE unref'ing old ref so OOM leaves existing state intact */
    {
        int new_ref = sf_ref(S, sf_arg(c, 0));
        int old_ref = d->cb_ref;
        if (old_ref == 0) {
            if (rp_hal_gpio_irq_enable(d->pin, 1) != 0) {
                sf_unref(S, new_ref);
                sf_error(c, "failed to enable IRQ on GPIO %u", (unsigned)d->pin);
            }
        }
        bump_pin_gen(d->pin);
        d->cb_ref = new_ref;
        if (old_ref != 0)
            sf_unref(S, old_ref);
    }
    sf_ret(c, sf_self(c));
}

static void rp_pin_close(sf_Call *c) {
    rp_PinData *d = (rp_PinData *)sf_data(c);
    if (d != NULL)
        pin_release(sf_state(c), d);
}

static void rp_pin_free(sf_State *S, void *data) {
    pin_release(S, (rp_PinData *)data);
}

/* ---------------- rp2040.Adc ---------------- */

static void adc_release(sf_State *S, rp_AdcData *d) {
    if (d->state == RP_OBJ_ACTIVE && g_pin_owner[d->pin].data == d) {
        rp_hal_adc_deinit(d->pin);
        g_pin_owner[d->pin].kind = RP_OWN_NONE;
        g_pin_owner[d->pin].data = NULL;
    }
    if (d->self_ref != 0) {
        sf_unref(S, d->self_ref);
        d->self_ref = 0;
    }
    if (d->state == RP_OBJ_ACTIVE)
        d->state = RP_OBJ_CLOSED;
}

static rp_AdcData *adc_require_active(sf_Call *c) {
    rp_AdcData *d = (rp_AdcData *)sf_data(c);
    if (d == NULL || d->state != RP_OBJ_ACTIVE)
        sf_error(c, "Adc is not open (closed, or init did not run)");
    return d;
}

static void rp_adc_init(sf_Call *c) {
    rp_AdcData *d = (rp_AdcData *)sf_data(c);
    sf_State *S = sf_state(c);
    int64_t pin;

    if (d->state != RP_OBJ_UNINIT)
        sf_error(c, "Adc is already initialized");

    pin = sf_int(c, 0);
    if (pin < 26 || pin > 28)
        sf_argerror(c, 0, "ADC pin must be 26, 27, or 28");

    check_pin_available(c, (uint32_t)pin);

    d->self_ref = sf_ref(S, sf_self(c));
    if (rp_hal_adc_init((uint32_t)pin) != 0) {
        sf_unref(S, d->self_ref);
        d->self_ref = 0;
        sf_error(c, "failed to initialize ADC on GPIO %d", (int)pin);
    }

    d->pin = (uint8_t)pin;
    d->state = RP_OBJ_ACTIVE;
    g_pin_owner[pin].kind = RP_OWN_ADC;
    g_pin_owner[pin].data = d;
}

static void rp_adc_read(sf_Call *c) {
    rp_AdcData *d = adc_require_active(c);
    uint16_t raw = rp_hal_adc_read_raw(d->pin);
    sf_retnum(c, (double)raw / 4095.0);
}

static void rp_adc_close(sf_Call *c) {
    rp_AdcData *d = (rp_AdcData *)sf_data(c);
    if (d != NULL)
        adc_release(sf_state(c), d);
}

static void rp_adc_free(sf_State *S, void *data) {
    adc_release(S, (rp_AdcData *)data);
}

/* ---------------- rp2040.Pwm ---------------- */

int rp_hal_pwm_calc(double req_hz, uint32_t *out_div16, uint16_t *out_top, double *out_actual_hz) {
    uint32_t sys_hz = rp_hal_pwm_sys_hz();
    double num, min_div16, n_f;
    uint32_t div16;
    uint64_t n;

    if (sys_hz == 0 || !isfinite(req_hz) || req_hz <= 0.0)
        return -1;

    num = 16.0 * (double)sys_hz;
    min_div16 = ceil(num / (req_hz * 65535.0));
    if (min_div16 < 16.0)
        min_div16 = 16.0;
    if (min_div16 > 4095.0)
        return -1;

    div16 = (uint32_t)min_div16;
    n_f = floor((num / ((double)div16 * req_hz)) + 0.5);
    if (n_f > 65535.0) {
        if (div16 < 4095u) {
            div16++;
            n_f = floor((num / ((double)div16 * req_hz)) + 0.5);
        }
        if (n_f > 65535.0)
            n_f = 65535.0;
    }
    if (n_f < 2.0)
        return -1;

    n = (uint64_t)n_f;
    *out_div16 = div16;
    *out_top = (uint16_t)(n - 1u); /* TOP <= 65534 -> level 0..65535 fits uint16_t */
    *out_actual_hz = num / ((double)div16 * (double)n);
    return 0;
}

static uint16_t duty_to_level(double ratio, uint16_t top) {
    uint32_t n = (uint32_t)top + 1u;
    double lv = floor(ratio * (double)n + 0.5);
    if (lv < 0.0) lv = 0.0;
    if (lv > (double)n) lv = (double)n;
    return (uint16_t)lv;
}

static void pwm_release(sf_State *S, rp_PwmData *d) {
    if (d->state == RP_OBJ_ACTIVE && g_pin_owner[d->pin].data == d) {
        rp_PwmSlice *sl = &g_pwm_slices[d->slice];
        int stop_slice = 0;
        if (sl->chan_owner[d->chan] == d)
            sl->chan_owner[d->chan] = NULL;
        if (sl->refcount > 0) {
            sl->refcount--;
            if (sl->refcount == 0) {
                sl->div16 = 0;
                sl->top = 0;
                sl->actual_hz = 0.0;
                stop_slice = 1;
            }
        }
        rp_hal_pwm_channel_close(d->pin, d->slice, d->chan, stop_slice);
        g_pin_owner[d->pin].kind = RP_OWN_NONE;
        g_pin_owner[d->pin].data = NULL;
    }
    if (d->self_ref != 0) {
        sf_unref(S, d->self_ref);
        d->self_ref = 0;
    }
    if (d->state == RP_OBJ_ACTIVE)
        d->state = RP_OBJ_CLOSED;
}

static rp_PwmData *pwm_require_active(sf_Call *c) {
    rp_PwmData *d = (rp_PwmData *)sf_data(c);
    if (d == NULL || d->state != RP_OBJ_ACTIVE)
        sf_error(c, "Pwm is not open (closed, or init did not run)");
    return d;
}

static void rp_pwm_init(sf_Call *c) {
    rp_PwmData *d = (rp_PwmData *)sf_data(c);
    sf_State *S = sf_state(c);
    int64_t pin;
    double req_hz = RP_PWM_DEF_FREQ;
    uint8_t slice, chan;
    uint32_t div16 = 0;
    uint16_t top = 0;
    double actual_hz = 0.0;
    rp_PwmSlice *sl;
    int first_on_slice;

    if (d->state != RP_OBJ_UNINIT)
        sf_error(c, "Pwm is already initialized");

    pin = sf_int(c, 0);
    check_user_gpio(c, 0, pin);

    if (!sf_isnil(c, 1))
        req_hz = sf_num(c, 1);
    if (!isfinite(req_hz) || req_hz < RP_PWM_MIN_FREQ || req_hz > RP_PWM_MAX_FREQ)
        sf_argerror(c, 1, "frequency must be a finite number from 8 to 1000000 Hz");

    check_pin_available(c, (uint32_t)pin);

    slice = (uint8_t)(((uint32_t)pin >> 1) & 7u);
    chan = (uint8_t)((uint32_t)pin & 1u);
    sl = &g_pwm_slices[slice];

    /* Block same (slice, chan) collisions such as GP0 vs GP16 */
    if (sl->chan_owner[chan] != NULL) {
        sf_error(c, "PWM slice %u channel %c is already in use by GPIO %u",
                 (unsigned)slice, chan == 0 ? 'A' : 'B', (unsigned)sl->chan_owner[chan]->pin);
    }

    if (rp_hal_pwm_calc(req_hz, &div16, &top, &actual_hz) != 0)
        sf_argerror(c, 1, "frequency %.2f Hz cannot be represented on this clock", req_hz);

    first_on_slice = (sl->refcount == 0);
    if (!first_on_slice && (sl->div16 != div16 || sl->top != top)) {
        rp_PwmData *other = sl->chan_owner[chan ^ 1u];
        unsigned other_pin = other != NULL ? (unsigned)other->pin : 0u;
        sf_error(c, "PWM slice %u is already at %.2f Hz (GPIO %u); pass the same frequency or use another slice",
                 (unsigned)slice, sl->actual_hz, other_pin);
    }

    d->self_ref = sf_ref(S, sf_self(c));

    if (rp_hal_pwm_channel_open((uint32_t)pin, slice, chan, div16, top, first_on_slice) != 0) {
        sf_unref(S, d->self_ref);
        d->self_ref = 0;
        sf_error(c, "failed to initialize PWM on GPIO %d", (int)pin);
    }

    if (first_on_slice) {
        sl->div16 = div16;
        sl->top = top;
        sl->actual_hz = actual_hz;
    }
    sl->refcount++;
    sl->chan_owner[chan] = d;

    d->pin = (uint8_t)pin;
    d->slice = slice;
    d->chan = chan;
    d->duty = 0.0;
    d->state = RP_OBJ_ACTIVE;
    g_pin_owner[pin].kind = RP_OWN_PWM;
    g_pin_owner[pin].data = d;
}

static void rp_pwm_setduty(sf_Call *c) {
    rp_PwmData *d = pwm_require_active(c);
    double r = sf_num(c, 0);
    rp_PwmSlice *sl = &g_pwm_slices[d->slice];

    if (!isfinite(r) || r < -RP_DUTY_EPS || r > 1.0 + RP_DUTY_EPS)
        sf_argerror(c, 0, "duty must be from 0 to 1");
    if (r < 0.0) r = 0.0;
    if (r > 1.0) r = 1.0;

    d->duty = r;
    rp_hal_pwm_channel_set_level(d->slice, d->chan, duty_to_level(r, sl->top));
    sf_ret(c, sf_self(c));
}

static void rp_pwm_getduty(sf_Call *c) {
    rp_PwmData *d = pwm_require_active(c);
    sf_retnum(c, d->duty);
}

static void rp_pwm_setfreq(sf_Call *c) {
    rp_PwmData *d = pwm_require_active(c);
    double req_hz = sf_num(c, 0);
    uint32_t div16 = 0;
    uint16_t top = 0;
    double actual_hz = 0.0;
    rp_PwmSlice *sl = &g_pwm_slices[d->slice];

    if (!isfinite(req_hz) || req_hz < RP_PWM_MIN_FREQ || req_hz > RP_PWM_MAX_FREQ)
        sf_argerror(c, 0, "frequency must be a finite number from 8 to 1000000 Hz");
    if (rp_hal_pwm_calc(req_hz, &div16, &top, &actual_hz) != 0)
        sf_argerror(c, 0, "frequency %.2f Hz cannot be represented on this clock", req_hz);

    if (sl->div16 == div16 && sl->top == top) {
        sf_ret(c, sf_self(c));
        return;
    }

    if (sl->refcount > 1) {
        rp_PwmData *other = sl->chan_owner[d->chan ^ 1u];
        unsigned other_pin = other != NULL ? (unsigned)other->pin : 0u;
        sf_error(c, "PWM slice %u is shared with GPIO %u at %.2f Hz; close it or use another slice",
                 (unsigned)d->slice, other_pin, sl->actual_hz);
    }

    rp_hal_pwm_slice_set_freq(d->slice, div16, top);
    sl->div16 = div16;
    sl->top = top;
    sl->actual_hz = actual_hz;
    rp_hal_pwm_channel_set_level(d->slice, d->chan, duty_to_level(d->duty, sl->top));
    sf_ret(c, sf_self(c));
}

static void rp_pwm_getfreq(sf_Call *c) {
    rp_PwmData *d = pwm_require_active(c);
    sf_retnum(c, g_pwm_slices[d->slice].actual_hz);
}

static void rp_pwm_close(sf_Call *c) {
    rp_PwmData *d = (rp_PwmData *)sf_data(c);
    if (d != NULL)
        pwm_release(sf_state(c), d);
}

static void rp_pwm_free(sf_State *S, void *data) {
    pwm_release(S, (rp_PwmData *)data);
}

/* ---------------- Registration & Hostlist Cache ---------------- */

int rp_host_register(sf_State *S) {
    return rp2040_register_tables(S, sizeof(rp_PinData), sizeof(rp_AdcData), sizeof(rp_PwmData));
}

typedef struct HostlistBuf {
    char *buf;
    size_t cap;
    size_t len;
    int overflow;
} HostlistBuf;

static void hostlist_write_cb(void *ud, const char *s, size_t n) {
    HostlistBuf *hb = (HostlistBuf *)ud;
    if (hb->len + n >= hb->cap) {
        hb->overflow = 1;
        return;
    }
    memcpy(hb->buf + hb->len, s, n);
    hb->len += n;
    hb->buf[hb->len] = '\0';
}

uint32_t rp_host_compute_hash_from_list(const char *hostlist, size_t len) {
    if (len == 0)
        return 0u;
    if (hostlist[len - 1] == '\n')
        len--;
    return rp_crc32(hostlist, len);
}

int rp_host_build_hostlist_cache(sf_Alloc alloc, void *ud,
                                 char *out_buf, size_t buf_cap, size_t *out_len, uint32_t *out_hash) {
    HostlistBuf hb;
    sf_State *S;

    hb.buf = out_buf;
    hb.cap = buf_cap;
    hb.len = 0;
    hb.overflow = 0;
    if (buf_cap > 0)
        out_buf[0] = '\0';

    S = sf_newstate(alloc, ud);
    if (S == NULL)
        return -1;
    if (rp_host_register(S) != SF_OK) {
        sf_close(S);
        return -2;
    }
    if (sf_hostlist(S, hostlist_write_cb, &hb) != SF_OK || hb.overflow) {
        sf_close(S);
        return -3;
    }
    sf_close(S);

    if (out_len != NULL)
        *out_len = hb.len;
    if (out_hash != NULL)
        *out_hash = rp_host_compute_hash_from_list(out_buf, hb.len);
    return 0;
}
