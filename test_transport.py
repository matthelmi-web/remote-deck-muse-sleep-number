"""Run the firmware's Fuzion worker and framing code with a fake GATT transport."""
import subprocess, tempfile, os
from pathlib import Path

root = Path(__file__).resolve().parent
source = (root / 'main' / 'bed_ble.h').read_text()
worker = source[source.index('static char *fz_transfer('):source.index('static const char *fz_call(')]
fixture = r'''
#include "fuzion_protocol.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "check failed at line %d\n",__LINE__); exit(1); } } while(0)
typedef struct { uint8_t type; uint8_t val[6]; } ble_addr_t;
typedef struct { int target; long long bed_queued_at; int bed_epoch; char action[24]; int bed_level; } net_job_t;
typedef struct { int values[2]; bool paired, bonded, auto_pc; uint16_t mtu, bytes; int read_side; char candidate[7], revision[17]; } bed_result_t;
struct ble_gap_disc_params { uint16_t itvl, window; int filter_duplicates, passive; };
static struct { int handle, value, gatt_status; uint8_t cmd_props, data[512]; bool link_ready; uint16_t received; } fz;
static int64_t t = 5000000, fz_pair_until, fz_expires, fz_cooldown, fz_last_io_us;
static int bed_epoch = 2, fz_found, fz_cand_count, fz_last[2], paired = 0, opens = 0, closes = 0;
static bool bed_visible = true;
static ble_addr_t fz_seen = { .type = 0, .val = {0x33, 0x22, 0x11, 0, 0, 0} };
static char fz_revision[17];
enum {
    BED_SCAN = -2, BED_PAIR = -3,
    FZ_EV_SYNC = 1, FZ_EV_SCAN = 2, FZ_EV_CONN = 4, FZ_EV_MTU = 8,
    FZ_EV_GATT = 16, FZ_EV_ENC = 32, FZ_EV_NOTIFY = 64, FZ_EV_LOST = 128,
    BLE_GATT_CHR_PROP_WRITE_NO_RSP = 4, BLE_HS_CONN_HANDLE_NONE = 65535
};
static int n_beds = 1, reads, writes, cancel, moving, silent, read_timeout, damage, known, failed, malformed, cut, read_flaky;
static int test_mtu = 23;
static const char *fz_xfer_error;
static int left = 40, right = 65;
static char command[48];
static uint8_t packet[64], answer[80];
static int used, length, offset;
#define ble_att_mtu(x) test_mtu
#define xEventGroupClearBits(x,y) ((void)0)
#define vTaskDelay(x) ((void)0)
#define pdMS_TO_TICKS(x) (x)
#define ble_gap_conn_active() false
#define ble_gap_disc_active() false
#define ble_gap_disc(a,b,c,d,e) (fz_cand_count=n_beds,0)
#define ble_gap_disc_cancel() ((void)0)
#define esp_timer_get_time() t
#define fz_load(x) (paired!=0)
#define fz_save(x) (paired=1)
#define fz_known(x) (known)
#define fz_init() true
static int fz_select_candidate(ble_addr_t *out) { if (n_beds == 1) { *out = fz_seen; return 1; } return n_beds > 1 ? 2 : 0; }
static void fz_close_link(void) { closes++; fz.handle = BLE_HS_CONN_HANDLE_NONE; fz.link_ready = false; }
static const char *fz_open(const ble_addr_t *a, bool p) { (void)a; if (!p && !known) return "pair"; opens++; known = 1; fz.handle = 1; fz.link_ready = true; return NULL; }
static uint32_t esp_random(void) { static uint32_t n; return ++n; }
static bool fz_wait_ev(unsigned bit, unsigned ms) {
    (void)ms;
    if (bit == FZ_EV_SCAN) return true;
    if (bit == FZ_EV_NOTIFY) {
        if (strncmp(command, "PSNS", 4) == 0) return !silent;
        if (read_flaky > 0) { read_flaky--; return false; }
        return !read_timeout;
    }
    return true;
}
static bool fz_gatt_wait(int rc, unsigned ms) { (void)ms; return rc == 0 && fz.gatt_status == 0; }
static int ble_gattc_write_flat(int h, int v, const void *d, int n, void *cb, void *arg) { (void)h;(void)v;(void)d;(void)n;(void)cb;(void)arg; fz.gatt_status = 0; return 0; }
static void *fz_attr = NULL;
static int ble_gattc_write_no_rsp_flat(int h, int v, uint8_t *d, int n) {
    (void)h; (void)v;
    CHECK(n <= test_mtu - 3 && n > 0 && used + n <= 64);
    memcpy(packet + used, d, n); used += n;
    if (used < 10 || used < (int)fz_u32(packet + 6)) return 0;
    CHECK(used == (int)fz_u32(packet + 6) && fz_crc(packet, used - 4) == fz_u32(packet + used - 4));
    memcpy(command, packet + 10, used - 14); command[used - 14] = 0; used = 0;
    int chars;
    if (!strncmp(command, "SNCG", 4)) {
        ++reads;
        CHECK(!strcmp(command, "SNCG left") || !strcmp(command, "SNCG right"));
        if (cancel && command[5] == 'r') ++bed_epoch;
        chars = sprintf((char *)answer + 10, "PASS:ACK %d 30 %d", moving, command[5] == 'l' ? left : right);
    } else {
        ++writes;
        if (!strcmp(command, "PSNS left 45")) left = 45;
        else if (!strcmp(command, "PSNS right 60")) right = 60;
        else CHECK(false);
        chars = sprintf((char *)answer + 10, "PASS:ACK");
    }
    if (failed) chars = sprintf((char *)answer + 10, "FAIL:0");
    if (malformed) chars = sprintf((char *)answer + 10, "PASS:ACK 0 44 x");
    memcpy(answer, "fUzIoN", 6); length = chars + 14; offset = 0;
    fz_put(answer + 6, length); fz_put(answer + length - 4, fz_crc(answer, length - 4));
    if (damage) answer[17] ^= 1;
    return 0;
}
static bool fz_read(int h) {
    (void)h;
    if (cut && offset) return false;
    fz.received = length - offset > test_mtu - 1 ? test_mtu - 1 : length - offset;
    memcpy(fz.data, answer + offset, fz.received); offset += fz.received; return fz.received > 0;
}
'''
cases = r'''
static net_job_t j = { .bed_epoch = 2 };
static bed_result_t r;
static void expect(int target, int value, const char *code) {
    j.target = target; j.bed_level = value; j.bed_queued_at = t; j.bed_epoch = bed_epoch;
    memset(&r, 0, sizeof(r)); const char *result = fz_run(&j, &r);
    if (strcmp(result, code)) fprintf(stderr, "%s instead of %s\n", result, code);
    CHECK(!strcmp(result, code));
    if (!strcmp(code, "ok")) strcpy(j.action, r.revision);
}
int main(void) {
    expect(-1, 0, "pair");
    n_beds = 0; expect(BED_SCAN, 0, "range");
    n_beds = 2; expect(BED_SCAN, 0, "many");
    expect(BED_PAIR, 0, "expired");
    n_beds = 1; expect(BED_SCAN, 0, "found"); CHECK(!strcmp(r.candidate, "112233"));
    t += 91000000; expect(BED_PAIR, 0, "expired");
    expect(BED_SCAN, 0, "found"); CHECK(!r.bonded);
    /* Immediate persistence after pairing even when first SNCG times out! */
    read_timeout = 1; expect(BED_PAIR, 0, "notify");
    CHECK(r.bonded && r.paired && paired == 1 && r.read_side == 1 && !strcmp(r.candidate, "112233") && !writes);
    read_timeout = 0;
    /* One-shot retry succeeds on transient SNCG notify miss. */
    read_flaky = 1; expect(-1, 0, "ok"); CHECK(r.values[0] == 40 && r.values[1] == 65);
    cut = 1; expect(-1, 0, "packet"); cut = 0;
    damage = 1; expect(-1, 0, "frame"); damage = 0;
    failed = 1; expect(-1, 0, "declined"); failed = 0;
    malformed = 1; expect(-1, 0, "format"); malformed = 0;
    CHECK(!writes && !r.revision[0]);
    test_mtu = 247; expect(-1, 0, "ok"); CHECK(r.mtu == 247 && r.bonded);
    test_mtu = 23; expect(-1, 0, "ok"); CHECK(r.mtu == 23 && r.values[0] == 40 && r.values[1] == 65);
    expect(BED_SCAN, 0, "found"); expect(BED_PAIR, 0, "ok");
    CHECK(paired && r.paired && r.values[0] == 40 && r.values[1] == 65 && !writes);
    expect(0, 45, "sent"); CHECK(writes == 1 && left == 45 && right == 65);
    expect(0, 45, "stale"); CHECK(writes == 1);
    expect(-1, 0, "ok"); expect(1, 60, "busy"); CHECK(writes == 1);
    t += 16000000; expect(-1, 0, "ok"); left = 50; expect(1, 60, "stale"); CHECK(writes == 1);
    expect(-1, 0, "ok"); t += 125000000; expect(1, 60, "stale");
    expect(-1, 0, "ok"); moving = 1; expect(1, 60, "busy"); moving = 0;
    expect(-1, 0, "ok"); cancel = 1; expect(1, 60, "cancelled"); cancel = 0; CHECK(writes == 1);
    expect(-1, 0, "ok"); silent = 1; expect(1, 60, "uncertain"); expect(1, 60, "stale");
    CHECK(writes == 2 && left == 50 && right == 60);
    t += 16000000; expect(-1, 0, "ok"); CHECK(r.values[0] == 50 && r.values[1] == 60);
    puts("Simulated GATT workflow passed, including immediate peer save, SNCG retry, and no replay.");
}
'''
with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
    tmp = Path(tmp)
    (tmp / 'mock.c').write_text(fixture + worker + cases)
    zig = Path('tts_work/deck_fuzion/test_tools/ziglang/zig.exe').resolve()
    cc = [str(zig), 'cc'] if zig.exists() else [os.environ.get("CC", "cc")]
    exe = tmp / ('mock.exe' if os.name == 'nt' else 'mock')
    subprocess.run([*cc, '-O1', '-std=c11', '-I', str(root / 'main'), str(tmp / 'mock.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=5)
