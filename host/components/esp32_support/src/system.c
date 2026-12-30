#include "esp_cache.h"
#include "esp_err.h"
#include "esp_system.h"
#include "hal/cache_hal.h"

/* There is one core. The header hides these declarations in a unicore build. */
typedef void (*esp_ipc_func_t)(void *arg);

esp_err_t esp_ipc_call(uint32_t cpu, esp_ipc_func_t func, void *arg)
{
    func(arg);
    return ESP_OK;
}

esp_err_t esp_ipc_call_blocking(uint32_t cpu, esp_ipc_func_t func, void *arg)
{
    func(arg);
    return ESP_OK;
}

/* The ESP32's internal memory is not cached. */
esp_err_t esp_cache_msync(void *addr, size_t size, int flags)
{
    return ESP_OK;
}

uint32_t cache_hal_get_cache_line_size(uint32_t level, cache_type_t type)
{
    return 0;
}
