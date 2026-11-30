#include <Arduino.h>
// Smart Bin - CS147 Group 7
// MQ-135 gas sensor + VL53L0X fill-level sensor + RC522 RFID reader -> ESP32 -> Wi-Fi -> EMQX (TLS 8883) -> Node-RED
// Local feedback: green/yellow/red LEDs, buzzer alarm, OLED status screen.
// Pins follow the course Fall 2026 pin map (Lab 1 handout).

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <SPI.h>
#include <Wire.h>
#include <VL53L0X.h>
#include <MFRC522.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <esp_system.h>    // esp_reset_reason()
#include <esp_task_wdt.h>  // watchdog: reboot if loop() ever freezes
#include "secrets.h"   // WIFI_SSID, WIFI_PASS, MQTT_HOST, MQTT_USER, MQTT_PASS, CA_CERT

// ---------- Pins (course pin map) ----------
const int GAS_PIN   = 36;   // VP. D34 = potentiometer, D35 = MPU-6050 INT
const int LED_RED   = 2;
const int LED_YEL   = 4;
const int LED_GRN   = 15;
const int BUZZER    = 27;
const int BUTTON_1  = 32;   // press to mute/unmute the buzzer
const int BUTTON_2  = 33;   // press to count the chore anyway (after a tap)
const int OLED_CS = 5, OLED_DC = 16, OLED_RST = 17;   // SCK 18, MOSI 23
const int I2C_SDA   = 21;   // VL53L0X SDA (I2C bus, can be shared with the MPU-6050)
const int I2C_SCL   = 22;   // VL53L0X SCL
const int RFID_SS   = 25;   // RC522 SDA/SS. Shares SPI with the OLED: SCK 18, MOSI 23, MISO 19
const int RFID_RST  = 26;   // RC522 RST

// ---------- Settings ----------
const float DIVIDER_RATIO = 2.0;          // two equal resistors on AO -> multiply by 2
const int   MQTT_PORT     = 8883;         // EMQX Serverless only allows TLS
const char* TOPIC_GAS     = "smartbin/group7/gas";
const char* TOPIC_STATUS  = "smartbin/group7/status";
const char* TOPIC_RFID    = "smartbin/group7/rfid";
const char* TOPIC_CHORE   = "smartbin/group7/chore";
const char* TOPIC_INFO    = "smartbin/group7/info";   // why it rebooted + how often it lost Wi-Fi/MQTT
const int   WDT_TIMEOUT_S = 30;   // no loop() pass for 30 s -> reboot (TLS connect is capped at 15 s)
const unsigned long SAMPLE_EVERY_MS  = 1000;    // read sensor, update LEDs/OLED every 1 s
const unsigned long PUBLISH_EVERY_MS = 10000;   // send to EMQX every 10 s

// Alert levels, relative to the bin's normal ("baseline") reading.
// Breathing on it gave about 1.35x in testing; hand sanitizer gives more.
const float YELLOW_RATIO = 1.15;   // 15% above normal -> yellow
const float RED_RATIO    = 1.30;   // 30% above normal -> red + buzzer
const unsigned long WARMUP_MS = 60000;   // first minute: just learn the baseline
// The baseline never moves up during an alert, so a smell that won't clear (solvent like
// a Sharpie soaked into the sensor) would keep the alarm on forever. After this long
// above normal, the current reading becomes the new normal.
const unsigned long STUCK_ALERT_MS = 3UL * 60 * 1000;

// Fill level (VL53L0X mounted under the lid, pointing straight down).
// Measure your bin and set these two distances.
const int BIN_EMPTY_MM = 372;   // sensor -> bottom of the empty bin (measured in our Hefty 12.3 gal can)
const int BIN_FULL_MM  = 120;   // sensor -> trash surface when the bin counts as full (room left to tie the bag)
const int FULL_PCT     = 90;    // at or above this the OLED shows FULL
// With the lid open the sensor looks across the room (measured 500-620 mm), which would
// read as "0% full". Anything this far past the empty bin is "lid open": no fill reading.
const int LID_OPEN_MARGIN_MM = 60;

