# Remote Deck + Muse

A pocket remote for the **Waveshare ESP32-S3-Touch-AMOLED-2.16**. Switch between a voice-enabled Muse gadget and a touch deck for Sleep Number, Codex and Antigravity. The two apps share one 16 MB board. Each has its own 4 MiB slot.

[Download the source snapshot](hybrid-source.zip) · [Build and installation](BUILD.md) · [Release checksums](SHA256SUMS)

## Firmware

| App | Signed application | Slot | Flash offset |
| --- | --- | --- | --- |
| Remote Deck 1.4.2 | [remote-deck.bin](remote-deck.bin) | ota_1 | `0x420000` |
| Muse 1.0.0+g71246d01.tts8 | [muse-gadget.bin](muse-gadget.bin) | ota_0 | `0x20000` |

**These images require an existing compatible Muse installation.** Check the [partition map](partitions_muse.csv) and back up the board before writing. Keep the bootloader, partition table, OTA selection and private settings in place. Never flash either file at address zero. This release does not provision a blank board.

In Muse, open **Settings → Remote Deck**. On the Deck, tap **Muse OS** twice to switch back. Select **BED** to open the firmness controls.

## Bed control

1. Close the Sleep Number mobile app. Stay near the pump. Tap **Find bed** if no pump has been selected.
2. Verify the six displayed characters match your bed. If **Read bed** appears, tap it to reuse an existing bond. Otherwise hold the pump's Pair button until its indicator blinks, release it, and tap **Pair bed**. The pump and FlexFit button have [different indicator colors](https://support.sleepnumber.com/hc/en-us/articles/360000163334-Connect-Your-Sleep-Number-Smart-Bed-to-Wi-Fi).
3. Check both readings against the phone app before making a change. Use **−5** or **+5**, review the target and tap **Apply** on one side. The Deck rechecks the readings after 16 seconds.

The Bluetooth path targets the Fuzion service. The optional PC bridge can read the selected bed when Bluetooth is out of range. The status line identifies the active connection. A failed adjustment is never automatically replayed through the other connection. Check the phone app before retrying an unconfirmed change.

## What has been tested

| Check | Result |
| --- | --- |
| Remote Deck 1.4.2 on the Waveshare 2.16 | USB flash verified, boot confirmed, Muse slot preserved |
| PC bridge | Both sides read successfully through the out-of-range fallback |
| Direct Bluetooth | Bond recorded. Protocol and simulated transport tests passed. Live two-sided readings near the pump still need confirmation |
| Physical adjustments | No changes sent during verification |

## Source

- [Deck firmware](main/main.c) covers the display, voice input, desktop controls and dual boot. The [Bluetooth client](main/bed_ble.h), [protocol](main/fuzion_protocol.h) and [BED screen](main/bed_ui.h) handle the pump.
- [Muse changes](muse-changes/README.md) and [upstream patch](muse-tts8.patch) cover speech, the board and boot switching. The source snapshot contains the patched Muse ESP32 tree and its shared dependencies.
- [Windows companion](pc/README.md) provides the optional PC fallback, speech relay and desktop alerts. A decision alert never approves a choice.
- [Firmware metadata](firmware.json) records exact versions, lengths, hashes and slot offsets. Use [verify.py](verify.py) to check both applications.

## Privacy and licensing

Both images are signed with a **shared development key**. The included public key checks compatibility with that key. It does not establish an exclusive publisher identity. Use your own signing key for independent builds. Keep full flash backups, network credentials, personal certificates, bed accounts and Bluetooth bonds private.

The firmware and bridge can use external speech services. Text or recorded speech may leave the device depending on the selected feature. Review [the companion setup](pc/README.md) before enabling desktop control.

This is an independent project. The [Muse SDK](https://github.com/meta/muse-gadget-sdk/tree/71246d01aa4c1290273d78946af3cca5c65efc35) is distributed under [Apache 2.0](LICENSE-Muse.txt). The [Fuzion reference](https://github.com/giladfr/SleepNumberRemote/tree/5517cac0d8ce3a46e2a22d8da9a8e89bcb891b96) and [asyncsleepiq](pc/vendor/LICENSE-asyncsleepiq.txt) carry their respective MIT notices. See [NOTICE.txt](NOTICE.txt) and the license files in the source snapshot. Third-party artwork, names and marks remain with their respective owners. No separate license to those assets is granted here.
