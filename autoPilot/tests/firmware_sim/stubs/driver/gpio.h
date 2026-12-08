#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_STATE 0x103
typedef int gpio_num_t;
#define GPIO_INTR_ANYEDGE 3
inline esp_err_t gpio_install_isr_service(int) { return ESP_OK; }
inline esp_err_t gpio_set_intr_type(gpio_num_t, int) { return ESP_OK; }
inline esp_err_t gpio_isr_handler_add(gpio_num_t, void (*)(void*), void*) { return ESP_OK; }
inline esp_err_t gpio_isr_handler_remove(gpio_num_t) { return ESP_OK; }
inline esp_err_t gpio_set_level(gpio_num_t, unsigned) { return ESP_OK; }
