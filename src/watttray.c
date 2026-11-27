/*
 * WattTray - minimal battery charge/discharge rate meter for the Windows tray.
 *
 * Plain C + Win32, no C runtime. Design goals: near-zero CPU and memory.
 *  - One status query to the battery driver per tick (~0.3 ms; no WMI, no setupapi).
 *  - 1 s coalescable timer, matching the driver's own refresh; stopped entirely while the
 *    display is off.
 *  - Explorer is only messaged when the icon's pixels change; the tooltip text is refreshed
 *    lazily, when the pointer reaches the icon.
 *  - Process opts into EcoQoS (efficiency cores, low clock) and trims its working set.
 *
 * Icon: digits are hinted grayscale glyphs (Segoe UI Semibold, the taskbar's own family,
 * that ships with Windows) placed one by one by their measured ink; the decimal point is drawn
 * on the pixel grid. The icon is a single-colour alpha mask with no backdrop or sign: colour
 * gives the direction (green charging, off-white discharging) and follows the taskbar theme.
 */
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <shellapi.h>

#define APP_NAME     L"WattTray"
#define WND_CLASS    L"WattTrayWnd"
#define WM_TRAY      (WM_APP + 1)
#define ID_TIMER     1
#define IDM_STATUS   9
#define IDM_AUTO     10
#define IDM_EXIT     11
#define TICK_MS      1000         /* the battery driver refreshes its reading about once a second */
#define TICK_SLACK   150          /* let Windows fold our wakeup into a neighbouring one */
#define MAX_ICON     64

#define FONT_FACE    L"Segoe UI Semibold"
#define FONT_WEIGHT  600
#define WIDTH_PCT    88           /* narrowest glyph width used, % of the face's natural width */
#define INK_FULL     28           /* glyph coverage (of 64) drawn fully opaque; lower = heavier strokes */
#define STEM_PCT     17           /* stroke weight of the face, % of digit height: for the hand-drawn sign and point */
#define MIN_CAP_3SF  36           /* use 3 significant figures if digits stay >= this % of icon height */
#define MIN_CAP_PX   10           /* ...and at least this many pixels tall */

#define RUN_KEY      L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define APPROVED_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run"
#define THEME_KEY    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize"

/* ---- freestanding helpers (no CRT) ---- */
int _fltused = 0;
void *memset(void *d, int c, size_t n) { volatile unsigned char *p = d; while (n--) *p++ = (unsigned char)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { volatile unsigned char *p = d; const unsigned char *q = s; while (n--) *p++ = *q++; return d; }
int memcmp(const void *a, const void *b, size_t n) { const unsigned char *p = a, *q = b; for (; n; n--, p++, q++) if (*p != *q) return *p - *q; return 0; }

/* SYSTEM_BATTERY_STATE (winnt.h layout) */
typedef struct {
    BOOLEAN AcOnLine, BatteryPresent, Charging, Discharging, Spare1[3];
    BYTE    Tag;
    DWORD   MaxCapacity, RemainingCapacity;   /* mWh */
    DWORD   Rate;                             /* mW, signed: <0 discharging */
    DWORD   EstimatedTime, DefaultAlert1, DefaultAlert2;
} BATSTATE;
typedef LONG (NTAPI *NtPowerInformation_t)(int, PVOID, ULONG, PVOID, ULONG);
#define SystemBatteryState 5

static const GUID kDisplayState = { 0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 } };
static const GUID kAcDcSource   = { 0x5d3e9a59, 0xe9d5, 0x4b00, { 0xa6, 0xbd, 0xff, 0x34, 0xff, 0x51, 0x65, 0x48 } };
static const MAT2 kIdentity     = { { 0, 1 }, { 0, 0 }, { 0, 0 }, { 0, 1 } };

/* Fluent semantic colours for (dark, light) taskbars */
enum { TONE_NEUTRAL, TONE_CHARGE };
static const COLORREF kTone[2][2] = {
    { RGB(222, 222, 220), RGB(48, 48, 48) },      /* soft off-white / graphite */
    { RGB(132, 208, 122), RGB(15, 123, 15) },
};

static NtPowerInformation_t g_npi;
static HWND            g_hwnd;
static UINT            g_msgTaskbar;
static NOTIFYICONDATAW g_nid;
static HICON           g_icon;
static BOOL            g_ticking;
static HANDLE          g_bat = INVALID_HANDLE_VALUE;   /* battery device, for direct status queries */
static ULONG           g_batTag;
static int             g_batRetry;       /* ticks until the device is looked for again */
static DWORD           g_raw, g_rawFlags;/* last raw reading, to detect firmware refreshes */
static BOOL            g_light;          /* light taskbar theme */
static WCHAR           g_status[64];     /* one-line status for the menu header */

/* icon canvas */
static int      g_size;
static HDC      g_dc;
static HBITMAP  g_bmp, g_mask;
static DWORD   *g_bits;
static HFONT    g_font, g_oldFont;
static BYTE     g_alpha[MAX_ICON * MAX_ICON];
static BYTE     g_glyph[32 * 1024];
static BYTE     g_zeroMask[MAX_ICON * MAX_ICON / 8];

