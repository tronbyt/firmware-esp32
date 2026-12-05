#include "ap.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_wifi.h>
#include <lwip/sockets.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

#include "nvs_settings.h"
#include "wifi.h"
#ifdef CONFIG_ENABLE_WIREGUARD
#include "wg.h"
#endif
#include "beep.h"

#define TAG "AP"

// Default AP configuration
#define DEFAULT_AP_SSID "TRON-CONFIG"
#define DEFAULT_AP_PASSWORD ""

// DNS server task handle
static TaskHandle_t s_dns_task_handle = NULL;
static httpd_handle_t s_server = NULL;
static TimerHandle_t s_ap_shutdown_timer = NULL;

// HTML Parts for chunked response
static const char *s_html_part1 =
    "<!DOCTYPE html>"
    "<html>"
    "<head>"
    "<title>Tronbyt WiFi Setup</title>"
    "<meta name='viewport' content='width=device-width, initial-scale=1'>"
    "<style>"
    "body { font-family: Arial, sans-serif; margin: 0; padding: 20px; }"
    "h1 { color: #333; }"
    ".form-container { max-width: 400px; margin: 0 auto; }"
    ".form-group { margin-bottom: 15px; }"
    "label { display: block; margin-bottom: 5px; font-weight: bold; }"
    "input[type='text'], input[type='password'], input[type='number'] { width: 100%; padding: 8px; "
    "box-sizing: border-box; }"
    "button { background-color: #4CAF50; color: white; padding: 10px 15px; "
    "border: none; cursor: pointer; }"
    "button:hover { background-color: #45a049; }"
    ".networks { margin-top: 20px; }"
    "</style>"
    "</head>"
    "<body>"
    "<div class='form-container'>"
    "<h1>Tronbyt WiFi Setup</h1>"
    "<form action='/save' method='post' "
    "enctype='application/x-www-form-urlencoded'>"
    "<div class='form-group'>"
    "<label for='nets'>WiFi Network (2.4Ghz Only):</label>"
    "<select id='nets' style='width:100%;padding:8px;margin-bottom:5px' "
    "onchange='pick()'><option value=''>Scanning...</option></select>"
    "<button type='button' id='scan_btn' onclick='scan()' "
    "style='margin-bottom:8px'>Scan again</button>"
    "<input type='text' id='ssid' name='ssid' maxlength='32' "
    "placeholder='Network name (or type a hidden one)'>"
    "</div>"
    "<div class='form-group'>"
    "<label for='password'>WiFi Password (leave empty to keep the stored "
    "one for the current network):</label>"
    "<input type='password' id='password' name='password' maxlength='64'>"
    "<label style='font-weight:normal;display:block;margin-top:6px'>"
    "<input type='checkbox' id='show_pw' onchange='togPw()'> Show password"
    "</label>"
    "</div>"
    "<script>"
    "function togPw(){var p=document.getElementById('password'),"
    "c=document.getElementById('show_pw');"
    "p.type=c.checked?'text':'password';}"
    "function pick(){var v=document.getElementById('nets').value;"
    "if(v){document.getElementById('ssid').value=v;"
    "document.getElementById('password').focus();}}"
    "function scan(){var n=document.getElementById('nets'),"
    "b=document.getElementById('scan_btn'),i=document.getElementById('ssid');"
    "b.disabled=true;n.innerHTML='';n.add(new Option('Scanning...',''));"
    "var x=new XMLHttpRequest();x.open('GET','/scan',true);x.timeout=20000;"
    "function fail(){b.disabled=false;n.innerHTML='';"
    "n.add(new Option('Scan failed - type the name below',''));}"
    "x.onload=function(){var d;if(x.status!=200){fail();return;}"
    "try{d=JSON.parse(x.responseText);}catch(e){fail();return;}"
    "b.disabled=false;n.innerHTML='';"
    "if(d.cur&&!i.value){i.value=d.cur;}"
    "n.add(new Option(d.aps.length?'Choose a network ('+d.aps.length+' found)'"
    ":'No networks found',''));"
    "d.aps.forEach(function(a){var o=new Option(a.s+'  ('+a.r+' dBm'+"
    "(a.l?', secured':', open')+')',a.s);"
    "if(a.s==i.value){o.selected=true;}n.add(o);});};"
    "x.onerror=x.ontimeout=fail;"
    "x.send();}"
    "window.addEventListener('load',scan);"
    "</script>"
    "<div class='form-group'>"
    "<label for='image_url'>Image URL:</label>"
    "<input type='text' id='image_url' name='image_url' maxlength='128' "
    "value='";

static const char *s_html_part2 =
    "'>"
    "</div>";

#ifdef CONFIG_ENABLE_WIREGUARD
// WireGuard section; the three %s mark the selected mode, the last one says
// whether a configuration is stored. The stored keys are never sent back.
static const char *s_html_wg_fmt =
    "<div class='form-group'>"
    "<label for='wg_mode'>WireGuard VPN:</label>"
    "<select id='wg_mode' name='wg_mode' style='width:100%%;padding:8px'>"
    "<option value='0'%s>Off</option>"
    "<option value='1'%s>Auto (only if the server is not reachable)</option>"
    "<option value='2'%s>Always</option>"
    "</select>"
    "</div>"
    "<div class='form-group'>"
    "<label for='wg_conf'>WireGuard configuration (%s) - paste the .conf "
    "file of your router to replace it:</label>"
    "<textarea id='wg_conf' name='wg_conf' rows='6' maxlength='1000' "
    "style='width:100%%;box-sizing:border-box' autocomplete='off' "
    "spellcheck='false'></textarea>"
    "</div>";
