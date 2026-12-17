/**
 * @file itho_remote.c
 * @brief Itho RF virtual remote transmission and RAMSES-II receive support.
 *
 * Implements CC1101 configuration, new and legacy Itho frame encoding,
 * reception and decoding, checksum validation, duplicate detection, and
 * diagnostic logging. RF protocol details and inherited implementation
 * notices are recorded below.
 *
 * Derived from IthoCC1101 by Klusjesman, supersjimmie, and arjenhiemstra.
 * Upstream source: https://github.com/arjenhiemstra/ithowifi/tree/a93b17c0a20596912656f6e354e5e3f259ab2f9e/software/NRG_itho_wifi/main/cc1101
 * Legacy frame reference: https://github.com/arjenhiemstra/ithowifi/blob/13b28fd910f6a2ca940bb358e58c8834ba14040d/software/NRG_itho_wifi/main/cc1101/legacy_protocol.h
 * The remote packet layout, RFTCVE commands, modulation settings, receive
 * configuration, framing, checksum, and bit encoding follow that GPL-3.0 implementation.
 * The pre-RAMSES frame format follows its legacy_protocol.h.
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "itho_remote.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cc1101.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "globals.h"
#include "nvs.h"

static const char *TAG = "itho_remote";

typedef struct
{
    /** CC1101 configuration register address. */
    uint8_t address;
    /** Value written to the register. */
    uint8_t value;
} register_setting_t;

static esp_err_t write_settings(const register_setting_t *settings, size_t count);
static void set_join_status(itho_remote_join_status_t status, int64_t deadline_us);

static uint8_t s_remote_id[3];
static uint8_t s_command_counter;
static portMUX_TYPE s_join_status_mux = portMUX_INITIALIZER_UNLOCKED;
static itho_remote_join_status_t s_join_status = ITHO_REMOTE_JOIN_STATUS_UNKNOWN;
static int64_t s_join_status_deadline_us;
static portMUX_TYPE s_protocol_mux = portMUX_INITIALIZER_UNLOCKED;
static itho_rf_protocol_t s_protocol = ITHO_RF_PROTOCOL_NEW;
static uint8_t s_legacy_previous_frame = 85;

enum
{
    ITHO_LEGACY_FRAME_LENGTH = 19,
    ITHO_LEGACY_REPEAT_COUNT = 3,
    ITHO_LEGACY_CMD_LOW = 0xEFFD,
    ITHO_LEGACY_CMD_MEDIUM = 0xEFF8,
    ITHO_LEGACY_CMD_HIGH = 0xEFF4,
    ITHO_LEGACY_CMD_JOIN = 0x01FE,
    ITHO_LEGACY_CMD_LEAVE = 0x03FD,
};

/** CC1101 transmit power settings used by the Itho transmitter. */
static const uint8_t s_pa_table[8] = {0x6F, 0x26, 0x2E, 0x8C, 0x87, 0xCD, 0xC7, 0xC0};
/** CC1101 power settings used for the receive configuration. */
static const uint8_t s_pa_table_receive[8] = {0x6F, 0x26, 0x2E, 0x7F, 0x8A, 0x84, 0xCA, 0xC4};
/** RAMSES-II bind/join command template; the local remote ID is inserted at send time. */
static const uint8_t s_join_command[] = {0x1F, 0xC9, 0x0C, 0x00, 0x22, 0xF1, 0x00, 0x00, 0x00, 0x01, 0x10, 0xE0, 0x00, 0x00, 0x00};
/** RAMSES-II leave/unbind command template. */
static const uint8_t s_leave_command[] = {0x1F, 0xC9, 0x06, 0x00, 0x1F, 0xC9, 0x00, 0x00, 0x00};
/** RAMSES-II fan speed command templates for low, medium, and high. */
static const uint8_t s_speed_low_command[] = {0x22, 0xF1, 0x03, 0x00, 0x02, 0x04};
static const uint8_t s_speed_medium_command[] = {0x22, 0xF1, 0x03, 0x00, 0x03, 0x04};
static const uint8_t s_speed_high_command[] = {0x22, 0xF1, 0x03, 0x00, 0x04, 0x04};

