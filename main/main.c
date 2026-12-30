/*
 * Antigravity & Codex GUI Dual-Boot Touch Remote OS (Slot 1: ota_1 @ 0x420000)
 * Target: Waveshare ESP32-S3-Touch-AMOLED-2.16 (480x480 CO5300 AMOLED, CST9217/9220 Touch,
 *         ES8311 Speaker + ES7210 Dual Mic, AXP2101 PMU, 16 MB Flash, 8 MB Octal PSRAM).
 *
 * Security & NVS Isolation:
 *   - Opens Muse's NVS namespaces ("homehub" and "reply_tts") STRICTLY NVS_READONLY.
 *   - Stores bed selector in deck_fz and bonds via NimBLE; never logs or prints Wi-Fi passwords or bearer tokens.
 *   - Authenticates all PC Companion Bridge requests over TLS + 256-bit Bearer token.
 */

#include "esp_err.h" /* required before bsp/display.h */

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_touch.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "ag_remote";

#define REMOTE_VERSION "ag-codex-remote-1.4.2"
#define BRIDGE_DEFAULT_PORT 18766
#define AUDIO_SAMPLE_RATE 16000
#define AUDIO_CHANNELS 2
#define MAX_DICTATE_SECS 180
#define MAX_DICTATE_SAMPLES (AUDIO_SAMPLE_RATE * MAX_DICTATE_SECS)
#define AUDIO_CHUNK_FRAMES 320 /* 20 ms @ 16 kHz */

#define KEY3_GPIO GPIO_NUM_18
#define BOOT_GPIO GPIO_NUM_0

/* AXP2101 PMU registers (I2C 0x34) */
#define AXP2101_ADDR 0x34
#define REG_STATUS1 0x00
#define REG_STATUS2 0x01
#define REG_COMMON_CFG 0x10
#define REG_GAUGE_CTRL 0x18
#define REG_PWROFF_EN 0x22
#define REG_IRQ_LEVEL 0x27
#define REG_ADC_ENABLE 0x30
#define REG_VBAT_H 0x34
#define REG_VBAT_L 0x35
#define REG_INTEN2 0x41
#define REG_INTSTS2 0x49
#define REG_BAT_DETECT 0x68
#define REG_DCDC_ONOFF 0x80
#define REG_LDO_ONOFF0 0x90
#define REG_LDO_ONOFF1 0x91
#define REG_BAT_PERCENT 0xA4

#define PKEY_POS_EDGE (1u << 0)
#define PKEY_NEG_EDGE (1u << 1)
#define PKEY_LONG     (1u << 2)
#define PKEY_SHORT    (1u << 3)
#define PKEY_ALL      (PKEY_POS_EDGE | PKEY_NEG_EDGE | PKEY_LONG | PKEY_SHORT)

/* Saved Wi-Fi & Bridge Credentials (loaded strictly NVS_READONLY) */
#define MAX_SAVED_NETS 8
typedef struct {
    char ssid[33];
    char pass[65];
    bool hidden;
} saved_net_t;

static saved_net_t s_nets[MAX_SAVED_NETS];
static int s_net_count = 0;
static int s_cur_net = 0;

static char s_bridge_host[64] = "";
static int s_bridge_port = BRIDGE_DEFAULT_PORT;
/* Discovery can change the endpoint, never the HTTPS requirement. */
static char s_bearer_token[68] = "";
static uint8_t s_ca_der[1024];
static size_t s_ca_der_len = 0;

/* Live state */
static volatile bool s_wifi_connected = false;
static char s_local_ip[24] = "0.0.0.0";
static uint32_t s_local_broadcast = 0;
static volatile bool s_bridge_online = false;
static volatile bool s_ag_running = false;
static volatile bool s_cx_running = false;
static volatile int s_battery_pct = -1;
static volatile bool s_charging = false;
static volatile bool s_usb_present = false;
static volatile int s_batt_mv = -1;
static volatile unsigned s_pmu_status, s_pmu_charge, s_last_off;
static uint8_t s_panel_brightness;
static bool s_reserve_mode;

typedef struct {
    char id[17], title[48];
    bool choice;
} notice_t;
static notice_t s_notice;
static char s_dismiss[17], s_last_notice[17];
static lv_obj_t *s_notice_card, *s_notice_text;
static volatile unsigned s_push_count, s_notices;
static volatile bool s_inbox_dirty;

/* Target & auto-send selection */
enum { TARGET_ANTIGRAVITY = 0, TARGET_CODEX = 1, TARGET_BOTH = 2 };
static volatile int s_target = TARGET_ANTIGRAVITY;
static volatile bool s_auto_send = true;

/* Recording state */
static int16_t *s_pcm_buf = NULL;
static volatile size_t s_pcm_samples = 0;
static volatile bool s_recording = false;
static volatile bool s_touch_talk_held = false;
static volatile bool s_cancel_recording = false;
static volatile bool s_uploading = false;
static volatile int s_mic_level_pct = 0;
static volatile int s_rec_elapsed_sec = 0;

/* Dual-boot confirmation state */
static int64_t s_muse_arm_until_us = 0;

/* Hardware handles */
static i2c_master_dev_handle_t s_pmu_dev = NULL;
static esp_lcd_panel_io_handle_t s_lcd_io = NULL;
static esp_lcd_touch_handle_t s_tp = NULL;
static esp_codec_dev_handle_t s_spk = NULL;
static esp_codec_dev_handle_t s_mic = NULL;
static SemaphoreHandle_t s_audio_lock = NULL;

/* Network job queue */
typedef enum {
    JOB_ACTION = 0,
    JOB_DICTATE = 1,
    JOB_BED = 2,
} net_job_kind_t;

typedef struct {
    net_job_kind_t kind;
    char action[24];
    int target;
    bool auto_send;
    size_t pcm_samples;
    int bed_level;
    bool bed_ble;
    bool bed_auto_pc;
    uint32_t bed_epoch;
    int64_t bed_queued_at;
} net_job_t;

static QueueHandle_t s_job_queue = NULL;

/* LVGL widgets */
static lv_obj_t *s_lbl_conn = NULL;
static lv_obj_t *s_dot_conn = NULL;
static lv_obj_t *s_lbl_apps = NULL;
static lv_obj_t *s_batt_box = NULL;
static lv_obj_t *s_batt_fill = NULL;
static lv_obj_t *s_batt_nub = NULL;
static lv_obj_t *s_lbl_batt = NULL;
static lv_obj_t *s_btn_target[3] = { NULL, NULL, NULL };
static lv_obj_t *s_btn_autosend = NULL;
static lv_obj_t *s_lbl_autosend = NULL;
static lv_obj_t *s_card_mic = NULL;
static lv_obj_t *s_lbl_mic_title = NULL;
static lv_obj_t *s_lbl_mic_sub = NULL;
static lv_obj_t *s_bar_level = NULL;
static lv_obj_t *s_btn_muse = NULL;
static lv_obj_t *s_lbl_muse = NULL;

static char s_status_banner[160] = "Hold center card, KEY3, or PWR to dictate prompt";
static SemaphoreHandle_t s_state_lock = NULL;

static void secure_wipe(void *p, size_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    while (n--) {
        *b++ = 0;
    }
}

static void set_banner(const char *msg)
{
    if (!msg) return;
    if (s_state_lock) xSemaphoreTake(s_state_lock, portMAX_DELAY);
    snprintf(s_status_banner, sizeof(s_status_banner), "%s", msg);
    if (s_state_lock) xSemaphoreGive(s_state_lock);
}

static const char *target_slug(int t)
{
    if (t == TARGET_CODEX) return "codex";
    if (t == TARGET_BOTH) return "both";
    return "antigravity";
}

/* ---------------- Dual-Boot back to Slot 0 (Muse Mewtwo ota_0) ---------------- */

static bool boot_muse_available(void)
{
    const esp_partition_t *p = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    if (!p) return false;
    uint8_t hdr[16] = { 0 };
    return esp_partition_read(p, 0, hdr, sizeof(hdr)) == ESP_OK && hdr[0] == 0xE9;
}

static void fz_close_link(void);

static void prepare_clean_handoff_to_muse(void)
{
    s_recording = false;
    fz_close_link();
    if (s_audio_lock && xSemaphoreTake(s_audio_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_spk) {
            (void)esp_codec_dev_close(s_spk);
            s_spk = NULL;
        }
        if (s_mic) {
            (void)esp_codec_dev_close(s_mic);
            s_mic = NULL;
        }
        xSemaphoreGive(s_audio_lock);
    }
    gpio_set_level(BSP_POWER_AMP_IO, 0);
    gpio_set_direction(BSP_POWER_AMP_IO, GPIO_MODE_OUTPUT);
    gpio_set_level(BSP_POWER_AMP_IO, 0);
    if (s_lcd_io) {
        uint8_t zero = 0x00;
        (void)esp_lcd_panel_io_tx_param(s_lcd_io, (0x02 << 24) | (0x51 << 8), &zero, 1);
    }
    (void)esp_wifi_disconnect();
    (void)esp_wifi_stop();
    vTaskDelay(pdMS_TO_TICKS(60));
}

static void boot_muse_task(void *arg)
{
    (void)arg;
    const esp_partition_t *p = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    if (p) {
        uint8_t hdr[16] = { 0 };
        if (esp_partition_read(p, 0, hdr, sizeof(hdr)) == ESP_OK && hdr[0] == 0xE9) {
            if (esp_ota_set_boot_partition(p) == ESP_OK) {
                printf("@boot.muse ok\n");
                fflush(stdout);
                prepare_clean_handoff_to_muse();
                esp_restart();
            }
        }
    }
    printf("@boot.muse error\n");
    fflush(stdout);
    vTaskDelete(NULL);
}