/* text metrics for the font currently selected (see Measure) */
static struct {
    int sf;              /* significant figures shown in the icon */
    int cap, asc;        /* visible digit height in px; its top above the baseline */
    int t, arm;          /* hand-drawn stroke and sign arm */
    int signW, gap;
} L;

/* Geometry (tunable by the WT_DUMP test build). */
static struct {
    int armPct;      /* +/- arm length beyond the stroke, % of digit height */
    int maxCapPct;   /* digit height limit, % of icon */
} G = { 20, 70 };

static const WCHAR *g_face = FONT_FACE;
static int      g_weight = FONT_WEIGHT, g_full = INK_FULL, g_stem = STEM_PCT, g_narrow = WIDTH_PCT, g_widthPct = 100, g_fitW;   /* variables only so the test build can compare */
static int      g_fontH;         /* height of the font selected into g_dc */
static void     ClearGlyphCache(void);
static int      g_fitKey, g_fitH;/* last text shape fitted, and the font height it got */
static int      g_capLimit;      /* common digit height for every reading (0 while it is being worked out) */

static WCHAR    g_shown[12];
static int      g_shownSign;
static COLORREF g_shownColor = 0xFFFFFFFF;

#ifdef WT_DUMP
static int g_forceSize;
#endif

/* ---------------------------------------------------------------- number formatting */

/* Watts with `sf` significant figures (3: 9.32 / 12.1 / 105, 2: 9.3 / 12 / 105). */
static void FormatWatts(DWORD mw, int sf, WCHAR *o)
{
    if (sf >= 3 && mw < 9995)       { DWORD c = (mw + 5) / 10;  wsprintfW(o, L"%u.%02u", c / 100, c % 100); }
    else if (sf >= 3 && mw < 99950) { DWORD d = (mw + 50) / 100; wsprintfW(o, L"%u.%u", d / 10, d % 10); }
    else if (sf < 3 && mw < 9950)   { DWORD d = (mw + 50) / 100; wsprintfW(o, L"%u.%u", d / 10, d % 10); }
    else                              wsprintfW(o, L"%u", (mw + 500) / 1000);
}

/* ---------------------------------------------------------------- theme / size */

static void ReadTheme(void)
{
    DWORD v = 0, cb = sizeof v;
    g_light = RegGetValueW(HKEY_CURRENT_USER, THEME_KEY, L"SystemUsesLightTheme",
                           RRF_RT_REG_DWORD, NULL, &v, &cb) == ERROR_SUCCESS && v;
}

static int TrayIconSize(void)
{
    HWND tray;
    UINT dpi;
    int  s;
#ifdef WT_DUMP
    if (g_forceSize) return g_forceSize;
#endif
    tray = FindWindowW(L"Shell_TrayWnd", NULL);
    dpi  = tray ? GetDpiForWindow(tray) : 0;
    s    = dpi ? GetSystemMetricsForDpi(SM_CXSMICON, dpi) : GetSystemMetrics(SM_CXSMICON);
    if (s < 16) s = 16;
    if (s > MAX_ICON) s = MAX_ICON;
    return s;
}

/* The face is set a little narrower than its natural width (g_widthPct): at full width the
 * number is wide and low in a square icon, and narrowing it buys height. */
static void SetFont(int h)
{
    LOGFONTW lf;
    HFONT f, old;
    int pass;
    if (g_font && h == g_fontH) return;
    memset(&lf, 0, sizeof lf);
    lf.lfHeight = -h;
    lf.lfWeight = g_weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfOutPrecision = OUT_TT_ONLY_PRECIS;
    lf.lfQuality = ANTIALIASED_QUALITY;
    lstrcpynW(lf.lfFaceName, g_face, LF_FACESIZE);
    for (pass = 0; pass < 2; pass++) {
        f = CreateFontIndirectW(&lf);
        old = SelectObject(g_dc, f);
        if (g_font) DeleteObject(g_font); else g_oldFont = old;
        g_font = f;
        if (pass || g_widthPct >= 100) break;
        {   /* second pass: same font at a fraction of its natural average width */
            TEXTMETRICW tm;
            GetTextMetricsW(g_dc, &tm);
            lf.lfWidth = (tm.tmAveCharWidth * g_widthPct + 50) / 100;
            if (lf.lfWidth < 1) break;
        }
    }
    g_fontH = h;
    ClearGlyphCache();
}

/* Rasterise a glyph (hinted, 65-level grayscale) into g_glyph and find the part of it that
 * will actually be visible. GDI's reported box is not that: GGO_METRICS understates it and
 * the bitmap box includes edge columns too faint to show, so measuring the pixels is the
 * only way to place text exactly edge to edge. Returns the visible width. */
#define INK_MIN 8                /* coverage (of 64) below which a pixel is dropped */
/* Digit cache for the selected font. Rasterising goes through the font driver host process,
 * so each uncached call costs context switches; with the cache, redrawing the icon for a
 * new reading touches no font machinery at all. Cleared whenever the font changes. */
