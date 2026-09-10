#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <ESP32Ping.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <HTTPUpdate.h>
#include <Update.h>
#include <vector>
#include "config.h"

// =========================================================================
// Enums & System States
// =========================================================================
enum SystemState {
  STATE_CONNECTING_WIFI,
  STATE_MONITORING,
  STATE_POWER_CUT,
  STATE_BOOT_COOLDOWN
};

// =========================================================================
// Circular Log Buffer for Live Web Terminal
// =========================================================================
#define MAX_LOG_LINES 60
String logBuffer[MAX_LOG_LINES];
int logHead = 0;
int logCount = 0;

void addLog(const String& msg) {
  unsigned long totalSeconds = millis() / 1000;
  unsigned int h = (totalSeconds % 86400) / 3600;
  unsigned int m = (totalSeconds % 3600) / 60;
  unsigned int s = totalSeconds % 60;
  
  char timeStr[16];
  snprintf(timeStr, sizeof(timeStr), "[%02u:%02u:%02u] ", h, m, s);
  
  String fullLine = String(timeStr) + msg;
  Serial.println(fullLine);

  logBuffer[logHead] = fullLine;
  logHead = (logHead + 1) % MAX_LOG_LINES;
  if (logCount < MAX_LOG_LINES) logCount++;
}

// =========================================================================
// Global Variables & Telemetry
// =========================================================================
SystemState currentState = STATE_CONNECTING_WIFI;
WebServer server(80);

unsigned long stateEnteredMs = 0;
unsigned long lastCheckMs = 0;
unsigned long lastLedUpdateMs = 0;
unsigned long lastRebootMs = 0;

int consecutiveFails = 0;
unsigned long totalRebootCount = 0;
String lastRebootReason = "System Initialization";
int lastLatencyMs = -1;
int lastHttpCode = -1;
bool lastCheckSuccess = false;
bool isGatewayReachable = false;

String pbAuthToken = "";
String publicIp = "";
bool watchdogEnabled = true;

unsigned long lastOtaCheckMs = 0;
unsigned long lastCommandPollMs = 0;

// =========================================================================
// Watchdog State Persistence
// =========================================================================
void saveWatchdogState() {
  File file = LittleFS.open("/watchdog_state.txt", FILE_WRITE);
  if (file) {
    file.print(watchdogEnabled ? "1" : "0");
    file.close();
  }
}

void loadWatchdogState() {
  if (LittleFS.exists("/watchdog_state.txt")) {
    File file = LittleFS.open("/watchdog_state.txt", FILE_READ);
    if (file) {
      String state = file.readString();
      watchdogEnabled = (state == "1");
      file.close();
    }
  }
}

// =========================================================================
// PocketBase Auth & Logging
// =========================================================================
bool authenticatePocketBase() {
  if (WiFi.status() != WL_CONNECTED) return false;
  
  HTTPClient http;
  http.begin(String(PB_URL) + "/api/admins/auth-with-password");
  http.addHeader("Content-Type", "application/json");
  
  String payload = "{\"identity\":\"" + String(PB_EMAIL) + "\",\"password\":\"" + String(PB_PASSWORD) + "\"}";
  int httpCode = http.POST(payload);
  
  bool success = false;
  if (httpCode == 200) {
    JsonDocument doc;
    deserializeJson(doc, http.getString());
    pbAuthToken = doc["token"].as<String>();
    addLog("[PB] Authenticated successfully");
    success = true;
  } else {
    addLog("[PB] Auth Failed: " + String(httpCode));
  }
  
  http.end();
  return success;
}

void queueOfflineLog(String eventType, String reason, int latency, int httpCode) {
  JsonDocument doc;
  doc["event_type"] = eventType;
  doc["reason"] = reason;
  doc["latency"] = latency;
  doc["http_code"] = httpCode;
  doc["uptime_sec"] = millis() / 1000;
  
  String jsonStr;
  serializeJson(doc, jsonStr);
  
  File file = LittleFS.open("/offline_queue.txt", FILE_APPEND);
  if (file) {
    file.println(jsonStr);
    file.close();
    addLog("[LOG] Saved event to offline queue.");
  }
}

bool pushLogToPocketBase(String jsonStr) {
  if (pbAuthToken == "") {
    if (!authenticatePocketBase()) return false;
  }
  
  HTTPClient http;
  http.begin(String(PB_URL) + "/api/collections/router_logs/records");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", "Bearer " + pbAuthToken);
  
  int httpCode = http.POST(jsonStr);
  if (httpCode == 401) { pbAuthToken = ""; }
  http.end();
  return (httpCode == 200 || httpCode == 201);
}

void processOfflineQueue() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (pbAuthToken == "") {
    if (!authenticatePocketBase()) return;
  }
  if (!LittleFS.exists("/offline_queue.txt")) return;
  
  File file = LittleFS.open("/offline_queue.txt", FILE_READ);
  if (!file || file.size() == 0) {
    if (file) file.close();
    return; 
  }
  
  std::vector<String> failedLines;
  bool networkFailed = false;
  while (file.available()) {
    String line = file.readStringUntil('\n');
    line.trim();
    if (line.length() > 0) {
      if (networkFailed) {
        failedLines.push_back(line);
      } else if (!pushLogToPocketBase(line)) {
        failedLines.push_back(line);
        networkFailed = true; // Stop hammering server if it's down to prevent loop freeze
      }
    }
  }
  file.close();
  
  file = LittleFS.open("/offline_queue.txt", FILE_WRITE);
  for (String failed : failedLines) {
    file.println(failed);
  }
  file.close();
  
  if (failedLines.size() == 0) {
    addLog("[LOG] Offline queue fully synced to PocketBase.");
  }
}

