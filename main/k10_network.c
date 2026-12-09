#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include "nvs_flash.h"
#include "lauxlib.h"
#include "k10_network.h"

#define WIFI_UP BIT0
#define WIFI_DOWN BIT1
#define HTTP_LIMIT (64 * 1024)
#define MQTT_TOPIC_LIMIT 256
#define MQTT_BODY_LIMIT 2048
#define MQTT_QUEUE_DEPTH 4
#define MQTT_TYPE "k10.mqtt.client"

static SemaphoreHandle_t wifi_lock, ota_lock;
static EventGroupHandle_t wifi_events;
static esp_netif_t *station;
static bool wifi_started;
static esp_event_handler_instance_t wifi_handler, ip_handler;

void k10_network_init(void)
{
    wifi_lock = xSemaphoreCreateMutex();
    ota_lock = xSemaphoreCreateMutex();
}

static int failure(lua_State *L, const char *message)
{
    lua_pushnil(L);
    lua_pushstring(L, message);
    return 2;
}

static int status(lua_State *L, esp_err_t err)
{
    if (err != ESP_OK) return failure(L, esp_err_to_name(err));
    lua_pushboolean(L, 1);
    return 1;
}

static const char *c_string(lua_State *L, int arg, size_t max)
{
    size_t n;
    const char *s = luaL_checklstring(L, arg, &n);
    luaL_argcheck(L, n <= max && strlen(s) == n, arg, "invalid string length or NUL");
    return s;
}

static void net_event(void *unused, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupClearBits(wifi_events, WIFI_DOWN);
        xEventGroupSetBits(wifi_events, WIFI_UP);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(wifi_events, WIFI_UP);
        xEventGroupSetBits(wifi_events, WIFI_DOWN);
    }
}

/* Serialized by wifi_lock. Wi-Fi credentials stay in RAM; never erase NVS. */
static esp_err_t start_wifi(void)
{
    if (wifi_started) return ESP_OK;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;
    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    wifi_events = xEventGroupCreate();
    if (!wifi_events) return ESP_ERR_NO_MEM;
    station = esp_netif_create_default_wifi_sta();
    if (!station) {
        err = ESP_ERR_NO_MEM;
        goto fail_events;
    }
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) goto fail_netif;
    err = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                              net_event, NULL, &wifi_handler);
    if (err != ESP_OK) goto fail_driver;
    err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                              net_event, NULL, &ip_handler);
    if (err != ESP_OK) goto fail_wifi_handler;
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err == ESP_OK) {
        wifi_started = true;
        return ESP_OK;
    }
    esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_handler);
fail_wifi_handler:
    esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, wifi_handler);
fail_driver:
    esp_wifi_deinit();
fail_netif:
    esp_netif_destroy_default_wifi(station);
    station = NULL;
fail_events:
    vEventGroupDelete(wifi_events);
    wifi_events = NULL;
    return err;
}

static int wifi_connect(lua_State *L)
{
    const char *ssid = c_string(L, 1, 32);
    const char *password = lua_isnoneornil(L, 2) ? "" : c_string(L, 2, 64);
    lua_Integer timeout = luaL_optinteger(L, 3, 15000);
    luaL_argcheck(L, *ssid, 1, "SSID cannot be empty");
    luaL_argcheck(L, timeout >= 100 && timeout <= 60000, 3, "timeout must be 100-60000 ms");
    if (!wifi_lock || xSemaphoreTake(wifi_lock, 0) != pdTRUE)
        return failure(L, "Wi-Fi operation busy");
    esp_err_t err = start_wifi();
    EventBits_t result = 0;
    if (err == ESP_OK) {
        wifi_config_t config = {0};
        memcpy(config.sta.ssid, ssid, strlen(ssid));
        memcpy(config.sta.password, password, strlen(password));
        config.sta.threshold.authmode = *password ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        xEventGroupClearBits(wifi_events, WIFI_UP | WIFI_DOWN);
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            err = esp_wifi_disconnect();
            if (err == ESP_OK) {
                if (!(xEventGroupWaitBits(wifi_events, WIFI_DOWN, pdTRUE, pdFALSE,
                                          pdMS_TO_TICKS(2000)) & WIFI_DOWN)) err = ESP_ERR_TIMEOUT;
            }
        }
        if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_STA, &config);
        if (err == ESP_OK) err = esp_wifi_connect();
        if (err == ESP_OK) {
            result = xEventGroupWaitBits(wifi_events, WIFI_UP | WIFI_DOWN, pdFALSE, pdFALSE,
                                         pdMS_TO_TICKS(timeout));
            if (!(result & WIFI_UP)) esp_wifi_disconnect();
        }
    }
    xSemaphoreGive(wifi_lock);
    if (err != ESP_OK) return status(L, err);
    if (!(result & WIFI_UP)) return failure(L, result & WIFI_DOWN ? "Wi-Fi disconnected during connection" : "Wi-Fi DHCP timeout");
    return status(L, ESP_OK);
}

