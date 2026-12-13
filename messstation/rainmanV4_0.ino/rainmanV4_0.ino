#define TINY_GSM_MODEM_SIM7080
#define TINY_GSM_RX_BUFFER 1024
#define XPOWERS_CHIP_AXP2101

#include <Arduino.h>
#include <Wire.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <XPowersLib.h>
#include <TinyGsmClient.h>
#include <sys/time.h>
#include <time.h>
#include "driver/i2s_std.h"
#include "esp_sleep.h"
#include "esp_random.h"

#include "config.h"
#include "rain_engine.h"

HardwareSerial SerialAT(1);
TinyGsm modem(SerialAT);

#if USE_SORACOM_BEAM
TinyGsmClient netClient(modem, 0);
static const char *const NET_HOST = BEAM_HOST;
static const int NET_PORT = BEAM_PORT;
#else
TinyGsmClientSecure netClient(modem, 0);
static const char *const NET_HOST = SERVER_HOST;
static const int NET_PORT = SERVER_PORT;
#endif

XPowersPMU PMU;
Preferences prefs;
i2s_chan_handle_t micChannel = NULL;

enum EventType : uint8_t { EVENT_RAIN_START = 0, EVENT_RAIN_END = 1, EVENT_BOOT = 2 };

struct QueuedEvent {
  uint32_t number;
  uint8_t type;
  uint8_t prob;
  uint32_t unixTime;
  uint32_t millisAt;
  uint32_t session;
};

static const uint32_t RTC_MAGIC = 0x5241494E;
RTC_DATA_ATTR uint32_t rtcMagic = 0;
RTC_DATA_ATTR uint32_t wakeSession = 0;
RTC_DATA_ATTR bool timeValid = false;
RTC_DATA_ATTR bool queueOverflow = false;
RTC_DATA_ATTR uint8_t queueCount = 0;
RTC_DATA_ATTR QueuedEvent eventQueue[EVENT_QUEUE_SIZE];

struct Settings {
  uint16_t heartbeatMin;
  uint8_t nightStart;
  uint8_t nightEnd;
  uint32_t version;
};

Settings settings;
uint32_t bootId = 0;
uint32_t nextEventNumber = 1;

RainFilter rainFilter;

float features[64];
float lastRawProb = 0;
bool lastMeasurementOk = false;
bool micError = false;
bool mlError = false;
uint32_t lastFeatureMs = 0;
uint32_t lastModelUs = 0;
float audioPeak = 0, audioDc = 0, audioRms = 0;

static const int HISTORY = 20;
float probHistory[HISTORY];
int historyCount = 0;

bool firstReportDone = false;
unsigned long lastReportOkMs = 0;
unsigned long nextAttemptMs = 0;
uint8_t failCount = 0;
int lastSignal = 99;
const char *wakeReason = "power-on";

time_t nowUnix() { return time(nullptr); }

void setClock(uint32_t unixTime) {
  struct timeval tv = { (time_t)unixTime, 0 };
  settimeofday(&tv, nullptr);
  timeValid = true;
}
int localHour(time_t t) {
  struct tm local;
  localtime_r(&t, &local);
  return local.tm_hour;
}
String localTimeText(time_t t) {
  struct tm local;
  localtime_r(&t, &local);
  char text[24];
  strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local);
  return String(text);
}
uint32_t secondsUntilHour(int hour) {
  time_t now = nowUnix();
  struct tm local;
  localtime_r(&now, &local);
  local.tm_hour = hour;
  local.tm_min = 0;
  local.tm_sec = 0;
  local.tm_isdst = -1;
  time_t target = mktime(&local);
  if (target <= now) {
    local.tm_mday += 1;
    local.tm_isdst = -1;
    target = mktime(&local);
  }
  return (uint32_t)(target - now);
}
bool isNight() {
  if (!timeValid) return false;     // without a clock we never sleep
  int hour = localHour(nowUnix());
  if (settings.nightStart == settings.nightEnd) return false;
  if (settings.nightStart > settings.nightEnd) {
    return hour >= settings.nightStart || hour < settings.nightEnd;
  }
  return hour >= settings.nightStart && hour < settings.nightEnd;
}

