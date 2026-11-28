#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <WiFiSetup.h>
#include <LittleFS.h>
#include <time.h>
#include <cerrno>

const char *AP_NAME = "ESP-OnDemand-Setup";
const char *AP_PASS = "12345678";

const char *CSV_PATH = "/data.csv";
const char *TMP_CSV_PATH = "/data_clean.tmp";
const char *RELAY_STATE_PATH = "/relay_state.txt";
const char *RELAY_AUTO_PATH = "/relay_auto.txt";
const char *CSV_LIMIT_PATH = "/csv_limit.txt";
const char *LOG_INTERVAL_PATH = "/log_interval.txt";
const char *TZ_INFO = "EET-2EEST,M3.5.0/3,M10.5.0/4";

static const short RELAY_PIN = D2; // GPIO 4 (Active LOW)

static const unsigned long MIN_LOG_INTERVAL_SEC = 2UL;
static const unsigned long MAX_LOG_INTERVAL_SEC = 3600UL;
static const unsigned long DEFAULT_LOG_INTERVAL_SEC = 10UL;

static const unsigned long AUTO_CLEAN_CHECK_MS = 15000;    // Перевірка розміру кожні 15 с
static const unsigned long AUTO_CLEAN_COOLDOWN_MS = 60000; // Пауза між автоочищеннями 60 с
static const size_t MIN_CSV_SIZE_BYTES = 1024;             // 1 КБ мінімум
static const size_t MAX_CSV_SIZE_BYTES = 524288;           // 512 КБ максимум
static const size_t DEFAULT_CSV_SIZE_BYTES = 16384;        // 16 КБ за замовчуванням
static const unsigned long CONNECT_TIMEOUT_MS = 30000;
static const unsigned long RESTART_DELAY_MS = 10000;
static const unsigned long MIN_VALID_UNIX_TIME = 1700000000UL;
static const size_t MAX_CHART_POINTS = 120;

WiFiSetup wm;
ESP8266WebServer server(80);

enum States
{
  CONNECTING,
  SUCCESS,
  FAILED
};

States cur_state = CONNECTING;

bool relayState = false;       // false = OFF (HIGH), true = ON (LOW)
bool relayAutoMode = false;    // true = керування за порогом значень
char relaySource = 'b';        // 'a' = value_a, 'b' = value_b
bool relayTriggerAbove = true; // true = ON при value > threshold, false = ON при value < threshold
float relayThreshold = 45.0f;
float relayHysteresis = 2.0f; // Зона гістерезису (>= 0)

float lastValA = 0.0f;
float lastValB = 0.0f;

bool serverStarted = false;
bool ntpConfigured = false;
bool pendingPortalToggle = false;
unsigned long portalTriggerMs = 0;

unsigned long logIntervalSec = DEFAULT_LOG_INTERVAL_SEC;
unsigned long logIntervalMs = DEFAULT_LOG_INTERVAL_SEC * 1000UL;

size_t maxCsvSizeBytes = DEFAULT_CSV_SIZE_BYTES;
size_t autoCleanCount = 0;
String lastAutoCleanStatus = "Очікування (норма)";
String lastAutoCleanTime = "--";

unsigned long lastLogMs = 0;
unsigned long lastAutoCleanCheckMs = 0;
unsigned long lastAutoCleanRunMs = 0;
bool hasAutoCleanRun = false;

unsigned long last_time_connecting = 0;
unsigned long last_time_wm = 0;
unsigned long start_attempt_time = 0;
unsigned long failed_entered_time = 0;

struct CsvRecord
{
  String iso_time;
  unsigned long unix_time;
  float value_a;
  float value_b;
};

struct CleanStats
{
  size_t totalLines = 0;
  size_t keptRecords = 0;
  size_t skippedInvalidFormat = 0;
  size_t skippedUnsyncedTime = 0;
  size_t skippedDuplicateOrOutOfOrder = 0;
  size_t skippedBadValues = 0;
};

String jsonEscape(const String &s)
{
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++)
  {
    char c = s[i];
    if (c == '"' || c == '\\')
    {
      out += '\\';
      out += c;
    }
    else if (c == '\n')
    {
      out += "\\n";
    }
    else if (c == '\r')
    {
      out += "\\r";
    }
    else
    {
      out += c;
    }
  }
  return out;
}

void setLogIntervalSec(unsigned long sec)
{
  if (sec < MIN_LOG_INTERVAL_SEC)
    sec = MIN_LOG_INTERVAL_SEC;
  if (sec > MAX_LOG_INTERVAL_SEC)
    sec = MAX_LOG_INTERVAL_SEC;
  logIntervalSec = sec;
  logIntervalMs = sec * 1000UL;
}

void saveLogInterval()
{
  File f = LittleFS.open(LOG_INTERVAL_PATH, "w");
  if (f)
  {
    f.println(logIntervalSec);
    f.close();
  }
}

void loadLogInterval()
{
  setLogIntervalSec(DEFAULT_LOG_INTERVAL_SEC);
  if (LittleFS.exists(LOG_INTERVAL_PATH))
  {
    File f = LittleFS.open(LOG_INTERVAL_PATH, "r");
    if (f)
    {
      String s = f.readString();
      s.trim();
      char *endPtr = nullptr;
      unsigned long val = strtoul(s.c_str(), &endPtr, 10);
      if (endPtr != s.c_str() && *endPtr == '\0' && val >= MIN_LOG_INTERVAL_SEC && val <= MAX_LOG_INTERVAL_SEC)
      {
        setLogIntervalSec(val);
      }
      f.close();
    }
  }
}

void applyRelayPin()
{
  digitalWrite(RELAY_PIN, relayState ? LOW : HIGH);
}

void saveRelayState()
{
  File f = LittleFS.open(RELAY_STATE_PATH, "w");
  if (f)
  {
    f.print(relayState ? "1" : "0");
    f.close();
  }
}

void setRelayOutput(bool desiredState, bool persist = true)
{
  bool changed = (relayState != desiredState);
  relayState = desiredState;
  applyRelayPin();
  if (persist && changed)
  {
    saveRelayState();
  }
}

void loadRelayState()
{
  relayState = false;
  if (LittleFS.exists(RELAY_STATE_PATH))
  {
    File f = LittleFS.open(RELAY_STATE_PATH, "r");
    if (f)
    {
      String s = f.readString();
      s.trim();
      relayState = (s == "1");
      f.close();
    }
  }
  applyRelayPin();
}

void saveRelayAutoConfig()
{
  File f = LittleFS.open(RELAY_AUTO_PATH, "w");
  if (f)
  {
    f.printf("%d,%c,%d,%.4f,%.4f\n",
             relayAutoMode ? 1 : 0,
             relaySource,
             relayTriggerAbove ? 1 : 0,
             relayThreshold,
             relayHysteresis);
    f.close();
  }
}