static int wifi_disconnect(lua_State *L)
{
    if (!wifi_lock || xSemaphoreTake(wifi_lock, 0) != pdTRUE)
        return failure(L, "Wi-Fi operation busy");
    esp_err_t err = wifi_started ? esp_wifi_disconnect() : ESP_OK;
    if (wifi_events) xEventGroupClearBits(wifi_events, WIFI_UP);
    xSemaphoreGive(wifi_lock);
    return status(L, err == ESP_ERR_WIFI_NOT_CONNECT ? ESP_OK : err);
}

static int wifi_status(lua_State *L)
{
    esp_netif_ip_info_t ip = {0};
    wifi_ap_record_t ap;
    if (!wifi_lock || xSemaphoreTake(wifi_lock, 0) != pdTRUE)
        return failure(L, "Wi-Fi operation busy");
    bool connected = wifi_started && (xEventGroupGetBits(wifi_events) & WIFI_UP) &&
                     esp_netif_get_ip_info(station, &ip) == ESP_OK && ip.ip.addr &&
                     esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    xSemaphoreGive(wifi_lock);
    lua_newtable(L);
    lua_pushboolean(L, connected);
    lua_setfield(L, -2, "connected");
    if (connected) {
        lua_pushfstring(L, "%d.%d.%d.%d", IP2STR(&ip.ip));
        lua_setfield(L, -2, "ip");
        lua_pushinteger(L, ap.rssi);
        lua_setfield(L, -2, "rssi");
        lua_pushstring(L, (const char *)ap.ssid);
        lua_setfield(L, -2, "ssid");
    }
    return 1;
}

static bool clock_ready(void)
{
    return time(NULL) >= (time_t)1735689600;
}

static int wifi_sync_time(lua_State *L)
{
    const char *server = lua_isnoneornil(L, 1) ? "pool.ntp.org" : c_string(L, 1, 253);
    lua_Integer timeout = luaL_optinteger(L, 2, 10000);
    luaL_argcheck(L, *server && timeout >= 100 && timeout <= 30000, 2, "invalid NTP timeout");
    if (!wifi_lock || xSemaphoreTake(wifi_lock, 0) != pdTRUE)
        return failure(L, "Wi-Fi operation busy");
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (wifi_started && (xEventGroupGetBits(wifi_events) & WIFI_UP)) {
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(server);
        err = esp_netif_sntp_init(&config);
        if (err == ESP_OK) {
            err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(timeout));
            esp_netif_sntp_deinit();
        }
    }
    xSemaphoreGive(wifi_lock);
    if (err == ESP_OK && !clock_ready()) return failure(L, "time synchronization did not set a usable clock");
    return status(L, err);
}

/* Helpers leave option strings anchored on the Lua stack until the call returns. */
static const char *string_option(lua_State *L, int options, const char *key, size_t max)
{
    if (!options) return NULL;
    lua_getfield(L, options, key);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        return NULL;
    }
    return c_string(L, -1, max);
}