static bool request_boot_muse(void)
{
    if (!boot_muse_available()) return false;
    /* Internal-SRAM stack required for flash write in esp_ota_set_boot_partition */
    return xTaskCreate(boot_muse_task, "boot_muse", 4096, NULL, 6, NULL) == pdPASS;
}

/* ---------------- AXP2101 PMU ---------------- */

static esp_err_t pmu_rd(uint8_t reg, uint8_t *val)
{
    if (!s_pmu_dev) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(s_pmu_dev, &reg, 1, val, 1, 50);
}

static esp_err_t pmu_wr(uint8_t reg, uint8_t val)
{
    if (!s_pmu_dev) return ESP_ERR_INVALID_STATE;
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_pmu_dev, buf, sizeof(buf), 50);
}

static bool s_pmu_16s_cleared = false;

static void pmu_set_key_shutdown(bool on)
{
    if (!s_pmu_dev) return;
    uint8_t v = 0;
    if (pmu_rd(REG_PWROFF_EN, &v) == ESP_OK) {
        (void)pmu_wr(REG_PWROFF_EN, on ? (v | (1u << 1)) : (v & ~(1u << 1)));
    }
    if (on == s_pmu_16s_cleared && pmu_rd(REG_COMMON_CFG, &v) == ESP_OK) {
        v &= ~0x03u;
        if (on) {
            if (pmu_wr(REG_COMMON_CFG, v | (1u << 2)) == ESP_OK) s_pmu_16s_cleared = false;
        } else if (v & (1u << 2)) {
            if (pmu_wr(REG_COMMON_CFG, v & ~(1u << 2)) == ESP_OK) s_pmu_16s_cleared = true;
        }
    }
}

static unsigned pmu_poll_key(void)
{
    uint8_t sts = 0;
    if (!s_pmu_dev || pmu_rd(REG_INTSTS2, &sts) != ESP_OK) return 0;
    sts &= PKEY_ALL;
    if (!sts) return 0;
    (void)pmu_wr(REG_INTSTS2, sts);
    return sts;
}

static void pmu_update_battery(void)
{
    uint8_t s1 = 0, s2 = 0, pct = 0;
    if (!s_pmu_dev) return;
    if (pmu_rd(REG_STATUS1, &s1) != ESP_OK || pmu_rd(REG_STATUS2, &s2) != ESP_OK) return;
    bool batt = (s1 & (1u << 3)) != 0;
    s_pmu_status = s1;
    s_pmu_charge = s2;
    uint8_t hi, lo;
    if (batt && pmu_rd(REG_VBAT_H, &hi) == ESP_OK && pmu_rd(REG_VBAT_L, &lo) == ESP_OK) {
        int mv = ((hi & 31) << 8) | lo;
        if (mv > 0) s_batt_mv = mv;
    } else if (!batt) {
        s_batt_mv = -1;
    }
    s_usb_present = (s1 & (1u << 5)) != 0;
    s_charging = batt && (((s2 >> 5) & 0x3u) == 0x1u);
    if (batt && pmu_rd(REG_BAT_PERCENT, &pct) == ESP_OK && pct <= 100) {
        s_battery_pct = (int)pct;
    } else {
        s_battery_pct = -1;
    }
}

static void pmu_init(i2c_master_bus_handle_t bus)
{
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AXP2101_ADDR,
        .scl_speed_hz = 400000,
    };
    if (i2c_master_bus_add_device(bus, &cfg, &s_pmu_dev) != ESP_OK) {
        ESP_LOGW(TAG, "AXP2101 not detected on I2C bus");
        return;
    }
    uint8_t v = 0;
    if (pmu_rd(REG_IRQ_LEVEL, &v) != ESP_OK) {
        s_pmu_dev = NULL;
        return;
    }
    (void)pmu_wr(REG_IRQ_LEVEL, (v & ~0x0Cu) | (3u << 2)); /* 10s hardware fallback */
    if (pmu_rd(REG_INTEN2, &v) == ESP_OK) {
        (void)pmu_wr(REG_INTEN2, v | PKEY_ALL);
        (void)pmu_wr(REG_INTSTS2, PKEY_ALL);
    }
    if (pmu_rd(REG_BAT_DETECT, &v) == ESP_OK && !(v & 0x01)) (void)pmu_wr(REG_BAT_DETECT, v | 0x01);
    if (pmu_rd(REG_ADC_ENABLE, &v) == ESP_OK && !(v & 0x01)) (void)pmu_wr(REG_ADC_ENABLE, v | 0x01);
    if (pmu_rd(REG_GAUGE_CTRL, &v) == ESP_OK && !(v & 0x08)) (void)pmu_wr(REG_GAUGE_CTRL, v | 0x08);

    /* Keep DCDC1 (VCC3V3) and ALDO1 (A3V3 codecs) */
    uint8_t dc = 0, ldo0 = 0, ldo1 = 0;
    if (pmu_rd(REG_DCDC_ONOFF, &dc) == ESP_OK &&
        pmu_rd(REG_LDO_ONOFF0, &ldo0) == ESP_OK &&
        pmu_rd(REG_LDO_ONOFF1, &ldo1) == ESP_OK) {
        (void)pmu_wr(REG_DCDC_ONOFF, dc & (0xE0u | 0x01u));
        (void)pmu_wr(REG_LDO_ONOFF0, ldo0 & 0x01u);
        (void)pmu_wr(REG_LDO_ONOFF1, ldo1 & ~0x01u);
    }
    (void)pmu_poll_key();
    pmu_set_key_shutdown(true);
    uint8_t off = 0;
    if (pmu_rd(0x21, &off) == ESP_OK) s_last_off = off;
    pmu_update_battery();
    ESP_LOGI(TAG, "AXP2101 PMU ready (battery=%d%%, usb=%d)", s_battery_pct, (int)s_usb_present);
}

/* ---------------- NVS Read-Only Credential Loader ---------------- */

static void add_saved_net(const char *ssid, const char *pass, bool hidden)
{
    if (!ssid || !ssid[0] || strlen(ssid) > 32 || s_net_count >= MAX_SAVED_NETS) return;
    for (int i = 0; i < s_net_count; i++) {
        if (strcmp(s_nets[i].ssid, ssid) == 0) return;
    }
    snprintf(s_nets[s_net_count].ssid, sizeof(s_nets[s_net_count].ssid), "%s", ssid);
    snprintf(s_nets[s_net_count].pass, sizeof(s_nets[s_net_count].pass), "%s", pass ? pass : "");
    s_nets[s_net_count].hidden = hidden;
    s_net_count++;
}

static void parse_host_from_url(const char *url, char *out_host, size_t cap)
{
    if (!url || !out_host || !cap) return;
    const char *p = strstr(url, "://");
    p = p ? (p + 3) : url;
    size_t i = 0;
    while (p[i] && p[i] != ':' && p[i] != '/' && i + 1 < cap) {
        out_host[i] = p[i];
        i++;
    }
    out_host[i] = '\0';
}

static void load_nvs_readonly_config(void)
{
    nvs_handle_t h;
    if (nvs_open("homehub", NVS_READONLY, &h) == ESP_OK) {
        char ssid[33] = { 0 };
        char pass[65] = { 0 };
        char hidden[4] = { 0 };
        size_t len = sizeof(ssid);
        if (nvs_get_str(h, "ssid", ssid, &len) == ESP_OK && ssid[0]) {
            len = sizeof(pass);
            if (nvs_get_str(h, "password", pass, &len) != ESP_OK) pass[0] = '\0';
            len = sizeof(hidden);
            bool is_hid = (nvs_get_str(h, "wifi_hidden", hidden, &len) == ESP_OK && hidden[0] == '1');
            add_saved_net(ssid, pass, is_hid);
            secure_wipe(pass, sizeof(pass));
        }
        size_t jlen = 0;
        if (nvs_get_str(h, "wifi_others", NULL, &jlen) == ESP_OK && jlen > 2 && jlen <= 4096) {
            char *jbuf = (char *)calloc(1, jlen + 1);
            if (jbuf && nvs_get_str(h, "wifi_others", jbuf, &jlen) == ESP_OK) {
                cJSON *root = cJSON_Parse(jbuf);
                if (cJSON_IsArray(root)) {
                    cJSON *item = NULL;
                    cJSON_ArrayForEach(item, root) {
                        cJSON *s = cJSON_GetObjectItemCaseSensitive(item, "s");
                        cJSON *p = cJSON_GetObjectItemCaseSensitive(item, "p");
                        cJSON *hid = cJSON_GetObjectItemCaseSensitive(item, "h");
                        if (cJSON_IsString(s) && s->valuestring) {
                            add_saved_net(
                                s->valuestring,
                                (cJSON_IsString(p) && p->valuestring) ? p->valuestring : "",
                                cJSON_IsTrue(hid));
                        }
                    }
                }
                if (root) cJSON_Delete(root);
            }
            if (jbuf) {
                secure_wipe(jbuf, jlen);
                free(jbuf);
            }
        }
        nvs_close(h);
    }

    if (nvs_open("reply_tts", NVS_READONLY, &h) == ESP_OK) {
        char url[192] = { 0 };
        size_t len = sizeof(url);
        if (nvs_get_str(h, "url", url, &len) == ESP_OK && url[0]) {
            parse_host_from_url(url, s_bridge_host, sizeof(s_bridge_host));
        }
        len = sizeof(s_bearer_token);
        if (nvs_get_str(h, "token", s_bearer_token, &len) != ESP_OK) {
            s_bearer_token[0] = '\0';
        }
        len = sizeof(s_ca_der);
        if (nvs_get_blob(h, "ca", s_ca_der, &len) == ESP_OK && len > 0) {
            s_ca_der_len = len;
        }
        nvs_close(h);
    }

    ESP_LOGI(TAG, "Loaded %d saved Wi-Fi profile(s), default PC host=%s, TLS cert=%u B",
             s_net_count, s_bridge_host[0] ? s_bridge_host : "(discover)", (unsigned)s_ca_der_len);
}

