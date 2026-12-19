#include "restart_source.h"
#include "mqtt_handler.h"
#include "settings_manager.h"
#include "wifi_switch.h"
#include "micropython_task.h"
#include "coefficient_validation.h"
#include "uart_handler.h"
#include "status_led.h"
#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "esp_task_wdt.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_attr.h"
#include "esp_system.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_crt_bundle.h"
#include "mqtt_client.h"
#include "lwip/netdb.h"
#include "lwip/inet.h"
#include "driver/uart.h"
#include "modmachine.h"
#include "cJSON.h"
#include "genhdr/mpversion.h"

#ifndef MICROPY_HW_HAMK_OTA
#define MICROPY_HW_HAMK_OTA (0)
#endif

#if MICROPY_HW_HAMK_OTA
#define FIRMWARE_VARIANT "HAMK_OTA"
#else
#define FIRMWARE_VARIANT "generic"
#endif

#if MICROPY_PY_BLUETOOTH
#define FIRMWARE_BLUETOOTH_JSON "true"
#else
#define FIRMWARE_BLUETOOTH_JSON "false"
#endif

#include "incident_log.h"

static RTC_NOINIT_ATTR incident_log_t history;
static RTC_NOINIT_ATTR volatile uint32_t restart_cookie;

void ondroid_restart(restart_source_t source) {
    restart_cookie = RESTART_COOKIE | (uint32_t)source;
    esp_restart();
}
static portMUX_TYPE history_lock = portMUX_INITIALIZER_UNLOCKED;
static bool history_ready = false;

static void remember(incident_type_t kind, uint16_t detail) {
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000ULL);
    portENTER_CRITICAL(&history_lock);
    if (history_ready) {
        incident_append(&history, now, kind, detail);
    }
    portEXIT_CRITICAL(&history_lock);
}

// A boot epoch fences delayed commands; RTC memory carries a Stop receipt across
// software reset only. MQTT reconnects preserve the epoch and cannot fake reboot.
static char control_boot_id[17];
static RTC_NOINIT_ATTR char control_stop_receipt[65];
static RTC_NOINIT_ATTR uint32_t control_receipt_magic;
static void control_boot_init(void) {
    snprintf(control_boot_id, sizeof(control_boot_id), "%08lx%08lx",
        (unsigned long)esp_random(), (unsigned long)esp_random());
    if (esp_reset_reason() != ESP_RST_SW || control_receipt_magic != 0x53544f50) {
        control_stop_receipt[0] = 0;
    }
    control_stop_receipt[64] = 0;
    control_receipt_magic = 0;
}

// Recovery configuration
#define WIFI_RECONNECT_BACKOFF_STEPS           5
#define WIFI_RECONNECT_BACKOFF_MAX_MS          30000
#define WIFI_IP_RECOVERY_TIMEOUT_MS            (5 * 60 * 1000)
#define MQTT_RECOVERY_TIMEOUT_MS               (3 * 60 * 1000)
#define OFFLINE_RESTART_TIMEOUT_MS             (15 * 60 * 1000)
#define RECOVERY_GUARD_COOLDOWN_MS             5000
#define RECOVERY_STATUS_LOG_INTERVAL_MS         5000
#define MQTT_STABLE_CONNECTED_MS                30000
#define ENABLE_OFFLINE_FALLBACK_RESTART        1
#define WIFI_INITIAL_CONNECT_WAIT_MS            15000
#define OTA_HEALTH_TIMEOUT_MS                   (3 * 60 * 1000)

// WiFi event bits
#define WIFI_CONNECTED_BIT BIT0

#define OTA_BUFFER_SIZE 4096
#define OTA_MAX_RETRIES 3
#define OTA_RETRY_DELAY 5000  // 5 seconds

// Topic buffers
#define MAX_STR_LEN 64
static char MQTT_SYSTEM_INPUT_TOPIC[MAX_STR_LEN*2];
static char MQTT_SYSTEM_OUTPUT_TOPIC[MAX_STR_LEN*2];
static char MQTT_PYTHON_OUTPUT_TOPIC[MAX_STR_LEN*2];

// WiFi and MQTT variables
static EventGroupHandle_t s_wifi_event_group;
static esp_mqtt_client_handle_t mqtt_client = NULL;
static const char *TAG = "mqtt_handler";

static const uint32_t WIFI_RECONNECT_BACKOFF_MS[WIFI_RECONNECT_BACKOFF_STEPS] = {1000, 2000, 5000, 10000, WIFI_RECONNECT_BACKOFF_MAX_MS};

typedef struct {
    bool wifi_connected;
    bool mqtt_connected;
    bool recovery_guard;
    bool recovery_state_initialized;
    TickType_t boot_tick;
    TickType_t last_wifi_disconnect_tick;
    TickType_t last_ip_tick;
    TickType_t last_mqtt_disconnect_tick;
    TickType_t next_wifi_reconnect_tick;
    TickType_t last_recovery_action_tick;
    TickType_t last_status_log_tick;
    uint32_t wifi_reconnect_attempt;
    int32_t last_disconnect_reason;
    uint64_t outage_start_ms;
    uint64_t got_ip_ms;
    uint64_t mqtt_connected_since_ms;
    uint8_t recovery_level;
} connection_recovery_state_t;

static connection_recovery_state_t s_recovery = {0};

static char s_broker_uri[MAX_STR_LEN] = {0};
static char s_mqtt_username[MAX_STR_LEN] = {0};
static char s_mqtt_password[MAX_STR_LEN] = {0};
static char s_client_id[MAX_STR_LEN] = {0};

static uint32_t elapsed_ms_since(TickType_t from_tick) {
    return (uint32_t)(pdTICKS_TO_MS(xTaskGetTickCount() - from_tick));
}

static uint64_t monotonic_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

static void recovery_note_degradation(uint8_t level)
{
    uint64_t now_ms = monotonic_ms();
    if (s_recovery.outage_start_ms == 0) {
        s_recovery.outage_start_ms = now_ms;
    }
    if (level > s_recovery.recovery_level) {
        s_recovery.recovery_level = level;
    }
}

static void recovery_reset_if_stable(void)
{
    if (s_recovery.outage_start_ms == 0 || !s_recovery.wifi_connected || !s_recovery.mqtt_connected) {
        return;
    }
    if (s_recovery.got_ip_ms == 0 || s_recovery.mqtt_connected_since_ms == 0) {
        return;
    }

    uint64_t stable_from_ms = s_recovery.got_ip_ms;
    if (s_recovery.mqtt_connected_since_ms > stable_from_ms) {
        stable_from_ms = s_recovery.mqtt_connected_since_ms;
    }

    uint64_t now_ms = monotonic_ms();
    if (now_ms >= stable_from_ms && (now_ms - stable_from_ms) >= MQTT_STABLE_CONNECTED_MS) {
        ESP_LOGI(TAG, "Recovery reset: stable WiFi+MQTT for %u ms (outage lasted %llu ms)",
                 (unsigned)MQTT_STABLE_CONNECTED_MS,
                 (unsigned long long)(now_ms - s_recovery.outage_start_ms));
        s_recovery.outage_start_ms = 0;
        s_recovery.recovery_level = 0;
    }
}

static uint32_t elapsed_ms_between(TickType_t now, TickType_t from_tick)
{
    return (uint32_t)pdTICKS_TO_MS(now - from_tick);
}

static void log_recovery_timers(TickType_t now)
{
    if (elapsed_ms_between(now, s_recovery.last_status_log_tick) < RECOVERY_STATUS_LOG_INTERVAL_MS) {
        return;
    }
    s_recovery.last_status_log_tick = now;

    uint32_t to_l1_ms = 0;
    if (s_recovery.next_wifi_reconnect_tick > now) {
        to_l1_ms = (uint32_t)pdTICKS_TO_MS(s_recovery.next_wifi_reconnect_tick - now);
    }

    uint32_t elapsed_ip_ms = elapsed_ms_between(now, s_recovery.last_ip_tick);
    uint32_t to_l2_ms = 0;
    if (elapsed_ip_ms < WIFI_IP_RECOVERY_TIMEOUT_MS) {
        to_l2_ms = WIFI_IP_RECOVERY_TIMEOUT_MS - elapsed_ip_ms;
    }

    bool l3_active = s_recovery.wifi_connected && !s_recovery.mqtt_connected;
    uint32_t to_l3_ms = 0;
    if (l3_active) {
        uint32_t elapsed_mqtt_ms = elapsed_ms_between(now, s_recovery.last_mqtt_disconnect_tick);
        if (elapsed_mqtt_ms < MQTT_RECOVERY_TIMEOUT_MS) {
            to_l3_ms = MQTT_RECOVERY_TIMEOUT_MS - elapsed_mqtt_ms;
        }
    }

    uint32_t offline_elapsed_ms = elapsed_ip_ms;
    uint32_t to_l4_ms = 0;
    if (s_recovery.outage_start_ms > 0) {
        uint64_t outage_elapsed_ms = monotonic_ms() - s_recovery.outage_start_ms;
        if (outage_elapsed_ms < OFFLINE_RESTART_TIMEOUT_MS) {
            to_l4_ms = OFFLINE_RESTART_TIMEOUT_MS - outage_elapsed_ms;
        }
    } else {
        to_l4_ms = OFFLINE_RESTART_TIMEOUT_MS;
    }

    if (l3_active) {
        ESP_LOGI(TAG,
                 "RecoveryStatus: wifi=%d mqtt=%d guard=%d lvl=%u attempt=%u reason=%ld toL1=%ums toL2=%ums toL3=%ums toL4=%ums",
                 s_recovery.wifi_connected,
                 s_recovery.mqtt_connected,
                 s_recovery.recovery_guard,
                 (unsigned)s_recovery.recovery_level,
                 (unsigned)s_recovery.wifi_reconnect_attempt,
                 (long)s_recovery.last_disconnect_reason,
                 (unsigned)to_l1_ms,
                 (unsigned)to_l2_ms,
                 (unsigned)to_l3_ms,
                 (unsigned)to_l4_ms);
    } else {
        ESP_LOGI(TAG,
                 "RecoveryStatus: wifi=%d mqtt=%d guard=%d lvl=%u attempt=%u reason=%ld toL1=%ums toL2=%ums toL3=n/a toL4=%ums",
                 s_recovery.wifi_connected,
                 s_recovery.mqtt_connected,
                 s_recovery.recovery_guard,
                 (unsigned)s_recovery.recovery_level,
                 (unsigned)s_recovery.wifi_reconnect_attempt,
                 (long)s_recovery.last_disconnect_reason,
                 (unsigned)to_l1_ms,
                 (unsigned)to_l2_ms,
                 (unsigned)to_l4_ms);
    }
}

