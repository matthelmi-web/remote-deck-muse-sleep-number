/* On-demand NimBLE central with dedicated per-operation event bits, clean repeat-pairing
 * recovery, persistent link reuse while the BED screen is open, and immediate peer saving. */
#pragma once
#include "fuzion_protocol.h"
#include "esp_random.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/ble_gap.h"
#include "host/util/util.h"
#include "host/ble_uuid.h"
#include "os/os_mbuf.h"

void ble_store_config_init(void);

enum {
    FZ_EV_SYNC   = (1u << 0),
    FZ_EV_SCAN   = (1u << 1),
    FZ_EV_CONN   = (1u << 2),
    FZ_EV_MTU    = (1u << 3),
    FZ_EV_GATT   = (1u << 4),
    FZ_EV_ENC    = (1u << 5),
    FZ_EV_NOTIFY = (1u << 6),
    FZ_EV_LOST   = (1u << 7),
};

typedef struct {
    ble_addr_t addr;
    int8_t rssi;
    bool bonded;
} fz_cand_t;

static EventGroupHandle_t fz_events;
static uint8_t fz_own;
static ble_uuid_any_t fz_svc, fz_cmd, fz_auth;
static fz_cand_t fz_candidates[8];
static int fz_cand_count;
static ble_addr_t fz_seen;
static int fz_found;
static int64_t fz_pair_until, fz_cooldown, fz_expires, fz_last_io_us;
static char fz_revision[17];
static int fz_last[2];
static const char *fz_xfer_error;

static struct {
    uint16_t handle, start, end, auth, value, boundary, cccd;
    uint8_t cmd_props;
    int conn_status, enc_status, gatt_status, mtu_status;
    bool link_ready, just_paired;
    ble_addr_t peer_addr;
    uint8_t sid[16], data[512];
    uint16_t received;
} fz = { .handle = BLE_HS_CONN_HANDLE_NONE };

static bool fz_wait_ev(EventBits_t bit, unsigned ms) {
    EventBits_t bits = xEventGroupWaitBits(fz_events, bit | FZ_EV_LOST, pdFALSE, pdFALSE, pdMS_TO_TICKS(ms));
    return (bits & bit) != 0 && (bits & FZ_EV_LOST) == 0;
}

static bool fz_gatt_wait(int rc, unsigned ms) {
    if (rc != 0) return false;
    return fz_wait_ev(FZ_EV_GATT, ms) && fz.gatt_status == 0;
}

static void fz_sync(void) {
    if (ble_hs_util_ensure_addr(0) == 0 && ble_hs_id_infer_auto(0, &fz_own) == 0) {
        xEventGroupSetBits(fz_events, FZ_EV_SYNC);
    }
}

static void fz_reset(int reason) {
    (void)reason;
    fz.handle = BLE_HS_CONN_HANDLE_NONE;
    fz.link_ready = false;
    xEventGroupClearBits(fz_events, FZ_EV_SYNC);
    xEventGroupSetBits(fz_events, FZ_EV_LOST);
}

