/*
    This file is part of the OSVentilationIDF project.

    Copyright (C) 2023-2026 Peter Lourens
*/

/**
 * @file task_cc1101.h
 * @brief FreeRTOS task interface for CC1101 hardware bring-up.
 */

#ifndef TASK_CC1101_H
#define TASK_CC1101_H

#include <stdint.h>

#include "esp_err.h"

#define CC1101_NOTIFY_RECEIVE (1UL << 0)
#define CC1101_NOTIFY_REQUEST (1UL << 1)

void start_task_cc1101(void);
void task_cc1101_code(void *pvParameters);
esp_err_t cc1101_task_request_join(void);
esp_err_t cc1101_task_request_leave(void);
esp_err_t cc1101_task_request_speed(uint8_t speed);

#endif