static TickType_t backoff_to_ticks(uint32_t backoff_ms)
{
    return pdMS_TO_TICKS(backoff_ms);
}

static bool broker_uses_domain(const char *uri, char *host, size_t host_size)
{
    if (!uri || !host || host_size == 0) {
        return false;
    }

    const char *scheme = strstr(uri, "://");
    const char *start = scheme ? scheme + 3 : uri;
    const char *end = start;
    while (*end && *end != ':' && *end != '/' && *end != '?') {
        end++;
    }

    size_t len = (size_t)(end - start);
    if (len == 0 || len >= host_size) {
        return false;
    }

    memcpy(host, start, len);
    host[len] = '\0';

    for (size_t i = 0; i < len; i++) {
        if ((host[i] < '0' || host[i] > '9') && host[i] != '.') {
            return true;
        }
    }

    return false;
}

static void log_broker_dns_resolution(void)
{
    char host[128] = {0};
    if (!broker_uses_domain(s_broker_uri, host, sizeof(host))) {
        return;
    }

    struct addrinfo hints = {0};
    struct addrinfo *result = NULL;
    hints.ai_socktype = SOCK_STREAM;
    int err = getaddrinfo(host, NULL, &hints, &result);
    if (err != 0) {
        ESP_LOGW(TAG, "DNS lookup failed for broker host %s: %d", host, err);
        return;
    }

    for (struct addrinfo *rp = result; rp != NULL; rp = rp->ai_next) {
        char ipstr[INET6_ADDRSTRLEN] = {0};
        void *addr_ptr = NULL;
        if (rp->ai_family == AF_INET) {
            struct sockaddr_in *ipv4 = (struct sockaddr_in *)rp->ai_addr;
            addr_ptr = &ipv4->sin_addr;
        } else if (rp->ai_family == AF_INET6) {
            struct sockaddr_in6 *ipv6 = (struct sockaddr_in6 *)rp->ai_addr;
            addr_ptr = &ipv6->sin6_addr;
        }

        if (addr_ptr && inet_ntop(rp->ai_family, addr_ptr, ipstr, sizeof(ipstr))) {
            ESP_LOGI(TAG, "Broker DNS resolved: host=%s family=%d addr=%s", host, rp->ai_family, ipstr);
        }
    }

    freeaddrinfo(result);
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data);

static void configure_mqtt_tls(esp_mqtt_client_config_t *mqtt_cfg)
{
    if (strncmp(s_broker_uri, "mqtts://", 8) == 0) {
        mqtt_cfg->broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    }
}

static void restart_mqtt_client(void)
{
    if (mqtt_client) {
        esp_mqtt_client_stop(mqtt_client);
        esp_mqtt_client_destroy(mqtt_client);
        mqtt_client = NULL;
    }

    esp_mqtt_client_config_t mqtt_cfg = {};
    mqtt_cfg.broker.address.uri = s_broker_uri;
    mqtt_cfg.credentials.username = s_mqtt_username;
    mqtt_cfg.credentials.authentication.password = s_mqtt_password;
    mqtt_cfg.credentials.client_id = s_client_id;
    configure_mqtt_tls(&mqtt_cfg);

    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    if (!mqtt_client) {
        ESP_LOGE(TAG, "Failed to initialize MQTT client");
        return;
    }

    esp_mqtt_client_register_event(mqtt_client, (esp_mqtt_event_id_t)ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(mqtt_client);
    s_recovery.last_mqtt_disconnect_tick = xTaskGetTickCount();
    ESP_LOGI(TAG, "MQTT client restarted");
}

// External flag for ADC measurement
extern bool get_measure_adc_flag(void);
extern void set_measure_adc_flag(bool value);



// OTA status variables
static bool ota_in_progress = false;
static int ota_progress = 0;
static bool ota_pending_verification = false;
static bool ota_battery_status_seen = false;
static uint64_t ota_pending_since_ms = 0;

static void stop_motors_for_reset(void);

typedef struct {
    enum { WIFI_CMD_STATUS, WIFI_CMD_CONFIGURE, WIFI_CMD_CONFIRM, WIFI_CMD_CANCEL } kind;
    char id[49];
    char ssid[33];
    char password[65];
} wifi_command_t;

static QueueHandle_t wifi_command_queue;
// Only mqtt_task owns these values; the MQTT callback sends commands via queue.
static wifi_switch_t wifi_switch_state;
static wifi_config_t wifi_previous_config;
static bool wifi_status_was_connected;

static void publish_wifi_status(const char *error) {
    cJSON *status = cJSON_CreateObject();
    if (!status) {
        return;
    }
    cJSON_AddStringToObject(status, "type", "wifi-status");
    cJSON_AddStringToObject(status, "state", wifi_switch_phase_name(wifi_switch_state.phase));
    cJSON_AddStringToObject(status, "request_id", wifi_switch_state.request_id);
    cJSON_AddStringToObject(status, "target_ssid", wifi_switch_state.ssid);
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddStringToObject(status, "ssid", (const char *)ap.ssid);
        cJSON_AddNumberToObject(status, "rssi", ap.rssi);
    }
    esp_netif_ip_info_t ip;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK) {
        char address[16];
        snprintf(address, sizeof(address), IPSTR, IP2STR(&ip.ip));
        cJSON_AddStringToObject(status, "ip", address);
    }
    uint64_t elapsed = monotonic_ms() - wifi_switch_state.started_ms;
    cJSON_AddNumberToObject(status, "remaining_ms", wifi_switch_active(&wifi_switch_state)
        && elapsed < WIFI_SWITCH_TIMEOUT_MS ? WIFI_SWITCH_TIMEOUT_MS - elapsed : 0);
    if (error) {
        cJSON_AddStringToObject(status, "error", error);
    }
    char *payload = cJSON_PrintUnformatted(status);
    if (payload) {
        esp_mqtt_client_enqueue(mqtt_client, MQTT_SYSTEM_OUTPUT_TOPIC, payload, 0, 1, 0, true);
        free(payload);
    }
    cJSON_Delete(status);
}

static void queue_wifi_command(esp_mqtt_client_handle_t client, const cJSON *json, const char *name) {
    wifi_command_t command = {0};
    bool valid = true;
    if (strcmp(name, "wifi-status") == 0) {
        command.kind = WIFI_CMD_STATUS;
    } else {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(json, "request_id");
        valid = cJSON_IsString(id) && id->valuestring[0] && strlen(id->valuestring) < sizeof(command.id);
        if (valid) {
            strcpy(command.id, id->valuestring);
        }
        if (strcmp(name, "wifi-configure") == 0) {
            command.kind = WIFI_CMD_CONFIGURE;
            const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(json, "ssid");
            const cJSON *password = cJSON_GetObjectItemCaseSensitive(json, "password");
            valid = valid && cJSON_IsString(ssid) && cJSON_IsString(password)
                && wifi_credentials_valid(ssid->valuestring, password->valuestring);
            if (valid) {
                strcpy(command.ssid, ssid->valuestring);
                strcpy(command.password, password->valuestring);
            }
        } else if (strcmp(name, "wifi-confirm") == 0) {
            command.kind = WIFI_CMD_CONFIRM;
        } else if (strcmp(name, "wifi-cancel") == 0) {
            command.kind = WIFI_CMD_CANCEL;
        } else {
            valid = false;
        }
    }
    if (!valid || !wifi_command_queue || xQueueSend(wifi_command_queue, &command, 0) != pdTRUE) {
        esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC,
            "{\"type\":\"wifi-status\",\"error\":\"invalid_request_or_queue_full\"}", 0, 1, 0);
    }
    memset(&command, 0, sizeof(command));
}

static bool wifi_trial_connected(void) {
    wifi_ap_record_t ap;
    return s_recovery.wifi_connected && s_recovery.mqtt_connected
        && esp_wifi_sta_get_ap_info(&ap) == ESP_OK
        && strcmp((const char *)ap.ssid, wifi_switch_state.ssid) == 0;
}

