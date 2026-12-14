/*
 * flight_path_vector — the aircraft's flight path vector over the goggles' picture.
 *
 * The vector is the classic HUD symbol: a circle with two wings and a tail. Its vertical
 * position is where the aircraft is really going: the flight-path angle (GPS ground speed and
 * vertical speed) relative to the aircraft's pitch and the camera's uptilt, projected through the
 * selected camera's vertical FOV. It is caged laterally: the flight controller's OSD carries no
 * ground course or sideslip, so the marker stays on the centreline.
 *
 * On an O4 Air Unit flown by Betaflight/INAV the goggles receive no telemetry from DJI, but the
 * flight controller prints its GPS speed, vario and pitch into the OSD it sends. This library is
 * preloaded into dji_glasses, interposes DisplayPortProcess, keeps a copy of the canvas and reads
 * those numbers out of it; DJI's handler then draws the OSD as before. Nothing is sent on the bus
 * and the head IMU is not touched.
 *
 * The marker is rendered in a worker thread into a premultiplied BGRA strip and copied into a
 * core.display overlay card (display service version 3) from the UI thread. The strip is narrow
 * and full height at the screen's centre, so the marker can travel through the whole vertical FOV;
 * core.display hides the card while DJI's menus, panels or an app's own picture take the screen.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "tg.h"
#include "tg_status.h"
#include "tg_flight_path_vector_contract.h"

TG_MOD("flight_path_vector");

#define CARD_W TG_FLIGHT_PATH_VECTOR_OVERLAY_W
#define CARD_H TG_FLIGHT_PATH_VECTOR_OVERLAY_H
#define CARD_X ((TG_SCREEN_W - CARD_W) / 2)
#define CARD_Y 0
#define FRAME_MS TG_FLIGHT_PATH_VECTOR_FRAME_MS
#define STALE_US ((uint64_t)TG_FLIGHT_PATH_VECTOR_STALE_MS * 1000u)
#define PI 3.14159265358979f
#define RAD (PI / 180.f)

static const tg_host *H;
static const tg_display_api *D;
static char g_status_path[512];

static uint64_t now_us(void);            /* defined with the overlay card, below */

/* The settings, written by tg_mod_changed (the loader's watcher thread), read by the worker. */
static int g_enabled = 1, g_cam = 0, g_angle = 0, g_opacity = 80, g_flip_pitch = 0;

/* Camera presets: horizontal and vertical FOV for the 16:9 live view, derived from DJI's diagonal
 * figures (O4 117.6°, O4 Pro 155°) with a rectilinear projection. The O4 Pro figure is its widest
 * (Ultra Wide) mode. Only the vertical angle places the marker; the horizontal is kept for the
 * record and for a future, uncaged lateral component. */
static const struct {
    const char *name;
    float h, v;
} CAMERAS[] = {
    { "O4", 110.4f, 78.0f },
    { "O4 Pro", 151.5f, 131.3f },
};
#define NCAM ((int)(sizeof CAMERAS / sizeof CAMERAS[0]))

/* Start and stop are ordered by this mutex: tg_mod_changed is the only writer. */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thread;
static int g_running;
static volatile int g_stop;

/* ---- status file (Home and the mod's page) --------------------------------- */

enum { FPV_OFF, FPV_WAITING, FPV_HOVER, FPV_ACTIVE, FPV_NO_DISPLAY };
static const struct {
    const char *tone, *value, *detail;
} STATUS_LINES[] = {
    [FPV_OFF] = { "grey", "Off", "Switch it on in Mods" },
    [FPV_WAITING] = { "amber", "Waiting", "Enable GPS speed, vertical speed and pitch in the OSD" },
    [FPV_HOVER] = { "amber", "Hover", "No flight path below 1 m/s" },
    [FPV_ACTIVE] = { "green", "On", "Aircraft flight path" },
    [FPV_NO_DISPLAY] = { "amber", "No overlay", "core.display 1.2.0 is not loaded" },
};
static pthread_mutex_t g_status_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_status_now = -1;

