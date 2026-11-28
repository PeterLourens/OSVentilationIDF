/*
    This file is part of the OSVentilationIDF project.

    Copyright (C) 2023-2026 Peter Lourens
*/

/**
 * @file task_pushbutton.c
 * @brief Pushbutton task implementation and long-press handling.
 */

#include <esp_attr.h>
#include "task_pushbutton.h"
#include "hardware_caps.h"
#include "task_cc1101.h"

static const char *TAG = "task_pushbutton";

// Static task allocation (pattern matches existing code style) */
static StaticTask_t pushbutton_tcb;
EXT_RAM_BSS_ATTR static StackType_t pushbutton_stack[4096];
static const size_t pushbutton_stack_size = 4096; // words (adjust if needed)

/* Debounce and long-press thresholds */
#define DEBOUNCE_MS 50
#define POLL_MS 20
#define LONG_PRESS_MS 1000

typedef struct
{
    bool pressed;
    bool press_tick_valid;
    TickType_t press_tick;
} button_state_t;

static gpio_num_t get_pushbutton_gpio_local(size_t index)
{
    int configured_pin = index == 0 ? hw.switch1_pin : hw.switch2_pin;
    if (configured_pin >= 0 && GPIO_IS_VALID_GPIO((gpio_num_t)configured_pin))
    {
        return (gpio_num_t)configured_pin;
    }
    return index == 0 ? GPIO_NUM_6 : (gpio_num_t)-1;
}

// Toggle backlight safely via i2c_lcd API
static void toggle_backlight(void)
{
    bool cur = i2c_lcd_backlight_get();
    esp_err_t r = i2c_lcd_backlight_set(!cur);
    if (r == ESP_OK)
        LOGI(TAG, "Backlight toggled -> %d", !cur);
    else
        LOGW(TAG, "Backlight toggle failed: %s", esp_err_to_name(r));
}

static int button_index_for_gpio(gpio_num_t pin)
{
    for (size_t i = 0; i < 2; i++)
    {
        if (pin == get_pushbutton_gpio_local(i))
        {
            return (int)i;
        }
    }
    return -1;
}

static void handle_stable_button_state(gpio_num_t pin, button_state_t states[2])
{
    const int index = button_index_for_gpio(pin);
    if (index < 0)
    {
        return;
    }

    const bool pressed = gpio_get_level(pin) == 0;
    button_state_t *state = &states[index];
    if (pressed == state->pressed)
    {
        return;
    }
    state->pressed = pressed;
    pushbutton_update_state(pin, pressed);

    if (index == 1)
    {
        if (pressed)
        {
            esp_err_t err = cc1101_task_request_join();
            if (err == ESP_OK)
            {
                LOGI(TAG, "Button 2: queued Itho RF join request");
            }
            else
            {
                LOGW(TAG, "Button 2: could not queue Itho RF join request: %s",
                     esp_err_to_name(err));
            }
        }
        return;
    }

    if (pressed)
    {
        state->press_tick = xTaskGetTickCount();
        state->press_tick_valid = true;
        return;
    }

    if (state->press_tick_valid)
    {
        TickType_t now = xTaskGetTickCount();
        uint32_t duration_ms =
            (uint32_t)((now - state->press_tick) * portTICK_PERIOD_MS);
        state->press_tick_valid = false;

        if (duration_ms < LONG_PRESS_MS)
        {
            toggle_backlight();
        }
        else
        {
            LOGI(TAG, "Button long press %lums (no action)",
                 (unsigned long)duration_ms);
        }
    }
}

// Task code: uses ISR queue when available, falls back to polling for robustness
void task_pushbutton_code(void *pvParameters)
{
    (void)pvParameters;
    pushbutton_init();

    QueueHandle_t q = pushbutton_get_queue();
    button_state_t states[2] = {0};
    for (size_t i = 0; i < 2; i++)
    {
        gpio_num_t pin = get_pushbutton_gpio_local(i);
        if (GPIO_IS_VALID_GPIO(pin))
        {
            states[i].pressed = gpio_get_level(pin) == 0;
            pushbutton_update_state(pin, states[i].pressed);
        }
    }

    for (;;)
    {
        if (q)
        {
            pushbutton_event_t event;
            if (xQueueReceive(q, &event, pdMS_TO_TICKS(POLL_MS)) == pdTRUE)
            {
                vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
                handle_stable_button_state(event.pin, states);
            }
        }
        else
        {
            vTaskDelay(pdMS_TO_TICKS(POLL_MS));
            for (size_t i = 0; i < 2; i++)
            {
                gpio_num_t pin = get_pushbutton_gpio_local(i);
                if (GPIO_IS_VALID_GPIO(pin) &&
                    (gpio_get_level(pin) == 0) != states[i].pressed)
                {
                    vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
                    handle_stable_button_state(pin, states);
                }
            }
        }
    }
}

// Start/stop helpers
void start_task_pushbutton(void)
{
    if (task_pushbutton != NULL)
    {
        LOGW(TAG, "pushbutton task already running");
        return;
    }

    task_pushbutton = xTaskCreateStatic(task_pushbutton_code, "pushbtn", pushbutton_stack_size, NULL, 9, pushbutton_stack, &pushbutton_tcb);
    if (!task_pushbutton)
        LOGE(TAG, "Failed to create pushbutton task");
    else
        LOGI(TAG, "Pushbutton task started");
}

void stop_task_pushbutton(void)
{
    if (task_pushbutton == NULL)
    {
        LOGI(TAG, "Pushbutton task not running");
        return;
    }

    pushbutton_deinit();
    vTaskDelete(task_pushbutton);
    task_pushbutton = NULL;
    LOGI(TAG, "Pushbutton task stopped");
}
