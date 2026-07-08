/*
 * turret — Phase 1: "the turret comes alive"
 *
 * Laser pan-tilt turret on an Arduino Nano ESP32 (ESP32-S3) with a GMT020-02
 * ST7789 display (240x320). Joystick drives pan/tilt (velocity control), the
 * joystick button toggles the laser, and the display shows a live HUD with a
 * crosshair that reflects where the turret is aimed.
 *
 * This phase just proves the hardware: servos move smoothly, travel is limited
 * so the turret can't sweep up toward faces, the laser switches, and the HUD
 * tracks aim. Phase 2 adds the shooting-gallery game on top.
 *
 * ---- Wiring --------------------------------------------------------------
 *  Display (ST7789):  SCL->D13  SDA->D11  RST->D8  DC->D9  CS->D10  VCC->3V3  GND->GND
 *  Joystick:          VRx->A0   VRy->A1   SW->D2   +5V->3V3   GND->GND
 *  Pan servo signal:  D3        Tilt servo signal: D4    (servo V+ = DPS-150 5V)
 *  Laser switch:      D5 -> 1k -> base of 2SC945 (NPN low-side, HIGH = laser ON)
 *  ALL grounds common: Nano GND <-> DPS-150 (-) <-> servo/laser (-)
 * --------------------------------------------------------------------------
 *
 * !! LASER SAFETY: Class IIIa. Never aim at eyes/people/pets/mirrors. Matte
 *    wall or floor only. TILT limits below keep it aimed down — adjust to your
 *    mounting so the beam can never rise toward head height.
 */

// Servos use the ESP32 core's native LEDC PWM (NOT the ESP32Servo library,
// which hangs on this board). Set to 0 to bring up without servos.
#define ENABLE_SERVOS 1

// Diagnostic: sweep both servos back and forth, ignoring the joystick, so we
// can confirm power + signal reach the servos (watch the DPS ammeter jump).
// Set back to 0 for normal joystick control.
#define SERVO_SELFTEST 0

#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <SPI.h>
#include <Preferences.h>

// ---- Pins -----------------------------------------------------------------
#define TFT_CS   D10
#define TFT_DC   D9
#define TFT_RST  D8

#define PIN_VRX  A0
#define PIN_VRY  A1
#define PIN_SW   D2
#define PIN_PAN  D3
#define PIN_TILT D4
#define PIN_LASER D5

// ---- Display --------------------------------------------------------------
#define PANEL_W  240
#define PANEL_H  320
#define SCREEN_W 320   // landscape
#define SCREEN_H 240
Adafruit_ST7789 tft = Adafruit_ST7789(TFT_CS, TFT_DC, TFT_RST);

// ---- Futuristic HUD palette (RGB565) --------------------------------------
#define C_CYAN  0x07FF
#define C_PINK  0xF81F
#define C_AMBER 0xFD20
#define C_LIME  0x07E0
#define C_DIM   0x2124   // dim grey-blue chrome

// Declared here (before any function) so Arduino's auto-prototypes can see it.
// px/py = last-drawn integer position (for erasing); vx/vy = velocity (Duck Hunt).
struct Target { float x, y, vx, vy; int16_t px, py; bool active; };
struct Note   { uint16_t freq; uint16_t ms; };   // freq 0 = rest

// ---- Servos (native LEDC PWM, 50 Hz) --------------------------------------
#if ENABLE_SERVOS
#define PAN_CH     4
#define TILT_CH    5
#define SERVO_FREQ 50
#define SERVO_RES  14      // duty resolution, bits (ESP32-S3 LEDC max is 14!)

// Write an angle (0..180 deg) to a servo LEDC channel.
void servoWrite(int ch, float angle) {
  if (angle < 0)   angle = 0;
  if (angle > 180) angle = 180;
  float pulse_us = 500.0f + angle * (2400.0f - 500.0f) / 180.0f;   // SG90 pulse range
  uint32_t maxDuty = (1UL << SERVO_RES) - 1;
  uint32_t duty = (uint32_t)(pulse_us / 20000.0f * maxDuty);       // 20 ms period
  ledcWrite(ch, duty);
}
#endif