static void fz_thread(void *p) {
    (void)p;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static bool fz_init(void) {
    if (!fz_events) {
        fz_events = xEventGroupCreate();
        if (!fz_events) return false;
        if (ble_uuid_from_str(&fz_svc, "09d23fae-90e6-44c2-95b6-0b3d0f1abf25") ||
            ble_uuid_from_str(&fz_cmd, "421e00f3-ae76-4c49-ab6e-39e4df4a5333") ||
            ble_uuid_from_str(&fz_auth, "8d4675a5-b5fa-42b2-b587-0ee71c46b709") ||
            nimble_port_init() != ESP_OK) {
            vEventGroupDelete(fz_events);
            fz_events = NULL;
            return false;
        }
        ble_hs_cfg.sync_cb = fz_sync;
        ble_hs_cfg.reset_cb = fz_reset;
        ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
        ble_hs_cfg.sm_bonding = 1;
        ble_hs_cfg.sm_sc = 1;
        ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
        ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
        /* Keep bond storage persistent in NVS; MAX_BONDS=3 avoids evicting Muse phone bonds. */
        ble_store_config_init();
        nimble_port_freertos_init(fz_thread);
    }
    return (xEventGroupWaitBits(fz_events, FZ_EV_SYNC, pdFALSE, pdTRUE, pdMS_TO_TICKS(3500)) & FZ_EV_SYNC) != 0;
}

static bool fz_known(const ble_addr_t *a) {
    struct ble_store_key_sec k = { .peer_addr = *a };
    struct ble_store_value_sec v = {0};
    bool known = ble_store_read_peer_sec(&k, &v) == 0 && v.ltk_present;
    secure_wipe(&v, sizeof(v));
    if (known) return true;
    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    int count = 0;
    if (ble_store_util_bonded_peers(peers, &count, CONFIG_BT_NIMBLE_MAX_BONDS)) return false;
    for (int i = 0; i < count; i++) {
        if (!ble_addr_cmp(&peers[i], a)) return true;
    }
    return false;
}

static void fz_record_candidate(const ble_addr_t *addr, int8_t rssi) {
    for (int i = 0; i < fz_cand_count; i++) {
        if (!ble_addr_cmp(&fz_candidates[i].addr, addr)) {
            if (rssi > fz_candidates[i].rssi) fz_candidates[i].rssi = rssi;
            return;
        }
    }
    if (fz_cand_count < (int)(sizeof(fz_candidates) / sizeof(fz_candidates[0]))) {
        fz_candidates[fz_cand_count].addr = *addr;
        fz_candidates[fz_cand_count].rssi = rssi;
        fz_candidates[fz_cand_count].bonded = fz_known(addr);
        fz_cand_count++;
    }
}

static int fz_select_candidate(ble_addr_t *out) {
    if (fz_cand_count == 0) return 0;
    if (fz_cand_count == 1) {
        *out = fz_candidates[0].addr;
        return 1;
    }
    int bonded_idx = -1, bonded_n = 0;
    for (int i = 0; i < fz_cand_count; i++) {
        if (fz_candidates[i].bonded) { bonded_idx = i; bonded_n++; }
    }
    if (bonded_n == 1) {
        *out = fz_candidates[bonded_idx].addr;
        return 1;
    }
    int best = 0, second = -1;
    for (int i = 1; i < fz_cand_count; i++) {
        if (fz_candidates[i].rssi > fz_candidates[best].rssi) {
            second = best;
            best = i;
        } else if (second < 0 || fz_candidates[i].rssi > fz_candidates[second].rssi) {
            second = i;
        }
    }
    if (fz_candidates[best].rssi >= -78 &&
        (second < 0 || (int)fz_candidates[best].rssi - (int)fz_candidates[second].rssi >= 10)) {
        *out = fz_candidates[best].addr;
        return 1;
    }
    return 2; /* ambiguous */
}

static int fz_gap(struct ble_gap_event *ev, void *arg) {
    (void)arg;
    switch (ev->type) {
    case BLE_GAP_EVENT_DISC: {
        struct ble_hs_adv_fields fields = {0};
        if (ble_hs_adv_parse_fields(&fields, ev->disc.data, ev->disc.length_data)) break;
        for (int i = 0; i < fields.num_uuids128; i++) {
            if (!ble_uuid_cmp(&fields.uuids128[i].u, &fz_svc.u)) {
                fz_record_candidate(&ev->disc.addr, ev->disc.rssi);
                break;
            }
        }
        break;
    }
    case BLE_GAP_EVENT_DISC_COMPLETE:
        xEventGroupSetBits(fz_events, FZ_EV_SCAN);
        break;
    case BLE_GAP_EVENT_CONNECT:
        fz.conn_status = ev->connect.status;
        if (ev->connect.status == 0) fz.handle = ev->connect.conn_handle;
        xEventGroupSetBits(fz_events, FZ_EV_CONN);
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        if (ev->enc_change.conn_handle == fz.handle) {
            fz.enc_status = ev->enc_change.status;
            xEventGroupSetBits(fz_events, FZ_EV_ENC);
        }
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &desc) == 0) {
            (void)ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_DISCONNECT:
        if (ev->disconnect.conn.conn_handle == fz.handle) {
            fz.handle = BLE_HS_CONN_HANDLE_NONE;
            fz.link_ready = false;
            xEventGroupSetBits(fz_events, FZ_EV_LOST);
        }
        break;
    case BLE_GAP_EVENT_NOTIFY_RX: {
        uint8_t hint[16], zero[16] = {0};
        if (ev->notify_rx.conn_handle == fz.handle && ev->notify_rx.attr_handle == fz.value &&
            OS_MBUF_PKTLEN(ev->notify_rx.om) == 16 &&
            !os_mbuf_copydata(ev->notify_rx.om, 0, 16, hint) &&
            (!memcmp(hint, fz.sid, 16) || !memcmp(hint, zero, 16))) {
            xEventGroupSetBits(fz_events, FZ_EV_NOTIFY);
        }
        break;
    }
    default: break;
    }
    return 0;
}

