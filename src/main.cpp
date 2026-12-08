#include <Arduino.h>
// Smart Bin - CS147 Group 7
// MQ-135 + VL53L0X + RC522 -> ESP32 -> EMQX (TLS) -> Node-RED

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <SPI.h>
#include <Wire.h>
#include <VL53L0X.h>
#include <MFRC522.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include "secrets.h"

// ---------- Pins ----------
const int GAS_PIN   = 36;
const int LED_RED   = 2;
const int LED_YEL   = 4;
const int LED_GRN   = 15;
const int BUZZER    = 27;
const int BUTTON_1  = 32;   // mute
const int BUTTON_2  = 33;   // count the chore manually
const int OLED_CS = 5, OLED_DC = 16, OLED_RST = 17;
const int I2C_SDA   = 21;
const int I2C_SCL   = 22;
const int RFID_SS   = 25;
const int RFID_RST  = 26;

// ---------- Settings ----------
const float DIVIDER_RATIO = 2.0;   // MQ-135 AO goes through a 1:1 voltage divider
const int   MQTT_PORT     = 8883;
const char* TOPIC_GAS     = "smartbin/group7/gas";
const char* TOPIC_STATUS  = "smartbin/group7/status";
const char* TOPIC_RFID    = "smartbin/group7/rfid";
const char* TOPIC_CHORE   = "smartbin/group7/chore";
const char* TOPIC_INFO    = "smartbin/group7/info";
const int   WDT_TIMEOUT_S = 30;
const unsigned long SAMPLE_EVERY_MS  = 1000;
const unsigned long PUBLISH_EVERY_MS = 10000;

// Alert levels relative to the baseline reading
const float YELLOW_RATIO = 1.15;
const float RED_RATIO    = 1.30;
const unsigned long WARMUP_MS = 60000;
// A smell that never clears would keep the alarm on forever; after this long it becomes the new baseline
const unsigned long STUCK_ALERT_MS = 3UL * 60 * 1000;

// Fill level: distances from the sensor under the lid, measured in our bin
const int BIN_EMPTY_MM = 440;
const int BIN_FULL_MM  = 120;
const int FULL_PCT     = 90;
// With the lid open the sensor sees across the room; anything this far past empty = lid open
const int LID_OPEN_MARGIN_MM = 40;

// Allowed RFID tags (UIDs as printed in the Serial Monitor)
struct Tag { const char* uid; const char* name; };
const Tag ALLOWED_TAGS[] = {
  {"BA F4 AC 4F", "Navid"},
  {"29 33 96 3D", "Melih"},
  {"00 00 00 02", "Lucas"},
  {"39 1F FA 3D", "Roommate 3"},
};
const unsigned long CARD_SHOW_MS = 3000;

// Chore check: an allowed tap only counts if the bin is actually emptied afterwards
const int EMPTIED_PCT          = 20;
const int MIN_DROP_PCT         = 30;
const int EMPTY_CONFIRM_SAMPLES = 5;
const unsigned long CHORE_WINDOW_MS = 10UL * 60 * 1000;
const int FILL_HISTORY_MIN     = 30;
const int MIN_SAMPLES_PER_MIN  = 10;

enum Level { LEVEL_OK, LEVEL_HIGH, LEVEL_ALERT };
const char* LEVEL_NAME[] = {"OK", "HIGH", "ALERT"};

WiFiClientSecure net;
PubSubClient mqtt(net);
Adafruit_SSD1306 oled(128, 64, &SPI, OLED_DC, OLED_RST, OLED_CS);
bool oledOk = false;

String clientId;
unsigned long lastSample = 0, lastPublish = 0, lastWifiRetry = 0, lastMqttRetry = 0;
unsigned long lastBeep = 0;
unsigned long beepUntil = 0;
const int BUZZER_CH = 0;
unsigned long msgCount = 0;
float gasVolts = 0, baseline = 0;
VL53L0X tof;
bool tofOk = false;
int distMm  = -1;   // -1 = no valid reading
int fillPct = -1;
bool lidOpen = false;
Level level = LEVEL_OK;
bool muted = false;
bool lastButton = HIGH;

MFRC522 rfid(RFID_SS, RFID_RST);
bool rfidOk = false;
unsigned long cardShowUntil = 0;
bool cardAllowed = false;
const char* cardName = "";
char cardUid[32] = "";

