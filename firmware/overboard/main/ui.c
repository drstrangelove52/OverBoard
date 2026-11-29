#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include <time.h>

#include "audio.h"
#include "board.h"
#include "config.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "esp_random.h"
#include "fonts.h"
#include "i18n.h"
#include "lvgl.h"
#include "mdi.h"
#include "net.h"
#include "pclink.h"
#include "theme.h"

static const char *TAG = "ui";

// ---- Raster ---------------------------------------------------------------------------------
// Bildschirm 1024 x 600: schmale Kopfzeile, Raster 8 x 4 (Zelle 114 x 106, Abstand 10), Navigationsleiste.
#define SCR_W   1024
#define GAP     10
#define CELL_W  114
#define CELL_H  106
#define GRID_W  (GRID_COLS * CELL_W + (GRID_COLS - 1) * GAP)
#define GRID_H  (GRID_ROWS * CELL_H + (GRID_ROWS - 1) * GAP)
#define GRID_X  ((SCR_W - GRID_W) / 2)
#define GRID_Y  68
#define GRID_H_FULL (600 - GRID_Y - 12)   // ohne Navigationsleiste: bis zum unteren Rand
#define NAV_Y   (GRID_Y + GRID_H + 10)
#define NAV_H   56
#define PAD     12

// Zwischenspeicher der zuletzt gemeldeten Werte: nach einem Konfigurationswechsel zeigen die neuen Kacheln sofort
// wieder ihren Wert, auch wenn die Quelle (z. B. der PC) gerade nichts Neues meldet.
#define CACHE_MAX 96
static struct { char id[64]; char state[40]; } s_cache[CACHE_MAX];
static int s_cache_n;

static void cache_put(const char *id, const char *state)
{
    int i = 0;
    while (i < s_cache_n && strcmp(s_cache[i].id, id)) i++;
    if (i == s_cache_n) {
        if (s_cache_n >= CACHE_MAX) return;
        s_cache_n++;
        snprintf(s_cache[i].id, sizeof(s_cache[i].id), "%.63s", id);
    }
    snprintf(s_cache[i].state, sizeof(s_cache[i].state), "%.39s", state ? state : "");
}

static const char *cache_get(const char *id)
{
    for (int i = 0; i < s_cache_n; i++)
        if (!strcmp(s_cache[i].id, id)) return s_cache[i].state;
    return NULL;
}

// Radio: zuletzt gemeldeter Zustand und das Senderlogo (RGB565, 192 x 192, im PSRAM)
#define RADIO_IMG 192
static char s_radio_station[64], s_radio_title[160];
static bool s_radio_on;
static uint8_t *s_radio_buf;                  // fertiges Logo
static uint8_t *s_radio_wip;                  // Logo im Aufbau (wird nur vom USB-Task beschrieben)
static int s_radio_wip_got;
static lv_image_dsc_t s_radio_dsc;

#define CHART_POINTS 60                       // Punkte der Linie einer Verlaufs-Kachel

#define CAL_ROW_H 30                          // Zeilenhoehe der Kalender-Kachel (gleich wie in der Vorschau des PC-Programms)
static cal_event_t s_cal[CAL_MAX];            // zuletzt gemeldete Termine (bleiben nach einem Neuaufbau der Oberflaeche)
static int s_cal_n;

typedef struct {
    const tile_cfg_t *cfg;
    lv_obj_t *obj, *value, *icon, *title, *bar;
    lv_obj_t *cbar, *cglow;    // farbiger Balken unten und Gluehen darueber (an)
    lv_obj_t *cal_when[CAL_MAX], *cal_title[CAL_MAX];   // Kalender-Kachel: Zeilen mit Tag/Zeit und Titel
    int cal_rows, cal_top, cal_w;
    lv_obj_t *r_box, *r_ph, *r_img, *r_station, *r_song, *r_state;   // Radio-Kachel
    int r_logo;
    lv_timer_t *rep_timer;     // Wiederholen bei gedrueckt gehaltener Taste (TRIG_REPEAT)
    lv_obj_t *chart;           // Verlaufs-Kachel: Linie der letzten Werte
    lv_chart_series_t *ser;
    int chart_tick, chart_every;   // Sekunden seit dem letzten Punkt / Sekunden je Punkt
    int avail_w, avail_h;      // Platz fuer den Wert (Anzeige-Kachel)
    lv_timer_t *flash_timer;   // Rueckmeldung nach dem Druecken (Aufleuchten, Fehlerblinken)
    bool st_on, st_na;         // zuletzt bekannter Zustand, zum Wiederherstellen nach dem Aufleuchten
    bool flash_err;            // gerade rot (Aktion nicht moeglich)
} tile_t;

static void rep_stop(tile_t *t);

static tile_t *s_tiles;
static int s_n_tiles;
static const char **s_entities;
static int s_n_entities;
static lv_obj_t *s_pages[MAX_PAGES];
static lv_obj_t *s_nav_btn[MAX_PAGES];
static lv_obj_t *s_nav_bar[MAX_PAGES], *s_nav_glow[MAX_PAGES];   // Farbbalken und Gluehen der Seitentasten (Kinder 0 und 1 der Taste)
static int s_n_pages;

static lv_obj_t *s_clock, *s_date;
static lv_obj_t *s_st_wifi, *s_st_ha, *s_st_mqtt, *s_st_pc;
static bool s_wifi_ok, s_ha_ok, s_mqtt_ok, s_pc_ok;

static lv_obj_t *s_banner, *s_banner_title, *s_banner_text;
static lv_timer_t *s_banner_timer;

static lv_obj_t *s_idle, *s_idle_grp, *s_idle_clock, *s_idle_date, *s_idle_line;
// Ruhemodus: bis zu zwei Wertkacheln mit Farbbalken und Gluehen unter dem Datum
static struct { lv_obj_t *box, *bar, *glow, *title, *value; } s_idle_card[2];
#define IDLE_CARD_W 190
#define IDLE_CARD_H 80
static bool s_idle_on;
static int s_idle_ticks, s_idle_dx, s_idle_dy, s_idle_total;
static bool s_screen_off;                 // Display (Hintergrundbeleuchtung) ganz aus
static bool s_pc_away = true;             // bis der PC sich meldet, gilt er als weg
static char s_idle_val[2][40] = { "-", "-" };
static void idle_update_info(void);

static lv_obj_t *s_confirm, *s_confirm_card, *s_confirm_text, *s_confirm_yes, *s_confirm_no;
static tile_t *s_confirm_tile;

int ui_entity_count(void) { return s_n_entities; }
const char *ui_entity_id(int i) { return s_entities[i]; }

static lv_color_t col(uint32_t hex) { return lv_color_hex(hex); }

// ---- Bausteine ------------------------------------------------------------------------------

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, col(color), 0);
    lv_label_set_text(l, text);
    return l;
}

static lv_obj_t *make_icon(lv_obj_t *parent, const char *name, int px, uint32_t color)
{
    char g[5];
    mdi_utf8(name, g);
    return make_label(parent, ob_icon_font(px), color, g);
}

static void set_icon(lv_obj_t *label, const char *name)
{
    char g[5];
    mdi_utf8(name, g);
    lv_label_set_text(label, g);
}

