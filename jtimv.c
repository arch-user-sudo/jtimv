/*
 * jtimv — a small, zen-styled image viewer for Wayland.
 *
 * Wayland + xdg-shell (server-side decorations) + cairo + Pango.
 * No X11, no GTK, no Qt. PNGs are decoded straight into a Cairo surface so
 * their stored RGB values are shown untouched; other formats are decoded with
 * ffmpeg the same way jtfiles renders its thumbnails.
 *
 * The palette, the accent derivation, the rainbow cycle and the classic
 * context menu are mirrored from jtfiles so every JT app shares one look.
 *
 *   make
 *   ./jtimv                          (show the images in the current directory)
 *   ./jtimv image.png                (show one image, album = its directory)
 *   ./jtimv ~/Pictures               (show the images in that directory)
 *   ./jtimv '#378484' image.png      (optional accent override)
 *   ./jtimv rainbow image.png        (cycle the accent colours)
 *
 * Image loading, fitting and zooming follow Viewnior: albums are built from
 * the file's parent directory, loading uses full fit (every image snaps to
 * the window, upscaling small ones), and wheel zoom is 1.1x steps around the
 * pointer from 0.02 to 20.0.
 *
 * Controls:
 *   Left / Right          previous / next image in the current directory
 *   Home / End            first / last image
 *   Wheel, +/-            zoom around the pointer
 *   0                     fit the whole image again (with upscaling)
 *   F                     toggle fullscreen
 *   Left drag             pan while zoomed
 *   Bottom-right panel    previous / next / fullscreen
 *   Right click           classic context menu (Set as wallpaper, Close)
 *   Esc / Q               close
 */

#define _GNU_SOURCE

#include <cairo/cairo.h>
#include <pango/pangocairo.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-client-protocol.h"
#include "xdg-toplevel-icon-client-protocol.h"
#include "cursor-shape-client-protocol.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

typedef struct App App;
typedef struct ImageCacheEnt ImageCacheEnt;

/* ------------------------------------------------------------------ */
/*  Look & feel — identical palette to jtfiles                         */
/* ------------------------------------------------------------------ */

#define FONT_FAMILY_DEFAULT "Monospace"
/* Shared interface font, read from /etc/jt/fonts.conf (written by jtsettings). */
static char g_font_family[128] = FONT_FAMILY_DEFAULT;

#define MIN_W 240.0
#define MIN_H 180.0
#define DESIGN_W 640.0
#define DESIGN_H 480.0
#define FALLBACK_SCREEN_W 1920.0
#define FALLBACK_SCREEN_H 1080.0
#define OPEN_FRACTION 0.30

/* Viewnior's uni-zoom.h values. */
#define UNI_ZOOM_MIN  0.02
#define UNI_ZOOM_MAX  20.0

/* Decode large non-PNG images only as big as the current view needs, straight
 * to ARGB pixels. A capped full-resolution decode then runs in a worker thread,
 * so zoom never blocks on I/O. PNGs stay on the direct Cairo path, which is
 * faster than an ffmpeg round-trip even for wallpaper-sized files. */
#define DECODE_HEADROOM 1.25
#define DECODE_MAX_DIM  8192
#define UNI_ZOOM_STEP 1.1

/* Viewnior keeps a pixbuf cache so stepping back through an album is instant.
 * Only view-sized surfaces are cached; a full wallpaper is far too large. */
#define IMG_CACHE_MAX   8
#define IMG_CACHE_BYTES (64u * 1024u * 1024u)

#define PANEL_MARGIN 14.0
#define PANEL_W      126.0
#define PANEL_H      46.0
#define PANEL_PAD    6.0
#define PANEL_BTN    34.0
#define PANEL_GAP    6.0

/* Mirrors UniFittingMode from Viewnior's uni-image-view.h. */
#define UNI_FITTING_NONE   0
#define UNI_FITTING_NORMAL 1
#define UNI_FITTING_FULL   2

#define SEL_LAP_MS       900.0
#define SEL_LAP_TICK_MS  16
#define SEL_LAP_WIDTH    3.0
#define SEL_LAP_MIN_SEG  14.0
#define SEL_LAP_MAX_SEG  48.0
#define APPEARANCE_CONFIG "appearance.conf"

#define C_BG        0x030303
#define C_BG_TOP    0x070708
#define C_SIDEBAR   0x060607
#define C_FG        0xFFFFFF
#define C_DIM       0x8C8C8C
#define C_FAINT     0x5C5C5C
#define C_BORDER    0x404040
#define C_CARD      0x0F1011
#define C_CARD_TOP  0x131416
#define C_TRACK     0x1A1A1C
#define C_GREEN     0x66B366
#define C_DANGER    0xE0685E

static unsigned accent_rgb = 0xE8A03C;
static unsigned accent_hi_rgb = 0xF2B25C;
static unsigned accent_lo_rgb = 0xCE8A2F;
static unsigned on_accent_rgb = 0x14100A;
static unsigned accent_base_rgb = 0xE8A03C;
static int rainbow_mode = 0;
static double rainbow_start = 0.0;
#define C_ACCENT    accent_rgb
#define C_ACCENT_HI accent_hi_rgb
#define C_ACCENT_LO accent_lo_rgb
#define C_ON_ACCENT on_accent_rgb

#define PI 3.14159265358979323846
#define R_(h) ((((h) >> 16) & 0xFF) / 255.0)
#define G_(h) ((((h) >> 8) & 0xFF) / 255.0)
#define B_(h) (((h) & 0xFF) / 255.0)

static void rgba(cairo_t *cr, unsigned hex, double a)
{
    cairo_set_source_rgba(cr, R_(hex), G_(hex), B_(hex), a);
}

static double mono_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ---- accent: identical derivation to jtfiles / jtspeedtest --------- */

static int accent_hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int accent_parse(const char *s, unsigned *out)
{
    if (!s) return 0;
    if (*s == '#') s++;
    else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    if (strlen(s) != 6) return 0;
    unsigned value = 0;
    for (int i = 0; i < 6; i++) {
        int n = accent_hex_nibble(s[i]);
        if (n < 0) return 0;
        value = (value << 4) | (unsigned)n;
    }
    *out = value;
    return 1;
}

static double accent_linear_channel(unsigned channel)
{
    double v = (double)channel / 255.0;
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

static double accent_luminance(unsigned rgb)
{
    return 0.2126 * accent_linear_channel((rgb >> 16) & 0xFF) +
           0.7152 * accent_linear_channel((rgb >> 8) & 0xFF) +
           0.0722 * accent_linear_channel(rgb & 0xFF);
}

static double accent_contrast(double a, double b)
{
    if (a < b) { double t = a; a = b; b = t; }
    return (a + 0.05) / (b + 0.05);
}

static unsigned accent_ink(unsigned rgb)
{
    const unsigned dark = 0x14100A;
    const unsigned light = 0xF7F5F0;
    double bg = accent_luminance(rgb);
    return accent_contrast(bg, accent_luminance(light)) >
           accent_contrast(bg, accent_luminance(dark)) ? light : dark;
}

static unsigned accent_mix(unsigned rgb, unsigned toward, double amount)
{
    int r1 = (int)((rgb >> 16) & 0xFF), g1 = (int)((rgb >> 8) & 0xFF);
    int b1 = (int)(rgb & 0xFF);
    int r2 = (int)((toward >> 16) & 0xFF), g2 = (int)((toward >> 8) & 0xFF);
    int b2 = (int)(toward & 0xFF);
    int r = (int)lround(r1 + (r2 - r1) * amount);
    int g = (int)lround(g1 + (g2 - g1) * amount);
    int b = (int)lround(b1 + (b2 - b1) * amount);
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)b;
}

/* One full hue wheel every eight seconds, exactly as in jtfiles. */
static unsigned rainbow_color(double t)
{
    double phase = fmod(t, 8.0);
    if (phase < 0.0) phase += 8.0;
    double h = phase * 0.75;
    int i = (int)h;
    double f = h - i;
    double q = 1.0 - f;
    double r = 0.0, g = 0.0, b = 0.0;
    switch (i) {
    case 0: r = 1.0; g = f;   b = 0.0; break;
    case 1: r = q;   g = 1.0; b = 0.0; break;
    case 2: r = 0.0; g = 1.0; b = f;   break;
    case 3: r = 0.0; g = q;   b = 1.0; break;
    case 4: r = f;   g = 0.0; b = 1.0; break;
    default:r = 1.0; g = 0.0; b = q;   break;
    }
    return ((unsigned)lround(r * 255.0) << 16) |
           ((unsigned)lround(g * 255.0) << 8) |
           (unsigned)lround(b * 255.0);
}

static void accent_apply(unsigned rgb)
{
    accent_rgb = rgb;
    accent_hi_rgb = accent_mix(rgb, 0xFFFFFF, 0.16);
    accent_lo_rgb = accent_mix(rgb, 0x000000, 0.14);
    on_accent_rgb = accent_ink(rgb);
}

static void accent_set(unsigned rgb)
{
    rainbow_mode = 0;
    accent_base_rgb = rgb;
    accent_apply(rgb);
}

static void rainbow_set(int on, double t)
{
    int was_on = rainbow_mode;
    rainbow_mode = on ? 1 : 0;
    if (rainbow_mode) {
        if (!was_on) {
            rainbow_start = t;
            accent_apply(rainbow_color(0.0));
        }
    } else if (was_on) {
        accent_apply(accent_base_rgb);
    }
}

static int accent_tick(double t)
{
    if (!rainbow_mode) return 0;
    unsigned rgb = rainbow_color(t - rainbow_start);
    if (rgb == accent_rgb) return 0;
    accent_apply(rgb);
    return 1;
}

/* ---- dithered gradients ---------------------------------------------- */

/* The window background gradient (C_BG_TOP #070708 -> C_BG #030303) spans
 * only 4-5 distinct 8-bit values per channel over the full window height,
 * and wl_shm buffers are 8-bit, so a plain Cairo gradient quantizes into
 * ~150px-tall horizontal bands with hard edges between them (the accent
 * glow bands into concentric rings the same way). Extra Cairo colour stops
 * cannot fix this: the destination is still 8-bit.
 *
 * Ordered (Bayer) dithering can: add a <1 LSB threshold that varies per
 * pixel before quantizing, and neighbouring pixels split between the two
 * adjacent values in proportion to the ideal (sub-LSB) colour. The eye
 * averages the +-1 LSB grain back to the intended colour, so the ramp
 * reads as smooth instead of striped. The threshold is shared by all
 * channels of a pixel, so the grain is neutral rather than coloured. */
static const unsigned char bayer8[64] = {
     0, 32,  8, 40,  2, 34, 10, 42,
    48, 16, 56, 24, 50, 18, 58, 26,
    12, 44,  4, 36, 14, 46,  6, 38,
    60, 28, 52, 20, 62, 30, 54, 22,
     3, 35, 11, 43,  1, 33,  9, 41,
    51, 19, 59, 27, 49, 17, 57, 25,
    15, 47,  7, 39, 13, 45,  5, 37,
    63, 31, 55, 23, 61, 29, 53, 21
};

/* Fill an opaque ARGB32 surface (in device pixels) with a vertical,
 * dithered gradient from top to bottom, with an optional mid stop at
 * t=0.55 (pass 0xFFFFFFFF for a plain two-stop ramp). Written straight
 * into the pixel data: a gradient row depends only on its threshold
 * pattern, so each row is just 8 precomputed pixels repeated across. */
static void bg_gradient_fill(cairo_surface_t *surf, int w, int h,
                             unsigned top, unsigned mid, unsigned bottom)
{
    if (!surf || w <= 0 || h <= 0) return;
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) return;
    cairo_surface_flush(surf);
    unsigned char *data = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    if (!data || stride < w * 4) return;

    int tr = (int)((top >> 16) & 0xFF), tg = (int)((top >> 8) & 0xFF);
    int tb = (int)(top & 0xFF);
    int mr = 0, mg = 0, mb = 0;
    int has_mid = mid != 0xFFFFFFFFu;
    if (has_mid) {
        mr = (int)((mid >> 16) & 0xFF); mg = (int)((mid >> 8) & 0xFF);
        mb = (int)(mid & 0xFF);
    }
    int br = (int)((bottom >> 16) & 0xFF), bgc = (int)((bottom >> 8) & 0xFF);
    int bb = (int)(bottom & 0xFF);

    for (int y = 0; y < h; y++) {
        double t = ((double)y + 0.5) / (double)h;
        int sr, sg, sb, er, eg, eb;
        double u;
        if (has_mid && t < 0.55) {
            sr = tr; sg = tg; sb = tb; er = mr; eg = mg; eb = mb;
            u = t / 0.55;
        } else if (has_mid) {
            sr = mr; sg = mg; sb = mb; er = br; eg = bgc; eb = bb;
            u = (t - 0.55) / 0.45;
        } else {
            sr = tr; sg = tg; sb = tb; er = br; eg = bgc; eb = bb;
            u = t;
        }
        /* Ideal colour for this row, scaled by 64 (the Bayer range). */
        int r64 = (int)lround((sr + (er - sr) * u) * 64.0);
        int g64 = (int)lround((sg + (eg - sg) * u) * 64.0);
        int b64 = (int)lround((sb + (eb - sb) * u) * 64.0);
        const unsigned char *brow = &bayer8[(y & 7) << 3];
        uint32_t px[8];
        for (int i = 0; i < 8; i++) {
            int thr = brow[i];
            uint32_t r = (uint32_t)((r64 + thr) >> 6);
            uint32_t g = (uint32_t)((g64 + thr) >> 6);
            uint32_t b = (uint32_t)((b64 + thr) >> 6);
            px[i] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
        uint32_t *row = (uint32_t *)(data + (size_t)y * (size_t)stride);
        for (int x = 0; x < w; x++)
            row[x] = px[x & 7];
    }
    cairo_surface_mark_dirty(surf);
}

/* The dithered background depends only on the target size, so render it
 * once into a cached surface and blit that on later draws. */
static cairo_surface_t *g_bg_surface;
static int g_bg_surface_w, g_bg_surface_h;

static void bg_gradient_paint(cairo_t *cr)
{
    cairo_surface_t *target = cairo_get_target(cr);
    int w = cairo_image_surface_get_width(target);
    int h = cairo_image_surface_get_height(target);

    if (!g_bg_surface || g_bg_surface_w != w || g_bg_surface_h != h) {
        if (g_bg_surface)
            cairo_surface_destroy(g_bg_surface);
        g_bg_surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
        bg_gradient_fill(g_bg_surface, w, h, C_BG_TOP, 0xFFFFFFFFu, C_BG);
        g_bg_surface_w = w;
        g_bg_surface_h = h;
    }

    cairo_save(cr);
    cairo_identity_matrix(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, g_bg_surface, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
}

/* ---- jtsettings-style soft background glows ------------------------ */

#define JT_GLOW_SIZE 256
static cairo_surface_t *g_ambient_glow;
static unsigned g_glow_accent;

/* Radial glow rendered pixel-by-pixel with the same Bayer dithering as
 * bg_gradient_fill(): its peak alpha is only a few 8-bit steps spread over
 * hundreds of pixels, so a plain Cairo radial gradient rings into visible
 * concentric bands when painted over the (near-black) background. The
 * falloff reproduces the old Cairo radial pattern: flat a0 inside the
 * inner radius, then piecewise-linear to amid (at t=0.55, if given) and
 * to 0 at the outer radius. */
static cairo_surface_t *glow_make(int size, double inner_ratio,
                                  unsigned rgb, double a0, double amid)
{
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                    size, size);
    if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) return s;
    cairo_surface_flush(s);
    unsigned char *data = cairo_image_surface_get_data(s);
    int stride = cairo_image_surface_get_stride(s);
    if (!data || stride < size * 4) return s;

    double c = size / 2.0;
    double r0 = c * inner_ratio, r1 = c;
    int sr = (int)((rgb >> 16) & 0xFF), sg = (int)((rgb >> 8) & 0xFF);
    int sb = (int)(rgb & 0xFF);
    const double span = r1 - r0;
    const double r1sq = r1 * r1;
    const int has_amid = amid >= 0.0;

    for (int y = 0; y < size; y++) {
        double dy = (y + 0.5) - c;
        double dy2 = dy * dy;
        const unsigned char *brow = &bayer8[(y & 7) << 3];
        /* The <1 LSB threshold only depends on x & 7: hoist its division. */
        double thr8[8];
        for (int k = 0; k < 8; k++) thr8[k] = brow[k] / 64.0;
        uint32_t *row = (uint32_t *)(data + (size_t)y * (size_t)stride);
        for (int x = 0; x < size; x++) {
            double dx = (x + 0.5) - c;
            double d2 = dx * dx + dy2;
            /* Past the outer radius the clamped t is 1, so a <= 0 and the
             * pixel is fully transparent: skip the sqrt and alpha math for
             * roughly half of the square. */
            if (d2 >= r1sq) {
                row[x] = 0;
                continue;
            }
            /* sqrt(d2) instead of hypot(): same value to within an ulp for
             * these small coordinates, and far cheaper. */
            double t = (sqrt(d2) - r0) / span;
            if (t < 0.0) t = 0.0;
            else if (t > 1.0) t = 1.0;
            double a;
            if (has_amid)
                a = t < 0.55 ? a0 + (amid - a0) * (t / 0.55)
                             : amid * (1.0 - (t - 0.55) / 0.45);
            else
                a = a0 * (1.0 - t);
            if (a <= 0.0) {
                row[x] = 0;
                continue;
            }
            /* <1 LSB Bayer threshold, shared by alpha and colour so the
             * premultiplied result stays valid (channel <= alpha). */
            double thr = thr8[x & 7];
            uint32_t qa = (uint32_t)(a * 255.0 + thr);
            uint32_t qr = (uint32_t)(sr * a + thr);
            uint32_t qg = (uint32_t)(sg * a + thr);
            uint32_t qb = (uint32_t)(sb * a + thr);
            if (qa > 255u) qa = 255u;
            if (qr > qa) qr = qa;
            if (qg > qa) qg = qa;
            if (qb > qa) qb = qa;
            row[x] = (qa << 24) | (qr << 16) | (qg << 8) | qb;
        }
    }
    cairo_surface_mark_dirty(s);
    return s;
}

static void glow_ensure(void)
{
    if (g_glow_accent == accent_rgb && g_ambient_glow) return;
    if (g_ambient_glow) {
        cairo_surface_destroy(g_ambient_glow);
        g_ambient_glow = NULL;
    }
    g_ambient_glow = glow_make(JT_GLOW_SIZE, 30.0 / 520.0,
                               accent_rgb, 0.035, -1.0);
    g_glow_accent = accent_rgb;
}

static void glow_paint(cairo_t *cr, cairo_surface_t *s,
                       double cx, double cy, double radius)
{
    if (!s) return;
    int size = cairo_image_surface_get_width(s);
    double k = (2.0 * radius) / (double)size;
    cairo_save(cr);
    cairo_translate(cr, cx - radius, cy - radius);
    cairo_scale(cr, k, k);
    cairo_set_source_surface(cr, s, 0.0, 0.0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_restore(cr);
}

static void rounded_rect(cairo_t *cr, double x, double y,
                         double w, double h, double r)
{
    double d = 2.0 * r;
    if (d > w) d = w;
    if (d > h) d = h;
    r = d / 2.0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -PI / 2.0, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, PI / 2.0);
    cairo_arc(cr, x + r, y + h - r, r, PI / 2.0, PI);
    cairo_arc(cr, x + r, y + r, r, PI, 3.0 * PI / 2.0);
    cairo_close_path(cr);
}

/* ---- text helpers, same font handling as jtfiles ------------------- */

enum { ALIGN_LEFT, ALIGN_CENTER, ALIGN_RIGHT };

typedef struct { int key; PangoFontDescription *fd; } FontEnt;
#define FONT_CACHE 256
static FontEnt g_fonts[FONT_CACHE];
static int g_font_count;

static PangoFontDescription *font_get(double size, int weight)
{
    size = ceil(size);
    int key = (int)size * 10000 + weight;
    for (int i = 0; i < g_font_count; i++)
        if (g_fonts[i].key == key) return g_fonts[i].fd;
    PangoFontDescription *fd = pango_font_description_new();
    pango_font_description_set_family(fd, g_font_family);
    pango_font_description_set_style(fd, PANGO_STYLE_NORMAL);
    pango_font_description_set_variant(fd, PANGO_VARIANT_NORMAL);
    pango_font_description_set_stretch(fd, PANGO_STRETCH_NORMAL);
    pango_font_description_set_absolute_size(fd, (int)size * PANGO_SCALE);
    pango_font_description_set_weight(fd, (PangoWeight)weight);
    if (g_font_count < FONT_CACHE) {
        g_fonts[g_font_count].key = key;
        g_fonts[g_font_count].fd = fd;
        g_font_count++;
    }
    return fd;
}

static void font_cache_clear(void)
{
    for (int i = 0; i < g_font_count; i++)
        if (g_fonts[i].fd) pango_font_description_free(g_fonts[i].fd);
    g_font_count = 0;
}

