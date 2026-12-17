#include "bsp.h"
#include "bsp_audio.h"
#include "bsp_fsr.h"
#include "bsp_light.h"
#include "bsp_power.h"
#include "bsp_sdp31.h"
#include "bsp_sim.h"

#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "toy_battery.h"
#include "toy_gpio_input.h"
#include "toy_i2s_mic.h"
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
#include "driver/usb_serial_jtag.h"
#include "esp_sleep.h"
#include "toy_drv2605l.h"
#else
#include "toy_vibration.h"
#endif

enum {
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
    // V12-0603, both assembly variants. SW4 shorts NOSE to ground.
    MIC_SD = 1, MIC_SCK = 2,
    BUTTON_POWER = -1, BUTTON_OUT = 41, BUTTON_DEBOUNCE_MS = 20, BUTTON_PULL_UP = 1,
    HAPTIC_SDA = 17, HAPTIC_SCL = 18, HAPTIC_ENABLE = 38,
#else
    MIC_SD = 4, MIC_SCK = 5, MIC_WS = 6,
    BUTTON_POWER = 1, BUTTON_OUT = 2, BUTTON_DEBOUNCE_MS = 35, BUTTON_PULL_UP = 0,
#endif
    AIRFLOW_DO = 42,
    BATTERY_SAMPLE_PERIOD_MS = 1000,
#ifdef CONFIG_TOY_BSP_MIC_AIRFLOW
    MIC_AIRFLOW_MAX_AGE_MS = 80,
#endif
};

static const char *TAG = "bsp";
static toy_gpio_input_t button, airflow;
static toy_ws2812_t ring;
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
static toy_drv2605l_t vibration;
static bool motor_standby;
#else
static toy_vibration_t vibration;
static bool motor_write_failed;
#endif
static toy_fsr_t fsr;
static bsp_fsr_state_t fsr_state;
static toy_battery_t battery;
static uint8_t battery_percent = BSP_BATTERY_UNAVAILABLE;
static uint32_t battery_sample_at;
static bool battery_ready, battery_sampled;
static bsp_peripherals_t peripherals = {.battery_mv = BSP_BATTERY_MV_UNAVAILABLE};
static bsp_outputs_t applied_light;
static bool led_layout_dirty, led_write_failed;
static bool mic_ready;
static uint16_t button_presses, airflow_edges;
#if defined(CONFIG_TOY_BSP_POCKET_SHAN_V12)
static const toy_gpio_input_polarity_t button_polarity = TOY_GPIO_ACTIVE_LOW;
#elif defined(CONFIG_TOY_BSP_BUTTON_ACTIVE_HIGH)
static const toy_gpio_input_polarity_t button_polarity = TOY_GPIO_ACTIVE_HIGH;
#elif defined(CONFIG_TOY_BSP_BUTTON_ACTIVE_LOW)
static const toy_gpio_input_polarity_t button_polarity = TOY_GPIO_ACTIVE_LOW;
#else
static const toy_gpio_input_polarity_t button_polarity = TOY_GPIO_IDLE_AUTO;
#endif
#if defined(CONFIG_TOY_BSP_AIRFLOW_ACTIVE_HIGH)
static const toy_gpio_input_polarity_t airflow_polarity = TOY_GPIO_ACTIVE_HIGH;
#elif defined(CONFIG_TOY_BSP_AIRFLOW_ACTIVE_LOW)
static const toy_gpio_input_polarity_t airflow_polarity = TOY_GPIO_ACTIVE_LOW;
#else
static const toy_gpio_input_polarity_t airflow_polarity = TOY_GPIO_IDLE_AUTO;
#endif
#ifdef CONFIG_TOY_BSP_DISABLE_AIRFLOW_DO
static const bool digital_airflow = false;
#else
static const bool digital_airflow = true;
#endif

#if defined(CONFIG_TOY_BSP_LED_LAYOUT_RING)
#define LED_DEFAULT_LAYOUT BSP_LIGHT_RING
#define LED_DEFAULT_ORIGIN (CONFIG_TOY_BSP_LED_RING_ORIGIN % CONFIG_TOY_BSP_LED_COUNT)
#elif defined(CONFIG_TOY_BSP_LED_LAYOUT_GRID)
#define LED_DEFAULT_LAYOUT BSP_LIGHT_GRID
#define LED_DEFAULT_ORIGIN 0
#else
#define LED_DEFAULT_LAYOUT BSP_LIGHT_UNIFORM
#define LED_DEFAULT_ORIGIN 0
#endif
static bsp_led_layout_t led_layout = LED_DEFAULT_LAYOUT;
static uint8_t led_ring_origin = LED_DEFAULT_ORIGIN;

