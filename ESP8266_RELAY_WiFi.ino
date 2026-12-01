/*
 * File: ESP8266_RELAY_WiFi.ino
 * Target Board: ESP8266 (NodeMCU / WeMos D1 mini / ESP-12F / ESP8266 4路繼電器模組)
 *
 * 功能特色:
 * 1. WiFi STA + AP 模式:
 *    - 開機優先以 STA 模式嘗試連接 wifi_credentials.h 設定的 WiFi。
 *    - 若連線未成功，自動開啟 AP 模式 (預設 IP: 192.168.4.1)，
 *      並提供 Web 頁面供使用者掃描並輸入新的 SSID 與密碼 (存入 EEPROM)。
 * 2. 4 路 Relay Button 寸動模式 (GPIO 5, 4, 12, 13):
 *    - 低電位觸發繼電器：開機預設 HIGH (高電位-未吸磁)。
 *    - 點擊觸發後輸出 LOW 脈衝保持 1 秒 (1000 ms)，時間到自動回復 HIGH (未吸磁)。
 *    - 提供 Web 控制介面與 RESTful API (/relay?ch=1)。
 * 3. 鐵捲門電機保護機制 (GPIO 5 / GPIO 12 互斥):
 *    - GPIO 5 (Relay 1): 上升 (開啟)
 *    - GPIO 12 (Relay 3): 下降 (關閉)
 *    - GPIO 5 與 GPIO 12 為互斥狀態：其中一個動作發送後 10 秒內，
 *      另一個開關自動鎖定 (disable) 不可觸發，避免電機馬達受損。
 * 4. Home Assistant 整合 (MQTT Discovery):
 *    - 支援 MQTT 自動探索，自動在 Home Assistant 產生 4 個 Button 實體，
 *      並透過 availability 主題即時反映互斥鎖定 (無法使用/鎖定) 狀態。
 * 5. Serial Debug 資訊:
 *    - 輸出 WiFi 狀態變化、IP 位址、GPIO 脈衝與鎖定狀態、MQTT 連線狀態等。
 */

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <PubSubClient.h>
#include <EEPROM.h>

#include "wifi_credentials.h"

// =======================================================
// [使用者設定] 繼電器電位與時序參數
// =======================================================
const int DEFAULT_RELAY_LEVEL = HIGH;               // 開機與待機預設高電位 (未吸磁)
const int RELAY_ACTIVE_LEVEL = LOW;                 // 按鈕觸發脈衝電位 (吸磁)
const unsigned long RELAY_PULSE_DURATION_MS = 1000; // 脈衝保持時間: 1 秒
const unsigned long INTERLOCK_LOCK_MS = 10000;      // 鐵捲門互斥鎖定時間: 10 秒

// ===========================
// 硬體腳位定義 (4 路 Relay)
// ===========================
const int RELAY_PINS[4] = {5, 4, 12, 13};
const char* RELAY_NAMES[4] = {
  "Relay 1 (GPIO 5 - 上升/開啟)",
  "Relay 2 (GPIO 4 - 停止)",
  "Relay 3 (GPIO 12 - 下降/關閉)",
  "Relay 4 (GPIO 13)"
};
const char* RELAY_ROLES[4] = {"SHUTTER_UP", "STOP", "SHUTTER_DOWN", "GENERAL"};
const int SHUTTER_UP_CH = 0;   // GPIO 5 (上升/開啟)
const int SHUTTER_DOWN_CH = 2; // GPIO 12 (下降/關閉)

int relayStates[4] = {DEFAULT_RELAY_LEVEL, DEFAULT_RELAY_LEVEL, DEFAULT_RELAY_LEVEL, DEFAULT_RELAY_LEVEL};
bool relayPulsing[4] = {false, false, false, false};
unsigned long relayPulseStartMs[4] = {0, 0, 0, 0};
bool relayLocked[4] = {false, false, false, false};
unsigned long relayLockStartMs[4] = {0, 0, 0, 0};

// ===========================
// EEPROM 儲存 WiFi 與 MQTT 設定
// ===========================
#define EEPROM_SIZE 512
#define EEPROM_MAGIC 0x55AA
#define MQTT_SETTINGS_MAGIC 0x4D51
struct ConfigData {
  uint16_t magic;
  char ssid[32];
  char password[64];
};

struct MqttConfigData {
  uint16_t magic;
  char host[64];
  uint16_t port;
  char username[32];
  char password[64];
};

ConfigData customConfig;
MqttConfigData mqttConfig;

// ===========================
// 連線與狀態控制參數
// ===========================
const int WIFI_CONNECT_TIMEOUT_MS = 15000;
const unsigned long WIFI_RECONNECT_INTERVAL_MS = 30000;
unsigned long wifi_last_reconnect_ms = 0;
bool isApModeActive = false;
int connected_credential_index = -1; // -2: 自訂, >=0: 預設列表, -1: 未連線

// WebServer
ESP8266WebServer server(80);

// MQTT Client (用於 Home Assistant Discovery 與控制)
WiFiClient espClient;
PubSubClient mqttClient(espClient);
bool mqttEnabled = true; // 若連線失敗則跳過，不繼續阻塞或無限重連

// MQTT 參數 (若 HA 有 MQTT Broker，可在此設定或依需求修改)
#ifndef MQTT_BROKER_HOST
#define MQTT_BROKER_HOST "192.168.99.111"  // 請修改為您的 Home Assistant / MQTT Broker IP
#define MQTT_BROKER_PORT 1883
#define MQTT_USER "elhomeo"
#define MQTT_PASSWORD "39001678"
#endif

String chipId;
String mqttClientId;
unsigned long lastMqttRetryMs = 0;

// ===========================
// 函式宣告
// ===========================
int getInterlockPartner(int ch);
unsigned long getRemainingPulseMs(int ch);
unsigned long getRemainingLockMs(int ch);
bool isChannelLocked(int ch);
bool triggerRelayButton(int ch, const char* source = "LOCAL", String* rejectReason = nullptr);
void updateRelays();
void publishRelayStateMqtt(int ch);
void publishRelayAvailabilityMqtt(int ch, bool available);
void printSerialStatus();
void handleRoot();
void handleSaveConfig();
void handleSaveMqttConfig();
void handleRelayControl();
void handleStatusJson();
void setupWiFi();
void keepWiFiConnected();
void setupMqtt();
void reconnectMqtt();
void mqttCallback(char* topic, byte* payload, unsigned int length);
void publishHaDiscovery();

String htmlEscape(const String& value) {
  String escaped;
  escaped.reserve(value.length());
  for (size_t i = 0; i < value.length(); i++) {
    switch (value[i]) {
      case '&': escaped += "&amp;"; break;
      case '<': escaped += "&lt;"; break;
      case '>': escaped += "&gt;"; break;
      case '"': escaped += "&quot;"; break;
      case '\'': escaped += "&#39;"; break;
      default: escaped += value[i]; break;
    }
  }
  return escaped;
}

