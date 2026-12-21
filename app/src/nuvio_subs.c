/*
 * Nuvio PS5
 * Copyright (C) 2026 Husam Osman
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "nuvio_subs.h"

#include "sub_symbols.h"
#include "ui_assets.h"
#include "ui_text.h"

#include "evo_boot_trace.h"

#include <ass/ass.h>
#include <hb.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mathematics.h>
#include <zlib.h>

#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_TRACKS 64
#define MAX_STREAMS 128

typedef struct bmp_rect {
    ui_image img;
    int x, y;                 /* in the subtitle's own frame (src_w x src_h) */
} bmp_rect;

typedef struct bmp_event {
    int64_t start, end;       /* ms; end = INT64_MAX until the next event */
    int n;
    bmp_rect *r;
} bmp_event;

typedef struct strack {
    nuvio_sub_track info;
    int stream;               /* embedded stream index; -1 external */
    AVRational tb;
    int ass_raw;              /* packets are Matroska-style ASS lines */
    ASS_Track *ass;
    AVCodecContext *dec;      /* text-to-ASS or bitmap decoder */
    int src_w, src_h;         /* bitmap frame size */
    int64_t *seen;            /* packets already taken: start ms x content hash */
    int nseen, capseen;
    bmp_event *ev;
    int nev, capev;
    size_t bytes;             /* the bitmap events' pixels */
    int need_flush;
    char *url, *headers;      /* external */
    int loading;
    int font_done;            /* the cue font was decided (see track_font) */
} strack;

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_ext_cond = PTHREAD_COND_INITIALIZER;
static ASS_Library *s_lib;
static ASS_Renderer *s_rend;
static strack s_tracks[MAX_TRACKS];
static int s_ntracks;
static int s_stream_map[MAX_STREAMS];
static int s_selected = -1;
static int s_delay_ms;
static double s_scale = 1.0;  /* Jelly5: an external track's timing per media second (auto-sync) */
static int64_t s_start_ms;    /* video stream start: external cues are 0-based */
static nuvio_sub_style s_style = {100, 0xffffff, 0, 1, 0.0f, 0.0f};
static unsigned s_style_gen = 1;
static int s_file_fonts;        /* fonts the open file carries for its styled subtitles */
static int s_session;         /* bumped by close: stale loader results are dropped */
static int s_loader_up;
static int s_loader_busy;     /* the loader is parsing a track outside the lock */
static int s_last_hint = -1;
static ui_image s_scratch[2];
static size_t s_scratch_cap[2];

/* Background upscale worker for PGS / bitmap subtitles (runs outside s_lock). */
#define PGS_EVENT_PIXEL_BUDGET (1500000u)
#define PGS_ANIM_GAP_MS        200

typedef struct pgs_job_rect {
    ui_image src;
    int out_w, out_h;
    float dst_x, dst_y, dst_w, dst_h;
    int want_upscale;
    int exact_sharp;
} pgs_job_rect;

typedef struct pgs_job {
    int session;
    int sel;
    unsigned gen;
    int64_t ev_start;
    int panel_w, panel_h;
    nuvio_rect dst;
    int n;
    pgs_job_rect *rects;
} pgs_job;

typedef struct pgs_result_rect {
    ui_image img;
    int out_w, out_h;
    float dst_x, dst_y, dst_w, dst_h;
    int sharp;
    int valid;
} pgs_result_rect;

typedef struct pgs_result {
    int session;
    int sel;
    unsigned gen;
    int64_t ev_start;
    int panel_w, panel_h;
    nuvio_rect dst;
    int n;
    pgs_result_rect *rects;
} pgs_result;

static pthread_mutex_t s_pgs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_pgs_cond = PTHREAD_COND_INITIALIZER;
static int             s_pgs_up;
static unsigned        s_pgs_gen;
static pgs_job        *s_pgs_pending;
static pgs_result     *s_pgs_done;

static void pgs_free_job(pgs_job *j)
{
    if (!j)
        return;
    for (int i = 0; i < j->n; i++)
        ui_image_free(&j->rects[i].src);
    free(j->rects);
    free(j);
}

static void pgs_free_result(pgs_result *r)
{
    if (!r)
        return;
    for (int i = 0; i < r->n; i++)
        ui_image_free(&r->rects[i].img);
    free(r->rects);
    free(r);
}

/* What was last drawn, to tell when a redraw is needed. */
static struct {
    int sel;
    int drew;
    int64_t bmp_start;        /* start of the bitmap event drawn, INT64_MIN = none */
    int bmp_upscaled;         /* 1 once upscaled sprites (or skip decision) settled */
    int bmp_submitted;        /* 1 once current bmp_start has been queued to worker */
    nuvio_rect video;
    float lift;
    unsigned style_gen;
    int canvas_w, canvas_h;
} s_last = {-2, 0, INT64_MIN, 0, 0, {0, 0, 0, 0}, 0.0f, 0, 0, 0};

/* ---- fonts -------------------------------------------------------------- */

/* libass copies every font it is given into s_lib and keeps it until
 * ass_clear_fonts. What was added since the last clear, so a font is added once. */
static struct sysfont {
    char path[64];
    char family[64];          /* empty: not readable */
} s_sysfonts[8];
static int s_nsysfonts;
static struct {
    char name[64];
    int size;
} s_attached[128];
static int s_nattached;

static void add_font_asset(const char *name, ui_asset a)
{
    if (a.data && a.size)
        ass_add_font(s_lib, name, (const char *)a.data, (int)a.size);
}

/* A font the file carries, once (by file name and size): a file can carry
 * the same font twice, and a reopen meets them again. */
static void add_attached_font(const char *name, const uint8_t *data, int size)
{
    for (int i = 0; i < s_nattached; i++)
        if (s_attached[i].size == size &&
            !strncmp(s_attached[i].name, name, sizeof s_attached[i].name - 1))
            return;
    ass_add_font(s_lib, name, (const char *)data, size);
    if (s_nattached < (int)(sizeof s_attached / sizeof s_attached[0])) {
        snprintf(s_attached[s_nattached].name, sizeof s_attached[0].name, "%s", name);
        s_attached[s_nattached].size = size;
        s_nattached++;
    }
}

/* The family name a font file gives itself (the OpenType name table, name 1),
 * as libass matches a style's FontName against it. English first, then any
 * Windows entry, then a Macintosh one. 0 when the file has none. */
static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t be32(const uint8_t *p) { return be16(p) << 16 | be16(p + 2); }

