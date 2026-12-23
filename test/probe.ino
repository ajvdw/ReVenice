// Venice 6.5 replacement - bring-up probe for Raspberry Pi Pico W (RP2040)
// Core: Earle Philhower's arduino-pico. Board: "Raspberry Pi Pico W". USB Stack: default (Pico SDK).
// Serial monitor at 115200, line ending: newline.
//
// All pin functions are based on service manuals 
// Safety: every GPIO starts as a high-Z input; outputs are enabled only by command.
// Power the Pico W from USB while testing; do not connect host power.
// The host will put 3.3V on VSYS, USB will usually win the rail and can push current back into your VSYS.

#include <Wire.h>
#include <I2S.h>
#include <math.h>

struct Pin { const char* name; int gpio; const char* hdr; };

// Outputs the Pico may drive (header pin in the last column)
const Pin OUTS[] = {
  {"pdn",     12, "17 PWR_DOWN"},
  {"mutespk", 13, "19 MUTE_SPK"},
  {"pwren",   14, "45 IR_REMOTE (power enable?)"},
  {"ledr",    15, "23 RED_LED"},
  {"ledg",    16, "24 GREEN_LED"},
};
// Inputs (the RP2040 ADC is on GP26..28 only)
const Pin INS[] = {
  {"adc1", 26, "52 GP_ADC1"},
  {"adc2", 27, "49 GP_ADC2"},
  {"adc0", 28, "50 GP_ADC0"},
};

const int P_SDA = 4, P_SCL = 5;                                   // header 22 / 21 (I2C0)
const int P_MCLK = 8, P_DATA = 9, P_BCLK = 10;                    // LRCLK is BCLK+1 = GP11 (header 10)
const int FS = 48000;

I2S i2s(OUTPUT);
bool i2sUp = false;
bool toneOn = false;
float toneHz = 1000, toneAmp = 0.05f, phase = 0;

void startI2S() {
  if (i2sUp) return;
  i2s.setBCLK(P_BCLK);          // LRCLK = GP11 (BCLK + 1)
  i2s.setDATA(P_DATA);
  i2s.setMCLK(P_MCLK);          // any pin
  i2s.setMCLKmult(256);         // MCLK = 256 x fs (multiples of 64 only)
  i2s.setBitsPerSample(32);     // 64 x fs bit clock
  i2s.setFrequency(FS);
  i2sUp = i2s.begin();
  Serial.println(i2sUp ? "I2S + MCLK on" : "I2S begin() failed");
}

void stopI2S() {
  if (!i2sUp) return;
  toneOn = false;
  i2s.end();
  i2sUp = false;
}

const Pin* findOut(const String& n) {
  for (auto& p : OUTS) if (n == p.name) return &p;
  return nullptr;
}

void snapshot() {
  analogReadResolution(12);
  Serial.println("--- inputs ---");
  for (auto& p : INS) {
    int raw = analogRead(p.gpio);
    Serial.printf("%-5s GP%-2d hdr %-12s raw %4d  ~%4d mV\n", p.name, p.gpio, p.hdr, raw, raw * 3300 / 4095);
  }
}

void i2cScan() {
  Serial.println("I2C scan (7-bit):");
  int n = 0;
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) { Serial.printf("  found 0x%02X\n", a); n++; }
  }
  Serial.printf("%d device(s). TAS5717 is expected at 0x2A or 0x2B (8-bit 0x54/0x56).\n", n);
}

void i2cRead(uint8_t addr, uint8_t reg, int n) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) { Serial.println("no ACK"); return; }
  Wire.requestFrom((int)addr, n);
  Serial.printf("reg 0x%02X:", reg);
  while (Wire.available()) Serial.printf(" %02X", Wire.read());
  Serial.println();
}

void zall() {
  toneOn = false;
  for (auto& p : OUTS) pinMode(p.gpio, INPUT);
}