/* ---------------- Audio (ES8311 Speaker + ES7210 Dual Mic) ---------------- */

static void audio_init(void)
{
    s_audio_lock = xSemaphoreCreateMutex();
    s_spk = bsp_audio_codec_speaker_init();
    s_mic = bsp_audio_codec_microphone_init();
    if (!s_spk || !s_mic) {
        ESP_LOGW(TAG, "Audio codec init incomplete (spk=%p mic=%p)", s_spk, s_mic);
        return;
    }
    esp_codec_dev_sample_info_t fs = {
        .sample_rate = AUDIO_SAMPLE_RATE,
        .channel = AUDIO_CHANNELS,
        .bits_per_sample = 16,
    };
    if (esp_codec_dev_open(s_spk, &fs) == ESP_CODEC_DEV_OK) {
        esp_codec_dev_set_out_vol(s_spk, 88);
    }
    if (esp_codec_dev_open(s_mic, &fs) == ESP_CODEC_DEV_OK) {
        esp_codec_dev_set_in_gain(s_mic, 30.0f);
    }
    ESP_LOGI(TAG, "ES8311 speaker + ES7210 dual-mic opened @ 16 kHz");
}

static void play_chirp(float freq_hz, int duration_ms, int amp)
{
    if (!s_spk || !s_audio_lock) return;
    if (xSemaphoreTake(s_audio_lock, pdMS_TO_TICKS(100)) != pdTRUE) return;
    int total_frames = (AUDIO_SAMPLE_RATE * duration_ms) / 1000;
    int16_t stereo[160 * 2];
    int pos = 0;
    while (pos < total_frames) {
        int chunk = total_frames - pos;
        if (chunk > 160) chunk = 160;
        for (int i = 0; i < chunk; i++) {
            float t = (float)(pos + i) / (float)AUDIO_SAMPLE_RATE;
            float env = 1.0f;
            int idx = pos + i;
            if (idx < 64) env = (float)idx / 64.0f;
            else if (total_frames - idx < 96) env = (float)(total_frames - idx) / 96.0f;
            int16_t s = (int16_t)(sinf(2.0f * 3.14159265f * freq_hz * t) * (float)amp * env);
            stereo[2 * i] = s;
            stereo[2 * i + 1] = s;
        }
        (void)esp_codec_dev_write(s_spk, stereo, chunk * 2 * sizeof(int16_t));
        pos += chunk;
    }
    xSemaphoreGive(s_audio_lock);
}

/* ---------------- Display & CST9217/9220 Touch ---------------- */

static esp_err_t amoled_touch_read(esp_lcd_touch_handle_t tp, esp_lcd_touch_point_data_t *points,
                                   uint8_t *count, uint8_t max_count, void *user_ctx)
{
    (void)user_ctx;
    static esp_lcd_touch_point_data_t s_last[5];
    static uint8_t s_last_n;
    static uint8_t s_errs;
    if (esp_lcd_touch_read_data(tp) == ESP_OK &&
        esp_lcd_touch_get_data(tp, points, count, max_count) == ESP_OK) {
        s_errs = 0;
        s_last_n = *count < 5 ? *count : 5;
        memcpy(s_last, points, s_last_n * sizeof(*points));
        return ESP_OK;
    }
    if (s_last_n && ++s_errs < 3) {
        *count = s_last_n < max_count ? s_last_n : max_count;
        memcpy(points, s_last, *count * sizeof(*points));
    } else {
        s_last_n = 0;
        s_errs = 0;
        *count = 0;
    }
    return ESP_OK;
}

static void round_area_cb(lv_event_t *e)
{
    lv_area_t *a = (lv_area_t *)lv_event_get_param(e);
    a->x1 &= ~1;
    a->y1 &= ~1;
    a->x2 |= 1;
    a->y2 |= 1;
}

static bool display_init(void)
{
    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_stack_size = 16 * 1024;
    adapter_cfg.stack_in_psram = true;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) return false;

    esp_lcd_panel_handle_t panel = NULL;
    const bsp_display_config_t panel_cfg = {
        .max_transfer_sz = BSP_LCD_H_RES * 24 * sizeof(uint16_t),
    };
    if (bsp_display_new(&panel_cfg, &panel, &s_lcd_io) != ESP_OK) return false;

    /* Drop CO5300 out of BSP default 100% + HBM immediately before first frame flush. */
    uint8_t hbm_off = 0x00;
    uint8_t safe_boot_brightness = 0x24;
    (void)esp_lcd_panel_io_tx_param(s_lcd_io, (0x02 << 24) | (0x63 << 8), &hbm_off, 1);
    (void)esp_lcd_panel_io_tx_param(s_lcd_io, (0x02 << 24) | (0x51 << 8), &safe_boot_brightness, 1);

    esp_lv_adapter_display_config_t disp_cfg = {
        .panel = panel,
        .panel_io = s_lcd_io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = BSP_LCD_H_RES,
            .ver_res = BSP_LCD_V_RES,
            .buffer_height = 24,
            .use_psram = false,
            .enable_ppa_accel = false,
            .require_double_buffer = true,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    if (!disp) return false;
    lv_display_add_event_cb(disp, round_area_cb, LV_EVENT_INVALIDATE_AREA, NULL);

    const bsp_display_cfg_t touch_cfg = {
        .touch_flags = { .swap_xy = 1, .mirror_y = 1 },
    };
    if (bsp_touch_new(&touch_cfg, &s_tp) != ESP_OK) return false;

    esp_lv_adapter_touch_config_t tp_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, s_tp);
    tp_cfg.callbacks.custom_touch_read = amoled_touch_read;
    if (!esp_lv_adapter_register_touch(&tp_cfg)) return false;
    if (esp_lv_adapter_start() != ESP_OK) return false;

    s_panel_brightness = 0; /* applied by refresh_ui after the initial battery read */
    return true;
}

/* ---------------- Touch Deck UI Callbacks & Layout ---------------- */

static void enqueue_action(const char *action_name)
{
    if (!s_job_queue || !action_name) return;
    net_job_t job = { 0 };
    job.kind = JOB_ACTION;
    snprintf(job.action, sizeof(job.action), "%s", action_name);
    job.target = s_target;
    job.auto_send = s_auto_send;
    if (xQueueSend(s_job_queue, &job, 0) == pdTRUE) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Sent [%s] -> %s", action_name, target_slug(job.target));
        set_banner(msg);
    }
}

static void on_target_clicked(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx >= 0 && idx <= 2) {
        s_target = idx;
    }
}

static void on_autosend_clicked(lv_event_t *e)
{
    (void)e;
    s_auto_send = !s_auto_send;
}

static void on_action_clicked(lv_event_t *e)
{
    const char *act = (const char *)lv_event_get_user_data(e);
    if (s_recording && act && strcmp(act, "stop") == 0) {
        s_cancel_recording = true;
        set_banner("Recording cancelled - nothing sent");
        return;
    }
    enqueue_action(act);
}

static void on_muse_clicked(lv_event_t *e)
{
    (void)e;
    int64_t now = esp_timer_get_time();
    if (now < s_muse_arm_until_us) {
        set_banner("Switching to Muse Mewtwo OS...");
        (void)request_boot_muse();
    } else {
        s_muse_arm_until_us = now + 4000000LL;
        set_banner("Tap MUSE OS again within 4s to switch boot slot");
    }
}

static void on_mic_card_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_touch_talk_held = true;
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_touch_talk_held = false;
    }
}

static lv_obj_t *make_card_btn(lv_obj_t *parent, int x, int y, int w, int h,
                               uint32_t bg_hex, const char *title, const char *sub,
                               lv_event_cb_t cb, const void *user_data)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_radius(btn, 14, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(0x334155), 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(0x38BDF8), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 2, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 6, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    if (cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, (void *)user_data);
    }

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, title);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xF8FAFC), 0);
    if (sub && sub[0]) {
        lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 6);
        lv_obj_t *lsub = lv_label_create(btn);
        lv_label_set_text(lsub, sub);
        lv_obj_set_style_text_font(lsub, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(lsub, lv_color_hex(0xCBD5E1), 0);
        lv_obj_align(lsub, LV_ALIGN_BOTTOM_MID, 0, -4);
    } else {
        lv_obj_center(lbl);
    }
    return btn;
}

static void dismiss_notice(void)
{
    if (!s_state_lock) return;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    if (s_notice.id[0] && !s_dismiss[0]) {
        memcpy(s_dismiss, s_notice.id, sizeof(s_dismiss));
        memset(&s_notice, 0, sizeof(s_notice));
        s_inbox_dirty = true;
    }
    xSemaphoreGive(s_state_lock);
}

static void on_dismiss(lv_event_t *e)
{
    (void)e;
    dismiss_notice(); /* local UI only. Never send an approve/action event. */
}

#include "bed_ui.h"

