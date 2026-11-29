#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#include <glib.h>
#include "capture.h"
#include "recording_store.h"
#include "storage.h"

#define PENDING_ARCHIVES "~pendingArchives"
#define LIVE_KEY "mediaKey"
#define LOG(fmt, args...) { syslog(LOG_INFO, fmt, ## args); printf(fmt, ## args); }
#define LOG_WARN(fmt, args...) { syslog(LOG_WARNING, fmt, ## args); printf(fmt, ## args); }

static cJSON* recording_state = NULL;
/* Recursive: capture takes the lock and then calls helpers that take it too. */
static GRecMutex recording_mutex;

static void set_number(cJSON* object, const char* name, double value) {
    cJSON* item = cJSON_GetObjectItem(object, name);
    if (item) {
        cJSON_SetNumberValue(item, value);
    } else {
        cJSON_AddNumberToObject(object, name, value);
    }
}

static cJSON* load_state(void) {
    char path[1024];
    if (!storage_recordings_path(path, sizeof(path))) {
        LOG_WARN("%s: Failed to build recordings path\n", __func__);
        return cJSON_CreateObject();
    }

    gchar* json = NULL;
    GError* error = NULL;
    if (!g_file_get_contents(path, &json, NULL, &error)) {
        if (!g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
            LOG_WARN("%s: %s\n", __func__, error->message);
        }
        g_error_free(error);
        return cJSON_CreateObject();
    }

    cJSON* state = cJSON_Parse(json);
    g_free(json);
    if (!cJSON_IsObject(state)) {
        LOG_WARN("%s: Invalid recording state in %s\n", __func__, path);
        cJSON_Delete(state);
        return cJSON_CreateObject();
    }
    return state;
}

static int save_state(void) {
    char error[256];
    char path[1024];
    if (!storage_ensure_root(error, sizeof(error))) {
        LOG_WARN("%s: %s\n", __func__, error);
        return 0;
    }

    if (!storage_recordings_path(path, sizeof(path))) {
        LOG_WARN("%s: Failed to build recordings path\n", __func__);
        return 0;
    }

    char* json = cJSON_PrintUnformatted(recording_state);
    if (!json) {
        return 0;
    }

    GError* write_error = NULL;
    int saved = g_file_set_contents_full(path, json, -1,
                                        G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE,
                                        0644, &write_error);
    if (!saved) {
        LOG_WARN("%s: %s\n", __func__, write_error->message);
        g_error_free(write_error);
    }
    free(json);
    return saved;
}

static int ensure_profile_frame_dirs(const char* profile_id) {
    char error[256];
    char profiles_dir[1024];
    char profile_dir[1024];
    char frames_dir[1024];

    if (!storage_profiles_dir(profiles_dir, sizeof(profiles_dir)) ||
        !storage_profile_dir(profile_dir, sizeof(profile_dir), profile_id) ||
        !storage_frames_dir(frames_dir, sizeof(frames_dir), profile_id)) {
        LOG_WARN("%s: Failed to build frame directories for %s\n", __func__, profile_id);
        return 0;
    }

    if (!storage_ensure_directory(profiles_dir, error, sizeof(error)) ||
        !storage_ensure_directory(profile_dir, error, sizeof(error)) ||
        !storage_ensure_directory(frames_dir, error, sizeof(error))) {
        LOG_WARN("%s: %s\n", __func__, error);
        return 0;
    }

    return 1;
}

int recording_store_init(void) {
    g_rec_mutex_lock(&recording_mutex);
    if (recording_state) {
        cJSON_Delete(recording_state);
    }
    recording_state = load_state();
    int ok = recording_state != NULL;
    g_rec_mutex_unlock(&recording_mutex);
    return ok;
}

/* Caller must hold recording_mutex. */
static cJSON* recording_state_locked(void) {
    if (!recording_state) {
        recording_state = load_state();
    }
    return recording_state;
}

cJSON* recording_store_snapshot(void) {
    g_rec_mutex_lock(&recording_mutex);
    cJSON* copy = cJSON_Duplicate(recording_state_locked(), 1);
    cJSON_DeleteItemFromObjectCaseSensitive(copy, PENDING_ARCHIVES);
    for (cJSON* item = copy ? copy->child : NULL, *next; item; item = next) {
        next = item->next;
        if (cJSON_GetObjectItem(item, "frames") == NULL) {
            cJSON_Delete(cJSON_DetachItemViaPointer(copy, item));
        } else {
            cJSON_DeleteItemFromObjectCaseSensitive(item, LIVE_KEY);
        }
    }
    g_rec_mutex_unlock(&recording_mutex);
    return copy ? copy : cJSON_CreateObject();
}

