/*
    This file is part of the OSVentilationIDF project.

    Copyright (C) 2023-2026 Peter Lourens
*/

/**
 * @file http_functions.c
 * @brief Embedded HTTP and WebSocket server handlers for the firmware UI.
 *
 * This module serves embedded web assets, handles configuration POSTs, and
 * provides WebSocket support for status and control commands.
 */

#include "http_functions.h"
#include "hardware_caps.h"
#include "itho_remote.h"
#include "task_cc1101.h"
#include "task_uart_sender.h"
#include "http_api.h"

#include <stdarg.h>

static const char *TAG = "http_functions";

extern const char pure_min_css_start[] asm("_binary_pure_min_css_start");
extern const char pure_min_css_end[] asm("_binary_pure_min_css_end");

extern const char styles_css_start[] asm("_binary_styles_css_start");
extern const char styles_css_end[] asm("_binary_styles_css_end");

extern const char ui_js_start[] asm("_binary_ui_js_start");
extern const char ui_js_end[] asm("_binary_ui_js_end");

extern const char send_json_ws_js_start[] asm("_binary_send_json_ws_js_start");
extern const char send_json_ws_js_end[] asm("_binary_send_json_ws_js_end");

extern const uint8_t favicon_ico_start[] asm("_binary_favicon_ico_start");
extern const uint8_t favicon_ico_end[] asm("_binary_favicon_ico_end");

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

extern const char sensor_config_html_start[] asm("_binary_sensor_config_html_start");
extern const char sensor_config_html_end[] asm("_binary_sensor_config_html_end");

extern const char config_html_start[] asm("_binary_config_html_start");
extern const char config_html_end[] asm("_binary_config_html_end");

extern const char statemachine_html_start[] asm("_binary_statemachine_html_start");
extern const char statemachine_html_end[] asm("_binary_statemachine_html_end");

extern const char valvecontrol_html_start[] asm("_binary_valvecontrol_html_start");
extern const char valvecontrol_html_end[] asm("_binary_valvecontrol_html_end");

extern const char webserial_html_start[] asm("_binary_webserial_html_start");
extern const char webserial_html_end[] asm("_binary_webserial_html_end");

extern const char rf_control_html_start[] asm("_binary_rf_control_html_start");
extern const char rf_control_html_end[] asm("_binary_rf_control_html_end");

extern const char stats_html_start[] asm("_binary_stats_html_start");
extern const char stats_html_end[] asm("_binary_stats_html_end");

extern const char reboot_html_start[] asm("_binary_reboot_html_start");
extern const char reboot_html_end[] asm("_binary_reboot_html_end");

/**
 * @brief HTTP GET handler for the embedded pure_min.css asset.
 */
static esp_err_t pure_min_css_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/css");
    size_t len = pure_min_css_end - pure_min_css_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, pure_min_css_start, len);
}

/**
 * @brief HTTP GET handler for the embedded styles.css asset.
 */
static esp_err_t styles_css_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/css");
    size_t len = styles_css_end - styles_css_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, styles_css_start, len);
}

/**
 * @brief HTTP GET handler for the embedded ui.js asset.
 */
static esp_err_t ui_js_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/javascript");
    size_t len = ui_js_end - ui_js_start - 1;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, ui_js_start, len);
}

/**
 * @brief HTTP GET handler for the embedded send_json_ws.js asset.
 */
static esp_err_t send_json_ws_js_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/javascript");
    size_t len = send_json_ws_js_end - send_json_ws_js_start - 1;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, send_json_ws_js_start, len);
}

/**
 * @brief HTTP GET handler for the embedded favicon.ico asset.
 */
static esp_err_t favicon_ico_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "image/x-icon");
    size_t len = favicon_ico_end - favicon_ico_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, (const char *)favicon_ico_start, len);
}

/**
 * @brief HTTP GET handler for the embedded index.html page.
 */
static esp_err_t index_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    size_t len = index_html_end - index_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, index_html_start, len);
}

/**
 * @brief HTTP GET handler for the embedded sensor_config.html page.
 */
static esp_err_t sensor_config_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    size_t len = sensor_config_html_end - sensor_config_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, sensor_config_html_start, len);
}

/**
 * @brief HTTP GET handler for the embedded config.html page.
 */
static esp_err_t config_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    size_t len = config_html_end - config_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, config_html_start, len);
}

/**
 * @brief HTTP GET handler for the embedded statemachine.html page.
 */
static esp_err_t statemachine_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    size_t len = statemachine_html_end - statemachine_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, statemachine_html_start, len);
}

/**
 * @brief HTTP GET handler for the embedded valvecontrol.html page.
 */
static esp_err_t valvecontrol_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    size_t len = valvecontrol_html_end - valvecontrol_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, valvecontrol_html_start, len);
}

/**
 * @brief HTTP GET handler for the embedded webserial.html page.
 */
static esp_err_t webserial_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    size_t len = webserial_html_end - webserial_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, webserial_html_start, len);
}

static esp_err_t rf_control_get_handler(httpd_req_t *req)
{
    if (!hw.has_cc1101)
    {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "RF control requires hardware revision 5");
    }

    httpd_resp_set_type(req, "text/html");
    size_t len = rf_control_html_end - rf_control_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, rf_control_html_start, len);
}