int  lastGoodFill = -1;
bool wasFull = false;
bool choreActive = false;
unsigned long choreStart = 0;
int  choreBefore = -1, choreLowCount = 0;
char choreUid[32] = "";
const char* choreName = "";
char pendingChore[200] = "";     // held until MQTT is connected
unsigned long overrideUntil = 0;

// Fill history: median fill per minute for the last 30 minutes
int fillHistory[FILL_HISTORY_MIN];
int fillHistIdx = 0;
int minuteSamples[64];
int minuteCount = 0;
unsigned long minuteStart = 0;

// Reliability log
const char* resetReason = "";
unsigned long wifiDrops = 0, mqttDrops = 0, mqttConnects = 0;
bool wifiWasUp = false, mqttWasUp = false;
unsigned long wifiDownSince = 0, mqttDownSince = 0;
unsigned long lastOutageS = 0;

const char* resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "power_on";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "crash";
    case ESP_RST_INT_WDT:   return "int_watchdog";
    case ESP_RST_TASK_WDT:  return "task_watchdog";
    case ESP_RST_WDT:       return "watchdog";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_EXT:       return "reset_pin";
    case ESP_RST_DEEPSLEEP: return "deep_sleep";
    default:                return "unknown";
  }
}

// ---------- Gas sensor ----------
float readGasVolts() {
  const int N = 32;
  long sum = 0;
  for (int i = 0; i < N; i++) {
    sum += analogRead(GAS_PIN);
    delay(2);
  }
  return (sum / (float)N) / 4095.0 * 3.3 * DIVIDER_RATIO;
}

// Follows slow drift (temperature, humidity) but not sudden smells
void updateBaseline(float v) {
  if (baseline <= 0) { baseline = v; return; }
  if (millis() < WARMUP_MS) {
    baseline = 0.8 * baseline + 0.2 * v;
  } else if (v < baseline) {
    baseline = 0.9 * baseline + 0.1 * v;
  } else if (level == LEVEL_OK) {
    baseline = 0.99 * baseline + 0.01 * v;
  }
}

Level classify(float v) {
  if (millis() < WARMUP_MS || baseline <= 0) return LEVEL_OK;
  float ratio = v / baseline;
  if (ratio >= RED_RATIO)    return LEVEL_ALERT;
  if (ratio >= YELLOW_RATIO) return LEVEL_HIGH;
  return LEVEL_OK;
}

// ---------- Fill-level sensor (VL53L0X) ----------
bool initTof() {
  tof.setTimeout(500);
  if (!tof.init()) return false;
  tof.startContinuous();
  return true;
}

// Median of 5 readings, -1 on timeout or no target
int readDistanceMm() {
  const int N = 5;
  int r[N];
  for (int i = 0; i < N; i++) {
    r[i] = tof.readRangeContinuousMillimeters();
    if (tof.timeoutOccurred()) { tofOk = false; return -1; }
  }
  for (int i = 1; i < N; i++)
    for (int j = i; j > 0 && r[j] < r[j - 1]; j--) { int t = r[j]; r[j] = r[j - 1]; r[j - 1] = t; }
  int mm = r[N / 2];
  return (mm >= 8000) ? -1 : mm;
}

int distanceToFill(int mm) {
  if (mm < 0) return -1;
  float pct = 100.0 * (BIN_EMPTY_MM - mm) / (BIN_EMPTY_MM - BIN_FULL_MM);
  return constrain((int)(pct + 0.5), 0, 100);
}

// ---------- Outputs ----------
void showLeds(Level l) {
  digitalWrite(LED_GRN, l == LEVEL_OK);
  digitalWrite(LED_YEL, l == LEVEL_HIGH);
  digitalWrite(LED_RED, l == LEVEL_ALERT);
}

// Card result for a few seconds after a scan, otherwise the odor level
void updateLeds() {
  if (millis() < cardShowUntil) {
    digitalWrite(LED_GRN, cardAllowed);
    digitalWrite(LED_YEL, LOW);
    digitalWrite(LED_RED, !cardAllowed);
  } else if (muted) {
    digitalWrite(LED_GRN, LOW);
    digitalWrite(LED_YEL, LOW);
    digitalWrite(LED_RED, LOW);
  } else {
    showLeds(level);
  }
}

void beep(int freq, int ms) {
  ledcWriteTone(BUZZER_CH, freq);
  beepUntil = millis() + ms;
}

void updateBeep() {
  if (beepUntil && millis() >= beepUntil) {
    ledcWriteTone(BUZZER_CH, 0);
    beepUntil = 0;
  }
}

