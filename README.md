# IoT Turret Game

A pan-tilt **laser-turret arcade** built on an **Arduino Nano ESP32** (ESP32-S3)
driving a **GMT020-02** 2.0" TFT SPI display (ST7789, 240×320). Aim the physical
laser turret with a joystick, shoot targets on the screen, and the laser tracks
your aim on the wall. Includes a boot menu, two game modes, a settings screen
with flash-persisted options, and buzzer music/SFX.

> ⚠️ **Laser safety:** the laser modules are Class IIIa (up to 50 mW). Never aim
> at eyes, people, pets, mirrors, or reflective surfaces — matte wall/floor only.
> The firmware clamps the tilt range so the beam stays low.

## Sketches

- **`turret/`** — the main game (menu → Laser Range / Duck Hunt, settings, sound).
- **`mdisplay/`** — a standalone full-screen framebuffer **plasma** demo for the
  display (a good ST7789 bring-up test).

## Hardware

| Part | Notes |
|------|-------|
| Arduino Nano ESP32 | ESP32-S3 / u-blox NORA-W106, 3.3 V logic |
| GMT020-02 display | 2.0" TFT, ST7789, 240×320, 4-wire SPI |
| Analog joystick | 2-axis + push button (KY-023 style) |
| 2× SG90 micro servos | pan/tilt bracket |
| 650 nm laser module | switched by a 2SC945 NPN (low-side) |
| Passive piezo buzzer | tones via LEDC |
| FNIRSI DPS-150 | bench PSU, 5 V for the servos |

### Wiring

| Signal | Nano pin | | Signal | Nano pin |
|--------|----------|--|--------|----------|
| Display SCL | D13 (SCK) | | Joystick VRx | A0 |
| Display SDA | D11 (MOSI) | | Joystick VRy | A1 |
| Display RST | D8 | | Joystick SW | D2 |
| Display DC | D9 | | Pan servo | D3 |
| Display CS | D10 | | Tilt servo | D4 |
| Display VCC | 3V3 | | Laser (→1k→2SC945 base) | D5 |
| Buzzer + | D6 | | Buzzer − | GND |

Servos are powered from the **DPS-150 at 5 V** (not the Nano); the joystick and
display from **3V3**. **All grounds common** (DPS − ↔ Nano GND).

## Gameplay

- **Boot menu:** stick up/down to choose, press to select.
  - **Laser Range** — static targets; a fresh trio appears after all three are cleared.
  - **Duck Hunt** — targets fly and bounce.
  - **Settings** — Music, Beeps, Aim Speed, Round length (saved to flash).
- **In game:** joystick aims the turret + on-screen crosshair; the laser is a dim
  sight that flares bright while you hold to fire. Hit a target for points; a
  combo multiplier rewards streaks. **Hold the button ~1 s to exit to the menu.**

## Build & upload

Requires `arduino-cli` with the `arduino:esp32` core and these libraries:

```sh
arduino-cli core install arduino:esp32
arduino-cli lib install "Adafruit GFX Library" "Adafruit ST7735 and ST7789 Library"

# compile + upload (plug in over USB-C)
arduino-cli compile --fqbn arduino:esp32:nano_nora turret
arduino-cli upload -p /dev/cu.usbmodemXXXX --fqbn arduino:esp32:nano_nora turret
```

If the upload fails with a DFU error, double-tap the RESET button (green LED
"breathing" = bootloader) and upload again.

## Notes

- Servos use the ESP32 core's native **LEDC PWM** (the ESP32Servo library hangs
  on this board). LEDC max resolution on the S3 is **14 bits**.
- The on-screen crosshair and the physical laser dot are separate coordinate
  spaces, so expect a small offset.
