#include "UsageMode.h"
#include <Arduino_GFX_Library.h>
#include "Gfx.h"
#include "UsageClient.h"
#include "Mascot.h"
#include "Clock.h"
#include "usage_font.h"
#include <new>

UsageMode g_usageMode;

// Claude-usage palette (Anthropic-inspired dark theme, RGB565 of the originals).
// Through gfxTint() like the shared palette, so the Display tab's colour
// correction reaches these too.
#define C_ACCENT  gfxTint(0xDBAA)   // terra-cotta 0xd97757
#define C_PANEL   gfxTint(0x18E3)   // card fill 0x1f1f1e
#define C_BARBG   gfxTint(0x2945)   // unfilled bar track 0x2a2a28
#define C_DIM     gfxTint(0xB574)   // secondary text 0xb0aea5

// Mascot diff state for the flicker-free full-screen idle animation.
static bool            s_mascotPrimed  = false;
static const uint16_t* s_mascotPalette = nullptr;
// The last frame's cells, for the cell-by-cell diff. Taken the first time the
// mascot is drawn and given back when the usage page is switched off, so an
// image with it compiled in but unused does not pay for it (#134). Without it
// every frame is a full redraw.
static uint8_t*        s_prevCells     = nullptr;

// Copy a mascot palette into a local RAM array using *byte* reads. pgm_read_byte
// is safe from both RAM and flash; a 16-bit load straight from flash (irom) faults
// on the ESP8266, so this never depends on where the palette actually lives.
// Tinted on the way out so the mascot's own palette follows the Display tab's
// colour correction like everything else.
static void loadPalette(const uint16_t* palette, uint16_t* out) {
  const uint8_t* p = (const uint8_t*)palette;
  for (int k = 0; k < MASCOT_PALETTE_SIZE; k++)
    out[k] = gfxTint((uint16_t)(pgm_read_byte(p + 2 * k) | (pgm_read_byte(p + 2 * k + 1) << 8)));
}

// Draw a 20x20 mascot frame at (x0,y0), cellPx per cell. Reads PROGMEM frame data.
static void blitMascot(Arduino_GFX* gfx, const uint8_t* cells, const uint16_t* palette,
                       int x0, int y0, int cellPx) {
  uint16_t pal[MASCOT_PALETTE_SIZE];
  loadPalette(palette, pal);
  for (int i = 0; i < MASCOT_GRID * MASCOT_GRID; i++) {
    uint8_t code = pgm_read_byte(&cells[i]);
    uint16_t color = (code < MASCOT_PALETTE_SIZE) ? pal[code] : 0;
    int gx = i % MASCOT_GRID, gy = i / MASCOT_GRID;
    gfx->fillRect(x0 + gx * cellPx, y0 + gy * cellPx, cellPx, cellPx, color);
  }
}

static void fmtReset(int mins, char* out, size_t n) {
  if (mins <= 0) { strlcpy(out, "0dk", n); return; }
  int d = mins / 1440, h = (mins % 1440) / 60, m = mins % 60;
  if (d > 0)      snprintf(out, n, "%dg %dsa", d, h);
  else if (h > 0) snprintf(out, n, "%dsa %02ddk", h, m);
  else            snprintf(out, n, "%ddk", m);
}

// Soft lime, coral from 50%, red from 75%: light enough to stand out on the dark
// card, matching the reference design.
static uint16_t barColor(float pct) {
  if (pct >= 75) return gfxTint(0xE249);   // 0xe5484d
  if (pct >= 50) return gfxTint(0xEBEB);   // 0xea7d5e
  return gfxTint(0xCF11);                  // 0xcde38a
}

