/* Sofia 'rp2040' host module registration and lifecycle hooks. */
#ifndef RP_HOST_H
#define RP_HOST_H

#include <stddef.h>
#include <stdint.h>
#include "sofia.h"

/* Reset per-VM host state (pin callbacks, PWM slice refcounts, re-entrancy guard).
   Call before registering rp2040 on a fresh sf_State and after sf_close(). */
void rp_host_reset(void);

/* Register 'rp2040' module and its classes (Pin, PWM, ADC, I2C) on S. */
int rp_host_register(sf_State *S);

/* Compute the host API hash from a hostlist text (matching sofia-script/2-c sf_hostapihash). */
uint32_t rp_host_compute_hash_from_list(const char *hostlist, size_t len);

/* Cache hostlist string + host_api_hash into static buffers once at boot using the given allocator. */
int rp_host_build_hostlist_cache(sf_Alloc alloc, void *ud,
                                 char *out_buf, size_t buf_cap, size_t *out_len, uint32_t *out_hash);

#endif