static void status_set(int st) {
    if (!g_status_path[0] || st < 0 || st >= (int)(sizeof STATUS_LINES / sizeof STATUS_LINES[0])) return;
    pthread_mutex_lock(&g_status_mu);
    if (st != g_status_now) {
        g_status_now = st;
        char text[512];
        int n = tg_status_self(text, sizeof text);
        if (n > 0 && (size_t)n < sizeof text - 128) {
            snprintf(text + n, sizeof text - (size_t)n, "tone=%s\nvalue=%s\ndetail=%s\n", STATUS_LINES[st].tone,
                     STATUS_LINES[st].value, STATUS_LINES[st].detail);
            if (tg_status_store(g_status_path, text) < 0) TG_LOG(H, TG_WARN, "cannot write %s", g_status_path);
        }
    }
    pthread_mutex_unlock(&g_status_mu);
}

/* ---- the picture ----------------------------------------------------------- */

typedef struct {
    uint32_t *px;
    int w, h;
} canvas;

typedef struct {
    float r, g, b, a;             /* 0..1 */
} ink;

static ink HUD = { 0.22f, 1.f, 0.48f, 0.90f };   /* OSD Fonts colour: green, or DJI's white */
static float g_alpha = 1.f;                       /* Opacity setting, 0..1 */

/* premultiplied BGRA, source-over */
static inline void plot(canvas *c, int x, int y, const ink *in, float cov) {
    if ((unsigned)x >= (unsigned)c->w || (unsigned)y >= (unsigned)c->h || cov <= 0.f) return;
    if (cov > 1.f) cov = 1.f;
    float a = in->a * cov * g_alpha;
    uint32_t *p = &c->px[(size_t)y * (size_t)c->w + (size_t)x];
    float db = (float)(*p & 0xffu), dg = (float)((*p >> 8) & 0xffu);
    float dr = (float)((*p >> 16) & 0xffu), da = (float)(*p >> 24);
    float nb = in->b * 255.f * a + db * (1.f - a);
    float ng = in->g * 255.f * a + dg * (1.f - a);
    float nr = in->r * 255.f * a + dr * (1.f - a);
    float na = 255.f * a + da * (1.f - a);
    unsigned ub = nb <= 0.f ? 0u : nb >= 255.f ? 255u : (unsigned)(nb + 0.5f);
    unsigned ug = ng <= 0.f ? 0u : ng >= 255.f ? 255u : (unsigned)(ng + 0.5f);
    unsigned ur = nr <= 0.f ? 0u : nr >= 255.f ? 255u : (unsigned)(nr + 0.5f);
    unsigned ua = na <= 0.f ? 0u : na >= 255.f ? 255u : (unsigned)(na + 0.5f);
    *p = ub | (ug << 8) | (ur << 16) | (ua << 24);
}

/* A thick line with a one-pixel-wide edge, so it stays readable over bright video. Walked along
 * its longer axis: a few rows per column instead of the whole bounding box. */