void handleBuzzer(Level l, Level previous) {
  if (l != LEVEL_ALERT || muted) return;
  if (previous != LEVEL_ALERT || millis() - lastBeep > 5000) {
    beep(2000, 300);
    lastBeep = millis();
  }
}

void printRight(int y, const char* s) {
  oled.setCursor(128 - 6 * strlen(s), y);
  oled.print(s);
}

void drawOled() {
  if (!oledOk) return;
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);

  oled.setTextSize(1);
  oled.setCursor(0, 0);
  oled.print(muted ? "MUTED" : "SMART BIN");
  oled.setCursor(72, 0);
  oled.print(WiFi.status() == WL_CONNECTED ? "WiFi" : "----");
  oled.setCursor(104, 0);
  oled.print(mqtt.connected() ? "MQTT" : "----");

  oled.setTextSize(2);
  oled.setCursor(0, 14);
  oled.printf("%.3f V", gasVolts);

  oled.setTextSize(1);
  oled.setCursor(0, 36);
  if (millis() < cardShowUntil) {
    if (cardAllowed) oled.printf("Card OK: %s", cardName);
    else             oled.print("Card DENIED");
  } else if (choreActive) {
    oled.printf("Empty it: %s", choreName);
  } else if (millis() < overrideUntil) {
    oled.print("Not counted? Press B2");
  } else if (millis() < WARMUP_MS) {
    oled.printf("Warming up... %lus", (WARMUP_MS - millis()) / 1000);
  } else {
    oled.printf("Odor: %s  (%.2fx)", LEVEL_NAME[level], gasVolts / baseline);
  }
  char buf[12];

  oled.setCursor(0, 48);
  oled.printf("Base %.3fV", baseline);
  if (distMm < 0) snprintf(buf, sizeof(buf), "-- mm");
  else            snprintf(buf, sizeof(buf), "%d mm", distMm);
  printRight(48, buf);

  oled.setCursor(0, 57);
  oled.printf("Sent %lu", msgCount);
  if (lidOpen)                  snprintf(buf, sizeof(buf), "Lid open");
  else if (fillPct < 0)         snprintf(buf, sizeof(buf), "Fill --");
  else if (fillPct >= FULL_PCT) snprintf(buf, sizeof(buf), "FULL %d%%", fillPct);
  else                          snprintf(buf, sizeof(buf), "Fill %d%%", fillPct);
  printRight(57, buf);
  oled.display();
}

