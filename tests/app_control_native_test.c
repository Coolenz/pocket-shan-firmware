#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#include "app.c"

static uint32_t current_session;
static command_t pending;
static bool queued;
static unsigned record_starts, available_record_starts, record_stops;
static unsigned metadata_color_reads;
static esp_err_t metadata_color_result;
static esp_err_t fingerprint_result;
static uint8_t feed_wire[WIRE_FEED_STATUS_LEN];
static unsigned feed_updates;
static uint8_t guide_wire[3];
static uint8_t timing_wire[8];
static unsigned guide_updates;
static bool collect_audio_status;
static uint8_t audio_wire[WIRE_AUDIO_STATUS_LEN], extended_audio_wire[WIRE_AUDIO_STATUS_EXTENDED_LEN];
static unsigned audio_status_updates, extended_audio_status_updates;
static bool collect_delete_status;
static uint8_t delete_wire[WIRE_DELETE_LEN];
static esp_err_t delete_check_result;
static unsigned delete_checks;
static bool board_running, board_recording;
static uint32_t board_ms;
static uint32_t board_shutdown_after_output_at;
static bool board_record_end_edge;
static bool board_short_capture_succeeded;
static uint32_t board_capture_sequence;
static uint32_t board_saved_clip;
static uint32_t board_next_guide_at;
static bool board_starts_guiding, board_skips_hold_deadline;
static uint32_t board_guide_started_at, board_guide_stopped_at;
static uint8_t board_flags, board_mode, board_mood, board_mic_flags;
enum { BOARD_LED_SLEEP_AT = 60000, BOARD_LED_WAKE_AT = BOARD_LED_SLEEP_AT + 40,
       BOARD_LED_GUIDE_AT = BOARD_LED_WAKE_AT + 80 };
static unsigned board_led_standby_changes;
static bool pocket_mic_standby;
static unsigned pocket_idle_statuses;
static bool pocket_refusal_reported;
static unsigned pocket_record_edges;
static uint32_t board_led_state_at[2];
typedef enum {
    BOARD_FEED, BOARD_BLE_STOP, BOARD_NOSE_STOP, BOARD_MIXED_STOP, BOARD_BLE_STOP_AND_NOSE, BOARD_BLE_STOP_DISCONNECT,
    BOARD_RECORD_END, BOARD_SHORT_RECORD, BOARD_SHUTDOWN, BOARD_HOLD_BOUNDARY, BOARD_RECORD_OFFLINE, BOARD_LED_STANDBY,
    BOARD_IDLE_SLEEP,
} board_scenario_t;
static board_scenario_t board_scenario;
static unsigned board_breath_reports, board_observations;
static unsigned board_readings_at_deadline;
static unsigned archive_starts, archive_submissions, archive_flushes, archive_warning_count;
static esp_err_t archive_init_result, archive_submit_result, archive_flush_result;
static bool archive_write_busy, archive_capture_held, audio_store_busy, audio_capture_held;
static unsigned audio_capture_attempts;
static uint32_t expected_flush_budget;
static unsigned shutdown_yields, shutdown_ack_at;
static bool checking_startup, simulation_available, archive_can_read;
static bool fail_toy_task_creation, timeout_waiting_for_toy, shutdown_registered_when_waiting;
static bool checking_microphone, publishing_microphone;
static uint8_t led_pixels, led_wire[WIRE_LED_SETTINGS_LEN];
static led_settings_t led_nvs, led_applied;
static unsigned led_save_attempts;
static bool led_nvs_present, led_update_held;
static esp_err_t led_save_result;
static bsp_diagnostics_t microphone_diagnostics;
static uint32_t microphone_counts[3];
static unsigned microphone_publications;
static shutdown_handler_t registered_shutdown;
static jmp_buf board_done;

#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
static unsigned radio_stops, radio_resumes, sleep_polls;
static bool radio_suspended;
static uint32_t wake_at;

unsigned uxQueueMessagesWaiting(QueueHandle_t queue)
{
    assert(queue == commands);
    return queued;
}

esp_err_t connectivity_ble_suspend(uint32_t idle_ms)
{
    assert(idle_ms == 300000 && archive_capture_held && led_update_held && !radio_suspended);
    assert(board_scenario == BOARD_IDLE_SLEEP && pocket_mic_standby && !queued);
    ++radio_stops;
    if (radio_stops == 1) {
        assert(board_ms == 300040); // A transfer outlasts two busy flash polls.
        return ESP_ERR_INVALID_STATE;
    }
    assert(board_ms == (radio_stops == 2 ? 301040 : wake_at + 300000));
    radio_suspended = true;
    return ESP_OK;
}

esp_err_t bsp_sleep_until_nose(void)
{
    assert(archive_capture_held && led_update_held && radio_suspended && pocket_mic_standby);
    assert(board_mode == MODE_IDLE && !board_recording);
    if (++sleep_polls <= 2) return ESP_ERR_NOT_FINISHED; // USB host still present.
    board_ms += 1200000; // No toy or radio polling until SW4.
    wake_at = board_ms;
    return ESP_OK;
}

esp_err_t connectivity_ble_resume(void)
{
    assert(!archive_capture_held && !led_update_held && radio_suspended && board_ms == wake_at);
    radio_suspended = false;
    ++radio_resumes;
    return ESP_OK;
}
#endif

static esp_err_t enqueue_feed(uint8_t operation, uint32_t token, uint8_t emotion)
{
    uint8_t packet[] = {WIRE_VERSION, operation, 0, 0, 0, 0, emotion};
    write_u32(packet + 2, token);
    return queue_command(packet, operation == CMD_FEED_APPLY ? sizeof(packet) : sizeof(packet) - 1, current_session);
}

uint32_t connectivity_ble_control_session(void) { return current_session; }

int xQueueSend(QueueHandle_t queue, const void *entry, TickType_t wait)
{
    assert(queue == commands && wait == 0 && !queued);
    pending = *(const command_t *)entry;
    queued = true;
    return pdTRUE;
}

bool bsp_sim_available(void) { return simulation_available; }
void bsp_sim_press_nose(void) { assert(false); }
void bsp_sim_blow(uint32_t now, int16_t pressure, uint16_t duration) { assert(false); }
void bsp_sim_squeeze(uint8_t strength) { assert(false); }

esp_err_t audio_store_record_with_color(unsigned seconds, uint8_t emotion, const uint8_t rgb[3])
{
    if (board_running) {
        if (TOY_V7_CONTROLS && board_ms == 32100) return ESP_ERR_INVALID_STATE;
        const unsigned expected_seconds = board_scenario == BOARD_RECORD_OFFLINE ? 10 : AUDIO_STORE_MAX_SECONDS;
        assert(seconds == expected_seconds && emotion == TOY_CALM && rgb[0] == 66 && rgb[1] == 216 && rgb[2] == 121);
        board_recording = true;
    } else {
        assert(seconds == 10 && emotion == TOY_HAPPY && rgb[0] == 69 && rgb[1] == 213 && rgb[2] == 121);
    }
    ++record_starts;
    return ESP_OK;
}

esp_err_t audio_store_record_available(uint8_t emotion, const uint8_t rgb[3])
{
    ++available_record_starts;
    return audio_store_record_with_color(AUDIO_STORE_MAX_SECONDS, emotion, rgb);
}

esp_err_t audio_store_stop(void)
{
    if (CANTEEN_V12) {
        assert(board_ms == 4200 && board_recording);
        board_recording = false;
    } else if (TOY_V7_CONTROLS) {
        assert((board_ms == 15480 || board_ms == 29680) && board_recording);
        board_recording = false;
    }
    if (board_running && board_scenario == BOARD_HOLD_BOUNDARY && !TOY_V7_CONTROLS) {
        assert(board_ms == 4200 && board_recording);
        board_recording = false;
    }
    if (board_running && board_scenario == BOARD_SHORT_RECORD) assert(board_ms == 1040);
    ++record_stops;
    return ESP_OK;
}

esp_err_t audio_store_sync_state(uint32_t id, bool *synced)
{
    abort();
}

esp_err_t audio_store_check_delete(uint32_t id)
{
    assert((collect_delete_status || TOY_V7_CONTROLS) && id == 7);
    ++delete_checks;
    return delete_check_result;
}

int64_t esp_timer_get_time(void)
{
    assert(board_running || checking_startup || checking_microphone);
    return (int64_t)board_ms * 1000;
}
void esp_fill_random(void *buffer, size_t length)
{
    assert(checking_startup && length == sizeof(breath_boot_nonce));
    memset(buffer, 0xa5, length);
}
const char *esp_err_to_name(esp_err_t error) { assert(error != ESP_OK); return "test error"; }
void test_ble_log(const char *tag, const char *message, ...)
{
    assert(strcmp(tag, "app") == 0);
    if (strstr(message, "LED settings")) {
        assert(led_pixels && led_save_result != ESP_OK);
        return;
    }
    assert(strstr(message, "Breath archive") || strstr(message, "breath archive"));
    ++archive_warning_count;
}
esp_err_t esp_register_shutdown_handler(shutdown_handler_t handler)
{
    assert(checking_startup && !fail_toy_task_creation && !registered_shutdown);
    registered_shutdown = handler;
    return ESP_OK;
}
esp_err_t breath_archive_init(const uint8_t nonce[BREATH_ARCHIVE_NONCE_LEN])
{
    assert(checking_startup && nonce == breath_boot_nonce && nonce[0] == 0xa5);
    ++archive_starts;
    return archive_init_result;
}

static int16_t expected_peak(void)
{
    return board_scenario == BOARD_BLE_STOP_AND_NOSE ? 35 : BSP_PRESSURE_UNAVAILABLE;
}

static uint32_t expected_breath_publication_time(void)
{
    if (board_scenario == BOARD_SHUTDOWN && board_shutdown_after_output_at) {
        return board_shutdown_after_output_at;
    }
    return 14000;
}

esp_err_t breath_archive_submit(uint32_t sequence, uint64_t completed_at_ms, uint8_t flags, int16_t peak_pa)
{
    assert(board_running && board_ms == expected_breath_publication_time() && sequence == 1 && completed_at_ms == 14000);
    assert(flags == breath_observation_flags(true, TOY_GUIDE_426) && peak_pa == expected_peak());
    ++archive_submissions;
    return archive_submit_result;
}
esp_err_t breath_archive_read(uint64_t now_ms, const uint8_t *request, size_t length,
                             uint8_t *data, size_t capacity, size_t *written)
{
    assert(checking_startup && now_ms == board_ms && length == 9 && request[0] == 1 && capacity == 6);
    assert(!simulation_available);
    if (!archive_can_read) return ESP_ERR_INVALID_STATE;
    memset(data, 0, capacity);
    data[0] = 1;
    *written = capacity;
    return ESP_OK;
}
esp_err_t breath_archive_flush(uint32_t timeout_ms)
{
    assert(checking_startup && timeout_ms == expected_flush_budget);
    assert(atomic_load(&toy_restart_state) == (shutdown_ack_at ? TOY_RESTART_QUIESCED : TOY_RESTART_REQUESTED));
    ++archive_flushes;
    return archive_flush_result;
}
bool breath_archive_reserve_usb_capture(void)
{
    assert(!archive_capture_held && !audio_capture_held);
    if (archive_write_busy) {
        return false;
    }
    archive_capture_held = true;
    return true;
}
void breath_archive_release_usb_capture(void)
{
    assert(archive_capture_held && !audio_capture_held);
    archive_capture_held = false;
}
void portENTER_CRITICAL(portMUX_TYPE *lock) { assert(!*lock); *lock = true; }
void portEXIT_CRITICAL(portMUX_TYPE *lock) { assert(*lock); *lock = false; }
QueueHandle_t xQueueCreateStatic(unsigned capacity, size_t size, uint8_t *storage, StaticQueue_t *queue)
{
    assert(checking_startup && capacity == QUEUE_DEPTH && size == sizeof(pending));
    return &pending;
}
int xQueueReceive(QueueHandle_t queue, void *entry, TickType_t wait)
{
    assert(board_running && queue == commands && wait == 0);
    if (!queued) return pdFALSE;
    *(command_t *)entry = pending;
    queued = false;
    if (board_scenario == BOARD_BLE_STOP_AND_NOSE && board_ms == 14000 && pending.bytes[1] == CMD_STOP) {
        const uint8_t record[] = {WIRE_VERSION, CMD_RECORD_AUDIO, 10, 0};
        assert(queue_command(record, sizeof(record), current_session) == ESP_OK);
    }
    return pdTRUE;
}
SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *storage)
{
    assert(checking_startup && storage == &ready_storage);
    return storage;
}
int xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t wait)
{
    assert(checking_startup && !fail_toy_task_creation && semaphore == &ready_storage &&
           wait == pdMS_TO_TICKS(APP_START_TIMEOUT_MS));
    shutdown_registered_when_waiting = registered_shutdown != NULL;
    return timeout_waiting_for_toy ? pdFALSE : pdTRUE;
}
void xSemaphoreGive(SemaphoreHandle_t semaphore) { assert(board_running && semaphore == &ready_storage); }
int xTaskCreate(TaskFunction_t task, const char *name, unsigned stack, void *arg, unsigned priority, TaskHandle_t *handle)
{
    assert(checking_startup && task == run_toy && arg == &ready_storage);
    return fail_toy_task_creation ? pdFALSE : pdPASS;
}
TickType_t xTaskGetTickCount(void) { assert(board_running || checking_microphone); return pdMS_TO_TICKS(board_ms); }