/** Load the persisted RF protocol, defaulting to the new protocol if absent. */
static esp_err_t load_protocol(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("itho_rf", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND)
    {
        LOGI(TAG, "RF protocol setting not found; using new protocol");
        return ESP_OK;
    }
    if (err != ESP_OK)
    {
        LOGE(TAG, "Failed to open RF protocol settings: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t stored_protocol = ITHO_RF_PROTOCOL_NEW;
    err = nvs_get_u8(handle, "protocol", &stored_protocol);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND)
    {
        LOGI(TAG, "RF protocol setting not found; using new protocol");
        return ESP_OK;
    }
    if (err != ESP_OK)
    {
        LOGE(TAG, "Failed to read RF protocol setting: %s", esp_err_to_name(err));
        return err;
    }
    if (stored_protocol > ITHO_RF_PROTOCOL_OLD)
    {
        LOGW(TAG, "Invalid stored RF protocol %u; using new protocol", stored_protocol);
        return ESP_OK;
    }

    s_protocol = (itho_rf_protocol_t)stored_protocol;
    LOGI(TAG, "Using %s Itho RF protocol", s_protocol == ITHO_RF_PROTOCOL_OLD ? "old" : "new");
    return ESP_OK;
}

/** @copydoc itho_remote_get_protocol */
itho_rf_protocol_t itho_remote_get_protocol(void)
{
    portENTER_CRITICAL(&s_protocol_mux);
    itho_rf_protocol_t protocol = s_protocol;
    portEXIT_CRITICAL(&s_protocol_mux);
    return protocol;
}

/** @copydoc itho_remote_set_protocol */
esp_err_t itho_remote_set_protocol(itho_rf_protocol_t protocol)
{
    if (protocol != ITHO_RF_PROTOCOL_NEW && protocol != ITHO_RF_PROTOCOL_OLD)
    {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open("itho_rf", NVS_READWRITE, &handle);
    if (err != ESP_OK)
    {
        LOGE(TAG, "Failed to open RF protocol settings for writing: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_u8(handle, "protocol", (uint8_t)protocol);
    if (err == ESP_OK)
    {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK)
    {
        LOGE(TAG, "Failed to save RF protocol setting: %s", esp_err_to_name(err));
        return err;
    }

    portENTER_CRITICAL(&s_protocol_mux);
    s_protocol = protocol;
    portEXIT_CRITICAL(&s_protocol_mux);
    s_legacy_previous_frame = 85;
    set_join_status(ITHO_REMOTE_JOIN_STATUS_UNKNOWN, 0);
    LOGI(TAG, "Selected %s Itho RF protocol", protocol == ITHO_RF_PROTOCOL_OLD ? "old" : "new");
    return ESP_OK;
}

static void set_join_status(itho_remote_join_status_t status, int64_t deadline_us)
{
    portENTER_CRITICAL(&s_join_status_mux);
    s_join_status = status;
    s_join_status_deadline_us = deadline_us;
    portEXIT_CRITICAL(&s_join_status_mux);
}

itho_remote_join_status_t itho_remote_get_join_status(void)
{
    const int64_t now = esp_timer_get_time();
    bool timed_out = false;
    portENTER_CRITICAL(&s_join_status_mux);
    if (s_join_status == ITHO_REMOTE_JOIN_STATUS_PENDING && now >= s_join_status_deadline_us)
    {
        s_join_status = ITHO_REMOTE_JOIN_STATUS_UNCONFIRMED;
        s_join_status_deadline_us = 0;
        timed_out = true;
    }
    itho_remote_join_status_t status = s_join_status;
    portEXIT_CRITICAL(&s_join_status_mux);

    if (timed_out)
    {
        LOGW(TAG, "Virtual remote join was not confirmed within 5 seconds");
    }
    return status;
}

/** Read a CC1101 status register until two successive samples agree. */
static esp_err_t read_stable_status(uint8_t address, uint8_t *value)
{
    uint8_t previous = 0;
    esp_err_t err = cc1101_read_status_register(address, &previous);
    if (err != ESP_OK)
    {
        return err;
    }

    for (unsigned int attempt = 0; attempt < ITHO_STATUS_STABILIZE_ATTEMPTS; attempt++)
    {
        uint8_t current = 0;
        err = cc1101_read_status_register(address, &current);
        if (err != ESP_OK)
        {
            return err;
        }
        if (current == previous)
        {
            *value = current;
            return ESP_OK;
        }
        previous = current;
        esp_rom_delay_us(1);
    }

    LOGE(TAG, "CC1101 status register 0x%02X did not stabilize", address);
    return ESP_ERR_INVALID_RESPONSE;
}

/** @copydoc itho_remote_init */
esp_err_t itho_remote_init(void)
{
    set_join_status(ITHO_REMOTE_JOIN_STATUS_UNKNOWN, 0);

    esp_err_t err = load_protocol();
    if (err != ESP_OK)
    {
        return err;
    }

    uint8_t mac[6];
    err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err != ESP_OK)
    {
        LOGE(TAG, "Failed to read station MAC for virtual remote ID: %s", esp_err_to_name(err));
        return err;
    }

    s_remote_id[0] = mac[3];
    s_remote_id[1] = mac[4];
    s_remote_id[2] = (uint8_t)(mac[5] - 1);
    s_command_counter = 0;

    LOGI(TAG, "Itho virtual remote ID: %02X:%02X:%02X", s_remote_id[0], s_remote_id[1], s_remote_id[2]);
    return ESP_OK;
}

static esp_err_t wait_for_marcstate(uint8_t expected_state)
{
    const int64_t deadline = esp_timer_get_time() + ITHO_TX_TIMEOUT_US;
    for (;;)
    {
        uint8_t marcstate = 0;
        esp_err_t err = read_stable_status(CC1101_STATUS_MARCSTATE, &marcstate);
        if (err != ESP_OK)
        {
            return err;
        }

        marcstate &= CC1101_MARCSTATE_MASK;
        if (marcstate == expected_state)
        {
            return ESP_OK;
        }
        if (marcstate == CC1101_MARCSTATE_RXFIFO_OVERFLOW || marcstate == CC1101_MARCSTATE_TXFIFO_UNDERFLOW)
        {
            LOGE(TAG, "CC1101 entered FIFO error state 0x%02X while waiting for 0x%02X", marcstate, expected_state);
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (esp_timer_get_time() >= deadline)
        {
            LOGE(TAG, "Timed out waiting for CC1101 MARCSTATE 0x%02X (got 0x%02X)", expected_state, marcstate);
            return ESP_ERR_TIMEOUT;
        }
        esp_rom_delay_us(100);
    }
}

/** Configure packet mode and put the CC1101 into receive state. */
static esp_err_t arm_receive_packet(void)
{
    static const register_setting_t packet_settings[] = {
        {CC1101_MDMCFG4, 0x6A},
        {CC1101_MDMCFG3, 0x83},
        {CC1101_DEVIATN, 0x50},
        {CC1101_PKTCTRL0, 0x02},
        {CC1101_SYNC1, 0xBB},
        {CC1101_SYNC0, 0x2A},
        {CC1101_MDMCFG2, 0x03},
        {CC1101_PKTCTRL1, 0x00},
    };

    esp_err_t err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_FLUSH_RX);
    }
    if (err == ESP_OK)
    {
        err = write_settings(packet_settings, sizeof(packet_settings) / sizeof(packet_settings[0]));
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_RX);
    }
    if (err == ESP_OK)
    {
        err = wait_for_marcstate(CC1101_MARCSTATE_RX);
    }
    return err;
}

/** @copydoc itho_remote_start_receive */
esp_err_t itho_remote_start_receive(void)
{
    static const register_setting_t initial_settings[] = {
        {CC1101_FSCAL2, 0x00},
        {CC1101_MCSM0, 0x18},
        {CC1101_FREQ2, 0x21},
        {CC1101_FREQ1, 0x65},
        {CC1101_FREQ0, 0x6A},
        {CC1101_IOCFG0, 0x2E},
        {CC1101_IOCFG2, 0x06},
        {CC1101_FSCTRL1, 0x0F},
        {CC1101_FSCTRL0, 0x00},
        {CC1101_MDMCFG4, 0x6A},
        {CC1101_MDMCFG3, 0x83},
        {CC1101_MDMCFG2, 0x10},
        {CC1101_MDMCFG1, 0x22},
        {CC1101_MDMCFG0, 0xF8},
        {CC1101_CHANNR, 0x00},
        {CC1101_DEVIATN, 0x50},
        {CC1101_FREND1, 0x56},
        {CC1101_FREND0, 0x10},
        {CC1101_MCSM0, 0x18},
        {CC1101_FOCCFG, 0x16},
        {CC1101_BSCFG, 0x6C},
        {CC1101_AGCCTRL2, 0x43},
        {CC1101_AGCCTRL1, 0x40},
        {CC1101_AGCCTRL0, 0x91},
        {CC1101_FSCAL3, 0xE9},
        {CC1101_FSCAL2, 0x21},
        {CC1101_FSCAL1, 0x00},
        {CC1101_FSCAL0, 0x1F},
        {CC1101_FSTEST, 0x59},
        {CC1101_TEST2, 0x81},
        {CC1101_TEST1, 0x35},
        {CC1101_TEST0, 0x09},
        {CC1101_PKTCTRL1, 0x04},
        {CC1101_PKTCTRL0, 0x32},
        {CC1101_ADDR, 0x00},
        {CC1101_PKTLEN, 0xFF},
    };

    esp_err_t err = cc1101_send_strobe(CC1101_STROBE_RESET);
    if (err == ESP_OK)
    {
        err = cc1101_write_register(CC1101_TEST0, 0x09);
    }
    if (err == ESP_OK)
    {
        err = cc1101_write_register(CC1101_FSCAL2, 0x00);
    }
    if (err == ESP_OK)
    {
        err = cc1101_write_burst(0x3E, s_pa_table_receive, sizeof(s_pa_table_receive));
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_CALIBRATE);
    }
    if (err == ESP_OK)
    {
        err = wait_for_marcstate(CC1101_MARCSTATE_IDLE);
    }
    if (err == ESP_OK)
    {
        err = write_settings(initial_settings, sizeof(initial_settings) / sizeof(initial_settings[0]));
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_CALIBRATE);
    }
    if (err == ESP_OK)
    {
        err = wait_for_marcstate(CC1101_MARCSTATE_IDLE);
    }
    if (err == ESP_OK)
    {
        err = cc1101_write_register(CC1101_MCSM0, 0x18);
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    }
    if (err == ESP_OK)
    {
        err = cc1101_write_register(CC1101_MDMCFG2, 0x00);
    }
    if (err == ESP_OK)
    {
        err = cc1101_write_register(CC1101_IOCFG0, 0x0D);
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_RX);
    }
    if (err == ESP_OK)
    {
        err = wait_for_marcstate(CC1101_MARCSTATE_RX);
    }
    if (err == ESP_OK)
    {
        err = arm_receive_packet();
    }
    if (err != ESP_OK)
    {
        LOGE(TAG, "Failed to configure CC1101 receive mode: %s", esp_err_to_name(err));
    }
    else
    {
        LOGI(TAG, "CC1101 listening for Itho RF packets");
    }
    return err;
}