void loadRelayAutoConfig()
{
  relayAutoMode = false;
  relaySource = 'b';
  relayTriggerAbove = true;
  relayThreshold = 45.0f;
  relayHysteresis = 2.0f;

  if (LittleFS.exists(RELAY_AUTO_PATH))
  {
    File f = LittleFS.open(RELAY_AUTO_PATH, "r");
    if (f)
    {
      String line = f.readStringUntil('\n');
      line.trim();
      f.close();

      int c1 = line.indexOf(',');
      int c2 = line.indexOf(',', c1 + 1);
      int c3 = line.indexOf(',', c2 + 1);
      int c4 = line.indexOf(',', c3 + 1);
      if (c1 > 0 && c2 > c1 + 1 && c3 > c2 + 1)
      {
        String sAuto = line.substring(0, c1);
        String sSrc = line.substring(c1 + 1, c2);
        String sCond = line.substring(c2 + 1, c3);
        String sThr = (c4 > c3 + 1) ? line.substring(c3 + 1, c4) : line.substring(c3 + 1);

        sAuto.trim();
        sSrc.trim();
        sCond.trim();
        sThr.trim();

        relayAutoMode = (sAuto == "1");
        if (sSrc == "a" || sSrc == "b")
        {
          relaySource = sSrc[0];
        }
        relayTriggerAbove = (sCond == "1");

        char *endPtr = nullptr;
        float thr = strtof(sThr.c_str(), &endPtr);
        if (endPtr != sThr.c_str() && isfinite(thr))
        {
          relayThreshold = thr;
        }

        if (c4 > c3 + 1)
        {
          String sHyst = line.substring(c4 + 1);
          sHyst.trim();
          float hyst = strtof(sHyst.c_str(), &endPtr);
          if (endPtr != sHyst.c_str() && isfinite(hyst) && hyst >= 0.0f)
          {
            relayHysteresis = hyst;
          }
        }
      }
    }
  }
}

void evaluateRelayAutoMode(float valA, float valB)
{
  if (!relayAutoMode)
  {
    return;
  }

  float metric = (relaySource == 'a') ? valA : valB;
  if (!isfinite(metric))
  {
    return;
  }

  float hyst = (isfinite(relayHysteresis) && relayHysteresis >= 0.0f) ? relayHysteresis : 0.0f;
  bool nextState = relayState;

  if (relayTriggerAbove)
  {
    if (metric > relayThreshold)
    {
      nextState = true;
    }
    else if (metric < (relayThreshold - hyst))
    {
      nextState = false;
    }
  }
  else
  {
    if (metric < relayThreshold)
    {
      nextState = true;
    }
    else if (metric > (relayThreshold + hyst))
    {
      nextState = false;
    }
  }

  setRelayOutput(nextState, true);
}

void saveCsvLimit()
{
  File f = LittleFS.open(CSV_LIMIT_PATH, "w");
  if (f)
  {
    f.println((unsigned long)maxCsvSizeBytes);
    f.close();
  }
}

void loadCsvLimit()
{
  maxCsvSizeBytes = DEFAULT_CSV_SIZE_BYTES;
  if (LittleFS.exists(CSV_LIMIT_PATH))
  {
    File f = LittleFS.open(CSV_LIMIT_PATH, "r");
    if (f)
    {
      String s = f.readString();
      s.trim();
      unsigned long val = strtoul(s.c_str(), nullptr, 10);
      if (val >= MIN_CSV_SIZE_BYTES && val <= MAX_CSV_SIZE_BYTES)
      {
        maxCsvSizeBytes = (size_t)val;
      }
      f.close();
    }
  }
}

void ensureNtpStarted()
{
  if (!ntpConfigured && WiFi.status() == WL_CONNECTED)
  {
    configTzTime(TZ_INFO, "pool.ntp.org", "time.nist.gov");
    ntpConfigured = true;
  }
}

String isoTimeNow()
{
  time_t now = time(nullptr);
  if (now < (time_t)MIN_VALID_UNIX_TIME)
    return "1970-01-01T00:00:00";
  struct tm tmInfo;
  localtime_r(&now, &tmInfo);
  char buf[25];
  strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tmInfo);
  return String(buf);
}

void ensureCsvHeader()
{
  if (!LittleFS.exists(CSV_PATH))
  {
    File f = LittleFS.open(CSV_PATH, "w");
    if (f)
    {
      f.println("iso_time,unix_time,value_a,value_b");
      f.close();
    }
  }
}

size_t csvSizeBytes()
{
  if (!LittleFS.exists(CSV_PATH))
    return 0;
  File f = LittleFS.open(CSV_PATH, "r");
  if (!f)
    return 0;
  size_t s = f.size();
  f.close();
  return s;
}

void logSample()
{
  ensureCsvHeader();

  time_t now = time(nullptr);
  float valA = analogRead(A0) * (3.3f / 1023.0f);
  float valB = (float)(ESP.getFreeHeap()) / 1024.0f;

  lastValA = valA;
  lastValB = valB;

  evaluateRelayAutoMode(valA, valB);

  File f = LittleFS.open(CSV_PATH, "a");
  if (!f)
  {
    Serial.println("Помилка відкриття CSV для запису");
    return;
  }
  f.print(isoTimeNow());
  f.print(",");
  f.print((long)now);
  f.print(",");
  f.print(valA, 3);
  f.print(",");
  f.println(valB, 2);
  f.close();
}

bool parseCsvLine(const String &rawLine, CsvRecord &out)
{
  String line = rawLine;
  line.trim();
  if (line.length() == 0 || line.startsWith("iso_time,"))
  {
    return false;
  }

  short c1 = line.indexOf(',');
  if (c1 < 0)
    return false;

  short c2 = line.indexOf(',', c1 + 1);
  if (c2 < 0)
    return false;

  short c3 = line.indexOf(',', c2 + 1);
  if (c3 < 0)
    return false;

  if (line.indexOf(',', c3 + 1) >= 0)
  {
    return false;
  }

  String sIso = line.substring(0, c1);
  String sUnix = line.substring(c1 + 1, c2);
  String sValA = line.substring(c2 + 1, c3);
  String sValB = line.substring(c3 + 1);

  sIso.trim();
  sUnix.trim();
  sValA.trim();
  sValB.trim();

  if (sIso.length() < 10 || sUnix.length() == 0 || sValA.length() == 0 || sValB.length() == 0)
  {
    return false;
  }

  char *endPtr = nullptr;
  errno = 0;
  unsigned long uTime = strtoul(sUnix.c_str(), &endPtr, 10);
  if (errno != 0 || endPtr == sUnix.c_str() || *endPtr != '\0')
  {
    return false;
  }

  float vA = strtof(sValA.c_str(), &endPtr);
  if (endPtr == sValA.c_str() || *endPtr != '\0' || !isfinite(vA))
  {
    return false;
  }

  float vB = strtof(sValB.c_str(), &endPtr);
  if (endPtr == sValB.c_str() || *endPtr != '\0' || !isfinite(vB))
  {
    return false;
  }

  out.iso_time = sIso;
  out.unix_time = uTime;
  out.value_a = vA;
  out.value_b = vB;
  return true;
}

bool cleanCsvFile(const char *srcPath, const char *tmpPath, CleanStats *statsOut = nullptr)
{
  CleanStats stats;

  File srcFile = LittleFS.open(srcPath, "r");
  if (!srcFile)
  {
    return false;
  }

  if (LittleFS.exists(tmpPath))
  {
    LittleFS.remove(tmpPath);
  }

  File tmpFile = LittleFS.open(tmpPath, "w");
  if (!tmpFile)
  {
    srcFile.close();
    return false;
  }

  tmpFile.println("iso_time,unix_time,value_a,value_b");

  bool hasLastValid = false;
  unsigned long lastValidUnix = 0;

  while (srcFile.available())
  {
    String line = srcFile.readStringUntil('\n');
    String trimmed = line;
    trimmed.trim();

    if (trimmed.length() == 0 || trimmed.startsWith("iso_time,"))
    {
      continue;
    }

    stats.totalLines++;

    CsvRecord rec;
    if (!parseCsvLine(trimmed, rec))
    {
      stats.skippedInvalidFormat++;
      continue;
    }

    if (rec.iso_time.startsWith("1970-01-01") || rec.unix_time < MIN_VALID_UNIX_TIME)
    {
      stats.skippedUnsyncedTime++;
      continue;
    }

    if (rec.value_a < 0.0f || rec.value_a > 10.0f || rec.value_b < -50.0f || rec.value_b > 150.0f)
    {
      stats.skippedBadValues++;
      continue;
    }

    if (hasLastValid && rec.unix_time <= lastValidUnix)
    {
      stats.skippedDuplicateOrOutOfOrder++;
      continue;
    }

    tmpFile.printf("%s,%lu,%.3f,%.2f\n",
                   rec.iso_time.c_str(),
                   rec.unix_time,
                   rec.value_a,
                   rec.value_b);

    hasLastValid = true;
    lastValidUnix = rec.unix_time;
    stats.keptRecords++;
    yield();
  }

  tmpFile.flush();
  tmpFile.close();
  srcFile.close();

  if (!LittleFS.remove(srcPath))
  {
    LittleFS.remove(tmpPath);
    return false;
  }

  if (!LittleFS.rename(tmpPath, srcPath))
  {
    return false;
  }

  if (statsOut != nullptr)
  {
    *statsOut = stats;
  }
  return true;
}