#endif

#if CONFIG_BOARD_TIDBYT_GEN1 || CONFIG_BOARD_MATRIXPORTAL_S3 || \
    CONFIG_BOARD_MATRIXPORTAL_S3_WIDE || CONFIG_BOARD_TRONBYT_S3
static const char *s_html_part3_start =
    "<div class='form-group'>"
    "<label>"
    "<input type='checkbox' id='swap_colors' name='swap_colors' value='1' ";

static const char *s_html_part3_end =
    ">"
    " Swap Colors (Gen1/S3 only - requires reboot)"
    "</label>"
    "</div>";
#endif

// Shown on every board: colour order is remapped in software, so it applies
// regardless of which pins a board uses.
static const char *s_html_color_order_start =
    "<div class='form-group'>"
    "<label for='color_order'>Color Order (change only if colors are wrong - "
    "requires reboot):</label>"
    "<select id='color_order' name='color_order'>";

static const char *s_html_color_order_end =
    "</select>"
    "</div>";

static const char *const kColorOrderLabels[COLOR_ORDER_MAX] = {
    "RGB (default)", "RBG", "GRB", "GBR", "BRG", "BGR"};

#if CONFIG_BOARD_TIDBYT_GEN2
static const char *s_html_gen2_start =
    "<div class='form-group'>"
    "<label>"
    "<input type='checkbox' id='disable_touch' name='disable_touch' value='1' ";

static const char *s_html_gen2_end =
    ">"
    " Disable Touch Button (Gen2 only - requires reboot)"
    "</label>"
    "</div>";

static const char *s_html_touch_beep_start =
    "<div class='form-group'>"
    "<label>"
    "<input type='checkbox' id='touch_beep' name='touch_beep' value='1' ";

static const char *s_html_touch_beep_end =
    ">"
    " Beep On Touch (Gen2 only)"
    "</label>"
    "</div>";
#endif

#ifdef BOARD_HAS_SPEAKER
static const char *s_html_startup_sound_start =
    "<div class='form-group'>"
    "<label>"
    "<input type='checkbox' id='startup_sound' name='startup_sound' value='1' ";

static const char *s_html_startup_sound_end =
    ">"
    " Play Startup Sound"
    "</label>"
    "</div>";

static const char *s_html_volume_start =
    "<div class='form-group'>"
    "<label for='volume'>Speaker Volume (0-100%):</label>"
    "<input type='number' id='volume' name='volume' min='0' max='100' value='";

static const char *s_html_volume_end =
    "'>"
    "</div>";
#endif

static const char *s_html_skip_version_start =
    "<div class='form-group'>"
    "<label>"
    "<input type='checkbox' id='skip_display_version' "
    "name='skip_display_version' value='1' ";

static const char *s_html_skip_version_end =
    ">"
    " Skip Version Display (requires reboot)"
    "</label>"
    "</div>";

static const char *s_html_skip_boot_start =
    "<div class='form-group'>"
    "<label>"
    "<input type='checkbox' id='skip_boot_animation' "
    "name='skip_boot_animation' value='1' ";

static const char *s_html_skip_boot_end =
    ">"
    " Skip Boot Animation (requires reboot)"
    "</label>"
    "</div>";

static const char *s_html_part4 =
    "<button type='submit'>Save and Connect</button>"
    "</form>"
    "<hr>"
    "<h3>Firmware Update</h3>"
    "<div class='form-group'>"
    "<input type='file' id='fw_file' accept='.bin'>"
    "</div>"
    "<button id='upd_btn' onclick='uploadFirmware()'>Update Firmware</button>"
    "<div id='progress' style='margin-top: 10px;'></div>"
    "<script>"
    "function uploadFirmware() {"
    "var f=document.getElementById('fw_file').files[0];"
    "if(!f){alert('Select file');return;}"
    "var "
    "b=document.getElementById('upd_btn');b.disabled=true;b.innerText='"
    "Uploading...';"
    "var x=new XMLHttpRequest();x.open('POST','/update',true);"
    "x.upload.onprogress=function(e){if(e.lengthComputable){document."
    "getElementById('progress').innerText='Upload: "
    "'+((e.loaded/e.total)*100).toFixed(0)+'%';}};"
    "x.onload=function(){if(x.status==200){document.getElementById('progress')."
    "innerText='Success! "
    "Rebooting...';}else{document.getElementById('progress').innerText='Failed:"
    " '+x.statusText;b.disabled=false;b.innerText='Update Firmware';}};"
    "x.onerror=function(){document.getElementById('progress').innerText='Error'"
    ";b.disabled=false;b.innerText='Update Firmware';};"
    "x.send(f);"
    "}"
    "</script>"
    "</div>"
    "</body>"
    "</html>";

// Success page HTML
static const char *s_success_html =
    "<!DOCTYPE html>"
    "<html>"
    "<head>"
    "<title>WiFi Configuration Saved</title>"
    "<meta name='viewport' content='width=device-width, initial-scale=1'>"
    "<style>"
    "body { font-family: Arial, sans-serif; margin: 0; padding: 20px; "
    "text-align: center; }"
    "h1 { color: #4CAF50; }"
    "p { margin-bottom: 20px; }"
    "</style>"
    "</head>"
    "<body>"
    "<h1>Configuration Saved!</h1>"
    "<p>WiFi credentials and image URL have been saved.</p>"
    "<p>The device will now reboot and attempt to connect to the WiFi "
    "network.</p>"
    "<p>You can close this page.</p>"
    "</body>"
    "</html>";

