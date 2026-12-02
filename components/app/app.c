#include "app.h"

#include <string.h>

#include "bsp_sim.h"
#include "connectivity_ble.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "toy.h"

enum {
    WIRE_VERSION = 1, WIRE_STATE_LEN = 17, WIRE_BREATH_LEN = 9, WIRE_DIAGNOSTICS_LEN = 16,
    CMD_SYNC = 1, CMD_START, CMD_STOP, CMD_REMIND, CMD_FEED, CMD_NOSE, CMD_BLOW, CMD_SQUEEZE,
    MODE_IDLE = 0, MODE_GUIDE, MODE_FEED,
    QUEUE_DEPTH = 16,
};

static const uint8_t command_lengths[] = {0, 11, 2, 2, 2, 3, 2, 6, 3};
static const toy_emotion_t feed_emotions[] = {
    TOY_CALM, TOY_CALM, TOY_HAPPY, TOY_HAPPY, TOY_HAPPY,
    TOY_HAPPY, TOY_HAPPY, TOY_ANXIOUS, TOY_ANXIOUS,
};

typedef struct { uint8_t bytes[11]; } command_t;
static QueueHandle_t commands;
static StaticQueue_t queue_storage;
static uint8_t queue_data[QUEUE_DEPTH * sizeof(command_t)];

static uint16_t read_u16(const uint8_t *bytes)
{
    return bytes[0] | (uint16_t)bytes[1] << 8;
}

static void write_u16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = value;
    bytes[1] = value >> 8;
}

static void write_u32(uint8_t *bytes, uint32_t value)
{
    write_u16(bytes, value);
    write_u16(bytes + 2, value >> 16);
}

