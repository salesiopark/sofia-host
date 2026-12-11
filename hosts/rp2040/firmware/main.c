/* SofiaScript RP2040 Dual-Core Firmware:
   - Core 1: TinyUSB CDC + COBS framing + immediate HELLO/INFO/GET_HOSTLIST/STOP + non-blocking TX + watchdog.
   - Core 0: Boot / Safe Mode / Flash A/B slot manager / 176 KB fixed-pool Sofia VM runner.
   - isr_hardfault override: records fault PC/LR in watchdog scratch[1..2] and forces watchdog reset. */
#include <string.h>
#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "pico/multicore.h"
#include "pico/flash.h"
#include "hardware/gpio.h"
#include "hardware/structs/ioqspi.h"
#include "hardware/structs/sio.h"
#include "hardware/structs/watchdog.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "tusb.h"
#ifdef CYW43_WL_GPIO_LED_PIN
#include "pico/cyw43_arch.h"
extern void rp_hal_cyw43_mark_ready(int ok);
#endif

#include "sofia.h"
#include "rp_alloc.h"
#include "rp_crc.h"
#include "rp_flash.h"
#include "rp_hal.h"
#include "rp_host.h"
#include "rp_proto.h"

#define RP_FW_VERSION       "0.2.0"
#define RP_MAX_LOADABLE_SFC (80u * 1024u) /* conservative loader + verifier peak cap in 176 KB pool */
#define RP_HOSTLIST_CAP     2048u
#define RP_WDT_TIMEOUT_MS   4000u         /* RP2040-E1 safe upper bound (< 8.3s) */
#define RP_STOP_WDT_MS      1500u         /* watchdog resets if Core 0 ignores STOP > 1.5s */

/* Linker symbol marking end of firmware image in XIP Flash */
extern char __flash_binary_end[];
extern void rp_usb_set_serial(const char *hex16);

/* Dedicated 176 KB VM arena in SRAM */
static uint8_t g_vm_arena[RP_VM_POOL_BYTES] __attribute__((aligned(8)));
static rp_Pool g_vm_pool;

/* Pre-cached read-only hostlist & hash (populated once at boot on Core 0 before Core 1 starts) */
static char g_hostlist_cache[RP_HOSTLIST_CAP];
static size_t g_hostlist_len = 0;
static uint32_t g_host_api_hash = 0;
static char g_board_id[17];

/* Shared inter-core state */
volatile uint8_t g_rp_stop_flag = 0;
static volatile uint32_t g_stop_requested_ms = 0;
static volatile uint8_t g_board_state = RP_STATE_IDLE;
static volatile uint8_t g_host_seen = 0;
static volatile int8_t g_active_slot = -1;
static volatile uint32_t g_last_mem_used = 0;
static volatile uint32_t g_last_mem_peak = 0;
static sf_State *volatile g_active_vm = NULL;
static spin_lock_t *g_vm_lock = NULL;

static void vm_set_active(sf_State *S) {
    uint32_t irq = spin_lock_blocking(g_vm_lock);
    g_active_vm = S;
    if (S != NULL && g_rp_stop_flag)
        sf_request_stop(S);
    spin_unlock(g_vm_lock, irq);
}

static void vm_request_stop_locked(void) {
    uint32_t irq = spin_lock_blocking(g_vm_lock);
    if (g_active_vm != NULL)
        sf_request_stop(g_active_vm);
    spin_unlock(g_vm_lock, irq);
}

static rp_TxRing g_stdout_ring;
static rp_CmdQueue g_cmd_queue;
static rp_CmdQueue g_resp_queue; /* Core 0 -> Core 1 control/status frames */

static rp_UploadCtx g_upload;

/* ---------------- HardFault handler ---------------- */

__attribute__((used))
void hardfault_c(uint32_t *stack_frame) {
    watchdog_hw->scratch[0] = watchdog_hw->scratch[0] + 1u;
    watchdog_hw->scratch[1] = stack_frame[6]; /* stacked PC */
    watchdog_hw->scratch[2] = stack_frame[5]; /* stacked LR */
    watchdog_reboot(0, 0, 1);
    while (1) {
        tight_loop_contents();
    }
}

