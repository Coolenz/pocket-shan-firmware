#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

enum { AUDIO_STORE_MAX_SECONDS = 60, AUDIO_STORE_SHA256_BYTES = 32 };

typedef enum {
    AUDIO_STORE_NORMAL = 0,
    AUDIO_STORE_RECOVERY_READ_ONLY = 1,
    AUDIO_STORE_RECLAIM_ONLY = 2,
    AUDIO_STORE_RECLAIM_PUBLISHING = 3,
    AUDIO_STORE_SEQUENCE_PROTECTED = 4,
    AUDIO_STORE_IDS_EXHAUSTED = 5,
    AUDIO_STORE_OTA_RESERVED = 6,
} audio_store_mode_t;

typedef struct {
    bool ready;
    bool recording;  // Reserved from the start request through file commit or error cleanup.
    bool capturing;  // The encoder has received audio and capture is ongoing.
    bool stopping;  // An active recording has been asked to stop or is being saved.
    bool usb_capture;  // USB holds the microphone for an uncompressed recording.
    uint16_t count;
    uint16_t capture_level;  // Mean absolute 16-bit PCM level of the latest accepted frame, zero when stale or inactive.
    uint32_t free_bytes, latest_id;
    uint32_t capture_sequence;  // Advances once after the first audio packet is accepted, even if capture ends immediately.
    esp_err_t last_error;
    audio_store_mode_t mode;
    esp_err_t protection_error;  // Persistent storage cause while mode restricts write access.
    uint32_t reclaim_before_id;  // In RECLAIM_ONLY, only acknowledged IDs below this value may be removed.
} audio_store_status_t;

typedef struct { uint32_t id, bytes; } audio_store_clip_t;
typedef struct {
    uint32_t sample_count;
    uint8_t emotion;
    bool has_color;
    uint8_t rgb[3];
} audio_store_metadata_t;

// Install before starting the recorder. Bytes are provisional until the clip is published.
// The sink runs in the encoder task and must return immediately without retaining data.
typedef void (*audio_store_live_sink_t)(uint32_t id, uint32_t offset, const uint8_t *data, size_t length);
void audio_store_set_live_sink(audio_store_live_sink_t sink);

esp_err_t audio_store_init(void);
esp_err_t audio_store_record(unsigned seconds, uint8_t emotion);
// Copies the optional RGB value before starting asynchronous capture.
esp_err_t audio_store_record_with_color(unsigned seconds, uint8_t emotion, const uint8_t rgb[3]);
// Start the longest whole-second recording allowed by available space, up to AUDIO_STORE_MAX_SECONDS.
esp_err_t audio_store_record_available(uint8_t emotion, const uint8_t rgb[3]);
esp_err_t audio_store_stop(void);
// Reserve the microphone before the USB capture starts, even on boards without the audio partition.
bool audio_store_reserve_usb_capture(void);
void audio_store_release_usb_capture(void);
// Reserve firmware update access and prevent a new recording until the reservation is released.
bool audio_store_reserve_update(void);
void audio_store_release_update(void);
audio_store_status_t audio_store_status(void);
esp_err_t audio_store_list(unsigned skip, audio_store_clip_t *clips, size_t max, size_t *count);
// List up to max clips in ascending ID order, strictly after after_id. Use zero for the first page.
esp_err_t audio_store_list_after(uint32_t after_id, audio_store_clip_t *clips, size_t max, size_t *count);
// Returns ESP_ERR_NOT_FOUND for clips without matching metadata; storage I/O failures return ESP_FAIL.
// With include_color, missing or invalid RGB still yields valid base metadata with has_color clear.
esp_err_t audio_store_metadata(uint32_t id, bool include_color, audio_store_metadata_t *metadata);
// Returns ESP_ERR_NOT_FOUND when a stored digest is absent or does not match the clip binding.
esp_err_t audio_store_fingerprint(uint32_t id, uint32_t *bytes, uint8_t digest[AUDIO_STORE_SHA256_BYTES]);
esp_err_t audio_store_read(uint32_t id, uint32_t offset, uint8_t *data, size_t capacity, size_t *count);
// Confirms receipt of the complete file. The clip and its recording metadata stay on the board.
esp_err_t audio_store_acknowledge(uint32_t id, uint32_t bytes);
esp_err_t audio_store_sync_state(uint32_t id, bool *synced);
// Check the current deletion policy and matching receipt without modifying storage.
esp_err_t audio_store_check_delete(uint32_t id);
// Delete an individually acknowledged clip while the recorder is idle.
esp_err_t audio_store_delete(uint32_t id);
