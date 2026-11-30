/*
 * File: ESP8266_RELAY_WiFi.ino
 * Target Board: ESP8266 (NodeMCU / WeMos D1 mini / ESP-12F / ESP8266 4路繼電器模組)
 *
 * 功能特色:
 * 1. WiFi STA + AP 模式:
 *    - 開機優先以 STA 模式嘗試連接 wifi_credentials.h 設定的 WiFi。
 *    - 若連線未成功，自動開啟 AP 模式 (預設 IP: 192.168.4.1)，
 *      並提供 Web 頁面供使用者掃描並輸入新的 SSID 與密碼 (存入 EEPROM)。
 * 2. 4 路 Relay (GPIO 5, 4, 12, 13):
 *    - 設定為 OUTPUT，預設低電位 (LOW / OFF)。
 *    - 提供 Web 控制介面與 RESTful API (/relay?ch=1&state=1)。
 * 3. Home Assistant 整合 (MQTT Discovery):
 *    - 支援 MQTT 自動探索 (Home Assistant MQTT Discovery)，連上後會自動在 Home Assistant 產生 4 個 Switch 實體。
 *    - 亦可透過原生 HTTP RESTful API 或 Webhook / HA REST Switch 接入。
 * 4. Serial Debug 資訊:
 *    - 輸出 WiFi 狀態變化、IP 位址、GPIO 電位變更、MQTT 連線狀態等。
 */

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <PubSubClient.h>
#include <EEPROM.h>

#include "wifi_credentials.h"

// ===========================
// 硬體腳位定義 (4 路 Relay)
// ===========================
const int RELAY_PINS[4] = {5, 4, 12, 13};
const char* RELAY_NAMES[4] = {"Relay 1 (GPIO 5)", "Relay 2 (GPIO 4)", "Relay 3 (GPIO 12)", "Relay 4 (GPIO 13)"};
int relayStates[4] = {HIGH, HIGH, HIGH, HIGH}; // 預設皆為高電位 (HIGH)

// ===========================
// EEPROM 儲存自訂 WiFi 結構
// ===========================
#define EEPROM_SIZE 256
#define EEPROM_MAGIC 0x55AA
struct ConfigData {
  uint16_t magic;
  char ssid[32];
  char password[64];
};

ConfigData customConfig;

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
void setRelayState(int channelIndex, int state, const char* source = "LOCAL");
void printSerialStatus();
void handleRoot();
void handleSaveConfig();
void handleRelayControl();
void handleStatusJson();
void handleScanWifi();
void setupWiFi();
void keepWiFiConnected();
void setupMqtt();
void reconnectMqtt();
void mqttCallback(char* topic, byte* payload, unsigned int length);
void publishHaDiscovery();

