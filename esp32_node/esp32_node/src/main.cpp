#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <esp_system.h>
#include <math.h>
#include <time.h>
#include "local_secrets.h" // P1-1: untracked per-device API key
#include "p2_durable_outbox.h"
#include "p4_sensor_math.h"
#include "wf_three_math.h" // WASTEFLOW_THREE_HCSR04_V1

// P0 patch for Jurgo001/iot_quanLyRacThai main (original blob: 0191b888...)
// Keep hardware pins, HTTP endpoint and bin fullness thresholds unchanged.
const char* WIFI_SSID = "Wokwi-GUEST";
const char* WIFI_PASS = "";
const char* BACKEND_URL = "http://host.wokwi.internal:8000/api/telemetry";
const char* DEVICE_ID = "ESP32_NODE_01";
const char* BIN_ID = "BIN_01";

const int TRIG_PIN = 5;  // Middle sensor, preserved
const int ECHO_PIN = 18;
const int TRIG_LEFT_PIN = 32;
const int ECHO_LEFT_PIN = 34;
const int TRIG_RIGHT_PIN = 19;
const int ECHO_RIGHT_PIN = 23;
const int ULTRASONIC_TRIG_PINS[3] = {TRIG_LEFT_PIN, TRIG_PIN, TRIG_RIGHT_PIN};
const int ULTRASONIC_ECHO_PINS[3] = {ECHO_LEFT_PIN, ECHO_PIN, ECHO_RIGHT_PIN};
const int LED_GREEN_PIN = 25;
const int LED_YELLOW_PIN = 26;
const int LED_RED_PIN = 27;
const int BTN_PRIO_PIN = 14;
const int SW_FAULT_PIN = 33;
// P4: Real simulated sensor components, not manual hazard toggle switches.
// MPU6050 measures 3-axis acceleration, MQ-2 measures COMBUSTIBLE GAS risk.
// Gas risk is mapped to the backwards-compatible fire_detected API flag;
// it does NOT prove the presence of actual flames or a certified fire alarm.
const uint8_t MPU_ADDR = 0x68;
const int MPU_SDA_PIN = 21;
const int MPU_SCL_PIN = 22;
const int MQ2_DIGITAL_PIN = 13; // MQ2 DOUT active LOW; 5V module needs a level shifter

const float D_EMPTY = 100.0f;
const float D_FULL = 20.0f;
const unsigned long SENSOR_SAMPLE_INTERVAL_MS = 60;
const unsigned long SEND_INTERVAL_MS = 5000;
const unsigned long WIFI_RETRY_INTERVAL_MS = 5000;
const unsigned long HTTP_NEXT_INTERVAL_MS = 200;
const unsigned long HTTP_RETRY_INITIAL_MS = 1000;
const unsigned long HTTP_RETRY_MAX_MS = 60000;
const unsigned long DEBUG_INTERVAL_MS = 2000;
const unsigned long BUTTON_DEBOUNCE_MS = 40;
const unsigned long HAZARD_DEBOUNCE_MS = 80;
const unsigned long MPU_READ_INTERVAL_MS = 200;
const unsigned long MPU_RECONNECT_INTERVAL_MS = 5000;
const int SENSOR_WINDOW = 5;
const int SMOOTH_WINDOW = 3;
DurableOutbox outbox;

uint32_t bootSessionId = 0;
unsigned long msgCounter = 1;
unsigned long lastWifiRetryMs = 0;
unsigned long lastSampleMs = 0;
unsigned long lastTelemetryAttemptMs = 0;
unsigned long lastHttpAttemptMs = 0;
unsigned long lastDebugMs = 0;
bool lastHttpFailed = false;
unsigned long nextRetryDelayMs = HTTP_NEXT_INTERVAL_MS;
uint8_t consecutiveHttpFailures = 0;
bool ntpStarted = false;
bool haveQueuedTelemetry = false;
float lastQueuedFill = -1.0f;
String lastQueuedSensorStatus = "";

