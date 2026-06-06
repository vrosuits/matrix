/*
 * ============================================================================
 *  Matrix Rain  --  a terminal "digital rain" screensaver.
 *
 *  (c) Copyright 2026 by Antony J. Ingram of UNIVERSAL I.T. SYSTEMS.
 *  Co-authored by Claude (Anthropic).
 *
 *  All rights reserved.
 * ----------------------------------------------------------------------------
 *  Half-width katakana glyphs, smooth fading green trails, white leading
 *  characters, per-column independent streaks, terminal resize handling and
 *  automatic colour-depth selection (24-bit true colour / 256 colour / 16
 *  colour).  Single write() per frame, double-buffered escape output, no
 *  external dependencies beyond a POSIX terminal.
 *
 *  Controls:  q / ESC / Ctrl-C  to quit.
 * ============================================================================
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <math.h>
#include <signal.h>
#include <termios.h>
#include <locale.h>
#include <getopt.h>
#include <stdint.h>
#include <limits.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>

#define VERSION "1.0.0"

/* ------------------------------------------------------------------------- */
/* Tunables                                                                  */
/* ------------------------------------------------------------------------- */
#define MAXD       3        /* max simultaneous streaks per column           */
#define NLEVELS    8        /* quantised brightness levels (low churn = smooth)*/
#define MAXGLYPHS  512

enum { COL_AUTO, COL_TRUE, COL_256, COL_16 };

/* ------------------------------------------------------------------------- */
/* Globals                                                                   */
/* ------------------------------------------------------------------------- */
static volatile sig_atomic_t g_resize = 1;   /* force initial sizing         */
static volatile sig_atomic_t g_quit   = 0;

static struct termios g_orig_termios;
static int            g_raw_active = 0;

static int rows = 0, cols = 0;
static int g_force_w = 0, g_force_h = 0;   /* for --stats headless sizing */
static long g_changed = 0;                 /* cells emitted this frame (stats) */

static int     *glyph = NULL;   /* persistent glyph index per cell (-1 = unset) */
static int8_t  *lev   = NULL;   /* per-frame trail level 0..NLEVELS-1 (-1 none)  */
static uint8_t *headf = NULL;   /* per-frame "is leading head" flag             */
static uint32_t*cell  = NULL;   /* current frame: encoded (colour-class, glyph)  */
static uint32_t*prev  = NULL;   /* previous frame, for delta rendering           */
static char    *outbuf= NULL;   /* assembled escape stream                      */
static size_t   outcap= 0;

typedef struct {
    double head;     /* current head row (fractional)        */
    double speed;    /* rows advanced per frame              */
    int    len;      /* trail length                         */
    int    lastrow;  /* highest integer row already painted  */
    int    active;
} Drop;
static Drop *drops = NULL;       /* cols * MAXD                          */

/* Glyph table (UTF-8 encoded strings) */
static char glyphbytes[MAXGLYPHS][5];
static int  glyphlen[MAXGLYPHS];
static int  nglyphs = 0;

/* Colour palette, precomputed once per colour mode */
typedef struct { char s[40]; int len; } Esc;
static Esc bodyEsc[NLEVELS];
static Esc headEsc;

/* Runtime options */
static double opt_speed   = 1.0;
static double opt_density = 1.0;
static int    opt_fps     = 30;
static int    opt_color   = COL_AUTO;
static int    opt_ascii   = 0;
static int    opt_bold    = 1;

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */
static inline double rndf(void) { return (double)rand() / ((double)RAND_MAX + 1.0); }

