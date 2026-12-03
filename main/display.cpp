#include "display.h"

#include <driver/gpio.h>

#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>

#include "font5x7.h"
#include "nvs_settings.h"
#ifdef CONFIG_ESP_WS_CLIENT_TASK_STACK_IN_EXT_RAM
#include <freertos/FreeRTOS.h>
#include <freertos/timers.h>
#endif
#if CONFIG_BOARD_TIDBYT_GEN2
#define R1 5
#define G1 23
#define BL1 4
#define R2 2
#define G2 22
#define BL2 32

#define CH_A 25
#define CH_B 21
#define CH_C 26
#define CH_D 19
#define CH_E -1  // assign to pin 14 if using more than two panels

#define LAT 18
#define OE 27
#define CLK 15

#elif CONFIG_BOARD_TRONBYT_S3_WIDE
#define R1 4
#define G1 5
#define BL1 6
#define R2 7
#define G2 15
#define BL2 16

#define CH_A 17
#define CH_B 18
#define CH_C 8
#define CH_D 3
#define CH_E 46
#define LAT 9
#define OE 10
#define CLK 11

#define WIDTH 128
#define HEIGHT 64
#elif CONFIG_BOARD_TRONBYT_S3
#define R1 4
#define G1 6
#define BL1 5
#define R2 7
#define G2 16
#define BL2 15

#define CH_A 17
#define CH_B 18
#define CH_C 8
#define CH_D 3
#define CH_E -1

#define LAT 9
#define OE 10
#define CLK 11
#elif CONFIG_BOARD_PIXOTICKER
#define R1 2
#define G1 4
#define BL1 15
#define R2 16
#define G2 17
#define BL2 27
#define CH_A 5
#define CH_B 18
#define CH_C 19
#define CH_D 21
#define CH_E 12
#define CLK 22
#define LAT 26
#define OE 25

#elif CONFIG_BOARD_WAVESHARE_S3 || CONFIG_BOARD_WAVESHARE_S3_WIDE
#define R1 4
#define G1 5
#define BL1 6
#define R2 7
#define G2 15
#define BL2 16

#define CH_A 18
#define CH_B 8
#define CH_C 3
#define CH_D 42
#define CH_E 9

#define LAT 40
#define OE 2
#define CLK 41

#if CONFIG_BOARD_WAVESHARE_S3_WIDE
#define WIDTH 128
#define HEIGHT 64
#endif

#elif CONFIG_BOARD_MATRIXPORTAL_S3_WIDE
#define R1 42
#define G1 41
#define BL1 40
#define R2 38
#define G2 39
#define BL2 37
#define CH_A 45
#define CH_B 36
#define CH_C 48
#define CH_D 35
// Address E is GPIO 21 on the MatrixPortal S3, as in the 64x32/64x64 block
// below: same board, same HUB75 header. Adafruit's Address-E solder jumper
// picks which HUB75 CONNECTOR pin (8 or 16) GPIO 21 reaches - "8" is a
// connector pin number, not a GPIO. With GPIO 8 a 1/32-scan 128x64 panel
// loses its top address bit, so rows 32-63 alias onto rows 0-31.
#define CH_E 21
#define CLK 2
#define LAT 47
#define OE 14

#define WIDTH 128
#define HEIGHT 64

#elif CONFIG_BOARD_MATRIXPORTAL_S3
//                     R1, G1, B1, R2, G2, B2
// uint8_t rgbPins[] = {42, 41, 40, 38, 39, 37};
// uint8_t addrPins[] = {45, 36, 48, 35, 21};
// uint8_t clockPin = 2;
// uint8_t latchPin = 47;
// uint8_t oePin = 14;
#define R1 42
#define G1 41
#define BL1 40
#define R2 38
#define G2 39
#define BL2 37
#define CH_A 45
#define CH_B 36
#define CH_C 48
#define CH_D 35
#define CH_E 21
#define CLK 2
#define LAT 47
#define OE 14

#elif CONFIG_BOARD_NIBLET
// ESP32-S3, 64x32, 1/16 scan. R1/G1/B1/R2/G2, C, LAT, and OE match the
// MatrixPortal S3; B2, A, B, D, and CLK do not, and E is unwired.
#define R1 42
#define G1 41
#define BL1 40
#define R2 38
#define G2 39
#define BL2 6
#define CH_A 7
#define CH_B 5
#define CH_C 48
#define CH_D 4
#define CH_E -1
#define LAT 47
#define OE 14
#define CLK 21
// GPIO1 turns on the transistor that pulls the 74AHCT245 output-enable low.
// A pull-up holds that pin high, so the shifters stay off until this is high.
#define OUTPUT_GATE 1
#else  // GEN1 from here down.
#define R1 2
#define G1 22
#define BL1 21
#define R2 4
#define G2 27
#define BL2 23
#define CH_A 26
#define CH_B 5
#define CH_C 25
#define CH_D 18
#define CH_E -1  // assign to pin 14 if using more than two panels