static void publish_microphone_diagnostics(void)
{
    publishing_microphone = true;
    publish_diagnostics(false);
    publishing_microphone = false;
}

void vTaskDelay(TickType_t delay)
{
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
    if (board_scenario == BOARD_IDLE_SLEEP) {
        assert(delay == pdMS_TO_TICKS(20) && radio_suspended && !archive_capture_held && !led_update_held);
        board_ms += 20;
        return;
    }
#endif
    if (checking_microphone) {
        assert(delay == pdMS_TO_TICKS(20));
        board_ms += 20;
        assert(board_ms <= 700);
        if (board_ms % 200 == 0) {
            assert(microphone_publications < sizeof(microphone_counts) / sizeof(microphone_counts[0]));
            microphone_diagnostics.mic_samples = microphone_counts[microphone_publications++];
            publish_microphone_diagnostics();
        }
        return;
    }
    assert(checking_startup && delay == 1 && atomic_load(&toy_restart_state) == TOY_RESTART_REQUESTED);
    ++shutdown_yields;
    board_ms += 10;
    if (shutdown_yields == shutdown_ack_at) {
        atomic_store(&toy_restart_state, TOY_RESTART_QUIESCED);
    }
}

void vTaskSuspend(TaskHandle_t task)
{
    assert(board_running && board_scenario == BOARD_SHUTDOWN && task == NULL);
    assert(board_ms == expected_breath_publication_time());
    assert(atomic_load(&toy_restart_state) == TOY_RESTART_QUIESCED);
    const unsigned completed = board_ms >= 14000;
    assert(board_breath_reports == completed && board_observations == completed && archive_submissions == completed);
    longjmp(board_done, 1);
}

void vTaskDelayUntil(TickType_t *wake, TickType_t period)
{
    const unsigned period_ms = TOY_V7_CONTROLS && !pocket_mic_standby ? 10 : 20;
    assert(board_running && period == pdMS_TO_TICKS(period_ms));
    const uint32_t tick = board_ms;
    board_ms += period_ms;
    *wake += period;
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
    if (board_scenario == BOARD_IDLE_SLEEP) {
        assert(!radio_suspended && !archive_capture_held && !led_update_held && !board_recording);
        assert(board_ms < 3001100 && board_mode == MODE_IDLE);
        if (board_ms == 10000) *wake = pdMS_TO_TICKS(board_ms = 299980);
        archive_write_busy = board_ms == 300000;
        audio_store_busy = board_ms == 300020;
        if (radio_resumes && tick == wake_at) {
            assert(!pocket_mic_standby && *wake == pdMS_TO_TICKS(board_ms));
            if (radio_resumes == 2) longjmp(board_done, 1);
        }
        return;
    }
#endif
    if (CANTEEN_V12) {
        const bool guiding = (tick >= 100 && tick < 3500) || (tick >= 5080 && tick < 5480);
        const bool recording = tick >= 3500 && tick < 4210;
        assert(board_mode == (guiding ? MODE_GUIDE : recording ? MODE_RECORD : MODE_IDLE));
        if (tick == 6000) longjmp(board_done, 1);
        return;
    }
    if (TOY_V7_CONTROLS) {
        // A single tap toggles the guide on release. The physical hold stops on release.
        const bool guiding = (tick >= 10180 && tick < 13080) || (tick >= 31000 && tick < 31700) || tick >= 32580;
        const bool recording = (tick >= 14300 && tick < 15490) || (tick >= 28600 && tick < 29690);
        const uint8_t expected_mode = guiding ? MODE_GUIDE : recording ? MODE_RECORD : MODE_IDLE;
        assert(board_mode == expected_mode);
        if (board_ms == 10000) current_session = 0;
        if (board_ms == 10120) current_session = 2;
        if (board_ms == 5000 || board_ms == 20000 ||
            board_ms == 25000 || board_ms == 27000) {
            // Repeated sync of the same profile must neither postpone standby nor wake the microphone.
            const uint8_t sync[] = {WIRE_VERSION, CMD_SET_EMOTION_PROFILE, TOY_CALM, MODE_IDLE,
                                    44, 1, 250, 0, 66, 216, 121};
            assert(queue_command(sync, sizeof(sync), current_session) == ESP_OK);
        }
        if (board_ms == 16200) {
            // The deletion dialog takes ownership of the next held press.
            const uint8_t request[] = {WIRE_VERSION, CMD_DELETE_CLIP, 7, 0, 0, 0, 1, 0, 0, 0};
            assert(queue_command(request, sizeof(request), current_session) == ESP_OK);
        }
        if (board_ms == 28600 || board_ms == 32100) {
            // First command arrives during a physical press. Second is refused before the first frame.
            const uint8_t record[] = {WIRE_VERSION, CMD_RECORD_AUDIO, AUDIO_STORE_MAX_SECONDS, 0};
            assert(queue_command(record, sizeof(record), current_session) == ESP_OK);
        }
        if (board_ms == 29680) {
            const uint8_t stop[] = {WIRE_VERSION, CMD_STOP_RECORDING};
            assert(queue_command(stop, sizeof(stop), current_session) == ESP_OK);
        }
        if (board_ms == 30100 || board_ms == 31000 || board_ms == 31700 || board_ms == 32600) {
            // Stop in idle, start on the press edge, stop normally, then stale stop on a new link.
            const uint8_t command[] = {WIRE_VERSION, board_ms == 31000 ? CMD_START : CMD_STOP};
            assert(queue_command(command, sizeof(command), current_session) == ESP_OK);
            if (board_ms == 32600) ++current_session;
        }
        if (board_ms == 33600) longjmp(board_done, 1);
    } else if (board_scenario == BOARD_LED_STANDBY) {
        if (board_ms == BOARD_LED_SLEEP_AT - 200) {
            // A late poll moves the periodic BLE report away from the standby boundary.
            board_ms += 20;
            *wake += period;
        }
        if (tick == BOARD_LED_SLEEP_AT || tick == BOARD_LED_WAKE_AT || tick == BOARD_LED_GUIDE_AT) {
            assert(board_led_state_at[0] == tick && board_led_state_at[1] == tick);
        }
        if (tick == BOARD_LED_GUIDE_AT) longjmp(board_done, 1);
    } else if (board_scenario == BOARD_HOLD_BOUNDARY) {
        const uint32_t hold_deadline = board_starts_guiding ? 2020 : 1020;
        if (board_skips_hold_deadline && board_ms == hold_deadline) {
            // Model a late app poll while the button is held.
            board_ms += 20;
            *wake += period;
        }
        if (!board_starts_guiding) {
            assert(board_recording == (tick >= hold_deadline + (board_skips_hold_deadline ? 20 : 0) && tick < 4200));
        }
        if (board_ms == 4260) longjmp(board_done, 1);
    } else if (board_scenario == BOARD_FEED) {
        if (board_ms == 1020) {
            assert(enqueue_feed(CMD_FEED_APPLY, 80, TOY_HAPPY) == ESP_OK);
        }
        if (board_ms == 1040) longjmp(board_done, 1);
    } else if (board_scenario == BOARD_RECORD_END) {
        if (board_ms == 200) {
            const uint8_t start[] = {WIRE_VERSION, CMD_START};
            assert(queue_command(start, sizeof(start), current_session) == ESP_OK);
            board_recording = false;
        }
        if (board_ms == board_next_guide_at + 20) longjmp(board_done, 1);
    } else if (board_scenario == BOARD_SHORT_RECORD) {
        if (board_ms == 3120) {
            // Between app polls the worker either captured one packet before stopping or failed to capture.
            board_capture_sequence += board_short_capture_succeeded;
            board_recording = false;
        }
        if (board_ms == 3700) longjmp(board_done, 1);
    } else if (board_scenario == BOARD_RECORD_OFFLINE) {
        if (board_ms == 220) {
            assert(board_recording && (extended_audio_wire[1] & 2));
            assert(board_mic_flags == WIRE_MIC_BOARD_CAPTURE_SUPPORTED);
            ++board_capture_sequence;
        }
        if (board_ms == 240) {
            assert(board_recording && (board_flags & 32) && (extended_audio_wire[1] & 2));
            assert(board_mic_flags == (WIRE_MIC_BOARD_CAPTURE_SUPPORTED | WIRE_MIC_BOARD_CAPTURING));
            const uint8_t stop[] = {WIRE_VERSION, CMD_STOP_RECORDING};
            assert(queue_command(stop, sizeof(stop), current_session) == ESP_OK);
            current_session = 0;
        }
        if (board_ms == 980) {
            assert(current_session == 0 && board_recording && (board_flags & 32));
            board_recording = false;
            board_saved_clip = 42;
        }
        if (board_ms == 1100) {
            assert(current_session == 0 && !(extended_audio_wire[1] & 6));
            assert(read_u16(extended_audio_wire + 2) == 1 && read_u32(extended_audio_wire + 8) == 42);
            assert(board_mic_flags == WIRE_MIC_BOARD_CAPTURE_SUPPORTED);
            current_session = 92;
        }
        if (board_ms == 1220) longjmp(board_done, 1);
    } else if (board_scenario == BOARD_SHUTDOWN) {
        assert(board_ms <= 14000 && "The last cycle must park before its next delay");
    } else {
        if ((board_scenario != BOARD_NOSE_STOP && board_ms == 14000) ||
            (board_scenario != BOARD_BLE_STOP_DISCONNECT && board_ms == 14020)) {
            const uint8_t stop[] = {WIRE_VERSION, CMD_STOP};
            assert(queue_command(stop, sizeof(stop), current_session) == ESP_OK);
        }
        const uint32_t finish_at = board_scenario == BOARD_MIXED_STOP ? 14500 :
                                   board_scenario == BOARD_BLE_STOP_AND_NOSE ? 14420 : 14400;
        if (board_ms == finish_at) longjmp(board_done, 1);
    }
}

bsp_inputs_t bsp_read_inputs(uint32_t now)
{
    assert(board_running && now == board_ms);
    if (board_scenario == BOARD_IDLE_SLEEP) return (bsp_inputs_t){0};
    if (CANTEEN_V12) {
        const bool press = now == 20 || now == 2500 || now == 5000 || now == 5400;
        return (bsp_inputs_t){ .nose_pressed = press, .nose_down = now - 20 < 80 || now - 2500 < 1700 ||
                               now - 5000 < 80 || now - 5400 < 80 };
    }
    if (TOY_V7_CONTROLS) {
        if ((now >= 13300 && now < 15480) || (now >= 16000 && now < 16240) ||
            (now >= 28500 && now < 28750)) {
            return (bsp_inputs_t){.nose_pressed = now == 13300 || now == 16000 || now == 28500, .nose_down = true};
        }
        const uint32_t taps[] = {10100, 13000, 31000, 32500};
        for (size_t i = 0; i < sizeof(taps) / sizeof(*taps); ++i) {
            if (now - taps[i] < 80) {
                return (bsp_inputs_t){.nose_pressed = now == taps[i], .nose_down = true};
            }
        }
        return (bsp_inputs_t){.nose_pressed = now == 16300, .nose_down = now >= 16300 && now < 18300};
    }
    if (board_scenario == BOARD_LED_STANDBY) {
        return (bsp_inputs_t){.nose_pressed = now == BOARD_LED_WAKE_AT,
                             .nose_down = now >= BOARD_LED_WAKE_AT && now < BOARD_LED_GUIDE_AT};
    }
    if (board_scenario == BOARD_SHUTDOWN && now == 14000) {
        // Let the independent restart task request a stop while this observation is in progress.
        atomic_store(&toy_restart_state, TOY_RESTART_REQUESTED);
    }
    if (board_scenario == BOARD_FEED) {
        return (bsp_inputs_t){ .nose_pressed = now == 20, .nose_down = now >= 20 && now < 1060 };
    }
    if (board_scenario == BOARD_HOLD_BOUNDARY) {
        return (bsp_inputs_t){ .nose_pressed = now == 20, .nose_down = now >= 20 && now < 4200 };
    }
    if (board_scenario == BOARD_RECORD_END) {
        const uint32_t held_at = board_record_end_edge ? 200 : 120;
        return (bsp_inputs_t){ .nose_pressed = now == held_at || (board_record_end_edge && now == 620),
                               .nose_down = (now >= held_at && now < 400) ||
                                            (board_record_end_edge && now >= 620 && now < board_next_guide_at) };
    }
    if (board_scenario == BOARD_SHORT_RECORD) {
        return (bsp_inputs_t){ .nose_pressed = now == 20 || now == 1060 || now == 1100,
                               .nose_down = (now >= 20 && now < 1040) || now == 1060 ||
                                            (now >= 1100 && now < 3160) };
    }
    if (board_scenario == BOARD_RECORD_OFFLINE) return (bsp_inputs_t){0};
    if (now == 14000 && board_scenario != BOARD_SHUTDOWN) {
        assert(++board_readings_at_deadline == 1);
        if (board_scenario == BOARD_BLE_STOP_DISCONNECT) current_session = 0;
    }
    if (board_scenario == BOARD_BLE_STOP_AND_NOSE) {
        return (bsp_inputs_t){ .nose_pressed = now == 14000, .nose_down = now >= 14000 && now < 14100,
                               .airflow_unavailable = true,
                               .pressure_pa = now < 13500 ? 5 : now < 14000 ? 35 : 40,
                               .pressure_sample_ms = now, .pressure_available = true, .battery = 82 };
    }
    const bool nose_stop = board_scenario == BOARD_NOSE_STOP && now == 12000;
    const bool nose_stop_down = board_scenario == BOARD_NOSE_STOP && now >= 12000 && now < 14200;
    const bool mixed_press = board_scenario == BOARD_MIXED_STOP && (now == 13780 || now == 14460);
    const bool mixed_down = board_scenario == BOARD_MIXED_STOP &&
                            ((now >= 13780 && now < 14440) || (now >= 14460 && now < 14480));
    return (bsp_inputs_t){ .nose_pressed = nose_stop || mixed_press, .nose_down = nose_stop_down || mixed_down,
                            .airflow_active = now >= (board_scenario == BOARD_SHUTDOWN ? 13400 : 13500) &&
                                              now <= 14000, .battery = 82 };
}