// ===========================
// EEPROM 讀寫
// ===========================
void loadConfigFromEEPROM() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(0, customConfig);
  if (customConfig.magic != EEPROM_MAGIC) {
    memset(&customConfig, 0, sizeof(customConfig));
  }

  memset(&mqttConfig, 0, sizeof(mqttConfig));
  strncpy(mqttConfig.host, MQTT_BROKER_HOST, sizeof(mqttConfig.host) - 1);
  mqttConfig.port = MQTT_BROKER_PORT;
  strncpy(mqttConfig.username, MQTT_USER, sizeof(mqttConfig.username) - 1);
  strncpy(mqttConfig.password, MQTT_PASSWORD, sizeof(mqttConfig.password) - 1);

  MqttConfigData savedMqttConfig;
  EEPROM.get(sizeof(ConfigData), savedMqttConfig);
  if (savedMqttConfig.magic == MQTT_SETTINGS_MAGIC &&
      savedMqttConfig.host[0] != '\0' &&
      memchr(savedMqttConfig.host, '\0', sizeof(savedMqttConfig.host)) != nullptr &&
      memchr(savedMqttConfig.username, '\0', sizeof(savedMqttConfig.username)) != nullptr &&
      memchr(savedMqttConfig.password, '\0', sizeof(savedMqttConfig.password)) != nullptr &&
      savedMqttConfig.port != 0) {
    mqttConfig = savedMqttConfig;
  }
}

void saveConfigToEEPROM(const String& newSsid, const String& newPass) {
  customConfig.magic = EEPROM_MAGIC;
  strncpy(customConfig.ssid, newSsid.c_str(), sizeof(customConfig.ssid) - 1);
  customConfig.ssid[sizeof(customConfig.ssid) - 1] = '\0';
  strncpy(customConfig.password, newPass.c_str(), sizeof(customConfig.password) - 1);
  customConfig.password[sizeof(customConfig.password) - 1] = '\0';

  EEPROM.put(0, customConfig);
  EEPROM.commit();
  Serial.printf("[EEPROM] New WiFi credentials saved: SSID='%s'\n", customConfig.ssid);
}

// ===========================
// GPIO Button 脈衝與鐵捲門互斥保護
// ===========================
int getInterlockPartner(int ch) {
  if (ch == SHUTTER_UP_CH) return SHUTTER_DOWN_CH;
  if (ch == SHUTTER_DOWN_CH) return SHUTTER_UP_CH;
  return -1;
}

unsigned long getRemainingPulseMs(int ch) {
  if (ch < 0 || ch >= 4 || !relayPulsing[ch]) return 0;
  unsigned long elapsed = millis() - relayPulseStartMs[ch];
  if (elapsed >= RELAY_PULSE_DURATION_MS) return 0;
  return RELAY_PULSE_DURATION_MS - elapsed;
}

unsigned long getRemainingLockMs(int ch) {
  if (ch < 0 || ch >= 4 || !relayLocked[ch]) return 0;
  unsigned long elapsed = millis() - relayLockStartMs[ch];
  if (elapsed >= INTERLOCK_LOCK_MS) return 0;
  return INTERLOCK_LOCK_MS - elapsed;
}

bool isChannelLocked(int ch) {
  if (ch < 0 || ch >= 4) return true;
  if (relayLocked[ch] && (millis() - relayLockStartMs[ch] < INTERLOCK_LOCK_MS)) {
    return true;
  }
  int partner = getInterlockPartner(ch);
  if (partner != -1 && (relayPulsing[partner] || relayStates[partner] == RELAY_ACTIVE_LEVEL)) {
    return true;
  }
  return false;
}

void publishRelayStateMqtt(int ch) {
  if (ch < 0 || ch >= 4 || !mqttClient.connected()) return;
  char stateTopic[64];
  snprintf(stateTopic, sizeof(stateTopic), "homeassistant/button/%s/relay%d/state", chipId.c_str(), ch + 1);
  mqttClient.publish(stateTopic, relayStates[ch] == RELAY_ACTIVE_LEVEL ? "ACTIVE" : "IDLE", true);
}

void publishRelayAvailabilityMqtt(int ch, bool available) {
  if (ch < 0 || ch >= 4 || !mqttClient.connected()) return;
  char availTopic[64];
  snprintf(availTopic, sizeof(availTopic), "homeassistant/button/%s/relay%d/availability", chipId.c_str(), ch + 1);
  mqttClient.publish(availTopic, available ? "online" : "offline", true);
}

void updateRelays() {
  unsigned long now = millis();
  for (int i = 0; i < 4; i++) {
    // 1. 檢查 1 秒脈衝是否到期，自動回復高電位 (未吸磁)
    if (relayPulsing[i] && (now - relayPulseStartMs[i] >= RELAY_PULSE_DURATION_MS)) {
      relayPulsing[i] = false;
      relayStates[i] = DEFAULT_RELAY_LEVEL;
      digitalWrite(RELAY_PINS[i], DEFAULT_RELAY_LEVEL);
      Serial.printf("[GPIO] %s: 1s pulse finished -> Returned to HIGH (未吸磁)\n", RELAY_NAMES[i]);
      publishRelayStateMqtt(i);
    }

    // 2. 檢查 10 秒互斥鎖定是否到期，解除鎖定
    if (relayLocked[i] && (now - relayLockStartMs[i] >= INTERLOCK_LOCK_MS)) {
      relayLocked[i] = false;
      Serial.printf("[INTERLOCK] %s: 10s protection elapsed -> UNLOCKED (enabled)\n", RELAY_NAMES[i]);
      publishRelayAvailabilityMqtt(i, true);
    }
  }
}

