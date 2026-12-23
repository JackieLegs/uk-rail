// ---------------------------------------------------------------------------
// UK Rail Pinned - Pebble watch app (C)
//
// Pin a specific train from a departure board; get reminders when it is due
// at the start AND at the destination, and watch it track live.
//
// Screens:
//   Pinned     - your pinned trains with live status + countdowns
//   Departures - next trains from your start to your destination
//   Detail     - one train: departure end + arrival end + "Pin this train"
//   Station    - 3-letter CRS entry (UP/DOWN letter, SELECT next slot/save)
//
// Controls:
//   Lists:      UP/DOWN scroll, SELECT open detail, BACK previous screen,
//               long-press SELECT set start/end station (detail: via menu)
//   Detail:     long-press UP = pin this train, long-press DOWN = unpin,
//               BACK back to the list
//   Pinned:     long-press DOWN = unpin selected
//
// AppMessage protocol (values are UTF-8 strings unless noted):
//   watch -> phone:  Command, ArgFrom, ArgTo, ArgIndex, ArgSeq, Clock12
//   phone -> watch:  Seq, Rows (packed "text\tsub\tcode\tcode2\tkind"
//                    lines joined by \n), More, ErrorText, ResolvedCode,
//                    ResolvedName, PinServiceId, PinDepTime, PinArrTime,
//                    PinDepMin, PinArrMin (int16, -1 unknown)
//
// Pin flow: the phone JS owns pin storage (localStorage) and computes live
// times; the watch mirrors each pin into persist storage and schedules two
// on-watch reminders per pin (departure + arrival) so they fire even when
// the phone app is closed.
// ---------------------------------------------------------------------------

#define _GNU_SOURCE
#define __BSD_VISIBLE 1
#define _POSIX_C_SOURCE 200112L
#include <pebble.h>
#include <string.h>
#include <time.h>


// ---- AppMessage keys -------------------------------------------------------

enum {
  KEY_COMMAND = 0,
  KEY_ARGFROM = 1,
  KEY_ARGTO = 2,
  KEY_ARGINDEX = 3,
  KEY_SEQ = 4,
  KEY_ROWS = 5,
  KEY_MORE = 6,
  KEY_ERROR = 7,
  KEY_RESOLVED_CODE = 8,
  KEY_RESOLVED_NAME = 9,
  KEY_CLOCK12 = 10,
  KEY_DEPCOUNT = 11,
  KEY_PIN_SERVICE_ID = 12,  // cstring
  KEY_PIN_DEP_TIME = 13,    // cstring "HH:MM"
  KEY_PIN_ARR_TIME = 14,    // cstring "HH:MM"
  KEY_PIN_DEP_MIN = 15,     // int16 minutes until departure (-1 unknown)
  KEY_PIN_ARR_MIN = 16,     // int16 minutes until arrival (-1 unknown)
  KEY_PIN_PLATFORM_OLD = 17, // cstring: platform the pin remembered
  KEY_PIN_PLATFORM_NEW = 18, // cstring: platform the board now shows
};

// Commands sent to the phone JS.
#define CMD_LIST_PINS   "list_pins"
#define CMD_DEPARTURES  "departures"
#define CMD_DETAIL      "departure_detail"
#define CMD_TRACK_PIN   "track_pin"
#define CMD_PIN_ADD     "pin_add"
#define CMD_PIN_REMOVE  "pin_remove"
#define CMD_STATION     "station_search"

// Row kinds (first char of the "kind" field).
static const char KIND_HEAD = 'K';   // dense service summary block
static const char KIND_WRAP = 'W';   // wrapped paragraph

// Status marker chars (UK Rail's scheme, reused).
static const char ST_GOOD = 'G';
static const char ST_LATE = 'D';
static const char ST_BAD  = 'C';

static void status_set(const char *text);
static void schedule_pin_timers(int pin_index);
static void cancel_pin_timers(int pin_index);

// ---- Screens & navigation ---------------------------------------------------

typedef enum {
  SCREEN_PINNED = 0,
  SCREEN_DEPARTURES,
  SCREEN_DETAIL,
} Screen;

static Screen screen = SCREEN_PINNED;
static Screen detail_from = SCREEN_DEPARTURES;  // where detail was opened from
static Window *win, *station_win;

// ---- Persisted settings ----------------------------------------------------

#define KEY_FROM 1
#define KEY_TO 2
#define KEY_FROM_NAME 3
#define KEY_TO_NAME 4
#define KEY_CLOCK12 5

static char s_from[4] = "";
static char s_to[4] = "";
static char s_from_name[24] = "";
static char s_to_name[24] = "";
static bool s_clock12 = false;

