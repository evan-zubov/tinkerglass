/*
 * osd_fonts — the flight OSD overlay in a different typeface.
 *
 * When a flight controller sends an OSD (Betaflight / INAV "custom OSD"), the goggles draw it from
 * four bitmap font atlases: MxDisplayPort{BF,INAV}{HD,Auto}Font. Each is a 16-column character grid
 * whose cell index is `code = row*16 + col`, and which of the four is used depends on the Canvas
 * layout (30x16 default / 53x20 HD) and the FC type (BF / INAV) setting.
 *
 * The UI fetches the active atlas with EwLoadResource(descriptor, vmt_ResourcesBitmap), so this mod
 * interposes that one function: for the four atlas descriptors it hands the engine an object built
 * from its own sheet, and passes every other resource through untouched. The renderer still scrolls
 * one cell at a time, so every element keeps its position.
 *
 * A settings change shows on the next frame: the mod also wraps the DisplayPort view's config
 * handler and destructor (DuDisplayPortView_onConfigChanged, DuDisplayPortView__Done) to know the
 * live view, and asks it to re-read its atlas.
 *
 * A pack is a .dpf file (mods/osd_fonts/gen_dpf.py) holding sheets at exactly the stock sizes in the
 * stock code order. Two settings pick what goes into them, independently:
 *
 *   font   auto | dji | inav | betaflight | clarity | bold | default | digital | large | vision |
 *          atkinson | uploaded              - the ASCII cells, 0x20-0x5F
 *   icons  auto | dji | inav | betaflight    - every other cell: units, batteries, arrows, AH
 *
 * `auto` is the canvas's own set: Betaflight's art on the BF canvas, INAV's on the INAV canvas.
 * Every combination is composed here, once per atlas: the ASCII cells come from the text layer, all
 * the others from the icons layer, which is why the two settings do not multiply into files.
 * `icons=dji` takes the symbols from DJI's own atlas at run time, so nothing of DJI's art is
 * redistributed; `font=dji icons=dji` serves nothing at all and leaves the OSD byte-identical.
 *
 * The goggles' own OSD text (voltage, battery, timer, bitrate) is a different path, the font engine's
 * glyphs: goggles_font.c serves those from an .ofa atlas, set by `goggles_font`.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "tg.h"

TG_MOD("osd_fonts");

#include "dpf.h"

int goggles_font_init(const tg_host *host);    /* goggles_font.c */

static long long g_epoch;               /* bumped on every settings change */

/* ---- what we hand the engine -------------------------------------------------- */

typedef struct {                        /* ewextbmp.h XBmpFrameRes, 24 B */
    int opq_x, opq_y, opq_w, opq_h;
    unsigned int pixel1, pixel2;
} ew_frame;

typedef struct {                        /* ewextbmp.h XBmpRes, 80 B */
    unsigned int magic;
    int format;                         /* 1 = RGBA8888, straight alpha */
    int frame_w, frame_h;
    int delay, frames;
    const unsigned short *mapping;
    const ew_frame *frame_res;
    const void *pixel1, *pixel2;
    const unsigned int *clut;
    int compressed;
    const char *name;
} ew_bmp;

typedef struct {                        /* the 24-byte XVariant the UI passes to EwLoadResource */
    const void *entries;
    long count;
    long reserved;
} ew_variant;

typedef struct {                        /* one entry of that variant, 16 B */
    int lang, style;
    const void *block;
    int reserved;
} ew_entry;

#define ATLASES 4
static const char *const ATLAS_NAMES[ATLASES] = {
    "MxDisplayPortBFHDFont", "MxDisplayPortBFAutoFont",
    "MxDisplayPortINAVHDFont", "MxDisplayPortINAVAutoFont",
};
enum { CANVAS_BF = 0, CANVAS_INAV = 1 };

typedef struct {
    ew_entry entry;
    ew_variant variant;
    ew_bmp bmp;
    ew_frame frame;
    unsigned short mapping[2];
    unsigned int clut[1];
    unsigned char *stream;              /* the composed sheet, ours to keep */
    int built;
    long long epoch;
} atlas;

static atlas *g_at;                     /* ATLASES, one set per settings change */
static const void *g_stock[ATLASES];    /* the stock descriptors, for identity */
static int g_stock_ready;

static struct {                         /* the resolved layers, per canvas */
    dpack *text;
    dpack *icons;                       /* NULL = DJI's own symbol art */
} g_side[2];

static const tg_host *H;
static const tg_display_api *g_display;   /* core.display, for ui_post */
static void *g_view;                      /* the live DisplayPort view, NULL once it is destroyed */
static int g_enabled;
static unsigned g_served;

