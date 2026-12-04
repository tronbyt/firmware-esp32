/**
 * beep.c
 *
 * Speaker tones for Tidbyt Gen 2 and Niblet.
 *
 * Gen 2 amplifier: BCLK=GPIO12, LRCLK=GPIO13, DOUT=GPIO14, MSB-justified,
 * no MCLK and no enable pin (Tidbyt HDK). Niblet amplifier: BCLK=GPIO11,
 * LRCLK=GPIO12, DIN=GPIO10, SD_MODE=GPIO9 (active-low shutdown), Philips
 * I2S. Audio uses I2S0. On the ESP32 the
 * HUB75 driver owns I2S1; on the ESP32-S3 the panel uses LCD_CAM instead.
 */

#include "beep.h"

#include "sdkconfig.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char* TAG = "beep";

#define BEEP_SAMPLE_RATE 16000
#define BEEP_AMPLITUDE 5000  // out of 32767: a small speaker needs little
#define BEEP_ATTACK_MS 3     // ramps at both ends keep the amp from popping
#define BEEP_PAD_MS 20       // silence around the tone, flushes the DMA
#define CHUNK_FRAMES 128

typedef struct {
  uint16_t hz;
  uint16_t ms;
} tone_t;

static const tone_t TONES[] = {
    [BEEP_TAP] = {.hz = 2000, .ms = 40},
    [BEEP_HOLD] = {.hz = 1000, .ms = 120},
};

typedef enum {
  BEEP_MSG_KIND = 0,
  BEEP_MSG_SEQUENCE,
} beep_msg_type_t;

typedef struct {
  beep_msg_type_t type;
  uint8_t volume;
  union {
    beep_kind_t kind;
    char sequence[256];
  };
} beep_msg_t;

static TaskHandle_t s_task = NULL;
static QueueHandle_t s_queue = NULL;
static i2s_chan_handle_t s_tx = NULL;
static bool s_failed = false;
static uint8_t s_volume = 100;

#if CONFIG_BOARD_NIBLET
// I2S amp SD_MODE/CTRL: low = shutdown, high = on (right channel).
#define NIBLET_AMP_SD_GPIO 9

static void niblet_amp_set_enabled(bool enable) {
  gpio_config_t cfg = {
      .pin_bit_mask = 1ULL << NIBLET_AMP_SD_GPIO,
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  gpio_config(&cfg);
  gpio_set_level((gpio_num_t)NIBLET_AMP_SD_GPIO, enable ? 1 : 0);
  ESP_LOGI(TAG, "amplifier SD_MODE GPIO%d %s", NIBLET_AMP_SD_GPIO,
           enable ? "on" : "off");
}
#endif

static esp_err_t i2s_setup(void) {
  i2s_chan_config_t chan_cfg =
      I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chan_cfg.auto_clear = true;
  // HUB75 already takes most of the DMA-capable RAM
  chan_cfg.dma_desc_num = 4;
  chan_cfg.dma_frame_num = 256;

  esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, NULL);
  if (err != ESP_OK) {
    return err;
  }

#if CONFIG_BOARD_NIBLET
  // Stock niblet firmware configures Philips stereo I2S on these pins.
  const i2s_std_slot_config_t slot_cfg =
      I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                          I2S_SLOT_MODE_STEREO);
  const i2s_std_gpio_config_t gpio_cfg = {
      .mclk = I2S_GPIO_UNUSED,
      .bclk = GPIO_NUM_11,
      .ws = GPIO_NUM_12,
      .dout = GPIO_NUM_10,
      .din = I2S_GPIO_UNUSED,
  };
#else
  const i2s_std_slot_config_t slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(
      I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
  const i2s_std_gpio_config_t gpio_cfg = {
      .mclk = I2S_GPIO_UNUSED,
      .bclk = GPIO_NUM_12,
      .ws = GPIO_NUM_13,
      .dout = GPIO_NUM_14,
      .din = I2S_GPIO_UNUSED,
  };
#endif
  i2s_std_config_t std_cfg = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(BEEP_SAMPLE_RATE),
      .slot_cfg = slot_cfg,
      .gpio_cfg = gpio_cfg,
  };
  err = i2s_channel_init_std_mode(s_tx, &std_cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "I2S init failed: %s", esp_err_to_name(err));
    i2s_del_channel(s_tx);
    s_tx = NULL;
    return err;
  }
#if CONFIG_BOARD_NIBLET
  ESP_LOGI(TAG, "I2S ready: 16 kHz Philips stereo DIN=10 BCLK=11 LRCLK=12");
#endif
  return err;
}