// One usage card: big %, a 5h/7d label, a fill bar coloured by load, and the
// reset countdown. `top` is the card's top y; the card is 82px tall.
// Antialiased text from usage_font.h (UTF-8, so "ı" and "ş" work). Each glyph
// pixel is a 4-bit alpha blended between fg and a known flat bg, then sent one
// row at a time, so the only buffer is a 40-pixel row on the stack.
static uint32_t utf8Next(const char*& s) {
  uint8_t c = (uint8_t)*s++;
  if (c < 0x80 || !*s) return c;
  if ((c & 0xE0) == 0xC0) return ((c & 0x1F) << 6) | ((uint8_t)*s++ & 0x3F);
  return '?';   // the fonts hold nothing beyond U+07FF
}

static bool ufGlyph(const UFFont& f, uint32_t cp, UFGlyph& g) {
  for (uint8_t i = 0; i < f.count; i++) {
    memcpy_P(&g, &f.glyphs[i], sizeof g);
    if (g.cp == cp) return true;
  }
  return false;
}

static int ufWidth(const UFFont& f, const char* s) {
  int w = 0;
  UFGlyph g;
  while (*s) if (ufGlyph(f, utf8Next(s), g)) w += g.adv;
  return w;
}

static uint16_t blend565(uint16_t fg, uint16_t bg, uint8_t a /*0..15*/) {
  auto ch = [&](int sh, int mask) {
    int f = (fg >> sh) & mask, b = (bg >> sh) & mask;
    return (uint16_t)(((b + (f - b) * a / 15) & mask) << sh);
  };
  return ch(11, 0x1F) | ch(5, 0x3F) | ch(0, 0x1F);
}

// Draws one glyph by codepoint; returns its advance (0 if the font lacks it).
static int ufDrawCp(Arduino_GFX* gfx, const UFFont& f, int x, int baseline,
                    uint32_t cp, const uint16_t* lut) {
  UFGlyph g;
  if (!ufGlyph(f, cp, g)) return 0;
  uint16_t row[40];
  for (int yy = 0; yy < g.h; yy++) {
    for (int xx = 0; xx < g.w; xx++) {
      int i = yy * g.w + xx;
      uint8_t b = pgm_read_byte(&f.bits[g.off + i / 2]);
      row[xx] = lut[(i & 1) ? (b & 0x0F) : (b >> 4)];
    }
    gfx->draw16bitRGBBitmap(x + g.xo, baseline + g.yo + yy, row, g.w, 1);
  }
  return g.adv;
}

static void ufLut(uint16_t* lut, uint16_t fg, uint16_t bg) {
  for (uint8_t a = 0; a < 16; a++) lut[a] = blend565(fg, bg, a);
}

static void ufDraw(Arduino_GFX* gfx, const UFFont& f, int x, int baseline,
                   const char* s, uint16_t fg, uint16_t bg) {
  uint16_t lut[16];
  ufLut(lut, fg, bg);
  while (*s) x += ufDrawCp(gfx, f, x, baseline, utf8Next(s), lut);
}

#define C_CARD   gfxTint(0x0000)   // card fill: black, cards are set apart by content alone
#define C_TRACK  gfxTint(0x49EA)   // bar track and label pill 0x4a3f50
#define C_PILLTX gfxTint(0xF79E)   // pill text 0xf4f0f6
#define C_SOFT   gfxTint(0xE71C)   // reset line 0xe2e0e4