bool trimOldestRecordsToSize(const char *srcPath, const char *tmpPath, size_t targetBytes)
{
  if (!LittleFS.exists(srcPath))
    return false;

  File srcFile = LittleFS.open(srcPath, "r");
  if (!srcFile)
    return false;

  size_t curSize = srcFile.size();
  if (curSize <= targetBytes)
  {
    srcFile.close();
    return true;
  }

  size_t bytesToDrop = (curSize - targetBytes) + 512;
  size_t skippedBytes = 0;
  bool headerSkipped = false;

  if (LittleFS.exists(tmpPath))
  {
    LittleFS.remove(tmpPath);
  }

  File tmpFile = LittleFS.open(tmpPath, "w");
  if (!tmpFile)
  {
    srcFile.close();
    return false;
  }

  tmpFile.println("iso_time,unix_time,value_a,value_b");

  while (srcFile.available())
  {
    String line = srcFile.readStringUntil('\n');
    size_t lineLen = line.length() + 1;
    String trimmed = line;
    trimmed.trim();

    if (!headerSkipped && trimmed.startsWith("iso_time,"))
    {
      headerSkipped = true;
      continue;
    }

    if (trimmed.length() == 0)
      continue;

    if (skippedBytes < bytesToDrop && srcFile.available())
    {
      skippedBytes += lineLen;
      continue;
    }

    tmpFile.println(trimmed);
  }

  tmpFile.flush();
  tmpFile.close();
  srcFile.close();

  if (!LittleFS.remove(srcPath))
  {
    LittleFS.remove(tmpPath);
    return false;
  }

  return LittleFS.rename(tmpPath, srcPath);
}

bool runAutoCleanNow(unsigned long nowMs, bool forceIgnoreCooldown = false)
{
  if (!forceIgnoreCooldown && hasAutoCleanRun && (nowMs - lastAutoCleanRunMs < AUTO_CLEAN_COOLDOWN_MS))
  {
    return false;
  }

  size_t beforeSize = csvSizeBytes();
  if (beforeSize <= maxCsvSizeBytes)
  {
    return false;
  }

  Serial.printf("CSV size (%u B) > limit (%u B). Running auto-clean...\n",
                (unsigned)beforeSize, (unsigned)maxCsvSizeBytes);

  CleanStats stats;
  if (!cleanCsvFile(CSV_PATH, TMP_CSV_PATH, &stats))
  {
    lastAutoCleanStatus = "Помилка очищення";
    lastAutoCleanTime = isoTimeNow();
    return false;
  }

  bool trimmed = false;
  if (csvSizeBytes() > maxCsvSizeBytes)
  {
    trimmed = trimOldestRecordsToSize(CSV_PATH, TMP_CSV_PATH, (maxCsvSizeBytes * 3) / 4);
  }

  size_t afterSize = csvSizeBytes();
  autoCleanCount++;
  hasAutoCleanRun = true;
  lastAutoCleanRunMs = nowMs;
  lastAutoCleanTime = isoTimeNow();
  lastAutoCleanStatus = String(beforeSize) + "B -> " + String(afterSize) + "B" + (trimmed ? " (trimmed)" : "");

  Serial.printf("Auto-clean #%u done: %s\n", (unsigned)autoCleanCount, lastAutoCleanStatus.c_str());
  return true;
}

void checkAutoCleanCsv(unsigned long nowMs)
{
  if (nowMs - lastAutoCleanCheckMs < AUTO_CLEAN_CHECK_MS)
  {
    return;
  }
  lastAutoCleanCheckMs = nowMs;
  runAutoCleanNow(nowMs, false);
}

void togglePortal()
{
  if (wm.getConfigPortalActive())
  {
    Serial.println("Stopping Config Portal...");
    wm.stopConfigPortal();
    if (wm.getWiFiIsSaved())
    {
      Serial.printf("Reconnecting to saved SSID: %s\n", wm.getWiFiSSID().c_str());
      WiFi.begin(wm.getWiFiSSID().c_str(), wm.getWiFiPass().c_str());
    }
  }
  else
  {
    Serial.println("Starting Config Portal on demand...");
    if (WiFi.status() == WL_CONNECTED)
    {
      WiFi.disconnect();
    }
    wm.startConfigPortal(AP_NAME, AP_PASS);
    Serial.printf("Config Portal active at http://192.168.4.1 (AP: %s)\n", AP_NAME);
  }
}

void printHelp()
{
  Serial.println("\nSerial Commands:");
  Serial.println(" 'p' - Toggle Config Portal on / off");
  Serial.println(" 'r' - Reset Wi-Fi credentials");
  Serial.println(" 's' - Print status");
  Serial.println(" 'c' - Clean anomalies in /data.csv");
  Serial.println(" 'h' - Print help");
}