void loadSettings() {
  prefs.begin("rainman", false);

  bootId = prefs.getUInt("bootid", 0);
  if (bootId == 0) {
    bootId = esp_random();
    if (bootId == 0) bootId = 1;
    prefs.putUInt("bootid", bootId);
  }

  nextEventNumber = prefs.getUInt("evno", 1);
  settings.heartbeatMin = prefs.getUShort("hb", DEFAULT_HEARTBEAT_MIN);
  settings.nightStart = prefs.getUChar("ns", DEFAULT_NIGHT_START);
  settings.nightEnd = prefs.getUChar("ne", DEFAULT_NIGHT_END);
  settings.version = prefs.getUInt("cv", 0);
}

void applyServerSettings(JsonObjectConst cfg, uint32_t version) {
  int hb = cfg["hb"] | (int)settings.heartbeatMin;
  int ns = cfg["ns"] | (int)settings.nightStart;
  int ne = cfg["ne"] | (int)settings.nightEnd;

  if (hb < 5 || hb > 180 || ns < 0 || ns > 23 || ne < 0 || ne > 23) {
    Serial.println("Server settings rejected (out of range).");
    return;
  }

  settings.heartbeatMin = hb;
  settings.nightStart = ns;
  settings.nightEnd = ne;
  settings.version = version;
  prefs.putUShort("hb", hb);
  prefs.putUChar("ns", ns);
  prefs.putUChar("ne", ne);
  prefs.putUInt("cv", version);

  Serial.printf("New settings: heartbeat %d min, night %d-%d h (v%lu)\n", hb, ns, ne, (unsigned long)version);
}

void queueEvent(EventType type, float filteredProb) {
  if (queueCount >= EVENT_QUEUE_SIZE) {
    memmove(&eventQueue[0], &eventQueue[1], sizeof(QueuedEvent) * (EVENT_QUEUE_SIZE - 1));
    queueCount--;
    queueOverflow = true;
  }
  QueuedEvent &e = eventQueue[queueCount++];
  e.number = nextEventNumber++;
  e.type = type;
  e.prob = (uint8_t)lroundf(constrain(filteredProb, 0.0f, 1.0f) * 100.0f);
  e.unixTime = timeValid ? (uint32_t)nowUnix() : 0;
  e.millisAt = millis();
  e.session = wakeSession;
  prefs.putUInt("evno", nextEventNumber);
}

uint32_t eventAgeSeconds(const QueuedEvent &e) {
  if (e.session == wakeSession) return (millis() - e.millisAt) / 1000;
  if (timeValid && e.unixTime > 0 && nowUnix() >= (time_t)e.unixTime) return nowUnix() - e.unixTime;
  return 0;
}

void removeConfirmedEvents(JsonArrayConst ack) {
  uint8_t kept = 0;
  for (uint8_t i = 0; i < queueCount; i++) {
    bool confirmed = false;
    for (JsonVariantConst n : ack) {
      if (n.as<uint32_t>() == eventQueue[i].number) {
        confirmed = true;
        break;
      }
    }
    if (!confirmed) eventQueue[kept++] = eventQueue[i];
  }
  queueCount = kept;
}

void initializePower() {
  Wire.begin(PMU_SDA_PIN, PMU_SCL_PIN);

  if (!PMU.begin(Wire, AXP2101_SLAVE_ADDRESS, PMU_SDA_PIN, PMU_SCL_PIN)) {
    Serial.println("ERROR: PMU initialization failed!");
    while (true) delay(1000);
  }
  PMU.disableTSPinMeasure();
  PMU.enableBattVoltageMeasure();
  PMU.disableDC3();
}

uint16_t batteryMillivolts() {
  if (!PMU.isBatteryConnect()) return 0;
  return PMU.getBattVoltage();
}

void setupMicrophone() {
  i2s_chan_config_t chanConfig = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  ESP_ERROR_CHECK(i2s_new_channel(&chanConfig, NULL, &micChannel));

  i2s_std_config_t stdConfig = {
    .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(32000),
    .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
    .gpio_cfg = {
      .mclk = I2S_GPIO_UNUSED,
      .bclk = (gpio_num_t)I2S_BCLK,
      .ws = (gpio_num_t)I2S_WS,
      .dout = I2S_GPIO_UNUSED,
      .din = (gpio_num_t)I2S_DIN,
      .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
    },
  };

  ESP_ERROR_CHECK(i2s_channel_init_std_mode(micChannel, &stdConfig));
}