static bool board_led_awake(void)
{
    return board_ms < BOARD_LED_SLEEP_AT || board_ms >= BOARD_LED_WAKE_AT;
}

void bsp_write_outputs(const bsp_outputs_t *outputs)
{
    assert(board_running && outputs);
    if (CANTEEN_V12) {
        if (board_ms == 3600) assert(outputs->brightness == 10);
        if (board_ms == 4700 || board_ms == 6000) assert(!outputs->brightness);
        return;
    }
    if (TOY_V7_CONTROLS) {
        if ((board_ms >= 14310 && board_ms < 15490) || (board_ms >= 28610 && board_ms < 29690)) {
            assert(outputs->red == 255 && outputs->green == 255 && outputs->blue == 255);
            if (board_ms == 15310) assert(outputs->brightness == 60);
        } else {
            assert(outputs->red == 66 && outputs->green == 216 && outputs->blue == 121);
            if (board_ms < 12180 || board_ms >= 13080) {
                assert(outputs->brightness == (pocket_mic_standby ? 5 : 20));
            }
        }
        const uint32_t pulses[] = {14310, 15490, 15670, 28610, 29690, 29870};
        bool motor = false;
        for (size_t i = 0; i < sizeof(pulses) / sizeof(*pulses); ++i) {
            motor |= board_ms - pulses[i] < 100;
        }
        assert(outputs->motor == motor);
        return;
    }
    if (board_scenario == BOARD_LED_STANDBY) {
        assert(outputs->brightness == 0);
        assert(outputs->halo == (board_led_awake() ? 30 : 0));
        return;
    }
    if (board_scenario == BOARD_RECORD_END && board_ms) {
        const bool expected = board_ms < 100 || (board_ms >= 200 && board_ms < 300) ||
                              (board_ms >= 380 && board_ms < 480);
        assert(outputs->motor == expected);
        if (board_ms < 200) {
            static const uint8_t brightness[] = {2, 7, 13, 16, 18, 18, 17, 17, 16, 14};
            assert(outputs->brightness == brightness[board_ms / 20] && outputs->halo == 100);
            assert(outputs->red == 66 && outputs->green == 216 && outputs->blue == 121);
        }
    }
    if (board_scenario == BOARD_SHORT_RECORD) {
        const bool expected = board_short_capture_succeeded &&
            ((board_ms >= 3120 && board_ms < 3220) || (board_ms >= 3300 && board_ms < 3400) ||
             (board_ms >= 3480 && board_ms < 3580));
        assert(outputs->motor == expected);
        assert(outputs->red == 66 && outputs->green == 216 && outputs->blue == 121);
    }
    if (board_scenario == BOARD_NOSE_STOP && board_ms >= 13600) {
        const uint32_t expected = board_ms >= 14000 ? 0 : (14000 - board_ms) * 100 / 6000;
        assert(outputs->brightness == expected);
    }
    if (board_scenario != BOARD_FEED && board_ms >= 14000) {
        assert(outputs->motor == (board_ms < 14100 || (board_ms >= 14180 && board_ms < 14280)));
    }
    if (board_scenario == BOARD_SHUTDOWN && board_shutdown_after_output_at && board_ms == 13980) {
        // The restart can arrive after this tick used its sample, when the exhale ends between polls.
        board_ms = board_shutdown_after_output_at;
        atomic_store(&toy_restart_state, TOY_RESTART_REQUESTED);
    }
}
bsp_diagnostics_t bsp_read_diagnostics(void)
{
    if (checking_microphone) {
        assert(publishing_microphone && "Startup checks must use cached diagnostics");
        return microphone_diagnostics;
    }
    assert(board_running);
    return (bsp_diagnostics_t){0};
}
bsp_peripherals_t bsp_read_peripherals(void) { assert(board_running); return (bsp_peripherals_t){0}; }
bool bsp_mic_in_standby(void) { assert(board_running); return pocket_mic_standby; }
void bsp_set_standby(bool standby)
{
    if (TOY_V7_CONTROLS) {
        assert(board_running && standby != pocket_mic_standby);
        if (board_scenario == BOARD_IDLE_SLEEP) {
            pocket_mic_standby = standby;
            return;
        }
        const uint32_t transitions[] = {10000, 10100, 26300, 28500};
        assert(board_led_standby_changes < 4 && board_ms == transitions[board_led_standby_changes]);
        pocket_mic_standby = standby;
        ++board_led_standby_changes;
        return;
    }
    assert(board_running && board_scenario == BOARD_LED_STANDBY);
    assert(board_led_standby_changes == (standby ? 0 : 1));
    assert(board_ms == (standby ? BOARD_LED_SLEEP_AT : BOARD_LED_WAKE_AT));
    ++board_led_standby_changes;
}

uint8_t bsp_led_count(void) { return led_pixels; }

led_settings_t led_settings_default(void)
{
    return (led_settings_t){.layout = BSP_LIGHT_UNIFORM, .scale = 100, .halo = 30};
}

bool led_settings_valid(const led_settings_t *settings)
{
    return settings->layout <= BSP_LIGHT_GRID && settings->scale <= 100 &&
           settings->halo >= 1 && settings->halo <= 100 && settings->origin < led_pixels;
}

