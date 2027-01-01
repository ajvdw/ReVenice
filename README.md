# ReVenice

**A replacement controller and audio interface for Philips SW700M/SW750M speakers**

ReVenice aims to recover a speaker that uses the Philips Venice 6.5 Wi-Fi audio module and replace its obsolete Spotify implementation with Bluetooth A2DP playback.

> [!WARNING]
> This project is **work in progress and untested**. Hardware pin mappings, control polarities, ADC button thresholds, and amplifier behavior are not fully verified. Test with low volume and USB power first. The speaker does NOT contain exposed mains, high-current amplifier rails or lithium-battery circuitry; work by someone with suitable electronics experience.

<p>
  <img src="media/philips_sw750m_pcb.png" alt="Philips SW750M PCB" width="48%">
  <img src="media/venice_6.5_module.png" alt="Venice 6.5 audio module" width="48%">
</p>

## Motivation

The Philips SW700M/SW750M line uses an older Wi-Fi module with Spotify's eSDK. Modern Spotify servers no longer accept the module's outdated authentication and TLS behavior, and Philips/Gibson Innovations has not published firmware updates for the affected line.

A factory reset or reinstalling the Philips SpeakerSet application cannot update the eSDK. This project therefore replaces the Venice 6.5 module rather than attempting to patch the speaker's original software stack.

The intended signal chain is:

```text
Phone
  -> Bluetooth A2DP
  -> Raspberry Pi Pico W
  -> I2S/MCLK
  -> TAS5717 stereo amplifier
  -> existing speaker drivers
```

## Project status

- Replacement PCB schematic and Gerber/BOM files are included.
- A hardware bring-up and I2C/I2S probe is included.
- A Bluetooth runtime for the Pico W is included.
- The firmware is not considered validated and may require hardware-specific corrections.
- Original product pin names and many GPIO polarities have not been verified against the final hardware.

## Hardware

The prototype controller is a Raspberry Pi Pico W. It communicates with the TAS5717 over I2C and receives Bluetooth audio through the Pico W's A2DP implementation, then sends I2S to the amplifier.

| Function | Pico GPIO | 60P Header | Notes |
|---|---:|---|---|
| 3V3 | VSYS | 1 | Power from VCC via an N5817 Schottky diode to prevent backfeed |
| GND | GND | 3 | Ground |
| I2C SDA | GP4 | 22 | TAS5717 control, 4k7 pullup, 100ohm to TAS5717 pin |
| I2C SCL | GP5 | 21 | TAS5717 control, 4k7 pullup, 100ohm to TAS5717 pin |
| I2S MCLK | GP8 | 9 | 256 x sample rate, 70ohm to TAS5717 pin MCLK |
| I2S DATA | GP9 | 11  | TAS5717, 80ohm to TAS5717 pin SDI |
| I2S BCLK | GP10 | 12 | 64 x sample rate in the probe, 80ohm to TAS5717 pin SCLK |
| I2S LRCLK | GP11 | 10 | BCLK + 1 in firmware, 80ohm to TAS5717 pin LRCLK |
| Amplifier /PDN | GP12 | 17 | TAS5717 control, 3k3 to TAS5717 pin |
|  | GP13 | 19 |  |
| Amplifier /RESET |  | 16 | TAS5717 control, 3k3 to TAS5717 pin |
|  | GP15 | 23 |  |
|  | GP16 | 24 |  |
| Red /LED | | 48 | Frontpanel led, anode 330ohm to 3V3 |
| Amber /LED | | 42 | Frontpanel led, anode 330ohm to 3V3 |
| Green bright /LED | GP14 | 45 | Frontpanel led, anode 330ohm to 3V3 |
| Green /LED | | 46 | Frontpanel led, anode 330ohm to 3V3 |
| Amber /LED | | 25 | Backpanel led, anode 330ohm to 3V3 |
| Green /LED | | 14 | Backpanel led, anode 330ohm to 3V3 |
| ADC1 | GP26 | 52 | Keypad Pause(5k6 to GND), Vol-(30k to GND), Vol+(17k to GND),  Need 10k pullup |
| ADC2 | GP27 | 49 | Keypad Next(10k to GND), Prev(5k6 to GND),  Need 10k pullup |
| ADC0 | GP28 | 50 | Keypad WPS(3k7 to GND), Setup(1k8 to GND), Need 10k pullup |

The runtime attempts to find the TAS5717 at I2C addresses `0x2A` and `0x2B`. It writes control, volume, mute, and loudness registers and reads status/error registers.

The speaker's existing 3.3 V, amplifier supply, reset/PDN behavior, clocks, and button ladders must be measured before operating outside the bring-up procedure below.

## Repository layout

| Path | Contents |
|---|---|
| [`runtime/runtime.ino`](runtime/runtime.ino) | Main Pico W Bluetooth A2DP runtime |
| [`test/test.ino`](test/test.ino) | Interactive GPIO, ADC, I2C, I2S, and tone probe |
| [`schematic/revenice_v01.pdf`](schematic/revenice_v01.pdf) | Replacement-board schematic |
| [`gerber/revenice_2026-12-22a.zip`](gerber/revenice_2026-12-22a.zip) | Gerber export |
| [`gerber/BOM_ReVenice_2026-12-28.csv`](gerber/BOM_ReVenice_2026-12-28.csv) | Board bill of materials |
| [`datasheet/Venice-6-5_PB_FS0152-6.pdf`](datasheet/Venice-6-5_PB_FS0152-6.pdf) | Supplied Venice 6.5 module reference |
| [`datasheet/pinout_venice 6.5_in_situ (not philips).png`](<datasheet/pinout_venice 6.5_in_situ (not philips).png>) | Venice 6.5 in-situ pinout image |
| [`datasheet/tas5717.pdf`](datasheet/tas5717.pdf) | TAS5717 reference datasheet |

