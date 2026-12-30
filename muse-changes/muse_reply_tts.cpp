/*
 * Multi-tier resilient spoken-reply synthesis for Muse on ESP32-S3:
 *   Tier 1 (edge_direct): Standalone on-device Microsoft Edge Neural TTS
 *                         (speech.platform.bing.com WSS, 24 kHz 48 kbps MP3,
 *                          Sec-MS-GEC v2 + HTTP Date clock-skew self-healing).
 *                         Requires NO PC, NO relay, and NO paid API key.
 *   Tier 2 (pc_relay):    Authenticated local HTTPS relay (fast 2.2s failover)
 *                         when configured in NVS.
 *   Tier 3 (google_gtx):  Standalone on-device Google Cloud Translate TTS
 *                         (translate.googleapis.com, sentence-chunked MP3).
 *   Tier 4 (google_web):  Standalone on-device Google Translate Web TTS
 *                         (translate.google.com, independent backup host).
 */
#include "muse_reply_tts.h"
#include "muse_tts.h"
extern "C" {
#include "muse_settings.h"
}

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <new>
#include <strings.h>

extern "C" {
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"
}

static const char *TAG = "muse_reply_tts";

static constexpr size_t RING_SIZE = 64 * 1024;
static constexpr size_t READ_SIZE = 4096;
static constexpr size_t WS_MSG_CAP = 48 * 1024;
static constexpr size_t REQ_BUF_CAP = 16384;
static constexpr size_t GUARD_PAD = 64;
static constexpr size_t CLEAN_CAP = 4096;
static constexpr size_t MAX_AUDIO_BYTES = 2 * 1024 * 1024;
static constexpr int64_t IDLE_US = 18 * 1000000LL;
static constexpr int64_t TOTAL_US = 400 * 1000000LL;

static constexpr const char *kEdgeHost = "speech.platform.bing.com";
static constexpr const char *kTrustedClientToken = "6A5AA1D4EAFF4E9FB37E23D68491D6F4";
static constexpr const char *kSecMsGecVersion = "2-143.0.3650.75";
static constexpr const char *kEdgeOrigin = "chrome-extension://jdiccldimpdaibmpdkjnbmckianbfold";
static constexpr const char *kEdgeUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/143.0.0.0 Safari/537.36 Edg/143.0.0.0";

enum tts_mode_t : uint8_t {
    MODE_AUTO = 0,
    MODE_EDGE = 1,
    MODE_RELAY = 2,
    MODE_GOOGLE = 3,
};

struct job_t {
    char url[192];
    char token[65];
    char voice[64];
    unsigned char ca[1024];
    size_t ca_length;
    bool has_relay;
    bool probe = false;
    tts_mode_t mode;

    char clean[CLEAN_CAP];
    size_t clean_len;
    char *relay_body;

    uint8_t *storage;       /* RING_SIZE + 1 + READ_SIZE + WS_MSG_CAP + REQ_BUF_CAP in PSRAM */
    StreamBufferHandle_t ring;
    StaticStreamBuffer_t ring_control;

    std::atomic<unsigned> references{1};
    std::atomic_bool cancel{false};
    std::atomic_bool done{false};
    std::atomic_bool error{false};
    size_t bytes{0};
    int last_status{0};
    const char *used_provider{"none"};
};

static std::atomic<job_t *> s_current{nullptr};
static QueueHandle_t s_requests = nullptr;
static SemaphoreHandle_t s_api_lock = nullptr;
static StaticSemaphore_t s_api_lock_buf;
static portMUX_TYPE s_api_init_mux = portMUX_INITIALIZER_UNLOCKED;

static inline void api_lock(void)
{
    portENTER_CRITICAL(&s_api_init_mux);
    if (!s_api_lock) {
        s_api_lock = xSemaphoreCreateMutexStatic(&s_api_lock_buf);
    }
    portEXIT_CRITICAL(&s_api_init_mux);
    xSemaphoreTake(s_api_lock, portMAX_DELAY);
}

static inline void api_unlock(void)
{
    xSemaphoreGive(s_api_lock);
}

static inline uint8_t *job_rx_buf(job_t *job)
{
    return job->storage + RING_SIZE + 1 + GUARD_PAD;
}

static inline uint8_t *job_ws_msg(job_t *job)
{
    return job_rx_buf(job) + READ_SIZE + GUARD_PAD;
}

static inline char *job_req_buf(job_t *job)
{
    return reinterpret_cast<char *>(job_ws_msg(job) + WS_MSG_CAP + GUARD_PAD);
}
static std::atomic<int64_t> s_clock_offset_s{0};
static std::atomic<unsigned> s_completed{0};
static std::atomic<unsigned> s_interrupted{0};
static std::atomic<unsigned> s_failures{0};
static std::atomic<int> s_last_http{0};
static std::atomic<unsigned> s_last_bytes{0};
static std::atomic<const char *> s_last_provider{"none"};

/* ---- Sec-MS-GEC v2 (exact fixed-width port of edge-tts 7.4 DRM) ---- */

static inline uint32_t rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static inline uint32_t rol16(uint32_t x)
{
    return (x << 16) | (x >> 16);
}

static inline uint32_t sha_sigma0(uint32_t x)
{
    return rotr32(x, 7) ^ rotr32(x, 18) ^ (x >> 3);
}

static inline uint32_t sha_sigma1(uint32_t x)
{
    return rotr32(x, 17) ^ rotr32(x, 19) ^ (x >> 10);
}

static inline uint32_t sha_big_sigma0(uint32_t x)
{
    return rotr32(x, 2) ^ rotr32(x, 13) ^ rotr32(x, 22);
}

static inline uint32_t sha_big_sigma1(uint32_t x)
{
    return rotr32(x, 6) ^ rotr32(x, 11) ^ rotr32(x, 25);
}

static const uint32_t kSha256Initial[8] = {
    0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au,
    0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u,
};

static const uint32_t kSha256State[8] = {
    0xFD9FBEA2u, 0x91243CE7u, 0xBE499094u, 0xCD2E1E0Au,
    0x6C006F49u, 0x04BD35ABu, 0xFEB0A7E4u, 0x03EFFBD2u,
};

static const uint32_t kSha256Schedule[14] = {
    0xEB24BF9Eu, 0x1558691Fu, 0xA0C09EE2u, 0x0CFA32BAu,
    0xA622EE8Cu, 0xD1DD9491u, 0xC0DD25A0u, 0xF9E70AB6u,
    0xF0C31573u, 0x7058CE4Eu, 0x7188E606u, 0x00E5AB33u,
    0xD258B060u, 0x72766564u,
};

static const uint32_t kSha256K[64] = {
    0x428A2F98u, 0x71374491u, 0xB5C0FBCFu, 0xE9B5DBA5u, 0x3956C25Bu, 0x59F111F1u, 0x923F82A4u, 0xAB1C5ED5u,
    0xD807AA98u, 0x12835B01u, 0x243185BEu, 0x550C7DC3u, 0x72BE5D74u, 0x80DEB1FEu, 0x9BDC06A7u, 0xC19BF174u,
    0xE49B69C1u, 0xEFBE4786u, 0x0FC19DC6u, 0x240CA1CCu, 0x2DE92C6Fu, 0x4A7484AAu, 0x5CB0A9DCu, 0x76F988DAu,
    0x983E5152u, 0xA831C66Du, 0xB00327C8u, 0xBF597FC7u, 0xC6E00BF3u, 0xD5A79147u, 0x06CA6351u, 0x14292967u,
    0x27B70A85u, 0x2E1B2138u, 0x4D2C6DFCu, 0x53380D13u, 0x650A7354u, 0x766A0ABBu, 0x81C2C92Eu, 0x92722C85u,
    0xA2BFE8A1u, 0xA81A664Bu, 0xC24B8B70u, 0xC76C51A3u, 0xD192E819u, 0xD6990624u, 0xF40E3585u, 0x106AA070u,
    0x19A4C116u, 0x1E376C08u, 0x2748774Cu, 0x34B0BCB5u, 0x391C0CB3u, 0x4ED8AA4Au, 0x5B9CCA4Fu, 0x682E6FF3u,
    0x748F82EEu, 0x78A5636Fu, 0x84C87814u, 0x8CC70208u, 0x90BEFFFAu, 0xA4506CEBu, 0xBEF9A3F7u, 0xC67178F2u,
};

