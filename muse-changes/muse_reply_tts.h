#pragma once
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
void muse_reply_tts_register(void);
bool muse_reply_tts_command(const char *line);
bool muse_reply_tts_start(const char *text);
size_t muse_reply_tts_read(void *out, size_t bytes);
bool muse_reply_tts_finished(void);
bool muse_reply_tts_failed(void);
void muse_reply_tts_cancel(void);
#ifdef __cplusplus
}
#endif