#define GLYPH_MAX 1024
static struct { BYTE ok; DWORD n; GLYPHMETRICS gm; BYTE bits[GLYPH_MAX]; } g_cache[10];

static void ClearGlyphCache(void) { int i; for (i = 0; i < 10; i++) g_cache[i].ok = 0; }

static int GlyphInk(WCHAR ch, GLYPHMETRICS *gm, int *c0, int *r0, int *rows)
{
    int slot = ch >= L'0' && ch <= L'9' ? ch - L'0' : -1;
    DWORD n;
    int W, H, pitch, r, c, cmin, cmax = -1, rmin, rmax = -1;
    if (slot >= 0 && g_cache[slot].ok) {
        n = g_cache[slot].n; *gm = g_cache[slot].gm;
        memcpy(g_glyph, g_cache[slot].bits, n);
    } else {
        n = GetGlyphOutlineW(g_dc, ch, GGO_GRAY8_BITMAP, gm, sizeof g_glyph, g_glyph, &kIdentity);
        if (slot >= 0 && n != GDI_ERROR && n <= GLYPH_MAX) {
            g_cache[slot].ok = 1; g_cache[slot].n = n; g_cache[slot].gm = *gm;
            memcpy(g_cache[slot].bits, g_glyph, n);
        }
    }
    W = (int)gm->gmBlackBoxX; H = (int)gm->gmBlackBoxY; pitch = (W + 3) & ~3;
    cmin = W; rmin = H;
    if (n == GDI_ERROR || !n) return 0;
    for (r = 0; r < H; r++)
        for (c = 0; c < W; c++)
            if (g_glyph[r * pitch + c] >= INK_MIN) {
                if (c < cmin) cmin = c;
                if (c > cmax) cmax = c;
                if (r < rmin) rmin = r;
                if (r > rmax) rmax = r;
            }
    if (cmax < 0) return 0;
    *c0 = cmin; *r0 = rmin; *rows = rmax - rmin + 1;
    return cmax - cmin + 1;
}

static int InkWidth(WCHAR ch)
{
    GLYPHMETRICS gm;
    int c0, r0, rows;
    if (ch == L'.') return L.t;
    return GlyphInk(ch, &gm, &c0, &r0, &rows);
}

static int MaxDigitWidth(void)
{
    int c, w, dW = 0;
    for (c = L'0'; c <= L'9'; c++)
        if ((w = InkWidth((WCHAR)c)) > dW) dW = w;
    return dW;
}

/* Spacing adjustments after a character. A 1 followed by something gets extra
 * room: text is set by ink, and a 1 is all stem on its right side, so with the normal gap
 * it crowds its neighbour ("11", "12"). */
static int After(const WCHAR *num, int i)
{
    if (num[i] == L'.' && num[i + 1] == L'4') return -1;    /* a 4 is open at its lower left: tuck it in */
    return num[i] == L'1' && num[i + 1] ? (L.cap + 4) / 8 : 0;
}

/* Select font height h and return the width of the text: digits `tabular` (each as wide as
 * the widest digit, so the size depends on the text's shape, not on which digits it holds)
 * or as actually inked. The sign and decimal point are drawn by hand at the face's stroke weight. */
static int Measure(const WCHAR *num, int sign, int h, BOOL tabular)
{
    GLYPHMETRICS gm;
    int i, w, dW, c0, r0, rows = 0;
    SetFont(h);
    L.cap = 0; L.asc = 0;
    if (GlyphInk(L'8', &gm, &c0, &r0, &rows)) { L.cap = rows; L.asc = gm.gmptGlyphOrigin.y - r0; }
    if (L.t < 1) L.t = 1;
    L.t = (L.cap * g_stem + 50) / 100;
    if (L.t < 1) L.t = 1;
    L.arm = (L.cap * G.armPct + 50) / 100; if (L.arm < 2) L.arm = 2;   /* < 2 px arms read as a blob */
    L.gap = (L.cap + 4) / 8; if (L.gap < 1) L.gap = 1;      /* spacing in proportion to the digits */
    L.signW = L.t + 2 * L.arm;
    dW = tabular ? MaxDigitWidth() : 0;
    w = sign ? L.signW + L.gap : 0;
    for (i = 0; num[i]; i++)
        w += (i ? L.gap : 0) + (tabular && num[i] >= L'0' && num[i] <= L'9' ? dW : InkWidth(num[i]) + After(num, i));
    return w;
}

/* Largest font at which the text fits the icon. Two widths of the face are tried: natural,
 * and narrowed to g_narrow %. Narrowing is used only when it makes the digits taller, so a
 * reading that is already as tall as allowed keeps the face's natural proportions. */
