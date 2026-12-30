/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Waveshare ESP32-S3-Touch-AMOLED-2.16: 480x480 CO5300 AMOLED with CST9220
 * touch, ES8311 speaker + ES7210 dual mic, AXP2101 PMU, PCF85063 RTC.
 * KEY3 (GPIO18, active low, board pull-up) is talk; BOOT (GPIO0) is aux.
 * PWR reaches only the PMU, so its key edges are latched over I2C and mapped
 * to talk as well. Schematic-checked: the PMU IRQ line is not wired to the
 * ESP32 (I2C polling still works), DCDC1=VCC3V3, ALDO1=A3V3 (codecs).
 */

#include "esp_err.h" /* this BSP's display.h uses esp_err_t without including it */

#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include <stdatomic.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_ota_ops.h"
#include "muse_restart.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_lcd_panel_io.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "muse_audio.h"
#include "muse_audio_dma.h"
#include "muse_board.h"
#include "muse_lcd_bands.h"
#include "muse_lcd_touch_read.h"
#include "muse_mem.h"
#include "muse_pmu.h"
#include "muse_settings.h"
#include "muse_lvgl_hold.h"

static const char *TAG = "board";

#define DRAW_BUF_LINES 118 /* four bands to the screen (muse_lcd_bands.h) */
#define LCD_CHUNK_BYTES (BSP_LCD_H_RES * 8 * 2)

#define KEY_GPIO GPIO_NUM_18 /* KEY3, active low with the board's pull-up */
#define PMU_KEY_EVERY 2      /* poll the PMU over I2C every 20 ms */

static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_touch_handle_t s_tp;
static muse_gpio_button_t s_key, s_boot;

static const esp_partition_t *remote_partition(void)
{
    const esp_partition_t *slot = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);
    esp_app_desc_t desc;
    if (!slot || esp_ota_get_partition_description(slot, &desc) != ESP_OK ||
        strncmp(desc.project_name, "ag-codex-remote", sizeof(desc.project_name)) != 0) {
        return NULL;
    }
    return slot;
}

bool muse_amoled_boot_remote_available(void)
{
    static int s_avail = -1;
    if (s_avail < 0) {
        s_avail = remote_partition() != NULL ? 1 : 0;
    }
    return s_avail != 0;
}

static atomic_bool switching;

static void mute_pa_and_dim_panel(void)
{
    gpio_set_level(BSP_POWER_AMP_IO, 0);
    gpio_set_direction(BSP_POWER_AMP_IO, GPIO_MODE_OUTPUT);
    gpio_set_level(BSP_POWER_AMP_IO, 0);
    if (s_io) {
        uint8_t zero = 0x00;
        (void)esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x63 << 8), &zero, 1);
        (void)esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x51 << 8), &zero, 1);
    }
}

static void boot_remote_task(void *arg)
{
    (void)arg;
    const esp_partition_t *slot = remote_partition();
    if (slot && esp_ota_set_boot_partition(slot) == ESP_OK) {
        ESP_LOGI(TAG, "Remote Deck selected");
        muse_audio_power(false);
        mute_pa_and_dim_panel();
        muse_restart_soon_after(MUSE_RESTART_CONSOLE, 100);
    } else {
        ESP_LOGW(TAG, "Unable to select Remote Deck");
        atomic_store(&switching, false);
    }
    vTaskDelete(NULL);
}

bool muse_amoled_request_boot_remote(void)
{
    if (!remote_partition() || atomic_exchange(&switching, true)) return false;
    if (xTaskCreate(boot_remote_task, "boot_remote", 6144, NULL, 5, NULL) == pdPASS) return true;
    atomic_store(&switching, false);
    return false;
}