bool triggerRelayButton(int ch, const char* source, String* rejectReason) {
  updateRelays();

  if (ch < 0 || ch >= 4) {
    if (rejectReason) *rejectReason = "無效的繼電器通道";
    return false;
  }

  // 1. 檢查鐵捲門互斥鎖定 (GPIO 5 / GPIO 12)
  if (isChannelLocked(ch)) {
    unsigned long remMs = getRemainingLockMs(ch);
    unsigned long remSec = (remMs + 999) / 1000;
    if (remSec == 0) remSec = 1;
    Serial.printf("[INTERLOCK] %s trigger REJECTED (Source: %s) - Locked for %lu ms (%lus remaining)\n",
                  RELAY_NAMES[ch], source, remMs, remSec);
    if (rejectReason) {
      *rejectReason = String(RELAY_NAMES[ch]) + " 互斥保護鎖定中，請等待 " + String(remSec) + " 秒後再試";
    }
    return false;
  }

  // 2. 若該通道正在 1 秒脈衝期間，忽略重複觸發
  if (relayPulsing[ch]) {
    unsigned long remMs = getRemainingPulseMs(ch);
    Serial.printf("[GPIO] %s trigger IGNORED (Source: %s) - Already pulsing (%lu ms left)\n",
                  RELAY_NAMES[ch], source, remMs);
    if (rejectReason) {
      *rejectReason = String(RELAY_NAMES[ch]) + " 正在執行 1 秒脈衝動作中";
    }
    return false;
  }

  // 3. 二次硬體安全確認：禁止互斥雙通道同時吸磁
  int partner = getInterlockPartner(ch);
  if (partner != -1 && relayStates[partner] == RELAY_ACTIVE_LEVEL) {
    Serial.printf("[SAFETY] Aborted %s trigger: partner %s is still LOW!\n",
                  RELAY_NAMES[ch], RELAY_NAMES[partner]);
    if (rejectReason) {
      *rejectReason = "安全保護：互斥通道仍處於吸磁狀態";
    }
    return false;
  }

  // 4. 啟動 1 秒 LOW 脈衝 (吸磁)
  unsigned long now = millis();
  relayStates[ch] = RELAY_ACTIVE_LEVEL;
  digitalWrite(RELAY_PINS[ch], RELAY_ACTIVE_LEVEL);
  relayPulsing[ch] = true;
  relayPulseStartMs[ch] = now;

  Serial.printf("[GPIO] %s: Button PRESSED -> LOW (吸磁) for %lu ms (Triggered by %s)\n",
                RELAY_NAMES[ch], RELAY_PULSE_DURATION_MS, source);
  publishRelayStateMqtt(ch);

  // 5. 若為鐵捲門上升/下降 (GPIO 5 / 12)，鎖定另一方 10 秒
  if (partner != -1) {
    relayLocked[partner] = true;
    relayLockStartMs[partner] = now;
    Serial.printf("[INTERLOCK] %s LOCKED (disabled) for %lu ms due to %s\n",
                  RELAY_NAMES[partner], INTERLOCK_LOCK_MS, RELAY_NAMES[ch]);
    publishRelayAvailabilityMqtt(partner, false);
  }

  return true;
}

// ===========================
// Web 頁面與 API Handlers
// ===========================
const char PAGE_HEADER[] PROGMEM =
    "<!DOCTYPE html><html lang='zh-Hant'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ESP8266 鐵捲門 / Button 繼電器控制</title>"
    "<style>"
    "*{box-sizing:border-box}body{margin:0;font-family:ui-sans-serif,system-ui,sans-serif;background:#0f172a;color:#e2e8f0;padding:1.5rem}"
    ".wrap{max-width:34rem;margin:0 auto}h1{font-size:1.35rem;text-align:center;margin-bottom:1rem;color:#38bdf8}"
    ".card{background:#1e293b;border-radius:.75rem;padding:1.25rem;margin-bottom:1.25rem;border:1px solid #334155;box-shadow:0 4px 6px -1px rgba(0,0,0,0.3)}"
    ".card h2{font-size:1.05rem;margin-top:0;color:#94a3b8;border-bottom:1px solid #334155;padding-bottom:.5rem}"
    ".notice{background:#172554;border:1px solid #1d4ed8;color:#bfdbfe;border-radius:.5rem;padding:.65rem .85rem;font-size:.8rem;margin-bottom:1rem;line-height:1.4}"
    ".msg{display:none;border-radius:.5rem;padding:.6rem .85rem;font-size:.82rem;margin-bottom:.85rem}"
    ".msg-ok{display:block;background:#052e16;border:1px solid #16a34a;color:#86efac}"
    ".msg-err{display:block;background:#450a0a;border:1px solid #dc2626;color:#fca5a5}"
    ".grid{display:grid;grid-template-columns:1fr 1fr;gap:.85rem}"
    ".tile{background:#0f172a;border:1px solid #334155;border-radius:.6rem;padding:.75rem}"
    ".rname{font-size:.8rem;color:#cbd5e1;font-weight:600;margin-bottom:.25rem}"
    ".rstat{font-size:.75rem;color:#94a3b8;font-family:monospace;margin-bottom:.55rem;min-height:1.1rem}"
    ".btn{display:flex;align-items:center;justify-content:center;width:100%;padding:.75rem;border-radius:.5rem;font-weight:600;font-size:.9rem;text-decoration:none;border:none;cursor:pointer;transition:0.15s}"
    ".btn-ready{background:#0284c7;color:#fff}.btn-ready:hover{background:#0369a1}"
    ".btn-active{background:#22c55e;color:#052e16;cursor:wait}"
    ".btn-locked{background:#334155;color:#94a3b8;cursor:not-allowed;opacity:0.65}"
    ".btn-primary{background:#0284c7;color:#fff;width:100%}"
    ".row{display:flex;justify-content:space-between;padding:.35rem 0;font-size:.85rem;border-bottom:1px solid #283548}.row:last-child{border:none}"
    ".label{color:#94a3b8}.val{font-family:monospace;color:#f8fafc}"
    "input,select{width:100%;padding:.6rem;border-radius:.375rem;border:1px solid #475569;background:#0f172a;color:#fff;margin-top:.4rem;margin-bottom:.8rem}"
    "</style></head><body><div class='wrap'><h1>ESP8266 4路繼電器控制 (Button 模式)</h1>";

const char PAGE_SCRIPT[] PROGMEM =
    "<script>"
    "const labels=['上升 (開門)','停止','下降 (關門)','保留'];"
    "function showMsg(txt,ok){"
      "const m=document.getElementById('msg');"
      "m.textContent=txt;m.className='msg '+(ok?'msg-ok':'msg-err');"
    "}"
    "async function triggerRelay(ch){"
      "try{"
        "const r=await fetch('/relay?ch='+ch+'&ajax=1');"
        "const d=await r.json();"
        "showMsg(d.message||(d.ok?'已觸發':'操作被拒絕'),d.ok);"
      "}catch(e){showMsg('連線失敗，請檢查裝置狀態',false);}"
      "refreshStatus();"
    "}"
    "async function refreshStatus(){"
      "try{"
        "const r=await fetch('/status');"
        "if(!r.ok)return;"
        "const d=await r.json();"
        "d.relays.forEach((rel,idx)=>{"
          "const btn=document.getElementById('btn-'+rel.channel);"
          "const st=document.getElementById('st-'+rel.channel);"
          "if(!btn||!st)return;"
          "if(rel.pulsing){"
            "st.textContent='電位: LOW (吸磁中 '+(rel.pulse_remaining_ms/1000).toFixed(1)+'s)';"
            "st.style.color='#4ade80';"
            "btn.disabled=true;btn.className='btn btn-active';btn.textContent='動作中 (LOW 1s)';"
          "}else if(rel.locked){"
            "const sec=Math.ceil(rel.lock_remaining_ms/1000);"
            "st.textContent='電位: HIGH | 互斥鎖定剩 '+sec+'s';"
            "st.style.color='#f87171';"
            "btn.disabled=true;btn.className='btn btn-locked';btn.textContent='已鎖定 ('+sec+'s)';"
          "}else{"
            "st.textContent='電位: HIGH (未吸磁)';"
            "st.style.color='#94a3b8';"
            "btn.disabled=false;btn.className='btn btn-ready';btn.textContent=labels[idx];"
          "}"
        "});"
      "}catch(e){}"
    "}"
    "setInterval(refreshStatus,300);"
    "</script></body></html>";

