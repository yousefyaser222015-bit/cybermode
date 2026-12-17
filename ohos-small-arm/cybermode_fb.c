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
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* LiteOS-A headers do not declare strncasecmp/usleep and net/if.h there
 * leaves struct ifreq incomplete, so provide small POSIX-compatible
 * helpers instead of relying on those declarations. */
static int StrnCaseCmp(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return (int)ca - (int)cb;
        if (ca == '\0') return 0;
    }
    return 0;
}
static void SleepUs(long usec)
{
    struct timespec ts;
    ts.tv_sec = usec / 1000000;
    ts.tv_nsec = (usec % 1000000) * 1000;
    nanosleep(&ts, NULL);
}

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
#define C_BG 0x00191B1Fu
#define C_BG2 0x001E2126u
#define C_PANEL 0x0024272Du
#define C_PANEL_HI 0x002E3238u
#define C_TILE 0x002B2F36u
#define C_TILE_HI 0x003A3F47u
#define C_EDGE 0x003D434Cu
#define C_EDGE_HI 0x00565E69u
/* the accent is a setting, so these two are variables, not constants */
#define C_ACCENT_CYAN 0x004CC2FFu
#define C_ACCENT_CYAN_D 0x002D7DCCu
#define C_ACCENT_AMBER 0x00FFB900u
#define C_ACCENT_AMBER_D 0x00B57F00u
#define C_ACCENT_GREEN 0x006CCB5Fu
#define C_ACCENT_GREEN_D 0x003E8E41u
static uint32_t C_ACCENT = C_ACCENT_CYAN;
static uint32_t C_ACCENT_D = C_ACCENT_CYAN_D;
static uint32_t C_ACCENT_TEXT = 0x007FD4FFu; /* light accent for text on dark */
#define C_TEXT 0x00F5F7FAu
#define C_MUTED 0x00B8C0CCu
#define C_DIM 0x008A94A3u
#define C_WARN 0x00FFB900u
#define C_HOLE 0x00191B1Fu
#define C_SHADOW 0x0005070Au
#define C_TITLE 0x00202329u
#define C_TITLE_HI 0x002C3037u
#define C_DANGER 0x00C42B1Cu
#define C_DANGER_D 0x008E1F14u
#define C_GLASS 0x00262A31u
#define C_GLASS_HI 0x00343A43u
#define C_GLOW 0x001D2B3Au

/* one identity colour per app, used for its icon tile everywhere the app
 * appears (desktop, launcher, taskbar, title bar). Drawn from primitives only,
 * so the desktop still carries no image assets. */
static const uint32_t kAppColor[10] = {0x004CC2FFu, 0x00FF8C42u, 0x00FFD966u, 0x00B4A0FFu,
                                       0x006CCB5Fu, 0x00A6B8CCu, 0x007EE787u, 0x0058A6FFu,
                                       0x00FF7B72u, 0x00F2CC60u};
static const uint32_t kAppColorDark[10] = {0x001E3442u, 0x003A2A1Au, 0x003A3418u, 0x002E2A45u,
                                           0x0022381Fu, 0x002A3138u, 0x001C3325u, 0x001E2E42u,
                                           0x00382A2Au, 0x003A3319u};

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

/* Narrow the clip to the intersection with a rectangle; returns the old clip
 * through the out parameters so the caller can restore it. Window drawing
 * uses this so content can never spill past its own frame onto the desktop
 * or a window underneath. */
static void ClipIntersect(int x, int y, int w, int h, int *ox, int *oy, int *ow, int *oh)
{
    int x0 = x > g_clipX ? x : g_clipX;
    int y0 = y > g_clipY ? y : g_clipY;
    int x1 = x + w < g_clipX + g_clipW ? x + w : g_clipX + g_clipW;
    int y1 = y + h < g_clipY + g_clipH ? y + h : g_clipY + g_clipH;
    *ox = g_clipX;
    *oy = g_clipY;
    *ow = g_clipW;
    *oh = g_clipH;
    g_clipX = x0;
    g_clipY = y0;
    g_clipW = x1 > x0 ? x1 - x0 : 0;
    g_clipH = y1 > y0 ? y1 - y0 : 0;
}

static void ClipRestore(int x, int y, int w, int h)
{
    g_clipX = x;
    g_clipY = y;
    g_clipW = w;
    g_clipH = h;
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
    r = (r * (255 - alpha) + (int)((color >> 16) & 0xFFu) * alpha) / 255;
    g = (g * (255 - alpha) + (int)((color >> 8) & 0xFFu) * alpha) / 255;
    b = (b * (255 - alpha) + (int)(color & 0xFFu) * alpha) / 255;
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

/* Blend a whole rectangle with a colour: the glass material. Panels
 * drawn with this let the wallpaper glow through instead of sitting on it as
 * flat opaque slabs, which is most of the ArkUI-like depth on this desktop. */
static void BlendRect(int x, int y, int w, int h, uint32_t color, int alpha)
{
    int j;
    int i;
    int sr = (int)((color >> 16) & 0xFFu);
    int sg = (int)((color >> 8) & 0xFFu);
    int sb = (int)(color & 0xFFu);
    if (alpha <= 0 || w <= 0 || h <= 0) {
        return;
    }
    if (alpha > 255) {
        alpha = 255;
    }
    for (j = y; j < y + h; j++) {
        uint32_t *row;
        if (j < g_clipY || j >= g_clipY + g_clipH) {
            continue;
        }
        row = g_back + (size_t)j * WIDTH;
        for (i = x; i < x + w; i++) {
            uint32_t dst;
            int r;
            int g;
            int b;
            if (i < g_clipX || i >= g_clipX + g_clipW) {
                continue;
            }
            dst = row[i];
            r = (int)(dst & 0xFFu);
            g = (int)((dst >> 8) & 0xFFu);
            b = (int)((dst >> 16) & 0xFFu);
            r = (r * (255 - alpha) + sr * alpha) / 255;
            g = (g * (255 - alpha) + sg * alpha) / 255;
            b = (b * (255 - alpha) + sb * alpha) / 255;
            row[i] = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16);
        }
    }
}

static void BlendRoundRect(int x, int y, int w, int h, int r, uint32_t color, int alpha);

static void GlassPanel(int x, int y, int w, int h, int r, uint32_t tint, int alpha,
                       uint32_t edge)
{
    FillRoundRect(x, y, w, h, r, edge);
    BlendRoundRect(x + 1, y + 1, w - 2, h - 2, r > 0 ? r - 1 : 0, tint, alpha);
    FillRect(x + r, y + 1, w - 2 * r, 1, C_EDGE_HI);
}

/* BlendSpan/BlendRoundRect: the glass and shadow material. Blending only
 * inside the rounded shape matters: a square blend over a rounded panel
 * darkens the four corners outside the curve, which read as black pixel
 * gaps around every panel in V12. */
static void BlendSpan(int y, int x0, int x1, uint32_t color, int alpha)
{
    uint32_t *row;
    int sr = (int)((color >> 16) & 0xFFu);
    int sg = (int)((color >> 8) & 0xFFu);
    int sb = (int)(color & 0xFFu);
    int i;
    if (y < g_clipY || y >= g_clipY + g_clipH || alpha <= 0) {
        return;
    }
    if (x0 < g_clipX) {
        x0 = g_clipX;
    }
    if (x1 > g_clipX + g_clipW - 1) {
        x1 = g_clipX + g_clipW - 1;
    }
    row = g_back + (size_t)y * WIDTH;
    for (i = x0; i <= x1; i++) {
        uint32_t dst = row[i];
        int r = (int)(dst & 0xFFu);
        int g = (int)((dst >> 8) & 0xFFu);
        int b = (int)((dst >> 16) & 0xFFu);
        r = (r * (255 - alpha) + sr * alpha) / 255;
        g = (g * (255 - alpha) + sg * alpha) / 255;
        b = (b * (255 - alpha) + sb * alpha) / 255;
        row[i] = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16);
    }
}

static void BlendRoundRect(int x, int y, int w, int h, int r, uint32_t color, int alpha)
{
    int i;
    if (w <= 0 || h <= 0 || alpha <= 0) {
        return;
    }
    if (r > w / 2) {
        r = w / 2;
    }
    if (r > h / 2) {
        r = h / 2;
    }
    if (r <= 0) {
        BlendRect(x, y, w, h, color, alpha);
        return;
    }
    for (i = r; i < h - r; i++) {
        BlendSpan(y + i, x, x + w - 1, color, alpha);
    }
    for (i = 0; i < r; i++) {
        int inset = ArcHalfInset(r, i);
        int k = inset >> 1;
        int half = inset & 1;
        int x0 = x + k + half;
        int x1 = x + w - 1 - k - half;
        BlendSpan(y + i, x0, x1, color, alpha);
        BlendSpan(y + h - 1 - i, x0, x1, color, alpha);
        if (half) {
            BlendPixel(x + k, y + i, color, alpha / 2);
            BlendPixel(x + w - 1 - k, y + i, color, alpha / 2);
            BlendPixel(x + k, y + h - 1 - i, color, alpha / 2);
            BlendPixel(x + w - 1 - k, y + h - 1 - i, color, alpha / 2);
        }
    }
}

/* Soft drop shadow: two translucent rounded layers instead of the solid
 * near-black offset rectangle V12 used, which left a hard black slab
 * visible at the bottom and right of every panel and window. */
static void Shadow(int x, int y, int w, int h, int r)
{
    BlendRoundRect(x + 3, y + 5, w, h, r, 0x00020810u, 110);
    BlendRoundRect(x + 1, y + 2, w, h, r, 0x00020810u, 70);
}

/* Vertical gradient clipped to a rounded top edge, for title bars: a square
 * gradient over a rounded frame paints dark square corners outside the
 * curve. Rows below the corner radius span the full width. */
