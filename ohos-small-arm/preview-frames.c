/* Host-side preview harness: compiles the exact app source and renders the frames
 * the QEMU run would show, so the UI can be inspected before spending a build. */
#define CYBERMODE_PREVIEW 1
#include "cybermode_fb.c"

static void WritePPM(const char *path)
{
    FILE *f = fopen(path, "wb");
    int y;
    int x;
    if (f == NULL) {
        printf("cannot write %s\n", path);
        exit(1);
    }
    fprintf(f, "P6\n%d %d\n255\n", WIDTH, HEIGHT);
    for (y = 0; y < HEIGHT; y++) {
        for (x = 0; x < WIDTH; x++) {
            uint32_t v = g_back[(size_t)y * WIDTH + x];
            unsigned char px[3];
            px[0] = (unsigned char)(v & 0xFFu);
            px[1] = (unsigned char)((v >> 8) & 0xFFu);
            px[2] = (unsigned char)((v >> 16) & 0xFFu);
            fwrite(px, 1, 3, f);
        }
    }
    fclose(f);
}

static void Compose(void)
{
    ClipAll();
    DrawScene();
    DrawOverlays();
    ClipAll();
}

static void Shot(const char *dir, const char *name)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/%s.ppm", dir, name);
    Compose();
    WritePPM(path);
    printf("wrote %s\n", path);
}

/* the same integer mapping the app uses for an absolute pointer event */
static int FracToPixelX(double f)
{
    int v = (int)(f * 0x7FFF);
    return v * WIDTH / 32767;
}

static int FracToPixelY(double f)
{
    int v = (int)(f * 0x7FFF);
    return v * HEIGHT / 32767;
}

static void Tap(double fx, double fy)
{
    int x = FracToPixelX(fx);
    int y = FracToPixelY(fy);
    g_ptrX = x;
    g_ptrY = y;
    HitTest(x, y);
    printf("  tap %.3f,%.3f -> px %d,%d -> hit kind=%d index=%d\n", fx, fy, x, y, g_hitKind,
           g_hitIndex);
    HandleClick(x, y);
}

static void Press(int code)
{
    printf("  key %d\n", code);
    HandleKey(code);
}

static void Type(const char *s)
{
    static const char letters[26] = {'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P',
                                     'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L',
                                     'Z', 'X', 'C', 'V', 'B', 'N', 'M'};
    static const int letterCodes[26] = {16, 17, 18, 19, 20, 21, 22, 23, 24, 25,
                                        30, 31, 32, 33, 34, 35, 36, 37, 38,
                                        44, 45, 46, 47, 48, 49, 50};
    const char *p;
    for (p = s; *p != '\0'; p++) {
        char c = *p;
        int i;
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        for (i = 0; i < 26; i++) {
            if (letters[i] == c) {
                Press(letterCodes[i]);
            }
        }
    }
}

int main(int argc, char **argv)
{
    const char *dir = argc > 2 ? argv[2] : "/tmp/ui/frames";
    RtcOpen();
    LoadNotes();
    printf("notes loaded: %lu bytes\n", (unsigned long)g_notesLen);

    if (argc > 1 && strcmp(argv[1], "hit") == 0) {
        int x = atoi(argv[2]);
        int y = atoi(argv[3]);
        HitTest(x, y);
        printf("hit kind=%d index=%d\n", g_hitKind, g_hitIndex);
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "frac") == 0) {
        double fx = atof(argv[2]);
        double fy = atof(argv[3]);
        printf("px %d,%d\n", FracToPixelX(fx), FracToPixelY(fy));
        return 0;
    }

    /* the CI interaction sequence, against the same code the image runs */
    g_screen = SCREEN_HOME;
    g_ptrX = 480;
    g_ptrY = 300;
    g_ptrX = 294;
    g_ptrY = 190;
    HitTest(g_ptrX, g_ptrY);
    Shot(dir, "01-desktop");
    g_ptrX = 480;
    g_ptrY = 300;
    HitTest(g_ptrX, g_ptrY);
    Tap(0.30677, 0.39688);
    Shot(dir, "02-calculator");
    Tap(0.15052, 0.36771);
    Tap(0.85052, 0.74271);
    Tap(0.38385, 0.61771);
    Tap(0.61719, 0.74271);
    printf("  calculator display: %s\n", g_calcDisplay);
    Shot(dir, "03-calculator-result");
    Press(1);
    Press(2);
    Type("HELLO");
    printf("  notes now %lu bytes\n", (unsigned long)g_notesLen);
    Shot(dir, "04-notes");
    Press(1);
    Tap(0.50052, 0.39688);
    Shot(dir, "05-files");
    Tap(0.49635, 0.33021);
    printf("  preview open=%d name=%s len=%lu\n", g_filePreviewOpen, g_filePreviewName,
           (unsigned long)g_filePreviewLen);
    Shot(dir, "06-files-preview");
    Tap(0.90260, 0.17813);
    Press(1);
    Press(5);
    Shot(dir, "07-clock");
    Press(1);
    Press(6);
    Shot(dir, "08-system");
    return 0;
}