static esp_err_t init(void)
{
    /* Hold the 5 V Class-D speaker amp off immediately so boot/reset cannot pop or buzz. */
    gpio_set_level(BSP_POWER_AMP_IO, 0);
    gpio_set_direction(BSP_POWER_AMP_IO, GPIO_MODE_OUTPUT);
    gpio_set_level(BSP_POWER_AMP_IO, 0);

    muse_settings_set_brightness_min(2);   /* smooth 2%..100% bedside AMOLED dimming */

    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "i2c init");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_key, KEY_GPIO), TAG, "key button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_boot, GPIO_NUM_0), TAG, "boot button");

    /* Untethered dual-boot chord: holding BOOT (GPIO0) + KEY3 (GPIO18) together for
     * 400 ms at power-on switches boot partition to ota_1 (Antigravity & Codex Remote). */
    if (gpio_get_level(GPIO_NUM_0) == 0 && gpio_get_level(KEY_GPIO) == 0) {
        bool both_held = true;
        for (int i = 0; i < 20; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
            if (gpio_get_level(GPIO_NUM_0) != 0 || gpio_get_level(KEY_GPIO) != 0) {
                both_held = false;
                break;
            }
        }
        if (both_held && muse_amoled_boot_remote_available()) {
            const esp_partition_t *p = esp_partition_find_first(
                ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);
            if (p && esp_ota_set_boot_partition(p) == ESP_OK) {
                ESP_LOGI(TAG, "BOOT+KEY3 chord held at startup: switching to ota_1 Remote Deck");
                mute_pa_and_dim_panel();
                muse_restart_soon(MUSE_RESTART_CONSOLE);
                vTaskSuspend(NULL);   /* Leave the restart task to finish before starting peripherals. */
            }
        }
    }

    /* PWR reaches only the PMU: latch its key IRQs and poll them over I2C.
     * Drain the latch; the press that turned the board on may still be held. */
    esp_err_t err = muse_pmu_init(bsp_i2c_get_handle(), true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PMU unavailable (%s): battery status disabled", esp_err_to_name(err));
        return ESP_OK;
    }
    (void)muse_pmu_poll_key();
    /* PWR talks: the 10 s hold-off back on, whatever a reset in a held talk
     * left (a 16 s shutdown cleared then stays off, the datasheet default). */
    (void)muse_pmu_set_key_shutdown(true);   /* logs if it can't */

    /* Only DCDC1 (VCC3V3) and ALDO1 (A3V3, for the codecs) feed anything; the
     * schematic leaves the rest unconnected. Waveshare's AXP2101 example and
     * xiaozhi's board turn them off too. */
    err = muse_pmu_keep_rails(BIT(0), BIT(0));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "unused rails left on (%s)", esp_err_to_name(err));
    }
    return ESP_OK;
}

/* The CO5300 needs even-aligned update windows. */
static void round_area(lv_event_t *e)
{
    lv_area_t *a = lv_event_get_param(e);
    a->x1 &= ~1;
    a->y1 &= ~1;
    a->x2 |= 1;
    a->y2 |= 1;
}

/*
 * bsp_display_start(), less its draw buffers: the BSP's are PSRAM, and every
 * flush from them needs a fresh 46 KB internal DMA bounce buffer, which can't
 * be had once Wi-Fi and BLE are up. The bands go out through two fixed 7 KB
 * internal buffers instead; 9 KB ones left 1 KB free while Wi-Fi joined.
 */
static lv_display_t *display_start(lv_indev_t **touch)
{
    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) {
        return NULL;
    }

    esp_lcd_panel_handle_t panel;
    const bsp_display_config_t panel_cfg = {
        .max_transfer_sz = LCD_CHUNK_BYTES,
    };
    if (bsp_display_new(&panel_cfg, &panel, &s_io) != ESP_OK) {
        return NULL;
    }

    /* bsp_display_new() leaves CO5300 at 0x51=0xFF (100%) and 0x63=0xFF (HBM), which
     * collapses VSYS on a depleted cell or 500 mA USB hub during first flush and RF cal. */
    uint8_t hbm_off = 0x00;
    uint8_t safe_boot_brightness = 0x24;   /* ~14% until UI & power policy apply target */
    (void)esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x63 << 8), &hbm_off, 1);
    (void)esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x51 << 8), &safe_boot_brightness, 1);

    const esp_lv_adapter_display_config_t disp_cfg = {
        .panel = panel,
        .panel_io = s_io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = BSP_LCD_H_RES,
            .ver_res = BSP_LCD_V_RES,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = muse_lcd_bands_register(disp_cfg, DRAW_BUF_LINES, LCD_CHUNK_BYTES);
    if (!disp) {
        return NULL;
    }
    lv_display_add_event_cb(disp, round_area, LV_EVENT_INVALIDATE_AREA, NULL);

    /* As the BSP's own bsp_display_start() maps touch at ROTATE_0. */
    const bsp_display_cfg_t touch_cfg = {
        .touch_flags = { .swap_xy = 1, .mirror_y = 1 },
    };
    if (bsp_touch_new(&touch_cfg, &s_tp) != ESP_OK) {
        return NULL;
    }

    esp_lv_adapter_touch_config_t tp_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, s_tp);
    tp_cfg.callbacks.custom_touch_read = muse_lcd_touch_read;   /* a failed read is no lift */
    *touch = esp_lv_adapter_register_touch(&tp_cfg);
    if (!*touch || esp_lv_adapter_start() != ESP_OK) {
        return NULL;
    }
    return disp;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void send_brightness(void *level)
{
    /* CO5300 "write display brightness" (0x51), as the BSP sends it. */
    esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x51 << 8), level, 1);
}

