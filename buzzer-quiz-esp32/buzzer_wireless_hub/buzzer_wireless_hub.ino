/*
  Buzzer quiz game – WIRELESS main box (ESP32-S3) with a live web scoreboard
  --------------------------------------------------------------------------
  The four player buzzers are wireless pods (ESP32-C3, sketch buzzer_pod_c3.ino)
  that talk to this box over ESP-NOW. This box keeps everything else:
  the game rules, LCD, DY audio player, host Correct/Wrong buttons and the
  web scoreboard (with player names and a buzzer sound per player).

  How the radio link works
    * A pod sends "buzz" when its button is pressed and repeats it until this box
      confirms it, so a lost radio packet can't lose a buzz.
    * The first buzz to arrive wins, exactly like the wired version.
    * Several times a second this box broadcasts which pod LEDs should be lit,
      plus its Wi-Fi channel, so pods that missed an update catch up.
    * Pods send "I'm here" every second; the web page shows "No signal" on a
      player's pad if their pod stops answering.
    * No pairing: every pod runs the same sketch and two jumpers set its colour.

  Libraries (Arduino IDE, board package "esp32" by Espressif):
    * DYPlayer            https://github.com/SnijderC/dyplayer
    * LiquidCrystal I2C   by Frank de Brabander
    * WiFi, WebServer, ESPmDNS, Preferences, ESP-NOW – included with the ESP32 core

  Players / colours:
    Player 1 = Red, Player 2 = Yellow, Player 3 = Blue, Player 4 = Green

  ESP32-S3 wiring (main box)
    Function          GPIO   Notes
    Host "Correct"     13    to GND (internal pull-up)
    Host "Wrong"       14    to GND
    LCD SDA             8
    LCD SCL             9
    DY player TX ->    16    (ESP32 RX2)
    DY player RX <-    17    (ESP32 TX2)
    Power: 12 V battery -> fuse -> switch -> 12 V-to-5 V buck (3 A) -> 5V pin, DY player, LCD
  The player buttons and LEDs are in the pods – nothing else to wire here.
  See docs/system_overview.png and docs/pod_schematic_18650.png.
*/

// INCLUDES
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <DYPlayerArduino.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <esp_now.h>
#include <esp_wifi.h>

// ---------------- Wi-Fi SETTINGS ----------------
// Option A (default): the ESP32 makes its own Wi-Fi network – works anywhere, no router needed.
//   Join "Buzzer-Game" (password below), then open http://192.168.4.1
// Option B: join your home Wi-Fi. Set USE_HOME_WIFI to true and fill in the details.
//   Then open http://buzzer.local (or the IP shown on the LCD).
//   If it can't connect within 15 s it falls back to Option A automatically.
const bool  USE_HOME_WIFI = false;
const char* HOME_SSID     = "YourWiFiName";
const char* HOME_PASS     = "YourWiFiPassword";
const char* AP_SSID       = "Buzzer-Game";
const char* AP_PASS       = "letsplay123";   // must be at least 8 characters
const char* MDNS_NAME     = "buzzer";        // -> http://buzzer.local
const uint8_t AP_CHANNEL  = 1;               // Wi-Fi channel for the box's own network (1-13);
                                             // the pods find it automatically

// CONSTANTS (ESP32-S3 pins)
const int numPlayers = 4;
const char* colourNames[numPlayers] = {"Red", "Yellow", "Blue", "Green"};
const size_t maxNameBytes = 24; // up to 16 characters typed on the web page (more room for accented letters / emoji)

const int correctButtonPin = 13; // Host button: correct answer (also reopens buzzers when idle)
const int wrongButtonPin   = 14; // Host button: wrong answer

// DY player serial pins (Serial2)
const int dyRxPin = 16;
const int dyTxPin = 17;

// LCD I2C pins (ESP32-S3 defaults)
const int lcdSdaPin = 8;
const int lcdSclPin = 9;

// LCD settings
const uint8_t lcdAddress = 0x27; // Try 0x3F if nothing shows up
const uint8_t lcdColumns = 16;
const uint8_t lcdRows = 2;

// Sound effect file numbers (00001.mp3 = 1, 00002.mp3 = 2, ...)
const uint8_t maxSoundFile     = 30; // highest file number offered on the web page
const uint8_t defaultBuzzSound = 4;  // buzzer sound for players who haven't picked one
const int sfxIncorrect = 2;
const int sfxCorrect   = 3;
const int sfxIntro     = 1;

// Timing
const unsigned long podStateEveryMs = 200;  // how often the light state is broadcast to the pods
const unsigned long podTimeoutMs    = 3000; // a pod is "offline" after this long without a message
const unsigned long debounceMs   = 30;

// GLOBALS
int8_t  playerWhoBuzzed = -1;
bool    playerActive[numPlayers] = {true, true, true, true};
int16_t playerScore[numPlayers]  = {0, 0, 0, 0};
String  playerNames[numPlayers]; // custom names; empty = show the colour name
uint8_t playerSound[numPlayers];  // buzzer sound file per player (1..maxSoundFile)
Preferences prefs;

DY::Player player(&Serial2);
LiquidCrystal_I2C lcd(lcdAddress, lcdColumns, lcdRows);
WebServer server(80);

// ---------------- RADIO MESSAGES (must match buzzer_pod_c3.ino) ----------------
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
  uint16_t ackSeq[4]; // last buzz number received from each player
};

