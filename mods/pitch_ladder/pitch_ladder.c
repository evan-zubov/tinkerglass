/*
 * pitch_ladder — a pitch ladder in the goggles' picture, referenced to the aircraft.
 *
 * The attitude comes from the aircraft, not from the head. On an O4 Air Unit flown by a
 * Betaflight/INAV controller the goggles receive no aircraft attitude from DJI (no gimbal push, no
 * flight-controller messages: verified on the bus), but the flight controller prints its exact
 * pitch and roll into the OSD it sends to the goggles, next to its horizon rulers. This mod is
 * preloaded into dji_glasses (the process that receives those OSD messages), interposes
 * DisplayPortProcess, keeps a copy of the canvas and reads the two numbers out of it; DJI's own
 * handler then draws the OSD as before. Nothing is sent on the bus and the head IMU is not touched,
 * so DJI's head tracking keeps working.
 *
 * Head mode keeps the original source, the goggles' own IMU from the hub (TG_HUB_TOPIC_IMU,
 * 100 Hz), for aircraft whose OSD has no such readout. The renderer is the same either way: pitch
 * moves the horizon up or down, roll turns it the other way, so it is level with the world. Yaw is
 * ignored.
 *
 * The ladder is rendered in a worker thread into a premultiplied BGRA frame and copied into a
 * core.display overlay card (display service version 3) from the UI thread; core.display hides
 * the card while DJI's menus, panels or an app's own picture take the screen. The card is the
 * picture only: the buttons stay DJI's.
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
#include "tg_hub.h"
#include "tg_status.h"
#include "tg_pitch_ladder_contract.h"

TG_MOD("pitch_ladder");

#define CARD_W TG_PITCH_LADDER_OVERLAY_W
#define CARD_H TG_PITCH_LADDER_OVERLAY_H
#define CARD_X ((TG_SCREEN_W - CARD_W) / 2)
#define CARD_Y ((TG_SCREEN_H - CARD_H) / 2)
#define FRAME_MS TG_PITCH_LADDER_FRAME_MS
#define SMOOTH_MS TG_PITCH_LADDER_SMOOTH_MS
#define STALE_US ((uint64_t)TG_PITCH_LADDER_STALE_MS * 1000u)
#define OSD_STALE_US 3000000u                /* no OSD message for this long: no attitude */
#define RETRY_MS TG_PITCH_LADDER_HUB_RETRY_MS

static const tg_host *H;
static const tg_display_api *D;
static char g_status_path[512];

/* Where the attitude comes from. AIRCRAFT: the flight controller's OSD readout, the only aircraft
 * attitude that reaches the goggles on an air unit driven by a Betaflight/INAV controller. HEAD:
 * the goggles' own IMU (no aircraft data at all). */
enum { SRC_AIRCRAFT, SRC_HEAD };

/* The settings, written by tg_mod_changed (the loader's watcher thread), read by the worker. */
static int g_enabled = 1, g_span = 30, g_width = 50, g_opacity = 70, g_gauges = 1, g_labels = 1, g_source = SRC_AIRCRAFT;
static int g_flip_pitch = 0, g_flip_roll = 0;
static int g_worker_source = SRC_AIRCRAFT;

/* Start and stop are ordered by this mutex: tg_mod_changed is the only writer. */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thread;
static int g_running;
static volatile int g_stop;

/* ---- status file (Home and the mod's page) --------------------------------- */