void handleRoot()
{
  FSInfo fsInfo;
  LittleFS.info(fsInfo);

  bool connected = (WiFi.status() == WL_CONNECTED);
  bool portalActive = wm.getConfigPortalActive();

  String html = R"rawliteral(
<!DOCTYPE html>
<html lang="uk">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>ESP8266 Logger, Relay & WiFiSetup</title>
  <style>
    body { font-family: Arial, sans-serif; max-width: 960px; margin: 24px auto; padding: 0 16px; background: #f4f6f9; color: #1b2430; }
    .card { background: #fff; padding: 18px 20px; border-radius: 10px; box-shadow: 0 4px 14px rgba(0,0,0,0.06); margin-bottom: 16px; }
    .actions { display: flex; flex-wrap: wrap; gap: 10px; margin-bottom: 14px; align-items: center; }
    .settings-grid { display: flex; flex-wrap: wrap; gap: 12px; margin-bottom: 14px; }
    .cfg-box { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; padding: 10px 12px; background: #f8fafc; border: 1px solid #e2e8f0; border-radius: 8px; }
    .cfg-box input, .cfg-box select { padding: 7px 9px; border: 1px solid #cbd5e1; border-radius: 6px; font-size: 14px; background: #fff; }
    .cfg-box input[type="number"] { width: 100px; }
    .btn { display: inline-block; padding: 10px 16px; text-decoration: none; border: none; border-radius: 6px; font-size: 14px; font-weight: bold; cursor: pointer; background: #1f6feb; color: #fff; }
    .btn.sm { padding: 8px 14px; }
    .btn.warn { background: #9a6700; }
    .btn.danger { background: #cf222e; }
    .btn.relay-on { background: #08783c; }
    .btn.relay-off { background: #475569; }
    .btn.portal { background: #6f42c1; }
    .badge { padding: 5px 10px; border-radius: 999px; font-size: 12px; font-weight: bold; }
    .badge.on { background: #d1e7dd; color: #0f5132; }
    .badge.off { background: #e2e8f0; color: #334155; }
    .meta { display: grid; grid-template-columns: repeat(auto-fit, minmax(185px, 1fr)); gap: 10px; font-size: 14px; }
    .box { background: #f6f8fa; padding: 10px 12px; border-radius: 6px; }
    svg { width: 100%; height: 250px; border: 1px solid #e1e6ed; border-radius: 8px; background: #fafbfd; }
    .legend { font-size: 13px; margin-top: 8px; display: flex; flex-wrap: wrap; gap: 18px; }
    .status-msg { font-size: 13px; color: #0f5132; background: #d1e7dd; padding: 8px 12px; border-radius: 6px; display: none; margin-top: 10px; }
  </style>
</head>
<body>
  <div class="card">
    <h1>ESP8266 CSV Logger, Relay & WiFiSetup</h1>
    <div class="meta">
      <div class="box"><strong>Wi-Fi / IP:</strong><br>)rawliteral";
  html += connected ? (WiFi.SSID() + " (" + WiFi.localIP().toString() + ")") : (portalActive ? "Portal: 192.168.4.1" : "Відключено");
  html += R"rawliteral(</div>
      <div class="box"><strong>Час пристрою:</strong><br>)rawliteral";
  html += isoTimeNow();
  html += R"rawliteral(</div>
      <div class="box"><strong>Інтервал логування:</strong><br><span id="intervalSecText">)rawliteral";
  html += String(logIntervalSec);
  html += R"rawliteral(</span> с</div>
      <div class="box"><strong>Розмір CSV / Ліміт:</strong><br><span id="csvSize">)rawliteral";
  html += String(csvSizeBytes());
  html += R"rawliteral(</span> / <span id="csvLimit">)rawliteral";
  html += String((unsigned)maxCsvSizeBytes);
  html += R"rawliteral(</span> Б (FS: )rawliteral";
  html += String(fsInfo.usedBytes);
  html += "/";
  html += String(fsInfo.totalBytes);
  html += R"rawliteral( Б)</div>
      <div class="box"><strong>Автоочищення:</strong><br><span id="autoCleanInfo">)rawliteral";
  html += jsonEscape(lastAutoCleanStatus);
  html += R"rawliteral(</span> (разів: <span id="autoCleanCount">)rawliteral";
  html += String((unsigned)autoCleanCount);
  html += R"rawliteral(</span>)</div>
      <div class="box"><strong>Реле (D2 / GPIO 4):</strong><br><span id="relayBadge" class="badge )rawliteral";
  html += relayState ? "on\">УВІМКНЕНО (ON)" : "off\">ВИМКНЕНО (OFF)";
  html += R"rawliteral(</span> <span id="relayModeText" style="font-size:12px;color:#475569;">()rawliteral";
  html += relayAutoMode ? "AUTO" : "MANUAL";
  html += R"rawliteral()</span></div>
    </div>
  </div>

  <div class="card">
    <div class="actions">
      <button id="relayBtn" class="btn )rawliteral";
  html += relayState ? "relay-on" : "relay-off";
  html += R"rawliteral(" onclick="toggleRelay()">Перемкнути реле (D2)</button>
      <a class="btn" href="/download">Завантажити data.csv</a>
      <button class="btn warn" onclick="cleanCsv()">Очистити аномалії (/api/clean)</button>
      <a class="btn portal" href="/portal" onclick="return confirm('Запустити Config Portal (192.168.4.1)? З’єднання з поточною мережею тимчасово розірветься.')">WiFi Config Portal</a>
      <a class="btn danger" href="/clear" onclick="return confirm('Повністю очистити CSV файл?')">Скинути CSV</a>
    </div>

    <div class="settings-grid">
      <div class="cfg-box">
        <label><input id="autoRelayChk" type="checkbox" )rawliteral";
  html += relayAutoMode ? "checked" : "";
  html += R"rawliteral(> <strong>Авторежим</strong></label>
        <select id="autoSourceSel">
          <option value="b" )rawliteral";
  html += (relaySource == 'b') ? "selected" : "";
  html += R"rawliteral(>value_b</option>
          <option value="a" )rawliteral";
  html += (relaySource == 'a') ? "selected" : "";
  html += R"rawliteral(>value_a</option>
        </select>
        <select id="autoCondSel">
          <option value="above" )rawliteral";
  html += relayTriggerAbove ? "selected" : "";
  html += R"rawliteral(>ON якщо &gt;</option>
          <option value="below" )rawliteral";
  html += !relayTriggerAbove ? "selected" : "";
  html += R"rawliteral(>ON якщо &lt;</option>
        </select>
        <label for="autoThrInput">Поріг:</label>
        <input id="autoThrInput" type="number" step="0.01" value=")rawliteral";
  html += String(relayThreshold, 2);
  html += R"rawliteral(">
        <label for="autoHystInput">Гістерезис:</label>
        <input id="autoHystInput" type="number" min="0" step="0.01" value=")rawliteral";
  html += String(relayHysteresis, 2);
  html += R"rawliteral(">
        <button class="btn sm" onclick="saveAutoRelay()">Зберегти авторежим</button>
      </div>

      <div class="cfg-box">
        <label for="intervalInput"><strong>Інтервал (с):</strong></label>
        <input id="intervalInput" type="number" min=")rawliteral";
  html += String(MIN_LOG_INTERVAL_SEC);
  html += R"rawliteral(" max=")rawliteral";
  html += String(MAX_LOG_INTERVAL_SEC);
  html += R"rawliteral(" step="1" value=")rawliteral";
  html += String(logIntervalSec);
  html += R"rawliteral(">
        <button class="btn sm" onclick="saveInterval()">Зберегти інтервал</button>
      </div>

      <div class="cfg-box">
        <label for="limitInput"><strong>Ліміт CSV (Б):</strong></label>
        <input id="limitInput" type="number" min=")rawliteral";
  html += String((unsigned)MIN_CSV_SIZE_BYTES);
  html += R"rawliteral(" max=")rawliteral";
  html += String((unsigned)MAX_CSV_SIZE_BYTES);
  html += R"rawliteral(" step="512" value=")rawliteral";
  html += String((unsigned)maxCsvSizeBytes);
  html += R"rawliteral(">
        <button class="btn sm" onclick="saveLimit()">Зберегти ліміт</button>
      </div>
    </div>

    <div style="font-size:12px;color:#475569;margin-bottom:10px;">Останнє автоочищення: <strong id="lastCleanTime">)rawliteral";
  html += jsonEscape(lastAutoCleanTime);
  html += R"rawliteral(</strong></div>

    <div id="cleanMsg" class="status-msg"></div>
    <svg id="chart" viewBox="0 0 800 250" preserveAspectRatio="none">
      <line x1="45" y1="200" x2="780" y2="200" stroke="#cbd5e1" stroke-width="1"/>
      <line x1="45" y1="20" x2="45" y2="200" stroke="#cbd5e1" stroke-width="1"/>
      <polyline id="lineA" fill="none" stroke="#1f6feb" stroke-width="2" points=""/>
      <polyline id="lineB" fill="none" stroke="#08783c" stroke-width="2" points=""/>
      <text id="lblStart" x="45" y="222" font-size="11" fill="#475569" text-anchor="start">--</text>
      <text id="lblMid" x="412" y="222" font-size="11" fill="#475569" text-anchor="middle">--</text>
      <text id="lblEnd" x="780" y="222" font-size="11" fill="#475569" text-anchor="end">--</text>
    </svg>
    <div class="legend">
      <span><strong style="color:#1f6feb;">— value_a</strong> (<span id="lastA">--</span>)</span>
      <span><strong style="color:#08783c;">— value_b</strong> (<span id="lastB">--</span>)</span>
      <span>Логіка реле: <strong id="thrSummary">--</strong></span>
      <span>Останній час: <strong id="lastTime">--</strong></span>
      <span>Точок: <strong id="ptCount">0</strong></span>
    </div>
  </div>

  <script>
    function formatLabel(isoStr) {
      if (!isoStr) return "--";
      if (isoStr.startsWith("1970-01-01")) return "1970-01-01";
      const parts = isoStr.split("T");
      return parts.length > 1 ? parts[1] : isoStr;
    }

    function drawSeries(points, selector, key, minV, maxV) {
      const el = document.getElementById(selector);
      if (!points.length) { el.setAttribute("points", ""); return; }
      const x0 = 50, x1 = 775, y0 = 20, y1 = 195;
      const spanV = (maxV - minV) || 1;
      const coords = points.map((p, idx) => {
        const x = points.length === 1 ? (x0 + x1) / 2 : x0 + (idx / (points.length - 1)) * (x1 - x0);
        const norm = (p[key] - minV) / spanV;
        const y = y1 - Math.max(0, Math.min(1, norm)) * (y1 - y0);
        return `${x.toFixed(1)},${y.toFixed(1)}`;
      });
      el.setAttribute("points", coords.join(" "));
    }

    function updateRelayUi(isOn, isAuto) {
      const badge = document.getElementById("relayBadge");
      const btn = document.getElementById("relayBtn");
      const modeText = document.getElementById("relayModeText");
      badge.className = "badge " + (isOn ? "on" : "off");
      badge.textContent = isOn ? "УВІМКНЕНО (ON)" : "ВИМКНЕНО (OFF)";
      btn.className = "btn " + (isOn ? "relay-on" : "relay-off");
      if (typeof isAuto !== "undefined" && modeText) {
        modeText.textContent = isAuto ? "(AUTO)" : "(MANUAL)";
      }
    }

    function updateThrSummary(isAuto, src, cond, thr, hyst) {
      const el = document.getElementById("thrSummary");
      if (!el) return;
      const tNum = Number(thr);
      const hNum = Math.max(0, Number(hyst ?? 0));
      if (cond === "above") {
        el.textContent = `${isAuto ? "AUTO" : "OFF"}: value_${src} > ${tNum.toFixed(2)}, OFF < ${(tNum - hNum).toFixed(2)} (h=${hNum.toFixed(2)})`;
      } else {
        el.textContent = `${isAuto ? "AUTO" : "OFF"}: value_${src} < ${tNum.toFixed(2)}, OFF > ${(tNum + hNum).toFixed(2)} (h=${hNum.toFixed(2)})`;
      }
    }

    function showStatus(text) {
      const msg = document.getElementById("cleanMsg");
      msg.style.display = "block";
      msg.textContent = text;
    }

    async function toggleRelay() {
      const r = await fetch("/api/relay");
      if (!r.ok) return;
      const d = await r.json();
      updateRelayUi(Boolean(d.relay), Boolean(d.auto));
      const chk = document.getElementById("autoRelayChk");
      if (chk) chk.checked = Boolean(d.auto);
      updateThrSummary(Boolean(d.auto), d.source || "b", d.cond || "above", d.threshold ?? 45, d.hysteresis ?? 2);
    }

    async function saveAutoRelay() {
      const enabled = document.getElementById("autoRelayChk").checked ? 1 : 0;
      const source = document.getElementById("autoSourceSel").value;
      const cond = document.getElementById("autoCondSel").value;
      const thr = parseFloat(document.getElementById("autoThrInput").value);
      const hyst = parseFloat(document.getElementById("autoHystInput").value);
      if (isNaN(thr) || !isFinite(thr) || isNaN(hyst) || !isFinite(hyst) || hyst < 0) {
        showStatus("Некоректне значення порогу або гістерезису (гістерезис >= 0)");
        return;
      }
      const url = `/api/auto?enabled=${enabled}&source=${encodeURIComponent(source)}&cond=${encodeURIComponent(cond)}&threshold=${encodeURIComponent(thr)}&hysteresis=${encodeURIComponent(hyst)}`;
      const r = await fetch(url, { method: "POST" });
      const d = await r.json();
      if (!r.ok || !d.ok) {
        showStatus("Помилка збереження авторежиму реле");
        return;
      }
      updateRelayUi(Boolean(d.relay), Boolean(d.auto));
      updateThrSummary(Boolean(d.auto), d.source, d.cond, d.threshold, d.hysteresis);
      showStatus(`Авторежим збережено: ${d.auto ? "УВІМК" : "ВИМК"}, value_${d.source} (${d.cond}), поріг=${Number(d.threshold).toFixed(2)}, гістерезис=${Number(d.hysteresis).toFixed(2)}`);
    }

    async function saveInterval() {
      const sec = parseInt(document.getElementById("intervalInput").value, 10);
      if (isNaN(sec)) return;
      const r = await fetch(`/api/interval?seconds=${sec}`, { method: "POST" });
      const d = await r.json();
      if (!r.ok || !d.ok) {
        showStatus("Помилка збереження інтервалу (перевірте діапазон секунд)");
        return;
      }
      document.getElementById("intervalSecText").textContent = d.intervalSec;
      document.getElementById("intervalInput").value = d.intervalSec;
      showStatus(`Інтервал логування збережено: ${d.intervalSec} с`);
      await refreshData();
    }

    async function saveLimit() {
      const val = parseInt(document.getElementById("limitInput").value, 10);
      if (isNaN(val)) return;
      const r = await fetch(`/api/limit?bytes=${val}`, { method: "POST" });
      const d = await r.json();
      if (!r.ok || !d.ok) {
        showStatus("Помилка збереження ліміту (перевірте діапазон байт)");
        return;
      }
      document.getElementById("csvLimit").textContent = d.limitBytes;
      document.getElementById("limitInput").value = d.limitBytes;
      showStatus(`Новий ліміт CSV збережено: ${d.limitBytes} байт`);
      await refreshData();
    }

    async function refreshData() {
      const r = await fetch("/api/data");
      if (!r.ok) return;
      const d = await r.json();
      document.getElementById("csvSize").textContent = d.size;
      document.getElementById("ptCount").textContent = d.points.length;

      if (typeof d.intervalSec !== "undefined") {
        document.getElementById("intervalSecText").textContent = d.intervalSec;
        const iInp = document.getElementById("intervalInput");
        if (document.activeElement !== iInp) iInp.value = d.intervalSec;
      }
      if (typeof d.limitBytes !== "undefined") {
        document.getElementById("csvLimit").textContent = d.limitBytes;
        const lInp = document.getElementById("limitInput");
        if (document.activeElement !== lInp) lInp.value = d.limitBytes;
      }
      if (typeof d.relay !== "undefined") {
        updateRelayUi(Boolean(d.relay), Boolean(d.auto));
      }
      if (typeof d.auto !== "undefined") {
        const chk = document.getElementById("autoRelayChk");
        if (chk && document.activeElement !== chk) chk.checked = Boolean(d.auto);
      }
      if (typeof d.source !== "undefined") {
        const sel = document.getElementById("autoSourceSel");
        if (sel && document.activeElement !== sel) sel.value = d.source;
      }
      if (typeof d.cond !== "undefined") {
        const cSel = document.getElementById("autoCondSel");
        if (cSel && document.activeElement !== cSel) cSel.value = d.cond;
      }
      if (typeof d.threshold !== "undefined") {
        const tInp = document.getElementById("autoThrInput");
        if (tInp && document.activeElement !== tInp) tInp.value = Number(d.threshold).toFixed(2);
      }
      if (typeof d.hysteresis !== "undefined") {
        const hInp = document.getElementById("autoHystInput");
        if (hInp && document.activeElement !== hInp) hInp.value = Number(d.hysteresis).toFixed(2);
      }
      updateThrSummary(Boolean(d.auto), d.source || "b", d.cond || "above", d.threshold ?? 45, d.hysteresis ?? 2);

      if (typeof d.autoCleanCount !== "undefined") {
        document.getElementById("autoCleanCount").textContent = d.autoCleanCount;
      }
      if (typeof d.autoCleanStatus !== "undefined") {
        document.getElementById("autoCleanInfo").textContent = d.autoCleanStatus;
      }
      if (typeof d.autoCleanTime !== "undefined") {
        document.getElementById("lastCleanTime").textContent = d.autoCleanTime;
      }

      if (d.points.length) {
        const first = d.points[0];
        const mid = d.points[Math.floor(d.points.length / 2)];
        const last = d.points[d.points.length - 1];

        document.getElementById("lblStart").textContent = formatLabel(first.t);
        document.getElementById("lblMid").textContent = formatLabel(mid.t);
        document.getElementById("lblEnd").textContent = formatLabel(last.t);

        document.getElementById("lastA").textContent = last.a.toFixed(3);
        document.getElementById("lastB").textContent = last.b.toFixed(2);
        document.getElementById("lastTime").textContent = last.t;

        const aVals = d.points.map(p => p.a);
        const bVals = d.points.map(p => p.b);
        drawSeries(d.points, "lineA", "a", Math.min(...aVals), Math.max(...aVals));
        drawSeries(d.points, "lineB", "b", Math.min(...bVals), Math.max(...bVals));
      } else {
        document.getElementById("lineA").setAttribute("points", "");
        document.getElementById("lineB").setAttribute("points", "");
        document.getElementById("lblStart").textContent = "--";
        document.getElementById("lblMid").textContent = "--";
        document.getElementById("lblEnd").textContent = "--";
        document.getElementById("lastA").textContent = "--";
        document.getElementById("lastB").textContent = "--";
        document.getElementById("lastTime").textContent = "--";
      }
    }

    async function cleanCsv() {
      const r = await fetch("/api/clean");
      if (!r.ok) {
        showStatus("Помилка очищення CSV");
        return;
      }
      const res = await r.json();
      showStatus(`Очищено: залишено ${res.kept} із ${res.total} (несинхронізованих: ${res.unsynced}, дублів/порядку: ${res.dupOrOrder}, хибних: ${res.badVal})`);
      await refreshData();
    }

    refreshData();
    setInterval(refreshData, 5000);
  </script>
</body>
</html>
)rawliteral";

  server.send(200, "text/html; charset=utf-8", html);
}

void handlePortalRoute()
{
  pendingPortalToggle = true;
  portalTriggerMs = millis();

  String html = R"rawliteral(
<!DOCTYPE html>
<html lang="uk">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>WiFi Config Portal</title>
  <style>
    body { font-family: Arial, sans-serif; max-width: 680px; margin: 32px auto; padding: 0 16px; background: #f4f6f9; color: #1b2430; }
    .card { background: #fff; padding: 20px 24px; border-radius: 10px; box-shadow: 0 4px 14px rgba(0,0,0,0.06); }
    .btn { display: inline-block; margin-top: 14px; padding: 10px 16px; text-decoration: none; border-radius: 6px; font-weight: bold; background: #1f6feb; color: #fff; }
    code { background: #eef2f6; padding: 2px 6px; border-radius: 4px; }
  </style>
</head>
<body>
  <div class="card">
    <h2>Запускається WiFi Config Portal...</h2>
    <p>HTTP-відповідь завершено, портал активується одразу після цього кроку.</p>
    <ol>
      <li>Підключіться до Wi-Fi мережі <code>ESP-OnDemand-Setup</code> (пароль: <code>12345678</code>).</li>
      <li>Відкрийте сторінку налаштувань за адресою <code>http://192.168.4.1</code>.</li>
    </ol>
    <a class="btn" href="http://192.168.4.1" target="_blank" rel="noopener">Відкрити http://192.168.4.1</a>
  </div>
</body>
</html>
)rawliteral";

  server.send(200, "text/html; charset=utf-8", html);
  if (server.client())
  {
    server.client().flush();
    server.client().stop();
  }
}

void handleApiAuto()
{
  bool updated = false;

  if (server.hasArg("enabled"))
  {
    String arg = server.arg("enabled");
    arg.trim();
    if (arg == "1" || arg == "true" || arg == "on")
    {
      relayAutoMode = true;
      updated = true;
    }
    else if (arg == "0" || arg == "false" || arg == "off")
    {
      relayAutoMode = false;
      updated = true;
    }
    else
    {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"invalid_enabled\"}");
      return;
    }
  }

  if (server.hasArg("source"))
  {
    String arg = server.arg("source");
    arg.trim();
    if (arg == "a" || arg == "value_a")
    {
      relaySource = 'a';
      updated = true;
    }
    else if (arg == "b" || arg == "value_b")
    {
      relaySource = 'b';
      updated = true;
    }
    else
    {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"invalid_source\"}");
      return;
    }
  }

  if (server.hasArg("cond"))
  {
    String arg = server.arg("cond");
    arg.trim();
    if (arg == "above" || arg == "gt")
    {
      relayTriggerAbove = true;
      updated = true;
    }
    else if (arg == "below" || arg == "lt")
    {
      relayTriggerAbove = false;
      updated = true;
    }
    else
    {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"invalid_cond\"}");
      return;
    }
  }

  if (server.hasArg("threshold"))
  {
    String arg = server.arg("threshold");
    arg.trim();
    char *endPtr = nullptr;
    float thr = strtof(arg.c_str(), &endPtr);
    if (endPtr == arg.c_str() || *endPtr != '\0' || !isfinite(thr))
    {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"invalid_threshold\"}");
      return;
    }
    relayThreshold = thr;
    updated = true;
  }

  if (server.hasArg("hysteresis"))
  {
    String arg = server.arg("hysteresis");
    arg.trim();
    char *endPtr = nullptr;
    float hyst = strtof(arg.c_str(), &endPtr);
    if (endPtr == arg.c_str() || *endPtr != '\0' || !isfinite(hyst) || hyst < 0.0f)
    {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"invalid_hysteresis\"}");
      return;
    }
    relayHysteresis = hyst;
    updated = true;
  }

  if (updated)
  {
    saveRelayAutoConfig();
    evaluateRelayAutoMode(lastValA, lastValB);
  }

  String json = "{";
  json += "\"ok\":true,";
  json += "\"auto\":" + String(relayAutoMode ? "true" : "false") + ",";
  json += "\"source\":\"" + String(relaySource) + "\",";
  json += "\"cond\":\"" + String(relayTriggerAbove ? "above" : "below") + "\",";
  json += "\"threshold\":" + String(relayThreshold, 2) + ",";
  json += "\"hysteresis\":" + String(relayHysteresis, 2) + ",";
  json += "\"relay\":" + String(relayState ? "true" : "false");
  json += "}";

  server.send(200, "application/json; charset=utf-8", json);
}

void handleApiInterval()
{
  bool hasNew = false;
  unsigned long candidateSec = logIntervalSec;

  if (server.hasArg("seconds"))
  {
    String arg = server.arg("seconds");
    arg.trim();
    char *endPtr = nullptr;
    unsigned long s = strtoul(arg.c_str(), &endPtr, 10);
    if (endPtr == arg.c_str() || *endPtr != '\0')
    {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"invalid_seconds\"}");
      return;
    }
    candidateSec = s;
    hasNew = true;
  }
  else if (server.hasArg("ms"))
  {
    String arg = server.arg("ms");
    arg.trim();
    char *endPtr = nullptr;
    unsigned long msVal = strtoul(arg.c_str(), &endPtr, 10);
    if (endPtr == arg.c_str() || *endPtr != '\0')
    {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"invalid_ms\"}");
      return;
    }
    candidateSec = (msVal + 500UL) / 1000UL;
    hasNew = true;
  }

  if (hasNew)
  {
    if (candidateSec < MIN_LOG_INTERVAL_SEC || candidateSec > MAX_LOG_INTERVAL_SEC)
    {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"out_of_range\"}");
      return;
    }
    setLogIntervalSec(candidateSec);
    saveLogInterval();
    lastLogMs = millis();
  }

  String json = "{";
  json += "\"ok\":true,";
  json += "\"intervalSec\":" + String(logIntervalSec) + ",";
  json += "\"intervalMs\":" + String(logIntervalMs) + ",";
  json += "\"minSec\":" + String(MIN_LOG_INTERVAL_SEC) + ",";
  json += "\"maxSec\":" + String(MAX_LOG_INTERVAL_SEC);
  json += "}";

  server.send(200, "application/json; charset=utf-8", json);
}