esp_err_t led_settings_load(led_settings_t *settings)
{
    assert(led_pixels == 9);
    *settings = led_nvs_present ? led_nvs : led_settings_default();
    return led_nvs_present ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t led_settings_save(const led_settings_t *settings)
{
    assert(archive_capture_held && led_update_held && led_settings_valid(settings));
    ++led_save_attempts;
    if (led_save_result == ESP_OK) {
        led_nvs = *settings;
        led_nvs_present = true;
    }
    return led_save_result;
}

void led_settings_apply(const led_settings_t *settings) { led_applied = *settings; }
void led_settings_render(const led_settings_t *settings, bsp_outputs_t *output) { abort(); }

static uint8_t prefs_wire[16];
static unsigned saves, discoveries;
esp_err_t preferences_load(toy_settings_t *settings) { return ESP_ERR_NOT_FOUND; }
esp_err_t preferences_save(const toy_settings_t *settings)
{
    assert(archive_capture_held && led_update_held);
    ++saves;
    return led_save_result;
}
void connectivity_ble_request_discovery(void) { ++discoveries; }
void audio_store_set_live_sink(audio_store_live_sink_t sink) { assert(sink == connectivity_ble_offer_audio); }
void connectivity_ble_offer_audio(uint32_t id, uint32_t offset, const uint8_t *data, size_t length) { abort(); }
esp_err_t audio_store_init(void) { assert(checking_startup); return ESP_OK; }
audio_store_status_t audio_store_status(void)
{
    assert(board_running);
    return (audio_store_status_t){ .ready = true, .recording = board_recording,
                                  .free_bytes = TOY_V7_CONTROLS ? 512 * 1024 : 0,
                                  .capturing = board_recording && (TOY_V7_CONTROLS || board_scenario == BOARD_RECORD_END ||
                                      (board_scenario == BOARD_RECORD_OFFLINE && board_ms >= 220)),
                                  .capture_level = board_recording && board_scenario == BOARD_RECORD_END &&
                                      board_ms < 60 ? 1536 : 0,
                                  .capture_sequence = board_capture_sequence,
                                  .count = board_scenario == BOARD_RECORD_OFFLINE && board_saved_clip != 0,
                                  .latest_id = board_scenario == BOARD_RECORD_OFFLINE ? board_saved_clip : 0 };
}
esp_err_t audio_store_list(unsigned skip, audio_store_clip_t *clips, size_t max, size_t *count) { abort(); }
esp_err_t audio_store_list_after(uint32_t after_id, audio_store_clip_t *clips, size_t max, size_t *count)
{
    assert(after_id == UINT32_C(0x12345678));
    assert(max <= CONNECTIVITY_BLE_TRANSFER_MAX / 8);
    *count = max ? 1 : 0;
    if (*count) clips[0] = (audio_store_clip_t){ .id = UINT32_C(0x12345679), .bytes = 0x1357 };
    return ESP_OK;
}
esp_err_t audio_store_read(uint32_t id, uint32_t offset, uint8_t *data, size_t capacity, size_t *count) { abort(); }
esp_err_t audio_store_fingerprint(uint32_t id, uint32_t *bytes, uint8_t digest[AUDIO_STORE_SHA256_BYTES])
{
    assert(id == 0x0102);
    if (fingerprint_result != ESP_OK) {
        return fingerprint_result;
    }
    *bytes = 0x0231a5;
    for (size_t i = 0; i < AUDIO_STORE_SHA256_BYTES; ++i) {
        digest[i] = 0x80 + i;
    }
    return ESP_OK;
}
esp_err_t audio_store_metadata(uint32_t id, bool include_color, audio_store_metadata_t *metadata)
{
    assert(id == 42);
    if (include_color) {
        ++metadata_color_reads;
        if (metadata_color_result != ESP_OK) {
            return metadata_color_result;
        }
    }
    *metadata = (audio_store_metadata_t){ .sample_count = BSP_MIC_SAMPLE_RATE, .emotion = TOY_HAPPY,
                                          .has_color = include_color, .rgb = {0, 255, 117} };
    return ESP_OK;
}
esp_err_t audio_store_acknowledge(uint32_t id, uint32_t bytes) { abort(); }
esp_err_t audio_store_delete(uint32_t id)
{
    assert(TOY_V7_CONTROLS && board_ms == 18300 && id == 7);
    return ESP_OK;
}
bool audio_store_reserve_update(void)
{
    assert((led_pixels || board_scenario == BOARD_IDLE_SLEEP) && archive_capture_held && !led_update_held);
    led_update_held = !audio_store_busy;
    return led_update_held;
}
void audio_store_release_update(void)
{
    assert(archive_capture_held && led_update_held);
    led_update_held = false;
}
bool audio_store_reserve_usb_capture(void)
{
    assert(archive_capture_held && !audio_capture_held);
    ++audio_capture_attempts;
    if (audio_store_busy) {
        return false;
    }
    audio_capture_held = true;
    return true;
}
void audio_store_release_usb_capture(void)
{
    assert(archive_capture_held && audio_capture_held);
    audio_capture_held = false;
}

esp_err_t connectivity_ble_start(const char *name, connectivity_ble_control_t command,
                                 connectivity_ble_transfer_t transfer, connectivity_ble_transfer_t replay,
                                 connectivity_ble_transfer_t archive,
                                 connectivity_ble_control_t text)
{
    assert(checking_startup && strcmp(name, "Zhihu-S3") == 0 && command == queue_command);
    assert(transfer == transfer_audio && replay == transfer_breath_history && text == queue_canteen_command);
    const uint8_t archive_request[] = {1, 0, 0, 0, 0, 1, 2, 3, 4};
    uint8_t archive_reply[6];
    size_t size = 0;
    const esp_err_t result = archive(archive_request, sizeof(archive_request), archive_reply, sizeof(archive_reply), &size);
    if (!simulation_available && archive_can_read) {
        assert(result == ESP_OK && size == sizeof(archive_reply) && archive_reply[0] == 1);
    } else {
        assert(result == ESP_ERR_INVALID_STATE && size == 0);
    }
    return ESP_OK;
}
void connectivity_ble_publish(connectivity_ble_channel_t channel, const uint8_t *packet, size_t length)
{
    if (board_scenario == BOARD_IDLE_SLEEP) {
        if (channel == CONNECTIVITY_BLE_STATE_EXTENDED) {
            assert(packet[1] == TOY_IDLE && packet[8] == (pocket_mic_standby ? 5 : 20));
        }
        return;
    }
#ifdef V12_CONTROL_TRACE
    if (board_running && (channel == CONNECTIVITY_BLE_GUIDE_TIMING || channel == CONNECTIVITY_BLE_STATE_EXTENDED ||
                          channel == CONNECTIVITY_BLE_AUDIO_STATUS_EXTENDED)) {
        printf("V12_BLE %lu %s ", (unsigned long)board_ms,
               channel == CONNECTIVITY_BLE_GUIDE_TIMING ? "001a" :
               channel == CONNECTIVITY_BLE_STATE_EXTENDED ? "0010" : "0013");
        for (size_t i = 0; i < length; ++i) printf("%02x", (unsigned)packet[i]);
        putchar('\n');
    }
#endif
    if (channel == CONNECTIVITY_BLE_GUIDE_TIMING) {
        assert(length == sizeof(timing_wire));
        memcpy(timing_wire, packet, length);
        return;
    }
    if (channel == CONNECTIVITY_BLE_PREFERENCES || channel == CONNECTIVITY_BLE_PALETTE) {
        assert(length == (channel == CONNECTIVITY_BLE_PALETTE ? 16 : 11));
        memcpy(prefs_wire, packet, length);
        return;
    }
    if (channel == CONNECTIVITY_BLE_LED_SETTINGS) {
        assert(led_pixels && length == sizeof(led_wire));
        memcpy(led_wire, packet, length);
        return;
    }
    if (channel == CONNECTIVITY_BLE_MIC_FAULTS) {
        assert(length == WIRE_MIC_FAULTS_LEN && packet[0] == WIRE_VERSION);
        board_mic_flags = packet[1];
    }
    if (collect_delete_status) {
        assert(channel == CONNECTIVITY_BLE_AUDIO_DELETE && length == sizeof(delete_wire));
        memcpy(delete_wire, packet, length);
        return;
    }
    if (board_running && TOY_V7_CONTROLS && channel == CONNECTIVITY_BLE_AUDIO_STATUS_EXTENDED) {
        if (board_ms == 14300 || board_ms == 15480 || board_ms == 28600 || board_ms == 29680) {
            assert((bool)(packet[1] & 2) == board_recording);
            ++pocket_record_edges;
        }
        if (board_ms == 32100) {
            assert(read_u32(packet + 12) == ESP_ERR_INVALID_STATE);
            pocket_refusal_reported = true;
        }
    }
    const bool recording_fixture = board_running && board_scenario == BOARD_RECORD_OFFLINE &&
        (channel == CONNECTIVITY_BLE_AUDIO_STATUS || channel == CONNECTIVITY_BLE_AUDIO_STATUS_EXTENDED);
    if (collect_audio_status || recording_fixture) {
        if (channel == CONNECTIVITY_BLE_AUDIO_STATUS) {
            assert(length == sizeof(audio_wire));
            memcpy(audio_wire, packet, length);
            ++audio_status_updates;
        } else {
            assert(channel == CONNECTIVITY_BLE_AUDIO_STATUS_EXTENDED && length == sizeof(extended_audio_wire));
            memcpy(extended_audio_wire, packet, length);
            ++extended_audio_status_updates;
        }
        return;
    }
    if (checking_microphone) {
        assert(publishing_microphone);
        if (channel == CONNECTIVITY_BLE_DIAGNOSTICS) {
            assert(length == WIRE_DIAGNOSTICS_LEN && packet[0] == 1);
            assert((bool)(packet[1] & 1) == microphone_diagnostics.mic_ready);
            assert(read_u32(packet + 2) == microphone_diagnostics.mic_samples);
            assert(read_u32(packet + 6) == 0 && read_u16(packet + 10) == 0);
        } else {
            assert(channel == CONNECTIVITY_BLE_MIC_FAULTS && length == WIRE_MIC_FAULTS_LEN);
            assert(packet[1] == (WIRE_MIC_BOARD_CAPTURE_SUPPORTED | (microphone_diagnostics.mic_ready ? 1 : 0)));
        }
        return;
    }
    if (channel == CONNECTIVITY_BLE_GUIDE) {
        assert(length == sizeof(guide_wire));
        memcpy(guide_wire, packet, length);
        ++guide_updates;
        return;
    }
    if (checking_startup) {
        if (channel == CONNECTIVITY_BLE_BREATH_OBSERVATION) {
            assert(length == WIRE_BREATH_OBSERVATION_LEN && packet[0] == 1 && packet[1] == 0);
            assert(memcmp(packet + 2, breath_boot_nonce, sizeof(breath_boot_nonce)) == 0 && read_u32(packet + 10) == 0);
        }
        return;
    }
    if (channel == CONNECTIVITY_BLE_FEED_STATUS) {
        assert(length == sizeof(feed_wire));
        memcpy(feed_wire, packet, length);
        ++feed_updates;
        if (board_running && !TOY_V7_CONTROLS && board_scenario == BOARD_FEED) {
            assert(packet[1] == (board_ms == 0 ? FEED_WAITING : FEED_ENDED));
            assert(board_flags == (board_ms == 0 ? 16 : 32));
            assert(board_mode == (board_ms == 0 ? MODE_FEED : MODE_RECORD) && board_mood == TOY_CALM);
        }
        return;
    }
    assert(board_running);
    const bool extended = channel == CONNECTIVITY_BLE_STATE_EXTENDED;
    if (TOY_V7_CONTROLS && extended) {
        assert((bool)(packet[13] & 128) == pocket_mic_standby);
        if (board_ms >= 26300 && board_ms < 28500) {
            assert(board_ms == 26300 + 1000 * pocket_idle_statuses++);
            assert(packet[8] == 5 && !(packet[13] & 1));
        }
    }
    if (board_scenario == BOARD_LED_STANDBY && (channel == CONNECTIVITY_BLE_STATE || extended)) {
        const unsigned offset = extended ? 3 : 0;
        assert(length == WIRE_STATE_LEN + offset && packet[0] == WIRE_VERSION);
        assert(packet[1] == (board_ms == BOARD_LED_GUIDE_AT ? TOY_CALIBRATE : TOY_IDLE));
        assert(packet[5 + offset] == 0 &&
               packet[6 + offset] == (board_led_awake() ? 30 : 0));
        assert(!(packet[10 + offset] & 128)); // The microphone stub never reports standby.
        board_led_state_at[extended] = board_ms;
    }
    if (channel == CONNECTIVITY_BLE_STATE) {
        board_flags = packet[10] & (16 | 32);
        if (board_scenario == BOARD_HOLD_BOUNDARY) {
            if (packet[1] == TOY_CALIBRATE && board_guide_started_at == UINT32_MAX) {
                board_guide_started_at = board_ms;
            } else if (packet[1] == TOY_IDLE && board_guide_started_at != UINT32_MAX && board_guide_stopped_at == UINT32_MAX) {
                board_guide_stopped_at = board_ms;
            }
        }
    }
    if (channel == CONNECTIVITY_BLE_EMOTION_PROFILE) {
        board_mode = packet[2];
        board_mood = packet[1];
        if (board_scenario == BOARD_MIXED_STOP && board_ms >= 14000) {
            assert(board_mode == (board_ms < 14480 ? MODE_IDLE : MODE_GUIDE));
        }
        if (board_scenario == BOARD_RECORD_END && board_ms) {
            if (board_ms < 200) {
                assert(board_mode == MODE_RECORD);
            } else {
                const bool restarted = board_record_end_edge && board_ms >= board_next_guide_at;
                assert(board_mode == (restarted ? MODE_GUIDE : MODE_IDLE));
            }
        }
    }
    if (channel == CONNECTIVITY_BLE_BREATH) {
        assert(board_scenario != BOARD_FEED && board_ms == expected_breath_publication_time() && length == WIRE_BREATH_LEN);
        assert(packet[0] == WIRE_VERSION && packet[1] == 1 && packet[2] == 1);
        assert((int16_t)read_u16(packet + 3) == expected_peak() && packet[5] == 82);
        const bool continues_guide = (board_scenario == BOARD_SHUTDOWN && !board_shutdown_after_output_at) ||
                                     board_scenario == BOARD_BLE_STOP_DISCONNECT;
        assert(packet[6] == (continues_guide ? TOY_INHALE : TOY_IDLE) && read_u16(packet + 7) == 1);
        ++board_breath_reports;
    }
    if (channel == CONNECTIVITY_BLE_BREATH_OBSERVATION) {
        assert(board_scenario != BOARD_FEED && board_ms == expected_breath_publication_time() &&
               length == WIRE_BREATH_OBSERVATION_LEN);
        assert(packet[0] == WIRE_VERSION && packet[1] == breath_observation_flags(true, TOY_GUIDE_426));
        assert(read_u32(packet + 10) == 1);
        ++board_observations;
    }
}

static void check_audio_status_wire(void)
{
    audio_store_status_t status = {
        .ready = true, .count = 0x0123, .free_bytes = 0x00034567, .latest_id = 0x23456789, .last_error = ESP_FAIL,
    };
    const uint8_t legacy_prefix[] = {1, 0x79, 0x23, 0x01, 0x67, 0x45, 0x03, 0x00, 0x89, 0x67, 0x45, 0x23};
    const struct {
        audio_store_mode_t mode;
        uint8_t flag;
    } cases[] = {
        {AUDIO_STORE_NORMAL, 0}, {AUDIO_STORE_RECOVERY_READ_ONLY, 8}, {AUDIO_STORE_RECLAIM_ONLY, 16},
        {AUDIO_STORE_RECLAIM_PUBLISHING, 24}, {AUDIO_STORE_SEQUENCE_PROTECTED, 64},
        {AUDIO_STORE_IDS_EXHAUSTED, 72}, {AUDIO_STORE_OTA_RESERVED, 80},
    };
    collect_audio_status = true;
    record_request_error = ESP_ERR_INVALID_STATE;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        status.mode = cases[i].mode;
        status.protection_error = ESP_ERR_NO_MEM;
        status.reclaim_before_id = 0x89abcdef;
        publish_audio_status(&status);
        assert(audio_status_updates == 1 && extended_audio_status_updates == i + 1);
        assert(memcmp(audio_wire, legacy_prefix, sizeof(legacy_prefix)) == 0);
        assert(read_u32(audio_wire + 12) == ESP_ERR_INVALID_STATE);
        assert(extended_audio_wire[0] == 1 && extended_audio_wire[1] == (0x21 | cases[i].flag));
        assert(memcmp(extended_audio_wire + 2, audio_wire + 2, 10) == 0);
        assert(read_u32(extended_audio_wire + 12) == (i ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_STATE));
        assert(read_u32(extended_audio_wire + 16) == (status.mode == AUDIO_STORE_RECLAIM_ONLY ? 0x89abcdefu : 0));
    }

    const unsigned extended_updates = extended_audio_status_updates;
    publish_audio_status(&status);
    assert(audio_status_updates == 1 && extended_audio_status_updates == extended_updates);
    record_status_dirty = true;
    publish_audio_status(&status);
    assert(!record_status_dirty && audio_status_updates == 2 && extended_audio_status_updates == extended_updates + 1);

    status.mode = AUDIO_STORE_NORMAL;
    status.recording = status.stopping = true;
    simulation_available = true;
    publish_audio_status(&status);
    assert(audio_wire[1] == 0x5f && extended_audio_wire[1] == 7);
    status.recording = status.stopping = false;
    status.usb_capture = true;
    publish_audio_status(&status);
    assert(audio_wire[1] == 0xd9 && extended_audio_wire[1] == 0x81);
    simulation_available = false;
    record_request_error = ESP_OK;
    collect_audio_status = false;
}

static bool dispatch(toy_t *toy, uint32_t now, uint8_t *last_mode)
{
    assert(queued);
    queued = false;
    stop_breath_t stopped = {0};
    input_poll_t poll = {0};
    return handle_command(toy, &pending, now, last_mode, &poll, &stopped, toy->phase == TOY_IDLE && !toy->recording);
}

static void expect_feed(feed_status_t status, uint32_t token)
{
    publish_feed_status();
    assert(feed_wire[0] == 1 && feed_wire[1] == status && read_u32(feed_wire + 2) == token);
}