// ===========================
// EEPROM 讀寫
// ===========================
void loadConfigFromEEPROM() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(0, customConfig);
  if (customConfig.magic != EEPROM_MAGIC) {
    memset(&customConfig, 0, sizeof(customConfig));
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
// GPIO 控制與 Debug 輸出
// ===========================
void setRelayState(int ch, int state, const char* source) {
  if (ch < 0 || ch >= 4) return;
  int oldState = relayStates[ch];
  relayStates[ch] = (state == HIGH) ? HIGH : LOW;
  digitalWrite(RELAY_PINS[ch], relayStates[ch]);

  Serial.printf("[GPIO] %s: Changed from %s to %s (Triggered by %s)\n",
                RELAY_NAMES[ch],
                oldState == HIGH ? "HIGH" : "LOW",
                relayStates[ch] == HIGH ? "HIGH" : "LOW",
                source);

  // 若 MQTT 連線中，發布狀態回報給 Home Assistant
  if (mqttClient.connected()) {
    char stateTopic[64];
    snprintf(stateTopic, sizeof(stateTopic), "homeassistant/switch/%s/relay%d/state", chipId.c_str(), ch + 1);
    mqttClient.publish(stateTopic, relayStates[ch] == HIGH ? "ON" : "OFF", true);
  }
}

// ===========================
// Web 頁面與 API Handlers
// ===========================
const char PAGE_HEADER[] PROGMEM =
    "<!DOCTYPE html><html lang='zh-Hant'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ESP8266 Relay 控制中心</title>"
    "<style>"
    "*{box-sizing:border-box}body{margin:0;font-family:ui-sans-serif,system-ui,sans-serif;background:#0f172a;color:#e2e8f0;padding:1.5rem}"
    ".wrap{max-width:32rem;margin:0 auto}h1{font-size:1.4rem;text-align:center;margin-bottom:1rem;color:#38bdf8}"
    ".card{background:#1e293b;border-radius:.75rem;padding:1.25rem;margin-bottom:1.25rem;border:1px solid #334155;box-shadow:0 4px 6px -1px rgba(0,0,0,0.3)}"
    ".card h2{font-size:1.1rem;margin-top:0;color:#94a3b8;border-bottom:1px solid #334155;padding-bottom:.5rem}"
    ".grid{display:grid;grid-template-columns:1fr 1fr;gap:.75rem}"
    ".btn{display:flex;align-items:center;justify-content:center;padding:.75rem;border-radius:.5rem;font-weight:600;font-size:.9rem;text-decoration:none;border:none;cursor:pointer;transition:0.2s}"
    ".btn-on{background:#22c55e;color:#052e16}.btn-off{background:#475569;color:#e2e8f0}.btn-primary{background:#0284c7;color:#fff;width:100%}"
    ".row{display:flex;justify-content:space-between;padding:.35rem 0;font-size:.85rem;border-bottom:1px solid #283548}.row:last-child{border:none}"
    ".label{color:#94a3b8}.val{font-family:monospace;color:#f8fafc}"
    "input,select{width:100%;padding:.6rem;border-radius:.375rem;border:1px solid #475569;background:#0f172a;color:#fff;margin-top:.4rem;margin-bottom:.8rem}"
    "</style></head><body><div class='wrap'><h1>ESP8266 4路繼電器控制</h1>";

void handleRoot() {
  String html;
  html.reserve(3072);
  html = FPSTR(PAGE_HEADER);

  // 1. 繼電器開關卡片
  html += "<div class='card'><h2>繼電器控制 (GPIO 5, 4, 12, 13)</h2>";
  html += "<div class='grid'>";
  for (int i = 0; i < 4; i++) {
    bool isOn = (relayStates[i] == HIGH);
    html += "<div><div style='font-size:0.8rem;color:#94a3b8;margin-bottom:0.25rem;'>" + String(RELAY_NAMES[i]) + "</div>";
    html += "<a href='/relay?ch=" + String(i + 1) + "&state=" + (isOn ? "0" : "1") + "' class='btn " + (isOn ? "btn-on" : "btn-off") + "'>";
    html += isOn ? "開啟 (ON)" : "關閉 (OFF)";
    html += "</a></div>";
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

  html += "</div></body></html>";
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

void handleRelayControl() {
  if (server.hasArg("ch") && server.hasArg("state")) {
    int ch = server.arg("ch").toInt() - 1;
    int state = server.arg("state").toInt();
    if (ch >= 0 && ch < 4) {
      setRelayState(ch, (state == 1) ? HIGH : LOW, "WEB_HTTP");
      server.sendHeader("Location", "/");
      server.send(303);
      return;
    }
  }
  server.send(400, "text/plain", "Invalid ch or state");
}

void handleStatusJson() {
  String json = "{";
  json += "\"chip_id\":\"" + chipId + "\",";
  json += "\"wifi_status\":\"" + String(WiFi.status() == WL_CONNECTED ? "CONNECTED" : "DISCONNECTED") + "\",";
  json += "\"local_ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"ap_ip\":\"" + WiFi.softAPIP().toString() + "\",";
  json += "\"mqtt_connected\":" + String(mqttClient.connected() ? "true" : "false") + ",";
  json += "\"relays\":[";
  for (int i = 0; i < 4; i++) {
    json += "{\"channel\":" + String(i + 1) + ",";
    json += "\"pin\":" + String(RELAY_PINS[i]) + ",";
    json += "\"state\":\"" + String(relayStates[i] == HIGH ? "ON" : "OFF") + "\"}";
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
    // STA 連線成功
    isApModeActive = false;
    Serial.println("[WIFI] Status: STA Connected");
    Serial.printf("[WIFI] Station IP: %s\n", WiFi.localIP().toString().c_str());
    Serial.printf("[WIFI] Gateway:    %s\n", WiFi.gatewayIP().toString().c_str());
    Serial.printf("[WIFI] RSSI:       %d dBm\n", WiFi.RSSI());
  } else {
    // STA 連線未成功 -> 開啟 AP 模式供使用者設定新的 SSID / Password
    Serial.println("[WIFI] Status: STA Connect Failed!");
    Serial.println("[WIFI] Switching to AP Mode for configuration...");
    connected_credential_index = -1;
    WiFi.mode(WIFI_AP_STA); // AP_STA 讓後台仍可嘗試連線，同時 AP 正常工作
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
      // 斷線且未開 AP 時，開啟 AP 供備援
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
// Home Assistant (MQTT Discovery)
// ===========================
void setupMqtt() {
  mqttClient.setServer(MQTT_BROKER_HOST, MQTT_BROKER_PORT);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setBufferSize(768);
  Serial.printf("[MQTT] Configured Broker: %s:%d (Client ID: %s)\n",
                MQTT_BROKER_HOST, MQTT_BROKER_PORT, mqttClientId.c_str());
}

void publishHaDiscovery() {
  // 自動探索設定 (Home Assistant MQTT Switch Discovery)
  for (int i = 0; i < 4; i++) {
    char configTopic[128];
    char payload[512];
    snprintf(configTopic, sizeof(configTopic), "homeassistant/switch/%s_relay%d/config", chipId.c_str(), i + 1);

    char stateTopic[64];
    char cmdTopic[64];
    snprintf(stateTopic, sizeof(stateTopic), "homeassistant/switch/%s/relay%d/state", chipId.c_str(), i + 1);
    snprintf(cmdTopic, sizeof(cmdTopic), "homeassistant/switch/%s/relay%d/set", chipId.c_str(), i + 1);

    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"ESP8266 Relay %d\","
             "\"unique_id\":\"%s_relay_%d\","
             "\"state_topic\":\"%s\","
             "\"command_topic\":\"%s\","
             "\"payload_on\":\"ON\","
             "\"payload_off\":\"OFF\","
             "\"device\":{"
               "\"identifiers\":[\"%s\"],"
               "\"name\":\"ESP8266 4-Relay Controller\","
               "\"model\":\"ESP8266 Relay\","
               "\"manufacturer\":\"DIY\""
             "}"
             "}",
             i + 1, chipId.c_str(), i + 1, stateTopic, cmdTopic, chipId.c_str());

    bool ok = mqttClient.publish(configTopic, payload, true);
    Serial.printf("[HA-Discovery] Relay %d discovery config published (%s)\n", i + 1, ok ? "OK" : "FAILED");

    // 發布當前初始狀態
    mqttClient.publish(stateTopic, relayStates[i] == HIGH ? "ON" : "OFF", true);
  }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  char message[32];
  unsigned int copyLen = (length < sizeof(message) - 1) ? length : (sizeof(message) - 1);
  memcpy(message, payload, copyLen);
  message[copyLen] = '\0';

  Serial.printf("[MQTT] Message received on [%s]: %s\n", topic, message);

  // 解析指令: homeassistant/switch/<chipId>/relay<1~4>/set
  String topStr = String(topic);
  for (int i = 0; i < 4; i++) {
    String targetCmd = "homeassistant/switch/" + chipId + "/relay" + String(i + 1) + "/set";
    if (topStr == targetCmd) {
      if (strcasecmp(message, "ON") == 0 || strcmp(message, "1") == 0) {
        setRelayState(i, HIGH, "MQTT_HA");
      } else if (strcasecmp(message, "OFF") == 0 || strcmp(message, "0") == 0) {
        setRelayState(i, LOW, "MQTT_HA");
      }
      break;
    }
  }
}

void reconnectMqtt() {
  if (WiFi.status() != WL_CONNECTED) return;

  unsigned long now = millis();
  if (now - lastMqttRetryMs < 10000) return; // 10秒重試一次
  lastMqttRetryMs = now;

  Serial.printf("[MQTT] Attempting connection to %s:%d as '%s'...\n",
                MQTT_BROKER_HOST, MQTT_BROKER_PORT, mqttClientId.c_str());

  bool connected = false;
  if (strlen(MQTT_USER) > 0) {
    connected = mqttClient.connect(mqttClientId.c_str(), MQTT_USER, MQTT_PASSWORD);
  } else {
    connected = mqttClient.connect(mqttClientId.c_str());
  }

  if (connected) {
    Serial.println("[MQTT] Connected successfully to MQTT Broker!");

    // 訂閱所有 Relay 控制 Topic
    for (int i = 0; i < 4; i++) {
      char cmdTopic[64];
      snprintf(cmdTopic, sizeof(cmdTopic), "homeassistant/switch/%s/relay%d/set", chipId.c_str(), i + 1);
      mqttClient.subscribe(cmdTopic);
      Serial.printf("[MQTT] Subscribed: %s\n", cmdTopic);
    }

    // 發布 Home Assistant 自動探索 (Discovery)
    publishHaDiscovery();
  } else {
    Serial.printf("[MQTT] Connect failed, rc=%d. Will retry in 10s.\n", mqttClient.state());
  }
}

// ===========================
// Serial 互動與 Debug 指令
// ===========================
void printSerialStatus() {
  Serial.println("\n---------- SYSTEM STATUS ----------");
  Serial.printf("WiFi Mode:   %s\n", (WiFi.getMode() == WIFI_STA) ? "STA" : (WiFi.getMode() == WIFI_AP) ? "AP" : "AP+STA");
  Serial.printf("WiFi Status: %s\n", (WiFi.status() == WL_CONNECTED) ? "CONNECTED" : "DISCONNECTED");
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("SSID:        %s\n", WiFi.SSID().c_str());
    Serial.printf("STA IP:      %s\n", WiFi.localIP().toString().c_str());
    Serial.printf("Signal RSSI: %d dBm\n", WiFi.RSSI());
  }
  if (isApModeActive) {
    Serial.printf("AP SSID:     %s\n", AP_SSID);
    Serial.printf("AP IP:       %s\n", WiFi.softAPIP().toString().c_str());
  }
  Serial.printf("MQTT Status: %s\n", mqttClient.connected() ? "CONNECTED" : "DISCONNECTED");
  Serial.println("GPIO Relays Status:");
  for (int i = 0; i < 4; i++) {
    Serial.printf("  - %-18s: %s (Pin %d)\n", RELAY_NAMES[i], (relayStates[i] == HIGH ? "HIGH" : "LOW"), RELAY_PINS[i]);
  }
  Serial.printf("Free Heap:   %u bytes\n", ESP.getFreeHeap());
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
          // 支援指令格式: RELAY 1 ON / RELAY 2 OFF
          int ch = serialBuffer.substring(5, 7).toInt() - 1;
          if (ch >= 0 && ch < 4) {
            if (serialBuffer.endsWith("ON") || serialBuffer.endsWith("1")) {
              setRelayState(ch, HIGH, "SERIAL_CMD");
            } else if (serialBuffer.endsWith("OFF") || serialBuffer.endsWith("0")) {
              setRelayState(ch, LOW, "SERIAL_CMD");
            }
          } else {
            Serial.println("Invalid relay number (1-4).");
          }
        } else if (serialBuffer == "HELP") {
          Serial.println("Commands:");
          Serial.println("  STATUS        - Print WiFi, IP, and Relay status");
          Serial.println("  IP            - Print current IP addresses");
          Serial.println("  RELAY <1-4> <ON/OFF> - Toggle relay state");
          Serial.println("  HELP          - Display this help message");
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
  Serial.begin(115200);
  delay(200);
  Serial.println("\n\n==========================================");
  Serial.println("   ESP8266 4-Relay Controller Booting...   ");
  Serial.println("==========================================");

  // 1. 初始化 GPIO (5, 4, 12, 13) 設為 OUTPUT，預設低電位
  Serial.println("[GPIO] Initializing relay pins (5, 4, 12, 13)...");
  for (int i = 0; i < 4; i++) {
    pinMode(RELAY_PINS[i], OUTPUT);
    digitalWrite(RELAY_PINS[i], LOW);
    relayStates[i] = LOW;
    Serial.printf("[GPIO] %s initialized to OUTPUT, Level: LOW\n", RELAY_NAMES[i]);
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
  // 1. 維護 STA 連線
  keepWiFiConnected();

  // 2. 處理 HTTP 請求
  server.handleClient();

  // 3. 維護 MQTT 連線與訊息收發 (供 Home Assistant 控制)
  if (WiFi.status() == WL_CONNECTED) {
    if (!mqttClient.connected()) {
      reconnectMqtt();
    } else {
      mqttClient.loop();
    }
  }

  // 4. 監聽 Serial 指令
  handleSerialInput();

  delay(1);
}
