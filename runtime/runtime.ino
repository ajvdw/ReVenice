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
// Loudness: the SETUP button cycles the BASS boost, the WPS button cycles the TREBLE boost.
// The amp boots flat (step 0) and nothing is saved. Boosts are shelving filters in the amp's DSP;
// a channel-volume cut (ratio x the larger boost) keeps headroom so the boost does not clip.
const float BASS_STEPS_DB[]   = { 0, 4, 8 };     // low shelf at LOUD_BASS_HZ
const float TREBLE_STEPS_DB[] = { 0, 2, 4 };     // high shelf at LOUD_TREBLE_HZ
const float LOUD_BASS_HZ = 120.0f, LOUD_TREBLE_HZ = 8000.0f;
const float HEADROOM_RATIO = 0.75f;
const float EQ_FS = 48000.0f;   // sample rate the filters are designed for (44.1 kHz shifts the corners ~8 %)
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
const uint8_t BASS_N = sizeof(BASS_STEPS_DB) / sizeof(BASS_STEPS_DB[0]);
const uint8_t TREBLE_N = sizeof(TREBLE_STEPS_DB) / sizeof(TREBLE_STEPS_DB[0]);
uint8_t bassStep = 0, trebleStep = 0;   // current loudness steps (boot = flat)
uint32_t loudShowT0 = 0;                // LED feedback start time (0 = not showing)
uint8_t loudShowWhich = 0;              // 0 = bass, 1 = treble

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

// ---------------- loudness: two shelving biquads per channel ----------------
// RBJ shelf design, normalised a0 = 1. The TAS5717 stores a1 and a2 NEGATED (TI E2E TAS5717 biquad thread):
// H(z) = (b0 + b1 z^-1 + b2 z^-2) / (1 - a1' z^-1 - a2' z^-2), coefficients in 3.23 format, order b0 b1 b2 a1' a2'.
void shelfCoefs(bool high, float f0, float gainDb, float fs, float c[5]) {
  if (fabsf(gainDb) < 0.01f) { c[0] = 1; c[1] = c[2] = c[3] = c[4] = 0; return; }   // all-pass (flat)
  float A = powf(10.0f, gainDb / 40.0f);
  float w0 = 2.0f * (float)M_PI * f0 / fs, cw = cosf(w0), sw = sinf(w0);
  float alpha = sw / (2.0f * 0.70710678f);
  float sA = sqrtf(A);
  float b0, b1, b2, a0, a1, a2;
  if (!high) {
    b0 = A * ((A + 1) - (A - 1) * cw + 2 * sA * alpha);
    b1 = 2 * A * ((A - 1) - (A + 1) * cw);
    b2 = A * ((A + 1) - (A - 1) * cw - 2 * sA * alpha);
    a0 = (A + 1) + (A - 1) * cw + 2 * sA * alpha;
    a1 = -2 * ((A - 1) + (A + 1) * cw);
    a2 = (A + 1) + (A - 1) * cw - 2 * sA * alpha;
  } else {
    b0 = A * ((A + 1) + (A - 1) * cw + 2 * sA * alpha);
    b1 = -2 * A * ((A - 1) + (A + 1) * cw);
    b2 = A * ((A + 1) + (A - 1) * cw - 2 * sA * alpha);
    a0 = (A + 1) - (A - 1) * cw + 2 * sA * alpha;
    a1 = 2 * ((A - 1) - (A + 1) * cw);
    a2 = (A + 1) - (A - 1) * cw - 2 * sA * alpha;
  }
  c[0] = b0 / a0; c[1] = b1 / a0; c[2] = b2 / a0; c[3] = -a1 / a0; c[4] = -a2 / a0;
}

uint32_t to323(float x) {                 // 26-bit two's complement, 3.23 fixed point (1.0 = 0x00800000)
  int32_t v = (int32_t)lroundf(x * 8388608.0f);
  return (uint32_t)v & 0x03FFFFFFu;
}

// A biquad is written as ONE I2C transaction: register + 20 bytes. The amp discards incomplete writes,
// so the data is read back and compared.
bool ampWriteBiquad(uint8_t reg, const float c[5]) {
  for (int i = 0; i < 5; i++) if (fabsf(c[i]) >= 3.99f) { Serial.println("biquad coefficient out of range"); return false; }
  uint8_t buf[20], rb[20];
  for (int i = 0; i < 5; i++) {
    uint32_t w = to323(c[i]);
    buf[4 * i] = w >> 24; buf[4 * i + 1] = w >> 16; buf[4 * i + 2] = w >> 8; buf[4 * i + 3] = w;
  }
  if (!ampWrite(reg, buf, 20)) return false;
  Wire.beginTransmission(ampAddr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((int)ampAddr, 20) != 20) return false;
  for (int i = 0; i < 20; i++) rb[i] = Wire.read();
  return memcmp(buf, rb, 20) == 0;
}