// Forward declarations
static esp_err_t root_handler(httpd_req_t *req);
static esp_err_t save_handler(httpd_req_t *req);
static esp_err_t update_handler(httpd_req_t *req);
static esp_err_t captive_portal_handler(httpd_req_t *req);
static esp_err_t scan_handler(httpd_req_t *req);
static void url_decode(char *str);
static void start_dns_server(void);
static void stop_dns_server(void);

// DNS server implementation
#define DNS_PORT 53
#define DNS_MAX_LEN 512

typedef struct __attribute__((packed)) {
  uint16_t id;
  uint16_t flags;
  uint16_t qdcount;
  uint16_t ancount;
  uint16_t nscount;
  uint16_t arcount;
} dns_header_t;

static void dns_server_task(void *pvParameters) {
  int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock < 0) {
    ESP_LOGE(TAG, "Failed to create DNS socket");
    vTaskDelete(NULL);
    return;
  }

  struct sockaddr_in server_addr;
  memset(&server_addr, 0, sizeof(server_addr));
  server_addr.sin_family = AF_INET;
  server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
  server_addr.sin_port = htons(DNS_PORT);

  if (bind(sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
    ESP_LOGE(TAG, "Failed to bind DNS socket");
    close(sock);
    vTaskDelete(NULL);
    return;
  }

  ESP_LOGI(TAG, "DNS server started on port 53");

  char rx_buffer[DNS_MAX_LEN];
  char tx_buffer[DNS_MAX_LEN];
  struct sockaddr_in client_addr;
  socklen_t client_addr_len = sizeof(client_addr);

  while (1) {
    int len = recvfrom(sock, rx_buffer, sizeof(rx_buffer) - 1, 0,
                       (struct sockaddr *)&client_addr, &client_addr_len);

    if (len < 0) {
      ESP_LOGE(TAG, "DNS recvfrom failed");
      break;
    }

    if (len < sizeof(dns_header_t)) {
      continue;  // Invalid DNS packet
    }

    dns_header_t *header = (dns_header_t *)rx_buffer;

    if ((ntohs(header->flags) & 0x8000) != 0) {
      continue;
    }

    memcpy(tx_buffer, rx_buffer, len);
    dns_header_t *resp_header = (dns_header_t *)tx_buffer;

    resp_header->flags = htons(0x8400);

    int response_len = len;
    int answers_added = 0;

    uint16_t num_questions = ntohs(header->qdcount);
    if (num_questions > 0 && response_len + 16 < DNS_MAX_LEN) {
      uint8_t answer[] = {0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
                          0x00, 0x3C, 0x00, 0x04, 10,   10,   0,    1};

      memcpy(tx_buffer + response_len, answer, sizeof(answer));
      response_len += sizeof(answer);
      answers_added = 1;
    }

    resp_header->ancount = htons(answers_added);

    sendto(sock, tx_buffer, response_len, 0, (struct sockaddr *)&client_addr,
           client_addr_len);
  }

  close(sock);
  vTaskDelete(NULL);
}

static void start_dns_server(void) {
  if (s_dns_task_handle != NULL) {
    ESP_LOGW(TAG, "DNS server already running");
    return;
  }
  xTaskCreate(dns_server_task, "dns_server", 4096, NULL, 5, &s_dns_task_handle);
}

static void stop_dns_server(void) {
  if (s_dns_task_handle != NULL) {
    vTaskDelete(s_dns_task_handle);
    s_dns_task_handle = NULL;
    ESP_LOGI(TAG, "DNS server stopped");
  }
}

esp_err_t ap_start(void) {
  if (s_server != NULL) {
    ESP_LOGI(TAG, "Web server already started");
    return ESP_OK;
  }

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.max_uri_handlers = 10;
  config.max_resp_headers = 16;
  config.recv_wait_timeout = 10;
  config.send_wait_timeout = 10;
  config.uri_match_fn = httpd_uri_match_wildcard;
  config.lru_purge_enable = true;

  ESP_LOGI(TAG, "Starting web server on 10.10.0.1:%d", config.server_port);

  if (httpd_start(&s_server, &config) != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start web server");
    return ESP_FAIL;
  }

  httpd_uri_t root_uri = {.uri = "/",
                          .method = HTTP_GET,
                          .handler = root_handler,
                          .user_ctx = NULL};
  httpd_register_uri_handler(s_server, &root_uri);

  httpd_uri_t save_uri = {.uri = "/save",
                          .method = HTTP_POST,
                          .handler = save_handler,
                          .user_ctx = NULL};
  httpd_register_uri_handler(s_server, &save_uri);

  httpd_uri_t update_uri = {.uri = "/update",
                            .method = HTTP_POST,
                            .handler = update_handler,
                            .user_ctx = NULL};
  httpd_register_uri_handler(s_server, &update_uri);

  httpd_uri_t scan_uri = {.uri = "/scan",
                          .method = HTTP_GET,
                          .handler = scan_handler,
                          .user_ctx = NULL};
  httpd_register_uri_handler(s_server, &scan_uri);

  httpd_uri_t hotspot_detect_uri = {.uri = "/hotspot-detect.html",
                                    .method = HTTP_GET,
                                    .handler = captive_portal_handler,
                                    .user_ctx = NULL};
  httpd_register_uri_handler(s_server, &hotspot_detect_uri);

  httpd_uri_t generate_204_uri = {.uri = "/generate_204",
                                  .method = HTTP_GET,
                                  .handler = captive_portal_handler,
                                  .user_ctx = NULL};
  httpd_register_uri_handler(s_server, &generate_204_uri);

  httpd_uri_t ncsi_uri = {.uri = "/ncsi.txt",
                          .method = HTTP_GET,
                          .handler = captive_portal_handler,
                          .user_ctx = NULL};
  httpd_register_uri_handler(s_server, &ncsi_uri);

  httpd_uri_t wildcard_uri = {.uri = "/*",
                              .method = HTTP_GET,
                              .handler = captive_portal_handler,
                              .user_ctx = NULL};
  httpd_register_uri_handler(s_server, &wildcard_uri);

  start_dns_server();

  return ESP_OK;
}