static esp_err_t send_rf_result(httpd_req_t *req, const char *action,
                                bool accepted, const char *message)
{
    char response[160];
    int response_length = snprintf(response, sizeof(response), "{\"type\":\"rf_command\",\"action\":\"%s\","
                                                               "\"accepted\":%s,\"message\":\"%s\"}",
                                   action, accepted ? "true" : "false", message);
    if (response_length < 0 || (size_t)response_length >= sizeof(response))
    {
        LOGE(TAG, "Failed to format RF command response");
        return ESP_FAIL;
    }

    httpd_ws_frame_t frame = {
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)response,
        .len = (size_t)response_length,
    };
    esp_err_t err = httpd_ws_send_frame(req, &frame);
    if (err != ESP_OK)
    {
        LOGW(TAG, "Failed to send RF command response: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t send_hardware_capabilities(httpd_req_t *req)
{
    const char *available = hw.has_cc1101 ? "true" : "false";
    char response[96];
    int response_length = snprintf(response, sizeof(response),
                                   "{\"type\":\"hardware_capabilities\","
                                   "\"rf_control_available\":%s}",
                                   available);
    if (response_length < 0 || (size_t)response_length >= sizeof(response))
    {
        LOGE(TAG, "Failed to format hardware capabilities response");
        return ESP_FAIL;
    }

    httpd_ws_frame_t frame = {
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)response,
        .len = (size_t)response_length,
    };
    esp_err_t err = httpd_ws_send_frame(req, &frame);
    if (err != ESP_OK)
    {
        LOGW(TAG, "Failed to send hardware capabilities: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t send_rf_command_result(httpd_req_t *req, const char *action, esp_err_t result)
{
    return send_rf_result(req, action, result == ESP_OK, result == ESP_OK ? "queued" : esp_err_to_name(result));
}

static esp_err_t send_rf_protocol_status(httpd_req_t *req)
{
    const char *protocol = itho_remote_get_protocol() == ITHO_RF_PROTOCOL_OLD ? "old" : "new";
    char response[80];
    int response_length = snprintf(response, sizeof(response),
                                   "{\"type\":\"rf_protocol\",\"protocol\":\"%s\"}",
                                   protocol);
    if (response_length < 0 || (size_t)response_length >= sizeof(response))
    {
        LOGE(TAG, "Failed to format RF protocol status response");
        return ESP_FAIL;
    }

    httpd_ws_frame_t frame = {
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)response,
        .len = (size_t)response_length,
    };
    esp_err_t err = httpd_ws_send_frame(req, &frame);
    if (err != ESP_OK)
    {
        LOGW(TAG, "Failed to send RF protocol status: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t send_rf_join_status(httpd_req_t *req)
{
    const char *status;
    switch (itho_remote_get_join_status())
    {
    case ITHO_REMOTE_JOIN_STATUS_PENDING:
        status = "pending";
        break;
    case ITHO_REMOTE_JOIN_STATUS_JOINED:
        status = "joined";
        break;
    case ITHO_REMOTE_JOIN_STATUS_UNCONFIRMED:
        status = "unconfirmed";
        break;
    case ITHO_REMOTE_JOIN_STATUS_OLD_PROTOCOL_SENT:
        status = "old_protocol_sent";
        break;
    case ITHO_REMOTE_JOIN_STATUS_LEAVE_UNCONFIRMED:
        status = "leave_unconfirmed";
        break;
    case ITHO_REMOTE_JOIN_STATUS_UNKNOWN:
    default:
        status = "unknown";
        break;
    }

    char response[96];
    int response_length = snprintf(response, sizeof(response),
                                   "{\"type\":\"rf_join_status\",\"status\":\"%s\"}",
                                   status);
    if (response_length < 0 || (size_t)response_length >= sizeof(response))
    {
        LOGE(TAG, "Failed to format RF join status response");
        return ESP_FAIL;
    }

    httpd_ws_frame_t frame = {
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)response,
        .len = (size_t)response_length,
    };
    esp_err_t err = httpd_ws_send_frame(req, &frame);
    if (err != ESP_OK)
    {
        LOGW(TAG, "Failed to send RF join status: %s", esp_err_to_name(err));
    }
    return err;
}

static void set_rf_log_level(esp_log_level_t level)
{
    static const char *const tags[] = {"cc1101", "itho_remote", "task_cc1101"};
    for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); i++)
    {
        esp_log_level_set(tags[i], level);
    }
}

static void start_rf_debug_stream(void)
{
    esp_log_set_vprintf(websocket_log_output);
}

static void stop_rf_debug_stream(void)
{
    esp_log_set_vprintf(uart_log_vprintf);
}

/**
 * @brief HTTP GET handler for the embedded stats.html page.
 */
static esp_err_t stats_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    size_t len = stats_html_end - stats_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, stats_html_start, len);
}

/**
 * @brief WebSocket handler for handshake, incoming commands, and runtime data requests.
 */
static esp_err_t websocket_handler(httpd_req_t *req)
{
    httpd_ws_frame_t ws_pkt;
    uint8_t *buf = NULL;

    memset(&ws_pkt, 0, sizeof(httpd_ws_frame_t));

    // LOGD(TAG, "WS payload received: '%s' (req=%p)", (char *)ws_pkt.payload, (void *)req);

    if (req->method == HTTP_GET)
    {
        LOGD(TAG, "Handshake done, the new connection was opened");
        http_server = req->handle;
        net_mgr_notify_eth_activity(); // count handshake as activity
        return ESP_OK;
    }

    ws_pkt.type = HTTPD_WS_TYPE_TEXT;

    // Set max_len = 0 to get the frame len
    esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);

    if (ret != ESP_OK)
    {
        LOGW(TAG, "httpd_ws_recv_frame failed to get frame len with %d", ret);
        return ret;
    }

    if (ws_pkt.len)
    {
        buf = heap_caps_calloc(1, ws_pkt.len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf == NULL)
        {
            LOGE(TAG, "Failed to calloc memory for buf");
            return ESP_ERR_NO_MEM;
        }

        ws_pkt.payload = buf;

        // Set max_len = ws_pkt.len to get the frame payload
        ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
        if (ret != ESP_OK)
        {
            LOGW(TAG, "httpd_ws_recv_frame failed with %d", ret);
            free(buf);
            return ret;
        }

        if (strcmp((char *)ws_pkt.payload, "hardware_capabilities") == 0)
        {
            send_hardware_capabilities(req);
            free(buf);
            return ESP_OK;
        }

        if (!hw.has_cc1101 && strncmp((char *)ws_pkt.payload, "rf_", 3) == 0)
        {
            send_rf_result(req, "RF control", false, "requires hardware revision 5");
            free(buf);
            return ESP_OK;
        }

        if (strcmp((char *)ws_pkt.payload, "Start") == 0)
        {
            esp_log_set_vprintf(websocket_log_output);
            LOGD(TAG, "Redirecting console to websocket");
        }

        if (strcmp((char *)ws_pkt.payload, "Stop") == 0)
        {
            LOGD(TAG, "Stopped redirecting console to websocket");
            esp_log_set_vprintf(uart_log_vprintf);
        }

        if (strcmp((char *)ws_pkt.payload, "rf_debug_start") == 0)
        {
            start_rf_debug_stream();
        }

        if (strcmp((char *)ws_pkt.payload, "rf_debug_stop") == 0)
        {
            stop_rf_debug_stream();
        }

        if (strcmp((char *)ws_pkt.payload, "rf_log_level_debug") == 0)
        {
            set_rf_log_level(ESP_LOG_DEBUG);
            send_rf_result(req, "log level", true, "DEBUG");
        }

        if (strcmp((char *)ws_pkt.payload, "rf_log_level_info") == 0)
        {
            set_rf_log_level(ESP_LOG_INFO);
            send_rf_result(req, "log level", true, "INFO");
        }

        if (strcmp((char *)ws_pkt.payload, "rf_join_status") == 0)
        {
            send_rf_join_status(req);
        }

        if (strcmp((char *)ws_pkt.payload, "rf_protocol_status") == 0)
        {
            send_rf_protocol_status(req);
        }

        if (strcmp((char *)ws_pkt.payload, "rf_protocol_old") == 0)
        {
            esp_err_t protocol_err = itho_remote_set_protocol(ITHO_RF_PROTOCOL_OLD);
            send_rf_result(req, "protocol", protocol_err == ESP_OK,
                           protocol_err == ESP_OK ? "saved" : esp_err_to_name(protocol_err));
            if (protocol_err == ESP_OK)
            {
                send_rf_protocol_status(req);
            }
        }

        if (strcmp((char *)ws_pkt.payload, "rf_protocol_new") == 0)
        {
            esp_err_t protocol_err = itho_remote_set_protocol(ITHO_RF_PROTOCOL_NEW);
            send_rf_result(req, "protocol", protocol_err == ESP_OK,
                           protocol_err == ESP_OK ? "saved" : esp_err_to_name(protocol_err));
            if (protocol_err == ESP_OK)
            {
                send_rf_protocol_status(req);
            }
        }

        if (strcmp((char *)ws_pkt.payload, "rf_join") == 0)
        {
            send_rf_command_result(req, "join", cc1101_task_request_join());
        }

        if (strcmp((char *)ws_pkt.payload, "rf_leave") == 0)
        {
            send_rf_command_result(req, "leave", cc1101_task_request_leave());
        }

        if (strcmp((char *)ws_pkt.payload, "rf_speed_low") == 0)
        {
            send_rf_command_result(req, "low", cc1101_task_request_speed(1));
        }

        if (strcmp((char *)ws_pkt.payload, "rf_speed_medium") == 0)
        {
            send_rf_command_result(req, "medium", cc1101_task_request_speed(2));
        }

        if (strcmp((char *)ws_pkt.payload, "rf_speed_high") == 0)
        {
            send_rf_command_result(req, "high", cc1101_task_request_speed(3));
        }

        if (strcmp((char *)ws_pkt.payload, "stats") == 0)
        {
            send_stats_json_ws(req);
        }

        if (strcmp((char *)ws_pkt.payload, "index") == 0)
        {
            LOGD(TAG, "Index data requested via WebSocket");
            send_index_html_ws(req);
        }

        if (strcmp((char *)ws_pkt.payload, "sensor_config") == 0)
        {
            LOGD(TAG, "Sensor config requested via WebSocket");
            send_sensor_config_json_ws(req);
        }

        if (strcmp((char *)ws_pkt.payload, "config") == 0)
        {
            LOGD(TAG, "Config requested via WebSocket");
            send_config_json_ws(req);
        }

        if (strcmp((char *)ws_pkt.payload, "statemachine") == 0)
        {
            LOGD(TAG, "Statemachine config requested via WebSocket");
            send_statemachine_config_json_ws(req);
        }
        free(buf);
    }

    return ESP_OK;
}