const uint8_t broadcastAddr[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// A buzz handed from the radio callback to loop(), in the order they arrived
struct BuzzEvent { uint8_t player; uint16_t seq; };
QueueHandle_t buzzQueue;

volatile uint32_t podLastSeen[numPlayers] = {0, 0, 0, 0}; // millis() of each pod's last message
volatile uint32_t espNowRxGood = 0, espNowRxBad = 0;        // for the radio status line
unsigned long lastRadioReportMs = 0;
uint8_t  podMac[numPlayers][6];          // which pod is which (to warn about duplicate jumpers)
bool     podMacKnown[numPlayers] = {false, false, false, false};
volatile bool podDuplicate[numPlayers] = {false, false, false, false};
uint16_t lastBuzzSeq[numPlayers] = {0, 0, 0, 0}; // to ignore repeats of the same press
bool     podWasOnline[numPlayers] = {false, false, false, false};
uint8_t  radioChannel = AP_CHANNEL;
bool     podAckPending = false;
uint8_t  lastLightsSent = 0xFF;
unsigned long lastPodStateMs = 0;

// Simple debounced "button was just pressed" detector for the host buttons
struct Button {
  uint8_t pin;
  bool lastState;
  unsigned long lastChange;
};
Button correctBtn = {correctButtonPin, HIGH, 0};
Button wrongBtn   = {wrongButtonPin,   HIGH, 0};

bool justPressed(Button &b) {
  bool reading = digitalRead(b.pin);
  if (reading != b.lastState && millis() - b.lastChange > debounceMs) {
    b.lastChange = millis();
    b.lastState = reading;
    return reading == LOW;
  }
  return false;
}

// ---------------- WEB PAGE ----------------
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">
<title>Buzz! Quiz scoreboard</title>
<style>
:root{
  --bg:#24104a; --bg2:#3a1a72; --ray:rgba(255,255,255,.035);
  --ink:#fff7e8; --ink-soft:rgba(255,247,232,.7);
  --bar:rgba(20,6,44,.55); --bar-line:rgba(255,255,255,.12);
  --red:#ff3b4e; --red-d:#b3142a;
  --yel:#ffc93c; --yel-d:#c98a00;
  --blu:#2f80ff; --blu-d:#1747a8;
  --grn:#2fd07a; --grn-d:#128a4a;
  color-scheme:dark;
  box-sizing:border-box;
  padding-top:env(safe-area-inset-top,0px);
  padding-bottom:env(safe-area-inset-bottom,0px);
}
@media (prefers-color-scheme: light){
  :root:not([data-theme="dark"]){
    --bg:#f6ecff; --bg2:#e4cffd; --ray:rgba(90,30,160,.05);
    --ink:#2a0f55; --ink-soft:rgba(42,15,85,.7);
    --bar:rgba(255,255,255,.7); --bar-line:rgba(42,15,85,.15);
    color-scheme:light;
  }
}
:root[data-theme="light"]{
  --bg:#f6ecff; --bg2:#e4cffd; --ray:rgba(90,30,160,.05);
  --ink:#2a0f55; --ink-soft:rgba(42,15,85,.7);
  --bar:rgba(255,255,255,.7); --bar-line:rgba(42,15,85,.15);
  color-scheme:light;
}
:root[data-theme="dark"]{ color-scheme:dark; }
*,*::before,*::after{box-sizing:inherit}
html{height:100%;scroll-padding-top:env(safe-area-inset-top,0px);background:var(--bg)}
body{
  height:100%;margin:0;color:var(--ink);overflow:hidden;
  font-family:ui-rounded,"SF Pro Rounded","Arial Rounded MT Bold","Nunito","Varela Round","Trebuchet MS",system-ui,sans-serif;
  background:
    repeating-conic-gradient(from 0deg at 50% 115%, var(--ray) 0 6deg, transparent 6deg 12deg),
    radial-gradient(ellipse at 50% 120%, var(--bg2), var(--bg) 70%);
  display:flex;flex-direction:column;
  -webkit-tap-highlight-color:transparent;
}
header{
  display:flex;align-items:center;gap:.75rem;
  padding:.8rem clamp(.8rem,3vw,1.6rem) .2rem;
}
.logo{
  margin:0;font-size:clamp(1.8rem,5vw,2.8rem);font-weight:900;letter-spacing:-.02em;line-height:1;
  transform:rotate(-4deg);
  text-shadow:0 3px 0 var(--red),0 6px 0 var(--yel),0 9px 0 var(--blu),0 12px 0 var(--grn);
  padding-bottom:12px;
}
.status{
  flex:1;min-width:0;font-size:clamp(1rem,2.6vw,1.4rem);font-weight:800;
  white-space:nowrap;overflow:hidden;text-overflow:ellipsis;
  padding-left:.5rem;
}
.tools{display:flex;align-items:center;gap:.4rem}
.conn{display:flex;align-items:center;gap:.4rem;font-size:.85rem;font-weight:700;color:var(--ink-soft);margin-right:.3rem}
.dot{width:.65rem;height:.65rem;border-radius:50%;background:#999}
.conn[data-s="live"] .dot{background:var(--grn);box-shadow:0 0 0 0 var(--grn);animation:ping 2s infinite}
.conn[data-s="lost"] .dot{background:var(--red)}
.conn[data-s="demo"] .dot{background:var(--yel)}
@keyframes ping{70%{box-shadow:0 0 0 .5rem transparent}100%{box-shadow:0 0 0 0 transparent}}
.icon-btn{
  font:inherit;font-size:1.15rem;width:2.6rem;height:2.6rem;border-radius:50%;
  border:2px solid var(--bar-line);background:var(--bar);color:var(--ink);cursor:pointer;
}
.icon-btn[aria-pressed="true"]{border-color:var(--yel)}

main{
  flex:1;min-height:0;display:grid;gap:clamp(.7rem,2vw,1.3rem);
  grid-template-columns:1fr 1fr;grid-template-rows:1fr 1fr;
  padding:clamp(.7rem,2vw,1.3rem) clamp(.8rem,3vw,1.6rem) calc(clamp(.7rem,2vw,1.3rem) + 10px);
}
@media (min-aspect-ratio:16/10) and (min-width:900px){
  main{grid-template-columns:repeat(4,1fr);grid-template-rows:1fr}
}

/* The arcade pads */
.pad{
  --c:var(--red);--d:var(--red-d);
  position:relative;font:inherit;color:#fff;border:0;cursor:default;
  border-radius:clamp(1.2rem,3vw,2.2rem);
  background:
    radial-gradient(circle at 30% 22%, rgba(255,255,255,.55), transparent 32%),
    radial-gradient(circle at 50% 60%, var(--c), var(--d) 120%);
  box-shadow:0 10px 0 var(--d),0 18px 30px rgba(0,0,0,.35),inset 0 -8px 0 rgba(0,0,0,.12);
  display:flex;flex-direction:column;align-items:center;justify-content:center;
  overflow:hidden;min-height:0;
  transition:transform .18s cubic-bezier(.3,1.6,.6,1),opacity .25s,filter .25s,box-shadow .18s;
}
.pad.y{--c:var(--yel);--d:var(--yel-d);color:#4a2c00}
.pad.b{--c:var(--blu);--d:var(--blu-d)}
.pad.g{--c:var(--grn);--d:var(--grn-d);color:#063a1f}
body.demo .pad{cursor:pointer}
body.demo .pad:active{transform:translateY(8px);box-shadow:0 2px 0 var(--d),0 6px 12px rgba(0,0,0,.3)}
.pad:focus-visible{outline:4px solid var(--ink);outline-offset:4px}

.pad .name{
  position:absolute;top:.7em;left:.9em;font-size:clamp(1.1rem,3vw,2rem);font-weight:900;
}
.pad .who{
  position:absolute;top:1.2em;right:1.2em;font-size:clamp(.75rem,1.6vw,1rem);font-weight:700;opacity:.8;
}
.pad .score{
  font-size:clamp(4rem,min(18vw,22vh),11rem);font-weight:900;line-height:1;
  font-variant-numeric:tabular-nums;letter-spacing:-.04em;
  text-shadow:0 .06em 0 rgba(0,0,0,.18);
}
.pad .score.pop{animation:pop .5s cubic-bezier(.3,1.8,.5,1)}
@keyframes pop{0%{transform:scale(1)}35%{transform:scale(1.35)}100%{transform:scale(1)}}
.pad .tag{
  position:absolute;bottom:.9em;left:50%;transform:translateX(-50%);
  font-size:clamp(.8rem,1.8vw,1.1rem);font-weight:800;white-space:nowrap;
  padding:.3em .9em;border-radius:99px;background:rgba(0,0,0,.28);color:#fff;
  opacity:0;transition:opacity .2s;
}
.pad .crown{
  position:absolute;top:.35em;left:50%;transform:translateX(-50%) rotate(-8deg);
  font-size:clamp(1.6rem,4vw,2.6rem);opacity:0;transition:opacity .3s;
  filter:drop-shadow(0 3px 0 rgba(0,0,0,.25));
}
.pad.leader .crown{opacity:1}

/* states */
.pad.locked{filter:grayscale(.85) brightness(.75);opacity:.55}
.pad.locked .tag{opacity:1}
.pad.dim{opacity:.3;filter:saturate(.5)}
.pad.buzzed{transform:scale(1.04);z-index:2;box-shadow:0 10px 0 var(--d),0 0 0 6px var(--ink),0 0 60px 10px var(--c)}
.pad.buzzed::before{
  content:"";position:absolute;inset:-50%;
  background:repeating-conic-gradient(rgba(255,255,255,.22) 0 10deg,transparent 10deg 20deg);
  animation:spin 6s linear infinite;
}
.pad.buzzed .tag{opacity:1;background:#fff;color:#2a0f55}
.pad.offline{filter:saturate(.35) brightness(.85)}
.pad.offline .tag{opacity:1;background:rgba(0,0,0,.6)}
.pad > *{position:relative}
.pad .name,.pad .who,.pad .tag,.pad .crown{position:absolute}
@keyframes spin{to{transform:rotate(360deg)}}
.pad.shake{animation:shake .45s}
@keyframes shake{20%{translate:-12px 0}40%{translate:10px 0}60%{translate:-7px 0}80%{translate:4px 0}}

.pad .float{
  position:absolute;left:50%;top:40%;font-weight:900;font-size:clamp(2rem,6vw,4rem);
  pointer-events:none;animation:floatUp 1s ease-out forwards;text-shadow:0 3px 0 rgba(0,0,0,.25)
}
@keyframes floatUp{from{transform:translate(-50%,0);opacity:1}to{transform:translate(-50%,-120%);opacity:0}}
.confetti{position:fixed;width:10px;height:14px;border-radius:2px;pointer-events:none;z-index:50}

/* Host bar */
.host{
  display:none;gap:.6rem;justify-content:center;flex-wrap:wrap;
  padding:.7rem clamp(.8rem,3vw,1.6rem) calc(.8rem + env(safe-area-inset-bottom,0px));
  background:var(--bar);border-top:1px solid var(--bar-line);backdrop-filter:blur(8px);
}
body.host-open .host{display:flex}
.host button{
  font:inherit;font-weight:800;font-size:1.05rem;border:0;border-radius:99px;
  padding:.75rem 1.3rem;cursor:pointer;color:#fff;
  box-shadow:0 5px 0 rgba(0,0,0,.3);transition:transform .1s;
}
.host button:active{transform:translateY(4px);box-shadow:0 1px 0 rgba(0,0,0,.3)}
.host button:disabled{opacity:.35;cursor:not-allowed}
.host button:focus-visible{outline:3px solid var(--ink);outline-offset:3px}
#bCorrect{background:var(--grn-d)}
#bWrong{background:var(--red-d)}
#bReopen{background:var(--blu-d)}
#bZero{background:#5b4a7a}
#bZero.arm{background:#e0115f}
.hint{width:100%;text-align:center;font-size:.85rem;color:var(--ink-soft);margin:0}

#bNames{background:#7a3fd1}
.pad .name{max-width:calc(100% - 7em);overflow:hidden;text-overflow:ellipsis;white-space:nowrap}

/* Player names dialog */
dialog{
  border:0;border-radius:1.6rem;padding:1.4rem 1.4rem 1.2rem;width:min(26rem,calc(100vw - 2rem));
  background:var(--bg);color:var(--ink);box-shadow:0 20px 60px rgba(0,0,0,.5);
}
dialog::backdrop{background:rgba(10,0,30,.6);backdrop-filter:blur(3px)}
dialog h2{margin:0 0 .3rem;font-size:1.6rem;font-weight:900}
dialog p{margin:0 0 1rem;color:var(--ink-soft);font-size:.95rem}
.nrow{display:flex;align-items:center;gap:.7rem;margin-bottom:.7rem}
.sw{flex:none;width:2.6rem;height:2.6rem;border-radius:50%;box-shadow:0 4px 0 rgba(0,0,0,.3),inset 0 -4px 0 rgba(0,0,0,.15)}
.nrow input,.nrow select{
  flex:1;min-width:0;font:inherit;font-size:1.1rem;font-weight:700;padding:.65rem .9rem;
  border-radius:.9rem;border:2px solid var(--bar-line);background:var(--bar);color:var(--ink);
}
.nrow select{flex:none;width:6.6rem;padding:.65rem .5rem;font-size:1rem}
.nrow select option{background:var(--bg);color:var(--ink)}
.nrow input:focus-visible,.nrow select:focus-visible{outline:3px solid var(--yel);outline-offset:1px}
.nrow .play{
  flex:none;width:2.6rem;height:2.6rem;border-radius:50%;border:2px solid var(--bar-line);
  background:var(--bar);color:var(--ink);font:inherit;font-size:1rem;cursor:pointer;padding:0
}
.nrow .play:focus-visible{outline:3px solid var(--yel);outline-offset:1px}
.nrow .play.on{border-color:var(--yel)}
@media (max-width:420px){.nrow{gap:.45rem}.sw{width:1.6rem;height:1.6rem}.nrow select{width:5.6rem}}
.dlg-btns button{white-space:nowrap}
.dlg-btns{display:flex;gap:.6rem;justify-content:flex-end;margin-top:1rem}
.dlg-btns button{font:inherit;font-weight:800;font-size:1rem;border:0;border-radius:99px;padding:.7rem 1.3rem;cursor:pointer}
#nSave{background:var(--grn-d);color:#fff}
#nClear{background:transparent;color:var(--ink-soft);margin-right:auto;padding-left:0}
#nCancel{background:var(--bar);color:var(--ink);border:2px solid var(--bar-line)}

@media (prefers-reduced-motion:reduce){
  *{animation:none!important;transition:none!important}
}
</style>
</head>
<body>
<header>
  <h1 class="logo">Buzz!</h1>
  <div class="status" id="status" aria-live="polite">Connecting…</div>
  <div class="tools">
    <div class="conn" id="conn" data-s="wait"><span class="dot"></span><span id="connTxt">…</span></div>
    <button class="icon-btn" id="snd" aria-pressed="false" title="Sound effects">🔇</button>
    <button class="icon-btn" id="hostBtn" aria-pressed="false" title="Host controls">🎤</button>
  </div>
</header>

<main>
  <button class="pad r" data-i="0"><span class="crown">👑</span><span class="name">Red</span><span class="who">Player 1</span><span class="score">0</span><span class="tag">Locked out</span></button>
  <button class="pad y" data-i="1"><span class="crown">👑</span><span class="name">Yellow</span><span class="who">Player 2</span><span class="score">0</span><span class="tag">Locked out</span></button>
  <button class="pad b" data-i="2"><span class="crown">👑</span><span class="name">Blue</span><span class="who">Player 3</span><span class="score">0</span><span class="tag">Locked out</span></button>
  <button class="pad g" data-i="3"><span class="crown">👑</span><span class="name">Green</span><span class="who">Player 4</span><span class="score">0</span><span class="tag">Locked out</span></button>
</main>

<div class="host" id="host">
  <button id="bCorrect">✔ Correct</button>
  <button id="bWrong">✘ Wrong</button>
  <button id="bReopen">↻ Reopen buzzers</button>
  <button id="bNames">✎ Players</button>
  <button id="bZero">Reset scores</button>
  <p class="hint" id="hint">Keys: C correct, W wrong, R reopen</p>
</div>

<dialog id="nameDlg" aria-labelledby="nTitle">
  <h2 id="nTitle">Players</h2>
  <p>Name and buzzer sound for each colour. Leave a name empty to show the colour. ▶ plays the sound on the buzzer box. Sounds 1–3 are also the intro, wrong and correct sounds.</p>
  <div class="nrow"><span class="sw" style="background:var(--red)"></span><input id="n0" maxlength="16" placeholder="Red" aria-label="Red player name" autocomplete="off"><select id="s0" aria-label="Red buzzer sound"></select><button class="play" type="button" data-i="0" aria-label="Play Red buzzer sound" title="Play on the buzzer box">▶</button></div>
  <div class="nrow"><span class="sw" style="background:var(--yel)"></span><input id="n1" maxlength="16" placeholder="Yellow" aria-label="Yellow player name" autocomplete="off"><select id="s1" aria-label="Yellow buzzer sound"></select><button class="play" type="button" data-i="1" aria-label="Play Yellow buzzer sound" title="Play on the buzzer box">▶</button></div>
  <div class="nrow"><span class="sw" style="background:var(--blu)"></span><input id="n2" maxlength="16" placeholder="Blue" aria-label="Blue player name" autocomplete="off"><select id="s2" aria-label="Blue buzzer sound"></select><button class="play" type="button" data-i="2" aria-label="Play Blue buzzer sound" title="Play on the buzzer box">▶</button></div>
  <div class="nrow"><span class="sw" style="background:var(--grn)"></span><input id="n3" maxlength="16" placeholder="Green" aria-label="Green player name" autocomplete="off"><select id="s3" aria-label="Green buzzer sound"></select><button class="play" type="button" data-i="3" aria-label="Play Green buzzer sound" title="Play on the buzzer box">▶</button></div>
  <div class="dlg-btns">
    <button id="nClear" type="button">Clear names</button>
    <button id="nCancel" type="button">Cancel</button>
    <button id="nSave" type="button">Save</button>
  </div>
</dialog>

<script>
(function(){
  var NAMES=['Red','Yellow','Blue','Green'];
  var COLS=['#ff3b4e','#ffc93c','#2f80ff','#2fd07a'];
  var pads=[].slice.call(document.querySelectorAll('.pad'));
  var $=function(id){return document.getElementById(id)};
  var reduce=matchMedia('(prefers-reduced-motion: reduce)').matches;
  var cur=null, demo=false, connected=false, fails=0;
  function nm(s,i){ var n=(s.names&&s.names[i]||'').trim(); return n||NAMES[i]; }

  /* ---------- sound (Web Audio, off by default) ---------- */
  var ac=null, soundOn=false;
  function tone(f,d,type,when){
    if(!soundOn||!ac) return;
    var t=ac.currentTime+(when||0), o=ac.createOscillator(), g=ac.createGain();
    o.type=type||'square'; o.frequency.setValueAtTime(f,t);
    g.gain.setValueAtTime(.18,t); g.gain.exponentialRampToValueAtTime(.001,t+d);
    o.connect(g); g.connect(ac.destination); o.start(t); o.stop(t+d);
  }
  var sfx={
    buzz:function(){tone(880,.12,'square');tone(1320,.25,'square',.1)},
    right:function(){tone(523,.15,'triangle');tone(659,.15,'triangle',.12);tone(784,.35,'triangle',.24)},
    wrong:function(){tone(180,.5,'sawtooth');tone(140,.6,'sawtooth',.05)}
  };
  $('snd').onclick=function(){
    soundOn=!soundOn;
    if(soundOn&&!ac){try{ac=new (window.AudioContext||window.webkitAudioContext)()}catch(e){}}
    if(ac&&ac.state==='suspended') ac.resume();
    this.textContent=soundOn?'🔊':'🔇'; this.setAttribute('aria-pressed',soundOn);
  };

  /* ---------- host bar ---------- */
  function setHost(open){
    document.body.classList.toggle('host-open',open);
    $('hostBtn').setAttribute('aria-pressed',open);
    try{localStorage.setItem('buzzHost',open?'1':'0')}catch(e){}
  }
  $('hostBtn').onclick=function(){setHost(!document.body.classList.contains('host-open'))};
  try{ if(localStorage.getItem('buzzHost')==='1') setHost(true) }catch(e){}

  /* ---------- effects ---------- */
  function floatText(i,txt){
    var s=document.createElement('span'); s.className='float'; s.textContent=txt;
    pads[i].appendChild(s); setTimeout(function(){s.remove()},1000);
  }
  function confetti(i){
    if(reduce) return;
    var r=pads[i].getBoundingClientRect(), cx=r.left+r.width/2, cy=r.top+r.height/2;
    for(var k=0;k<36;k++){
      var c=document.createElement('span'); c.className='confetti';
      c.style.left=cx+'px'; c.style.top=cy+'px';
      c.style.background=COLS[k%4];
      document.body.appendChild(c);
      var a=Math.random()*Math.PI*2, v=120+Math.random()*260;
      var dx=Math.cos(a)*v, dy=Math.sin(a)*v-180;
      var anim=c.animate([
        {transform:'translate(0,0) rotate(0)',opacity:1},
        {transform:'translate('+dx+'px,'+(dy+420)+'px) rotate('+(Math.random()*900)+'deg)',opacity:0}
      ],{duration:1200+Math.random()*600,easing:'cubic-bezier(.2,.6,.4,1)'});
      anim.onfinish=(function(el){return function(){el.remove()}})(c);
    }
  }
  function restart(el,cls){el.classList.remove(cls); void el.offsetWidth; el.classList.add(cls)}

  /* ---------- render ---------- */
  function apply(s){
    var prev=cur; cur=s;
    var max=Math.max.apply(null,s.scores);
    pads.forEach(function(p,i){
      var sc=p.querySelector('.score');
      sc.textContent=s.scores[i];
      p.classList.toggle('locked',!s.active[i] && s.buzzed!==i);
      p.classList.toggle('buzzed',s.buzzed===i);
      p.classList.toggle('dim',s.buzzed>=0 && s.buzzed!==i && s.active[i]);
      p.classList.toggle('leader',max>0 && s.scores[i]===max);
      var custom=s.names&&s.names[i]&&s.names[i].trim();
      p.querySelector('.name').textContent = nm(s,i);
      p.querySelector('.who').textContent = custom ? NAMES[i] : 'Player '+(i+1);
      var off = !!(s.online && s.online[i]===false) && s.buzzed!==i;
      p.classList.toggle('offline',off);
      p.querySelector('.tag').textContent = s.buzzed===i ? 'Buzzed in!' : off ? 'No signal' : 'Locked out';
      p.setAttribute('aria-label',nm(s,i)+', '+NAMES[i]+' button, score '+s.scores[i]+(s.active[i]?'':', locked out')+(off?', no signal':''));
      if(prev){
        var d=s.scores[i]-prev.scores[i];
        if(d>0){restart(sc,'pop');floatText(i,'+'+d);confetti(i);sfx.right()}
        if(d<0){restart(p,'shake');floatText(i,String(d));sfx.wrong()}
      }
    });
    if(prev && s.buzzed>=0 && prev.buzzed!==s.buzzed) sfx.buzz();

    var st;
    if(s.buzzed>=0) st=nm(s,s.buzzed)+' buzzed in!';
    else if(s.active.every(function(a){return !a})) st='Everyone’s locked out. Reopen the buzzers.';
    else st=demo?'Tap a colour to buzz in':'Waiting for a buzz…';
    $('status').textContent=st;

    $('bCorrect').disabled=s.buzzed<0;
    $('bWrong').disabled=s.buzzed<0;
  }

  function setConn(state,txt){ $('conn').dataset.s=state; $('connTxt').textContent=txt; }

  /* ---------- live mode: poll the ESP32 ---------- */
  function poll(){
    fetch('/state',{cache:'no-store'}).then(function(r){
      if(!r.ok) throw new Error(r.status); return r.json();
    }).then(function(s){
      connected=true; fails=0; setConn('live','Live'); apply(s);
      setTimeout(poll,250);
    }).catch(function(){
      if(!connected){ startDemo(); return; }
      fails++; setConn('lost','Reconnecting…');
      setTimeout(poll,Math.min(3000,250*fails));
    });
  }
  function post(path,body){
    if(demo){ demoAct(path,body); return; }
    var opt={method:'POST'};
    if(body){ opt.body=new URLSearchParams(body).toString(); opt.headers={'Content-Type':'application/x-www-form-urlencoded'}; }
    fetch(path,opt).then(function(r){return r.json()}).then(apply).catch(function(){});
  }

  /* ---------- demo mode: simulates the ESP32 so the page can be tried anywhere ---------- */
  function startDemo(){
    demo=true; document.body.classList.add('demo');
    setConn('demo','Demo'); setHost(true);
    $('hint').textContent='Demo mode: tap a colour (or press 1–4) to buzz, then mark it. Keys: C correct, W wrong, R reopen';
    apply({scores:[3,1,4,2],active:[true,true,true,true],buzzed:-1,names:['Mum','Dad','Ella',''],sounds:[4,5,6,7],maxSound:30});
  }
  function clone(s){return JSON.parse(JSON.stringify(s))}
  function demoAct(path,body){
    var s=clone(cur);
    if(path.indexOf('/buzz')===0){
      var i=+path.split('=')[1];
      if(s.buzzed<0 && s.active[i]) s.buzzed=i; else return;
    } else if(path==='/correct'){
      if(s.buzzed<0) return;
      s.scores[s.buzzed]++; s.active=[true,true,true,true]; s.buzzed=-1;
    } else if(path==='/wrong'){
      if(s.buzzed<0) return;
      s.scores[s.buzzed]--; s.active[s.buzzed]=false; s.buzzed=-1;
    } else if(path==='/reopen'){
      s.active=[true,true,true,true];
    } else if(path==='/players'){
      s.names=[body.n0,body.n1,body.n2,body.n3];
      s.sounds=[+body.s0,+body.s1,+body.s2,+body.s3];
    } else if(path==='/play'){
      sfx.buzz(); return; // no DY player in demo mode: beep in the browser if sound is on
    } else if(path==='/resetscores'){
      s={scores:[0,0,0,0],active:[true,true,true,true],buzzed:-1,names:s.names,sounds:s.sounds,maxSound:s.maxSound};
      cur=s; // no score-change effects on a full reset
    }
    apply(s);
  }
  pads.forEach(function(p,i){ p.onclick=function(){ if(demo) demoAct('/buzz?p='+i) } });

  /* ---------- host controls ---------- */
  $('bCorrect').onclick=function(){post('/correct')};
  $('bWrong').onclick=function(){post('/wrong')};
  $('bReopen').onclick=function(){post('/reopen')};
  var armT=null;
  $('bZero').onclick=function(){
    var b=this;
    if(!b.classList.contains('arm')){
      b.classList.add('arm'); b.textContent='Tap again to reset';
      armT=setTimeout(function(){b.classList.remove('arm');b.textContent='Reset scores'},3000);
      return;
    }
    clearTimeout(armT); b.classList.remove('arm'); b.textContent='Reset scores';
    if(!demo) cur=null; // skip effects for the reset
    post('/resetscores');
  };
  var dlg=$('nameDlg');
  function fillSounds(){
    var max=(cur&&cur.maxSound)||30;
    for(var i=0;i<4;i++){
      var sel=$('s'+i), want=(cur&&cur.sounds&&cur.sounds[i])||4;
      if(sel.options.length!==max){
        sel.innerHTML='';
        for(var f=1;f<=max;f++){
          var o=document.createElement('option'); o.value=f;
          o.textContent='♪ '+f;
          sel.appendChild(o);
        }
      }
      sel.value=String(want);
    }
  }
  $('bNames').onclick=function(){
    for(var i=0;i<4;i++) $('n'+i).value=(cur&&cur.names&&cur.names[i])||'';
    fillSounds();
    if(dlg.showModal) dlg.showModal(); else dlg.setAttribute('open','');
    $('n0').focus();
  };
  function closeDlg(){ if(dlg.close) dlg.close(); else dlg.removeAttribute('open'); }
  $('nCancel').onclick=closeDlg;
  $('nClear').onclick=function(){ for(var i=0;i<4;i++) $('n'+i).value=''; $('n0').focus(); };
  [].forEach.call(document.querySelectorAll('.nrow .play'),function(b){
    b.onclick=function(){
      var f=$('s'+b.dataset.i).value;
      b.classList.add('on'); setTimeout(function(){b.classList.remove('on')},600);
      if(demo){ demoAct('/play'); return; }
      fetch('/play',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'f='+encodeURIComponent(f)}).catch(function(){});
    };
  });
  function saveNames(){
    var b={};
    for(var i=0;i<4;i++){ b['n'+i]=$('n'+i).value.trim().slice(0,16); b['s'+i]=$('s'+i).value; }
    post('/players',b); closeDlg();
  }
  $('nSave').onclick=saveNames;
  [0,1,2,3].forEach(function(i){
    $('n'+i).addEventListener('keydown',function(e){
      if(e.key==='Enter'){ e.preventDefault(); if(i<3) $('n'+(i+1)).focus(); else saveNames(); }
    });
  });

  document.addEventListener('keydown',function(e){
    if(e.target.tagName==='INPUT' || e.target.tagName==='SELECT' || dlg.open) return;
    var k=e.key.toLowerCase();
    if(k==='c') post('/correct');
    else if(k==='w') post('/wrong');
    else if(k==='r') post('/reopen');
    else if(demo && '1234'.indexOf(k)>=0 && k) demoAct('/buzz?p='+(+k-1));
  });

  if(location.protocol==='file:' || /[?&]demo\b/.test(location.search)) startDemo(); else poll();
})();
</script>
</body>
</html>

)rawliteral";

// ---------------- SETUP ----------------
// Prints a numbered checkpoint and waits until it has actually been sent,
// so if the board resets, the last line in the Serial Monitor shows where it stopped.
void step(const char* msg) {
  Serial.printf("[%lu ms] %s\n", millis(), msg);
  Serial.flush();
  delay(20);
}

void setup() {
  Serial.begin(115200);
  delay(1500); // give the USB serial port time to connect so early messages aren't lost
  Serial.println(__FILE__ " " __DATE__);

  // LCD
  step("1 Wire.begin (I2C on SDA 8 / SCL 9)");
  Wire.begin(lcdSdaPin, lcdSclPin);
  Wire.setTimeOut(50);
  step("2 Checking for LCD on I2C");
  Wire.beginTransmission(lcdAddress);
  if (Wire.endTransmission() == 0) Serial.printf("   LCD found at 0x%02X\n", lcdAddress);
  else Serial.printf("   WARNING: no LCD at 0x%02X (check wiring / try 0x3F)\n", lcdAddress);
  step("3 lcd.init");
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("Buzzer game");
  lcd.setCursor(0, 1);
  lcd.print("Starting WiFi...");

  // Pins
  step("4 Setting up host button pins");
  pinMode(correctButtonPin, INPUT_PULLUP);
  pinMode(wrongButtonPin, INPUT_PULLUP);

  // DY audio player on hardware Serial2
  step("5 Serial2.begin for DY player (RX 16 / TX 17)");
  Serial2.begin(9600, SERIAL_8N1, dyRxPin, dyTxPin);
  step("6 DY player setup + intro sound");
  player.begin();
  player.setCycleMode(DY::PlayMode::OneOff);
  player.setVolume(25); // 0-30
  player.stop();
  player.playSpecified(sfxIntro);

  // Saved player names and buzzer sounds
  step("7 Loading saved names and sounds");
  loadPlayers();

  // Wi-Fi + web server
  step("8 Starting WiFi");
  startWiFi();
  step("9 Starting ESP-NOW for the wireless pods");
  startEspNow();
  step("10 Starting web server");
  setupWebServer();

  updateScoreDisplay();
  step("11 Setup finished - game ready");
}

// ---------------- LOOP (non-blocking) ----------------
void loop() {
  server.handleClient();

  bool correctPressed = justPressed(correctBtn);
  bool wrongPressed   = justPressed(wrongBtn);

  if (playerWhoBuzzed == -1) {
    // Idle: "Correct" button reopens all buzzers (same as the original reset behaviour)
    if (correctPressed) {
      Serial.println("Reactivating all players");
      reactivateAll();
      updateScoreDisplay();
    }
  } else {
    // Someone has buzzed: wait for the host (physical buttons or web page)
    if (correctPressed)      judgeAnswer(true);
    else if (wrongPressed)   judgeAnswer(false);
  }

  handlePodBuzzes();
  checkPodsOnline();
  sendPodState();
}

// ---------------- WIRELESS PODS ----------------
// Runs in the Wi-Fi task: only record what arrived, the game logic runs in loop()
void handlePodMessage(const uint8_t *mac, const uint8_t *data, int len) {
  if (len != (int)sizeof(PodMsg)) { espNowRxBad++; return; }
  PodMsg m;
  memcpy(&m, data, sizeof(m));
  if (m.magic != BUZZ_MAGIC || m.version != BUZZ_VERSION || m.player >= numPlayers) { espNowRxBad++; return; }
  espNowRxGood++;

  uint8_t p = m.player;
  podLastSeen[p] = millis();
  if (!podMacKnown[p]) {
    memcpy(podMac[p], mac, 6);
    podMacKnown[p] = true;
  } else if (memcmp(podMac[p], mac, 6) != 0) {
    podDuplicate[p] = true; // two pods with the same jumpers
  }

  if (m.type == MSG_BUZZ) {
    BuzzEvent e = { p, m.seq };
    xQueueSend(buzzQueue, &e, 0);
  }
}

// The receive callback's signature changed in version 3 of the ESP32 Arduino core
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
void onPodReceive(const esp_now_recv_info_t *info, const uint8_t *data, int len) { handlePodMessage(info->src_addr, data, len); }
#else
void onPodReceive(const uint8_t *mac, const uint8_t *data, int len) { handlePodMessage(mac, data, len); }
#endif

void startEspNow() {
  buzzQueue = xQueueCreate(32, sizeof(BuzzEvent));
  if (esp_now_init() != ESP_OK) {
    Serial.println("   ERROR: ESP-NOW failed to start – the pods won't work");
    return;
  }
  esp_now_register_recv_cb(onPodReceive);

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, broadcastAddr, 6);
  peer.channel = 0; // the channel the box's Wi-Fi is on
  peer.ifidx   = (WiFi.getMode() == WIFI_STA) ? WIFI_IF_STA : WIFI_IF_AP;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) Serial.println("   ERROR: could not add the broadcast peer");
  Serial.printf("   ESP-NOW ready on channel %u\n", radioChannel);
}

// Buzzes are handled in the order they arrived: the first eligible one wins
void handlePodBuzzes() {
  BuzzEvent e;
  while (xQueueReceive(buzzQueue, &e, 0) == pdTRUE) {
    podAckPending = true;                       // confirm it, even if it's a repeat
    if (e.seq == lastBuzzSeq[e.player]) continue; // the same press sent again
    lastBuzzSeq[e.player] = e.seq;

    // No lock-out time after a ruling is needed: a pod only sends a buzz when its
    // button goes down, so a button that is still held can't buzz again.
    if (playerWhoBuzzed == -1 && playerActive[e.player]) {
      playerBuzzed(e.player);
    }
  }
}

bool podOnline(int i) {
  uint32_t seen = podLastSeen[i];
  return seen != 0 && millis() - seen < podTimeoutMs;
}

void checkPodsOnline() {
  for (int i = 0; i < numPlayers; i++) {
    bool online = podOnline(i);
    if (online != podWasOnline[i]) {
      podWasOnline[i] = online;
      Serial.printf("%s pod %s\n", colourNames[i], online ? "connected" : "lost (no signal)");
    }
    if (podDuplicate[i]) {
      podDuplicate[i] = false;
      Serial.printf("WARNING: two pods are set to %s – check the player-ID jumpers\n", colourNames[i]);
    }
  }

  // Radio status every 5 s while any pod is missing, to help find connection problems
  bool allOnline = true;
  for (int i = 0; i < numPlayers; i++) if (!podOnline(i)) allOnline = false;
  if (!allOnline && millis() - lastRadioReportMs >= 5000) {
    lastRadioReportMs = millis();
    Serial.printf("Radio: channel %u, pod messages received %lu, other ESP-NOW messages %lu, online:",
                  radioChannel, (unsigned long)espNowRxGood, (unsigned long)espNowRxBad);
    for (int i = 0; i < numPlayers; i++) Serial.printf(" %s=%s", colourNames[i], podOnline(i) ? "yes" : "no");
    Serial.println();
  }
}

// Which pod LEDs should be on: only the player who buzzed, otherwise everyone who can buzz
uint8_t podLights() {
  uint8_t bits = 0;
  for (int i = 0; i < numPlayers; i++) {
    bool on = (playerWhoBuzzed >= 0) ? (i == playerWhoBuzzed) : playerActive[i];
    if (on) bits |= (1 << i);
  }
  return bits;
}

// Broadcast the light state straight away when it changes or a buzz needs confirming,
// and every podStateEveryMs anyway so pods that missed a message catch up
void sendPodState() {
  uint8_t lights = podLights();
  unsigned long now = millis();
  if (lights == lastLightsSent && !podAckPending && now - lastPodStateMs < podStateEveryMs) return;

  HubMsg m;
  m.magic   = BUZZ_MAGIC;
  m.version = BUZZ_VERSION;
  m.type    = MSG_STATE;
  m.lights  = lights;
  m.channel = radioChannel;
  for (int i = 0; i < numPlayers; i++) m.ackSeq[i] = lastBuzzSeq[i];
  esp_now_send(broadcastAddr, (const uint8_t *)&m, sizeof(m));

  lastLightsSent = lights;
  podAckPending  = false;
  lastPodStateMs = now;
}

// ---------------- GAME LOGIC ----------------
void playerBuzzed(int i) {
  Serial.printf("Player %d (%s) buzzed in\n", i + 1, displayName(i).c_str());
  player.playSpecified(playerSound[i]);
  playerWhoBuzzed = i;
  showBuzzedMessage(i); // the pod lights update from loop() -> sendPodState()
}

void judgeAnswer(bool isAnswerCorrect) {
  if (playerWhoBuzzed == -1) return;

  if (isAnswerCorrect) {
    player.playSpecified(sfxCorrect);
    playerScore[playerWhoBuzzed]++;
    Serial.println("CORRECT. Reactivating all players");
    reactivateAll();
  } else {
    player.playSpecified(sfxIncorrect);
    playerScore[playerWhoBuzzed]--;
    Serial.printf("INCORRECT. Deactivating player %d\n", playerWhoBuzzed + 1);
    deactivatePlayer(playerWhoBuzzed);
  }

  playerWhoBuzzed = -1;
  updateScoreDisplay();
}

void reactivateAll() {
  for (int i = 0; i < numPlayers; i++) activatePlayer(i);
}

void deactivatePlayer(int p) { playerActive[p] = false; }
void activatePlayer(int p)   { playerActive[p] = true;  }

// ---------------- DISPLAY ----------------
void updateScoreDisplay() {
  // Serial output
  char buffer[12];
  Serial.print("Player ");
  for (int i = 0; i < numPlayers; i++) {
    snprintf(buffer, sizeof(buffer), "%5d", i + 1);
    Serial.print(buffer);
  }
  Serial.println();
  Serial.print("Score  ");
  for (int i = 0; i < numPlayers; i++) {
    snprintf(buffer, sizeof(buffer), "%5d", playerScore[i]);
    Serial.print(buffer);
  }
  Serial.println();

  // LCD: 4 characters per player
  // Line 1: "Rd  Yw  Bl  Gr  "   Line 2: scores
  const char* initials[numPlayers] = {"Rd", "Yw", "Bl", "Gr"}; // up to 4 characters each
  char line[lcdColumns + 1];
  for (int i = 0; i < numPlayers; i++) {
    snprintf(line + i * 4, 5, "%-4s", initials[i]); // text padded to 4 columns
  }
  lcd.setCursor(0, 0);
  lcd.print(line);
  for (int i = 0; i < numPlayers; i++) {
    snprintf(line + i * 4, 5, "%-4d", playerScore[i]);
  }
  lcd.setCursor(0, 1);
  lcd.print(line);
}

void showBuzzedMessage(int playerIndex) {
  char line[lcdColumns + 1];
  snprintf(line, sizeof(line), "%-6s BUZZED!  ", colourNames[playerIndex]); // padded to 16
  lcd.setCursor(0, 0);
  lcd.print(line);
  lcd.setCursor(0, 1);
  lcd.print("Correct or wrong");
}

// ---------------- WIFI ----------------
void startWiFi() {
  IPAddress ip;
  bool joined = false;

  if (USE_HOME_WIFI) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(HOME_SSID, HOME_PASS);
    Serial.print("Connecting to WiFi");
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
      delay(250);
      Serial.print(".");
    }
    Serial.println();
    joined = (WiFi.status() == WL_CONNECTED);
    if (joined) {
      ip = WiFi.localIP();
      radioChannel = WiFi.channel(); // ESP-NOW has to use the router's channel
      WiFi.setSleep(false);          // keep the radio awake so no pod message is missed
      Serial.printf("Joined home Wi-Fi on channel %u\n", radioChannel);
    }
  }

  if (!joined) {
    step("8a WiFi.mode(WIFI_AP)");
    if (USE_HOME_WIFI) WiFi.disconnect(true); // stop the failed home Wi-Fi attempt
    WiFi.mode(WIFI_AP);
    step("8b WiFi.softAP");
    WiFi.softAP(AP_SSID, AP_PASS, AP_CHANNEL);
    WiFi.setSleep(false);
    radioChannel = AP_CHANNEL;
    ip = WiFi.softAPIP();
    Serial.printf("Access point \"%s\" started\n", AP_SSID);
  }

  step("8c Starting mDNS");
  if (MDNS.begin(MDNS_NAME)) {
    MDNS.addService("http", "tcp", 80);
  }

  Serial.print("Scoreboard: http://");
  Serial.println(ip);

  // Show the address on the LCD for a few seconds
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(joined ? "Open in browser:" : "WiFi Buzzer-Game");
  lcd.setCursor(0, 1);
  lcd.print(ip.toString());
  delay(4000);
  lcd.clear();
}