static int utf8_encode(uint32_t cp, char *o)
{
    if (cp < 0x80)        { o[0] = (char)cp; return 1; }
    if (cp < 0x800)       { o[0] = (char)(0xC0 | (cp >> 6));
                            o[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    o[0] = (char)(0xE0 | (cp >> 12));
    o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[2] = (char)(0x80 | (cp & 0x3F));
    return 3;
}

static void add_glyph(uint32_t cp)
{
    if (nglyphs >= MAXGLYPHS) return;
    int n = utf8_encode(cp, glyphbytes[nglyphs]);
    glyphbytes[nglyphs][n] = '\0';
    glyphlen[nglyphs] = n;
    nglyphs++;
}

static void build_glyphs(void)
{
    nglyphs = 0;
    if (opt_ascii) {
        for (uint32_t c = '0'; c <= '9'; c++) add_glyph(c);
        for (uint32_t c = 'A'; c <= 'Z'; c++) add_glyph(c);
        const char *sym = "@#$%&*+=-<>:.\"|/\\^~!?";
        for (const char *p = sym; *p; p++) add_glyph((uint32_t)(unsigned char)*p);
        return;
    }
    /* Half-width katakana -- the authentic Matrix glyph block. */
    for (uint32_t cp = 0xFF66; cp <= 0xFF9D; cp++) add_glyph(cp);
    /* A scattering of Latin digits and symbols, as in the films. */
    for (uint32_t c = '0'; c <= '9'; c++) add_glyph(c);
    const uint32_t sym[] = { ':', '.', '=', '*', '+', '-', '<', '>', '"',
                             0xA6 /* broken bar */, 0xFFE8 /* halfwidth | */ };
    for (size_t i = 0; i < sizeof(sym)/sizeof(sym[0]); i++) add_glyph(sym[i]);
}

/* ------------------------------------------------------------------------- */
/* Colour palette                                                            */
/* ------------------------------------------------------------------------- */
static int detect_color(void)
{
    const char *ct = getenv("COLORTERM");
    if (ct && (strstr(ct, "truecolor") || strstr(ct, "24bit"))) return COL_TRUE;
    const char *t = getenv("TERM");
    if (t && strstr(t, "direct")) return COL_TRUE;
    if (t && strstr(t, "256"))    return COL_256;
    if (t && strcmp(t, "dumb") != 0) return COL_256;
    return COL_16;
}

static void build_palette(int mode)
{
    const char *bold = opt_bold ? "1;" : "";

    for (int l = 0; l < NLEVELS; l++) {
        double in = (double)l / (double)(NLEVELS - 1);   /* 0 .. 1 */
        Esc *e = &bodyEsc[l];
        if (mode == COL_TRUE) {
            int g = (int)(40.0 + in * 215.0); if (g > 255) g = 255;
            int b = g > 170 ? (int)((g - 170) * 0.35) : 0;   /* faint phosphor glow */
            snprintf(e->s, sizeof e->s, "\x1b[38;2;0;%d;%dm", g, b);
        } else if (mode == COL_256) {
            static const int ramp[6] = { 22, 22, 28, 34, 40, 46 };
            int idx = (int)(in * 5.0 + 0.5); if (idx > 5) idx = 5; if (idx < 0) idx = 0;
            snprintf(e->s, sizeof e->s, "\x1b[38;5;%dm", ramp[idx]);
        } else { /* COL_16 */
            const char *c = in > 0.66 ? "\x1b[1;32m"
                          : in > 0.30 ? "\x1b[0;32m"
                                      : "\x1b[2;32m";
            snprintf(e->s, sizeof e->s, "%s", c);
        }
        e->len = (int)strlen(e->s);
    }

    if      (mode == COL_TRUE) snprintf(headEsc.s, sizeof headEsc.s, "\x1b[%s38;2;220;255;220m", bold);
    else if (mode == COL_256)  snprintf(headEsc.s, sizeof headEsc.s, "\x1b[%s38;5;231m", bold);
    else                       snprintf(headEsc.s, sizeof headEsc.s, "\x1b[%s37m", bold);
    headEsc.len = (int)strlen(headEsc.s);
}

/* ------------------------------------------------------------------------- */
/* Terminal control                                                          */
/* ------------------------------------------------------------------------- */
static void term_write(const char *s) { ssize_t r = write(STDOUT_FILENO, s, strlen(s)); (void)r; }

static void enter_raw(void)
{
    if (!isatty(STDIN_FILENO)) return;
    if (tcgetattr(STDIN_FILENO, &g_orig_termios) == -1) return;
    struct termios raw = g_orig_termios;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_iflag &= ~(IXON | ICRNL);
    raw.c_oflag &= ~OPOST;          /* no NL->CRNL: '\n' stays in the same column */
    raw.c_cc[VMIN]  = 0;     /* non-blocking read */
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) g_raw_active = 1;
}

/* Ensure key polling never blocks, even when stdin is not a terminal. */
static void make_stdin_nonblocking(void)
{
    int fl = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (fl != -1) fcntl(STDIN_FILENO, F_SETFL, fl | O_NONBLOCK);
}

static void leave_raw(void)
{
    if (g_raw_active) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios);
        g_raw_active = 0;
    }
}