static void GradientRoundTop(int x, int y, int w, int h, int r, uint32_t top, uint32_t bot)
{
    int j;
    int tr = (int)((top >> 16) & 0xFFu);
    int tg = (int)((top >> 8) & 0xFFu);
    int tb = (int)(top & 0xFFu);
    int br = (int)((bot >> 16) & 0xFFu);
    int bg = (int)((bot >> 8) & 0xFFu);
    int bb = (int)(bot & 0xFFu);
    for (j = 0; j < h; j++) {
        int rr = tr + (br - tr) * j / (h > 1 ? h - 1 : 1);
        int gg = tg + (bg - tg) * j / (h > 1 ? h - 1 : 1);
        int bb2 = tb + (bb - tb) * j / (h > 1 ? h - 1 : 1);
        int inset = 0;
        if (j < r) {
            inset = (ArcHalfInset(r, j) + 1) >> 1;
        }
        Span(y + j, x + inset, x + w - 1 - inset,
             (uint32_t)rr | ((uint32_t)gg << 8) | ((uint32_t)bb2 << 16));
    }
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

/* sine of an angle in whole degrees, scaled by 1024 (Bhaskara I approximation).
 * The clock face only needs a few degrees of resolution and this keeps the app free of
 * a libm dependency. */
static int SinDeg(int deg)
{
    int a = ((deg % 360) + 360) % 360;
    int sign = 1;
    int x;
    int num;
    int den;
    if (a > 180) {
        a -= 180;
        sign = -1;
    }
    if (a > 90) {
        a = 180 - a;
    }
    x = a;
    num = 4 * x * (180 - x);
    den = 40500 - x * (180 - x);
    if (den == 0) {
        return 0;
    }
    return sign * (num * 1024) / den;
}

static int CosDeg(int deg)
{
    return SinDeg(deg + 90);
}

/* vertical gradient, top colour at y, bottom colour at y+h-1 */
static void GradientV(int x, int y, int w, int h, uint32_t top, uint32_t bot)
{
    int j;
    int tr = (int)((top >> 16) & 0xFFu);
    int tg = (int)((top >> 8) & 0xFFu);
    int tb = (int)(top & 0xFFu);
    int br = (int)((bot >> 16) & 0xFFu);
    int bg = (int)((bot >> 8) & 0xFFu);
    int bb = (int)(bot & 0xFFu);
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
/* key queue: fast typing used to lose keys because only the last code was
 * kept between 20 ms loop ticks. Repeat events (value 2) queue too, so
 * holding Backspace keeps deleting. */
#define KEY_QUEUE_SIZE 32
static volatile int g_keyQueue[KEY_QUEUE_SIZE];
static volatile int g_keyHead = 0;
static volatile int g_keyTail = 0;
static volatile int g_wheel = 0;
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
static int g_ctrl = 0;
static int g_alt = 0;
static char g_fileNames[32][56];
static char g_fileTypes[32];
static int g_fileCount = 0;
static int g_fileScroll = 0;
static int g_previewScroll = 0;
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
#define SCREEN_SETTINGS 6
#define SCREEN_TERMINAL 7
#define SCREEN_BROWSER 8
#define SCREEN_CALENDAR 9
#define SCREEN_TASKS 10

#define APP_COUNT 10
#define SHORTCUT_COUNT 6

static int g_screen = SCREEN_HOME;
static int g_focus = -1; /* focused app index, -1 for the desktop */
static int g_drawApp = -1; /* app currently being drawn, for hover states */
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
#define HIT_CLOSE 8
#define HIT_START 9
#define HIT_MENU_ITEM 10
#define HIT_TASKBAR_APP 11
#define HIT_TITLE 12
#define HIT_SETTING 13
#define HIT_SURPRISE 14
#define HIT_MINIMIZE 15
#define HIT_MAXIMIZE 16
#define HIT_EXIT 17
#define HIT_RESIZE 18
#define HIT_WINDOW 19 /* window body: focus only */
#define HIT_HAP 20
#define HIT_BROWSER 21
#define HIT_TASK 22
#define HIT_CAL 23
#define HIT_TAB 24

static int g_hitKind = HIT_NONE;
static int g_hitIndex = -1;
static int g_hitApp = -1; /* window the hit belongs to */
static void LoadGeometry(int app);
static void SaveGeometry(int app);
static void FocusApp(int app);
static void Notify(const char *text);
static int AppMatchesSearch(int app);

/* last thing the desktop did, shown in the dock */
static char g_status[40] = "ready";

/* set whenever the whole frame has to be composed again */
static int g_fullDirty = 1;

/* the start menu is a popup over the desktop */
static int g_menuOpen = 0;

/* a small celebration card hidden behind the desktop V14 badge */
static int g_surpriseOpen = 0;

/* the window can be dragged by its title bar; this is where it sits now */
#define WIN_HOME_X 80
#define WIN_HOME_Y 56
static int g_winX = WIN_HOME_X;
static int g_winY = WIN_HOME_Y;
static int g_winW = 800;
static int g_winH = 320;
static int g_winMax = 0;

/* window manager state: every app can be running, minimised to the dock,
 * maximised, and switched to without losing its place or its content. One
 * window is visible at a time (there is still no compositor), but the dock
 * shows all six apps with running indicators, clicking a running app
 * restores it, and clicking the active app minimises it. */
static int g_running[APP_COUNT] = {0,0,0,0,0,0,0,0,0,0};
static int g_minimized[APP_COUNT] = {0,0,0,0,0,0,0,0,0,0};
static int g_appX[APP_COUNT] = {80,196,116,140,104,92,72,88,150,120};
static int g_appY[APP_COUNT] = {56,68,76,62,84,70,60,66,72,64};
static int g_appW[APP_COUNT] = {800,620,800,780,800,800,820,840,700,760};
static int g_appH[APP_COUNT] = {320,320,320,320,320,320,330,340,330,320};
/* smallest size each app's fixed layout survives; resize stops here */
static const int kAppHomeX[APP_COUNT] = {80,196,116,140,104,92,72,88,150,120};
static const int kAppHomeY[APP_COUNT] = {56,68,76,62,84,70,60,66,72,64};
static const int kAppHomeW[APP_COUNT] = {800,620,800,780,800,800,820,840,700,760};
static const int kAppMinW[APP_COUNT] = {760,520,760,740,780,760,700,720,640,680};
static const int kAppMinH[APP_COUNT] = {300,300,300,300,300,300,300,300,300,300};
static int g_appMax[APP_COUNT] = {0,0,0,0,0,0,0,0,0,0};
/* normal (unmaximised) geometry, kept apart so maximising can store the
 * full-desktop geometry in g_appX/Y/W/H without losing the restore size */
static int g_appNormX[APP_COUNT] = {80,196,116,140,104,92,72,88,150,120};
static int g_appNormY[APP_COUNT] = {56,68,76,62,84,70,60,66,72,64};
static int g_appNormW[APP_COUNT] = {800,620,800,780,800,800,820,840,700,760};
static int g_appNormH[APP_COUNT] = {320,320,320,320,320,320,330,340,330,320};

/* V14 multitasking: every running, non-minimised app has a real window on
 * the desktop at the same time. g_z lists the visible windows bottom to
 * top; the top one holds the focus (g_focus, mirrored into g_screen for the
 * status bar and keyboard routing). DrawScene paints the desktop, then the
 * windows in z order into the off-screen frame, so an upper window always
 * covers what is below it and dragging it repaints the exposed strip from
 * the composed scene -- no black gaps, no flicker. */
static int g_z[APP_COUNT] = {0,0,0,0,0,0,0,0,0,0};
static int g_zCount = 0;
static int g_animApp = -1;

/* short slide-in transition, counted down by the main loop (8 x 20 ms) */
static int g_anim = 0;
static int g_dragActive = 0;
static int g_dragApp = -1;
static int g_dragDX = 0;
static int g_dragDY = 0;
static int g_resizeActive = 0;
static int g_resizeApp = -1;

/* toast notification: one line, shown briefly, then damaged away once */
static char g_toast[56] = "";
static int g_toastTicks = 0;

/* START search query, typed while the launcher is open */
static char g_search[24] = "";
static int g_searchLen = 0;

/* task switcher overlay (F3 / Ctrl+Tab): index into g_z */
static int g_switcher = 0;
static int g_switchSel = -1;

/* settings the app actually honours, loaded from /storage/data/settings.txt */
#define ACCENT_CYAN 0
#define ACCENT_AMBER 1
#define ACCENT_GREEN 2
static int g_accentSel = ACCENT_CYAN;
static int g_clock24 = 1;
static int g_showCards = 1;
static int g_wifiPref = 0;
static int g_btPref = 0;
static int g_settingsTab = 0; /* 0 general, 1 connectivity */
static int g_netIfaces = -1;  /* -1 not probed, else interface count */
static int g_wifiHw = 0;
static int g_btHw = 0;

/* live system facts for the System page, read from /proc when the page is opened */
static unsigned long g_memTotalKb;
static unsigned long g_memFreeKb;
static unsigned long g_uptimeSec;
static int g_memOk;
static int g_uptimeOk;

static void SysInfoRefreshInner(int logIt)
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
    if (logIt) {
        printf("cybermode: sysinfo mem %d %lu/%lu kB uptime %d %lu s\n", g_memOk,
               g_memFreeKb, g_memTotalKb, g_uptimeOk, g_uptimeSec);
    }
}

static void SysInfoRefresh(void)
{
    SysInfoRefreshInner(1);
}

struct Glyph {
    char c;
    uint8_t rows[8];
};

static const struct Glyph kGlyphs[] = {
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11, 0x00}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E, 0x00}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E, 0x00}},
    {'D', {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E, 0x00}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F, 0x00}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10, 0x00}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F, 0x00}},
    {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11, 0x00}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E, 0x00}},
    {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C, 0x00}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11, 0x00}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F, 0x00}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11, 0x00}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11, 0x00}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E, 0x00}},
    {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10, 0x00}},
    {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D, 0x00}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11, 0x00}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E, 0x00}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x00}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E, 0x00}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x0A, 0x0A, 0x04, 0x00}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11, 0x00}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11, 0x00}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04, 0x00}},
    {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F, 0x00}},
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E, 0x00}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E, 0x00}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F, 0x00}},
    {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E, 0x00}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02, 0x00}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E, 0x00}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E, 0x00}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08, 0x00}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E, 0x00}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C, 0x00}},
    {' ', {0, 0, 0, 0, 0, 0, 0, 0}},
    {'-', {0, 0, 0, 0x1F, 0, 0, 0}},
    {'.', {0, 0, 0, 0, 0, 0x0C, 0x0C}},
    {':', {0, 0x0C, 0x0C, 0, 0x0C, 0x0C, 0}},
    {'/', {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10, 0x00}},
    {'<', {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02, 0x00}},
    {'>', {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08, 0x00}},
    {'#', {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A, 0x00}},
    {'+', {0, 0x04, 0x04, 0x1F, 0x04, 0x04, 0}},
    {'*', {0, 0x15, 0x0E, 0x1F, 0x0E, 0x15, 0}},
    {'=', {0, 0, 0x1F, 0, 0x1F, 0, 0}},
    {'_', {0, 0, 0, 0, 0, 0, 0x1F}},
    {'?', {0x0E, 0x11, 0x01, 0x02, 0x04, 0, 0x04}},
    {'!', {0x04, 0x04, 0x04, 0x04, 0x04, 0, 0x04}},
    {'a', {0, 0, 0x0E, 0x01, 0x0F, 0x11, 0x0F}},
    {'b', {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x1E, 0x00}},
    {'c', {0, 0, 0x0E, 0x11, 0x10, 0x11, 0x0E}},
    {'d', {0x01, 0x01, 0x0D, 0x13, 0x11, 0x11, 0x0F, 0x00}},
    {'e', {0, 0, 0x0E, 0x11, 0x1F, 0x10, 0x0E}},
    {'f', {0x06, 0x08, 0x1E, 0x08, 0x08, 0x08, 0x08, 0x00}},
    {'g', {0, 0, 0x0F, 0x11, 0x0F, 0x01, 0x0E, 0x0E}},
    {'h', {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x11, 0x00}},
    {'i', {0x04, 0, 0x0C, 0x04, 0x04, 0x04, 0x0E}},
    {'j', {0x02, 0, 0x06, 0x02, 0x02, 0x02, 0x12, 0x0C}},
    {'k', {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12, 0x00}},
    {'l', {0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E, 0x00}},
    {'m', {0, 0, 0x1A, 0x15, 0x15, 0x15, 0x15}},
    {'n', {0, 0, 0x16, 0x19, 0x11, 0x11, 0x11}},
    {'o', {0, 0, 0x0E, 0x11, 0x11, 0x11, 0x0E}},
    {'p', {0, 0, 0x1E, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'q', {0, 0, 0x0D, 0x13, 0x0F, 0x01, 0x01, 0x01}},
    {'r', {0, 0, 0x16, 0x19, 0x10, 0x10, 0x10}},
    {'s', {0, 0, 0x0F, 0x10, 0x0E, 0x01, 0x1E}},
    {'t', {0x08, 0x08, 0x1E, 0x08, 0x08, 0x09, 0x06, 0x00}},
    {'u', {0, 0, 0x11, 0x11, 0x11, 0x13, 0x0D}},
    {'v', {0, 0, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'w', {0, 0, 0x11, 0x15, 0x15, 0x15, 0x0A}},
    {'x', {0, 0, 0x11, 0x0A, 0x04, 0x0A, 0x11}},
    {'y', {0, 0, 0x11, 0x11, 0x0F, 0x01, 0x0E, 0x0E}},
    {'z', {0, 0, 0x1F, 0x02, 0x04, 0x08, 0x1F}},
    {',', {0, 0, 0, 0, 0, 0x0C, 0x04}},
    {';', {0, 0x0C, 0x0C, 0, 0x0C, 0x0C, 0x04}},
    {'(', {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02, 0x00}},
    {')', {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08, 0x00}},
    {'%', {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03, 0x00}},
    {'@', {0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E, 0x00}},
    {'$', {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04, 0x00}},
    {'&', {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D, 0x00}},
    {'\\', {0x10, 0x08, 0x08, 0x04, 0x02, 0x02, 0x01, 0x00}},
    {'|', {0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x00}},
    {'~', {0x00, 0x00, 0x08, 0x15, 0x02, 0x00, 0x00, 0x00}},
    {'`', {0x08, 0x04, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'^', {0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'[', {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E, 0x00}},
    {']', {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E, 0x00}},
    {'{', {0x02, 0x04, 0x04, 0x18, 0x04, 0x04, 0x02, 0x00}},
    {'}', {0x08, 0x04, 0x04, 0x03, 0x04, 0x04, 0x08, 0x00}},
    {'\'', {0x04, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'"', {0x0A, 0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00}},
};

static const uint8_t *Glyph(char c)
{
    size_t i;
    for (i = 0; i < sizeof(kGlyphs) / sizeof(kGlyphs[0]); i++) {
        if (kGlyphs[i].c == c) {
            return kGlyphs[i].rows;
        }
    }
    return Glyph('?');
}

/* V14 type system: one advance per size (gap == scale), one baseline
 * (row 6 of 8, descenders in row 7), sizes 2/3/4/6 only. The old free
 * gap argument is kept for call-site compatibility and ignored, so every
 * label on screen shares the same rhythm and baseline. */
static int TextWidth(const char *s, int scale, int gap)
{
    int n = 0;
    (void)gap;
    while (s[n] != '\0') {
        n++;
    }
    return n > 0 ? n * 6 * scale - scale : 0;
}
static int TextHeight(int scale)
{
    return 8 * scale;
}

/* One glyph row drawn as runs of set pixels: a handful of spans instead of one
 * fill per pixel, which matters on a single-core cortex-a7 under TCG. */
static void DrawText(const char *s, int x, int y, int scale, int gap, uint32_t color)
{
    uint32_t px = Swap(color);
    int cx = x;
    const char *p;
    gap = scale; /* uniform advance, see TextWidth */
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
        for (r = 0; r < 8; r++) {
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

/* Draw with the baseline (bottom of row 6) on `baseline`: every label that
 * shares a baseline value sits on exactly the same line. */
static void DrawTextBaseline(const char *s, int x, int baseline, int scale, uint32_t color)
{
    DrawText(s, x, baseline - 7 * scale, scale, scale, color);
}

/* Vertically centred in a rect, horizontally per align (-1 left, 0 centre,
 * 1 right): buttons and rows all centre text the same way. */
static void DrawTextInRect(const char *s, struct Rect r, int align, int scale, uint32_t color)
{
    int y = r.y + (r.h - TextHeight(scale)) / 2;
    if (align < 0) {
        DrawText(s, r.x + 10, y, scale, scale, color);
    } else if (align > 0) {
        DrawTextRight(s, r.x + r.w - 10, y, scale, scale, color);
    } else {
        DrawTextCentered(s, r.x + r.w / 2, y, scale, scale, color);
    }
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

/* sliders: three tracks with a knob each, the settings glyph */
static void IconSettings(int x, int y, int s, uint32_t ink, uint32_t hole)
{
    static const int knob[3] = {62, 34, 52};
    int i;
    for (i = 0; i < 3; i++) {
        int cy = y + U(24 + i * 26, s);
        int kx = x + U(knob[i], s);
        int r = U(11, s);
        FillRoundRect(x + U(12, s), cy - U(4, s), U(76, s), U(8, s), U(4, s), ink);
        FillCircle(kx, cy, r > 2 ? r : 2, ink);
        FillCircle(kx, cy, r > 5 ? r - U(5, s) : 1, hole);
    }
}

static void IconTerminal(int x, int y, int s, uint32_t ink, uint32_t hole)
{
    FillRoundRect(x + U(8, s), y + U(12, s), U(84, s), U(76, s), U(8, s), ink);
    ThickLine(x + U(24, s), y + U(34, s), x + U(42, s), y + U(50, s), U(9, s), hole);
    ThickLine(x + U(42, s), y + U(50, s), x + U(24, s), y + U(66, s), U(9, s), hole);
    FillRect(x + U(50, s), y + U(62, s), U(26, s), U(8, s), hole);
}
static void IconBrowser(int x, int y, int s, uint32_t ink, uint32_t hole)
{
    int cx = x + s / 2;
    int cy = y + s / 2;
    RingCircle(cx, cy, U(44, s), U(9, s), ink);
    ThickLine(cx - U(44, s), cy, cx + U(44, s), cy, U(7, s), ink);
    ThickLine(cx, cy - U(44, s), cx, cy + U(44, s), U(7, s), ink);
    (void)hole;
}
static void IconCalendar(int x, int y, int s, uint32_t ink, uint32_t hole)
{
    int row, col;
    FillRoundRect(x + U(10, s), y + U(14, s), U(80, s), U(74, s), U(8, s), ink);
    FillRect(x + U(10, s), y + U(14, s), U(80, s), U(18, s), hole);
    for (row = 0; row < 3; row++)
        for (col = 0; col < 4; col++)
            FillRoundRect(x + U(20 + col * 17, s), y + U(42 + row * 15, s), U(10, s), U(8, s), U(2, s), hole);
}
static void IconTasks(int x, int y, int s, uint32_t ink, uint32_t hole)
{
    int i;
    for (i = 0; i < 3; i++) {
        int cy = y + U(26 + i * 24, s);
        RingCircle(x + U(24, s), cy, U(10, s), U(7, s), ink);
        FillRect(x + U(44, s), cy - U(4, s), U(42, s), U(8, s), ink);
    }
    ThickLine(x + U(18, s), y + U(26, s), x + U(23, s), y + U(31, s), U(7, s), hole);
    ThickLine(x + U(23, s), y + U(31, s), x + U(31, s), y + U(20, s), U(7, s), hole);
}
static void DrawAppIcon(int app, int x, int y, int s, uint32_t ink, uint32_t hole)
{
    switch (app) {
        case 0: IconNotes(x, y, s, ink, hole); break;
        case 1: IconCalc(x, y, s, ink, hole); break;
        case 2: IconFiles(x, y, s, ink, hole); break;
        case 3: IconClock(x, y, s, ink, hole); break;
        case 4: IconSystem(x, y, s, ink, hole); break;
        case 5: IconSettings(x, y, s, ink, hole); break;
        case 6: IconTerminal(x, y, s, ink, hole); break;
        case 7: IconBrowser(x, y, s, ink, hole); break;
        case 8: IconCalendar(x, y, s, ink, hole); break;
        case 9: IconTasks(x, y, s, ink, hole); break;
        default: break;
    }
}

/* The app icon on its own coloured tile: the same badge on the desktop, in the
 * launcher, on the taskbar chip and in the window title bar, so an app keeps one
 * identity wherever it is. `hot` is hover, `pressed` the button held down. */
static void DrawAppIconTile(int app, int x, int y, int s, int hot, int pressed)
{
    uint32_t color;
    uint32_t dark;
    int inset;
    int off = pressed ? 1 : 0;
    if (app < 0 || app >= APP_COUNT) {
        return;
    }
    color = kAppColor[app];
    dark = kAppColorDark[app];
    inset = s / 7;
    if (inset < 3) {
        inset = 3;
    }
    if (s >= 32 && !pressed) {
        Shadow(x, y, s, s, s / 4);
    }
    Panel(x + off, y + off, s, s, s / 4, dark, hot ? C_TEXT : color);
    FillRect(x + off + s / 4, y + off + 2, s - s / 2, 1, hot ? C_TEXT : color);
    DrawAppIcon(app, x + off + inset, y + off + inset, s - 2 * inset,
                hot ? C_TEXT : color, dark);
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

static const char *kWday[7] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
static const char *kMon[12] = {"jan", "feb", "mar", "apr", "may", "jun",
                               "jul", "aug", "sep", "oct", "nov", "dec"};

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
/* ---------- settings: accent, clock format, desktop cards ---------- */

#ifndef SETTINGS_PATH
#define SETTINGS_PATH STORAGE_DIR "/settings.txt"
#endif

static const char *AccentName(int sel)
{
    return sel == ACCENT_AMBER ? "amber" : (sel == ACCENT_GREEN ? "green" : "cyan");
}

static void ApplyAccent(int sel)
{
    if (sel == ACCENT_AMBER) {
        C_ACCENT = C_ACCENT_AMBER;
        C_ACCENT_D = C_ACCENT_AMBER_D;
        C_ACCENT_TEXT = 0x00FFD166u;
    } else if (sel == ACCENT_GREEN) {
        C_ACCENT = C_ACCENT_GREEN;
        C_ACCENT_D = C_ACCENT_GREEN_D;
        C_ACCENT_TEXT = 0x009BE38Fu;
    } else {
        C_ACCENT = C_ACCENT_CYAN;
        C_ACCENT_D = C_ACCENT_CYAN_D;
        C_ACCENT_TEXT = 0x007FD4FFu;
    }
    g_accentSel = sel;
}

/* Connectivity probe: report only what the running image actually exposes.
 * The QEMU command attaches no NIC or radio, so the honest result today is
 * not-detected; if a future image adds virtio-net or a controller, the
 * interface names appear here and the settings page reflects them. */
static void ProbeConnectivity(void)
{
    DIR *d;
    struct dirent *e;
    g_netIfaces = 0;
    g_wifiHw = 0;
    g_btHw = 0;
    d = opendir("/sys/class/net");
    if (d != NULL) {
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            g_netIfaces++;
            if (strstr(e->d_name, "wlan") != NULL || strstr(e->d_name, "wifi") != NULL) {
                g_wifiHw = 1;
            }
        }
        closedir(d);
    } else {
        FILE *f = fopen("/proc/net/dev", "r");
        if (f != NULL) {
            char line[160];
            while (fgets(line, sizeof(line), f) != NULL) {
                char *colon = strchr(line, ':');
                if (colon != NULL) {
                    g_netIfaces++;
                    if (strstr(line, "wlan") != NULL) g_wifiHw = 1;
                }
            }
            fclose(f);
            if (g_netIfaces > 2) g_netIfaces -= 2; /* header lines have no colon; guard */
        }
    }
    d = opendir("/sys/class/bluetooth");
    if (d != NULL) {
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] != '.') g_btHw = 1;
        }
        closedir(d);
    }
    printf("cybermode: probe wifi=%s bluetooth=%s network-ifaces=%d\n",
           g_wifiHw ? "detected" : "not-detected",
           g_btHw ? "detected" : "not-detected", g_netIfaces);
}

static void LoadSettings(void)
{
    char line[128];
    FILE *f;
    int accent = ACCENT_CYAN;
    int clock24 = 1;
    int cards = 1;
    int wifi = 0;
    int bt = 0;

    f = fopen(SETTINGS_PATH, "r");
    if (f != NULL) {
        while (fgets(line, sizeof(line), f) != NULL) {
            if (strncmp(line, "accent=", 7) == 0) {
                if (strncmp(line + 7, "amber", 5) == 0) {
                    accent = ACCENT_AMBER;
                } else if (strncmp(line + 7, "green", 5) == 0) {
                    accent = ACCENT_GREEN;
                } else {
                    accent = ACCENT_CYAN;
                }
            } else if (strncmp(line, "clock24=", 8) == 0) {
                clock24 = (line[8] == '1');
            } else if (strncmp(line, "cards=", 6) == 0) {
                cards = (line[6] == '1');
            } else if (strncmp(line, "wifi=", 5) == 0) {
                wifi = (line[5] == '1');
            } else if (strncmp(line, "bluetooth=", 10) == 0) {
                bt = (line[10] == '1');
            }
        }
        fclose(f);
    }
    ApplyAccent(accent);
    g_clock24 = clock24;
    g_showCards = cards;
    g_wifiPref = wifi;
    g_btPref = bt;
    printf("cybermode: settings loaded accent=%s clock24=%d cards=%d wifi_pref=%d bluetooth_pref=%d\n",
           AccentName(g_accentSel), g_clock24, g_showCards, g_wifiPref, g_btPref);
}

static void SaveSettings(void)
{
    FILE *f = fopen(SETTINGS_PATH, "w");
    char want[256];
    char back[256];
    size_t got = 0;
    if (f == NULL) {
        printf("cybermode: cannot save %s: %d\n", SETTINGS_PATH, errno);
        return;
    }
    snprintf(want, sizeof(want),
             "accent=%s\nclock24=%d\ncards=%d\nwifi=%d\nbluetooth=%d\n",
             AccentName(g_accentSel), g_clock24, g_showCards, g_wifiPref, g_btPref);
    (void)fwrite(want, 1, strlen(want), f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    printf("cybermode: settings saved accent=%s clock24=%d cards=%d wifi_pref=%d bluetooth_pref=%d\n",
           AccentName(g_accentSel), g_clock24, g_showCards, g_wifiPref, g_btPref);

    /* read it back with a fresh open, so the log shows what the file really holds */
    f = fopen(SETTINGS_PATH, "r");
    if (f != NULL) {
        got = fread(back, 1, sizeof(back) - 1, f);
        fclose(f);
    }
    back[got] = '\0';
    {
        char *nl;
        while ((nl = strchr(back, '\n')) != NULL) {
            *nl = ' ';
        }
    }
    printf("cybermode: settings readback %s\n", back);
}

static void SetSetting(int index)
{
    if (index >= 0 && index <= 2) {
        ApplyAccent(index);
        printf("cybermode: setting accent %s\n", AccentName(index));
    } else if (index == 3 || index == 4) {
        g_clock24 = (index == 3);
        printf("cybermode: setting clock %d\n", g_clock24 ? 24 : 12);
    } else if (index == 5 || index == 6) {
        g_showCards = (index == 5);
        printf("cybermode: setting cards %s\n", g_showCards ? "shown" : "hidden");
    } else if (index == 7 || index == 8) {
        g_wifiPref = (index == 8);
        printf("cybermode: setting wifi-pref %s radio=%s\n", g_wifiPref ? "on" : "off",
               g_wifiHw ? "detected" : "not-detected");
    } else if (index == 9 || index == 10) {
        g_btPref = (index == 10);
        printf("cybermode: setting bluetooth-pref %s controller=%s\n",
               g_btPref ? "on" : "off", g_btHw ? "detected" : "not-detected");
    } else if (index == 11) {
        ProbeConnectivity();
        printf("cybermode: connectivity rescan wifi=%s bluetooth=%s ifaces=%d\n",
               g_wifiHw ? "detected" : "not-detected",
               g_btHw ? "detected" : "not-detected", g_netIfaces);
    } else {
        return;
    }
    SaveSettings();
    g_fullDirty = 1;
}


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
    snprintf(g_status, sizeof(g_status), "notes saved %u bytes", (unsigned)g_notesLen);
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

static void CalcDot(void)
{
    size_t n;
    if (g_calcNewEntry || strcmp(g_calcDisplay, "ERROR") == 0) {
        snprintf(g_calcDisplay, sizeof(g_calcDisplay), "0.");
        g_calcNewEntry = 0;
        return;
    }
    if (strchr(g_calcDisplay, '.') != NULL) {
        return;
    }
    n = strlen(g_calcDisplay);
    if (n < sizeof(g_calcDisplay) - 2) {
        g_calcDisplay[n] = '.';
        g_calcDisplay[n + 1] = '\0';
    }
}

static void CalcBackspace(void)
{
    size_t n = strlen(g_calcDisplay);
    if (g_calcNewEntry || n == 0 || strcmp(g_calcDisplay, "ERROR") == 0) {
        return;
    }
    if (n == 1 || (n == 2 && g_calcDisplay[0] == '-')) {
        snprintf(g_calcDisplay, sizeof(g_calcDisplay), "0");
        g_calcNewEntry = 1;
        return;
    }
    g_calcDisplay[n - 1] = '\0';
}

static void CalcInputInner(char c)
{
    if (c >= '0' && c <= '9') {
        CalcDigit(c);
    } else if (c == '.') {
        CalcDot();
    } else if (c == 'B') {
        CalcBackspace();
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
    snprintf(g_status, sizeof(g_status), "calc %s", g_calcDisplay);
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
    static const char shifted[10] = "!@#$%^&*()";
    int i;
    if (code >= 2 && code <= 11) {
        return g_shift ? shifted[code - 2] : digits[code - 2];
    }
    if (code == 57) return ' ';
    if (code == 12) return g_shift ? '_' : '-';
    if (code == 13) return g_shift ? '+' : '=';
    if (code == 26) return g_shift ? '{' : '[';
    if (code == 27) return g_shift ? '}' : ']';
    if (code == 39) return g_shift ? ':' : ';';
    if (code == 40) return g_shift ? '"' : '\'';
    if (code == 41) return g_shift ? '~' : '`';
    if (code == 43) return g_shift ? '|' : '\\';
    if (code == 51) return g_shift ? '<' : ',';
    if (code == 52) return g_shift ? '>' : '.';
    if (code == 53) return g_shift ? '?' : '/';
    for (i = 0; i < 26; i++) {
        if (letterCodes[i] == code) {
            return g_shift ? letters[i] : (char)(letters[i] - 'A' + 'a');
        }
    }
    return '\0';
}

static void TermKey(int code);
static void BrowserKey(int code);
static void CalendarKey(int code);
static void TasksKey(int code);
static void CloseWindowApp(int app);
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
    } else if (g_screen == 7) {
        TermKey(code);
    } else if (g_screen == 8) {
        BrowserKey(code);
    } else if (g_screen == 9) {
        CalendarKey(code);
    } else if (g_screen == 10) {
        TasksKey(code);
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
        } else if (code == 52) {
            CalcInput('.');
        } else if (code == 14) {
            CalcInput('B');
        }
    }
}
/* Files: browse the storage partition. Directories open, ".." goes up, files
 * preview up to 2 KB of text. */
static char g_dir[96] = STORAGE_DIR;
static unsigned g_fileSizes[32];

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
static int FileRank(char type)
{
    if (type == 'S' || type == 'D') return 0;
    if (type == 'C' || type == 'H') return 1;
    return 2;
}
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
        while (j >= first && (FileRank(g_fileTypes[j]) > FileRank(type) ||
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


/* A tiny valid HAP (stored ZIP) seeded once so Files can recognise and
 * inspect a real .hap package on a fresh image. */
static const unsigned char kDemoHap[] = {80,75,3,4,20,0,0,0,0,0,44,158,143,93,128,220,50,107,57,0,0,0,57,0,0,0,11,0,0,0,109,111,100,117,108,101,46,106,115,111,110,123,34,109,111,100,117,108,101,34,58,123,34,110,97,109,101,34,58,34,100,101,109,111,34,44,34,116,121,112,101,34,58,34,101,110,116,114,121,34,44,34,118,101,114,115,105,111,110,34,58,34,49,46,48,34,125,125,80,75,3,4,20,0,0,0,0,0,44,158,143,93,74,196,19,210,45,0,0,0,45,0,0,0,19,0,0,0,101,116,115,47,112,97,103,101,115,47,73,110,100,101,120,46,101,116,115,64,69,110,116,114,121,32,64,67,111,109,112,111,110,101,110,116,32,115,116,114,117,99,116,32,73,110,100,101,120,32,123,32,98,117,105,108,100,40,41,32,123,125,32,125,80,75,3,4,20,0,0,0,0,0,44,158,143,93,26,65,191,21,3,0,0,0,3,0,0,0,29,0,0,0,114,101,115,111,117,114,99,101,115,47,98,97,115,101,47,109,101,100,105,97,47,105,99,111,110,46,112,110,103,80,78,71,80,75,1,2,20,3,20,0,0,0,0,0,44,158,143,93,128,220,50,107,57,0,0,0,57,0,0,0,11,0,0,0,0,0,0,0,0,0,0,0,128,1,0,0,0,0,109,111,100,117,108,101,46,106,115,111,110,80,75,1,2,20,3,20,0,0,0,0,0,44,158,143,93,74,196,19,210,45,0,0,0,45,0,0,0,19,0,0,0,0,0,0,0,0,0,0,0,128,1,98,0,0,0,101,116,115,47,112,97,103,101,115,47,73,110,100,101,120,46,101,116,115,80,75,1,2,20,3,20,0,0,0,0,0,44,158,143,93,26,65,191,21,3,0,0,0,3,0,0,0,29,0,0,0,0,0,0,0,0,0,0,0,128,1,192,0,0,0,114,101,115,111,117,114,99,101,115,47,98,97,115,101,47,109,101,100,105,97,47,105,99,111,110,46,112,110,103,80,75,5,6,0,0,0,0,3,0,3,0,197,0,0,0,254,0,0,0,0,0};
static void EnsureDemoHap(void)
{
    char path[128];
    FILE *f;
    snprintf(path, sizeof(path), "%s/demo.hap", STORAGE_DIR);
    f = fopen(path, "rb");
    if (f != NULL) { fclose(f); return; }
    f = fopen(path, "wb");
    if (f == NULL) return;
    (void)fwrite(kDemoHap, 1, sizeof(kDemoHap), f);
    fclose(f);
    printf("cybermode: seeded demo.hap bytes=%lu\n", (unsigned long)sizeof(kDemoHap));
}
static int HasExtCi(const char *name, const char *ext)
{
    size_t n = strlen(name);
    size_t e = strlen(ext);
    size_t i;
    if (n <= e || name[n - e - 1] != '.') return 0;
    for (i = 0; i < e; i++) {
        char a = name[n - e + i];
        char b = ext[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}
static int IsHapName(const char *name) { return HasExtCi(name, "hap"); }
static int IsCmapName(const char *name) { return HasExtCi(name, "cmap"); }

/* ---- .cmap system apps under /system/apps (read only) ----
 * A .cmap is the Cybermode app package: a stored ZIP holding
 * manifest.txt (name/version/entry/description) plus data files.
 * V16 reads and displays packages; it never executes package code.
 * The three built-in apps are seeded as real .cmap files in
 * /system/apps at boot so Files, the launcher and the terminal all
 * discover the same on-disk system apps. */
static char g_systemAppsDir[96] = "/system/apps";
static unsigned Crc32(const unsigned char *data, size_t len)
{
    unsigned crc = 0xFFFFFFFFu;
    size_t i;
    int k;
    for (i = 0; i < len; i++) {
        crc ^= data[i];
        for (k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (unsigned)-(int)(crc & 1u));
        }
    }
    return crc ^ 0xFFFFFFFFu;
}
static void Put16(unsigned char *b, int *o, unsigned v)
{
    b[(*o)++] = (unsigned char)(v & 0xFFu);
    b[(*o)++] = (unsigned char)((v >> 8) & 0xFFu);
}
static void Put32(unsigned char *b, int *o, unsigned v)
{
    Put16(b, o, v & 0xFFFFu);
    Put16(b, o, (v >> 16) & 0xFFFFu);
}
static void SeedCmap(const char *dir, const char *file, const char *app,
                     const char *desc)
{
    char path[192];
    char manifest[256];
    char readme[192];
    static unsigned char zip[2048];
    int o = 0;
    int cdStart;
    int i;
    FILE *f;
    const char *names[2] = {"manifest.txt", "readme.txt"};
    const char *bodies[2];
    int offsets[2];
    snprintf(path, sizeof(path), "%s/%s", dir, file);
    f = fopen(path, "rb");
    if (f != NULL) { fclose(f); return; }
    snprintf(manifest, sizeof(manifest),
             "name=%s\nversion=1.0\nentry=builtin:%s\nkind=system-app\n"
             "description=%s\npermissions=read-only\n", app, app, desc);
    snprintf(readme, sizeof(readme),
             "%s is a built-in cybermode system app.\n"
             "this .cmap package is read only in v16:\n"
             "files shows its manifest, nothing executes.\n", app);
    bodies[0] = manifest;
    bodies[1] = readme;
    for (i = 0; i < 2; i++) {
        unsigned len = (unsigned)strlen(bodies[i]);
        unsigned crc = Crc32((const unsigned char *)bodies[i], len);
        offsets[i] = o;
        Put32(zip, &o, 0x04034B50u); Put16(zip, &o, 20); Put16(zip, &o, 0);
        Put16(zip, &o, 0); Put16(zip, &o, 0); Put16(zip, &o, 0);
        Put32(zip, &o, crc); Put32(zip, &o, len); Put32(zip, &o, len);
        Put16(zip, &o, (unsigned)strlen(names[i])); Put16(zip, &o, 0);
        memcpy(zip + o, names[i], strlen(names[i])); o += (int)strlen(names[i]);
        memcpy(zip + o, bodies[i], len); o += (int)len;
    }
    cdStart = o;
    for (i = 0; i < 2; i++) {
        unsigned len = (unsigned)strlen(bodies[i]);
        unsigned crc = Crc32((const unsigned char *)bodies[i], len);
        Put32(zip, &o, 0x02014B50u); Put16(zip, &o, 20); Put16(zip, &o, 20);
        Put16(zip, &o, 0); Put16(zip, &o, 0); Put16(zip, &o, 0); Put16(zip, &o, 0);
        Put32(zip, &o, crc); Put32(zip, &o, len); Put32(zip, &o, len);
        Put16(zip, &o, (unsigned)strlen(names[i]));
        Put16(zip, &o, 0); Put16(zip, &o, 0); Put16(zip, &o, 0); Put16(zip, &o, 0);
        Put32(zip, &o, 0); Put32(zip, &o, (unsigned)offsets[i]);
        memcpy(zip + o, names[i], strlen(names[i])); o += (int)strlen(names[i]);
    }
    Put32(zip, &o, 0x06054B50u); Put16(zip, &o, 0); Put16(zip, &o, 0);
    Put16(zip, &o, 2); Put16(zip, &o, 2);
    Put32(zip, &o, (unsigned)(o - cdStart)); Put32(zip, &o, (unsigned)cdStart);
    Put16(zip, &o, 0);
    f = fopen(path, "wb");
    if (f == NULL) return;
    (void)fwrite(zip, 1, (size_t)o, f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}
static void EnsureSystemApps(void)
{
    DIR *d;
    mkdir("/system", 0755);
    mkdir("/system/apps", 0755);
    SeedCmap("/system/apps", "notes.cmap", "notes", "text notes");
    SeedCmap("/system/apps", "browser.cmap", "browser", "http and https web");
    SeedCmap("/system/apps", "terminal.cmap", "terminal", "unix console");
    d = opendir("/system/apps");
    if (d != NULL) {
        struct dirent *e;
        int found = 0;
        while ((e = readdir(d)) != NULL) {
            if (IsCmapName(e->d_name)) found++;
        }
        closedir(d);
        if (found >= 3) {
            snprintf(g_systemAppsDir, sizeof(g_systemAppsDir), "/system/apps");
            printf("cybermode: system apps dir=/system/apps cmap=%d result=ready\n",
                   found);
            return;
        }
    }
    /* rootfs not writable (host preview): fall back inside storage */
    snprintf(g_systemAppsDir, sizeof(g_systemAppsDir), "%s/system-apps", STORAGE_DIR);
    mkdir(g_systemAppsDir, 0755);
    SeedCmap(g_systemAppsDir, "notes.cmap", "notes", "text notes");
    SeedCmap(g_systemAppsDir, "browser.cmap", "browser", "http and https web");
    SeedCmap(g_systemAppsDir, "terminal.cmap", "terminal", "unix console");
    printf("cybermode: system apps dir=%s cmap=3 result=fallback\n", g_systemAppsDir);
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
    } else {
        /* the system apps folder is one tap away from the storage root */
        snprintf(g_fileNames[0], sizeof(g_fileNames[0]), "system-apps");
        g_fileTypes[0] = 'S';
        g_fileSizes[0] = 0;
        g_fileCount = 1;
    }
    while ((entry = readdir(dir)) != NULL && g_fileCount < 32) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        snprintf(g_fileNames[g_fileCount], sizeof(g_fileNames[g_fileCount]), "%.55s",
                 entry->d_name);
        snprintf(path, sizeof(path), "%s/%.55s", g_dir, g_fileNames[g_fileCount]);
        g_fileSizes[g_fileCount] = 0;
        if (stat(path, &st) == 0) {
            g_fileTypes[g_fileCount] = S_ISDIR(st.st_mode) ? 'D'
                                       : (IsHapName(g_fileNames[g_fileCount]) ? 'H'
                                          : (IsCmapName(g_fileNames[g_fileCount]) ? 'C' : 'F'));
            g_fileSizes[g_fileCount] = S_ISDIR(st.st_mode) ? 0 : (unsigned)st.st_size;
        } else {
            g_fileTypes[g_fileCount] = 'F';
        }
        g_fileCount++;
    }
    closedir(dir);
    SortFiles();
    if (g_fileScroll > g_fileCount - 1) {
        g_fileScroll = 0;
    }
    /* Report the rows the screen shows: the QEMU test taps a row by index, so the
     * order has to be in the serial log, not guessed. */
    for (i = 0; i < g_fileCount; i++) {
        printf("cybermode: files row %d %s %s\n", i,
               g_fileTypes[i] == 'D' ? "dir"
               : (g_fileTypes[i] == 'U' ? "up"
                  : (g_fileTypes[i] == 'S' ? "sysapps"
                     : (g_fileTypes[i] == 'H' ? "hap"
                        : (g_fileTypes[i] == 'C' ? "cmap" : "file")))),
               g_fileNames[i]);
    }
}


/* .cmap/.hap packages are ZIP containers. V16 inspects them read-only:
 * bounded local-header parsing (entry count, name length, total size),
 * path-traversal names are flagged, the manifest is shown when stored
 * uncompressed, and nothing is extracted or executed. There is no HAP
 * runtime or .cmap code loader in this image, and the UI says so. */
static void PackageInfoPreview(const char *path, const char *name, int isCmap)
{
    static unsigned char data[65536];
    FILE *f = fopen(path, "rb");
    size_t n = 0;
    size_t off = 0;
    int entries = 0;
    int unsafe = 0;
    int used = 0;
    struct stat st;
    long size = 0;
    char manifest[640] = "";
    if (stat(path, &st) == 0) size = (long)st.st_size;
    if (f != NULL) {
        n = fread(data, 1, sizeof(data), f);
        fclose(f);
    }
    used += snprintf(g_filePreview + used, sizeof(g_filePreview) - used,
                     "%s package (read only, no execution)\n"
                     "name: %s\nsize: %ld bytes\n",
                     isCmap ? "cmap cybermode app" : "hap huawei/openharmony",
                     name, size);
    if (size > 8 * 1024 * 1024) {
        used += snprintf(g_filePreview + used, sizeof(g_filePreview) - used,
                         "package too large to inspect safely (8mb cap)\n");
    } else if (n >= 4 && data[0] == 'P' && data[1] == 'K') {
        used += snprintf(g_filePreview + used, sizeof(g_filePreview) - used,
                         "container: zip - entries:\n");
        while (off + 30 <= n && entries < 24) {
            unsigned nameLen, extraLen, compSize, method;
            char entry[84];
            if (!(data[off] == 'P' && data[off+1] == 'K' &&
                  data[off+2] == 3 && data[off+3] == 4)) break;
            method = data[off+8] | (data[off+9] << 8);
            compSize = data[off+18] | (data[off+19] << 8) |
                       (data[off+20] << 16) | ((unsigned)data[off+21] << 24);
            nameLen = data[off+26] | (data[off+27] << 8);
            extraLen = data[off+28] | (data[off+29] << 8);
            if (nameLen == 0 || nameLen > 80 || off + 30 + nameLen > n) break;
            memcpy(entry, data + off + 30, nameLen);
            entry[nameLen] = '\0';
            if (entry[0] == '/' || strstr(entry, "../") != NULL ||
                strcmp(entry, "..") == 0) {
                unsafe++;
            }
            used += snprintf(g_filePreview + used, sizeof(g_filePreview) - used,
                             "  %.60s (%u b%s)\n", entry, compSize,
                             method == 0 ? "" : ", deflated");
            if (method == 0 && manifest[0] == '\0' &&
                (strcmp(entry, "manifest.txt") == 0 ||
                 strcmp(entry, "module.json") == 0) &&
                off + 30 + nameLen + extraLen + compSize <= n) {
                unsigned mlen = compSize < sizeof(manifest) - 1
                                    ? compSize : (unsigned)sizeof(manifest) - 1;
                unsigned i;
                memcpy(manifest, data + off + 30 + nameLen + extraLen, mlen);
                manifest[mlen] = '\0';
                for (i = 0; i < mlen; i++) {
                    unsigned char c = (unsigned char)manifest[i];
                    if (c != '\n' && (c < 32 || c > 126)) manifest[i] = '?';
                }
            }
            entries++;
            if (off + 30 + nameLen + extraLen + compSize > n + 65536) break;
            off += 30 + nameLen + extraLen + compSize;
        }
        if (entries == 0) {
            used += snprintf(g_filePreview + used, sizeof(g_filePreview) - used,
                             "  (no local entries parsed)\n");
        }
        if (unsafe > 0) {
            used += snprintf(g_filePreview + used, sizeof(g_filePreview) - used,
                             "warning: %d unsafe path(s) - never extracted\n",
                             unsafe);
        }
    } else {
        used += snprintf(g_filePreview + used, sizeof(g_filePreview) - used,
                         "container: not a zip package\n");
    }
    if (manifest[0] != '\0') {
        used += snprintf(g_filePreview + used, sizeof(g_filePreview) - used,
                         "manifest:\n%.500s\n", manifest);
    }
    snprintf(g_filePreview + used, sizeof(g_filePreview) - used,
             "%s\n", isCmap ? "system app package: read only in v16."
                            : "install copies + registers it. no hap runtime:\n"
                              "abilities will not run.");
    g_filePreviewLen = strlen(g_filePreview);
    g_filePreviewError = 0;
    printf("cybermode: %s info %s entries=%d size=%ld readonly=1\n",
           isCmap ? "cmap" : "hap", name, entries, size);
}
static void HapInstall(void)
{
    char src[192];
    char dst[192];
    char reg[128];
    FILE *in;
    FILE *out;
    FILE *r;
    unsigned char buf[1024];
    size_t n;
    long total = 0;
    if (!IsHapName(g_filePreviewName)) return;
    snprintf(src, sizeof(src), "%s/%.55s", g_dir, g_filePreviewName);
    snprintf(dst, sizeof(dst), "%s/installed-%.55s", STORAGE_DIR, g_filePreviewName);
    in = fopen(src, "rb");
    out = fopen(dst, "wb");
    if (in == NULL || out == NULL) {
        if (in != NULL) fclose(in);
        if (out != NULL) fclose(out);
        Notify("hap install failed");
        printf("cybermode: hap install %s result=failed\n", g_filePreviewName);
        return;
    }
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        (void)fwrite(buf, 1, n, out);
        total += (long)n;
    }
    fclose(in);
    fflush(out);
    fsync(fileno(out));
    fclose(out);
    snprintf(reg, sizeof(reg), "%s/installed.txt", STORAGE_DIR);
    r = fopen(reg, "a");
    if (r != NULL) {
        fprintf(r, "%s %ld\n", g_filePreviewName, total);
        fflush(r);
        fsync(fileno(r));
        fclose(r);
    }
    Notify("hap registered (no runtime)");
    snprintf(g_status, sizeof(g_status), "hap %.20s", g_filePreviewName);
    printf("cybermode: hap install %s result=registered bytes=%ld runtime=none\n",
           g_filePreviewName, total);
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
    if (IsHapName(g_filePreviewName) || IsCmapName(g_filePreviewName)) {
        int isCmap = IsCmapName(g_filePreviewName);
        PackageInfoPreview(path, g_filePreviewName, isCmap);
        g_filePreviewOpen = 1;
        g_previewScroll = 0;
        snprintf(g_status, sizeof(g_status), "%s %.24s",
                 isCmap ? "cmap" : "hap", g_filePreviewName);
        return;
    }
    fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        g_filePreviewError = 1;
        snprintf(g_filePreview, sizeof(g_filePreview), "cannot open file");
        g_filePreviewLen = strlen(g_filePreview);
    } else {
        n = read(fd, g_filePreview, sizeof(g_filePreview) - 1);
        close(fd);
        if (n > 0) {
            /* binary-safe preview: control bytes become dots, never raw */
            ssize_t i;
            int binary = 0;
            for (i = 0; i < n; i++) {
                unsigned char c = (unsigned char)g_filePreview[i];
                if (c == 0) binary = 1;
                if (c != '\n' && c != '\r' && c != '\t' && (c < 32 || c > 126)) {
                    g_filePreview[i] = '.';
                }
            }
            if (binary) {
                printf("cybermode: files preview %s binary=1\n",
                       g_filePreviewName);
            }
        }
        if (n < 0) {
            g_filePreviewError = 1;
            snprintf(g_filePreview, sizeof(g_filePreview), "read error");
            g_filePreviewLen = strlen(g_filePreview);
        } else {
            g_filePreview[n] = '\0';
            g_filePreviewLen = (size_t)n;
        }
    }
    g_filePreviewOpen = 1;
    g_previewScroll = 0;
    snprintf(g_status, sizeof(g_status), "preview %.24s", g_filePreviewName);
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
        if (strcmp(g_dir, g_systemAppsDir) == 0) {
            snprintf(g_dir, sizeof(g_dir), "%s", STORAGE_DIR);
        } else {
            DirUp();
        }
        printf("cybermode: files up to %s\n", g_dir);
    } else if (g_fileTypes[index] == 'S') {
        snprintf(g_dir, sizeof(g_dir), "%s", g_systemAppsDir);
        printf("cybermode: files enter %s\n", g_dir);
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
    snprintf(g_status, sizeof(g_status), "dir %.32s", g_dir);
    g_fullDirty = 1;
}

static const char *kAppNames[APP_COUNT];
static const char *kAppUiNames[APP_COUNT];
/* ================= V16 network: virtio-net + lwIP POSIX sockets =================
 * The kernel image already carries the QEMU virtnet driver and the lwIP
 * stack (both are in the V14 binary); what was missing is a NIC on the
 * QEMU command line and socket code here. With
 *   -netdev user,id=net0 -device virtio-net-device,netdev=net0
 * the driver raises its interface with a static 10.0.2.x address and
 * gateway 10.0.2.2 (see device/qemu virtnet), and QEMU user networking
 * provides DNS at 10.0.2.3 and NAT to the real internet. This layer
 * speaks HTTP and manual DNS over POSIX sockets, and https through
 * mbedtls with verified certificates (V16). Fetches run on a worker
 * thread so the desktop never
 * freezes; the main loop applies the result when it lands. */

#define NET_OUT_LINES 48
#define NET_LINE_LEN 96
static char g_netOut[NET_OUT_LINES][NET_LINE_LEN];
static int g_netOutCount = 0;
static volatile int g_netBusy = 0;
static volatile int g_netDone = 0;
static int g_netKind = 0; /* 1 terminal, 2 browser, 3 cypkg index */
static char g_netUrl[192] = "";
static char g_netStatus[96] = "";
static char g_netIp[24] = "";
static int g_netUp = 0;

static void NetOutLine(const char *line)
{
    if (g_netOutCount >= NET_OUT_LINES) return;
    snprintf(g_netOut[g_netOutCount], NET_LINE_LEN, "%.95s", line);
    g_netOutCount++;
}
static void NetOutWrap(const char *text)
{
    /* wrap plain text at 88 columns on word boundaries */
    char line[NET_LINE_LEN];
    int used = 0;
    const char *p = text;
    line[0] = '\0';
    while (*p != '\0') {
        const char *sp = strchr(p, ' ');
        int wlen = sp != NULL ? (int)(sp - p) : (int)strlen(p);
        if (wlen > 88) wlen = 88;
        if (used > 0 && used + 1 + wlen > 88) {
            NetOutLine(line);
            line[0] = '\0';
            used = 0;
        }
        if (used > 0) {
            strncat(line, " ", sizeof(line) - strlen(line) - 1);
            used++;
        }
        strncat(line, p, (size_t)wlen < sizeof(line) - strlen(line) - 1
                             ? (size_t)wlen
                             : sizeof(line) - strlen(line) - 1);
        used += wlen;
        p += wlen;
        while (*p == ' ') p++;
    }
    if (line[0] != '\0') NetOutLine(line);
}

/* manual DNS A query: no resolv.conf exists in this image */
static int DnsResolve(const char *host, struct in_addr *out)
{
    static const char *servers[2] = {"10.0.2.3", "8.8.8.8"};
    int s;
    int attempt;
    if (inet_aton(host, out) != 0) return 1;
    for (attempt = 0; attempt < 2; attempt++) {
        unsigned char pkt[512];
        unsigned char resp[1024];
        int n = 0;
        const char *p = host;
        struct sockaddr_in dst;
        struct timeval tv;
        ssize_t got;
        s = socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0) return 0;
        tv.tv_sec = 3;
        tv.tv_usec = 0;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        memset(pkt, 0, sizeof(pkt));
        pkt[0] = 0x43; pkt[1] = 0x4d; /* id "CM" */
        pkt[2] = 0x01;                /* recursion desired */
        pkt[5] = 1;                   /* one question */
        n = 12;
        while (*p != '\0') {
            const char *dot = strchr(p, '.');
            int len = dot != NULL ? (int)(dot - p) : (int)strlen(p);
            if (len <= 0 || len > 63 || n + len + 1 >= 500) break;
            pkt[n++] = (unsigned char)len;
            memcpy(pkt + n, p, (size_t)len);
            n += len;
            p += len + (dot != NULL ? 1 : 0);
        }
        pkt[n++] = 0;
        pkt[n++] = 0; pkt[n++] = 1; /* A */
        pkt[n++] = 0; pkt[n++] = 1; /* IN */
        memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port = htons(53);
        dst.sin_addr.s_addr = inet_addr(servers[attempt]);
        if (sendto(s, pkt, (size_t)n, 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
            close(s);
            continue;
        }
        got = recv(s, resp, sizeof(resp), 0);
        close(s);
        if (got < 12) continue;
        {
            int qd = (resp[4] << 8) | resp[5];
            int an = (resp[6] << 8) | resp[7];
            int off = 12;
            int i;
            for (i = 0; i < qd && off < got; i++) {
                while (off < got && resp[off] != 0) {
                    if ((resp[off] & 0xc0) == 0xc0) { off += 2; goto qdone; }
                    off += resp[off] + 1;
                }
                off++;
            qdone:
                off += 4;
            }
            for (i = 0; i < an && off + 12 <= got; i++) {
                int type, rdlen;
                if ((resp[off] & 0xc0) == 0xc0) {
                    off += 2;
                } else {
                    while (off < got && resp[off] != 0) off += resp[off] + 1;
                    off++;
                }
                if (off + 10 > got) break;
                type = (resp[off] << 8) | resp[off + 1];
                rdlen = (resp[off + 8] << 8) | resp[off + 9];
                off += 10;
                if (type == 1 && rdlen == 4 && off + 4 <= got) {
                    memcpy(&out->s_addr, resp + off, 4);
                    return 1;
                }
                off += rdlen;
            }
        }
    }
    {
        struct addrinfo hints;
        struct addrinfo *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host, NULL, &hints, &res) == 0 && res != NULL) {
            *out = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
            freeaddrinfo(res);
            return 1;
        }
        if (res != NULL) freeaddrinfo(res);
    }
    return 0;
}

static int TcpConnectTimeout(struct in_addr ip, int port, int secs)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in dst;
    struct timeval tv;
    int flags;
    if (s < 0) return -1;
    flags = fcntl(s, F_GETFL, 0);
    if (flags >= 0) fcntl(s, F_SETFL, flags | O_NONBLOCK);
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((unsigned short)port);
    dst.sin_addr = ip;
    if (connect(s, (struct sockaddr *)&dst, sizeof(dst)) != 0) {
        fd_set wf;
        int err = 0;
        socklen_t elen = sizeof(err);
        if (errno != EINPROGRESS) {
            close(s);
            return -1;
        }
        FD_ZERO(&wf);
        FD_SET(s, &wf);
        tv.tv_sec = secs;
        tv.tv_usec = 0;
        if (select(s + 1, NULL, &wf, NULL, &tv) <= 0 ||
            getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
            close(s);
            return -1;
        }
    }
    if (flags >= 0) fcntl(s, F_SETFL, flags);
    tv.tv_sec = secs;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return s;
}


/* ---- V16 TLS client over mbedtls (OpenHarmony third_party) ----
 * Real certificate verification against a small embedded root bundle
 * (DigiCert Global/Assured G2, ISRG Root X1, GlobalSign R3,
 * SSL.com TLS ECC/RSA Root CA 2022 -- example.com now chains to the
 * SSL.com ECC root via Cloudflare, verified in run 73 diagnosis): SNI is set,
 * authmode is VERIFY_REQUIRED, and a failed verify aborts the fetch --
 * there is no insecure fallback. The host preview build has no mbedtls
 * headers, so it compiles without CYBERMODE_TLS and says so honestly. */