// Channel 1/2 biquad 0 = low shelf (0x26 / 0x30), biquad 1 = high shelf (0x27 / 0x31);
// channel volumes 0x08 / 0x09 carry the headroom cut.
bool ampWriteLoudnessRegs() {
  float bassDb = BASS_STEPS_DB[bassStep], trebleDb = TREBLE_STEPS_DB[trebleStep];
  float headroomDb = HEADROOM_RATIO * fmaxf(bassDb, trebleDb);
  float lo[5], hi[5];
  shelfCoefs(false, LOUD_BASS_HZ, bassDb, EQ_FS, lo);
  shelfCoefs(true, LOUD_TREBLE_HZ, trebleDb, EQ_FS, hi);
  bool ok = true;
  ok = ampWriteBiquad(0x26, lo) && ok;
  ok = ampWriteBiquad(0x30, lo) && ok;
  ok = ampWriteBiquad(0x27, hi) && ok;
  ok = ampWriteBiquad(0x31, hi) && ok;
  uint16_t cv = 0x00C0 + (uint16_t)lroundf(headroomDb * 8.0f);
  uint8_t b[2] = { (uint8_t)(cv >> 8), (uint8_t)(cv & 0xFF) };
  ampWrite(0x08, b, 2);
  ampWrite(0x09, b, 2);
  return ok;
}

// While playing: ramp the master volume down, swap the coefficients, ramp back up (avoids clicks).
void ampApplyLoudness() {
  if (amp != AMP_ON) return;
  const uint8_t mute[2] = { 0x03, 0xFF };
  ampWrite(0x07, mute, 2);
  delay(60);                               // default volume slew is ~43 ms
  bool ok = ampWriteLoudnessRegs();
  ampSetVolume(volPct);
  if (!ok) Serial.println("loudness: biquad write/verify FAILED");
}

void loudnessChanged(uint8_t which) {
  loudShowWhich = which;
  loudShowT0 = millis() | 1;
  float bassDb = BASS_STEPS_DB[bassStep], trebleDb = TREBLE_STEPS_DB[trebleStep];
  Serial.printf("loudness: bass %+.0f dB, treble %+.0f dB, headroom -%.1f dB%s\n", bassDb, trebleDb,
                HEADROOM_RATIO * fmaxf(bassDb, trebleDb), amp == AMP_ON ? "" : " (applied at next power-up)");
  ampApplyLoudness();
}
void setBass(uint8_t step)   { bassStep = step % BASS_N;     loudnessChanged(0); }
void setTreble(uint8_t step) { trebleStep = step % TREBLE_N; loudnessChanged(1); }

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
  if (!ampWriteLoudnessRegs()) Serial.println("amp: loudness biquad write/verify FAILED");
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
    case A_SETUP:  setBass(bassStep + 1); break;          // Setup button: bass loudness
    case A_WPS:    setTreble(trebleStep + 1); break;      // WPS button: treble loudness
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
  if (loudShowT0) {                       // after a change: n pulses (bass slow, treble fast), green; red once = flat
    uint32_t dt = millis() - loudShowT0;
    if (dt > 1700) loudShowT0 = 0;
    else {
      uint8_t step = loudShowWhich ? trebleStep : bassStep;
      uint16_t period = loudShowWhich ? 200 : 400;
      uint8_t n = step ? step : 1;
      bool on = (dt % period) < period / 2 && (dt / period) < n;
      g = step && on; r = !step && on;
    }
  }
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
  else if (s == "bass")    { setBass(bassStep + 1); }
  else if (s.startsWith("bass "))   { setBass(s.substring(5).toInt()); }
  else if (s == "treble")  { setTreble(trebleStep + 1); }
  else if (s.startsWith("treble ")) { setTreble(s.substring(7).toInt()); }
  else if (s == "flat")    { bassStep = 0; trebleStep = 0; loudnessChanged(0); }
  else if (s == "regs" && amp == AMP_ON) {
    for (uint8_t r = 0; r <= 6; r++) { uint8_t v; if (ampRead(r, &v)) Serial.printf("0x%02X = 0x%02X\n", r, v); }
  } else Serial.println("cmds: mon | state | v <0-100> | play | pause | next | prev | amp on|off | regs | dump | bass [0-2] | treble [0-2] | flat");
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
