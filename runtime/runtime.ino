// Philips SW750M replacement board - Bluetooth A2DP speaker runtime, FIRST ATTEMPT (untested)
// Raspberry Pi Pico W + arduino-pico core (Earle Philhower). Board: "Raspberry Pi Pico W".
//
// Signal chain: phone --A2DP--> Pico W --I2S (PIO, with MCLK)--> TAS5717 (I2C-controlled).
//
// EVERYTHING marked UNVERIFIED comes from service manuals (Venice 6.5 pin names)
// or from guesses. Run probe.ino first and fix the constants in the CONFIG block.
// The A2DP calls follow the library's own A2DPSink example; the TAS5717 register facts come
// from TI's TAS5717/19 datasheet (SLOS655).

#include <Wire.h>
#include <I2S.h>
#include <BluetoothAudio.h>
#include <btstack.h>
#include <math.h>

// ============================== CONFIG ==============================
// Pins (see venice_picow_pin_map.csv)
const uint8_t P_SDA = 4, P_SCL = 5;                  // header 22 / 21
const uint8_t P_MCLK = 8, P_DATA = 9, P_BCLK = 10;   // LRCLK = GP11 (BCLK+1)
const uint8_t P_PDN = 12, P_MUTE = 13, P_PWREN = 14; // header 17 / 19 / 45
const uint8_t P_LED_R = 15, P_LED_G = 16;            // header 23 / 24
const uint8_t P_BTN1 = 26, P_BTN2 = 27, P_BTN0 = 28; // header 52 / 49 (ADC ladders)

// Polarities - ALL UNVERIFIED (verify with the probe sketch)
const int PWREN_ON = HIGH;      // pin 45: enables the amp rail (as on the Roberts)
const int PDN_RELEASE = HIGH;   // TAS5717 PDN is active-low; host may invert it
const int SPK_UNMUTE = HIGH;    // pin 19
const int LED_ON = HIGH;        // LEDs may be active-low on the host

// Loudest allowed output at 100 % volume, in dB relative to 0 dB. START LOW and raise carefully.
const float VOL_CEIL_DB = -30.0f;
// Speaker/driver safety: seconds of silence before the amp is powered down
const uint32_t IDLE_OFF_MS = 60000;

// Button ladders: measure with the probe's "mon" command and fill in mV windows (lo..hi).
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
volatile int phoneVolPct = -1;

enum AmpState { AMP_OFF, AMP_STARTING, AMP_ON };
AmpState amp = AMP_OFF;
uint8_t ampAddr = 0;
uint32_t ampT0 = 0, lastActive = 0;
int volPct = 30;               // current volume, 0..100

// ---------------- callbacks (run in the Bluetooth context: no blocking calls here) ----------------
void volumeCB(void*, int pct) { phoneVolPct = pct; }
void connectCB(void*, bool c) { connected = c; playbackChanged = true; }
void playbackCB(void*, A2DPSink::PlaybackStatus s) { status = s; playbackChanged = true; }
void trackCB(void *param) {  (void) param;  Serial.println("Track skipped / changed"); }

static uint16_t my_avrcp_cid = 0;
static btstack_packet_callback_registration_t avrcp_cb;

void custom_avrcp_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    if (packet_type != HCI_EVENT_PACKET) return;
    if (hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META) return;

    if (packet[2] == AVRCP_SUBEVENT_CONNECTION_ESTABLISHED) {
        if (avrcp_subevent_connection_established_get_status(packet) == ERROR_CODE_SUCCESS) {
            my_avrcp_cid = avrcp_subevent_connection_established_get_avrcp_cid(packet);
        }
    } else if (packet[2] == AVRCP_SUBEVENT_CONNECTION_RELEASED) {
        my_avrcp_cid = 0;
    }
}

void skipNext() {
    BluetoothLock b; // lock while in scope
    if (my_avrcp_cid) avrcp_controller_forward(my_avrcp_cid);   
}

void skipPrevious() {
    BluetoothLock b; // lock while in scope
    if (my_avrcp_cid) avrcp_controller_backward(my_avrcp_cid);
}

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