static const uint32_t kCs64Coeffs[14][2] = {
    {0xE82E91B1u, 0xB32700D0u}, {0x44DE24C6u, 0x88DFF51Du},
    {0x3BEB65BCu, 0x29514038u}, {0xC89C5933u, 0xB328CBDFu},
    {0x8D1EC211u, 0xD405B4D5u}, {0x314EF5D5u, 0x26E55F3Cu},
    {0xE92491B1u, 0x607801C6u}, {0xF0A5B9D5u, 0x82B2C1FBu},
    {0x06064CF3u, 0xFA51A3DAu}, {0xDA79FA60u, 0x207CC464u},
    {0xBED20560u, 0x3C3C74F3u}, {0x89F9C9F8u, 0xD2D14B61u},
    {0x35FA38C6u, 0xBB04A2C1u}, {0xCB49E3C6u, 0xC5626167u},
};

static void gec_sha256_rounds(const uint32_t in_st[8], const uint32_t w[64], int first_round, uint32_t out_st[8])
{
    uint32_t a = in_st[0], b = in_st[1], c = in_st[2], d = in_st[3];
    uint32_t e = in_st[4], f = in_st[5], g = in_st[6], h = in_st[7];
    for (int i = first_round; i < 64; i++) {
        uint32_t k = (first_round == 14 && i == 14) ? 0xC9DC06A7u : kSha256K[i];
        uint32_t t1 = h + sha_big_sigma1(e) + (g ^ (e & (f ^ g))) + k + w[i];
        uint32_t t2 = sha_big_sigma0(a) + ((a & b) | (c & (a | b)));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    out_st[0] = a; out_st[1] = b; out_st[2] = c; out_st[3] = d;
    out_st[4] = e; out_st[5] = f; out_st[6] = g; out_st[7] = h;
}

static void generate_sec_ms_gec_v2(int64_t unix_sec, char out_token[82])
{
    int64_t ticks = unix_sec + 11644473600LL;
    int64_t rem = ticks % 300LL;
    if (rem < 0) rem += 300LL;
    ticks -= rem;
    if (ticks < 0) ticks = 0;
    uint64_t ns100 = (uint64_t)ticks * 10000000ULL;

    char data_str[64];
    int dlen = snprintf(data_str, sizeof(data_str), "%llu%s",
                        (unsigned long long)ns100, kTrustedClientToken);
    const uint8_t *data = reinterpret_cast<const uint8_t *>(data_str);
    size_t n = (dlen > 7 && (size_t)dlen < sizeof(data_str)) ? (size_t)dlen : 50;

    /* 1. Modified SHA-256 */
    uint32_t w[64] = {};
    w[14] = ((uint32_t)data[0] << 16) | ((uint32_t)data[1] << 8) | (uint32_t)data[2];
    w[15] = ((uint32_t)data[3] << 24) | ((uint32_t)data[4] << 16) | ((uint32_t)data[5] << 8) | (uint32_t)data[6];
    for (int i = 16; i < 30; i++) {
        uint32_t v = kSha256Schedule[i - 16];
        if (i - 2 >= 14) {
            uint32_t s1 = sha_sigma1(w[i - 2]);
            if (i == 16) s1 ^= 0x000B92C0u;
            v += s1;
        }
        if (i - 7 >= 14) v += w[i - 7];
        if (i - 15 >= 14) {
            uint32_t s0 = sha_sigma0(w[i - 15]);
            if (i == 29) s0 ^= 0x059C0B80u;
            v += s0;
        }
        w[i] = v;
    }
    w[30] = sha_sigma1(w[28]) + w[23] + sha_sigma0(w[15]) + w[14] + 0xC9DC06A7u - kSha256K[14];
    for (int i = 31; i < 64; i++) {
        w[i] = sha_sigma1(w[i - 2]) + w[i - 7] + sha_sigma0(w[i - 15]) + w[i - 16];
    }

    uint32_t wrk[8], state[8];
    gec_sha256_rounds(kSha256State, w, 14, wrk);
    for (int i = 0; i < 8; i++) state[i] = kSha256Initial[i] + wrk[i];

    size_t total_len = 57 + n;
    uint8_t padded[128] = {};
    size_t tail_len = n - 7;
    memcpy(padded, data + 7, tail_len);
    padded[tail_len] = 0x80u;
    int mod = (55 - (int)total_len) % 64;
    if (mod < 0) mod += 64;
    size_t pad_end = tail_len + 1 + (size_t)mod;
    uint64_t bit_len = (uint64_t)total_len * 8ULL;
    for (int i = 0; i < 8; i++) {
        padded[pad_end + (size_t)i] = (uint8_t)(bit_len >> (56 - i * 8));
    }
    size_t padded_total = pad_end + 8;

    for (size_t off = 0; off < padded_total; off += 64) {
        uint32_t bw[64] = {};
        for (int i = 0; i < 16; i++) {
            const uint8_t *p = padded + off + (size_t)(i * 4);
            bw[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
        }
        for (int i = 16; i < 64; i++) {
            bw[i] = sha_sigma1(bw[i - 2]) + bw[i - 7] + sha_sigma0(bw[i - 15]) + bw[i - 16];
        }
        gec_sha256_rounds(state, bw, 0, wrk);
        for (int i = 0; i < 8; i++) state[i] += wrk[i];
    }

    uint8_t digest[32];
    for (int i = 0; i < 8; i++) {
        digest[i * 4 + 0] = (uint8_t)(state[i] >> 24);
        digest[i * 4 + 1] = (uint8_t)(state[i] >> 16);
        digest[i * 4 + 2] = (uint8_t)(state[i] >> 8);
        digest[i * 4 + 3] = (uint8_t)(state[i]);
    }

    /* 2. CS64 digest */
    uint32_t key_a = ((uint32_t)digest[0] | ((uint32_t)digest[1] << 8) |
                      ((uint32_t)digest[2] << 16) | ((uint32_t)digest[3] << 24)) | 1u;
    uint32_t key_b = ((uint32_t)digest[4] | ((uint32_t)digest[5] << 8) |
                      ((uint32_t)digest[6] << 16) | ((uint32_t)digest[7] << 24)) | 1u;
    uint32_t f0 = key_a * 0x82893933u;
    uint32_t f1 = key_b * 0x82893933u;

    uint32_t terms[32] = {};
    uint32_t offsets[32] = {};
    size_t tcount = 14;
    for (size_t i = 0; i < 14; i++) {
        terms[i] = kCs64Coeffs[i][0] * ((i & 1u) ? f1 : f0);
        offsets[i] = kCs64Coeffs[i][1];
    }

    uint8_t le_buf[72] = {};
    memcpy(le_buf + 1, data, n);
    size_t le_bytes = ((1 + n + 7) / 8) * 8;
    size_t le_words = le_bytes / 4;
    for (size_t idx = 0; idx < le_words && tcount < 32; idx++) {
        const uint8_t *p = le_buf + idx * 4;
        uint32_t word = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        uint32_t term = word * ((idx & 1u) ? key_b : key_a);
        uint32_t off_v = rol16(word) * ((idx & 1u) ? 0xC31713DBu : 0xEF0569FBu);
        if (idx == 0) {
            term += 0xF2F90B1Au * f0;
            off_v += 0x0B1A0000u;
        }
        terms[tcount] = term;
        offsets[tcount] = off_v;
        tcount++;
    }

    uint32_t swap_acc = 0, swap_last = 0, st_cs = 0, acc = 0;
    for (size_t idx = 0; idx + 1 < tcount; idx += 2) {
        uint32_t x = terms[idx], y = terms[idx + 1];
        uint32_t t = rol16(offsets[idx] + x);
        uint32_t q = t * 0x76F50F34u;
        swap_acc += rol16(q) * 0xC3EFEA97u + q;

        t = rol16(offsets[idx + 1] + y);
        q = t * 0x1881CE3Cu;
        swap_last = rol16(q) * 0x35BD1EC9u + q;
        swap_acc += swap_last;

        st_cs = st_cs * key_a + x;
        st_cs = rol16(st_cs) * 0xCF98B111u;
        st_cs = rol16(st_cs) * 0x87085B9Fu;
        st_cs = rol16(st_cs) * 0x12CEB96Du;
        st_cs = rol16(st_cs) * 0x257E1D83u;
        acc += st_cs;

        t = st_cs * key_b + y;
        t = rol16(t) * 0xA27416F5u;
        t = rol16(t) * 0xD38396FFu;
        st_cs = rol16(rol16(t) * 0x7C932B89u) * 0xBFA49F69u;
        acc += st_cs;
    }

    uint32_t cs0 = swap_last ^ st_cs;
    uint32_t cs1 = swap_acc ^ acc;
    uint8_t cs_bytes[8] = {
        (uint8_t)(cs0), (uint8_t)(cs0 >> 8), (uint8_t)(cs0 >> 16), (uint8_t)(cs0 >> 24),
        (uint8_t)(cs1), (uint8_t)(cs1 >> 8), (uint8_t)(cs1 >> 16), (uint8_t)(cs1 >> 24),
    };

    static const char kHex[] = "0123456789ABCDEF";
    char *o = out_token;
    for (int i = 0; i < 8; i++) {
        *o++ = kHex[cs_bytes[i] >> 4];
        *o++ = kHex[cs_bytes[i] & 0x0Fu];
    }
    *o++ = '-';
    for (int i = 0; i < 32; i++) {
        *o++ = kHex[digest[i] >> 4];
        *o++ = kHex[digest[i] & 0x0Fu];
    }
    *o = '\0';
}

/* ---- Clock & RFC-2616 HTTP Date parsing ---- */

static int64_t calibrated_unix_now(void)
{
    return (int64_t)time(nullptr) + s_clock_offset_s.load(std::memory_order_relaxed);
}

static bool update_clock_from_http_headers(const char *hdrs)
{
    const char *p = strcasestr(hdrs, "\nDate:");
    if (!p) p = (!strncasecmp(hdrs, "Date:", 5)) ? hdrs : nullptr;
    if (!p) return false;
    while (*p && *p != ':') p++;
    if (*p == ':') p++;
    while (*p == ' ' || *p == '\t') p++;
    const char *comma = strchr(p, ',');
    if (comma && comma - p <= 10) {
        p = comma + 1;
        while (*p == ' ') p++;
    }
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
    char mon_str[4] = {};
    if (sscanf(p, "%d %3s %d %d:%d:%d", &day, mon_str, &year, &hh, &mm, &ss) != 6) {
        return false;
    }
    static const char *const kMonths[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    int mon = 0;
    for (int i = 0; i < 12; i++) {
        if (!strncasecmp(mon_str, kMonths[i], 3)) { mon = i + 1; break; }
    }
    if (mon == 0 || year < 2024 || day < 1 || day > 31) return false;

    int y = year - (mon <= 2 ? 1 : 0);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (unsigned)(mon + (mon > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)day - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    int64_t days = (int64_t)era * 146097LL + (int64_t)doe - 719468LL;
    int64_t server_epoch = days * 86400LL + (int64_t)hh * 3600LL + (int64_t)mm * 60LL + (int64_t)ss;
    s_clock_offset_s.store(server_epoch - (int64_t)time(nullptr), std::memory_order_relaxed);
    return true;
}

static void format_edge_timestamp(char *out, size_t cap)
{
    int64_t epoch = calibrated_unix_now();
    if (epoch < 1767225600LL) epoch = 1767225600LL;
    time_t t = (time_t)epoch;
    struct tm tm_utc = {};
    gmtime_r(&t, &tm_utc);
    strftime(out, cap, "%a %b %d %Y %H:%M:%S GMT+0000 (Coordinated Universal Time)", &tm_utc);
}

static void random_hex(char *out, size_t bytes, bool upper)
{
    static const char kLo[] = "0123456789abcdef";
    static const char kUp[] = "0123456789ABCDEF";
    const char *hex = upper ? kUp : kLo;
    uint8_t rnd[16];
    while (bytes > 0) {
        size_t take = bytes < sizeof(rnd) ? bytes : sizeof(rnd);
        esp_fill_random(rnd, take);
        for (size_t i = 0; i < take; i++) {
            *out++ = hex[rnd[i] >> 4];
            *out++ = hex[rnd[i] & 0x0Fu];
        }
        bytes -= take;
    }
    *out = '\0';
}

/* ---- Job lifecycle & NVS settings ---- */

static job_t *create_job(void)
{
    void *mem = heap_caps_malloc(sizeof(job_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!mem) mem = heap_caps_malloc(sizeof(job_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return mem ? new (mem) job_t{} : nullptr;
}

static void release_job(job_t *job)
{
    if (!job) return;
    if (job->references.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    if (job->ring) vStreamBufferDelete(job->ring);
    heap_caps_free(job->storage);
    if (job->relay_body) {
        mbedtls_platform_zeroize(job->relay_body, strlen(job->relay_body));
        cJSON_free(job->relay_body);
    }
    mbedtls_platform_zeroize(job->token, sizeof(job->token));
    mbedtls_platform_zeroize(job->clean, sizeof(job->clean));
    job->~job_t();
    heap_caps_free(job);
}

static bool voice_allowed(const char *voice)
{
    return !strcmp(voice, "en-US-ChristopherNeural") ||
           !strcmp(voice, "en-US-AndrewMultilingualNeural") ||
           !strcmp(voice, "en-US-GuyNeural") ||
           !strcmp(voice, "en-US-AriaNeural") ||
           !strcmp(voice, "en-US-EmmaMultilingualNeural");
}

static const char *mode_name(tts_mode_t mode)
{
    switch (mode) {
    case MODE_EDGE:   return "edge";
    case MODE_RELAY:  return "relay";
    case MODE_GOOGLE: return "google";
    case MODE_AUTO:
    default:          return "auto";
    }
}

static bool parse_mode(const char *s, tts_mode_t *out)
{
    if (!strcmp(s, "auto"))   { *out = MODE_AUTO;   return true; }
    if (!strcmp(s, "edge"))   { *out = MODE_EDGE;   return true; }
    if (!strcmp(s, "relay"))  { *out = MODE_RELAY;  return true; }
    if (!strcmp(s, "google")) { *out = MODE_GOOGLE; return true; }
    return false;
}

/* Returns true whenever speech is enabled; standalone cloud tiers need no NVS relay. */
static bool load_settings(job_t *job)
{
    uint8_t enabled = 1;
    strcpy(job->voice, "en-US-ChristopherNeural");
    job->mode = MODE_AUTO;
    job->has_relay = false;

    nvs_handle_t handle;
    if (nvs_open("reply_tts", NVS_READONLY, &handle) == ESP_OK) {
        nvs_get_u8(handle, "enabled", &enabled);
        size_t length = sizeof(job->voice);
        if (nvs_get_str(handle, "voice", job->voice, &length) != ESP_OK || !voice_allowed(job->voice)) {
            strcpy(job->voice, "en-US-ChristopherNeural");
        }
        char mode_str[16] = {};
        length = sizeof(mode_str);
        if (nvs_get_str(handle, "mode", mode_str, &length) == ESP_OK) {
            parse_mode(mode_str, &job->mode);
        }
        length = sizeof(job->url);
        bool ok = nvs_get_str(handle, "url", job->url, &length) == ESP_OK;
        length = sizeof(job->token);
        ok = ok && nvs_get_str(handle, "token", job->token, &length) == ESP_OK;
        job->ca_length = sizeof(job->ca);
        ok = ok && nvs_get_blob(handle, "ca", job->ca, &job->ca_length) == ESP_OK;
        job->has_relay = ok && !strncmp(job->url, "https://", 8) && strlen(job->token) >= 32 && job->ca_length > 0;
        nvs_close(handle);
    }
    if (!enabled) return false;
    if (job->mode == MODE_RELAY && !job->has_relay) return false;
    return true;
}

/* ---- Text cleaning & UTF-8 boundary helpers ---- */

static size_t utf8_safe_prefix(const char *s, size_t max_bytes)
{
    size_t len = strlen(s);
    if (len <= max_bytes) return len;
    size_t cut = max_bytes;
    while (cut > 0 && ((uint8_t)s[cut] & 0xC0u) == 0x80u) {
        cut--;
    }
    return cut ? cut : max_bytes;
}

static size_t split_natural_chunk(const char *p, size_t rem, size_t max_chunk)
{
    if (rem <= max_chunk) return rem;
    size_t clen = utf8_safe_prefix(p, max_chunk);
    size_t min_keep = max_chunk / 4;
    for (size_t k = clen; k > min_keep; k--) {
        char prev = p[k - 1];
        if ((prev == '.' || prev == '!' || prev == '?' || prev == ';' || prev == ':') && p[k] == ' ') {
            return k;
        }
    }
    for (size_t k = clen; k > min_keep; k--) {
        if (p[k - 1] == ',' && p[k] == ' ') {
            return k;
        }
    }
    for (size_t k = clen; k > min_keep; k--) {
        if (p[k] == ' ') {
            return k;
        }
    }
    return clen;
}

static size_t clean_speech_text(const char *raw, char *out, size_t cap)
{
    size_t n = 0;
    for (const unsigned char *s = reinterpret_cast<const unsigned char *>(raw); *s && n + 1 < cap; s++) {
        unsigned char c = *s;
        if (c == '*' || c == '_' || c == '`' || c == '#' || c == '~') continue;
        if (c < 0x20u || c == 0x7Fu) c = ' ';
        if (c == ' ' && (n == 0 || out[n - 1] == ' ')) continue;
        out[n++] = (char)c;
    }
    while (n > 0 && out[n - 1] == ' ') n--;
    out[n] = '\0';
    return n;
}

static bool enqueue_audio(job_t *job, const uint8_t *data, size_t length, int64_t deadline_us)
{
    if (!length) return true;
    if (length > MAX_AUDIO_BYTES - job->bytes) return false;
    size_t offset = 0;
    int64_t last_progress = esp_timer_get_time();
    while (offset < length) {
        int64_t now = esp_timer_get_time();
        if (job->cancel.load(std::memory_order_relaxed) || now >= deadline_us || now - last_progress >= IDLE_US) {
            return false;
        }
        size_t sent = xStreamBufferSend(job->ring, data + offset, length - offset, pdMS_TO_TICKS(40));
        offset += sent;
        job->bytes += sent;
        if (sent) last_progress = now;
    }
    return true;
}

/* ---- Non-blocking TLS socket helpers ---- */

static esp_tls_t *open_nonblocking_tls(const char *host, int timeout_ms)
{
    esp_tls_t *tls = esp_tls_init();
    if (!tls) return nullptr;
    esp_tls_cfg_t cfg = {};
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.timeout_ms = timeout_ms;
    if (esp_tls_conn_new_sync(host, strlen(host), 443, &cfg, tls) != 1) {
        esp_tls_conn_destroy(tls);
        return nullptr;
    }
    int fd = -1;
    if (esp_tls_get_conn_sockfd(tls, &fd) == ESP_OK && fd >= 0) {
        lwip_fcntl(fd, F_SETFL, lwip_fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    }
    return tls;
}

static void wait_socket(esp_tls_t *tls, bool for_write, int wait_ms)
{
    int fd = -1;
    if (esp_tls_get_conn_sockfd(tls, &fd) != ESP_OK || fd < 0) {
        vTaskDelay(pdMS_TO_TICKS(wait_ms));
        return;
    }
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    struct timeval tv = {};
    tv.tv_sec = wait_ms / 1000;
    tv.tv_usec = (wait_ms % 1000) * 1000;
    lwip_select(fd + 1, for_write ? nullptr : &fds, for_write ? &fds : nullptr, nullptr, &tv);
}

static bool tls_write_all(esp_tls_t *tls, job_t *job, const void *buf, size_t len, int64_t deadline_us)
{
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    size_t sent = 0;
    while (sent < len) {
        if (job->cancel.load(std::memory_order_relaxed) || esp_timer_get_time() >= deadline_us) {
            return false;
        }
        ssize_t w = esp_tls_conn_write(tls, p + sent, len - sent);
        if (w > 0) {
            sent += (size_t)w;
        } else if (w == ESP_TLS_ERR_SSL_WANT_READ || w == ESP_TLS_ERR_SSL_WANT_WRITE) {
            wait_socket(tls, w == ESP_TLS_ERR_SSL_WANT_WRITE, 25);
        } else {
            return false;
        }
    }
    return true;
}

/* Returns >0 bytes read, 0 on clean EOF, -1 on error/timeout/cancel. */
static ssize_t tls_read_some(esp_tls_t *tls, job_t *job, void *buf, size_t cap, int64_t idle_timeout_us, int64_t hard_deadline_us)
{
    int64_t start = esp_timer_get_time();
    for (;;) {
        int64_t now = esp_timer_get_time();
        if (job->cancel.load(std::memory_order_relaxed) || now >= hard_deadline_us || now - start >= idle_timeout_us) {
            return -1;
        }
        ssize_t n = esp_tls_conn_read(tls, buf, cap);
        if (n > 0) return n;
        if (n == 0) return 0;
        if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (esp_tls_get_bytes_avail(tls) <= 0) {
                wait_socket(tls, n == ESP_TLS_ERR_SSL_WANT_WRITE, 25);
            }
            continue;
        }
        return -1;
    }
}

/* ---- Tier 1: Direct On-Device Microsoft Edge Neural TTS ---- */

static bool send_ws_frame(esp_tls_t *tls, job_t *job, uint8_t opcode, const void *payload, size_t len,
                          uint8_t *scratch, int64_t deadline_us)
{
    uint8_t mask[4];
    esp_fill_random(mask, sizeof(mask));
    size_t hlen = 0;
    scratch[hlen++] = (uint8_t)(0x80u | (opcode & 0x0Fu));
    if (len < 126) {
        scratch[hlen++] = (uint8_t)(0x80u | len);
    } else if (len < 65536) {
        scratch[hlen++] = 0x80u | 126u;
        scratch[hlen++] = (uint8_t)(len >> 8);
        scratch[hlen++] = (uint8_t)(len);
    } else {
        return false;
    }
    memcpy(scratch + hlen, mask, 4);
    hlen += 4;
    if (hlen + len > REQ_BUF_CAP) return false;
    const uint8_t *src = static_cast<const uint8_t *>(payload);
    for (size_t i = 0; i < len; i++) {
        scratch[hlen + i] = src[i] ^ mask[i & 3u];
    }
    return tls_write_all(tls, job, scratch, hlen + len, deadline_us);
}

static size_t xml_escape(const char *src, size_t src_len, char *dst, size_t dst_cap)
{
    size_t o = 0;
    for (size_t i = 0; i < src_len; i++) {
        const char *rep = nullptr;
        size_t rlen = 0;
        switch (src[i]) {
        case '&':  rep = "&amp;";  rlen = 5; break;
        case '<':  rep = "&lt;";   rlen = 4; break;
        case '>':  rep = "&gt;";   rlen = 4; break;
        case '\'': rep = "&apos;"; rlen = 6; break;
        case '"':  rep = "&quot;"; rlen = 6; break;
        default: break;
        }
        if (rep) {
            if (o + rlen >= dst_cap) break;
            memcpy(dst + o, rep, rlen);
            o += rlen;
        } else {
            if (o + 1 >= dst_cap) break;
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
    return o;
}

static bool edge_speak_chunk(job_t *job, const char *chunk, size_t chunk_len, int64_t deadline_us)
{
    uint8_t *rx_buf  = job_rx_buf(job);
    uint8_t *ws_msg  = job_ws_msg(job);
    char    *req_buf = job_req_buf(job);

    for (int attempt = 0; attempt < 2; attempt++) {
        if (job->cancel.load(std::memory_order_relaxed)) return false;

        esp_tls_t *tls = open_nonblocking_tls(kEdgeHost, 6000);
        if (!tls) return false;

        char conn_id[33], muid[33], gec[82];
        random_hex(conn_id, 16, false);
        random_hex(muid, 16, true);
        generate_sec_ms_gec_v2(calibrated_unix_now(), gec);

        uint8_t ws_raw_key[16];
        unsigned char ws_key_b64[32] = {};
        size_t ws_key_len = 0;
        esp_fill_random(ws_raw_key, sizeof(ws_raw_key));
        mbedtls_base64_encode(ws_key_b64, sizeof(ws_key_b64), &ws_key_len, ws_raw_key, sizeof(ws_raw_key));

        int req_len = snprintf(
            req_buf, REQ_BUF_CAP,
            "GET /consumer/speech/synthesize/readaloud/edge/v1"
            "?TrustedClientToken=%s&ConnectionId=%s&Sec-MS-GEC=%s&Sec-MS-GEC-Version=%s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "Connection: Upgrade\r\n"
            "Upgrade: websocket\r\n"
            "Pragma: no-cache\r\n"
            "Cache-Control: no-cache\r\n"
            "Origin: %s\r\n"
            "Sec-WebSocket-Version: 13\r\n"
            "Sec-WebSocket-Key: %s\r\n"
            "User-Agent: %s\r\n"
            "Accept-Language: en-US,en;q=0.9\r\n"
            "Cookie: muid=%s;\r\n\r\n",
            kTrustedClientToken, conn_id, gec, kSecMsGecVersion,
            kEdgeHost, kEdgeOrigin, reinterpret_cast<const char *>(ws_key_b64),
            kEdgeUserAgent, muid);

        if (req_len <= 0 || (size_t)req_len >= REQ_BUF_CAP ||
            !tls_write_all(tls, job, req_buf, (size_t)req_len, deadline_us)) {
            esp_tls_conn_destroy(tls);
            return false;
        }

        /* Read HTTP upgrade headers */
        size_t hdr_used = 0;
        size_t body_off = 0;
        bool got_hdr = false;
        while (hdr_used + 1 < READ_SIZE) {
            ssize_t n = tls_read_some(tls, job, rx_buf + hdr_used, READ_SIZE - 1 - hdr_used, 8 * 1000000LL, deadline_us);
            if (n <= 0) break;
            hdr_used += (size_t)n;
            rx_buf[hdr_used] = '\0';
            for (size_t k = 0; k + 3 < hdr_used; k++) {
                if (!memcmp(rx_buf + k, "\r\n\r\n", 4)) {
                    got_hdr = true;
                    body_off = k + 4;
                    break;
                }
            }
            if (got_hdr) break;
        }

        if (!got_hdr) {
            esp_tls_conn_destroy(tls);
            return false;
        }

        /* Temporarily NUL-terminate headers to inspect status & Date */
        uint8_t saved_byte = rx_buf[body_off - 1];
        rx_buf[body_off - 1] = '\0';
        int http_status = 0;
        if (hdr_used >= 12 && !memcmp(rx_buf, "HTTP/", 5)) {
            http_status = atoi(reinterpret_cast<const char *>(rx_buf) + 9);
        }
        bool clock_updated = update_clock_from_http_headers(reinterpret_cast<const char *>(rx_buf));
        rx_buf[body_off - 1] = saved_byte;
        job->last_status = http_status;

        if (http_status != 101) {
            esp_tls_conn_destroy(tls);
            if ((http_status == 403 || attempt == 0) && clock_updated && attempt == 0) {
                ESP_LOGI(TAG, "Edge TTS HTTP %d: adjusted clock skew from server Date, retrying", http_status);
                continue;
            }
            ESP_LOGW(TAG, "Edge TTS upgrade HTTP %d", http_status);
            return false;
        }

        /* Move any leftover WebSocket bytes after \r\n\r\n to start of rx_buf */
        size_t rx_avail = hdr_used - body_off;
        if (rx_avail > 0) {
            memmove(rx_buf, rx_buf + body_off, rx_avail);
        }

        /* Send speech.config + SSML frames */
        char ts[80];
        format_edge_timestamp(ts, sizeof(ts));
        char cfg_frame[384];
        int cfg_len = snprintf(
            cfg_frame, sizeof(cfg_frame),
            "X-Timestamp:%s\r\n"
            "Content-Type:application/json; charset=utf-8\r\n"
            "Path:speech.config\r\n\r\n"
            "{\"context\":{\"synthesis\":{\"audio\":{\"metadataoptions\":"
            "{\"sentenceBoundaryEnabled\":\"false\",\"wordBoundaryEnabled\":\"false\"},"
            "\"outputFormat\":\"audio-24khz-48kbitrate-mono-mp3\"}}}}\r\n",
            ts);
        if (cfg_len <= 0 || !send_ws_frame(tls, job, 0x1, cfg_frame, (size_t)cfg_len,
                                           reinterpret_cast<uint8_t *>(req_buf), deadline_us)) {
            esp_tls_conn_destroy(tls);
            return false;
        }

        /* Build SSML directly in ws_msg (avoids -Wrestrict and extra copy) */
        char req_id[33];
        random_hex(req_id, 16, false);
        char *ssml_frame = reinterpret_cast<char *>(ws_msg);
        int head_n = snprintf(
            ssml_frame, 512,
            "X-RequestId:%s\r\n"
            "Content-Type:application/ssml+xml\r\n"
            "X-Timestamp:%sZ\r\n"
            "Path:ssml\r\n\r\n"
            "<speak version='1.0' xmlns='http://www.w3.org/2001/10/synthesis' xml:lang='en-US'>"
            "<voice name='%s'>"
            "<prosody pitch='+0Hz' rate='+0%%' volume='+0%%'>",
            req_id, ts, job->voice);
        static const char kSsmlTail[] = "</prosody></voice></speak>";
        const size_t overhead = (size_t)(head_n > 0 ? head_n : 0) + sizeof(kSsmlTail) + 64;
        if (head_n <= 0 || (size_t)head_n >= 512 || overhead >= REQ_BUF_CAP) {
            esp_tls_conn_destroy(tls);
            return false;
        }
        size_t body_n = xml_escape(chunk, chunk_len, ssml_frame + head_n, REQ_BUF_CAP - overhead);
        size_t ssml_len = (size_t)head_n + body_n + (sizeof(kSsmlTail) - 1);
        memcpy(ssml_frame + head_n + body_n, kSsmlTail, sizeof(kSsmlTail));
        if (!send_ws_frame(tls, job, 0x1, ssml_frame, ssml_len,
                           reinterpret_cast<uint8_t *>(req_buf), deadline_us)) {
            esp_tls_conn_destroy(tls);
            return false;
        }

        /* Helper lambda to pull exact bytes from rx_buf / TLS */
        size_t rx_pos = 0;
        auto read_ws_bytes = [&](uint8_t *dst, size_t count) -> bool {
            size_t got = 0;
            while (got < count) {
                if (rx_pos < rx_avail) {
                    size_t take = rx_avail - rx_pos < count - got ? rx_avail - rx_pos : count - got;
                    memcpy(dst + got, rx_buf + rx_pos, take);
                    rx_pos += take;
                    got += take;
                    continue;
                }
                rx_pos = rx_avail = 0;
                ssize_t n = tls_read_some(tls, job, rx_buf, READ_SIZE, 12 * 1000000LL, deadline_us);
                if (n <= 0) return false;
                rx_avail = (size_t)n;
            }
            return true;
        };

        bool turn_ended = false;
        size_t chunk_audio = 0;
        uint8_t msg_op = 0;
        size_t msg_len = 0;

        while (!job->cancel.load(std::memory_order_relaxed)) {
            uint8_t fh[2];
            if (!read_ws_bytes(fh, 2)) break;
            bool fin = (fh[0] & 0x80u) != 0;
            uint8_t op = fh[0] & 0x0Fu;
            bool masked = (fh[1] & 0x80u) != 0;
            uint64_t plen = fh[1] & 0x7Fu;
            if (plen == 126) {
                uint8_t ext[2];
                if (!read_ws_bytes(ext, 2)) break;
                plen = ((uint64_t)ext[0] << 8) | ext[1];
            } else if (plen == 127) {
                uint8_t ext[8];
                if (!read_ws_bytes(ext, 8)) break;
                plen = 0;
                for (int i = 0; i < 8; i++) plen = (plen << 8) | ext[i];
            }
            uint8_t mask_key[4] = {};
            if (masked && !read_ws_bytes(mask_key, 4)) break;

            if (op >= 0x8u) {
                /* Control frame (Close=0x8, Ping=0x9, Pong=0xA) */
                uint8_t ctrl[128];
                if (plen > 125 || !read_ws_bytes(ctrl, (size_t)plen)) break;
                if (masked) {
                    for (size_t i = 0; i < (size_t)plen; i++) ctrl[i] ^= mask_key[i & 3u];
                }
                if (op == 0x8u) break;
                if (op == 0x9u) {
                    send_ws_frame(tls, job, 0xAu, ctrl, (size_t)plen,
                                  reinterpret_cast<uint8_t *>(req_buf), deadline_us);
                }
                continue;
            }

            if (op != 0) {
                msg_op = op;
                msg_len = 0;
            }
            if (msg_len + plen >= WS_MSG_CAP) {
                ESP_LOGW(TAG, "Edge WS frame too large (%llu)", (unsigned long long)(msg_len + plen));
                break;
            }
            if (!read_ws_bytes(ws_msg + msg_len, (size_t)plen)) break;
            if (masked) {
                for (size_t i = 0; i < (size_t)plen; i++) {
                    ws_msg[msg_len + i] ^= mask_key[i & 3u];
                }
            }
            msg_len += (size_t)plen;

            if (!fin) continue;

            if (msg_op == 0x1u) {
                ws_msg[msg_len] = '\0';
                if (strstr(reinterpret_cast<const char *>(ws_msg), "Path:turn.end")) {
                    turn_ended = true;
                    break;
                }
            } else if (msg_op == 0x2u && msg_len >= 2) {
                uint16_t hlen = (uint16_t)(((uint16_t)ws_msg[0] << 8) | ws_msg[1]);
                if ((size_t)2 + hlen <= msg_len) {
                    const uint8_t *audio = ws_msg + 2 + hlen;
                    size_t alen = msg_len - 2 - hlen;
                    if (alen > 0 && memmem(ws_msg + 2, hlen, "Path:audio", 10)) {
                        if (!enqueue_audio(job, audio, alen, deadline_us)) {
                            esp_tls_conn_destroy(tls);
                            return false;
                        }
                        chunk_audio += alen;
                    }
                }
            }
            msg_len = 0;
        }

        esp_tls_conn_destroy(tls);
        return turn_ended && chunk_audio > 0;
    }
    return false;
}

static bool speak_edge_direct(job_t *job, int64_t deadline_us)
{
    size_t pos = 0;
    while (pos < job->clean_len) {
        while (pos < job->clean_len && job->clean[pos] == ' ') pos++;
        if (pos >= job->clean_len) break;
        size_t clen = split_natural_chunk(job->clean + pos, job->clean_len - pos, 1600);
        if (!edge_speak_chunk(job, job->clean + pos, clen, deadline_us)) {
            return false;
        }
        pos += clen;
    }
    if (job->bytes > 0) {
        job->used_provider = "edge_direct";
        return true;
    }
    return false;
}

/* ---- Tier 2: Authenticated Local PC HTTPS Relay (fast connect failover) ---- */

static bool speak_pc_relay(job_t *job, int64_t deadline_us)
{
    if (!job->has_relay || !job->relay_body) return false;
    esp_http_client_config_t config = {};
    config.url = job->url;
    config.method = HTTP_METHOD_POST;
    config.cert_der = reinterpret_cast<const char *>(job->ca);
    config.cert_len = job->ca_length;
    config.timeout_ms = 2200;   /* Fast 2.2s connect timeout when PC is asleep/off/away */
    config.buffer_size = 4096;
    config.buffer_size_tx = 4096;
    config.disable_auto_redirect = true;

    esp_http_client_handle_t client = job->cancel.load() ? nullptr : esp_http_client_init(&config);
    if (!client) return false;

    const size_t body_len = strlen(job->relay_body);
    bool ok = false;
    if (esp_http_client_set_header(client, "Content-Type", "application/json") == ESP_OK &&
        esp_http_client_set_header(client, "X-StickS3-Token", job->token) == ESP_OK &&
        esp_http_client_open(client, (int)body_len) == ESP_OK) {
        esp_http_client_set_timeout_ms(client, 8000);
        size_t written = 0;
        while (written < body_len && !job->cancel.load()) {
            int n = esp_http_client_write(client, job->relay_body + written, (int)(body_len - written));
            if (n <= 0) break;
            written += (size_t)n;
        }
        if (written == body_len && !job->cancel.load()) {
            int64_t declared = esp_http_client_fetch_headers(client);
            int status = esp_http_client_get_status_code(client);
            job->last_status = status;
            if (status == 200 && declared >= 0 && declared <= (int64_t)MAX_AUDIO_BYTES) {
                esp_http_client_set_timeout_ms(client, 500);
                uint8_t *packet = job_rx_buf(job);
                int64_t last_data = esp_timer_get_time();
                while (!job->cancel.load() && esp_timer_get_time() < deadline_us) {
                    int n = esp_http_client_read(client, reinterpret_cast<char *>(packet), READ_SIZE);
                    if (n == -ESP_ERR_HTTP_EAGAIN && esp_timer_get_time() - last_data < IDLE_US) continue;
                    if (n == 0) {
                        ok = job->bytes > 0 && esp_http_client_is_complete_data_received(client);
                        break;
                    }
                    if (n < 0 || !enqueue_audio(job, packet, (size_t)n, deadline_us)) break;
                    last_data = esp_timer_get_time();
                }
            }
        }
    }
    esp_http_client_cleanup(client);
    if (ok) job->used_provider = "pc_relay";
    return ok;
}

/* ---- Tier 3 & 4: Standalone On-Device Google Translate TTS ---- */

static void url_encode(const char *src, size_t len, char *dst, size_t cap)
{
    static const char kHex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (size_t i = 0; i < len && o + 4 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[o++] = (char)c;
        } else {
            dst[o++] = '%';
            dst[o++] = kHex[c >> 4];
            dst[o++] = kHex[c & 0x0Fu];
        }
    }
    dst[o] = '\0';
}

static bool google_fetch_chunk(esp_tls_t *&tls, job_t *job, const char *host, const char *client_id,
                               const char *chunk, size_t chunk_len, int64_t deadline_us)
{
    uint8_t *rx_buf  = job_rx_buf(job);
    char    *esc     = reinterpret_cast<char *>(job_ws_msg(job));
    char    *req_buf = job_req_buf(job);
    url_encode(chunk, chunk_len, esc, 4096);

    for (int attempt = 0; attempt < 2; attempt++) {
        if (!tls) {
            tls = open_nonblocking_tls(host, 6000);
            if (!tls) return false;
        }
        int rlen = snprintf(
            req_buf, REQ_BUF_CAP,
            "GET /translate_tts?ie=UTF-8&client=%s&tl=en&q=%s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "User-Agent: Mozilla/5.0\r\n"
            "Accept: audio/mpeg\r\n"
            "Connection: keep-alive\r\n\r\n",
            client_id, esc, host);
        if (rlen <= 0 || !tls_write_all(tls, job, req_buf, (size_t)rlen, deadline_us)) {
            esp_tls_conn_destroy(tls);
            tls = nullptr;
            continue;
        }

        size_t hdr_used = 0, body_off = 0;
        bool got_hdr = false;
        while (hdr_used + 1 < READ_SIZE) {
            ssize_t n = tls_read_some(tls, job, rx_buf + hdr_used, READ_SIZE - 1 - hdr_used, 8 * 1000000LL, deadline_us);
            if (n <= 0) break;
            hdr_used += (size_t)n;
            rx_buf[hdr_used] = '\0';
            for (size_t k = 0; k + 3 < hdr_used; k++) {
                if (!memcmp(rx_buf + k, "\r\n\r\n", 4)) {
                    got_hdr = true;
                    body_off = k + 4;
                    break;
                }
            }
            if (got_hdr) break;
        }
        if (!got_hdr) {
            esp_tls_conn_destroy(tls);
            tls = nullptr;
            continue;
        }

        uint8_t saved = rx_buf[body_off - 1];
        rx_buf[body_off - 1] = '\0';
        const char *hdr_str = reinterpret_cast<const char *>(rx_buf);
        int status = (hdr_used >= 12 && !memcmp(hdr_str, "HTTP/", 5)) ? atoi(hdr_str + 9) : 0;
        bool is_chunked = strcasestr(hdr_str, "transfer-encoding: chunked") != nullptr;
        bool conn_close = strcasestr(hdr_str, "connection: close") != nullptr;
        long content_len = -1;
        const char *cl_hdr = strcasestr(hdr_str, "content-length:");
        if (cl_hdr) content_len = strtol(cl_hdr + 15, nullptr, 10);
        update_clock_from_http_headers(hdr_str);
        rx_buf[body_off - 1] = saved;
        job->last_status = status;

        if (status != 200) {
            esp_tls_conn_destroy(tls);
            tls = nullptr;
            return false;
        }

        size_t got_body = 0;
        enum { C_SIZE, C_EXT, C_LF, C_DATA, C_CR2, C_LF2, C_DONE } cst = C_SIZE;
        size_t crem = 0;

        auto feed_bytes = [&](const uint8_t *b, size_t blen) -> int {
            /* Returns 1 when complete, 0 when more needed, -1 on error */
            if (is_chunked) {
                size_t idx = 0;
                while (idx < blen) {
                    uint8_t ch = b[idx];
                    switch (cst) {
                    case C_SIZE:
                        if (ch >= '0' && ch <= '9') { crem = (crem << 4) | (ch - '0'); idx++; }
                        else if (ch >= 'a' && ch <= 'f') { crem = (crem << 4) | (ch - 'a' + 10); idx++; }
                        else if (ch >= 'A' && ch <= 'F') { crem = (crem << 4) | (ch - 'A' + 10); idx++; }
                        else if (ch == '\r') { cst = C_LF; idx++; }
                        else { cst = C_EXT; idx++; }
                        break;
                    case C_EXT:
                        if (ch == '\r') cst = C_LF;
                        idx++;
                        break;
                    case C_LF:
                        idx++;
                        cst = (crem == 0) ? C_DONE : C_DATA;
                        break;
                    case C_DATA: {
                        size_t take = blen - idx < crem ? blen - idx : crem;
                        if (!enqueue_audio(job, b + idx, take, deadline_us)) return -1;
                        got_body += take;
                        idx += take;
                        crem -= take;
                        if (crem == 0) cst = C_CR2;
                        break;
                    }
                    case C_CR2: idx++; cst = C_LF2; break;
                    case C_LF2: idx++; crem = 0; cst = C_SIZE; break;
                    case C_DONE: return 1;
                    }
                    if (cst == C_DONE) return 1;
                }
                return 0;
            } else {
                size_t take = blen;
                if (content_len >= 0 && got_body + take > (size_t)content_len) {
                    take = (size_t)content_len - got_body;
                }
                if (take > 0 && !enqueue_audio(job, b, take, deadline_us)) return -1;
                got_body += take;
                if (content_len >= 0 && got_body >= (size_t)content_len) return 1;
                return 0;
            }
        };

        int rc = 0;
        if (hdr_used > body_off) {
            rc = feed_bytes(rx_buf + body_off, hdr_used - body_off);
        }
        while (rc == 0) {
            ssize_t n = tls_read_some(tls, job, rx_buf, READ_SIZE, 8 * 1000000LL, deadline_us);
            if (n == 0) {
                rc = (!is_chunked && content_len < 0 && got_body > 0) ? 1 : -1;
                conn_close = true;
                break;
            }
            if (n < 0) { rc = -1; break; }
            rc = feed_bytes(rx_buf, (size_t)n);
        }

        if (conn_close || rc < 0) {
            esp_tls_conn_destroy(tls);
            tls = nullptr;
        }
        return rc == 1 && got_body > 0;
    }
    return false;
}

static bool speak_google_direct(job_t *job, const char *host, const char *client_id, const char *label, int64_t deadline_us)
{
    esp_tls_t *tls = nullptr;
    size_t pos = 0;
    bool ok = true;
    while (pos < job->clean_len) {
        while (pos < job->clean_len && job->clean[pos] == ' ') pos++;
        if (pos >= job->clean_len) break;
        size_t clen = split_natural_chunk(job->clean + pos, job->clean_len - pos, 180);
        if (!google_fetch_chunk(tls, job, host, client_id, job->clean + pos, clen, deadline_us)) {
            ok = false;
            break;
        }
        pos += clen;
    }
    if (tls) esp_tls_conn_destroy(tls);
    if (ok && job->bytes > 0) {
        job->used_provider = label;
        return true;
    }
    return false;
}

/* ---- Worker orchestration & multi-tier failover ---- */

static void execute_job(job_t *job)
{
    const int64_t deadline_us = esp_timer_get_time() + TOTAL_US;
    bool ok = false;

    if (!job->cancel.load()) {
        switch (job->mode) {
        case MODE_EDGE:
            ok = speak_edge_direct(job, deadline_us);
            break;
        case MODE_RELAY:
            ok = speak_pc_relay(job, deadline_us);
            break;
        case MODE_GOOGLE:
            ok = speak_google_direct(job, "translate.googleapis.com", "gtx", "google_gtx", deadline_us);
            if (!ok && job->bytes == 0 && !job->cancel.load()) {
                ok = speak_google_direct(job, "translate.google.com", "tw-ob", "google_web", deadline_us);
            }
            break;
        case MODE_AUTO:
        default:
            /* Tier 1: On-device Edge Neural voice (no PC needed) */
            ok = speak_edge_direct(job, deadline_us);
            /* Tier 2: Authenticated PC relay if configured & Tier 1 emitted no bytes */
            if (!ok && job->bytes == 0 && !job->cancel.load() && job->has_relay) {
                ESP_LOGW(TAG, "Tier 1 (edge_direct) unavailable; trying Tier 2 (pc_relay)");
                ok = speak_pc_relay(job, deadline_us);
            }
            /* Tier 3: On-device Google Cloud Translate TTS (googleapis.com) */
            if (!ok && job->bytes == 0 && !job->cancel.load()) {
                ESP_LOGW(TAG, "Trying Tier 3 (google_gtx standalone)");
                ok = speak_google_direct(job, "translate.googleapis.com", "gtx", "google_gtx", deadline_us);
            }
            /* Tier 4: On-device Google Translate Web TTS (translate.google.com) */
            if (!ok && job->bytes == 0 && !job->cancel.load()) {
                ESP_LOGW(TAG, "Trying Tier 4 (google_web standalone)");
                ok = speak_google_direct(job, "translate.google.com", "tw-ob", "google_web", deadline_us);
            }
            break;
        }
    }

    job->error.store(!ok, std::memory_order_relaxed);
    s_last_http.store(job->last_status, std::memory_order_relaxed);
    s_last_bytes.store((unsigned)job->bytes, std::memory_order_relaxed);
    s_last_provider.store(job->used_provider, std::memory_order_relaxed);

    bool cancelled = job->cancel.load(std::memory_order_relaxed);
    if (cancelled) ++s_interrupted;
    else if (ok) ++s_completed;
    else ++s_failures;

    ESP_LOGI(TAG, "speech [%s]: status %d, %u MP3 bytes, %s",
             job->used_provider, job->last_status, (unsigned)job->bytes,
             cancelled ? "cancelled" : ok ? "complete" : "incomplete; captions remain");
    job->done.store(true, std::memory_order_release);
}

static void request_worker(void *arg)
{
    job_t *job = nullptr;
    auto queue = static_cast<QueueHandle_t>(arg);
    for (;;) {
        if (xQueueReceive(queue, &job, portMAX_DELAY) == pdTRUE && job) {
            execute_job(job);
            release_job(job);
        }
    }
}

static bool ensure_worker_ready(void)
{
    if (s_requests) return true;
    QueueHandle_t queue = xQueueCreate(1, sizeof(job_t *));
    if (!queue) return false;
#if CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY
    BaseType_t started = xTaskCreateWithCaps(request_worker, "reply_speech", 24576, queue, 4, nullptr,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    BaseType_t started = xTaskCreate(request_worker, "reply_speech", 16384, queue, 4, nullptr);
#endif
    if (started != pdPASS) {
        vQueueDelete(queue);
        return false;
    }
    s_requests = queue;
    return true;
}

static void cancel_locked(void)
{
    job_t *job = s_current.exchange(nullptr, std::memory_order_acq_rel);
    if (!job) return;
    job->cancel.store(true, std::memory_order_relaxed);
    if (s_requests) {
        job_t *queued = nullptr;
        if (xQueueReceive(s_requests, &queued, 0) == pdTRUE && queued) {
            ++s_interrupted;
            release_job(queued);
        }
    }
    release_job(job);
}

extern "C" void muse_reply_tts_cancel(void)
{
    api_lock();
    cancel_locked();
    api_unlock();
}

static bool start_request(const char *text, bool probe)
{
    api_lock();
    if (probe && s_current.load()) {
        api_unlock();
        return false;
    }
    cancel_locked();
    if (!text || !*text) {
        api_unlock();
        return false;
    }

    job_t *job = create_job();
    if (!job) {
        api_unlock();
        return false;
    }
    if (!load_settings(job) || !ensure_worker_ready()) {
        release_job(job);
        api_unlock();
        return false;
    }

    job->clean_len = clean_speech_text(text, job->clean, sizeof(job->clean));
    if (job->clean_len == 0) {
        release_job(job);
        api_unlock();
        return false;
    }

    if (job->has_relay) {
        cJSON *body = cJSON_CreateObject();
        if (body &&
            cJSON_AddStringToObject(body, "text", job->clean) &&
            cJSON_AddStringToObject(body, "voice", job->voice)) {
            job->relay_body = cJSON_PrintUnformatted(body);
        }
        cJSON_Delete(body);
    }

    const size_t alloc_bytes = RING_SIZE + 1 + READ_SIZE + WS_MSG_CAP + REQ_BUF_CAP + 4 * GUARD_PAD;
    job->storage = static_cast<uint8_t *>(heap_caps_malloc(alloc_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!job->storage) {
        release_job(job);
        api_unlock();
        return false;
    }
    job->ring = xStreamBufferCreateStatic(RING_SIZE + 1, 1, job->storage, &job->ring_control);
    if (!job->ring) {
        release_job(job);
        api_unlock();
        return false;
    }

    job->probe = probe;
    job->references.fetch_add(1, std::memory_order_relaxed);
    if (xQueueSend(s_requests, &job, 0) != pdTRUE) {
        release_job(job);
        release_job(job);
        api_unlock();
        return false;
    }
    s_current.store(job, std::memory_order_release);
    ESP_LOGI(TAG, "starting speech (%s, voice=%s, %u chars)",
             mode_name(job->mode), job->voice, (unsigned)job->clean_len);
    api_unlock();
    return true;
}

extern "C" bool muse_reply_tts_start(const char *text)
{
    return muse_settings_speaker_on() && muse_settings_volume() > 0 && start_request(text, false);
}

extern "C" size_t muse_reply_tts_read(void *out, size_t bytes)
{
    api_lock();
    job_t *job = s_current.load(std::memory_order_acquire);
    size_t got = (job && !job->cancel.load(std::memory_order_relaxed))
                     ? xStreamBufferReceive(job->ring, out, bytes, 0)
                     : 0;
    api_unlock();
    return got;
}

extern "C" bool muse_reply_tts_finished(void)
{
    api_lock();
    job_t *job = s_current.load(std::memory_order_acquire);
    bool fin = job && job->done.load(std::memory_order_acquire) && xStreamBufferBytesAvailable(job->ring) == 0;
    api_unlock();
    return fin;
}

extern "C" bool muse_reply_tts_failed(void)
{
    api_lock();
    job_t *job = s_current.load(std::memory_order_acquire);
    bool err = job && job->error.load(std::memory_order_relaxed);
    api_unlock();
    return err;
}

static muse_tts_state_t provider_state()
{
    api_lock();
    job_t *job = s_current.load();
    muse_tts_state_t state = MUSE_TTS_IDLE;
    if (job && !job->probe) {
        state = MUSE_TTS_RUNNING;
        if (job->done.load(std::memory_order_acquire)) {
            state = job->error.load() ? MUSE_TTS_FAILED : MUSE_TTS_DONE;
        }
    }
    api_unlock();
    return state;
}

extern "C" void muse_reply_tts_register(void)
{
    static const muse_tts_provider_t provider = {
        .start = muse_reply_tts_start,
        .read = [](uint8_t *buf, size_t len) { return muse_reply_tts_read(buf, len); },
        .state = provider_state,
        .cancel = muse_reply_tts_cancel,
    };
    muse_tts_set_provider(&provider);
}

/* ---- Wired USB console commands (tts.status, tts.mode=, tts.probe, etc.) ---- */

extern "C" bool muse_reply_tts_command(const char *line)
{
    if (strncmp(line, "tts.", 4) != 0) return false;

    if (!strcmp(line, "tts.status")) {
        job_t *settings = create_job();
        if (!settings) {
            printf("@tts.error memory\n");
            return true;
        }
        bool ready = load_settings(settings);
        printf("@tts.status {\"ready\":%s,\"provider\":\"On-device Edge Neural + PC Relay + Google fallback\","
               "\"last_provider\":\"%s\",\"mode\":\"%s\",\"relay_configured\":%s,\"voice\":\"%s\","
               "\"active\":%s,\"ai_voice\":true,\"completed\":%u,\"cancelled\":%u,\"failed\":%u,"
               "\"last_http\":%d,\"last_bytes\":%u}\n",
               ready ? "true" : "false",
               s_last_provider.load(),
               mode_name(settings->mode),
               settings->has_relay ? "true" : "false",
               settings->voice,
               s_current.load() ? "true" : "false",
               s_completed.load(), s_interrupted.load(), s_failures.load(),
               s_last_http.load(), s_last_bytes.load());
        release_job(settings);
        return true;
    }

    if (!strcmp(line, "tts.probe") || !strncmp(line, "tts.probe=", 10)) {
        if (s_current.load()) {
            printf("@tts.probe {\"ok\":false,\"error\":\"busy\"}\n");
            return true;
        }
        const char *phrase = (line[9] == '=' && line[10]) ? (line + 10) : "Your Muse voice check is complete.";
        int64_t t0 = esp_timer_get_time();
        if (!start_request(phrase, true)) {
            printf("@tts.probe {\"ok\":false,\"error\":\"not_ready\"}\n");
            return true;
        }
        uint8_t sink[512];
        uint8_t head[4] = {};
        size_t head_got = 0;
        size_t total = 0;
        // A live reply can take over at any time. Keep the test from draining
        // or cancelling that reply, even if it starts between two reads.
        bool ok = false;
        const char *provider = "none";
        int status = 0;
        for (;;) {
            api_lock();
            job_t *job = s_current.load();
            if (!job || !job->probe) {
                api_unlock();
                break;
            }
            const bool done = job->done.load(std::memory_order_acquire);
            size_t n = xStreamBufferReceive(job->ring, sink, sizeof(sink), 0);
            if ((done && !n) || esp_timer_get_time() - t0 >= 20 * 1000000LL) {
                if (done) {
                    status = job->last_status;
                    provider = job->used_provider;
                    ok = !job->error.load() && !n && total > 256;
                }
                cancel_locked();
                api_unlock();
                break;
            }
            api_unlock();
            if (n > 0) {
                for (size_t k = 0; k < n && head_got < 4; k++) {
                    head[head_got++] = sink[k];
                }
                total += n;
            } else {
                vTaskDelay(pdMS_TO_TICKS(15));
            }
        }
        unsigned ms = (unsigned)((esp_timer_get_time() - t0) / 1000LL);
        printf("@tts.probe {\"ok\":%s,\"provider\":\"%s\",\"status\":%d,\"bytes\":%u,\"ms\":%u,"
               "\"head\":\"%02x%02x%02x%02x\"}\n",
               ok ? "true" : "false",
               provider,
               status,
               (unsigned)total, ms,
               head[0], head[1], head[2], head[3]);
        return true;
    }

    const char *name = nullptr, *value = nullptr;
    bool cert = !strncmp(line, "tts.cert=", 9);
    bool is_enabled = false;
    tts_mode_t parsed_mode = MODE_AUTO;

    if (!strncmp(line, "tts.relay=", 10) && !strncmp(line + 10, "https://", 8) && strlen(line + 10) < 192) {
        name = "url"; value = line + 10;
    } else if (!strncmp(line, "tts.token=", 10) && strlen(line + 10) >= 32 && strlen(line + 10) <= 64) {
        name = "token"; value = line + 10;
    } else if (!strncmp(line, "tts.voice=", 10) && voice_allowed(line + 10)) {
        name = "voice"; value = line + 10;
    } else if (!strncmp(line, "tts.mode=", 9) && parse_mode(line + 9, &parsed_mode)) {
        name = "mode"; value = mode_name(parsed_mode);
    } else if (cert) {
        name = "ca"; value = line + 9;
    } else if (!strcmp(line, "tts.enabled=0") || !strcmp(line, "tts.enabled=1")) {
        name = "enabled"; value = line + 12;
        is_enabled = true;
    } else {
        printf("@tts.error invalid setting\n");
        return true;
    }

    unsigned char *decoded = nullptr;
    size_t decoded_length = 0;
    if (cert) {
        decoded = static_cast<unsigned char *>(heap_caps_malloc(1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!decoded) decoded = static_cast<unsigned char *>(malloc(1024));
        if (!decoded ||
            mbedtls_base64_decode(decoded, 1024, &decoded_length,
                                  reinterpret_cast<const unsigned char *>(value), strlen(value)) ||
            !decoded_length) {
            free(decoded);
            printf("@tts.cert error invalid\n");
            return true;
        }
    }

    nvs_handle_t handle;
    esp_err_t error = nvs_open("reply_tts", NVS_READWRITE, &handle);
    if (error == ESP_OK) {
        if (cert) error = nvs_set_blob(handle, name, decoded, decoded_length);
        else if (is_enabled) error = nvs_set_u8(handle, name, (uint8_t)(*value - '0'));
        else error = nvs_set_str(handle, name, value);
        if (error == ESP_OK) error = nvs_commit(handle);
        nvs_close(handle);
    }
    free(decoded);
    printf("@tts.%s %s\n", cert ? "cert" : name, error == ESP_OK ? "saved" : "error storage");
    return true;
}
