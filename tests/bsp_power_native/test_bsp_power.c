#include "bsp_power.h"

#include "sdkconfig.h"

#ifdef CONFIG_TOY_BSP_STANDBY_DFS

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "esp_pm.h"

static struct esp_pm_lock { bool allocated, held; } lock;
static char calls[8];
static size_t call_count;
static char fail_on;
static unsigned warnings;

static esp_err_t note(char call)
{
    assert(call_count + 1 < sizeof(calls));
    calls[call_count++] = call;
    return call == fail_on ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_pm_lock_create(esp_pm_lock_type_t type, int arg, const char *name, esp_pm_lock_handle_t *handle)
{
    assert(type == ESP_PM_CPU_FREQ_MAX && arg == 0 && strcmp(name, "toy_active") == 0 && !lock.allocated);
    const esp_err_t result = note('C');
    if (result == ESP_OK) {
        lock.allocated = true;
        *handle = &lock;
    }
    return result;
}

esp_err_t esp_pm_lock_acquire(esp_pm_lock_handle_t handle)
{
    assert(handle == &lock && lock.allocated && !lock.held);
    const esp_err_t result = note('A');
    lock.held = result == ESP_OK;
    return result;
}

esp_err_t esp_pm_lock_release(esp_pm_lock_handle_t handle)
{
    assert(handle == &lock && lock.allocated && lock.held);
    const esp_err_t result = note('R');
    lock.held = result != ESP_OK;
    return result;
}

esp_err_t esp_pm_lock_delete(esp_pm_lock_handle_t handle)
{
    assert(handle == &lock && lock.allocated && !lock.held);
    lock.allocated = false;
    return note('D');
}

esp_err_t esp_pm_configure(const void *value)
{
    const esp_pm_config_t *config = value;
    assert(lock.held && config->min_freq_mhz == 80 && config->max_freq_mhz == 160 && !config->light_sleep_enable);
    return note('F');
}

void test_power_warning(const char *tag, const char *format, ...)
{
    assert(tag && format);
    ++warnings;
}

const char *esp_err_to_name(esp_err_t error)
{
    assert(error == ESP_FAIL);
    return "ESP_FAIL";
}

static void expect_calls(const char *expected)
{
    assert(strcmp(calls, expected) == 0);
    memset(calls, 0, sizeof(calls));
    call_count = 0;
}

int main(void)
{
    const struct { char fail; const char *expected; } startup_failures[] = {
        {'C', "C"}, {'A', "CAD"}, {'F', "CAFRD"},
    };
    for (size_t i = 0; i < sizeof(startup_failures) / sizeof(startup_failures[0]); ++i) {
        fail_on = startup_failures[i].fail;
        bsp_power_init();
        bsp_power_set_standby(true);
        bsp_power_set_standby(false);
        assert(!lock.allocated && warnings == i + 1);
        expect_calls(startup_failures[i].expected);
    }

    fail_on = '\0';
    bsp_power_init();
    bsp_power_init();
    bsp_power_set_standby(false);
    assert(lock.held);
    expect_calls("CAF");

    fail_on = 'R';
    bsp_power_set_standby(true);
    bsp_power_set_standby(false);
    assert(lock.held && warnings == 4);
    expect_calls("R");
    fail_on = '\0';
    bsp_power_set_standby(true);
    bsp_power_set_standby(true);
    assert(!lock.held);
    expect_calls("R");

    fail_on = 'A';
    bsp_power_set_standby(false);
    bsp_power_set_standby(true);
    assert(!lock.held && warnings == 5);
    expect_calls("A");
    fail_on = '\0';
    bsp_power_set_standby(false);
    bsp_power_set_standby(false);
    assert(lock.held);
    expect_calls("A");

    puts("BSP standby DFS passed: active lock order, 80/160 MHz and no Light-sleep, balanced transitions and errors");
    return 0;
}

#else

int main(void)
{
    bsp_power_init();
    bsp_power_set_standby(true);
    bsp_power_set_standby(false);
    return 0;
}

#endif