// One usage card: big percent left, label pill right, thick bar, reset line.
static void drawMeter(Arduino_GFX* gfx, int top, const char* label,
                      float pct, int resetMins) {
  const int x = 8, w = 224, h = 82;
  pct = constrain(pct, 0.0f, 100.0f);
  gfx->fillRoundRect(x, top, w, h, 12, C_CARD);

  char pc[8];
  snprintf(pc, sizeof(pc), "%d%%", (int)lroundf(pct));
  ufDraw(gfx, UF_BIG, x + 12, top + 32, pc, C_WHITE, C_CARD);

  const int pw = ufWidth(UF_SMALL, label) + 20, ph = 24;
  const int px = x + w - 10 - pw, py = top + 9;
  gfx->fillRoundRect(px, py, pw, ph, ph / 2, C_TRACK);
  ufDraw(gfx, UF_SMALL, px + 10, py + 17, label, C_PILLTX, C_TRACK);

  const int bx = x + 12, by = top + 42, bw = w - 24, bh = 16;
  gfx->fillRoundRect(bx, by, bw, bh, bh / 2, C_TRACK);
  int fw = (int)(bw * pct / 100.0f);
  if (fw >= bh)     gfx->fillRoundRect(bx, by, fw, bh, bh / 2, barColor(pct));
  else if (fw > 0)  gfx->fillRect(bx, by, fw, bh, barColor(pct));

  // Label left, countdown right-aligned to the bar's end, on one baseline.
  char rs[16];
  fmtReset(resetMins, rs, sizeof(rs));
  ufDraw(gfx, UF_SMALL, bx, top + 74, "Sıfırlanma", C_SOFT, C_CARD);
  ufDraw(gfx, UF_SMALL, bx + bw - ufWidth(UF_SMALL, rs), top + 74, rs, C_SOFT, C_CARD);
}

// The 7-day window length in minutes, for the even-pace marker.
#define WEEK_MIN 10080

// Single-card layout for plans without a 5-hour limit: one tall card holding
// the 7-day figure. The percentage gets the extra room, the bar is thicker and
// carries an even-pace marker (where usage would be if spread evenly over the
// week), and a pace line under the countdown says whether you are ahead of it.
// The card spans y=52..232 and repaints its whole area, like drawMeter().
static void drawWeekly(Arduino_GFX* gfx, float pct, int resetMins) {
  const int x = 8, top = 48, w = 224, h = 164;   // ends above the activity row
  gfx->fillRoundRect(x, top, w, h, 10, C_PANEL);
  pct = constrain(pct, 0.0f, 100.0f);

  gfx->setTextSize(2);
  gfx->setTextColor(C_DIM);
  gfx->setCursor(x + 14, top + 14);
  gfx->print("HAFTALIK");

  char pc[8];
  snprintf(pc, sizeof(pc), "%d%%", (int)lroundf(pct));
  uint8_t sz = gfxFitSize(pc, w - 28, 6);
  gfxDrawCentered(pc, top + 44, sz, C_WHITE);

  const int bx = x + 14, by = top + 100, bw = w - 28, bh = 18;
  gfx->fillRoundRect(bx, by, bw, bh, bh / 2, C_BARBG);
  int fw = (int)(bw * pct / 100.0f);
  if (fw >= bh)     gfx->fillRoundRect(bx, by, fw, bh, bh / 2, barColor(pct));
  else if (fw > 0)  gfx->fillRect(bx, by, fw, bh, barColor(pct));

  // Even pace: the share of the week already elapsed. Only meaningful while the
  // countdown is inside one week.
  bool havePace = resetMins > 0 && resetMins <= WEEK_MIN;
  float pace = havePace ? 100.0f * (WEEK_MIN - resetMins) / WEEK_MIN : 0;
  if (havePace) {
    int px = bx + (int)(bw * pace / 100.0f);
    px = constrain(px, bx + 1, bx + bw - 3);
    gfx->fillRect(px, by - 5, 2, bh + 10, C_WHITE);
  }

  char rs[16], line[28];
  fmtReset(resetMins, rs, sizeof(rs));
  snprintf(line, sizeof(line), "Sifirlanma %s", rs);
  gfxDrawCentered(line, top + 126, 2, C_DIM);

  if (havePace) {
    snprintf(line, sizeof(line), "Esit tempo %d%%", (int)lroundf(pace));
    // Amber once usage runs 5 points or more ahead of an even burn.
    gfxDrawCentered(line, top + 146, 2, pct >= pace + 5 ? C_ACCENT : C_DIM);
  }
}

// A status that is not calm turns the header clock accent-coloured (it used to be
// a dot at x=228, which the clock now covers).
static bool    s_flagShown  = false;
static int32_t s_clockShown = -1;   // h*3600+m*60+s last drawn, -1 = repaint