// Independent temporal filters for each ultrasonic zone (left, center, right).
float samples[3][SENSOR_WINDOW] = {};
int samplePos[3] = {0,0,0};
int sampleCount[3] = {0,0,0};
float sensorDistanceCm[3] = {-1.0f,-1.0f,-1.0f};
float medianHistory[3][SMOOTH_WINDOW] = {};
int smoothPos[3] = {0,0,0};
int smoothCount[3] = {0,0,0};
uint8_t nextSensorIndex = 0;
float distanceCm = -1.0f;
float lastMedianCm = -1.0f;
float fillPercent = -1.0f;
String sensorStatus = "SENSOR_ERROR";
bool readingReady = false;

struct DebouncedHazard {
  int pin;
  int raw;
  bool active;
  unsigned long rawChangedMs;
  explicit DebouncedHazard(int inputPin)
      : pin(inputPin), raw(HIGH), active(false), rawChangedMs(0) {}
};
DebouncedHazard gasAlarm(MQ2_DIGITAL_PIN);
TiltAlarmState tiltAlarm;
bool mpuAvailable = false;
unsigned long lastMpuReadMs = 0;
unsigned long lastMpuRetryMs = 0;
float lastTiltAngleDeg = -1.0f;
bool tiltDetected = false;
bool fireDetected = false;

int lastRawButton = HIGH;
int stableButton = HIGH;
unsigned long lastButtonChangeMs = 0;

// WASTEFLOW_PRIORITY_LED_V1: two NON-BLOCKING flashes of the existing green LED.
// The signal confirms local queue acceptance, NOT backend delivery/approval.
// Start dark even if green was already steadily lit for a normal bin.
const unsigned long PRIORITY_LED_FEEDBACK_MS = 620UL;
unsigned long priorityLedStartedMs = 0;
bool priorityLedPending = false;

bool priorityLedFeedbackActive(unsigned long now) {
  if (!priorityLedPending) return false;
  if ((unsigned long)(now - priorityLedStartedMs) >= PRIORITY_LED_FEEDBACK_MS) {
    priorityLedPending = false;
    return false;
  }
  return true;
}

void updateLocalLeds(float fill, const String& status) {
  // Safety alarms take visual precedence over normal fill-level LEDs.
  if (fireDetected) {
    digitalWrite(LED_GREEN_PIN, LOW);
    digitalWrite(LED_YELLOW_PIN, LOW);
    digitalWrite(LED_RED_PIN, (millis() / 180) % 2 ? HIGH : LOW);
    return;
  }
  if (tiltDetected) {
    digitalWrite(LED_GREEN_PIN, LOW);
    digitalWrite(LED_RED_PIN, LOW);
    digitalWrite(LED_YELLOW_PIN, (millis() / 300) % 2 ? HIGH : LOW);
    return;
  }
  if (status != "OK") {
    digitalWrite(LED_GREEN_PIN, LOW);
    digitalWrite(LED_YELLOW_PIN, LOW);
    digitalWrite(LED_RED_PIN, (millis() / 300) % 2 ? HIGH : LOW);
    return;
  }
  // Preserve the yellow/red fullness LEDs. Only green gives confirmation.
  // Fire, tilt and sensor-error alarms above always override this feedback.
  const unsigned long now = millis();
  if (priorityLedFeedbackActive(now)) {
    const unsigned long elapsed = (unsigned long)(now - priorityLedStartedMs);
    // OFF 100ms, ON 150ms, OFF 120ms, ON 150ms, OFF 100ms.
    const bool greenPulse = (elapsed >= 100UL && elapsed < 250UL) ||
                            (elapsed >= 370UL && elapsed < 520UL);
    digitalWrite(LED_GREEN_PIN, greenPulse ? HIGH : LOW);
  } else {
    digitalWrite(LED_GREEN_PIN, fill < 60.0f ? HIGH : LOW);
  }
  digitalWrite(LED_YELLOW_PIN, fill >= 60.0f && fill < 80.0f ? HIGH : LOW);
  digitalWrite(LED_RED_PIN, fill >= 80.0f ? HIGH : LOW);
}


