#include <assert.h>
#include <stdlib.h>

#define CONFIG_TOY_BSP_POCKET_SHAN_V12 1
#define CONFIG_TOY_BSP_DISABLE_AIRFLOW_DO 1
#define CONFIG_TOY_BSP_MIC_AIRFLOW 1
#define CONFIG_TOY_BSP_LED_GPIO 10
#define CONFIG_TOY_BSP_LED_COUNT 5
#define CONFIG_TOY_BSP_LED_LAYOUT_UNIFORM 1
#define CONFIG_TOY_BSP_VIBRATION_GPIO -1
#define CONFIG_TOY_BSP_FSR_GPIO -1
#define CONFIG_TOY_BSP_BATTERY_GPIO -1
#define CONFIG_TOY_BSP_SDP31_SDA -1
#define CONFIG_TOY_BSP_SDP31_SCL -1
#define CONFIG_TOY_BSP_SDP31_ADDRESS 0x21
#define CONFIG_TOY_BSP_FSR_RELEASED_RAW 0
#define CONFIG_TOY_BSP_FSR_PRESSED_RAW 4095
#define CONFIG_TOY_BSP_BATTERY_DIVIDER_NUM 2
#define CONFIG_TOY_BSP_BATTERY_DIVIDER_DEN 1
#define CONFIG_TOY_BSP_BATTERY_EMPTY_MV 3300
#define CONFIG_TOY_BSP_BATTERY_FULL_MV 4200

#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"

// The production board has no switched button supply or ADC channels.
typedef void *esp_timer_handle_t;
typedef struct { int unit_id, ulp_mode; } adc_oneshot_unit_init_cfg_t;
typedef int gpio_num_t;
enum { GPIO_MODE_DISABLE = 0, GPIO_INTR_LOW_LEVEL = 4, GPIO_PULLDOWN_ONLY = 1 };
esp_err_t gpio_sleep_set_direction(gpio_num_t pin, int mode);
esp_err_t gpio_sleep_set_pull_mode(gpio_num_t pin, int pull);
esp_err_t gpio_sleep_sel_en(gpio_num_t pin);
esp_err_t gpio_wakeup_enable(gpio_num_t pin, int trigger);
esp_err_t gpio_wakeup_disable(gpio_num_t pin);
enum { ADC_ULP_MODE_DISABLE, GPIO_DRIVE_CAP_DEFAULT, GPIO_MODE_OUTPUT };
esp_err_t adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *cfg, adc_oneshot_unit_handle_t *adc) { abort(); }
esp_err_t adc_oneshot_del_unit(adc_oneshot_unit_handle_t adc) { abort(); }
esp_err_t gpio_set_level(int pin, int level) { abort(); }
esp_err_t gpio_set_drive_capability(int pin, int strength) { abort(); }
esp_err_t gpio_set_direction(int pin, int mode) { abort(); }

#include "bsp_real.c"

static bool held, nvs_started, button_init, mic_init, metrics_enabled;
static bool lights_init, frame_sent, bus_init, motor_init, motor_on;
static bool mic_stopped, leds_black, usb_host, wake_pin, wake_source, plug_while_arming;
static bool press_during_entry = true;
static uint64_t sleep_pins;
static unsigned led_writes, sleep_calls;
static esp_err_t light_result, arm_result, sleep_result, cleanup_result;
static int nose_level = 1;
static esp_err_t hold_result = ESP_FAIL;

esp_err_t toy_drv2605l_hold_disabled(int pin)
{
    assert(pin == 38 && !held && !nvs_started);
    held = hold_result == ESP_OK;
    return hold_result;
}

esp_err_t nvs_flash_init(void)
{
    assert(held && !nvs_started);
    nvs_started = true;
    return ESP_OK;
}

esp_err_t gpio_config(const gpio_config_t *cfg)
{
    assert(!wake_pin && !wake_source && cfg->pin_bit_mask == (UINT64_C(1) << 41));
    assert(cfg->mode == GPIO_MODE_INPUT && cfg->pull_up_en && !cfg->pull_down_en);
    assert(cfg->intr_type == GPIO_INTR_DISABLE);
    button_init = true;
    return ESP_OK;
}