cJSON* recording_store_get_copy(const char* profile_id) {
    if (!profile_id) {
        return NULL;
    }
    g_rec_mutex_lock(&recording_mutex);
    cJSON* recording = cJSON_GetObjectItem(recording_state_locked(), profile_id);
    cJSON* copy = cJSON_GetObjectItem(recording, "frames") ? cJSON_Duplicate(recording, 1) : NULL;
    cJSON_DeleteItemFromObjectCaseSensitive(copy, LIVE_KEY);
    g_rec_mutex_unlock(&recording_mutex);
    return copy;
}

static const char* media_key(const cJSON* entry, const char* fallback) {
    const char* key = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry, LIVE_KEY));
    return key ? key : fallback;
}

char* recording_store_live_key(const char* profile_id) {
    if (!storage_name_is_safe(profile_id) || profile_id[0] == '~') {
        return NULL;
    }
    g_rec_mutex_lock(&recording_mutex);
    char* key = g_strdup(media_key(cJSON_GetObjectItem(recording_state_locked(), profile_id), profile_id));
    g_rec_mutex_unlock(&recording_mutex);
    return key;
}

cJSON* recording_store_get_media_copy(const char* key) {
    if (!key) return NULL;
    g_rec_mutex_lock(&recording_mutex);
    cJSON* state = recording_state_locked();
    cJSON* entry = NULL;
    for (cJSON* item = state->child; item; item = item->next) {
        if (strcmp(item->string, PENDING_ARCHIVES) != 0 &&
            strcmp(media_key(item, item->string), key) == 0) {
            entry = item;
            break;
        }
    }
    if (!entry) {
        cJSON* pending = cJSON_GetObjectItemCaseSensitive(state, PENDING_ARCHIVES);
        for (cJSON* item = pending ? pending->child : NULL; item; item = item->next) {
            if (strcmp(media_key(item, ""), key) == 0) {
                entry = item;
                break;
            }
        }
    }
    cJSON* copy = entry ? cJSON_Duplicate(entry, 1) : NULL;
    g_rec_mutex_unlock(&recording_mutex);
    return copy;
}

cJSON* recording_store_pending_snapshot(void) {
    g_rec_mutex_lock(&recording_mutex);
    cJSON* queue = cJSON_GetObjectItemCaseSensitive(recording_state_locked(), PENDING_ARCHIVES);
    cJSON* copy = queue ? cJSON_Duplicate(queue, 1) : cJSON_CreateObject();
    g_rec_mutex_unlock(&recording_mutex);
    return copy;
}

int recording_store_archive_is_pending(const char* archive_id) {
    if (!archive_id) return 0;
    g_rec_mutex_lock(&recording_mutex);
    cJSON* queue = cJSON_GetObjectItemCaseSensitive(recording_state_locked(), PENDING_ARCHIVES);
    int pending = cJSON_HasObjectItem(queue, archive_id);
    g_rec_mutex_unlock(&recording_mutex);
    return pending;
}

static double archive_cutoff(const cJSON* profile, double now_ms) {
    const char* schedule = cJSON_GetStringValue(cJSON_GetObjectItem(profile, "archiveSchedule"));
    if (g_strcmp0(schedule, "none") == 0) return 0;

    GDateTime* now = g_date_time_new_from_unix_local((gint64)(now_ms / 1000));
    if (!now) return 0;
    int days = 0;
    if (g_strcmp0(schedule, "weekly") == 0) {
        days = g_date_time_get_day_of_week(now) - 1;
    } else if (g_strcmp0(schedule, "daily") != 0) {
        days = g_date_time_get_day_of_month(now) - 1;
    }
    GDateTime* date = g_date_time_add_days(now, -days);
    GDateTime* boundary = date ? g_date_time_new_local(g_date_time_get_year(date),
        g_date_time_get_month(date), g_date_time_get_day_of_month(date), 0, 0, 0) : NULL;
    double cutoff = boundary ? g_date_time_to_unix(boundary) * 1000.0 : 0;
    if (boundary) g_date_time_unref(boundary);
    if (date) g_date_time_unref(date);
    g_date_time_unref(now);
    return cutoff;
}