static int g_netTlsUsed = 0;
#ifdef CYBERMODE_TLS
#include "mbedtls/ssl.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/error.h"
static const char kCaRootsPem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIDjjCCAnagAwIBAgIQAzrx5qcRqaC7KGSxHQn65TANBgkqhkiG9w0BAQsFADBh\n"
    "MQswCQYDVQQGEwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3\n"
    "d3cuZGlnaWNlcnQuY29tMSAwHgYDVQQDExdEaWdpQ2VydCBHbG9iYWwgUm9vdCBH\n"
    "MjAeFw0xMzA4MDExMjAwMDBaFw0zODAxMTUxMjAwMDBaMGExCzAJBgNVBAYTAlVT\n"
    "MRUwEwYDVQQKEwxEaWdpQ2VydCBJbmMxGTAXBgNVBAsTEHd3dy5kaWdpY2VydC5j\n"
    "b20xIDAeBgNVBAMTF0RpZ2lDZXJ0IEdsb2JhbCBSb290IEcyMIIBIjANBgkqhkiG\n"
    "9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuzfNNNx7a8myaJCtSnX/RrohCgiN9RlUyfuI\n"
    "2/Ou8jqJkTx65qsGGmvPrC3oXgkkRLpimn7Wo6h+4FR1IAWsULecYxpsMNzaHxmx\n"
    "1x7e/dfgy5SDN67sH0NO3Xss0r0upS/kqbitOtSZpLYl6ZtrAGCSYP9PIUkY92eQ\n"
    "q2EGnI/yuum06ZIya7XzV+hdG82MHauVBJVJ8zUtluNJbd134/tJS7SsVQepj5Wz\n"
    "tCO7TG1F8PapspUwtP1MVYwnSlcUfIKdzXOS0xZKBgyMUNGPHgm+F6HmIcr9g+UQ\n"
    "vIOlCsRnKPZzFBQ9RnbDhxSJITRNrw9FDKZJobq7nMWxM4MphQIDAQABo0IwQDAP\n"
    "BgNVHRMBAf8EBTADAQH/MA4GA1UdDwEB/wQEAwIBhjAdBgNVHQ4EFgQUTiJUIBiV\n"
    "5uNu5g/6+rkS7QYXjzkwDQYJKoZIhvcNAQELBQADggEBAGBnKJRvDkhj6zHd6mcY\n"
    "1Yl9PMWLSn/pvtsrF9+wX3N3KjITOYFnQoQj8kVnNeyIv/iPsGEMNKSuIEyExtv4\n"
    "NeF22d+mQrvHRAiGfzZ0JFrabA0UWTW98kndth/Jsw1HKj2ZL7tcu7XUIOGZX1NG\n"
    "Fdtom/DzMNU+MeKNhJ7jitralj41E6Vf8PlwUHBHQRFXGU7Aj64GxJUTFy8bJZ91\n"
    "8rGOmaFvE7FBcf6IKshPECBV1/MUReXgRPTqh5Uykw7+U0b6LJ3/iyK5S9kJRaTe\n"
    "pLiaWN0bfVKfjllDiIGknibVb63dDcY3fe0Dkhvld1927jyNxF1WW6LZZm6zNTfl\n"
    "MrY=\n"
    "-----END CERTIFICATE-----\n"
    "-----BEGIN CERTIFICATE-----\n"
    "MIIDljCCAn6gAwIBAgIQC5McOtY5Z+pnI7/Dr5r0SzANBgkqhkiG9w0BAQsFADBl\n"
    "MQswCQYDVQQGEwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3\n"
    "d3cuZGlnaWNlcnQuY29tMSQwIgYDVQQDExtEaWdpQ2VydCBBc3N1cmVkIElEIFJv\n"
    "b3QgRzIwHhcNMTMwODAxMTIwMDAwWhcNMzgwMTE1MTIwMDAwWjBlMQswCQYDVQQG\n"
    "EwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3d3cuZGlnaWNl\n"
    "cnQuY29tMSQwIgYDVQQDExtEaWdpQ2VydCBBc3N1cmVkIElEIFJvb3QgRzIwggEi\n"
    "MA0GCSqGSIb3DQEBAQUAA4IBDwAwggEKAoIBAQDZ5ygvUj82ckmIkzTz+GoeMVSA\n"
    "n61UQbVH35ao1K+ALbkKz3X9iaV9JPrjIgwrvJUXCzO/GU1BBpAAvQxNEP4Htecc\n"
    "biJVMWWXvdMX0h5i89vqbFCMP4QMls+3ywPgym2hFEwbid3tALBSfK+RbLE4E9Hp\n"
    "EgjAALAcKxHad3A2m67OeYfcgnDmCXRwVWmvo2ifv922ebPynXApVfSr/5Vh88lA\n"
    "bx3RvpO704gqu52/clpWcTs/1PPRCv4o76Pu2ZmvA9OPYLfykqGxvYmJHzDNw6Yu\n"
    "YjOuFgJ3RFrngQo8p0Quebg/BLxcoIfhG69Rjs3sLPr4/m3wOnyqi+RnlTGNAgMB\n"
    "AAGjQjBAMA8GA1UdEwEB/wQFMAMBAf8wDgYDVR0PAQH/BAQDAgGGMB0GA1UdDgQW\n"
    "BBTOw0q5mVXyuNtgv6l+vVa1lzan1jANBgkqhkiG9w0BAQsFAAOCAQEAyqVVjOPI\n"
    "QW5pJ6d1Ee88hjZv0p3GeDgdaZaikmkuOGybfQTUiaWxMTeKySHMq2zNixya1r9I\n"
    "0jJmwYrA8y8678Dj1JGG0VDjA9tzd29KOVPt3ibHtX2vK0LRdWLjSisCx1BL4Gni\n"
    "lmwORGYQRI+tBev4eaymG+g3NJ1TyWGqolKvSnAWhsI6yLETcDbYz+70CjTVW0z9\n"
    "B5yiutkBclzzTcHdDrEcDcRjvq30FPuJ7KJBDkzMyFdA0G4Dqs0MjomZmWzwPDCv\n"
    "ON9vvKO+KSAnq3T/EyJ43pdSVR6DtVQgA+6uwE9W3jfMw3+qBCe703e4YtsXfJwo\n"
    "IhNzbM8m9Yop5w==\n"
    "-----END CERTIFICATE-----\n"
    "-----BEGIN CERTIFICATE-----\n"
    "MIIFazCCA1OgAwIBAgIRAIIQz7DSQONZRGPgu2OCiwAwDQYJKoZIhvcNAQELBQAw\n"
    "TzELMAkGA1UEBhMCVVMxKTAnBgNVBAoTIEludGVybmV0IFNlY3VyaXR5IFJlc2Vh\n"
    "cmNoIEdyb3VwMRUwEwYDVQQDEwxJU1JHIFJvb3QgWDEwHhcNMTUwNjA0MTEwNDM4\n"
    "WhcNMzUwNjA0MTEwNDM4WjBPMQswCQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJu\n"
    "ZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBY\n"
    "MTCCAiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoCggIBAK3oJHP0FDfzm54rVygc\n"
    "h77ct984kIxuPOZXoHj3dcKi/vVqbvYATyjb3miGbESTtrFj/RQSa78f0uoxmyF+\n"
    "0TM8ukj13Xnfs7j/EvEhmkvBioZxaUpmZmyPfjxwv60pIgbz5MDmgK7iS4+3mX6U\n"
    "A5/TR5d8mUgjU+g4rk8Kb4Mu0UlXjIB0ttov0DiNewNwIRt18jA8+o+u3dpjq+sW\n"
    "T8KOEUt+zwvo/7V3LvSye0rgTBIlDHCNAymg4VMk7BPZ7hm/ELNKjD+Jo2FR3qyH\n"
    "B5T0Y3HsLuJvW5iB4YlcNHlsdu87kGJ55tukmi8mxdAQ4Q7e2RCOFvu396j3x+UC\n"
    "B5iPNgiV5+I3lg02dZ77DnKxHZu8A/lJBdiB3QW0KtZB6awBdpUKD9jf1b0SHzUv\n"
    "KBds0pjBqAlkd25HN7rOrFleaJ1/ctaJxQZBKT5ZPt0m9STJEadao0xAH0ahmbWn\n"
    "OlFuhjuefXKnEgV4We0+UXgVCwOPjdAvBbI+e0ocS3MFEvzG6uBQE3xDk3SzynTn\n"
    "jh8BCNAw1FtxNrQHusEwMFxIt4I7mKZ9YIqioymCzLq9gwQbooMDQaHWBfEbwrbw\n"
    "qHyGO0aoSCqI3Haadr8faqU9GY/rOPNk3sgrDQoo//fb4hVC1CLQJ13hef4Y53CI\n"
    "rU7m2Ys6xt0nUW7/vGT1M0NPAgMBAAGjQjBAMA4GA1UdDwEB/wQEAwIBBjAPBgNV\n"
    "HRMBAf8EBTADAQH/MB0GA1UdDgQWBBR5tFnme7bl5AFzgAiIyBpY9umbbjANBgkq\n"
    "hkiG9w0BAQsFAAOCAgEAVR9YqbyyqFDQDLHYGmkgJykIrGF1XIpu+ILlaS/V9lZL\n"
    "ubhzEFnTIZd+50xx+7LSYK05qAvqFyFWhfFQDlnrzuBZ6brJFe+GnY+EgPbk6ZGQ\n"
    "3BebYhtF8GaV0nxvwuo77x/Py9auJ/GpsMiu/X1+mvoiBOv/2X/qkSsisRcOj/KK\n"
    "NFtY2PwByVS5uCbMiogziUwthDyC3+6WVwW6LLv3xLfHTjuCvjHIInNzktHCgKQ5\n"
    "ORAzI4JMPJ+GslWYHb4phowim57iaztXOoJwTdwJx4nLCgdNbOhdjsnvzqvHu7Ur\n"
    "TkXWStAmzOVyyghqpZXjFaH3pO3JLF+l+/+sKAIuvtd7u+Nxe5AW0wdeRlN8NwdC\n"
    "jNPElpzVmbUq4JUagEiuTDkHzsxHpFKVK7q4+63SM1N95R1NbdWhscdCb+ZAJzVc\n"
    "oyi3B43njTOQ5yOf+1CceWxG1bQVs5ZufpsMljq4Ui0/1lvh+wjChP4kqKOJ2qxq\n"
    "4RgqsahDYVvTH9w7jXbyLeiNdd8XM2w9U/t7y0Ff/9yi0GE44Za4rF2LN9d11TPA\n"
    "mRGunUHBcnWEvgJBQl9nJEiU0Zsnvgc/ubhPgXRR4Xq37Z0j4r7g1SgEEzwxA57d\n"
    "emyPxgcYxn/eR44/KJ4EBs+lVDR3veyJm+kXQ99b21/+jh5Xos1AnX5iItreGCc=\n"
    "-----END CERTIFICATE-----\n"
    "-----BEGIN CERTIFICATE-----\n"
    "MIIDXzCCAkegAwIBAgILBAAAAAABIVhTCKIwDQYJKoZIhvcNAQELBQAwTDEgMB4G\n"
    "A1UECxMXR2xvYmFsU2lnbiBSb290IENBIC0gUjMxEzARBgNVBAoTCkdsb2JhbFNp\n"
    "Z24xEzARBgNVBAMTCkdsb2JhbFNpZ24wHhcNMDkwMzE4MTAwMDAwWhcNMjkwMzE4\n"
    "MTAwMDAwWjBMMSAwHgYDVQQLExdHbG9iYWxTaWduIFJvb3QgQ0EgLSBSMzETMBEG\n"
    "A1UEChMKR2xvYmFsU2lnbjETMBEGA1UEAxMKR2xvYmFsU2lnbjCCASIwDQYJKoZI\n"
    "hvcNAQEBBQADggEPADCCAQoCggEBAMwldpB5BngiFvXAg7aEyiie/QV2EcWtiHL8\n"
    "RgJDx7KKnQRfJMsuS+FggkbhUqsMgUdwbN1k0ev1LKMPgj0MK66X17YUhhB5uzsT\n"
    "gHeMCOFJ0mpiLx9e+pZo34knlTifBtc+ycsmWQ1z3rDI6SYOgxXG71uL0gRgykmm\n"
    "KPZpO/bLyCiR5Z2KYVc3rHQU3HTgOu5yLy6c+9C7v/U9AOEGM+iCK65TpjoWc4zd\n"
    "QQ4gOsC0p6Hpsk+QLjJg6VfLuQSSaGjlOCZgdbKfd/+RFO+uIEn8rUAVSNECMWEZ\n"
    "XriX7613t2Saer9fwRPvm2L7DWzgVGkWqQPabumDk3F2xmmFghcCAwEAAaNCMEAw\n"
    "DgYDVR0PAQH/BAQDAgEGMA8GA1UdEwEB/wQFMAMBAf8wHQYDVR0OBBYEFI/wS3+o\n"
    "LkUkrk1Q+mOai97i3Ru8MA0GCSqGSIb3DQEBCwUAA4IBAQBLQNvAUKr+yAzv95ZU\n"
    "RUm7lgAJQayzE4aGKAczymvmdLm6AC2upArT9fHxD4q/c2dKg8dEe3jgr25sbwMp\n"
    "jjM5RcOO5LlXbKr8EpbsU8Yt5CRsuZRj+9xTaGdWPoO4zzUhw8lo/s7awlOqzJCK\n"
    "6fBdRoyV3XpYKBovHd7NADdBj+1EbddTKJd+82cEHhXXipa0095MJ6RMG3NzdvQX\n"
    "mcIfeg7jLQitChws/zyrVQ4PkX4268NXSb7hLi18YIvDQVETI53O9zJrlAGomecs\n"
    "Mx86OyXShkDOOyyGeMlhLxS67ttVb9+E7gUJTb0o2HLO02JQZR7rkpeDMdmztcpH\n"
    "WD9f\n"
    "-----END CERTIFICATE-----\n"
    "-----BEGIN CERTIFICATE-----\n"
    "MIICOjCCAcCgAwIBAgIQFAP1q/s3ixdAW+JDsqXRxDAKBggqhkjOPQQDAzBOMQsw\n"
    "CQYDVQQGEwJVUzEYMBYGA1UECgwPU1NMIENvcnBvcmF0aW9uMSUwIwYDVQQDDBxT\n"
    "U0wuY29tIFRMUyBFQ0MgUm9vdCBDQSAyMDIyMB4XDTIyMDgyNTE2MzM0OFoXDTQ2\n"
    "MDgxOTE2MzM0N1owTjELMAkGA1UEBhMCVVMxGDAWBgNVBAoMD1NTTCBDb3Jwb3Jh\n"
    "dGlvbjElMCMGA1UEAwwcU1NMLmNvbSBUTFMgRUNDIFJvb3QgQ0EgMjAyMjB2MBAG\n"
    "ByqGSM49AgEGBSuBBAAiA2IABEUpNXP6wrgjzhR9qLFNoFs27iosU8NgCTWyJGYm\n"
    "acCzldZdkkAZDsalE3D07xJRKF3nzL35PIXBz5SQySvOkkJYWWf9lCcQZIxPBLFN\n"
    "SeR7T5v15wj4A4j3p8OSSxlUgaNjMGEwDwYDVR0TAQH/BAUwAwEB/zAfBgNVHSME\n"
    "GDAWgBSJjy+j6CugFFR781a4Jl9nOAuc0DAdBgNVHQ4EFgQUiY8vo+groBRUe/NW\n"
    "uCZfZzgLnNAwDgYDVR0PAQH/BAQDAgGGMAoGCCqGSM49BAMDA2gAMGUCMFXjIlbp\n"
    "15IkWE8elDIPDAI2wv2sdDJO4fscgIijzPvX6yv/N33w7deedWo1dlJF4AIxAMeN\n"
    "b0Igj762TVntd00pxCAgRWSGOlDGxK0tk/UYfXLtqc/ErFc2KAhl3zx5Zn6g6g==\n"
    "-----END CERTIFICATE-----\n"
    "-----BEGIN CERTIFICATE-----\n"
    "MIIFiTCCA3GgAwIBAgIQb77arXO9CEDii02+1PdbkTANBgkqhkiG9w0BAQsFADBO\n"
    "MQswCQYDVQQGEwJVUzEYMBYGA1UECgwPU1NMIENvcnBvcmF0aW9uMSUwIwYDVQQD\n"
    "DBxTU0wuY29tIFRMUyBSU0EgUm9vdCBDQSAyMDIyMB4XDTIyMDgyNTE2MzQyMloX\n"
    "DTQ2MDgxOTE2MzQyMVowTjELMAkGA1UEBhMCVVMxGDAWBgNVBAoMD1NTTCBDb3Jw\n"
    "b3JhdGlvbjElMCMGA1UEAwwcU1NMLmNvbSBUTFMgUlNBIFJvb3QgQ0EgMjAyMjCC\n"
    "AiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoCggIBANCkCXJPQIgSYT41I57u9nTP\n"
    "L3tYPc48DRAokC+X94xI2KDYJbFMsBFMF3NQ0CJKY7uB0ylu1bUJPiYYf7ISf5OY\n"
    "t6/wNr/y7hienDtSxUcZXXTzZGbVXcdotL8bHAajvI9AI7YexoS9UcQbOcGV0ins\n"
    "S657Lb85/bRi3pZ7QcacoOAGcvvwB5cJOYF0r/c0WRFXCsJbwST0MXMwgsadugL3\n"
    "PnxEX4MN8/HdIGkWCVDi1FW24IBydm5MR7d1VVm0U3TZlMZBrViKMWYPHqIbKUBO\n"
    "L9975hYsLfy/7PO0+r4Y9ptJ1O4Fbtk085zx7AGL0SDGD6C1vBdOSHtRwvzpXGk3\n"
    "R2azaPgVKPC506QVzFpPulJwoxJF3ca6TvvC0PeoUidtbnm1jPx7jMEWTO6Af77w\n"
    "dr5BUxIzrlo4QqvXDz5BjXYHMtWrifZOZ9mxQnUjbvPNQrL8VfVThxc7wDNY8VLS\n"
    "+YCk8OjwO4s4zKTGkH8PnP2L0aPP2oOnaclQNtVcBdIKQXTbYxE3waWglksejBYS\n"
    "d66UNHsef8JmAOSqg+qKkK3ONkRN0VHpvB/zagX9wHQfJRlAUW7qglFA35u5CCoG\n"
    "AtUjHBPW6dvbxrB6y3snm/vg1UYk7RBLY0ulBY+6uB0rpvqR4pJSvezrZ5dtmi2f\n"
    "gTIFZzL7SAg/2SW4BCUvAgMBAAGjYzBhMA8GA1UdEwEB/wQFMAMBAf8wHwYDVR0j\n"
    "BBgwFoAU+y437uOEeicuzRk1sTN8/9REQrkwHQYDVR0OBBYEFPsuN+7jhHonLs0Z\n"
    "NbEzfP/UREK5MA4GA1UdDwEB/wQEAwIBhjANBgkqhkiG9w0BAQsFAAOCAgEAjYlt\n"
    "hEUY8U+zoO9opMAdrDC8Z2awms22qyIZZtM7QbUQnRC6cm4pJCAcAZli05bg4vsM\n"
    "QtfhWsSWTVTNj8pDU/0quOr4ZcoBwq1gaAafORpR2eCNJvkLTqVTJXojpBzOCBvf\n"
    "R4iyrT7gJ4eLSYwfqUdYe5byiB0YrrPRpgqU+tvT5TgKa3kSM/tKWTcWQA673vWJ\n"
    "DPFs0/dRa1419dvAJuoSc06pkZCmF8NsLzjUo3KUQyxi4U5cMj29TH0ZR6LDSeeW\n"
    "P4+a0zvkEdiLA9z2tmBVGKaBUfPhqBVq6+AL8BQx1rmMRTqoENjwuSfr98t67wVy\n"
    "lrXEj5ZzxOhWc5y8aVFjvO9nHEMaX3cZHxj4HCUp+UmZKbaSPaKDN7EgkaibMOlq\n"
    "bLQjk2UEqxHzDh1TJElTHaE/nUiSEeJ9DU/1172iWD54nR4fK/4huxoTtrEoZP2w\n"
    "AgDHbICivRZQIA9ygV/MlP+7mea6kMvq+cYMwq7FGc4zoWtcu358NFcXrfA/rs3q\n"
    "r5nsLFR+jM4uElZI7xc7P0peYNLcdDa8pUNjyw9bowJWCZ4kLOGGgYz+qxcs+sji\n"
    "Mho6/4UIyYOf8kpIEFR3N+2ivEC+5BB09+Rbu7nzifmPQdjH5FCQNYA+HLhNkNPU\n"
    "98OwoX6EyneSMSy4kLGCenROmxMmtNVQZlR4rmA=\n"
    "-----END CERTIFICATE-----\n"
    ;
struct TlsConn {
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt ca;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    int sock;
    int ready;
};
static int TlsBioSend(void *ctx, const unsigned char *buf, size_t len)
{
    int s = *(int *)ctx;
    ssize_t n = send(s, buf, len, 0);
    if (n < 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return (int)n;
}
static int TlsBioRecv(void *ctx, unsigned char *buf, size_t len)
{
    int s = *(int *)ctx;
    ssize_t n = recv(s, buf, len, 0);
    if (n < 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return (int)n;
}
static void TlsClose(struct TlsConn *t)
{
    if (t->ready) {
        mbedtls_ssl_close_notify(&t->ssl);
    }
    mbedtls_ssl_free(&t->ssl);
    mbedtls_ssl_config_free(&t->conf);
    mbedtls_x509_crt_free(&t->ca);
    mbedtls_ctr_drbg_free(&t->drbg);
    mbedtls_entropy_free(&t->entropy);
    t->ready = 0;
}
/* returns 0 on a verified handshake, negative mbedtls error otherwise */
static int TlsOpen(struct TlsConn *t, int sock, const char *host)
{
    int ret;
    static const char *pers = "cybermode-v16";
    memset(t, 0, sizeof(*t));
    t->sock = sock;
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    mbedtls_x509_crt_init(&t->ca);
    mbedtls_entropy_init(&t->entropy);
    mbedtls_ctr_drbg_init(&t->drbg);
    ret = mbedtls_ctr_drbg_seed(&t->drbg, mbedtls_entropy_func, &t->entropy,
                                (const unsigned char *)pers, strlen(pers));
    if (ret != 0) return ret;
    ret = mbedtls_x509_crt_parse(&t->ca, (const unsigned char *)kCaRootsPem,
                                 sizeof(kCaRootsPem));
    if (ret < 0) return ret;
    ret = mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) return ret;
    mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&t->conf, &t->ca, NULL);
    mbedtls_ssl_conf_rng(&t->conf, mbedtls_ctr_drbg_random, &t->drbg);
    ret = mbedtls_ssl_setup(&t->ssl, &t->conf);
    if (ret != 0) return ret;
    ret = mbedtls_ssl_set_hostname(&t->ssl, host);
    if (ret != 0) return ret;
    mbedtls_ssl_set_bio(&t->ssl, &t->sock, TlsBioSend, TlsBioRecv, NULL);
    while ((ret = mbedtls_ssl_handshake(&t->ssl)) != 0) {
        if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
            return ret;
        }
    }
    if (mbedtls_ssl_get_verify_result(&t->ssl) != 0) {
        return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
    }
    t->ready = 1;
    return 0;
}
static int TlsWriteAll(struct TlsConn *t, const char *buf, int len)
{
    int sent = 0;
    while (sent < len) {
        int n = mbedtls_ssl_write(&t->ssl, (const unsigned char *)buf + sent,
                                  (size_t)(len - sent));
        if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (n <= 0) return -1;
        sent += n;
    }
    return sent;
}
static int TlsRead(struct TlsConn *t, char *buf, int len)
{
    for (;;) {
        int n = mbedtls_ssl_read(&t->ssl, (unsigned char *)buf, (size_t)len);
        if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
        return n;
    }
}
#endif /* CYBERMODE_TLS */

/* fetch http(s)://host[:port]/path into a malloc'd buffer (caller frees).
 * Follows up to 3 redirects. Returns HTTP status or -1, sets *err. */
static int HttpFetch(const char *url, char **bodyOut, int *bodyLen, char *err, int errLen)
{
    char cur[256];
    int hop;
    *bodyOut = NULL;
    *bodyLen = 0;
    snprintf(cur, sizeof(cur), "%.255s", url);
    for (hop = 0; hop < 4; hop++) {
        char host[128];
        char path[192];
        int port = 80;
        const char *p;
        const char *slash;
        struct in_addr ip;
        int s;
        char req[512];
        char *resp = NULL;
        int respLen = 0;
        int respCap = 0;
        int status = 0;
        char *hdrEnd;
        int useTls = 0;
        if (strncmp(cur, "https://", 8) == 0) {
            useTls = 1;
            port = 443;
            p = cur + 8;
        } else if (strncmp(cur, "http://", 7) == 0) {
            p = cur + 7;
        } else {
            snprintf(err, (size_t)errLen, "only http:// and https:// urls are supported");
            return -1;
        }
        slash = strchr(p, '/');
        {
            int hlen = slash != NULL ? (int)(slash - p) : (int)strlen(p);
            char *colon;
            if (hlen <= 0 || hlen >= (int)sizeof(host)) {
                snprintf(err, (size_t)errLen, "bad host in url");
                return -1;
            }
            memcpy(host, p, (size_t)hlen);
            host[hlen] = '\0';
            colon = strchr(host, ':');
            if (colon != NULL) {
                port = atoi(colon + 1);
                *colon = '\0';
                if (port <= 0 || port > 65535) port = useTls ? 443 : 80;
            }
        }
        snprintf(path, sizeof(path), "%s", slash != NULL ? slash : "/");
        if (!DnsResolve(host, &ip)) {
            snprintf(err, (size_t)errLen, "dns failed for %s (no network?)", host);
            return -1;
        }
        s = TcpConnectTimeout(ip, port, 8);
        if (s < 0) {
            snprintf(err, (size_t)errLen, "connect failed to %s:%d", host, port);
            return -1;
        }
        snprintf(req, sizeof(req),
                 "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Cybermode/16\r\n"
                 "Accept: text/html,text/plain,*/*\r\nConnection: close\r\n\r\n",
                 path, host);
#ifdef CYBERMODE_TLS
        {
            struct TlsConn tls;
            int tlsOn = 0;
            if (useTls) {
                int tr = TlsOpen(&tls, s, host);
                if (tr != 0) {
                    char msg[64] = "";
                    mbedtls_strerror(tr, msg, sizeof(msg));
                    snprintf(err, (size_t)errLen, "tls failed for %s: %s (%d)",
                             host, msg, tr);
                    TlsClose(&tls);
                    close(s);
                    printf("cybermode: tls handshake %s result=failed err=%d\n",
                           host, tr);
                    return -1;
                }
                tlsOn = 1;
                g_netTlsUsed = 1;
                printf("cybermode: tls handshake %s result=verified\n", host);
            }
            if ((tlsOn ? TlsWriteAll(&tls, req, (int)strlen(req))
                       : (int)send(s, req, strlen(req), 0)) < 0) {
                if (tlsOn) TlsClose(&tls);
                close(s);
                snprintf(err, (size_t)errLen, "send failed");
                return -1;
            }
            for (;;) {
                ssize_t r;
                if (respLen + 4096 + 1 > respCap) {
                    char *nb;
                    respCap = respCap == 0 ? 16384 : respCap * 2;
                    if (respCap > 262144) break;
                    nb = realloc(resp, (size_t)respCap);
                    if (nb == NULL) break;
                    resp = nb;
                }
                r = tlsOn ? TlsRead(&tls, resp + respLen, respCap - respLen - 1)
                          : recv(s, resp + respLen, (size_t)(respCap - respLen - 1), 0);
                if (r <= 0) break;
                respLen += (int)r;
                if (respLen >= 200000) break;
            }
            if (tlsOn) TlsClose(&tls);
        }
#else
        if (useTls) {
            close(s);
            snprintf(err, (size_t)errLen,
                     "https needs the mbedtls build (not in host preview)");
            return -2;
        }
        if (send(s, req, strlen(req), 0) < 0) {
            close(s);
            snprintf(err, (size_t)errLen, "send failed");
            return -1;
        }
        for (;;) {
            ssize_t r;
            if (respLen + 4096 + 1 > respCap) {
                char *nb;
                respCap = respCap == 0 ? 16384 : respCap * 2;
                if (respCap > 262144) break;
                nb = realloc(resp, (size_t)respCap);
                if (nb == NULL) break;
                resp = nb;
            }
            r = recv(s, resp + respLen, (size_t)(respCap - respLen - 1), 0);
            if (r <= 0) break;
            respLen += (int)r;
            if (respLen >= 200000) break;
        }
#endif
        close(s);
        if (resp == NULL || respLen == 0) {
            free(resp);
            snprintf(err, (size_t)errLen, "empty reply from %s", host);
            return -1;
        }
        resp[respLen] = '\0';
        {
            char *sp = strchr(resp, ' ');
            status = sp != NULL ? atoi(sp + 1) : 0;
        }
        hdrEnd = strstr(resp, "\r\n\r\n");
        if ((status == 301 || status == 302 || status == 307 || status == 308) &&
            hdrEnd != NULL) {
            char *loc = strstr(resp, "\nLocation:");
            if (loc == NULL) loc = strstr(resp, "\nlocation:");
            if (loc != NULL && loc < hdrEnd) {
                char next[256];
                int i = 0;
                loc += 10;
                while (*loc == ' ') loc++;
                while (loc[i] != '\0' && loc[i] != '\r' && loc[i] != '\n' &&
                       i < (int)sizeof(next) - 1) {
                    next[i] = loc[i];
                    i++;
                }
                next[i] = '\0';
                free(resp);
                if (next[0] == '/') {
                    snprintf(cur, sizeof(cur), "%s://%s:%d%.150s", useTls ? "https" : "http", host, port, next);
                } else {
                    snprintf(cur, sizeof(cur), "%.255s", next);
                }
                continue;
            }
        }
        if (hdrEnd != NULL) {
            int blen = respLen - (int)(hdrEnd + 4 - resp);
            char *body = malloc((size_t)blen + 1);
            if (body == NULL) {
                free(resp);
                snprintf(err, (size_t)errLen, "out of memory");
                return -1;
            }
            /* minimal chunked decoding */
            if (strstr(resp, "chunked") != NULL && strstr(resp, "chunked") < hdrEnd) {
                char *src = hdrEnd + 4;
                char *dst = body;
                char *end = resp + respLen;
                while (src < end) {
                    long chunk = strtol(src, &src, 16);
                    if (chunk <= 0) break;
                    while (src < end && (*src == '\r' || *src == '\n')) src++;
                    if (src + chunk > end) chunk = end - src;
                    memcpy(dst, src, (size_t)chunk);
                    dst += chunk;
                    src += chunk;
                    while (src < end && (*src == '\r' || *src == '\n')) src++;
                }
                *dst = '\0';
                *bodyLen = (int)(dst - body);
            } else {
                memcpy(body, hdrEnd + 4, (size_t)blen);
                body[blen] = '\0';
                *bodyLen = blen;
            }
            *bodyOut = body;
        } else {
            *bodyOut = resp;
            *bodyLen = respLen;
            resp = NULL;
        }
        free(resp);
        snprintf(g_netIp, sizeof(g_netIp), "%s", inet_ntoa(ip));
        return status;
    }
    snprintf(err, (size_t)errLen, "too many redirects");
    return -1;
}

/* strip html to readable text lines in g_netOut */
static void HtmlToLines(const char *html)
{
    static char text[32768];
    int t = 0;
    const char *p = html;
    int inTag = 0;
    int skip = 0; /* inside script/style */
    while (*p != '\0' && t < (int)sizeof(text) - 2) {
        if (*p == '<') {
            if (StrnCaseCmp(p, "<script", 7) == 0 || StrnCaseCmp(p, "<style", 6) == 0) {
                skip = 1;
            } else if (StrnCaseCmp(p, "</script", 8) == 0 ||
                       StrnCaseCmp(p, "</style", 7) == 0) {
                skip = 0;
            } else if (!skip &&
                       (StrnCaseCmp(p, "<p", 2) == 0 || StrnCaseCmp(p, "<br", 3) == 0 ||
                        StrnCaseCmp(p, "<li", 3) == 0 || StrnCaseCmp(p, "<h", 2) == 0 ||
                        StrnCaseCmp(p, "<div", 4) == 0 || StrnCaseCmp(p, "<tr", 3) == 0)) {
                if (t > 0 && text[t - 1] != '\n') text[t++] = '\n';
            }
            inTag = 1;
            p++;
            continue;
        }
        if (*p == '>') {
            inTag = 0;
            p++;
            continue;
        }
        if (inTag || skip) {
            p++;
            continue;
        }
        if (*p == '&') {
            if (strncmp(p, "&amp;", 5) == 0) { text[t++] = '&'; p += 5; continue; }
            if (strncmp(p, "&lt;", 4) == 0) { text[t++] = '<'; p += 4; continue; }
            if (strncmp(p, "&gt;", 4) == 0) { text[t++] = '>'; p += 4; continue; }
            if (strncmp(p, "&quot;", 6) == 0) { text[t++] = '"'; p += 6; continue; }
            if (strncmp(p, "&nbsp;", 6) == 0) { text[t++] = ' '; p += 6; continue; }
            if (strncmp(p, "&#39;", 5) == 0) { text[t++] = '\''; p += 5; continue; }
        }
        if ((unsigned char)*p >= 32 && (unsigned char)*p < 127) {
            text[t++] = *p;
        } else if (*p == '\n' || *p == '\t' || *p == '\r') {
            text[t++] = ' ';
        }
        p++;
    }
    text[t] = '\0';
    {
        char *save = NULL;
        char *line = strtok_r(text, "\n", &save);
        while (line != NULL && g_netOutCount < NET_OUT_LINES) {
            while (*line == ' ') line++;
            if (*line != '\0') NetOutWrap(line);
            line = strtok_r(NULL, "\n", &save);
        }
    }
    if (g_netOutCount == 0) NetOutLine("(page had no readable text)");
}

static void *NetWorker(void *arg)
{
    char *body = NULL;
    int bodyLen = 0;
    char err[128] = "";
    int status;
    (void)arg;
    g_netOutCount = 0;
    g_netTlsUsed = 0;
    status = HttpFetch(g_netUrl, &body, &bodyLen, err, sizeof(err));
    if (status < 0) {
        snprintf(g_netStatus, sizeof(g_netStatus), "error: %.80s", err);
        NetOutLine(g_netStatus);
        if (status == -2) {
            NetOutLine("this build has no tls; the device build does.");
        }
        printf("cybermode: net fetch %s result=error %s\n", g_netUrl, err);
    } else {
        snprintf(g_netStatus, sizeof(g_netStatus), "%s %d - %d bytes from %s",
                 g_netTlsUsed ? "https" : "http", status, bodyLen, g_netIp);
        printf("cybermode: net fetch %s result=%s-%d bytes=%d\n",
               g_netUrl, g_netTlsUsed ? "https" : "http", status, bodyLen);
        g_netUp = 1;
        if (g_netKind == 3) {
            /* cypkg index: save raw body for the main thread to parse */
            FILE *f = fopen(STORAGE_DIR "/cypkg-index.txt", "w");
            if (f != NULL && body != NULL) {
                fwrite(body, 1, (size_t)bodyLen, f);
                fflush(f);
                fsync(fileno(f));
                fclose(f);
            }
            NetOutLine(g_netStatus);
        } else if (body != NULL && strchr(body, '<') != NULL) {
            HtmlToLines(body);
        } else if (body != NULL) {
            char *save = NULL;
            char *line = strtok_r(body, "\n", &save);
            while (line != NULL && g_netOutCount < NET_OUT_LINES) {
                line[strcspn(line, "\r")] = '\0';
                if (line[0] != '\0') NetOutWrap(line);
                line = strtok_r(NULL, "\n", &save);
            }
        }
    }
    free(body);
    g_netDone = 1;
    g_netBusy = 0;
    return NULL;
}