static int http_request(lua_State *L)
{
    const char *url = c_string(L, 1, 2048);
    bool secure = !strncmp(url, "https://", 8);
    luaL_argcheck(L, secure || !strncmp(url, "http://", 7), 1, "expected http:// or https://");
    int options = lua_isnoneornil(L, 2) ? 0 : 2;
    if (secure && !clock_ready()) return failure(L, "TLS requires Wi-Fi time sync");
    if (options) luaL_checktype(L, options, LUA_TTABLE);
    const char *method = string_option(L, options, "method", 8);
    const char *ca = string_option(L, options, "ca", 16384);
    const char *type = string_option(L, options, "content_type", 128);
    if (type && strpbrk(type, "\r\n")) return failure(L, "invalid Content-Type");
    const char *body = NULL;
    size_t body_len = 0;
    esp_http_client_method_t verb = HTTP_METHOD_GET;
    if (method && strcmp(method, "GET")) {
        if (!strcmp(method, "POST")) verb = HTTP_METHOD_POST;
        else if (!strcmp(method, "PUT")) verb = HTTP_METHOD_PUT;
        else if (!strcmp(method, "DELETE")) verb = HTTP_METHOD_DELETE;
        else return failure(L, "HTTP method must be GET, POST, PUT, or DELETE");
    }
    if (options) {
        lua_getfield(L, options, "body");
        if (!lua_isnil(L, -1)) body = luaL_checklstring(L, -1, &body_len);
        if (body_len > HTTP_LIMIT) return failure(L, "HTTP request body exceeds 65536 bytes");
    }
    esp_http_client_config_t cfg = {
        .url = url, .method = verb, .timeout_ms = 8000,
        .disable_auto_redirect = true,
        .cert_pem = secure ? ca : NULL,
        .crt_bundle_attach = secure && !ca ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return failure(L, "cannot initialize HTTP client");
    esp_err_t err = type ? esp_http_client_set_header(client, "Content-Type", type) : ESP_OK;
    if (err == ESP_OK) err = esp_http_client_open(client, body_len);
    size_t sent = 0;
    while (err == ESP_OK && sent < body_len) {
        int n = esp_http_client_write(client, body + sent, body_len - sent);
        if (n <= 0) err = ESP_FAIL;
        else sent += n;
    }
    int code = 0;
    const char *error = NULL;
    if (err == ESP_OK) {
        int64_t declared = esp_http_client_fetch_headers(client);
        code = esp_http_client_get_status_code(client);
        if (declared < 0 || !code) err = ESP_FAIL;
        else if (declared > HTTP_LIMIT) error = "HTTP response exceeds 65536 bytes";
    }
    char *data = NULL;
    size_t size = 0, capacity = 0;
    int64_t deadline = esp_timer_get_time() + 15000000;
    char chunk[1024];
    while (err == ESP_OK && !error) {
        if (esp_timer_get_time() >= deadline) { err = ESP_ERR_TIMEOUT; break; }
        int n = esp_http_client_read(client, chunk, sizeof(chunk));
        if (n < 0) { err = ESP_FAIL; break; }
        if (!n) {
            if (!esp_http_client_is_complete_data_received(client)) err = ESP_ERR_INVALID_SIZE;
            break;
        }
        if ((size_t)n > HTTP_LIMIT - size) {
            error = "HTTP response exceeds 65536 bytes";
            break;
        }
        if (size + n > capacity) {
            size_t cap = capacity ? capacity : sizeof(chunk);
            while (cap < size + n) cap *= 2;
            char *p = realloc(data, cap);
            if (!p) { err = ESP_ERR_NO_MEM; break; }
            data = p;
            capacity = cap;
        }
        memcpy(data + size, chunk, n);
        size += n;
    }
    esp_http_client_cleanup(client);
    if (error || err != ESP_OK) {
        free(data);
        return error ? failure(L, error) : status(L, err);
    }
    lua_pushinteger(L, code);
    lua_pushlstring(L, data ? data : "", size);
    free(data);
    return 2;
}

typedef struct {
    size_t topic_len, len;
    char topic[MQTT_TOPIC_LIMIT];
    char body[MQTT_BODY_LIMIT];
} mqtt_message_t;

typedef struct {
    esp_mqtt_client_handle_t client;
    QueueHandle_t queue;
    atomic_bool connected;
    atomic_uint dropped;
    mqtt_message_t incoming;
    size_t received;
    bool accepting;
} mqtt_t;

static void mqtt_event(void *arg, esp_event_base_t base, int32_t which, void *data)
{
    mqtt_t *m = arg;
    esp_mqtt_event_handle_t event = data;
    if (which == MQTT_EVENT_CONNECTED) atomic_store(&m->connected, true);
    if (which == MQTT_EVENT_DISCONNECTED || which == MQTT_EVENT_ERROR) {
        atomic_store(&m->connected, false);
        m->accepting = false;
    }
    if (which != MQTT_EVENT_DATA) return;
    if (event->current_data_offset == 0) {
        m->received = 0;
        m->accepting = event->topic_len > 0 && event->topic_len <= MQTT_TOPIC_LIMIT &&
                       event->total_data_len >= 0 && event->total_data_len <= MQTT_BODY_LIMIT;
        if (!m->accepting) {
            atomic_fetch_add(&m->dropped, 1);
            return;
        }
        m->incoming.topic_len = event->topic_len;
        m->incoming.len = event->total_data_len;
        memcpy(m->incoming.topic, event->topic, event->topic_len);
    }
    if (!m->accepting) return;
    if (event->current_data_offset != m->received || event->data_len < 0 ||
        event->data_len > m->incoming.len - m->received) {
        m->accepting = false;
        atomic_fetch_add(&m->dropped, 1);
        return;
    }
    if (event->data_len) memcpy(m->incoming.body + m->received, event->data, event->data_len);
    m->received += event->data_len;
    if (m->received == m->incoming.len) {
        m->accepting = false;
        if (xQueueSend(m->queue, &m->incoming, 0) != pdTRUE) atomic_fetch_add(&m->dropped, 1);
    }
}

static mqtt_t *mqtt_handle(lua_State *L)
{
    return luaL_checkudata(L, 1, MQTT_TYPE);
}

static void mqtt_release(mqtt_t *m)
{
    if (m->client) {
        esp_mqtt_client_destroy(m->client);
        m->client = NULL;
    }
    if (m->queue) {
        vQueueDelete(m->queue);
        m->queue = NULL;
    }
    atomic_store(&m->connected, false);
}

static int mqtt_close(lua_State *L)
{
    mqtt_release(mqtt_handle(L));
    return 0;
}

static int mqtt_connect(lua_State *L)
{
    const char *uri = c_string(L, 1, 1024);
    bool secure = !strncmp(uri, "mqtts://", 8);
    luaL_argcheck(L, secure || !strncmp(uri, "mqtt://", 7), 1, "expected mqtt:// or mqtts://");
    if (secure && !clock_ready()) return failure(L, "TLS requires Wi-Fi time sync");
    int options = lua_isnoneornil(L, 2) ? 0 : 2;
    if (options) luaL_checktype(L, options, LUA_TTABLE);
    const char *user = string_option(L, options, "username", 256);
    const char *password = string_option(L, options, "password", 256);
    const char *client_id = string_option(L, options, "client_id", 128);
    const char *ca = string_option(L, options, "ca", 16384);
    mqtt_t *m = lua_newuserdatauv(L, sizeof(*m), 1);
    if (ca) {
        lua_pushvalue(L, -2);
        lua_setiuservalue(L, -2, 1); /* ESP-MQTT borrows the CA buffer. */
    }
    memset(m, 0, sizeof(*m));
    atomic_init(&m->connected, false);
    atomic_init(&m->dropped, 0);
    luaL_setmetatable(L, MQTT_TYPE);
    m->queue = xQueueCreate(MQTT_QUEUE_DEPTH, sizeof(mqtt_message_t));
    if (!m->queue) return failure(L, "cannot allocate MQTT queue");
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = uri,
        .broker.verification.certificate = secure ? ca : NULL,
        .broker.verification.crt_bundle_attach = secure && !ca ? esp_crt_bundle_attach : NULL,
        .credentials.username = user,
        .credentials.authentication.password = password,
        .credentials.client_id = client_id,
        .network.timeout_ms = 5000,
        .outbox.limit = 8192,
    };
    m->client = esp_mqtt_client_init(&cfg);
    if (!m->client) {
        mqtt_release(m);
        return failure(L, "cannot initialize MQTT client");
    }
    esp_err_t err = esp_mqtt_client_register_event(m->client, ESP_EVENT_ANY_ID, mqtt_event, m);
    if (err == ESP_OK) err = esp_mqtt_client_start(m->client);
    if (err != ESP_OK) {
        mqtt_release(m);
        return status(L, err);
    }
    return 1;
}