static void cleanup(void)
{
    term_write("\x1b[0m"        /* reset attributes        */
               "\x1b[?7h"       /* re-enable line wrap     */
               "\x1b[?25h"      /* show cursor             */
               "\x1b[?1049l");  /* leave alternate screen  */
    leave_raw();
}

static void on_signal(int sig) { (void)sig; g_quit = 1; }
static void on_winch (int sig) { (void)sig; g_resize = 1; }

/* ------------------------------------------------------------------------- */
/* Allocation / resize                                                       */
/* ------------------------------------------------------------------------- */
static void resize(void)
{
    struct winsize ws;
    int nr = 24, nc = 80;
    if (g_force_w > 0 && g_force_h > 0) {
        nr = g_force_h; nc = g_force_w;
    } else if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row && ws.ws_col) {
        nr = ws.ws_row; nc = ws.ws_col;
    }
    rows = nr; cols = nc;

    free(glyph); free(lev); free(headf); free(cell); free(prev); free(drops);

    size_t n = (size_t)rows * cols;
    glyph  = malloc(n * sizeof *glyph);
    lev    = malloc(n * sizeof *lev);
    headf  = malloc(n * sizeof *headf);
    cell   = calloc(n, sizeof *cell);
    prev   = calloc(n, sizeof *prev);   /* all-blank: matches the cleared screen */
    drops  = calloc((size_t)cols * MAXD, sizeof *drops);
    if (!glyph || !lev || !headf || !cell || !prev || !drops) {
        cleanup();
        fprintf(stderr, "matrix: out of memory\n");
        exit(1);
    }
    for (size_t i = 0; i < n; i++) glyph[i] = -1;

    /* Clear the screen so the terminal state matches our (blank) prev buffer. */
    term_write("\x1b[2J\x1b[H");

    /* Worst case per changed cell: cursor-move + colour escape + widest glyph. */
    size_t need = n * (sizeof headEsc.s + 16) + (size_t)rows * 2 + 64;
    if (need > outcap) {
        free(outbuf);
        outbuf = malloc(need);
        if (!outbuf) { cleanup(); fprintf(stderr, "matrix: out of memory\n"); exit(1); }
        outcap = need;
    }

    /* Desync the columns so the rain does not start as a flat wall. */
    for (int c = 0; c < cols; c++) {
        if (rndf() < 0.5) {
            Drop *d = &drops[c * MAXD];
            d->active  = 1;
            d->head    = rndf() * rows;
            d->speed   = (0.20 + rndf() * 0.55) * opt_speed;
            int maxlen = rows > 40 ? 40 : rows;
            d->len     = 6 + rand() % (maxlen > 6 ? maxlen - 5 : 1);
            d->lastrow = (int)floor(d->head);
        }
    }
    g_resize = 0;
}

/* ------------------------------------------------------------------------- */
/* Simulation                                                                */
/* ------------------------------------------------------------------------- */
static void spawn(Drop *d)
{
    d->active  = 1;
    d->head    = 0.0;
    d->lastrow = -1;
    d->speed   = (0.20 + rndf() * 0.55) * opt_speed;
    int maxlen = rows > 40 ? 40 : rows;
    d->len     = 6 + rand() % (maxlen > 6 ? maxlen - 5 : 1);
}

static void update(void)
{
    double spawn_prob = 0.020 * opt_density;

    for (int c = 0; c < cols; c++) {
        Drop *base = &drops[c * MAXD];

        /* Advance existing streaks and reveal freshly-uncovered rows. */
        for (int k = 0; k < MAXD; k++) {
            Drop *d = &base[k];
            if (!d->active) continue;
            d->head += d->speed;
            int hr = (int)floor(d->head);
            if (hr > d->lastrow) {
                for (int r = d->lastrow + 1; r <= hr; r++)
                    if (r >= 0 && r < rows)
                        glyph[r * cols + c] = rand() % nglyphs;
                d->lastrow = hr;
            }
            if (hr - d->len >= rows) d->active = 0;     /* fully off the bottom */

            /* Glyph shimmer: occasionally mutate a character in the trail. */
            if (d->active && rndf() < 0.30) {
                int p = rand() % d->len;
                int r = (int)floor(d->head) - p;
                if (r >= 0 && r < rows) glyph[r * cols + c] = rand() % nglyphs;
            }
        }

        /* Maybe spawn a new streak in a free slot, spaced from the newest. */
        int freeslot = -1;
        double topmost = 1e9;
        for (int k = 0; k < MAXD; k++) {
            if (base[k].active) { if (base[k].head < topmost) topmost = base[k].head; }
            else if (freeslot < 0) freeslot = k;
        }
        if (freeslot >= 0) {
            double gap = 4.0 + rndf() * 12.0;
            if ((topmost > 1e8 || topmost > gap) && rndf() < spawn_prob)
                spawn(&base[freeslot]);
        }
    }
}

