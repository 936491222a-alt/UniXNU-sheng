/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan test for Bluetooth 2.4 GHz Wi-Fi/AWDL coexistence policy and BLE HID
 * connection-parameter floor sanitization (package/BluetoothCoexPolicy.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../BluetoothCoexPolicy.h"

static unsigned g_checks = 0;
#define CHECK(cond)                                                               \
  do {                                                                            \
    g_checks++;                                                                   \
    if (!(cond)) {                                                                \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
      exit(1);                                                                    \
    }                                                                             \
  } while (0)

static void test_frequency_and_mode_bounds(void) {
  CHECK(!sheng_bt_valid_coex_mode(-2));
  CHECK(sheng_bt_valid_coex_mode(SHENG_BT_COEX_AUTO));
  CHECK(sheng_bt_valid_coex_mode(SHENG_BT_COEX_OFF));
  CHECK(sheng_bt_valid_coex_mode(SHENG_BT_COEX_ON));
  CHECK(!sheng_bt_valid_coex_mode(2));

  CHECK(!sheng_bt_is_wifi_2g_mhz(0));
  CHECK(!sheng_bt_is_wifi_2g_mhz(2411));
  CHECK(sheng_bt_is_wifi_2g_mhz(2412));  /* ch 1 */
  CHECK(sheng_bt_is_wifi_2g_mhz(2437));  /* ch 6 */
  CHECK(sheng_bt_is_wifi_2g_mhz(2472));  /* ch 13 */
  CHECK(sheng_bt_is_wifi_2g_mhz(2484));  /* ch 14 */
  CHECK(!sheng_bt_is_wifi_2g_mhz(2485));
  CHECK(!sheng_bt_is_wifi_2g_mhz(5180));
  CHECK(!sheng_bt_is_wifi_2g_mhz(5955));
}

static void test_le_min_interval_bounds(void) {
  CHECK(sheng_bt_le_min_interval_valid(0));
  CHECK(!sheng_bt_le_min_interval_valid(1));
  CHECK(!sheng_bt_le_min_interval_valid(5));
  CHECK(sheng_bt_le_min_interval_valid(6));
  CHECK(sheng_bt_le_min_interval_valid(12));
  CHECK(sheng_bt_le_min_interval_valid(0x0C80u));
  CHECK(!sheng_bt_le_min_interval_valid(0x0C81u));
  CHECK(!sheng_bt_le_min_interval_valid(0xffffu));

  CHECK(sheng_bt_le_min_interval_sanitize(0) == 0u);
  CHECK(sheng_bt_le_min_interval_sanitize(1) == 6u);
  CHECK(sheng_bt_le_min_interval_sanitize(5) == 6u);
  CHECK(sheng_bt_le_min_interval_sanitize(6) == 6u);
  CHECK(sheng_bt_le_min_interval_sanitize(12) == 12u);
  CHECK(sheng_bt_le_min_interval_sanitize(0x0C80u) == 0x0C80u);
  CHECK(sheng_bt_le_min_interval_sanitize(0x0C81u) == 0x0C80u);
  CHECK(sheng_bt_le_min_interval_sanitize(0xffffffffu) == 0x0C80u);
}

static void test_coex_auto_wifi_and_awdl_hysteresis(void) {
  ShengBtCoexPolicy p;
  int changed = 0;
  sheng_bt_coex_init(&p, SHENG_BT_COEX_AUTO, SHENG_BT_COEX_HOLD_NS);
  CHECK(p.mode == SHENG_BT_COEX_AUTO && !p.active);
  CHECK(sheng_bt_coex_next_deadline(&p) == UINT64_MAX);

  /* Unassociated Wi-Fi (state < SHENG_BT_WIFI_STA_ASSOC_MIN=4, e.g. NW_STA_AUTH=3) does not activate coex. */
  CHECK(SHENG_BT_WIFI_STA_ASSOC_MIN == 4u);
  CHECK(sheng_bt_coex_evaluate(&p, 0, 3u, 2412u, 1000000000ULL, &changed) == 0);
  CHECK(!changed && !p.wifi_2g_active && p.wifi_freq_mhz == 0u);

  /* Associated 5 GHz Wi-Fi does not activate coex. */
  CHECK(sheng_bt_coex_evaluate(&p, 0, 6u, 5180u, 2000000000ULL, &changed) == 0);
  CHECK(!changed && !p.wifi_2g_active && p.wifi_freq_mhz == 5180u);

  /* Associated 2.4 GHz Wi-Fi activates coex immediately. */
  CHECK(sheng_bt_coex_evaluate(&p, 0, 6u, 2412u, 3000000000ULL, &changed) == 1);
  CHECK(changed && p.wifi_2g_active && p.activations == 1 && p.wifi_2g_triggers == 1);
  CHECK(sheng_bt_coex_next_deadline(&p) == UINT64_MAX);

  /* Roam to 5 GHz: hold active for 3.0 s hysteresis window (deadline = 6.0 s). */
  CHECK(sheng_bt_coex_evaluate(&p, 0, 6u, 5745u, 4000000000ULL, &changed) == 1);
  CHECK(!changed && !p.wifi_2g_active && sheng_bt_coex_next_deadline(&p) == 6000000000ULL);
  CHECK(sheng_bt_coex_evaluate(&p, 0, 6u, 5745u, 5999999999ULL, &changed) == 1);
  CHECK(!changed);
  CHECK(sheng_bt_coex_evaluate(&p, 0, 6u, 5745u, 6000000000ULL, &changed) == 0);
  CHECK(changed && p.deactivations == 1 && sheng_bt_coex_next_deadline(&p) == UINT64_MAX);

  /* AWDL ch 6 burst activates coex and extends hold across rapid hops without thrashing. */
  CHECK(sheng_bt_coex_evaluate(&p, 1, 6u, 5745u, 10000000000ULL, &changed) == 1);
  CHECK(changed && p.awdl_active && p.activations == 2 && p.awdl_triggers == 1);
  CHECK(sheng_bt_coex_evaluate(&p, 0, 6u, 5745u, 11000000000ULL, &changed) == 1);
  CHECK(!changed && sheng_bt_coex_next_deadline(&p) == 13000000000ULL);
  CHECK(sheng_bt_coex_evaluate(&p, 1, 6u, 5745u, 12000000000ULL, &changed) == 1);
  CHECK(!changed && p.awdl_triggers == 2 && sheng_bt_coex_next_deadline(&p) == UINT64_MAX);
  CHECK(sheng_bt_coex_evaluate(&p, 0, 6u, 5745u, 12500000000ULL, &changed) == 1);
  CHECK(!changed && sheng_bt_coex_next_deadline(&p) == 15000000000ULL);
  CHECK(sheng_bt_coex_evaluate(&p, 0, 6u, 5745u, 15000000000ULL, &changed) == 0);
  CHECK(changed && p.deactivations == 2);

  /* Mode overrides OFF and ON ignore Wi-Fi/AWDL and clear hold deadlines. */
  CHECK(sheng_bt_coex_set_mode(&p, SHENG_BT_COEX_ON) == 0);
  CHECK(sheng_bt_coex_evaluate(&p, 0, 0u, 0u, 16000000000ULL, &changed) == 1);
  CHECK(changed && sheng_bt_coex_next_deadline(&p) == UINT64_MAX);
  CHECK(sheng_bt_coex_set_mode(&p, SHENG_BT_COEX_OFF) == 0);
  CHECK(sheng_bt_coex_evaluate(&p, 1, 6u, 2412u, 17000000000ULL, &changed) == 0);
  CHECK(changed && sheng_bt_coex_next_deadline(&p) == UINT64_MAX);
  CHECK(sheng_bt_coex_set_mode(&p, 99) == -1);

  /* Near UINT64_MAX timestamp must saturate hold_until_ns without wraparound. */
  CHECK(sheng_bt_coex_set_mode(&p, SHENG_BT_COEX_AUTO) == 0);
  CHECK(sheng_bt_coex_evaluate(&p, 1, 6u, 2412u, UINT64_MAX - 10ULL, &changed) == 1);
  CHECK(changed && p.hold_until_ns == UINT64_MAX);
}

static void test_diag_formatting(void) {
  ShengBtCoexDiagSnapshot s;
  memset(&s, 0, sizeof(s));
  s.mode = -1;
  s.active = 1;
  s.awdl_active = 0;
  s.wifi_2g_active = 1;
  s.wifi_freq_mhz = 2412;
  s.le_min_interval = 12;
  s.activations = 3;
  s.deactivations = 2;
  s.coex_clamps = 7;
  s.coex_restores = 4;
  s.le_conn_param_clamps = 19;

  char buf[SHENG_BT_DIAG_TEXT];
  size_t len = sheng_bt_coex_diag_text(&s, buf, sizeof(buf));
  CHECK(len > 0 && len < sizeof(buf) && buf[len] == '\0');
  CHECK(strcmp(buf, "coex mode=-1 active=1 awdl=0 wifi2g=1 freq=2412 on=3 off=2 clamps=7 restores=4 le_min=12 le_clamps=19") == 0);

  /* Truncation safety on tiny buffers and NULL safety. */
  char tiny[12];
  size_t tlen = sheng_bt_coex_diag_text(&s, tiny, sizeof(tiny));
  CHECK(tlen == 11 && tiny[11] == '\0');
  CHECK(sheng_bt_coex_diag_text(NULL, buf, sizeof(buf)) == 0);
  CHECK(sheng_bt_coex_diag_text(&s, NULL, sizeof(buf)) == 0);
  CHECK(sheng_bt_coex_diag_text(&s, tiny, 1) == 0);
}

int main(void) {
  test_frequency_and_mode_bounds();
  test_le_min_interval_bounds();
  test_coex_auto_wifi_and_awdl_hysteresis();
  test_diag_formatting();
  printf("PASS bluetooth_hid_coex_host: %u checks\n", g_checks);
  return 0;
}