void handleRoot() {
  updateRelays();

  String html;
  html.reserve(5120);
  html = FPSTR(PAGE_HEADER);

  // 1. 繼電器 Button 控制卡片
  html += "<div class='card'><h2>繼電器 Button 控制 (脈衝 1s / 自動回復 HIGH)</h2>";
  html += "<div class='notice'>鐵捲門電機保護：<b>GPIO 5 (上升)</b> 與 <b>GPIO 12 (下降)</b> 為互斥狀態，"
          "任一方發送動作後 <b>10 秒內</b>，另一方自動鎖定不可觸發。</div>";
  html += "<div id='msg' class='msg'></div>";
  html += "<div class='grid'>";

  const char* btnLabels[4] = {"上升 (開門)", "停止", "下降 (關門)", "保留"};
  for (int i = 0; i < 4; i++) {
    bool pulsing = relayPulsing[i];
    bool locked = !pulsing && isChannelLocked(i);
    unsigned long remSec = (getRemainingLockMs(i) + 999) / 1000;
    if (locked && remSec == 0) remSec = 1;

    html += "<div class='tile'>";
    html += "<div class='rname'>" + String(RELAY_NAMES[i]) + "</div>";
    html += "<div class='rstat' id='st-" + String(i + 1) + "' style='color:" +
            String(pulsing ? "#4ade80" : (locked ? "#f87171" : "#94a3b8")) + "'>";
    if (pulsing) {
      html += "電位: LOW (吸磁中)";
    } else if (locked) {
      html += "電位: HIGH | 互斥鎖定剩 " + String(remSec) + "s";
    } else {
      html += "電位: HIGH (未吸磁)";
    }
    html += "</div>";

    html += "<button type='button' id='btn-" + String(i + 1) + "' onclick='triggerRelay(" + String(i + 1) + ")' class='btn ";
    if (pulsing) {
      html += "btn-active' disabled>動作中 (LOW 1s)";
    } else if (locked) {
      html += "btn-locked' disabled>已鎖定 (" + String(remSec) + "s)";
    } else {
      html += "btn-ready'>" + String(btnLabels[i]);
    }
    html += "</button></div>";
  }
  html += "</div></div>";

  // 2. 系統與網路狀態卡片
  html += "<div class='card'><h2>系統與網路狀態</h2>";
  bool staOk = (WiFi.status() == WL_CONNECTED);
  html += "<div class='row'><span class='label'>WiFi STA 狀態</span><span class='val' style='color:" + String(staOk ? "#4ade80" : "#f87171") + "'>" + (staOk ? "已連線" : "未連線") + "</span></div>";
  if (staOk) {
    html += "<div class='row'><span class='label'>連線 SSID</span><span class='val'>" + WiFi.SSID() + " (" + String(WiFi.RSSI()) + " dBm)</span></div>";
    html += "<div class='row'><span class='label'>STA IP</span><span class='val'>" + WiFi.localIP().toString() + "</span></div>";
  }
  html += "<div class='row'><span class='label'>AP 狀態</span><span class='val'>" + String(isApModeActive ? "已啟動" : "關閉") + "</span></div>";
  if (isApModeActive) {
    html += "<div class='row'><span class='label'>AP SSID</span><span class='val'>" + String(AP_SSID) + "</span></div>";
    html += "<div class='row'><span class='label'>AP IP</span><span class='val'>" + WiFi.softAPIP().toString() + "</span></div>";
  }
  html += "<div class='row'><span class='label'>Home Assistant (MQTT)</span><span class='val' style='color:" + String(mqttClient.connected() ? "#4ade80" : "#fbbf24") + "'>" + (mqttClient.connected() ? "已連線" : "未連線/重試中") + "</span></div>";
  html += "<div class='row'><span class='label'>開機預設電位</span><span class='val'>" + String(DEFAULT_RELAY_LEVEL == HIGH ? "HIGH (未吸磁)" : "LOW") + "</span></div>";
  html += "<div class='row'><span class='label'>脈衝 / 互斥鎖定</span><span class='val'>1s 脈衝 / 10s 互斥</span></div>";
  html += "<div class='row'><span class='label'>Chip ID</span><span class='val'>" + chipId + "</span></div>";
  html += "</div>";

  // 3. WiFi 設定卡片 (供 AP 模式或欲變更設定時使用)
  html += "<div class='card'><h2>設定新 WiFi (STA 憑證)</h2>";
  html += "<form method='POST' action='/save'>";
  html += "<label class='label'>WiFi 名稱 (SSID)</label>";
  html += "<input type='text' name='ssid' id='ssid' placeholder='請輸入或掃描 SSID' value='" + String(customConfig.ssid) + "' required>";
  html += "<label class='label'>WiFi 密碼 (Password)</label>";
  html += "<input type='password' name='password' placeholder='請輸入 WiFi 密碼'>";
  html += "<button type='submit' class='btn btn-primary'>儲存並重新連線</button>";
  html += "</form>";
  html += "<p style='font-size:0.75rem;color:#64748b;margin-top:0.5rem;'>* 儲存後將存入 EEPROM，並自動嘗試重連至此熱點。</p>";
  html += "</div>";

  html += "<div class='card'><h2>MQTT 伺服器登入設定</h2>";
  html += "<form method='POST' action='/save-mqtt'>";
  html += "<label class='label'>伺服器位址</label>";
  html += "<input type='text' name='host' maxlength='63' value='" + htmlEscape(String(mqttConfig.host)) + "' required>";
  html += "<label class='label'>連接埠</label>";
  html += "<input type='number' name='port' min='1' max='65535' value='" + String(static_cast<unsigned int>(mqttConfig.port)) + "' required>";
  html += "<label class='label'>登入帳號（留空表示不使用帳號驗證）</label>";
  html += "<input type='text' name='username' maxlength='31' value='" + htmlEscape(String(mqttConfig.username)) + "'>";
  html += "<label class='label'>登入密碼</label>";
  html += "<input type='password' name='password' maxlength='63' placeholder='留空則保留目前密碼'>";
  html += "<label style='font-size:0.8rem;color:#94a3b8;'><input type='checkbox' name='clear_password' value='1' style='width:auto;margin-right:.4rem;'>清除已儲存的密碼</label>";
  html += "<button type='submit' class='btn btn-primary'>儲存 MQTT 設定並重新連線</button>";
  html += "</form>";
  html += "<p style='font-size:0.75rem;color:#64748b;margin-top:0.5rem;'>設定會存入 EEPROM，儲存後立即套用並重新連線。</p>";
  html += "</div>";

  html += "</div>";
  html += FPSTR(PAGE_SCRIPT);
  server.send(200, "text/html; charset=utf-8", html);
}

