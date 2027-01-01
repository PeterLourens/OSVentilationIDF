/*
	This file is part of the OSVentilationIDF project.

	Copyright (C) 2023-2026 Peter Lourens
*/

/**
 * @file mqtt.c
 * @brief MQTT client implementation and Home Assistant discovery publishing logic.
 */

#include <esp_attr.h>
#include "mqtt.h"
#include "cJSON.h"

#include <math.h>
#include <stdlib.h>

static const char *TAG = "mqtt";

#define MQTT_LOCATIONS_NAMESPACE "mqttlocs"
#define MQTT_LOCATIONS_MANIFEST_KEY "topics"
#define MQTT_LOCATIONS_MANIFEST_MAX_SIZE 4096
#define MQTT_LOCATION_SEGMENT_SIZE (LARGE_CONFIG_ITEM * 3 + 1)

static esp_mqtt_client_handle_t s_mqtt_client = NULL;
static bool s_mqtt_started = false;
static bool s_mqtt_connected = false;
static char mqtt_node_id[64] = {0}; // Cached node id (derived from sm_actuals.hostname or fallback)
static SemaphoreHandle_t s_mqtt_lifecycle_mutex = NULL;

static volatile bool s_discovery_requested = false;

static bool mqtt_lifecycle_lock(TickType_t timeout)
{
	return s_mqtt_lifecycle_mutex != NULL &&
		xSemaphoreTake(s_mqtt_lifecycle_mutex, timeout) == pdTRUE;
}

static int mqtt_publish_safe(const char *topic, const char *payload, int len, int qos, int retain)
{
	if (!mqtt_lifecycle_lock(pdMS_TO_TICKS(100)))
		return -1;

	if (!s_mqtt_client || !s_mqtt_connected)
	{
		xSemaphoreGive(s_mqtt_lifecycle_mutex);
		return -1;
	}

	int result = esp_mqtt_client_publish(s_mqtt_client, topic, payload, len, qos, retain);
	xSemaphoreGive(s_mqtt_lifecycle_mutex);
	return result;
}

// Global snapshots to avoid large stack allocations
EXT_RAM_BSS_ATTR static float s_raw_snapshot[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS];
EXT_RAM_BSS_ATTR static float s_avg_snapshot[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS];
EXT_RAM_BSS_ATTR static float s_discovery_snapshot[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS];

// Protects snapshot access
static SemaphoreHandle_t s_mqtt_snapshot_mutex = NULL;

// Retained publish helper
static inline void mqtt_pubs_retained(const char *topic, const char *value)
{
	if (!value)
	{
		LOGW(TAG, "mqtt_pubs_retained: NULL value for topic %s", topic);
		return;
	}
	int err = mqtt_publish_safe(topic, value, 0, 0, 1);
	if (err < 0)
	{
		LOGW(TAG, "mqtt_pubs_retained: publish failed for topic %s", topic);
	}
	else
	{
		// Successful publish queued/sent — count as network activity
		net_mgr_notify_eth_activity();
	}
}

// Publish discovery config for a sensor entity
static void mqtt_publish_ha_sensor(const char *node_id, const char *object_id, const char *name, const char *unit, const char *device_class, const char *state_topic, const char *value_template, const char *unique_id, const char *icon)
{
	char payload[500] = {0};
	char topic[200] = {0};

	snprintf(topic, sizeof(topic),
			 "homeassistant/sensor/%s/%s/config",
			 node_id, object_id);

	// Base fields
	snprintf(payload, sizeof(payload),
			 "{"
			 "\"name\":\"%s\","
			 "\"state_topic\":\"%s\","
			 "\"unique_id\":\"%s\","
			 "\"value_template\":\"%s\"",
			 name,
			 state_topic,
			 unique_id,
			 value_template ? value_template : "{{ value }}");

	// Optional fields are appended with a leading comma
	if (unit)
	{
		strlcat(payload, ",\"unit_of_measurement\":\"", sizeof(payload));
		strlcat(payload, unit, sizeof(payload));
		strlcat(payload, "\"", sizeof(payload));
	}

	if (device_class)
	{
		strlcat(payload, ",\"device_class\":\"", sizeof(payload));
		strlcat(payload, device_class, sizeof(payload));
		strlcat(payload, "\"", sizeof(payload));
	}

	if (icon)
	{
		strlcat(payload, ",\"icon\":\"", sizeof(payload));
		strlcat(payload, icon, sizeof(payload));
		strlcat(payload, "\"", sizeof(payload));
	}

	// Device block (always present, prepend with comma)
	strlcat(payload,
			",\"device\":{"
			"\"identifiers\":[\"",
			sizeof(payload));
	strlcat(payload, node_id, sizeof(payload));
	strlcat(payload,
			"\"],"
			"\"name\":\"",
			sizeof(payload));
	strlcat(payload, node_id, sizeof(payload));
	strlcat(payload,
			"\",\"model\":\"OSVentilationIDF\","
			"\"manufacturer\":\"Peter Lourens\""
			"}"
			"}",
			sizeof(payload));

	mqtt_pubs_retained(topic, payload);
}

// Publish discovery config for a valve sensor (position + availability)
static void mqtt_publish_ha_valve_sensor(const char *node_id, const char *object_id, const char *name, const char *state_topic, const char *availability_topic, const char *unique_id)
{
	char payload[768];
	char topic[200];

	snprintf(topic, sizeof(topic),
			 "homeassistant/sensor/%s/%s/config",
			 node_id, object_id);

	int payload_len = snprintf(payload, sizeof(payload),
			 "{"
			 "\"name\":\"%s\","
			 "\"unique_id\":\"%s\","
			 "\"state_topic\":\"%s\","
			 "\"availability_topic\":\"%s\","
			 "\"icon\":\"mdi:valve\","
			 "\"device\":{"
			 "\"identifiers\":[\"%s\"],"
			 "\"name\":\"%s\","
			 "\"model\":\"OSVentilationIDF\","
			 "\"manufacturer\":\"Peter Lourens\""
			 "}"
			 "}",
			 name, unique_id,
			 state_topic, availability_topic,
			 node_id, node_id);
	if (payload_len < 0 || (size_t)payload_len >= sizeof(payload))
	{
		LOGE(TAG, "Valve discovery payload truncated for %s", object_id);
		return;
	}

	mqtt_pubs_retained(topic, payload);
}

