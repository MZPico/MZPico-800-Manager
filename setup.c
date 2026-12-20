// MZPico setup: the card's settings, started from the boot menu (S) as
// the embedded @setup program. A separate program (like the explorer) so
// it can grow towards editing the whole mzpico.ini without costing the
// boot menu: the firmware keeps only [menu]/[explorer] in RAM, so editing
// other sections means reading the ini file on the card and writing back
// through SETCONFIG.
//
// Screen (explorer style): title bar, a page list on the left, the page on
// the right, the page's keys in the footer. Cursor up/down picks a page,
// the letters in the footer act on it, ESC goes back to the boot menu.
#include <stdint.h>
#include <string.h>

#include "mz-comm.h"
#include "console.h"

#define ATTR_FRAME 0x05      // black on cyan bars and columns
#define ATTR_BODY  0x71      // white on blue
#define ATTR_SEL   0x16      // selected page
#define ATTR_LABEL 0x61      // cyan labels
#define LIST_X 1
#define LIST_W 8
#define SEP_X 9
#define PAGE_X 11
#define PAGE_W 28            // columns 11..38

// ---- small formatting helpers (no printf: ~770 bytes) ----

static char *dec(char *o, uint32_t v) {
  char b[11];
  uint8_t i = 0;
  do { b[i++] = '0' + (char)(v % 10); v /= 10; } while (v);
  while (i) *o++ = b[--i];
  *o = 0;
  return o;
}

static char *hex2(char *o, uint8_t v) {
  static const char h[] = "0123456789ABCDEF";
  *o++ = h[v >> 4]; *o++ = h[v & 15]; *o = 0;
  return o;
}

// "512 KB", "1.1 MB", "29.7 GB"
static char *size_text(char *o, uint32_t kb) {
  const char *unit = " KB";
  uint32_t whole = kb, tenth = 0xFF;
  if (kb >= 1024UL * 1024UL) { whole = kb / (1024UL * 1024UL); tenth = (kb % (1024UL * 1024UL)) * 10 / (1024UL * 1024UL); unit = " GB"; }
  else if (kb >= 1024) { whole = kb / 1024; tenth = (kb % 1024) * 10 / 1024; unit = " MB"; }
  o = dec(o, whole);
  if (tenth != 0xFF) { *o++ = '.'; *o++ = '0' + (char)tenth; }
  strcpy(o, unit);
  return o + 3;
}