static esp_err_t apply_wifi_config(wifi_config_t *config) {
    // Outside the MQTT callback: stop waits for callbacks to finish. Trial
    // credentials live in driver RAM only, so a reboot uses the confirmed pair.
    esp_mqtt_client_stop(mqtt_client);
    s_recovery.mqtt_connected = false;
    s_recovery.wifi_connected = false;
    s_recovery.mqtt_connected_since_ms = 0;
    esp_err_t err = esp_wifi_stop();
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_STA, config);
    }
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    esp_mqtt_client_start(mqtt_client);
    return err;
}

static void rollback_wifi_switch(void) {
    esp_err_t err = ESP_OK;
    if (wifi_switch_state.phase != WIFI_SWITCH_PENDING) {
        err = apply_wifi_config(&wifi_previous_config);
    }
    wifi_switch_finish(&wifi_switch_state, err == ESP_OK ? WIFI_SWITCH_ROLLED_BACK : WIFI_SWITCH_FAILED);
    memset(&wifi_previous_config, 0, sizeof(wifi_previous_config));
    publish_wifi_status(err == ESP_OK ? NULL : "rollback_failed_rebooting");
    if (err != ESP_OK) {
        // Confirmed persistent settings have not changed.
        remember(INCIDENT_WIFI_ROLLBACK, 0);
        ondroid_restart(RESTART_WIFI_ROLLBACK);
    }
    mp_network_maintenance_end();
}

static void wifi_switch_tick(void) {
    uint64_t now = monotonic_ms();
    wifi_switch_action_t action = wifi_switch_poll(&wifi_switch_state, now, wifi_trial_connected());
    if (action == WIFI_SWITCH_APPLY) {
        wifi_config_t config = {0};
        memcpy(config.sta.ssid, wifi_switch_state.ssid, strlen(wifi_switch_state.ssid));
        memcpy(config.sta.password, wifi_switch_state.password, strlen(wifi_switch_state.password));
        config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        if (apply_wifi_config(&config) != ESP_OK) {
            rollback_wifi_switch();
        }
        memset(&config, 0, sizeof(config));
    } else if (action == WIFI_SWITCH_ROLLBACK) {
        rollback_wifi_switch();
    } else if (action == WIFI_SWITCH_NOTIFY_READY) {
        publish_wifi_status(NULL);
    }
    if (s_recovery.mqtt_connected && !wifi_status_was_connected) {
        publish_wifi_status(NULL);
    }
    wifi_status_was_connected = s_recovery.mqtt_connected;

    wifi_command_t command;
    if (!wifi_command_queue || xQueueReceive(wifi_command_queue, &command, 0) != pdTRUE) {
        return;
    }
    if (command.kind == WIFI_CMD_STATUS) {
        publish_wifi_status(NULL);
    } else if (command.kind == WIFI_CMD_CONFIGURE) {
        if (strcmp(command.id, wifi_switch_state.request_id) == 0) {
            publish_wifi_status(NULL);
        } else if (wifi_switch_active(&wifi_switch_state) || ota_in_progress || ota_pending_verification
            || !s_recovery.mqtt_connected || !s_recovery.wifi_connected
            || !mp_network_maintenance_begin()) {
            publish_wifi_status("busy");
        } else if (esp_wifi_get_config(WIFI_IF_STA, &wifi_previous_config) != ESP_OK
            || !wifi_switch_begin(&wifi_switch_state, command.id, command.ssid, command.password, now)) {
            mp_network_maintenance_end();
            publish_wifi_status("cannot_start");
        } else {
            publish_wifi_status(NULL);
        }
    } else if (command.kind == WIFI_CMD_CONFIRM) {
        if (wifi_switch_state.phase == WIFI_SWITCH_COMMITTED
            && strcmp(command.id, wifi_switch_state.request_id) == 0) {
            publish_wifi_status(NULL);
        } else if (!wifi_switch_can_confirm(&wifi_switch_state, command.id, now, wifi_trial_connected())) {
            publish_wifi_status("not_ready_or_request_mismatch");
        } else if (set_wifi_settings(wifi_switch_state.ssid, wifi_switch_state.password) != ESP_OK) {
            rollback_wifi_switch();
            publish_wifi_status("persist_failed");
        } else {
            wifi_switch_finish(&wifi_switch_state, WIFI_SWITCH_COMMITTED);
            memset(&wifi_previous_config, 0, sizeof(wifi_previous_config));
            mp_network_maintenance_end();
            publish_wifi_status(NULL);
        }
    } else if (wifi_switch_active(&wifi_switch_state)
        && strcmp(command.id, wifi_switch_state.request_id) == 0) {
        rollback_wifi_switch();
    } else {
        publish_wifi_status("no_matching_trial");
    }
    memset(&command, 0, sizeof(command));
}

static bool charging_value_is_active(const cJSON *charging)
{
    if (cJSON_IsTrue(charging)) {
        return true;
    }
    if (cJSON_IsNumber(charging)) {
        return charging->valuedouble >= 10.0;
    }
    if (cJSON_IsString(charging) && charging->valuestring != NULL) {
        return strcmp(charging->valuestring, "true") == 0
            || strcmp(charging->valuestring, "1") == 0
            || atof(charging->valuestring) >= 10.0;
    }
    return false;
}

static void note_system_telemetry(const char *payload)
{
    cJSON *json = cJSON_Parse(payload);
    if (json == NULL) {
        return;
    }

    cJSON *voltage = cJSON_GetObjectItemCaseSensitive(json, "voltage");
    cJSON *charging = cJSON_GetObjectItemCaseSensitive(json, "charging");
    if (cJSON_IsNumber(voltage) && charging != NULL) {
        ota_battery_status_seen = true;
        status_led_set_charging(charging_value_is_active(charging));
    }
    cJSON_Delete(json);
}

static void ota_health_check_tick(void)
{
    if (!ota_pending_verification) {
        return;
    }

    uint64_t now_ms = monotonic_ms();
    bool mqtt_stable = s_recovery.wifi_connected
        && s_recovery.mqtt_connected
        && s_recovery.mqtt_connected_since_ms > 0
        && now_ms - s_recovery.mqtt_connected_since_ms >= MQTT_STABLE_CONNECTED_MS;

    if (mqtt_stable && ota_battery_status_seen) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            ota_pending_verification = false;
            esp_mqtt_client_publish(
                mqtt_client,
                MQTT_SYSTEM_OUTPUT_TOPIC,
                "{\"status\":\"ota_valid\",\"health\":\"wifi_mqtt_battery\"}",
                0, 1, 0
            );
            ESP_LOGI(TAG, "OTA image validated after WiFi, MQTT and battery health checks");
        } else {
            ESP_LOGE(TAG, "Failed to mark healthy OTA image valid: %s", esp_err_to_name(err));
        }
        return;
    }

    if (now_ms - ota_pending_since_ms >= OTA_HEALTH_TIMEOUT_MS) {
        ESP_LOGE(TAG, "OTA health check timed out; rebooting to trigger rollback");
        status_led_suspend();
        stop_motors_for_reset();
        remember(INCIDENT_OTA_ROLLBACK, 0);
        ondroid_restart(RESTART_OTA_ROLLBACK);
    }
}

// Watchdog variables
#define WDT_TIMEOUT_SEC 20  // 20 seconds watchdog timeout


#define MAX_PARTIAL_MESSAGES 4

typedef struct {
    bool in_use;
    int msg_id;
    char *topic;
    size_t topic_len;
    char *buffer;
    size_t total_len;
    size_t received_len;
} partial_message_t;

static partial_message_t partial_messages[MAX_PARTIAL_MESSAGES];

static void ota_task(void *pvParameter);

static void reset_partial_message(partial_message_t *message) {
    if (!message) {
        return;
    }

    if (message->topic) {
        free(message->topic);
    }
    if (message->buffer) {
        free(message->buffer);
    }
    memset(message, 0, sizeof(*message));
}

static void reset_all_partial_messages(void) {
    for (size_t i = 0; i < MAX_PARTIAL_MESSAGES; i++) {
        if (partial_messages[i].in_use) {
            reset_partial_message(&partial_messages[i]);
        }
    }
}

static partial_message_t *find_partial_message(int msg_id, const char *topic, size_t topic_len) {
    for (size_t i = 0; i < MAX_PARTIAL_MESSAGES; i++) {
        partial_message_t *message = &partial_messages[i];
        if (!message->in_use) {
            continue;
        }
        if (message->msg_id == msg_id) {
            return message;
        }
        if (topic && message->topic && message->topic_len == topic_len && strncmp(message->topic, topic, topic_len) == 0) {
            return message;
        }
    }
    return NULL;
}