/**
 * @brief POST handler that saves bus0 sensor configuration to LittleFS.
 */
static esp_err_t sensorconfig_bus0_post_handler(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    cJSON *arr = build_bus_config_from_body_urlencoded(buf, len, "b0_s");
    free(buf);
    if (!arr)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "parse fail");

    const char *path = "/data/json/bus0_sensor_config.json";
    if (!write_json_atomic_fs(path, arr))
    {
        cJSON_Delete(arr);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
    }
    cJSON_Delete(arr);

    // reload into runtime globals (uses mutex inside load_sensor_config)
    if (load_sensor_config("bus0_sensor_config") != ESP_OK)
    {
        LOGE(TAG, "Failed to reload bus0 config after write");
    }

    // After reconfig of sensors the sensors should re-init
    reload_and_init_sensors();

    // return the page body (original sensor_config.html)
    httpd_resp_set_type(req, "text/html");
    len = sensor_config_html_end - sensor_config_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, sensor_config_html_start, len);
}

/**
 * @brief POST handler that saves bus1 sensor configuration to LittleFS.
 */
static esp_err_t sensorconfig_bus1_post_handler(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    cJSON *arr = build_bus_config_from_body_urlencoded(buf, len, "b1_s");
    free(buf);

    char *out = cJSON_PrintUnformatted(arr);
    if (out)
    {
        // Print to UART using ESP-IDF logging
        LOGD(TAG, "JSON: %s", out);
        free(out);
    }

    if (!arr)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "parse fail");

    const char *path = "/data/json/bus1_sensor_config.json";
    if (!write_json_atomic_fs(path, arr))
    {
        cJSON_Delete(arr);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
    }
    cJSON_Delete(arr);

    // reload into runtime globals (uses mutex inside load_sensor_config)
    if (load_sensor_config("bus1_sensor_config") != ESP_OK)
    {
        LOGE(TAG, "Failed to reload bus1 config after write");
    }

    // After reconfig of sensors the sensors should re-init
    reload_and_init_sensors();

    // return the page body (original sensor_config.html)
    httpd_resp_set_type(req, "text/html");
    len = sensor_config_html_end - sensor_config_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, sensor_config_html_start, len);
}

/**
 * @brief POST handler that returns a reboot page and restarts the board.
 */
static esp_err_t restart_esp_post_handler(httpd_req_t *req)
{
    size_t html_size = reboot_html_end - reboot_html_start;

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, reboot_html_start, html_size);

    // Let the response flush
    vTaskDelay(pdMS_TO_TICKS(2000));

    esp_restart();
    return ESP_OK; // never reached
}

/**
 * @brief POST handler that saves Wi-Fi configuration to LittleFS.
 *
 * @param req HTTP request object carrying the URL-encoded form body.
 * @return ESP_OK on success, or an esp_err_t if the request or write fails.
 */
static esp_err_t wifi_config_post_handler(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    cJSON *arr = build_wifi_config_from_body_urlencoded(buf, len);
    free(buf);
    if (!arr)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "parse fail");

    const char *path = "/data/json/wifi_config.json";
    if (!write_json_atomic_fs(path, arr))
    {
        cJSON_Delete(arr);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
    }
    cJSON_Delete(arr);

    // reload into runtime globals (uses mutex inside load_wifi_config)
    if (load_wifi_config() != ESP_OK)
    {
        LOGE(TAG, "Failed to reload wifi config after write");
    }

    network_manager_notify_config_change();

    // return the page body (original config.html)
    httpd_resp_set_type(req, "text/html");
    len = config_html_end - config_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, config_html_start, len);
}

/**
 * @brief POST handler that saves Ethernet configuration to LittleFS.
 *
 * @param req HTTP request object carrying the URL-encoded form body.
 * @return ESP_OK on success, or an esp_err_t if the request or write fails.
 */
static esp_err_t ethernet_config_post_handler(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    cJSON *arr = build_ethernet_config_from_body_urlencoded(buf, len);
    free(buf);
    if (!arr)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "parse fail");

    const char *path = "/data/json/ethernet_config.json";
    if (!write_json_atomic_fs(path, arr))
    {
        cJSON_Delete(arr);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
    }
    cJSON_Delete(arr);

    // reload into runtime globals (uses mutex inside load_ethernet_config)
    if (load_ethernet_config() != ESP_OK)
    {
        LOGE(TAG, "Failed to reload ethernet config after write");
    }

    network_manager_notify_config_change();

    // return the page body (original config.html)
    httpd_resp_set_type(req, "text/html");
    len = config_html_end - config_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, config_html_start, len);
}

/**
 * @brief POST handler that saves I2C configuration to LittleFS.
 *
 * @param req HTTP request object carrying the URL-encoded form body.
 * @return ESP_OK on success, or an esp_err_t if the request or write fails.
 */
static esp_err_t i2c_config_post_handler(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    cJSON *arr = build_i2c_config_from_body_urlencoded(buf, len);
    free(buf);
    if (!arr)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "parse fail");

    const char *path = "/data/json/i2c_config.json";
    if (!write_json_atomic_fs(path, arr))
    {
        cJSON_Delete(arr);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
    }
    cJSON_Delete(arr);

    // reload into runtime globals (uses mutex inside load_i2c_config)
    if (load_i2c_config() != ESP_OK)
    {
        LOGE(TAG, "Failed to reload i2c config after write");
    }

    lcd_apply_config_change();

    // return the page body (original config.html)
    httpd_resp_set_type(req, "text/html");
    net_mgr_notify_eth_activity();
    len = config_html_end - config_html_start;
    return httpd_resp_send(req, config_html_start, len);
}

/**
 * @brief POST handler that saves fan configuration to LittleFS.
 *
 * @param req HTTP request object carrying the URL-encoded form body.
 * @return ESP_OK on success, or an esp_err_t if the request or write fails.
 */
