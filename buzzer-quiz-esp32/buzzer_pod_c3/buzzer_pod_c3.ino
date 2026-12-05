/*
  Buzzer quiz game – wireless player pod (ESP32-C3)
  --------------------------------------------------
  One pod per player. Each pod has a big arcade button and the button's LED,
  runs from a single 18650 cell, and talks to the main box (ESP32-S3 running
  buzzer_wireless_hub.ino) over ESP-NOW. No Wi-Fi network or pairing needed.

  All four pods run this same sketch. The two player-ID jumpers decide the colour:
      no jumpers   = Red    (Player 1)
      JP1 only     = Yellow (Player 2)
      JP2 only     = Blue   (Player 3)
      JP1 + JP2    = Green  (Player 4)

  What the pod does
    * Button pressed  -> sends "buzz" to the main box, repeating until the box confirms it.
    * Main box says   -> turns the button LED on or off (same rules as the wired version).
    * Every second    -> sends "I'm here" so the web page can show the pod is connected.
    * Lost the box    -> slow blink of the LED while it searches all Wi-Fi channels for the box.

  Board: Seeed XIAO ESP32C3 (also works on an ESP32-C3 Super Mini – same GPIO numbers)
  Arduino IDE: board package "esp32" by Espressif, board "XIAO_ESP32C3"
  (or "ESP32C3 Dev Module" for a Super Mini).
  IMPORTANT: Tools > "USB CDC On Boot" must be "Enabled", or nothing appears
  in the Serial Monitor. On the XIAO, screw the antenna onto its connector.

  Wiring (see docs/pod_schematic_18650.png)
    Function             XIAO pin   GPIO
    Arcade button        D2         4     to GND (internal pull-up)
    LED MOSFET gate      D3         5     via 220 Ω, 10 kΩ gate pull-down to GND
    Player-ID jumper 1   D4         6     to GND when fitted
    Player-ID jumper 2   D5         7     to GND when fitted
    18650 cell           BAT+ / BAT− pads on the back of the XIAO (via the on/off switch)

  The radio message format below must match buzzer_wireless_hub.ino.
*/

#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_now.h>

// ---------------- SETTINGS ----------------
const int buttonPin = 4;   // D2
const int ledPin    = 5;   // D3 (MOSFET gate)
const int idPin1    = 6;   // D4, jumper JP1
const int idPin2    = 7;   // D5, jumper JP2

// Set to 0..3 to force a player number and ignore the jumpers (-1 = use the jumpers)
const int forcePlayer = -1;

// Many ESP32-C3 boards (Super Minis especially, or a XIAO without its antenna) can
// RECEIVE fine but their transmissions fail at full radio power: the pod's LED follows
// the box but the box never hears the pod. Reduced power fixes this and still reaches
// 20 m+ indoors. Set to false only if you need more range and the pod works at full power.
const bool lowTxPower = true;

const unsigned long debounceMs      = 30;   // button must be released this long before it can buzz again
const unsigned long buzzRetryMs     = 25;   // resend a buzz this often until the box confirms it
const unsigned long buzzGiveUpMs    = 600;  // stop resending after this long
const unsigned long helloEveryMs    = 1000; // "I'm here" message
const unsigned long hubTimeoutMs    = 2000; // no message from the box for this long = lost
const unsigned long channelDwellMs  = 350;  // while searching, listen this long on each channel
const unsigned long statusEveryMs   = 2000; // status line in the Serial Monitor

const char* colourNames[4] = {"Red", "Yellow", "Blue", "Green"};

// ---------------- RADIO MESSAGES (must match the hub) ----------------
const uint32_t BUZZ_MAGIC   = 0x5A5A4255; // "UBZZ" – ignore any other ESP-NOW traffic
const uint8_t  BUZZ_VERSION = 1;

enum MsgType : uint8_t { MSG_HELLO = 1, MSG_BUZZ = 2, MSG_STATE = 3 };