static void set_brightness(int pct)
{
    static bool s_low_batt_cap;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    uint8_t level = (uint8_t)(pct * 255 / 100);
    if (level > 0) {
        muse_power_t pwr = { 0 };
        if (muse_pmu_read_power(&pwr) == ESP_OK) {
            if (pwr.battery_pct == 0 || (pwr.battery_pct >= 0 && pwr.battery_mv > 0 && pwr.battery_mv < 3400)) {
                s_low_batt_cap = true;
            } else if (pwr.battery_pct < 0 || (pwr.battery_pct > 5 && (pwr.battery_mv == 0 || pwr.battery_mv >= 3450))) {
                s_low_batt_cap = false;
            }
            if (s_low_batt_cap) {
                uint8_t cap = pwr.usb ? 92 : 52;
                if (level > cap) level = cap;
            }
        }
    }
    muse_lcd_bands_run(send_brightness, &level);
}

static void send_sleep(void *sleep)
{
    esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | ((*(bool *)sleep ? 0x10 : 0x11) << 8), NULL, 0);
}

/* Plain SLPIN/SLPOUT over the QSPI command path. The driver's own sleep also
 * enters deep standby, whose wake pulses the reset line; panel (GPIO39) and
 * touch (GPIO40) resets are separate lines here. */
static void panel_sleep(bool sleep)
{
    muse_lcd_bands_run(send_sleep, &sleep);
    vTaskDelay(pdMS_TO_TICKS(120)); /* settle before the next command */
}

/*
 * Screen off: LVGL stops, and the touch controller is put to sleep with the
 * CST9217's deep-sleep command (0xD1 0x05, as on the 1.75C), where it only
 * answers its reset line (GPIO40).
 */
static void display_pause(bool pause)
{
    if (pause) {
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, true);   /* bounded, shared with video */
        esp_lcd_panel_io_tx_param(s_tp->io, 0xD1, (uint8_t[]){ 0x05 }, 1);
    } else {
        gpio_set_level(BSP_LCD_TOUCH_RST, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(BSP_LCD_TOUCH_RST, 1);
        vTaskDelay(pdMS_TO_TICKS(50)); /* as the driver waits after its reset */
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, false);
    }
}

/*
 * ES8311 plays and the ES7210 records (MIC1 and MIC2) on one duplex I2S bus
 * with MCLK, matching board_waveshare_s3_175c.c. Avoiding bsp_audio_init()
 * avoids allocating 22.05 kHz mono 6x240 DMA only to reallocate live to 16 kHz
 * stereo on esp_codec_dev_open().
 */
