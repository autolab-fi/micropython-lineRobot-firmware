#ifndef ONDROID_INCIDENT_LOG_H
#define ONDROID_INCIDENT_LOG_H

#include "restart_source.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// Never put payloads, WiFi settings or client identifiers in retained memory.
#define INCIDENT_MAGIC 0x494e4303u
#define RESET_HISTORY_SIZE 4
#define INCIDENT_CAPACITY 12
typedef enum {
    INCIDENT_BOOT = 1, INCIDENT_WIFI_LOST, INCIDENT_IP_READY,
    INCIDENT_MQTT_LOST, INCIDENT_MQTT_READY, INCIDENT_WIFI_RESTART,
    INCIDENT_MQTT_RESTART, INCIDENT_OFFLINE_RESET, INCIDENT_COMMAND_RESET,
    INCIDENT_WIFI_ROLLBACK, INCIDENT_OTA_ROLLBACK, INCIDENT_OTA_RESET,
} incident_type_t;

typedef struct {
    uint32_t uptime;
    uint16_t detail;
    uint8_t event;
    uint8_t check;
} incident_t;

typedef struct {
    uint32_t magic;
    uint16_t next;
    uint16_t count;
    uint16_t reasons[RESET_HISTORY_SIZE]; // newest boot first
    uint8_t sources[RESET_HISTORY_SIZE];
    uint8_t reason_count;
    uint8_t reason_check;
    incident_t entries[INCIDENT_CAPACITY];
} incident_log_t;

static inline uint8_t incident_check(incident_t item) {
    uint32_t v = item.uptime ^ item.detail;
    return (uint8_t)(v ^ (v >> 8) ^ (v >> 16) ^ (v >> 24) ^ item.event ^ 0xa5);
}

static inline uint8_t reset_history_check(const incident_log_t *log) {
    uint8_t check = log->reason_count ^ 0x5a;
    for (unsigned i = 0; i < log->reason_count; i++) {
        check = (uint8_t)((check << 1) | (check >> 7));
        check ^= log->sources[i];
        check ^= (uint8_t)(log->reasons[i] ^ (log->reasons[i] >> 8));
    }
    return check;
}

static inline bool incident_valid(const incident_log_t *log) {
    if (log->magic != INCIDENT_MAGIC || log->next >= INCIDENT_CAPACITY ||
        log->count > INCIDENT_CAPACITY ||
        !log->reason_count || log->reason_count > RESET_HISTORY_SIZE ||
        log->reason_check != reset_history_check(log) ||
        (log->count < INCIDENT_CAPACITY && log->next != log->count)) {
        return false;
    }
    for (unsigned i = 0; i < log->count; i++) {
        incident_t item = log->entries[i];
        if (!item.event || item.event > INCIDENT_OTA_RESET || item.check != incident_check(item)) {
            return false;
        }
    }
    return true;
}

static inline void incident_append(incident_log_t *log, uint32_t uptime, incident_type_t event, uint16_t detail) {
    incident_t item = {uptime, detail, (uint8_t)event, 0};
    item.check = incident_check(item);
    log->entries[log->next] = item;
    log->next = (log->next + 1) % INCIDENT_CAPACITY;
    if (log->count < INCIDENT_CAPACITY) {
        log->count++;
    }
}

static inline void incident_begin(incident_log_t *log, bool cold, uint16_t reason, uint8_t source) {
    if (cold || !incident_valid(log)) {
        memset(log, 0, sizeof(*log));
        log->magic = INCIDENT_MAGIC;
    }
    if (log->reason_count < RESET_HISTORY_SIZE) {
        log->reason_count++;
    }
    for (unsigned i = log->reason_count - 1; i > 0; i--) {
        log->sources[i] = log->sources[i - 1];
        log->reasons[i] = log->reasons[i - 1];
    }
    log->sources[0] = source;
    log->reasons[0] = reason;
    log->reason_check = reset_history_check(log);
    incident_append(log, 0, INCIDENT_BOOT, reason);
}

// The boot identifier is generated internally as 16 hex digits.
static inline int incident_format(char *buf, size_t cap, const char *boot, uint32_t uptime, const incident_log_t *log) {
    if (!incident_valid(log)) {
        return -1;
    }
    int n = snprintf(buf, cap, "{\"type\":\"incident-log\",\"v\":1,\"boot_id\":\"%.16s\",\"uptime_ms\":%lu,\"reset_reasons\":[",
        boot, (unsigned long)uptime);
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    for (unsigned i = 0; i < log->reason_count; i++) {
        int written = snprintf(buf + n, cap - n, "%s%u", i ? "," : "", (unsigned)log->reasons[i]);
        if (written < 0 || (size_t)written >= cap - n) {
            return -1;
        }
        n += written;
    }
    for (unsigned i = 0; i < log->reason_count; i++) {
        int written = snprintf(buf + n, cap - n, "%s%u", i ? "," : "],\"restart_sources\":[",
            (unsigned)log->sources[i]);
        if (written < 0 || (size_t)written >= cap - n) {
            return -1;
        }
        n += written;
    }
    static const char events[] = "],\"events\":[";
    if (cap - n < sizeof(events)) {
        return -1;
    }
    memcpy(buf + n, events, sizeof(events));
    n += sizeof(events) - 1;
    for (unsigned i = 0; i < log->count; i++) {
        incident_t e = log->entries[(log->next + INCIDENT_CAPACITY - log->count + i) % INCIDENT_CAPACITY];
        int written = snprintf(buf + n, cap - n, "%s[%lu,%u,%u]", i ? "," : "",
            (unsigned long)e.uptime, (unsigned)e.event, (unsigned)e.detail);
        if (written < 0 || (size_t)written >= cap - n) {
            return -1;
        }
        n += written;
    }
    if (cap - n < 3) {
        return -1;
    }
    memcpy(buf + n, "]}", 3);
    return n + 2;
}

#endif