static bool optional_gpio_available(int pin)
{
    if (pin == BUTTON_POWER || pin == BUTTON_OUT) {
        return false;
    }
    // Reserve board signals, native USB, and the pins used by UART0 logs.
    switch (pin) {
    case MIC_SD: case MIC_SCK:
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
    case 0: case HAPTIC_SDA: case HAPTIC_SCL: case HAPTIC_ENABLE:
#else
    case MIC_WS: case AIRFLOW_DO:
#endif
    case 19: case 20: case 43: case 44:
        return false;
    default: break;
    }
    const bool sdp31_wired = CONFIG_TOY_BSP_SDP31_SDA >= 0 && CONFIG_TOY_BSP_SDP31_SCL >= 0;
    const int pins[] = {CONFIG_TOY_BSP_LED_GPIO, CONFIG_TOY_BSP_VIBRATION_GPIO, CONFIG_TOY_BSP_FSR_GPIO,
                        CONFIG_TOY_BSP_BATTERY_GPIO,
                        sdp31_wired ? CONFIG_TOY_BSP_SDP31_SDA : -1, sdp31_wired ? CONFIG_TOY_BSP_SDP31_SCL : -1};
    unsigned uses = 0;
    for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) {
        uses += pin == pins[i];
    }
    return uses == 1;
}

static void init_analog_peripherals(void)
{
    const int fsr_gpio = CONFIG_TOY_BSP_FSR_GPIO;
    const int battery_gpio = CONFIG_TOY_BSP_BATTERY_GPIO;
    peripherals.battery_configured = battery_gpio >= 0;
    const bool fsr_pin_valid = fsr_gpio >= 1 && optional_gpio_available(fsr_gpio);
    const bool battery_pin_valid = battery_gpio >= 1 && optional_gpio_available(battery_gpio);
    adc_oneshot_unit_handle_t adc1 = NULL;
    esp_err_t adc_result = ESP_ERR_INVALID_ARG;
    if (fsr_pin_valid || battery_pin_valid) {
        const adc_oneshot_unit_init_cfg_t config = {.unit_id = ADC_UNIT_1, .ulp_mode = ADC_ULP_MODE_DISABLE};
        adc_result = adc_oneshot_new_unit(&config, &adc1);
    }
    if (fsr_gpio >= 0) {
        esp_err_t result = fsr_pin_valid ? adc_result : ESP_ERR_INVALID_ARG;
        if (result == ESP_OK) {
            result = toy_fsr_init(&fsr, adc1, fsr_gpio, CONFIG_TOY_BSP_FSR_RELEASED_RAW,
                                  CONFIG_TOY_BSP_FSR_PRESSED_RAW);
        }
        peripherals.fsr_ready = result == ESP_OK;
        if (!peripherals.fsr_ready) {
            ESP_LOGW(TAG, "FSR GPIO%d unavailable: %s", fsr_gpio, esp_err_to_name(result));
        }
    }
    if (peripherals.battery_configured) {
        esp_err_t result = battery_pin_valid ? adc_result : ESP_ERR_INVALID_ARG;
        if (result == ESP_OK) {
            result = toy_battery_init(&battery, adc1, battery_gpio, CONFIG_TOY_BSP_BATTERY_DIVIDER_NUM,
                                      CONFIG_TOY_BSP_BATTERY_DIVIDER_DEN, CONFIG_TOY_BSP_BATTERY_EMPTY_MV,
                                      CONFIG_TOY_BSP_BATTERY_FULL_MV);
        }
        battery_ready = result == ESP_OK;
        if (!battery_ready) {
            ESP_LOGW(TAG, "Battery ADC GPIO%d unavailable: %s", battery_gpio, esp_err_to_name(result));
        }
    }
    // The live drivers use this BSP-owned unit for the lifetime of the board.
    if (adc_result == ESP_OK && !peripherals.fsr_ready && !battery_ready) {
        adc_oneshot_del_unit(adc1);
    }
}

