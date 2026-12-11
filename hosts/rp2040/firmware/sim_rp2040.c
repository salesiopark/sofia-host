/* PC RP2040 Hardware & Dual-Core Firmware Simulator (v3: Pin, Adc, Pwm).
   Links the exact production firmware modules (rp_alloc.c, rp_crc.c, rp_flash.c, rp_proto.c,
   rp_host.c, sofia-script/2-c) with:
   - Strict 2 MB NOR Flash emulator (4 KB erase, 256 B page align, no 0->1 flips)
   - Realistic 8-slice x 2-channel PWM hardware register model (first_on_slice resets both channels)
   - Realistic GPIO output latch vs pad level + IRQ generation counter + SPSC ring buffer
   - Mutex-protected Core 1 STOP vs Core 0 VM lifetime synchronization */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#endif

#include "sofia.h"
#include "rp_alloc.h"
#include "rp_crc.h"
#include "rp_flash.h"
#include "rp_hal.h"
#include "rp_host.h"
#include "rp_proto.h"
#include "rp_seed.h"

#define RP_FW_VERSION       "0.2.0-sim"
#define RP_MAX_LOADABLE_SFC (80u * 1024u)
#define RP_HOSTLIST_CAP     2048u

/* ---------------- Platform primitives ---------------- */

#ifdef _WIN32
static CRITICAL_SECTION g_tx_lock;
static CRITICAL_SECTION g_vm_lock;
static LARGE_INTEGER g_qpc_freq;
static LARGE_INTEGER g_qpc_start;

static void plat_init(void) {
    InitializeCriticalSection(&g_tx_lock);
    InitializeCriticalSection(&g_vm_lock);
    QueryPerformanceFrequency(&g_qpc_freq);
    QueryPerformanceCounter(&g_qpc_start);
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
}
static uint64_t plat_micros(void) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)((now.QuadPart - g_qpc_start.QuadPart) * 1000000LL / g_qpc_freq.QuadPart);
}
static void plat_sleep_ms(uint32_t ms) { Sleep(ms); }
static void tx_lock(void) { EnterCriticalSection(&g_tx_lock); }
static void tx_unlock(void) { LeaveCriticalSection(&g_tx_lock); }
static void vm_lock(void) { EnterCriticalSection(&g_vm_lock); }
static void vm_unlock(void) { LeaveCriticalSection(&g_vm_lock); }
#else
static pthread_mutex_t g_tx_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_vm_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_start_us = 0;

static uint64_t raw_micros(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)(ts.tv_nsec / 1000u);
}
static void plat_init(void) { g_start_us = raw_micros(); }
static uint64_t plat_micros(void) { return raw_micros() - g_start_us; }
static void plat_sleep_ms(uint32_t ms) { usleep((useconds_t)ms * 1000u); }
static void tx_lock(void) { pthread_mutex_lock(&g_tx_lock); }
static void tx_unlock(void) { pthread_mutex_unlock(&g_tx_lock); }
static void vm_lock(void) { pthread_mutex_lock(&g_vm_lock); }
static void vm_unlock(void) { pthread_mutex_unlock(&g_vm_lock); }
#endif

/* ---------------- Strict 2 MB NOR Flash Emulator ---------------- */

static uint8_t g_flash[RP_FLASH_TOTAL_BYTES];
static const char *g_flash_path = NULL;

static void flash_sim_load(const char *path) {
    memset(g_flash, 0xFF, sizeof g_flash);
    g_flash_path = path;
    if (path == NULL)
        return;
    FILE *f = fopen(path, "rb");
    if (f != NULL) {
        size_t n = fread(g_flash, 1, sizeof g_flash, f);
        (void)n;
        fclose(f);
    }
}

static void flash_sim_save(void) {
    if (g_flash_path == NULL)
        return;
    FILE *f = fopen(g_flash_path, "wb");
    if (f != NULL) {
        fwrite(g_flash, 1, sizeof g_flash, f);
        fclose(f);
    }
}

