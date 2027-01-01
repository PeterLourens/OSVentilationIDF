#pragma once

#include "esp_err.h"

esp_err_t controller_mdns_start(void);
esp_err_t controller_mdns_set_hostname(const char *hostname);