int gpio_get_level(int pin) { assert(pin == 41); return nose_level; }

bool usb_serial_jtag_is_connected(void) { return usb_host; }
esp_err_t gpio_sleep_set_direction(int pin, int mode)
{
    assert((pin == 2 || pin == 10 || pin == 38) && mode == GPIO_MODE_DISABLE);
    return ESP_OK;
}
esp_err_t gpio_sleep_set_pull_mode(int pin, int pull)
{
    assert((pin == 2 || pin == 10 || pin == 38) && pull == GPIO_PULLDOWN_ONLY);
    return ESP_OK;
}
esp_err_t gpio_sleep_sel_en(int pin)
{
    sleep_pins |= UINT64_C(1) << pin;
    return ESP_OK;
}
esp_err_t gpio_wakeup_enable(int pin, int trigger)
{
    assert(!wake_pin && pin == 41 && trigger == GPIO_INTR_LOW_LEVEL);
    wake_pin = true;
    return ESP_OK;
}
esp_err_t gpio_wakeup_disable(int pin)
{
    assert(wake_pin && pin == 41 && !wake_source);
    wake_pin = false;
    return ESP_OK;
}
esp_err_t esp_sleep_enable_gpio_wakeup(void)
{
    assert(wake_pin && !wake_source);
    if (plug_while_arming) usb_host = true;
    wake_source = arm_result == ESP_OK;
    return arm_result;
}
esp_err_t esp_sleep_disable_wakeup_source(int source)
{
    assert(source == ESP_SLEEP_WAKEUP_GPIO && wake_source);
    wake_source = false;
    return cleanup_result;
}
esp_err_t esp_light_sleep_start(void)
{
    assert(mic_stopped && leds_black && !motor_on && !usb_host);
    assert(wake_pin && wake_source && nose_level == 1);
    assert(sleep_pins == ((UINT64_C(1) << 38) | (1u << 10) | (1u << 2)));
    ++sleep_calls;
    if (press_during_entry) nose_level = 0;
    return sleep_result;
}

esp_err_t toy_i2s_mic_init_pdm(int data, int clk, uint32_t rate)
{
    assert(!mic_init && data == 1 && clk == 2 && rate == 48000);
    mic_init = true;
    return ESP_OK;
}

void toy_i2s_mic_enable_airflow_metrics(void) { assert(mic_init); metrics_enabled = true; }

esp_err_t toy_ws2812_init(toy_ws2812_t *strip, int gpio, unsigned count)
{
    assert(!lights_init && gpio == 10 && count == 5);
    strip->count = count;
    lights_init = true;
    return ESP_OK;
}

esp_err_t toy_ws2812_set_pixels(toy_ws2812_t *strip, const toy_ws2812_pixel_t *pixels, size_t count)
{
    assert(lights_init && strip->count == 5 && count == 5);
    const bool black = pixels[0].red == 0;
    for (size_t i = 0; i < count; ++i) {
        if (black) {
            assert(!pixels[i].red && !pixels[i].green && !pixels[i].blue);
        } else {
            assert(pixels[i].red == 42 && pixels[i].green == 80 && pixels[i].blue == 10);
        }
    }
    ++led_writes;
    if (light_result != ESP_OK) return light_result;
    leds_black = black;
    frame_sent = true;
    return ESP_OK;
}

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *cfg, i2c_master_bus_handle_t *bus)
{
    assert(CONFIG_TOY_BSP_V12_ERM_MV && held && !bus_init);
    assert(cfg->sda_io_num == 17 && cfg->scl_io_num == 18);
    *bus = &bus_init;
    bus_init = true;
    return ESP_OK;
}

esp_err_t toy_drv2605l_set(toy_drv2605l_t *motor, bool on)
{
    assert(motor_init);
    motor_on = on;
    return ESP_OK;
}

