# Windows companion

The PC bridge provides desktop alerts, voice input and the optional Sleep Number fallback. Direct Bluetooth uses the Waveshare radio. For desktop features use a trusted private network and a Windows user account you control.

## Setup

From this folder in a Windows terminal with Python 3.11 or later, run the following.

```powershell
python -m pip install -r requirements.txt
python voice_relay.py --setup
python sleep_number_setup.pyw
```

The setup window lets you choose a dual-side bed. Windows DPAPI protects the saved sleep account for the current user. Skip that window if the PC bed fallback is unnecessary. The pinned asyncsleepiq wheel in `vendor/` is checked by hash before loading.

With the Waveshare running Muse tts8, connect it over USB. Replace **COM7** with the board's actual port. The setup helper checks for the Muse speech console before sending the local trust certificate, address and token over USB.

```powershell
python configure_usb.py --port COM7
python remote_deck_bridge.py --no-vibestick
```

Run `python voice_relay.py` in a second terminal for the optional speech relay. Keep the Windows session awake. Permit only trusted local clients on TCP 18765 for speech and TCP/UDP 18766 for bridge access and discovery. Do not forward these ports to the internet. Use TLS. The bridge can control desktop apps, paste and submit text, and send bed commands. Keep the credentials in `.secrets/` private.

## Data flow

- The bridge reads local Codex and Antigravity event metadata for response and decision alerts. Dismissing a notice does not approve an action.
- PC bed requests use Sleep Number's online service. Direct Bluetooth reads and adjustments use the selected pump. Verify both paths select the same bed before applying changes.
- Speech synthesis can send reply text to external voice providers. Voice input can use external transcription providers when configured. Review configuration and privacy requirements before use.

Run the isolated tests in this folder with `python -m unittest discover`. The tests use fake data and local test servers.