// Helper function to publish Home Assistant discovery config for one sensor
static void mqtt_publish_discovery_for_sensor(int bus, int slot, const char *base, const char *node_id, const float snapshot[DATA_FIELDS])
{
	if (!snapshot || snapshot[IDX_VALID] != 1.0f)
		return;

	char state_topic[200];
	char object_id[60];
	char unique_id[120];
	char name[60];

	// TEMPERATURE
	snprintf(state_topic, sizeof(state_topic),
			 "%s/sensors/bus%d/slot%d/avg/temperature", base, bus, slot);
	snprintf(object_id, sizeof(object_id),
			 "bus%d_slot%d_temperature", bus, slot);
	snprintf(unique_id, sizeof(unique_id),
			 "%s_%s", node_id, object_id);
	snprintf(name, sizeof(name),
			 "Bus%d Slot%d Temperature", bus, slot);

	mqtt_publish_ha_sensor(node_id, object_id, name,
						   "°C", "temperature",
						   state_topic, "{{ value }}",
						   unique_id, "mdi:thermometer");

	// HUMIDITY
	snprintf(state_topic, sizeof(state_topic),
			 "%s/sensors/bus%d/slot%d/avg/humidity", base, bus, slot);
	snprintf(object_id, sizeof(object_id),
			 "bus%d_slot%d_humidity", bus, slot);
	snprintf(unique_id, sizeof(unique_id),
			 "%s_%s", node_id, object_id);
	snprintf(name, sizeof(name),
			 "Bus%d Slot%d Humidity", bus, slot);

	mqtt_publish_ha_sensor(node_id, object_id, name,
						   "%", "humidity",
						   state_topic, "{{ value }}",
						   unique_id, "mdi:water-percent");

	// CO2 (ONLY SCD40/SCD41)
	if (sensor_supports_co2(bus, slot) && snapshot[IDX_CO2] > 0.0f)
	{
		snprintf(state_topic, sizeof(state_topic),
				 "%s/sensors/bus%d/slot%d/avg/co2", base, bus, slot);
		snprintf(object_id, sizeof(object_id),
				 "bus%d_slot%d_co2", bus, slot);
		snprintf(unique_id, sizeof(unique_id),
				 "%s_%s", node_id, object_id);
		snprintf(name, sizeof(name),
				 "Bus%d Slot%d CO2", bus, slot);

		mqtt_publish_ha_sensor(node_id, object_id, name, "ppm", "carbon_dioxide", state_topic, "{{ value }}", unique_id, "mdi:molecule-co2");
	}
}

// Helper function to publish Home Assistant discovery config for one valve
static void mqtt_publish_discovery_for_valve(int id, const char *base, const char *node_id)
{
	char state_topic[150];
	char availability_topic[150];
	char object_id[60];
	char unique_id[120];
	char name[60];

	snprintf(state_topic, sizeof(state_topic), "%s/valve%d/position", base, id);
	snprintf(availability_topic, sizeof(availability_topic), "%s/valve%d/availability", base, id);
	snprintf(object_id, sizeof(object_id), "valve_%d_position", id);
	snprintf(unique_id, sizeof(unique_id), "%s_%s", node_id, object_id);
	snprintf(name, sizeof(name), "Valve %d Position", id);

	mqtt_publish_ha_valve_sensor(node_id, object_id, name, state_topic, availability_topic, unique_id);
}

// Helper function to publish Home Assistant discovery config for system-level sensors (state, fan speed)
static void mqtt_publish_discovery_for_system(const char *base, const char *node_id)
{
	char object_id[40];
	char unique_id[120];
	char state_topic[150];

	// System state
	strcpy(object_id, "system_state");
	snprintf(unique_id, sizeof(unique_id), "%s_%s", node_id, object_id);
	snprintf(state_topic, sizeof(state_topic), "%s/system/state", base);

	mqtt_publish_ha_sensor(node_id, object_id, "OSVentilation System State",
						   NULL, NULL, state_topic, "{{ value }}",
						   unique_id, "mdi:information-outline");

	// Fan speed
	strcpy(object_id, "system_fanspeed");
	snprintf(unique_id, sizeof(unique_id), "%s_%s", node_id, object_id);
	snprintf(state_topic, sizeof(state_topic), "%s/system/fanspeed", base);

	mqtt_publish_ha_sensor(node_id, object_id, "OSVentilation Fan Speed",
						   NULL, NULL, state_topic, "{{ value }}",
						   unique_id, "mdi:fan");

	// Uptime
	strcpy(object_id, "system_uptime");
	snprintf(unique_id, sizeof(unique_id), "%s_%s", node_id, object_id);
	snprintf(state_topic, sizeof(state_topic), "%s/system/uptime", base);

	mqtt_publish_ha_sensor(node_id, object_id, "OSVentilation Uptime",
						   NULL, NULL, state_topic, "{{ value }}",
						   unique_id, "mdi:clock-start");
}

// Helpers for publishing
static inline void mqtt_pubf(const char *topic, float value)
{
	char payload[32];
	snprintf(payload, sizeof(payload), "%.2f", value);

	int err = mqtt_publish_safe(topic, payload, 0, 1, 0);
	if (err < 0)
	{
		LOGW(TAG, "mqtt_pubf: publish failed for topic %s", topic);
	}
	else
	{
		net_mgr_notify_eth_activity();
	}
}

// Publish string value to MQTT
static inline void mqtt_pubs(const char *topic, const char *value)
{
	if (!value)
	{
		LOGW(TAG, "mqtt_pubs: NULL value for topic %s", topic);
		return;
	}

	int err = mqtt_publish_safe(topic, value, 0, 1, 0);
	if (err < 0)
	{
		LOGW(TAG, "mqtt_pubs: publish failed for topic %s", topic);
	}
	else
	{
		net_mgr_notify_eth_activity();
	}
}

// Publish integer value to MQTT
static inline void mqtt_pubi(const char *topic, int value)
{
	char payload[16];
	snprintf(payload, sizeof(payload), "%d", value);

	int err = mqtt_publish_safe(topic, payload, 0, 1, 0);
	if (err < 0)
	{
		LOGW(TAG, "mqtt_pubi: publish failed for topic %s", topic);
	}
	else
	{
		net_mgr_notify_eth_activity();
	}
}

static inline void mqtt_topic(char *out, size_t out_sz, const char *base, int bus, int slot, const char *type, const char *field)
{
	snprintf(out, out_sz, "%s/sensors/bus%d/slot%d/%s/%s", base, bus, slot, type, field);
}

