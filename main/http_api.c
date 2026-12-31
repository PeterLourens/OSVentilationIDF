/*
    This file is part of the OSVentilationIDF project.

    Copyright (C) 2023-2026 Peter Lourens
*/

/**
 * @file http_api.c
 * @brief C API wrappers for fan speed and automatic mode selection.
 *
 * No HTTP server handlers are registered here. A future endpoint can call
 * these functions to request a low or high fan speed.
 */

#include "http_api.h"

#include "fancontrol.h"
#include "globals.h"
#include "statemachine_helper.h"
#include <cJSON.h>
#include <esp_timer.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAN_API_MAX_BODY_SIZE 256

static portMUX_TYPE manual_override_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t manual_override_expires_at_us = 0;

esp_err_t http_api_set_fanspeed_low(void)
{
    set_fanspeed(FANSPEED_LOW);
    return ESP_OK;
}

esp_err_t http_api_set_fanspeed_high(void)
{
    set_fanspeed(FANSPEED_HIGH);
    return ESP_OK;
}

esp_err_t http_api_set_fanspeed_manual(int fanspeed)
{
    if (fanspeed != FANSPEED_LOW && fanspeed != FANSPEED_HIGH)
        return ESP_ERR_INVALID_ARG;

    if (!statemachine_mutex)
        return ESP_ERR_INVALID_STATE;

    if (xSemaphoreTake(statemachine_mutex, pdMS_TO_TICKS(50)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    sm_actuals.state = fanspeed == FANSPEED_HIGH ? STATE_NR_MANUAL_HIGH_SPEED : STATE_NR_MANUAL_LOW_SPEED;
    sm_actuals.fanspeed = fanspeed;
    xSemaphoreGive(statemachine_mutex);

    portENTER_CRITICAL(&manual_override_lock);
    manual_override_expires_at_us = 0;
    portEXIT_CRITICAL(&manual_override_lock);

    set_fanspeed(fanspeed);
    return ESP_OK;
}

esp_err_t http_api_set_fanspeed_for_duration(int fanspeed, uint32_t duration_minutes)
{
    if ((fanspeed != FANSPEED_LOW && fanspeed != FANSPEED_HIGH) ||
        (duration_minutes != 30 && duration_minutes != 60))
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = http_api_set_fanspeed_manual(fanspeed);
    if (err != ESP_OK)
        return err;

    int64_t expires_at_us = esp_timer_get_time() + ((int64_t)duration_minutes * 60 * 1000000);
    portENTER_CRITICAL(&manual_override_lock);
    manual_override_expires_at_us = expires_at_us;
    portEXIT_CRITICAL(&manual_override_lock);

    return ESP_OK;
}

esp_err_t http_api_set_fanspeed_auto(void)
{
    int next_state = is_day() ? STATE_NR_DAY : STATE_NR_NIGHT;

    if (!statemachine_mutex)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(statemachine_mutex, pdMS_TO_TICKS(50)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    sm_actuals.state = next_state;
    xSemaphoreGive(statemachine_mutex);

    portENTER_CRITICAL(&manual_override_lock);
    manual_override_expires_at_us = 0;
    portEXIT_CRITICAL(&manual_override_lock);

    return ESP_OK;
}

bool http_api_manual_override_expired(void)
{
    int64_t expires_at_us;
    portENTER_CRITICAL(&manual_override_lock);
    expires_at_us = manual_override_expires_at_us;
    portEXIT_CRITICAL(&manual_override_lock);

    return expires_at_us > 0 && esp_timer_get_time() >= expires_at_us;
}

static void set_fan_api_cors_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    httpd_resp_set_hdr(req, "Access-Control-Max-Age", "600");
}

esp_err_t http_api_options_handler(httpd_req_t *req)
{
    set_fan_api_cors_headers(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t send_fan_api_error(httpd_req_t *req, const char *status, const char *message)
{
    set_fan_api_cors_headers(req);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");

    char body[128];
    snprintf(body, sizeof(body), "{\"error\":\"%s\"}", message);
    return httpd_resp_sendstr(req, body);
}

esp_err_t http_api_manual_post_handler(httpd_req_t *req)
{
    if (req->content_len == 0 || req->content_len > FAN_API_MAX_BODY_SIZE)
        return send_fan_api_error(req, "400 Bad Request", "body must be valid JSON under 256 bytes");

    char *body = malloc(req->content_len + 1);
    if (!body)
        return send_fan_api_error(req, "500 Internal Server Error", "out of memory");

    size_t received = 0;
    while (received < req->content_len)
    {
        int n = httpd_req_recv(req, body + received, req->content_len - received);
        if (n <= 0)
        {
            free(body);
            return send_fan_api_error(req, "400 Bad Request", "could not read request body");
        }
        received += (size_t)n;
    }
    body[received] = '\0';

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return send_fan_api_error(req, "400 Bad Request", "body must be a JSON object");
    }

    const cJSON *speed_item = cJSON_GetObjectItemCaseSensitive(root, "speed");
    const cJSON *duration_item = cJSON_GetObjectItemCaseSensitive(root, "duration_minutes");
    int fanspeed;
    if (cJSON_IsString(speed_item) && speed_item->valuestring && strcmp(speed_item->valuestring, "low") == 0)
        fanspeed = FANSPEED_LOW;
    else if (cJSON_IsString(speed_item) && speed_item->valuestring && strcmp(speed_item->valuestring, "high") == 0)
        fanspeed = FANSPEED_HIGH;
    else
    {
        cJSON_Delete(root);
        return send_fan_api_error(req, "400 Bad Request", "speed must be 'low' or 'high'");
    }

    bool timed = duration_item != NULL && !cJSON_IsNull(duration_item);
    if (timed && (!cJSON_IsNumber(duration_item) || duration_item->valuedouble != duration_item->valueint ||
                  (duration_item->valueint != 30 && duration_item->valueint != 60)))
    {
        cJSON_Delete(root);
        return send_fan_api_error(req, "400 Bad Request", "duration_minutes must be 30 or 60 when provided");
    }

    int duration_minutes = timed ? duration_item->valueint : 0;
    cJSON_Delete(root);

    esp_err_t err = timed
                        ? http_api_set_fanspeed_for_duration(fanspeed, (uint32_t)duration_minutes)
                        : http_api_set_fanspeed_manual(fanspeed);
    if (err != ESP_OK)
        return send_fan_api_error(req, "503 Service Unavailable", esp_err_to_name(err));

    set_fan_api_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    char response[128];
    if (timed)
    {
        snprintf(response, sizeof(response),
                 "{\"mode\":\"manual\",\"speed\":\"%s\",\"duration_minutes\":%d}",
                 fanspeed == FANSPEED_HIGH ? "high" : "low", duration_minutes);
    }
    else
    {
        snprintf(response, sizeof(response),
                 "{\"mode\":\"manual\",\"speed\":\"%s\",\"duration_minutes\":null}",
                 fanspeed == FANSPEED_HIGH ? "high" : "low");
    }
    return httpd_resp_sendstr(req, response);
}

esp_err_t http_api_auto_post_handler(httpd_req_t *req)
{
    esp_err_t err = http_api_set_fanspeed_auto();
    if (err != ESP_OK)
        return send_fan_api_error(req, "503 Service Unavailable", esp_err_to_name(err));

    set_fan_api_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"mode\":\"auto\"}");
}

esp_err_t http_api_status_get_handler(httpd_req_t *req)
{
    if (!statemachine_mutex || xSemaphoreTake(statemachine_mutex, pdMS_TO_TICKS(50)) != pdTRUE)
        return send_fan_api_error(req, "503 Service Unavailable", "state machine is unavailable");

    int state = sm_actuals.state;
    int fanspeed = sm_actuals.fanspeed;
    xSemaphoreGive(statemachine_mutex);

    int64_t expires_at_us;
    portENTER_CRITICAL(&manual_override_lock);
    expires_at_us = manual_override_expires_at_us;
    portEXIT_CRITICAL(&manual_override_lock);

    int64_t remaining_us = expires_at_us - esp_timer_get_time();
    int64_t remaining_seconds = remaining_us > 0 ? (remaining_us + 999999) / 1000000 : 0;
    bool manual = state == STATE_NR_MANUAL_HIGH_SPEED || state == STATE_NR_MANUAL_LOW_SPEED;
    bool stopped = state == STATE_NR_STOPPED;
    const char *mode = manual ? "manual" : (stopped ? "stopped" : "auto");
    const char *state_name = state_nr_to_str((state_nr_t)state);
    const char *speed_name = "unknown";

    switch (fanspeed)
    {
    case FANSPEED_LOW:
        speed_name = "low";
        break;
    case FANSPEED_MEDIUM:
        speed_name = "medium";
        break;
    case FANSPEED_HIGH:
        speed_name = "high";
        break;
    }

    set_fan_api_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    char response[192];
    if (manual && expires_at_us > 0)
    {
        snprintf(response, sizeof(response),
                 "{\"mode\":\"%s\",\"state\":\"%s\",\"speed\":\"%s\",\"remaining_seconds\":%lld}",
                 mode, state_name, speed_name, (long long)remaining_seconds);
    }
    else
    {
        snprintf(response, sizeof(response),
                 "{\"mode\":\"%s\",\"state\":\"%s\",\"speed\":\"%s\",\"remaining_seconds\":null}",
                 mode, state_name, speed_name);
    }
    return httpd_resp_sendstr(req, response);
}