static void settings_save(void) {
  persist_write_string(KEY_FROM, s_from);
  persist_write_string(KEY_TO, s_to);
  persist_write_string(KEY_FROM_NAME, s_from_name);
  persist_write_string(KEY_TO_NAME, s_to_name);
  persist_write_bool(KEY_CLOCK12, s_clock12);
}

static void settings_load(void) {
  char buf[32];
  if (persist_exists(KEY_FROM) &&
      persist_read_string(KEY_FROM, buf, sizeof(buf)) > 0) strlcpy(s_from, buf, sizeof(s_from));
  if (persist_exists(KEY_TO) &&
      persist_read_string(KEY_TO, buf, sizeof(buf)) > 0) strlcpy(s_to, buf, sizeof(s_to));
  if (persist_exists(KEY_FROM_NAME) &&
      persist_read_string(KEY_FROM_NAME, buf, sizeof(buf)) > 0) strlcpy(s_from_name, buf, sizeof(s_from_name));
  if (persist_exists(KEY_TO_NAME) &&
      persist_read_string(KEY_TO_NAME, buf, sizeof(buf)) > 0) strlcpy(s_to_name, buf, sizeof(s_to_name));
  if (persist_exists(KEY_CLOCK12)) s_clock12 = persist_read_bool(KEY_CLOCK12);
}

// ---- Pinned trains (mirrored on the watch for reminders) -------------------

#define PINS_KEY 10
#define MAX_PINS 10

typedef struct {
  char service_id[48];
  char from_crs[4];
  char to_crs[4];
  char from_name[24];
  char to_name[24];
  char dep_time[16];   // "HH:MM" scheduled departure, "" if unknown
  char arr_time[16];   // "HH:MM" scheduled arrival, "" if unknown
  char status;         // 'G' / 'D' / 'C' or ' '
} Pin;

static Pin pins[MAX_PINS];
static int pin_count = 0;

static void pins_save(void) {
  if (pin_count == 0) {
    persist_delete(PINS_KEY);
  } else {
    persist_write_data(PINS_KEY, pins, sizeof(Pin) * pin_count);
  }
}

static void pins_load(void) {
  pin_count = 0;
  size_t cap = persist_get_size(PINS_KEY);
  if (cap == 0) return;
  static char buf[sizeof(Pin) * MAX_PINS];
  if (cap > sizeof(buf)) cap = sizeof(buf);
  ssize_t got = persist_read_data(PINS_KEY, buf, cap);
  if (got <= 0) return;
  pin_count = (int)((size_t)got / sizeof(Pin));
  if (pin_count > MAX_PINS) pin_count = MAX_PINS;
  for (int i = 0; i < pin_count; i++) {
    memcpy(&pins[i], buf + (size_t)i * sizeof(Pin), sizeof(Pin));
    pins[i].service_id[sizeof(pins[i].service_id) - 1] = 0;
    pins[i].from_crs[sizeof(pins[i].from_crs) - 1] = 0;
    pins[i].to_crs[sizeof(pins[i].to_crs) - 1] = 0;
    pins[i].from_name[sizeof(pins[i].from_name) - 1] = 0;
    pins[i].to_name[sizeof(pins[i].to_name) - 1] = 0;
    pins[i].dep_time[sizeof(pins[i].dep_time) - 1] = 0;
    pins[i].arr_time[sizeof(pins[i].arr_time) - 1] = 0;
    char st = pins[i].status;
    if (st != ST_GOOD && st != ST_LATE && st != ST_BAD) st = ' ';
    pins[i].status = st;
  }
}

static bool pin_add(const char *service_id, const char *from_crs,
                    const char *to_crs, const char *from_name,
                    const char *to_name, const char *dep_time,
                    const char *arr_time, char status) {
  if (!service_id || !service_id[0]) return false;
  for (int i = 0; i < pin_count; i++) {
    if (strcmp(pins[i].service_id, service_id) == 0) return false;
  }
  if (pin_count >= MAX_PINS) return false;
  Pin *p = &pins[pin_count];
  memset(p, 0, sizeof(Pin));
  strlcpy(p->service_id, service_id, sizeof(p->service_id));
  strlcpy(p->from_crs, from_crs, sizeof(p->from_crs));
  strlcpy(p->to_crs, to_crs, sizeof(p->to_crs));
  strlcpy(p->from_name, from_name, sizeof(p->from_name));
  strlcpy(p->to_name, to_name, sizeof(p->to_name));
  strlcpy(p->dep_time, dep_time, sizeof(p->dep_time));
  strlcpy(p->arr_time, arr_time, sizeof(p->arr_time));
  p->status = (status == ST_GOOD || status == ST_LATE || status == ST_BAD) ? status : ' ';
  pin_count++;
  pins_save();
  return true;
}