/** Append a single encoded bit to a bounded output frame. */
static bool append_bit(uint8_t *frame, size_t capacity, size_t *byte_index, uint8_t *bit_offset, uint8_t value)
{
    if (*byte_index >= capacity)
    {
        return false;
    }
    if (value != 0)
    {
        frame[*byte_index] |= (uint8_t)(1U << (7U - *bit_offset));
    }

    (*bit_offset)++;
    if (*bit_offset == 8)
    {
        *bit_offset = 0;
        (*byte_index)++;
    }
    return true;
}

/** Encode decoded message bytes into the Itho on-air bit representation. */
static esp_err_t encode_message(const uint8_t *decoded, size_t decoded_length, uint8_t *frame, size_t *frame_length)
{
    static const uint8_t start_bytes[14] = {0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAB, 0xFE, 0x00, 0xB3, 0x2A, 0xAB, 0x2A};
    size_t byte_index = sizeof(start_bytes);
    uint8_t bit_offset = 0;
    uint8_t pattern_counter = 0;
    uint8_t bit_select = 4;

    if (!decoded || !frame || !frame_length || decoded_length == 0 || sizeof(start_bytes) >= ITHO_FRAME_CAPACITY)
    {
        return ESP_ERR_INVALID_ARG;
    }

    memset(frame, 0, ITHO_FRAME_CAPACITY);
    memcpy(frame, start_bytes, sizeof(start_bytes));

    for (size_t byte = 0; byte < decoded_length; byte++)
    {
        for (unsigned int bit = 0; bit < 8; bit++)
        {
            if (pattern_counter == 8)
            {
                pattern_counter = 0;
                if (!append_bit(frame, ITHO_FRAME_CAPACITY, &byte_index, &bit_offset, 1) || !append_bit(frame, ITHO_FRAME_CAPACITY, &byte_index, &bit_offset, 0))
                {
                    return ESP_ERR_INVALID_SIZE;
                }
            }

            uint8_t data_bit = (decoded[byte] >> bit_select) & 1U;
            bit_select = (uint8_t)((bit_select + 1U) & 7U);

            if (!append_bit(frame, ITHO_FRAME_CAPACITY, &byte_index, &bit_offset, data_bit) || !append_bit(frame, ITHO_FRAME_CAPACITY, &byte_index, &bit_offset, (uint8_t)(data_bit ^ 1U)))
            {
                return ESP_ERR_INVALID_SIZE;
            }
            pattern_counter += 2;
        }
    }

    while (bit_offset != 0)
    {
        if (!append_bit(frame, ITHO_FRAME_CAPACITY, &byte_index, &bit_offset, 1) || !append_bit(frame, ITHO_FRAME_CAPACITY, &byte_index, &bit_offset, 0))
        {
            return ESP_ERR_INVALID_SIZE;
        }
    }

    if (byte_index + 8 > ITHO_FRAME_CAPACITY)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    frame[byte_index++] = (decoded_length % 2 == 0) ? 0xAC : 0xCA;
    for (unsigned int i = 0; i < 7; i++)
    {
        frame[byte_index++] = 0xAA;
    }
    *frame_length = byte_index;
    return ESP_OK;
}

/** Build a new-protocol frame, adding remote IDs, counter, and checksum. */
static esp_err_t build_frame(const uint8_t *command, size_t command_length, bool is_join, uint8_t *frame, size_t *frame_length)
{
    uint8_t decoded[32] = {0};
    if (!command || command_length == 0 || command_length + 6 > sizeof(decoded))
    {
        return ESP_ERR_INVALID_ARG;
    }

    size_t decoded_length = 0;
    if (is_join)
    {
        decoded[decoded_length++] = 0x18;
        memcpy(&decoded[decoded_length], s_remote_id, sizeof(s_remote_id));
        decoded_length += sizeof(s_remote_id);
        memcpy(&decoded[decoded_length], s_remote_id, sizeof(s_remote_id));
        decoded_length += sizeof(s_remote_id);

        uint8_t join_command[sizeof(s_join_command)];
        memcpy(join_command, s_join_command, sizeof(join_command));
        memcpy(&join_command[6], s_remote_id, sizeof(s_remote_id));
        memcpy(&join_command[12], s_remote_id, sizeof(s_remote_id));
        memcpy(&decoded[decoded_length], join_command, sizeof(join_command));
        decoded_length += sizeof(join_command);
    }
    else
    {
        decoded[decoded_length++] = 0x16;
        memcpy(&decoded[decoded_length], s_remote_id, sizeof(s_remote_id));
        decoded_length += sizeof(s_remote_id);
        decoded[decoded_length++] = ++s_command_counter;

        memcpy(&decoded[decoded_length], command, command_length);
        decoded_length += command_length;
    }

    uint8_t checksum = 0;
    for (size_t i = 0; i < decoded_length; i++)
    {
        checksum = (uint8_t)(checksum + decoded[i]);
    }
    decoded[decoded_length++] = (uint8_t)(0U - checksum);

    return encode_message(decoded, decoded_length, frame, frame_length);
}

