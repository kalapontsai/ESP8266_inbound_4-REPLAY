# ESP8266 4-Relay 與 Home Assistant 連接說明

本專案支援將 ESP8266 4路繼電器接入 **Home Assistant**，支援以下兩種整合方式：

---

## 方法一：MQTT 自動探索 (MQTT Discovery - 推薦)

程式碼已內建 **Home Assistant MQTT Discovery** 協議標準。只要 ESP8266 連上 Home Assistant 使用的 MQTT Broker，Home Assistant 會**自動發現**並建立 4 個開關實體（`switch.esp8266_relay_1` ~ `4`），無需手動編寫任何 YAML！

### 設定步驟：
1. 開啟 `ESP8266_RELAY_WiFi.ino`，找到以下 MQTT 參數段落：
   ```cpp
   #ifndef MQTT_BROKER_HOST
   #define MQTT_BROKER_HOST "192.168.1.100"  // 請修改為您的 Home Assistant 或 Mosquitto Broker IP
   #define MQTT_BROKER_PORT 1883
   #define MQTT_USER ""                       // 若 MQTT Broker 需要帳號請填寫
   #define MQTT_PASSWORD ""                   // 若 MQTT Broker 需要密碼請填寫
   #endif
   ```
2. 上傳程式至 ESP8266。
3. ESP8266 連上 WiFi 及 MQTT Broker 後，前往 Home Assistant 的 **設定 (Settings) -> 裝置與服務 (Devices & Services) -> MQTT**。
4. 你會看到自動出現裝置：`ESP8266 4-Relay Controller`，底下包含 4 個開關實體。

---

## 方法二：Home Assistant 原生 RESTful Switch (免 MQTT)

若 Home Assistant 尚未建置 MQTT Broker，可直接透過 ESP8266 的 Web API 進行控制。

在 Home Assistant 的 `configuration.yaml` 加入：

```yaml
switch:
  - platform: command_line # 或 rest
    switches:
      esp8266_relay_1:
        friendly_name: "繼電器 1 (GPIO 5)"
        command_on: "curl -X GET 'http://<ESP8266_IP>/relay?ch=1&state=1'"
        command_off: "curl -X GET 'http://<ESP8266_IP>/relay?ch=1&state=0'"
      esp8266_relay_2:
        friendly_name: "繼電器 2 (GPIO 4)"
        command_on: "curl -X GET 'http://<ESP8266_IP>/relay?ch=2&state=1'"
        command_off: "curl -X GET 'http://<ESP8266_IP>/relay?ch=2&state=0'"
      esp8266_relay_3:
        friendly_name: "繼電器 3 (GPIO 12)"
        command_on: "curl -X GET 'http://<ESP8266_IP>/relay?ch=3&state=1'"
        command_off: "curl -X GET 'http://<ESP8266_IP>/relay?ch=3&state=0'"
      esp8266_relay_4:
        friendly_name: "繼電器 4 (GPIO 13)"
        command_on: "curl -X GET 'http://<ESP8266_IP>/relay?ch=4&state=1'"
        command_off: "curl -X GET 'http://<ESP8266_IP>/relay?ch=4&state=0'"
```

---

## 方法三：若您打算使用 ESPHome 官方韌體 (YAML)

如果您希望完全使用 **ESPHome Dashboard** 進行 OTA 與一鍵整合，本目錄亦提供對應的 ESPHome 配置檔範例 `esphome_relay4.yaml`：

```yaml
esphome:
  name: esp8266-4relay
  friendly_name: ESP8266 4-Relay

esp8266:
  board: esp12e

wifi:
  ssid: !secret wifi_ssid
  password: !secret wifi_password
  ap:
    ssid: "ESP8266-Relay-Fallback"
    password: "fallbackpassword"

captive_portal:

api:
ota:
  platform: esphome

switch:
  - platform: gpio
    pin: GPIO5
    name: "Relay 1"
    id: relay_1
    restore_mode: ALWAYS_OFF

  - platform: gpio
    pin: GPIO4
    name: "Relay 2"
    id: relay_2
    restore_mode: ALWAYS_OFF

  - platform: gpio
    pin: GPIO12
    name: "Relay 3"
    id: relay_3
    restore_mode: ALWAYS_OFF

  - platform: gpio
    pin: GPIO13
    name: "Relay 4"
    id: relay_4
    restore_mode: ALWAYS_OFF
```