static partial_message_t *start_partial_message(int msg_id, const char *topic, size_t topic_len, size_t total_len) {
    partial_message_t *message = find_partial_message(msg_id, topic, topic_len);
    if (message) {
        reset_partial_message(message);
    } else {
        for (size_t i = 0; i < MAX_PARTIAL_MESSAGES; i++) {
            if (!partial_messages[i].in_use) {
                message = &partial_messages[i];
                break;
            }
        }
    }

    if (!message) {
        ESP_LOGE(TAG, "No available slots for multipart MQTT message");
        return NULL;
    }

    message->buffer = malloc(total_len + 1);
    if (!message->buffer) {
        ESP_LOGE(TAG, "Failed to allocate buffer for multipart MQTT message");
        return NULL;
    }

    if (topic && topic_len > 0) {
        message->topic = malloc(topic_len + 1);
        if (!message->topic) {
            ESP_LOGE(TAG, "Failed to allocate topic buffer for multipart MQTT message");
            free(message->buffer);
            message->buffer = NULL;
            return NULL;
        }
        memcpy(message->topic, topic, topic_len);
        message->topic[topic_len] = '\0';
        message->topic_len = topic_len;
    } else {
        message->topic = NULL;
        message->topic_len = 0;
    }

    message->total_len = total_len;
    message->received_len = 0;
    message->msg_id = msg_id;
    message->in_use = true;
    memset(message->buffer, 0, total_len + 1);

    return message;
}

static void complete_partial_message(partial_message_t *message) {
    if (!message) {
        return;
    }
    reset_partial_message(message);
}

static bool topic_matches(const char *topic, int topic_len, const char *expected) {
    if (!topic || topic_len <= 0 || !expected) {
        return false;
    }

    size_t expected_len = strlen(expected);
    if ((size_t)topic_len != expected_len) {
        return false;
    }

    return strncmp(topic, expected, expected_len) == 0;
}

static void stop_motors_for_reset(void) {
    // Ensure all PWM outputs are silenced before performing a restart/reset.
    machine_pwm_deinit_all();
}

static void process_system_input_message(esp_mqtt_client_handle_t client, const char *data, int data_len) {
    if (!data || data_len <= 0) {
        ESP_LOGW(TAG, "Empty MQTT payload on system input topic");
        return;
    }

    cJSON *json = cJSON_ParseWithLength(data, data_len);
    if (json == NULL) {
        ESP_LOGE(TAG, "Invalid system command JSON");
        return;
    }

    cJSON *expected_boot = cJSON_GetObjectItemCaseSensitive(json, "expected_boot_id");
    if (expected_boot && (!cJSON_IsString(expected_boot) ||
            strcmp(expected_boot->valuestring, control_boot_id) != 0)) {
        cJSON_Delete(json);
        return;  // stale command from an execution before the last restart
    }
    cJSON *command = cJSON_GetObjectItemCaseSensitive(json, "command");
    if (cJSON_IsString(command) && (command->valuestring != NULL)) {
        if (strncmp(command->valuestring, "wifi-", 5) == 0) {
            queue_wifi_command(client, json, command->valuestring);
        } else if (mp_network_maintenance_active()
            && strcmp(command->valuestring, "ping") != 0
            && strcmp(command->valuestring, "battery-status") != 0) {
            esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC,
                "{\"status\":\"error\",\"message\":\"WiFi maintenance in progress\"}", 0, 1, 0);
        } else if (strcmp(command->valuestring, "memory-status") == 0) {
            char report[256];
            int len = snprintf(report, sizeof(report),
                "{\"msg\":\"memory-status\",\"boot_id\":\"%s\",\"heap_free\":%lu,"
                "\"heap_min\":%lu,\"callback_stack_min\":%lu,\"outbox_bytes\":%d}",
                control_boot_id, (unsigned long)esp_get_free_heap_size(),
                (unsigned long)esp_get_minimum_free_heap_size(),
                (unsigned long)uxTaskGetStackHighWaterMark(NULL),
                (int)esp_mqtt_client_get_outbox_size(client));
            if (len > 0 && (size_t)len < sizeof(report)) {
                esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC, report, len, 0, 0);
            }
        } else if (strcmp(command->valuestring, "incident-log") == 0) {
            incident_log_t snapshot;
            portENTER_CRITICAL(&history_lock);
            snapshot = history;
            portEXIT_CRITICAL(&history_lock);
            char report[512];
            int len = incident_format(report, sizeof(report), control_boot_id, (uint32_t)monotonic_ms(), &snapshot);
            if (len > 0) {
                esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC, report, len, 1, 0);
            }
        } else if (strcmp(command->valuestring, "ping") == 0) {
            char response[256];
            snprintf(response, sizeof(response), "{\"msg\":\"pong\",\"stop_protocol\":1,\"boot_id\":\"%s\",\"stop_request_id\":\"%s\"}", control_boot_id, control_stop_receipt);
            esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC, response, 0, 1, 0);
            ESP_LOGI(TAG, "Responded to ping command");
        } else if (strcmp(command->valuestring, "py") == 0) {
            cJSON *value = cJSON_GetObjectItemCaseSensitive(json, "value");
            if (cJSON_IsString(value) && (value->valuestring != NULL)) {
                char *code_copy = strdup(value->valuestring);
                if (code_copy != NULL) {
                    if (xQueueSend(python_code_queue, &code_copy, pdMS_TO_TICKS(1000)) != pdTRUE) {
                        ESP_LOGE(TAG, "Failed to send Python code to queue");
                        free(code_copy);
                    } else {
                        ESP_LOGI(TAG, "Python code sent to execution queue: %s", code_copy);
                    }
                }
            }
        } else if (strcmp(command->valuestring, "ota-update") == 0) {
            if (ota_in_progress) {
                esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC,
                                       "{\"status\":\"error\",\"message\":\"OTA already in progress\"}", 0, 1, 0);
                ESP_LOGE(TAG, "OTA update already in progress");
            } else {
                cJSON *url = cJSON_GetObjectItemCaseSensitive(json, "url");
                if (cJSON_IsString(url) && (url->valuestring != NULL)) {
                    char *url_copy = strdup(url->valuestring);
                    if (url_copy != NULL) {
                        if (!mp_network_maintenance_begin()) {
                            free(url_copy);
                            esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC,
                                "{\"status\":\"error\",\"message\":\"Device busy\"}", 0, 1, 0);
                            cJSON_Delete(json);
                            return;
                        }
                        ota_in_progress = true;
                        BaseType_t result = xTaskCreate(
                            ota_task,
                            "ota_task",
                            16384,
                            url_copy,
                            5,
                            NULL
                        );
                        if (result == pdPASS) {
                            ESP_LOGI(TAG, "OTA update task created for URL: %s", url_copy);
                        } else {
                            ota_in_progress = false;
                            mp_network_maintenance_end();
                            ESP_LOGE(TAG, "Failed to create OTA task");
                            free(url_copy);
                            esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC,
                                                   "{\"status\":\"error\",\"message\":\"Failed to create OTA task\"}", 0, 1, 0);
                        }
                    }
                }
            }
        } else if (strcmp(command->valuestring, "restart") == 0 || strcmp(command->valuestring, "reset") == 0) {
            cJSON *receipt = cJSON_GetObjectItemCaseSensitive(json, "stop_request_id");
            if (receipt) {
                if (!expected_boot || !cJSON_IsString(receipt) ||
                        strlen(receipt->valuestring) > 64 ||
                        strspn(receipt->valuestring, "0123456789abcdef-") != strlen(receipt->valuestring)) {
                    cJSON_Delete(json);
                    return;
                }
                snprintf(control_stop_receipt, sizeof(control_stop_receipt), "%s", receipt->valuestring);
                control_receipt_magic = 0x53544f50;
            }
            stop_motors_for_reset();
            remember(INCIDENT_COMMAND_RESET, 0);
            ondroid_restart(RESTART_COMMAND);
        } else if (strcmp(command->valuestring, "set-coeff") == 0) {
            cJSON *value_f = cJSON_GetObjectItemCaseSensitive(json, "value");
            cJSON *name_f = cJSON_GetObjectItemCaseSensitive(json, "name");
            cJSON *type_f = cJSON_GetObjectItemCaseSensitive(json, "type");
            char response[128];

            if (cJSON_IsString(name_f) && (name_f->valuestring != NULL) &&
                cJSON_IsString(type_f) && (type_f->valuestring != NULL) && cJSON_IsNumber(value_f)) {
                const char *name = name_f->valuestring;
                const char *type = type_f->valuestring;
                const coefficient_spec_t *spec = find_coefficient_spec(name);
                double value = value_f->valuedouble;

                if (!validate_coefficient_value(spec, type, value)) {
                    ESP_LOGE(TAG, "Rejected coefficient %s type=%s value=%f", name, type, value);
                    snprintf(response, sizeof(response),
                             "{\"status\":\"error\",\"msg\":\"Invalid coefficient, type, or range\"}");
                } else if (set_setting(name, cJSON_CreateNumber(value)) == ESP_OK) {
                    // The C settings store is canonical. Queue a copy into the
                    // MicroPython filesystem for the next Robot instance.
                    write_settings_to_micropython();
                    ESP_LOGI(TAG, "Set %s to %f", name, value);
                    snprintf(response, sizeof(response),
                             "{\"status\":\"success\",\"msg\":\"Set %s to %.6f\"}", name, value);
                } else {
                    ESP_LOGE(TAG, "Failed to persist coefficient %s", name);
                    snprintf(response, sizeof(response),
                             "{\"status\":\"error\",\"msg\":\"Failed to persist coefficient\"}");
                }
            } else {
                snprintf(response, sizeof(response),
                         "{\"status\":\"error\",\"msg\":\"Invalid set-coeff request\"}");
            }
            esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC, response, 0, 1, 0);
        } else if (strcmp(command->valuestring, "get-coeff") == 0) {
            cJSON *type_f = cJSON_GetObjectItemCaseSensitive(json, "type");
            cJSON *name_f = cJSON_GetObjectItemCaseSensitive(json, "name");
            char response[128];
            if (cJSON_IsString(name_f) && (name_f->valuestring != NULL) && cJSON_IsString(type_f) && (type_f->valuestring != NULL)) {
                const char *name = name_f->valuestring;
                const char *type = type_f->valuestring;
                const coefficient_spec_t *spec = find_coefficient_spec(name);
                if (spec != NULL && spec->type == COEFFICIENT_FLOAT && strcmp(type, "float") == 0) {
                    float value = get_float_setting(name, -1.0f);
                    ESP_LOGI(TAG, "Value of %s: %f\n", name, value);
                    snprintf(response, sizeof(response), "{\"msg\":\"Value of %s: %f\"}", name, value);
                }
                else if (spec != NULL && spec->type == COEFFICIENT_INT && strcmp(type, "int") == 0) {
                    int value = get_int_setting(name, -1);
                    ESP_LOGI(TAG, "Value of %s: %d\n", name, value);
                    snprintf(response, sizeof(response), "{\"msg\":\"Value of %s: %d\"}", name, value);
                } else {
                    snprintf(response, sizeof(response),
                             "{\"status\":\"error\",\"msg\":\"Invalid coefficient or type\"}");
                }
            } else {
                snprintf(response, sizeof(response),
                         "{\"status\":\"error\",\"msg\":\"Invalid get-coeff request\"}");
            }
            esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC, response, 0, 1, 0);
        }
        else if (strcmp(command->valuestring, "test-movement") == 0) {
            char *code = strdup("from test_robot_lib import test\ntest()");
            if (code != NULL) {
                if (xQueueSend(python_code_queue, &code, pdMS_TO_TICKS(1000)) != pdTRUE) {
                    ESP_LOGE(TAG, "Failed to send Python code to queue");
                    free(code);
                } else {
                    ESP_LOGI(TAG, "Python code sent to execution queue: %s", code);
                }
            }
        }
        else if (strcmp(command->valuestring, "test-line-sensor") == 0) {
            char *code = strdup("from test_octoliner import test\ntest()");
            if (code != NULL) {
                if (xQueueSend(python_code_queue, &code, pdMS_TO_TICKS(1000)) != pdTRUE) {
                    ESP_LOGE(TAG, "Failed to send Python code to queue");
                    free(code);
                } else {
                    ESP_LOGI(TAG, "Python code sent to execution queue: %s", code);
                }
            }
        }
        else if (strcmp(command->valuestring, "test-color-sensor") == 0) {
            char *code = strdup("from test_tcs import test\ntest()");
            if (code != NULL) {
                if (xQueueSend(python_code_queue, &code, pdMS_TO_TICKS(1000)) != pdTRUE) {
                    ESP_LOGE(TAG, "Failed to send Python code to queue");
                    free(code);
                } else {
                    ESP_LOGI(TAG, "Python code sent to execution queue: %s", code);
                }
            }
        }
        else if (strcmp(command->valuestring, "test-scan-i2c") == 0) {
            char *code = strdup("from scan import scan\nscan()");
            if (code != NULL) {
                if (xQueueSend(python_code_queue, &code, pdMS_TO_TICKS(1000)) != pdTRUE) {
                    ESP_LOGE(TAG, "Failed to send Python code to queue");
                    free(code);
                } else {
                    ESP_LOGI(TAG, "Python code sent to execution queue: %s", code);
                }
            }
        }
        else if (strcmp(command->valuestring, "battery-status") == 0) {
            set_measure_adc_flag(true);
        }
        else if (strcmp(command->valuestring, "auto-calibrate") == 0) {
            cJSON *mode = cJSON_GetObjectItemCaseSensitive(json, "mode");
            const char *mode_value = "straight";
            if (cJSON_IsString(mode) && (mode->valuestring != NULL)) {
                mode_value = mode->valuestring;
            }

            char *code = NULL;
            if (strcmp(mode_value, "all") == 0) {
                code = strdup("from calibration import auto_calibrate_all\nauto_calibrate_all()");
            } else {
                code = strdup("from calibration import auto_calibrate_straight\nauto_calibrate_straight()");
            }

            if (code != NULL) {
                if (xQueueSend(python_code_queue, &code, pdMS_TO_TICKS(1000)) != pdTRUE) {
                    ESP_LOGE(TAG, "Failed to send calibration code to queue");
                    free(code);
                    esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC,
                                           "{\"status\":\"error\",\"message\":\"Failed to queue auto calibration\"}", 0, 1, 0);
                } else {
                    ESP_LOGI(TAG, "Auto calibration queued with mode: %s", mode_value);
                    esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC,
                                           "{\"status\":\"queued\",\"message\":\"Auto calibration started\"}", 0, 1, 0);
                }
            }
        }
        else if (strcmp(command->valuestring, "mark-valid") == 0) {
            esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
            if (err == ESP_OK) {
                ota_pending_verification = false;
                esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC,
                                       "{\"status\":\"success\",\"message\":\"Firmware marked as valid\"}", 0, 1, 0);
                ESP_LOGI(TAG, "Firmware marked as valid");
            } else {
                char error_msg[128];
                snprintf(error_msg, sizeof(error_msg),
                        "{\"status\":\"error\",\"message\":\"Failed to mark valid: %s\"}",
                        esp_err_to_name(err));
                esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC, error_msg, 0, 1, 0);
                ESP_LOGE(TAG, "Failed to mark firmware as valid: %s", esp_err_to_name(err));
            }
        }
    }

    cJSON_Delete(json);
}