static int NetStartFetch(int kind, const char *url)
{
    pthread_t th;
    if (g_netBusy) return 0;
    snprintf(g_netUrl, sizeof(g_netUrl), "%.191s", url);
    g_netKind = kind;
    g_netDone = 0;
    g_netBusy = 1;
    snprintf(g_netStatus, sizeof(g_netStatus), "loading %.80s ...", url);
    if (pthread_create(&th, NULL, NetWorker, NULL) != 0) {
        g_netBusy = 0;
        return 0;
    }
    pthread_detach(th);
    return 1;
}


/* ================= V15 apps: Terminal, Browser, Calendar, Tasks =================
 * All four are built into this process. The terminal is a Unix-style command
 * console over the real local filesystem (/storage/data and /proc), not a
 * system shell: there is no exec in this image, so commands are implemented
 * here against the same POSIX calls Files already proves. su switches the
 * session prompt only; the uid never changes and the console says so.
 * The browser renders local cybermode:// pages; this image has no network
 * interface, so http(s) addresses get an explicit offline page. */

#define TERM_LINES 96
#define TERM_COLS 72
static char g_term[TERM_LINES][TERM_COLS + 1];
static int g_termCount = 0;
static char g_termInput[TERM_COLS + 1] = "";
static int g_termInputLen = 0;
static char g_termCwd[96] = STORAGE_DIR;
static int g_termRoot = 0;
static int g_termScroll = 0;
static char g_termHist[16][TERM_COLS + 1];
static int g_termHistCount = 0;
static int g_termHistPos = -1;

static void TermPrint(const char *line)
{
    int i;
    if (g_termCount >= TERM_LINES) {
        for (i = 1; i < TERM_LINES; i++) {
            snprintf(g_term[i - 1], TERM_COLS + 1, "%s", g_term[i]);
        }
        g_termCount = TERM_LINES - 1;
    }
    snprintf(g_term[g_termCount], TERM_COLS + 1, "%.72s", line);
    g_termCount++;
    g_termScroll = 0;
}
static void TermPrintf(const char *fmt, const char *a, const char *b)
{
    char buf[160];
    snprintf(buf, sizeof(buf), fmt, a, b);
    TermPrint(buf);
}
static void TermWelcome(void)
{
    if (g_termCount > 0) return;
    TermPrint("cybermode console - unix commands, posix files and network");
    TermPrint("built-in interpreter on liteos-a posix. type help.");
    TermPrint("");
}

/* package registry: one installed package name per line, saved like settings */
#define PKG_PATH STORAGE_DIR "/packages.txt"
struct Pkg { const char *name; const char *ver; const char *desc; };
static const struct Pkg kPkgs[] = {
    {"hello-notes", "1.0", "Sample notes and templates"},
    {"theme-pack", "1.2", "Extra accent themes (data)"},
    {"wallpapers", "1.0", "Wallpaper data bundle"},
    {"hap-tools", "0.9", "HAP package inspector data"},
    {"unix-utils", "1.4", "Extra console command data"},
    {"calendar-data", "1.0", "Holiday calendar data"},
};
#define PKG_COUNT 6
static int PkgInstalled(const char *name)
{
    FILE *f = fopen(PKG_PATH, "r");
    char line[64];
    int found = 0;
    if (f == NULL) return 0;
    while (fgets(line, sizeof(line), f) != NULL) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, name) == 0) found = 1;
    }
    fclose(f);
    return found;
}
static void PkgSaveRegistry(const char *skip)
{
    /* rewrite registry keeping every installed package except `skip` */
    char keep[PKG_COUNT][32];
    int n = 0;
    int i;
    FILE *f;
    for (i = 0; i < PKG_COUNT; i++) {
        if (PkgInstalled(kPkgs[i].name) &&
            (skip == NULL || strcmp(skip, kPkgs[i].name) != 0)) {
            snprintf(keep[n], sizeof(keep[n]), "%s", kPkgs[i].name);
            n++;
        }
    }
    f = fopen(PKG_PATH, "w");
    if (f == NULL) return;
    for (i = 0; i < n; i++) {
        fprintf(f, "%s\n", keep[i]);
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}
static const struct Pkg *PkgFind(const char *name)
{
    int i;
    for (i = 0; i < PKG_COUNT; i++) {
        if (strcmp(kPkgs[i].name, name) == 0) return &kPkgs[i];
    }
    return NULL;
}
/* remote index fetched by `cypkg update`: one package per line,
 * "name version description..." in /storage/data/cypkg-index.txt */
#define PKG_INDEX_PATH STORAGE_DIR "/cypkg-index.txt"
#define PKG_REPO_PATH STORAGE_DIR "/cypkg-repo.txt"
#define PKG_REPO_DEFAULT \
    "https://raw.githubusercontent.com/yousefyaser222015-bit/cybermode/" \
    "cybermode-gui-v16/ohos-small-arm/cypkg-index.txt"
static int PkgRemoteFind(const char *name, char *ver, int verLen, char *desc, int descLen)
{
    FILE *f = fopen(PKG_INDEX_PATH, "r");
    char line[192];
    int found = 0;
    if (f == NULL) return 0;
    while (fgets(line, sizeof(line), f) != NULL) {
        char n[48], v[24];
        int used = 0;
        if (sscanf(line, "%47s %23s %n", n, v, &used) < 2) continue;
        if (strcmp(n, name) == 0) {
            snprintf(ver, (size_t)verLen, "%s", v);
            snprintf(desc, (size_t)descLen, "%.90s", line + used);
            desc[strcspn(desc, "\r\n")] = '\0';
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}
static void PkgRepoUrl(char *out, int len)
{
    FILE *f = fopen(PKG_REPO_PATH, "r");
    if (f != NULL) {
        if (fgets(out, len, f) != NULL) {
            out[strcspn(out, "\r\n")] = '\0';
            fclose(f);
            if (out[0] != '\0') return;
        } else {
            fclose(f);
        }
    }
    snprintf(out, (size_t)len, "%s", PKG_REPO_DEFAULT);
}
static int PkgInstallOne(const char *name, const char *ver, const char *desc,
                         const char *source)
{
    FILE *f;
    char manifest[128];
    FILE *m;
    if (PkgInstalled(name)) return 0;
    f = fopen(PKG_PATH, "a");
    if (f != NULL) {
        fprintf(f, "%s\n", name);
        fflush(f);
        fsync(fileno(f));
        fclose(f);
    }
    snprintf(manifest, sizeof(manifest), "%s/pkg-%s.txt", STORAGE_DIR, name);
    m = fopen(manifest, "w");
    if (m != NULL) {
        fprintf(m, "package %s\nversion %s\n%s\nsource %s\n", name, ver, desc, source);
        fflush(m);
        fsync(fileno(m));
        fclose(m);
    }
    return 1;
}
/* cypkg doctor/fix: verify storage paths, registry and manifests, and
 * repair what is repairable from the terminal itself. */
static void CypkgDoctor(int fix)
{
    struct stat st;
    int problems = 0;
    int repaired = 0;
    int i;
    char buf[160];
    if (stat(STORAGE_DIR, &st) != 0 || !S_ISDIR(st.st_mode)) {
        TermPrint("doctor: storage dir missing");
        problems++;
        if (fix && mkdir(STORAGE_DIR, 0755) == 0) repaired++;
    } else {
        TermPrint("doctor: storage dir ok");
    }
    {
        FILE *f = fopen(PKG_PATH, "r");
        if (f == NULL) {
            TermPrint("doctor: registry missing (no packages yet)");
            if (fix) {
                f = fopen(PKG_PATH, "w");
                if (f != NULL) { fclose(f); repaired++; }
            }
        } else {
            char line[64];
            int stale = 0;
            while (fgets(line, sizeof(line), f) != NULL) {
                char manifest[128];
                line[strcspn(line, "\r\n")] = '\0';
                if (line[0] == '\0') continue;
                snprintf(manifest, sizeof(manifest), "%s/pkg-%s.txt",
                         STORAGE_DIR, line);
                if (stat(manifest, &st) != 0) {
                    snprintf(buf, sizeof(buf), "doctor: %s installed, manifest missing",
                             line);
                    TermPrint(buf);
                    problems++;
                    stale++;
                    if (fix) {
                        char ver[24] = "?", desc[96] = "repaired manifest";
                        const struct Pkg *p = PkgFind(line);
                        FILE *m;
                        if (p != NULL) {
                            snprintf(ver, sizeof(ver), "%s", p->ver);
                            snprintf(desc, sizeof(desc), "%s", p->desc);
                        } else {
                            PkgRemoteFind(line, ver, sizeof(ver), desc, sizeof(desc));
                        }
                        m = fopen(manifest, "w");
                        if (m != NULL) {
                            fprintf(m, "package %s\nversion %s\n%s\nsource repaired\n",
                                    line, ver, desc);
                            fclose(m);
                            repaired++;
                        }
                    }
                }
            }
            fclose(f);
            if (stale == 0) TermPrint("doctor: registry and manifests ok");
        }
    }
    for (i = 0; i < PKG_COUNT; i++) {
        (void)i;
    }
    if (stat(PKG_INDEX_PATH, &st) == 0) {
        snprintf(buf, sizeof(buf), "doctor: remote index present (%lu bytes)",
                 (unsigned long)st.st_size);
        TermPrint(buf);
    } else {
        TermPrint("doctor: no remote index yet - run: cypkg update");
    }
    {
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        if (s >= 0) {
            TermPrint("doctor: posix sockets available (lwIP)");
            close(s);
        } else {
            TermPrint("doctor: sockets unavailable - attach virtio-net in qemu");
            problems++;
        }
    }
    snprintf(buf, sizeof(buf), "doctor: %d problem(s)%s%d repaired",
             problems, fix ? ", " : " - run cypkg fix, ", repaired);
    TermPrint(buf);
    printf("cybermode: cypkg %s problems=%d repaired=%d\n",
           fix ? "fix" : "doctor", problems, repaired);
}
static void Cypkg(const char *arg1, const char *arg2)
{
    int i;
    char buf[192];
    if (arg1 == NULL || strcmp(arg1, "list") == 0) {
        FILE *f;
        TermPrint("cypkg - local bundles plus remote index (data, not native code)");
        for (i = 0; i < PKG_COUNT; i++) {
            snprintf(buf, sizeof(buf), "  %-14s %-5s %s %s", kPkgs[i].name, kPkgs[i].ver,
                     PkgInstalled(kPkgs[i].name) ? "[installed]" : "           ",
                     kPkgs[i].desc);
            TermPrint(buf);
        }
        f = fopen(PKG_INDEX_PATH, "r");
        if (f != NULL) {
            char line[192];
            while (fgets(line, sizeof(line), f) != NULL) {
                char n[48], v[24];
                int used = 0;
                if (sscanf(line, "%47s %23s %n", n, v, &used) < 2) continue;
                if (PkgFind(n) != NULL) continue;
                line[strcspn(line, "\r\n")] = '\0';
                snprintf(buf, sizeof(buf), "  %-14s %-5s %s %.60s", n, v,
                         PkgInstalled(n) ? "[installed]" : "[remote]   ",
                         line + used);
                TermPrint(buf);
            }
            fclose(f);
        } else {
            TermPrint("  (no remote index - run: cypkg update)");
        }
        printf("cybermode: cypkg list\n");
    } else if (strcmp(arg1, "update") == 0) {
        char url[224];
        if (arg2 != NULL) {
            snprintf(url, sizeof(url), "%.220s", arg2);
        } else {
            PkgRepoUrl(url, sizeof(url));
        }
        if (NetStartFetch(3, url)) {
            TermPrintf("cypkg: fetching index from %s", url, "");
            TermPrint("cypkg: downloading in background...");
        } else {
            TermPrint("cypkg: network busy, wait for the current fetch");
        }
        printf("cybermode: cypkg update start %s\n", url);
    } else if (strcmp(arg1, "repo") == 0) {
        if (arg2 == NULL) {
            char url[224];
            PkgRepoUrl(url, sizeof(url));
            TermPrintf("cypkg repo: %s", url, "");
        } else {
            FILE *f = fopen(PKG_REPO_PATH, "w");
            if (f != NULL) {
                fprintf(f, "%s\n", arg2);
                fflush(f);
                fsync(fileno(f));
                fclose(f);
            }
            TermPrintf("cypkg repo set to %s", arg2, "");
            printf("cybermode: cypkg repo %s\n", arg2);
        }
    } else if (strcmp(arg1, "doctor") == 0) {
        CypkgDoctor(0);
    } else if (strcmp(arg1, "fix") == 0) {
        CypkgDoctor(1);
    } else if (strcmp(arg1, "info") == 0 && arg2 != NULL) {
        const struct Pkg *p = PkgFind(arg2);
        char ver[24], desc[96];
        if (p != NULL) {
            snprintf(buf, sizeof(buf), "%s %s - %s", p->name, p->ver, p->desc);
            TermPrint(buf);
            TermPrint(PkgInstalled(p->name) ? "status: installed (local data)"
                                            : "status: not installed");
        } else if (PkgRemoteFind(arg2, ver, sizeof(ver), desc, sizeof(desc))) {
            snprintf(buf, sizeof(buf), "%s %s - %s", arg2, ver, desc);
            TermPrint(buf);
            TermPrint(PkgInstalled(arg2) ? "status: installed (remote index)"
                                         : "status: available in remote index");
        } else {
            TermPrintf("cypkg: no such package: %s", arg2, "");
        }
    } else if (strcmp(arg1, "install") == 0 && arg2 != NULL) {
        const struct Pkg *p = PkgFind(arg2);
        char ver[24], desc[96];
        if (PkgInstalled(arg2)) {
            TermPrintf("%s is already installed", arg2, "");
        } else if (p != NULL) {
            PkgInstallOne(p->name, p->ver, p->desc, "local");
            snprintf(buf, sizeof(buf), "installed %s %s (local data bundle)",
                     p->name, p->ver);
            TermPrint(buf);
            printf("cybermode: cypkg install %s result=local-only\n", p->name);
        } else if (PkgRemoteFind(arg2, ver, sizeof(ver), desc, sizeof(desc))) {
            PkgInstallOne(arg2, ver, desc, "remote-index");
            snprintf(buf, sizeof(buf), "installed %s %s (from remote index)",
                     arg2, ver);
            TermPrint(buf);
            printf("cybermode: cypkg install %s result=remote-index\n", arg2);
        } else {
            TermPrintf("cypkg: no such package: %s (try cypkg update)", arg2, "");
            printf("cybermode: cypkg install %s result=unknown\n", arg2);
        }
    } else if (strcmp(arg1, "remove") == 0 && arg2 != NULL) {
        if (!PkgInstalled(arg2)) {
            TermPrintf("cypkg: not installed: %s", arg2, "");
        } else {
            char manifest[128];
            /* keep registry entries that are not local or remote known */
            FILE *f = fopen(PKG_PATH, "r");
            char keep[32][48];
            int n = 0;
            if (f != NULL) {
                char line[64];
                while (fgets(line, sizeof(line), f) != NULL && n < 32) {
                    line[strcspn(line, "\r\n")] = '\0';
                    if (line[0] != '\0' && strcmp(line, arg2) != 0) {
                        snprintf(keep[n], sizeof(keep[n]), "%.47s", line);
                        n++;
                    }
                }
                fclose(f);
            }
            f = fopen(PKG_PATH, "w");
            if (f != NULL) {
                for (i = 0; i < n; i++) fprintf(f, "%s\n", keep[i]);
                fflush(f);
                fsync(fileno(f));
                fclose(f);
            }
            snprintf(manifest, sizeof(manifest), "%s/pkg-%s.txt", STORAGE_DIR, arg2);
            unlink(manifest);
            TermPrintf("removed %s", arg2, "");
            printf("cybermode: cypkg remove %s\n", arg2);
        }
    } else {
        TermPrint("usage: cypkg list|update|repo|doctor|fix");
        TermPrint("       cypkg info|install|remove <pkg>");
    }
}


static int TermResolveMode(const char *arg, char *out, size_t len, int readOnly)
{
    /* writes stay inside the storage jail; reads may also enter the
     * read-only system apps folder (/system/apps). Returns 0 on escape. */
    char tmp[160];
    if (arg == NULL || arg[0] == '\0' || strcmp(arg, "~") == 0) {
        snprintf(out, len, "%s", STORAGE_DIR);
        return 1;
    }
    if (readOnly && strncmp(arg, "/system/apps", 12) == 0 &&
        (arg[12] == '\0' || arg[12] == '/')) {
        snprintf(tmp, sizeof(tmp), "%s%s", g_systemAppsDir, arg + 12);
    } else if (arg[0] == '/') {
        snprintf(tmp, sizeof(tmp), "%s", arg);
    } else {
        snprintf(tmp, sizeof(tmp), "%s/%s", g_termCwd, arg);
    }
    /* collapse .. and . segments textually */
    {
        char parts[16][64];
        int n = 0;
        char *save = NULL;
        char *tok = strtok_r(tmp, "/", &save);
        int i;
        size_t used = 0;
        while (tok != NULL && n < 16) {
            if (strcmp(tok, "..") == 0) {
                if (n > 0) n--;
            } else if (strcmp(tok, ".") != 0) {
                snprintf(parts[n], sizeof(parts[n]), "%.63s", tok);
                n++;
            }
            tok = strtok_r(NULL, "/", &save);
        }
        out[0] = '\0';
        for (i = 0; i < n; i++) {
            int w = snprintf(out + used, len - used, "/%s", parts[i]);
            if (w < 0) break;
            used += (size_t)w;
            if (used >= len) break;
        }
        if (out[0] == '\0') snprintf(out, len, "/");
    }
    {
        size_t sl = strlen(STORAGE_DIR);
        size_t al = strlen(g_systemAppsDir);
        if (strncmp(out, STORAGE_DIR, sl) == 0 &&
            (out[sl] == '\0' || out[sl] == '/')) {
            return 1;
        }
        return readOnly && strncmp(out, g_systemAppsDir, al) == 0 &&
               (out[al] == '\0' || out[al] == '/');
    }
}
static int TermResolve(const char *arg, char *out, size_t len)
{
    return TermResolveMode(arg, out, len, 0);
}
static int TermResolveRead(const char *arg, char *out, size_t len)
{
    return TermResolveMode(arg, out, len, 1);
}

static void TermLs(const char *arg)
{
    char path[160];
    DIR *d;
    struct dirent *e;
    int count = 0;
    char buf[128];
    if (!TermResolveRead(arg, path, sizeof(path))) {
        TermPrint("ls: outside the allowed folders");
        return;
    }
    d = opendir(path);
    if (d == NULL) {
        TermPrintf("ls: cannot open %s", path, "");
        return;
    }
    while ((e = readdir(d)) != NULL) {
        char full[224];
        struct stat st;
        if (e->d_name[0] == '.') continue;
        snprintf(full, sizeof(full), "%s/%.55s", path, e->d_name);
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            snprintf(buf, sizeof(buf), "  %-28s <dir>", e->d_name);
        } else if (stat(full, &st) == 0) {
            snprintf(buf, sizeof(buf), "  %-28s %lu B", e->d_name,
                     (unsigned long)st.st_size);
        } else {
            snprintf(buf, sizeof(buf), "  %s", e->d_name);
        }
        TermPrint(buf);
        count++;
    }
    closedir(d);
    if (count == 0) TermPrint("  (empty)");
    printf("cybermode: terminal ls entries=%d\n", count);
}
static void TermCat(const char *arg)
{
    char path[160];
    struct stat st;
    FILE *f;
    char line[128];
    int lines = 0;
    if (arg == NULL) {
        TermPrint("usage: cat <file>");
        return;
    }
    if (!TermResolveRead(arg, path, sizeof(path))) {
        TermPrint("cat: outside the allowed folders");
        return;
    }
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        TermPrintf("cat: not a regular file: %s", arg, "");
        return;
    }
    f = fopen(path, "r");
    if (f == NULL) {
        TermPrintf("cat: cannot open %s", arg, "");
        return;
    }
    while (lines < 40 && fgets(line, sizeof(line), f) != NULL) {
        size_t i;
        line[strcspn(line, "\r\n")] = '\0';
        for (i = 0; line[i] != '\0'; i++) {
            if ((unsigned char)line[i] < 32 || (unsigned char)line[i] > 126) line[i] = '?';
        }
        TermPrint(line);
        lines++;
    }
    fclose(f);
    if (lines >= 40) TermPrint("... (truncated at 40 lines)");
    printf("cybermode: terminal cat %s lines=%d\n", arg, lines);
}
static void TermPs(void)
{
    DIR *d = opendir("/proc");
    int shown = 0;
    int i;
    TermPrint("  pid  name");
    if (d != NULL) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL && shown < 12) {
            int numeric = e->d_name[0] >= '0' && e->d_name[0] <= '9';
            if (!numeric) continue;
            TermPrintf("  %-5s process", e->d_name, "");
            shown++;
        }
        closedir(d);
    }
    if (shown == 0) {
        TermPrint("     1  cybermode (desktop process)");
        for (i = 0; i < APP_COUNT; i++) {
            if (g_running[i]) {
                char buf[96];
                snprintf(buf, sizeof(buf), "  app  %s%s", kAppNames[i],
                         g_minimized[i] ? " (minimized)" : "");
                TermPrint(buf);
            }
        }
    }
}

/* ---- V15 unix commands on native POSIX calls ---- */
static void TermFileOp(const char *cmd, const char *arg1, const char *arg2)
{
    char path[160], path2[160];
    struct stat st;
    if (arg1 == NULL) {
        TermPrintf("usage: %s <path>", cmd, "");
        return;
    }
    if (!TermResolve(arg1, path, sizeof(path))) {
        TermPrintf("%s: outside the storage jail", cmd, "");
        return;
    }
    if (strcmp(cmd, "mkdir") == 0) {
        if (mkdir(path, 0755) == 0) TermPrintf("created directory %s", arg1, "");
        else TermPrintf("mkdir: cannot create %s", arg1, "");
    } else if (strcmp(cmd, "rmdir") == 0) {
        if (rmdir(path) == 0) TermPrintf("removed directory %s", arg1, "");
        else TermPrintf("rmdir: cannot remove %s", arg1, "");
    } else if (strcmp(cmd, "rm") == 0) {
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            TermPrint("rm: is a directory (use rmdir)");
        } else if (unlink(path) == 0) {
            TermPrintf("removed %s", arg1, "");
        } else {
            TermPrintf("rm: cannot remove %s", arg1, "");
        }
    } else if (strcmp(cmd, "touch") == 0) {
        FILE *f = fopen(path, "a");
        if (f != NULL) { fclose(f); TermPrintf("touched %s", arg1, ""); }
        else TermPrintf("touch: cannot create %s", arg1, "");
    } else if (strcmp(cmd, "cp") == 0 || strcmp(cmd, "mv") == 0) {
        if (arg2 == NULL || !TermResolve(arg2, path2, sizeof(path2))) {
            TermPrintf("usage: %s <src> <dst>", cmd, "");
            return;
        }
        if (strcmp(cmd, "mv") == 0) {
            if (rename(path, path2) == 0) TermPrintf("moved to %s", arg2, "");
            else TermPrintf("mv: cannot move %s", arg1, "");
        } else {
            FILE *in = fopen(path, "rb");
            FILE *out = in != NULL ? fopen(path2, "wb") : NULL;
            char buf[512];
            size_t r;
            if (in == NULL || out == NULL) {
                TermPrintf("cp: cannot copy %s", arg1, "");
            } else {
                while ((r = fread(buf, 1, sizeof(buf), in)) > 0) {
                    fwrite(buf, 1, r, out);
                }
                TermPrintf("copied to %s", arg2, "");
            }
            if (in != NULL) fclose(in);
            if (out != NULL) fclose(out);
        }
    }
    printf("cybermode: terminal %s %s\n", cmd, arg1);
}
static void TermHeadTail(const char *cmd, const char *arg)
{
    char path[160];
    FILE *f;
    char lines[64][128];
    int n = 0, i, start;
    if (arg == NULL || !TermResolveRead(arg, path, sizeof(path))) {
        TermPrintf("usage: %s <file>", cmd, "");
        return;
    }
    f = fopen(path, "r");
    if (f == NULL) {
        TermPrintf("%s: cannot open file", cmd, "");
        return;
    }
    while (fgets(lines[n % 64], 128, f) != NULL) {
        lines[n % 64][strcspn(lines[n % 64], "\r\n")] = '\0';
        n++;
        if (strcmp(cmd, "head") == 0 && n >= 10) break;
    }
    fclose(f);
    start = strcmp(cmd, "tail") == 0 && n > 10 ? n - 10 : 0;
    for (i = start; i < n && i < start + 10; i++) {
        TermPrint(lines[i % 64]);
    }
}
static void TermGrepWc(const char *cmd, const char *arg1, const char *arg2)
{
    char path[160];
    FILE *f;
    char line[192];
    long lines = 0, words = 0, bytes = 0;
    int hits = 0;
    const char *file = strcmp(cmd, "grep") == 0 ? arg2 : arg1;
    if (file == NULL || (strcmp(cmd, "grep") == 0 && arg1 == NULL) ||
        !TermResolveRead(file, path, sizeof(path))) {
        TermPrintf("usage: %s %s", cmd, strcmp(cmd, "grep") == 0 ? "<text> <file>" : "<file>");
        return;
    }
    f = fopen(path, "r");
    if (f == NULL) {
        TermPrintf("%s: cannot open file", cmd, "");
        return;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char *p;
        int inWord = 0;
        lines++;
        bytes += (long)strlen(line);
        for (p = line; *p != '\0'; p++) {
            if (*p == ' ' || *p == '\t' || *p == '\n') inWord = 0;
            else if (!inWord) { inWord = 1; words++; }
        }
        if (strcmp(cmd, "grep") == 0 && strstr(line, arg1) != NULL && hits < 12) {
            line[strcspn(line, "\r\n")] = '\0';
            TermPrint(line);
            hits++;
        }
    }
    fclose(f);
    if (strcmp(cmd, "wc") == 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "%ld lines %ld words %ld bytes %s",
                 lines, words, bytes, file);
        TermPrint(buf);
    } else if (hits == 0) {
        TermPrint("(no matches)");
    }
}
/* V16 unix additions: stat/file/hexdump/du/find, all bounded and
 * read-only outside the storage jail. */
static void TermStatFile(const char *cmd, const char *arg)
{
    char path[160];
    struct stat st;
    char buf[160];
    if (arg == NULL || !TermResolveRead(arg, path, sizeof(path)) ||
        stat(path, &st) != 0) {
        TermPrintf("usage: %s <path>", cmd, "");
        return;
    }
    if (strcmp(cmd, "file") == 0) {
        const char *kind = S_ISDIR(st.st_mode) ? "directory"
                           : IsCmapName(arg) ? "cmap cybermode app package (zip, read only)"
                           : IsHapName(arg) ? "hap package (zip, read only)"
                                            : "regular file";
        snprintf(buf, sizeof(buf), "%s: %s, %lu bytes", arg, kind,
                 (unsigned long)st.st_size);
        TermPrint(buf);
        printf("cybermode: terminal file %s kind=%s\n", arg,
               IsCmapName(arg) ? "cmap" : (IsHapName(arg) ? "hap" : "other"));
        return;
    }
    snprintf(buf, sizeof(buf), "%s: %s %lu bytes mode %o", arg,
             S_ISDIR(st.st_mode) ? "dir" : "file",
             (unsigned long)st.st_size, (unsigned)(st.st_mode & 0777));
    TermPrint(buf);
    printf("cybermode: terminal stat %s size=%lu\n", arg,
           (unsigned long)st.st_size);
}
static void TermHexdump(const char *arg)
{
    char path[160];
    FILE *f;
    unsigned char data[128];
    size_t n;
    size_t i;
    if (arg == NULL || !TermResolveRead(arg, path, sizeof(path)) ||
        (f = fopen(path, "rb")) == NULL) {
        TermPrint("usage: hexdump <file>");
        return;
    }
    n = fread(data, 1, sizeof(data), f);
    fclose(f);
    for (i = 0; i < n; i += 16) {
        char buf[96];
        int used = snprintf(buf, sizeof(buf), "%04lx  ", (unsigned long)i);
        size_t j;
        for (j = i; j < i + 16 && j < n; j++) {
            used += snprintf(buf + used, sizeof(buf) - used, "%02x ", data[j]);
        }
        TermPrint(buf);
    }
    if (n == 0) TermPrint("(empty file)");
    printf("cybermode: terminal hexdump %s bytes=%lu\n", arg, (unsigned long)n);
}
static long TermDuWalk(const char *path, int depth, int *files)
{
    DIR *d;
    struct dirent *e;
    long total = 0;
    if (depth > 4 || *files > 256) return 0;
    d = opendir(path);
    if (d == NULL) return 0;
    while ((e = readdir(d)) != NULL) {
        char full[224];
        struct stat st;
        if (e->d_name[0] == '.') continue;
        snprintf(full, sizeof(full), "%s/%.55s", path, e->d_name);
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            total += TermDuWalk(full, depth + 1, files);
        } else {
            total += (long)st.st_size;
            (*files)++;
        }
    }
    closedir(d);
    return total;
}
static void TermDuFind(const char *cmd, const char *arg)
{
    char path[160];
    char buf[160];
    if (!TermResolveRead(arg, path, sizeof(path))) {
        TermPrintf("usage: %s [path]", cmd, "");
        return;
    }
    if (strcmp(cmd, "du") == 0) {
        int files = 0;
        long total = TermDuWalk(path, 0, &files);
        snprintf(buf, sizeof(buf), "%ld bytes in %d files under %s",
                 total, files, path);
        TermPrint(buf);
        printf("cybermode: terminal du bytes=%ld files=%d\n", total, files);
        return;
    }
    /* find: bounded recursive listing */
    {
        int shown = 0;
        /* simple two-level walk keeps stack and output bounded */
        DIR *d = opendir(path);
        struct dirent *e;
        if (d == NULL) {
            TermPrintf("find: cannot open %s", path, "");
            return;
        }
        while ((e = readdir(d)) != NULL && shown < 32) {
            char full[224];
            struct stat st;
            if (e->d_name[0] == '.') continue;
            snprintf(full, sizeof(full), "%s/%.55s", path, e->d_name);
            TermPrint(full);
            shown++;
            if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
                DIR *d2 = opendir(full);
                struct dirent *e2;
                if (d2 != NULL) {
                    while ((e2 = readdir(d2)) != NULL && shown < 32) {
                        if (e2->d_name[0] == '.') continue;
                        snprintf(buf, sizeof(buf), "%.100s/%.40s", full, e2->d_name);
                        TermPrint(buf);
                        shown++;
                    }
                    closedir(d2);
                }
            }
        }
        closedir(d);
        printf("cybermode: terminal find shown=%d\n", shown);
    }
}
static void TermIfconfig(void)
{
    /* No struct ifreq/ioctl here: LiteOS-A's net/if.h leaves ifreq
     * incomplete. A UDP "connect" to the QEMU user-net gateway makes the
     * stack pick the outgoing interface; getsockname then reveals the
     * local address POSIX-style, without sending any packet. */
    int shown = 0;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        TermPrint("ifconfig: sockets unavailable (attach virtio-net in qemu)");
        printf("cybermode: net ifconfig result=no-socket\n");
        return;
    }
    {
        struct sockaddr_in gw;
        struct sockaddr_in local;
        socklen_t len = sizeof(local);
        memset(&gw, 0, sizeof(gw));
        gw.sin_family = AF_INET;
        gw.sin_port = htons(53);
        gw.sin_addr.s_addr = inet_addr("10.0.2.2");
        memset(&local, 0, sizeof(local));
        if (connect(s, (struct sockaddr *)&gw, sizeof(gw)) == 0 &&
            getsockname(s, (struct sockaddr *)&local, &len) == 0 &&
            local.sin_addr.s_addr != 0) {
            char buf[160];
            snprintf(g_netIp, sizeof(g_netIp), "%s", inet_ntoa(local.sin_addr));
            snprintf(buf, sizeof(buf), "eth0 inet %s", g_netIp);
            TermPrint(buf);
            shown = 1;
        }
    }
    close(s);
    if (shown == 0) {
        TermPrint("no addressed interface found yet");
        TermPrint("qemu needs: -netdev user,id=net0 -device virtio-net-device,netdev=net0");
    }
    TermPrint("gateway 10.0.2.2  dns 10.0.2.3  (qemu user networking)");
    printf("cybermode: net ifconfig ifaces=%d ip=%s\n", shown, g_netIp);
    if (shown > 0) g_netUp = 1;
}
static void TermPing(const char *arg)
{
    struct in_addr ip;
    char buf[160];
    int s;
    struct timeval t0, t1;
    if (arg == NULL) {
        TermPrint("usage: ping <host>");
        return;
    }
    if (!DnsResolve(arg, &ip)) {
        TermPrintf("ping: cannot resolve %s", arg, "");
        printf("cybermode: net ping %s result=dns-fail\n", arg);
        return;
    }
    gettimeofday(&t0, NULL);
    s = TcpConnectTimeout(ip, 80, 4);
    if (s < 0) s = TcpConnectTimeout(ip, 53, 4);
    gettimeofday(&t1, NULL);
    if (s < 0) {
        snprintf(buf, sizeof(buf), "ping %s (%s): no reply (tcp probe)",
                 arg, inet_ntoa(ip));
        TermPrint(buf);
        printf("cybermode: net ping %s result=no-reply\n", arg);
        return;
    }
    close(s);
    snprintf(buf, sizeof(buf), "ping %s (%s): reply in %ld ms (tcp probe, icmp is filtered by slirp)",
             arg, inet_ntoa(ip),
             (long)((t1.tv_sec - t0.tv_sec) * 1000 +
                    (t1.tv_usec - t0.tv_usec) / 1000));
    TermPrint(buf);
    g_netUp = 1;
    printf("cybermode: net ping %s result=ok\n", arg);
}

