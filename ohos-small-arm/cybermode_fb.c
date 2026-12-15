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
#define C_BG 0x000B1B2Eu
#define C_BG2 0x0012253Du
#define C_PANEL 0x00162A40u
#define C_PANEL_HI 0x001F3A56u
#define C_TILE 0x001B3149u
#define C_TILE_HI 0x002A4A68u
#define C_EDGE 0x002E5070u
#define C_EDGE_HI 0x00427396u
/* the accent is a setting, so these two are variables, not constants */
#define C_ACCENT_CYAN 0x0019D2C8u
#define C_ACCENT_CYAN_D 0x000E7C77u
#define C_ACCENT_AMBER 0x00E8A33Du
#define C_ACCENT_AMBER_D 0x008A5E1Eu
#define C_ACCENT_GREEN 0x0054D96Bu
#define C_ACCENT_GREEN_D 0x002A7A38u
static uint32_t C_ACCENT = C_ACCENT_CYAN;
static uint32_t C_ACCENT_D = C_ACCENT_CYAN_D;
#define C_TEXT 0x00EAF6F5u
#define C_MUTED 0x009DB8C4u
#define C_DIM 0x007294A6u
#define C_WARN 0x00E0A030u
#define C_HOLE 0x000B1B2Eu
#define C_SHADOW 0x000A1828u
#define C_TITLE 0x001C3450u
#define C_TITLE_HI 0x002C4E70u
#define C_DANGER 0x00D9564Au
#define C_DANGER_D 0x007A2A24u
#define C_GLASS 0x001E3A56u
#define C_GLASS_HI 0x002C5074u
#define C_GLOW 0x00165A6Eu

/* one identity colour per app, used for its icon tile everywhere the app
 * appears (desktop, launcher, taskbar, title bar). Drawn from primitives only,
 * so the desktop still carries no image assets. */
static const uint32_t kAppColor[6] = {0x0019D2C8u, 0x00E8A33Du, 0x0054D96Bu,
                                      0x008B7CF6u, 0x004DA3FFu, 0x00F06BA8u};
static const uint32_t kAppColorDark[6] = {0x00124E55u, 0x005C4218u, 0x001E5229u,
                                          0x00373066u, 0x001E4066u, 0x005C2A45u};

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

#define APP_COUNT 6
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

static int g_hitKind = HIT_NONE;
static int g_hitIndex = -1;
static int g_hitApp = -1; /* window the hit belongs to */
static void LoadGeometry(int app);
static void SaveGeometry(int app);
static void FocusApp(int app);
static void Notify(const char *text);
static int AppMatchesSearch(int app);

/* last thing the desktop did, shown in the dock */
static char g_status[40] = "READY";

/* set whenever the whole frame has to be composed again */
static int g_fullDirty = 1;

/* the start menu is a popup over the desktop */
static int g_menuOpen = 0;

/* a small celebration card hidden behind the desktop V13 badge */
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
static int g_running[APP_COUNT] = {0, 0, 0, 0, 0, 0};
static int g_minimized[APP_COUNT] = {0, 0, 0, 0, 0, 0};
static int g_appX[APP_COUNT] = {80, 196, 116, 140, 104, 92};
static int g_appY[APP_COUNT] = {56, 68, 76, 62, 84, 70};
static int g_appW[APP_COUNT] = {800, 620, 800, 780, 800, 800};
static int g_appH[APP_COUNT] = {320, 320, 320, 320, 320, 320};
/* smallest size each app's fixed layout survives; resize stops here */
static const int kAppHomeX[APP_COUNT] = {80, 196, 116, 140, 104, 92};
static const int kAppHomeY[APP_COUNT] = {56, 68, 76, 62, 84, 70};
static const int kAppHomeW[APP_COUNT] = {800, 620, 800, 780, 800, 800};
static const int kAppMinW[APP_COUNT] = {760, 520, 760, 740, 780, 760};
static const int kAppMinH[APP_COUNT] = {300, 300, 300, 300, 300, 300};
static int g_appMax[APP_COUNT] = {0, 0, 0, 0, 0, 0};
/* normal (unmaximised) geometry, kept apart so maximising can store the
 * full-desktop geometry in g_appX/Y/W/H without losing the restore size */
static int g_appNormX[APP_COUNT] = {80, 196, 116, 140, 104, 92};
static int g_appNormY[APP_COUNT] = {56, 68, 76, 62, 84, 70};
static int g_appNormW[APP_COUNT] = {800, 620, 800, 780, 800, 800};
static int g_appNormH[APP_COUNT] = {320, 320, 320, 320, 320, 320};

/* V13 multitasking: every running, non-minimised app has a real window on
 * the desktop at the same time. g_z lists the visible windows bottom to
 * top; the top one holds the focus (g_focus, mirrored into g_screen for the
 * status bar and keyboard routing). DrawScene paints the desktop, then the
 * windows in z order into the off-screen frame, so an upper window always
 * covers what is below it and dragging it repaints the exposed strip from
 * the composed scene -- no black gaps, no flicker. */
