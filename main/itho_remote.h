/**
 * @file itho_remote.h
 * @brief Public interface and CC1101 constants for Itho RF support.
 */
/*
 * Derived from IthoCC1101 by Klusjesman, supersjimmie, and arjenhiemstra.
 * Upstream source: https://github.com/arjenhiemstra/ithowifi/tree/a93b17c0a20596912656f6e354e5e3f259ab2f9e/software/NRG_itho_wifi/main/cc1101
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef ITHO_REMOTE_H
#define ITHO_REMOTE_H

#include <stdint.h>

#include "esp_err.h"
#include "logging.h"

/** @name Itho RF frame and timing limits
 *  Capacities, retry limits, and timeouts used by the RF driver.
 *  @{ */
#define ITHO_FRAME_CAPACITY 240
#define ITHO_DECODED_CAPACITY 96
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
/** @} */

/** @name CC1101 register addresses and control values
 *  Definitions used to configure and operate the CC1101 transceiver.
 *  @{ */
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
/** @} */

/** Selects which Itho over-the-air command format is used for transmission. */
typedef enum
{
    /** RAMSES-II style Itho frames. */
    ITHO_RF_PROTOCOL_NEW,
    /** Legacy one-way Itho RF frame format. */
    ITHO_RF_PROTOCOL_OLD,
} itho_rf_protocol_t;

/** Current outcome of the virtual remote's join/leave operation. */
typedef enum
{
    /** No join or leave result is currently available. */
    ITHO_REMOTE_JOIN_STATUS_UNKNOWN,
    /** A new-protocol join was sent; waiting for the fan's confirmation. */
    ITHO_REMOTE_JOIN_STATUS_PENDING,
    /** The fan confirmed the virtual remote join. */
    ITHO_REMOTE_JOIN_STATUS_JOINED,
    /** No join confirmation arrived before the timeout. */
    ITHO_REMOTE_JOIN_STATUS_UNCONFIRMED,
    /** A legacy-protocol join was sent; that protocol has no confirmation. */
    ITHO_REMOTE_JOIN_STATUS_OLD_PROTOCOL_SENT,
    /** A leave command was sent; leave is not confirmed over RF. */
    ITHO_REMOTE_JOIN_STATUS_LEAVE_UNCONFIRMED,
} itho_remote_join_status_t;

/**
 * @brief Initialize the virtual remote identity and load the saved RF protocol.
 * @return ESP_OK on success, or an ESP-IDF error code.
 */
esp_err_t itho_remote_init(void);

/** @brief Configure the CC1101 for Itho RF reception and start listening. */
esp_err_t itho_remote_start_receive(void);

/**
 * @brief Read one completed RF capture, decode it, and log any valid Itho message.
 * @return ESP_OK when handled (including a discarded oversized capture), or an error.
 */
esp_err_t itho_remote_receive_packet(void);

/**
 * @brief Poll the CC1101 and receive a packet when one is ready.
 * @return ESP_OK if no packet is ready or it was handled, otherwise an error.
 */
esp_err_t itho_remote_check_receive(void);

/**
 * @brief Get the current virtual remote join status.
 * @return The current join/leave status; a pending new-protocol join may
 *         transition to unconfirmed after the configured timeout.
 */
itho_remote_join_status_t itho_remote_get_join_status(void);

/** @brief Get the currently selected RF protocol. */
itho_rf_protocol_t itho_remote_get_protocol(void);

/**
 * @brief Select and persist the RF protocol used for subsequent transmissions.
 * @param protocol Protocol to select.
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG for an unsupported value,
 *         or an NVS error if persistence fails.
 */
esp_err_t itho_remote_set_protocol(itho_rf_protocol_t protocol);

/**
 * @brief Send the virtual remote join/bind message.
 * @return ESP_OK when the message was transmitted, or an ESP-IDF error code.
 */
esp_err_t itho_remote_send_join(void);

/**
 * @brief Send the virtual remote leave/unbind message.
 * @return ESP_OK when the message was transmitted, or an ESP-IDF error code.
 */
esp_err_t itho_remote_send_leave(void);

/**
 * @brief Set ventilation speed using the selected Itho RF protocol.
 * @param speed Speed selector: 1 (low), 2 (medium), or 3 (high).
 * @return ESP_OK when transmitted, ESP_ERR_INVALID_ARG for an unsupported speed,
 *         or another ESP-IDF error code.
 */
esp_err_t itho_remote_send_speed(uint8_t speed);

#endif