// Travel limits (degrees). TILT is deliberately clamped so the beam stays low.
// Tune these to your physical build.
const float PAN_MIN  = 10,  PAN_MAX  = 170;
const float TILT_MIN = 0,   TILT_MAX = 90;    // tilt range per user's mounting
const float PAN_CENTER  = (PAN_MIN + PAN_MAX) * 0.5f;    // rest position (90)
const float TILT_CENTER = (TILT_MIN + TILT_MAX) * 0.5f;  // rest position (45)

float panAngle  = 90;    // current commanded angles
float tiltAngle = 90;

float moveSpeed = 45.0f;          // deg/sec aim speed (adjustable in Settings)

// ---- Joystick -------------------------------------------------------------
const int ADC_MAX   = 4095;       // ESP32 12-bit
const int ADC_CENTER = 2048;
const int DEADZONE  = 300;        // ignore small wobble around center
int centerX = ADC_CENTER, centerY = ADC_CENTER;

// ---- Laser + button -------------------------------------------------------
bool laserOn = false;
bool lastSw  = HIGH;              // button is active-low (pressed = LOW)
uint32_t lastSwMs = 0;
const uint32_t DEBOUNCE_MS = 180;
uint32_t holdStart = 0;          // when the button went down (for hold-to-exit)
bool exitArmed = false;          // require one release before hold-to-exit counts
#define EXIT_HOLD_MS 1000        // hold the button this long to abort to menu

// ---- User settings (persisted to flash via NVS) ---------------------------
bool musicOn = true;             // background melodies
bool sfxOn   = true;             // hit/miss/nav beeps
uint32_t roundMs = 45000;        // round length (adjustable in Settings)
Preferences prefs;

void loadSettings() {
  prefs.begin("turret", true);   // read-only
  musicOn   = prefs.getBool("music", true);
  sfxOn     = prefs.getBool("sfx", true);
  moveSpeed = prefs.getFloat("speed", 45.0f);
  roundMs   = prefs.getUInt("round", 45000);
  prefs.end();
}
void saveSettings() {
  prefs.begin("turret", false);  // read-write
  prefs.putBool("music", musicOn);
  prefs.putBool("sfx", sfxOn);
  prefs.putFloat("speed", moveSpeed);
  prefs.putUInt("round", roundMs);
  prefs.end();
}

// ---- Timing ---------------------------------------------------------------
uint32_t lastFrameMs = 0;
uint32_t lastHudMs   = 0;

// Normalize a raw ADC reading around its measured center to -1..+1 with deadzone.
float axis(int raw, int center) {
  int d = raw - center;
  if (d > -DEADZONE && d < DEADZONE) return 0.0f;
  if (d > 0) return (float)(d - DEADZONE) / (ADC_MAX - center - DEADZONE);
  else       return (float)(d + DEADZONE) / (center - DEADZONE);
}

// ---- Laser: PWM brightness via LEDC (dim aiming beam, bright on fire) ------
#define LASER_CH    6
#define LASER_FREQ  500
#define LASER_RES   8
#define LASER_OFF   0
#define LASER_AIM   15      // dim sight so you can see where it points
#define LASER_FIRE  255     // full brightness while firing

void setLaser(uint8_t level) {
  ledcWrite(LASER_CH, level);
  laserOn = (level >= LASER_FIRE);   // "firing" state, drives crosshair color
}

// ---- Buzzer + non-blocking audio (SFX beeps + melody engine) ---------------
#define BUZZER_PIN D6
#define BUZZER_CH  0          // timer 0 — independent of servos (t2) and laser (t3)
#define PLAY(m)    playMelody(m, sizeof(m) / sizeof((m)[0]))

uint32_t beepOffAt = 0;
const Note *melody = nullptr;
int melodyLen = 0, melodyIdx = 0;
uint32_t noteEndAt = 0;

// Tunes (freq Hz, duration ms). freq 0 = rest.
const Note SND_THEME[] = { {523,150},{659,150},{784,150},{1047,220},{0,60},{988,150},{784,150},{659,240} };
const Note SND_START[] = { {784,80},{1047,80},{1319,180} };
const Note SND_OVER[]  = { {622,170},{494,170},{392,340} };

void playMelody(const Note *m, int len) {
  if (!musicOn) { melody = nullptr; ledcWriteTone(BUZZER_CH, 0); return; }
  melody = m; melodyLen = len; melodyIdx = 0; noteEndAt = 0;
}