static void write_silence(int ms) {
  int total_frames = BEEP_SAMPLE_RATE * ms / 1000;
  int16_t zero_buf[CHUNK_FRAMES * 2] = {0};
  while (total_frames > 0) {
    int chunk = (total_frames > CHUNK_FRAMES) ? CHUNK_FRAMES : total_frames;
    size_t written = 0;
    esp_err_t err = i2s_channel_write(
        s_tx, zero_buf, chunk * 2 * sizeof(int16_t), &written,
        pdMS_TO_TICKS(500));
    if (err != ESP_OK || written == 0) {
      break;
    }
    int frames_written = (int)(written / (2 * sizeof(int16_t)));
    total_frames -= frames_written;
  }
}

static void write_tone(uint16_t hz, int ms, uint8_t volume) {
  if (ms <= 0) return;
  if (volume > 100) volume = 100;
  if (volume == 0) {
    write_silence(ms);
    return;
  }
  const int amplitude = (BEEP_AMPLITUDE * volume) / 100;
  const int total_frames = BEEP_SAMPLE_RATE * ms / 1000;
  if (total_frames <= 0) return;
  const int attack = BEEP_SAMPLE_RATE * BEEP_ATTACK_MS / 1000;

  int16_t buf[CHUNK_FRAMES * 2];
  int frame_idx = 0;
  while (frame_idx < total_frames) {
    int chunk = total_frames - frame_idx;
    if (chunk > CHUNK_FRAMES) {
      chunk = CHUNK_FRAMES;
    }
    for (int i = 0; i < chunk; i++) {
      int cur = frame_idx + i;
      float envelope = 1.0f - (float)cur / total_frames;
      if (cur < attack) {
        envelope *= (float)cur / attack;
      }
      float phase = 2.0f * (float)M_PI * hz * cur / BEEP_SAMPLE_RATE;
      int16_t sample = (int16_t)(amplitude * envelope * sinf(phase));
      buf[i * 2] = sample;
      buf[i * 2 + 1] = sample;
    }
    size_t written = 0;
    esp_err_t err = i2s_channel_write(s_tx, buf, chunk * 2 * sizeof(int16_t),
                                      &written, pdMS_TO_TICKS(500));
    if (err != ESP_OK || written == 0) {
      ESP_LOGW(TAG, "I2S tone write failed: %s (wrote %u)",
               esp_err_to_name(err), (unsigned)written);
      break;
    }
    int frames_written = (int)(written / (2 * sizeof(int16_t)));
    frame_idx += frames_written;
  }
}

static void write_pad(void) {
  write_silence(BEEP_PAD_MS);
}

static void play(const tone_t* tone, uint8_t volume) {
  if (volume == 0) return;
  if (i2s_channel_enable(s_tx) == ESP_OK) {
    write_pad();
    write_tone(tone->hz, tone->ms, volume);
    write_pad();
    vTaskDelay(pdMS_TO_TICKS(BEEP_PAD_MS));
    i2s_channel_disable(s_tx);
  }
}

static void play_sequence(const char* pattern, uint8_t volume) {
  if (volume == 0 || pattern == NULL || *pattern == '\0') {
    return;
  }
  char copy[256];
  strncpy(copy, pattern, sizeof(copy) - 1);
  copy[sizeof(copy) - 1] = '\0';

  if (i2s_channel_enable(s_tx) == ESP_OK) {
    write_pad();
    char* saveptr = NULL;
    char* token = strtok_r(copy, ",", &saveptr);
    int total_sequence_ms = 0;
    const int max_sequence_ms = 10000;
    while (token != NULL) {
      if (total_sequence_ms >= max_sequence_ms) {
        break;
      }
      int hz = 0, ms = 0;
      if (sscanf(token, "%d:%d", &hz, &ms) == 2 && ms > 0) {
        // Clamp duration to prevent integer overflow and soft-lock
        if (ms > 10000) {
          ms = 10000;
        }
        if (total_sequence_ms + ms > max_sequence_ms) {
          ms = max_sequence_ms - total_sequence_ms;
        }
        total_sequence_ms += ms;
        if (hz <= 0) {
          write_silence(ms);
        } else {
          if (hz > 20000) {
            hz = 20000;
          }
          write_tone((uint16_t)hz, ms, volume);
        }
      }
      token = strtok_r(NULL, ",", &saveptr);
    }
    write_pad();
    vTaskDelay(pdMS_TO_TICKS(BEEP_PAD_MS));
    i2s_channel_disable(s_tx);
  }
}