enum {
    LADDER_OFF, LADDER_NO_HUB, LADDER_WAITING, LADDER_BUSY,
    LADDER_ACTIVE_AIRCRAFT, LADDER_ACTIVE_HEAD, LADDER_NO_DISPLAY
};
static const struct {
    const char *tone, *value, *detail;
} STATUS_LINES[] = {
    [LADDER_OFF] = { "grey", "Off", "Switch it on in Mods" },
    [LADDER_NO_HUB] = { "amber", "No hub", "Waiting for the hub" },
    [LADDER_WAITING] = { "amber", "Waiting", "Waiting for the OSD" },
    [LADDER_BUSY] = { "amber", "Head busy", "DJI is using the head tracker" },
    [LADDER_ACTIVE_AIRCRAFT] = { "green", "On", "Aircraft attitude" },
    [LADDER_ACTIVE_HEAD] = { "green", "On", "Head-referenced horizon" },
    [LADDER_NO_DISPLAY] = { "amber", "No overlay", "core.display 1.2.0 is not loaded" },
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

static const ink SHADOW = { 0, 0, 0, 0.42f };
static const ink HUD = { 0.22f, 1.f, 0.48f, 0.90f };   /* the green of a HUD ladder */
static float g_alpha = 1.f;                            /* the Opacity setting, 0..1 */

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
        if (xb >= c->w) xb = c->w - 1;
        if (yb >= c->h) yb = c->h - 1;
        for (int y = ya; y <= yb; y++)
            for (int x = xa; x <= xb; x++) {
                float qx = (float)x + 0.5f - x0, qy = (float)y + 0.5f - y0;
                float cov = r + 0.5f - sqrtf(qx * qx + qy * qy);
                if (cov > 0.f) plot(c, x, y, in, cov);
            }
        return;
    }
    int along_x = fabsf(dx) >= fabsf(dy);
    int a = (int)floorf((along_x ? fminf(x0, x1) : fminf(y0, y1)) - r - 1.f);
    int b = (int)ceilf((along_x ? fmaxf(x0, x1) : fmaxf(y0, y1)) + r + 1.f);
    int lo = 0, hi = (along_x ? c->w : c->h) - 1;
    if (a < lo) a = lo;
    if (b > hi) b = hi;
    for (int i = a; i <= b; i++) {
        float u = (float)i + 0.5f;
        float v = along_x ? y0 + (u - x0) / dx * dy : x0 + (u - y0) / dy * dx;
        int va = (int)floorf(v - r - 1.f), vb = (int)ceilf(v + r + 1.f);
        int vlo = 0, vhi = (along_x ? c->h : c->w) - 1;
        if (va < vlo) va = vlo;
        if (vb > vhi) vb = vhi;
        for (int k = va; k <= vb; k++) {
            float w = (float)k + 0.5f;
            float px = along_x ? u : w, py = along_x ? w : u;
            float t = ((px - x0) * dx + (py - y0) * dy) / len2;
            if (t < 0.f) t = 0.f;
            else if (t > 1.f) t = 1.f;
            float qx = px - (x0 + t * dx), qy = py - (y0 + t * dy);
            float cov = r + 0.5f - sqrtf(qx * qx + qy * qy);
            if (cov > 0.f) plot(c, along_x ? i : k, along_x ? k : i, in, cov);
        }
    }
}

static void stroke(canvas *c, float x0, float y0, float x1, float y1, float th) {
    segment(c, x0, y0, x1, y1, th + 1.8f, &SHADOW);
    segment(c, x0, y0, x1, y1, th, &HUD);
}

/* The ladder's own coordinates: x along a rung, y down it, rotated by the roll. */
typedef struct {
    float cx, cy, sin, cos;
} frame;

static void project(const frame *f, float lx, float ly, float *x, float *y) {
    *x = f->cx + lx * f->cos - ly * f->sin;
    *y = f->cy + lx * f->sin + ly * f->cos;
}

static void rung(canvas *c, const frame *f, float lx0, float lx1, float ly, float th) {
    float x0, y0, x1, y1;
    project(f, lx0, ly, &x0, &y0);
    project(f, lx1, ly, &x1, &y1);
    stroke(c, x0, y0, x1, y1, th);
}

/* Below the horizon a HUD dashes its rungs. The pattern is anchored at the inner end (the
 * centre line) and runs outwards, so the two halves of a rung mirror each other. */
static void rung_dashed(canvas *c, const frame *f, float inner, float outer, float ly, float th) {
    const float dash = 40.f, step = 62.f;
    float dir = outer > inner ? 1.f : -1.f;
    float span = fabsf(outer - inner);
    for (float s = 0.f; s < span; s += step) {
        float a = inner + dir * s;
        float b = a + dir * dash;
        if (dir > 0.f ? b > outer : b < outer) b = outer;
        rung(c, f, a, b, ly, th);
    }
}

/* Seven-segment digits, turned with the ladder: a picture, not a font asset. */
#define SEG_A (1u << 0)
#define SEG_B (1u << 1)
#define SEG_C (1u << 2)
#define SEG_D (1u << 3)
#define SEG_E (1u << 4)
#define SEG_F (1u << 5)
#define SEG_G (1u << 6)
static const unsigned char DIGIT[10] = {
    SEG_A | SEG_B | SEG_C | SEG_D | SEG_E | SEG_F,             /* 0 */
    SEG_B | SEG_C,                                             /* 1 */
    SEG_A | SEG_B | SEG_G | SEG_E | SEG_D,                     /* 2 */
    SEG_A | SEG_B | SEG_G | SEG_C | SEG_D,                     /* 3 */
    SEG_F | SEG_G | SEG_B | SEG_C,                             /* 4 */
    SEG_A | SEG_F | SEG_G | SEG_C | SEG_D,                     /* 5 */
    SEG_A | SEG_F | SEG_G | SEG_E | SEG_C | SEG_D,             /* 6 */
    SEG_A | SEG_B | SEG_C,                                     /* 7 */
    SEG_A | SEG_B | SEG_C | SEG_D | SEG_E | SEG_F | SEG_G,     /* 8 */
    SEG_A | SEG_B | SEG_C | SEG_D | SEG_F | SEG_G,             /* 9 */
};
static const float SEG[7][4] = {
    { 0.18f, 0.00f, 0.82f, 0.00f },     /* a */
    { 1.00f, 0.08f, 1.00f, 0.44f },     /* b */
    { 1.00f, 0.56f, 1.00f, 0.92f },     /* c */
    { 0.18f, 1.00f, 0.82f, 1.00f },     /* d */
    { 0.00f, 0.56f, 0.00f, 0.92f },     /* e */
    { 0.00f, 0.08f, 0.00f, 0.44f },     /* f */
    { 0.18f, 0.50f, 0.82f, 0.50f },     /* g */
};