// ---------- Fill history ----------
int minuteMedian() {
  if (minuteCount < MIN_SAMPLES_PER_MIN) return -1;
  int v[64];
  memcpy(v, minuteSamples, minuteCount * sizeof(int));
  for (int i = 1; i < minuteCount; i++)
    for (int j = i; j > 0 && v[j] < v[j - 1]; j--) { int t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
  return v[minuteCount / 2];
}

void recordFill(int pct) {
  if (pct >= 0 && minuteCount < 64) minuteSamples[minuteCount++] = pct;
  if (millis() - minuteStart >= 60000) {
    fillHistory[fillHistIdx] = minuteMedian();
    fillHistIdx = (fillHistIdx + 1) % FILL_HISTORY_MIN;
    minuteCount = 0;
    minuteStart = millis();
  }
}

int highestRecentFill() {
  int best = minuteMedian();
  for (int i = 0; i < FILL_HISTORY_MIN; i++)
    if (fillHistory[i] > best) best = fillHistory[i];
  return best;
}

void clearFillHistory() {
  for (int i = 0; i < FILL_HISTORY_MIN; i++) fillHistory[i] = -1;
  minuteCount = 0;
  minuteStart = millis();
}

// ---------- Chore check ----------
// reason: emptied, not_full, no_reading, timeout, manual
void finishChore(bool confirmed, const char* reason, int after) {
  choreActive = false;
  if (confirmed) {
    clearFillHistory();
    overrideUntil = 0;
  } else {
    overrideUntil = millis() + CHORE_WINDOW_MS;
  }
  snprintf(pendingChore, sizeof(pendingChore),
           "{\"uid\":\"%s\",\"name\":\"%s\",\"fill_before\":%d,\"fill_after\":%d,"
           "\"confirmed\":%s,\"reason\":\"%s\",\"took_s\":%lu,\"uptime_s\":%lu}",
           choreUid, choreName, choreBefore, after, confirmed ? "true" : "false", reason,
           (millis() - choreStart) / 1000, millis() / 1000);
  Serial.printf("Chore by %s: %s (fill %d%% -> %d%%)\n", choreName, reason, choreBefore, after);
  if (!muted) {
    if (confirmed) beep(3000, 150);
    else           beep(400, 300);
  }
}

void updateChore() {
  if (!choreActive) return;
  if (fillPct >= 0 && fillPct <= EMPTIED_PCT) choreLowCount++;
  else choreLowCount = 0;

  if (choreLowCount >= EMPTY_CONFIRM_SAMPLES) {
    choreBefore = max(choreBefore, highestRecentFill());
    if (choreBefore < 0)                           finishChore(false, "no_reading", fillPct);
    else if (choreBefore - fillPct < MIN_DROP_PCT)  finishChore(false, "not_full", fillPct);
    else                                            finishChore(true, "emptied", fillPct);
  } else if (millis() - choreStart >= CHORE_WINDOW_MS) {
    finishChore(false, "timeout", fillPct);
  }
}

// ---------- RFID (RC522) ----------
// PCD_Init() can leave RST floating, and noise then resets the reader: drive it HIGH ourselves
void initRfid() {
  rfid.PCD_Init();
  pinMode(RFID_RST, OUTPUT);
  digitalWrite(RFID_RST, HIGH);
  rfid.PCD_SetAntennaGain(MFRC522::RxGain_max);
}

void checkRfid() {
  static unsigned long lastCheck = 0, lastScan = 0;
  static char lastUid[32] = "";
  if (!rfidOk || millis() - lastCheck < 100) return;
  lastCheck = millis();

  // If the RC522 reset itself (power dip, loose wire) it loses its settings and reads nothing
  static unsigned long lastHealth = 0, rfidResets = 0;
  if (millis() - lastHealth >= 250) {
    lastHealth = millis();
    byte ver  = rfid.PCD_ReadRegister(MFRC522::VersionReg);
    byte gain = rfid.PCD_GetAntennaGain();
    if (ver == 0x00 || ver == 0xFF || gain != MFRC522::RxGain_max) {
      rfidResets++;
      if (rfidResets == 1 || rfidResets % 30 == 0)
        Serial.printf("RC522 reset itself (ver=0x%02X gain=0x%02X), set it up again (%lu times so far)\n",
                      ver, gain, rfidResets);
      initRfid();
      return;
    }
  }
  if (!rfid.PICC_IsNewCardPresent() || !rfid.PICC_ReadCardSerial()) return;

  char uid[32] = "";
  for (byte i = 0; i < rfid.uid.size && i < 10; i++) {
    char hex[4];
    snprintf(hex, sizeof(hex), i ? " %02X" : "%02X", rfid.uid.uidByte[i]);
    strcat(uid, hex);
  }
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();

  if (strcmp(uid, lastUid) == 0 && millis() - lastScan < 2000) return;
  strcpy(lastUid, uid);
  lastScan = millis();

  cardAllowed = false;
  cardName = "";
  for (const Tag& t : ALLOWED_TAGS) {
    if (strcmp(uid, t.uid) == 0) { cardAllowed = true; cardName = t.name; break; }
  }
  strcpy(cardUid, uid);
  cardShowUntil = millis() + CARD_SHOW_MS;

  if (cardAllowed) {
    choreActive   = true;
    choreStart    = millis();
    choreLowCount = 0;
    choreBefore   = highestRecentFill();
    if (choreBefore < 0) choreBefore = lastGoodFill;
    strcpy(choreUid, uid);
    choreName = cardName;
  }

  Serial.printf("Card UID: %s  %s %s\n", uid, cardAllowed ? "ALLOWED" : "DENIED", cardName);
  updateLeds();
  if (!muted) {
    if (cardAllowed) beep(2500, 120);
    else             beep(400, 500);
  }
  drawOled();

  char payload[160];
  snprintf(payload, sizeof(payload),
           "{\"uid\":\"%s\",\"name\":\"%s\",\"allowed\":%s,\"fill_pct\":%d,\"uptime_s\":%lu}",
           uid, cardName, cardAllowed ? "true" : "false", fillPct, millis() / 1000);
  if (mqtt.connected()) mqtt.publish(TOPIC_RFID, payload);
}

// ---------- Network ----------
void maintainWiFi() {
  bool up = WiFi.status() == WL_CONNECTED;
  if (up != wifiWasUp) {
    if (!up) { wifiDrops++; wifiDownSince = millis(); Serial.printf("Wi-Fi lost (drop #%lu)\n", wifiDrops); }
    else if (wifiDownSince) lastOutageS = (millis() - wifiDownSince) / 1000;
    wifiWasUp = up;
  }
  if (up) return;
  if (millis() - lastWifiRetry > 30000) {
    lastWifiRetry = millis();
    Serial.printf("Wi-Fi down (status %d), retrying...\n", WiFi.status());
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASS);
  }
}