const uint8_t *rp_hal_flash_xip_ptr(uint32_t flash_offset) {
    if (flash_offset >= RP_FLASH_TOTAL_BYTES)
        return NULL;
    return &g_flash[flash_offset];
}

int rp_hal_flash_erase_sector(uint32_t flash_offset) {
    if ((flash_offset & (RP_FLASH_SECTOR_SIZE - 1u)) != 0u)
        return -1;
    if (flash_offset < RP_SLOT_A_OFFSET || flash_offset + RP_FLASH_SECTOR_SIZE > RP_FLASH_TOTAL_BYTES)
        return -1;
    memset(&g_flash[flash_offset], 0xFF, RP_FLASH_SECTOR_SIZE);
    flash_sim_save();
    return 0;
}

int rp_hal_flash_program_page(uint32_t flash_offset, const uint8_t *data, size_t len) {
    size_t i;
    if ((flash_offset & (RP_FLASH_PAGE_SIZE - 1u)) != 0u)
        return -1;
    if ((len & (RP_FLASH_PAGE_SIZE - 1u)) != 0u || len == 0)
        return -1;
    if (flash_offset < RP_SLOT_A_OFFSET || flash_offset + len > RP_FLASH_TOTAL_BYTES)
        return -1;
    for (i = 0; i < len; i++) {
        uint8_t cur = g_flash[flash_offset + i];
        uint8_t want = data[i];
        if ((cur & want) != want) {
            fprintf(stderr, "[sim] NOR violation at 0x%06X: cur=0x%02X want=0x%02X\n",
                    (unsigned)(flash_offset + i), (unsigned)cur, (unsigned)want);
            return -2;
        }
    }
    for (i = 0; i < len; i++)
        g_flash[flash_offset + i] &= data[i];
    flash_sim_save();
    return 0;
}

/* ---------------- Simulated Peripherals HAL ---------------- */

static volatile uint8_t g_stop_flag = 0;
static volatile int g_eof = 0;
static int g_led_state = 0;

static uint8_t g_gpio_out[30];
static uint8_t g_gpio_pad[30];
static uint8_t g_gpio_irq[30];
static uint32_t g_isr_pin_gen[30];

static rp_PinEvent g_ev_ring[64];
static volatile uint32_t g_ev_head = 0, g_ev_tail = 0, g_ev_drops = 0;

typedef struct SimPwmSlice {
    int enabled;
    uint32_t div16;
    uint16_t top;
    uint16_t level[2];
} SimPwmSlice;

static SimPwmSlice g_sim_pwm[8];

uint32_t rp2040_seed(void) { return 0x12345678u; }
uint64_t rp_hal_millis(void) { return plat_micros() / 1000u; }
uint64_t rp_hal_micros(void) { return plat_micros(); }
int rp_hal_stop_requested(void) { return g_stop_flag != 0; }
void rp_hal_sleep_ms_step(uint32_t ms) {
    uint64_t end = plat_micros() + (uint64_t)ms * 1000u;
    while (!g_stop_flag && plat_micros() < end)
        plat_sleep_ms(1);
}

void rp_hal_led(int on) { g_led_state = on ? 1 : 0; }
void rp_hal_led_restore(void) { g_led_state = 0; }
double rp_hal_temp_c(void) { return 24.5; }
void rp_hal_board_id(char out_hex[17]) { memcpy(out_hex, "SIMRP20400000002", 17); }