static int mqtt_connected(lua_State *L)
{
    lua_pushboolean(L, atomic_load(&mqtt_handle(L)->connected));
    return 1;
}

static int mqtt_dropped(lua_State *L)
{
    lua_pushinteger(L, atomic_load(&mqtt_handle(L)->dropped));
    return 1;
}

static int qos_arg(lua_State *L, int index)
{
    lua_Integer qos = luaL_optinteger(L, index, 0);
    luaL_argcheck(L, qos >= 0 && qos <= 2, index, "QoS must be 0, 1 or 2");
    return qos;
}

static int mqtt_publish(lua_State *L)
{
    mqtt_t *m = mqtt_handle(L);
    const char *topic = c_string(L, 2, MQTT_TOPIC_LIMIT);
    size_t n;
    const char *payload = luaL_checklstring(L, 3, &n);
    int qos = qos_arg(L, 4);
    luaL_argcheck(L, *topic && n <= MQTT_BODY_LIMIT, 3, "empty topic or payload exceeds 2048 bytes");
    if (!atomic_load(&m->connected)) return failure(L, "MQTT not connected");
    int mid = esp_mqtt_client_enqueue(m->client, topic, payload, n, qos, lua_toboolean(L, 5), true);
    if (mid < 0) return failure(L, "MQTT publish queue rejected message");
    lua_pushinteger(L, mid);
    return 1;
}

