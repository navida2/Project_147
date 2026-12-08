# Smart Bin

**CS147 Internet of Things, Fall 2026 · Group 7**
Navid Atashbar · Melih Erduran · Lucas Jimenez-Suselo

A connected trash can for a shared apartment. It senses how bad the bin smells and how full it is, warns the roommates locally (LEDs, buzzer, OLED), and sends readings over Wi-Fi to a cloud MQTT broker and a live dashboard. Roommates tap an RFID card when they take the trash out; the bin only counts the chore if the fill level actually drops. Node-RED tracks whose turn it is and emails that person when the bin is full or smells.

## Current status

| Feature | Status |
|---|---|
| MQ-135 gas sensor reading in volts | Working |
| Wi-Fi + MQTT over TLS to EMQX Cloud | Working |
| Node-RED dashboard (live gauge + history chart) | Working |
| Green / yellow / red odor LEDs, buzzer alarm, OLED status | Working |
| Auto-reconnect after Wi-Fi or broker drops | Working |
| Watchdog reboot if the firmware hangs; reset reason + drop counters logged | Working |
| Reliability report script for the 72-hour test (`tools/reliability_report.py`) | Working |
| VL53L0X fill-level sensor | Working |
| RFID card tap + verified chore log (fill before/after) | Working |
| Node-RED: whose turn, email when full/smelly, CSV storage, 24 h history | Working |

## How it works

```
MQ-135 gas (analog) ──┐
VL53L0X fill (I2C) ───┤
RC522 RFID (SPI) ─────┼──► ESP32 ──► LEDs, buzzer, OLED  (local alert, works offline)
Button 1 (mute) ──────┘      │
                             │ Wi-Fi, MQTT over TLS (port 8883, CA verified)
                             ▼
                   EMQX Cloud Serverless broker
                             │
                             ▼
                   Node-RED ──► Dashboard 2.0 (live + 24 h history, whose turn, chore log)
                       │  └───► Gmail: email the roommate whose turn it is
                       ▼
                   CSV logs (~/smartbin-data)
```

1. Every **1 second** the ESP32 averages 32 analog samples from the MQ-135 and converts them to volts.
2. During the first **60 seconds** it learns the bin's normal reading (the **baseline**). After that the baseline only drifts slowly, and only while the air is normal, so it follows temperature and humidity changes without "learning" a bad smell.
3. Each reading is compared with the baseline:

   | Reading vs. baseline | Level | Local output |
   |---|---|---|
   | below 1.15x | `OK` | green LED |
   | 1.15x to 1.30x | `HIGH` | yellow LED |
   | 1.30x and above | `ALERT` | red LED + beep (then every 5 s) |

   Button 1 mutes or unmutes the buzzer. Thresholds are `YELLOW_RATIO` and `RED_RATIO` at the top of `src/main.cpp`.
4. The VL53L0X under the lid measures the distance to the trash (median of 5 readings) and turns it into a fill percentage using `BIN_EMPTY_MM` and `BIN_FULL_MM`.
5. Every **10 seconds**, and immediately whenever the odor level changes or the bin becomes full, it publishes a JSON message to EMQX. Node-RED subscribes, updates the dashboard and appends to the CSV log.
6. **Chore check:** a roommate taps their card (green LED + short beep = known card, red + long beep = unknown). The bin remembers the fill level, then waits up to 10 minutes for the bin to read nearly empty for 5 seconds in a row. Only then does it send `confirmed: true`, so nobody can claim a chore they did not do.
7. **Reliability:** a 30-second watchdog reboots the board if the code ever hangs. On every MQTT connect the board sends why it last booted and how many times it lost Wi-Fi/MQTT, so every gap in the data can be explained.

## Hardware

- ESP32 DevKit V1 (course kit)
- MQ-135 gas sensor module (extra part)
- 2 equal resistors (for example 10 kΩ) as a voltage divider on the sensor output
- VL53L0X time-of-flight distance sensor breakout (extra part), mounted under the lid pointing down
- RC522 RFID reader + cards/tags (extra part)
- From the kit: red / yellow / green LEDs with 220 Ω resistors, push button, passive buzzer, 7-pin SPI OLED
- USB wall adapter (the board runs on wall power, about 270 mA; see the power budget)