static void process_incoming_mqtt_message(esp_mqtt_client_handle_t client, const char *topic, int topic_len, const char *data, int data_len) {
    if (!topic || topic_len <= 0) {
        ESP_LOGW(TAG, "Received MQTT data without topic");
        return;
    }
    if (!data || data_len <= 0) {
        ESP_LOGW(TAG, "Received MQTT data without payload");
        return;
    }

    printf("TOPIC=%.*s\r\n", topic_len, topic);
    // System commands may contain WiFi credentials. Never log raw payloads.

    if (topic_matches(topic, topic_len, MQTT_SYSTEM_INPUT_TOPIC)) {
        process_system_input_message(client, data, data_len);
    }
}


char* escape_json_string(const char* input) {
    if (!input) return NULL;
    
    size_t input_len = strlen(input);
    // Worst case: every character needs escaping
    char* output = malloc(input_len * 2 + 1);
    if (!output) return NULL;
    
    size_t out_pos = 0;
    for (size_t i = 0; i < input_len; i++) {
        char c = input[i];
        switch (c) {
            case '"':
                output[out_pos++] = '\\';
                output[out_pos++] = '"';
                break;
            case '\\':
                output[out_pos++] = '\\';
                output[out_pos++] = '\\';
                break;
            case '\n':
                output[out_pos++] = '\\';
                output[out_pos++] = 'n';
                break;
            case '\r':
                output[out_pos++] = '\\';
                output[out_pos++] = 'r';
                break;
            case '\t':
                output[out_pos++] = '\\';
                output[out_pos++] = 't';
                break;
            default:
                output[out_pos++] = c;
                break;
        }
    }
    output[out_pos] = '\0';
    return output;
}


// Initialize watchdog timer
static void init_watchdog() {
    esp_task_wdt_config_t wdt_config = {
        .timeout_ms = WDT_TIMEOUT_SEC * 1000,
        .idle_core_mask = (1 << portNUM_PROCESSORS) - 1, // Watch all cores
        .trigger_panic = true
    };
    ESP_LOGI(TAG, "Watchdog 1 initialized with %d second timeout", WDT_TIMEOUT_SEC);
    esp_task_wdt_reconfigure(&wdt_config);

    esp_task_wdt_add(NULL); // Add current task to watchdog
    ESP_LOGI(TAG, "Watchdog 2 initialized with %d second timeout", WDT_TIMEOUT_SEC);
}
// Reset watchdog timer
static void reset_watchdog() {
   // ESP_LOGI(TAG, "Watchdog reset");
    esp_task_wdt_reset();
}

static esp_err_t ota_http_event_handler(esp_http_client_event_t *evt)
{
    switch (evt->event_id) {
        case HTTP_EVENT_ERROR:
            ESP_LOGE(TAG, "HTTP_EVENT_ERROR");
            break;
        case HTTP_EVENT_ON_CONNECTED:
            ESP_LOGI(TAG, "HTTP_EVENT_ON_CONNECTED");
            break;
        case HTTP_EVENT_HEADER_SENT:
            ESP_LOGI(TAG, "HTTP_EVENT_HEADER_SENT");
            break;
        case HTTP_EVENT_ON_HEADER:
            ESP_LOGI(TAG, "HTTP_EVENT_ON_HEADER, key=%s, value=%s", evt->header_key, evt->header_value);
            break;
        case HTTP_EVENT_ON_DATA:
            ESP_LOGD(TAG, "HTTP_EVENT_ON_DATA, len=%d", evt->data_len);
            break;
        case HTTP_EVENT_ON_FINISH:
            ESP_LOGI(TAG, "HTTP_EVENT_ON_FINISH");
            break;
        case HTTP_EVENT_DISCONNECTED:
            ESP_LOGI(TAG, "HTTP_EVENT_DISCONNECTED");
            break;
        default:
            break;
    }
    return ESP_OK;
}

