/*
 * Derived from IthoCC1101 by Klusjesman, supersjimmie, and arjenhiemstra.
 * Upstream source: https://github.com/arjenhiemstra/ithowifi/tree/a93b17c0a20596912656f6e354e5e3f259ab2f9e/software/NRG_itho_wifi/main/cc1101
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef ITHO_REMOTE_H
#define ITHO_REMOTE_H

#include <stdint.h>

#include "esp_err.h"

typedef enum
{
    ITHO_REMOTE_JOIN_STATUS_UNKNOWN,
    ITHO_REMOTE_JOIN_STATUS_PENDING,
    ITHO_REMOTE_JOIN_STATUS_JOINED,
    ITHO_REMOTE_JOIN_STATUS_UNCONFIRMED,
    ITHO_REMOTE_JOIN_STATUS_LEAVE_UNCONFIRMED,
} itho_remote_join_status_t;

esp_err_t itho_remote_init(void);
esp_err_t itho_remote_start_receive(void);
esp_err_t itho_remote_receive_packet(void);
esp_err_t itho_remote_check_receive(void);
itho_remote_join_status_t itho_remote_get_join_status(void);
esp_err_t itho_remote_send_join(void);
esp_err_t itho_remote_send_leave(void);
esp_err_t itho_remote_send_speed(uint8_t speed);

#endif
