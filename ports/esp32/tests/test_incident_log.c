#include <assert.h>
#include "../incident_log.h"

int main(void) {
    incident_log_t log;
    memset(&log, 0xff, sizeof(log));
    incident_begin(&log, false, 1, 0);
    assert(log.count == 1 && incident_valid(&log));
    incident_append(&log, 123, INCIDENT_WIFI_LOST, 201);
    assert(restart_source(RESTART_COOKIE | RESTART_TIMEOUT, 1) == RESTART_TIMEOUT);
    assert(restart_source(RESTART_COOKIE | RESTART_TIMEOUT, 0) == 0);
    assert(restart_source(0xdeadbeef, 1) == 0);
    assert(restart_source(RESTART_COOKIE | 255, 1) == 0);
    incident_begin(&log, false, 3, RESTART_TIMEOUT);
    char out[512];
    const char *id = "0123456789abcdef";
    assert(incident_format(out, sizeof(out), id, 87, &log) > 0);
    assert(strstr(out, "[[0,1,1],[123,2,201],[0,1,3]]}"));
    for (unsigned i = 0; i < 17; i++) {
        incident_append(&log, i, INCIDENT_MQTT_LOST, 0);
    }
    assert(incident_format(out, sizeof(out), id, 100, &log) > 0);
    assert(strstr(out, "[[5,4,0]") && strstr(out, "[16,4,0]]}"));
    assert(strstr(out, "\"reset_reasons\":[3,1],\"restart_sources\":[4,0],\"events\":"));
    incident_log_t bad = log;
    bad.reasons[0] ^= 1;
    assert(!incident_valid(&bad));
    bad.reason_count = UINT8_MAX;
    assert(!incident_valid(&bad));
    for (unsigned i = 0; i < 4; i++) {
        incident_begin(&log, false, UINT16_MAX, UINT8_MAX);
    }
    for (unsigned i = 0; i < INCIDENT_CAPACITY; i++) {
        incident_append(&log, UINT32_MAX, INCIDENT_OTA_RESET, UINT16_MAX);
    }
    incident_log_t stress = log;
    assert(sizeof(stress) == 120);
    for (unsigned j = 0; j < 1000000; j++) {
        incident_append(&stress, j, INCIDENT_WIFI_LOST, 201);
        assert(incident_valid(&stress) && stress.count == INCIDENT_CAPACITY);
    }
    for (unsigned i = 0; i < INCIDENT_CAPACITY; i++) {
        assert(stress.entries[(stress.next + i) % INCIDENT_CAPACITY].uptime
            == 1000000 - INCIDENT_CAPACITY + i);
    }
    int n = incident_format(out, sizeof(out), id, UINT32_MAX, &log);
    assert(n == 434 && n == (int)strlen(out));
    assert(incident_format(out, n, id, UINT32_MAX, &log) == -1);
    assert(incident_format(out, 1, id, 0, &log) == -1);
    assert(incident_format(out, n + 1, id, UINT32_MAX, &log) == n);
    assert(stress.reason_count == 4 && stress.reasons[3] == UINT16_MAX);
    log.entries[0].uptime ^= 1;
    assert(!incident_valid(&log));
    incident_begin(&log, false, 5, 0);
    assert(log.count == 1);
    log.next = 65535;
    assert(!incident_valid(&log));
    incident_begin(&log, false, 4, 0);
    incident_begin(&log, true, 1, 0);
    assert(log.reason_count == 1 && log.reasons[0] == 1);
    assert(log.count == 1 && log.entries[0].detail == 1);
}
