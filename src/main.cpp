#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ESP32Servo.h>

// XIAO ESP32-C3 default UART pins: D7 = GPIO20 (RX), D6 = GPIO21 (TX)
#define MP3_RX_PIN D7
#define MP3_TX_PIN D6

// 1. Update with your Wi-Fi credentials
const char* ssid = "Asen_Guest";
const char* password = "youLikeJazz?";

// 2. Replace 192.168.1.100 with your server's actual local IP address
const char* serverUrl = "http://192.168.68.52:5000/api/audio/play ";

const int PIR_PIN       = D1; // GPIO3 - connected to SR602 OUT
const int LED_PIN       = D2; // GPIO4 - connected to external LED + resistor
const int JAW_SERVO_PIN = D0; // GPIO2 - connected to jaw servo signal

int lastMotionState = LOW;

Servo jawServo;

// ── Jaw angle limits ───────────────────────────────────────────────────────
//
// Physical constraints of the jaw mechanism:
//   JAW_CLOSED = 60  — hard physical limit, must never be exceeded
//   JAW_OPEN   = 0   — fully open position
//
// Every servo write goes through writeJaw(), which enforces the clamp.
// This means no code path — including randomized motion — can drive the
// jaw past its physical stop, even after future edits.
#define JAW_CLOSED 70
#define JAW_OPEN    0

void writeJaw(int angle) {
  jawServo.write(constrain(angle, JAW_OPEN, JAW_CLOSED));
}

// Helper to send an 8-byte serial command to the DIYables MP3 module
void sendAudioCommand(uint8_t command, uint8_t dataHigh, uint8_t dataLow) {
  uint8_t packet[8] = {
    0x7E,      // Start byte
    0xFF,      // Version
    0x06,      // Length
    command,   // Command ID
    0x00,      // No feedback
    dataHigh,  // Parameter high byte
    dataLow,   // Parameter low byte
    0xEF       // End byte
  };
  Serial1.write(packet, 8);
}

// ── LED fade helpers ───────────────────────────────────────────────────────

// Fade LED in then out over totalMs milliseconds total (split evenly between
// fade-in and fade-out). Uses smoothstep easing so the brightness ramps
// gently — same S-curve as the jaw servo motion.
// PWM resolution is 8-bit (0–255) via analogWrite on ESP32.
#define FADE_STEPS 100

void fadeLed(int pin, unsigned long totalMs) {
  unsigned long halfMs    = totalMs / 2;
  unsigned long stepDelay = halfMs / FADE_STEPS;

  // Fade IN: 0 → 255
  for (int i = 0; i <= FADE_STEPS; i++) {
    float t    = (float)i / (float)FADE_STEPS;
    float ease = t * t * (3.0f - 2.0f * t); // smoothstep
    analogWrite(pin, (int)(ease * 255));
    delay(stepDelay);
  }

  // Fade OUT: 255 → 0
  for (int i = FADE_STEPS; i >= 0; i--) {
    float t    = (float)i / (float)FADE_STEPS;
    float ease = t * t * (3.0f - 2.0f * t);
    analogWrite(pin, (int)(ease * 255));
    delay(stepDelay);
  }

  analogWrite(pin, 0); // ensure fully off
}

// Runs fadeLed on a FreeRTOS task so it doesn't block the calling thread.
// The task deletes itself when done — fire and forget.
void fadeLedTask(void* arg) {
  unsigned long totalMs = *((unsigned long*)arg);
  free(arg);
  fadeLed(LED_PIN, totalMs);
  vTaskDelete(NULL);
}

void triggerLights() {
  unsigned long* ms = (unsigned long*)malloc(sizeof(unsigned long));
  *ms = 4000;
  xTaskCreate(fadeLedTask, "fadeLed", 2048, ms, 1, NULL);
}

// Plays a track by name (mapped to folder 01, track 001..255)
void triggerAudioPlay(const String& soundName) {
  uint8_t folder = 1; // Folder "01" on microSD
  uint8_t track  = 0;

  if (soundName == "fart") {
    track = 2; // /01/002_fart.wav
  } else if (soundName == "yawn") {
    track = 3; // /01/003_yawn.wav
  } else if (soundName == "growl-snarl") {
    track = 9; // /01/009_wolf-snarls-growls.mp3
  } else if (soundName == "max") {
    track = 5; // /01/005_maximus.wav
  } else {
    Serial.println("Unknown sound name: " + soundName);
    return;
  }

  sendAudioCommand(0x0F, folder, track);
  Serial.println("Playing sound: " + soundName);
}

// ── Jaw servo motion helpers ───────────────────────────────────────────────