static esp_err_t queue_command(const uint8_t *packet, size_t length)
{
    if (length < 2 || packet[0] != WIRE_VERSION || packet[1] == 0 ||
        packet[1] >= sizeof(command_lengths) || length != command_lengths[packet[1]]) {
        return ESP_ERR_INVALID_ARG;
    }
    switch (packet[1]) {
    case CMD_SYNC: {
        const int16_t valence = (int16_t)read_u16(packet + 4);
        if (packet[2] >= TOY_EMOTION_COUNT || packet[3] > MODE_FEED ||
            valence < -1000 || valence > 1000 || read_u16(packet + 6) > 1000) {
            return ESP_ERR_INVALID_ARG;
        }
        break;
    }
    case CMD_FEED:
        if (packet[2] >= sizeof(feed_emotions) / sizeof(feed_emotions[0])) {
            return ESP_ERR_INVALID_ARG;
        }
        break;
    case CMD_NOSE:
        if (!bsp_sim_available()) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        break;
    case CMD_BLOW:
        if (!bsp_sim_available() || read_u16(packet + 4) > 10000) {
            return ESP_ERR_INVALID_ARG;
        }
        break;
    case CMD_SQUEEZE:
        if (!bsp_sim_available() || packet[2] > 100) {
            return ESP_ERR_INVALID_ARG;
        }
        break;
    }
    command_t command = {0};
    memcpy(command.bytes, packet, length);
    return xQueueSend(commands, &command, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

static void handle_command(toy_t *toy, const uint8_t *packet, uint32_t now, uint8_t *last_mode)
{
    switch (packet[1]) {
    case CMD_SYNC:
        toy_emotion(toy, packet[2], now);
        if (*last_mode != MODE_GUIDE && packet[3] == MODE_GUIDE) {
            toy_start(toy, now);
        }
        *last_mode = packet[3];
        break;
    case CMD_START: toy_start(toy, now); break;
    case CMD_STOP: toy_stop(toy, now); break;
    case CMD_REMIND: toy_remind(toy); break;
    case CMD_FEED: toy_emotion(toy, feed_emotions[packet[2]], now); break;
    case CMD_NOSE: bsp_sim_press_nose(); break;
    case CMD_BLOW: bsp_sim_blow(now, (int16_t)read_u16(packet + 2), read_u16(packet + 4)); break;
    case CMD_SQUEEZE: bsp_sim_squeeze(packet[2]); break;
    }
}

static void publish_state(const toy_t *toy, const bsp_inputs_t *input, const bsp_outputs_t *output, uint32_t now)
{
    const uint8_t flags = (output->motor ? 1 : 0) | (toy->squeeze ? 2 : 0) |
                          (bsp_sim_available() ? 4 : 0) | (toy->reminder ? 8 : 0);
    uint8_t packet[WIRE_STATE_LEN] = {
        WIRE_VERSION, toy->phase, toy->emotion, toy->count, input->battery, output->brightness,
        output->halo, output->red, output->green, output->blue, flags,
    };
    write_u16(packet + 11, input->pressure_available ? toy->pressure : BSP_PRESSURE_UNAVAILABLE);
    write_u16(packet + 13, input->pressure_available ? toy->peak : BSP_PRESSURE_UNAVAILABLE);
    write_u16(packet + 15, toy_remaining(toy, now));
    connectivity_ble_publish(CONNECTIVITY_BLE_STATE, packet, sizeof(packet));
}

static void publish_breath(const toy_t *toy, const bsp_inputs_t *input, const toy_breath_t *breath, uint16_t sequence)
{
    uint8_t packet[WIRE_BREATH_LEN] = { WIRE_VERSION, breath->count, breath->valid, 0, 0,
                                       input->battery, toy->phase };
    write_u16(packet + 3, input->pressure_available ? breath->peak : BSP_PRESSURE_UNAVAILABLE);
    write_u16(packet + 7, sequence);
    connectivity_ble_publish(CONNECTIVITY_BLE_BREATH, packet, sizeof(packet));
}

static void publish_diagnostics(void)
{
    const bsp_diagnostics_t diag = bsp_read_diagnostics();
    const uint8_t flags = (diag.mic_ready ? 1 : 0) | (diag.mic_samples ? 2 : 0) |
                          (diag.button_ready ? 4 : 0) | (diag.airflow_ready ? 8 : 0) |
                          (diag.airflow_raw ? 16 : 0) | (diag.airflow_active ? 32 : 0) |
                          (diag.button_raw ? 64 : 0) | (diag.button_down ? 128 : 0);
    uint8_t packet[WIRE_DIAGNOSTICS_LEN] = { WIRE_VERSION, flags };
    write_u32(packet + 2, diag.mic_samples);
    write_u32(packet + 6, diag.mic_nonzero);
    write_u16(packet + 10, diag.mic_peak);
    write_u16(packet + 12, diag.button_presses);
    write_u16(packet + 14, diag.airflow_edges);
    connectivity_ble_publish(CONNECTIVITY_BLE_DIAGNOSTICS, packet, sizeof(packet));
}

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void run_toy(void *arg)
{
    uint32_t now = now_ms();
    uint32_t last_publish = now;
    uint32_t last_diagnostics = now;
    uint16_t breath_sequence = 0;
    uint8_t last_mode = MODE_IDLE;
    TickType_t wake = xTaskGetTickCount();
    toy_t toy;
    toy_init(&toy, now);
    bsp_outputs_t last_output = toy_outputs(&toy, now);
    bsp_write_outputs(&last_output);
    const bsp_inputs_t initial_input = bsp_read_inputs(now);
    publish_state(&toy, &initial_input, &last_output, now);
    publish_diagnostics();

    for (;;) {
        now = now_ms();
        const toy_phase_t previous_phase = toy.phase;
        command_t command;
        for (unsigned i = 0; i < QUEUE_DEPTH && xQueueReceive(commands, &command, 0); ++i) {
            handle_command(&toy, command.bytes, now, &last_mode);
        }
        const bsp_inputs_t input = bsp_read_inputs(now);
        toy_breath_t breath;
        if (toy_step(&toy, &input, now, &breath)) {
            publish_breath(&toy, &input, &breath, ++breath_sequence);
        }
        const bsp_outputs_t output = toy_outputs(&toy, now);
        if (now - last_publish >= 200 || toy.phase != previous_phase || output.motor != last_output.motor) {
            publish_state(&toy, &input, &output, now);
            last_publish = now;
        }
        if (now - last_diagnostics >= 200) {
            publish_diagnostics();
            last_diagnostics = now;
        }
        if (memcmp(&last_output, &output, sizeof(output)) != 0) {
            bsp_write_outputs(&output);
            last_output = output;
        }
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(20));
    }
}

esp_err_t app_start(void)
{
    commands = xQueueCreateStatic(QUEUE_DEPTH, sizeof(command_t), queue_data, &queue_storage);
    const esp_err_t result = connectivity_ble_start("Zhihu-S3", queue_command);
    if (result != ESP_OK) {
        return result;
    }
    return xTaskCreate(run_toy, "toy", 4096, NULL, 5, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
