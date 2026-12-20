// MZPico setup: the card's settings, started from the boot menu (S) as
// the embedded @setup program. A separate program (like the explorer) so
// it can grow towards editing the whole mzpico.ini without costing the
// boot menu: the firmware keeps only [menu]/[explorer] in RAM, so editing
// other sections means reading the ini file here and writing back through
// SETCONFIG. For now: WiFi (WIFISET, WIFISTATUS).
#include <stdint.h>
#include <string.h>

#include "mz-comm.h"
#include "console.h"

static void settings_line(uint8_t y, const char *label, const char *value) {
  put_multi_char_xy(0, y, ' ', 40);
  put_str_xy(2, y, label);
  put_str_xy(12, y, value);
}

// Network name and password, then the Pico joins that network at once
// and keeps it in mzpico.ini [cloud]. Waits up to ~60 s for the outcome;
// ESC stops waiting (the Pico keeps trying). The firmware validates the
// lengths (SSID 1-32, password 0 or 8-63; empty = open network).
static void wifi_setup(void) {
  char ssid[33];
  char pass[64];
  char line[40];
  uint8_t i, st = 0xff, t;

  get_wifi_ssid(ssid);
  pass[0] = 0;
  put_str_xy(2, 11, "Network name:");
  if (!input_line(2, 12, 36, ssid, sizeof(ssid))) return;
  put_str_xy(2, 14, "Password (none = open network):");
  if (!input_line(2, 15, 36, pass, sizeof(pass))) return;
  i = wifi_set(ssid, pass);
  if (i && i != 6) { put_str_xy(2, 17, error_description); wait_key(); return; }
  // switched but not written: stays on screen next to the outcome
  if (i) put_str_xy(2, 18, "Not saved to mzpico.ini");
  put_str_xy(2, 17, "Connecting...  ESC stops waiting");
  for (t = 0; t < 240; t++) {          // ~0.25 s per check
    for (i = 0; i < 250; i++) if (inkey() == 0x1b) t = 250;
    st = get_wifi_status();
    // CONNECTED only once the Pico has dropped the old network
    if (st == WIFI_STATUS_ERROR || (st == WIFI_STATUS_CONNECTED && t >= 4)) break;
  }
  put_multi_char_xy(0, 17, ' ', 40);
  if (st == WIFI_STATUS_CONNECTED && !wifi_ip_text(line + 14)) {
    memcpy(line, "Connected, IP ", 14);
    put_str_xy(2, 17, line);
  } else put_str_xy(2, 17, st == WIFI_STATUS_ERROR ? "Failed: check name and password" : "Still connecting");
  put_str_xy(2, 19, "Press any key");
  wait_key();
}

static const char *const wifi_state_text[] = {
  "starting", "starting", "connecting", "connected", "disconnected", "failed"
};

void main(void) {
  char line[40];
  uint8_t k, st;

  machine_mode_700();
  console_init();
  border(0);
  for (;;) {
    clrscr();
    put_str_xy(12, 2, "Settings");
    get_wifi_ssid(line);
    settings_line(5, "Network:", line[0] ? line : "-");
    st = get_wifi_status();
    settings_line(6, "WiFi:", st <= WIFI_STATUS_ERROR ? wifi_state_text[st] : "-");
    if (wifi_ip_text(line)) strcpy(line, "-");
    settings_line(7, "IP:", line);
    put_str_xy(2, 9, "W:WiFi network   ESC:menu");
    k = wait_key();
    if (k == 0x1b) {                   // back to the boot menu
      mount_entry("@menu");
      read_and_execute();
    }
    if (k == 'W' || k == 'w') wifi_setup();
  }
}

