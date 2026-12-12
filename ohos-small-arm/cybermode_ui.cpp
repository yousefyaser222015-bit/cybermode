/* Cybermode UI for the OpenHarmony small system on QEMU ARM (board arm_virt).
 * Drop-in replacement for vendor/ohemu/qemu_small_system_demo/apps/src/sample_ui.cpp.
 * Dark lite-graphic UI built only from primitives the product's own sample already
 * uses. No font and no image asset is needed: the CYBERMODE wordmark is drawn as a
 * 5x7 block-font grid of UIView cells, so it renders whether or not the image ships
 * a font.
 */
#include "animator/animator.h"
#include "common/graphic_startup.h"
#include "common/screen.h"
#include "common/task_manager.h"
#include "components/root_view.h"
#include "components/ui_view.h"
#include "engines/gfx/soft_engine.h"
#include "gfx_utils/graphic_types.h"
#include "hal_tick.h"
#include "hilog/log.h"
#include "window/window.h"
#include <stdio.h>
#include <unistd.h>

#undef LOG_TAG
#define LOG_TAG "Cybermode"
using namespace OHOS;

static const uint32_t BG = 0xFF070B10;
static const uint32_t TILE = 0xFF101A24;
static const uint32_t ACCENT = 0xFF19D2C8;
static const uint32_t DIM = 0xFF2A4553;
static const uint32_t TEXT = 0xFFCFE9E6;

