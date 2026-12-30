/* Fuzion/BAM framing for a bonded Sleep Number remote.
 * Interoperability reference: giladfr/SleepNumberRemote, MIT (see NOTICE).
 * No bed identity, keys or settings are compiled into the firmware. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static uint32_t fz_crc(const uint8_t *p, size_t n) {
    uint32_t v = UINT32_MAX;
    for (size_t i = 0; i < n; i++) {
        v ^= p[i];
        for (int b = 0; b < 8; b++) v = (v >> 1) ^ (v & 1 ? 0xedb88320u : 0);
    }
    return ~v;
}

static uint32_t fz_u32(const uint8_t *p) {
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; ++i) v |= ((uint32_t)p[i]) << (8 * i);
    return v;
}

static void fz_put(uint8_t *p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static bool fz_valid(int v) { return v >= 5 && v <= 100 && v % 5 == 0; }

/* Only the two requested operations are encodable. */
static size_t fz_request(uint8_t *p, size_t cap, int side, bool write, int value) {
    if (side < 0 || side > 1 || (write && !fz_valid(value)) || cap < 15) return 0;
    const char *name = side ? "right" : "left";
    int n = write ? snprintf((char *)p + 10, cap - 10, "PSNS %s %d", name, value)
                  : snprintf((char *)p + 10, cap - 10, "SNCG %s", name);
    if (n <= 0 || (size_t)n + 14 > cap) return 0;
    memcpy(p, "fUzIoN", 6);
    fz_put(p + 6, n + 14);
    fz_put(p + 10 + n, fz_crc(p, 10 + n));
    return n + 14;
}

/* Return payload only after a complete, valid, positive response. */
static char *fz_reply(uint8_t *p, size_t n) {
    if (n < 19 || memcmp(p, "fUzIoN", 6) || fz_u32(p + 6) != n ||
        fz_crc(p, n - 4) != fz_u32(p + n - 4) || memcmp(p + 10, "PASS:", 5)) return NULL;
    size_t end = n - 4;
    while (end > 15 && p[end - 1] == 0) end--;
    for (size_t i = 15; i < end; ++i) {
        uint8_t c = p[i];
        if ((c < 32 || c > 126) && c != '\t' && c != '\r' && c != '\n') return NULL;
    }
    p[end] = 0;
    char *q = (char *)p + 15;
    q += strspn(q, " \t\r\n");
    if (!strncmp(q, "ACK", 3) && (q[3] == 0 || q[3] == ' ' || q[3] == '\t' || q[3] == '\r' || q[3] == '\n')) {
        q += 3;
    }
    return q + strspn(q, " \t\r\n");
}

/* 0 = idle, 1 = moving, -1 = malformed. Only the third field is a setpoint. */
static int fz_read_level(const char *p, int *value) {
    if (!p || !value) return -1;
    p += strspn(p, " \t\r\n");

    /* Token 0: moving state ("0"/"false"/"idle" vs "1"/"true"). */
    size_t tlen = strcspn(p, " \t\r\n");
    if (!tlen || tlen > 8) return -1;
    int moving = -1;
    if ((tlen == 1 && p[0] == '0') ||
        (tlen == 5 && (!strncmp(p, "false", 5) || !strncmp(p, "FALSE", 5))) ||
        (tlen == 4 && (!strncmp(p, "idle", 4) || !strncmp(p, "IDLE", 4)))) {
        moving = 0;
    } else if ((tlen == 1 && p[0] == '1') ||
               (tlen == 4 && (!strncmp(p, "true", 4) || !strncmp(p, "TRUE", 4)))) {
        moving = 1;
    } else {
        return -1;
    }
    p += tlen;
    size_t ws = strspn(p, " \t");
    if (!ws) return -1;
    p += ws;

    /* Token 1: ambient sensor pressure (may be negative or decimal). */
    tlen = strcspn(p, " \t\r\n");
    if (!tlen || tlen > 12) return -1;
    size_t i = 0;
    if (p[i] == '-') i++;
    size_t int_digits = 0;
    while (i < tlen && p[i] >= '0' && p[i] <= '9') { i++; int_digits++; }
    if (!int_digits || int_digits > 6) return -1;
    if (i < tlen) {
        if (p[i] != '.') return -1;
        i++;
        size_t frac_digits = 0;
        while (i < tlen && p[i] >= '0' && p[i] <= '9') { i++; frac_digits++; }
        if (!frac_digits || i != tlen) return -1;
    }
    p += tlen;
    ws = strspn(p, " \t");
    if (!ws) return -1;
    p += ws;

    /* Token 2: setpoint (strictly 1..3 ASCII digits, multiple of 5 in 5..100). */
    size_t digits = strspn(p, "0123456789");
    if (!digits || digits > 3) return -1;
    if (p[digits] != 0 && p[digits] != ' ' && p[digits] != '\t' && p[digits] != '\r' && p[digits] != '\n') {
        return -1;
    }
    long setpoint = strtol(p, NULL, 10);
    p += digits;
    if (p[strspn(p, " \t\r\n")] != 0) return -1;
    if (moving) return 1;
    if (!fz_valid((int)setpoint)) return -1;
    *value = (int)setpoint;
    return 0;
}

static const char *fz_check_edit(int side, int value, bool fresh, bool cooling,
                                  const int before[2], const int now[2]) {
    if (side < 0 || side > 1 || !fz_valid(value)) return "invalid";
    if (cooling) return "busy";
    if (!fresh || before[0] != now[0] || before[1] != now[1] || value == now[side]) return "stale";
    return NULL;
}