static void segment(canvas *c, float x0, float y0, float x1, float y1, float th, const ink *in) {
    float dx = x1 - x0, dy = y1 - y0, len2 = dx * dx + dy * dy;
    float r = th * 0.5f;
    if (len2 < 1e-6f) {                      /* a dot */
        int xa = (int)floorf(x0 - r - 1.f), xb = (int)ceilf(x0 + r + 1.f);
        int ya = (int)floorf(y0 - r - 1.f), yb = (int)ceilf(y0 + r + 1.f);
        if (xa < 0) xa = 0;
        if (ya < 0) ya = 0;
        if (xb > c->w) xb = c->w;
        if (yb > c->h) yb = c->h;
        for (int y = ya; y < yb; y++)
            for (int x = xa; x < xb; x++) {
                float d = sqrtf((x + 0.5f - x0) * (x + 0.5f - x0) + (y + 0.5f - y0) * (y + 0.5f - y0));
                if (d > r + 1.f) continue;
                plot(c, x, y, in, d <= r ? 1.f : r + 1.f - d);
            }
        return;
    }
    if (fabsf(dx) >= fabsf(dy)) {
        float step = dx > 0 ? 1.f : -1.f;
        float m = dy / dx;
        for (float x = x0; step > 0 ? x <= x1 : x >= x1; x += step) {
            float y = y0 + (x - x0) * m;
            int xa = (int)floorf(x - r - 1.f), xb = (int)ceilf(x + r + 1.f);
            int ya = (int)floorf(y - r - 1.f), yb = (int)ceilf(y + r + 1.f);
            if (xa < 0) xa = 0;
            if (ya < 0) ya = 0;
            if (xb > c->w) xb = c->w;
            if (yb > c->h) yb = c->h;
            for (int yy = ya; yy < yb; yy++)
                for (int xx = xa; xx < xb; xx++) {
                    float d = sqrtf((xx + 0.5f - x) * (xx + 0.5f - x) + (yy + 0.5f - y) * (yy + 0.5f - y));
                    if (d > r + 1.f) continue;
                    plot(c, xx, yy, in, d <= r ? 1.f : r + 1.f - d);
                }
        }
    } else {
        float step = dy > 0 ? 1.f : -1.f;
        float m = dx / dy;
        for (float y = y0; step > 0 ? y <= y1 : y >= y1; y += step) {
            float x = x0 + (y - y0) * m;
            int xa = (int)floorf(x - r - 1.f), xb = (int)ceilf(x + r + 1.f);
            int ya = (int)floorf(y - r - 1.f), yb = (int)ceilf(y + r + 1.f);
            if (xa < 0) xa = 0;
            if (ya < 0) ya = 0;
            if (xb > c->w) xb = c->w;
            if (yb > c->h) yb = c->h;
            for (int yy = ya; yy < yb; yy++)
                for (int xx = xa; xx < xb; xx++) {
                    float d = sqrtf((xx + 0.5f - x) * (xx + 0.5f - x) + (yy + 0.5f - y) * (yy + 0.5f - y));
                    if (d > r + 1.f) continue;
                    plot(c, xx, yy, in, d <= r ? 1.f : r + 1.f - d);
                }
        }
    }
}

static void stroke(canvas *c, float x0, float y0, float x1, float y1, float th) {
    segment(c, x0, y0, x1, y1, th, &HUD);
}

/* A circle as a 48-sided polyline; at this radius the corners are under a pixel. */
static void circle(canvas *c, float cx, float cy, float r, float th) {
    const int n = 48;
    float px = cx + r, py = cy;
    for (int i = 1; i <= n; i++) {
        float a = (float)i * 2.f * PI / (float)n;
        float x = cx + r * cosf(a), y = cy + r * sinf(a);
        segment(c, px, py, x, y, th, &HUD);
        px = x;
        py = y;
    }
}

/* ---- the OSD canvas: speed, vertical speed and pitch ------------------------ */

/* The message as dji_glasses' client receives it: 0x14 bytes of header, then the payload. */
typedef struct __attribute__((packed)) {
    uint32_t msg_id;
    uint16_t dst_machine, dst_host;
    uint16_t attrib, pad0;
    uint16_t seq, pad1;
    uint32_t len;
    uint8_t data[];
} duss_ev;

#define OSD_ROWS 24
#define OSD_COLS 64
#define OSD_CMD_WRITE 3
#define OSD_CMD_CLEAR 2
#define OSD_PITCH_LABEL 0x15
#define OSD_SPEED_LABEL 0x70
#define OSD_KPH 0x9e
#define OSD_MPH 0x9d
#define OSD_MPS 0x9f
#define OSD_FTPS 0x99
#define OSD_VARIO_UP 0x75
#define OSD_VARIO_DOWN 0x76
#define DP_SYM "DisplayPortProcess"
typedef int (*dp_fn)(void *, duss_ev *, void *);

static pthread_mutex_t g_osd_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_osd[OSD_ROWS][OSD_COLS];
static uint64_t g_osd_us;
static uint32_t g_osd_count;
static struct {
    float speed, vario;            /* m/s */
    float pitch;                   /* degrees, FC sign */
    uint64_t speed_us, vario_us, pitch_us;
} g_data;
static dp_fn g_real_dp;

/* The number beginning at `col` (the pitch readout is printed after its glyph). */
static int number_after(int row, int col, float *out) {
    char b[12];
    int n = 0;
    for (int i = 0; i < (int)sizeof b - 1 && col + i < OSD_COLS; i++) {
        uint8_t ch = g_osd[row][col + i];
        if (ch < 0x20 || ch > 0x7e) break;
        b[n++] = (char)ch;
    }
    b[n] = 0;
    char *end;
    float v = strtof(b, &end);
    if (end == b) return 0;
    *out = v;
    return 1;
}

