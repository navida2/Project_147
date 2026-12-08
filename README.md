# Smart Bin

CS147 IoT, Fall 2026, Group 7: Navid Atashbar, Melih Erduran, Lucas Jimenez-Suselo

We created a solution to roommates unevenly taking out the trash more than other roomates. We created a smart bin that senses smell with an MQ-135 sensor and fill level of the trashcan with the VL53l0X sensor. Locally on the breadboard we have LEDs to detect the smell and when trash should be taken out, buzzers, and an OLED for an interface for users. We also have an RFID scanner to make sure the right person logs they took out the trash. The data goes through EMQX and then Node-Red to be displayed on the dashboard.
```
MQ-135, VL53L0X, RC522 ──► ESP32 ──► LEDs / buzzer / OLED
                             │ Wi-Fi, MQTT over TLS (8883)
                             ▼
                        EMQX Cloud ──► Node-RED ──► dashboard, email, CSV logs
```

## How it works

- Gas reading is compared with a learned baseline (created once the ESP is plugged in) and 15% above the baseline a warning is issued through the yellow LED lighting up and above 30% the baseline it is turned red and the buzzer goes off
- The fill percentage comes from the distance sensor
- Published every 10 s and when something changes
- Once trash is emptied  user scans their rfid tag and it measures the fill level to see if the trash was actually changed. Button does override this and manually approves it
- Watchdog if code freezes for 30s the ESP32 reboots itself (meant for 72 hour test)

## Hardware

ESP32, MQ-135, VL53L0X, RC522 + cards, two 10 kΩ resistors, and from the kit: red/yellow/green LEDs, 2 buttons, a  buzzer and OLED. We power it with a USB wall adapter.

| Part | Pins | ESP32 |
|---|---|---|
| MQ-135 | VCC, GND, AO | VIN (5 V), GND, divider → VP (GPIO 36) |
| LEDs red / yellow / green | through 220 Ω | D2 / D4 / D15 |
| Button 1 (mute), Button 2 (count chore) | other leg to GND | D32, D33 |
| Buzzer | other leg to GND | D27 |
| OLED | GND, VDD, SCK, SDA, RES, DC, CS | GND, 3V3, D18, D23, D17, D16, D5 |
| VL53L0X | VIN, GND, SDA, SCL | 3V3, GND, D21, D22 |
| RC522 | 3.3V, GND, SCK, MOSI, MISO, SDA, RST | 3V3, GND, D18, D23, D19, D25, D26 |

## Setup

**Firmware**
1. Open the folder in VS Code with PlatformIO
2. Copy `include/secrets.h.example` to `include/secrets.h` and fill out the data along with the certificate
3. Upload and open the Serial Monitor


**EMQX**
1. Add two users one for node-red and one for esp32 REMEMBER the USERNAME AND Passwords
2. Under Authorization for esp32 put it can publish to `smartbin/group7/#`, the Node-RED user can subscribe to `smartbin/group7/#`

**Node-RED**
1. Install and run node red
2. Install `@flowfuse/node-red-dashboard` and `node-red-node-email` 
3. Import `node-red/smartbin-flow.json`. from the repo
4. In the broker node, set the server and the Node-RED login. In the email node, set a Gmail address and app password. 
5. open http://localhost:1880/dashboard

**Data**
- fullness is caclulated through `BIN_EMPTY_MM` / `BIN_FULL_MM`
- `ALLOWED_TAGS` hard coded in main.cpp
