/*
    This file is part of the OSVentilationIDF project.

    Copyright (C) 2023-2026 Peter Lourens
*/

/**
 * @file i2c_sensors.c
 * @brief I2C sensor management and multiplexer-channel handling.
 */

#include <esp_attr.h>
#include "i2c_sensors.h"

static const char *TAG = "i2c_sensors";

// FIFO buffer for sensor moving average calculation
EXT_RAM_BSS_ATTR static float sensor_fifo[MAX_I2C_BUSES][CHANNELS_PER_BUS][5][MAX_FIFO_SIZE];
EXT_RAM_BSS_ATTR static float sum[MAX_I2C_BUSES][CHANNELS_PER_BUS][5];
EXT_RAM_BSS_ATTR static float avg[MAX_I2C_BUSES][CHANNELS_PER_BUS][5];
EXT_RAM_BSS_ATTR static int fifoSize[MAX_I2C_BUSES][CHANNELS_PER_BUS][5];
EXT_RAM_BSS_ATTR static int fifoHead[MAX_I2C_BUSES][CHANNELS_PER_BUS][5];
EXT_RAM_BSS_ATTR static float last_good_snapshot[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS];
static bool last_good_valid[MAX_I2C_BUSES][CHANNELS_PER_BUS] = {0};
static uint8_t read_failure_count[MAX_I2C_BUSES][CHANNELS_PER_BUS] = {0};

#define SENSOR_READ_FAILURE_REINIT_LIMIT 3

// Sensor slot model (per bus, per channel)
typedef enum
{
    SENSOR_NONE = 0,
    SENSOR_AHT20,
    SENSOR_DHT20,
    SENSOR_SCD41,
} sensor_type_t;

typedef struct
{
    sensor_type_t type;
    i2c_master_dev_handle_t handle;
} sensor_slot_t;

static sensor_slot_t bus0_sensors[CHANNELS_PER_BUS] = {0};
static sensor_slot_t bus1_sensors[CHANNELS_PER_BUS] = {0};

static void reset_sensor_average_slot(int bus, int slot)
{
    for (int m = 0; m < 5; ++m)
    {
        sum[bus][slot][m] = 0.0f;
        avg[bus][slot][m] = 0.0f;
        fifoSize[bus][slot][m] = 0;
        fifoHead[bus][slot][m] = 0;

        for (int i = 0; i < MAX_FIFO_SIZE; ++i)
        {
            sensor_fifo[bus][slot][m][i] = 0.0f;
        }
    }

}

static void reset_last_good_sensor_slot(int bus, int slot)
{
    memset(last_good_snapshot[bus][slot], 0, sizeof(last_good_snapshot[bus][slot]));
    last_good_valid[bus][slot] = false;
}

static void reset_sensor_read_failures(int bus, int slot)
{
    read_failure_count[bus][slot] = 0;
}

// TCA9548A helpers
/**
 * @brief Initialize the TCA9548A I2C multiplexer.
 *
 * @param bus_handle Handle to the I2C bus.
 * @param dev_handle Output pointer for the created multiplexer device handle.
 * @return ESP_OK on success, otherwise an esp_err_t.
 */
esp_err_t i2c_init_tca9548(i2c_master_bus_handle_t bus_handle, i2c_master_dev_handle_t *dev_handle)
{
    if (!bus_handle || !dev_handle)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const i2c_device_config_t tca9548_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TCA9548_I2C_ADDR,
        .scl_speed_hz = 100000,
    };

    esp_err_t err = i2c_master_bus_add_device(bus_handle, &tca9548_cfg, dev_handle);
    if (err != ESP_OK)
    {
        LOGE(TAG, "Failed to add device: %s", esp_err_to_name(err));
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    return err;
}

/**
 * @brief Select a channel on the TCA9548A multiplexer.
 *
 * @param dev_handle TCA9548A device handle.
 * @param channel Channel index (0-7) to enable.
 * @return ESP_OK on success, or ESP_ERR_INVALID_ARG if invalid.
 */
esp_err_t i2c_tca9548_set_channel(i2c_master_dev_handle_t dev_handle, uint8_t channel)
{
    if (!dev_handle || channel > 7)
        return ESP_ERR_INVALID_ARG;

    uint8_t mask = (1u << channel);

    esp_err_t err = i2c_master_transmit(dev_handle, &mask, 1, -1);
    if (err != ESP_OK)
    {
        LOGE(TAG, "Failed to select channel %u (mask=0x%02X): %s", channel, mask, esp_err_to_name(err));
    }
    vTaskDelay(pdMS_TO_TICKS(10));
    return err;
}

// Sensor type helpers
/**
 * @brief Check whether the provided sensor type matches an SCD4x family sensor.
 *
 * @param type Sensor type string.
 * @return true if the type matches SCD40 or SCD41.
 */