int rp_hal_gpio_init(uint32_t pin, int mode, int initial_out) {
    if (pin >= 30u) return -1;
    if (mode == RP_PIN_OUT) {
        g_gpio_out[pin] = initial_out ? 1u : 0u;
        g_gpio_pad[pin] = g_gpio_out[pin];
    } else if (mode == RP_PIN_IN_PULL_UP) {
        g_gpio_pad[pin] = 1u;
    } else {
        g_gpio_pad[pin] = 0u;
    }
    return 0;
}
void rp_hal_gpio_deinit(uint32_t pin) {
    if (pin < 30u) {
        g_gpio_irq[pin] = 0;
        g_gpio_out[pin] = 0;
        g_gpio_pad[pin] = 0;
    }
}
int rp_hal_gpio_read(uint32_t pin) { return pin < 30u ? g_gpio_pad[pin] : 0; }
int rp_hal_gpio_get_out_level(uint32_t pin) { return pin < 30u ? g_gpio_out[pin] : 0; }
void rp_hal_gpio_write(uint32_t pin, int value) {
    if (pin < 30u) {
        g_gpio_out[pin] = value ? 1u : 0u;
        g_gpio_pad[pin] = g_gpio_out[pin];
    }
}
int rp_hal_gpio_irq_enable(uint32_t pin, int enable) {
    if (pin >= 30u) return -1;
    g_gpio_irq[pin] = enable ? 1u : 0u;
    return 0;
}
void rp_hal_gpio_set_gen(uint32_t pin, uint32_t gen) {
    if (pin < 30u) g_isr_pin_gen[pin] = gen;
}
int rp_hal_pin_event_pop(rp_PinEvent *out) {
    if (g_ev_tail == g_ev_head) return 0;
    *out = g_ev_ring[g_ev_tail];
    g_ev_tail = (g_ev_tail + 1u) & 63u;
    return 1;
}
void rp_hal_pin_event_clear(void) { g_ev_tail = g_ev_head; g_ev_drops = 0; }
uint32_t rp_hal_pin_event_drops(void) { return g_ev_drops; }

/* PWM hardware register model (125 MHz RP2040 clk_sys) */
uint32_t rp_hal_pwm_sys_hz(void) { return 125000000u; }

int rp_hal_pwm_channel_open(uint32_t pin, uint8_t slice, uint8_t chan,
                            uint32_t div16, uint16_t top, int first_on_slice) {
    if (pin >= 30u || slice >= 8u || chan > 1u) return -1;
    if (first_on_slice) {
        /* Emulate real RP2040 pwm_init(): resets both A & B compare registers! */
        g_sim_pwm[slice].enabled = 1;
        g_sim_pwm[slice].div16 = div16;
        g_sim_pwm[slice].top = top;
        g_sim_pwm[slice].level[0] = 0;
        g_sim_pwm[slice].level[1] = 0;
    } else {
        /* Second channel leaves partner channel's level untouched! */
        g_sim_pwm[slice].level[chan] = 0;
    }
    return 0;
}

void rp_hal_pwm_slice_set_freq(uint8_t slice, uint32_t div16, uint16_t top) {
    if (slice < 8u) {
        g_sim_pwm[slice].div16 = div16;
        g_sim_pwm[slice].top = top;
    }
}

void rp_hal_pwm_channel_set_level(uint8_t slice, uint8_t chan, uint16_t level) {
    if (slice < 8u && chan <= 1u)
        g_sim_pwm[slice].level[chan] = level;
}

void rp_hal_pwm_channel_close(uint32_t pin, uint8_t slice, uint8_t chan, int stop_slice) {
    (void)pin;
    if (slice < 8u && chan <= 1u)
        g_sim_pwm[slice].level[chan] = 0;
    if (stop_slice && slice < 8u)
        g_sim_pwm[slice].enabled = 0;
}

/* ADC mock (GP26=2048, GP27=1024, GP28=4095 for full-scale 1.0 check) */
int rp_hal_adc_init(uint32_t pin) { return (pin >= 26u && pin <= 28u) ? 0 : -1; }
void rp_hal_adc_deinit(uint32_t pin) { (void)pin; }
uint16_t rp_hal_adc_read_raw(uint32_t pin) {
    if (pin == 26u) return 2048u;
    if (pin == 27u) return 1024u;
    if (pin == 28u) return 4095u;
    return 0u;
}

/* ---------------- Dual-core Shared State ---------------- */