void beepTone(int freq, int ms) {       // one-shot SFX (ignored while a melody plays)
  if (!sfxOn || melody) return;
  ledcWriteTone(BUZZER_CH, freq);
  beepOffAt = millis() + ms;
}

void updateAudio(uint32_t now) {
  if (melody) {                          // melody has priority
    if (now >= noteEndAt) {
      if (melodyIdx >= melodyLen) { melody = nullptr; ledcWriteTone(BUZZER_CH, 0); }
      else { ledcWriteTone(BUZZER_CH, melody[melodyIdx].freq); noteEndAt = now + melody[melodyIdx].ms; melodyIdx++; }
    }
    return;
  }
  if (beepOffAt && now > beepOffAt) { ledcWriteTone(BUZZER_CH, 0); beepOffAt = 0; }
}

// ===================== GAMES: boot menu -> Laser Range / Duck Hunt ==========
enum GameState { STATE_MENU, STATE_PLAYING, STATE_OVER, STATE_SETTINGS };
GameState gameState = STATE_MENU;
bool stateDirty = true;                 // redraw the current screen's chrome

enum GameMode { MODE_LASER = 0, MODE_DUCK = 1 };
#define NUM_MODES 2
#define MENU_COUNT (NUM_MODES + 1)      // + SETTINGS entry
const char *modeName[NUM_MODES] = { "LASER RANGE", "DUCK HUNT" };
int gameMode = MODE_LASER;
int menuSel = 0;
uint32_t lastMenuMove = 0;
#define DUCK_SPEED 70.0f                // px/sec for moving targets

// Settings screen
#define SETTING_COUNT 4
int settingSel = 0;

// Play area (below the top status bar)
#define PLAY_TOP    28
#define PLAY_BOT    236
#define PLAY_LEFT   4
#define PLAY_RIGHT  316

#define MAX_TARGETS 3
#define TARGET_R    13
Target targets[MAX_TARGETS];

int score = 0, shots = 0, hits = 0, combo = 0;
uint32_t roundStartMs = 0;
int lastSecShown = -1, lastScoreShown = -1, lastComboShown = -1;

uint32_t laserOffAt = 0;                 // fire-pulse auto-off time
int16_t lastCX = -1, lastCY = -1;        // last crosshair pixel (for erasing)

// Small xorshift PRNG (avoids needing randomSeed plumbing).
uint32_t rngState = 0x1234abcdUL;
uint32_t rnd() { rngState ^= rngState << 13; rngState ^= rngState >> 17; rngState ^= rngState << 5; return rngState; }
int rndRange(int lo, int hi) { return lo + (int)(rnd() % (uint32_t)(hi - lo + 1)); }

// Horizontally-centered text (works for default or custom GFX fonts).
// For custom fonts y is the baseline; for the default font y is the top.
void centerText(const char *s, int y, uint16_t color, const GFXfont *font, uint8_t size) {
  tft.setFont(font);
  tft.setTextSize(size);
  tft.setTextColor(color);
  int16_t x1, y1; uint16_t w, h;
  tft.getTextBounds(s, 0, y, &x1, &y1, &w, &h);
  tft.setCursor((SCREEN_W - (int)w) / 2 - x1, y);
  tft.print(s);
  tft.setFont();            // back to built-in
  tft.setTextSize(1);
}

// Sci-fi corner-bracket frame for the static (menu / game-over) screens.
void drawFrame() {
  tft.drawRect(1, 1, SCREEN_W - 2, SCREEN_H - 2, C_DIM);
  const int L = 20;
  tft.drawFastHLine(1, 1, L, C_CYAN);                 tft.drawFastVLine(1, 1, L, C_CYAN);
  tft.drawFastHLine(SCREEN_W - 1 - L, 1, L, C_CYAN);  tft.drawFastVLine(SCREEN_W - 2, 1, L, C_CYAN);
  tft.drawFastHLine(1, SCREEN_H - 2, L, C_CYAN);      tft.drawFastVLine(1, SCREEN_H - 1 - L, L, C_CYAN);
  tft.drawFastHLine(SCREEN_W - 1 - L, SCREEN_H - 2, L, C_CYAN);
  tft.drawFastVLine(SCREEN_W - 2, SCREEN_H - 1 - L, L, C_CYAN);
}