int recording_store_seal(cJSON* profile, double now_ms, int manual, char** archive_id) {
    if (archive_id) *archive_id = NULL;
    const char* id = cJSON_GetStringValue(cJSON_GetObjectItem(profile, "id"));
    if (!storage_name_is_safe(id) || id[0] == '~') return -1;
    double cutoff = manual ? now_ms : archive_cutoff(profile, now_ms);
    if (cutoff <= 0 || cutoff > now_ms) return 0;

    g_rec_mutex_lock(&recording_mutex);
    cJSON* state = recording_state_locked();
    cJSON* entry = cJSON_GetObjectItem(state, id);
    cJSON* first = cJSON_GetObjectItem(entry, "first");
    cJSON* frames = cJSON_GetObjectItem(entry, "frames");
    if (!frames || frames->valueint < 1 || !first || (!manual && first->valuedouble >= cutoff)) {
        g_rec_mutex_unlock(&recording_mutex);
        return 0;
    }

    /* One durable state update switches writers and queues the old directory.
       Encoders already using that directory can finish without a rename. */
    cJSON* updated = cJSON_Duplicate(state, 1);
    cJSON* sealed = cJSON_Duplicate(entry, 1);
    cJSON* live = cJSON_CreateObject();
    char* uuid = g_uuid_string_random();
    char* new_key = g_strconcat("~generation-", uuid, NULL);
    const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(profile, "name"));
    cJSON* pending = cJSON_GetObjectItemCaseSensitive(updated, PENDING_ARCHIVES);
    if (!pending && updated) pending = cJSON_AddObjectToObject(updated, PENDING_ARCHIVES);
    cJSON_DeleteItemFromObjectCaseSensitive(sealed, LIVE_KEY);
    int ok = pending && sealed && live &&
             cJSON_AddStringToObject(sealed, LIVE_KEY, media_key(entry, id)) &&
             cJSON_AddStringToObject(sealed, "profileId", id) &&
             cJSON_AddStringToObject(sealed, "profileName", name ? name : id) &&
             cJSON_AddNumberToObject(sealed, "cutoff", cutoff) &&
             cJSON_AddStringToObject(live, LIVE_KEY, new_key);
    if (ok && cJSON_AddItemToObject(pending, uuid, sealed)) {
        sealed = NULL;
        if (cJSON_ReplaceItemInObjectCaseSensitive(updated, entry->string, live)) {
            live = NULL;
            recording_state = updated;
            ok = save_state();
            if (ok) {
                cJSON_Delete(state);
                updated = NULL;
                if (archive_id) *archive_id = g_strdup(uuid);
            } else {
                recording_state = state;
            }
        } else {
            ok = 0;
        }
    } else {
        ok = 0;
    }
    cJSON_Delete(sealed);
    cJSON_Delete(live);
    cJSON_Delete(updated);
    g_free(new_key);
    g_free(uuid);
    g_rec_mutex_unlock(&recording_mutex);
    return ok ? 1 : -1;
}

int recording_store_capture_profile(cJSON* profile) {
    if (!profile) {
        return 0;
    }

    const char* profile_id = cJSON_GetStringValue(cJSON_GetObjectItem(profile, "id"));
    if (!storage_name_is_safe(profile_id) || profile_id[0] == '~') {
        LOG_WARN("%s: Profile is missing id\n", __func__);
        return 0;
    }

    g_rec_mutex_lock(&recording_mutex);

    JpegFrame frame;
    if (!capture_snapshot(profile, &frame)) {
        g_rec_mutex_unlock(&recording_mutex);
        return 0;
    }

    if (recording_store_seal(profile, frame.timestamp_ms, 0, NULL) < 0) {
        LOG_WARN("%s: Cannot persist archive rollover for %s\n", __func__, profile_id);
        capture_frame_free(&frame);
        g_rec_mutex_unlock(&recording_mutex);
        return 0;
    }
    cJSON* state = recording_state_locked();
    cJSON* recording = cJSON_GetObjectItem(state, profile_id);
    const char* key = media_key(recording, profile_id);
    if (!ensure_profile_frame_dirs(key)) {
        capture_frame_free(&frame);
        g_rec_mutex_unlock(&recording_mutex);
        return 0;
    }
    if (!recording) {
        recording = cJSON_CreateObject();
        cJSON_AddItemToObject(state, profile_id, recording);
    }
    if (!cJSON_GetObjectItem(recording, "frames")) {
        set_number(recording, "first", frame.timestamp_ms);
        set_number(recording, "frames", 0);
        set_number(recording, "images", 0);
        set_number(recording, "sizeBytes", 0);
        set_number(recording, "size", 0);
        set_number(recording, "nextFrame", 1);
    }

    unsigned next_frame = cJSON_GetObjectItem(recording, "nextFrame") ?
        (unsigned)cJSON_GetObjectItem(recording, "nextFrame")->valueint :
        (unsigned)(cJSON_GetObjectItem(recording, "frames") ? cJSON_GetObjectItem(recording, "frames")->valueint + 1 : 1);

    char frame_path[1024];
    if (!storage_frame_path(frame_path, sizeof(frame_path), key, next_frame)) {
        LOG_WARN("%s: Failed to build frame path for %s\n", __func__, profile_id);
        capture_frame_free(&frame);
        g_rec_mutex_unlock(&recording_mutex);
        return 0;
    }

    FILE* file = fopen(frame_path, "wb");
    if (!file) {
        LOG_WARN("%s: Failed to open frame path %s\n", __func__, frame_path);
        capture_frame_free(&frame);
        g_rec_mutex_unlock(&recording_mutex);
        return 0;
    }

    size_t written = fwrite(frame.data, 1, frame.size, file);
    int closed = fclose(file);
    if (written != frame.size || closed != 0) {
        LOG_WARN("%s: Failed to write complete frame %s\n", __func__, frame_path);
        capture_frame_free(&frame);
        g_rec_mutex_unlock(&recording_mutex);
        return 0;
    }

    int frames = cJSON_GetObjectItem(recording, "frames") ? cJSON_GetObjectItem(recording, "frames")->valueint : 0;
    double size_bytes = cJSON_GetObjectItem(recording, "sizeBytes") ? cJSON_GetObjectItem(recording, "sizeBytes")->valuedouble : 0;
    int fps = cJSON_GetObjectItem(profile, "fps") ? cJSON_GetObjectItem(profile, "fps")->valueint : 10;

    frames++;
    size_bytes += frame.size;
    set_number(recording, "frames", frames);
    set_number(recording, "images", frames);
    set_number(recording, "sizeBytes", size_bytes);
    set_number(recording, "size", size_bytes);
    set_number(recording, "last", frame.timestamp_ms);
    set_number(recording, "fps", fps);
    set_number(recording, "width", frame.width);
    set_number(recording, "height", frame.height);
    set_number(recording, "nextFrame", next_frame + 1);

    capture_frame_free(&frame);
    int saved = save_state();
    g_rec_mutex_unlock(&recording_mutex);
    return saved;
}