void handleApiLimit()
{
  bool hasNew = false;
  unsigned long candidate = maxCsvSizeBytes;

  if (server.hasArg("bytes"))
  {
    String arg = server.arg("bytes");
    arg.trim();
    char *endPtr = nullptr;
    unsigned long v = strtoul(arg.c_str(), &endPtr, 10);
    if (endPtr == arg.c_str() || *endPtr != '\0')
    {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"invalid_bytes\"}");
      return;
    }
    candidate = v;
    hasNew = true;
  }
  else if (server.hasArg("kb"))
  {
    String arg = server.arg("kb");
    arg.trim();
    float kb = strtof(arg.c_str(), nullptr);
    if (!isfinite(kb) || kb <= 0.0f)
    {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"invalid_kb\"}");
      return;
    }
    candidate = (unsigned long)(kb * 1024.0f);
    hasNew = true;
  }

  if (hasNew)
  {
    if (candidate < MIN_CSV_SIZE_BYTES || candidate > MAX_CSV_SIZE_BYTES)
    {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"out_of_range\"}");
      return;
    }
    maxCsvSizeBytes = (size_t)candidate;
    saveCsvLimit();
    runAutoCleanNow(millis(), true);
  }

  String json = "{";
  json += "\"ok\":true,";
  json += "\"limitBytes\":" + String((unsigned)maxCsvSizeBytes) + ",";
  json += "\"minBytes\":" + String((unsigned)MIN_CSV_SIZE_BYTES) + ",";
  json += "\"maxBytes\":" + String((unsigned)MAX_CSV_SIZE_BYTES) + ",";
  json += "\"size\":" + String((unsigned)csvSizeBytes()) + ",";
  json += "\"autoCleanCount\":" + String((unsigned)autoCleanCount) + ",";
  json += "\"autoCleanStatus\":\"" + jsonEscape(lastAutoCleanStatus) + "\",";
  json += "\"autoCleanTime\":\"" + jsonEscape(lastAutoCleanTime) + "\"";
  json += "}";

  server.send(200, "application/json; charset=utf-8", json);
}

