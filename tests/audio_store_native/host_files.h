#pragma once

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    HOST_METADATA_RENAME, HOST_COLOR_RENAME, HOST_AUDIO_RENAME, HOST_MARKER_UNLINK,
    HOST_INTENT_OPEN, HOST_MARKER_OPEN, HOST_CATALOG_READ_ERRORS, HOST_DIGEST_OPEN, HOST_ACTION_COUNT,
};
extern unsigned host_actions[HOST_ACTION_COUNT];
extern unsigned host_color_rename_failures;
extern unsigned host_marker_write_failures;
extern bool host_assert_read_only;
extern bool host_fail_receipt_open;
extern bool host_fail_receipt_rename;
extern bool host_fail_catalog_list;
extern const char *const *host_catalog_order;
void host_probe_clip_mutation(const char *path);

// Mount the real audio store inside the test process's temporary working directory.
static inline const char *host_path(const char *path)
{
    return strcmp(path, "/audio") == 0 || strncmp(path, "/audio/", 7) == 0 ? path + 1 : path;
}

static inline int host_fail_at(const char *point)
{
    const char *configured = getenv("TOY_TEST_AUDIO_FAULT");
    return configured && strcmp(configured, point) == 0;
}

static inline struct dirent *host_readdir(DIR *dir)
{
    static struct dirent forced_entry;
    struct dirent *entry;
    if (host_catalog_order) {
        if (!*host_catalog_order) {
            return NULL;
        }
        snprintf(forced_entry.d_name, sizeof(forced_entry.d_name), "%s", *host_catalog_order++);
        entry = &forced_entry;
    } else {
        entry = readdir(dir);
    }
    if (entry && strcmp(entry->d_name, "00000002.opus") == 0 &&
        (host_fail_catalog_list || host_fail_at("catalog-eio") ||
         (host_fail_at("catalog-eio-once") && !host_actions[HOST_CATALOG_READ_ERRORS]))) {
        ++host_actions[HOST_CATALOG_READ_ERRORS];
        errno = EIO;
        return NULL;
    }
    return entry;
}

static inline void host_crash_at(const char *point)
{
    if (host_fail_at(point) || (strcmp(point, "before-intent") == 0 && host_fail_at("fingerprint-space-before-intent"))) {
        // Emulate loss of the worker and all process state without closing open files.
        _Exit(86);
    }
}

static FILE *host_final_marker_file;
static FILE *host_metadata_writer;
static FILE *host_color_writer;
static FILE *host_color_file;
static FILE *host_footer_file;
static FILE *host_fingerprint_source;
static FILE *host_failed_read;
static bool host_metadata_failed;

static inline bool host_metadata_fault(const char *point)
{
    if (host_metadata_failed || !host_fail_at(point)) {
        return false;
    }
    host_metadata_failed = true;
    errno = EIO;
    return true;
}

static inline bool host_space_tight(void)
{
    struct stat info;
    return stat("audio/00000001.opus", &info) == 0 ||
           (host_fail_at("space-repeated") && stat("audio/00000002.opus", &info) == 0);
}