bool recordWindow() {
  static int32_t i2sBuffer[1024];
  static float frame[512];

  const int frameSize = rain_frame_size();
  const int frames = rain_window_frames();

  if (i2s_channel_enable(micChannel) != ESP_OK) return false;
  unsigned long settleStart = millis();
  while (millis() - settleStart < MIC_SETTLE_MS) {
    size_t bytesRead = 0;
    i2s_channel_read(micChannel, i2sBuffer, sizeof(i2sBuffer), &bytesRead, 1000);
  }

  unsigned long computeTime = 0;
  double sum = 0, sumSquares = 0;
  float peak = 0;
  int32_t firstSample = 0;
  bool allEqual = true;
  bool ok = true;

  rain_window_start();

  for (int f = 0; f < frames && ok; f++) {
    int filled = 0;
    while (filled < frameSize) {
      size_t bytesRead = 0;
      size_t wanted = (frameSize - filled) * 2 * sizeof(int32_t);
      esp_err_t result = i2s_channel_read(micChannel, i2sBuffer, wanted, &bytesRead, 1000);
      if (result != ESP_OK || bytesRead == 0) {
        ok = false;
        break;
      }

      int stereoSamples = bytesRead / sizeof(int32_t);
      for (int i = 0; i < stereoSamples; i += 2) {
        int32_t sample = i2sBuffer[i] >> 8;
        if (f == 0 && filled == 0) firstSample = sample;
        if (sample != firstSample) allEqual = false;

        float x = sample / 8388608.0f;
        frame[filled++] = x;

        sum += x;
        sumSquares += (double)x * x;
        if (fabsf(x) > peak) peak = fabsf(x);
      }
    }

    if (!ok) break;
    unsigned long t0 = micros();
    rain_window_add_frame(frame);
    computeTime += micros() - t0;
  }

  i2s_channel_disable(micChannel);

  const double count = (double)frames * frameSize;
  audioDc = sum / count;
  audioRms = sqrt(sumSquares / count);
  audioPeak = peak;

  if (!ok || allEqual) return false;

  unsigned long t0 = micros();
  bool finished = rain_window_finish(features);
  computeTime += micros() - t0;
  lastFeatureMs = computeTime / 1000;

  return finished;
}

void measure() {
  lastMeasurementOk = recordWindow();
  micError = !lastMeasurementOk;

  if (!lastMeasurementOk) {
    Serial.println("Microphone: no usable audio.");
    return;
  }

  unsigned long t0 = micros();
  float prob = rain_model_probability(features);
  lastModelUs = micros() - t0;

  if (!isfinite(prob)) {
    mlError = true;
    Serial.println("ML model returned an invalid value.");
    return;
  }
  mlError = false;
  lastRawProb = prob;
  if (historyCount < HISTORY) {
    probHistory[historyCount++] = prob;
  } else {
    memmove(&probHistory[0], &probHistory[1], sizeof(float) * (HISTORY - 1));
    probHistory[HISTORY - 1] = prob;
  }

  bool changed = rain_filter_update(rainFilter, prob);

  Serial.printf("raw %.3f  conf %.3f  -> %s\n", prob, rainFilter.value, rainFilter.raining ? "RAIN" : "dry");

  if (changed) {
    queueEvent(rainFilter.raining ? EVENT_RAIN_START : EVENT_RAIN_END, rainFilter.value);
    Serial.println(rainFilter.raining ? "*** Rain started ***" : "*** Rain ended ***");
  }
}



//Modem

void pulsePowerKey() {
  digitalWrite(MODEM_PWRKEY_PIN, LOW);
  delay(100);
  digitalWrite(MODEM_PWRKEY_PIN, HIGH);
  delay(1000);
  digitalWrite(MODEM_PWRKEY_PIN, LOW);
}