static void mqtt_publish_one_sensor(int bus, int slot, const float raw[DATA_FIELDS], const float avg[DATA_FIELDS], const char *base)
{
	char topic[200];

	if (!base)
		return;

	// Validate indices and valid flag
	if (bus < 0 || bus >= MAX_I2C_BUSES || slot < 0 || slot >= CHANNELS_PER_BUS)
		return;

	if (raw[IDX_VALID] != 1.0f)
		return;

	// RAW
	mqtt_topic(topic, sizeof(topic), base, bus, slot, "raw", "temperature");
	mqtt_pubf(topic, raw[IDX_TEMP]);

	mqtt_topic(topic, sizeof(topic), base, bus, slot, "raw", "humidity");
	mqtt_pubf(topic, raw[IDX_HUMIDITY]);

	if (raw[IDX_CO2] > 0.0f)
	{
		mqtt_topic(topic, sizeof(topic), base, bus, slot, "raw", "co2");
		mqtt_pubf(topic, raw[IDX_CO2]);
	}

	mqtt_topic(topic, sizeof(topic), base, bus, slot, "raw", "pressure");
	mqtt_pubf(topic, raw[IDX_PRESSURE]);

	mqtt_topic(topic, sizeof(topic), base, bus, slot, "raw", "gas_resistance");
	mqtt_pubf(topic, raw[IDX_GAS_RES]);

	// AVG
	mqtt_topic(topic, sizeof(topic), base, bus, slot, "avg", "temperature");
	mqtt_pubf(topic, avg[IDX_TEMP]);

	mqtt_topic(topic, sizeof(topic), base, bus, slot, "avg", "humidity");
	mqtt_pubf(topic, avg[IDX_HUMIDITY]);

	if (avg[IDX_CO2] > 0.0f)
	{
		mqtt_topic(topic, sizeof(topic), base, bus, slot, "avg", "co2");
		mqtt_pubf(topic, avg[IDX_CO2]);
	}

	mqtt_topic(topic, sizeof(topic), base, bus, slot, "avg", "pressure");
	mqtt_pubf(topic, avg[IDX_PRESSURE]);

	mqtt_topic(topic, sizeof(topic), base, bus, slot, "avg", "gas_resistance");
	mqtt_pubf(topic, avg[IDX_GAS_RES]);
}

static void mqtt_publish_one_valve(int id, const char *base)
{
	if (!base)
		return;

	char topic[200];
	int32_t pos = 0;

	nvs_handle_t nvs;
	if (nvs_open("valves", NVS_READONLY, &nvs) != ESP_OK)
	{
		LOGW(TAG, "mqtt_publish_one_valve: cannot open NVS for valve %d", id);
		return;
	}

	char key[16];
	snprintf(key, sizeof(key), "valve%d", id);
	if (nvs_get_i32(nvs, key, &pos) != ESP_OK)
		pos = 0;
	nvs_close(nvs);

	// Clamp position
	if (pos < 0)
		pos = 0;
	if (pos > 24)
		pos = 24;

	snprintf(topic, sizeof(topic), "%s/valve%d/position", base, id);
	mqtt_pubi(topic, pos);

	snprintf(topic, sizeof(topic), "%s/valve%d/availability", base, id);
	mqtt_pubs(topic, "online");
}

// Node id helper: prefer sm_actuals.hostname, then mqtt base topic, then MAC address, then final fallback
static void sanitize_node(char *dst, const char *src, size_t dst_len)
{
	if (!dst || !src || dst_len == 0)
		return;

	size_t i = 0;
	for (; *src && i + 1 < dst_len; ++src)
	{
		char c = *src;
		if (isalnum((unsigned char)c) || c == '-' || c == '_')
			dst[i++] = (char)tolower((unsigned char)c);
		else
			dst[i++] = '_';
	}
	dst[i] = '\0';
}