// `fullRepaint` clears the static layout only on a real transition — cards and
// the flag dot always repaint their own area, so routine updates skip it.
static void drawUsage(const UsageData& u, bool fullRepaint, bool hide5h) {
  Arduino_GFX* gfx = gfxDev();
  if (!gfx) return;

  if (fullRepaint) {
    s_mascotPrimed = false;   // force a full redraw next time the idle animation shows
    gfx->fillScreen(C_BLACK);

    // Header logo: service() animates it from here on.
    blitMascot(gfx, mascotIdleCells(), mascotIdlePalette(), 6, 4, 2);
    s_flagShown = false;
  }

  if (!u.valid) {
    if (fullRepaint) gfxDrawCentered(u.error ? "daemon error" : "waiting...", 120, 2, C_DIM);
    return;
  }

  // A status that is not calm gets a small accent flag; erasing with black is
  // safe here since nothing else ever draws at x=228. The daemon has shipped two
  // status vocabularies: the old rate-limit headers said "allowed" /
  // "allowed_warning" / "rejected", the usage endpoint says "normal" / "warning"
  // / "rejected". Both calm values clear the flag. Compare exactly, because the
  // old 7-char prefix match on "allowed" also swallowed "allowed_warning".
  bool showFlag = u.status[0]
               && strcmp(u.status, "allowed") != 0
               && strcmp(u.status, "normal")  != 0;
  if (showFlag != s_flagShown) {
    s_flagShown  = showFlag;
    s_clockShown = -1;   // drawClock repaints in the new colour
  }

  // Plans without a 5-hour limit can hide that card; the 7-day figure then gets
  // its own full-height layout.
  if (hide5h) {
    drawWeekly(gfx, u.weeklyPct, u.weeklyResetMin);
  } else {
    drawMeter(gfx, 46,  "5 Saat", u.sessionPct, u.sessionResetMin);
    drawMeter(gfx, 131, "Haftalık", u.weeklyPct,  u.weeklyResetMin);
  }
}

// Header clock, right-aligned on the mascot's row: "HH:MM:" at size 3 (108 px)
// plus "SS" at size 2 (24 px) aligned to the top of the big digits, x=104..235.
// Repaints once a second; opaque text over the old digits, so only this strip is redrawn.
// "--:--" until SNTP has synced.
static void drawClock(bool force) {
  Arduino_GFX* gfx = gfxDev();
  if (!gfx) return;
  struct tm t;
  bool ok = clockNow(t);
  int32_t key = ok ? t.tm_hour * 3600L + t.tm_min * 60 + t.tm_sec : 86400L;
  if (!force && key == s_clockShown) return;
  s_clockShown = key;
  char hm[7], ss[3];
  if (ok) {
    snprintf(hm, sizeof hm, "%02d:%02d:", t.tm_hour, t.tm_min);
    snprintf(ss, sizeof ss, "%02d", t.tm_sec);
  } else {
    strcpy(hm, "--:--:");
    strcpy(ss, "--");
  }
  uint16_t c = !ok ? C_DIM : s_flagShown ? C_ACCENT : C_WHITE;
  gfx->setTextColor(c, C_BLACK);
  gfx->setTextSize(3);
  gfx->setCursor(104, 12);
  gfx->print(hm);
  gfx->setTextSize(2);
  gfx->setCursor(212, 12);   // same top as the size-3 digits
  gfx->print(ss);
}

// Prompt activity line along the bottom (below the cards, y=214..239), centred, in the
// style of Claude Code's own status: a spinning star and "Çalışıyor..." while a
// prompt runs, a still star and DONE once it finished, blank when idle. The star
// frames are glyphs U+0700.. in UF_SMALL (see tools/make_usage_font.py).
#define ACT_Y        214
#define ACT_H        26
#define ACT_BASE     230
#define SPIN_GAP     6     // star to text
#define SPIN_CP      0x0700
#define SPIN_FRAMES  6
#define SPIN_MS      120