static uint8_t g_vm_arena[RP_VM_POOL_BYTES];
static rp_Pool g_vm_pool;
static char g_hostlist_cache[RP_HOSTLIST_CAP];
static size_t g_hostlist_len = 0;
static uint32_t g_host_api_hash = 0;
static char g_board_id[17];

static volatile uint8_t g_board_state = RP_STATE_IDLE;
static volatile int8_t g_active_slot = -1;
static volatile uint32_t g_last_mem_used = 0;
static volatile uint32_t g_last_mem_peak = 0;
static sf_State *volatile g_active_vm = NULL;

static rp_TxRing g_stdout_ring;
static rp_CmdQueue g_cmd_queue;
static rp_UploadCtx g_upload;

static void vm_set_active(sf_State *S) {
    vm_lock();
    g_active_vm = S;
    if (S != NULL && g_stop_flag)
        sf_request_stop(S);
    vm_unlock();
}

static void vm_request_stop_locked(void) {
    vm_lock();
    if (g_active_vm != NULL)
        sf_request_stop(g_active_vm);
    vm_unlock();
}

static void send_frame_now(uint8_t type, uint8_t seq, const uint8_t *payload, uint16_t len) {
    uint8_t wire[RP_PROTO_COBS_MAX];
    size_t wlen = rp_frame_encode(type, seq, payload, len, wire);
    tx_lock();
    fwrite(wire, 1, wlen, stdout);
    fflush(stdout);
    tx_unlock();
}

static void flush_stdout_ring(void) {
    uint8_t buf[RP_PROTO_MAX_PAYLOAD];
    int had_drop = 0;
    size_t n = rp_txring_read(&g_stdout_ring, buf + 1, sizeof(buf) - 1, &had_drop);
    if (n > 0) {
        buf[0] = (uint8_t)(had_drop ? 1u : 0u);
        send_frame_now(RP_PKT_STDOUT, 0, buf, (uint16_t)(1u + n));
    }
}

static void send_info(uint8_t seq) {
    uint8_t p[96];
    size_t vlen = strlen(RP_FW_VERSION);
    rp_put_u16(p + 0, RP_SFC_FORMAT_VER);
    p[2] = g_board_state;
    p[3] = (uint8_t)g_active_slot;
    rp_put_u32(p + 4, RP_VM_POOL_BYTES);
    rp_put_u32(p + 8, RP_MAX_LOADABLE_SFC);
    rp_put_u32(p + 12, RP_SLOT_MAX_SFC);
    rp_put_u32(p + 16, g_host_api_hash);
    rp_put_u32(p + 20, 0);
    rp_put_u32(p + 24, 0);
    memcpy(p + 28, g_board_id, 16);
    memcpy(p + 44, RP_FW_VERSION, vlen);
    send_frame_now(RP_PKT_INFO, seq, p, (uint16_t)(44u + vlen));
}

static void send_hostlist(uint8_t seq) {
    size_t off = 0;
    const size_t chunk_max = RP_PROTO_MAX_PAYLOAD - 4u;
    while (off < g_hostlist_len) {
        uint8_t p[RP_PROTO_MAX_PAYLOAD];
        size_t take = g_hostlist_len - off;
        if (take > chunk_max) take = chunk_max;
        rp_put_u16(p + 0, (uint16_t)off);
        rp_put_u16(p + 2, (uint16_t)g_hostlist_len);
        memcpy(p + 4, g_hostlist_cache + off, take);
        send_frame_now(RP_PKT_HOSTLIST_CHUNK, seq, p, (uint16_t)(4u + take));
        off += take;
    }
}

static void send_ack(uint8_t req_type, uint8_t seq, uint8_t code) {
    uint8_t p[2] = { req_type, code };
    send_frame_now(RP_PKT_ACK, seq, p, 2);
}

static void send_nack(uint8_t req_type, uint8_t seq, uint8_t code, const char *msg) {
    uint8_t p[160];
    size_t mlen = msg != NULL ? strlen(msg) : 0;
    if (mlen > sizeof(p) - 2) mlen = sizeof(p) - 2;
    p[0] = req_type;
    p[1] = code;
    if (mlen > 0) memcpy(p + 2, msg, mlen);
    send_frame_now(RP_PKT_NACK, seq, p, (uint16_t)(2u + mlen));
}