static void glyph(canvas *c, const frame *f, char ch, float x, float y, float gw, float gh) {
    if (ch == '-') {
        float a, b, u, v;
        project(f, x + 0.12f * gw, y + 0.50f * gh, &a, &b);
        project(f, x + 0.88f * gw, y + 0.50f * gh, &u, &v);
        stroke(c, a, b, u, v, 2.5f);
        return;
    }
    if (ch == '%') {                       /* a slash and two dots, in the same stroke */
        float a, b, u, v;
        project(f, x + 0.78f * gw, y + 0.10f * gh, &a, &b);
        project(f, x + 0.22f * gw, y + 0.90f * gh, &u, &v);
        stroke(c, a, b, u, v, 2.2f);
        project(f, x + 0.28f * gw, y + 0.24f * gh, &a, &b);
        segment(c, a, b, a, b, 4.4f, &HUD);
        project(f, x + 0.72f * gw, y + 0.76f * gh, &a, &b);
        segment(c, a, b, a, b, 4.4f, &HUD);
        return;
    }
    if (ch < '0' || ch > '9') return;
    unsigned char m = DIGIT[ch - '0'];
    for (int s = 0; s < 7; s++) {
        if (!(m & (1u << s))) continue;
        float a, b, u, v;
        project(f, x + SEG[s][0] * gw, y + SEG[s][1] * gh, &a, &b);
        project(f, x + SEG[s][2] * gw, y + SEG[s][3] * gh, &u, &v);
        stroke(c, a, b, u, v, 2.5f);
    }
}

/* One label, centred at (lx, ly) in ladder coordinates. */
static void label(canvas *c, const frame *f, const char *text, float lx, float ly, float gw, float gh) {
    int n = (int)strlen(text);
    float adv = gw * 1.30f;
    float w = (float)n * gw + (float)(n - 1) * (adv - gw);
    float x = lx - w * 0.5f, y = ly - gh * 0.5f;
    for (; *text; text++, x += adv) glyph(c, f, *text, x, y, gw, gh);
}

/* A vertical bar gauge, as on the reference HUD: an outline, quarter ticks and a fill from the
 * bottom, with the percentage just above it. */
static void gauge(canvas *c, float x, float y0, float y1, int pct) {
    const float w = 11.f, th = 2.5f;
    frame id = { 0.f, 0.f, 0.f, 1.f };     /* screen-aligned text */
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    stroke(c, x - w * 0.5f, y0, x + w * 0.5f, y0, th);
    stroke(c, x - w * 0.5f, y1, x + w * 0.5f, y1, th);
    stroke(c, x - w * 0.5f, y0, x - w * 0.5f, y1, th);
    stroke(c, x + w * 0.5f, y0, x + w * 0.5f, y1, th);
    for (int i = 1; i < 4; i++) {
        float y = y1 - (y1 - y0) * (float)i * 0.25f;
        stroke(c, x - w * 0.5f - 5.f, y, x - w * 0.5f, y, 2.f);
        stroke(c, x + w * 0.5f, y, x + w * 0.5f + 5.f, y, 2.f);
    }
    if (pct > 0) {
        float top = y1 - (y1 - y0) * (float)pct / 100.f;
        for (float y = top; y < y1 - 1.f; y += 1.f)
            segment(c, x - w * 0.5f + 1.8f, y, x + w * 0.5f - 1.8f, y, 1.f, &HUD);
    }
    char text[8];
    snprintf(text, sizeof text, "%d%%", pct);
    label(c, &id, text, x, y0 - 19.f, 13.f, 22.f);
}

/* HUD style: thin green lines, rungs that reach towards the edges with a small tick at their
 * inner end pointing at the horizon, small numbers just outside the outer ends, and the fixed
 * waterline symbol (a circle on a line, with a tick above it) in the middle. */
