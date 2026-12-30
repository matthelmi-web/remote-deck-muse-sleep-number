# Muse source changes

The [full source archive](../hybrid-source.zip) preserves the ESP-IDF project layout. This directory groups the files specific to the hybrid for easy review. The [patch](../muse-tts8.patch) applies to the pinned [Muse SDK revision](https://github.com/meta/muse-gadget-sdk/commit/71246d01aa4c1290273d78946af3cca5c65efc35). The avatar is a separate source override. See [build instructions](../BUILD.md).

| File | Path from SDK root |
|---|---|
| [CMakeLists.txt](CMakeLists.txt) | `esp32/components/muse/CMakeLists.txt` |
| [board_waveshare_s3_216.c](board_waveshare_s3_216.c) | `esp32/components/muse/boards/board_waveshare_s3_216.c` |
| [muse_app.c](muse_app.c) | `esp32/components/muse/muse_app.c` |
| [muse_chat_session.cpp](muse_chat_session.cpp) | `esp32/components/muse/muse_chat_session.cpp` |
| [muse_home.c](muse_home.c) | `esp32/components/muse/muse_home.c` |
| [muse_input.c](muse_input.c) | `esp32/components/muse/muse_input.c` |
| [muse_reply_tts.cpp](muse_reply_tts.cpp) | `esp32/components/muse/muse_reply_tts.cpp` |
| [muse_reply_tts.h](muse_reply_tts.h) | `esp32/components/muse/muse_reply_tts.h` |
| [muse_settings_ui.c](muse_settings_ui.c) | `esp32/components/muse/muse_settings_ui.c` |
| [muse_voice.c](muse_voice.c) | `esp32/components/muse/muse_voice.c` |
| [sdkconfig.amoled216-tts](sdkconfig.amoled216-tts) | `esp32/devices/sdkconfig.amoled216-tts` |
| [ota.c](ota.c) | `esp32/main/ota.c` |
| [muse_pixel.c](muse_pixel.c) | `esp32/components/muse/avatar/muse_pixel.c` |
