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

// ---- Options page: every mzpico.ini setting ----
// The firmware knows which keys each section type has (INI 0x9F mode 1,
// its catalog) and parses the loaded ini (modes 2/3); changes go through
// SETCONFIG, which rewrites that one line of the file. Nothing takes
// effect before the card restarts (Config page).

#define cmdX_INI 0x9F
#define INI_REC 112
#define T_STRING 0
#define T_BOOL 1
#define T_INT 2
#define T_CHOICE 3
#define T_PATH 4
#define T_PORT 5

// The uniqueness check for a new section name (fdc2...) covers only the
// sections loaded here: an ini with more than MAX_SECS could still collide
#define MAX_SECS 24
typedef struct { char name[32]; char type[12]; uint8_t flags; } SEC_ENTRY;   // flags: 1 known, 2 usable, 4 disabled
static SEC_ENTRY secs[MAX_SECS];
static uint8_t secs_n;

#define MAX_TYPES 12
typedef struct { char name[12]; uint8_t device; char desc[29]; } TYPE_ENTRY;
static TYPE_ENTRY types[MAX_TYPES];
static uint8_t types_n;

#define MAX_KEYS 28
typedef struct {
  char key[32];           // raw keys: up to 31 characters, never shortened when written
  uint8_t type;
  int32_t min, max;
  char dflt[16];
  char choices[24];
  char desc[29];
  char value[64];
  uint8_t set;            // the ini defines it
  uint8_t cut;            // the key or value did not fit the record: not editable here
} KEY_ENTRY;
static KEY_ENTRY keys[MAX_KEYS];
static uint8_t keys_n;
static uint8_t rec[INI_REC];