esp_err_t ap_stop(void) {
  if (s_server == NULL) {
    return ESP_OK;
  }
  stop_dns_server();
  esp_err_t err = httpd_stop(s_server);
  s_server = NULL;
  return err;
}

static void ap_shutdown_timer_callback(TimerHandle_t xTimer) {
  ESP_LOGI(TAG, "Shutting down config portal");
  ap_stop();
  esp_wifi_set_mode(WIFI_MODE_STA);
}

static esp_err_t root_handler(httpd_req_t *req) {
  const char *image_url = nvs_get_image_url();
  ESP_LOGI(TAG, "Serving root page (chunked)");

  httpd_resp_set_type(req, "text/html");

  esp_err_t ret = ESP_OK;

  do {
    // Send Part 1
    if ((ret = httpd_resp_send_chunk(req, s_html_part1,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;

    // Send Image URL (Dynamic)
    if (image_url && image_url[0]) {
      if ((ret = httpd_resp_send_chunk(req, image_url,
                                       HTTPD_RESP_USE_STRLEN)) != ESP_OK)
        break;
    }

    // Send Part 2
    if ((ret = httpd_resp_send_chunk(req, s_html_part2,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;

#ifdef CONFIG_ENABLE_WIREGUARD
    // Send WireGuard section
    {
      char *wg_html = malloc(1024);
      if (wg_html == NULL) {
        ret = ESP_ERR_NO_MEM;
        break;
      }
      uint8_t wg_mode = nvs_get_wg_mode();
      snprintf(wg_html, 1024, s_html_wg_fmt, wg_mode == 0 ? " selected" : "",
               wg_mode == 1 ? " selected" : "", wg_mode == 2 ? " selected" : "",
               nvs_get_wg_conf() ? "one is stored" : "none stored");
      ret = httpd_resp_send_chunk(req, wg_html, HTTPD_RESP_USE_STRLEN);
      free(wg_html);
      if (ret != ESP_OK) break;
    }
#endif

#if CONFIG_BOARD_TIDBYT_GEN1 || CONFIG_BOARD_MATRIXPORTAL_S3 || \
    CONFIG_BOARD_MATRIXPORTAL_S3_WIDE || CONFIG_BOARD_TRONBYT_S3
    // Send Swap Colors Checkbox (Conditional)
    if ((ret = httpd_resp_send_chunk(req, s_html_part3_start,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;
    if (nvs_get_swap_colors()) {
      if ((ret = httpd_resp_send_chunk(req, "checked",
                                       HTTPD_RESP_USE_STRLEN)) != ESP_OK)
        break;
    }
    if ((ret = httpd_resp_send_chunk(req, s_html_part3_end,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;
#endif

    // Send Color Order select (all boards)
    if ((ret = httpd_resp_send_chunk(req, s_html_color_order_start,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;
    {
      const color_order_t current = nvs_get_color_order();
      bool opt_failed = false;
      for (int i = 0; i < COLOR_ORDER_MAX; i++) {
        char opt[64];
        snprintf(opt, sizeof(opt), "<option value='%s'%s>%s</option>",
                 nvs_color_order_to_string((color_order_t)i),
                 (color_order_t)i == current ? " selected" : "",
                 kColorOrderLabels[i]);
        if ((ret = httpd_resp_send_chunk(req, opt, HTTPD_RESP_USE_STRLEN)) !=
            ESP_OK) {
          opt_failed = true;
          break;
        }
      }
      if (opt_failed) break;
    }
    if ((ret = httpd_resp_send_chunk(req, s_html_color_order_end,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;

#if CONFIG_BOARD_TIDBYT_GEN2
    // Send Disable Touch Checkbox (Conditional)
    if ((ret = httpd_resp_send_chunk(req, s_html_gen2_start,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;
    if (nvs_get_disable_touch()) {
      if ((ret = httpd_resp_send_chunk(req, "checked",
                                       HTTPD_RESP_USE_STRLEN)) != ESP_OK)
        break;
    }
    if ((ret = httpd_resp_send_chunk(req, s_html_gen2_end,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;

    // Send Beep On Touch Checkbox (Conditional)
    if ((ret = httpd_resp_send_chunk(req, s_html_touch_beep_start,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;
    if (nvs_get_touch_beep()) {
      if ((ret = httpd_resp_send_chunk(req, "checked",
                                       HTTPD_RESP_USE_STRLEN)) != ESP_OK)
        break;
    }
    if ((ret = httpd_resp_send_chunk(req, s_html_touch_beep_end,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;
#endif

#ifdef BOARD_HAS_SPEAKER
    // Send Startup Sound Checkbox (Conditional)
    if ((ret = httpd_resp_send_chunk(req, s_html_startup_sound_start,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;
    if (nvs_get_startup_sound()) {
      if ((ret = httpd_resp_send_chunk(req, "checked",
                                       HTTPD_RESP_USE_STRLEN)) != ESP_OK)
        break;
    }
    if ((ret = httpd_resp_send_chunk(req, s_html_startup_sound_end,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;

    // Send Volume Input (Conditional)
    if ((ret = httpd_resp_send_chunk(req, s_html_volume_start,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;
    {
      char vol_str[8];
      snprintf(vol_str, sizeof(vol_str), "%u", nvs_get_volume());
      if ((ret = httpd_resp_send_chunk(req, vol_str,
                                       HTTPD_RESP_USE_STRLEN)) != ESP_OK)
        break;
    }
    if ((ret = httpd_resp_send_chunk(req, s_html_volume_end,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;
#endif

    if ((ret = httpd_resp_send_chunk(req, s_html_skip_version_start,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;
    if (nvs_get_skip_display_version()) {
      if ((ret = httpd_resp_send_chunk(req, "checked",
                                       HTTPD_RESP_USE_STRLEN)) != ESP_OK)
        break;
    }
    if ((ret = httpd_resp_send_chunk(req, s_html_skip_version_end,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;

    if ((ret = httpd_resp_send_chunk(req, s_html_skip_boot_start,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;
    if (nvs_get_skip_boot_animation()) {
      if ((ret = httpd_resp_send_chunk(req, "checked",
                                       HTTPD_RESP_USE_STRLEN)) != ESP_OK)
        break;
    }
    if ((ret = httpd_resp_send_chunk(req, s_html_skip_boot_end,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;

    // Send Part 4 (End)
    if ((ret = httpd_resp_send_chunk(req, s_html_part4,
                                     HTTPD_RESP_USE_STRLEN)) != ESP_OK)
      break;

    // Finish response
    ret = httpd_resp_send_chunk(req, NULL, 0);
  } while (0);

  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "Failed to send response chunk: %s", esp_err_to_name(ret));
    // On failure, response is likely broken and connection will be closed by
    // httpd.
  }

  return ret;
}

#define SCAN_MAX_APS 16
// Longest JSON form of an SSID: 32 bytes, each as \u00XX, plus the quotes
#define JSON_SSID_MAX (32 * 6 + 2)

// Writes s as a JSON string (with quotes) to out and returns its length. It
// never writes more than cap bytes; a string that does not fit is cut short.
static size_t json_string(char *out, size_t cap, const char *s) {
  static const char hex[] = "0123456789abcdef";
  size_t pos = 0;
  if (cap < 3) {
    if (cap > 0) out[0] = '\0';
    return 0;
  }
  out[pos++] = '"';
  // 6 bytes for the longest escape, 2 for the closing quote and the NUL
  for (; *s && pos + 8 <= cap; s++) {
    unsigned char ch = (unsigned char)*s;
    if (ch == '"' || ch == '\\') {
      out[pos++] = '\\';
      out[pos++] = (char)ch;
    } else if (ch < 0x20) {
      out[pos++] = '\\';
      out[pos++] = 'u';
      out[pos++] = '0';
      out[pos++] = '0';
      out[pos++] = hex[ch >> 4];
      out[pos++] = hex[ch & 0x0f];
    } else {
      out[pos++] = (char)ch;
    }
  }
  out[pos++] = '"';
  out[pos] = '\0';
  return pos;
}

// GET /scan -> {"cur":"<stored ssid>","aps":[{"s":"name","r":-60,"l":1},..]}
// The answer is sent one network at a time, so no buffer has to hold the
// whole list. A failed scan is answered with status 500.
static esp_err_t scan_handler(httpd_req_t *req) {
  // Prefer external RAM where there is some: boards with a 128x64 panel have
  // little internal RAM left
  wifi_ap_record_t *aps =
      heap_caps_calloc_prefer(SCAN_MAX_APS, sizeof(wifi_ap_record_t), 2,
                              MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
  if (aps == NULL) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Server Error");
    return ESP_FAIL;
  }

  int count = wifi_scan(aps, SCAN_MAX_APS);
  if (count < 0) {
    free(aps);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Scan failed");
    return ESP_FAIL;
  }

  // Large enough for the longest possible piece: the stored name or one
  // network, each with at most 32 bytes of fixed text around the name.
  char chunk[JSON_SSID_MAX + 32 + 1];
  char cur[MAX_SSID_LEN + 1] = {0};
  nvs_get_ssid(cur, sizeof(cur));

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  size_t pos = strlcpy(chunk, "{\"cur\":", sizeof(chunk));
  pos += json_string(chunk + pos, JSON_SSID_MAX + 1, cur);
  pos += strlcpy(chunk + pos, ",\"aps\":[", sizeof(chunk) - pos);
  esp_err_t ret = httpd_resp_send_chunk(req, chunk, pos);

  bool first = true;
  for (int i = 0; i < count && ret == ESP_OK; i++) {
    const char *ssid = (const char *)aps[i].ssid;
    if (ssid[0] == '\0') continue;  // hidden network
    bool seen = false;  // same name on several access points: keep strongest
    for (int j = 0; j < i; j++) {
      if (strcmp((const char *)aps[j].ssid, ssid) == 0) {
        seen = true;
        break;
      }
    }
    if (seen) continue;
    pos = strlcpy(chunk, first ? "{\"s\":" : ",{\"s\":", sizeof(chunk));
    pos += json_string(chunk + pos, JSON_SSID_MAX + 1, ssid);
    pos += snprintf(chunk + pos, sizeof(chunk) - pos, ",\"r\":%d,\"l\":%d}",
                    aps[i].rssi, aps[i].authmode == WIFI_AUTH_OPEN ? 0 : 1);
    ret = httpd_resp_send_chunk(req, chunk, pos);
    first = false;
  }
  free(aps);

  if (ret == ESP_OK) ret = httpd_resp_send_chunk(req, "]}", 2);
  if (ret == ESP_OK) ret = httpd_resp_send_chunk(req, NULL, 0);
  return ret;
}

static void url_decode(char *str) {
  char *src = str;
  char *dst = str;

  while (*src) {
    if (*src == '%' && src[1] && src[2]) {
      char hex[3] = {src[1], src[2], 0};
      *dst = (char)strtol(hex, NULL, 16);
      src += 3;
    } else if (*src == '+') {
      *dst = ' ';
      src++;
    } else {
      *dst = *src;
      src++;
    }
    dst++;
  }
  *dst = '\0';
}

static esp_err_t save_handler(httpd_req_t *req) {
  ESP_LOGI(TAG, "Processing form submission");

  char *buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
  if (buf == NULL) {
    ESP_LOGE(TAG, "Failed to allocate memory for form data");
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Server Error");
    return ESP_FAIL;
  }

  int ret, remaining = req->content_len;
  int received = 0;

  if (remaining > 4095) {
    ESP_LOGE(TAG, "Form data too large: %d bytes", remaining);
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Form data too large");
    free(buf);
    return ESP_FAIL;
  }

  while (remaining > 0) {
    ret = httpd_req_recv(req, buf + received, remaining);
    if (ret <= 0) {
      if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
        continue;
      }
      ESP_LOGE(TAG, "Failed to receive form data");
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                          "Failed to receive form data");
      free(buf);
      return ESP_FAIL;
    }
    received += ret;
    remaining -= ret;
  }

  buf[received] = '\0';
  ESP_LOGI(TAG, "Received form data (%d bytes)", received);

  // Buffers need to be large enough to hold URL-encoded data (roughly 3x size)
  char ssid[100] = {0};
  char password[200] = {0};
  char image_url[400] = {0};
  char swap_val[2] = {0};
  char touch_val[4] = {0};
  char touch_beep_val[4] = {0};
  char startup_sound_val[4] = {0};
  char skip_version_val[4] = {0};
  char skip_boot_val[4] = {0};
  bool swap_colors = false;
  bool disable_touch = false;
  bool touch_beep = false;
  bool startup_sound = false;
  bool skip_display_version = false;
  bool skip_boot_animation = false;

  // Use httpd_query_key_value to parse form data
  if (httpd_query_key_value(buf, "ssid", ssid, sizeof(ssid)) != ESP_OK) {
    ESP_LOGD(TAG, "SSID param missing");
  }

  if (httpd_query_key_value(buf, "password", password, sizeof(password)) !=
      ESP_OK) {
    ESP_LOGD(TAG, "Password param missing");
  }

  if (httpd_query_key_value(buf, "image_url", image_url, sizeof(image_url)) !=
      ESP_OK) {
    ESP_LOGD(TAG, "Image URL param missing");
  }

  if (httpd_query_key_value(buf, "swap_colors", swap_val, sizeof(swap_val)) ==
      ESP_OK) {
    swap_colors = (strcmp(swap_val, "1") == 0);
  }

  if (httpd_query_key_value(buf, "disable_touch", touch_val,
                            sizeof(touch_val)) == ESP_OK) {
    disable_touch = (strcmp(touch_val, "1") == 0);
  }

  if (httpd_query_key_value(buf, "touch_beep", touch_beep_val,
                            sizeof(touch_beep_val)) == ESP_OK) {
    touch_beep = (strcmp(touch_beep_val, "1") == 0);
  }

  if (httpd_query_key_value(buf, "startup_sound", startup_sound_val,
                            sizeof(startup_sound_val)) == ESP_OK) {
    startup_sound = (strcmp(startup_sound_val, "1") == 0);
  }

#ifdef BOARD_HAS_SPEAKER
  char volume_val[8] = {0};
  if (httpd_query_key_value(buf, "volume", volume_val, sizeof(volume_val)) ==
      ESP_OK) {
    char *end = NULL;
    long vol = strtol(volume_val, &end, 10);
    if (end != volume_val && *end == '\0' && vol >= 0 && vol <= 100) {
      nvs_set_volume((uint8_t)vol);
      beep_set_volume((uint8_t)vol);
      ESP_LOGI(TAG, "Volume set from AP portal: %ld%%", vol);
    }
  }
#endif

  if (httpd_query_key_value(buf, "skip_display_version", skip_version_val,
                            sizeof(skip_version_val)) == ESP_OK) {
    skip_display_version = (strcmp(skip_version_val, "1") == 0);
  }

  if (httpd_query_key_value(buf, "skip_boot_animation", skip_boot_val,
                            sizeof(skip_boot_val)) == ESP_OK) {
    skip_boot_animation = (strcmp(skip_boot_val, "1") == 0);
  }

  // Keep the stored value if a client omits the field, rather than resetting.
  color_order_t color_order = nvs_get_color_order();
  char color_order_val[8] = {0};
  if (httpd_query_key_value(buf, "color_order", color_order_val,
                            sizeof(color_order_val)) == ESP_OK) {
    if (nvs_color_order_from_string(color_order_val, &color_order) != ESP_OK) {
      ESP_LOGW(TAG, "Ignoring unknown color_order '%s'", color_order_val);
      color_order = nvs_get_color_order();
    }
  }

#ifdef CONFIG_ENABLE_WIREGUARD
  // WireGuard: a pasted configuration is checked before anything is saved, so
  // an incomplete paste cannot replace a working one
  char *wg_conf = heap_caps_malloc_prefer(3072, 2, MALLOC_CAP_SPIRAM,
                                          MALLOC_CAP_DEFAULT);
  bool wg_conf_new = false;
  bool wg_conf_bad = (wg_conf == NULL);
  if (wg_conf != NULL) {
    esp_err_t wg_err = httpd_query_key_value(buf, "wg_conf", wg_conf, 3072);
    if (wg_err == ESP_OK) {
      url_decode(wg_conf);
      const char *p = wg_conf;
      while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
      if (*p != '\0') {  // an empty field keeps the stored configuration
        wg_conf_new = strlen(wg_conf) <= MAX_WG_CONF_LEN &&
                      wg_conf_is_valid(wg_conf);
        wg_conf_bad = !wg_conf_new;
      }
    } else if (wg_err == ESP_ERR_HTTPD_RESULT_TRUNC) {
      wg_conf_bad = true;
    }
  }
  if (wg_conf_bad) {
    ESP_LOGW(TAG, "Rejected an incomplete or invalid WireGuard configuration");
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                        "The WireGuard configuration is incomplete or "
                        "invalid. Nothing was saved.");
    free(wg_conf);
    free(buf);
    return ESP_FAIL;
  }
  if (wg_conf_new && nvs_set_wg_conf(wg_conf) == ESP_OK) {
    ESP_LOGI(TAG, "New WireGuard configuration stored");
  }
  free(wg_conf);

  char wg_mode_val[4] = {0};
  if (httpd_query_key_value(buf, "wg_mode", wg_mode_val,
                            sizeof(wg_mode_val)) == ESP_OK &&
      wg_mode_val[0] >= '0' && wg_mode_val[0] <= '2' && wg_mode_val[1] == 0) {
    nvs_set_wg_mode((uint8_t)(wg_mode_val[0] - '0'));
  }
#endif

  url_decode(ssid);
  url_decode(password);
  url_decode(image_url);

  ESP_LOGI(TAG,
           "Received SSID: %s, Image URL: %s, Swap Colors: %s, Disable Touch: "
           "%s, Skip Version: %s, Skip Boot: %s",
           ssid, image_url, swap_colors ? "true" : "false",
           disable_touch ? "true" : "false",
           skip_display_version ? "true" : "false",
           skip_boot_animation ? "true" : "false");

  // An empty network name keeps the stored WiFi settings (so other settings
  // can be changed on their own); an empty password keeps the stored one if
  // the network name is unchanged.
  char stored_ssid[MAX_SSID_LEN + 1] = {0};
  nvs_get_ssid(stored_ssid, sizeof(stored_ssid));
  if (ssid[0] != '\0') {
    if (strcmp(ssid, stored_ssid) != 0 || password[0] != '\0') {
      nvs_set_ssid(ssid);
      nvs_set_password(password);
    }
  }
  nvs_set_image_url(strlen(image_url) < 6 ? NULL : image_url);
  nvs_set_swap_colors(swap_colors);
  nvs_set_disable_touch(disable_touch);
  nvs_set_touch_beep(touch_beep);
  nvs_set_startup_sound(startup_sound);
  nvs_set_skip_display_version(skip_display_version);
  nvs_set_skip_boot_animation(skip_boot_animation);
  nvs_set_color_order(color_order);
  ESP_LOGI(TAG, "Color Order: %s", nvs_color_order_to_string(color_order));
  nvs_save_settings();

  free(buf);

  httpd_resp_set_type(req, "text/html");
  httpd_resp_send(req, s_success_html, strlen(s_success_html));

  // Delay to allow response to be sent, then reboot
  ESP_LOGI(TAG, "Configuration saved - rebooting in 1 second...");
  vTaskDelay(pdMS_TO_TICKS(1000));
  esp_restart();

  return ESP_OK;
}

#define OTA_BUFFER_SIZE 1024

static esp_err_t update_handler(httpd_req_t *req) {
  esp_ota_handle_t update_handle = 0;
  const esp_partition_t *update_partition = NULL;
  char *buf = heap_caps_malloc(OTA_BUFFER_SIZE, MALLOC_CAP_SPIRAM);
  if (buf == NULL) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Alloc failed");
    return ESP_FAIL;
  }

  update_partition = esp_ota_get_next_update_partition(NULL);
  if (update_partition == NULL) {
    ESP_LOGE(TAG, "No OTA partition found");
    free(buf);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No partition");
    return ESP_FAIL;
  }

  ESP_LOGI(TAG, "Writing to partition subtype %d at offset 0x%lx",
           update_partition->subtype, update_partition->address);

  esp_err_t err =
      esp_ota_begin(update_partition, req->content_len, &update_handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_ota_begin failed (%s)", esp_err_to_name(err));
    free(buf);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "OTA begin failed");
    return ESP_FAIL;
  }

  int received;
  int remaining = req->content_len;

  while (remaining > 0) {
    received = httpd_req_recv(
        req, buf, (remaining < OTA_BUFFER_SIZE ? remaining : OTA_BUFFER_SIZE));
    if (received <= 0) {
      if (received == HTTPD_SOCK_ERR_TIMEOUT) {
        continue;
      }
      ESP_LOGE(TAG, "File receive failed");
      esp_ota_end(update_handle);
      free(buf);
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                          "Receive failed");
      return ESP_FAIL;
    }

    err = esp_ota_write(update_handle, buf, received);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "esp_ota_write failed (%s)", esp_err_to_name(err));
      esp_ota_end(update_handle);
      free(buf);
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Write failed");
      return ESP_FAIL;
    }

    remaining -= received;
  }

  free(buf);

  err = esp_ota_end(update_handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_ota_end failed (%s)", esp_err_to_name(err));
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA end failed");
    return ESP_FAIL;
  }

  err = esp_ota_set_boot_partition(update_partition);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_ota_set_boot_partition failed (%s)",
             esp_err_to_name(err));
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "Set boot failed");
    return ESP_FAIL;
  }

  ESP_LOGI(TAG, "OTA Success! Rebooting...");
  httpd_resp_send(req, "OK", 2);

  vTaskDelay(pdMS_TO_TICKS(1000));
  esp_restart();

  return ESP_OK;
}

static esp_err_t captive_portal_handler(httpd_req_t *req) {
  char *host_buf = NULL;
  bool serve_directly = false;

  size_t host_len = httpd_req_get_hdr_value_len(req, "Host");
  if (host_len > 0) {
    host_buf = malloc(host_len + 1);
    if (host_buf == NULL) {
      ESP_LOGE(TAG, "Failed to allocate memory for Host header");
    } else {
      if (httpd_req_get_hdr_value_str(req, "Host", host_buf, host_len + 1) !=
          ESP_OK) {
        free(host_buf);
        host_buf = NULL;
      }
    }
  }

  if (host_buf != NULL && (strcmp(host_buf, "10.10.0.1") == 0 ||
                           strstr(host_buf, "10.10.0.1") != NULL)) {
    serve_directly = true;
  }

  if (host_buf != NULL) {
    free(host_buf);
    host_buf = NULL;
  }

  if (serve_directly) {
    return root_handler(req);
  }

  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://10.10.0.1/");
  httpd_resp_send(req, NULL, 0);

  return ESP_OK;
}

void ap_init_netif(void) {
  esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();

  // Configure AP IP address to 10.10.0.1
  esp_netif_ip_info_t ip_info;
  IP4_ADDR(&ip_info.ip, 10, 10, 0, 1);
  IP4_ADDR(&ip_info.gw, 10, 10, 0, 1);
  IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);

  // Stop DHCP server before changing IP
  esp_netif_dhcps_stop(ap_netif);

  // Set the new IP address
  esp_err_t ap_err = esp_netif_set_ip_info(ap_netif, &ip_info);
  if (ap_err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to set AP IP info: %s", esp_err_to_name(ap_err));
  } else {
    ESP_LOGI(TAG, "AP IP address set to 10.10.0.1");
  }

  // Start DHCP server with new configuration
  esp_netif_dhcps_start(ap_netif);
}

void ap_configure(void) {
  // Set WiFi mode to AP+STA
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));

  // Configure AP with explicit settings
  wifi_config_t ap_config = {0};
  strcpy((char *)ap_config.ap.ssid, DEFAULT_AP_SSID);
  ap_config.ap.ssid_len = strlen(DEFAULT_AP_SSID);

  // Pick a random WiFi channel (1-11 for 2.4GHz)
  uint8_t random_channel = (esp_random() % 11) + 1;
  ap_config.ap.channel = random_channel;

  ap_config.ap.max_connection = 4;
  ap_config.ap.authmode = WIFI_AUTH_OPEN;
  ap_config.ap.beacon_interval = 100;

  ESP_LOGI(TAG, "Setting AP SSID: %s on channel %d", DEFAULT_AP_SSID,
           random_channel);
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
}

void ap_start_shutdown_timer(void) {
  if (s_ap_shutdown_timer != NULL) {
    xTimerDelete(s_ap_shutdown_timer, 0);
    s_ap_shutdown_timer = NULL;
  }

  s_ap_shutdown_timer =
      xTimerCreate("ap_shutdown_timer",
                   pdMS_TO_TICKS(2 * 60 * 1000),  // 2 minutes in milliseconds
                   pdFALSE,                       // One-shot timer
                   NULL,                          // No timer ID
                   ap_shutdown_timer_callback     // Callback function
      );

  if (s_ap_shutdown_timer != NULL) {
    if (xTimerStart(s_ap_shutdown_timer, 0) == pdPASS) {
      ESP_LOGI(TAG, "AP will automatically shut down in 2 minutes");
    } else {
      ESP_LOGE(TAG, "Failed to start AP shutdown timer");
      xTimerDelete(s_ap_shutdown_timer, 0);
      s_ap_shutdown_timer = NULL;
    }
  } else {
    ESP_LOGE(TAG, "Failed to create AP shutdown timer");
  }
}