static esp_err_t fan_config_post_handler(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    char mode[64] = "";
    if (httpd_query_key_value(buf, "fan_control_mode", mode, sizeof(mode)) == ESP_OK)
    {
        url_decode_inplace(mode);
        if (strcmp(mode, "Itho RF") == 0 && !hw.has_cc1101)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                       "Itho RF requires hardware revision 5");
        }
    }

    cJSON *arr = build_fan_config_from_body_urlencoded(buf, len);
    free(buf);
    if (!arr)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "parse fail");

    const char *path = "/data/json/fan_config.json";
    if (!write_json_atomic_fs(path, arr))
    {
        cJSON_Delete(arr);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
    }
    cJSON_Delete(arr);

    // reload into runtime globals (uses mutex inside load_sensor_config)
    if (load_fan_config() != ESP_OK)
    {
        LOGE(TAG, "Failed to reload fan config after write");
    }

    // return the page body (original config.html)
    httpd_resp_set_type(req, "text/html");
    net_mgr_notify_eth_activity();
    len = config_html_end - config_html_start;
    return httpd_resp_send(req, config_html_start, len);
}

/**
 * @brief POST handler that saves InfluxDB configuration to LittleFS.
 *
 * @param req HTTP request object carrying the URL-encoded form body.
 * @return ESP_OK on success, or an esp_err_t if the request or write fails.
 */
static esp_err_t influxdb_config_post_handler(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    cJSON *arr = build_influxdb_config_from_body_urlencoded(buf, len);
    free(buf);
    if (!arr)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "parse fail");

    const char *path = "/data/json/influxdb_config.json";
    if (!write_json_atomic_fs(path, arr))
    {
        cJSON_Delete(arr);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
    }
    cJSON_Delete(arr);

    // reload into runtime globals (uses mutex inside load_sensor_config)
    if (load_influxdb_config() != ESP_OK)
    {
        LOGE(TAG, "Failed to reload influxdb config after write");
    }
    refresh_influxdb_task_state();

    // return the page body (original config.html)
    httpd_resp_set_type(req, "text/html");
    net_mgr_notify_eth_activity();
    len = config_html_end - config_html_start;
    return httpd_resp_send(req, config_html_start, len);
}

/**
 * @brief POST handler that saves MQTT configuration to LittleFS.
 *
 * @param req HTTP request object carrying the URL-encoded form body.
 * @return ESP_OK on success, or an esp_err_t if the request or write fails.
 */
static esp_err_t mqtt_config_post_handler(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    cJSON *arr = build_mqtt_config_from_body_urlencoded(buf, len);
    free(buf);
    if (!arr)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "parse fail");

    const char *path = "/data/json/mqtt_config.json";
    if (!write_json_atomic_fs(path, arr))
    {
        cJSON_Delete(arr);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
    }
    cJSON_Delete(arr);

    // reload into runtime globals (uses mutex inside load_sensor_config)
    if (load_mqtt_config() != ESP_OK)
    {
        LOGE(TAG, "Failed to reload MQTT config after write");
    }

    if (!mqtt_is_enabled_in_config())
    {
        mqtt_stop();
    }

    refresh_mqtt_task_state();
    network_manager_request_mqtt_restart();

    // return the page body (original config.html)
    httpd_resp_set_type(req, "text/html");
    net_mgr_notify_eth_activity();
    len = config_html_end - config_html_start;
    return httpd_resp_send(req, config_html_start, len);
}

/**
 * @brief POST handler that saves syslog configuration to LittleFS.
 *
 * @param req HTTP request object carrying the URL-encoded form body.
 * @return ESP_OK on success, or an esp_err_t if the request or write fails.
 */
static esp_err_t syslog_config_post_handler(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    cJSON *arr = build_syslog_config_from_body_urlencoded(buf, len);
    free(buf);
    if (!arr)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "parse fail");

    const char *path = "/data/json/syslog_config.json";
    if (!write_json_atomic_fs(path, arr))
    {
        cJSON_Delete(arr);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
    }
    cJSON_Delete(arr);

    // reload into runtime globals (uses mutex inside load_sensor_config)
    if (load_syslog_config() != ESP_OK)
    {
        LOGE(TAG, "Failed to reload syslog config after write");
    }
    else
    {
        if (strcmp(syslog_config.enable_uart, "On") == 0)
        {
            start_task_uart_sender();
        }
        else
        {
            stop_task_uart_sender();
        }
    }

    syslog_refresh_task_state();

    // return the page body (original config.html)
    httpd_resp_set_type(req, "text/html");
    net_mgr_notify_eth_activity();
    len = config_html_end - config_html_start;
    return httpd_resp_send(req, config_html_start, len);
}

/**
 * @brief POST handler that saves time configuration to LittleFS.
 *
 * @param req HTTP request object carrying the URL-encoded form body.
 * @return ESP_OK on success, or an esp_err_t if the request or write fails.
 */
static esp_err_t time_config_post_handler(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    cJSON *arr = build_time_config_from_body_urlencoded(buf, len);
    free(buf);
    if (!arr)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "parse fail");

    const char *path = "/data/json/time_config.json";
    if (!write_json_atomic_fs(path, arr))
    {
        cJSON_Delete(arr);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
    }
    cJSON_Delete(arr);

    // reload into runtime globals (uses mutex inside load_sensor_config)
    if (load_time_config() != ESP_OK)
    {
        LOGE(TAG, "Failed to reload time config after write");
    }

    // return the page body (original config.html)
    httpd_resp_set_type(req, "text/html");
    net_mgr_notify_eth_activity();
    len = config_html_end - config_html_start;
    return httpd_resp_send(req, config_html_start, len);
}

/**
 * @brief POST handler that saves general statemachine configuration to LittleFS.
 *
 * @param req HTTP request object carrying the URL-encoded form body.
 * @return ESP_OK on success, or an esp_err_t if the request or write fails.
 */
static esp_err_t state_gen_config_post_handler(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    cJSON *arr = build_state_gen_config_from_body_urlencoded(buf, len);
    free(buf);
    if (!arr)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "parse fail");

    const char *path = "/data/json/sm_general_config.json";
    if (!write_json_atomic_fs(path, arr))
    {
        cJSON_Delete(arr);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
    }
    cJSON_Delete(arr);

    // reload into runtime globals (uses mutex inside load_sensor_config)
    if (load_statemachine_general_config() != ESP_OK)
    {
        LOGE(TAG, "Failed to reload statemachine general config after write");
    }

    // return the page body (original config.html)
    httpd_resp_set_type(req, "text/html");
    net_mgr_notify_eth_activity();
    len = statemachine_html_end - statemachine_html_start;
    return httpd_resp_send(req, statemachine_html_start, len);
}

/**
 * @brief POST handler that saves a specific statemachine state configuration to LittleFS.
 *
 * @param req HTTP request object carrying the URL-encoded form body.
 * @return ESP_OK on success, or an esp_err_t if the request or write fails.
 */