static void render(uint32_t *px, float pitch, float roll, int span, int width, int opacity, int labels,
                   int gauges, int batt, int thr) {
    canvas c = { px, CARD_W, CARD_H };
    memset(px, 0, (size_t)CARD_W * (size_t)CARD_H * 4u);
    g_alpha = (float)(opacity < 10 ? 10 : opacity > 100 ? 100 : opacity) / 100.f;

    const float k = (float)CARD_H * 0.5f / (float)(span > 0 ? span : 30);
    const float rad = -roll * 0.01745329252f;
    frame f = { (float)CARD_W * 0.5f, (float)CARD_H * 0.5f, sinf(rad), cosf(rad) };
    const float half_w = (float)CARD_W * 0.5f;
    const float half_h = (float)CARD_H * 0.5f;
    const float gw = 13.f, gh = 22.f;          /* small HUD digits */
    const float gap = 62.f;                    /* the 0 line's hole around the W symbol */
    const float rung_gap = gap * 2.f;          /* the rungs leave twice that space */
    const float widest = half_w - 56.f;        /* room for the numbers outside */
    float len = widest * (float)(width < 10 ? 10 : width > 100 ? 100 : width) / 100.f;
    if (len < rung_gap + 40.f) len = rung_gap + 40.f;
    const float tick = 15.f;                   /* the claw at each rung's inner end */
    const float th = 2.5f;

    /* the labelled rungs only: every 10 degrees */
    int p0 = (int)ceilf((pitch - (float)span) / 10.f) * 10;
    int p1 = (int)floorf((pitch + (float)span) / 10.f) * 10;
    for (int p = p0; p <= p1; p += 10) {
        if (p == 0) continue;
        float ly = (pitch - (float)p) * k;
        if (fabsf(ly) > half_h - 8.f) continue;
        if (p < 0) {
            rung_dashed(&c, &f, -rung_gap, -len, ly, th);
            rung_dashed(&c, &f, rung_gap, len, ly, th);
        } else {
            rung(&c, &f, -len, -rung_gap, ly, th);
            rung(&c, &f, rung_gap, len, ly, th);
        }
        /* the claw points at the horizon: down for rungs above it, up for those below */
        float d = p > 0 ? tick : -tick;
        float ax, ay, bx, by;
        project(&f, -rung_gap, ly, &ax, &ay);
        project(&f, -rung_gap, ly + d, &bx, &by);
        stroke(&c, ax, ay, bx, by, th);
        project(&f, rung_gap, ly, &ax, &ay);
        project(&f, rung_gap, ly + d, &bx, &by);
        stroke(&c, ax, ay, bx, by, th);
        if (labels) {
            char text[8];
            snprintf(text, sizeof text, "%d", p);
            float tw = (float)strlen(text) * gw + (float)((int)strlen(text) - 1) * (gw * 0.30f);
            float at = len + 10.f + tw * 0.5f;
            /* on the far side from the horizon, as on a HUD */
            float ty = p > 0 ? ly - gh * 0.5f - 6.f : ly + gh * 0.5f + 6.f;
            label(&c, &f, text, at, ty, gw, gh);
            label(&c, &f, text, -at, ty, gw, gh);
        }
    }

    /* the horizon itself, broken around the waterline symbol like the rungs */
    rung(&c, &f, -len, -gap, 0.f, 2.8f);
    rung(&c, &f, gap, len, 0.f, 2.8f);

    /* the fixed flight-path symbol: a line with a W-shaped wiggle in it, as on the HUD */
    float cx = half_w, cy = half_h;
    const float w = 12.f, dip = 10.f, tail = 23.f;
    float pts[7][2] = {
        { cx - tail, cy }, { cx - w, cy }, { cx - w * 0.5f, cy + dip }, { cx, cy },
        { cx + w * 0.5f, cy + dip }, { cx + w, cy }, { cx + tail, cy }
    };
    for (int i = 1; i < 7; i++)
        stroke(&c, pts[i - 1][0], pts[i - 1][1], pts[i][0], pts[i][1], th);

    /* battery on the left, throttle on the right */
    if (gauges) {
        const float gx = 58.f, gy0 = 190.f, gy1 = 470.f;
        gauge(&c, gx, gy0, gy1, batt);
        gauge(&c, (float)CARD_W - gx, gy0, gy1, thr);
    }
}

/* ---- the overlay card: the UI thread's half --------------------------------- */

/* Two frames: the UI may still copy the older one while the worker renders the next. */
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

/* ---- the aircraft: the flight controller's OSD readout ---------------------- */

/* The message as dji_glasses' client receives it: 0x14 bytes of header, then the payload. */
typedef struct __attribute__((packed)) {
    uint32_t msg_id;
    uint16_t dst_machine, dst_host;
    uint16_t attrib, pad0;
    uint16_t seq, pad1;
    uint32_t len;
    uint8_t data[];
} duss_ev;

