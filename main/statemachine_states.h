/*
    This file is part of the OSVentilationIDF project.

    Copyright (C) 2023-2026 Peter Lourens
*/

/**
 * @file statemachine_states.h
 * @brief State and fan speed enum definitions used by the OSVentilation state machine.
 */

#pragma once

// Unified state definitions
typedef enum
{
    STATE_NR_ERROR = 0,
    STATE_NR_INIT = 1,
    STATE_NR_DAY = 2,
    STATE_NR_NIGHT = 3,
    STATE_NR_HIGHCO2DAY = 4,
    STATE_NR_HIGHCO2NIGHT = 5,
    STATE_NR_HIGHRHDAY = 6,
    STATE_NR_HIGHRHNIGHT = 7,
    STATE_NR_COOKING = 8,
    STATE_NR_CYCLINGDAY = 9,
    STATE_NR_CYCLINGNIGHT = 10,
    STATE_NR_MANUAL_HIGH_SPEED = 11,
    STATE_NR_MANUAL_LOW_SPEED = 12,
    STATE_NR_STOPPED = 13,
    STATE_NR_TEMP = 14,
    STATE_NR_MAX = 15
} state_nr_t;

// Fan speed levels
typedef enum
{
    FAN_SPEED_ERROR = 0,
    FAN_SPEED_LOW,
    FAN_SPEED_MEDIUM,
    FAN_SPEED_HIGH
} fan_speed_t;

// Optional: forward declaration for translator
const char *state_nr_to_str(state_nr_t state);
const char *fan_speed_to_str(fan_speed_t f);