static lv_obj_t *make_plain(lv_obj_t *parent, int w, int h)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *make_row(lv_obj_t *parent, int gap)
{
    lv_obj_t *r = make_plain(parent, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(r, gap, 0);
    return r;
}

// ---- Formatierung ---------------------------------------------------------------------------

static void fmt_power(const char *state, float max, char *out, size_t n)
{
    float w = strtof(state, NULL);
    float lim = max > 0 ? max : 20000.f;
    if (w > lim || w < -lim) {                       // unplausible Ausreisser (siehe Node-RED-Findings)
        snprintf(out, n, "-");
    } else if (w >= 1000.f || w <= -1000.f) {
        snprintf(out, n, "%.2f kW", w / 1000.f);
    } else {
        snprintf(out, n, "%d W", (int)(w + (w >= 0 ? 0.5f : -0.5f)));
    }
}

// ISO-Zeitstempel ("2026-11-15T20:39:59+00:00") als Ortszeit: "21:39", an anderen Tagen mit Datum ("16.11. 06:30")
static void fmt_time(const char *iso, char *out, size_t n)
{
    int Y, M, D, h, m, s;
    if (sscanf(iso, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &s) != 6) {
        snprintf(out, n, "%s", iso);
        return;
    }
    int off_min = 0;
    const char *z = strchr(iso + 10, '+');
    if (!z) z = strchr(iso + 10, '-');
    if (z) {
        int oh = 0, om = 0;
        if (sscanf(z + 1, "%d:%d", &oh, &om) >= 1) off_min = (oh * 60 + om) * (*z == '-' ? -1 : 1);
    }
    // Tage seit 1970 (Zivilkalender), dann in Sekunden
    int y = Y - (M <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - era * 400;
    int doy = (153 * (M + (M > 2 ? -3 : 9)) + 2) / 5 + D - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = (int64_t)era * 146097 + doe - 719468;
    time_t t = (time_t)(days * 86400 + h * 3600 + m * 60 + s - off_min * 60);
    time_t now = time(NULL);
    struct tm lt_tm, now_tm;
    localtime_r(&t, &lt_tm);
    localtime_r(&now, &now_tm);
    if (now > 1700000000 && (lt_tm.tm_yday != now_tm.tm_yday || lt_tm.tm_year != now_tm.tm_year))
        snprintf(out, n, "%d.%d. %02d:%02d", lt_tm.tm_mday, lt_tm.tm_mon + 1, lt_tm.tm_hour, lt_tm.tm_min);
    else
        snprintf(out, n, "%02d:%02d", lt_tm.tm_hour, lt_tm.tm_min);
}

static void format_value(const tile_cfg_t *c, const char *state, char *out, size_t n)
{
    if (!state || !strcmp(state, "unavailable") || !strcmp(state, "unknown")) {
        snprintf(out, n, "-");
        return;
    }
    switch (c->fmt) {
    case FMT_POWER:
        fmt_power(state, c->max, out, n);
        break;
    case FMT_KWH:
        snprintf(out, n, "%.1f kWh", strtof(state, NULL));
        break;
    case FMT_MBIT:
        snprintf(out, n, "%.1f Mbit/s", strtof(state, NULL));
        break;
    case FMT_PERCENT:
        snprintf(out, n, "%d %%", (int)(strtof(state, NULL) + 0.5f));
        break;
    case FMT_TIME:
        fmt_time(state, out, n);
        break;
    case FMT_STATUS: {
        char key[40];
        snprintf(key, sizeof(key), "status.%s", state);
        const char *t = tr_opt(key);
        snprintf(out, n, "%s", t ? t : state);
        break;
    }
    case FMT_ONOFF:
        snprintf(out, n, "%s", !strcmp(state, "on") ? tr("state.on") : !strcmp(state, "off") ? tr("state.off") : state);
        break;
    case FMT_TEXT:
        snprintf(out, n, "%s", state);
        break;
    }
}

// Groesste Schrift, in der der Text in die Flaeche passt.
static const lv_font_t *fit_font(const char *text, int max_w, int max_h)
{
    static const int sizes[] = { 64, 48, 36, 28, 20 };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        const lv_font_t *f = ob_font(sizes[i]);
        lv_point_t sz;
        lv_text_get_size(&sz, text, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (sz.x <= max_w && sz.y <= max_h) return f;
    }
    return ob_font(20);
}

// ---- Bedienung ------------------------------------------------------------------------------

static void bar_exec(void *obj, int32_t v) { lv_bar_set_value((lv_obj_t *)obj, v, LV_ANIM_OFF); }

static void hold_done(lv_anim_t *a);

// Halten: der Balken laeuft in der Haltedauer von 0 auf 100, geschaltet wird, sobald er voll ist.
// Loslassen vorher bricht ab (lv_anim_delete ruft den Abschluss nicht auf).
static void bar_start(tile_t *t)
{
    int ms = t->cfg->hold_ms ? t->cfg->hold_ms : ob_config()->hold_ms;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, t->bar);
    lv_anim_set_exec_cb(&a, bar_exec);
    lv_anim_set_values(&a, 0, 100);
    lv_anim_set_duration(&a, ms > 0 ? ms : 600);
    lv_anim_set_user_data(&a, t);
    lv_anim_set_completed_cb(&a, hold_done);
    lv_anim_start(&a);
}

static void bar_reset(tile_t *t)
{
    lv_anim_delete(t->bar, bar_exec);
    lv_bar_set_value(t->bar, 0, LV_ANIM_OFF);
}

static void flash_press(tile_t *t);
static void flash_release(tile_t *t);
static void flash_error(tile_t *t);
static bool tile_ready(const tile_t *t);

// Aktion der Kachel ausloesen. false, wenn sie nicht ausgefuehrt werden konnte (kein PC, HA nicht bereit).
static bool do_toggle(tile_t *t)
{
    const char *act = t->cfg->action;
    if (act && !strncmp(act, "pc:", 3)) {           // Aktion auf dem PC (nur die Kennung wird gesendet)
        bool ok = pclink_action(act + 3);
        if (!ok) ESP_LOGW(TAG, "Kein PC verbunden, '%s' verworfen", act);
        return ok;
    }
    char domain[16];
    const char *dot = strchr(t->cfg->entity, '.');
    if (!dot || (size_t)(dot - t->cfg->entity) >= sizeof(domain)) return false;
    memcpy(domain, t->cfg->entity, dot - t->cfg->entity);
    domain[dot - t->cfg->entity] = 0;
    return net_ha_call_service(domain, "toggle", t->cfg->entity);   // der neue Zustand kommt ueber das Abo zurueck
}

static void hold_done(lv_anim_t *a)
{
    tile_t *t = lv_anim_get_user_data(a);
    if (!t) return;
    if (!do_toggle(t)) flash_error(t);
    lv_bar_set_value(t->bar, 0, LV_ANIM_OFF);
}

static void confirm_show(tile_t *t)
{
    const theme_t *th = theme();
    s_confirm_tile = t;
    lv_obj_set_style_bg_color(s_confirm_card, col(th->tile), 0);
    lv_obj_set_style_text_color(s_confirm_text, col(th->value), 0);
    lv_obj_set_style_bg_color(s_confirm_yes, col(th->accent), 0);
    lv_obj_set_style_text_color(lv_obj_get_child(s_confirm_yes, 0), col(th->on_accent), 0);
    lv_obj_set_style_bg_color(s_confirm_no, col(th->nav), 0);
    lv_obj_set_style_text_color(lv_obj_get_child(s_confirm_no, 0), col(th->value), 0);
    lv_label_set_text_fmt(s_confirm_text, "%s\n%s", lt(t->cfg->title), tr("confirm.question"));
    lv_label_set_text(lv_obj_get_child(s_confirm_yes, 0), tr("confirm.yes"));
    lv_label_set_text(lv_obj_get_child(s_confirm_no, 0), tr("confirm.no"));
    lv_obj_remove_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_confirm);
}

static void confirm_cancel(lv_event_t *e)
{
    audio_click();
    (void)e;
    s_confirm_tile = NULL;
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
}

static void confirm_yes(lv_event_t *e)
{
    audio_click();
    (void)e;
    tile_t *t = s_confirm_tile;
    s_confirm_tile = NULL;
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
    if (t && !do_toggle(t)) flash_error(t);
}

static void confirm_build(void)
{
    s_confirm = make_plain(lv_layer_top(), SCR_W, 600);
    lv_obj_set_pos(s_confirm, 0, 0);
    lv_obj_set_style_bg_color(s_confirm, col(0x000000), 0);
    lv_obj_set_style_bg_opa(s_confirm, LV_OPA_60, 0);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_confirm, confirm_cancel, LV_EVENT_CLICKED, NULL);   // Tippen daneben bricht ab

    s_confirm_card = lv_obj_create(s_confirm);
    lv_obj_set_size(s_confirm_card, 560, 250);
    lv_obj_center(s_confirm_card);
    lv_obj_set_style_radius(s_confirm_card, 20, 0);
    lv_obj_set_style_border_width(s_confirm_card, 0, 0);
    lv_obj_set_style_pad_all(s_confirm_card, 24, 0);
    lv_obj_remove_flag(s_confirm_card, LV_OBJ_FLAG_SCROLLABLE);

    s_confirm_text = make_label(s_confirm_card, ob_font(28), 0xFFFFFF, "");
    lv_obj_set_style_text_align(s_confirm_text, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_confirm_text, LV_ALIGN_TOP_MID, 0, 6);

    s_confirm_no = lv_button_create(s_confirm_card);
    lv_obj_set_size(s_confirm_no, 230, 64);
    lv_obj_align(s_confirm_no, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_radius(s_confirm_no, 32, 0);
    lv_obj_set_style_shadow_width(s_confirm_no, 0, 0);
    lv_obj_center(make_label(s_confirm_no, ob_font(28), 0xFFFFFF, ""));
    lv_obj_add_event_cb(s_confirm_no, confirm_cancel, LV_EVENT_CLICKED, NULL);

    s_confirm_yes = lv_button_create(s_confirm_card);
    lv_obj_set_size(s_confirm_yes, 230, 64);
    lv_obj_align(s_confirm_yes, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_radius(s_confirm_yes, 32, 0);
    lv_obj_set_style_shadow_width(s_confirm_yes, 0, 0);
    lv_obj_center(make_label(s_confirm_yes, ob_font(28), 0xFFFFFF, ""));
    lv_obj_add_event_cb(s_confirm_yes, confirm_yes, LV_EVENT_CLICKED, NULL);
}

#define REPEAT_DELAY_MS 400     // so lange festhalten, bis das Wiederholen beginnt
#define REPEAT_EVERY_MS 100     // danach alle 100 ms

static void rep_cb(lv_timer_t *timer)
{
    tile_t *t = lv_timer_get_user_data(timer);
    if (!do_toggle(t)) {                       // PC weg: aufhoeren
        rep_stop(t);
        flash_error(t);
        return;
    }
    lv_timer_set_period(timer, REPEAT_EVERY_MS);
}

static void tile_event(lv_event_t *e)
{
    tile_t *t = lv_event_get_user_data(e);
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_PRESSED && !tile_ready(t)) {      // geht gerade gar nicht: gleich rot, ohne Aufleuchten davor
        flash_error(t);
        return;
    }
    if (c == LV_EVENT_PRESSED) audio_click();           // Tastenklick (wenn eingeschaltet)
    if (t->cfg->trigger != TRIG_HOLD) {                 // beim Halten zeigt der Balken den Druck an
        if (c == LV_EVENT_PRESSED) flash_press(t);
        else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) flash_release(t);
    }
    switch (t->cfg->trigger) {
    case TRIG_TAP:
        if (c == LV_EVENT_CLICKED && !do_toggle(t)) flash_error(t);
        break;
    case TRIG_HOLD:
        if (c == LV_EVENT_PRESSED) bar_start(t);
        else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) bar_reset(t);
        break;
    case TRIG_REPEAT:
        if (c == LV_EVENT_PRESSED) {
            rep_stop(t);
            if (do_toggle(t)) t->rep_timer = lv_timer_create(rep_cb, REPEAT_DELAY_MS, t);
            else flash_error(t);
        } else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) {
            rep_stop(t);
        }
        break;
    case TRIG_CONFIRM:
        if (c == LV_EVENT_CLICKED) {
            if (tile_ready(t)) confirm_show(t);
            else flash_error(t);
        }
        break;
    default:
        break;
    }
}

// ---- Seiten und Navigation ------------------------------------------------------------------

static int s_cur_page;                     // gerade angezeigte Seite

// ---- Farbbalken und Gluehen --------------------------------------------------------------------
// Jede Kachel und jede Seitentaste hat unten einen farbigen Balken; eingeschaltet gluehen sie vom Balken aus nach oben
// (halbe Hoehe, Verlauf nach durchsichtig). Die Farbe kommt aus der Konfiguration, sonst gilt die Akzentfarbe des Designs.