static esp_err_t write_settings(const register_setting_t *settings, size_t count)
{
    for (size_t i = 0; i < count; i++)
    {
        esp_err_t err = cc1101_write_register(settings[i].address, settings[i].value);
        if (err != ESP_OK)
        {
            LOGE(TAG, "Failed to write CC1101 register 0x%02X: %s", settings[i].address, esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

/** Calculate the checksum used by the legacy Itho frame format. */
static uint8_t legacy_crc(uint64_t data)
{
    uint8_t remainder = 0;
    for (int bit = 39; bit >= 0; bit--)
    {
        uint8_t top = remainder >> 7;
        remainder <<= 1;
        if ((top ^ (uint8_t)((data >> bit) & 1U)) != 0)
        {
            remainder ^= 0x8C;
        }
    }
    return remainder ^ 0x6A;
}

static void legacy_put_bit(uint8_t frame[ITHO_LEGACY_FRAME_LENGTH], size_t *position, uint8_t value)
{
    if (value != 0)
    {
        frame[*position / 8] |= (uint8_t)(1U << (7U - (*position % 8U)));
    }
    (*position)++;
}

static void legacy_put_byte(uint8_t frame[ITHO_LEGACY_FRAME_LENGTH], size_t *position, uint8_t value, int highest_bit)
{
    for (int bit = highest_bit; bit >= 0; bit--)
    {
        legacy_put_bit(frame, position, (uint8_t)((value >> bit) & 1U));
    }
}

/** Build one legacy one-way RF frame, including its previous-frame state. */
static void build_legacy_frame(uint16_t remote_id, uint16_t command, uint8_t previous, uint8_t frame[ITHO_LEGACY_FRAME_LENGTH])
{
    const bool is_join_leave = command == ITHO_LEGACY_CMD_JOIN || command == ITHO_LEGACY_CMD_LEAVE;
    const uint64_t data = (0x5DULL << 32) | ((uint64_t)(remote_id & 0x7FFFU) << 17) | ((uint64_t)(is_join_leave ? 0U : 1U) << 16) | command;
    const uint64_t message = (data << 8) | legacy_crc(data);
    static const uint8_t preamble[] = {170, 170, 170, 173};
    size_t position = 0;

    memset(frame, 0, ITHO_LEGACY_FRAME_LENGTH);
    for (size_t i = 0; i < sizeof(preamble); i++)
    {
        legacy_put_byte(frame, &position, preamble[i], 7);
    }
    legacy_put_bit(frame, &position, 0);
    for (int bit = 47; bit >= 0; bit--)
    {
        uint8_t value = (uint8_t)((message >> bit) & 1U);
        legacy_put_bit(frame, &position, value);
        legacy_put_bit(frame, &position, (uint8_t)!value);
    }
    legacy_put_byte(frame, &position, 170, 6);
    legacy_put_byte(frame, &position, 171, 7);
    legacy_put_byte(frame, &position, previous, 7);
}

/** Configure the CC1101 transmitter for the selected protocol and frame size. */
static esp_err_t prepare_transmit(size_t frame_length, bool legacy_protocol)
{
    static const register_setting_t base_settings[] = {
        {CC1101_IOCFG0, 0x2E},
        {CC1101_FREQ2, 0x21},
        {CC1101_FREQ1, 0x65},
        {CC1101_FREQ0, 0x6A},
        {CC1101_MDMCFG4, 0x5A},
        {CC1101_MDMCFG3, 0x83},
        {CC1101_MDMCFG2, 0x00},
        {CC1101_MDMCFG1, 0x22},
        {CC1101_MDMCFG0, 0xF8},
        {CC1101_CHANNR, 0x00},
        {CC1101_DEVIATN, 0x50},
        {CC1101_FREND0, 0x17},
        {CC1101_MCSM0, 0x18},
        {CC1101_FSCAL3, 0xA9},
        {CC1101_FSCAL2, 0x2A},
        {CC1101_FSCAL1, 0x00},
        {CC1101_FSCAL0, 0x11},
        {CC1101_FSTEST, 0x59},
        {CC1101_TEST2, 0x81},
        {CC1101_TEST1, 0x35},
        {CC1101_TEST0, 0x0B},
        {CC1101_PKTCTRL0, 0x12},
        {CC1101_ADDR, 0x00},
        {CC1101_PKTLEN, 0xFF},
    };

    static const register_setting_t new_tx_settings[] = {
        {CC1101_MDMCFG4, 0x5A},
        {CC1101_MDMCFG3, 0x83},
        {CC1101_DEVIATN, 0x50},
        {CC1101_IOCFG0, 0x2D},
        {CC1101_IOCFG1, 0x0B},
    };

    static const register_setting_t old_tx_settings[] = {
        {CC1101_MDMCFG4, 0x68},
        {CC1101_MDMCFG3, 0x43},
        {CC1101_DEVIATN, 0x40},
        {CC1101_IOCFG0, 0x2D},
        {CC1101_IOCFG1, 0x0B},
    };

    static const register_setting_t new_fifo_settings[] = {
        {CC1101_MDMCFG4, 0x5A},
        {CC1101_MDMCFG3, 0x83},
        {CC1101_DEVIATN, 0x50},
        {CC1101_IOCFG0, 0x2E},
        {CC1101_IOCFG1, 0x2E},
        {CC1101_PKTCTRL0, 0x00},
        {CC1101_PKTCTRL1, 0x00},
    };

    static const register_setting_t old_fifo_settings[] = {
        {CC1101_MDMCFG4, 0x68},
        {CC1101_MDMCFG3, 0x43},
        {CC1101_DEVIATN, 0x40},
        {CC1101_IOCFG0, 0x2E},
        {CC1101_IOCFG1, 0x2E},
        {CC1101_PKTCTRL0, 0x00},
        {CC1101_PKTCTRL1, 0x00},
    };

    const register_setting_t *tx_settings = legacy_protocol ? old_tx_settings : new_tx_settings;
    const size_t tx_settings_count = legacy_protocol ? sizeof(old_tx_settings) / sizeof(old_tx_settings[0]) : sizeof(new_tx_settings) / sizeof(new_tx_settings[0]);
    const register_setting_t *fifo_settings = legacy_protocol ? old_fifo_settings : new_fifo_settings;
    const size_t fifo_settings_count = legacy_protocol ? sizeof(old_fifo_settings) / sizeof(old_fifo_settings[0]) : sizeof(new_fifo_settings) / sizeof(new_fifo_settings[0]);

    if (frame_length == 0 || frame_length > UINT8_MAX)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    if (err == ESP_OK)
    {
        esp_rom_delay_us(1);
        err = cc1101_write_register(CC1101_IOCFG0, 0x2E);
    }
    if (err == ESP_OK)
    {
        esp_rom_delay_us(1);
        err = cc1101_write_register(CC1101_IOCFG1, 0x2E);
    }
    if (err == ESP_OK)
    {
        esp_rom_delay_us(1);
        err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_SLEEP);
    }
    if (err == ESP_OK)
    {
        esp_rom_delay_us(2);
        err = cc1101_send_strobe(CC1101_STROBE_RESET);
    }
    if (err != ESP_OK)
    {
        return err;
    }

    esp_rom_delay_us(1);
    err = write_settings(base_settings, sizeof(base_settings) / sizeof(base_settings[0]));
    if (err == ESP_OK)
    {
        err = cc1101_write_burst(0x3E, s_pa_table, sizeof(s_pa_table));
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    }
    if (err == ESP_OK)
    {
        err = write_settings(tx_settings, tx_settings_count);
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_TX);
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    }
    if (err == ESP_OK)
    {
        err = write_settings(tx_settings, 3);
    }
    if (err == ESP_OK)
    {
        err = write_settings(fifo_settings, fifo_settings_count);
    }
    if (err == ESP_OK)
    {
        err = cc1101_write_register(CC1101_PKTLEN, (uint8_t)frame_length);
    }
    return err;
}

/** Load and transmit one encoded frame, handling FIFO refill and TX completion. */
static esp_err_t transmit_frame(const uint8_t *frame, size_t frame_length)
{
    uint8_t tx_status = 0;
    esp_err_t err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    if (err == ESP_OK)
    {
        err = read_stable_status(CC1101_STATUS_TXBYTES, &tx_status);
    }
    if (err != ESP_OK)
    {
        return err;
    }

    if ((tx_status & CC1101_TXBYTES_UNDERFLOW) != 0)
    {
        err = cc1101_send_strobe(CC1101_STROBE_IDLE);
        if (err == ESP_OK)
        {
            err = cc1101_send_strobe(CC1101_STROBE_FLUSH_TX);
        }
        if (err != ESP_OK)
        {
            return err;
        }
    }

    err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    if (err != ESP_OK)
    {
        return err;
    }

    size_t index = frame_length <= ITHO_FIFO_SAFE_LOAD ? frame_length : ITHO_FIFO_SAFE_LOAD;
    err = cc1101_write_burst(CC1101_TXFIFO, frame, index);
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_TX);
    }
    if (err != ESP_OK)
    {
        return err;
    }

    const int64_t deadline = esp_timer_get_time() + ITHO_TX_TIMEOUT_US;
    while (index < frame_length)
    {
        err = read_stable_status(CC1101_STATUS_TXBYTES, &tx_status);
        if (err != ESP_OK)
        {
            return err;
        }
        if ((tx_status & CC1101_TXBYTES_UNDERFLOW) != 0)
        {
            LOGE(TAG, "CC1101 TX FIFO underflow while streaming frame");
            return ESP_ERR_INVALID_RESPONSE;
        }

        const uint8_t bytes_in_fifo = tx_status & CC1101_TXBYTES_COUNT_MASK;
        if (bytes_in_fifo <= ITHO_FIFO_SAFE_LOAD - 2)
        {
            size_t free_bytes = ITHO_FIFO_SAFE_LOAD - bytes_in_fifo;
            size_t remaining = frame_length - index;
            size_t bytes_to_write = remaining < free_bytes ? remaining : free_bytes;
            for (size_t i = 0; i < bytes_to_write; i++)
            {
                err = cc1101_write_register(CC1101_TXFIFO, frame[index + i]);
                if (err != ESP_OK)
                {
                    return err;
                }
            }
            index += bytes_to_write;
        }
        else if (esp_timer_get_time() >= deadline)
        {
            LOGE(TAG, "Timed out waiting for free CC1101 TX FIFO space");
            return ESP_ERR_TIMEOUT;
        }

        if (index < frame_length)
        {
            esp_rom_delay_us(100);
        }
    }

    for (;;)
    {
        uint8_t marcstate = 0;
        err = read_stable_status(CC1101_STATUS_MARCSTATE, &marcstate);
        if (err != ESP_OK)
        {
            return err;
        }
        marcstate &= CC1101_MARCSTATE_MASK;
        if (marcstate == CC1101_MARCSTATE_IDLE)
        {
            return ESP_OK;
        }
        if (marcstate == CC1101_MARCSTATE_TXFIFO_UNDERFLOW)
        {
            LOGE(TAG, "CC1101 entered TX FIFO underflow state");
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (esp_timer_get_time() >= deadline)
        {
            LOGE(TAG, "Timed out waiting for CC1101 TX to finish (MARCSTATE=0x%02X)", marcstate);
            return ESP_ERR_TIMEOUT;
        }
        esp_rom_delay_us(100);
    }
}

/** Return the CC1101 to its receive configuration after transmission. */
static esp_err_t finish_transmit(void)
{
    esp_err_t err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    if (err != ESP_OK)
    {
        return err;
    }
    esp_rom_delay_us(1);

    err = cc1101_write_register(CC1101_IOCFG0, 0x2E);
    if (err == ESP_OK)
    {
        err = cc1101_write_register(CC1101_IOCFG1, 0x2E);
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_IDLE);
    }
    if (err == ESP_OK)
    {
        err = cc1101_send_strobe(CC1101_STROBE_SLEEP);
    }
    return err;
}

