#include "controller_mdns.h"

#include <stdbool.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "globals.h"
#include "esp_log.h"
#include "mdns.h"

static const char *TAG = "controller_mdns";
static bool s_mdns_started;

esp_err_t controller_mdns_start(void)
{
    char hostname[MEDIUM_CONFIG_ITEM] = {0};
    if (network_config_mutex == NULL ||
        xSemaphoreTake(network_config_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    strncpy(hostname, wifi_config.hostname, sizeof(hostname) - 1);
    xSemaphoreGive(network_config_mutex);

    if (hostname[0] == '\0')
        return ESP_ERR_INVALID_ARG;

    esp_err_t err = mdns_init();
    if (err != ESP_OK)
        return err;

    s_mdns_started = true;

    err = mdns_hostname_set(hostname);
    if (err == ESP_OK)
        err = mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);

    if (err != ESP_OK)
    {
        mdns_free();
        s_mdns_started = false;
    }
    else
    {
        ESP_LOGI(TAG, "Advertising HTTP service at %s.local", hostname);
    }

    return err;
}

esp_err_t controller_mdns_set_hostname(const char *hostname)
{
    if (!s_mdns_started)
        return ESP_ERR_INVALID_STATE;
    if (hostname == NULL || hostname[0] == '\0')
        return ESP_ERR_INVALID_ARG;

    return mdns_hostname_set(hostname);
}