void handleSaveConfig() {
  if (server.hasArg("ssid")) {
    String newSsid = server.arg("ssid");
    String newPass = server.arg("password");
    newSsid.trim();
    newPass.trim();

    if (newSsid.length() > 0) {
      saveConfigToEEPROM(newSsid, newPass);
      String resp = "<html><head><meta charset='utf-8'><meta http-equiv='refresh' content='5;url=/'></head>"
                    "<body style='background:#0f172a;color:#fff;font-family:sans-serif;text-align:center;padding:3rem;'>"
                    "<h2>WiFi 設定已儲存！</h2><p>系統正在嘗試連接至: " + newSsid + "</p>"
                    "<p>5 秒後自動返回主頁...</p></body></html>";
      server.send(200, "text/html; charset=utf-8", resp);

      Serial.printf("[WIFI] Reconnecting with new SSID: %s\n", newSsid.c_str());
      WiFi.begin(newSsid.c_str(), newPass.c_str());
      return;
    }
  }
  server.send(400, "text/plain", "Bad Request: SSID is missing");
}

void handleSaveMqttConfig() {
  if (!server.hasArg("host") || !server.hasArg("port") ||
      !server.hasArg("username") || !server.hasArg("password")) {
    server.send(400, "text/plain; charset=utf-8", "缺少 MQTT 設定欄位");
    return;
  }

  String host = server.arg("host");
  String portText = server.arg("port");
  String username = server.arg("username");
  String password = server.arg("password");
  host.trim();
  portText.trim();

  bool validPortText = portText.length() > 0;
  for (size_t i = 0; i < portText.length(); i++) {
    if (!isDigit(portText[i])) {
      validPortText = false;
      break;
    }
  }
  long port = validPortText ? portText.toInt() : 0;

  if (host.length() == 0 || host.length() >= sizeof(mqttConfig.host) ||
      username.length() >= sizeof(mqttConfig.username) ||
      password.length() >= sizeof(mqttConfig.password) ||
      port < 1 || port > 65535) {
    server.send(400, "text/plain; charset=utf-8", "MQTT 設定無效，請檢查主機、連接埠及欄位長度");
    return;
  }

  MqttConfigData previousConfig = mqttConfig;
  mqttConfig.magic = MQTT_SETTINGS_MAGIC;
  strncpy(mqttConfig.host, host.c_str(), sizeof(mqttConfig.host) - 1);
  mqttConfig.host[sizeof(mqttConfig.host) - 1] = '\0';
  mqttConfig.port = static_cast<uint16_t>(port);
  strncpy(mqttConfig.username, username.c_str(), sizeof(mqttConfig.username) - 1);
  mqttConfig.username[sizeof(mqttConfig.username) - 1] = '\0';

  if (server.hasArg("clear_password")) {
    mqttConfig.password[0] = '\0';
  } else if (password.length() > 0) {
    strncpy(mqttConfig.password, password.c_str(), sizeof(mqttConfig.password) - 1);
    mqttConfig.password[sizeof(mqttConfig.password) - 1] = '\0';
  }

  EEPROM.put(sizeof(ConfigData), mqttConfig);
  if (!EEPROM.commit()) {
    mqttConfig = previousConfig;
    EEPROM.put(sizeof(ConfigData), previousConfig);
    server.send(500, "text/plain; charset=utf-8", "無法將 MQTT 設定儲存至 EEPROM");
    return;
  }

  mqttClient.disconnect();
  mqttClient.setServer(mqttConfig.host, mqttConfig.port);
  lastMqttRetryMs = millis() - 10000;

  server.send(200, "text/html; charset=utf-8",
              "<html><head><meta charset='utf-8'><meta http-equiv='refresh' content='5;url=/'></head>"
              "<body style='background:#0f172a;color:#fff;font-family:sans-serif;text-align:center;padding:3rem;'>"
              "<h2>MQTT 設定已儲存</h2><p>設定已套用，裝置正在重新連線。</p>"
              "<p>5 秒後自動返回主頁...</p></body></html>");
  Serial.printf("[MQTT] Settings saved for broker %s:%u\n",
                mqttConfig.host, static_cast<unsigned int>(mqttConfig.port));
}

void handleRelayControl() {
  bool isAjax = server.hasArg("ajax") || server.arg("format") == "json";

  if (!server.hasArg("ch")) {
    if (isAjax) {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"message\":\"Missing ch parameter\"}");
    } else {
      server.send(400, "text/plain; charset=utf-8", "Missing ch parameter (1-4)");
    }
    return;
  }

  int ch = server.arg("ch").toInt() - 1;
  if (ch < 0 || ch >= 4) {
    if (isAjax) {
      server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"message\":\"Invalid channel (1-4)\"}");
    } else {
      server.send(400, "text/plain; charset=utf-8", "Invalid channel (1-4)");
    }
    return;
  }

  if (server.hasArg("state")) {
    String st = server.arg("state");
    if (st == "0" || st.equalsIgnoreCase("OFF")) {
      const char* msg = "Button mode auto-returns to HIGH after 1s; state=0 is ignored";
      if (isAjax) {
        server.send(400, "application/json; charset=utf-8", String("{\"ok\":false,\"message\":\"") + msg + "\"}");
      } else {
        server.send(400, "text/plain; charset=utf-8", msg);
      }
      return;
    }
  }

  String rejectReason;
  bool ok = triggerRelayButton(ch, "WEB_HTTP", &rejectReason);

  if (ok) {
    if (isAjax) {
      String json = "{\"ok\":true,\"channel\":" + String(ch + 1) +
                    ",\"pulse_ms\":" + String(RELAY_PULSE_DURATION_MS) +
                    ",\"message\":\"" + String(RELAY_NAMES[ch]) + " 已觸發 1 秒脈衝\"}";
      server.send(200, "application/json; charset=utf-8", json);
    } else {
      server.sendHeader("Location", "/");
      server.send(303);
    }
    return;
  }

  bool locked = isChannelLocked(ch);
  unsigned long remMs = getRemainingLockMs(ch);
  if (isAjax) {
    String json = "{\"ok\":false,\"channel\":" + String(ch + 1) +
                  ",\"locked\":" + String(locked ? "true" : "false") +
                  ",\"remaining_ms\":" + String(remMs) +
                  ",\"message\":\"" + rejectReason + "\"}";
    server.send(423, "application/json; charset=utf-8", json);
  } else {
    String resp = "<html><head><meta charset='utf-8'><meta http-equiv='refresh' content='2;url=/'></head>"
                  "<body style='background:#0f172a;color:#fca5a5;font-family:sans-serif;text-align:center;padding:3rem;'>"
                  "<h2>操作鎖定 / 無法觸發</h2><p>" + rejectReason + "</p>"
                  "<p><a href='/' style='color:#38bdf8;'>返回控制頁</a></p></body></html>";
    server.send(423, "text/html; charset=utf-8", resp);
  }
}