#define LAT 19
#define OE 32
#define CLK 33

// Genuine Tidbyt hardware: match the stock HDK brightness convention
// (0-100% feeds setBrightness8() 1:1, ~39% max panel PWM duty).
#define BRIGHTNESS_8BIT_MAX 100
#endif

#ifndef WIDTH
#define WIDTH 64
#endif

// Boards that drive a fixed 128x64 panel set HEIGHT in their block above.
// Everything else is a 64-wide panel that is either 32 or 64 rows tall, which
// is the same wiring either way plus the E address line, so the row count
// comes from the build target rather than from a separate board definition.
#ifndef HEIGHT
#if CONFIG_PANEL_HEIGHT_64
#define HEIGHT 64
#else
#define HEIGHT 32
#endif
#endif

static MatrixPanel_I2S_DMA *_matrix;
static uint8_t _brightness = DISPLAY_DEFAULT_BRIGHTNESS;
static const char *TAG = "display";

static volatile bool s_show_error_dot = false;

// Per-board ceiling for the 0-100% -> setBrightness8() (0-255) mapping.
// Genuine Tidbyt hardware (Gen1/Gen2) defines this as 100 in its board block
// above, matching the stock HDK convention where the brightness percentage
// feeds setBrightness8() 1:1 (max ~39% panel PWM duty). Third-party panels with
// no Tidbyt reference fall back to the legacy 230 (~90% duty) and can be tuned
// empirically per board.
#ifndef BRIGHTNESS_8BIT_MAX
#define BRIGHTNESS_8BIT_MAX 230
#endif

static inline uint8_t brightness_percent_to_8bit(uint8_t pct) {
  return (uint8_t)(((uint32_t)pct * BRIGHTNESS_8BIT_MAX + 50) / 100);
}

#if CONFIG_BOARD_NIBLET
static void niblet_set_output_gate(bool enable) {
  gpio_config_t cfg = {
      .pin_bit_mask = 1ULL << OUTPUT_GATE,
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  gpio_config(&cfg);
  gpio_set_level((gpio_num_t)OUTPUT_GATE, enable ? 1 : 0);
  ESP_LOGI(TAG, "HUB75 output gate GPIO%d %s", OUTPUT_GATE,
           enable ? "on" : "off");
}
#endif

int display_initialize(void) {
#if CONFIG_BOARD_NIBLET
  // Enable the level shifters before any HUB75 pin is driven.
  niblet_set_output_gate(true);
#endif

  // Get swap_colors setting
  bool swap_colors = nvs_get_swap_colors();

  // Initialize all pins to their default configuration
  int8_t pin_R1 = R1, pin_G1 = G1, pin_BL1 = BL1;
  int8_t pin_R2 = R2, pin_G2 = G2, pin_BL2 = BL2;

  // Apply board-specific color swap
  if (swap_colors) {
#if CONFIG_BOARD_MATRIXPORTAL_S3 || CONFIG_BOARD_MATRIXPORTAL_S3_WIDE || CONFIG_BOARD_TRONBYT_S3
    // Swap green and blue channels
    int8_t tmp = pin_G1; pin_G1 = pin_BL1; pin_BL1 = tmp;
    tmp = pin_G2; pin_G2 = pin_BL2; pin_BL2 = tmp;
#elif CONFIG_BOARD_TIDBYT_GEN1
    // Rotate R -> BL -> G -> R
    int8_t tmp = pin_R1; pin_R1 = pin_BL1; pin_BL1 = pin_G1; pin_G1 = tmp;
    tmp = pin_R2; pin_R2 = pin_BL2; pin_BL2 = pin_G2; pin_G2 = tmp;
#endif
  }

  ESP_LOGI(TAG, "Initializing display with swap_colors=%s clock_8mhz=%s",
           swap_colors ? "true" : "false",
           nvs_get_clock_8mhz() ? "true" : "false");

  // Initialize the panel.
  HUB75_I2S_CFG::i2s_pins pins = {pin_R1,  pin_G1, pin_BL1, pin_R2, pin_G2,
                                  pin_BL2, CH_A,   CH_B,    CH_C,   CH_D,
                                  CH_E,    LAT,    OE,      CLK};

#if CONFIG_NO_INVERT_CLOCK_PHASE
  bool invert_clock_phase = false;
#else
  bool invert_clock_phase = true;
#endif

  HUB75_I2S_CFG mxconfig(WIDTH,                   // width
                         HEIGHT,                  // height
                         1,                       // chain length
                         pins,                    // pin mapping
                         HUB75_I2S_CFG::FM6126A,  // driver chip
                         HUB75_I2S_CFG::TYPE138,  // line driver
                         true,                    // double-buffering
                         nvs_get_clock_8mhz() ? HUB75_I2S_CFG::HZ_8M : HUB75_I2S_CFG::HZ_10M,   // clock speed
                         1,                       // latch blanking
                         invert_clock_phase       // invert clock phase
  );

  _matrix = new MatrixPanel_I2S_DMA(mxconfig);

  if (!_matrix->begin()) {
    ESP_LOGE(TAG, "MatrixPanel_I2S_DMA begin() failed");
    delete _matrix;
    _matrix = NULL;
#if CONFIG_BOARD_NIBLET
    niblet_set_output_gate(false);
#endif
    return 1;
  }

  // Apply stored brightness immediately so reboots (especially at night with
  // brightness 0) don't flash the boot animation at full brightness.
  uint8_t brightness_pct = nvs_get_brightness();
  _matrix->setBrightness8(brightness_percent_to_8bit(brightness_pct));
  _brightness = brightness_pct;
  ESP_LOGI(TAG, "Restored brightness to %d%%", brightness_pct);

  return 0;
}

#ifdef CONFIG_ESP_WS_CLIENT_TASK_STACK_IN_EXT_RAM
static void persist_brightness(void *, uint32_t) {
  esp_err_t err = nvs_persist_brightness();
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Failed to persist brightness: %s", esp_err_to_name(err));
  }
}
#endif

