/*
    This file is part of the OSVentilationIDF project.

    Copyright (C) 2023-2026 Peter Lourens
*/

/**
 * @file task_cc1101.c
 * @brief FreeRTOS task implementation for CC1101 hardware bring-up.
 */

#include <esp_attr.h>

#include "cc1101.h"
#include "driver/gpio.h"
#include "esp_intr_alloc.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "hardware_caps.h"
#include "itho_remote.h"
#include "logging.h"
#include "task_cc1101.h"

#define CC1101_NOTIFY_RECEIVE (1UL << 0)
#define CC1101_NOTIFY_REQUEST (1UL << 1)

static const char *TAG = "task_cc1101";
static StaticTask_t cc1101_tcb;
EXT_RAM_BSS_ATTR static StackType_t cc1101_stack[4096];
static const size_t cc1101_stack_size = 4096;
static QueueHandle_t s_request_queue;
static TaskHandle_t s_task;

typedef enum
{
    CC1101_REQUEST_JOIN,
    CC1101_REQUEST_LEAVE,
    CC1101_REQUEST_SPEED,
} cc1101_request_type_t;

typedef struct
{
    cc1101_request_type_t type;
    uint8_t speed;
} cc1101_request_t;

static bool s_rx_isr_added;

static void IRAM_ATTR cc1101_rx_isr(void *arg)
{
    (void)arg;
    BaseType_t higher_priority_task_woken = pdFALSE;
    if (s_task != NULL)
    {
        xTaskNotifyFromISR(s_task, CC1101_NOTIFY_RECEIVE, eSetBits,
                           &higher_priority_task_woken);
    }
    if (higher_priority_task_woken)
    {
        portYIELD_FROM_ISR();
    }
}

static esp_err_t configure_rx_interrupt(void)
{
    const int pin = hw.cc1101_int_gpio;
    if (pin < 0 || !GPIO_IS_VALID_GPIO((gpio_num_t)pin))
    {
        LOGE(TAG, "CC1101 receive GDO/INT GPIO is not configured");
        return ESP_ERR_INVALID_ARG;
    }
    if (s_rx_isr_added)
    {
        return ESP_OK;
    }

    gpio_config_t config = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&config);
    if (err != ESP_OK)
    {
        LOGE(TAG, "Failed to configure CC1101 GDO/INT GPIO %d: %s",
             pin, esp_err_to_name(err));
        return err;
    }

    err = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
        LOGE(TAG, "Failed to install GPIO ISR service for CC1101: %s",
             esp_err_to_name(err));
        return err;
    }

    err = gpio_isr_handler_add((gpio_num_t)pin, cc1101_rx_isr, NULL);
    if (err != ESP_OK)
    {
        LOGE(TAG, "Failed to attach CC1101 receive interrupt on GPIO %d: %s",
             pin, esp_err_to_name(err));
        return err;
    }

    s_rx_isr_added = true;
    return ESP_OK;
}

static esp_err_t set_rx_interrupt(bool enabled)
{
    const gpio_num_t pin = (gpio_num_t)hw.cc1101_int_gpio;
    esp_err_t err = gpio_set_intr_type(pin, enabled ? GPIO_INTR_POSEDGE : GPIO_INTR_DISABLE);
    if (err != ESP_OK)
    {
        return err;
    }

    if (enabled && gpio_get_level(pin) != 0)
    {
        if (s_task == NULL)
        {
            return ESP_ERR_INVALID_STATE;
        }
        if (xTaskNotify(s_task, CC1101_NOTIFY_RECEIVE, eSetBits) != pdPASS)
        {
            LOGE(TAG, "Failed to notify CC1101 task about pending receive data");
            return ESP_ERR_INVALID_STATE;
        }
    }
    return ESP_OK;
}

void start_task_cc1101(void)
{
    if (!hw.has_cc1101)
    {
        LOGI(TAG, "CC1101 task not started; hardware revision %d has no CC1101", hw_version);
        return;
    }

    if (s_task != NULL)
    {
        LOGW(TAG, "CC1101 task already running");
        return;
    }

    s_request_queue = xQueueCreate(8, sizeof(cc1101_request_t));
    if (s_request_queue == NULL)
    {
        LOGE(TAG, "Failed to create CC1101 request queue");
        return;
    }

    s_task = xTaskCreateStatic(
        task_cc1101_code,
        "cc1101",
        cc1101_stack_size,
        NULL,
        5,
        cc1101_stack,
        &cc1101_tcb);

    if (s_task == NULL)
    {
        LOGE(TAG, "CC1101 task creation failed");
        vQueueDelete(s_request_queue);
        s_request_queue = NULL;
        return;
    }

    LOGI(TAG, "CC1101 RF task started");
}