float readSingleDistanceCm(int trigPin, int echoPin) {
  if (digitalRead(SW_FAULT_PIN) == LOW) {
    return -1.0f;
  }

  digitalWrite(trigPin, LOW);
  delayMicroseconds(2);
  digitalWrite(trigPin, HIGH);
  delayMicroseconds(10);
  digitalWrite(trigPin, LOW);

  unsigned long duration = pulseIn(echoPin, HIGH, 30000);

  if (duration == 0) {
    return -1.0f;
  }

  float distance = (duration * 0.0343f) / 2.0f;

  return (distance >= 2.0f && distance <= 400.0f)
             ? distance
             : -1.0f;
}


float calculateFillPercent(float distance) {
  float percent = (D_EMPTY - distance) * 100.0f / (D_EMPTY - D_FULL);
  if (percent < 0.0f) percent = 0.0f;
  if (percent > 100.0f) percent = 100.0f;
  return roundf(percent * 10.0f) / 10.0f;
}

// Sequential trigger (60ms apart) prevents cross-talk between nearby sensors.
// Each of 3 sensors has 5-sample median and 3-median moving average.
void sampleSensor(unsigned long now) {
  if (now - lastSampleMs < SENSOR_SAMPLE_INTERVAL_MS) return;
  lastSampleMs = now;
  const int s = nextSensorIndex;
  nextSensorIndex = (nextSensorIndex + 1) % 3;
  samples[s][samplePos[s]] = readSingleDistanceCm(ULTRASONIC_TRIG_PINS[s], ULTRASONIC_ECHO_PINS[s]);
  samplePos[s] = (samplePos[s] + 1) % SENSOR_WINDOW;
  if (sampleCount[s] < SENSOR_WINDOW) ++sampleCount[s];
  if (sampleCount[s] == SENSOR_WINDOW) {
    float valid[SENSOR_WINDOW] = {};
    int n = 0;
    for (int i=0; i<SENSOR_WINDOW; ++i)
      if (samples[s][i] > 0.0f) valid[n++] = samples[s][i];
    if (n < 3) {
      sensorDistanceCm[s] = -1.0f;
      smoothPos[s] = 0; smoothCount[s] = 0;
    } else {
      for (int i=0; i<n; ++i)
        for (int j=i+1; j<n; ++j)
          if (valid[j] < valid[i]) { float tmp=valid[i]; valid[i]=valid[j]; valid[j]=tmp; }
      const float med = valid[n/2];
      if (s == 1) lastMedianCm = med;
      medianHistory[s][smoothPos[s]] = med;
      smoothPos[s] = (smoothPos[s] + 1) % SMOOTH_WINDOW;
      if (smoothCount[s] < SMOOTH_WINDOW) ++smoothCount[s];
      float total=0.0f;
      for (int i=0; i<smoothCount[s]; ++i) total += medianHistory[s][i];
      sensorDistanceCm[s] = total / smoothCount[s];
    }
  }
  if (sampleCount[0] < SENSOR_WINDOW || sampleCount[1] < SENSOR_WINDOW ||
      sampleCount[2] < SENSOR_WINDOW) return;
  readingReady = true;
  const WfSpatialAggregate agg = wfAggregate(sensorDistanceCm);
  distanceCm = agg.distanceCm;
  fillPercent = agg.fillPercent;
  sensorStatus = agg.validCount >= 2 ? "OK" : "SENSOR_ERROR";
}

bool buttonPressedOnce(unsigned long now) {
  int raw = digitalRead(BTN_PRIO_PIN);
  if (raw != lastRawButton) {
    lastRawButton = raw;
    lastButtonChangeMs = now;
  }
  if (now - lastButtonChangeMs >= BUTTON_DEBOUNCE_MS && raw != stableButton) {
    stableButton = raw;
    return stableButton == LOW;
  }
  return false;
}