static int mqtt_subscribe(lua_State *L)
{
    mqtt_t *m = mqtt_handle(L);
    const char *topic = c_string(L, 2, MQTT_TOPIC_LIMIT);
    int qos = qos_arg(L, 3);
    if (!atomic_load(&m->connected)) return failure(L, "MQTT not connected");
    int mid = esp_mqtt_client_subscribe_single(m->client, topic, qos);
    if (mid < 0) return failure(L, "MQTT subscribe failed");
    lua_pushinteger(L, mid);
    return 1;
}

static int mqtt_poll(lua_State *L)
{
    mqtt_t *m = mqtt_handle(L);
    if (!m->queue) return failure(L, "MQTT client closed");
    lua_Integer timeout = luaL_optinteger(L, 2, 0);
    luaL_argcheck(L, timeout >= 0 && timeout <= 10000, 2, "timeout must be 0-10000 ms");
    mqtt_message_t *msg = lua_newuserdatauv(L, sizeof(*msg), 0);
    if (xQueueReceive(m->queue, msg, pdMS_TO_TICKS(timeout)) != pdTRUE) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushlstring(L, msg->topic, msg->topic_len);
    lua_pushlstring(L, msg->body, msg->len);
    return 2;
}

static int ota_info(lua_State *L)
{
    const esp_partition_t *current = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    esp_ota_img_states_t state;
    lua_newtable(L);
    lua_pushstring(L, esp_app_get_description()->version);
    lua_setfield(L, -2, "version");
    lua_pushstring(L, current ? current->label : "");
    lua_setfield(L, -2, "running");
    if (next) {
        lua_pushstring(L, next->label);
        lua_setfield(L, -2, "next");
    }
    lua_pushboolean(L, current && esp_ota_get_state_partition(current, &state) == ESP_OK &&
                    state == ESP_OTA_IMG_PENDING_VERIFY);
    lua_setfield(L, -2, "pending_verify");
    return 1;
}