static void send_status(uint8_t state, int8_t slot, const char *msg) {
    uint8_t p[160];
    size_t mlen = msg != NULL ? strlen(msg) : 0;
    if (mlen > sizeof(p) - 10) mlen = sizeof(p) - 10;
    p[0] = state;
    p[1] = (uint8_t)slot;
    rp_put_u32(p + 2, g_last_mem_used);
    rp_put_u32(p + 6, g_last_mem_peak);
    if (mlen > 0) memcpy(p + 10, msg, mlen);
    send_frame_now(RP_PKT_STATUS, 0, p, (uint16_t)(10u + mlen));
}

static void send_error(uint8_t kind, const char *msg, size_t mlen) {
    uint8_t p[RP_PROTO_MAX_PAYLOAD];
    if (mlen > sizeof(p) - 1) mlen = sizeof(p) - 1;
    p[0] = kind;
    if (mlen > 0 && msg != NULL) memcpy(p + 1, msg, mlen);
    send_frame_now(RP_PKT_ERROR, 0, p, (uint16_t)(1u + mlen));
}

/* ---------------- Core 1 thread: COBS RX over stdin ---------------- */

static void core1_rx_loop(void) {
    rp_RxParser rx;
    rp_Frame frame;
    int ch;
    rp_rx_init(&rx);
    while ((ch = fgetc(stdin)) != EOF) {
        if (rp_rx_feed(&rx, (uint8_t)ch, &frame) != 1)
            continue;
        if (frame.type == RP_PKT_HELLO) {
            send_info(frame.seq);
        } else if (frame.type == RP_PKT_GET_HOSTLIST) {
            send_hostlist(frame.seq);
        } else if (frame.type == RP_PKT_STOP) {
            g_stop_flag = 1;
            vm_request_stop_locked();
            while (!rp_cmdq_push(&g_cmd_queue, &frame))
                plat_sleep_ms(1);
        } else {
            if (frame.type == RP_PKT_UPLOAD_BEGIN || frame.type == RP_PKT_BOOTSEL) {
                g_stop_flag = 1;
                vm_request_stop_locked();
            }
            while (!rp_cmdq_push(&g_cmd_queue, &frame))
                plat_sleep_ms(1);
        }
    }
    g_eof = 1;
    g_stop_flag = 1;
    vm_request_stop_locked();
}

#ifdef _WIN32
static DWORD WINAPI core1_thread(LPVOID arg) { (void)arg; core1_rx_loop(); return 0; }
#else
static void *core1_thread(void *arg) { (void)arg; core1_rx_loop(); return NULL; }
#endif

/* ---------------- Core 0: Sofia VM runner ---------------- */

static int g_standalone_mode = 0;

static void sim_write_cb(void *ud, const char *s, size_t n) {
    (void)ud;
    if (g_standalone_mode) {
        fwrite(s, 1, n, stdout);
        fflush(stdout);
    } else {
        rp_txring_write(&g_stdout_ring, s, n, 1);
        flush_stdout_ring();
    }
}