// OTA update function
// Improved OTA update function with retry logic and state validation
static void perform_ota_update(const char *url)
{
    // The input handler reserves maintenance and OTA ownership before spawning.
    ESP_LOGI(TAG, "Starting OTA update from URL: %s", url);

    // Never replace an image which is still being health-checked. Doing so
    // would remove the known-good rollback target.
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            ESP_LOGE(TAG, "Refusing OTA while current image is pending health verification");
            esp_mqtt_client_publish(mqtt_client, MQTT_SYSTEM_OUTPUT_TOPIC,
                                   "{\"status\":\"ota_failed\",\"error\":\"current_image_pending_verification\"}", 0, 1, 0);
            goto ota_end;
        }
    }

    // Publish status
    esp_mqtt_client_publish(mqtt_client, MQTT_SYSTEM_OUTPUT_TOPIC, 
                           "{\"status\":\"ota_started\"}", 0, 1, 0);

    int retry_count = 0;
    bool ota_success = false;

    while (retry_count < OTA_MAX_RETRIES && !ota_success) {
        if (retry_count > 0) {
            ESP_LOGI(TAG, "OTA retry attempt %d/%d", retry_count + 1, OTA_MAX_RETRIES);
            char retry_msg[128];
            snprintf(retry_msg, sizeof(retry_msg), 
                    "{\"status\":\"ota_retry\",\"attempt\":%d}", retry_count + 1);
            esp_mqtt_client_publish(mqtt_client, MQTT_SYSTEM_OUTPUT_TOPIC, retry_msg, 0, 1, 0);
            vTaskDelay(pdMS_TO_TICKS(OTA_RETRY_DELAY));
        }

        // Enhanced HTTP client configuration
        esp_http_client_config_t config = {
            .url = url,
            .event_handler = ota_http_event_handler,
            .timeout_ms = 120000,  // Increased timeout to 2 minutes
            .buffer_size = OTA_BUFFER_SIZE,
            .buffer_size_tx = OTA_BUFFER_SIZE,
            .keep_alive_enable = true,
            .keep_alive_idle = 5,
            .keep_alive_interval = 5,
            .keep_alive_count = 3,
        };

        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (client == NULL) {
            ESP_LOGE(TAG, "Failed to initialize HTTP connection");
            retry_count++;
            continue;
        }

        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to open HTTP connection: %s", esp_err_to_name(err));
            esp_http_client_cleanup(client);
            retry_count++;
            continue;
        }

        int content_length = esp_http_client_fetch_headers(client);
        if (content_length < 0) {
            ESP_LOGE(TAG, "Failed to fetch headers");
            esp_http_client_cleanup(client);
            retry_count++;
            continue;
        }

        ESP_LOGI(TAG, "Content-Length: %d bytes", content_length);

        const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
        if (update_partition == NULL) {
            ESP_LOGE(TAG, "Failed to find update partition");
            esp_http_client_cleanup(client);
            esp_mqtt_client_publish(mqtt_client, MQTT_SYSTEM_OUTPUT_TOPIC, 
                                   "{\"status\":\"ota_failed\",\"error\":\"no_update_partition\"}", 0, 1, 0);
            goto ota_end;
        }

        ESP_LOGI(TAG, "Writing to partition subtype %d at offset 0x%lx, size: %lu",
                 update_partition->subtype, update_partition->address, update_partition->size);

        // Check if partition is large enough
        if (content_length > 0 && (size_t)content_length > update_partition->size) {
            ESP_LOGE(TAG, "Firmware size (%d) exceeds partition size (%lu)", 
                     content_length, update_partition->size);
            esp_http_client_cleanup(client);
            esp_mqtt_client_publish(mqtt_client, MQTT_SYSTEM_OUTPUT_TOPIC, 
                                   "{\"status\":\"ota_failed\",\"error\":\"firmware_too_large\"}", 0, 1, 0);
            goto ota_end;
        }

        esp_ota_handle_t update_handle = 0;
        err = esp_ota_begin(update_partition, OTA_SIZE_UNKNOWN, &update_handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
            esp_http_client_cleanup(client);
            retry_count++;
            continue;
        }

        int data_read;
        char ota_write_data[OTA_BUFFER_SIZE];
        int total_bytes = 0;
        int last_progress_report = 0;
        bool download_success = true;
        
        while ((data_read = esp_http_client_read(client, ota_write_data, OTA_BUFFER_SIZE)) > 0) {
            err = esp_ota_write(update_handle, (const void *)ota_write_data, data_read);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
                download_success = false;
                break;
            }
            total_bytes += data_read;
            
            // Publish progress every 64KB
            if (total_bytes - last_progress_report >= 65536) {
                char progress_msg[128];
                int progress_percent = content_length > 0 ? (total_bytes * 100) / content_length : 0;
                snprintf(progress_msg, sizeof(progress_msg), 
                        "{\"status\":\"ota_progress\",\"bytes\":%d,\"percent\":%d}", 
                        total_bytes, progress_percent);
                esp_mqtt_client_publish(mqtt_client, MQTT_SYSTEM_OUTPUT_TOPIC, progress_msg, 0, 1, 0);
                last_progress_report = total_bytes;
            }
            
            // Watchdog reset
            vTaskDelay(pdMS_TO_TICKS(1));
        }

        if (data_read < 0) {
            ESP_LOGE(TAG, "Error: HTTP data read error, errno: %d", errno);
            download_success = false;
        }

        if (!download_success) {
            esp_ota_end(update_handle);
            esp_http_client_cleanup(client);
            retry_count++;
            continue;
        }

        // Validate downloaded size
        if (content_length > 0 && total_bytes != content_length) {
            ESP_LOGE(TAG, "Downloaded size (%d) doesn't match content length (%d)", 
                     total_bytes, content_length);
            esp_ota_end(update_handle);
            esp_http_client_cleanup(client);
            retry_count++;
            continue;
        }

        ESP_LOGI(TAG, "Total bytes downloaded: %d", total_bytes);

        err = esp_ota_end(update_handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
            esp_http_client_cleanup(client);
            retry_count++;
            continue;
        }

        err = esp_ota_set_boot_partition(update_partition);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
            esp_http_client_cleanup(client);
            retry_count++;
            continue;
        }

        ESP_LOGI(TAG, "OTA update successful, total bytes: %d", total_bytes);
        esp_http_client_cleanup(client);
        ota_success = true;
    }

    if (ota_success) {
        // Publish success and restart
        status_led_suspend();
        esp_mqtt_client_publish(mqtt_client, MQTT_SYSTEM_OUTPUT_TOPIC, 
                               "{\"status\":\"ota_success\",\"restarting\":true}", 0, 1, 0);
        vTaskDelay(pdMS_TO_TICKS(2000)); // Wait for message to be sent
        remember(INCIDENT_OTA_RESET, 0);
        ondroid_restart(RESTART_OTA);
    } else {
        // All retries failed
        ESP_LOGE(TAG, "OTA update failed after %d attempts", OTA_MAX_RETRIES);
        esp_mqtt_client_publish(mqtt_client, MQTT_SYSTEM_OUTPUT_TOPIC, 
                               "{\"status\":\"ota_failed\",\"error\":\"max_retries_exceeded\"}", 0, 1, 0);
    }

ota_end:
    ota_in_progress = false;
    mp_network_maintenance_end();
}

// OTA task wrapper
static void ota_task(void *pvParameter)
{
    char *url = (char *)pvParameter;
    perform_ota_update(url);
    free(url);
    vTaskDelete(NULL);
}

// WiFi event handler
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                              int32_t event_id, void *event_data)
{
    ESP_LOGI(TAG, "WiFi EVENT type %s id %d", event_base, (int)event_id);
    TickType_t now = xTaskGetTickCount();

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (!s_recovery.recovery_state_initialized) {
            s_recovery.boot_tick = now;
            s_recovery.last_status_log_tick = now;
            s_recovery.last_disconnect_reason = -1;
            s_recovery.outage_start_ms = 0;
            s_recovery.recovery_level = 0;
            s_recovery.recovery_state_initialized = true;
            s_recovery.recovery_guard = false;
        }
        s_recovery.last_ip_tick = now;
        s_recovery.last_wifi_disconnect_tick = now;
        s_recovery.last_mqtt_disconnect_tick = now;
        s_recovery.got_ip_ms = 0;
        s_recovery.mqtt_connected_since_ms = 0;
        s_recovery.next_wifi_reconnect_tick = now;
        s_recovery.wifi_reconnect_attempt = 0;
        s_recovery.wifi_connected = false;
        s_recovery.mqtt_connected = false;
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disconn = (wifi_event_sta_disconnected_t *)event_data;
        s_recovery.wifi_connected = false;
        s_recovery.mqtt_connected = false;
        s_recovery.last_wifi_disconnect_tick = now;
        s_recovery.last_mqtt_disconnect_tick = now;
        s_recovery.got_ip_ms = 0;
        s_recovery.mqtt_connected_since_ms = 0;
        s_recovery.last_disconnect_reason = disconn ? disconn->reason : -1;
        remember(INCIDENT_WIFI_LOST, (uint16_t)s_recovery.last_disconnect_reason);
        recovery_note_degradation(1);
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);

        uint32_t idx = s_recovery.wifi_reconnect_attempt;
        if (idx >= WIFI_RECONNECT_BACKOFF_STEPS) {
            idx = WIFI_RECONNECT_BACKOFF_STEPS - 1;
        }
        uint32_t backoff_ms = WIFI_RECONNECT_BACKOFF_MS[idx];
        if (backoff_ms > WIFI_RECONNECT_BACKOFF_MAX_MS) {
            backoff_ms = WIFI_RECONNECT_BACKOFF_MAX_MS;
        }
        s_recovery.next_wifi_reconnect_tick = now + backoff_to_ticks(backoff_ms);
        s_recovery.wifi_reconnect_attempt++;

        ESP_LOGW(TAG, "WiFi disconnected, reason=%d, reconnect in %u ms (attempt=%u)",
                 disconn ? disconn->reason : -1,
                 (unsigned)backoff_ms,
                 (unsigned)s_recovery.wifi_reconnect_attempt);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        remember(INCIDENT_IP_READY, 0);
        ip_event_got_ip_t *event = (ip_event_got_ip_t *) event_data;
        ESP_LOGI(TAG, "got ip:" IPSTR " gateway:" IPSTR " mask:" IPSTR,
                 IP2STR(&event->ip_info.ip),
                 IP2STR(&event->ip_info.gw),
                 IP2STR(&event->ip_info.netmask));
        s_recovery.wifi_connected = true;
        s_recovery.last_ip_tick = now;
        s_recovery.got_ip_ms = monotonic_ms();
        s_recovery.last_wifi_disconnect_tick = now;
        s_recovery.wifi_reconnect_attempt = 0;
        s_recovery.next_wifi_reconnect_tick = now;
        s_recovery.recovery_guard = false;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