static UsageActivity s_actShown = ACT_IDLE;
static int8_t        s_spinStep = -1;   // ping-pong index, -1 = not drawn yet
static int16_t       s_spinX    = 0;    // star x; the star + text pair is centred
static uint32_t      s_spinNextMs = 0;

static void drawSpinFrame(Arduino_GFX* gfx, int frame) {
  uint16_t lut[16];
  ufLut(lut, C_ACCENT, C_BLACK);
  gfx->fillRect(s_spinX, ACT_BASE - 13, 16, 16, C_BLACK);
  ufDrawCp(gfx, UF_SMALL, s_spinX, ACT_BASE, SPIN_CP + frame, lut);
}

// `force` repaints after a full-screen clear; otherwise only a state change or
// the next spinner frame draws anything.
static void drawActivity(bool force) {
  Arduino_GFX* gfx = gfxDev();
  if (!gfx) return;
  UsageActivity a = usageActivity();
  if (force || a != s_actShown) {
    gfx->fillRect(0, ACT_Y, TFT_WIDTH, ACT_H, C_BLACK);
    s_actShown = a;
    s_spinStep = -1;
    const char* text = a == ACT_DONE ? "DONE" : a == ACT_RUNNING ? "Çalışıyor..." : nullptr;
    if (text) {
      s_spinX = (TFT_WIDTH - (16 + SPIN_GAP + ufWidth(UF_SMALL, text))) / 2;
      ufDraw(gfx, UF_SMALL, s_spinX + 16 + SPIN_GAP, ACT_BASE, text, C_ACCENT, C_BLACK);
      if (a == ACT_DONE) drawSpinFrame(gfx, SPIN_FRAMES - 1);
    }
  }
  if (a != ACT_RUNNING) return;

  uint32_t now = millis();
  if (s_spinStep >= 0 && (int32_t)(now - s_spinNextMs) < 0) return;
  s_spinNextMs = now + SPIN_MS;
  // 0,1,..,5,4,..,1: grows into the full star and shrinks back, like Claude Code.
  s_spinStep = (int8_t)((s_spinStep + 1) % (2 * SPIN_FRAMES - 2));
  int frame = s_spinStep < SPIN_FRAMES ? s_spinStep : 2 * SPIN_FRAMES - 2 - s_spinStep;
  drawSpinFrame(gfx, frame);
}

// The DONE notice: the panel fades up to a muted accent with a big DONE, holds,
// and fades back out (FADE_MS in total, 16 levels). Each level paints the four
// strips around the word plus the word with an opaque background, so the text
// never blinks out between levels.
#define FADE_IN_MS   500
#define FADE_HOLD_MS 800
#define FADE_MS      (FADE_IN_MS * 2 + FADE_HOLD_MS)

static int fadeLevel(uint32_t t) {   // 0..15
  if (t < FADE_IN_MS) return (int)(t * 15 / FADE_IN_MS);
  if (t < FADE_IN_MS + FADE_HOLD_MS) return 15;
  if (t >= FADE_MS) return 0;
  return (int)((FADE_MS - t) * 15 / FADE_IN_MS);
}

static void drawFlashFrame(int level) {
  Arduino_GFX* gfx = gfxDev();
  if (!gfx) return;
  uint16_t peak = blend565(C_ACCENT, C_BLACK, 11);   // ~70% accent: softer than full
  uint16_t bg = blend565(peak, C_BLACK, level);
  const int tw = gfxTextW("DONE", 6), th = 8 * 6;
  const int tx = (TFT_WIDTH - tw) / 2, ty = 98;
  gfx->fillRect(0, 0, TFT_WIDTH, ty, bg);
  gfx->fillRect(0, ty + th, TFT_WIDTH, TFT_HEIGHT - ty - th, bg);
  gfx->fillRect(0, ty, tx, th, bg);
  gfx->fillRect(tx + tw, ty, TFT_WIDTH - tx - tw, th, bg);
  gfx->setTextSize(6);
  gfx->setTextColor(C_BLACK, bg);
  gfx->setCursor(tx, ty);
  gfx->print("DONE");
}