#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
static void init_vibration(void)
{
    if (CONFIG_TOY_BSP_V12_ERM_MV == 0) {
        return;
    }
    // U5 has its own bus, with external pull-ups to the MCU supply.
    const i2c_master_bus_config_t config = {
        .i2c_port = -1, .sda_io_num = HAPTIC_SDA, .scl_io_num = HAPTIC_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
    };
    i2c_master_bus_handle_t bus;
    esp_err_t result = i2c_new_master_bus(&config, &bus);
    if (result == ESP_OK) {
        result = toy_drv2605l_init(&vibration, bus, HAPTIC_ENABLE, CONFIG_TOY_BSP_V12_ERM_MV);
        if (result != ESP_OK) {
            i2c_del_master_bus(bus);
        }
    }
    peripherals.motor_ready = result == ESP_OK;
    if (!peripherals.motor_ready) {
        ESP_LOGW(TAG, "DRV2605L unavailable: %s", esp_err_to_name(result));
    }
}

static void set_vibration(bool on)
{
    if (!peripherals.motor_ready) {
        return;
    }
    const esp_err_t result = toy_drv2605l_set(&vibration, on && !motor_standby);
    peripherals.motor_active = result == ESP_OK && on && !motor_standby;
    if (result != ESP_OK) {
        peripherals.motor_ready = false;
        ESP_LOGW(TAG, "DRV2605L disabled until restart: %s", esp_err_to_name(result));
    }
}
#else
static void init_vibration(void)
{
    const int motor_gpio = CONFIG_TOY_BSP_VIBRATION_GPIO;
#ifdef CONFIG_TOY_BSP_VIBRATION_ACTIVE_HIGH
    const bool motor_active_high = true;
#else
    const bool motor_active_high = false;
#endif
    if (motor_gpio >= 0) {
        const esp_err_t result = optional_gpio_available(motor_gpio) ?
            toy_vibration_init(&vibration, motor_gpio, motor_active_high) : ESP_ERR_INVALID_ARG;
        peripherals.motor_ready = result == ESP_OK;
        if (!peripherals.motor_ready) {
            ESP_LOGW(TAG, "Vibration GPIO%d unavailable: %s", motor_gpio, esp_err_to_name(result));
        }
    }
}

static void set_vibration(bool on)
{
    if (peripherals.motor_ready && on != peripherals.motor_active) {
        const esp_err_t result = toy_vibration_set(&vibration, on);
        if (result == ESP_OK) {
            peripherals.motor_active = on;
        } else if (!motor_write_failed) {
            ESP_LOGW(TAG, "Vibration output failed: %s", esp_err_to_name(result));
        }
        motor_write_failed = result != ESP_OK;
    }
}
#endif

static void init_optional_peripherals(void)
{
    const int ring_gpio = CONFIG_TOY_BSP_LED_GPIO;
    if (ring_gpio >= 0) {
        const esp_err_t result = optional_gpio_available(ring_gpio) ?
            toy_ws2812_init(&ring, ring_gpio, CONFIG_TOY_BSP_LED_COUNT) : ESP_ERR_INVALID_ARG;
        peripherals.led_ready = result == ESP_OK;
        if (!peripherals.led_ready) {
            ESP_LOGW(TAG, "LED ring GPIO%d unavailable: %s", ring_gpio, esp_err_to_name(result));
        }
    }
    init_vibration();
    const int pressure_sda = CONFIG_TOY_BSP_SDP31_SDA;
    const int pressure_scl = CONFIG_TOY_BSP_SDP31_SCL;
#ifdef CONFIG_TOY_BSP_SDP31_INVERT
    const bool invert_pressure = true;
#else
    const bool invert_pressure = false;
#endif
    peripherals.sdp31_configured = pressure_sda >= 0 || pressure_scl >= 0;
    if (peripherals.sdp31_configured) {
        const bool valid = pressure_sda >= 0 && pressure_scl >= 0 &&
                           optional_gpio_available(pressure_sda) && optional_gpio_available(pressure_scl);
        const esp_err_t result = valid ? bsp_sdp31_init(pressure_sda, pressure_scl, CONFIG_TOY_BSP_SDP31_ADDRESS,
                                                       invert_pressure) : ESP_ERR_INVALID_ARG;
        if (result != ESP_OK) {
            ESP_LOGW(TAG, "SDP31 SDA%d/SCL%d unavailable: %s", pressure_sda, pressure_scl, esp_err_to_name(result));
        }
    }
}

