/*
  Smart Exam Desk - NodeMCU Firmware (Step 1)
  Board: NodeMCU 1.0 (ESP-12E Module) / ESP8266

  Reads PIR, HC-SR04, IR, and sound sensor, converts them into
  "events", and publishes those events to an MQTT broker (Mosquitto)
  running on your laptop.

  Sensor polarities (confirmed on your hardware):
    PIR   : 1 = motion,          0 = clear        (active high)
    IR    : 0 = object detected,  1 = clear        (active low -> inverted below)
    Sound : 1 = sound pulse,      0 = quiet        (brief pulses -> latched)
    HC-SR04: distance in cm; "leaning" = distance drops below LEAN_NEAR_CM

  Wiring (same pin table as before):
    PIR    OUT -> D5 (GPIO14),  VCC 5V
    HC-SR04 TRIG -> D1 (GPIO5), ECHO -> D2 (GPIO4) via 1k/2k divider, VCC 5V
    IR     DO  -> D7 (GPIO13),  VCC 3.3V
    Sound  DO  -> D6 (GPIO12),  VCC 3.3V
    All GND common with NodeMCU GND.

  Requires library: "PubSubClient" by Nick O'Leary
    (Arduino IDE -> Library Manager -> search PubSubClient -> Install)

  MQTT topics published:
    exam/desk01/event   -> one message each time something triggers
    exam/desk01/status  -> telemetry every 2s (live sensor snapshot)
*/

#include <ESP8266WiFi.h>
#include <PubSubClient.h>

// ============ FILL THESE IN ============
const char* WIFI_SSID     = "iPhone";      // 2.4 GHz network only
const char* WIFI_PASSWORD = "Jishan00";
const char* MQTT_BROKER   = "172.20.10.2";       // your laptop's IPv4 (from ipconfig)
const int   MQTT_PORT     = 1883;
#define     DESK_ID         "01"
// =======================================

// Pins
#define PIR_PIN    14   // D5
#define TRIG_PIN   5    // D1
#define ECHO_PIN   4    // D2
#define IR_PIN     13   // D7
#define SOUND_PIN  12   // D6

// Tuning (adjust after watching the status telemetry)
const long LEAN_NEAR_CM      = 30;   // closer than this = "leaning in"
const long LEAN_FAR_CM       = 38;   // must go back past this to clear (hysteresis)
const unsigned long SOUND_COOLDOWN_MS = 1500; // min gap between sound events
const unsigned long EDGE_DEBOUNCE_MS  = 200;
const unsigned long DIST_INTERVAL_MS  = 300;
const unsigned long STATUS_INTERVAL_MS = 2000;

WiFiClient espClient;
PubSubClient client(espClient);

char topicEvent[40];
char topicStatus[40];
const char* clientId = "espDesk" DESK_ID;

// State
int  lastPir = 0, lastIr = 0;
bool nearState = false;
int  soundInWindow = 0;
long lastDistance = -1;
unsigned long lastPirChange = 0, lastIrChange = 0, lastSoundEvent = 0;
unsigned long lastDistTime = 0, lastStatusTime = 0;

long readDistanceCM() {
  digitalWrite(TRIG_PIN, LOW);  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH); delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);
  long duration = pulseIn(ECHO_PIN, HIGH, 30000); // 30ms timeout
  if (duration == 0) return -1;
  return duration * 0.0343 / 2;
}

void publishEvent(const char* type, int state) {
  char payload[128];
  snprintf(payload, sizeof(payload),
    "{\"desk\":\"%s\",\"type\":\"%s\",\"state\":%d,\"t\":%lu}",
    DESK_ID, type, state, millis());
  client.publish(topicEvent, payload);
  Serial.print("EVENT  -> "); Serial.println(payload);
}