// Idle animation: full-screen mascot, diffed cell-by-cell for a flicker-free draw.
static void drawMascot(const uint8_t* cells, const uint16_t* palette, bool restart) {
  Arduino_GFX* gfx = gfxDev();
  if (!gfx || !cells || !palette) return;
  uint16_t pal[MASCOT_PALETTE_SIZE];
  loadPalette(palette, pal);
  const int CP = TFT_WIDTH / MASCOT_GRID;                 // 240 / 20 = 12
  const int x0 = (TFT_WIDTH  - MASCOT_GRID * CP) / 2;
  const int y0 = (TFT_HEIGHT - MASCOT_GRID * CP) / 2;

  // Full redraw on (re)entry or whenever the palette changes (animation switch);
  // otherwise only repaint the cells that changed since the last frame.
  if (!s_prevCells) {
    s_prevCells = new (std::nothrow) uint8_t[MASCOT_GRID * MASCOT_GRID];
    s_mascotPrimed = false;
  }
  bool full = restart || !s_mascotPrimed || palette != s_mascotPalette || !s_prevCells;
  if (full) gfx->fillScreen(C_BLACK);

  for (int i = 0; i < MASCOT_GRID * MASCOT_GRID; i++) {
    uint8_t code = pgm_read_byte(&cells[i]);
    if (!full && code == s_prevCells[i]) continue;
    if (s_prevCells) s_prevCells[i] = code;
    uint16_t color = (code < MASCOT_PALETTE_SIZE) ? pal[code] : 0;
    int gx = i % MASCOT_GRID, gy = i / MASCOT_GRID;
    gfx->fillRect(x0 + gx * CP, y0 + gy * CP, CP, CP, color);
  }
  s_mascotPrimed  = s_prevCells != nullptr;
  s_mascotPalette = palette;
}

// The daemon re-POSTs on a fixed timer even when nothing changed, and
// drawUsage() does a full fillScreen — without this check every push flashes.
bool UsageMode::contentChanged(const UsageData& u) const {
  if (!contentPrimed_) return true;
  return u.valid != lastValid_
      || u.error != lastError_
      || u.sessionPct != lastSessionPct_
      || u.weeklyPct != lastWeeklyPct_
      || u.sessionResetMin != lastSessionResetMin_
      || u.weeklyResetMin != lastWeeklyResetMin_
      || strncmp(u.status, lastStatus_, sizeof(lastStatus_)) != 0;
}

void UsageMode::rememberContent(const UsageData& u) {
  contentPrimed_ = true;
  lastValid_ = u.valid;
  lastError_ = u.error;
  lastSessionPct_ = u.sessionPct;
  lastWeeklyPct_ = u.weeklyPct;
  lastSessionResetMin_ = u.sessionResetMin;
  lastWeeklyResetMin_ = u.weeklyResetMin;
  strlcpy(lastStatus_, u.status, sizeof(lastStatus_));
}

// ---- DisplayMode ----------------------------------------------------------
void UsageMode::begin(const Settings& s) {
  usageInit(s);
  mascotInit();
  usageSampled_ = 0;
  usageRenderedOk_ = 0xFFFFFFFF;
  showingMascot_ = false;
  needRender_ = true;
  contentPrimed_ = false;
  layoutPrimed_ = false;
  lastAct_ = usageActivity();   // a DONE from before entering the mode does not flash
  flashing_ = false;
}

void UsageMode::invalidate(const Settings& s) {
  // Switched off (neither the mode nor ticked in the carousel): give the
  // mascot's diff buffer back. It is taken again when the mascot next shows.
  if (!(s.mode == MODE_USAGE || (s.mode == MODE_CAROUSEL && s.carouselUsage))) {
    delete[] s_prevCells;
    s_prevCells = nullptr;
    s_mascotPrimed = false;
  }
  needRender_ = true;
  showingMascot_ = false;
  usageRenderedOk_ = 0xFFFFFFFF;
  contentPrimed_ = false;
  layoutPrimed_ = false;
  usageInit(s);
  usageForceRefresh();
}

