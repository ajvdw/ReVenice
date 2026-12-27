// Philips SW750M replacement board - Bluetooth A2DP speaker runtime (untested, fixed skip handling)
// Raspberry Pi Pico W + arduino-pico core (Earle Philhower). Board: "Raspberry Pi Pico W".
//
// Signal chain: phone --A2DP--> Pico W --I2S (PIO, with MCLK)--> TAS5717 (I2C-controlled).
//
// Track skipping uses the library's own a2dp.forward() / a2dp.backward().
// This sketch also uses a2dp.onTrackChanged(), which is not in the stock library.
//
// EVERYTHING marked UNVERIFIED comes from service manuals (Venice 6.5 pin names) or guesses.
// Run the probe sketch first and fix the constants in the CONFIG block.

#include <Wire.h>
#include <I2S.h>
#include <BluetoothAudio.h>
#include <math.h>

// ============================== CONFIG ==============================
// Pins (see venice_picow_pin_map.csv)
const uint8_t P_SDA = 4, P_SCL = 5;                  // header 22 / 21
const uint8_t P_MCLK = 8, P_DATA = 9, P_BCLK = 10;   // LRCLK = GP11 (BCLK+1)
const uint8_t P_PDN = 12, P_MUTE = 13, P_PWREN = 14; // header 17 / 19 / 45
const uint8_t P_LED_R = 15, P_LED_G = 16;            // header 23 / 24
const uint8_t P_BTN1 = 26, P_BTN2 = 27, P_BTN0 = 28; // header 52 / 49 / 50 (ADC ladders)

// Polarities - ALL UNVERIFIED (verify with the probe sketch)
const int PWREN_ON = HIGH;      // pin 45: enables the amp rail (as on the Roberts)
const int PDN_RELEASE = HIGH;   // TAS5717 PDN is active-low; host may invert it
const int SPK_UNMUTE = HIGH;    // pin 19
const int LED_ON = HIGH;        // LEDs may be active-low on the host

// Loudest allowed output at 100 % volume, in dB relative to 0 dB. START LOW and raise carefully.
const float VOL_CEIL_DB = -30.0f;
// TAS5717 serial data format register 0x04: 0x03 = I2S 16-bit (matches the library's 16-bit stream),
// 0x05 = I2S 24-bit (chip default, needs a 48 or 64 x fs bit clock).
const uint8_t AMP_SDI_FORMAT = 0x03;
// Seconds of silence before the amp is powered down
const uint32_t IDLE_OFF_MS = 60000;

// Button ladders: measure with the "mon" command and fill in mV windows (lo..hi).
// lo = hi = -1 means "unused". The values below are PLACEHOLDERS.
enum Action { A_NONE, A_SETUP, A_WPS, A_PLAYPAUSE, A_VOLUP, A_VOLDN, A_NEXT, A_PREV };
struct Btn { uint8_t pin; int lo, hi; Action act; const char* name; };
Btn BTNS[] = {
  { P_BTN0, -1, -1, A_SETUP,     "setup" },
  { P_BTN0, -1, -1, A_WPS,       "wps" },
  { P_BTN1, -1, -1, A_PLAYPAUSE, "play/pause" },
  { P_BTN1, -1, -1, A_NEXT,      "next" },
  { P_BTN1, -1, -1, A_PREV,      "previous" },
  { P_BTN2, -1, -1, A_VOLUP,     "vol+" },
  { P_BTN2, -1, -1, A_VOLDN,     "vol-" },
};
// ====================================================================

I2S i2s(OUTPUT);
A2DPSink a2dp;

volatile A2DPSink::PlaybackStatus status = A2DPSink::STOPPED;
volatile bool connected = false;
volatile bool playbackChanged = false;
volatile bool trackChanged = false;
volatile int phoneVolPct = -1;

enum AmpState { AMP_OFF, AMP_STARTING, AMP_ON };
AmpState amp = AMP_OFF;
uint8_t ampAddr = 0;
uint32_t ampT0 = 0, lastActive = 0;
int volPct = 30;               // current volume, 0..100

// ---------------- callbacks (Bluetooth context: set flags only, no blocking calls) ----------------
void volumeCB(void*, int pct) { phoneVolPct = pct; }
void connectCB(void*, bool c) { connected = c; playbackChanged = true; }
void playbackCB(void*, A2DPSink::PlaybackStatus s) { status = s; playbackChanged = true; }
void trackCB(void*) { trackChanged = true; }

// ---------------- track skipping (the library owns the AVRCP connection id) ----------------
void skipNext()     { a2dp.forward();  Serial.println("next track"); }
void skipPrevious() { a2dp.backward(); Serial.println("previous track"); }

