/* Single source of truth for the 'rp2040' Sofia host module (v3: Pin, Adc, Pwm).
   Included by both firmware/rp_host.c (real implementations) and firmware/hostlist_gen.c
   (with RP_REGS_STUBS=1) so host_api_hash is always identical between firmware and PC tools. */
#ifndef RP_REGS_H
#define RP_REGS_H

#include "sofia.h"
#include "rp_hal.h"

#ifdef RP_REGS_STUBS
static void rp_stub_fn(sf_Call *c) { (void)c; }
#define RP_FN(sym)   rp_stub_fn
#define RP_DATA(sz)  0
#define RP_FREE(fn)  NULL
#else
static void rp_fn_sleep(sf_Call *c);
static void rp_fn_poll(sf_Call *c);
static void rp_fn_millis(sf_Call *c);
static void rp_fn_micros(sf_Call *c);
static void rp_fn_led(sf_Call *c);
static void rp_fn_tempc(sf_Call *c);
static void rp_fn_memused(sf_Call *c);

static void rp_pin_init(sf_Call *c);
static void rp_pin_read(sf_Call *c);
static void rp_pin_write(sf_Call *c);
static void rp_pin_toggle(sf_Call *c);
static void rp_pin_setmode(sf_Call *c);
static void rp_pin_getmode(sf_Call *c);
static void rp_pin_onchange(sf_Call *c);
static void rp_pin_close(sf_Call *c);
static void rp_pin_free(sf_State *S, void *data);

static void rp_adc_init(sf_Call *c);
static void rp_adc_read(sf_Call *c);
static void rp_adc_close(sf_Call *c);
static void rp_adc_free(sf_State *S, void *data);

static void rp_pwm_init(sf_Call *c);
static void rp_pwm_setduty(sf_Call *c);
static void rp_pwm_getduty(sf_Call *c);
static void rp_pwm_setfreq(sf_Call *c);
static void rp_pwm_getfreq(sf_Call *c);
static void rp_pwm_close(sf_Call *c);
static void rp_pwm_free(sf_State *S, void *data);

#define RP_FN(sym)   sym
#define RP_DATA(sz)  (sz)
#define RP_FREE(fn)  (fn)
#endif

static inline int rp2040_register_tables(sf_State *S, size_t pin_sz, size_t adc_sz, size_t pwm_sz) {
    (void)pin_sz; (void)adc_sz; (void)pwm_sz;
    static const sf_Reg mod_members[] = {
        SF_FUNC("sleep",   RP_FN(rp_fn_sleep),   "n"),
        SF_FUNC("poll",    RP_FN(rp_fn_poll),    ""),
        SF_FUNC("millis",  RP_FN(rp_fn_millis),  ""),
        SF_FUNC("micros",  RP_FN(rp_fn_micros),  ""),
        SF_FUNC("led",     RP_FN(rp_fn_led),     "b"),
        SF_FUNC("tempC",   RP_FN(rp_fn_tempc),   ""),
        SF_FUNC("memUsed", RP_FN(rp_fn_memused), ""),
        SF_NUM("OUT",          RP_PIN_OUT),
        SF_NUM("IN",           RP_PIN_IN),
        SF_NUM("IN_PULL_UP",   RP_PIN_IN_PULL_UP),
        SF_NUM("IN_PULL_DOWN", RP_PIN_IN_PULL_DOWN),
        SF_END
    };
    static const sf_Reg pin_methods[] = {
        SF_FUNC("init",     RP_FN(rp_pin_init),     "i|ib"),
        SF_FUNC("read",     RP_FN(rp_pin_read),     ""),
        SF_FUNC("write",    RP_FN(rp_pin_write),    "b"),
        SF_FUNC("toggle",   RP_FN(rp_pin_toggle),   ""),
        SF_FUNC("setMode",  RP_FN(rp_pin_setmode),  "i|b"),
        SF_FUNC("getMode",  RP_FN(rp_pin_getmode),  ""),
        SF_FUNC("onChange", RP_FN(rp_pin_onchange), "|f"),
        SF_FUNC("close",    RP_FN(rp_pin_close),    ""),
        SF_END
    };
    static const sf_Reg adc_methods[] = {
        SF_FUNC("init",  RP_FN(rp_adc_init),  "i"),
        SF_FUNC("read",  RP_FN(rp_adc_read),  ""),
        SF_FUNC("close", RP_FN(rp_adc_close), ""),
        SF_END
    };
    static const sf_Reg pwm_methods[] = {
        SF_FUNC("init",    RP_FN(rp_pwm_init),    "i|n"),
        SF_FUNC("setDuty", RP_FN(rp_pwm_setduty), "n"),
        SF_FUNC("getDuty", RP_FN(rp_pwm_getduty), ""),
        SF_FUNC("setFreq", RP_FN(rp_pwm_setfreq), "n"),
        SF_FUNC("getFreq", RP_FN(rp_pwm_getfreq), ""),
        SF_FUNC("close",   RP_FN(rp_pwm_close),   ""),
        SF_END
    };
    sf_ClassReg pin_cls = { "Pin", NULL, NULL, pin_methods, RP_DATA(pin_sz), RP_FREE(rp_pin_free) };
    sf_ClassReg adc_cls = { "Adc", NULL, NULL, adc_methods, RP_DATA(adc_sz), RP_FREE(rp_adc_free) };
    sf_ClassReg pwm_cls = { "Pwm", NULL, NULL, pwm_methods, RP_DATA(pwm_sz), RP_FREE(rp_pwm_free) };
    int rc;

    if ((rc = sf_module(S, "rp2040", mod_members)) != SF_OK) return rc;
    if ((rc = sf_moduleclass(S, "rp2040", &pin_cls)) != SF_OK) return rc;
    if ((rc = sf_moduleclass(S, "rp2040", &adc_cls)) != SF_OK) return rc;
    if ((rc = sf_moduleclass(S, "rp2040", &pwm_cls)) != SF_OK) return rc;
    return SF_OK;
}

#endif