/** Build and transmit one new-protocol command frame. */
static esp_err_t send_command(const uint8_t *command, size_t command_length, bool is_join)
{
    uint8_t frame[ITHO_FRAME_CAPACITY];
    size_t frame_length = 0;
    esp_err_t err = build_frame(command, command_length, is_join, frame, &frame_length);
    if (err != ESP_OK)
    {
        return err;
    }

    for (unsigned int attempt = 0; attempt < ITHO_SEND_RETRIES; attempt++)
    {
        err = prepare_transmit(frame_length, false);
        if (err == ESP_OK)
        {
            err = transmit_frame(frame, frame_length);
        }

        esp_err_t finish_err = finish_transmit();
        if (err == ESP_OK)
        {
            err = finish_err;
        }
        if (err != ESP_OK)
        {
            LOGE(TAG, "Itho RF transmission attempt %u/%u failed: %s", attempt + 1, ITHO_SEND_RETRIES, esp_err_to_name(err));
            return err;
        }
        if (attempt + 1 < ITHO_SEND_RETRIES)
        {
            vTaskDelay(pdMS_TO_TICKS(ITHO_RETRY_DELAY_MS));
        }
    }

    return ESP_OK;
}

static uint8_t legacy_previous_code(uint16_t command)
{
    if (command == ITHO_LEGACY_CMD_JOIN)
    {
        return 77;
    }
    if (command == ITHO_LEGACY_CMD_LEAVE)
    {
        return 82;
    }
    return 85;
}

/** Transmit the repeated legacy-format representation of a command. */
static esp_err_t send_legacy_command(uint16_t command)
{
    const uint32_t remote_identity = ((uint32_t)s_remote_id[0] << 16) | ((uint32_t)s_remote_id[1] << 8) | s_remote_id[2];
    const uint16_t legacy_id = (uint16_t)((remote_identity ^ (remote_identity >> 15)) & 0x7FFFU);
    uint8_t first_frame[ITHO_LEGACY_FRAME_LENGTH];
    uint8_t repeated_frame[ITHO_LEGACY_FRAME_LENGTH];
    const uint8_t next_previous = legacy_previous_code(command);
    build_legacy_frame(legacy_id, command, s_legacy_previous_frame, first_frame);
    build_legacy_frame(legacy_id, command, next_previous, repeated_frame);

    for (unsigned int repeat = 0; repeat < ITHO_LEGACY_REPEAT_COUNT; repeat++)
    {
        const uint8_t *frame = repeat == 0 ? first_frame : repeated_frame;
        esp_err_t err = prepare_transmit(ITHO_LEGACY_FRAME_LENGTH, true);
        if (err == ESP_OK)
        {
            err = transmit_frame(frame, ITHO_LEGACY_FRAME_LENGTH);
        }

        esp_err_t finish_err = finish_transmit();
        if (err == ESP_OK)
        {
            err = finish_err;
        }
        if (err != ESP_OK)
        {
            LOGE(TAG, "Legacy Itho RF transmission repeat %u/%u failed: %s", repeat + 1, ITHO_LEGACY_REPEAT_COUNT, esp_err_to_name(err));
            return err;
        }
        if (repeat + 1 < ITHO_LEGACY_REPEAT_COUNT)
        {
            vTaskDelay(pdMS_TO_TICKS(55));
        }
    }

    s_legacy_previous_frame = next_previous;
    LOGI(TAG, "Sent legacy Itho RF command 0x%04X using 15-bit remote ID 0x%04X", command, legacy_id);
    return ESP_OK;
}