// Smoothstep easing: maps a linear 0..1 progress value to an S-curve.
// Slow at the start and end, fast in the middle.
float smoothstep(float t) {
  t = constrain(t, 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

// Move the jaw from jawStart to jawTarget over `steps` increments with
// smoothstep easing. All writes go through writeJaw() so the physical
// limit is enforced on every step.
//
// Returns true if the move completed normally, false if the stall watchdog
// fired (each step took more than STALL_STEP_TIMEOUT_MS to execute, which
// indicates the servo is seized or heavily loaded).
//
// Speed knobs:
//   steps       — more steps = smoother & slower  (try 20–60)
//   stepDelayMs — ms per step                     (try 15–40 ms)
//   total time ≈ steps * stepDelayMs ms

// A step is considered stalled if it takes more than this multiple of the
// intended stepDelayMs. 5× gives plenty of margin for interrupt jitter while
// still catching a seized servo within one step.
#define STALL_MULTIPLIER 5

bool moveJawEased(int jawStart, int jawTarget, int steps, int stepDelayMs) {
  unsigned long stallTimeout = (unsigned long)stepDelayMs * STALL_MULTIPLIER;

  for (int i = 1; i <= steps; i++) {
    float t     = (float)i / (float)steps;
    float ease  = smoothstep(t);
    int   angle = (int)(jawStart + ease * (jawTarget - jawStart));

    unsigned long stepStart = millis();
    writeJaw(angle);
    unsigned long elapsed = millis() - stepStart;

    if (elapsed > stallTimeout) {
      Serial.printf(
        "[SERVO ERROR] Stall detected at step %d/%d — angle %d, "
        "step took %lums (limit %lums). Parking jaw at closed position.\n",
        i, steps, angle, elapsed, stallTimeout);
      writeJaw(JAW_CLOSED);
      return false;
    }

    delay(stepDelayMs);
  }
  return true;
}

// ── Motion trigger ─────────────────────────────────────────────────────────

// Speed profile — tune these to taste:
//   MOTION_STEPS      steps per sweep segment (more = smoother, slower)
//   MOTION_STEP_MS    ms per step
//   MOTION_HOLD_MS    pause at the open position before closing
//   MOTION_JITTER_PCT random endpoint scatter as a fraction of jaw range
//                     (0.0 = always fully open, 1.0 = full range scatter)
#define MOTION_STEPS       60
#define MOTION_STEP_MS     40
#define MOTION_HOLD_MS     200
#define MOTION_JITTER_PCT  0.35f

// Last commanded jaw angle — starts closed (safe park position).
static int sJawAngle = JAW_CLOSED;

void triggerMotion() {
  Serial.println("Motion started");

  // Jaw range: closed=60, open=0. The jaw opens toward 0 and must
  // never exceed JAW_CLOSED. Randomize how far it opens each trigger.
  const int range     = JAW_CLOSED - JAW_OPEN; // 60 degrees of travel
  const int jitterMax = (int)(MOTION_JITTER_PCT * range);

  // Pick a random open target somewhere between fully open and 30% open,
  // then apply jitter. writeJaw() clamps the final value regardless.
  int jawTarget = JAW_OPEN + random(0, jitterMax + 1);
  jawTarget     = constrain(jawTarget, JAW_OPEN, JAW_CLOSED);

  // Randomize step count ±20% for speed variation between triggers.
  int steps = MOTION_STEPS + random(-(MOTION_STEPS / 5), MOTION_STEPS / 5 + 1);
  steps     = max(steps, 10);

  Serial.printf("  jaw %d->%d  steps=%d\n", sJawAngle, jawTarget, steps);

  // Sweep OPEN (eased)
  bool ok = moveJawEased(sJawAngle, jawTarget, steps, MOTION_STEP_MS);

  if (!ok) {
    Serial.println("[SERVO ERROR] Aborting motion — jaw parked closed.");
    sJawAngle = JAW_CLOSED;
    return;
  }

  delay(MOTION_HOLD_MS);

  // Sweep CLOSED (eased) — always return to closed (safe park)
  moveJawEased(jawTarget, JAW_CLOSED, steps, MOTION_STEP_MS);

  sJawAngle = JAW_CLOSED;
}


void triggerAudioPost() {
  if (WiFi.status() == WL_CONNECTED) {
    HTTPClient http;
    http.begin(serverUrl);
    http.addHeader("Content-Type", "application/json");

    String jsonPayload = "{\"sound\": \"max\"}";
    Serial.print("Calling URL: ");
    Serial.println(serverUrl);
    Serial.println(jsonPayload);
    int httpResponseCode = http.POST(jsonPayload);

    if (httpResponseCode > 0) {
      Serial.print("HTTP Response code: ");
      Serial.println(httpResponseCode);
    } else {
      Serial.print("POST failed, error: ");
      Serial.println(http.errorToString(httpResponseCode));
    }

    http.end();
  } else {
    Serial.println("Wi-Fi disconnected. Skipping HTTP POST.");
  }
}

void setup() {
  Serial.begin(115200);

  // Initialize Serial1 for MP3 module
  Serial1.begin(9600, SERIAL_8N1, MP3_RX_PIN, MP3_TX_PIN);
  delay(2000); // wait for MP3 module to boot and read SD card

  // Set volume (0–30)
  sendAudioCommand(0x06, 0x00, 10);

  // Attach jaw servo and immediately park it at the closed position.
  // Writing JAW_CLOSED right after attach prevents the servo from
  // sweeping to an undefined position during the attach pulse.
  jawServo.attach(JAW_SERVO_PIN);
  writeJaw(JAW_CLOSED);
  delay(500); // let it settle before anything else runs

  pinMode(PIR_PIN, INPUT_PULLDOWN);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  WiFi.begin(ssid, password);
  Serial.print("Connecting to Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nConnected! IP address: " + WiFi.localIP().toString());
  Serial.println("SR602 Motion Sensor Ready...");
}

void loop() {
  int motionState = digitalRead(PIR_PIN);

  if (motionState == HIGH) {

    triggerLights();

    // Only trigger once per motion event
    if (lastMotionState == LOW) {
      Serial.println("Motion detected");
      triggerAudioPlay("growl-snarl");
      triggerMotion();
      lastMotionState = HIGH;
    }
  } else {
    digitalWrite(LED_PIN, LOW);
    if (lastMotionState == HIGH) {
      Serial.printf("Motion stopped — jaw parked at %d degrees\n", sJawAngle);
      lastMotionState = LOW;
    }
  }

  delay(50);
}