esp_err_t bsp_init(void)
{
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
    // U5 is powered by SYS_RAW. Keep EN low through startup, even with J2 disabled
    // or if the I2C bus cannot be created. R19 is in series, not a pull-down.
    ESP_RETURN_ON_ERROR(toy_drv2605l_hold_disabled(HAPTIC_ENABLE), TAG, "Cannot disable DRV2605L");
#endif
    ESP_RETURN_ON_ERROR(nvs_flash_init(), TAG, "NVS init failed");
    ESP_RETURN_ON_ERROR(toy_gpio_input_init(&button, BUTTON_OUT, BUTTON_PULL_UP,
                                            BUTTON_DEBOUNCE_MS, button_polarity),
                        TAG, "Button input init failed");
    if (digital_airflow) {
        ESP_RETURN_ON_ERROR(toy_gpio_input_init(&airflow, AIRFLOW_DO, true, 20, airflow_polarity), TAG, "Airflow input init failed");
    }

    if (BUTTON_POWER >= 0) {
        ESP_RETURN_ON_ERROR(gpio_set_level(BUTTON_POWER, 1), TAG, "Button power latch failed");
        ESP_RETURN_ON_ERROR(gpio_set_drive_capability(BUTTON_POWER, GPIO_DRIVE_CAP_DEFAULT), TAG, "Button power drive failed");
        ESP_RETURN_ON_ERROR(gpio_set_direction(BUTTON_POWER, GPIO_MODE_OUTPUT), TAG, "Button power init failed");
    }

    // Let the modules settle before runtime sampling begins; idle confirmation never blocks startup.
    vTaskDelay(pdMS_TO_TICKS(700));

#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
    const esp_err_t result = toy_i2s_mic_init_pdm(MIC_SD, MIC_SCK, BSP_MIC_SAMPLE_RATE);
#else
    const esp_err_t result = toy_i2s_mic_init(MIC_SD, MIC_WS, MIC_SCK, BSP_MIC_SAMPLE_RATE);
#endif
    mic_ready = result == ESP_OK;
    if (!mic_ready) {
        ESP_LOGW(TAG, "I2S microphone unavailable: %s", esp_err_to_name(result));
    }
#ifdef CONFIG_TOY_BSP_MIC_AIRFLOW
    if (mic_ready) {
        toy_i2s_mic_enable_airflow_metrics();
    }
#endif
    init_optional_peripherals();
    init_analog_peripherals();
    bsp_power_init();
    return ESP_OK;
}

void bsp_set_standby(bool standby)
{
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
    motor_standby = standby;
    if (standby) {
        set_vibration(false);
    }
#endif
    if (!standby) {
        bsp_power_set_standby(false);
    }
    toy_i2s_mic_set_standby(standby);
    bsp_sdp31_set_standby(standby);
    if (standby) {
        bsp_power_set_standby(true);
    }
}
bool bsp_mic_in_standby(void) { return toy_i2s_mic_in_standby(); }

static void sample_battery(uint32_t now_ms)
{
    if (!battery_ready || (battery_sampled && now_ms - battery_sample_at < BATTERY_SAMPLE_PERIOD_MS)) {
        return;
    }
    battery_sampled = true;
    battery_sample_at = now_ms;
    if (toy_battery_read(&battery, &peripherals.battery_mv, &battery_percent) != ESP_OK) {
        battery_percent = BSP_BATTERY_UNAVAILABLE;
        peripherals.battery_mv = BSP_BATTERY_MV_UNAVAILABLE;
    }
}

