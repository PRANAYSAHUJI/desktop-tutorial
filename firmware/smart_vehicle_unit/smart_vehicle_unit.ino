/*
  Smart Vehicle Sensor Unit - ESP32 prototype firmware
  Detects: over-speeding, no seat belt, no helmet, alcohol, tampering.
  Sends violation records to the RTO cloud server (HTTP POST, JSON).

  Libraries (Arduino Library Manager): TinyGPSPlus, ArduinoJson
  Prototype uses Wi-Fi/hotspot. For the 4G module (SIM800/A7670) swap the
  sendRecord() transport for TinyGSM + HTTP; the rest stays the same.
*/
#include <WiFi.h>
#include <HTTPClient.h>
#include <TinyGPSPlus.h>
#include <ArduinoJson.h>

// ---------- CONFIG ----------
const char* WIFI_SSID   = "YOUR_WIFI";
const char* WIFI_PASS   = "YOUR_PASSWORD";
const char* SERVER_URL  = "http://YOUR_SERVER_IP:5000/api/violations";
const char* VEHICLE_REG = "KA01AB1234";     // linked registration number
const bool  IS_TWO_WHEELER = false;         // true: check helmet, false: check seat belt

// ---------- PINS ----------
#define GPS_RX     16   // ESP32 RX2 <- GPS TX
#define GPS_TX     17   // ESP32 TX2 -> GPS RX
#define PIN_ALCOHOL 34  // MQ-3 analog (ADC1)
#define PIN_BELT    25  // LOW = fastened (switch to GND)
#define PIN_HELMET  26  // LOW = helmet worn
#define PIN_TAMPER  27  // LOW = enclosure opened / unit removed
#define PIN_RELAY   32  // HIGH = block ignition
#define PIN_BUZZER  33

// ---------- THRESHOLDS ----------
const int   ALCOHOL_ADC_LIMIT   = 1800;  // calibrate your MQ-3 (0-4095)
const float DEFAULT_SPEED_LIMIT = 60.0;  // km/h
const unsigned long MIN_REPEAT_MS = 60000; // don't re-report same violation within 1 min
const unsigned long SETTLE_MS     = 3000;  // violation must persist 3 s (reduces false hits)

// Speed zones: centre lat, lon, radius (m), limit (km/h)
struct Zone { double lat, lon; double radius; float limit; const char* name; };
Zone ZONES[] = {
  {12.9716, 77.5946, 300, 30, "School zone"},
  {12.9352, 77.6245, 250, 30, "Hospital zone"},
};
const int ZONE_COUNT = sizeof(ZONES) / sizeof(ZONES[0]);

// ---------- STATE ----------
TinyGPSPlus gps;
HardwareSerial gpsSerial(2);
volatile bool tamperFlag = false;

struct Record { char type[16]; double lat, lon; float speed; unsigned long ts; };
const int QUEUE_SIZE = 20;               // offline buffer (RAM; use flash for production)
Record queue_[QUEUE_SIZE];
int qHead = 0, qCount = 0;

struct Tracker { unsigned long since = 0; unsigned long lastSent = 0; };
Tracker tSpeed, tBelt, tHelmet, tAlcohol;

void IRAM_ATTR onTamper() { tamperFlag = true; }

// ---------- HELPERS ----------
float currentSpeedLimit() {
  if (!gps.location.isValid()) return DEFAULT_SPEED_LIMIT;
  for (int i = 0; i < ZONE_COUNT; i++) {
    double d = TinyGPSPlus::distanceBetween(gps.location.lat(), gps.location.lng(),
                                            ZONES[i].lat, ZONES[i].lon);
    if (d <= ZONES[i].radius) return ZONES[i].limit;
  }
  return DEFAULT_SPEED_LIMIT;
}

void beep(int ms) { digitalWrite(PIN_BUZZER, HIGH); delay(ms); digitalWrite(PIN_BUZZER, LOW); }

