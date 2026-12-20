#include <string.h>
#include <stdio.h>
#include <ctype.h>


#include "mz-comm.h"
#include "console.h"
#include "explorer.h"

#define MAX_MENU_ITEMS 18
#define MAX_MENU_DESCRIPTION_LENGTH 25
static const char *factory_entry_names[MAX_MENU_ITEMS];
static uint8_t (*exec_wrappers[MAX_MENU_ITEMS])(void);
static uint8_t factory_count;

typedef struct {
  char key;
  char description[MAX_MENU_DESCRIPTION_LENGTH];
  uint8_t (*enabled)(void);
  uint8_t (*execute)(void);
} menu_entry_t;

menu_entry_t menu[MAX_MENU_ITEMS];

ConfigEntry config[MAX_MENU_ITEMS + 5];

uint8_t execute_with_mount(const char *entry_name);
void read_and_execute(void);

uint8_t fdc_enabled(void) {
  __asm
    call 0xe8d5
    jr nz, @ret_false
    ld a, 0x01
    jr @ret_s
@ret_false:
    xor a
@ret_s:
    ld l, a
    ld h, 0
  __endasm
}

uint8_t execute_fdc(void) {
  execute_floppy();
}

static uint8_t qd_present(void) {
  __asm
    call 0xeb13
    jr nz, @ret_false
    ld a, 0x01
    jr @ret_s
@ret_false:
    xor a
@ret_s:
    ld l, a
    ld h, 0
  __endasm
}

// The Q entry needs the 9Z-504M QD driver (EB13 is the presence check
// only there) - hidden on other ROMs
uint8_t qd_enabled(void) {
  return qd_boot_supported() && qd_present();
}

uint8_t execute_qd(void) {
  execute_quickdisk();
}

uint8_t execute_tape_entry(void) {
  execute_tape();
  return 0;
}

uint8_t execute_monitor(void) __naked {
  __asm
    jmp 0xe93b
  __endasm;
}



// ---- Settings (S, WiFi boards) ----

static uint8_t wifi_board(void) {
  uint8_t st = get_wifi_status();
  return st != WIFI_STATUS_NOT_SUPPORTED && st != 0xFF;
}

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
  put_str_xy(2, 17, i ? "Connecting (not saved to the ini)" : "Connecting...  ESC stops waiting");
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

static uint8_t execute_settings(void) {
  char line[40];
  uint8_t k, st;

  for (;;) {
    clrscr();
    put_str_xy(12, 2, "Settings");
    get_wifi_ssid(line);
    settings_line(5, "Network:", line[0] ? line : "-");
    st = get_wifi_status();
    settings_line(6, "WiFi:", st <= WIFI_STATUS_ERROR ? wifi_state_text[st] : "-");
    if (wifi_ip_text(line)) strcpy(line, "-");
    settings_line(7, "IP:", line);
    put_str_xy(2, 9, "W:WiFi network   ESC:back");
    k = wait_key();
    if (k == 0x1b) return 0;
    if (k == 'W' || k == 'w') wifi_setup();
  }
}

// Generic dispatcher: looks up entry name by index
static uint8_t exec_func_dispatch(uint8_t index) {
    if (index >= factory_count)
        return 0;
    return execute_with_mount(factory_entry_names[index]);
}

// Each wrapper simply calls the dispatcher with its own index
static uint8_t exec_func_0(void) { return exec_func_dispatch(0); }
static uint8_t exec_func_1(void) { return exec_func_dispatch(1); }
static uint8_t exec_func_2(void) { return exec_func_dispatch(2); }
static uint8_t exec_func_3(void) { return exec_func_dispatch(3); }
static uint8_t exec_func_4(void) { return exec_func_dispatch(4); }
static uint8_t exec_func_5(void) { return exec_func_dispatch(5); }
static uint8_t exec_func_6(void) { return exec_func_dispatch(6); }
static uint8_t exec_func_7(void) { return exec_func_dispatch(7); }
static uint8_t exec_func_8(void) { return exec_func_dispatch(8); }
static uint8_t exec_func_9(void) { return exec_func_dispatch(9); }
static uint8_t exec_func_10(void) { return exec_func_dispatch(10); }
static uint8_t exec_func_11(void) { return exec_func_dispatch(11); }
static uint8_t exec_func_12(void) { return exec_func_dispatch(12); }
static uint8_t exec_func_13(void) { return exec_func_dispatch(13); }
static uint8_t exec_func_14(void) { return exec_func_dispatch(14); }
static uint8_t exec_func_15(void) { return exec_func_dispatch(15); }
static uint8_t exec_func_16(void) { return exec_func_dispatch(16); }
static uint8_t exec_func_17(void) { return exec_func_dispatch(17); }


uint8_t (* exec_with_mount_factory(const char *entry_name))(void) {
    if (factory_count >= MAX_MENU_ITEMS)
        return NULL;

    factory_entry_names[factory_count] = entry_name;
    return exec_wrappers[factory_count++];
}

uint8_t execute_with_mount(const char *entry_name) {
    char extension[5];
    if (mount_entry(entry_name)) {
        // Nothing is open: launching now would stream zeros into the loader
        // and jump into garbage. Show why, wait for a key, back to the menu.
        put_str_xy(2, 22, error_description);
        wait_key();
        return 0;
    }
    if (entry_name[0] != '@')
    {
        clrscr();
        loading_screen(entry_name);
    }
    get_uppercase_extension(entry_name, extension);
    if (!strcmp(extension, "DSK"))
      execute_floppy();
    else if (!strcmp(extension, "MZQ"))
      execute_quickdisk();
    else
      read_and_execute();
    return 0;
}