static bool pin_remove_by_service(const char *service_id) {
  if (!service_id || !service_id[0]) return false;
  for (int i = 0; i < pin_count; i++) {
    if (strcmp(pins[i].service_id, service_id) == 0) {
      // Cancel its timers, then shift the remaining pins down and re-arm
      // them (their indices changed).
      cancel_pin_timers(i);
      memmove(&pins[i], &pins[i + 1], sizeof(Pin) * (pin_count - i - 1));
      for (int j = i; j < pin_count - 1; j++) schedule_pin_timers(j);
      pin_count--;
      pins_save();
      return true;
    }
  }
  return false;
}

// ---- Reminders --------------------------------------------------------------
//
// The reminder_service API is not part of this SDK's public headers, so
// timing is done with app timers: two per pin (departure + arrival), armed
// from the "HH:MM" strings the phone pushes. Pebble apps do not run in the
// background, so these fire while the app is open - the alert UX is a
// banner + vibration on the status line rather than an OS notification.
// When the phone pushes fresher ETAs the timers are re-armed automatically.

#define REM_DEP 0
#define REM_ARR 1

static AppTimer *pin_timers[MAX_PINS][2];

static void pin_alert_fired(int pin_index, int slot) {
  pin_timers[pin_index][slot] = NULL;
  if (pin_index < 0 || pin_index >= pin_count) return;
  Pin *p = &pins[pin_index];
  static char buf[80];
  if (slot == REM_DEP) {
    snprintf(buf, sizeof(buf), "NOW: train to %s departs %s",
             p->to_name[0] ? p->to_name : p->to_crs, p->dep_time);
  } else {
    snprintf(buf, sizeof(buf), "NOW: train arrives %s",
             p->to_name[0] ? p->to_name : p->to_crs);
  }
  status_set(buf);
  vibes_long_pulse();
}

static void pin_dep_timer_cb(void *ctx) { pin_alert_fired((int)(intptr_t)ctx, REM_DEP); }
static void pin_arr_timer_cb(void *ctx) { pin_alert_fired((int)(intptr_t)ctx, REM_ARR); }

// Seconds from now until an "HH:MM" today (crosses midnight sensibly).
// Returns -1 when unknown/implausible.
static int seconds_until_hhmm(const char *hhmm) {
  if (!hhmm || hhmm[0] < '0' || hhmm[0] > '9') return -1;
  int h = atoi(hhmm);
  int m = atoi(hhmm + 3);
  if (h > 23 || m > 59) return -1;

  time_t now = time(NULL);
  struct tm *lt = localtime(&now);   // single-threaded app: plain localtime is fine
  if (!lt) return -1;
  int now_sec = lt->tm_hour * 3600 + lt->tm_min * 60;
  int delta = (h * 3600 + m * 60) - now_sec;
  if (delta < -30 * 60) delta += 24 * 3600;  // looks like yesterday => tomorrow
  if (delta > 23 * 3600) return -1;
  if (delta < 5) delta = 5;                  // due imminently: fire soon
  return delta;
}

// Arm/refresh both timers for a pin.
static void schedule_pin_timers(int pin_index) {
  if (pin_index < 0 || pin_index >= pin_count) return;
  Pin *p = &pins[pin_index];
  for (int slot = 0; slot < 2; slot++) {
    if (pin_timers[pin_index][slot]) {
      app_timer_cancel(pin_timers[pin_index][slot]);
      pin_timers[pin_index][slot] = NULL;
    }
    const char *hhmm = (slot == REM_DEP) ? p->dep_time : p->arr_time;
    int secs = seconds_until_hhmm(hhmm);
    if (secs < 0) continue;
    pin_timers[pin_index][slot] =
        app_timer_register((uint32_t)secs * 1000,
                           slot == REM_DEP ? pin_dep_timer_cb : pin_arr_timer_cb,
                           (void *)(intptr_t)pin_index);
  }
}

static void cancel_pin_timers(int pin_index) {
  for (int slot = 0; slot < 2; slot++) {
    if (pin_timers[pin_index][slot]) {
      app_timer_cancel(pin_timers[pin_index][slot]);
      pin_timers[pin_index][slot] = NULL;
    }
  }
}

// ---- Outbox ----------------------------------------------------------------

static uint32_t g_seq = 1;

static void msg_send(const char *command, const char *from, const char *to,
                     int index, bool include_seq) {
  DictionaryIterator *iter;
  AppMessageResult r = app_message_outbox_begin(&iter);
  if (r != APP_MSG_OK) return;

  dict_write_cstring(iter, KEY_COMMAND, command);
  if (from && from[0]) dict_write_cstring(iter, KEY_ARGFROM, from);
  if (to && to[0])     dict_write_cstring(iter, KEY_ARGTO, to);
  if (index >= 0)      dict_write_int8(iter, KEY_ARGINDEX, (int8_t)index);
  if (include_seq)     dict_write_int32(iter, KEY_SEQ, (int32_t)(g_seq++));
  dict_write_int8(iter, KEY_CLOCK12, s_clock12 ? 1 : 0);

  app_message_outbox_send();
}

