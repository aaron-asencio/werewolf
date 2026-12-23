#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ESP32Servo.h>

// XIAO ESP32-C3 default UART pins: D7 = GPIO20 (RX), D6 = GPIO21 (TX)
#define MP3_RX_PIN D7
#define MP3_TX_PIN D6

// 1. Update with your Wi-Fi credentials
const char* ssid     = "Asen_Guest";
const char* password = "youLikeJazz?";

// 2. Replace with your server's actual local IP address
const char* serverUrl = "http://192.168.68.52:5000/api/audio/play ";

const int PIR_PIN       = D1; // GPIO3  - SR602 PIR output
const int LED_PIN       = D4; // GPIO8  - external LED
const int JAW_SERVO_PIN = D0; // GPIO2  - jaw servo signal
const int MP3_DAC_PIN   = D2; // GPIO4  - DFPlayer DAC_R via voltage divider
const int MP3_BUSY_PIN  = D3; // GPIO5  - DFPlayer BUSY (LOW = playing)

int lastMotionState = LOW;

Servo jawServo;

// ── Jaw angle limits ───────────────────────────────────────────────────────
//   JAW_CLOSED = 70  — hard physical limit, never exceed
//   JAW_OPEN   = 0   — fully open
// All servo writes go through writeJaw() which enforces the clamp.
#define JAW_CLOSED 70
#define JAW_OPEN    0

void writeJaw(int angle) {
  jawServo.write(constrain(angle, JAW_OPEN, JAW_CLOSED));
}

// ── MP3 command helper ─────────────────────────────────────────────────────

void sendAudioCommand(uint8_t command, uint8_t dataHigh, uint8_t dataLow) {
  uint8_t packet[8] = {
    0x7E, 0xFF, 0x06, command, 0x00, dataHigh, dataLow, 0xEF
  };
  Serial1.write(packet, 8);
}

// ── LED fade ───────────────────────────────────────────────────────────────

#define FADE_STEPS 100

void fadeLed(int pin, unsigned long totalMs) {
  unsigned long stepDelay = (totalMs / 2) / FADE_STEPS;
  for (int i = 0; i <= FADE_STEPS; i++) {
    float t = (float)i / FADE_STEPS;
    float e = t * t * (3.0f - 2.0f * t);
    analogWrite(pin, (int)(e * 255));
    delay(stepDelay);
  }
  for (int i = FADE_STEPS; i >= 0; i--) {
    float t = (float)i / FADE_STEPS;
    float e = t * t * (3.0f - 2.0f * t);
    analogWrite(pin, (int)(e * 255));
    delay(stepDelay);
  }
  analogWrite(pin, 0);
}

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

// ── Real-time jaw sync ─────────────────────────────────────────────────────
//
// jawSyncTask runs for the duration of one audio clip. It samples DAC_R
// at ~50 Hz, smooths the signal with a rolling average, and maps amplitude
// to jaw angle (loud = open, quiet = closed). It parks the jaw and clears
// sJawSyncTaskHandle when BUSY goes HIGH (audio finished).
//
// Only one instance runs at a time — triggerAudioPlay() checks the handle
// before spawning a new task.
//
// Tuning knobs:
//   JAW_SYNC_THRESHOLD  ADC value below which the jaw stays closed.
//                       Raise if the jaw chatters during silence (~50–100).
//   JAW_SYNC_ADC_MAX    ADC value that maps to fully open (JAW_OPEN).
//                       Lower = more sensitive. Based on observed peak ~957.
//   JAW_SYNC_SMOOTH     Rolling average window (4–8). Higher = smoother
//                       but slower to respond.
//   JAW_SYNC_INTERVAL   Milliseconds between samples (20 = 50 Hz).

#define JAW_SYNC_THRESHOLD  40
#define JAW_SYNC_ADC_MAX   250
#define JAW_SYNC_SMOOTH      6
#define JAW_SYNC_INTERVAL   20

// Set by triggerAudioPlay, cleared by jawSyncTask on exit.
// NULL means no sync task is currently running.
static TaskHandle_t sJawSyncTaskHandle = NULL;