/* Shared, world-writable interface font written by jtsettings. Accepts
 * "font=", "font_family=" or a bare family name. Returns 1 when a family was
 * found and applied. */
#define FONTS_SYSTEM_CONF "/etc/jt/fonts.conf"

static int fonts_config_load(void)
{
    FILE *f = fopen(FONTS_SYSTEM_CONF, "r");
    if (!f) return 0;

    char line[256];
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        char *end = s + strlen(s);
        while (end > s && (end[-1] == '\n' || end[-1] == '\r' ||
                           end[-1] == ' ' || end[-1] == '\t'))
            *--end = '\0';
        if (!*s || *s == '#') continue;

        char *eq = strchr(s, '=');
        char *key = "";
        char *value = s;
        if (eq) {
            *eq = '\0';
            key = s;
            value = eq + 1;
            char *key_end = key + strlen(key);
            while (key_end > key && (key_end[-1] == ' ' ||
                                     key_end[-1] == '\t'))
                *--key_end = '\0';
            while (*value == ' ' || *value == '\t') value++;
        }
        if (!*value) continue;
        if (!*key || !strcasecmp(key, "font") ||
            !strcasecmp(key, "font_family")) {
            snprintf(g_font_family, sizeof g_font_family, "%s", value);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

static PangoLayout *layout_make(cairo_t *cr, const char *text,
                                double size, int weight, double spacing)
{
    PangoLayout *l = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(l, font_get(size, weight));
    pango_layout_set_text(l, text ? text : "", -1);
    if (spacing > 0.0) {
        PangoAttrList *attrs = pango_attr_list_new();
        pango_attr_list_insert(attrs,
            pango_attr_letter_spacing_new((int)lround(spacing * PANGO_SCALE)));
        pango_layout_set_attributes(l, attrs);
        pango_attr_list_unref(attrs);
    }
    return l;
}

static double text_width(cairo_t *cr, const char *text, double size,
                         int weight, double spacing)
{
    if (!text || !*text) return 0.0;
    PangoLayout *l = layout_make(cr, text, size, weight, spacing);
    PangoRectangle logical;
    pango_layout_get_pixel_extents(l, NULL, &logical);
    double w = logical.width;
    g_object_unref(l);
    return w;
}

static double text_draw(cairo_t *cr, const char *text, double size, int weight,
                        unsigned hex, double alpha, double x, double y,
                        int align, double spacing)
{
    if (!text || !*text) return 0.0;
    PangoLayout *l = layout_make(cr, text, size, weight, spacing);
    PangoRectangle logical;
    pango_layout_get_pixel_extents(l, NULL, &logical);
    double w = logical.width;
    if (align == ALIGN_CENTER) x -= w / 2.0;
    else if (align == ALIGN_RIGHT) x -= w;
    cairo_move_to(cr, x, y);
    rgba(cr, hex, alpha);
    pango_cairo_show_layout(cr, l);
    g_object_unref(l);
    return w;
}

/* ------------------------------------------------------------------ */
/*  Images                                                             */
/* ------------------------------------------------------------------ */

#define MAX_IMAGES 4096

/* A worker decode is cancelled either by hard shutdown or by navigating to a
 * newer image.  The generation check means stale ffmpeg children are killed
 * instead of continuing to burn CPU while the user steps through an album. */
typedef struct {
    atomic_int *stop;
    const atomic_uint *req;
    unsigned gen;
} DecodeCancel;

static int decode_cancelled(const DecodeCancel *c)
{
    if (!c) return 0;
    if (c->stop && atomic_load_explicit(c->stop, memory_order_relaxed)) return 1;
    if (c->req &&
        atomic_load_explicit(c->req, memory_order_relaxed) != c->gen) return 1;
    return 0;
}

struct png_mem {
    const unsigned char *data;
    size_t len, pos;
    const DecodeCancel *cancel;
};

static cairo_status_t png_mem_read(void *closure, unsigned char *data,
                                   unsigned int length)
{
    struct png_mem *m = closure;
    /* Cairo decodes a PNG in one go, so this callback is the only place the
     * decode can notice that it was cancelled (window closing, image
     * changed); returning an error aborts it cleanly. */
    if (m->cancel && decode_cancelled(m->cancel)) return CAIRO_STATUS_READ_ERROR;
    if (m->pos + length > m->len) return CAIRO_STATUS_READ_ERROR;
    memcpy(data, m->data + m->pos, length);
    m->pos += length;
    return CAIRO_STATUS_SUCCESS;
}

static cairo_surface_t *png_surface_from_mem(const unsigned char *buf,
                                              size_t len,
                                              const DecodeCancel *cancel)
{
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n',
                                          0x1a, '\n' };
    if (len < sizeof sig || memcmp(buf, sig, sizeof sig)) return NULL;
    struct png_mem m = { buf, len, 0, cancel };
    cairo_surface_t *sf = cairo_image_surface_create_from_png_stream(
        png_mem_read, &m);
    if (sf && cairo_surface_status(sf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(sf);
        return NULL;
    }
    return sf;
}

/* Load a PNG directly, without an ffmpeg round-trip.  This matters for
 * screenshots and other PNGs with gamma/ICC chunks: ffmpeg may rewrite those
 * chunks on output, and a second colour conversion would shift skin tones.
 * Read the file ourselves so Cairo sees exactly the bytes the encoder wrote.
 * Returns NULL for non-PNGs so the caller can fall back to ffmpeg. */
static cairo_surface_t *png_file_surface(const char *path,
                                          const DecodeCancel *cancel)
{
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n',
                                          0x1a, '\n' };
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;

    unsigned char head[8];
    ssize_t got = pread(fd, head, sizeof head, 0);
    if (got != (ssize_t)sizeof head || memcmp(head, sig, sizeof sig)) {
        close(fd);
        return NULL;
    }

    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size <= (off_t)sizeof sig ||
        st.st_size > 256LL * 1024LL * 1024LL) {
        close(fd);
        return NULL;
    }

    size_t len = (size_t)st.st_size;
    unsigned char *buf = malloc(len);
    if (!buf) { close(fd); return NULL; }
    size_t pos = 0;
    while (pos < len) {
        if (cancel && decode_cancelled(cancel)) {
            close(fd);
            free(buf);
            return NULL;
        }
        ssize_t n = pread(fd, buf + pos, len - pos, (off_t)pos);
        if (n > 0) { pos += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    close(fd);
    if (pos != len) { free(buf); return NULL; }

    cairo_surface_t *sf = png_surface_from_mem(buf, len, cancel);
    free(buf);
    return sf;
}

static int file_is_png(const char *path)
{
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n',
                                          0x1a, '\n' };
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    unsigned char head[8];
    ssize_t n = pread(fd, head, sizeof head, 0);
    close(fd);
    return n == (ssize_t)sizeof head && !memcmp(head, sig, sizeof sig);
}

static int image_probe_size(const char *path, int *w, int *h);
static int image_probe_size_ex(const char *path, int *w, int *h,
                               const DecodeCancel *cancel);

/* Preserve aspect ratio while staying inside a pixel budget.  Used both for
 * the first view-sized decode and for the capped full-resolution decode. */
static void dimensions_fit(int src_w, int src_h, int max_w, int max_h,
                           int *out_w, int *out_h)
{
    double s = fmin((double)max_w / (double)src_w,
                    (double)max_h / (double)src_h);
    if (!isfinite(s) || s <= 0.0) s = 1.0;
    if (s > 1.0) s = 1.0; /* never enlarge beyond the stored image */
    int w = (int)floor((double)src_w * s + 0.5);
    int h = (int)floor((double)src_h * s + 0.5);
    *out_w = w > 1 ? w : 1;
    *out_h = h > 1 ? h : 1;
}

/* ffmpeg's argb pixels are straight alpha; Cairo's ARGB32 surface is
 * premultiplied.  Opaque JPEGs take the fast path. */
static uint32_t argb_to_cairo(const unsigned char *p)
{
    unsigned a = p[0], r = p[1], g = p[2], b = p[3];
    if (a == 255u) return ((uint32_t)a << 24) | ((uint32_t)r << 16) |
                          ((uint32_t)g << 8) | (uint32_t)b;
    return ((uint32_t)a << 24) |
           (((uint32_t)r * a / 255u) << 16) |
           (((uint32_t)g * a / 255u) << 8) |
           ((uint32_t)b * a / 255u);
}

/* Decode one ffmpeg frame straight into ARGB32 pixels.  The old PNG pipe was
 * the real cost for large 4:4:4 JPEGs: 12-Dark.jpg spent ~13 s encoding a PNG
 * and ~0.8 s decoding it, versus ~0.6 s to emit raw ARGB. */
static cairo_surface_t *ffmpeg_argb_surface(char *const av[], int w, int h,
                                            const DecodeCancel *cancel)
{
    if (w < 1 || h < 1 || w > DECODE_MAX_DIM || h > DECODE_MAX_DIM)
        return NULL;
    if ((size_t)w > SIZE_MAX / 4u / (size_t)h) return NULL;
    size_t need = (size_t)w * (size_t)h * 4u;
    if (need > 512u * 1024u * 1024u) return NULL;

    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return NULL; }
    if (pid == 0) {
        dup2(p[1], STDOUT_FILENO);
        close(p[0]);
        close(p[1]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            if (devnull != STDERR_FILENO) close(devnull);
        }
        execvp(av[0], av);
        _exit(127);
    }
    close(p[1]);

    unsigned char *buf = malloc(need);
    if (!buf) {
        close(p[0]);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return NULL;
    }

    size_t len = 0;
    int status = 0;
    for (;;) {
        if (decode_cancelled(cancel)) {
            close(p[0]);
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            free(buf);
            return NULL;
        }
        if (len == need) break;

        struct pollfd pfd = { .fd = p[0], .events = POLLIN, .revents = 0 };
        int ready = poll(&pfd, 1, cancel ? 50 : -1);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0) continue;

        ssize_t n = read(p[0], buf + len, need - len);
        if (n > 0) { len += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    close(p[0]);
    waitpid(pid, &status, 0);

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || len != need) {
        free(buf);
        return NULL;
    }

    cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(sf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(sf);
        free(buf);
        return NULL;
    }
    uint32_t *dst = (uint32_t *)cairo_image_surface_get_data(sf);
    int stride = cairo_image_surface_get_stride(sf) / (int)sizeof(uint32_t);
    for (int y = 0; y < h; y++) {
        const unsigned char *src = buf + (size_t)y * (size_t)w * 4u;
        for (int x = 0; x < w; x++)
            dst[(size_t)y * (size_t)stride + (size_t)x] =
                argb_to_cairo(src + (size_t)x * 4u);
    }
    cairo_surface_mark_dirty(sf);
    free(buf);
    return sf;
}

static cairo_surface_t *decode_argb(const char *path, int w, int h,
                                    int scaled, const DecodeCancel *cancel)
{
    char filter[64];
    /* The view-sized surface is replaced by a full decode shortly after, so
     * fast bilinear is the right trade for the first frame. */
    snprintf(filter, sizeof filter, "scale=%d:%d:flags=fast_bilinear", w, h);
    char *const av_filter[] = {
        (char *)"ffmpeg", (char *)"-v", (char *)"error",
        (char *)"-i", (char *)path,
        (char *)"-an", (char *)"-frames:v", (char *)"1",
        (char *)"-vf", filter,
        (char *)"-pix_fmt", (char *)"argb",
        (char *)"-f", (char *)"rawvideo", (char *)"-", NULL
    };
    char *const av_plain[] = {
        (char *)"ffmpeg", (char *)"-v", (char *)"error",
        (char *)"-i", (char *)path,
        (char *)"-an", (char *)"-frames:v", (char *)"1",
        (char *)"-pix_fmt", (char *)"argb",
        (char *)"-f", (char *)"rawvideo", (char *)"-", NULL
    };
    return ffmpeg_argb_surface(scaled ? av_filter : av_plain, w, h, cancel);
}

static cairo_surface_t *image_decode_within(const char *path, int nat_w,
                                            int nat_h, int max_w, int max_h,
                                            const DecodeCancel *cancel)
{
    int w, h;
    dimensions_fit(nat_w, nat_h, max_w, max_h, &w, &h);
    return decode_argb(path, w, h, w != nat_w || h != nat_h, cancel);
}

/* Decode the first frame with ffmpeg straight into a Cairo surface.  PNGs use
 * the direct Cairo path so their stored colour bytes are untouched. */
static cairo_surface_t *image_load_ex(const char *path,
                                      const DecodeCancel *cancel)
{
    if (decode_cancelled(cancel)) return NULL;
    cairo_surface_t *direct = png_file_surface(path, cancel);
    if (direct) return direct;
    if (decode_cancelled(cancel)) return NULL;

    int w = 0, h = 0;
    if (image_probe_size_ex(path, &w, &h, cancel) < 0) return NULL;
    return image_decode_within(path, w, h,
                               DECODE_MAX_DIM, DECODE_MAX_DIM, cancel);
}

static cairo_surface_t *image_load(const char *path)
{
    return image_load_ex(path, NULL);
}

/* First decode: only as many pixels as the view can show.  Scaling happens
 * in ffmpeg before any Cairo pixel is allocated. */
static cairo_surface_t *image_load_scaled(const char *path, int max_w, int max_h)
{
    if (max_w < 1 || max_h < 1) return image_load(path);
    int w = 0, h = 0;
    if (image_probe_size(path, &w, &h) < 0) return image_load(path);
    return image_decode_within(path, w, h, max_w, max_h, NULL);
}

/* The decode half of image_open_for_view(), run by the worker thread so
 * opening a big image never blocks the UI.  It makes the same choices as the
 * direct path: PNGs decode through Cairo untouched, other formats are scaled
 * by ffmpeg when the view does not need full resolution. */
static cairo_surface_t *image_open_decode(const char *path,
                                          int nat_w, int nat_h,
                                          int max_w, int max_h,
                                          const DecodeCancel *cancel,
                                          int *full)
{
    if (decode_cancelled(cancel)) return NULL;
    *full = 1;
    if (file_is_png(path)) {
        cairo_surface_t *sf = png_file_surface(path, cancel);
        if (!sf) sf = image_load_ex(path, cancel); /* e.g. over the size cap */
        return sf;
    }
    if (nat_w > 0 && nat_h > 0 && (max_w < nat_w || max_h < nat_h)) {
        cairo_surface_t *sf = image_decode_within(path, nat_w, nat_h,
                                                 max_w, max_h, cancel);
        if (sf) { *full = 0; return sf; }
        if (decode_cancelled(cancel)) return NULL;
    }
    return image_load_ex(path, cancel);
}

/* Get the stored dimensions without decoding.  PNG has IHDR at a fixed
 * offset; everything else goes through ffprobe (shipped with ffmpeg).
 * cancel (worker decodes only) aborts the ffprobe child. */
static int image_probe_size_ex(const char *path, int *w, int *h,
                               const DecodeCancel *cancel)
{
    if (file_is_png(path)) {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return -1;
        unsigned char head[24];
        ssize_t n = pread(fd, head, sizeof head, 0);
        close(fd);
        if (n == (ssize_t)sizeof head && head[12] == 'I' &&
            head[13] == 'H' && head[14] == 'D' && head[15] == 'R') {
            uint32_t bw = ((uint32_t)head[16] << 24) | ((uint32_t)head[17] << 16) |
                          ((uint32_t)head[18] << 8) | (uint32_t)head[19];
            uint32_t bh = ((uint32_t)head[20] << 24) | ((uint32_t)head[21] << 16) |
                          ((uint32_t)head[22] << 8) | (uint32_t)head[23];
            if (bw > 0 && bh > 0 && bw < 100000 && bh < 100000) {
                *w = (int)bw;
                *h = (int)bh;
                return 0;
            }
        }
        return -1;
    }

    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return -1; }
    if (pid == 0) {
        dup2(p[1], STDOUT_FILENO);
        close(p[0]);
        close(p[1]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            if (devnull != STDERR_FILENO) close(devnull);
        }
        char *av[] = {
            (char *)"ffprobe", (char *)"-v", (char *)"error",
            (char *)"-select_streams", (char *)"v:0",
            (char *)"-show_entries", (char *)"stream=width,height",
            (char *)"-of", (char *)"csv=s=x:p=0", (char *)path, NULL
        };
        execvp(av[0], av);
        _exit(127);
    }
    close(p[1]);
    char buf[128];
    size_t len = 0;
    int cancelled = 0;
    for (;;) {
        if (cancel && decode_cancelled(cancel)) { cancelled = 1; break; }
        if (cancel) {
            struct pollfd pfd = { .fd = p[0], .events = POLLIN, .revents = 0 };
            int ready = poll(&pfd, 1, 50);
            if (ready < 0) { if (errno == EINTR) continue; break; }
            if (ready == 0) continue;
        }
        ssize_t n = read(p[0], buf + len, sizeof buf - 1 - len);
        if (n > 0) { len += (size_t)n; if (len >= sizeof buf - 1) break; continue; }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    close(p[0]);
    if (cancelled) kill(pid, SIGKILL);
    int status = 0;
    waitpid(pid, &status, 0);
    if (cancelled) return -1;
    buf[len] = '\0';
    int pw = 0, ph = 0;
    if (sscanf(buf, "%dx%d", &pw, &ph) == 2 && pw > 0 && ph > 0 &&
        pw < 100000 && ph < 100000) {
        *w = pw;
        *h = ph;
        return 0;
    }
    return -1;
}

static int image_probe_size(const char *path, int *w, int *h)
{
    return image_probe_size_ex(path, w, h, NULL);
}

static int is_image_file(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    static const char *const ext[] = {
        "png", "jpg", "jpeg", "gif", "bmp", "webp", "tif", "tiff",
        "pnm", "ppm", "pgm", "tga", "avif", "jxl", "heic", "heif"
    };
    for (unsigned i = 0; i < sizeof ext / sizeof ext[0]; i++)
        if (!strcasecmp(dot + 1, ext[i])) return 1;
    return 0;
}

/* Filename collation like Viewnior's g_utf8_collate_key_for_filename():
 * case-insensitive, with digit runs compared numerically. */
static int natural_cmp(const char *s1, const char *s2)
{
    while (*s1 && *s2) {
        if (isdigit((unsigned char)*s1) && isdigit((unsigned char)*s2)) {
            const char *n1 = s1, *n2 = s2;
            while (*n1 == '0') n1++;
            while (*n2 == '0') n2++;
            const char *d1 = n1, *d2 = n2;
            while (isdigit((unsigned char)*d1)) d1++;
            while (isdigit((unsigned char)*d2)) d2++;
            size_t l1 = (size_t)(d1 - n1), l2 = (size_t)(d2 - n2);
            if (l1 != l2) return l1 < l2 ? -1 : 1;
            int c = strncmp(n1, n2, l1);
            if (c) return c;
            s1 = d1;
            s2 = d2;
            continue;
        }
        int c1 = tolower((unsigned char)*s1);
        int c2 = tolower((unsigned char)*s2);
        if (c1 != c2) return c1 < c2 ? -1 : 1;
        s1++;
        s2++;
    }
    if (!*s1 && *s2) return -1;
    if (*s1 && !*s2) return 1;
    return 0;
}

static int cmp_names(const struct dirent **a, const struct dirent **b)
{
    return natural_cmp((*a)->d_name, (*b)->d_name);
}

static int scan_dir_images(const char *dir, char (*out)[PATH_MAX], int cap)
{
    struct dirent **de;
    int n = scandir(dir, &de, NULL, cmp_names);
    if (n < 0) return 0;
    int count = 0;
    for (int i = 0; i < n && count < cap; i++) {
        if (!strcmp(de[i]->d_name, ".") || !strcmp(de[i]->d_name, ".."))
            continue;
        if (!is_image_file(de[i]->d_name)) continue;
        char path[PATH_MAX];
        if (snprintf(path, sizeof path, "%s/%s", dir, de[i]->d_name) >=
            (int)sizeof path)
            continue;
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        snprintf(out[count++], PATH_MAX, "%s", path);
    }
    for (int i = 0; i < n; i++) free(de[i]);
    free(de);
    return count;
}

/* ------------------------------------------------------------------ */
/*  Wayland + app state                                                */
/* ------------------------------------------------------------------ */

#define NBUFS 4
#define MAX_OUTPUTS 8
#define BTN_LEFT 0x110
#define BTN_MIDDLE 0x112
#define BTN_RIGHT 0x111

typedef struct {
    void *data;
    struct wl_buffer *buffer;
    size_t size;
    int w, h, busy, retired;
    void *owner;
} ShmBuf;

typedef struct {
    int kind; /* 0 action, 1 separator */
    int id;
    char label[96];
    char shortcut[24];
    int enabled;
} MenuItem;

#define M_WALLPAPER 1
#define M_CLOSE     2

typedef struct Menu {
    struct App *app;
    struct wl_surface *surface;
    struct xdg_surface *xs;
    struct xdg_popup *popup;
    struct wl_callback *frame_cb;
    ShmBuf bufs[2];
    struct Menu *retired_next;
    int pending_bufs;
    int configured, done, dirty;
    int w, h, hover, px, py;
    double popup_anim_start;
    int popup_anim_active;
    int n;
    MenuItem items[16];
} Menu;