static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    i2s_chan_handle_t tx, rx;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_BSP_I2S_NUM, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    chan_cfg.dma_desc_num = MUSE_AUDIO_DMA_LIVE_DESC;
    chan_cfg.dma_frame_num = MUSE_AUDIO_DMA_LIVE_FRAMES;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &tx, &rx), TAG, "i2s channel");
    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT,
            .din = BSP_I2S_DSIN,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &std_cfg), TAG, "i2s tx");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(rx, &std_cfg), TAG, "i2s rx");
    muse_audio_attach_tx(tx);
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "i2s tx on");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(rx), TAG, "i2s rx on");

    i2c_master_bus_handle_t i2c = bsp_i2c_get_handle();
    audio_codec_i2s_cfg_t i2s_cfg = { .port = CONFIG_BSP_I2S_NUM, .rx_handle = rx, .tx_handle = tx };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    audio_codec_i2c_cfg_t dac_i2c = { .port = BSP_I2C_NUM, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = i2c };
    const audio_codec_ctrl_if_t *dac_ctrl = audio_codec_new_i2c_ctrl(&dac_i2c);
    audio_codec_i2c_cfg_t adc_i2c = { .port = BSP_I2C_NUM, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = i2c };
    const audio_codec_ctrl_if_t *adc_ctrl = audio_codec_new_i2c_ctrl(&adc_i2c);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(i2c && data_if && dac_ctrl && adc_ctrl && gpio_if, ESP_ERR_NO_MEM, TAG, "codec interfaces");

    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = dac_ctrl,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = BSP_POWER_AMP_IO,
        .use_mclk = true,
        .hw_gain = { .pa_voltage = 5.0, .codec_dac_voltage = 3.3 },
    };
    const audio_codec_if_t *dac = es8311_codec_new(&es8311_cfg);
    ESP_RETURN_ON_FALSE(dac, ESP_FAIL, TAG, "ES8311 not responding");
    es7210_codec_cfg_t es7210_cfg = { .ctrl_if = adc_ctrl };
    const audio_codec_if_t *adc = es7210_codec_new(&es7210_cfg);
    ESP_RETURN_ON_FALSE(adc, ESP_FAIL, TAG, "ES7210 not responding");

    esp_codec_dev_cfg_t out_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = dac, .data_if = data_if };
    esp_codec_dev_cfg_t in_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = adc, .data_if = data_if };
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    return *spk && *mic ? ESP_OK : ESP_FAIL;
}

static void set_mic_gain(esp_codec_dev_handle_t mic, int db)
{
    /* ES7210 PGA steps are 3 dB; snap so the UI shows what's applied. */
    db = (db / 3) * 3;
    /* esp_codec_dev rounds 33 dB down to 30; the next real step up is 34.5. */
    esp_codec_dev_set_in_gain(mic, db == 33 ? 34.5f : (float)db);
}

/* KEY3 and PWR both talk. A poll reports one talk press, counted from its own key's evidence: in a poll that reads a
 * PWR press, a KEY3 press waits for the next poll and comes then, from KEY3's own last read up. A press of either takes
 * the turn (one held is let go first), and the turn ends at its holder's release: the other key's, still held, ends
 * nothing. A PWR click takes the turn and lets it go at the next poll. */
static unsigned poll_buttons(void)
{
    enum { TURN_NONE, TURN_KEY3, TURN_PWR, TURN_CLICK };
    static unsigned tick;
    static bool key_held, pwr_held, key_due;
    static int owner;   /* who holds the turn (TURN_CLICK: PWR's click, let go at this poll) */
    bool pwr_press = false, pwr_click = false;
    /* PWR only reaches the PMU, as on the 1.75. Read first: its press has evidence only from this read. */
    if (muse_pmu_key_due(&tick, PMU_KEY_EVERY)) {
        unsigned pmu = muse_pmu_poll_key();
        pwr_press = pmu & MUSE_PMU_KEY_PRESS;
        muse_input_press_seen_for(pwr_press ? MUSE_BTN_TALK_PRESS : 0);
        if ((pmu & (MUSE_PMU_KEY_PRESS | MUSE_PMU_KEY_RELEASE)) == (MUSE_PMU_KEY_PRESS | MUSE_PMU_KEY_RELEASE)) {
            /* Both edges in one read: a whole press since the last (a click between PMU reads, or while
             * wait_buttons slept on KEY3 and BOOT); or, held at the last read, its release, a new press and that
             * one's release too (a new press still down comes at the next read: muse_pmu_poll_key). Either way PWR
             * counts as up after it, a click: a
             * press and its release, a tap, as a quick KEY3 tap is. Held at the last read, its turn ends and the new
             * press takes the turn and lets it go at the next poll, so a turn never stays open with PWR up (one
             * still held talks again at its next press). */
            pwr_click = true;
            pwr_held = false;
        } else if (pwr_press) {
            pwr_held = true;
        } else if (pmu & MUSE_PMU_KEY_RELEASE) {
            pwr_held = false;
        }
        /* A talk can outlast the PMU's hold-off: held, PWR mustn't power off. */
        if (pmu & (MUSE_PMU_KEY_PRESS | MUSE_PMU_KEY_RELEASE))
            (void)muse_pmu_set_key_shutdown(!pwr_held);   /* logs if it can't */
    }
    unsigned key = muse_gpio_button_poll(&s_key);
    if (key & MUSE_BTN_TALK_RELEASE) {
        key_held = key_due = false;
    } else if (key & MUSE_BTN_TALK_PRESS) {
        key_due = true;
    }
    bool key_press = key_due && !pwr_press;
    if (key_press && !(key & MUSE_BTN_TALK_PRESS)) {
        muse_input_press_seen_up(s_key.up_seq);   /* a press a PWR press held back: up at its own last read up */
    }
    muse_input_press_seen_for(key_press ? MUSE_BTN_TALK_PRESS : 0);   /* or no one's: a press held back */
    if (key_press) {
        key_held = true;
        key_due = false;
    }
    unsigned edges = muse_input_press_seen_for(muse_gpio_button_poll(&s_boot) << 2); /* BOOT is aux */
    /* A press of one while the other holds talk hands talk to it: the held press is let go first, in this poll, so
     * the new press counts from its own key's evidence and a hold never hides it. */
    int from = pwr_press ? (pwr_click ? TURN_CLICK : TURN_PWR) : key_press ? TURN_KEY3 : TURN_NONE;
    if (from == TURN_CLICK && owner == TURN_NONE) {
        edges |= MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE;   /* PWR's click, with nothing held: a tap */
    } else if (from != TURN_NONE) {
        edges |= owner != TURN_NONE ? MUSE_BTN_TALK_RELEASE | MUSE_BTN_TALK_PRESS : MUSE_BTN_TALK_PRESS;
        owner = from;
    } else if (owner == TURN_CLICK || (owner == TURN_KEY3 && !key_held) || (owner == TURN_PWR && !pwr_held)) {
        edges |= MUSE_BTN_TALK_RELEASE;
        owner = TURN_NONE;
    }
    return edges;
}