// ---------------- PLAYER NAMES ----------------
// Name shown for a player: the custom name, or the colour if none is set
String displayName(int i) {
  return playerNames[i].length() ? playerNames[i] : String(colourNames[i]);
}

// Keep names safe to put straight into JSON: drop quotes, backslashes and
// control characters, trim spaces, and cut to maxNameBytes without splitting
// a multi-byte UTF-8 character.
String cleanName(const String &in) {
  String out;
  for (size_t k = 0; k < in.length(); k++) {
    uint8_t c = (uint8_t)in[k];
    if (c < 32 || c == 127 || c == '"' || c == '\\') continue;
    out += (char)c;
  }
  out.trim();
  if (out.length() > maxNameBytes) {
    size_t cut = maxNameBytes;
    while (cut > 0 && (((uint8_t)out[cut]) & 0xC0) == 0x80) cut--; // back up to a character boundary
    out = out.substring(0, cut);
    out.trim();
  }
  return out;
}

// Keep a sound number in the range the DY player has files for
uint8_t cleanSound(long n) {
  return (n >= 1 && n <= maxSoundFile) ? (uint8_t)n : defaultBuzzSound;
}

void loadPlayers() {
  prefs.begin("buzzer", true); // read-only
  for (int i = 0; i < numPlayers; i++) {
    String key = "name" + String(i);
    playerNames[i] = cleanName(prefs.getString(key.c_str(), ""));
    key = "snd" + String(i);
    playerSound[i] = cleanSound(prefs.getUChar(key.c_str(), defaultBuzzSound));
  }
  prefs.end();
}