### Wiring

Kit parts follow the course Fall 2026 pin map (Lab 1 handout). The OLED and RC522 share the SPI bus (SCK, MOSI) and each has its own chip-select pin.

| Part | Part pin | ESP32 pin |
|---|---|---|
| MQ-135 | VCC | **VIN** (5 V, the heater needs it) |
| MQ-135 | GND | GND |
| MQ-135 | AO | divider midpoint → **VP (GPIO 36)** |
| MQ-135 | DO | not connected |
| Red / yellow / green LED | via 220 Ω | D2 / D4 / D15 |
| Button 1 (mute) | other leg to GND | D32 |
| Button 2 (count chore anyway) | other leg to GND | D33 |
| Buzzer | other leg to GND | D27 |
| OLED | GND, VDD, SCK, SDA, RES, DC, CS | GND, 3V3, D18, D23, D17 (TX2), D16 (RX2), D5 |
| VL53L0X | VIN, GND, SDA, SCL | 3V3, GND, D21, D22 |
| RC522 | 3.3V, GND, SCK, MOSI, MISO, SDA (SS), RST | 3V3, GND, D18, D23, D19, D25, D26 |

**RC522 is 3.3 V only.** Do not connect it to VIN/5 V.

**Voltage divider:** MQ-135 AO → resistor → VP, and VP → second resistor → GND. The module can output up to 5 V, which would damage the ESP32, so the divider halves it. The code multiplies by `DIVIDER_RATIO = 2.0` to get the real sensor voltage back.

**Why VP?** Analog pins must be on ADC1 (GPIO 32 to 39) because ADC2 stops working while Wi-Fi is on. In our build D32/D33 are buttons, D34 is the potentiometer and D35 is the MPU-6050 INT, so VP (GPIO 36) is the free ADC1 pin.

## Software setup

### 1. Firmware (PlatformIO in VS Code)

1. Clone this repo and open the folder in VS Code with the PlatformIO extension.
2. Copy `include/secrets.h.example` to `include/secrets.h` and fill it in (see below). This file is in `.gitignore` and must never be committed.
3. Plug in the ESP32, click **Upload**, then open the **Serial Monitor** (115200 baud).

`platformio.ini` pulls in the libraries automatically: PubSubClient, Adafruit SSD1306, Adafruit GFX, Pololu VL53L0X, MFRC522.

### 2. `include/secrets.h`

Start from [`include/secrets.h.example`](include/secrets.h.example): Wi-Fi name/password, the EMQX hostname, the ESP32's MQTT username/password, and the EMQX CA certificate (the contents of `emqxsl-ca.crt`).

- The ESP32 only joins **2.4 GHz** networks and cannot log in to campus Wi-Fi. A phone hotspot works (on iPhone turn on **Maximize Compatibility**).
- `MQTT_HOST` is just the hostname: no `mqtts://`, no port.

### 3. EMQX Cloud broker

1. Create a free account at emqx.com and add an **EMQX Broker → Serverless** deployment (keep the spend limit at 0).
2. From the deployment **Overview** page, copy the address and download the **CA certificate**. Serverless only accepts TLS on port **8883**.
3. Under **Access Control → Authentication**, add two users: one for the ESP32 and one for Node-RED.
4. Under **Access Control → Authorization**, limit each user to its own topics, so a leaked password can't be used to fake readings for someone else's device or read other topics:

   | Username | Action | Topic | Permission |
   |---|---|---|---|
   | `esp32` | Publish | `smartbin/group7/#` | Allow |
   | Node-RED user | Subscribe | `smartbin/group7/#` | Allow |
   | (all) | All | `#` | Deny |

   Order matters: the Deny-all rule goes last.

### 4. Node-RED dashboard