void handleStatusJson() {
  updateRelays();

  String json = "{";
  json += "\"chip_id\":\"" + chipId + "\",";
  json += "\"mode\":\"BUTTON\",";
  json += "\"default_level\":\"" + String(DEFAULT_RELAY_LEVEL == HIGH ? "HIGH" : "LOW") + "\",";
  json += "\"pulse_ms\":" + String(RELAY_PULSE_DURATION_MS) + ",";
  json += "\"interlock_ms\":" + String(INTERLOCK_LOCK_MS) + ",";
  json += "\"wifi_status\":\"" + String(WiFi.status() == WL_CONNECTED ? "CONNECTED" : "DISCONNECTED") + "\",";
  json += "\"local_ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"ap_ip\":\"" + WiFi.softAPIP().toString() + "\",";
  json += "\"mqtt_connected\":" + String(mqttClient.connected() ? "true" : "false") + ",";
  json += "\"relays\":[";
  for (int i = 0; i < 4; i++) {
    bool pulsing = relayPulsing[i];
    bool locked = !pulsing && isChannelLocked(i);
    unsigned long pulseRem = getRemainingPulseMs(i);
    unsigned long lockRem = getRemainingLockMs(i);
    json += "{\"channel\":" + String(i + 1) + ",";
    json += "\"pin\":" + String(RELAY_PINS[i]) + ",";
    json += "\"name\":\"" + String(RELAY_NAMES[i]) + "\",";
    json += "\"role\":\"" + String(RELAY_ROLES[i]) + "\",";
    json += "\"level\":\"" + String(relayStates[i] == HIGH ? "HIGH" : "LOW") + "\",";
    json += "\"state\":\"" + String(relayStates[i] == RELAY_ACTIVE_LEVEL ? "ACTIVE" : "IDLE") + "\",";
    json += "\"pulsing\":" + String(pulsing ? "true" : "false") + ",";
    json += "\"pulse_remaining_ms\":" + String(pulseRem) + ",";
    json += "\"locked\":" + String(locked ? "true" : "false") + ",";
    json += "\"lock_remaining_ms\":" + String(lockRem) + "}";
    if (i < 3) json += ",";
  }
  json += "]}";
  server.send(200, "application/json; charset=utf-8", json);
}

// ===========================
// WiFi 初始化與 STA + AP 邏輯
// ===========================
void setupWiFi() {
  Serial.println("\n==========================================");
  Serial.println("[WIFI] Starting WiFi Initialization...");

  WiFi.persistent(false);
  WiFi.disconnect();
  delay(100);

  bool connected = false;

  // 1. 先嘗試 EEPROM 中自訂的 WiFi
  if (customConfig.magic == EEPROM_MAGIC && strlen(customConfig.ssid) > 0) {
    Serial.printf("[WIFI] Attempting connection to custom SSID: '%s'...\n", customConfig.ssid);
    WiFi.mode(WIFI_STA);
    WiFi.begin(customConfig.ssid, customConfig.password);

    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - t0) < WIFI_CONNECT_TIMEOUT_MS) {
      delay(300);
      Serial.print(".");
    }
    Serial.println();

    if (WiFi.status() == WL_CONNECTED) {
      connected = true;
      connected_credential_index = -2;
      Serial.printf("[WIFI] Successfully connected to custom SSID '%s'!\n", customConfig.ssid);
    } else {
      Serial.printf("[WIFI] Failed to connect to custom SSID '%s'.\n", customConfig.ssid);
    }
  }

  // 2. 若自訂失敗，逐一嘗試 wifi_credentials.h 內的列表
  if (!connected) {
    for (int i = 0; i < num_credentials; i++) {
      Serial.printf("[WIFI] Attempting credential %d/%d: SSID='%s'...\n",
                    i + 1, num_credentials, wifi_credentials[i].ssid);
      WiFi.mode(WIFI_STA);
      WiFi.begin(wifi_credentials[i].ssid, wifi_credentials[i].password);

      unsigned long t0 = millis();
      while (WiFi.status() != WL_CONNECTED && (millis() - t0) < WIFI_CONNECT_TIMEOUT_MS) {
        delay(300);
        Serial.print(".");
      }
      Serial.println();

      if (WiFi.status() == WL_CONNECTED) {
        connected = true;
        connected_credential_index = i;
        Serial.printf("[WIFI] Successfully connected to '%s'!\n", wifi_credentials[i].ssid);
        break;
      }
      Serial.printf("[WIFI] Failed to connect to '%s'.\n", wifi_credentials[i].ssid);
    }
  }

  // 3. 判斷連線結果
  if (connected) {
    isApModeActive = false;
    Serial.println("[WIFI] Status: STA Connected");
    Serial.printf("[WIFI] Station IP: %s\n", WiFi.localIP().toString().c_str());
    Serial.printf("[WIFI] Gateway:    %s\n", WiFi.gatewayIP().toString().c_str());
    Serial.printf("[WIFI] RSSI:       %d dBm\n", WiFi.RSSI());
  } else {
    Serial.println("[WIFI] Status: STA Connect Failed!");
    Serial.println("[WIFI] Switching to AP Mode for configuration...");
    connected_credential_index = -1;
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(AP_SSID, AP_PASSWORD);
    isApModeActive = true;

    Serial.printf("[WIFI] AP Mode Started. SSID: '%s', Password: '%s'\n", AP_SSID, AP_PASSWORD);
    Serial.printf("[WIFI] AP IP Address: %s\n", WiFi.softAPIP().toString().c_str());
    Serial.println("[WIFI] Please connect to this AP and open browser at http://192.168.4.1 to configure WiFi.");
  }
  Serial.println("==========================================\n");
}