bool updateHazardSwitch(DebouncedHazard& sensor, unsigned long now) {
  int current = digitalRead(sensor.pin);
  if (current != sensor.raw) {
    sensor.raw = current;
    sensor.rawChangedMs = now;
  }
  const bool newActive = (current == LOW);
  if (now - sensor.rawChangedMs >= HAZARD_DEBOUNCE_MS && newActive != sensor.active) {
    sensor.active = newActive;
    return true;
  }
  return false;
}

bool initMpu6050() {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x6B); // PWR_MGMT_1: exit sleep mode
  Wire.write(0x00);
  if (Wire.endTransmission() != 0) return false;
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x1C); // ACCEL_CONFIG: +/-2g = 16384 LSB/g
  Wire.write(0x00);
  return Wire.endTransmission() == 0;
}

bool readMpuAngleDegrees(float& degrees) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x3B); // ACCEL_XOUT_H..ACCEL_ZOUT_L
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(MPU_ADDR, (uint8_t)6, (uint8_t)true) != 6) return false;
  int16_t rawX = (int16_t)((Wire.read() << 8) | Wire.read());
  int16_t rawY = (int16_t)((Wire.read() << 8) | Wire.read());
  int16_t rawZ = (int16_t)((Wire.read() << 8) | Wire.read());
  return gravityTiltDegrees((float)rawX, (float)rawY, (float)rawZ, degrees);
}

bool updateMpuTilt(unsigned long now) {
  if (!mpuAvailable) {
    if (lastMpuRetryMs != 0 && now - lastMpuRetryMs < MPU_RECONNECT_INTERVAL_MS) return false;
    lastMpuRetryMs = now;
    mpuAvailable = initMpu6050();
    Serial.println(mpuAvailable ? "[MPU] MPU6050 OK (I2C 0x68)" : "[MPU] Not found; retry after 5s");
    if (!mpuAvailable) return false;
    // A newly attached sensor must first provide stable gravity samples.
    tiltAlarm.reset();
    tiltDetected = false;
  }
  if (now - lastMpuReadMs < MPU_READ_INTERVAL_MS) return false;
  lastMpuReadMs = now;
  float angle = 0.0f;
  if (!readMpuAngleDegrees(angle)) {
    mpuAvailable = false;
    lastMpuRetryMs = now;
    Serial.println("[MPU] Read failed; hold last state until sensor reconnect");
    return false;
  }
  lastTiltAngleDeg = angle;
  bool changed = tiltAlarm.update(angle, now);
  tiltDetected = tiltAlarm.active;
  return changed;
}

void maintainWifi(unsigned long now) {
  if (WiFi.status() == WL_CONNECTED) {
    // NTP is optional: captured_at_unix=0 is used until valid UTC is known.
    if (!ntpStarted) {
      configTime(0, 0, "pool.ntp.org", "time.google.com");
      ntpStarted = true;
    }
    return;
  }
  if (outbox.count() > 0) outbox.markOffline();
  if (now - lastWifiRetryMs >= WIFI_RETRY_INTERVAL_MS) {
    lastWifiRetryMs = now;
    Serial.println("[WIFI] Chua ket noi, thu reconnect khong chan loop...");
    WiFi.reconnect();
  }
}

String messageIdFor(const EdgeTelemetryRecord& record) {
  return String(BIN_ID) + "_MSG_" + String((unsigned long)record.bootId, HEX) + "_" + String((unsigned long)record.sequence);
}