void display_set_brightness(uint8_t brightness_pct) {
  if (brightness_pct > DISPLAY_MAX_BRIGHTNESS) {
    ESP_LOGW(TAG, "Ignoring invalid brightness %u (valid range %d-%d)",
             brightness_pct, DISPLAY_MIN_BRIGHTNESS, DISPLAY_MAX_BRIGHTNESS);
    return;
  }
  if (brightness_pct != _brightness) {
    uint8_t brightness_8bit = brightness_percent_to_8bit(brightness_pct);

    ESP_LOGI(TAG, "Setting brightness to %d%% (%d)", brightness_pct,
             brightness_8bit);
    _matrix->setBrightness8(brightness_8bit);
    _matrix->clearScreen();
    _brightness = brightness_pct;
    esp_err_t err = nvs_set_brightness(brightness_pct);
#ifdef CONFIG_ESP_WS_CLIENT_TASK_STACK_IN_EXT_RAM
    // Callers include the WebSocket task, whose stack is in PSRAM and so must
    // not write flash; persist from the timer task's internal-RAM stack.
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "Failed to store brightness: %s", esp_err_to_name(err));
    } else if (xTimerPendFunctionCall(persist_brightness, NULL, 0, 0) !=
               pdPASS) {
      ESP_LOGW(TAG, "Failed to queue brightness persist");
    }
#else
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "Failed to store brightness: %s", esp_err_to_name(err));
    } else if ((err = nvs_persist_brightness()) != ESP_OK) {
      ESP_LOGW(TAG, "Failed to persist brightness: %s", esp_err_to_name(err));
    }
#endif
  }
}

void display_shutdown(void) {
  _matrix->clearScreen();
  _matrix->stopDMAoutput();
  delete _matrix;
  _matrix = NULL;
#if CONFIG_BOARD_NIBLET
  niblet_set_output_gate(false);
#endif
}

// For each output channel in R,G,B order, which source channel feeds it.
// Indexed by color_order_t; "gbr" means red is driven from the source's green,
// green from blue, blue from red. Applied to the data rather than the pins so
// a single table covers every board, and composes with any board-specific pin
// swap done in display_initialize().
static const uint8_t kChannelOrder[COLOR_ORDER_MAX][3] = {
    {0, 1, 2},  // rgb
    {0, 2, 1},  // rbg
    {1, 0, 2},  // grb
    {1, 2, 0},  // gbr
    {2, 0, 1},  // brg
    {2, 1, 0},  // bgr
};

// Remap a colour triple for panels whose RGB lines are permuted. display_draw()
// applies the same table to its source indices instead, so its per-pixel loop
// pays nothing; the helpers below receive a colour directly and permute once.
static inline void apply_color_order(uint8_t *r, uint8_t *g, uint8_t *b) {
  color_order_t order = nvs_get_color_order();
  if (order >= COLOR_ORDER_MAX || order == COLOR_ORDER_RGB) return;
  const uint8_t ch[3] = {*r, *g, *b};
  *r = ch[kChannelOrder[order][0]];
  *g = ch[kChannelOrder[order][1]];
  *b = ch[kChannelOrder[order][2]];
}