static int font_family_of(const uint8_t *f, size_t n, char *out, size_t cap)
{
    out[0] = 0;
    size_t base = 0;
    if (n >= 16 && !memcmp(f, "ttcf", 4) && be32(f + 8) >= 1)
        base = be32(f + 12);                       /* a collection: its first font */
    if (base > n || n - base < 12)
        return 0;
    const uint32_t ntables = be16(f + base + 4);
    size_t name = 0, name_len = 0;
    for (uint32_t i = 0; i < ntables; i++) {
        const size_t r = base + 12 + (size_t)i * 16;
        if (r + 16 > n)
            return 0;
        if (!memcmp(f + r, "name", 4)) {
            name = be32(f + r + 8);
            name_len = be32(f + r + 12);
            break;
        }
    }
    if (!name || name > n || name_len > n - name || name_len < 6)
        return 0;
    const uint8_t *t = f + name;
    const uint32_t count = be16(t + 2), strings = be16(t + 4);
    int best = -1, best_rank = 0;
    for (uint32_t i = 0; i < count; i++) {
        const size_t r = 6 + (size_t)i * 12;
        if (r + 12 > name_len)
            break;
        const uint32_t platform = be16(t + r), lang = be16(t + r + 4), id = be16(t + r + 6);
        if (id != 1)
            continue;
        const int rank = platform == 3 ? (lang == 0x409 ? 3 : 2) : platform == 1 ? 1 : 0;
        if (rank > best_rank) {
            best_rank = rank;
            best = (int)i;
        }
    }
    if (best < 0)
        return 0;
    const size_t r = 6 + (size_t)best * 12;
    const uint32_t len = be16(t + r + 8), off = be16(t + r + 10);
    if ((size_t)strings + off + len > name_len)
        return 0;
    const uint8_t *s = t + strings + off;
    size_t o = 0;
    if (best_rank == 1) {                          /* Macintosh: single bytes, ASCII kept */
        for (uint32_t k = 0; k < len && o + 1 < cap; k++)
            if (s[k] >= 0x20 && s[k] < 0x7f)
                out[o++] = (char)s[k];
    } else {                                       /* Windows: UTF-16BE to UTF-8 */
        for (uint32_t k = 0; k + 1 < len; k += 2) {
            uint32_t cp = be16(s + k);
            if (cp >= 0xd800 && cp < 0xdc00 && k + 3 < len) {
                const uint32_t lo = be16(s + k + 2);
                if (lo >= 0xdc00 && lo < 0xe000) {
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                    k += 2;
                }
            }
            char u[4];
            size_t m;
            if (cp < 0x80) { u[0] = (char)cp; m = 1; }
            else if (cp < 0x800) { u[0] = (char)(0xc0 | cp >> 6); u[1] = (char)(0x80 | (cp & 0x3f)); m = 2; }
            else if (cp < 0x10000) { u[0] = (char)(0xe0 | cp >> 12); u[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
                                     u[2] = (char)(0x80 | (cp & 0x3f)); m = 3; }
            else { u[0] = (char)(0xf0 | cp >> 18); u[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
                   u[2] = (char)(0x80 | ((cp >> 6) & 0x3f)); u[3] = (char)(0x80 | (cp & 0x3f)); m = 4; }
            if (o + m + 1 > cap)
                break;
            memcpy(out + o, u, m);
            o += m;
        }
    }
    out[o] = 0;
    return o > 0;
}

/* The console's CJK and Thai fonts, by the track's language (the whole
 * language, region aside: "ja", "jpn", "zh-TW"; "jav" is Javanese). */
enum { SYS_JA, SYS_KO, SYS_ZH, SYS_TH, SYS_N };
static const struct {
    const char *path;
    const char *langs[6];
} k_sys_fonts[SYS_N] = {
    [SYS_JA] = {"/preinst/common/font/SSTJpPro-Regular.otf", {"ja", "jpn"}},
    [SYS_KO] = {"/preinst/common/font/YoonGothicProSIE720.otf", {"ko", "kor"}},
    [SYS_ZH] = {"/preinst/common/font/DFHEI5-SONY.ttf", {"zh", "chi", "zho", "cmn", "yue"}},
    [SYS_TH] = {"/preinst/common/font/SSTThai-Roman.otf", {"th", "tha"}},
};

static int lang_is(const char *lang, const char *code)
{
    const size_t n = strcspn(lang, "-_");
    return n == strlen(code) && !strncasecmp(lang, code, n);
}

static int sys_font_for_lang(const char *lang)
{
    if (!lang || !*lang)
        return -1;
    for (int f = 0; f < SYS_N; f++)
        for (int i = 0; i < 6 && k_sys_fonts[f].langs[i]; i++)
            if (lang_is(lang, k_sys_fonts[f].langs[i]))
                return f;
    return -1;
}

/* Adds a system font once per session and returns its family name, or NULL
 * when it can't be read (logged once). Caller holds s_lock. */
static const char *add_system_font(int f)
{
    if (f < 0 || f >= SYS_N)
        return NULL;
    const char *path = k_sys_fonts[f].path;
    for (int i = 0; i < s_nsysfonts; i++)
        if (!strcmp(s_sysfonts[i].path, path))
            return s_sysfonts[i].family[0] ? s_sysfonts[i].family : NULL;
    if (!s_rend || s_nsysfonts >= (int)(sizeof s_sysfonts / sizeof s_sysfonts[0]))
        return NULL;
    struct sysfont *e = &s_sysfonts[s_nsysfonts++];   /* tried once, found or not */
    snprintf(e->path, sizeof e->path, "%s", path);
    e->family[0] = 0;
    size_t got = 0;
    char *buf = (char *)ui_text_read_system_font(path, &got);
    if (!buf)
        return NULL;
    if (!font_family_of((const uint8_t *)buf, got, e->family, sizeof e->family)) {
        evo_bt("subs: font %s has no family name", path);
        free(buf);
        return NULL;
    }
    ass_add_font(s_lib, path, buf, (int)got);
    ass_set_fonts(s_rend, NULL, "Roboto", ASS_FONTPROVIDER_NONE, NULL, 0);
    evo_bt("subs: added font %s (%s)", path, e->family);
    free(buf);
    return e->family;
}

/* The font a track's cues are drawn in.  The renderer runs with no system font
 * provider (the console has none to give libass), and with
 * ASS_FONTPROVIDER_NONE libass tries exactly two things per character: the
 * family the style names and ass_set_fonts' default family ("Roboto").
 * It never falls back by glyph, so a script the named font lacks is drawn as
 * filled boxes whatever else is embedded - Arabic was, although Noto Naskh
 * Arabic UI is in the eboot: no style ever asked for it.  The same held for
 * Japanese, Korean, Chinese and Thai: their system fonts were added, but no
 * style named them.  A track whose language needs a font is pointed at it;
 * Roboto stays the default, so Latin and digits in the same cue keep their own. */
static const char *const k_arabic_family = "Noto Naskh Arabic UI";
static const char *const k_arabic_langs[] = {
    "ar", "ara", "fa", "fas", "per", "ur", "urd", "ps", "pus",
    "ku", "kur", "ckb", "sd", "snd", "ug", "uig",
};

/* Caller holds s_lock (a system font may be added). */
static const char *sub_family_for_lang(const char *lang)
{
    if (!lang || !*lang)
        return NULL;
    /* "arm" is Armenian, "fao" Faroese. */
    for (unsigned i = 0; i < sizeof k_arabic_langs / sizeof k_arabic_langs[0]; i++)
        if (lang_is(lang, k_arabic_langs[i]))
            return k_arabic_family;
    return add_system_font(sys_font_for_lang(lang));
}

/* The script a cue is written in, for a track nothing tagged with a language:
 * -2 Arabic, a SYS_* font, or -1 (Latin and the rest: Roboto). Kana is
 * Japanese, Hangul Korean; Han alone is taken as Chinese. */
static int utf8_script(const char *s, size_t n)
{
    const unsigned char *p = (const unsigned char *)s;
    int han = 0;
    for (size_t i = 0; i < n && p[i]; i++) {
        uint32_t cp;
        size_t len;
        if (p[i] < 0x80) { cp = p[i]; len = 1; }
        else if ((p[i] & 0xe0) == 0xc0) { cp = (uint32_t)(p[i] & 0x1f); len = 2; }
        else if ((p[i] & 0xf0) == 0xe0) { cp = (uint32_t)(p[i] & 0x0f); len = 3; }
        else if ((p[i] & 0xf8) == 0xf0) { cp = (uint32_t)(p[i] & 0x07); len = 4; }
        else continue;
        int ok = 1;
        for (size_t k = 1; k < len; k++) {
            if (i + k >= n || (p[i + k] & 0xc0) != 0x80) { ok = 0; break; }
            cp = (cp << 6) | (uint32_t)(p[i + k] & 0x3f);
        }
        i += ok ? len - 1 : 0;
        if (!ok || cp < 0x0600)
            continue;
        if ((cp >= 0x0600 && cp <= 0x06ff) || (cp >= 0x0750 && cp <= 0x077f) ||
            (cp >= 0x08a0 && cp <= 0x08ff) || (cp >= 0xfb50 && cp <= 0xfdff) ||
            (cp >= 0xfe70 && cp <= 0xfeff))
            return -2;
        if (cp >= 0x0e00 && cp <= 0x0e7f)
            return SYS_TH;
        if ((cp >= 0x3040 && cp <= 0x30ff) || (cp >= 0x31f0 && cp <= 0x31ff) ||
            (cp >= 0xff66 && cp <= 0xff9f))
            return SYS_JA;
        if ((cp >= 0xac00 && cp <= 0xd7af) || (cp >= 0x1100 && cp <= 0x11ff) ||
            (cp >= 0x3130 && cp <= 0x318f))
            return SYS_KO;
        if ((cp >= 0x4e00 && cp <= 0x9fff) || (cp >= 0x3400 && cp <= 0x4dbf))
            han = 1;
    }
    return han ? SYS_ZH : -1;
}

/* What the cues themselves say. Han is decided only after every cue, since
 * Japanese cues may show kana only in some lines. Caller holds s_lock. */
static const char *cues_family(const strack *t)
{
    int han = 0;
    for (int i = 0; t->ass && i < t->ass->n_events; i++) {
        if (!t->ass->events[i].Text)
            continue;
        const int s = utf8_script(t->ass->events[i].Text, 4096);
        if (s == -2)
            return k_arabic_family;
        if (s == SYS_ZH)
            han = 1;
        else if (s >= 0)
            return add_system_font(s);
    }
    return han ? add_system_font(SYS_ZH) : NULL;
}

/* Decides the track's cue font and writes it into its styles.  Decided once:
 * it waits if an untagged track has no cues to look at yet.  Caller holds
 * s_lock. */
static void track_font(strack *t)
{
    if (!t || !t->ass || t->info.bitmap)
        return;
    if (t->ass_raw && s_file_fonts > 0) {
        t->font_done = 1;             /* styled, and the file brings its fonts: the author's stay */
        return;
    }
    /* A system font (megabytes) is read for the track being shown only, not
     * for every track a file lists: the rest are decided when chosen. */
    if ((s_selected < 0 || t != &s_tracks[s_selected]) &&
        (sys_font_for_lang(t->info.lang) >= 0 || !t->info.lang[0]))
        return;
    const char *family = sub_family_for_lang(t->info.lang);
    if (!family) {
        if (!t->info.lang[0] && t->ass->n_events == 0)
            return;                   /* untagged, and nothing to read yet */
        family = cues_family(t);
    }
    t->font_done = 1;
    if (!family)
        return;                       /* Latin: Roboto already covers it */
    for (int i = 0; i < t->ass->n_styles; i++) {
        ASS_Style *s = &t->ass->styles[i];
        if (s->FontName && !strcmp(s->FontName, family))
            continue;
        char *dup = strdup(family);
        if (!dup)
            return;
        free(s->FontName);
        s->FontName = dup;
        s_style_gen++;                /* the frame is built again with it */
    }
    evo_bt("subs: %s cues drawn in %s", t->info.lang[0] ? t->info.lang : "untagged", family);
}


static void ass_log(int level, const char *fmt, va_list va, void *data)
{
    (void)data;
    if (level > 2)
        return;
    char line[256];
    vsnprintf(line, sizeof line, fmt, va);
    if (strstr(line, "fontselect: failed to find"))
        return;   /* a font the subtitles ask for and we lack: the fallback takes over, every time */
    evo_bt("libass: %s", line);
}

/* The characters the symbol font draws (♪ and the rest): see sub_symbols.h. */
static const char *const k_symbols_family = "Noto Sans Symbols";
static hb_set_t *s_symbols;

static int symbol_covered(uint32_t cp, void *ctx)
{
    (void)ctx;
    return s_symbols && hb_set_has(s_symbols, cp);
}

static void load_symbol_set(void)
{
    if (s_symbols)
        return;
    const ui_asset a = ui_asset_font_noto_symbols();
    hb_blob_t *blob = hb_blob_create((const char *)a.data, (unsigned)a.size,
                                     HB_MEMORY_MODE_READONLY, NULL, NULL);
    hb_face_t *face = hb_face_create(blob, 0);
    hb_set_t *set = hb_set_create();
    hb_face_collect_unicodes(face, set);
    hb_face_destroy(face);
    hb_blob_destroy(blob);
    if (hb_set_is_empty(set)) {
        hb_set_destroy(set);
        evo_bt("subs: symbol font has no characters");
        return;
    }
    s_symbols = set;
}

static const char *style_font(const char *name, size_t n, void *ctx)
{
    const ASS_Track *a = (const ASS_Track *)ctx;
    for (int i = 0; i < a->n_styles; i++) {
        const char *sn = a->styles[i].Name;
        if (sn && strlen(sn) == n && !strncmp(sn, name, n))
            return a->styles[i].FontName;
    }
    return NULL;
}

/* Adds a cue to a track's libass track; the events it adds get their symbols
 * drawn in the symbol font, except on a styled track whose file brings its own
 * fonts (the author's stay, as in track_font). Under s_lock, or on a private
 * track the loader has not swapped in yet; s_symbols is set once at init and
 * only read after. */
static void process_chunk(strack *t, const char *data, int size, long long start, long long dur)
{
    ASS_Track *a = t->ass;
    const int before = a->n_events;
    ass_process_chunk(a, (char *)data, size, start, dur);
    if (t->ass_raw && s_file_fonts > 0)
        return;
    for (int i = before; i < a->n_events; i++) {
        ASS_Event *e = &a->events[i];
        char *text = sub_symbols_wrap(e->Text, k_symbols_family, symbol_covered, style_font, a);
        if (text) {
            free(e->Text);
            e->Text = text;
        }
    }
}

static int positioned(const char *text)
{
    return strstr(text, "\\an") || strstr(text, "\\pos") || strstr(text, "\\move");
}

/* Cues sharing one time span (an SRT that splits a caption over two entries,
 * #90) become one event, in file order. As separate events libass stacks each
 * later one above the earlier, which reads the caption upside down. */
static void merge_same_time(ASS_Track *a)
{
    const int last = a->n_events - 1;
    if (last < 1)
        return;
    ASS_Event *e = &a->events[last];
    if (!e->Text || positioned(e->Text))
        return;
    for (int i = last - 1; i >= 0; i--) {
        ASS_Event *p = &a->events[i];
        if (p->Start != e->Start || p->Duration != e->Duration || p->Layer != e->Layer ||
            p->Style != e->Style || !p->Text || positioned(p->Text))
            continue;
        const size_t n = strlen(p->Text), m = strlen(e->Text);
        char *text = (char *)realloc(p->Text, n + 2 + m + 1);
        if (!text)
            return;
        memcpy(text + n, "\\N", 2);
        memcpy(text + n + 2, e->Text, m + 1);
        p->Text = text;
        ass_free_event(a, last);
        a->n_events = last;
        return;
    }
}

/* The app's own fonts and the renderer: at init, and after the fonts are cleared. */
static int setup_renderer(void)
{
    add_font_asset("Roboto-Regular.ttf", ui_asset_font_roboto_regular());
    add_font_asset("Roboto-Bold.ttf", ui_asset_font_roboto_bold());
    add_font_asset("NotoNaskhArabicUI-Regular.ttf", ui_asset_font_naskh_regular());
    add_font_asset("NotoNaskhArabicUI-Bold.ttf", ui_asset_font_naskh_bold());
    add_font_asset("NotoSansSymbols-Subset.ttf", ui_asset_font_noto_symbols());   /* Jelly5: ♪ in lyrics */
    add_font_asset("Inter-Regular.ttf", ui_asset_font_inter_regular());
    load_symbol_set();
    if (!(s_rend = ass_renderer_init(s_lib)))
        return -1;
    ass_set_fonts(s_rend, NULL, "Roboto", ASS_FONTPROVIDER_NONE, NULL, 0);
    ass_set_hinting(s_rend, ASS_HINTING_NONE);
    ass_set_shaper(s_rend, ASS_SHAPING_COMPLEX);
    ass_set_cache_limits(s_rend, 0, 64);
    return 0;
}

/* Drops every font the last file brought (attachments, [Fonts] sections, the
 * console's CJK fonts). libass allows it only with no track and no renderer
 * alive, so the renderer is made again. Caller holds s_lock, with every track
 * freed and the loader idle. */
static void clear_fonts(void)
{
    if (!s_lib || !s_rend)
        return;
    ass_renderer_done(s_rend);
    s_rend = NULL;
    ass_clear_fonts(s_lib);
    s_nsysfonts = 0;
    s_nattached = 0;
    s_last_hint = -1;
    if (setup_renderer() != 0)
        evo_bt("subs: libass renderer failed");
}

int nuvio_subs_init(void)
{
    if (s_lib)
        return 0;
    if (!(s_lib = ass_library_init()))
        return -1;
    ass_set_message_cb(s_lib, ass_log, NULL);
    ass_set_extract_fonts(s_lib, 1);
    if (setup_renderer() != 0)
        return -1;
    for (int i = 0; i < MAX_STREAMS; i++)
        s_stream_map[i] = -1;
    return 0;
}

/* ---- Nuvio's style for text tracks ---------------------------------------- */

/* A colour as libass keeps it in ASS_Style: 0xRRGGBBAA, AA = transparency
 * (the parsed form of the file's &HAABBGGRR). */
static unsigned ass_colour(uint32_t rgb, float opacity)
{
    const unsigned a = (unsigned)((1.0f - opacity) * 255.0f + 0.5f);
    return ((rgb & 0xffffffu) << 8) | (a & 0xff);
}

static void apply_style(ASS_Track *t)
{
    if (!t || t->n_styles <= 0)
        return;
    /* Nuvio: clamp(30px, 4.4vh, 82px) at the 1080-line canvas. */
    const double size = 47.5 * (s_style.size_pct > 0 ? s_style.size_pct : 100) / 100.0;
    for (int i = 0; i < t->n_styles; i++) {
        ASS_Style *s = &t->styles[i];
        s->FontSize = size;
        s->PrimaryColour = ass_colour(s_style.color, 1.0f);
        s->Bold = s_style.bold ? 1 : 0;
        if (s_style.background > 0.01f) {
            s->BorderStyle = 3;                      /* opaque box */
            s->OutlineColour = ass_colour(0x000000, s_style.background);
            s->BackColour = ass_colour(0x000000, s_style.background);
            s->Outline = 6.0;
            s->Shadow = 0.0;
        } else {
            s->BorderStyle = 1;
            s->OutlineColour = ass_colour(0x000000, 1.0f);
            s->BackColour = ass_colour(0x000000, 0.75f);
            s->Outline = s_style.outline ? 2.6 : 0.0;
            s->Shadow = s_style.outline ? 1.2 : 0.0;
        }
        s->MarginV = (int)(54 + 10.8 * s_style.offset_pct);
    }
}

static ASS_Track *new_text_track(void)
{
    static const char header[] =
        "[Script Info]\nScriptType: v4.00+\nPlayResX: 1920\nPlayResY: 1080\n"
        "ScaledBorderAndShadow: yes\nWrapStyle: 0\n\n"
        "[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
        "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, "
        "Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Roboto,47.5,&H00FFFFFF,&H000000FF,&H00000000,&H40000000,0,0,0,0,100,100,0,"
        "0,1,2.6,1.2,2,120,120,54,1\n\n"
        "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";
    ASS_Track *t = ass_new_track(s_lib);
    if (!t)
        return NULL;
    ass_process_codec_private(t, (char *)header, (int)sizeof header - 1);
    apply_style(t);
    return t;
}

/* ---- tracks --------------------------------------------------------------- */

static int is_bitmap_codec(enum AVCodecID id)
{
    return id == AV_CODEC_ID_HDMV_PGS_SUBTITLE || id == AV_CODEC_ID_DVD_SUBTITLE ||
           id == AV_CODEC_ID_DVB_SUBTITLE || id == AV_CODEC_ID_XSUB ||
           id == AV_CODEC_ID_DVB_TELETEXT;
}

static AVCodecContext *open_decoder(const AVCodecParameters *par, AVRational tb, const char *charenc)
{
    const AVCodec *codec = avcodec_find_decoder(par->codec_id);
    if (!codec)
        return NULL;
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    if (!ctx)
        return NULL;
    if (avcodec_parameters_to_context(ctx, par) < 0) {
        avcodec_free_context(&ctx);
        return NULL;
    }
    ctx->pkt_timebase = tb;
    /* A flush must not restart the ASS ReadOrder: libass would take every
     * later line for a duplicate of an earlier one and drop it. */
    ctx->flags2 |= AV_CODEC_FLAG2_RO_FLUSH_NOOP;
    AVDictionary *o = NULL;
    if (charenc && *charenc)
        av_dict_set(&o, "sub_charenc", charenc, 0);
    int rc = avcodec_open2(ctx, codec, &o);
    av_dict_free(&o);
    if (rc < 0 && charenc && *charenc) {
        avcodec_free_context(&ctx);
        return open_decoder(par, tb, NULL);
    }
    if (rc < 0)
        avcodec_free_context(&ctx);
    return ctx;
}

static void free_events(strack *t)
{
    for (int i = 0; i < t->nev; i++) {
        for (int k = 0; k < t->ev[i].n; k++)
            ui_image_free(&t->ev[i].r[k].img);
        free(t->ev[i].r);
    }
    free(t->ev);
    t->ev = NULL;
    t->nev = t->capev = 0;
    t->bytes = 0;
}

/* A bitmap track holds at most this many bytes of pixels: a hostile one (a full
 * screen cue every 100 ms) fills memory faster than the 30 s window frees it. */
#define BITMAP_CAP ((size_t)256 << 20)

static size_t event_bytes(const bmp_event *e)
{
    size_t n = 0;
    for (int k = 0; k < e->n; k++)
        n += (size_t)e->r[k].img.w * (size_t)e->r[k].img.h * 4;
    return n;
}

static void free_track(strack *t)
{
    if (t->ass)
        ass_free_track(t->ass);
    if (t->dec)
        avcodec_free_context(&t->dec);
    free_events(t);
    free(t->seen);
    free(t->url);
    free(t->headers);
    memset(t, 0, sizeof *t);
}

/* Whether this packet (start time and bytes) was fed before: a seek back
 * re-reads packets, and a cue must not appear twice. */
static int seen_before(strack *t, int64_t start, const uint8_t *data, int size)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < size; i++)
        h = (h ^ data[i]) * 16777619u;
    const int64_t key = start * 1000003LL ^ (int64_t)h ^ ((int64_t)size << 40);
    for (int i = t->nseen - 1; i >= 0; i--)
        if (t->seen[i] == key)
            return 1;
    if (t->nseen == t->capseen) {
        int cap = t->capseen ? t->capseen * 2 : 256;
        int64_t *n = (int64_t *)realloc(t->seen, (size_t)cap * sizeof *n);
        if (!n)
            return 0;
        t->seen = n;
        t->capseen = cap;
    }
    t->seen[t->nseen++] = key;
    return 0;
}

