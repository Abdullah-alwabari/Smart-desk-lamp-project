/*
  Smart desk lamp (final): ESP32-S3 + VL53L0X + MOSFET trigger module + 12V LED strip

  Serial Monitor (115200 baud) shows:
  - "VL53L0X not found!" every second if the sensor is not connected (fix wiring, then press RST)
  - "Desk setting saved - empty desk distance: ... mm" once at startup
  - "Distance now: ... | Desk setting: ... | Object: YES/no" four times per second

  Behavior:
  - On boot, measures the empty-desk distance (baseline).
  - When something appears closer than baseline - DETECT_MARGIN_MM, the lamp fades on.
  - After the object is removed, the lamp stays on for HOLD_TIME_MS (20 s).
    Putting any object back during that time restarts the timer.
  - Press the BOOT button (GPIO0) any time to re-measure the empty desk.

  Wiring (ESP32-S3 DevKit):
    VL53L0X  VIN -> 3V3,  GND -> GND,  SDA -> GPIO8,  SCL -> GPIO9
    MOSFET 1 gate -> GPIO5 (through ~220 ohm), 10k pulldown gate->GND
    MOSFET 2 gate -> GPIO6 (same resistors) - optional second strip
    MOSFET source -> GND (shared with ESP32 GND), drain -> strip negative (-)
    Strip positive (+) -> 12V supply +
    Buck converter: 12V in, set to 5V out BEFORE connecting -> ESP32 5V pin

  Library (Arduino Library Manager): "Adafruit VL53L0X"
  Board package: esp32 by Espressif, version 3.x
*/

#include <Wire.h>
#include <Adafruit_VL53L0X.h>

// ---------- Pins ----------
const int PIN_SDA   = 8;
const int PIN_SCL   = 9;
const int LED_PIN_1 = 5;
const int LED_PIN_2 = 6;   // second MOSFET; driven identically. Remove if unused.
const int BTN_PIN   = 0;   // BOOT button

// ---------- Settings you can tune ----------
const uint32_t HOLD_TIME_MS    = 20000; // lamp stays on this long after object leaves
const int      DETECT_MARGIN_MM = 8;   // detects objects 3 cm (30 mm) tall or more; 25 leaves a little room for sensor jitter
const int      DETECT_COUNT     = 2;    // consecutive readings needed to confirm an object (debounce)
const int      MAX_BRIGHTNESS   = 255;  // 0-255
const int      FADE_STEP        = 4;    // bigger = faster fade
const uint32_t FADE_INTERVAL_MS = 8;

// ---------- PWM ----------
const int PWM_FREQ = 5000;
const int PWM_BITS = 8;

Adafruit_VL53L0X lox;

int baselineMm = 0;
int brightness = 0;
int targetBrightness = 0;
int detectStreak = 0;
bool objectPresent = false;
uint32_t lastSeenMs = 0;
uint32_t lastFadeMs = 0;
uint32_t lastReadMs = 0;

// Returns distance in mm, or -1 if the reading is invalid / out of range.
int readDistanceMm() {
  VL53L0X_RangingMeasurementData_t m;
  lox.rangingTest(&m, false);
  if (m.RangeStatus == 4) return -1;  // phase failure / out of range
  return m.RangeMilliMeter;
}

// Empty-desk calibration: median of several readings.
void calibrate() {
  Serial.println("Calibrating empty desk... keep the desk clear.");
  const int N = 25;
  int vals[N];
  int count = 0;
  for (int i = 0; i < N * 3 && count < N; i++) {
    int d = readDistanceMm();
    if (d > 0) vals[count++] = d;
    delay(40);
  }
  if (count < 5) {
    Serial.println("Calibration failed (no valid readings). Check sensor aim/wiring.");
    return;
  }
  // simple insertion sort for the median
  for (int i = 1; i < count; i++) {
    int k = vals[i], j = i - 1;
    while (j >= 0 && vals[j] > k) { vals[j + 1] = vals[j]; j--; }
    vals[j + 1] = k;
  }
  baselineMm = vals[count / 2];
  Serial.printf("Desk setting saved - empty desk distance: %d mm\n", baselineMm);
}

void setLeds(int value) {
  ledcWrite(LED_PIN_1, value);
  ledcWrite(LED_PIN_2, value);
}

void setup() {
  Serial.begin(115200);
  delay(300);

  pinMode(BTN_PIN, INPUT_PULLUP);

  // PWM (ESP32 Arduino core 3.x API)
  ledcAttach(LED_PIN_1, PWM_FREQ, PWM_BITS);
  ledcAttach(LED_PIN_2, PWM_FREQ, PWM_BITS);
  setLeds(0);

  Wire.begin(PIN_SDA, PIN_SCL);
  if (!lox.begin()) {
    while (true) {
      Serial.println("VL53L0X not found! Check wiring (3V3, GND, SDA=GPIO8, SCL=GPIO9).");
      delay(1000);
    }
  }
  lox.startRangeContinuous(50);   // new measurement every ~50 ms

  calibrate();
}

void loop() {
  uint32_t now = millis();

  // Re-calibrate on BOOT button press
  if (digitalRead(BTN_PIN) == LOW) {
    targetBrightness = 0;
    setLeds(0);
    brightness = 0;
    delay(500);          // let the user take their hand away
    calibrate();
    detectStreak = 0;
    objectPresent = false;
    lastSeenMs = 0;
  }

  // Read the sensor ~every 50 ms
  if (now - lastReadMs >= 50) {
    lastReadMs = now;
    int d = readDistanceMm();

    // Live status, 4 times per second: distance now, saved desk distance, object yes/no
    static uint32_t lastPrint = 0;
    if (now - lastPrint >= 250) {
      lastPrint = now;
      if (d > 0) {
        Serial.printf("Distance now: %d mm | Desk setting: %d mm | Object: %s\n", d, baselineMm, objectPresent ? "YES" : "no");
      } else {
        Serial.println("No valid reading (out of range or sensor problem).");
      }
    }

    // Invalid reading: ignore it (keeps the current state, avoids flicker)
    if (d > 0 && baselineMm > 0) {
      bool closer = d < (baselineMm - DETECT_MARGIN_MM);
      detectStreak = closer ? min(detectStreak + 1, 100) : 0;
      objectPresent = (detectStreak >= DETECT_COUNT);
    }

    if (objectPresent) lastSeenMs = now;
  }

  // Decide target brightness
  bool holding = (lastSeenMs != 0) && (now - lastSeenMs < HOLD_TIME_MS);
  targetBrightness = (objectPresent || holding) ? MAX_BRIGHTNESS : 0;

  // Smooth fade
  if (now - lastFadeMs >= FADE_INTERVAL_MS) {
    lastFadeMs = now;
    if (brightness < targetBrightness)      brightness = min(brightness + FADE_STEP, targetBrightness);
    else if (brightness > targetBrightness) brightness = max(brightness - FADE_STEP, targetBrightness);
    setLeds(brightness);
  }
}