// ---------------- TAS5717 ----------------
bool ampWrite(uint8_t reg, const uint8_t* d, uint8_t n) {
  Wire.beginTransmission(ampAddr);
  Wire.write(reg);
  Wire.write(d, n);
  return Wire.endTransmission() == 0;
}

bool ampRead(uint8_t reg, uint8_t* v) {
  Wire.beginTransmission(ampAddr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((int)ampAddr, 1) != 1) return false;
  *v = Wire.read();
  return true;
}

bool ampFind() {
  const uint8_t cand[2] = { 0x2A, 0x2B };   // 7-bit forms of TI's 0x54 / 0x56
  for (uint8_t a : cand) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) { ampAddr = a; return true; }
  }
  return false;
}

// Master volume register 0x07: 2 bytes, 0.125 dB steps, 0x00C0 = 0 dB, 0x03FF = mute (datasheet).
uint16_t volReg(int pct) {
  if (pct <= 0) return 0x03FF;
  float db = VOL_CEIL_DB - (100 - pct) * 0.5f;          // 100 % -> ceiling, -0.5 dB per percent
  int v = 0x00C0 + (int)lroundf(-db * 8.0f);
  if (v < 0) v = 0;
  if (v > 0x03FE) v = 0x03FE;
  return (uint16_t)v;
}

void ampSetVolume(int pct) {
  if (amp != AMP_ON) return;
  uint16_t r = volReg(pct);
  uint8_t b[2] = { (uint8_t)(r >> 8), (uint8_t)(r & 0xFF) };
  ampWrite(0x07, b, 2);
}

void ampPinsSafe() {
  pinMode(P_PWREN, OUTPUT); digitalWrite(P_PWREN, !PWREN_ON);
  pinMode(P_PDN, OUTPUT);   digitalWrite(P_PDN, !PDN_RELEASE);
  pinMode(P_MUTE, OUTPUT);  digitalWrite(P_MUTE, !SPK_UNMUTE);
}

void ampPowerUp() {                       // step 1: rail + PDN. Clocks must run before step 2.
  digitalWrite(P_PWREN, PWREN_ON);
  delay(100);
  digitalWrite(P_PDN, PDN_RELEASE);
  ampT0 = millis();
  amp = AMP_STARTING;
  Serial.println("amp: powered, waiting for clocks");
}

// Decode the (sticky) error status register 0x02 per the datasheet
void printAmpErrors(uint8_t e) {
  if (!e) { Serial.println("  errors: none"); return; }
  Serial.printf("  errors 0x%02X:", e);
  if (e & 0x80) Serial.print(" MCLK");
  if (e & 0x40) Serial.print(" PLL-autolock");
  if (e & 0x20) Serial.print(" SCLK");
  if (e & 0x10) Serial.print(" LRCLK");
  if (e & 0x08) Serial.print(" frame-slip");
  if (e & 0x04) Serial.print(" clip");
  if (e & 0x02) Serial.print(" OC/OT/OV/UV");
  Serial.println();
}

void ampConfigure() {                     // step 2: after I2S (MCLK etc.) has been running >= 400 ms
  if (!ampFind()) { Serial.println("amp: NO I2C ACK at 0x2A/0x2B - check pins/PDN polarity"); amp = AMP_OFF; ampPinsSafe(); return; }
  uint8_t id = 0, clk = 0, err = 0;
  ampRead(0x01, &id); ampRead(0x00, &clk);
  Serial.printf("amp: found at 0x%02X, id 0x%02X (datasheet default 0xC1), clock status 0x%02X (0x6C = 44.1/48 kHz, MCLK 256 x fs)\n", ampAddr, id, clk);

  // Registers are configured while the amp is in shutdown and muted.
  const uint8_t trim = 0x00;              // 0x1B: select factory oscillator trim (datasheet: must be run after every reset)
  ampWrite(0x1B, &trim, 1);
  const uint8_t sys1 = 0xA0;              // system control 1 (default)
  ampWrite(0x03, &sys1, 1);
  const uint8_t sdi = AMP_SDI_FORMAT;     // serial data format (16-bit I2S)
  ampWrite(0x04, &sdi, 1);
  const uint8_t shut = 0x40;              // 0x05 bit 6 = 1: all-channel shutdown
  ampWrite(0x05, &shut, 1);
  const uint8_t smute = 0x03;             // soft-mute channels 1 and 2
  ampWrite(0x06, &smute, 1);
  const uint8_t mvol[2] = { 0x03, 0xFF }; // master volume: mute
  const uint8_t cvol[2] = { 0x00, 0xC0 }; // channel volumes: 0 dB
  ampWrite(0x07, mvol, 2);
  ampWrite(0x08, cvol, 2);
  ampWrite(0x09, cvol, 2);
  const uint8_t clr = 0x00;               // error bits are sticky: clear them, then read again later
  ampWrite(0x02, &clr, 1);
  delay(10);

  // Go live: leave shutdown (bit 6 = 0), set the volume, then release the soft mute
  const uint8_t run = 0x00, unmute = 0x00;
  ampWrite(0x05, &run, 1);
  delay(50);
  amp = AMP_ON;
  ampSetVolume(volPct);
  ampWrite(0x06, &unmute, 1);
  digitalWrite(P_MUTE, SPK_UNMUTE);
  delay(100);
  uint8_t t = 0;
  ampRead(0x1B, &t); ampRead(0x02, &err);
  Serial.printf("amp: on, volume %d%%, trim register 0x%02X (bit 6 = trim done)\n", volPct, t);
  printAmpErrors(err);
}

