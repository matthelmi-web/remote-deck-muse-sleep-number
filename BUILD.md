# Build and installation

Use an ESP-IDF 6.0.3 shell with the ESP32-S3 toolchain. The target is the Waveshare ESP32-S3-Touch-AMOLED-2.16 with 16 MB flash and 8 MB octal PSRAM. Other displays and partition maps need separate ports.

## Check the release

From the repository root with Python 3.11 or later and esptool 5 installed, run the following commands.

```sh
python -m pip install "esptool>=5,<6"
python verify.py
```

The verifier checks SHA-256, the ESP32-S3 image descriptors, the slot sizes, both offsets and the RSA signatures. It never opens a serial port. The [manifest](firmware.json) and [partition map](partitions_muse.csv) are available for manual review.

## Update a compatible board

Use stable USB power. Close any active bed adjustment, voice capture or serial monitor. Make a private full backup and verify your partition layout first. Only proceed if the board already boots a compatible Muse system with the same two app slots and accepts these development-signed images.

Replace **PORT** with your serial device. These commands are for a provisioned device without hardware secure boot or flash encryption. Stop if the chip, security state or layout differs. Never use a force flag.

```sh
python -m esptool --chip esp32s3 --port PORT read-flash 0 0x1000000 private-backup.bin
```

Store the backup outside the repository. It contains private state. Compare its partition table at `0x10000` with the CSV before writing. After confirming a match, update just the app that needs replacing or write both with the following command.

```sh
python -m esptool --chip esp32s3 --port PORT write-flash 0x20000 muse-gadget.bin 0x420000 remote-deck.bin
python -m esptool --chip esp32s3 --port PORT verify-flash 0x20000 muse-gadget.bin 0x420000 remote-deck.bin
```

Restart the board normally after verification. The existing OTA selection decides which app starts. This procedure leaves device-specific data in place. Never erase the entire flash as part of this update.

## Build from source

Extract [hybrid-source.zip](hybrid-source.zip). It includes two projects, `remote-deck/` and `muse/esp32/`. The Muse tree includes the ESP32 portion of revision `71246d01aa4c1290273d78946af3cca5c65efc35`, shared sources, the applied tts8 patch, the local avatar override and the release dependency lock. The root Deck project uses relative paths for its LVGL fix and signing key. No private key is packaged.

For a local development build, generate a signing key once in a private directory. Place a private copy named `dev_signing_key.pem` in each project root. Never commit the key. Personal keys change the application signature. Check your bootloader and trust configuration before attempting to use a locally signed build.

```sh
python -m espsecure generate-signing-key --version 2 dev_signing_key.pem
```

From `remote-deck/` run the following.

```sh
idf.py -DIDF_TARGET=esp32s3 build
```

From `muse/esp32/` run the following.

```sh
idf.py -DIDF_TARGET=esp32s3 -DPROJECT_VER=1.0.0+g71246d01.tts8 -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.amoled216-tts" build
```

The build produces `build/ag-codex-remote.bin` and `build/muse-gadget.bin` in the respective projects. Local builds can differ with toolchains, timestamps and signing keys. The packaged binaries are the verified original artifacts. The repackaged source has not been rebuilt from a clean checkout.

## Offline tests

With a C11 compiler on PATH, run the following from the Deck project. Set `CC` to your compiler executable if needed. The tests use simulated responses and send no commands to a physical bed.

```sh
python test_fuzion.py
python test_transport.py
```

See [pc/README.md](pc/README.md) for Windows companion tests and local setup.
