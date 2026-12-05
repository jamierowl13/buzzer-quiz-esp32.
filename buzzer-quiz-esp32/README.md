# ESP32-S3 Buzzer Quiz Game

A four-player buzzer quiz game for the ESP32-S3 with a live web scoreboard. Players buzz in on Red, Yellow, Blue or Green buttons; the host marks each answer correct (+1, all buzzers reopen) or wrong (−1, that player is locked out). Any phone, tablet or TV on the same Wi-Fi can show the scoreboard, and the host can run the game from the web page too.

The game comes in two versions: **wired** (buttons and LEDs wired to the box) and **wireless** (each player has a battery-powered pod that talks to the box by radio). See [Wireless version](#wireless-version).

Live demo of the web page (simulated, no hardware needed): https://claude.ai/artifact/56aD6ate3GgspzZPnUsHhi

New to the game? Read the [instruction manual](docs/Buzz_Quiz_Game_Instruction_Manual.pdf).

## Repository layout

| Path | What it is |
| --- | --- |
| `buzzer_game_esp32_web/buzzer_game_esp32_web.ino` | Wired version: the ESP32-S3 sketch (web page embedded inside) |
| `buzzer_wireless_hub/buzzer_wireless_hub.ino` | Wireless version: the ESP32-S3 main box |
| `buzzer_pod_c3/buzzer_pod_c3.ino` | Wireless version: the player pod (ESP32-C3), same sketch on all four pods |
| `web/index.html` | The web page on its own, for editing |
| `web/demo.html` | Demo copy that always runs the built-in simulator |
| `original/buzzer_game_lcdV2_Ver0.ino` | Original Arduino Uno/Nano sketch (v0) |
| `docs/ESP32-S3_Buzzer_Quiz_Wiring.docx` | Printable wiring guide: every connection on the ESP32-S3 terminal adapter |
| `docs/system_overview.png` | Wireless version: how the pods, main box and power fit together |
| `docs/pod_schematic_18650.png` | Wireless version: schematic of one player pod (18650 cell) |
| `docs/Buzz_Quiz_Game_Instruction_Manual.pdf` (and `.docx`) | How to set up and play the game: rounds, scoring, host controls, troubleshooting |

If you edit `web/index.html`, paste it between `R"rawliteral(` and `)rawliteral"` in the sketch. The wireless main box embeds the same page plus a small addition that shows **No signal** on a player's pad when their pod is out of contact.

## Version history

| Version | Changes |
| --- | --- |
| v5 – Wireless pods | New wireless version: four ESP32-C3 player pods (18650 cell, arcade button with LED) talk to the ESP32-S3 main box over ESP-NOW. First buzz to arrive wins; pods resend until the box confirms; the box broadcasts the LED state several times a second; pods find the box's Wi-Fi channel automatically; two jumpers set each pod's colour. Web page shows **No signal** for a pod that stops answering; `/state` returns `online`. No 0.4 s lock-out after a ruling (pods only buzz when the button goes down). The wired sketch is unchanged. |
| v4 – Buzzer sound per player | Each player's buzzer sound can be picked from files 1–30 on the web page (host bar → ✎ Players), with a ▶ button that plays it on the DY player first. Saved in ESP32 flash with the names. New `/players` and `/play` endpoints; `/state` returns `sounds` and `maxSound`. |
| v3 – ESP32-S3 | Pins remapped for the ESP32-S3 (the old pins 26/32 are wired to the S3's flash chip and caused a watchdog reset loop; 22/23/25 don't exist on the S3). LCD I2C moved to SDA 8 / SCL 9. LCD top row now shows two-letter labels `Rd Yw Bl Gr`. Numbered startup checkpoints in the Serial Monitor and an LCD presence check, so a startup hang shows which step failed. Tested on real hardware. |
| v2 – Player names | Custom name per colour button (up to 16 characters), set from the web page, saved in ESP32 flash and shared with every viewer. Web page shows the name large and the colour small. LCD unchanged. `playerNames` renamed to `colourNames`; new `/names` endpoint; `/state` returns names. |
| v1 – ESP32 port + web scoreboard | Ported to ESP32: SoftwareSerial → hardware Serial2, pins remapped, non-blocking game loop. Wi-Fi (own access point or home network), mDNS, web scoreboard with four large colour buttons and host controls. LCD shows R/Y/B/G and the scoreboard address at startup. |
| v0 – Original | Arduino Uno/Nano, 4 buttons + LEDs, host Correct/Wrong buttons, DY audio player, I2C LCD. |

## Wiring (ESP32-S3)

Made for the 44-pin ESP32-S3 DevKitC-1 (N8R2 / N16R8). All the pins used are on one side of the board. For a printable version with the full terminal-strip layout, see [`docs/ESP32-S3_Buzzer_Quiz_Wiring.docx`](docs/ESP32-S3_Buzzer_Quiz_Wiring.docx).

Buttons go between the GPIO and GND (internal pull-ups). LEDs need a ~220 Ω resistor to GND.

| Function | GPIO |
| --- | --- |
| Red button (Player 1) | 4 |
| Yellow button (Player 2) | 5 |
| Blue button (Player 3) | 6 |
| Green button (Player 4) | 7 |
| Red / Yellow / Blue / Green LED | 10 / 11 / 12 / 15 |
| Host Correct / Wrong button | 13 / 14 |
| LCD SDA / SCL | 8 / 9 |
| DY player TX → ESP32 RX2 | 16 |
| DY player RX ← ESP32 TX2 | 17 |

ESP32-S3 pins to avoid: **26–32** (wired to the flash chip; using them crashes the board), 33–37 (PSRAM on many boards), 19/20 (USB), 0/3/45/46 (boot strapping pins), 38/48 (onboard RGB LED on many boards) and 43/44 (TX/RX of the main serial port). GPIO 22–25 don't exist on the S3.

## Wireless version

![Wireless system overview](docs/system_overview.png)

Each player gets a **pod**: a Seeed XIAO ESP32-C3, a 100 mm arcade button with a 5 V LED, an MT3608 boost converter for the LED, an AO3400 MOSFET and one protected 18650 cell. The main box is the same ESP32-S3 with the LCD, DY player and host buttons; the player buttons and LEDs move into the pods. ESP-NOW is built into every ESP32, so no extra radio modules are needed.

![Player pod schematic](docs/pod_schematic_18650.png)

### Pod wiring (XIAO ESP32-C3)

| Function | XIAO pin | GPIO |
| --- | --- | --- |
| Arcade button (other side to GND) | D2 | 4 |
| LED MOSFET gate (via 220 Ω; 10 kΩ gate to GND) | D3 | 5 |
| Player-ID jumper JP1 (to GND when fitted) | D4 | 6 |
| Player-ID jumper JP2 (to GND when fitted) | D5 | 7 |
| 18650 cell, through the on/off switch | BAT+ / BAT− pads on the back | – |

| Jumpers fitted | Pod is |
| --- | --- |
| none | Red (Player 1) |
| JP1 | Yellow (Player 2) |
| JP2 | Blue (Player 3) |
| JP1 + JP2 | Green (Player 4) |

### Setting it up

1. Upload `buzzer_wireless_hub/buzzer_wireless_hub.ino` to the ESP32-S3 (same board settings as below).
2. Upload `buzzer_pod_c3/buzzer_pod_c3.ino` to each pod. Board: **XIAO_ESP32C3** (or **ESP32C3 Dev Module** for an ESP32-C3 Super Mini). Set **Tools > USB CDC On Boot: Enabled** for either board, or the pod prints nothing in the Serial Monitor. On a XIAO, fit the antenna.
3. Fit the jumpers. At power-up each pod flashes its LED once per player number (1 = Red … 4 = Green) so you can check them.
4. Switch on the main box, then the pods. A pod blinks slowly while it searches; once its LED is steady it has found the box. The web page shows **No signal** on any pod that isn't connected, and the Serial Monitor prints `Red pod connected` and so on.

The pods find the box on any Wi-Fi channel, including when the box joins your home Wi-Fi. The box's own network uses channel `AP_CHANNEL` (1 by default). If two pods have the same jumpers, the box warns about it in the Serial Monitor. The pods run at reduced radio power (`lowTxPower = true`), because many ESP32-C3 boards can receive at full power but their transmissions fail.

**Troubleshooting a pod.** The pod prints a status line every 2 s, for example `[Red] connected, channel 1, heard box 52 times, sent 9 ok / 0 failed`. While any pod is missing, the box prints `Radio: channel 1, pod messages received 0, ... online: Red=no ...` every 5 s.
- **Pod LED lit steadily (all lights on at the start of a game) but the box never shows the pod connected:** the pod hears the box, but the box doesn't hear the pod. Keep `lowTxPower = true`, fit the XIAO's antenna, and check that the pod and the box run the same version of the sketches.
- **Pod LED blinking once a second:** the pod can't hear the box. Make sure the box is switched on and showed `ESP-NOW ready` in its Serial Monitor.

## Setup

1. Arduino IDE: install the Espressif **esp32** board package.
2. Libraries: [DYPlayer](https://github.com/SnijderC/dyplayer) and **LiquidCrystal I2C** by Frank de Brabander. WiFi, WebServer, ESPmDNS and Preferences come with the ESP32 package.
3. Tools menu settings:

   | Setting | Value |
   | --- | --- |
   | Board | ESP32S3 Dev Module |
   | USB CDC On Boot | Enabled |
   | Flash Size | 16MB (N16R8) or 8MB (N8R2) |
   | PSRAM | OPI PSRAM (N16R8) or QSPI PSRAM (N8R2) |

4. Open `buzzer_game_esp32_web/buzzer_game_esp32_web.ino` and upload. The Serial Monitor (115200) prints numbered startup checkpoints; if the board ever resets in a loop, the last one shows which step stopped.

| Wi-Fi mode | Setting | Open the scoreboard |
| --- | --- | --- |
| Own network (default) | `USE_HOME_WIFI = false` | Join **Buzzer-Game** (password `letsplay123`), open http://192.168.4.1 |
| Home Wi-Fi | `USE_HOME_WIFI = true` + `HOME_SSID` / `HOME_PASS` | http://buzzer.local or the IP on the LCD |

Home Wi-Fi falls back to the ESP32's own network if it can't connect within 15 seconds.

## Sound files

The DY player plays files by number. Name them `00001.mp3`, `00002.mp3` … `00030.mp3` in the root of the SD card or flash.

| File | Used for |
| --- | --- |
| 1 | Intro (at power-up) |
| 2 | Wrong answer |
| 3 | Correct answer |
| 4 | Default buzzer sound |
| 1–30 | Any of these can be picked as a player's buzzer sound on the web page |

To offer more or fewer files, change `maxSoundFile` in the sketch.

## Web API

| Endpoint | Method | Does |
| --- | --- | --- |
| `/` | GET | Scoreboard page |
| `/state` | GET | JSON: `scores`, `active`, `buzzed` (−1 if nobody), `names`, `sounds`, `maxSound` |
| `/correct` | POST | +1 to the buzzed player, reopen all buzzers |
| `/wrong` | POST | −1 to the buzzed player, lock them out |
| `/reopen` | POST | Reopen all buzzers |
| `/resetscores` | POST | Scores to 0, reopen buzzers (names kept) |
| `/players` | POST | Form fields `n0`–`n3` (names) and `s0`–`s3` (sound file numbers); saved to flash |
| `/names` | POST | Older name for `/players`, still works |
| `/play` | POST | Form field `f`: plays that sound file on the DY player (to try a sound) |

## Status

The wireless version (v5) has not yet been run on real hardware. Both wireless sketches compile cleanly against stand-ins for the Arduino libraries, and a simulation running the real code of the box and four pods over a radio link losing 40% of its packets passed every check: first buzz wins, presses confirmed exactly once, lights and lock-outs correct, pods reconnect after a restart.

The wired version is working on a real ESP32-S3 DevKitC-1 with buttons, LEDs, LCD and DY audio player. The v4 per-player sound picker has been tested in a browser but not yet compiled or run on the ESP32.

`buzzer-quiz-esp32.zip` in the repository root is an older download of the v2 (classic ESP32) files.