typedef struct DataOffer {
    struct App *app;
    struct wl_data_offer *offer;
    struct DataOffer *next;
    unsigned uris : 1;
    unsigned gnome : 1;
} DataOffer;

typedef struct Output {
    struct wl_output *output;
    uint32_t global_name;
    int scale, entered;
    int transform;
    int mode_w, mode_h;
    int pref_w, pref_h;
    struct App *app;
} Output;

struct ImageCacheEnt {
    char path[PATH_MAX];
    cairo_surface_t *sf;      /* owned reference; shared with a->img */
    int native_w, native_h;
    int decoded_w, decoded_h;
    int full;
    unsigned long lru;
};

struct App {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    struct zxdg_decoration_manager_v1 *deco_manager;
    struct zxdg_toplevel_decoration_v1 *decoration;
    struct xdg_toplevel_icon_manager_v1 *icon_manager;
    struct wp_cursor_shape_manager_v1 *cursor_manager;
    struct wp_cursor_shape_device_v1 *cursor_device;
    uint32_t cursor_shape, cursor_serial, cursor_applied_serial;
    struct wl_seat *seat;
    uint32_t seat_global;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    uint32_t pointer_serial, clip_serial;

    struct wl_data_device_manager *data_device_manager;
    struct wl_data_device *data_device;
    DataOffer *offers, *dnd_ctx;
    struct wl_data_offer *dnd_offer;
    struct wl_surface *dnd_target_surface;
    int dnd_accept, dnd_have_gnome;
    double dnd_drop_x, dnd_drop_y;

    struct wl_surface *surface;
    struct xdg_surface *xs;
    struct xdg_toplevel *toplevel;
    struct wl_callback *frame_cb;
    ShmBuf bufs[NBUFS];
    int scale, fixed_scale, has_argb;
    Output outputs[MAX_OUTPUTS];
    double WIN_W, WIN_H;
    int state_w, state_h;
    int configured, dirty, quit;

    int size_hint_pending;
    double size_hint_w, size_hint_h;
    int fullscreen, restore_pending;
    double restore_w, restore_h;

    /* Viewnior-style view state: zoom is absolute (1.0 = 100%), offsets are
     * in zoomed-image pixels, and fitting follows UniFittingMode. */
    double zoom, offset_x, offset_y;
    int fitting;
    int panning;
    double pan_start_x, pan_start_y;
    double pan_start_offset_x, pan_start_offset_y;
    int axis_zoom_seen;

    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;

    cairo_surface_t *measure_surf;
    cairo_t *measure;

    int pointer_target; /* 0 none, 1 main, 2 menu */
    Menu *pointer_menu;
    Menu *menu;
    Menu *retired_menus;
    double pointer_x, pointer_y;
    int panel_hover;
    int border_anim_enabled;

    char dir[PATH_MAX];
    char (*images)[PATH_MAX];
    int n_images, cur;
    char current[PATH_MAX];
    cairo_surface_t *img;
    int img_native_w, img_native_h;     /* real image size, for zoom/fit math */
    int img_decoded_w, img_decoded_h;   /* pixels currently held in a->img */
    int img_full;                       /* 1 when the surface is full-resolution */
    double img_to_native_x, img_to_native_y; /* decoded surface -> image pixels */

    /* Window-sized rendering of a->img.  Rescaling a wallpaper-sized surface
     * into the window on every repaint was the most expensive part of a
     * frame, and most repaints (rainbow accent, menu animation, hover) do not
     * move the image at all, so the scaled layer is kept until the view
     * actually changes. */
    cairo_surface_t *img_layer;
    int img_layer_w, img_layer_h, img_layer_scale;
    cairo_surface_t *img_layer_src;
    double img_layer_zoom, img_layer_ox, img_layer_oy;
    double img_layer_nat_x, img_layer_nat_y;
    double img_layer_win_w, img_layer_win_h;
    ImageCacheEnt img_cache[IMG_CACHE_MAX];
    unsigned long img_cache_clock;

    /* Full-resolution decoding happens off the main loop.  The view draws a
     * view-sized surface immediately and swaps in the full one when ready. */
    pthread_mutex_t img_async_lock;
    pthread_cond_t img_async_cond;
    pthread_t img_async_tid;
    int img_async_started;
    char img_async_path[PATH_MAX];
    atomic_uint img_async_req;
    unsigned img_async_done_gen;
    cairo_surface_t *img_async_surface;
    int img_async_pending, img_async_quit;
    atomic_int img_async_cancel;        /* set on shutdown to stop a decode */
    /* The worker handles two job kinds: the view-sized decode of a newly
     * selected image (so opening never blocks the UI) and the capped
     * full-resolution decode.  A completed surface is handed over together
     * with the job's dimensions. */
    int img_async_kind;                 /* pending job: 0 full, 1 open */
    int img_async_nat_w, img_async_nat_h;   /* open: probed size */
    int img_async_max_w, img_async_max_h;   /* open: view-sized target */
    int img_async_surface_kind;
    int img_async_surface_nat_w, img_async_surface_nat_h;
    int img_async_surface_full;
    int img_async_wake_fd;              /* eventfd: worker wakes the main loop */

    /* Live control socket: JTLab pushes wallpaper accents and rainbow toggles
     * here, the same line protocol jtfiles and the other JT apps use. */
    int ctl_fd, ctl_client_fd;
    dev_t ctl_dev;
    ino_t ctl_ino;
    char ctl_buf[256];
    size_t ctl_len;

    volatile sig_atomic_t signal_quit;
};

/* How many pixels the current view can actually show of this image. */
static void decode_target(App *a, int nat_w, int nat_h, double zoom,
                          int *out_w, int *out_h)
{
    double s = a->scale > 0 ? (double)a->scale : 1.0;
    double w = (double)nat_w * zoom * s * DECODE_HEADROOM;
    double h = (double)nat_h * zoom * s * DECODE_HEADROOM;
    if (!isfinite(w) || w < 1.0) w = 1.0;
    if (!isfinite(h) || h < 1.0) h = 1.0;
    if (w > nat_w) w = nat_w;
    if (h > nat_h) h = nat_h;
    if (w > DECODE_MAX_DIM) w = DECODE_MAX_DIM;
    if (h > DECODE_MAX_DIM) h = DECODE_MAX_DIM;
    *out_w = (int)ceil(w);
    *out_h = (int)ceil(h);
}

static void image_set_surface(App *a, cairo_surface_t *sf, int full)
{
    if (a->img) cairo_surface_destroy(a->img);
    a->img = sf;
    /* The cached view-sized layer belongs to the old surface. */
    if (a->img_layer) {
        cairo_surface_destroy(a->img_layer);
        a->img_layer = NULL;
    }
    a->img_layer_src = NULL;
    a->img_decoded_w = sf ? cairo_image_surface_get_width(sf) : 0;
    a->img_decoded_h = sf ? cairo_image_surface_get_height(sf) : 0;
    a->img_full = sf ? full : 0;
    /* Zoom and fit are in native-image pixels; the surface may be smaller.
     * Drawing compensates with this factor instead of re-decoding on zoom. */
    a->img_to_native_x = (sf && a->img_decoded_w > 0 && a->img_native_w > 0)
        ? (double)a->img_native_w / (double)a->img_decoded_w : 1.0;
    a->img_to_native_y = (sf && a->img_decoded_h > 0 && a->img_native_h > 0)
        ? (double)a->img_native_h / (double)a->img_decoded_h : 1.0;
}

static size_t image_cache_bytes(const ImageCacheEnt *e)
{
    if (!e->sf) return 0;
    return (size_t)e->decoded_w * (size_t)e->decoded_h * 4u;
}

static void image_cache_clear(App *a)
{
    for (int i = 0; i < IMG_CACHE_MAX; i++) {
        if (a->img_cache[i].sf)
            cairo_surface_destroy(a->img_cache[i].sf);
        memset(&a->img_cache[i], 0, sizeof a->img_cache[i]);
    }
    a->img_cache_clock = 0;
}

/* Return another reference to a recently decoded surface so stepping back
 * through an album does not run ffmpeg again. */
static cairo_surface_t *image_cache_get(App *a, const char *path, int w, int h,
                                        int full, int *nat_w, int *nat_h,
                                        int *out_full)
{
    for (int i = 0; i < IMG_CACHE_MAX; i++) {
        ImageCacheEnt *e = &a->img_cache[i];
        if (!e->sf || e->decoded_w != w || e->decoded_h != h ||
            e->full != full || strcmp(e->path, path))
            continue;
        e->lru = ++a->img_cache_clock;
        *nat_w = e->native_w;
        *nat_h = e->native_h;
        *out_full = e->full;
        return cairo_surface_reference(e->sf);
    }
    return NULL;
}

static void image_cache_put(App *a, const char *path, cairo_surface_t *sf,
                            int nat_w, int nat_h, int full)
{
    if (!sf) return;
    int w = cairo_image_surface_get_width(sf);
    int h = cairo_image_surface_get_height(sf);
    size_t bytes = (size_t)w * (size_t)h * 4u;
    /* A full 6K surface is ~144 MB and belongs only in a->img, not a cache. */
    if (w < 1 || h < 1 || bytes > IMG_CACHE_BYTES / 4u) return;

    int slot = -1, oldest = -1;
    unsigned long oldest_lru = ULONG_MAX;
    size_t total = 0;
    for (int i = 0; i < IMG_CACHE_MAX; i++) {
        ImageCacheEnt *e = &a->img_cache[i];
        total += image_cache_bytes(e);
        if (!e->sf && slot < 0) slot = i;
        if (e->sf && !strcmp(e->path, path) && e->decoded_w == w &&
            e->decoded_h == h && e->full == full)
            slot = i;
        if (e->sf && e->lru < oldest_lru) {
            oldest_lru = e->lru;
            oldest = i;
        }
    }
    if (slot < 0) slot = oldest >= 0 ? oldest : 0;

    while (total + bytes > IMG_CACHE_BYTES) {
        int victim = -1;
        oldest_lru = ULONG_MAX;
        for (int i = 0; i < IMG_CACHE_MAX; i++) {
            ImageCacheEnt *e = &a->img_cache[i];
            if (i == slot || !e->sf || e->lru >= oldest_lru) continue;
            oldest_lru = e->lru;
            victim = i;
        }
        if (victim < 0) break;
        total -= image_cache_bytes(&a->img_cache[victim]);
        cairo_surface_destroy(a->img_cache[victim].sf);
        memset(&a->img_cache[victim], 0, sizeof a->img_cache[victim]);
    }

    ImageCacheEnt *e = &a->img_cache[slot];
    if (e->sf) {
        total -= image_cache_bytes(e);
        cairo_surface_destroy(e->sf);
    }
    snprintf(e->path, sizeof e->path, "%s", path);
    e->sf = cairo_surface_reference(sf);
    e->native_w = nat_w;
    e->native_h = nat_h;
    e->decoded_w = w;
    e->decoded_h = h;
    e->full = full;
    e->lru = ++a->img_cache_clock;
}

/* Drop a queued or already delivered async decode: a newer image supersedes
 * it.  The generation bump also aborts a decode that is still running. */
static void image_discard_async(App *a)
{
    if (!a->img_async_started) return;
    pthread_mutex_lock(&a->img_async_lock);
    atomic_fetch_add_explicit(&a->img_async_req, 1, memory_order_relaxed);
    if (a->img_async_surface) {
        cairo_surface_destroy(a->img_async_surface);
        a->img_async_surface = NULL;
    }
    pthread_mutex_unlock(&a->img_async_lock);
}

/* Queue the view-sized decode of a newly selected image.  The window keeps
 * showing the previous image until the worker hands the new one over, so the
 * main loop stays responsive (and closable) however long the decode takes. */
static int image_request_open(App *a, const char *path, int nat_w, int nat_h,
                              int max_w, int max_h)
{
    if (!a->img_async_started) return 0;
    pthread_mutex_lock(&a->img_async_lock);
    if (a->img_async_surface) {
        cairo_surface_destroy(a->img_async_surface);
        a->img_async_surface = NULL;
    }
    atomic_fetch_add_explicit(&a->img_async_req, 1, memory_order_relaxed);
    snprintf(a->img_async_path, sizeof a->img_async_path, "%s", path);
    a->img_async_kind = 1;
    a->img_async_nat_w = nat_w;
    a->img_async_nat_h = nat_h;
    a->img_async_max_w = max_w;
    a->img_async_max_h = max_h;
    a->img_async_pending = 1;
    pthread_cond_signal(&a->img_async_cond);
    pthread_mutex_unlock(&a->img_async_lock);
    return 1;
}

/* Open an image at the size the current view can use.  PNGs stay on the
 * direct Cairo path; other formats are scaled by ffmpeg before Cairo sees
 * them.  Recently used surfaces come from the cache, so spamming back and
 * forth through an album stays instant.  Returns 0 when nothing could be
 * loaded, 1 when a->img is ready, and 2 when the decode was handed to the
 * worker thread (adopted later by image_apply_async()). */
static int image_open_for_view(App *a, const char *path)
{
    int nat_w = 0, nat_h = 0, full = 1, tw = 0, th = 0;
    cairo_surface_t *sf = NULL;

    image_discard_async(a);

    if (image_probe_size(path, &nat_w, &nat_h) == 0) {
        double fit = 1.0;
        if (a->WIN_W > 0.0 && a->WIN_H > 0.0)
            fit = fmin(a->WIN_W / (double)nat_w, a->WIN_H / (double)nat_h);
        if (!isfinite(fit) || fit < UNI_ZOOM_MIN) fit = UNI_ZOOM_MIN;
        if (fit > 1.0) fit = 1.0;
        decode_target(a, nat_w, nat_h, fit, &tw, &th);
        if (tw >= nat_w && th >= nat_h) {
            tw = nat_w;
            th = nat_h;
            full = 1;
        } else {
            full = 0;
        }

        sf = image_cache_get(a, path, tw, th, full,
                             &nat_w, &nat_h, &full);
        if (sf) {
            a->img_native_w = nat_w;
            a->img_native_h = nat_h;
            image_set_surface(a, sf, full);
            return 1;
        }
    }

    /* Once the window exists, decode in the worker so a big image does not
     * freeze the UI.  Before that (startup), the first image must be ready
     * to size the window, so it is decoded inline. */
    if (a->surface && image_request_open(a, path, nat_w, nat_h, tw, th))
        return 2;

    if (file_is_png(path)) {
        sf = png_file_surface(path, NULL);
        if (!sf) sf = image_load(path); /* e.g. a PNG over the direct-path cap */
        full = 1;
    } else if (nat_w > 0 && !full) {
        sf = image_load_scaled(path, tw, th);
        if (!sf) { sf = image_load(path); full = 1; }
    } else {
        sf = image_load(path);
    }
    if (!sf) return 0;

    if (nat_w <= 0 || nat_h <= 0) {
        nat_w = cairo_image_surface_get_width(sf);
        nat_h = cairo_image_surface_get_height(sf);
        full = 1;
    } else if (full == 0) {
        /* ffmpeg applies EXIF orientation before scaling; ffprobe reports
         * the display dimensions. Keep fit math in sync with what we draw. */
        int dw = cairo_image_surface_get_width(sf);
        int dh = cairo_image_surface_get_height(sf);
        if (dw > 0 && dh > 0 && (nat_w > nat_h) != (dw > dh)) {
            int tmp = nat_w;
            nat_w = nat_h;
            nat_h = tmp;
        }
    }
    image_cache_put(a, path, sf, nat_w, nat_h, full);
    a->img_native_w = nat_w;
    a->img_native_h = nat_h;
    image_set_surface(a, sf, full);
    return 1;
}

/* Decodes for the main thread in the background: the view-sized open of a
 * newly selected image, and the capped full-resolution decode.  This is what
 * keeps zooming and opening responsive. */
static void *image_async_worker(void *arg)
{
    App *a = arg;
    for (;;) {
        pthread_mutex_lock(&a->img_async_lock);
        while (!a->img_async_pending && !a->img_async_quit)
            pthread_cond_wait(&a->img_async_cond, &a->img_async_lock);
        if (a->img_async_quit) {
            pthread_mutex_unlock(&a->img_async_lock);
            break;
        }
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s", a->img_async_path);
        unsigned gen = atomic_load_explicit(&a->img_async_req,
                                            memory_order_relaxed);
        int kind = a->img_async_kind;
        int nat_w = a->img_async_nat_w, nat_h = a->img_async_nat_h;
        int max_w = a->img_async_max_w, max_h = a->img_async_max_h;
        a->img_async_pending = 0;
        pthread_mutex_unlock(&a->img_async_lock);

        DecodeCancel cancel = { &a->img_async_cancel, &a->img_async_req, gen };
        int full = 1;
        cairo_surface_t *sf = kind == 1
            ? image_open_decode(path, nat_w, nat_h, max_w, max_h,
                                &cancel, &full)
            : image_load_ex(path, &cancel);

        pthread_mutex_lock(&a->img_async_lock);
        if (sf && gen == atomic_load_explicit(&a->img_async_req,
                                              memory_order_relaxed) &&
            !a->img_async_quit) {
            a->img_async_surface = sf;
            a->img_async_done_gen = gen;
            a->img_async_surface_kind = kind;
            a->img_async_surface_nat_w = nat_w;
            a->img_async_surface_nat_h = nat_h;
            a->img_async_surface_full = full;
            /* Wake the poll() in the main loop so the result is adopted at
             * once instead of on the next unrelated event. */
            if (a->img_async_wake_fd >= 0) {
                uint64_t one = 1;
                ssize_t ignored = write(a->img_async_wake_fd, &one, sizeof one);
                (void)ignored;
            }
        } else if (sf) {
            cairo_surface_destroy(sf);
        }
        pthread_mutex_unlock(&a->img_async_lock);
    }
    return NULL;
}

static void image_request_full(App *a, const char *path)
{
    if (!a->img_async_started) return;
    pthread_mutex_lock(&a->img_async_lock);
    if (a->img_async_surface) {
        cairo_surface_destroy(a->img_async_surface);
        a->img_async_surface = NULL;
    }
    /* Bump the generation first: an in-flight decode sees the mismatch and
     * aborts its ffmpeg child instead of finishing a stale image. */
    atomic_fetch_add_explicit(&a->img_async_req, 1, memory_order_relaxed);
    snprintf(a->img_async_path, sizeof a->img_async_path, "%s", path);
    a->img_async_kind = 0;
    a->img_async_pending = 1;
    pthread_cond_signal(&a->img_async_cond);
    pthread_mutex_unlock(&a->img_async_lock);
}

/* Only swap in the full decode when the fit surface is no longer sharp
 * enough.  Installing it at fit zoom makes the image visibly sharpen just
 * after opening, which reads like a resize. */
static int image_needs_full(const App *a)
{
    if (!a->img || a->img_full) return 0;
    double s = a->scale > 0 ? (double)a->scale : 1.0;
    double need_w = (double)a->img_native_w * a->zoom * s * DECODE_HEADROOM;
    double need_h = (double)a->img_native_h * a->zoom * s * DECODE_HEADROOM;
    return need_w > (double)a->img_decoded_w ||
           need_h > (double)a->img_decoded_h;
}

static void view_reset(App *a);
static void view_fit(App *a, int fitting);
static void resize_to_image(App *a);

/* Called from the event loop: adopt a completed background decode.  Open
 * decodes are always adopted; a full decode only when the view needs it.
 * No blocking and no decoding on the main thread here. */
static void image_apply_async(App *a)
{
    if (!a->img_async_started) return;
    pthread_mutex_lock(&a->img_async_lock);
    cairo_surface_t *sf = NULL;
    int kind = 0, nat_w = 0, nat_h = 0, full = 1;
    if (a->img_async_surface &&
        a->img_async_done_gen ==
            atomic_load_explicit(&a->img_async_req, memory_order_relaxed) &&
        (a->img_async_surface_kind == 1 || image_needs_full(a))) {
        sf = a->img_async_surface;
        a->img_async_surface = NULL;
        kind = a->img_async_surface_kind;
        nat_w = a->img_async_surface_nat_w;
        nat_h = a->img_async_surface_nat_h;
        full = a->img_async_surface_full;
    }
    pthread_mutex_unlock(&a->img_async_lock);
    if (!sf) return;

    if (kind == 1) {
        /* A newly selected image finished decoding: adopt it exactly like
         * the direct path in image_open_for_view() would have. */
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s", a->img_async_path);
        int first = !a->img;
        if (nat_w <= 0 || nat_h <= 0) {
            nat_w = cairo_image_surface_get_width(sf);
            nat_h = cairo_image_surface_get_height(sf);
            full = 1;
        } else if (!full) {
            int dw = cairo_image_surface_get_width(sf);
            int dh = cairo_image_surface_get_height(sf);
            if (dw > 0 && dh > 0 && (nat_w > nat_h) != (dw > dh)) {
                int tmp = nat_w;
                nat_w = nat_h;
                nat_h = tmp;
            }
        }
        image_cache_put(a, path, sf, nat_w, nat_h, full);
        a->img_native_w = nat_w;
        a->img_native_h = nat_h;
        image_set_surface(a, sf, full);
        if (!a->img_full) image_request_full(a, path);
        if (first) {
            resize_to_image(a);
            if (a->fullscreen) view_fit(a, a->fitting);
        } else {
            view_reset(a);
        }
        a->dirty = 1;
        return;
    }

    /* The full decode is authoritative for dimensions (EXIF rotation). */
    int w = cairo_image_surface_get_width(sf);
    int h = cairo_image_surface_get_height(sf);
    if (w > 0 && h > 0) {
        a->img_native_w = w;
        a->img_native_h = h;
    }
    image_set_surface(a, sf, 1);
    a->dirty = 1;
}

