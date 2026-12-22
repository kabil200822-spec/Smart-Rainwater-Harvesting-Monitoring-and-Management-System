#define BLYNK_TEMPLATE_ID "YOUR_TEMPLATE_ID"
#define BLYNK_TEMPLATE_NAME "Smart Rainwater"
#define BLYNK_AUTH_TOKEN "YOUR_AUTH_TOKEN"

#include <WiFi.h>
#include <BlynkSimpleEsp32.h>
#include <Preferences.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

// Replace locally; do not commit real credentials to GitHub.
char ssid[] = "YOUR_WIFI_NAME";
char pass[] = "YOUR_WIFI_PASSWORD";

// UART2: ESP32 GPIO16 RX2 receives Uno D11 through voltage divider.
// ESP32 GPIO17 TX2 sends to Uno D10.
#define ESP32_RX2 16
#define ESP32_TX2 17

#define VPIN_LEVEL V0
#define VPIN_RAW V1
#define VPIN_STATUS V2
#define VPIN_HIGH_ALERT V3
#define VPIN_FLOW_LPM V4
#define VPIN_TOTAL_L V5
#define VPIN_DAILY_L V8
#define VPIN_WEEKLY_L V9
#define VPIN_MONTHLY_L V10
#define VPIN_YEARLY_L V11

const unsigned long SEND_INTERVAL_MS = 5000UL;
const unsigned long NET_REPORT_MS = 5000UL;
const unsigned long WIFI_RETRY_MS = 15000UL;
const unsigned long BLYNK_RETRY_MS = 10000UL;
const unsigned long PERIOD_CHECK_MS = 60000UL;

int levelPercent = 0;
int rawValue = 0;
char statusText[10] = "LOW";
float flowLpm = 0.0f;
unsigned long totalMilliLitres = 0;
bool haveData = false;
bool highAlertSent = false;
char lineBuf[120];
size_t lineLen = 0;
unsigned long lastSend = 0, lastNetReport = 0;
unsigned long lastWifiTry = 0, lastBlynkTry = 0, lastPeriodCheck = 0;

Preferences prefs;
double dailyLitres = 0.0, weeklyLitres = 0.0;
double monthlyLitres = 0.0, yearlyLitres = 0.0;
unsigned long previousTotalMl = 0;
int savedDayKey = -1, savedWeekKey = -1, savedMonthKey = -1, savedYearKey = -1;
bool timeReady = false;

int makeDayKey(const tm &t) {
  return (t.tm_year + 1900) * 1000 + t.tm_yday;
}
int makeWeekKey(const tm &t) {
  return (t.tm_year + 1900) * 100 + (t.tm_yday / 7);
}
int makeMonthKey(const tm &t) {
  return (t.tm_year + 1900) * 100 + (t.tm_mon + 1);
}
int makeYearKey(const tm &t) { return t.tm_year + 1900; }

void saveUsage() {
  prefs.putDouble("daily", dailyLitres);
  prefs.putDouble("weekly", weeklyLitres);
  prefs.putDouble("monthly", monthlyLitres);
  prefs.putDouble("yearly", yearlyLitres);
  prefs.putULong("prevTotal", previousTotalMl);
  prefs.putInt("dayKey", savedDayKey);
  prefs.putInt("weekKey", savedWeekKey);
  prefs.putInt("monthKey", savedMonthKey);
  prefs.putInt("yearKey", savedYearKey);
}

void loadUsage() {
  prefs.begin("rainwater", false);
  dailyLitres = prefs.getDouble("daily", 0.0);
  weeklyLitres = prefs.getDouble("weekly", 0.0);
  monthlyLitres = prefs.getDouble("monthly", 0.0);
  yearlyLitres = prefs.getDouble("yearly", 0.0);
  previousTotalMl = prefs.getULong("prevTotal", 0UL);
  savedDayKey = prefs.getInt("dayKey", -1);
  savedWeekKey = prefs.getInt("weekKey", -1);
  savedMonthKey = prefs.getInt("monthKey", -1);
  savedYearKey = prefs.getInt("yearKey", -1);
}

void updatePeriodKeys() {
  if (!timeReady) return;
  time_t now = time(nullptr);
  tm localTime;
  if (localtime_r(&now, &localTime) == nullptr) return;
  int dayKey = makeDayKey(localTime);
  int weekKey = makeWeekKey(localTime);
  int monthKey = makeMonthKey(localTime);
  int yearKey = makeYearKey(localTime);
  if (savedDayKey != dayKey) { dailyLitres = 0.0; savedDayKey = dayKey; }
  if (savedWeekKey != weekKey) { weeklyLitres = 0.0; savedWeekKey = weekKey; }
  if (savedMonthKey != monthKey) { monthlyLitres = 0.0; savedMonthKey = monthKey; }
  if (savedYearKey != yearKey) { yearlyLitres = 0.0; savedYearKey = yearKey; }
  saveUsage();
}

void addNewWaterUsage() {
  if (!haveData) return;
  // If the Uno cumulative counter resets after reboot, establish a new baseline.
  if (totalMilliLitres >= previousTotalMl) {
    unsigned long differenceMl = totalMilliLitres - previousTotalMl;
    double differenceL = differenceMl / 1000.0;
    dailyLitres += differenceL;
    weeklyLitres += differenceL;
    monthlyLitres += differenceL;
    yearlyLitres += differenceL;
  }
  previousTotalMl = totalMilliLitres;
  saveUsage();
}