// MQTT event handler
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    ESP_LOGD(TAG, "Event dispatched from event loop base=%s, event_id=%ld", base, event_id);
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    esp_mqtt_client_handle_t client = event->client;
    int msg_id;
    
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        remember(INCIDENT_MQTT_READY, 0);
        ESP_LOGI(TAG, "MQTT_EVENT_CONNECTED");
        s_recovery.mqtt_connected = true;
        s_recovery.mqtt_connected_since_ms = monotonic_ms();
        s_recovery.last_mqtt_disconnect_tick = xTaskGetTickCount();
        s_recovery.recovery_guard = false;

        // Subscribe to topic
        msg_id = esp_mqtt_client_subscribe(client, MQTT_SYSTEM_INPUT_TOPIC, 1);
        ESP_LOGI(TAG, "sent subscribe to command topic, msg_id=%d", msg_id);

        // Request a fresh battery/charger sample. It drives the status LED and
        // is also one of the OTA health signals.
        set_measure_adc_flag(true);
        
        // Publish status
        char response[512];
        snprintf(response, sizeof(response),
                 "{\"type\":\"hello\",\"msg\":\"HAMK line robot firmware\","
                 "\"firmware_revision\":\"%s\",\"firmware_variant\":\"%s\","
                 "\"bluetooth\":%s,\"calibration_protocol\":1,\"wifi_protocol\":1,\"stop_protocol\":1,\"boot_id\":\"%s\",\"stop_request_id\":\"%s\"}",
                 MICROPY_GIT_HASH, FIRMWARE_VARIANT, FIRMWARE_BLUETOOTH_JSON, control_boot_id, control_stop_receipt);
        msg_id = esp_mqtt_client_publish(client, MQTT_SYSTEM_OUTPUT_TOPIC, response, 0, 1, 0);
        ESP_LOGI(TAG, "sent status publish, msg_id=%d", msg_id);
        break;
        
    case MQTT_EVENT_DISCONNECTED:
        remember(INCIDENT_MQTT_LOST, 0);
        ESP_LOGI(TAG, "MQTT_EVENT_DISCONNECTED");
        s_recovery.mqtt_connected = false;
        s_recovery.mqtt_connected_since_ms = 0;
        s_recovery.last_mqtt_disconnect_tick = xTaskGetTickCount();
        recovery_note_degradation(1);
        reset_all_partial_messages();
        break;

    case MQTT_EVENT_SUBSCRIBED:
        ESP_LOGI(TAG, "MQTT_EVENT_SUBSCRIBED, msg_id=%d", event->msg_id);
        break;
        
    case MQTT_EVENT_UNSUBSCRIBED:
        ESP_LOGI(TAG, "MQTT_EVENT_UNSUBSCRIBED, msg_id=%d", event->msg_id);
        break;
        
    case MQTT_EVENT_PUBLISHED:
        ESP_LOGI(TAG, "MQTT_EVENT_PUBLISHED, msg_id=%d", event->msg_id);
        break;
        
    case MQTT_EVENT_DATA: {
        ESP_LOGI(TAG, "MQTT_EVENT_DATA");
        if (event->retain) {
            ESP_LOGW(TAG, "Ignoring retained command");
            break;
        }

        partial_message_t *partial = find_partial_message(event->msg_id, event->topic, event->topic_len);
        const char *topic_ptr = event->topic;
        int topic_len = event->topic_len;
        const char *data_ptr = event->data;
        int data_len = event->data_len;
        bool should_process = true;
        partial_message_t *partial_to_release = NULL;
        bool is_multipart = event->total_data_len > event->data_len;

        if (is_multipart) {
            should_process = false;
            if (!partial && event->current_data_offset == 0) {
                partial = start_partial_message(event->msg_id, event->topic, event->topic_len, event->total_data_len);
                if (!partial) {
                    ESP_LOGE(TAG, "Failed to start multipart MQTT message (msg_id=%d)", event->msg_id);
                    goto mqtt_event_data_end;
                }
                ESP_LOGI(TAG, "Receiving multipart MQTT message (msg_id=%d, total=%d)", event->msg_id, event->total_data_len);
            } else if (!partial) {
                ESP_LOGW(TAG, "Received MQTT multipart fragment without context (msg_id=%d, offset=%d)", event->msg_id, event->current_data_offset);
                goto mqtt_event_data_end;
            }

            if (!partial->topic && event->topic && event->topic_len > 0) {
                char *topic_copy = malloc(event->topic_len + 1);
                if (!topic_copy) {
                    ESP_LOGE(TAG, "Failed to copy topic for multipart MQTT message");
                } else {
                    memcpy(topic_copy, event->topic, event->topic_len);
                    topic_copy[event->topic_len] = '\0';
                    partial->topic = topic_copy;
                    partial->topic_len = event->topic_len;
                }
            }

            size_t offset = event->current_data_offset;
            size_t chunk_len = event->data_len;
            if (offset + chunk_len > partial->total_len) {
                ESP_LOGE(TAG, "MQTT multipart fragment exceeds buffer (offset=%d len=%d total=%zu)", event->current_data_offset, event->data_len, partial->total_len);
                complete_partial_message(partial);
                goto mqtt_event_data_end;
            }

            memcpy(partial->buffer + offset, event->data, chunk_len);
            size_t new_received = offset + chunk_len;
            if (new_received > partial->received_len) {
                partial->received_len = new_received;
            }

            if (partial->received_len >= partial->total_len) {
                partial->buffer[partial->total_len] = '\0';
                topic_ptr = partial->topic;
                topic_len = (int)partial->topic_len;
                data_ptr = partial->buffer;
                data_len = partial->total_len;
                partial_to_release = partial;
                should_process = true;
                ESP_LOGI(TAG, "Completed multipart MQTT message (msg_id=%d, total=%zu)", partial->msg_id, partial->total_len);
            } else {
                goto mqtt_event_data_end;
            }
        }

        if (should_process) {
            if (!topic_ptr && partial && partial->topic) {
                topic_ptr = partial->topic;
                topic_len = (int)partial->topic_len;
            }
            process_incoming_mqtt_message(client, topic_ptr, topic_len, data_ptr, data_len);
        }

    mqtt_event_data_end:
        if (partial_to_release) {
            complete_partial_message(partial_to_release);
        }
        break;
    }
    case MQTT_EVENT_ERROR:
        ESP_LOGI(TAG, "MQTT_EVENT_ERROR");
        s_recovery.mqtt_connected = false;
        s_recovery.mqtt_connected_since_ms = 0;
        s_recovery.last_mqtt_disconnect_tick = xTaskGetTickCount();
        recovery_note_degradation(1);
        if (event->error_handle) {
            ESP_LOGE(TAG, "MQTT_EVENT_ERROR_TYPE=%d esp_tls_last_esp_err=0x%x tls_stack_err=0x%x sock_errno=%d connect_return_code=0x%x",
                     event->error_handle->error_type,
                     event->error_handle->esp_tls_last_esp_err,
                     event->error_handle->esp_tls_stack_err,
                     event->error_handle->esp_transport_sock_errno,
                     event->error_handle->connect_return_code);
        }
        log_broker_dns_resolution();
        reset_all_partial_messages();
        break;
        
    default:
        ESP_LOGI(TAG, "Other event id:%d", event->event_id);
        break;
    }
}