bool is_scd4x(const char *type)
{
    return (strcmp(type, "SCD41") == 0 || strcmp(type, "SCD40") == 0);
}

/**
 * @brief Check whether the provided sensor type is AHT20.
 *
 * @param type Sensor type string.
 * @return true if the type matches AHT20.
 */
bool is_aht20(const char *type)
{
    return (strcmp(type, "AHT20") == 0);
}

/**
 * @brief Check whether the provided sensor type is DHT20.
 *
 * @param type Sensor type string.
 * @return true if the type matches DHT20.
 */
bool is_dht20(const char *type)
{
    return (strcmp(type, "DHT20") == 0);
}

/**
 * @brief Convert a sensor type string from config into an internal enum.
 *
 * @param type_str Sensor type string from configuration.
 * @return Corresponding sensor_type_t value.
 */
static sensor_type_t sensor_type_from_str(const char *type_str)
{
    if (!type_str)
        return SENSOR_NONE;
    if (is_aht20(type_str))
        return SENSOR_AHT20;
    if (is_dht20(type_str))
        return SENSOR_DHT20;
    if (is_scd4x(type_str))
        return SENSOR_SCD41;
    if (strcmp(type_str, "None") == 0)
        return SENSOR_NONE;

    return SENSOR_NONE;
}

// Helpers for checking output aht20 and dht20 sensors
/**
 * @brief Compute CRC8 for AHT20/DHT20 sensor data validation.
 *
 * @param data Input bytes.
 * @param len Number of bytes to process.
 * @return Calculated CRC8 value.
 */
static uint8_t xht20_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFF;

    for (size_t i = 0; i < len; i++)
    {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
        {
            if (crc & 0x80)
                crc = (crc << 1) ^ 0x31;
            else
                crc <<= 1;
        }
    }

    return crc;
}

/**
 * @brief Validate raw XHT20 sensor data and CRC.
 *
 * @param data Raw measurement bytes from the sensor.
 * @return ESP_OK if valid, otherwise an esp_err_t.
 */
static esp_err_t xht20_validate(const uint8_t *data)
{
    // Check busy flag
    if (data[0] & 0x80)
        return ESP_ERR_INVALID_STATE;

    // CRC check: compute over bytes 0–5
    uint8_t crc = xht20_crc8(data, 6);
    if (crc != data[6])
        return ESP_ERR_INVALID_CRC;

    // Extract raw values
    uint32_t raw_h = ((uint32_t)data[1] << 12) |
                     ((uint32_t)data[2] << 4) |
                     (data[3] >> 4);

    uint32_t raw_t = (((uint32_t)data[3] & 0x0F) << 16) |
                     ((uint32_t)data[4] << 8) |
                     data[5];

    // Basic sanity checks
    if (raw_h == 0 || raw_h >= 0x100000)
        return ESP_ERR_INVALID_RESPONSE;

    if (raw_t == 0 || raw_t >= 0x100000)
        return ESP_ERR_INVALID_RESPONSE;

    return ESP_OK;
}

// Pre-load sensor type so sensors only once
/**
 * @brief Preload sensor type enums from configuration for all bus slots.
 */
void preload_sensor_types_from_config(void)
{
    for (int ch = 0; ch < CHANNELS_PER_BUS; ch++)
    {
        bus0_sensors[ch].type = sensor_type_from_str(bus0_sensor_settings[ch].type);
        bus1_sensors[ch].type = sensor_type_from_str(bus1_sensor_settings[ch].type);
    }
}

/**
 * @brief Reload sensor configuration and reinitialize all configured sensors.
 */
void reload_and_init_sensors(void)
{
    preload_sensor_types_from_config();
    init_sensors_on_mux_channels();
}

// Sensor init helpers (per type)
/**
 * @brief Initialize an AHT20 sensor on the given I2C bus.
 *
 * @param bus_handle I2C bus handle.
 * @param dev_handle Output pointer for the created sensor handle.
 * @return ESP_OK on success, otherwise an esp_err_t.
 */
esp_err_t i2c_aht20_init(i2c_master_bus_handle_t bus_handle, i2c_master_dev_handle_t *dev_handle)
{
    if (!bus_handle || !dev_handle)
        return ESP_ERR_INVALID_ARG;

    const i2c_device_config_t aht20_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AHT20_I2C_ADDR,
        .scl_speed_hz = 100000,
        .scl_wait_us = 2000,
    };
    return i2c_master_bus_add_device(bus_handle, &aht20_cfg, dev_handle);
}

/**
 * @brief Read temperature and humidity from an AHT20 sensor.
 *
 * @param dev_handle AHT20 device handle.
 * @param temperature Output temperature in degrees Celsius.
 * @param humidity Output relative humidity in percent.
 * @return ESP_OK on success, otherwise an esp_err_t.
 */