void sendToBlynk() {
  if (!Blynk.connected() || !haveData) return;
  Blynk.virtualWrite(VPIN_LEVEL, levelPercent);
  Blynk.virtualWrite(VPIN_RAW, rawValue);
  Blynk.virtualWrite(VPIN_STATUS, statusText);
  Blynk.virtualWrite(VPIN_HIGH_ALERT, (strcmp(statusText, "HIGH") == 0) ? 1 : 0);
  Blynk.virtualWrite(VPIN_FLOW_LPM, flowLpm);
  Blynk.virtualWrite(VPIN_TOTAL_L, totalMilliLitres / 1000.0);
  Blynk.virtualWrite(VPIN_DAILY_L, dailyLitres);
  Blynk.virtualWrite(VPIN_WEEKLY_L, weeklyLitres);
  Blynk.virtualWrite(VPIN_MONTHLY_L, monthlyLitres);
  Blynk.virtualWrite(VPIN_YEARLY_L, yearlyLitres);
}

void checkHighWaterEvent() {
  bool isHigh = (strcmp(statusText, "HIGH") == 0);
  if (isHigh && !highAlertSent && Blynk.connected()) {
    String message = "Tank water level is HIGH (" + String(levelPercent) + "%). Please check the tank.";
    Blynk.logEvent("high_water_level", message);
    highAlertSent = true;
  }
  if (!isHigh) highAlertSent = false;
}

void parseUnoLine(char *line) {
  // Expected: DATA,levelPercent,rawValue,status,flowMilliLpm,totalMilliLitres
  if (strncmp(line, "DATA,", 5) != 0) return;
  char *savePtr = nullptr;
  strtok_r(line, ",", &savePtr);
  char *token = strtok_r(nullptr, ",", &savePtr);
  if (!token) return;
  levelPercent = constrain(atoi(token), 0, 100);
  token = strtok_r(nullptr, ",", &savePtr);
  if (!token) return;
  rawValue = atoi(token);
  token = strtok_r(nullptr, ",", &savePtr);
  if (!token) return;
  strncpy(statusText, token, sizeof(statusText) - 1);
  statusText[sizeof(statusText) - 1] = '\0';
  token = strtok_r(nullptr, ",", &savePtr);
  if (!token) return;
  unsigned long flowMilliLpm = strtoul(token, nullptr, 10);
  flowLpm = flowMilliLpm / 1000.0f;
  token = strtok_r(nullptr, ",", &savePtr);
  if (!token) return;
  totalMilliLitres = strtoul(token, nullptr, 10);
  haveData = true;
  addNewWaterUsage();
  checkHighWaterEvent();
}

void readUno() {
  while (Serial2.available()) {
    char c = (char)Serial2.read();
    if (c == '\n' || c == '\r') {
      if (lineLen > 0) {
        lineBuf[lineLen] = '\0';
        parseUnoLine(lineBuf);
        lineLen = 0;
      }
    } else if (lineLen < sizeof(lineBuf) - 1) {
      lineBuf[lineLen++] = c;
    } else {
      lineLen = 0;
    }
  }
}

void reportNetworkToUno() {
  unsigned long now = millis();
  if (now - lastNetReport < NET_REPORT_MS) return;
  lastNetReport = now;
  bool online = (WiFi.status() == WL_CONNECTED && Blynk.connected());
  Serial2.println(online ? "NET,1" : "NET,0");
}

void keepWifiAlive() {
  unsigned long now = millis();
  if (WiFi.status() != WL_CONNECTED && now - lastWifiTry >= WIFI_RETRY_MS) {
    lastWifiTry = now;
    WiFi.disconnect();
    WiFi.begin(ssid, pass);
  }
}

void keepBlynkAlive() {
  unsigned long now = millis();
  if (WiFi.status() == WL_CONNECTED && !Blynk.connected() &&
      now - lastBlynkTry >= BLYNK_RETRY_MS) {
    lastBlynkTry = now;
    Blynk.connect(1000);
  }
}

BLYNK_CONNECTED() {
  Serial.println("Blynk connected");
  if (haveData) sendToBlynk();
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(9600, SERIAL_8N1, ESP32_RX2, ESP32_TX2);
  loadUsage();
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, pass);
  configTime(19800, 0, "pool.ntp.org", "time.nist.gov");
  Blynk.config(BLYNK_AUTH_TOKEN);
  Serial.println("Smart Rainwater ESP32 starting...");
}

void loop() {
  readUno();
  keepWifiAlive();
  keepBlynkAlive();
  if (WiFi.status() == WL_CONNECTED) {
    if (!timeReady) {
      time_t now = time(nullptr);
      if (now > 1700000000) {
        timeReady = true;
        updatePeriodKeys();
      }
    }
    if (timeReady && millis() - lastPeriodCheck >= PERIOD_CHECK_MS) {
      lastPeriodCheck = millis();
      updatePeriodKeys();
    }
    Blynk.run();
  }
  reportNetworkToUno();
  if (Blynk.connected() && haveData && millis() - lastSend >= SEND_INTERVAL_MS) {
    sendToBlynk();
    lastSend = millis();
  }
}