// ---- Row model --------------------------------------------------------------

typedef struct {
  char text[120];
  char sub[120];
  char code[16];
  char code2[64];
  char kind;
  char status;
  char extra[48];    // carriage count / formation note, drawn in small grey
} Row;

#define MAX_ROWS 40
static Row rows[MAX_ROWS];
static int row_count = 0;

static void rows_clear(void) { row_count = 0; }

static void rows_parse(const char *packed) {
  rows_clear();
  if (!packed || !packed[0]) return;
  const char *p = packed;
  while (*p && row_count < MAX_ROWS) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    Row *r = &rows[row_count];
    memset(r, 0, sizeof(Row));

    char *buf = malloc(len + 1);
    if (!buf) break;
    memcpy(buf, p, len);
    buf[len] = 0;

    char *fields[6] = {0};
    int nf = 0;
    char *tok = strtok(buf, "\t");
    while (tok && nf < 6) { fields[nf++] = tok; tok = strtok(NULL, "\t"); }
    if (nf > 0) strlcpy(r->text,  fields[0], sizeof(r->text));
    if (nf > 1) strlcpy(r->sub,   fields[1], sizeof(r->sub));
    if (nf > 2) strlcpy(r->code,  fields[2], sizeof(r->code));
    if (nf > 3) strlcpy(r->code2, fields[3], sizeof(r->code2));
    if (nf > 4) {
      for (int i = 0; fields[4][i]; i++) {
        char c = fields[4][i];
        if (c == KIND_HEAD || c == KIND_WRAP) r->kind = c;
        if (c == ST_GOOD || c == ST_LATE || c == ST_BAD) r->status = c;
      }
    }
    if (nf > 5) strlcpy(r->extra, fields[5], sizeof(r->extra));
    free(buf);
    row_count++;
    if (!nl) break;
    p = nl + 1;
  }
}

// ---- Shared chrome ------------------------------------------------------------

static TextLayer *title_layer, *status_layer;
static ScrollLayer *scroll;

static void refresh(void);   // fwd

static const char *screen_title(void) {
  switch (screen) {
    case SCREEN_PINNED:     return "Pinned";
    case SCREEN_DEPARTURES: return "Departures";
    case SCREEN_DETAIL:     return "Train";
  }
  return "UK Rail";
}

static void status_set(const char *text) {
  if (status_layer) text_layer_set_text(status_layer, text);
}

static GColor status_colour(char st) {
  switch (st) {
    case ST_GOOD: return GColorPictonBlue;
    case ST_LATE: return GColorChromeYellow;
    case ST_BAD:  return GColorRed;
    default:      return GColorWhite;
  }
}

// ---- Row rendering --------------------------------------------------------------

static TextLayer *row_layers[MAX_ROWS][4];   // [row][0 text, 1 sub, 2 tail, 3 extra]

static void rows_render(bool detail) {
  for (int i = 0; i < MAX_ROWS; i++) {
    for (int k = 0; k < 4; k++) {
      if (row_layers[i][k]) {
        text_layer_destroy(row_layers[i][k]);
        row_layers[i][k] = NULL;
      }
    }
  }

  int y = 0;
  for (int i = 0; i < row_count; i++) {
    Row *r = &rows[i];
    bool head = detail && r->kind == KIND_HEAD;

    TextLayer *tl = text_layer_create(GRect(0, y, 140, 18));
    text_layer_set_background_color(tl, GColorClear);
    text_layer_set_font(tl, head ? fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD)
                                 : fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD));
    text_layer_set_text_color(tl, GColorWhite);
    text_layer_set_text(tl, r->text);
    scroll_layer_add_child(scroll, text_layer_get_layer(tl));
    row_layers[i][0] = tl;

    int sub_y = y + (head ? 20 : 15);
    if (r->sub[0]) {
      TextLayer *sl = text_layer_create(GRect(0, sub_y, 140, 15));
      text_layer_set_background_color(sl, GColorClear);
      text_layer_set_font(sl, fonts_get_system_font(FONT_KEY_GOTHIC_14));
      text_layer_set_text_color(sl, r->status != ' ' ? status_colour(r->status)
                                                     : GColorLightGray);
      text_layer_set_text(sl, r->sub);
      scroll_layer_add_child(scroll, text_layer_get_layer(sl));
      row_layers[i][1] = sl;
      sub_y += 14;
    }
    if (r->code2[0]) {
      TextLayer *xl = text_layer_create(GRect(0, sub_y, 140, 15));
      text_layer_set_background_color(xl, GColorClear);
      text_layer_set_font(xl, fonts_get_system_font(FONT_KEY_GOTHIC_14));
      text_layer_set_text_color(xl, GColorWhite);
      text_layer_set_text(xl, r->code2);
      scroll_layer_add_child(scroll, text_layer_get_layer(xl));
      row_layers[i][2] = xl;
      sub_y += 14;
    }
    // Carriage count / formation note, small and grey under the destination.
    if (r->extra[0]) {
      TextLayer *el = text_layer_create(GRect(0, sub_y, 140, 14));
      text_layer_set_background_color(el, GColorClear);
      text_layer_set_font(el, fonts_get_system_font(FONT_KEY_GOTHIC_14));
      text_layer_set_text_color(el, GColorLightGray);
      text_layer_set_text(el, r->extra);
      scroll_layer_add_child(scroll, text_layer_get_layer(el));
      row_layers[i][3] = el;
      sub_y += 13;
    }
    y = sub_y + (detail ? 6 : 5);
  }
  scroll_layer_set_content_size(scroll, GSize(140, y + 4));
}