static void copy_meta(char *dst, size_t cap, AVDictionary *m, const char *key)
{
    const AVDictionaryEntry *e = av_dict_get(m, key, NULL, 0);
    snprintf(dst, cap, "%s", e && e->value ? e->value : "");
}

void nuvio_subs_open(AVFormatContext *fmt, int video_stream)
{
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < MAX_STREAMS; i++)
        s_stream_map[i] = -1;
    s_start_ms = 0;
    s_file_fonts = 0;
    if (fmt && video_stream >= 0 && video_stream < (int)fmt->nb_streams &&
        fmt->streams[video_stream]->start_time != AV_NOPTS_VALUE)
        s_start_ms = av_rescale_q(fmt->streams[video_stream]->start_time,
                                  fmt->streams[video_stream]->time_base, (AVRational){1, 1000});
    else if (fmt && fmt->start_time != AV_NOPTS_VALUE)
        s_start_ms = fmt->start_time / 1000;

    for (unsigned i = 0; fmt && i < fmt->nb_streams && i < MAX_STREAMS; i++) {
        AVStream *st = fmt->streams[i];
        const AVCodecParameters *par = st->codecpar;
        if (par->codec_type == AVMEDIA_TYPE_ATTACHMENT) {
            /* Fonts the file carries for its styled subtitles. */
            const AVDictionaryEntry *mime = av_dict_get(st->metadata, "mimetype", NULL, 0);
            const AVDictionaryEntry *name = av_dict_get(st->metadata, "filename", NULL, 0);
            int is_font = (mime && mime->value && (strstr(mime->value, "font") ||
                                                    strstr(mime->value, "truetype") ||
                                                    strstr(mime->value, "opentype"))) ||
                          (name && name->value && (strcasestr(name->value, ".ttf") ||
                                                   strcasestr(name->value, ".otf") ||
                                                   strcasestr(name->value, ".ttc")));
            if (is_font && par->extradata && par->extradata_size > 0) {
                add_attached_font(name && name->value ? name->value : "attachment",
                                  par->extradata, par->extradata_size);
                s_file_fonts++;   /* (the file carries it, whether or not libass already had it) */
            }
            continue;
        }
        if (par->codec_type != AVMEDIA_TYPE_SUBTITLE || s_ntracks >= MAX_TRACKS)
            continue;
        strack *t = &s_tracks[s_ntracks];
        memset(t, 0, sizeof *t);
        t->stream = (int)i;
        t->info.stream = (int)i;
        t->tb = st->time_base;
        copy_meta(t->info.lang, sizeof t->info.lang, st->metadata, "language");
        copy_meta(t->info.title, sizeof t->info.title, st->metadata, "title");
        snprintf(t->info.codec, sizeof t->info.codec, "%s", avcodec_get_name(par->codec_id));
        t->info.bitmap = is_bitmap_codec(par->codec_id);
        t->info.forced = (st->disposition & AV_DISPOSITION_FORCED) != 0 ||
                         (t->info.title[0] && strcasestr(t->info.title, "forced"));
        t->info.is_default = (st->disposition & AV_DISPOSITION_DEFAULT) != 0;
        t->info.hearing_impaired = (st->disposition & AV_DISPOSITION_HEARING_IMPAIRED) != 0 ||
                                   (t->info.title[0] && (strcasestr(t->info.title, "sdh") ||
                                                         strcasestr(t->info.title, "cc")));
        t->info.state = 1;
        if (par->codec_id == AV_CODEC_ID_ASS || par->codec_id == AV_CODEC_ID_SSA) {
            t->ass_raw = 1;
            if ((t->ass = ass_new_track(s_lib)) && par->extradata && par->extradata_size > 0)
                ass_process_codec_private(t->ass, (char *)par->extradata, par->extradata_size);
        } else if (t->info.bitmap) {
            t->dec = open_decoder(par, st->time_base, NULL);
            t->src_w = par->width;
            t->src_h = par->height;
        } else {
            t->dec = open_decoder(par, st->time_base, NULL);
            t->ass = new_text_track();
        }
        if (!t->ass && !t->dec) {
            evo_bt("subs: stream %u (%s) has no decoder", i, t->info.codec);
            continue;
        }
        s_stream_map[i] = s_ntracks++;
        evo_bt("subs: track %d stream %u %s lang=%s title='%s'%s%s", s_ntracks - 1, i,
               t->info.codec, t->info.lang, t->info.title, t->info.forced ? " forced" : "",
               t->info.is_default ? " default" : "");
    }
    /* The language already says which font; after the loop, since a file's
     * font attachments usually come after its subtitle streams. */
    for (int i = 0; i < s_ntracks; i++)
        track_font(&s_tracks[i]);
    pthread_mutex_unlock(&s_lock);
}

void nuvio_subs_close(void)
{
    pthread_mutex_lock(&s_lock);
    /* A track still downloading is freed too: the loader parses into its own
     * copy and drops the result once it sees the session has changed. */
    for (int i = 0; i < s_ntracks; i++)
        free_track(&s_tracks[i]);
    s_ntracks = 0;
    if (!s_loader_busy)
        clear_fonts();   /* else the next close does it */
    s_selected = -1;
    s_delay_ms = 0;
    s_scale = 1.0;
    s_session++;
    for (int i = 0; i < MAX_STREAMS; i++)
        s_stream_map[i] = -1;
    s_last.sel = -2;
    s_last.drew = 0;
    s_last.bmp_start = INT64_MIN;
    s_last.bmp_upscaled = 0;
    s_last.bmp_submitted = 0;
    for (int i = 0; i < 2; i++) {
        ui_image_free(&s_scratch[i]);
        s_scratch_cap[i] = 0;
    }
    pthread_mutex_lock(&s_pgs_lock);
    s_pgs_gen++;
    pgs_free_job(s_pgs_pending);
    s_pgs_pending = NULL;
    pgs_free_result(s_pgs_done);
    s_pgs_done = NULL;
    pthread_mutex_unlock(&s_pgs_lock);
    pthread_mutex_unlock(&s_lock);
}