static void TermExec(char *cmdline)
{
    char *save = NULL;
    char *cmd = strtok_r(cmdline, " \t", &save);
    char *arg1 = strtok_r(NULL, " \t", &save);
    char *arg2 = strtok_r(NULL, " \t", &save);
    char buf[192];
    if (cmd == NULL) return;
    printf("cybermode: terminal cmd=%s\n", cmd);
    if (strcmp(cmd, "help") == 0) {
        TermPrint("help ls cd pwd cat echo clear uname ps free df date");
        TermPrint("mkdir rmdir rm touch cp mv head tail grep wc env");
        TermPrint("id hostname uptime history which whoami su exit apps");
        TermPrint("stat file hexdump du find basename dirname");
        TermPrint("ifconfig netstat ping curl wget cypkg version");
        TermPrint("system apps: ls /system/apps (.cmap, read only)");
        TermPrint("cypkg list|update|repo|doctor|fix|info|install|remove");
    } else if (strcmp(cmd, "ls") == 0) {
        TermLs(arg1);
    } else if (strcmp(cmd, "pwd") == 0) {
        TermPrint(g_termCwd);
    } else if (strcmp(cmd, "cd") == 0) {
        char path[160];
        struct stat st;
        if (arg1 == NULL || strcmp(arg1, "~") == 0) {
            snprintf(g_termCwd, sizeof(g_termCwd), "%s", STORAGE_DIR);
        } else if (TermResolveRead(arg1, path, sizeof(path)) &&
                   stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            snprintf(g_termCwd, sizeof(g_termCwd), "%.95s", path);
        } else {
            TermPrintf("cd: no such directory: %s", arg1, "");
        }
    } else if (strcmp(cmd, "cat") == 0) {
        TermCat(arg1);
    } else if (strcmp(cmd, "echo") == 0) {
        /* re-join remaining words */
        char out[128] = "";
        char *w = arg1;
        while (w != NULL) {
            if (out[0] != '\0') strncat(out, " ", sizeof(out) - strlen(out) - 1);
            strncat(out, w, sizeof(out) - strlen(out) - 1);
            w = (w == arg1) ? arg2 : strtok_r(NULL, " \t", &save);
            if (w == arg2) arg2 = NULL;
        }
        TermPrint(out);
        printf("cybermode: terminal echo %s\n", out);
    } else if (strcmp(cmd, "clear") == 0) {
        g_termCount = 0;
    } else if (strcmp(cmd, "uname") == 0) {
        TermPrint("cybermode v16 openharmony-5.0.3 liteos-a arm_virt cortex-a7");
    } else if (strcmp(cmd, "version") == 0) {
        TermPrint("cybermode v16 - openharmony small 5.0.3 - liteos-a");
    } else if (strcmp(cmd, "ps") == 0) {
        TermPs();
    } else if (strcmp(cmd, "free") == 0) {
        SysInfoRefreshInner(0);
        if (g_memOk) {
            snprintf(buf, sizeof(buf), "Mem: %lu MB total, %lu MB free",
                     g_memTotalKb / 1024, g_memFreeKb / 1024);
        } else {
            snprintf(buf, sizeof(buf), "Mem: 1024 MB total (no /proc/meminfo)");
        }
        TermPrint(buf);
    } else if (strcmp(cmd, "df") == 0) {
        DIR *d = opendir(STORAGE_DIR);
        unsigned long total = 0;
        int files = 0;
        if (d != NULL) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                char full[224];
                struct stat st;
                if (e->d_name[0] == '.') continue;
                snprintf(full, sizeof(full), "%s/%.55s", STORAGE_DIR, e->d_name);
                if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
                    total += (unsigned long)st.st_size;
                    files++;
                }
            }
            closedir(d);
        }
        snprintf(buf, sizeof(buf), "%s: %d files, %lu bytes used", STORAGE_DIR, files, total);
        TermPrint(buf);
    } else if (strcmp(cmd, "date") == 0) {
        time_t now = RtcNow();
        struct tm lt;
        if (now == 0) now = time(NULL);
        CairoNow(now, &lt, NULL);
        snprintf(buf, sizeof(buf), "%s %02d %s %04d %02d:%02d:%02d cairo",
                 kWday[lt.tm_wday % 7], lt.tm_mday, kMon[lt.tm_mon % 12],
                 lt.tm_year + 1900, lt.tm_hour, lt.tm_min, lt.tm_sec);
        TermPrint(buf);
    } else if (strcmp(cmd, "whoami") == 0) {
        TermPrint(g_termRoot ? "root (simulated session)" : "user");
    } else if (strcmp(cmd, "su") == 0) {
        g_termRoot = 1;
        TermPrint("su: root prompt (simulated; uid and privileges unchanged)");
        printf("cybermode: terminal su result=simulated uid-unchanged\n");
    } else if (strcmp(cmd, "exit") == 0) {
        if (g_termRoot) {
            g_termRoot = 0;
            TermPrint("logout");
        } else {
            CloseWindowApp(6);
        }
    } else if (strcmp(cmd, "apps") == 0) {
        int i;
        DIR *d;
        struct dirent *e;
        int cmap = 0;
        for (i = 0; i < APP_COUNT; i++) {
            snprintf(buf, sizeof(buf), "  %-12s %s", kAppUiNames[i],
                     g_running[i] ? "running" : "closed");
            TermPrint(buf);
        }
        TermPrint("system apps in /system/apps (.cmap, read only):");
        d = opendir(g_systemAppsDir);
        if (d != NULL) {
            while ((e = readdir(d)) != NULL) {
                if (!IsCmapName(e->d_name)) continue;
                snprintf(buf, sizeof(buf), "  %s", e->d_name);
                TermPrint(buf);
                cmap++;
            }
            closedir(d);
        }
        printf("cybermode: terminal apps cmap=%d\n", cmap);
    } else if (strcmp(cmd, "mkdir") == 0 || strcmp(cmd, "rmdir") == 0 ||
               strcmp(cmd, "rm") == 0 || strcmp(cmd, "touch") == 0 ||
               strcmp(cmd, "cp") == 0 || strcmp(cmd, "mv") == 0) {
        TermFileOp(cmd, arg1, arg2);
    } else if (strcmp(cmd, "head") == 0 || strcmp(cmd, "tail") == 0) {
        TermHeadTail(cmd, arg1);
    } else if (strcmp(cmd, "stat") == 0 || strcmp(cmd, "file") == 0) {
        TermStatFile(cmd, arg1);
    } else if (strcmp(cmd, "hexdump") == 0) {
        TermHexdump(arg1);
    } else if (strcmp(cmd, "du") == 0 || strcmp(cmd, "find") == 0) {
        TermDuFind(cmd, arg1);
    } else if (strcmp(cmd, "basename") == 0 || strcmp(cmd, "dirname") == 0) {
        const char *slash = arg1 != NULL ? strrchr(arg1, '/') : NULL;
        if (arg1 == NULL) TermPrintf("usage: %s <path>", cmd, "");
        else if (strcmp(cmd, "basename") == 0) TermPrint(slash != NULL ? slash + 1 : arg1);
        else if (slash == NULL) TermPrint(".");
        else {
            char dir[128];
            int n = (int)(slash - arg1);
            if (n == 0) n = 1;
            snprintf(dir, sizeof(dir), "%.*s", n, arg1);
            TermPrint(dir);
        }
    } else if (strcmp(cmd, "grep") == 0 || strcmp(cmd, "wc") == 0) {
        TermGrepWc(cmd, arg1, arg2);
    } else if (strcmp(cmd, "env") == 0) {
        TermPrint("HOME=/storage/data");
        TermPrint("PATH=/bin:/usr/bin");
        TermPrint("SHELL=/bin/cybermode-console");
        TermPrint("TERM=cybermode");
        TermPrint("HOSTNAME=cybermode");
    } else if (strcmp(cmd, "id") == 0) {
        TermPrint(g_termRoot ? "uid=0(root) gid=0(root) - simulated session"
                             : "uid=1000(user) gid=1000(user)");
    } else if (strcmp(cmd, "hostname") == 0) {
        TermPrint("cybermode");
    } else if (strcmp(cmd, "uptime") == 0) {
        FILE *f = fopen("/proc/uptime", "r");
        char line[96] = "";
        if (f != NULL) {
            if (fgets(line, sizeof(line), f) == NULL) line[0] = '\0';
            fclose(f);
        }
        if (line[0] != '\0') {
            char buf2[128];
            snprintf(buf2, sizeof(buf2), "up %s seconds", strtok(line, " "));
            TermPrint(buf2);
        } else {
            TermPrint("uptime unavailable (no /proc/uptime)");
        }
    } else if (strcmp(cmd, "history") == 0) {
        int i;
        for (i = 0; i < g_termHistCount; i++) {
            char buf2[96];
            snprintf(buf2, sizeof(buf2), "%d  %s", i + 1, g_termHist[i]);
            TermPrint(buf2);
        }
        if (g_termHistCount == 0) TermPrint("(no history yet)");
    } else if (strcmp(cmd, "which") == 0) {
        static const char *known[] = {"ls","cd","pwd","cat","echo","clear","uname",
            "ps","free","df","date","mkdir","rm","cp","mv","grep","wc","ping",
            "curl","wget","ifconfig","netstat","cypkg","su","help", NULL};
        int i, found = 0;
        for (i = 0; known[i] != NULL; i++) {
            if (arg1 != NULL && strcmp(arg1, known[i]) == 0) found = 1;
        }
        if (found) TermPrintf("/bin/%s (built-in)", arg1, "");
        else TermPrintf("which: %s not found", arg1 != NULL ? arg1 : "", "");
    } else if (strcmp(cmd, "ifconfig") == 0 || strcmp(cmd, "ip") == 0) {
        TermIfconfig();
    } else if (strcmp(cmd, "netstat") == 0) {
        TermPrint("active sockets are opened on demand by curl/wget/browser");
        TermIfconfig();
    } else if (strcmp(cmd, "ping") == 0) {
        TermPing(arg1);
    } else if (strcmp(cmd, "curl") == 0 || strcmp(cmd, "wget") == 0) {
        if (arg1 == NULL) {
            TermPrintf("usage: %s http://host/path", cmd, "");
        } else if (NetStartFetch(1, arg1)) {
            TermPrintf("%s: fetching %s ...", cmd, arg1);
        } else {
            TermPrint("network busy, wait for the current fetch");
        }
    } else if (strcmp(cmd, "cypkg") == 0) {
        Cypkg(arg1, arg2);
    } else {
        snprintf(buf, sizeof(buf), "%s: command not found (try help)", cmd);
        TermPrint(buf);
        printf("cybermode: terminal unknown-command %s\n", cmd);
    }
}
static void TermSubmit(void)
{
    char prompt[128];
    char cmd[TERM_COLS + 1];
    const char *shown = g_termCwd;
    if (strncmp(shown, STORAGE_DIR, strlen(STORAGE_DIR)) == 0) {
        shown += strlen(STORAGE_DIR);
        if (shown[0] == '\0') shown = "~";
    }
    snprintf(prompt, sizeof(prompt), "%s@cybermode:%s%s %s",
             g_termRoot ? "root" : "user", shown, g_termRoot ? "#" : "$", g_termInput);
    TermPrint(prompt);
    snprintf(cmd, sizeof(cmd), "%s", g_termInput);
    if (g_termInputLen > 0 && g_termHistCount < 16) {
        snprintf(g_termHist[g_termHistCount], TERM_COLS + 1, "%s", g_termInput);
        g_termHistCount++;
    }
    g_termHistPos = -1;
    g_termInput[0] = '\0';
    g_termInputLen = 0;
    TermExec(cmd);
}
static void TermKey(int code)
{
    if (code == 28) {
        TermSubmit();
    } else if (code == 14) {
        if (g_termInputLen > 0) g_termInput[--g_termInputLen] = '\0';
    } else if (code == 103) { /* up: history */
        if (g_termHistCount > 0) {
            if (g_termHistPos < 0) g_termHistPos = g_termHistCount - 1;
            else if (g_termHistPos > 0) g_termHistPos--;
            snprintf(g_termInput, sizeof(g_termInput), "%s", g_termHist[g_termHistPos]);
            g_termInputLen = (int)strlen(g_termInput);
        }
    } else if (code == 108) { /* down */
        if (g_termHistPos >= 0 && g_termHistPos < g_termHistCount - 1) {
            g_termHistPos++;
            snprintf(g_termInput, sizeof(g_termInput), "%s", g_termHist[g_termHistPos]);
        } else {
            g_termHistPos = -1;
            g_termInput[0] = '\0';
        }
        g_termInputLen = (int)strlen(g_termInput);
    } else if (code == 104) {
        g_termScroll += 6;
    } else if (code == 109) {
        g_termScroll = g_termScroll > 6 ? g_termScroll - 6 : 0;
    } else if (g_ctrl && code == 46) { /* Ctrl+C */
        TermPrint("^C");
        g_termInput[0] = '\0';
        g_termInputLen = 0;
    } else if (g_ctrl && code == 38) { /* Ctrl+L */
        g_termCount = 0;
    } else {
        char c = KeyCharacter(code);
        if (c != '\0' && g_termInputLen < TERM_COLS - 8) {
            g_termInput[g_termInputLen++] = c;
            g_termInput[g_termInputLen] = '\0';
        }
    }
}

/* ---- Browser: local cybermode:// pages, explicit offline boundary ---- */
struct Page { const char *url; const char *title; const char *body[10]; };
static const struct Page kPages[] = {
    {"cybermode://home", "cybermode home",
     {"welcome to cybermode v16.", "this browser loads real http and https pages",
      "over virtio-net, plus local cybermode:// pages.", "",
      "try https://example.com or a link below.", "", "", "", "", ""}},
    {"cybermode://about", "about cybermode",
     {"cybermode is a desktop for openharmony", "small 5.0.3 on liteos-a, qemu arm virt.",
      "ten built-in apps, overlapping windows,", "a unix console, https web and cypkg.", "", "", "", "", "", ""}},
    {"cybermode://help", "help",
     {"terminal: type help for unix commands.", "cypkg update fetches its index over https.",
      "files reads .cmap and .hap packages (read only).", "system apps live in /system/apps.", 
      "f3 switches windows. esc closes.", "", "", "", "", ""}},
    {"cybermode://apps", "apps",
     {"notes, calculator, files, clock, system,", "settings, terminal, browser, calendar,",
      "tasks. open them from start or the dock.", "", "", "", "", "", "", ""}},
};
#define PAGE_COUNT 4
static char g_browseUrl[160] = "cybermode://home";
static char g_browseAddr[160] = "cybermode://home";
static int g_browseAddrLen = 16;
static int g_browseEditing = 0;
static char g_browseHist[16][160];
static int g_browseHistCount = 0;
static int g_browseHistPos = -1;
static int g_browseScroll = 0;
static int g_browseWeb = 0;
static char g_browseWebTitle[96] = "";
static const struct Page *BrowseFind(const char *url)
{
    int i;
    for (i = 0; i < PAGE_COUNT; i++) {
        if (strcmp(kPages[i].url, url) == 0) return &kPages[i];
    }
    return NULL;
}
static void BrowseGo(const char *url, int push)
{
    char norm[160];
    if (strncmp(url, "cybermode://", 12) == 0) {
        snprintf(norm, sizeof(norm), "%.159s", url);
    } else if (strstr(url, "://") != NULL) {
        snprintf(norm, sizeof(norm), "%.159s", url);
    } else {
        snprintf(norm, sizeof(norm), "cybermode://%.140s", url);
    }
    snprintf(g_browseUrl, sizeof(g_browseUrl), "%s", norm);
    snprintf(g_browseAddr, sizeof(g_browseAddr), "%s", norm);
    g_browseAddrLen = (int)strlen(g_browseAddr);
    g_browseEditing = 0;
    g_browseScroll = 0;
    if (push && g_browseHistCount < 16) {
        if (g_browseHistPos >= 0) g_browseHistCount = g_browseHistPos + 1;
        snprintf(g_browseHist[g_browseHistCount], 160, "%s", norm);
        g_browseHistPos = g_browseHistCount;
        g_browseHistCount++;
    }
    if (BrowseFind(norm) != NULL) {
        g_browseWeb = 0;
        printf("cybermode: browser open local=%s result=ok\n", norm);
    } else if (strncmp(norm, "cybermode://", 12) == 0) {
        g_browseWeb = 0;
        printf("cybermode: browser open local=%s result=not-found\n", norm);
    } else {
        g_browseWeb = 1;
        snprintf(g_browseWebTitle, sizeof(g_browseWebTitle), "loading...");
        if (NetStartFetch(2, norm)) {
            printf("cybermode: browser open %s result=fetching\n", norm);
        } else {
            snprintf(g_browseWebTitle, sizeof(g_browseWebTitle),
                     "network busy, try again in a moment");
            printf("cybermode: browser open %s result=busy\n", norm);
        }
    }
}
static void BrowserKey(int code)
{
    if (code == 28) {
        if (g_browseEditing) {
            BrowseGo(g_browseAddr, 1);
        } else {
            g_browseEditing = 1;
        }
    } else if (code == 14) {
        if (g_browseEditing && g_browseAddrLen > 0) {
            g_browseAddr[--g_browseAddrLen] = '\0';
        }
    } else if (code == 108) {
        g_browseScroll++;
    } else if (code == 103) {
        if (g_browseScroll > 0) g_browseScroll--;
    } else {
        char c = KeyCharacter(code);
        if (c != '\0') {
            if (!g_browseEditing) {
                g_browseEditing = 1;
                g_browseAddr[0] = '\0';
                g_browseAddrLen = 0;
            }
            if (g_browseAddrLen < 158) {
                g_browseAddr[g_browseAddrLen++] = c;
                g_browseAddr[g_browseAddrLen] = '\0';
            }
        }
    }
}


/* apply a finished background fetch on the main thread */
static void PollNetJob(void)
{
    int i;
    if (!g_netDone) return;
    g_netDone = 0;
    if (g_netKind == 2) {
        snprintf(g_browseWebTitle, sizeof(g_browseWebTitle), "%.90s", g_netStatus);
        g_browseScroll = 0;
        printf("cybermode: browser web done %s lines=%d\n", g_netStatus, g_netOutCount);
    } else if (g_netKind == 3) {
        TermPrintf("cypkg: %s", g_netStatus, "");
        if (strstr(g_netStatus, " 200 -") != NULL) {
            TermPrint("cypkg: index saved - run cypkg list");
            printf("cybermode: cypkg update result=ok\n");
        } else {
            TermPrint("cypkg: update failed - check network or repo url");
            TermPrint("cypkg: doctor checks paths; repo sets the source:");
            printf("cybermode: cypkg update result=failed\n");
        }
    } else {
        for (i = 0; i < g_netOutCount && i < 24; i++) {
            TermPrint(g_netOut[i]);
        }
        TermPrintf("[%s]", g_netStatus, "");
    }
    g_fullDirty = 1;
}

/* ---- Calendar ---- */
static int g_calOffset = 0; /* months from current */
static void CalendarKey(int code)
{
    if (code == 105) g_calOffset--;
    else if (code == 106) g_calOffset++;
    else if (code == 103) g_calOffset -= 12;
    else if (code == 108) g_calOffset += 12;
}

/* ---- Tasks: persistent to-do list ---- */
#define TASK_MAX 24
static char g_tasks[TASK_MAX][56];
static int g_taskDone[TASK_MAX];
static int g_taskCount = 0;
static char g_taskInput[56] = "";
static int g_taskInputLen = 0;
#define TASKS_PATH STORAGE_DIR "/tasks.txt"
static void TasksLoad(void)
{
    FILE *f = fopen(TASKS_PATH, "r");
    char line[80];
    g_taskCount = 0;
    if (f == NULL) return;
    while (g_taskCount < TASK_MAX && fgets(line, sizeof(line), f) != NULL) {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '\0') continue;
        g_taskDone[g_taskCount] = (line[0] == '1');
        snprintf(g_tasks[g_taskCount], sizeof(g_tasks[0]), "%.55s",
                 line[1] == ' ' ? line + 2 : line);
        g_taskCount++;
    }
    fclose(f);
}
static void TasksSave(void)
{
    FILE *f = fopen(TASKS_PATH, "w");
    int i;
    if (f == NULL) return;
    for (i = 0; i < g_taskCount; i++) {
        fprintf(f, "%d %s\n", g_taskDone[i] ? 1 : 0, g_tasks[i]);
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    printf("cybermode: tasks saved count=%d\n", g_taskCount);
}
static void TasksKey(int code)
{
    if (code == 28) {
        if (g_taskInputLen > 0 && g_taskCount < TASK_MAX) {
            snprintf(g_tasks[g_taskCount], sizeof(g_tasks[0]), "%s", g_taskInput);
            g_taskDone[g_taskCount] = 0;
            g_taskCount++;
            g_taskInput[0] = '\0';
            g_taskInputLen = 0;
            TasksSave();
        }
    } else if (code == 14) {
        if (g_taskInputLen > 0) g_taskInput[--g_taskInputLen] = '\0';
    } else if (code == 111) { /* Delete: drop last */
        if (g_taskCount > 0) {
            g_taskCount--;
            TasksSave();
        }
    } else {
        char c = KeyCharacter(code);
        if (c != '\0' && g_taskInputLen < 54) {
            g_taskInput[g_taskInputLen++] = c;
            g_taskInput[g_taskInputLen] = '\0';
        }
    }
}

/* ---------- layout ---------- */

#define MARGIN 24
#define STATUS_H 32
#define TASKBAR_H 48
#define TASKBAR_Y (HEIGHT - TASKBAR_H)

/* every app runs in a window: frame, title bar, close control, hint strip.
 * The window is smaller than the screen so it can be dragged around on it; its
 * position lives in g_winX/g_winY, the size is fixed. */
#define WIN_W g_winW
#define WIN_H g_winH
#define WIN_NORMAL_W 800
#define WIN_NORMAL_H 320
#define TITLE_H 44
#define CX (g_winX + 16)
#define CY (g_winY + TITLE_H + 8)
#define CW (WIN_W - 32)
#define CONTENT_BOTTOM (g_winY + WIN_H - 32)
#define CH (CONTENT_BOTTOM - CY)

#define START_X 8
#define START_Y (TASKBAR_Y + 6)
#define START_W 104
#define START_H 36
#define MENU_X 8
#define MENU_W 664
#define MENU_HEAD 78
#define MENU_ITEM_W 122
#define MENU_ITEM_H 96
#define MENU_H (MENU_HEAD + 2 * MENU_ITEM_H + 18)
#define MENU_Y (TASKBAR_Y - 12 - MENU_H)
#define SHORTCUT_X 24
#define SHORTCUT_Y 46
#define SHORTCUT_W 196
#define SHORTCUT_H 56

static const char *kAppNames[APP_COUNT] = {"Notes",  "Calculator", "Files",   "Clock",
                                           "System", "Settings",   "Terminal", "Browser",
                                           "Calendar", "Tasks"};
static const char *kAppUiNames[APP_COUNT] = {"notes", "calculator", "files", "clock",
                                             "system", "settings", "terminal", "browser",
                                             "calendar", "tasks"};
static const char *kAppShort[APP_COUNT] = {"notes", "calc", "files", "clock", "system",
                                           "config", "term", "web", "cal", "tasks"};
static const char *kAppTags[APP_COUNT] = {"text", "math", "data", "time", "about",
                                          "setup", "unix", "https web", "month", "todo"};
static const int kPinned[SHORTCUT_COUNT] = {6, 7, 0, 2, 9, 5};
static const char *kAppHints[APP_COUNT] = {
    "type to write - enter new line - backspace deletes",
    "click the keys or type numbers and operators",
    "click a folder to open it, a file to preview it",
    "time from the pl031 rtc - cairo rules",
    "read only - system facts from the board",
    "click a value to change it - saved at once",
    "type help - unix commands, network and cypkg",
    "http/https pages and cybermode:// local pages",
    "arrows or buttons change month",
    "type a task - enter adds - click done"
};

/* settings rows: accent (3 choices), clock format (2), desktop cards (2) */
#define SETTING_COUNT 12
#define SETTING_ROW_H 44
#define SETTING_BTN_W 118
#define SETTING_BTN_H 32

static struct Rect StartRect(void)
{
    struct Rect r = {START_X, START_Y, START_W, START_H};
    return r;
}

/* one dock slot per app, always visible, running or not */
static struct Rect DockRect(int i)
{
    struct Rect r = {124 + i * 48, TASKBAR_Y + 5, 44, 38};
    return r;
}

/* large, obvious window controls: minimise, maximise/restore, close */
static struct Rect CloseRect(void)
{
    struct Rect r = {g_winX + WIN_W - 54, g_winY + 8, 44, 28};
    return r;
}

static struct Rect MaximizeRect(void)
{
    struct Rect r = {g_winX + WIN_W - 104, g_winY + 8, 44, 28};
    return r;
}

static struct Rect MinimizeRect(void)
{
    struct Rect r = {g_winX + WIN_W - 154, g_winY + 8, 44, 28};
    return r;
}

/* the unmissable way out, labelled in words in the window footer */
static struct Rect ExitRect(void)
{
    struct Rect r = {g_winX + WIN_W - 132, g_winY + WIN_H - 31, 116, 25};
    return r;
}

/* bottom-right corner grip: drag to resize the window */
static struct Rect ResizeRect(void)
{
    struct Rect r = {g_winX + WIN_W - 20, g_winY + WIN_H - 20, 20, 20};
    return r;
}

static struct Rect TitleRect(void)
{
    struct Rect r = {g_winX + 1, g_winY + 1, WIN_W - 2, TITLE_H};
    return r;
}

/* the frame plus its drop shadow: what a drag has to repaint */
static struct Rect FrameRect(void)
{
    struct Rect r = {g_winX, g_winY, WIN_W + 6, WIN_H + 8};
    return r;
}

static struct Rect MenuRect(void)
{
    struct Rect r = {MENU_X, MENU_Y, MENU_W, MENU_H};
    return r;
}

static struct Rect MenuItemRect(int i)
{
    struct Rect r = {MENU_X + 12 + (i % 5) * (MENU_ITEM_W + 8),
                     MENU_Y + MENU_HEAD + (i / 5) * (MENU_ITEM_H + 6), MENU_ITEM_W,
                     MENU_ITEM_H};
    return r;
}

static struct Rect ShortcutRect(int i)
{
    struct Rect r = {SHORTCUT_X, SHORTCUT_Y + i * (SHORTCUT_H + 6), SHORTCUT_W, SHORTCUT_H};
    return r;
}

static struct Rect SurpriseBadgeRect(void)
{
    struct Rect r = {852, 374, 84, 30};
    return r;
}

static struct Rect CalcKeyRect(int row, int col)
{
    struct Rect r;
    int w = (CW - 30) / 4;
    r.x = CX + col * (w + 10);
    r.h = (CH - 88) / 4;
    if (r.h < 32) {
        r.h = 32;
    }
    if (r.h > 56) {
        r.h = 56;
    }
    r.y = CY + 64 + row * (r.h + 6);
    r.w = w;
    return r;
}

/* decimal point key, beside the calculator display */
static struct Rect CalcDotRect(void)
{
    struct Rect r = {CX + 14, CY + 28, 40, 20};
    return r;
}

/* 27px pitch: the normal 320px window fits six rows, so adding the
 * system-apps entry at the storage root cannot push notes.txt below the
 * visible (and clickable) part of the list. */
static struct Rect FileRowRect(int i)
{
    struct Rect r;
    r.x = CX + 4;
    r.y = CY + 32 + i * 27;
    r.w = CW - 8;
    r.h = 25;
    return r;
}

static int FilesVisibleRows(void)
{
    int fit = (CONTENT_BOTTOM - 30 - (CY + 32)) / 27;
    return fit < 1 ? 1 : fit;
}

static struct Rect ListButtonRect(void)
{
    struct Rect r = {CX + CW - 100, CY + 2, 96, 26};
    return r;
}

static struct Rect SettingTabRect(int i)
{
    struct Rect r = {CX + i * 190, CY, 180, 30};
    return r;
}
static struct Rect SettingButtonRect(int index)
{
    struct Rect r;
    int row;
    int col;
    if (index < 7) {
        row = index < 3 ? 0 : (index < 5 ? 1 : 2);
        col = index < 3 ? index : (index < 5 ? index - 3 : index - 5);
    } else if (index < 11) {
        row = (index - 7) / 2;
        col = (index - 7) % 2;
    } else {
        row = 2;
        col = 0;
    }
    r.x = CX + 300 + col * 128;
    r.y = CY + 44 + row * SETTING_ROW_H;
    r.w = index == 11 ? 246 : SETTING_BTN_W;
    r.h = SETTING_BTN_H;
    return r;
}
static struct Rect HapInstallRect(void)
{
    struct Rect r = {CX + CW - 232, CY + 2, 124, 26};
    return r;
}

static int InRect(const struct Rect *r, int x, int y)
{
    return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

static int PointInTile(int i, int x, int y)
{
    struct Rect r = ShortcutRect(i);
    return InRect(&r, x, y);
}

/* centre of a rect, used by the QEMU test so a tap does not depend on a magic number */
static void LogRect(const char *what, int index, struct Rect r)
{
    if (index >= 0) {
        printf("cybermode: ui %s %d %d %d\n", what, index, r.x + r.w / 2, r.y + r.h / 2);
    } else {
        printf("cybermode: ui %s %d %d\n", what, r.x + r.w / 2, r.y + r.h / 2);
    }
}

static struct Rect BrowserNavRect(int i)
{
    struct Rect r = {CX + i * 44, CY, 40, 30};
    return r;
}
static struct Rect BrowserAddrRect(void)
{
    struct Rect r = {CX + 140, CY, CW - 140, 30};
    return r;
}
static struct Rect BrowserLinkRect(int i)
{
    struct Rect r = {CX + 16 + i * 160, CONTENT_BOTTOM - 64, 150, 28};
    return r;
}
static struct Rect CalNavRect(int i)
{
    struct Rect r = {CX + CW - 108 + i * 54, CY, 50, 30};
    return r;
}
static struct Rect TaskRowRect(int i)
{
    struct Rect r = {CX + 4, CY + 44 + i * 30, CW - 8, 28};
    return r;
}
static void LogUiRects(void)
{
    int i;
    LogRect("start", -1, StartRect());
    LogRect("close", -1, CloseRect());
    LogRect("minimize", -1, MinimizeRect());
    LogRect("maximize", -1, MaximizeRect());
    LogRect("exit", -1, ExitRect());
    LogRect("resize", -1, ResizeRect());
    for (i = 0; i < APP_COUNT; i++) {
        LogRect("dock", i, DockRect(i));
    }
    LogRect("title", -1, TitleRect());
    for (i = 0; i < APP_COUNT; i++) {
        LogRect("item", i, MenuItemRect(i));
    }
    for (i = 0; i < SHORTCUT_COUNT; i++) {
        LogRect("shortcut", i, ShortcutRect(i));
    }
    for (i = 0; i < 16; i++) {
        LogRect("calc", i, CalcKeyRect(i / 4, i % 4));
    }
    LogRect("calc", 16, CalcDotRect());
    for (i = 0; i < 12; i++) {
        LogRect("row", i, FileRowRect(i));
    }
    LogRect("list", -1, ListButtonRect());
    for (i = 0; i < SETTING_COUNT; i++) {
        LogRect("setting", i, SettingButtonRect(i));
    }
    for (i = 0; i < 2; i++) {
        LogRect("tab", i, SettingTabRect(i));
    }
    LogRect("hapinstall", -1, HapInstallRect());
    for (i = 0; i < 3; i++) {
        LogRect("browsernav", i, BrowserNavRect(i));
    }
    for (i = 0; i < PAGE_COUNT; i++) {
        LogRect("browserlink", i, BrowserLinkRect(i));
    }
    for (i = 0; i < 2; i++) {
        LogRect("calnav", i, CalNavRect(i));
    }
    for (i = 0; i < 4; i++) {
        LogRect("task", i, TaskRowRect(i));
    }
}

/* ---------- clock text, shared by the header and the Clock app ---------- */

static int Hour12(const struct tm *lt)
{
    int h = lt->tm_hour % 12;
    return h == 0 ? 12 : h;
}

static void FormatHm(const struct tm *lt, char *buf, size_t len)
{
    if (g_clock24) {
        snprintf(buf, len, "%02d:%02d", lt->tm_hour, lt->tm_min);
    } else {
        snprintf(buf, len, "%d:%02d %s", Hour12(lt), lt->tm_min, lt->tm_hour < 12 ? "am" : "pm");
    }
}

static void FormatHms(const struct tm *lt, char *buf, size_t len)
{
    if (g_clock24) {
        snprintf(buf, len, "%02d:%02d:%02d", lt->tm_hour, lt->tm_min, lt->tm_sec);
    } else {
        snprintf(buf, len, "%d:%02d:%02d %s", Hour12(lt), lt->tm_min, lt->tm_sec,
                 lt->tm_hour < 12 ? "am" : "pm");
    }
}

/* Hit-test one window (its geometry must be loaded into g_win*). Returns 1
 * when the point is inside the frame, even if it hits no control: the click
 * then only raises/focuses the window and must not fall through to whatever
 * is underneath. */
static int HitWindow(int app, int x, int y)
{
    struct Rect frame = {g_winX, g_winY, WIN_W, WIN_H};
    struct Rect r;
    int i;
    if (!InRect(&frame, x, y)) {
        return 0;
    }
    g_hitApp = app;
    r = CloseRect();
    if (InRect(&r, x, y)) { g_hitKind = HIT_CLOSE; return 1; }
    r = MaximizeRect();
    if (InRect(&r, x, y)) { g_hitKind = HIT_MAXIMIZE; return 1; }
    r = MinimizeRect();
    if (InRect(&r, x, y)) { g_hitKind = HIT_MINIMIZE; return 1; }
    r = ResizeRect();
    if (!g_winMax && InRect(&r, x, y)) { g_hitKind = HIT_RESIZE; return 1; }
    r = ExitRect();
    if (InRect(&r, x, y)) { g_hitKind = HIT_EXIT; return 1; }
    r = TitleRect();
    if (InRect(&r, x, y)) { g_hitKind = HIT_TITLE; return 1; }
    if (app == 1) {
        for (i = 0; i < 16; i++) {
            r = CalcKeyRect(i / 4, i % 4);
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_CALC;
                g_hitIndex = i;
                return 1;
            }
        }
        r = CalcDotRect();
        if (InRect(&r, x, y)) {
            g_hitKind = HIT_CALC;
            g_hitIndex = 16;
            return 1;
        }
    } else if (app == 2) {
        if (g_filePreviewOpen) {
            r = ListButtonRect();
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_LIST;
                return 1;
            }
            if (IsHapName(g_filePreviewName)) {
                r = HapInstallRect();
                if (InRect(&r, x, y)) {
                    g_hitKind = HIT_HAP;
                    return 1;
                }
            }
            g_hitKind = HIT_WINDOW;
            return 1;
        }
        if (g_filesAvailable) {
            int fit = FilesVisibleRows();
            for (i = 0; i < fit && g_fileScroll + i < g_fileCount; i++) {
                r = FileRowRect(i);
                if (InRect(&r, x, y)) {
                    g_hitKind = HIT_FILE;
                    g_hitIndex = g_fileScroll + i;
                    return 1;
                }
            }
        }
    } else if (app == 5) {
        for (i = 0; i < 2; i++) {
            r = SettingTabRect(i);
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_TAB;
                g_hitIndex = i;
                return 1;
            }
        }
        for (i = 0; i < SETTING_COUNT; i++) {
            if (g_settingsTab == 0 && i >= 7) continue;
            if (g_settingsTab == 1 && i < 7) continue;
            r = SettingButtonRect(i);
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_SETTING;
                g_hitIndex = i;
                return 1;
            }
        }
    } else if (app == 7) {
        for (i = 0; i < 3; i++) {
            r = BrowserNavRect(i);
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_BROWSER;
                g_hitIndex = i;
                return 1;
            }
        }
        r = BrowserAddrRect();
        if (InRect(&r, x, y)) {
            g_hitKind = HIT_BROWSER;
            g_hitIndex = 3;
            return 1;
        }
        for (i = 0; i < PAGE_COUNT; i++) {
            r = BrowserLinkRect(i);
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_BROWSER;
                g_hitIndex = 10 + i;
                return 1;
            }
        }
    } else if (app == 8) {
        for (i = 0; i < 2; i++) {
            r = CalNavRect(i);
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_CAL;
                g_hitIndex = i;
                return 1;
            }
        }
    } else if (app == 9) {
        for (i = 0; i < g_taskCount; i++) {
            r = TaskRowRect(i);
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_TASK;
                g_hitIndex = i;
                return 1;
            }
        }
    }
    g_hitKind = HIT_WINDOW;
    return 1;
}