static void check_finite_guide_wire(void)
{
    toy_t toy;
    uint8_t mode = MODE_IDLE;
    const bsp_inputs_t quiet = {0};
    const uint8_t start[] = {1, 21, TOY_GUIDE_46};
    const uint8_t bad_preset[] = {1, 21, TOY_GUIDE_COUNT};
    toy_init(&toy, 0);
    publish_guide(NULL);
    assert(memcmp(guide_wire, (uint8_t[]){1, 0x87, UINT8_MAX}, sizeof(guide_wire)) == 0);

    ++current_session;
    assert(queue_command(start, sizeof(start) - 1, current_session) == ESP_ERR_INVALID_ARG);
    assert(queue_command(bad_preset, sizeof(bad_preset), current_session) == ESP_ERR_INVALID_ARG);
    assert(queue_command(start, sizeof(start), current_session) == ESP_OK);
    ++current_session;
    assert(!dispatch(&toy, 0, &mode) && toy.phase == TOY_IDLE);
    assert(queue_command(start, sizeof(start), current_session) == ESP_OK);
    assert(dispatch(&toy, 0, &mode) && toy.phase == TOY_CALIBRATE);
    publish_guide(&toy);
    assert(memcmp(guide_wire, (uint8_t[]){1, 0xc7, TOY_GUIDE_46}, sizeof(guide_wire)) == 0);
    publish_guide_timing(&toy, 0);
    assert(!memcmp(timing_wire, (uint8_t[]){1, 3, 4, 0, 6, 0, 0, 0}, 8));

    const unsigned running_updates = guide_updates;
    current_session = 0;
    for (uint32_t now = 20; now <= 32000; now += 20) {
        assert(toy_step(&toy, &quiet, now, NULL) == (now == 12000 || now == 22000 || now == 32000));
        publish_guide(&toy);
    }
    assert(toy.phase == TOY_COMPLETE && guide_updates == running_updates + 1);
    assert(memcmp(guide_wire, (uint8_t[]){1, 0x87, UINT8_MAX}, sizeof(guide_wire)) == 0);
    assert(!toy_step(&toy, &quiet, 35000, NULL) && toy.phase == TOY_IDLE);
    publish_guide(&toy);
    assert(guide_updates == running_updates + 1);
}

static void check_emotion_during_disconnected_guide(void)
{
    toy_t toy;
    uint8_t mode = MODE_IDLE;
    const bsp_inputs_t quiet = {0};
    const uint8_t start[] = {WIRE_VERSION, CMD_START};
    const uint8_t change[] = "EMOTION:1";
    toy_init(&toy, 0);
    ++current_session;
    assert(queue_command(start, sizeof(start), current_session) == ESP_OK);
    assert(dispatch(&toy, 0, &mode) && toy.phase == TOY_CALIBRATE);
    assert(!toy_step(&toy, &quiet, 2000, NULL) && toy.phase == TOY_INHALE);

    assert(queue_canteen_command(change, sizeof(change) - 1, current_session) == ESP_OK);
    assert(dispatch(&toy, 2020, &mode) && toy.emotion == TOY_HAPPY && toy.phase == TOY_INHALE);
    const bsp_outputs_t changed = toy_outputs(&toy, 3020);
    assert(changed.red == 255 && changed.green == 105 && changed.blue == 166);

    current_session = 0;
    toy_breath_t breath = {0};
    for (uint32_t now = 3020; now <= 16020; now += 20) {
        assert(toy_step(&toy, &quiet, now, &breath) == (now == 14000));
    }
    assert(breath.count == 1 && breath.completed_at == 14000 && breath.preset == TOY_GUIDE_426);
    ++current_session;
    assert(toy.phase == TOY_INHALE && toy.emotion == TOY_HAPPY && toy.guide_mode == GUIDE_CONTINUOUS);
    const bsp_outputs_t after = toy_outputs(&toy, 16020);
    assert(after.red == changed.red && after.green == changed.green && after.blue == changed.blue);
}

static void check_emotion_profile_commands(void)
{
    toy_t toy;
    uint8_t mode = MODE_IDLE;
    const bsp_inputs_t quiet = {0};
    const uint8_t legacy[] = {WIRE_VERSION, CMD_SYNC, TOY_CALM, MODE_GUIDE, 42, 0, 64, 0, 10, 20, 30};
    const uint8_t profile[] = {WIRE_VERSION, CMD_SET_EMOTION_PROFILE, TOY_CALM, MODE_RECORD, 100, 0, 90, 0, 31, 113, 224};
    const uint8_t calm[] = "EMOTION:2";
    toy_init(&toy, 0);
    ++current_session;

    assert(queue_command(legacy, sizeof(legacy), current_session) == ESP_OK);
    assert(dispatch(&toy, 0, &mode) && mode == MODE_GUIDE && toy.phase == TOY_CALIBRATE);
    assert(toy.valence == 42 && toy.arousal == 64);
    assert(!toy_step(&toy, &quiet, 2000, NULL) && toy.phase == TOY_INHALE);
    bsp_outputs_t output = toy_outputs(&toy, 2000);
    assert(output.red == 10 && output.green == 20 && output.blue == 30);

    assert(queue_command(profile, sizeof(profile), current_session) == ESP_OK);
    assert(dispatch(&toy, 2020, &mode) && mode == MODE_GUIDE && !toy.recording && toy.phase == TOY_INHALE);
    assert(toy.valence == 100 && toy.arousal == 90);
    assert(!toy_step(&toy, &quiet, 3020, NULL));
    output = toy_outputs(&toy, 3020);
    assert(output.red == 31 && output.green == 113 && output.blue == 224);

    assert(queue_canteen_command(calm, sizeof(calm) - 1, current_session) == ESP_OK);
    assert(dispatch(&toy, 3020, &mode) && toy.emotion == TOY_CALM);
    assert(toy.valence == 300 && toy.arousal == 250 && toy.haptic_count == 0);
    output = toy_outputs(&toy, 4020);
    assert(output.red == 66 && output.green == 216 && output.blue == 121);
}

static void check_feed_transactions(void)
{
    toy_t toy;
    toy_init(&toy, 300);
    uint8_t last_mode = MODE_IDLE;
    const uint32_t first = 0x11223344, second = 0x55667788;
    const uint8_t wait[] = "WAIT", emotion[] = "EMOTION:1", cancel[] = "CANCEL";

    expect_feed(FEED_IDLE, 0);
    assert(enqueue_feed(CMD_FEED_START, 0, 0) == ESP_ERR_INVALID_ARG && !queued);
    assert(enqueue_feed(CMD_FEED_APPLY, first, TOY_EMOTION_COUNT) == ESP_ERR_INVALID_ARG && !queued);
    assert(enqueue_feed(CMD_FEED_START, first, 0) == ESP_OK && dispatch(&toy, 320, &last_mode));
    expect_feed(FEED_WAITING, first);
    assert(feed_wire[2] == 0x44 && feed_wire[5] == 0x11);
    const unsigned waiting_updates = feed_updates;
    assert(enqueue_feed(CMD_FEED_START, first, 0) == ESP_OK && !dispatch(&toy, 340, &last_mode));
    assert(enqueue_feed(CMD_FEED_START, second, 0) == ESP_OK && !dispatch(&toy, 360, &last_mode));
    assert(enqueue_feed(CMD_FEED_APPLY, second, TOY_HAPPY) == ESP_OK && !dispatch(&toy, 380, &last_mode));
    assert(enqueue_feed(CMD_FEED_CANCEL, second, 0) == ESP_OK && !dispatch(&toy, 400, &last_mode));
    assert(queue_canteen_command(wait, sizeof(wait) - 1, current_session) == ESP_OK);
    assert(!dispatch(&toy, 420, &last_mode));
    assert(queue_canteen_command(cancel, sizeof(cancel) - 1, current_session) == ESP_OK);
    assert(!dispatch(&toy, 440, &last_mode));
    assert(toy.feed_wait_at == 320 && toy.emotion == TOY_CALM);
    expect_feed(FEED_WAITING, first);
    assert(feed_updates == waiting_updates);

    assert(queue_canteen_command(emotion, sizeof(emotion) - 1, current_session) == ESP_OK);
    assert(dispatch(&toy, 460, &last_mode) && toy.emotion == TOY_HAPPY && toy.feed_waiting);
    assert(enqueue_feed(CMD_FEED_APPLY, first, TOY_ANXIOUS) == ESP_OK && dispatch(&toy, 480, &last_mode));
    expect_feed(FEED_APPLIED, first);
    assert(toy.emotion == TOY_ANXIOUS && !toy.feed_waiting);
    assert(enqueue_feed(CMD_FEED_APPLY, first, TOY_CALM) == ESP_OK && !dispatch(&toy, 500, &last_mode));
    assert(toy.emotion == TOY_ANXIOUS);

    assert(enqueue_feed(CMD_FEED_START, second, 0) == ESP_OK && dispatch(&toy, 520, &last_mode));
    assert(enqueue_feed(CMD_FEED_CANCEL, first, 0) == ESP_OK && !dispatch(&toy, 540, &last_mode));
    expect_feed(FEED_WAITING, second);
    assert(enqueue_feed(CMD_FEED_CANCEL, second, 0) == ESP_OK && dispatch(&toy, 560, &last_mode));
    expect_feed(FEED_ENDED, second);
    assert(!toy.feed_waiting);
    assert(enqueue_feed(CMD_FEED_START, first, 0) == ESP_OK && !dispatch(&toy, 580, &last_mode));
    expect_feed(FEED_ENDED, second);

    toy_set_recording(&toy, true, true, 600);
    assert(enqueue_feed(CMD_FEED_START, 30, 0) == ESP_OK && !dispatch(&toy, 620, &last_mode));
    expect_feed(FEED_REJECTED_BUSY, 30);
    assert(queue_canteen_command(wait, sizeof(wait) - 1, current_session) == ESP_OK);
    assert(!dispatch(&toy, 640, &last_mode) && !toy.feed_waiting);
    assert(queue_canteen_command(emotion, sizeof(emotion) - 1, current_session) == ESP_OK);
    assert(dispatch(&toy, 660, &last_mode) && toy.emotion == TOY_HAPPY);
    toy_set_recording(&toy, false, false, 680);
    assert(enqueue_feed(CMD_FEED_START, 30, 0) == ESP_OK && !dispatch(&toy, 700, &last_mode));
    expect_feed(FEED_REJECTED_BUSY, 30);

    const uint32_t before_wrap = UINT32_MAX - 5000;
    assert(enqueue_feed(CMD_FEED_START, 40, 0) == ESP_OK && dispatch(&toy, before_wrap, &last_mode));
    refresh_feed_transaction(&toy, before_wrap + 14999, current_session);
    expect_feed(FEED_WAITING, 40);
    assert(enqueue_feed(CMD_FEED_APPLY, 40, TOY_CALM) == ESP_OK);
    assert(!dispatch(&toy, before_wrap + 15000, &last_mode));
    expect_feed(FEED_ENDED, 40);
    assert(toy.emotion == TOY_HAPPY && !toy.feed_waiting);

    assert(enqueue_feed(CMD_FEED_START, 50, 0) == ESP_OK && dispatch(&toy, 10200, &last_mode));
    toy_start(&toy, 10220);
    refresh_feed_transaction(&toy, 10220, current_session);
    expect_feed(FEED_ENDED, 50);
    assert(enqueue_feed(CMD_FEED_START, 60, 0) == ESP_OK && !dispatch(&toy, 10240, &last_mode));
    expect_feed(FEED_REJECTED_BUSY, 60);
    toy_stop(&toy, NULL, 10260, NULL);
    assert(enqueue_feed(CMD_FEED_START, 70, 0) == ESP_OK && dispatch(&toy, 10280, &last_mode));
    assert(enqueue_feed(CMD_FEED_APPLY, 70, TOY_CALM) == ESP_OK);
    current_session = 0;
    refresh_feed_transaction(&toy, 10300, current_session);
    assert(!dispatch(&toy, 10300, &last_mode));
    expect_feed(FEED_ENDED, 70);
    assert(toy.emotion == TOY_HAPPY);
}