// =========================================================================
// FreeRTOS Web Server Task (Core 0)
// Runs independently on Core 0 so web dashboard never lags or freezes
// even if network checks on Core 1 are waiting on timeouts!
// =========================================================================
void webServerTask(void* pvParameters) {
  for (;;) {
    server.handleClient();
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// =========================================================================
// Public IP Fetching
// =========================================================================
void fetchPublicIp() {
  if (publicIp != "" || !lastCheckSuccess) return; // Only fetch when WAN is verified healthy
  addLog("[NET] Fetching Public IP...");
  HTTPClient http;
  http.begin("http://ip-api.com/json/");
  http.setTimeout(2000);
  int httpCode = http.GET();
  
  if (httpCode == 200) {
    JsonDocument doc;
    deserializeJson(doc, http.getString());
    publicIp = doc["query"].as<String>();
    addLog("[NET] Public IP updated: " + publicIp);
  } else {
    addLog("[NET] Failed to fetch public IP (code: " + String(httpCode) + ")");
  }
  http.end();
}

// =========================================================================
// OTA Updates
// =========================================================================
void checkForOTAUpdate() {
  if (WiFi.status() != WL_CONNECTED) return;
  
  addLog("[OTA] Checking for updates at " + String(OTA_FIRMWARE_URL));
  HTTPClient http;
  http.begin(OTA_FIRMWARE_URL);
  int httpCode = http.GET();
  
  if (httpCode == 200) {
    JsonDocument doc;
    deserializeJson(doc, http.getString());
    String newVersion = doc["version"].as<String>();
    String fwUrl = doc["url"].as<String>();
    
    if (newVersion != FIRMWARE_VERSION && fwUrl != "") {
      addLog("[OTA] New version found: " + newVersion + ". Starting update...");
      
      t_httpUpdate_return ret;
      if (fwUrl.startsWith("https")) {
        WiFiClientSecure client;
        client.setInsecure(); // Bypass SSL verification for firmware download
        ret = httpUpdate.update(client, fwUrl);
      } else {
        WiFiClient client;
        ret = httpUpdate.update(client, fwUrl);
      }
      
      switch (ret) {
        case HTTP_UPDATE_FAILED:
          addLog("[OTA] Update failed: " + httpUpdate.getLastErrorString());
          break;
        case HTTP_UPDATE_NO_UPDATES:
          addLog("[OTA] No updates available");
          break;
        case HTTP_UPDATE_OK:
          addLog("[OTA] Update successful. Rebooting...");
          break;
      }
    } else {
       addLog("[OTA] Firmware is up to date (v" + String(FIRMWARE_VERSION) + ")");
    }
  } else {
    addLog("[OTA] Check failed, HTTP code: " + String(httpCode));
  }
  http.end();
}

// =========================================================================
// High-Z (Floating) Relay Driver for 5V HW-307 Module
// =========================================================================
void setRelayCut(bool cutPower) {
  if (cutPower) {
    pinMode(RELAY_PIN, OUTPUT);
    digitalWrite(RELAY_PIN, LOW);
    addLog("[RELAY] Pin " + String(RELAY_PIN) + " -> OUTPUT LOW (0V) | Relay Coil ENERGIZED [Green LED ON] (*CLICK* - Power CUT)");
  } else {
    pinMode(RELAY_PIN, INPUT); // Floating Hi-Z (breaks circuit so 5V opto turns OFF)
    addLog("[RELAY] Pin " + String(RELAY_PIN) + " -> INPUT (Floating) | Relay Coil DE-ENERGIZED [Green LED OFF] (Power ON)");
  }
}

// =========================================================================
// Helper: Format Uptime
// =========================================================================
String getFormattedUptime() {
  unsigned long totalSeconds = millis() / 1000;
  unsigned long days = totalSeconds / 86400;
  unsigned int hours = (totalSeconds % 86400) / 3600;
  unsigned int minutes = (totalSeconds % 3600) / 60;
  unsigned int seconds = totalSeconds % 60;

  char buffer[64];
  if (days > 0) {
    snprintf(buffer, sizeof(buffer), "%lud %02uh %02um %02us", days, hours, minutes, seconds);
  } else {
    snprintf(buffer, sizeof(buffer), "%02uh %02um %02us", hours, minutes, seconds);
  }
  return String(buffer);
}

// =========================================================================
// Helper: State Transition
// =========================================================================
void transitionTo(SystemState newState, const String& reason = "") {
  currentState = newState;
  stateEnteredMs = millis();

  switch (newState) {
    case STATE_CONNECTING_WIFI:
      addLog("[STATE] -> CONNECTING_WIFI");
      WiFi.reconnect();
      break;

    case STATE_MONITORING:
      addLog("[STATE] -> MONITORING (Watchdog Active)");
      consecutiveFails = 0;
      lastCheckMs = millis() - CHECK_INTERVAL_MS + 2000;
      break;

    case STATE_POWER_CUT:
      totalRebootCount++;
      lastRebootReason = reason;
      lastRebootMs = millis();
      publicIp = ""; // Reset cached IP so fresh dynamic WAN IP is fetched after reboot
      addLog("[STATE] -> POWER_CUT! Reason: " + reason);
      setRelayCut(true); // Energize relay -> cuts power
      break;

    case STATE_BOOT_COOLDOWN:
      addLog("[STATE] -> BOOT_COOLDOWN (Waiting " + String(BOOT_COOLDOWN_MS/1000) + "s for router startup)");
      setRelayCut(false); // De-energize relay -> restores power
      break;
  }
}

// =========================================================================
// Status LED Patterns (ESP32 Blue LED - GPIO 2)
// =========================================================================
void updateStatusLED() {
  unsigned long now = millis();
  static bool ledState = false;

  switch (currentState) {
    case STATE_CONNECTING_WIFI:
      if (now - lastLedUpdateMs >= 100) {
        lastLedUpdateMs = now;
        ledState = !ledState;
        digitalWrite(STATUS_LED_PIN, ledState);
      }
      break;

    case STATE_MONITORING:
      if (!watchdogEnabled) {
        // Slow blink when disabled
        if (now - lastLedUpdateMs >= 2000) {
          lastLedUpdateMs = now;
          ledState = !ledState;
          digitalWrite(STATUS_LED_PIN, ledState);
        }
      } else if (lastCheckSuccess) {
        unsigned long phase = now % 2000;
        digitalWrite(STATUS_LED_PIN, phase < 1900 ? HIGH : LOW);
      } else {
        unsigned long phase = now % 1000;
        bool on = (phase < 150) || (phase >= 300 && phase < 450);
        digitalWrite(STATUS_LED_PIN, on ? HIGH : LOW);
      }
      break;

    case STATE_POWER_CUT:
      digitalWrite(STATUS_LED_PIN, HIGH);
      break;

    case STATE_BOOT_COOLDOWN:
      if (now - lastLedUpdateMs >= 500) {
        lastLedUpdateMs = now;
        ledState = !ledState;
        digitalWrite(STATUS_LED_PIN, ledState);
      }
      break;
  }
}

// =========================================================================
// Network Connectivity Check (HTTP 204 for Xray TUN)
// =========================================================================
bool checkConnectivity(int &latency, int &statusCode) {
  HTTPClient http;
  
  unsigned long start = millis();
  http.begin(HTTP_URL_PRIMARY);
  http.setTimeout(HTTP_TIMEOUT_MS);
  int code = http.GET();
  unsigned long duration = millis() - start;
  http.end();

  if (code > 0) {
    latency = (int)duration;
    statusCode = code;
    return true;
  }

  server.handleClient();
  updateStatusLED();

  // Backup check
  start = millis();
  http.begin(HTTP_URL_SECONDARY);
  http.setTimeout(HTTP_TIMEOUT_MS);
  code = http.GET();
  duration = millis() - start;
  http.end();

  if (code > 0) {
    latency = (int)duration;
    statusCode = code;
    return true;
  }

  server.handleClient();
  updateStatusLED();

  // Direct IP fallback
  start = millis();
  http.begin(HTTP_URL_IP_FALLBACK);
  http.setTimeout(HTTP_TIMEOUT_MS);
  code = http.GET();
  duration = millis() - start;
  http.end();

  if (code > 0) {
    latency = (int)duration;
    statusCode = code;
    return true;
  }

  latency = -1;
  statusCode = code;
  return false;
}

// =========================================================================
// PocketBase Remote Command Polling
// =========================================================================
void pollRemoteCommands() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (pbAuthToken == "") {
    if (!authenticatePocketBase()) return;
  }
  
  HTTPClient http;
  http.begin(String(PB_URL) + "/api/collections/router_commands/records?filter=(status='pending')&sort=-created&perPage=1");
  http.addHeader("Authorization", "Bearer " + pbAuthToken);
  int httpCode = http.GET();
  
  if (httpCode == 200) {
    JsonDocument doc;
    deserializeJson(doc, http.getString());
    JsonArray items = doc["items"].as<JsonArray>();
    
    if (items.size() > 0) {
      JsonObject command = items[0];
      String cmdType = command["command"].as<String>();
      String recordId = command["id"].as<String>();
      
      addLog("[CMD] Received remote command: " + cmdType);
      
      // Mark as executed first to prevent infinite reboot loops
      HTTPClient patchHttp;
      patchHttp.begin(String(PB_URL) + "/api/collections/router_commands/records/" + recordId);
      patchHttp.addHeader("Content-Type", "application/json");
      patchHttp.addHeader("Authorization", "Bearer " + pbAuthToken);
      int patchCode = patchHttp.PATCH("{\"status\":\"executed\"}");
      patchHttp.end();
      
      if (patchCode == 200 || patchCode == 204) {
        if (cmdType == "reboot") {
          queueOfflineLog("reboot", "Remote Internet Trigger", -1, -1);
          transitionTo(STATE_POWER_CUT, "Remote Internet Trigger");
        }
      } else {
        addLog("[CMD] Failed to acknowledge command in DB (HTTP " + String(patchCode) + "). Aborting to prevent reboot loop.");
      }
    }
  } else if (httpCode == 401) {
    pbAuthToken = "";
  }
  http.end();
}

// =========================================================================
// Web Dashboard HTML & UI
// =========================================================================
const char HTML_DASHBOARD[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>Router Watchdog Dashboard</title>
  <style>
    :root {
      --bg: #0b1329;
      --card-bg: #131f37;
      --card-border: #1e293b;
      --text: #f8fafc;
      --text-dim: #94a3b8;
      --accent: #38bdf8;
      --success: #22c55e;
      --warning: #f59e0b;
      --danger: #ef4444;
      --term-bg: #050b18;
    }
    * { box-sizing: border-box; margin: 0; padding: 0; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif; }
    body { background: var(--bg); color: var(--text); padding: 16px; display: flex; justify-content: center; min-height: 100vh; }
    .container { max-width: 650px; width: 100%; }
    .header { text-align: center; margin-bottom: 18px; padding-bottom: 10px; border-bottom: 1px solid var(--card-border); }
    .header h1 { font-size: 1.5rem; color: var(--accent); margin-bottom: 4px; }
    .header p { color: var(--text-dim); font-size: 0.85rem; }
    .card { background: var(--card-bg); border: 1px solid var(--card-border); border-radius: 12px; padding: 16px; margin-bottom: 14px; box-shadow: 0 4px 6px -1px rgba(0,0,0,0.3); }
    .stat-grid { display: grid; grid-template-columns: 1fr 1fr; gap: 10px; }
    .stat-box { background: rgba(11, 19, 41, 0.7); padding: 12px; border-radius: 8px; border: 1px solid var(--card-border); }
    .stat-label { font-size: 0.72rem; color: var(--text-dim); text-transform: uppercase; letter-spacing: 0.5px; margin-bottom: 4px; }
    .stat-value { font-size: 1.1rem; font-weight: 600; }
    .badge { display: inline-block; padding: 4px 10px; border-radius: 9999px; font-size: 0.8rem; font-weight: 600; }
    .badge-online { background: rgba(34,197,94,0.2); color: var(--success); border: 1px solid var(--success); }
    .badge-warning { background: rgba(245,158,11,0.2); color: var(--warning); border: 1px solid var(--warning); }
    .badge-danger { background: rgba(239,68,68,0.2); color: var(--danger); border: 1px solid var(--danger); }
    .btn-grid { display: grid; grid-template-columns: 1fr; gap: 10px; margin-top: 10px; }
    .btn { width: 100%; padding: 13px; border: none; border-radius: 8px; font-size: 0.95rem; font-weight: 600; cursor: pointer; transition: opacity 0.2s; }
    .btn:hover { opacity: 0.9; }
    .btn-danger { background: #dc2626; color: #fff; }
    .terminal-header { display: flex; justify-content: space-between; align-items: center; margin-bottom: 8px; }
    .terminal-body { background: var(--term-bg); border: 1px solid #1e293b; border-radius: 8px; padding: 12px; height: 230px; overflow-y: auto; font-family: "Cascadia Code", "Courier New", Consolas, monospace; font-size: 0.76rem; color: #38bdf8; line-height: 1.45; white-space: pre-wrap; word-break: break-word; }
    .footer { text-align: center; color: var(--text-dim); font-size: 0.75rem; margin-top: 14px; }
  </style>
</head>
<body>
  <div class="container">
    <div class="header">
      <h1>Dialog ZLT S50 Watchdog</h1>
      <p>ESP32 + HW-307 Relay Auto-Recovery</p>
    </div>

    <div class="card">
      <div style="display:flex; justify-content:space-between; align-items:center; margin-bottom: 12px;">
        <span style="font-weight: 600;">System Status</span>
        <span id="status-badge" class="badge badge-online">CONNECTING</span>
      </div>
      <div class="stat-grid">
        <div class="stat-box">
          <div class="stat-label">ESP32 Uptime</div>
          <div class="stat-value" id="uptime">--</div>
        </div>
        <div class="stat-box">
          <div class="stat-label">Total Reboots</div>
          <div class="stat-value" id="reboot-count" style="color: var(--accent);">0</div>
        </div>
        <div class="stat-box">
          <div class="stat-label">WAN HTTP/TCP Check</div>
          <div class="stat-value" id="latency">--</div>
        </div>
        <div class="stat-box">
          <div class="stat-label">Public IP</div>
          <div class="stat-value" id="public-ip" style="font-size: 0.9rem;">--</div>
        </div>
      </div>
    </div>

    <div class="card">
      <div class="stat-label">Last Reboot Reason</div>
      <div id="reboot-reason" style="font-size: 0.9rem; margin-top: 4px; color: #e2e8f0;">System Initialization</div>
    </div>

    <div class="card">
      <div class="stat-label" style="margin-bottom:8px;">Watchdog Control</div>
      <div style="display: flex; justify-content: space-between; align-items: center; margin-bottom: 15px;">
        <span>Automatic Monitoring</span>
        <button id="toggle-watchdog-btn" class="btn" style="width:auto; padding:8px 16px;" onclick="toggleWatchdog()">Loading...</button>
      </div>
      <div class="stat-label" style="margin-bottom:8px;">Manual Control</div>
      <div class="btn-grid" style="grid-template-columns: 1fr; margin-top:0;">
        <button class="btn btn-danger" onclick="triggerManualReboot()">Force Power Cycle (6s)</button>
      </div>
    </div>

    <div class="card">
      <div class="stat-label" style="margin-bottom:8px;">Manual OTA Firmware Flash (.bin)</div>
      <p style="font-size:0.78rem; color:var(--text-dim); margin-bottom:12px;">Flash updated firmware directly over Wi-Fi without USB. Select your <code>firmware.bin</code> file:</p>
      
      <div style="display:flex; flex-direction:column; gap:10px;">
        <input type="file" id="ota-file" accept=".bin" style="background: rgba(0,0,0,0.25); border: 1px solid var(--card-border); padding: 8px 10px; border-radius: 6px; color: var(--text); font-size: 0.82rem; width: 100%;">
        
        <button class="btn" id="upload-ota-btn" style="background: #2563eb; color: #fff; margin-top: 2px;" onclick="uploadFirmwareFile()">Upload & Flash Firmware</button>
        
        <div id="ota-progress-container" style="display:none; margin-top: 4px;">
          <div style="display:flex; justify-content:space-between; font-size: 0.75rem; margin-bottom: 4px;">
            <span id="ota-progress-text" style="color: var(--text-dim);">Flashing...</span>
            <span id="ota-progress-pct" style="font-weight: 600; color: var(--accent);">0%</span>
          </div>
          <div style="background: rgba(0,0,0,0.4); border-radius: 9999px; height: 8px; overflow: hidden; border: 1px solid var(--card-border);">
            <div id="ota-progress-bar" style="width: 0%; height: 100%; background: var(--accent); transition: width 0.15s ease;"></div>
          </div>
        </div>
        <div id="ota-status-msg" style="font-size: 0.82rem; text-align: center; margin-top: 4px; min-height: 18px;"></div>
      </div>
    </div>

    <div class="card">
      <div class="terminal-header">
        <span class="stat-label" style="color: var(--accent); font-size: 0.8rem;">Live Terminal Output</span>
        <span id="term-status" style="font-size: 0.72rem; color: var(--text-dim);">Live Streaming</span>
      </div>
      <div class="terminal-body" id="terminal">Connecting to log stream...</div>
    </div>

    <div class="footer">
      Auto-refreshing &bull; Firmware v<span id="firmware-ver"></span> 
      <button class="btn" style="padding: 2px 8px; font-size: 0.7rem; width: auto; margin-left: 6px; background: var(--card-border); color: var(--text-dim);" onclick="triggerOtaCheck()">Check for Updates</button>
      &bull; <span id="pb-status">DB Disconnected</span>
    </div>
  </div>

  <script>
    let userScrolled = false;
    const term = document.getElementById('terminal');
    
    term.addEventListener('scroll', () => {
      userScrolled = (term.scrollHeight - term.clientHeight - term.scrollTop) > 20;
    });

    async function updateData() {
      try {
        const res = await fetch('/api/status');
        const d = await res.json();
        
        document.getElementById('uptime').innerText = d.uptime;
        document.getElementById('reboot-count').innerText = d.reboots;
        document.getElementById('public-ip').innerText = d.public_ip || "--";
        document.getElementById('firmware-ver').innerText = d.firmware_version;
        document.getElementById('pb-status').innerText = d.pb_connected ? "DB Connected" : "DB Disconnected";
        
        if (d.status_code > 0) {
          document.getElementById('latency').innerHTML = `<span style="color:var(--success)">${d.status_code} OK</span> (${d.latency}ms)`;
        } else {
          document.getElementById('latency').innerHTML = `<span style="color:var(--danger)">Offline / Failed</span>`;
        }

        document.getElementById('reboot-reason').innerText = d.last_reason;
        updateWatchdogBtn(d.watchdog_enabled);

        const badge = document.getElementById('status-badge');
        badge.innerText = d.state;
        badge.className = 'badge';
        if (d.state === 'MONITORING') {
          if (!d.watchdog_enabled) {
            badge.innerText = "DISABLED";
            badge.classList.add('badge-warning');
          } else {
            badge.classList.add(d.fails > 0 ? 'badge-warning' : 'badge-online');
          }
        } else if (d.state === 'POWER_CUT') {
          badge.classList.add('badge-danger');
        } else {
          badge.classList.add('badge-warning');
        }
      } catch (e) {
        console.error("Status fetch error:", e);
      }
    }

    async function updateLogs() {
      try {
        const res = await fetch('/api/logs');
        const logs = await res.json();
        
        let formatted = logs.map(line => {
          if (line.includes('SUCCESS') || line.includes('OK')) return `<span style="color:#4ade80">${line}</span>`;
          if (line.includes('FAILED') || line.includes('CUT') || line.includes('Timeout')) return `<span style="color:#f87171">${line}</span>`;
          if (line.includes('STATE') || line.includes('RELAY') || line.includes('OTA') || line.includes('CMD')) return `<span style="color:#fbbf24">${line}</span>`;
          return `<span style="color:#93c5fd">${line}</span>`;
        }).join('\n');

        term.innerHTML = formatted;
        if (!userScrolled) {
          term.scrollTop = term.scrollHeight;
        }
      } catch (e) {
        console.error("Logs fetch error:", e);
      }
    }

    async function triggerManualReboot() {
      if (confirm("Are you sure you want to cut power and reboot the router now?")) {
        await fetch('/api/reboot', { method: 'POST' });
        updateData();
        updateLogs();
      }
    }

    async function toggleWatchdog() {
      const res = await fetch('/api/watchdog/toggle', { method: 'POST' });
      const data = await res.json();
      updateWatchdogBtn(data.enabled);
      updateData();
      updateLogs();
    }

    function updateWatchdogBtn(enabled) {
      const btn = document.getElementById('toggle-watchdog-btn');
      if (enabled) {
        btn.innerText = "ON (Enabled)";
        btn.style.backgroundColor = "#22c55e";
      } else {
        btn.innerText = "OFF (Disabled)";
        btn.style.backgroundColor = "#ef4444";
      }
    }

    async function triggerOtaCheck() {
      await fetch('/api/ota/check', { method: 'POST' });
      alert('OTA update check triggered. Watch the live terminal for results!');
    }

    function uploadFirmwareFile() {
      const fileInput = document.getElementById('ota-file');
      if (!fileInput.files || fileInput.files.length === 0) {
        alert("Please select a .bin firmware file first!");
        return;
      }

      const file = fileInput.files[0];
      if (!file.name.toLowerCase().endsWith('.bin')) {
        alert("Please select a valid .bin firmware file!");
        return;
      }

      if (!confirm(`Are you sure you want to flash '${file.name}' (${(file.size / 1024).toFixed(1)} KB) to the ESP32?`)) {
        return;
      }

      const btn = document.getElementById('upload-ota-btn');
      const progContainer = document.getElementById('ota-progress-container');
      const progBar = document.getElementById('ota-progress-bar');
      const progPct = document.getElementById('ota-progress-pct');
      const progText = document.getElementById('ota-progress-text');
      const statusMsg = document.getElementById('ota-status-msg');

      btn.disabled = true;
      fileInput.disabled = true;
      progContainer.style.display = 'block';
      progBar.style.width = '0%';
      progBar.style.background = 'var(--accent)';
      statusMsg.innerText = '';

      const xhr = new XMLHttpRequest();
      const formData = new FormData();
      formData.append('update', file);

      xhr.upload.addEventListener('progress', (e) => {
        if (e.lengthComputable) {
          const percent = Math.round((e.loaded / e.total) * 100);
          progBar.style.width = percent + '%';
          progPct.innerText = percent + '%';
          progText.innerText = `Flashing ${Math.round(e.loaded/1024)} / ${Math.round(e.total/1024)} KB`;
        }
      });

      xhr.onload = () => {
        if (xhr.status === 200 && xhr.responseText.includes("OK")) {
          progBar.style.width = '100%';
          progBar.style.background = 'var(--success)';
          progPct.innerText = '100%';
          statusMsg.innerHTML = '<span style="color:var(--success); font-weight:600;">Flash SUCCESSFUL! Rebooting ESP32... Refresh in 15s.</span>';
          setTimeout(() => { window.location.reload(); }, 15000);
        } else {
          progBar.style.background = 'var(--danger)';
          statusMsg.innerHTML = '<span style="color:var(--danger)">Update FAILED: ' + (xhr.responseText || 'Server error') + '</span>';
          btn.disabled = false;
          fileInput.disabled = false;
        }
      };

      xhr.onerror = () => {
        progBar.style.background = 'var(--danger)';
        statusMsg.innerHTML = '<span style="color:var(--danger)">Network error during firmware upload.</span>';
        btn.disabled = false;
        fileInput.disabled = false;
      };

      xhr.open('POST', '/update');
      xhr.send(formData);
    }

    setInterval(() => {
      updateData();
      updateLogs();
    }, 2000);

    updateData();
    updateLogs();
  </script>
</body>
</html>
)rawliteral";

void handleRoot() {
  server.send_P(200, "text/html", HTML_DASHBOARD);
}

void handleApiStatus() {
  String stateStr = "UNKNOWN";
  switch (currentState) {
    case STATE_CONNECTING_WIFI: stateStr = "CONNECTING_WIFI"; break;
    case STATE_MONITORING:       stateStr = "MONITORING"; break;
    case STATE_POWER_CUT:        stateStr = "POWER_CUT"; break;
    case STATE_BOOT_COOLDOWN:    stateStr = "BOOT_COOLDOWN"; break;
  }

  String json = "{";
  json += "\"state\":\"" + stateStr + "\",";
  json += "\"uptime\":\"" + getFormattedUptime() + "\",";
  json += "\"reboots\":" + String(totalRebootCount) + ",";
  json += "\"latency\":" + String(lastLatencyMs) + ",";
  json += "\"status_code\":" + String(lastHttpCode) + ",";
  json += "\"fails\":" + String(consecutiveFails) + ",";
  json += "\"max_fails\":" + String(MAX_CONSECUTIVE_FAILS) + ",";
  json += "\"gateway_ok\":" + String(isGatewayReachable ? "true" : "false") + ",";
  json += "\"last_reason\":\"" + lastRebootReason + "\",";
  json += "\"public_ip\":\"" + publicIp + "\",";
  json += "\"watchdog_enabled\":" + String(watchdogEnabled ? "true" : "false") + ",";
  json += "\"firmware_version\":\"" + String(FIRMWARE_VERSION) + "\",";
  json += "\"pb_connected\":" + String(pbAuthToken != "" ? "true" : "false");
  json += "}";

  server.send(200, "application/json", json);
}

void handleApiLogs() {
  String json = "[";
  json.reserve(3072);
  int start = (logCount < MAX_LOG_LINES) ? 0 : logHead;
  for (int i = 0; i < logCount; i++) {
    int idx = (start + i) % MAX_LOG_LINES;
    String clean = logBuffer[idx];
    clean.replace("\\", "\\\\");
    clean.replace("\"", "\\\"");
    clean.replace("\r", "");
    clean.replace("\n", "");
    json += "\"" + clean + "\"";
    if (i < logCount - 1) json += ",";
  }
  json += "]";
  server.send(200, "application/json", json);
}

void handleApiReboot() {
  server.send(200, "application/json", "{\"status\":\"ok\"}");
  delay(100); // Allow HTTP response packet to leave the socket before cutting router power
  queueOfflineLog("reboot", "Manual Web Dashboard Trigger", -1, -1);
  transitionTo(STATE_POWER_CUT, "Manual Web Dashboard Trigger");
}

void handleApiToggleWatchdog() {
  watchdogEnabled = !watchdogEnabled;
  if (watchdogEnabled) {
    consecutiveFails = 0;
  }
  saveWatchdogState();
  addLog(watchdogEnabled ? "[SYS] Watchdog Enabled" : "[SYS] Watchdog Disabled via Dashboard");
  server.send(200, "application/json", "{\"enabled\":" + String(watchdogEnabled ? "true" : "false") + "}");
}

void handleApiOtaCheck() {
  addLog("[OTA] Manual OTA check triggered from web dashboard");
  checkForOTAUpdate();
  server.send(200, "application/json", "{\"status\":\"ok\"}");
}

// =========================================================================
// Setup
// =========================================================================
void setup() {
  // Line 1: Floating Hi-Z keeps 5V optocoupler completely OFF!
  pinMode(RELAY_PIN, INPUT);

  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, LOW);

  Serial.begin(115200);
  delay(500);

  if (!LittleFS.begin(true)) {
    Serial.println("LittleFS Mount Failed");
  } else {
    loadWatchdogState();
  }

  addLog("==========================================");
  addLog("  Dialog ZLT S50 Watchdog (Production)");
  addLog("==========================================");
  addLog("[INIT] Firmware Version: " + String(FIRMWARE_VERSION));
  addLog("[INIT] Pin " + String(RELAY_PIN) + " set to INPUT (Floating) -> Relay OFF [Green LED OFF]");

  // Wi-Fi initialization
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  addLog("[WIFI] Connecting to SSID: " + String(WIFI_SSID));

  // Server routes
  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_GET, handleApiStatus);
  server.on("/api/logs", HTTP_GET, handleApiLogs);
  server.on("/api/reboot", HTTP_POST, handleApiReboot);
  server.on("/api/watchdog/toggle", HTTP_POST, handleApiToggleWatchdog);
  server.on("/api/ota/check", HTTP_POST, handleApiOtaCheck);

  // Manual File Upload OTA Route (.bin)
  server.on("/update", HTTP_POST, []() {
    server.sendHeader("Connection", "close");
    if (Update.hasError()) {
      server.send(500, "text/plain", "FAIL: " + String(Update.errorString()));
      addLog("[OTA] Manual upload failed: " + String(Update.errorString()));
    } else {
      server.send(200, "text/plain", "OK");
      addLog("[OTA] Firmware uploaded successfully! Rebooting ESP32...");
      delay(500);
      ESP.restart();
    }
  }, []() {
    HTTPUpload& upload = server.upload();
    if (upload.status == UPLOAD_FILE_START) {
      addLog("[OTA] Starting binary flash: " + upload.filename);
      if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
        addLog("[OTA] Update.begin failed: " + String(Update.errorString()));
      }
    } else if (upload.status == UPLOAD_FILE_WRITE) {
      if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
        addLog("[OTA] Flash write error: " + String(Update.errorString()));
      }
    } else if (upload.status == UPLOAD_FILE_END) {
      if (Update.end(true)) {
        addLog("[OTA] Binary flash complete (" + String(upload.totalSize) + " bytes). Finalizing...");
      } else {
        addLog("[OTA] Flash end failed: " + String(Update.errorString()));
      }
    }
  });

  server.begin();
  addLog("[HTTP] Dashboard started on port 80");

  // Dedicated FreeRTOS task on Core 0: web dashboard NEVER freezes
  xTaskCreatePinnedToCore(
    webServerTask,
    "WebServerTask",
    8192,
    NULL,
    1,
    NULL,
    0
  );

  transitionTo(STATE_CONNECTING_WIFI);
}