/* dji_glasses hands every display-port message (the FC's OSD canvas, command set 0x4e id 0x12) to
 * DisplayPortProcess. This library is preloaded before libapp_util.so, so this definition wins in
 * its PLT: we keep a copy of the canvas on the side and let DJI's function draw it. The FC prints
 * its attitude into that canvas - a signed decimal for pitch and one for roll, each after a label
 * glyph - which is the only aircraft attitude that reaches the goggles on an air unit driven by a
 * Betaflight/INAV flight controller. */
#define OSD_ROWS 24
#define OSD_COLS 64
#define OSD_CMD_WRITE 3                /* [3][row][col][attribute][text...] */
#define OSD_CMD_CLEAR 2
#define OSD_PITCH_LABEL 0x15           /* the glyph the FC puts before the pitch value */
#define OSD_ROLL_LABEL 0x14            /* ... and before the roll value */
#define DP_SYM "DisplayPortProcess"
typedef int (*dp_fn)(void *, duss_ev *, void *);

static pthread_mutex_t g_osd_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_osd[OSD_ROWS][OSD_COLS];
static uint64_t g_osd_us;              /* the last canvas message (the OSD is alive) */
static uint32_t g_osd_count;
static struct {
    int valid;
    float pitch, roll;                 /* degrees, as the FC prints them */
    uint64_t t_us;
} g_att;
static int g_batt_pct;                 /* pack voltage -> 2.5..4.2 V -> 0..100 % */
static void *g_rc;                     /* DeviceRCgChannelValue (the sticks) */
#define BATT_EMPTY 2.5f
#define BATT_FULL 4.2f

/* The throttle stick, in percent, from the same RC channel object DJI's own stick gauge uses. */
static int rc_throttle(void) {
    if (!g_rc) return 0;
    int v = *(const int *)((const char *)g_rc + 0x30);   /* CH2 */
    return v < 0 ? 0 : v > 100 ? 100 : v;
}
static uint64_t g_att_missing_us;      /* when the readout was first missing (0: present) */
static dp_fn g_real_dp;

