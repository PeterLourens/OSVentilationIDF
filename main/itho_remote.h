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

typedef enum
{
    ITHO_RF_PROTOCOL_NEW,
    ITHO_RF_PROTOCOL_OLD,
} itho_rf_protocol_t;

typedef enum
{
    ITHO_REMOTE_JOIN_STATUS_UNKNOWN,
    ITHO_REMOTE_JOIN_STATUS_PENDING,
    ITHO_REMOTE_JOIN_STATUS_JOINED,
    ITHO_REMOTE_JOIN_STATUS_UNCONFIRMED,
    ITHO_REMOTE_JOIN_STATUS_OLD_PROTOCOL_SENT,
    ITHO_REMOTE_JOIN_STATUS_LEAVE_UNCONFIRMED,
} itho_remote_join_status_t;

esp_err_t itho_remote_init(void);
esp_err_t itho_remote_start_receive(void);
esp_err_t itho_remote_receive_packet(void);
esp_err_t itho_remote_check_receive(void);
itho_remote_join_status_t itho_remote_get_join_status(void);
itho_rf_protocol_t itho_remote_get_protocol(void);
esp_err_t itho_remote_set_protocol(itho_rf_protocol_t protocol);
esp_err_t itho_remote_send_join(void);
esp_err_t itho_remote_send_leave(void);
esp_err_t itho_remote_send_speed(uint8_t speed);

#endif
