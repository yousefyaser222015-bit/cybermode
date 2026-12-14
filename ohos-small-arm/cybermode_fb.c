/*
 * Cybermode desktop for OpenHarmony LiteOS-A on QEMU ARM (board arm_virt).
 *
 * No OpenHarmony graphics framework and no service manager: the app opens /dev/fb0
 * (registered by device/qemu/drivers/virtio/virtgpu.c through fb_register), maps the
 * virtio-gpu scanout, and draws every frame itself. Input is read from the HDF input
 * event node the virtio-tablet driver creates (/dev/hdf/eventN, with /dev/hdf/
 * hdf_input_eventN as the service name), parsed as evdev-style records, and turned
 * into a pointer, clicks and keys.
 *
 * The scanout is R,G,B,X in memory, so a colour defined as 0x00RRGGBB is stored with
 * its red and blue bytes swapped.
 *
 * Presentation model (this is what keeps the display from flickering):
 *
 *   g_back          a full 960x480 off-screen frame, composed in RAM
 *   DrawScene()     a pure function of the app state; it paints the whole UI into
 *                   g_back but only inside the current clip rectangle
 *   DrawOverlays()  the parts that move on their own: pointer, header clock, the
 *                   clock app's seconds
 *   FlushRect()     copies one finished rectangle from g_back to the scanout
 *
 * Nothing is ever drawn into the visible framebuffer except through FlushRect(), and
 * the visible framebuffer is never cleared. A frame is composed off-screen, then
 * published as complete rectangles, so the display cannot sample a half-drawn
 * screen. Redraws happen only when something actually changed: the pointer moved,
 * a key was pressed, or a clock digit ticked.
 */
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef NOTES_PATH
#define NOTES_PATH "/storage/data/notes.txt"
#endif
#ifndef STORAGE_DIR
#define STORAGE_DIR "/storage/data"
#endif

#define FB_PATH "/dev/fb0"
#define WIDTH 960
#define HEIGHT 480
#define BPP 4
#define STRIDE (WIDTH * BPP)
#define FB_SIZE (STRIDE * HEIGHT)

/* palette, 0x00RRGGBB */
#define C_BG 0x0005080Cu
#define C_BG2 0x00091018u
#define C_PANEL 0x000C1620u
#define C_PANEL_HI 0x00152836u
#define C_TILE 0x000E1A25u
#define C_TILE_HI 0x00172C3Bu
#define C_EDGE 0x001A3141u
#define C_EDGE_HI 0x002E5265u
#define C_ACCENT 0x0019D2C8u
#define C_ACCENT_D 0x000E7C77u
#define C_TEXT 0x00DCEFECu
#define C_MUTED 0x006F8D99u
#define C_DIM 0x003A5866u
#define C_WARN 0x00E0A030u
#define C_HOLE 0x0005080Cu

struct Rect {
    int x;
    int y;
    int w;
    int h;
};

static uint32_t *g_fb = NULL;
/* The composed frame. Kept in static storage: LiteOS-A gives the process a small
 * heap and this must never fail to allocate. 1.8 MB of BSS. */
static uint32_t g_back[WIDTH * HEIGHT];

/* clip window, inclusive of the pixel at x+w-1 */
static int g_clipX = 0;
static int g_clipY = 0;
static int g_clipW = WIDTH;
static int g_clipH = HEIGHT;

static uint32_t Swap(uint32_t c)
{
    return ((c & 0xFFu) << 16) | (c & 0xFF00u) | ((c >> 16) & 0xFFu);
}

static void ClipAll(void)
{
    g_clipX = 0;
    g_clipY = 0;
    g_clipW = WIDTH;
    g_clipH = HEIGHT;
}

static void ClipRect(int x, int y, int w, int h)
{
    int x0 = x;
    int y0 = y;
    int x1 = x + w;
    int y1 = y + h;
    if (x0 < 0) {
        x0 = 0;
    }
    if (y0 < 0) {
        y0 = 0;
    }
    if (x1 > WIDTH) {
        x1 = WIDTH;
    }
    if (y1 > HEIGHT) {
        y1 = HEIGHT;
    }
    g_clipX = x0;
    g_clipY = y0;
    g_clipW = x1 > x0 ? x1 - x0 : 0;
    g_clipH = y1 > y0 ? y1 - y0 : 0;
}

/* ---------- raster primitives ---------- */

static void Span(int y, int x0, int x1, uint32_t px)
{
    uint32_t *row;
    int i;
    if (y < g_clipY || y >= g_clipY + g_clipH) {
        return;
    }
    if (x0 < g_clipX) {
        x0 = g_clipX;
    }
    if (x1 > g_clipX + g_clipW - 1) {
        x1 = g_clipX + g_clipW - 1;
    }
    if (x1 < x0) {
        return;
    }
    row = g_back + (size_t)y * WIDTH;
    for (i = x0; i <= x1; i++) {
        row[i] = px;
    }
}

static void FillRect(int x, int y, int w, int h, uint32_t color)
{
    uint32_t px = Swap(color);
    int j;
    if (w <= 0 || h <= 0) {
        return;
    }
    if (y < g_clipY) {
        h -= g_clipY - y;
        y = g_clipY;
    }
    if (y + h > g_clipY + g_clipH) {
        h = g_clipY + g_clipH - y;
    }
    for (j = 0; j < h; j++) {
        Span(y + j, x, x + w - 1, px);
    }
}

/* Blend one pixel with an unswapped colour at 0..255 coverage. */
static void BlendPixel(int x, int y, uint32_t color, int alpha)
{
    uint32_t *p;
    uint32_t dst;
    int r;
    int g;
    int b;
    if (x < g_clipX || x >= g_clipX + g_clipW || y < g_clipY || y >= g_clipY + g_clipH) {
        return;
    }
    if (alpha <= 0) {
        return;
    }
    p = g_back + (size_t)y * WIDTH + x;
    if (alpha >= 255) {
        *p = Swap(color);
        return;
    }
    dst = *p;
    r = (int)(dst & 0xFFu);
    g = (int)((dst >> 8) & 0xFFu);
    b = (int)((dst >> 16) & 0xFFu);
    r = (r * (255 - alpha) + (int)(color & 0xFFu) * alpha) / 255;
    g = (g * (255 - alpha) + (int)((color >> 8) & 0xFFu) * alpha) / 255;
    b = (b * (255 - alpha) + (int)((color >> 16) & 0xFFu) * alpha) / 255;
    *p = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16);
}

static int Isqrt(int v)
{
    int r = 0;
    if (v <= 0) {
        return 0;
    }
    while ((r + 1) * (r + 1) <= v) {
        r++;
    }
    return r;
}

/* Horizontal inset of a rounded corner, in half pixels, for row i of r. */
static int ArcHalfInset(int r, int i)
{
    int dy2 = 2 * r - 2 * i - 1;
    int v = 4 * r * r - dy2 * dy2;
    return 2 * r - Isqrt(v);
}

static void FillRoundRect(int x, int y, int w, int h, int r, uint32_t color)
{
    uint32_t px = Swap(color);
    int i;
    if (w <= 0 || h <= 0) {
        return;
    }
    if (r <= 0) {
        FillRect(x, y, w, h, color);
        return;
    }
    if (r > w / 2) {
        r = w / 2;
    }
    if (r > h / 2) {
        r = h / 2;
    }
    FillRect(x, y + r, w, h - 2 * r, color);
    for (i = 0; i < r; i++) {
        int inset = ArcHalfInset(r, i);
        int k = inset >> 1;
        int half = inset & 1;
        int x0 = x + k + half;
        int x1 = x + w - 1 - k - half;
        Span(y + i, x0, x1, px);
        Span(y + h - 1 - i, x0, x1, px);
        if (half) {
            BlendPixel(x + k, y + i, color, 128);
            BlendPixel(x + w - 1 - k, y + i, color, 128);
            BlendPixel(x + k, y + h - 1 - i, color, 128);
            BlendPixel(x + w - 1 - k, y + h - 1 - i, color, 128);
        }
    }
}

static void Panel(int x, int y, int w, int h, int r, uint32_t fill, uint32_t edge)
{
    FillRoundRect(x, y, w, h, r, edge);
    FillRoundRect(x + 1, y + 1, w - 2, h - 2, r > 0 ? r - 1 : 0, fill);
}

static void FillCircle(int cx, int cy, int radius, uint32_t color)
{
    int dy;
    if (radius <= 0) {
        return;
    }
    for (dy = -radius; dy <= radius; dy++) {
        int hw = Isqrt(radius * radius - dy * dy);
        Span(cy + dy, cx - hw, cx + hw, Swap(color));
    }
}

static void RingCircle(int cx, int cy, int radius, int thickness, uint32_t color)
{
    int dy;
    int inner = radius - thickness;
    if (inner < 0) {
        inner = 0;
    }
    for (dy = -radius; dy <= radius; dy++) {
        int hw = Isqrt(radius * radius - dy * dy);
        int iy = dy < 0 ? -dy : dy;
        int hwIn = iy <= inner ? Isqrt(inner * inner - dy * dy) : -1;
        if (hwIn < 0) {
            Span(cy + dy, cx - hw, cx + hw, Swap(color));
        } else {
            Span(cy + dy, cx - hw, cx - hwIn - 1, Swap(color));
            Span(cy + dy, cx + hwIn + 1, cx + hw, Swap(color));
        }
    }
}

static void ThickLine(int x0, int y0, int x1, int y1, int thickness, uint32_t color)
{
    int dx = x1 - x0;
    int dy = y1 - y0;
    int steps;
    int i;
    int half = thickness / 2;
    dx = dx < 0 ? -dx : dx;
    dy = dy < 0 ? -dy : dy;
    steps = dx > dy ? dx : dy;
    if (steps == 0) {
        FillCircle(x0, y0, half > 0 ? half : 1, color);
        return;
    }
    for (i = 0; i <= steps; i++) {
        int px = x0 + (x1 - x0) * i / steps;
        int py = y0 + (y1 - y0) * i / steps;
        if (thickness <= 1) {
            Span(py, px, px, Swap(color));
        } else {
            FillCircle(px, py, half, color);
        }
    }
}

/* vertical gradient, top colour at y, bottom colour at y+h-1 */
static void GradientV(int x, int y, int w, int h, uint32_t top, uint32_t bot)
{
    int j;
    int tr = (int)(top & 0xFFu);
    int tg = (int)((top >> 8) & 0xFFu);
    int tb = (int)((top >> 16) & 0xFFu);
    int br = (int)(bot & 0xFFu);
    int bg = (int)((bot >> 8) & 0xFFu);
    int bb = (int)((bot >> 16) & 0xFFu);
    for (j = 0; j < h; j++) {
        int r = tr + (br - tr) * j / (h > 1 ? h - 1 : 1);
        int g = tg + (bg - tg) * j / (h > 1 ? h - 1 : 1);
        int b = tb + (bb - tb) * j / (h > 1 ? h - 1 : 1);
        Span(y + j, x, x + w - 1, (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16));
    }
}

/* ---------- input state ---------- */