void __attribute__((naked)) isr_hardfault(void) {
    __asm volatile(
        "mov r0, lr\n"
        "movs r1, #4\n"
        "tst r0, r1\n"
        "beq 1f\n"
        "mrs r0, psp\n"
        "b hardfault_c\n"
        "1:\n"
        "mrs r0, msp\n"
        "b hardfault_c\n"
    );
}

/* ---------------- Post-boot BOOTSEL reader (executes from RAM) ---------------- */

static bool __no_inline_not_in_flash_func(read_bootsel_button)(void) {
    const uint CS_PIN_INDEX = 1;
    uint32_t flags = save_and_disable_interrupts();
    hw_write_masked(&ioqspi_hw->io[CS_PIN_INDEX].ctrl,
                    GPIO_OVERRIDE_LOW << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                    IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);
    for (volatile int i = 0; i < 1000; i++) {
        tight_loop_contents();
    }
    bool pressed = !(sio_hw->gpio_hi_in & (1u << CS_PIN_INDEX));
    hw_write_masked(&ioqspi_hw->io[CS_PIN_INDEX].ctrl,
                    GPIO_OVERRIDE_NORMAL << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                    IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);
    restore_interrupts(flags);
    return pressed;
}

/* ---------------- USB TX helpers (called from Core 1 only) ---------------- */

static void cdc_write_all(const uint8_t *buf, size_t len) {
    size_t sent = 0;
    uint32_t t0 = to_ms_since_boot(get_absolute_time());
    if (!tud_mounted())
        return;
    while (sent < len && tud_mounted()) {
        uint32_t avail = tud_cdc_write_available();
        if (avail > 0) {
            uint32_t chunk = (uint32_t)(len - sent);
            if (chunk > avail)
                chunk = avail;
            sent += tud_cdc_write(buf + sent, chunk);
            tud_cdc_write_flush();
        }
        tud_task();
        if (to_ms_since_boot(get_absolute_time()) - t0 > 200u)
            break; /* never deadlock Core 1 */
    }
}

static void core1_send_frame(uint8_t type, uint8_t seq, const uint8_t *payload, uint16_t len) {
    uint8_t wire[RP_PROTO_COBS_MAX];
    size_t wlen = rp_frame_encode(type, seq, payload, len, wire);
    cdc_write_all(wire, wlen);
}

static void core0_post_frame(uint8_t type, uint8_t seq, const uint8_t *payload, uint16_t len) {
    rp_Frame f;
    uint32_t t0 = to_ms_since_boot(get_absolute_time());
    f.type = type;
    f.seq = seq;
    f.len = len > RP_PROTO_MAX_PAYLOAD ? RP_PROTO_MAX_PAYLOAD : len;
    if (f.len > 0 && payload != NULL)
        memcpy(f.payload, payload, f.len);
    while (!rp_cmdq_push(&g_resp_queue, &f)) {
        if (!tud_mounted() || to_ms_since_boot(get_absolute_time()) - t0 > 100u)
            break;
        tight_loop_contents();
    }
}

static void core0_send_ack(uint8_t req_type, uint8_t seq, uint8_t code) {
    uint8_t p[2] = { req_type, code };
    core0_post_frame(RP_PKT_ACK, seq, p, 2);
}

static void core0_send_nack(uint8_t req_type, uint8_t seq, uint8_t code, const char *msg) {
    uint8_t p[160];
    size_t mlen = msg != NULL ? strlen(msg) : 0;
    if (mlen > sizeof(p) - 2)
        mlen = sizeof(p) - 2;
    p[0] = req_type;
    p[1] = code;
    if (mlen > 0)
        memcpy(p + 2, msg, mlen);
    core0_post_frame(RP_PKT_NACK, seq, p, (uint16_t)(2u + mlen));
}

static void core0_send_status(uint8_t state, int8_t slot, const char *msg) {
    uint8_t p[160];
    size_t mlen = msg != NULL ? strlen(msg) : 0;
    if (mlen > sizeof(p) - 10)
        mlen = sizeof(p) - 10;
    p[0] = state;
    p[1] = (uint8_t)slot;
    rp_put_u32(p + 2, g_last_mem_used);
    rp_put_u32(p + 6, g_last_mem_peak);
    if (mlen > 0)
        memcpy(p + 10, msg, mlen);
    core0_post_frame(RP_PKT_STATUS, 0, p, (uint16_t)(10u + mlen));
}