1. Install Node.js (LTS), then: `npm install -g --unsafe-perm node-red`
2. Start it with `node-red` and open http://localhost:1880
3. ☰ → **Manage palette** → install `@flowfuse/node-red-dashboard`
4. ☰ → **Manage palette** → install `node-red-node-email` (needed before importing).
5. Delete the old dashboard flow tab and its unused config nodes (only one `ui-base` may exist), then ☰ → **Import** `node-red/smartbin-flow.json`.
6. Double-click the **EMQX Smart Bin** broker (config sidebar): set the server to your `MQTT_HOST`, and under Security enter the Node-RED username and password (exports never include passwords).
7. Double-click the **Send email (Gmail)** node: Gmail address + a Gmail *app password*.
8. Double-click the **Smart Bin** tab and fill `ROOMMATES`, e.g. `{"Navid":"a@uci.edu","Melih":"b@uci.edu","Lucas":"c@uci.edu"}`. Names must match `ALLOWED_TAGS` in `main.cpp`; order = turn order.
9. **Deploy**. Dashboard: http://localhost:1880/dashboard
10. **Password-protect the Node-RED editor** (otherwise anyone on the same network can open port 1880 and change the flow):
    - Run `node-red admin hash-pw`, type a password, and copy the hash it prints.
    - Open `<home folder>/.node-red/settings.js`, find the commented-out `//adminAuth: {` block, uncomment it, and paste your hash as the `password` (keep `username: "admin"`, `permissions: "*"`).
    - Restart Node-RED. The editor now asks for a login. The dashboard is read-only, so it stays open.

Updating an existing install: ☰ → **Import** the new `smartbin-flow.json` and choose **Replace** when it says the nodes already exist, then Deploy.

CSV logs go to `<home folder>/smartbin-data/` (`readings.csv`, `chores.csv`, `events.csv`). On every start the flow reloads the last 24 h onto the charts and rebuilds the chore log from them.

## Calibrating for your bin

All of these are at the top of `src/main.cpp`:

| Setting | How to set it |
|---|---|
| `BIN_EMPTY_MM` | Empty bin, lid closed: read `dist=` in the Serial Monitor. Use that number. |
| `BIN_FULL_MM` | Fill the bin to where you'd call it full, read `dist=` again. |
| `ALLOWED_TAGS` | Tap each card; copy the UID from `Card UID: .. .. .. ..  DENIED` into the list with the roommate's name. |
| `YELLOW_RATIO` / `RED_RATIO` | Watch the `ratio=` value with real trash over a day or two and pick values that separate "normal" from "needs to go out". |

## Running it

1. Turn on the Wi-Fi network or hotspot.
2. Power the ESP32 (any USB power). It connects on its own; the OLED shows `WiFi` and `MQTT` when connected.
3. Run `node-red` and keep that terminal open.
4. Open http://localhost:1880/dashboard

Quick test: after the 60-second warm-up, breathe on the sensor or hold hand sanitizer near it. The LEDs should go yellow then red, the buzzer should beep, and the gauge and chart should jump.

## MQTT messages

| Topic | Payload | Notes |
|---|---|---|
| `smartbin/group7/gas` | JSON, see below | every 10 s and on level change |
| `smartbin/group7/status` | `online` / `offline` | retained; `offline` is the MQTT last will, sent by the broker if the bin drops off |
| `smartbin/group7/rfid` | `{"uid":"BA F4 AC 4F","name":"Navid","allowed":true,"fill_pct":91,"uptime_s":900}` | every card tap |
| `smartbin/group7/chore` | `{"uid":"BA F4 AC 4F","name":"Navid","fill_before":91,"fill_after":3,"confirmed":true,"reason":"emptied","took_s":48,"uptime_s":948}` | after an allowed tap: `emptied` once the bin reads ≤20% for 5 s and dropped ≥30%; otherwise `not_full`, `no_reading` or `timeout` (10 min). Held until MQTT is connected |
| `smartbin/group7/info` | `{"event":"reconnect","reset":"power_on","wifi_drops":1,"mqtt_drops":1,"outage_s":312,"seq":4410,"uptime_s":44120,"rssi":-58,"heap":182000}` | on every MQTT connect. `boot` = first connect after a restart (`reset` says why: `power_on`, `brownout`, `task_watchdog`, `crash`...); `reconnect` = it was offline for `outage_s` seconds. Logged to `events.csv` |

```json
{"gas_v":0.512,"baseline_v":0.480,"level":"OK","dist_mm":215,"fill_pct":53,"seq":42,"uptime_s":420,"rssi":-55}
```