/** Drain received FIFO bytes until RF silence, timeout, or buffer exhaustion. */
static esp_err_t read_received_frame(uint8_t *frame, size_t capacity, size_t *frame_length)
{
    if (!frame || !frame_length || capacity == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *frame_length = 0;
    int64_t last_fifo_read = esp_timer_get_time();
    const int64_t deadline = last_fifo_read + ITHO_RX_PACKET_TIMEOUT_US;
    for (;;)
    {
        uint8_t rx_status = 0;
        esp_err_t err = read_stable_status(CC1101_STATUS_RXBYTES, &rx_status);
        if (err != ESP_OK)
        {
            return err;
        }
        if ((rx_status & CC1101_RXBYTES_OVERFLOW) != 0)
        {
            LOGW(TAG, "CC1101 RX FIFO overflowed");
            return ESP_ERR_INVALID_RESPONSE;
        }

        size_t bytes_in_fifo = rx_status & CC1101_RXBYTES_COUNT_MASK;
        if (bytes_in_fifo == 0)
        {
            int64_t now = esp_timer_get_time();
            if (now - last_fifo_read >= ITHO_RX_SILENCE_US)
            {
                return ESP_OK;
            }
            if (now >= deadline)
            {
                LOGW(TAG, "Timed out while waiting for the received RF packet to finish");
                return ESP_ERR_TIMEOUT;
            }
            esp_rom_delay_us(100);
            continue;
        }

        size_t available = capacity - *frame_length;
        if (available == 0)
        {
            return ESP_ERR_INVALID_SIZE;
        }
        size_t bytes_to_read = bytes_in_fifo < available ? bytes_in_fifo : available;
        if (bytes_to_read > 1)
        {
            bytes_to_read--;
        }
        err = cc1101_read_burst(CC1101_RXFIFO, &frame[*frame_length], bytes_to_read);
        if (err != ESP_OK)
        {
            return err;
        }

        *frame_length += bytes_to_read;
        last_fifo_read = esp_timer_get_time();
    }
}

/** Decode the captured on-air bit encoding into protocol bytes. */
static esp_err_t decode_received_frame(const uint8_t *frame, size_t frame_length, uint8_t *decoded, size_t capacity, size_t *decoded_length)
{
    if (!frame || !decoded || !decoded_length || frame_length == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    size_t expected_length = (frame_length / 5) * 2;
    if (frame_length % 5 >= 3)
    {
        expected_length++;
    }
    if (expected_length > capacity)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    memset(decoded, 0, capacity);
    size_t output_byte = 0;
    uint8_t output_bit = 4;
    uint8_t input_bit = 0;

    for (size_t i = 0; i < frame_length; i++)
    {
        for (int bit = 7; bit >= 0; bit--)
        {
            if (input_bit == 0 || input_bit == 2 || input_bit == 4 || input_bit == 6)
            {
                if (output_byte >= capacity)
                {
                    return ESP_ERR_INVALID_SIZE;
                }
                uint8_t value = (frame[i] >> bit) & 1U;
                decoded[output_byte] |= (uint8_t)(value << output_bit);
                output_bit++;
                if (output_bit > 7)
                {
                    output_bit = 0;
                }
                if (output_bit == 4)
                {
                    output_byte++;
                }
            }

            input_bit++;
            if (input_bit > 9)
            {
                input_bit = 0;
            }
        }
    }

    *decoded_length = expected_length;
    return ESP_OK;
}

static void format_hex(const uint8_t *bytes, size_t length, char *text, size_t capacity)
{
    size_t used = 0;
    if (capacity == 0)
    {
        return;
    }
    text[0] = '\0';

    for (size_t i = 0; i < length && used < capacity - 1; i++)
    {
        int written = snprintf(&text[used], capacity - used, "%s%02X", i == 0 ? "" : " ", bytes[i]);
        if (written < 0 || (size_t)written >= capacity - used)
        {
            text[capacity - 1] = '\0';
            return;
        }
        used += (size_t)written;
    }
}

static uint32_t read_decoded_id(const uint8_t *decoded, size_t position)
{
    return ((uint32_t)decoded[position] << 16) | ((uint32_t)decoded[position + 1] << 8) | decoded[position + 2];
}

/** Parsed address and control fields for one decoded RAMSES-II message. */
typedef struct
{
    uint8_t header;
    uint32_t device_id0;
    uint32_t device_id1;
    uint32_t device_id2;
    uint16_t opcode;
    uint8_t param0;
    bool has_param0;
    size_t payload_position;
    size_t payload_length;
    size_t checksum_position;
    bool checksum_valid;
} received_itho_message_t;

/** Complete parsed message metadata, including payload and checksum result. */
typedef struct
{
    bool valid;
    int64_t last_seen_us;
    uint32_t device_id0;
    uint32_t device_id1;
    uint32_t device_id2;
    uint16_t opcode;
    size_t payload_length;
    uint8_t payload[64];
} received_frame_cache_entry_t;

static received_frame_cache_entry_t s_received_frame_cache[ITHO_RX_DEDUP_SLOTS];

/** Parse a RAMSES-II message and validate its additive checksum. */
static bool parse_received_message(const uint8_t *decoded, size_t decoded_length, received_itho_message_t *message)
{
    if (!decoded || !message || decoded_length < 5)
    {
        return false;
    }

    memset(message, 0, sizeof(*message));
    message->header = decoded[0];
    size_t position = 1;
    const uint8_t address_fields = (decoded[0] >> 2) & 0x03;

    if (address_fields == 0x00 || address_fields == 0x02 || address_fields == 0x03)
    {
        if (decoded_length - position < 3)
        {
            return false;
        }
        message->device_id0 = read_decoded_id(decoded, position);
        position += 3;
        if (address_fields == 0x00 || address_fields == 0x03)
        {
            if (decoded_length - position < 3)
            {
                return false;
            }
            message->device_id1 = read_decoded_id(decoded, position);
            position += 3;
        }
        if (address_fields == 0x00 || address_fields == 0x02)
        {
            if (decoded_length - position < 3)
            {
                return false;
            }
            message->device_id2 = read_decoded_id(decoded, position);
            position += 3;
        }
    }
    else
    {
        if (decoded_length - position < 3)
        {
            return false;
        }
        message->device_id2 = read_decoded_id(decoded, position);
        position += 3;
    }

    if ((decoded[0] & 0x02) != 0)
    {
        if (position >= decoded_length)
        {
            return false;
        }
        message->param0 = decoded[position++];
        message->has_param0 = true;
    }
    if ((decoded[0] & 0x01) != 0)
    {
        if (position >= decoded_length)
        {
            return false;
        }
        position++;
    }
    if (decoded_length - position < 3)
    {
        return false;
    }

    message->opcode = ((uint16_t)decoded[position] << 8) | decoded[position + 1];
    message->payload_length = decoded[position + 2];
    message->payload_position = position + 3;
    message->checksum_position = message->payload_position + message->payload_length;
    if (message->checksum_position >= decoded_length)
    {
        return false;
    }

    uint8_t sum = 0;
    for (size_t i = 0; i < message->checksum_position; i++)
    {
        sum = (uint8_t)(sum + decoded[i]);
    }
    message->checksum_valid =
        (uint8_t)(sum + decoded[message->checksum_position]) == 0;
    return true;
}

/** Mark a pending virtual remote join as confirmed when a matching bind arrives. */
static void confirm_virtual_remote_join(const received_itho_message_t *message)
{
    if (((message->header >> 4) & 0x03) != ITHO_MESSAGE_TYPE_W || message->opcode != ITHO_BIND_OPCODE || message->device_id1 != read_decoded_id(s_remote_id, 0))
    {
        return;
    }

    bool confirmed = false;
    bool timed_out = false;
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_join_status_mux);
    if (s_join_status == ITHO_REMOTE_JOIN_STATUS_PENDING)
    {
        if (now >= s_join_status_deadline_us)
        {
            s_join_status = ITHO_REMOTE_JOIN_STATUS_UNCONFIRMED;
            timed_out = true;
        }
        else
        {
            s_join_status = ITHO_REMOTE_JOIN_STATUS_JOINED;
            confirmed = true;
        }
        s_join_status_deadline_us = 0;
    }
    portEXIT_CRITICAL(&s_join_status_mux);

    if (timed_out)
    {
        LOGW(TAG, "Virtual remote join was not confirmed within 5 seconds");
    }
    if (confirmed)
    {
        LOGI(TAG, "Itho fan confirmed virtual remote join (fan ID=%06lX)", (unsigned long)message->device_id0);
    }
}

typedef struct
{
    uint16_t opcode;
    const char *name;
} itho_opcode_name_t;

static const itho_opcode_name_t s_itho_opcode_names[] = {
    {0x1060, "device_battery"},
    {0x10E0, "device_info"},
    {0x1298, "co2_level"},
    {0x12A0, "humidity_temp"},
    {0x1FC9, "bind"},
    {0x22F3, "timer"},
    {0x22F8, "demand_mode"},
    {0x31D9, "fan_status"},
    {0x31DA, "fan_telemetry"},
    {0x31E0, "vent_demand"},
};

/**
 * @brief Map a decoded Itho/RAMSES-II opcode and payload to a readable command name.
 */
/** Map recognized opcodes and fan-mode payloads to diagnostic labels. */
static const char *received_command_name(const uint8_t *decoded, const received_itho_message_t *message)
{
    const uint8_t *payload = &decoded[message->payload_position];
    if (message->opcode == 0x22F1)
    {
        if (message->payload_length >= 3 && payload[0] == 0x00 && payload[2] == 0x04)
        {
            switch (payload[1])
            {
            case 0x02:
                return "low";
            case 0x03:
                return "medium";
            case 0x04:
                return "high";
            default:
                break;
            }
        }
        return "fan_mode";
    }

    for (size_t i = 0; i < sizeof(s_itho_opcode_names) / sizeof(s_itho_opcode_names[0]); i++)
    {
        if (s_itho_opcode_names[i].opcode == message->opcode)
        {
            return s_itho_opcode_names[i].name;
        }
    }
    return "unknown";
}

/** Check the recent-message cache and record a new message for deduplication. */
static bool is_duplicate_received_message(const uint8_t *decoded, const received_itho_message_t *message)
{
    if (!decoded || !message || message->payload_length > sizeof(s_received_frame_cache[0].payload))
    {
        return false;
    }

    const int64_t now = esp_timer_get_time();
    const uint8_t *payload = &decoded[message->payload_position];
    size_t replacement_index = 0;
    int64_t oldest_seen_us = INT64_MAX;
    for (size_t i = 0; i < ITHO_RX_DEDUP_SLOTS; i++)
    {
        received_frame_cache_entry_t *entry = &s_received_frame_cache[i];
        if (entry->valid && entry->device_id0 == message->device_id0 &&
            entry->device_id1 == message->device_id1 &&
            entry->device_id2 == message->device_id2 &&
            entry->opcode == message->opcode &&
            entry->payload_length == message->payload_length &&
            memcmp(entry->payload, payload, message->payload_length) == 0)
        {
            const bool duplicate = now - entry->last_seen_us < ITHO_RX_DEDUP_WINDOW_US;
            entry->last_seen_us = now;
            return duplicate;
        }

        if (!entry->valid)
        {
            replacement_index = i;
            break;
        }
        if (entry->last_seen_us < oldest_seen_us)
        {
            oldest_seen_us = entry->last_seen_us;
            replacement_index = i;
        }
    }

    received_frame_cache_entry_t *entry = &s_received_frame_cache[replacement_index];
    entry->device_id0 = message->device_id0;
    entry->device_id1 = message->device_id1;
    entry->device_id2 = message->device_id2;
    entry->opcode = message->opcode;
    entry->payload_length = message->payload_length;
    memcpy(entry->payload, payload, message->payload_length);
    entry->last_seen_us = now;
    entry->valid = true;
    return false;
}

/**
 * @brief Convert a raw CC1101 RSSI status byte to dBm (868 MHz, 38.4 kBaud offset = 74 dB).
 */
static float cc1101_rssi_to_dbm(uint8_t rssi_raw)
{
    return ((float)(int8_t)rssi_raw / 2.0f) - 74.0f;
}

/**
 * @brief Extract the 7-bit CC1101 LQI value (0..127, lower is better) from the status byte.
 */
static unsigned int cc1101_lqi_value(uint8_t lqi_raw)
{
    return (unsigned int)(lqi_raw & 0x7Fu);
}

/** Validate, classify, and log a decoded Itho message. */
static void log_decoded_message(const uint8_t *decoded, size_t decoded_length, uint8_t rssi, uint8_t lqi)
{
    if (decoded_length < 5)
    {
        return;
    }

    received_itho_message_t message;
    if (!parse_received_message(decoded, decoded_length, &message))
    {
        char decoded_hex[97];
        size_t shown_length = decoded_length < 32 ? decoded_length : 32;
        format_hex(decoded, shown_length, decoded_hex, sizeof(decoded_hex));
        LOGD(TAG, "Ignoring undecoded Itho frame (RSSI=%.1f dBm LQI=%u): %s", cc1101_rssi_to_dbm(rssi), cc1101_lqi_value(lqi), decoded_hex);
        return;
    }

    if (!message.checksum_valid)
    {
        LOGD(TAG, "Ignoring Itho frame with bad checksum: opcode=0x%04X "
                  "RSSI=%.1f dBm LQI=%u",
             message.opcode, cc1101_rssi_to_dbm(rssi), cc1101_lqi_value(lqi));
        return;
    }

    const char *command = received_command_name(decoded, &message);
    const char *message_type[] = {"RQ", "I", "W", "RP"};
    const char *param0 = message.has_param0 ? "set" : "none";
    char payload_hex[ITHO_DECODED_CAPACITY * 3 + 1];
    size_t shown_payload_length = message.payload_length;
    format_hex(&decoded[message.payload_position], shown_payload_length, payload_hex, sizeof(payload_hex));
    if (shown_payload_length == 0)
    {
        memcpy(payload_hex, "-", 2);
    }

    confirm_virtual_remote_join(&message);

    const bool duplicate = is_duplicate_received_message(decoded, &message);

    LOGI(TAG,
         "RX Itho %s id=%06lX/%06lX/%06lX opcode=0x%04X (%s) "
         "param0=%s:0x%02X payload[%u]=%s checksum=OK duplicate=%s RSSI=%.1f dBm LQI=%u",
         message_type[(message.header >> 4) & 0x03],
         (unsigned long)message.device_id0, (unsigned long)message.device_id1,
         (unsigned long)message.device_id2, message.opcode, command,
         param0, message.param0, (unsigned int)message.payload_length,
         payload_hex, duplicate ? "yes" : "no", cc1101_rssi_to_dbm(rssi), cc1101_lqi_value(lqi));
}

/** Decode and log a capture that fits in the normal RF frame buffer. */
static void log_received_frame(const uint8_t *frame, size_t frame_length, uint8_t rssi, uint8_t lqi)
{
    uint8_t decoded[ITHO_DECODED_CAPACITY];
    size_t decoded_length = 0;
    esp_err_t err = decode_received_frame(frame, frame_length, decoded,
                                          sizeof(decoded), &decoded_length);
    if (err != ESP_OK || decoded_length < 5)
    {
        char raw_hex[97];
        size_t shown_length = frame_length < 32 ? frame_length : 32;
        format_hex(frame, shown_length, raw_hex, sizeof(raw_hex));
        LOGD(TAG, "Ignoring undecodable RF frame (RSSI=%.1f dBm LQI=%u len=%u): %s", cc1101_rssi_to_dbm(rssi), cc1101_lqi_value(lqi), (unsigned int)frame_length, raw_hex);
        return;
    }

    log_decoded_message(decoded, decoded_length, rssi, lqi);
}

/** Scan the captured portion of an oversized frame for checksum-valid messages. */
static void log_oversized_capture_details(const uint8_t *frame, size_t frame_length, uint8_t rssi, uint8_t lqi)
{
    uint8_t decoded[ITHO_DECODED_CAPACITY];
    size_t decoded_length = 0;
    esp_err_t err = decode_received_frame(frame, frame_length, decoded,
                                          sizeof(decoded), &decoded_length);
    if (err != ESP_OK)
    {
        LOGW(TAG, "Could not decode oversized RF capture (len=%u): %s", (unsigned int)frame_length, esp_err_to_name(err));
        return;
    }

    size_t messages_found = 0;
    for (size_t offset = 0; offset + 5 <= decoded_length; offset++)
    {
        received_itho_message_t message;
        if (!parse_received_message(&decoded[offset], decoded_length - offset, &message) || !message.checksum_valid)
        {
            continue;
        }

        log_decoded_message(&decoded[offset], decoded_length - offset, rssi, lqi);
        messages_found++;
    }

    if (messages_found > 0)
    {
        LOGW(TAG, "Scanned oversized RF capture and processed %u checksum-valid message candidate(s) "
                  "(captured=%u decoded=%u)",
             (unsigned int)messages_found, (unsigned int)frame_length, (unsigned int)decoded_length);
        return;
    }

    received_itho_message_t message;
    if (parse_received_message(decoded, decoded_length, &message))
    {
        static const char *message_type[] = {"RQ", "I", "W", "RP"};
        LOGW(TAG, "Oversized RF capture has a complete message with invalid checksum: "
                  "type=%s id0=%06lX id1=%06lX id2=%06lX opcode=0x%04X "
                  "(captured=%u decoded=%u)",
             message_type[(message.header >> 4) & 0x03],
             (unsigned long)message.device_id0, (unsigned long)message.device_id1,
             (unsigned long)message.device_id2, message.opcode,
             (unsigned int)frame_length, (unsigned int)decoded_length);
        return;
    }

    char decoded_hex[97];
    size_t shown_length = decoded_length < 32 ? decoded_length : 32;
    format_hex(decoded, shown_length, decoded_hex, sizeof(decoded_hex));
    LOGW(TAG,
         "Oversized RF capture has no complete Itho message "
         "(captured=%u decoded=%u first decoded bytes: %s)",
         (unsigned int)frame_length, (unsigned int)decoded_length, decoded_hex);
}

/** @copydoc itho_remote_receive_packet */
esp_err_t itho_remote_receive_packet(void)
{
    uint8_t frame[ITHO_FRAME_CAPACITY];
    size_t frame_length = 0;
    esp_err_t err = read_received_frame(frame, sizeof(frame), &frame_length);
    if ((err == ESP_OK || err == ESP_ERR_INVALID_SIZE) && frame_length > 0)
    {
        uint8_t rssi = 0;
        uint8_t lqi = 0;
        esp_err_t status_err = cc1101_read_status_register(CC1101_STATUS_RSSI, &rssi);
        if (status_err == ESP_OK)
        {
            status_err = read_stable_status(CC1101_STATUS_LQI, &lqi);
        }
        if (status_err != ESP_OK)
        {
            LOGW(TAG, "Could not read RF signal status before rearming receiver: %s", esp_err_to_name(status_err));
            if (err == ESP_OK)
            {
                err = status_err;
            }
        }
        if (err == ESP_OK)
        {
            log_received_frame(frame, frame_length, rssi, lqi);
        }
        else if (err == ESP_ERR_INVALID_SIZE)
        {
            log_oversized_capture_details(frame, frame_length, rssi, lqi);
        }
    }

    esp_err_t arm_err = arm_receive_packet();
    if (arm_err != ESP_OK)
    {
        return arm_err;
    }
    if (err == ESP_ERR_INVALID_SIZE)
    {
        char raw_hex[73];
        size_t shown_length = frame_length < 24 ? frame_length : 24;
        format_hex(frame, shown_length, raw_hex, sizeof(raw_hex));
        LOGW(TAG, "RF capture exceeded %u-byte buffer; discarded remaining data "
                  "(captured=%u, first bytes: %s)",
             (unsigned int)ITHO_FRAME_CAPACITY, (unsigned int)frame_length, raw_hex);
        return ESP_OK;
    }
    return err;
}

/** @copydoc itho_remote_check_receive */
esp_err_t itho_remote_check_receive(void)
{
    uint8_t marcstate = 0;
    esp_err_t err = read_stable_status(CC1101_STATUS_MARCSTATE, &marcstate);
    if (err != ESP_OK)
    {
        return err;
    }
    marcstate &= CC1101_MARCSTATE_MASK;
    if (marcstate == CC1101_MARCSTATE_RX)
    {
        return ESP_OK;
    }

    LOGW(TAG, "CC1101 left RX state (MARCSTATE=0x%02X); restarting listener", marcstate);
    return itho_remote_start_receive();
}

/** @copydoc itho_remote_send_join */
esp_err_t itho_remote_send_join(void)
{
    if (itho_remote_get_protocol() == ITHO_RF_PROTOCOL_OLD)
    {
        LOGI(TAG, "Sending legacy one-way join command from remote ID %02X:%02X:%02X",
             s_remote_id[0], s_remote_id[1], s_remote_id[2]);
        esp_err_t err = send_legacy_command(ITHO_LEGACY_CMD_JOIN);
        set_join_status(err == ESP_OK ? ITHO_REMOTE_JOIN_STATUS_OLD_PROTOCOL_SENT
                                      : ITHO_REMOTE_JOIN_STATUS_UNCONFIRMED,
                        0);
        return err;
    }

    set_join_status(ITHO_REMOTE_JOIN_STATUS_PENDING, esp_timer_get_time() + ITHO_JOIN_TIMEOUT_US);
    LOGI(TAG, "Sending RFTCVE join request from remote ID %02X:%02X:%02X", s_remote_id[0], s_remote_id[1], s_remote_id[2]);
    esp_err_t err = send_command(s_join_command, sizeof(s_join_command), true);
    if (err != ESP_OK)
    {
        set_join_status(ITHO_REMOTE_JOIN_STATUS_UNCONFIRMED, 0);
    }
    return err;
}

/** @copydoc itho_remote_send_leave */
esp_err_t itho_remote_send_leave(void)
{
    esp_err_t err = itho_remote_get_protocol() == ITHO_RF_PROTOCOL_OLD ? send_legacy_command(ITHO_LEGACY_CMD_LEAVE) : send_command(s_leave_command, sizeof(s_leave_command), false);
    if (err == ESP_OK)
    {
        set_join_status(ITHO_REMOTE_JOIN_STATUS_LEAVE_UNCONFIRMED, 0);
    }
    return err;
}

/** @copydoc itho_remote_send_speed */
esp_err_t itho_remote_send_speed(uint8_t speed)
{
    if (itho_remote_get_protocol() == ITHO_RF_PROTOCOL_OLD)
    {
        switch (speed)
        {
        case FANSPEED_LOW:
            return send_legacy_command(ITHO_LEGACY_CMD_LOW);
        case FANSPEED_MEDIUM:
            return send_legacy_command(ITHO_LEGACY_CMD_MEDIUM);
        case FANSPEED_HIGH:
            return send_legacy_command(ITHO_LEGACY_CMD_HIGH);
        default:
            LOGE(TAG, "Unsupported legacy Itho RF speed value: %u", speed);
            return ESP_ERR_INVALID_ARG;
        }
    }

    switch (speed)
    {
    case FANSPEED_LOW:
        return send_command(s_speed_low_command, sizeof(s_speed_low_command), false);
    case FANSPEED_MEDIUM:
        return send_command(s_speed_medium_command, sizeof(s_speed_medium_command), false);
    case FANSPEED_HIGH:
        return send_command(s_speed_high_command, sizeof(s_speed_high_command), false);
    default:
        LOGE(TAG, "Unsupported Itho RF speed value: %u", speed);
        return ESP_ERR_INVALID_ARG;
    }
}