void help() {
  Serial.println(
    "commands:\n"
    "  mon                    read button-ladder ADC pins\n"
    "  out <name> <0|1|z>     drive output (z = high-Z). names: pdn mutespk pwren ledr ledg\n"
    "  scan                   I2C scan\n"
    "  r <addr> <reg> [n]     I2C read, hex (addr is 7-bit)\n"
    "  w <addr> <reg> <b..>   I2C write, hex bytes\n"
    "  i2s on|off             start/stop I2S + MCLK\n"
    "  tone <hz> <amp%>       sine on both channels (start low, e.g. 2%)\n"
    "  stop                   stop tone\n"
    "  zall                   all outputs high-Z");
}

void setup() {
  Serial.begin(115200);
  zall();
  Wire.setSDA(P_SDA);
  Wire.setSCL(P_SCL);
  Wire.begin();
  Wire.setClock(100000);
  Serial.println("\nVenice Pico W probe ready");
  help();
}

// The tone is generated in the main loop; write32() blocks until the DMA buffer has room.
void pumpTone() {
  if (!toneOn || !i2sUp) return;
  float inc = 2.0f * M_PI * toneHz / FS;
  for (int i = 0; i < 64; i++) {
    int32_t s = (int32_t)(sinf(phase) * toneAmp * 2147483647.0f);
    i2s.write32(s, s);
    phase += inc;
    if (phase > 2.0f * M_PI) phase -= 2.0f * M_PI;
  }
}

void handleLine(String line) {
  line.trim();
  if (!line.length()) return;
  char cmd[16] = {0}, a[16] = {0}, b[16] = {0};
  int n = sscanf(line.c_str(), "%15s %15s %15s", cmd, a, b);
  String c = cmd;

  if (c == "help") help();
  else if (c == "mon") snapshot();
  else if (c == "scan") i2cScan();
  else if (c == "zall") zall();
  else if (c == "stop") toneOn = false;
  else if (c == "out" && n == 3) {
    const Pin* p = findOut(a);
    if (!p) { Serial.println("unknown output"); return; }
    if (b[0] == 'z') pinMode(p->gpio, INPUT);
    else { pinMode(p->gpio, OUTPUT); digitalWrite(p->gpio, b[0] == '1'); }
    Serial.printf("%s (GP%d, hdr %s) -> %s\n", p->name, p->gpio, p->hdr, b);
  }
  else if (c == "r") {
    unsigned ad, rg, cnt = 1;
    if (sscanf(line.c_str(), "r %x %x %u", &ad, &rg, &cnt) >= 2) i2cRead(ad, rg, cnt);
  }
  else if (c == "w") {
    char* s = (char*)line.c_str() + 1;
    unsigned vals[16]; int k = 0; char* tok = strtok(s, " ");
    while (tok && k < 16) { vals[k++] = strtoul(tok, NULL, 16); tok = strtok(NULL, " "); }
    if (k < 3) { Serial.println("w <addr> <reg> <bytes>"); return; }
    Wire.beginTransmission(vals[0]);
    for (int i = 1; i < k; i++) Wire.write(vals[i]);
    Serial.printf("write -> %s\n", Wire.endTransmission() == 0 ? "ACK" : "NACK");
  }
  else if (c == "i2s") {
    if (String(a) == "on") startI2S(); else { stopI2S(); Serial.println("I2S off"); }
  }
  else if (c == "tone") {
    float hz = atof(a), amp = atof(b) / 100.0f;
    if (hz < 20 || amp <= 0 || amp > 0.5) { Serial.println("tone <20..20000> <0..50>"); return; }
    startI2S();
    toneHz = hz; toneAmp = amp; toneOn = true;
    Serial.printf("tone %.0f Hz at %.0f%%\n", hz, amp * 100);
  }
  else Serial.println("?");
}

void loop() {
  if (Serial.available()) handleLine(Serial.readStringUntil('\n'));
  pumpTone();
}