String buildJsonPayload(const EdgeTelemetryRecord& rec) {
  String messageId = messageIdFor(rec);
  bool sensorError = (rec.flags & QF_SENSOR_ERROR) != 0;
  String payload = "{";
  payload += "\"device_id\":\"" + String(DEVICE_ID) + "\",";
  payload += "\"bin_id\":\"" + String(BIN_ID) + "\",";
  payload += "\"message_id\":\"" + messageId + "\",";
  payload += "\"measured_at\":" + String((unsigned long)rec.uptimeSeconds) + ",";
  if (rec.capturedAtUnix != 0) {
    payload += "\"captured_at_unix\":" + String((unsigned long)rec.capturedAtUnix) + ",";
  }
  payload += "\"distance_cm\":" + String(rec.distanceDeciCm / 10.0f, 1) + ",";
  payload += "\"fill_percent\":" + String(rec.fillDeciPercent / 10.0f, 1) + ",";
  payload += "\"sensor_status\":\"" + String(sensorError ? "SENSOR_ERROR" : "OK") + "\",";
  payload += "\"is_priority\":" + String((rec.flags & QF_PRIORITY) ? "true" : "false") + ",";
  payload += "\"tilt_detected\":" + String((rec.flags & QF_TILT) ? "true" : "false") + ",";
  payload += "\"fire_detected\":" + String((rec.flags & QF_FIRE) ? "true" : "false");
  if (rec.reserved == 1) {
    payload += ",\"ultrasonic_cm\":[" + String(rec.leftDeciCm / 10.0f, 1) + "," +
               String(rec.centerDeciCm / 10.0f, 1) + "," +
               String(rec.rightDeciCm / 10.0f, 1) + "]";
  }
  payload += "}";
  return payload;
}

bool enqueueTelemetry(bool priority, bool hazardTransition, unsigned long now) {
  // Hardware emergency priority remains manually latched in backend; alarms
  // never silently override is_priority or the P1 route business rules.
  const bool urgent = priority || hazardTransition;
  EdgeTelemetryRecord record = {};
  record.bootId = bootSessionId;
  record.sequence = (uint32_t)msgCounter++;
  record.uptimeSeconds = (uint32_t)(now / 1000);
  time_t utc = time(nullptr);
  record.capturedAtUnix = (utc >= (time_t)1609459200 && (uint64_t)utc <= UINT32_MAX)
                              ? (uint32_t)utc : 0;
  record.distanceDeciCm = (int16_t)lroundf(distanceCm * 10.0f);
  record.fillDeciPercent = (int16_t)lroundf(fillPercent * 10.0f);
  // Version-2 outbox persists all three distances for offline replay.
  record.reserved = 1; // modern three-zone record; reserved=0 is legacy v1.
  record.leftDeciCm = sensorDistanceCm[0] >= 0 ? (int16_t)lroundf(sensorDistanceCm[0]*10.0f) : -10;
  record.centerDeciCm = sensorDistanceCm[1] >= 0 ? (int16_t)lroundf(sensorDistanceCm[1]*10.0f) : -10;
  record.rightDeciCm = sensorDistanceCm[2] >= 0 ? (int16_t)lroundf(sensorDistanceCm[2]*10.0f) : -10;
  record.flags = (sensorStatus == "SENSOR_ERROR" ? QF_SENSOR_ERROR : 0) |
                 (priority ? QF_PRIORITY : 0) |
                 (tiltDetected ? QF_TILT : 0) |
                 (fireDetected ? QF_FIRE : 0) |
                 (urgent ? QF_URGENT : 0);
  // When offline, every accepted record goes to NVS. When online, only
  // transitions/priority persist immediately, avoiding frequent flash writes.
  const bool durable = urgent || lastHttpFailed || WiFi.status() != WL_CONNECTED;
  if (!outbox.enqueue(record, durable)) return false;
  if (priority) Serial.println("[PRIORITY] Nhan nut khan cap tai thung! Da xep hang ban tin uu tien.");
  Serial.printf("[QUEUE] %s | waiting=%u NVS=%d\n", messageIdFor(record).c_str(),
                (unsigned)outbox.count(), outbox.hasPersistentBacklog());
  return true;
}

// Minimal JSON string-field extractor for the exact server ACK contract.
// JSON-escaped chars cannot occur inside generated message_id/status values.
String readAckString(const String& body, const char* field) {
  String needle = String("\"") + field + "\"";
  int p = body.indexOf(needle);
  if (p < 0) return "";
  p = body.indexOf(':', p + needle.length());
  if (p < 0) return "";
  ++p;
  while (p < body.length() && (body[p] == ' ' || body[p] == '\t' || body[p] == '\n')) ++p;
  if (p >= body.length() || body[p++] != '"') return "";
  int stop = body.indexOf('"', p);
  if (stop < 0) return "";
  return body.substring(p, stop);
}