static uint32_t le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ---- setup-only protocol clients (kept out of mz-comm: the explorer
// links it and has little room) ----

// CARDINFO (MZPico 0.7.0+): the 64-byte card record, layout in the
// firmware's card_info.hpp; returns 0 and fills b[64]
static uint8_t get_card_info(uint8_t *b) {
  uint8_t st[4];
  uint8_t r;
  uc_cmd(cmdX_CARDINFO);
  uc_status4(st);
  r = check_error(st);
  // older firmware answers "Not implemented" (error 1) or too little:
  // say what would help; any other failure (ESC = 0xFE) keeps its text
  if (r == 1 || (!r && (!(st[0] & UC_ST_OUTPUT) || st[2] < 64))) {
    strcpy(error_description, "Needs firmware 0.7.0+");
    return 1;
  }
  if (r) return 1;
  uc_read(b, 64);
  return 0;
}

// WIFISET: the Pico leaves its network and joins this one (empty password
// = open network), and saves both into [cloud] of the loaded mzpico.ini.
// Returns the error code: 0 ok, 6 (FatFS) = switched but not saved.
static uint8_t wifi_set(const char *ssid, const char *pass) {
  uint8_t st[4];
  uc_cmd(cmdX_WIFISET); uc_wstr(ssid); uc_wstr(pass);
  uc_status4(st);
  return check_error(st);
}

#define MAX_NETS 16
typedef struct {
  char name[33];
  int8_t rssi;          // dBm
  uint8_t auth;         // 0 = open
} NET_ENTRY;
static NET_ENTRY nets[MAX_NETS];

// WIFISCAN: the Pico scans (~2-4 s, spinner; ESC stops waiting), then
// streams one 36-byte record per network, strongest first. Returns the
// count, 0xFF on error (error_description).
static uint8_t wifi_scan(void) {
  uint8_t st[4];
  uint8_t rec[36];
  uint8_t n = 0;
  uc_cmd(cmdX_WIFISCAN);
  uc_status4(st);
  if (check_error(st)) return 0xFF;
  while ((st[0] & UC_ST_STREAM) && n < MAX_NETS) {
    uc_read(rec, 36);
    rec[32] = 0;
    strcpy(nets[n].name, (char *)rec);
    nets[n].rssi = (int8_t)rec[33];
    nets[n].auth = rec[34];
    n++;
    uc_status4(st);
  }
  return n;
}

// ---- frame ----

// Characters and attributes: an input field leaves its own colors behind
static void page_clear(void) {
  uint8_t y;
  for (y = 2; y < 23; y++) {
    put_multi_char_xy(PAGE_X - 1, y, ' ', PAGE_W + 1);
    put_multi_attr_xy(PAGE_X - 1, y, ATTR_BODY, PAGE_W + 1);
  }
}

// label at PAGE_X, value right after it (cut to the panel)
static void row(uint8_t y, const char *label, const char *value) {
  char v[PAGE_W + 1];
  uint8_t ln = strlen(label);
  put_multi_char_xy(PAGE_X, y, ' ', PAGE_W);
  put_multi_attr_xy(PAGE_X, y, ATTR_BODY, PAGE_W);
  put_str_attr_xy(PAGE_X, y, label, ATTR_LABEL);
  strncpy(v, value, PAGE_W - ln); v[PAGE_W - ln] = 0;
  put_str_xy(PAGE_X + ln, y, v);
}

static void footer(const char *keys) {
  put_multi_char_xy(0, 24, ' ', 40);
  put_multi_attr_xy(0, 24, 0x70, 40);
  put_str_attr_xy(1, 24, keys, 0x70);
}

static void draw_frame(void) {
  uint8_t i;
  clrscr();
  border(0x09);
  put_str_attr_xy(14, 0, "MZPico Setup", 0x70);
  put_char_attr_xy(13, 0, 0xfe, 0x01);
  put_char_attr_xy(26, 0, 0xfd, 0x01);
  for (i = 0; i < 40; i++) {
    put_char_attr_xy(i, 1, ' ', ATTR_FRAME);
    put_char_attr_xy(i, 23, ' ', ATTR_FRAME);
  }
  for (i = 2; i < 23; i++) {
    put_char_attr_xy(0, i, ' ', ATTR_FRAME);
    put_char_attr_xy(SEP_X, i, ' ', ATTR_FRAME);
    put_char_attr_xy(39, i, ' ', ATTR_FRAME);
  }
  put_char_attr_xy(0, 1, 0xfe, 0x51);
  put_char_attr_xy(39, 1, 0xfd, 0x51);
  put_char_attr_xy(0, 23, 0xfd, 0x15);
  put_char_attr_xy(39, 23, 0xfe, 0x15);
}

// ---- Card page ----

static const char *sd_maker(uint8_t mid) {
  switch (mid) {
    case 0x01: return "Panasonic";
    case 0x02: return "Toshiba";
    case 0x03: return "SanDisk";
    case 0x1B: return "Samsung";
    case 0x1D: return "ADATA";
    case 0x27: return "Phison";
    case 0x28: return "Lexar";
    case 0x31: return "Silicon Power";
    case 0x41: return "Kingston";
    case 0x74: return "Transcend";
    case 0x76: return "Patriot";
    case 0x82: return "Sony";
    case 0x9C: return "Angelbird";
    default:   return 0;
  }
}

static void page_card(void) {
  uint8_t b[64];
  char line[40];
  char *o;
  const char *m;
  uint8_t i, y = 3;
  uint32_t up;

  page_clear();
  if (get_card_info(b)) { row(y, "", error_description); return; }

  // the firmware version: the REV text's second word ("MZPico v0.7.0
  // Deluxe W"; the board is the next line)
  if (get_fw_version(line, sizeof(line))) strcpy(line, "-");
  o = strncmp(line, "MZPico ", 7) ? line : line + 7;
  m = strchr(o, ' ');
  if (m) *(char *)m = 0;
  row(y++, "Firmware ", o);
  strcpy(line, (b[1] & 1) ? "Deluxe" : "Frugal");
  if (b[1] & 0x80) strcat(line, ", Pico W");
  row(y++, "Board    ", line);
  o = dec(line, b[2]); strcpy(o, " MB, "); o = dec(o + 5, b[53]); strcpy(o, " MHz");
  row(y++, "Flash    ", line);
  o = line;
  for (i = 4; i < 12; i++) o = hex2(o, b[i]);
  row(y++, "Pico ID  ", line);
  up = le32(b + 12);
  o = line;
  if (up >= 3600) { o = dec(o, up / 3600); *o++ = 'h'; *o++ = ' '; }
  o = dec(o, (up / 60) % 60); *o++ = 'm';
  if (up < 3600) { *o++ = ' '; o = dec(o, up % 60); *o++ = 's'; }
  *o = 0;
  row(y++, "Uptime   ", line);
  size_text(line, le32(b + 16) / 1024);
  row(y++, "RAM free ", line);
  row(y++, "Config   ", b[3] == 1 ? "sd:/mzpico.ini" : b[3] == 2 ? "flash:/mzpico.ini" : "none (defaults)");

  y++;
  size_text(line, le32(b + 20)); row(y++, "flash:/  ", line);
  size_text(line, le32(b + 24)); row(y++, "  free   ", line);
  y++;
  if (!b[28]) { row(y++, "sd:/     ", "no card"); return; }
  size_text(line, le32(b + 30)); row(y++, "sd:/     ", line);
  size_text(line, le32(b + 34)); row(y++, "  free   ", line);
  // card identity from its CID register (fakes copy famous IDs)
  m = sd_maker(b[38]);
  if (m) strcpy(line, m); else { strcpy(line, "maker "); hex2(line + 6, b[38]); }
  strcat(line, " ");
  o = line + strlen(line);
  for (i = 41; i < 46; i++) if (b[i] >= 0x20 && b[i] < 0x7f) *o++ = (char)b[i];
  *o = 0;
  row(y++, "SD card  ", line);
  strcpy(line, b[29] == 3 ? "SDHC/XC" : b[29] == 2 ? "SD v2" : b[29] == 1 ? "SD v1" : "unknown");
  strcat(line, ", rev "); o = line + strlen(line);
  o = dec(o, b[46] >> 4); *o++ = '.'; dec(o, b[46] & 15);
  row(y++, "Type     ", line);
  o = line;
  for (i = 50; i >= 47; i--) o = hex2(o, b[i]);
  if (b[51] || b[52]) { strcpy(o, "  "); o = dec(o + 2, 2000 + b[51]); *o++ = '/'; if (b[52] < 10) *o++ = '0'; dec(o, b[52]); }
  row(y++, "Serial   ", line);
}

// ---- WiFi page ----

static const char *const wifi_state_text[] = {
  "starting", "starting", "connecting", "connected", "disconnected", "failed"
};

static void page_wifi(void) {
  char line[40];
  uint8_t st;

  page_clear();
  get_wifi_ssid(line);
  row(3, "Network  ", line[0] ? line : "-");
  st = get_wifi_status();
  row(4, "State    ", st <= WIFI_STATUS_ERROR ? wifi_state_text[st] : "-");
  if (wifi_ip_text(line)) strcpy(line, "-");
  row(5, "IP       ", line);
  if (st == WIFI_STATUS_CONNECTED) row(6, "REST API ", "port 8080");
}

// Signal as four bars: -55 dBm and up = 4, -65 = 3, -75 = 2, else 1
static void bars(char *o, int8_t rssi) {
  uint8_t n = rssi >= -55 ? 4 : rssi >= -65 ? 3 : rssi >= -75 ? 2 : 1, i;
  for (i = 0; i < 4; i++) o[i] = i < n ? '#' : '-';
  o[4] = 0;
}

// One list row: name (18), signal bars, "open" for networks without a
// password; the current network is marked with '*' before its name
static void net_row(uint8_t y, uint8_t i, uint8_t sel, const char *current) {
  char line[PAGE_W + 1];
  uint8_t ln;
  memset(line, ' ', PAGE_W); line[PAGE_W] = 0;
  line[0] = strcmp(nets[i].name, current) ? ' ' : '*';
  ln = strlen(nets[i].name); if (ln > 17) ln = 17;
  memcpy(line + 1, nets[i].name, ln);
  bars(line + 19, nets[i].rssi);
  line[23] = ' ';
  if (!nets[i].auth) memcpy(line + 24, "open", 4);
  put_multi_attr_xy(PAGE_X, y, i == sel ? ATTR_SEL : ATTR_BODY, PAGE_W);
  put_str_xy(PAGE_X, y, line);
}

// Pick a network from a scan (or "Other network..." to type a name).
// Returns 0 = cancelled, 1 = ssid filled (open network: *open = 1).
static uint8_t pick_network(char *ssid, uint8_t *open) {
  char current[33];
  uint8_t n, i, k, sel = 0, top = 4;

  get_wifi_ssid(current);
  page_clear();
  row(3, "", "Scanning...");
  footer("ESC stop waiting");
  n = wifi_scan();
  // a failed or stopped scan still offers "Other network..." (typing a
  // name worked before there was a scan and must keep working)
  if (n == 0xFF) { row(3, "", error_description); n = 0; }
  else row(3, "Pick a network:", "");
  footer("Up/Dn select   CR connect   ESC back");
  for (;;) {
    for (i = 0; i < n; i++) net_row(top + i, i, sel, current);
    put_multi_attr_xy(PAGE_X, top + n, sel == n ? ATTR_SEL : ATTR_BODY, PAGE_W);
    put_multi_char_xy(PAGE_X, top + n, ' ', PAGE_W);
    put_str_xy(PAGE_X + 1, top + n, "Other network...");
    k = wait_key();
    if (k == 0x1b) return 0;
    if (k == 0x12 && sel) sel--;
    else if (k == 0x11 && sel < n) sel++;
    else if (k == 0x0d || k == 0x0a) break;
  }
  page_clear();
  if (sel == n) {                      // hidden or not heard: type the name
    strcpy(ssid, current);
    row(3, "Network name:", "");
    footer("CR ok   ESC cancel   SHIFT uppercase");
    if (!input_line(PAGE_X, 4, PAGE_W, ssid, 33) || !ssid[0]) return 0;
    *open = 0;
    return 1;
  }
  strcpy(ssid, nets[sel].name);
  *open = !nets[sel].auth;
  return 1;
}

// Pick (or type) a network, the password for a secured one, then the Pico
// joins it at once and keeps it in mzpico.ini [cloud]. Waits up to ~60 s
// for the outcome; ESC stops waiting (the Pico keeps trying). The firmware
// validates the lengths (SSID 1-32, password 0 or 8-63).
static void wifi_change(void) {
  char ssid[33];
  char pass[64];
  char line[40];
  uint8_t i, st = 0xff, t, open;

  if (!pick_network(ssid, &open)) return;
  pass[0] = 0;
  row(6, "Network  ", ssid);
  if (!open) {
    row(8, "Password (none = open):", "");
    footer("CR ok   ESC cancel   SHIFT uppercase");
    if (!input_line(PAGE_X, 9, PAGE_W, pass, sizeof(pass))) return;
  }
  i = wifi_set(ssid, pass);
  if (i && i != 6) { row(11, "", error_description); footer("any key"); wait_key(); return; }
  // switched but not written: stays on screen next to the outcome
  if (i) row(14, "", "Not saved to mzpico.ini");
  footer("ESC stop waiting");
  row(11, "", "Connecting...");
  for (t = 0; t < 240; t++) {          // ~0.25 s per check
    for (i = 0; i < 250; i++) if (inkey() == 0x1b) t = 250;
    st = get_wifi_status();
    // CONNECTED only once the Pico has dropped the old network
    if (st == WIFI_STATUS_ERROR || (st == WIFI_STATUS_CONNECTED && t >= 4)) break;
  }
  if (st == WIFI_STATUS_CONNECTED && !wifi_ip_text(line)) { row(11, "", "Connected"); row(12, "IP       ", line); }
  else row(11, "", st == WIFI_STATUS_ERROR ? "Failed: check name/password" : "Still connecting");
  footer("any key");
  wait_key();
}

// ---- Config page: which mzpico.ini, copies, defaults, restart ----

#define cmdX_RESTART    0x91
#define cmdX_INIDEFAULT 0x94

static uint8_t cfg_used;     // CARDINFO 3: 0 none, 1 sd:/, 2 flash:/
static uint8_t cfg_files;    // CARDINFO 54: bit0 sd ini, bit1 flash ini, bit2 sd bak, bit3 flash bak
static uint8_t sd_present;   // CARDINFO 28

static uint8_t config_state(void) {
  uint8_t b[64];
  if (get_card_info(b)) return 1;
  cfg_used = b[3];
  sd_present = b[28];
  cfg_files = b[0] >= 2 ? b[54] : 0;
  return 0;
}

// volume 1 = sd:, 2 = flash:
static void cfg_path(char *o, uint8_t v, const char *file) {
  strcpy(o, v == 1 ? "sd:/" : "flash:/");
  strcat(o, file);
}

static uint8_t other_vol(void) { return cfg_used == 1 ? 2 : 1; }
static uint8_t can_copy(void) { return cfg_used && (other_vol() == 2 || sd_present); }
static uint8_t has_backup(void) { return cfg_used && (cfg_files & (cfg_used == 1 ? 4 : 8)); }

static const char *files_text(uint8_t ini, uint8_t bak) {
  if (ini && bak) return "mzpico.ini + .bak";
  if (ini) return "mzpico.ini";
  if (bak) return "mzpico.bak only";
  return "-";
}

// Actions of the Config page, in screen order (only the possible ones)
#define ACT_COPY 0
#define ACT_RESTORE 1
#define ACT_DEFAULTS 2
#define ACT_RESTART 3
#define ACT_Y 8                  // first action row
static uint8_t act[4];
static uint8_t act_n;

static const char *act_text(uint8_t a) {
  if (a == ACT_COPY) return other_vol() == 1 ? "Copy it to sd:/" : "Copy it to flash:/";
  if (a == ACT_RESTORE) return "Restore the backup";
  if (a == ACT_DEFAULTS) return "Default settings";
  return "Restart the card";
}

// sel = highlighted action while the page has the cursor, 0xFF = none
static void draw_actions(uint8_t sel) {
  uint8_t i;
  for (i = 0; i < act_n; i++) {
    row(ACT_Y + i, "", act_text(act[i]));
    put_multi_attr_xy(PAGE_X, ACT_Y + i, i == sel ? ATTR_SEL : ATTR_BODY, PAGE_W);
  }
}

static void page_config(void) {
  page_clear();
  act_n = 0;
  if (config_state()) { row(3, "", error_description); return; }
  row(3, "In use   ", cfg_used == 1 ? "sd:/mzpico.ini" : cfg_used == 2 ? "flash:/mzpico.ini" : "none (defaults)");
  row(4, "sd:/     ", sd_present ? files_text(cfg_files & 1, cfg_files & 4) : "no card");
  row(5, "flash:/  ", files_text(cfg_files & 2, cfg_files & 8));
  row(6, "", "Read at start: sd:/ first");
  if (can_copy()) act[act_n++] = ACT_COPY;
  if (has_backup()) act[act_n++] = ACT_RESTORE;
  act[act_n++] = ACT_DEFAULTS;
  act[act_n++] = ACT_RESTART;
  draw_actions(0xFF);
  row(ACT_Y + 5, "", "Restart to apply changes");
}

static uint8_t confirm(const char *question) {
  uint8_t k;
  row(16, "", question);
  footer("Y yes   any other key no");
  k = wait_key();
  return k == 'Y' || k == 'y';
}

static void outcome(uint8_t failed, const char *ok_text) {
  row(17, "", failed ? error_description : ok_text);
  footer("any key");
  wait_key();
}

// The in-use file to the other volume; an existing copy there becomes its
// mzpico.bak first
static void config_copy(void) {
  char src[24], dst[24], bak[24];
  uint8_t v = other_vol(), r = 0, moved = 0;
  if (!can_copy() || !confirm(v == 1 ? "Copy it to sd:/? Y/N" : "Copy it to flash:/? Y/N")) return;
  cfg_path(src, cfg_used, "mzpico.ini");
  cfg_path(dst, v, "mzpico.ini");
  cfg_path(bak, v, "mzpico.bak");
  if (cfg_files & (v == 1 ? 1 : 2)) {
    fs_unlink(bak);                     // no older backup is fine
    r = fs_rename(dst, bak);
    moved = !r;
  }
  if (!r) {
    r = copy_file(src, dst);            // the card removes a partial copy
    if (r && moved) fs_rename(bak, dst);   // put the old one back
  }
  outcome(r, "Copied");
}

// Swap mzpico.ini and mzpico.bak in the in-use volume (undoable)
static void config_restore(void) {
  char ini[24], bak[24], tmp[24];
  uint8_t r;
  if (!has_backup() || !confirm("Swap .ini and .bak? Y/N")) return;
  cfg_path(ini, cfg_used, "mzpico.ini");
  cfg_path(bak, cfg_used, "mzpico.bak");
  cfg_path(tmp, cfg_used, "mzpico.tmp");
  fs_unlink(tmp);
  r = fs_rename(ini, tmp);
  if (!r) {
    r = fs_rename(bak, ini);
    if (r) fs_rename(tmp, ini);         // never leave the volume without mzpico.ini
    else r = fs_rename(tmp, bak);
  }
  outcome(r, "Swapped: restart to use it");
}

// The built-in default configuration into the in-use volume (sd:/ when
// none is in use and a card is present); the current file is kept as .bak
static void config_defaults(void) {
  uint8_t st[4];
  uint8_t v = cfg_used ? cfg_used : (sd_present ? 1 : 2), r;
  if (!confirm("Default settings? Y/N")) return;
  uc_cmd(cmdX_INIDEFAULT);
  uc_wstr(v == 1 ? "sd:" : "flash:");
  uc_status4(st);
  r = check_error(st);
  outcome(r, "Written (old one: .bak)");
}

// ~2 s at 3.5 MHz without touching any port: 5 x 54600 x 26 T-states
static void delay_2s(void) __naked {
  __asm
    ld c, 5
_d2_outer:
    ld de, 54600
_d2_inner:
    dec de
    ld a, d
    or e
    jr nz, _d2_inner
    dec c
    jr nz, _d2_outer
    ret
  __endasm;
}

// The card answers, then flushes, reboots and reads mzpico.ini again;
// the Z80 keeps running and waits without touching the card. The new card
// is the one reporting a restart count one higher (CARDINFO offset 55) -
// the old one keeps answering with the old count while it flushes, and
// the reads in between may be garbage. Then the boot menu is loaded from
// it. If the screen freezes on a Deluxe board, RESET recovers (the card is
// up by then: an ordinary soft reset).
static void restart_card(void) {
  uint8_t st[4];
  uint8_t b[64];
  uint8_t count, tries;
  if (!confirm("Restart the card? Y/N")) return;
  if (get_card_info(b)) { outcome(1, ""); return; }
  count = b[0] >= 2 ? b[55] + 1 : 0;
  uc_cmd(cmdX_RESTART);
  uc_status4(st);
  if (check_error(st)) { outcome(1, ""); return; }
  row(17, "", "Restarting...");
  row(18, "", "If this freezes: RESET");
  footer("");
  for (tries = 0; tries < 9; tries++) {    // ~2 s each: up to ~18 s
    delay_2s();
    if (!get_card_info(b) && b[0] >= 2 && b[55] == count) break;
  }
  if (tries == 9 || mount_entry("@menu")) {
    row(17, "", "The card did not answer:");
    row(18, "", "press RESET");
    footer("any key");
    wait_key();
    return;
  }
  beep();
  read_and_execute();
}

// CR on the Config page: the cursor moves into the page. Up/Down picks
// an action, CR runs it (each asks Y/N), ESC returns to the page list.
static void config_focus(void) {
  uint8_t k, sel = 0;
  for (;;) {
    if (!act_n) return;
    if (sel >= act_n) sel = act_n - 1;
    draw_actions(sel);
    footer("Up/Dn select   CR do it   ESC back");
    k = wait_key();
    if (k == 0x1b) return;
    if (k == 0x12 && sel) sel--;
    else if (k == 0x11 && sel + 1 < act_n) sel++;
    else if (k == 0x0d || k == 0x0a) {
      k = act[sel];
      if (k == ACT_COPY) config_copy();
      else if (k == ACT_RESTORE) config_restore();
      else if (k == ACT_DEFAULTS) config_defaults();
      else restart_card();
      page_config();                   // files may have changed
    }
  }
}

// ---- pages ----

#define PAGES 3
#define PAGE_CARD 0
#define PAGE_CONFIG 1
#define PAGE_WIFI 2              // last: left out on boards without WiFi
static const char *const page_name[PAGES] = { "Card", "Config", "WiFi" };
static const char *const page_keys[PAGES] = {
  "Up/Dn page   R refresh   ESC menu",
  "Up/Dn page   CR enter   ESC menu",
  "Up/Dn page   CR change network   ESC"
};

static void draw_page(uint8_t p) {
  if (p == PAGE_CARD) page_card();
  else if (p == PAGE_CONFIG) page_config();
  else page_wifi();
  footer(page_keys[p]);
}

static void draw_list(uint8_t count, uint8_t sel) {
  uint8_t i;
  for (i = 0; i < count; i++) {
    put_multi_char_xy(LIST_X, 3 + i, ' ', LIST_W);
    put_multi_attr_xy(LIST_X, 3 + i, i == sel ? ATTR_SEL : ATTR_BODY, LIST_W);
    put_str_xy(LIST_X + 1, 3 + i, page_name[i]);
  }
}

void main(void) {
  uint8_t k, sel = 0, count;

  machine_mode_700();
  console_init();
  // WiFi pages only on WiFi boards: NOT_SUPPORTED says so; a failed read
  // (0xFF) is not proof, and the WiFi page then just shows "-"
  k = get_wifi_status();
  count = k == WIFI_STATUS_NOT_SUPPORTED ? PAGES - 1 : PAGES;
  draw_frame();
  draw_list(count, sel);
  draw_page(sel);
  for (;;) {
    k = wait_key();
    if (k == 0x1b) {                   // back to the boot menu
      mount_entry("@menu");
      beep();                          // as the explorer's F5
      read_and_execute();
    }
    if (k == 0x12 && sel) { sel--; draw_list(count, sel); draw_page(sel); continue; }
    if (k == 0x11 && sel + 1 < count) { sel++; draw_list(count, sel); draw_page(sel); continue; }
    if (sel == PAGE_CARD && (k == 'R' || k == 'r')) draw_page(sel);
    if (sel == PAGE_CONFIG && (k == 0x0d || k == 0x0a)) { config_focus(); draw_page(sel); }
    if (sel == PAGE_WIFI && (k == 0x0d || k == 0x0a)) { wifi_change(); draw_page(sel); }
  }
}
