/* Two independent firmness targets. All LVGL changes run under the display lock.
 * The worker uses a single selected transport per request (with automatic read-only PC fallback
 * when opening BED out of BLE range). Only the BLE bond and peer selector persist on the ESP. */
#pragma once

typedef struct {
    int values[2];
    uint32_t epoch;
    bool paired, bonded, auto_pc;
    uint16_t mtu, bytes;
    int read_side;
    char candidate[7];
    char revision[17];
    char code[20];
} bed_result_t;

#include "host/ble_hs.h"
enum { BED_SCAN = -2, BED_PAIR = -3 };
static volatile uint32_t bed_epoch;
static bool bed_bt_saved, bed_via_ble = true;
static char bed_candidate[7];
static bool bed_bonded;
static uint16_t bed_last_mtu, bed_last_bytes;
static int bed_last_side;
static lv_obj_t *bed_bt_btn, *bed_pc_btn;
static QueueHandle_t bed_results;

static bool fz_is_sleep_number_oui(const ble_addr_t *a) {
    /* Select Comfort / Sleep Number OUI 80:16:09 (NimBLE stores val[] little-endian). */
    return a && a->type <= 1 && a->val[5] == 0x80 && a->val[4] == 0x16 && a->val[3] == 0x09;
}

static bool fz_find_nvs_bond(ble_addr_t *out) {
    nvs_handle_t h;
    if (nvs_open("nimble_bond", NVS_READONLY, &h) != ESP_OK) return false;
    ble_addr_t first = {0};
    int count = 0;
    bool found_oui = false;
    static const char *const prefixes[] = { "peer_sec_", "our_sec_" };
    for (size_t pi = 0; pi < 2 && !found_oui; ++pi) {
        ble_addr_t seen[6];
        int seen_n = 0;
        for (int idx = 1; idx <= 3; ++idx) {
            char key[16];
            snprintf(key, sizeof(key), "%s%d", prefixes[pi], idx);
            uint8_t buf[128];
            size_t len = sizeof(buf);
            if (nvs_get_blob(h, key, buf, &len) != ESP_OK || len < sizeof(ble_addr_t)) continue;
            ble_addr_t a;
            memcpy(&a, buf, sizeof(a));
            if (a.type > 1) continue;
            bool zero = true;
            for (int k = 0; k < 6; ++k) if (a.val[k]) zero = false;
            if (zero) continue;
            if (fz_is_sleep_number_oui(&a)) {
                if (out) *out = a;
                nvs_close(h);
                return true;
            }
            bool dup = false;
            for (int k = 0; k < seen_n; ++k) if (!ble_addr_cmp(&seen[k], &a)) dup = true;
            if (!dup && seen_n < 6) {
                seen[seen_n++] = a;
                if (count == 0) first = a;
                count++;
            }
        }
        if (pi == 0 && count == 1) {
            if (out) *out = first;
            nvs_close(h);
            return true;
        }
        if (pi == 0 && count > 1) break;
    }
    nvs_close(h);
    if (count == 1) {
        if (out) *out = first;
        return true;
    }
    return false;
}

static bool fz_load(ble_addr_t *addr) {
    nvs_handle_t h;
    if (nvs_open("deck_fz", NVS_READONLY, &h) == ESP_OK) {
        ble_addr_t a;
        size_t len = sizeof(a);
        esp_err_t rc = nvs_get_blob(h, "peer", &a, &len);
        nvs_close(h);
        if (rc == ESP_OK && len == sizeof(a) && a.type <= 1) {
            if (addr) *addr = a;
            return true;
        }
    }
    /* Adopt an orphaned Sleep Number bond already stored by NimBLE (e.g. from 1.4.0). */
    return fz_find_nvs_bond(addr);
}

