/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Freestanding 2.4 GHz Wi-Fi / AWDL channel-6 coexistence policy and BLE HID connection-parameter
 * floor policy for sheng's WCN7850 UART14 Bluetooth integration (BluetoothProbe.cpp).
 * Zero floating-point, zero dynamic allocation, C11/C++17 safe (-ffreestanding -mgeneral-regs-only). */
#ifndef SHENG_BLUETOOTH_COEX_POLICY_H
#define SHENG_BLUETOOTH_COEX_POLICY_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define SHENG_BT_COEX_AUTO (-1)
#define SHENG_BT_COEX_OFF 0
#define SHENG_BT_COEX_ON 1

#define SHENG_BT_COEX_HOLD_NS 3000000000ULL         /* 3.0 s release hysteresis prevents AWDL ch-6 hop thrashing */
#define SHENG_BT_WIFI_STA_ASSOC_MIN 4u              /* NW_STA_ASSOC (4) .. NW_STA_UP (6) in nw_abi.h */
#define SHENG_BT_DIAG_TEXT 256u

/* HCI_LE_Remote_Connection_Parameter_Request floor in 1.25 ms slots:
 * 12 slots = 15.00 ms matches macOS bluetoothd's third-party BLE HID minimum interval,
 * preventing 105 ms (~9.5 Hz) connection-interval deadlocks on low-latency BLE mice/keyboards/pens. */
#define SHENG_BT_LE_MIN_INTERVAL_DEFAULT 12u
#define SHENG_BT_LE_MIN_INTERVAL_FLOOR 0x0006u
#define SHENG_BT_LE_MIN_INTERVAL_MAX 0x0C80u

typedef struct {
    int32_t mode;                   /* SHENG_BT_COEX_AUTO (-1), OFF (0), ON (1) */
    uint32_t active;                /* effective coexistence state pushed to qbt_set_wifi_coex */
    uint32_t awdl_active;           /* last observed AWDL 2.4 GHz social channel-6 state */
    uint32_t wifi_2g_active;        /* last observed associated 2.4 GHz infrastructure Wi-Fi state */
    uint32_t wifi_freq_mhz;         /* last sampled station frequency (MHz, 0 when unassociated) */
    uint64_t hold_ns;
    uint64_t hold_until_ns;         /* release deadline while holding active after burst clears */
    uint64_t activations;
    uint64_t deactivations;
    uint64_t awdl_triggers;
    uint64_t wifi_2g_triggers;
} ShengBtCoexPolicy;

typedef struct {
    int32_t mode;
    uint32_t active;
    uint32_t awdl_active;
    uint32_t wifi_2g_active;
    uint32_t wifi_freq_mhz;
    uint32_t le_min_interval;
    uint64_t activations;
    uint64_t deactivations;
    uint64_t coex_clamps;
    uint64_t coex_restores;
    uint64_t le_conn_param_clamps;
} ShengBtCoexDiagSnapshot;

static inline int sheng_bt_valid_coex_mode(int mode)
{
    return mode >= SHENG_BT_COEX_AUTO && mode <= SHENG_BT_COEX_ON;
}

static inline int sheng_bt_is_wifi_2g_mhz(uint32_t freq_mhz)
{
    return freq_mhz >= 2412u && freq_mhz <= 2484u;
}

static inline int sheng_bt_le_min_interval_valid(uint32_t slots)
{
    return slots == 0u || (slots >= SHENG_BT_LE_MIN_INTERVAL_FLOOR && slots <= SHENG_BT_LE_MIN_INTERVAL_MAX);
}

static inline uint16_t sheng_bt_le_min_interval_sanitize(uint32_t slots)
{
    if (slots == 0u) return 0u;
    if (slots < SHENG_BT_LE_MIN_INTERVAL_FLOOR) return SHENG_BT_LE_MIN_INTERVAL_FLOOR;
    if (slots > SHENG_BT_LE_MIN_INTERVAL_MAX) return SHENG_BT_LE_MIN_INTERVAL_MAX;
    return (uint16_t)slots;
}

static inline void sheng_bt_coex_init(ShengBtCoexPolicy *p, int mode, uint64_t hold_ns)
{
    if (!p) return;
    p->mode = sheng_bt_valid_coex_mode(mode) ? mode : SHENG_BT_COEX_AUTO;
    p->active = 0u;
    p->awdl_active = 0u;
    p->wifi_2g_active = 0u;
    p->wifi_freq_mhz = 0u;
    p->hold_ns = hold_ns;
    p->hold_until_ns = 0u;
    p->activations = 0u;
    p->deactivations = 0u;
    p->awdl_triggers = 0u;
    p->wifi_2g_triggers = 0u;
}

static inline int sheng_bt_coex_set_mode(ShengBtCoexPolicy *p, int mode)
{
    if (!p || !sheng_bt_valid_coex_mode(mode)) return -1;
    p->mode = mode;
    if (mode != SHENG_BT_COEX_AUTO) p->hold_until_ns = 0u;
    return 0;
}