bsp_inputs_t bsp_read_inputs(uint32_t now_ms)
{
    const bool button_changed = toy_gpio_input_sample(&button, now_ms);
    const bool nose_down = toy_gpio_input_active(&button);
    const bool pressed = button_changed && nose_down;
    button_presses += pressed;
    if (digital_airflow) {
        airflow_edges += toy_gpio_input_sample(&airflow, now_ms);
    }
    const uint8_t squeeze = bsp_fsr_sample(&fsr_state, &fsr, &peripherals, now_ms);
    sample_battery(now_ms);
    int16_t pressure_pa = 0;
    uint32_t pressure_sample_ms = 0;
    const bool pressure_available = bsp_sdp31_read(&pressure_pa, &pressure_sample_ms);
    bsp_inputs_t input = {
        .nose_pressed = pressed, .nose_down = nose_down,
        .battery = battery_percent, .squeeze = squeeze,
        .pressure_pa = pressure_pa, .pressure_sample_ms = pressure_sample_ms, .pressure_available = pressure_available,
        .airflow_active = digital_airflow && toy_gpio_input_active(&airflow), .airflow_unavailable = !digital_airflow,
    };
#ifdef CONFIG_TOY_BSP_MIC_AIRFLOW
    const toy_i2s_mic_airflow_metrics_t metrics = toy_i2s_mic_airflow_metrics();
    input.mic_airflow_enabled = true;
    input.mic_airflow_available = metrics.available &&
        (uint32_t)(esp_timer_get_time() / 1000) - metrics.sample_ms <= MIC_AIRFLOW_MAX_AGE_MS;
    input.mic_airflow_sequence = metrics.sequence;
    input.mic_airflow_epoch = metrics.epoch;
    input.mic_airflow_sample_ms = metrics.sample_ms;
    input.mic_airflow_low = metrics.low;
    input.mic_airflow_total = metrics.total;
#endif
    return input;
}

bsp_diagnostics_t bsp_read_diagnostics(void)
{
    const toy_i2s_mic_stats_t mic = toy_i2s_mic_stats();
    return (bsp_diagnostics_t){
        .mic_ready = mic_ready, .button_ready = true, .airflow_ready = digital_airflow,
        .airflow_raw = digital_airflow && airflow.raw, .airflow_active = digital_airflow && toy_gpio_input_active(&airflow),
        .button_raw = button.raw, .button_down = toy_gpio_input_active(&button),
        .mic_samples = mic.samples, .mic_nonzero = mic.nonzero, .mic_peak = mic.peak,
        .mic_dma_overruns = mic.dma_overruns, .mic_fifo_overruns = mic.fifo_overruns,
        .mic_read_errors = mic.read_errors, .mic_capture_fault = (uint8_t)mic.capture_fault,
        .button_presses = button_presses, .airflow_edges = airflow_edges,
    };
}

static esp_err_t write_light(const bsp_outputs_t *output)
{
    if (peripherals.led_ready && (led_layout_dirty || output->red != applied_light.red ||
                                  output->green != applied_light.green ||
                                  output->blue != applied_light.blue || output->brightness != applied_light.brightness ||
                                  (led_layout != BSP_LIGHT_UNIFORM && output->halo != applied_light.halo))) {
        toy_ws2812_pixel_t pixels[TOY_WS2812_MAX_LEDS];
        bsp_light_render(output, led_layout, led_ring_origin, ring.count, pixels);
        const esp_err_t result = toy_ws2812_set_pixels(&ring, pixels, ring.count);
        if (result == ESP_OK) {
            applied_light = *output;
            led_layout_dirty = false;
        } else if (!led_write_failed) {
            ESP_LOGW(TAG, "LED ring output failed: %s", esp_err_to_name(result));
        }
        led_write_failed = result != ESP_OK;
        return result;
    }
    return ESP_OK;
}

void bsp_write_outputs(const bsp_outputs_t *output)
{
    set_vibration(output->motor);
    write_light(output);
}

#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
// The light regulator and main LDO share SW3. Use a black frame and keep DIN, PDM CLK
// and motor EN pulled low while the corresponding digital peripherals are gated.
static esp_err_t sleep_pin_low(gpio_num_t pin)
{
    ESP_RETURN_ON_ERROR(gpio_sleep_set_direction(pin, GPIO_MODE_DISABLE), TAG, "Sleep direction");
    ESP_RETURN_ON_ERROR(gpio_sleep_set_pull_mode(pin, GPIO_PULLDOWN_ONLY), TAG, "Sleep pull");
    return gpio_sleep_sel_en(pin);
}