void ampConfigure() {                     // step 2: after I2S (MCLK etc.) has been running >= 400 ms
  if (!ampFind()) { Serial.println("amp: NO I2C ACK at 0x2A/0x2B - check pins/PDN polarity"); amp = AMP_OFF; ampPinsSafe(); return; }
  uint8_t id = 0, err = 0;
  ampRead(0x01, &id); ampRead(0x02, &err);
  Serial.printf("amp: found at 0x%02X, id 0x%02X, error status 0x%02X\n", ampAddr, id, err);
  uint8_t mute[2] = { 0x03, 0xFF };
  ampWrite(0x07, mute, 2);                // master volume muted while configuring (also the default)
  uint8_t v = 0x00;                       // exit all-channel shutdown (default 0x40; bit position: VERIFY in datasheet)
  ampWrite(0x05, &v, 1);
  delay(50);
  amp = AMP_ON;
  ampSetVolume(volPct);
  digitalWrite(P_MUTE, SPK_UNMUTE);
  Serial.printf("amp: on, volume %d%%\n", volPct);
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
    case A_NEXT:   skipNext(); Serial.println("next track\n"); break;
    case A_PREV:   skipPrevious(); Serial.println("previous track\n"); break;
    default: break;
  }
  lastActive = millis();
}

// ---------------- LEDs ----------------
void updateLeds() {
  uint32_t t = millis();
  bool g = false, r = false, pi = (t / 250) % 2;
  
  if (!connected)                        r = (t / 500) % 2;          // waiting: red blink
  else if (status == A2DPSink::PLAYING)  g = true;                   // playing: green solid
  else                                   g = (t / 1000) % 2;         // connected idle: green slow blink
  pinMode(P_LED_R, OUTPUT); digitalWrite(P_LED_R, r ? LED_ON : !LED_ON);
  pinMode(P_LED_G, OUTPUT); digitalWrite(P_LED_G, g ? LED_ON : !LED_ON);

  cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, r);
}

// ---------------- serial helper ----------------
void serialCmd() {
  String s = Serial.readStringUntil('\n'); s.trim();
  if (s == "mon") {
    analogReadResolution(12);
    Serial.printf("btn1 %d mV, btn2 %d mV\n", readMv(P_BTN1), readMv(P_BTN2));
  } else if (s.startsWith("v ")) { volPct = constrain(s.substring(2).toInt(), 0, 100); ampSetVolume(volPct); Serial.printf("vol %d%%\n", volPct); }
  else if (s == "amp on")  { if (amp == AMP_OFF) ampPowerUp(); }
  else if (s == "amp off") { ampPowerDown(); }
  else if( s == "avrcp" ) { Serial.print("avrcp handler "); if( my_avrcp_cid == 0) Serial.print("not "); Serial.println("installed"); }
  else if (s == "prev") { skipPrevious(); }
  else if (s == "next") { skipNext(); }
  else if (s == "regs" && amp == AMP_ON) {
    for (uint8_t r = 0; r <= 6; r++) { uint8_t v; if (ampRead(r, &v)) Serial.printf("0x%02X = 0x%02X\n", r, v); }
  } else Serial.println("cmds: mon | v <0-100> | prev | next | amp on|off | avrcp | regs");
}

void setup() {
  Serial.begin(115200);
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
  a2dp.begin();

  { // install handler
    BluetoothLock b; // lock while in scope
    avrcp_cb.callback = &custom_avrcp_handler;
    hci_add_event_handler(&avrcp_cb);
  }
    
  Serial.println("Bluetooth speaker ready - pair from your phone");
}

void loop() {
  if (Serial.available()) serialCmd();

  Action a = pollButtons();
  if (a != A_NONE) doAction(a);

  // phone volume (AVRCP) -> amp
  if (phoneVolPct >= 0) { volPct = phoneVolPct; phoneVolPct = -1; ampSetVolume(volPct); lastActive = millis(); }

  if (playbackChanged) {
    playbackChanged = false;
    Serial.printf("connected=%d status=%d\n", (int)connected, (int)status);
    lastActive = millis();
    if (status == A2DPSink::PLAYING && amp == AMP_OFF) ampPowerUp();
  }

  // power-up step 2: give the I2S clocks time to run, then configure over I2C
  if (amp == AMP_STARTING && millis() - ampT0 > 400)
  {
    ampConfigure();
  }

  // idle power-down
  if (amp == AMP_ON && status != A2DPSink::PLAYING && millis() - lastActive > IDLE_OFF_MS) ampPowerDown();

  updateLeds();
}