void init(void) {
  clrscr();
  border(0);
}

void reset_menu(void) {
  menu[0].key = 0x00;
}

int add_menu_entry(char key, const char *desc,
                   uint8_t (*enabled)(void),
                   uint8_t (*execute)(void)) {
  int i = 0;

  while (i < MAX_MENU_ITEMS - 1 && menu[i].key != 0x00) {
    i++;
  }

  if (i >= MAX_MENU_ITEMS - 1) {
    return -1;
  }

  // Add new entry
  menu[i].key = key;
  strncpy(menu[i].description, desc, MAX_MENU_DESCRIPTION_LENGTH - 1);
  uint8_t ln = strlen(desc);
  if (ln > MAX_MENU_DESCRIPTION_LENGTH-1)
    ln = MAX_MENU_DESCRIPTION_LENGTH-1;
  menu[i].description[ln] = '\0';
  menu[i].enabled = enabled;
  menu[i].execute = execute;

  // Add new terminator
  menu[i + 1].key = 0x00;

  return 0; // success
}

void init_menu(void) {
  uint16_t menu_entries = 0;

  factory_count = 0;
  exec_wrappers[0] = exec_func_0;
  exec_wrappers[1] = exec_func_1;
  exec_wrappers[2] = exec_func_2;
  exec_wrappers[3] = exec_func_3;
  exec_wrappers[4] = exec_func_4;
  exec_wrappers[5] = exec_func_5;
  exec_wrappers[6] = exec_func_6;
  exec_wrappers[7] = exec_func_7;
  exec_wrappers[8] = exec_func_8;
  exec_wrappers[9] = exec_func_9;
  exec_wrappers[10] = exec_func_10;
  exec_wrappers[11] = exec_func_11;
  exec_wrappers[12] = exec_func_12;
  exec_wrappers[13] = exec_func_13;
  exec_wrappers[14] = exec_func_14;
  exec_wrappers[15] = exec_func_15;
  exec_wrappers[16] = exec_func_16;
  exec_wrappers[17] = exec_func_17;

  reset_menu();
  add_menu_entry('F', "Floppy disk", fdc_enabled, execute_fdc);
  add_menu_entry('Q', "Quick disk", qd_enabled, execute_qd);
  add_menu_entry('C', "Cassette tape", NULL, execute_tape_entry);
  add_menu_entry('M', "Monitor", NULL, execute_monitor);

  get_config("menu", &menu_entries, config);

  for (int i = 0; i < menu_entries; i++) {
    if (strncmp(config[i].key, "key_", 4) != 0)
      continue;

    char menu_key = toupper(config[i].key[4]);

    char *value = config[i].value;
    char *sep = strchr(value, '|');
    if (!sep)
      continue;

    size_t desc_len = sep - value;
    char menu_desc[MAX_MENU_DESCRIPTION_LENGTH];
    strncpy(menu_desc, value, desc_len);
    menu_desc[desc_len] = '\0';

    char *action = sep + 1;
    add_menu_entry(menu_key, menu_desc, NULL, exec_with_mount_factory(action));
  }

  // Settings last, so an ini key_s entry keeps the S key
  for (int i = 0; menu[i].key != 0x00; i++) if (menu[i].key == 'S') return;
  add_menu_entry('S', "Settings", wifi_board, execute_settings);
}

static const char *title_msg;

// Print a Sharp-ASCII ROM string (0x0D terminated) through the monitor at
// column x, row y - ROM messages use Sharp lowercase codes our table lacks
static void put_rom_str_xy(uint8_t x, uint8_t y, const char *s) __naked {
  __asm
    push iy
    ld iy, 4
    add iy, sp
    ld a, (iy+4)
    ld (0x1171), a
    ld a, (iy+2)
    ld (0x1172), a
    ld e, (iy+0)
    ld d, (iy+1)
    call 0x0015
    pop iy
    ret
  __endasm;
}

void display_menu(void) {
  uint8_t col = 12;

  //beep();
  clrscr();
  border(0);
  init_menu();

  // The ROM prints its title and every boot error the same way: clear,
  // two newlines, 12 spaces, text (EA34/EA4E) - row 2, column 12, left
  // aligned. Same here, for the title and for a ROM error replacing it.
  if (title_msg) {
    put_rom_str_xy(12, 2, title_msg);
    title_msg = 0;
  } else
    put_str_xy(12, 2, "Make ready MZPico");
  put_str_xy(col, 4, "Please push key");

  int y = 6;
  for (int i = 0; menu[i].key != 0x00; i++) {
    if (menu[i].enabled == NULL || menu[i].enabled()) {
      char line[40];
      snprintf(line, sizeof(line), "%c:%s", menu[i].key, menu[i].description);
      put_str_xy(col, y++, line);
    }
  }
}

void execute_action_loop(void) {
  char c;

  while (1) {
    if ((c = inkey())) {
      for (int i = 0; menu[i].key != 0x00; i++) {
        if (menu[i].key == c) {
          if (menu[i].enabled == NULL || menu[i].enabled()) {
            if (menu[i].execute) {
              menu[i].execute();
              display_menu();
            }
          }
          break;
        }
      }
    }
  }
}

void main(void) {
  machine_mode_700();
  title_msg = rom_boot_error();   // before anything touches the stack region
  display_menu();
  execute_action_loop();
}