static esp_err_t state_config_post_handler(httpd_req_t *req)
{
    int state_number = (int)(intptr_t)req->user_ctx;
    char path[64];

    size_t len = req->content_len;

    LOGD(TAG, "Handling POST for state %d", state_number);
    LOGD(TAG, "Handling POST for state %d", state_number);

    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    char method_key[40];
    char method_value[16] = "";
    snprintf(method_key, sizeof(method_key), "s%d_speed_control_method", state_number);
    if (!hw.has_cc1101 &&
        httpd_query_key_value(buf, method_key, method_value, sizeof(method_value)) == ESP_OK &&
        strcmp(method_value, "rf") == 0)
    {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "Itho RF requires hardware revision 5");
    }

    cJSON *arr = build_state_config_from_body_urlencoded(buf, len, state_number);
    free(buf);
    if (!arr)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "parse fail");

    snprintf(path, sizeof(path), "/data/json/state%d_config.json", state_number);
    // const char *path = "/data/json/time_config.json";
    if (!write_json_atomic_fs(path, arr))
    {
        cJSON_Delete(arr);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
    }
    cJSON_Delete(arr);

    // Reload into runtime globals (uses mutex inside load_sensor_config)
    if (load_state_config() != ESP_OK)
    {
        LOGE(TAG, "Failed to reload state config after write");
    }

    // return the page body (original config.html)
    httpd_resp_set_type(req, "text/html");
    net_mgr_notify_eth_activity();
    len = statemachine_html_end - statemachine_html_start;
    return httpd_resp_send(req, statemachine_html_start, len);
}

/**
 * @brief HTTP POST handler that resets saved valve positions to zero in NVS.
 *
 * @param req HTTP request object from the valve control page.
 * @return ESP_OK after sending the valve control page response.
 */
static esp_err_t reset_valves_handler(httpd_req_t *req)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("valves", NVS_READWRITE, &nvs);

    if (err == ESP_OK)
    {
        for (int i = 0; i < 12; i++)
        {
            char key[16];
            snprintf(key, sizeof(key), "valve%d", i);
            nvs_set_i32(nvs, key, 0); // creates or overwrites
        }
        nvs_commit(nvs);
        nvs_close(nvs);
        // fall through to return page
    }
    else
    {
        LOGE(TAG, "NVS open failed for reset_valves_handler: %d", err);
        // still return the page so UI stays consistent
    }

    // Update actual valve positions struct after writing all zeros to NVS, otherwise the statemachine will still have old values
    read_valve_pos_in_valvecontrol();

    // Return the original valvecontrol.html page
    httpd_resp_set_type(req, "text/html");
    net_mgr_notify_eth_activity();
    size_t len = valvecontrol_html_end - valvecontrol_html_start;
    return httpd_resp_send(req, valvecontrol_html_start, len);
}

/**
 * @brief POST handler that stops the statemachine and returns the valve control page.
 *
 * @param req HTTP request object from the valve control page.
 * @return ESP_OK after sending the valve control page response.
 */
static esp_err_t stop_statemachine_handler(httpd_req_t *req)
{
    int previous_state = -1;
    if (statemachine_mutex && xSemaphoreTake(statemachine_mutex, (TickType_t)10) == pdTRUE)
    {
        previous_state = sm_actuals.state;
        sm_actuals.state = STATE_NR_STOPPED;
        xSemaphoreGive(statemachine_mutex);
    }

    LOGW(TAG, "POST /stop_statemachine changed state %d (%s) -> %d (%s)",
         previous_state,
         previous_state >= STATE_NR_ERROR && previous_state < STATE_NR_MAX
             ? state_nr_to_str((state_nr_t)previous_state)
             : "invalid",
         STATE_NR_STOPPED, state_nr_to_str(STATE_NR_STOPPED));

    // return valvecontrol page so UI stays consistent
    httpd_resp_set_type(req, "text/html");
    size_t plen = valvecontrol_html_end - valvecontrol_html_start;
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, valvecontrol_html_start, plen);
}

/**
 * @brief POST handler that starts the statemachine and returns the valve control page.
 *
 * @param req HTTP request object from the valve control page.
 * @return ESP_OK after sending the valve control page response.
 */
static esp_err_t start_statemachine_handler(httpd_req_t *req)
{
    if (statemachine_mutex && xSemaphoreTake(statemachine_mutex, (TickType_t)10) == pdTRUE)
    {
        sm_actuals.state = STATE_NR_INIT;
        xSemaphoreGive(statemachine_mutex);
    }

    LOGI(TAG, "Statemachine started via web request");

    // return valvecontrol page so UI stays consistent
    httpd_resp_set_type(req, "text/html");
    net_mgr_notify_eth_activity();
    size_t plen = valvecontrol_html_end - valvecontrol_html_start;
    return httpd_resp_send(req, valvecontrol_html_start, plen);
}

/**
 * @brief POST handler that updates valve control data from the web form and notifies the valve task.
 *
 * @param req HTTP request object carrying the valve control form body.
 * @return ESP_OK after sending the valve control page response.
 */