void savePlayers() {
  prefs.begin("buzzer", false);
  for (int i = 0; i < numPlayers; i++) {
    String key = "name" + String(i);
    prefs.putString(key.c_str(), playerNames[i]);
    key = "snd" + String(i);
    prefs.putUChar(key.c_str(), playerSound[i]);
  }
  prefs.end();
}

// ---------------- WEB SERVER ----------------
void sendState() {
  String json;
  json.reserve(256);
  json += "{\"scores\":[";
  for (int i = 0; i < numPlayers; i++) { if (i) json += ','; json += playerScore[i]; }
  json += "],\"active\":[";
  for (int i = 0; i < numPlayers; i++) { if (i) json += ','; json += playerActive[i] ? "true" : "false"; }
  json += "],\"buzzed\":";
  json += playerWhoBuzzed;
  json += ",\"names\":[";
  for (int i = 0; i < numPlayers; i++) {
    if (i) json += ',';
    json += '"'; json += playerNames[i]; json += '"'; // already cleaned, safe for JSON
  }
  json += "],\"sounds\":[";
  for (int i = 0; i < numPlayers; i++) { if (i) json += ','; json += playerSound[i]; }
  json += "],\"online\":[";
  for (int i = 0; i < numPlayers; i++) { if (i) json += ','; json += podOnline(i) ? "true" : "false"; }
  json += "],\"maxSound\":";
  json += maxSoundFile;
  json += "}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

void handlePlayers() {
  bool changed = false;
  for (int i = 0; i < numPlayers; i++) {
    String field = "n" + String(i);
    if (server.hasArg(field)) {
      String n = cleanName(server.arg(field));
      if (n != playerNames[i]) { playerNames[i] = n; changed = true; }
    }
    field = "s" + String(i);
    if (server.hasArg(field)) {
      uint8_t snd = cleanSound(server.arg(field).toInt());
      if (snd != playerSound[i]) { playerSound[i] = snd; changed = true; }
    }
  }
  if (changed) {
    savePlayers();
    Serial.print("Players: ");
    for (int i = 0; i < numPlayers; i++) {
      Serial.printf("%s (sound %u)%s", displayName(i).c_str(), playerSound[i], i < numPlayers - 1 ? ", " : "\n");
    }
  }
  sendState();
}

void setupWebServer() {
  server.on("/", HTTP_GET, []() {
    server.send_P(200, "text/html", INDEX_HTML);
  });

  server.on("/state", HTTP_GET, sendState);

  // Host controls from the web page
  server.on("/correct", HTTP_POST, []() {
    judgeAnswer(true);
    sendState();
  });
  server.on("/wrong", HTTP_POST, []() {
    judgeAnswer(false);
    sendState();
  });
  server.on("/reopen", HTTP_POST, []() {
    reactivateAll();
    updateScoreDisplay();
    sendState();
  });
  // Set player names and buzzer sounds: POST form fields n0..n3 (empty = use the colour)
  // and s0..s3 (sound file numbers). /names is the older address, kept so it still works.
  server.on("/players", HTTP_POST, handlePlayers);
  server.on("/names",   HTTP_POST, handlePlayers);

  // Play one sound file on the DY player so the host can hear it: POST f=<file number>
  server.on("/play", HTTP_POST, []() {
    long f = server.arg("f").toInt();
    if (f >= 1 && f <= maxSoundFile) {
      player.playSpecified((uint16_t)f);
      Serial.printf("Preview sound %ld\n", f);
    }
    sendState();
  });

  server.on("/resetscores", HTTP_POST, []() {
    for (int i = 0; i < numPlayers; i++) playerScore[i] = 0;
    reactivateAll();
    playerWhoBuzzed = -1;
    updateScoreDisplay();
    sendState();
  });

  server.onNotFound([]() { server.send(404, "text/plain", "Not found"); });
  server.begin();
}