static void core0_send_error(uint8_t kind, const char *msg, size_t mlen) {
    uint8_t p[RP_PROTO_MAX_PAYLOAD];
    if (mlen > sizeof(p) - 1)
        mlen = sizeof(p) - 1;
    p[0] = kind;
    if (mlen > 0 && msg != NULL)
        memcpy(p + 1, msg, mlen);
    core0_post_frame(RP_PKT_ERROR, 0, p, (uint16_t)(1u + mlen));
}

/* ---------------- Core 1: TinyUSB + COBS + immediate STOP/INFO/HOSTLIST ---------------- */

static void core1_send_info(uint8_t seq) {
    /* INFO payload:
       [0..1]   sfc_format_ver (u16)
       [2]      board_state (u8)
       [3]      active_slot (i8)
       [4..7]   vm_pool_bytes (u32)
       [8..11]  max_loadable_sfc_bytes (u32)
       [12..15] slot_max_bytes (u32)
       [16..19] host_api_hash (u32)
       [20..23] fault_pc (u32)
       [24..27] fault_lr (u32)
       [28..43] board_id (16 ASCII bytes)
       [44..]   fw_version (UTF-8) */
    uint8_t p[96];
    size_t vlen = strlen(RP_FW_VERSION);
    rp_put_u16(p + 0, RP_SFC_FORMAT_VER);
    p[2] = g_board_state;
    p[3] = (uint8_t)g_active_slot;
    rp_put_u32(p + 4, RP_VM_POOL_BYTES);
    rp_put_u32(p + 8, RP_MAX_LOADABLE_SFC);
    rp_put_u32(p + 12, RP_SLOT_MAX_SFC);
    rp_put_u32(p + 16, g_host_api_hash);
    rp_put_u32(p + 20, watchdog_hw->scratch[1]);
    rp_put_u32(p + 24, watchdog_hw->scratch[2]);
    memcpy(p + 28, g_board_id, 16);
    memcpy(p + 44, RP_FW_VERSION, vlen);
    core1_send_frame(RP_PKT_INFO, seq, p, (uint16_t)(44u + vlen));
}

static void core1_send_hostlist(uint8_t seq) {
    size_t off = 0;
    const size_t chunk_max = RP_PROTO_MAX_PAYLOAD - 4u;
    if (g_hostlist_len == 0) {
        uint8_t p[4];
        rp_put_u16(p + 0, 0);
        rp_put_u16(p + 2, 0);
        core1_send_frame(RP_PKT_HOSTLIST_CHUNK, seq, p, 4);
        return;
    }
    while (off < g_hostlist_len) {
        uint8_t p[RP_PROTO_MAX_PAYLOAD];
        size_t take = g_hostlist_len - off;
        if (take > chunk_max)
            take = chunk_max;
        rp_put_u16(p + 0, (uint16_t)off);
        rp_put_u16(p + 2, (uint16_t)g_hostlist_len);
        memcpy(p + 4, g_hostlist_cache + off, take);
        core1_send_frame(RP_PKT_HOSTLIST_CHUNK, seq, p, (uint16_t)(4u + take));
        off += take;
    }
}