static void Fit(const WCHAR *num, int sign)
{
    int i, h = 0, pass, key = sign ? 1 : 0, maxCap = g_capLimit ? g_capLimit : g_size * G.maxCapPct / 100, capNat = 0, hNat = 0;
    BOOL tab = lstrlenW(num) < 3 || num[1] == L'.';   /* 100 W and up is rare and tight: fit its actual digits */
    for (i = 0; num[i]; i++) key = key * 4 + (num[i] == L'.' ? 1 : num[i] >= L'0' && num[i] <= L'9' ? 2 : 3);
    if (!tab) key = 0;                               /* ...and never reuse a cached size for it */
    if (key && key == g_fitKey) {
        if (g_widthPct != g_fitW) { g_widthPct = g_fitW; g_fontH = 0; }
        Measure(num, sign, g_fitH, tab);
        return;
    }
    for (pass = 0; pass < 2; pass++) {
        g_widthPct = pass ? g_narrow : 100; g_fontH = 0;
        for (h = g_size + g_size / 4; h > 6; h--)
            if (Measure(num, sign, h, tab) <= g_size && L.cap <= maxCap) break;
        if (h == 6) Measure(num, sign, h, tab);
        if (!pass) { capNat = L.cap; hNat = h; if (g_narrow >= 100) break; }
        else if (L.cap <= capNat) { g_widthPct = 100; g_fontH = 0; h = hNat; Measure(num, sign, h, tab); }
    }
    g_fitKey = key; g_fitH = h; g_fitW = g_widthPct;
}

static void ComputeLayout(void)
{
    /* 3 significant figures only where they stay legible; otherwise 2. */
    g_capLimit = 0;
    g_fitKey = 0;
    Fit(L"8.88", 1);
    L.sf = L.cap >= MIN_CAP_PX && L.cap * 100 >= g_size * MIN_CAP_3SF ? 3 : 2;
    /* Every reading is drawn at one height: the height the widest shape (digit, point, digit;
     * or with 3 figures, the four-character forms) can reach. Shorter text does not grow. */
    g_fitKey = 0;
    Fit(L.sf == 3 ? L"8.88" : L"8.8", 0);
    g_capLimit = L.cap;
    g_fitKey = 0;
}

static void FreeCanvas(void)
{
    if (!g_dc) return;
    if (g_font) { SelectObject(g_dc, g_oldFont); DeleteObject(g_font); g_font = NULL; }
    DeleteObject(g_bmp); DeleteObject(g_mask); DeleteDC(g_dc);
    g_dc = NULL;
}

/* Returns TRUE if the canvas was (re)built. */
static BOOL EnsureCanvas(void)
{
    BITMAPINFO bi;
    int s = TrayIconSize();
    if (g_dc && s == g_size) return FALSE;
    FreeCanvas();
    g_size = s;

    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = s;
    bi.bmiHeader.biHeight = -s;              /* top-down */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    g_dc   = CreateCompatibleDC(NULL);
    g_bmp  = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&g_bits, NULL, 0);
    g_mask = CreateBitmap(s, s, 1, 1, g_zeroMask);
    ComputeLayout();
    return TRUE;
}

/* ---------------------------------------------------------------- icon rendering */

static void FillA(int x, int y, int w, int h)
{
    int i, j;
    for (j = y; j < y + h; j++)
        for (i = x; i < x + w; i++)
            if (i >= 0 && j >= 0 && i < g_size && j < g_size) g_alpha[j * g_size + i] = 255;
}

/* Composite a glyph with its visible ink starting at column x. */
static void BlitGlyph(WCHAR ch, int x, int base)
{
    GLYPHMETRICS gm;
    int c0, r0, rows, w = GlyphInk(ch, &gm, &c0, &r0, &rows);
    int r, c, pitch = ((int)gm.gmBlackBoxX + 3) & ~3, top = base - gm.gmptGlyphOrigin.y;
    for (r = r0; r < r0 + rows && w; r++) {
        int py = top + r;
        if (py < 0 || py >= g_size) continue;
        for (c = c0; c < c0 + w; c++) {
            int px = x + c - c0, v = g_glyph[r * pitch + c];
            BYTE a;
            if (v < INK_MIN || px < 0 || px >= g_size) continue;
            a = v >= g_full ? 255 : (BYTE)((v - INK_MIN) * 255 / (g_full - INK_MIN));   /* steep edge ramp: crisp, solid strokes */
            if (a > g_alpha[py * g_size + px]) g_alpha[py * g_size + px] = a;
        }
    }
}

static int g_dotX, g_dotY, g_dotN;      /* decimal point square of the icon just drawn (N 0 = none) */

/* Text mask into g_alpha, in the largest font that fits. */
static void DrawText_(const WCHAR *num, int sign)
{
    int len = lstrlenW(num), i, x, top, base, total, gaps, units, spare, each = 0, rem = 0, k = 0;

    Fit(num, sign);
    total = Measure(num, sign, g_fitH, FALSE);
    gaps  = len - 1 + (sign ? 1 : 0);
    spare = g_size - total;
    /* Spacing is never stretched to reach the edges: a number narrower than the icon is centred. */
    (void)units; (void)gaps;
    x = spare > 0 ? spare / 2 : 0;
    top = (g_size - L.cap) / 2; base = top + L.asc;
#define GAP (L.gap + each + (k++ < rem ? 1 : 0))
    if (sign) {
        int y = top + (L.cap - L.t + 1) / 2;        /* optical centre of the digits */
        FillA(x, y, L.signW, L.t);
        if (sign > 0) FillA(x + L.arm, y - L.arm, L.t, L.signW);
        x += L.signW + GAP;
    }
    g_dotN = 0;
    for (i = 0; i < len; i++) {
        if (num[i] == L'.') { g_dotX = x; g_dotY = top + L.cap - L.t; g_dotN = L.t; FillA(x, g_dotY, L.t, L.t); }
        else BlitGlyph(num[i], x, base);
        x += InkWidth(num[i]) + After(num, i) + GAP;
    }
#undef GAP
}