esp_err_t toy_drv2605l_init(toy_drv2605l_t *motor, i2c_master_bus_handle_t bus, int enable, uint16_t mv)
{
    assert(!motor_init && bus_init && bus == &bus_init && enable == 38 && mv == 3000);
    motor_init = true;
    return ESP_OK;
}

esp_err_t toy_fsr_init(toy_fsr_t *f, adc_oneshot_unit_handle_t a, int g, unsigned r, unsigned p) { abort(); }
esp_err_t toy_battery_init(toy_battery_t *b, adc_oneshot_unit_handle_t a, int g, unsigned n, unsigned d,
                           uint16_t low, uint16_t high) { abort(); }
esp_err_t toy_battery_read(const toy_battery_t *b, uint16_t *mv, uint8_t *amount) { abort(); }
esp_err_t bsp_sdp31_init(int sda, int scl, uint8_t address, bool invert) { abort(); }
uint8_t bsp_fsr_sample(bsp_fsr_state_t *s, toy_fsr_t *f, bsp_peripherals_t *p, uint32_t now) { return 0; }
bool bsp_sdp31_read(int16_t *pa, uint32_t *ms) { return false; }
toy_i2s_mic_airflow_metrics_t toy_i2s_mic_airflow_metrics(void) { return (toy_i2s_mic_airflow_metrics_t){0}; }
toy_i2s_mic_stats_t toy_i2s_mic_stats(void) { return (toy_i2s_mic_stats_t){0}; }
int64_t esp_timer_get_time(void) { return 0; }
void vTaskDelay(TickType_t ticks) { assert(held); }
void bsp_power_init(void) {}
void bsp_power_set_standby(bool standby) {}
void bsp_sdp31_set_standby(bool standby) {}
void toy_i2s_mic_set_standby(bool standby) { mic_stopped = standby; }
bool toy_i2s_mic_in_standby(void) { return mic_stopped; }
esp_err_t toy_i2s_mic_record_begin(size_t count) { abort(); }
size_t toy_i2s_mic_record_read(uint8_t *pcm, size_t cap, uint32_t ms) { abort(); }
esp_err_t toy_i2s_mic_record_end(void) { abort(); }
esp_err_t i2c_del_master_bus(i2c_master_bus_handle_t bus) { abort(); }

static void verify_wake_press_consumed(uint32_t now)
{
    assert(!wake_pin && !wake_source && !nose_level);
    const unsigned before = bsp_read_diagnostics().button_presses;
    bsp_set_standby(false);
    for (unsigned elapsed = 0; elapsed <= 1500; elapsed += 20) {
        const bsp_inputs_t sample = bsp_read_inputs(now + elapsed);
        assert(!sample.nose_down && !sample.nose_pressed);
    }
    assert(bsp_read_diagnostics().button_presses == before);
    nose_level = 1;
    assert(!bsp_read_inputs(now + 1520).nose_pressed);
    nose_level = 0; // bounce during release
    assert(!bsp_read_inputs(now + 1530).nose_pressed);
    assert(!bsp_read_inputs(now + 1550).nose_down);
    nose_level = 1;
    assert(!bsp_read_inputs(now + 1560).nose_pressed);
    assert(!bsp_read_inputs(now + 1580).nose_pressed);
    nose_level = 0;
    assert(!bsp_read_inputs(now + 1590).nose_pressed);
    assert(bsp_read_inputs(now + 1610).nose_pressed);
    assert(bsp_read_diagnostics().button_presses == before + 1);
    nose_level = 1;
    bsp_read_inputs(now + 1620);
    assert(!bsp_read_inputs(now + 1640).nose_down);
}

