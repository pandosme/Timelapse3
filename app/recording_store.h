#ifndef RECORDING_STORE_H
#define RECORDING_STORE_H

#include "cJSON.h"

int recording_store_init(void);
int recording_store_capture_profile(cJSON* profile);
int recording_store_clear(const char* profile_id);
int recording_store_reset(void);
char* recording_store_live_key(const char* profile_id);
cJSON* recording_store_get_media_copy(const char* key);
cJSON* recording_store_pending_snapshot(void);
int recording_store_archive_is_pending(const char* archive_id);
/* 1 sealed, 0 not due/empty, -1 persistence error. Caller owns optional archive_id. */
int recording_store_seal(cJSON* profile, double now_ms, int manual, char** archive_id);
int recording_store_finish_archive(const char* archive_id);

/* The recording state is written by capture on the GLib main thread and read by
 * the FastCGI thread and the media worker threads, so the tree itself is never
 * handed out. Both accessors return a deep copy the caller owns and must
 * cJSON_Delete(); recording_store_get_copy() returns NULL when unknown. */
cJSON* recording_store_snapshot(void);
cJSON* recording_store_get_copy(const char* profile_id);

#endif