static int g_z[APP_COUNT] = {0, 0, 0, 0, 0, 0};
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
    {'!', {0x04, 0x04, 0x04, 0x04, 0x04, 0, 0x04}},
    {'a', {0, 0, 0x0E, 0x01, 0x0F, 0x11, 0x0F}},
    {'b', {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x1E}},
    {'c', {0, 0, 0x0E, 0x11, 0x10, 0x11, 0x0E}},
    {'d', {0x01, 0x01, 0x0D, 0x13, 0x11, 0x11, 0x0F}},
    {'e', {0, 0, 0x0E, 0x11, 0x1F, 0x10, 0x0E}},
    {'f', {0x06, 0x08, 0x1E, 0x08, 0x08, 0x08, 0x08}},
    {'g', {0, 0, 0x0F, 0x11, 0x0F, 0x01, 0x0E}},
    {'h', {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x11}},
    {'i', {0x04, 0, 0x0C, 0x04, 0x04, 0x04, 0x0E}},
    {'j', {0x02, 0, 0x06, 0x02, 0x02, 0x12, 0x0C}},
    {'k', {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12}},
    {'l', {0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'m', {0, 0, 0x1A, 0x15, 0x15, 0x15, 0x15}},
    {'n', {0, 0, 0x16, 0x19, 0x11, 0x11, 0x11}},
    {'o', {0, 0, 0x0E, 0x11, 0x11, 0x11, 0x0E}},
    {'p', {0, 0, 0x1E, 0x11, 0x1E, 0x10, 0x10}},
    {'q', {0, 0, 0x0D, 0x13, 0x0F, 0x01, 0x01}},
    {'r', {0, 0, 0x16, 0x19, 0x10, 0x10, 0x10}},
    {'s', {0, 0, 0x0F, 0x10, 0x0E, 0x01, 0x1E}},
    {'t', {0x08, 0x08, 0x1E, 0x08, 0x08, 0x09, 0x06}},
    {'u', {0, 0, 0x11, 0x11, 0x11, 0x13, 0x0D}},
    {'v', {0, 0, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'w', {0, 0, 0x11, 0x15, 0x15, 0x15, 0x0A}},
    {'x', {0, 0, 0x11, 0x0A, 0x04, 0x0A, 0x11}},
    {'y', {0, 0, 0x11, 0x11, 0x0F, 0x01, 0x0E}},
    {'z', {0, 0, 0x1F, 0x02, 0x04, 0x08, 0x1F}},
    {',', {0, 0, 0, 0, 0, 0x0C, 0x04}},
    {';', {0, 0x0C, 0x0C, 0, 0x0C, 0x0C, 0x04}},
    {'(', {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}},
    {')', {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08}},
    {'%', {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}},
    {'@', {0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E}},
};

static const uint8_t *Glyph(char c)
{
    size_t i;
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

static void DrawAppIcon(int app, int x, int y, int s, uint32_t ink, uint32_t hole)
{
    switch (app) {
        case 0: IconNotes(x, y, s, ink, hole); break;
        case 1: IconCalc(x, y, s, ink, hole); break;
        case 2: IconFiles(x, y, s, ink, hole); break;
        case 3: IconClock(x, y, s, ink, hole); break;
        case 4: IconSystem(x, y, s, ink, hole); break;
        case 5: IconSettings(x, y, s, ink, hole); break;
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
    if (app < 0 || app > 5) {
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
    } else if (sel == ACCENT_GREEN) {
        C_ACCENT = C_ACCENT_GREEN;
        C_ACCENT_D = C_ACCENT_GREEN_D;
    } else {
        C_ACCENT = C_ACCENT_CYAN;
        C_ACCENT_D = C_ACCENT_CYAN_D;
    }
    g_accentSel = sel;
}

static void LoadSettings(void)
{
    char line[128];
    FILE *f;
    int accent = ACCENT_CYAN;
    int clock24 = 1;
    int cards = 1;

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
            }
        }
        fclose(f);
    }
    ApplyAccent(accent);
    g_clock24 = clock24;
    g_showCards = cards;
    printf("cybermode: settings loaded accent=%s clock24=%d cards=%d\n", AccentName(g_accentSel),
           g_clock24, g_showCards);
}