esp_err_t aht20_read(i2c_master_dev_handle_t dev_handle, float *temperature, float *humidity)
{
    if (!dev_handle || !temperature || !humidity)
        return ESP_ERR_INVALID_ARG;

    esp_err_t err;
    uint8_t cmd[] = {0xAC, 0x33, 0x00};

    // Trigger measurement
    err = i2c_master_transmit(dev_handle, cmd, sizeof(cmd), -1);
    if (err != ESP_OK)
        return err;

    vTaskDelay(pdMS_TO_TICKS(120)); // Wait for measurement

    uint8_t data[7];
    err = i2c_master_receive(dev_handle, data, sizeof(data), -1);
    if (err != ESP_OK)
        return err;

    err = xht20_validate(data);
    if (err != ESP_OK)
        return err;

    uint32_t raw_humidity = ((uint32_t)(data[1] << 12 | data[2] << 4 | (data[3] >> 4)));
    uint32_t raw_temperature = ((uint32_t)((data[3] & 0x0F) << 16 | data[4] << 8 | data[5]));

    *humidity = ((float)raw_humidity * 100.0f) / 1048576.0f;
    *temperature = ((float)raw_temperature * 200.0f / 1048576.0f) - 50.0f;

    return ESP_OK;
}

/**
 * @brief Initialize a DHT20 sensor on the given I2C bus.
 *
 * @param bus_handle I2C bus handle.
 * @param dev_handle Output pointer for the created sensor handle.
 * @return ESP_OK on success, otherwise an esp_err_t.
 */
esp_err_t i2c_dht20_init(i2c_master_bus_handle_t bus_handle, i2c_master_dev_handle_t *dev_handle)
{
    if (!bus_handle || !dev_handle)
        return ESP_ERR_INVALID_ARG;

    const i2c_device_config_t dht20_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = DHT20_I2C_ADDR,
        .scl_speed_hz = 100000,
        .scl_wait_us = 50000,
    };
    return i2c_master_bus_add_device(bus_handle, &dht20_cfg, dev_handle);
}

/**
 * @brief Read temperature and humidity from a DHT20 sensor.
 *
 * @param dev_handle DHT20 device handle.
 * @param temperature Output temperature in degrees Celsius.
 * @param humidity Output relative humidity in percent.
 * @return ESP_OK on success, otherwise an esp_err_t.
 */
esp_err_t dht20_read(i2c_master_dev_handle_t dev_handle, float *temperature, float *humidity)
{
    if (!dev_handle || !temperature || !humidity)
        return ESP_ERR_INVALID_ARG;

    esp_err_t err;
    uint8_t cmd[] = {0xAC, 0x33, 0x00};

    // Wake up sensor (dummy read)
    uint8_t dummy[1];
    (void)i2c_master_receive(dev_handle, dummy, 1, 50);
    vTaskDelay(pdMS_TO_TICKS(50));

    // Read status
    uint8_t status[1];
    err = i2c_master_receive(dev_handle, status, 1, 50);
    if (err != ESP_OK)
        return err;

    // Trigger measurement
    err = i2c_master_transmit(dev_handle, cmd, sizeof(cmd), -1);
    if (err != ESP_OK)
        return err;

    vTaskDelay(pdMS_TO_TICKS(80));

    uint8_t data[7];
    err = i2c_master_receive(dev_handle, data, sizeof(data), -1);
    if (err != ESP_OK)
        return err;

    err = xht20_validate(data);
    if (err != ESP_OK)
        return err;

    uint32_t raw_humidity = ((uint32_t)data[1] << 12) | ((uint32_t)data[2] << 4) | (data[3] >> 4);
    uint32_t raw_temperature = (((uint32_t)data[3] & 0x0F) << 16) | ((uint32_t)data[4] << 8) | data[5];

    *humidity = (raw_humidity * 100.0f) / 1048576.0f;
    *temperature = (raw_temperature * 200.0f / 1048576.0f) - 50.0f;

    return ESP_OK;
}

/**
 * @brief Initialize an SCD41 sensor on the given I2C bus.
 *
 * @param bus_handle I2C bus handle.
 * @param dev_handle Output pointer for the created sensor handle.
 * @return ESP_OK on success, otherwise an esp_err_t.
 */