static int fz_service(uint16_t conn, const struct ble_gatt_error *e, const struct ble_gatt_svc *s, void *arg) {
    (void)arg;
    if (conn != fz.handle) return 0;
    if (!e->status && s) {
        fz.start = s->start_handle;
        fz.end = s->end_handle;
        fz.boundary = fz.end;
    } else {
        fz.gatt_status = (e->status == BLE_HS_EDONE && fz.start) ? 0 : (e->status ? e->status : -1);
        xEventGroupSetBits(fz_events, FZ_EV_GATT);
    }
    return 0;
}

static int fz_characteristic(uint16_t conn, const struct ble_gatt_error *e, const struct ble_gatt_chr *c, void *arg) {
    (void)arg;
    if (conn != fz.handle) return 0;
    if (!e->status && c) {
        if (fz.value && c->def_handle > fz.value && c->def_handle <= fz.boundary) {
            fz.boundary = c->def_handle - 1;
        }
        if (!ble_uuid_cmp(&c->uuid.u, &fz_cmd.u)) {
            fz.value = c->val_handle;
            fz.cmd_props = c->properties;
        }
        if (!ble_uuid_cmp(&c->uuid.u, &fz_auth.u)) fz.auth = c->val_handle;
    } else {
        fz.gatt_status = (e->status == BLE_HS_EDONE && fz.value && fz.auth) ? 0 : (e->status ? e->status : -1);
        xEventGroupSetBits(fz_events, FZ_EV_GATT);
    }
    return 0;
}

static int fz_descriptor(uint16_t conn, const struct ble_gatt_error *e, uint16_t chr, const struct ble_gatt_dsc *d, void *arg) {
    (void)arg; (void)chr;
    if (conn != fz.handle) return 0;
    if (!e->status && d) {
        if (ble_uuid_u16(&d->uuid.u) == 0x2902) fz.cccd = d->handle;
    } else {
        fz.gatt_status = (e->status == BLE_HS_EDONE && fz.cccd) ? 0 : (e->status ? e->status : -1);
        xEventGroupSetBits(fz_events, FZ_EV_GATT);
    }
    return 0;
}

static int fz_attr(uint16_t conn, const struct ble_gatt_error *e, struct ble_gatt_attr *a, void *arg) {
    if (conn != fz.handle) return 0;
    if (e->status) {
        fz.gatt_status = e->status;
        xEventGroupSetBits(fz_events, FZ_EV_GATT);
        return 0;
    }
    if (arg) {
        if (!a || !a->om || ble_hs_mbuf_to_flat(a->om, fz.data, sizeof(fz.data), &fz.received)) {
            fz.gatt_status = -1;
            xEventGroupSetBits(fz_events, FZ_EV_GATT);
            return 0;
        }
    }
    fz.gatt_status = 0;
    xEventGroupSetBits(fz_events, FZ_EV_GATT);
    return 0;
}

static int fz_mtu_cb(uint16_t conn, const struct ble_gatt_error *e, uint16_t mtu, void *arg) {
    (void)mtu; (void)arg;
    if (conn == fz.handle) {
        fz.mtu_status = e ? e->status : 0;
        xEventGroupSetBits(fz_events, FZ_EV_MTU);
    }
    return 0;
}

static bool fz_read(uint16_t handle) {
    fz.received = 0;
    fz.gatt_status = -1;
    xEventGroupClearBits(fz_events, FZ_EV_GATT);
    return fz_gatt_wait(ble_gattc_read(fz.handle, handle, fz_attr, &fz), 4000) && fz.received > 0;
}

static void fz_close_link(void) {
    if (!fz_events) return;
    if (fz.handle != BLE_HS_CONN_HANDLE_NONE) {
        xEventGroupClearBits(fz_events, FZ_EV_LOST);
        if (ble_gap_terminate(fz.handle, BLE_ERR_REM_USER_CONN_TERM) == 0) {
            xEventGroupWaitBits(fz_events, FZ_EV_LOST, pdFALSE, pdTRUE, pdMS_TO_TICKS(1800));
        }
    }
    fz.handle = BLE_HS_CONN_HANDLE_NONE;
    fz.link_ready = false;
    fz.just_paired = false;
    secure_wipe(fz.sid, sizeof(fz.sid));
    secure_wipe(fz.data, sizeof(fz.data));
}