void display_set_error_indicator(bool show) { s_show_error_dot = show; }

static void paint_error_dot_if_enabled(void) {
  if (!s_show_error_dot || _matrix == NULL) return;
  uint8_t r = 100, g = 0, b = 0;
  apply_color_order(&r, &g, &b);
  _matrix->drawPixelRGB888(0, 0, r, g, b);
}

void display_draw(const uint8_t *pix, int width, int height, int channels,
                  int ixR, int ixG, int ixB) {
  color_order_t order = nvs_get_color_order();
  if (order >= COLOR_ORDER_MAX) order = COLOR_ORDER_RGB;
  const int src[3] = {ixR, ixG, ixB};
  const int srcR = src[kChannelOrder[order][0]];
  const int srcG = src[kChannelOrder[order][1]];
  const int srcB = src[kChannelOrder[order][2]];

  int scale = 1;
#if CONFIG_BOARD_TRONBYT_S3_WIDE || CONFIG_BOARD_MATRIXPORTAL_S3_WIDE || \
    CONFIG_BOARD_WAVESHARE_S3_WIDE
  if (width == 64 && height == 32) {
    scale = 2;  // Scale up to 128x64
  }
#endif

  for (unsigned int i = 0; i < height; i++) {
    for (unsigned int j = 0; j < width; j++) {
      const uint8_t *p = &pix[(i * width + j) * channels];
      uint8_t r = p[srcR];
      uint8_t g = p[srcG];
      uint8_t b = p[srcB];

      // Draw each pixel scaled up (2x2 pixels for each original pixel)
      for (int sy = 0; sy < scale; sy++) {
        for (int sx = 0; sx < scale; sx++) {
          _matrix->drawPixelRGB888(j * scale + sx, i * scale + sy, r, g, b);
        }
      }
    }
  }
  paint_error_dot_if_enabled();
  _matrix->flipDMABuffer();
}

void display_clear(void) { _matrix->clearScreen(); }

void display_draw_pixel(int x, int y, uint8_t r, uint8_t g, uint8_t b) {
  apply_color_order(&r, &g, &b);
  if (_matrix != NULL) {
    _matrix->drawPixelRGB888(x, y, r, g, b);
    _matrix->flipDMABuffer();
  }
}

void display_fill_rect(int x, int y, int w, int h, uint8_t r, uint8_t g,
                       uint8_t b) {
  apply_color_order(&r, &g, &b);
  if (_matrix != NULL) {
    for (int iy = y; iy < y + h; iy++) {
      for (int ix = x; ix < x + w; ix++) {
        _matrix->drawPixelRGB888(ix, iy, r, g, b);
      }
    }
  }
}

void display_text(const char *text, int x, int y, uint8_t r, uint8_t g,
                  uint8_t b, int scale) {
  apply_color_order(&r, &g, &b);
  if (_matrix == NULL || text == NULL) {
    return;
  }

  int cursor_x = x;
  int cursor_y = y;

  // Iterate through each character in the string
  for (int i = 0; text[i] != '\0'; i++) {
    char c = text[i];

    // Check if character is in font range
    if (c < FONT5X7_FIRST_CHAR || c > FONT5X7_LAST_CHAR) {
      c = ' ';  // Replace unsupported characters with space
    }

    // Get font data for this character
    int char_index = c - FONT5X7_FIRST_CHAR;
    const uint8_t *char_data = font5x7[char_index];

    // Draw each column of the character
    for (int col = 0; col < FONT5X7_CHAR_WIDTH; col++) {
      uint8_t column_data = char_data[col];

      // Draw each row in the column
      for (int row = 0; row < FONT5X7_CHAR_HEIGHT; row++) {
        if (column_data & (1 << row)) {
          // Draw pixel(s) based on scale
          for (int sy = 0; sy < scale; sy++) {
            for (int sx = 0; sx < scale; sx++) {
              int px = cursor_x + (col * scale) + sx;
              int py = cursor_y + (row * scale) + sy;

              // Check bounds
              if (px >= 0 && px < WIDTH && py >= 0 && py < HEIGHT) {
                _matrix->drawPixelRGB888(px, py, r, g, b);
              }
            }
          }
        }
      }
    }

    // Move cursor to next character position (5 pixels + 1 pixel spacing)
    cursor_x += (FONT5X7_CHAR_WIDTH + 1) * scale;
  }

  // Note: Not flipping buffer here anymore - caller must call display_flip()
}

void display_flip(void) {
  if (_matrix != NULL) {
    _matrix->flipDMABuffer();
  }
}