static void core1_entry(void) {
    rp_RxParser rx;
    rp_Frame frame;
    uint8_t out_buf[RP_PROTO_MAX_PAYLOAD];
    uint8_t rx_chunk[64];

    multicore_lockout_victim_init();
    rp_rx_init(&rx);
    tusb_init();

    while (1) {
        tud_task();

        /* Watchdog heartbeat + re-assert STOP under spinlock so sf_runbytecode entry cannot miss it */
        if (g_rp_stop_flag && g_board_state == RP_STATE_RUNNING) {
            vm_request_stop_locked();
            if (to_ms_since_boot(get_absolute_time()) - g_stop_requested_ms < RP_STOP_WDT_MS)
                watchdog_update();
        } else {
            watchdog_update();
        }

        /* Drain Core 0 -> Core 1 response/status/error frames */
        while (rp_cmdq_pop(&g_resp_queue, &frame)) {
            core1_send_frame(frame.type, frame.seq, frame.payload, frame.len);
        }

        /* Drain non-blocking stdout TX ring buffer */
        if (tud_mounted() && (tud_cdc_connected() || g_host_seen)) {
            int had_drop = 0;
            size_t n = rp_txring_read(&g_stdout_ring, out_buf + 1, sizeof(out_buf) - 1, &had_drop);
            if (n > 0) {
                out_buf[0] = (uint8_t)(had_drop ? 1u : 0u);
                core1_send_frame(RP_PKT_STDOUT, 0, out_buf, (uint16_t)(1u + n));
            }
        }

        /* Read incoming USB CDC bytes */
        if (tud_cdc_available()) {
            uint32_t count = tud_cdc_read(rx_chunk, sizeof rx_chunk);
            uint32_t i;
            for (i = 0; i < count; i++) {
                int r = rp_rx_feed(&rx, rx_chunk[i], &frame);
                if (r != 1)
                    continue;
                g_host_seen = 1;
                if (frame.type == RP_PKT_HELLO) {
                    core1_send_info(frame.seq);
                } else if (frame.type == RP_PKT_GET_HOSTLIST) {
                    core1_send_hostlist(frame.seq);
                } else if (frame.type == RP_PKT_STOP) {
                    g_rp_stop_flag = 1;
                    g_stop_requested_ms = to_ms_since_boot(get_absolute_time());
                    vm_request_stop_locked();
                    if (!rp_cmdq_push(&g_cmd_queue, &frame)) {
                        uint8_t ack[2] = { RP_PKT_STOP, 0 };
                        core1_send_frame(RP_PKT_ACK, frame.seq, ack, 2);
                    }
                } else {
                    if (frame.type == RP_PKT_UPLOAD_BEGIN || frame.type == RP_PKT_BOOTSEL) {
                        g_rp_stop_flag = 1;
                        g_stop_requested_ms = to_ms_since_boot(get_absolute_time());
                        vm_request_stop_locked();
                    }
                    if (!rp_cmdq_push(&g_cmd_queue, &frame)) {
                        uint8_t nack[2] = { frame.type, 0xFEu };
                        core1_send_frame(RP_PKT_NACK, frame.seq, nack, 2);
                    }
                }
            }
        }
    }
}

/* ---------------- Core 0: Sofia VM runner & command processor ---------------- */

static void usb_write_cb(void *ud, const char *s, size_t n) {
    (void)ud;
    rp_txring_write(&g_stdout_ring, s, n, (tud_mounted() && (tud_cdc_connected() || g_host_seen)) ? 1 : 0);
}

static void run_slot(const rp_SlotInfo *slot) {
    sf_State *S;
    int rc;
    uint32_t start_ms;

    g_rp_stop_flag = 0;
    g_active_slot = (int8_t)slot->slot_index;
    g_board_state = RP_STATE_RUNNING;
    watchdog_hw->scratch[0] = watchdog_hw->scratch[0] + 1u;

    rp_host_reset();
    rp_pool_init(&g_vm_pool, g_vm_arena, sizeof g_vm_arena);
    S = sf_newstate(rp_alloc_cb, &g_vm_pool);
    if (S == NULL) {
        g_board_state = RP_STATE_OOM;
        core0_send_error(RP_ERR_LOAD_OOM, "failed to allocate VM state", 27);
        return;
    }

    sf_setwrite(S, usb_write_cb, NULL);
    if (rp_host_register(S) != SF_OK) {
        sf_close(S);
        g_board_state = RP_STATE_ERROR;
        core0_send_error(RP_ERR_RUNTIME, "failed to register rp2040 host", 30);
        return;
    }

    vm_set_active(S);
    g_last_mem_used = (uint32_t)sf_memused(S);
    g_last_mem_peak = (uint32_t)g_vm_pool.peak;
    core0_send_status(RP_STATE_RUNNING, g_active_slot, "running");

    start_ms = to_ms_since_boot(get_absolute_time());
    rc = sf_runbytecode(S, slot->xip_body, slot->hdr.sfc_size);

    g_last_mem_used = (uint32_t)sf_memused(S);
    g_last_mem_peak = (uint32_t)g_vm_pool.peak;
    vm_set_active(NULL);

    if (rc == SF_OK) {
        watchdog_hw->scratch[0] = 0;
        g_board_state = RP_STATE_IDLE;
        core0_send_status(RP_STATE_IDLE, g_active_slot, "finished");
    } else if (sf_stopped(S)) {
        watchdog_hw->scratch[0] = 0;
        g_board_state = RP_STATE_IDLE;
        core0_send_error(RP_ERR_STOPPED, "program stopped by host", 23);
        core0_send_status(RP_STATE_IDLE, g_active_slot, "stopped");
    } else {
        size_t elen = 0;
        const char *emsg = sf_errormsg(S, &elen);
        uint8_t kind = (strstr(emsg, "not enough memory") != NULL) ? RP_ERR_LOAD_OOM : RP_ERR_RUNTIME;
        if (to_ms_since_boot(get_absolute_time()) - start_ms >= 2000u)
            watchdog_hw->scratch[0] = 0;
        g_board_state = (kind == RP_ERR_LOAD_OOM) ? RP_STATE_OOM : RP_STATE_ERROR;
        core0_send_error(kind, emsg, elen);
        core0_send_status(g_board_state, g_active_slot, "error");
    }

    sf_close(S);
    rp_host_reset();
    g_rp_stop_flag = 0;
}