int nuvio_subs_count(void)
{
    return s_ntracks;
}

int nuvio_subs_track(int i, nuvio_sub_track *out)
{
    int rc = -1;
    pthread_mutex_lock(&s_lock);
    if (i >= 0 && i < s_ntracks) {
        *out = s_tracks[i].info;
        rc = 0;
    }
    pthread_mutex_unlock(&s_lock);
    return rc;
}

int nuvio_subs_track_source(int i, char **url, char **headers, int *stream)
{
    int rc = -1;
    *url = *headers = NULL;
    *stream = -1;
    pthread_mutex_lock(&s_lock);
    if (i >= 0 && i < s_ntracks) {
        const strack *t = &s_tracks[i];
        *url = t->url ? strdup(t->url) : NULL;
        *headers = t->headers ? strdup(t->headers) : NULL;
        *stream = t->stream;
        rc = 0;
    }
    pthread_mutex_unlock(&s_lock);
    return rc;
}

int nuvio_subs_selected(void)
{
    return s_selected;
}

void nuvio_subs_select(int id)
{
    pthread_mutex_lock(&s_lock);
    if (id < 0 || id >= s_ntracks)
        id = -1;
    s_selected = id;                  /* first: track_font reads a system font for the shown track only */
    if (id >= 0) {
        strack *t = &s_tracks[id];
        track_font(t);
        if (t->info.bitmap) {
            /* Bitmap tracks decode only while selected: start clean. */
            free_events(t);
            t->nseen = 0;
            t->need_flush = 1;
        }
    }
    pthread_mutex_unlock(&s_lock);
    evo_bt("subs: selected %d", id);
}

void nuvio_subs_set_delay_ms(int ms)
{
    s_delay_ms = ms;
}

int nuvio_subs_delay_ms(void)
{
    return s_delay_ms;
}

void nuvio_subs_set_scale(double scale)
{
    s_scale = scale > 0.5 && scale < 2.0 ? scale : 1.0;
}

double nuvio_subs_scale(void)
{
    return s_scale;
}

int nuvio_subs_cues(int id, double **start, double **end)
{
    *start = *end = NULL;
    int n = 0;
    pthread_mutex_lock(&s_lock);
    strack *t = (id >= 0 && id < s_ntracks) ? &s_tracks[id] : NULL;
    if (t && t->info.external && t->info.state == 1 && !t->loading && t->ass && t->ass->n_events > 0) {
        const int count = t->ass->n_events;
        double *cs = (double *)malloc(sizeof(double) * (size_t)count);
        double *ce = (double *)malloc(sizeof(double) * (size_t)count);
        if (cs && ce) {
            for (int i = 0; i < count; i++) {
                const ASS_Event *e = &t->ass->events[i];
                if (e->Duration <= 0)
                    continue;
                cs[n] = (double)e->Start / 1000.0;
                ce[n] = (double)(e->Start + e->Duration) / 1000.0;
                n++;
            }
        }
        if (n > 0) {
            *start = cs;
            *end = ce;
        } else {
            free(cs);
            free(ce);
        }
    }
    pthread_mutex_unlock(&s_lock);
    return n;
}

void nuvio_subs_set_style(const nuvio_sub_style *style)
{
    pthread_mutex_lock(&s_lock);
    s_style = *style;
    for (int i = 0; i < s_ntracks; i++)
        if (s_tracks[i].ass && !s_tracks[i].ass_raw)
            apply_style(s_tracks[i].ass);
    s_style_gen++;
    pthread_mutex_unlock(&s_lock);
}

void nuvio_subs_get_style(nuvio_sub_style *out)
{
    *out = s_style;
}

/* ---- packets -------------------------------------------------------------- */

static void add_bitmap_event(strack *t, const AVSubtitle *sub, int64_t start, int64_t end)
{
    /* An event closes the one before it when that had no end of its own. */
    int prev = t->nev - 1;
    while (prev >= 0 && t->ev[prev].start > start)
        prev--;
    if (prev >= 0 && t->ev[prev].start == start && sub->num_rects > 0)
        return;               /* still held: a seek back read it again */
    if (prev >= 0 && t->ev[prev].end == INT64_MAX)
        t->ev[prev].end = start;
    if (sub->num_rects == 0)
        return;               /* a clear: only ends the previous one */
    if (t->nev == t->capev) {
        int cap = t->capev ? t->capev * 2 : 64;
        bmp_event *n = (bmp_event *)realloc(t->ev, (size_t)cap * sizeof *n);
        if (!n)
            return;
        t->ev = n;
        t->capev = cap;
    }
    bmp_event *e = &t->ev[t->nev];
    e->start = start;
    e->end = end;
    e->n = 0;
    e->r = (bmp_rect *)calloc(sub->num_rects, sizeof *e->r);
    if (!e->r)
        return;
    for (unsigned k = 0; k < sub->num_rects; k++) {
        const AVSubtitleRect *r = sub->rects[k];
        if (r->type != SUBTITLE_BITMAP || r->w <= 0 || r->h <= 0 || !r->data[0] || !r->data[1])
            continue;
        const uint32_t *pal = (const uint32_t *)r->data[1];
        /* Tight alpha-bbox crop so empty padding isn't stored, uploaded, or upscaled. */
        int x0 = r->w, y0 = r->h, x1 = -1, y1 = -1;
        for (int y = 0; y < r->h; y++) {
            const uint8_t *src = r->data[0] + (size_t)y * r->linesize[0];
            for (int x = 0; x < r->w; x++) {
                if ((pal[src[x]] >> 24) != 0) {
                    if (x < x0) x0 = x;
                    if (x > x1) x1 = x;
                    if (y < y0) y0 = y;
                    if (y > y1) y1 = y;
                }
            }
        }
        if (x1 < x0 || y1 < y0)
            continue;
        const int cw = x1 - x0 + 1;
        const int ch = y1 - y0 + 1;
        bmp_rect *br = &e->r[e->n];
        const size_t need = (size_t)cw * (size_t)ch * 4;
        if (t->bytes + need > BITMAP_CAP)
            continue;         /* over the cap: this cue is not shown */
        if (ui_image_alloc(&br->img, cw, ch) != 0)
            continue;
        t->bytes += need;
        for (int y = 0; y < ch; y++) {
            const uint8_t *src = r->data[0] + (size_t)(y0 + y) * r->linesize[0] + x0;
            uint32_t *dst = br->img.px + (size_t)y * cw;
            for (int x = 0; x < cw; x++) {
                const uint32_t c = pal[src[x]];          /* 0xAARRGGBB */
                const uint32_t a = c >> 24;
                const uint32_t rr = ((c >> 16) & 0xff) * a / 255;
                const uint32_t gg = ((c >> 8) & 0xff) * a / 255;
                const uint32_t bb = (c & 0xff) * a / 255;
                dst[x] = rr | (gg << 8) | (bb << 16) | (a << 24);
            }
        }
        br->x = r->x + x0;
        br->y = r->y + y0;
        e->n++;
    }
    if (e->n == 0) {
        free(e->r);
        return;
    }
    /* Keep events ordered by start (packets arrive in order except after a seek). */
    t->nev++;
    for (int i = t->nev - 1; i > 0 && t->ev[i - 1].start > t->ev[i].start; i--) {
        bmp_event tmp = t->ev[i];
        t->ev[i] = t->ev[i - 1];
        t->ev[i - 1] = tmp;
    }
}

/* Feeds one packet to a track. Caller holds s_lock. */
static void feed(strack *t, const AVPacket *pkt, AVRational tb, int64_t offset_ms)
{
    int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
    if (pts == AV_NOPTS_VALUE)
        return;
    const int64_t start = av_rescale_q(pts, tb, (AVRational){1, 1000}) + offset_ms;
    int64_t dur = pkt->duration > 0 ? av_rescale_q(pkt->duration, tb, (AVRational){1, 1000}) : 0;

    /* Matroska ASS carries a ReadOrder that libass de-duplicates by itself;
     * several events may share one start time, so no time-based check. */
    if (!t->ass_raw && seen_before(t, start, pkt->data, pkt->size))
        return;

    if (t->ass_raw && t->ass) {
        if (pkt->data && pkt->size > 0)
            process_chunk(t, (const char *)pkt->data, pkt->size, start, dur > 0 ? dur : 5000);
        return;
    }
    if (!t->dec)
        return;
    if (t->need_flush) {
        avcodec_flush_buffers(t->dec);
        t->need_flush = 0;
    }
    AVSubtitle sub;
    int got = 0;
    memset(&sub, 0, sizeof sub);
    if (avcodec_decode_subtitle2(t->dec, &sub, &got, (AVPacket *)pkt) < 0 || !got)
        return;
    const int64_t s0 = start + sub.start_display_time;
    int64_t end = INT64_MAX;
    if (sub.end_display_time > sub.start_display_time && sub.end_display_time != UINT32_MAX)
        end = start + sub.end_display_time;
    else if (dur > 0)
        end = start + dur;

    if (t->info.bitmap) {
        add_bitmap_event(t, &sub, s0, end);
    } else if (t->ass) {
        for (unsigned k = 0; k < sub.num_rects; k++) {
            const AVSubtitleRect *r = sub.rects[k];
            if (r->type == SUBTITLE_ASS && r->ass) {
                const int before = t->ass->n_events;
                process_chunk(t, r->ass, (int)strlen(r->ass), s0,
                              end == INT64_MAX ? 4000 : end - s0);
                if (t->ass->n_events > before)
                    merge_same_time(t->ass);
            }
        }
    }
    avsubtitle_free(&sub);
}

void nuvio_subs_on_packet(AVFormatContext *fmt, const AVPacket *pkt)
{
    (void)fmt;
    if (!pkt || pkt->stream_index < 0 || pkt->stream_index >= MAX_STREAMS)
        return;
    const int id = s_stream_map[pkt->stream_index];
    if (id < 0)
        return;
    pthread_mutex_lock(&s_lock);
    strack *t = &s_tracks[id];
    /* Text tracks all keep their cues; a bitmap track decodes only while shown. */
    if (id < s_ntracks && (!t->info.bitmap || id == s_selected))
        feed(t, pkt, t->tb, 0);
    pthread_mutex_unlock(&s_lock);
}

void nuvio_subs_on_seek(void)
{
    pthread_mutex_lock(&s_lock);
    /* Only bitmap decoders keep state across packets (PGS display sets).
     * Their cues are taken again: the render drops those long past, and
     * add_bitmap_event skips the ones it still holds. */
    for (int i = 0; i < s_ntracks; i++)
        if (s_tracks[i].dec && s_tracks[i].info.bitmap) {
            s_tracks[i].need_flush = 1;
            s_tracks[i].nseen = 0;
        }
    pthread_mutex_unlock(&s_lock);
}

/* ---- external subtitles -------------------------------------------------- */

static int valid_utf8(const uint8_t *p, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint8_t c = p[i];
        int len = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 0;
        if (!len || i + len > n)
            return 0;
        for (int k = 1; k < len; k++)
            if ((p[i + k] & 0xc0) != 0x80)
                return 0;
        i += len;
    }
    return 1;
}

/* The likely legacy code page for a subtitle that is not UTF-8. */
static const char *charset_for(const char *lang)
{
    static const struct { const char *l; const char *cs; } k[] = {
        {"ar", "CP1256"}, {"fa", "CP1256"}, {"ur", "CP1256"},
        {"ru", "CP1251"}, {"uk", "CP1251"}, {"bg", "CP1251"}, {"sr", "CP1251"}, {"mk", "CP1251"},
        {"be", "CP1251"},
        {"el", "CP1253"}, {"he", "CP1255"}, {"iw", "CP1255"}, {"tr", "CP1254"},
        {"pl", "CP1250"}, {"cs", "CP1250"}, {"sk", "CP1250"}, {"hu", "CP1250"}, {"ro", "CP1250"},
        {"hr", "CP1250"}, {"sl", "CP1250"}, {"bs", "CP1250"},
        {"lt", "CP1257"}, {"lv", "CP1257"}, {"et", "CP1257"},
        {"vi", "CP1258"}, {"th", "CP874"},
        {"zh", "GB18030"}, {"ja", "SHIFT_JIS"}, {"ko", "CP949"},
    };
    for (unsigned i = 0; lang && i < sizeof k / sizeof k[0]; i++)
        if (!strncasecmp(lang, k[i].l, 2))
            return k[i].cs;
    return "CP1252";
}