static esp_err_t valvecontrol_post_handler(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");

    char *buf = heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mem");

    size_t rec = 0;
    while (rec < len)
    {
        int r = httpd_req_recv(req, buf + rec, len - rec);
        if (r <= 0)
        {
            free(buf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv");
        }
        rec += (size_t)r;
    }
    buf[len] = '\0';

    char key[64];
    char val[128];

    bool check_pos = false;
    bool store_pos = false;

    // parse check/store checkboxes
    if (httpd_query_key_value(buf, "check_valve_position", val, sizeof(val)) == ESP_OK)
    {
        url_decode_inplace(val);
        check_pos = (strcasecmp(val, "true") == 0 || strcmp(val, "On") == 0 || strcmp(val, "on") == 0 || strcmp(val, "1") == 0);
    }

    if (httpd_query_key_value(buf, "store_valve_position_in_file", val, sizeof(val)) == ESP_OK)
    {
        url_decode_inplace(val);
        store_pos = (strcasecmp(val, "true") == 0 || strcmp(val, "On") == 0 || strcmp(val, "on") == 0 || strcmp(val, "1") == 0);
    }

    // Write values into global valvecontroldata under mutex
    if (valve_control_data_mutex && xSemaphoreTake(valve_control_data_mutex, (TickType_t)10) == pdTRUE)
    {
        for (int i = 0; i < MAX_VALVE_COUNT; ++i)
        {
            // default assignments
            valvecontroldata.valve_number[i] = i;
            valvecontroldata.position_change[i] = 0;
            valvecontroldata.direction[i] = 1; // default to Open

            // position
            snprintf(key, sizeof(key), "valve%d_position_move", i);
            if (httpd_query_key_value(buf, key, val, sizeof(val)) == ESP_OK)
            {
                url_decode_inplace(val);
                int pos = atoi(val);
                if (pos < 0)
                    pos = 0;
                if (pos > 24)
                    pos = 24;
                valvecontroldata.position_change[i] = pos;
            }

            // direction
            snprintf(key, sizeof(key), "valve%d_direction", i);
            if (httpd_query_key_value(buf, key, val, sizeof(val)) == ESP_OK)
            {
                url_decode_inplace(val);
                // Accept 'Open' or 'Close' (case-insensitive)
                if (strcasecmp(val, "open") == 0)
                    valvecontroldata.direction[i] = 1;
                else if (strcasecmp(val, "close") == 0)
                    valvecontroldata.direction[i] = 0;
                else
                    valvecontroldata.direction[i] = 1; // fallback
            }

            // keep actual_valve_position untouched here
        }

        valvecontroldata.check_position = check_pos;
        valvecontroldata.write_new_position = store_pos;
        valvecontroldata.valve_move_request_from_post = true;

        xSemaphoreGive(valve_control_data_mutex);
    }

    // notify valve control task to carry out moves
    if (task_valvectrl)
    {
        xTaskNotifyGive(task_valvectrl);
    }
    else
    {
        LOGE(TAG, "Valve control task handle not present - cannot notify");
    }

    free(buf);

    // Return the original valvecontrol.html page
    httpd_resp_set_type(req, "text/html");
    net_mgr_notify_eth_activity();
    size_t plen = valvecontrol_html_end - valvecontrol_html_start;
    return httpd_resp_send(req, valvecontrol_html_start, plen);
}

/**
 * @brief HTTP GET handler that streams all JSON configs as a TAR archive.
 *
 * @param req HTTP request object for the archive download.
 * @return ESP_OK on success, or an esp_err_t on failure.
 */
static esp_err_t handle_get_all_configs_tar(httpd_req_t *req)
{
    DIR *dir = opendir("/data/json");
    if (!dir)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot open config directory");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/x-tar");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"configs.tar\"");

    struct dirent *entry;
    uint8_t buf[512];
    char path[300];

    while ((entry = readdir(dir)) != NULL)
    {
        if (!strstr(entry->d_name, ".json"))
            continue;

        snprintf(path, sizeof(path), "/data/json/%s", entry->d_name);

        FILE *f = fopen(path, "r");
        if (!f)
            continue;

        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);

        // build tar header locally and send it raw
        tar_header_t hdr;
        memset(&hdr, 0, sizeof(hdr));
        strncpy(hdr.name, entry->d_name, sizeof(hdr.name) - 1);
        hdr.name[sizeof(hdr.name) - 1] = '\0';
        snprintf(hdr.mode, sizeof(hdr.mode), "%07o", 0644);
        snprintf(hdr.uid, sizeof(hdr.uid), "%07o", 0);
        snprintf(hdr.gid, sizeof(hdr.gid), "%07o", 0);
        snprintf(hdr.size, sizeof(hdr.size), "%011o", (unsigned int)size);
        snprintf(hdr.mtime, sizeof(hdr.mtime), "%011o", (unsigned int)time(NULL));
        memcpy(hdr.magic, "ustar", 5);
        memcpy(hdr.version, "00", 2);
        hdr.typeflag = '0';
        tar_fill_checksum(&hdr);

        httpd_resp_send_chunk(req, (const char *)&hdr, 512);

        long remaining = size;
        while (remaining > 0)
        {
            size_t chunk = remaining > sizeof(buf) ? sizeof(buf) : remaining;
            size_t r = fread(buf, 1, chunk, f);
            if (r == 0)
                break;
            httpd_resp_send_chunk(req, (const char *)buf, r);
            remaining -= r;
        }

        fclose(f);

        size_t pad = (512 - (size % 512)) % 512;
        if (pad > 0)
        {
            memset(buf, 0, pad);
            httpd_resp_send_chunk(req, (const char *)buf, pad);
        }
    }

    closedir(dir);

    memset(buf, 0, 512);
    httpd_resp_send_chunk(req, (const char *)buf, 512);
    httpd_resp_send_chunk(req, (const char *)buf, 512);

    httpd_resp_send_chunk(req, NULL, 0);
    net_mgr_notify_eth_activity();
    return ESP_OK;
}

/**
 * @brief HTTP POST handler that imports configuration files from a TAR archive upload.
 *
 * @param req HTTP request object containing the uploaded TAR body.
 * @return ESP_OK on success, or an esp_err_t on failure.
 */
static esp_err_t handle_import_all_configs_tar(httpd_req_t *req)
{
    // Read entire uploaded file into RAM (tar is small ~23 KB)
    size_t total = req->content_len;
    if (total == 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty upload");

    uint8_t *tarbuf = heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tarbuf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");

    size_t rec = 0;
    while (rec < total)
    {
        int r = httpd_req_recv(req, (char *)tarbuf + rec, total - rec);
        if (r <= 0)
        {
            free(tarbuf);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "recv error");
        }
        rec += r;
    }

    // Parse tar entries
    size_t pos = 0;
    while (pos + 512 <= total)
    {
        tar_header_t *hdr = (tar_header_t *)(tarbuf + pos);

        // End of archive: two 512-byte zero blocks
        bool all_zero = true;
        for (int i = 0; i < 512; i++)
            if (tarbuf[pos + i] != 0)
            {
                all_zero = false;
                break;
            }

        if (all_zero)
            break;

        // Extract filename
        char name[101];
        memcpy(name, hdr->name, 100);
        name[100] = '\0';

        // Only import JSON files
        if (strstr(name, ".json"))
        {
            // Parse file size (octal)
            size_t filesize = strtol(hdr->size, NULL, 8);

            // Compute file data offset
            size_t data_offset = pos + 512;
            if (data_offset + filesize > total)
            {
                free(tarbuf);
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "tar truncated");
            }

            // Build full path
            char path[256];
            snprintf(path, sizeof(path), "/data/json/%s", name);

            // Write file atomically
            FILE *f = fopen("/data/json/tmp_import.json", "w");
            if (!f)
            {
                free(tarbuf);
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write fail");
            }

            fwrite(tarbuf + data_offset, 1, filesize, f);
            fclose(f);

            rename("/data/json/tmp_import.json", path);
        }

        // Move to next entry (header + padded data)
        size_t filesize = strtol(hdr->size, NULL, 8);
        size_t padded = ((filesize + 511) / 512) * 512;
        pos += 512 + padded;
    }

    free(tarbuf);

    // Reload all configs
    load_wifi_config();
    load_ethernet_config();
    load_i2c_config();
    load_fan_config();
    load_mqtt_config();
    load_syslog_config();
    load_time_config();
    load_sensor_config("bus0_sensor_config");
    load_sensor_config("bus1_sensor_config");
    load_state_config();
    load_statemachine_general_config();

    char referer[128] = {0};
    size_t referer_len = httpd_req_get_hdr_value_len(req, "Referer");

    if (referer_len > 0 && referer_len < sizeof(referer))
    {
        httpd_req_get_hdr_value_str(req, "Referer", referer, sizeof(referer));

        // Convert absolute URL → path only
        char *path = strstr(referer, "://");
        if (path)
        {
            path = strchr(path + 3, '/'); // first slash after hostname
            if (path)
                memmove(referer, path, strlen(path) + 1);
            else
                strcpy(referer, "/config.html");
        }
    }
    else
    {
        strcpy(referer, "/config.html");
    }

    // Return config page
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", referer);
    net_mgr_notify_eth_activity();
    return httpd_resp_send(req, NULL, 0);
}

/**
 * @brief Broadcast raw text to all connected WebSocket clients.
 *
 * @param buf Pointer to the data buffer.
 * @param len Length of the buffer in bytes.
 */
static void ws_async_send_uart_warning(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    uart_log_vprintf(fmt, args);
    va_end(args);
}

