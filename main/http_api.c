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
#include "general.h"
#include "globals.h"
#include "statemachine_helper.h"
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <math.h>
#include <nvs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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

typedef struct
{
    int state;
    int fanspeed;
    int co2_sensors_high;
    int rh_sensors_high;
    bool valve_lock;
    char hostname[MEDIUM_CONFIG_ITEM];
    const char *mode;
    const char *state_name;
    const char *speed_name;
    bool has_remaining;
    int64_t remaining_seconds;
} fan_status_snapshot_t;

static esp_err_t read_fan_status_snapshot(fan_status_snapshot_t *out)
{
    if (!out)
        return ESP_ERR_INVALID_ARG;

    if (!statemachine_mutex || xSemaphoreTake(statemachine_mutex, pdMS_TO_TICKS(50)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    memset(out, 0, sizeof(*out));
    out->state = sm_actuals.state;
    out->fanspeed = sm_actuals.fanspeed;
    out->co2_sensors_high = sm_actuals.co2_sensors_high;
    out->rh_sensors_high = sm_actuals.rh_sensors_high;
    out->valve_lock = sm_actuals.valve_lock;
    strncpy(out->hostname, sm_actuals.hostname, sizeof(out->hostname) - 1);
    xSemaphoreGive(statemachine_mutex);

    int64_t expires_at_us;
    portENTER_CRITICAL(&manual_override_lock);
    expires_at_us = manual_override_expires_at_us;
    portEXIT_CRITICAL(&manual_override_lock);

    int64_t remaining_us = expires_at_us - esp_timer_get_time();
    out->remaining_seconds = remaining_us > 0 ? (remaining_us + 999999) / 1000000 : 0;

    bool manual = out->state == STATE_NR_MANUAL_HIGH_SPEED || out->state == STATE_NR_MANUAL_LOW_SPEED;
    bool stopped = out->state == STATE_NR_STOPPED;
    out->mode = manual ? "manual" : (stopped ? "stopped" : "auto");
    out->state_name = state_nr_to_str((state_nr_t)out->state);
    out->has_remaining = manual && expires_at_us > 0;
    out->speed_name = "unknown";

    switch (out->fanspeed)
    {
    case FANSPEED_LOW:
        out->speed_name = "low";
        break;
    case FANSPEED_MEDIUM:
        out->speed_name = "medium";
        break;
    case FANSPEED_HIGH:
        out->speed_name = "high";
        break;
    }

    return ESP_OK;
}

static esp_err_t send_cjson_api_response(httpd_req_t *req, cJSON *root)
{
    if (!root)
        return send_fan_api_error(req, "500 Internal Server Error", "out of memory");

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json)
        return send_fan_api_error(req, "500 Internal Server Error", "failed to serialize JSON");

    set_fan_api_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    cJSON_free(json);
    return err;
}

static void add_rounded_number_or_null(cJSON *obj, const char *key, float value)
{
    if (isfinite(value))
        cJSON_AddNumberToObject(obj, key, (double)(roundf(value * 100.0f) / 100.0f));
    else
        cJSON_AddNullToObject(obj, key);
}

static cJSON *build_sensor_readings_json(const float sample[DATA_FIELDS])
{
    cJSON *readings = cJSON_CreateObject();
    if (!readings)
        return NULL;

    add_rounded_number_or_null(readings, "temperature", sample[IDX_TEMP]);
    add_rounded_number_or_null(readings, "humidity", sample[IDX_HUMIDITY]);
    add_rounded_number_or_null(readings, "co2", sample[IDX_CO2]);
    add_rounded_number_or_null(readings, "pressure", sample[IDX_PRESSURE]);
    add_rounded_number_or_null(readings, "gas_resistance", sample[IDX_GAS_RES]);
    return readings;
}

static cJSON *build_valves_json_array(void)
{
    cJSON *valves = cJSON_CreateArray();
    if (!valves)
        return NULL;

    int32_t ram_positions[MAX_VALVE_COUNT] = {0};
    if (valve_control_data_mutex && xSemaphoreTake(valve_control_data_mutex, pdMS_TO_TICKS(50)) == pdTRUE)
    {
        for (int i = 0; i < MAX_VALVE_COUNT; ++i)
            ram_positions[i] = valvecontroldata.actual_valve_position[i];
        xSemaphoreGive(valve_control_data_mutex);
    }

    nvs_handle_t nvs;
    bool nvs_opened = (nvs_open("valves", NVS_READONLY, &nvs) == ESP_OK);

    for (int i = 0; i < MAX_VALVE_COUNT; ++i)
    {
        char key[16];
        snprintf(key, sizeof(key), "valve%d", i);

        int32_t pos = ram_positions[i];
        if (nvs_opened)
        {
            int32_t nvs_pos = 0;
            if (nvs_get_i32(nvs, key, &nvs_pos) == ESP_OK)
                pos = nvs_pos;
        }
        if (pos < 0)
            pos = 0;
        if (pos > 24)
            pos = 24;

        cJSON *entry = cJSON_CreateObject();
        if (!entry)
        {
            if (nvs_opened)
                nvs_close(nvs);
            cJSON_Delete(valves);
            return NULL;
        }
        cJSON_AddNumberToObject(entry, "id", i);
        cJSON_AddStringToObject(entry, "name", key);
        cJSON_AddNumberToObject(entry, "position", (double)pos);
        cJSON_AddItemToArray(valves, entry);
    }

    if (nvs_opened)
        nvs_close(nvs);

    return valves;
}

static cJSON *build_sensors_json_array(void)
{
    cJSON *sensors = cJSON_CreateArray();
    if (!sensors)
        return NULL;

    const size_t cfg_bytes = sizeof(bus_sensor_t) * MAX_I2C_BUSES * CHANNELS_PER_BUS;
    const size_t snap_bytes = sizeof(float[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS]);

    bus_sensor_t (*cfg_snap)[CHANNELS_PER_BUS] = heap_caps_calloc(1, cfg_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    float (*raw_snap)[CHANNELS_PER_BUS][DATA_FIELDS] = heap_caps_calloc(1, snap_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    float (*avg_snap)[CHANNELS_PER_BUS][DATA_FIELDS] = heap_caps_calloc(1, snap_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (!cfg_snap || !raw_snap || !avg_snap)
    {
        heap_caps_free(cfg_snap);
        heap_caps_free(raw_snap);
        heap_caps_free(avg_snap);
        cJSON_Delete(sensors);
        return NULL;
    }

    if (sensor_cfg_mutex && xSemaphoreTake(sensor_cfg_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        memcpy(cfg_snap[0], bus0_sensor_settings, sizeof(bus0_sensor_settings));
        memcpy(cfg_snap[1], bus1_sensor_settings, sizeof(bus1_sensor_settings));
        xSemaphoreGive(sensor_cfg_mutex);
    }

    bool raw_ready = false;
    bool avg_ready = false;
    if (sensors_queues_ready && sensor_avg_item_size == snap_bytes)
    {
        if (sensor_queue != NULL && xQueuePeek(sensor_queue, raw_snap, pdMS_TO_TICKS(50)) == pdTRUE)
            raw_ready = true;
        if (sensor_avg_queue != NULL && xQueuePeek(sensor_avg_queue, avg_snap, pdMS_TO_TICKS(50)) == pdTRUE)
            avg_ready = true;
    }

    for (int bus = 0; bus < MAX_I2C_BUSES; ++bus)
    {
        for (int slot = 0; slot < CHANNELS_PER_BUS; ++slot)
        {
            const bus_sensor_t *cfg = &cfg_snap[bus][slot];
            bool configured = (cfg->type[0] != '\0' && strcasecmp(cfg->type, "None") != 0);
            bool raw_valid = raw_ready && raw_snap[bus][slot][IDX_VALID] == 1.0f;
            bool avg_valid = avg_ready && avg_snap[bus][slot][IDX_VALID] == 1.0f;

            if (!configured && !raw_valid && !avg_valid)
                continue;

            char sensor_id[16];
            snprintf(sensor_id, sizeof(sensor_id), "b%ds%d", bus, slot);

            cJSON *item = cJSON_CreateObject();
            if (!item)
            {
                heap_caps_free(cfg_snap);
                heap_caps_free(raw_snap);
                heap_caps_free(avg_snap);
                cJSON_Delete(sensors);
                return NULL;
            }

            cJSON_AddNumberToObject(item, "bus", bus);
            cJSON_AddNumberToObject(item, "slot", slot);
            cJSON_AddStringToObject(item, "id", sensor_id);
            cJSON_AddStringToObject(item, "type", cfg->type[0] ? cfg->type : "None");
            cJSON_AddStringToObject(item, "valve", cfg->valve[0] ? cfg->valve : "None");
            cJSON_AddStringToObject(item, "location", cfg->location);
            cJSON_AddBoolToObject(item, "rh_enabled", cfg->rh_enabled);
            cJSON_AddBoolToObject(item, "co2_enabled", cfg->co2_enabled);
            cJSON_AddBoolToObject(item, "valid", raw_valid || avg_valid);

            if (avg_valid)
                cJSON_AddItemToObject(item, "avg", build_sensor_readings_json(avg_snap[bus][slot]));
            else
                cJSON_AddNullToObject(item, "avg");

            if (raw_valid)
                cJSON_AddItemToObject(item, "raw", build_sensor_readings_json(raw_snap[bus][slot]));
            else
                cJSON_AddNullToObject(item, "raw");

            cJSON_AddItemToArray(sensors, item);
        }
    }

    heap_caps_free(cfg_snap);
    heap_caps_free(raw_snap);
    heap_caps_free(avg_snap);
    return sensors;
}

static cJSON *find_or_create_location(cJSON *locations, const char *name)
{
    cJSON *location = NULL;
    cJSON_ArrayForEach(location, locations)
    {
        const cJSON *existing_name = cJSON_GetObjectItemCaseSensitive(location, "location");
        if (cJSON_IsString(existing_name) && strcmp(existing_name->valuestring, name) == 0)
            return location;
    }

    location = cJSON_CreateObject();
    cJSON *sensors = cJSON_CreateArray();
    if (!location || !sensors)
    {
        cJSON_Delete(location);
        cJSON_Delete(sensors);
        return NULL;
    }

    if (!cJSON_AddStringToObject(location, "location", name))
    {
        cJSON_Delete(location);
        cJSON_Delete(sensors);
        return NULL;
    }

    if (!cJSON_AddItemToObject(location, "sensors", sensors))
    {
        cJSON_Delete(location);
        cJSON_Delete(sensors);
        return NULL;
    }

    if (!cJSON_AddItemToArray(locations, location))
    {
        cJSON_Delete(location);
        return NULL;
    }

    return location;
}

static cJSON *build_location_valve_json(const cJSON *valves, const char *name)
{
    if (!name || name[0] == '\0' || strcasecmp(name, "None") == 0)
        return cJSON_CreateNull();

    const cJSON *matched_valve = NULL;
    const cJSON *valve = NULL;
    cJSON_ArrayForEach(valve, valves)
    {
        const cJSON *valve_name = cJSON_GetObjectItemCaseSensitive(valve, "name");
        if (cJSON_IsString(valve_name) && strcmp(valve_name->valuestring, name) == 0)
        {
            matched_valve = valve;
            break;
        }
    }

    cJSON *result = cJSON_CreateObject();
    if (!result)
        return NULL;

    const cJSON *position = matched_valve
                               ? cJSON_GetObjectItemCaseSensitive(matched_valve, "position")
                               : NULL;
    bool added = cJSON_AddStringToObject(result, "id", name) != NULL;
    if (added)
        added = (cJSON_IsNumber(position)
                     ? cJSON_AddNumberToObject(result, "position", position->valuedouble)
                     : cJSON_AddNullToObject(result, "position")) != NULL;
    if (added)
        added = cJSON_AddStringToObject(result, "availability", matched_valve ? "online" : "unknown") != NULL;

    if (!added)
    {
        cJSON_Delete(result);
        return NULL;
    }

    return result;
}

esp_err_t http_api_locations_get_handler(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *locations = cJSON_CreateArray();
    cJSON *valves = build_valves_json_array();
    cJSON *sensors = build_sensors_json_array();
    if (!root || !locations || !valves || !sensors)
    {
        cJSON_Delete(root);
        cJSON_Delete(locations);
        cJSON_Delete(valves);
        cJSON_Delete(sensors);
        return send_fan_api_error(req, "500 Internal Server Error", "out of memory");
    }

    cJSON *sensor = NULL;
    cJSON_ArrayForEach(sensor, sensors)
    {
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(sensor, "type");
        const cJSON *location_name = cJSON_GetObjectItemCaseSensitive(sensor, "location");
        const cJSON *valve_name = cJSON_GetObjectItemCaseSensitive(sensor, "valve");
        if (!cJSON_IsString(type) || strcasecmp(type->valuestring, "None") == 0 ||
            !cJSON_IsString(location_name))
        {
            continue;
        }

        cJSON *location = find_or_create_location(locations, location_name->valuestring);
        cJSON *sensor_copy = cJSON_Duplicate(sensor, true);
        if (!location || !sensor_copy)
        {
            cJSON_Delete(sensor_copy);
            goto out_of_memory;
        }

        cJSON_DeleteItemFromObjectCaseSensitive(sensor_copy, "location");
        cJSON *valve_data = build_location_valve_json(
            valves, cJSON_IsString(valve_name) ? valve_name->valuestring : NULL);
        if (!valve_data ||
            !cJSON_ReplaceItemInObjectCaseSensitive(sensor_copy, "valve", valve_data))
        {
            cJSON_Delete(valve_data);
            cJSON_Delete(sensor_copy);
            goto out_of_memory;
        }

        cJSON *location_sensors = cJSON_GetObjectItemCaseSensitive(location, "sensors");
        if (!cJSON_IsArray(location_sensors) ||
            !cJSON_AddItemToArray(location_sensors, sensor_copy))
        {
            cJSON_Delete(sensor_copy);
            goto out_of_memory;
        }
    }

    cJSON_Delete(valves);
    cJSON_Delete(sensors);
    if (!cJSON_AddItemToObject(root, "locations", locations))
    {
        cJSON_Delete(root);
        cJSON_Delete(locations);
        return send_fan_api_error(req, "500 Internal Server Error", "failed to build locations response");
    }
    return send_cjson_api_response(req, root);

out_of_memory:
    cJSON_Delete(root);
    cJSON_Delete(locations);
    cJSON_Delete(valves);
    cJSON_Delete(sensors);
    return send_fan_api_error(req, "500 Internal Server Error", "failed to build locations response");
}

esp_err_t http_api_status_get_handler(httpd_req_t *req)
{
    fan_status_snapshot_t snap;
    if (read_fan_status_snapshot(&snap) != ESP_OK)
        return send_fan_api_error(req, "503 Service Unavailable", "state machine is unavailable");

    set_fan_api_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    char response[192];
    if (snap.has_remaining)
    {
        snprintf(response, sizeof(response),
                 "{\"mode\":\"%s\",\"state\":\"%s\",\"speed\":\"%s\",\"remaining_seconds\":%lld}",
                 snap.mode, snap.state_name, snap.speed_name, (long long)snap.remaining_seconds);
    }
    else
    {
        snprintf(response, sizeof(response),
                 "{\"mode\":\"%s\",\"state\":\"%s\",\"speed\":\"%s\",\"remaining_seconds\":null}",
                 snap.mode, snap.state_name, snap.speed_name);
    }
    return httpd_resp_sendstr(req, response);
}

esp_err_t http_api_overview_get_handler(httpd_req_t *req)
{
    fan_status_snapshot_t snap;
    if (read_fan_status_snapshot(&snap) != ESP_OK)
        return send_fan_api_error(req, "503 Service Unavailable", "state machine is unavailable");

    char uptime[32] = {0};
    char date_time[64] = {0};
    formatted_uptime(uptime, sizeof(uptime));
    formatted_daydatetime(date_time, sizeof(date_time));

    cJSON *root = cJSON_CreateObject();
    cJSON *system = cJSON_CreateObject();
    cJSON *valves = build_valves_json_array();
    cJSON *sensors = build_sensors_json_array();
    if (!root || !system || !valves || !sensors)
    {
        cJSON_Delete(root);
        cJSON_Delete(system);
        cJSON_Delete(valves);
        cJSON_Delete(sensors);
        return send_fan_api_error(req, "500 Internal Server Error", "out of memory");
    }

    cJSON_AddStringToObject(system, "mode", snap.mode);
    cJSON_AddStringToObject(system, "state", snap.state_name);
    cJSON_AddStringToObject(system, "speed", snap.speed_name);
    cJSON_AddNumberToObject(system, "fanspeed", snap.fanspeed);
    if (snap.has_remaining)
        cJSON_AddNumberToObject(system, "remaining_seconds", (double)snap.remaining_seconds);
    else
        cJSON_AddNullToObject(system, "remaining_seconds");
    cJSON_AddNumberToObject(system, "co2_sensors_high", snap.co2_sensors_high);
    cJSON_AddNumberToObject(system, "rh_sensors_high", snap.rh_sensors_high);
    cJSON_AddBoolToObject(system, "valve_lock", snap.valve_lock);

    cJSON_AddStringToObject(root, "uptime", uptime);
    cJSON_AddStringToObject(root, "date_time", date_time);
    cJSON_AddStringToObject(root, "hostname", snap.hostname);
    cJSON_AddItemToObject(root, "system", system);
    cJSON_AddItemToObject(root, "valves", valves);
    cJSON_AddItemToObject(root, "sensors", sensors);

    return send_cjson_api_response(req, root);
}

esp_err_t http_api_valves_get_handler(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *valves = build_valves_json_array();
    if (!root || !valves)
    {
        cJSON_Delete(root);
        cJSON_Delete(valves);
        return send_fan_api_error(req, "500 Internal Server Error", "out of memory");
    }

    cJSON_AddItemToObject(root, "valves", valves);
    return send_cjson_api_response(req, root);
}

esp_err_t http_api_sensors_get_handler(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *sensors = build_sensors_json_array();
    if (!root || !sensors)
    {
        cJSON_Delete(root);
        cJSON_Delete(sensors);
        return send_fan_api_error(req, "500 Internal Server Error", "out of memory");
    }

    cJSON_AddItemToObject(root, "sensors", sensors);
    return send_cjson_api_response(req, root);
}