static void check_reminder_waits_for_feed(uint8_t resolution)
{
    const uint8_t reminder[] = {WIRE_VERSION, CMD_REMIND};
    const uint32_t token = 100;
    const uint32_t resolved_at = resolution ? 2000 : 15100;
    const bsp_inputs_t quiet = {0};
    toy_t toy;
    uint8_t mode = MODE_IDLE;
    toy_init(&toy, 100);
    ++current_session;
    assert(enqueue_feed(CMD_FEED_START, token, 0) == ESP_OK && dispatch(&toy, 100, &mode));
    expect_feed(FEED_WAITING, token);

    for (uint32_t now = 500; now <= 520; now += 20) {
        const uint8_t waiting_brightness = toy_outputs(&toy, now).brightness;
        assert(queue_command(reminder, sizeof(reminder), current_session) == ESP_OK && dispatch(&toy, now, &mode));
        assert(!toy_step(&toy, &quiet, now, NULL));
        assert(toy.feed_waiting && toy.remind_pending && !toy.reminder);
        const bsp_outputs_t output = toy_outputs(&toy, now);
        assert(output.brightness == waiting_brightness && !output.motor);
        expect_feed(FEED_WAITING, token);
    }
    assert(!toy_step(&toy, &quiet, resolved_at - 1, NULL));
    assert(toy.feed_waiting && toy.remind_pending && !toy.reminder);

    if (resolution) {
        assert(enqueue_feed(resolution, token, TOY_HAPPY) == ESP_OK && dispatch(&toy, resolved_at, &mode));
    }
    assert(!toy_step(&toy, &quiet, resolved_at, NULL));
    refresh_feed_transaction(&toy, resolved_at, current_session);
    const bool applied = resolution == CMD_FEED_APPLY;
    expect_feed(applied ? FEED_APPLIED : FEED_ENDED, token);
    assert(!toy.feed_waiting && toy.emotion == (applied ? TOY_HAPPY : TOY_CALM));

    // Applying the result retains its own pulse and gap before the queued reminder begins.
    const uint32_t reminder_at = resolved_at + (applied ? 280 : 0);
    if (applied) {
        assert(toy.remind_pending && !toy.reminder && toy_outputs(&toy, resolved_at).motor);
        assert(!toy_step(&toy, &quiet, reminder_at - 1, NULL));
        assert(toy.remind_pending && !toy.reminder && !toy_outputs(&toy, reminder_at - 1).motor);
        assert(!toy_step(&toy, &quiet, reminder_at, NULL));
    }
    assert(toy.reminder && !toy.remind_pending && toy.reminder_at == reminder_at);
    assert(toy_outputs(&toy, reminder_at).brightness == 100 && toy_outputs(&toy, reminder_at).motor);
    assert(!toy_step(&toy, &quiet, reminder_at + 4000, NULL));
    assert(!toy.reminder && !toy.remind_pending && !toy_outputs(&toy, reminder_at + 4000).motor);
}

static void check_feed_waits_for_reminder(void)
{
    const uint8_t reminder[] = {WIRE_VERSION, CMD_REMIND};
    const uint8_t legacy_wait[] = "WAIT";
    const uint32_t started_at = UINT32_MAX - 300;
    const bsp_inputs_t quiet = {0};
    toy_t toy;
    uint8_t mode = MODE_IDLE;
    toy_init(&toy, started_at);
    ++current_session;
    assert(queue_command(reminder, sizeof(reminder), current_session) == ESP_OK && dispatch(&toy, started_at, &mode));
    assert(!toy_step(&toy, &quiet, started_at, NULL));
    assert(toy.reminder && toy_outputs(&toy, started_at).motor);

    assert(enqueue_feed(CMD_FEED_START, 101, 0) == ESP_OK && !dispatch(&toy, started_at + 100, &mode));
    expect_feed(FEED_REJECTED_BUSY, 101);
    assert(!toy_step(&toy, &quiet, started_at + 199, NULL));
    assert(toy_outputs(&toy, started_at + 199).motor && !toy.feed_waiting);
    assert(!toy_step(&toy, &quiet, started_at + 200, NULL));
    assert(!toy_outputs(&toy, started_at + 200).motor);

    assert(!toy_step(&toy, &quiet, started_at + 1999, NULL));
    assert(toy_outputs(&toy, started_at + 1999).brightness == 0);
    assert(queue_canteen_command(legacy_wait, sizeof(legacy_wait) - 1, current_session) == ESP_OK);
    assert(!dispatch(&toy, started_at + 2000, &mode));
    assert(!toy_step(&toy, &quiet, started_at + 2000, NULL));
    assert(toy.reminder && !toy.feed_waiting && toy_outputs(&toy, started_at + 2000).brightness == 100);
    assert(!toy_step(&toy, &quiet, started_at + 3999, NULL));
    assert(toy.reminder && toy_outputs(&toy, started_at + 3999).brightness == 0);

    // A command arriving at the boundary runs before the next toy_step.
    assert(enqueue_feed(CMD_FEED_START, 102, 0) == ESP_OK && dispatch(&toy, started_at + 4000, &mode));
    expect_feed(FEED_WAITING, 102);
    assert(!toy_step(&toy, &quiet, started_at + 4000, NULL));
    assert(!toy.reminder && !toy.remind_pending && toy.feed_waiting);
    const bsp_outputs_t output = toy_outputs(&toy, started_at + 4000);
    assert(output.brightness == 20 && !output.motor);
}

static void check_nose_recording_precedes_queued_feed(void)
{
    current_session = 10;
    board_running = true;
    assert(enqueue_feed(CMD_FEED_START, 80, 0) == ESP_OK);
    const unsigned previous_starts = record_starts;
    const unsigned previous_available_starts = available_record_starts;
    if (setjmp(board_done) == 0) run_toy(&ready_storage);
    assert(board_ms == 1040 && !queued && board_recording && record_starts == previous_starts + 1);
    assert(available_record_starts == previous_available_starts + 1);
    expect_feed(FEED_ENDED, 80);
    assert(board_mood == TOY_CALM && board_mode == MODE_RECORD);
    board_running = false;
}

static void check_guide_stop_reports_breath(board_scenario_t scenario)
{
    board_scenario = scenario;
    ++current_session;
    board_ms = 0;
    board_breath_reports = board_observations = 0;
    board_readings_at_deadline = 0;
    archive_submissions = 0;
    board_recording = false;
    board_running = true;
    breath_archive_writable = true;
    breath_history_init(breath_boot_nonce);
    const uint8_t start[] = {WIRE_VERSION, CMD_START};
    assert(queue_command(start, sizeof(start), current_session) == ESP_OK);
    if (setjmp(board_done) == 0) run_toy(&ready_storage);
    const uint32_t finish_at = scenario == BOARD_MIXED_STOP ? 14500 : scenario == BOARD_BLE_STOP_AND_NOSE ? 14420 : 14400;
    assert(board_ms == finish_at && !queued && !board_recording && board_readings_at_deadline == 1);
    assert(board_mode == ((scenario == BOARD_MIXED_STOP || scenario == BOARD_BLE_STOP_DISCONNECT) ? MODE_GUIDE : MODE_IDLE));
    if (scenario == BOARD_BLE_STOP_AND_NOSE) {
        assert(record_request_error == ESP_ERR_INVALID_STATE);
        record_request_error = ESP_OK;
    }
    assert(board_breath_reports == 1 && board_observations == 1 && archive_submissions == 1);
    const uint8_t request[] = {WIRE_VERSION, 0, 0, 0, 0};
    uint8_t history[25];
    size_t written = 0;
    assert(breath_history_read(board_ms, request, sizeof(request), history, sizeof(history), &written) == ESP_OK);
    assert(written == sizeof(history) && history[1] == 1 && read_u32(history + 14) == 1);
    assert(history[18] == breath_observation_flags(true, TOY_GUIDE_426) && read_u32(history + 21) == board_ms - 14000);
    assert((int16_t)read_u16(history + 19) == expected_peak());
    board_running = false;
}

static void check_stale_stop_leaves_input_unread(void)
{
    toy_t toy;
    toy_init(&toy, 0);
    toy.phase = TOY_EXHALE;
    toy.phase_at = 8000;
    const uint8_t stop[] = {WIRE_VERSION, CMD_STOP};
    assert(queue_command(stop, sizeof(stop), current_session) == ESP_OK);
    ++current_session;
    uint8_t mode = MODE_GUIDE;
    assert(!dispatch(&toy, 14000, &mode) && toy.phase == TOY_EXHALE && toy.count == 0);
}

static void check_delete_request_preflight(void)
{
    toy_t toy;
    toy_init(&toy, 10);
    uint8_t mode = MODE_IDLE;
    uint8_t packet[] = {WIRE_VERSION, CMD_DELETE_CLIP, 7, 0, 0, 0, 0, 0, 0, 0};
    const esp_err_t outcomes[] = {ESP_ERR_INVALID_STATE, ESP_ERR_NOT_ALLOWED, ESP_OK};
    collect_delete_status = true;
    for (unsigned i = 0; i < sizeof(outcomes) / sizeof(outcomes[0]); ++i) {
        const uint32_t token = i + 1;
        delete_check_result = outcomes[i];
        write_u32(packet + 6, token);
        assert(queue_command(packet, sizeof(packet), current_session) == ESP_OK);
        const bool waiting = outcomes[i] == ESP_OK;
        assert(dispatch(&toy, 20 + i, &mode) == waiting);
        publish_clip_delete();
        assert(delete_wire[0] == WIRE_VERSION && delete_wire[1] == (waiting ? CLIP_DELETE_WAITING : CLIP_DELETE_FAILED));
        assert(read_u32(delete_wire + 2) == 7 && read_u32(delete_wire + 6) == token);
        assert(read_u32(delete_wire + 10) == (uint32_t)outcomes[i]);
        assert(delete_checks == i + 1);
    }
    collect_delete_status = false;
    clip_delete = (clip_delete_t){0};
    clip_delete_result = ESP_OK;
}

static void check_usb_capture_guards(void)
{
    archive_write_busy = true;
    assert(!app_reserve_usb_capture());
    assert(audio_capture_attempts == 0 && !archive_capture_held && !audio_capture_held);
    archive_write_busy = false;

    audio_store_busy = true;
    assert(!app_reserve_usb_capture());
    assert(audio_capture_attempts == 1 && !archive_capture_held && !audio_capture_held);
    audio_store_busy = false;

    assert(app_reserve_usb_capture());
    assert(audio_capture_attempts == 2 && archive_capture_held && audio_capture_held);
    app_release_usb_capture();
    assert(!archive_capture_held && !audio_capture_held);
}

static void check_led_command(toy_t *toy, uint8_t action, uint32_t token,
                              led_settings_t settings, uint8_t expected_result)
{
    uint8_t packet[WIRE_LED_COMMAND_LEN] = {WIRE_VERSION, CMD_LED_SETTINGS, action};
    write_u32(packet + 3, token);
    packet[7] = settings.layout;
    packet[8] = settings.scale;
    packet[9] = settings.halo;
    packet[10] = settings.origin;
    uint8_t mode = MODE_IDLE;
    assert(queue_command(packet, sizeof(packet), current_session) == ESP_OK);
    assert(dispatch(toy, 0, &mode) == (expected_result == LED_OK));
    assert(led_wire[0] == WIRE_VERSION && led_wire[1] == 9 && led_wire[3] == expected_result);
    assert(read_u32(led_wire + 4) == token && led_wire[8] == led_applied.layout &&
           led_wire[9] == led_applied.scale && led_wire[10] == led_applied.halo && led_wire[11] == led_applied.origin);
    assert(!archive_capture_held && !led_update_held);
}

static void check_led_settings_commands(void)
{
    toy_t toy;
    toy_init(&toy, 0);
    led_pixels = 9;
    ++current_session;
    initialize_led_settings();
    assert(led_wire[2] == 4 && led_applied.scale == 100);

    const led_settings_t adjusted = {BSP_LIGHT_RING, 45, 55, 6};
    check_led_command(&toy, LED_PREVIEW, 1, adjusted, LED_OK);
    assert(led_wire[2] == 5 && led_applied.scale == 45 && led_save_attempts == 0);
    ++current_session;
    discard_disconnected_led_preview();
    assert(led_wire[2] == 4 && read_u32(led_wire + 4) == 0 && led_applied.scale == 100);

    check_led_command(&toy, LED_PREVIEW, 2, (led_settings_t){BSP_LIGHT_RING, 101, 55, 6}, LED_INVALID);
    archive_write_busy = true;
    check_led_command(&toy, LED_SAVE, 3, adjusted, LED_BUSY);
    archive_write_busy = false;
    audio_store_busy = true;
    check_led_command(&toy, LED_SAVE, 4, adjusted, LED_BUSY);
    audio_store_busy = false;
    assert(led_save_attempts == 0 && led_applied.scale == 100);

    led_save_result = ESP_FAIL;
    check_led_command(&toy, LED_SAVE, 5, adjusted, LED_STORAGE_ERROR);
    assert(led_wire[2] == 4 && !led_nvs_present && led_applied.scale == 100);
    led_save_result = ESP_OK;
    check_led_command(&toy, LED_SAVE, 6, adjusted, LED_OK);
    assert(led_wire[2] == 6 && led_nvs_present && led_applied.scale == 45 && led_save_attempts == 2);
    check_led_command(&toy, LED_SAVE, 7, adjusted, LED_OK);
    assert(led_save_attempts == 2);

    check_led_command(&toy, LED_DEFAULTS, 8, (led_settings_t){0}, LED_OK);
    assert(led_wire[2] == 7 && led_applied.scale == 100);
    check_led_command(&toy, LED_REVERT, 9, (led_settings_t){0}, LED_OK);
    assert(led_wire[2] == 6 && led_applied.scale == 45);
    initialize_led_settings();
    assert(led_wire[2] == 6 && read_u32(led_wire + 4) == 0 && led_applied.scale == 45);
    led_pixels = 0;
}