/* " 02.2" or "-10.1": the FC prints a signed decimal in five cells. */
static int osd_number(int row, int col, float *out) {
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

/* g_osd_mu held: pull the two values out of the canvas we just updated. */
static void osd_parse(void) {
    int have_pitch = 0, have_roll = 0;
    float p = 0.f, r = 0.f;
    for (int row = 0; row < OSD_ROWS; row++) {
        for (int col = 0; col + 1 < OSD_COLS; col++) {
            uint8_t ch = g_osd[row][col];
            if (ch == OSD_PITCH_LABEL && !have_pitch) {
                if (osd_number(row, col + 1, &p) && p >= -90.f && p <= 90.f) have_pitch = 1;
            } else if (ch == OSD_ROLL_LABEL && !have_roll) {
                if (osd_number(row, col + 1, &r) && r >= -180.f && r <= 180.f) have_roll = 1;
            }
        }
        if (have_pitch && have_roll) break;
    }
    /* the pack voltage: the number just before the 'V' unit glyph */
    for (int row = 0; row < OSD_ROWS; row++) {
        for (int col = 1; col < OSD_COLS; col++) {
            if (g_osd[row][col] != 0x06) continue;
            int e = col, b = col;
            while (b > 0) {
                uint8_t ch = g_osd[row][b - 1];
                if ((ch >= '0' && ch <= '9') || ch == '.') b--;
                else break;
            }
            char t[12];
            int n = e - b;
            if (n > 0 && n < (int)sizeof t) {
                memcpy(t, &g_osd[row][b], (size_t)n);
                t[n] = 0;
                float v = strtof(t, NULL);
                if (v >= 1.f && v <= 6.f) {
                    int pct = (int)((v - BATT_EMPTY) / (BATT_FULL - BATT_EMPTY) * 100.f + 0.5f);
                    g_batt_pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
                }
            }
        }
    }
    if (have_pitch && have_roll) {
        g_att.pitch = p;
        g_att.roll = r;
        g_att.t_us = now_us();
        g_att.valid = 1;
        g_att_missing_us = 0;
    } else if (g_att_missing_us) {
        if (now_us() - g_att_missing_us > 2000000u) g_att.valid = 0;
    } else {
        g_att_missing_us = now_us();   /* the OSD repaints empty the cells for a moment */
    }
}

static void osd_feed(duss_ev *ev) {
    if (!ev || ev->len < 4) return;
    const uint8_t *d = ev->data;
    pthread_mutex_lock(&g_osd_mu);
    if (d[0] == OSD_CMD_CLEAR) {
        /* The FC clears the whole canvas a few times a second and repaints it: the cells go,
         * the last pitch and roll stay (osd_parse starts the missing watchdog). */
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

/* The aircraft's pitch and roll in degrees, and when the OSD was last heard from. 0: no readout
 * has been seen yet. */
static int aircraft_latest(float *pitch, float *roll, uint64_t *t_us, uint64_t *osd_us, uint32_t *count) {
    pthread_mutex_lock(&g_osd_mu);
    int ok = g_att.valid;
    if (ok) {
        *pitch = g_att.pitch;
        *roll = g_att.roll;
        *t_us = g_att.t_us;
    }
    *osd_us = g_osd_us;
    *count = g_osd_count;
    pthread_mutex_unlock(&g_osd_mu);
    return ok;
}

/* ---- the worker: attitude source and renderer ------------------------------ */

static void *worker(void *arg) {
    (void)arg;
    int fd = -1, last_open = TG_HUB_OK, last_event = TG_HUB_OK, logged_full = 0;
    long long next_try = 0, next_frame = 0;
    uint64_t last_sample = 0;
    float pitch = 0.f, roll = 0.f;
    int have = 0, card_live = 0, seen_push = 0;
    uint64_t last_debug = 0, lost_since = 0;

    status_set(LADDER_WAITING);
    while (!__atomic_load_n(&g_stop, __ATOMIC_RELAXED)) {
        int src = __atomic_load_n(&g_source, __ATOMIC_RELAXED);
        uint64_t now = now_us();

        if (src != SRC_HEAD) {
            /* The aircraft is here: its OSD arrives in this very process (the interposer above),
             * so the hub is not used and DJI keeps its head tracking. */
            if (fd >= 0) {
                tg_hub_close(fd);
                fd = -1;
                have = 0;
                next_try = 0;
                last_open = TG_HUB_OK;
            }
            float p, r;
            uint64_t at, osd_at;
            uint32_t osd_n;
            if (aircraft_latest(&p, &r, &at, &osd_at, &osd_n) && now - osd_at < OSD_STALE_US) {
                if (__atomic_load_n(&g_flip_pitch, __ATOMIC_RELAXED)) p = -p;
                if (__atomic_load_n(&g_flip_roll, __ATOMIC_RELAXED)) r = -r;
                if (!seen_push) {
                    seen_push = 1;
                    TG_LOG(H, TG_INFO, "aircraft attitude: reading the flight controller's OSD");
                }
                if (!have || now - last_sample > 500000) {
                    pitch = p;
                    roll = r;
                    have = 1;
                } else {
                    float dt = (float)(now - last_sample) / 1000000.f;
                    float a = 1.f - expf(-dt * 1000.f / (float)SMOOTH_MS);
                    float d = r - roll;
                    while (d > 180.f) d -= 360.f;
                    while (d < -180.f) d += 360.f;
                    pitch += (p - pitch) * a;
                    roll += d * a;
                }
                last_sample = now;
                status_set(LADDER_ACTIVE_AIRCRAFT);
                if (now - last_debug >= 1000000) {
                    last_debug = now;
                    TG_LOG(H, TG_DEBUG, "aircraft attitude: pitch %+.1f roll %+.1f (OSD %+.1f/%+.1f, %u messages, batt %d%% thr %d%%)",
                           (double)pitch, (double)roll, (double)p, (double)r, osd_n,
                           __atomic_load_n(&g_batt_pct, __ATOMIC_RELAXED), rc_throttle());
                }
            } else {
                have = 0;
                status_set(LADDER_WAITING);
                sleep_ms(10);
            }
        } else {
            if (fd < 0) {
                long long t = now_ms();
                if (t >= next_try) {
                    int st = TG_HUB_OK;
                    fd = tg_hub_open("pitch_ladder", NULL, &st);
                    if (fd < 0) {
                        next_try = t + RETRY_MS;
                        if (st != last_open) {
                            TG_LOG(H, st == TG_HUB_E_NOHUB ? TG_DEBUG : TG_WARN, "hub: %s", tg_hub_strerror(st));
                            last_open = st;
                        }
                        status_set(LADDER_NO_HUB);
                    } else {
                        int r = tg_hub_subscribe(fd, TG_HUB_TOPIC_IMU);
                        if (r != TG_HUB_OK) {
                            TG_LOG(H, TG_WARN, "cannot subscribe to the head IMU: %s", tg_hub_strerror(r));
                            tg_hub_close(fd);
                            fd = -1;
                            next_try = t + RETRY_MS;
                            status_set(LADDER_NO_HUB);
                        } else {
                            TG_LOG(H, TG_INFO, "subscribed to the head IMU");
                            last_open = TG_HUB_OK;
                            last_event = TG_HUB_OK;
                            status_set(LADDER_WAITING);
                        }
                    }
                } else {
                    sleep_ms(20);
                }
            }

            tg_hub_msg m;
            int got = 0;
            if (fd >= 0) {
                got = tg_hub_recv(fd, &m, 10);
                if (got < 0) {
                    TG_LOG(H, TG_WARN, "hub connection lost");
                    tg_hub_close(fd);
                    fd = -1;
                    have = 0;
                    next_try = now_ms() + RETRY_MS;
                    status_set(LADDER_WAITING);
                }
            }

            if (got > 0 && m.hdr.type == TG_HUB_SAMPLE && m.hdr.topic == TG_HUB_TOPIC_IMU) {
                float yaw, p, r;
                tg_hub_imu_ypr(&m.u.imu, &yaw, &p, &r);
                if (!isfinite(p) || !isfinite(r)) continue;
                if (__atomic_load_n(&g_flip_roll, __ATOMIC_RELAXED)) r = -r;
                uint64_t t = now_us();
                float dt = have ? (float)(t - last_sample) / 1000000.f : 1.f;
                last_sample = t;
                if (!have || dt > 0.5f) {
                    pitch = p;
                    roll = r;
                    have = 1;
                } else {
                    float a = 1.f - expf(-dt * 1000.f / (float)SMOOTH_MS);
                    float d = r - roll;
                    while (d > 180.f) d -= 360.f;
                    while (d < -180.f) d += 360.f;
                    pitch += (p - pitch) * a;
                    roll += d * a;
                }
                status_set(LADDER_ACTIVE_HEAD);
            } else if (got > 0 && m.hdr.type == TG_HUB_EVENT && m.hdr.topic == TG_HUB_TOPIC_IMU) {
                if (m.hdr.status != last_event) {
                    TG_LOG(H, m.hdr.status == TG_HUB_E_UNAVAILABLE ? TG_INFO : TG_WARN, "head IMU: %s",
                           tg_hub_strerror(m.hdr.status));
                    last_event = m.hdr.status;
                }
                if (m.hdr.status == TG_HUB_E_UNAVAILABLE) status_set(LADDER_BUSY);
                else if (m.hdr.status == TG_HUB_E_FAILED) status_set(LADDER_WAITING);
                have = 0;
            }
        }

        long long t = now_ms();
        if (t < next_frame) continue;
        next_frame = t + FRAME_MS;

        if (have && now_us() - last_sample <= STALE_US) {
            lost_since = 0;
            job *j = free_job();
            if (j) {
                render(j->px, pitch, roll, __atomic_load_n(&g_span, __ATOMIC_RELAXED),
                       __atomic_load_n(&g_width, __ATOMIC_RELAXED), __atomic_load_n(&g_opacity, __ATOMIC_RELAXED),
                       __atomic_load_n(&g_labels, __ATOMIC_RELAXED),
                       __atomic_load_n(&g_gauges, __ATOMIC_RELAXED), __atomic_load_n(&g_batt_pct, __ATOMIC_RELAXED),
                       rc_throttle());
                __atomic_store_n(&j->busy, 1, __ATOMIC_RELEASE);
                if (D->ui_post(apply_frame, j) < 0) {
                    __atomic_store_n(&j->busy, 0, __ATOMIC_RELEASE);
                    if (!logged_full++) TG_LOG(H, TG_WARN, "the UI's queue is full; keeping the last frame");
                } else {
                    card_live = 1;
                }
            }
        } else if (card_live) {
            /* no attitude for a moment (e.g. an OSD repaint): keep the last frame, hide only
             * when it is really gone, so a brief gap does not blink the ladder */
            uint64_t tnow = now_us();
            if (!lost_since) lost_since = tnow;
            if (tnow - lost_since > 300000u && D->ui_post(apply_close, NULL) >= 0) card_live = 0;
        }
    }

    /* The card is the UI thread's: remove it there, after every draw that used it. */
    for (int i = 0; i < 100 && D->ui_post(apply_close, NULL) < 0; i++) sleep_ms(20);
    if (fd >= 0) tg_hub_close(fd);
    status_set(LADDER_OFF);
    return NULL;
}

/* ---- settings and start/stop ----------------------------------------------- */

static void read_config(void) {
    char v[48];
    int on = H->cfg_get(NULL, "enabled", v, sizeof v) > 0 && v[0] == '1';
    int span = 30;
    if (H->cfg_get(NULL, "span", v, sizeof v) > 0) {
        span = atoi(v);
        if (span < 10) span = 10;
        if (span > 40) span = 40;
    }
    int width = 50;
    if (H->cfg_get(NULL, "width", v, sizeof v) > 0) {
        width = atoi(v);
        if (width < 10) width = 10;
        if (width > 100) width = 100;
    }
    int opacity = 70;
    if (H->cfg_get(NULL, "opacity", v, sizeof v) > 0) {
        opacity = atoi(v);
        if (opacity < 10) opacity = 10;
        if (opacity > 100) opacity = 100;
    }
    int gauges = H->cfg_get(NULL, "gauges", v, sizeof v) <= 0 || v[0] == '1';
    int labels = H->cfg_get(NULL, "labels", v, sizeof v) <= 0 || v[0] == '1';
    int source = SRC_AIRCRAFT;
    if (H->cfg_get(NULL, "source", v, sizeof v) > 0 && !strcmp(v, "Head")) source = SRC_HEAD;
    int flip_pitch = H->cfg_get(NULL, "flip_pitch", v, sizeof v) > 0 && v[0] == '1';
    int flip_roll = H->cfg_get(NULL, "flip_roll", v, sizeof v) > 0 && v[0] == '1';
    __atomic_store_n(&g_enabled, on, __ATOMIC_RELAXED);
    __atomic_store_n(&g_span, span, __ATOMIC_RELAXED);
    __atomic_store_n(&g_width, width, __ATOMIC_RELAXED);
    __atomic_store_n(&g_opacity, opacity, __ATOMIC_RELAXED);
    __atomic_store_n(&g_gauges, gauges, __ATOMIC_RELAXED);
    __atomic_store_n(&g_labels, labels, __ATOMIC_RELAXED);
    __atomic_store_n(&g_source, source, __ATOMIC_RELAXED);
    __atomic_store_n(&g_flip_pitch, flip_pitch, __ATOMIC_RELAXED);
    __atomic_store_n(&g_flip_roll, flip_roll, __ATOMIC_RELAXED);
}

static const char *source_name(int source) {
    return source == SRC_HEAD ? "head" : "aircraft";
}

/* g_mu held */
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
    g_worker_source = __atomic_load_n(&g_source, __ATOMIC_RELAXED);
    if (pthread_create(&g_thread, NULL, worker, NULL) != 0) {
        TG_LOG(H, TG_ERROR, "cannot start the attitude thread");
        return -1;
    }
    g_running = 1;
    return 0;
}

/* g_mu held */
static void stop_worker(void) {
    if (!g_running) return;
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    pthread_join(g_thread, NULL);
    g_running = 0;
}

__attribute__((visibility("default"))) void tg_mod_changed(int what) {
    if (what != TG_CHANGED_CONFIG) return;
    read_config();
    int source = __atomic_load_n(&g_source, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_mu);
    if (__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) {
        if (g_running && source != g_worker_source) stop_worker();   /* the hub is only for head mode */
        if (!g_running) start_worker();
    } else {
        stop_worker();
    }
    pthread_mutex_unlock(&g_mu);
    if (!__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) status_set(D ? LADDER_OFF : LADDER_NO_DISPLAY);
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
        status_set(LADDER_NO_DISPLAY);
        return 0;
    }
    if (!__atomic_load_n(&g_enabled, __ATOMIC_RELAXED)) {
        status_set(LADDER_OFF);
        return 0;
    }
    /* the sticks, as DJI's own OSD stick gauge reads them */
    {
        typedef void *(*auto_fn)(const void *, const void *);
        auto_fn ga = (auto_fn)dlsym(RTLD_DEFAULT, "EwGetAutoObject");
        void *obj = dlsym(RTLD_DEFAULT, "DeviceRCgChannelValue");
        void *vmt = dlsym(RTLD_DEFAULT, "__vmt_DeviceRCChannelValue");
        if (ga && obj && vmt) g_rc = ga(obj, vmt);
        if (!g_rc) TG_LOG(H, TG_WARN, "no RC channel object; the throttle gauge stays empty");
    }
    int source = __atomic_load_n(&g_source, __ATOMIC_RELAXED);
    if (source != SRC_HEAD) {
        if (!__atomic_load_n(&g_real_dp, __ATOMIC_RELAXED))
            __atomic_store_n(&g_real_dp, (dp_fn)dlsym(RTLD_NEXT, DP_SYM), __ATOMIC_RELAXED);
        if (!__atomic_load_n(&g_real_dp, __ATOMIC_RELAXED))
            TG_LOG(H, TG_WARN, "DJI's display-port handler is not here (firmware change?); no aircraft attitude");
    }
    pthread_mutex_lock(&g_mu);
    int rc = start_worker();
    pthread_mutex_unlock(&g_mu);
    if (rc < 0) return -1;
    TG_LOG(H, TG_INFO, "ready: %s-referenced pitch ladder, %dx%d card at %d,%d", source_name(source),
           CARD_W, CARD_H, CARD_X, CARD_Y);
    return 0;
}