static volatile sig_atomic_t g_signal_quit;
static App *g_app;

static void menu_close_tree(App *a);
static void menu_draw(App *a, Menu *m);
static void menu_close_rec(App *a, Menu *m);
static int menu_hit(const Menu *m, double x, double y);
static void menu_open(App *a, uint32_t serial, int x, int y);
static void menu_activate(App *a, Menu *m, int idx);
static void image_show(App *a, int idx);
static void set_wallpaper(const char *path);
static int app_draw(App *a);
static void update_cursor(App *a);
static void clear_size_hint(App *a);
static void request_window_size(App *a, double w, double h);
static void resize_to_image(App *a);
static void clamp_offset(App *a, double *x, double *y);
static void view_reset(App *a);
static void view_fit(App *a, int fitting);
static void zoom_at(App *a, double x, double y, double factor);
static void image_apply_async(App *a);
static void toggle_fullscreen(App *a);
static int panel_button_hit(App *a, double x, double y);

/* ------------------------------------------------------------------ */
/*  Shared config — the same files jtfiles reads at startup            */
/* ------------------------------------------------------------------ */

#define ACCENT_CONF_PATH "/etc/jt/accent.conf"
#define RAINBOW_CONF_PATH "/etc/jt/rainbow.conf"

static time_t accent_conf_mtime;
static int accent_cli_override;

static void accent_load_default(void)
{
    struct stat st;
    if (stat(ACCENT_CONF_PATH, &st) == 0) accent_conf_mtime = st.st_mtime;
    FILE *f = fopen(ACCENT_CONF_PATH, "r");
    if (!f) return;
    char buf[64];
    if (fgets(buf, sizeof buf, f)) {
        char *s = buf;
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
        char *e = s + strlen(s);
        while (e > s && (e[-1] == ' ' || e[-1] == '\t' ||
                         e[-1] == '\n' || e[-1] == '\r')) *--e = '\0';
        unsigned rgb;
        if (accent_parse(s, &rgb)) accent_set(rgb);
    }
    fclose(f);
}

static void rainbow_load_default(void)
{
    FILE *f = fopen(RAINBOW_CONF_PATH, "r");
    if (!f) return;
    char buf[64];
    if (fgets(buf, sizeof buf, f)) {
        char *nl = strpbrk(buf, "\r\n");
        if (nl) *nl = '\0';
        static const char prefix[] = "rainbow=";
        if (!strncmp(buf, prefix, sizeof(prefix) - 1) &&
            !strcmp(buf + sizeof(prefix) - 1, "on"))
            rainbow_set(1, mono_sec());
    }
    fclose(f);
}

static int accent_cli(int *argc, char **argv)
{
    accent_load_default();
    rainbow_load_default();
    for (int i = 1; i < *argc; i++) {
        const char *value = NULL;
        int consumed = 0;
        if (!strcmp(argv[i], "--rainbow") || !strcmp(argv[i], "rainbow")) {
            rainbow_set(1, mono_sec());
            for (int j = i; j + 1 < *argc; j++) argv[j] = argv[j + 1];
            (*argc)--;
            i--;
            continue;
        }
        if (!strcmp(argv[i], "--accent")) {
            if (i + 1 >= *argc) {
                fprintf(stderr, "jtimv: --accent requires a color\n");
                return 0;
            }
            value = argv[i + 1];
            consumed = 2;
        } else if (!strncmp(argv[i], "--accent=", 9)) {
            value = argv[i] + 9;
            consumed = 1;
        } else if (argv[i][0] == '#') {
            value = argv[i];
            consumed = 1;
        } else if (i == 1) {
            unsigned candidate;
            if (accent_parse(argv[i], &candidate)) {
                value = argv[i];
                consumed = 1;
            }
        }
        if (!value) continue;
        unsigned rgb;
        if (!accent_parse(value, &rgb)) {
            fprintf(stderr, "jtimv: invalid accent color '%s' (expected #RRGGBB)\n",
                    value);
            return 0;
        }
        accent_set(rgb);
        accent_cli_override = 1;
        for (int j = i; j + consumed < *argc; j++) argv[j] = argv[j + consumed];
        *argc -= consumed;
        i--;
    }
    return 1;
}

/* Apply an accent change from either the config file or the control socket.
 * An explicit colour must clear rainbow even when it matches the hue that is
 * currently on screen. */
static void accent_propagate(App *a, unsigned rgb)
{
    if (!rainbow_mode && accent_rgb == rgb) return;
    accent_set(rgb);
    if (a) {
        a->dirty = 1;
        if (a->menu) a->menu->dirty = 1;
    }
}

/* Follow /etc/jt/accent.conf at runtime, exactly like jtfiles does. */
static void accent_conf_poll(App *a)
{
    (void)a;
    if (accent_cli_override) return;
    struct stat st;
    if (stat(ACCENT_CONF_PATH, &st) != 0) return;
    if (accent_conf_mtime != 0 && st.st_mtime == accent_conf_mtime) return;
    accent_conf_mtime = st.st_mtime;
    if (rainbow_mode) return; /* rainbow owns the accent, consume the change */
    FILE *f = fopen(ACCENT_CONF_PATH, "r");
    if (!f) return;
    char buf[64];
    if (fgets(buf, sizeof buf, f)) {
        char *s = buf;
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
        char *e = s + strlen(s);
        while (e > s && (e[-1] == ' ' || e[-1] == '\t' ||
                         e[-1] == '\n' || e[-1] == '\r')) *--e = '\0';
        unsigned rgb;
        if (accent_parse(s, &rgb))
            accent_propagate(a, rgb);
    }
    fclose(f);
}

static int appearance_config_bool(const char *value)
{
    if (!strcasecmp(value, "true")) return 1;
    if (!strcasecmp(value, "false")) return 0;
    return 0;
}

/* ~/.config/jt/appearance.conf — same keys/default as jtfiles/jtlabwc. */
static void appearance_config_load(App *a)
{
    a->border_anim_enabled = 0;
    const char *home = getenv("HOME");
    if (!home || !*home) return;
    char path[512];
    snprintf(path, sizeof path, "%s/.config/jt/%s", home, APPEARANCE_CONFIG);
    FILE *file = fopen(path, "r");
    if (!file) return;
    char line[256];
    while (fgets(line, sizeof line, file)) {
        char *text = line;
        while (*text == ' ' || *text == '\t') text++;
        char *end = text + strlen(text);
        while (end > text && (end[-1] == '\n' || end[-1] == '\r' ||
                              end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
        if (!*text || *text == '#') continue;
        char *key = "";
        char *value = text;
        char *equals = strchr(text, '=');
        if (equals) {
            *equals = '\0';
            key = text;
            value = equals + 1;
            char *key_end = key + strlen(key);
            while (key_end > key && (key_end[-1] == ' ' || key_end[-1] == '\t'))
                *--key_end = '\0';
            while (*value == ' ' || *value == '\t') value++;
        }
        if (!*value) continue;
        if (!*key || !strcmp(key, "accent_border_animation") ||
            !strcmp(key, "jtlabwc_border_anim_enabled"))
            a->border_anim_enabled = appearance_config_bool(value);
    }
    fclose(file);
}

static void state_path(char *out, size_t n)
{
    const char *base = getenv("XDG_STATE_HOME");
    if (base && *base) { snprintf(out, n, "%s/jt/jtimv.conf", base); return; }
    const char *home = getenv("HOME");
    if (!home || !*home) home = ".";
    snprintf(out, n, "%s/.local/state/jt/jtimv.conf", home);
}

static void state_mkdir_p(const char *path)
{
    char tmp[512];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof tmp) return;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        mkdir(tmp, 0755);
        *p = '/';
    }
    mkdir(tmp, 0755);
}

static void state_load(App *a)
{
    a->state_w = a->state_h = 0;
    char path[512];
    state_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char key[64], value[128];
        if (sscanf(line, " %63[^= \t] = %127[^\n]", key, value) != 2) continue;
        int v = atoi(value);
        if (!strcmp(key, "width") && v >= MIN_W && v <= 16384) a->state_w = v;
        else if (!strcmp(key, "height") && v >= MIN_H && v <= 16384)
            a->state_h = v;
    }
    fclose(f);
}

static void state_save(App *a)
{
    if (a->WIN_W <= 0 || a->WIN_H <= 0) return;
    char path[512];
    state_path(path, sizeof path);
    char dir[512];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = '\0'; state_mkdir_p(dir); }
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "width=%d\nheight=%d\n", (int)a->WIN_W, (int)a->WIN_H);
    fclose(f);
}

/* ------------------------------------------------------------------ */
/*  Wallpaper — use the state file JTLab reads on startup              */
/* ------------------------------------------------------------------ */

static void mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof tmp) return;
    memcpy(tmp, path, n + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        mkdir(tmp, 0755);
        *p = '/';
    }
    mkdir(tmp, 0755);
}

static int copy_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) { close(in); return -1; }
    char buf[64 * 1024];
    ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w > 0) off += w;
            else if (w < 0 && errno == EINTR) continue;
            else { close(in); close(out); return -1; }
        }
    }
    close(in);
    close(out);
    return 0;
}

static void spawn_detached(char *const argv[])
{
    pid_t pid = fork();
    if (pid != 0) return;
    setsid();
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO) close(devnull);
    }
    execvp(argv[0], (char *const *)argv);
    _exit(127);
}

static int ctl_send(const char *app, const char *msg)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !*rt) rt = "/tmp";
    char path[512];
    snprintf(path, sizeof path, "%s/%s-ctl.sock", rt, app);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);
    int ok = connect(fd, (struct sockaddr *)&addr, sizeof addr);
    if (ok == 0) {
        ssize_t ignored = write(fd, msg, strlen(msg));
        (void)ignored;
    }
    close(fd);
    return ok;
}

static void set_wallpaper(const char *path)
{
    if (!path || !*path) return;
    char abs[PATH_MAX];
    if (!realpath(path, abs)) {
        snprintf(abs, sizeof abs, "%s", path);
    }
    if (access(abs, R_OK) != 0) return;

    const char *home = getenv("HOME");
    if (!home || !*home) return;

    /* Keep a private copy in the cache so a wallpaper on another drive stays
     * available when that drive is unplugged. This is deliberately outside
     * ~/Wallpapers, so it does not get added to JTLab's picker grid. */
    char cache_dir[PATH_MAX];
    snprintf(cache_dir, sizeof cache_dir, "%s/.cache/Wallpapers/jtimv", home);
    mkdir_p(cache_dir);

    const char *base = strrchr(abs, '/');
    base = base ? base + 1 : abs;
    char saved[PATH_MAX];
    snprintf(saved, sizeof saved, "%s/%s", cache_dir, base);
    if (strcmp(abs, saved) && copy_file(abs, saved) != 0)
        snprintf(saved, sizeof saved, "%s", abs);

    char state_dir[PATH_MAX], state_file[PATH_MAX], tmp[PATH_MAX];
    snprintf(state_dir, sizeof state_dir, "%s/.cache/wallpaper-browser", home);
    mkdir_p(state_dir);
    snprintf(state_file, sizeof state_file, "%s/current.txt", state_dir);
    snprintf(tmp, sizeof tmp, "%s/current.txt.tmp", state_dir);
    FILE *f = fopen(tmp, "w");
    if (f) {
        fprintf(f, "1\n%s\n", saved);
        fclose(f);
        rename(tmp, state_file);
    }

    char *notify[] = { (char *)"notify-send", (char *)"Wallpaper Changed",
                       (char *)saved, NULL };
    spawn_detached(notify);

    /* Push the change into the running bar with the same "wallpaper"
     * command jtlabctl -w sends, so the bar repaints and re-derives its
     * accent without restarting. The state file above remains the fallback
     * when JTLab is not running yet. */
    char msg[PATH_MAX + 16];
    snprintf(msg, sizeof msg, "wallpaper %s\n", saved);
    if (ctl_send("jtlab", msg) != 0)
        fprintf(stderr, "jtimv: jtlab is not running; wallpaper saved for next start\n");
}

/* ------------------------------------------------------------------ */
/*  Cairo buffers / Wayland helpers                                    */
/* ------------------------------------------------------------------ */

static int create_anon_file(size_t size)
{
    int fd = memfd_create("jtimv", MFD_CLOEXEC);
    if (fd >= 0) {
        if (ftruncate(fd, (off_t)size) == 0) return fd;
        close(fd);
    }
    const char *dir = getenv("XDG_RUNTIME_DIR");
    char path[512];
    snprintf(path, sizeof path, "%s/jtimv-XXXXXX", (dir && *dir) ? dir : "/tmp");
    fd = mkstemp(path);
    if (fd < 0) return -1;
    unlink(path);
    if (ftruncate(fd, (off_t)size) < 0) { close(fd); return -1; }
    return fd;
}

static void shm_buffer_destroy(ShmBuf *b)
{
    if (b->buffer) { wl_buffer_destroy(b->buffer); b->buffer = NULL; }
    if (b->data) { munmap(b->data, b->size); b->data = NULL; }
    b->size = 0;
    b->w = b->h = 0;
    b->busy = b->retired = 0;
    b->owner = NULL;
}

static void buffer_release(void *data, struct wl_buffer *buffer)
{
    (void)buffer;
    ShmBuf *b = data;
    int retired = b->retired;
    Menu *owner = retired ? b->owner : NULL;
    b->busy = 0;
    if (!retired) return;
    shm_buffer_destroy(b);
    b->owner = NULL;
    if (owner && owner->pending_bufs > 0 && --owner->pending_bufs == 0)
        free(owner);
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static int shm_buffer_create(App *a, ShmBuf *b, int w, int h)
{
    if (w <= 0 || h <= 0 || w > INT32_MAX / 4) return -1;
    int stride = w * 4;
    size_t size = (size_t)stride * (size_t)h;
    if (size > INT32_MAX) return -1;
    int fd = create_anon_file(size);
    if (fd < 0) return -1;
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return -1; }
    struct wl_shm_pool *pool = wl_shm_create_pool(a->shm, fd, (int32_t)size);
    if (!pool) { munmap(data, size); close(fd); return -1; }
    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride,
                                          WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (!b->buffer) { munmap(data, size); return -1; }
    b->data = data;
    b->size = size;
    b->w = w;
    b->h = h;
    b->busy = 0;
    b->retired = 0;
    b->owner = NULL;
    wl_buffer_add_listener(b->buffer, &buffer_listener, b);
    return 0;
}

static ShmBuf *next_buffer(App *a, ShmBuf *bufs, int count, int w, int h)
{
    for (int i = 0; i < count; i++) {
        ShmBuf *b = &bufs[i];
        if (b->buffer && !b->busy && !b->retired && b->w == w && b->h == h)
            return b;
    }
    for (int i = 0; i < count; i++) {
        ShmBuf *b = &bufs[i];
        if (!b->buffer && shm_buffer_create(a, b, w, h) == 0) return b;
    }
    for (int i = 0; i < count; i++) {
        ShmBuf *b = &bufs[i];
        if (b->buffer && !b->busy && !b->retired) {
            shm_buffer_destroy(b);
            if (shm_buffer_create(a, b, w, h) == 0) return b;
        }
    }
    return NULL;
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    (void)time;
    App *a = data;
    if (a->frame_cb == cb) a->frame_cb = NULL;
    wl_callback_destroy(cb);
}

static const struct wl_callback_listener frame_listener = {
    .done = frame_done,
};

static void request_frame(App *a)
{
    if (!a->surface || a->frame_cb) return;
    a->frame_cb = wl_surface_frame(a->surface);
    if (a->frame_cb) wl_callback_add_listener(a->frame_cb, &frame_listener, a);
}

static void recalc_scale(App *a)
{
    if (a->fixed_scale) return;
    int s = 0;
    for (int i = 0; i < MAX_OUTPUTS; i++)
        if (a->outputs[i].output && a->outputs[i].entered &&
            a->outputs[i].scale > s)
            s = a->outputs[i].scale;
    if (s < 1) s = 1;
    if (s > 3) s = 3;
    if (s == a->scale) return;
    a->scale = s;
    if (a->surface && wl_surface_get_version(a->surface) >= 3)
        wl_surface_set_buffer_scale(a->surface, s);
    for (int i = 0; i < NBUFS; i++) {
        ShmBuf *b = &a->bufs[i];
        if (!b->buffer) continue;
        if (b->busy) b->retired = 1;
        else shm_buffer_destroy(b);
    }
    a->dirty = 1;
}

static void shm_format(void *data, struct wl_shm *shm, uint32_t format)
{
    (void)shm;
    App *a = data;
    if (format == WL_SHM_FORMAT_ARGB8888) a->has_argb = 1;
}

static const struct wl_shm_listener shm_listener = { .format = shm_format };

static void wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_listener = { .ping = wm_ping };

static void xs_configure(void *data, struct xdg_surface *xs, uint32_t serial)
{
    xdg_surface_ack_configure(xs, serial);
    App *a = data;
    a->configured = 1;
    a->dirty = 1;
}

static const struct xdg_surface_listener xs_listener = {
    .configure = xs_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *t,
                               int32_t width, int32_t height,
                               struct wl_array *states)
{
    (void)t;
    App *a = data;

    int was_fullscreen = a->fullscreen;
    int full = 0;
    uint32_t *st = states->data;
    for (size_t i = 0; i < states->size / sizeof(*st); i++)
        if (st[i] == XDG_TOPLEVEL_STATE_FULLSCREEN) full = 1;

    /* Remember the windowed size so we can restore it later. */
    if (full && !was_fullscreen && !a->restore_pending) {
        a->restore_w = a->WIN_W;
        a->restore_h = a->WIN_H;
        a->restore_pending = 1;
    }
    a->fullscreen = full;

    if (width > 0 && height > 0) {
        a->WIN_W = (double)width;
        a->WIN_H = (double)height;
        if (a->WIN_W < MIN_W) a->WIN_W = MIN_W;
        if (a->WIN_H < MIN_H) a->WIN_H = MIN_H;
        if (!full) {
            a->state_w = (int)a->WIN_W;
            a->state_h = (int)a->WIN_H;
        }
    }

    if (a->size_hint_pending && !full) {
        a->WIN_W = a->size_hint_w;
        a->WIN_H = a->size_hint_h;
        clear_size_hint(a);
    } else if (full && a->size_hint_pending) {
        clear_size_hint(a);
    }

    if (a->xs)
        xdg_surface_set_window_geometry(a->xs, 0, 0,
                                        (int)a->WIN_W, (int)a->WIN_H);
    /* Viewnior: size_allocate() re-runs zoom_to_fit() while fitting is on. */
    if (a->fitting != UNI_FITTING_NONE)
        view_fit(a, a->fitting);
    clamp_offset(a, &a->offset_x, &a->offset_y);

    if (!full && was_fullscreen && a->restore_pending) {
        a->restore_pending = 0;
        request_window_size(a, a->restore_w, a->restore_h);
    }
    a->dirty = 1;
}

static void toplevel_close(void *data, struct xdg_toplevel *t)
{
    (void)t;
    App *a = data;
    menu_close_tree(a);
    a->dirty = 0;
    a->quit = 1;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure, .close = toplevel_close,
};

static void deco_configure(void *data,
                           struct zxdg_toplevel_decoration_v1 *dec,
                           uint32_t mode)
{
    (void)data; (void)dec; (void)mode;
}

static const struct zxdg_toplevel_decoration_v1_listener deco_listener = {
    .configure = deco_configure,
};

static void output_logical_size(const Output *out, double *w, double *h)
{
    int mw = out->mode_w ? out->mode_w : out->pref_w;
    int mh = out->mode_h ? out->mode_h : out->pref_h;
    if (out->transform & 1) { int t = mw; mw = mh; mh = t; }
    if (mw <= 0 || mh <= 0) {
        mw = (int)FALLBACK_SCREEN_W;
        mh = (int)FALLBACK_SCREEN_H;
    }
    int scale = out->scale > 0 ? out->scale : 1;
    *w = (double)mw / (double)scale;
    *h = (double)mh / (double)scale;
}

/* Logical size of the largest output the window is on (or any output).
 * wl_output scale is divided out, so HiDPI outputs behave the same. */
static void screen_size(App *a, double *w, double *h)
{
    int any_entered = 0;
    for (int i = 0; i < MAX_OUTPUTS; i++)
        if (a->outputs[i].output && a->outputs[i].entered) any_entered = 1;

    double best = 0.0, bw = FALLBACK_SCREEN_W, bh = FALLBACK_SCREEN_H;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        Output *o = &a->outputs[i];
        if (!o->output || (any_entered && !o->entered)) continue;
        double ow, oh;
        output_logical_size(o, &ow, &oh);
        double area = ow * oh;
        if (area > best) { best = area; bw = ow; bh = oh; }
    }
    *w = bw;
    *h = bh;
}

