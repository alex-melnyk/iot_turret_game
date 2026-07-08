/*
 * mdisplay — full-screen framebuffer PLASMA demo for a GMT020-02
 * (2.0" ST7789V, 240x320) SPI display on an Arduino Nano ESP32 (ESP32-S3).
 *
 * Every pixel of a 320x240 RGB565 framebuffer is computed each frame from a
 * classic sum-of-sines plasma, then the whole buffer is pushed to the panel in
 * ONE bulk SPI transfer (setAddrWindow + writePixels). This avoids the huge
 * per-pixel address-window overhead of drawPixel() and is what makes smooth
 * full-screen animation possible.
 *
 * Speed tricks:
 *   - 256-entry sine lookup table (no sinf() in the hot loop)
 *   - the plasma is built from 3 separable terms (per-column, per-row,
 *     per-diagonal) recomputed once per frame, so the inner per-pixel loop is
 *     just three array reads + an add + a palette lookup.
 *   - a 256-color precomputed rainbow palette (RGB565).
 *
 * ---- Wiring (display pin -> Nano ESP32 pin) --------------------------------
 *   GND -> GND      VCC -> 3V3     SCL -> D13 (SCK)   SDA -> D11 (MOSI)
 *   RST -> D8       DC  -> D9      CS  -> D10
 * ---------------------------------------------------------------------------
 */

#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <SPI.h>

// ---- Pins -----------------------------------------------------------------
#define TFT_CS   D10
#define TFT_DC   D9
#define TFT_RST  D8

// Panel is 240x320 native; we run landscape (320x240).
#define PANEL_W   240
#define PANEL_H   320
#define SCREEN_W  320
#define SCREEN_H  240

Adafruit_ST7789 tft = Adafruit_ST7789(TFT_CS, TFT_DC, TFT_RST);

// ---- Framebuffer + lookup tables (static -> lands in DRAM) ----------------
static uint16_t fb[SCREEN_W * SCREEN_H];        // 320*240*2 = 150 KB
static uint8_t  sinTab[256];                     // sine, scaled to 0..84
static uint16_t palette[256];                    // rainbow, RGB565
static uint8_t  colTerm[SCREEN_W];               // per-column contribution
static uint8_t  rowTerm[SCREEN_H];               // per-row contribution
static uint8_t  diagTab[SCREEN_W + SCREEN_H];    // per-diagonal (x+y) contribution

// Phase accumulators (wrap at 256) drive the motion; different rates = organic swirl.
uint8_t t1 = 0, t2 = 0, t3 = 0;

// FPS
uint32_t frameCount = 0, lastFpsMs = 0;
int fps = 0;

void setup() {
  Serial.begin(115200);

  tft.init(PANEL_W, PANEL_H);
  tft.setSPISpeed(80000000);      // 80 MHz
  tft.setRotation(1);             // landscape 320x240
  tft.invertDisplay(true);        // ST7789 IPS panels need inversion ON

  // Sine table scaled so 3 summed terms stay within 0..252 (palette index).
  for (int i = 0; i < 256; i++) {
    sinTab[i] = (uint8_t)((sinf(i * 2.0f * PI / 256.0f) * 0.5f + 0.5f) * 84.0f);

    // Fire palette: black -> deep red -> orange -> yellow -> white.
    // Ramp is split into three bands across the 0..255 index.
    uint8_t r, g, b;
    if (i < 96) {                    // black -> red
      r = (uint8_t)(i * 31 / 95);
      g = 0;
      b = 0;
    } else if (i < 192) {            // red -> yellow (add green)
      r = 31;
      g = (uint8_t)((i - 96) * 63 / 95);
      b = 0;
    } else {                         // yellow -> white (add blue)
      r = 31;
      g = 63;
      b = (uint8_t)((i - 192) * 31 / 63);
    }
    palette[i] = (uint16_t)((r << 11) | (g << 5) | b);
  }

  tft.fillScreen(ST77XX_BLACK);
  lastFpsMs = millis();
}

void loop() {
  // --- Recompute the 3 separable terms once per frame ---
  for (int x = 0; x < SCREEN_W; x++)              colTerm[x] = sinTab[(x * 2 + t1) & 0xFF];
  for (int y = 0; y < SCREEN_H; y++)              rowTerm[y] = sinTab[(y * 2 + t2) & 0xFF];
  for (int s = 0; s < SCREEN_W + SCREEN_H; s++)   diagTab[s] = sinTab[(s + t3) & 0xFF];

  // --- Fill the framebuffer: index = col + row + diagonal, into the palette ---
  uint16_t *p = fb;
  for (int y = 0; y < SCREEN_H; y++) {
    uint8_t rt = rowTerm[y];
    uint8_t *drow = &diagTab[y];      // drow[x] == diagTab[x + y]
    for (int x = 0; x < SCREEN_W; x++) {
      *p++ = palette[colTerm[x] + rt + drow[x]];
    }
  }

  // --- Blast the whole framebuffer in one SPI transaction ---
  tft.startWrite();
  tft.setAddrWindow(0, 0, SCREEN_W, SCREEN_H);
  tft.writePixels(fb, (uint32_t)SCREEN_W * SCREEN_H);
  tft.endWrite();

  // Advance the animation (uint8_t wraps at 256).
  t1 += 2;
  t2 += 1;
  t3 += 3;

  // --- FPS: measured once per second, drawn every frame over the plasma ---
  frameCount++;
  uint32_t now = millis();
  if (now - lastFpsMs >= 1000) {
    fps = frameCount;
    frameCount = 0;
    lastFpsMs = now;
    Serial.printf("plasma %d fps\n", fps);
  }
  tft.setCursor(2, 2);
  tft.setTextColor(ST77XX_WHITE, ST77XX_BLACK);   // opaque -> overwrites cleanly
  tft.setTextSize(1);
  tft.print(fps);
  tft.print(" fps ");
}