static char lc(char c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static uint8_t same(const char *a, const char *b) {
  while (*a && lc(*a) == lc(*b)) { a++; b++; }
  return !*a && !*b;
}
static void cpy(char *d, const uint8_t *s, uint8_t n) {   // n-byte field, d holds n + 1
  memcpy(d, s, n); d[n] = 0;
}

// Starts an INI stream: 0 = ok and the first record (if any) waits
static uint8_t ini_open(uint8_t mode, const char *arg, uint8_t *st) {
  uc_cmd(cmdX_INI);
  uc_wr(mode);
  uc_wstr(arg);
  uc_status4(st);
  if (check_error(st) == 1) { strcpy(error_description, "Needs firmware 0.7.0+"); return 1; }
  return (st[0] & UC_ST_ERROR) ? 1 : 0;
}

static uint8_t load_secs(void) {
  uint8_t st[4];
  secs_n = 0;
  if (ini_open(2, "", st)) return 1;
  while ((st[0] & UC_ST_STREAM) && secs_n < MAX_SECS) {
    uc_read(rec, INI_REC);
    cpy(secs[secs_n].name, rec, 31);
    cpy(secs[secs_n].type, rec + 32, 11);
    secs[secs_n].flags = rec[44];
    secs_n++;
    uc_status4(st);
  }
  return 0;
}

static uint8_t load_types(void) {
  uint8_t st[4];
  types_n = 0;
  if (ini_open(0, "", st)) return 1;
  while ((st[0] & UC_ST_STREAM) && types_n < MAX_TYPES) {
    uc_read(rec, INI_REC);
    cpy(types[types_n].name, rec, 11);
    types[types_n].device = rec[13];
    cpy(types[types_n].desc, rec + 14, 28);
    types_n++;
    uc_status4(st);
  }
  return 0;
}

// The catalog keys of the section's type, then the values in the file;
// keys the catalog does not know are added raw
static uint8_t load_keys(const char *sec, const char *type) {
  uint8_t st[4], i;
  KEY_ENTRY *k;
  keys_n = 0;
  if (ini_open(1, type, st)) return 1;
  while ((st[0] & UC_ST_STREAM) && keys_n < MAX_KEYS) {
    uc_read(rec, INI_REC);
    k = &keys[keys_n++];
    cpy(k->key, rec, 19);
    k->type = rec[20];
    k->min = (int32_t)le32(rec + 21);
    k->max = (int32_t)le32(rec + 25);
    cpy(k->dflt, rec + 29, 15);
    cpy(k->choices, rec + 45, 23);
    cpy(k->desc, rec + 69, 28);
    k->value[0] = 0;
    k->set = 0;
    k->cut = 0;
    uc_status4(st);
  }
  if (ini_open(3, sec, st)) return 1;
  while (st[0] & UC_ST_STREAM) {
    uc_read(rec, INI_REC);
    rec[31] = 0;
    for (i = 0; i < keys_n; i++) if (same(keys[i].key, (char *)rec)) break;
    if (i == keys_n) {
      if (keys_n == MAX_KEYS) { uc_status4(st); continue; }
      k = &keys[keys_n++];
      cpy(k->key, rec, 31);
      k->type = T_STRING;
      k->min = k->max = 0;
      k->dflt[0] = 0; k->choices[0] = 0;
      strcpy(k->desc, "Not in the catalog");
    }
    // byte 111: the firmware cut the key or value to fit; values over
    // 63 characters do not fit the editor either
    keys[i].cut = 0;                   // plain ifs: no comparison used as a value
    if (rec[111]) keys[i].cut = 1;
    if (strlen((char *)rec + 32) > 63) keys[i].cut = 1;
    rec[32 + 63] = 0;
    cpy(keys[i].value, rec + 32, 63);
    keys[i].set = 1;
    uc_status4(st);
  }
  return 0;
}

// ---- one scrolling list for both levels ----
#define L_Y 4                    // first list row
#define L_ROWS 14                // rows 4..17
#define DESC_Y 19
#define MSG_Y 20
#define ASK_Y 21

static void msg(const char *t) { row(MSG_Y, "", t); }

static uint8_t ask(const char *q) {
  uint8_t k;
  row(ASK_Y, "", q);
  footer("Y yes   any other key no");
  k = wait_key();
  row(ASK_Y, "", "");
  return k == 'Y' || k == 'y';
}

static uint8_t is_del(uint8_t k) { return k == 0x60 || k == 0x10 || k == 0x7f || k == 0x08; }

// Moves sel with Up/Down and keeps it inside the window starting at *top
static uint8_t list_key(uint8_t k, uint8_t *sel, uint8_t *top, uint8_t n) {
  if (k == 0x12 && *sel) (*sel)--;
  else if (k == 0x11 && *sel + 1 < n) (*sel)++;
  else return 0;
  if (*sel < *top) *top = *sel;
  if (*sel >= *top + L_ROWS) *top = *sel - L_ROWS + 1;
  return 1;
}

static void list_row(uint8_t y, const char *text, uint8_t attr) {
  char v[PAGE_W + 1];
  strncpy(v, text, PAGE_W); v[PAGE_W] = 0;
  put_multi_char_xy(PAGE_X, y, ' ', PAGE_W);
  put_multi_attr_xy(PAGE_X, y, attr, PAGE_W);
  put_str_xy(PAGE_X, y, v);
}

// "name" padded to w (cut to w - 1: a gap always separates it), then t
static void two_col(char *o, const char *a, uint8_t w, const char *t) {
  uint8_t i = 0;
  while (*a && i + 1 < w) o[i++] = *a++;
  while (i < w) o[i++] = ' ';
  strncpy(o + w, t, PAGE_W - w);
  o[PAGE_W] = 0;
}

static const char *type_desc(const char *type) {
  uint8_t i;
  for (i = 0; i < types_n; i++) if (same(types[i].name, type)) return types[i].desc;
  return 0;
}

// ---- level 2: the keys of one section ----

static const char *shown_value(KEY_ENTRY *k) {
  if (k->set) return k->value;
  return k->dflt[0] ? k->dflt : "-";
}

static void draw_keys(uint8_t sel, uint8_t top) {
  char line[PAGE_W + 1];
  uint8_t i, n = keys_n + 1, y;
  for (y = 0; y < L_ROWS; y++) {
    i = top + y;
    if (i >= n) { list_row(L_Y + y, "", ATTR_BODY); continue; }
    if (i == keys_n) strcpy(line, " Add a key...");
    else two_col(line, keys[i].key, 19, shown_value(&keys[i]));   // learn_freeze_after = 18
    // a default (not in the file) shows in the label color
    list_row(L_Y + y, line, i == sel ? ATTR_SEL : (i < keys_n && !keys[i].set ? ATTR_LABEL : ATTR_BODY));
  }
  // the whole value of the selected key (the column cuts it), then what it is
  if (sel < keys_n) { strcpy(line, "= "); strncat(line, shown_value(&keys[sel]), PAGE_W - 2); }
  else line[0] = 0;
  row(DESC_Y - 1, "", line);
  row(DESC_Y, "", sel < keys_n ? keys[sel].desc : "A key the catalog lacks");
}

// A number as the firmware reads it (strtoul/strtol base 0): "0x" hex,
// a leading 0 octal, else decimal; no sign, at most 32 bits
static uint8_t parse_num(const char *s, uint32_t *out) {
  uint32_t v = 0, d;
  uint8_t base = 10, any = 0;
  char c;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
  else if (s[0] == '0' && s[1]) { base = 8; s++; }
  while ((c = *s++)) {
    c = lc(c);
    if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
    else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
    else return 0;
    if (d >= base) return 0;
    if (v > (0xFFFFFFFFUL - d) / base) return 0;   // beyond 32 bits
    v = v * base + d;
    any = 1;
  }
  *out = v;
  return any;
}

// iniparser_getboolean: only the first character counts; 2 = neither
static uint8_t bool_of(const char *v) {
  char c = v[0];
  if (c == 'y' || c == 'Y' || c == '1' || c == 't' || c == 'T') return 1;
  if (c == 'n' || c == 'N' || c == '0' || c == 'f' || c == 'F') return 0;
  return 2;
}

// What the firmware makes of a bool key: its value, else the default
static uint8_t bool_now(KEY_ENTRY *k) {
  uint8_t b = k->set ? bool_of(k->value) : 2;
  if (b == 2) b = bool_of(k->dflt);
  return b == 1;
}

// Next choice after cur in "a|b|c" (wraps)
static void next_choice(char *out, const char *choices, const char *cur) {
  const char *p = choices, *first = choices, *e;
  uint8_t take = 0, n, i;
  for (;;) {
    e = strchr(p, '|');
    n = e ? (uint8_t)(e - p) : (uint8_t)strlen(p);
    if (take) { memcpy(out, p, n); out[n] = 0; return; }
    if (strlen(cur) == n) {            // case-insensitive, as the firmware reads choices
      i = 0;
      while (i < n && lc(p[i]) == lc(cur[i])) i++;
      if (i == n) take = 1;
    }
    if (!e) break;
    p = e + 1;
  }
  e = strchr(first, '|');
  n = e ? (uint8_t)(e - first) : (uint8_t)strlen(first);
  memcpy(out, first, n); out[n] = 0;
}

// Writes key = value ("" deletes it); updates the entry and says so.
// Returns nonzero when the card refused it.
static uint8_t save_key(const char *sec, KEY_ENTRY *k, const char *value) {
  if (set_config(sec, k->key, value)) { msg(error_description); return 1; }
  strncpy(k->value, value, 63); k->value[63] = 0;
  k->set = value[0] != 0;
  msg("Saved: restart on Config");
  return 0;
}

// [pico_mgr] serves the menu itself and [sramdisk] boots @menu: neither
// may go or be switched off from here
static uint8_t menu_section(const char *type) {
  return same(type, "pico_mgr") || same(type, "sramdisk");
}

static void edit_key(const char *sec, const char *type, KEY_ENTRY *k) {
  char v[64];
  char pre[64];
  char t[PAGE_W + 1];
  char *o;
  uint32_t n;
  uint8_t b;
  const char *cur = shown_value(k);
  if (k->cut) { msg("Too long: edit it on a PC"); return; }
  if (k->type == T_BOOL) {
    b = !bool_now(k);
    if (!b && same(k->key, "enabled") && menu_section(type)) { msg("Needed for the menu"); return; }
    // back to the default: the key goes (the default is what is left)
    if (k->dflt[0] && bool_of(k->dflt) == b) save_key(sec, k, "");
    else save_key(sec, k, b ? "true" : "false");
    return;
  }
  if (k->type == T_CHOICE) {
    next_choice(v, k->choices, k->set ? k->value : k->dflt);
    save_key(sec, k, same(v, "auto") ? "" : v);   // auto = the key omitted
    return;
  }
  strcpy(pre, k->set ? k->value : (cur[0] == '-' && !cur[1] ? "" : cur));
  strcpy(v, pre);
  row(ASK_Y - 1, k->key, "");
  footer("CR ok   ESC cancel   SHIFT uppercase");
  if (!input_line(PAGE_X, ASK_Y, PAGE_W, v, sizeof(v))) { row(ASK_Y, "", ""); row(ASK_Y - 1, "", ""); return; }
  row(ASK_Y, "", ""); row(ASK_Y - 1, "", "");
  if (!strcmp(v, pre)) return;         // unchanged (an unset key stays unset)
  if ((k->type == T_INT || k->type == T_PORT) && v[0]) {
    if (!parse_num(v, &n) || n > 0x7FFFFFFFUL || (int32_t)n < k->min || (int32_t)n > k->max) {
      strcpy(t, "Range ");
      if (k->type == T_PORT) {
        o = t + 6; *o++ = '0'; *o++ = 'x'; o = hex2(o, (uint8_t)k->min);
        *o++ = '-'; *o++ = '0'; *o++ = 'x'; hex2(o, (uint8_t)k->max);
      } else { o = dec(t + 6, (uint32_t)k->min); *o++ = '-'; dec(o, (uint32_t)k->max); }
      msg(t);
      return;
    }
  }
  save_key(sec, k, v);
}

// A raw key; one that already exists (catalog or file, any case) is not
// added twice: its row is returned to jump to. 0xFF = nothing to select.
static uint8_t add_key(const char *sec) {
  char name[32];
  char v[64];
  KEY_ENTRY *k;
  uint8_t i;
  if (keys_n == MAX_KEYS) { msg("No room for more keys"); return 0xFF; }
  name[0] = 0; v[0] = 0;
  footer("CR ok   ESC cancel   SHIFT uppercase");
  row(ASK_Y - 1, "Key name:", "");
  if (!input_line(PAGE_X, ASK_Y, PAGE_W, name, sizeof(name)) || !name[0] || strchr(name, '=')) { row(ASK_Y - 1, "", ""); row(ASK_Y, "", ""); return 0xFF; }
  for (i = 0; i < keys_n; i++)
    if (same(keys[i].key, name)) { row(ASK_Y - 1, "", ""); row(ASK_Y, "", ""); msg("Already here: edit it"); return i; }
  row(ASK_Y - 1, "Value:", "");
  if (!input_line(PAGE_X, ASK_Y, PAGE_W, v, sizeof(v)) || !v[0]) { row(ASK_Y - 1, "", ""); row(ASK_Y, "", ""); return 0xFF; }
  row(ASK_Y - 1, "", ""); row(ASK_Y, "", "");
  k = &keys[keys_n];
  strcpy(k->key, name);
  k->type = T_STRING; k->min = k->max = 0; k->dflt[0] = 0; k->choices[0] = 0;
  strcpy(k->desc, "Not in the catalog");
  k->set = 0; k->cut = 0;
  if (save_key(sec, k, v)) return 0xFF;   // not written
  return keys_n++;
}

// focus: a key to start on (or 0), note: a first message (or 0)
static void section_edit(const char *sec, const char *type, const char *focus, const char *note) {
  char t[PAGE_W + 1];
  uint8_t k, sel = 0, top = 0;
  KEY_ENTRY *e;
  page_clear();
  strcpy(t, "["); strncat(t, sec, 24); strcat(t, "]");
  row(3, "", t);
  if (load_keys(sec, type)) { msg(error_description); footer("any key"); wait_key(); return; }
  if (focus)
    for (k = 0; k < keys_n; k++) if (same(keys[k].key, focus)) { sel = k; break; }
  if (sel >= L_ROWS) top = sel - L_ROWS + 1;
  if (note) msg(note);
  for (;;) {
    draw_keys(sel, top);
    footer("Up/Dn  CR edit  DEL default  ESC");
    k = wait_key();
    if (k == 0x1b) return;
    if (list_key(k, &sel, &top, keys_n + 1)) { msg(""); continue; }
    if (k == 0x0d || k == 0x0a) {
      if (sel == keys_n) {
        k = add_key(sec);
        if (k != 0xFF) { sel = k; if (sel < top) top = sel; if (sel >= top + L_ROWS) top = sel - L_ROWS + 1; }
      } else edit_key(sec, type, &keys[sel]);
    } else if (is_del(k) && sel < keys_n && keys[sel].set) {
      e = &keys[sel];
      if (e->cut) { msg("Too long: edit it on a PC"); continue; }
      // (deleting enabled=false switches a menu section back on: fine)
      if (save_key(sec, e, "")) continue;
      if (!e->dflt[0] && !e->choices[0] && !strcmp(e->desc, "Not in the catalog")) {
        // a raw key is gone from the list once deleted
        for (k = sel; k + 1 < keys_n; k++) keys[k] = keys[k + 1];
        keys_n--;
      }
    }
  }
}

// ---- level 1: the sections ----

static void draw_secs(uint8_t sel, uint8_t top) {
  char line[PAGE_W + 1];
  const char *d;
  uint8_t i, n = secs_n + 1, y;
  for (y = 0; y < L_ROWS; y++) {
    i = top + y;
    if (i >= n) { list_row(L_Y + y, "", ATTR_BODY); continue; }
    if (i == secs_n) strcpy(line, " Add a section...");
    else {
      d = (secs[i].flags & 4) ? "(switched off)" : !(secs[i].flags & 1) ? "(unknown type)"
        : !(secs[i].flags & 2) ? "(other board)" : type_desc(secs[i].type);
      two_col(line, secs[i].name, 10, d ? d : "");
    }
    list_row(L_Y + y, line, i == sel ? ATTR_SEL : ATTR_BODY);
  }
  row(DESC_Y, "", sel < secs_n ? "CR: its settings" : "A device or [cloud]");
}

// A new section of a type: the type name, or type2, type3... for a second
// device of the same type; [cloud]/[menu] exist at most once
static void add_section(void) {
  char name[16];
  uint8_t sel = 0, top = 0, k, i, n;
  if (load_types()) { msg(error_description); footer("any key"); wait_key(); return; }
  for (;;) {
    for (k = 0; k < L_ROWS; k++) {
      char line[PAGE_W + 1];
      i = top + k;
      if (i < types_n) {
        two_col(line, types[i].name, 10, types[i].desc);
        list_row(L_Y + k, line, i == sel ? ATTR_SEL : ATTR_BODY);
      } else list_row(L_Y + k, "", ATTR_BODY);
    }
    row(DESC_Y, "", "Pick the type to add");
    footer("Up/Dn select   CR add   ESC back");
    k = wait_key();
    if (k == 0x1b) return;
    if (list_key(k, &sel, &top, types_n)) continue;
    if (k == 0x0d || k == 0x0a) break;
  }
  strcpy(name, types[sel].name);
  for (n = 2; ; n++) {
    for (i = 0; i < secs_n; i++) if (same(secs[i].name, name)) break;
    if (i == secs_n) break;
    if (!types[sel].device) { msg("It is already there"); footer("any key"); wait_key(); return; }
    strcpy(name, types[sel].name);
    dec(name + strlen(name), n);
  }
  if (types[sel].device) {
    if (set_config(name, "enabled", "true")) { msg(error_description); footer("any key"); wait_key(); return; }
  }
  // a second device of a type (fdc2...) collides with the first on its
  // default ports: open it on base_port. A [cloud]/[menu] appears once
  // one of its keys is set.
  if (n > 2) section_edit(name, types[sel].name, "base_port", "Give it its own base_port");
  else section_edit(name, types[sel].name, 0, 0);
}

static void page_options(void) {
  uint8_t i;
  page_clear();
  if (load_secs() || load_types()) { row(3, "", error_description); return; }
  row(3, "", "Sections of mzpico.ini:");
  for (i = 0; i < secs_n && i < L_ROWS; i++) {
    char line[PAGE_W + 1];
    two_col(line, secs[i].name, 10, (secs[i].flags & 4) ? "(off)" : "");
    list_row(L_Y + i, line, ATTR_BODY);
  }
}

// CR on the Options page: Up/Down picks a section, CR opens its settings
// (or adds one), DEL removes a section, ESC back to the page list
static void options_focus(void) {
  uint8_t k, sel = 0, top = 0;
  if (load_secs() || load_types()) return;
  for (;;) {
    page_clear();
    row(3, "", "Sections of mzpico.ini:");
    if (sel > secs_n) sel = secs_n;
    if (top > sel) top = sel;
    draw_secs(sel, top);
    footer("Up/Dn  CR open  DEL remove  ESC");
    for (;;) {
      k = wait_key();
      if (k == 0x1b) return;
      if (list_key(k, &sel, &top, secs_n + 1)) { draw_secs(sel, top); continue; }
      break;
    }
    if (k == 0x0d || k == 0x0a) {
      if (sel == secs_n) add_section();
      else section_edit(secs[sel].name, secs[sel].type, 0, 0);
    } else if (is_del(k) && sel < secs_n) {
      if (menu_section(secs[sel].type)) { msg("Needed for the menu"); footer("any key"); wait_key(); }
      else if (ask("Remove the section? Y/N")) {
        if (set_config(secs[sel].name, "*", "")) { msg(error_description); footer("any key"); wait_key(); }
      }
    } else continue;
    load_secs();                      // the file may have changed
  }
}

// ---- Sound page (Deluxe): PSG and beeper volume and stereo pan ----

#define cmdX_AUDIOSET 0xB0
#define MAX_SND 12
#define SND_Y 4                  // first slider row
#define SND_BAR 13               // slider cells
#define SND_BX (PAGE_X + 9)      // first bar cell (L at SND_BX - 1, R after the bar)
#define SND_VX (SND_BX + SND_BAR + 2)   // the value field, 3 columns

typedef struct {
  char sec[32];                  // ini section (psg, ctc, ...): the whole name INI mode 2 sends
  char key[12];                  // ini key
  char label[8];
  uint8_t ctrl;                  // AUDIOSET control: 0 volume, 1.. pans
  uint8_t pan;                   // pan slider (L..R) instead of a volume bar
  uint8_t chan;                  // test sound: 0-2 tone, 3 noise, 4 beeper
  uint8_t val, saved;
  uint8_t y;                     // screen row (a blank line between devices)
  uint8_t port;                  // the section's PSG port, for the test sound
} SND_ROW;
static SND_ROW snd[MAX_SND];
static uint8_t snd_n, snd_y, snd_port;

static const char *const psg_keys[5] = { "volume", "tone0_pan", "tone1_pan", "tone2_pan", "noise_pan" };
static const char *const psg_labels[5] = { "Volume", "Tone 1", "Tone 2", "Tone 3", "Noise" };

// A level as the firmware reads it (iniparser_getint = strtol base 0:
// blanks, a sign, 0x hex, a leading 0 octal), clamped to 0..100. 8-bit
// with saturation: a value past 100 sticks at 101 before it could wrap
// ("300" must not become 44). Character codes and constant multipliers
// only - 'a' literals and a uint16 shift-or-multiply chain trip the z88dk
// optimiser ("cannot parse variable: a").
static uint8_t to_u8(const char *s) {
  uint8_t v = 0;
  uint8_t base = 10, neg = 0, d;
  while (*s == 0x20 || *s == 0x09) s++;
  if (*s == 0x2d) { neg = 1; s++; }                          // '-'
  else if (*s == 0x2b) s++;                                  // '+'
  if (*s == 0x30) {                                          // '0': octal, or 0x hex
    base = 8;
    if (s[1] == 0x78 || s[1] == 0x58) { base = 16; s += 2; }
  }
  for (;;) {
    d = 0xFF;
    if (*s >= 0x30 && *s <= 0x39) d = *s - 0x30;               // 0-9
    else if (*s >= 0x61 && *s <= 0x66) d = *s - 0x61 + 10;     // a-f
    else if (*s >= 0x41 && *s <= 0x46) d = *s - 0x41 + 10;     // A-F
    if (d >= base) break;
    if (v <= 100) {
      if (base == 16) { if (v > 6) v = 101; else v = (v << 4) + d; }
      else if (base == 8) { if (v > 12) v = 101; else v = (v << 3) + d; }
      else { if (v > 10) v = 101; else v = v * 10 + d; }
    }
    s++;
  }
  if (neg) return 0;
  if (v > 100) v = 100;
  return v;
}

// The value the card uses for key: the file's, else the catalog default
static uint8_t key_level(const char *key) {
  uint8_t i;
  for (i = 0; i < keys_n; i++)
    if (same(keys[i].key, key)) return to_u8(keys[i].set ? keys[i].value : keys[i].dflt);
  return 50;
}

static void snd_add(const char *sec, const char *key, const char *label, uint8_t ctrl, uint8_t pan, uint8_t chan) {
  SND_ROW *r;
  if (snd_n >= MAX_SND || snd_y >= MSG_Y) return;       // never over the message row
  r = &snd[snd_n++];
  strncpy(r->sec, sec, 31); r->sec[31] = 0;
  strcpy(r->key, key);
  strcpy(r->label, label);
  r->ctrl = ctrl; r->pan = pan; r->chan = chan;
  r->y = snd_y++;
  r->port = snd_port;
  r->val = r->saved = key_level(key);
}

// The section's base_port (the PSG's port: its first and only one), read
// like the firmware reads it (parse_num); the default 0xF2 otherwise
static uint8_t base_port_of(void) {
  uint8_t i;
  uint32_t v;
  for (i = 0; i < keys_n; i++)
    if (keys[i].set && same(keys[i].key, "base_port")) {
      if (!parse_num(keys[i].value, &v)) return 0xF2;
      if (v > 255) return 0xF2;
      return (uint8_t)v;
    }
  return 0xF2;
}

// The psg/ctc sections of the ini that this board runs (usable, enabled).
// 1 = a listing failed (error_description); 0 with snd_n == 0 = none
static uint8_t load_sound(void) {
  uint8_t i, j, pan, chan;
  snd_n = 0;
  snd_y = SND_Y;
  if (load_secs()) return 1;
  for (i = 0; i < secs_n; i++) {
    if ((secs[i].flags & 6) != 2) continue;          // other board or enabled=false
    if (same(secs[i].type, "psg")) {
      if (load_keys(secs[i].name, "psg")) return 1;
      if (snd_n) snd_y++;                            // gap after the previous device
      snd_port = base_port_of();
      for (j = 0; j < 5; j++) {
        // plain ifs: sccz80 miscompiles a comparison used as a value
        pan = 0; chan = 0;
        if (j) { pan = 1; chan = j - 1; }
        snd_add(secs[i].name, psg_keys[j], psg_labels[j], j, pan, chan);
      }
    } else if (same(secs[i].type, "ctc")) {
      if (load_keys(secs[i].name, "ctc")) return 1;
      if (snd_n) snd_y++;
      snd_port = 0xF2;
      snd_add(secs[i].name, "volume", "Beeper", 0, 0, 4);
      snd_add(secs[i].name, "pan", "Bp pan", 1, 1, 4);
    }
  }
  return 0;
}

// v in a fixed 3-column field, right-aligned ("  5", " 50", "100").
// Built with ifs: sccz80 miscompiles a comparison used as a number
// ("x + (v < 10)" added v itself, not 0/1 - the values landed all over
// the screen)
static void val3(char *o, uint8_t v) {
  o[0] = ' '; o[1] = ' ';
  if (v >= 100) o[0] = '1';
  if (v >= 10) o[1] = '0' + (v / 10) % 10;
  o[2] = '0' + v % 10;
  o[3] = 0;
}

// One slider row. Volume: the bar filled (green) up to the knob. Pan:
// a centre mark, the bar filled (cyan) from the centre to the knob, L/R
// at the ends. The knob is white, yellow while the row has the cursor.
static void snd_row(uint8_t i, uint8_t focus) {
  SND_ROW *r = &snd[i];
  uint8_t y = r->y;
  uint8_t pos = (uint8_t)(((uint16_t)r->val * (SND_BAR - 1) + 50) / 100), c, a, lo, hi;
  char ch;
  char num[4];
  put_multi_char_xy(PAGE_X, y, ' ', PAGE_W);
  put_multi_attr_xy(PAGE_X, y, ATTR_BODY, PAGE_W);
  put_str_attr_xy(PAGE_X, y, r->label, focus ? ATTR_SEL : ATTR_LABEL);
  if (r->pan) {
    put_char_attr_xy(SND_BX - 1, y, 'L', ATTR_LABEL);
    put_char_attr_xy(SND_BX + SND_BAR, y, 'R', ATTR_LABEL);
  }
  lo = SND_BAR / 2; hi = SND_BAR / 2;
  if (pos < lo) lo = pos;
  if (pos > hi) hi = pos;
  // plain ifs only: sccz80 miscompiles comparisons used as values
  for (c = 0; c < SND_BAR; c++) {
    a = 0x70;                                               // black track
    ch = ' ';
    if (c == pos) {
      a = 0x07;                                             // knob: white,
      if (focus) a = 0x06;                                  // yellow with the cursor
    } else if (!r->pan) {
      if (c < pos) a = 0x74;                                // volume: green fill
    } else {
      if (c > lo) { if (c < hi) a = 0x75; }                 // pan: cyan between centre and knob
      if (c == SND_BAR / 2) { a = 0x75; ch = '|'; }         // the centre mark
    }
    put_char_attr_xy(SND_BX + c, y, ch, a);
  }
  val3(num, r->val);
  put_str_xy(SND_VX, y, num);            // the same field on every redraw
}

static void page_sound(void) {
  uint8_t i;
  page_clear();
  if (load_sound()) { row(3, "", error_description); return; }
  if (!snd_n) {
    row(3, "", "No sound device in the ini");
    row(4, "", "(add psg or ctc on Options)");
    return;
  }
  row(3, "", "Changes are heard at once");
  for (i = 0; i < snd_n; i++) snd_row(i, 0);
}

static uint8_t audio_set(SND_ROW *r) {
  uint8_t st[4];
  uc_cmd(cmdX_AUDIOSET);
  uc_wstr(r->sec);
  uc_wr(r->ctrl);
  uc_wr(r->val);
  uc_status4(st);
  return check_error(st);
}

// The level into mzpico.ini - once per row visit, not per key repeat.
// 1 = not saved (the error is on MSG_Y, the level still pending)
static uint8_t snd_save(SND_ROW *r) {
  char num[4];
  if (r->val == r->saved) return 0;
  dec(num, r->val);                    // 0-100: fits num[4]
  if (set_config(r->sec, r->key, num)) { row(MSG_Y, "", error_description); return 1; }
  r->saved = r->val;
  row(MSG_Y, "", "Saved");
  return 0;
}

// psg_out(port, value): OUT (C),A with C = the PSG port
static void psg_out(uint8_t port, uint8_t v) __naked {
  __asm
    push iy
    ld iy, 4
    add iy, sp
    ld c, (iy+2)
    ld b, 0
    ld a, (iy+0)
    out (c), a
    pop iy
    ret
  __endasm;
}

// ~0.4 s of the selected channel (the MZ-800 PSG and the card hear the
// same port writes), then muted again; the beeper rows use the monitor beep
static void snd_test(SND_ROW *r) {
  uint16_t i;
  uint8_t ch = r->chan, p = r->port;
  if (ch == 4) { beep(); return; }
  if (ch == 3) { psg_out(p, 0xe4); psg_out(p, 0xf0); }                 // white noise, full
  else {
    psg_out(p, 0x80 | (ch << 5) | 0x0e);                               // ~440 Hz (N = 254)
    psg_out(p, 0x0f);
    psg_out(p, 0x90 | (ch << 5));                                      // full volume
  }
  for (i = 0; i < 400; i++) inkey();
  if (ch == 3) psg_out(p, 0xff);                                       // mute
  else psg_out(p, 0x9f | (ch << 5));
}

// CR on the Sound page: Up/Down picks a slider, Left/Right moves it by 5
// (SHIFT: by 1) and the card plays it at once; leaving the row saves it
static void sound_focus(void) {
  uint8_t k, sel = 0, step, old;
  SND_ROW *r;
  if (!snd_n) return;
  key_release();                       // the CR that entered the page
  for (;;) {
    r = &snd[sel];
    snd_row(sel, 1);
    footer("Lt/Rt move SHIFT fine T test ESC");
    // inkey, not wait_key: a held key repeats like in BASIC
    while (!(k = inkey()));
    if (k == 0x14 || k == 0x13) {
      old = r->val;
      step = 5;
      if (key_shift) step = 1;
      if (k == 0x14) {
        if (r->val > step) r->val = r->val - step; else r->val = 0;
      } else {
        if (r->val + step < 100) r->val = r->val + step; else r->val = 100;
      }
      // a level the card did not take is neither shown nor saved
      if (audio_set(r)) { r->val = old; row(MSG_Y, "", error_description); }
      continue;
    }
    if (k == 'T' || k == 't') { snd_test(r); continue; }
    // only leaving the row saves it: ESC/CR leave the page, Up/Down the row
    if (k == 0x1b || k == 0x0d || k == 0x0a) {
      if (snd_save(r)) continue;          // not saved: stay, the error stays visible
      snd_row(sel, 0);
      return;
    }
    if (k == 0x12 && sel) {
      if (snd_save(r)) continue;
      snd_row(sel, 0); sel--;
    } else if (k == 0x11 && sel + 1 < snd_n) {
      if (snd_save(r)) continue;
      snd_row(sel, 0); sel++;
    }
  }
}

// ---- Clock page: the date and time (the Unicard RTC commands, as the
// real card and mz800emu unimgr define them: 3 binary bytes, D,M,Y-1980 /
// H,M,S, local time), the time zone and the NTP server ([clock] in the
// ini; the card applies a new zone at once, the NTP server at restart) ----

#define cmdRTCSETD 0x60
#define cmdRTCSETT 0x61
#define cmdRTCGETD 0x62
#define cmdRTCGETT 0x63

static uint8_t rtc_get(uint8_t cmd, uint8_t *o) {
  uint8_t st[4];
  uc_cmd(cmd);
  uc_status4(st);
  if (check_error(st) || !(st[0] & UC_ST_OUTPUT) || st[2] < 3) return 1;
  uc_read(o, 3);
  return 0;
}

static uint8_t rtc_set(uint8_t cmd, uint8_t a, uint8_t b, uint8_t c) {
  uint8_t st[4];
  uc_cmd(cmd);
  uc_wr(a); uc_wr(b); uc_wr(c);
  uc_status4(st);
  return check_error(st);
}

static char *two(char *o, uint8_t v) {
  *o++ = '0' + (char)(v / 10 % 10); *o++ = '0' + (char)(v % 10); *o = 0;
  return o;
}

// Date then time, then the date again: past midnight between the two
// reads, the time is read once more (never one day with the other time)
static uint8_t clock_read(uint8_t *d, uint8_t *t) {
  uint8_t d2[3];
  if (rtc_get(cmdRTCGETD, d) || rtc_get(cmdRTCGETT, t) || rtc_get(cmdRTCGETD, d2)) return 1;
  if (d2[0] != d[0] || d2[1] != d[1] || d2[2] != d[2]) {
    d[0] = d2[0]; d[1] = d2[1]; d[2] = d2[2];
    if (rtc_get(cmdRTCGETT, t)) return 1;
  }
  return 0;
}

// "2026-12-20 22:41"; nonzero when the card does not answer
static uint8_t clock_text(char *o) {
  uint8_t d[3], t[3];
  if (clock_read(d, t)) return 1;
  o = dec(o, 1980 + (uint16_t)d[2]); *o++ = '-';
  o = two(o, d[1]); *o++ = '-';
  o = two(o, d[0]); *o++ = ' ';
  o = two(o, t[0]); *o++ = ':';
  two(o, t[1]);
  return 0;
}

static uint8_t days_in(uint16_t y, uint8_t m) {
  if (m == 2) {
    if (y % 400 == 0) return 29;
    if (y % 100 == 0) return 28;
    if (y % 4 == 0) return 29;
    return 28;
  }
  if (m == 4) return 30;
  if (m == 6) return 30;
  if (m == 9) return 30;
  if (m == 11) return 30;
  return 31;
}

#define ZONES 12
static const char *const zone_name[ZONES] = {
  "Central Europe", "UK, Ireland", "Western Europe", "Eastern Europe", "Moscow",
  "US Eastern", "US Central", "US Mountain", "US Pacific", "Japan", "UTC",
  "Other (POSIX TZ)"
};
static const char *const zone_tz[ZONES] = {
  "CET-1CEST,M3.5.0,M10.5.0/3", "GMT0BST,M3.5.0/1,M10.5.0", "WET0WEST,M3.5.0/1,M10.5.0",
  "EET-2EEST,M3.5.0/3,M10.5.0/4", "MSK-3", "EST5EDT,M3.2.0,M11.1.0", "CST6CDT,M3.2.0,M11.1.0",
  "MST7MDT,M3.2.0,M11.1.0", "PST8PDT,M3.2.0,M11.1.0", "JST-9", "UTC0", ""
};

static char clk_tz[64];        // [clock] timezone (empty = the default)
static char clk_ntp[64];       // [clock] ntp_server (empty = pool.ntp.org)
static uint8_t clk_w;          // Pico W board: NTP
static uint8_t clk_ntp_on;     // Pico W and ntp_server is not "off"
static uint8_t clk_src;        // CARDINFO 56: 0 not set, 1 by hand, 2 NTP (0 when unknown)
static uint8_t clk_tz_long;    // the timezone value did not fit: not editable here

static void clock_ini(void) {
  uint8_t st[4];
  clk_tz[0] = clk_ntp[0] = 0;
  clk_tz_long = 0;
  if (ini_open(3, "clock", st)) return;
  while (st[0] & UC_ST_STREAM) {
    uc_read(rec, INI_REC);
    if (!strcmp((char *)rec, "timezone")) {
      cpy(clk_tz, rec + 32, 63);
      // cut by the card (byte 111) or longer than this editor holds
      if (rec[111] || strlen(clk_tz) >= 63) clk_tz_long = 1;
    }
    else if (!strcmp((char *)rec, "ntp_server")) cpy(clk_ntp, rec + 32, 63);
    uc_status4(st);
  }
}

// the zone list entry of the current zone; ZONES - 1 = a typed one
static uint8_t zone_index(void) {
  uint8_t i;
  if (!clk_tz[0]) return 0;
  for (i = 0; i + 1 < ZONES; i++) if (!strcmp(clk_tz, zone_tz[i])) return i;
  return ZONES - 1;
}

#define CLK_ACT_Y 10
static uint8_t clk_act_n;

static const char *const clk_act[3] = { "Set the date and time", "Time zone", "NTP server" };

static void clock_actions(uint8_t sel) {
  uint8_t i;
  for (i = 0; i < clk_act_n; i++) {
    row(CLK_ACT_Y + i, "", clk_act[i]);
    put_multi_attr_xy(PAGE_X, CLK_ACT_Y + i, i == sel ? ATTR_SEL : ATTR_BODY, PAGE_W);
  }
}

static void page_clock(void) {
  uint8_t b[64];
  char line[40];
  char *o;
  uint32_t age = 0;
  uint8_t z, ok, bad = 0;
  page_clear();
  // CARDINFO 56: source, 57: seconds since the NTP answer, 61: zone not
  // understood. A failed read (ESC, error, old firmware): source unknown
  ok = !get_card_info(b);
  clk_w = 0; clk_src = 0;
  if (ok) {
    if (b[1] & 0x80) clk_w = 1;
    if (b[0] >= 3) { clk_src = b[56]; age = le32(b + 57); bad = b[61]; }
  }
  clock_ini();
  clk_ntp_on = 0;
  if (clk_w && strcmp(clk_ntp, "off")) clk_ntp_on = 1;
  if (!clk_src || clock_text(line)) strcpy(line, "-");
  line[10] = 0;
  row(3, "Date     ", line);
  row(4, "Time     ", line[0] == '-' ? "-" : line + 11);
  z = zone_index();
  if (clk_tz_long) row(5, "Zone     ", "(too long to show)");
  else row(5, "Zone     ", z == ZONES - 1 ? clk_tz : zone_name[z]);
  if (bad) row(8, "", "Zone not understood: CET");
  if (!clk_src) strcpy(line, "not set");
  else if (clk_src == 1) strcpy(line, "set by hand");
  else {
    strcpy(line, "NTP, ");
    if (age < 3600) { o = dec(line + 5, age / 60); strcpy(o, " min ago"); }
    else { o = dec(line + 5, age / 3600); strcpy(o, " h ago"); }
  }
  row(6, "Source   ", line);
  if (clk_w) row(7, "NTP      ", clk_ntp[0] ? clk_ntp : "pool.ntp.org");
  clk_act_n = clk_w ? 3 : 2;
  clock_actions(0xFF);
  if (!clk_ntp_on) row(CLK_ACT_Y + 3, "", "Lost when the card restarts");
}

static void clock_msg(const char *m) {
  row(19, "", m);
  footer("any key");
  wait_key();
}

// Digits per field: year 4, then 2 each (no 16-bit wrap)
static const uint8_t clk_digits[5] = { 4, 2, 2, 2, 2 };

static void clock_set(void) {
  char t[20];
  uint16_t v[5];
  uint8_t i, n = 0, dig = 0, r, bad = 0;
  const char *p;
  if (!clk_src || clock_text(t)) strcpy(t, "2026-01-01 12:00");
  row(16, "", "YYYY-MM-DD HH:MM");
  footer("CR set   ESC cancel");
  if (!input_line(PAGE_X, 17, 16, t, 17)) return;
  for (i = 0; i < 5; i++) v[i] = 0;
  for (p = t; *p && n < 5; p++) {
    if (*p >= '0' && *p <= '9') {
      dig++;
      if (dig > clk_digits[n]) bad = 1;
      else v[n] = v[n] * 10 + (uint16_t)(*p - '0');
    } else if (dig) { n++; dig = 0; }
  }
  if (dig) n++;
  if (n != 5) bad = 1;
  if (v[0] < 1980 || v[0] > 2107) bad = 1;
  if (v[1] < 1 || v[1] > 12) bad = 1;
  if (!bad && (v[2] < 1 || v[2] > days_in(v[0], (uint8_t)v[1]))) bad = 1;
  if (v[3] > 23 || v[4] > 59) bad = 1;
  if (bad) { clock_msg("Not a valid date and time"); return; }
  r = rtc_set(cmdRTCSETD, (uint8_t)v[2], (uint8_t)v[1], (uint8_t)(v[0] - 1980));
  if (!r) r = rtc_set(cmdRTCSETT, (uint8_t)v[3], (uint8_t)v[4], 0);
  clock_msg(r ? error_description : (clk_ntp_on ? "Set (NTP corrects it)" : "Set"));
}

static void zone_pick(void) {
  char tz[64];
  uint8_t od[3], ot[3];
  uint8_t i, k, cur, sel, r;
  cur = zone_index();
  sel = cur;
  page_clear();
  row(3, "Time zone:", "");
  footer("Up/Dn select   CR set   ESC back");
  for (;;) {
    for (i = 0; i < ZONES; i++) {
      put_multi_char_xy(PAGE_X, 5 + i, ' ', PAGE_W);
      put_multi_attr_xy(PAGE_X, 5 + i, i == sel ? ATTR_SEL : ATTR_BODY, PAGE_W);
      put_char_attr_xy(PAGE_X, 5 + i, i == cur ? '*' : ' ', i == sel ? ATTR_SEL : ATTR_BODY);
      put_str_xy(PAGE_X + 2, 5 + i, zone_name[i]);
    }
    k = wait_key();
    if (k == 0x1b) return;
    if (k == 0x12 && sel) sel--;
    else if (k == 0x11 && sel + 1 < ZONES) sel++;
    else if (k == 0x0d || k == 0x0a) break;
  }
  if (sel == ZONES - 1) {                   // a raw POSIX TZ string
    if (clk_tz_long) { row(18, "", "Too long: edit it on a PC"); footer("any key"); wait_key(); return; }
    strcpy(tz, clk_tz);
    row(18, "", "POSIX TZ, e.g. CET-1CEST,...");
    footer("CR ok   ESC cancel   SHIFT uppercase");
    if (!input_line(PAGE_X, 19, PAGE_W, tz, sizeof(tz)) || !tz[0]) return;
  } else strcpy(tz, zone_tz[sel]);
  // the card keeps UTC: the shown time follows the new zone. A clock set
  // by hand was most likely set in the old zone - offer to keep its time
  if (clk_src == 1 && clock_read(od, ot)) clk_src = 0;
  r = set_config("clock", "timezone", tz);
  row(21, "", r ? error_description : "Zone set");
  if (!r && clk_src == 1) {
    row(20, "", "Keep the time it showed? Y/N");
    footer("Y keep   any other key: new zone");
    k = wait_key();
    if (k == 'Y' || k == 'y') {
      r = rtc_set(cmdRTCSETD, od[0], od[1], od[2]);
      if (!r) r = rtc_set(cmdRTCSETT, ot[0], ot[1], ot[2]);
      row(21, "", r ? error_description : "Zone set, time kept");
    }
  }
  footer("any key");
  wait_key();
}

static void ntp_edit(void) {
  char v[64];
  uint8_t r;
  strcpy(v, clk_ntp);
  row(16, "", "Server (empty: pool.ntp.org,");
  row(17, "", "off: no NTP)");
  footer("CR ok   ESC cancel   SHIFT uppercase");
  if (!input_line(PAGE_X, 18, PAGE_W, v, sizeof(v))) return;
  if (!strcmp(v, clk_ntp)) return;          // unchanged: nothing written
  r = set_config("clock", "ntp_server", v); // empty deletes the key
  clock_msg(r ? error_description : "Saved: restart on Config");
}

// CR on the Clock page: Up/Down picks an action, CR runs it, ESC back
static void clock_focus(void) {
  uint8_t k, sel = 0;
  for (;;) {
    if (sel >= clk_act_n) sel = clk_act_n - 1;
    clock_actions(sel);
    footer("Up/Dn select   CR do it   ESC back");
    k = wait_key();
    if (k == 0x1b) return;
    if (k == 0x12 && sel) sel--;
    else if (k == 0x11 && sel + 1 < clk_act_n) sel++;
    else if (k == 0x0d || k == 0x0a) {
      if (sel == 0) clock_set();
      else if (sel == 1) zone_pick();
      else ntp_edit();
      page_clock();                         // the values may have changed
    }
  }
}

// ---- pages ----

// Page ids; the list shown is built at start from what this board has
#define PAGE_CARD 0
#define PAGE_WIFI 1              // Pico W boards
#define PAGE_SOUND 2             // Deluxe boards
#define PAGE_CONFIG 3            // holds "Restart the card"
#define PAGE_OPTIONS 4           // last: the advanced every-key editor
#define PAGE_CLOCK 5             // date, time, zone (every board)
#define PAGE_IDS 6
static const char *const page_name[PAGE_IDS] = { "Card", "WiFi", "Sound", "Config", "Options", "Clock" };
static const char *const page_keys[PAGE_IDS] = {
  "Up/Dn page   R refresh   ESC menu",
  "Up/Dn page   CR change network   ESC",
  "Up/Dn page   CR enter   ESC menu",
  "Up/Dn page   CR enter   ESC menu",
  "Up/Dn page   CR enter   ESC menu",
  "Up/Dn page   CR enter   ESC menu"
};
static uint8_t pages[PAGE_IDS];
static uint8_t pages_n;

static void draw_page(uint8_t id) {
  if (id == PAGE_CARD) page_card();
  else if (id == PAGE_WIFI) page_wifi();
  else if (id == PAGE_SOUND) page_sound();
  else if (id == PAGE_CONFIG) page_config();
  else if (id == PAGE_CLOCK) page_clock();
  else page_options();
  footer(page_keys[id]);
}

static void draw_list(uint8_t sel) {
  uint8_t i;
  for (i = 0; i < pages_n; i++) {
    put_multi_char_xy(LIST_X, 3 + i, ' ', LIST_W);
    put_multi_attr_xy(LIST_X, 3 + i, i == sel ? ATTR_SEL : ATTR_BODY, LIST_W);
    put_str_xy(LIST_X + 1, 3 + i, page_name[pages[i]]);
  }
}

// WiFi: unless WIFISTATUS says NOT_SUPPORTED (a failed read, 0xFF, is not
// proof - the page then shows "-"). Sound: a Deluxe board (CARDINFO)
static void build_pages(void) {
  uint8_t b[64];
  pages_n = 0;
  pages[pages_n++] = PAGE_CARD;
  if (get_wifi_status() != WIFI_STATUS_NOT_SUPPORTED) pages[pages_n++] = PAGE_WIFI;
  if (!get_card_info(b) && (b[1] & 1)) pages[pages_n++] = PAGE_SOUND;
  pages[pages_n++] = PAGE_CLOCK;
  pages[pages_n++] = PAGE_CONFIG;
  pages[pages_n++] = PAGE_OPTIONS;
}

void main(void) {
  uint8_t k, sel = 0, id;

  machine_mode_700();
  console_init();
  // the frame first: CARDINFO (in build_pages) may take seconds on its
  // first f_getfree of a large card, the old screen must not linger
  draw_frame();
  row(3, "", "Reading the card...");
  build_pages();
  draw_list(sel);
  draw_page(pages[sel]);
  for (;;) {
    k = wait_key();
    if (k == 0x1b) {                   // back to the boot menu
      mount_entry("@menu");
      beep();                          // as the explorer's F5
      read_and_execute();
    }
    if (k == 0x12 && sel) { sel--; draw_list(sel); draw_page(pages[sel]); continue; }
    if (k == 0x11 && sel + 1 < pages_n) { sel++; draw_list(sel); draw_page(pages[sel]); continue; }
    id = pages[sel];
    if (id == PAGE_CARD) { if (k == 'R' || k == 'r') draw_page(id); continue; }
    if (k != 0x0d && k != 0x0a) continue;
    if (id == PAGE_WIFI) wifi_change();
    else if (id == PAGE_SOUND) sound_focus();
    else if (id == PAGE_CONFIG) config_focus();
    else if (id == PAGE_CLOCK) clock_focus();
    else options_focus();
    draw_page(id);
  }
}