bool sendTelemetryToBackend(const String& payload, const String& expectedId) {
  if (WiFi.status() != WL_CONNECTED) return false;
  HTTPClient http;
  if (!http.begin(BACKEND_URL)) return false;
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-API-Key", DEVICE_API_KEY);
  http.setTimeout(1500);
  int code = http.POST(payload);
  if (code >= 200 && code < 300) {
    String response = http.getString();
    String responseId = readAckString(response, "message_id");
    String status = readAckString(response, "status");
    bool acknowledged = responseId == expectedId &&
      (status == "accepted" || status == "duplicate_ignored" || status == "sensor_error_logged");
    if (acknowledged) {
      Serial.printf("[ACK] HTTP %d id=%s status=%s\n", code, responseId.c_str(), status.c_str());
    } else {
      Serial.printf("[HTTP] HTTP %d but wrong/missing ACK; keep %s\n", code, expectedId.c_str());
    }
    http.end();
    return acknowledged;
  }
  Serial.printf("[HTTP] loi code=%d; giu nguyen message_id de retry\n", code);
  http.end();
  return false;
}

void flushOutbox(unsigned long now) {
  EdgeTelemetryRecord oldest = {};
  if (!outbox.peek(oldest) || WiFi.status() != WL_CONNECTED) return;
  if (now - lastHttpAttemptMs < nextRetryDelayMs) return;
  lastHttpAttemptMs = now;
  String firstId = messageIdFor(oldest);
  bool sent = sendTelemetryToBackend(buildJsonPayload(oldest), firstId);
  lastHttpFailed = !sent;
  if (sent) {
    Serial.println("[QUEUE] Da nhan ACK: " + firstId);
    outbox.removeAcknowledgedFront();
    if ((oldest.flags & QF_PRIORITY) != 0) {
      Serial.println("[PRIORITY_ACK] Backend ACKed priority message; Admin review is separate");
    }
    consecutiveHttpFailures = 0;
    nextRetryDelayMs = HTTP_NEXT_INTERVAL_MS;
  } else {
    outbox.markOffline();
    if (consecutiveHttpFailures < 7) ++consecutiveHttpFailures;
    unsigned long exponentialMs = HTTP_RETRY_INITIAL_MS << (consecutiveHttpFailures - 1);
    if (exponentialMs > HTTP_RETRY_MAX_MS) exponentialMs = HTTP_RETRY_MAX_MS;
    nextRetryDelayMs = exponentialMs + (esp_random() % 400);
    Serial.printf("[RETRY] after %lu ms; pending=%u\n", nextRetryDelayMs, (unsigned)outbox.count());
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  pinMode(TRIG_LEFT_PIN, OUTPUT); pinMode(ECHO_LEFT_PIN, INPUT);
  pinMode(TRIG_RIGHT_PIN, OUTPUT); pinMode(ECHO_RIGHT_PIN, INPUT);
  pinMode(LED_GREEN_PIN, OUTPUT);
  pinMode(LED_YELLOW_PIN, OUTPUT);
  pinMode(LED_RED_PIN, OUTPUT);
  pinMode(BTN_PRIO_PIN, INPUT_PULLUP);
  pinMode(SW_FAULT_PIN, INPUT_PULLUP);
  pinMode(MQ2_DIGITAL_PIN, INPUT); // MQ-2 DOUT drives logic; LOW = gas exceeded threshold
  Wire.begin(MPU_SDA_PIN, MPU_SCL_PIN);
  outbox.begin();  // Restore power-loss-safe backlog before networking.
  bootSessionId = esp_random();
  Serial.println("=== SMART WASTE IoT - P4: MPU6050 + MQ2, P2 outbox, P3 backend ===");
  Serial.printf("[BOOT] session=%08lx sw_fault=%d\n", (unsigned long)bootSessionId, digitalRead(SW_FAULT_PIN));
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  // No blocking while(WiFi.status()!=WL_CONNECTED) here.
}

void loop() {
  unsigned long now = millis();
  maintainWifi(now);
  bool priorityEvent = buttonPressedOnce(now);
  bool hazardChanged = updateMpuTilt(now);
  hazardChanged = updateHazardSwitch(gasAlarm, now) || hazardChanged;
  fireDetected = gasAlarm.active;
  if (hazardChanged) {
    Serial.printf("[HAZARD] TILT=%d (angle=%.1f deg) GAS_FIRE_RISK=%d (MQ2_DOUT=%d)\n",
                  tiltDetected, lastTiltAngleDeg, fireDetected, digitalRead(MQ2_DIGITAL_PIN));
  }
  sampleSensor(now);
  // [SPATIAL] debug remains separate from P2 queue, which stays 24 slots.

  bool periodic = now - lastTelemetryAttemptMs >= SEND_INTERVAL_MS;
  bool fillChanged = readingReady && sensorStatus == "OK" &&
       (lastQueuedFill < 0.0f || fabsf(fillPercent - lastQueuedFill) >= 10.0f);
  bool statusChanged = readingReady && sensorStatus != lastQueuedSensorStatus;
  if (priorityEvent || hazardChanged || (readingReady && (!haveQueuedTelemetry || periodic || fillChanged || statusChanged))) {
    // Avoid tight-loop retries when queue is full and network is down.
    lastTelemetryAttemptMs = now;
    bool added = enqueueTelemetry(priorityEvent, hazardChanged, now);
    if (added) {
      haveQueuedTelemetry = true;
      lastQueuedSensorStatus = sensorStatus;
      if (sensorStatus == "OK") lastQueuedFill = fillPercent;
      if (priorityEvent) {
        priorityLedStartedMs = millis();
        priorityLedPending = true;
        Serial.println("[PRIORITY_LED] Queued OK: green LED blinks twice (local confirmation only)");
      }
    } else if (priorityEvent) {
      Serial.println("[PRIORITY_LED] No green feedback: priority message could not be queued");
    }
  }

  // The state machine must update after enqueue, so feedback starts immediately.
  updateLocalLeds(fillPercent, sensorStatus);

  if (now - lastDebugMs >= DEBUG_INTERVAL_MS) {
    lastDebugMs = now;
    const WfSpatialAggregate dbg = wfAggregate(sensorDistanceCm);
    Serial.printf("[SPATIAL] Left=%.1f Center=%.1f Right=%.1f cm valid=%u spread=%.1f%% review=%d\n",
                  sensorDistanceCm[0],sensorDistanceCm[1],sensorDistanceCm[2],
                  (unsigned)dbg.validCount, dbg.spreadPercent, dbg.reviewRequired);
    Serial.printf("[SENSOR] sw_fault=%d median=%.1f dist_sma=%.1f cm fill=%.1f%% status=%s tilt=%d angle=%.1f deg gas_risk=%d queue=%d WiFi=%d\n",
                  digitalRead(SW_FAULT_PIN), lastMedianCm, distanceCm, fillPercent,
                  sensorStatus.c_str(), tiltDetected, lastTiltAngleDeg, fireDetected,
                  (int)outbox.count(), WiFi.status() == WL_CONNECTED);
  }
  // HTTP POST may block up to 1.5s, longer than the LED pulses.
  // Defer it for ~620ms while a normal-bin feedback is being displayed.
  // Safety alarms still take precedence and allow immediate transmission.
  const bool ledBusy = priorityLedFeedbackActive(millis());
  if (!ledBusy || fireDetected || tiltDetected || sensorStatus != "OK") {
    flushOutbox(millis());
  }
  // HTTPClient POST can still block for up to its timeout (1.5 s); not hard real-time.
}