bool modemOn() {
  Serial.println("Modem on...");

  PMU.setDC3Voltage(3000);
  PMU.enableDC3();
  delay(200);

  SerialAT.begin(115200, SERIAL_8N1, MODEM_RX_PIN, MODEM_TX_PIN);

  pinMode(MODEM_DTR_PIN, OUTPUT);
  digitalWrite(MODEM_DTR_PIN, LOW);
  pinMode(MODEM_PWRKEY_PIN, OUTPUT);

  pulsePowerKey();
  delay(3000);

  int tries = 0;
  while (!modem.testAT(1000)) {
    if (++tries % 10 == 0) pulsePowerKey();
    if (tries > 30) {
      Serial.println("Modem does not respond.");
      return false;
    }
  }

  if (!modem.init()) {
    Serial.println("Modem init failed.");
    return false;
  }

  netClient.setTimeout(5000);
  return true;
}

void modemOff() {
  netClient.stop();
  if (modem.isGprsConnected()) modem.gprsDisconnect();
  modem.sendAT("+CPOWD=1");
  modem.waitResponse(3000);
  delay(500);
  PMU.disableDC3();
  SerialAT.end();
  Serial.println("Modem off.");
}

bool connectNetwork() {
  modem.sendAT("+CGDCONT=1,\"IP\",\"" APN "\"");
  if (modem.waitResponse() != 1) {
    Serial.println("APN configuration failed.");
    return false;
  }

  if (!modem.waitForNetwork(NETWORK_TIMEOUT_MS)) {
    Serial.println("Network registration failed.");
    return false;
  }

  lastSignal = modem.getSignalQuality();

  if (!modem.gprsConnect(APN, GPRS_USER, GPRS_PASS)) {
    Serial.println("Mobile data connection failed.");
    return false;
  }

  Serial.printf("Online, signal %d\n", lastSignal);
  return true;
}

int httpPost(const char *path, const String &body, String &answer) {
  answer = "";
  netClient.stop();

  if (!netClient.connect(NET_HOST, NET_PORT)) {
    Serial.println("Connection to server failed.");
    return 0;
  }

  netClient.print("POST ");
  netClient.print(path);
  netClient.println(" HTTP/1.1");
  netClient.print("Host: ");
  netClient.println(NET_HOST);
  netClient.print("Authorization: Bearer ");
  netClient.println(UPDATE_SECRET);
  netClient.println("Content-Type: application/json");
  netClient.print("Content-Length: ");
  netClient.println(body.length());
  netClient.println("Connection: close");
  netClient.println();
  netClient.print(body);

  unsigned long start = millis();
  String line;
  int status = 0;
  int contentLength = -1;
  bool inBody = false;

  while (millis() - start < HTTP_TIMEOUT_MS) {
    if (!netClient.available()) {
      if (!netClient.connected()) break;
      delay(10);
      continue;
    }

    char c = netClient.read();

    if (inBody) {
      answer += c;
      if (contentLength >= 0 && (int)answer.length() >= contentLength) break;
      continue;
    }

    if (c == '\r') continue;
    if (c != '\n') {
      line += c;
      continue;
    }

    if (status == 0 && line.startsWith("HTTP/")) {
      status = line.substring(9, 12).toInt();
    } else if (line.length() == 0) {
      inBody = true;
      if (contentLength == 0) break;
    } else {
      String lower = line;
      lower.toLowerCase();
      if (lower.startsWith("content-length:")) contentLength = lower.substring(15).toInt();
    }
    line = "";
  }

  netClient.stop();
  return status;
}

void addErrors(JsonDocument &doc) {
  JsonArray err = doc["err"].to<JsonArray>();
  if (micError) err.add("MIC");
  if (mlError) err.add("ML");
  if (!timeValid) err.add("TIME");
  if (queueOverflow) err.add("QUEUE");
  if (failCount > 0) err.add("NETWORK");
  uint16_t battery = batteryMillivolts();
  if (battery > 0 && battery < LOW_BATTERY_MV) err.add("BATTERY");
  if (err.size() == 0) doc.remove("err");
}