static esp_err_t wait_for_sw4(void)
{
    if (gpio_get_level(BUTTON_OUT) == 0) {
        return ESP_OK;
    }
    // Manual light sleep would break a connected USB Serial/JTAG session on ESP32-S3.
    if (usb_serial_jtag_is_connected()) {
        return ESP_ERR_NOT_FINISHED;
    }
    ESP_RETURN_ON_ERROR(sleep_pin_low(HAPTIC_ENABLE), TAG, "Motor sleep");
    ESP_RETURN_ON_ERROR(sleep_pin_low(MIC_SCK), TAG, "PDM sleep");
    if (peripherals.led_ready) {
        ESP_RETURN_ON_ERROR(sleep_pin_low(CONFIG_TOY_BSP_LED_GPIO), TAG, "LED sleep");
    }
    // GPIO41 is a digital GPIO, not an RTC pin. Only light sleep supports this wake source.
    ESP_RETURN_ON_ERROR(gpio_wakeup_enable(BUTTON_OUT, GPIO_INTR_LOW_LEVEL), TAG, "SW4 wake pin");
    esp_err_t result = esp_sleep_enable_gpio_wakeup();
    if (result == ESP_OK) {
        if (gpio_get_level(BUTTON_OUT) != 0) {
            result = usb_serial_jtag_is_connected() ? ESP_ERR_NOT_FINISHED : esp_light_sleep_start();
            if (result == ESP_ERR_SLEEP_REJECT && gpio_get_level(BUTTON_OUT) == 0) {
                // The user pressed the button after we sampled it but before sleep entry.
                result = ESP_OK;
            }
        }
        const esp_err_t cleanup = esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
        if (cleanup != ESP_OK && (result == ESP_OK || result == ESP_ERR_NOT_FINISHED)) {
            result = cleanup;
        }
    }
    const esp_err_t disabled = gpio_wakeup_disable(BUTTON_OUT);
    if (disabled != ESP_OK && (result == ESP_OK || result == ESP_ERR_NOT_FINISHED)) {
        result = disabled;
    }
    return result;
}
#endif

esp_err_t bsp_sleep_until_nose(void)
{
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
    if (!motor_standby) {
        bsp_set_standby(true);
    }
    // Always retry a failed RMT frame, even if the last confirmed frame was already black.
    led_layout_dirty |= led_write_failed;
    ESP_RETURN_ON_ERROR(write_light(&(bsp_outputs_t){0}), TAG, "Cannot turn off LEDs");
    if (mic_ready && !bsp_mic_in_standby()) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t result = wait_for_sw4();
    if (result == ESP_ERR_NOT_FINISHED) {
        return result;
    }
    // Re-arm the input like a cold boot. A held SW4 stays inactive until a debounced release.
    const esp_err_t rearmed = toy_gpio_input_init(&button, BUTTON_OUT, BUTTON_PULL_UP,
                                                  BUTTON_DEBOUNCE_MS, button_polarity);
    return result == ESP_OK ? rearmed : result;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

uint8_t bsp_led_count(void) { return peripherals.led_ready ? (uint8_t)ring.count : 0; }

bsp_led_layout_t bsp_led_default_layout(void) { return LED_DEFAULT_LAYOUT; }

uint8_t bsp_led_default_origin(void) { return LED_DEFAULT_ORIGIN; }

void bsp_led_set_layout(bsp_led_layout_t layout, uint8_t origin)
{
    const uint8_t count = bsp_led_count();
    if ((unsigned)layout > BSP_LIGHT_GRID || origin >= count || (layout == BSP_LIGHT_GRID && count != 9) ||
        (layout == led_layout && origin == led_ring_origin)) {
        return;
    }
    led_layout = layout;
    led_ring_origin = origin;
    led_layout_dirty = true;
}

bsp_peripherals_t bsp_read_peripherals(void) { return peripherals; }

esp_err_t bsp_mic_record_begin(size_t count) { return toy_i2s_mic_record_begin(count); }
size_t bsp_mic_record_read(uint8_t *pcm, size_t capacity, uint32_t timeout_ms)
{
    return toy_i2s_mic_record_read(pcm, capacity, timeout_ms);
}
esp_err_t bsp_mic_record_end(void) { return toy_i2s_mic_record_end(); }

bool bsp_sim_available(void) { return false; }
void bsp_sim_press_nose(void) {}
void bsp_sim_blow(uint32_t now_ms, int16_t pressure_pa, uint16_t duration_ms)
{
    (void)now_ms;
    (void)pressure_pa;
    (void)duration_ms;
}
void bsp_sim_squeeze(uint8_t amount) { (void)amount; }
