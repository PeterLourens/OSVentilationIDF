/**
 * @file pushbutton.c
 * @brief Pushbutton GPIO and ISR support for the OSVentilation input module.
 */

#include "pushbutton.h"

#include <stddef.h>
#include <stdint.h>

#include "hardware_caps.h"

static const char *TAG = "pushbutton";

#define PUSHBUTTON_COUNT 2

static gpio_num_t s_button_pins[PUSHBUTTON_COUNT] = {-1, -1};
static bool s_isr_added[PUSHBUTTON_COUNT];
static volatile bool s_pushbutton_state[PUSHBUTTON_COUNT];

static gpio_num_t get_pushbutton_gpio(size_t index)
{
    const int configured_pin = index == 0 ? hw.switch1_pin : hw.switch2_pin;
    if (configured_pin >= 0 && GPIO_IS_VALID_GPIO((gpio_num_t)configured_pin))
    {
        return (gpio_num_t)configured_pin;
    }

    return index == 0 ? GPIO_NUM_6 : (gpio_num_t)-1;
}

static QueueHandle_t s_pushbutton_evt_queue = NULL;

static void IRAM_ATTR pushbutton_isr_handler(void *arg)
{
    const gpio_num_t pin = *(const gpio_num_t *)arg;
    const pushbutton_event_t event = {.pin = pin};
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    if (s_pushbutton_evt_queue)
    {
        xQueueSendFromISR(s_pushbutton_evt_queue, &event, &xHigherPriorityTaskWoken);
    }
    if (xHigherPriorityTaskWoken)
        portYIELD_FROM_ISR();
}

void pushbutton_init(void)
{
    if (s_pushbutton_evt_queue == NULL)
    {
        s_pushbutton_evt_queue = xQueueCreate(8, sizeof(pushbutton_event_t));
        if (s_pushbutton_evt_queue == NULL)
        {
            ESP_LOGW(TAG, "Failed to create pushbutton queue");
        }
    }

    esp_err_t r = gpio_install_isr_service(0);
    if (r != ESP_OK && r != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGW(TAG, "gpio_install_isr_service failed: %s", esp_err_to_name(r));
    }

    for (size_t i = 0; i < PUSHBUTTON_COUNT; i++)
    {
        gpio_num_t pin = get_pushbutton_gpio(i);
        s_button_pins[i] = pin;
        if (!GPIO_IS_VALID_GPIO(pin))
        {
            continue;
        }

        if (i > 0 && pin == s_button_pins[0])
        {
            ESP_LOGW(TAG, "Ignoring duplicate pushbutton GPIO %d", pin);
            continue;
        }

        gpio_config_t io_conf = {
            .pin_bit_mask = 1ULL << pin,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_ANYEDGE};
        r = gpio_config(&io_conf);
        if (r != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to configure pushbutton GPIO %d: %s",
                     pin, esp_err_to_name(r));
            continue;
        }

        s_pushbutton_state[i] = gpio_get_level(pin) == 0;
        if (!s_isr_added[i])
        {
            r = gpio_isr_handler_add(pin, pushbutton_isr_handler, &s_button_pins[i]);
            if (r != ESP_OK)
            {
                ESP_LOGE(TAG, "Failed to attach pushbutton ISR to GPIO %d: %s",
                         pin, esp_err_to_name(r));
                continue;
            }
            s_isr_added[i] = true;
        }

        ESP_LOGI(TAG, "Pushbutton %u initialized on GPIO %d (pressed=%d)",
                 (unsigned int)(i + 1), pin, s_pushbutton_state[i]);
    }
}

void pushbutton_deinit(void)
{
    for (size_t i = 0; i < PUSHBUTTON_COUNT; i++)
    {
        if (s_isr_added[i])
        {
            gpio_isr_handler_remove(s_button_pins[i]);
            s_isr_added[i] = false;
        }
    }

    if (s_pushbutton_evt_queue)
    {
        vQueueDelete(s_pushbutton_evt_queue);
        s_pushbutton_evt_queue = NULL;
    }

    ESP_LOGI(TAG, "pushbutton_deinit");
}

bool pushbutton_get_state(void)
{
    return s_pushbutton_state[0];
}

void pushbutton_update_state(gpio_num_t pin, bool pressed)
{
    for (size_t i = 0; i < PUSHBUTTON_COUNT; i++)
    {
        if (s_button_pins[i] == pin)
        {
            s_pushbutton_state[i] = pressed;
            return;
        }
    }
}

QueueHandle_t pushbutton_get_queue(void)
{
    return s_pushbutton_evt_queue;
}