int recording_store_clear(const char* profile_id) {
    if (!profile_id) {
        return 0;
    }

    g_rec_mutex_lock(&recording_mutex);

    char profile_dir[1024];
    cJSON* entry = cJSON_GetObjectItem(recording_state_locked(), profile_id);
    if (storage_profile_dir(profile_dir, sizeof(profile_dir), media_key(entry, profile_id))) {
        if (!storage_remove_tree(profile_dir)) {
            LOG_WARN("%s: Failed to purge profile directory %s\n", __func__, profile_dir);
            g_rec_mutex_unlock(&recording_mutex);
            return 0;
        }
    }

    /* The legacy directory may still belong to an unpublished archive. */
    cJSON* key = cJSON_DetachItemFromObjectCaseSensitive(entry, LIVE_KEY);
    if (key) {
        while (entry->child) cJSON_Delete(cJSON_DetachItemViaPointer(entry, entry->child));
        cJSON_AddItemToObject(entry, LIVE_KEY, key);
    } else {
        cJSON_DeleteItemFromObject(recording_state_locked(), profile_id);
    }
    int saved = save_state();
    g_rec_mutex_unlock(&recording_mutex);
    return saved;
}

int recording_store_finish_archive(const char* archive_id) {
    g_rec_mutex_lock(&recording_mutex);
    cJSON* pending = cJSON_GetObjectItemCaseSensitive(recording_state_locked(), PENDING_ARCHIVES);
    cJSON* entry = cJSON_GetObjectItemCaseSensitive(pending, archive_id);
    char profile_dir[1024];
    int ok = entry && storage_profile_dir(profile_dir, sizeof(profile_dir), media_key(entry, NULL));
    g_rec_mutex_unlock(&recording_mutex);
    if (!ok || !storage_remove_tree(profile_dir)) {
        LOG_WARN("%s: Could not remove sealed media for %s\n", __func__, archive_id);
        return 0;
    }

    g_rec_mutex_lock(&recording_mutex);
    pending = cJSON_GetObjectItemCaseSensitive(recording_state_locked(), PENDING_ARCHIVES);
    entry = cJSON_DetachItemFromObjectCaseSensitive(pending, archive_id);
    ok = save_state();
    if (ok) cJSON_Delete(entry);
    else cJSON_AddItemToObject(pending, archive_id, entry);
    g_rec_mutex_unlock(&recording_mutex);
    return ok;
}

int recording_store_reset(void) {
    g_rec_mutex_lock(&recording_mutex);
    if (recording_state) {
        cJSON_Delete(recording_state);
    }
    recording_state = cJSON_CreateObject();
    int saved = save_state();
    g_rec_mutex_unlock(&recording_mutex);
    return saved;
}