static inline int sheng_bt_coex_evaluate(ShengBtCoexPolicy *p, int awdl_ch6, uint32_t wifi_sta_state,
                                         uint32_t wifi_freq_mhz, uint64_t now_ns, int *out_changed)
{
    if (out_changed) *out_changed = 0;
    if (!p) return 0;

    const uint32_t awdl = awdl_ch6 ? 1u : 0u;
    const uint32_t associated = wifi_sta_state >= SHENG_BT_WIFI_STA_ASSOC_MIN;
    const uint32_t freq = associated ? wifi_freq_mhz : 0u;
    const uint32_t wifi2g = (associated && sheng_bt_is_wifi_2g_mhz(freq)) ? 1u : 0u;

    const uint32_t prev_awdl = p->awdl_active;
    const uint32_t prev_wifi2g = p->wifi_2g_active;
    p->awdl_active = awdl;
    p->wifi_2g_active = wifi2g;
    p->wifi_freq_mhz = freq;
    if (awdl && !prev_awdl) p->awdl_triggers++;
    if (wifi2g && !prev_wifi2g) p->wifi_2g_triggers++;

    uint32_t want = 0u;
    if (p->mode == SHENG_BT_COEX_OFF) {
        want = 0u;
        p->hold_until_ns = 0u;
    } else if (p->mode == SHENG_BT_COEX_ON) {
        want = 1u;
        p->hold_until_ns = 0u;
    } else {
        if (awdl || wifi2g) {
            want = 1u;
            p->hold_until_ns = (UINT64_MAX - now_ns > p->hold_ns) ? (now_ns + p->hold_ns) : UINT64_MAX;
        } else if (p->active && p->hold_until_ns > now_ns) {
            want = 1u;
        } else {
            want = 0u;
            p->hold_until_ns = 0u;
        }
    }

    if (want != p->active) {
        p->active = want;
        if (want) p->activations++;
        else p->deactivations++;
        if (out_changed) *out_changed = 1;
    }
    return p->active ? 1 : 0;
}

static inline uint64_t sheng_bt_coex_next_deadline(const ShengBtCoexPolicy *p)
{
    if (!p) return UINT64_MAX;
    if (p->mode == SHENG_BT_COEX_AUTO && p->active && !p->awdl_active && !p->wifi_2g_active && p->hold_until_ns)
        return p->hold_until_ns;
    return UINT64_MAX;
}

static inline size_t sheng_bt_fmt_str(char *out, size_t cap, size_t at, const char *s)
{
    while (s && *s && at + 1u < cap) out[at++] = *s++;
    return at;
}

static inline size_t sheng_bt_fmt_u64(char *out, size_t cap, size_t at, uint64_t v)
{
    char tmp[24];
    unsigned n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v && n < sizeof(tmp));
    while (n && at + 1u < cap) out[at++] = tmp[--n];
    return at;
}

static inline size_t sheng_bt_fmt_i32(char *out, size_t cap, size_t at, int32_t v)
{
    uint64_t mag;
    if (v < 0) {
        if (at + 1u < cap) out[at++] = '-';
        mag = (uint64_t)(-(int64_t)v);
    } else {
        mag = (uint64_t)v;
    }
    return sheng_bt_fmt_u64(out, cap, at, mag);
}

static inline size_t sheng_bt_coex_diag_text(const ShengBtCoexDiagSnapshot *s, char *out, size_t capacity)
{
    if (!s || !out || capacity < 2u) return 0u;
    size_t at = 0u;
    at = sheng_bt_fmt_str(out, capacity, at, "coex mode=");
    at = sheng_bt_fmt_i32(out, capacity, at, s->mode);
    at = sheng_bt_fmt_str(out, capacity, at, " active=");
    at = sheng_bt_fmt_u64(out, capacity, at, s->active);
    at = sheng_bt_fmt_str(out, capacity, at, " awdl=");
    at = sheng_bt_fmt_u64(out, capacity, at, s->awdl_active);
    at = sheng_bt_fmt_str(out, capacity, at, " wifi2g=");
    at = sheng_bt_fmt_u64(out, capacity, at, s->wifi_2g_active);
    at = sheng_bt_fmt_str(out, capacity, at, " freq=");
    at = sheng_bt_fmt_u64(out, capacity, at, s->wifi_freq_mhz);
    at = sheng_bt_fmt_str(out, capacity, at, " on=");
    at = sheng_bt_fmt_u64(out, capacity, at, s->activations);
    at = sheng_bt_fmt_str(out, capacity, at, " off=");
    at = sheng_bt_fmt_u64(out, capacity, at, s->deactivations);
    at = sheng_bt_fmt_str(out, capacity, at, " clamps=");
    at = sheng_bt_fmt_u64(out, capacity, at, s->coex_clamps);
    at = sheng_bt_fmt_str(out, capacity, at, " restores=");
    at = sheng_bt_fmt_u64(out, capacity, at, s->coex_restores);
    at = sheng_bt_fmt_str(out, capacity, at, " le_min=");
    at = sheng_bt_fmt_u64(out, capacity, at, s->le_min_interval);
    at = sheng_bt_fmt_str(out, capacity, at, " le_clamps=");
    at = sheng_bt_fmt_u64(out, capacity, at, s->le_conn_param_clamps);
    out[at] = '\0';
    return at;
}

#ifdef __cplusplus
}
#endif
#endif
