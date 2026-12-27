## Philips SW700M/SW750M replacement board for Venice 6.5

Spotify Connect on the Philips SW700/SW750M no longer works because the built-in Spotify SDK (eSDK) is outdated and no longer meets Spotify's current security and server requirements.
Because Philips (Gibson Innovations) stopped support and firmware updates for this older Spotify Multiroom line years ago, this can no longer be recovered from a software perspective.

 ![Philips SW700M PCB](https://github.com/ajvdw/ReVenice/blob/main/media/philips_sw750m_pcb.jpg)

### What exactly is going on

- Outdated SDK & certificates. The SW700M/SW750M uses an older Wi-Fi audio module with a built-in Spotify eSDK that works with outdated authentication and TLS security protocols. New Spotify servers refuse these connections.

- No firmware updates available. Philips is not releasing new firmware for the SW750M to update the SDK. A factory reset or reinstalling the SpeakerSet app will not fix this.

- Limited hardware alternatives. Built as a pure Spotify Connect speaker, the SW750M does not have built-in Bluetooth, AirPlay or a standard 3.5mm AUX input to directly connect an external source

 ![Venice 6.5 board](https://raw.githubusercontent.com/ajvdw/ReVenice/refs/heads/main/media/venice_6.5.jpg)

### Save from the bin?

The goal of the project is to create a replacement board for the Venice 6.5 module.
Repurposing the Philips Spotify Connect speaker as a Bluetooth A2DP speaker, FIRST ATTEMPT (untested)

Work In Progress