// ---- Data refresh ------------------------------------------------------------------

static void refresh(void) {
  switch (screen) {
    case SCREEN_PINNED:
      if (pin_count == 0) {
        rows_clear();
        rows_render(false);
        status_set("Pin a train from Departures");
      } else {
        msg_send(CMD_LIST_PINS, s_from, s_to, -1, true);
      }
      break;
    case SCREEN_DEPARTURES:
      if (!s_from[0]) {
        rows_clear();
        rows_render(false);
        status_set("Set a start station");
      } else {
        msg_send(CMD_DEPARTURES, s_from, s_to, -1, true);
      }
      break;
    default:
      break;
  }
}

static int g_station_target = 0;   // 0 = start, 1 = destination
static char station_buf[4] = "";
static int station_pos = 0;        // which slot the cursor is on (0..3; 3 = save)

// ---- Click handling -----------------------------------------------------------------

static int sel_row = 0;

static void open_station(int target) {
  g_station_target = target;
  station_buf[0] = 0;
  window_stack_push(station_win, true);
}

static void select_click_handler(ClickRecognizerRef ref, void *ctx) {
  (void)ref; (void)ctx;
  if (screen == SCREEN_DEPARTURES && row_count > 0) {
    detail_from = SCREEN_DEPARTURES;
    screen = SCREEN_DETAIL;
    text_layer_set_text(title_layer, screen_title());
    status_set("Loading...");
    msg_send(CMD_DETAIL, s_from, s_to, sel_row, true);
  } else if (screen == SCREEN_PINNED && row_count > 0) {
    detail_from = SCREEN_PINNED;
    screen = SCREEN_DETAIL;
    text_layer_set_text(title_layer, screen_title());
    status_set("Tracking...");
    msg_send(CMD_TRACK_PIN, s_from, s_to, sel_row, true);
  }
}

static void up_click_handler(ClickRecognizerRef ref, void *ctx) {
  if (sel_row > 0) sel_row--;
  scroll_layer_scroll_up_click_handler(ref, ctx);
}

static void down_click_handler(ClickRecognizerRef ref, void *ctx) {
  if (sel_row < row_count - 1) sel_row++;
  scroll_layer_scroll_down_click_handler(ref, ctx);
}

static void back_click_handler(ClickRecognizerRef ref, void *ctx) {
  (void)ref; (void)ctx;
  if (screen == SCREEN_DETAIL) {
    screen = detail_from;
    sel_row = 0;
    rows_clear();
    text_layer_set_text(title_layer, screen_title());
    refresh();
  } else {
    window_stack_pop(true);
  }
}

// Long-press BACK toggles between the Pinned list and the Departures board.
static void toggle_list_long(ClickRecognizerRef ref, void *ctx) {
  (void)ref; (void)ctx;
  if (screen == SCREEN_DETAIL) return;
  screen = (screen == SCREEN_PINNED) ? SCREEN_DEPARTURES : SCREEN_PINNED;
  sel_row = 0;
  rows_clear();
  text_layer_set_text(title_layer, screen_title());
  refresh();
}

// Detail: long-press UP pins the viewed train; long-press DOWN unpins.
// Pinned list: long-press DOWN unpins the selected pin.
static void detail_pin_up(ClickRecognizerRef ref, void *ctx) {
  (void)ref; (void)ctx;
  if (screen != SCREEN_DETAIL) return;
  status_set("Pinning...");
  msg_send(CMD_PIN_ADD, s_from, s_to, sel_row, true);
}