static void format_mac_compact(uint8_t mac[6], char *out, size_t out_len)
{
	if (!out || out_len < 13)
		return;
	snprintf(out, out_len, "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void mqtt_request_homeassistant_discovery(void)
{
	s_discovery_requested = true;
}

bool mqtt_discovery_requested(void)
{
	return s_discovery_requested;
}

void mqtt_clear_discovery_request(void)
{
	s_discovery_requested = false;
}

void mqtt_set_connected(bool state)
{
	s_mqtt_connected = state;
}

bool mqtt_is_connected(void)
{
	return s_mqtt_connected;
}

bool mqtt_is_enabled_in_config(void)
{
	bool enabled = false;

	if (mqtt_config_mutex && xSemaphoreTake(mqtt_config_mutex, pdMS_TO_TICKS(100)) == pdTRUE)
	{
		enabled = strcmp(mqtt_config.enable_mqtt, "On") == 0;
		xSemaphoreGive(mqtt_config_mutex);
	}

	return enabled;
}

esp_mqtt_client_handle_t mqtt_get_client(void)
{
	return s_mqtt_client;
}

esp_err_t mqtt_start(const MQTT_config_t *cfg)
{
	if (s_mqtt_lifecycle_mutex == NULL)
		s_mqtt_lifecycle_mutex = xSemaphoreCreateMutex();
	if (s_mqtt_lifecycle_mutex == NULL)
		return ESP_ERR_NO_MEM;

	if (!mqtt_is_enabled_in_config())
	{
		LOGI(TAG, "mqtt_start: disabled by configuration");
		return ESP_ERR_INVALID_STATE;
	}

	if (s_mqtt_started)
	{
		LOGI(TAG, "mqtt_start: already started");
		return ESP_OK;
	}

	if (!cfg)
	{
		LOGE(TAG, "mqtt_start: cfg is NULL");
		return ESP_ERR_INVALID_ARG;
	}

	char uri[128] = {0};

	// Prefer cfg->uri if it already contains a scheme
	if (cfg->uri[0] != '\0')
	{
		strlcpy(uri, cfg->uri, sizeof(uri));
	}
	else if (cfg->mqtt_server[0] != '\0' && cfg->mqtt_port[0] != '\0')
	{
		// Backward‑compatible: build mqtt://host:port
		snprintf(uri, sizeof(uri), "mqtt://%s:%s", cfg->mqtt_server, cfg->mqtt_port);

		// Also store into global config so future snapshots have a proper URI
		if (mqtt_config_mutex && xSemaphoreTake(mqtt_config_mutex, pdMS_TO_TICKS(50)) == pdTRUE)
		{
			strlcpy(mqtt_config.uri, uri, sizeof(mqtt_config.uri));
			xSemaphoreGive(mqtt_config_mutex);
		}
	}
	else
	{
		LOGE(TAG, "mqtt_start: no valid URI or server/port in config");
		return ESP_ERR_INVALID_ARG;
	}

	LOGI(TAG, "mqtt_start: using URI '%s'", uri);

	esp_mqtt_client_config_t mqtt_cfg = {
		.broker.address.uri = uri,
		.credentials.username = cfg->username,
		.credentials.authentication.password = cfg->password,
		.session.keepalive = cfg->keepalive,
		.session.last_will.topic = cfg->will_topic,
		.session.last_will.msg = cfg->will_message,
		.session.last_will.qos = cfg->will_qos,
		.session.last_will.retain = cfg->will_retain,
	};
	if (!mqtt_lifecycle_lock(pdMS_TO_TICKS(100)))
		return ESP_ERR_TIMEOUT;

	s_mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
	if (s_mqtt_client == NULL)
	{
		LOGE(TAG, "esp_mqtt_client_init failed");
		xSemaphoreGive(s_mqtt_lifecycle_mutex);
		return ESP_FAIL;
	}

	esp_err_t err = esp_mqtt_client_register_event(
		s_mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_forwarder, NULL);
	if (err != ESP_OK)
	{
		LOGE(TAG, "esp_mqtt_client_register_event failed: %s", esp_err_to_name(err));
		esp_mqtt_client_destroy(s_mqtt_client);
		s_mqtt_client = NULL;
		xSemaphoreGive(s_mqtt_lifecycle_mutex);
		return err;
	}

	err = esp_mqtt_client_start(s_mqtt_client);
	if (err != ESP_OK)
	{
		LOGE(TAG, "esp_mqtt_client_start failed: %s", esp_err_to_name(err));
		esp_mqtt_client_destroy(s_mqtt_client);
		s_mqtt_client = NULL;
		xSemaphoreGive(s_mqtt_lifecycle_mutex);
		return err;
	}

	// Create snapshot mutex if not already created
	if (s_mqtt_snapshot_mutex == NULL)
	{
		s_mqtt_snapshot_mutex = xSemaphoreCreateMutex();
		if (s_mqtt_snapshot_mutex == NULL)
		{
			LOGW(TAG, "mqtt_start: failed to create snapshot mutex");
			// Not fatal: continue but publishing will be guarded by checks
		}
	}

	s_mqtt_started = true;
	xSemaphoreGive(s_mqtt_lifecycle_mutex);
	LOGI(TAG, "MQTT client started");
	return ESP_OK;
}

esp_err_t mqtt_stop(void)
{
	if (s_mqtt_lifecycle_mutex == NULL)
		return ESP_OK;

	if (!mqtt_lifecycle_lock(pdMS_TO_TICKS(5000)))
		return ESP_ERR_TIMEOUT;

	if (!s_mqtt_started || s_mqtt_client == NULL)
	{
		LOGW(TAG, "mqtt_stop: not started");
		xSemaphoreGive(s_mqtt_lifecycle_mutex);
		return ESP_OK;
	}

	// Make sure publishers see us as down
	s_mqtt_connected = false;

	esp_err_t err = esp_mqtt_client_stop(s_mqtt_client);
	if (err != ESP_OK)
	{
		LOGE(TAG, "esp_mqtt_client_stop failed: %s", esp_err_to_name(err));
	}

	err = esp_mqtt_client_destroy(s_mqtt_client);
	if (err != ESP_OK)
	{
		LOGE(TAG, "esp_mqtt_client_destroy failed: %s", esp_err_to_name(err));
	}

	s_mqtt_client = NULL;
	s_mqtt_started = false;
	xSemaphoreGive(s_mqtt_lifecycle_mutex);
	LOGI(TAG, "MQTT client stopped");
	return ESP_OK;
}

int mqtt_publish(const char *topic, const char *data, int len, int qos, int retain)
{
	return mqtt_publish_safe(topic, data, len, qos, retain);
}

int mqtt_subscribe(const char *topic, int qos)
{
	if (!mqtt_lifecycle_lock(pdMS_TO_TICKS(100)))
		return -1;

	if (!s_mqtt_client)
	{
		xSemaphoreGive(s_mqtt_lifecycle_mutex);
		return -1;
	}

	int result = esp_mqtt_client_subscribe(s_mqtt_client, topic, qos);
	xSemaphoreGive(s_mqtt_lifecycle_mutex);
	return result;
}

// This function is called by esp-mqtt and forwards events to the global event loop
void mqtt_event_forwarder(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
	esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

	// Treat connect/publish events as network activity
	if (event_id == MQTT_EVENT_CONNECTED || event_id == MQTT_EVENT_PUBLISHED)
	{
		net_mgr_notify_eth_activity();
	}

	// Handle incoming data here
	if (event_id == MQTT_EVENT_DATA)
	{
		mqtt_handle_incoming(event);
	}

	// Forward to system event loop for network_manager.c
	esp_event_post(MQTT_EVENTS, event_id, event, sizeof(*event), portMAX_DELAY);
}

// Mutex-protected config snapshot
void mqtt_get_config_snapshot(MQTT_config_t *out)
{
	if (!out)
		return;

	xSemaphoreTake(mqtt_config_mutex, portMAX_DELAY);
	memcpy(out, &mqtt_config, sizeof(MQTT_config_t));
	xSemaphoreGive(mqtt_config_mutex);
}

// Check if MQTT is enabled helper
static inline bool mqtt_is_enabled(const MQTT_config_t *cfg)
{
	return strcmp(cfg->enable_mqtt, "On") == 0;
}

// Set manual high speed mode (mutex-protected write to sm_config)
void statemachine_set_speed(const char *payload, size_t len)
{
	// Normalize payload to "on"/"off"
	bool is_on = (len == 2 && strncasecmp(payload, "on", 2) == 0);
	bool is_off = (len == 3 && strncasecmp(payload, "off", 3) == 0);

	if (!is_on && !is_off)
	{
		LOGW("STATEMACHINE", "Unknown MQTT payload: %.*s", (int)len, payload);
		return;
	}

	if (xSemaphoreTake(statemachine_mutex, pdMS_TO_TICKS(20)) != pdTRUE)
	{
		LOGW("STATEMACHINE", "Could not lock mutex for MQTT manual control");
		return;
	}

	if (sm_actuals.valve_lock != 0)
	{
		LOGW(TAG, "MQTT command ignored: valve_locked=%d", sm_actuals.valve_lock);
		xSemaphoreGive(statemachine_mutex);
		return;
	}

	if (is_off)
	{
		sm_actuals.state = is_day() ? STATE_NR_DAY : STATE_NR_NIGHT;
		LOGI(TAG, "MQTT: MANUAL HIGH SPEED deactivated, returned to %s", is_day() ? "DAY" : "NIGHT");
	}
	else
	{
		// MQTT activation of manual high speed is disabled for now.
		// sm_actuals.state = STATE_NR_MANUAL_HIGH_SPEED;
		// LOGI(TAG, "MQTT: MANUAL HIGH SPEED activated");
	}

	xSemaphoreGive(statemachine_mutex);
}

void normalize_base_topic(const char *in, char *out, size_t out_size)
{
	size_t pos = 0;
	size_t start = 0;

	if (!in || !out || out_size == 0)
		return;

	size_t len = strlen(in);

	while (start < len && in[start] == '/')
		start++;

	for (size_t i = start; i < len && pos < out_size - 1; i++)
	{
		// Collapse multiple slashes into one
		if (in[i] == '/')
		{
			// Skip repeated slashes
			while (i + 1 < len && in[i + 1] == '/')
				i++;
		}
		out[pos++] = in[i];
	}

	// Remove trailing slash
	while (pos > 0 && out[pos - 1] == '/')
		pos--;

	out[pos] = '\0';
}

const char *mqtt_get_node_id(void)
{
	if (mqtt_node_id[0] != '\0')
		return mqtt_node_id;

	// Try hostname from statemachine snapshot
	if (xSemaphoreTake(statemachine_mutex, pdMS_TO_TICKS(50)) == pdTRUE)
	{
		/* hostname is a fixed-size array; check first char */
		if (sm_actuals.hostname[0] != '\0')
		{
			sanitize_node(mqtt_node_id, sm_actuals.hostname, sizeof(mqtt_node_id));
		}
		xSemaphoreGive(statemachine_mutex);
	}

	// Fallback: normalized MQTT base topic
	if (mqtt_node_id[0] == '\0')
	{
		MQTT_config_t cfg;
		xSemaphoreTake(mqtt_config_mutex, portMAX_DELAY);
		memcpy(&cfg, &mqtt_config, sizeof(cfg));
		xSemaphoreGive(mqtt_config_mutex);

		char base[128] = {0};
		normalize_base_topic(cfg.mqtt_base_topic, base, sizeof(base));
		if (base[0] != '\0')
		{
			for (char *p = base; *p; ++p)
				if (*p == '/')
					*p = '_';
			sanitize_node(mqtt_node_id, base, sizeof(mqtt_node_id));
		}
	}

	// Fallback: MAC address
	if (mqtt_node_id[0] == '\0')
	{
		uint8_t mac[6];
		if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK)
		{
			char macid[16] = {0};
			format_mac_compact(mac, macid, sizeof(macid));
			snprintf(mqtt_node_id, sizeof(mqtt_node_id), "osvent_%s", macid);
		}
	}

	// Final fallback
	if (mqtt_node_id[0] == '\0')
	{
		strncpy(mqtt_node_id, "osventilation", sizeof(mqtt_node_id) - 1);
		mqtt_node_id[sizeof(mqtt_node_id) - 1] = '\0';
	}

	return mqtt_node_id;
}

void mqtt_publish_sensor_values(void)
{
	MQTT_config_t cfg;
	mqtt_get_config_snapshot(&cfg);

	if (!mqtt_is_enabled(&cfg))
		return;

	if (!s_mqtt_client || !s_mqtt_connected)
	{
		LOGW(TAG, "MQTT not connected; skipping publish");
		return;
	}

	// Ensure queues are ready and item size matches expected layout
	if (!sensors_queues_ready || sensor_queue == NULL || sensor_avg_queue == NULL)
	{
		LOGW(TAG, "mqtt_publish_sensor_values: sensor queues not ready or NULL");
		return;
	}

	if (sensor_avg_item_size != sizeof(float[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS]))
	{
		LOGE(TAG, "mqtt_publish_sensor_values: sensor_avg_item_size mismatch: expected %zu got %zu",
			 sizeof(float[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS]), sensor_avg_item_size);
		return;
	}

	// Ensure snapshot mutex exists
	if (s_mqtt_snapshot_mutex == NULL)
	{
		LOGW(TAG, "mqtt_publish_sensor_values: snapshot mutex not created; skipping publish");
		return;
	}

	// Take snapshot mutex
	if (xSemaphoreTake(s_mqtt_snapshot_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
	{
		LOGW(TAG, "mqtt_publish_sensor_values: snapshot mutex busy");
		return;
	}

	// Copy raw + avg from queues into global snapshots with short timeout
	if (sensor_queue == NULL || sensor_avg_queue == NULL)
	{
		xSemaphoreGive(s_mqtt_snapshot_mutex);
		LOGW(TAG, "mqtt_publish_sensor_values: sensor queues NULL");
		return;
	}

	if (xQueuePeek(sensor_queue, s_raw_snapshot, pdMS_TO_TICKS(50)) != pdTRUE)
	{
		xSemaphoreGive(s_mqtt_snapshot_mutex);
		LOGW(TAG, "mqtt_publish_sensor_values: Failed to read raw sensor queue");
		return;
	}

	if (xQueuePeek(sensor_avg_queue, s_avg_snapshot, pdMS_TO_TICKS(50)) != pdTRUE)
	{
		xSemaphoreGive(s_mqtt_snapshot_mutex);
		LOGW(TAG, "mqtt_publish_sensor_values: Failed to read avg sensor queue");
		return;
	}

	xSemaphoreGive(s_mqtt_snapshot_mutex);

	// Build base topic
	char base[150] = {0};
	normalize_base_topic(cfg.mqtt_base_topic, base, sizeof(base));

	// Publish each sensor
	for (int bus = 0; bus < MAX_I2C_BUSES; ++bus)
	{
		for (int slot = 0; slot < CHANNELS_PER_BUS; ++slot)
		{
			mqtt_publish_one_sensor(bus, slot,
									s_raw_snapshot[bus][slot],
									s_avg_snapshot[bus][slot],
									base);
		}
	}
}

static cJSON *mqtt_find_or_create_location(cJSON *locations, const char *name)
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

	if (!cJSON_AddStringToObject(location, "location", name) ||
		!cJSON_AddItemToObject(location, "sensors", sensors))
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

static int mqtt_valve_index(const char *valve_name)
{
	if (!valve_name || strncmp(valve_name, "valve", 5) != 0 || valve_name[5] == '\0')
		return -1;

	char *end = NULL;
	long index = strtol(valve_name + 5, &end, 10);
	if (end == valve_name + 5 || *end != '\0' || index < 0 || index >= MAX_VALVE_COUNT)
		return -1;

	return (int)index;
}

static double mqtt_round_location_value(float value)
{
	return round((double)value * 100.0) / 100.0;
}

static bool mqtt_add_location_sensor(cJSON *location, const bus_sensor_t *config,
									 int bus, int slot,
									 const float averages[DATA_FIELDS],
									 const int valve_positions[MAX_VALVE_COUNT])
{
	cJSON *sensors = cJSON_GetObjectItemCaseSensitive(location, "sensors");
	if (!cJSON_IsArray(sensors))
		return false;

	char sensor_id[32];
	snprintf(sensor_id, sizeof(sensor_id), "bus%d_slot%d", bus, slot);

	int valve_index = mqtt_valve_index(config->valve);
	int valve_position = valve_index >= 0 ? valve_positions[valve_index] : 0;
	if (valve_position < 0)
		valve_position = 0;
	else if (valve_position > 24)
		valve_position = 24;

	cJSON *sensor = cJSON_CreateObject();
	cJSON *valve = cJSON_CreateObject();
	if (!sensor || !valve)
	{
		cJSON_Delete(sensor);
		cJSON_Delete(valve);
		return false;
	}

	if (!cJSON_AddStringToObject(sensor, "id", sensor_id) ||
		!cJSON_AddStringToObject(sensor, "type", config->type) ||
		!cJSON_AddNumberToObject(sensor, "temperature", mqtt_round_location_value(averages[IDX_TEMP])) ||
		!cJSON_AddNumberToObject(sensor, "humidity", mqtt_round_location_value(averages[IDX_HUMIDITY])) ||
		!cJSON_AddNumberToObject(sensor, "co2", mqtt_round_location_value(averages[IDX_CO2])) ||
		!cJSON_AddStringToObject(valve, "id", config->valve) ||
		!cJSON_AddNumberToObject(valve, "position", valve_position))
	{
		cJSON_Delete(sensor);
		cJSON_Delete(valve);
		return false;
	}

	if (!cJSON_AddItemToObject(sensor, "valve", valve))
	{
		cJSON_Delete(sensor);
		cJSON_Delete(valve);
		return false;
	}

	if (!cJSON_AddItemToArray(sensors, sensor))
	{
		cJSON_Delete(sensor);
		return false;
	}

	return true;
}

static bool mqtt_encode_location_segment(char *segment, size_t segment_size,
										 const char *location)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t used = 0;

	for (const unsigned char *p = (const unsigned char *)location; *p; ++p)
	{
		unsigned char c = *p;
		bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
					(c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
		size_t needed = safe ? 1 : 3;
		if (used + needed >= segment_size)
			return false;

		if (safe)
		{
			segment[used++] = (char)c;
		}
		else
		{
			segment[used++] = '%';
			segment[used++] = hex[c >> 4];
			segment[used++] = hex[c & 0x0F];
		}
	}

	if (used == 0)
	{
		const char *unassigned = "unassigned";
		if (segment_size <= strlen(unassigned))
			return false;
		memcpy(segment, unassigned, strlen(unassigned));
		used = strlen(unassigned);
	}
	segment[used] = '\0';

	return true;
}

static bool mqtt_format_location_topic(char *topic, size_t topic_size,
									   const char *base, const char *segment)
{
	int length = snprintf(topic, topic_size, "%s/location/%s", base, segment);
	return length >= 0 && (size_t)length < topic_size;
}

static bool mqtt_publish_retained_location(const char *topic, const char *payload)
{
	int message_id = mqtt_publish_safe(topic, payload, 0, 1, 1);
	if (message_id < 0)
	{
		LOGW(TAG, "Failed to publish retained location topic %s", topic);
		return false;
	}

	net_mgr_notify_eth_activity();
	return true;
}

static cJSON *mqtt_load_location_topic_manifest(nvs_handle_t nvs)
{
	size_t manifest_size = 0;
	esp_err_t err = nvs_get_str(nvs, MQTT_LOCATIONS_MANIFEST_KEY, NULL, &manifest_size);
	if (err == ESP_ERR_NVS_NOT_FOUND)
	{
		cJSON *empty_manifest = cJSON_CreateObject();
		if (!empty_manifest)
		{
			LOGE(TAG, "mqtt_publish_locations: failed to create empty topic manifest");
			return NULL;
		}

		cJSON *locations = cJSON_CreateArray();
		if (!locations ||
			!cJSON_AddStringToObject(empty_manifest, "base", "") ||
			!cJSON_AddItemToObject(empty_manifest, "locations", locations))
		{
			cJSON_Delete(empty_manifest);
			cJSON_Delete(locations);
			LOGE(TAG, "mqtt_publish_locations: failed to initialize empty topic manifest");
			return NULL;
		}
		return empty_manifest;
	}
	if (err != ESP_OK || manifest_size == 0 ||
		manifest_size > MQTT_LOCATIONS_MANIFEST_MAX_SIZE)
	{
		LOGE(TAG, "mqtt_publish_locations: invalid topic manifest size/read (err=%s size=%zu)",
			 esp_err_to_name(err), manifest_size);
		return NULL;
	}

	char *manifest_text = heap_caps_malloc(manifest_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
	if (!manifest_text)
	{
		LOGE(TAG, "mqtt_publish_locations: failed to allocate topic manifest buffer");
		return NULL;
	}

	err = nvs_get_str(nvs, MQTT_LOCATIONS_MANIFEST_KEY, manifest_text, &manifest_size);
	if (err != ESP_OK)
	{
		LOGE(TAG, "mqtt_publish_locations: failed to read topic manifest: %s",
			 esp_err_to_name(err));
		heap_caps_free(manifest_text);
		return NULL;
	}

	cJSON *manifest = cJSON_Parse(manifest_text);
	heap_caps_free(manifest_text);
	if (!cJSON_IsObject(manifest))
	{
		LOGE(TAG, "mqtt_publish_locations: stored topic manifest is invalid");
		cJSON_Delete(manifest);
		return NULL;
	}

	const cJSON *base = cJSON_GetObjectItemCaseSensitive(manifest, "base");
	const cJSON *locations = cJSON_GetObjectItemCaseSensitive(manifest, "locations");
	if (!cJSON_IsString(base) || !cJSON_IsArray(locations))
	{
		LOGE(TAG, "mqtt_publish_locations: stored topic manifest is invalid");
		cJSON_Delete(manifest);
		return NULL;
	}

	const cJSON *segment = NULL;
	cJSON_ArrayForEach(segment, locations)
	{
		if (!cJSON_IsString(segment))
		{
			LOGE(TAG, "mqtt_publish_locations: location manifest contains a non-string entry");
			cJSON_Delete(manifest);
			return NULL;
		}
	}

	return manifest;
}

static bool mqtt_location_segment_is_active(const cJSON *locations, const char *segment)
{
	const cJSON *entry = NULL;
	cJSON_ArrayForEach(entry, locations)
	{
		if (cJSON_IsString(entry) && strcmp(entry->valuestring, segment) == 0)
			return true;
	}
	return false;
}

static bool mqtt_location_manifests_equal(const cJSON *previous,
										  const char *base,
										  const cJSON *locations)
{
	const cJSON *previous_base = cJSON_GetObjectItemCaseSensitive(previous, "base");
	const cJSON *previous_locations = cJSON_GetObjectItemCaseSensitive(previous, "locations");
	if (!cJSON_IsString(previous_base) || !cJSON_IsArray(previous_locations) ||
		strcmp(previous_base->valuestring, base) != 0 ||
		cJSON_GetArraySize(previous_locations) != cJSON_GetArraySize(locations))
		return false;

	for (int i = 0; i < cJSON_GetArraySize(locations); ++i)
	{
		const cJSON *previous_entry = cJSON_GetArrayItem(previous_locations, i);
		const cJSON *current_entry = cJSON_GetArrayItem(locations, i);
		if (!cJSON_IsString(previous_entry) || !cJSON_IsString(current_entry) ||
			strcmp(previous_entry->valuestring, current_entry->valuestring) != 0)
			return false;
	}

	return true;
}

void mqtt_publish_locations(void)
{
	MQTT_config_t cfg;
	mqtt_get_config_snapshot(&cfg);

	if (!mqtt_is_enabled(&cfg))
		return;

	if (!s_mqtt_client || !s_mqtt_connected)
	{
		LOGW(TAG, "MQTT not connected; skipping location publish");
		return;
	}

	if (!sensors_queues_ready || sensor_avg_queue == NULL ||
		sensor_avg_item_size != sizeof(float[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS]))
	{
		LOGW(TAG, "mqtt_publish_locations: sensor average queue is not ready");
		return;
	}

	float averages[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS];
	if (xQueuePeek(sensor_avg_queue, averages, pdMS_TO_TICKS(50)) != pdTRUE)
	{
		LOGW(TAG, "mqtt_publish_locations: failed to read average sensor values");
		return;
	}

	if (!sensor_cfg_mutex || xSemaphoreTake(sensor_cfg_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
	{
		LOGW(TAG, "mqtt_publish_locations: sensor config mutex unavailable");
		return;
	}

	bus_sensor_t sensor_config[MAX_I2C_BUSES][CHANNELS_PER_BUS];
	memcpy(sensor_config[0], bus0_sensor_settings, sizeof(bus0_sensor_settings));
	memcpy(sensor_config[1], bus1_sensor_settings, sizeof(bus1_sensor_settings));
	xSemaphoreGive(sensor_cfg_mutex);

	if (!valve_control_data_mutex ||
		xSemaphoreTake(valve_control_data_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
	{
		LOGW(TAG, "mqtt_publish_locations: valve data mutex unavailable");
		return;
	}

	int valve_positions[MAX_VALVE_COUNT];
	memcpy(valve_positions, valvecontroldata.actual_valve_position, sizeof(valve_positions));
	xSemaphoreGive(valve_control_data_mutex);

	cJSON *locations = cJSON_CreateArray();
	if (!locations)
	{
		LOGE(TAG, "mqtt_publish_locations: failed to allocate locations array");
		return;
	}

	for (int bus = 0; bus < MAX_I2C_BUSES; ++bus)
	{
		for (int slot = 0; slot < CHANNELS_PER_BUS; ++slot)
		{
			const bus_sensor_t *config = &sensor_config[bus][slot];
			if (config->type[0] == '\0' || strcmp(config->type, "None") == 0)
				continue;

			cJSON *location = mqtt_find_or_create_location(locations, config->location);
			if (!location ||
				!mqtt_add_location_sensor(location, config, bus, slot,
										 averages[bus][slot], valve_positions))
			{
				LOGE(TAG, "mqtt_publish_locations: failed to build location data for bus%d slot%d",
					 bus, slot);
				cJSON_Delete(locations);
				return;
			}
		}
	}

	char base[150] = {0};
	normalize_base_topic(cfg.mqtt_base_topic, base, sizeof(base));
	if (base[0] == '\0')
	{
		LOGW(TAG, "mqtt_publish_locations: MQTT base topic is empty");
		cJSON_Delete(locations);
		return;
	}

	nvs_handle_t nvs;
	esp_err_t err = nvs_open(MQTT_LOCATIONS_NAMESPACE, NVS_READWRITE, &nvs);
	if (err != ESP_OK)
	{
		LOGE(TAG, "mqtt_publish_locations: failed to open location manifest: %s",
			 esp_err_to_name(err));
		cJSON_Delete(locations);
		return;
	}

	cJSON *previous_manifest = mqtt_load_location_topic_manifest(nvs);
	cJSON *current_locations = cJSON_CreateArray();
	if (!previous_manifest || !current_locations)
	{
		cJSON_Delete(previous_manifest);
		cJSON_Delete(current_locations);
		cJSON_Delete(locations);
		nvs_close(nvs);
		return;
	}

	const cJSON *previous_base = cJSON_GetObjectItemCaseSensitive(previous_manifest, "base");
	const cJSON *previous_locations = cJSON_GetObjectItemCaseSensitive(previous_manifest, "locations");
	bool publish_ok = true;
	cJSON *location = NULL;
	cJSON_ArrayForEach(location, locations)
	{
		const cJSON *location_name = cJSON_GetObjectItemCaseSensitive(location, "location");
		if (!cJSON_IsString(location_name))
		{
			LOGE(TAG, "mqtt_publish_locations: location entry has no name");
			publish_ok = false;
			break;
		}

		char segment[MQTT_LOCATION_SEGMENT_SIZE];
		char topic[XLARGE_CONFIG_ITEM] = {0};
		if (!mqtt_encode_location_segment(segment, sizeof(segment), location_name->valuestring) ||
			!mqtt_format_location_topic(topic, sizeof(topic), base, segment))
		{
			LOGE(TAG, "mqtt_publish_locations: failed to build topic for location '%s'",
				 location_name->valuestring);
			publish_ok = false;
			break;
		}

		char *payload = cJSON_PrintUnformatted(location);
		if (!payload)
		{
			LOGE(TAG, "mqtt_publish_locations: failed to serialize location '%s'",
				 location_name->valuestring);
			publish_ok = false;
			break;
		}

		cJSON *location_entry = cJSON_CreateString(segment);
		if (!location_entry || !cJSON_AddItemToArray(current_locations, location_entry))
		{
			cJSON_Delete(location_entry);
			cJSON_free(payload);
			LOGE(TAG, "mqtt_publish_locations: failed to record topic for location '%s'",
				 location_name->valuestring);
			publish_ok = false;
			break;
		}

		if (!mqtt_publish_retained_location(topic, payload))
			publish_ok = false;
		cJSON_free(payload);
		if (!publish_ok)
			break;
	}

	if (publish_ok)
	{
		const cJSON *old_segment = NULL;
		cJSON_ArrayForEach(old_segment, previous_locations)
		{
			if (strcmp(previous_base->valuestring, base) != 0 ||
				!mqtt_location_segment_is_active(current_locations, old_segment->valuestring))
			{
				char old_topic[XLARGE_CONFIG_ITEM] = {0};
				if (!mqtt_format_location_topic(old_topic, sizeof(old_topic),
												previous_base->valuestring,
												old_segment->valuestring) ||
					!mqtt_publish_retained_location(old_topic, ""))
				{
					publish_ok = false;
					break;
				}
			}
		}
	}

	if (publish_ok &&
		!mqtt_location_manifests_equal(previous_manifest, base, current_locations))
	{
		cJSON *new_manifest = cJSON_CreateObject();
		if (!new_manifest ||
			!cJSON_AddStringToObject(new_manifest, "base", base) ||
			!cJSON_AddItemToObject(new_manifest, "locations", current_locations))
		{
			LOGE(TAG, "mqtt_publish_locations: failed to create updated topic manifest");
			cJSON_Delete(new_manifest);
			publish_ok = false;
		}
		else
		{
			current_locations = NULL;
		}

		char *manifest = publish_ok ? cJSON_PrintUnformatted(new_manifest) : NULL;
		if (!manifest)
		{
			if (publish_ok)
				LOGE(TAG, "mqtt_publish_locations: failed to serialize topic manifest");
			publish_ok = false;
		}
		else
		{
			err = nvs_set_str(nvs, MQTT_LOCATIONS_MANIFEST_KEY, manifest);
			if (err == ESP_OK)
				err = nvs_commit(nvs);
			if (err != ESP_OK)
			{
				LOGE(TAG, "mqtt_publish_locations: failed to save topic manifest: %s",
					 esp_err_to_name(err));
				publish_ok = false;
			}
			cJSON_free(manifest);
		}
		cJSON_Delete(new_manifest);
	}

	cJSON_Delete(current_locations);
	cJSON_Delete(previous_manifest);
	cJSON_Delete(locations);
	nvs_close(nvs);
}

// Publish one valve position (reads NVS key "valveN")
void mqtt_publish_valve_positions(void)
{
	MQTT_config_t cfg;
	mqtt_get_config_snapshot(&cfg);

	if (!mqtt_is_enabled(&cfg))
		return;

	if (!s_mqtt_client || !s_mqtt_connected)
	{
		LOGW(TAG, "MQTT not connected; skipping valve publish");
		return;
	}

	char base[150];
	normalize_base_topic(cfg.mqtt_base_topic, base, sizeof(base));

	for (int id = 0; id < MAX_VALVE_COUNT; id++)
	{
		mqtt_publish_one_valve(id, base);
	}
}

// Publish system state and fan speed (mutex-protected read from sm_actuals)
void mqtt_publish_state_and_fanspeed(void)
{
	int state = 0;
	int fanspeed = 0;

	char base[200] = {0};
	char topic[300] = {0};
	char uptime_str[64] = {0};

	MQTT_config_t cfg;
	mqtt_get_config_snapshot(&cfg);

	if (!mqtt_is_enabled(&cfg))
		return;

	if (!s_mqtt_client || !s_mqtt_connected)
	{
		LOGW(TAG, "... not connected; skipping ...");
		return;
	}

	formatted_uptime(uptime_str, sizeof(uptime_str));
	if (uptime_str[0] == '\0')
	{
		LOGW(TAG, "mqtt_publish_state_and_fanspeed: generated empty uptime string");
		return;
	}

	if (xSemaphoreTake(statemachine_mutex, pdMS_TO_TICKS(50)) == pdTRUE)
	{
		state = sm_actuals.state;
		fanspeed = sm_actuals.fanspeed;
		xSemaphoreGive(statemachine_mutex);
	}
	else
	{
		LOGW(TAG, "Failed to lock statemachine_mutex; skipping publish");
		return;
	}

	normalize_base_topic(cfg.mqtt_base_topic, base, sizeof(base));

	snprintf(topic, sizeof(topic), "%s/system/state", base);
	mqtt_pubs(topic, state_nr_to_str(state));

	snprintf(topic, sizeof(topic), "%s/system/fanspeed", base);
	mqtt_pubs(topic, fan_speed_to_str(fanspeed));

	snprintf(topic, sizeof(topic), "%s/system/uptime", base);
	mqtt_pubs(topic, uptime_str);
}

// Home Assistant discovery helpers and publisher
bool sensors_ready(void)
{
	// Ensure queues are present and item size matches
	if (!sensors_queues_ready || sensor_queue == NULL || sensor_avg_queue == NULL)
	{
		LOGD(TAG, "sensors_ready: queues not ready");
		return false;
	}

	if (sensor_avg_item_size != sizeof(float[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS]))
	{
		LOGW(TAG, "sensors_ready: sensor_avg_item_size mismatch");
		return false;
	}

	// Peek discovery snapshot with short timeout
	if (xQueuePeek(sensor_queue, s_discovery_snapshot, pdMS_TO_TICKS(50)) != pdTRUE)
	{
		LOGD(TAG, "sensors_ready: cannot peek sensor_queue");
		return false;
	}

	for (int bus = 0; bus < MAX_I2C_BUSES; ++bus)
	{
		for (int slot = 0; slot < CHANNELS_PER_BUS; ++slot)
		{
			if (configured_sensor(bus, slot) &&
				s_discovery_snapshot[bus][slot][IDX_VALID] == 0.0f)
			{
				return false;
			}
		}
	}

	return true;
}

void mqtt_publish_homeassistant_discovery(void)
{
	MQTT_config_t cfg;
	mqtt_get_config_snapshot(&cfg);

	if (!mqtt_is_enabled(&cfg))
		return;

	if (!s_mqtt_client || !s_mqtt_connected)
	{
		LOGW(TAG, "mqtt_publish_homeassistant_discovery: MQTT not connected; skipping");
		return;
	}

	// Ensure queues ready and item size correct
	if (!sensors_queues_ready || sensor_queue == NULL)
	{
		LOGW(TAG, "mqtt_publish_homeassistant_discovery: sensor queue not ready");
		return;
	}

	if (sensor_avg_item_size != sizeof(float[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS]))
	{
		LOGW(TAG, "mqtt_publish_homeassistant_discovery: sensor_avg_item_size mismatch");
		return;
	}

	char base[120] = {0};
	normalize_base_topic(cfg.mqtt_base_topic, base, sizeof(base));

	const char *node_id = mqtt_get_node_id();

	// Use global discovery snapshot; short timeout to avoid blocking
	if (xQueuePeek(sensor_queue, s_discovery_snapshot, pdMS_TO_TICKS(50)) == pdTRUE)
	{
		for (int bus = 0; bus < MAX_I2C_BUSES; ++bus)
		{
			for (int slot = 0; slot < CHANNELS_PER_BUS; ++slot)
			{
				// Only publish discovery for configured sensors
				if (!configured_sensor(bus, slot))
					continue;

				mqtt_publish_discovery_for_sensor(bus, slot,
												  base,
												  node_id,
												  s_discovery_snapshot[bus][slot]);
			}
		}
	}
	else
	{
		LOGW(TAG, "mqtt_publish_homeassistant_discovery: failed to peek sensor_queue");
	}

	// Valves
	for (int id = 0; id < MAX_VALVE_COUNT; ++id)
		mqtt_publish_discovery_for_valve(id, base, node_id);

	// System
	mqtt_publish_discovery_for_system(base, node_id);

	// Clear discovery request flag after publishing
	mqtt_clear_discovery_request();
}