// RFID tags that are allowed (green LED). Everything else is denied (red LED).
// To add a tag: scan it, copy the UID from the Serial Monitor
// ("Card UID: 12 AB 34 CD  DENIED"), and replace one of the placeholders below.
struct Tag { const char* uid; const char* name; };
const Tag ALLOWED_TAGS[] = {
  {"BA F4 AC 4F", "Navid"},    // <- replace with a real UID
  {"29 33 96 3D", "Melih"},    // <- replace with a real UID
  {"00 00 00 02", "Lucas"},    // <- replace with a real UID
  {"39 1F FA 3D", "Roommate 3"},
};
const unsigned long CARD_SHOW_MS = 3000;   // how long the green/red result stays on

// Chore check (STRIDE "repudiation"): an allowed tap only counts if the bin really got
// emptied. "Before" is the fullest the bin was in the last 30 minutes (see fill history),
// not the reading at the tap, so tapping before or after taking the trash out both work.
// Then we wait for the VL53L0X to see a nearly empty bin, lid closed, a few seconds in a row.
// Button 2 counts it anyway; that is logged as "manual" so the log shows it wasn't verified.
const int EMPTIED_PCT          = 20;   // fill at or below this = emptied
const int MIN_DROP_PCT         = 30;   // fill must have dropped at least this much
const int EMPTY_CONFIRM_SAMPLES = 5;   // 5 readings in a row (1 per second) must agree
const unsigned long CHORE_WINDOW_MS = 10UL * 60 * 1000;   // 10 min to empty the bin after tapping
const int FILL_HISTORY_MIN     = 30;   // how far back "before" looks, in minutes
const int MIN_SAMPLES_PER_MIN  = 10;   // a minute needs 10+ lid-closed readings to count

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
const int BUZZER_CH = 0;   // LEDC channel for the buzzer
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
unsigned long cardShowUntil = 0;   // while millis() < this, LEDs/OLED show the scan result
bool cardAllowed = false;
const char* cardName = "";
char cardUid[32] = "";

int  lastGoodFill = -1;          // last valid fill reading, used when the lid is open at tap time
bool wasFull = false;            // so a "just became full" reading is sent right away
bool choreActive = false;        // waiting for the bin to be emptied after an allowed tap
unsigned long choreStart = 0;
int  choreBefore = -1, choreLowCount = 0;
char choreUid[32] = "";
const char* choreName = "";
char pendingChore[200] = "";     // chore result waits here until MQTT is connected
unsigned long overrideUntil = 0; // after a "not counted" result, Button 2 can still count it until then

// Fill history: one value per minute (median of that minute's lid-closed readings, so a
// hand or a bag under the sensor for a few seconds doesn't count), last 30 minutes.
int fillHistory[FILL_HISTORY_MIN];   // -1 = no reading that minute
int fillHistIdx = 0;
int minuteSamples[64];
int minuteCount = 0;
unsigned long minuteStart = 0;

// Reliability log: sent on every MQTT connect so every gap in the data can be explained
const char* resetReason = "";    // why the board last started (power-on, watchdog, crash...)
unsigned long wifiDrops = 0, mqttDrops = 0, mqttConnects = 0;
bool wifiWasUp = false, mqttWasUp = false;
unsigned long wifiDownSince = 0, mqttDownSince = 0;   // millis() when the link went down
unsigned long lastOutageS = 0;   // how long the last outage lasted, in seconds