/* The number immediately before `col`, skipping spaces (the value is right-aligned before its
 * unit glyph). */
static int number_before(int row, int col, float *out) {
    int b = col;
    while (b > 0) {
        uint8_t ch = g_osd[row][b - 1];
        if (ch == ' ' || ch == '.' || ch == '-' || (ch >= '0' && ch <= '9')) b--;
        else break;
    }
    while (b < col && g_osd[row][b] == ' ') b++;
    int n = col - b;
    if (n <= 0 || n >= 15) return 0;
    char t[16];
    memcpy(t, &g_osd[row][b], (size_t)n);
    t[n] = 0;
    char *end;
    float v = strtof(t, &end);
    if (end == t) return 0;
    *out = v;
    return 1;
}

/* The number between two columns, for a vario arrow followed by its value. */
static int number_between(int row, int a, int b, float *out) {
    char t[16];
    int n = 0;
    for (int c = a; c < b && c < OSD_COLS; c++) {
        uint8_t ch = g_osd[row][c];
        if (ch == ' ' || ch == '.' || ch == '-' || (ch >= '0' && ch <= '9')) {
            if (n < 15) t[n++] = (char)ch;
        }
    }
    t[n] = 0;
    char *end;
    float v = strtof(t, &end);
    if (end == t) return 0;
    *out = v;
    return 1;
}

/* The number on `row` whose run is closest to column `col`. Some FC layouts put the value on the
 * row below its unit (the GPS speed element does: the icon and unit above, the value underneath). */
static int number_row_near(int row, int col, float *out) {
    int best = 1 << 30, found = 0;
    float bestv = 0.f;
    for (int c = 0; c < OSD_COLS; c++) {
        uint8_t ch = g_osd[row][c];
        if (!((ch >= '0' && ch <= '9') || ch == '-' || ch == '.')) continue;
        int b = c;
        while (b > 0) {
            uint8_t p = g_osd[row][b - 1];
            if ((p >= '0' && p <= '9') || p == '-' || p == '.') b--;
            else break;
        }
        int e = c;
        while (e < OSD_COLS) {
            uint8_t p = g_osd[row][e];
            if ((p >= '0' && p <= '9') || p == '-' || p == '.') e++;
            else break;
        }
        int n = e - b;
        if (n > 0 && n < 19) {
            char t[20];
            memcpy(t, &g_osd[row][b], (size_t)n);
            t[n] = 0;
            char *end;
            float v = strtof(t, &end);
            if (end != t) {
                int d = (b + e) / 2 - col;
                if (d < 0) d = -d;
                if (d < best) {
                    best = d;
                    bestv = v;
                    found = 1;
                }
            }
        }
        c = e;
    }
    if (found) *out = bestv;
    return found;
}

/* A value beside its unit: the OSD puts the speed after the unit ("km/h 35") and the vario
 * before it ("1.2 m/s"), so try both sides and then the rows above and below (the stock GPS speed
 * element has the icon and unit on one row and the value on the next). */
static int number_near(int row, int unit, float *out) {
    if (number_before(row, unit, out)) return 1;
    if (row + 1 < OSD_ROWS && number_row_near(row + 1, unit, out)) return 1;
    if (row > 0 && number_row_near(row - 1, unit, out)) return 1;
    return number_after(row, unit + 1, out);
}

static int row_has(int row, int lo, int hi, int code) {
    if (lo < 0) lo = 0;
    if (hi > OSD_COLS) hi = OSD_COLS;
    for (int c = lo; c < hi; c++)
        if (g_osd[row][c] == code) return 1;
    return 0;
}

static int arrow_in_row(int row, int upto) {
    for (int c = 0; c < upto && c < OSD_COLS; c++) {
        if (g_osd[row][c] == OSD_VARIO_UP) return 1;
        if (g_osd[row][c] == OSD_VARIO_DOWN) return -1;
    }
    return 0;
}

static int arrow_col(int row, int upto) {
    for (int c = 0; c < upto && c < OSD_COLS; c++)
        if (g_osd[row][c] == OSD_VARIO_UP || g_osd[row][c] == OSD_VARIO_DOWN) return c;
    return -1;
}