String buildReport(uint32_t sleepSeconds) {
  JsonDocument doc;

  doc["id"] = DEVICE_ID;
  doc["b"] = bootId;
  doc["fw"] = FIRMWARE_VERSION;
  doc["t"] = timeValid ? (uint32_t)nowUnix() : 0;
  doc["st"] = rainFilter.raining ? "rain" : "dry";
  doc["p"] = (int)lroundf(rainFilter.value * 100.0f);
  if (lastSignal != 99) doc["sig"] = lastSignal;
  uint16_t battery = batteryMillivolts();
  if (battery > 0) doc["bat"] = battery;
  doc["cv"] = settings.version;

  uint32_t next = settings.heartbeatMin * 60UL;
  if (sleepSeconds > 0) {
    doc["sleep"] = sleepSeconds;
    next = sleepSeconds + 180;
  } else if (timeValid) {
    uint32_t untilNight = secondsUntilHour(settings.nightStart);
    if (untilNight < next) next = untilNight;
  }
  doc["next"] = next;
  addErrors(doc);
  if (queueCount > 0) {
    JsonArray ev = doc["ev"].to<JsonArray>();
    static const char *const names[] = {"rs", "re", "boot"};
    for (uint8_t i = 0; i < queueCount; i++) {
      JsonObject e = ev.add<JsonObject>();
      e["n"] = eventQueue[i].number;
      e["e"] = names[eventQueue[i].type];
      e["a"] = eventAgeSeconds(eventQueue[i]);
      if (eventQueue[i].type != EVENT_BOOT) e["p"] = eventQueue[i].prob;
    }
  }
  String body;
  serializeJson(doc, body);
  return body;
}

String buildDebugReport() {
  JsonDocument doc;

  doc["id"] = DEVICE_ID;
  doc["fw"] = FIRMWARE_VERSION;
  doc["uptimeS"] = millis() / 1000;
  doc["wake"] = wakeReason;
  doc["heapFree"] = ESP.getFreeHeap();

  JsonObject timeInfo = doc["time"].to<JsonObject>();
  timeInfo["unix"] = (uint32_t)nowUnix();
  timeInfo["local"] = localTimeText(nowUnix());
  timeInfo["synced"] = timeValid;
  timeInfo["night"] = isNight();

  JsonObject audio = doc["audio"].to<JsonObject>();
  audio["ok"] = lastMeasurementOk;
  audio["peak"] = audioPeak;
  audio["rms"] = audioRms;
  audio["dc"] = audioDc;

  JsonObject ml = doc["ml"].to<JsonObject>();
  ml["raw"] = lastRawProb;
  ml["filtered"] = rainFilter.value;
  ml["thrOn"] = rain_threshold_on();
  ml["thrOff"] = rain_threshold_off();
  ml["featureMs"] = lastFeatureMs;
  ml["modelUs"] = lastModelUs;
  JsonArray history = ml["history"].to<JsonArray>();
  for (int i = 0; i < historyCount; i++) history.add(serialized(String(probHistory[i], 3)));

  JsonObject decision = doc["decision"].to<JsonObject>();
  decision["state"] = rainFilter.raining ? "rain" : "dry";

  JsonObject featureValues = doc["features"].to<JsonObject>();
  for (int i = 0; i < rain_feature_count(); i++) {
    featureValues[rain_feature_name(i)] = serialized(String(features[i], 4));
  }

  JsonObject network = doc["network"].to<JsonObject>();
  network["signal"] = lastSignal;
  network["failedAttempts"] = failCount;
  network["pendingEvents"] = queueCount;
  network["beam"] = USE_SORACOM_BEAM;

  JsonObject config = doc["config"].to<JsonObject>();
  config["hb"] = settings.heartbeatMin;
  config["ns"] = settings.nightStart;
  config["ne"] = settings.nightEnd;
  config["cv"] = settings.version;
  doc["battery"] = batteryMillivolts();
  addErrors(doc);

  String body;
  serializeJson(doc, body);
  return body;
}

