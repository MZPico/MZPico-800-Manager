// MZPico setup: the card's settings, started from the boot menu (S) as
// the embedded @setup program. A separate program (like the explorer) so
// it can grow towards editing the whole mzpico.ini without costing the
// boot menu: the firmware keeps only [menu]/[explorer] in RAM, so editing
// other sections means reading the ini file on the card and writing back
// through SETCONFIG.
//
// The pages of settings are forms the card composes (FORM): this program
// only draws their rows and edits them, so more settings cost no room here.
//
// Like a PC's BIOS setup: the card keeps every change in memory (its draft,
// open from FORM PAGES on) and writes mzpico.ini on Save only (the Exit
// page). "*" in the title = something is unsaved, "*" before a page's name =
// on that page.
//
// Screen (explorer style): title bar, a page list on the left, the page on
// the right, the page's keys in the footer. Cursor up/down picks a page,
// the letters in the footer act on it, ESC goes to the Exit page: that one
// saves, restarts and leads back to the boot menu, nothing else does.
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

// The page list as the card sends it (FORM PAGES). The kind picks the code
// here; K_FORM is a page this program knows only as a form: a list of
// settings, edited by form_run
#define K_CARD 0
#define K_WIFI 1                 // Pico W boards
#define K_SOUND 2                // Deluxe boards
#define K_CLOCK 5                // date, time, zone
#define K_FORM 6
#define K_EXIT 7                 // save, restart, leave
#define MAX_PAGES 12             // Deluxe W has 12; a ROWS header has bits for 12
typedef struct { uint8_t kind; char name[9]; } PAGE;     // 10 bytes, as sent
static PAGE pages[MAX_PAGES];
static uint8_t pages_n;

// The pages with changes that mzpico.ini does not have yet, a bit per entry
// of the page list: 0-7, 8-15
static uint8_t un_lo, un_hi;
static uint8_t unsaved;          // any at all
static uint8_t loaded;           // whole settings were loaded: once saved they need a restart
static uint8_t restart_due;      // ... and they were saved

// The column before the names in the page list
static void stars(void) {
  uint8_t i, b = 1, m = un_lo;
  for (i = 0; i < pages_n; i++) {
    if (i == 8) { b = 1; m = un_hi; }
    // (a string: put_multi_char_xy with a count of 1 fills all of the memory)
    put_str_xy(LIST_X, 3 + i, (m & b) ? "*" : " ");
    b <<= 1;
  }
}

// Has the page of this kind a star?
static uint8_t starred(uint8_t kind) {
  uint8_t i, b = 1, m = un_lo;
  for (i = 0; i < pages_n; i++) {
    if (i == 8) { b = 1; m = un_hi; }
    if (pages[i].kind == kind) return m & b;
    b <<= 1;
  }
  return 0;
}

static void title(void) {
  put_multi_char_xy(26, 0, ' ', 3);
  put_multi_attr_xy(26, 0, ATTR_BODY, 3);
  put_str_attr_xy(14, 0, "MZPico Setup", 0x70);
  put_char_attr_xy(13, 0, 0xfe, 0x01);
  if (unsaved) {
    put_str_attr_xy(26, 0, " *", 0x70);
    put_char_attr_xy(28, 0, 0xfd, 0x01);
  } else put_char_attr_xy(26, 0, 0xfd, 0x01);
}

// What the card's last answer says about unsaved changes
static void mark(uint8_t lo, uint8_t hi) {
  if (lo == un_lo && hi == un_hi) return;
  un_lo = lo;
  un_hi = hi;
  unsaved = lo | hi;
  if (!unsaved) loaded = 0;
  title();
  stars();
}

// The end of a command that changes or saves: its error, or in status bytes
// 2 and 3 the pages with unsaved changes
static uint8_t changed(void) {
  uint8_t st[4];
  uint8_t r;
  uc_status4(st);
  r = check_error(st);
  if (!r) mark(st[2], st[3]);
  return r;
}

// SETCONFIG: one key of the card's draft ("" deletes it, key "*" the section)
static uint8_t change_key(const char *section, const char *key, const char *value) {
  uc_cmd(cmdX_SETCONFIG); uc_wstr(section); uc_wstr(key); uc_wstr(value);
  return changed();
}