static int run_slot(const rp_SlotInfo *slot) {
    sf_State *S;
    int rc;

    g_stop_flag = 0;
    g_active_slot = (int8_t)slot->slot_index;
    g_board_state = RP_STATE_RUNNING;

    rp_host_reset();
    rp_pool_init(&g_vm_pool, g_vm_arena, sizeof g_vm_arena);
    S = sf_newstate(rp_alloc_cb, &g_vm_pool);
    if (S == NULL) {
        g_board_state = RP_STATE_OOM;
        if (!g_standalone_mode) send_error(RP_ERR_LOAD_OOM, "failed to allocate VM state", 27);
        return 1;
    }

    sf_setwrite(S, sim_write_cb, NULL);
    if (rp_host_register(S) != SF_OK) {
        sf_close(S);
        g_board_state = RP_STATE_ERROR;
        return 1;
    }

    vm_set_active(S);
    if (!g_standalone_mode)
        send_status(RP_STATE_RUNNING, g_active_slot, "running");

    rc = sf_runbytecode(S, slot->xip_body, slot->hdr.sfc_size);
    flush_stdout_ring();

    g_last_mem_used = (uint32_t)sf_memused(S);
    g_last_mem_peak = (uint32_t)g_vm_pool.peak;
    vm_set_active(NULL);

    if (rc == SF_OK) {
        g_board_state = RP_STATE_IDLE;
        if (!g_standalone_mode)
            send_status(RP_STATE_IDLE, g_active_slot, "finished");
    } else if (sf_stopped(S)) {
        g_board_state = RP_STATE_IDLE;
        if (!g_standalone_mode) {
            send_error(RP_ERR_STOPPED, "program stopped by host", 23);
            send_status(RP_STATE_IDLE, g_active_slot, "stopped");
        }
    } else {
        size_t elen = 0;
        const char *emsg = sf_errormsg(S, &elen);
        uint8_t kind = (strstr(emsg, "not enough memory") != NULL) ? RP_ERR_LOAD_OOM : RP_ERR_RUNTIME;
        g_board_state = (kind == RP_ERR_LOAD_OOM) ? RP_STATE_OOM : RP_STATE_ERROR;
        if (g_standalone_mode) {
            fprintf(stderr, "ERROR: %s\n", emsg);
        } else {
            send_error(kind, emsg, elen);
            send_status(g_board_state, g_active_slot, "error");
        }
    }

    sf_close(S);
    rp_host_reset();
    g_stop_flag = 0;
    return rc == SF_OK ? 0 : 1;
}

static void handle_command(const rp_Frame *cmd) {
    switch (cmd->type) {
    case RP_PKT_STOP:
        g_stop_flag = 0;
        g_board_state = RP_STATE_IDLE;
        send_ack(RP_PKT_STOP, cmd->seq, 0);
        break;

    case RP_PKT_UPLOAD_BEGIN: {
        uint32_t sfc_size, sfc_crc;
        uint16_t sfc_ver, flags;
        int rc;
        if (cmd->len < 12) {
            send_nack(RP_PKT_UPLOAD_BEGIN, cmd->seq, 1, "bad payload length");
            break;
        }
        sfc_size = rp_get_u32(cmd->payload + 0);
        sfc_crc  = rp_get_u32(cmd->payload + 4);
        sfc_ver  = rp_get_u16(cmd->payload + 8);
        flags    = rp_get_u16(cmd->payload + 10);
        if (sfc_size > RP_MAX_LOADABLE_SFC) {
            send_nack(RP_PKT_UPLOAD_BEGIN, cmd->seq, 2, "sfc exceeds max_loadable_sfc_bytes");
            break;
        }
        rc = rp_upload_begin(&g_upload, sfc_size, sfc_crc, sfc_ver, flags, g_host_api_hash);
        if (rc != 0)
            send_nack(RP_PKT_UPLOAD_BEGIN, cmd->seq, (uint8_t)(-rc), "upload begin rejected");
        else
            send_ack(RP_PKT_UPLOAD_BEGIN, cmd->seq, (uint8_t)g_upload.target_slot);
        break;
    }

    case RP_PKT_UPLOAD_CHUNK: {
        uint32_t off;
        int rc;
        if (cmd->len < 4) {
            send_nack(RP_PKT_UPLOAD_CHUNK, cmd->seq, 1, "short chunk");
            break;
        }
        off = rp_get_u32(cmd->payload + 0);
        rc = rp_upload_chunk(&g_upload, off, cmd->payload + 4, (size_t)(cmd->len - 4u));
        if (rc != 0)
            send_nack(RP_PKT_UPLOAD_CHUNK, cmd->seq, (uint8_t)(-rc), "chunk write failed");
        else
            send_ack(RP_PKT_UPLOAD_CHUNK, cmd->seq, 0);
        break;
    }

    case RP_PKT_UPLOAD_COMMIT: {
        rp_SlotInfo info;
        int rc = rp_upload_commit(&g_upload, &info);
        if (rc != 0) {
            send_nack(RP_PKT_UPLOAD_COMMIT, cmd->seq, (uint8_t)(-rc), "commit/CRC verify failed");
        } else {
            g_active_slot = (int8_t)info.slot_index;
            send_ack(RP_PKT_UPLOAD_COMMIT, cmd->seq, (uint8_t)info.slot_index);
        }
        break;
    }

    case RP_PKT_RUN: {
        rp_SlotInfo slot;
        int8_t req = (cmd->len >= 1) ? (int8_t)cmd->payload[0] : -1;
        int ok = (req == 0 || req == 1)
                 ? rp_flash_validate_slot(req, g_host_api_hash, &slot)
                 : rp_flash_find_best_slot(g_host_api_hash, &slot);
        if (!ok) {
            send_nack(RP_PKT_RUN, cmd->seq, 1, "no valid bytecode slot");
            break;
        }
        send_ack(RP_PKT_RUN, cmd->seq, (uint8_t)slot.slot_index);
        run_slot(&slot);
        break;
    }

    case RP_PKT_ERASE_SLOT: {
        int8_t req = (cmd->len >= 1) ? (int8_t)cmd->payload[0] : -1;
        int rc = 0;
        if (req == -1) {
            rc |= rp_flash_erase_slot(0);
            rc |= rp_flash_erase_slot(1);
        } else {
            rc = rp_flash_erase_slot(req);
        }
        if (rc != 0)
            send_nack(RP_PKT_ERASE_SLOT, cmd->seq, 1, "erase failed");
        else
            send_ack(RP_PKT_ERASE_SLOT, cmd->seq, 0);
        break;
    }

    default:
        send_nack(cmd->type, cmd->seq, 0xFFu, "unknown command");
        break;
    }
}