static int canvas_of(const char *sheet) { return strstr(sheet, "INAV") ? CANVAS_INAV : CANVAS_BF; }

/* resolve DJI's four atlas descriptors once (their symbols are GLOBAL DEFAULT, so dlsym sees
 * them); we compare them by address to recognise the atlases the UI asks for */
static void stock_resolve(void) {
    if (g_stock_ready) return;
    g_stock_ready = 1;
    for (int k = 0; k < ATLASES; k++) {
        g_stock[k] = dlsym(RTLD_NEXT, ATLAS_NAMES[k]);
        if (!g_stock[k]) TG_LOG(H, TG_WARN, "%s not found; that atlas stays DJI's", ATLAS_NAMES[k]);
    }
}

static const ew_bmp *stock_bmp_at(int i) {
    const void *desc = g_stock[i];
    if (!desc) return NULL;
    const ew_variant *v = desc;
    const ew_entry *e = v->entries;
    return e ? e->block : NULL;
}

/* DJI's own sheet as a layer: nothing of its art is stored, it is read out of the atlas the
 * goggles already have in memory. Its geometry comes from the XBmpRes (16 columns, 10 or 32 rows). */
static unsigned char *stock_pixels(int i, dsheet *s) {
    const ew_bmp *b = stock_bmp_at(i);
    if (!b || !b->pixel1 || b->frames < 1 || !b->frame_res || !b->frame_w || !b->frame_h) return NULL;
    int rows = strstr(ATLAS_NAMES[i], "INAV") ? 32 : 10;
    memset(s, 0, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", ATLAS_NAMES[i]);
    s->cols = 16;
    s->rows = (unsigned short)rows;
    s->cell_w = (unsigned short)(b->frame_w / 16);
    s->cell_h = (unsigned short)(b->frame_h / rows);
    s->frame_w = (unsigned short)b->frame_w;
    s->frame_h = (unsigned short)b->frame_h;
    size_t bytes = (size_t)b->frame_w * b->frame_h * 4;
    unsigned char *px = malloc(bytes);
    if (!px) return NULL;
    if (ew_unpack((const unsigned char *)b->pixel1 + b->frame_res[0].pixel1, bytes, px, bytes) != 0) {
        free(px);
        return NULL;
    }
    return px;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* colour=green: DJI's own art, tinted to the pitch ladder's green. The sheets are white glyphs
 * on transparent, so scale the colour channels and keep the alpha. */
static int g_green;
static void tint_sheet(unsigned char *rgba, size_t bytes) {
    for (size_t i = 0; i + 3 < bytes; i += 4) {
        rgba[i + 0] = (unsigned char)((unsigned)rgba[i + 0] * 22u / 100u);
        rgba[i + 2] = (unsigned char)((unsigned)rgba[i + 2] * 48u / 100u);
    }
}

static void build_atlas(int i) {
    if (g_at[i].built) return;
    g_at[i].built = 1;                  /* tried once per settings change, even if it fails */
    g_at[i].epoch = g_epoch;

    const char *name = ATLAS_NAMES[i];
    int canvas = canvas_of(name);
    dpack *text_pack = g_side[canvas].text;
    dpack *icon_pack = g_side[canvas].icons;
    if (!text_pack && !icon_pack && !g_green) return;

    long long t0 = now_ms();
    /* The atlas has the shape of the sheet the symbols come from (a pack's icons layer or DJI's
     * own atlas): a text layer is sparse, four rows of ASCII cells, and is laid into it. */
    dsheet *ts = NULL, *s = NULL, text_shape, icons_shape;
    unsigned char *text = NULL;
    const char *text_from = "DJI's";
    if (text_pack) {
        text = sheet_pixels(text_pack, name, &ts, 1);
        text_from = text_pack->path;
        if (!text) {
            TG_LOG(H, TG_WARN, "%s: no usable text layer in %s; DJI's atlas stays", name, text_pack->path);
            return;
        }
    } else {
        text = stock_pixels(i, &text_shape);
        ts = &text_shape;
        if (!text) {
            TG_LOG(H, TG_WARN, "%s: DJI's own typeface unreadable; DJI's atlas stays", name);
            return;
        }
    }

    unsigned char *icons = NULL;
    const char *icons_from = "DJI's symbols";
    if (icon_pack) {
        icons = sheet_pixels(icon_pack, name, &s, 0);
        icons_from = icon_pack->path;
    } else {
        icons = stock_pixels(i, &icons_shape);
        s = &icons_shape;
    }
    if (!icons) {
        TG_LOG(H, TG_WARN, "%s: no usable symbols in %s; DJI's atlas stays", name, icons_from);
        free(text);
        return;
    }
    if (!text_fits(ts, s)) {
        TG_LOG(H, TG_WARN, "%s: the text layer's %ux%u cells do not fit the atlas's %ux%u; DJI's atlas stays",
               name, ts->cell_w, ts->cell_h, s->cell_w, s->cell_h);
        free(text);
        free(icons);
        return;
    }

    size_t bytes = (size_t)s->frame_w * s->frame_h * 4;
    unsigned char *rgba = malloc(bytes);
    size_t stream_len = 0;
    unsigned char *stream = NULL;
    if (rgba) {
        compose(rgba, text, ts, icons, s);
        if (g_green) tint_sheet(rgba, bytes);
        stream = ew_pack(rgba, bytes, &stream_len);
        free(rgba);
    }
    if (stream) {
        ew_bmp *bm = &g_at[i].bmp;
        g_at[i].stream = stream;
        g_at[i].mapping[0] = g_at[i].mapping[1] = 0xFFFF;
        g_at[i].clut[0] = 0;
        memset(&g_at[i].frame, 0, sizeof g_at[i].frame);
        bm->magic = 0x626D7064u;
        bm->format = 1;
        bm->frame_w = s->frame_w;
        bm->frame_h = s->frame_h;
        bm->frames = 1;
        bm->mapping = g_at[i].mapping;
        bm->frame_res = &g_at[i].frame;
        bm->pixel1 = stream;
        bm->pixel2 = stream;
        bm->clut = g_at[i].clut;
        bm->compressed = 1;
        bm->name = name;
        g_at[i].entry.lang = 0;
        g_at[i].entry.style = 0;
        g_at[i].entry.block = bm;
        g_at[i].entry.reserved = 0;
        g_at[i].variant.entries = &g_at[i].entry;
        g_at[i].variant.count = 1;
        g_at[i].variant.reserved = 0;
        TG_LOG(H, TG_INFO, "%s: %ux%u, %u B stream from %s + %s in %lld ms", name, s->frame_w,
               s->frame_h, (unsigned)stream_len, text_from, icons_from, now_ms() - t0);
    } else {
        TG_LOG(H, TG_WARN, "%s: could not compose (out of memory?)", name);
    }
    free(text);
    free(icons);
}

/* ---- the hooks ---------------------------------------------------------------- */

__attribute__((visibility("default"))) void *EwLoadResource(const void *res, const void *vmt) {
    static void *(*real)(const void *, const void *);
    if (!real) real = (void *(*)(const void *, const void *))dlsym(RTLD_NEXT, "EwLoadResource");
    if (!real) return 0;

    if (g_enabled && res && g_at) {
        stock_resolve();
        for (int i = 0; i < ATLASES; i++) {
            if (!g_stock[i] || g_stock[i] != res) continue;
            if (g_at[i].epoch != g_epoch) g_at[i].built = 0;    /* settings changed since */
            build_atlas(i);
            if (g_at[i].built && g_at[i].stream) {
                if (!(++g_served & 7)) TG_LOG(H, TG_INFO, "atlases served: %u", g_served);
                return real(&g_at[i].variant, vmt);
            }
            break;
        }
    }
    return real(res, vmt);
}

/* The view is the only thing that knows which atlas is active, and it re-reads it through
 * DuDisplayPortView_setConfig - which its own change handler calls. We never need to create one:
 * the UI calls the handler on every config change, so this wrapper just remembers the instance
 * (until DuDisplayPortView__Done below forgets it). */
__attribute__((visibility("default"))) void DuDisplayPortView_onConfigChanged(void *view) {
    static void (*real)(void *);
    if (!real) real = (void (*)(void *))dlsym(RTLD_NEXT, "DuDisplayPortView_onConfigChanged");
    __atomic_store_n(&g_view, view, __ATOMIC_RELEASE);
    if (real) real(view);
}

/* Embedded Wizard frees the view when the OSD session ends: forget it then, so reload_on_ui never
 * calls into a destroyed object. Only the remembered one is cleared, never a newer view. */
__attribute__((visibility("default"))) void DuDisplayPortView__Done(void *view) {
    static void (*real)(void *);
    if (!real) real = (void (*)(void *))dlsym(RTLD_NEXT, "DuDisplayPortView__Done");
    void *expected = view;
    __atomic_compare_exchange_n(&g_view, &expected, NULL, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    if (real) real(view);
}

/* on the UI thread (EwLoadResource and every Embedded Wizard call must stay there): ask the view to
 * re-read its atlas, which now answers with the new pack - a new XBmpRes, so the resource cache
 * misses and the frames are decoded again instead of being served from the old surfaces */
static void reload_on_ui(void *arg) {
    (void)arg;
    void *view = __atomic_load_n(&g_view, __ATOMIC_ACQUIRE);
    void (*real)(void *) = (void (*)(void *))dlsym(RTLD_NEXT, "DuDisplayPortView_onConfigChanged");
    if (view && real) real(view);
}

/* ---- settings ------------------------------------------------------------------ */

static const char *const NATIVE[2] = { "betaflight", "inav" };

static dpack *resolve(const char *kind, const char *value, int canvas, const char *files,
                      const char *data) {
    const char *pick = !strcmp(value, "auto") ? NATIVE[canvas] : value;
    char path[512];
    if (!strcmp(pick, "uploaded")) {
        if (!data) {
            TG_LOG(H, TG_WARN, "font=uploaded but there is no data folder");
            return NULL;
        }
        snprintf(path, sizeof path, "%s/osd_fonts.dpf", data);
    } else {
        if (!files) return NULL;
        snprintf(path, sizeof path, "%s/assets/%s-%s.dpf", files, kind, pick);
    }
    dpack *p = pack_load(path, NULL);   /* a replaced pack stays allocated */
    if (!p) TG_LOG(H, TG_WARN, "%s: not a usable pack", path);
    return p;
}

static void apply_config(void) {
    char font[64] = "auto", icons[64] = "auto", color[16] = "dji", files[256], data[256];

    H->cfg_get(NULL, "font", font, sizeof font);
    H->cfg_get(NULL, "icons", icons, sizeof icons);
    H->cfg_get(NULL, "color", color, sizeof color);
    g_green = !strcmp(color, "green");
    g_epoch++;
    g_enabled = 0;
    for (int c = 0; c < 2; c++) g_side[c].text = g_side[c].icons = NULL;

    int have_files = H->path(TG_PATH_KIND_FILES, NULL, files, sizeof files) >= 0;
    int have_data = H->path(TG_PATH_KIND_DATA, NULL, data, sizeof data) >= 0;

    if (!g_green && !strcmp(font, "dji") && !strcmp(icons, "dji")) {
        TG_LOG(H, TG_INFO, "ready: DJI's own OSD atlases (nothing served)");
        return;
    }
    for (int c = 0; c < 2; c++) {
        g_side[c].text = !strcmp(font, "dji") ? NULL
                       : resolve("text", font, c, have_files ? files : NULL, have_data ? data : NULL);
        g_side[c].icons = !strcmp(icons, "dji") ? NULL
                        : resolve("icons", icons, c, have_files ? files : NULL, NULL);
    }
    if (!g_green && !g_side[0].text && !g_side[0].icons && !g_side[1].text && !g_side[1].icons) {
        TG_LOG(H, TG_WARN, "nothing to serve; DJI's atlases stay");
        return;
    }
    atlas *fresh = calloc(ATLASES, sizeof *fresh);
    if (!fresh) {
        TG_LOG(H, TG_WARN, "out of memory; DJI's atlases stay");
        return;
    }
    /* the previous structs stay allocated: an object built around them may still be drawn */
    g_at = fresh;
    g_enabled = 1;
    for (int c = 0; c < 2; c++)
        TG_LOG(H, TG_INFO, "ready: %s canvas: text %s, icons %s",
               c == CANVAS_BF ? "BF" : "INAV",
               g_side[c].text ? g_side[c].text->path : "-",
               g_side[c].icons ? g_side[c].icons->path : "DJI's");
    if (g_green) TG_LOG(H, TG_INFO, "colour: green");
}

__attribute__((visibility("default"))) int tg_mod_init(const tg_host *host) {
    H = host;
    g_display = H->service_get(TG_SERVICE_DISPLAY, 2);
    apply_config();
    return goggles_font_init(host);
}

/* Live: no UI restart, and the overlay changes on the next frame - the mod hands the view a new
 * atlas (see reload_on_ui). While there is no view (none seen yet, or the last one destroyed), the
 * change lands with the next OSD session instead. */
__attribute__((visibility("default"))) void tg_mod_changed(int what) {
    if (!(what & (TG_CHANGED_CONFIG | TG_CHANGED_DATA))) return;
    int was = g_enabled;
    apply_config();
    /* turned off (font=dji icons=dji, or nothing usable): the view still holds our last atlas, so
     * it re-reads too, and the hook now passes DJI's own descriptor through */
    if (!g_enabled && !was) return;
    if (!g_display || g_display->ui_post(reload_on_ui, NULL) < 0 ||
        !__atomic_load_n(&g_view, __ATOMIC_ACQUIRE))
        TG_LOG(H, TG_INFO, "the overlay picks this up with the next OSD session");
}