static void fz_forget_saved(void) {
    ble_addr_t old = {0};
    fz_close_link();
    bool had = fz_clear_saved_peer(&old);
    if (had && fz_init()) {
        (void)ble_store_util_delete_peer(&old);
    }
}

static const char *fz_open_once(const ble_addr_t *a, bool pairing) {
    fz_close_link();
    memset(&fz, 0, sizeof(fz));
    fz.handle = BLE_HS_CONN_HANDLE_NONE;
    xEventGroupClearBits(fz_events, FZ_EV_CONN | FZ_EV_MTU | FZ_EV_GATT | FZ_EV_ENC | FZ_EV_LOST | FZ_EV_NOTIFY);

    if (ble_gap_connect(fz_own, a, 7500, NULL, fz_gap, NULL) != 0) return "range";
    if (!fz_wait_ev(FZ_EV_CONN, 8500) || fz.conn_status != 0) {
        (void)ble_gap_conn_cancel();
        return "range";
    }

    /* Negotiate ATT MTU before discovery so SNCG replies fit cleanly. */
    if (ble_att_mtu(fz.handle) <= 23) {
        fz.mtu_status = -1;
        xEventGroupClearBits(fz_events, FZ_EV_MTU);
        int rc = ble_gattc_exchange_mtu(fz.handle, fz_mtu_cb, NULL);
        if (rc == 0) {
            (void)fz_wait_ev(FZ_EV_MTU, 4000);
        }
    }

    fz.gatt_status = -1;
    xEventGroupClearBits(fz_events, FZ_EV_GATT);
    if (!fz_gatt_wait(ble_gattc_disc_svc_by_uuid(fz.handle, &fz_svc.u, fz_service, NULL), 4000)) return "service";

    fz.gatt_status = -1;
    xEventGroupClearBits(fz_events, FZ_EV_GATT);
    if (!fz_gatt_wait(ble_gattc_disc_all_chrs(fz.handle, fz.start, fz.end, fz_characteristic, NULL), 4000)) return "service";

    fz.gatt_status = -1;
    xEventGroupClearBits(fz_events, FZ_EV_GATT);
    if (!fz_gatt_wait(ble_gattc_disc_all_dscs(fz.handle, fz.value, fz.boundary, fz_descriptor, NULL), 4000)) return "service";

    struct ble_gap_conn_desc d;
    if (ble_gap_conn_find(fz.handle, &d) != 0) return "range";
    if (!d.sec_state.encrypted) {
        fz.enc_status = -1;
        xEventGroupClearBits(fz_events, FZ_EV_ENC);
        if (ble_gap_security_initiate(fz.handle) != 0 ||
            !fz_wait_ev(FZ_EV_ENC, 15000) || fz.enc_status != 0) {
            return "pair";
        }
        fz.just_paired = pairing;
    }
    if (ble_gap_conn_find(fz.handle, &d) != 0 || !d.sec_state.encrypted || !d.sec_state.bonded) return "pair";

    /* Retry kAuth read up to 5 times while the pump commits a newly formed bond. */
    uint8_t zero[16] = {0};
    bool got_sid = false;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (fz_read(fz.auth) && fz.received == 16) {
            if (!memcmp(fz.data, zero, 16)) return "phone";
            if (memcmp(fz.data, zero, 15) != 0 || fz.data[15] != 1) {
                memcpy(fz.sid, fz.data, 16);
                got_sid = true;
                break;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (!got_sid) return "pair";

    bool notify_ok = (fz.cmd_props & BLE_GATT_CHR_PROP_NOTIFY) != 0 || fz.cmd_props == 0;
    uint8_t cccd[2] = { notify_ok ? 1 : 2, 0 };
    fz.gatt_status = -1;
    xEventGroupClearBits(fz_events, FZ_EV_GATT);
    if (!fz_gatt_wait(ble_gattc_write_flat(fz.handle, fz.cccd, cccd, 2, fz_attr, NULL), 4000)) return "service";

    /* Allow the pump to finish enabling notifications on a fresh link. */
    vTaskDelay(pdMS_TO_TICKS(150));
    fz.link_ready = true;
    fz.peer_addr = *a;
    fz_last_io_us = esp_timer_get_time();
    return NULL;
}

static const char *fz_open(const ble_addr_t *a, bool pairing) {
    if (!pairing && !fz_known(a)) return "pair";
    if (!pairing && fz.link_ready && fz.handle != BLE_HS_CONN_HANDLE_NONE &&
        (xEventGroupGetBits(fz_events) & FZ_EV_LOST) == 0 &&
        ble_addr_cmp(&fz.peer_addr, a) == 0) {
        return NULL;
    }
    bool was_known = fz_known(a);
    const char *err = fz_open_once(a, pairing);
    if (err && pairing && was_known && !strcmp(err, "pair")) {
        /* Pump rejected an old bond while user asked to pair: clear stale key and retry once. */
        fz_close_link();
        (void)ble_store_util_delete_peer(a);
        vTaskDelay(pdMS_TO_TICKS(250));
        err = fz_open_once(a, true);
    }
    if (err) fz_close_link();
    return err;
}

/* A command is never replayed after a timeout, even if Wi-Fi is available. */
static char *fz_transfer(int side, bool write, int level, uint8_t *reply, size_t cap) {
    fz_xfer_error = "tx";
    uint8_t frame[48];
    size_t total = fz_request(frame, sizeof(frame), side, write, level);
    uint16_t mtu = ble_att_mtu(fz.handle);
    if (!total || mtu < 23) return NULL;
    xEventGroupClearBits(fz_events, FZ_EV_NOTIFY);
    bool use_no_rsp = (fz.cmd_props & BLE_GATT_CHR_PROP_WRITE_NO_RSP) != 0 || fz.cmd_props == 0;
    for (size_t off = 0; off < total;) {
        if (off > 0) vTaskDelay(pdMS_TO_TICKS(15));
        size_t n = total - off;
        if (n > (size_t)(mtu - 3)) n = mtu - 3;
        if (use_no_rsp) {
            if (ble_gattc_write_no_rsp_flat(fz.handle, fz.value, frame + off, n) != 0) return NULL;
        } else {
            fz.gatt_status = -1;
            xEventGroupClearBits(fz_events, FZ_EV_GATT);
            if (!fz_gatt_wait(ble_gattc_write_flat(fz.handle, fz.value, frame + off, n, fz_attr, NULL), 4000)) return NULL;
        }
        off += n;
    }
    fz_xfer_error = "notify";
    if (!fz_wait_ev(FZ_EV_NOTIFY, 7000)) return NULL;
    fz_xfer_error = "packet";
    size_t used = 0;
    int64_t deadline = esp_timer_get_time() + 4000000;
    while (esp_timer_get_time() < deadline) {
        if (!fz_read(fz.value) || fz.received > cap - used) return NULL;
        memcpy(reply + used, fz.data, fz.received);
        used += fz.received;
        if (used < 10) continue;
        size_t expected = fz_u32(reply + 6);
        if (expected < 14 || expected > cap || used > expected) return NULL;
        if (used == expected) {
            fz_xfer_error = "frame";
            if (used >= 19 && !memcmp(reply, "fUzIoN", 6) && !memcmp(reply + 10, "FAIL:", 5) &&
                fz_crc(reply, used - 4) == fz_u32(reply + used - 4)) {
                fz_xfer_error = "declined";
            }
            fz_last_io_us = esp_timer_get_time();
            return fz_reply(reply, used);
        }
    }
    return NULL;
}

static const char *fz_run(const net_job_t *job, bed_result_t *r) {
    bool scan = job->target == BED_SCAN, pairing = job->target == BED_PAIR;
    bool write = job->target == 0 || job->target == 1;
    int64_t now = esp_timer_get_time();
    if (job->bed_epoch != bed_epoch || !bed_visible) return "cancelled";
    if (write && (!fz_revision[0] || strcmp(job->action, fz_revision) || now >= fz_expires)) return "stale";
    fz_revision[0] = 0;
    if (!fz_init()) return "radio";
    if (ble_gap_disc_active()) return "busy";
    if (job->bed_epoch != bed_epoch || !bed_visible) return "cancelled";
    if (scan) {
        fz_close_link();
        if (ble_gap_conn_active()) return "busy";
        fz_found = 0;
        fz_cand_count = 0;
        fz_pair_until = 0;
        xEventGroupClearBits(fz_events, FZ_EV_SCAN | FZ_EV_LOST);
        struct ble_gap_disc_params scan_params = {
            .itvl = 0x30,
            .window = 0x30,
            .filter_duplicates = 0,
            .passive = 0,
        };
        if (ble_gap_disc(fz_own, 5500, &scan_params, fz_gap, NULL) != 0) return "radio";
        if (!fz_wait_ev(FZ_EV_SCAN, 6500)) {
            (void)ble_gap_disc_cancel();
            return "range";
        }
        int sel = fz_select_candidate(&fz_seen);
        if (sel != 1) return sel > 1 ? "many" : "range";
        fz_found = 1;
        snprintf(r->candidate, sizeof(r->candidate), "%02X%02X%02X",
                 fz_seen.val[2], fz_seen.val[1], fz_seen.val[0]);
        r->bonded = fz_known(&fz_seen);
        fz_pair_until = esp_timer_get_time() + 90000000;
        return "found";
    }
    if (pairing && (fz_found != 1 || now >= fz_pair_until)) return "expired";
    ble_addr_t addr;
    if (pairing) { addr = fz_seen; fz_pair_until = 0; }
    else if (!fz_load(&addr)) return "pair";
    const char *err = fz_open(&addr, pairing);
    if (err) return err;
    r->bonded = true;
    r->mtu = ble_att_mtu(fz.handle);
    /* Persist verified Fuzion peer immediately after bonding/auth so retries never lose it. */
    if (pairing) {
        if (!fz_known(&addr) || !fz_save(&addr)) return "storage";
        r->paired = true;
    } else {
        (void)fz_save(&addr);
    }

    uint8_t reply[512];
    for (int side = 0; side < 2; side++) {
        if (!bed_visible || job->bed_epoch != bed_epoch) return "cancelled";
        r->read_side = side + 1;
        fz.received = 0;
        char *data = fz_transfer(side, false, 0, reply, sizeof(reply));
        if (!data && !strcmp(fz_xfer_error, "notify")) {
            /* Safe one-shot retry for read-only SNCG (never for PSNS writes). */
            vTaskDelay(pdMS_TO_TICKS(350));
            if (fz.handle == BLE_HS_CONN_HANDLE_NONE || !fz.link_ready) {
                if (fz_open(&addr, false) != NULL) {
                    r->bytes = fz.received;
                    if (pairing && fz_known(&addr)) {
                        snprintf(r->candidate, sizeof(r->candidate), "%02X%02X%02X",
                                 addr.val[2], addr.val[1], addr.val[0]);
                        fz_pair_until = esp_timer_get_time() + 90000000;
                    }
                    return fz_xfer_error;
                }
            }
            data = fz_transfer(side, false, 0, reply, sizeof(reply));
        }
        r->bytes = fz.received;
        int rc = fz_read_level(data, &r->values[side]);
        if (rc) {
            if (pairing && rc < 0 && fz_known(&addr)) {
                snprintf(r->candidate, sizeof(r->candidate), "%02X%02X%02X",
                         addr.val[2], addr.val[1], addr.val[0]);
                fz_pair_until = esp_timer_get_time() + 90000000;
            }
            fz_close_link();
            return rc > 0 ? "busy" : (data ? "format" : fz_xfer_error);
        }
    }
    r->read_side = 0;
    if (!bed_visible || job->bed_epoch != bed_epoch) return "cancelled";
    if (write) {
        now = esp_timer_get_time();
        err = fz_check_edit(job->target, job->bed_level,
                            now < fz_expires && now - job->bed_queued_at < 30000000,
                            now < fz_cooldown, fz_last, r->values);
        if (err) return err;
        fz_cooldown = now + 15000000;
        if (fz_transfer(job->target, true, job->bed_level, reply, sizeof(reply))) {
            return "sent";
        }
        fz_close_link();
        return "uncertain";
    }
    memcpy(fz_last, r->values, sizeof(fz_last));
    snprintf(fz_revision, sizeof(fz_revision), "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
    memcpy(r->revision, fz_revision, sizeof(fz_revision));
    fz_expires = esp_timer_get_time() + 120000000;
    fz_last_io_us = esp_timer_get_time();
    return "ok";
}

static const char *fz_call(const net_job_t *job, bed_result_t *out) {
    bed_result_t r = { .epoch = job->bed_epoch };
    const char *status = fz_run(job, &r);
    if (strcmp(status, "ok") && strcmp(status, "sent") && strcmp(status, "busy")) {
        fz_close_link();
    }
    strlcpy(r.code, status, sizeof(r.code));
    if (out) *out = r;
    else xQueueOverwrite(bed_results, &r);
    return status;
}