void ws_async_send(const char *buf, size_t len)
{
    if (http_server == NULL)
    {
        return;
    }

    httpd_ws_frame_t ws_pkt;

    memset(&ws_pkt, 0, sizeof(httpd_ws_frame_t));

    ws_pkt.payload = (uint8_t *)buf;
    ws_pkt.len = len;
    ws_pkt.type = HTTPD_WS_TYPE_TEXT;

    // Obtain file descriptors from httpd server
    static size_t max_clients = CONFIG_LWIP_MAX_LISTENING_TCP;
    size_t fds = max_clients;
    int client_fds[max_clients];

    esp_err_t ret = httpd_get_client_list(http_server, &fds, client_fds);
    if (ret != ESP_OK)
    {
        ws_async_send_uart_warning("W http_functions: Failed to get WebSocket client list\n");
        return;
    }

    for (int i = 0; i < fds; i++)
    {
        int client_info = httpd_ws_get_fd_info(http_server, client_fds[i]);
        if (client_info == HTTPD_WS_CLIENT_WEBSOCKET)
        {
            esp_err_t sret = httpd_ws_send_frame_async(http_server, client_fds[i], &ws_pkt);
            if (sret != ESP_OK)
            {
                ws_async_send_uart_warning("W http_functions: Failed to queue a WebSocket log frame\n");
            }
        }
    }
}

/**
 * @brief Start the embedded HTTP server and bind URI handlers.
 *
 * @return ESP_OK on success, or an esp_err_t on failure.
 */
esp_err_t http_server_start(void)
{
    if (http_server)
    {
        LOGW(TAG, "HTTP server already running, skipping start");
        return ESP_OK;
    }

    esp_netif_t *netif = get_active_netif();
    if (!netif)
    {
        LOGW(TAG, "No active network interface, delaying HTTP server start");
        return ESP_ERR_INVALID_STATE;
    }

    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0)
    {
        LOGW(TAG, "Active interface has no IP yet, delaying HTTP server start");
        return ESP_ERR_INVALID_STATE;
    }

    LOGI(TAG, "Starting HTTP server on IP: " IPSTR, IP2STR(&ip.ip));

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_uri_handlers = 64;
    config.max_open_sockets = 10;
    config.stack_size = 6144; // Keep in internal RAM: handlers access NVS and LittleFS.
    config.task_priority = tskIDLE_PRIORITY + 20;

    esp_err_t err = httpd_start(&http_server, &config);
    if (err != ESP_OK)
    {
        LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(err));
        return err;
    }

    register_http_handlers(http_server);
    LOGI(TAG, "HTTP server started successfully");
    return ESP_OK;
}

/**
 * @brief Register the HTTP URI handlers for the embedded web interface.
 *
 * @param server A running HTTP server handle.
 */