static volatile int g_ptrX = WIDTH / 2;
static volatile int g_ptrY = HEIGHT / 2;
static volatile int g_ptrSeen = 0;
static volatile int g_clickX = -1;
static volatile int g_clickY = -1;
static volatile int g_clicks = 0;
static volatile int g_keys = 0;
static volatile int g_lastKey = 0;
static volatile int g_events = 0;
static volatile int g_inputFd = -1;
static volatile int g_btnDown = 0;
static char g_inputName[64] = "none";
/* ---------- state ---------- */

static char g_notes[8192];
static size_t g_notesLen = 0;
static char g_calcDisplay[32] = "0";
static double g_calcAccum = 0.0;
static char g_calcPending = 0;
static int g_calcNewEntry = 1;
static int g_shift = 0;
static char g_fileNames[9][56];
static char g_fileTypes[9];
static int g_fileCount = 0;
static int g_filesAvailable = 1;
static int g_filePreviewOpen = 0;
static char g_filePreviewName[56] = "";
static char g_filePreview[2048];
static size_t g_filePreviewLen = 0;
static int g_filePreviewError = 0;

#define SCREEN_HOME 0
#define SCREEN_NOTES 1
#define SCREEN_CALC 2
#define SCREEN_FILES 3
#define SCREEN_CLOCK 4
#define SCREEN_SYSTEM 5

#define APP_COUNT 5

static int g_screen = SCREEN_HOME;
static int g_selected = -1;
static int g_hover = -1; /* hovered launcher tile, -1 for none */

/* hit testing */
#define HIT_NONE 0
#define HIT_TILE 1
#define HIT_DOCK 2
#define HIT_BACK 3
#define HIT_HOME 4
#define HIT_CALC 5
#define HIT_FILE 6
#define HIT_LIST 7

static int g_hitKind = HIT_NONE;
static int g_hitIndex = -1;

/* last thing the desktop did, shown in the dock */
static char g_status[40] = "READY";

/* set whenever the whole frame has to be composed again */
static int g_fullDirty = 1;

/* live system facts for the System page, read from /proc when the page is opened */
static unsigned long g_memTotalKb;
static unsigned long g_memFreeKb;
static unsigned long g_uptimeSec;
static int g_memOk;
static int g_uptimeOk;

static void SysInfoRefresh(void)
{
    FILE *f;
    char line[128];
    unsigned long total = 0;
    unsigned long avail = 0;
    unsigned long freeKb = 0;

    g_memOk = 0;
    f = fopen("/proc/meminfo", "r");
    if (f) {
        while (fgets(line, sizeof(line), f) != NULL) {
            unsigned long kb;
            if (sscanf(line, "MemTotal: %lu", &kb) == 1) {
                total = kb;
            } else if (sscanf(line, "MemAvailable: %lu", &kb) == 1) {
                avail = kb;
            } else if (sscanf(line, "MemFree: %lu", &kb) == 1) {
                freeKb = kb;
            }
        }
        fclose(f);
        if (total > 0) {
            g_memTotalKb = total;
            g_memFreeKb = avail > 0 ? avail : freeKb;
            g_memOk = 1;
        }
    }

    g_uptimeOk = 0;
    f = fopen("/proc/uptime", "r");
    if (f) {
        double up = 0.0;
        if (fscanf(f, "%lf", &up) == 1 && up >= 0.0) {
            g_uptimeSec = (unsigned long)up;
            g_uptimeOk = 1;
        }
        fclose(f);
    }
    printf("cybermode: sysinfo mem %d %lu/%lu kB uptime %d %lu s\n", g_memOk, g_memFreeKb,
           g_memTotalKb, g_uptimeOk, g_uptimeSec);
}

struct Glyph {
    char c;
    uint8_t rows[7];
};

