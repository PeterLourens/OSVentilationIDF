/**
 * @file pushbutton.h
 * @brief Public pushbutton GPIO and event queue interface for the OSVentilation firmware.
 */
#ifndef PUSHBUTTON_H
#define PUSHBUTTON_H

#include <stdbool.h>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include "logging.h"

typedef struct
{
    gpio_num_t pin;
} pushbutton_event_t;

/**
 * @brief Initialize pushbutton module and attach the ISR.
 */
void pushbutton_init(void);

/**
 * @brief Deinitialize the pushbutton module and release resources.
 */
void pushbutton_deinit(void);

/**
 * @brief Return the last debounced pushbutton state.
 *
 * @return true if the button is currently pressed, false otherwise.
 */
bool pushbutton_get_state(void);

/**
 * @brief Update the debounced state for a configured pushbutton.
 */
void pushbutton_update_state(gpio_num_t pin, bool pressed);

/**
 * @brief Return the event queue handle used by the pushbutton ISR.
 *
 * @return QueueHandle_t handle, or NULL if unavailable.
 */
QueueHandle_t pushbutton_get_queue(void);

#endif