static void build_ui(void)
{
    if (esp_lv_adapter_lock(1000) != ESP_OK) return;

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x070B14), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* Row 1: Top Status Bar (y=8..40) */
    s_dot_conn = lv_obj_create(scr);
    lv_obj_set_pos(s_dot_conn, 14, 15);
    lv_obj_set_size(s_dot_conn, 12, 12);
    lv_obj_set_style_radius(s_dot_conn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_dot_conn, lv_color_hex(0xF59E0B), 0);
    lv_obj_set_style_border_width(s_dot_conn, 0, 0);

    s_lbl_conn = lv_label_create(scr);
    lv_obj_set_pos(s_lbl_conn, 32, 11);
    lv_obj_set_width(s_lbl_conn, 208);
    lv_label_set_long_mode(s_lbl_conn, LV_LABEL_LONG_DOT);
    lv_label_set_text(s_lbl_conn, "Joining Wi-Fi...");
    lv_obj_set_style_text_font(s_lbl_conn, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_conn, lv_color_hex(0xE2E8F0), 0);

    s_lbl_apps = lv_label_create(scr);
    lv_obj_set_pos(s_lbl_apps, 246, 12);
    lv_label_set_text(s_lbl_apps, "AG:-- CX:--");
    lv_obj_set_style_text_font(s_lbl_apps, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_apps, lv_color_hex(0x94A3B8), 0);

    s_batt_box = lv_obj_create(scr);
    lv_obj_remove_style_all(s_batt_box);
    lv_obj_set_size(s_batt_box, 26, 13);
    lv_obj_set_style_border_width(s_batt_box, 2, 0);
    lv_obj_set_style_border_color(s_batt_box, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_radius(s_batt_box, 3, 0);
    lv_obj_set_style_pad_all(s_batt_box, 2, 0);
    lv_obj_clear_flag(s_batt_box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_batt_box, LV_ALIGN_TOP_RIGHT, -68, 13);

    s_batt_fill = lv_obj_create(s_batt_box);
    lv_obj_remove_style_all(s_batt_fill);
    lv_obj_set_height(s_batt_fill, lv_pct(100));
    lv_obj_set_width(s_batt_fill, 0);
    lv_obj_set_style_bg_opa(s_batt_fill, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_batt_fill, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_radius(s_batt_fill, 1, 0);
    lv_obj_clear_flag(s_batt_fill, LV_OBJ_FLAG_CLICKABLE);

    s_batt_nub = lv_obj_create(scr);
    lv_obj_remove_style_all(s_batt_nub);
    lv_obj_set_size(s_batt_nub, 3, 6);
    lv_obj_set_style_bg_opa(s_batt_nub, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_batt_nub, lv_color_hex(0x38BDF8), 0);
    lv_obj_clear_flag(s_batt_nub, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(s_batt_nub, LV_ALIGN_TOP_RIGHT, -64, 17);

    s_lbl_batt = lv_label_create(scr);
    lv_obj_align(s_lbl_batt, LV_ALIGN_TOP_RIGHT, -12, 11);
    lv_label_set_text(s_lbl_batt, "--%");
    lv_obj_set_style_text_font(s_lbl_batt, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_batt, lv_color_hex(0x38BDF8), 0);

    /* The banner never covers the mic, target controls, or battery indicator. */
    s_notice_card = lv_button_create(scr);
    lv_obj_set_pos(s_notice_card, 8, 2);
    lv_obj_set_size(s_notice_card, 380, 41);
    lv_obj_set_style_radius(s_notice_card, 10, 0);
    lv_obj_set_style_shadow_width(s_notice_card, 0, 0);
    lv_obj_set_style_pad_all(s_notice_card, 0, 0);
    lv_obj_add_flag(s_notice_card, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_notice_card, on_dismiss, LV_EVENT_CLICKED, NULL);
    s_notice_text = lv_label_create(s_notice_card);
    lv_obj_set_style_text_font(s_notice_text, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_notice_text, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(s_notice_text);

    /* Row 2: Target Selector Pills + Auto-Send Toggle (y=46..92) */
    static const char *const kTargets[3] = { "ANTIGRAV", "CODEX", "BOTH" };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = lv_button_create(scr);
        lv_obj_set_pos(b, 12 + i * 114, 46);
        lv_obj_set_size(b, 108, 44);
        lv_obj_set_style_radius(b, 12, 0);
        lv_obj_set_style_border_width(b, 2, 0);
        lv_obj_set_style_border_color(b, lv_color_hex(0x38BDF8), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(b, LV_OPA_80, LV_STATE_PRESSED);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_add_event_cb(b, on_target_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, kTargets[i]);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_center(l);
        s_btn_target[i] = b;
    }

    s_btn_autosend = lv_button_create(scr);
    lv_obj_set_pos(s_btn_autosend, 354, 46);
    lv_obj_set_size(s_btn_autosend, 114, 44);
    lv_obj_set_style_radius(s_btn_autosend, 12, 0);
    lv_obj_set_style_border_width(s_btn_autosend, 1, 0);
    lv_obj_set_style_border_color(s_btn_autosend, lv_color_hex(0x334155), 0);
    lv_obj_set_style_border_color(s_btn_autosend, lv_color_hex(0x38BDF8), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(s_btn_autosend, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(s_btn_autosend, 0, 0);
    lv_obj_add_event_cb(s_btn_autosend, on_autosend_clicked, LV_EVENT_CLICKED, NULL);
    s_lbl_autosend = lv_label_create(s_btn_autosend);
    lv_label_set_text(s_lbl_autosend, "SEND: ON");
    lv_obj_set_style_text_font(s_lbl_autosend, &lv_font_montserrat_14, 0);
    lv_obj_center(s_lbl_autosend);

    /* Row 3: Center Hero Voice Dictation Card (y=100..226) */
    s_card_mic = lv_button_create(scr);
    lv_obj_set_pos(s_card_mic, 12, 100);
    lv_obj_set_size(s_card_mic, 330, 126);
    lv_obj_set_style_radius(s_card_mic, 18, 0);
    lv_obj_set_style_bg_color(s_card_mic, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_border_width(s_card_mic, 2, 0);
    lv_obj_set_style_border_color(s_card_mic, lv_color_hex(0x00E5FF), 0);
    lv_obj_set_style_shadow_width(s_card_mic, 0, 0);
    lv_obj_clear_flag(s_card_mic, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_card_mic, on_mic_card_event, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_card_mic, on_mic_card_event, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_card_mic, on_mic_card_event, LV_EVENT_PRESS_LOST, NULL);

    s_lbl_mic_title = lv_label_create(s_card_mic);
    lv_label_set_text(s_lbl_mic_title, "HOLD TO DICTATE PROMPT");
    lv_obj_set_style_text_font(s_lbl_mic_title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_lbl_mic_title, lv_color_hex(0x38BDF8), 0);
    lv_obj_align(s_lbl_mic_title, LV_ALIGN_TOP_MID, 0, 8);

    s_lbl_mic_sub = lv_label_create(s_card_mic);
    lv_obj_set_width(s_lbl_mic_sub, 308);
    lv_label_set_long_mode(s_lbl_mic_sub, LV_LABEL_LONG_DOT);
    lv_label_set_text(s_lbl_mic_sub, s_status_banner);
    lv_obj_set_style_text_align(s_lbl_mic_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_lbl_mic_sub, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_mic_sub, lv_color_hex(0xE2E8F0), 0);
    lv_obj_align(s_lbl_mic_sub, LV_ALIGN_CENTER, 0, 8);

    s_bar_level = lv_bar_create(s_card_mic);
    lv_obj_set_size(s_bar_level, 294, 10);
    lv_obj_align(s_bar_level, LV_ALIGN_BOTTOM_MID, 0, -6);
    lv_bar_set_range(s_bar_level, 0, 100);
    lv_bar_set_value(s_bar_level, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_bar_level, lv_color_hex(0x1E293B), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bar_level, lv_color_hex(0x00E5FF), LV_PART_INDICATOR);

    /* Rows 4-6: 3x3 Tactile Action Deck (y=236..470) */
    const int x0 = 12, dx = 154, y0 = 236, dy = 80, cw = 148, ch = 74;
    make_card_btn(scr, x0 + 0 * dx, y0 + 0 * dy, cw, ch, 0x065F46, "APPROVE", "Proceed / Run", on_action_clicked, "approve");
    make_card_btn(scr, x0 + 1 * dx, y0 + 0 * dy, cw, ch, 0x991B1B, "STOP", "Esc / Reject", on_action_clicked, "stop");
    make_card_btn(scr, x0 + 2 * dx, y0 + 0 * dy, cw, ch, 0x0369A1, "FOCUS APP", "Open Window", on_action_clicked, "focus");

    make_card_btn(scr, x0 + 0 * dx, y0 + 1 * dy, cw, ch, 0x3730A3, "NEW CHAT", "Fresh Thread", on_action_clicked, "new_chat");
    make_card_btn(scr, x0 + 1 * dx, y0 + 1 * dy, cw, ch, 0x0F766E, "/plan", "Step Plan", on_action_clicked, "plan");
    make_card_btn(scr, x0 + 2 * dx, y0 + 1 * dy, cw, ch, 0xB45309, "/boost", "Deep Think", on_action_clicked, "boost");

    make_card_btn(scr, x0 + 0 * dx, y0 + 2 * dy, cw, ch, 0x1E293B, "SCROLL UP", "Page Up", on_action_clicked, "scroll_up");
    make_card_btn(scr, x0 + 1 * dx, y0 + 2 * dy, cw, ch, 0x1E293B, "SCROLL DN", "Page Down", on_action_clicked, "scroll_down");

    s_btn_muse = lv_button_create(scr);
    lv_obj_set_pos(s_btn_muse, x0 + 2 * dx, y0 + 2 * dy);
    lv_obj_set_size(s_btn_muse, cw, ch);
    lv_obj_set_style_radius(s_btn_muse, 14, 0);
    lv_obj_set_style_bg_color(s_btn_muse, lv_color_hex(0x581C87), 0);
    lv_obj_set_style_border_width(s_btn_muse, 1, 0);
    lv_obj_set_style_border_color(s_btn_muse, lv_color_hex(0xC084FC), 0);
    lv_obj_set_style_shadow_width(s_btn_muse, 0, 0);
    lv_obj_add_event_cb(s_btn_muse, on_muse_clicked, LV_EVENT_CLICKED, NULL);
    s_lbl_muse = lv_label_create(s_btn_muse);
    lv_label_set_text(s_lbl_muse, "MUSE OS\nMewtwo");
    lv_obj_set_style_text_align(s_lbl_muse, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_lbl_muse, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_muse, lv_color_hex(0xFAF5FF), 0);
    lv_obj_center(s_lbl_muse);
    bed_init(scr);

    esp_lv_adapter_unlock();
}

static void refresh_ui(void)
{
    if (!s_lbl_conn || esp_lv_adapter_lock(30) != ESP_OK) return;

    if (bed_visible && bed_via_ble) {
        lv_obj_set_style_bg_color(s_dot_conn, lv_color_hex(0x5EEAD4), 0);
        lv_label_set_text(s_lbl_conn, "Bed / Bluetooth");
    } else if (!s_wifi_connected) {
        lv_obj_set_style_bg_color(s_dot_conn, lv_color_hex(0xF59E0B), 0);
        char buf[64];
        snprintf(buf, sizeof(buf), "Wi-Fi: %s...", s_net_count ? s_nets[s_cur_net].ssid : "No NVS SSID");
        lv_label_set_text(s_lbl_conn, buf);
    } else if (!s_bridge_online) {
        lv_obj_set_style_bg_color(s_dot_conn, lv_color_hex(0x38BDF8), 0);
        char buf[64];
        snprintf(buf, sizeof(buf), "Wi-Fi OK (%s) -> PC?", s_local_ip);
        lv_label_set_text(s_lbl_conn, buf);
    } else {
        lv_obj_set_style_bg_color(s_dot_conn, lv_color_hex(0x10B981), 0);
        char buf[96];
        snprintf(buf, sizeof(buf), "PC %.56s", s_bridge_host);
        lv_label_set_text(s_lbl_conn, buf);
    }

    char apps[32];
    snprintf(apps, sizeof(apps), "AG:%s  CX:%s",
             s_ag_running ? "ON" : "--",
             s_cx_running ? "ON" : "--");
    lv_label_set_text(s_lbl_apps, apps);
    lv_obj_set_style_text_color(s_lbl_apps,
        (s_ag_running || s_cx_running) ? lv_color_hex(0x34D399) : lv_color_hex(0x94A3B8), 0);

    char batt[24];
    bool batt_low_ui = (s_battery_pct >= 0 && !s_usb_present && (s_battery_pct <= 15 || (s_batt_mv > 0 && s_batt_mv < 3350)));
    uint32_t batt_hex = batt_low_ui ? 0xEF4444 : (s_charging ? 0x10B981 : 0x38BDF8);
    if (s_battery_pct >= 0) {
        snprintf(batt, sizeof(batt), "%d%%%s", s_battery_pct, s_charging ? "+" : "");
        if (s_batt_box && s_batt_nub && s_batt_fill) {
            lv_obj_clear_flag(s_batt_box, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_batt_nub, LV_OBJ_FLAG_HIDDEN);
            int pct_c = s_battery_pct < 4 ? 4 : (s_battery_pct > 100 ? 100 : s_battery_pct);
            lv_obj_set_width(s_batt_fill, (18 * pct_c) / 100);
            lv_obj_set_style_border_color(s_batt_box, lv_color_hex(batt_hex), 0);
            lv_obj_set_style_bg_color(s_batt_nub, lv_color_hex(batt_hex), 0);
            lv_obj_set_style_bg_color(s_batt_fill, lv_color_hex(batt_hex), 0);
        }
    } else {
        snprintf(batt, sizeof(batt), "USB");
        if (s_batt_box && s_batt_nub) {
            lv_obj_add_flag(s_batt_box, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_batt_nub, LV_OBJ_FLAG_HIDDEN);
        }
    }
    lv_label_set_text(s_lbl_batt, batt);
    lv_obj_set_style_text_color(s_lbl_batt, lv_color_hex(batt_hex), 0);

    static const uint32_t kActiveColors[3] = { 0x0284C7, 0x059669, 0x7C3AED };
    for (int i = 0; i < 3; i++) {
        bool sel = (s_target == i);
        lv_obj_set_style_bg_color(s_btn_target[i],
            lv_color_hex(sel ? kActiveColors[i] : 0x111827), 0);
        lv_obj_set_style_border_color(s_btn_target[i],
            lv_color_hex(sel ? 0xE0F2FE : 0x334155), 0);
    }

    lv_obj_set_style_bg_color(s_btn_autosend,
        lv_color_hex(s_auto_send ? 0x065F46 : 0x334155), 0);
    lv_label_set_text(s_lbl_autosend, s_auto_send ? "SEND: ON" : "DRAFT");

    if (s_recording) {
        lv_obj_set_style_bg_color(s_card_mic, lv_color_hex(0x450A0A), 0);
        lv_obj_set_style_border_color(s_card_mic, lv_color_hex(0xF87171), 0);
        char tbuf[64];
        int elapsed = s_rec_elapsed_sec;
        snprintf(tbuf, sizeof(tbuf), "RECORDING  %d:%02d / 3:00", elapsed / 60, elapsed % 60);
        lv_label_set_text(s_lbl_mic_title, tbuf);
        lv_obj_set_style_text_color(s_lbl_mic_title, lv_color_hex(0xFCA5A5), 0);
        lv_bar_set_value(s_bar_level, s_mic_level_pct, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(s_bar_level, lv_color_hex(0xEF4444), LV_PART_INDICATOR);
    } else if (s_uploading) {
        lv_obj_set_style_bg_color(s_card_mic, lv_color_hex(0x1E1B4B), 0);
        lv_obj_set_style_border_color(s_card_mic, lv_color_hex(0xA78BFA), 0);
        lv_label_set_text(s_lbl_mic_title, "TRANSCRIBING ON PC...");
        lv_obj_set_style_text_color(s_lbl_mic_title, lv_color_hex(0xC4B5FD), 0);
        lv_bar_set_value(s_bar_level, 100, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(s_bar_level, lv_color_hex(0xA78BFA), LV_PART_INDICATOR);
    } else {
        lv_obj_set_style_bg_color(s_card_mic, lv_color_hex(0x0F172A), 0);
        lv_obj_set_style_border_color(s_card_mic, lv_color_hex(0x00E5FF), 0);
        lv_label_set_text(s_lbl_mic_title, "HOLD TO DICTATE PROMPT");
        lv_obj_set_style_text_color(s_lbl_mic_title, lv_color_hex(0x38BDF8), 0);
        lv_bar_set_value(s_bar_level, 0, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(s_bar_level, lv_color_hex(0x00E5FF), LV_PART_INDICATOR);
    }

    char banner_copy[160];
    notice_t note;
    if (s_state_lock) xSemaphoreTake(s_state_lock, portMAX_DELAY);
    snprintf(banner_copy, sizeof(banner_copy), "%s", s_status_banner);
    note = s_notice;
    if (s_state_lock) xSemaphoreGive(s_state_lock);
    if (note.id[0]) {
        lv_label_set_text(s_notice_text, note.title);
        lv_obj_set_style_bg_color(s_notice_card, lv_color_hex(note.choice ? 0x92400E : 0x065F46), 0);
        lv_obj_clear_flag(s_notice_card, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_notice_card, LV_OBJ_FLAG_HIDDEN);
    }
    bool low = s_battery_pct == 0 || (s_batt_mv > 0 && s_batt_mv < 3350);
    bool idle = !s_recording && !s_uploading && lv_display_get_inactive_time(NULL) > 30000;
    static unsigned last_notices;
    static int64_t wake_until;
    if (s_notices != last_notices) {
        last_notices = s_notices;
        wake_until = esp_timer_get_time() + 14000000;
    }
    uint8_t brightness = low ? (s_usb_present ? 92 : 52) : (s_usb_present ? 224 : 158);
    if (idle && esp_timer_get_time() > wake_until) brightness = low ? 28 : 64;
    if (s_lcd_io && brightness != s_panel_brightness &&
        esp_lcd_panel_io_tx_param(s_lcd_io, (0x02 << 24) | (0x51 << 8), &brightness, 1) == ESP_OK) {
        s_panel_brightness = brightness;
    }
    if (low && !s_recording && !s_uploading &&
        (!strncmp(banner_copy, "Hold center", 11) || s_reserve_mode)) {
        snprintf(banner_copy, sizeof(banner_copy), "%s   %d mV",
                 s_charging ? "Battery low - charging" : "Battery low - connect USB", s_batt_mv);
    }
    lv_label_set_text(s_lbl_mic_sub, banner_copy);

    bed_tick();
    bool armed = esp_timer_get_time() < s_muse_arm_until_us;
    lv_obj_set_style_bg_color(s_btn_muse, lv_color_hex(armed ? 0x9333EA : 0x581C87), 0);
    lv_label_set_text(s_lbl_muse, armed ? "TAP AGAIN\n-> MUSE" : "MUSE OS\nMewtwo");

    esp_lv_adapter_unlock();
}

/* ---------------- Wi-Fi Multi-SSID Manager ---------------- */

static int s_retry_on_cur_net = 0;

static void wifi_apply_net(int idx)
{
    if (s_net_count <= 0) return;
    if (idx < 0 || idx >= s_net_count) idx = 0;
    s_cur_net = idx;

    wifi_config_t wc = { 0 };
    size_t slen = strnlen(s_nets[idx].ssid, sizeof(wc.sta.ssid));
    size_t plen = strnlen(s_nets[idx].pass, sizeof(wc.sta.password) - 1);
    memcpy(wc.sta.ssid, s_nets[idx].ssid, slen);
    memcpy(wc.sta.password, s_nets[idx].pass, plen);
    wc.sta.scan_method = s_nets[idx].hidden ? WIFI_ALL_CHANNEL_SCAN : WIFI_FAST_SCAN;
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    secure_wipe(&wc, sizeof(wc));
    esp_wifi_connect();
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        wifi_apply_net(0);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_wifi_connected = false;
        s_bridge_online = false;
        if (s_net_count > 0) {
            s_retry_on_cur_net++;
            int next = s_cur_net;
            if (s_retry_on_cur_net >= 2 && s_net_count > 1) {
                s_retry_on_cur_net = 0;
                next = (s_cur_net + 1) % s_net_count;
            }
            wifi_apply_net(next);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_local_ip, sizeof(s_local_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_local_broadcast = ev->ip_info.ip.addr | ~ev->ip_info.netmask.addr;
        s_retry_on_cur_net = 0;
        s_wifi_connected = true;
        ESP_LOGI(TAG, "Wi-Fi connected (%s), IP=%s", s_nets[s_cur_net].ssid, s_local_ip);
    }
}

static void wifi_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
    if (s_net_count > 0) {
        ESP_ERROR_CHECK(esp_wifi_start());
    } else {
        set_banner("No Wi-Fi saved in NVS; configure Wi-Fi in Muse OS first");
    }
}

/* ---------------- UDP Auto-Discovery & Pinned-TLS HTTPS Bridge Client ---------------- */

static bool udp_discover_bridge(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) return false;

    int bc = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bc, sizeof(bc));
    struct timeval tv = { .tv_sec = 0, .tv_usec = 800000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    const char *probe = "AG_DECK_DISCOVER";
    if (s_local_broadcast && s_local_broadcast != htonl(INADDR_BROADCAST)) {
        struct sockaddr_in sub = {
            .sin_family = AF_INET,
            .sin_port = htons(BRIDGE_DEFAULT_PORT),
            .sin_addr.s_addr = s_local_broadcast,
        };
        sendto(sock, probe, strlen(probe), 0, (struct sockaddr *)&sub, sizeof(sub));
    }
    struct sockaddr_in dest = {
        .sin_family = AF_INET,
        .sin_port = htons(BRIDGE_DEFAULT_PORT),
        .sin_addr.s_addr = htonl(INADDR_BROADCAST),
    };
    sendto(sock, probe, strlen(probe), 0, (struct sockaddr *)&dest, sizeof(dest));

    char rx[256] = { 0 };
    struct sockaddr_in src = { 0 };
    socklen_t slen = sizeof(src);
    int n = recvfrom(sock, rx, sizeof(rx) - 1, 0, (struct sockaddr *)&src, &slen);
    close(sock);
    if (n <= 0) return false;
    rx[n] = '\0';

    cJSON *root = cJSON_Parse(rx);
    if (!root) return false;
    cJSON *svc = cJSON_GetObjectItemCaseSensitive(root, "service");
    bool ok = false;
    if (cJSON_IsString(svc) && svc->valuestring &&
        (strcmp(svc->valuestring, "ag-codex-remote-bridge") == 0 ||
         strcmp(svc->valuestring, "ag_codex_bridge") == 0)) {
        cJSON *port = cJSON_GetObjectItemCaseSensitive(root, "port");
        cJSON *tls = cJSON_GetObjectItemCaseSensitive(root, "tls");
        if (cJSON_IsTrue(tls) && cJSON_IsNumber(port) && port->valueint == BRIDGE_DEFAULT_PORT) {
            inet_ntoa_r(src.sin_addr, s_bridge_host, sizeof(s_bridge_host));
            ok = true;
        }
    }
    cJSON_Delete(root);
    return ok;
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} http_acc_t;

static esp_err_t http_ev_cb(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data && evt->data_len > 0) {
        http_acc_t *acc = (http_acc_t *)evt->user_data;
        size_t copy = (size_t)evt->data_len;
        if (acc->len + copy + 1 > acc->cap) {
            copy = (acc->cap > acc->len + 1) ? (acc->cap - acc->len - 1) : 0;
        }
        if (copy > 0) {
            memcpy(acc->buf + acc->len, evt->data, copy);
            acc->len += copy;
            acc->buf[acc->len] = '\0';
        }
    }
    return ESP_OK;
}

static int bridge_http_call(const char *path, esp_http_client_method_t method,
                            const char *content_type, const void *body, size_t body_len,
                            char *resp_out, size_t resp_cap, int timeout_ms)
{
    if (!s_wifi_connected || !s_bridge_host[0]) return -1;

    char url[256];
    if (!s_ca_der_len || !s_bearer_token[0]) return -1;
    snprintf(url, sizeof(url), "https://%s:%d%s", s_bridge_host, s_bridge_port, path);

    http_acc_t acc = { .buf = resp_out, .len = 0, .cap = resp_cap };
    if (resp_out && resp_cap) resp_out[0] = '\0';

    esp_http_client_config_t cfg = {
        .url = url,
        .method = method,
        .timeout_ms = timeout_ms,
        .event_handler = http_ev_cb,
        .user_data = (resp_out && resp_cap) ? &acc : NULL,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
        .disable_auto_redirect = true,
    };
    {
        cfg.cert_der = (const char *)s_ca_der;
        cfg.cert_len = s_ca_der_len;
        cfg.skip_cert_common_name_check = true; /* Cert is pinned by DER; allow DHCP IP shifts */
    }

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return -1;

    if (s_bearer_token[0]) {
        char auth[100];
        snprintf(auth, sizeof(auth), "Bearer %s", s_bearer_token);
        esp_http_client_set_header(client, "Authorization", auth);
        secure_wipe(auth, sizeof(auth));
    }
    if (content_type) {
        esp_http_client_set_header(client, "Content-Type", content_type);
    }
    if (body && body_len > 0) {
        esp_http_client_set_post_field(client, (const char *)body, (int)body_len);
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = (err == ESP_OK) ? esp_http_client_get_status_code(client) : -1;
    esp_http_client_cleanup(client);
    return status;
}

/* The UDP hint carries no message. Confirm state only over authenticated TLS. */
static int open_hint_socket(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (fd < 0) return -1;
    struct sockaddr_in local = { .sin_family = AF_INET, .sin_port = htons(18767),
                                 .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool have_hint(int fd)
{
    if (fd < 0) return false;
    struct sockaddr_in src = {0};
    socklen_t len = sizeof(src);
    char hint[32];
    int n = recvfrom(fd, hint, sizeof(hint), MSG_DONTWAIT, (struct sockaddr *)&src, &len);
    if (n != 12 || memcmp(hint, "DECK_REFRESH", 12) != 0 ||
        src.sin_port != htons(BRIDGE_DEFAULT_PORT) || src.sin_addr.s_addr != inet_addr(s_bridge_host)) return false;
    ++s_push_count;
    return true;
}

static void apply_notice(cJSON *alert)
{
    notice_t next = {0};
    if (cJSON_IsObject(alert)) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(alert, "id"));
        const char *app = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(alert, "app"));
        const char *kind = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(alert, "kind"));
        if (!id || strlen(id) != 16 || strspn(id, "0123456789abcdef") != 16 || !app || !kind) return;
        const char *name = !strcmp(app, "codex") ? "Codex" : !strcmp(app, "antigravity") ? "Antigravity" :
                           !strcmp(app, "test") ? "Test" : NULL;
        next.choice = !strcmp(kind, "choice");
        if (!name || (!next.choice && strcmp(kind, "ready"))) return;
        memcpy(next.id, id, 17);
        snprintf(next.title, sizeof(next.title), "%s   %s   Dismiss", name, next.choice ? "Choice needed" : "Response ready");
    } else if (!cJSON_IsNull(alert)) return;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    bool fresh = false;
    if (!s_dismiss[0]) {
        fresh = next.id[0] && strcmp(next.id, s_last_notice);
        if (fresh) {
            memcpy(s_last_notice, next.id, 17);
            ++s_notices;
        }
        s_notice = next;
    }
    xSemaphoreGive(s_state_lock);
    if (fresh && !s_recording && !s_uploading && (s_usb_present || s_battery_pct > 3)) {
        play_chirp(next.choice ? 880.0f : 659.0f, 65, 1450);
    }
}

static void poll_bridge_status(void)
{
    if (!s_wifi_connected) return;
    if (!s_bridge_host[0] || !s_bridge_online) (void)udp_discover_bridge();
    if (!s_bridge_host[0]) return;
    char ack[17];
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    memcpy(ack, s_dismiss, sizeof(ack));
    xSemaphoreGive(s_state_lock);
    char resp[512];
    if (ack[0] && bridge_http_call("/api/dismiss", HTTP_METHOD_POST, "text/plain",
                                   ack, 16, resp, sizeof(resp), 3500) == 200) {
        xSemaphoreTake(s_state_lock, portMAX_DELAY);
        if (!strcmp(ack, s_dismiss)) s_dismiss[0] = 0;
        xSemaphoreGive(s_state_lock);
    }
    int code = bridge_http_call("/api/status?alerts=1", HTTP_METHOD_GET, NULL, NULL, 0,
                                resp, sizeof(resp), 3500);
    cJSON *root = code == 200 ? cJSON_Parse(resp) : NULL;
    s_bridge_online = root && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ok"));
    if (s_bridge_online) {
        s_ag_running = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "antigravity_open"));
        s_cx_running = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "codex_open"));
        apply_notice(cJSON_GetObjectItemCaseSensitive(root, "alert"));
    }
    cJSON_Delete(root);
}

#include "bed_ble.h"
#include "bed_http.h"

static void network_worker_task(void *arg)
{
    (void)arg;
    int64_t last_poll_us = 0;
    int hint_fd = open_hint_socket();
    bool hinted = false;
    unsigned failures = 0;
    for (;;) {
        net_job_t job;
        if (xQueueReceive(s_job_queue, &job, pdMS_TO_TICKS(250)) == pdTRUE) {
            if (job.kind == JOB_BED) {
                if (job.bed_ble) {
                    bed_result_t r = {0};
                    const char *st = fz_call(&job, &r);
                    bool can_pc = job.bed_auto_pc && s_wifi_connected &&
                                  bridge_creds_ready() &&
                                  (!strcmp(st, "range") || !strcmp(st, "radio"));
                    if (can_pc) {
                        fz_close_link();
                        bed_call(&job, true);
                    } else {
                        xQueueOverwrite(bed_results, &r);
                    }
                } else {
                    fz_close_link();
                    bed_call(&job, false);
                }
                hinted = true;
                continue;
            }
            if (!s_wifi_connected) {
                set_banner("Wi-Fi offline - waiting for connection");
                s_uploading = false;
                continue;
            }
            if (!s_bridge_online) {
                (void)udp_discover_bridge();
            }
            char resp[768];
            if (job.kind == JOB_ACTION) {
                char body[160];
                snprintf(body, sizeof(body),
                         "{\"target\":\"%s\",\"action\":\"%s\",\"auto_send\":%s}",
                         target_slug(job.target), job.action, job.auto_send ? "true" : "false");
                int code = bridge_http_call("/api/action", HTTP_METHOD_POST, "application/json",
                                            body, strlen(body), resp, sizeof(resp), 5000);
                if (code == 200) {
                    s_bridge_online = true;
                    play_chirp(1046.5f, 35, 4500);
                    char msg[96];
                    snprintf(msg, sizeof(msg), "OK: %s -> %s", job.action, target_slug(job.target));
                    set_banner(msg);
                } else {
                    s_bridge_online = false;
                    play_chirp(330.0f, 70, 5000);
                    char msg[96];
                    snprintf(msg, sizeof(msg), "PC Bridge unreachable (HTTP %d)", code);
                    set_banner(msg);
                }
            } else if (job.kind == JOB_DICTATE) {
                char path[128];
                snprintf(path, sizeof(path), "/api/dictate?target=%s&auto_send=%d&rate=%d",
                         target_slug(job.target), job.auto_send ? 1 : 0, AUDIO_SAMPLE_RATE);
                int code = bridge_http_call(path, HTTP_METHOD_POST, "application/octet-stream",
                                            s_pcm_buf, job.pcm_samples * sizeof(int16_t),
                                            resp, sizeof(resp), 35000);
                s_uploading = false;
                if (code == 200) {
                    s_bridge_online = true;
                    cJSON *root = cJSON_Parse(resp);
                    cJSON *txt = root ? cJSON_GetObjectItemCaseSensitive(root, "transcript") : NULL;
                    if (!txt && root) txt = cJSON_GetObjectItemCaseSensitive(root, "text");
                    if (cJSON_IsString(txt) && txt->valuestring && txt->valuestring[0]) {
                        play_chirp(1174.6f, 45, 5000);
                        set_banner(txt->valuestring);
                    } else {
                        set_banner("(No speech detected - hold closer and try again)");
                    }
                    if (root) cJSON_Delete(root);
                } else {
                    s_bridge_online = false;
                    play_chirp(330.0f, 70, 5000);
                    char msg[96];
                    snprintf(msg, sizeof(msg), "Dictation upload failed (HTTP %d)", code);
                    set_banner(msg);
                }
            }
            hinted = true;
        }

        int64_t now = esp_timer_get_time();
        if (fz.handle != BLE_HS_CONN_HANDLE_NONE &&
            (!bed_visible || !bed_via_ble || now - fz_last_io_us > 60000000LL)) {
            fz_close_link();
        }
        if (have_hint(hint_fd)) hinted = true;
        int64_t interval = s_bridge_online ? (hint_fd >= 0 ? 15000000LL : 4000000LL)
                                           : (1500000LL << failures);
        if (!s_recording && !s_uploading && s_wifi_connected &&
            (!last_poll_us || now - last_poll_us >= interval ||
             ((hinted || s_inbox_dirty) && now - last_poll_us >= 500000))) {
            hinted = false;
            s_inbox_dirty = false;
            poll_bridge_status();
            last_poll_us = esp_timer_get_time();
            if (s_bridge_online) failures = 0;
            else if (failures < 3) ++failures;
        }
    }
}

/* ---------------- Push-to-Talk Voice Capture + Button Task ---------------- */

static void input_and_voice_task(void *arg)
{
    (void)arg;
    bool pwr_held = false, released = true;
    int64_t last_batt_us = 0;
    int16_t stereo_in[AUDIO_CHUNK_FRAMES * 2];
    float dc_est = 0.0f;
    int64_t rec_start_us = 0;

    for (;;) {
        /* Poll AXP2101 PWR key edges */
        unsigned pmu_ev = pmu_poll_key();
        if (pmu_ev & PKEY_NEG_EDGE) {
            pwr_held = true;
            pmu_set_key_shutdown(false); /* allow up to 180s hold without PMIC power-off */
        }
        if (pmu_ev & PKEY_POS_EDGE) {
            pwr_held = false;
            pmu_set_key_shutdown(true);
        }

        bool key3_held = (gpio_get_level(KEY3_GPIO) == 0);
        bool held = s_touch_talk_held || key3_held || pwr_held;
        if (bed_visible && held) released = false;
        if (!held) released = true;
        bool want_talk = released && !s_uploading && held && !s_reserve_mode && !bed_visible && !bed_working;

        if (want_talk && !s_recording && s_pcm_buf && s_mic) {
            s_pcm_samples = 0;
            s_rec_elapsed_sec = 0;
            s_mic_level_pct = 0;
            dc_est = 0.0f;
            play_chirp(660.0f, 35, 4500);
            play_chirp(880.0f, 35, 4500);
            rec_start_us = esp_timer_get_time();
            s_recording = true;
            set_banner("Listening... release to transcribe & send to PC");
        }

        if (s_recording) {
            if (s_cancel_recording) {
                s_recording = false;
                s_cancel_recording = false;
                s_pcm_samples = 0;
                s_touch_talk_held = false;
                released = false;
                play_chirp(440.0f, 45, 3800);
                set_banner("Recording cancelled - nothing sent");
            } else if (want_talk && s_pcm_samples + AUDIO_CHUNK_FRAMES <= MAX_DICTATE_SAMPLES) {
                if (xSemaphoreTake(s_audio_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                    int rc = esp_codec_dev_read(s_mic, stereo_in, sizeof(stereo_in));
                    xSemaphoreGive(s_audio_lock);
                    if (rc == ESP_CODEC_DEV_OK) {
                        int32_t peak = 0;
                        for (int i = 0; i < AUDIO_CHUNK_FRAMES; i++) {
                            float raw = 0.5f * ((float)stereo_in[2 * i] + (float)stereo_in[2 * i + 1]);
                            dc_est = 0.995f * dc_est + 0.005f * raw;
                            float clean = (raw - dc_est) * 1.6f;
                            if (clean > 32767.0f) clean = 32767.0f;
                            if (clean < -32768.0f) clean = -32768.0f;
                            int16_t s = (int16_t)clean;
                            s_pcm_buf[s_pcm_samples++] = s;
                            int32_t a = s < 0 ? -s : s;
                            if (a > peak) peak = a;
                        }
                        int pct = (int)((peak * 100) / 14000);
                        if (pct > 100) pct = 100;
                        s_mic_level_pct = pct;
                    }
                }
                s_rec_elapsed_sec = (int)((esp_timer_get_time() - rec_start_us) / 1000000LL);
                refresh_ui();
                continue; /* tight 20 ms I2S read cadence */
            } else {
                s_recording = false;
                released = false;
                play_chirp(987.8f, 40, 4500);
                if (s_pcm_samples >= (AUDIO_SAMPLE_RATE / 3)) { /* >= 330 ms */
                    s_uploading = true;
                    net_job_t job = {
                        .kind = JOB_DICTATE,
                        .target = s_target,
                        .auto_send = s_auto_send,
                        .pcm_samples = s_pcm_samples,
                    };
                    if (xQueueSend(s_job_queue, &job, 0) != pdTRUE) {
                        s_uploading = false;
                        set_banner("Busy sending previous request");
                    }
                } else {
                    set_banner("Hold slightly longer to dictate a voice prompt");
                }
            }
        }

        int64_t now = esp_timer_get_time();
        if (now - last_batt_us >= 1800000LL) {
            last_batt_us = now;
            pmu_update_battery();
        }
        refresh_ui();
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

/* ---------------- USB Serial/JTAG Console (>version, >status, >boot=muse) ---------------- */

static bool save_reply_tts_str(const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open("reply_tts", NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_str(h, key, val) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

static bool save_reply_tts_blob(const char *key, const void *buf, size_t len)
{
    nvs_handle_t h;
    if (nvs_open("reply_tts", NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_blob(h, key, buf, len) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

static void handle_console_cmd(const char *cmd)
{
    while (*cmd == '>' || isspace((unsigned char)*cmd)) cmd++;
    if (strcmp(cmd, "version") == 0) {
        printf("@version %s\n", REMOTE_VERSION);
    } else if (strcmp(cmd, "bridge.status") == 0) {
        bool ready = s_ca_der_len > 0 && s_bearer_token[0] != '\0';
        printf("@bridge.status {\"has_url\":%s,\"has_token\":%s,\"ca_bytes\":%u,\"host\":\"%s\",\"online\":%s,\"ready\":%s}\n",
               s_bridge_host[0] ? "true" : "false",
               s_bearer_token[0] ? "true" : "false",
               (unsigned)s_ca_der_len,
               s_bridge_host,
               s_bridge_online ? "true" : "false",
               ready ? "true" : "false");
    } else if (strncmp(cmd, "bridge.url=", 11) == 0) {
        const char *url = cmd + 11;
        if (strncmp(url, "https://", 8) == 0 && strlen(url) < 192 && save_reply_tts_str("url", url)) {
            parse_host_from_url(url, s_bridge_host, sizeof(s_bridge_host));
            printf("@bridge.url saved\n");
        } else {
            printf("@bridge.url error\n");
        }
    } else if (strncmp(cmd, "bridge.token=", 13) == 0) {
        const char *tok = cmd + 13;
        size_t tlen = strlen(tok);
        if (tlen >= 12 && tlen < sizeof(s_bearer_token) && save_reply_tts_str("token", tok)) {
            strlcpy(s_bearer_token, tok, sizeof(s_bearer_token));
            printf("@bridge.token saved\n");
        } else {
            printf("@bridge.token error\n");
        }
    } else if (strncmp(cmd, "bridge.cert=", 12) == 0) {
        const char *b64 = cmd + 12;
        uint8_t der[1024];
        size_t olen = 0;
        if (mbedtls_base64_decode(der, sizeof(der), &olen, (const unsigned char *)b64, strlen(b64)) == 0 &&
            olen > 0 && save_reply_tts_blob("ca", der, olen)) {
            memcpy(s_ca_der, der, olen);
            s_ca_der_len = olen;
            printf("@bridge.cert saved\n");
        } else {
            printf("@bridge.cert error\n");
        }
        secure_wipe(der, sizeof(der));
    } else if (strcmp(cmd, "bed.forget") == 0) {
        fz_forget_saved();
        bed_bt_saved = false;
        bed_candidate[0] = 0;
        bed_bonded = false;
        printf("@bed.forget ok\n");
    } else if (strcmp(cmd, "status") == 0) {
        printf("@status {\"mode\":\"remote_deck\",\"version\":\"%s\",\"wifi\":\"%s\",\"ip\":\"%s\","
               "\"pc\":\"%s\",\"pc_online\":%s,\"antigravity\":%s,\"codex\":%s,\"battery_pct\":%d}\n",
               REMOTE_VERSION,
               s_wifi_connected ? "Connected" : "Connecting",
               s_local_ip,
               s_bridge_host,
               s_bridge_online ? "true" : "false",
               s_ag_running ? "true" : "false",
               s_cx_running ? "true" : "false",
               s_battery_pct);
    } else if (strcmp(cmd, "diagnostics") == 0) {
        notice_t note;
        xSemaphoreTake(s_state_lock, portMAX_DELAY);
        note = s_notice;
        xSemaphoreGive(s_state_lock);
        printf("@diagnostics {\"uptime\":%u,\"reset\":%d,\"battery_mv\":%d,\"usb\":%d,"
               "\"charging\":%d,\"state0\":%u,\"state1\":%u,\"last_off\":%u,"
               "\"brightness\":%u,\"reserve\":%d,\"notices\":%u,\"push\":%u,"
               "\"notice\":\"%s\",\"free\":%u,\"busy\":%d}\n",
               (unsigned)(esp_timer_get_time()/1000000), (int)esp_reset_reason(), s_batt_mv,
               s_usb_present, s_charging, s_pmu_status, s_pmu_charge, s_last_off,
               s_panel_brightness, s_reserve_mode, s_notices, s_push_count, note.title,
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), s_recording || s_uploading || bed_working);
    } else if (!strcmp(cmd, "bed.open") || !strcmp(cmd, "bed.close") || !strcmp(cmd, "bed.status") || !strcmp(cmd, "bed.scan") || !strcmp(cmd, "bed.pc")) {
        if (esp_lv_adapter_lock(200) == ESP_OK) {
            if (!strcmp(cmd, "bed.open")) bed_show(true);
            if (!strcmp(cmd, "bed.close")) bed_show(false);
            if (bed_visible && !bed_working && !bed_check_at &&
                (!strcmp(cmd,"bed.scan") || !strcmp(cmd,"bed.pc"))) {
                bed_via_ble = !strcmp(cmd,"bed.scan");
                bed_candidate[0]=0;
                bed_revision[0]=0;
                memset(bed_live,0,sizeof(bed_live));
                memset(bed_target,0,sizeof(bed_target));
                bed_request(bed_via_ble ? BED_SCAN : -1);
            }
            printf("@bed {\"open\":%d,\"busy\":%d,\"state\":\"%s\",\"readings\":%d,"
                   "\"mode\":\"%s\",\"saved\":%d,\"bonded\":%d,\"mtu\":%u,\"bytes\":%u,\"side\":%d}\n",
                   (int)bed_visible, (int)bed_working, bed_code, bed_revision[0] ? 2 : 0,
                   bed_via_ble ? "ble" : "pc", (int)bed_bt_saved, (int)bed_bonded,
                   (unsigned)bed_last_mtu,(unsigned)bed_last_bytes,bed_last_side);
            esp_lv_adapter_unlock();
        }
    } else if (strcmp(cmd, "notice.dismiss") == 0) {
        dismiss_notice();
        printf("@notice.dismiss ok\n");
    } else if (strcmp(cmd, "boot=muse") == 0) {
        if (!request_boot_muse()) {
            printf("@boot.muse empty\n");
        }
    } else if (cmd[0]) {
        printf("@remote unknown_cmd\n");
    }
    fflush(stdout);
}

static void console_task(void *arg)
{
    (void)arg;
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 2048;
    if (usb_serial_jtag_driver_install(&cfg) == ESP_OK) {
        usb_serial_jtag_vfs_use_driver();
    }
    char line[1280];
    size_t pos = 0;
    for (;;) {
        uint8_t ch = 0;
        if (usb_serial_jtag_read_bytes(&ch, 1, pdMS_TO_TICKS(200)) == 1) {
            if (ch == '\r' || ch == '\n') {
                if (pos > 0) {
                    line[pos] = '\0';
                    handle_console_cmd(line);
                    pos = 0;
                }
            } else if (pos + 1 < sizeof(line)) {
                line[pos++] = (char)ch;
            }
        }
    }
}

/* ---------------- Entry Point ---------------- */

void app_main(void)
{
    /* Confirm OTA slot validity immediately so bootloader rollback never reverts ota_1 unintentionally */
    (void)esp_ota_mark_app_valid_cancel_rollback();

    /* Configure BOOT (GPIO0) and KEY3 (GPIO18) buttons */
    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << BOOT_GPIO) | (1ULL << KEY3_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn_cfg);

    /* Untethered dual-boot startup chord: holding BOOT + KEY3 for 400 ms switches back to ota_0 (Muse) */
    if (gpio_get_level(BOOT_GPIO) == 0 && gpio_get_level(KEY3_GPIO) == 0) {
        bool held = true;
        for (int i = 0; i < 20; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
            if (gpio_get_level(BOOT_GPIO) != 0 || gpio_get_level(KEY3_GPIO) != 0) {
                held = false;
                break;
            }
        }
        if (held && boot_muse_available()) {
            const esp_partition_t *p = esp_partition_find_first(
                ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
            if (p && esp_ota_set_boot_partition(p) == ESP_OK) {
                ESP_LOGI(TAG, "BOOT+KEY3 startup chord detected -> switching to ota_0 (Muse Mewtwo)");
                gpio_set_level(BSP_POWER_AMP_IO, 0);
                gpio_set_direction(BSP_POWER_AMP_IO, GPIO_MODE_OUTPUT);
                gpio_set_level(BSP_POWER_AMP_IO, 0);
                esp_restart();
            }
        }
    }

    s_state_lock = xSemaphoreCreateMutex();
    s_job_queue = xQueueCreate(8, sizeof(net_job_t));
    bed_results = xQueueCreate(1, sizeof(bed_result_t));

    /* Initialize NVS (never erase Muse's NVS partition!) and read Wi-Fi + Bridge credentials NVS_READONLY */
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_flash_init returned %s (leaving NVS untouched)", esp_err_to_name(nvs_err));
    } else {
        load_nvs_readonly_config();
    }

    bed_bt_saved = fz_load(NULL);
    /* Initialize shared I2C bus + AXP2101 PMU */
    if (bsp_i2c_init() == ESP_OK) {
        pmu_init(bsp_i2c_get_handle());
    }

    /* Keep startup load low on a very depleted cell. USB restores normal startup. */
    if (s_batt_mv > 0 && s_batt_mv < 3200 && !s_usb_present) {
        s_reserve_mode = true;
        if (display_init()) {
            build_ui();
            refresh_ui();
        }
        while (!s_usb_present) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            pmu_update_battery();
        }
        esp_restart();
    }

    /* Allocate 180-second (5.76 MB) 16 kHz mono PCM voice buffer in 8 MB Octal PSRAM */
    s_pcm_buf = (int16_t *)heap_caps_malloc(MAX_DICTATE_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "180s PSRAM dictation buffer: %s (%u bytes free PSRAM)",
             s_pcm_buf ? "allocated" : "FAILED",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    /* Start 480x480 AMOLED display, touch, and audio codecs */
    if (display_init()) {
        build_ui();
        refresh_ui();
    } else {
        ESP_LOGE(TAG, "480x480 AMOLED display init failed");
    }
    audio_init();

    /* Start Wi-Fi & worker tasks */
    /* The pinned local bridge is polled many times. Avoid repeated SDK console warnings. */
    esp_log_level_set("esp-tls-mbedtls", ESP_LOG_ERROR);
    wifi_start();
    xTaskCreate(console_task, "console", 4096, NULL, 4, NULL);
    xTaskCreateWithCaps(network_worker_task, "net_worker", 12288, NULL, 5, NULL, MALLOC_CAP_SPIRAM);
    xTaskCreateWithCaps(input_and_voice_task, "voice_ui", 8192, NULL, 6, NULL, MALLOC_CAP_SPIRAM);

    ESP_LOGI(TAG, "%s ready (internal free=%u B, PSRAM free=%u B)",
             REMOTE_VERSION,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