static const struct Glyph kGlyphs[] = {
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
    {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x1F}},
    {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x0A, 0x0A, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
    {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
    {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {' ', {0, 0, 0, 0, 0, 0, 0}},
    {'-', {0, 0, 0, 0x1F, 0, 0, 0}},
    {'.', {0, 0, 0, 0, 0, 0x0C, 0x0C}},
    {':', {0, 0x0C, 0x0C, 0, 0x0C, 0x0C, 0}},
    {'/', {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10}},
    {'<', {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02}},
    {'>', {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08}},
    {'#', {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A}},
    {'+', {0, 0x04, 0x04, 0x1F, 0x04, 0x04, 0}},
    {'*', {0, 0x15, 0x0E, 0x1F, 0x0E, 0x15, 0}},
    {'=', {0, 0, 0x1F, 0, 0x1F, 0, 0}},
    {'_', {0, 0, 0, 0, 0, 0, 0x1F}},
    {'?', {0x0E, 0x11, 0x01, 0x02, 0x04, 0, 0x04}},
};

static const uint8_t *Glyph(char c)
{
    size_t i;
    if (c >= 'a' && c <= 'z') {
        c = (char)(c - 'a' + 'A');
    }
    for (i = 0; i < sizeof(kGlyphs) / sizeof(kGlyphs[0]); i++) {
        if (kGlyphs[i].c == c) {
            return kGlyphs[i].rows;
        }
    }
    return kGlyphs[36].rows;
}

static int TextWidth(const char *s, int scale, int gap)
{
    int n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n > 0 ? n * (5 * scale + gap) - gap : 0;
}

/* One glyph row drawn as runs of set pixels: a handful of spans instead of one
 * fill per pixel, which matters on a single-core cortex-a7 under TCG. */
static void DrawText(const char *s, int x, int y, int scale, int gap, uint32_t color)
{
    uint32_t px = Swap(color);
    int cx = x;
    const char *p;
    if (scale <= 0) {
        return;
    }
    for (p = s; *p != '\0'; p++) {
        const uint8_t *rows = Glyph(*p);
        int r;
        if (cx + 5 * scale < g_clipX) {
            cx += 5 * scale + gap;
            continue;
        }
        if (cx >= g_clipX + g_clipW) {
            return;
        }
        for (r = 0; r < 7; r++) {
            int c = 0;
            uint8_t bits = rows[r];
            while (c < 5) {
                int start;
                int j;
                if (!((bits >> (4 - c)) & 1)) {
                    c++;
                    continue;
                }
                start = c;
                while (c < 5 && ((bits >> (4 - c)) & 1)) {
                    c++;
                }
                for (j = 0; j < scale; j++) {
                    Span(y + r * scale + j, cx + start * scale, cx + c * scale - 1, px);
                }
            }
        }
        cx += 5 * scale + gap;
    }
}

static void DrawTextCentered(const char *s, int cx, int y, int scale, int gap, uint32_t color)
{
    DrawText(s, cx - TextWidth(s, scale, gap) / 2, y, scale, gap, color);
}

static void DrawTextRight(const char *s, int right, int y, int scale, int gap, uint32_t color)
{
    DrawText(s, right - TextWidth(s, scale, gap), y, scale, gap, color);
}

/* ---------- icons ----------
 * Every icon is drawn from primitives inside a square box of side s at (x, y), so
 * the same artwork works at 64 px on the launcher and 24 px in the dock. `hole` is
 * the colour the icon punches through to: the surface it sits on.
 */
static int U(int u, int s)
{
    return u * s / 100;
}

static void IconNotes(int x, int y, int s, uint32_t ink, uint32_t hole)
{
    int l = x + U(16, s);
    int t = y + U(8, s);
    int w = U(68, s);
    int h = U(84, s);
    int i;
    FillRoundRect(l, t, w, h, U(9, s), ink);
    for (i = 0; i < 3; i++) {
        FillRect(l + U(14, s), t + U(22, s) + i * U(17, s), U(40, s), U(7, s), hole);
    }
}

static void IconCalc(int x, int y, int s, uint32_t ink, uint32_t hole)
{
    int l = x + U(14, s);
    int t = y + U(8, s);
    int w = U(72, s);
    int h = U(84, s);
    int row;
    int col;
    FillRoundRect(l, t, w, h, U(10, s), ink);
    FillRect(l + U(12, s), t + U(12, s), w - U(24, s), U(14, s), hole);
    for (row = 0; row < 3; row++) {
        for (col = 0; col < 3; col++) {
            FillRoundRect(l + U(12, s) + col * U(18, s), t + U(34, s) + row * U(17, s),
                          U(11, s), U(11, s), U(3, s), hole);
        }
    }
}

static void IconFiles(int x, int y, int s, uint32_t ink, uint32_t hole)
{
    int l = x + U(8, s);
    int t = y + U(18, s);
    int w = U(84, s);
    FillRoundRect(l, t + U(10, s), w, U(62, s), U(8, s), ink);
    FillRoundRect(l, t, U(38, s), U(22, s), U(6, s), ink);
    FillRect(l + U(14, s), t + U(34, s), U(34, s), U(7, s), hole);
    FillRect(l + U(14, s), t + U(50, s), U(24, s), U(7, s), hole);
}

static void IconClock(int x, int y, int s, uint32_t ink, uint32_t hole)
{
    int cx = x + s / 2;
    int cy = y + s / 2;
    int r = U(46, s);
    int th = U(11, s);
    RingCircle(cx, cy, r, th > 0 ? th : 1, ink);
    ThickLine(cx, cy, cx, cy - U(26, s), U(9, s), ink);
    ThickLine(cx, cy, cx + U(20, s), cy + U(12, s), U(8, s), ink);
    (void)hole;
}

static void IconSystem(int x, int y, int s, uint32_t ink, uint32_t hole)
{
    int l = x + U(24, s);
    int t = y + U(24, s);
    int w = U(52, s);
    int i;
    FillRoundRect(l, t, w, w, U(8, s), ink);
    for (i = 0; i < 3; i++) {
        int off = U(9, s) + i * U(16, s);
        FillRect(l + off, t - U(12, s), U(9, s), U(14, s), ink);
        FillRect(l + off, t + w - U(2, s), U(9, s), U(14, s), ink);
        FillRect(l - U(12, s), t + off, U(14, s), U(9, s), ink);
        FillRect(l + w - U(2, s), t + off, U(14, s), U(9, s), ink);
    }
    FillRoundRect(l + U(16, s), t + U(16, s), U(20, s), U(20, s), U(5, s), hole);
}

static void IconBack(int x, int y, int s, uint32_t ink)
{
    int cx = x + s / 2;
    int cy = y + s / 2;
    ThickLine(cx + U(14, s), cy - U(26, s), cx - U(14, s), cy, U(9, s), ink);
    ThickLine(cx - U(14, s), cy, cx + U(14, s), cy + U(26, s), U(9, s), ink);
}

static void DrawAppIcon(int app, int x, int y, int s, uint32_t ink, uint32_t hole)
{
    switch (app) {
        case 0: IconNotes(x, y, s, ink, hole); break;
        case 1: IconCalc(x, y, s, ink, hole); break;
        case 2: IconFiles(x, y, s, ink, hole); break;
        case 3: IconClock(x, y, s, ink, hole); break;
        case 4: IconSystem(x, y, s, ink, hole); break;
        default: break;
    }
}

static void DrawMark(int x, int y, int s, uint32_t ink, uint32_t hole)
{
    FillRoundRect(x, y, s, s, s / 4, ink);
    FillRoundRect(x + s / 4, y + s / 4, s / 2, s / 2, s / 8, hole);
    FillRect(x + s / 4, y + s / 2 - s / 12, s / 2, s / 6, ink);
}
/* QEMU's virt machine maps a PL031 RTC at 0x09010000; its DR register at
 * offset 0 holds seconds since the epoch. The kernel has no RTC driver, so the
 * app reads the register itself through /dev/mem. */
#define RTC_BASE  0x09010000UL
#define RTC_EPOCH_MIN 1600000000UL
#define RTC_EPOCH_MAX 4000000000UL

static volatile uint32_t *g_rtc = NULL;

static int RtcTry(uint32_t off)
{
    int fd = open("/dev/mem", O_RDONLY);
    void *map = NULL;
    uint32_t v;

    if (fd < 0) {
        printf("cybermode: open /dev/mem failed: %d\n", errno);
        return -1;
    }
    map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, (off_t)off);
    close(fd);
    if (map == MAP_FAILED || map == NULL) {
        printf("cybermode: mmap rtc offset 0x%x failed: %d\n", off, errno);
        return -1;
    }
    v = *(volatile uint32_t *)map;
    printf("cybermode: rtc offset 0x%x reads %u\n", off, v);
    if (v < RTC_EPOCH_MIN || v > RTC_EPOCH_MAX) {
        munmap(map, 4096);
        return -1;
    }
    g_rtc = (volatile uint32_t *)map;
    return 0;
}

static void RtcOpen(void)
{
    /* mmap offset is bytes here; try the page number too in case this kernel
     * wants the offset already shifted. The value check tells us which won. */
    if (RtcTry((uint32_t)RTC_BASE) == 0) {
        return;
    }
    if (RtcTry((uint32_t)(RTC_BASE >> 12)) == 0) {
        return;
    }
    printf("cybermode: pl031 rtc not readable, clock falls back\n");
}

static time_t RtcNow(void)
{
    uint32_t v;
    if (g_rtc == NULL) {
        return 0;
    }
    v = g_rtc[0];
    if (v < RTC_EPOCH_MIN || v > RTC_EPOCH_MAX) {
        return 0;
    }
    return (time_t)v;
}

static const char *kWday[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
static const char *kMon[12] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                               "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};

/* Africa/Cairo, spelled out because the image carries no timezone database:
 * UTC+2 all year, UTC+3 from 00:00 on the last Friday of April (local) until
 * the end of the last Thursday of October. */
#define CAIRO_STD_OFFSET 7200
#define CAIRO_DST_OFFSET 10800

static long DaysFromCivil(int y, int m, int d)
{
    long era;
    unsigned yoe, doy, doe;

    y -= (m <= 2);
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (153U * (unsigned)(m + (m > 2 ? -3 : 9)) + 2U) / 5U + (unsigned)d - 1U;
    doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097L + (long)doe - 719468L;
}

static void CivilFromDays(long z, int *y, int *m, int *d)
{
    long era;
    unsigned doe, yoe, doy, mp;
    int yy, mm, dd;

    z += 719468L;
    era = (z >= 0 ? z : z - 146096L) / 146097L;
    doe = (unsigned)(z - era * 146097L);
    yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    yy = (int)yoe + (int)era * 400;
    doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    mp = (5U * doy + 2U) / 153U;
    dd = (int)(doy - (153U * mp + 2U) / 5U + 1U);
    mm = (int)(mp + (mp < 10U ? 3U : (unsigned)-9));
    *y = yy + (mm <= 2);
    *m = mm;
    *d = dd;
}

static int WeekdayFromDays(long days)
{
    int wd = (int)((days + 4L) % 7L);
    return wd < 0 ? wd + 7 : wd;
}

/* day number of the last given weekday (0=Sun) in a month */
static long LastWeekdayOfMonth(int year, int month, int weekday)
{
    long first;
    long last;
    int nextYear = year;
    int nextMonth = month + 1;
    int back;

    if (nextMonth > 12) {
        nextMonth = 1;
        nextYear++;
    }
    first = DaysFromCivil(year, month, 1);
    (void)first;
    last = DaysFromCivil(nextYear, nextMonth, 1) - 1;
    back = (WeekdayFromDays(last) - weekday + 7) % 7;
    return last - back;
}

static int CairoOffset(time_t utc)
{
    long days = (long)(utc / 86400);
    int y, m, d;
    long dstStartDay, dstEndDay;
    time_t dstStart, dstEnd;

    CivilFromDays(days, &y, &m, &d);
    dstStartDay = LastWeekdayOfMonth(y, 4, 5);   /* last Friday of April */
    dstEndDay = LastWeekdayOfMonth(y, 10, 4);    /* last Thursday of October */
    dstStart = (time_t)(dstStartDay * 86400L - CAIRO_STD_OFFSET);
    dstEnd = (time_t)((dstEndDay + 1L) * 86400L - CAIRO_DST_OFFSET);
    if (utc >= dstStart && utc < dstEnd) {
        return CAIRO_DST_OFFSET;
    }
    return CAIRO_STD_OFFSET;
}

static void CairoNow(time_t utc, struct tm *out, int *offset)
{
    int off = CairoOffset(utc);
    time_t local = utc + off;
    long days = (long)(local / 86400);
    long secs = (long)(local % 86400);
    int y, m, d;

    CivilFromDays(days, &y, &m, &d);
    out->tm_year = y - 1900;
    out->tm_mon = m - 1;
    out->tm_mday = d;
    out->tm_hour = (int)(secs / 3600);
    out->tm_min = (int)((secs % 3600) / 60);
    out->tm_sec = (int)(secs % 60);
    out->tm_wday = WeekdayFromDays(days);
    out->tm_yday = 0;
    out->tm_isdst = (off == CAIRO_DST_OFFSET) ? 1 : 0;
    if (offset != NULL) {
        *offset = off;
    }
}

static void ClockText(char *buf, size_t len)
{
    time_t now = RtcNow();
    if (now == 0) {
        now = time(NULL);
    }
    if (now > 1600000000) {
        struct tm lt;
        CairoNow(now, &lt, NULL);
        snprintf(buf, len, "%s %02d %s %02d:%02d", kWday[lt.tm_wday % 7], lt.tm_mday,
                 kMon[lt.tm_mon % 12], lt.tm_hour, lt.tm_min);
        return;
    }
    snprintf(buf, len, "T+%05lus", (unsigned long)now);
}

static void LoadNotes(void)
{
    g_notesLen = 0;
    g_notes[0] = '\0';
    FILE *f = fopen(NOTES_PATH, "r");
    if (f == NULL) {
        return;
    }
    g_notesLen = fread(g_notes, 1, sizeof(g_notes) - 1, f);
    g_notes[g_notesLen] = '\0';
    fclose(f);
}

static int NotesLineCount(void);

static void SaveNotes(void)
{
    FILE *f = fopen(NOTES_PATH, "w");
    if (f == NULL) {
        printf("cybermode: cannot save %s: %d\n", NOTES_PATH, errno);
        return;
    }
    if (g_notesLen != 0) {
        (void)fwrite(g_notes, 1, g_notesLen, f);
    }
    fclose(f);
    snprintf(g_status, sizeof(g_status), "NOTES SAVED %u BYTES", (unsigned)g_notesLen);
    printf("cybermode: notes saved %lu bytes %d lines\n", (unsigned long)g_notesLen,
           NotesLineCount());
}

static void NoteAdd(char c)
{
    if (g_notesLen + 1 >= sizeof(g_notes)) {
        return;
    }
    g_notes[g_notesLen++] = c;
    g_notes[g_notesLen] = '\0';
    SaveNotes();
}

static void NoteBackspace(void)
{
    if (g_notesLen == 0) {
        return;
    }
    g_notes[--g_notesLen] = '\0';
    SaveNotes();
}

static void CalcSet(double value)
{
    snprintf(g_calcDisplay, sizeof(g_calcDisplay), "%.8g", value);
}

static double CalcApply(double left, double right, char op)
{
    switch (op) {
        case '+': return left + right;
        case '-': return left - right;
        case '*': return left * right;
        case '/': return right == 0.0 ? 0.0 : left / right;
        default: return right;
    }
}

static void CalcClear(void)
{
    snprintf(g_calcDisplay, sizeof(g_calcDisplay), "0");
    g_calcAccum = 0.0;
    g_calcPending = 0;
    g_calcNewEntry = 1;
}

static void CalcDigit(char digit)
{
    size_t n = strlen(g_calcDisplay);
    if (g_calcNewEntry || strcmp(g_calcDisplay, "ERROR") == 0) {
        g_calcDisplay[0] = '\0';
        n = 0;
        g_calcNewEntry = 0;
    }
    if (n < sizeof(g_calcDisplay) - 2) {
        if (n == 1 && g_calcDisplay[0] == '0') {
            n = 0;
        }
        g_calcDisplay[n] = digit;
        g_calcDisplay[n + 1] = '\0';
    }
}

static void CalcOperator(char op)
{
    double value;
    if (strcmp(g_calcDisplay, "ERROR") == 0) {
        CalcClear();
    }
    value = strtod(g_calcDisplay, NULL);
    if (g_calcPending != 0 && !g_calcNewEntry) {
        if (g_calcPending == '/' && value == 0.0) {
            snprintf(g_calcDisplay, sizeof(g_calcDisplay), "ERROR");
            g_calcPending = 0;
            g_calcNewEntry = 1;
            return;
        }
        g_calcAccum = CalcApply(g_calcAccum, value, g_calcPending);
    } else if (g_calcPending == 0) {
        g_calcAccum = value;
    }
    g_calcPending = op;
    CalcSet(g_calcAccum);
    g_calcNewEntry = 1;
}

static void CalcEquals(void)
{
    double value;
    if (g_calcPending == 0 || strcmp(g_calcDisplay, "ERROR") == 0) {
        return;
    }
    value = strtod(g_calcDisplay, NULL);
    if (g_calcPending == '/' && value == 0.0) {
        snprintf(g_calcDisplay, sizeof(g_calcDisplay), "ERROR");
        g_calcPending = 0;
        g_calcNewEntry = 1;
        return;
    }
    g_calcAccum = CalcApply(g_calcAccum, value, g_calcPending);
    g_calcPending = 0;
    CalcSet(g_calcAccum);
    g_calcNewEntry = 1;
    printf("cybermode: calculator result %s\n", g_calcDisplay);
}

static void CalcInputInner(char c)
{
    if (c >= '0' && c <= '9') {
        CalcDigit(c);
    } else if (c == 'C') {
        CalcClear();
    } else if (c == '=') {
        CalcEquals();
    } else if (c == '+' || c == '-' || c == '*' || c == '/') {
        CalcOperator(c);
    }
}

static void CalcInput(char c)
{
    CalcInputInner(c);
    snprintf(g_status, sizeof(g_status), "CALC %s", g_calcDisplay);
}

static char KeyCharacter(int code)
{
    static const char letters[26] = {
        'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P',
        'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L',
        'Z', 'X', 'C', 'V', 'B', 'N', 'M'
    };
    static const int letterCodes[26] = {
        16, 17, 18, 19, 20, 21, 22, 23, 24, 25,
        30, 31, 32, 33, 34, 35, 36, 37, 38,
        44, 45, 46, 47, 48, 49, 50
    };
    static const char digits[10] = "1234567890";
    int i;
    if (code >= 2 && code <= 11) {
        return digits[code - 2];
    }
    if (code == 57) {
        return ' ';
    }
    if (code == 12) {
        return '-';
    }
    if (code == 52) {
        return '.';
    }
    for (i = 0; i < 26; i++) {
        if (letterCodes[i] == code) {
            return letters[i];
        }
    }
    return '\0';
}

static void AppKey(int code)
{
    if (g_screen == 1) {
        if (code == 14) {
            NoteBackspace();
        } else if (code == 28) {
            NoteAdd('\n');
        } else {
            char c = KeyCharacter(code);
            if (c != '\0') {
                NoteAdd(c);
            }
        }
    } else if (g_screen == 2) {
        char c = KeyCharacter(code);
        if (c >= '0' && c <= '9') {
            CalcInput(c);
        } else if (code == 13) {
            CalcInput(g_shift ? '+' : '=');
        } else if (code == 78) {
            CalcInput('+');
        } else if (code == 12 || code == 74) {
            CalcInput('-');
        } else if (code == 55) {
            CalcInput('*');
        } else if (code == 53 || code == 98) {
            CalcInput('/');
        } else if (code == 28 || code == 96) {
            CalcInput('=');
        } else if (code == 46) {
            CalcInput('C');
        }
    }
}
/* Files: browse the storage partition. Directories open, ".." goes up, files
 * preview up to 2 KB of text. */
static char g_dir[96] = STORAGE_DIR;
static unsigned g_fileSizes[9];

static int AtRoot(void)
{
    return strcmp(g_dir, STORAGE_DIR) == 0;
}

static void DirUp(void)
{
    int n = (int)strlen(g_dir);
    while (n > 0 && g_dir[n - 1] == '/') {
        n--;
    }
    while (n > 0 && g_dir[n - 1] != '/') {
        n--;
    }
    if (n > 0) {
        n--;
    }
    if (n < (int)strlen(STORAGE_DIR)) {
        snprintf(g_dir, sizeof(g_dir), "%s", STORAGE_DIR);
        return;
    }
    g_dir[n] = '\0';
}

/* Directories first, then files, each alphabetically: the list order must not
 * depend on the order the filesystem happens to return entries in. A leading ".."
 * stays at the top. */
static void SortFiles(void)
{
    int first = (g_fileCount > 0 && g_fileTypes[0] == 'U') ? 1 : 0;
    int i;
    for (i = first + 1; i < g_fileCount; i++) {
        char name[56];
        char type = g_fileTypes[i];
        unsigned size = g_fileSizes[i];
        int j = i - 1;
        snprintf(name, sizeof(name), "%s", g_fileNames[i]);
        while (j >= first && ((g_fileTypes[j] != 'D' && type == 'D') ||
                              (g_fileTypes[j] == type && strcmp(g_fileNames[j], name) > 0))) {
            snprintf(g_fileNames[j + 1], sizeof(g_fileNames[j + 1]), "%s", g_fileNames[j]);
            g_fileTypes[j + 1] = g_fileTypes[j];
            g_fileSizes[j + 1] = g_fileSizes[j];
            j--;
        }
        snprintf(g_fileNames[j + 1], sizeof(g_fileNames[j + 1]), "%s", name);
        g_fileTypes[j + 1] = type;
        g_fileSizes[j + 1] = size;
    }
}

static void LoadFiles(void)
{
    DIR *dir = opendir(g_dir);
    int i;
    struct dirent *entry;
    char path[160];
    struct stat st;
    g_fileCount = 0;
    g_filesAvailable = (dir != NULL);
    if (dir == NULL) {
        printf("cybermode: files cannot open %s\n", g_dir);
        return;
    }
    if (!AtRoot()) {
        snprintf(g_fileNames[0], sizeof(g_fileNames[0]), "..");
        g_fileTypes[0] = 'U';
        g_fileSizes[0] = 0;
        g_fileCount = 1;
    }
    while ((entry = readdir(dir)) != NULL && g_fileCount < 9) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        snprintf(g_fileNames[g_fileCount], sizeof(g_fileNames[g_fileCount]), "%.55s",
                 entry->d_name);
        snprintf(path, sizeof(path), "%s/%.55s", g_dir, g_fileNames[g_fileCount]);
        g_fileSizes[g_fileCount] = 0;
        if (stat(path, &st) == 0) {
            g_fileTypes[g_fileCount] = S_ISDIR(st.st_mode) ? 'D' : 'F';
            g_fileSizes[g_fileCount] = S_ISDIR(st.st_mode) ? 0 : (unsigned)st.st_size;
        } else {
            g_fileTypes[g_fileCount] = 'F';
        }
        g_fileCount++;
    }
    closedir(dir);
    SortFiles();
    /* Report the rows the screen shows: the QEMU test taps a row by index, so the
     * order has to be in the serial log, not guessed. */
    for (i = 0; i < g_fileCount; i++) {
        printf("cybermode: files row %d %s %s\n", i,
               g_fileTypes[i] == 'D' ? "dir" : (g_fileTypes[i] == 'U' ? "up" : "file"),
               g_fileNames[i]);
    }
}

static void OpenFilePreview(int index)
{
    char path[160];
    int fd;
    ssize_t n;

    if (index < 0 || index >= g_fileCount) {
        return;
    }
    snprintf(g_filePreviewName, sizeof(g_filePreviewName), "%s", g_fileNames[index]);
    snprintf(path, sizeof(path), "%s/%.55s", g_dir, g_filePreviewName);
    g_filePreviewError = 0;
    fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        g_filePreviewError = 1;
        snprintf(g_filePreview, sizeof(g_filePreview), "CANNOT OPEN FILE");
        g_filePreviewLen = strlen(g_filePreview);
    } else {
        n = read(fd, g_filePreview, sizeof(g_filePreview) - 1);
        close(fd);
        if (n < 0) {
            g_filePreviewError = 1;
            snprintf(g_filePreview, sizeof(g_filePreview), "READ ERROR");
            g_filePreviewLen = strlen(g_filePreview);
        } else {
            g_filePreview[n] = '\0';
            g_filePreviewLen = (size_t)n;
        }
    }
    g_filePreviewOpen = 1;
    snprintf(g_status, sizeof(g_status), "PREVIEW %.24s", g_filePreviewName);
    if (g_filePreviewError) {
        printf("cybermode: files preview %s error\n", g_filePreviewName);
    } else {
        printf("cybermode: files preview %s bytes %lu\n", g_filePreviewName,
               (unsigned long)g_filePreviewLen);
    }
}