typedef struct membuf {
    const uint8_t *p;
    size_t n, pos;
} membuf;

static int mem_read(void *opaque, uint8_t *buf, int size)
{
    membuf *m = (membuf *)opaque;
    size_t left = m->n - m->pos;
    if (!left)
        return AVERROR_EOF;
    if ((size_t)size > left)
        size = (int)left;
    memcpy(buf, m->p + m->pos, (size_t)size);
    m->pos += (size_t)size;
    return size;
}

static int64_t mem_seek(void *opaque, int64_t off, int whence)
{
    membuf *m = (membuf *)opaque;
    if (whence == AVSEEK_SIZE)
        return (int64_t)m->n;
    int64_t base = whence == SEEK_CUR ? (int64_t)m->pos : whence == SEEK_END ? (int64_t)m->n : 0;
    int64_t np = base + off;
    if (np < 0 || np > (int64_t)m->n)
        return -1;
    m->pos = (size_t)np;
    return np;
}

static uint8_t *download(const char *url, const char *headers, size_t *len)
{
    AVIOContext *io = NULL;
    AVDictionary *o = NULL;
    uint8_t *buf = NULL;
    size_t got = 0, cap = 0;
    *len = 0;
    av_dict_set(&o, "rw_timeout", "15000000", 0);
    av_dict_set(&o, "user_agent", "Mozilla/5.0 (PlayStation 5) NuvioPS5", 0);
    if (headers && *headers)
        av_dict_set(&o, "headers", headers, 0);
    if (avio_open2(&io, url, AVIO_FLAG_READ, NULL, &o) < 0) {
        av_dict_free(&o);
        return NULL;
    }
    av_dict_free(&o);
    for (;;) {
        if (got + 65536 > cap) {
            size_t nc = cap ? cap * 2 : 128 * 1024;
            if (nc > 24 * 1024 * 1024) break;
            uint8_t *nb = (uint8_t *)realloc(buf, nc + 1);
            if (!nb) break;
            buf = nb;
            cap = nc;
        }
        int r = avio_read(io, buf + got, (int)(cap - got));
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    avio_closep(&io);
    if (!got) {
        free(buf);
        return NULL;
    }
    *len = got;
    return buf;
}

/* gzip / zlib -> plain bytes (OpenSubtitles serves .gz). */
static uint8_t *gunzip(const uint8_t *in, size_t n, size_t *out_len)
{
    z_stream z;
    memset(&z, 0, sizeof z);
    if (inflateInit2(&z, 15 + 32) != Z_OK)
        return NULL;
    size_t cap = n < ((size_t)16 << 20) ? n * 4 + 65536 : (size_t)64 << 20, got = 0;
    uint8_t *out = (uint8_t *)malloc(cap + 1);
    z.next_in = (Bytef *)in;
    z.avail_in = (uInt)n;
    int rc = Z_OK;
    while (out && rc == Z_OK) {
        if (got == cap) {
            if (cap * 2 > (size_t)64 << 20) {   /* no subtitle is that big: a gzip bomb */
                free(out);
                out = NULL;
                break;
            }
            uint8_t *nb = (uint8_t *)realloc(out, cap * 2 + 1);
            if (!nb) { free(out); out = NULL; break; }
            out = nb;
            cap *= 2;
        }
        z.next_out = out + got;
        z.avail_out = (uInt)(cap - got);
        rc = inflate(&z, Z_NO_FLUSH);
        got = cap - z.avail_out;
    }
    inflateEnd(&z);
    if (!out || rc != Z_STREAM_END) {
        free(out);
        return NULL;
    }
    *out_len = got;
    return out;
}

/* Loads one external track into a fresh libass track (or bitmap events). */
static int load_external(strack *t, const char *url, const char *headers)
{
    size_t n = 0;
    uint8_t *data = download(url, headers, &n);
    if (!data)
        return -1;
    if (n > 2 && data[0] == 0x1f && data[1] == 0x8b) {
        size_t m = 0;
        uint8_t *plain = gunzip(data, n, &m);
        free(data);
        if (!plain)
            return -1;
        data = plain;
        n = m;
    }
    const char *charenc = NULL;
    const int bom16 = n > 2 && ((data[0] == 0xff && data[1] == 0xfe) || (data[0] == 0xfe && data[1] == 0xff));
    if (!bom16 && !valid_utf8(data, n))
        charenc = charset_for(t->info.lang);

    membuf mb = {data, n, 0};
    uint8_t *iobuf = (uint8_t *)av_malloc(32768);
    AVIOContext *pb = iobuf ? avio_alloc_context(iobuf, 32768, 0, &mb, mem_read, NULL, mem_seek) : NULL;
    AVFormatContext *fmt = avformat_alloc_context();
    int rc = -1;
    if (!pb || !fmt) {
        if (!pb)
            av_free(iobuf);                /* else pb owns it, freed at out */
        goto out;
    }
    fmt->pb = pb;
    if (avformat_open_input(&fmt, NULL, NULL, NULL) < 0) {
        fmt = NULL;
        goto out;
    }
    avformat_find_stream_info(fmt, NULL);
    int si = av_find_best_stream(fmt, AVMEDIA_TYPE_SUBTITLE, -1, -1, NULL, 0);
    if (si < 0)
        goto out;
    AVStream *st = fmt->streams[si];
    const enum AVCodecID cid = st->codecpar->codec_id;
    t->tb = st->time_base;
    snprintf(t->info.codec, sizeof t->info.codec, "%s", avcodec_get_name(cid));
    t->info.bitmap = is_bitmap_codec(cid);
    /* Under s_lock: a [Fonts] section adds its fonts to s_lib, which the
     * player thread's ass_render_frame reads (and new_text_track reads s_style).
     * The caller does not hold it here. */
    pthread_mutex_lock(&s_lock);
    if (cid == AV_CODEC_ID_ASS || cid == AV_CODEC_ID_SSA) {
        t->ass_raw = 1;
        t->ass = ass_new_track(s_lib);
        if (t->ass && st->codecpar->extradata)
            ass_process_codec_private(t->ass, (char *)st->codecpar->extradata,
                                      st->codecpar->extradata_size);
    } else {
        t->dec = open_decoder(st->codecpar, st->time_base, charenc);
        if (!t->info.bitmap)
            t->ass = new_text_track();
        t->src_w = st->codecpar->width;
        t->src_h = st->codecpar->height;
    }
    pthread_mutex_unlock(&s_lock);
    if (!t->ass && !t->dec)
        goto out;
    AVPacket *pkt = av_packet_alloc();
    int events = 0;
    while (pkt && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == si) {
            feed(t, pkt, st->time_base, 0);
            events++;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    if (t->dec && !t->info.bitmap)
        avcodec_free_context(&t->dec);     /* everything is in the libass track now */
    rc = events > 0 ? 0 : -1;
    evo_bt("subs: external %s %s, %d cues%s%s", rc == 0 ? "ok" : "EMPTY", t->info.codec, events,
           charenc ? " charset=" : "", charenc ? charenc : "");
out:
    if (fmt)
        avformat_close_input(&fmt);
    if (pb) {
        av_freep(&pb->buffer);
        avio_context_free(&pb);
    }
    free(data);
    return rc;
}

static void *ext_loader(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&s_lock);
        int id = -1;
        while (id < 0) {
            for (int i = 0; i < s_ntracks; i++)
                if (s_tracks[i].info.external && s_tracks[i].info.state == 0 && !s_tracks[i].loading) {
                    id = i;
                    break;
                }
            if (id < 0)
                pthread_cond_wait(&s_ext_cond, &s_lock);
        }
        const int session = s_session;
        strack work;
        memset(&work, 0, sizeof work);
        work.info = s_tracks[id].info;
        work.stream = -1;
        char *url = strdup(s_tracks[id].url ? s_tracks[id].url : "");
        char *headers = s_tracks[id].headers ? strdup(s_tracks[id].headers) : NULL;
        s_tracks[id].loading = 1;
        s_loader_busy = 1;
        pthread_mutex_unlock(&s_lock);

        /* Parsed outside the lock into a private track, then swapped in. */
        const int rc = url ? load_external(&work, url, headers) : -1;
        free(url);
        free(headers);

        pthread_mutex_lock(&s_lock);
        s_loader_busy = 0;
        strack *t = &s_tracks[id];
        if (session != s_session) {
            free_track(&work);             /* the playback it belonged to is over */
        } else {
            t->loading = 0;
            if (rc == 0) {
                char *u = t->url, *h = t->headers;
                nuvio_sub_track info = t->info;
                *t = work;
                t->url = u;
                t->headers = h;
                snprintf(info.codec, sizeof info.codec, "%s", work.info.codec);
                info.bitmap = work.info.bitmap;
                info.state = 1;
                t->info = info;
                if (s_selected == id) {
                    track_font(t);        /* the cues are in now */
                }
            } else {
                free_track(&work);
                t->info.state = -1;
            }
        }
        pthread_mutex_unlock(&s_lock);
    }
    return NULL;
}

int nuvio_subs_add_external(const char *url, const char *lang, const char *label,
                            const char *headers)
{
    int id = -1;
    if (!url || !*url)
        return -1;
    pthread_mutex_lock(&s_lock);
    if (!s_loader_up) {
        pthread_t th;
        if (pthread_create(&th, NULL, ext_loader, NULL) == 0) {
            pthread_detach(th);
            s_loader_up = 1;
        }
    }
    if (s_ntracks < MAX_TRACKS) {
        id = s_ntracks++;
        strack *t = &s_tracks[id];
        memset(t, 0, sizeof *t);
        t->stream = -1;
        t->info.stream = -1;
        t->info.external = 1;
        t->info.state = 0;
        snprintf(t->info.lang, sizeof t->info.lang, "%s", lang ? lang : "");
        snprintf(t->info.title, sizeof t->info.title, "%s", label ? label : "");
        snprintf(t->info.codec, sizeof t->info.codec, "%s", "external");
        t->url = strdup(url);
        t->headers = headers && *headers ? strdup(headers) : NULL;
        pthread_cond_signal(&s_ext_cond);
    }
    pthread_mutex_unlock(&s_lock);
    return id;
}

/* ---- rendering ------------------------------------------------------------ */

static float pgs_bicubic(float x)
{
    static const float a = -0.75f;
    x = fabsf(x);
    if (x < 1.0f)
        return (a + 2.0f) * x * x * x - (a + 3.0f) * x * x + 1.0f;
    if (x < 2.0f)
        return a * x * x * x - 5.0f * a * x * x + 8.0f * a * x - 4.0f * a;
    return 0.0f;
}

static int pgs_reserve(uint32_t **buf, size_t *cap, size_t bytes)
{
    if (bytes <= *cap)
        return 0;
    uint32_t *nb = (uint32_t *)realloc(*buf, bytes);
    if (!nb)
        return -1;
    *buf = nb;
    *cap = bytes;
    return 0;
}

static inline uint32_t pgs_pack_clamped(float v[4])
{
    int c[4];
    for (int k = 0; k < 4; k++) {
        int iv = (int)lrintf(v[k]);
        c[k] = iv < 0 ? 0 : (iv > 255 ? 255 : iv);
    }
    /* Keep valid premultiplied RGBA (r, g, b <= a). */
    if (c[0] > c[3]) c[0] = c[3];
    if (c[1] > c[3]) c[1] = c[3];
    if (c[2] > c[3]) c[2] = c[3];
    return (uint32_t)c[0] | ((uint32_t)c[1] << 8) | ((uint32_t)c[2] << 16) | ((uint32_t)c[3] << 24);
}