void publishStatus() {
  char payload[160];
  snprintf(payload, sizeof(payload),
    "{\"desk\":\"%s\",\"pir\":%d,\"dist_cm\":%ld,\"ir\":%d,\"sound\":%d,\"t\":%lu}",
    DESK_ID, lastPir, lastDistance, (lastIr), soundInWindow, millis());
  client.publish(topicStatus, payload);
  Serial.print("STATUS -> "); Serial.println(payload);
}

void setupWifi() {
  Serial.print("Connecting to WiFi: "); Serial.println(WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(400); Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("\nWiFi connected. NodeMCU IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\nWiFi FAILED - check SSID/password and that it is 2.4 GHz.");
  }
}

void ensureMqtt() {
  if (client.connected()) return;
  static unsigned long lastTry = 0;
  if (millis() - lastTry < 2000) return;
  lastTry = millis();
  Serial.print("Connecting MQTT broker "); Serial.print(MQTT_BROKER); Serial.print(" ... ");
  if (client.connect(clientId)) {
    Serial.println("connected");
    client.publish(topicStatus, "{\"desk\":\"" DESK_ID "\",\"info\":\"online\"}");
  } else {
    Serial.print("failed, rc="); Serial.print(client.state());
    Serial.println("  (is mosquitto running with allow_anonymous + listener 0.0.0.0? firewall open?)");
  }
}

void setup() {
  Serial.begin(115200);
  delay(300);

  pinMode(PIR_PIN, INPUT);
  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  pinMode(IR_PIN, INPUT);
  pinMode(SOUND_PIN, INPUT);
  digitalWrite(TRIG_PIN, LOW);

  snprintf(topicEvent,  sizeof(topicEvent),  "exam/desk%s/event",  DESK_ID);
  snprintf(topicStatus, sizeof(topicStatus), "exam/desk%s/status", DESK_ID);

  Serial.println("\n=== Smart Exam Desk - NodeMCU Firmware ===");
  setupWifi();
  client.setServer(MQTT_BROKER, MQTT_PORT);
  client.setBufferSize(256);

  Serial.println("Note: PIR may false-trigger for the first ~60s while it settles.\n");

  lastPir = digitalRead(PIR_PIN);
  lastIr  = (digitalRead(IR_PIN) == LOW) ? 1 : 0; // 1 = object present
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) { setupWifi(); return; }
  ensureMqtt();
  client.loop();

  unsigned long now = millis();

  // --- Sound: sample every loop to catch brief pulses ---
  if (digitalRead(SOUND_PIN) == HIGH) {
    soundInWindow = 1;
    if (now - lastSoundEvent > SOUND_COOLDOWN_MS) {
      publishEvent("sound", 1);
      lastSoundEvent = now;
    }
  }

  // --- PIR: report on state change (motion start / motion end) ---
  int pir = digitalRead(PIR_PIN);
  if (pir != lastPir && now - lastPirChange > EDGE_DEBOUNCE_MS) {
    publishEvent("motion", pir);
    lastPir = pir;
    lastPirChange = now;
  }

  // --- IR: invert (0 = object). Report on change ---
  int irObject = (digitalRead(IR_PIN) == LOW) ? 1 : 0;
  if (irObject != lastIr && now - lastIrChange > EDGE_DEBOUNCE_MS) {
    publishEvent("object", irObject);
    lastIr = irObject;
    lastIrChange = now;
  }

  // --- Distance: measure periodically, flag leaning with hysteresis ---
  if (now - lastDistTime >= DIST_INTERVAL_MS) {
    lastDistTime = now;
    lastDistance = readDistanceCM();
    if (lastDistance > 0) {
      if (!nearState && lastDistance < LEAN_NEAR_CM) {
        nearState = true;  publishEvent("lean", 1);
      } else if (nearState && lastDistance > LEAN_FAR_CM) {
        nearState = false; publishEvent("lean", 0);
      }
    }
  }

  // --- Telemetry snapshot every 2s ---
  if (now - lastStatusTime >= STATUS_INTERVAL_MS) {
    lastStatusTime = now;
    if (client.connected()) publishStatus();
    soundInWindow = 0; // reset window
  }
}