/* Enter a directory, or go up with "..". */
static void EnterDir(int index)
{
    if (index < 0 || index >= g_fileCount) {
        return;
    }
    if (g_fileTypes[index] == 'U') {
        DirUp();
        printf("cybermode: files up to %s\n", g_dir);
    } else {
        char next[96];
        snprintf(next, sizeof(next), "%s/%s", g_dir, g_fileNames[index]);
        if (strlen(next) >= sizeof(g_dir)) {
            return;
        }
        snprintf(g_dir, sizeof(g_dir), "%s", next);
        printf("cybermode: files enter %s\n", g_dir);
    }
    LoadFiles();
    snprintf(g_status, sizeof(g_status), "DIR %s", AtRoot() ? "STORAGE" : g_dir + strlen(STORAGE_DIR) + 1);
    g_fullDirty = 1;
}
/* ---------- layout ---------- */

#define MARGIN 24
#define STATUS_H 44
#define DOCK_H 64
#define DOCK_Y (HEIGHT - DOCK_H)
#define TILE_Y 92
#define TILE_W 168
#define TILE_H 196
#define TILE_GAP 18
#define ICON_S 64
#define CARD_Y 306
#define CARD_H 86
#define CARD_W 293
#define CARD_GAP 16
#define CARD_X0 MARGIN
#define DOCK_ICON_X0 64
#define DOCK_ICON_STEP 48
#define DOCK_ICON_S 26

static const char *kAppNames[APP_COUNT] = {"NOTES", "CALC", "FILES", "CLOCK", "SYSTEM"};
static const char *kAppTags[APP_COUNT] = {"LOCAL TEXT", "BASIC MATH", "DATA FOLDER",
                                          "CAIRO TIME", "ABOUT"};

static struct Rect TileRect(int i)
{
    struct Rect r;
    r.x = MARGIN + i * (TILE_W + TILE_GAP);
    r.y = TILE_Y;
    r.w = TILE_W;
    r.h = TILE_H;
    return r;
}

static struct Rect BackRect(void)
{
    struct Rect r = {20, 8, 40, 36};
    return r;
}

static struct Rect DockRect(int i)
{
    struct Rect r;
    r.x = DOCK_ICON_X0 - 9 + i * DOCK_ICON_STEP;
    r.y = DOCK_Y + 12;
    r.w = 44;
    r.h = 40;
    return r;
}

static struct Rect CalcKeyRect(int row, int col)
{
    struct Rect r;
    r.x = 39 + col * (210 + 14);
    r.y = 150 + row * (52 + 8);
    r.w = 210;
    r.h = 52;
    return r;
}

static struct Rect FileRowRect(int i)
{
    struct Rect r;
    r.x = MARGIN + 8;
    r.y = 108 + i * 34;
    r.w = 912 - 16;
    r.h = 32;
    return r;
}

static struct Rect ListButtonRect(void)
{
    struct Rect r = {816, 70, 100, 30};
    return r;
}

static int InRect(const struct Rect *r, int x, int y)
{
    return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

static int PointInTile(int i, int x, int y)
{
    struct Rect r = TileRect(i);
    return InRect(&r, x, y);
}

static void HitTest(int x, int y)
{
    int i;
    struct Rect r;
    g_hitKind = HIT_NONE;
    g_hitIndex = -1;
    if (y < STATUS_H) {
        return;
    }
    for (i = 0; i < APP_COUNT; i++) {
        r = DockRect(i);
        if (InRect(&r, x, y)) {
            g_hitKind = HIT_DOCK;
            g_hitIndex = i;
            return;
        }
    }
    if (g_screen == SCREEN_HOME) {
        for (i = 0; i < APP_COUNT; i++) {
            if (PointInTile(i, x, y)) {
                g_hitKind = HIT_TILE;
                g_hitIndex = i;
                return;
            }
        }
        return;
    }
    r = BackRect();
    if (InRect(&r, x, y)) {
        g_hitKind = HIT_BACK;
        return;
    }
    if (g_screen == SCREEN_CALC) {
        for (i = 0; i < 16; i++) {
            r = CalcKeyRect(i / 4, i % 4);
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_CALC;
                g_hitIndex = i;
                return;
            }
        }
    } else if (g_screen == SCREEN_FILES) {
        if (g_filePreviewOpen) {
            r = ListButtonRect();
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_LIST;
                return;
            }
            return;
        }
        if (!g_filesAvailable) {
            return;
        }
        for (i = 0; i < g_fileCount; i++) {
            r = FileRowRect(i);
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_FILE;
                g_hitIndex = i;
                return;
            }
        }
    }
}