static esp_err_t enqueue_request(const cc1101_request_t *request)
{
    if (s_request_queue == NULL || s_task == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (xQueueSend(s_request_queue, request, 0) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    if (xTaskNotify(s_task, CC1101_NOTIFY_REQUEST, eSetBits) != pdPASS)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

esp_err_t cc1101_task_request_join(void)
{
    const cc1101_request_t request = {
        .type = CC1101_REQUEST_JOIN,
        .speed = 0,
    };
    return enqueue_request(&request);
}

esp_err_t cc1101_task_request_leave(void)
{
    const cc1101_request_t request = {
        .type = CC1101_REQUEST_LEAVE,
        .speed = 0,
    };
    return enqueue_request(&request);
}

esp_err_t cc1101_task_request_speed(uint8_t speed)
{
    if (speed < 1 || speed > 3)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const cc1101_request_t request = {
        .type = CC1101_REQUEST_SPEED,
        .speed = speed,
    };
    return enqueue_request(&request);
}

void task_cc1101_code(void *pvParameters)
{
    (void)pvParameters;
    s_task = xTaskGetCurrentTaskHandle();

    esp_err_t err;
    for (;;)
    {
        err = cc1101_init();
        if (err == ESP_OK)
        {
            err = itho_remote_init();
        }
        if (err == ESP_OK)
        {
            err = configure_rx_interrupt();
        }
        if (err == ESP_OK)
        {
            err = itho_remote_start_receive();
        }
        if (err == ESP_OK)
        {
            err = set_rx_interrupt(true);
        }
        if (err == ESP_OK)
        {
            break;
        }

        LOGW(TAG, "CC1101 RF initialization/listen failed: %s; retrying in 5 seconds",
             esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(5000));
    }

    LOGI(TAG, "CC1101 ready for Itho virtual-remote commands");

    for (;;)
    {
        uint32_t notifications = 0;
        BaseType_t notified = xTaskNotifyWait(0, UINT32_MAX, &notifications,
                                              pdMS_TO_TICKS(1000));
        if (notified != pdTRUE)
        {
            err = itho_remote_check_receive();
            if (err != ESP_OK)
            {
                LOGW(TAG, "CC1101 receive health check failed: %s", esp_err_to_name(err));
            }
        }

        if ((notifications & CC1101_NOTIFY_RECEIVE) != 0)
        {
            err = itho_remote_receive_packet();
            if (err != ESP_OK)
            {
                LOGW(TAG, "Failed to read/decode received CC1101 packet: %s",
                     esp_err_to_name(err));
                esp_err_t restart_err = itho_remote_start_receive();
                if (restart_err != ESP_OK)
                {
                    LOGE(TAG, "Failed to restart CC1101 receiver: %s",
                         esp_err_to_name(restart_err));
                }
            }
        }

        cc1101_request_t request;
        while (xQueueReceive(s_request_queue, &request, 0) == pdTRUE)
        {
            esp_err_t command_err = set_rx_interrupt(false);
            if (command_err == ESP_OK)
            {
                if (request.type == CC1101_REQUEST_JOIN)
                {
                    LOGI(TAG, "Sending Itho virtual-remote join request");
                    command_err = itho_remote_send_join();
                }
                else if (request.type == CC1101_REQUEST_LEAVE)
                {
                    LOGI(TAG, "Sending Itho virtual-remote leave request");
                    command_err = itho_remote_send_leave();
                }
                else
                {
                    LOGI(TAG, "Sending Itho virtual-remote speed command %u", request.speed);
                    command_err = itho_remote_send_speed(request.speed);
                }
            }

            esp_err_t receive_err = itho_remote_start_receive();
            if (receive_err == ESP_OK)
            {
                receive_err = set_rx_interrupt(true);
            }
            if (command_err != ESP_OK)
            {
                LOGW(TAG, "Itho RF command failed: %s", esp_err_to_name(command_err));
            }
            else
            {
                LOGI(TAG, "Itho RF command sent");
            }
            if (receive_err != ESP_OK)
            {
                LOGE(TAG, "Failed to resume CC1101 listening after send: %s",
                     esp_err_to_name(receive_err));
            }
        }
    }
}