static void unpin_down(ClickRecognizerRef ref, void *ctx) {
  (void)ref; (void)ctx;
  if (screen == SCREEN_DETAIL || screen == SCREEN_PINNED) {
    if (row_count == 0) return;
    // The service id rides in the selected row's code field (protocol below).
    Row *r = &rows[sel_row];
    if (r->code[0]) {
      pin_remove_by_service(r->code);
      msg_send(CMD_PIN_REMOVE, s_from, s_to, sel_row, true);
      vibes_double_pulse();
      if (screen == SCREEN_DETAIL) {
        screen = detail_from;
        rows_clear();
        text_layer_set_text(title_layer, screen_title());
      }
      refresh();
    }
  }
}

static void open_station_long(ClickRecognizerRef ref, void *ctx) {
  (void)ref; (void)ctx;
  if (screen == SCREEN_DEPARTURES || screen == SCREEN_PINNED) {
    open_station(s_from[0] ? 1 : 0);
  }
}

static void list_config_provider(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, select_click_handler);
  window_single_click_subscribe(BUTTON_ID_UP, up_click_handler);
  window_single_click_subscribe(BUTTON_ID_DOWN, down_click_handler);
  window_single_click_subscribe(BUTTON_ID_BACK, back_click_handler);
  window_long_click_subscribe(BUTTON_ID_UP, 700, detail_pin_up, NULL);
  window_long_click_subscribe(BUTTON_ID_DOWN, 700, unpin_down, NULL);
  window_long_click_subscribe(BUTTON_ID_SELECT, 900, open_station_long, NULL);
  window_long_click_subscribe(BUTTON_ID_BACK, 900, toggle_list_long, NULL);
}

// ---- Station window -------------------------------------------------------------------

static TextLayer *station_hint, *station_letters, *station_name;

static void station_render(void) {
  // Show typed letters and underline the cursor slot.
  static char display[8];
  int n = 0;
  for (int i = 0; i < 3; i++) {
    char c = station_buf[i] ? station_buf[i] : '_';
    if (i == station_pos) {
      display[n++] = c - 'A' + 'a';   // cursor slot shown lowercase
    } else {
      display[n++] = c;
    }
  }
  display[n] = 0;
  text_layer_set_text(station_letters, station_pos == 3 ? "SAVE" : display);
}

static void station_commit(void) {
  if (strlen(station_buf) != 3) {
    text_layer_set_text(station_hint, "3 letters needed");
    return;
  }
  if (g_station_target == 0) {
    strlcpy(s_from, station_buf, sizeof(s_from));
    s_from_name[0] = 0;
  } else {
    strlcpy(s_to, station_buf, sizeof(s_to));
    s_to_name[0] = 0;
  }
  settings_save();
  msg_send(CMD_STATION, station_buf, NULL, -1, false);
  window_stack_pop(true);
  refresh();
}

static void station_up(ClickRecognizerRef ref, void *ctx) {
  (void)ref; (void)ctx;
  if (station_pos < 3) {
    if (!station_buf[station_pos]) station_buf[station_pos] = 'A';
    else if (station_buf[station_pos] != 'Z') station_buf[station_pos]++;
    station_render();
    vibes_short_pulse();
  }
}

static void station_down(ClickRecognizerRef ref, void *ctx) {
  (void)ref; (void)ctx;
  if (station_pos < 3) {
    if (station_buf[station_pos] && station_buf[station_pos] != 'A') station_buf[station_pos]--;
    else station_buf[station_pos] = 0;
    station_render();
    vibes_short_pulse();
  }
}

static void station_select(ClickRecognizerRef ref, void *ctx) {
  (void)ref; (void)ctx;
  if (station_pos < 3) {
    if (station_buf[station_pos]) station_pos++;   // move to next slot
  } else {
    station_commit();
  }
  station_render();
}

static void station_back(ClickRecognizerRef ref, void *ctx) {
  (void)ref; (void)ctx;
  if (station_pos < 3 && strlen(station_buf) > 0 && !station_buf[station_pos]) {
    // BACK first erases the current slot, then steps back a slot.
    if (station_pos > 0) { station_pos--; station_buf[station_pos] = 0; }
    station_render();
  } else {
    window_stack_pop(true);
  }
}

static void station_config_provider(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_UP, station_up);
  window_single_click_subscribe(BUTTON_ID_DOWN, station_down);
  window_single_click_subscribe(BUTTON_ID_SELECT, station_select);
  window_single_click_subscribe(BUTTON_ID_BACK, station_back);
}