static void HitTest(int x, int y)
{
    int i;
    struct Rect r;
    g_hitKind = HIT_NONE;
    g_hitIndex = -1;
    g_hitApp = -1;
    if (g_menuOpen) {
        for (i = 0; i < APP_COUNT; i++) {
            r = MenuItemRect(i);
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_MENU_ITEM;
                g_hitIndex = i;
                return;
            }
        }
    }
    r = StartRect();
    if (InRect(&r, x, y)) {
        g_hitKind = HIT_START;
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
    if (y >= TASKBAR_Y) {
        return;
    }
    if (g_menuOpen) {
        return; /* the launcher is modal over the windows */
    }
    /* windows from the top of the z-order down: the first frame containing
     * the point owns the click, so a covered window never reacts */
    {
        int sx = g_winX, sy = g_winY, sw = g_winW, sh = g_winH, sm = g_winMax;
        for (i = g_zCount - 1; i >= 0; i--) {
            int app = g_z[i];
            if (!g_running[app] || g_minimized[app]) {
                continue;
            }
            LoadGeometry(app);
            if (HitWindow(app, x, y)) {
                g_winX = sx; g_winY = sy; g_winW = sw; g_winH = sh; g_winMax = sm;
                return;
            }
        }
        g_winX = sx; g_winY = sy; g_winW = sw; g_winH = sh; g_winMax = sm;
    }
    /* desktop underneath the windows */
    r = SurpriseBadgeRect();
    if (InRect(&r, x, y)) {
        g_hitKind = HIT_SURPRISE;
        return;
    }
    for (i = 0; i < SHORTCUT_COUNT; i++) {
        if (PointInTile(i, x, y)) {
            g_hitKind = HIT_TILE;
            g_hitIndex = kPinned[i];
            return;
        }
    }
}

/* ---------- shared chrome ---------- */

static void DrawCross(int x, int y, int s, uint32_t color)
{
    ThickLine(x, y, x + s, y + s, 2, color);
    ThickLine(x + s, y, x, y + s, 2, color);
}

static void DrawStatusBar(void)
{
    const char *title = g_focus < 0 ? "desktop" : kAppUiNames[g_focus];
    char line[64];
    int running = 0;
    int i;
    for (i = 0; i < APP_COUNT; i++) {
        if (g_running[i]) {
            running++;
        }
    }
    GradientV(0, 0, WIDTH, STATUS_H, C_GLASS_HI, C_BG);
    BlendRect(0, 0, WIDTH, STATUS_H, C_GLASS, 120);
    FillRect(0, STATUS_H - 1, WIDTH, 1, C_EDGE_HI);
    FillRect(0, STATUS_H - 2, 220, 2, C_ACCENT);
    DrawMark(14, 8, 16, C_ACCENT, C_BG2);
    DrawText("cybermode", 38, 9, 2, 3, C_ACCENT);
    Panel(156, 5, TextWidth("v16", 2, 3) + 18, 21, 7, C_ACCENT_D, C_ACCENT);
    DrawText("v16", 165, 9, 2, 3, C_TEXT);
    FillRect(214, 9, 1, 14, C_EDGE);
    Panel(224, 5, TextWidth(title, 2, 3) + 24, 21, 7, C_PANEL, C_EDGE_HI);
    FillCircle(237, 15, 3, g_focus < 0 ? C_ACCENT : kAppColor[g_focus]);
    DrawText(title, 248, 9, 2, 3, C_TEXT);
    /* real system facts in the middle, refreshed quietly by the main loop */
    if (g_memOk) {
        snprintf(line, sizeof(line), "ram free %lu mb", g_memFreeKb / 1024);
        DrawText(line, 420, 9, 2, 2, C_MUTED);
    }
    snprintf(line, sizeof(line), "%d running", running);
    DrawText(line, 640, 9, 2, 1, running > 0 ? C_ACCENT : C_DIM);
    /* the clock on the right is an overlay: DrawOverlays() paints it */
}

static void DrawTaskbar(void)
{
    struct Rect s = StartRect();
    char line[64];
    int hot = (g_hitKind == HIT_START);
    int pressed = hot && g_btnDown;
    int i;

    GradientV(0, TASKBAR_Y, WIDTH, TASKBAR_H, C_GLASS, C_BG);
    BlendRect(0, TASKBAR_Y, WIDTH, TASKBAR_H, C_GLASS_HI, 90);
    FillRect(0, TASKBAR_Y, WIDTH, 1, C_EDGE_HI);
    for (i = 0; i < APP_COUNT; i++) {
        FillRect(i * (WIDTH / APP_COUNT), TASKBAR_Y, WIDTH / APP_COUNT, 2,
                 kAppColorDark[i]);
    }

    FillRoundRect(s.x, s.y, s.w, s.h, 10, pressed ? C_ACCENT_D : (hot ? C_TILE_HI : C_TILE));
    FillRect(s.x + 1, s.y + 1, s.w - 2, 1, hot ? C_ACCENT : C_EDGE_HI);
    DrawMark(s.x + 10, s.y + 10, 16, hot ? C_TEXT : C_ACCENT, pressed ? C_ACCENT_D : C_TILE);
    DrawText("start", s.x + 34, s.y + 11, 2, 3, hot ? C_TEXT : C_MUTED);

    /* the dock: all six apps, always. A filled dot means running, a hollow
     * dot minimised, a pill behind the icon means it is the active window. */
    for (i = 0; i < APP_COUNT; i++) {
        struct Rect d = DockRect(i);
        int dhot = (g_hitKind == HIT_DOCK && g_hitIndex == i);
        int dpressed = dhot && g_btnDown;
        int active = (g_focus == i);
        if (active) {
            FillRoundRect(d.x, d.y, d.w, d.h, 10, C_TILE_HI);
            FillRect(d.x + 8, d.y + 1, d.w - 16, 2, kAppColor[i]);
        } else if (dhot) {
            FillRoundRect(d.x, d.y, d.w, d.h, 10, C_PANEL_HI);
        }
        DrawAppIconTile(i, d.x + 8, d.y + 3 + (dpressed ? 1 : 0), 28, dhot, dpressed);
        if (g_running[i] && !g_minimized[i]) {
            FillCircle(d.x + d.w / 2, d.y + d.h - 4, 3, kAppColor[i]);
        } else if (g_minimized[i]) {
            RingCircle(d.x + d.w / 2, d.y + d.h - 4, 3, 1, kAppColor[i]);
        }
        if (dhot) {
            int w = TextWidth(kAppUiNames[i], 2, 2) + 24;
            int tx = d.x + d.w / 2 - w / 2;
            if (tx < 4) {
                tx = 4;
            }
            Panel(tx, TASKBAR_Y - 34, w, 26, 8, C_PANEL_HI, kAppColor[i]);
            DrawTextCentered(kAppUiNames[i], tx + w / 2, TASKBAR_Y - 27, 2, 2, C_TEXT);
        }
    }

    snprintf(line, sizeof(line), "%.14s", g_status);
    DrawText(line, 612, TASKBAR_Y + 17, 2, 2, C_ACCENT_TEXT);
    DrawTextRight("v16 arm virt", WIDTH - MARGIN, TASKBAR_Y + 8, 2, 3, C_TEXT);
    snprintf(line, sizeof(line), "%.24s", g_inputFd >= 0 ? g_inputName : "no input");
    DrawTextRight(line, WIDTH - MARGIN, TASKBAR_Y + 26, 2, 3, C_DIM);
}

static void DrawStartMenu(void)
{
    struct Rect m = MenuRect();
    int i;
    char head[48];
    int slide = g_anim * 4;
    m.y += slide;
    Shadow(m.x, m.y, m.w, m.h, 18);
    GlassPanel(m.x, m.y, m.w, m.h, 18, C_GLASS, 215, C_EDGE_HI);
    FillRect(m.x + 18, m.y + 2, m.w - 36, 2, C_ACCENT);
    /* user / system card */
    FillCircle(m.x + 34, m.y + 34, 20, C_ACCENT_D);
    RingCircle(m.x + 34, m.y + 34, 20, 2, C_ACCENT);
    DrawMark(m.x + 22, m.y + 22, 24, C_TEXT, C_ACCENT_D);
    DrawText("cybermode v16", m.x + 66, m.y + 16, 3, 3, C_TEXT);
    DrawText("ohos 5.0.3 liteos-a", m.x + 66, m.y + 40, 2, 2, C_MUTED);
    snprintf(head, sizeof(head), "%d apps", APP_COUNT);
    Panel(m.x + m.w - 132, m.y + 16, 112, 30, 10, C_PANEL_HI, C_EDGE_HI);
    DrawTextCentered(head, m.x + m.w - 76, m.y + 24, 2, 2, C_ACCENT);
    /* search box: type to filter, Enter opens the first match */
    Panel(m.x + m.w - 232, m.y + 48, 216, 24, 8, C_PANEL, C_EDGE_HI);
    DrawText(g_searchLen ? g_search : "type to search", m.x + m.w - 220, m.y + 53, 2, 2,
             g_searchLen ? C_TEXT : C_DIM);
    FillRect(m.x + 16, m.y + MENU_HEAD - 8, m.w - 32, 1, C_EDGE);
    /* app grid */
    for (i = 0; i < APP_COUNT; i++) {
        struct Rect r = MenuItemRect(i);
        int hot = (g_hitKind == HIT_MENU_ITEM && g_hitIndex == i);
        int pressed = hot && g_btnDown;
        int lift = hot ? 2 : 0;
        r.y += slide - lift;
        Shadow(r.x, r.y, r.w, r.h, 14);
        Panel(r.x, r.y, r.w, r.h, 14, hot ? C_PANEL_HI : C_PANEL,
              hot ? kAppColor[i] : C_EDGE);
        if (!AppMatchesSearch(i)) {
            BlendRoundRect(r.x, r.y, r.w, r.h, 14, C_BG, 170);
        }
        FillRect(r.x + 14, r.y + 1, r.w - 28, 2, hot ? kAppColor[i] : kAppColorDark[i]);
        DrawAppIconTile(i, r.x + r.w / 2 - 22, r.y + 8 + (pressed ? 1 : 0), 44, hot, pressed);
        DrawTextCentered(kAppUiNames[i], r.x + r.w / 2, r.y + 58, 2, 2, C_TEXT);
        DrawTextCentered(kAppTags[i], r.x + r.w / 2, r.y + 76, 2, 2, C_DIM);
        if (g_running[i]) {
            FillCircle(r.x + r.w - 14, r.y + 14, 4, kAppColor[i]);
            FillCircle(r.x + r.w - 14, r.y + 14, 2, C_PANEL);
        }
    }
}

/* Static wallpaper: gradient, two ring clusters and a dot grid. It is a pure
 * function of position, so a clipped partial repaint reproduces exactly the
 * pixels it overwrites, and nothing here moves or repaints while idle. The
 * decoration is skipped when the clip rectangle cannot see it, which keeps a
 * pointer-sized repaint cheap under TCG. */
static int ClipSees(int x, int y, int w, int h)
{
    return x < g_clipX + g_clipW && g_clipX < x + w && y < g_clipY + g_clipH &&
           g_clipY < y + h;
}

static void DrawWallpaper(void)
{
    int gx;
    int gy;
    GradientV(0, 0, WIDTH, HEIGHT, C_BG2, C_BG);
    if (ClipSees(730, -40, 280, 240)) {
        RingCircle(892, 66, 118, 1, C_EDGE);
        RingCircle(892, 66, 84, 1, C_PANEL_HI);
        RingCircle(892, 66, 50, 2, C_EDGE);
        FillCircle(892, 66, 3, C_ACCENT_D);
    }
    if (ClipSees(-60, 300, 260, 220)) {
        RingCircle(44, 448, 104, 1, C_EDGE);
        RingCircle(44, 448, 68, 1, C_PANEL_HI);
    }
    if (ClipSees(736, 236, 224, 196)) {
        for (gy = 248; gy <= 408; gy += 32) {
            for (gx = 752; gx <= 928; gx += 32) {
                FillCircle(gx, gy, 1, C_DIM);
            }
        }
    }
    if (ClipSees(620, -80, 340, 260)) {
        RingCircle(800, 40, 150, 2, kAppColorDark[3]);
        RingCircle(800, 40, 122, 1, kAppColorDark[4]);
        RingCircle(800, 40, 94, 1, kAppColorDark[0]);
    }
    if (ClipSees(-80, 260, 300, 220)) {
        RingCircle(60, 430, 132, 1, kAppColorDark[5]);
        RingCircle(60, 430, 96, 1, kAppColorDark[1]);
    }
    /* soft colour glows behind the glass panels */
    if (ClipSees(560, -120, 420, 320)) {
        RingCircle(760, 40, 190, 26, C_GLOW);
        RingCircle(760, 40, 150, 18, kAppColorDark[3]);
    }
    if (ClipSees(-140, 220, 380, 300)) {
        RingCircle(40, 420, 170, 22, kAppColorDark[5]);
        RingCircle(40, 420, 128, 14, kAppColorDark[1]);
    }
    FillRect(0, TASKBAR_Y - 2, 240, 1, C_ACCENT_D);
}

static void DrawHome(void)
{
    char line[96];
    int i;
    struct tm lt;
    time_t now = RtcNow();

    if (now == 0) {
        now = time(NULL);
    }

    /* desktop shortcuts for all six apps down the left edge */
    for (i = 0; i < SHORTCUT_COUNT; i++) {
        int app = kPinned[i];
        struct Rect r = ShortcutRect(i);
        int hot = (g_hitKind == HIT_TILE && g_hitIndex == app);
        int pressed = hot && g_btnDown;
        int lift = hot ? 2 : 0;
        Shadow(r.x, r.y - lift, r.w, r.h, 12);
        GlassPanel(r.x, r.y - lift, r.w, r.h, 12, hot ? C_GLASS_HI : C_GLASS, 205,
                   hot ? kAppColor[app] : C_EDGE);
        FillRect(r.x + 1, r.y - lift + 12, 3, r.h - 24, hot ? kAppColor[app] : kAppColorDark[app]);
        DrawText(">", r.x + r.w - 18, r.y - lift + 20, 2, 3, hot ? kAppColor[app] : C_DIM);
        DrawAppIconTile(app, r.x + 10, r.y - lift + 9, 38, hot, pressed);
        DrawText(kAppShort[app], r.x + 58, r.y - lift + 13 + (pressed ? 1 : 0), 2, 3,
                 hot ? kAppColor[app] : C_TEXT);
        DrawText(kAppTags[app], r.x + 58, r.y - lift + 32 + (pressed ? 1 : 0), 2, 2, C_DIM);
        if (g_running[app]) {
            FillCircle(r.x + r.w - 14, r.y - lift + 12, 4, kAppColor[app]);
        }
    }

    /* hero glass panel */
    {
        int hx = 236;
        int hy = 46;
        int hw = 700;
        int hh = 108;
        Shadow(hx, hy, hw, hh, 16);
        GlassPanel(hx, hy, hw, hh, 16, C_GLASS, 190, C_EDGE_HI);
        FillRect(hx + 18, hy + 2, hw - 36, 2, C_ACCENT);
        DrawMark(hx + 22, hy + 22, 44, C_ACCENT, C_PANEL);
        DrawText("cybermode", hx + 82, hy + 18, 4, 4, C_TEXT);
        Panel(hx + 82 + TextWidth("cybermode", 4, 4) + 14, hy + 20, 62, 26, 8, C_ACCENT_D,
              C_ACCENT);
        DrawTextCentered("v16", hx + 82 + TextWidth("cybermode", 4, 4) + 45, hy + 26, 2, 3,
                         C_TEXT);
        if (now > 1600000000) {
            CairoNow(now, &lt, NULL);
            snprintf(line, sizeof(line), "%s %02d %s %04d - cairo", kWday[lt.tm_wday % 7],
                     lt.tm_mday, kMon[lt.tm_mon % 12], lt.tm_year + 1900);
            DrawText(line, hx + 84, hy + 58, 2, 3, C_MUTED);
        }
        DrawText("multitasking windows", hx + 84, hy + 80, 2, 2,
                 C_DIM);
        for (i = 0; i < 6; i++) {
            DrawAppIconTile(i, hx + hw - 236 + i * 38, hy + 58, 30, 0, 0);
        }
    }

    /* live widgets; Settings can hide them */
    if (g_showCards) {
        static const char *titles[3] = {"system", "display", "input"};
        for (i = 0; i < 3; i++) {
            int cx = 236 + i * 238;
            int cy = 168;
            int w = 224;
            int h = 118;
            Shadow(cx, cy, w, h, 14);
            GlassPanel(cx, cy, w, h, 14, C_GLASS, 200, C_EDGE);
            FillRect(cx + 14, cy + 2, w - 28, 2, kAppColor[i]);
            FillCircle(cx + w - 20, cy + 22, 5, kAppColor[i]);
            FillCircle(cx + w - 20, cy + 22, 2, C_PANEL);
            DrawText(titles[i], cx + 16, cy + 14, 2, 3, kAppColor[i]);
            if (i == 0) {
                DrawText("openharmony 5.0.3", cx + 16, cy + 40, 2, 2, C_TEXT);
                DrawText("liteos-a cortex-a7", cx + 16, cy + 60, 2, 2, C_MUTED);
                if (g_memOk) {
                    snprintf(line, sizeof(line), "ram %lu/%lu mb", g_memFreeKb / 1024,
                             g_memTotalKb / 1024);
                    DrawText(line, cx + 16, cy + 84, 2, 2, C_ACCENT_TEXT);
                }
            } else if (i == 1) {
                DrawText("960 X 480 X 32", cx + 16, cy + 40, 2, 2, C_TEXT);
                DrawText("virtio-gpu fb", cx + 16, cy + 60, 2, 2, C_MUTED);
                DrawText("off-screen frame", cx + 16, cy + 84, 2, 2, C_ACCENT_TEXT);
            } else {
                DrawText("tablet + keyboard", cx + 16, cy + 40, 2, 2, C_TEXT);
                snprintf(line, sizeof(line), "events %06d", g_events);
                DrawText(line, cx + 16, cy + 60, 2, 2, C_MUTED);
                DrawText(g_inputFd >= 0 ? "input ready" : "no input device", cx + 16, cy + 84,
                         2, 2, C_ACCENT_D);
            }
        }
    }

    /* window-controls guide, so exit/minimise/maximise are discoverable */
    {
        int gx = 236;
        int gy = 300;
        int gw = 592;
        int gh = 104;
        Shadow(gx, gy, gw, gh, 14);
        GlassPanel(gx, gy, gw, gh, 14, C_GLASS, 200, C_EDGE);
        DrawText("window controls", gx + 18, gy + 14, 2, 3, C_ACCENT);
        DrawText("drag, resize, stack - f3 switches windows", gx + 18, gy + 34, 2, 2, C_DIM);
        /* minimise */
        Panel(gx + 18, gy + 56, 44, 28, 8, C_TILE, C_EDGE_HI);
        FillRect(gx + 30, gy + 74, 20, 3, C_TEXT);
        DrawText("minimize", gx + 72, gy + 64, 2, 2, C_TEXT);
        /* maximise */
        Panel(gx + 196, gy + 56, 44, 28, 8, C_TILE, C_EDGE_HI);
        Panel(gx + 208, gy + 63, 20, 14, 2, C_TILE, C_TEXT);
        DrawText("maximize", gx + 250, gy + 64, 2, 2, C_TEXT);
        /* exit */
        Panel(gx + 374, gy + 56, 44, 28, 8, C_DANGER_D, C_DANGER);
        DrawCross(gx + 388, gy + 63, 16, C_TEXT);
        DrawText("exit app", gx + 428, gy + 64, 2, 2, C_TEXT);
    }
    DrawText("start, dock or keys 1-0 open apps - f3 switches", 236, 416, 2, 2, C_DIM);
    {
        struct Rect b = SurpriseBadgeRect();
        int hot = (g_hitKind == HIT_SURPRISE);
        int pressed = hot && g_btnDown;
        Panel(b.x, b.y, b.w, b.h, 8, pressed ? C_ACCENT_D : (hot ? C_PANEL_HI : C_PANEL),
              hot ? C_ACCENT : C_EDGE_HI);
        DrawMark(b.x + 8, b.y + 7 + (pressed ? 1 : 0), 16, hot ? C_TEXT : C_ACCENT,
                 pressed ? C_ACCENT_D : C_PANEL);
        DrawText("v16", b.x + 30, b.y + 8 + (pressed ? 1 : 0), 2, 3, C_TEXT);
    }
}

static struct Rect ClockSecondsRect(void)
{
    struct Rect r;
    r.w = TextWidth("00:00:00 PM", 4, 4) + 8;
    r.x = CX + 390 + (CW - 390) / 2 - r.w / 2;
    r.y = CY + 68;
    r.h = 34;
    return r;
}
/* ---------- app screens: each one draws inside the window content area ---------- */

static void DrawChip(int x, int y, const char *label, uint32_t color)
{
    int w = TextWidth(label, 2, 2) + 20;
    Panel(x, y, w, 24, 6, C_PANEL_HI, color);
    DrawText(label, x + 10, y + 5, 2, 2, color);
}

/* frame, title bar, close control and hint strip shared by every app window */
static void DrawWindowButton(struct Rect r, int kind, const char *label)
{
    int hot = (g_hitApp == g_drawApp && g_hitKind == kind);
    int pressed = hot && g_btnDown;
    uint32_t fill = C_TILE;
    uint32_t edge = C_EDGE_HI;
    if (kind == HIT_CLOSE || kind == HIT_EXIT) {
        fill = pressed ? C_DANGER : (hot ? C_DANGER_D : C_TITLE);
        edge = hot ? C_DANGER : C_EDGE;
    } else if (hot) {
        fill = pressed ? C_ACCENT_D : C_TILE_HI;
        edge = C_ACCENT;
    }
    BlendRoundRect(r.x, r.y + 2, r.w, r.h, 8, 0x00020810u, 80);
    Panel(r.x, r.y, r.w, r.h, 8, fill, edge);
    if (kind == HIT_CLOSE) {
        DrawCross(r.x + r.w / 2 - 7, r.y + 7, 14, hot ? C_TEXT : C_MUTED);
    } else if (kind == HIT_MINIMIZE) {
        FillRect(r.x + 12, r.y + r.h - 9, r.w - 24, 3, hot ? C_TEXT : C_MUTED);
    } else if (kind == HIT_MAXIMIZE) {
        if (g_winMax) {
            Panel(r.x + 15, r.y + 6, 16, 12, 2, fill, hot ? C_TEXT : C_MUTED);
            Panel(r.x + 11, r.y + 10, 16, 12, 2, fill, hot ? C_TEXT : C_MUTED);
        } else {
            Panel(r.x + 13, r.y + 6, 18, 16, 2, fill, hot ? C_TEXT : C_MUTED);
        }
    } else if (label != NULL) {
        DrawTextCentered(label, r.x + r.w / 2, r.y + 6, 2, 2, C_TEXT);
    }
}

/* frame, title bar, window controls and hint strip shared by every app */
static void DrawWindowChrome(int app)
{
    int grab = (g_hitApp == g_drawApp && g_hitKind == HIT_TITLE);

    Shadow(g_winX, g_winY, WIN_W, WIN_H, 18);
    Panel(g_winX, g_winY, WIN_W, WIN_H, 18, C_PANEL,
          app == g_focus ? kAppColor[app] : C_EDGE);

    GradientRoundTop(g_winX + 1, g_winY + 1, WIN_W - 2, TITLE_H, 17,
                     app == g_focus ? C_GLASS_HI : C_TITLE_HI, C_TITLE);
    FillRect(g_winX + 18, g_winY + 2, WIN_W - 36, 1, C_EDGE_HI);
    FillRect(g_winX + 1, g_winY + TITLE_H, WIN_W - 2, 2, kAppColor[app]);

    DrawAppIconTile(app, g_winX + 10, g_winY + 7, 30, grab, grab && g_btnDown);
    DrawText(kAppUiNames[app], g_winX + 52, g_winY + 9, 2, 3,
             app == g_focus ? C_TEXT : C_MUTED);
    DrawText(kAppTags[app], g_winX + 52, g_winY + 27, 2, 2, C_DIM);
    if (g_winMax) {
        DrawText("maximized", g_winX + 52 + TextWidth(kAppUiNames[app], 2, 3) + 18,
                 g_winY + 9, 2, 2, kAppColor[app]);
    }

    DrawWindowButton(MinimizeRect(), HIT_MINIMIZE, NULL);
    DrawWindowButton(MaximizeRect(), HIT_MAXIMIZE, NULL);
    DrawWindowButton(CloseRect(), HIT_CLOSE, NULL);

    /* recessed content well */
    Panel(CX - 8, CY - 6, CW + 16, CH + 14, 12, C_BG2, C_EDGE);

    FillRect(CX, g_winY + WIN_H - 38, CW, 1, C_EDGE);
    DrawText(kAppHints[app], CX, g_winY + WIN_H - 24, 2, 2, C_DIM);
    DrawWindowButton(ExitRect(), HIT_EXIT, "exit app");
    if (!g_winMax) {
        /* resize grip: three diagonal strokes in the bottom-right corner */
        int gx = g_winX + WIN_W - 16;
        int gy = g_winY + WIN_H - 16;
        int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_RESIZE);
        uint32_t ink = hot ? C_ACCENT : C_DIM;
        ThickLine(gx + 12, gy, gx, gy + 12, 2, ink);
        ThickLine(gx + 12, gy + 5, gx + 5, gy + 12, 2, ink);
        ThickLine(gx + 12, gy + 10, gx + 10, gy + 12, 2, ink);
    }
}

#define NOTES_WRAP 56
#define NOTES_TOP (CY + 36)
#define NOTES_STEP 20
#define NOTES_BOTTOM (CONTENT_BOTTOM - 30)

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

    DrawText("/storage/data/notes.txt", CX, CY + 2, 2, 2, C_ACCENT);
    DrawChip(CX + CW - 108, CY - 4, "autosave", C_ACCENT_D);
    FillRect(CX + 42, NOTES_TOP - 4, 1, NOTES_BOTTOM - NOTES_TOP + 8, C_EDGE);
    FillRect(CX, CY + 24, CW, 1, C_EDGE);

    /* the caret always sits at the end of the text, so the panel follows the tail
     * of a note that is longer than the window instead of hiding the new lines */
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
                char num[8];
                snprintf(num, sizeof(num), "%d", lineNo + 1);
                DrawTextRight(num, CX + 34, y, 2, 2, C_DIM);
                DrawText(line, CX + 52, y, 2, 2, C_TEXT);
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
                DrawText(line, CX + 52, y, 2, 2, C_TEXT);
            }
            FillRect(CX + 52 + TextWidth(line, 2, 2) + 3, y, 2, 14, C_ACCENT);
        }
    }

    if (g_notesLen == 0) {
        DrawText("start typing to write a note", CX + 52, NOTES_TOP, 2, 3, C_MUTED);
    }
    if (skip > 0) {
        snprintf(foot, sizeof(foot), "LAST %d OF %d LINES", visible, total);
    } else if (total == 1) {
        snprintf(foot, sizeof(foot), "1 line");
    } else {
        snprintf(foot, sizeof(foot), "%d lines", total);
    }
    DrawText(foot, CX, CONTENT_BOTTOM - 12, 2, 2, C_DIM);
    snprintf(foot, sizeof(foot), "%u BYTES SAVED", (unsigned)g_notesLen);
    DrawTextRight(foot, CX + CW, CONTENT_BOTTOM - 12, 2, 2, C_DIM);
}

static void DrawCalculatorScreen(void)
{
    static const char *keys[4][4] = {
        {"7", "8", "9", "/"}, {"4", "5", "6", "*"},
        {"1", "2", "3", "-"}, {"C", "0", "=", "+"}
    };
    int row;
    int col;

    Panel(CX, CY, CW, 54, 10, C_PANEL_HI, C_EDGE);
    DrawText("result", CX + 14, CY + 6, 2, 2, C_ACCENT);
    DrawTextRight(g_calcDisplay, CX + CW - 16, CY + 14, 4, 5, C_TEXT);
    if (g_calcPending != 0) {
        char pend[24];
        snprintf(pend, sizeof(pend), "PENDING %c", g_calcPending);
        DrawText(pend, CX + 64, CY + 30, 2, 2, C_DIM);
    }
    {
        struct Rect d = CalcDotRect();
        int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_CALC && g_hitIndex == 16);
        Panel(d.x, d.y, d.w, d.h, 6, hot ? C_TILE_HI : C_TILE, hot ? C_ACCENT : C_EDGE);
        DrawTextCentered(".", d.x + d.w / 2, d.y + 1, 3, 4, C_TEXT);
    }

    for (row = 0; row < 4; row++) {
        for (col = 0; col < 4; col++) {
            struct Rect r = CalcKeyRect(row, col);
            int index = row * 4 + col;
            int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_CALC && g_hitIndex == index);
            int pressed = hot && g_btnDown;
            int accent = (index == 15 || index == 3 || index == 7 || index == 11);
            int equals = (index == 14);
            uint32_t fill = equals ? (pressed ? C_ACCENT_D : C_ACCENT)
                                   : (pressed ? C_ACCENT_D : (hot ? C_TILE_HI : C_TILE));
            uint32_t ink = equals ? C_BG : (accent ? C_ACCENT : C_TEXT);
            FillRoundRect(r.x, r.y, r.w, r.h, 8, fill);
            FillRect(r.x + 1, r.y + 1, r.w - 2, 1, hot && !equals ? C_EDGE_HI : fill);
            DrawTextCentered(keys[row][col], r.x + r.w / 2, r.y + 11, 3, 4,
                             equals ? C_BG : ink);
        }
    }
}

static void DrawSmallFileIcon(int x, int y, char kind, uint32_t ink, uint32_t hole)
{
    if (kind == 'U') {
        ThickLine(x + 10, y + 15, x + 10, y + 3, 3, ink);
        ThickLine(x + 10, y + 3, x + 4, y + 9, 3, ink);
        ThickLine(x + 10, y + 3, x + 16, y + 9, 3, ink);
        return;
    }
    if (kind == 'H') {
        FillRoundRect(x + 2, y + 1, 15, 18, 3, ink);
        DrawText("H", x + 5, y + 3, 2, 2, hole);
    } else if (kind == 'D') {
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

    if (g_filePreviewOpen) {
        struct Rect b = ListButtonRect();
        int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_LIST);
        DrawText(g_filePreviewName, CX, CY + 2, 2, 2, C_ACCENT);
        Panel(b.x, b.y, b.w, b.h, 8, hot ? C_TILE_HI : C_PANEL_HI, hot ? C_ACCENT : C_EDGE);
        DrawTextCentered("list", b.x + b.w / 2, b.y + 7, 2, 3, hot ? C_ACCENT : C_TEXT);
        if (IsHapName(g_filePreviewName)) {
            struct Rect hb = HapInstallRect();
            int hhot = (g_hitApp == g_drawApp && g_hitKind == HIT_HAP);
            Panel(hb.x, hb.y, hb.w, hb.h, 8, hhot ? C_ACCENT_D : C_TILE,
                  hhot ? C_ACCENT : C_WARN);
            DrawTextInRect("install", hb, 0, 2, hhot ? C_TEXT : C_WARN);
        }
        FillRect(CX, CY + 28, CW, 1, C_EDGE);
        {
            size_t i = 0;
            int y = CY + 38;
            int n = 0;
            int skipped = 0;
            char buf[96];
            int bottom = CONTENT_BOTTOM - 30;
            while (i < g_filePreviewLen && y < bottom) {
                char c = g_filePreview[i++];
                if (c == '\r') {
                    continue;
                }
                if (c == '\n' || n >= 74) {
                    buf[n] = '\0';
                    if (skipped >= g_previewScroll) {
                        DrawText(buf, CX + 4, y, 2, 2,
                                 g_filePreviewError ? C_WARN : C_TEXT);
                        y += 18;
                    } else {
                        skipped++;
                    }
                    n = 0;
                    if (c == '\n') {
                        continue;
                    }
                }
                if ((unsigned char)c < 32 || (unsigned char)c > 126) {
                    c = '?';
                }
                buf[n++] = c;
            }
            if (n > 0 && y < bottom) {
                buf[n] = '\0';
                DrawText(buf, CX + 4, y, 2, 2, C_TEXT);
            }
            if (g_filePreviewLen == 0) {
                DrawText("file is empty", CX + 4, CY + 38, 2, 3, C_MUTED);
            }
        }
        {
            int total = FilesPreviewLineCount();
            int fit = ((CONTENT_BOTTOM - 30) - (CY + 38)) / 18 + 1;
            char note[48];
            if (g_filePreviewLen + 1 >= sizeof(g_filePreview)) {
                snprintf(note, sizeof(note), "preview capped at 2kb");
            } else if (total > fit) {
                snprintf(note, sizeof(note), "first %d of %d lines", fit, total);
            } else if (total == 1) {
                snprintf(note, sizeof(note), "1 line");
            } else {
                snprintf(note, sizeof(note), "%d lines", total);
            }
            DrawText(note, CX, CONTENT_BOTTOM - 12, 2, 2, C_DIM);
        }
        snprintf(line, sizeof(line), "%u bytes read only", (unsigned)g_filePreviewLen);
        DrawTextRight(line, CX + CW, CONTENT_BOTTOM - 12, 2, 2, C_DIM);
        return;
    }

    {
        const char *shown = g_dir;
        size_t len = strlen(g_dir);
        while (TextWidth(shown, 2, 2) > 600 && len > 12) {
            shown++;
            len--;
        }
        DrawText(shown, CX, CY + 2, 2, 2, C_ACCENT);
    }
    snprintf(line, sizeof(line), "%d items", g_fileCount);
    DrawTextRight(line, CX + CW, CY + 2, 2, 2, C_MUTED);
    FillRect(CX, CY + 26, CW, 1, C_EDGE);
    if (!g_filesAvailable) {
        DrawText("storage folder is unavailable", CX + 4, CY + 40, 2, 3, C_WARN);
        return;
    }
    {
        int fit = FilesVisibleRows();
        while (row < fit && g_fileScroll + row < g_fileCount) {
        int idx = g_fileScroll + row;
        struct Rect r = FileRowRect(row);
        int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_FILE && g_hitIndex == idx);
        if (hot) {
            FillRoundRect(r.x, r.y, r.w, r.h, 6, C_TILE_HI);
            FillRect(r.x, r.y + 4, 3, r.h - 8, C_ACCENT);
        }
        DrawSmallFileIcon(r.x + 12, r.y + 2, g_fileTypes[idx], hot ? C_ACCENT : C_TEXT,
                          hot ? C_TILE_HI : C_PANEL);
        snprintf(line, sizeof(line), "%.60s", g_fileNames[idx]);
        DrawText(line, r.x + 42, r.y + 5, 2, 2, hot ? C_ACCENT : C_TEXT);
        if (g_fileTypes[idx] == 'D') {
            DrawTextRight("dir", r.x + r.w - 12, r.y + 5, 2, 2, C_MUTED);
        } else if (g_fileTypes[idx] == 'S') {
            DrawTextRight("system apps", r.x + r.w - 12, r.y + 5, 2, 2, C_ACCENT);
        } else if (g_fileTypes[idx] == 'H') {
            snprintf(line, sizeof(line), "hap %u b", g_fileSizes[idx]);
            DrawTextRight(line, r.x + r.w - 12, r.y + 5, 2, 2, C_WARN);
        } else if (g_fileTypes[idx] == 'C') {
            snprintf(line, sizeof(line), "cmap %u b", g_fileSizes[idx]);
            DrawTextRight(line, r.x + r.w - 12, r.y + 5, 2, 2, C_ACCENT);
        } else if (g_fileTypes[idx] == 'F') {
            snprintf(line, sizeof(line), "%u b", g_fileSizes[idx]);
            DrawTextRight(line, r.x + r.w - 12, r.y + 5, 2, 2, C_MUTED);
        }
            row++;
        }
        if (g_fileScroll + row < g_fileCount || g_fileScroll > 0) {
            snprintf(line, sizeof(line), "items %d-%d of %d - pgdn more",
                     g_fileCount ? g_fileScroll + 1 : 0, g_fileScroll + row, g_fileCount);
            DrawText(line, CX + 4, CONTENT_BOTTOM - 12, 2, 2, C_MUTED);
        }
    }
    if (row == 0) {
        DrawText("no files yet - the notes app saves here", CX + 4, CY + 40, 2, 3, C_MUTED);
    }
    FillRect(CX, CONTENT_BOTTOM - 22, CW, 1, C_EDGE);
    DrawText("text preview up to 2kb", CX, CONTENT_BOTTOM - 12, 2, 2, C_DIM);
    DrawTextRight("storage ready", CX + CW, CONTENT_BOTTOM - 12, 2, 2, C_ACCENT_TEXT);
}