/* ---------- shared chrome ---------- */

static void DrawStatusBar(void)
{
    GradientV(0, 0, WIDTH, STATUS_H, C_BG2, C_BG);
    FillRect(0, STATUS_H - 1, WIDTH, 1, C_EDGE);
    FillRect(0, STATUS_H - 1, 96, 1, C_ACCENT);
    DrawMark(16, 12, 20, C_ACCENT, C_BG2);
    DrawText("CYBERMODE", 46, 15, 2, 3, C_ACCENT);
    FillRect(170, 14, 1, 16, C_EDGE);
    DrawText(g_screen == SCREEN_HOME ? "DESKTOP" : kAppNames[g_screen - 1], 184, 15, 2, 3,
             C_MUTED);
    /* the header clock is an overlay: DrawOverlays() paints it */
}

static void DrawDock(void)
{
    int i;
    char line[96];
    GradientV(0, DOCK_Y, WIDTH, DOCK_H, C_BG, C_BG2);
    FillRect(0, DOCK_Y, WIDTH, 1, C_EDGE);
    FillRect(0, DOCK_Y, WIDTH, 1, C_EDGE);
    DrawMark(20, DOCK_Y + 18, 28, C_ACCENT, C_BG);
    for (i = 0; i < APP_COUNT; i++) {
        struct Rect r = DockRect(i);
        int active = (g_screen == i + 1);
        int hot = (g_hitKind == HIT_DOCK && g_hitIndex == i);
        int pressed = hot && g_btnDown;
        int bx = DOCK_ICON_X0 + i * DOCK_ICON_STEP;
        if (hot || active || pressed) {
            FillRoundRect(r.x, r.y, r.w, r.h, 8, pressed ? C_ACCENT_D : (hot ? C_TILE_HI : C_TILE));
        }
        DrawAppIcon(i, bx, DOCK_Y + 19, DOCK_ICON_S, active ? C_ACCENT : C_TEXT, hot ? C_TILE_HI : C_BG);
        if (active) {
            FillRect(r.x + 12, DOCK_Y + 50, 20, 2, C_ACCENT);
        }
    }
    FillRect(312, DOCK_Y + 18, 1, 28, C_EDGE);
    snprintf(line, sizeof(line), "%.28s", g_inputFd >= 0 ? g_inputName : "NO INPUT");
    DrawText(g_screen == SCREEN_HOME ? "PICK AN APP" : "ESC OR BACK RETURNS HOME", 328,
             DOCK_Y + 12, 2, 3, C_MUTED);
    DrawText(g_status, 328, DOCK_Y + 32, 2, 3, C_ACCENT_D);
    DrawTextRight("V8 ARM VIRT", WIDTH - MARGIN, DOCK_Y + 15, 2, 3, C_TEXT);
    DrawTextRight(line, WIDTH - MARGIN, DOCK_Y + 33, 2, 3, C_DIM);
}

static void DrawHome(void)
{
    char line[64];
    int i;
    struct tm lt;
    time_t now = RtcNow();

    if (now == 0) {
        now = time(NULL);
    }
    DrawText("APPS", MARGIN, 58, 2, 3, C_ACCENT);
    FillRect(MARGIN + 52, 64, 40, 2, C_ACCENT_D);
    if (now > 1600000000) {
        CairoNow(now, &lt, NULL);
        snprintf(line, sizeof(line), "%s %02d %s", kWday[lt.tm_wday % 7], lt.tm_mday,
                 kMon[lt.tm_mon % 12]);
        DrawTextRight(line, WIDTH - MARGIN, 58, 2, 3, C_MUTED);
    }
    for (i = 0; i < APP_COUNT; i++) {
        struct Rect r = TileRect(i);
        int hot = (g_hitKind == HIT_TILE && g_hitIndex == i);
        int pressed = hot && g_btnDown;
        Panel(r.x, r.y, r.w, r.h, 12, pressed ? C_TILE_HI : (hot ? C_TILE_HI : C_TILE),
              hot ? C_ACCENT : C_EDGE);
        if (pressed) {
            FillRoundRect(r.x + 1, r.y + 1, r.w - 2, r.h - 2, 11, C_PANEL_HI);
        }
        DrawAppIcon(i, r.x + (TILE_W - ICON_S) / 2, r.y + 26, ICON_S, hot ? C_ACCENT : C_TEXT,
                    (hot || pressed) ? C_PANEL_HI : C_TILE);
        DrawTextCentered(kAppNames[i], r.x + r.w / 2, r.y + 116, 3, 4, hot ? C_ACCENT : C_TEXT);
        DrawTextCentered(kAppTags[i], r.x + r.w / 2, r.y + 148, 2, 3, C_MUTED);
        if (hot) {
            FillRect(r.x + 58, r.y + 170, 52, 2, C_ACCENT);
        }
    }
    /* quick facts under the launcher */
    {
        static const char *titles[3] = {"SYSTEM", "DISPLAY", "INPUT"};
        static const char *vals[3][2] = {
            {"OPENHARMONY 5.0.3", "LITEOS-A CORTEX-A7"},
            {"960 X 480 X 32", "VIRTIO-GPU FRAMEBUFFER"},
            {"VIRTIO TABLET + KBD", "EVENTS 000000"},
        };
        for (i = 0; i < 3; i++) {
            int cx = CARD_X0 + i * (CARD_W + CARD_GAP);
            Panel(cx, CARD_Y, CARD_W, CARD_H, 10, C_PANEL, C_EDGE);
            FillRect(cx + 16, CARD_Y + 18, 3, 12, C_ACCENT);
            DrawText(titles[i], cx + 28, CARD_Y + 16, 2, 3, C_ACCENT);
            DrawText(vals[i][0], cx + 16, CARD_Y + 38, 2, 2, C_TEXT);
            if (i == 2) {
                snprintf(line, sizeof(line), "%s %06d", g_inputFd >= 0 ? "EVENTS" : "NO DEVICE",
                         g_events);
                DrawText(line, cx + 16, CARD_Y + 58, 2, 2, C_MUTED);
            } else {
                DrawText(vals[i][1], cx + 16, CARD_Y + 58, 2, 2, C_MUTED);
            }
        }
    }
    DrawTextCentered("CLICK AN APP, PRESS 1 TO 5, OR USE THE DOCK", WIDTH / 2, 400, 2, 3, C_DIM);
}

/* ---------- app screens ---------- */

static void DrawChip(int x, int y, const char *label, uint32_t color)
{
    int w = TextWidth(label, 2, 2) + 20;
    Panel(x, y, w, 24, 6, C_PANEL_HI, color);
    DrawText(label, x + 10, y + 5, 2, 2, color);
}

#define NOTES_WRAP 72
#define NOTES_TOP 116
#define NOTES_STEP 20
#define NOTES_BOTTOM 372

/* number of wrapped lines the notes text occupies */
static int NotesLineCount(void)
{
    size_t i = 0;
    int n = 0;
    int total = 0;
    while (i < g_notesLen) {
        char c = g_notes[i++];
        if (c == '\n' || n >= NOTES_WRAP) {
            total++;
            n = 0;
            if (c == '\n') {
                continue;
            }
        }
        n++;
    }
    if (n > 0) {
        total++;
    }
    return total;
}

static void DrawNotesScreen(void)
{
    size_t i = 0;
    int n = 0;
    int lineNo = 0;
    int total;
    int visible;
    int skip;
    int y = NOTES_TOP;
    char line[NOTES_WRAP + 8];
    char foot[64];

    Panel(MARGIN, 60, WIDTH - 2 * MARGIN, 332, 12, C_PANEL, C_EDGE);
    DrawText("/STORAGE/DATA/NOTES.TXT", MARGIN + 20, 74, 2, 2, C_ACCENT);
    DrawChip(WIDTH - MARGIN - 120, 70, "AUTOSAVE", C_ACCENT_D);
    FillRect(MARGIN + 16, 102, WIDTH - 2 * MARGIN - 32, 1, C_EDGE);

    /* the caret always sits at the end of the text, so the panel follows the tail
     * of a note that is longer than the screen instead of hiding the new lines */
    total = NotesLineCount();
    visible = (NOTES_BOTTOM - NOTES_TOP) / NOTES_STEP + 1;
    skip = total - visible;
    if (skip < 0) {
        skip = 0;
    }

    while (i < g_notesLen && y < NOTES_BOTTOM) {
        char c = g_notes[i++];
        int emit = 0;
        if (c == '\n' || n >= NOTES_WRAP) {
            emit = 1;
        }
        if (emit) {
            line[n] = '\0';
            if (lineNo >= skip) {
                DrawText(line, MARGIN + 20, y, 2, 2, C_TEXT);
                y += NOTES_STEP;
            }
            lineNo++;
            n = 0;
            if (c == '\n') {
                continue;
            }
        }
        if ((unsigned char)c < 32 || (unsigned char)c > 126) {
            c = '?';
        }
        line[n++] = c;
    }
    if (y < NOTES_BOTTOM) {
        line[n] = '\0';
        if (lineNo >= skip) {
            if (n > 0) {
                DrawText(line, MARGIN + 20, y, 2, 2, C_TEXT);
            }
            FillRect(MARGIN + 20 + TextWidth(line, 2, 2) + 3, y, 2, 14, C_ACCENT);
        }
    }

    if (g_notesLen == 0) {
        DrawText("START TYPING TO WRITE A NOTE", MARGIN + 20, NOTES_TOP, 2, 3, C_MUTED);
    }
    if (skip > 0) {
        snprintf(foot, sizeof(foot), "LAST %d OF %d LINES", visible, total);
    } else if (total == 1) {
        snprintf(foot, sizeof(foot), "1 LINE");
    } else {
        snprintf(foot, sizeof(foot), "%d LINES", total);
    }
    DrawText(foot, MARGIN + 20, 372, 2, 2, C_DIM);
    snprintf(foot, sizeof(foot), "%u BYTES SAVED", (unsigned)g_notesLen);
    DrawTextRight(foot, WIDTH - MARGIN - 20, 372, 2, 2, C_DIM);
    DrawTextCentered("TYPE TO WRITE - ENTER NEW LINE - BACKSPACE DELETE", WIDTH / 2, 400, 2, 3,
                     C_DIM);
}