static inline float pgs_edge_key(uint32_t p)
{
    const float r = (float)(p & 0xffu);
    const float g = (float)((p >> 8) & 0xffu);
    const float b = (float)((p >> 16) & 0xffu);
    const float a = (float)(p >> 24);
    return 0.5f * (0.299f * r + 0.587f * g + 0.114f * b + a);
}

static inline void pgs_bilerp(const uint32_t *img, int w, int h, float x, float y, float out[4])
{
    if (x < 0.0f) x = 0.0f;
    else if (x > (float)(w - 1)) x = (float)(w - 1);
    if (y < 0.0f) y = 0.0f;
    else if (y > (float)(h - 1)) y = (float)(h - 1);
    const int x0 = (int)x, y0 = (int)y;
    const int x1 = x0 + 1 < w ? x0 + 1 : x0;
    const int y1 = y0 + 1 < h ? y0 + 1 : y0;
    const float fx = x - (float)x0, fy = y - (float)y0;
    const float w00 = (1.0f - fx) * (1.0f - fy);
    const float w10 = fx * (1.0f - fy);
    const float w01 = (1.0f - fx) * fy;
    const float w11 = fx * fy;
    const uint32_t p00 = img[(size_t)y0 * (size_t)w + (size_t)x0];
    const uint32_t p10 = img[(size_t)y0 * (size_t)w + (size_t)x1];
    const uint32_t p01 = img[(size_t)y1 * (size_t)w + (size_t)x0];
    const uint32_t p11 = img[(size_t)y1 * (size_t)w + (size_t)x1];
    for (int ch = 0; ch < 4; ch++) {
        const int sh = ch * 8;
        out[ch] = (float)((p00 >> sh) & 0xffu) * w00 +
                  (float)((p10 >> sh) & 0xffu) * w10 +
                  (float)((p01 >> sh) & 0xffu) * w01 +
                  (float)((p11 >> sh) & 0xffu) * w11;
    }
}

/* One-time upscale for 1080p Blu-ray PGS bitmaps on 4K panels:
 *   1. Radial 2D (EWA) bicubic (a = -0.75) with local 2x2 anti-ringing clamp,
 *      avoiding the diagonal staircase bias of separable 1D filtering.
 *   2. Directional contour pass using a single shared luma+alpha Sobel edge
 *      frame: smooths along the tangent (-ny, nx) to erase curve/diagonal
 *      jaggies (guarded at corners so sharp glyph tips stay crisp) while
 *      sharpening across the normal (nx, ny), clamped to 3x3 [min, max].
 * Caller frees `out`. Runs on the background PGS worker with its own mid buffer. */
static float s_bicubic_d2_lut[1025];
static int   s_bicubic_d2_ready;

static inline float pgs_bicubic_d2(float d2)
{
    if (d2 >= 4.0f)
        return 0.0f;
    if (d2 <= 0.0f)
        return 1.0f;
    const float f = d2 * 256.0f;
    const int i = (int)f;
    const float t = f - (float)i;
    return s_bicubic_d2_lut[i] + (s_bicubic_d2_lut[i + 1] - s_bicubic_d2_lut[i]) * t;
}

static void pgs_init_luts(void)
{
    if (s_bicubic_d2_ready)
        return;
    for (int i = 0; i <= 1024; i++)
        s_bicubic_d2_lut[i] = pgs_bicubic(sqrtf((float)i * (1.0f / 256.0f)));
    s_bicubic_d2_ready = 1;
}

static int pgs_upscale_sharp(const ui_image *src, int out_w, int out_h,
                             uint32_t **mid_buf, size_t *mid_cap, ui_image *out)
{
    memset(out, 0, sizeof *out);
    if (!src || !src->px || src->w < 2 || src->h < 2 || out_w <= 0 || out_h <= 0)
        return -1;
    const size_t out_bytes = (size_t)out_w * (size_t)out_h * 4u;
    if (pgs_reserve(mid_buf, mid_cap, out_bytes) != 0 ||
        ui_image_alloc(out, out_w, out_h) != 0)
        return -1;
    uint32_t *mid = *mid_buf;

    pgs_init_luts();
    static int s_ewa2x_ready = 0;
    static float s_ewa2x[2][2][16];
    if (!s_ewa2x_ready) {
        for (int py = 0; py < 2; py++) {
            const float fy = py ? 0.75f : 0.25f;
            for (int px = 0; px < 2; px++) {
                const float fx = px ? 0.75f : 0.25f;
                float sum = 0.0f;
                for (int ky = -1; ky <= 2; ky++)
                    for (int kx = -1; kx <= 2; kx++) {
                        const float dx = fx - (float)kx, dy = fy - (float)ky;
                        const float wt = pgs_bicubic_d2(dx * dx + dy * dy);
                        s_ewa2x[py][px][(ky + 1) * 4 + (kx + 1)] = wt;
                        sum += wt;
                    }
                const float norm = sum != 0.0f ? 1.0f / sum : 1.0f;
                for (int i = 0; i < 16; i++)
                    s_ewa2x[py][px][i] *= norm;
            }
        }
        s_ewa2x_ready = 1;
    }

    const int is_2x = out_w == src->w * 2 && out_h == src->h * 2;
    const float inv_x = (float)src->w / (float)out_w;
    const float inv_y = (float)src->h / (float)out_h;
    const int sw = src->w, sh = src->h;
    for (int y = 0; y < out_h; y++) {
        const float uy = ((float)y + 0.5f) * inv_y - 0.5f;
        const int by = (int)floorf(uy);
        const float fy = uy - (float)by;
        const int y_phase = y & 1 ? 0 : 1;
        uint32_t *dr = mid + (size_t)y * (size_t)out_w;
        int ys[4];
        for (int ky = 0; ky < 4; ky++) {
            int yy = by - 1 + ky;
            ys[ky] = yy < 0 ? 0 : (yy >= sh ? sh - 1 : yy);
        }
        float dy2[4];
        for (int ky = -1; ky <= 2; ky++) {
            const float ddy = fy - (float)ky;
            dy2[ky + 1] = ddy * ddy;
        }
        for (int x = 0; x < out_w; x++) {
            const float ux = ((float)x + 0.5f) * inv_x - 0.5f;
            const int bx = (int)floorf(ux);
            const float fx = ux - (float)bx;
            int xs[4];
            for (int kx = 0; kx < 4; kx++) {
                int xx = bx - 1 + kx;
                xs[kx] = xx < 0 ? 0 : (xx >= sw ? sw - 1 : xx);
            }
            const float *tab = NULL;
            float local_w[16];
            if (is_2x) {
                tab = s_ewa2x[y_phase][x & 1 ? 0 : 1];
            } else {
                float dx2[4];
                for (int kx = -1; kx <= 2; kx++) {
                    const float ddx = fx - (float)kx;
                    dx2[kx + 1] = ddx * ddx;
                }
                float sum = 0.0f;
                for (int ky = 0; ky < 4; ky++)
                    for (int kx = 0; kx < 4; kx++) {
                        const float wt = pgs_bicubic_d2(dx2[kx] + dy2[ky]);
                        local_w[ky * 4 + kx] = wt;
                        sum += wt;
                    }
                const float norm = sum != 0.0f ? 1.0f / sum : 1.0f;
                for (int i = 0; i < 16; i++)
                    local_w[i] *= norm;
                tab = local_w;
            }
            float v[4] = {0, 0, 0, 0};
            uint32_t lo[4] = {255, 255, 255, 255};
            uint32_t hi[4] = {0, 0, 0, 0};
            for (int ky = 0; ky < 4; ky++) {
                const uint32_t *sr = src->px + (size_t)ys[ky] * (size_t)sw;
                const int inner_y = (ky == 1 || ky == 2);
                for (int kx = 0; kx < 4; kx++) {
                    const float wt = tab[ky * 4 + kx];
                    const uint32_t p = sr[xs[kx]];
                    if (wt != 0.0f) {
                        v[0] += (float)(p & 0xffu) * wt;
                        v[1] += (float)((p >> 8) & 0xffu) * wt;
                        v[2] += (float)((p >> 16) & 0xffu) * wt;
                        v[3] += (float)(p >> 24) * wt;
                    }
                    if (inner_y && (kx == 1 || kx == 2)) {
                        for (int ch = 0; ch < 4; ch++) {
                            const uint32_t c = (p >> (ch * 8)) & 0xffu;
                            if (c < lo[ch]) lo[ch] = c;
                            if (c > hi[ch]) hi[ch] = c;
                        }
                    }
                }
            }
            for (int ch = 0; ch < 4; ch++) {
                if (v[ch] < (float)lo[ch]) v[ch] = (float)lo[ch];
                else if (v[ch] > (float)hi[ch]) v[ch] = (float)hi[ch];
            }
            dr[x] = pgs_pack_clamped(v);
        }
    }

    /* Directional tangent-smoothing + normal-sharpening pass (zero halos). */
    static const float kTan = 0.55f;
    static const float kNorm = 0.50f;
    for (int y = 0; y < out_h; y++) {
        const int ym = y > 0 ? y - 1 : 0;
        const int yp = y + 1 < out_h ? y + 1 : out_h - 1;
        const uint32_t *ra = mid + (size_t)ym * (size_t)out_w;
        const uint32_t *rb = mid + (size_t)y * (size_t)out_w;
        const uint32_t *rc = mid + (size_t)yp * (size_t)out_w;
        uint32_t *dr = out->px + (size_t)y * (size_t)out_w;
        for (int x = 0; x < out_w; x++) {
            const int xl = x > 0 ? x - 1 : 0;
            const int xr = x + 1 < out_w ? x + 1 : out_w - 1;
            const uint32_t nb[9] = {ra[xl], ra[x], ra[xr], rb[xl], rb[x], rb[xr], rc[xl], rc[x], rc[xr]};
            const uint32_t center = nb[4];
            int flat = 1;
            for (int i = 0; i < 9; i++)
                if (nb[i] != center) { flat = 0; break; }
            if (flat) {
                dr[x] = center;
                continue;
            }
            const float k0 = pgs_edge_key(nb[0]), k1 = pgs_edge_key(nb[1]), k2 = pgs_edge_key(nb[2]);
            const float k3 = pgs_edge_key(nb[3]), k4 = pgs_edge_key(nb[4]), k5 = pgs_edge_key(nb[5]);
            const float k6 = pgs_edge_key(nb[6]), k7 = pgs_edge_key(nb[7]), k8 = pgs_edge_key(nb[8]);
            const float gx = (k2 + 2.0f * k5 + k8) - (k0 + 2.0f * k3 + k6);
            const float gy = (k6 + 2.0f * k7 + k8) - (k0 + 2.0f * k1 + k2);
            const float mag2 = gx * gx + gy * gy;
            if (mag2 < 256.0f) {
                dr[x] = center;
                continue;
            }
            const float inv_mag = 1.0f / sqrtf(mag2);
            const float nx = gx * inv_mag, ny = gy * inv_mag;
            const float tx = -ny, ty = nx;
            float tm[4], tp[4], nm[4], np[4];
            pgs_bilerp(mid, out_w, out_h, (float)x - tx, (float)y - ty, tm);
            pgs_bilerp(mid, out_w, out_h, (float)x + tx, (float)y + ty, tp);
            pgs_bilerp(mid, out_w, out_h, (float)x - nx, (float)y - ny, nm);
            pgs_bilerp(mid, out_w, out_h, (float)x + nx, (float)y + ny, np);
            const float tm_k = 0.5f * (0.299f * tm[0] + 0.587f * tm[1] + 0.114f * tm[2] + tm[3]);
            const float tp_k = 0.5f * (0.299f * tp[0] + 0.587f * tp[1] + 0.114f * tp[2] + tp[3]);
            float guard = 1.0f - fabsf(tm_k + tp_k - 2.0f * k4) * (1.0f / 200.0f);
            if (guard < 0.0f) guard = 0.0f;
            const float kt = kTan * guard;
            float v[4];
            for (int ch = 0; ch < 4; ch++) {
                const int sh = ch * 8;
                const float cval = (float)((center >> sh) & 0xffu);
                uint32_t mn = (center >> sh) & 0xffu, mx = mn;
                for (int i = 0; i < 9; i++) {
                    const uint32_t p = (nb[i] >> sh) & 0xffu;
                    if (p < mn) mn = p;
                    if (p > mx) mx = p;
                }
                float val = cval + kt * (0.5f * (tm[ch] + tp[ch]) - cval) +
                            kNorm * (cval - 0.5f * (nm[ch] + np[ch]));
                if (val < (float)mn) val = (float)mn;
                else if (val > (float)mx) val = (float)mx;
                v[ch] = val;
            }
            dr[x] = pgs_pack_clamped(v);
        }
    }
    return 0;
}