// Solid, high-contrast target (readable) with a sci-fi ring accent.
void drawBull(int x, int y) {
  tft.fillCircle(x, y, TARGET_R, C_AMBER);
  tft.fillCircle(x, y, TARGET_R * 2 / 3, ST77XX_WHITE);
  tft.fillCircle(x, y, TARGET_R / 3, C_PINK);
  tft.drawCircle(x, y, TARGET_R, C_CYAN);           // crisp outer ring
}
void eraseBull(int x, int y) {
  tft.fillRect(x - TARGET_R - 1, y - TARGET_R - 1, TARGET_R * 2 + 3, TARGET_R * 2 + 3, ST77XX_BLACK);
}
void spawnTarget(int i) {
  targets[i].x = rndRange(PLAY_LEFT + TARGET_R + 2, PLAY_RIGHT - TARGET_R - 2);
  targets[i].y = rndRange(PLAY_TOP + TARGET_R + 2, PLAY_BOT - TARGET_R - 2);
  if (gameMode == MODE_DUCK) {
    float ang = (rnd() % 628) / 100.0f;             // random heading 0..2pi
    targets[i].vx = cosf(ang) * DUCK_SPEED;
    targets[i].vy = sinf(ang) * DUCK_SPEED;
  } else {
    targets[i].vx = 0; targets[i].vy = 0;           // Laser Range: static
  }
  targets[i].px = -1; targets[i].py = -1;           // undrawn -> drawn next frame
  targets[i].active = true;
}

// Futuristic targeting reticle (ring + gap ticks + center dot). Footprint ~±14.
void drawReticle(int x, int y, uint16_t c) {
  tft.drawCircle(x, y, 9, c);
  tft.drawCircle(x, y, 3, c);
  tft.drawFastVLine(x, y - 14, 5, c);
  tft.drawFastVLine(x, y + 10, 5, c);
  tft.drawFastHLine(x - 14, y, 5, c);
  tft.drawFastHLine(x + 10, y, 5, c);
  tft.drawPixel(x, y, c);
}

// Left/right/bottom neon border for the play field (top edge is the status bar).
void drawPlayBorder() {
  tft.drawFastVLine(0, 27, SCREEN_H - 27, C_DIM);
  tft.drawFastVLine(SCREEN_W - 1, 27, SCREEN_H - 27, C_DIM);
  tft.drawFastHLine(0, SCREEN_H - 1, SCREEN_W, C_DIM);
  tft.drawFastVLine(0, SCREEN_H - 16, 15, C_CYAN);
  tft.drawFastVLine(SCREEN_W - 1, SCREEN_H - 16, 15, C_CYAN);
}

void drawTopBar() {
  int secLeft = (int)((roundMs - (millis() - roundStartMs)) / 1000);
  if (secLeft < 0) secLeft = 0;
  tft.fillRect(0, 0, SCREEN_W, 24, ST77XX_BLACK);
  tft.drawFastHLine(0, 24, SCREEN_W, C_CYAN);
  tft.drawFastHLine(0, 26, SCREEN_W, C_DIM);
  for (int x = 6; x < SCREEN_W; x += 24) tft.drawPixel(x, 26, C_CYAN);   // divider ticks
  tft.setTextSize(1);
  tft.setTextColor(C_CYAN);  tft.setCursor(6, 8);   tft.printf("SCR %d", score);
  tft.setTextColor(C_PINK);  tft.setCursor(108, 8); tft.printf("x%d", combo);
  tft.setTextColor(secLeft <= 10 ? C_PINK : C_AMBER);
  tft.setCursor(150, 8); tft.printf("T-%02d", secLeft);
  tft.setTextColor(C_DIM);   tft.setCursor(232, 8); tft.print("HOLD=EXIT");
  lastSecShown = secLeft; lastScoreShown = score; lastComboShown = combo;
}

void startRound() {
  rngState ^= (uint32_t)millis() * 2654435761u;   // seed from press time
  score = 0; shots = 0; hits = 0; combo = 0;
  exitArmed = false;                        // don't let the start-press trigger exit
  tft.fillScreen(ST77XX_BLACK);
  roundStartMs = millis();
  drawPlayBorder();
  drawTopBar();
  for (int i = 0; i < MAX_TARGETS; i++) spawnTarget(i);
  lastCX = -1; lastCY = -1;
  gameState = STATE_PLAYING;
}