// ---- register dump: paste the output to capture the tuning the original firmware loaded ----
void dumpReg(uint8_t reg, uint8_t n) {
  Wire.beginTransmission(ampAddr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) { Serial.printf("0x%02X: no ACK\n", reg); return; }
  if (Wire.requestFrom((int)ampAddr, (int)n) != n) { Serial.printf("0x%02X: short read\n", reg); return; }
  Serial.printf("0x%02X:", reg);
  while (Wire.available()) Serial.printf(" %02X", Wire.read());
  Serial.println();
}

void ampDump() {
  if (!ampFind()) { Serial.println("dump: no amp on I2C"); return; }
  Serial.printf("TAS5717 at 0x%02X\n", ampAddr);
  const uint8_t r1[] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0E, 0x10, 0x11, 0x12, 0x13, 0x14, 0x1A, 0x1B, 0x1C };
  const uint8_t r2[] = { 0x07, 0x08, 0x09 };
  const uint8_t r4[] = { 0x20, 0x21, 0x25, 0x40, 0x43, 0x46, 0x4F, 0x50, 0x56, 0x57, 0x62,
                         0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77 };
  const uint8_t r8[] = { 0x3B, 0x3C, 0x3E, 0x3F, 0x51, 0x52 };
  for (uint8_t r : r1) dumpReg(r, 1);
  for (uint8_t r : r2) dumpReg(r, 2);
  for (uint8_t r : r4) dumpReg(r, 4);
  for (uint8_t r : r8) dumpReg(r, 8);
  for (uint8_t r = 0x26; r <= 0x39; r++) dumpReg(r, 20);     // biquads ch1 0-9, ch2 0-9
  for (uint8_t r = 0x58; r <= 0x5F; r++) dumpReg(r, 20);     // biquads 10/11 and ch3/ch4
  Serial.println("dump done");
}

void ampPowerDown() {
  if (amp == AMP_ON) { uint8_t mute[2] = { 0x03, 0xFF }; ampWrite(0x07, mute, 2); }
  ampPinsSafe();
  amp = AMP_OFF;
  Serial.println("amp: off");
}

// ---------------- buttons ----------------
int readMv(uint8_t pin) { return analogRead(pin) * 3300 / 4095; }

Action pollButtons() {
  static Action stable = A_NONE, candidate = A_NONE;
  static uint8_t count = 0;
  static uint32_t t = 0;
  if (millis() - t < 20) return A_NONE;
  t = millis();
  Action now = A_NONE;
  for (auto& b : BTNS) {
    if (b.lo < 0) continue;
    int mv = readMv(b.pin);
    if (mv >= b.lo && mv <= b.hi) { now = b.act; break; }
  }
  if (now == candidate) { if (count < 255) count++; } else { candidate = now; count = 0; }
  if (count == 2 && candidate != stable) {            // ~60 ms stable
    stable = candidate;
    if (stable != A_NONE) return stable;              // report on press only
  }
  return A_NONE;
}

void doAction(Action a) {
  switch (a) {
    case A_PLAYPAUSE:
      if (status == A2DPSink::PLAYING) a2dp.pause(); else a2dp.play();
      break;
    case A_VOLUP:  volPct = min(100, volPct + 5); ampSetVolume(volPct); Serial.printf("vol %d%%\n", volPct); break;
    case A_VOLDN:  volPct = max(0, volPct - 5);   ampSetVolume(volPct); Serial.printf("vol %d%%\n", volPct); break;
    case A_NEXT:   skipNext(); break;
    case A_PREV:   skipPrevious(); break;
    case A_SETUP:  Serial.println("setup button (not implemented)"); break;
    case A_WPS:    Serial.println("wps button (not implemented)"); break;
    default: break;
  }
  lastActive = millis();
}