static void DrawClockScreen(void)
{
    char line[64];
    time_t utc = RtcNow();
    struct tm lt;
    struct tm gt;
    int off = 0;
    int cx = CX + 190;
    int cy = CY + CH / 2;
    int r = CH / 2 - 34;
    if (r > 96) {
        r = 96;
    }
    if (r < 56) {
        r = 56;
    }

    if (utc == 0) {
        utc = time(NULL);
    }
    CairoNow(utc, &lt, &off);
    {
        /* UTC broken down with the same civil-date math, no libc timezone */
        long days = (long)(utc / 86400);
        long secs = (long)(utc % 86400);
        int y, mo, d;
        if (secs < 0) {
            secs += 86400;
            days--;
        }
        CivilFromDays(days, &y, &mo, &d);
        gt.tm_year = y - 1900;
        gt.tm_mon = mo - 1;
        gt.tm_mday = d;
        gt.tm_hour = (int)(secs / 3600);
        gt.tm_min = (int)((secs % 3600) / 60);
        gt.tm_sec = (int)(secs % 60);
        gt.tm_wday = WeekdayFromDays(days);
    }

    Panel(CX, CY, 380, CH, 12, C_PANEL_HI, C_EDGE);
    DrawText("cairo", CX + 16, CY + 12, 2, 3, C_ACCENT);
    DrawTextRight("analog", CX + 364, CY + 12, 2, 2, C_DIM);
    RingCircle(cx, cy, r, 2, C_EDGE_HI);
    RingCircle(cx, cy, r - 10, 1, C_EDGE);
    /* hour ticks */
    {
        int i;
        for (i = 0; i < 12; i++) {
            int a = i * 30;
            int x0 = cx + (r - 16) * SinDeg(a) / 1024;
            int y0 = cy - (r - 16) * CosDeg(a) / 1024;
            int x1 = cx + (r - 6) * SinDeg(a) / 1024;
            int y1 = cy - (r - 6) * CosDeg(a) / 1024;
            ThickLine(x0, y0, x1, y1, i % 3 == 0 ? 5 : 3, i % 3 == 0 ? C_ACCENT_D : C_EDGE_HI);
        }
    }
    {
        int hourDeg = (lt.tm_hour % 12) * 30 + lt.tm_min / 2;
        int minDeg = lt.tm_min * 6 + lt.tm_sec / 10;
        int secDeg = lt.tm_sec * 6;
        ThickLine(cx, cy, cx + (r - 44) * SinDeg(hourDeg) / 1024,
                  cy - (r - 44) * CosDeg(hourDeg) / 1024, 9, C_TEXT);
        ThickLine(cx, cy, cx + (r - 24) * SinDeg(minDeg) / 1024,
                  cy - (r - 24) * CosDeg(minDeg) / 1024, 6, C_ACCENT);
        ThickLine(cx, cy, cx + (r - 16) * SinDeg(secDeg) / 1024,
                  cy - (r - 16) * CosDeg(secDeg) / 1024, 2, C_DANGER);
        FillCircle(cx, cy, 6, C_ACCENT);
    }
    DrawTextCentered("cairo local time", cx, CY + CH - 26, 2, 2, C_DIM);

    Panel(CX + 396, CY, CW - 396, CH, 12, C_PANEL_HI, C_EDGE);
    DrawText("utc", CX + 412, CY + 12, 2, 2, C_ACCENT);
    FormatHm(&gt, line, sizeof(line));
    DrawTextCentered(line, CX + 396 + (CW - 396) / 2, CY + 22, 6, 5, C_TEXT);
    snprintf(line, sizeof(line), "%02d:%02d:%02d", gt.tm_hour, gt.tm_min, gt.tm_sec);
    DrawTextCentered(line, CX + 396 + (CW - 396) / 2, CY + 72, 4, 4, C_TEXT);
    snprintf(line, sizeof(line), "%s %02d %s %04d", kWday[gt.tm_wday % 7], gt.tm_mday,
             kMon[gt.tm_mon % 12], gt.tm_year + 1900);
    DrawTextCentered(line, CX + 396 + (CW - 396) / 2, CY + 104, 2, 3, C_MUTED);
    FillRect(CX + 408, CY + 126, CW - 420, 1, C_EDGE);
    DrawText("local offset", CX + 412, CY + 138, 2, 2, C_MUTED);
    snprintf(line, sizeof(line), "UTC+%d", off / 3600);
    DrawTextRight(line, CX + CW - 16, CY + 138, 2, 2, C_TEXT);
    DrawText("daylight saving", CX + 412, CY + 162, 2, 2, C_MUTED);
    DrawTextRight((off == CAIRO_DST_OFFSET) ? "active" : "not active", CX + CW - 16, CY + 162, 2,
                  2, C_TEXT);
    DrawText("time source", CX + 412, CY + 186, 2, 2, C_MUTED);
    DrawTextRight("pl031 + cairo", CX + CW - 16, CY + 186, 2, 2, C_TEXT);
    DrawText("epoch", CX + 412, CY + 210, 2, 2, C_MUTED);
    snprintf(line, sizeof(line), "%lu", (unsigned long)utc);
    DrawTextRight(line, CX + CW - 16, CY + 210, 2, 2, C_TEXT);
}

static void DrawSystemScreen(void)
{
    static const char *labels[9] = {
        "operating system", "kernel", "board", "processor", "memory",
        "display", "framebuffer", "input", "uptime"
    };
    char mem[32];
    char up[32];
    const char *values[9];
    int i;
    int split = CX + 560;

    if (g_memOk) {
        snprintf(mem, sizeof(mem), "%lu free of %lu mb", g_memFreeKb / 1024, g_memTotalKb / 1024);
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
        snprintf(up, sizeof(up), "unknown");
    }

    values[0] = "openharmony 5.0.3 small";
    values[1] = "liteos-a 3.0";
    values[2] = "qemu arm virt";
    values[3] = "cortex-a7 x 1";
    values[4] = mem;
    values[5] = "960 X 480 X 32";
    values[6] = "direct mmap /dev/fb0";
    values[7] = "virtio tablet + keyboard";
    values[8] = up;

    Panel(CX, CY, CW, CH, 12, C_PANEL_HI, C_EDGE);
    for (i = 0; i < 9; i++) {
        int y = CY + 10 + i * ((CH - 24) / 9);
        DrawText(labels[i], CX + 16, y, 2, 2, C_MUTED);
        DrawText(values[i], CX + 220, y, 2, 2, i == 0 ? C_ACCENT : C_TEXT);
        if (i < 8) {
            FillRect(CX + 16, y + 16, 520, 1, C_EDGE);
        }
    }
    FillRect(split, CY + 12, 1, CH - 24, C_EDGE);
    DrawAppIcon(4, split + 56, CY + 18, 64, C_ACCENT_D, C_PANEL_HI);
    DrawTextCentered("cybermode v16", split + 96, CY + 92, 2, 3, C_TEXT);
    snprintf(up, sizeof(up), "%d BUILT-IN APPS", APP_COUNT);
    DrawTextCentered(up, split + 96, CY + 114, 2, 2, C_MUTED);
    DrawTextCentered("github actions build", split + 96, CY + 134, 2, 2, C_DIM);
    DrawTextCentered("qemu verified build", split + 96, CY + 154, 2, 2, C_DIM);
    DrawTextCentered("direct framebuffer", split + 96, CY + CH - 26, 2, 2, C_DIM);
}


/* one labelled row of choices; the chosen value is filled with the accent */
static void DrawSettingRow(int row, const char *label, const char *hint, const char *const *opts,
                           int first, int count, int chosen, int enabled)
{
    int y = CY + 44 + row * SETTING_ROW_H;
    int i;
    DrawText(label, CX + 16, y + 4, 2, 3, C_TEXT);
    if (hint != NULL) {
        DrawText(hint, CX + 16, y + 22, 2, 2, C_DIM);
    }
    for (i = 0; i < count; i++) {
        int index = first + i;
        struct Rect r = SettingButtonRect(index);
        int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_SETTING && g_hitIndex == index);
        int pressed = hot && g_btnDown;
        int on = (chosen == i);
        uint32_t fill = on ? (pressed ? C_ACCENT_D : C_ACCENT) : (hot ? C_TILE_HI : C_TILE);
        uint32_t ink = on ? C_BG : (hot ? C_TEXT : C_MUTED);
        FillRoundRect(r.x, r.y, r.w, r.h, 8, fill);
        FillRect(r.x + 1, r.y + 1, r.w - 2, 1, on ? C_ACCENT : (hot ? C_EDGE_HI : C_EDGE));
        DrawTextCentered(opts[i], r.x + r.w / 2, r.y + 8, 2, 3, ink);
        (void)enabled;
    }
}

static void DrawSettingsScreen(void)
{
    static const char *accentOpts[3] = {"blue", "amber", "green"};
    static const char *clockOpts[2] = {"24 hour", "12 hour"};
    static const char *cardOpts[2] = {"show", "hide"};
    static const char *onOff[2] = {"off", "ON"};
    static const char *tabs[2] = {"general", "connectivity"};
    char line[96];
    int i;
    int y = CY + 44 + 3 * SETTING_ROW_H;

    for (i = 0; i < 2; i++) {
        struct Rect r = SettingTabRect(i);
        int on = (g_settingsTab == i);
        int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_TAB && g_hitIndex == i);
        Panel(r.x, r.y, r.w, r.h, 8, on ? C_ACCENT_D : (hot ? C_TILE_HI : C_TILE),
              on ? C_ACCENT : C_EDGE);
        DrawTextInRect(tabs[i], r, 0, 2, on ? C_TEXT : C_MUTED);
    }

    if (g_settingsTab == 0) {
        DrawSettingRow(0, "accent colour", "used everywhere", accentOpts, 0, 3, g_accentSel, 1);
        DrawSettingRow(1, "clock format", "header and clock app", clockOpts, 3, 2,
                       g_clock24 ? 0 : 1, 1);
        DrawSettingRow(2, "desktop cards", "quick facts on desktop", cardOpts, 5, 2,
                       g_showCards ? 0 : 1, 1);
        FillRect(CX + 16, y + 2, CW - 32, 1, C_EDGE);
        DrawText("saved to /storage/data/settings.txt", CX + 16, y + 12, 2, 2, C_MUTED);
        snprintf(line, sizeof(line), "ACCENT %s - CLOCK %s - CARDS %s",
                 accentOpts[g_accentSel], g_clock24 ? "24H" : "12H",
                 g_showCards ? "shown" : "hidden");
        DrawText(line, CX + 16, y + 32, 2, 2, C_ACCENT_TEXT);
        FillRoundRect(CX + CW - 132, y + 8, 116, 34, 8, C_ACCENT);
        DrawTextCentered(accentOpts[g_accentSel], CX + CW - 74, y + 17, 2, 3, C_BG);
    } else {
        DrawSettingRow(0, "wi-fi preference",
                       g_wifiHw ? "radio detected" : "no radio - saved only",
                       onOff, 7, 2, g_wifiPref ? 1 : 0, 1);
        DrawSettingRow(1, "bluetooth preference",
                       g_btHw ? "controller detected" : "no controller found",
                       onOff, 9, 2, g_btPref ? 1 : 0, 1);
        {
            struct Rect r = SettingButtonRect(11);
            int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_SETTING && g_hitIndex == 11);
            DrawText("hardware probe", CX + 16, CY + 44 + 2 * SETTING_ROW_H + 4, 2, 3, C_TEXT);
            snprintf(line, sizeof(line), "NETWORK INTERFACES: %d", g_netIfaces < 0 ? 0 : g_netIfaces);
            DrawText(line, CX + 16, CY + 44 + 2 * SETTING_ROW_H + 22, 2, 2, C_DIM);
            Panel(r.x, r.y, r.w, r.h, 8, hot ? C_TILE_HI : C_TILE, hot ? C_ACCENT : C_EDGE);
            DrawTextInRect("rescan hardware", r, 0, 2, C_TEXT);
        }
        FillRect(CX + 16, y + 2, CW - 32, 1, C_EDGE);
        DrawText("this image attaches no nic or radio in qemu.", CX + 16, y + 12, 2, 2, C_WARN);
        DrawText("preferences are saved; nothing connects yet.", CX + 16, y + 32, 2, 2, C_MUTED);
    }
    (void)line;
}


/* ---- V14 app screens ---- */
static void DrawTerminalScreen(void)
{
    int fit = (CH - 34) / 18;
    int start;
    int i;
    char prompt[128];
    const char *shown = g_termCwd;
    Panel(CX, CY, CW, CH, 10, 0x00121418u, C_EDGE);
    if (fit < 4) fit = 4;
    start = g_termCount - fit - g_termScroll;
    if (start < 0) start = 0;
    for (i = 0; i < fit && start + i < g_termCount; i++) {
        DrawText(g_term[start + i], CX + 14, CY + 10 + i * 18, 2, 2, 0x00D6DEE8u);
    }
    if (strncmp(shown, STORAGE_DIR, strlen(STORAGE_DIR)) == 0) {
        shown += strlen(STORAGE_DIR);
        if (shown[0] == '\0') shown = "~";
    }
    snprintf(prompt, sizeof(prompt), "%s@cybermode:%s%s %s_",
             g_termRoot ? "root" : "user", shown, g_termRoot ? "#" : "$", g_termInput);
    FillRect(CX + 10, CONTENT_BOTTOM - 30, CW - 20, 1, C_EDGE);
    DrawText(prompt, CX + 14, CONTENT_BOTTOM - 24, 2, 2,
             g_termRoot ? C_WARN : kAppColor[6]);
}
static void DrawBrowserScreen(void)
{
    static const char *nav[3] = {"<", ">", "H"};
    const struct Page *page = BrowseFind(g_browseUrl);
    int i;
    for (i = 0; i < 3; i++) {
        struct Rect r = BrowserNavRect(i);
        int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_BROWSER && g_hitIndex == i);
        Panel(r.x, r.y, r.w, r.h, 8, hot ? C_TILE_HI : C_TILE, hot ? C_ACCENT : C_EDGE);
        DrawTextInRect(nav[i], r, 0, 2, C_TEXT);
    }
    {
        struct Rect a = BrowserAddrRect();
        Panel(a.x, a.y, a.w, a.h, 8, 0x00121418u, g_browseEditing ? C_ACCENT : C_EDGE);
        DrawText(g_browseAddr, a.x + 12, a.y + 7, 2, 2, C_TEXT);
        if (g_browseEditing) {
            FillRect(a.x + 12 + TextWidth(g_browseAddr, 2, 2) + 2, a.y + 6, 8, 16, C_ACCENT);
        }
    }
    Panel(CX, CY + 40, CW, CH - 40, 10, C_PANEL_HI, C_EDGE);
    if (page != NULL) {
        DrawText(page->title, CX + 20, CY + 58, 3, 3, C_TEXT);
        FillRect(CX + 20, CY + 86, 180, 2, C_ACCENT);
        for (i = 0; i < 10; i++) {
            if (page->body[i][0] == '\0') continue;
            DrawText(page->body[i], CX + 20, CY + 100 + i * 20 - g_browseScroll * 20, 2, 2,
                     C_MUTED);
        }
    } else if (strncmp(g_browseUrl, "cybermode://", 12) == 0) {
        DrawText("page not found", CX + 20, CY + 58, 3, 3, C_WARN);
        DrawText("this local page does not exist.", CX + 20, CY + 100, 2, 2, C_MUTED);
        DrawText("try cybermode://home", CX + 20, CY + 122, 2, 2, C_ACCENT_TEXT);
    } else if (g_browseWeb) {
        int fit = (CH - 130) / 20;
        int start = g_browseScroll;
        DrawText(g_browseWebTitle, CX + 20, CY + 58, 2, 3, C_ACCENT_TEXT);
        FillRect(CX + 20, CY + 82, 180, 2, C_ACCENT);
        if (g_netBusy) {
            DrawText("loading over virtio-net...", CX + 20, CY + 100, 2, 2, C_MUTED);
        }
        for (i = 0; i < fit && start + i < g_netOutCount; i++) {
            DrawText(g_netOut[start + i], CX + 20, CY + 100 + i * 20, 2, 2, C_MUTED);
        }
    } else {
        DrawText("page not found", CX + 20, CY + 58, 3, 3, C_WARN);
        DrawText("try http://example.com", CX + 20, CY + 100, 2, 2, C_MUTED);
    }
    for (i = 0; i < PAGE_COUNT; i++) {
        struct Rect r = BrowserLinkRect(i);
        int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_BROWSER && g_hitIndex == 10 + i);
        if (r.x + r.w > CX + CW - 8) break;
        Panel(r.x, r.y, r.w, r.h, 8, hot ? C_TILE_HI : C_TILE, hot ? C_ACCENT : C_EDGE);
        DrawTextInRect(kPages[i].url + 12, r, 0, 2, hot ? C_ACCENT_TEXT : C_MUTED);
    }
    DrawText("web viewer - http and https, no javascript yet",
             CX + 16, CONTENT_BOTTOM - 24, 2, 2, C_DIM);
}
static void DrawCalendarScreen(void)
{
    time_t now = RtcNow();
    struct tm lt;
    int year, month, firstDow, days, d;
    char title[64];
    static const int mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    static const char *mnames[12] = {"january","february","march","april","may","june",
                                     "july","august","september","october","november","december"};
    if (now == 0) now = time(NULL);
    CairoNow(now, &lt, NULL);
    year = lt.tm_year + 1900;
    month = lt.tm_mon + g_calOffset;
    while (month < 0) { month += 12; year--; }
    while (month > 11) { month -= 12; year++; }
    days = mdays[month];
    if (month == 1 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) days = 29;
    /* day of week of the 1st via days-from-civil (Howard Hinnant algorithm) */
    {
        int y = month <= 1 ? year - 1 : year;
        int era = (y >= 0 ? y : y - 399) / 400;
        int yoe = y - era * 400;
        int mp = (month + 10) % 12;
        int doy = (153 * mp + 2) / 5;
        int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        long z = (long)era * 146097 + doe - 719468;
        firstDow = (int)((z + 4) % 7);
        if (firstDow < 0) firstDow += 7;
    }
    snprintf(title, sizeof(title), "%s %d", mnames[month], year);
    DrawText(title, CX + 4, CY + 4, 3, 3, C_TEXT);
    {
        static const char *nav[2] = {"<", ">"};
        int i;
        for (i = 0; i < 2; i++) {
            struct Rect r = CalNavRect(i);
            int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_CAL && g_hitIndex == i);
            Panel(r.x, r.y, r.w, r.h, 8, hot ? C_TILE_HI : C_TILE, hot ? C_ACCENT : C_EDGE);
            DrawTextInRect(nav[i], r, 0, 2, C_TEXT);
        }
    }
    {
        static const char *dow[7] = {"sun","mon","tue","wed","thu","fri","sat"};
        int cellW = (CW - 8) / 7;
        int cellH = (CH - 84) / 6;
        int i;
        if (cellH > 34) cellH = 34;
        for (i = 0; i < 7; i++) {
            DrawTextCentered(dow[i], CX + 4 + i * cellW + cellW / 2, CY + 42, 2, 2, C_DIM);
        }
        for (d = 1; d <= days; d++) {
            int idx = firstDow + d - 1;
            int cx = CX + 4 + (idx % 7) * cellW;
            int cy = CY + 64 + (idx / 7) * cellH;
            int today = (g_calOffset == 0 && d == lt.tm_mday);
            char num[8];
            if (today) {
                FillRoundRect(cx + 4, cy, cellW - 8, cellH - 4, 8, C_ACCENT);
            }
            snprintf(num, sizeof(num), "%d", d);
            DrawTextCentered(num, cx + cellW / 2, cy + (cellH - 20) / 2, 2, 2,
                             today ? C_BG : C_TEXT);
        }
    }
    DrawText("arrows change month - cairo time", CX + 4, CONTENT_BOTTOM - 24, 2, 2, C_DIM);
}
static void DrawTasksScreen(void)
{
    int i;
    int fit = (CH - 96) / 30;
    char line[96];
    Panel(CX, CY, CW, 34, 8, 0x00121418u, C_EDGE);
    snprintf(line, sizeof(line), "> %s_", g_taskInput);
    DrawText(g_taskInputLen ? line : "> type a task and press Enter",
             CX + 14, CY + 9, 2, 2, g_taskInputLen ? C_TEXT : C_DIM);
    if (fit < 1) fit = 1;
    for (i = 0; i < g_taskCount && i < fit; i++) {
        struct Rect r = TaskRowRect(i);
        int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_TASK && g_hitIndex == i);
        if (hot) FillRoundRect(r.x, r.y, r.w, r.h, 6, C_TILE_HI);
        RingCircle(r.x + 18, r.y + 14, 8, 2, g_taskDone[i] ? kAppColor[9] : C_DIM);
        if (g_taskDone[i]) {
            ThickLine(r.x + 13, r.y + 14, r.x + 17, r.y + 18, 3, kAppColor[9]);
            ThickLine(r.x + 17, r.y + 18, r.x + 24, r.y + 9, 3, kAppColor[9]);
        }
        DrawText(g_tasks[i], r.x + 40, r.y + 7, 2, 2, g_taskDone[i] ? C_DIM : C_TEXT);
        if (g_taskDone[i]) {
            FillRect(r.x + 40, r.y + 14, TextWidth(g_tasks[i], 2, 2), 2, C_DIM);
        }
    }
    if (g_taskCount == 0) {
        DrawText("No tasks yet. Add your first one above.", CX + 14, CY + 60, 2, 2, C_MUTED);
    }
    snprintf(line, sizeof(line), "%d tasks - saved to tasks.txt - delete removes last",
             g_taskCount);
    DrawText(line, CX + 4, CONTENT_BOTTOM - 24, 2, 2, C_DIM);
}

/* Boot splash: logo, name, staged progress. Drawn before the main loop and
 * published as one finished rectangle, like every other frame. */
static void DrawBootSplash(int pct, const char *stage)
{
    int bx = WIDTH / 2 - 170;
    int by = 330;
    GradientV(0, 0, WIDTH, HEIGHT, C_BG2, C_BG);
    RingCircle(WIDTH / 2, 168, 92, 1, C_EDGE);
    RingCircle(WIDTH / 2, 168, 68, 1, C_GLOW);
    DrawMark(WIDTH / 2 - 36, 132, 72, C_ACCENT, C_BG2);
    DrawTextCentered("cybermode", WIDTH / 2, 238, 5, 5, C_TEXT);
    DrawTextCentered("openharmony small - liteos-a", WIDTH / 2, 288, 2, 2, C_MUTED);
    FillRoundRect(bx, by, 340, 8, 4, C_TILE);
    if (pct > 0) {
        FillRoundRect(bx, by, 340 * pct / 100, 8, 4, C_ACCENT);
    }
    DrawTextCentered(stage, WIDTH / 2, by + 22, 2, 2, C_DIM);
}

/* Hidden behind the V12 badge: a static celebration card. It is drawn from
 * the same primitives as the rest of the desktop, so it needs no assets and
 * repaints only when opened or closed. */
static void DrawSurprise(void)
{
    int i;
    int x = 280;
    int y = 92;
    int w = 400;
    int h = 248;
    Shadow(x, y, w, h, 16);
    Panel(x, y, w, h, 16, C_PANEL, C_ACCENT);
    FillRect(x + 24, y + 18, w - 48, 2, C_ACCENT_D);
    for (i = 0; i < 24; i++) {
        int cx = x + 28 + (i * 53) % (w - 56);
        int cy = y + 30 + (i * 37) % 54;
        FillCircle(cx, cy, (i % 3) + 1, kAppColor[i % APP_COUNT]);
    }
    RingCircle(x + w / 2, y + 74, 34, 2, C_EDGE_HI);
    RingCircle(x + w / 2, y + 74, 25, 1, C_ACCENT_D);
    DrawMark(x + w / 2 - 16, y + 58, 32, C_ACCENT, C_PANEL);
    DrawTextCentered("surprise!", x + w / 2, y + 118, 4, 4, C_TEXT);
    DrawTextCentered("cybermode v16 is ready", x + w / 2, y + 152, 2, 3, C_ACCENT);
    DrawTextCentered("built while you were away", x + w / 2, y + 172, 2, 2, C_MUTED);
    for (i = 0; i < APP_COUNT; i++) {
        DrawAppIconTile(i, x + 55 + i * 30, y + 194, 26, 0, 0);
    }
    DrawTextCentered("click anywhere to close", x + w / 2, y + h - 22, 2, 2, C_DIM);
}

static void Notify(const char *text)
{
    snprintf(g_toast, sizeof(g_toast), "%s", text);
    g_toastTicks = 250; /* about 3 s at the 12 ms loop tick */
    g_fullDirty = 1;
}

static void DrawToast(void)
{
    int w;
    int x;
    int y = TASKBAR_Y - 46;
    if (g_toastTicks <= 0 || g_toast[0] == '\0') {
        return;
    }
    w = TextWidth(g_toast, 2, 2) + 36;
    x = (WIDTH - w) / 2;
    Shadow(x, y, w, 34, 12);
    GlassPanel(x, y, w, 34, 12, C_GLASS_HI, 235, C_ACCENT);
    FillCircle(x + 16, y + 17, 4, C_ACCENT);
    DrawText(g_toast, x + 28, y + 10, 2, 2, C_TEXT);
}

/* task switcher: every visible window as a card, F3/Ctrl+Tab cycles,
 * Enter or a click focuses, Esc cancels */
static int SwitcherCardW(void)
{
    int w = g_zCount > 0 ? (900 / g_zCount) - 16 : 112;
    return w > 112 ? 112 : (w < 64 ? 64 : w);
}
static struct Rect SwitcherRect(void)
{
    int w = g_zCount * (SwitcherCardW() + 16) + 16;
    struct Rect r = {(WIDTH - w) / 2, 168, w, 128};
    return r;
}

static void DrawSwitcher(void)
{
    struct Rect m;
    int i;
    if (!g_switcher || g_zCount == 0) {
        return;
    }
    m = SwitcherRect();
    Shadow(m.x, m.y, m.w, m.h, 16);
    GlassPanel(m.x, m.y, m.w, m.h, 16, C_GLASS, 238, C_EDGE_HI);
    DrawTextCentered("f3 next - enter opens", m.x + m.w / 2, m.y + 10, 2, 2,
                     C_MUTED);
    for (i = 0; i < g_zCount; i++) {
        int app = g_z[i];
        int cw = SwitcherCardW();
        int x = m.x + 16 + i * (cw + 16);
        int sel = (i == g_switchSel);
        Panel(x, m.y + 34, cw, 78, 12, sel ? C_PANEL_HI : C_PANEL,
              sel ? kAppColor[app] : C_EDGE);
        DrawAppIconTile(app, x + cw / 2 - 22, m.y + 42, 44, sel, 0);
        DrawTextCentered(kAppShort[app], x + cw / 2, m.y + 92, 2, 2,
                         sel ? C_TEXT : C_MUTED);
    }
}

static void DrawScene(void)
{
    int i;
    DrawWallpaper();
    DrawHome();
    /* every visible window, bottom to top. Each is clipped to its own frame
     * (plus shadow) so content can never spill onto a window underneath,
     * and the focused window is painted last, fully covering what it
     * overlaps. The desktop stays visible around the windows. */
    for (i = 0; i < g_zCount; i++) {
        int app = g_z[i];
        int ox, oy, ow, oh;
        int savedY;
        if (!g_running[app] || g_minimized[app]) {
            continue;
        }
        LoadGeometry(app);
        if (!ClipSees(g_winX - 2, g_winY - 2, WIN_W + 14, WIN_H + 16)) {
            continue;
        }
        savedY = g_winY;
        if (g_anim > 0 && app == g_animApp) {
            g_winY += g_anim * 3;
        }
        g_drawApp = app;
        ClipIntersect(g_winX - 2, g_winY - 2, WIN_W + 14, WIN_H + 16, &ox, &oy, &ow, &oh);
        DrawWindowChrome(app);
        switch (app) {
            case 0: DrawNotesScreen(); break;
            case 1: DrawCalculatorScreen(); break;
            case 2: DrawFilesScreen(); break;
            case 3: DrawClockScreen(); break;
            case 4: DrawSystemScreen(); break;
            case 5: DrawSettingsScreen(); break;
            case 6: DrawTerminalScreen(); break;
            case 7: DrawBrowserScreen(); break;
            case 8: DrawCalendarScreen(); break;
            case 9: DrawTasksScreen(); break;
            default: break;
        }
        ClipRestore(ox, oy, ow, oh);
        g_winY = savedY;
    }
    g_drawApp = -1;
    if (g_focus >= 0) {
        LoadGeometry(g_focus);
    }
    DrawTaskbar();
    DrawToast();
    if (g_menuOpen) {
        DrawStartMenu();
    }
    DrawSwitcher();
    DrawStatusBar();
    if (g_surpriseOpen) {
        DrawSurprise();
    }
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
        FormatHm(&lt, buf, len);
        return;
    }
    snprintf(buf, len, "T%05lu", (unsigned long)(now % 100000));
}

static struct Rect HeaderClockRect(void)
{
    struct Rect r;
    r.w = TextWidth("00:00 pm", 3, 4) + 22;
    r.x = WIDTH - MARGIN - r.w;
    r.y = 6;
    r.h = 22;
    return r;
}

