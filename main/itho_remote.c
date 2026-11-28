/*
 * Derived from IthoCC1101 by Klusjesman, supersjimmie, and arjenhiemstra.
 * Upstream source: https://github.com/arjenhiemstra/ithowifi/tree/a93b17c0a20596912656f6e354e5e3f259ab2f9e/software/NRG_itho_wifi/main/cc1101
 * The remote packet layout, RFTCVE commands, modulation settings, receive
 * configuration, framing, checksum, and bit encoding follow that GPL-3.0 implementation.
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

static const char *TAG = "itho_remote";

#define ITHO_FRAME_CAPACITY 162
#define ITHO_FIFO_CAPACITY 64
#define ITHO_FIFO_SAFE_LOAD (ITHO_FIFO_CAPACITY - 3)
#define ITHO_SEND_RETRIES 3
#define ITHO_RETRY_DELAY_MS 40
#define ITHO_TX_TIMEOUT_US 500000
#define ITHO_RX_PACKET_TIMEOUT_US 200000
#define ITHO_RX_SILENCE_US 5000
#define ITHO_RX_DEDUP_WINDOW_US 500000
#define ITHO_RX_DEDUP_SLOTS 8
#define ITHO_STATUS_STABILIZE_ATTEMPTS 8
#define ITHO_JOIN_TIMEOUT_US 5000000
#define ITHO_MESSAGE_TYPE_W 2
#define ITHO_BIND_OPCODE 0x1FC9

#define CC1101_IOCFG1 0x01
#define CC1101_IOCFG0 0x02
#define CC1101_IOCFG2 0x00
#define CC1101_SYNC1 0x04
#define CC1101_SYNC0 0x05
#define CC1101_PKTLEN 0x06
#define CC1101_PKTCTRL1 0x07
#define CC1101_PKTCTRL0 0x08
#define CC1101_ADDR 0x09
#define CC1101_CHANNR 0x0A
#define CC1101_FSCTRL1 0x0B
#define CC1101_FSCTRL0 0x0C
#define CC1101_FREQ2 0x0D
#define CC1101_FREQ1 0x0E
#define CC1101_FREQ0 0x0F
#define CC1101_MDMCFG4 0x10
#define CC1101_MDMCFG3 0x11
#define CC1101_MDMCFG2 0x12
#define CC1101_MDMCFG1 0x13
#define CC1101_MDMCFG0 0x14
#define CC1101_DEVIATN 0x15
#define CC1101_MCSM0 0x18
#define CC1101_FOCCFG 0x19
#define CC1101_BSCFG 0x1A
#define CC1101_AGCCTRL2 0x1B
#define CC1101_AGCCTRL1 0x1C
#define CC1101_AGCCTRL0 0x1D
#define CC1101_FREND1 0x21
#define CC1101_FREND0 0x22
#define CC1101_FSCAL3 0x23
#define CC1101_FSCAL2 0x24
#define CC1101_FSCAL1 0x25
#define CC1101_FSCAL0 0x26
#define CC1101_FSTEST 0x29
#define CC1101_TEST2 0x2C
#define CC1101_TEST1 0x2D
#define CC1101_TEST0 0x2E
#define CC1101_TXFIFO 0x3F
#define CC1101_RXFIFO 0x3F
#define CC1101_STATUS_LQI 0x33
#define CC1101_STATUS_RSSI 0x34
#define CC1101_STATUS_MARCSTATE 0x35
#define CC1101_STATUS_TXBYTES 0x3A
#define CC1101_STATUS_RXBYTES 0x3B

#define CC1101_STROBE_IDLE 0x36
#define CC1101_STROBE_FLUSH_RX 0x3A
#define CC1101_STROBE_SLEEP 0x39
#define CC1101_STROBE_TX 0x35
#define CC1101_STROBE_FLUSH_TX 0x3B
#define CC1101_STROBE_CALIBRATE 0x33
#define CC1101_STROBE_RX 0x34

#define CC1101_MARCSTATE_MASK 0x1F
#define CC1101_MARCSTATE_IDLE 0x01
#define CC1101_MARCSTATE_RX 0x0D
#define CC1101_MARCSTATE_RXFIFO_OVERFLOW 0x11
#define CC1101_MARCSTATE_TXFIFO_UNDERFLOW 0x16
#define CC1101_TXBYTES_UNDERFLOW 0x80
#define CC1101_TXBYTES_COUNT_MASK 0x7F
#define CC1101_RXBYTES_OVERFLOW 0x80
#define CC1101_RXBYTES_COUNT_MASK 0x7F

typedef struct
{
    uint8_t address;
    uint8_t value;
} register_setting_t;

static esp_err_t write_settings(const register_setting_t *settings, size_t count);

static uint8_t s_remote_id[3];
static uint8_t s_command_counter;
static portMUX_TYPE s_join_status_mux = portMUX_INITIALIZER_UNLOCKED;
static itho_remote_join_status_t s_join_status = ITHO_REMOTE_JOIN_STATUS_UNKNOWN;
static int64_t s_join_status_deadline_us;

static const uint8_t s_pa_table[8] = {0x6F, 0x26, 0x2E, 0x8C, 0x87, 0xCD, 0xC7, 0xC0};
static const uint8_t s_pa_table_receive[8] = {0x6F, 0x26, 0x2E, 0x7F, 0x8A, 0x84, 0xCA, 0xC4};
static const uint8_t s_join_command[] = {0x1F, 0xC9, 0x0C, 0x00, 0x22, 0xF1, 0x00, 0x00, 0x00, 0x01, 0x10, 0xE0, 0x00, 0x00, 0x00};
static const uint8_t s_leave_command[] = {0x1F, 0xC9, 0x06, 0x00, 0x1F, 0xC9, 0x00, 0x00, 0x00};
static const uint8_t s_speed_low_command[] = {0x22, 0xF1, 0x03, 0x00, 0x02, 0x04};
static const uint8_t s_speed_medium_command[] = {0x22, 0xF1, 0x03, 0x00, 0x03, 0x04};
static const uint8_t s_speed_high_command[] = {0x22, 0xF1, 0x03, 0x00, 0x04, 0x04};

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
    if (s_join_status == ITHO_REMOTE_JOIN_STATUS_PENDING &&
        now >= s_join_status_deadline_us)
    {
        s_join_status = ITHO_REMOTE_JOIN_STATUS_UNCONFIRMED;
        s_join_status_deadline_us = 0;
        timed_out = true;
    }
    itho_remote_join_status_t status = s_join_status;
    portEXIT_CRITICAL(&s_join_status_mux);

    if (timed_out)
    {
        ESP_LOGW(TAG, "Virtual remote join was not confirmed within 5 seconds");
    }
    return status;
}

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

    ESP_LOGE(TAG, "CC1101 status register 0x%02X did not stabilize", address);
    return ESP_ERR_INVALID_RESPONSE;
}

esp_err_t itho_remote_init(void)
{
    set_join_status(ITHO_REMOTE_JOIN_STATUS_UNKNOWN, 0);

    uint8_t mac[6];
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to read station MAC for virtual remote ID: %s", esp_err_to_name(err));
        return err;
    }

    s_remote_id[0] = mac[3];
    s_remote_id[1] = mac[4];
    s_remote_id[2] = (uint8_t)(mac[5] - 1);
    s_command_counter = 0;

    ESP_LOGI(TAG, "Itho virtual remote ID: %02X:%02X:%02X",
             s_remote_id[0], s_remote_id[1], s_remote_id[2]);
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
        if (marcstate == CC1101_MARCSTATE_RXFIFO_OVERFLOW ||
            marcstate == CC1101_MARCSTATE_TXFIFO_UNDERFLOW)
        {
            ESP_LOGE(TAG, "CC1101 entered FIFO error state 0x%02X while waiting for 0x%02X",
                     marcstate, expected_state);
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (esp_timer_get_time() >= deadline)
        {
            ESP_LOGE(TAG, "Timed out waiting for CC1101 MARCSTATE 0x%02X (got 0x%02X)", expected_state, marcstate);
            return ESP_ERR_TIMEOUT;
        }
        esp_rom_delay_us(100);
    }
}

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
        ESP_LOGE(TAG, "Failed to configure CC1101 receive mode: %s", esp_err_to_name(err));
    }
    else
    {
        ESP_LOGI(TAG, "CC1101 listening for Itho RF packets");
    }
    return err;
}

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

static esp_err_t build_frame(const uint8_t *command, size_t command_length, bool is_join, uint8_t *frame, size_t *frame_length)
{
    uint8_t decoded[32] = {0};
    if (!command || command_length == 0 || command_length + 6 > sizeof(decoded))
    {
        return ESP_ERR_INVALID_ARG;
    }

    size_t decoded_length = 0;
    decoded[decoded_length++] = 0x16;
    memcpy(&decoded[decoded_length], s_remote_id, sizeof(s_remote_id));
    decoded_length += sizeof(s_remote_id);
    decoded[decoded_length++] = ++s_command_counter;

    if (is_join)
    {
        uint8_t join_command[sizeof(s_join_command)];
        memcpy(join_command, s_join_command, sizeof(join_command));
        memcpy(&join_command[6], s_remote_id, sizeof(s_remote_id));
        memcpy(&join_command[12], s_remote_id, sizeof(s_remote_id));
        memcpy(&decoded[decoded_length], join_command, sizeof(join_command));
        decoded_length += sizeof(join_command);
    }
    else
    {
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
            ESP_LOGE(TAG, "Failed to write CC1101 register 0x%02X: %s", settings[i].address, esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

static esp_err_t prepare_transmit(size_t frame_length)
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
    static const register_setting_t tx_settings[] = {
        {CC1101_MDMCFG4, 0x5A},
        {CC1101_MDMCFG3, 0x83},
        {CC1101_DEVIATN, 0x50},
        {CC1101_IOCFG0, 0x2D},
        {CC1101_IOCFG1, 0x0B},
    };
    static const register_setting_t fifo_settings[] = {
        {CC1101_MDMCFG4, 0x5A},
        {CC1101_MDMCFG3, 0x83},
        {CC1101_DEVIATN, 0x50},
        {CC1101_IOCFG0, 0x2E},
        {CC1101_IOCFG1, 0x2E},
        {CC1101_PKTCTRL0, 0x00},
        {CC1101_PKTCTRL1, 0x00},
    };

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
        err = write_settings(tx_settings, sizeof(tx_settings) / sizeof(tx_settings[0]));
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
        err = write_settings(fifo_settings, sizeof(fifo_settings) / sizeof(fifo_settings[0]));
    }
    if (err == ESP_OK)
    {
        err = cc1101_write_register(CC1101_PKTLEN, (uint8_t)frame_length);
    }
    return err;
}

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
            ESP_LOGE(TAG, "CC1101 TX FIFO underflow while streaming frame");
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
            ESP_LOGE(TAG, "Timed out waiting for free CC1101 TX FIFO space");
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
            ESP_LOGE(TAG, "CC1101 entered TX FIFO underflow state");
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (esp_timer_get_time() >= deadline)
        {
            ESP_LOGE(TAG, "Timed out waiting for CC1101 TX to finish (MARCSTATE=0x%02X)", marcstate);
            return ESP_ERR_TIMEOUT;
        }
        esp_rom_delay_us(100);
    }
}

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
        err = prepare_transmit(frame_length);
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
            ESP_LOGE(TAG, "Itho RF transmission attempt %u/%u failed: %s", attempt + 1, ITHO_SEND_RETRIES, esp_err_to_name(err));
            return err;
        }
        if (attempt + 1 < ITHO_SEND_RETRIES)
        {
            vTaskDelay(pdMS_TO_TICKS(ITHO_RETRY_DELAY_MS));
        }
    }

    return ESP_OK;
}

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
            ESP_LOGW(TAG, "CC1101 RX FIFO overflowed");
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
                ESP_LOGW(TAG, "Timed out while waiting for the received RF packet to finish");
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

static void confirm_virtual_remote_join(const received_itho_message_t *message)
{
    if (((message->header >> 4) & 0x03) != ITHO_MESSAGE_TYPE_W ||
        message->opcode != ITHO_BIND_OPCODE ||
        message->device_id1 != read_decoded_id(s_remote_id, 0))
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
        ESP_LOGW(TAG, "Virtual remote join was not confirmed within 5 seconds");
    }
    if (confirmed)
    {
        ESP_LOGI(TAG, "Itho fan confirmed virtual remote join (fan ID=%06lX)",
                 (unsigned long)message->device_id0);
    }
}

static const char *received_command_name(const uint8_t *decoded, const received_itho_message_t *message)
{
    const uint8_t *payload = &decoded[message->payload_position];
    if (message->opcode == 0x1FC9)
    {
        return "bind";
    }
    if (message->opcode == 0x22F1 && message->payload_length >= 3 && payload[0] == 0x00 && payload[2] == 0x04)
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
    return "unknown";
}

static bool is_duplicate_received_message(const uint8_t *decoded, const received_itho_message_t *message)
{
    if (!decoded || !message ||
        message->payload_length > sizeof(s_received_frame_cache[0].payload))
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

static void log_received_frame(const uint8_t *frame, size_t frame_length, uint8_t rssi, uint8_t lqi)
{
    uint8_t decoded[64];
    size_t decoded_length = 0;
    esp_err_t err = decode_received_frame(frame, frame_length, decoded,
                                          sizeof(decoded), &decoded_length);
    if (err != ESP_OK || decoded_length < 5)
    {
        char raw_hex[97];
        size_t shown_length = frame_length < 32 ? frame_length : 32;
        format_hex(frame, shown_length, raw_hex, sizeof(raw_hex));
        ESP_LOGD(TAG, "Ignoring undecodable RF frame (RSSI=0x%02X LQI=0x%02X len=%u): %s", rssi, lqi, (unsigned int)frame_length, raw_hex);
        return;
    }

    received_itho_message_t message;
    if (!parse_received_message(decoded, decoded_length, &message))
    {
        char decoded_hex[97];
        size_t shown_length = decoded_length < 32 ? decoded_length : 32;
        format_hex(decoded, shown_length, decoded_hex, sizeof(decoded_hex));
        ESP_LOGD(TAG, "Ignoring undecoded Itho frame (RSSI=0x%02X LQI=0x%02X): %s", rssi, lqi, decoded_hex);
        return;
    }

    const char *command = received_command_name(decoded, &message);
    const char *message_type[] = {"RQ", "I", "W", "RP"};
    const char *param0 = message.has_param0 ? "set" : "none";
    char payload_hex[97];
    size_t shown_payload_length = message.payload_length < 32 ? message.payload_length : 32;
    format_hex(&decoded[message.payload_position], shown_payload_length, payload_hex, sizeof(payload_hex));
    if (shown_payload_length == 0)
    {
        memcpy(payload_hex, "-", 2);
    }

    if (!message.checksum_valid)
    {
        ESP_LOGD(TAG, "Ignoring Itho frame with bad checksum: opcode=0x%04X "
                      "RSSI=0x%02X LQI=0x%02X",
                 message.opcode, rssi, lqi);
        return;
    }

    confirm_virtual_remote_join(&message);

    if (is_duplicate_received_message(decoded, &message))
    {
        return;
    }

    if (strcmp(command, "unknown") == 0)
    {
        ESP_LOGD(TAG, "Ignoring unrecognized Itho message: opcode=0x%04X payload[%u]=%s", message.opcode, (unsigned int)message.payload_length, payload_hex);
        return;
    }

    ESP_LOGI(TAG,
             "RX Itho %s id=%06lX/%06lX/%06lX opcode=0x%04X (%s) "
             "param0=%s:0x%02X payload[%u]=%s checksum=OK RSSI=0x%02X LQI=0x%02X",
             message_type[(message.header >> 4) & 0x03],
             (unsigned long)message.device_id0, (unsigned long)message.device_id1,
             (unsigned long)message.device_id2, message.opcode, command,
             param0, message.param0, (unsigned int)message.payload_length,
             payload_hex, rssi, lqi);
}

esp_err_t itho_remote_receive_packet(void)
{
    uint8_t frame[ITHO_FRAME_CAPACITY];
    size_t frame_length = 0;
    esp_err_t err = read_received_frame(frame, sizeof(frame), &frame_length);
    if (err == ESP_OK && frame_length > 0)
    {
        uint8_t rssi = 0;
        uint8_t lqi = 0;
        err = cc1101_read_status_register(CC1101_STATUS_RSSI, &rssi);
        if (err == ESP_OK)
        {
            err = cc1101_read_status_register(CC1101_STATUS_LQI, &lqi);
        }
        if (err == ESP_OK)
        {
            log_received_frame(frame, frame_length, rssi, lqi);
        }
    }

    esp_err_t arm_err = arm_receive_packet();
    if (arm_err != ESP_OK)
    {
        return arm_err;
    }
    if (err == ESP_ERR_INVALID_SIZE)
    {
        ESP_LOGD(TAG, "Discarded RF capture exceeding the %u-byte buffer", (unsigned int)ITHO_FRAME_CAPACITY);
        return ESP_OK;
    }
    return err;
}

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

    ESP_LOGW(TAG, "CC1101 left RX state (MARCSTATE=0x%02X); restarting listener", marcstate);
    return itho_remote_start_receive();
}

esp_err_t itho_remote_send_join(void)
{
    set_join_status(ITHO_REMOTE_JOIN_STATUS_PENDING,
                    esp_timer_get_time() + ITHO_JOIN_TIMEOUT_US);
    esp_err_t err = send_command(s_join_command, sizeof(s_join_command), true);
    if (err != ESP_OK)
    {
        set_join_status(ITHO_REMOTE_JOIN_STATUS_UNCONFIRMED, 0);
    }
    return err;
}

esp_err_t itho_remote_send_leave(void)
{
    esp_err_t err = send_command(s_leave_command, sizeof(s_leave_command), false);
    if (err == ESP_OK)
    {
        set_join_status(ITHO_REMOTE_JOIN_STATUS_LEAVE_UNCONFIRMED, 0);
    }
    return err;
}

esp_err_t itho_remote_send_speed(uint8_t speed)
{
    switch (speed)
    {
    case FANSPEED_LOW:
        return send_command(s_speed_low_command, sizeof(s_speed_low_command), false);
    case FANSPEED_MEDIUM:
        return send_command(s_speed_medium_command, sizeof(s_speed_medium_command), false);
    case FANSPEED_HIGH:
        return send_command(s_speed_high_command, sizeof(s_speed_high_command), false);
    default:
        ESP_LOGE(TAG, "Unsupported Itho RF speed value: %u", speed);
        return ESP_ERR_INVALID_ARG;
    }
}