static void SaveSettings(void)
{
    FILE *f = fopen(SETTINGS_PATH, "w");
    char want[128];
    char back[128];
    size_t got = 0;
    if (f == NULL) {
        printf("cybermode: cannot save %s: %d\n", SETTINGS_PATH, errno);
        return;
    }
    snprintf(want, sizeof(want), "accent=%s\nclock24=%d\ncards=%d\n", AccentName(g_accentSel),
             g_clock24, g_showCards);
    (void)fwrite(want, 1, strlen(want), f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    printf("cybermode: settings saved accent=%s clock24=%d cards=%d\n", AccentName(g_accentSel),
           g_clock24, g_showCards);

    /* read it back with a fresh open, so the log shows what the file really holds */
    f = fopen(SETTINGS_PATH, "r");
    if (f != NULL) {
        got = fread(back, 1, sizeof(back) - 1, f);
        fclose(f);
    }
    back[got] = '\0';
    {
        char *nl = strchr(back, '\n');
        if (nl != NULL) {
            *nl = ' ';
        }
        nl = strchr(back, '\n');
        if (nl != NULL) {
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
    if (code == 51) {
        return ',';
    }
    if (code == 39) {
        return ';';
    }
    if (code == 53) {
        return '/';
    }
    for (i = 0; i < 26; i++) {
        if (letterCodes[i] == code) {
            return g_shift ? letters[i] : (char)(letters[i] - 'A' + 'a');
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
    while ((entry = readdir(dir)) != NULL && g_fileCount < 32) {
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
    if (g_fileScroll > g_fileCount - 1) {
        g_fileScroll = 0;
    }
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
    g_previewScroll = 0;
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
#define MENU_W 532
#define MENU_HEAD 78
#define MENU_ITEM_W 164
#define MENU_ITEM_H 96
#define MENU_H (MENU_HEAD + 2 * MENU_ITEM_H + 18)
#define MENU_Y (TASKBAR_Y - 12 - MENU_H)
#define SHORTCUT_X 24
#define SHORTCUT_Y 46
#define SHORTCUT_W 196
#define SHORTCUT_H 56

static const char *kAppNames[APP_COUNT] = {"NOTES",  "CALCULATOR", "FILES",
                                           "CLOCK",  "SYSTEM",     "SETTINGS"};
static const char *kAppShort[APP_COUNT] = {"NOTES", "CALC", "FILES", "CLOCK", "SYSTEM", "CONFIG"};
static const char *kAppTags[APP_COUNT] = {"LOCAL TEXT", "BASIC MATH", "DATA FOLDER",
                                          "CAIRO TIME", "ABOUT",      "CUSTOMIZE"};
static const char *kAppHints[APP_COUNT] = {
    "TYPE TO WRITE - ENTER NEW LINE - BACKSPACE DELETE",
    "CLICK THE KEYS OR TYPE NUMBERS AND OPERATORS",
    "CLICK A FOLDER TO OPEN IT, A FILE TO PREVIEW IT",
    "TIME FROM THE PL031 RTC - CAIRO RULES",
    "READ ONLY - SYSTEM FACTS FROM THE BOARD",
    "CLICK A VALUE TO CHANGE IT - SAVED AT ONCE"
};

/* settings rows: accent (3 choices), clock format (2), desktop cards (2) */
#define SETTING_COUNT 7
#define SETTING_ROW_H 52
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
    struct Rect r = {128 + i * 56, TASKBAR_Y + 5, 50, 38};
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
    struct Rect r = {MENU_X + 12 + (i % 3) * (MENU_ITEM_W + 8),
                     MENU_Y + MENU_HEAD + (i / 3) * (MENU_ITEM_H + 6), MENU_ITEM_W,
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

static struct Rect FileRowRect(int i)
{
    struct Rect r;
    r.x = CX + 4;
    r.y = CY + 32 + i * 30;
    r.w = CW - 8;
    r.h = 28;
    return r;
}

static int FilesVisibleRows(void)
{
    int fit = (CONTENT_BOTTOM - 30 - (CY + 32)) / 30;
    return fit < 1 ? 1 : fit;
}

static struct Rect ListButtonRect(void)
{
    struct Rect r = {CX + CW - 100, CY + 2, 96, 26};
    return r;
}

static struct Rect SettingButtonRect(int index)
{
    struct Rect r;
    int row = index < 3 ? 0 : (index < 5 ? 1 : 2);
    int col = index < 3 ? index : (index < 5 ? index - 3 : index - 5);
    r.x = CX + 300 + col * 128;
    r.y = CY + 8 + row * SETTING_ROW_H;
    r.w = SETTING_BTN_W;
    r.h = SETTING_BTN_H;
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
    for (i = 0; i < 8; i++) {
        LogRect("row", i, FileRowRect(i));
    }
    LogRect("list", -1, ListButtonRect());
    for (i = 0; i < SETTING_COUNT; i++) {
        LogRect("setting", i, SettingButtonRect(i));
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
        snprintf(buf, len, "%d:%02d %s", Hour12(lt), lt->tm_min, lt->tm_hour < 12 ? "AM" : "PM");
    }
}

static void FormatHms(const struct tm *lt, char *buf, size_t len)
{
    if (g_clock24) {
        snprintf(buf, len, "%02d:%02d:%02d", lt->tm_hour, lt->tm_min, lt->tm_sec);
    } else {
        snprintf(buf, len, "%d:%02d:%02d %s", Hour12(lt), lt->tm_min, lt->tm_sec,
                 lt->tm_hour < 12 ? "AM" : "PM");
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
        for (i = 0; i < SETTING_COUNT; i++) {
            r = SettingButtonRect(i);
            if (InRect(&r, x, y)) {
                g_hitKind = HIT_SETTING;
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
            g_hitIndex = i;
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
    const char *title = g_focus < 0 ? "DESKTOP" : kAppNames[g_focus];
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
    DrawText("CYBERMODE", 38, 9, 2, 3, C_ACCENT);
    Panel(156, 5, TextWidth("V13", 2, 3) + 18, 21, 7, C_ACCENT_D, C_ACCENT);
    DrawText("V13", 165, 9, 2, 3, C_TEXT);
    FillRect(214, 9, 1, 14, C_EDGE);
    Panel(224, 5, TextWidth(title, 2, 3) + 24, 21, 7, C_PANEL, C_EDGE_HI);
    FillCircle(237, 15, 3, g_focus < 0 ? C_ACCENT : kAppColor[g_focus]);
    DrawText(title, 248, 9, 2, 3, C_TEXT);
    /* real system facts in the middle, refreshed quietly by the main loop */
    if (g_memOk) {
        snprintf(line, sizeof(line), "RAM FREE %lu MB", g_memFreeKb / 1024);
        DrawText(line, 420, 9, 2, 2, C_MUTED);
    }
    snprintf(line, sizeof(line), "%d RUNNING", running);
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
    DrawText("START", s.x + 34, s.y + 11, 2, 3, hot ? C_TEXT : C_MUTED);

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
        DrawAppIconTile(i, d.x + 11, d.y + 3 + (dpressed ? 1 : 0), 28, dhot, dpressed);
        if (g_running[i] && !g_minimized[i]) {
            FillCircle(d.x + d.w / 2, d.y + d.h - 4, 3, kAppColor[i]);
        } else if (g_minimized[i]) {
            RingCircle(d.x + d.w / 2, d.y + d.h - 4, 3, 1, kAppColor[i]);
        }
        if (dhot) {
            int w = TextWidth(kAppNames[i], 2, 2) + 24;
            int tx = d.x + d.w / 2 - w / 2;
            if (tx < 4) {
                tx = 4;
            }
            Panel(tx, TASKBAR_Y - 34, w, 26, 8, C_PANEL_HI, kAppColor[i]);
            DrawTextCentered(kAppNames[i], tx + w / 2, TASKBAR_Y - 27, 2, 2, C_TEXT);
        }
    }

    snprintf(line, sizeof(line), "%.18s", g_status);
    DrawText(line, 482, TASKBAR_Y + 17, 2, 2, C_ACCENT_D);
    DrawTextRight("V13 ARM VIRT", WIDTH - MARGIN, TASKBAR_Y + 8, 2, 3, C_TEXT);
    snprintf(line, sizeof(line), "%.24s", g_inputFd >= 0 ? g_inputName : "NO INPUT");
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
    DrawText("CYBERMODE V13", m.x + 66, m.y + 16, 3, 3, C_TEXT);
    DrawText("OHOS 5.0.3 LITEOS-A", m.x + 66, m.y + 40, 2, 2, C_MUTED);
    snprintf(head, sizeof(head), "%d APPS", APP_COUNT);
    Panel(m.x + m.w - 132, m.y + 16, 112, 30, 10, C_PANEL_HI, C_EDGE_HI);
    DrawTextCentered(head, m.x + m.w - 76, m.y + 24, 2, 2, C_ACCENT);
    /* search box: type to filter, Enter opens the first match */
    Panel(m.x + m.w - 232, m.y + 48, 216, 24, 8, C_PANEL, C_EDGE_HI);
    DrawText(g_searchLen ? g_search : "TYPE TO SEARCH", m.x + m.w - 220, m.y + 53, 2, 2,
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
        DrawTextCentered(kAppNames[i], r.x + r.w / 2, r.y + 58, 2, 2, C_TEXT);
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
        struct Rect r = ShortcutRect(i);
        int hot = (g_hitKind == HIT_TILE && g_hitIndex == i);
        int pressed = hot && g_btnDown;
        int lift = hot ? 2 : 0;
        Shadow(r.x, r.y - lift, r.w, r.h, 12);
        GlassPanel(r.x, r.y - lift, r.w, r.h, 12, hot ? C_GLASS_HI : C_GLASS, 205,
                   hot ? kAppColor[i] : C_EDGE);
        FillRect(r.x + 1, r.y - lift + 12, 3, r.h - 24, hot ? kAppColor[i] : kAppColorDark[i]);
        DrawText(">", r.x + r.w - 18, r.y - lift + 20, 2, 3, hot ? kAppColor[i] : C_DIM);
        DrawAppIconTile(i, r.x + 10, r.y - lift + 9, 38, hot, pressed);
        DrawText(kAppShort[i], r.x + 58, r.y - lift + 13 + (pressed ? 1 : 0), 2, 3,
                 hot ? kAppColor[i] : C_TEXT);
        DrawText(kAppTags[i], r.x + 58, r.y - lift + 32 + (pressed ? 1 : 0), 2, 2, C_DIM);
        if (g_running[i]) {
            FillCircle(r.x + r.w - 14, r.y - lift + 12, 4, kAppColor[i]);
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
        DrawText("CYBERMODE", hx + 82, hy + 18, 4, 4, C_TEXT);
        Panel(hx + 82 + TextWidth("CYBERMODE", 4, 4) + 14, hy + 20, 62, 26, 8, C_ACCENT_D,
              C_ACCENT);
        DrawTextCentered("V13", hx + 82 + TextWidth("CYBERMODE", 4, 4) + 45, hy + 26, 2, 3,
                         C_TEXT);
        if (now > 1600000000) {
            CairoNow(now, &lt, NULL);
            snprintf(line, sizeof(line), "%s %02d %s %04d - CAIRO", kWday[lt.tm_wday % 7],
                     lt.tm_mday, kMon[lt.tm_mon % 12], lt.tm_year + 1900);
            DrawText(line, hx + 84, hy + 58, 2, 3, C_MUTED);
        }
        DrawText("MULTITASKING WINDOWS - DOCK", hx + 84, hy + 80, 2, 2,
                 C_DIM);
        for (i = 0; i < APP_COUNT; i++) {
            DrawAppIconTile(i, hx + hw - 236 + i * 38, hy + 58, 30, 0, 0);
        }
    }

    /* live widgets; Settings can hide them */
    if (g_showCards) {
        static const char *titles[3] = {"SYSTEM", "DISPLAY", "INPUT"};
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
                DrawText("OPENHARMONY 5.0.3", cx + 16, cy + 40, 2, 2, C_TEXT);
                DrawText("LITEOS-A CORTEX-A7", cx + 16, cy + 60, 2, 2, C_MUTED);
                if (g_memOk) {
                    snprintf(line, sizeof(line), "RAM %lu/%lu MB", g_memFreeKb / 1024,
                             g_memTotalKb / 1024);
                    DrawText(line, cx + 16, cy + 84, 2, 2, C_ACCENT_D);
                }
            } else if (i == 1) {
                DrawText("960 X 480 X 32", cx + 16, cy + 40, 2, 2, C_TEXT);
                DrawText("VIRTIO-GPU FB", cx + 16, cy + 60, 2, 2, C_MUTED);
                DrawText("OFF-SCREEN FRAME", cx + 16, cy + 84, 2, 2, C_ACCENT_D);
            } else {
                DrawText("TABLET + KEYBOARD", cx + 16, cy + 40, 2, 2, C_TEXT);
                snprintf(line, sizeof(line), "EVENTS %06d", g_events);
                DrawText(line, cx + 16, cy + 60, 2, 2, C_MUTED);
                DrawText(g_inputFd >= 0 ? "INPUT READY" : "NO INPUT DEVICE", cx + 16, cy + 84,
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
        DrawText("WINDOW CONTROLS", gx + 18, gy + 14, 2, 3, C_ACCENT);
        DrawText("DRAG, RESIZE, STACK - F3 SWITCHES WINDOWS", gx + 18, gy + 34, 2, 2, C_DIM);
        /* minimise */
        Panel(gx + 18, gy + 56, 44, 28, 8, C_TILE, C_EDGE_HI);
        FillRect(gx + 30, gy + 74, 20, 3, C_TEXT);
        DrawText("MINIMIZE", gx + 72, gy + 64, 2, 2, C_TEXT);
        /* maximise */
        Panel(gx + 196, gy + 56, 44, 28, 8, C_TILE, C_EDGE_HI);
        Panel(gx + 208, gy + 63, 20, 14, 2, C_TILE, C_TEXT);
        DrawText("MAXIMIZE", gx + 250, gy + 64, 2, 2, C_TEXT);
        /* exit */
        Panel(gx + 374, gy + 56, 44, 28, 8, C_DANGER_D, C_DANGER);
        DrawCross(gx + 388, gy + 63, 16, C_TEXT);
        DrawText("EXIT APP", gx + 428, gy + 64, 2, 2, C_TEXT);
    }
    DrawText("START SEARCH, DOCK OR KEYS 1 TO 6 OPEN APPS - F3 SWITCH", 236, 416, 2, 2, C_DIM);
    {
        struct Rect b = SurpriseBadgeRect();
        int hot = (g_hitKind == HIT_SURPRISE);
        int pressed = hot && g_btnDown;
        Panel(b.x, b.y, b.w, b.h, 8, pressed ? C_ACCENT_D : (hot ? C_PANEL_HI : C_PANEL),
              hot ? C_ACCENT : C_EDGE_HI);
        DrawMark(b.x + 8, b.y + 7 + (pressed ? 1 : 0), 16, hot ? C_TEXT : C_ACCENT,
                 pressed ? C_ACCENT_D : C_PANEL);
        DrawText("V13", b.x + 30, b.y + 8 + (pressed ? 1 : 0), 2, 3, C_TEXT);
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
    DrawText(kAppNames[app], g_winX + 52, g_winY + 9, 2, 3,
             app == g_focus ? C_TEXT : C_MUTED);
    DrawText(kAppTags[app], g_winX + 52, g_winY + 27, 2, 2, C_DIM);
    if (g_winMax) {
        DrawText("MAXIMIZED", g_winX + 52 + TextWidth(kAppNames[app], 2, 3) + 18,
                 g_winY + 9, 2, 2, kAppColor[app]);
    }

    DrawWindowButton(MinimizeRect(), HIT_MINIMIZE, NULL);
    DrawWindowButton(MaximizeRect(), HIT_MAXIMIZE, NULL);
    DrawWindowButton(CloseRect(), HIT_CLOSE, NULL);

    /* recessed content well */
    Panel(CX - 8, CY - 6, CW + 16, CH + 14, 12, C_BG2, C_EDGE);

    FillRect(CX, g_winY + WIN_H - 38, CW, 1, C_EDGE);
    DrawText(kAppHints[app], CX, g_winY + WIN_H - 24, 2, 2, C_DIM);
    DrawWindowButton(ExitRect(), HIT_EXIT, "EXIT APP");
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

    DrawText("/STORAGE/DATA/NOTES.TXT", CX, CY + 2, 2, 2, C_ACCENT);
    DrawChip(CX + CW - 108, CY - 4, "AUTOSAVE", C_ACCENT_D);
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
        DrawText("START TYPING TO WRITE A NOTE", CX + 52, NOTES_TOP, 2, 3, C_MUTED);
    }
    if (skip > 0) {
        snprintf(foot, sizeof(foot), "LAST %d OF %d LINES", visible, total);
    } else if (total == 1) {
        snprintf(foot, sizeof(foot), "1 LINE");
    } else {
        snprintf(foot, sizeof(foot), "%d LINES", total);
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
    DrawText("RESULT", CX + 14, CY + 6, 2, 2, C_ACCENT);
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

    if (g_filePreviewOpen) {
        struct Rect b = ListButtonRect();
        int hot = (g_hitApp == g_drawApp && g_hitKind == HIT_LIST);
        DrawText(g_filePreviewName, CX, CY + 2, 2, 2, C_ACCENT);
        Panel(b.x, b.y, b.w, b.h, 8, hot ? C_TILE_HI : C_PANEL_HI, hot ? C_ACCENT : C_EDGE);
        DrawTextCentered("LIST", b.x + b.w / 2, b.y + 7, 2, 3, hot ? C_ACCENT : C_TEXT);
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
                DrawText("FILE IS EMPTY", CX + 4, CY + 38, 2, 3, C_MUTED);
            }
        }
        {
            int total = FilesPreviewLineCount();
            int fit = ((CONTENT_BOTTOM - 30) - (CY + 38)) / 18 + 1;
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
            DrawText(note, CX, CONTENT_BOTTOM - 12, 2, 2, C_DIM);
        }
        snprintf(line, sizeof(line), "%u BYTES READ ONLY", (unsigned)g_filePreviewLen);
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
    snprintf(line, sizeof(line), "%d ITEMS", g_fileCount);
    DrawTextRight(line, CX + CW, CY + 2, 2, 2, C_MUTED);
    FillRect(CX, CY + 26, CW, 1, C_EDGE);
    if (!g_filesAvailable) {
        DrawText("STORAGE FOLDER IS UNAVAILABLE", CX + 4, CY + 40, 2, 3, C_WARN);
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
        DrawSmallFileIcon(r.x + 12, r.y + 4, g_fileTypes[idx], hot ? C_ACCENT : C_TEXT,
                          hot ? C_TILE_HI : C_PANEL);
        snprintf(line, sizeof(line), "%.60s", g_fileNames[idx]);
        DrawText(line, r.x + 42, r.y + 7, 2, 2, hot ? C_ACCENT : C_TEXT);
        if (g_fileTypes[idx] == 'D') {
            DrawTextRight("DIR", r.x + r.w - 12, r.y + 7, 2, 2, C_MUTED);
        } else if (g_fileTypes[idx] == 'F') {
            snprintf(line, sizeof(line), "%u B", g_fileSizes[idx]);
            DrawTextRight(line, r.x + r.w - 12, r.y + 7, 2, 2, C_MUTED);
        }
            row++;
        }
        if (g_fileScroll + row < g_fileCount || g_fileScroll > 0) {
            snprintf(line, sizeof(line), "ITEMS %d-%d OF %d - PGDN MORE",
                     g_fileCount ? g_fileScroll + 1 : 0, g_fileScroll + row, g_fileCount);
            DrawText(line, CX + 4, CONTENT_BOTTOM - 12, 2, 2, C_MUTED);
        }
    }
    if (row == 0) {
        DrawText("NO FILES YET - THE NOTES APP SAVES HERE", CX + 4, CY + 40, 2, 3, C_MUTED);
    }
    FillRect(CX, CONTENT_BOTTOM - 22, CW, 1, C_EDGE);
    DrawText("TEXT PREVIEW UP TO 2KB", CX, CONTENT_BOTTOM - 12, 2, 2, C_DIM);
    DrawTextRight("STORAGE READY", CX + CW, CONTENT_BOTTOM - 12, 2, 2, C_ACCENT_D);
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
    DrawText("CAIRO", CX + 16, CY + 12, 2, 3, C_ACCENT);
    DrawTextRight("ANALOG", CX + 364, CY + 12, 2, 2, C_DIM);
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
    DrawTextCentered("CAIRO LOCAL TIME", cx, CY + CH - 26, 2, 2, C_DIM);

    Panel(CX + 396, CY, CW - 396, CH, 12, C_PANEL_HI, C_EDGE);
    DrawText("UTC", CX + 412, CY + 12, 2, 2, C_ACCENT);
    FormatHm(&gt, line, sizeof(line));
    DrawTextCentered(line, CX + 396 + (CW - 396) / 2, CY + 22, 6, 5, C_TEXT);
    snprintf(line, sizeof(line), "%02d:%02d:%02d", gt.tm_hour, gt.tm_min, gt.tm_sec);
    DrawTextCentered(line, CX + 396 + (CW - 396) / 2, CY + 72, 4, 4, C_TEXT);
    snprintf(line, sizeof(line), "%s %02d %s %04d", kWday[gt.tm_wday % 7], gt.tm_mday,
             kMon[gt.tm_mon % 12], gt.tm_year + 1900);
    DrawTextCentered(line, CX + 396 + (CW - 396) / 2, CY + 104, 2, 3, C_MUTED);
    FillRect(CX + 408, CY + 126, CW - 420, 1, C_EDGE);
    DrawText("LOCAL OFFSET", CX + 412, CY + 138, 2, 2, C_MUTED);
    snprintf(line, sizeof(line), "UTC+%d", off / 3600);
    DrawTextRight(line, CX + CW - 16, CY + 138, 2, 2, C_TEXT);
    DrawText("DAYLIGHT SAVING", CX + 412, CY + 162, 2, 2, C_MUTED);
    DrawTextRight((off == CAIRO_DST_OFFSET) ? "ACTIVE" : "NOT ACTIVE", CX + CW - 16, CY + 162, 2,
                  2, C_TEXT);
    DrawText("TIME SOURCE", CX + 412, CY + 186, 2, 2, C_MUTED);
    DrawTextRight("PL031 + CAIRO", CX + CW - 16, CY + 186, 2, 2, C_TEXT);
    DrawText("EPOCH", CX + 412, CY + 210, 2, 2, C_MUTED);
    snprintf(line, sizeof(line), "%lu", (unsigned long)utc);
    DrawTextRight(line, CX + CW - 16, CY + 210, 2, 2, C_TEXT);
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
    int split = CX + 560;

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
    DrawTextCentered("CYBERMODE V13", split + 96, CY + 92, 2, 3, C_TEXT);
    snprintf(up, sizeof(up), "%d APPS INSTALLED", APP_COUNT);
    DrawTextCentered(up, split + 96, CY + 114, 2, 2, C_MUTED);
    DrawTextCentered("GITHUB ACTIONS BUILD", split + 96, CY + 134, 2, 2, C_DIM);
    DrawTextCentered("QEMU VERIFIED BUILD", split + 96, CY + 154, 2, 2, C_DIM);
    DrawTextCentered("DIRECT FRAMEBUFFER", split + 96, CY + CH - 26, 2, 2, C_DIM);
}


/* one labelled row of choices; the chosen value is filled with the accent */
static void DrawSettingRow(int row, const char *label, const char *hint, const char *const *opts,
                           int first, int count, int chosen, int enabled)
{
    int y = CY + 8 + row * SETTING_ROW_H;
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
    static const char *accentOpts[3] = {"CYAN", "AMBER", "GREEN"};
    static const char *clockOpts[2] = {"24 HOUR", "12 HOUR"};
    static const char *cardOpts[2] = {"SHOW", "HIDE"};
    char line[64];
    int y = CY + 8 + 3 * SETTING_ROW_H;

    DrawSettingRow(0, "ACCENT COLOUR", "USED EVERYWHERE", accentOpts, 0, 3, g_accentSel, 1);
    DrawSettingRow(1, "CLOCK FORMAT", "HEADER AND CLOCK APP", clockOpts, 3, 2,
                   g_clock24 ? 0 : 1, 1);
    DrawSettingRow(2, "DESKTOP CARDS", "QUICK FACTS ON DESKTOP", cardOpts, 5, 2,
                   g_showCards ? 0 : 1, 1);

    FillRect(CX + 16, y + 4, CW - 32, 1, C_EDGE);
    DrawText("SAVED TO /STORAGE/DATA/SETTINGS.TXT", CX + 16, y + 14, 2, 2, C_MUTED);
    snprintf(line, sizeof(line), "ACCENT %s - CLOCK %s - CARDS %s",
             accentOpts[g_accentSel], g_clock24 ? "24H" : "12H", g_showCards ? "SHOWN" : "HIDDEN");
    DrawText(line, CX + 16, y + 34, 2, 2, C_ACCENT_D);
    /* a live swatch of the chosen accent */
    FillRoundRect(CX + CW - 132, y + 10, 116, 34, 8, C_ACCENT);
    DrawTextCentered(accentOpts[g_accentSel], CX + CW - 74, y + 20, 2, 3, C_BG);

    /* what this build is, so the page is not just switches */
    snprintf(line, sizeof(line), "BUILD V13 - %d APPS - MULTI WINDOW - INPUT %.14s", APP_COUNT,
             g_inputFd >= 0 ? g_inputName : "NONE");
    DrawText(line, CX + 16, y + 54, 2, 2, C_DIM);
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
    DrawTextCentered("SURPRISE!", x + w / 2, y + 118, 4, 4, C_TEXT);
    DrawTextCentered("CYBERMODE V13 IS READY", x + w / 2, y + 152, 2, 3, C_ACCENT);
    DrawTextCentered("BUILT WHILE YOU WERE AWAY", x + w / 2, y + 172, 2, 2, C_MUTED);
    for (i = 0; i < APP_COUNT; i++) {
        DrawAppIconTile(i, x + 104 + i * 34, y + 194, 26, 0, 0);
    }
    DrawTextCentered("CLICK ANYWHERE TO CLOSE", x + w / 2, y + h - 22, 2, 2, C_DIM);
}

static void Notify(const char *text)
{
    snprintf(g_toast, sizeof(g_toast), "%s", text);
    g_toastTicks = 150; /* about 3 s at the 20 ms loop tick */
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
static struct Rect SwitcherRect(void)
{
    int w = g_zCount * 128 + 24;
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
    DrawTextCentered("F3 NEXT - ENTER OPEN", m.x + m.w / 2, m.y + 10, 2, 2,
                     C_MUTED);
    for (i = 0; i < g_zCount; i++) {
        int app = g_z[i];
        int x = m.x + 16 + i * 128;
        int sel = (i == g_switchSel);
        Panel(x, m.y + 34, 112, 78, 12, sel ? C_PANEL_HI : C_PANEL,
              sel ? kAppColor[app] : C_EDGE);
        DrawAppIconTile(app, x + 34, m.y + 42, 44, sel, 0);
        DrawTextCentered(kAppShort[app], x + 56, m.y + 92, 2, 2,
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
    r.w = TextWidth("00:00 PM", 3, 4) + 22;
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

static void DrawOverlays(void)
{
    char line[32];
    ClockHmText(line, sizeof(line));
    DrawTextRight(line, WIDTH - MARGIN, 7, 3, 4, C_TEXT);
    FillCircle(WIDTH - MARGIN - TextWidth(line, 3, 4) - 14, 16, 3, C_ACCENT);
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

/* The rectangle a hit target occupies, so hover and press states repaint only
 * that control instead of the whole 960x480 frame. Before V11 every hover
 * change set g_fullDirty, which recomposed and republished the entire screen
 * while the pointer crossed the desktop: the main source of visible lag under
 * TCG, even though composition itself was already off-screen. */
static struct Rect HitRect(int kind, int index)
{
    struct Rect r = {0, 0, 0, 0};
    switch (kind) {
        case HIT_TILE:
            if (index >= 0 && index < SHORTCUT_COUNT) r = ShortcutRect(index);
            break;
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
            if (index >= 0 && index < 9) r = FileRowRect(index);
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
    snprintf(g_status, sizeof(g_status), "FOCUS %s", kAppNames[app]);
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
        } else if (app == 2) {
            LoadNotes();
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
    snprintf(g_status, sizeof(g_status), "%s %s", wasMinimized ? "RESTORED" : "OPENED",
             kAppNames[app]);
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
    snprintf(g_status, sizeof(g_status), "CLOSED %s", kAppNames[app]);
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
    snprintf(g_status, sizeof(g_status), "MINIMIZED %s", kAppNames[app]);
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
        snprintf(g_status, sizeof(g_status), "RESTORED %s", kAppNames[app]);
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
        snprintf(g_status, sizeof(g_status), "MAXIMIZED %s", kAppNames[app]);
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
    snprintf(g_status, sizeof(g_status), "BACK TO DESKTOP");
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
            struct Rect card = {m.x + 16 + i * 128, m.y + 34, 112, 78};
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
            snprintf(g_status, sizeof(g_status), "SURPRISE");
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
            Notify("SETTING SAVED");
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
                if (g_fileTypes[index] == 'F') {
                    OpenFilePreview(index);
                    g_fullDirty = 1;
                } else {
                    EnterDir(index);
                }
            }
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
        if (g_surpriseOpen) {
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
    int lastHitKind = HIT_NONE;
    int lastHitIndex = -1;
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
    LoadSettings();
    SysInfoRefresh();
    LogUiRects();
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
            if (g_focus == 2) {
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
        usleep(20 * 1000);
    }
    return 0;
}

#endif