void enqueue(const char* type) {
  if (qCount == QUEUE_SIZE) { qHead = (qHead + 1) % QUEUE_SIZE; qCount--; } // drop oldest
  Record &r = queue_[(qHead + qCount) % QUEUE_SIZE];
  strncpy(r.type, type, sizeof(r.type) - 1); r.type[sizeof(r.type) - 1] = 0;
  r.lat   = gps.location.isValid() ? gps.location.lat() : 0;
  r.lon   = gps.location.isValid() ? gps.location.lng() : 0;
  r.speed = gps.speed.isValid() ? gps.speed.kmph() : 0;
  r.ts    = millis();
  qCount++;
  // Production: also trigger ESP32-CAM to save a clip and upload it with this record.
}

bool sendRecord(const Record &r) {
  if (WiFi.status() != WL_CONNECTED) return false;
  StaticJsonDocument<256> doc;
  doc["vehicle_reg"] = VEHICLE_REG;
  doc["violation"]   = r.type;
  doc["lat"]         = r.lat;
  doc["lon"]         = r.lon;
  doc["speed_kmph"]  = r.speed;
  doc["age_ms"]      = millis() - r.ts;     // how old the event is (server back-dates it)
  String body; serializeJson(doc, body);
  HTTPClient http;
  http.begin(SERVER_URL);
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(body);
  http.end();
  return code >= 200 && code < 300;
}

void flushQueue() {
  while (qCount > 0) {
    if (!sendRecord(queue_[qHead])) return;  // no network: keep and retry later
    qHead = (qHead + 1) % QUEUE_SIZE; qCount--;
  }
}

// Report a condition once it persists for SETTLE_MS, then at most once per MIN_REPEAT_MS.
void check(bool violating, Tracker &t, const char* type) {
  unsigned long now = millis();
  if (!violating) { t.since = 0; return; }
  if (t.since == 0) t.since = now;
  if (now - t.since >= SETTLE_MS && (t.lastSent == 0 || now - t.lastSent >= MIN_REPEAT_MS)) {
    beep(300);
    enqueue(type);
    t.lastSent = now;
  }
}

// ---------- SETUP / LOOP ----------
void setup() {
  Serial.begin(115200);
  gpsSerial.begin(9600, SERIAL_8N1, GPS_RX, GPS_TX);
  pinMode(PIN_BELT, INPUT_PULLUP);
  pinMode(PIN_HELMET, INPUT_PULLUP);
  pinMode(PIN_TAMPER, INPUT_PULLUP);
  pinMode(PIN_RELAY, OUTPUT);   digitalWrite(PIN_RELAY, LOW);
  pinMode(PIN_BUZZER, OUTPUT);  digitalWrite(PIN_BUZZER, LOW);
  attachInterrupt(digitalPinToInterrupt(PIN_TAMPER), onTamper, FALLING);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.println("Smart vehicle unit started");
}

void loop() {
  while (gpsSerial.available()) gps.encode(gpsSerial.read());

  // Drunk-driving lock: block ignition while alcohol is detected
  int alcohol = analogRead(PIN_ALCOHOL);
  bool drunk = alcohol > ALCOHOL_ADC_LIMIT;
  digitalWrite(PIN_RELAY, drunk ? HIGH : LOW);
  check(drunk, tAlcohol, "ALCOHOL");

  // Speed (only meaningful with a valid GPS fix)
  bool over = gps.speed.isValid() && gps.speed.kmph() > currentSpeedLimit();
  if (over && tSpeed.since == 0) beep(100);   // voice/buzzer warning before recording
  check(over, tSpeed, "OVERSPEED");

  // Seat belt or helmet, only while the vehicle is moving
  bool moving = gps.speed.isValid() && gps.speed.kmph() > 5;
  if (IS_TWO_WHEELER) check(moving && digitalRead(PIN_HELMET) == HIGH, tHelmet, "NO_HELMET");
  else                check(moving && digitalRead(PIN_BELT) == HIGH,   tBelt,   "NO_SEATBELT");

  // Tamper alert (interrupt-driven)
  if (tamperFlag) { tamperFlag = false; enqueue("TAMPER"); }

  if (WiFi.status() != WL_CONNECTED) WiFi.reconnect();
  flushQueue();
  delay(50);
}
