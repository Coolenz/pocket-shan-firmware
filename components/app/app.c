#include "app.h"

#include <stdatomic.h>
#include <string.h>

#include "audio_store.h"
#include "breath_archive.h"
#include "breath_history.h"
#include "bsp_audio.h"
#include "bsp_sim.h"
#include "canteen.h"
#include "clip_delete.h"
#include "connectivity_ble.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "interaction_profile.h"
#include "led_settings.h"
#include "nose.h"
#include "preferences.h"
#include "sdkconfig.h"
#include "toy.h"
#include "wire_le.h"

_Static_assert((unsigned)TOY_GUIDE_COUNT == BREATH_WIRE_PRESET_COUNT,
               "Update the breath wire presets with the guide presets");

enum {
    WIRE_VERSION = 1, WIRE_STATE_LEN = 17, WIRE_STATE_EXTENDED_LEN = 20,
    WIRE_BREATH_LEN = 9, WIRE_DIAGNOSTICS_LEN = 16, WIRE_AUDIO_STATUS_LEN = 16, WIRE_AUDIO_STATUS_EXTENDED_LEN = 20,
    WIRE_MIC_FAULTS_LEN = 15, WIRE_AIRFLOW_DIAGNOSTICS_LEN = 10,
    WIRE_BREATH_OBSERVATION_LEN = 16, WIRE_EMOTION_PROFILE_LEN = 10, WIRE_EMOTION_COMMAND_LEN = 11,
    CMD_SYNC = 1, CMD_START, CMD_STOP, CMD_REMIND, CMD_FEED, CMD_NOSE, CMD_BLOW, CMD_SQUEEZE, CMD_RECORD_AUDIO,
    CMD_CANTEEN_WAIT, CMD_CANTEEN_EMOTION, CMD_CANTEEN_CANCEL, CMD_STOP_RECORDING,
    CMD_DELETE_CLIP, CMD_CANCEL_DELETE, CMD_START_GUIDE, CMD_SET_EMOTION_PROFILE,
    CMD_FEED_START, CMD_FEED_APPLY, CMD_FEED_CANCEL, CMD_START_FINITE_GUIDE, CMD_LED_SETTINGS,
    CMD_PREFERENCES, CMD_PALETTE, CMD_LAMP,
    TRANSFER_LIST = 1, TRANSFER_READ, TRANSFER_METADATA, TRANSFER_ACKNOWLEDGE, TRANSFER_SYNC_STATE,
    TRANSFER_METADATA_COLOR, TRANSFER_FINGERPRINT, TRANSFER_LIST_AFTER,
    AUDIO_METADATA_LEN = 9, AUDIO_METADATA_COLOR_LEN = 12,
    AUDIO_FINGERPRINT_HEADER_LEN = 9, AUDIO_FINGERPRINT_LEN = AUDIO_FINGERPRINT_HEADER_LEN + AUDIO_STORE_SHA256_BYTES,
    MODE_IDLE = 0, MODE_GUIDE, MODE_FEED, MODE_RECORD,
    APP_START_TIMEOUT_MS = 2000,
    MIC_STARTUP_TIMEOUT_MS = 700,
    MIC_STARTUP_POLL_MS = 20,
    MIC_STARTUP_PROGRESS_REPORTS = 2,
    TOY_RESTART_QUIESCE_MS = 40,
    ARCHIVE_SHUTDOWN_FLUSH_MS = 250,
    IDLE_SLEEP_MS = 5 * 60 * 1000,
    SLEEP_RETRY_MS = 1000,
    QUEUE_DEPTH = 16,
    WIRE_DELETE_LEN = 14,
    WIRE_FEED_STATUS_LEN = 6,
    WIRE_LED_SETTINGS_LEN = 12, WIRE_LED_COMMAND_LEN = 11,
    WIRE_PREFERENCES_LEN = 11, WIRE_PALETTE_LEN = 16,
    WIRE_MIC_BOARD_CAPTURE_SUPPORTED = 1u << 1, WIRE_MIC_BOARD_CAPTURING = 1u << 2,
    WIRE_GUIDE_FINITE_RUNNING = 1u << 6, WIRE_GUIDE_FINITE_SUPPORTED = 1u << 7,
};

_Static_assert((unsigned)WIRE_STATE_EXTENDED_LEN <= CONNECTIVITY_BLE_PACKET_MAX,
               "Extended state must fit a GATT notification at the default ATT MTU");
_Static_assert(sizeof(toy_preferences_t) == WIRE_PREFERENCES_LEN - 4, "Unexpected preferences layout");
_Static_assert(sizeof(toy_rgb_t) * TOY_EMOTION_COUNT == WIRE_PALETTE_LEN - 4, "Unexpected palette layout");

enum { LED_PREVIEW = 1, LED_SAVE, LED_DEFAULTS, LED_REVERT };
enum { LED_OK, LED_INVALID, LED_BUSY, LED_STORAGE_ERROR };

static const uint8_t command_lengths[] = {
    [CMD_SYNC] = WIRE_EMOTION_COMMAND_LEN, [CMD_START] = 2, [CMD_STOP] = 2, [CMD_REMIND] = 2,
    [CMD_FEED] = 3, [CMD_NOSE] = 2, [CMD_BLOW] = 6, [CMD_SQUEEZE] = 3,
    [CMD_RECORD_AUDIO] = 4, [CMD_STOP_RECORDING] = 2,
    [CMD_DELETE_CLIP] = 10, [CMD_CANCEL_DELETE] = 6, [CMD_START_GUIDE] = 3,
    [CMD_SET_EMOTION_PROFILE] = WIRE_EMOTION_COMMAND_LEN,
    [CMD_FEED_START] = 6, [CMD_FEED_APPLY] = 7, [CMD_FEED_CANCEL] = 6,
    [CMD_START_FINITE_GUIDE] = 3, [CMD_LED_SETTINGS] = WIRE_LED_COMMAND_LEN,
    [CMD_LAMP] = 10,
    [CMD_PREFERENCES] = WIRE_PREFERENCES_LEN, [CMD_PALETTE] = WIRE_PALETTE_LEN,
};
static const toy_emotion_t feed_emotions[] = {
    TOY_CALM, TOY_CALM, TOY_HAPPY, TOY_HAPPY, TOY_HAPPY,
    TOY_HAPPY, TOY_HAPPY, TOY_ANXIOUS, TOY_ANXIOUS,
};

typedef struct { uint8_t bytes[CONNECTIVITY_BLE_PACKET_MAX]; uint32_t session; } command_t;
typedef struct { bool ready; toy_breath_t breath; } stop_breath_t;
typedef struct { bsp_inputs_t input; uint32_t at; bool ready; } input_poll_t;
typedef enum { FEED_IDLE, FEED_WAITING, FEED_APPLIED, FEED_ENDED, FEED_REJECTED_BUSY } feed_status_t;
enum { TOY_RUNNING, TOY_RESTART_REQUESTED, TOY_RESTART_QUIESCED };
static QueueHandle_t commands;
static StaticQueue_t queue_storage;
static StaticSemaphore_t ready_storage;
static uint8_t queue_data[QUEUE_DEPTH * sizeof(command_t)];
static esp_err_t record_request_error;
static bool record_status_dirty;
static clip_delete_t clip_delete;
static esp_err_t clip_delete_result;
static uint8_t breath_boot_nonce[BREATH_BOOT_NONCE_LEN];
static bool breath_archive_writable;
static atomic_uint toy_restart_state;
static atomic_bool idle_sleep_enabled;
static struct {
    led_settings_t active, saved;
    uint32_t preview_session;
    bool stored;
} led_state;
#if defined(CONFIG_TOY_BSP_REQUIRE_MIC_ON_STARTUP) && !defined(CONFIG_TOY_BSP_USE_MOCK)
static atomic_bool startup_mic_ready;
static _Atomic uint32_t startup_mic_samples;
#endif
static struct {
    feed_status_t status;
    uint32_t session, token;
    uint32_t recent_tokens[QUEUE_DEPTH];
    unsigned next_token_index;
} feed_transaction;

static uint64_t uptime_ms(void)
{
    return (uint64_t)esp_timer_get_time() / 1000;
}