void drawMenuOptions() {
  tft.fillRect(24, 92, SCREEN_W - 48, 110, ST77XX_BLACK);
  for (int i = 0; i < MENU_COUNT; i++) {
    int y = 100 + i * 36;
    bool sel = (i == menuSel);
    const char *label = (i < NUM_MODES) ? modeName[i] : "SETTINGS";
    if (sel) {
      tft.drawRect(34, y - 6, SCREEN_W - 68, 28, C_CYAN);
      tft.drawRect(35, y - 5, SCREEN_W - 70, 26, C_DIM);
      tft.fillTriangle(44, y, 44, y + 12, 52, y + 6, C_PINK);   // selector arrow
    }
    tft.setTextSize(2);
    uint16_t base = (i < NUM_MODES) ? C_CYAN : C_AMBER;
    tft.setTextColor(sel ? base : C_DIM);
    tft.setCursor(62, y);
    tft.print(label);
  }
}
void drawMenu() {
  tft.fillScreen(ST77XX_BLACK);
  drawFrame();
  centerText("TURRET", 46, C_CYAN, &FreeSansBold12pt7b, 1);
  centerText("// SELECT PROTOCOL", 66, C_AMBER, NULL, 1);
  drawMenuOptions();
  centerText("STICK: CYCLE     FIRE: ENGAGE", 214, C_DIM, NULL, 1);
}

void drawOverScreen() {
  tft.fillScreen(ST77XX_BLACK);
  drawFrame();
  centerText("MISSION END", 48, C_PINK, &FreeSansBold12pt7b, 1);
  char buf[28];
  snprintf(buf, sizeof buf, "SCORE %d", score);
  centerText(buf, 92, C_CYAN, NULL, 2);
  int acc = shots ? (hits * 100 / shots) : 0;
  snprintf(buf, sizeof buf, "HITS %d/%d   ACC %d%%", hits, shots, acc);
  centerText(buf, 132, C_AMBER, NULL, 1);
  centerText("FIRE: RETURN TO MENU", 208, C_DIM, NULL, 1);
}

// ---- Settings screen ------------------------------------------------------
const char *settingName[SETTING_COUNT] = { "MUSIC", "BEEPS", "AIM SPEED", "ROUND" };

void settingValue(int i, char *out, int n) {
  switch (i) {
    case 0: snprintf(out, n, "%s", musicOn ? "ON" : "OFF"); break;
    case 1: snprintf(out, n, "%s", sfxOn ? "ON" : "OFF"); break;
    case 2: snprintf(out, n, "%d", (int)moveSpeed); break;
    case 3: snprintf(out, n, "%ds", (int)(roundMs / 1000)); break;
  }
}

void drawSettingsRows() {
  tft.fillRect(20, 66, SCREEN_W - 40, 140, ST77XX_BLACK);
  char val[10];
  for (int i = 0; i < SETTING_COUNT; i++) {
    int y = 76 + i * 34;
    bool sel = (i == settingSel);
    tft.setTextSize(2);
    tft.setTextColor(sel ? C_CYAN : C_DIM);
    tft.setCursor(34, y);
    tft.print(settingName[i]);
    settingValue(i, val, sizeof val);
    if (sel) { tft.setTextColor(C_PINK); tft.setCursor(210, y); tft.print("<"); }
    tft.setTextColor(sel ? C_AMBER : C_DIM);
    tft.setCursor(234, y);
    tft.print(val);
    if (sel) { tft.setTextColor(C_PINK); tft.setCursor(300, y); tft.print(">"); }
  }
}

void drawSettings() {
  tft.fillScreen(ST77XX_BLACK);
  drawFrame();
  centerText("SETTINGS", 44, C_CYAN, &FreeSansBold12pt7b, 1);
  drawSettingsRows();
  centerText("UP/DN PICK   L/R ADJUST   FIRE BACK", 216, C_DIM, NULL, 1);
}