const char* resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "power_on";    // plugged in / power came back
    case ESP_RST_SW:        return "software";    // ESP.restart()
    case ESP_RST_PANIC:     return "crash";       // exception / panic
    case ESP_RST_INT_WDT:   return "int_watchdog";
    case ESP_RST_TASK_WDT:  return "task_watchdog";   // loop() froze for WDT_TIMEOUT_S
    case ESP_RST_WDT:       return "watchdog";
    case ESP_RST_BROWNOUT:  return "brownout";    // supply voltage dipped (weak USB adapter/cable)
    case ESP_RST_EXT:       return "reset_pin";   // EN button
    case ESP_RST_DEEPSLEEP: return "deep_sleep";
    default:                return "unknown";
  }
}

// ---------- Sensor ----------
// Average many samples because the ESP32 ADC is noisy
float readGasVolts() {
  const int N = 32;
  long sum = 0;
  for (int i = 0; i < N; i++) {
    sum += analogRead(GAS_PIN);
    delay(2);
  }
  return (sum / (float)N) / 4095.0 * 3.3 * DIVIDER_RATIO;
}

// Baseline follows slow drift (temperature, humidity) but ignores sudden smells
void updateBaseline(float v) {
  if (baseline <= 0) { baseline = v; return; }
  if (millis() < WARMUP_MS) {
    baseline = 0.8 * baseline + 0.2 * v;          // learn quickly while warming up
  } else if (v < baseline) {
    baseline = 0.9 * baseline + 0.1 * v;          // air got cleaner: follow it down quickly
  } else if (level == LEVEL_OK) {
    baseline = 0.99 * baseline + 0.01 * v;        // drift up slowly, only when air is normal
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
  tof.startContinuous();   // back-to-back mode, about 33 ms per measurement
  return true;
}

// Median of 5 readings: trash surfaces are uneven, so single readings jump around.
// Returns -1 if the sensor timed out or saw nothing.
int readDistanceMm() {
  const int N = 5;
  int r[N];
  for (int i = 0; i < N; i++) {
    r[i] = tof.readRangeContinuousMillimeters();
    if (tof.timeoutOccurred()) { tofOk = false; return -1; }   // re-init later
  }
  for (int i = 1; i < N; i++)   // insertion sort, N is tiny
    for (int j = i; j > 0 && r[j] < r[j - 1]; j--) { int t = r[j]; r[j] = r[j - 1]; r[j - 1] = t; }
  int mm = r[N / 2];
  return (mm >= 8000) ? -1 : mm;   // 8190/8191 = out of range / no target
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

// For a few seconds after a scan the LEDs show the RFID result
// (green = allowed, red = denied), then they go back to the odor level.
void updateLeds() {
  if (millis() < cardShowUntil) {
    digitalWrite(LED_GRN, cardAllowed);
    digitalWrite(LED_YEL, LOW);
    digitalWrite(LED_RED, !cardAllowed);
  } else {
    showLeds(level);
  }
}

// Non-blocking beep using the LEDC PWM hardware directly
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
  // Beep right away when it first turns red, then every 5 s while it stays red
  if (previous != LEVEL_ALERT || millis() - lastBeep > 5000) {
    beep(2000, 300);
    lastBeep = millis();
  }
}

// Size-1 text is 6 px per character; line it up against the right edge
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

  // Row 48: baseline on the left, VL53L0X distance on the right
  oled.setCursor(0, 48);
  oled.printf("Base %.3fV", baseline);
  if (distMm < 0) snprintf(buf, sizeof(buf), "-- mm");
  else            snprintf(buf, sizeof(buf), "%d mm", distMm);
  printRight(48, buf);

  // Row 57: messages sent on the left, fill level on the right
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
  for (int i = 1; i < minuteCount; i++)   // insertion sort, at most ~60 values
    for (int j = i; j > 0 && v[j] < v[j - 1]; j--) { int t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
  return v[minuteCount / 2];
}

// Called once per second with the current fill (-1 = lid open / no reading)
void recordFill(int pct) {
  if (pct >= 0 && minuteCount < 64) minuteSamples[minuteCount++] = pct;
  if (millis() - minuteStart >= 60000) {
    fillHistory[fillHistIdx] = minuteMedian();
    fillHistIdx = (fillHistIdx + 1) % FILL_HISTORY_MIN;
    minuteCount = 0;
    minuteStart = millis();
  }
}

// The fullest the bin was in the last 30 minutes (including this minute so far), -1 if unknown
int highestRecentFill() {
  int best = minuteMedian();
  for (int i = 0; i < FILL_HISTORY_MIN; i++)
    if (fillHistory[i] > best) best = fillHistory[i];
  return best;
}

// After a counted chore: the old "full" minutes must not count for the next tap
void clearFillHistory() {
  for (int i = 0; i < FILL_HISTORY_MIN; i++) fillHistory[i] = -1;
  minuteCount = 0;
  minuteStart = millis();
}

// ---------- Chore check ----------
// reason: "emptied" (verified), "not_full" (bin wasn't full in the last 30 min),
// "no_reading" (no fill reading at all), "timeout" (never saw an empty bin in time),
// "manual" (Button 2: counted without checking the fill level)
void finishChore(bool confirmed, const char* reason, int after) {
  choreActive = false;
  if (confirmed) {
    clearFillHistory();
    overrideUntil = 0;
  } else {
    overrideUntil = millis() + CHORE_WINDOW_MS;   // Button 2 can still count it for 10 min
  }
  snprintf(pendingChore, sizeof(pendingChore),
           "{\"uid\":\"%s\",\"name\":\"%s\",\"fill_before\":%d,\"fill_after\":%d,"
           "\"confirmed\":%s,\"reason\":\"%s\",\"took_s\":%lu,\"uptime_s\":%lu}",
           choreUid, choreName, choreBefore, after, confirmed ? "true" : "false", reason,
           (millis() - choreStart) / 1000, millis() / 1000);
  Serial.printf("Chore by %s: %s (fill %d%% -> %d%%)\n", choreName, reason, choreBefore, after);
  if (!muted) {
    if (confirmed) beep(3000, 150);   // high chirp = chore counted
    else           beep(400, 300);    // low buzz = not counted
  }
}

// Called once per second, after the fill reading
void updateChore() {
  if (!choreActive) return;
  if (fillPct >= 0 && fillPct <= EMPTIED_PCT) choreLowCount++;
  else choreLowCount = 0;   // lid open or still full: start counting again

  if (choreLowCount >= EMPTY_CONFIRM_SAMPLES) {
    choreBefore = max(choreBefore, highestRecentFill());   // look back again now that it's empty
    if (choreBefore < 0)                           finishChore(false, "no_reading", fillPct);
    else if (choreBefore - fillPct < MIN_DROP_PCT)  finishChore(false, "not_full", fillPct);
    else                                            finishChore(true, "emptied", fillPct);
  } else if (millis() - choreStart >= CHORE_WINDOW_MS) {
    finishChore(false, "timeout", fillPct);
  }
}

// ---------- RFID (RC522) ----------
// PCD_Init() leaves the RST pin as a floating input when it already reads HIGH,
// so noise (Wi-Fi, OLED) can pull it LOW and reset the reader. Drive it HIGH ourselves.
void initRfid() {
  rfid.PCD_Init();
  pinMode(RFID_RST, OUTPUT);
  digitalWrite(RFID_RST, HIGH);
  rfid.PCD_SetAntennaGain(MFRC522::RxGain_max);   // default gain only reads cards right on the coil
}

// Checks for a new card about 10 times a second. A card held on the reader
// only counts once; the same card is ignored for 2 s after a scan.
void checkRfid() {
  static unsigned long lastCheck = 0, lastScan = 0;
  static char lastUid[32] = "";
  if (!rfidOk || millis() - lastCheck < 100) return;
  lastCheck = millis();

  // Every 250 ms (2 register reads, cheap): check the RC522 still has our settings. A reset
  // also turns its antenna off, so the sooner we notice, the shorter a tap has to be held.
  // If it reset itself (power dip,
  // loose RST wire) its registers go back to defaults, the gain drops from max, and it
  // can't read any card ("Error in communication") until it is set up again.
  static unsigned long lastHealth = 0, rfidResets = 0;
  if (millis() - lastHealth >= 250) {
    lastHealth = millis();
    byte ver  = rfid.PCD_ReadRegister(MFRC522::VersionReg);
    byte gain = rfid.PCD_GetAntennaGain();
    if (ver == 0x00 || ver == 0xFF || gain != MFRC522::RxGain_max) {
      rfidResets++;
      // Print the first one, then every 30th, so a flaky supply doesn't flood the monitor
      if (rfidResets == 1 || rfidResets % 30 == 0)
        Serial.printf("RC522 reset itself (ver=0x%02X gain=0x%02X), set it up again (%lu times so far)\n",
                      ver, gain, rfidResets);
      initRfid();
      return;
    }
  }
  if (!rfid.PICC_IsNewCardPresent() || !rfid.PICC_ReadCardSerial()) return;

  // UID as hex bytes, e.g. "12 AB 34 CD"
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

  // An allowed tap starts (or restarts) the chore check
  if (cardAllowed) {
    choreActive   = true;
    choreStart    = millis();
    choreLowCount = 0;
    choreBefore   = highestRecentFill();                  // fullest in the last 30 min
    if (choreBefore < 0) choreBefore = lastGoodFill;      // just booted: no history yet
    strcpy(choreUid, uid);
    choreName = cardName;
  }

  Serial.printf("Card UID: %s  %s %s\n", uid, cardAllowed ? "ALLOWED" : "DENIED", cardName);
  updateLeds();
  if (!muted) {
    if (cardAllowed) beep(2500, 120);   // short high beep = OK
    else             beep(400, 500);    // long low beep = denied
  }
  drawOled();

  char payload[160];
  snprintf(payload, sizeof(payload),
           "{\"uid\":\"%s\",\"name\":\"%s\",\"allowed\":%s,\"fill_pct\":%d,\"uptime_s\":%lu}",
           uid, cardName, cardAllowed ? "true" : "false", fillPct, millis() / 1000);
  if (mqtt.connected()) mqtt.publish(TOPIC_RFID, payload);
}

// ---------- Network (non-blocking, so LEDs/buzzer keep working during outages) ----------
void maintainWiFi() {
  bool up = WiFi.status() == WL_CONNECTED;
  if (up != wifiWasUp) {   // count every drop for the reliability log
    if (!up) { wifiDrops++; wifiDownSince = millis(); Serial.printf("Wi-Fi lost (drop #%lu)\n", wifiDrops); }
    else if (wifiDownSince) lastOutageS = (millis() - wifiDownSince) / 1000;
    wifiWasUp = up;
  }
  if (up) return;
  if (millis() - lastWifiRetry > 30000) {   // give each attempt 30 s to finish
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
  // Last will: if the bin drops off, the broker marks it offline for us
  if (mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS, TOPIC_STATUS, 1, true, "offline")) {
    Serial.println("connected");
    mqtt.publish(TOPIC_STATUS, "online", true);
    mqttWasUp = true;
    mqttConnects++;
    unsigned long outage = mqttDownSince ? (millis() - mqttDownSince) / 1000 : 0;
    if (lastOutageS > outage) outage = lastOutageS;
    // First connect after boot says why it booted; later ones say how long we were cut off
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
    Serial.println(mqtt.state());   // -2 = network/TLS problem, 4/5 = bad username/password
  }
}

// ---------- Setup / loop ----------
void setup() {
  Serial.begin(115200);
  delay(500);
  resetReason = resetReasonName(esp_reset_reason());
  Serial.printf("Boot, reset reason: %s\n", resetReason);

  // Watchdog: if loop() stops running for WDT_TIMEOUT_S (hung TLS connect, stuck sensor),
  // the ESP32 reboots itself and the next "info" message says "task_watchdog".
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
  beep(1000, 200);   // startup beep: proves the buzzer works and marks every reboot
  analogReadResolution(12);
  analogSetPinAttenuation(GAS_PIN, ADC_11db);   // full 0-3.3 V range

  Wire.begin(I2C_SDA, I2C_SCL);
  tofOk = initTof();
  if (!tofOk) Serial.println("VL53L0X not found (check SDA=D21, SCL=D22, VIN=3V3, GND)");

  SPI.begin();
  // RC522 first: this also sets its select pin HIGH so it stays off the bus while the OLED talks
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
  net.setCACert(CA_CERT);            // verify we are really talking to EMQX
  net.setHandshakeTimeout(15);       // default is 120 s, longer than the watchdog
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(512);
  mqtt.setSocketTimeout(10);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  lastWifiRetry = millis();
  lastPublish = millis();   // first message goes out after the first full readings
}

void loop() {
  esp_task_wdt_reset();   // "still alive" for the watchdog
  updateBeep();
  maintainWiFi();
  maintainMQTT();
  mqtt.loop();
  checkRfid();
  updateLeds();   // switches back from the RFID result to the odor level when it times out

  // A finished chore is kept until the broker has it, so a Wi-Fi drop doesn't lose it
  if (pendingChore[0] && mqtt.connected() && mqtt.publish(TOPIC_CHORE, pendingChore)) {
    Serial.printf("Sent chore: %s\n", pendingChore);
    pendingChore[0] = '\0';
  }

  // Button 1 toggles mute (pressed = LOW). Ignores bounces within 250 ms.
  static unsigned long lastPress = 0;
  bool b = digitalRead(BUTTON_1);
  if (b == LOW && lastButton == HIGH && millis() - lastPress > 250) {
    lastPress = millis();
    muted = !muted;
    Serial.println(muted ? "Buzzer muted" : "Buzzer on");
    beep(muted ? 600 : 1500, 80);   // low chirp = muted, high chirp = sound on
    drawOled();                     // show MUTED right away
  }
  lastButton = b;

  // Button 2 counts the chore anyway: while a chore check is running, or for 10 min after
  // one was not counted. Sent as reason "manual" so the chore log shows it wasn't verified.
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

  // Every second: read sensor, update LEDs, buzzer, OLED
  if (millis() - lastSample >= SAMPLE_EVERY_MS) {
    lastSample = millis();
    gasVolts = readGasVolts();
    updateBaseline(gasVolts);

    // Retry if it was missing at boot or timed out. Every 10 s only: a failed
    // init blocks for about 2 s, which would make the LEDs/OLED lag.
    static unsigned long lastTofRetry = 0;
    if (!tofOk && millis() - lastTofRetry >= 10000) {
      lastTofRetry = millis();
      tofOk = initTof();
    }
    distMm  = tofOk ? readDistanceMm() : -1;
    lidOpen = distMm > BIN_EMPTY_MM + LID_OPEN_MARGIN_MM;
    fillPct = lidOpen ? -1 : distanceToFill(distMm);   // a tap with the lid open uses lastGoodFill
    if (fillPct >= 0) {
      lastGoodFill = fillPct;
      bool isFull = fillPct >= FULL_PCT;
      if (isFull != wasFull) { wasFull = isFull; lastPublish = 0; }   // tell Node-RED right away
    }
    recordFill(fillPct);
    updateChore();
    Level previous = level;
    level = classify(gasVolts);

    // Stuck alert: after STUCK_ALERT_MS above normal, accept this reading as normal.
    // As the sensor recovers the reading falls below it, and updateBaseline() follows it down.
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

    // Send right away when the level changes, so the dashboard reacts fast
    if (level != previous) lastPublish = 0;
  }

  // Every 10 s (or on a level change): send to EMQX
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