| Field | Meaning |
|---|---|
| `gas_v` | sensor voltage (V), corrected for the divider |
| `baseline_v` | learned normal reading (V) |
| `level` | `OK`, `HIGH` or `ALERT` |
| `dist_mm` / `fill_pct` | VL53L0X distance and fill level; `-1` = no reading |
| `seq` | message counter since boot; a jump means messages were missed |
| `uptime_s` | seconds since boot; a reset means the board rebooted |
| `rssi` | Wi-Fi signal strength (dBm) |

`seq` and `uptime_s` are there for the 72-hour reliability test, so every gap in the data can be explained.

## Reliability test (72 hours)

1. Put the bin where it will run (reliable outlet, Wi-Fi you control) and check that the OLED shows `WiFi` and `MQTT`.
2. Keep Node-RED running the whole time, on a laptop that won't sleep (Windows: Settings → Power → Sleep: Never). If Node-RED stops, readings are not saved, and that shows up as a gap.
3. Write down the start time. Don't touch it for 72 hours.
4. Afterwards, generate the report from the CSV logs:

   ```
   python tools/reliability_report.py --start 2026-11-14T18:00 --end 2026-11-17T18:00 --plot reliability.png > reliability.md
   ```

   It prints uptime, messages expected vs. received, reboots with their reset reason, and a table of every gap with its likely cause (board reboot, Wi-Fi/broker outage, or Node-RED not running). `--plot` needs `pip install matplotlib`.

## Measuring current draw

Use an inline USB power meter between the wall adapter and the ESP32's USB cable (wall adapter → meter → USB cable → ESP32).

| State | How to get there | Predicted (Progress Report) |
|---|---|---|
| Normal (Wi-Fi + MQTT connected, green LED) | wait after the 60 s warm-up | ~270 mA |
| Alert (red LED + buzzer) | hand sanitizer near the MQ-135 | ~290 mA |
| Average | reset the meter's mAh counter, run 1 hour, read mAh | ~270 mAh per hour |

Battery life estimate = 10,000 mAh × 0.8 ÷ average mA. At 270 mA that's about 30 hours, which is why the bin runs on wall power.

## Troubleshooting

| Symptom | Likely cause |
|---|---|
| `Wi-Fi failed` | 5 GHz network, wrong password, or hotspot screen closed (iPhone) |
| `failed, state=-2` | wrong `MQTT_HOST`, wrong or missing CA certificate, or using port 1883 |
| `failed, state=4` or `5` | wrong MQTT username or password |
| Gas reading barely changes | sensor not warmed up yet, VCC not on 5 V, or AO wire on the wrong pin |
| Gas reading follows the potentiometer | AO and the pot share a pin; AO belongs on VP |
| OLED blank | check the 7 OLED wires against the table above |
| Node-RED mqtt node not "connected" | Node-RED login missing, or TLS not checked |
| `VL53L0X not found` / fill shows `--` | check SDA=D21, SCL=D22, VIN on 3V3; lid open or nothing in range also gives `--` |
| `RC522 not found` | check SDA(SS)=D25, RST=D26, MISO=D19, and that it's on 3.3 V |
| Board keeps rebooting, `reset` = `brownout` | weak USB adapter or long/thin cable; use a 5 V 1 A+ adapter |
| `reset` = `task_watchdog` | the code froze for 30 s (usually a stuck network connect) and the watchdog restarted it |

## Security notes

- Wi-Fi and broker credentials live only in `include/secrets.h`, which is git-ignored. `include/secrets.h.example` has placeholders only.
- All MQTT traffic uses TLS, and the ESP32 verifies the broker with its CA certificate.
- EMQX rejects anonymous clients; the ESP32 and Node-RED each have their own login, and ACL rules limit each one to `smartbin/group7/#` (publish only for the ESP32, subscribe only for Node-RED).
- The device only publishes. It subscribes to nothing, so there is no remote command path to abuse.
- There is no over-the-air update path; firmware can only be changed over USB with physical access. So there are no unsigned remote updates to worry about.
- The Node-RED editor is password-protected (`adminAuth`); the dashboard is read-only.
- Chore claims can't be faked by just tapping a card: the bin only reports `confirmed: true` if the fill level actually drops afterwards.
- Known weak spot: anyone with physical access can read the Wi-Fi and MQTT passwords out of the ESP32's flash (flash encryption is not enabled).