struct __attribute__((packed)) PodMsg {  // pod -> box
  uint32_t magic;
  uint8_t  version;
  uint8_t  type;      // MSG_HELLO or MSG_BUZZ
  uint8_t  player;    // 0..3
  uint16_t seq;       // buzz number, counts up with every press
};

struct __attribute__((packed)) HubMsg {  // box -> all pods (broadcast)
  uint32_t magic;
  uint8_t  version;
  uint8_t  type;      // MSG_STATE
  uint8_t  lights;    // bit 0 = Red LED on, bit 1 = Yellow, bit 2 = Blue, bit 3 = Green
  uint8_t  channel;   // Wi-Fi channel the box is on
  uint16_t ackSeq[4]; // last buzz number the box received from each player
};

const uint8_t broadcastAddr[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// ---------------- STATE ----------------
uint8_t myPlayer = 0;
volatile uint32_t hubMsgCount = 0; // messages heard from the box (for the status line)
uint32_t sendOk = 0, sendFail = 0;
uint32_t lastStatusMs = 0;
uint8_t channel  = 1;

// written by the radio callback, read by loop()
volatile bool     hubSeen      = false;
volatile uint32_t lastHubMsgMs = 0;
volatile uint8_t  hubLights    = 0;
volatile uint16_t hubAckSeq    = 0;
volatile uint8_t  hubChannel   = 0;

uint16_t buzzSeq        = 0;
bool     buzzPending    = false;
uint32_t buzzStartMs    = 0;
uint32_t lastBuzzSendMs = 0;
uint32_t lastHelloMs    = 0;
uint32_t lastHopMs      = 0;
bool     buttonWasDown  = false;
uint32_t buttonUpSince  = 0;
bool     wasConnected   = false;

// ---------------- RADIO ----------------
void handleHubMessage(const uint8_t *data, int len) {
  if (len != (int)sizeof(HubMsg)) return;
  HubMsg m;
  memcpy(&m, data, sizeof(m));
  if (m.magic != BUZZ_MAGIC || m.version != BUZZ_VERSION || m.type != MSG_STATE) return;
  hubLights    = m.lights;
  hubAckSeq    = m.ackSeq[myPlayer];
  hubChannel   = m.channel;
  lastHubMsgMs = millis();
  hubSeen      = true;
  hubMsgCount++;
}

// The receive callback's signature changed in version 3 of the ESP32 Arduino core
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
void onReceive(const esp_now_recv_info_t *info, const uint8_t *data, int len) { handleHubMessage(data, len); }
#else
void onReceive(const uint8_t *mac, const uint8_t *data, int len) { handleHubMessage(data, len); }
#endif

void sendToHub(uint8_t type) {
  PodMsg m;
  m.magic   = BUZZ_MAGIC;
  m.version = BUZZ_VERSION;
  m.type    = type;
  m.player  = myPlayer;
  m.seq     = buzzSeq;
  if (esp_now_send(broadcastAddr, (const uint8_t *)&m, sizeof(m)) == ESP_OK) sendOk++;
  else sendFail++;
}

void setChannel(uint8_t ch) {
  channel = ch;
  esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
}

void startRadio() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  if (lowTxPower) WiFi.setTxPower(WIFI_POWER_8_5dBm);
  setChannel(1);

  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW failed to start – restarting");
    delay(1000);
    ESP.restart();
  }
  esp_now_register_recv_cb(onReceive);

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, broadcastAddr, 6);
  peer.channel = 0;            // 0 = whatever channel the radio is on right now
  peer.ifidx   = WIFI_IF_STA;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) Serial.println("ERROR: could not add the broadcast peer");
  Serial.printf("Radio power: %s\n", lowTxPower ? "reduced (8.5 dBm)" : "full");
}

// ---------------- SETUP / LOOP ----------------
uint8_t readPlayerId() {
  if (forcePlayer >= 0 && forcePlayer <= 3) return forcePlayer;
  pinMode(idPin1, INPUT_PULLUP);
  pinMode(idPin2, INPUT_PULLUP);
  delay(5);
  uint8_t id = 0;
  if (digitalRead(idPin1) == LOW) id += 1;
  if (digitalRead(idPin2) == LOW) id += 2;
  return id;
}