#define BAR_H 4
#define GLOW_PCT 58
#define GLOW_OPA 240          // Deckkraft am unteren Rand (0..255); das Display wirkt bei geringer Helligkeit blasser als die Vorschau

// Das Display wirkt blasser als die Vorschau und verschiebt Rot ins Orange. Deshalb werden eigene Farben satter gemacht:
// der staerkste Farbkanal bleibt, die schwaecheren werden abgesenkt (Potenz > 1), dadurch bleibt der Farbton, die Saettigung steigt.
#define VIVID_EXP 1.8f
static uint32_t vivid(uint32_t rgb)
{
    float ch[3] = { (float)((rgb >> 16) & 0xFF), (float)((rgb >> 8) & 0xFF), (float)(rgb & 0xFF) };
    float mx = ch[0] > ch[1] ? (ch[0] > ch[2] ? ch[0] : ch[2]) : (ch[1] > ch[2] ? ch[1] : ch[2]);
    if (mx < 1) return rgb;
    uint32_t out[3];
    for (int i = 0; i < 3; i++) out[i] = (uint32_t)(mx * powf(ch[i] / mx, VIVID_EXP) + 0.5f);
    return (out[0] << 16) | (out[1] << 8) | out[2];
}

static uint32_t color_or_accent(uint32_t c) { return c ? vivid(c) : theme()->accent; }
static uint32_t tile_color(const tile_t *t) { return color_or_accent(t->cfg->color); }

// Symbol im ausgeschalteten Zustand: Kachelfarbe leicht gedaempft
static lv_color_t dim_color(uint32_t c, uint32_t bg)
{
    return lv_color_mix(col(c), col(bg), 240);
}