static void DrawCalculatorScreen(void)
{
    static const char *keys[4][4] = {
        {"7", "8", "9", "/"}, {"4", "5", "6", "*"},
        {"1", "2", "3", "-"}, {"C", "0", "=", "+"}
    };
    int row;
    int col;
    Panel(MARGIN, 60, WIDTH - 2 * MARGIN, 84, 12, C_PANEL, C_EDGE);
    DrawText("RESULT", MARGIN + 20, 74, 2, 2, C_ACCENT);
    DrawTextRight(g_calcDisplay, WIDTH - MARGIN - 20, 92, 6, 4, C_TEXT);
    for (row = 0; row < 4; row++) {
        for (col = 0; col < 4; col++) {
            struct Rect r = CalcKeyRect(row, col);
            int id = row * 4 + col;
            int hot = (g_hitKind == HIT_CALC && g_hitIndex == id);
            int pressed = hot && g_btnDown;
            int op = (col == 3 || row == 3);
            uint32_t fill = C_PANEL;
            uint32_t ink = op ? C_ACCENT : C_TEXT;
            if (keys[row][col][0] == '=') {
                fill = hot ? C_ACCENT : C_ACCENT_D;
                ink = C_BG;
            } else if (pressed) {
                fill = C_ACCENT_D;
                ink = C_BG;
            } else if (hot) {
                fill = C_PANEL_HI;
                ink = C_ACCENT;
            }
            Panel(r.x, r.y, r.w, r.h, 10, fill, hot ? C_ACCENT : C_EDGE);
            DrawTextCentered(keys[row][col], r.x + r.w / 2, r.y + 16, 3, 3, ink);
        }
    }
    DrawTextCentered("CLICK THE KEYS OR TYPE NUMBERS AND OPERATORS", WIDTH / 2, 400, 2, 3, C_DIM);
}

static void DrawSmallFileIcon(int x, int y, char kind, uint32_t ink, uint32_t hole)
{
    if (kind == 'U') {
        ThickLine(x + 10, y + 15, x + 10, y + 3, 3, ink);
        ThickLine(x + 10, y + 3, x + 4, y + 9, 3, ink);
        ThickLine(x + 10, y + 3, x + 16, y + 9, 3, ink);
        return;
    }
    if (kind == 'D') {
        FillRoundRect(x, y + 5, 20, 13, 3, ink);
        FillRoundRect(x, y + 1, 9, 6, 2, ink);
        FillRect(x + 4, y + 9, 12, 2, hole);
    } else {
        FillRoundRect(x + 2, y + 1, 15, 18, 3, ink);
        FillRect(x + 5, y + 6, 9, 2, hole);
        FillRect(x + 5, y + 10, 9, 2, hole);
        FillRect(x + 5, y + 14, 6, 2, hole);
    }
}

/* wrapped line count of the open text preview, using the preview's own width */
static int FilesPreviewLineCount(void)
{
    size_t i = 0;
    int n = 0;
    int total = 0;
    while (i < g_filePreviewLen) {
        char c = g_filePreview[i++];
        if (c == '\r') {
            continue;
        }
        if (c == '\n' || n >= 74) {
            total++;
            n = 0;
            if (c == '\n') {
                continue;
            }
        }
        n++;
    }
    if (n > 0) {
        total++;
    }
    return total;
}

static void DrawFilesScreen(void)
{
    int row = 0;
    char line[80];
    Panel(MARGIN, 60, WIDTH - 2 * MARGIN, 332, 12, C_PANEL, C_EDGE);
    if (g_filePreviewOpen) {
        struct Rect b = ListButtonRect();
        int hot = (g_hitKind == HIT_LIST);
        DrawText(g_filePreviewName, MARGIN + 20, 74, 2, 2, C_ACCENT);
        Panel(b.x, b.y, b.w, b.h, 8, hot ? C_TILE_HI : C_PANEL_HI, hot ? C_ACCENT : C_EDGE);
        DrawTextCentered("LIST", b.x + b.w / 2, b.y + 9, 2, 3, hot ? C_ACCENT : C_TEXT);
        FillRect(MARGIN + 16, 106, WIDTH - 2 * MARGIN - 32, 1, C_EDGE);
        {
            size_t i = 0;
            int y = 122;
            int n = 0;
            char buf[96];
            while (i < g_filePreviewLen && y < 366) {
                char c = g_filePreview[i++];
                if (c == '\r') {
                    continue;
                }
                if (c == '\n' || n >= 74) {
                    buf[n] = '\0';
                    DrawText(buf, MARGIN + 20, y, 2, 2, g_filePreviewError ? C_WARN : C_TEXT);
                    n = 0;
                    y += 18;
                    if (c == '\n') {
                        continue;
                    }
                }
                if ((unsigned char)c < 32 || (unsigned char)c > 126) {
                    c = '?';
                }
                buf[n++] = c;
            }
            if (n > 0 && y < 366) {
                buf[n] = '\0';
                DrawText(buf, MARGIN + 20, y, 2, 2, C_TEXT);
            }
            if (g_filePreviewLen == 0) {
                DrawText("FILE IS EMPTY", MARGIN + 20, 122, 2, 3, C_MUTED);
            }
        }
        {
            /* the footer carries the line count, so a file that runs past the panel says
             * so instead of drawing a notice over its last visible line */
            int total = FilesPreviewLineCount();
            int fit = (366 - 122) / 18 + 1;
            char note[48];
            if (g_filePreviewLen + 1 >= sizeof(g_filePreview)) {
                snprintf(note, sizeof(note), "PREVIEW CAPPED AT 2KB");
            } else if (total > fit) {
                snprintf(note, sizeof(note), "FIRST %d OF %d LINES", fit, total);
            } else if (total == 1) {
                snprintf(note, sizeof(note), "1 LINE");
            } else {
                snprintf(note, sizeof(note), "%d LINES", total);
            }
            DrawText(note, MARGIN + 20, 372, 2, 2, C_DIM);
        }
        snprintf(line, sizeof(line), "%u BYTES READ ONLY", (unsigned)g_filePreviewLen);
        DrawTextRight(line, WIDTH - MARGIN - 20, 372, 2, 2, C_DIM);
        DrawTextCentered("TEXT PREVIEW - MAXIMUM 2KB", WIDTH / 2, 400, 2, 3, C_DIM);
        return;
    }
    {
        const char *shown = g_dir;
        size_t len = strlen(g_dir);
        while (TextWidth(shown, 2, 2) > 620 && len > 12) {
            shown++;
            len--;
        }
        DrawText(shown, MARGIN + 20, 74, 2, 2, C_ACCENT);
    }
    snprintf(line, sizeof(line), "%d ITEMS", g_fileCount);
    DrawTextRight(line, WIDTH - MARGIN - 20, 74, 2, 2, C_MUTED);
    FillRect(MARGIN + 16, 102, WIDTH - 2 * MARGIN - 32, 1, C_EDGE);
    if (!g_filesAvailable) {
        DrawText("STORAGE FOLDER IS UNAVAILABLE", MARGIN + 20, 122, 2, 3, C_WARN);
        return;
    }
    while (row < g_fileCount) {
        struct Rect r = FileRowRect(row);
        int hot = (g_hitKind == HIT_FILE && g_hitIndex == row);
        if (hot) {
            FillRoundRect(r.x, r.y, r.w, r.h, 6, C_TILE_HI);
        }
        DrawSmallFileIcon(r.x + 10, r.y + 6, g_fileTypes[row], hot ? C_ACCENT : C_TEXT,
                          hot ? C_TILE_HI : C_PANEL);
        snprintf(line, sizeof(line), "%.60s", g_fileNames[row]);
        DrawText(line, r.x + 40, r.y + 9, 2, 2, hot ? C_ACCENT : C_TEXT);
        if (g_fileTypes[row] == 'D') {
            DrawTextRight("DIR", r.x + r.w - 12, r.y + 9, 2, 2, C_MUTED);
        } else if (g_fileTypes[row] == 'F') {
            snprintf(line, sizeof(line), "%u B", g_fileSizes[row]);
            DrawTextRight(line, r.x + r.w - 12, r.y + 9, 2, 2, C_MUTED);
        }
        row++;
    }
    if (row == 0) {
        DrawText("NO FILES YET - THE NOTES APP SAVES HERE", MARGIN + 20, 122, 2, 3, C_MUTED);
    }
    FillRect(MARGIN + 16, 356, WIDTH - 2 * MARGIN - 32, 1, C_EDGE);
    DrawText("TEXT PREVIEW UP TO 2KB", MARGIN + 20, 366, 2, 2, C_DIM);
    DrawTextRight("STORAGE READY", WIDTH - MARGIN - 20, 366, 2, 2, C_ACCENT_D);
    DrawTextCentered("CLICK A FOLDER TO OPEN IT, A FILE TO PREVIEW IT", WIDTH / 2, 400, 2, 3,
                     C_DIM);
}

static const int kCos30[12] = {100, 87, 50, 0, -50, -87, -100, -87, -50, 0, 50, 87};
static const int kSin30[12] = {0, 50, 87, 100, 87, 50, 0, -50, -87, -100, -87, -50};

/* unit vector times 100 for an angle in degrees, interpolated between 30 degree steps */
static void UnitVec(int deg, int *ux, int *uy)
{
    int idx;
    int frac;
    deg = ((deg % 360) + 360) % 360;
    idx = deg / 30;
    frac = deg % 30;
    *ux = (kCos30[idx] * (30 - frac) + kCos30[(idx + 1) % 12] * frac) / 30;
    *uy = (kSin30[idx] * (30 - frac) + kSin30[(idx + 1) % 12] * frac) / 30;
}

static void DrawAnalogClock(int cx, int cy, int radius, const struct tm *lt)
{
    int i;
    int ux;
    int uy;
    int hx;
    int hy;
    int mx;
    int my;
    RingCircle(cx, cy, radius, 2, C_EDGE_HI);
    for (i = 0; i < 12; i++) {
        int len = (i % 3 == 0) ? radius - 16 : radius - 9;
        int size = (i % 3 == 0) ? 4 : 2;
        FillRect(cx + kCos30[i] * len / 100 - size / 2, cy + kSin30[i] * len / 100 - size / 2,
                 size, size, i % 3 == 0 ? C_TEXT : C_DIM);
    }
    UnitVec((lt->tm_hour % 12) * 30 + lt->tm_min / 2 - 90, &ux, &uy);
    hx = cx + (radius - 36) * ux / 100;
    hy = cy + (radius - 36) * uy / 100;
    UnitVec(lt->tm_min * 6 - 90, &ux, &uy);
    mx = cx + (radius - 20) * ux / 100;
    my = cy + (radius - 20) * uy / 100;
    ThickLine(cx, cy, hx, hy, 7, C_TEXT);
    ThickLine(cx, cy, mx, my, 5, C_ACCENT);
    FillCircle(cx, cy, 5, C_ACCENT);
    FillCircle(cx, cy, 2, C_BG);
}

