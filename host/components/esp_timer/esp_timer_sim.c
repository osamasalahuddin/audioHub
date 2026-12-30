/* Only the clock. The callback timers are not implemented: using them is a link error. */
#include <time.h>
#include "esp_timer.h"

static struct timespec s_boot;

__attribute__((constructor)) static void boot(void)
{
    clock_gettime(CLOCK_MONOTONIC, &s_boot);
}

int64_t esp_timer_get_time(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - s_boot.tv_sec) * 1000000ll + (t.tv_nsec - s_boot.tv_nsec) / 1000;
}