// Balken (immer) und Gluehen (an) hinter dem Inhalt anlegen; parent muss rund beschnitten sein (clip_corner)
static void make_color_bar(lv_obj_t *parent, int w, int h, uint32_t color, lv_obj_t **bar, lv_obj_t **glow)
{
    lv_obj_set_style_clip_corner(parent, true, 0);
    // LVGL rechnet Positionen ab dem Innenrand (nach Polster und Rand); Balken und Gluehen sollen aber bis an den aeusseren Rand
    int px = lv_obj_get_style_pad_left(parent, LV_PART_MAIN) + lv_obj_get_style_border_width(parent, LV_PART_MAIN);
    int py = lv_obj_get_style_pad_top(parent, LV_PART_MAIN) + lv_obj_get_style_border_width(parent, LV_PART_MAIN);
    lv_obj_t *g = lv_obj_create(parent);
    lv_obj_remove_style_all(g);
    lv_obj_remove_flag(g, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g, LV_OBJ_FLAG_IGNORE_LAYOUT);
    int gh = h * GLOW_PCT / 100;
    lv_obj_set_size(g, w, gh);
    lv_obj_set_pos(g, -px, h - gh - py);
    lv_obj_set_style_bg_opa(g, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(g, col(color), 0);
    lv_obj_set_style_bg_grad_color(g, col(color), 0);
    lv_obj_set_style_bg_grad_dir(g, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_main_opa(g, LV_OPA_TRANSP, 0);        // oben durchsichtig
    lv_obj_set_style_bg_grad_opa(g, GLOW_OPA, 0);              // unten kraeftig
    lv_obj_add_flag(g, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *b = lv_obj_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(b, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_size(b, w, BAR_H);
    lv_obj_set_pos(b, -px, h - BAR_H - py);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, col(color), 0);
    *bar = b;
    *glow = g;
}

static void color_bar_state(lv_obj_t *bar, lv_obj_t *glow, bool on)
{
    if (glow) {
        if (on) lv_obj_remove_flag(glow, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(glow, LV_OBJ_FLAG_HIDDEN);
    }
    if (bar) lv_obj_set_style_bg_opa(bar, on ? LV_OPA_COVER : (lv_opa_t)240, 0);
}

// Breiten der Seitentasten. Bis 5 Seiten sind alle gleich breit; ab 6 hat nur die aktive Titel und Symbol, die anderen nur das Symbol.
static void nav_layout(int n, int active, int *w)
{
    if (n < 6) {
        int each = (GRID_W - (n - 1) * 16) / n;
        if (each > 220) each = 220;
        for (int i = 0; i < n; i++) w[i] = each;
        return;
    }
    int other = (GRID_W - 220 - (n - 1) * 16) / (n - 1);
    if (other > 220) other = 220;
    for (int i = 0; i < n; i++) w[i] = (i == active) ? 220 : other;
}

static void show_page(int p)
{
    s_cur_page = p;
    int nav_w[MAX_PAGES];
    if (s_n_pages >= 6) nav_layout(s_n_pages, p, nav_w);
    const theme_t *th = theme();
    for (int i = 0; i < s_n_pages; i++) {
        bool act = (i == p);
        if (act) lv_obj_remove_flag(s_pages[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_pages[i], LV_OBJ_FLAG_HIDDEN);
        if (s_nav_btn[i]) {
            if (s_n_pages >= 6) {                                        // viele Seiten: nur die aktive zeigt ihren Titel
                lv_obj_set_width(s_nav_btn[i], nav_w[i]);
                if (s_nav_bar[i]) lv_obj_set_width(s_nav_bar[i], nav_w[i]);
                if (s_nav_glow[i]) lv_obj_set_width(s_nav_glow[i], nav_w[i]);
                lv_obj_t *lab = lv_obj_get_child(s_nav_btn[i], 3);
                if (lab) {
                    if (act) lv_obj_remove_flag(lab, LV_OBJ_FLAG_HIDDEN);
                    else lv_obj_add_flag(lab, LV_OBJ_FLAG_HIDDEN);
                }
            }
            uint32_t pc = color_or_accent(ob_config()->pages[i].color);
            lv_obj_set_style_bg_color(s_nav_btn[i], col(th->nav), 0);
            color_bar_state(s_nav_bar[i], s_nav_glow[i], act);
            lv_obj_t *ic = lv_obj_get_child(s_nav_btn[i], 2);
            if (ic) lv_obj_set_style_text_color(ic, act ? col(pc) : dim_color(pc, th->nav), 0);
            lv_obj_t *tx = lv_obj_get_child(s_nav_btn[i], 3);
            if (tx) lv_obj_set_style_text_color(tx, col(act ? th->value : th->title), 0);
        }
    }
}

static void nav_event(lv_event_t *e)
{
    audio_click();
    show_page((int)(intptr_t)lv_event_get_user_data(e));
}

// Zustand einer Kachel darstellen: Wert, Farben, Schriftgroesse.
static void style_onoff(tile_t *t, const char *state)
{
    const theme_t *th = theme();
    bool on = state && !strcmp(state, "on");
    // "nicht verfuegbar" (gedaempftes Symbol) gibt es nur bei Kacheln mit Quelle; eine Taste ohne Quelle sieht immer gleich aus
    bool has_src = t->cfg->entity && t->cfg->entity[0];
    bool na = has_src && (!state || !strcmp(state, "unavailable") || !strcmp(state, "unknown"));
    t->st_on = on;
    t->st_na = na;
    uint32_t c = tile_color(t);
    lv_obj_set_style_bg_color(t->obj, col(th->tile), 0);
    color_bar_state(t->cbar, t->cglow, on);
    if (t->icon) lv_obj_set_style_text_color(t->icon, on ? col(c) : (na ? col(th->title) : dim_color(c, th->tile)), 0);
    if (t->value) lv_obj_set_style_text_color(t->value, col(on ? c : th->value), 0);
}

// ---- Rueckmeldung beim Druecken -------------------------------------------------------------
// Beim Druecken leuchtet die Kachel in der Akzentfarbe auf und bleibt auch bei sehr kurzem Tippen eine Moment
// sichtbar. Kann die Aktion nicht ausgefuehrt werden (kein PC, HA nicht bereit), blinkt sie kurz rot.

#define FLASH_MIN_MS 220
#define FLASH_ERR_MS 500

static void paint_normal(tile_t *t)
{
    const theme_t *th = theme();
    uint32_t c = tile_color(t);
    lv_obj_set_style_bg_color(t->obj, col(th->tile), 0);
    color_bar_state(t->cbar, t->cglow, t->st_on);
    if (t->icon) lv_obj_set_style_text_color(t->icon, t->st_on ? col(c) : (t->st_na ? col(th->title) : dim_color(c, th->tile)), 0);
}

static void paint_flash(tile_t *t, uint32_t bg, uint32_t fg, bool glow)
{
    lv_obj_set_style_bg_color(t->obj, col(bg), 0);
    color_bar_state(t->cbar, t->cglow, glow);
    if (t->icon) lv_obj_set_style_text_color(t->icon, col(fg), 0);
}

static void rep_stop(tile_t *t)
{
    if (t->rep_timer) {
        lv_timer_delete(t->rep_timer);
        t->rep_timer = NULL;
    }
}

static void flash_cancel(tile_t *t)
{
    rep_stop(t);
    if (t->flash_timer) {
        lv_timer_delete(t->flash_timer);
        t->flash_timer = NULL;
    }
}

static void flash_timer_cb(lv_timer_t *timer)
{
    tile_t *t = lv_timer_get_user_data(timer);
    t->flash_timer = NULL;                    // einmaliger Timer loescht sich selbst
    t->flash_err = false;
    paint_normal(t);
}

static void flash_schedule(tile_t *t, uint32_t ms)
{
    flash_cancel(t);
    t->flash_timer = lv_timer_create(flash_timer_cb, ms, t);
    lv_timer_set_repeat_count(t->flash_timer, 1);
}

// Gedrueckt sieht eine Kachel aus wie eine eingeschaltete (gleiche Farbgebung wie ein eingeschaltetes Licht)
static void flash_press(tile_t *t)
{
    flash_cancel(t);
    t->flash_err = false;
    paint_flash(t, theme()->tile, tile_color(t), true);
}

static void flash_release(tile_t *t)
{
    if (t->flash_err) return;                 // Fehleranzeige laeuft schon und beendet sich selbst
    flash_schedule(t, FLASH_MIN_MS);
}

static void flash_error(tile_t *t)
{
    t->flash_err = true;
    paint_flash(t, theme()->bad, 0xFFFFFF, false);
    flash_schedule(t, FLASH_ERR_MS);
}

// Ist die Aktion der Kachel im Moment ueberhaupt moeglich? (PC verbunden bzw. HA bereit)
static bool tile_ready(const tile_t *t)
{
    const char *act = t->cfg->action;
    if (act && !strncmp(act, "pc:", 3)) return pclink_connected();
    return net_ha_ready();
}

static void apply_state(tile_t *t, const char *state)
{
    char buf[40];
    if (t->value) {
        format_value(t->cfg, state, buf, sizeof(buf));
        lv_obj_set_style_text_font(t->value, fit_font(buf, t->avail_w, t->avail_h), 0);
        lv_label_set_text(t->value, buf);
        lv_obj_align(t->value, t->cfg->type == TILE_CHART ? LV_ALIGN_TOP_RIGHT : LV_ALIGN_BOTTOM_LEFT, 0, 0);
    }
    if (t->cfg->fmt == FMT_ONOFF || t->cfg->type == TILE_BUTTON) style_onoff(t, state);
}

// ---- Kalender-Kachel ------------------------------------------------------------------------

// Tage seit 1970-01-01 fuer ein Datum (Zivilkalender)
static int64_t civil_days(int Y, int M, int D)
{
    int y = Y - (M <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - era * 400;
    int doy = (153 * (M + (M > 2 ? -3 : 9)) + 2) / 5 + D - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + doe - 719468;
}

// "Heute 18:30", "Morgen", "Mi 18.11. 09:00" (ohne gueltige Uhrzeit im Geraet nur "18.11.")
static void cal_when(const cal_event_t *e, char *out, size_t n)
{
    int Y, M, D;
    if (sscanf(e->date, "%d-%d-%d", &Y, &M, &D) != 3) {
        snprintf(out, n, "%s", e->date);
        return;
    }
    int64_t days = civil_days(Y, M, D);
    time_t now = time(NULL);
    char day[24];
    if (now > 1700000000) {
        struct tm lt_tm;
        localtime_r(&now, &lt_tm);
        int64_t diff = days - civil_days(lt_tm.tm_year + 1900, lt_tm.tm_mon + 1, lt_tm.tm_mday);
        if (diff == 0) {
            snprintf(day, sizeof(day), "%s", tr("cal.today"));
        } else if (diff == 1) {
            snprintf(day, sizeof(day), "%s", tr("cal.tomorrow"));
        } else {
            char key[12];
            snprintf(key, sizeof(key), "wds.%d", (int)((days % 7 + 11) % 7));   // 1970-01-01 war ein Donnerstag
            snprintf(day, sizeof(day), "%s %d.%d.", tr(key), D, M);
        }
    } else {
        snprintf(day, sizeof(day), "%d.%d.", D, M);
    }
    if (e->time[0]) snprintf(out, n, "%s %s", day, e->time);
    else snprintf(out, n, "%s", day);
}

static void cal_refresh(tile_t *t)
{
    if (t->cfg->type != TILE_CALENDAR) return;
    char when[64];
    int whenw = 0;
    int shown = s_cal_n < t->cal_rows ? s_cal_n : t->cal_rows;
    for (int i = 0; i < shown; i++) {                       // Breite der ersten Spalte = laengster Eintrag
        cal_when(&s_cal[i], when, sizeof(when));
        lv_point_t sz;
        lv_text_get_size(&sz, when, ob_font(20), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (sz.x > whenw) whenw = sz.x;
    }
    if (whenw > t->cal_w * 2 / 3) whenw = t->cal_w * 2 / 3;
    for (int i = 0; i < t->cal_rows; i++) {
        if (i >= shown) {
            lv_obj_add_flag(t->cal_when[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(t->cal_title[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        cal_when(&s_cal[i], when, sizeof(when));
        int y = t->cal_top + i * CAL_ROW_H;
        lv_label_set_text(t->cal_when[i], when);
        lv_obj_set_pos(t->cal_when[i], 0, y);
        lv_label_set_text(t->cal_title[i], s_cal[i].title);
        lv_obj_set_width(t->cal_title[i], t->cal_w - whenw - 14);
        lv_obj_set_pos(t->cal_title[i], whenw + 14, y);
        lv_obj_remove_flag(t->cal_when[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(t->cal_title[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (shown == 0) {                                       // keine Termine: Hinweis in der ersten Zeile
        lv_label_set_text(t->cal_title[0], tr("cal.none"));
        lv_obj_set_width(t->cal_title[0], t->cal_w);
        lv_obj_set_pos(t->cal_title[0], 0, t->cal_top);
        lv_obj_set_style_text_color(t->cal_title[0], col(theme()->title), 0);
        lv_obj_remove_flag(t->cal_title[0], LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_set_style_text_color(t->cal_title[0], col(theme()->value), 0);
    }
}

// ---- Radio-Kachel ---------------------------------------------------------------------------

// Groesste Schrift, in der der (umbrochene) Text in die Flaeche passt.
static const lv_font_t *fit_font_wrap(const char *text, int w, int h)
{
    static const int sizes[] = { 48, 36, 28, 20 };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        const lv_font_t *f = ob_font(sizes[i]);
        lv_point_t sz;
        lv_text_get_size(&sz, text, f, 0, 0, w, LV_TEXT_FLAG_NONE);
        if (sz.y <= h) return f;
    }
    return ob_font(20);
}

static void radio_refresh(tile_t *t)
{
    if (t->cfg->type != TILE_RADIO) return;
    const theme_t *th = theme();
    const char *name = s_radio_station[0] ? s_radio_station : lt(t->cfg->title);
    if (!name[0]) name = "Radio";
    lv_label_set_text(t->r_station, name);
    const char *song = s_radio_title[0] ? s_radio_title : (s_radio_on ? "..." : "");
    lv_label_set_text(t->r_song, song);
    lv_obj_set_style_text_font(t->r_song, fit_font_wrap(song, t->avail_w, t->avail_h), 0);
    set_icon(t->r_state, s_radio_on ? "stop-circle-outline" : "play-circle-outline");
    lv_obj_set_style_text_color(t->r_state, col(s_radio_on ? tile_color(t) : th->title), 0);
    if (t->r_img) {
        if (s_radio_buf) {
            lv_image_set_src(t->r_img, &s_radio_dsc);
            lv_obj_remove_flag(t->r_img, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(t->r_img, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ui_set_radio(const char *station, const char *title, bool on)
{
    if (!lvgl_port_lock(200)) return;
    snprintf(s_radio_station, sizeof(s_radio_station), "%.63s", station ? station : "");
    snprintf(s_radio_title, sizeof(s_radio_title), "%.159s", title ? title : "");
    s_radio_on = on;
    for (int i = 0; i < s_n_tiles; i++) radio_refresh(&s_tiles[i]);
    lvgl_port_unlock();
}

int ui_radio_image(int w, int h, int off, const uint8_t *data, int len)
{
    if (w == 0 || h == 0) {                           // Logo entfernen
        free(s_radio_wip);
        s_radio_wip = NULL;
        if (!lvgl_port_lock(1000)) return -1;
        if (s_radio_buf) {
            lv_image_cache_drop(&s_radio_dsc);
            for (int i = 0; i < s_n_tiles; i++) if (s_tiles[i].r_img) lv_obj_add_flag(s_tiles[i].r_img, LV_OBJ_FLAG_HIDDEN);
            free(s_radio_buf);
            s_radio_buf = NULL;
        }
        lvgl_port_unlock();
        return 1;
    }
    int total = RADIO_IMG * RADIO_IMG * 2;
    if (w != RADIO_IMG || h != RADIO_IMG || off < 0 || len <= 0 || off + len > total) return -1;
    // Die Stuecke werden ohne LVGL-Sperre gesammelt (das Bild ist noch nicht sichtbar): so staut sich der USB-Empfang nicht
    if (off == 0) {
        free(s_radio_wip);
        s_radio_wip = heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_radio_wip_got = 0;
        if (!s_radio_wip) {
            ESP_LOGW(TAG, "Radio-Logo: kein Speicher fuer %d Bytes", total);
            return -2;
        }
    }
    if (!s_radio_wip) return 0;                      // das Bild wurde schon verworfen: weitere Stuecke still ignorieren
    if (off != s_radio_wip_got) {                     // ein Stueck ging verloren: Bild verwerfen, nie halb anzeigen
        ESP_LOGW(TAG, "Radio-Logo unvollstaendig (erwartet %d, erhalten %d)", s_radio_wip_got, off);
        free(s_radio_wip);
        s_radio_wip = NULL;
        return -3;
    }
    memcpy(s_radio_wip + off, data, len);
    s_radio_wip_got += len;
    if (s_radio_wip_got < total) return 0;

    if (!lvgl_port_lock(1000)) {                      // vollstaendig: das neue Bild uebernehmen
        ESP_LOGW(TAG, "LVGL-Sperre nicht erhalten, Radio-Logo verworfen");
        free(s_radio_wip);
        s_radio_wip = NULL;
        return -4;
    }
    for (int i = 0; i < s_n_tiles; i++) if (s_tiles[i].r_img) lv_image_set_src(s_tiles[i].r_img, NULL);
    lv_image_cache_drop(&s_radio_dsc);
    free(s_radio_buf);
    s_radio_buf = s_radio_wip;
    s_radio_wip = NULL;
    memset(&s_radio_dsc, 0, sizeof(s_radio_dsc));
    s_radio_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_radio_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_radio_dsc.header.w = RADIO_IMG;
    s_radio_dsc.header.h = RADIO_IMG;
    s_radio_dsc.header.stride = RADIO_IMG * 2;
    s_radio_dsc.data_size = total;
    s_radio_dsc.data = s_radio_buf;
    for (int i = 0; i < s_n_tiles; i++) radio_refresh(&s_tiles[i]);
    lvgl_port_unlock();
    ESP_LOGI(TAG, "Radio-Logo uebernommen");
    return 1;
}

static void build_tile(lv_obj_t *page, tile_t *t, int cell_h)
{
    const theme_t *th = theme();
    const tile_cfg_t *c = t->cfg;
    int pw = c->w * CELL_W + (c->w - 1) * GAP;
    int ph = c->h * cell_h + (c->h - 1) * GAP;

    lv_obj_t *o = lv_obj_create(page);
    t->obj = o;
    lv_obj_set_size(o, pw, ph);
    lv_obj_set_pos(o, c->x * (CELL_W + GAP), c->y * (cell_h + GAP));
    lv_obj_set_style_bg_color(o, col(th->tile), 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_radius(o, 16, 0);
    lv_obj_set_style_pad_all(o, PAD, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    make_color_bar(o, pw, ph, tile_color(t), &t->cbar, &t->cglow);
    color_bar_state(t->cbar, t->cglow, false);

    if (c->type == TILE_VALUE) {
        bool narrow = pw < 150;
        t->title = make_label(o, ob_font(narrow ? 14 : 20), th->title, lt(c->title));
        lv_obj_align(t->title, LV_ALIGN_TOP_LEFT, 0, 0);
        if (c->icon) {
            t->icon = make_icon(o, c->icon, narrow ? 24 : 28, th->title);
            lv_obj_align(t->icon, LV_ALIGN_TOP_RIGHT, 0, 0);
        }
        t->value = make_label(o, ob_font(20), tile_color(t), "-");
        t->avail_w = pw - 2 * PAD;
        // Platz fuer den Wert: die Hoehe des Titels (auch mehrzeilig) abziehen
        lv_point_t ts;
        lv_text_get_size(&ts, lt(c->title), ob_font(narrow ? 14 : 20), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        t->avail_h = ph - 2 * PAD - (ts.y + (narrow ? 5 : 8));
        lv_obj_align(t->value, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    } else if (c->type == TILE_CHART) {
        bool narrow = pw < 150;
        t->title = make_label(o, ob_font(narrow ? 14 : 20), th->title, lt(c->title));
        lv_obj_align(t->title, LV_ALIGN_TOP_LEFT, 0, 0);
        int top = narrow ? 24 : 38;                                   // Platz fuer Titel und Zahl
        t->value = make_label(o, ob_font(20), th->value, "-");
        t->avail_w = (pw - 2 * PAD) * 55 / 100;
        t->avail_h = top;
        lv_obj_align(t->value, LV_ALIGN_TOP_RIGHT, 0, 0);
        t->chart = lv_chart_create(o);
        lv_obj_set_size(t->chart, pw - 2 * PAD, ph - 2 * PAD - top);
        lv_obj_align(t->chart, LV_ALIGN_TOP_LEFT, 0, top);
        lv_chart_set_type(t->chart, LV_CHART_TYPE_LINE);
        lv_chart_set_point_count(t->chart, CHART_POINTS);
        lv_obj_set_style_bg_opa(t->chart, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(t->chart, 0, 0);
        lv_obj_set_style_pad_all(t->chart, 0, 0);
        lv_obj_set_style_size(t->chart, 0, 0, LV_PART_INDICATOR);      // keine Punkt-Markierungen
        lv_obj_set_style_line_width(t->chart, 2, LV_PART_ITEMS);
        lv_obj_set_style_line_color(t->chart, col(th->nav), LV_PART_MAIN);
        lv_chart_set_div_line_count(t->chart, 3, 0);
        lv_obj_remove_flag(t->chart, LV_OBJ_FLAG_CLICKABLE);
        t->ser = lv_chart_add_series(t->chart, col(tile_color(t)), LV_CHART_AXIS_PRIMARY_Y);
        lv_chart_set_all_values(t->chart, t->ser, LV_CHART_POINT_NONE);
        lv_chart_set_axis_range(t->chart, LV_CHART_AXIS_PRIMARY_Y, 0, 10000);
        int every = (int)(c->span_s ? c->span_s : 120) / CHART_POINTS;
        t->chart_every = every < 1 ? 1 : every;
        t->chart_tick = t->chart_every;                               // gleich beim ersten Tick einen Punkt setzen
    } else if (c->type == TILE_RADIO) {
        int logo = ph - 2 * PAD;
        if (logo > RADIO_IMG) logo = RADIO_IMG;
        if (logo > pw / 2) logo = pw / 2;
        int x0 = 0;
        t->r_logo = logo >= 48 ? logo : 0;
        if (t->r_logo) {
            t->r_box = make_plain(o, logo, logo);
            lv_obj_set_style_bg_opa(t->r_box, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(t->r_box, col(th->nav), 0);
            lv_obj_set_style_radius(t->r_box, 8, 0);
            lv_obj_align(t->r_box, LV_ALIGN_TOP_LEFT, 0, 0);
            t->r_ph = make_icon(t->r_box, "radio", logo >= 100 ? 64 : 36, th->title);
            lv_obj_center(t->r_ph);
            t->r_img = lv_image_create(o);
            lv_obj_set_size(t->r_img, logo, logo);
            lv_image_set_inner_align(t->r_img, LV_IMAGE_ALIGN_STRETCH);
            lv_obj_align(t->r_img, LV_ALIGN_TOP_LEFT, 0, 0);
            lv_obj_add_flag(t->r_img, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(t->r_img, LV_OBJ_FLAG_CLICKABLE);
            x0 = logo + 16;
        }
        int avail = pw - 2 * PAD - x0;
        t->r_station = make_label(o, ob_font(20), th->title, "");
        lv_obj_set_width(t->r_station, avail);
        lv_label_set_long_mode(t->r_station, LV_LABEL_LONG_DOT);
        lv_obj_align(t->r_station, LV_ALIGN_TOP_LEFT, x0, 0);
        t->r_song = make_label(o, ob_font(28), th->value, "");
        t->avail_w = avail;
        t->avail_h = ph - 2 * PAD - 30 - 40;
        if (t->avail_h < 28) t->avail_h = 28;
        lv_obj_set_size(t->r_song, avail, t->avail_h);
        lv_label_set_long_mode(t->r_song, LV_LABEL_LONG_DOT);
        lv_obj_align(t->r_song, LV_ALIGN_TOP_LEFT, x0, 30);
        t->r_state = make_icon(o, "play-circle-outline", 36, th->title);
        lv_obj_align(t->r_state, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
        radio_refresh(t);
    } else if (c->type == TILE_CALENDAR) {
        bool narrow = pw < 150;
        t->title = make_label(o, ob_font(narrow ? 14 : 20), th->title, lt(c->title));
        lv_obj_align(t->title, LV_ALIGN_TOP_LEFT, 0, 0);
        if (c->icon) {
            t->icon = make_icon(o, c->icon, narrow ? 24 : 28, th->title);
            lv_obj_align(t->icon, LV_ALIGN_TOP_RIGHT, 0, 0);
        }
        lv_point_t ts;
        lv_text_get_size(&ts, lt(c->title), ob_font(narrow ? 14 : 20), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        t->cal_top = ts.y + 8;
        t->cal_w = pw - 2 * PAD;
        t->cal_rows = (ph - 2 * PAD - t->cal_top) / CAL_ROW_H;
        if (t->cal_rows < 1) t->cal_rows = 1;
        if (t->cal_rows > CAL_MAX) t->cal_rows = CAL_MAX;
        for (int i = 0; i < t->cal_rows; i++) {
            t->cal_when[i] = make_label(o, ob_font(20), tile_color(t), "");
            t->cal_title[i] = make_label(o, ob_font(20), th->value, "");
            lv_label_set_long_mode(t->cal_title[i], LV_LABEL_LONG_DOT);
        }
        cal_refresh(t);
    } else {
        bool big = (c->w >= 2 && c->h >= 2);
        t->icon = make_icon(o, c->icon ? c->icon : "help-circle", big ? 64 : 48, th->value);
        lv_obj_align(t->icon, LV_ALIGN_CENTER, 0, big ? -18 : -14);
        t->title = make_label(o, ob_font(big ? 28 : 14), th->title, lt(c->title));
        lv_obj_set_width(t->title, pw - 2 * PAD);
        lv_obj_set_style_text_align(t->title, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(t->title, LV_ALIGN_BOTTOM_MID, 0, 0);
        if (c->trigger == TRIG_HOLD) {            // Fortschritt beim Halten, oben, damit der Finger ihn nicht verdeckt
            t->bar = lv_bar_create(o);
            lv_obj_set_size(t->bar, pw - 2 * PAD, 8);
            lv_obj_align(t->bar, LV_ALIGN_TOP_MID, 0, 0);
            lv_bar_set_range(t->bar, 0, 100);
            lv_obj_set_style_bg_color(t->bar, col(th->nav), LV_PART_MAIN);
            lv_obj_set_style_bg_color(t->bar, col(tile_color(t)), LV_PART_INDICATOR);
        }
    }
    if ((c->type == TILE_BUTTON || c->type == TILE_RADIO) && c->trigger != TRIG_NONE) lv_obj_add_event_cb(o, tile_event, LV_EVENT_ALL, t);
    apply_state(t, NULL);
}

// Jede Entitaet nur einmal abonnieren, auch wenn mehrere Kacheln sie zeigen.
static void collect_entities(void)
{
    const ob_config_t *cfg = ob_config();
    s_entities = calloc(s_n_tiles + 2, sizeof(char *));
    s_n_entities = 0;
    for (int i = 0; i < s_n_tiles + cfg->n_idle_items; i++) {
        const char *e = i < s_n_tiles ? s_tiles[i].cfg->entity : cfg->idle_items[i - s_n_tiles].entity;
        if (!e || !e[0] || !strncmp(e, "pc:", 3)) continue;     // PC-Werte kommen ueber USB, nicht von HA
        bool known = false;
        for (int k = 0; k < s_n_entities; k++)
            if (!strcmp(s_entities[k], e)) known = true;
        if (!known) s_entities[s_n_entities++] = e;
    }
}

// ---- Uhr ------------------------------------------------------------------------------------

// Verlaufs-Kacheln: je Zeitraum/60 Sekunden den zuletzt gemeldeten Wert als Punkt anhaengen
static void chart_push(tile_t *t)
{
    const char *st = cache_get(t->cfg->entity);
    int32_t v = LV_CHART_POINT_NONE;
    if (st && st[0] && strcmp(st, "unavailable") && strcmp(st, "unknown")) {
        char *end = NULL;
        float f = strtof(st, &end);
        if (end != st) v = (int32_t)(f * 100.0f);
    }
    lv_chart_set_next_value(t->chart, t->ser, v);
    if (t->cfg->fmt == FMT_PERCENT) {                                  // Prozent: immer 0 bis 100
        lv_chart_set_axis_range(t->chart, LV_CHART_AXIS_PRIMARY_Y, 0, 10000);
        return;
    }
    // sonst: Bereich aus den Werten der Linie, mit etwas Luft
    const int32_t *y = lv_chart_get_series_y_array(t->chart, t->ser);
    int32_t lo = INT32_MAX, hi = INT32_MIN;
    for (int i = 0; i < CHART_POINTS; i++) {
        if (y[i] == LV_CHART_POINT_NONE) continue;
        if (y[i] < lo) lo = y[i];
        if (y[i] > hi) hi = y[i];
    }
    if (lo > hi) return;                                               // noch keine Werte
    int32_t pad = (hi - lo) / 10;
    if (pad < 50) pad = 50;
    if (lo >= 0 && lo - pad < 0) lo = pad;                             // nicht unter 0 zeichnen, wenn es keine negativen Werte gibt
    lv_chart_set_axis_range(t->chart, LV_CHART_AXIS_PRIMARY_Y, lo - pad, hi + pad);
}

static void charts_tick(void)
{
    for (int i = 0; i < s_n_tiles; i++) {
        tile_t *t = &s_tiles[i];
        if (!t->chart || t->cfg->type != TILE_CHART) continue;
        if (++t->chart_tick >= t->chart_every) {
            t->chart_tick = 0;
            chart_push(t);
        }
    }
}

static void clock_tick(lv_timer_t *timer)
{
    charts_tick();
    (void)timer;
    time_t now = time(NULL);
    if (now < 1700000000) {              // Zeit noch nicht per SNTP synchron
        lv_label_set_text(s_clock, "--:--");
        return;
    }
    struct tm tm;
    localtime_r(&now, &tm);
    char k1[8], k2[8], date[64];
    snprintf(k1, sizeof(k1), "wd.%d", tm.tm_wday);
    snprintf(k2, sizeof(k2), "mo.%d", tm.tm_mon);
    if (i18n_get() == LANG_EN) snprintf(date, sizeof(date), "%s, %s %d, %d", tr(k1), tr(k2), tm.tm_mday, tm.tm_year + 1900);
    else snprintf(date, sizeof(date), "%s, %d. %s %d", tr(k1), tm.tm_mday, tr(k2), tm.tm_year + 1900);
    char hm[8];
    snprintf(hm, sizeof(hm), "%02d:%02d", tm.tm_hour, tm.tm_min);
    lv_label_set_text(s_clock, hm);
    lv_label_set_text(s_date, date);
    if (s_idle_clock) {
        lv_label_set_text(s_idle_clock, hm);
        lv_label_set_text(s_idle_date, date);
    }
}

// ---- Banner ---------------------------------------------------------------------------------

static void idle_exit(void);

static void banner_hide(void)
{
    if (s_banner_timer) {
        lv_timer_delete(s_banner_timer);
        s_banner_timer = NULL;
    }
    lv_obj_add_flag(s_banner, LV_OBJ_FLAG_HIDDEN);
}

static void banner_timeout(lv_timer_t *t)
{
    (void)t;
    s_banner_timer = NULL;                    // einmaliger Timer loescht sich selbst
    lv_obj_add_flag(s_banner, LV_OBJ_FLAG_HIDDEN);
}

static void banner_click(lv_event_t *e)
{
    (void)e;
    banner_hide();
}

static void banner_build(void)
{
    s_banner = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_banner, 984, 104);
    lv_obj_align(s_banner, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_set_style_radius(s_banner, 20, 0);
    lv_obj_set_style_border_width(s_banner, 0, 0);
    lv_obj_set_style_pad_all(s_banner, 18, 0);
    lv_obj_remove_flag(s_banner, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_banner, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_banner, banner_click, LV_EVENT_CLICKED, NULL);
    s_banner_title = make_label(s_banner, ob_font(28), 0xFFFFFF, "");
    lv_obj_align(s_banner_title, LV_ALIGN_TOP_LEFT, 0, 0);
    s_banner_text = make_label(s_banner, ob_font(20), 0xFFFFFF, "");
    lv_obj_align(s_banner_text, LV_ALIGN_TOP_LEFT, 0, 42);
}

void ui_show_banner(const char *title, const char *text, banner_level_t level, int duration_s)
{
    const theme_t *th = theme();
    const uint32_t colors[] = { th->info, th->success, th->warn, th->alarm };
    if (!lvgl_port_lock(200)) return;
    idle_exit();                              // Banner weckt das Display
    if (s_banner_timer) {
        lv_timer_delete(s_banner_timer);
        s_banner_timer = NULL;
    }
    lv_obj_set_style_bg_color(s_banner, col(colors[level]), 0);
    lv_label_set_text(s_banner_title, title ? title : "");
    lv_label_set_text(s_banner_text, text ? text : "");
    lv_obj_remove_flag(s_banner, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_banner);
    if (duration_s > 0) {
        s_banner_timer = lv_timer_create(banner_timeout, (uint32_t)duration_s * 1000, NULL);
        lv_timer_set_repeat_count(s_banner_timer, 1);
    }
    lvgl_port_unlock();
}

// ---- Ruhemodus ------------------------------------------------------------------------------

#define IDLE_RANGE_X 200   // Verschiebung der Uhrgruppe +/- in Pixeln (gegen Bildretention)
#define IDLE_RANGE_Y 110

static void idle_move(void)
{
    int dx, dy;
    do {
        dx = (int)(esp_random() % (2 * IDLE_RANGE_X + 1)) - IDLE_RANGE_X;
        dy = (int)(esp_random() % (2 * IDLE_RANGE_Y + 1)) - IDLE_RANGE_Y;
    } while (abs(dx - s_idle_dx) + abs(dy - s_idle_dy) < 150);
    s_idle_dx = dx;
    s_idle_dy = dy;
    lv_obj_align(s_idle_grp, LV_ALIGN_CENTER, dx, dy);
}

static void idle_enter(void)
{
    if (s_idle_on) return;
    const theme_t *th = theme();
    s_idle_on = true;
    s_idle_ticks = 0;
    s_idle_total = 0;
    lv_obj_set_style_bg_color(s_idle, col(th->idle_bg), 0);
    lv_obj_set_style_text_color(s_idle_clock, col(th->idle_fg), 0);
    lv_obj_set_style_text_color(s_idle_date, col(th->title), 0);
    const ob_config_t *icfg = ob_config();
    lv_obj_set_style_bg_color(s_idle_line, col(color_or_accent(icfg->pages[0].color)), 0);
    for (int i = 0; i < 2; i++) {
        uint32_t c = i < icfg->n_idle_items ? color_or_accent(icfg->idle_items[i].color) : th->accent;
        lv_obj_set_style_bg_color(s_idle_card[i].box, col(th->tile), 0);
        lv_obj_set_style_bg_color(s_idle_card[i].bar, col(c), 0);
        lv_obj_set_style_bg_color(s_idle_card[i].glow, col(c), 0);
        lv_obj_set_style_bg_grad_color(s_idle_card[i].glow, col(c), 0);
        lv_obj_set_style_text_color(s_idle_card[i].title, col(th->title), 0);
        lv_obj_set_style_text_color(s_idle_card[i].value, col(c), 0);
        color_bar_state(s_idle_card[i].bar, s_idle_card[i].glow, true);
    }
    idle_move();
    lv_obj_remove_flag(s_idle, LV_OBJ_FLAG_HIDDEN);
    board_set_backlight(ob_config()->idle_brightness);
    ESP_LOGI(TAG, "Ruhemodus an");
}

static void idle_exit(void)
{
    if (!s_idle_on) return;
    s_idle_on = false;
    s_screen_off = false;
    lv_obj_add_flag(s_idle, LV_OBJ_FLAG_HIDDEN);
    board_set_backlight(ob_config()->brightness);
    lv_display_trigger_activity(NULL);        // Inaktivitaetszaehler zuruecksetzen
    ESP_LOGI(TAG, "Ruhemodus aus");
}

static void idle_touch(lv_event_t *e)
{
    (void)e;
    idle_exit();                              // die Beruehrung weckt nur, sie loest nichts darunter aus
}

void ui_restore_backlight(void)
{
    const ob_config_t *cfg = ob_config();
    board_set_backlight(s_screen_off ? 0 : (s_idle_on ? cfg->idle_brightness : cfg->brightness));
}

static void screen_off(void)
{
    if (s_screen_off) return;
    s_screen_off = true;
    board_set_backlight(0);
    ESP_LOGI(TAG, "Display aus");
}

static void idle_check(lv_timer_t *t)
{
    (void)t;
    const ob_config_t *cfg = ob_config();
    bool banner_visible = s_banner && !lv_obj_has_flag(s_banner, LV_OBJ_FLAG_HIDDEN);
    if (s_idle_on) {
        s_idle_total++;
        if (!s_screen_off && cfg->idle_off_s > 0 && s_idle_total >= cfg->idle_off_s) screen_off();
        if (!s_screen_off && ++s_idle_ticks >= cfg->idle_move_s) {
            s_idle_ticks = 0;
            idle_move();
        }
    } else if (!banner_visible && lv_display_get_inactive_time(NULL) > (uint32_t)cfg->idle_s * 1000) {
        idle_enter();
    }
    // PC weg und lange keine Beruehrung: Display aus (ohne auf die normale Ruhemodus-Zeit zu warten)
    if (cfg->pc_away && s_pc_away && !s_screen_off && !banner_visible &&
        lv_display_get_inactive_time(NULL) >= (uint32_t)cfg->pc_away_delay_s * 1000) {
        idle_enter();
        screen_off();
    }
}

// Text der Werte im Ruhemodus neu setzen (bis zu zwei, mit Titel)
static void idle_update_info(void)
{
    if (!s_idle_card[0].box) return;
    const ob_config_t *cfg = ob_config();
    int n = cfg->n_idle_items;
    for (int i = 0; i < 2; i++) {
        if (i >= n) {
            lv_obj_add_flag(s_idle_card[i].box, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(s_idle_card[i].box, LV_OBJ_FLAG_HIDDEN);
        int x = n == 1 ? 0 : (i == 0 ? -(IDLE_CARD_W / 2 + 8) : IDLE_CARD_W / 2 + 8);
        lv_obj_align(s_idle_card[i].box, LV_ALIGN_CENTER, x, 112);
        lv_label_set_text(s_idle_card[i].title, lt(cfg->idle_items[i].title));
        lv_label_set_text(s_idle_card[i].value, s_idle_val[i]);
    }
}

static void idle_build(void)
{
    s_idle = make_plain(lv_layer_top(), SCR_W, 600);
    lv_obj_set_pos(s_idle, 0, 0);
    lv_obj_set_style_bg_opa(s_idle, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_idle, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_idle, idle_touch, LV_EVENT_PRESSED, NULL);

    // Gruppe mit Uhr, Datum und Kurzinfo; wird im Ruhemodus regelmaessig verschoben
    s_idle_grp = make_plain(s_idle, 600, 330);
    lv_obj_remove_flag(s_idle_grp, LV_OBJ_FLAG_CLICKABLE);   // Beruehrungen gehen an die Flaeche dahinter
    lv_obj_align(s_idle_grp, LV_ALIGN_CENTER, 0, 0);

    s_idle_clock = make_label(s_idle_grp, ob_font(120), 0xFFFFFF, "--:--");
    lv_obj_align(s_idle_clock, LV_ALIGN_CENTER, 0, -78);
    s_idle_line = make_plain(s_idle_grp, 320, 6);                 // Akzentlinie unter der Uhr
    lv_obj_set_style_bg_opa(s_idle_line, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_idle_line, 3, 0);
    lv_obj_remove_flag(s_idle_line, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_idle_line, LV_ALIGN_CENTER, 0, 4);
    s_idle_date = make_label(s_idle_grp, ob_font(28), 0xFFFFFF, "");
    lv_obj_align(s_idle_date, LV_ALIGN_CENTER, 0, 42);
    for (int i = 0; i < 2; i++) {
        lv_obj_t *box = make_plain(s_idle_grp, IDLE_CARD_W, IDLE_CARD_H);
        lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(box, 14, 0);
        make_color_bar(box, IDLE_CARD_W, IDLE_CARD_H, 0xFFFFFF, &s_idle_card[i].bar, &s_idle_card[i].glow);
        s_idle_card[i].box = box;
        s_idle_card[i].title = make_label(box, ob_font(20), 0xFFFFFF, "");
        lv_obj_align(s_idle_card[i].title, LV_ALIGN_TOP_MID, 0, 8);
        s_idle_card[i].value = make_label(box, ob_font(28), 0xFFFFFF, "-");
        lv_obj_align(s_idle_card[i].value, LV_ALIGN_BOTTOM_MID, 0, -12);
        lv_obj_add_flag(box, LV_OBJ_FLAG_HIDDEN);
    }

    lv_timer_create(idle_check, 1000, NULL);
}

// ---- Gesamtaufbau ---------------------------------------------------------------------------

static const ob_config_t *s_ui_cfg;      // Konfiguration der zuletzt aufgebauten Oberflaeche (bleibt bis nach dem naechsten ui_reload gueltig)

static void build_main(void)
{
    const theme_t *th = theme();
    const ob_config_t *cfg = ob_config();
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, col(th->bg), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    // Kopfzeile: Uhr und Datum links, Verbindungssymbole rechts
    lv_obj_t *head = make_plain(scr, GRID_W, 46);
    lv_obj_set_pos(head, GRID_X, 12);
    lv_obj_t *left = make_row(head, 18);
    lv_obj_align(left, LV_ALIGN_LEFT_MID, 0, 0);
    s_clock = make_label(left, ob_font(36), th->value, "--:--");
    s_date = make_label(left, ob_font(20), th->title, "");
    lv_obj_t *right = make_row(head, 20);
    lv_obj_align(right, LV_ALIGN_RIGHT_MID, 0, 0);
    s_st_pc = make_icon(right, "monitor", 28, th->bad);
    s_st_mqtt = make_icon(right, "access-point-network", 28, th->bad);
    s_st_ha = make_icon(right, "home-assistant", 28, th->bad);
    s_st_wifi = make_icon(right, "wifi-off", 28, th->bad);

    // Kacheln aller Seiten
    s_n_pages = cfg->n_pages > MAX_PAGES ? MAX_PAGES : cfg->n_pages;
    s_n_tiles = 0;
    for (int p = 0; p < s_n_pages; p++) s_n_tiles += cfg->pages[p].n_tiles;
    s_tiles = calloc(s_n_tiles ? s_n_tiles : 1, sizeof(tile_t));
    int ti = 0;
    for (int p = 0; p < s_n_pages; p++) {
        int grid_h = s_n_pages > 1 ? GRID_H : GRID_H_FULL;
        s_pages[p] = make_plain(scr, GRID_W, grid_h);
        lv_obj_set_pos(s_pages[p], GRID_X, GRID_Y);
        int rows = cfg->pages[p].rows ? cfg->pages[p].rows : GRID_ROWS;
        int cell_h = (grid_h - (rows - 1) * GAP) / rows;      // Zellhoehe ergibt sich aus der Reihenzahl
        for (int k = 0; k < cfg->pages[p].n_tiles; k++) {
            s_tiles[ti].cfg = &cfg->pages[p].tiles[k];
            build_tile(s_pages[p], &s_tiles[ti], cell_h);
            const char *known = cache_get(s_tiles[ti].cfg->entity);   // zuletzt gemeldeten Wert sofort anzeigen
            if (known) apply_state(&s_tiles[ti], known);
            ti++;
        }
    }
    collect_entities();

    // Navigationsleiste (nur bei mehreren Seiten)
    for (int i = 0; i < MAX_PAGES; i++) { s_nav_btn[i] = NULL; s_nav_bar[i] = s_nav_glow[i] = NULL; }
    if (s_n_pages > 1) {
        lv_obj_t *nav = make_plain(scr, GRID_W, NAV_H);
        lv_obj_set_pos(nav, GRID_X, NAV_Y);
        lv_obj_set_flex_flow(nav, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(nav, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(nav, 16, 0);
        for (int p = 0; p < s_n_pages; p++) {
            lv_obj_t *b = lv_button_create(nav);
            s_nav_btn[p] = b;
            int widths[MAX_PAGES];
            nav_layout(s_n_pages, 0, widths);
            int nav_w = widths[p];
            lv_obj_set_size(b, nav_w, NAV_H);
            lv_obj_set_style_radius(b, 28, 0);
            lv_obj_set_style_shadow_width(b, 0, 0);
            lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_column(b, 10, 0);
            make_color_bar(b, nav_w, NAV_H, color_or_accent(cfg->pages[p].color), &s_nav_bar[p], &s_nav_glow[p]);
            make_icon(b, cfg->pages[p].icon ? cfg->pages[p].icon : "help-circle", 28, th->value);
            lv_obj_t *nav_label = make_label(b, ob_font(20), th->value, lt(cfg->pages[p].title));
            if (nav_w < 220 || s_n_pages >= 6) {
                lv_label_set_long_mode(nav_label, LV_LABEL_LONG_DOT);
                int room = (s_n_pages >= 6 ? 220 : nav_w) - 28 - 10 - 20;     // Symbol, Abstand, Rand
                if (room < 10) room = 10;
                lv_obj_set_width(nav_label, room);
            }
            lv_obj_add_event_cb(b, nav_event, LV_EVENT_CLICKED, (void *)(intptr_t)p);
        }
    }
    show_page(0);
    clock_tick(NULL);
    s_ui_cfg = cfg;
}

void ui_init(void)
{
    const ob_config_t *cfg = ob_config();
    lvgl_port_lock(0);
    fonts_init();
    i18n_set_code(cfg->language);
    theme_set(cfg->theme);

    idle_build();       // Reihenfolge auf der obersten Ebene: Ruhemodus < Rueckfrage < Banner
    confirm_build();
    banner_build();
    build_main();
    lv_timer_create(clock_tick, 1000, NULL);
    lvgl_port_unlock();
    ESP_LOGI(TAG, "UI aufgebaut (%d Seiten, %d Kacheln, %d Entitaeten)", s_n_pages, s_n_tiles, s_n_entities);
}

// ---- Sanftes Neuladen ------------------------------------------------------------------------
// Aendert sich nur etwas an einzelnen Kacheln (verschieben, Groesse, Text, Symbol ...), werden nur diese angepasst statt
// die ganze Oberflaeche abzubauen und neu zu zeichnen: das gibt kein Aufblitzen des Displays.

static bool str_eq(const char *a, const char *b) { return a == b || (a && b && !strcmp(a, b)); }
static bool lt_eq(ltext_t a, ltext_t b) { return str_eq(a.de, b.de) && str_eq(a.en, b.en); }

// Gleicher Inhalt und gleiche Groesse (die Position darf anders sein)?
static bool tile_same_look(const tile_cfg_t *a, const tile_cfg_t *b)
{
    return a->type == b->type && a->w == b->w && a->h == b->h && str_eq(a->entity, b->entity) && lt_eq(a->title, b->title) &&
           str_eq(a->icon, b->icon) && a->fmt == b->fmt && a->max == b->max && a->span_s == b->span_s && a->trigger == b->trigger && a->hold_ms == b->hold_ms &&
           str_eq(a->action, b->action) && a->color == b->color;
}

static void tile_rebuild(int page, tile_t *t, int cell_h)
{
    flash_cancel(t);
    if (t->bar) lv_anim_delete(t->bar, bar_exec);
    if (s_confirm_tile == t) {
        s_confirm_tile = NULL;
        if (s_confirm) lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_delete(t->obj);
    const tile_cfg_t *cfg = t->cfg;
    memset(t, 0, sizeof(*t));
    t->cfg = cfg;
    build_tile(s_pages[page], t, cell_h);
    const char *known = cache_get(cfg->entity);
    if (known) apply_state(t, known);
}

// true, wenn die Oberflaeche angepasst werden konnte (sonst muss sie ganz neu aufgebaut werden)
static bool reload_gentle(const ob_config_t *old, const ob_config_t *cfg)
{
    if (!old || old->n_pages != cfg->n_pages || cfg->n_pages > MAX_PAGES) return false;
    if (strcmp(old->language, cfg->language) || strcmp(old->theme, cfg->theme)) return false;
    int total = 0;
    for (int p = 0; p < cfg->n_pages; p++) {
        const page_cfg_t *op = &old->pages[p], *np = &cfg->pages[p];
        if (op->n_tiles != np->n_tiles || op->rows != np->rows || op->color != np->color || !lt_eq(op->title, np->title) || !str_eq(op->icon, np->icon)) return false;
        total += np->n_tiles;
    }
    if (total != s_n_tiles) return false;

    int ti = 0;
    for (int p = 0; p < cfg->n_pages; p++) {
        int grid_h = cfg->n_pages > 1 ? GRID_H : GRID_H_FULL;
        int rows = cfg->pages[p].rows ? cfg->pages[p].rows : GRID_ROWS;
        int cell_h = (grid_h - (rows - 1) * GAP) / rows;
        for (int k = 0; k < cfg->pages[p].n_tiles; k++, ti++) {
            tile_t *t = &s_tiles[ti];
            const tile_cfg_t *ot = &old->pages[p].tiles[k], *nt = &cfg->pages[p].tiles[k];
            if (t->cfg != ot) return false;              // Zuordnung stimmt nicht: lieber ganz neu aufbauen
            t->cfg = nt;                                 // die alte Konfiguration wird gleich freigegeben
            if (!tile_same_look(ot, nt)) {
                tile_rebuild(p, t, cell_h);
            } else if (ot->x != nt->x || ot->y != nt->y) {
                lv_obj_set_pos(t->obj, nt->x * (CELL_W + GAP), nt->y * (cell_h + GAP));
            }
        }
    }
    free(s_entities);
    s_entities = NULL;
    collect_entities();                                  // die Quellen zeigen in die neue Konfiguration
    s_ui_cfg = cfg;
    return true;
}

void ui_reload(void)
{
    const ob_config_t *cfg = ob_config();
    if (!lvgl_port_lock(1000)) return;
    if (reload_gentle(s_ui_cfg, cfg)) {
        if (!s_idle_on) board_set_backlight(cfg->brightness);
        lvgl_port_unlock();
        ESP_LOGI(TAG, "UI angepasst (%d Kacheln)", s_n_tiles);
        return;
    }
    i18n_set_code(cfg->language);
    theme_set(cfg->theme);
    for (int i = 0; i < s_n_tiles; i++) flash_cancel(&s_tiles[i]);   // offene Timer zeigen sonst auf freigegebene Kacheln
    s_confirm_tile = NULL;                                           // offene Rueckfrage gehoert zu einer alten Kachel
    if (s_confirm) lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_HIDDEN);
    int keep_page = s_cur_page;                                      // nach dem Neuaufbau auf derselben Seite bleiben
    lv_obj_clean(lv_screen_active());
    free(s_tiles);
    free(s_entities);
    s_tiles = NULL;
    s_entities = NULL;
    build_main();
    if (keep_page > 0 && keep_page < s_n_pages) show_page(keep_page);
    {   // Werte im Ruhemodus: zuletzt bekannte Werte aus dem Zwischenspeicher
        const ob_config_t *c = ob_config();
        for (int i = 0; i < c->n_idle_items; i++)
            format_value(&c->idle_items[i], cache_get(c->idle_items[i].entity), s_idle_val[i], sizeof(s_idle_val[i]));
        idle_update_info();
    }
    ui_set_status(s_wifi_ok, s_ha_ok);
    ui_set_mqtt(s_mqtt_ok);
    ui_set_pc(s_pc_ok);
    if (!s_idle_on) board_set_backlight(cfg->brightness);
    lvgl_port_unlock();
    ESP_LOGI(TAG, "UI neu aufgebaut (%d Seiten, %d Kacheln, %d Entitaeten)", s_n_pages, s_n_tiles, s_n_entities);
}

// ---- Aktualisierung aus anderen Tasks -------------------------------------------------------

// Der PC-Editor "drueckt" eine Kachel (Vorfuehrmodus): wie eine Beruehrung mit Klick, Aufleuchten und Aktion
void ui_press_tile(int page, int idx)
{
    if (!lvgl_port_lock(200)) return;
    if (s_ui_cfg && page >= 0 && page < s_ui_cfg->n_pages && idx >= 0 && idx < s_ui_cfg->pages[page].n_tiles) {
        int ti = idx;
        for (int p = 0; p < page; p++) ti += s_ui_cfg->pages[p].n_tiles;
        if (ti < s_n_tiles) {
            tile_t *t = &s_tiles[ti];
            if (t->cfg->type == TILE_BUTTON || t->cfg->type == TILE_RADIO) {
                audio_click();
                if (!tile_ready(t)) {
                    flash_error(t);
                } else {
                    flash_press(t);
                    flash_release(t);
                    if (t->cfg->trigger == TRIG_CONFIRM) confirm_show(t);
                    else if (!do_toggle(t)) flash_error(t);
                }
            }
        }
    }
    lvgl_port_unlock();
}

void ui_show_page(int page, bool click)
{
    if (!lvgl_port_lock(200)) return;
    ESP_LOGI(TAG, "Seite %d anzeigen (aktuell %d von %d)", page, s_cur_page, s_n_pages);
    if (page >= 0 && page < s_n_pages && page != s_cur_page) {
        if (click) audio_click();
        show_page(page);
    }
    lvgl_port_unlock();
}

void ui_set_calendar(const cal_event_t *ev, int n)
{
    if (!lvgl_port_lock(200)) {
        ESP_LOGW(TAG, "LVGL-Sperre nicht erhalten, Kalender verworfen");
        return;
    }
    s_cal_n = n > CAL_MAX ? CAL_MAX : n;
    for (int i = 0; i < s_cal_n; i++) s_cal[i] = ev[i];
    for (int i = 0; i < s_n_tiles; i++) cal_refresh(&s_tiles[i]);
    lvgl_port_unlock();
    ESP_LOGI(TAG, "Kalender: %d Termine", s_cal_n);
}

void ui_set_entity(const char *entity_id, const char *state)
{
    ESP_LOGI(TAG, "HA: %s = %.40s", entity_id, state);
    if (!lvgl_port_lock(200)) {
        ESP_LOGW(TAG, "LVGL-Sperre nicht erhalten, Wert verworfen: %s", entity_id);
        return;
    }
    cache_put(entity_id, state);
    for (int i = 0; i < s_n_tiles; i++) {
        if (!strcmp(s_tiles[i].cfg->entity, entity_id)) apply_state(&s_tiles[i], state);
    }
    // Werte im Ruhemodus
    const ob_config_t *icfg = ob_config();
    bool idle_hit = false;
    for (int i = 0; i < icfg->n_idle_items; i++) {
        if (strcmp(icfg->idle_items[i].entity, entity_id)) continue;
        format_value(&icfg->idle_items[i], state, s_idle_val[i], sizeof(s_idle_val[i]));
        idle_hit = true;
    }
    if (idle_hit) idle_update_info();
    lvgl_port_unlock();
}

void ui_set_status(bool wifi, bool ha)
{
    s_wifi_ok = wifi;
    s_ha_ok = ha;
    if (!s_st_wifi || !lvgl_port_lock(100)) return;
    const theme_t *th = theme();
    set_icon(s_st_wifi, wifi ? "wifi" : "wifi-off");
    lv_obj_set_style_text_color(s_st_wifi, col(wifi ? th->ok : th->bad), 0);
    lv_obj_set_style_text_color(s_st_ha, col(ha ? th->ok : th->bad), 0);
    lvgl_port_unlock();
}

void ui_get_status(bool *wifi, bool *ha, bool *mqtt)
{
    *wifi = s_wifi_ok;
    *ha = s_ha_ok;
    *mqtt = s_mqtt_ok;
}

void ui_set_pc_away(bool away)
{
    if (!lvgl_port_lock(100)) return;
    if (s_pc_away != away) ESP_LOGI(TAG, "PC %s", away ? "weg" : "wieder da");
    s_pc_away = away;
    if (!away) {                              // PC wieder da (entsperrt, aufgewacht, Programm gestartet): Display an
        lv_display_trigger_activity(NULL);
        if (s_idle_on) idle_exit();
    }
    lvgl_port_unlock();
}

void ui_set_pc(bool connected)
{
    s_pc_ok = connected;
    if (!s_st_pc || !lvgl_port_lock(100)) return;
    lv_obj_set_style_text_color(s_st_pc, col(connected ? theme()->ok : theme()->bad), 0);
    lvgl_port_unlock();
}

void ui_set_mqtt(bool connected)
{
    s_mqtt_ok = connected;
    if (!s_st_mqtt || !lvgl_port_lock(100)) return;
    lv_obj_set_style_text_color(s_st_mqtt, col(connected ? theme()->ok : theme()->bad), 0);
    lvgl_port_unlock();
}