static esp_err_t queue_command(const uint8_t *packet, size_t length, uint32_t session)
{
    if (session == 0) {
        return ESP_ERR_NOT_ALLOWED;
    }
    if (length < 2 || packet[0] != WIRE_VERSION || packet[1] == 0 ||
        packet[1] >= sizeof(command_lengths) || length != command_lengths[packet[1]]) {
        return ESP_ERR_INVALID_ARG;
    }
    switch (packet[1]) {
    case CMD_RECORD_AUDIO: {
        const uint16_t seconds = read_u16(packet + 2);
        if (seconds == 0 || seconds > AUDIO_STORE_MAX_SECONDS) {
            return ESP_ERR_INVALID_ARG;
        }
        break;
    }
    case CMD_SYNC:
    case CMD_SET_EMOTION_PROFILE: {
        const int16_t valence = (int16_t)read_u16(packet + 4);
        if (packet[2] >= TOY_EMOTION_COUNT || packet[3] > MODE_RECORD ||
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
    case CMD_FEED_START:
    case CMD_FEED_CANCEL:
    case CMD_FEED_APPLY:
        if (read_u32(packet + 2) == 0 || (packet[1] == CMD_FEED_APPLY && packet[6] >= TOY_EMOTION_COUNT)) {
            return ESP_ERR_INVALID_ARG;
        }
        break;
    case CMD_START_GUIDE:
    case CMD_START_FINITE_GUIDE:
        if (packet[2] >= TOY_GUIDE_COUNT) {
            return ESP_ERR_INVALID_ARG;
        }
        break;
    case CMD_LAMP:
        if (!CANTEEN_V12) return ESP_ERR_NOT_SUPPORTED;
        if (packet[2] > LAMP_OFF || packet[6] > 100 || packet[7] > 2 || !read_u16(packet + 8))
            return ESP_ERR_INVALID_ARG;
        break;
    case CMD_LED_SETTINGS:
        if (packet[2] < LED_PREVIEW || packet[2] > LED_REVERT || read_u32(packet + 3) == 0) {
            return ESP_ERR_INVALID_ARG;
        }
        break;
    case CMD_PREFERENCES:
    case CMD_PALETTE:
        if (!TOY_V7_CONTROLS) return ESP_ERR_NOT_SUPPORTED;
        if (!read_u16(packet + 2)) return ESP_ERR_INVALID_ARG;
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
    case CMD_DELETE_CLIP:
    case CMD_CANCEL_DELETE:
        if (bsp_sim_available()) {
            return ESP_ERR_NOT_SUPPORTED;
        }
        if (read_u32(packet + 2) == 0 || (packet[1] == CMD_DELETE_CLIP && read_u32(packet + 6) == 0)) {
            return ESP_ERR_INVALID_ARG;
        }
        break;
    }
    command_t command = {.session = session};
    memcpy(command.bytes, packet, length);
    return xQueueSend(commands, &command, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t queue_canteen_command(const uint8_t *text, size_t count, uint32_t session)
{
    if (session == 0) {
        return ESP_ERR_NOT_ALLOWED;
    }
    command_t command = { .bytes = { WIRE_VERSION }, .session = session };
    switch (canteen_parse(text, count, &command.bytes[2])) {
    case CANTEEN_WAIT: command.bytes[1] = CMD_CANTEEN_WAIT; break;
    case CANTEEN_EMOTION: command.bytes[1] = CMD_CANTEEN_EMOTION; break;
    case CANTEEN_CANCEL: command.bytes[1] = CMD_CANTEEN_CANCEL; break;
    case CANTEEN_NONE: return ESP_OK;
    }
    return xQueueSend(commands, &command, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t transfer_audio(const uint8_t *packet, size_t length, uint8_t *data, size_t capacity, size_t *count)
{
    if (length == 9 && packet[0] == TRANSFER_READ) {
        return audio_store_read(read_u32(packet + 1), read_u32(packet + 5), data, capacity, count);
    }
    if (length == 5 && packet[0] == TRANSFER_FINGERPRINT) {
        if (capacity < AUDIO_FINGERPRINT_LEN) {
            return ESP_ERR_INVALID_SIZE;
        }
        const uint32_t id = read_u32(packet + 1);
        uint32_t bytes;
        const esp_err_t result = audio_store_fingerprint(id, &bytes, data + AUDIO_FINGERPRINT_HEADER_LEN);
        if (result == ESP_ERR_NOT_FOUND) {
            *count = 0;
            return ESP_OK;
        }
        if (result != ESP_OK) {
            return result;
        }
        data[0] = WIRE_VERSION;
        write_u32(data + 1, id);
        write_u32(data + 5, bytes);
        *count = AUDIO_FINGERPRINT_LEN;
        return ESP_OK;
    }
    if (length == 5 && (packet[0] == TRANSFER_METADATA || packet[0] == TRANSFER_METADATA_COLOR) &&
        capacity >= AUDIO_METADATA_LEN) {
        const bool include_color = packet[0] == TRANSFER_METADATA_COLOR;
        audio_store_metadata_t metadata;
        const esp_err_t result = audio_store_metadata(read_u32(packet + 1), include_color, &metadata);
        if (result == ESP_ERR_NOT_FOUND) {
            *count = 0;
            return ESP_OK;
        }
        if (result != ESP_OK) {
            return result;
        }
        write_u32(data, metadata.sample_count);
        write_u32(data + 4, BSP_MIC_SAMPLE_RATE);
        data[8] = metadata.emotion;
        *count = AUDIO_METADATA_LEN;
        if (include_color && metadata.has_color) {
            if (capacity < AUDIO_METADATA_COLOR_LEN) {
                return ESP_ERR_INVALID_SIZE;
            }
            memcpy(data + AUDIO_METADATA_LEN, metadata.rgb, sizeof(metadata.rgb));
            *count = AUDIO_METADATA_COLOR_LEN;
        }
        return ESP_OK;
    }
    if (length == 9 && packet[0] == TRANSFER_ACKNOWLEDGE && capacity >= 1) {
        const esp_err_t result = audio_store_acknowledge(read_u32(packet + 1), read_u32(packet + 5));
        if (result == ESP_OK) {
            data[0] = 1;
            *count = 1;
        }
        return result;
    }
    if (length == 5 && packet[0] == TRANSFER_SYNC_STATE && capacity >= 1) {
        bool synced;
        const esp_err_t result = audio_store_sync_state(read_u32(packet + 1), &synced);
        if (result == ESP_OK) {
            data[0] = synced ? 1 : 0;
            *count = 1;
        }
        return result;
    }
    const bool list_after = length == 5 && packet[0] == TRANSFER_LIST_AFTER;
    if (!list_after && (length != 3 || packet[0] != TRANSFER_LIST)) {
        return ESP_ERR_INVALID_ARG;
    }
    audio_store_clip_t clips[CONNECTIVITY_BLE_TRANSFER_MAX / 8];
    const size_t max_clips = sizeof(clips) / sizeof(clips[0]);
    const size_t limit = capacity / 8 < max_clips ? capacity / 8 : max_clips;
    size_t clip_count;
    const esp_err_t result = list_after ? audio_store_list_after(read_u32(packet + 1), clips, limit, &clip_count)
                                      : audio_store_list(read_u16(packet + 1), clips, limit, &clip_count);
    if (result != ESP_OK) {
        return result;
    }
    for (size_t i = 0; i < clip_count; ++i) {
        write_u32(data + 8 * i, clips[i].id);
        write_u32(data + 8 * i + 4, clips[i].bytes);
    }
    *count = 8 * clip_count;
    return ESP_OK;
}

static esp_err_t transfer_breath_history(const uint8_t *packet, size_t length, uint8_t *data, size_t capacity,
                                        size_t *count)
{
    return breath_history_read(uptime_ms(), packet, length, data, capacity, count);
}

static esp_err_t transfer_breath_archive(const uint8_t *packet, size_t length, uint8_t *data, size_t capacity,
                                        size_t *count)
{
    if (bsp_sim_available()) {
        return ESP_ERR_INVALID_STATE;
    }
    return breath_archive_read(uptime_ms(), packet, length, data, capacity, count);
}

static void flush_breath_archive(void)
{
    const uint64_t started = uptime_ms();
    atomic_store(&toy_restart_state, TOY_RESTART_REQUESTED);
    while (atomic_load(&toy_restart_state) != TOY_RESTART_QUIESCED &&
           uptime_ms() - started < TOY_RESTART_QUIESCE_MS) {
        vTaskDelay(1);
    }
    if (atomic_load(&toy_restart_state) != TOY_RESTART_QUIESCED) {
        ESP_LOGW("app", "Breath archive producer did not stop before shutdown");
    }
    const uint64_t elapsed = uptime_ms() - started;
    const uint32_t remaining = elapsed < ARCHIVE_SHUTDOWN_FLUSH_MS ? ARCHIVE_SHUTDOWN_FLUSH_MS - (uint32_t)elapsed : 0;
    const esp_err_t result = breath_archive_flush(remaining);
    if (result != ESP_OK) {
        ESP_LOGW("app", "Breath archive flush did not finish: %s", esp_err_to_name(result));
    }
}

static void start_recording(toy_t *toy, unsigned seconds, uint32_t now, bool may_start)
{
    record_status_dirty = true;
    if (toy->recording) {
        return;
    }
    if (!may_start || toy->phase != TOY_IDLE) {
        record_request_error = ESP_ERR_INVALID_STATE;
        return;
    }
    record_request_error = ESP_OK;
    // A nose gesture has no requested duration. Use what fits in the recording partition.
    const toy_rgb_t color = toy_light_color(toy, now);
    const esp_err_t result = seconds ? audio_store_record_with_color(seconds, toy->emotion, color.channel)
                                     : audio_store_record_available(toy->emotion, color.channel);
    if (result == ESP_OK) {
        toy_set_recording(toy, true, false, now);
    } else if (TOY_V7_CONTROLS) {
        // USB capture can reject the request without changing the store's last error.
        record_request_error = result;
    }
}

static void stop_recording(void)
{
    record_status_dirty = true;
    record_request_error = ESP_OK;
    audio_store_stop();
}

static bool request_clip_delete(const toy_t *toy, uint32_t id, uint32_t token, uint32_t session, uint32_t now)
{
    if (clip_delete.state == CLIP_DELETE_WAITING ||
        (clip_delete.session == session && clip_delete.token == token)) {
        return false;
    }
    clip_delete = (clip_delete_t){
        .id = id, .token = token, .session = session, .requested_at = now, .state = CLIP_DELETE_FAILED,
    };
    clip_delete_result = ESP_ERR_INVALID_STATE;
    if (toy->phase != TOY_IDLE || toy->recording) {
        return false;
    }
    clip_delete_result = audio_store_check_delete(id);
    if (clip_delete_result == ESP_OK) {
        clip_delete.state = CLIP_DELETE_WAITING;
        return true;
    }
    return false;
}

static void refresh_feed_transaction(toy_t *toy, uint32_t now, uint32_t session)
{
    if (feed_transaction.status == FEED_WAITING &&
        (feed_transaction.session != session || !toy_feed_wait_active(toy, now))) {
        toy_feed_wait(toy, false, now);
        feed_transaction.status = FEED_ENDED;
    }
}

static bool start_feed_transaction(toy_t *toy, uint32_t token, uint32_t session, uint32_t now)
{
    if (feed_transaction.status == FEED_WAITING) {
        return false;
    }
    if (feed_transaction.session != session) {
        memset(feed_transaction.recent_tokens, 0, sizeof(feed_transaction.recent_tokens));
        feed_transaction.next_token_index = 0;
    }
    for (unsigned i = 0; i < QUEUE_DEPTH; ++i) {
        if (feed_transaction.recent_tokens[i] == token) {
            return false;
        }
    }
    feed_transaction.session = session;
    feed_transaction.token = token;
    feed_transaction.recent_tokens[feed_transaction.next_token_index] = token;
    feed_transaction.next_token_index = (feed_transaction.next_token_index + 1) % QUEUE_DEPTH;
    const bool started = !toy_feed_wait_active(toy, now) && toy_feed_wait(toy, true, now);
    feed_transaction.status = started ? FEED_WAITING : FEED_REJECTED_BUSY;
    return started;
}

static void publish_feed_status(void)
{
    static uint8_t previous[WIRE_FEED_STATUS_LEN];
    uint8_t packet[WIRE_FEED_STATUS_LEN] = {WIRE_VERSION, feed_transaction.status};
    write_u32(packet + 2, feed_transaction.token);
    if (memcmp(previous, packet, sizeof(packet)) != 0) {
        memcpy(previous, packet, sizeof(packet));
        connectivity_ble_publish(CONNECTIVITY_BLE_FEED_STATUS, packet, sizeof(packet));
    }
}

static void poll_inputs(input_poll_t *poll)
{
    if (!poll->ready) {
        poll->input = bsp_read_inputs((uint32_t)uptime_ms());
        poll->at = (uint32_t)uptime_ms();
        poll->ready = true;
    }
}

static void stop_guide(toy_t *toy, uint32_t now, const input_poll_t *poll, stop_breath_t *stopped)
{
    if (toy_stop(toy, poll->ready ? &poll->input : NULL, now, &stopped->breath)) {
        stopped->ready = true;
    }
}

static void activate_led_settings(led_settings_t settings, uint32_t session)
{
    led_state.active = settings;
    led_settings_apply(&led_state.active);
    led_state.preview_session = memcmp(&settings, &led_state.saved, sizeof(settings)) == 0 ? 0 : session;
}

static void publish_led_settings(uint32_t token, uint8_t result)
{
    const uint8_t count = bsp_led_count();
    if (!count) {
        return;
    }
    const led_settings_t *active = &led_state.active;
    // 0015 bit 2 advertises hold-to-record independently of the lamp layout.
    const uint8_t flags = 4u | (led_state.preview_session ? 1u : 0u) | (led_state.stored ? 2u : 0u);
    uint8_t packet[WIRE_LED_SETTINGS_LEN] = {WIRE_VERSION, count, flags, result};
    write_u32(packet + 4, token);
    packet[8] = active->layout;
    packet[9] = active->scale;
    packet[10] = active->halo;
    packet[11] = active->origin;
    connectivity_ble_publish(CONNECTIVITY_BLE_LED_SETTINGS, packet, sizeof(packet));
}

static void initialize_led_settings(void)
{
    led_state.preview_session = 0;
    led_state.stored = false;
    if (bsp_led_count()) {
        led_state.stored = led_settings_load(&led_state.saved) == ESP_OK;
        activate_led_settings(led_state.saved, 0);
        publish_led_settings(0, LED_OK);
    }
}

static bool reserve_shared_io(void)
{
    // Exclude archive writes, recordings and OTA during NVS writes or a sleep transition.
    if (!breath_archive_reserve_usb_capture()) {
        return false;
    }
    if (!audio_store_reserve_update()) {
        breath_archive_release_usb_capture();
        return false;
    }
    return true;
}

static void release_shared_io(void)
{
    audio_store_release_update();
    breath_archive_release_usb_capture();
}

static uint8_t persist_led_settings(const led_settings_t *settings)
{
    if (led_state.stored && memcmp(settings, &led_state.saved, sizeof(*settings)) == 0) {
        return LED_OK;
    }
    if (!reserve_shared_io()) return LED_BUSY;
    const esp_err_t result = led_settings_save(settings);
    release_shared_io();
    if (result != ESP_OK) {
        ESP_LOGW("app", "LED settings save failed: %s", esp_err_to_name(result));
        return LED_STORAGE_ERROR;
    }
    led_state.saved = *settings;
    led_state.stored = true;
    return LED_OK;
}

static void publish_preferences(const toy_t *toy, bool palette, uint16_t token, uint8_t result)
{
    uint8_t packet[WIRE_PALETTE_LEN] = {WIRE_VERSION, result};
    write_u16(packet + 2, token);
    if (palette) {
        memcpy(packet + 4, toy->settings.palette, sizeof(toy->settings.palette));
        connectivity_ble_publish(CONNECTIVITY_BLE_PALETTE, packet, WIRE_PALETTE_LEN);
    } else {
        memcpy(packet + 4, &toy->settings.preferences, sizeof(toy->settings.preferences));
        connectivity_ble_publish(CONNECTIVITY_BLE_PREFERENCES, packet, WIRE_PREFERENCES_LEN);
    }
}

static bool handle_preferences(toy_t *toy, const uint8_t *packet, uint32_t now)
{
    const bool palette = packet[1] == CMD_PALETTE;
    toy_settings_t next = toy->settings;
    if (palette) memcpy(next.palette, packet + 4, sizeof(next.palette));
    else memcpy(&next.preferences, packet + 4, sizeof(next.preferences));
    uint8_t result = LED_OK;
    if (!toy_preferences_valid(&next.preferences)) {
        result = LED_INVALID;
    } else if (memcmp(&next, &toy->settings, sizeof(next)) != 0) {
        if (!reserve_shared_io()) {
            result = LED_BUSY;
        } else {
            if (preferences_save(&next) != ESP_OK) result = LED_STORAGE_ERROR;
            release_shared_io();
        }
    }
    if (result == LED_OK) {
        toy->settings = next;
        if (palette) {
            toy_set_emotion_profile(toy, toy->emotion, toy->valence, toy->arousal, next.palette[toy->emotion], now);
        }
    }
    publish_preferences(toy, palette, read_u16(packet + 2), result);
    return result == LED_OK;
}

static bool handle_led_settings(const uint8_t *packet, uint32_t session)
{
    const uint8_t action = packet[2];
    led_settings_t settings = {.layout = packet[7], .scale = packet[8], .halo = packet[9], .origin = packet[10]};
    if (action == LED_DEFAULTS) {
        settings = led_settings_default();
    } else if (action == LED_REVERT) {
        settings = led_state.saved;
    }
    uint8_t result = LED_INVALID;
    if (led_settings_valid(&settings)) {
        result = action == LED_SAVE ? persist_led_settings(&settings) : LED_OK;
        if (result == LED_OK) {
            activate_led_settings(settings, session);
        }
    }
    publish_led_settings(read_u32(packet + 3), result);
    return result == LED_OK;
}

static void discard_disconnected_led_preview(void)
{
    if (led_state.preview_session && led_state.preview_session != connectivity_ble_control_session()) {
        activate_led_settings(led_state.saved, 0);
        publish_led_settings(0, LED_OK);
    }
}

// Session-local preview. The token confirms application, not just GATT queue admission.
static uint32_t lamp_session;
static uint16_t lamp_token;
static bool lamp_busy;

static void publish_lamp(const toy_t *toy)
{
    static uint8_t previous[11];
    uint8_t packet[11] = {
        WIRE_VERSION, toy->lamp_mode, toy->color_target.channel[0], toy->color_target.channel[1],
        toy->color_target.channel[2], toy->lamp_level, toy->sensitivity,
        toy->recording ? MODE_RECORD : toy->phase != TOY_IDLE ? MODE_GUIDE : toy->feed_waiting ? MODE_FEED : MODE_IDLE,
        0, 0, lamp_busy
    };
    write_u16(packet + 8, lamp_token);
    if (memcmp(previous, packet, sizeof(packet))) {
        memcpy(previous, packet, sizeof(packet));
        connectivity_ble_publish(CONNECTIVITY_BLE_LAMP, packet, sizeof(packet));
    }
}

static bool handle_command(toy_t *toy, const command_t *command, uint32_t now, uint8_t *last_mode,
                           input_poll_t *poll, stop_breath_t *stopped, bool may_start)
{
    // A GATT response only acknowledges enqueueing. Apply the command if its link is still current.
    const uint32_t session = connectivity_ble_control_session();
    if (session == 0 || command->session != session) {
        return false;
    }
    refresh_feed_transaction(toy, now, session);
    const uint8_t *packet = command->bytes;
    if (CANTEEN_V12 && (toy->recording || toy->phase != TOY_IDLE || toy->lamp_mode != LAMP_AUTO)) {
        switch (packet[1]) {
        case CMD_CANTEEN_WAIT: case CMD_CANTEEN_EMOTION: case CMD_FEED: case CMD_FEED_START:
        case CMD_FEED_APPLY: case CMD_SET_EMOTION_PROFILE: case CMD_SYNC:
            return false;
        }
    }
    switch (packet[1]) {
    case CMD_LAMP:
        lamp_session = session;
        lamp_token = read_u16(packet + 8);
        lamp_busy = !toy_lamp_set(toy, packet[2], (toy_rgb_t){{packet[3],packet[4],packet[5]}},
                                  packet[6], packet[7], now);
        return !lamp_busy;
    case CMD_SYNC:
    case CMD_SET_EMOTION_PROFILE: {
        const bool emotion_changed = toy_set_emotion_profile(
            toy, packet[2], (int16_t)read_u16(packet + 4), read_u16(packet + 6),
            (toy_rgb_t){{packet[8], packet[9], packet[10]}}, now);
        if (packet[1] == CMD_SET_EMOTION_PROFILE) {
            return emotion_changed;
        }
        const bool mode_changed = *last_mode != packet[3];
        if (may_start && *last_mode != MODE_GUIDE && packet[3] == MODE_GUIDE) {
            toy_start(toy, now);
        } else if (*last_mode != MODE_RECORD && packet[3] == MODE_RECORD) {
            start_recording(toy, AUDIO_STORE_MAX_SECONDS, now, may_start);
        }
        *last_mode = packet[3];
        return emotion_changed || mode_changed;
    }
    case CMD_LED_SETTINGS: return handle_led_settings(packet, session);
    case CMD_PREFERENCES:
    case CMD_PALETTE: return handle_preferences(toy, packet, now);
    case CMD_START: return may_start && toy_start(toy, now);
    case CMD_START_GUIDE: return may_start && toy_start_preset(toy, packet[2], now);
    case CMD_START_FINITE_GUIDE: return may_start && toy_start_three_rounds(toy, packet[2], now);
    case CMD_STOP:
        if (toy->phase == TOY_EXHALE && toy_remaining(toy, now) == 0) {
            // Settle the exhale with this tick's input. The nose still sees the same edge.
            poll_inputs(poll);
            if (session != connectivity_ble_control_session()) {
                return false;
            }
            now = poll->at;
        }
        stop_guide(toy, now, poll, stopped);
        break;
    case CMD_REMIND: toy_remind(toy); break;
    case CMD_FEED:
    case CMD_CANTEEN_EMOTION: {
        const toy_emotion_t emotion = packet[1] == CMD_FEED ? feed_emotions[packet[2]] : packet[2];
        if (feed_transaction.status == FEED_WAITING) {
            // An explicit emotion change does not settle a tagged feed request.
            toy_emotion(toy, emotion, now);
        } else {
            toy_feed_result(toy, emotion, now);
        }
        break;
    }
    case CMD_NOSE: bsp_sim_press_nose(); break;
    case CMD_BLOW: bsp_sim_blow(now, (int16_t)read_u16(packet + 2), read_u16(packet + 4)); break;
    case CMD_SQUEEZE: bsp_sim_squeeze(packet[2]); break;
    case CMD_RECORD_AUDIO: start_recording(toy, read_u16(packet + 2), now, may_start); break;
    case CMD_STOP_RECORDING: stop_recording(); break;
    case CMD_DELETE_CLIP:
        return request_clip_delete(toy, read_u32(packet + 2), read_u32(packet + 6), command->session, now);
    case CMD_CANCEL_DELETE:
        if (clip_delete.state == CLIP_DELETE_WAITING && clip_delete.session == command->session &&
            clip_delete.token == read_u32(packet + 2)) {
            clip_delete.state = CLIP_DELETE_CANCELED;
            return true;
        }
        return false;
    case CMD_CANTEEN_WAIT:
        return feed_transaction.status != FEED_WAITING && toy_feed_wait(toy, true, now);
    case CMD_CANTEEN_CANCEL:
        return feed_transaction.status != FEED_WAITING && toy_feed_wait(toy, false, now);
    case CMD_FEED_START:
        return start_feed_transaction(toy, read_u32(packet + 2), session, now);
    case CMD_FEED_APPLY:
    case CMD_FEED_CANCEL:
        if (feed_transaction.status != FEED_WAITING || feed_transaction.token != read_u32(packet + 2)) {
            return false;
        }
        if (packet[1] == CMD_FEED_APPLY) {
            toy_feed_result(toy, packet[6], now);
            feed_transaction.status = FEED_APPLIED;
        } else {
            toy_feed_wait(toy, false, now);
            feed_transaction.status = FEED_ENDED;
        }
        return true;
    }
    return true;
}

static void publish_airflow_diagnostics(const toy_t *toy, const bsp_inputs_t *input)
{
    static uint8_t previous[WIRE_AIRFLOW_DIAGNOSTICS_LEN];
    uint8_t packet[sizeof(previous)] = {WIRE_VERSION};
    if (input->mic_airflow_enabled) {
        packet[1] = 1 | (input->mic_airflow_available ? 2 : 0) | (toy->mic_airflow_calibrated ? 4 : 0) |
                    (toy->mic_airflow_active ? 8 : 0);
        packet[2] = toy->flow_source;
        write_u16(packet + 4, input->mic_airflow_available ? input->mic_airflow_low : 0);
        write_u16(packet + 6, input->mic_airflow_available ? input->mic_airflow_total : 0);
        write_u16(packet + 8, toy->mic_airflow_threshold);
    }
    if (memcmp(previous, packet, sizeof(packet)) != 0) {
        memcpy(previous, packet, sizeof(packet));
        connectivity_ble_publish(CONNECTIVITY_BLE_AIRFLOW_DIAGNOSTICS, packet, sizeof(packet));
    }
}

static bool guide_active(const toy_t *toy)
{
    return toy != NULL && toy->phase != TOY_IDLE && toy->phase != TOY_COMPLETE;
}

static void publish_guide(const toy_t *toy)
{
    static uint8_t previous[3];
    const bool running = guide_active(toy);
    const uint8_t mask = ((1u << TOY_GUIDE_COUNT) - 1) | WIRE_GUIDE_FINITE_SUPPORTED |
                         (running && toy->guide_mode == GUIDE_THREE_ROUNDS ? WIRE_GUIDE_FINITE_RUNNING : 0);
    const uint8_t packet[sizeof(previous)] = {WIRE_VERSION, mask, running ? toy->guide_preset : UINT8_MAX};
    if (memcmp(previous, packet, sizeof(packet)) != 0) {
        memcpy(previous, packet, sizeof(packet));
        connectivity_ble_publish(CONNECTIVITY_BLE_GUIDE, packet, sizeof(packet));
    }
}

static void publish_guide_timing(const toy_t *toy, uint32_t now)
{
    // 0018 is the saved configuration for the next exercise. 001A is the clock in use now.
    static uint8_t previous[8];
    uint8_t packet[sizeof(previous)] = {WIRE_VERSION};
    if (guide_active(toy)) {
        packet[1] = toy->guide_mode == GUIDE_NOSE ? 1 : toy->guide_mode == GUIDE_THREE_ROUNDS ? 3 : 2;
        packet[2] = toy->inhale_ms / 1000;
        packet[3] = toy->hold_ms / 1000;
        packet[4] = toy->exhale_ms / 1000;
        packet[5] = toy->rest_ms / 1000;
        write_u16(packet + 6, toy_nose_seconds_left(toy, now));
    }
    if (memcmp(previous, packet, sizeof(packet)) != 0) {
        memcpy(previous, packet, sizeof(packet));
        connectivity_ble_publish(CONNECTIVITY_BLE_GUIDE_TIMING, packet, sizeof(packet));
    }
}

static void publish_emotion_profile(const toy_t *toy)
{
    static uint8_t previous[WIRE_EMOTION_PROFILE_LEN];
    uint8_t mode = MODE_IDLE;
    if (toy->recording) {
        mode = MODE_RECORD;
    } else if (guide_active(toy)) {
        mode = MODE_GUIDE;
    } else if (toy->feed_waiting) {
        mode = MODE_FEED;
    }
    uint8_t packet[sizeof(previous)] = {
        WIRE_VERSION, toy->emotion, mode, 0, 0, 0, 0,
        toy->color_target.channel[0], toy->color_target.channel[1], toy->color_target.channel[2],
    };
    write_u16(packet + 3, (uint16_t)toy->valence);
    write_u16(packet + 5, toy->arousal);
    if (memcmp(previous, packet, sizeof(packet)) != 0) {
        memcpy(previous, packet, sizeof(packet));
        connectivity_ble_publish(CONNECTIVITY_BLE_EMOTION_PROFILE, packet, sizeof(packet));
    }
}

static uint8_t legacy_breath_count(uint32_t count)
{
    return count > UINT8_MAX ? UINT8_MAX : (uint8_t)count;
}

static void publish_state(const toy_t *toy, const bsp_inputs_t *input, const bsp_outputs_t *output,
                          uint32_t now, bool mic_standby)
{
    const uint8_t flags = (output->motor ? 1 : 0) | (toy->squeeze ? 2 : 0) |
                          (bsp_sim_available() ? 4 : 0) | (toy->reminder ? 8 : 0) | (toy->feed_waiting ? 16 : 0) |
                          (toy->recording ? 32 : 0) | 64 | (mic_standby ? 128 : 0);
    uint8_t packet[WIRE_STATE_LEN] = {
        WIRE_VERSION, toy->phase, toy->emotion, legacy_breath_count(toy->count), input->battery, output->brightness,
        output->halo, output->red, output->green, output->blue, flags,
    };
    write_u16(packet + 11, toy->pressure_valid ? toy->pressure : BSP_PRESSURE_UNAVAILABLE);
    write_u16(packet + 13, toy->peak_valid ? toy->peak : BSP_PRESSURE_UNAVAILABLE);
    write_u16(packet + 15, toy_remaining(toy, now));
    connectivity_ble_publish(CONNECTIVITY_BLE_STATE, packet, sizeof(packet));

    // Reuse the same snapshot, replacing the legacy one-byte count with a u32.
    uint8_t extended[WIRE_STATE_EXTENDED_LEN];
    memcpy(extended, packet, 3);
    write_u32(extended + 3, toy->count);
    memcpy(extended + 7, packet + 4, sizeof(packet) - 4);
    connectivity_ble_publish(CONNECTIVITY_BLE_STATE_EXTENDED, extended, sizeof(extended));
    publish_airflow_diagnostics(toy, input);
    publish_guide(toy);
    publish_guide_timing(toy, now);
}

static void publish_breath_observation(const toy_breath_t *breath, uint32_t sequence)
{
    uint8_t packet[WIRE_BREATH_OBSERVATION_LEN] = {WIRE_VERSION};
    if (breath != NULL) {
        packet[1] = breath_observation_flags(breath->valid, breath->preset);
    }
    memcpy(packet + 2, breath_boot_nonce, sizeof(breath_boot_nonce));
    write_u32(packet + 10, sequence);
    write_u16(packet + 14, breath != NULL && breath->peak_valid ? breath->peak : BSP_PRESSURE_UNAVAILABLE);
    connectivity_ble_publish(CONNECTIVITY_BLE_BREATH_OBSERVATION, packet, sizeof(packet));
}

static void report_breath(const toy_breath_t *breath, toy_phase_t next_phase, uint8_t battery, uint32_t *sequence)
{
    const uint64_t now = uptime_ms();
    const uint32_t age = (uint32_t)now - breath->completed_at;
    const uint64_t completed_at = now - age;
    ++*sequence;
    const int16_t peak = breath->peak_valid ? breath->peak : BSP_PRESSURE_UNAVAILABLE;
    breath_history_append(*sequence, completed_at, breath->valid, peak, breath->preset);
    if (breath_archive_writable) {
        const uint8_t flags = breath_observation_flags(breath->valid, breath->preset);
        const esp_err_t result = breath_archive_submit(*sequence, completed_at, flags, peak);
        if (result != ESP_OK) {
            ESP_LOGW("app", "Could not queue breath archive record: %s", esp_err_to_name(result));
        }
    }
    uint8_t packet[WIRE_BREATH_LEN] = { WIRE_VERSION, legacy_breath_count(breath->count), breath->valid, 0, 0,
                                       battery, next_phase };
    write_u16(packet + 3, peak);
    write_u16(packet + 7, (uint16_t)*sequence);
    connectivity_ble_publish(CONNECTIVITY_BLE_BREATH, packet, sizeof(packet));
    publish_breath_observation(breath, *sequence);
}

static void publish_diagnostics(bool board_capturing)
{
    const bsp_diagnostics_t diag = bsp_read_diagnostics();
#if defined(CONFIG_TOY_BSP_REQUIRE_MIC_ON_STARTUP) && !defined(CONFIG_TOY_BSP_USE_MOCK)
    atomic_store(&startup_mic_ready, diag.mic_ready);
    atomic_store(&startup_mic_samples, diag.mic_samples);
#endif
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

    static uint8_t previous[WIRE_MIC_FAULTS_LEN];
    const uint8_t mic_flags = (diag.mic_ready ? 1 : 0) | WIRE_MIC_BOARD_CAPTURE_SUPPORTED |
                              (board_capturing ? WIRE_MIC_BOARD_CAPTURING : 0);
    uint8_t faults[sizeof(previous)] = { WIRE_VERSION, mic_flags, diag.mic_capture_fault };
    write_u32(faults + 3, diag.mic_dma_overruns);
    write_u32(faults + 7, diag.mic_fifo_overruns);
    write_u32(faults + 11, diag.mic_read_errors);
    if (memcmp(previous, faults, sizeof(faults)) != 0) {
        memcpy(previous, faults, sizeof(faults));
        connectivity_ble_publish(CONNECTIVITY_BLE_MIC_FAULTS, faults, sizeof(faults));
    }
}

static void publish_peripherals(const bsp_inputs_t *input)
{
    static uint8_t previous[9];
    const bsp_peripherals_t hardware = bsp_read_peripherals();
    const bool sdp31_valid = hardware.sdp31_configured && input->pressure_available;
    const uint8_t flags = (hardware.led_ready ? 1 : 0) | (hardware.motor_ready ? 2 : 0) |
                          (hardware.fsr_ready ? 4 : 0) | (hardware.fsr_sample_valid ? 8 : 0) |
                          (hardware.motor_active ? 16 : 0) | (hardware.sdp31_configured ? 32 : 0) |
                          (sdp31_valid ? 64 : 0) | (hardware.battery_configured ? 128 : 0);
    uint8_t packet[sizeof(previous)] = {WIRE_VERSION, flags, 0, 0, hardware.fsr_sample_valid ? input->squeeze : 0};
    write_u16(packet + 2, hardware.fsr_sample_valid ? hardware.fsr_raw : UINT16_MAX);
    write_u16(packet + 5, sdp31_valid ? input->pressure_pa : BSP_PRESSURE_UNAVAILABLE);
    write_u16(packet + 7, hardware.battery_configured ? hardware.battery_mv : BSP_BATTERY_MV_UNAVAILABLE);
    if (memcmp(previous, packet, sizeof(packet)) != 0) {
        memcpy(previous, packet, sizeof(packet));
        connectivity_ble_publish(CONNECTIVITY_BLE_PERIPHERALS, packet, sizeof(packet));
    }
}

static void publish_audio_status(const audio_store_status_t *status)
{
    static uint8_t previous[WIRE_AUDIO_STATUS_LEN];
    static uint8_t previous_extended[WIRE_AUDIO_STATUS_EXTENDED_LEN];
    const bool force = record_status_dirty;
    record_status_dirty = false;
    const uint8_t activity = (status->ready ? 1 : 0) | (status->recording ? 2 : 0) | (status->stopping ? 4 : 0) |
                             (bsp_sim_available() ? 0 : 32) | (status->usb_capture ? 128 : 0);
    uint8_t packet[WIRE_AUDIO_STATUS_EXTENDED_LEN] = {WIRE_VERSION, activity | 8 | 16 | 64};
    write_u16(packet + 2, status->count);
    write_u32(packet + 4, status->free_bytes);
    write_u32(packet + 8, status->latest_id);
    write_u32(packet + 12, record_request_error ? record_request_error : status->last_error);
    if (force || memcmp(previous, packet, sizeof(previous)) != 0) {
        memcpy(previous, packet, sizeof(previous));
        connectivity_ble_publish(CONNECTIVITY_BLE_AUDIO_STATUS, packet, sizeof(previous));
    }
    // The extended status uses the legacy feature bits for the storage mode.
    packet[1] = activity | ((status->mode & 3) << 3) | ((status->mode & 4) << 4);
    if (status->mode != AUDIO_STORE_NORMAL) {
        write_u32(packet + 12, status->protection_error);
    }
    if (status->mode == AUDIO_STORE_RECLAIM_ONLY) {
        write_u32(packet + 16, status->reclaim_before_id);
    }
    if (force || memcmp(previous_extended, packet, sizeof(packet)) != 0) {
        memcpy(previous_extended, packet, sizeof(packet));
        connectivity_ble_publish(CONNECTIVITY_BLE_AUDIO_STATUS_EXTENDED, packet, sizeof(packet));
    }
}

static void publish_clip_delete(void)
{
    static uint8_t previous[WIRE_DELETE_LEN];
    uint8_t packet[WIRE_DELETE_LEN] = {WIRE_VERSION, clip_delete.state};
    write_u32(packet + 2, clip_delete.id);
    write_u32(packet + 6, clip_delete.token);
    write_u32(packet + 10, clip_delete_result);
    if (memcmp(previous, packet, sizeof(packet)) != 0) {
        memcpy(previous, packet, sizeof(packet));
        connectivity_ble_publish(CONNECTIVITY_BLE_AUDIO_DELETE, packet, sizeof(packet));
    }
}

static nose_mode_t nose_mode(const toy_t *toy)
{
    if (toy->recording) {
        return NOSE_RECORDING;
    }
    return toy->phase == TOY_IDLE ? NOSE_IDLE : NOSE_GUIDING;
}

void app_enable_idle_sleep(void)
{
    // Canteen keeps BLE available while the microphone enters standby.
    if (!CANTEEN_V12) atomic_store(&idle_sleep_enabled, true);
}

#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
typedef struct {
    uint32_t last_input_at, last_attempt_at;
    bool resume_pending;
} idle_sleep_t;

static void resume_radio(idle_sleep_t *power)
{
    const esp_err_t result = connectivity_ble_resume();
    power->resume_pending = result != ESP_OK;
    if (power->resume_pending) {
        ESP_LOGW("app", "BLE resume failed: %s", esp_err_to_name(result));
    }
    power->last_attempt_at = (uint32_t)uptime_ms();
}

// Enter only from quiet standby. No application polls or BLE work run while asleep.
static bool sleep_until_nose(idle_sleep_t *power, uint32_t now)
{
    if (!atomic_load(&idle_sleep_enabled) || now - power->last_input_at < IDLE_SLEEP_MS ||
        now - power->last_attempt_at < SLEEP_RETRY_MS || uxQueueMessagesWaiting(commands) ||
        !reserve_shared_io()) {
        return false;
    }
    power->last_attempt_at = now;
    esp_err_t result = connectivity_ble_suspend(IDLE_SLEEP_MS);
    if (result != ESP_OK) {
        release_shared_io();
        if (result != ESP_ERR_INVALID_STATE) {
            ESP_LOGW("app", "BLE suspend failed: %s", esp_err_to_name(result));
            resume_radio(power);
        }
        return false;
    }
    // A USB host needs a running clock. Leave the peripherals off, but let OTA
    // and wired capture acquire the same reservations between SW4 polls.
    for (;;) {
        result = bsp_sleep_until_nose();
        release_shared_io();
        if (result != ESP_ERR_NOT_FINISHED) break;
        do {
            vTaskDelay(pdMS_TO_TICKS(20));
            if (atomic_load(&toy_restart_state) != TOY_RUNNING) return false;
        } while (!reserve_shared_io());
    }
    if (result != ESP_OK) {
        ESP_LOGW("app", "Light sleep failed: %s", esp_err_to_name(result));
    }
    resume_radio(power);
    power->last_input_at = (uint32_t)uptime_ms();
    return true;
}
#endif

static void run_toy(void *arg)
{
    uint32_t now = (uint32_t)uptime_ms();
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
    idle_sleep_t power = {.last_input_at = now, .last_attempt_at = now};
#endif
    uint32_t last_publish = now;
    uint32_t last_diagnostics = now;
    uint32_t last_audio_publish = now;
    uint32_t breath_sequence = 0;
    uint8_t last_mode = MODE_IDLE;
    TickType_t wake = xTaskGetTickCount();
    toy_t toy;
    nose_t nose = {0};
    toy_init(&toy, now);
    if (TOY_V7_CONTROLS) {
        preferences_load(&toy.settings);
        toy.color_target = toy.color_from = toy.settings.palette[toy.emotion];
        publish_preferences(&toy, false, 0, LED_OK);
        publish_preferences(&toy, true, 0, LED_OK);
        publish_emotion_profile(&toy);
    }
    bsp_outputs_t last_output = toy_outputs(&toy, now);
    if (bsp_led_count()) {
        led_settings_render(&led_state.active, &last_output);
    }
    bsp_write_outputs(&last_output);
    const bsp_inputs_t initial_input = bsp_read_inputs(now);
    bool last_airflow = initial_input.airflow_active;
    bool last_nose_down = initial_input.nose_down;
    bool standby = false;
    bool last_mic_standby = bsp_mic_in_standby();
    publish_state(&toy, &initial_input, &last_output, now, last_mic_standby);
    publish_diagnostics(false);
    publish_peripherals(&initial_input);
    audio_store_status_t audio = audio_store_status();
    uint32_t last_capture_sequence = audio.capture_sequence;
    publish_audio_status(&audio);
    xSemaphoreGive((SemaphoreHandle_t)arg);

    for (;;) {
        now = (uint32_t)uptime_ms();
        discard_disconnected_led_preview();
        if (CANTEEN_V12 && lamp_session && lamp_session != connectivity_ble_control_session()) {
            lamp_session = lamp_token = 0;
            lamp_busy = false;
            if (toy.lamp_mode != LAMP_AUTO)
                toy_lamp_set(&toy, LAMP_AUTO, toy.color_target, toy.lamp_level, toy.sensitivity, now);
        }
        const toy_phase_t previous_phase = toy.phase;
        const bool was_recording = toy.recording;
        const bool was_capturing = toy.capturing;
        const bool was_waiting = toy.feed_waiting;
        const bool was_reminding = toy.reminder;
        const toy_emotion_t previous_emotion = toy.emotion;
        // A stop and a start from the same batch must pass through idle on a later tick.
        bool may_start = previous_phase == TOY_IDLE && !was_recording;
        audio = audio_store_status();
        if (audio.capture_sequence != last_capture_sequence && !audio.capturing) {
            // A stop during preparation can leave one completed packet between app polls.
            toy_set_recording(&toy, true, true, now);
        }
        last_capture_sequence = audio.capture_sequence;
        toy_set_recording(&toy, audio.recording, audio.capturing, now);
        may_start &= !toy.recording;
        bool cancel_gesture = nose_set_mode(&nose, nose_mode(&toy));
        const bool delete_was_waiting = clip_delete.state == CLIP_DELETE_WAITING;
        bool interaction = false;
        stop_breath_t stopped = {0};
        input_poll_t poll = {0};
        command_t command;
        command_t feed_commands[QUEUE_DEPTH];
        unsigned feed_count = 0;
        for (unsigned i = 0; i < QUEUE_DEPTH && xQueueReceive(commands, &command, 0); ++i) {
            if (command.bytes[1] >= CMD_FEED_START && command.bytes[1] <= CMD_FEED_CANCEL) {
                feed_commands[feed_count++] = command;
                continue;
            }
            const bool accepted = handle_command(&toy, &command, now, &last_mode, &poll, &stopped, may_start);
            interaction |= accepted;
            const nose_mode_t mode = nose_mode(&toy);
            may_start &= mode == NOSE_IDLE;
            cancel_gesture |= nose_set_mode(&nose, mode);
            // An explicit stop cancels any press still awaiting release.
            if (TOY_V7_CONTROLS && accepted &&
                ((command.bytes[1] == CMD_STOP && mode != NOSE_RECORDING) ||
                 (command.bytes[1] == CMD_STOP_RECORDING && mode != NOSE_GUIDING))) {
                cancel_gesture = true;
            }
        }
        poll_inputs(&poll);
        const bsp_inputs_t input = poll.input;
        now = poll.at;
        interaction |= input.nose_pressed || input.airflow_active != last_airflow;
        if (TOY_V7_CONTROLS && input.nose_pressed && !connectivity_ble_control_session()) {
            connectivity_ble_request_discovery();
        }
        last_airflow = input.airflow_active;
        nose_gesture_t gesture = NOSE_NO_GESTURE;
        if (delete_was_waiting || clip_delete.state == CLIP_DELETE_WAITING) {
            // The delete confirmation exclusively owns the button.
            nose = (nose_t){.mode = nose.mode};
            const bool idle = toy.phase == TOY_IDLE && !toy.recording;
            if (clip_delete_confirm(&clip_delete, now, connectivity_ble_control_session(), idle, input.nose_down)) {
                clip_delete_result = audio_store_delete(clip_delete.id);
                clip_delete.state = clip_delete_result == ESP_OK ? CLIP_DELETE_DONE : CLIP_DELETE_FAILED;
                // Update the readable catalog status before publishing the terminal result.
                audio = audio_store_status();
                publish_audio_status(&audio);
                last_audio_publish = now;
            }
        } else {
            if (cancel_gesture) nose.pending = false;
            gesture = nose_gesture(&nose, input.nose_pressed && !cancel_gesture, input.nose_down, now);
        }
        publish_clip_delete();
        if (gesture == NOSE_RECORD_RELEASE) {
            stop_recording();
        } else if (gesture == NOSE_SHORT_PRESS || gesture == NOSE_LONG_PRESS) {
            if (toy.phase != TOY_IDLE) {
                stop_guide(&toy, now, &poll, &stopped);
                if (CANTEEN_V12 && gesture == NOSE_LONG_PRESS) {
                    start_recording(&toy, 0, now, true);
                    nose.recording_held = toy.recording;
                }
            } else if (gesture == NOSE_LONG_PRESS) {
                start_recording(&toy, 0, now, may_start);
                nose.recording_held = toy.recording;
            } else if (may_start) {
                toy_start_nose_guide(&toy, now);
            }
        }
        nose_set_mode(&nose, nose_mode(&toy));
        // Complete a physical recording gesture before applying a queued feed result in this tick.
        for (unsigned i = 0; i < feed_count; ++i) {
            interaction |= handle_command(&toy, &feed_commands[i], now, &last_mode, &poll, &stopped, may_start);
        }
        if (stopped.ready) {
            report_breath(&stopped.breath, TOY_IDLE, input.battery, &breath_sequence);
        }
        toy_breath_t breath;
        if (toy_step(&toy, &input, now, &breath)) {
            report_breath(&breath, toy.phase, input.battery, &breath_sequence);
        }
        nose_set_mode(&nose, nose_mode(&toy));
        refresh_feed_transaction(&toy, now, connectivity_ble_control_session());
        const bool next_standby = toy_update_standby(&toy, now, interaction);
        const bool standby_changed = standby != next_standby;
        if (standby_changed) {
            bsp_set_standby(next_standby);
            standby = next_standby;
        }
        const bool mic_standby = bsp_mic_in_standby();
        const bool mic_changed = mic_standby != last_mic_standby;
        const uint32_t telemetry_ms = mic_standby ? 1000 : 200;
        last_mic_standby = mic_standby;
        if (toy.capturing && (CANTEEN_V12 || !TOY_V7_CONTROLS)) {
            toy_update_recording_light(&toy, audio.capture_level);
        }
        bsp_outputs_t output = toy_outputs(&toy, now);
        if (standby && !CANTEEN_V12) {
            output.brightness = TOY_V7_CONTROLS ? toy.settings.preferences.standby : 0;
            if (!TOY_V7_CONTROLS) output.halo = 0;
        }
        if (bsp_led_count()) {
            led_settings_render(&led_state.active, &output);
        }
        const bool motor_changed = output.motor != last_output.motor;
        const bool capture_changed = toy.capturing != was_capturing;
        bsp_write_outputs(&output);
        last_output = output;
        publish_emotion_profile(&toy);
        if (CANTEEN_V12) publish_lamp(&toy);
        if (standby_changed || mic_changed || now - last_publish >= telemetry_ms ||
            toy.phase != previous_phase || toy.recording != was_recording ||
            capture_changed || toy.feed_waiting != was_waiting || motor_changed ||
            (TOY_V7_CONTROLS && (toy.emotion != previous_emotion || toy.reminder != was_reminding))) {
            publish_state(&toy, &input, &output, now, mic_standby);
            last_publish = now;
        }
        publish_feed_status();
        if (now - last_audio_publish >= 200 ||
            (TOY_V7_CONTROLS && (record_status_dirty || toy.recording != was_recording || capture_changed))) {
            audio = audio_store_status();
            publish_audio_status(&audio);
            last_audio_publish = now;
        }
        const bool diagnostics_due = mic_changed || now - last_diagnostics >= telemetry_ms;
        if (diagnostics_due || capture_changed || (TOY_V7_CONTROLS && input.nose_down != last_nose_down)) {
            publish_diagnostics(toy.capturing);
            last_diagnostics = now;
        }
        if (diagnostics_due || motor_changed) {
            publish_peripherals(&input);
        }
#ifdef CONFIG_TOY_BSP_POCKET_SHAN_V12
        // Count from the last gesture/command, not from the end of a 90 s guide.
        if (interaction || input.nose_down || last_nose_down) power.last_input_at = now;
        if (power.resume_pending && now - power.last_attempt_at >= SLEEP_RETRY_MS &&
            toy.phase == TOY_IDLE && !toy.recording && !input.nose_down && !nose.pending) {
            resume_radio(&power);
            wake = xTaskGetTickCount();
        } else if (standby && mic_standby && !input.nose_down && !nose.pending &&
                   clip_delete.state != CLIP_DELETE_WAITING && !power.resume_pending &&
                   atomic_load(&toy_restart_state) == TOY_RUNNING && sleep_until_nose(&power, now)) {
            // The BSP consumes the wake gesture through release. Refresh all
            // outputs on the next poll using the normal standby exit path.
            toy_update_standby(&toy, power.last_input_at, true);
            wake = xTaskGetTickCount();
            continue;
        }
#endif
        last_nose_down = input.nose_down;
        // Finish this tick's observations before the restart handler queues its flush barrier.
        if (atomic_load(&toy_restart_state) == TOY_RESTART_REQUESTED) {
            const uint32_t shutdown_now = (uint32_t)uptime_ms();
            // An exhale can end after the last poll. Settle it using only the samples already processed.
            if (toy.phase == TOY_EXHALE && toy_remaining(&toy, shutdown_now) == 0 &&
                toy_stop(&toy, NULL, shutdown_now, &breath)) {
                report_breath(&breath, TOY_IDLE, input.battery, &breath_sequence);
            }
            atomic_store(&toy_restart_state, TOY_RESTART_QUIESCED);
            for (;;) {
                vTaskSuspend(NULL);
            }
        }
        // The microphone produces a window every 20 ms. Poll between windows in acoustic training.
        const bool acoustic_training = input.mic_airflow_enabled && input.airflow_unavailable &&
                                       (toy.phase == TOY_CALIBRATE || toy.phase == TOY_EXHALE);
        const bool fast_poll = acoustic_training || (TOY_V7_CONTROLS && !standby);
        const TickType_t period = pdMS_TO_TICKS(fast_poll ? 10 : 20);
        vTaskDelayUntil(&wake, period ? period : 1);
    }
}

esp_err_t app_start(void)
{
    commands = xQueueCreateStatic(QUEUE_DEPTH, sizeof(command_t), queue_data, &queue_storage);
    audio_store_set_live_sink(connectivity_ble_offer_audio);
    const esp_err_t storage_result = audio_store_init();
    if (storage_result != ESP_OK) {
        ESP_LOGW("app", "Audio storage unavailable: %s", esp_err_to_name(storage_result));
    }
    esp_fill_random(breath_boot_nonce, sizeof(breath_boot_nonce));
    breath_history_init(breath_boot_nonce);
    atomic_store(&toy_restart_state, TOY_RUNNING);
    breath_archive_writable = false;
    if (!bsp_sim_available()) {
        const esp_err_t archive_result = breath_archive_init(breath_boot_nonce);
        breath_archive_writable = archive_result == ESP_OK;
        if (!breath_archive_writable) {
            ESP_LOGW("app", "Breath archive writes unavailable: %s", esp_err_to_name(archive_result));
        }
    }
    publish_breath_observation(NULL, 0);
    publish_clip_delete();
    publish_feed_status();
    publish_guide(NULL);
    publish_guide_timing(NULL, 0);
    toy_t initial;
    toy_init(&initial, (uint32_t)uptime_ms());
    publish_emotion_profile(&initial);
    initialize_led_settings();
    const esp_err_t result = connectivity_ble_start("Zhihu-S3", queue_command, transfer_audio, transfer_breath_history,
                                                    transfer_breath_archive, queue_canteen_command);
    if (result != ESP_OK) {
        return result;
    }
    SemaphoreHandle_t ready = xSemaphoreCreateBinaryStatic(&ready_storage);
    // On V12 the toy task also reinitializes the controller and GATT services after wake.
    if (xTaskCreate(run_toy, "toy", TOY_V7_CONTROLS ? 8192 : 5120, ready, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    // A timeout waiting for ready does not stop the producer; protect its records on a recovery reboot too.
    if (breath_archive_writable) {
        const esp_err_t shutdown_result = esp_register_shutdown_handler(flush_breath_archive);
        if (shutdown_result != ESP_OK) {
            ESP_LOGW("app", "Breath archive flush hook unavailable: %s", esp_err_to_name(shutdown_result));
        }
    }
    if (xSemaphoreTake(ready, pdMS_TO_TICKS(APP_START_TIMEOUT_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t app_check_startup_microphone(void)
{
#if defined(CONFIG_TOY_BSP_REQUIRE_MIC_ON_STARTUP) && !defined(CONFIG_TOY_BSP_USE_MOCK)
    // The app task published the initial snapshot before signalling readiness.
    if (!atomic_load(&startup_mic_ready)) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint64_t deadline = uptime_ms() + MIC_STARTUP_TIMEOUT_MS;
    uint32_t last_samples = atomic_load(&startup_mic_samples);
    unsigned advances = 0;
    for (uint64_t now = uptime_ms(); now < deadline; now = uptime_ms()) {
        const uint32_t samples = atomic_load(&startup_mic_samples);
        if (samples != last_samples) {
            last_samples = samples;
            if (++advances == MIC_STARTUP_PROGRESS_REPORTS) {
                return ESP_OK;
            }
        }
        const uint64_t remaining = deadline - now;
        const TickType_t ticks = pdMS_TO_TICKS(remaining < MIC_STARTUP_POLL_MS ? remaining : MIC_STARTUP_POLL_MS);
        vTaskDelay(ticks ? ticks : 1);
    }
    return ESP_ERR_TIMEOUT;
#else
    return ESP_OK;
#endif
}

bool app_reserve_usb_capture(void)
{
    if (!breath_archive_reserve_usb_capture()) {
        return false;
    }
    if (!audio_store_reserve_usb_capture()) {
        breath_archive_release_usb_capture();
        return false;
    }
    return true;
}

void app_release_usb_capture(void)
{
    audio_store_release_usb_capture();
    breath_archive_release_usb_capture();
}

bool app_reserve_firmware_update(void)
{
    return audio_store_reserve_update();
}

void app_release_firmware_update(void)
{
    audio_store_release_update();
}