static void output_geometry(void *data, struct wl_output *o, int32_t x,
                            int32_t y, int32_t phys_w, int32_t phys_h,
                            int32_t subpixel, const char *make,
                            const char *model, int32_t transform)
{
    (void)o; (void)x; (void)y; (void)phys_w; (void)phys_h;
    (void)subpixel; (void)make; (void)model;
    Output *out = data;
    out->transform = transform;
}

static void output_mode(void *data, struct wl_output *o, uint32_t flags,
                        int32_t w, int32_t h, int32_t refresh)
{
    (void)o; (void)refresh;
    Output *out = data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        out->mode_w = w;
        out->mode_h = h;
    } else if (!out->pref_w) {
        out->pref_w = w;
        out->pref_h = h;
    }
}

static void output_done(void *data, struct wl_output *o)
{
    (void)data; (void)o;
}

static void output_scale(void *data, struct wl_output *o, int32_t factor)
{
    (void)o;
    Output *out = data;
    if (factor < 1) factor = 1;
    out->scale = factor;
    if (out->entered) recalc_scale(out->app);
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry, .mode = output_mode,
    .done = output_done, .scale = output_scale,
};

static void surface_enter(void *data, struct wl_surface *surface,
                          struct wl_output *output)
{
    (void)surface;
    App *a = data;
    for (int i = 0; i < MAX_OUTPUTS; i++)
        if (a->outputs[i].output == output) a->outputs[i].entered = 1;
    recalc_scale(a);
}

static void surface_leave(void *data, struct wl_surface *surface,
                          struct wl_output *output)
{
    (void)surface;
    App *a = data;
    for (int i = 0; i < MAX_OUTPUTS; i++)
        if (a->outputs[i].output == output) a->outputs[i].entered = 0;
    recalc_scale(a);
}

static const struct wl_surface_listener surface_listener = {
    .enter = surface_enter, .leave = surface_leave,
};

/* ------------------------------------------------------------------ */
/*  Classic context menu — geometry and paint copied from jtfiles      */
/* ------------------------------------------------------------------ */

static void menu_retired_cleanup(App *a)
{
    Menu *m = a->retired_menus;
    a->retired_menus = NULL;
    while (m) {
        Menu *next = m->retired_next;
        for (int i = 0; i < 2; i++) shm_buffer_destroy(&m->bufs[i]);
        free(m);
        m = next;
    }
}

static void menu_measure(App *a, Menu *m)
{
    cairo_t *cr = a->measure;
    double w = 150.0;
    for (int i = 0; i < m->n; i++) {
        MenuItem *it = &m->items[i];
        if (it->kind == 1) continue;
        double x = 14.0 + text_width(cr, it->label, 13, 400, 0.0);
        if (it->shortcut[0])
            x += 14.0 + text_width(cr, it->shortcut, 11, 400, 0.0);
        if (x > w) w = x;
    }
    int content = 10;
    for (int i = 0; i < m->n; i++) content += m->items[i].kind == 1 ? 9 : 26;
    m->h = content;
    m->w = (int)ceil(w + 14.0);
    m->dirty = 1;
}

static void popup_configure(void *data, struct xdg_popup *popup,
                            int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void)popup; (void)x; (void)y; (void)w; (void)h;
    Menu *m = data;
    if (!m->configured && m->app && m->app->border_anim_enabled) {
        m->popup_anim_start = mono_sec();
        m->popup_anim_active = 1;
    }
    m->configured = 1;
    m->dirty = 1;
}

static void popup_done(void *data, struct xdg_popup *popup)
{
    (void)popup;
    Menu *m = data;
    m->done = 1;
    m->dirty = 1;
}

static const struct xdg_popup_listener popup_listener = {
    .configure = popup_configure, .popup_done = popup_done,
};

static void popup_xs_configure(void *data, struct xdg_surface *xs,
                               uint32_t serial)
{
    xdg_surface_ack_configure(xs, serial);
    Menu *m = data;
    m->dirty = 1;
}

static const struct xdg_surface_listener popup_xs_listener = {
    .configure = popup_xs_configure,
};

static void menu_close_one(App *a, Menu *m)
{
    if (!m) return;
    if (a && a->menu == m) a->menu = NULL;
    if (a && a->pointer_menu == m) a->pointer_menu = NULL;
    if (m->frame_cb) { wl_callback_destroy(m->frame_cb); m->frame_cb = NULL; }
    if (m->popup) { xdg_popup_destroy(m->popup); m->popup = NULL; }
    if (m->xs) { xdg_surface_destroy(m->xs); m->xs = NULL; }
    if (m->surface) { wl_surface_destroy(m->surface); m->surface = NULL; }

    int pending = 0;
    for (int i = 0; i < 2; i++) {
        ShmBuf *b = &m->bufs[i];
        if (!b->buffer) continue;
        b->owner = m;
        if (b->busy) { b->retired = 1; pending++; }
        else shm_buffer_destroy(b);
    }
    if (pending && a) {
        m->pending_bufs = pending;
        m->retired_next = a->retired_menus;
        a->retired_menus = m;
        return;
    }
    free(m);
}

static void menu_close_rec(App *a, Menu *m)
{
    menu_close_one(a, m);
}

static void menu_close_tree(App *a)
{
    menu_close_rec(a, a->menu);
    a->menu = NULL;
    a->pointer_menu = NULL;
}

static Menu *menu_create(App *a, uint32_t serial, int x, int y)
{
    Menu *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    m->app = a;
    m->n = 3;
    m->items[0].kind = 0; m->items[0].id = M_WALLPAPER;
    snprintf(m->items[0].label, sizeof m->items[0].label, "Set as wallpaper");
    m->items[0].enabled = a->img ? 1 : 0;
    m->items[1].kind = 1;
    m->items[2].kind = 0; m->items[2].id = M_CLOSE;
    snprintf(m->items[2].label, sizeof m->items[2].label, "Close");
    m->items[2].enabled = 1;
    menu_measure(a, m);

    m->surface = wl_compositor_create_surface(a->compositor);
    if (!m->surface) { free(m); return NULL; }
    m->xs = xdg_wm_base_get_xdg_surface(a->wm_base, m->surface);
    if (!m->xs) { wl_surface_destroy(m->surface); free(m); return NULL; }
    xdg_surface_add_listener(m->xs, &popup_xs_listener, m);

    struct xdg_positioner *pos = xdg_wm_base_create_positioner(a->wm_base);
    if (!pos) {
        xdg_surface_destroy(m->xs);
        wl_surface_destroy(m->surface);
        free(m);
        return NULL;
    }
    xdg_positioner_set_size(pos, m->w, m->h);
    xdg_positioner_set_anchor_rect(pos, x, y, 1, 1);
    xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_constraint_adjustment(pos,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X |
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y |
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
    m->popup = xdg_surface_get_popup(m->xs, a->xs, pos);
    xdg_positioner_destroy(pos);
    if (!m->popup) {
        xdg_surface_destroy(m->xs);
        wl_surface_destroy(m->surface);
        free(m);
        return NULL;
    }
    xdg_popup_add_listener(m->popup, &popup_listener, m);
    xdg_surface_set_window_geometry(m->xs, 0, 0, m->w, m->h);
    if (a->seat) xdg_popup_grab(m->popup, a->seat, serial);
    if (wl_surface_get_version(m->surface) >= 3 && a->scale > 0)
        wl_surface_set_buffer_scale(m->surface, a->scale);
    wl_surface_commit(m->surface);
    return m;
}

static void menu_open(App *a, uint32_t serial, int x, int y)
{
    menu_close_tree(a);
    a->menu = menu_create(a, serial, x, y);
    a->dirty = 1;
}

static int menu_hit(const Menu *m, double x, double y)
{
    if (x < 0 || y < 0 || x > m->w || y > m->h) return -1;
    int cy = 5;
    for (int i = 0; i < m->n; i++) {
        int hh = m->items[i].kind == 1 ? 9 : 26;
        if (y >= cy && y < cy + hh)
            return m->items[i].kind == 1 ? -1 : i;
        cy += hh;
    }
    return -1;
}

static void draw_sel_lap(cairo_t *cr, double x, double y,
                         double w, double h, double r, double progress)
{
    double top = w - 2.0 * r, side = h - 2.0 * r;
    double perimeter = 2.0 * (top + side) + 2.0 * PI * r;
    if (perimeter <= 2.0) return;
    double start = 1.5 * top + side + PI * r;
    double travelled = progress * perimeter;
    double seg = fmin(SEL_LAP_MAX_SEG, fmax(SEL_LAP_MIN_SEG, perimeter / 10.0));
    seg = fmin(seg, perimeter / 2.0);
    double alpha = 1.0;
    if (progress < 0.08) alpha = progress / 0.08;
    else if (progress > 0.92) alpha = (1.0 - progress) / 0.08;
    if (alpha <= 0.0) return;
    cairo_save(cr);
    double dash[2] = { seg, perimeter - seg };
    cairo_set_dash(cr, dash, 2, -fmod(start + travelled, perimeter));
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    rounded_rect(cr, x, y, w, h, r);
    rgba(cr, C_ACCENT_HI, alpha * 0.18);
    cairo_set_line_width(cr, SEL_LAP_WIDTH + 5.0);
    cairo_stroke(cr);
    rounded_rect(cr, x, y, w, h, r);
    rgba(cr, C_ACCENT_HI, alpha);
    cairo_set_line_width(cr, SEL_LAP_WIDTH);
    cairo_stroke(cr);
    cairo_restore(cr);
}

static void menu_paint(App *a, Menu *m, ShmBuf *b)
{
    cairo_surface_t *surf = cairo_image_surface_create_for_data(
        b->data, CAIRO_FORMAT_ARGB32, b->w, b->h, b->w * 4);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return;
    }
    cairo_t *cr = cairo_create(surf);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_scale(cr, a->scale, a->scale);

    int popup_lap = m->popup_anim_active &&
                    (mono_sec() - m->popup_anim_start) * 1000.0 < SEL_LAP_MS;
    double progress = popup_lap
        ? ((mono_sec() - m->popup_anim_start) * 1000.0) / SEL_LAP_MS : 1.0;

    cairo_save(cr);
    rounded_rect(cr, 0.0, 0.0, m->w, m->h, 8.0);
    cairo_clip(cr);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.45);
    rounded_rect(cr, 2.0, 4.0, m->w, m->h, 8.0);
    cairo_fill(cr);
    cairo_restore(cr);

    cairo_pattern_t *g = cairo_pattern_create_linear(0, 0, 0, m->h);
    cairo_pattern_add_color_stop_rgba(g, 0, R_(0x1A1B1D), G_(0x1A1B1D),
                                      B_(0x1A1B1D), 0.98);
    cairo_pattern_add_color_stop_rgba(g, 1, R_(0x111113), G_(0x111113),
                                      B_(0x111113), 0.98);
    cairo_set_source(cr, g);
    rounded_rect(cr, 0, 0, m->w, m->h, 8.0);
    cairo_fill(cr);
    cairo_pattern_destroy(g);
    rgba(cr, C_BORDER, 0.85);
    cairo_set_line_width(cr, 1.0);
    rounded_rect(cr, 0.5, 0.5, m->w - 1.0, m->h - 1.0, 7.5);
    cairo_stroke(cr);
    if (popup_lap)
        draw_sel_lap(cr, 2.5, 2.5, m->w - 5.0, m->h - 5.0, 6.0, progress);

    int cy = 5;
    for (int i = 0; i < m->n; i++) {
        MenuItem *it = &m->items[i];
        int hh = it->kind == 1 ? 9 : 26;
        if (it->kind == 1) {
            rgba(cr, C_FG, 0.09);
            cairo_set_line_width(cr, 1.0);
            cairo_move_to(cr, 8.0, cy + 4.0);
            cairo_line_to(cr, m->w - 8.0, cy + 4.0);
            cairo_stroke(cr);
        } else {
            int hot = i == m->hover && it->enabled;
            if (hot) {
                rgba(cr, C_ACCENT, 0.28);
                rounded_rect(cr, 5.0, cy, m->w - 10.0, hh, 4.0);
                cairo_fill(cr);
            }
            unsigned col = it->enabled ? (hot ? C_FG : 0xE8E8E8) : C_FAINT;
            text_draw(cr, it->label, 13, 400, col, 0.97,
                      14.0, cy + 5.0, ALIGN_LEFT, 0.0);
            if (it->shortcut[0])
                text_draw(cr, it->shortcut, 11, 400, C_FAINT, 0.9,
                          m->w - 14.0, cy + 6.0, ALIGN_RIGHT, 0.0);
        }
        cy += hh;
    }
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    cairo_surface_destroy(surf);
}

static void menu_draw(App *a, Menu *m)
{
    if (!m || !m->surface || !m->configured || m->done || !m->dirty) return;
    int w = (int)lround(m->w * a->scale);
    int h = (int)lround(m->h * a->scale);
    if (w <= 0 || h <= 0) return;
    ShmBuf *b = next_buffer(a, m->bufs, 2, w, h);
    if (!b) return;
    menu_paint(a, m, b);
    wl_surface_attach(m->surface, b->buffer, 0, 0);
    wl_surface_damage(m->surface, 0, 0, w, h);
    wl_surface_commit(m->surface);
    b->busy = 1;
    m->dirty = 0;
}

static void menu_activate(App *a, Menu *m, int idx)
{
    if (idx < 0 || idx >= m->n) return;
    MenuItem *it = &m->items[idx];
    int id = it->id;
    menu_close_tree(a);
    if (!it->enabled) return;
    if (id == M_WALLPAPER) set_wallpaper(a->current);
    else if (id == M_CLOSE) a->quit = 1;
}

static int menu_anim_active(App *a)
{
    Menu *m = a->menu;
    return m && m->popup_anim_active &&
           (mono_sec() - m->popup_anim_start) * 1000.0 < SEL_LAP_MS;
}

/* ------------------------------------------------------------------ */
/*  Images / navigation                                                */
/* ------------------------------------------------------------------ */

static void panel_geometry(App *a, double *x, double *y)
{
    *x = fmax(4.0, a->WIN_W - PANEL_W - PANEL_MARGIN);
    *y = fmax(4.0, a->WIN_H - PANEL_H - PANEL_MARGIN);
}

static int panel_button_hit(App *a, double x, double y)
{
    double px, py;
    panel_geometry(a, &px, &py);
    if (x < px || y < py || x > px + PANEL_W || y > py + PANEL_H)
        return -1;
    double bx = px + PANEL_PAD;
    double by = py + PANEL_PAD;
    for (int i = 0; i < 3; i++) {
        double cx = bx + (double)i * (PANEL_BTN + PANEL_GAP);
        if (x >= cx && x <= cx + PANEL_BTN &&
            y >= by && y <= by + PANEL_BTN)
            return i + 1;
    }
    return -1;
}

static void image_dimensions(App *a, double *w, double *h)
{
    /* Zoom/fit math must use the image's real size even when the surface
     * currently holds a smaller, view-sized decode. */
    if (a->img && a->img_native_w > 0 && a->img_native_h > 0) {
        *w = (double)a->img_native_w;
        *h = (double)a->img_native_h;
    } else if (a->img) {
        *w = (double)cairo_image_surface_get_width(a->img);
        *h = (double)cairo_image_surface_get_height(a->img);
    } else {
        *w = *h = 0.0;
    }
    if (*w <= 0.0 || *h <= 0.0) *w = *h = 0.0;
}

/* Viewnior: uni_image_view_get_zoomed_size(). */
static void image_zoomed_size(App *a, double *w, double *h)
{
    double iw, ih;
    image_dimensions(a, &iw, &ih);
    if (!isfinite(a->zoom) || a->zoom <= 0.0) a->zoom = 1.0;
    *w = floor(iw * a->zoom + 0.5);
    *h = floor(ih * a->zoom + 0.5);
    if (!isfinite(*w) || !isfinite(*h) || *w < 0.0 || *h < 0.0)
        *w = *h = 0.0;
}

/* Viewnior: uni_image_view_clamp_offset(). */
static void clamp_offset(App *a, double *x, double *y)
{
    if (!a->img || !x || !y) {
        if (x) *x = 0.0;
        if (y) *y = 0.0;
        return;
    }
    double zw, zh;
    image_zoomed_size(a, &zw, &zh);
    double mx = zw - a->WIN_W, my = zh - a->WIN_H;
    if (!isfinite(*x)) *x = 0.0;
    if (!isfinite(*y)) *y = 0.0;
    if (*x > mx) *x = mx;
    if (*y > my) *y = my;
    if (*x < 0.0) *x = 0.0;
    if (*y < 0.0) *y = 0.0;
}

/* Viewnior: uni_image_view_get_draw_rect(). */
static void image_draw_rect(App *a, double *x, double *y,
                            double *w, double *h)
{
    double zw, zh;
    image_zoomed_size(a, &zw, &zh);
    *x = fmax((a->WIN_W - zw) / 2.0, 0.0);
    *y = fmax((a->WIN_H - zh) / 2.0, 0.0);
    *w = fmin(zw, a->WIN_W);
    *h = fmin(zh, a->WIN_H);
    if (!isfinite(*x) || !isfinite(*y) || !isfinite(*w) || !isfinite(*h) ||
        *w <= 0.0 || *h <= 0.0)
        *x = *y = *w = *h = 0.0;
}

/* Viewnior: uni_image_view_zoom_to_fit().  Takes a UniFittingMode so the
 * caller states the mode instead of a boolean; FULL fits with upscaling. */
static void view_fit(App *a, int fitting)
{
    double iw, ih;
    image_dimensions(a, &iw, &ih);
    a->fitting = fitting == UNI_FITTING_FULL ? UNI_FITTING_FULL
                                             : UNI_FITTING_NORMAL;
    a->offset_x = a->offset_y = 0.0;
    if (iw <= 0.0 || ih <= 0.0 || a->WIN_W <= 0.0 || a->WIN_H <= 0.0) {
        a->zoom = 1.0;
        a->dirty = 1;
        return;
    }
    double ratio_x = a->WIN_W / iw;
    double ratio_y = a->WIN_H / ih;
    double zoom = fmin(ratio_y, ratio_x);
    double hi = a->fitting == UNI_FITTING_FULL ? UNI_ZOOM_MAX : 1.0;
    if (!isfinite(zoom) || zoom < UNI_ZOOM_MIN) zoom = UNI_ZOOM_MIN;
    if (zoom > hi) zoom = hi;
    a->zoom = zoom;
    a->dirty = 1;
}

/* Viewnior: uni_image_view_set_pixbuf(..., reset_fit = TRUE).  Every image
 * load/navigation snaps to the window, including small images. */
static void view_reset(App *a)
{
    a->panning = 0;
    view_fit(a, UNI_FITTING_FULL);
}

/* Viewnior: uni_image_view_set_zoom_with_center(). */
static void zoom_at(App *a, double center_x, double center_y, double factor)
{
    if (!a->img || !isfinite(factor) || factor <= 0.0) return;
    if (!isfinite(a->zoom) || a->zoom <= 0.0) a->zoom = 1.0;
    if (!isfinite(center_x)) center_x = a->WIN_W / 2.0;
    if (!isfinite(center_y)) center_y = a->WIN_H / 2.0;

    double old = a->zoom;
    double next = old * factor;
    if (!isfinite(next) || next <= 0.0) return;
    if (next < UNI_ZOOM_MIN) next = UNI_ZOOM_MIN;
    if (next > UNI_ZOOM_MAX) next = UNI_ZOOM_MAX;
    if (fabs(next - old) < 1e-9) return;

    double zw, zh;
    image_zoomed_size(a, &zw, &zh);
    double x = fmax((a->WIN_W - zw) / 2.0, 0.0);
    double y = fmax((a->WIN_H - zh) / 2.0, 0.0);

    /* Viewnior's set_zoom_with_center() keeps the point under the cursor.
     * Adding the new centering margin also keeps it exact when the image is
     * smaller than the window on both sides of the zoom. */
    double iw, ih;
    image_dimensions(a, &iw, &ih);
    double nzw = floor(iw * next + 0.5), nzh = floor(ih * next + 0.5);
    if (!isfinite(nzw) || !isfinite(nzh) || nzw < 0.0 || nzh < 0.0) return;
    double nx = fmax((a->WIN_W - nzw) / 2.0, 0.0);
    double ny = fmax((a->WIN_H - nzh) / 2.0, 0.0);

    double ratio = next / old;
    double ox = (a->offset_x + center_x - x) * ratio - center_x + nx;
    double oy = (a->offset_y + center_y - y) * ratio - center_y + ny;
    if (!isfinite(ox) || !isfinite(oy)) return;

    a->zoom = next;
    clamp_offset(a, &ox, &oy);
    a->offset_x = ox;
    a->offset_y = oy;
    a->fitting = UNI_FITTING_NONE;
    a->dirty = 1;
}