void handleApiRelay()
{
  bool nextRelay = relayState;
  if (server.hasArg("state"))
  {
    String arg = server.arg("state");
    arg.trim();
    if (arg == "1" || arg == "on" || arg == "true")
    {
      nextRelay = true;
    }
    else if (arg == "0" || arg == "off" || arg == "false")
    {
      nextRelay = false;
    }
    else
    {
      nextRelay = !relayState;
    }
  }
  else
  {
    nextRelay = !relayState;
  }

  // Ручне керування перемикає реле в ручний режим (MANUAL)
  if (relayAutoMode)
  {
    relayAutoMode = false;
    saveRelayAutoConfig();
  }

  setRelayOutput(nextRelay, true);

  String json = "{\"ok\":true,\"relay\":";
  json += relayState ? "true" : "false";
  json += ",\"auto\":";
  json += relayAutoMode ? "true" : "false";
  json += ",\"source\":\"" + String(relaySource) + "\"";
  json += ",\"cond\":\"" + String(relayTriggerAbove ? "above" : "below") + "\"";
  json += ",\"threshold\":" + String(relayThreshold, 2);
  json += ",\"hysteresis\":" + String(relayHysteresis, 2);
  json += "}";
  server.send(200, "application/json; charset=utf-8", json);
}

void handleApiClean()
{
  CleanStats stats;
  bool ok = cleanCsvFile(CSV_PATH, TMP_CSV_PATH, &stats);
  if (!ok)
  {
    server.send(500, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"clean_failed\"}");
    return;
  }

  String json = "{";
  json += "\"ok\":true,";
  json += "\"total\":" + String((unsigned)stats.totalLines) + ",";
  json += "\"kept\":" + String((unsigned)stats.keptRecords) + ",";
  json += "\"unsynced\":" + String((unsigned)stats.skippedUnsyncedTime) + ",";
  json += "\"dupOrOrder\":" + String((unsigned)stats.skippedDuplicateOrOutOfOrder) + ",";
  json += "\"badVal\":" + String((unsigned)stats.skippedBadValues) + ",";
  json += "\"badFmt\":" + String((unsigned)stats.skippedInvalidFormat) + ",";
  json += "\"size\":" + String((unsigned)csvSizeBytes());
  json += "}";

  server.send(200, "application/json; charset=utf-8", json);
}