/* sign: -1 minus, +1 plus, 0 none. */
static HICON RenderIcon(const WCHAR *num, int sign, COLORREF col)
{
    ICONINFO ii;
    int S = g_size, n = S * S, i;
    DWORD r = GetRValue(col), g = GetGValue(col), b = GetBValue(col);

    for (i = 0; i < n; i++) g_alpha[i] = 0;
    (void)sign;                 /* direction is shown by colour alone: green charging, off-white discharging */
    DrawText_(num, 0);

    /* One colour, so the icon is just the text's alpha mask. Icon colour bitmaps use straight
     * (non-premultiplied) alpha: premultiplying would darken soft edges a second time. */
    for (i = 0; i < n; i++) {
        DWORD a = g_alpha[i];
        g_bits[i] = a ? (a << 24) | (r << 16) | (g << 8) | b : 0;
    }
    /* The decimal point is only a couple of pixels, so it is drawn at full contrast (pure
     * white on a dark taskbar, a paler green when charging): brighter reads as bigger. */
    if (g_dotN) {
        DWORD e = g_light ? 0 : 255, x, y, dot;
        if (col == kTone[TONE_NEUTRAL][g_light ? 1 : 0]) r = g = b = e;
        else { r = (r + e) / 2; g = (g + e) / 2; b = (b + e) / 2; }
        dot = 0xFF000000 | (r << 16) | (g << 8) | b;
        for (y = g_dotY; y < (DWORD)(g_dotY + g_dotN) && y < (DWORD)S; y++)
            for (x = g_dotX; x < (DWORD)(g_dotX + g_dotN) && x < (DWORD)S; x++) g_bits[y * S + x] = dot;
    }

    ii.fIcon = TRUE; ii.xHotspot = ii.yHotspot = 0;
    ii.hbmMask = g_mask; ii.hbmColor = g_bmp;
    return CreateIconIndirect(&ii);
}

/* ---------------------------------------------------------------- tray */