static struct wl_output *primary_output(App *a)
{
    for (int i = 0; i < MAX_OUTPUTS; i++)
        if (a->outputs[i].output && a->outputs[i].entered)
            return a->outputs[i].output;
    for (int i = 0; i < MAX_OUTPUTS; i++)
        if (a->outputs[i].output) return a->outputs[i].output;
    return NULL;
}

static void toggle_fullscreen(App *a)
{
    if (!a->toplevel) return;
    if (!a->fullscreen) {
        a->restore_w = a->WIN_W;
        a->restore_h = a->WIN_H;
        a->restore_pending = 1;
        xdg_toplevel_set_fullscreen(a->toplevel, primary_output(a));
    } else {
        xdg_toplevel_unset_fullscreen(a->toplevel);
    }
    a->dirty = 1;
}

static void clear_size_hint(App *a)
{
    if (!a->toplevel) return;
    xdg_toplevel_set_min_size(a->toplevel, (int)MIN_W, (int)MIN_H);
    xdg_toplevel_set_max_size(a->toplevel, 0, 0);
    a->size_hint_pending = 0;
}

static void request_window_size(App *a, double w, double h)
{
    if (!(w > 0.0 && h > 0.0)) return;
    if (w < MIN_W) w = MIN_W;
    if (h < MIN_H) h = MIN_H;
    a->WIN_W = w;
    a->WIN_H = h;
    if (a->fitting != UNI_FITTING_NONE)
        view_fit(a, a->fitting);
    clamp_offset(a, &a->offset_x, &a->offset_y);
    if (!a->toplevel || a->fullscreen) return;

    int iw = (int)lround(w), ih = (int)lround(h);
    if (iw > 16384) iw = 16384;
    if (ih > 16384) ih = 16384;
    /* xdg-shell has no direct resize request; equal min/max hints ask the
     * compositor for this exact size.  They are cleared once it configures. */
    xdg_toplevel_set_min_size(a->toplevel, iw, ih);
    xdg_toplevel_set_max_size(a->toplevel, iw, ih);
    a->size_hint_w = w;
    a->size_hint_h = h;
    a->size_hint_pending = 1;
}

static void image_window_size(App *a, double *w, double *h)
{
    double scr_w, scr_h;
    screen_size(a, &scr_w, &scr_h);

    /* The window is 30% of the output's logical size, independent of the
     * image.  view_fit() then fits the whole image inside that window. */
    *w = scr_w * OPEN_FRACTION;
    *h = scr_h * OPEN_FRACTION;
    if (!isfinite(*w) || *w < MIN_W) *w = MIN_W;
    if (!isfinite(*h) || *h < MIN_H) *h = MIN_H;
}

static void resize_to_image(App *a)
{
    if (!a->img || a->fullscreen) return;
    double w, h;
    image_window_size(a, &w, &h);
    request_window_size(a, w, h);
}

static void image_show(App *a, int idx)
{
    if (a->n_images <= 0) return;
    if (idx < 0) idx = a->n_images - 1;
    if (idx >= a->n_images) idx = 0;
    a->cur = idx;
    /* Only the first image sizes the window.  Navigation keeps the current
     * window size, like Viewnior does when stepping through an album. */
    int first = !a->img;
    snprintf(a->current, sizeof a->current, "%s", a->images[idx]);
    int state = image_open_for_view(a, a->images[idx]);
    if (state == 0) return;
    if (state == 2) {
        /* The worker is decoding it; image_apply_async() finishes the job.
         * Paint the previous image meanwhile so the window stays alive. */
        a->dirty = 1;
        return;
    }
    if (!a->img_full) image_request_full(a, a->images[idx]);
    /* request_window_size() already re-fits for the first image. Doing a
     * view_reset() here too fitted the old size and then the new one, which
     * made the image look like it resized on open. */
    if (first) {
        resize_to_image(a);
        if (a->fullscreen) view_fit(a, a->fitting);
    } else {
        view_reset(a);
    }
    a->dirty = 1;
}

static void album_from_dir(App *a, const char *dir, const char *want)
{
    char *list = calloc(MAX_IMAGES, PATH_MAX);
    if (!list) return;
    int n = scan_dir_images(dir, (char (*)[PATH_MAX])list, MAX_IMAGES);
    if (n > 0) {
        if (a->images) free(a->images);
        a->images = (char (*)[PATH_MAX])list;
        a->n_images = n;
        snprintf(a->dir, sizeof a->dir, "%s", dir);
        int idx = 0;
        if (want) {
            for (int i = 0; i < n; i++)
                if (!strcmp(a->images[i], want)) { idx = i; break; }
        }
        image_show(a, idx);
    } else {
        free(list);
    }
}

static int cmp_path_rows(const void *pa, const void *pb)
{
    return natural_cmp((const char *)pa, (const char *)pb);
}

/* Viewnior: vnr_file_load_uri_list() — directories expand to their images,
 * plain image files are appended, and the result is sorted by filename. */
static void album_from_files(App *a, char (*files)[PATH_MAX], int n)
{
    if (n <= 0) return;
    char *list = calloc(MAX_IMAGES, PATH_MAX);
    if (!list) return;
    char (*rows)[PATH_MAX] = (char (*)[PATH_MAX])list;
    int count = 0;

    for (int i = 0; i < n && count < MAX_IMAGES; i++) {
        struct stat st;
        if (stat(files[i], &st) != 0 || access(files[i], R_OK) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            char *sub = calloc(MAX_IMAGES, PATH_MAX);
            if (!sub) continue;
            char (*srows)[PATH_MAX] = (char (*)[PATH_MAX])sub;
            int sn = scan_dir_images(files[i], srows, MAX_IMAGES - count);
            for (int j = 0; j < sn; j++)
                snprintf(rows[count++], PATH_MAX, "%s", srows[j]);
            free(sub);
        } else if (is_image_file(files[i])) {
            snprintf(rows[count++], PATH_MAX, "%s", files[i]);
        }
    }

    if (count > 0) {
        qsort(rows, (size_t)count, PATH_MAX, cmp_path_rows);
        if (a->images) free(a->images);
        a->images = rows;
        a->n_images = count;
        a->cur = 0;
        struct stat st;
        if (stat(files[0], &st) == 0 && S_ISDIR(st.st_mode)) {
            snprintf(a->dir, sizeof a->dir, "%s", files[0]);
        } else {
            char *slash = strrchr(files[0], '/');
            if (slash) {
                char dir[PATH_MAX];
                size_t dlen = (size_t)(slash - files[0]);
                if (dlen == 0) dlen = 1;
                snprintf(dir, sizeof dir, "%.*s", (int)dlen, files[0]);
                snprintf(a->dir, sizeof a->dir, "%s", dir);
            }
        }
        image_show(a, 0);
    } else {
        free(list);
    }
}

/* ------------------------------------------------------------------ */
/*  Drag and drop                                                      */
/* ------------------------------------------------------------------ */

static void dnd_hexval_str(const char *uri, char *out, size_t cap)
{
    size_t j = 0;
    if (!strncmp(uri, "file://", 7)) uri += 7;
    for (; *uri && *uri != '\r' && *uri != '\n' && j + 1 < cap; uri++) {
        if (*uri == '%' && uri[1] && uri[2]) {
            int hi = -1, lo = -1;
            if (uri[1] >= '0' && uri[1] <= '9') hi = uri[1] - '0';
            else if (uri[1] >= 'a' && uri[1] <= 'f') hi = uri[1] - 'a' + 10;
            else if (uri[1] >= 'A' && uri[1] <= 'F') hi = uri[1] - 'A' + 10;
            if (uri[2] >= '0' && uri[2] <= '9') lo = uri[2] - '0';
            else if (uri[2] >= 'a' && uri[2] <= 'f') lo = uri[2] - 'a' + 10;
            else if (uri[2] >= 'A' && uri[2] <= 'F') lo = uri[2] - 'A' + 10;
            if (hi >= 0 && lo >= 0) {
                out[j++] = (char)(hi * 16 + lo);
                uri += 2;
                continue;
            }
        }
        out[j++] = *uri;
    }
    out[j] = 0;
}

/* Accept plain paths and file:// URIs (file managers often pass the latter).
 * Only URI input is percent-decoded, so a literal '%' in a path is preserved. */
static void file_uri_to_path(const char *arg, char *out, size_t n)
{
    if (!arg || n == 0) return;
    if (strncmp(arg, "file://", 7)) {
        snprintf(out, n, "%s", arg);
        return;
    }
    const char *p = arg + 7;
    if (!strncmp(p, "localhost/", 10)) p += 9;
    else if (*p != '/') {
        const char *slash = strchr(p, '/');
        if (slash) p = slash;
    }
    dnd_hexval_str(p, out, n);
}

static void dnd_offer_offer(void *data, struct wl_data_offer *offer,
                            const char *mime)
{
    (void)offer;
    DataOffer *ctx = data;
    if (!strcmp(mime, "text/uri-list")) ctx->uris = 1;
    if (!strcmp(mime, "x-special/gnome-copied-files")) ctx->gnome = 1;
}

static void dnd_offer_source_actions(void *data, struct wl_data_offer *offer,
                                     uint32_t actions)
{
    (void)data; (void)offer; (void)actions;
}

static void dnd_offer_action(void *data, struct wl_data_offer *offer,
                             uint32_t action)
{
    (void)data; (void)offer; (void)action;
}

static const struct wl_data_offer_listener dnd_offer_listener = {
    .offer = dnd_offer_offer, .source_actions = dnd_offer_source_actions,
    .action = dnd_offer_action,
};

static DataOffer *offer_create(App *a, struct wl_data_offer *offer)
{
    DataOffer *ctx = calloc(1, sizeof *ctx);
    if (!ctx) { wl_data_offer_destroy(offer); return NULL; }
    ctx->app = a;
    ctx->offer = offer;
    ctx->next = a->offers;
    a->offers = ctx;
    wl_data_offer_add_listener(offer, &dnd_offer_listener, ctx);
    return ctx;
}

static DataOffer *offer_find(App *a, struct wl_data_offer *offer)
{
    for (DataOffer *c = a->offers; c; c = c->next)
        if (c->offer == offer) return c;
    return NULL;
}

static void offer_destroy(App *a, DataOffer *ctx)
{
    if (!ctx) return;
    DataOffer **link = &a->offers;
    while (*link && *link != ctx) link = &(*link)->next;
    if (*link) *link = ctx->next;
    if (a->dnd_ctx == ctx) {
        a->dnd_ctx = NULL;
        a->dnd_offer = NULL;
    }
    wl_data_offer_destroy(ctx->offer);
    free(ctx);
}

static void offer_prune(App *a, DataOffer *keep)
{
    DataOffer *c = a->offers;
    while (c) {
        DataOffer *next = c->next;
        if (c != keep && c != a->dnd_ctx) offer_destroy(a, c);
        c = next;
    }
}

static void offer_destroy_all(App *a)
{
    while (a->offers) offer_destroy(a, a->offers);
    a->dnd_ctx = NULL;
    a->dnd_offer = NULL;
}

static void dnd_enter(void *data, struct wl_data_device *device,
                      uint32_t serial, struct wl_surface *surface,
                      wl_fixed_t x, wl_fixed_t y,
                      struct wl_data_offer *offer)
{
    (void)device;
    App *a = data;
    if (a->dnd_ctx) offer_destroy(a, a->dnd_ctx);
    DataOffer *ctx = offer_find(a, offer);
    if (!ctx) ctx = offer_create(a, offer);
    a->dnd_ctx = ctx;
    a->dnd_offer = ctx ? offer : NULL;
    a->dnd_target_surface = (surface == a->surface) ? surface : NULL;
    a->dnd_drop_x = wl_fixed_to_double(x);
    a->dnd_drop_y = wl_fixed_to_double(y);
    if (!ctx) return;
    a->dnd_accept = ctx->uris || ctx->gnome;
    a->dnd_have_gnome = ctx->gnome ? 1 : 0;
    if (a->dnd_accept) {
        wl_data_offer_accept(offer, serial,
                             a->dnd_have_gnome ? "x-special/gnome-copied-files"
                                               : "text/uri-list");
        if (wl_data_offer_get_version(offer) >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION)
            wl_data_offer_set_actions(offer,
                WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
                WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    }
    offer_prune(a, ctx);
}

static void dnd_motion(void *data, struct wl_data_device *device,
                       uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)device; (void)time;
    App *a = data;
    a->dnd_drop_x = wl_fixed_to_double(x);
    a->dnd_drop_y = wl_fixed_to_double(y);
}

static void dnd_leave(void *data, struct wl_data_device *device)
{
    (void)device;
    App *a = data;
    if (a->dnd_ctx) offer_destroy(a, a->dnd_ctx);
    a->dnd_accept = 0;
    a->dnd_target_surface = NULL;
    offer_prune(a, NULL);
}

static void dnd_drop(void *data, struct wl_data_device *device)
{
    (void)device;
    App *a = data;
    if (!a->dnd_offer || !a->dnd_accept || a->dnd_target_surface != a->surface)
        goto done;

    const char *mime = a->dnd_have_gnome ? "x-special/gnome-copied-files"
                                         : "text/uri-list";
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) goto done;
    wl_data_offer_receive(a->dnd_offer, mime, p[1]);
    close(p[1]);
    wl_display_flush(a->display);

    size_t cap = 64 * 1024, len = 0;
    char *buf = malloc(cap);
    if (!buf) { close(p[0]); goto done; }
    for (;;) {
        if (len + 1 >= cap) {
            if (cap >= 4u * 1024u * 1024u) break;
            size_t ncap = cap * 2;
            char *nb = realloc(buf, ncap);
            if (!nb) break;
            buf = nb;
            cap = ncap;
        }
        ssize_t n = read(p[0], buf + len, cap - len - 1);
        if (n > 0) { len += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    close(p[0]);
    buf[len] = 0;

    char *lines = buf;
    if (a->dnd_have_gnome) {
        char *nl = strchr(buf, '\n');
        if (nl) lines = nl + 1;
    }
    char (*paths)[PATH_MAX] = calloc(MAX_IMAGES, PATH_MAX);
    int n = 0;
    char *save = NULL;
    for (char *line = strtok_r(lines, "\r\n", &save);
         line && n < MAX_IMAGES; line = strtok_r(NULL, "\r\n", &save)) {
        if (!*line || *line == '#') continue;
        dnd_hexval_str(line, paths[n], PATH_MAX);
        if (*paths[n] && access(paths[n], F_OK) == 0) n++;
    }
    if (n > 0) {
        struct stat st;
        if (n == 1 && stat(paths[0], &st) == 0 && S_ISDIR(st.st_mode)) {
            album_from_dir(a, paths[0], NULL);
        } else {
            album_from_files(a, paths, n);
        }
    }
    free(paths);
    free(buf);

done:
    if (a->dnd_offer && a->dnd_accept &&
        wl_data_offer_get_version(a->dnd_offer) >= WL_DATA_OFFER_FINISH_SINCE_VERSION)
        wl_data_offer_finish(a->dnd_offer);
    if (a->dnd_ctx) offer_destroy(a, a->dnd_ctx);
    a->dnd_accept = 0;
    a->dnd_target_surface = NULL;
    offer_prune(a, NULL);
}

static void dnd_selection(void *data, struct wl_data_device *device,
                          struct wl_data_offer *offer)
{
    (void)device;
    App *a = data;
    /* We do not paste text; keep only the active drag offer. */
    DataOffer *ctx = offer ? offer_find(a, offer) : NULL;
    if (ctx) offer_destroy(a, ctx);
    offer_prune(a, NULL);
}

static void dnd_data_offer(void *data, struct wl_data_device *device,
                           struct wl_data_offer *offer)
{
    (void)device;
    offer_create(data, offer);
}

static const struct wl_data_device_listener data_device_listener = {
    .data_offer = dnd_data_offer, .enter = dnd_enter, .leave = dnd_leave,
    .motion = dnd_motion, .drop = dnd_drop, .selection = dnd_selection,
};

/* ------------------------------------------------------------------ */
/*  Input                                                              */
/* ------------------------------------------------------------------ */

static void update_cursor(App *a)
{
    if (!a->cursor_manager || !a->pointer) return;
    if (!a->cursor_device) {
        a->cursor_device = wp_cursor_shape_manager_v1_get_pointer(
            a->cursor_manager, a->pointer);
        if (!a->cursor_device) return;
        a->cursor_shape = 0;
        a->cursor_applied_serial = 0;
    }
    uint32_t shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    if (a->pointer_target == 2 && a->pointer_menu) {
        shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
    } else if (a->pointer_target == 1 && !a->menu) {
        if (panel_button_hit(a, a->pointer_x, a->pointer_y) > 0)
            shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
        else if (a->panning)
            shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING;
        else if (a->zoom > 1.001 && a->img)
            shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB;
    }
    if (shape != a->cursor_shape ||
        a->cursor_applied_serial != a->cursor_serial) {
        wp_cursor_shape_device_v1_set_shape(a->cursor_device,
                                            a->cursor_serial, shape);
        a->cursor_shape = shape;
        a->cursor_applied_serial = a->cursor_serial;
    }
}

static void pointer_enter(void *data, struct wl_pointer *pointer,
                          uint32_t serial, struct wl_surface *surface,
                          wl_fixed_t sx, wl_fixed_t sy)
{
    (void)pointer;
    App *a = data;
    a->pointer_serial = serial;
    a->clip_serial = serial;
    a->cursor_serial = serial;
    a->pointer_x = wl_fixed_to_double(sx);
    a->pointer_y = wl_fixed_to_double(sy);
    a->pointer_menu = (a->menu && surface == a->menu->surface) ? a->menu : NULL;
    a->pointer_target = surface == a->surface ? 1 :
                        (a->pointer_menu ? 2 : 0);
    if (a->pointer_menu) {
        a->pointer_menu->px = a->pointer_x;
        a->pointer_menu->py = a->pointer_y;
    }
    update_cursor(a);
}

static void pointer_leave(void *data, struct wl_pointer *pointer,
                          uint32_t serial, struct wl_surface *surface)
{
    (void)pointer; (void)serial; (void)surface;
    App *a = data;
    a->pointer_target = 0;
    a->pointer_menu = NULL;
    if (a->panel_hover != -1) {
        a->panel_hover = -1;
        a->dirty = 1;
    }
    update_cursor(a);
}

static void pointer_motion(void *data, struct wl_pointer *pointer,
                           uint32_t time, wl_fixed_t sx, wl_fixed_t sy)
{
    (void)pointer; (void)time;
    App *a = data;
    a->pointer_x = wl_fixed_to_double(sx);
    a->pointer_y = wl_fixed_to_double(sy);
    if (a->pointer_target == 2 && a->pointer_menu) {
        Menu *m = a->pointer_menu;
        m->px = a->pointer_x;
        m->py = a->pointer_y;
        int hit = menu_hit(m, m->px, m->py);
        if (hit != m->hover) {
            m->hover = hit;
            m->dirty = 1;
        }
    } else if (a->pointer_target == 1) {
        int hit = panel_button_hit(a, a->pointer_x, a->pointer_y);
        if (hit != a->panel_hover) {
            a->panel_hover = hit;
            a->dirty = 1;
        }
        if (a->panning) {
            /* Viewnior's dragger: offset += drag_base - drag_ofs. */
            double ox = a->pan_start_offset_x -
                        (a->pointer_x - a->pan_start_x);
            double oy = a->pan_start_offset_y -
                        (a->pointer_y - a->pan_start_y);
            clamp_offset(a, &ox, &oy);
            a->offset_x = ox;
            a->offset_y = oy;
            a->dirty = 1;
        }
    } else if (a->panel_hover != -1) {
        a->panel_hover = -1;
        a->dirty = 1;
    }
    update_cursor(a);
}

static void panel_activate(App *a, int id)
{
    if (id == 1) image_show(a, a->cur - 1);
    else if (id == 2) image_show(a, a->cur + 1);
    else if (id == 3) toggle_fullscreen(a);
    a->dirty = 1;
}

static void pointer_button(void *data, struct wl_pointer *pointer,
                           uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state)
{
    (void)pointer; (void)time;
    App *a = data;
    a->pointer_serial = serial;
    a->clip_serial = serial;
    a->cursor_serial = serial;

    if (state == WL_POINTER_BUTTON_STATE_RELEASED) {
        if (button == BTN_LEFT || button == BTN_MIDDLE) {
            a->panning = 0;
            update_cursor(a);
        }
        return;
    }
    if (state != WL_POINTER_BUTTON_STATE_PRESSED) return;

    if (a->pointer_target == 2 && a->pointer_menu) {
        Menu *m = a->pointer_menu;
        if (button != BTN_LEFT) return;
        int hit = menu_hit(m, m->px, m->py);
        if (hit < 0) menu_close_tree(a);
        else menu_activate(a, m, hit);
        return;
    }
    if (a->menu && a->pointer_target == 1) {
        /* The popup grab normally delivers outside clicks to the popup, but
         * close on a main-surface click as a safety net. */
        menu_close_tree(a);
        return;
    }
    if (a->pointer_target != 1) return;
    if (button == BTN_RIGHT) {
        menu_open(a, serial, (int)a->pointer_x, (int)a->pointer_y);
        return;
    }
    if (button == BTN_LEFT) {
        int hit = panel_button_hit(a, a->pointer_x, a->pointer_y);
        if (hit > 0) {
            panel_activate(a, hit);
            return;
        }
    }
    int can_pan = 0;
    if (a->img) {
        double zw, zh;
        image_zoomed_size(a, &zw, &zh);
        can_pan = zw > a->WIN_W + 0.5 || zh > a->WIN_H + 0.5;
    }
    if (a->img && (button == BTN_MIDDLE || (button == BTN_LEFT && can_pan))) {
        a->panning = 1;
        a->pan_start_x = a->pointer_x;
        a->pan_start_y = a->pointer_y;
        a->pan_start_offset_x = a->offset_x;
        a->pan_start_offset_y = a->offset_y;
        update_cursor(a);
        return;
    }
}

static void pointer_axis(void *data, struct wl_pointer *pointer,
                         uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)pointer; (void)time;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    App *a = data;
    double v = wl_fixed_to_double(value);
    if (v == 0.0 || !isfinite(v)) return;
    if (a->axis_zoom_seen) return; /* discrete event already zoomed this frame */
    a->axis_zoom_seen = 1;
    /* ~10 fixed units per wheel notch: one notch is one 1.2x step. */
    double factor = pow(UNI_ZOOM_STEP, -v / 10.0);
    if (!isfinite(factor) || factor < 0.5) factor = 0.5;
    if (factor > 2.0) factor = 2.0;
    zoom_at(a, a->pointer_x, a->pointer_y, factor);
}