// =========================================================================
// Main Loop (Core 1)
// =========================================================================
void loop() {
  updateStatusLED();

  unsigned long now = millis();

  // -----------------------------------------------------------------------
  // State Machine
  // -----------------------------------------------------------------------
  switch (currentState) {
    // 1. Connecting to Wi-Fi
    case STATE_CONNECTING_WIFI: {
      if (WiFi.status() == WL_CONNECTED) {
        addLog("[WIFI] Connected! IP: " + WiFi.localIP().toString());
        // Do NOT run blocking DNS/cloud calls here. Transition straight to monitoring
        transitionTo(STATE_MONITORING);
      } else {
        if (now - stateEnteredMs >= WIFI_CONNECT_TIMEOUT_MS) {
          addLog("[WIFI] Connect timeout reached (" + String(WIFI_CONNECT_TIMEOUT_MS/1000) + "s)!");
          queueOfflineLog("reboot", "Wi-Fi Association Timeout", -1, -1);
          transitionTo(STATE_POWER_CUT, "Wi-Fi Association Timeout (Router Wi-Fi frozen)");
        }
      }
      break;
    }

    // 2. Monitoring
    case STATE_MONITORING: {
      if (WiFi.status() != WL_CONNECTED) {
        addLog("[WIFI] Connection lost. Reconnecting...");
        transitionTo(STATE_CONNECTING_WIFI);
        break;
      }

      // Cloud Tasks - ONLY when internet is confirmed healthy!
      if (lastCheckSuccess && consecutiveFails == 0) {
        if (now - lastCommandPollMs >= COMMAND_POLL_INTERVAL_MS) {
          lastCommandPollMs = now;
          pollRemoteCommands();
        }

        if (now - lastOtaCheckMs >= OTA_CHECK_INTERVAL_MS) {
          lastOtaCheckMs = now;
          checkForOTAUpdate();
        }
      }

      #if ENABLE_PERIODIC_FAILSAFE
      if (lastRebootMs > 0 && (now - lastRebootMs >= (unsigned long)(PERIODIC_REBOOT_HOURS * 3600000UL))) {
        queueOfflineLog("reboot", "Scheduled Preventative Reboot", -1, -1);
        transitionTo(STATE_POWER_CUT, "Scheduled Preventative Reboot Interval");
        break;
      }
      #endif

      if (now - lastCheckMs >= CHECK_INTERVAL_MS) {
        lastCheckMs = now;
        
        if (watchdogEnabled) {
          int latency = 0;
          int httpCode = 0;
          bool ok = checkConnectivity(latency, httpCode);

          lastLatencyMs = latency;
          lastHttpCode = httpCode;
          lastCheckSuccess = ok;

          if (ok) {
            consecutiveFails = 0;
            addLog("[CHECK] SUCCESS via HTTP " + String(httpCode) + " (" + String(latency) + " ms)");
            if (publicIp == "") {
              fetchPublicIp();
            }
            processOfflineQueue(); // Only sync pending logs when internet is alive!
          } else {
            consecutiveFails++;
            IPAddress targetGw = (WiFi.gatewayIP()[0] != 0) ? WiFi.gatewayIP() : GATEWAY_IP;
            isGatewayReachable = Ping.ping(targetGw, 1);
            addLog("[CHECK] FAILED! (Fails: " + String(consecutiveFails) + "/" + String(MAX_CONSECUTIVE_FAILS) + 
                   ") [Gateway " + targetGw.toString() + " reachable: " + String(isGatewayReachable ? "YES" : "NO") + "]");

            if (consecutiveFails >= MAX_CONSECUTIVE_FAILS) {
              String reason = isGatewayReachable 
                  ? "Xray / WAN Lockup (Gateway alive, External HTTP failed)" 
                  : "Router Crash (Unresponsive to Gateway & WAN checks)";
              queueOfflineLog("reboot", reason, latency, httpCode);
              transitionTo(STATE_POWER_CUT, reason);
            }
          }
        } else {
          if (lastCheckSuccess) {
            processOfflineQueue();
          }
        }
      }
      break;
    }

    // 3. Power Cut State (Full 6s Reboot)
    case STATE_POWER_CUT: {
      if (now - stateEnteredMs >= POWER_CUT_DURATION_MS) {
        addLog("[RELAY] Power cut cycle finished (" + String(POWER_CUT_DURATION_MS/1000) + "s). Re-enabling 12V supply.");
        transitionTo(STATE_BOOT_COOLDOWN);
      }
      break;
    }

    // 4. Boot Cooldown State
    case STATE_BOOT_COOLDOWN: {
      if (now - stateEnteredMs >= BOOT_COOLDOWN_MS) {
        addLog("[BOOT] Cooldown finished (" + String(BOOT_COOLDOWN_MS/1000) + "s). Resuming watchdog.");
        WiFi.disconnect();
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
        transitionTo(STATE_CONNECTING_WIFI);
      }
      break;
    }
  }

  delay(10);
}