static void *pgs_worker(void *arg)
{
    (void)arg;
    uint32_t *mid = NULL;
    size_t mid_cap = 0;
    for (;;) {
        pthread_mutex_lock(&s_pgs_lock);
        while (!s_pgs_pending)
            pthread_cond_wait(&s_pgs_cond, &s_pgs_lock);
        pgs_job *job = s_pgs_pending;
        s_pgs_pending = NULL;
        pthread_mutex_unlock(&s_pgs_lock);

        pgs_result *res = (pgs_result *)calloc(1, sizeof *res);
        if (res) {
            res->session = job->session;
            res->sel = job->sel;
            res->gen = job->gen;
            res->ev_start = job->ev_start;
            res->panel_w = job->panel_w;
            res->panel_h = job->panel_h;
            res->dst = job->dst;
            res->n = job->n;
            res->rects = (pgs_result_rect *)calloc((size_t)job->n, sizeof *res->rects);
        }
        int ok = res && res->rects;
        int cancelled = 0;
        if (ok) {
            for (int k = 0; k < job->n; k++) {
                pthread_mutex_lock(&s_pgs_lock);
                cancelled = job->gen != s_pgs_gen;
                pthread_mutex_unlock(&s_pgs_lock);
                if (cancelled)
                    break;
                const pgs_job_rect *jr = &job->rects[k];
                pgs_result_rect *rr = &res->rects[k];
                rr->dst_x = jr->dst_x;
                rr->dst_y = jr->dst_y;
                rr->dst_w = jr->dst_w;
                rr->dst_h = jr->dst_h;
                if (jr->want_upscale &&
                    pgs_upscale_sharp(&jr->src, jr->out_w, jr->out_h, &mid, &mid_cap, &rr->img) == 0) {
                    rr->out_w = jr->out_w;
                    rr->out_h = jr->out_h;
                    rr->dst_x = floorf(jr->dst_x + 0.5f);
                    rr->dst_y = floorf(jr->dst_y + 0.5f);
                    rr->dst_w = (float)jr->out_w;
                    rr->dst_h = (float)jr->out_h;
                    rr->sharp = 1;
                    rr->valid = 1;
                } else {
                    rr->img = jr->src;
                    job->rects[k].src.px = NULL;   /* ownership moved */
                    rr->out_w = rr->img.w;
                    rr->out_h = rr->img.h;
                    rr->sharp = jr->exact_sharp;
                    rr->valid = rr->img.px != NULL;
                }
            }
        }
        const unsigned job_gen = job->gen;
        pgs_free_job(job);
        pthread_mutex_lock(&s_pgs_lock);
        if (ok && !cancelled && job_gen == s_pgs_gen) {
            pgs_free_result(s_pgs_done);
            s_pgs_done = res;
            res = NULL;
        }
        pthread_mutex_unlock(&s_pgs_lock);
        pgs_free_result(res);
    }
    free(mid);
    return NULL;
}

static int ensure_scratch(int idx, int w, int h)
{
    if (w <= 0 || h <= 0)
        return -1;
    const size_t need = (size_t)w * (size_t)h * 4u;
    if (need > s_scratch_cap[idx]) {
        uint32_t *nb = (uint32_t *)realloc(s_scratch[idx].px, need);
        if (!nb)
            return -1;
        s_scratch[idx].px = nb;
        s_scratch_cap[idx] = need;
    }
    s_scratch[idx].w = w;
    s_scratch[idx].h = h;
    memset(s_scratch[idx].px, 0, need);
    return 0;
}

typedef struct sub_box {
    int x0, y0, x1, y1;
} sub_box;

static void box_grow(sub_box *b, int x0, int y0, int x1, int y1, int max_w, int max_h)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > max_w) x1 = max_w;
    if (y1 > max_h) y1 = max_h;
    if (x1 <= x0 || y1 <= y0)
        return;
    if (b->x1 <= b->x0) {
        *b = (sub_box){x0, y0, x1, y1};
        return;
    }
    if (x0 < b->x0) b->x0 = x0;
    if (y0 < b->y0) b->y0 = y0;
    if (x1 > b->x1) b->x1 = x1;
    if (y1 > b->y1) b->y1 = y1;
}

static void blend_ass_band(ui_canvas *c, const ASS_Image *img, int ox, int oy,
                           int split, int mid2, int band)
{
    for (; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0)
            continue;
        const uint32_t col = img->color;                /* RRGGBBAA, AA = transparency */
        const uint32_t a = 255 - (col & 0xff);
        if (!a)
            continue;
        if (split) {
            const int cy2 = img->dst_y + (img->dst_y + img->h);
            if ((cy2 < mid2 ? 0 : 1) != band)
                continue;
        }
        ui_mask m = {img->bitmap, img->w, img->h, img->stride};
        ui_draw_mask(c, &m, img->dst_x - ox, img->dst_y - oy, (a << 24) | (col >> 8));
    }
}