void maintainMQTT() {
  bool up = mqtt.connected();
  if (!up && mqttWasUp) {
    mqttDrops++;
    mqttDownSince = millis();
    Serial.printf("MQTT lost (drop #%lu, state=%d)\n", mqttDrops, mqtt.state());
  }
  mqttWasUp = up;
  if (up || WiFi.status() != WL_CONNECTED) return;
  if (millis() - lastMqttRetry < 5000) return;
  lastMqttRetry = millis();
  Serial.print("Connecting to EMQX... ");
  if (mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS, TOPIC_STATUS, 1, true, "offline")) {
    Serial.println("connected");
    mqtt.publish(TOPIC_STATUS, "online", true);
    mqttWasUp = true;
    mqttConnects++;
    unsigned long outage = mqttDownSince ? (millis() - mqttDownSince) / 1000 : 0;
    if (lastOutageS > outage) outage = lastOutageS;
    char info[220];
    snprintf(info, sizeof(info),
             "{\"event\":\"%s\",\"reset\":\"%s\",\"wifi_drops\":%lu,\"mqtt_drops\":%lu,"
             "\"outage_s\":%lu,\"seq\":%lu,\"uptime_s\":%lu,\"rssi\":%d,\"heap\":%u}",
             mqttConnects == 1 ? "boot" : "reconnect", resetReason, wifiDrops, mqttDrops,
             mqttConnects == 1 ? 0 : outage, msgCount, millis() / 1000, WiFi.RSSI(), ESP.getFreeHeap());
    mqtt.publish(TOPIC_INFO, info);
    Serial.printf("Sent info: %s\n", info);
    mqttDownSince = 0;
    lastOutageS = 0;
  } else {
    Serial.print("failed, state=");
    Serial.println(mqtt.state());   // -2 = network/TLS, 4/5 = bad credentials
  }
}

// ---------- Setup / loop ----------
void setup() {
  Serial.begin(115200);
  delay(500);
  resetReason = resetReasonName(esp_reset_reason());
  Serial.printf("Boot, reset reason: %s\n", resetReason);

  // Reboot if loop() stalls for WDT_TIMEOUT_S
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
  esp_task_wdt_add(NULL);

  pinMode(LED_RED, OUTPUT);
  pinMode(LED_YEL, OUTPUT);
  pinMode(LED_GRN, OUTPUT);
  pinMode(BUTTON_1, INPUT_PULLUP);
  pinMode(BUTTON_2, INPUT_PULLUP);
  clearFillHistory();
  ledcSetup(BUZZER_CH, 2000, 8);
  ledcAttachPin(BUZZER, BUZZER_CH);
  beep(1000, 200);
  analogReadResolution(12);
  analogSetPinAttenuation(GAS_PIN, ADC_11db);

  Wire.begin(I2C_SDA, I2C_SCL);
  tofOk = initTof();
  if (!tofOk) Serial.println("VL53L0X not found (check SDA=D21, SCL=D22, VIN=3V3, GND)");

  SPI.begin();
  // Init the RC522 before the OLED so its select pin is HIGH and it stays off the shared SPI bus
  initRfid();
  byte rfidVersion = rfid.PCD_ReadRegister(MFRC522::VersionReg);
  rfidOk = (rfidVersion != 0x00 && rfidVersion != 0xFF);
  if (rfidOk) Serial.printf("RC522 found (version 0x%02X)\n", rfidVersion);
  else        Serial.println("RC522 not found (check SDA=D25, SCK=D18, MOSI=D23, MISO=D19, RST=D26, 3.3V, GND)");

  oledOk = oled.begin(SSD1306_SWITCHCAPVCC);
  if (oledOk) {
    oled.clearDisplay();
    oled.setTextColor(SSD1306_WHITE);
    oled.setTextSize(2);
    oled.setCursor(0, 0);
    oled.println("SMART BIN");
    oled.setTextSize(1);
    oled.println("\nConnecting Wi-Fi...");
    oled.display();
  } else {
    Serial.println("OLED not found (check the 7 OLED wires)");
  }

  clientId = "smartbin-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  net.setCACert(CA_CERT);
  net.setHandshakeTimeout(15);   // default 120 s would outlast the watchdog
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(512);
  mqtt.setSocketTimeout(10);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  lastWifiRetry = millis();
  lastPublish = millis();
}