bool sendReport(uint32_t sleepSeconds) {
  bool ok = false;

  if (modemOn() && connectNetwork()) {
    String answer;
    String body = buildReport(sleepSeconds);
    Serial.println("Report: " + body);

    int status = httpPost("/api/report", body, answer);
    Serial.printf("Server: %d %s\n", status, answer.c_str());

    JsonDocument reply;
    if (status == 200 && !deserializeJson(reply, answer) && reply["ok"] == true) {
      ok = true;

      if (reply["now"].is<uint32_t>()) setClock(reply["now"].as<uint32_t>());
      removeConfirmedEvents(reply["ack"].as<JsonArrayConst>());
      queueOverflow = false;
      failCount = 0;

      if (reply["cfg"].is<JsonObjectConst>()) {
        applyServerSettings(reply["cfg"].as<JsonObjectConst>(), reply["cv"] | settings.version);
      }

      if (reply["dbg"] == 1) {
        Serial.println("Server asks for a debug report.");
        String debugAnswer;
        int debugStatus = httpPost("/api/debug-report", buildDebugReport(), debugAnswer);
        Serial.printf("Debug report: %d\n", debugStatus);
      }
    }
  }

  modemOff();

  if (ok) {
    firstReportDone = true;
    lastReportOkMs = millis();
    nextAttemptMs = 0;
  } else {
    if (failCount < 255) failCount++;
    uint8_t index = min<int>(failCount, sizeof(RETRY_MINUTES)) - 1;
    nextAttemptMs = millis() + RETRY_MINUTES[index] * 60000UL;
    Serial.printf("Report failed, next try in %d min.\n", RETRY_MINUTES[index]);
  }

  return ok;
}

bool reportDue() {
  if (nextAttemptMs != 0 && (long)(millis() - nextAttemptMs) < 0) return false;
  if (!firstReportDone) return true;
  if (queueCount > 0) return true;
  return millis() - lastReportOkMs >= settings.heartbeatMin * 60000UL;
}

void goToDeepSleep(uint32_t seconds) {
  Serial.printf("Deep sleep for %lu s (until about %02d:00).\n", (unsigned long)seconds, settings.nightEnd);
  Serial.flush();
  PMU.disableDC3();
  esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
  esp_deep_sleep_start();
}

void waitUntil(unsigned long targetMs) {
  long remaining = (long)(targetMs - millis());
  if (remaining <= 0) return;

#if USE_LIGHT_SLEEP
  Serial.flush();
  esp_sleep_enable_timer_wakeup((uint64_t)remaining * 1000ULL);
  esp_light_sleep_start();
#else
  delay(remaining);
#endif
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println();
  Serial.println("Rainman box starting...");

  setenv("TZ", TIME_ZONE, 1);
  tzset();

  initializePower();
  loadSettings();

  bool wokeFromSleep = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER && rtcMagic == RTC_MAGIC;

  if (wokeFromSleep) {
    wakeSession++;
    wakeReason = "night-end";
  } else {
    rtcMagic = RTC_MAGIC;
    wakeSession = 1;
    timeValid = false;
    queueCount = 0;
    queueOverflow = false;
    esp_reset_reason_t reason = esp_reset_reason();
    wakeReason = reason == ESP_RST_POWERON ? "power-on"
               : reason == ESP_RST_SW ? "software-reset"
               : reason == ESP_RST_PANIC ? "crash"
               : reason == ESP_RST_BROWNOUT ? "brownout"
               : reason == ESP_RST_TASK_WDT || reason == ESP_RST_INT_WDT || reason == ESP_RST_WDT ? "watchdog"
               : "reset";
  }

  if (wokeFromSleep && isNight()) {
    uint32_t remaining = secondsUntilHour(settings.nightEnd);
    if (remaining > 120) goToDeepSleep(remaining);
  }
  if (!wokeFromSleep) queueEvent(EVENT_BOOT, 0);

  setupMicrophone();
  rain_filter_reset(rainFilter);
  Serial.printf("Boot id %lu, wake: %s, %d features\n", (unsigned long)bootId, wakeReason, rain_feature_count());
}

void loop() {
  unsigned long cycleStart = millis();

  measure();

  if (isNight()) {
    uint32_t sleepSeconds = secondsUntilHour(settings.nightEnd);
    sendReport(sleepSeconds);
    goToDeepSleep(sleepSeconds);
  }
  if (reportDue()) {
    sendReport(0);
  }
  waitUntil(cycleStart + CYCLE_MS);
}