void handleApiData()
{
  size_t fileSize = csvSizeBytes();
  CsvRecord ring[MAX_CHART_POINTS];
  size_t count = 0;
  size_t writeIdx = 0;

  File f = LittleFS.open(CSV_PATH, "r");
  if (f)
  {
    while (f.available())
    {
      String line = f.readStringUntil('\n');
      CsvRecord rec;
      if (parseCsvLine(line, rec))
      {
        ring[writeIdx] = rec;
        writeIdx = (writeIdx + 1) % MAX_CHART_POINTS;
        if (count < MAX_CHART_POINTS)
        {
          count++;
        }
      }
      yield();
    }
    f.close();
  }

  String json = "{\"size\":" + String((unsigned)fileSize);
  json += ",\"intervalSec\":" + String(logIntervalSec);
  json += ",\"limitBytes\":" + String((unsigned)maxCsvSizeBytes);
  json += ",\"autoCleanCount\":" + String((unsigned)autoCleanCount);
  json += ",\"autoCleanStatus\":\"" + jsonEscape(lastAutoCleanStatus) + "\"";
  json += ",\"autoCleanTime\":\"" + jsonEscape(lastAutoCleanTime) + "\"";
  json += ",\"relay\":" + String(relayState ? "true" : "false");
  json += ",\"auto\":" + String(relayAutoMode ? "true" : "false");
  json += ",\"source\":\"" + String(relaySource) + "\"";
  json += ",\"cond\":\"" + String(relayTriggerAbove ? "above" : "below") + "\"";
  json += ",\"threshold\":" + String(relayThreshold, 2);
  json += ",\"hysteresis\":" + String(relayHysteresis, 2);
  json += ",\"points\":[";
  size_t startIdx = (count < MAX_CHART_POINTS) ? 0 : writeIdx;
  for (size_t i = 0; i < count; i++)
  {
    const CsvRecord &p = ring[(startIdx + i) % MAX_CHART_POINTS];
    if (i > 0)
      json += ",";
    json += "{\"t\":\"" + jsonEscape(p.iso_time) + "\",\"a\":" + String(p.value_a, 3) + ",\"b\":" + String(p.value_b, 2) + "}";
  }
  json += "]}";

  server.send(200, "application/json; charset=utf-8", json);
}

