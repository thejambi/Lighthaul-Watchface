#include "ui.h"
#include "settings.h"
#include "scheduler.h"
#include "autopilot.h"
#include "offers.h"

// The watchface: the docked star map as a clock. The gold route sweeps to a
// new offer every minute; on the hour the ship flies it. One window, five
// draw-states — a watchface gets no buttons, so scenes time themselves out.

typedef enum { MODE_MAP, MODE_FLIGHT, MODE_RESULTS, MODE_SUMMARY, MODE_INFO } Mode;

#define FLIGHT_MS 4200
#define FLIGHT_TICK_MS 50
#define RESULTS_MS 8000
#define SUMMARY_MS 10000
#define INFO_MS 6000
#define N_STARS 26

static Window *s_win;
static Layer *s_layer;
static Mode s_mode = MODE_MAP;
static AppTimer *s_timer;              // scene timeout / flight animation
static int s_elapsed;                  // flight ms
static GPoint s_stars[N_STARS];
static int s_hour, s_min, s_mday, s_mon, s_wday;
static bool s_bt_ok = true;
static uint8_t s_batt = 100;

static const char *WD[7] = { "SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT" };
static const char *MO[12] = { "JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                              "JUL", "AUG", "SEP", "OCT", "NOV", "DEC" };

static void fmt_time(char *buf, size_t cap) {
  int h = s_hour;
  if (!clock_is_24h_style()) { h %= 12; if (h == 0) h = 12; }
  if (clock_is_24h_style() || g_cfg.leading_zero)
    snprintf(buf, cap, "%02d:%02d", h, s_min);
  else
    snprintf(buf, cap, "%d:%02d", h, s_min);
}

static double ease(double t) { return t * t * (3 - 2 * t); }   // smoothstep

// Two independent axes now: chart_mode() says whether the economy is on
// screen, health_on() says whether the body's numbers are. On tall rects
// they no longer compete — health lives in the top corner grid.
static bool chart_mode(void) { return g_cfg.face_mode == FMODE_CHART; }
static bool health_on(void) { return g_cfg.show_health; }
// Tall rects — emery alone today; gabbro is round despite its 260px — carry
// health in the corner grid beside the date. Everything else still trades
// the line above the gauge for it.
#define IS_GRID(b) (!IS_ROUND && !IS_COMPACT(b))

// The shake peek: sleep is the one figure the face never shows standing, so
// it borrows the pulse's slot for a few seconds when you flick your wrist.
#define SLEEP_PEEK_MS 6000
static time_t s_sleep_peek_at;
static AppTimer *s_peek_timer;

static bool sleep_peek(void) {
  return s_sleep_peek_at != 0 &&
         time(NULL) - s_sleep_peek_at < SLEEP_PEEK_MS / 1000;
}

static void peek_expire(void *ctx) {
  s_peek_timer = NULL;
  s_sleep_peek_at = 0;
  if (s_layer) layer_mark_dirty(s_layer);
}

// ---------------------------------------------------------------------------
// Health — chart mode trades the economy readouts for the pilot's own body.
// Values are peeked at draw time; the minute tick is refresh enough.
// ---------------------------------------------------------------------------
static void fmt_thousands(char *buf, size_t cap, int v) {
  if (v >= 1000) snprintf(buf, cap, "%d,%03d", v / 1000, v % 1000);
  else snprintf(buf, cap, "%d", v);
}

// DEV_FAKE_HEALTH: synthetic sleep/steps/HR/minute curve — the emulator has
// no health history, so this is the only way to see these features render.
//#define DEV_FAKE_HEALTH

#if defined(PBL_HEALTH)
static int steps_today(void) {
#ifdef DEV_FAKE_HEALTH
  return 8842;
#endif
  return (int)health_service_sum_today(HealthMetricStepCount);
}
static int walked_m_today(void) {
#ifdef DEV_FAKE_HEALTH
  return 6300;
#endif
  return (int)health_service_sum_today(HealthMetricWalkedDistanceMeters);
}
static int sleep_secs(void) {
#ifdef DEV_FAKE_HEALTH
  return 7 * 3600 + 42 * 60;
#endif
  time_t start = time_start_of_today(), end = time(NULL);
  HealthServiceAccessibilityMask m =
      health_service_metric_accessible(HealthMetricSleepSeconds, start, end);
  if (!(m & HealthServiceAccessibilityMaskAvailable)) return 0;
  return (int)health_service_sum_today(HealthMetricSleepSeconds);
}
static int step_goal(void) {
  time_t start = time_start_of_today();
  HealthValue avg = health_service_sum_averaged(HealthMetricStepCount,
      start, start + SECONDS_PER_DAY, HealthServiceTimeScopeDaily);
  return avg >= 500 ? (int)avg : 10000;   // no history yet: a classic 10k
}
static int hr_bpm(void) {
#ifdef DEV_FAKE_HEALTH
  return 68;
#endif
#if PBL_API_EXISTS(health_service_peek_current_value)
  return (int)health_service_peek_current_value(HealthMetricHeartRateBPM);
#else
  return 0;
#endif
}

// ---------------------------------------------------------------------------
// Past-hour activity trace — chart mode's gauge. Three lessons inherited from
// ActiveHour: minute-history records can be missing or is_invalid (their
// .steps is undefined garbage — never read it); the newest ~15 minutes land
// in delayed batches, so refetch once just past the next quarter-hour; and
// the current minute is tracked live by diffing sum_today, never the
// (expensive, laggy) history API.
// ---------------------------------------------------------------------------
// ActiveHour's rule, adopted: last night's sleep holds the step slot until
// you've actually got up and moved. Past the wake threshold, steps take it
// back for the rest of the day. (With no sleep recorded there's nothing to
// hold the slot with, so steps keep it.)
static bool sleep_in_step_slot(void) {
  return g_cfg.show_sleep && steps_today() <= (int)g_cfg.wake_threshold &&
         sleep_secs() > 0;
}

// "6h 32m" — the slot says what it is by its shape; no unit tail needed
static void fmt_sleep(char *buf, size_t cap, int secs) {
  if (secs < 0) secs = 0;
  snprintf(buf, cap, "%uh %um", ((unsigned)secs / 3600u) % 100u,
           ((unsigned)secs / 60u) % 60u);
}

static uint8_t s_minsteps[60];       // steps per wall-clock minute of the hour
static int s_step_snap = -1;         // sum_today at the current minute's start
static bool s_refetch_pending;

static void fetch_minute_history(void) {
#ifdef DEV_FAKE_HEALTH
  // a believable hour: sat still, a 6-min walk, quiet, errands, just walked
  for (int i = 0; i < 60; i++) {
    int ago = 59 - i;                     // minutes before now
    int st = 0;
    if (ago >= 40 && ago < 46) st = 70 + (i * 7) % 40;
    else if (ago >= 12 && ago < 22) st = 15 + (i * 5) % 30;
    else if (ago < 4) st = 55 + (i * 11) % 45;
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    s_minsteps[((t->tm_min - ago) % 60 + 60) % 60] = st;
  }
  return;
#endif
  time_t now = time(NULL);
  struct tm *t = localtime(&now);
  int cur = t->tm_min;
  HealthMinuteData *md = malloc(60 * sizeof *md);
  if (!md) return;
  time_t end = now, start = now - SECONDS_PER_HOUR;
  uint32_t nrec = health_service_get_minute_history(md, 60, &start, &end);
  for (uint32_t i = 0; i < nrec; i++) {
    int idx = ((int)i + 1 + cur) % 60;
    if (!md[i].is_invalid) s_minsteps[idx] = md[i].steps;
  }
  free(md);
}

static void minute_track(struct tm *t) {   // every minute tick
  s_minsteps[t->tm_min] = 0;               // fresh minute starts still
  s_step_snap = steps_today();
  if (s_refetch_pending && t->tm_min % 15 == 1) {
    fetch_minute_history();                // the delayed batch has landed
    s_refetch_pending = false;
  }
}

static int minute_steps_live(void) {       // this minute so far, at draw time
  if (s_step_snap < 0) return 0;
  int d = steps_today() - s_step_snap;
  return d > 0 ? d : 0;
}

static void health_evt(HealthEventType e, void *ctx) {
  if (e == HealthEventMovementUpdate) face_poke();   // live spark growth
}

static void health_init(void) {
  fetch_minute_history();
  s_refetch_pending = true;
  s_step_snap = steps_today();
  health_service_events_subscribe(health_evt, NULL);
}
static void health_deinit(void) { health_service_events_unsubscribe(); }
#else
static int steps_today(void)    { return 0; }
static int walked_m_today(void) { return 0; }
static int step_goal(void)      { return 10000; }
static int hr_bpm(void)         { return 0; }
static int sleep_secs(void)     { return 0; }
static bool sleep_in_step_slot(void) { return false; }
static void fmt_sleep(char *b, size_t c, int s) { (void)s; snprintf(b, c, "0h 0m"); }
static uint8_t s_minsteps[60];
static void minute_track(struct tm *t) { (void)t; }
static int minute_steps_live(void) { return 0; }
static void health_init(void) {}
static void health_deinit(void) {}
#endif

// ---------------------------------------------------------------------------
// Weather — the phone fetches (Open-Meteo, see pkjs), the watch just shows
// the latest number. Persisted so a face restart keeps the last reading;
// hidden once it goes stale.
// ---------------------------------------------------------------------------
#define KEY_WEATHER 30
typedef struct { int32_t at; int16_t temp; } WeatherSave;
static int16_t s_temp;
static int32_t s_temp_at;            // epoch of the reading, 0 = never

void face_set_temp(int temp) {
  s_temp = temp;
  s_temp_at = (int32_t)time(NULL);
  WeatherSave w = { s_temp_at, s_temp };
  persist_write_data(KEY_WEATHER, &w, sizeof w);
  face_poke();
}

static bool temp_fresh(void) {
  return g_cfg.weather_on && s_temp_at != 0 &&
         time(NULL) - s_temp_at < 3 * SECONDS_PER_HOUR;
}

static void weather_load(void) {
  if (persist_exists(KEY_WEATHER) &&
      persist_get_size(KEY_WEATHER) == (int)sizeof(WeatherSave)) {
    WeatherSave w;
    persist_read_data(KEY_WEATHER, &w, sizeof w);
    s_temp_at = w.at;
    s_temp = w.temp;
  }
}

// ---------------------------------------------------------------------------
// Scene switching
// ---------------------------------------------------------------------------
static void cancel_timer(void) {
  if (s_timer) { app_timer_cancel(s_timer); s_timer = NULL; }
}

static void back_to_map(void *ctx) {
  s_timer = NULL;
  s_mode = MODE_MAP;
  if (s_layer) layer_mark_dirty(s_layer);
}

static void enter_card(Mode m, uint32_t ms) {
  cancel_timer();
  s_mode = m;
  s_timer = app_timer_register(ms, back_to_map, NULL);
  if (s_layer) layer_mark_dirty(s_layer);
}

static void flight_tick(void *ctx) {
  s_elapsed += FLIGHT_TICK_MS;
  if (s_elapsed >= FLIGHT_MS + 400) {    // hold the final frame a beat
    s_timer = NULL;
    if (chart_mode()) back_to_map(NULL); // no invoice to read
    else enter_card(MODE_RESULTS, RESULTS_MS);
    return;
  }
  if (s_layer) layer_mark_dirty(s_layer);
  s_timer = app_timer_register(FLIGHT_TICK_MS, flight_tick, NULL);
}

static void enter_flight(void) {
  cancel_timer();
  s_mode = MODE_FLIGHT;
  s_elapsed = 0;
  GRect b = layer_get_bounds(s_layer);
  for (int i = 0; i < N_STARS; i++)
    s_stars[i] = GPoint(rand() % b.size.w, rand() % b.size.h);
  s_timer = app_timer_register(FLIGHT_TICK_MS, flight_tick, NULL);
  layer_mark_dirty(s_layer);
}

static void do_vibe(void) {
  if (quiet_time_is_active()) return;
  if (chart_mode()) {
    // outcomes are hidden, so a hop is just a hop: one quiet pulse
    if (g_cfg.vibe_mode == VIBE_DELIVERY) vibes_short_pulse();
    return;
  }
  if (g_cfg.vibe_mode == VIBE_DELIVERY) {
    if (g_last.ok) vibes_double_pulse();
    else vibes_short_pulse();
  } else if (g_cfg.vibe_mode == VIBE_RECORDS) {
    if (g_last.licensed) vibes_double_pulse();
  }
}

void face_show_run(void) {
  do_vibe();
  if (!s_layer) return;
  if (g_cfg.cutscene == CUT_FULL) enter_flight();
  else if (g_cfg.cutscene == CUT_RESULTS && !chart_mode())
    enter_card(MODE_RESULTS, RESULTS_MS);
  else layer_mark_dirty(s_layer);
}

void face_show_summary(void) {
  if (!s_layer) return;
  if (chart_mode()) { layer_mark_dirty(s_layer); return; }   // all ledger — skip
  enter_card(MODE_SUMMARY, SUMMARY_MS);
}

void face_poke(void) {
  if (s_layer) layer_mark_dirty(s_layer);
}

// ---------------------------------------------------------------------------
// Star map projection — same chart as the game: core cluster sets the scale,
// deep halo stations pin to the frame edge along their true bearing.
// ---------------------------------------------------------------------------
typedef struct {
  GRect area;
  float cx, cz, scale;
  int mx, my;
} Proj;

static Proj make_proj(GRect area) {
  Proj p;
  float minx = 1e9f, maxx = -1e9f, minz = 1e9f, maxz = -1e9f;
  for (int i = 0; i < g_n_stations; i++) {
    Station *s = &g_stations[i];
    if (s->deep) continue;
    if (s->x < minx) minx = s->x;
    if (s->x > maxx) maxx = s->x;
    if (s->z < minz) minz = s->z;
    if (s->z > maxz) maxz = s->z;
  }
  float dx = maxx - minx, dz = maxz - minz;
  if (dx < 1) dx = 1;
  if (dz < 1) dz = 1;
  float sx = (area.size.w - 16) / dx, sz = (area.size.h - 16) / dz;
  p.area = area;
  p.scale = sx < sz ? sx : sz;
  p.cx = (minx + maxx) / 2;
  p.cz = (minz + maxz) / 2;
  p.mx = area.origin.x + area.size.w / 2;
  p.my = area.origin.y + area.size.h / 2;
  return p;
}

static GPoint proj_of(const Proj *p, int idx) {
  Station *s = &g_stations[idx];
  float dx = s->x - p->cx, dz = s->z - p->cz;
  if (!s->deep)
    return GPoint(p->mx + (int)(dx * p->scale), p->my + (int)(dz * p->scale));
  int hw = p->area.size.w / 2 - 7, hh = p->area.size.h / 2 - 7;
  if (hw < 4) hw = 4;
  if (hh < 4) hh = 4;
  float ax = dx < 0 ? -dx : dx, az = dz < 0 ? -dz : dz;
  float t = 1e9f;
  if (ax > 1e-4f) { float tx = hw / ax; if (tx < t) t = tx; }
  if (az > 1e-4f) { float tz = hh / az; if (tz < t) t = tz; }
  if (t > 1e8f) t = 0;
  return GPoint(p->mx + (int)(dx * t), p->my + (int)(dz * t));
}

// ---------------------------------------------------------------------------
// MAP — the resting face
// ---------------------------------------------------------------------------
// Chrome budget shared by the map and the info overlay that sits on it.
// Chart mode's gauge is a 10px activity trace instead of a 2px fuel line,
// so its top chrome runs deeper — but the tall rects (emery) have slack
// under their big clock, so they pay half and the map keeps the rest.
static void chrome_metrics(GRect b, int *top_h, int *bot_h, int *inset) {
  bool round = IS_ROUND, compact = IS_COMPACT(b);
  // Tall rects: the corner grid runs to y=46, and the sparkline (when health
  // is on) takes the 10px below it — so 56 with health, 48 without. The
  // fuel gauge no longer lives up here; it rides the panel divider.
  *top_h = round ? 48 : (compact ? 50 : (health_on() ? 56 : 48));
  *bot_h = round ? 62 : (compact ? 36 : 50);
  *inset = round ? 24 : 0;
  if (health_on() && (round || compact)) *top_h += 8;
}

// how badly a label box sits on the route: the line sampled at nine points
static int route_cross(GRect r, GPoint a, GPoint b) {
  int s = 0;
  for (int k = 0; k <= 8; k++) {
    int qx = a.x + (b.x - a.x) * k / 8, qy = a.y + (b.y - a.y) * k / 8;
    if (qx >= r.origin.x && qx < r.origin.x + r.size.w &&
        qy >= r.origin.y && qy < r.origin.y + r.size.h)
      s += 25;
  }
  return s;
}

static void draw_map(GContext *ctx, GRect b) {
  bool round = IS_ROUND, compact = IS_COMPACT(b);
  int top_h, bot_h, inset;
  chrome_metrics(b, &top_h, &bot_h, &inset);
  char buf[96], t1[16];

  // --- clock
  fmt_time(t1, sizeof t1);
  if (round) {
    graphics_context_set_text_color(ctx, GColorWhite);
    graphics_draw_text(ctx, t1,
                       fonts_get_system_font(FONT_KEY_LECO_26_BOLD_NUMBERS_AM_PM),
                       GRect(0, 2, b.size.w, 28), GTextOverflowModeTrailingEllipsis,
                       GTextAlignmentCenter, NULL);
  } else {
    graphics_context_set_text_color(ctx, GColorWhite);
    graphics_draw_text(ctx, t1,
                       fonts_get_system_font(compact ? FONT_KEY_LECO_32_BOLD_NUMBERS
                                                     : FONT_KEY_LECO_36_BOLD_NUMBERS),
                       GRect(2, -2, b.size.w - 46, compact ? 34 : 38),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    if (compact) {
      if (g_cfg.date_format != DATE_OFF) {
        const char *l1 = g_cfg.date_format == DATE_DAYNUM ? WD[s_wday] : MO[s_mon];
        snprintf(buf, sizeof buf, "%d", s_mday);
        graphics_context_set_text_color(ctx, COL_DIM);
        graphics_draw_text(ctx, l1, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                           GRect(b.size.w - 44, -3, 40, 16),
                           GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
        graphics_context_set_text_color(ctx, GColorWhite);
        graphics_draw_text(ctx, buf, fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD),
                           GRect(b.size.w - 44, 10, 40, 20),
                           GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
      }
    } else {
      // --- the corner grid: three health rows facing three day rows across a
      // hairline —  8,842 | SAT / 6.3 km | 25 / 68 bpm | 74°. The health
      // column only appears when health is on; the day column always does,
      // in the same place either way, so toggling health never moves the date.
      GFont f14 = fonts_get_system_font(FONT_KEY_GOTHIC_14);
      GFont f14b = fonts_get_system_font(FONT_KEY_GOTHIC_14_BOLD);
      int sep_x = b.size.w - 37;
      int day_x = sep_x + 5, day_w = b.size.w - day_x - 2;
      int r0 = 0, r1 = 14, r2 = 28;
      if (g_cfg.date_format != DATE_OFF) {
        const char *l1 = g_cfg.date_format == DATE_DAYNUM ? WD[s_wday] : MO[s_mon];
        graphics_context_set_text_color(ctx, COL_DIM);
        graphics_draw_text(ctx, l1, f14b, GRect(day_x, r0, day_w, 18),
                           GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
        snprintf(buf, sizeof buf, "%d", s_mday);
        graphics_context_set_text_color(ctx, GColorWhite);
        graphics_draw_text(ctx, buf, f14, GRect(day_x, r1, day_w, 18),
                           GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
      }
      if (temp_fresh()) {
        snprintf(buf, sizeof buf, "%d\xC2\xB0", (int)s_temp);
        graphics_context_set_text_color(ctx, COL_DIM);
        graphics_draw_text(ctx, buf, f14, GRect(day_x, r2, day_w, 18),
                           GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
      }
      if (health_on()) {
        graphics_context_set_stroke_color(ctx, COL_FAINT);
        graphics_context_set_stroke_width(ctx, 1);
        graphics_draw_line(ctx, GPoint(sep_x, 3), GPoint(sep_x, 44));
        // every value flush right against the rule; steps drop their label,
        // since the longest number deserves the room
        GSize tmsz = graphics_text_layout_get_content_size(t1,
            fonts_get_system_font(FONT_KEY_LECO_36_BOLD_NUMBERS),
            GRect(0, 0, b.size.w, 40), GTextOverflowModeTrailingEllipsis,
            GTextAlignmentLeft);
        int num_x = 2 + tmsz.w + 4;
        int num_w = sep_x - 4 - num_x;
        if (num_w < 12) num_w = 12;
        int num_r = sep_x - 4;
        graphics_context_set_text_color(ctx, COL_GOOD);
        char v[16];
        // Right-alignment by hand: measure, then draw left-aligned at
        // (right edge - width). The renderer's own right-aligned layout
        // misplaced interior glyphs when the box ran near its width.
        #define GRID_ROW(str, font, row) do { \
          GSize _s = graphics_text_layout_get_content_size((str), (font), \
              GRect(0, 0, 200, 18), GTextOverflowModeTrailingEllipsis, \
              GTextAlignmentLeft); \
          int _x = num_r - _s.w; \
          if (_x < num_x) _x = num_x; \
          graphics_draw_text(ctx, (str), (font), GRect(_x, (row), _s.w + 6, 18), \
              GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL); \
        } while (0)
        // Steps draw in GOTHIC_18_BOLD, not 14 — partly for presence, and
        // partly because the 14-bold digit '4' has a broken advance that
        // fuses it into its left neighbor ("8,842" mashed). 18-bold is clean.
        GFont f18b = fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD);
        bool slp_slot = sleep_in_step_slot();
        if (slp_slot) fmt_sleep(v, sizeof v, sleep_secs());
        else fmt_thousands(v, sizeof v, steps_today());
        GSize ssz = graphics_text_layout_get_content_size(v, f18b,
            GRect(0, 0, 200, 22), GTextOverflowModeTrailingEllipsis,
            GTextAlignmentLeft);
        if (ssz.w > num_w - 4) {         // tight gap: shed the separator
          if (slp_slot) snprintf(v, sizeof v, "%uh%02um",
              ((unsigned)sleep_secs() / 3600u) % 100u,
              ((unsigned)sleep_secs() / 60u) % 60u);
          else snprintf(v, sizeof v, "%d", steps_today());
        }
        // sleep keeps the steps row's weight and baseline, so the slot
        // doesn't visibly jump when the threshold flips it over
        GRID_ROW(v, f18b, r0 - 3);
        char km[12];
        fmt1(km, sizeof km, walked_m_today() / 1000.0);
        snprintf(v, sizeof v, "%s km", km);
        GRID_ROW(v, f14, r1);
        // the peek only has something to say once the step slot has stopped
        // showing the night itself
        int ss = (sleep_peek() && !slp_slot) ? sleep_secs() : 0;
        if (ss > 0) {                    // the shake peek rides the pulse's row
          unsigned hh = ((unsigned)ss / 3600u) % 100u, mm = ((unsigned)ss / 60u) % 60u;
          snprintf(v, sizeof v, "%u:%02u slp", hh, mm);
          GRID_ROW(v, f14, r2);
        } else {
          int hr = hr_bpm();
          if (hr > 0) {
            snprintf(v, sizeof v, "%d bpm", hr);
            GRID_ROW(v, f14, r2);
          }
        }
        #undef GRID_ROW
      }
    }
  }

  // --- the line above the gauge. Tall rects don't use it at all: health sits
  // in the corner grid, the ledger rides the contract panel, and the station
  // names itself on the map. Smaller screens still trade it away for health.
  int gh = health_on() ? 10 : 0;           // the sparkline's band, if any
  if (!IS_GRID(b)) {
    bool drew = false;
    if (health_on()) {
      char st[16], km[16], tail[16] = "";
      bool slp_slot = sleep_in_step_slot();
      fmt1(km, sizeof km, walked_m_today() / 1000.0);
      int ss = (sleep_peek() && !slp_slot) ? sleep_secs() : 0;
      if (ss > 0) {
        unsigned hh = ((unsigned)ss / 3600u) % 100u, mm = ((unsigned)ss / 60u) % 60u;
        snprintf(tail, sizeof tail, "  %uh%02um", hh, mm);
      } else {
        int hr = hr_bpm();
        if (hr > 0) snprintf(tail, sizeof tail, "  %dbpm", hr);
      }
      // the round screens are too narrow for the word "steps" — the bare
      // number beside km and bpm says the same thing. Sleep never carries a
      // label either: "6h 32m" can only be one thing.
      if (slp_slot) {
        fmt_sleep(st, sizeof st, sleep_secs());
        snprintf(buf, sizeof buf, "%s  %skm%s", st, km, tail);
      } else {
        fmt_thousands(st, sizeof st, steps_today());
        if (round) snprintf(buf, sizeof buf, "%s  %skm%s", st, km, tail);
        else snprintf(buf, sizeof buf, "%s steps  %skm%s", st, km, tail);
      }
      graphics_context_set_text_color(ctx, COL_GOOD);
      drew = true;
    } else if (!chart_mode()) {
      snprintf(buf, sizeof buf, "$%ld  x%d", (long)g.credits, g.deliveries);
      graphics_context_set_text_color(ctx, COL_DIM);
      drew = true;
    }
    if (drew)
      graphics_draw_text(ctx, buf, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                         GRect(inset, top_h - 16 - gh, b.size.w - 2 * inset, 16),
                         GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
  }

  // --- the gold strip is the sparkline's alone now: the past hour minute by
  // minute, the area under the activity curve filled gold. (The fuel tank
  // moved to the panel divider, where the contract it feeds can see it.)
  int gx0 = round ? 40 : 2, gw = b.size.w - 2 * gx0;
  int gy0 = top_h - gh;
  if (health_on()) {
    int live = minute_steps_live();
    s_minsteps[s_min] = live > 255 ? 255 : live;
#ifdef PBL_COLOR
    // a faint ruler behind the curve: full-height tick at the hour boundary,
    // short ticks each 5 minutes — orange rides on plain black otherwise.
    // (B&W skips the ruler: white ticks would read as activity.)
    graphics_context_set_fill_color(ctx, COL_FAINT);
    graphics_fill_rect(ctx, GRect(gx0, gy0, gw, 1), 0, GCornerNone);   // ceiling
    for (int i = 0; i < 60; i++) {
      int wall = (s_min + 1 + i) % 60;
      if (wall % 5) continue;
      graphics_fill_rect(ctx, GRect(gx0 + gw * i / 60, gy0, 1, wall == 0 ? gh : 3),
                         0, GCornerNone);
    }
#endif
    graphics_context_set_fill_color(ctx, COL_GOLD);
    const int cap = 90;                    // ~a solid minute of walking
    for (int i = 0; i < 60; i++) {         // left = 59 min ago, right = now
      int x = gx0 + gw * i / 60, xe = gx0 + gw * (i + 1) / 60;
      int st = s_minsteps[(s_min + 1 + i) % 60];
      if (st > cap) st = cap;
      int hcol = 1 + st * (gh - 1) / cap;
      graphics_fill_rect(ctx, GRect(x, gy0 + gh - hcol, xe - x, hcol), 0, GCornerNone);
    }
  }

  GRect map_area = GRect(inset, top_h + 2, b.size.w - 2 * inset,
                         b.size.h - top_h - bot_h - 2);
  Proj pj = make_proj(map_area);

  // the minute's offer, off the windowed all-destinations board
  Contract oc;
  offers_get(offers_sel(s_hour, s_min), offers_window(s_hour, s_min), &oc);

  // --- selected route (under the dots)
  GPoint here = proj_of(&pj, g.station);
  GPoint dst = proj_of(&pj, oc.to);
  graphics_context_set_stroke_color(ctx, COL_GOLD);
  graphics_context_set_stroke_width(ctx, 2);
  graphics_draw_line(ctx, here, dst);

  // --- both map labels pick their spots before either is drawn, so the
  // station's name can dodge the target's. Four candidates around each
  // marker, scored against the frame, the route line (sampled), and — for
  // the station — the target's chosen rect. Ties break toward the earlier
  // candidate, which is the side facing away from the route.
  #define LBL_W 62
  #define LBL_H 16
  GRect tl_rect = GRect(0, 0, 0, 0), hl_rect = GRect(0, 0, 0, 0);
  GTextAlignment tl_align = GTextAlignmentLeft, hl_align = GTextAlignmentLeft;
  bool label_here = oc.to != (int)g.station;
  #define SCORE_FRAME(r) \
    (((r).origin.x < map_area.origin.x - 2 || (r).origin.y < map_area.origin.y || \
      (r).origin.x + (r).size.w > map_area.origin.x + map_area.size.w + 2 || \
      (r).origin.y + (r).size.h > map_area.origin.y + map_area.size.h) ? 1000 : 0)
  #define SCORE_ROUTE(r) route_cross((r), here, dst)
  // the target's label prefers the side opposite the incoming route
  {
    GRect cand[4]; GTextAlignment al[4];
    bool right_first = here.x <= dst.x;
    cand[0] = right_first ? GRect(dst.x + 6, dst.y - 8, LBL_W, LBL_H)
                          : GRect(dst.x - LBL_W - 6, dst.y - 8, LBL_W, LBL_H);
    al[0]   = right_first ? GTextAlignmentLeft : GTextAlignmentRight;
    cand[1] = right_first ? GRect(dst.x - LBL_W - 6, dst.y - 8, LBL_W, LBL_H)
                          : GRect(dst.x + 6, dst.y - 8, LBL_W, LBL_H);
    al[1]   = right_first ? GTextAlignmentRight : GTextAlignmentLeft;
    cand[2] = GRect(dst.x - LBL_W / 2, dst.y - 21, LBL_W, LBL_H);
    al[2]   = GTextAlignmentCenter;
    cand[3] = GRect(dst.x - LBL_W / 2, dst.y + 7, LBL_W, LBL_H);
    al[3]   = GTextAlignmentCenter;
    int best = 0, best_score = 1 << 20;
    for (int c = 0; c < 4; c++) {
      int score = c + SCORE_FRAME(cand[c]) + SCORE_ROUTE(cand[c]);
      if (score < best_score) { best_score = score; best = c; }
    }
    tl_rect = cand[best];
    tl_align = al[best];
  }
  // the station's label then dodges the target's
  if (label_here) {
    GRect cand[4]; GTextAlignment al[4];
    bool left_first = dst.x >= here.x;   // route leaves right → name goes left
    cand[0] = left_first ? GRect(here.x - LBL_W - 6, here.y - 8, LBL_W, LBL_H)
                         : GRect(here.x + 6, here.y - 8, LBL_W, LBL_H);
    al[0]   = left_first ? GTextAlignmentRight : GTextAlignmentLeft;
    cand[1] = left_first ? GRect(here.x + 6, here.y - 8, LBL_W, LBL_H)
                         : GRect(here.x - LBL_W - 6, here.y - 8, LBL_W, LBL_H);
    al[1]   = left_first ? GTextAlignmentLeft : GTextAlignmentRight;
    cand[2] = GRect(here.x - LBL_W / 2, here.y + 7, LBL_W, LBL_H);
    al[2]   = GTextAlignmentCenter;
    cand[3] = GRect(here.x - LBL_W / 2, here.y - 21, LBL_W, LBL_H);
    al[3]   = GTextAlignmentCenter;
    int best = 0, best_score = 1 << 20;
    for (int c = 0; c < 4; c++) {
      GRect r = cand[c];
      int score = c + SCORE_FRAME(r) + SCORE_ROUTE(r);
      if (!(r.origin.x + r.size.w < tl_rect.origin.x ||
            tl_rect.origin.x + tl_rect.size.w < r.origin.x ||
            r.origin.y + r.size.h < tl_rect.origin.y ||
            tl_rect.origin.y + tl_rect.size.h < r.origin.y))
        score += 200;                    // sits on the target's label
      if (score < best_score) { best_score = score; best = c; }
    }
    hl_rect = cand[best];
    hl_align = al[best];
  }

  // --- stations: every port is an offer now, so dots stay plain — only the
  // minute's target gets the cyan halo
  for (int i = 0; i < g_n_stations; i++) {
    Station *s = &g_stations[i];
    if (s->deep && !g.deep_license) continue;
    bool is_target = oc.to == i;
    bool is_here = (i == (int)g.station);
    if (s->deep && !g_cfg.show_signposts && !is_target && !is_here) continue;
    GPoint p = proj_of(&pj, i);
    if (s->deep) {
      int r = (is_target || is_here) ? 3 : 2;
      graphics_context_set_fill_color(ctx, is_here ? COL_GOLD
                                                   : (is_target ? COL_CYAN : COL_DIM));
      graphics_fill_rect(ctx, GRect(p.x - r, p.y - r, r * 2 + 1, r * 2 + 1), 0, GCornerNone);
      if (is_here) {
        graphics_context_set_stroke_color(ctx, COL_GOLD);
        graphics_context_set_stroke_width(ctx, 1);
        graphics_draw_circle(ctx, p, 6);
      }
    } else if (is_here) {
      graphics_context_set_fill_color(ctx, COL_GOLD);
      graphics_fill_circle(ctx, p, 3);
      graphics_context_set_stroke_color(ctx, COL_GOLD);
      graphics_context_set_stroke_width(ctx, 1);
      graphics_draw_circle(ctx, p, 6);
    } else if (is_target) {
      graphics_context_set_fill_color(ctx, COL_CYAN);
      graphics_fill_circle(ctx, p, 4);
    } else {
      graphics_context_set_fill_color(ctx, GColorWhite);
      graphics_fill_circle(ctx, p, 2);
    }
    // the two named dots: where the minute points, and where you're docked
    if (is_target || (is_here && label_here)) {
      char tn[NAME_LEN];
      station_short_name(i, tn, sizeof tn);
      graphics_context_set_text_color(ctx, is_target ? COL_CYAN : COL_GOLD);
      graphics_draw_text(ctx, tn, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                         is_target ? tl_rect : hl_rect,
                         GTextOverflowModeTrailingEllipsis,
                         is_target ? tl_align : hl_align, NULL);
    }
  }
  #undef SCORE_FRAME
  #undef SCORE_ROUTE
  #undef LBL_W
  #undef LBL_H

  // --- comms / power, tucked into the map corners
  if (g_cfg.show_bt && !s_bt_ok) {
    graphics_context_set_text_color(ctx, COL_BAD);
    graphics_draw_text(ctx, "BT!", fonts_get_system_font(FONT_KEY_GOTHIC_14),
                       GRect(inset + 2, top_h + 2, 26, 16),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  }
  if (g_cfg.show_battery) {
    int bx = b.size.w - inset - 19, by = top_h + 5;
    graphics_context_set_stroke_color(ctx, COL_FAINT);
    graphics_context_set_stroke_width(ctx, 1);
    graphics_draw_rect(ctx, GRect(bx, by, 14, 7));
    graphics_fill_rect(ctx, GRect(bx + 14, by + 2, 2, 3), 0, GCornerNone);
    graphics_context_set_fill_color(ctx, s_batt <= 20 ? COL_BAD : COL_DIM);
    graphics_fill_rect(ctx, GRect(bx + 2, by + 2, s_batt / 10, 3), 0, GCornerNone);
  }

  // --- bottom panel: the minute's contract, or in chart mode the station
  // you're docked at. The divider is the fuel gauge now — gold to the left
  // of the tank's level, faint the rest of the way, right where the contract
  // it has to feed can see it.
  int y = b.size.h - bot_h;
  int px = round ? 26 : 4;
  int pw = b.size.w - 2 * px;
  GTextAlignment align = round ? GTextAlignmentCenter : GTextAlignmentLeft;
  {
    int lx0 = inset, lx1 = b.size.w - inset;
    graphics_context_set_fill_color(ctx, COL_FAINT);
    graphics_fill_rect(ctx, GRect(lx0, y, lx1 - lx0, chart_mode() ? 1 : 2),
                       0, GCornerNone);
    if (!chart_mode()) {
      float frac = g.fuel / tank_cap();
      if (frac > 1) frac = 1;
      if (frac < 0) frac = 0;
      graphics_context_set_fill_color(ctx, COL_GOLD);
      graphics_fill_rect(ctx, GRect(lx0, y, (int)((lx1 - lx0) * frac), 2),
                         0, GCornerNone);
    }
  }

  Contract *c = &oc;
  GFont ftitle = fonts_get_system_font(compact || round ? FONT_KEY_GOTHIC_14_BOLD
                                                        : FONT_KEY_GOTHIC_18_BOLD);
  int l2 = y + (compact || round ? 13 : 17);
  if (chart_mode()) {
    // no economy on screen: the panel says where you are and where the
    // minute points, the way the sibling face does
    char hn[NAME_LEN], cn[NAME_LEN];
    station_short_name(g.station, hn, sizeof hn);
    station_short_name(c->to, cn, sizeof cn);
    snprintf(buf, sizeof buf, "@%s", hn);
    graphics_context_set_text_color(ctx, GColorWhite);
    graphics_draw_text(ctx, buf, ftitle, GRect(px, y - 2, pw, 20),
                       GTextOverflowModeTrailingEllipsis, align, NULL);
    snprintf(buf, sizeof buf, "> %s  %dly", cn, (int)(c->d + 0.5f));
    graphics_context_set_text_color(ctx, COL_CYAN);
    graphics_draw_text(ctx, buf, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                       GRect(px, l2, pw, 16), GTextOverflowModeTrailingEllipsis,
                       align, NULL);
  } else {
    char cn[NAME_LEN];
    station_short_name(c->to, cn, sizeof cn);
    snprintf(buf, sizeof buf, "%s > %s", c->type == 0 ? "CARGO" : "PAX", cn);
    // the destination keeps the whole title line — it's the one thing the
    // panel exists to say, and long station names were losing their tails
    graphics_context_set_text_color(ctx, GColorWhite);
    graphics_draw_text(ctx, buf, ftitle, GRect(px, y - 2, pw, 20),
                       GTextOverflowModeTrailingEllipsis, align, NULL);
    if (!compact && !round) {
      // the ledger rides the flavor line's right end: a running total can
      // afford to share with prose, where the destination could not
      int what_w = pw;
      if (IS_GRID(b)) {
        char led[24];
        snprintf(led, sizeof led, "$%ld  x%d", (long)g.credits, g.deliveries);
        GFont f14 = fonts_get_system_font(FONT_KEY_GOTHIC_14);
        GSize lsz = graphics_text_layout_get_content_size(led, f14,
            GRect(0, 0, pw, 18), GTextOverflowModeTrailingEllipsis,
            GTextAlignmentLeft);
        graphics_context_set_text_color(ctx, COL_DIM);
        graphics_draw_text(ctx, led, f14, GRect(px + pw - lsz.w, l2, lsz.w + 6, 16),
                           GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
        what_w = pw - lsz.w - 6;
      }
      graphics_context_set_text_color(ctx, COL_DIM);
      graphics_draw_text(ctx, c->what, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                         GRect(px, l2, what_w, 16), GTextOverflowModeTrailingEllipsis,
                         align, NULL);
      l2 += 16;
    }
    RunPlan p = game_plan(c);
    bool ok = p.deadline_ok && p.aging_ok && p.retire_ok;
    if (round || compact)
      snprintf(buf, sizeof buf, "$%ld  %dg  %dly  %s",
               (long)contract_pay(c), c->g_limit, (int)(c->d + 0.5f), ok ? "OK" : "!!");
    else
      snprintf(buf, sizeof buf, "$%ld  %dg  %dly  DL%d  %s",
               (long)contract_pay(c), c->g_limit, (int)(c->d + 0.5f),
               (int)(c->deadline + 0.5f), ok ? "OK" : "!!");
    graphics_context_set_text_color(ctx, ok ? COL_GOOD : COL_BAD);
    graphics_draw_text(ctx, buf, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                       GRect(px, l2, pw, 16), GTextOverflowModeTrailingEllipsis,
                       align, NULL);
  }
  // the temperature keeps the panel's right corner only where the corner
  // grid isn't carrying it already
  if (temp_fresh() && !round && !IS_GRID(b)) {
    snprintf(buf, sizeof buf, "%d\xC2\xB0", (int)s_temp);
    graphics_context_set_text_color(ctx, COL_DIM);
    graphics_draw_text(ctx, buf, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                       GRect(b.size.w - 46, l2, 42, 16),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
  }

  // round screens: date (and temperature) ride the bottom arc
  if (round) {
    char db[40] = "";
    if (g_cfg.date_format == DATE_DAYNUM)
      snprintf(db, sizeof db, "%s %d", WD[s_wday], s_mday);
    else if (g_cfg.date_format == DATE_MONTHDAY)
      snprintf(db, sizeof db, "%s %d", MO[s_mon], s_mday);
    if (temp_fresh()) {
      char tb[12];
      snprintf(tb, sizeof tb, "%s%d\xC2\xB0", db[0] ? "  " : "", (int)s_temp);
      strncat(db, tb, sizeof db - strlen(db) - 1);
    }
    if (db[0]) {
      graphics_context_set_text_color(ctx, COL_DIM);
      graphics_draw_text(ctx, db, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                         GRect(0, b.size.h - 20, b.size.w, 16),
                         GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
    }
  }
}

// ---------------------------------------------------------------------------
// FLIGHT — the twin-paradox cutscene, clock still on top
// ---------------------------------------------------------------------------
static void draw_flight(GContext *ctx, GRect b) {
  char buf[64], t1[20], t2[20];

  graphics_context_set_fill_color(ctx, COL_FAINT);
  for (int i = 0; i < N_STARS; i++)
    graphics_fill_circle(ctx, s_stars[i], i % 7 == 0 ? 1 : 0);

  fmt_time(t1, sizeof t1);
  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(ctx, t1, fonts_get_system_font(FONT_KEY_LECO_20_BOLD_NUMBERS),
                     GRect(0, 0, b.size.w, 22), GTextOverflowModeTrailingEllipsis,
                     GTextAlignmentCenter, NULL);

  double t = (double)s_elapsed / FLIGHT_MS;
  if (t > 1) t = 1;
  double p = ease(t);

  int rx0 = PBL_IF_ROUND_ELSE(30, 16), rx1 = b.size.w - PBL_IF_ROUND_ELSE(30, 16);
  int ry = b.size.h / 2 + 14;
  graphics_context_set_stroke_color(ctx, COL_FAINT);
  graphics_context_set_stroke_width(ctx, 1);
  graphics_draw_line(ctx, GPoint(rx0, ry), GPoint(rx1, ry));
  graphics_context_set_fill_color(ctx, COL_GOLD);
  graphics_fill_circle(ctx, GPoint(rx0, ry), 3);
  graphics_context_set_fill_color(ctx, COL_CYAN);
  graphics_fill_circle(ctx, GPoint(rx1, ry), 3);

  int sx = rx0 + (int)((rx1 - rx0) * p);
  graphics_context_set_fill_color(ctx, GColorWhite);
  graphics_fill_circle(ctx, GPoint(sx, ry), 2);
  graphics_context_set_stroke_color(ctx, COL_CYAN);
  graphics_context_set_stroke_width(ctx, 1);
  int plume = 4 + (s_elapsed / FLIGHT_TICK_MS) % 3;
  if (sx - plume > rx0) graphics_draw_line(ctx, GPoint(sx - plume, ry), GPoint(sx - 3, ry));

  bool round = IS_ROUND;
  int lx = round ? 26 : 4;
  graphics_context_set_text_color(ctx, COL_DIM);
  graphics_draw_text(ctx, g_auto_from, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                     GRect(lx, ry + 8, b.size.w / 2 - lx, 16),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  graphics_draw_text(ctx, g_auto_to, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                     GRect(b.size.w / 2, ry + 8, b.size.w / 2 - lx, 16),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);

  // the two clocks — the whole point
  fmt_years(t1, sizeof t1, g_last.t_uni * p);
  snprintf(buf, sizeof buf, "UNIVERSE  %s", t1);
  graphics_context_set_text_color(ctx, COL_GOLD);
  graphics_draw_text(ctx, buf, fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD),
                     GRect(0, 26, b.size.w, 28), GTextOverflowModeTrailingEllipsis,
                     GTextAlignmentCenter, NULL);
  fmt_years(t2, sizeof t2, g_last.t_ship * p);
  snprintf(buf, sizeof buf, "SHIP  %s", t2);
  graphics_context_set_text_color(ctx, COL_CYAN);
  graphics_draw_text(ctx, buf, fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD),
                     GRect(0, 56, b.size.w, 28), GTextOverflowModeTrailingEllipsis,
                     GTextAlignmentCenter, NULL);

  fmt_beta(t1, sizeof t1, g_last.beta);
  fmt_gamma(t2, sizeof t2, g_last.gamma);
  snprintf(buf, sizeof buf, "%s  gamma %s  %dg", t1, t2, g_last.g_limit);
  graphics_context_set_text_color(ctx, COL_DIM);
  graphics_draw_text(ctx, buf, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                     GRect(0, round ? ry + 26 : b.size.h - 22, b.size.w, 16),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
}

// ---------------------------------------------------------------------------
// Cards: shared line helper
// ---------------------------------------------------------------------------
static int s_x0, s_w;

static void line(GContext *ctx, int *y, const char *txt,
                 GColor color, const char *font_key, int h) {
  graphics_context_set_text_color(ctx, color);
  graphics_draw_text(ctx, txt, fonts_get_system_font(font_key),
                     GRect(s_x0, *y, s_w, h + 6),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  *y += h;
}

static int card_top(GContext *ctx, GRect b) {
  bool round = IS_ROUND, compact = IS_COMPACT(b);
  s_x0 = round ? (compact ? 28 : 34) : 6;
  s_w = b.size.w - 2 * s_x0;
  char t1[16];
  fmt_time(t1, sizeof t1);
  graphics_context_set_text_color(ctx, COL_FAINT);
  graphics_draw_text(ctx, t1, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                     GRect(0, round ? 6 : 0, b.size.w, 16),
                     GTextOverflowModeTrailingEllipsis,
                     round ? GTextAlignmentCenter : GTextAlignmentRight, NULL);
  return round ? (compact ? 22 : 30) : 0;
}

// ---------------------------------------------------------------------------
// RESULTS — what the last bell did
// ---------------------------------------------------------------------------
static void draw_results(GContext *ctx, GRect b) {
  bool compact = IS_COMPACT(b);
  int lh = compact ? 14 : 16;
  char buf[96], t1[20], t2[20];
  int y = card_top(ctx, b);

  line(ctx, &y, g_last.ok ? "DELIVERED" : "CONTRACT FAILED",
       g_last.ok ? COL_GOOD : COL_BAD, FONT_KEY_GOTHIC_28_BOLD, compact ? 26 : 30);
  line(ctx, &y, g_last.what, COL_DIM, FONT_KEY_GOTHIC_14, lh);
  snprintf(buf, sizeof buf, "to %s", g_last.to_name);
  line(ctx, &y, buf, COL_DIM, FONT_KEY_GOTHIC_14, lh + 2);

  snprintf(buf, sizeof buf, "PAID $%ld", (long)g_last.pay);
  line(ctx, &y, buf, COL_GOLD, FONT_KEY_GOTHIC_24_BOLD, compact ? 24 : 26);
  if (g_last.late)
    line(ctx, &y, "LATE - pay docked 75%", COL_BAD, FONT_KEY_GOTHIC_14, lh);
  if (g_last.aged_out)
    line(ctx, &y, "PAX aged past cap - pay docked 80%", COL_BAD, FONT_KEY_GOTHIC_14, lh);

  fmt_years(t1, sizeof t1, g_last.t_uni);
  fmt_years(t2, sizeof t2, g_last.t_ship);
  snprintf(buf, sizeof buf, "uni %s  ship %s", t1, t2);
  line(ctx, &y, buf, GColorWhite, FONT_KEY_GOTHIC_14, lh);
  snprintf(buf, sizeof buf, "$%ld  x%d  %s", (long)g.credits, g.deliveries,
           rank_for(g.credits));
  line(ctx, &y, buf, GColorWhite, FONT_KEY_GOTHIC_14, lh + 2);

  if (g_last.licensed)
    line(ctx, &y, "DEEP SPACE LICENSE EARNED", COL_CYAN, FONT_KEY_GOTHIC_14, lh);
  if (g_last.vignette[0]) {
    graphics_context_set_text_color(ctx, COL_CYAN);
    graphics_draw_text(ctx, g_last.vignette, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                       GRect(s_x0, y, s_w, b.size.h - y), GTextOverflowModeWordWrap,
                       GTextAlignmentLeft, NULL);
  }
}

// ---------------------------------------------------------------------------
// SUMMARY — yesterday folded, a fresh map today
// ---------------------------------------------------------------------------
static void draw_summary(GContext *ctx, GRect b) {
  bool compact = IS_COMPACT(b);
  int lh = compact ? 14 : 16;
  char buf[96], t1[20];
  int y = card_top(ctx, b);

  line(ctx, &y, "DAY COMPLETE", COL_GOLD, FONT_KEY_GOTHIC_28_BOLD, compact ? 26 : 30);
  snprintf(buf, sizeof buf, "CLOSED AT $%ld%s", (long)g_sched.prev_balance,
           g_sched.prev_balance >= g_rec.best_balance ? " *BEST*" : "");
  line(ctx, &y, buf, COL_GOLD, FONT_KEY_GOTHIC_18_BOLD, compact ? 20 : 22);
  snprintf(buf, sizeof buf, "RANK: %s", rank_for(g_sched.prev_balance));
  line(ctx, &y, buf, COL_GOLD, FONT_KEY_GOTHIC_18_BOLD, compact ? 20 : 24);
  snprintf(buf, sizeof buf, "%d delivered%s", g_sched.prev_deliveries,
           g_sched.prev_deliveries >= g_rec.best_deliveries ? " *BEST*" : "");
  line(ctx, &y, buf, GColorWhite, FONT_KEY_GOTHIC_14, lh);
  fmt_gamma(t1, sizeof t1, g_sched.prev_gamma);
  snprintf(buf, sizeof buf, "highest gamma: %s", t1);
  line(ctx, &y, buf, GColorWhite, FONT_KEY_GOTHIC_14, lh);
  snprintf(buf, sizeof buf, "streak: %d day%s   day %d all-time",
           g_sched.streak, g_sched.streak == 1 ? "" : "s", g_rec.careers);
  line(ctx, &y, buf, GColorWhite, FONT_KEY_GOTHIC_14, lh + 2);
  snprintf(buf, sizeof buf, "new map: %s", g.seed);
  line(ctx, &y, buf, COL_CYAN, FONT_KEY_GOTHIC_14, lh);
}

// ---------------------------------------------------------------------------
// INFO — tap: a boxed panel over the star map. The clock, vitals, gauge, and
// contract panel stay visible around it, so it only carries what they don't:
// rank, failures, gamma, universe time, streak, records — or goal math.
// ---------------------------------------------------------------------------
static void draw_info_overlay(GContext *ctx, GRect b) {
  bool round = IS_ROUND, compact = IS_COMPACT(b);
  int top_h, bot_h, inset;
  chrome_metrics(b, &top_h, &bot_h, &inset);
  GRect box = GRect(inset + 2, top_h + 2,
                    b.size.w - 2 * (inset + 2), b.size.h - top_h - bot_h - 4);
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, box, 0, GCornerNone);
  graphics_context_set_stroke_color(ctx, COL_FAINT);
  graphics_context_set_stroke_width(ctx, 1);
  graphics_draw_rect(ctx, box);

  s_x0 = box.origin.x + 5;
  s_w = box.size.w - 10;
  int y = box.origin.y - 2;
  int lh = 14;
  bool tall = !compact;                  // emery/gabbro: room for two more lines
  const char *hdr_font = round ? FONT_KEY_GOTHIC_14_BOLD : FONT_KEY_GOTHIC_18_BOLD;
  int hdr_h = round ? 16 : 20;
  char buf[96], t1[20], t2[20];

  // sleep has no standing slot on the face, so wherever this card appears it
  // gets a line of its own — that's what the shake is for
  int slp = sleep_secs();

  if (chart_mode()) {
    if (health_on()) {
      int goal = step_goal();
      int pct = goal > 0 ? (int)((int64_t)steps_today() * 100 / goal) : 0;
      if (pct > 999) pct = 999;
      snprintf(buf, sizeof buf, "%d%% of daily avg", pct);
      line(ctx, &y, buf, COL_GOLD, hdr_font, hdr_h);
      fmt_thousands(t1, sizeof t1, steps_today());
      fmt_thousands(t2, sizeof t2, goal);
      snprintf(buf, sizeof buf, "%s / %s steps", t1, t2);
      line(ctx, &y, buf, GColorWhite, FONT_KEY_GOTHIC_14, lh);
      if (slp > 0) {
        snprintf(buf, sizeof buf, "slept %uh %um",
                 ((unsigned)slp / 3600u) % 100u, ((unsigned)slp / 60u) % 60u);
        line(ctx, &y, buf, GColorWhite, FONT_KEY_GOTHIC_14, lh);
      }
      int hr = hr_bpm();
      if (hr > 0) {
        snprintf(buf, sizeof buf, "heart %d bpm", hr);
        line(ctx, &y, buf, GColorWhite, FONT_KEY_GOTHIC_14, lh);
      }
    } else {
      char hn[NAME_LEN];
      station_short_name(g.station, hn, sizeof hn);
      line(ctx, &y, hn, COL_GOLD, hdr_font, hdr_h);
      snprintf(buf, sizeof buf, "%d delivered  streak %dd",
               g.deliveries, (int)g_sched.streak);
      line(ctx, &y, buf, GColorWhite, FONT_KEY_GOTHIC_14, lh);
    }
    if (tall) {
      snprintf(buf, sizeof buf, "map: %s", g.seed);
      line(ctx, &y, buf, COL_FAINT, FONT_KEY_GOTHIC_14, lh);
    }
    return;
  }

  line(ctx, &y, rank_for(g.credits), COL_GOLD, hdr_font, hdr_h);
  fmt_gamma(t1, sizeof t1, g.max_gamma);
  snprintf(buf, sizeof buf, "%d failed  gamma %s%s", g.failures, t1,
           g.deep_license ? "  DEEP" : "");
  line(ctx, &y, buf, GColorWhite, FONT_KEY_GOTHIC_14, lh);
  fmt_years(t1, sizeof t1, g.uni_time);
  snprintf(buf, sizeof buf, "uni %s  streak %dd", t1, (int)g_sched.streak);
  line(ctx, &y, buf, GColorWhite, FONT_KEY_GOTHIC_14, lh);
  if (g_rec.best_balance > 0) {
    snprintf(buf, sizeof buf, "best day $%ld", (long)g_rec.best_balance);
    line(ctx, &y, buf, COL_DIM, FONT_KEY_GOTHIC_14, lh);
  }
  if (tall && g_sched.prev_day_key) {
    snprintf(buf, sizeof buf, "yesterday $%ld  x%d",
             (long)g_sched.prev_balance, g_sched.prev_deliveries);
    line(ctx, &y, buf, COL_DIM, FONT_KEY_GOTHIC_14, lh);
  }
  // the pilot's own night, since the grid can't hold it standing
  if (health_on() && slp > 0) {
    snprintf(buf, sizeof buf, "slept %uh %um",
             ((unsigned)slp / 3600u) % 100u, ((unsigned)slp / 60u) % 60u);
    line(ctx, &y, buf, COL_GOOD, FONT_KEY_GOTHIC_14, lh);
  }
  if (tall) {
    snprintf(buf, sizeof buf, "map: %s", g.seed);
    line(ctx, &y, buf, COL_FAINT, FONT_KEY_GOTHIC_14, lh);
  }
}

// ---------------------------------------------------------------------------
// Window plumbing
// ---------------------------------------------------------------------------
static void draw(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  switch (s_mode) {
    case MODE_MAP:     draw_map(ctx, b); break;
    case MODE_FLIGHT:  draw_flight(ctx, b); break;
    case MODE_RESULTS: draw_results(ctx, b); break;
    case MODE_SUMMARY: draw_summary(ctx, b); break;
    case MODE_INFO:    draw_map(ctx, b); draw_info_overlay(ctx, b); break;
  }
}

static void set_clock(struct tm *t) {
  s_hour = t->tm_hour;
  s_min = t->tm_min;
  s_mday = t->tm_mday;
  s_mon = t->tm_mon;
  s_wday = t->tm_wday;
}

static void tick_handler(struct tm *t, TimeUnits changed) {
  set_clock(t);
  minute_track(t);
  SchedEvent e = scheduler_tick(t);
  if (e == SCHED_NEWDAY) face_show_summary();
  else if (e == SCHED_RAN) face_show_run();
  else if (s_layer) layer_mark_dirty(s_layer);
}

// One gesture, two possible jobs, decided by the info-overlay setting: with
// the card on, a shake opens it (and the card carries sleep among its lines);
// with the card off, the same shake peeks last night's sleep in place of your
// pulse. Never both — the card would just cover the peek.
static void tap_handler(AccelAxisType axis, int32_t dir) {
  if (g_cfg.tap_info) {
    if (s_mode == MODE_MAP) enter_card(MODE_INFO, INFO_MS);
    else if (s_mode == MODE_INFO) { cancel_timer(); back_to_map(NULL); }
    return;
  }
  if (!health_on() || s_mode != MODE_MAP) return;
  s_sleep_peek_at = time(NULL);
  if (s_peek_timer) app_timer_reschedule(s_peek_timer, SLEEP_PEEK_MS);
  else s_peek_timer = app_timer_register(SLEEP_PEEK_MS, peek_expire, NULL);
  if (s_layer) layer_mark_dirty(s_layer);
}

static void bt_handler(bool connected) {
  if (!connected && s_bt_ok && g_cfg.bt_vibe && !quiet_time_is_active())
    vibes_short_pulse();
  s_bt_ok = connected;
  if (s_layer) layer_mark_dirty(s_layer);
}

static void batt_handler(BatteryChargeState st) {
  s_batt = st.charge_percent;
  if (s_layer) layer_mark_dirty(s_layer);
}

static void win_load(Window *w) {
  Layer *root = window_get_root_layer(w);
  s_layer = layer_create(layer_get_bounds(root));
  layer_set_update_proc(s_layer, draw);
  layer_add_child(root, s_layer);
}

static void win_unload(Window *w) {
  layer_destroy(s_layer);
  s_layer = NULL;
}

void face_init(void) {
  time_t now = time(NULL);
  set_clock(localtime(&now));
  s_bt_ok = connection_service_peek_pebble_app_connection();
  s_batt = battery_state_service_peek().charge_percent;
  weather_load();

  s_win = window_create();
  window_set_background_color(s_win, GColorBlack);
  window_set_window_handlers(s_win, (WindowHandlers){
    .load = win_load, .unload = win_unload });
  window_stack_push(s_win, true);

  tick_timer_service_subscribe(MINUTE_UNIT, tick_handler);
  accel_tap_service_subscribe(tap_handler);
  connection_service_subscribe((ConnectionHandlers){
    .pebble_app_connection_handler = bt_handler });
  battery_state_service_subscribe(batt_handler);
  health_init();
}

void face_deinit(void) {
  cancel_timer();
  tick_timer_service_unsubscribe();
  accel_tap_service_unsubscribe();
  connection_service_unsubscribe();
  battery_state_service_unsubscribe();
  health_deinit();
  window_destroy(s_win);
}