static void DrawClockScreen(void)
{
    time_t utc = RtcNow();
    struct tm lt;
    struct tm gt;
    int off = CAIRO_STD_OFFSET;
    char line[80];
    if (utc == 0) {
        utc = time(NULL);
    }
    CairoNow(utc, &lt, &off);
    if (gmtime_r(&utc, &gt) == NULL) {
        gt = lt;
    }
    Panel(MARGIN, 60, 432, 332, 12, C_PANEL, C_EDGE);
    Panel(468, 60, 468, 332, 12, C_PANEL, C_EDGE);
    DrawText("LOCAL - AFRICA/CAIRO", MARGIN + 20, 74, 2, 2, C_ACCENT);
    DrawAnalogClock(MARGIN + 216, 186, 72, &lt);
    /* the digital seconds under the face are an overlay */
    snprintf(line, sizeof(line), "%s %02d %s %04d", kWday[lt.tm_wday % 7], lt.tm_mday,
             kMon[lt.tm_mon % 12], lt.tm_year + 1900);
    DrawTextCentered(line, MARGIN + 216, 302, 2, 3, C_MUTED);
    snprintf(line, sizeof(line), "UTC+%d %s", off / 3600,
             (off == CAIRO_DST_OFFSET) ? "DST" : "STANDARD");
    DrawTextCentered(line, MARGIN + 216, 326, 2, 3, C_TEXT);
    FillRect(MARGIN + 24, 350, 432 - 48, 1, C_EDGE);
    DrawTextCentered("PL031 RTC DIRECT READ", MARGIN + 216, 360, 2, 2, C_DIM);

    DrawText("UTC", 488, 74, 2, 2, C_ACCENT);
    snprintf(line, sizeof(line), "%02d:%02d", gt.tm_hour, gt.tm_min);
    DrawTextCentered(line, 702, 104, 7, 5, C_TEXT);
    snprintf(line, sizeof(line), "%s %02d %s %04d", kWday[gt.tm_wday % 7], gt.tm_mday,
             kMon[gt.tm_mon % 12], gt.tm_year + 1900);
    DrawTextCentered(line, 702, 168, 2, 3, C_MUTED);
    FillRect(492, 196, 420, 1, C_EDGE);
    DrawText("LOCAL OFFSET", 492, 214, 2, 2, C_MUTED);
    snprintf(line, sizeof(line), "UTC+%d", off / 3600);
    DrawTextRight(line, 908, 214, 2, 2, C_TEXT);
    DrawText("DAYLIGHT SAVING", 492, 244, 2, 2, C_MUTED);
    DrawTextRight((off == CAIRO_DST_OFFSET) ? "ACTIVE" : "NOT ACTIVE", 908, 244, 2, 2, C_TEXT);
    DrawText("TIME SOURCE", 492, 274, 2, 2, C_MUTED);
    DrawTextRight("PL031 + CAIRO RULES", 908, 274, 2, 2, C_TEXT);
    DrawText("EPOCH", 492, 304, 2, 2, C_MUTED);
    snprintf(line, sizeof(line), "%lu", (unsigned long)utc);
    DrawTextRight(line, 908, 304, 2, 2, C_TEXT);
    DrawTextCentered("EGYPT DST RULES IN THE APP", 702, 356, 2, 2, C_DIM);
}

static void DrawSystemScreen(void)
{
    static const char *labels[9] = {
        "OPERATING SYSTEM", "KERNEL", "BOARD", "PROCESSOR", "MEMORY",
        "DISPLAY", "FRAMEBUFFER", "INPUT", "UPTIME"
    };
    char mem[32];
    char up[32];
    const char *values[9];
    int i;

    if (g_memOk) {
        snprintf(mem, sizeof(mem), "%lu FREE OF %lu MB", g_memFreeKb / 1024, g_memTotalKb / 1024);
    } else {
        snprintf(mem, sizeof(mem), "1 GB");
    }
    if (g_uptimeOk && g_uptimeSec < 60) {
        snprintf(up, sizeof(up), "%lu SEC", g_uptimeSec);
    } else if (g_uptimeOk && g_uptimeSec < 3600) {
        snprintf(up, sizeof(up), "%lu MIN", g_uptimeSec / 60);
    } else if (g_uptimeOk) {
        snprintf(up, sizeof(up), "%lu H %02lu MIN", g_uptimeSec / 3600, (g_uptimeSec / 60) % 60);
    } else {
        snprintf(up, sizeof(up), "UNKNOWN");
    }

    values[0] = "OPENHARMONY 5.0.3 SMALL";
    values[1] = "LITEOS-A 3.0";
    values[2] = "QEMU ARM VIRT";
    values[3] = "CORTEX-A7 X 1";
    values[4] = mem;
    values[5] = "960 X 480 X 32";
    values[6] = "DIRECT MMAP /DEV/FB0";
    values[7] = "VIRTIO TABLET + KEYBOARD";
    values[8] = up;

    Panel(MARGIN, 60, WIDTH - 2 * MARGIN, 332, 12, C_PANEL, C_EDGE);
    for (i = 0; i < 9; i++) {
        int y = 82 + i * 34;
        DrawText(labels[i], MARGIN + 24, y, 2, 2, C_MUTED);
        DrawText(values[i], MARGIN + 300, y, 2, 2, i == 0 ? C_ACCENT : C_TEXT);
        if (i < 8) {
            FillRect(MARGIN + 24, y + 22, 600, 1, C_EDGE);
        }
    }
    FillRect(676, 88, 1, 240, C_EDGE);
    DrawAppIcon(4, 736, 92, 104, C_ACCENT_D, C_PANEL);
    DrawTextCentered("CYBERMODE V8", 788, 210, 2, 3, C_TEXT);
    DrawTextCentered("5 APPS - NO COMPOSITOR", 788, 232, 2, 2, C_MUTED);
    DrawTextCentered("BUILT BY GITHUB ACTIONS", 788, 252, 2, 2, C_DIM);
    DrawTextCentered("QEMU VERIFIED BUILD", 788, 272, 2, 2, C_DIM);
    DrawTextCentered("SINGLE PROCESS, DIRECT FRAMEBUFFER, NO WINDOW MANAGER", WIDTH / 2, 400, 2, 2,
                     C_DIM);
}

static void DrawScene(void)
{
    GradientV(0, 0, WIDTH, HEIGHT, C_BG2, C_BG);
    switch (g_screen) {
        case SCREEN_NOTES: DrawNotesScreen(); break;
        case SCREEN_CALC: DrawCalculatorScreen(); break;
        case SCREEN_FILES: DrawFilesScreen(); break;
        case SCREEN_CLOCK: DrawClockScreen(); break;
        case SCREEN_SYSTEM: DrawSystemScreen(); break;
        default: DrawHome(); break;
    }
    DrawStatusBar();
    DrawDock();
}

/* ---------- overlays: the parts that move on their own ---------- */

static void ClockHmText(char *buf, size_t len)
{
    time_t now = RtcNow();
    if (now == 0) {
        now = time(NULL);
    }
    if (now > 1600000000) {
        struct tm lt;
        CairoNow(now, &lt, NULL);
        snprintf(buf, len, "%02d:%02d", lt.tm_hour, lt.tm_min);
        return;
    }
    snprintf(buf, len, "T%05lu", (unsigned long)(now % 100000));
}

static struct Rect HeaderClockRect(void)
{
    struct Rect r;
    r.w = TextWidth("00:00", 3, 4) + 22;
    r.x = WIDTH - MARGIN - r.w;
    r.y = 12;
    r.h = 24;
    return r;
}

static struct Rect ClockDigitalRect(void)
{
    struct Rect r;
    r.w = TextWidth("00:00:00", 4, 4) + 8;
    r.x = MARGIN + 216 - r.w / 2;
    r.y = 266;
    r.h = 32;
    return r;
}

static struct Rect PointerRect(int x, int y)
{
    struct Rect r;
    r.x = x - 1;
    r.y = y - 1;
    r.w = 14;
    r.h = 19;
    return r;
}

static const uint16_t kCursor[17] = {
    0x800, 0xC00, 0xE00, 0xF00, 0xF80, 0xFC0, 0xFE0, 0xFF0, 0xFF8,
    0xFFC, 0xF80, 0xEC0, 0xC60, 0x860, 0x060, 0x060, 0x030
};

static void DrawPointer(int x, int y)
{
    int r;
    int c;
    for (r = 0; r < 17; r++) {
        for (c = 0; c < 12; c++) {
            int set = (kCursor[r] >> (11 - c)) & 1;
            int edge;
            if (!set) {
                continue;
            }
            edge = (c == 0 || !((kCursor[r] >> (12 - c)) & 1)) ||
                   (c == 11 || !((kCursor[r] >> (10 - c)) & 1)) ||
                   r == 0 || !((kCursor[r - 1] >> (11 - c)) & 1) ||
                   r == 16 || !((kCursor[r + 1] >> (11 - c)) & 1);
            FillRect(x + c, y + r, 1, 1, edge ? C_TEXT : C_BG);
        }
    }
}