esp_err_t i2c_init_scd41(i2c_master_bus_handle_t bus_handle, i2c_master_dev_handle_t *dev_handle)
{
    if (!bus_handle || !dev_handle)
        return ESP_ERR_INVALID_ARG;

    const i2c_device_config_t scd41_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SCD41_I2C_ADDR,
        .scl_speed_hz = 100000,
        .scl_wait_us = 2000, // 2 ms clock-stretch allowance
    };

    esp_err_t err = i2c_master_bus_add_device(bus_handle, &scd41_cfg, dev_handle);
    if (err != ESP_OK)
        return err;

    // Optional but recommended: stop any previous measurement
    uint8_t stop_cmd[2] = {0x3F, 0x86};
    i2c_master_transmit(*dev_handle, stop_cmd, 2, pdMS_TO_TICKS(100));
    vTaskDelay(pdMS_TO_TICKS(50));

    // Reset
    uint8_t reset_cmd[2] = {0x36, 0x32};
    err = i2c_master_transmit(*dev_handle, reset_cmd, 2, pdMS_TO_TICKS(100));
    if (err != ESP_OK)
        return err;

    // REQUIRED: wait 1 second AFTER reset
    vTaskDelay(pdMS_TO_TICKS(1000));

    // Start periodic measurement
    uint8_t start_cmd[2] = {0x21, 0xB1};
    err = i2c_master_transmit(*dev_handle, start_cmd, 2, pdMS_TO_TICKS(100));
    if (err != ESP_OK)
        return err;

    // Warm-up
    vTaskDelay(pdMS_TO_TICKS(5000));

    LOGD(TAG, "SCD41 initialized successfully");
    return ESP_OK;
}

// SCD41 helpers
/**
 * @brief Compute CRC8 for SCD41 data blocks.
 *
 * @param data Input bytes.
 * @param len Number of bytes to process.
 * @return Calculated CRC8 value.
 */
uint8_t scd41_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < len; i++)
    {
        crc ^= data[i];
        for (uint8_t b = 0; b < 8; b++)
        {
            if (crc & 0x80)
                crc = (crc << 1) ^ 0x31;
            else
                crc <<= 1;
        }
    }
    return crc;
}

/**
 * @brief Query whether the SCD41 sensor has new measurement data available.
 *
 * @param dev_handle SCD41 device handle.
 * @param data_ready Output flag that receives readiness state.
 * @return ESP_OK on success, otherwise an esp_err_t.
 */