## Firmware requirements

Both sketches require:

- Arduino IDE or Arduino CLI
- Board support for **Raspberry Pi Pico W**
- The [arduino-pico core by Earle Philhower](https://github.com/earlephilhower/arduino-pico)
- The bundled **I2S** library
- The bundled **BluetoothAudio** library

The Bluetooth runtime additionally uses the arduino-pico A2DP sink classes. The library documentation is available in the [Bluetooth Audio A2DP documentation](https://arduino-pico.readthedocs.io/en/latest/a2dp.html).

Select the board as **Raspberry Pi Pico W** and compile with the Pico W USB serial stack.

## Bring-up procedure

Use the probe sketch before installing the runtime.

1. **Remove mains and amplifier power.** Start by powering the Pico W only through USB.
2. Open [`test/test.ino`](test/test.ino) in Arduino IDE and upload it to the Pico W.
3. Open the serial monitor at `115200` baud.
4. Verify no host output is being driven unexpectedly; the probe starts all candidate outputs as high-impedance.
5. Run `mon` to measure the original button ladders.
6. Run `scan` to verify TAS5717 I2C devices.
7. Use `out <name> <0|1|z>` only while the amplifier and speaker power paths are understood.
8. Use `i2s on`, then `tone 1000 2` only after confirming the audio and amplifier power setup.
9. Stop with `stop` or `zall`, and disconnect amplifier power before reconnecting or changing hardware.

The probe accepts these serial commands:

```text
mon                         Read GP26/GP27/GP28 ADC values
out <name> <0|1|z>          Drive or high-Z candidate outputs
scan                        Scan for I2C devices
r <addr> <reg> [n]          Read TAS5717 registers
w <addr> <reg> <b..>        Write TAS5717 register bytes
i2s on|off                  Start or stop I2S and MCLK
tone <hz> <amp%>            Generate a low-level sine on both channels
stop                        Stop the tone
zall                        Set all candidate outputs high-Z
```

## Runtime

After bring-up, upload [`runtime/runtime.ino`](runtime/runtime.ino).

The runtime names the Bluetooth A2DP device **Philips SW750M**, handles play/pause and track changes, exposes volume, switches bass and treble loudness steps, mirrors connection state on LEDs, and powers down the amplifier after 60 seconds of inactivity.

Its runtime serial commands are:

```text
mon                         Read button-ladder voltages
state                       Show connection, playback, amplifier, and volume state
v <0-100>                   Set volume
play | pause | next | prev  Control playback
amp on | amp off            Control amplifier power
regs                        Read core TAS5717 control registers
dump                        Read a broad register snapshot
bass [0-2]                  Set bass loudness step
treble [0-2]                Set treble loudness step
flat                        Disable bass and treble loudness steps
```

Before normal use, update the placeholder values in the runtime `CONFIG` block:

- `PWREN_ON`, `PDN_RELEASE`, `SPK_UNMUTE`, and `LED_ON`
- `VOL_CEIL_DB`
- The button ADC windows in `BTNS`
- Any verified TAS5717 startup, clock, and mute sequence

The TAS5717 startup implementation waits for I2S clocks, writes its control registers, enables the PWM output, applies volume, and releases soft mute. The source includes register reads and error reporting to aid bring-up.

## TAS5717 notes

The TAS5717 implementation uses:

- 7-bit I2C addresses `0x2A` or `0x2B`
- 16-bit I2S by default, or 24-bit I2S for a 48/64 x sample-rate clock
- MCLK at 256 times the sample rate
- Master volume register `0x07`
- Channel 1 and 2 volume registers `0x08` and `0x09`
- A restricted default volume ceiling in the runtime
- Two shelving biquads per channel for bass and treble loudness

The supplied [TAS5717 datasheet](datasheet/tas5717.pdf) is the primary register reference.

## PCB manufacturing

The [Gerber archive](gerber/revenice_2026-12-22a.zip) and [BOM](gerber/BOM_ReVenice_2026-12-28.csv) are included for reproduction and review. The [schematic](schematic/revenice_v01.pdf) documents the replacement board.

Verify footprint, connector, voltage, polarity, thermal, and isolation details against the actual host speaker before fabricating or assembling a board.

## Contributing

Hardware and firmware changes should include:

- The measured GPIO or register evidence behind the change
- Updated schematic, Gerber, and BOM files when the PCB changes
- Serial output or an oscilloscope/I2C trace for amplifier or clock changes
- A clear statement of which hardware revision and speaker model were tested

## References

- [arduino-pico core](https://github.com/earlephilhower/arduino-pico)
- [arduino-pico A2DP documentation](https://arduino-pico.readthedocs.io/en/latest/a2dp.html)
- [BluetoothAudio library source](https://github.com/earlephilhower/arduino-pico/tree/master/libraries/BluetoothAudio)
- [Raspberry Pi Pico W](https://www.raspberrypi.com/products/raspberry-pi-pico/)
- [Venice 6.5 module reference](datasheet/Venice-6-5_PB_FS0152-6.pdf)
- [Venice 6.5 pinout image](<datasheet/pinout_venice 6.5_in_situ (not philips).png>)
- [TAS5717 datasheet](datasheet/tas5717.pdf)
