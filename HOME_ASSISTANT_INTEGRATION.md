# ESP8266 4-Relay x Home Assistant 整合說明（Button 寸動 / 鐵捲門互斥保護）

## 0. 一句話結論

**脈衝（1 秒寸動）與互斥鎖定（10 秒）全部由 ESP 韌體內建。**
Home Assistant 端**不需要**任何 button 實體、automation 或 script；
只要 MQTT Broker 連得上，HA 會透過 MQTT Discovery 自動出現 4 個 Button 實體。

> 舊版做法（HA 按鈕 -> automation -> publish ON -> delay 1s -> publish OFF）已全部移除，不要再重建那些腳本。

---

## 1. 韌體端已內建的功能

| 功能 | 實作位置 | 行為 |
|---|---|---|
| 寸動脈衝 | `triggerRelayButton()` / `updateRelays()` | 觸發後 GPIO 輸出 `LOW`（吸磁）**1000 ms**，到期自動回 `HIGH`（未吸磁） |
| 待機安全 | `DEFAULT_RELAY_LEVEL = HIGH` | 開機/重連一律 `HIGH`，繼電器不吸磁、遙控器按鍵放開 |
| 鐵捲門互斥 | `INTERLOCK_LOCK_MS = 10000` | GPIO 5（上升）與 GPIO 12（下降）互斥；一方觸發後另一方鎖定 10 秒，韌體端直接拒絕並回報原因 |
| 重複觸發防呆 | `relayPulsing[]` | 同一路脈衝尚未結束時忽略新觸發 |
| 硬體二次確認 | `getInterlockPartner()` | 對側仍吸磁時中止本次觸發 |
| MQTT Discovery | `publishHaDiscovery()` | 自動建立 4 個 `button` 實體，用 `availability` 即時反映鎖定狀態 |
| 舊版清理 | `publishHaDiscovery()` | 開機清掉舊 `homeassistant/switch/DE9950_relayN/config` discovery，避免殘留開關實體 |
| MQTT 設定 | 網頁主頁 | 可修改 Broker 位址、連接埠、帳號與密碼；設定儲存於 EEPROM，密碼留空會保留原設定，亦可勾選清除 |

GPIO 對應：

| 通道 | GPIO | 角色 | HA 按鈕名稱 |
|---|---|---|---|
| 1 | 5 | 捲門上升（開啟） | 捲門上升 (GPIO 5) |
| 2 | 4 | 一般 | 停止 |
| 3 | 12 | 捲門下降（關閉） | 捲門下降 (GPIO 12) |
| 4 | 13 | 一般 | ESP8266 Relay 4 (GPIO 13) |

---

## 2. MQTT 主題對照（chipId = DE9950）

| 用途 | 主題 | Payload |
|---|---|---|
| Button 探索 | `homeassistant/button/DE9950_relayN/config` | JSON（retain） |
| 按鈕指令 | `homeassistant/button/DE9950/relayN/press` | `PRESS` |
| 繼電器狀態 | `homeassistant/button/DE9950/relayN/state` | `ACTIVE`（吸磁）/ `IDLE`（未吸磁） |
| 單路可用性 | `homeassistant/button/DE9950/relayN/availability` | `online` / `offline`（鎖定時 offline） |
| 裝置在線（LWT） | `homeassistant/button/DE9950/status` | `online` / `offline` |

按鈕指令除 `PRESS` 外，也接受 `ON` / `TRIGGER` / `1`（大小寫不敏感）。

---

## 3. Home Assistant 端需要做的事

### 不需要
- 不需要按鈕實體（MQTT Discovery 會自動建立）
- 不需要 automation / script（脈衝與互斥都在韌體）

### 建議（選用）：4 個唯讀 sensor 顯示各路繼電器電位

放在 `/config/configuration.yaml`：

```yaml
mqtt:
  - sensor:
      - name: "鐵捲門 1 繼電器電位"
        unique_id: garage_relay_state_1
        state_topic: "homeassistant/button/DE9950/relay1/state"
        value_template: "{{ '激磁 LOW (壓住)' if value == 'ACTIVE' else '未吸磁 HIGH (放開)' }}"
        qos: 0
        device:
          identifiers: ["DE9950"]
      # relay2 / relay3 / relay4 同理
```

> MQTT **sensor 不接受 `retain` 選項**，寫了會讓整個 sensor 不建立。
> 寫入 HA 主機時務必用 base64 傳檔（ssh 直接寫會吃掉單引號，導致 template 語法錯誤）。

---

## 4. 燒錄與啟用步驟

1. 用 Arduino IDE 開啟 `ESP8266_RELAY_WiFi.ino`，開發板選 **ESP8266 Generic ESP8266 module**（依實際模組調整 Flash Size）。
2. 確認 `wifi_credentials.h` 內含正確 SSID / 密碼（已列入 `.gitignore`，範例見 `wifi_credentials.h.example`）。
3. 確認 `.ino` 的 MQTT 參數區塊指向你的 Broker：
   ```cpp
   #ifndef MQTT_BROKER_HOST
   #define MQTT_BROKER_HOST "192.168.99.111"   // 你的 MQTT Broker IP
   #define MQTT_BROKER_PORT 1883
   #define MQTT_USER     "your_user"
   #define MQTT_PASSWORD "your_password"
   #endif
   ```
4. 用 USB 序列埠燒錄（本韌體**未**內建 ArduinoOTA，必須走 USB 燒錄）。
5. 開機後 Serial 應看到 `[HA-Discovery] Relay N button discovery published (OK)`。
6. HA 端確認：設定 -> 裝置與服務 -> MQTT，出現裝置 **ESP8266 4-Relay Controller** 底下 4 個 Button 實體。

### 燒錄後的舊實體清理
新韌體開機會把舊 `homeassistant/switch/DE9950_relayN/config` 以空 payload retain 發出，HA 收到後自動刪除那些舊 switch 實體。
**在燒錄新韌體之前，請勿手動從 entity registry 刪除那些 switch 實體**——
舊韌體下次連線會重新 discovery 並建立成「可用」的開關；對點動式繼電器而言那等於能讓繼電器持續吸磁。維持停用（disabled）才安全。

---

## 5. 沒有 MQTT Broker 時：REST API

```bash
curl "http://<ESP8266_IP>/relay?ch=1&ajax=1"   # 觸發 GPIO 5 上升脈衝
curl "http://<ESP8266_IP>/relay?ch=3&ajax=1"   # 觸發 GPIO 12 下降脈衝
curl "http://<ESP8266_IP>/status"              # JSON：各路 level / state / pulse_remaining_ms
```

互斥鎖定期間呼叫會回 HTTP `423 Locked`。

---

## 6. 疑難排解

| 現象 | 原因 / 處理 |
|---|---|
| HA 沒出現 Button 實體 | Broker 位址或帳密錯誤；確認 Serial 有印 `[MQTT] Connected successfully` |
| 按下去沒反應 | 對側互斥鎖定中（鎖定中的按鈕顯示 unavailable）；等 10 秒 |
| 繼電器一直吸磁 | 新韌體不會發生（脈衝到期自動回 HIGH）；若發生代表燒的是舊韌體 |
| 開機後繼電器自己吸磁 | 新韌體開機一律 HIGH；出現此況代表燒的是舊韌體 |
| 確認韌體版本 | Serial 輸入 `STATUS`，會印出 pulse / interlock 參數與 4 路電位 |