static void wait_buttons(int timeout_ms)
{
    /* The PMU's IRQ line isn't wired to the ESP32, so PWR can't wake the chip
     * from light sleep; the PMU handles power on/off itself. */
    muse_gpio_buttons_wait((muse_gpio_button_t *const[]){ &s_key, &s_boot }, 2, timeout_ms);
}

/* SAFE mode (muse_board_t.safe_display_off): the AMOLED held in reset (it drops its frame and stays dark; no backlight). */
static void safe_display_off(void)
{
    muse_board_pin_hold(BSP_LCD_RST, 0);   /* GPIO39 (its BSP 2.0.1) */
}

/* The SAFE key (muse_board_t.safe_key: the way into and out of SAFE): KEY3 (GPIO18, the talk key), read raw. */
static bool safe_key(void)
{
    return muse_gpio_safe_key(KEY_GPIO, true);
}

static const muse_board_t s_board = {
    .name = "Waveshare ESP32-S3-Touch-AMOLED-2.16",
    .oled = true,   /* self-lit panel: Appearance defaults to Dark */
    .width = BSP_LCD_H_RES, .height = BSP_LCD_V_RES, .round = false, .touch = true, .diagonal_in = 2.16f,
    .talk_button = "key", .aux_button = "boot",
    /* The buttons are on the top edge: BOOT, PWR, KEY3 from the left, seen from
     * the front. Icons sit between the edge and the ring, under KEY3 and BOOT. */
    .talk_hint = { LV_ALIGN_TOP_MID, 113, 6 },
    .aux_hint = { LV_ALIGN_TOP_MID, -113, 6 },
    .frame_ms = 40,
    .speaker_speech_chain = true,   /* 700 Hz HPF + compressor + -1 dBFS limiter for crisp, clip-free speech */
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .safe_display_off = safe_display_off,
    .panel_sleep = panel_sleep,
    .display_pause = display_pause,
    .audio_init = audio_init,
    .i2s_dma_desc = MUSE_AUDIO_DMA_LIVE_DESC,
    .i2s_dma_frames = MUSE_AUDIO_DMA_LIVE_FRAMES,
    .i2s_ready_at_init = true,
    .mic_slot = -1,
    .set_mic_gain = set_mic_gain,
    .poll_buttons = poll_buttons,
    .wait_buttons = wait_buttons,
    .read_power = muse_pmu_read_power,
    .charged = MUSE_CHARGED_DONE,   /* the AXP2101's charge-done state */
    .power_off = muse_pmu_power_off,
    .battery_shutdown_mv = 3250,
    .safe_key = safe_key,
};

/* Home Link's app_main starts Muse with this board (main/main.c). */
const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