static void pointer_frame(void *data, struct wl_pointer *pointer)
{
    (void)pointer;
    ((App *)data)->axis_zoom_seen = 0;
}

static void pointer_axis_source(void *data, struct wl_pointer *pointer,
                                uint32_t source)
{
    (void)data; (void)pointer; (void)source;
}

static void pointer_axis_stop(void *data, struct wl_pointer *pointer,
                              uint32_t time, uint32_t axis)
{
    (void)data; (void)pointer; (void)time; (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *pointer,
                                  uint32_t axis, int32_t discrete)
{
    (void)pointer;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL || discrete == 0) return;
    App *a = data;
    if (a->axis_zoom_seen) return; /* another event in this frame already zoomed */
    a->axis_zoom_seen = 1;
    double factor = pow(UNI_ZOOM_STEP, discrete > 0 ? -1.0 : 1.0);
    if (!isfinite(factor)) factor = 1.0;
    zoom_at(a, a->pointer_x, a->pointer_y, factor);
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter, .leave = pointer_leave, .motion = pointer_motion,
    .button = pointer_button, .axis = pointer_axis, .frame = pointer_frame,
    .axis_source = pointer_axis_source, .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
};

static void keyboard_keymap(void *data, struct wl_keyboard *kb,
                            uint32_t format, int32_t fd, uint32_t size)
{
    (void)kb;
    App *a = data;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    struct xkb_keymap *km = xkb_keymap_new_from_string(
        a->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1,
        XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!km) return;
    struct xkb_state *st = xkb_state_new(km);
    if (!st) { xkb_keymap_unref(km); return; }
    xkb_state_unref(a->xkb_state);
    xkb_keymap_unref(a->xkb_keymap);
    a->xkb_keymap = km;
    a->xkb_state = st;
}

static void keyboard_enter(void *data, struct wl_keyboard *kb,
                           uint32_t serial, struct wl_surface *surface,
                           struct wl_array *keys)
{
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
}

static void keyboard_leave(void *data, struct wl_keyboard *kb,
                           uint32_t serial, struct wl_surface *surface)
{
    (void)data; (void)kb; (void)serial; (void)surface;
}

static void keyboard_modifiers(void *data, struct wl_keyboard *kb,
                               uint32_t serial, uint32_t dep, uint32_t lat,
                               uint32_t lock, uint32_t group)
{
    (void)kb; (void)serial;
    App *a = data;
    if (a->xkb_state)
        xkb_state_update_mask(a->xkb_state, dep, lat, lock, 0, 0, group);
}

static void keyboard_repeat(void *data, struct wl_keyboard *kb,
                            int32_t rate, int32_t delay)
{
    (void)data; (void)kb; (void)rate; (void)delay;
}

static void keyboard_key(void *data, struct wl_keyboard *kb,
                         uint32_t serial, uint32_t time, uint32_t key,
                         uint32_t state)
{
    (void)kb; (void)time;
    App *a = data;
    a->clip_serial = serial;
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !a->xkb_state) return;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(a->xkb_state, key + 8);

    if (a->menu) {
        if (sym == XKB_KEY_Escape) { menu_close_tree(a); return; }
        if (sym == XKB_KEY_Down || sym == XKB_KEY_Up) {
            int dir = sym == XKB_KEY_Down ? 1 : -1;
            int i = a->menu->hover;
            for (int k = 0; k < a->menu->n + 1; k++) {
                i += dir;
                if (i < 0) i = a->menu->n - 1;
                if (i >= a->menu->n) i = 0;
                if (a->menu->items[i].kind != 1 &&
                    a->menu->items[i].enabled) break;
            }
            a->menu->hover = i;
            a->menu->dirty = 1;
            return;
        }
        if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            if (a->menu->hover >= 0) menu_activate(a, a->menu, a->menu->hover);
            return;
        }
        return;
    }
    double zx = a->pointer_target == 1 ? a->pointer_x : a->WIN_W / 2.0;
    double zy = a->pointer_target == 1 ? a->pointer_y : a->WIN_H / 2.0;

    if (sym == XKB_KEY_Escape || sym == XKB_KEY_q || sym == XKB_KEY_Q)
        a->quit = 1;
    else if (sym == XKB_KEY_Right || sym == XKB_KEY_Down)
        image_show(a, a->cur + 1);
    else if (sym == XKB_KEY_Left || sym == XKB_KEY_Up)
        image_show(a, a->cur - 1);
    else if (sym == XKB_KEY_Home)
        image_show(a, 0);
    else if (sym == XKB_KEY_End)
        image_show(a, a->n_images - 1);
    else if (sym == XKB_KEY_plus || sym == XKB_KEY_equal ||
             sym == XKB_KEY_KP_Add)
        zoom_at(a, zx, zy, UNI_ZOOM_STEP);
    else if (sym == XKB_KEY_minus || sym == XKB_KEY_underscore ||
             sym == XKB_KEY_KP_Subtract)
        zoom_at(a, zx, zy, 1.0 / UNI_ZOOM_STEP);
    else if (sym == XKB_KEY_0 || sym == XKB_KEY_KP_0)
        view_fit(a, UNI_FITTING_FULL);
    else if (sym == XKB_KEY_f || sym == XKB_KEY_F)
        toggle_fullscreen(a);
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap, .enter = keyboard_enter,
    .leave = keyboard_leave, .key = keyboard_key,
    .modifiers = keyboard_modifiers, .repeat_info = keyboard_repeat,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    App *a = data;
    if (a->data_device_manager && !a->data_device) {
        a->data_device = wl_data_device_manager_get_data_device(
            a->data_device_manager, seat);
        if (a->data_device)
            wl_data_device_add_listener(a->data_device, &data_device_listener, a);
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !a->pointer) {
        a->pointer = wl_seat_get_pointer(seat);
        if (a->pointer) wl_pointer_add_listener(a->pointer, &pointer_listener, a);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && a->pointer) {
        if (a->cursor_device) {
            wp_cursor_shape_device_v1_destroy(a->cursor_device);
            a->cursor_device = NULL;
        }
        wl_pointer_destroy(a->pointer);
        a->pointer = NULL;
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !a->keyboard) {
        a->keyboard = wl_seat_get_keyboard(seat);
        if (a->keyboard)
            wl_keyboard_add_listener(a->keyboard, &keyboard_listener, a);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && a->keyboard) {
        wl_keyboard_destroy(a->keyboard);
        a->keyboard = NULL;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities, .name = seat_name,
};

static void registry_global(void *data, struct wl_registry *reg,
                             uint32_t name, const char *iface, uint32_t ver)
{
    App *a = data;
    if (!strcmp(iface, wl_compositor_interface.name)) {
        if (!a->compositor)
            a->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                             ver < 4 ? ver : 4);
    } else if (!strcmp(iface, wl_shm_interface.name)) {
        if (!a->shm) {
            a->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
            if (a->shm) wl_shm_add_listener(a->shm, &shm_listener, a);
        }
    } else if (!strcmp(iface, wl_data_device_manager_interface.name)) {
        if (!a->data_device_manager)
            a->data_device_manager = wl_registry_bind(reg, name,
                &wl_data_device_manager_interface, ver < 3 ? ver : 3);
    } else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        if (!a->wm_base) {
            a->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
            if (a->wm_base) xdg_wm_base_add_listener(a->wm_base, &wm_listener, a);
        }
    } else if (!strcmp(iface, zxdg_decoration_manager_v1_interface.name)) {
        a->deco_manager = wl_registry_bind(reg, name,
            &zxdg_decoration_manager_v1_interface, 1);
    } else if (!strcmp(iface, xdg_toplevel_icon_manager_v1_interface.name)) {
        a->icon_manager = wl_registry_bind(reg, name,
            &xdg_toplevel_icon_manager_v1_interface, 1);
    } else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name)) {
        a->cursor_manager = wl_registry_bind(reg, name,
            &wp_cursor_shape_manager_v1_interface, 1);
    } else if (!strcmp(iface, wl_seat_interface.name)) {
        if (a->seat) return;
        a->seat = wl_registry_bind(reg, name, &wl_seat_interface,
                                   ver < 5 ? ver : 5);
        if (a->seat) {
            a->seat_global = name;
            wl_seat_add_listener(a->seat, &seat_listener, a);
        }
    } else if (!strcmp(iface, wl_output_interface.name)) {
        for (int i = 0; i < MAX_OUTPUTS; i++) {
            Output *o = &a->outputs[i];
            if (o->output) continue;
            o->output = wl_registry_bind(reg, name, &wl_output_interface,
                                         ver < 2 ? ver : 2);
            if (!o->output) return;
            o->global_name = name;
            o->scale = 1;
            o->transform = 0;
            o->mode_w = o->mode_h = 0;
            o->pref_w = o->pref_h = 0;
            o->app = a;
            wl_output_add_listener(o->output, &output_listener, o);
            break;
        }
    }
}

static void registry_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)reg;
    App *a = data;
    if (a->seat && name == a->seat_global) {
        offer_destroy_all(a);
        if (a->data_device) wl_data_device_destroy(a->data_device);
        if (a->cursor_device) wp_cursor_shape_device_v1_destroy(a->cursor_device);
        if (a->pointer) wl_pointer_destroy(a->pointer);
        if (a->keyboard) wl_keyboard_destroy(a->keyboard);
        wl_seat_destroy(a->seat);
        a->seat = NULL;
        a->pointer = NULL;
        a->keyboard = NULL;
        a->cursor_device = NULL;
        a->data_device = NULL;
    }
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        Output *o = &a->outputs[i];
        if (!o->output || o->global_name != name) continue;
        wl_output_destroy(o->output);
        o->output = NULL;
        o->entered = 0;
        recalc_scale(a);
    }
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global, .global_remove = registry_remove,
};

static int wayland_start(App *a)
{
    a->display = wl_display_connect(NULL);
    if (!a->display) {
        fprintf(stderr, "jtimv: cannot connect to a Wayland display\n");
        return 0;
    }
    a->registry = wl_display_get_registry(a->display);
    wl_registry_add_listener(a->registry, &registry_listener, a);
    if (wl_display_roundtrip(a->display) < 0 ||
        wl_display_roundtrip(a->display) < 0) {
        fprintf(stderr, "jtimv: Wayland roundtrip failed\n");
        return 0;
    }
    if (!a->compositor || !a->shm || !a->wm_base) {
        fprintf(stderr, "jtimv: missing wl_compositor, wl_shm or xdg_wm_base\n");
        return 0;
    }
    if (!a->has_argb) {
        fprintf(stderr, "jtimv: compositor has no ARGB8888 shm format\n");
        return 0;
    }
    /* Outputs are known now: open at 30% of the output's logical size. */
    if (a->img) image_window_size(a, &a->WIN_W, &a->WIN_H);
    /* If the seat capability event arrived before the data-device-manager
     * global was bound, create the data device here. */
    if (a->seat && a->data_device_manager && !a->data_device) {
        a->data_device = wl_data_device_manager_get_data_device(
            a->data_device_manager, a->seat);
        if (a->data_device)
            wl_data_device_add_listener(a->data_device, &data_device_listener, a);
    }
    a->surface = wl_compositor_create_surface(a->compositor);
    if (!a->surface) return 0;
    wl_surface_add_listener(a->surface, &surface_listener, a);
    if (wl_surface_get_version(a->surface) < 3) {
        a->scale = 1;
        a->fixed_scale = 1;
    }
    a->xs = xdg_wm_base_get_xdg_surface(a->wm_base, a->surface);
    if (!a->xs) return 0;
    xdg_surface_add_listener(a->xs, &xs_listener, a);
    a->toplevel = xdg_surface_get_toplevel(a->xs);
    if (!a->toplevel) return 0;

    xdg_surface_set_window_geometry(a->xs, 0, 0,
                                    (int)a->WIN_W, (int)a->WIN_H);
    xdg_toplevel_add_listener(a->toplevel, &toplevel_listener, a);
    xdg_toplevel_set_title(a->toplevel, "JT Image Viewer");
    xdg_toplevel_set_app_id(a->toplevel, "jtimv");
    if (a->img) {
        /* Equal min/max hints ask for the 30% window on first map.
         * toplevel_configure() clears them so the window stays resizable. */
        int iw = (int)lround(a->WIN_W), ih = (int)lround(a->WIN_H);
        xdg_toplevel_set_min_size(a->toplevel, iw, ih);
        xdg_toplevel_set_max_size(a->toplevel, iw, ih);
        a->size_hint_w = a->WIN_W;
        a->size_hint_h = a->WIN_H;
        a->size_hint_pending = 1;
    } else {
        xdg_toplevel_set_min_size(a->toplevel, (int)MIN_W, (int)MIN_H);
        xdg_toplevel_set_max_size(a->toplevel, 0, 0);
    }

    /* Ask for server-side decorations, like jtfiles does. */
    if (a->deco_manager) {
        a->decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
            a->deco_manager, a->toplevel);
        if (a->decoration) {
            zxdg_toplevel_decoration_v1_add_listener(a->decoration,
                                                     &deco_listener, a);
            zxdg_toplevel_decoration_v1_set_mode(a->decoration,
                ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        }
    }
    if (a->icon_manager) {
        struct xdg_toplevel_icon_v1 *icon =
            xdg_toplevel_icon_manager_v1_create_icon(a->icon_manager);
        if (icon) {
            xdg_toplevel_icon_v1_set_name(icon, "jtimv");
            xdg_toplevel_icon_manager_v1_set_icon(a->icon_manager,
                                                  a->toplevel, icon);
            xdg_toplevel_icon_v1_destroy(icon);
        }
    }
    if (wl_surface_get_version(a->surface) >= 3)
        wl_surface_set_buffer_scale(a->surface, a->scale);
    wl_surface_commit(a->surface);
    return 1;
}

/* ------------------------------------------------------------------ */
/*  Painting                                                           */
/* ------------------------------------------------------------------ */

static void panel_paint(App *a, cairo_t *cr)
{
    double px, py;
    panel_geometry(a, &px, &py);

    cairo_save(cr);

    cairo_pattern_t *g = cairo_pattern_create_linear(0, py, 0, py + PANEL_H);
    cairo_pattern_add_color_stop_rgba(g, 0, R_(0x1A1B1D), G_(0x1A1B1D),
                                      B_(0x1A1B1D), 0.94);
    cairo_pattern_add_color_stop_rgba(g, 1, R_(0x111113), G_(0x111113),
                                      B_(0x111113), 0.94);
    cairo_set_source(cr, g);
    rounded_rect(cr, px, py, PANEL_W, PANEL_H, 8.0);
    cairo_fill(cr);
    cairo_pattern_destroy(g);

    rgba(cr, C_BORDER, 0.85);
    cairo_set_line_width(cr, 1.0);
    rounded_rect(cr, px + 0.5, py + 0.5, PANEL_W - 1.0, PANEL_H - 1.0, 7.5);
    cairo_stroke(cr);
    rgba(cr, C_ACCENT, 0.55);
    cairo_new_path(cr);
    cairo_move_to(cr, px + 10.0, py + PANEL_H - 1.5);
    cairo_line_to(cr, px + PANEL_W - 10.0, py + PANEL_H - 1.5);
    cairo_stroke(cr);

    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    for (int i = 0; i < 3; i++) {
        double bx = px + PANEL_PAD + (double)i * (PANEL_BTN + PANEL_GAP);
        double by = py + PANEL_PAD;
        int disabled = (i < 2 && a->n_images < 2);
        int hot = (a->panel_hover == i + 1) && !disabled;
        int active = (i == 2 && a->fullscreen);

        if (hot || active) {
            rgba(cr, C_ACCENT, hot ? 0.28 : 0.18);
            rounded_rect(cr, bx, by, PANEL_BTN, PANEL_BTN, 5.0);
            cairo_fill(cr);
            rgba(cr, C_ACCENT, 0.75);
            cairo_set_line_width(cr, 1.0);
            rounded_rect(cr, bx + 0.5, by + 0.5,
                         PANEL_BTN - 1.0, PANEL_BTN - 1.0, 4.5);
            cairo_stroke(cr);
        } else {
            cairo_set_source_rgba(cr, 1, 1, 1, 0.05);
            rounded_rect(cr, bx, by, PANEL_BTN, PANEL_BTN, 5.0);
            cairo_fill(cr);
            rgba(cr, C_BORDER, 0.65);
            cairo_set_line_width(cr, 1.0);
            rounded_rect(cr, bx + 0.5, by + 0.5,
                         PANEL_BTN - 1.0, PANEL_BTN - 1.0, 4.5);
            cairo_stroke(cr);
        }

        unsigned col = disabled ? C_FAINT : (hot ? C_ACCENT_HI : C_FG);
        rgba(cr, col, disabled ? 0.45 : 0.95);
        double cx = bx + PANEL_BTN / 2.0;
        double cy = by + PANEL_BTN / 2.0;
        cairo_set_line_width(cr, 2.0);
        cairo_new_path(cr);

        if (i == 0 || i == 1) {
            int right = (i == 1);
            cairo_move_to(cr, cx + (right ? -4.0 : 5.0), cy - 6.0);
            cairo_line_to(cr, cx + (right ?  5.0 : -4.0), cy);
            cairo_line_to(cr, cx + (right ? -4.0 : 5.0), cy + 6.0);
            cairo_close_path(cr);
            cairo_fill(cr);
            cairo_move_to(cr, cx + (right ? 6.5 : -6.5), cy - 6.0);
            cairo_line_to(cr, cx + (right ? 6.5 : -6.5), cy + 6.0);
            cairo_stroke(cr);
        } else {
            double s = 7.0, t = 4.5;
            cairo_move_to(cr, cx - s, cy - s + t);
            cairo_line_to(cr, cx - s, cy - s);
            cairo_line_to(cr, cx - s + t, cy - s);
            cairo_move_to(cr, cx + s - t, cy - s);
            cairo_line_to(cr, cx + s, cy - s);
            cairo_line_to(cr, cx + s, cy - s + t);
            cairo_move_to(cr, cx + s, cy + s - t);
            cairo_line_to(cr, cx + s, cy + s);
            cairo_line_to(cr, cx + s - t, cy + s);
            cairo_move_to(cr, cx - s + t, cy + s);
            cairo_line_to(cr, cx - s, cy + s);
            cairo_line_to(cr, cx - s, cy + s - t);
            cairo_stroke(cr);
        }
    }
    cairo_restore(cr);
}

/* The exact direct draw: a->img at the current zoom/offset, clipped to the
 * window and the fitted draw rect.  cr is in logical window coordinates. */