static void DrawOverlays(void)
{
    char line[32];
    ClockHmText(line, sizeof(line));
    DrawTextRight(line, WIDTH - MARGIN, 13, 3, 4, C_TEXT);
    FillCircle(WIDTH - MARGIN - TextWidth(line, 3, 4) - 14, 22, 3, C_ACCENT);
    if (g_screen == SCREEN_CLOCK) {
        time_t utc = RtcNow();
        struct tm lt;
        if (utc == 0) {
            utc = time(NULL);
        }
        CairoNow(utc, &lt, NULL);
        snprintf(line, sizeof(line), "%02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
        DrawTextCentered(line, MARGIN + 216, 268, 4, 4, C_TEXT);
    }
    DrawPointer(g_ptrX, g_ptrY);
}

/* ---------- damage tracking and publishing ---------- */

#define MAX_DIRTY 4

static struct Rect g_dirty[MAX_DIRTY];
static int g_dirtyCount = 0;
static unsigned long g_statFull = 0;
static unsigned long g_statPartial = 0;
static unsigned long g_statRects = 0;

static void MarkDirtyRect(struct Rect r)
{
    int i;
    if (r.w <= 0 || r.h <= 0) {
        return;
    }
    if (r.x < 0) {
        r.w += r.x;
        r.x = 0;
    }
    if (r.y < 0) {
        r.h += r.y;
        r.y = 0;
    }
    if (r.x + r.w > WIDTH) {
        r.w = WIDTH - r.x;
    }
    if (r.y + r.h > HEIGHT) {
        r.h = HEIGHT - r.y;
    }
    for (i = 0; i < g_dirtyCount; i++) {
        struct Rect *d = &g_dirty[i];
        if (r.x >= d->x && r.y >= d->y && r.x + r.w <= d->x + d->w &&
            r.y + r.h <= d->y + d->h) {
            return; /* already covered */
        }
    }
    if (g_dirtyCount < MAX_DIRTY) {
        g_dirty[g_dirtyCount++] = r;
        return;
    }
    g_fullDirty = 1;
}

static void MarkDirty(int x, int y, int w, int h)
{
    struct Rect r;
    r.x = x;
    r.y = y;
    r.w = w;
    r.h = h;
    MarkDirtyRect(r);
}

/* Copy one finished rectangle from the composed frame to the scanout. This is the
 * only path that writes to visible memory, so the display only ever sees complete
 * rectangles. */
static void FlushRect(int x, int y, int w, int h)
{
    int j;
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (x + w > WIDTH) {
        w = WIDTH - x;
    }
    if (y + h > HEIGHT) {
        h = HEIGHT - y;
    }
    if (w <= 0 || h <= 0) {
        return;
    }
    for (j = 0; j < h; j++) {
        memcpy(g_fb + (size_t)(y + j) * WIDTH + x, g_back + (size_t)(y + j) * WIDTH + x,
               (size_t)w * sizeof(uint32_t));
    }
}

static void RenderFrame(void)
{
    if (g_fullDirty) {
        ClipAll();
        DrawScene();
        DrawOverlays();
        ClipAll();
        FlushRect(0, 0, WIDTH, HEIGHT);
        g_statFull++;
        g_fullDirty = 0;
        g_dirtyCount = 0;
        return;
    }
    if (g_dirtyCount == 0) {
        return;
    }
    {
        int i;
        for (i = 0; i < g_dirtyCount; i++) {
            struct Rect r = g_dirty[i];
            ClipRect(r.x, r.y, r.w, r.h);
            DrawScene();
            DrawOverlays();
            ClipAll();
            FlushRect(r.x, r.y, r.w, r.h);
            g_statRects++;
        }
        g_statPartial++;
        g_dirtyCount = 0;
    }
}

/* ---------- app navigation ---------- */

static void OpenApp(int app)
{
    if (app < 0 || app >= APP_COUNT) {
        return;
    }
    if (app == 4) {
        SysInfoRefresh();
    } else if (app == 0) {
        LoadNotes();
    } else if (app == 2) {
        LoadNotes();
        LoadFiles();
        printf("cybermode: files notes bytes %lu\n", (unsigned long)g_notesLen);
    }
    g_selected = app;
    g_screen = app + 1;
    snprintf(g_status, sizeof(g_status), "OPENED %s", kAppNames[app]);
    g_fullDirty = 1;
    printf("cybermode: open %s\n", kAppNames[app]);
}

static void GoHome(void)
{
    g_screen = SCREEN_HOME;
    snprintf(g_status, sizeof(g_status), "BACK TO DESKTOP");
    g_fullDirty = 1;
    printf("cybermode: back to desktop\n");
}

static void HandleClick(int x, int y)
{
    int kind;
    int index;
    HitTest(x, y);
    kind = g_hitKind;
    index = g_hitIndex;
    switch (kind) {
        case HIT_TILE:
        case HIT_DOCK:
            OpenApp(index);
            break;
        case HIT_BACK:
            GoHome();
            break;
        case HIT_CALC: {
            static const char *keys[4][4] = {
                {"7", "8", "9", "/"}, {"4", "5", "6", "*"},
                {"1", "2", "3", "-"}, {"C", "0", "=", "+"}
            };
            if (index >= 0 && index < 16) {
                CalcInput(keys[index / 4][index % 4][0]);
                g_fullDirty = 1;
            }
            break;
        }
        case HIT_FILE:
            if (index >= 0 && index < g_fileCount) {
                if (g_fileTypes[index] == 'F') {
                    OpenFilePreview(index);
                    g_fullDirty = 1;
                } else {
                    EnterDir(index);
                }
            }
            break;
        case HIT_LIST:
            g_filePreviewOpen = 0;
            g_fullDirty = 1;
            printf("cybermode: files list\n");
            break;
        default:
            break;
    }
}

static void HandleKey(int code)
{
    if (code >= 2 && code < 2 + APP_COUNT && g_screen == SCREEN_HOME) {
        int app = code - 2;
        OpenApp(app);
        printf("cybermode: key opens %s\n", kAppNames[app]);
        return;
    }
    if (code == 1 || code == 158) {
        if (g_screen == SCREEN_FILES && g_filePreviewOpen) {
            g_filePreviewOpen = 0;
            g_fullDirty = 1;
            printf("cybermode: files list\n");
        } else if (g_screen != SCREEN_HOME) {
            GoHome();
        }
        return;
    }
    AppKey(code);
    g_fullDirty = 1;
}

/* ---------- input ---------- */

/* evdev-style record as the HDF input driver emits it on 32-bit: two 32-bit time
 * fields, type, code, value. 16 bytes. */
struct InputEventRec {
    int32_t sec;
    int32_t usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};

#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_ABS 0x03
#define EV_REL 0x02
#define ABS_X 0x00
#define ABS_Y 0x01
#define REL_X 0x00
#define REL_Y 0x01
#define BTN_LEFT 0x110
#define BTN_TOUCH 0x14a
#define ABS_MT_POSITION_X 0x35
#define ABS_MT_POSITION_Y 0x36

static void HandleEvent(uint16_t type, uint16_t code, int32_t value)
{
    g_events++;
    if (type == EV_ABS) {
        if (code == ABS_X || code == ABS_MT_POSITION_X) {
            g_ptrX = (int)((int64_t)value * WIDTH / 32767);
            if (g_ptrX < 0) {
                g_ptrX = 0;
            }
            if (g_ptrX > WIDTH - 1) {
                g_ptrX = WIDTH - 1;
            }
            g_ptrSeen = 1;
        } else if (code == ABS_Y || code == ABS_MT_POSITION_Y) {
            g_ptrY = (int)((int64_t)value * HEIGHT / 32767);
            if (g_ptrY < 0) {
                g_ptrY = 0;
            }
            if (g_ptrY > HEIGHT - 1) {
                g_ptrY = HEIGHT - 1;
            }
            g_ptrSeen = 1;
        }
    } else if (type == EV_REL) {
        if (code == REL_X) {
            g_ptrX += value;
        } else if (code == REL_Y) {
            g_ptrY += value;
        }
        if (g_ptrX < 0) {
            g_ptrX = 0;
        }
        if (g_ptrX > WIDTH - 1) {
            g_ptrX = WIDTH - 1;
        }
        if (g_ptrY < 0) {
            g_ptrY = 0;
        }
        if (g_ptrY > HEIGHT - 1) {
            g_ptrY = HEIGHT - 1;
        }
        g_ptrSeen = 1;
    } else if (type == EV_KEY) {
        if (code == 42 || code == 54) {
            g_shift = (value != 0);
        } else if ((code == BTN_LEFT || code == BTN_TOUCH) && value == 1) {
            g_btnDown = 1;
            g_clickX = g_ptrX;
            g_clickY = g_ptrY;
            g_clicks++;
        } else if ((code == BTN_LEFT || code == BTN_TOUCH) && value == 0) {
            g_btnDown = 0;
        } else if (code < 0x100 && value == 1) {
            g_lastKey = code;
            g_keys++;
        }
    }
}

static void *InputThread(void *arg)
{
    static const char *kPaths[] = {
        "/dev/cyberinput",
        "/dev/hdf/event2", "/dev/hdf/event3", "/dev/hdf/event1", "/dev/hdf/event0",
        "/dev/input/event0", "/dev/input/event1",
    };
    struct InputEventRec evs[16];
    size_t i;

    (void)arg;
    for (i = 0; i < sizeof(kPaths) / sizeof(kPaths[0]); i++) {
        int fd = open(kPaths[i], O_RDONLY);
        if (fd < 0) {
            continue;
        }
        snprintf(g_inputName, sizeof(g_inputName), "%s", kPaths[i] + 5);
        g_inputFd = fd;
        printf("cybermode: input %s opened\n", kPaths[i]);
        for (;;) {
            ssize_t n = read(fd, evs, sizeof(evs));
            if (n <= 0) {
                usleep(10 * 1000);
                continue;
            }
            {
                ssize_t cnt = n / (ssize_t)sizeof(struct InputEventRec);
                ssize_t k;
                for (k = 0; k < cnt; k++) {
                    if (g_events < 40) {
                        printf("cybermode: ev t=%u c=%u v=%d\n", evs[k].type, evs[k].code,
                               evs[k].value);
                    }
                    HandleEvent(evs[k].type, evs[k].code, evs[k].value);
                }
            }
        }
    }
    printf("cybermode: no input device node found\n");
    return NULL;
}

/* ---------- main loop ---------- */

#ifndef CYBERMODE_PREVIEW

int main(void)
{
    int fd = open(FB_PATH, O_RDWR, 0);
    void *map;
    pthread_t th;
    int lastClicks = 0;
    int lastKeys = 0;
    int lastHover = -2;
    int lastBtnDown = 0;
    int prevPtrX;
    int prevPtrY;
    int prevMinute = -1;
    char lastHm[16] = "";
    char lastSec[16] = "";
    unsigned long tick = 0;
    unsigned long lastStatus = 0;

    if (fd < 0) {
        printf("cybermode: open %s failed: %d\n", FB_PATH, errno);
        return 1;
    }
    map = mmap(NULL, FB_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED || map == NULL) {
        printf("cybermode: mmap failed: %d\n", errno);
        close(fd);
        return 1;
    }
    g_fb = (uint32_t *)map;
    printf("cybermode: /dev/fb0 mapped at %p, %dx%d\n", map, WIDTH, HEIGHT);

    RtcOpen();
    LoadNotes();
    SysInfoRefresh();
    pthread_create(&th, NULL, InputThread, NULL);

    prevPtrX = g_ptrX;
    prevPtrY = g_ptrY;
    g_fullDirty = 1;
    RenderFrame();
    printf("cybermode: frame 1 ptr %d,%d ev %d clicks %d keys %d screen %d\n", g_ptrX, g_ptrY,
           g_events, g_clicks, g_keys, g_screen);

    for (;;) {
        int hover;
        char hm[16];
        if (g_clicks != lastClicks) {
            lastClicks = g_clicks;
            HandleClick(g_clickX, g_clickY);
        }
        if (g_btnDown != lastBtnDown) {
            lastBtnDown = g_btnDown;
            g_fullDirty = 1;
        }
        if (g_keys != lastKeys) {
            lastKeys = g_keys;
            HandleKey(g_lastKey);
        }
        HitTest(g_ptrX, g_ptrY);
        hover = (g_hitKind == HIT_NONE) ? -1 : (g_hitKind * 100 + g_hitIndex);
        if (hover != lastHover) {
            lastHover = hover;
            g_fullDirty = 1;
        }
        if (g_ptrX != prevPtrX || g_ptrY != prevPtrY) {
            MarkDirtyRect(PointerRect(prevPtrX, prevPtrY));
            MarkDirtyRect(PointerRect(g_ptrX, g_ptrY));
            prevPtrX = g_ptrX;
            prevPtrY = g_ptrY;
        }
        ClockHmText(hm, sizeof(hm));
        if (strcmp(hm, lastHm) != 0) {
            snprintf(lastHm, sizeof(lastHm), "%s", hm);
            MarkDirtyRect(HeaderClockRect());
        }
        if (g_screen == SCREEN_CLOCK) {
            time_t utc = RtcNow();
            struct tm lt;
            int minute;
            char sec[16];
            if (utc == 0) {
                utc = time(NULL);
            }
            CairoNow(utc, &lt, NULL);
            minute = lt.tm_min;
            if (minute != prevMinute) {
                prevMinute = minute;
                g_fullDirty = 1;
            }
            snprintf(sec, sizeof(sec), "%02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
            if (strcmp(sec, lastSec) != 0) {
                snprintf(lastSec, sizeof(lastSec), "%s", sec);
                MarkDirtyRect(ClockDigitalRect());
            }
        }
        RenderFrame();
        tick++;
        if (tick - lastStatus >= 250) {
            lastStatus = tick;
            printf("cybermode: status full=%lu partial=%lu rects=%lu ptr=%d,%d ev=%d clicks=%d "
                   "keys=%d screen=%d\n",
                   g_statFull, g_statPartial, g_statRects, g_ptrX, g_ptrY, g_events, g_clicks,
                   g_keys, g_screen);
        }
        usleep(20 * 1000);
    }
    return 0;
}

#endif