static void station_window_load(Window *w) {
  Layer *r = window_get_root_layer(w);
  GRect b = layer_get_bounds(r);

  station_hint = text_layer_create(GRect(0, 6, 144, 16));
  text_layer_set_background_color(station_hint, GColorClear);
  text_layer_set_font(station_hint, fonts_get_system_font(FONT_KEY_GOTHIC_14_BOLD));
  text_layer_set_text_color(station_hint, GColorLightGray);
  text_layer_set_text_alignment(station_hint, GTextAlignmentCenter);
  text_layer_set_text(station_hint, g_station_target ? "END STATION" : "START STATION");
  layer_add_child(r, text_layer_get_layer(station_hint));

  station_letters = text_layer_create(GRect(0, 34, 144, 50));
  text_layer_set_background_color(station_letters, GColorClear);
  text_layer_set_font(station_letters, fonts_get_system_font(FONT_KEY_BITHAM_42_BOLD));
  text_layer_set_text_color(station_letters, GColorWhite);
  text_layer_set_text_alignment(station_letters, GTextAlignmentCenter);
  layer_add_child(r, text_layer_get_layer(station_letters));
  station_render();

  station_name = text_layer_create(GRect(4, b.size.h - 60, 136, 56));
  text_layer_set_background_color(station_name, GColorClear);
  text_layer_set_font(station_name, fonts_get_system_font(FONT_KEY_GOTHIC_14));
  text_layer_set_text_color(station_name, GColorPictonBlue);
  text_layer_set_text_alignment(station_name, GTextAlignmentCenter);
  const char *cur = g_station_target ? s_to : s_from;
  const char *cur_name = g_station_target ? s_to_name : s_from_name;
  static char buf[96];
  if (cur[0] && cur_name[0]) {
    snprintf(buf, sizeof(buf), "Now: %s (%s)\nUP/DOWN letter\nSELECT next, then SAVE",
             cur_name, cur);
  } else if (cur[0]) {
    snprintf(buf, sizeof(buf), "Now: %s\nUP/DOWN letter\nSELECT next, then SAVE", cur);
  } else {
    strlcpy(buf, "UP/DOWN letter\nSELECT next, then SAVE", sizeof(buf));
  }
  text_layer_set_text(station_name, buf);
  layer_add_child(r, text_layer_get_layer(station_name));
}

// ---- AppMessage inbox --------------------------------------------------------------

static void inbox_received_handler(DictionaryIterator *iter, void *ctx) {
  Tuple *t;

  // Platform change on a pinned train: the phone detected the board now
  // shows a different platform than the one pinned. Shout about it.
  Tuple *plat_old = dict_find(iter, KEY_PIN_PLATFORM_OLD);
  Tuple *plat_new = dict_find(iter, KEY_PIN_PLATFORM_NEW);
  Tuple *plat_sid = dict_find(iter, KEY_PIN_SERVICE_ID);
  if (plat_old && plat_new && plat_old->length > 1 && plat_new->length > 1) {
    // Name the pin by its route where we can, so the user knows WHICH
    // train moved platforms when several are pinned.
    static char buf[96];
    const char *route = "";
    if (plat_sid && plat_sid->length > 1) {
      for (int i = 0; i < pin_count; i++) {
        if (strcmp(pins[i].service_id, plat_sid->value->cstring) == 0) {
          static char r[48];
          snprintf(r, sizeof(r), "%s>%s ", pins[i].from_crs, pins[i].to_crs);
          route = r;
          break;
        }
      }
    }
    snprintf(buf, sizeof(buf), "%sPLATFORM CHANGE: %s > %s",
             route, plat_old->value->cstring, plat_new->value->cstring);
    status_set(buf);
    vibes_long_pulse();
    // Fall through: the message may also carry refreshed Rows/pin data.
  }

  // Pin data attached to a rows message (list_pins / pin_add / track_pin).
  Tuple *sid = dict_find(iter, KEY_PIN_SERVICE_ID);
  Tuple *dep_t = dict_find(iter, KEY_PIN_DEP_TIME);
  Tuple *arr_t = dict_find(iter, KEY_PIN_ARR_TIME);
  if (sid && sid->length > 1) {
    char service_id[48], dep[16] = "", arr[16] = "";
    strlcpy(service_id, sid->value->cstring, sizeof(service_id));
    if (dep_t) strlcpy(dep, dep_t->value->cstring, sizeof(dep));
    if (arr_t) strlcpy(arr, arr_t->value->cstring, sizeof(arr));

    bool known = false;
    for (int i = 0; i < pin_count; i++) {
      if (strcmp(pins[i].service_id, service_id) == 0) { known = true; break; }
    }
    if (!known) {
      char status = ' ';
      // Best-effort status from the head row if present.
      if (row_count > 0) status = rows[0].status;
      if (pin_add(service_id,
                  s_from[0] ? s_from : "--",
                  s_to[0] ? s_to : "--",
                  s_from_name, s_to_name, dep, arr, status)) {
        schedule_pin_timers(pin_count - 1);
        status_set("Pinned - reminders set");
      } else {
        status_set("Pin limit reached");
      }
    }
  }

  t = dict_find(iter, KEY_ROWS);
  if (t) {
    rows_parse(t->value->cstring);
    rows_render(screen == SCREEN_DETAIL);

    Tuple *dep_min = dict_find(iter, KEY_PIN_DEP_MIN);
    Tuple *arr_min = dict_find(iter, KEY_PIN_ARR_MIN);
    if (dep_min && dep_min->value->int16 >= 0) {
      static char buf[64];
      int d = (int)dep_min->value->int16;
      int a = arr_min ? (int)arr_min->value->int16 : -1;
      if (a >= 0) snprintf(buf, sizeof(buf), "Departs in %d min / arrives in %d", d, a);
      else snprintf(buf, sizeof(buf), "Departs in %d min", d);
      status_set(buf);
    } else {
      status_set("");
    }
    return;
  }

  t = dict_find(iter, KEY_ERROR);
  if (t) {
    status_set(t->value->cstring);
    return;
  }

  t = dict_find(iter, KEY_RESOLVED_NAME);
  if (t) {
    Tuple *code = dict_find(iter, KEY_RESOLVED_CODE);
    char resolved[24];
    strlcpy(resolved, t->value->cstring, sizeof(resolved));
    if (code && code->length > 1 && strlen(code->value->cstring) == 3) {
      if (strcmp(code->value->cstring, s_from) == 0) {
        strlcpy(s_from_name, resolved, sizeof(s_from_name));
      } else if (strcmp(code->value->cstring, s_to) == 0) {
        strlcpy(s_to_name, resolved, sizeof(s_to_name));
      }
      settings_save();
    }
    return;
  }
}

