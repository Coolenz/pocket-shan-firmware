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
    HOST_METADATA_RENAME, HOST_COLOR_RENAME, HOST_AUDIO_RENAME, HOST_MARKER_UNLINK, HOST_ACTION_COUNT,
};
extern unsigned host_actions[HOST_ACTION_COUNT];
extern bool host_fail_receipt_rename;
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

static inline void host_crash_at(const char *point)
{
    if (host_fail_at(point)) {
        // Emulate loss of the worker and all process state without closing open files.
        _Exit(86);
    }
}

static inline FILE *host_fopen(const char *path, const char *mode)
{
    if (*mode == 'w' && strcmp(path, "/audio/commit.tmp") == 0) {
        host_crash_at("before-intent");
    }
    if (*mode == 'w' && strcmp(path, "/audio/metadata.tmp") == 0) {
        host_crash_at("after-intent");
    }
    return fopen(host_path(path), mode);
}

static inline int host_rename(const char *source, const char *target)
{
    if (strcmp(source, "/audio/sync.tmp") == 0) {
        host_probe_clip_mutation(source);
        if (host_fail_receipt_rename) {
            errno = EIO;
            return -1;
        }
    }
    const bool is_metadata = strcmp(source, "/audio/metadata.tmp") == 0;
    const bool is_color = strcmp(source, "/audio/color.tmp") == 0;
    const bool is_audio = strcmp(source, "/audio/recording.tmp") == 0;
    if (is_metadata) {
        ++host_actions[HOST_METADATA_RENAME];
    } else if (is_color) {
        ++host_actions[HOST_COLOR_RENAME];
    } else if (is_audio) {
        ++host_actions[HOST_AUDIO_RENAME];
    }
    if ((is_metadata && host_actions[HOST_METADATA_RENAME] == 1 && host_fail_at("fail-metadata-once")) ||
        (is_color && (host_fail_at("fail-color") ||
                      (host_actions[HOST_COLOR_RENAME] == 1 && host_fail_at("fail-color-once")))) ||
        (is_audio && host_actions[HOST_AUDIO_RENAME] == 1 && host_fail_at("fail-audio-once"))) {
        errno = EIO;
        return -1;
    }
    if (is_audio && host_fail_at("audio-both-names")) {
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
        errno = EIO;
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
        }
    }
    return result;
}

static inline int host_unlink(const char *path)
{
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
#define opendir(path) opendir(host_path(path))
#define stat(path, info) stat(host_path(path), info)
#define unlink(path) host_unlink(path)
#define rename(source, target) host_rename(source, target)