static void beep_task(void* arg) {
  QueueHandle_t queue = (QueueHandle_t)arg;
  beep_msg_t msg;
  while (true) {
    if (xQueueReceive(queue, &msg, portMAX_DELAY) != pdPASS) {
      continue;
    }

    if (s_tx == NULL && !s_failed && msg.volume > 0) {
#if CONFIG_BOARD_NIBLET
      niblet_amp_set_enabled(true);
      // Let the amp leave shutdown before the first I2S frames (datasheet ~10 ms).
      vTaskDelay(pdMS_TO_TICKS(15));
#endif
      esp_err_t err = i2s_setup();
      if (err != ESP_OK) {
        ESP_LOGW(TAG, "I2S setup failed: %s (audio stays silent)",
                 esp_err_to_name(err));
        s_failed = true;
      }
    }
    if (s_tx != NULL) {
      if (msg.type == BEEP_MSG_KIND) {
        if (msg.kind < sizeof(TONES) / sizeof(TONES[0])) {
          play(&TONES[msg.kind], msg.volume);
        }
      } else if (msg.type == BEEP_MSG_SEQUENCE) {
        play_sequence(msg.sequence, msg.volume);
      }
    }
  }
}

static portMUX_TYPE s_beep_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_initializing = false;

void beep_init(void) {
  taskENTER_CRITICAL(&s_beep_mux);
  if (s_queue != NULL || s_initializing) {
    taskEXIT_CRITICAL(&s_beep_mux);
    return;
  }
  s_initializing = true;
  taskEXIT_CRITICAL(&s_beep_mux);

#if CONFIG_BOARD_NIBLET
  niblet_amp_set_enabled(true);
#endif

  QueueHandle_t queue = xQueueCreate(4, sizeof(beep_msg_t));
  if (queue == NULL) {
    taskENTER_CRITICAL(&s_beep_mux);
    s_initializing = false;
    taskEXIT_CRITICAL(&s_beep_mux);
    return;
  }

  TaskHandle_t task = NULL;
  BaseType_t ret =
      xTaskCreate(beep_task, "beep", 4096, (void*)queue, 3, &task);
  if (ret != pdPASS || task == NULL) {
    vQueueDelete(queue);
    taskENTER_CRITICAL(&s_beep_mux);
    s_initializing = false;
    taskEXIT_CRITICAL(&s_beep_mux);
    return;
  }

  taskENTER_CRITICAL(&s_beep_mux);
  s_queue = queue;
  s_task = task;
  s_initializing = false;
  taskEXIT_CRITICAL(&s_beep_mux);

#if CONFIG_BOARD_NIBLET
  // Bring up I2S before the startup jingle is queued so failures show in boot log.
  vTaskDelay(pdMS_TO_TICKS(15));
  if (!s_failed && s_tx == NULL) {
    esp_err_t err = i2s_setup();
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "I2S setup at boot failed: %s", esp_err_to_name(err));
      s_failed = true;
    }
  }
#endif
}

void beep_set_volume(uint8_t volume) {
  if (volume > 100) volume = 100;
  s_volume = volume;
}

uint8_t beep_get_volume(void) {
  return s_volume;
}

void beep_play(beep_kind_t kind) {
  if (s_queue == NULL) {
    beep_init();
    if (s_queue == NULL) {
      return;
    }
  }
  beep_msg_t msg = {
      .type = BEEP_MSG_KIND,
      .volume = s_volume,
      .kind = kind,
  };
  xQueueSend(s_queue, &msg, 0);
}

void beep_play_sequence(const char* pattern) {
  beep_play_sequence_with_volume(pattern, s_volume);
}

void beep_play_sequence_with_volume(const char* pattern, uint8_t volume) {
  if (pattern == NULL || *pattern == '\0') {
    return;
  }
  if (volume > 100) volume = 100;
  if (volume == 0) {
    ESP_LOGW(TAG, "tone sequence not queued (volume 0)");
    return;
  }
  if (s_queue == NULL) {
    beep_init();
    if (s_queue == NULL) {
      return;
    }
  }
  beep_msg_t msg = {
      .type = BEEP_MSG_SEQUENCE,
      .volume = volume,
  };
  strncpy(msg.sequence, pattern, sizeof(msg.sequence) - 1);
  msg.sequence[sizeof(msg.sequence) - 1] = '\0';
  if (strlen(pattern) >= sizeof(msg.sequence) - 1) {
    char* last_comma = strrchr(msg.sequence, ',');
    if (last_comma != NULL) {
      *last_comma = '\0';
    }
  }
  if (xQueueSend(s_queue, &msg, 0) != pdPASS) {
    ESP_LOGW(TAG, "tone sequence queue full; startup jingle dropped");
  } else {
    ESP_LOGI(TAG, "queued tone sequence (%u%% volume)", (unsigned)volume);
  }
}

#define BEEP_STARTUP_JINGLE \
  "147:90,147:90,175:90,147:90,196:90,220:90,262:100,294:100,349:110,440:120,587:380"

void beep_play_startup(void) {
  beep_play_sequence(BEEP_STARTUP_JINGLE);
}