int nuvio_subs_render_gpu(int64_t pts_us, nuvio_rect v, float lift,
                          int panel_w, int panel_h,
                          nuvio_sub_upload_fn upload, void *ctx)
{
    if (!upload || panel_w <= 0 || panel_h <= 0)
        return 0;
    pthread_mutex_lock(&s_lock);
    const int sel = s_selected;
    strack *t = (sel >= 0 && sel < s_ntracks) ? &s_tracks[sel] : NULL;
    const int ready = t && t->info.state == 1 && !t->loading && (s_rend || !t->ass);   /* bitmaps need no libass */
    /* A track nothing tagged with a language: once its cues are there, the
     * first ones decide the font (see track_font). */
    if (ready && !t->font_done)
        track_font(t);
    const int layout_changed = s_last.sel != sel || s_last.video.x != v.x || s_last.video.y != v.y ||
                               s_last.video.w != v.w || s_last.video.h != v.h ||
                               (t && t->ass && s_last.lift != lift) || s_last.style_gen != s_style_gen ||
                               s_last.canvas_w != panel_w || s_last.canvas_h != panel_h;
    int changed = 0;

    if (!ready) {
        if (s_last.drew || layout_changed) {
            if (upload(ctx, NULL, 0, 1)) {
                changed = s_last.drew;
                s_last.drew = 0;
                s_last.bmp_start = INT64_MIN;
                s_last.bmp_upscaled = 0;
                s_last.bmp_submitted = 0;
            }
        }
        goto done;
    }

    /* Jelly5: an external track's own clock may run at another rate (a 25 fps file on
     * a 23.976 fps release): s_scale, found by auto-sync, stretches it. */
    int64_t now;
    if (t->info.external)
        now = (int64_t)llround((double)(pts_us / 1000 - s_start_ms) * s_scale) - s_delay_ms;
    else
        now = pts_us / 1000 - s_delay_ms;

    if (t->ass) {
        s_last.bmp_start = INT64_MIN;
        s_last.bmp_upscaled = 0;
        s_last.bmp_submitted = 0;
        /* Keep ASS_HINTING_NONE for styled ASS (animations/vsfilter positioning),
         * and use light autohinting for plain text tracks (SRT/WebVTT). */
        const int want_hint = t->ass_raw ? ASS_HINTING_NONE : ASS_HINTING_LIGHT;
        if (want_hint != s_last_hint) {
            ass_set_hinting(s_rend, (ASS_Hinting)want_hint);
            s_last_hint = want_hint;
        }
        ass_set_frame_size(s_rend, panel_w, panel_h);
        ass_set_storage_size(s_rend, (int)(v.w + 0.5f), (int)(v.h + 0.5f));
        const int top = (int)(v.y + 0.5f), left = (int)(v.x + 0.5f);
        const int bottom = panel_h - (int)(v.y + v.h + 0.5f), right = panel_w - (int)(v.x + v.w + 0.5f);
        ass_set_margins(s_rend, top, bottom, left, right);
        /* Plain text may sit in the letterbox bars; styled ASS keeps to the picture. */
        ass_set_use_margins(s_rend, t->ass_raw ? 0 : 1);
        ass_set_line_position(s_rend, lift > 0.0f ? (double)lift * 100.0 / panel_h : 0.0);
        int chg = 0;
        ASS_Image *img = ass_render_frame(s_rend, t->ass, (long long)now, &chg);
        if (chg || layout_changed) {
            sub_box all = {0, 0, 0, 0};
            for (const ASS_Image *p = img; p; p = p->next) {
                if (p->w <= 0 || p->h <= 0 || (255 - (p->color & 0xff)) == 0)
                    continue;
                box_grow(&all, p->dst_x, p->dst_y, p->dst_x + p->w, p->dst_y + p->h, panel_w, panel_h);
            }
            if (all.x1 <= all.x0 || all.y1 <= all.y0) {
                if (upload(ctx, NULL, 0, 1)) {
                    s_last.drew = 0;
                    changed = 1;
                }
            } else {
                sub_box boxes[2] = {all, {0, 0, 0, 0}};
                int nboxes = 1, split = 0, mid2 = 0;
                /* Split vertically only when tall and strictly disjoint (preserves Z order),
                 * so a top sign + bottom dialogue avoid allocating a full-screen 4K texture. */
                if (all.y1 - all.y0 > panel_h / 3) {
                    sub_box b0 = {0, 0, 0, 0}, b1 = {0, 0, 0, 0};
                    mid2 = all.y0 + all.y1;
                    for (const ASS_Image *p = img; p; p = p->next) {
                        if (p->w <= 0 || p->h <= 0 || (255 - (p->color & 0xff)) == 0)
                            continue;
                        const int cy2 = p->dst_y + (p->dst_y + p->h);
                        box_grow(cy2 < mid2 ? &b0 : &b1, p->dst_x, p->dst_y,
                                 p->dst_x + p->w, p->dst_y + p->h, panel_w, panel_h);
                    }
                    if (b0.x1 > b0.x0 && b1.x1 > b1.x0 && b0.y1 <= b1.y0) {
                        boxes[0] = b0;
                        boxes[1] = b1;
                        nboxes = 2;
                        split = 1;
                    }
                }
                nuvio_sub_sprite sprites[2];
                int nsp = 0;
                for (int b = 0; b < nboxes; b++) {
                    const int bw = boxes[b].x1 - boxes[b].x0;
                    const int bh = boxes[b].y1 - boxes[b].y0;
                    if (ensure_scratch(b, bw, bh) != 0)
                        continue;
                    ui_canvas c;
                    memset(&c, 0, sizeof c);
                    c.px = s_scratch[b].px;
                    c.w = bw;
                    c.h = bh;
                    c.cx1 = bw;
                    c.cy1 = bh;
                    blend_ass_band(&c, img, boxes[b].x0, boxes[b].y0, split, mid2, b);
                    sprites[nsp].px = s_scratch[b].px;
                    sprites[nsp].w = bw;
                    sprites[nsp].h = bh;
                    sprites[nsp].dst_x = (float)boxes[b].x0;
                    sprites[nsp].dst_y = (float)boxes[b].y0;
                    sprites[nsp].dst_w = (float)bw;
                    sprites[nsp].dst_h = (float)bh;
                    sprites[nsp].sharp = 1;
                    nsp++;
                }
                if (upload(ctx, nsp ? sprites : NULL, nsp, 1)) {
                    s_last.drew = nsp > 0;
                    changed = 1;
                }
            }
        }
    } else {
        /* Cues over for 30 s are freed (a 4K PGS cue is megabytes, a film has
         * thousands). An external track is read once, so it keeps them all. */
        if (!t->info.external) {
            const int64_t cutoff = now - 30000;
            int gone = 0;
            size_t freed = 0;
            while (gone < t->nev) {
                const int64_t over = gone + 1 < t->nev ? t->ev[gone + 1].start : t->ev[gone].end;
                /* past the window, or (over half the cap) simply past */
                const int crowded = t->bytes - freed > BITMAP_CAP / 2 && t->ev[gone].end < now;
                if (over >= cutoff && !crowded)
                    break;
                freed += event_bytes(&t->ev[gone]);
                gone++;
            }
            if (gone > 0) {
                t->bytes -= freed;
                for (int i = 0; i < gone; i++) {
                    for (int k = 0; k < t->ev[i].n; k++)
                        ui_image_free(&t->ev[i].r[k].img);
                    free(t->ev[i].r);
                }
                t->nev -= gone;
                memmove(t->ev, t->ev + gone, (size_t)t->nev * sizeof *t->ev);
            }
        }
        int idx = -1;
        for (int i = t->nev - 1; i >= 0; i--)
            if (t->ev[i].start <= now) {
                if (now < t->ev[i].end)
                    idx = i;
                break;
            }
        const int64_t ev_start = idx >= 0 ? t->ev[idx].start : INT64_MIN;
        const int src_w = t->dec && t->dec->width > 0 ? t->dec->width : t->src_w;
        const int src_h = t->dec && t->dec->height > 0 ? t->dec->height : t->src_h;
        const float sw = src_w > 0 ? (float)src_w : 1920.0f;
        const float sh = src_h > 0 ? (float)src_h : 1080.0f;
        /* Blu-ray PGS coordinates belong to a 16:9 graphics plane, not the
         * cropped active film rect: mapping onto v squashes glyphs and shifts
         * signs on 1.85:1 / 2.39:1 films. */
        nuvio_rect dst = v;
        if (!strcmp(t->info.codec, "hdmv_pgs_subtitle")) {
            const float sar = sw / sh, car = (float)panel_w / (float)panel_h;
            if (fabsf(sar - car) < 0.05f) {
                dst = (nuvio_rect){0.0f, 0.0f, (float)panel_w, (float)panel_h};
            } else {
                const float k = fminf((float)panel_w / sw, (float)panel_h / sh);
                dst.w = sw * k;
                dst.h = sh * k;
                dst.x = ((float)panel_w - dst.w) * 0.5f;
                dst.y = ((float)panel_h - dst.h) * 0.5f;
            }
        }

        if (ev_start != s_last.bmp_start || layout_changed) {
            const int prev_drew = s_last.drew;
            const int64_t prev_bmp_start = s_last.bmp_start;
            const int cur_session = s_session;
            if (idx < 0) {
                if (upload(ctx, NULL, 0, 1)) {
                    changed = prev_drew;
                    s_last.drew = 0;
                    s_last.bmp_start = ev_start;
                    s_last.bmp_upscaled = 0;
                    s_last.bmp_submitted = 0;
                    pthread_mutex_lock(&s_pgs_lock);
                    s_pgs_gen++;
                    pgs_free_job(s_pgs_pending);
                    s_pgs_pending = NULL;
                    pgs_free_result(s_pgs_done);
                    s_pgs_done = NULL;
                    pthread_mutex_unlock(&s_pgs_lock);
                }
            } else {
                const bmp_event *e = &t->ev[idx];
                const float kx = dst.w / sw, ky = dst.h / sh;
                /* Bitmap subtitles (PGS/VobSub/DVB) stay pinned to their authored
                 * coordinates when playback controls appear instead of lifting. */
                const float dy = 0.0f;
                nuvio_sub_sprite stack_sp[16];
                nuvio_sub_sprite *sp = e->n <= 16 ? stack_sp
                                                  : (nuvio_sub_sprite *)malloc((size_t)e->n * sizeof *sp);
                if (sp) {
                    const int px_changed = (ev_start != prev_bmp_start || layout_changed) ? 1 : 0;
                    size_t total_up_px = 0;
                    int any_upscale = 0;
                    int nsp = 0;
                    for (int k = 0; k < e->n; k++) {
                        const bmp_rect *r = &e->r[k];
                        if (!r->img.px || r->img.w <= 0 || r->img.h <= 0)
                            continue;
                        const float dx = dst.x + r->x * kx;
                        const float ry = dst.y + r->y * ky + dy;
                        const float dw = r->img.w * kx;
                        const float dh = r->img.h * ky;
                        const int out_w = (int)lrintf(dw);
                        const int out_h = (int)lrintf(dh);
                        const int want_up = r->img.w >= 2 && r->img.h >= 2 &&
                                            dw > (float)r->img.w * 1.15f && dh > (float)r->img.h * 1.15f &&
                                            out_w > 0 && out_h > 0 && out_w <= 4096 && out_h <= 2160;
                        if (want_up) {
                            total_up_px += (size_t)out_w * (size_t)out_h;
                            any_upscale = 1;
                        }
                        sp[nsp].px = r->img.px;
                        sp[nsp].w = r->img.w;
                        sp[nsp].h = r->img.h;
                        sp[nsp].dst_x = dx;
                        sp[nsp].dst_y = ry;
                        sp[nsp].dst_w = dw;
                        sp[nsp].dst_h = dh;
                        sp[nsp].sharp = fabsf(dw - (float)r->img.w) < 0.05f &&
                                        fabsf(dh - (float)r->img.h) < 0.05f &&
                                        fabsf(dx - floorf(dx + 0.5f)) < 0.05f &&
                                        fabsf(ry - floorf(ry + 0.5f)) < 0.05f;
                        nsp++;
                    }
                    const int up_ok = upload(ctx, nsp ? sp : NULL, nsp, px_changed);
                    if (sp != stack_sp)
                        free(sp);
                    if (up_ok) {
                        changed = prev_drew || nsp > 0;
                        s_last.drew = nsp > 0;
                        s_last.bmp_start = ev_start;
                        s_last.bmp_upscaled = 0;
                        s_last.bmp_submitted = 0;

                        /* Skip CPU upscale for huge multi-rect events or rapid/animated cues. */
                        const int rapid = prev_bmp_start != INT64_MIN &&
                                          ev_start > prev_bmp_start &&
                                          (ev_start - prev_bmp_start) < PGS_ANIM_GAP_MS;
                        const int next_rapid = (idx + 1 < t->nev) &&
                                               (t->ev[idx + 1].start - ev_start) < PGS_ANIM_GAP_MS;
                        if (any_upscale && !rapid && !next_rapid &&
                            total_up_px > 0 && total_up_px <= PGS_EVENT_PIXEL_BUDGET && nsp > 0) {
                            pgs_job *job = (pgs_job *)calloc(1, sizeof *job);
                            if (job) {
                                job->rects = (pgs_job_rect *)calloc((size_t)nsp, sizeof *job->rects);
                                int jn = 0;
                                if (job->rects) {
                                    for (int k = 0; k < e->n && jn < nsp; k++) {
                                        const bmp_rect *r = &e->r[k];
                                        if (!r->img.px || r->img.w <= 0 || r->img.h <= 0)
                                            continue;
                                        pgs_job_rect *jr = &job->rects[jn];
                                        if (ui_image_alloc(&jr->src, r->img.w, r->img.h) != 0)
                                            break;
                                        memcpy(jr->src.px, r->img.px,
                                               (size_t)r->img.w * (size_t)r->img.h * 4u);
                                        const float dx = dst.x + r->x * kx;
                                        const float ry = dst.y + r->y * ky + dy;
                                        const float dw = r->img.w * kx;
                                        const float dh = r->img.h * ky;
                                        jr->out_w = (int)lrintf(dw);
                                        jr->out_h = (int)lrintf(dh);
                                        jr->dst_x = dx;
                                        jr->dst_y = ry;
                                        jr->dst_w = dw;
                                        jr->dst_h = dh;
                                        jr->want_upscale = r->img.w >= 2 && r->img.h >= 2 &&
                                                           dw > (float)r->img.w * 1.15f &&
                                                           dh > (float)r->img.h * 1.15f &&
                                                           jr->out_w > 0 && jr->out_h > 0 &&
                                                           jr->out_w <= 4096 && jr->out_h <= 2160;
                                        jr->exact_sharp = fabsf(dw - (float)r->img.w) < 0.05f &&
                                                          fabsf(dh - (float)r->img.h) < 0.05f &&
                                                          fabsf(dx - floorf(dx + 0.5f)) < 0.05f &&
                                                          fabsf(ry - floorf(ry + 0.5f)) < 0.05f;
                                        jn++;
                                    }
                                    job->n = jn;
                                }
                                if (jn == nsp) {
                                    job->session = cur_session;
                                    job->sel = sel;
                                    job->ev_start = ev_start;
                                    job->panel_w = panel_w;
                                    job->panel_h = panel_h;
                                    job->dst = dst;
                                    job->n = jn;
                                    pthread_mutex_lock(&s_pgs_lock);
                                    if (!s_pgs_up) {
                                        pthread_t th;
                                        if (pthread_create(&th, NULL, pgs_worker, NULL) == 0) {
                                            pthread_detach(th);
                                            s_pgs_up = 1;
                                        }
                                    }
                                    if (s_pgs_up) {
                                        job->gen = ++s_pgs_gen;
                                        pgs_free_job(s_pgs_pending);
                                        s_pgs_pending = job;
                                        pgs_free_result(s_pgs_done);
                                        s_pgs_done = NULL;
                                        pthread_cond_signal(&s_pgs_cond);
                                        job = NULL;
                                        s_last.bmp_submitted = 1;
                                    }
                                    pthread_mutex_unlock(&s_pgs_lock);
                                }
                                pgs_free_job(job);
                            }
                        } else {
                            s_last.bmp_upscaled = 1;
                        }
                    }
                }
            }
        } else if (idx >= 0 && s_last.bmp_submitted && !s_last.bmp_upscaled) {
            /* Hot-swap upscaled sprites once the background worker finishes this cue. */
            pgs_result *res = NULL;
            pthread_mutex_lock(&s_pgs_lock);
            if (s_pgs_done) {
                if (s_pgs_done->session == s_session && s_pgs_done->sel == sel &&
                    s_pgs_done->ev_start == ev_start &&
                    s_pgs_done->panel_w == panel_w && s_pgs_done->panel_h == panel_h &&
                    s_pgs_done->dst.x == dst.x && s_pgs_done->dst.y == dst.y &&
                    s_pgs_done->dst.w == dst.w && s_pgs_done->dst.h == dst.h) {
                    res = s_pgs_done;
                    s_pgs_done = NULL;
                } else {
                    pgs_free_result(s_pgs_done);
                    s_pgs_done = NULL;
                }
            }
            pthread_mutex_unlock(&s_pgs_lock);
            if (res) {
                nuvio_sub_sprite stack_sp[16];
                nuvio_sub_sprite *sp = res->n <= 16 ? stack_sp
                                                    : (nuvio_sub_sprite *)malloc((size_t)res->n * sizeof *sp);
                if (sp) {
                    int nsp = 0;
                    for (int k = 0; k < res->n; k++) {
                        const pgs_result_rect *rr = &res->rects[k];
                        if (!rr->valid || !rr->img.px || rr->out_w <= 0 || rr->out_h <= 0)
                            continue;
                        sp[nsp].px = rr->img.px;
                        sp[nsp].w = rr->out_w;
                        sp[nsp].h = rr->out_h;
                        sp[nsp].dst_x = rr->dst_x;
                        sp[nsp].dst_y = rr->dst_y;
                        sp[nsp].dst_w = rr->dst_w;
                        sp[nsp].dst_h = rr->dst_h;
                        sp[nsp].sharp = rr->sharp;
                        nsp++;
                    }
                    if (nsp > 0 && upload(ctx, sp, nsp, 1))
                        changed = 1;
                    if (sp != stack_sp)
                        free(sp);
                }
                pgs_free_result(res);
                s_last.bmp_upscaled = 1;
            }
        }
    }

done:
    s_last.sel = sel;
    s_last.video = v;
    s_last.lift = lift;
    s_last.style_gen = s_style_gen;
    s_last.canvas_w = panel_w;
    s_last.canvas_h = panel_h;
    pthread_mutex_unlock(&s_lock);
    return changed;
}

int nuvio_subs_visible(void)
{
    return s_last.drew;
}