void adjustSetting(int dir) {
  switch (settingSel) {
    case 0: musicOn = !musicOn; if (!musicOn) { melody = nullptr; ledcWriteTone(BUZZER_CH, 0); } break;
    case 1: sfxOn = !sfxOn; break;
    case 2: moveSpeed += dir * 10; if (moveSpeed < 25) moveSpeed = 25; if (moveSpeed > 95) moveSpeed = 95; break;
    case 3: { int s = (int)(roundMs / 1000) + dir * 15; if (s < 30) s = 30; if (s > 90) s = 90; roundMs = (uint32_t)s * 1000; } break;
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n[turret] boot");
  loadSettings();               // restore music/sfx/speed/round from flash

  // --- Display FIRST, so we get visual feedback even if later init stalls ---
  tft.init(PANEL_W, PANEL_H);
  tft.setSPISpeed(80000000);
  tft.setRotation(1);
  tft.invertDisplay(true);
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextColor(ST77XX_CYAN);
  tft.setTextSize(2);
  tft.setCursor(6, 6);
  tft.print("TURRET");
  tft.setTextSize(1);
  tft.setTextColor(ST77XX_WHITE);
  tft.setCursor(6, 30);
  tft.print("display OK");
  Serial.println("[turret] display init done");

  // --- Inputs + laser (safe defaults) ---
  pinMode(PIN_SW, INPUT_PULLUP);
  ledcSetup(LASER_CH, LASER_FREQ, LASER_RES);
  ledcAttachPin(PIN_LASER, LASER_CH);
  setLaser(LASER_OFF);                         // safety: laser off at boot

  ledcSetup(BUZZER_CH, 2000, 10);
  ledcAttachPin(BUZZER_PIN, BUZZER_CH);
  ledcWriteTone(BUZZER_CH, 0);

  // Auto-calibrate joystick center at rest (leave it centered at power-up).
  long sx = 0, sy = 0;
  for (int i = 0; i < 32; i++) { sx += analogRead(PIN_VRX); sy += analogRead(PIN_VRY); delay(3); }
  centerX = sx / 32;
  centerY = sy / 32;
  Serial.printf("[turret] joystick center x=%d y=%d\n", centerX, centerY);

  // --- Servos LAST (nothing above depends on them) ---
#if ENABLE_SERVOS
  double f1 = ledcSetup(PAN_CH, SERVO_FREQ, SERVO_RES);
  double f2 = ledcSetup(TILT_CH, SERVO_FREQ, SERVO_RES);
  ledcAttachPin(PIN_PAN, PAN_CH);
  ledcAttachPin(PIN_TILT, TILT_CH);
  servoWrite(PAN_CH, 180.0f - panAngle);   // pan physically reversed (crosshair still follows stick)
  servoWrite(TILT_CH, (TILT_MIN + TILT_MAX) - tiltAngle);   // tilt physically reversed (crosshair still follows stick)
  tft.setTextColor(ST77XX_YELLOW);
  tft.setCursor(6, 54);
  tft.printf("ledc f=%d/%d Hz", (int)f1, (int)f2);   // must read 50/50
  Serial.printf("[turret] servos (LEDC) ready f=%.0f/%.0f\n", f1, f2);
#else
  Serial.println("[turret] servos DISABLED (bring-up mode)");
#endif

  tft.setCursor(6, 42);
  tft.print("ready");
  lastFrameMs = millis();
}

void loop() {
  uint32_t now = millis();
  float dt = (now - lastFrameMs) / 1000.0f;
  lastFrameMs = now;

#if ENABLE_SERVOS && SERVO_SELFTEST
  // Sweep both servos 60<->120 deg continuously; ignore joystick.
  static float phase = 0;
  phase += 0.04f;
  float a = 90.0f + 30.0f * sinf(phase);
  servoWrite(PAN_CH, a);
  servoWrite(TILT_CH, a);
  tft.fillRect(6, 210, SCREEN_W - 12, 24, ST77XX_BLACK);
  tft.setTextSize(1);
  tft.setTextColor(ST77XX_YELLOW);
  tft.setCursor(6, 214);
  tft.printf("SERVO TEST  a=%d", (int)a);
  delay(20);
  return;
#endif

  // --- Read joystick ---
  float jx = axis(analogRead(PIN_VRX), centerX);
  float jy = axis(analogRead(PIN_VRY), centerY);

  // --- Aim: joystick drives the turret ONLY during a game; otherwise it eases
  //     smoothly back to center (menu / game-over) ---
  if (gameState == STATE_PLAYING) {
    panAngle  += jx * moveSpeed * dt;         // crosshair follows stick
    tiltAngle -= jy * moveSpeed * dt;
    if (panAngle  < PAN_MIN)  panAngle  = PAN_MIN;
    if (panAngle  > PAN_MAX)  panAngle  = PAN_MAX;
    if (tiltAngle < TILT_MIN) tiltAngle = TILT_MIN;
    if (tiltAngle > TILT_MAX) tiltAngle = TILT_MAX;
  } else {
    float k = dt * 5.0f; if (k > 1.0f) k = 1.0f;             // exponential ease
    panAngle  += (PAN_CENTER  - panAngle)  * k;
    tiltAngle += (TILT_CENTER - tiltAngle) * k;
  }
#if ENABLE_SERVOS
  servoWrite(PAN_CH, 180.0f - panAngle);                     // pan physically reversed
  servoWrite(TILT_CH, (TILT_MIN + TILT_MAX) - tiltAngle);    // tilt physically reversed
#endif

  // --- Button down-edge (debounced) = FIRE / START / REPLAY ---
  bool sw = digitalRead(PIN_SW);
  bool pressed = (lastSw == HIGH && sw == LOW && (now - lastSwMs) > DEBOUNCE_MS);
  if (pressed) { lastSwMs = now; holdStart = now; }
  lastSw = sw;

  updateAudio(now);   // advance melody / end scheduled beep

  switch (gameState) {
    case STATE_MENU:
      setLaser(LASER_OFF);
      if (stateDirty) { drawMenu(); stateDirty = false; PLAY(SND_THEME); }
      if (now - lastMenuMove > 220) {
        if (jy > 0.5f)       { menuSel = (menuSel + MENU_COUNT - 1) % MENU_COUNT; lastMenuMove = now; drawMenuOptions(); beepTone(900, 15); }
        else if (jy < -0.5f) { menuSel = (menuSel + 1) % MENU_COUNT;             lastMenuMove = now; drawMenuOptions(); beepTone(900, 15); }
      }
      if (pressed) {
        if (menuSel < NUM_MODES) { gameMode = menuSel; startRound(); PLAY(SND_START); }
        else { gameState = STATE_SETTINGS; settingSel = 0; stateDirty = true; }
      }
      break;

    case STATE_SETTINGS:
      setLaser(LASER_OFF);
      if (stateDirty) { drawSettings(); stateDirty = false; }
      if (now - lastMenuMove > 200) {
        if (jy > 0.5f)       { settingSel = (settingSel + SETTING_COUNT - 1) % SETTING_COUNT; lastMenuMove = now; drawSettingsRows(); beepTone(900, 15); }
        else if (jy < -0.5f) { settingSel = (settingSel + 1) % SETTING_COUNT;                 lastMenuMove = now; drawSettingsRows(); beepTone(900, 15); }
        else if (jx > 0.5f)  { adjustSetting(+1); saveSettings(); lastMenuMove = now; drawSettingsRows(); beepTone(1200, 15); }
        else if (jx < -0.5f) { adjustSetting(-1); saveSettings(); lastMenuMove = now; drawSettingsRows(); beepTone(1200, 15); }
      }
      if (pressed) { gameState = STATE_MENU; stateDirty = true; }
      break;

    case STATE_OVER:
      setLaser(LASER_OFF);
      if (stateDirty) { drawOverScreen(); stateDirty = false; }
      if (pressed) { gameState = STATE_MENU; stateDirty = true; }
      break;

    case STATE_PLAYING: {
      // Dim aiming beam always on; full brightness while firing.
      setLaser(sw == LOW ? LASER_FIRE : LASER_AIM);

      // Hold the button ~1s to abort back to the menu (must release once first).
      if (sw == HIGH) exitArmed = true;
      if (exitArmed && sw == LOW && (now - holdStart) >= EXIT_HOLD_MS) {
        setLaser(LASER_OFF);
        gameState = STATE_MENU; stateDirty = true;
        break;
      }

      // --- Update + draw targets (Duck Hunt moves & bounces; Range is static) ---
      for (int i = 0; i < MAX_TARGETS; i++) {
        if (!targets[i].active) continue;
        Target &t = targets[i];
        if (gameMode == MODE_DUCK) {
          t.x += t.vx * dt; t.y += t.vy * dt;
          if (t.x < PLAY_LEFT + TARGET_R)  { t.x = PLAY_LEFT + TARGET_R;  t.vx = -t.vx; }
          if (t.x > PLAY_RIGHT - TARGET_R) { t.x = PLAY_RIGHT - TARGET_R; t.vx = -t.vx; }
          if (t.y < PLAY_TOP + TARGET_R)   { t.y = PLAY_TOP + TARGET_R;   t.vy = -t.vy; }
          if (t.y > PLAY_BOT - TARGET_R)   { t.y = PLAY_BOT - TARGET_R;   t.vy = -t.vy; }
        }
        int nx = (int)t.x, ny = (int)t.y;
        if (nx != t.px || ny != t.py) {                // moved (or first draw)
          if (t.px >= 0) eraseBull(t.px, t.py);
          drawBull(nx, ny);
          t.px = nx; t.py = ny;
        }
      }

      // Crosshair position derived from the same aim angles driving the turret.
      int16_t cx = (int16_t)map((long)(panAngle * 10),  (long)(PAN_MIN * 10),  (long)(PAN_MAX * 10),  PLAY_LEFT + 15, PLAY_RIGHT - 15);
      int16_t cy = (int16_t)map((long)(tiltAngle * 10), (long)(TILT_MIN * 10), (long)(TILT_MAX * 10), PLAY_TOP + 15,  PLAY_BOT - 15);

      // Fire!
      if (pressed) {
        shots++;                                      // laser already on (held)
        bool hit = false;
        for (int i = 0; i < MAX_TARGETS; i++) {
          if (!targets[i].active) continue;
          int dx = cx - (int)targets[i].x, dy = cy - (int)targets[i].y;
          if (dx * dx + dy * dy <= (TARGET_R + 3) * (TARGET_R + 3)) {
            hit = true; hits++; combo++;
            score += 10 + (combo - 1) * 2;           // combo bonus
            beepTone(1200 + combo * 60, 35);         // rising pitch with combo (passive only)
            eraseBull(targets[i].px, targets[i].py);
            if (gameMode == MODE_DUCK) spawnTarget(i);          // ducks respawn at once
            else { targets[i].active = false; targets[i].px = -1; }
            break;
          }
        }
        if (!hit) { combo = 0; beepTone(180, 70); }   // miss buzz
      }

      // Laser Range: a fresh trio appears only after all three are cleared.
      if (gameMode == MODE_LASER) {
        bool any = false;
        for (int i = 0; i < MAX_TARGETS; i++) if (targets[i].active) any = true;
        if (!any) for (int i = 0; i < MAX_TARGETS; i++) spawnTarget(i);
      }

      // Top bar only when a value changes (avoids flicker).
      int secLeft = (int)((roundMs - (now - roundStartMs)) / 1000);
      if (secLeft < 0) secLeft = 0;
      if (secLeft != lastSecShown || score != lastScoreShown || combo != lastComboShown) drawTopBar();

      // Move reticle: erase old footprint, repair any target it overlapped, redraw.
      if (lastCX >= 0 && (cx != lastCX || cy != lastCY)) {
        tft.fillRect(lastCX - 14, lastCY - 14, 29, 29, ST77XX_BLACK);
        for (int i = 0; i < MAX_TARGETS; i++) {
          if (!targets[i].active || targets[i].px < 0) continue;
          const Target &t = targets[i];
          bool overlap = !(t.px + TARGET_R < lastCX - 14 || t.px - TARGET_R > lastCX + 14 ||
                           t.py + TARGET_R < lastCY - 14 || t.py - TARGET_R > lastCY + 14);
          if (overlap) drawBull(t.px, t.py);
        }
      }
      drawReticle(cx, cy, laserOn ? C_PINK : C_CYAN);
      lastCX = cx; lastCY = cy;

      if (now - roundStartMs >= roundMs) { setLaser(LASER_OFF); PLAY(SND_OVER); gameState = STATE_OVER; stateDirty = true; }
      break;
    }
  }

  delay(6);   // gentle frame pacing (~120 Hz cap)
}