static inline FILE *host_fopen(const char *path, const char *mode)
{
    assert(!host_assert_read_only || (*mode == 'r' && !strchr(mode, '+')));
    if (*mode == 'w' && strcmp(path, "/audio/sync.tmp") == 0 && host_fail_receipt_open) {
        errno = ENOSPC;
        return NULL;
    }
    if (*mode == 'w' && strcmp(path, "/audio/digest.tmp") == 0) {
        ++host_actions[HOST_DIGEST_OPEN];
        if (host_fail_at("fingerprint-space") || host_fail_at("fingerprint-space-before-intent")) {
            errno = ENOSPC;
            return NULL;
        }
        if (host_fail_at("fingerprint-write-io") ||
            (host_actions[HOST_DIGEST_OPEN] == 1 && host_fail_at("fingerprint-write-once"))) {
            errno = EIO;
            return NULL;
        }
    }
    const bool reading_color = strcmp(mode, "rb") == 0 && strcmp(path, "/audio/00000002.rgb") == 0;
    if (reading_color && host_metadata_fault("rgb-open-io")) {
        return NULL;
    }
    const bool writing_marker = *mode == 'w' && strcmp(path, "/audio/commit.tmp") == 0;
    if (writing_marker) {
        host_crash_at("before-intent");
        ++host_actions[HOST_MARKER_OPEN];
        host_probe_clip_mutation(path);
        if (host_marker_write_failures) {
            --host_marker_write_failures;
            errno = EIO;
            return NULL;
        }
        if (host_fail_at("fail-marker-write") ||
            (host_actions[HOST_MARKER_OPEN] == 1 && host_fail_at("fail-marker-write-once"))) {
            errno = EIO;
            return NULL;
        }
        if ((host_fail_at("space-marker") || host_fail_at("space-repeated") || host_fail_at("space-mixed") ||
             host_fail_at("space-retry-io")) &&
            host_space_tight()) {
            errno = host_fail_at("space-mixed") && host_actions[HOST_MARKER_OPEN] == 1 ? EIO : ENOSPC;
            return NULL;
        }
        if (host_fail_at("space-retry-io")) {
            errno = EIO;
            return NULL;
        }
    }
    if (*mode == 'w' && strcmp(path, "/audio/capture.intent") == 0) {
        ++host_actions[HOST_INTENT_OPEN];
        if (host_fail_at("fail-capture-intent") ||
            (host_actions[HOST_INTENT_OPEN] == 1 && host_fail_at("fail-capture-intent-once"))) {
            errno = EIO;
            return NULL;
        }
    }
    if (*mode == 'w' && strcmp(path, "/audio/capture.tmp") == 0) {
        host_crash_at("before-capture");
    }
    if (*mode == 'w' && strcmp(path, "/audio/metadata.tmp") == 0) {
        host_crash_at("after-intent");
    }
    FILE *file = fopen(host_path(path), mode);
    if (writing_marker) {
        host_final_marker_file = file;
    }
    if (*mode == 'w' && strcmp(path, "/audio/metadata.tmp") == 0) {
        host_metadata_writer = file;
    }
    if (*mode == 'w' && strcmp(path, "/audio/color.tmp") == 0) {
        host_color_writer = file;
    }
    if (reading_color) {
        host_color_file = file;
    }
    if (strcmp(mode, "rb") == 0 && strcmp(path, "/audio/00000002.opus") == 0) {
        host_footer_file = file;
    }
    if (strcmp(mode, "rb") == 0 && strcmp(path, "/audio/00000001.opus") == 0) {
        host_fingerprint_source = file;
    }
    return file;
}

static inline int host_fclose(FILE *file)
{
    const bool final_marker = file == host_final_marker_file;
    const bool color_file = file == host_color_file;
    const bool finish_color = file == host_color_writer;
    if (final_marker) {
        host_final_marker_file = NULL;
    }
    if (color_file) {
        host_color_file = NULL;
    }
    if (finish_color) {
        host_color_writer = NULL;
    }
    if (file == host_metadata_writer) {
        host_metadata_writer = NULL;
    }
    if (file == host_footer_file) {
        host_footer_file = NULL;
    }
    if (file == host_fingerprint_source) {
        host_fingerprint_source = NULL;
    }
    if (file == host_failed_read) {
        host_failed_read = NULL;
    }
    const int result = fclose(file);
    if (result == 0 && final_marker && host_fail_at("marker-close-error-after-write")) {
        errno = EIO;
        return EOF;
    }
    if (result == 0 && color_file && host_metadata_fault("rgb-close-io")) {
        return EOF;
    }
    if (result == 0 && finish_color && host_fail_at("space-color") && host_space_tight()) {
        errno = ENOSPC;
        return EOF;
    }
    return result;
}

static inline size_t host_fread(void *bytes, size_t size, size_t count, FILE *file)
{
    if ((file == host_color_file && host_metadata_fault("rgb-read-io")) ||
        (file == host_fingerprint_source && count > 24 && host_metadata_fault("fingerprint-read-io"))) {
        host_failed_read = file;
        return 0;
    }
    return fread(bytes, size, count, file);
}

static inline int host_ferror(FILE *file)
{
    return file == host_failed_read ? 1 : ferror(file);
}

static inline int host_fseek(FILE *file, long offset, int origin)
{
    if (file == host_footer_file && origin == SEEK_END && offset < 0 && host_metadata_fault("footer-seek-io")) {
        return -1;
    }
    return fseek(file, offset, origin);
}

static inline size_t host_fwrite(const void *bytes, size_t size, size_t count, FILE *file)
{
    if (file == host_metadata_writer && host_fail_at("space-metadata") && host_space_tight()) {
        errno = ENOSPC;
        return 0;
    }
    const uint8_t *page = bytes;
    if (host_fail_at("during-capture") && size == 1 && count >= 27 && memcmp(page, "OggS", 4) == 0 && (page[5] & 4)) {
        assert(fflush(file) == 0);
        host_crash_at("during-capture");
    }
    return fwrite(bytes, size, count, file);
}

