## Philips SW700M/SW750M replacement board for Venice 6.5

Spotify Connect on the Philips SW700/SW750M no longer works because the built-in Spotify SDK (eSDK) is outdated and no longer meets Spotify's current security and server requirements.
Because Philips (Gibson Innovations) stopped support and firmware updates for this older Spotify Multiroom line years ago, this can no longer be recovered from a software perspective.

 ![Philips SW700M PCB](https://github.com/ajvdw/ReVenice/blob/main/media/philips_sw750m_pcb.png)

### What exactly is going on

- Outdated SDK & certificates. The SW700M/SW750M uses an older Wi-Fi audio module with a built-in Spotify eSDK that works with outdated authentication and TLS security protocols. New Spotify servers refuse these connections.

- No firmware updates available. Philips is not releasing new firmware for the SW750M to update the SDK. A factory reset or reinstalling the SpeakerSet app will not fix this.

- Limited hardware alternatives. Built as a pure Spotify Connect speaker, the SW750M does not have built-in Bluetooth, AirPlay or a standard 3.5mm AUX input to directly connect an external source

 ![Venice 6.5 board](https://raw.githubusercontent.com/ajvdw/ReVenice/refs/heads/main/media/venice_6.5_module.png)

### Save from the bin?

The goal of the project is to create a replacement board for the Venice 6.5 module.
Repurposing the Philips Spotify Connect speaker as a Bluetooth A2DP speaker, FIRST ATTEMPT (untested)

Work In Progress


### Power-Up & Reset Sequence

The TAS5717 requires a strict hardware reset sequence before it will respond to I2C commands:
1. Hold both /PDN and /RESET LOW while power rails (PVDD speaker supply and DVDD/AVDD 3.3 V) stabilize.
2. Pull /PDN HIGH and wait at least 10 ms.
3. Pull /RESET HIGH and wait at least 15 ms before sending the first I2C command.

### Minimal I2C Initialization Sequence

By default, the TAS5717 boots into a muted/shutdown state. Once MCLK, SCLK, and LRCLK are running cleanly from your Bluetooth receiver, send the following sequence over I2C (assuming 7-bit address 0x2A):

Step	Register	Value	Purpose
1. Trim Oscillator	0x1B	0x00	Required factory oscillator trim command (wait ~50 ms after writing).
2. Serial Data Format	0x04	0x05	Sets standard 16-bit I2S format (use 0x03 for 24-bit I2S).
3. System Control 2	0x05	0x00	Exits all-channel shutdown so the PWM output stage turns on.
4. Soft Mute	0x06	0x00	Unmutes channels 1 and 2.
5. Channel 1 Volume	0x08	0x00C0	Sets Left channel volume (2-byte register; 0x0000 is +24 dB, 0x00C0 is 0 dB, 0x03FF is mute).
6. Channel 2 Volume	0x09	0x00C0	Sets Right channel volume (0x00C0 = 0 dB).
7. Master Volume	0x07	0x00C0	Sets Master volume (0x00C0 = 0 dB). Adjust this register dynamically for AVRCP Bluetooth volume control.

(Note: Registers 0x07, 0x08, and 0x09 on the TAS5717 are 16-bit / 2-byte registers—write the MSB first, then the LSB).