void loop() {
  esp_task_wdt_reset();
  updateBeep();
  maintainWiFi();
  maintainMQTT();
  mqtt.loop();
  checkRfid();
  updateLeds();

  if (pendingChore[0] && mqtt.connected() && mqtt.publish(TOPIC_CHORE, pendingChore)) {
    Serial.printf("Sent chore: %s\n", pendingChore);
    pendingChore[0] = '\0';
  }

  // Button 1: toggle mute
  static unsigned long lastPress = 0;
  bool b = digitalRead(BUTTON_1);
  if (b == LOW && lastButton == HIGH && millis() - lastPress > 250) {
    lastPress = millis();
    muted = !muted;
    Serial.println(muted ? "Buzzer muted" : "Buzzer on");
    beep(muted ? 600 : 1500, 80);
    updateLeds();
    drawOled();
  }
  lastButton = b;

  // Button 2: count the chore anyway (logged as "manual")
  static bool lastButton2 = HIGH;
  static unsigned long lastPress2 = 0;
  bool b2 = digitalRead(BUTTON_2);
  if (b2 == LOW && lastButton2 == HIGH && millis() - lastPress2 > 250) {
    lastPress2 = millis();
    if (choreActive || millis() < overrideUntil) {
      finishChore(true, "manual", fillPct);
    } else {
      Serial.println("Button 2: no chore to count (tap a card first)");
      if (!muted) beep(400, 150);
    }
    drawOled();
  }
  lastButton2 = b2;

  if (millis() - lastSample >= SAMPLE_EVERY_MS) {
    lastSample = millis();
    gasVolts = readGasVolts();
    updateBaseline(gasVolts);

    // A failed init blocks ~2 s, so only retry every 10 s
    static unsigned long lastTofRetry = 0;
    if (!tofOk && millis() - lastTofRetry >= 10000) {
      lastTofRetry = millis();
      tofOk = initTof();
    }
    distMm  = tofOk ? readDistanceMm() : -1;
    lidOpen = distMm > BIN_EMPTY_MM + LID_OPEN_MARGIN_MM;
    fillPct = lidOpen ? -1 : distanceToFill(distMm);
    if (fillPct >= 0) {
      lastGoodFill = fillPct;
      bool isFull = fillPct >= FULL_PCT;
      if (isFull != wasFull) { wasFull = isFull; lastPublish = 0; }
    }
    recordFill(fillPct);
    updateChore();
    Level previous = level;
    level = classify(gasVolts);

    static unsigned long notOkSince = 0;
    if (level == LEVEL_OK) {
      notOkSince = 0;
    } else if (!notOkSince) {
      notOkSince = millis();
    } else if (millis() - notOkSince >= STUCK_ALERT_MS) {
      Serial.printf("Odor high for %lu s, taking %.3f V as the new normal\n",
                    (millis() - notOkSince) / 1000, gasVolts);
      baseline = gasVolts;
      level = LEVEL_OK;
      notOkSince = 0;
    }
    updateLeds();
    handleBuzzer(level, previous);
    drawOled();
    Serial.printf("gas=%.3f V  normal=%.3f V  ratio=%.2fx  %s  dist=%d mm  fill=%d%%\n",
                  gasVolts, baseline, gasVolts / baseline, LEVEL_NAME[level], distMm, fillPct);

    if (level != previous) lastPublish = 0;
  }

  if (lastPublish == 0 || millis() - lastPublish >= PUBLISH_EVERY_MS) {
    lastPublish = millis();
    msgCount++;
    char payload[256];
    snprintf(payload, sizeof(payload),
             "{\"gas_v\":%.3f,\"baseline_v\":%.3f,\"level\":\"%s\",\"dist_mm\":%d,\"fill_pct\":%d,"
             "\"seq\":%lu,\"uptime_s\":%lu,\"rssi\":%d}",
             gasVolts, baseline, LEVEL_NAME[level], distMm, fillPct, msgCount, millis() / 1000, WiFi.RSSI());
    Serial.println(payload);
    if (mqtt.connected()) mqtt.publish(TOPIC_GAS, payload);
  }
}