void register_http_handlers(httpd_handle_t server)
{
    httpd_uri_t fan_manual_uri = {
        .uri = "/api/fan/manual",
        .method = HTTP_POST,
        .handler = http_api_manual_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &fan_manual_uri);

    httpd_uri_t fan_manual_options_uri = {
        .uri = "/api/fan/manual",
        .method = HTTP_OPTIONS,
        .handler = http_api_options_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &fan_manual_options_uri);

    httpd_uri_t fan_auto_uri = {
        .uri = "/api/fan/auto",
        .method = HTTP_POST,
        .handler = http_api_auto_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &fan_auto_uri);

    httpd_uri_t fan_status_uri = {
        .uri = "/api/fan/status",
        .method = HTTP_GET,
        .handler = http_api_status_get_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &fan_status_uri);

    httpd_uri_t fan_status_options_uri = {
        .uri = "/api/fan/status",
        .method = HTTP_OPTIONS,
        .handler = http_api_options_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &fan_status_options_uri);

    httpd_uri_t fan_auto_options_uri = {
        .uri = "/api/fan/auto",
        .method = HTTP_OPTIONS,
        .handler = http_api_options_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &fan_auto_options_uri);

    httpd_uri_t status_overview_uri = {
        .uri = "/api/status",
        .method = HTTP_GET,
        .handler = http_api_overview_get_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &status_overview_uri);

    httpd_uri_t status_overview_options_uri = {
        .uri = "/api/status",
        .method = HTTP_OPTIONS,
        .handler = http_api_options_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &status_overview_options_uri);

    httpd_uri_t valves_uri = {
        .uri = "/api/valves",
        .method = HTTP_GET,
        .handler = http_api_valves_get_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &valves_uri);

    httpd_uri_t valves_options_uri = {
        .uri = "/api/valves",
        .method = HTTP_OPTIONS,
        .handler = http_api_options_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &valves_options_uri);

    httpd_uri_t sensors_uri = {
        .uri = "/api/sensors",
        .method = HTTP_GET,
        .handler = http_api_sensors_get_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &sensors_uri);

    httpd_uri_t sensors_options_uri = {
        .uri = "/api/sensors",
        .method = HTTP_OPTIONS,
        .handler = http_api_options_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &sensors_options_uri);

    httpd_uri_t locations_uri = {
        .uri = "/api/locations",
        .method = HTTP_GET,
        .handler = http_api_locations_get_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &locations_uri);

    httpd_uri_t locations_options_uri = {
        .uri = "/api/locations",
        .method = HTTP_OPTIONS,
        .handler = http_api_options_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &locations_options_uri);

    httpd_uri_t pure_min_css_uri = {
        .uri = "/pure_min.css",
        .method = HTTP_GET,
        .handler = pure_min_css_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &pure_min_css_uri);

    httpd_uri_t styles_css_uri = {
        .uri = "/styles.css",
        .method = HTTP_GET,
        .handler = styles_css_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &styles_css_uri);

    httpd_uri_t ui_js_uri = {
        .uri = "/ui.js",
        .method = HTTP_GET,
        .handler = ui_js_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &ui_js_uri);

    httpd_uri_t favicon_ico_uri = {
        .uri = "/favicon.ico",
        .method = HTTP_GET,
        .handler = favicon_ico_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &favicon_ico_uri);

    httpd_uri_t index_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = index_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &index_uri);

    httpd_uri_t sensor_config_uri = {
        .uri = "/sensorconfig",
        .method = HTTP_GET,
        .handler = sensor_config_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &sensor_config_uri);

    httpd_uri_t send_json_ws_uri = {
        .uri = "/send_json_ws.js",
        .method = HTTP_GET,
        .handler = send_json_ws_js_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &send_json_ws_uri);

    httpd_uri_t config_uri = {
        .uri = "/configuration",
        .method = HTTP_GET,
        .handler = config_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &config_uri);

    httpd_uri_t statemachine_uri = {
        .uri = "/statemachine",
        .method = HTTP_GET,
        .handler = statemachine_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &statemachine_uri);

    httpd_uri_t valvecontrol_uri = {
        .uri = "/valvecontrol",
        .method = HTTP_GET,
        .handler = valvecontrol_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &valvecontrol_uri);

    httpd_uri_t valvecontrol_post_uri = {
        .uri = "/valvecontrol",
        .method = HTTP_POST,
        .handler = valvecontrol_post_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &valvecontrol_post_uri);

    httpd_uri_t webserial_uri = {
        .uri = "/webserial",
        .method = HTTP_GET,
        .handler = webserial_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &webserial_uri);

    httpd_uri_t rf_control_uri = {
        .uri = "/rfcontrol",
        .method = HTTP_GET,
        .handler = rf_control_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &rf_control_uri);

    httpd_uri_t stats_uri = {
        .uri = "/stats",
        .method = HTTP_GET,
        .handler = stats_get_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &stats_uri);

    httpd_uri_t ws_uri = {
        .uri = "/ws",
        .method = HTTP_GET,
        .handler = websocket_handler,
        .user_ctx = NULL,
        .is_websocket = true};
    httpd_register_uri_handler(http_server, &ws_uri);

    httpd_uri_t reset_valves_uri = {
        .uri = "/reset_valve_pos",
        .method = HTTP_POST,
        .handler = reset_valves_handler,
    };
    httpd_register_uri_handler(http_server, &reset_valves_uri);

    // POST URI to restart the ESP
    httpd_uri_t restart_esp_uri = {
        .uri = "/restart_esp",
        .method = HTTP_POST,
        .handler = restart_esp_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &restart_esp_uri);

    // POST URI to stop the statemachine from the Valve Control page
    httpd_uri_t stop_statemachine_uri = {
        .uri = "/stop_statemachine",
        .method = HTTP_POST,
        .handler = stop_statemachine_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &stop_statemachine_uri);

    // POST URI to start the statemachine from the Valve Control page
    httpd_uri_t start_statemachine_uri = {
        .uri = "/start_statemachine",
        .method = HTTP_POST,
        .handler = start_statemachine_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &start_statemachine_uri);

    httpd_uri_t sensorconfig1_post_uri = {
        .uri = "/sensorconfig1",
        .method = HTTP_POST,
        .handler = sensorconfig_bus0_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &sensorconfig1_post_uri);

    httpd_uri_t sensorconfig2_post_uri = {
        .uri = "/sensorconfig2",
        .method = HTTP_POST,
        .handler = sensorconfig_bus1_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &sensorconfig2_post_uri);

    httpd_uri_t sensorconfig1_delete_post_uri = {
        .uri = "delete_sensor_config_file1",
        .method = HTTP_POST,
        .handler = sensorconfig_bus0_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &sensorconfig1_delete_post_uri);

    httpd_uri_t sensorconfig2_delete_post_uri = {
        .uri = "/delete_sensor_config_file2",
        .method = HTTP_POST,
        .handler = sensorconfig_bus1_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &sensorconfig2_delete_post_uri);

    httpd_uri_t wifi_config_post_uri = {
        .uri = "/wifi_config",
        .method = HTTP_POST,
        .handler = wifi_config_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &wifi_config_post_uri);

    httpd_uri_t ethernet_config_post_uri = {
        .uri = "/ethernet_config",
        .method = HTTP_POST,
        .handler = ethernet_config_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &ethernet_config_post_uri);

    httpd_uri_t i2c_config_post_uri = {
        .uri = "/i2c_config",
        .method = HTTP_POST,
        .handler = i2c_config_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &i2c_config_post_uri);

    httpd_uri_t fan_config_post_uri = {
        .uri = "/fan_config",
        .method = HTTP_POST,
        .handler = fan_config_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &fan_config_post_uri);

    httpd_uri_t influxdb_config_post_uri = {
        .uri = "/influxdb_config",
        .method = HTTP_POST,
        .handler = influxdb_config_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &influxdb_config_post_uri);

    httpd_uri_t mqtt_config_post_uri = {
        .uri = "/mqtt_config",
        .method = HTTP_POST,
        .handler = mqtt_config_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &mqtt_config_post_uri);

    httpd_uri_t syslog_config_post_uri = {
        .uri = "/syslog_config",
        .method = HTTP_POST,
        .handler = syslog_config_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &syslog_config_post_uri);

    httpd_uri_t time_config_post_uri = {
        .uri = "/time_config",
        .method = HTTP_POST,
        .handler = time_config_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &time_config_post_uri);

    httpd_uri_t state_gen_config_post_uri = {
        .uri = "/state_gen_config",
        .method = HTTP_POST,
        .handler = state_gen_config_post_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(http_server, &state_gen_config_post_uri);

    httpd_uri_t state0_config_post_uri = {
        .uri = "/state0_config",
        .method = HTTP_POST,
        .handler = state_config_post_handler,
        .user_ctx = (void *)0, // pass state number 0
    };
    httpd_register_uri_handler(http_server, &state0_config_post_uri);

    httpd_uri_t state1_config_post_uri = {
        .uri = "/state1_config",
        .method = HTTP_POST,
        .handler = state_config_post_handler,
        .user_ctx = (void *)1, // pass state number 0
    };
    httpd_register_uri_handler(http_server, &state1_config_post_uri);

    httpd_uri_t state2_config_post_uri = {
        .uri = "/state2_config",
        .method = HTTP_POST,
        .handler = state_config_post_handler,
        .user_ctx = (void *)2,
    };
    httpd_register_uri_handler(http_server, &state2_config_post_uri);

    httpd_uri_t state3_config_post_uri = {
        .uri = "/state3_config",
        .method = HTTP_POST,
        .handler = state_config_post_handler,
        .user_ctx = (void *)3,
    };
    httpd_register_uri_handler(http_server, &state3_config_post_uri);

    httpd_uri_t state4_config_post_uri = {
        .uri = "/state4_config",
        .method = HTTP_POST,
        .handler = state_config_post_handler,
        .user_ctx = (void *)4,
    };
    httpd_register_uri_handler(http_server, &state4_config_post_uri);

    httpd_uri_t state5_config_post_uri = {
        .uri = "/state5_config",
        .method = HTTP_POST,
        .handler = state_config_post_handler,
        .user_ctx = (void *)5,
    };
    httpd_register_uri_handler(http_server, &state5_config_post_uri);

    httpd_uri_t state6_config_post_uri = {
        .uri = "/state6_config",
        .method = HTTP_POST,
        .handler = state_config_post_handler,
        .user_ctx = (void *)6,
    };
    httpd_register_uri_handler(http_server, &state6_config_post_uri);

    httpd_uri_t state7_config_post_uri = {
        .uri = "/state7_config",
        .method = HTTP_POST,
        .handler = state_config_post_handler,
        .user_ctx = (void *)7,
    };
    httpd_register_uri_handler(http_server, &state7_config_post_uri);

    httpd_uri_t state8_config_post_uri = {
        .uri = "/state8_config",
        .method = HTTP_POST,
        .handler = state_config_post_handler,
        .user_ctx = (void *)8,
    };
    httpd_register_uri_handler(http_server, &state8_config_post_uri);

    httpd_uri_t state9_config_post_uri = {
        .uri = "/state9_config",
        .method = HTTP_POST,
        .handler = state_config_post_handler,
        .user_ctx = (void *)9,
    };
    httpd_register_uri_handler(http_server, &state9_config_post_uri);

    httpd_uri_t exp_all_config_tar_uri = {
        .uri = "/api/config/all.tar",
        .method = HTTP_GET,
        .handler = handle_get_all_configs_tar,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &exp_all_config_tar_uri);

    httpd_uri_t imp_all_config_tar_uri = {
        .uri = "/api/config/import",
        .method = HTTP_POST,
        .handler = handle_import_all_configs_tar,
        .user_ctx = NULL};
    httpd_register_uri_handler(http_server, &imp_all_config_tar_uri);
}

/**
 * @brief Stop the embedded HTTP server and release its resources.
 *
 * @return ESP_OK on success or an esp_err_t on failure.
 */
esp_err_t http_server_stop(void)
{
    int ret;

    LOGW(TAG, "Stopping HTTP server");

    if (http_server)
    {
        ret = httpd_stop(http_server);
        if (ret == ESP_OK)
        {
            http_server = NULL;
        }
    }
    else
    {
        ret = ESP_ERR_INVALID_ARG;
    }
    return ret;
}