void keepWiFiConnected() {
  if (WiFi.status() == WL_CONNECTED) {
    return;
  }

  unsigned long now = millis();
  if (now - wifi_last_reconnect_ms >= WIFI_RECONNECT_INTERVAL_MS) {
    wifi_last_reconnect_ms = now;
    Serial.println("[WIFI] STA disconnected. Attempting background reconnect...");

    if (!isApModeActive) {
      Serial.println("[WIFI] Enabling fallback AP mode...");
      WiFi.mode(WIFI_AP_STA);
      WiFi.softAP(AP_SSID, AP_PASSWORD);
      isApModeActive = true;
      Serial.printf("[WIFI] AP IP: %s\n", WiFi.softAPIP().toString().c_str());
    }

    if (customConfig.magic == EEPROM_MAGIC && strlen(customConfig.ssid) > 0) {
      WiFi.begin(customConfig.ssid, customConfig.password);
    } else if (connected_credential_index >= 0 && connected_credential_index < num_credentials) {
      WiFi.begin(wifi_credentials[connected_credential_index].ssid,
                 wifi_credentials[connected_credential_index].password);
    } else {
      WiFi.begin();
    }
  }
}

// ===========================
// Home Assistant (MQTT Discovery - Button 模式)
// ===========================
void setupMqtt() {
  mqttClient.setServer(mqttConfig.host, mqttConfig.port);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setBufferSize(1024);
  Serial.printf("[MQTT] Configured Broker: %s:%d (Client ID: %s)\n",
                mqttConfig.host, mqttConfig.port, mqttClientId.c_str());
}

void publishHaDiscovery() {
  char lwtTopic[64];
  snprintf(lwtTopic, sizeof(lwtTopic), "homeassistant/button/%s/status", chipId.c_str());
  mqttClient.publish(lwtTopic, "online", true);

  const char* haNames[4] = {
    "捲門上升 (GPIO 5)",
    "停止",
    "捲門下降 (GPIO 12)",
    "ESP8266 Relay 4 (GPIO 13)"
  };
  const char* haIcons[4] = {
    "mdi:arrow-up-bold-box",
    "mdi:gesture-tap-button",
    "mdi:arrow-down-bold-box",
    "mdi:gesture-tap-button"
  };

  for (int i = 0; i < 4; i++) {
    // 清除舊版 switch discovery 設定，避免 HA 保留舊開關實體
    char oldSwitchConfigTopic[96];
    snprintf(oldSwitchConfigTopic, sizeof(oldSwitchConfigTopic), "homeassistant/switch/%s_relay%d/config", chipId.c_str(), i + 1);
    mqttClient.publish(oldSwitchConfigTopic, "", true);

    char configTopic[96];
    char payload[768];
    snprintf(configTopic, sizeof(configTopic), "homeassistant/button/%s_relay%d/config", chipId.c_str(), i + 1);

    char cmdTopic[64];
    char availTopic[64];
    snprintf(cmdTopic, sizeof(cmdTopic), "homeassistant/button/%s/relay%d/press", chipId.c_str(), i + 1);
    snprintf(availTopic, sizeof(availTopic), "homeassistant/button/%s/relay%d/availability", chipId.c_str(), i + 1);

    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"%s\","
             "\"unique_id\":\"%s_relay_%d\","
             "\"command_topic\":\"%s\","
             "\"payload_press\":\"PRESS\","
             "\"icon\":\"%s\","
             "\"availability\":["
               "{\"topic\":\"%s\"},"
               "{\"topic\":\"%s\"}"
             "],"
             "\"availability_mode\":\"all\","
             "\"device\":{"
               "\"identifiers\":[\"%s\"],"
               "\"name\":\"ESP8266 4-Relay Controller\","
               "\"model\":\"ESP8266 Relay (Button/Shutter)\","
               "\"manufacturer\":\"DIY\""
             "}"
             "}",
             haNames[i], chipId.c_str(), i + 1, cmdTopic, haIcons[i], lwtTopic, availTopic, chipId.c_str());

    bool ok = mqttClient.publish(configTopic, payload, true);
    Serial.printf("[HA-Discovery] Relay %d button discovery published (%s)\n", i + 1, ok ? "OK" : "FAILED");

    publishRelayAvailabilityMqtt(i, !isChannelLocked(i));
    publishRelayStateMqtt(i);
  }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  char message[32];
  unsigned int copyLen = (length < sizeof(message) - 1) ? length : (sizeof(message) - 1);
  memcpy(message, payload, copyLen);
  message[copyLen] = '\0';

  Serial.printf("[MQTT] Message received on [%s]: %s\n", topic, message);

  String topStr = String(topic);
  for (int i = 0; i < 4; i++) {
    String targetCmd = "homeassistant/button/" + chipId + "/relay" + String(i + 1) + "/press";
    if (topStr == targetCmd) {
      if (strcasecmp(message, "PRESS") == 0 || strcasecmp(message, "ON") == 0 ||
          strcasecmp(message, "TRIGGER") == 0 || strcmp(message, "1") == 0) {
        String reason;
        if (!triggerRelayButton(i, "MQTT_HA", &reason)) {
          Serial.printf("[MQTT] Trigger rejected for Relay %d: %s\n", i + 1, reason.c_str());
        }
      }
      break;
    }
  }
}

void reconnectMqtt() {
  if (WiFi.status() != WL_CONNECTED) return;

  unsigned long now = millis();
  if (now - lastMqttRetryMs < 10000) return;
  lastMqttRetryMs = now;

  Serial.printf("[MQTT] Attempting connection to %s:%u as '%s'...\n",
                mqttConfig.host, static_cast<unsigned int>(mqttConfig.port), mqttClientId.c_str());

  char lwtTopic[64];
  snprintf(lwtTopic, sizeof(lwtTopic), "homeassistant/button/%s/status", chipId.c_str());

  bool connected = false;
  if (strlen(mqttConfig.username) > 0) {
    connected = mqttClient.connect(mqttClientId.c_str(), mqttConfig.username, mqttConfig.password, lwtTopic, 0, true, "offline");
  } else {
    connected = mqttClient.connect(mqttClientId.c_str(), lwtTopic, 0, true, "offline");
  }

  if (connected) {
    Serial.println("[MQTT] Connected successfully to MQTT Broker!");

    for (int i = 0; i < 4; i++) {
      char cmdTopic[64];
      snprintf(cmdTopic, sizeof(cmdTopic), "homeassistant/button/%s/relay%d/press", chipId.c_str(), i + 1);
      mqttClient.subscribe(cmdTopic);
      Serial.printf("[MQTT] Subscribed: %s\n", cmdTopic);
    }

    publishHaDiscovery();
  } else {
    Serial.printf("[MQTT] Connect failed, rc=%d. Will retry in 10s.\n", mqttClient.state());
  }
}