// WiFi initialization
static void wifi_init_sta()
{
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                    ESP_EVENT_ANY_ID,
                    &wifi_event_handler,
                    NULL,
                    &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                    IP_EVENT_STA_GOT_IP,
                    &wifi_event_handler,
                    NULL,
                    &instance_got_ip));

    char wssid[33] = {0};
    char wpass[65] = {0};
    
    ESP_ERROR_CHECK(get_string_setting("wifi_ssid", wssid, sizeof(wssid)));
    ESP_ERROR_CHECK(get_string_setting("wifi_pass", wpass, sizeof(wpass)));

    wifi_config_t wifi_config = {
       .sta = {
           .threshold = {
               .authmode = WIFI_AUTH_WPA2_PSK
           },
       },
    };

    // Copy the strings into the wifi_config structure
    strncpy((char*)wifi_config.sta.ssid, wssid, sizeof(wifi_config.sta.ssid));
    strncpy((char*)wifi_config.sta.password, wpass, sizeof(wifi_config.sta.password));
    
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "wifi_init_sta finished.");

    // Wait only briefly for initial connection; recovery logic continues in mqtt_task.
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                           WIFI_CONNECTED_BIT,
                                           pdFALSE,
                                           pdFALSE,
                                           pdMS_TO_TICKS(WIFI_INITIAL_CONNECT_WAIT_MS));

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "connected to configured WiFi");
    } else {
        ESP_LOGW(TAG, "Initial WiFi connect timed out after %d ms; continuing with recovery loop", WIFI_INITIAL_CONNECT_WAIT_MS);
    }
    memset(wpass, 0, sizeof(wpass));
}

// MQTT task running on core 1
void mqtt_task(void *pvParameter) {
    control_boot_init();
    esp_reset_reason_t reset_reason = esp_reset_reason();
    portENTER_CRITICAL(&history_lock);
    uint8_t source = restart_source(restart_cookie, reset_reason == ESP_RST_SW);
    restart_cookie = 0;
    incident_begin(&history, reset_reason == ESP_RST_POWERON || reset_reason == ESP_RST_BROWNOUT,
        reset_reason, source);
    history_ready = true;
    portEXIT_CRITICAL(&history_lock);
    ESP_LOGI(TAG, "Starting MQTT task on core %d", xPortGetCoreID());

    const esp_partition_t *running = esp_ota_get_running_partition();
    ESP_LOGI(TAG, "Running partition: %s at 0x%lx", running->label, running->address);

    // A newly booted OTA image remains rollback-capable until its external
    // communication and battery telemetry have proven healthy.
    esp_ota_img_states_t ota_state;
    if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        ESP_LOGI(TAG, "Current OTA state: %d", ota_state);
        if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            ota_pending_verification = true;
            ota_battery_status_seen = false;
            ota_pending_since_ms = monotonic_ms();
            ESP_LOGI(TAG, "Pending OTA image: waiting for WiFi, MQTT and battery health checks");
        }
    }
    
    wifi_command_queue = xQueueCreate(4, sizeof(wifi_command_t));
    // Initialize WiFi
    wifi_init_sta();
    
    // Initialize MQTT client
    esp_mqtt_client_config_t mqtt_cfg = {};
    get_string_setting("broker_uri", s_broker_uri, sizeof(s_broker_uri));
    get_string_setting("mqtt_username", s_mqtt_username, sizeof(s_mqtt_username));
    get_string_setting("mqtt_password", s_mqtt_password, sizeof(s_mqtt_password));
    get_string_setting("client_id", s_client_id, sizeof(s_client_id));
    mqtt_cfg.broker.address.uri = s_broker_uri;
    mqtt_cfg.credentials.username = s_mqtt_username;
    mqtt_cfg.credentials.authentication.password = s_mqtt_password;
    configure_mqtt_tls(&mqtt_cfg);
    mqtt_cfg.credentials.client_id = s_client_id;
    
    char topic_system[MAX_STR_LEN];
    char topic_python[MAX_STR_LEN];
    get_string_setting("topic_system", topic_system, sizeof(topic_system));
    get_string_setting("topic_python", topic_python, sizeof(topic_python));
    snprintf(MQTT_PYTHON_OUTPUT_TOPIC, MAX_STR_LEN*2, "%s/output", topic_python);
    snprintf(MQTT_SYSTEM_OUTPUT_TOPIC, MAX_STR_LEN*2, "%s/output", topic_system);
    snprintf(MQTT_SYSTEM_INPUT_TOPIC, MAX_STR_LEN*2, "%s/input", topic_system);
    
    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(mqtt_client, (esp_mqtt_event_id_t)ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(mqtt_client);
    
    init_watchdog();
    // Initialize UART handler
    // uart_handler_init();
    
    char buffer[256];
    size_t received_len;
    
    while (1) {
        reset_watchdog();

        TickType_t now = xTaskGetTickCount();
        recovery_reset_if_stable();
        log_recovery_timers(now);
        ota_health_check_tick();
        wifi_switch_tick();

        if (!s_recovery.wifi_connected && now >= s_recovery.next_wifi_reconnect_tick) {
            recovery_note_degradation(1);
            ESP_LOGI(TAG, "Recovery L1: WiFi reconnect attempt=%u", (unsigned)s_recovery.wifi_reconnect_attempt);
            esp_wifi_connect();
            uint32_t idx = s_recovery.wifi_reconnect_attempt;
            if (idx >= WIFI_RECONNECT_BACKOFF_STEPS) {
                idx = WIFI_RECONNECT_BACKOFF_STEPS - 1;
            }
            uint32_t backoff_ms = WIFI_RECONNECT_BACKOFF_MS[idx];
            if (backoff_ms > WIFI_RECONNECT_BACKOFF_MAX_MS) {
                backoff_ms = WIFI_RECONNECT_BACKOFF_MAX_MS;
            }
            s_recovery.next_wifi_reconnect_tick = now + backoff_to_ticks(backoff_ms);
            s_recovery.wifi_reconnect_attempt++;
        }

        if (!s_recovery.recovery_guard && !s_recovery.wifi_connected && elapsed_ms_since(s_recovery.last_ip_tick) >= WIFI_IP_RECOVERY_TIMEOUT_MS) {
            s_recovery.recovery_guard = true;
            s_recovery.last_recovery_action_tick = now;
            recovery_note_degradation(2);
            remember(INCIDENT_WIFI_RESTART, 0);
            ESP_LOGW(TAG, "Recovery L2: WiFi reinit after %u ms without IP", (unsigned)elapsed_ms_since(s_recovery.last_ip_tick));
            esp_wifi_disconnect();
            esp_wifi_stop();
            esp_wifi_start();
            esp_wifi_connect();
            s_recovery.wifi_reconnect_attempt = 0;
            s_recovery.next_wifi_reconnect_tick = now;
        }

        if (!s_recovery.recovery_guard && s_recovery.wifi_connected && !s_recovery.mqtt_connected && elapsed_ms_since(s_recovery.last_mqtt_disconnect_tick) >= MQTT_RECOVERY_TIMEOUT_MS) {
            s_recovery.recovery_guard = true;
            s_recovery.last_recovery_action_tick = now;
            recovery_note_degradation(3);
            remember(INCIDENT_MQTT_RESTART, 0);
            ESP_LOGW(TAG, "Recovery L3: MQTT client restart after %u ms disconnected", (unsigned)elapsed_ms_since(s_recovery.last_mqtt_disconnect_tick));
            restart_mqtt_client();
        }

        if (s_recovery.recovery_guard && elapsed_ms_since(s_recovery.last_recovery_action_tick) >= RECOVERY_GUARD_COOLDOWN_MS) {
            s_recovery.recovery_guard = false;
        }

#if ENABLE_OFFLINE_FALLBACK_RESTART
        if (s_recovery.outage_start_ms > 0) {
            uint64_t now_ms = monotonic_ms();
            uint64_t outage_elapsed_ms = now_ms - s_recovery.outage_start_ms;
            if (outage_elapsed_ms >= OFFLINE_RESTART_TIMEOUT_MS) {
                s_recovery.recovery_level = 4;
                ESP_LOGE(TAG, "Recovery L4: restarting device after %llu ms outage", (unsigned long long)outage_elapsed_ms);
                stop_motors_for_reset();
                remember(INCIDENT_OFFLINE_RESET, 0);
                ondroid_restart(RESTART_OFFLINE);
            }
        }
#endif
        // check watchdog
        //vTaskDelay(pdMS_TO_TICKS(15000));
        // Handle MQTT print stream
        received_len = xStreamBufferReceive(
            mqtt_print_stream,
            buffer,
            sizeof(buffer)-1,
            pdMS_TO_TICKS(10)
        );

        if (received_len > 3 && strncmp(buffer, "SYS", 3) == 0) {
            // Создаем буфер с учетом нуль-терминатора
            char bat[received_len - 3 + 1]; // +1 для '\0'
            strncpy(bat, buffer + 3, received_len - 3);
            bat[received_len - 3] = '\0'; // Явно добавляем нуль-терминатор
            note_system_telemetry(bat);
            
            printf("%s\n", bat);
            esp_mqtt_client_publish(
                mqtt_client,
                MQTT_SYSTEM_OUTPUT_TOPIC,
                bat,
                0, 1, 0
            );
            received_len = 0;
            continue;
        }

        if (received_len > 0) {
            buffer[received_len] = '\0';
            
            // Check for "non-empty" message
            for (size_t i = 0; i < received_len; i++) {
                if (buffer[i] > ' ' && buffer[i] != '\n' && buffer[i] != '\r') {
                    esp_mqtt_client_publish(
                        mqtt_client,
                        MQTT_PYTHON_OUTPUT_TOPIC,
                        buffer,
                        0, 1, 0
                    );
                    break; // Sent and exit check
                }
            }
        }
    }
}