static void check_sleep(void)
{
    const bsp_outputs_t lit = {.red = 84, .green = 160, .blue = 20, .brightness = 50, .motor = true};
    // Existing low level is an immediate wake. Releasing it must not start a guide.
    assert(bsp_sleep_until_nose() == ESP_OK && !sleep_calls && leds_black && !motor_on);
    verify_wake_press_consumed(100);
    bsp_write_outputs(&lit);
    assert(!leds_black && motor_on == (CONFIG_TOY_BSP_V12_ERM_MV != 0));
    usb_host = true;
    bsp_set_standby(true);
    const unsigned before = led_writes;
    for (int i = 0; i < 10; ++i) {
        assert(bsp_sleep_until_nose() == ESP_ERR_NOT_FINISHED);
        assert(mic_stopped && !motor_on && leds_black && !wake_pin && !wake_source);
    }
    assert(led_writes == before + 1 && !sleep_calls);
    nose_level = 0;
    assert(bsp_sleep_until_nose() == ESP_OK && !sleep_calls);
    verify_wake_press_consumed(2000);

    bsp_write_outputs(&lit);
    usb_host = false;
    plug_while_arming = true;
    assert(bsp_sleep_until_nose() == ESP_ERR_NOT_FINISHED);
    assert(!sleep_calls && !wake_pin && !wake_source);
    plug_while_arming = usb_host = false;
    assert(bsp_sleep_until_nose() == ESP_OK && sleep_calls == 1);
    verify_wake_press_consumed(4000);
    bsp_write_outputs(&lit);
    assert(!leds_black);

    light_result = ESP_ERR_TIMEOUT;
    assert(bsp_sleep_until_nose() == ESP_ERR_TIMEOUT && sleep_calls == 1);
    light_result = ESP_OK;
    mic_stopped = false;
    assert(bsp_sleep_until_nose() == ESP_ERR_INVALID_STATE && sleep_calls == 1 && leds_black);
    mic_stopped = true;
    arm_result = ESP_FAIL;
    assert(bsp_sleep_until_nose() == ESP_FAIL && !wake_pin && !wake_source);
    arm_result = ESP_OK;
    sleep_result = ESP_ERR_SLEEP_REJECT;
    press_during_entry = false;
    assert(bsp_sleep_until_nose() == ESP_ERR_SLEEP_REJECT && !wake_pin && !wake_source);
    press_during_entry = true;
    assert(bsp_sleep_until_nose() == ESP_OK && sleep_calls == 3);
    verify_wake_press_consumed(6000);
    sleep_result = ESP_OK;
    cleanup_result = ESP_FAIL;
    assert(bsp_sleep_until_nose() == ESP_FAIL && !wake_pin && !wake_source);
}

int main(void)
{
    assert(bsp_init() == ESP_FAIL);
    assert(!nvs_started && !button_init && !mic_init && !lights_init && !bus_init);
    hold_result = ESP_OK;
    assert(bsp_init() == ESP_OK);
    assert(nvs_started && button_init && mic_init && metrics_enabled && lights_init);
    const bool enabled = CONFIG_TOY_BSP_V12_ERM_MV != 0;
    const bsp_peripherals_t p = bsp_read_peripherals();
    assert(p.led_ready && bsp_led_count() == 5);
    assert(bus_init == enabled && motor_init == enabled && p.motor_ready == enabled);
    assert(!p.fsr_ready && !p.battery_configured && !p.sdp31_configured);
    assert(!bsp_read_diagnostics().airflow_ready);
    const bsp_inputs_t idle = bsp_read_inputs(0);
    assert(idle.mic_airflow_enabled && idle.airflow_unavailable && idle.battery == BSP_BATTERY_UNAVAILABLE);
    assert(!bsp_read_inputs(20).nose_down);
    nose_level = 0;
    assert(!bsp_read_inputs(30).nose_down);
    assert(!bsp_read_inputs(49).nose_down);
    const bsp_inputs_t pressed = bsp_read_inputs(50);
    assert(pressed.nose_down && pressed.nose_pressed);
    bsp_write_outputs(&(bsp_outputs_t){.red = 84, .green = 160, .blue = 20, .brightness = 50, .motor = true});
    assert(frame_sent && motor_on == enabled && bsp_read_peripherals().motor_active == enabled);
    bsp_set_standby(true);
    assert(!motor_on && !bsp_read_peripherals().motor_active);
    check_sleep();
    return 0;
}