esp_err_t scd41_data_ready(i2c_master_dev_handle_t dev_handle, bool *data_ready)
{
    if (!dev_handle || !data_ready)
        return ESP_ERR_INVALID_ARG;

    uint8_t cmd[2] = {0xE4, 0xB8};
    uint8_t response[3];

    esp_err_t err = i2c_master_transmit(dev_handle, cmd, sizeof(cmd), pdMS_TO_TICKS(100));
    if (err != ESP_OK)
    {
        LOGE(TAG, "Transmit failed: %s", esp_err_to_name(err));
        return err;
    }

    err = i2c_master_receive(dev_handle, response, sizeof(response), pdMS_TO_TICKS(100));
    if (err != ESP_OK)
    {
        LOGE(TAG, "Receive failed: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t crc = scd41_crc8(response, 2);
    if (crc != response[2])
    {
        LOGE(TAG, "CRC mismatch: got 0x%02X, expected 0x%02X", response[2], crc);
        return ESP_ERR_INVALID_CRC;
    }

    uint16_t status = ((uint16_t)response[0] << 8) | response[1];
    *data_ready = (status & 0x8000) != 0;

    return ESP_OK;
}

/**
 * @brief Read CO2, temperature, and humidity values from an SCD41 sensor.
 *
 * @param dev_handle SCD41 device handle.
 * @param co2 Output CO2 concentration in ppm.
 * @param temp Output temperature in degrees Celsius.
 * @param rh Output relative humidity in percent.
 * @return ESP_OK on success, otherwise an esp_err_t.
 */
esp_err_t scd41_read(i2c_master_dev_handle_t dev_handle, uint16_t *co2, float *temp, float *rh)
{
    if (!dev_handle || !co2 || !temp || !rh)
        return ESP_ERR_INVALID_ARG;

    uint8_t cmd[2] = {0xEC, 0x05};
    uint8_t response[9];

    esp_err_t err = i2c_master_transmit(dev_handle, cmd, sizeof(cmd), pdMS_TO_TICKS(100));
    if (err != ESP_OK)
        return err;

    vTaskDelay(pdMS_TO_TICKS(5));

    err = i2c_master_receive(dev_handle, response, sizeof(response), pdMS_TO_TICKS(100));
    if (err != ESP_OK)
        return err;

    // CO₂
    if (scd41_crc8(response, 2) != response[2])
        return ESP_ERR_INVALID_CRC;
    *co2 = ((uint16_t)response[0] << 8) | response[1];

    // Temperature
    if (scd41_crc8(response + 3, 2) != response[5])
        return ESP_ERR_INVALID_CRC;
    uint16_t raw_temp = ((uint16_t)response[3] << 8) | response[4];
    *temp = -45.0f + 175.0f * ((float)raw_temp / 65535.0f);

    // Humidity
    if (scd41_crc8(response + 6, 2) != response[8])
        return ESP_ERR_INVALID_CRC;
    uint16_t raw_rh = ((uint16_t)response[6] << 8) | response[7];
    *rh = 100.0f * ((float)raw_rh / 65535.0f);

    return ESP_OK;
}

/**
 * @brief Configure a sensor slot on a mux channel and initialize the corresponding sensor.
 *
 * @param slots Sensor slot array for one bus.
 * @param bus_index Bus index (0 or 1).
 * @param bus_handle I2C bus handle.
 * @param tca_handle TCA9548A multiplexer handle.
 * @param ch Channel index.
 * @param type_str Sensor type string from configuration.
 * @return ESP_OK on success, otherwise an esp_err_t.
 */
static esp_err_t configure_bus_channel(sensor_slot_t *slots, int bus_index, i2c_master_bus_handle_t bus_handle, i2c_master_dev_handle_t tca_handle, uint8_t ch, const char *type_str)
{
    if (!slots || !bus_handle || !tca_handle)
    {
        LOGE(TAG, "CONFIG: bus=%d ch=%d invalid handles (bus=%p tca=%p)", bus_index, ch, bus_handle, tca_handle);
        return ESP_ERR_INVALID_ARG;
    }

    sensor_type_t new_type = sensor_type_from_str(type_str);
    sensor_type_t old_type = slots[ch].type;

    LOGD(TAG, "CONFIG ENTER: bus=%d ch=%d old=%d new=%d bus_handle=%p tca=%p slot_handle=%p", bus_index, ch, old_type, new_type, (void *)bus_handle, (void *)tca_handle, (void *)slots[ch].handle);

    if (new_type == SENSOR_NONE)
    {
        if (slots[ch].handle)
        {
            LOGD(TAG, "CONFIG: bus=%d ch=%d removing existing handle %p", bus_index, ch, (void *)slots[ch].handle);
            i2c_master_bus_rm_device(slots[ch].handle);
            slots[ch].handle = NULL;
        }
        slots[ch].type = SENSOR_NONE;
        reset_sensor_average_slot(bus_index, ch);
        reset_last_good_sensor_slot(bus_index, ch);
        return ESP_OK;
    }

    // If already configured with same type and handle present, skip re-init */
    if (old_type == new_type && slots[ch].handle != NULL)
    {
        LOGD(TAG, "CONFIG: bus=%d ch=%d already initialized (type=%d handle=%p), skipping", bus_index, ch, new_type, (void *)slots[ch].handle);
        return ESP_OK;
    }

    // Clear stale average data when a channel is reconfigured or replaced.
    reset_sensor_average_slot(bus_index, ch);
    reset_last_good_sensor_slot(bus_index, ch);

    // If a different type or no handle, remove old handle first */
    if (slots[ch].handle)
    {
        LOGD(TAG, "CONFIG: bus=%d ch=%d removing stale handle %p before re-init", bus_index, ch, (void *)slots[ch].handle);
        i2c_master_bus_rm_device(slots[ch].handle);
        slots[ch].handle = NULL;
    }

    // Select mux channel with a few retries
    esp_err_t err = ESP_ERR_INVALID_STATE;
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        LOGD(TAG, "CONFIG: bus=%d ch=%d selecting mux channel %u (attempt %d)", bus_index, ch, ch, attempt);
        err = i2c_tca9548_set_channel(tca_handle, ch);
        LOGD(TAG, "CONFIG: bus=%d ch=%d mux select -> %s", bus_index, ch, esp_err_to_name(err));
        if (err == ESP_OK)
            break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (err != ESP_OK)
    {
        LOGE(TAG, "CONFIG: bus=%d ch=%d mux select failed after retries: %s", bus_index, ch, esp_err_to_name(err));
        return err;
    }

    // Small settle time after channel select (SCD4x benefits from a bit more)
    vTaskDelay(pdMS_TO_TICKS(20));

    i2c_master_dev_handle_t h = NULL;

    // Initialize device with conservative retries for flaky states
    switch (new_type)
    {
    case SENSOR_AHT20:
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            LOGD(TAG, "CONFIG: bus=%d ch=%d AHT20 init attempt %d", bus_index, ch, attempt);
            err = i2c_aht20_init(bus_handle, &h);
            LOGD(TAG, "CONFIG: bus=%d ch=%d AHT20 init -> %s handle=%p", bus_index, ch, esp_err_to_name(err), (void *)h);
            if (err == ESP_OK)
                break;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        break;

    case SENSOR_DHT20:
        for (int attempt = 0; attempt < 3; ++attempt)
        {
            LOGD(TAG, "CONFIG: bus=%d ch=%d DHT20 init attempt %d", bus_index, ch, attempt);
            err = i2c_dht20_init(bus_handle, &h);
            LOGD(TAG, "CONFIG: bus=%d ch=%d DHT20 init -> %s handle=%p", bus_index, ch, esp_err_to_name(err), (void *)h);
            if (err == ESP_OK)
                break;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        break;

    case SENSOR_SCD41:
        // SCD4x is strict: try a few times, with slightly longer delays between attempts
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            LOGD(TAG, "CONFIG: bus=%d ch=%d SCD41 init attempt %d", bus_index, ch, attempt);
            err = i2c_init_scd41(bus_handle, &h);
            LOGD(TAG, "CONFIG: bus=%d ch=%d SCD41 init -> %s handle=%p", bus_index, ch, esp_err_to_name(err), (void *)h);
            if (err == ESP_OK)
                break;
            vTaskDelay(pdMS_TO_TICKS(50));
            // re-select mux before retrying init, in case channel dropped
            esp_err_t sel = i2c_tca9548_set_channel(tca_handle, ch);
            LOGD(TAG, "CONFIG: bus=%d ch=%d re-select mux -> %s", bus_index, ch, esp_err_to_name(sel));
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        break;

    default:
        LOGE(TAG, "CONFIG: bus=%d ch=%d unknown sensor type %d", bus_index, ch, new_type);
        return ESP_ERR_INVALID_ARG;
    }

    if (err != ESP_OK)
    {
        LOGE(TAG, "CONFIG: bus=%d ch=%d init failed after retries: %s", bus_index, ch, esp_err_to_name(err));
        return err;
    }

    // Success: store handle and type
    slots[ch].handle = h;
    slots[ch].type = new_type;

    LOGD(TAG, "CONFIG OK: bus=%d ch=%d type=%d handle=%p", bus_index, ch, new_type, (void *)h);
    return ESP_OK;
}

// Public: init_sensors_on_mux_channels
/**
 * @brief Initialize all configured sensors across both I2C multiplexer buses.
 *
 * @return ESP_OK if all configured sensors initialize successfully, otherwise an error code.
 */
esp_err_t init_sensors_on_mux_channels(void)
{
    esp_err_t ret = ESP_OK;

    LOGW(TAG, "INIT: bus0 mux=%p bus1 mux=%p", tca9548_bus0_handle, tca9548_bus1_handle);

    // Bus0
    for (uint8_t ch = 0; ch < CHANNELS_PER_BUS; ch++)
    {
        const char *type_str = bus0_sensor_settings[ch].type;
        LOGI(TAG, "INIT: bus0 ch=%d type=%s", ch, type_str);

        esp_err_t err = configure_bus_channel(
            bus0_sensors, 0,
            i2c_bus0_handle,
            tca9548_bus0_handle,
            ch, type_str);

        if (err != ESP_OK)
        {
            LOGE(TAG, "INIT: bus0 ch=%d failed: %s", ch, esp_err_to_name(err));
            ret = err;
        }
    }

    // Bus1
    for (uint8_t ch = 0; ch < CHANNELS_PER_BUS; ch++)
    {
        const char *type_str = bus1_sensor_settings[ch].type;
        LOGI(TAG, "INIT: bus1 ch=%d type=%s", ch, type_str);

        esp_err_t err = configure_bus_channel(
            bus1_sensors, 1,
            i2c_bus1_handle,
            tca9548_bus1_handle,
            ch, type_str);

        if (err != ESP_OK)
        {
            LOGE(TAG, "INIT: bus1 ch=%d failed: %s", ch, esp_err_to_name(err));
            ret = err;
        }
    }

    return ret;
}

/**
 * @brief Check whether a sensor is configured and initialized on the specified bus and slot.
 *
 * @param bus Bus index.
 * @param slot Sensor slot index.
 * @return true if a valid sensor is configured.
 */
bool configured_sensor(int bus, int slot)
{
    sensor_slot_t *slots = (bus == 0) ? bus0_sensors : bus1_sensors;
    return slots[slot].type != SENSOR_NONE;
}

/**
 * @brief Determine whether the configured sensor supports CO2 measurement.
 *
 * @param bus Bus index.
 * @param slot Sensor slot index.
 * @return true if the sensor is an SCD41.
 */
bool sensor_supports_co2(int bus, int slot)
{
    sensor_slot_t *slots = (bus == 0) ? bus0_sensors : bus1_sensors;
    return slots[slot].type == SENSOR_SCD41;
}

/**
 * @brief Read all configured sensors and publish a snapshot into the sensor queue.
 *
 * @return ESP_OK on success, otherwise an esp_err_t.
 */
esp_err_t read_sensors_into_queue(void)
{
    float snapshot[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS] = {0};

    for (uint8_t bus = 0; bus < MAX_I2C_BUSES; bus++)
    {
        sensor_slot_t *slots = (bus == 0) ? bus0_sensors : bus1_sensors;
        i2c_master_dev_handle_t tca = (bus == 0) ? tca9548_bus0_handle : tca9548_bus1_handle;

        LOGD(TAG, "READ: Starting bus %d (tca=%p)", bus, tca);

        for (uint8_t ch = 0; ch < CHANNELS_PER_BUS; ch++)
        {
            sensor_slot_t *slot = &slots[ch];

            // Always clear snapshot to avoid stale CO2/pressure/gas
            memset(snapshot[bus][ch], 0, sizeof(snapshot[bus][ch]));

            LOGD(TAG, "READ: bus=%d ch=%d type=%d handle=%p",
                 bus, ch, slot->type, slot->handle);

            // No sensor configured or not initialized
            if (slot->type == SENSOR_NONE || slot->handle == NULL)
            {
                LOGD(TAG, "READ: bus=%d ch=%d skipped (no sensor or handle NULL)", bus, ch);
                continue;
            }

            // Select mux channel
            esp_err_t err = i2c_tca9548_set_channel(tca, ch);
            if (err != ESP_OK)
            {
                LOGD(TAG, "READ: bus=%d ch=%d mux select failed: %s",
                     bus, ch, esp_err_to_name(err));
                continue;
            }

            vTaskDelay(pdMS_TO_TICKS(3));

            float temp = 0, rh = 0;
            uint16_t co2 = 0;
            bool ok = false;
            esp_err_t read_err = ESP_OK;

            switch (slot->type)
            {
            case SENSOR_AHT20:
                read_err = aht20_read(slot->handle, &temp, &rh);
                ok = (read_err == ESP_OK);
                break;

            case SENSOR_DHT20:
                read_err = dht20_read(slot->handle, &temp, &rh);
                ok = (read_err == ESP_OK);
                break;

            case SENSOR_SCD41:
                read_err = scd41_read(slot->handle, &co2, &temp, &rh);
                ok = (read_err == ESP_OK);
                break;

            default:
                ok = false;
                break;
            }

            if (!ok)
            {
                if (read_failure_count[bus][ch] < UINT8_MAX)
                    read_failure_count[bus][ch]++;
                LOGD(TAG, "READ: bus=%d ch=%d read failed (%s), failure %u/%u", bus, ch, esp_err_to_name(read_err), (unsigned)read_failure_count[bus][ch], SENSOR_READ_FAILURE_REINIT_LIMIT);

                // Preserve the last valid sample through a transient I2C
                // failure. Resetting this slot to zero makes one missed read
                // look like a permanent sensor failure to the Influx task.
                if (last_good_valid[bus][ch] &&
                    read_failure_count[bus][ch] < SENSOR_READ_FAILURE_REINIT_LIMIT)
                {
                    memcpy(snapshot[bus][ch], last_good_snapshot[bus][ch],
                           sizeof(snapshot[bus][ch]));
                    LOGD(TAG, "READ: bus=%d ch=%d using last valid sample", bus, ch);
                }
                else if (read_failure_count[bus][ch] >= SENSOR_READ_FAILURE_REINIT_LIMIT)
                {
                    reset_sensor_average_slot(bus, ch);
                    reset_last_good_sensor_slot(bus, ch);
                    LOGW(TAG, "READ: bus=%d ch=%d reinitializing after repeated failures", bus, ch);

                    // configure_bus_channel intentionally skips an unchanged
                    // type when its old handle is still present. Remove that
                    // handle first so recovery creates a real new device.
                    if (slot->handle)
                    {
                        i2c_master_bus_rm_device(slot->handle);
                        slot->handle = NULL;
                    }
                    configure_bus_channel(slots, bus,
                                          bus == 0 ? i2c_bus0_handle : i2c_bus1_handle,
                                          tca, ch,
                                          bus == 0 ? bus0_sensor_settings[ch].type : bus1_sensor_settings[ch].type);
                    reset_sensor_read_failures(bus, ch);
                }
                continue;
            }

            // Write snapshot
            snapshot[bus][ch][IDX_TEMP] = temp;
            snapshot[bus][ch][IDX_HUMIDITY] = rh;
            snapshot[bus][ch][IDX_CO2] = (slot->type == SENSOR_SCD41) ? (float)co2 : 0.0f;
            snapshot[bus][ch][IDX_TIMESTAMP] = (float)esp_timer_get_time();
            snapshot[bus][ch][IDX_VALID] = 1.0f;
                 memcpy(last_good_snapshot[bus][ch], snapshot[bus][ch],
                     sizeof(snapshot[bus][ch]));
                 last_good_valid[bus][ch] = true;
                 reset_sensor_read_failures(bus, ch);

            LOGD(TAG, "READ OK: bus=%d ch=%d T=%.2f H=%.2f CO2=%.0f",
                 bus, ch, temp, rh, snapshot[bus][ch][IDX_CO2]);
        }
    }

    LOGD(TAG, "================ RAW SENSOR ARRAY ================");
    for (int bus = 0; bus < MAX_I2C_BUSES; bus++)
    {
        for (int slot = 0; slot < CHANNELS_PER_BUS; slot++)
        {
            LOGD(TAG,
                 "RAW bus=%d slot=%d | "
                 "valid=%d temp=%.2f hum=%.2f co2=%.2f press=%.2f gas=%.2f ts=%.0f",
                 bus, slot,
                 (int)snapshot[bus][slot][IDX_VALID],
                 snapshot[bus][slot][IDX_TEMP],
                 snapshot[bus][slot][IDX_HUMIDITY],
                 snapshot[bus][slot][IDX_CO2],
                 snapshot[bus][slot][IDX_PRESSURE],
                 snapshot[bus][slot][IDX_GAS_RES],
                 snapshot[bus][slot][IDX_TIMESTAMP]);
        }
    }

    xQueueOverwrite(sensor_queue, snapshot);
    return ESP_OK;
}

// Averaging logic (unchanged except for using same snapshot layout)
/**
 * @brief Take the latest sensor snapshot and compute moving averages.
 *
 * The averaged results are published into the average queue.
 */
void sensor_data_average(void)
{
    float sensor_data[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS];
    float sensor_avg_data[MAX_I2C_BUSES][CHANNELS_PER_BUS][DATA_FIELDS] = {0};

    if (xQueuePeek(sensor_queue, &sensor_data, 0) != pdTRUE)
    {
        LOGW(TAG, "sensor_data_average: sensor_queue empty");
        return;
    }

    static const int meas_indices[] = {
        IDX_TEMP,
        IDX_HUMIDITY,
        IDX_CO2,
        IDX_PRESSURE,
        IDX_GAS_RES};
    const int meas_count = sizeof(meas_indices) / sizeof(meas_indices[0]);

    for (int bus = 0; bus < MAX_I2C_BUSES; bus++)
    {
        for (int slot = 0; slot < CHANNELS_PER_BUS; slot++)
        {
            if (!sensor_data[bus][slot][IDX_VALID])
            {
                reset_sensor_average_slot(bus, slot);
                sensor_avg_data[bus][slot][IDX_TIMESTAMP] = 0.0f;
                sensor_avg_data[bus][slot][IDX_VALID] = 0.0f;

                for (int m = 0; m < meas_count; m++)
                {
                    int field = meas_indices[m];
                    sensor_avg_data[bus][slot][field] = 0.0f;
                }
                continue;
            }

            for (int m = 0; m < meas_count; m++)
            {
                int field = meas_indices[m];
                fifoPush(bus, slot, m, sensor_data[bus][slot][field]);
                sensor_avg_data[bus][slot][field] = avg[bus][slot][m];
            }

            sensor_avg_data[bus][slot][IDX_TIMESTAMP] = sensor_data[bus][slot][IDX_TIMESTAMP];
            sensor_avg_data[bus][slot][IDX_VALID] = sensor_data[bus][slot][IDX_VALID];
        }
    }

    LOGD(TAG, "================ AVERAGED SENSOR ARRAY ================");
    for (int bus = 0; bus < MAX_I2C_BUSES; bus++)
    {
        for (int slot = 0; slot < CHANNELS_PER_BUS; slot++)
        {
            LOGD(TAG,
                 "RAW bus=%d slot=%d | "
                 "valid=%d temp=%.2f hum=%.2f co2=%.2f press=%.2f gas=%.2f ts=%.0f",
                 bus, slot,
                 (int)sensor_avg_data[bus][slot][IDX_VALID],
                 sensor_avg_data[bus][slot][IDX_TEMP],
                 sensor_avg_data[bus][slot][IDX_HUMIDITY],
                 sensor_avg_data[bus][slot][IDX_CO2],
                 sensor_avg_data[bus][slot][IDX_PRESSURE],
                 sensor_avg_data[bus][slot][IDX_GAS_RES],
                 sensor_avg_data[bus][slot][IDX_TIMESTAMP]);
        }
    }

    xQueueOverwrite(sensor_avg_queue, sensor_avg_data);
}

/**
 * @brief Push a sensor measurement value into the moving average FIFO.
 *
 * @param bus Bus index.
 * @param slot Sensor slot index.
 * @param measurement Measurement index within a sensor reading.
 * @param value Measurement value to store.
 */
void fifoPush(int bus, int slot, int measurement, float value)
{
    int head = fifoHead[bus][slot][measurement];
    int size = fifoSize[bus][slot][measurement];

    if (size < MAX_FIFO_SIZE)
    {
        sensor_fifo[bus][slot][measurement][(head + size) % MAX_FIFO_SIZE] = value;
        sum[bus][slot][measurement] += value;
        fifoSize[bus][slot][measurement]++;
    }
    else
    {
        sum[bus][slot][measurement] -= sensor_fifo[bus][slot][measurement][head];
        sensor_fifo[bus][slot][measurement][head] = value;
        sum[bus][slot][measurement] += value;

        fifoHead[bus][slot][measurement] = (head + 1) % MAX_FIFO_SIZE;
    }

    avg[bus][slot][measurement] = sum[bus][slot][measurement] / fifoSize[bus][slot][measurement];
}