// Fades a DONE notice in and out when a prompt finishes, so it is noticed.
// Non-blocking: one level per call, then the normal screen is repainted with the
// DONE line. Returns true while the notice owns the panel.
bool UsageMode::serviceFlash() {
  uint8_t act = usageActivity();
  if (act == ACT_DONE && lastAct_ != ACT_DONE) {
    flashing_ = true;
    flashStartMs_ = millis();
    flashPhase_ = -1;
  }
  lastAct_ = act;
  if (!flashing_) return false;

  uint32_t t = millis() - flashStartMs_;
  if (t >= FADE_MS) {
    flashing_ = false;
    // Same as wake(): bring the whole layout back, the badge with it.
    needRender_ = true;
    layoutPrimed_ = false;
    showingMascot_ = false;
    return false;
  }
  int level = fadeLevel(t);
  if (level != flashPhase_) {
    flashPhase_ = (int8_t)level;   // last fade level drawn
    drawFlashFrame(level);
  }
  return true;
}

void UsageMode::service(const Settings& s) {
  if (serviceFlash()) return;

  // Pull mode: poll the daemon when a Usage URL is set. Push mode: leave it blank
  // and the daemon POSTs to /api/usage (for networks where the device can't reach
  // the PC). Either way usageGet() drives the render below.
  if (s.usage.usageUrl.length() >= 8) usageService(s);

  const UsageData& u = usageGet();

  // Feed the burn-rate tracker once per fresh reading (drives the mascot's mood).
  if (u.valid && u.lastOkMs != usageSampled_) {
    usageSampled_ = u.lastOkMs;
    // With the 5h card hidden the session window may no longer exist, so the
    // mood follows the 7-day figure instead.
    mascotSample(s.usage.hide5h ? u.weeklyPct : u.sessionPct);
  }

  // Considered stale after ~2 missed polls (plus a grace) — then show the animation.
  uint32_t staleMs = (uint32_t)s.usage.pollSec * 1000UL * 2UL + USAGE_STALE_GRACE_MS;

  if (usageFresh(staleMs)) {
    bool fullRepaint = !layoutPrimed_;
    if (showingMascot_) { showingMascot_ = false; needRender_ = true; fullRepaint = true; }
    if (u.lastOkMs != usageRenderedOk_) {
      usageRenderedOk_ = u.lastOkMs;
      if (contentChanged(u)) {
        if (u.valid != lastValid_) fullRepaint = true;   // layout itself changes shape
        rememberContent(u);
        needRender_ = true;
      }
    }
    bool cleared = false;
    if (needRender_) {
      drawUsage(u, fullRepaint, s.usage.hide5h);
      cleared = fullRepaint;
      layoutPrimed_ = true;
      needRender_ = false;
    }
    // Stats screen only: the idle mascot covers the whole panel, and while a
    // prompt runs the daemon is up anyway, so the stats are what is showing.
    drawActivity(cleared);
    drawClock(cleared);
    // Header logo plays the same mood animation as the full-screen mascot: same
    // PROGMEM frames at 2 px per cell, overwriting in place (no clear, no buffer).
    if (mascotTick() || cleared) {
      if (Arduino_GFX* gfx = gfxDev()) blitMascot(gfx, mascotCells(), mascotPalette(), 6, 4, 2);
    }
  } else {
    if (!showingMascot_) {
      showingMascot_ = true;
      usageRenderedOk_ = 0xFFFFFFFF;
      mascotReset();
      drawMascot(mascotCells(), mascotPalette(), /*restart=*/true);
    } else if (mascotTick()) {
      drawMascot(mascotCells(), mascotPalette(), /*restart=*/false);
    }
  }
}