static void handle_command(const rp_Frame *cmd) {
    switch (cmd->type) {
    case RP_PKT_STOP:
        g_rp_stop_flag = 0;
        g_board_state = RP_STATE_IDLE;
        core0_send_ack(RP_PKT_STOP, cmd->seq, 0);
        break;

    case RP_PKT_UPLOAD_BEGIN: {
        uint32_t sfc_size, sfc_crc;
        uint16_t sfc_ver, flags;
        int rc;
        if (cmd->len < 12) {
            core0_send_nack(RP_PKT_UPLOAD_BEGIN, cmd->seq, 1, "bad payload length");
            break;
        }
        sfc_size = rp_get_u32(cmd->payload + 0);
        sfc_crc  = rp_get_u32(cmd->payload + 4);
        sfc_ver  = rp_get_u16(cmd->payload + 8);
        flags    = rp_get_u16(cmd->payload + 10);
        if (sfc_size > RP_MAX_LOADABLE_SFC) {
            core0_send_nack(RP_PKT_UPLOAD_BEGIN, cmd->seq, 2, "sfc exceeds max_loadable_sfc_bytes");
            break;
        }
        rc = rp_upload_begin(&g_upload, sfc_size, sfc_crc, sfc_ver, flags, g_host_api_hash);
        if (rc != 0)
            core0_send_nack(RP_PKT_UPLOAD_BEGIN, cmd->seq, (uint8_t)(-rc), "upload begin rejected");
        else
            core0_send_ack(RP_PKT_UPLOAD_BEGIN, cmd->seq, (uint8_t)g_upload.target_slot);
        break;
    }

    case RP_PKT_UPLOAD_CHUNK: {
        uint32_t off;
        int rc;
        if (cmd->len < 4) {
            core0_send_nack(RP_PKT_UPLOAD_CHUNK, cmd->seq, 1, "short chunk");
            break;
        }
        off = rp_get_u32(cmd->payload + 0);
        rc = rp_upload_chunk(&g_upload, off, cmd->payload + 4, (size_t)(cmd->len - 4u));
        if (rc != 0)
            core0_send_nack(RP_PKT_UPLOAD_CHUNK, cmd->seq, (uint8_t)(-rc), "chunk write failed");
        else
            core0_send_ack(RP_PKT_UPLOAD_CHUNK, cmd->seq, 0);
        break;
    }

    case RP_PKT_UPLOAD_COMMIT: {
        rp_SlotInfo info;
        int rc = rp_upload_commit(&g_upload, &info);
        if (rc != 0) {
            core0_send_nack(RP_PKT_UPLOAD_COMMIT, cmd->seq, (uint8_t)(-rc), "commit/CRC verify failed");
        } else {
            g_active_slot = (int8_t)info.slot_index;
            core0_send_ack(RP_PKT_UPLOAD_COMMIT, cmd->seq, (uint8_t)info.slot_index);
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
            core0_send_nack(RP_PKT_RUN, cmd->seq, 1, "no valid bytecode slot");
            break;
        }
        core0_send_ack(RP_PKT_RUN, cmd->seq, (uint8_t)slot.slot_index);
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
            core0_send_nack(RP_PKT_ERASE_SLOT, cmd->seq, 1, "erase failed");
        else
            core0_send_ack(RP_PKT_ERASE_SLOT, cmd->seq, 0);
        break;
    }

    case RP_PKT_BOOTSEL:
        core0_send_ack(RP_PKT_BOOTSEL, cmd->seq, 0);
        sleep_ms(100);
        reset_usb_boot(0, 0);
        break;

    default:
        core0_send_nack(cmd->type, cmd->seq, 0xFFu, "unknown command");
        break;
    }
}