void handleDownload()
{
  if (!LittleFS.exists(CSV_PATH))
  {
    server.send(404, "text/plain; charset=utf-8", "Файл CSV ще не створено");
    return;
  }
  File f = LittleFS.open(CSV_PATH, "r");
  if (!f)
  {
    server.send(500, "text/plain; charset=utf-8", "Не вдалося відкрити CSV");
    return;
  }
  server.sendHeader("Content-Disposition", "attachment; filename=\"data.csv\"");
  server.streamFile(f, "text/csv; charset=utf-8");
  f.close();
}

void handleClear()
{
  File f = LittleFS.open(CSV_PATH, "w");
  if (f)
  {
    f.println("iso_time,unix_time,value_a,value_b");
    f.close();
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

void startWebServerOnce()
{
  if (!serverStarted)
  {
    server.on("/", HTTP_GET, handleRoot);
    server.on("/portal", HTTP_GET, handlePortalRoute);
    server.on("/api/auto", HTTP_ANY, handleApiAuto);
    server.on("/api/interval", HTTP_ANY, handleApiInterval);
    server.on("/api/limit", HTTP_ANY, handleApiLimit);
    server.on("/api/relay", HTTP_GET, handleApiRelay);
    server.on("/api/clean", HTTP_GET, handleApiClean);
    server.on("/api/data", HTTP_GET, handleApiData);
    server.on("/download", HTTP_GET, handleDownload);
    server.on("/clear", HTTP_GET, handleClear);
    server.begin();
    serverStarted = true;
    Serial.printf("HTTP server started at http://%s\n", WiFi.localIP().toString().c_str());
  }
}

void handleSerialCommands()
{
  while (Serial.available())
  {
    char cmd = Serial.read();
    if (cmd == 'p')
    {
      togglePortal();
    }
    else if (cmd == 'r')
    {
      Serial.println("Erasing saved Wi-Fi settings...");
      wm.resetSettings();
      ntpConfigured = false;
    }
    else if (cmd == 's')
    {
      Serial.println("\n--- Status ---");
      Serial.printf("Relay (D2): %s (%s)\n", relayState ? "ON" : "OFF", relayAutoMode ? "AUTO" : "MANUAL");
      Serial.printf("Auto rule: value_%c %s %.2f (hysteresis=%.2f)\n",
                    relaySource, relayTriggerAbove ? ">" : "<", relayThreshold, relayHysteresis);
      Serial.printf("Connected: %s\n", (WiFi.status() == WL_CONNECTED) ? "YES" : "NO");
      Serial.printf("Portal active: %s\n", wm.getConfigPortalActive() ? "YES" : "NO");
      Serial.printf("Saved SSID: %s\n", wm.getWiFiSSID().c_str());
      Serial.printf("Time: %s\n", isoTimeNow().c_str());
      Serial.printf("Log interval: %lu s (%lu ms)\n", logIntervalSec, logIntervalMs);
      Serial.printf("CSV size: %u / %u bytes\n", (unsigned)csvSizeBytes(), (unsigned)maxCsvSizeBytes);
      Serial.printf("Auto-clean: count=%u, last=%s (%s)\n",
                    (unsigned)autoCleanCount, lastAutoCleanStatus.c_str(), lastAutoCleanTime.c_str());
      if (WiFi.status() == WL_CONNECTED)
      {
        Serial.printf("IP: %s (RSSI: %d dBm)\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
      }
      Serial.println("--------------");
    }
    else if (cmd == 'c')
    {
      CleanStats stats;
      if (cleanCsvFile(CSV_PATH, TMP_CSV_PATH, &stats))
      {
        Serial.printf("CSV cleaned: kept=%u/%u\n", (unsigned)stats.keptRecords, (unsigned)stats.totalLines);
      }
    }
    else if (cmd == 'h')
    {
      printHelp();
    }
  }
}

void setup()
{
  Serial.begin(115200);
  Serial.println("\n--- Wemos D1 mini Logger + Relay + WiFiSetup ---");

  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, HIGH); // Початковий стан: вимкнено (Active LOW)

  if (!LittleFS.begin())
  {
    Serial.println("Помилка ініціалізації LittleFS. Форматування...");
    LittleFS.format();
    LittleFS.begin();
  }
  loadRelayState();
  loadRelayAutoConfig();
  loadCsvLimit();
  loadLogInterval();
  ensureCsvHeader();

  wm.setWiFiAutoReconnect(true);
  wm.setEnableConfigPortal(false);

  unsigned long nowMs = millis();
  logSample();
  lastLogMs = nowMs;
  lastAutoCleanCheckMs = nowMs;
  last_time_connecting = nowMs;
  last_time_wm = nowMs;
  start_attempt_time = nowMs;

  printHelp();
}

void loop()
{
  unsigned long cur_time = millis();

  if (WiFi.status() == WL_CONNECTED)
  {
    ensureNtpStarted();
    startWebServerOnce();
    if (!wm.getConfigPortalActive())
    {
      server.handleClient();
    }
  }

  if (pendingPortalToggle && (cur_time - portalTriggerMs >= 50))
  {
    pendingPortalToggle = false;
    togglePortal();
  }

  if (cur_time - lastLogMs >= logIntervalMs)
  {
    lastLogMs = cur_time;
    logSample();
    checkAutoCleanCsv(cur_time);
  }

  checkAutoCleanCsv(cur_time);

  if (cur_time - last_time_wm >= 20)
  {
    last_time_wm = cur_time;
    wm.process();
    handleSerialCommands();
  }

  switch (cur_state)
  {
  case CONNECTING:
    if (WiFi.status() == WL_CONNECTED)
    {
      Serial.printf("\nConnected to %s! IP: %s\n",
                    wm.getWiFiSSID().c_str(),
                    WiFi.localIP().toString().c_str());
      cur_state = SUCCESS;
    }
    else if (cur_time - last_time_connecting >= 1000)
    {
      last_time_connecting = cur_time;
      bool isConnected = wm.autoConnect(15);
      if (isConnected)
      {
        Serial.printf("\nConnected to %s! IP: %s\n",
                      wm.getWiFiSSID().c_str(),
                      WiFi.localIP().toString().c_str());
        cur_state = SUCCESS;
      }
      else if (cur_time - start_attempt_time >= CONNECT_TIMEOUT_MS)
      {
        Serial.println("\nConnection timeout. Opening Config Portal...");
        if (!wm.getConfigPortalActive())
        {
          togglePortal();
        }
        cur_state = SUCCESS;
      }
      else
      {
        Serial.print(".");
      }
    }
    break;

  case SUCCESS:
    if (WiFi.status() != WL_CONNECTED && !wm.getConfigPortalActive())
    {
      start_attempt_time = cur_time;
      last_time_connecting = cur_time;
      cur_state = CONNECTING;
    }
    break;

  case FAILED:
    if (failed_entered_time == 0)
    {
      failed_entered_time = cur_time;
    }
    if (cur_time - failed_entered_time >= RESTART_DELAY_MS)
    {
      Serial.println("Restarting ESP8266...");
      ESP.restart();
    }
    break;

  default:
    break;
  }
}