// WIFISET: the Pico leaves its network and joins this one (empty password
// = open network); both are an unsaved change. An error: nothing happened
static uint8_t wifi_set(const char *ssid, const char *pass) {
  uc_cmd(cmdX_WIFISET); uc_wstr(ssid); uc_wstr(pass);
  return changed();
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
  // a label as wide as the panel or wider (a raw ini key can have 31
  // characters): its first PAGE_W characters, and no value beside it
  if (ln >= PAGE_W) {
    strncpy(v, label, PAGE_W); v[PAGE_W] = 0;
    put_str_attr_xy(PAGE_X, y, v, ATTR_LABEL);
    return;
  }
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
  title();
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

// ---- forms: pages the card composes (FORM 0xB2; the record layouts are
// in the firmware's setup_form.hpp) ----
// A page is a list of rows. The card sends each row as the text to show,
// with a widget and flags; everything else about the row under the cursor
// (its ini section and key, the text an editor starts with, the two help
// lines) comes with FIELD when the cursor gets there. A change goes back
// with SET: the card checks it, keeps it in its draft and answers with the
// message to show and the row to select. Nothing about the ini keys is
// known here, so a new page of settings costs no room in this program.

#define cmdX_FORM 0xB2
#define OP_PAGES 0
#define OP_ROWS 1
#define OP_FIELD 2
#define OP_SET 3
#define OP_SAVE 5                // writes the draft
#define OP_DISCARD 6             // drops it; n = 1: Setup is left
#define A_SET 0                  // SET: write the value ("" deletes the key)
#define A_NEXT 1                 // a toggle flips, a choice steps
#define A_DEFAULT 2              // the key goes: back to its default
#define A_PROBE 3                // may this new key be added?

#define W_INFO 0                 // text; num = how much of it is the label
#define W_TOGGLE 1
#define W_CHOICE 2
#define W_NUMBER 3
#define W_PORT 4
#define W_TEXT 5
#define W_FILE 6                 // a path: the file picker's row
#define W_SLIDER 7               // num = the level, 0-100
#define W_ACTION 8
#define W_LINK 9                 // opens the page its key names
#define W_ADD 10                 // "Add a ..."

#define RF_DIM 0x01              // list row in the label colour (a default)
#define RF_PAN 0x02              // slider: left-right
#define RF_EMPTY 0x02            // a W_FILE row: DEL empties it (a drive), the footer says so
#define RF_SET 0x04              // the ini defines the key
#define RF_LOCK 0x08             // not editable: the edit text says why
#define RF_LIVE 0x10             // applies at once
#define RF_ADV 0x20              // advanced
#define RF_PROT 0x40             // the menu needs it
#define RF_RAW 0x80              // not in the catalog

#define MAX_ROWS 30
typedef struct { uint8_t widget; uint8_t flags; uint8_t y; uint8_t num; char text[29]; } FROW;   // 33 bytes, as sent
static FROW rows[MAX_ROWS];
static uint8_t rows_n;
static uint8_t form_st;          // status byte 0 of the last FORM command
static uint8_t form_list_page;   // the loaded page is a scrolling list (else rows sit at their y)

// The FIELD record of the row under the cursor; INI records (the Clock
// page) share the buffer
static uint8_t cur[194];
#define C_WIDGET 0
#define C_FLAGS 1
#define C_AUX 3
#define C_SEC 8
#define C_KEY 40
#define C_EDIT 72
#define C_LINE1 136
#define C_LINE2 165
#define CS(off) ((char *)cur + (off))

// The SET result: code (0 done, 1 refused), row to select, msg[29], name[32]
static uint8_t res[63];
#define R_MSG 2
#define R_NAME 31
#define RS(off) ((char *)res + (off))

#define L_Y 4                    // first list row
#define L_ROWS 14                // rows 4..17
#define DESC_Y 19
#define MSG_Y 20
#define ASK_Y 21

static void msg(const char *t) { row(MSG_Y, "", t); }

static void any_key(void) {
  footer("any key");
  wait_key();
}

static uint8_t ask(const char *q) {
  uint8_t k;
  row(ASK_Y, "", q);
  footer("Y yes   any other key no");
  k = wait_key();
  row(ASK_Y, "", "");
  return k == 'Y' || k == 'y';
}

static uint8_t is_del(uint8_t k) { return k == 0x60 || k == 0x10 || k == 0x7f || k == 0x08; }

static uint8_t form_cmd(uint8_t op, uint8_t n, const char *page, const char *sec, const char *key, const char *val) {
  uint8_t st[4];
  uc_cmd(cmdX_FORM);
  uc_wr(op);
  uc_wr(n);
  uc_wstr(page); uc_wstr(sec); uc_wstr(key); uc_wstr(val);
  uc_status4(st);
  form_st = st[0];
  return check_error(st);
}

// SAVE / DISCARD
static uint8_t draft_cmd(uint8_t op, uint8_t n) {
  uc_cmd(cmdX_FORM);
  uc_wr(op);
  uc_wr(n);
  uc_wstr(""); uc_wstr(""); uc_wstr(""); uc_wstr("");
  return changed();
}

static uint8_t form_more(void) {
  uint8_t st[4];
  uc_status4(st);
  form_st = st[0];
  return st[0] & UC_ST_STREAM;
}

// The rows of a page; its title (if it has one) goes to row 3.
// Nonzero: the card refused (error_description)
static uint8_t form_load(const char *page) {
  rows_n = 0;
  form_list_page = 0;
  if (form_cmd(OP_ROWS, 0, page, "", "", "")) return 1;
  if (!(form_st & UC_ST_STREAM)) return 0;
  uc_read(cur, sizeof(FROW));                 // the header: version, flags, count, unsaved pages, title
  form_list_page = cur[1] & 1;
  mark(cur[3], cur[1] >> 4);
  if (cur[4]) row(3, "", CS(4));
  while (form_more() && rows_n < MAX_ROWS) uc_read((uint8_t *)&rows[rows_n++], sizeof(FROW));
  return 0;
}

static uint8_t form_field(const char *page, uint8_t i) {
  if (form_cmd(OP_FIELD, i, page, "", "", "")) return 1;
  uc_read(cur, sizeof(cur));
  return 0;
}

static void list_row(uint8_t y, const char *text, uint8_t attr) {
  char v[PAGE_W + 1];
  strncpy(v, text, PAGE_W); v[PAGE_W] = 0;
  put_multi_char_xy(PAGE_X, y, ' ', PAGE_W);
  put_multi_attr_xy(PAGE_X, y, attr, PAGE_W);
  put_str_xy(PAGE_X, y, v);
}

// A list page: the window of L_ROWS rows from top; sel = the row with the
// cursor (0xFF: none). A default (not in the file) shows in the label color
static void form_list(uint8_t sel, uint8_t top) {
  uint8_t i, y, a;
  for (y = 0; y < L_ROWS; y++) {
    i = top + y;
    if (i >= rows_n) { list_row(L_Y + y, "", ATTR_BODY); continue; }
    a = ATTR_BODY;
    if (rows[i].flags & RF_DIM) a = ATTR_LABEL;
    if (i == sel) a = ATTR_SEL;
    list_row(L_Y + y, rows[i].text, a);
  }
}

static void snd_row(uint8_t i, uint8_t focus);

// A page whose rows sit at their own screen rows
static void form_fixed(void) {
  uint8_t i;
  FROW *r;
  for (i = 0; i < rows_n; i++) {
    r = &rows[i];
    if (r->widget == W_SLIDER) { snd_row(i, 0); continue; }
    row(r->y, "", r->text);
    if (r->num) put_multi_attr_xy(PAGE_X, r->y, ATTR_LABEL, r->num);
  }
}

// A whole page as the page list shows it (no cursor in it)
static void form_page(const char *page) {
  page_clear();
  if (form_load(page)) { row(3, "", error_description); return; }
  if (form_list_page) form_list(0xFF, 0); else form_fixed();
}

static uint8_t f_sel, f_top;     // the cursor and the window of the list being browsed

static void form_goto(uint8_t i) {
  f_sel = i;
  if (f_sel < f_top) f_top = f_sel;
  if (f_sel >= f_top + L_ROWS) f_top = f_sel - L_ROWS + 1;
}

// The cursor in a list page: Up/Down move it, the whole value and the
// description of its row show below the list. Returns the key that asks
// for something - ESC, CR (0x0d) or DEL (0x7f) - with cur = that row.
// keys: the footer, 0 = what the row can do
static uint8_t form_browse(const char *page, const char *keys) {
  uint8_t k;
  for (;;) {
    if (!rows_n) return 0x1b;
    if (f_sel >= rows_n) f_sel = rows_n - 1;
    form_goto(f_sel);
    form_list(f_sel, f_top);
    if (form_field(page, f_sel)) { msg(error_description); any_key(); return 0x1b; }
    row(DESC_Y - 1, "", CS(C_LINE1));
    row(DESC_Y, "", CS(C_LINE2));
    if (cur[C_WIDGET] == W_FILE && (cur[C_FLAGS] & RF_EMPTY)) footer("Up/Dn  CR pick  DEL empty   ESC");
    else if (keys) footer(keys);
    else if (cur[C_WIDGET] == W_ACTION) footer("Up/Dn select   CR do it   ESC back");
    else footer("Up/Dn  CR edit  DEL default  ESC");
    k = wait_key_idle();
    if (k == 0x12 && f_sel) { f_sel--; msg(""); continue; }
    if (k == 0x11 && f_sel + 1 < rows_n) { f_sel++; msg(""); continue; }
    if (k == 0x1b) return k;
    if (k == 0x0d || k == 0x0a) return 0x0d;
    if (is_del(k)) return 0x7f;
  }
}

// SET for the row `key` of cur's section; shows the card's message, loads
// the rows again and follows the row. Nonzero: nothing was written
static uint8_t form_set(const char *page, uint8_t act, const char *key, const char *val) {
  char said[30];
  uint8_t i;
  said[0] = 1;                         // no message: the first one is shown, an empty one too
  said[1] = 0;
  for (;;) {
    if (form_cmd(OP_SET, act, page, CS(C_SEC), key, val)) { msg(error_description); return 1; }
    uc_read(res, sizeof(res));
    // the same text drawn again and again would flicker
    if (strcmp(said, RS(R_MSG))) { strcpy(said, RS(R_MSG)); msg(said); }
    if (res[0] != 2) break;
    // not finished (a file being checked, files being received): again, with
    // "+". ESC gives it up. inkey() needs some ten looks at the keyboard to
    // believe a key: with one per round a short press would be missed
    if (val[0] != '+') footer("ESC stop");
    val = "+";
    for (i = 0; i < 12; i++) if (inkey() == 0x1b) val = "";
  }
  if (res[0]) return 1;
  if (form_load(page)) {
    // the change is made, but which page has it now came with the rows: a bit
    // of no page keeps "unsaved" until the card is asked again
    mark(un_lo, un_hi | 0x80);
    msg(error_description);
    return 1;
  }
  if (res[1] != 0xFF) form_goto(res[1]);
  return 0;
}

static void ask_clear(void) {
  row(ASK_Y - 1, "", "");
  row(ASK_Y, "", "");
}

// A raw key; one that already exists (catalog or file, any case) is not
// added twice: the cursor goes to it
static void form_add(const char *page) {
  char name[32];
  char v[64];
  name[0] = 0; v[0] = 0;
  footer("CR ok   ESC cancel   SHIFT uppercase");
  row(ASK_Y - 1, "Key name:", "");
  if (!input_line(PAGE_X, ASK_Y, PAGE_W, name, sizeof(name)) || !name[0] || strchr(name, '=')) { ask_clear(); return; }
  if (form_cmd(OP_SET, A_PROBE, page, CS(C_SEC), name, "")) { ask_clear(); msg(error_description); return; }
  uc_read(res, sizeof(res));
  if (res[0]) {
    ask_clear();
    msg(RS(R_MSG));
    if (res[1] != 0xFF) form_goto(res[1]);
    return;
  }
  row(ASK_Y - 1, "Value:", "");
  if (!input_line(PAGE_X, ASK_Y, PAGE_W, v, sizeof(v)) || !v[0]) { ask_clear(); return; }
  ask_clear();
  form_set(page, A_SET, name, v);
}

// ---- the file picker (FORM op 4; the firmware's setup_picker.hpp) ----
// A W_FILE row's value is picked from sd:/ and flash:/. The card sorts and
// filters (by what the row accepts, cur[C_AUX]) and sends one window of 14
// entries; the window's first and last names are how the next one is asked
// for, so a directory of any size costs the same here. The directory is
// kept with its slash ("sd:/games/"; "" = the list of volumes, where the
// row's special values like @menu also sit), so a value is pk_dir + name.

#define OP_DIR 4
#define PK_FIRST 0               // modes: the first window,
#define PK_AFTER 1               // the entries after the named one,
#define PK_BEFORE 2              // before it,
#define PK_AT 3                  // from it on,
#define PK_JUMP 4                // from the first name that begins with the text
#define PK_UP 0                  // kinds: "..",
#define PK_DIR 1
#define PK_FILE 2
#define PK_AUTO 3                // (asking: the card finds out)
#define PH_DIRS 1                // header flags: a directory can be picked,
#define PH_PREV 2                // there is more before the window,
#define PH_NEXT 4                // and after it
#define PK_WIN 14
#define PK_NAME_W 21             // name columns of a row (then '/' or the size)

typedef struct { uint8_t kind; char size[6]; char name[60]; } PKENT;   // 67 bytes, as sent
static PKENT pk_ent[PK_WIN];
static uint8_t pk_hdr[67];       // version, flags, count, cursor, hint[29], message[29]
static char pk_dir[64];          // stays between visits: the next row starts where this one picked
static char pk_name[64];
static char pk_acc[2];
static uint8_t pk_n, pk_flags, pk_sel;

// One window: 0 = loaded, 1 = error (error_description), 2 = a jump found
// nothing (the window stays)
static uint8_t pk_load(uint8_t mode, uint8_t kind, const char *name) {
  if (form_cmd(OP_DIR, mode | (kind << 4), pk_dir, pk_acc, name, "")) return 1;
  if (!(form_st & UC_ST_STREAM)) { strcpy(error_description, "No answer"); return 1; }
  uc_read(pk_hdr, sizeof(pk_hdr));
  if (!pk_hdr[2]) return 2;
  pk_n = 0;
  while (form_more() && pk_n < PK_WIN) uc_read((uint8_t *)&pk_ent[pk_n++], sizeof(PKENT));
  pk_flags = pk_hdr[1];
  pk_sel = pk_hdr[3];
  if (pk_sel >= pk_n) pk_sel = 0;
  msg((char *)pk_hdr + 33);
  return 0;
}

// A window, whatever happens: after an error (a directory that is gone, no
// card) the first window of the directory, then the volumes
static void pk_go(uint8_t mode, uint8_t kind, const char *name) {
  if (pk_load(mode, kind, name) != 1) return;
  if (pk_load(PK_FIRST, 0, "")) {
    pk_dir[0] = 0;
    // not even the volumes: an empty window. The old one's names belong to
    // the directory that was left, a pick would lose their path
    if (pk_load(PK_FIRST, 0, "")) { pk_n = 0; pk_flags = 0; pk_sel = 0; }
  }
  msg(error_description);
}

static void pk_draw(void) {
  char line[PAGE_W + 1];
  uint8_t i, n, a;
  PKENT *e;
  row(2, "", (char *)pk_hdr + 4);
  if (pk_flags & PH_PREV) put_char_attr_xy(PAGE_X + PAGE_W - 2, 2, '<', ATTR_LABEL);
  if (pk_flags & PH_NEXT) put_char_attr_xy(PAGE_X + PAGE_W - 1, 2, '>', ATTR_LABEL);
  // the directory: its end when it is longer than the panel
  n = strlen(pk_dir);
  if (!n) row(3, "", "Volumes:");
  else if (n > PAGE_W) row(3, "", pk_dir + n - PAGE_W);
  else row(3, "", pk_dir);
  for (i = 0; i < PK_WIN; i++) {
    if (i >= pk_n) { list_row(L_Y + i, "", ATTR_BODY); continue; }
    e = &pk_ent[i];
    memset(line, ' ', PAGE_W); line[PAGE_W] = 0;
    n = strlen(e->name);
    if (n > PK_NAME_W) n = PK_NAME_W;
    memcpy(line, e->name, n);
    a = ATTR_BODY;
    if (e->kind != PK_FILE) { line[n] = '/'; a = ATTR_LABEL; }
    else if (e->size[0]) memcpy(line + PAGE_W - 5, e->size, 5);
    if (i == pk_sel) a = ATTR_SEL;
    list_row(L_Y + i, line, a);
  }
  // a name longer than its row, whole
  e = &pk_ent[pk_sel];
  n = 0;
  if (pk_n) n = strlen(e->name);
  if (n > PK_NAME_W) row(DESC_Y - 1, "", e->name); else row(DESC_Y - 1, "", "");
  if (n > PAGE_W) row(DESC_Y, "", e->name + PAGE_W); else row(DESC_Y, "", "");
}

// Out of pk_dir: the cursor goes to the directory that was left
static void pk_up(void) {
  uint8_t n = strlen(pk_dir);
  if (!n) return;
  pk_dir[--n] = 0;                           // its slash
  while (n && pk_dir[n - 1] != '/') n--;
  strcpy(pk_name, pk_dir + n);
  pk_dir[n] = 0;
  pk_go(PK_AT, PK_DIR, pk_name);
}

// Into the directory under the cursor; one that does not open is left again
static void pk_enter(PKENT *e) {
  uint8_t n = strlen(pk_dir);
  if (n + strlen(e->name) + 1 > 63) { msg("Too deep to use"); return; }
  strcpy(pk_dir + n, e->name);
  strcat(pk_dir, "/");
  if (pk_load(PK_FIRST, 0, "") != 1) return;
  pk_dir[n] = 0;
  pk_go(PK_FIRST, 0, "");
  msg(error_description);
}

// The picker for the W_FILE row in cur. v: the row's value, and the choice
// when 1 is returned ("" = none); 0 = cancelled. Draws over rows 2-21 of
// the page: the caller loads its page again.
// Up/Down and Left/Right (a window) move, CR opens a directory or takes a
// file, F1 takes the directory under the cursor (rows that accept one), F2
// types a path (a file that does not exist yet), DEL = none, a letter or
// digit jumps to the first name beginning with it, ESC cancels.
static uint8_t pick_file(char *v) {
  uint8_t k, r = 0;
  char *p;
  PKENT *e;
  pk_acc[0] = '0' + cur[C_AUX];
  pk_acc[1] = 0;
  page_clear();
  // start at the current value; a row without one starts where the last
  // pick was
  p = strrchr(v, '/');
  if (p) {
    strcpy(pk_name, p + 1);
    strcpy(pk_dir, v);
    pk_dir[(uint8_t)(p - v) + 1] = 0;
    pk_go(PK_AT, PK_AUTO, pk_name);
  } else if (v[0]) {
    pk_dir[0] = 0;
    pk_go(PK_AT, PK_AUTO, v);
  } else pk_go(PK_FIRST, 0, "");
  key_release();                             // the CR that opened the picker
  for (;;) {
    pk_draw();
    if (pk_flags & PH_DIRS) footer("CR ok F1 folder F2 type DEL none ESC");
    else footer("CR ok   F2 type   DEL none   ESC");
    // inkey, not wait_key: a held cursor key repeats
    while (!(k = inkey()));
    e = &pk_ent[pk_sel];
    if (k == 0x1b) break;
    if (k == 0x12) {                         // up: at the top, the window before
      if (pk_sel) pk_sel--;
      else if (pk_flags & PH_PREV) pk_go(PK_BEFORE, e->kind, e->name);
      continue;
    }
    if (k == 0x11) {
      if (pk_sel + 1 < pk_n) pk_sel++;
      else if (pk_flags & PH_NEXT) pk_go(PK_AFTER, e->kind, e->name);
      continue;
    }
    if (k == 0x14) {                         // left: a window back
      if (pk_flags & PH_PREV) pk_go(PK_BEFORE, pk_ent[0].kind, pk_ent[0].name);
      pk_sel = 0;
      continue;
    }
    if (k == 0x13) {
      if (pk_flags & PH_NEXT) pk_go(PK_AFTER, pk_ent[pk_n - 1].kind, pk_ent[pk_n - 1].name);
      else if (pk_n) pk_sel = pk_n - 1;
      continue;
    }
    if (k == 0x0d || k == 0x0a) {
      key_release();
      if (!pk_n) continue;
      if (e->kind == PK_UP) { pk_up(); continue; }
      if (e->kind == PK_DIR) { pk_enter(e); continue; }
      strcpy(v, pk_dir);
      strcat(v, e->name);
      r = 1;
      break;
    }
    if (k == 1) {                            // F1: this directory is the value
      if (!(pk_flags & PH_DIRS)) continue;
      if (!pk_n || e->kind != PK_DIR || !pk_dir[0]) { msg("Put the cursor on a folder"); continue; }
      strcpy(v, pk_dir);
      strcat(v, e->name);
      r = 1;
      break;
    }
    if (k == 2) {                            // F2: typed, starting in this directory
      if (pk_dir[0]) strcpy(v, pk_dir);
      row(ASK_Y - 1, "Path:", "");
      footer("CR ok   ESC cancel   SHIFT uppercase");
      k = input_line(PAGE_X, ASK_Y, PAGE_W, v, 64);
      ask_clear();
      if (!k) continue;
      r = 1;
      break;
    }
    if (is_del(k)) { v[0] = 0; r = 1; break; }
    if (k > 0x7a) continue;
    if (k >= 'a' || (k >= 'A' && k <= 'Z') || (k >= '0' && k <= '9')) {
      pk_name[0] = k;
      pk_name[1] = 0;
      pk_go(PK_JUMP, 0, pk_name);
    }
  }
  page_clear();
  return r;
}

static void form_run(const char *page);
static void all_settings(void);
static void config_check(const char *page);
static void fw_install(const char *page);
static void val3(char *o, uint8_t v);

// A list page of settings on its own: the cursor in it until ESC. "ini" is
// the every-key editor, whose rows are whole sections
static void form_open(const char *page) {
  if (!strcmp(page, "ini")) { all_settings(); return; }
  page_clear();
  if (form_load(page)) { msg(error_description); any_key(); return; }
  f_sel = 0; f_top = 0;
  form_run(page);
}

// CR on a link row: the page its key names, then back to this one where
// the cursor was (the rows are read again: the other page may change them)
static void form_link(const char *page) {
  char sub[32];
  uint8_t sel = f_sel, top = f_top;
  strcpy(sub, CS(C_KEY));
  form_open(sub);
  page_clear();
  form_load(page);
  f_sel = sel; f_top = top;
}

// CR on the row in cur
static void form_edit(const char *page) {
  char v[64];
  uint8_t w = cur[C_WIDGET], k;
  if (cur[C_FLAGS] & RF_LOCK) { msg(CS(C_EDIT)); return; }
  if (w == W_LINK) { form_link(page); return; }
  if (w == W_ADD) { form_add(page); return; }
  if (w == W_ACTION) {
    if (!strcmp(CS(C_KEY), "check")) { config_check(page); return; }
    if (!strcmp(CS(C_KEY), "install")) { fw_install(page); return; }
    // whole settings into the unsaved changes; its question, if there is one
    if (CS(C_EDIT)[0]) { if (!ask(CS(C_EDIT))) return; }
    if (!form_set(page, A_SET, CS(C_KEY), "")) loaded = unsaved;
    return;
  }
  if (w == W_TOGGLE || w == W_CHOICE) { form_set(page, A_NEXT, CS(C_KEY), ""); return; }
  if (w < W_NUMBER || w > W_FILE) return;
  strcpy(v, CS(C_EDIT));
  if (w == W_FILE) {
    // picked, not typed. The picker drew over the page: form_set loads it
    // again, and so does this when nothing was written
    k = 1;
    if (pick_file(v)) {
      if (strcmp(v, CS(C_EDIT))) k = form_set(page, A_SET, CS(C_KEY), v);
    }
    if (k) form_load(page);
    else if (res[R_NAME]) {                  // the card made a page for it (a new menu entry): open it
      strcpy(CS(C_KEY), RS(R_NAME));
      form_link(page);
    }
    return;
  }
  row(ASK_Y - 1, CS(C_KEY), "");
  footer("CR ok   ESC cancel   SHIFT uppercase");
  k = input_line(PAGE_X, ASK_Y, PAGE_W, v, sizeof(v));
  ask_clear();
  if (!k || !strcmp(v, CS(C_EDIT))) return;   // unchanged (an unset key stays unset)
  form_set(page, A_SET, CS(C_KEY), v);
}

// The cursor in a list page of settings: CR edits the row, DEL takes the
// key out of the file (its default applies), ESC leaves
static void form_run(const char *page) {
  uint8_t k;
  for (;;) {
    k = form_browse(page, 0);
    if (k == 0x1b) return;
    if (k == 0x0d) { form_edit(page); continue; }
    if (cur[C_WIDGET] == W_ADD || !(cur[C_FLAGS] & RF_SET)) continue;
    if (cur[C_FLAGS] & RF_LOCK) { msg(CS(C_EDIT)); continue; }
    // a link row that is in the file is a thing of its own (a menu entry):
    // DEL removes it, after its question
    if (cur[C_WIDGET] == W_LINK) { if (!ask(CS(C_EDIT))) continue; }
    form_set(page, A_DEFAULT, CS(C_KEY), "");
  }
}

// ---- Card page: what the card is and holds (rows from the card) ----

static void page_card(void) { form_page("card"); }

// ---- WiFi page ----

static const char *const wifi_state_text[] = {
  "starting", "starting", "connecting", "connected", "disconnected", "failed"
};

static void page_wifi(void) {
  char line[40];
  uint8_t st, fl;

  page_clear();
  fl = get_wifi_ssid(line);
  row(3, "Network  ", line[0] ? line : "-");
  st = get_wifi_status();
  // the stored password was scrambled by another card (the SD card or the
  // ini came from it): this one cannot read it and did not try to connect
  if (fl & 1) {
    row(4, "State    ", "password needed");
    row(7, "", "Stored password unreadable");
    row(8, "", "(saved by another card?)");
    row(9, "", "CR: network, enter it again");
    return;
  }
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
// joins it at once. Waits up to ~60 s for the outcome; ESC stops waiting (the
// Pico keeps trying). It is an unsaved change like any other. The firmware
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
  if (i) { row(11, "", error_description); any_key(); return; }
  footer("ESC stop waiting");
  row(11, "", "Connecting...");
  for (t = 0; t < 240; t++) {          // ~0.25 s per check
    for (i = 0; i < 250; i++) if (inkey() == 0x1b) t = 250;
    st = get_wifi_status();
    // CONNECTED only once the Pico has dropped the old network
    if (st == WIFI_STATUS_ERROR || (st == WIFI_STATUS_CONNECTED && t >= 4)) break;
  }
  if (st == WIFI_STATUS_CONNECTED && !wifi_ip_text(line)) {
    row(12, "IP       ", line);
    row(11, "", "Connected");
    if (starred(K_WIFI)) row(14, "", "Not saved yet: see Exit");
  }
  else row(11, "", st == WIFI_STATUS_ERROR ? "Failed: check name/password" : "Still connecting");
  any_key();
}

// ---- Exit page: save, discard, restart, leave ----

#define cmdX_RESTART    0x91

// Its actions, in screen order (only the possible ones)
#define ACT_RESTART 0
#define ACT_SAVE 1               // these four while something is unsaved
#define ACT_SAVE_RS 2
#define ACT_DISCARD 3
#define ACT_SAVE_EX 4
#define ACT_EXIT 5
#define ACT_Y 8                  // first action row
static uint8_t act[5];
static uint8_t act_n;

static const char *act_text(uint8_t a) {
  if (a == ACT_SAVE) return "Save";
  if (a == ACT_SAVE_EX) return "Save and exit";
  if (a == ACT_EXIT) return unsaved ? "Exit, do not save" : "Exit to the boot menu";
  if (a == ACT_SAVE_RS) return "Save and restart";
  if (a == ACT_DISCARD) return "Discard changes";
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

// What Save or Discard did, shown once on the Exit page
static const char *exit_note;

// With something unsaved a restart is "Save and restart", or a discard first
static void page_exit(void) {
  page_clear();
  act_n = 0;
  if (unsaved) {
    row(3, "", "Unsaved changes on the pages");
    row(4, "", "marked with * in the list.");
    act[act_n++] = ACT_SAVE_EX;
    act[act_n++] = ACT_SAVE_RS;
    act[act_n++] = ACT_SAVE;
    act[act_n++] = ACT_DISCARD;
    act[act_n++] = ACT_EXIT;
  } else {
    row(3, "", "Nothing to save.");
    if (restart_due) {
      row(4, "", "The loaded settings are used");
      row(5, "", "after a restart.");
      act[act_n++] = ACT_RESTART;
    }
    act[act_n++] = ACT_EXIT;
    if (!restart_due) act[act_n++] = ACT_RESTART;
  }
  draw_actions(0xFF);
  row(19, "Devices, RAM disks and ports", "");
  row(20, "change with a restart.", "");
  if (exit_note) row(17, "", exit_note);
  exit_note = 0;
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

// ---- INICHECK 0xB3 (firmware 0.8.0+): the card test-parses the
// mzpico.ini its next start will load - with the unsaved changes - and
// streams what is wrong with it, errors first (the firmware's ini_check.hpp) ----

#define cmdX_INICHECK 0xB3
#define CK_MAX 16                // the card sends at most 16
#define CK_ERROR 2               // sev: the card will not start, or the menu is lost
#define CK_WIN 5                 // problems on the screen, three rows each
#define CK_Y 4                   // first row of the first one
#define ATTR_ERR 0x72            // white on red
typedef struct { uint8_t sev; uint8_t code; char sec[16]; char key[20]; char line1[29]; char line2[29]; } CKREC;   // 96 bytes, as sent
static CKREC ck[CK_MAX];
static uint8_t ck_n, ck_err;     // problems, and how many of them are errors (they come first)

// Nonzero: the card cannot tell (error_description) - older firmware
static uint8_t ck_load(void) {
  uint8_t st[4];
  uint8_t r;
  ck_n = 0;
  ck_err = 0;
  uc_cmd(cmdCLOSE);                    // it refuses while a file is open
  uc_cmd(cmdX_INICHECK);
  uc_status4(st);
  r = check_error(st);
  if (r) return r;
  while ((st[0] & UC_ST_STREAM) && ck_n < CK_MAX) {
    uc_read((uint8_t *)&ck[ck_n], sizeof(CKREC));
    if (ck[ck_n].sev == CK_ERROR) ck_err++;
    ck_n++;
    uc_status4(st);
  }
  return 0;
}

// "ERROR [fdc] read_ports"; a problem of a file has no section, only its name
static void ck_head(char *o, CKREC *c) {
  o[0] = 0;
  if (c->sev == CK_ERROR) strcpy(o, "ERROR ");
  if (c->sec[0]) {
    strcat(o, "[");
    strcat(o, c->sec);
    strcat(o, "] ");
  } else if (!c->key[0]) strcat(o, "mzpico.ini");
  strcat(o, c->key);
}

// The problems from top on; sel = the one with the cursor (0xFF: none)
static void ck_draw(uint8_t top, uint8_t sel) {
  char t[48];
  char *o;
  uint8_t i, y = CK_Y, a;
  for (i = top; i < top + CK_WIN; i++) {
    if (i >= ck_n) {
      list_row(y++, "", ATTR_BODY);
      list_row(y++, "", ATTR_BODY);
      list_row(y++, "", ATTR_BODY);
      continue;
    }
    ck_head(t, &ck[i]);
    a = ATTR_LABEL;
    if (ck[i].sev == CK_ERROR) a = ATTR_ERR;
    if (i == sel) a = ATTR_SEL;
    list_row(y++, t, a);
    list_row(y++, ck[i].line1, ATTR_BODY);
    list_row(y++, ck[i].line2, ATTR_BODY);
  }
  if (ck_n <= CK_WIN) return;
  o = dec(t, top + 1);
  *o++ = '-';
  i = top + CK_WIN;
  o = dec(o, i);
  strcpy(o, " of ");
  dec(o + 4, ck_n);
  row(CK_Y + 3 * CK_WIN, "", t);
}

// "2 errors, 1 warning"; the last record of a cut list (code 21, about
// nothing) only says how many are missing
#define CK_MORE 21
static void ck_count(void) {
  char t[40];
  char *o = t;
  uint8_t w = ck_n - ck_err, more = 0;
  CKREC *c = &ck[ck_n - 1];
  if (c->code == CK_MORE && !c->key[0]) { more = 1; w--; }
  if (ck_err) {
    o = dec(o, ck_err);
    strcpy(o, ck_err == 1 ? " error" : " errors");
    o += strlen(o);
    if (w) { strcpy(o, ", "); o += 2; }
  }
  if (w) {
    o = dec(o, w);
    strcpy(o, w == 1 ? " warning" : " warnings");
  }
  if (more) strcat(t, ", more");
  row(3, "", t);
}

// The list of problems. asking (1 restart, 2 save): "Restart anyway?" below
// it - Y, N/ESC, CR takes the default (No with an error in the list); returns
// 1 = yes. Else a cursor in it, CR opens the settings of the section and the check
// runs again; returns 0 = left, 1 = no problem any more, 2 = it failed
static uint8_t ck_show(uint8_t asking) {
  char page[18];
  uint8_t k, sel = 0, top = 0;
  for (;;) {
    page_clear();
    row(2, "Problems in mzpico.ini", "");
    ck_count();
    if (asking) {
      row(21, "", asking == 2 ? "Save anyway? Y/N" : "Restart anyway? Y/N");
      if (ck_err) {
        row(20, "", "The menu may not come back!");
        put_multi_attr_xy(PAGE_X, 20, ATTR_ERR, PAGE_W);
        footer(asking == 2 ? "Up/Dn scroll  Y save  CR,N,ESC no" : "Up/Dn scroll  Y restart  CR,N,ESC no");
      } else footer(asking == 2 ? "Up/Dn scroll  CR,Y save  N,ESC no" : "Up/Dn scroll  CR,Y restart  N,ESC no");
    } else footer("Up/Dn select  CR its settings  ESC");
    for (;;) {
      ck_draw(top, asking ? 0xFF : sel);
      k = wait_key();
      if (k == 0x1b) return 0;
      if (asking) {
        if (k == 'Y' || k == 'y') return 1;
        if (k == 'N' || k == 'n') return 0;
        if (k == 0x0d || k == 0x0a) return ck_err ? 0 : 1;
        if (k == 0x12 && top) top--;
        else if (k == 0x11 && top + CK_WIN < ck_n) top++;
        continue;
      }
      if (k == 0x12 && sel) sel--;
      else if (k == 0x11 && sel + 1 < ck_n) sel++;
      if (sel < top) top = sel;
      if (sel >= top + CK_WIN) top = sel - CK_WIN + 1;
      if ((k == 0x0d || k == 0x0a) && ck[sel].sec[0]) break;
    }
    // the section's keys, as in All settings; what was mended is gone from the list
    page[0] = '=';
    strcpy(page + 1, ck[sel].sec);
    form_open(page);
    page_clear();
    row(3, "", "Checking...");
    if (ck_load()) return 2;
    if (!ck_n) return 1;
    if (sel >= ck_n) sel = ck_n - 1;
    if (sel < top) top = sel;
    if (ck_n <= CK_WIN) top = 0;
  }
}

// "Check for problems" on the Config page
static void config_check(const char *page) {
  uint8_t r, sel = f_sel, top = f_top;
  msg("Checking mzpico.ini...");
  r = ck_load();
  if (r) { msg(error_description); return; }
  if (ck_n) {
    r = ck_show(0);
    page_clear();
    form_load(page);
    f_sel = sel; f_top = top;
    if (!r) return;
    if (r == 2) { msg(error_description); return; }
  }
  msg("No problems found");
}

// Everything unsaved into mzpico.ini, after a look at what the card makes of
// it. restart: a restart follows, and the question about problems says so.
// 1 = saved; 0 = not (said), the changes are still there
static uint8_t save_all(uint8_t restart) {
  uint8_t l = loaded;                  // the answer to SAVE clears it
  page_clear();
  row(3, "", "Checking mzpico.ini...");
  // a card that cannot check it must not keep anyone from saving
  if (!ck_load() && ck_n) {
    if (!ck_show(restart ? 1 : 2)) return 0;
    page_clear();
  }
  row(3, "", "Saving...");
  if (!draft_cmd(OP_SAVE, 0)) {
    if (l) restart_due = 1;
    return 1;
  }
  row(3, "Not saved:", "");
  row(4, "", error_description);
  row(6, "", "The changes are still here.");
  any_key();
  return 0;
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
static void restart_now(void) {
  uint8_t st[4];
  uint8_t b[64];
  uint8_t count, tries;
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

// Is the card of restart `count` there? Asked while no card may be answering:
// a floating bus reads as anything, 0xFF ("in progress") above all, so no
// check_error here, which would wait for the end of it
static uint8_t card_back(uint8_t count, uint8_t *b) {
  uint8_t st[4];
  uc_cmd(cmdX_CARDINFO);
  uc_status4(st);
  if (st[0] & (UC_ST_INPROG | UC_ST_ERROR)) return 0;
  if (!(st[0] & UC_ST_OUTPUT) || st[2] < 64) return 0;
  uc_read(b, 64);
  if (b[0] < 2 || b[55] != count) return 0;
  return 1;
}

// CR on "Install" of the page "Update": the card arms the update, the restart
// runs it. The card is away for its length, then the new firmware (or the old
// one, if it changed nothing) answers; its Card page says which it is, and the
// boot menu follows
static void fw_install(const char *page) {
  uint8_t st[4];
  uint8_t b[64];
  char t[4];
  uint8_t count, sec;
  if (!ask(CS(C_EDIT))) return;
  if (get_card_info(b)) { msg(error_description); return; }
  // two steps: for "count = b[55] + 1" sccz80 reads b[57]
  count = b[55];
  count++;
  if (form_cmd(OP_SET, A_SET, page, "", "install", "")) { msg(error_description); return; }
  uc_read(res, sizeof(res));
  if (res[0]) { msg(RS(R_MSG)); return; }
  uc_cmd(cmdX_RESTART);
  uc_status4(st);
  if (check_error(st)) { msg(error_description); return; }
  page_clear();
  row(4, "", "Updating the firmware");
  row(6, "", "DO NOT SWITCH OFF");
  row(8, "", "This can take a minute.");
  footer("please wait");
  for (sec = 2; sec <= 120; sec += 2) {
    delay_2s();
    val3(t, sec);
    row(10, "Seconds ", t);
    if (sec > 4) { if (card_back(count, b)) break; }
  }
  if (sec > 120) {
    row(12, "", "The card does not answer.");
    row(13, "", "Press RESET. If no boot menu");
    row(14, "", "comes, install the firmware");
    row(15, "", "from a PC, over USB.");
    any_key();
    return;
  }
  beep();
  form_page("card");
  footer("any key: boot menu");
  wait_key();
  if (!mount_entry("@menu")) read_and_execute();
  row(MSG_Y + 1, "", "Press RESET");
  any_key();
  page_clear();                        // the Card page's rows are loaded: back to this page's
  form_load(page);
}

static void restart_card(void) {
  if (!confirm("Restart the card? Y/N")) return;
  // the ini the card will start with: problems are shown first. A card
  // that cannot check it (older firmware) restarts as it always did
  row(17, "", "Checking mzpico.ini...");
  if (!ck_load() && ck_n) {
    if (!ck_show(1)) return;
    page_clear();
  }
  restart_now();
}

// Back to the boot menu, the only way out but a restart. The card closes its
// draft and takes back what was not saved
static void to_menu(void) {
  draft_cmd(OP_DISCARD, 1);
  mount_entry("@menu");
  beep();                              // as the explorer's F5
  read_and_execute();
}

// CR on the Exit page: the cursor moves into it. Up/Down picks an action, CR
// runs it, ESC returns to the page list. So does an action that ran and did
// not leave Setup (its rows are others now), and a save that was given up at
// the list of problems ("Save anyway?", or "Restart anyway?" of "Save and
// restart"): they are mended on the other pages. N to a plain question
// ("Discard changes?", "Save and restart?") stays here, and so does giving up
// "Restart the card".
static void act_focus(void) {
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
      if (k == ACT_EXIT) to_menu();
      else if (k == ACT_SAVE_EX) {
        if (save_all(0)) to_menu();
        return;
      } else if (k == ACT_SAVE) {
        if (save_all(0)) exit_note = "Saved";
        return;
      } else if (k == ACT_SAVE_RS) {
        if (confirm("Save and restart? Y/N")) {
          if (save_all(1)) { page_clear(); restart_now(); }
          return;
        }
      } else if (k == ACT_DISCARD) {
        if (confirm("Discard changes? Y/N")) {
          exit_note = "Discarded";
          if (draft_cmd(OP_DISCARD, 0)) exit_note = error_description;
          return;
        }
      } else restart_card();
      page_exit();
    }
  }
}

// ---- Devices -> "All settings": every mzpico.ini setting ----
// The card lists the sections of the loaded ini (form "ini"), the keys of
// one section - its catalog's and the file's - (form "=<section>") and the
// section types that can be added (form "types"). Nothing takes effect
// before the changes are saved and the card restarts (Exit page).

// The keys of one section. focus: the row to start on, note: a first
// message ("" = none)
static void section_edit(const char *sec, uint8_t focus, const char *note) {
  char page[34];
  page[0] = '=';
  strncpy(page + 1, sec, 31); page[32] = 0;
  page_clear();
  if (form_load(page)) { msg(error_description); any_key(); return; }
  f_top = 0;
  form_goto(focus);
  if (note[0]) msg(note);
  form_run(page);
}

// A new section of a type: the card names it (the type, or type2, type3...
// for a second device of the same type; [cloud]/[menu] exist at most once)
static void add_section(void) {
  uint8_t k;
  if (form_load("types")) { msg(error_description); any_key(); return; }
  f_sel = 0; f_top = 0;
  for (;;) {
    k = form_browse("types", "Up/Dn select   CR add   ESC back");
    if (k == 0x1b) return;
    if (k == 0x0d) break;
  }
  if (form_cmd(OP_SET, A_SET, "types", "", CS(C_KEY), "")) { msg(error_description); any_key(); return; }
  uc_read(res, sizeof(res));
  if (res[0]) { msg(RS(R_MSG)); any_key(); return; }
  // a second device of a type (fdc2...) collides with the first on its
  // default ports: the card opens it on base_port, with a note
  section_edit(RS(R_NAME), res[1], RS(R_MSG));
}

// Up/Down picks a section, CR opens its settings (or adds one), DEL removes a
// section, ESC back to the Devices page (form_link puts the cursor back)
static void all_settings(void) {
  uint8_t k, sel = 0, top = 0;
  for (;;) {
    page_clear();
    if (form_load("ini")) return;
    f_sel = sel; f_top = top;
    for (;;) {
      k = form_browse("ini", "Up/Dn  CR open  DEL remove  ESC");
      if (k != 0x7f) break;
      if (cur[C_WIDGET] != W_ADD) break;
    }
    sel = f_sel; top = f_top;
    if (k == 0x1b) return;
    if (k == 0x0d) {
      if (cur[C_WIDGET] == W_ADD) add_section();
      else section_edit(CS(C_KEY), 0, "");
    } else if (cur[C_FLAGS] & RF_PROT) {
      // [pico_mgr] serves the menu itself and [sramdisk] boots @menu
      msg("Needed for the menu"); any_key();
    } else if (ask("Remove the section? Y/N")) {
      if (change_key(CS(C_KEY), "*", "")) { msg(error_description); any_key(); }
    }
  }
}

// ---- Sound page (Deluxe): PSG and beeper volume and stereo pan ----
// The sliders are rows of the form "sound" (the psg/ctc sections of the
// ini that this board runs); moving one plays at once (AUDIOSET), leaving
// it makes the level an unsaved change of the ini.

#define cmdX_AUDIOSET 0xB0
#define SND_BAR 13               // slider cells
#define SND_BX (PAGE_X + 9)      // first bar cell (L at SND_BX - 1, R after the bar)
#define SND_VX (SND_BX + SND_BAR + 2)   // the value field, 3 columns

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
  FROW *r = &rows[i];
  uint8_t y = r->y;
  uint8_t pos = (uint8_t)(((uint16_t)r->num * (SND_BAR - 1) + 50) / 100), c, a, lo, hi;
  uint8_t pan = r->flags & RF_PAN;
  char ch;
  char num[4];
  put_multi_char_xy(PAGE_X, y, ' ', PAGE_W);
  put_multi_attr_xy(PAGE_X, y, ATTR_BODY, PAGE_W);
  put_str_attr_xy(PAGE_X, y, r->text, focus ? ATTR_SEL : ATTR_LABEL);
  if (pan) {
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
    } else if (!pan) {
      if (c < pos) a = 0x74;                                // volume: green fill
    } else {
      if (c > lo) { if (c < hi) a = 0x75; }                 // pan: cyan between centre and knob
      if (c == SND_BAR / 2) { a = 0x75; ch = '|'; }         // the centre mark
    }
    put_char_attr_xy(SND_BX + c, y, ch, a);
  }
  val3(num, r->num);
  put_str_xy(SND_VX, y, num);            // the same field on every redraw
}

static void page_sound(void) { form_page("sound"); }

// The row with the cursor: cur holds its section, key, AUDIOSET control
// (C_AUX), test channel (0-2 tone, 3 noise, 4 beeper) and PSG port
static uint8_t snd_saved;        // its level as the card's ini (with the unsaved changes) has it

static uint8_t audio_set(uint8_t v) {
  uint8_t st[4];
  uc_cmd(cmdX_AUDIOSET);
  uc_wstr(CS(C_SEC));
  uc_wr(cur[C_AUX]);
  uc_wr(v);
  uc_status4(st);
  return check_error(st);
}

// The level into the card's ini - once per row visit, not per key repeat.
// 1 = refused (the error is on MSG_Y, the level still pending)
static uint8_t snd_save(FROW *r) {
  char num[4];
  if (r->num == snd_saved) return 0;
  dec(num, r->num);                    // 0-100: fits num[4]
  if (change_key(CS(C_SEC), CS(C_KEY), num)) { row(MSG_Y, "", error_description); return 1; }
  snd_saved = r->num;
  row(MSG_Y, "", starred(K_SOUND) ? "Changed, not saved yet" : "");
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
static void snd_test(void) {
  uint16_t i;
  uint8_t ch = cur[C_AUX + 1], p = cur[C_AUX + 2];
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
  uint8_t k, sel, step, old, at = 0xFF, failed = 0;
  FROW *r;
  // the sliders are the last rows of the page
  sel = 0;
  while (sel < rows_n && rows[sel].widget != W_SLIDER) sel++;
  if (sel >= rows_n) return;
  key_release();                       // the CR that entered the page
  for (;;) {
    r = &rows[sel];
    if (sel != at) {
      if (form_field("sound", sel)) { row(MSG_Y, "", error_description); return; }
      snd_saved = r->num;
      failed = 0;
      at = sel;
    }
    snd_row(sel, 1);
    if (failed) footer("ESC again: leave, not saved");
    else footer("Lt/Rt move SHIFT fine T test ESC");
    // inkey, not wait_key: a held key repeats like in BASIC
    while (!(k = inkey()));
    if (k == 0x14 || k == 0x13) {
      failed = 0;
      old = r->num;
      step = 5;
      if (key_shift) step = 1;
      if (k == 0x14) {
        if (r->num > step) r->num = r->num - step; else r->num = 0;
      } else {
        if (r->num + step < 100) r->num = r->num + step; else r->num = 100;
      }
      // a level the card did not take is neither shown nor saved
      if (audio_set(r->num)) { r->num = old; row(MSG_Y, "", error_description); }
      continue;
    }
    if (k == 'T' || k == 't') { snd_test(); continue; }
    // only leaving the row saves it: ESC/CR leave the page, Up/Down the row
    if (k == 0x1b || k == 0x0d || k == 0x0a) {
      if (snd_save(r)) {                  // not saved: stay, the error stays visible
        if (!failed || k != 0x1b) { failed = 1; continue; }
        r->num = snd_saved;               // a second ESC: back to the level the ini has
        audio_set(snd_saved);
      }
      snd_row(sel, 0);
      return;
    }
    if (k == 0x12 && sel && rows[sel - 1].widget == W_SLIDER) {
      if (snd_save(r)) continue;
      snd_row(sel, 0); sel--;
    } else if (k == 0x11 && sel + 1 < rows_n) {
      if (snd_save(r)) continue;
      snd_row(sel, 0); sel++;
    }
  }
}

// ---- INI 0x9F: the keys of one section as the file has them (mode 3) ----

#define cmdX_INI 0x9F
#define INI_REC 112
#define rec cur                  // INI records share the FIELD buffer

static void cpy(char *d, const uint8_t *s, uint8_t n) {   // n-byte field, d holds n + 1
  memcpy(d, s, n); d[n] = 0;
}

// Starts an INI stream: 0 = ok and the first record (if any) waits
static uint8_t ini_open(uint8_t mode, const char *arg, uint8_t *st) {
  uc_cmd(cmdX_INI);
  uc_wr(mode);
  uc_wstr(arg);
  uc_status4(st);
  if (check_error(st)) return 1;
  return 0;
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
  r = change_key("clock", "timezone", tz);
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
  r = change_key("clock", "ntp_server", v); // empty deletes the key
  clock_msg(r ? error_description : "Set: save+restart on Exit");
}

// CR on the Clock page: Up/Down picks an action, CR runs it, ESC back
static void clock_focus(void) {
  uint8_t k, sel = 0;
  for (;;) {
    if (sel >= clk_act_n) sel = clk_act_n - 1;
    clock_actions(sel);
    footer("Up/Dn select   CR do it   ESC back");
    k = wait_key_idle();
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

static void draw_page(uint8_t i) {
  uint8_t id = pages[i].kind;
  const char *keys = "Up/Dn page   CR enter   ESC exit page";
  if (id == K_CARD) { page_card(); keys = "Up/Dn page   R refresh   ESC exit page"; }
  else if (id == K_WIFI) { page_wifi(); keys = "Up/Dn  CR network  A advanced  ESC"; }
  else if (id == K_SOUND) page_sound();
  else if (id == K_CLOCK) page_clock();
  else if (id == K_EXIT) { page_exit(); keys = "Up/Dn page   CR enter"; }
  else form_page(pages[i].name);
  footer(keys);
}

static void draw_list(uint8_t sel) {
  uint8_t i;
  for (i = 0; i < pages_n; i++) {
    put_multi_char_xy(LIST_X, 3 + i, ' ', LIST_W);
    put_multi_attr_xy(LIST_X, 3 + i, i == sel ? ATTR_SEL : ATTR_BODY, LIST_W);
    put_str_xy(LIST_X + 1, 3 + i, pages[i].name);
  }
  stars();
}

// The card refused the page list (Setup is open in a browser, or no answer):
// Card and Exit only. Every key then asks again, so that Setup comes back by
// itself once the card lets it
static uint8_t pages_fallback;

static void build_pages(void) {
  pages_n = 0;
  pages_fallback = 0;
  if (!form_cmd(OP_PAGES, 0, "", "", "", "")) {
    while ((form_st & UC_ST_STREAM) && pages_n < MAX_PAGES) {
      uc_read((uint8_t *)&pages[pages_n++], sizeof(PAGE));
      form_more();
    }
  }
  if (!pages_n) {                      // no answer: the Card page says why
    pages_fallback = 1;
    pages[0].kind = K_CARD;
    strcpy(pages[0].name, "Card");
    pages[1].kind = K_EXIT;            // the way out
    strcpy(pages[1].name, "Exit");
    pages_n = 2;
  }
}

void main(void) {
  uint8_t k, sel = 0, id;

  machine_mode_700();
  console_init();
  // the frame first: the card's first f_getfree of a large SD card (the
  // Card page) may take seconds, the old screen must not linger
  draw_frame();
  row(3, "", "Reading the card...");
  build_pages();
  draw_list(sel);
  draw_page(sel);
  for (;;) {
    k = wait_key_idle();
    if (pages_fallback) {
      build_pages();
      if (!pages_fallback) {             // the card lets Setup in again: from the top
        sel = 0;
        draw_list(sel); draw_page(sel);
        continue;
      }
    }
    if (k == 0x1b) {                   // to the Exit page (the last one), no further
      if (sel + 1 == pages_n) continue;
      sel = pages_n - 1;
      draw_list(sel); draw_page(sel);
      continue;
    }
    if (k == 0x12 && sel) { sel--; draw_list(sel); draw_page(sel); continue; }
    if (k == 0x11 && sel + 1 < pages_n) { sel++; draw_list(sel); draw_page(sel); continue; }
    id = pages[sel].kind;
    if (id == K_CARD && (k == 'R' || k == 'r')) { draw_page(sel); continue; }
    // the WiFi page's advanced settings (the NET relay): a form of the card
    if (id == K_WIFI && (k == 'A' || k == 'a')) { form_open("net"); draw_page(sel); continue; }
    if (k != 0x0d && k != 0x0a) continue;
    if (id == K_WIFI) wifi_change();
    else if (id == K_SOUND) sound_focus();
    else if (id == K_EXIT) act_focus();
    else if (id == K_CLOCK) clock_focus();
    else if (form_list_page) { f_sel = 0; f_top = 0; form_run(pages[sel].name); }
    draw_page(sel);
  }
}