static float unit_mps(uint8_t u) {
    switch (u) {
    case OSD_KPH: return 1.f / 3.6f;
    case OSD_MPH: return 0.44704f;
    case OSD_MPS: return 1.f;
    case OSD_FTPS: return 0.3048f;
    default: return 0.f;
    }
}

/* g_osd_mu held: read the three values out of the canvas we just updated. */
static void osd_parse(void) {
    uint64_t now = now_us();

    int have_pitch = 0;
    float pitch = 0.f;
    for (int row = 0; row < OSD_ROWS && !have_pitch; row++)
        for (int col = 0; col + 1 < OSD_COLS; col++) {
            if (g_osd[row][col] != OSD_PITCH_LABEL) continue;
            if (number_after(row, col + 1, &pitch) && pitch >= -90.f && pitch <= 90.f) {
                have_pitch = 1;
                break;
            }
        }
    if (have_pitch) {
        g_data.pitch = pitch;
        g_data.pitch_us = now;
    }

    /* First the rows that identify themselves: a speed label or a km/h or mph unit is speed; a
     * vario arrow is vertical speed. Then any unmarked m/s or ft/s: the first is the speed, the
     * next the vario (a layout that shows both in the same unit without arrows). */
    int have_speed = 0, have_vario = 0;
    for (int row = 0; row < OSD_ROWS; row++) {
        int speed_label = row_has(row, 0, OSD_COLS, OSD_SPEED_LABEL);
        for (int col = 1; col < OSD_COLS; col++) {
            uint8_t u = g_osd[row][col];
            float mul = unit_mps(u);
            if (!mul) continue;
            int kph = (u == OSD_KPH), mph = (u == OSD_MPH);
            int arrow = arrow_in_row(row, col);
            float v;
            if (kph || mph || speed_label) {
                if (!have_speed && number_near(row, col, &v) && v >= 0.f && v < 150.f) {
                    g_data.speed = v * mul;
                    g_data.speed_us = now;
                    have_speed = 1;
                }
            } else if (arrow) {
                int a = arrow_col(row, col);
                int got = a >= 0 && number_between(row, a + 1, col, &v);
                if (!got) got = number_near(row, col, &v);
                if (a >= 0 && !have_vario && got) {
                    v = fabsf(v);
                    if (arrow < 0) v = -v;
                    if (v > -50.f && v < 50.f) {
                        g_data.vario = v * mul;
                        g_data.vario_us = now;
                        have_vario = 1;
                    }
                }
            }
        }
    }
    for (int row = 0; row < OSD_ROWS; row++) {
        for (int col = 1; col < OSD_COLS; col++) {
            uint8_t u = g_osd[row][col];
            if (u != OSD_MPS && u != OSD_FTPS) continue;
            if (row_has(row, 0, OSD_COLS, OSD_SPEED_LABEL) || arrow_in_row(row, OSD_COLS)) continue;
            float mul = unit_mps(u);
            float v;
            if (!number_near(row, col, &v)) continue;
            if (!have_speed && v >= 0.f && v < 150.f) {
                g_data.speed = v * mul;
                g_data.speed_us = now;
                have_speed = 1;
            } else if (!have_vario && v > -50.f && v < 50.f) {
                g_data.vario = v * mul;
                g_data.vario_us = now;
                have_vario = 1;
            }
        }
    }
}

static void osd_feed(duss_ev *ev) {
    if (!ev || ev->len < 4) return;
    const uint8_t *d = ev->data;
    pthread_mutex_lock(&g_osd_mu);
    if (d[0] == OSD_CMD_CLEAR) {
        /* The FC clears the canvas a few times a second and repaints it: the cells go, the last
         * values stay until the stale watchdog in data_latest. */
        memset(g_osd, ' ', sizeof g_osd);
    } else if (d[0] == OSD_CMD_WRITE) {
        int row = d[1], col = d[2];
        if (row < OSD_ROWS) {
            for (uint32_t i = 4; i < ev->len; i++) {
                int c = col + (int)(i - 4);
                if (c >= 0 && c < OSD_COLS) g_osd[row][c] = d[i];
            }
        }
        osd_parse();
    }
    g_osd_us = now_us();
    __atomic_add_fetch(&g_osd_count, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_osd_mu);
}