static void AddIcon(void)
{
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = g_icon;
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

/* The battery driver itself, asked directly. Windows' own summary (SystemBatteryState) is a
 * cached copy that can sit unchanged for tens of seconds; the driver refreshes about once a
 * second, and one status query costs ~0.3 ms. Used when there is exactly one battery;
 * otherwise (none, several, or any failure) the caller falls back to the system summary. */
static BOOL OpenBattery(void)
{
    typedef DWORD (WINAPI *List_t)(const GUID *, const WCHAR *, WCHAR *, ULONG, ULONG);
    static const GUID kBattery = { 0x72631e54, 0x78a4, 0x11d0, { 0xbc, 0xf7, 0x00, 0xaa, 0x00, 0xb7, 0xb3, 0x2a } };
    WCHAR   paths[1024];
    HMODULE cm;
    List_t  list;
    DWORD   n, wait = 0;
    BOOL    one;

    /* cfgmgr32 is needed for this one lookup only, so it is not kept loaded. */
    cm = LoadLibraryExW(L"cfgmgr32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    list = cm ? (List_t)(void *)GetProcAddress(cm, "CM_Get_Device_Interface_ListW") : NULL;
    paths[0] = 0;
    one = list && list(&kBattery, NULL, paths, ARRAYSIZE(paths), 0) == 0 && paths[0]
          && !paths[lstrlenW(paths) + 1];
    if (cm) FreeLibrary(cm);
    if (!one) return FALSE;

    g_bat = CreateFileW(paths, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, 0, NULL);
    if (g_bat == INVALID_HANDLE_VALUE) return FALSE;
    if (!DeviceIoControl(g_bat, 0x294040 /* IOCTL_BATTERY_QUERY_TAG */, &wait, sizeof wait,
                         &g_batTag, sizeof g_batTag, &n, NULL) || !g_batTag) {
        CloseHandle(g_bat); g_bat = INVALID_HANDLE_VALUE;
        return FALSE;
    }
    return TRUE;
}

static BOOL QueryBattery(BATSTATE *bs)
{
    struct { ULONG Tag, Timeout, PowerState, Low, High; } in;
    struct { ULONG PowerState, Capacity, Voltage; LONG Rate; } st;
    DWORD n;
    int   attempt;

    for (attempt = 0; attempt < 2; attempt++) {
        if (g_bat == INVALID_HANDLE_VALUE) {
            if (g_batRetry > 0) { g_batRetry--; return FALSE; }
            if (!OpenBattery()) { g_batRetry = 60; return FALSE; }
        }
        memset(&in, 0, sizeof in);
        in.Tag = g_batTag;
        if (DeviceIoControl(g_bat, 0x29404c /* IOCTL_BATTERY_QUERY_STATUS */, &in, sizeof in,
                            &st, sizeof st, &n, NULL) && n >= sizeof st) {
            bs->BatteryPresent = TRUE;
            bs->AcOnLine    = (st.PowerState & 1) != 0;      /* BATTERY_POWER_ON_LINE */
            bs->Discharging = (st.PowerState & 2) != 0;
            bs->Charging    = (st.PowerState & 4) != 0;
            bs->Rate        = (DWORD)st.Rate;
            return TRUE;
        }
        CloseHandle(g_bat); g_bat = INVALID_HANDLE_VALUE;    /* battery swapped or gone: look again once */
    }
    return FALSE;
}

/* Current reading: icon text, sign, colour tone and the rate-only tooltip (3 sig figs). */
static void ReadPower(WCHAR *num, int *sign, int *tone, WCHAR *tip)
{
    BATSTATE bs;
    WCHAR w3[12];

    *sign = 0; *tone = TONE_NEUTRAL;
    memset(&bs, 0, sizeof bs);
    g_raw = 0; g_rawFlags = 0;
    if ((!QueryBattery(&bs) && (!g_npi || g_npi(SystemBatteryState, NULL, 0, &bs, sizeof bs) < 0)) || !bs.BatteryPresent) {
        lstrcpyW(num, L"AC");
        lstrcpyW(tip, L"No battery detected");
    } else if (bs.Rate == 0x80000000u) {
        lstrcpyW(num, L"\x2013");
        lstrcpyW(tip, L"Rate unavailable");
    } else {
        LONG  rate = (LONG)bs.Rate;
        DWORD mw;

        g_raw = bs.Rate;
        g_rawFlags = 1 | bs.AcOnLine << 1 | bs.Charging << 2 | bs.Discharging << 3;
        if (rate > 0 && bs.Discharging && !bs.Charging) rate = -rate;   /* firmware that reports unsigned */
        mw = rate < 0 ? (DWORD)-rate : (DWORD)rate;

        FormatWatts(mw, L.sf, num);
        FormatWatts(mw, 3, w3);
        if (lstrcmpW(num, L"0.00") == 0 || lstrcmpW(num, L"0.0") == 0) rate = 0;
        *sign = rate < 0 ? -1 : rate > 0 ? 1 : 0;

        if (rate < 0)          wsprintfW(tip, L"Discharging \x00B7 %s W", w3);
        else if (rate > 0)   { wsprintfW(tip, L"Charging \x00B7 %s W", w3); *tone = TONE_CHARGE; }
        else if (bs.AcOnLine)  lstrcpyW(tip, L"Plugged in \x00B7 not charging");
        else                   lstrcpyW(tip, L"On battery \x00B7 idle");
    }
}

/* tipNow: push the tooltip text even if the icon is unchanged (pointer is over the icon). */
static void Tick(BOOL force, BOOL tipNow)
{
    static DWORD lastRaw = 0xFFFFFFFF, lastFlags = 0xFFFFFFFF;
    WCHAR num[12], tip[64];
    int sign, tone;
    COLORREF col;
    UINT flags = 0;
    BOOL changed;

    ReadPower(num, &sign, &tone, tip);
    changed = g_raw != lastRaw || g_rawFlags != lastFlags;
    lastRaw = g_raw; lastFlags = g_rawFlags;
    if (!changed && !force && !tipNow) return;       /* the common wakeup: one syscall, done */

    lstrcpyW(g_status, tip);
    col = kTone[tone][g_light ? 1 : 0];

    if (force || col != g_shownColor || sign != g_shownSign || lstrcmpW(num, g_shown)) {
        HICON ic = RenderIcon(num, sign, col);
        if (ic) {
            HICON old = g_icon;
            g_icon = g_nid.hIcon = ic;
            lstrcpyW(g_shown, num);
            g_shownSign = sign;
            g_shownColor = col;
            flags |= NIF_ICON;
            if (old) DestroyIcon(old);
        }
    }
    /* The 3-figure tooltip changes on every refresh; sending each one would wake Explorer
     * for text nobody is reading. It rides along with icon updates and is otherwise
     * refreshed when the pointer arrives. */
    if ((flags || tipNow) && lstrcmpW(tip, g_nid.szTip)) {
        lstrcpynW(g_nid.szTip, tip, ARRAYSIZE(g_nid.szTip));
        flags |= NIF_TIP;
    }
    if (flags) {
        g_nid.uFlags = flags;
        if (!Shell_NotifyIconW(NIM_MODIFY, &g_nid)) {  /* tray not ready yet / icon lost */
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
            AddIcon();
        }
    }
}

static void SetTicking(BOOL on)
{
    if (on && !g_ticking) {
        g_ticking = TRUE;
        SetCoalescableTimer(g_hwnd, ID_TIMER, TICK_MS, NULL, TICK_SLACK);
        Tick(FALSE, FALSE);
    } else if (!on && g_ticking) {
        KillTimer(g_hwnd, ID_TIMER);
        g_ticking = FALSE;
    }
}

/* ---------------------------------------------------------------- autostart */

static BOOL IsAutostart(void)
{
    BYTE  b[12];
    DWORD cb = sizeof b;
    if (RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, APP_NAME, RRF_RT_REG_SZ, NULL, NULL, NULL) != ERROR_SUCCESS)
        return FALSE;
    /* Settings > Startup apps stores its own on/off switch here; odd first byte = disabled */
    if (RegGetValueW(HKEY_CURRENT_USER, APPROVED_KEY, APP_NAME, RRF_RT_REG_BINARY, NULL, b, &cb) == ERROR_SUCCESS
        && cb && (b[0] & 1))
        return FALSE;
    return TRUE;
}

static void SetAutostart(BOOL on)
{
    if (on) {
        WCHAR cmd[MAX_PATH + 3];
        DWORD n;
        cmd[0] = L'"';
        n = GetModuleFileNameW(NULL, cmd + 1, MAX_PATH);
        cmd[n + 1] = L'"'; cmd[n + 2] = 0;
        RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, APP_NAME, REG_SZ, cmd, (n + 3) * sizeof(WCHAR));
        RegDeleteKeyValueW(HKEY_CURRENT_USER, APPROVED_KEY, APP_NAME);
    } else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, APP_NAME);
    }
}

