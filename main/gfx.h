#pragma once

#include <esp_websocket_client.h>
#include <stddef.h>

#include "beep.h"

int gfx_initialize(const char* img_url);
void gfx_set_websocket_handle(esp_websocket_client_handle_t ws_handle);
int gfx_update(void* webp, size_t len, int32_t dwell_secs);
int gfx_update_with_sound(void* webp, size_t len, int32_t dwell_secs,
                          const char* sound, uint8_t volume);
int gfx_get_loaded_counter(void);
bool gfx_has_queued_image(void);
#ifdef BOARD_HAS_SPEAKER
void gfx_set_pending_sound(const char* sound, uint8_t volume);
bool gfx_set_pending_sound_if_queued(const char* sound, uint8_t volume);
#endif
int gfx_display_asset(const char* asset_type);
void gfx_display_text(const char* text, int x, int y, uint8_t r, uint8_t g,
                      uint8_t b, int scale);
void gfx_stop(void);
void gfx_start(void);
void gfx_shutdown(void);
/** Subtle fetch/connect error dot at (0,0); shown on each animation frame. */
void gfx_set_error_indicator(bool show);