void jawSyncTask(void* arg) {
  int history[JAW_SYNC_SMOOTH] = {0};
  int histIdx = 0;

  Serial.println("[jaw sync] started");

  while (digitalRead(MP3_BUSY_PIN) == LOW) {
    // Sample into rolling buffer
    history[histIdx] = analogRead(MP3_DAC_PIN);
    histIdx = (histIdx + 1) % JAW_SYNC_SMOOTH;

    // Rolling average
    long sum = 0;
    for (int i = 0; i < JAW_SYNC_SMOOTH; i++) sum += history[i];
    int smoothed = (int)(sum / JAW_SYNC_SMOOTH);

    // Map amplitude to jaw angle: loud = open (small angle)
    int jawAngle;
    if (smoothed < JAW_SYNC_THRESHOLD) {
      jawAngle = JAW_CLOSED;
    } else {
      int clamped = min(smoothed, JAW_SYNC_ADC_MAX);
      float t  = (float)(clamped - JAW_SYNC_THRESHOLD) /
                 (float)(JAW_SYNC_ADC_MAX - JAW_SYNC_THRESHOLD);
      jawAngle = JAW_CLOSED - (int)(t * (JAW_CLOSED - JAW_OPEN));
    }

    writeJaw(jawAngle);
    delay(JAW_SYNC_INTERVAL);
  }

  // Audio finished — park jaw and clear the handle so a new trigger is allowed
  writeJaw(JAW_CLOSED);
  Serial.println("[jaw sync] audio ended, jaw parked closed");
  sJawSyncTaskHandle = NULL;
  vTaskDelete(NULL);
}

// ── Audio playback ─────────────────────────────────────────────────────────

void triggerAudioPlay(const String& soundName) {
  // Block re-entry: if a jaw sync task is still running from a previous
  // trigger, do not play another clip or spawn another task.
  if (sJawSyncTaskHandle != NULL) {
    Serial.println("[audio] skipped — previous clip still playing");
    return;
  }

  uint8_t folder = 1;
  uint8_t track  = 0;

  if      (soundName == "fart")        track = 2;  // /01/002_fart.wav
  else if (soundName == "yawn")        track = 3;  // /01/003_yawn.wav
  else if (soundName == "growl-snarl") track = 9;  // /01/009_wolf-snarls-growls.mp3
  else if (soundName == "max")         track = 5;  // /01/005_maximus.wav
  else {
    Serial.println("Unknown sound name: " + soundName);
    return;
  }

  sendAudioCommand(0x0F, folder, track);
  Serial.println("Playing sound: " + soundName);

  // Give the DFPlayer ~100ms to start playing before reading BUSY,
  // otherwise BUSY may not have gone LOW yet.
  delay(100);

  // Spawn the jaw sync task and store its handle
  xTaskCreate(jawSyncTask, "jawSync", 2048, NULL, 2, &sJawSyncTaskHandle);
}

// ── Servo stall watchdog ───────────────────────────────────────────────────

#define STALL_MULTIPLIER 5

bool moveJawEased(int jawStart, int jawTarget, int steps, int stepDelayMs) {
  unsigned long stallTimeout = (unsigned long)stepDelayMs * STALL_MULTIPLIER;

  for (int i = 1; i <= steps; i++) {
    float t    = (float)i / (float)steps;
    float ease = t * t * (3.0f - 2.0f * t);
    int   angle = (int)(jawStart + ease * (jawTarget - jawStart));

    unsigned long stepStart = millis();
    writeJaw(angle);
    unsigned long elapsed = millis() - stepStart;

    if (elapsed > stallTimeout) {
      Serial.printf(
        "[SERVO ERROR] Stall at step %d/%d angle=%d elapsed=%lums limit=%lums\n",
        i, steps, angle, elapsed, stallTimeout);
      writeJaw(JAW_CLOSED);
      return false;
    }
    delay(stepDelayMs);
  }
  return true;
}

// ── Setup & loop ───────────────────────────────────────────────────────────

void setup() {
  Serial.begin(115200);

  Serial1.begin(9600, SERIAL_8N1, MP3_RX_PIN, MP3_TX_PIN);
  delay(2000); // wait for DFPlayer to boot and read SD card

  sendAudioCommand(0x06, 0x00, 20); // set volume (0–30)

  // Park jaw closed immediately on boot before anything can move it
  jawServo.attach(JAW_SERVO_PIN);
  writeJaw(JAW_CLOSED);
  delay(500);

  pinMode(PIR_PIN,      INPUT_PULLDOWN);
  pinMode(LED_PIN,      OUTPUT);
  pinMode(MP3_BUSY_PIN, INPUT_PULLUP); // BUSY is open-drain
  digitalWrite(LED_PIN, LOW);

  WiFi.begin(ssid, password);
  Serial.print("Connecting to Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nConnected! IP: " + WiFi.localIP().toString());
  Serial.println("Ready.");
}

void loop() {
  int motionState = digitalRead(PIR_PIN);

  if (motionState == HIGH) {
    triggerLights();

    if (lastMotionState == LOW) {
      Serial.println("Motion detected");
      triggerAudioPlay("growl-snarl");
      lastMotionState = HIGH;
    }
  } else {
    digitalWrite(LED_PIN, LOW);
    if (lastMotionState == HIGH) {
      Serial.println("Motion stopped");
      lastMotionState = LOW;
    }
  }

  delay(50);
}