static esp_err_t download_update(const char *url, const char *ca)
{
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    if (!slot) return ESP_ERR_NOT_FOUND;
    const esp_http_client_config_t cfg = {
        .url = url, .timeout_ms = 12000, .buffer_size = 4096,
        .disable_auto_redirect = true,
        .cert_pem = ca, .crt_bundle_attach = !ca ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_ERR_NO_MEM;
    esp_ota_handle_t ota = 0;
    bool started = false;
    esp_err_t err = esp_http_client_open(client, 0);
    int64_t declared = -1;
    if (err == ESP_OK) {
        declared = esp_http_client_fetch_headers(client);
        if (declared < 0 || esp_http_client_get_status_code(client) != 200) err = ESP_FAIL;
        else if (declared > slot->size) err = ESP_ERR_INVALID_SIZE;
    }
    if (err == ESP_OK) {
        /* Erase as data arrives instead of stalling TLS for a whole-slot erase. */
        err = esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &ota);
        started = err == ESP_OK;
    }
    char *buf = NULL;
    if (err == ESP_OK && !(buf = malloc(4096))) err = ESP_ERR_NO_MEM;
    size_t used = 0;
    int64_t deadline = esp_timer_get_time() + 240000000;
    while (err == ESP_OK) {
        if (esp_timer_get_time() >= deadline) { err = ESP_ERR_TIMEOUT; break; }
        int n = esp_http_client_read(client, buf, 4096);
        /* A temporary read timeout does not invalidate an ongoing download. */
        if (n == -ESP_ERR_HTTP_EAGAIN) continue;
        if (n < 0) { err = ESP_FAIL; break; }
        if (!n) break;
        if ((size_t)n > slot->size - used) { err = ESP_ERR_INVALID_SIZE; break; }
        err = esp_ota_write(ota, buf, n);
        used += n;
    }
    free(buf);
    if (err == ESP_OK && (!used || !esp_http_client_is_complete_data_received(client) ||
                          (declared > 0 && (size_t)declared != used))) err = ESP_ERR_INVALID_SIZE;
    esp_http_client_cleanup(client);
    if (err != ESP_OK) {
        if (started) esp_ota_abort(ota);
        return err;
    }
    err = esp_ota_end(ota); /* Validates the ESP-IDF application image. */
    if (err != ESP_OK) return err;
    esp_app_desc_t app;
    err = esp_ota_get_partition_description(slot, &app);
    if (err != ESP_OK) return err;
    if (strncmp(app.project_name, esp_app_get_description()->project_name,
                sizeof(app.project_name))) return ESP_ERR_INVALID_ARG;
    return esp_ota_set_boot_partition(slot);
}

static int ota_update(lua_State *L)
{
    const char *url = c_string(L, 1, 2048);
    const char *ca = lua_isnoneornil(L, 2) ? NULL : c_string(L, 2, 16384);
    luaL_argcheck(L, !strncmp(url, "https://", 8), 1, "OTA requires HTTPS");
    if (!clock_ready()) return failure(L, "TLS requires Wi-Fi time sync");
    if (!esp_ota_get_next_update_partition(NULL)) return failure(L, "missing inactive OTA slot");
    if (!ota_lock || xSemaphoreTake(ota_lock, 0) != pdTRUE) return failure(L, "OTA operation busy");
    esp_err_t err = download_update(url, ca);
    xSemaphoreGive(ota_lock);
    return status(L, err);
}

static int ota_confirm(lua_State *L)
{
    const esp_partition_t *current = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (!current || esp_ota_get_state_partition(current, &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) return failure(L, "no OTA image awaiting verification");
    return status(L, esp_ota_mark_app_valid_cancel_rollback());
}

static int ota_reboot(lua_State *L)
{
    esp_restart();
    return 0;
}

static const luaL_Reg wifi_api[] = {
    {"connect", wifi_connect}, {"disconnect", wifi_disconnect}, {"status", wifi_status},
    {"sync_time", wifi_sync_time}, {NULL, NULL}
};
static const luaL_Reg http_api[] = {
    {"request", http_request}, {NULL, NULL}
};
static const luaL_Reg mqtt_api[] = {
    {"connect", mqtt_connect}, {NULL, NULL}
};
static const luaL_Reg mqtt_methods[] = {
    {"close", mqtt_close}, {"connected", mqtt_connected}, {"dropped", mqtt_dropped},
    {"publish", mqtt_publish}, {"subscribe", mqtt_subscribe}, {"poll", mqtt_poll}, {NULL, NULL}
};
static const luaL_Reg ota_api[] = {
    {"info", ota_info}, {"update", ota_update}, {"confirm", ota_confirm}, {"reboot", ota_reboot}, {NULL, NULL}
};

void k10_register_network(lua_State *L, int table)
{
    table = lua_absindex(L, table);
    if (luaL_newmetatable(L, MQTT_TYPE)) {
        lua_pushcfunction(L, mqtt_close);
        lua_setfield(L, -2, "__gc");
        luaL_newlib(L, mqtt_methods);
        lua_setfield(L, -2, "__index");
    }
    lua_pop(L, 1);
    luaL_newlib(L, wifi_api);
    lua_setfield(L, table, "wifi");
    luaL_newlib(L, http_api);
    lua_setfield(L, table, "http");
    luaL_newlib(L, mqtt_api);
    lua_setfield(L, table, "mqtt");
    luaL_newlib(L, ota_api);
    lua_setfield(L, table, "ota");
}