static bool fz_save(const ble_addr_t *a) {
    nvs_handle_t h;
    if (nvs_open("deck_fz", NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_blob(h, "peer", a, sizeof(*a)) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

static bool fz_clear_saved_peer(ble_addr_t *old_addr) {
    bool had = fz_load(old_addr);
    nvs_handle_t h;
    if (nvs_open("deck_fz", NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_erase_key(h, "peer");
        (void)nvs_commit(h);
        nvs_close(h);
    }
    return had;
}

static lv_obj_t *bed_page, *bed_status_label, *bed_refresh_btn;
static lv_obj_t *bed_number[2], *bed_caption[2], *bed_meter[2], *bed_apply[2], *bed_step[2][2];
static volatile bool bed_visible, bed_working;
static int bed_live[2], bed_target[2];
static int64_t bed_check_at, bed_valid_until;
static char bed_revision[17], bed_code[20] = "closed";
static const uint32_t bed_accents[2] = { 0x5EEAD4, 0xB9A7FF };

static bool bridge_creds_ready(void) {
    return s_ca_der_len > 0 && s_bearer_token[0] != '\0';
}

static void bed_enable(lv_obj_t *o, bool enabled)
{
    if (enabled) lv_obj_remove_state(o, LV_STATE_DISABLED);
    else lv_obj_add_state(o, LV_STATE_DISABLED);
}

static void bed_render(const char *text)
{
    bool ready = bed_revision[0] && !bed_working && (bed_via_ble || s_wifi_connected);
    bool idle = !bed_working && !bed_check_at;
    bed_enable(bed_bt_btn, idle);
    bed_enable(bed_pc_btn, idle);
    lv_obj_set_style_bg_color(bed_bt_btn, lv_color_hex(bed_via_ble ? 0x11665E : 0x1E293B), 0);
    lv_obj_set_style_bg_color(bed_pc_btn, lv_color_hex(!bed_via_ble ? 0x11665E : 0x1E293B), 0);
    const char *bt_lbl = bed_candidate[0]
                             ? (bed_bonded ? "Read bed" : "Pair bed")
                             : (!bed_via_ble && bed_bt_saved ? "Bluetooth" : "Find bed");
    lv_label_set_text(lv_obj_get_child(bed_bt_btn, 0), bt_lbl);
    for (int i = 0; i < 2; ++i) {
        int x = bed_target[i];
        bool edited = x && x != bed_live[i];
        if (x) lv_label_set_text_fmt(bed_number[i], "%d", x);
        else lv_label_set_text(bed_number[i], "--");
        if (edited) lv_label_set_text_fmt(bed_caption[i], "Now %d   /   Target", bed_live[i]);
        else lv_label_set_text(bed_caption[i], x ? "Last reading" : "No reading");
        lv_bar_set_value(bed_meter[i], x, LV_ANIM_OFF);
        bed_enable(bed_step[i][0], ready && x > 5);
        bed_enable(bed_step[i][1], ready && x < 100);
        bed_enable(bed_apply[i], ready && edited);
    }
    bed_enable(bed_refresh_btn, !bed_working && !bed_check_at);
    lv_label_set_text(bed_status_label, text);
}

static void bed_request_ex(int side, bool auto_pc)
{
    if (bed_working || bed_check_at || !bed_visible) return;
    bool writing = side == 0 || side == 1;
    if ((!bed_via_ble && !s_wifi_connected) || !bed_results || !s_job_queue) {
        bed_revision[0] = 0;
        strcpy(bed_code, "bridge");
        bed_render("PC needs Wi-Fi. Try Bluetooth or tap Refresh.");
        return;
    }
    if (!bed_via_ble && !bridge_creds_ready()) {
        bed_revision[0] = 0;
        strcpy(bed_code, "creds");
        bed_render("PC bridge unconfigured. Run Install Bed Remote.");
        return;
    }
    if (writing && (!bed_revision[0] || esp_timer_get_time() >= bed_valid_until ||
                    bed_target[side] == bed_live[side] || bed_target[side] < 5 ||
                    bed_target[side] > 100 || bed_target[side] % 5)) {
        bed_render("Refresh both sides before applying.");
        return;
    }
    net_job_t job = {
        .kind = JOB_BED,
        .target = side,
        .bed_level = writing ? bed_target[side] : 0,
        .bed_queued_at = esp_timer_get_time(),
        .bed_ble = bed_via_ble,
        .bed_auto_pc = (!writing && side == -1 && bed_via_ble && auto_pc),
        .bed_epoch = bed_epoch,
    };
    if (writing) memcpy(job.action, bed_revision, sizeof(bed_revision));
    if (xQueueSend(s_job_queue, &job, 0) != pdTRUE) {
        bed_render("Deck busy. Try again in a moment.");
        return;
    }
    bed_working = true;
    bed_revision[0] = 0;
    strcpy(bed_code, "waiting");
    if (side == BED_SCAN) { bed_render("Looking for a nearby Fuzion bed..."); return; }
    if (side == BED_PAIR) {
        bed_render(bed_bonded ? "Reconnecting to read both sides..." : "Pairing with the pump. Stay nearby.");
        return;
    }
    bed_render(writing ? (side ? "Setting the right side..." : "Setting the left side...") :
                         "Reading both sides...");
}

static void bed_request(int side)
{
    bed_request_ex(side, false);
}

static void bed_show(bool open)
{
    if (!bed_page || s_reserve_mode || s_recording || s_uploading) return;
    if (open == bed_visible) return;
    if (open && bed_working) return;
    bed_epoch++;
    bed_candidate[0] = 0;
    bed_visible = open;
    if (open) {
        s_touch_talk_held = false;
        s_muse_arm_until_us = 0;
        bed_bt_saved = fz_load(NULL);
        lv_obj_clear_flag(bed_page, LV_OBJ_FLAG_HIDDEN);
        if (bed_check_at) {
            bed_render("Waiting to check both sides...");
        } else if (!bed_working) {
            memset(bed_live, 0, sizeof(bed_live));
            memset(bed_target, 0, sizeof(bed_target));
            bed_revision[0] = 0;
            if (bed_bt_saved) {
                bed_via_ble = true;
                bed_request_ex(-1, true);
            } else if (s_wifi_connected && bridge_creds_ready()) {
                bed_via_ble = false;
                bed_request_ex(-1, false);
            } else {
                bed_via_ble = true;
                strcpy(bed_code, "ready");
                bed_render("Tap Find bed for Bluetooth, or PC for Wi-Fi.");
            }
        }
    } else {
        lv_obj_add_flag(bed_page, LV_OBJ_FLAG_HIDDEN);
        bed_revision[0] = 0;
    }
}

static void bed_click(lv_event_t *event)
{
    int which = (int)(intptr_t)lv_event_get_user_data(event);
    if (which == 1 || which == 2) {
        bed_show(which == 1);
        return;
    }
    if (bed_working || !bed_visible || bed_check_at) return;
    if (which >= 3 && which <= 5) {
        bool was_ble = bed_via_ble;
        bool had_cand = (which == 4 && bed_candidate[0] != 0);
        if (which == 4) bed_via_ble = true;
        else if (which == 5) bed_via_ble = false;
        bed_candidate[0] = 0;
        bed_revision[0] = 0;
        memset(bed_live, 0, sizeof(bed_live));
        memset(bed_target, 0, sizeof(bed_target));
        int req_side = -1;
        if (had_cand) {
            req_side = BED_PAIR;
        } else if (which == 4) {
            req_side = (!was_ble && bed_bt_saved) ? -1 : BED_SCAN;
        } else if (which == 3 && bed_via_ble && !bed_bt_saved) {
            req_side = BED_SCAN;
        }
        bed_request_ex(req_side, false);
        return;
    }
    if (which < 10 || which > 15 || !bed_revision[0]) return;
    int side = (which - 10) / 3, op = (which - 10) % 3;
    if (op == 2) { bed_request_ex(side, false); return; }
    int next = bed_target[side] + (op ? 5 : -5);
    if (next < 5 || next > 100) return;
    bed_target[side] = next;
    bed_render("Only the side you apply will change.");
}

static lv_obj_t *bed_label(lv_obj_t *p, const char *s, const lv_font_t *font,
                           uint32_t fg, int y)
{
    lv_obj_t *l = lv_label_create(p);
    lv_label_set_text(l, s);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(fg), 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    return l;
}

static lv_obj_t *bed_button(lv_obj_t *p, int x, int y, int w, int h, const char *s,
                            uint32_t color, int code, const lv_font_t *font)
{
    lv_obj_t *btn = make_card_btn(p, x, y, w, h, color, s, NULL, bed_click, (void *)(intptr_t)code);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_opa(btn, LV_OPA_40, LV_STATE_DISABLED);
    lv_obj_set_style_text_font(lv_obj_get_child(btn, 0), font, 0);
    return btn;
}

static void bed_init(lv_obj_t *screen)
{
    /* The BED tile shares the voice row. It has no gesture or mic handlers. */
    lv_obj_t *tile = bed_button(screen, 354, 100, 114, 126, "BED", 0x183449, 1, &lv_font_montserrat_20);
    lv_obj_set_style_border_color(tile, lv_color_hex(0x5EEAD4), 0);
    lv_obj_align(lv_obj_get_child(tile, 0), LV_ALIGN_BOTTOM_MID, 0, -14);
    static const int icon[][4] = {{22,22,5,38},{27,43,54,8},{77,36,5,24},{31,30,15,9},{49,30,24,9}};
    for (int n = 0; n < 5; ++n) {
        lv_obj_t *bar = lv_obj_create(tile);
        lv_obj_remove_style_all(bar);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_pos(bar, icon[n][0], icon[n][1]);
        lv_obj_set_size(bar, icon[n][2], icon[n][3]);
        lv_obj_set_style_radius(bar, 2, 0);
        lv_obj_set_style_bg_color(bar, lv_color_hex(0x88F3DD), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    }

    /* Keep y=0..44 for the status bar and incoming choice notifications. */
    bed_page = lv_obj_create(screen);
    lv_obj_remove_style_all(bed_page);
    lv_obj_set_pos(bed_page, 0, 44);
    lv_obj_set_size(bed_page, 480, 436);
    lv_obj_set_style_bg_color(bed_page, lv_color_hex(0x070B14), 0);
    lv_obj_set_style_bg_opa(bed_page, LV_OPA_COVER, 0);
    lv_obj_clear_flag(bed_page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(bed_page, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    bed_button(bed_page, 12, 4, 94, 48, "< Deck", 0x1E293B, 2, &lv_font_montserrat_16);
    bed_bt_btn = bed_button(bed_page, 114, 4, 140, 48, "Find bed", 0x1E293B, 4, &lv_font_montserrat_16);
    bed_pc_btn = bed_button(bed_page, 262, 4, 96, 48, "PC", 0x1E293B, 5, &lv_font_montserrat_16);
    bed_refresh_btn = bed_button(bed_page, 366, 4, 102, 48, "Refresh", 0x1E293B, 3, &lv_font_montserrat_16);
    for (int i = 0; i < 2; ++i) {
        lv_obj_t *card = lv_obj_create(bed_page);
        lv_obj_remove_style_all(card);
        lv_obj_set_pos(card, 12 + i * 234, 66);
        lv_obj_set_size(card, 222, 300);
        lv_obj_set_style_radius(card, 18, 0);
        lv_obj_set_style_bg_color(card, lv_color_hex(i ? 0x1E1931 : 0x0D232A), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        bed_label(card, i ? "RIGHT" : "LEFT", &lv_font_montserrat_16, bed_accents[i], 15);
        bed_caption[i] = bed_label(card, "No reading", &lv_font_montserrat_14, 0xB8C8D7, 46);
        bed_number[i] = bed_label(card, "--", &lv_font_montserrat_28, 0xFFFFFF, 79);
        lv_obj_set_style_transform_scale(bed_number[i], 365, 0);
        lv_obj_set_style_transform_pivot_x(bed_number[i], LV_PCT(50), 0);
        lv_obj_set_style_transform_pivot_y(bed_number[i], LV_PCT(50), 0);
        bed_meter[i] = lv_bar_create(card);
        lv_obj_set_pos(bed_meter[i], 16, 136);
        lv_obj_set_size(bed_meter[i], 190, 7);
        lv_bar_set_range(bed_meter[i], 0, 100);
        lv_obj_set_style_bg_color(bed_meter[i], lv_color_hex(0x334155), LV_PART_MAIN);
        lv_obj_set_style_bg_color(bed_meter[i], lv_color_hex(bed_accents[i]), LV_PART_INDICATOR);
        int k = 10 + 3 * i;
        bed_step[i][0] = bed_button(card, 12, 161, 94, 57, "-5", 0x233449, k, &lv_font_montserrat_20);
        bed_step[i][1] = bed_button(card, 116, 161, 94, 57, "+5", 0x233449, k+1, &lv_font_montserrat_20);
        bed_apply[i] = bed_button(card, 12, 230, 198, 56, i ? "Apply right" : "Apply left",
                                  i ? 0x633EB0 : 0x087365, k+2, &lv_font_montserrat_16);
    }
    bed_status_label = bed_label(bed_page, "", &lv_font_montserrat_16, 0xD5E2F0, 375);
    lv_obj_set_width(bed_status_label, 448);
    lv_label_set_long_mode(bed_status_label, LV_LABEL_LONG_WRAP);
    bed_render("Tap Refresh to read both sides.");
}

static void bed_tick(void)
{
    if (!bed_page || !bed_results) return;
    bed_result_t r = {0};
    if (xQueueReceive(bed_results, &r, 0) == pdTRUE) {
        bed_working = false;
        if (r.paired) bed_bt_saved = true;
        if (r.epoch != bed_epoch || !bed_visible) {
            if (!strcmp(r.code, "sent") || !strcmp(r.code, "uncertain")) {
                bed_check_at = esp_timer_get_time() + 16000000;
            }
            return;
        }
        if (r.auto_pc) bed_via_ble = false;
        snprintf(bed_code, sizeof(bed_code), "%s", r.code);
        bed_bonded = r.bonded;
        bed_last_mtu = r.mtu;
        bed_last_bytes = r.bytes;
        bed_last_side = r.read_side;
        strlcpy(bed_candidate, r.candidate, sizeof(bed_candidate));
        char confirm[120];
        const char *msg = "Bed unavailable. Check the app and refresh.";
        if (!strcmp(r.code, "found")) {
            snprintf(confirm, sizeof(confirm), r.bonded ?
                     "Bed %s already bonded. Check ID, then tap Read bed." :
                     "Bed %s. Hold Pair on pump until light blinks, then tap Pair bed.", r.candidate);
            msg = confirm;
        } else if (!strcmp(r.code, "range")) msg = "No bed in range. Close the phone app or tap PC.";
        else if (!strcmp(r.code, "many")) msg = "Multiple beds found. Move closer to yours or tap PC.";
        else if (!strcmp(r.code, "pair")) msg = "Pairing needed. Hold Pair on pump, then tap Find bed.";
        else if (!strcmp(r.code, "phone")) msg = "Bed busy. Close the phone app and refresh.";
        else if (!strcmp(r.code, "expired")) msg = "Pairing expired. Search again.";
        else if (!strcmp(r.code, "storage")) msg = "Bond could not be saved. Use PC.";
        else if (!strcmp(r.code, "radio")) msg = "Bluetooth unavailable. Try PC.";
        else if (!strcmp(r.code, "service")) msg = "Fuzion service unavailable. Try PC.";
        else if (!strcmp(r.code, "notify")) msg = "Connected. No pump reply. Retry nearby.";
        else if (!strcmp(r.code, "packet")) msg = "Connected. Incomplete reply. Retry nearby.";
        else if (!strcmp(r.code, "tx")) msg = "Connected. Request failed. Retry nearby.";
        else if (!strcmp(r.code, "declined")) msg = "Pump rejected the read. Try PC.";
        else if (!strcmp(r.code, "frame")) msg = "Invalid pump reply. Retry nearby.";
        else if (!strcmp(r.code, "format")) msg = "Unexpected firmness data. Try PC.";
        else if (!strcmp(r.code, "reading")) msg = "No valid reading. Tap Refresh.";
        else if (!strcmp(r.code, "auth")) msg = "PC rejected the Deck credentials.";
        else if (!strcmp(r.code, "creds")) msg = "PC bridge unconfigured. Run Install Bed Remote.";
        else if (!strcmp(r.code, "ok")) {
            memcpy(bed_live, r.values, sizeof(bed_live));
            memcpy(bed_target, r.values, sizeof(bed_target));
            memcpy(bed_revision, r.revision, sizeof(bed_revision));
            bed_valid_until = esp_timer_get_time() + 105000000LL;
            if (r.auto_pc) msg = "PC (out of BLE range) / Adjust by 5, apply one side.";
            else msg = bed_via_ble ? "Bluetooth / Adjust by 5, then apply one side."
                                   : "PC / Adjust by 5, then apply one side.";
        } else if (!strcmp(r.code, "sent")) {
            bed_check_at = esp_timer_get_time() + 16000000;
            msg = "Request sent. Checking both sides in 16 sec.";
        } else if (!strcmp(r.code, "setup") || !strcmp(r.code, "login") || !strcmp(r.code, "select")) {
            msg = "Run Sleep Number Setup on the PC, then tap Refresh.";
        } else if (!strcmp(r.code, "busy")) msg = "Bed adjusting. Wait, then refresh.";
        else if (!strcmp(r.code, "dual")) msg = "Select a dual-side bed on the PC.";
        else if (!strcmp(r.code, "stale")) msg = "Settings changed. Refresh before applying.";
        else if (!strcmp(r.code, "bridge")) msg = "Check PC bridge and Wi-Fi, then refresh.";
        else if (!strcmp(r.code, "uncertain")) {
            bed_check_at = esp_timer_get_time() + 16000000;
            msg = "Unconfirmed. Checking both sides in 16 sec.";
        }
        if (bed_candidate[0] && r.bonded && strcmp(r.code, "found")) {
            snprintf(confirm, sizeof(confirm), "Bonded. %s read failed (%s). Tap Read bed.",
                     r.read_side == 2 ? "Right" : "Left", r.code);
            msg = confirm;
        }
        bed_render(msg);
    }
    if (bed_check_at && esp_timer_get_time() >= bed_check_at) {
        bed_check_at = 0;
        if (bed_visible) bed_request_ex(-1, false);
    }
    if (bed_visible && bed_revision[0] &&
        ((!bed_via_ble && !s_wifi_connected) || esp_timer_get_time() >= bed_valid_until)) {
        bed_revision[0] = 0;
        strcpy(bed_code, "stale");
        bed_render("Refresh to get current settings.");
    }
}