/* Exported, and named after DJI's function: preloaded before libapp_util.so, this definition wins
 * in its PLT, so every display-port message lands here first. */
__attribute__((visibility("default")))
int tg_dp_process(void *client, duss_ev *ev, void *user) __asm__(DP_SYM);

__attribute__((visibility("default")))
int tg_dp_process(void *client, duss_ev *ev, void *user) {
    osd_feed(ev);
    dp_fn real = __atomic_load_n(&g_real_dp, __ATOMIC_RELAXED);
    if (!real) {
        real = (dp_fn)dlsym(RTLD_NEXT, DP_SYM);
        __atomic_store_n(&g_real_dp, real, __ATOMIC_RELAXED);
    }
    return real ? real(client, ev, user) : 0;
}

static int data_latest(float *speed, float *vario, float *pitch, uint64_t *osd_us, uint32_t *count) {
    uint64_t now = now_us();
    pthread_mutex_lock(&g_osd_mu);
    int ok = g_data.speed_us && g_data.vario_us && now - g_data.speed_us < STALE_US &&
             now - g_data.vario_us < STALE_US;
    if (ok) {
        *speed = g_data.speed;
        *vario = g_data.vario;
    }
    *pitch = (g_data.pitch_us && now - g_data.pitch_us < STALE_US) ? g_data.pitch : 0.f;
    *osd_us = g_osd_us;
    *count = g_osd_count;
    pthread_mutex_unlock(&g_osd_mu);
    return ok;
}

/* ---- rendering ------------------------------------------------------------- */

/* Where the vector sits: the flight-path angle above the horizon, less the aircraft's pitch and
 * the camera's uptilt, is its angle above the camera axis. A rectilinear lens puts it at
 * tan(angle) / tan(vfov/2) of the half-height from the centre. The vector is caged laterally. */
static void render(uint32_t *px, float speed, float vario, float pitch_deg, int cam, int angle, int opacity) {
    canvas c = { px, CARD_W, CARD_H };
    memset(px, 0, (size_t)CARD_W * (size_t)CARD_H * 4u);
    g_alpha = (float)(opacity < 10 ? 10 : opacity > 100 ? 100 : opacity) / 100.f;
    if (!(speed >= 1.f) || !isfinite(speed) || !isfinite(vario)) return;

    float gamma = atan2f(vario, speed);
    float beta = gamma - pitch_deg * RAD - (float)angle * RAD;
    float vhalf = CAMERAS[cam].v * 0.5f * RAD;
    float t = tanf(beta) / tanf(vhalf);
    if (!isfinite(t) || fabsf(t) > 1.f) return;    /* outside the camera's vertical field */

    const float r = 13.f, tick = 9.f, th = 2.5f;
    float cx = (float)CARD_W * 0.5f;
    float cy = (float)CARD_H * 0.5f - t * (float)CARD_H * 0.5f;
    const float edge = r + tick + 2.f;
    if (cy < edge) cy = edge;
    if (cy > (float)CARD_H - edge) cy = (float)CARD_H - edge;

    circle(&c, cx, cy, r, th);
    stroke(&c, cx - r - tick, cy, cx - r, cy, th);     /* left wing */
    stroke(&c, cx + r, cy, cx + r + tick, cy, th);     /* right wing */
    stroke(&c, cx, cy + r, cx, cy + r + tick, th);     /* tail */
}

/* ---- the overlay card: the UI thread's half --------------------------------- */

typedef struct {
    volatile int busy;
    uint32_t *px;
} job;

static job g_job[2];
static uint32_t *g_buf[2];
static struct {
    tg_overlay *card;             /* UI thread only */
} g_ovs;

static void apply_frame(void *arg) {
    job *j = arg;
    if (!g_ovs.card) g_ovs.card = D->overlay_open(CARD_X, CARD_Y, CARD_W, CARD_H);
    if (g_ovs.card) D->overlay_draw(g_ovs.card, j->px, CARD_W * 4);
    __atomic_store_n(&j->busy, 0, __ATOMIC_RELEASE);
}

