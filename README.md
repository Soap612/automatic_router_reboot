# ESP32 Automated Router Rebooter for Dialog ZLT S50

Automated hardware watchdog for the **Dialog ZLT S50** (and compatible 4G/LTE OpenWrt routers) running custom firmware with memory-intensive services like **Xray-core / V2Ray / Shadowsocks**.

---

## 📌 Features

- ⚡ **Normally Closed (NC) Failsafe Circuit:** Zero idle power consumption. If the ESP32 loses power or reboots, the router stays ON.
- 🎯 **Multi-Tier Ping Watchdog:** Checks external DNS (`1.1.1.1` and `8.8.8.8`) to detect Xray-core lockups, as well as the Gateway (`192.168.8.1`) to detect full OS freezes.
- 🌐 **PocketBase Integration:** Remotely trigger reboots via internet, log downtime events (with LittleFS offline queueing), and track public IP changes.
- 🔄 **OTA Updates:** Automatically polls and downloads new firmware binaries via HTTP manifest.
- 🖥️ **Built-in Web Dashboard:** Access `http://<esp32-ip>/` from any browser on your LAN to view uptime, total reboot counts, latency, and toggle the automatic watchdog on/off.
- 💡 **Visual Status LED:** Onboard LED shows status (Connecting, Normal heartbeat, Warning, Rebooting, Cooldown).

---

## 🛠️ Hardware & Bill of Materials

| Item | Specification | Description |
| :--- | :--- | :--- |
| **Microcontroller** | ESP32 DevKit V1 (30 or 38 pin) | Handles Wi-Fi, ping logic, and web server |
| **Relay Module** | HW-307 / JQC-3F-05VDC-C (5V) | 1-Channel 5V Relay (10A 30VDC rated) |
| **Power Source** | 5V USB Cable / Charger | Powers the ESP32 |
| **DC Cable / Adapter** | 5.5mm x 2.1mm DC Cable | Connects between router 12V adapter and router |
| **Jumper Wires** | Female-to-Female | Connects ESP32 to Relay Module |

---

## 🔌 Wiring Diagram

### 1. ESP32 to Relay Module

```
  ESP32 DevKit                     HW-307 Relay Module
+--------------------+            +---------------------+
| VIN (5V from USB)  | ---------> | VCC (5V)            |
| GND                | ---------> | GND                 |
| GPIO 18 (G18 / D18)| ---------> | IN (Signal)         |
+--------------------+            +---------------------+
```

### 2. Relay Module to Router 12V Power Cable

> [!IMPORTANT]
> Cut **only the Positive (+)** wire of the 12V DC power line. Keep the **Negative (- / Ground)** wire completely intact.

```
       12V DC Adapter (+ Positive Wire)
                      │
                      ▼
               +─────────────+
               │     COM     │
               │ (Common)    │
               │             │
               │  [ RELAY ]  │
               │             │
               │     NC      │
               │ (Norm. Cl.) │
               +─────────────+
                      │
                      ▼
       Dialog ZLT S50 DC Barrel Jack (Center +)
```

*(Optional Clean Setup: Use a 5.5x2.1mm male-to-female DC extension pigtail cable instead of cutting the original power adapter cable).*

---

## ⚙️ Configuration (`src/config.h`)

Open `src/config.h` (create it from `src/config.h.example` first) and configure your settings:

```cpp
// 1. Firmware & OTA:
#define FIRMWARE_VERSION       "1.0.0"
#define OTA_FIRMWARE_URL       "https://yourserver.com/firmware/manifest.json"

// 2. Wi-Fi details:
#define WIFI_SSID       "YOUR_ROUTER_SSID"
#define WIFI_PASSWORD   "YOUR_WIFI_PASSWORD"

// 3. PocketBase Config for remote reboot & logging:
#define PB_URL          "https://db.mintoweb.com"
#define PB_EMAIL        "admin@example.com"
#define PB_PASSWORD     "YOUR_PASSWORD"

// 4. Watchdog & Timing Parameters:
#define CHECK_INTERVAL_MS          20000UL   // Ping every 20 seconds
#define MAX_CONSECUTIVE_FAILS      4         // 4 fails = 80s dead window
#define POWER_CUT_DURATION_MS      6000UL    // 6 seconds power cut
```

---

## 🚀 Flashing Instructions

### Method 1: Using VS Code + PlatformIO (Recommended)
1. Open this `router_reboot` folder in VS Code with the **PlatformIO IDE** extension installed.
2. Connect your ESP32 via USB.
3. Click the **PlatformIO: Upload** button (or run `pio run --target upload` in the terminal).
4. Open the Serial Monitor at **115200 baud**.

### Method 2: Using Arduino IDE
1. Open Arduino IDE and install ESP32 Board package (`esp32` by Espressif).
2. Go to **Sketch $\rightarrow$ Include Library $\rightarrow$ Manage Libraries...** and install:
   - **ESP32Ping** by Marian Craciunescu.
3. Create a sketch folder `router_reboot` and place `main.cpp` (rename to `router_reboot.ino`) and `config.h` inside.
4. Select Board: **ESP32 Dev Module**.
5. Click **Upload**.

---

## 📊 Web Dashboard

Once connected to your Wi-Fi, the ESP32 prints its IP address to the Serial Monitor (e.g. `192.168.8.150`).

Open `http://192.168.8.150` in any browser:
- **System Status:** Online / Monitoring / Power Cut / Cooldown
- **ESP32 Uptime:** Real-time uptime display
- **Total Reboots:** Count of automated and manual power cycles
- **WAN Ping Latency:** Real-time ping latency in ms
- **Force Power Cycle Now:** Manual override button with confirmation

---

## 🧪 Testing & Verification

1. **Bench Test (Multimeter / LED):**
   - Connect the ESP32 and Relay to USB without connecting the router.
   - Using a multimeter in continuity mode across `COM` and `NC`:
     - Default state: **BEEP (Connected)**.
     - Click **"Force Power Cycle Now"** in the web UI: Relay clicks ON, continuity breaks for 6 seconds, then clicks back OFF (reconnecting `NC`).
2. **Live Test with Router:**
   - Plug the router into the relay circuit.
   - Verify the router boots normally.
   - Check Serial Monitor logs for successful ping confirmations to `1.1.1.1`.