int main(void) {
    bool safe_mode = false;
    rp_SlotInfo boot_slot;
    uint32_t blink_ms = 0;
    int led_on = 0;

    rp_txring_init(&g_stdout_ring);
    rp_cmdq_init(&g_cmd_queue);
    rp_cmdq_init(&g_resp_queue);
    g_vm_lock = spin_lock_init(spin_lock_claim_unused(true));
    /* Read Flash unique ID BEFORE launching Core 1 (flash_do_cmd disables XIP!) */
    rp_hal_board_id(g_board_id);
    rp_usb_set_serial(g_board_id);

#ifdef CYW43_WL_GPIO_LED_PIN
    rp_hal_cyw43_mark_ready(cyw43_arch_init() == 0 ? 1 : 0);
#endif
    rp_hal_led_restore();

    /* Safety check: firmware binary must not overlap Flash Slot A */
    if ((uintptr_t)__flash_binary_end >= (uintptr_t)(XIP_BASE + RP_SLOT_A_OFFSET)) {
        while (1) {
            rp_hal_led(1); sleep_ms(80);
            rp_hal_led(0); sleep_ms(80);
        }
    }

    /* Cache hostlist + host_api_hash once at boot using the VM arena */
    rp_pool_init(&g_vm_pool, g_vm_arena, sizeof g_vm_arena);
    if (rp_host_build_hostlist_cache(rp_alloc_cb, &g_vm_pool,
                                     g_hostlist_cache, sizeof g_hostlist_cache,
                                     &g_hostlist_len, &g_host_api_hash) != 0) {
        safe_mode = true;
    }

    /* Safe Mode check BEFORE launching Core 1 (read_bootsel_button floats QSPI CS,
       so it MUST only run while Core 1 is still asleep and not accessing XIP Flash!) */
    if (watchdog_hw->scratch[0] >= 3u) {
        safe_mode = true;
    } else if (read_bootsel_button()) {
        safe_mode = true;
    }

    /* Enable watchdog before starting Core 1 */
    watchdog_enable(RP_WDT_TIMEOUT_MS, true);

    /* Launch Core 1 for TinyUSB CDC + COBS + watchdog heartbeat */
    multicore_launch_core1(core1_entry);

    if (safe_mode) {
        watchdog_hw->scratch[0] = 0;
        g_board_state = RP_STATE_SAFE;
        core0_send_status(RP_STATE_SAFE, -1, "safe mode");
    } else if (rp_flash_find_best_slot(g_host_api_hash, &boot_slot) &&
               (boot_slot.hdr.flags & RP_SLOT_FLAG_AUTORUN) != 0u) {
        run_slot(&boot_slot);
    }

    /* Main IDLE / SAFE control loop */
    while (1) {
        rp_Frame cmd;
        if (rp_cmdq_pop(&g_cmd_queue, &cmd)) {
            handle_command(&cmd);
        } else {
            uint32_t now = to_ms_since_boot(get_absolute_time());
            uint32_t period = (g_board_state == RP_STATE_SAFE) ? 150u : 800u;
            if (now - blink_ms >= period) {
                blink_ms = now;
                led_on = !led_on;
                rp_hal_led(led_on);
            }
            sleep_ms(5);
        }
    }
}
