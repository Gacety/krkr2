#ifndef KRKR2_EMBED_H
#define KRKR2_EMBED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KRKR2_EMBED_ABI_VERSION 1u

#if defined(_WIN32)
#if defined(KRKR2_EMBED_BUILDING)
#define KRKR2_EMBED_API __declspec(dllexport)
#else
#define KRKR2_EMBED_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define KRKR2_EMBED_API __attribute__((visibility("default")))
#else
#define KRKR2_EMBED_API
#endif

typedef struct Krkr2EmbedSession Krkr2EmbedSession;

typedef enum Krkr2EmbedInputKind {
    KRKR2_EMBED_INPUT_POINTER_MOVE = 1,
    KRKR2_EMBED_INPUT_POINTER_DOWN = 2,
    KRKR2_EMBED_INPUT_POINTER_UP = 3,
    KRKR2_EMBED_INPUT_KEY_DOWN = 4,
    KRKR2_EMBED_INPUT_KEY_UP = 5,
    KRKR2_EMBED_INPUT_WHEEL = 6,
    KRKR2_EMBED_INPUT_FOCUS = 7,
    KRKR2_EMBED_INPUT_POINTER_LEAVE = 8
} Krkr2EmbedInputKind;

typedef struct Krkr2EmbedConfig {
    uint32_t struct_size;
    const char *game_target;
    const char *save_dir;
    const char *log_dir;
    const char *user_language;
    const char *default_font;
    bool force_default_font;
    bool mute_audio;
} Krkr2EmbedConfig;

typedef struct Krkr2EmbedStepResult {
    uint32_t struct_size;
    bool has_new_frame;
    bool done;
    bool audio_active;
    int32_t exit_code;
    int64_t next_wakeup_ms;
} Krkr2EmbedStepResult;

typedef struct Krkr2EmbedFrame {
    const uint8_t *rgba;
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
} Krkr2EmbedFrame;

KRKR2_EMBED_API uint32_t krkr2_embed_abi_version(void);

KRKR2_EMBED_API Krkr2EmbedSession *krkr2_embed_create(
    const Krkr2EmbedConfig *config, char *err_buf, size_t err_cap);

KRKR2_EMBED_API int32_t krkr2_embed_step(
    Krkr2EmbedSession *session, uint64_t game_time_ms,
    Krkr2EmbedStepResult *out_result, char *err_buf, size_t err_cap);

KRKR2_EMBED_API int32_t krkr2_embed_send_input(
    Krkr2EmbedSession *session, int32_t kind, int32_t x, int32_t y,
    int32_t button_or_key, int32_t delta_or_shift);

KRKR2_EMBED_API int32_t krkr2_embed_set_paused(
    Krkr2EmbedSession *session, bool paused);

KRKR2_EMBED_API int32_t krkr2_embed_request_close(
    Krkr2EmbedSession *session);

KRKR2_EMBED_API bool krkr2_embed_take_frame(
    Krkr2EmbedSession *session, Krkr2EmbedFrame *out_frame);

KRKR2_EMBED_API void krkr2_embed_destroy(
    Krkr2EmbedSession *session);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* KRKR2_EMBED_H */