/* ---------------------------------------------------------------- menu */

/* Match the popup menu to the system (taskbar) theme. uxtheme ordinals 135/136 are the
 * SetPreferredAppMode/FlushMenuThemes exports used by Explorer, Notepad++ and others. */
static void ThemeMenus(void)
{
    typedef int  (WINAPI *SetMode_t)(int);
    typedef void (WINAPI *Flush_t)(void);
    HMODULE ux = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    SetMode_t setMode = ux ? (SetMode_t)(void *)GetProcAddress(ux, MAKEINTRESOURCEA(135)) : NULL;
    Flush_t   flush   = ux ? (Flush_t)(void *)GetProcAddress(ux, MAKEINTRESOURCEA(136)) : NULL;
    if (setMode) setMode(g_light ? 3 /* ForceLight */ : 2 /* ForceDark */);
    if (flush) flush();
}

static void ShowMenu(void)
{
    POINT pt;
    HMENU m = CreatePopupMenu();
    UINT cmd;
    BOOL autostart = IsAutostart();

    ThemeMenus();
    AppendMenuW(m, MF_STRING | MF_DISABLED, IDM_STATUS, g_status);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (autostart ? MF_CHECKED : 0), IDM_AUTO, L"Start with Windows");
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");
    GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);
    cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY | TPM_BOTTOMALIGN |
                              (GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN),
                           pt.x, pt.y, g_hwnd, NULL);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);

    if (cmd == IDM_AUTO) SetAutostart(!autostart);
    else if (cmd == IDM_EXIT) DestroyWindow(g_hwnd);
}

/* ---------------------------------------------------------------- window */

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_TIMER:
        Tick(FALSE, FALSE);
        return 0;

    case WM_TRAY:
        if (lp == WM_MOUSEMOVE) Tick(FALSE, TRUE);          /* pointer arrived: make the tooltip current */
        else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) { Tick(FALSE, TRUE); ShowMenu(); }
        return 0;

    case WM_POWERBROADCAST:
        if (wp == PBT_POWERSETTINGCHANGE) {
            POWERBROADCAST_SETTING *ps = (POWERBROADCAST_SETTING *)lp;
            if (IsEqualGUID(&ps->PowerSetting, &kDisplayState))
                SetTicking(*(DWORD *)ps->Data != 0);   /* 0 = off, 1 = on, 2 = dimmed */
            else if (IsEqualGUID(&ps->PowerSetting, &kAcDcSource))
                Tick(FALSE, FALSE);
        } else if (wp == PBT_APMRESUMEAUTOMATIC) {
            Tick(FALSE, FALSE);
        }
        return TRUE;

    case WM_SETTINGCHANGE:
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED: {
        BOOL was = g_light;
        ReadTheme();
        if (EnsureCanvas() || was != g_light) Tick(TRUE, FALSE);
        return 0;
    }

    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    if (msg == g_msgTaskbar && msg) {               /* Explorer restarted */
        EnsureCanvas();
        Tick(TRUE, FALSE);
        AddIcon();
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void UseEcoQoS(void)
{
    PROCESS_POWER_THROTTLING_STATE pt;
    memset(&pt, 0, sizeof pt);
    pt.Version     = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    pt.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    pt.StateMask   = pt.ControlMask;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt);
}

#ifdef WT_DUMP
/* Test build only: renders 24 px icons for each geometry candidate (rows) and sample
 * reading (columns) as raw premultiplied BGRA into wt_dump.raw, for compositing into a
 * real taskbar screenshot. Not part of release builds. */