void setup() {
  pinMode(ledPin, OUTPUT);
  digitalWrite(ledPin, LOW);
  pinMode(buttonPin, INPUT_PULLUP);

  Serial.begin(115200);
  // Give the Serial Monitor up to 3 s to connect so the start-up messages aren't lost
  while (!Serial && millis() < 3000) delay(10);
  delay(200);
  myPlayer = readPlayerId();
  Serial.printf("\nBuzzer pod: %s (Player %u)\n", colourNames[myPlayer], myPlayer + 1);

  startRadio();
  // Start the buzz counter at a random number, so after a pod restart the box
  // can't mistake the first new press for a repeat of an old one
  buzzSeq = (uint16_t)esp_random();
  Serial.print("Pod MAC: ");
  Serial.println(WiFi.macAddress());

  // Flash the LED once per player number so you can check the jumpers (1 = Red ... 4 = Green)
  for (int i = 0; i <= myPlayer; i++) {
    digitalWrite(ledPin, HIGH); delay(150);
    digitalWrite(ledPin, LOW);  delay(200);
  }
}

void loop() {
  uint32_t now = millis();
  bool connected = hubSeen && (now - lastHubMsgMs < hubTimeoutMs);

  // --- find the box: hop through channels 1..13 until it is heard ---
  if (!connected) {
    if (now - lastHopMs >= channelDwellMs) {
      lastHopMs = now;
      setChannel(channel >= 13 ? 1 : channel + 1);
      sendToHub(MSG_HELLO);
    }
  } else if (hubChannel >= 1 && hubChannel <= 13 && hubChannel != channel) {
    setChannel(hubChannel); // the box told us its channel
  }
  if (connected != wasConnected) {
    wasConnected = connected;
    if (connected) Serial.printf("Connected to the main box on channel %u\n", channel);
    else           Serial.println("Lost the main box – searching...");
  }

  // --- button: a press counts once the button has been released for debounceMs ---
  bool down = (digitalRead(buttonPin) == LOW);
  if (down && !buttonWasDown && now - buttonUpSince >= debounceMs) {
    buzzSeq++;
    if (buzzSeq == 0) buzzSeq = 1; // 0 means "no buzz yet"
    buzzPending    = true;
    buzzStartMs    = now;
    lastBuzzSendMs = now;
    sendToHub(MSG_BUZZ);
    Serial.printf("Buzz #%u sent\n", buzzSeq);
  }
  if (!down && buttonWasDown) buttonUpSince = now;
  buttonWasDown = down;

  // --- keep resending the buzz until the box confirms it ---
  if (buzzPending) {
    if (hubAckSeq == buzzSeq) {
      buzzPending = false;
    } else if (now - buzzStartMs > buzzGiveUpMs) {
      buzzPending = false;
      Serial.println("Buzz not confirmed by the main box");
    } else if (now - lastBuzzSendMs >= buzzRetryMs) {
      lastBuzzSendMs = now;
      sendToHub(MSG_BUZZ);
    }
  }

  // --- "I'm here" every second ---
  if (connected && now - lastHelloMs >= helloEveryMs) {
    lastHelloMs = now;
    sendToHub(MSG_HELLO);
  }

  // --- status line, so you can see what the pod is doing ---
  if (now - lastStatusMs >= statusEveryMs) {
    lastStatusMs = now;
    Serial.printf("[%s] %s, channel %u, heard box %lu times, sent %lu ok / %lu failed\n",
                  colourNames[myPlayer], connected ? "connected" : "searching", channel,
                  (unsigned long)hubMsgCount, (unsigned long)sendOk, (unsigned long)sendFail);
  }

  // --- LED: follow the box; slow blink while searching ---
  bool ledOn = connected ? ((hubLights >> myPlayer) & 1) : ((now % 1000) < 120);
  digitalWrite(ledPin, ledOn ? HIGH : LOW);

  delay(1);
}