static void apply_close(void *arg) {
    (void)arg;
    if (g_ovs.card) {
        D->overlay_close(g_ovs.card);
        g_ovs.card = NULL;
    }
}

static job *free_job(void) {
    for (int i = 0; i < 2; i++)
        if (!__atomic_load_n(&g_job[i].busy, __ATOMIC_ACQUIRE)) return &g_job[i];
    return NULL;
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static long long now_ms(void) { return (long long)(now_us() / 1000u); }

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

/* Follow the OSD Fonts colour (green or DJI's white), as the pitch ladder does. */
static void colour_poll(void) {
    static uint64_t next;
    uint64_t t = now_us();
    if (t < next) return;
    next = t + 500000u;
    char color[16] = "green";
    if (H && H->cfg_get("osd_fonts", "color", color, sizeof color) < 0)
        snprintf(color, sizeof color, "green");
    int green = !strcmp(color, "green");
    HUD.r = green ? 0.22f : 1.f;
    HUD.g = 1.f;
    HUD.b = green ? 0.48f : 1.f;
}

/* ---- the worker ------------------------------------------------------------ */

static void *worker(void *arg) {
    (void)arg;
    long long next_frame = 0;
    uint64_t last_debug = 0;

    status_set(FPV_WAITING);
    while (!__atomic_load_n(&g_stop, __ATOMIC_RELAXED)) {
        colour_poll();
        long long t = now_ms();
        if (t < next_frame) {
            sleep_ms(5);
            continue;
        }
        next_frame = t + FRAME_MS;

        float speed = 0.f, vario = 0.f, pitch = 0.f;
        uint64_t osd_at = 0;
        uint32_t count = 0;
        int ok = data_latest(&speed, &vario, &pitch, &osd_at, &count);
        int cam = __atomic_load_n(&g_cam, __ATOMIC_RELAXED);
        int angle = __atomic_load_n(&g_angle, __ATOMIC_RELAXED);
        int opacity = __atomic_load_n(&g_opacity, __ATOMIC_RELAXED);
        if (__atomic_load_n(&g_flip_pitch, __ATOMIC_RELAXED)) pitch = -pitch;
        if (cam < 0 || cam >= NCAM) cam = 0;

        job *j = free_job();
        if (j) {
            if (ok) render(j->px, speed, vario, pitch, cam, angle, opacity);
            else memset(j->px, 0, (size_t)CARD_W * (size_t)CARD_H * 4u);
            __atomic_store_n(&j->busy, 1, __ATOMIC_RELEASE);
            if (D->ui_post(apply_frame, j) < 0) __atomic_store_n(&j->busy, 0, __ATOMIC_RELEASE);
        }
        status_set(!ok ? FPV_WAITING : speed < 1.f ? FPV_HOVER : FPV_ACTIVE);

        if (t - (long long)last_debug >= 1000) {
            last_debug = (uint64_t)t;
            if (ok) {
                float gamma = atan2f(vario, speed) / RAD;
                float beta = atan2f(vario, speed) / RAD - pitch - (float)angle;
                TG_LOG(H, TG_DEBUG, "flight path: speed %.2f m/s vario %+.2f m/s pitch %+.1f camera %s tilt %d: gamma %+.1f beta %+.1f (%u OSD messages)",
                       (double)speed, (double)vario, (double)pitch, CAMERAS[cam].name, angle, (double)gamma, (double)beta, count);
            } else {
                TG_LOG(H, TG_DEBUG, "waiting for OSD speed and vertical speed (%u messages, osd %llu us ago)", count,
                       (unsigned long long)(now_us() - osd_at));
            }
        }
    }

    for (int i = 0; i < 100 && D->ui_post(apply_close, NULL) < 0; i++) sleep_ms(20);
    status_set(FPV_OFF);
    return NULL;
}

/* ---- settings and start/stop ----------------------------------------------- */

static void read_config(void) {
    char v[48];
    int on = H->cfg_get(NULL, "enabled", v, sizeof v) <= 0 || v[0] == '1';
    char cam[32] = "O4";
    if (H->cfg_get(NULL, "camera", cam, sizeof cam) <= 0) snprintf(cam, sizeof cam, "O4");
    int ci = 0;
    for (int i = 0; i < NCAM; i++)
        if (!strcmp(cam, CAMERAS[i].name)) ci = i;
    int angle = 0;
    if (H->cfg_get(NULL, "angle", v, sizeof v) > 0) angle = atoi(v);
    if (angle < -30) angle = -30;
    if (angle > 60) angle = 60;
    int opacity = 80;
    if (H->cfg_get(NULL, "opacity", v, sizeof v) > 0) opacity = atoi(v);
    if (opacity < 10) opacity = 10;
    if (opacity > 100) opacity = 100;
    int flip = H->cfg_get(NULL, "flip_pitch", v, sizeof v) > 0 && v[0] == '1';
    __atomic_store_n(&g_enabled, on, __ATOMIC_RELAXED);
    __atomic_store_n(&g_cam, ci, __ATOMIC_RELAXED);
    __atomic_store_n(&g_angle, angle, __ATOMIC_RELAXED);
    __atomic_store_n(&g_opacity, opacity, __ATOMIC_RELAXED);
    __atomic_store_n(&g_flip_pitch, flip, __ATOMIC_RELAXED);
}

static int start_worker(void) {
    if (!D) return -1;
    if (!g_buf[0]) {
        const size_t bytes = (size_t)CARD_W * (size_t)CARD_H * 4u;
        for (int i = 0; i < 2; i++) {
            g_buf[i] = malloc(bytes);
            if (!g_buf[i]) {
                for (int k = 0; k < 2; k++) {
                    free(g_buf[k]);
                    g_buf[k] = NULL;
                    g_job[k].px = NULL;
                }
                TG_LOG(H, TG_ERROR, "no memory for a %dx%d picture", CARD_W, CARD_H);
                return -1;
            }
            g_job[i].px = g_buf[i];
            __atomic_store_n(&g_job[i].busy, 0, __ATOMIC_RELEASE);
        }
    }
    __atomic_store_n(&g_stop, 0, __ATOMIC_RELEASE);
    if (pthread_create(&g_thread, NULL, worker, NULL) != 0) {
        TG_LOG(H, TG_ERROR, "cannot start the flight-path thread");
        return -1;
    }
    g_running = 1;
    return 0;
}

static void stop_worker(void) {
    if (!g_running) return;
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    pthread_join(g_thread, NULL);
    g_running = 0;
}

__attribute__((visibility("default"))) void tg_mod_changed(int what) {
    if (what != TG_CHANGED_CONFIG) return;
    read_config();
    pthread_mutex_lock(&g_mu);
    if (__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) {
        if (!g_running) start_worker();
    } else {
        stop_worker();
    }
    pthread_mutex_unlock(&g_mu);
    if (!__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) status_set(D ? FPV_OFF : FPV_NO_DISPLAY);
}

__attribute__((visibility("default"))) int tg_mod_init(const tg_host *host) {
    H = host;
    char run[400];
    if (H->path(TG_PATH_KIND_RUN, NULL, run, sizeof run) > 0)
        snprintf(g_status_path, sizeof g_status_path, "%s/" TG_HOME_STATUS, run);
    read_config();
    D = H->service_get(TG_SERVICE_DISPLAY, TG_DISPLAY_VERSION);
    if (!D) {
        TG_LOG(H, TG_WARN, "no display service version %d (core.display 1.2.0); nothing can be drawn", TG_DISPLAY_VERSION);
        status_set(FPV_NO_DISPLAY);
        return 0;
    }
    if (!__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) {
        status_set(FPV_OFF);
        return 0;
    }
    pthread_mutex_lock(&g_mu);
    int rc = start_worker();
    pthread_mutex_unlock(&g_mu);
    if (rc < 0) return -1;
    TG_LOG(H, TG_INFO, "ready: flight path vector, %s camera (%.1f x %.1f deg), %dx%d strip at %d,%d",
           CAMERAS[__atomic_load_n(&g_cam, __ATOMIC_RELAXED)].name,
           (double)CAMERAS[__atomic_load_n(&g_cam, __ATOMIC_RELAXED)].h,
           (double)CAMERAS[__atomic_load_n(&g_cam, __ATOMIC_RELAXED)].v,
           CARD_W, CARD_H, CARD_X, CARD_Y);
    return 0;
}