static void check_archive_startup(void)
{
    checking_startup = true;
    archive_init_result = ESP_ERR_NO_MEM;
    archive_warning_count = 0;
    assert(app_start() == ESP_OK && !breath_archive_writable && !registered_shutdown);
    assert(archive_warning_count == 1);
    archive_can_read = true;
    simulation_available = true;
    assert(app_start() == ESP_OK && !breath_archive_writable && !registered_shutdown);
    assert(archive_starts == 1 && archive_warning_count == 1);
    simulation_available = false;
    assert(app_start() == ESP_OK && !breath_archive_writable && !registered_shutdown);
    assert(archive_starts == 2 && archive_warning_count == 2);
    archive_init_result = ESP_OK;
    assert(app_start() == ESP_OK && breath_archive_writable && registered_shutdown != NULL);
    assert(archive_starts == 3);

    registered_shutdown = NULL;
    fail_toy_task_creation = true;
    assert(app_start() == ESP_ERR_NO_MEM && !registered_shutdown);
    fail_toy_task_creation = false;

    timeout_waiting_for_toy = true;
    shutdown_registered_when_waiting = false;
    assert(app_start() == ESP_ERR_TIMEOUT && breath_archive_writable && shutdown_registered_when_waiting);
    assert(registered_shutdown != NULL);
    timeout_waiting_for_toy = false;

    archive_flush_result = ESP_OK;
    shutdown_ack_at = 2;
    expected_flush_budget = 230;
    registered_shutdown();
    assert(shutdown_yields == 2 && archive_flushes == 1 && archive_warning_count == 2);

    atomic_store(&toy_restart_state, TOY_RUNNING);
    archive_flush_result = ESP_ERR_TIMEOUT;
    shutdown_yields = shutdown_ack_at = 0;
    expected_flush_budget = 210;
    registered_shutdown();
    assert(shutdown_yields == 4 && archive_flushes == 2 && archive_warning_count == 4);
    checking_startup = false;
}

static void check_microphone_startup_case(bool simulated, bool initialized, uint32_t baseline, uint32_t first,
                                         uint32_t second, uint32_t third, esp_err_t expected, uint32_t elapsed)
{
    checking_microphone = true;
    simulation_available = simulated;
    board_ms = 0;
    microphone_publications = 0;
    microphone_diagnostics = (bsp_diagnostics_t){ .mic_ready = initialized, .mic_samples = baseline };
    microphone_counts[0] = first;
    microphone_counts[1] = second;
    microphone_counts[2] = third;
    publish_microphone_diagnostics();
    assert(app_check_startup_microphone() == expected);
    assert(board_ms == elapsed);
    checking_microphone = false;
    simulation_available = false;
}

static void check_microphone_startup(void)
{
#ifdef CONFIG_TOY_BSP_USE_MOCK
    check_microphone_startup_case(true, false, 0, 0, 0, 0, ESP_OK, 0);
#elif defined(CONFIG_TOY_BSP_REQUIRE_MIC_ON_STARTUP)
    check_microphone_startup_case(false, false, 0, 0, 0, 0, ESP_ERR_INVALID_STATE, 0);
    // Fresh DMA frames count even when the original PCM is entirely silent.
    check_microphone_startup_case(false, true, 0, 480, 960, 1440, ESP_OK, 400);
    check_microphone_startup_case(false, true, 480, 480, 960, 1440, ESP_OK, 600);
    check_microphone_startup_case(false, true, UINT32_MAX - 479, 0, 480, 960, ESP_OK, 400);
    // An old nonzero count and a one-off batch do not prove a live sampler.
    check_microphone_startup_case(false, true, 480, 480, 480, 480, ESP_ERR_TIMEOUT, 700);
    check_microphone_startup_case(false, true, 480, 480, 480, 960, ESP_ERR_TIMEOUT, 700);
#else
    check_microphone_startup_case(false, false, 0, 0, 0, 0, ESP_OK, 0);
    check_microphone_startup_case(false, true, 480, 480, 480, 480, ESP_OK, 0);
#endif
}

static void check_restart_finishes_current_breath(uint32_t shutdown_after_output_at)
{
    atomic_store(&toy_restart_state, TOY_RUNNING);
    board_scenario = BOARD_SHUTDOWN;
    board_ms = 0;
    board_shutdown_after_output_at = shutdown_after_output_at;
    ++current_session;
    board_breath_reports = board_observations = archive_submissions = 0;
    board_recording = false;
    board_running = true;
    breath_archive_writable = true;
    breath_history_init(breath_boot_nonce);
    const uint8_t start[] = {WIRE_VERSION, CMD_START};
    assert(queue_command(start, sizeof(start), current_session) == ESP_OK);
    if (setjmp(board_done) == 0) run_toy(&ready_storage);
    assert(atomic_load(&toy_restart_state) == TOY_RESTART_QUIESCED && !queued);
    board_running = false;
}

static void check_nose_press_at_recording_end(bool overlaps_terminal_poll)
{
    board_scenario = BOARD_RECORD_END;
    board_ms = 0;
    ++current_session;
    board_recording = true;
    board_running = true;
    board_record_end_edge = overlaps_terminal_poll;
    board_next_guide_at = overlaps_terminal_poll ? 680 : 620;
    const unsigned previous_starts = record_starts, previous_stops = record_stops;
    if (setjmp(board_done) == 0) run_toy(&ready_storage);
    assert(board_ms == board_next_guide_at + 20 && board_mode == (overlaps_terminal_poll ? MODE_GUIDE : MODE_IDLE));
    assert(!board_recording && !queued);
    assert(record_starts == previous_starts && record_stops == previous_stops);
    board_running = false;
}

static void check_capture_between_polls(bool captured)
{
    board_scenario = BOARD_SHORT_RECORD;
    board_ms = 0;
    board_recording = false;
    board_running = true;
    board_short_capture_succeeded = captured;
    board_capture_sequence = UINT32_MAX;
    const unsigned previous_starts = record_starts, previous_stops = record_stops;
    if (setjmp(board_done) == 0) run_toy(&ready_storage);
    assert(board_ms == 3700 && board_mode == MODE_IDLE && !board_recording);
    assert(record_starts == previous_starts + 1 && record_stops == previous_stops + 1);
    board_running = false;
}

static void check_recording_completes_offline(void)
{
    board_scenario = BOARD_RECORD_OFFLINE;
    board_ms = 0;
    current_session = 91;
    board_recording = false;
    board_saved_clip = 0;
    board_capture_sequence = 0;
    board_running = true;
    const unsigned previous_starts = record_starts, previous_stops = record_stops;
    const uint8_t record[] = {WIRE_VERSION, CMD_RECORD_AUDIO, 10, 0};
    assert(queue_command(record, sizeof(record), current_session) == ESP_OK);
    if (setjmp(board_done) == 0) run_toy(&ready_storage);
    assert(board_ms == 1220 && current_session == 92 && !queued && !board_recording && board_mode == MODE_IDLE);
    assert(record_starts == previous_starts + 1 && record_stops == previous_stops);
    assert(read_u16(audio_wire + 2) == 1 && read_u32(audio_wire + 8) == 42);
    board_running = false;
}

static void check_nose_hold_at_deadline(bool starts_guiding, bool late_poll)
{
    board_scenario = BOARD_HOLD_BOUNDARY;
    board_starts_guiding = starts_guiding;
    board_skips_hold_deadline = late_poll;
    board_guide_started_at = board_guide_stopped_at = UINT32_MAX;
    board_ms = 0;
    ++current_session;
    board_running = true;
    board_recording = false;
    board_breath_reports = board_observations = 0;
    const unsigned previous_starts = record_starts, previous_stops = record_stops;
    if (starts_guiding) {
        const uint8_t start[] = {WIRE_VERSION, CMD_START};
        assert(queue_command(start, sizeof(start), current_session) == ESP_OK);
    }
    if (setjmp(board_done) == 0) run_toy(&ready_storage);

    const uint32_t stop_at = late_poll ? 2040 : 2020;
    assert(board_ms == 4260 && !queued && board_breath_reports == 0 && board_observations == 0);
    assert(board_guide_started_at == (starts_guiding ? 0 : UINT32_MAX));
    assert(board_guide_stopped_at == (starts_guiding ? stop_at : UINT32_MAX));
    assert(!board_recording && board_mode == MODE_IDLE);
    assert(record_starts == previous_starts + !starts_guiding && record_stops == previous_stops + !starts_guiding);
    board_running = false;
}

static void check_idle_led_standby(void)
{
    board_scenario = BOARD_LED_STANDBY;
    board_ms = 0;
    board_led_standby_changes = 0;
    board_led_state_at[0] = board_led_state_at[1] = UINT32_MAX;
    board_recording = false;
    board_running = true;
    if (setjmp(board_done) == 0) run_toy(&ready_storage);
    assert(board_led_standby_changes == 2 && board_mode == MODE_GUIDE);
    board_running = false;
}

static void check_audio_metadata_transfer(void)
{
    const uint8_t legacy[] = {TRANSFER_METADATA, 42, 0, 0, 0};
    const uint8_t color[] = {TRANSFER_METADATA_COLOR, 42, 0, 0, 0};
    const uint8_t expected[] = {0x80, 0xbb, 0, 0, 0x80, 0xbb, 0, 0, TOY_HAPPY, 0, 255, 117};
    uint8_t reply[AUDIO_METADATA_COLOR_LEN];
    size_t count;

    metadata_color_result = ESP_FAIL;
    assert(transfer_audio(legacy, sizeof(legacy), reply, sizeof(reply), &count) == ESP_OK);
    assert(count == AUDIO_METADATA_LEN && memcmp(reply, expected, count) == 0 && !metadata_color_reads);
    count = SIZE_MAX;
    assert(transfer_audio(color, sizeof(color), reply, sizeof(reply), &count) == ESP_FAIL);
    assert(count == SIZE_MAX && metadata_color_reads == 1);

    metadata_color_result = ESP_OK;
    assert(transfer_audio(color, sizeof(color), reply, sizeof(reply), &count) == ESP_OK);
    assert(count == sizeof(expected) && memcmp(reply, expected, count) == 0 && metadata_color_reads == 2);
}

static void check_audio_catalog_transfer(void)
{
    const uint8_t request[] = {8, 0x78, 0x56, 0x34, 0x12};
    uint8_t reply[CONNECTIVITY_BLE_TRANSFER_MAX + 8];
    size_t count = SIZE_MAX;
    assert(transfer_audio(request, sizeof(request), reply, sizeof(reply), &count) == ESP_OK);
    assert(count == 8 && memcmp(reply, (uint8_t[]){0x79, 0x56, 0x34, 0x12, 0x57, 0x13, 0, 0}, count) == 0);
    assert(transfer_audio(request, sizeof(request), reply, 7, &count) == ESP_OK && count == 0);
    assert(transfer_audio(request, sizeof(request) - 1, reply, sizeof(reply), &count) == ESP_ERR_INVALID_ARG);
}

static void check_audio_fingerprint_transfer(void)
{
    const uint8_t request[] = {7, 0x02, 0x01, 0, 0};
    const uint8_t header[] = {1, 0x02, 0x01, 0, 0, 0xa5, 0x31, 0x02, 0};
    uint8_t reply[41];
    size_t count = SIZE_MAX;

    fingerprint_result = ESP_OK;
    assert(transfer_audio(request, sizeof(request), reply, sizeof(reply) - 1, &count) == ESP_ERR_INVALID_SIZE);
    assert(count == SIZE_MAX);
    assert(transfer_audio(request, sizeof(request), reply, sizeof(reply), &count) == ESP_OK);
    assert(count == sizeof(reply) && memcmp(reply, header, sizeof(header)) == 0);
    for (size_t i = 0; i < AUDIO_STORE_SHA256_BYTES; ++i) {
        assert(reply[sizeof(header) + i] == 0x80 + i);
    }

    fingerprint_result = ESP_ERR_NOT_FOUND;
    assert(transfer_audio(request, sizeof(request), reply, sizeof(reply), &count) == ESP_OK && count == 0);
    fingerprint_result = ESP_FAIL;
    count = SIZE_MAX;
    assert(transfer_audio(request, sizeof(request), reply, sizeof(reply), &count) == ESP_FAIL && count == SIZE_MAX);
}