// ===========================
// Serial 互動與 Debug 指令
// ===========================
void printSerialStatus() {
  updateRelays();
  Serial.println("\n---------- SYSTEM STATUS ----------");
  Serial.printf("WiFi Mode:     %s\n", (WiFi.getMode() == WIFI_STA) ? "STA" : (WiFi.getMode() == WIFI_AP) ? "AP" : "AP+STA");
  Serial.printf("WiFi Status:   %s\n", (WiFi.status() == WL_CONNECTED) ? "CONNECTED" : "DISCONNECTED");
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("SSID:          %s\n", WiFi.SSID().c_str());
    Serial.printf("STA IP:        %s\n", WiFi.localIP().toString().c_str());
    Serial.printf("Signal RSSI:   %d dBm\n", WiFi.RSSI());
  }
  if (isApModeActive) {
    Serial.printf("AP SSID:       %s\n", AP_SSID);
    Serial.printf("AP IP:         %s\n", WiFi.softAPIP().toString().c_str());
  }
  Serial.printf("MQTT Status:   %s\n", mqttClient.connected() ? "CONNECTED" : "DISCONNECTED");
  Serial.printf("Relay Mode:    BUTTON (Pulse: %lu ms, GPIO 5/12 Interlock: %lu ms)\n",
                RELAY_PULSE_DURATION_MS, INTERLOCK_LOCK_MS);
  Serial.printf("Default Level: %s (未吸磁)\n", DEFAULT_RELAY_LEVEL == HIGH ? "HIGH" : "LOW");
  Serial.println("GPIO Relays Status:");
  for (int i = 0; i < 4; i++) {
    bool locked = isChannelLocked(i);
    unsigned long lockRem = getRemainingLockMs(i);
    Serial.printf("  - %-30s: %s (Pin %d)%s%s\n",
                  RELAY_NAMES[i],
                  (relayStates[i] == HIGH ? "HIGH" : "LOW"),
                  RELAY_PINS[i],
                  relayPulsing[i] ? " [PULSING 1s]" : "",
                  locked ? (String(" [LOCKED ") + String((lockRem + 999) / 1000) + "s]").c_str() : "");
  }
  Serial.printf("Free Heap:     %u bytes\n", ESP.getFreeHeap());
  Serial.println("-----------------------------------\n");
}

String serialBuffer = "";
void handleSerialInput() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (serialBuffer.length() > 0) {
        serialBuffer.trim();
        serialBuffer.toUpperCase();

        if (serialBuffer == "STATUS" || serialBuffer == "INFO") {
          printSerialStatus();
        } else if (serialBuffer == "IP") {
          Serial.printf("STA IP: %s | AP IP: %s\n", WiFi.localIP().toString().c_str(), WiFi.softAPIP().toString().c_str());
        } else if (serialBuffer.startsWith("RELAY")) {
          String argPart = serialBuffer.substring(5);
          argPart.trim();
          int ch = argPart.toInt() - 1;
          if (ch >= 0 && ch < 4) {
            if (argPart.endsWith("OFF") || argPart.endsWith(" 0")) {
              Serial.println("[GPIO] Button mode auto-returns to HIGH after 1s; OFF command is ignored.");
            } else {
              String reason;
              if (!triggerRelayButton(ch, "SERIAL_CMD", &reason)) {
                Serial.printf("[SERIAL] Trigger rejected: %s\n", reason.c_str());
              }
            }
          } else {
            Serial.println("Invalid relay number (1-4).");
          }
        } else if (serialBuffer == "HELP") {
          Serial.println("Commands:");
          Serial.println("  STATUS               - Print WiFi, IP, and Relay status");
          Serial.println("  IP                   - Print current IP addresses");
          Serial.println("  RELAY <1-4> [PRESS]  - Trigger 1s LOW pulse (GPIO 5/12 have 10s interlock)");
          Serial.println("  HELP                 - Display this help message");
        } else {
          Serial.printf("Unknown command: %s (Type 'HELP' for commands)\n", serialBuffer.c_str());
        }
        serialBuffer = "";
      }
    } else {
      if (serialBuffer.length() < 64) {
        serialBuffer += c;
      }
    }
  }
}

// ===========================
// Arduino 主程式 (setup & loop)
// ===========================
void setup() {
  // 1. 最優先初始化 GPIO (5, 4, 12, 13)，先寫入預設高電位(未吸磁)再設為 OUTPUT
  for (int i = 0; i < 4; i++) {
    digitalWrite(RELAY_PINS[i], DEFAULT_RELAY_LEVEL);
    pinMode(RELAY_PINS[i], OUTPUT);
    relayStates[i] = DEFAULT_RELAY_LEVEL;
    relayPulsing[i] = false;
    relayPulseStartMs[i] = 0;
    relayLocked[i] = false;
    relayLockStartMs[i] = 0;
  }

  Serial.begin(115200);
  delay(200);
  Serial.println("\n\n==========================================");
  Serial.println("   ESP8266 4-Relay Controller Booting...   ");
  Serial.println("==========================================");

  Serial.printf("[GPIO] Initializing relay pins (5, 4, 12, 13) to %s (未吸磁)...\n",
                DEFAULT_RELAY_LEVEL == HIGH ? "HIGH" : "LOW");
  for (int i = 0; i < 4; i++) {
    Serial.printf("[GPIO] %s initialized to OUTPUT, Level: %s\n",
                  RELAY_NAMES[i],
                  DEFAULT_RELAY_LEVEL == HIGH ? "HIGH" : "LOW");
  }

  // 讀取 EEPROM 自訂 WiFi
  loadConfigFromEEPROM();

  // 產生唯一的 Client / Chip ID
  chipId = String(ESP.getChipId(), HEX);
  chipId.toUpperCase();
  mqttClientId = "ESP8266_Relay_" + chipId;
  Serial.printf("[SYSTEM] Chip ID: %s\n", chipId.c_str());

  // 2. WiFi 連線 (STA 優先，失敗則 AP)
  setupWiFi();

  // 3. 啟動 WebServer
  server.on("/", HTTP_GET, handleRoot);
  server.on("/relay", HTTP_GET, handleRelayControl);
  server.on("/save", HTTP_POST, handleSaveConfig);
  server.on("/save-mqtt", HTTP_POST, handleSaveMqttConfig);
  server.on("/status", HTTP_GET, handleStatusJson);
  server.onNotFound(handleRoot);
  server.begin();
  Serial.println("[HTTP] Web Server started on port 80.");

  // 4. 設定 MQTT (Home Assistant)
  setupMqtt();

  Serial.println("[SYSTEM] Setup completed successfully!\n");
  printSerialStatus();
}

void loop() {
  updateRelays();
  keepWiFiConnected();
  server.handleClient();

  if (WiFi.status() == WL_CONNECTED) {
    if (!mqttClient.connected()) {
      reconnectMqtt();
    } else {
      mqttClient.loop();
    }
  }

  handleSerialInput();
  delay(1);
}