// ---------------- LEDs ----------------
void updateLeds() {
  uint32_t t = millis();
  bool g = false, r = false;
  if (!connected)                        r = (t / 500) % 2;          // waiting: red blink
  else if (status == A2DPSink::PLAYING)  g = true;                   // playing: green solid
  else                                   g = (t / 1000) % 2;         // connected idle: green slow blink
  pinMode(P_LED_R, OUTPUT); digitalWrite(P_LED_R, r ? LED_ON : !LED_ON);
  pinMode(P_LED_G, OUTPUT); digitalWrite(P_LED_G, g ? LED_ON : !LED_ON);
  digitalWrite(LED_BUILTIN, r);                                      // on-board LED (CYW43) mirrors "waiting"
}

// ---------------- serial helper ----------------
void serialCmd() {
  String s = Serial.readStringUntil('\n'); s.trim();
  if (s == "mon") {
    analogReadResolution(12);
    Serial.printf("btn0 %d mV, btn1 %d mV, btn2 %d mV\n", readMv(P_BTN0), readMv(P_BTN1), readMv(P_BTN2));
  } else if (s.startsWith("v ")) { volPct = constrain(s.substring(2).toInt(), 0, 100); ampSetVolume(volPct); Serial.printf("vol %d%%\n", volPct); }
  else if (s == "amp on")  { if (amp == AMP_OFF) ampPowerUp(); }
  else if (s == "amp off") { ampPowerDown(); }
  else if (s == "state")   { Serial.printf("connected=%d status=%d amp=%d vol=%d%%\n", (int)connected, (int)status, (int)amp, volPct); }
  else if (s == "next")    { skipNext(); }
  else if (s == "prev")    { skipPrevious(); }
  else if (s == "play")    { a2dp.play(); }
  else if (s == "pause")   { a2dp.pause(); }
  else if (s == "dump")    { ampDump(); }
  else if (s == "regs" && amp == AMP_ON) {
    for (uint8_t r = 0; r <= 6; r++) { uint8_t v; if (ampRead(r, &v)) Serial.printf("0x%02X = 0x%02X\n", r, v); }
  } else Serial.println("cmds: mon | state | v <0-100> | play | pause | next | prev | amp on|off | regs | dump");
}

void setup() {
  Serial.begin(115200);
  pinMode(LED_BUILTIN, OUTPUT);
  ampPinsSafe();
  analogReadResolution(12);

  Wire.setSDA(P_SDA); Wire.setSCL(P_SCL); Wire.begin(); Wire.setClock(100000);

  i2s.setBCLK(P_BCLK);        // LRCLK = BCLK + 1
  i2s.setDATA(P_DATA);
  i2s.setMCLK(P_MCLK);
  i2s.setMCLKmult(256);       // MCLK = 256 x fs. Do NOT call begin(): the A2DP consumer starts I2S.

  a2dp.setName("Philips SW750M");
  a2dp.setConsumer(new BluetoothAudioConsumerI2S(i2s));
  a2dp.onVolume(volumeCB);
  a2dp.onConnect(connectCB);
  a2dp.onPlaybackStatus(playbackCB);
  a2dp.onTrackChanged(trackCB);
  a2dp.begin();               // registers the AVRCP handlers and keeps the connection id itself

  Serial.println("Bluetooth speaker ready - pair from your phone");
}

void loop() {
  if (Serial.available()) serialCmd();

  Action a = pollButtons();
  if (a != A_NONE) doAction(a);

  // phone volume (AVRCP) -> amp
  if (phoneVolPct >= 0) { volPct = phoneVolPct; phoneVolPct = -1; ampSetVolume(volPct); lastActive = millis(); }

  if (trackChanged) { trackChanged = false; Serial.println("Track skipped / changed"); lastActive = millis(); }

  if (playbackChanged) {
    playbackChanged = false;
    Serial.printf("connected=%d status=%d\n", (int)connected, (int)status);
    lastActive = millis();
    if (status == A2DPSink::PLAYING && amp == AMP_OFF) ampPowerUp();
  }

  // power-up step 2: give the I2S clocks time to run, then configure over I2C
  if (amp == AMP_STARTING && millis() - ampT0 > 400) ampConfigure();

  // idle power-down
  if (amp == AMP_ON && status != A2DPSink::PLAYING && millis() - lastActive > IDLE_OFF_MS) ampPowerDown();

  updateLeds();
}