static void check_pocket_settings(void)
{
    toy_t toy;
    toy_init(&toy, 0);
    led_pixels = 5;
    uint8_t mode = 0;
    uint8_t prefs[] = {1, 23, 21, 5, 42, 0, 0, 80, 6, 0, 10};
    assert(queue_command(prefs, sizeof(prefs) - 1, current_session) == ESP_ERR_INVALID_ARG);
    for (int i = 0; i < 2; ++i) {
        assert(queue_command(prefs, sizeof(prefs), current_session) == ESP_OK && dispatch(&toy, 10, &mode));
        assert(prefs_wire[1] == LED_OK && !memcmp(prefs + 2, prefs_wire + 2, sizeof(prefs) - 2));
        assert(saves == 1 && !archive_capture_held && !led_update_held);
    }
    assert(toy_outputs(&toy, 10).brightness == 42);
    const uint8_t start[] = {1, CMD_START};
    assert(queue_command(start, sizeof(start), current_session) == ESP_OK && dispatch(&toy, 20, &mode));
    assert(toy.inhale_ms == 6000 && !toy.hold_ms && toy.exhale_ms == 10000);
    prefs[8] = 31;
    assert(queue_command(prefs, sizeof(prefs), current_session) == ESP_OK && !dispatch(&toy, 30, &mode));
    assert(prefs_wire[1] == LED_INVALID && prefs_wire[8] == 6 && saves == 1);
    prefs[8] = 7;
    audio_store_busy = true;
    assert(queue_command(prefs, sizeof(prefs), current_session) == ESP_OK && !dispatch(&toy, 40, &mode));
    assert(prefs_wire[1] == LED_BUSY && !archive_capture_held);
    audio_store_busy = false;
    led_save_result = ESP_FAIL;
    assert(queue_command(prefs, sizeof(prefs), current_session) == ESP_OK && !dispatch(&toy, 50, &mode));
    assert(prefs_wire[1] == LED_STORAGE_ERROR && prefs_wire[8] == 6 && !led_update_held);
    led_save_result = ESP_OK;
    const uint8_t colors[] = {1, 24, 22, 5, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    assert(queue_command(colors, sizeof(colors), current_session) == ESP_OK && dispatch(&toy, 60, &mode));
    assert(prefs_wire[1] == LED_OK && !memcmp(colors + 2, prefs_wire + 2, sizeof(colors) - 2));
    assert(toy.color_target.channel[0] == 7 && toy.inhale_ms == 6000);
    toy_emotion(&toy, TOY_HAPPY, 70);
    assert(toy.color_target.channel[0] == 4 && toy.color_target.channel[2] == 6);
    // A write during an exercise changes the saved values, not the running clock.
    assert(queue_command(prefs, sizeof(prefs), current_session) == ESP_OK && dispatch(&toy, 80, &mode));
    publish_guide_timing(&toy, 80);
    assert(prefs_wire[8] == 7 && !memcmp(timing_wire, (uint8_t[]){1, 2, 6, 0, 10, 0, 0, 0}, 8));
    toy_stop(&toy, NULL, 100, NULL);
    assert(toy_start_nose_guide(&toy, 110));
    publish_guide_timing(&toy, 110);
    assert(!memcmp(timing_wire, (uint8_t[]){1, 1, 7, 0, 10, 0, 90, 0}, 8));
    publish_guide_timing(&toy, 91110);
    assert(read_u16(timing_wire + 6) == 1);
    toy_stop(&toy, NULL, 91111, NULL);
    publish_guide_timing(&toy, 91111);
    assert(!memcmp(timing_wire, (uint8_t[]){1, 0, 0, 0, 0, 0, 0, 0}, 8));
    led_pixels = 0;
}

int main(void)
{
    check_audio_status_wire();
    commands = &pending;
    if (CANTEEN_V12) {
        current_session = 123;
        toy_t toy;
        toy_init(&toy, 0);
        uint8_t mode = 0;
        uint8_t solid[] = {1,25,1,255,0,0,75,1,42,0};
        assert(queue_command(solid, sizeof(solid), current_session) == ESP_OK);
        assert(dispatch(&toy, 10, &mode));
        assert(toy_outputs(&toy, 310).brightness == 75);
        solid[6] = 101;
        assert(queue_command(solid, sizeof(solid), current_session) == ESP_ERR_INVALID_ARG);
        solid[6] = 50;
        assert(toy_start_nose_guide(&toy, 400));
        assert(queue_command(solid, sizeof(solid), current_session) == ESP_OK);
        assert(!dispatch(&toy, 410, &mode));
        assert(toy.phase == TOY_CALIBRATE);
        app_enable_idle_sleep();
        assert(!atomic_load(&idle_sleep_enabled));
        board_running = true;
        board_scenario = BOARD_HOLD_BOUNDARY;
        if (setjmp(board_done) == 0) run_toy(&ready_storage);
        assert(board_ms == 6010 && record_starts == 1 && record_stops == 1 && !board_recording);
        return 0;
    }
    if (TOY_V7_CONTROLS) {
        current_session = 1;
        check_pocket_settings();
        board_running = true;
        if (setjmp(board_done) == 0) run_toy(&ready_storage);
        assert(record_starts == 2 && available_record_starts == 1 && record_stops == 2);
        assert(pocket_record_edges == 4 && pocket_refusal_reported && discoveries == 1);
        assert(delete_checks == 1 && clip_delete.state == CLIP_DELETE_DONE);
        assert(board_led_standby_changes == 4 && pocket_idle_statuses == 3);
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
        board_scenario = BOARD_IDLE_SLEEP;
        board_ms = 0;
        board_mode = MODE_IDLE;
        current_session = 0;
        idle_sleep_t power = {.last_input_at = UINT32_MAX - 10000};
        assert(!sleep_until_nose(&power, 290000)); // Recovery mode must stay available.
        app_enable_idle_sleep();
        assert(!sleep_until_nose(&power, 289998)); // 299999 ms across the uptime wrap.
        queued = true;
        assert(!sleep_until_nose(&power, 289999));
        queued = false;
        if (setjmp(board_done) == 0) run_toy(&ready_storage);
        assert(radio_stops == 3 && radio_resumes == 2 && sleep_polls == 4);
        assert(record_starts == 2 && record_stops == 2 && !pocket_mic_standby);
#endif
        puts("V12 app loop passed: wake, guide, hold-to-record, release, remote control, delete confirmation");
        return 0;
    }
    toy_t toy;
    toy_init(&toy, 0);
    uint8_t last_mode = MODE_IDLE;

    const uint8_t start[] = {WIRE_VERSION, CMD_START_GUIDE, TOY_GUIDE_BOX};
    const uint8_t stop[] = {WIRE_VERSION, CMD_STOP};
    const uint8_t record[] = {WIRE_VERSION, CMD_RECORD_AUDIO, 10, 0};
    const uint8_t end_record[] = {WIRE_VERSION, CMD_STOP_RECORDING};
    const uint8_t reminder[] = {WIRE_VERSION, CMD_REMIND};
    const uint8_t sync[WIRE_EMOTION_COMMAND_LEN] = {WIRE_VERSION, CMD_SYNC, TOY_HAPPY, MODE_RECORD};
    const uint8_t wait[] = "WAIT", emotion[] = "EMOTION:1", cancel[] = "CANCEL";

    assert(queue_command(start, sizeof(start), 0) == ESP_ERR_NOT_ALLOWED && !queued);
    assert(queue_canteen_command(wait, sizeof(wait) - 1, 0) == ESP_ERR_NOT_ALLOWED && !queued);
    current_session = 1;
    assert(queue_command(start, sizeof(start), current_session) == ESP_OK);
    assert(dispatch(&toy, 10, &last_mode) && toy.phase == TOY_CALIBRATE && toy.guide_preset == TOY_GUIDE_BOX);

    assert(queue_command(stop, sizeof(stop), current_session) == ESP_OK);
    current_session = 0;
    assert(!dispatch(&toy, 30, &last_mode) && toy.phase == TOY_CALIBRATE);

    current_session = 2;
    assert(queue_canteen_command(emotion, sizeof(emotion) - 1, current_session) == ESP_OK);
    current_session = 3;
    assert(!dispatch(&toy, 50, &last_mode) && toy.emotion == TOY_CALM);
    assert(queue_canteen_command(wait, sizeof(wait) - 1, current_session) == ESP_OK);
    current_session = 4;
    assert(!dispatch(&toy, 70, &last_mode) && !toy.feed_waiting);
    assert(queue_canteen_command(wait, sizeof(wait) - 1, current_session) == ESP_OK);
    assert(!dispatch(&toy, 90, &last_mode) && !toy.feed_waiting);
    assert(queue_command(stop, sizeof(stop), current_session) == ESP_OK);
    assert(dispatch(&toy, 100, &last_mode) && toy.phase == TOY_IDLE);
    assert(queue_canteen_command(wait, sizeof(wait) - 1, current_session) == ESP_OK);
    assert(dispatch(&toy, 110, &last_mode) && toy.feed_waiting);
    assert(queue_canteen_command(cancel, sizeof(cancel) - 1, current_session) == ESP_OK);
    current_session = 5;
    assert(!dispatch(&toy, 130, &last_mode) && toy.feed_waiting);
    assert(queue_command(record, sizeof(record), current_session) == ESP_OK);
    current_session = 6;
    assert(!dispatch(&toy, 150, &last_mode) && !toy.recording && record_starts == 0);
    assert(queue_command(sync, sizeof(sync), current_session) == ESP_OK);
    current_session = 7;
    assert(!dispatch(&toy, 170, &last_mode) && record_starts == 0);
    assert(last_mode == MODE_IDLE && toy.emotion == TOY_CALM);
    assert(queue_command(reminder, sizeof(reminder), current_session) == ESP_OK);
    current_session = 8;
    assert(!dispatch(&toy, 190, &last_mode) && !toy.remind_pending);

    assert(queue_canteen_command(emotion, sizeof(emotion) - 1, current_session) == ESP_OK);
    assert(dispatch(&toy, 210, &last_mode) && toy.emotion == TOY_HAPPY);
    assert(queue_command(record, sizeof(record), current_session) == ESP_OK);
    assert(dispatch(&toy, 230, &last_mode) && toy.recording && record_starts == 1);
    assert(queue_command(end_record, sizeof(end_record), current_session) == ESP_OK);
    current_session = 0;
    assert(!dispatch(&toy, 250, &last_mode) && toy.recording && record_stops == 0);
    current_session = 9;
    assert(queue_command(end_record, sizeof(end_record), current_session) == ESP_OK);
    assert(dispatch(&toy, 270, &last_mode) && record_stops == 1);
    assert(queue_canteen_command(wait, sizeof(wait) - 1, current_session) == ESP_OK);
    assert(!dispatch(&toy, 290, &last_mode) && !toy.feed_waiting);
    check_finite_guide_wire();
    check_emotion_during_disconnected_guide();
    check_emotion_profile_commands();
    ++current_session;
    check_feed_transactions();
    check_reminder_waits_for_feed(CMD_FEED_APPLY);
    check_reminder_waits_for_feed(CMD_FEED_CANCEL);
    check_reminder_waits_for_feed(0);
    check_feed_waits_for_reminder();
    check_nose_recording_precedes_queued_feed();
    check_stale_stop_leaves_input_unread();
    check_guide_stop_reports_breath(BOARD_BLE_STOP);
    archive_submit_result = ESP_ERR_NO_MEM;
    check_guide_stop_reports_breath(BOARD_NOSE_STOP);
    assert(archive_warning_count == 1);
    archive_submit_result = ESP_OK;
    check_guide_stop_reports_breath(BOARD_MIXED_STOP);
    check_guide_stop_reports_breath(BOARD_BLE_STOP_AND_NOSE);
    check_guide_stop_reports_breath(BOARD_BLE_STOP_DISCONNECT);
    check_nose_press_at_recording_end(true);
    check_nose_press_at_recording_end(false);
    check_capture_between_polls(true);
    check_capture_between_polls(false);
    check_recording_completes_offline();
    check_nose_hold_at_deadline(true, false);
    check_nose_hold_at_deadline(true, true);
    check_nose_hold_at_deadline(false, false);
    check_nose_hold_at_deadline(false, true);
    check_idle_led_standby();
    check_delete_request_preflight();
    check_usb_capture_guards();
    check_led_settings_commands();
    check_archive_startup();
    check_microphone_startup();
    check_restart_finishes_current_breath(0);
    check_restart_finishes_current_breath(13999);
    check_restart_finishes_current_breath(14001);
    check_audio_metadata_transfer();
    check_audio_catalog_transfer();
    check_audio_fingerprint_transfer();
    puts("App control passed: stale text and binary commands do not affect ongoing activities or start a new one");
    puts("Feed control passed: tagged results, busy and expired waits, and nose recording priority");
    puts("Guide stop passed: BLE and nose retain the deadline sample once, with stop haptics and history replay");
    puts("Pressure stop passed: the deadline sample is settled, and a concurrent press and start stay absorbed");
    puts("Guide disconnect passed: stale stops never sample early, an interrupted stop leaves guiding active");
    puts("Emotion guide passed: manual color change persists and a full breath completes without a BLE session");
    puts("Mixed guide stop passed: a hold spanning exit is discarded and a fresh tap starts again");
    puts("Recording terminal press passed: the board goes idle and a fresh press can start a guide");
    puts("Nose boundary passed: start and exit hold thresholds each trigger once, even with a delayed poll");
    puts("LED standby passed: idle stays dark and a nose press wakes the app and starts guiding");
    puts("Short recording passed: one captured packet gives three pulses, a failed start gives none");
    puts("Offline recording passed: a stale stop cannot end the capture; the saved clip status is available on reconnect");
    puts("Archive app integration passed: final restart observation, bounded quiescence and flush, fail-soft startup and queue");
    puts("Microphone startup passed: bounded cached DMA progress and optional-board bypass");
    return 0;
}
