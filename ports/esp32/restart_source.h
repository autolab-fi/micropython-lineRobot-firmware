#ifndef ONDROID_RESTART_SOURCE_H
#define ONDROID_RESTART_SOURCE_H
#include <stdint.h>

// Stable IDs, aligned with reset_reasons in the MQTT diagnostic report.
typedef enum {
    RESTART_UNATTRIBUTED = 0, RESTART_SETTINGS, RESTART_STREAM, RESTART_QUEUE,
    RESTART_TIMEOUT, RESTART_MP_HEAP, RESTART_UART, RESTART_BOOTLOADER,
    RESTART_MACHINE, RESTART_WIFI_ROLLBACK, RESTART_OTA_ROLLBACK,
    RESTART_COMMAND, RESTART_OTA, RESTART_OFFLINE
} restart_source_t;

#define RESTART_COOKIE 0x7b354100u
static inline uint8_t restart_source(uint32_t cookie, int software_reset) {
    unsigned code = cookie ^ RESTART_COOKIE;
    return software_reset && code <= RESTART_OFFLINE ? (uint8_t)code : 0;
}

void ondroid_restart(restart_source_t source) __attribute__((noreturn));
#endif