static void inbox_dropped_handler(AppMessageResult reason, void *ctx) {
  (void)reason;
  status_set("Message dropped - try again");
}

static void outbox_failed_handler(DictionaryIterator *iter, AppMessageResult reason,
                                  void *ctx) {
  (void)iter; (void)reason;
  status_set("Phone unreachable - open the Pebble app");
}

// ---- Main window ------------------------------------------------------------------

static void window_load(Window *w) {
  Layer *root = window_get_root_layer(w);
  GRect b = layer_get_bounds(root);

  title_layer = text_layer_create(GRect(0, 2, 144, 20));
  text_layer_set_background_color(title_layer, GColorClear);
  text_layer_set_font(title_layer, fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD));
  text_layer_set_text_color(title_layer, GColorWhite);
  text_layer_set_text_alignment(title_layer, GTextAlignmentCenter);
  text_layer_set_text(title_layer, screen_title());
  layer_add_child(root, text_layer_get_layer(title_layer));

  status_layer = text_layer_create(GRect(4, b.size.h - 17, 136, 16));
  text_layer_set_background_color(status_layer, GColorClear);
  text_layer_set_font(status_layer, fonts_get_system_font(FONT_KEY_GOTHIC_14));
  text_layer_set_text_color(status_layer, GColorLightGray);
  text_layer_set_text_alignment(status_layer, GTextAlignmentCenter);
  layer_add_child(root, text_layer_get_layer(status_layer));

  scroll = scroll_layer_create(GRect(2, 22, 140, b.size.h - 42));
  scroll_layer_set_click_config_onto_window(scroll, w);
  layer_add_child(root, scroll_layer_get_layer(scroll));
}

static void window_unload(Window *w) {
  text_layer_destroy(title_layer);
  text_layer_destroy(status_layer);
  scroll_layer_destroy(scroll);
}

// ---- App lifecycle ------------------------------------------------------------------

static void init(void) {
  settings_load();
  pins_load();

  app_message_register_inbox_received(inbox_received_handler);
  app_message_register_inbox_dropped(inbox_dropped_handler);
  app_message_register_outbox_failed(outbox_failed_handler);
  app_message_open(app_message_inbox_size_maximum(), 512);

  win = window_create();
  window_set_window_handlers(win, (WindowHandlers){
    .load = window_load,
    .unload = window_unload,
  });
  window_set_click_config_provider(win, list_config_provider);
  window_stack_push(win, true);

  station_win = window_create();
  window_set_background_color(station_win, GColorBlack);
  window_set_window_handlers(station_win, (WindowHandlers){
    .load = station_window_load,
  });
  window_set_click_config_provider(station_win, station_config_provider);

  // Re-arm timers for surviving pins.
  for (int i = 0; i < pin_count; i++) schedule_pin_timers(i);

  refresh();
}

static void deinit(void) {
  window_destroy(win);
  window_destroy(station_win);
}

int main(void) {
  init();
  app_event_loop();
  deinit();
  return 0;
}