/* "wtdump.exe live": render the icon for the battery reading right now, exactly as the running
 * app would (same size, theme, geometry), into wt_one.raw (straight BGRA) and the reading's
 * text into wt_one.txt. Used to verify the live tray against the mockup. */
static BOOL DumpOne(void)
{
    WCHAR num[12], tip[64];
    int sign, tone;
    DWORD wr;
    HANDLE f;
    const WCHAR *cmd = GetCommandLineW();
    int i, live = 0;
    for (i = 0; cmd[i]; i++) if (cmd[i] == L'l' && cmd[i + 1] == L'i' && cmd[i + 2] == L'v' && cmd[i + 3] == L'e') live = 1;
    if (!live) return FALSE;
    g_npi = (NtPowerInformation_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtPowerInformation");
    ReadTheme();
    g_forceSize = 0; g_size = 0; FreeCanvas(); EnsureCanvas();
    ReadPower(num, &sign, &tone, tip);
    DestroyIcon(RenderIcon(num, sign, kTone[tone][g_light ? 1 : 0]));
    f = CreateFileW(L"wt_one.raw", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    WriteFile(f, g_bits, g_size * g_size * 4, &wr, NULL);
    CloseHandle(f);
    f = CreateFileW(L"wt_one.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    WriteFile(f, tip, lstrlenW(tip) * 2, &wr, NULL);
    WriteFile(f, L"\n", 2, &wr, NULL);
    WriteFile(f, num, lstrlenW(num) * 2, &wr, NULL);
    CloseHandle(f);
    return TRUE;
}

static void Dump(void)
{
    if (DumpOne()) return;
    {
    static const DWORD mws[]   = { 9400, 12400, 13100, 6400, 27300, 105400, 8300, 8100 };
    static const int   signs[] = { -1, -1, 1, 1, -1, 1, -1, -1 };
    static const struct { const WCHAR *face; int weight, full, stem, width; } cand[] = {
        { FONT_FACE, FONT_WEIGHT, INK_FULL, STEM_PCT, WIDTH_PCT },   /* shipped */
        { FONT_FACE, FONT_WEIGHT, INK_FULL, STEM_PCT, 100 },
        { FONT_FACE, FONT_WEIGHT, INK_FULL, STEM_PCT, 88 },
    };
    enum { S = 24, NV = 8, NC = sizeof cand / sizeof cand[0] };
    static DWORD out[NC * S * NV * S];
    int ci, ti, y;
    DWORD wr;
    HANDLE f;
    for (ci = 0; ci < NC; ci++) {
        g_face = cand[ci].face; g_weight = cand[ci].weight; g_full = cand[ci].full; g_stem = cand[ci].stem; g_narrow = cand[ci].width;
        g_forceSize = S; g_light = 0;
        g_size = 0; FreeCanvas(); EnsureCanvas();
        for (ti = 0; ti < NV; ti++) {
            WCHAR num[12];
            FormatWatts(mws[ti], L.sf, num);
            DestroyIcon(RenderIcon(num, signs[ti], kTone[signs[ti] > 0 ? TONE_CHARGE : TONE_NEUTRAL][0]));
            for (y = 0; y < S; y++) memcpy(&out[(ci * S + y) * NV * S + ti * S], &g_bits[y * S], S * 4);
        }
    }
    f = CreateFileW(L"wt_dump.raw", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    WriteFile(f, out, sizeof out, &wr, NULL);
    CloseHandle(f);
    }
}
#endif

static int Main(void)
{
    WNDCLASSW wc;
    MSG m;
    HINSTANCE hi = GetModuleHandleW(NULL);

#ifdef WT_DUMP
    Dump();
    return 0;
#endif
    CreateMutexW(NULL, TRUE, L"Local\\WattTray.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;

    UseEcoQoS();
    g_npi = (NtPowerInformation_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtPowerInformation");

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hi;
    wc.lpszClassName = WND_CLASS;
    RegisterClassW(&wc);
    g_msgTaskbar = RegisterWindowMessageW(L"TaskbarCreated");
    /* Hidden top-level window (not message-only) so it receives broadcasts. */
    g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, WND_CLASS, APP_NAME, WS_POPUP, 0, 0, 0, 0, NULL, NULL, hi, NULL);
    if (!g_hwnd) return 1;

    ReadTheme();
    EnsureCanvas();
    Tick(TRUE, FALSE);          /* renders the first icon (NIM_MODIFY fails -> falls back to NIM_ADD) */

    RegisterPowerSettingNotification(g_hwnd, &kDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
    RegisterPowerSettingNotification(g_hwnd, &kAcDcSource, DEVICE_NOTIFY_WINDOW_HANDLE);
    SetTicking(TRUE);

    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);

    while (GetMessageW(&m, NULL, 0, 0) > 0)
        DispatchMessageW(&m);

    FreeCanvas();
    if (g_icon) DestroyIcon(g_icon);
    return 0;
}

void __stdcall wWinMainCRTStartup(void)
{
    ExitProcess(Main());
}
