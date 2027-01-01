/*
    This file is part of the OSVentilationIDF project.

    Copyright (C) 2023-2026 Peter Lourens
*/

/**
 * @file http_api.h
 * @brief Public C API for manually selecting common fan speeds.
 *
 * These functions are not registered as HTTP endpoints. They provide a
 * small interface that a future HTTP API handler can call.
 */

#ifndef HTTP_API_H
#define HTTP_API_H

#include <esp_err.h>
#include <esp_http_server.h>
#include <stdbool.h>
#include <stdint.h>

/** @brief Request the configured fan control method to set low speed. */
esp_err_t http_api_set_fanspeed_low(void);

/** @brief Request the configured fan control method to set high speed. */
esp_err_t http_api_set_fanspeed_high(void);

/** @brief Set manual low or high speed until automatic mode is selected. */
esp_err_t http_api_set_fanspeed_manual(int fanspeed);

/**
 * @brief Set manual low or high speed for 30 or 60 minutes.
 *
 * When the duration expires, the state machine returns to the scheduled DAY
 * or NIGHT state.
 *
 * @param fanspeed FANSPEED_LOW or FANSPEED_HIGH.
 * @param duration_minutes 30 or 60.
 * @return ESP_OK when the timed override is accepted.
 */
esp_err_t http_api_set_fanspeed_for_duration(int fanspeed, uint32_t duration_minutes);

/**
 * @brief Resume automatic state machine control.
 *
 * Selects DAY or NIGHT based on the configured day/night schedule. The
 * state machine applies that state's fan speed and other transitions on its
 * next run.
 */
esp_err_t http_api_set_fanspeed_auto(void);

/** @brief State-machine check for expiration of a timed override. */
bool http_api_manual_override_expired(void);

/** @brief HTTP POST handler for /api/fan/manual. */
esp_err_t http_api_manual_post_handler(httpd_req_t *req);

/** @brief HTTP POST handler for /api/fan/auto. */
esp_err_t http_api_auto_post_handler(httpd_req_t *req);

/** @brief HTTP GET handler for /api/fan/status. */
esp_err_t http_api_status_get_handler(httpd_req_t *req);

/** @brief HTTP GET handler for /api/status (system, valves, and sensors overview). */
esp_err_t http_api_overview_get_handler(httpd_req_t *req);

/** @brief HTTP GET handler for /api/valves. */
esp_err_t http_api_valves_get_handler(httpd_req_t *req);

/** @brief HTTP GET handler for /api/sensors. */
esp_err_t http_api_sensors_get_handler(httpd_req_t *req);

/** @brief HTTP GET handler for /api/locations (grouped sensors with linked valves). */
esp_err_t http_api_locations_get_handler(httpd_req_t *req);

/** @brief CORS preflight handler for the HTTP API endpoints. */
esp_err_t http_api_options_handler(httpd_req_t *req);

#endif /* HTTP_API_H */