static void image_paint_direct(App *a, cairo_t *cr)
{
    double x, y, iw, ih;
    image_draw_rect(a, &x, &y, &iw, &ih);
    double z = a->zoom;
    if (!isfinite(z) || z <= 0.0) z = 1.0;

    cairo_save(cr);
    cairo_rectangle(cr, 0, 0, a->WIN_W, a->WIN_H);
    cairo_clip(cr);
    if (iw > 0.0 && ih > 0.0) {
        cairo_rectangle(cr, x, y, iw, ih);
        cairo_clip(cr);
        cairo_translate(cr, x - a->offset_x, y - a->offset_y);
        /* The surface can be a view-sized decode; map its pixels back to
         * native image pixels so it still covers the fitted draw rect. */
        cairo_scale(cr, z * a->img_to_native_x, z * a->img_to_native_y);
        cairo_set_source_surface(cr, a->img, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint(cr);
    }
    cairo_restore(cr);
}

/* Paint a->img into the window through a cached, window-sized layer.  The
 * layer holds exactly what the direct draw would put on screen, so the
 * composite is pixel-identical; it is rebuilt only when the image, the view
 * transform or the window changes.  w/h are the buffer size in device px. */
static void image_layer_paint(App *a, cairo_t *cr, int w, int h)
{
    if (a->img_layer && (a->img_layer_w != w || a->img_layer_h != h)) {
        cairo_surface_destroy(a->img_layer);
        a->img_layer = NULL;
        a->img_layer_src = NULL;
    }
    if (!a->img_layer) {
        a->img_layer = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
        if (cairo_surface_status(a->img_layer) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(a->img_layer);
            a->img_layer = NULL;
            image_paint_direct(a, cr);
            return;
        }
        a->img_layer_w = w;
        a->img_layer_h = h;
    }
    if (a->img_layer_src != a->img ||
        a->img_layer_zoom != a->zoom ||
        a->img_layer_ox != a->offset_x || a->img_layer_oy != a->offset_y ||
        a->img_layer_nat_x != a->img_to_native_x ||
        a->img_layer_nat_y != a->img_to_native_y ||
        a->img_layer_win_w != a->WIN_W || a->img_layer_win_h != a->WIN_H ||
        a->img_layer_scale != a->scale) {
        cairo_t *lc = cairo_create(a->img_layer);
        cairo_set_operator(lc, CAIRO_OPERATOR_CLEAR);
        cairo_paint(lc);
        cairo_set_operator(lc, CAIRO_OPERATOR_OVER);
        cairo_scale(lc, a->scale, a->scale);
        image_paint_direct(a, lc);
        cairo_destroy(lc);

        a->img_layer_src = a->img;
        a->img_layer_zoom = a->zoom;
        a->img_layer_ox = a->offset_x;
        a->img_layer_oy = a->offset_y;
        a->img_layer_nat_x = a->img_to_native_x;
        a->img_layer_nat_y = a->img_to_native_y;
        a->img_layer_win_w = a->WIN_W;
        a->img_layer_win_h = a->WIN_H;
        a->img_layer_scale = a->scale;
    }

    cairo_save(cr);
    cairo_identity_matrix(cr);
    cairo_set_source_surface(cr, a->img_layer, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
}

static int app_draw(App *a)
{
    if (!a->configured || !a->surface || !a->shm) return 0;
    double wd = a->WIN_W * a->scale, hd = a->WIN_H * a->scale;
    if (!(wd >= 1.0 && hd >= 1.0 && wd <= 16384.0 && hd <= 16384.0)) return 0;
    int w = (int)lround(wd), h = (int)lround(hd);
    ShmBuf *b = next_buffer(a, a->bufs, NBUFS, w, h);
    if (!b) return 0;

    cairo_surface_t *surf = cairo_image_surface_create_for_data(
        b->data, CAIRO_FORMAT_ARGB32, w, h, w * 4);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return 0;
    }
    /* Opaque window gradient, cached by size (see bg_gradient_paint): it
     * doubles as the clear, so no separate SOURCE fill is needed. */
    cairo_t *cr = cairo_create(surf);
    bg_gradient_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_scale(cr, a->scale, a->scale);

    glow_ensure();
    glow_paint(cr, g_ambient_glow, a->WIN_W * 0.5, a->WIN_H * 0.5,
               fmax(a->WIN_W, a->WIN_H) * 0.72);

    if (a->img && cairo_image_surface_get_width(a->img) > 0) {
        /* Viewnior: get_draw_rect() + paint the zoomed pixbuf from offset,
         * through the cached layer so an unchanged view is just a blit. */
        image_layer_paint(a, cr, w, h);
    } else {
        text_draw(cr, "Drop an image here", 14, 400, C_DIM, 0.9,
                  a->WIN_W / 2.0, a->WIN_H / 2.0 - 7.0, ALIGN_CENTER, 0.0);
        text_draw(cr, "or right-click for the menu", 12, 400, C_FAINT, 0.9,
                  a->WIN_W / 2.0, a->WIN_H / 2.0 + 14.0, ALIGN_CENTER, 0.0);
    }

    panel_paint(a, cr);

    cairo_destroy(cr);
    cairo_surface_flush(surf);
    cairo_surface_destroy(surf);
    if (wl_surface_get_version(a->surface) >= 3)
        wl_surface_set_buffer_scale(a->surface, a->scale);
    wl_surface_attach(a->surface, b->buffer, 0, 0);
    wl_surface_damage(a->surface, 0, 0, w, h);
    request_frame(a);
    wl_surface_commit(a->surface);
    b->busy = 1;
    return 1;
}

/* ------------------------------------------------------------------ */
/*  Live control socket                                                */
/* ------------------------------------------------------------------ */

static void ctl_path(char *buf, size_t n)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !rt[0]) rt = "/tmp";
    snprintf(buf, n, "%s/jtimv-ctl.sock", rt);
}

static void ctl_handle_line(App *a, char *line)
{
    while (*line == ' ' || *line == '\t') line++;
    size_t n = strlen(line);
    while (n && (line[n - 1] == ' ' || line[n - 1] == '\t' ||
                 line[n - 1] == '\r' || line[n - 1] == '\n')) line[--n] = '\0';
    if (!strcmp(line, "quit")) { a->quit = 1; return; }
    if (!strcmp(line, "fonts")) {
        char old[sizeof g_font_family];
        snprintf(old, sizeof old, "%s", g_font_family);
        fonts_config_load();
        if (strcmp(old, g_font_family)) {
            font_cache_clear();
            a->dirty = 1;
            if (a->menu) a->menu->dirty = 1;
        }
        return;
    }
    if (!strncmp(line, "rainbow", 7) &&
        (line[7] == '\0' || line[7] == ' ' || line[7] == '\t')) {
        const char *arg = line + 7;
        while (*arg == ' ' || *arg == '\t') arg++;
        int on;
        if (!*arg || !strcmp(arg, "toggle"))
            on = !rainbow_mode;
        else if (!strcmp(arg, "on"))
            on = 1;
        else if (!strcmp(arg, "off"))
            on = 0;
        else
            return;
        rainbow_set(on, mono_sec());
        a->dirty = 1;
        if (a->menu) a->menu->dirty = 1;
        return;
    }
    if (!strncmp(line, "accent", 6) && (line[6] == ' ' || line[6] == '\t')) {
        const char *arg = line + 6;
        while (*arg == ' ' || *arg == '\t') arg++;
        unsigned rgb;
        if (accent_parse(arg, &rgb)) accent_propagate(a, rgb);
    }
}

static void ctl_close_client(App *a)
{
    if (a->ctl_client_fd >= 0) {
        close(a->ctl_client_fd);
        a->ctl_client_fd = -1;
    }
    a->ctl_len = 0;
}

static void ctl_process(App *a, int flush)
{
    size_t start = 0;
    for (size_t i = 0; i < a->ctl_len; i++) {
        if (a->ctl_buf[i] == '\n') {
            a->ctl_buf[i] = '\0';
            ctl_handle_line(a, a->ctl_buf + start);
            start = i + 1;
        }
    }
    if (start > 0) {
        memmove(a->ctl_buf, a->ctl_buf + start, a->ctl_len - start);
        a->ctl_len -= start;
    }
    if (flush && a->ctl_len > 0) {
        a->ctl_buf[a->ctl_len] = '\0';
        ctl_handle_line(a, a->ctl_buf);
        a->ctl_len = 0;
    }
}

static void ctl_read_client(App *a)
{
    char buf[128];
    for (int budget = 32; budget > 0; budget--) {
        ssize_t n = read(a->ctl_client_fd, buf, sizeof buf);
        if (n > 0) {
            size_t room = sizeof a->ctl_buf - 1 - a->ctl_len;
            if ((size_t)n > room) { ctl_close_client(a); return; }
            memcpy(a->ctl_buf + a->ctl_len, buf, (size_t)n);
            a->ctl_len += (size_t)n;
            ctl_process(a, 0);
            continue;
        }
        if (n == 0) { ctl_process(a, 1); ctl_close_client(a); return; }
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            ctl_process(a, 1);
            ctl_close_client(a);
        }
        return;
    }
}

static void ctl_accept(App *a)
{
    for (int budget = 8; budget > 0; budget--) {
        int fd = accept4(a->ctl_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (a->ctl_client_fd >= 0) { close(fd); continue; }
        a->ctl_client_fd = fd;
        a->ctl_len = 0;
    }
}

static int ctl_start(App *a)
{
    a->ctl_fd = -1;
    a->ctl_client_fd = -1;
    a->ctl_len = 0;

    char path[256];
    ctl_path(path, sizeof path);
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof addr.sun_path) return 0;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return 0;
    mode_t old = umask(0077);
    int bound = bind(fd, (struct sockaddr *)&addr, sizeof addr);
    umask(old);
    if (bound < 0 && errno == EADDRINUSE) {
        /* Do not steal a live socket from another jtimv instance. */
        int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        int live = 0;
        if (probe >= 0) {
            live = connect(probe, (struct sockaddr *)&addr, sizeof addr) == 0;
            close(probe);
        }
        if (live) { close(fd); return 0; }
        unlink(path);
        old = umask(0077);
        bound = bind(fd, (struct sockaddr *)&addr, sizeof addr);
        umask(old);
    }
    if (bound < 0) {
        fprintf(stderr, "jtimv: cannot bind %s: %s\n", path, strerror(errno));
        close(fd);
        return 0;
    }
    if (listen(fd, 4) < 0) { close(fd); unlink(path); return 0; }
    a->ctl_fd = fd;
    /* Remember the filesystem inode of the path, not fstat(fd): AF_UNIX
     * listening sockets report a sockfs inode that never matches stat(path). */
    struct stat st;
    if (stat(path, &st) == 0) {
        a->ctl_dev = st.st_dev;
        a->ctl_ino = st.st_ino;
    }
    return 1;
}

static void ctl_cleanup(App *a)
{
    ctl_close_client(a);
    if (a->ctl_fd >= 0) {
        close(a->ctl_fd);
        a->ctl_fd = -1;
        char path[256];
        ctl_path(path, sizeof path);
        struct stat pst;
        /* Only remove the path if it still points at the socket we bound. */
        if (stat(path, &pst) == 0 &&
            pst.st_dev == a->ctl_dev && pst.st_ino == a->ctl_ino)
            unlink(path);
    }
}

/* ------------------------------------------------------------------ */
/*  Event loop                                                         */
/* ------------------------------------------------------------------ */

static int pump_events(App *a, int timeout_ms)
{
    if (wl_display_dispatch_pending(a->display) < 0) return -1;
    int want_write = 0;
    if (wl_display_flush(a->display) < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
        want_write = 1;
    }

    struct pollfd fds[4];
    int nfds = 0;
    int wl_idx = nfds;
    fds[nfds].fd = wl_display_get_fd(a->display);
    fds[nfds].events = POLLIN | (want_write ? POLLOUT : 0);
    fds[nfds].revents = 0;
    nfds++;
    int ctl_idx = -1, client_idx = -1, wake_idx = -1;
    if (a->ctl_fd >= 0) {
        ctl_idx = nfds;
        fds[nfds].fd = a->ctl_fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        nfds++;
    }
    if (a->ctl_client_fd >= 0) {
        client_idx = nfds;
        fds[nfds].fd = a->ctl_client_fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        nfds++;
    }
    if (a->img_async_wake_fd >= 0) {
        wake_idx = nfds;
        fds[nfds].fd = a->img_async_wake_fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        nfds++;
    }

    int ret = poll(fds, nfds, timeout_ms);
    if (ret < 0) return errno == EINTR ? 0 : -1;
    if (fds[wl_idx].revents & POLLOUT) {
        if (wl_display_flush(a->display) < 0 && errno != EAGAIN &&
            errno != EWOULDBLOCK)
            return -1;
    }
    if (fds[wl_idx].revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
    if (fds[wl_idx].revents & POLLIN) {
        if (wl_display_dispatch(a->display) < 0) return -1;
    }
    if (ctl_idx >= 0 && (fds[ctl_idx].revents & POLLIN))
        ctl_accept(a);
    if (client_idx >= 0 &&
        (fds[client_idx].revents & (POLLIN | POLLHUP | POLLERR)))
        ctl_read_client(a);
    if (wake_idx >= 0 && (fds[wake_idx].revents & POLLIN)) {
        uint64_t v;
        while (read(a->img_async_wake_fd, &v, sizeof v) == (ssize_t)sizeof v)
            ;
        a->dirty = 1; /* a background decode finished; adopt it this pass */
    }
    if (a->menu && a->menu->done) menu_close_tree(a);
    return 0;
}

static void on_signal(int sig)
{
    (void)sig;
    g_signal_quit = 1;
    if (g_app) g_app->signal_quit = 1;
}

static void cleanup(App *a)
{
    ctl_cleanup(a);
    menu_close_tree(a);
    menu_retired_cleanup(a);
    if (a->img_async_started) {
        /* Stop an in-flight worker decode before joining. The worker polls
         * this flag, kills its ffmpeg child and reaps it, so we do not wait
         * for a full wallpaper decode just to exit. */
        atomic_store_explicit(&a->img_async_cancel, 1, memory_order_relaxed);
        pthread_mutex_lock(&a->img_async_lock);
        a->img_async_quit = 1;
        a->img_async_pending = 0;
        pthread_cond_broadcast(&a->img_async_cond);
        pthread_mutex_unlock(&a->img_async_lock);
        pthread_join(a->img_async_tid, NULL);
        pthread_mutex_destroy(&a->img_async_lock);
        pthread_cond_destroy(&a->img_async_cond);
    }
    if (a->img_async_wake_fd >= 0) {
        close(a->img_async_wake_fd);
        a->img_async_wake_fd = -1;
    }
    if (a->img_async_surface) cairo_surface_destroy(a->img_async_surface);
    image_cache_clear(a);
    if (a->img_layer) cairo_surface_destroy(a->img_layer);
    if (a->img) cairo_surface_destroy(a->img);
    if (a->images) free(a->images);
    for (int i = 0; i < NBUFS; i++) shm_buffer_destroy(&a->bufs[i]);
    offer_destroy_all(a);
    if (a->frame_cb) wl_callback_destroy(a->frame_cb);
    if (a->decoration) zxdg_toplevel_decoration_v1_destroy(a->decoration);
    if (a->toplevel) xdg_toplevel_destroy(a->toplevel);
    if (a->xs) xdg_surface_destroy(a->xs);
    if (a->surface) wl_surface_destroy(a->surface);
    if (a->keyboard) wl_keyboard_destroy(a->keyboard);
    if (a->cursor_device)
        wp_cursor_shape_device_v1_destroy(a->cursor_device);
    if (a->cursor_manager)
        wp_cursor_shape_manager_v1_destroy(a->cursor_manager);
    if (a->pointer) wl_pointer_destroy(a->pointer);
    if (a->data_device) wl_data_device_destroy(a->data_device);
    if (a->seat) wl_seat_destroy(a->seat);
    for (int i = 0; i < MAX_OUTPUTS; i++)
        if (a->outputs[i].output) wl_output_destroy(a->outputs[i].output);
    if (a->registry) wl_registry_destroy(a->registry);
    if (a->display) {
        wl_display_flush(a->display);
        wl_display_disconnect(a->display);
    }
    if (a->xkb_state) xkb_state_unref(a->xkb_state);
    if (a->xkb_keymap) xkb_keymap_unref(a->xkb_keymap);
    if (a->xkb_ctx) xkb_context_unref(a->xkb_ctx);
    if (a->measure) cairo_destroy(a->measure);
    if (a->measure_surf) cairo_surface_destroy(a->measure_surf);
    if (g_ambient_glow) cairo_surface_destroy(g_ambient_glow);
    for (int i = 0; i < g_font_count; i++)
        if (g_fonts[i].fd) pango_font_description_free(g_fonts[i].fd);
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s [OPTIONS] [IMAGE|DIRECTORY]\n"
        "  IMAGE                show this image (album = its directory)\n"
        "  DIRECTORY            show all images in this directory\n"
        "  --accent #RRGGBB     override the system accent\n"
        "  --rainbow            cycle the accent colours\n"
        "  -h, --help           show this help\n"
        "Keys: Left/Right navigate, wheel/+/- zoom (1.1x), 0 fit, F fullscreen, "
        "Esc/Q close.\n"
        "The bottom-right panel also has previous, next and fullscreen buttons.\n"
        "With no IMAGE, all images in the current directory are shown.\n",
        prog);
}

int main(int argc, char **argv)
{
    App app;
    memset(&app, 0, sizeof app);
    app.ctl_fd = -1;
    app.ctl_client_fd = -1;
    app.img_async_wake_fd = -1;
    app.scale = 1;
    app.zoom = 1.0;
    app.fitting = UNI_FITTING_FULL;
    app.img_to_native_x = 1.0;
    app.img_to_native_y = 1.0;
    app.panel_hover = -1;
    g_app = &app;

    pthread_mutex_init(&app.img_async_lock, NULL);
    pthread_cond_init(&app.img_async_cond, NULL);
    atomic_init(&app.img_async_cancel, 0);
    atomic_init(&app.img_async_req, 0);
    /* Lets the worker wake the main poll() when a decode is ready; without
     * it a result would only be adopted on the next unrelated event. */
    app.img_async_wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    app.img_async_started =
        pthread_create(&app.img_async_tid, NULL, image_async_worker, &app) == 0;

    if (argc > 1 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        print_usage(argv[0]);
        return 0;
    }
    if (!accent_cli(&argc, argv)) return 1;
    if (argc > 1 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        print_usage(argv[0]);
        return 0;
    }

    state_load(&app);
    appearance_config_load(&app);

    (void)fonts_config_load();

    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, "%s", "/");
    char want[PATH_MAX] = { 0 };
    if (argc > 1) {
        char arg[PATH_MAX];
        file_uri_to_path(argv[1], arg, sizeof arg);
        if (!realpath(arg, want))
            snprintf(want, sizeof want, "%s", arg);
    }
    snprintf(app.dir, sizeof app.dir, "%s", cwd);
    int want_is_dir = 0;
    if (want[0]) {
        struct stat st;
        want_is_dir = stat(want, &st) == 0 && S_ISDIR(st.st_mode);
        if (want_is_dir) {
            /* Viewnior: vnr_file_load_single_uri() with a directory. */
            snprintf(app.dir, sizeof app.dir, "%s", want);
            want[0] = 0;
        } else {
            char *slash = strrchr(want, '/');
            if (slash) {
                char dir[PATH_MAX];
                size_t dlen = (size_t)(slash - want);
                if (dlen == 0) dlen = 1;
                snprintf(dir, sizeof dir, "%.*s", (int)dlen, want);
                snprintf(app.dir, sizeof app.dir, "%s", dir);
            }
        }
    }

    app.images = (char (*)[PATH_MAX])calloc(MAX_IMAGES, PATH_MAX);
    if (!app.images) return 1;
    app.n_images = scan_dir_images(app.dir, app.images, MAX_IMAGES);
    if (want[0]) {
        /* If the requested file itself is an image, make it current. */
        for (int i = 0; i < app.n_images; i++)
            if (!strcmp(app.images[i], want)) { app.cur = i; break; }
    }
    if (app.n_images > 0) image_show(&app, app.cur);

    /* With an image, wayland_start() sizes the window to 30% of the output;
     * the image is then fitted inside it.  Saved geometry is only the
     * empty-window fallback. */
    if (app.state_w > 0 && app.state_h > 0) {
        app.WIN_W = (double)app.state_w;
        app.WIN_H = (double)app.state_h;
    } else {
        app.WIN_W = DESIGN_W;
        app.WIN_H = DESIGN_H;
    }
    if (app.WIN_W < MIN_W) app.WIN_W = MIN_W;
    if (app.WIN_H < MIN_H) app.WIN_H = MIN_H;

    app.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    app.measure_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    if (app.measure_surf) app.measure = cairo_create(app.measure_surf);
    if (!app.xkb_ctx || !app.measure) {
        fprintf(stderr, "jtimv: cannot initialise input/text backend\n");
        cleanup(&app);
        return 1;
    }
    if (!wayland_start(&app)) {
        cleanup(&app);
        return 1;
    }
    app.dirty = 1;
    /* JTLab pushes wallpaper accents and rainbow toggles here. A missing or
     * already-owned socket just means we run without live updates. */
    ctl_start(&app);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);

    double next_accent_poll = mono_sec() + 1.0;
    while (!app.quit && !app.signal_quit && !g_signal_quit) {
        int timeout_ms = 100;
        if (rainbow_mode || menu_anim_active(&app)) timeout_ms = SEL_LAP_TICK_MS;
        if (pump_events(&app, timeout_ms) < 0) break;
        /* A close event was handled: leave before painting another frame. */
        if (app.quit || app.signal_quit || g_signal_quit) break;

        image_apply_async(&app);

        int anim = menu_anim_active(&app);
        if (accent_tick(mono_sec()) || anim) {
            app.dirty = 1;
            if (app.menu) app.menu->dirty = 1;
        }
        if (mono_sec() >= next_accent_poll) {
            next_accent_poll = mono_sec() + 1.0;
            accent_conf_poll(&app);
        }
        if (app.dirty) {
            if (app_draw(&app)) app.dirty = 0;
        }
        menu_draw(&app, app.menu);
    }

    state_save(&app);
    cleanup(&app);
    return 0;
}