struct Glyph { char c; uint8_t rows[7]; };
static const Glyph kGlyphs[] = {
    {'C', {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}}, {'Y', {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}},
    {'B', {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}}, {'E', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}},
    {'R', {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}}, {'M', {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}},
    {'O', {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'D', {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}},
    {'S', {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}}, {'H', {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
    {'L', {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}}, {'N', {0x11,0x19,0x15,0x13,0x11,0x11,0x11}},
    {'P', {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}}, {'A', {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}},
    {'G', {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}}, {'T', {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
    {'I', {0x1F,0x04,0x04,0x04,0x04,0x04,0x1F}}, {'V', {0x11,0x11,0x11,0x11,0x0A,0x0A,0x04}},
    {'U', {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'Q', {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}},
    {'W', {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}}, {'F', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}},
    {'X', {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}}, {'K', {0x11,0x12,0x14,0x18,0x14,0x12,0x11}},
    {' ', {0,0,0,0,0,0,0}}, {'-', {0,0,0,0x1F,0,0,0}},
    {'0', {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}}, {'1', {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}},
    {'2', {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}}, {'3', {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}},
    {'4', {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}}, {'5', {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}},
    {'6', {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}}, {'7', {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}},
    {'8', {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}}, {'9', {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}},
    {':', {0,0x04,0x04,0,0x04,0x04,0}},
};

static const uint8_t* Rows(char c)
{
    for (size_t i = 0; i < sizeof(kGlyphs)/sizeof(kGlyphs[0]); i++) {
        if (kGlyphs[i].c == c) return kGlyphs[i].rows;
    }
    return kGlyphs[0].rows;
}

static void Fill(UIView* v, uint32_t argb)
{
    v->SetStyle(STYLE_BACKGROUND_COLOR, argb);
    v->SetStyle(STYLE_BACKGROUND_OPA, 255);
}

static int16_t TextWidth(const char* s, int16_t cell, int16_t gap)
{
    int16_t n = 0;
    for (const char* p = s; *p; p++) n++;
    return n ? static_cast<int16_t>(n * (5 * cell + gap) - gap) : 0;
}

static void DrawText(RootView* root, const char* s, int16_t x, int16_t y,
                     int16_t cell, int16_t gap, uint32_t argb)
{
    int16_t cx = x;
    for (const char* p = s; *p; p++) {
        const uint8_t* rows = Rows(*p);
        for (int r = 0; r < 7; r++)
            for (int c = 0; c < 5; c++)
                if ((rows[r] >> (4 - c)) & 1) {
                    UIView* dot = new UIView();
                    dot->SetPosition(cx + c * cell, y + r * cell, cell, cell);
                    Fill(dot, argb);
                    root->Add(dot);
                }
        cx += 5 * cell + gap;
    }
}

static void Tile(RootView* root, int16_t x, int16_t y, int16_t w, int16_t h, const char* label)
{
    UIView* body = new UIView();
    body->SetPosition(x, y, w, h);
    Fill(body, TILE);
    root->Add(body);
    UIView* edge = new UIView();
    edge->SetPosition(x, y, 3, h);
    Fill(edge, ACCENT);
    root->Add(edge);
    DrawText(root, label, x + 18, y + 16, 2, 3, TEXT);
}

class Scanner : public AnimatorCallback {
public:
    explicit Scanner(UIView* bar) : animator_(this, nullptr, 33, true), bar_(bar) {}
    void Start() { last_ = HALTick::GetInstance().GetTime(); animator_.Start(); }
    void Callback(UIView* view) override
    {
        (void)view;
        if (bar_ == nullptr) return;
        uint32_t now = HALTick::GetInstance().GetTime();
        if (HALTick::GetInstance().GetElapseTime(last_) < 33) return;
        last_ = now;
        x_ += step_;
        if (x_ > 930 || x_ < 12) { step_ = -step_; x_ += step_; }
        bar_->SetPosition(x_, 452, 8, 8);
        RootView::GetInstance()->Invalidate();
    }
private:
    Animator animator_;
    UIView* bar_ = nullptr;
    uint32_t last_ = 0;
    int16_t x_ = 12;
    int16_t step_ = 6;
};

int main(int argc, char* argv[])
{
    (void)argc; (void)argv;
    OHOS::GraphicStartUp::Init();
    static OHOS::SoftEngine engine;
    OHOS::SoftEngine::InitGfxEngine(&engine);

    RootView* root = RootView::GetInstance();
    const int16_t sw = Screen::GetInstance().GetWidth();
    const int16_t sh = Screen::GetInstance().GetHeight();
    root->SetPosition(0, 0);
    root->Resize(sw, sh);
    Fill(root, BG);

    UIView* rule = new UIView();
    rule->SetPosition(24, 30, sw - 48, 2);
    Fill(rule, DIM);
    root->Add(rule);

    const int16_t cell = 5;
    const int16_t wmW = TextWidth("CYBERMODE", cell, 6);
    DrawText(root, "CYBERMODE", (sw - wmW) / 2, 56, cell, 6, ACCENT);
    UIView* under = new UIView();
    under->SetPosition((sw - wmW) / 2, 56 + 7 * cell + 8, wmW, 2);
    Fill(under, ACCENT);
    root->Add(under);

    const int16_t tileW = 210, tileH = 150, gapX = 18, y0 = 150;
    const int16_t x0 = (sw - (4 * tileW + 3 * gapX)) / 2;
    Tile(root, x0 + 0 * (tileW + gapX), y0, tileW, tileH, "SHELL");
    Tile(root, x0 + 1 * (tileW + gapX), y0, tileW, tileH, "SENSORS");
    Tile(root, x0 + 2 * (tileW + gapX), y0, tileW, tileH, "RADIO");
    Tile(root, x0 + 3 * (tileW + gapX), y0, tileW, tileH, "POWER");

    UIView* foot = new UIView();
    foot->SetPosition(24, 440, sw - 48, 1);
    Fill(foot, DIM);
    root->Add(foot);
    DrawText(root, "OPENHARMONY SMALL SYSTEM - QEMU ARM VIRT", 24, 408, 2, 2, TEXT);

    UIView* dot = new UIView();
    dot->SetPosition(12, 452, 8, 8);
    Fill(dot, ACCENT);
    root->Add(dot);
    static Scanner scanner(dot);
    scanner.Start();

    OHOS::WindowConfig config = {};
    config.rect.SetRect(0, 0, sw - 1, sh - 1);
    OHOS::Window* window = OHOS::Window::CreateWindow(config);
    if (window == nullptr) {
        GRAPHIC_LOGE("Cybermode: CreateWindow failed");
        return 1;
    }
    window->BindRootView(root);
    window->Show();
    HILOG_INFO(HILOG_MODULE_APP, "Cybermode UI up at %dx%d", sw, sh);
    while (1) {
        OHOS::TaskManager::GetInstance()->TaskHandler();
        usleep(16 * 1000);
    }
    return 0;
}