/* Trail brightness profile (p = cells behind the head, 1..len).
 *
 * A short bright GLOW just behind the head, then a CONSTANT green body, then a
 * short FADE at the tail.  The constant body is the trick: as the head steps to
 * a new row, body cells keep their level and so are *not* re-emitted -- only the
 * ~GLOW+FADE cells near the two ends change, and they cluster vertically.  That
 * is what keeps the frame tiny and the motion stutter-free at any resolution.  */
#define GLOW 3
#define FADE 5
#define MIDLVL 4
static inline int trail_level(int p, int len)
{
    if (p <= GLOW) return (NLEVELS - 1) - (p - 1);  /* 7,6,5 ... brightest green */
    int fadestart = len - FADE;
    if (p < fadestart) return MIDLVL;               /* steady body               */
    int t = len - p;                                /* 0 at the very last cell   */
    int lv = (t * MIDLVL) / (FADE > 0 ? FADE : 1);
    if (lv >= MIDLVL) lv = MIDLVL - 1;
    return lv;                                       /* fade to black at the tail */
}

static void paint(void)
{
    size_t n = (size_t)rows * cols;
    memset(lev,   0xFF, n * sizeof *lev);   /* 0xFF == -1 == no trail here */
    memset(headf, 0,    n * sizeof *headf);

    for (int c = 0; c < cols; c++) {
        for (int k = 0; k < MAXD; k++) {
            Drop *d = &drops[c * MAXD + k];
            if (!d->active) continue;
            int hr = (int)floor(d->head);
            for (int p = 0; p < d->len; p++) {
                int r = hr - p;
                if (r < 0)     break;      /* off the top: nothing further up */
                if (r >= rows) continue;   /* head still below the screen      */
                int idx = r * cols + c;
                if (p == 0) { headf[idx] = 1; if (lev[idx] < NLEVELS - 1) lev[idx] = NLEVELS - 1; }
                else {
                    int l = trail_level(p, d->len);
                    if (l > lev[idx]) lev[idx] = (int8_t)l;
                }
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Rendering -- delta only: emit just the cells that changed this frame.      */
/* ------------------------------------------------------------------------- */

/* Cell encoding: 0 == blank.  Otherwise high 16 bits = colour class + 1      */
/* (1..NLEVELS = body level, NLEVELS+1 = head), low 16 bits = glyph index.    */
#define CLASS_HEAD NLEVELS

static inline char *put_uint(char *o, unsigned v)
{
    char tmp[10]; int n = 0;
    do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *o++ = tmp[--n];
    return o;
}

static void build_cells(void)
{
    size_t n = (size_t)rows * cols;
    for (size_t idx = 0; idx < n; idx++) {
        int cls;
        if (headf[idx])        cls = CLASS_HEAD;
        else if (lev[idx] >= 0) cls = lev[idx];
        else { cell[idx] = 0; continue; }   /* blank */

        int g = glyph[idx];
        if (g < 0) { g = rand() % nglyphs; glyph[idx] = g; }
        cell[idx] = ((uint32_t)(cls + 1) << 16) | (uint32_t)g;
    }
}

/* Bytes an old-style full redraw (every cell, every frame) would emit -- used
 * only by --stats, to honestly quantify what the delta renderer saves.        */
static size_t full_redraw_bytes(const uint32_t *buf)
{
    size_t b = 3 + 4;                    /* home + reset */
    const Esc *last = NULL;
    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < cols; c++) {
            uint32_t cv = buf[r * cols + c];
            if (cv == 0) { b += 1; last = NULL; continue; }
            int cls = (int)(cv >> 16) - 1;
            const Esc *want = (cls == CLASS_HEAD) ? &headEsc : &bodyEsc[cls];
            if (want != last) { b += want->len; last = want; }
            b += glyphlen[(int)(cv & 0xFFFF)];
        }
        if (r < rows - 1) b += 2;        /* CRLF */
    }
    return b;
}

static size_t build_frame(void)
{
    char *o = outbuf;
    const Esc *last = NULL;          /* last colour emitted; SGR survives moves */

    /* Column-major: the rain runs vertically, so changed cells cluster down a
     * column.  Within such a run we step down with "\b\n" (2 bytes) instead of
     * a full absolute cursor address (~9 bytes).  Autowrap is off, so after a
     * glyph the cursor sits at column c+1, except in the last column where it
     * stays put -- hence the per-column 'adv' (how far the cursor overshot).  */
    for (int c = 0; c < cols; c++) {
        int prev_r = -2;             /* row of the previous emitted cell in run  */
        int adv = (c == cols - 1) ? 0 : 1;
        for (int r = 0; r < rows; r++) {
            int idx = r * cols + c;
            uint32_t cv = cell[idx];
            if (cv == prev[idx]) continue;          /* unchanged: skip          */
            g_changed++;

            if (prev_r == r - 1) {                   /* directly below last cell */
                if (adv) *o++ = '\b';                /* back to column c         */
                *o++ = '\n';                         /* down one row, same column*/
            } else {                                 /* jump elsewhere, absolute */
                *o++ = '\x1b'; *o++ = '[';
                o = put_uint(o, (unsigned)(r + 1)); *o++ = ';';
                o = put_uint(o, (unsigned)(c + 1)); *o++ = 'H';
            }

            if (cv == 0) {           /* cell went blank: erase with a space      */
                *o++ = ' ';
            } else {
                int cls = (int)(cv >> 16) - 1;
                const Esc *want = (cls == CLASS_HEAD) ? &headEsc : &bodyEsc[cls];
                if (want != last) { memcpy(o, want->s, want->len); o += want->len; last = want; }
                int g = (int)(cv & 0xFFFF);
                memcpy(o, glyphbytes[g], glyphlen[g]); o += glyphlen[g];
            }
            prev_r = r;
        }
    }

    /* This frame becomes next frame's reference. */
    uint32_t *t = prev; prev = cell; cell = t;

    if (o == outbuf) return 0;       /* nothing changed -- don't touch the tty   */
    memcpy(o, "\x1b[0m", 4); o += 4;
    return (size_t)(o - outbuf);
}

static void flush_frame(size_t total)
{
    size_t off = 0;
    while (off < total) {
        ssize_t w = write(STDOUT_FILENO, outbuf + off, total - off);
        if (w < 0) { if (errno == EINTR) continue; break; }
        off += (size_t)w;
    }
}

/* ------------------------------------------------------------------------- */
/* Main loop                                                                 */
/* ------------------------------------------------------------------------- */
static long now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

static void check_input(void)
{
    char b;
    while (read(STDIN_FILENO, &b, 1) == 1) {
        if (b == 'q' || b == 'Q' || b == 27 /* ESC */ || b == 3 /* ^C */)
            g_quit = 1;
    }
}

/* Headless benchmark: run N frames at a forced size, report delta efficiency. */
static int run_stats(const char *spec)
{
    int w = 0, h = 0, n = 0;
    if (sscanf(spec, "%dx%dx%d", &w, &h, &n) != 3 || w < 1 || h < 1 || n < 1) {
        fprintf(stderr, "matrix: --stats expects WxHxN, e.g. 400x100x300\n");
        return 2;
    }
    g_force_w = w; g_force_h = h; g_resize = 1;
    resize();

    int warmup = h;                 /* let the screen fill before measuring   */
    long long bytes = 0, fullbytes = 0, changed = 0, fullcells = (long long)w * h;
    int measured = 0;
    for (int i = 0; i < n + warmup; i++) {
        update();
        paint();
        build_cells();
        size_t full = full_redraw_bytes(cell);   /* before build_frame swaps */
        g_changed = 0;
        size_t sz = build_frame();
        if (i >= warmup) { bytes += sz; fullbytes += full; changed += g_changed; measured++; }
    }
    double cpf = (double)changed / measured;
    double dpf = (double)bytes / measured;
    double fpf = (double)fullbytes / measured;
    printf("Delta-render benchmark  %dx%d (%lld cells), %d measured frames\n", w, h, fullcells, measured);
    printf("  cells updated / frame : %.0f of %lld  (%.1f%% of the screen)\n", cpf, fullcells, 100.0 * cpf / fullcells);
    printf("  delta bytes   / frame : %.0f\n", dpf);
    printf("  full redraw   / frame : %.0f  (what the naive renderer pushed)\n", fpf);
    printf("  -> %.1fx less data, %.1fx fewer cell updates to the terminal\n",
           fpf / dpf, (double)fullcells / cpf);
    return 0;
}

static void usage(const char *prog)
{
    printf(
"Matrix Rain " VERSION "  --  terminal digital-rain screensaver\n"
"(c) Copyright 2026 Antony J. Ingram, UNIVERSAL I.T. SYSTEMS.  Co-authored by Claude.\n\n"
"Usage: %s [options]\n\n"
"  -s, --speed   FACTOR   rain speed multiplier      (default 1.0)\n"
"  -d, --density FACTOR   streak density multiplier  (default 1.0)\n"
"  -f, --fps     N        target frames per second   (default 30)\n"
"  -c, --color   MODE     auto | true | 256 | 16     (default auto)\n"
"  -a, --ascii            use ASCII glyphs (no katakana)\n"
"  -B, --no-bold          do not embolden leading characters\n"
"  -h, --help             show this help and exit\n"
"  -v, --version          show version and exit\n\n"
"Controls: q / ESC / Ctrl-C to quit.\n", prog);
}

int main(int argc, char **argv)
{
    setlocale(LC_ALL, "");

    static struct option longopts[] = {
        { "speed",   required_argument, 0, 's' },
        { "density", required_argument, 0, 'd' },
        { "fps",     required_argument, 0, 'f' },
        { "color",   required_argument, 0, 'c' },
        { "colour",  required_argument, 0, 'c' },
        { "ascii",   no_argument,       0, 'a' },
        { "no-bold", no_argument,       0, 'B' },
        { "help",    no_argument,       0, 'h' },
        { "version", no_argument,       0, 'v' },
        { "stats",   required_argument, 0, 'S' },
        { 0, 0, 0, 0 }
    };
    const char *stats_spec = NULL;
    int ch;
    while ((ch = getopt_long(argc, argv, "s:d:f:c:aBhvS:", longopts, NULL)) != -1) {
        switch (ch) {
        case 's': opt_speed   = atof(optarg); if (opt_speed   <= 0) opt_speed   = 1.0; break;
        case 'd': opt_density = atof(optarg); if (opt_density <= 0) opt_density = 1.0; break;
        case 'f': opt_fps     = atoi(optarg); if (opt_fps < 1) opt_fps = 1; if (opt_fps > 240) opt_fps = 240; break;
        case 'a': opt_ascii   = 1; break;
        case 'B': opt_bold    = 0; break;
        case 'c':
            if      (!strcmp(optarg, "true") || !strcmp(optarg, "truecolor")) opt_color = COL_TRUE;
            else if (!strcmp(optarg, "256"))                                   opt_color = COL_256;
            else if (!strcmp(optarg, "16"))                                    opt_color = COL_16;
            else                                                               opt_color = COL_AUTO;
            break;
        case 'S': stats_spec = optarg; break;
        case 'h': usage(argv[0]); return 0;
        case 'v': printf("Matrix Rain " VERSION "\n"); return 0;
        default:  usage(argv[0]); return 2;
        }
    }

    srand((unsigned)(time(NULL) ^ (getpid() << 16)));

    build_glyphs();
    build_palette(opt_color == COL_AUTO ? detect_color() : opt_color);

    if (stats_spec) return run_stats(stats_spec);

    atexit(cleanup);
    struct sigaction sa = {0};
    sa.sa_handler = on_signal; sigaction(SIGINT, &sa, NULL); sigaction(SIGTERM, &sa, NULL);
    sa.sa_handler = on_winch;  sigaction(SIGWINCH, &sa, NULL);

    term_write("\x1b[?1049h"   /* alternate screen */
               "\x1b[?25l"     /* hide cursor      */
               "\x1b[?7l"      /* disable line wrap (no scroll on last cell) */
               "\x1b[2J");     /* clear            */
    enter_raw();
    make_stdin_nonblocking();

    long frame_ns = 1000000000L / opt_fps;

    while (!g_quit) {
        long start = now_ns();

        if (g_resize) resize();
        update();
        paint();
        build_cells();
        flush_frame(build_frame());
        check_input();

        long elapsed = now_ns() - start;
        long sleep_ns = frame_ns - elapsed;
        if (sleep_ns > 0) {
            struct timespec ts = { sleep_ns / 1000000000L, sleep_ns % 1000000000L };
            nanosleep(&ts, NULL);
        }
    }

    cleanup();
    return 0;
}