int main(int argc, char **argv) {
    const char *flash_file = NULL;
    int i;

    plat_init();
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--flash") == 0 && i + 1 < argc) {
            flash_file = argv[++i];
        } else if (strcmp(argv[i], "--standalone-boot") == 0) {
            g_standalone_mode = 1;
        }
    }

    flash_sim_load(flash_file);
    rp_txring_init(&g_stdout_ring);
    rp_cmdq_init(&g_cmd_queue);
    rp_hal_board_id(g_board_id);

    rp_pool_init(&g_vm_pool, g_vm_arena, sizeof g_vm_arena);
    if (rp_host_build_hostlist_cache(rp_alloc_cb, &g_vm_pool,
                                     g_hostlist_cache, sizeof g_hostlist_cache,
                                     &g_hostlist_len, &g_host_api_hash) != 0) {
        fprintf(stderr, "sim_rp2040: failed to build hostlist cache\n");
        return 1;
    }

    if (g_standalone_mode) {
        rp_SlotInfo slot;
        if (!rp_flash_find_best_slot(g_host_api_hash, &slot)) {
            fprintf(stderr, "sim_rp2040: no valid autorun slot in flash\n");
            return 2;
        }
        return run_slot(&slot);
    }

    {
#ifdef _WIN32
        HANDLE th = CreateThread(NULL, 0, core1_thread, NULL, 0, NULL);
#else
        pthread_t th;
        pthread_create(&th, NULL, core1_thread, NULL);
#endif
        while (!g_eof) {
            rp_Frame cmd;
            if (rp_cmdq_pop(&g_cmd_queue, &cmd))
                handle_command(&cmd);
            else
                plat_sleep_ms(2);
        }
#ifdef _WIN32
        WaitForSingleObject(th, INFINITE);
        CloseHandle(th);
#else
        pthread_join(th, NULL);
#endif
    }
    return 0;
}