static struct Rect ClockDigitalRect(void)
{
    return ClockSecondsRect();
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

static void DrawClockOverlay(void)
{
    char line[32];
    ClockHmText(line, sizeof(line));
    DrawTextRight(line, WIDTH - MARGIN, 7, 3, 4, C_TEXT);
    FillCircle(WIDTH - MARGIN - TextWidth(line, 3, 4) - 14, 16, 3, C_ACCENT);
}
/* preview compose only: the real presenter never bakes the pointer
 * into g_back (see FlushWithPointer), or partial repaints would leave
 * pointer ghosts behind in windows -- the V15 trail bug. */
static void DrawOverlays(void)
{
    DrawClockOverlay();
    DrawPointer(g_ptrX, g_ptrY);
}

/* ---------- damage tracking and publishing ---------- */

#define MAX_DIRTY 8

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
    /* Coalesce with anything the new rectangle touches: a pointer move marks
     * its old and new boxes, and publishing their union once is cheaper than
     * composing and copying two overlapping rectangles. */
    for (;;) {
        int merged = 0;
        for (i = 0; i < g_dirtyCount; i++) {
            struct Rect *d = &g_dirty[i];
            int x0;
            int y0;
            int x1;
            int y1;
            if (r.x > d->x + d->w || d->x > r.x + r.w || r.y > d->y + d->h ||
                d->y > r.y + r.h) {
                continue;
            }
            x0 = r.x < d->x ? r.x : d->x;
            y0 = r.y < d->y ? r.y : d->y;
            x1 = r.x + r.w > d->x + d->w ? r.x + r.w : d->x + d->w;
            y1 = r.y + r.h > d->y + d->h ? r.y + r.h : d->y + d->h;
            r.x = x0;
            r.y = y0;
            r.w = x1 - x0;
            r.h = y1 - y0;
            for (; i + 1 < g_dirtyCount; i++) {
                g_dirty[i] = g_dirty[i + 1];
            }
            g_dirtyCount--;
            merged = 1;
            break;
        }
        if (!merged) {
            break;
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

/* where the pointer is currently visible on the scanout */
static int g_ptrShownX = -100;
static int g_ptrShownY = -100;

/* Publish one rectangle with the pointer composited on top, without
 * ever baking pointer pixels into g_back: save the scene under the
 * cursor, draw the cursor, flush, restore the scene. g_back always
 * holds the clean scene, so any later partial repaint is ghost-free. */
static void FlushWithPointer(struct Rect r)
{
    struct Rect pr = PointerRect(g_ptrX, g_ptrY);
    int x0 = pr.x > r.x ? pr.x : r.x;
    int y0 = pr.y > r.y ? pr.y : r.y;
    int x1 = pr.x + pr.w < r.x + r.w ? pr.x + pr.w : r.x + r.w;
    int y1 = pr.y + pr.h < r.y + r.h ? pr.y + pr.h : r.y + r.h;
    static uint32_t under[14 * 19];
    int j;
    if (x1 <= x0 || y1 <= y0) {
        FlushRect(r.x, r.y, r.w, r.h);
        return;
    }
    for (j = y0; j < y1; j++) {
        memcpy(under + (j - y0) * 14, g_back + (size_t)j * WIDTH + x0,
               (size_t)(x1 - x0) * sizeof(uint32_t));
    }
    ClipRect(r.x, r.y, r.w, r.h);
    DrawPointer(g_ptrX, g_ptrY);
    ClipAll();
    FlushRect(r.x, r.y, r.w, r.h);
    for (j = y0; j < y1; j++) {
        memcpy(g_back + (size_t)j * WIDTH + x0, under + (j - y0) * 14,
               (size_t)(x1 - x0) * sizeof(uint32_t));
    }
}

static void RenderFrame(void)
{
    int ptrMoved = (g_ptrX != g_ptrShownX || g_ptrY != g_ptrShownY);
    if (g_fullDirty) {
        struct Rect full = {0, 0, WIDTH, HEIGHT};
        ClipAll();
        DrawScene();
        DrawClockOverlay();
        ClipAll();
        FlushWithPointer(full);
        g_statFull++;
        g_fullDirty = 0;
        g_dirtyCount = 0;
        g_ptrShownX = g_ptrX;
        g_ptrShownY = g_ptrY;
        return;
    }
    if (g_dirtyCount == 0) {
        if (!ptrMoved) {
            return;
        }
        /* fast pointer path: no scene recompose at all. Restore the old
         * cursor box from the clean scene, composite the new one. This
         * is what makes movement smooth under TCG. */
        {
            struct Rect oldR = PointerRect(g_ptrShownX, g_ptrShownY);
            struct Rect newR = PointerRect(g_ptrX, g_ptrY);
            if (g_ptrShownX >= 0) {
                FlushRect(oldR.x, oldR.y, oldR.w, oldR.h);
            }
            FlushWithPointer(newR);
            g_statRects += 2;
        }
        g_ptrShownX = g_ptrX;
        g_ptrShownY = g_ptrY;
        return;
    }
    {
        int i;
        int covered = 0;
        struct Rect pr = PointerRect(g_ptrX, g_ptrY);
        if (ptrMoved && g_ptrShownX >= 0) {
            struct Rect oldR = PointerRect(g_ptrShownX, g_ptrShownY);
            FlushRect(oldR.x, oldR.y, oldR.w, oldR.h);
        }
        for (i = 0; i < g_dirtyCount; i++) {
            struct Rect r = g_dirty[i];
            ClipRect(r.x, r.y, r.w, r.h);
            DrawScene();
            DrawClockOverlay();
            ClipAll();
            FlushWithPointer(r);
            if (pr.x >= r.x && pr.y >= r.y && pr.x + pr.w <= r.x + r.w &&
                pr.y + pr.h <= r.y + r.h) {
                covered = 1;
            }
            g_statRects++;
        }
        g_statPartial++;
        g_dirtyCount = 0;
        if (ptrMoved && !covered) {
            FlushWithPointer(pr);
        }
        g_ptrShownX = g_ptrX;
        g_ptrShownY = g_ptrY;
    }
}

/* The rectangle a hit target occupies, so hover and press states repaint only
 * that control instead of the whole 960x480 frame. Before V11 every hover
 * change set g_fullDirty, which recomposed and republished the entire screen
 * while the pointer crossed the desktop: the main source of visible lag under
 * TCG, even though composition itself was already off-screen. */
static struct Rect HitRect(int kind, int index)
{
    struct Rect r = {0, 0, 0, 0};
    switch (kind) {
        case HIT_TILE: {
            int i;
            for (i = 0; i < SHORTCUT_COUNT; i++) {
                if (kPinned[i] == index) r = ShortcutRect(i);
            }
            break;
        }
        case HIT_MENU_ITEM:
            if (index >= 0 && index < APP_COUNT) r = MenuItemRect(index);
            break;
        case HIT_CALC:
            if (index >= 0 && index < 16) r = CalcKeyRect(index / 4, index % 4);
            else if (index == 16) r = CalcDotRect();
            break;
        case HIT_RESIZE: r = ResizeRect(); break;
        case HIT_WINDOW: r = TitleRect(); break;
        case HIT_FILE:
            if (index >= g_fileScroll && index - g_fileScroll < 12)
                r = FileRowRect(index - g_fileScroll);
            break;
        case HIT_SETTING:
            if (index >= 0 && index < SETTING_COUNT) r = SettingButtonRect(index);
            break;
        case HIT_START: r = StartRect(); break;
        case HIT_CLOSE: r = CloseRect(); break;
        case HIT_MINIMIZE: r = MinimizeRect(); break;
        case HIT_MAXIMIZE: r = MaximizeRect(); break;
        case HIT_EXIT: r = ExitRect(); break;
        case HIT_DOCK:
            if (index >= 0 && index < APP_COUNT) {
                r = DockRect(index);
                /* include the hover tooltip above the dock, or it is never
                 * painted on entry and never erased on exit */
                r.x -= 44;
                r.y = TASKBAR_Y - 38;
                r.w += 88;
                r.h = TASKBAR_H + 38;
            }
            break;
        case HIT_TITLE: r = TitleRect(); break;
        case HIT_LIST: r = ListButtonRect(); break;
        case HIT_HAP: r = HapInstallRect(); break;
        case HIT_TAB:
            if (index >= 0 && index < 2) r = SettingTabRect(index);
            break;
        case HIT_BROWSER:
            if (index >= 0 && index < 3) r = BrowserNavRect(index);
            else if (index >= 10 && index < 10 + PAGE_COUNT) r = BrowserLinkRect(index - 10);
            break;
        case HIT_CAL:
            if (index >= 0 && index < 2) r = CalNavRect(index);
            break;
        case HIT_TASK:
            if (index >= 0 && index < TASK_MAX) r = TaskRowRect(index);
            break;
        case HIT_SURPRISE: r = SurpriseBadgeRect(); break;
        default: break;
    }
    if (r.w > 0 && r.h > 0) {
        r.x -= 3;
        r.y -= 3;
        r.w += 6;
        r.h += 6;
    }
    return r;
}

static void MarkHitDirty(int kind, int index)
{
    struct Rect r;
    int sx = g_winX, sy = g_winY, sw = g_winW, sh = g_winH, sm = g_winMax;
    if (g_hitApp >= 0) {
        LoadGeometry(g_hitApp);
    }
    r = HitRect(kind, index);
    g_winX = sx; g_winY = sy; g_winW = sw; g_winH = sh; g_winMax = sm;
    if (r.w > 0 && r.h > 0) {
        MarkDirtyRect(r);
    }
}

/* ---------- app navigation ---------- */

static void SaveGeometry(int app)
{
    if (app < 0 || app >= APP_COUNT) {
        return;
    }
    g_appX[app] = g_winX;
    g_appY[app] = g_winY;
    g_appW[app] = g_winW;
    g_appH[app] = g_winH;
    g_appMax[app] = g_winMax;
}

static void LoadGeometry(int app)
{
    g_winX = g_appX[app];
    g_winY = g_appY[app];
    g_winW = g_appW[app];
    g_winH = g_appH[app];
    g_winMax = g_appMax[app];
}

/* ---------- z-order and focus ---------- */

static int ZIndexOf(int app)
{
    int i;
    for (i = 0; i < g_zCount; i++) {
        if (g_z[i] == app) {
            return i;
        }
    }
    return -1;
}

static void ZRemove(int app)
{
    int i = ZIndexOf(app);
    if (i < 0) {
        return;
    }
    for (; i + 1 < g_zCount; i++) {
        g_z[i] = g_z[i + 1];
    }
    g_zCount--;
}

static void ZRaise(int app)
{
    ZRemove(app);
    if (g_zCount < APP_COUNT) {
        g_z[g_zCount++] = app;
    }
}

/* focus follows the top of the z-order; g_screen mirrors it for the status
 * bar, keyboard routing and the test log */
static void SyncFocus(void)
{
    g_focus = g_zCount > 0 ? g_z[g_zCount - 1] : -1;
    g_screen = g_focus >= 0 ? g_focus + 1 : SCREEN_HOME;
    g_selected = g_focus;
    if (g_focus >= 0) {
        LoadGeometry(g_focus);
    }
}

static void FocusApp(int app)
{
    if (app < 0 || app >= APP_COUNT || !g_running[app] || g_minimized[app]) {
        return;
    }
    ZRaise(app);
    SyncFocus();
    snprintf(g_status, sizeof(g_status), "focus %s", kAppUiNames[app]);
    g_fullDirty = 1;
    printf("cybermode: focus %s\n", kAppNames[app]);
    LogUiRects();
}

static int AppMatchesSearch(int app)
{
    char hay[64];
    char needle[24];
    int i;
    if (g_searchLen == 0) {
        return 1;
    }
    snprintf(hay, sizeof(hay), "%s %s %s", kAppNames[app], kAppShort[app], kAppTags[app]);
    snprintf(needle, sizeof(needle), "%s", g_search);
    for (i = 0; hay[i] != '\0'; i++) {
        if (hay[i] >= 'a' && hay[i] <= 'z') {
            hay[i] = (char)(hay[i] - 'a' + 'A');
        }
    }
    for (i = 0; needle[i] != '\0'; i++) {
        if (needle[i] >= 'a' && needle[i] <= 'z') {
            needle[i] = (char)(needle[i] - 'a' + 'A');
        }
    }
    return strstr(hay, needle) != NULL;
}

static void OpenApp(int app)
{
    int wasMinimized;
    int wasRunning;
    if (app < 0 || app >= APP_COUNT) {
        return;
    }
    wasRunning = g_running[app];
    wasMinimized = g_minimized[app];
    g_menuOpen = 0;
    g_searchLen = 0;
    g_search[0] = '\0';
    g_surpriseOpen = 0;
    g_switcher = 0;
    if (!wasRunning || wasMinimized) {
        if (app == 4) {
            SysInfoRefresh();
        } else if (app == 0) {
            LoadNotes();
        } else if (app == 6) {
            TermWelcome();
        } else if (app == 7) {
            if (g_browseHistCount == 0) BrowseGo("cybermode://home", 1);
        } else if (app == 9) {
            TasksLoad();
        } else if (app == 5) {
            ProbeConnectivity();
        } else if (app == 2) {
            LoadNotes();
            EnsureDemoHap();
    EnsureSystemApps();
            LoadFiles();
            printf("cybermode: files notes bytes %lu\n", (unsigned long)g_notesLen);
        }
    }
    g_running[app] = 1;
    g_minimized[app] = 0;
    ZRaise(app);
    SyncFocus();
    g_dragActive = 0;
    g_resizeActive = 0;
    if (!wasRunning || wasMinimized) {
        g_anim = 8;
        g_animApp = app;
    }
    snprintf(g_status, sizeof(g_status), "%s %s", wasMinimized ? "restored" : "opened",
             kAppUiNames[app]);
    g_fullDirty = 1;
    printf("cybermode: open %s\n", kAppNames[app]);
    if (wasMinimized) {
        printf("cybermode: restore %s\n", kAppNames[app]);
    }
    printf("cybermode: window %s at %d %d\n", kAppNames[app], g_winX, g_winY);
    LogUiRects();
}

/* ---------- dragging and resizing a window ---------- */

static void StartDrag(int app, int x, int y)
{
    LoadGeometry(app);
    if (g_winMax) {
        return;
    }
    g_dragActive = 1;
    g_dragApp = app;
    g_dragDX = x - g_winX;
    g_dragDY = y - g_winY;
    printf("cybermode: drag start %s %d %d\n", kAppNames[app], g_winX, g_winY);
}

/* Move the dragged window to follow the pointer, clamped to the desktop.
 * Only the frame's old and new rectangles are damaged; DrawScene recomposes
 * that strip from the desktop and every window in z order, so the window
 * underneath is revealed intact instead of leaving a black trail. */
static void DragUpdate(void)
{
    int nx;
    int ny;
    if (!g_dragActive || g_dragApp < 0) {
        return;
    }
    LoadGeometry(g_dragApp);
    nx = g_ptrX - g_dragDX;
    ny = g_ptrY - g_dragDY;
    if (nx < 0) {
        nx = 0;
    }
    if (nx > WIDTH - g_winW) {
        nx = WIDTH - g_winW;
    }
    if (ny < STATUS_H) {
        ny = STATUS_H;
    }
    if (ny > TASKBAR_Y - g_winH) {
        ny = TASKBAR_Y - g_winH;
    }
    if (nx == g_winX && ny == g_winY) {
        return;
    }
    MarkDirtyRect(FrameRect());
    g_winX = nx;
    g_winY = ny;
    SaveGeometry(g_dragApp);
    MarkDirtyRect(FrameRect());
}

static void ToggleMaximizeApp(int app);

static void EndDrag(void)
{
    int app;
    if (!g_dragActive || g_dragApp < 0) {
        return;
    }
    app = g_dragApp;
    g_dragActive = 0;
    g_dragApp = -1;
    LoadGeometry(app);
    MarkDirtyRect(FrameRect());
    printf("cybermode: drag end %s %d %d\n", kAppNames[app], g_winX, g_winY);
    /* snap: dropping a window against the top edge maximises it */
    if (g_winY <= STATUS_H + 2 && g_ptrY <= STATUS_H + 10) {
        ToggleMaximizeApp(app);
        return;
    }
    LogUiRects();
}

static void StartResize(int app)
{
    LoadGeometry(app);
    if (g_winMax) {
        return;
    }
    g_resizeActive = 1;
    g_resizeApp = app;
    printf("cybermode: resize start %s %d %d\n", kAppNames[app], g_winW, g_winH);
}

static void ResizeUpdate(void)
{
    int nw;
    int nh;
    if (!g_resizeActive || g_resizeApp < 0) {
        return;
    }
    LoadGeometry(g_resizeApp);
    nw = g_ptrX - g_winX + 10;
    nh = g_ptrY - g_winY + 10;
    if (nw < kAppMinW[g_resizeApp]) {
        nw = kAppMinW[g_resizeApp];
    }
    if (nh < kAppMinH[g_resizeApp]) {
        nh = kAppMinH[g_resizeApp];
    }
    if (g_winX + nw > WIDTH) {
        nw = WIDTH - g_winX;
    }
    if (g_winY + nh > TASKBAR_Y) {
        nh = TASKBAR_Y - g_winY;
    }
    if (nw == g_winW && nh == g_winH) {
        return;
    }
    MarkDirtyRect(FrameRect());
    g_winW = nw;
    g_winH = nh;
    SaveGeometry(g_resizeApp);
    MarkDirtyRect(FrameRect());
}

static void EndResize(void)
{
    int app;
    if (!g_resizeActive || g_resizeApp < 0) {
        return;
    }
    app = g_resizeApp;
    g_resizeActive = 0;
    g_resizeApp = -1;
    LoadGeometry(app);
    MarkDirtyRect(FrameRect());
    printf("cybermode: resize end %s %d %d\n", kAppNames[app], g_winW, g_winH);
    LogUiRects();
}

static void CloseWindowApp(int app)
{
    if (app < 0 || app >= APP_COUNT) {
        return;
    }
    g_running[app] = 0;
    g_minimized[app] = 0;
    ZRemove(app);
    g_appX[app] = kAppHomeX[app];
    g_appY[app] = kAppHomeY[app];
    g_appW[app] = kAppHomeW[app];
    g_appH[app] = WIN_NORMAL_H;
    g_appMax[app] = 0;
    g_appNormX[app] = kAppHomeX[app];
    g_appNormY[app] = kAppHomeY[app];
    g_appNormW[app] = kAppHomeW[app];
    g_appNormH[app] = WIN_NORMAL_H;
    if (g_dragApp == app) {
        g_dragActive = 0;
        g_dragApp = -1;
    }
    if (g_resizeApp == app) {
        g_resizeActive = 0;
        g_resizeApp = -1;
    }
    g_anim = 0;
    SyncFocus();
    snprintf(g_status, sizeof(g_status), "closed %s", kAppUiNames[app]);
    g_fullDirty = 1;
    printf("cybermode: close %s\n", kAppNames[app]);
    if (g_focus >= 0) {
        LogUiRects();
    }
}

static void MinimizeWindowApp(int app)
{
    if (app < 0 || app >= APP_COUNT) {
        return;
    }
    g_running[app] = 1;
    g_minimized[app] = 1;
    ZRemove(app);
    g_anim = 0;
    SyncFocus();
    snprintf(g_status, sizeof(g_status), "minimized %s", kAppUiNames[app]);
    g_fullDirty = 1;
    printf("cybermode: minimize %s\n", kAppNames[app]);
    if (g_focus >= 0) {
        LogUiRects();
    }
}

static void ToggleMaximizeApp(int app)
{
    if (app < 0 || app >= APP_COUNT) {
        return;
    }
    LoadGeometry(app);
    if (g_winMax) {
        g_winMax = 0;
        g_winX = g_appNormX[app];
        g_winY = g_appNormY[app];
        g_winW = g_appNormW[app];
        g_winH = g_appNormH[app];
        snprintf(g_status, sizeof(g_status), "restored %s", kAppUiNames[app]);
        printf("cybermode: unmaximize %s\n", kAppNames[app]);
    } else {
        g_appNormX[app] = g_winX;
        g_appNormY[app] = g_winY;
        g_appNormW[app] = g_winW;
        g_appH[app] = g_winH;
        g_appNormH[app] = g_winH;
        g_winMax = 1;
        g_winX = 12;
        g_winY = STATUS_H + 8;
        g_winW = WIDTH - 24;
        g_winH = TASKBAR_Y - STATUS_H - 16;
        snprintf(g_status, sizeof(g_status), "maximized %s", kAppUiNames[app]);
        printf("cybermode: maximize %s\n", kAppNames[app]);
    }
    g_appMax[app] = g_winMax;
    SaveGeometry(app);
    g_anim = 4;
    g_animApp = app;
    SyncFocus();
    g_fullDirty = 1;
    printf("cybermode: window %s at %d %d\n", kAppNames[app], g_winX, g_winY);
    LogUiRects();
}

static void ToggleStartMenu(void)
{
    g_menuOpen = g_menuOpen ? 0 : 1;
    g_anim = g_menuOpen ? 6 : 0;
    g_animApp = -1;
    if (!g_menuOpen) {
        g_searchLen = 0;
        g_search[0] = '\0';
    }
    g_fullDirty = 1;
    printf("cybermode: start menu %s\n", g_menuOpen ? "open" : "closed");
}

static void GoHome(void)
{
    if (g_focus >= 0) {
        MinimizeWindowApp(g_focus);
        return;
    }
    snprintf(g_status, sizeof(g_status), "back to desktop");
    g_fullDirty = 1;
    printf("cybermode: back to desktop\n");
}

/* F3 / Ctrl+Tab task switcher over the visible windows */
static void SwitcherStep(void)
{
    if (g_zCount == 0) {
        return;
    }
    if (!g_switcher) {
        g_switcher = 1;
        g_switchSel = g_zCount - 1;
    }
    g_switchSel = (g_switchSel + g_zCount - 1) % g_zCount;
    g_fullDirty = 1;
    printf("cybermode: switcher %s\n", kAppNames[g_z[g_switchSel]]);
}

static void SwitcherCommit(void)
{
    int app;
    if (!g_switcher || g_switchSel < 0 || g_switchSel >= g_zCount) {
        g_switcher = 0;
        return;
    }
    app = g_z[g_switchSel];
    g_switcher = 0;
    FocusApp(app);
}

static void HandleClick(int x, int y)
{
    int kind;
    int index;
    int app;
    if (g_surpriseOpen) {
        g_surpriseOpen = 0;
        g_fullDirty = 1;
        printf("cybermode: surprise closed\n");
        return;
    }
    if (g_switcher) {
        struct Rect m = SwitcherRect();
        int i;
        for (i = 0; i < g_zCount; i++) {
            struct Rect card = {m.x + 16 + i * (SwitcherCardW() + 16), m.y + 34, SwitcherCardW(), 78};
            if (InRect(&card, x, y)) {
                g_switchSel = i;
                SwitcherCommit();
                return;
            }
        }
        g_switcher = 0;
        g_fullDirty = 1;
        return;
    }
    HitTest(x, y);
    kind = g_hitKind;
    index = g_hitIndex;
    app = g_hitApp;
    if (g_menuOpen && kind != HIT_MENU_ITEM && kind != HIT_START && kind != HIT_DOCK) {
        g_menuOpen = 0;
        g_searchLen = 0;
        g_search[0] = '\0';
        g_fullDirty = 1;
        printf("cybermode: start menu closed\n");
        return;
    }
    switch (kind) {
        case HIT_TILE:
            OpenApp(index);
            break;
        case HIT_DOCK:
            if (g_focus == index) {
                MinimizeWindowApp(index);
            } else {
                OpenApp(index);
            }
            break;
        case HIT_START:
            ToggleStartMenu();
            break;
        case HIT_SURPRISE:
            g_surpriseOpen = 1;
            snprintf(g_status, sizeof(g_status), "surprise");
            g_fullDirty = 1;
            printf("cybermode: surprise open\n");
            break;
        case HIT_MENU_ITEM:
            if (AppMatchesSearch(index)) {
                OpenApp(index);
                printf("cybermode: start menu picks %s\n", kAppNames[index]);
            }
            break;
        case HIT_CLOSE:
        case HIT_EXIT:
            CloseWindowApp(app);
            break;
        case HIT_MINIMIZE:
            MinimizeWindowApp(app);
            break;
        case HIT_MAXIMIZE:
            FocusApp(app);
            ToggleMaximizeApp(app);
            break;
        case HIT_TITLE:
            FocusApp(app);
            StartDrag(app, x, y);
            break;
        case HIT_RESIZE:
            FocusApp(app);
            StartResize(app);
            break;
        case HIT_WINDOW:
            FocusApp(app);
            break;
        case HIT_SETTING:
            FocusApp(app);
            SetSetting(index);
            Notify("setting saved");
            break;
        case HIT_CALC: {
            static const char *keys[4][4] = {
                {"7", "8", "9", "/"}, {"4", "5", "6", "*"},
                {"1", "2", "3", "-"}, {"C", "0", "=", "+"}
            };
            FocusApp(app);
            if (index >= 0 && index < 16) {
                CalcInput(keys[index / 4][index % 4][0]);
            } else if (index == 16) {
                CalcInput('.');
            }
            g_fullDirty = 1;
            break;
        }
        case HIT_FILE:
            FocusApp(app);
            if (index >= 0 && index < g_fileCount) {
                if (g_fileTypes[index] == 'F' || g_fileTypes[index] == 'H' ||
                    g_fileTypes[index] == 'C') {
                    OpenFilePreview(index);
                    g_fullDirty = 1;
                } else {
                    EnterDir(index);
                }
            }
            break;
        case HIT_TAB:
            FocusApp(app);
            g_settingsTab = index;
            if (index == 1) ProbeConnectivity();
            printf("cybermode: settings tab %d\n", index);
            LogUiRects();
            g_fullDirty = 1;
            break;
        case HIT_HAP:
            FocusApp(app);
            HapInstall();
            g_fullDirty = 1;
            break;
        case HIT_BROWSER:
            FocusApp(app);
            if (index == 0) {
                if (g_browseHistPos > 0) {
                    g_browseHistPos--;
                    BrowseGo(g_browseHist[g_browseHistPos], 0);
                }
            } else if (index == 1) {
                if (g_browseHistPos < g_browseHistCount - 1) {
                    g_browseHistPos++;
                    BrowseGo(g_browseHist[g_browseHistPos], 0);
                }
            } else if (index == 2) {
                BrowseGo("cybermode://home", 1);
            } else if (index == 3) {
                g_browseEditing = 1;
            } else if (index >= 10 && index < 10 + PAGE_COUNT) {
                BrowseGo(kPages[index - 10].url, 1);
            }
            g_fullDirty = 1;
            break;
        case HIT_CAL:
            FocusApp(app);
            g_calOffset += index == 0 ? -1 : 1;
            g_fullDirty = 1;
            break;
        case HIT_TASK:
            FocusApp(app);
            if (index >= 0 && index < g_taskCount) {
                g_taskDone[index] = !g_taskDone[index];
                TasksSave();
            }
            g_fullDirty = 1;
            break;
        case HIT_LIST:
            FocusApp(app);
            g_filePreviewOpen = 0;
            g_previewScroll = 0;
            g_fullDirty = 1;
            printf("cybermode: files list\n");
            break;
        default:
            break;
    }
}

static void HandleKey(int code)
{
    if (g_switcher) {
        if (code == 61 || code == 15) { /* F3 / Tab cycles */
            SwitcherStep();
        } else if (code == 28) {
            SwitcherCommit();
        } else if (code == 1) {
            g_switcher = 0;
            g_fullDirty = 1;
        }
        return;
    }
    if (g_menuOpen) {
        /* typing in the launcher searches instead of reaching the app below */
        if (code == 1) {
            ToggleStartMenu();
        } else if (code == 14) {
            if (g_searchLen > 0) {
                g_search[--g_searchLen] = '\0';
                g_fullDirty = 1;
            }
        } else if (code == 28) {
            int i;
            for (i = 0; i < APP_COUNT; i++) {
                if (AppMatchesSearch(i)) {
                    OpenApp(i);
                    printf("cybermode: start menu picks %s\n", kAppNames[i]);
                    break;
                }
            }
        } else {
            char c = KeyCharacter(code);
            if (c != '\0' && g_searchLen < (int)sizeof(g_search) - 1) {
                g_search[g_searchLen++] = c;
                g_search[g_searchLen] = '\0';
                g_fullDirty = 1;
                printf("cybermode: start search %s\n", g_search);
            }
        }
        return;
    }
    if (code == 61 || (code == 15 && (g_ctrl || g_alt))) { /* F3 / Ctrl+Tab */
        SwitcherStep();
        return;
    }
    if (code == 59 && g_focus >= 0) {
        MinimizeWindowApp(g_focus);
        return;
    }
    if (code == 60 && g_focus >= 0) {
        ToggleMaximizeApp(g_focus);
        return;
    }
    if (code >= 2 && code < 2 + APP_COUNT && g_focus < 0) {
        int app = code - 2;
        OpenApp(app);
        printf("cybermode: key opens %s\n", kAppNames[app]);
        return;
    }
    if (code == 1 || code == 158) {
        if (g_focus == 7 && g_browseEditing) {
            g_browseEditing = 0;
            snprintf(g_browseAddr, sizeof(g_browseAddr), "%s", g_browseUrl);
            g_browseAddrLen = (int)strlen(g_browseAddr);
            g_fullDirty = 1;
        } else if (g_surpriseOpen) {
            g_surpriseOpen = 0;
            g_fullDirty = 1;
            printf("cybermode: surprise closed\n");
        } else if (g_focus == 2 && g_filePreviewOpen) {
            g_filePreviewOpen = 0;
            g_previewScroll = 0;
            g_fullDirty = 1;
            printf("cybermode: files list\n");
        } else if (g_focus >= 0) {
            CloseWindowApp(g_focus);
        }
        return;
    }
    /* Files paging and preview scrolling */
    if (g_focus == 2 && (code == 104 || code == 109 || code == 103 || code == 108)) {
        int fit = FilesVisibleRows();
        if (g_filePreviewOpen) {
            if (code == 104 || code == 108) {
                g_previewScroll += 6;
            } else if (g_previewScroll >= 6) {
                g_previewScroll -= 6;
            } else {
                g_previewScroll = 0;
            }
        } else {
            if (code == 104 || code == 108) {
                g_fileScroll += fit;
            } else {
                g_fileScroll -= fit;
            }
            if (g_fileScroll > g_fileCount - fit) {
                g_fileScroll = g_fileCount - fit;
            }
            if (g_fileScroll < 0) {
                g_fileScroll = 0;
            }
        }
        g_fullDirty = 1;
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
    } else if (type == EV_REL && code == 8) { /* REL_WHEEL */
        g_wheel += value;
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
        } else if (code == 29 || code == 97) {
            g_ctrl = (value != 0);
        } else if (code == 56 || code == 100) {
            g_alt = (value != 0);
        } else if ((code == BTN_LEFT || code == BTN_TOUCH) && value == 1) {
            g_btnDown = 1;
            g_clickX = g_ptrX;
            g_clickY = g_ptrY;
            g_clicks++;
        } else if ((code == BTN_LEFT || code == BTN_TOUCH) && value == 0) {
            g_btnDown = 0;
        } else if (code < 0x100 && (value == 1 || value == 2)) {
            int next = (g_keyHead + 1) % KEY_QUEUE_SIZE;
            if (next != g_keyTail) {
                g_keyQueue[g_keyHead] = code;
                g_keyHead = next;
            }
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
                SleepUs(10 * 1000);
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
    int lastHitKind = HIT_NONE;
    int lastHitIndex = -1;
    int lastBtnDown = 0;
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

    ClipAll();
    DrawBootSplash(12, "starting cybermode");
    FlushRect(0, 0, WIDTH, HEIGHT);
    SleepUs(200 * 1000);
    RtcOpen();
    DrawBootSplash(38, "clock and storage");
    FlushRect(0, 0, WIDTH, HEIGHT);
    SleepUs(200 * 1000);
    LoadNotes();
    TasksLoad();
    DrawBootSplash(62, "settings and apps");
    FlushRect(0, 0, WIDTH, HEIGHT);
    SleepUs(200 * 1000);
    LoadSettings();
    ProbeConnectivity();
    EnsureDemoHap();
    DrawBootSplash(86, "connectivity probe");
    FlushRect(0, 0, WIDTH, HEIGHT);
    SleepUs(200 * 1000);
    SysInfoRefresh();
    pthread_create(&th, NULL, InputThread, NULL);
    DrawBootSplash(100, "ready");
    FlushRect(0, 0, WIDTH, HEIGHT);
    SleepUs(250 * 1000);
    printf("cybermode: boot splash done\n");

    g_fullDirty = 1;
    RenderFrame();
    LogUiRects();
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
            if (!g_dragActive && !g_resizeActive) {
                MarkHitDirty(g_hitKind, g_hitIndex);
            } else if (!g_btnDown) {
                EndDrag();
                EndResize();
            }
        }
        if (g_dragActive && g_btnDown) {
            DragUpdate();
        }
        if (g_resizeActive && g_btnDown) {
            ResizeUpdate();
        }
        while (g_keyTail != g_keyHead) {
            int code = g_keyQueue[g_keyTail];
            g_keyTail = (g_keyTail + 1) % KEY_QUEUE_SIZE;
            lastKeys = g_keys;
            HandleKey(code);
        }
        if (g_wheel != 0) {
            int wheel = g_wheel;
            g_wheel = 0;
            if (g_focus == 6) {
                g_termScroll += wheel > 0 ? 3 : -3;
                if (g_termScroll < 0) g_termScroll = 0;
                if (g_termScroll > g_termCount) g_termScroll = g_termCount;
                g_fullDirty = 1;
            } else if (g_focus == 7) {
                g_browseScroll += wheel > 0 ? -1 : 1;
                if (g_browseScroll < 0) g_browseScroll = 0;
                g_fullDirty = 1;
            } else if (g_focus == 2) {
                if (g_filePreviewOpen) {
                    g_previewScroll -= wheel * 3;
                    if (g_previewScroll < 0) {
                        g_previewScroll = 0;
                    }
                } else {
                    g_fileScroll -= wheel;
                    if (g_fileScroll > g_fileCount - FilesVisibleRows()) {
                        g_fileScroll = g_fileCount - FilesVisibleRows();
                    }
                    if (g_fileScroll < 0) {
                        g_fileScroll = 0;
                    }
                }
                g_fullDirty = 1;
            }
        }
        PollNetJob();
        if (g_toastTicks > 0) {
            g_toastTicks--;
            if (g_toastTicks == 0) {
                MarkDirty(0, TASKBAR_Y - 52, WIDTH, 46);
            }
        }
        HitTest(g_ptrX, g_ptrY);
        hover = (g_hitKind == HIT_NONE)
                    ? -1
                    : (g_hitKind * 1000 + (g_hitApp + 1) * 100 + g_hitIndex);
        if (hover != lastHover) {
            lastHover = hover;
            if (!g_dragActive && !g_resizeActive) {
                MarkHitDirty(lastHitKind, lastHitIndex);
                MarkHitDirty(g_hitKind, g_hitIndex);
            }
            lastHitKind = g_hitKind;
            lastHitIndex = g_hitIndex;
        }
        /* pointer motion is presented by RenderFrame's fast path;
         * it must not damage scene rectangles (that was the lag) */
        ClockHmText(hm, sizeof(hm));
        if (strcmp(hm, lastHm) != 0) {
            snprintf(lastHm, sizeof(lastHm), "%s", hm);
            MarkDirtyRect(HeaderClockRect());
        }
        if (g_running[3] && !g_minimized[3]) {
            time_t utc = RtcNow();
            struct tm lt;
            int minute;
            char sec[16];
            int sx = g_winX, sy = g_winY, sw = g_winW, sh = g_winH, sm = g_winMax;
            if (utc == 0) {
                utc = time(NULL);
            }
            CairoNow(utc, &lt, NULL);
            minute = lt.tm_min;
            if (minute != prevMinute) {
                prevMinute = minute;
                LoadGeometry(3);
                MarkDirtyRect(FrameRect());
                g_winX = sx; g_winY = sy; g_winW = sw; g_winH = sh; g_winMax = sm;
            }
            snprintf(sec, sizeof(sec), "%02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
            if (strcmp(sec, lastSec) != 0) {
                snprintf(lastSec, sizeof(lastSec), "%s", sec);
                LoadGeometry(3);
                MarkDirtyRect(ClockDigitalRect());
                g_winX = sx; g_winY = sy; g_winW = sw; g_winH = sh; g_winMax = sm;
            }
        }
        if (g_anim > 0) {
            g_anim--;
            g_fullDirty = 1;
        }
        if (tick > 0 && tick % 250 == 0) {
            /* Refresh the free-RAM reading every 5 s, but repaint only when
             * what is displayed actually changes: the whole-MB value or
             * whether a reading exists at all. An unchanged reading must
             * repaint nothing, and a changed one only damages the status
             * bar (plus the desktop SYSTEM card when it is visible) --
             * never the full frame, or the idle display would keep
             * repainting and fail the steady-state check. */
            unsigned long prevFreeMb = g_memFreeKb / 1024;
            int prevMemOk = g_memOk;
            SysInfoRefreshInner(0);
            if (g_memOk != prevMemOk ||
                (g_memOk && g_memFreeKb / 1024 != prevFreeMb)) {
                MarkDirty(0, 0, WIDTH, STATUS_H);
                if (g_showCards) {
                    MarkDirty(236, 168, 224, 118);
                }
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
        SleepUs(12 * 1000);
    }
    return 0;
}

#endif