static inline int host_rename(const char *source, const char *target)
{
    assert(!host_assert_read_only);
    if (strcmp(source, "/audio/sync.tmp") == 0) {
        host_probe_clip_mutation(source);
        if (host_fail_receipt_rename) {
            errno = EIO;
            return -1;
        }
    }
    const bool is_metadata = strcmp(source, "/audio/metadata.tmp") == 0;
    const bool is_color = strcmp(source, "/audio/color.tmp") == 0;
    const bool is_audio = strcmp(source, "/audio/recording.tmp") == 0 || strcmp(source, "/audio/capture.tmp") == 0;
    const bool is_digest = strcmp(source, "/audio/digest.tmp") == 0;
    if (is_metadata) {
        ++host_actions[HOST_METADATA_RENAME];
    } else if (is_color) {
        ++host_actions[HOST_COLOR_RENAME];
    } else if (is_audio) {
        ++host_actions[HOST_AUDIO_RENAME];
    }
    if (is_color && host_color_rename_failures) {
        --host_color_rename_failures;
        errno = EIO;
        return -1;
    }
    if ((is_metadata && host_actions[HOST_METADATA_RENAME] == 1 && host_fail_at("fail-metadata-once")) ||
        (is_color && (host_fail_at("fail-color") ||
                      (host_actions[HOST_COLOR_RENAME] == 1 && host_fail_at("fail-color-once")))) ||
        (is_audio && host_actions[HOST_AUDIO_RENAME] == 1 && host_fail_at("fail-audio-once"))) {
        errno = EIO;
        return -1;
    }
    if ((is_audio && (host_fail_at("audio-both-names") || host_fail_at("space-rename"))) ||
        (is_digest && host_fail_at("fingerprint-both-names"))) {
        // Model two names becoming visible without deleting either one's bytes.
        FILE *staging = fopen(host_path(source), "rb");
        FILE *published = fopen(host_path(target), "wb");
        assert(staging && published);
        uint8_t buffer[512];
        size_t count;
        while ((count = fread(buffer, 1, sizeof(buffer), staging)) != 0) {
            assert(fwrite(buffer, 1, count, published) == count);
        }
        assert(!ferror(staging) && fclose(staging) == 0 && fclose(published) == 0);
        errno = host_fail_at("space-rename") ? ENOSPC : EIO;
        return -1;
    }
    const int result = rename(host_path(source), host_path(target));
    if (result == 0) {
        if (is_metadata) {
            host_crash_at("after-metadata");
        } else if (is_color) {
            host_crash_at("after-color");
        } else if (is_audio) {
            host_crash_at("after-audio");
            if (host_actions[HOST_AUDIO_RENAME] == 1 && host_fail_at("error-after-audio")) {
                errno = EIO;
                return -1;
            }
        } else if (is_digest) {
            host_crash_at("after-fingerprint");
        }
    }
    return result;
}

static inline int host_unlink(const char *path)
{
    assert(!host_assert_read_only);
    const size_t length = strlen(path);
    if (length >= 5 && strcmp(path + length - 5, ".opus") == 0) {
        host_probe_clip_mutation(path);
    }
    struct stat info;
    if (strcmp(path, "/audio/commit.tmp") == 0 && stat(host_path(path), &info) == 0) {
        ++host_actions[HOST_MARKER_UNLINK];
        if (host_fail_at("fail-marker") ||
            (host_actions[HOST_MARKER_UNLINK] == 1 && host_fail_at("fail-marker-once"))) {
            errno = EIO;
            return -1;
        }
    }
    return unlink(host_path(path));
}

#define fopen(path, mode) host_fopen(path, mode)
#define fclose(file) host_fclose(file)
#define fread(bytes, size, count, file) host_fread(bytes, size, count, file)
#undef ferror
#define ferror(file) host_ferror(file)
#define fseek(file, offset, origin) host_fseek(file, offset, origin)
#define fwrite(bytes, size, count, file) host_fwrite(bytes, size, count, file)
#define opendir(path) opendir(host_path(path))
#define readdir(dir) host_readdir(dir)
#define stat(path, info) stat(host_path(path), info)
#define unlink(path) host_unlink(path)
#define rename(source, target) host_rename(source, target)
