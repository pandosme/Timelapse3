#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <dirent.h>
#include <unistd.h>
#include <syslog.h>
#include <stdbool.h>
#include <time.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include "vdo-stream.h"
#include "vdo-frame.h"
#include "vdo-types.h"
#include "ACAP.h"
#include "cJSON.h"
#include "recordings.h"
#include "timelapse.h"
#include "media.h"
#include "recording_store.h"
#include "storage.h"

#define LOG(fmt, args...)    { syslog(LOG_INFO, fmt, ## args); printf(fmt, ## args); }
#define LOG_WARN(fmt, args...)    { syslog(LOG_WARNING, fmt, ## args); printf(fmt, ## args); }
//#define LOG_TRACE(fmt, args...)    { syslog(LOG_INFO, fmt, ## args); printf(fmt, ## args); }
#define LOG_TRACE(fmt, args...)    {}

#define PATH_MAX_LEN 1024
#define RIFF_HEADER_SIZE 44
#define AVI_ALIGN_SIZE 2048

typedef unsigned int DWORD;

#if __BYTE_ORDER == __BIG_ENDIAN
    #define LILEND4(a) SWAP4((a))
#else
    #define LILEND4(a) (a)
#endif

#define SWAP4(x) (((x>>24) & 0x000000ff) | \
                  ((x>>8)  & 0x0000ff00) | \
                  ((x<<8)  & 0x00ff0000) | \
                  ((x<<24) & 0xff000000))

#define AVIF_HASINDEX 0x00000010

struct AVI_HEADER_STRUCT {
    DWORD LIST_RIFF;      // "RIFF"
    DWORD RIFF_size;      //
    DWORD RIFF_FOURCC;    // "AVI "
    DWORD LIST_HDRL;      // "LIST"
    DWORD hdrl_size;      // 208
    DWORD hdrl_name;      // "hdrl"
    DWORD avih;           // "avih"
    DWORD avih_size;      // 56
    DWORD AVIH_MicroSecPerFrame;
    DWORD AVIH_MaxBytesPerSec;
    DWORD AVIH_PaddingGranularity;
    DWORD AVIH_Flags;
    DWORD AVIH_TotalFrames;
    DWORD AVIH_InitialFrames;
    DWORD AVIH_Streams;
    DWORD AVIH_SugestedBufferSize;
    DWORD AVIH_Width;
    DWORD AVIH_Height;
    DWORD AVIH_Reserved1;
    DWORD AVIH_Reserved2;
    DWORD AVIH_Reserved3;
    DWORD AVIH_Reserved4;
    DWORD LIST_strl;      // "LIST"
    DWORD LIST_strl_size; // 132
    DWORD LIST_strl_name; // "strl"
    DWORD STRH_name;      // "strh"
    DWORD STRH_size;      // 48
    DWORD strh_fccType;
    DWORD strh_fccHandler;
    DWORD strh_flags;
    DWORD strh_priority;
    DWORD strh_init_frames;
    DWORD strh_scale;
    DWORD strh_rate;
    DWORD strh_start;
    DWORD strh_length;
    DWORD strh_sugg_buff_sz;
    DWORD strh_quality;
    DWORD strh_sample_sz;
    DWORD LIST_strf;      // "strf"
    DWORD strf_size_list; // 40
    DWORD strf_size;      // 40
    DWORD strf_width;
    DWORD strf_height;
    DWORD strf_planes_bit_cnt;
    DWORD strf_compression;
    DWORD strf_image_size;
    DWORD strf_xpels_meter;
    DWORD strf_ypels_meter;
    DWORD strf_num_colors;
    DWORD strf_imp_colors;
    DWORD LIST_ODML;      // "LIST"
    DWORD LIST_ODML_Size; // 16
    DWORD LIST_ODML_type; // "odml"
    DWORD odml_fourCC;    // "dmlh"
    DWORD odml_size;      // 4
    DWORD odml_frames;
    DWORD LIST_movi;      // "LIST"
    DWORD LIST_movi_size; // SUM(JPEG data size) + (8 * frames) + 4
    DWORD LIST_movi_name; // "movi"
};
typedef struct AVI_HEADER_STRUCT AVI_HEADER;

struct AVI_INDEX_ENTRY_STRUCT {
    DWORD fourCC;    // "00dc"
    DWORD flags;     // Usually 0
    DWORD offset;    // Offset from movi start
    DWORD size;      // Size of frame
};
typedef struct AVI_INDEX_ENTRY_STRUCT AVI_INDEX_ENTRY;

struct LIST_INDEX_STRUCT {
    DWORD fourCC;
    DWORD size;
};
typedef struct LIST_INDEX_STRUCT LIST_INDEX;

struct AVIOLDINDEX_STRUCT {
    DWORD fourCC;    // 'idx1'
    DWORD cb;        // Size not including first 8 bytes
};
typedef struct AVIOLDINDEX_STRUCT AVIOLDINDEX;

static DWORD FOURCC(const char* str) {
    DWORD value = 0;
    value = str[3];
    value <<= 8;
    value += str[2];
    value <<= 8;
    value += str[1];
    value <<= 8;
    value += str[0];
    return value;
}

static cJSON *ArchiveList = NULL;
// Guards ArchiveList across HTTP, archive workers and scheduled retention cleanup.
// Recursive because Retention_Cleanup() calls Recordings_Delete_Archive() while already holding it.
static GRecMutex archive_list_mutex;

typedef struct {
    char profile_id[128];
} ResetMediaTask;

static void Set_Reset_Media_Status_Active(const char* profile_id) {
    ACAP_STATUS_SetBool("mediaJob", "active", 1);
    ACAP_STATUS_SetString("mediaJob", "kind", "reset_media");
    ACAP_STATUS_SetString("mediaJob", "profileId", profile_id ? profile_id : "");
    ACAP_STATUS_SetString("mediaJob", "stage", "Resetting recording media");
    ACAP_STATUS_SetNumber("mediaJob", "estimatedSeconds", 10.0);
    ACAP_STATUS_SetNumber("mediaJob", "progress", 5.0);
    ACAP_STATUS_SetString("mediaJob", "message", "Deleting captured frames and generated videos...");
}

static void Set_Reset_Media_Status_Done(int ok, const char* message) {
    ACAP_STATUS_SetBool("mediaJob", "active", 0);
    ACAP_STATUS_SetNumber("mediaJob", "progress", ok ? 100.0 : 0.0);
    ACAP_STATUS_SetString("mediaJob", "message", message ? message : (ok ? "Recording media reset" : "Reset failed"));
}

static gpointer Reset_Media_Thread(gpointer user_data) {
    ResetMediaTask* task = (ResetMediaTask*)user_data;
    if (!task) {
        media_job_release();
        ACAP_Background_Job_End();
        return NULL;
    }

    LOG("%s: start profile=%s\n", __func__, task->profile_id);
    ACAP_STATUS_SetNumber("mediaJob", "progress", 10.0);
    if (Recordings_Clear(task->profile_id) == 0) {
        Set_Reset_Media_Status_Done(1, "Recording media reset");
        LOG("%s: done profile=%s\n", __func__, task->profile_id);
    } else {
        Set_Reset_Media_Status_Done(0, "Failed to reset recording media");
        LOG_WARN("%s: failed profile=%s\n", __func__, task->profile_id);
    }

    g_free(task);
    media_job_release();
    ACAP_Background_Job_End();
    return NULL;
}

static int Queue_Reset_Media(const char* profile_id) {
    if (!profile_id || !profile_id[0]) {
        return 0;
    }
    if (!media_job_try_admit()) {
        return 0;
    }

    ResetMediaTask* task = g_new0(ResetMediaTask, 1);
    if (!task) {
        media_job_release();
        return 0;
    }

    snprintf(task->profile_id, sizeof(task->profile_id), "%s", profile_id);
    Set_Reset_Media_Status_Active(profile_id);

    ACAP_Background_Job_Begin();
    GThread* thread = g_thread_new("reset-media", Reset_Media_Thread, task);
    if (!thread) {
        ACAP_Background_Job_End();
        g_free(task);
        media_job_release();
        Set_Reset_Media_Status_Done(0, "Failed to start media reset");
        return 0;
    }
    g_thread_unref(thread);
    return 1;
}

static void write_avi_header(FILE* f, DWORD frames, DWORD totalJPEGSize, DWORD width, DWORD height, unsigned int fps);
static size_t write_avi_frame(FILE* f, const unsigned char* data, size_t size);
static int avi_add_index_entry(FILE* file, unsigned int frame, unsigned int jpeg_size);
static void ensure_profile_directory(const char* profileId);
static int Archive_Sealed(const cJSON* sealed);
static void ensure_directory(const char *path);
static void load_archive_list();
static int save_archive_list(void);
static void update_avi_fps(FILE* f, unsigned int fps);
int Recordings_Delete_Archive(const char* filename);

static int stream_file_response(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request, const char* path, const char* content_type, const char* disposition, const char* filename);
static void normalize_mp4_filename(char* out, size_t out_len, const char* filename);
static int build_download_filename(char* out, size_t out_len, const char* profile_name,
                                   double date_ms, double first_ms, double last_ms,
                                   int archive_style);
static int archive_file_is_staged(const char* staged, const char* published) {
    struct stat source, target;
    return lstat(staged, &source) == 0 && lstat(published, &target) == 0 &&
           S_ISREG(source.st_mode) && S_ISREG(target.st_mode) &&
           source.st_dev == target.st_dev && source.st_ino == target.st_ino;
}

// Background job wrappers for anything that can trigger a slow ffmpeg pass (generate_mp4() in
// media.c). The app's HTTP handling is a single thread processing one FastCGI request at a time
// (see ACAP_HTTP_Process() in ACAP.c) - a handler that blocks on ffmpeg blocks every other
// request, including the "mediaJob" status polls the progress bar depends on. Running the real
// work on a GThread and returning "started" immediately keeps the status endpoint responsive,
// mirroring the pattern Reset Media already used above.

typedef struct {
    char profile_id[128];
    int fps;
} RefreshTask;

static void Set_Refresh_Status_Active(const char* profile_id) {
    ACAP_STATUS_SetBool("mediaJob", "active", 1);
    ACAP_STATUS_SetString("mediaJob", "kind", "refresh");
    ACAP_STATUS_SetString("mediaJob", "profileId", profile_id ? profile_id : "");
    ACAP_STATUS_SetString("mediaJob", "stage", "Refreshing recording");
    ACAP_STATUS_SetNumber("mediaJob", "estimatedSeconds", 5.0);
    ACAP_STATUS_SetNumber("mediaJob", "progress", 2.0);
    ACAP_STATUS_SetString("mediaJob", "message", "Processing...");
}

// Always called at the end of the background thread, regardless of which internal path
// generate_mp4() took - it may not touch "mediaJob" itself at all (e.g. a no-op cache hit), so
// this is what guarantees "active" always flips back to 0 exactly once per job.
static void Set_Refresh_Status_Done(int ok, const char* message) {
    ACAP_STATUS_SetBool("mediaJob", "active", 0);
    ACAP_STATUS_SetNumber("mediaJob", "progress", ok ? 100.0 : 0.0);
    ACAP_STATUS_SetString("mediaJob", "message", message ? message : (ok ? "Recording refreshed" : "Refresh failed"));
}

static gpointer Refresh_Media_Thread(gpointer user_data) {
    RefreshTask* task = (RefreshTask*)user_data;
    if (!task) {
        media_job_release();
        ACAP_Background_Job_End();
        return NULL;
    }

    LOG("%s: start profile=%s fps=%d\n", __func__, task->profile_id, task->fps);
    int ok = media_process_pending_force(task->profile_id, task->fps);
    if (ok) {
        LOG("%s: done profile=%s\n", __func__, task->profile_id);
        Set_Refresh_Status_Done(1, "Recording refreshed");
    } else {
        LOG_WARN("%s: failed profile=%s err=%s\n", __func__, task->profile_id, media_last_error());
        Set_Refresh_Status_Done(0, media_last_error());
    }

    g_free(task);
    media_job_release();
    ACAP_Background_Job_End();
    return NULL;
}

static int Queue_Refresh_Media(const char* profile_id, int fps) {
    if (!profile_id || !profile_id[0]) {
        return 0;
    }
    if (!media_job_try_admit()) {
        return 0;
    }

    RefreshTask* task = g_new0(RefreshTask, 1);
    if (!task) {
        media_job_release();
        return 0;
    }

    snprintf(task->profile_id, sizeof(task->profile_id), "%s", profile_id);
    task->fps = fps;
    Set_Refresh_Status_Active(profile_id);

    ACAP_Background_Job_Begin();
    GThread* thread = g_thread_new("refresh-media", Refresh_Media_Thread, task);
    if (!thread) {
        ACAP_Background_Job_End();
        g_free(task);
        media_job_release();
        Set_Refresh_Status_Done(0, "Failed to start refresh");
        return 0;
    }
    g_thread_unref(thread);
    return 1;
}

typedef struct {
    char profile_id[128];
} ArchiveTask;

static void Set_Archive_Status_Active(const char* profile_id) {
    ACAP_STATUS_SetBool("mediaJob", "active", 1);
    ACAP_STATUS_SetString("mediaJob", "kind", "archive");
    ACAP_STATUS_SetString("mediaJob", "profileId", profile_id ? profile_id : "");
    ACAP_STATUS_SetString("mediaJob", "stage", "Archiving recording");
    ACAP_STATUS_SetNumber("mediaJob", "estimatedSeconds", 10.0);
    ACAP_STATUS_SetNumber("mediaJob", "progress", 2.0);
    ACAP_STATUS_SetString("mediaJob", "message", "Processing...");
}

static void Set_Archive_Status_Done(int ok, const char* message) {
    ACAP_STATUS_SetBool("mediaJob", "active", 0);
    ACAP_STATUS_SetNumber("mediaJob", "progress", ok ? 100.0 : 0.0);
    ACAP_STATUS_SetString("mediaJob", "message", message ? message : (ok ? "Recording archived" : "Archive failed"));
}

static gpointer Archive_Media_Thread(gpointer user_data) {
    ArchiveTask* task = (ArchiveTask*)user_data;
    if (!task) {
        media_job_release();
        ACAP_Background_Job_End();
        return NULL;
    }

    LOG("%s: start profile=%s\n", __func__, task->profile_id);
    media_storage_transaction_lock();
    cJSON* profile = Timelapse_Get_Profile(task->profile_id);
    g_autofree char* archive_id = NULL;
    int sealed = profile ? recording_store_seal(profile, ACAP_DEVICE_Timestamp(), 1, &archive_id) : -1;
    cJSON_Delete(profile);
    cJSON* pending = sealed == 1 ? recording_store_pending_snapshot() : NULL;
    cJSON* entry = archive_id ? cJSON_GetObjectItemCaseSensitive(pending, archive_id) : NULL;
    int result = entry ? Archive_Sealed(entry) : -1;
    cJSON_Delete(pending);
    media_storage_transaction_unlock();
    if (result == 0) {
        LOG("%s: done profile=%s\n", __func__, task->profile_id);
        Set_Archive_Status_Done(1, "Recording archived");
    } else {
        LOG_WARN("%s: failed profile=%s err=%s\n", __func__, task->profile_id, media_last_error());
        Set_Archive_Status_Done(0, sealed == 1 ? "Archive not saved; queued for retry."
                                              : "No recording could be sealed for archive.");
    }

    g_free(task);
    media_job_release();
    ACAP_Background_Job_End();
    return NULL;
}

static int Queue_Archive_Media(const char* profile_id) {
    if (!profile_id || !profile_id[0]) {
        return 0;
    }
    if (!media_job_try_admit()) {
        return 0;
    }

    ArchiveTask* task = g_new0(ArchiveTask, 1);
    if (!task) {
        media_job_release();
        return 0;
    }

    snprintf(task->profile_id, sizeof(task->profile_id), "%s", profile_id);
    Set_Archive_Status_Active(profile_id);

    ACAP_Background_Job_Begin();
    GThread* thread = g_thread_new("archive-media", Archive_Media_Thread, task);
    if (!thread) {
        ACAP_Background_Job_End();
        g_free(task);
        media_job_release();
        Set_Archive_Status_Done(0, "Failed to start archive");
        return 0;
    }
    g_thread_unref(thread);
    return 1;
}

static gpointer Pending_Archive_Thread(gpointer user_data) {
    cJSON* pending = user_data;
    media_storage_transaction_lock();
    for (cJSON* entry = pending->child; entry && !ACAP_Shutdown_Requested(); entry = entry->next) {
        if (Archive_Sealed(entry) != 0) {
            LOG_WARN("%s: archive %s remains queued for retry\n", __func__, entry->string);
        }
    }
    media_storage_transaction_unlock();
    cJSON_Delete(pending);
    media_job_release();
    ACAP_Background_Job_End();
    return NULL;
}

typedef struct {
    char profile_id[128];
    int fps;
} PreviewTask;

static void Set_Preview_Status_Active(const char* profile_id) {
    ACAP_STATUS_SetBool("mediaJob", "active", 1);
    ACAP_STATUS_SetString("mediaJob", "kind", "preview");
    ACAP_STATUS_SetString("mediaJob", "profileId", profile_id ? profile_id : "");
    ACAP_STATUS_SetString("mediaJob", "stage", "Preparing video");
    ACAP_STATUS_SetNumber("mediaJob", "estimatedSeconds", 3.0);
    ACAP_STATUS_SetNumber("mediaJob", "progress", 2.0);
    ACAP_STATUS_SetString("mediaJob", "message", "Processing...");
}

static void Set_Preview_Status_Done(int ok, const char* message) {
    ACAP_STATUS_SetBool("mediaJob", "active", 0);
    ACAP_STATUS_SetNumber("mediaJob", "progress", ok ? 100.0 : 0.0);
    ACAP_STATUS_SetString("mediaJob", "message", message ? message : (ok ? "Preview ready" : "Preview failed"));
}

static gpointer Preview_Media_Thread(gpointer user_data) {
    PreviewTask* task = (PreviewTask*)user_data;
    if (!task) {
        media_job_release();
        ACAP_Background_Job_End();
        return NULL;
    }

    LOG("%s: start profile=%s fps=%d\n", __func__, task->profile_id, task->fps);
    char out_path[PATH_MAX_LEN];
    int ok = media_generate_preview(task->profile_id, task->fps, out_path, sizeof(out_path), 1);
    if (ok) {
        LOG("%s: done profile=%s\n", __func__, task->profile_id);
        Set_Preview_Status_Done(1, "Preview ready");
    } else {
        LOG_WARN("%s: failed profile=%s err=%s\n", __func__, task->profile_id, media_last_error());
        Set_Preview_Status_Done(0, media_last_error());
    }

    g_free(task);
    media_job_release();
    ACAP_Background_Job_End();
    return NULL;
}

// Unlike Refresh/Archive, this never touches the permanent export cache or purges raw frames
// (see media_generate_preview()'s own comment) - it just builds/refreshes the disposable
// preview.mp4 that HTTP_Endpoint_Video's GET then streams. Still backgrounded because the tail
// encode it may need to run is not instant and must not block the request-handling thread.
static int Queue_Preview_Media(const char* profile_id, int fps) {
    if (!profile_id || !profile_id[0]) {
        return 0;
    }
    if (!media_job_try_admit()) {
        return 0;
    }

    PreviewTask* task = g_new0(PreviewTask, 1);
    if (!task) {
        media_job_release();
        return 0;
    }

    snprintf(task->profile_id, sizeof(task->profile_id), "%s", profile_id);
    task->fps = fps;
    Set_Preview_Status_Active(profile_id);

    ACAP_Background_Job_Begin();
    GThread* thread = g_thread_new("preview-media", Preview_Media_Thread, task);
    if (!thread) {
        ACAP_Background_Job_End();
        g_free(task);
        media_job_release();
        Set_Preview_Status_Done(0, "Failed to start preview");
        return 0;
    }
    g_thread_unref(thread);
    return 1;
}

static long long monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return ((long long)ts.tv_sec * 1000LL) + (ts.tv_nsec / 1000000LL);
}

//pthread_mutex_t recordings_mutex = //pthread_mutex_INITIALIZER;

static void write_avi_header(FILE* f, DWORD frames, DWORD totalJPEGSize, DWORD width, DWORD height, unsigned int fps) {
    AVI_HEADER header;
    DWORD riffsize;

    if (!fps) fps = 30;

    header.LIST_RIFF = FOURCC("RIFF");
    riffsize = sizeof(AVI_HEADER);  // Instead of 220
    riffsize += sizeof(LIST_INDEX) + totalJPEGSize + (sizeof(LIST_INDEX) * frames); // movi
    riffsize += sizeof(LIST_INDEX) + (sizeof(AVI_INDEX_ENTRY) * frames); // index
    header.RIFF_size = LILEND4(riffsize);
    header.RIFF_FOURCC = FOURCC("AVI ");
    header.LIST_HDRL = FOURCC("LIST");
    header.hdrl_size = LILEND4(208);
    header.hdrl_name = FOURCC("hdrl");
    header.avih = FOURCC("avih");
    header.avih_size = LILEND4(56);
    header.AVIH_MicroSecPerFrame = LILEND4(1000000/fps);
    header.AVIH_MaxBytesPerSec = LILEND4(width * height * 3 * fps);
    header.AVIH_PaddingGranularity = LILEND4(0);
    header.AVIH_Flags = LILEND4(AVIF_HASINDEX);
    header.AVIH_TotalFrames = LILEND4(frames);
    header.AVIH_InitialFrames = LILEND4(0);
    header.AVIH_Streams = LILEND4(1);
    header.AVIH_SugestedBufferSize = LILEND4(width * height * 3);
    header.AVIH_Width = LILEND4(width);
    header.AVIH_Height = LILEND4(height);
    header.AVIH_Reserved1 = LILEND4(0);
    header.AVIH_Reserved2 = LILEND4(0);
    header.AVIH_Reserved3 = LILEND4(0);
    header.AVIH_Reserved4 = LILEND4(0);

    // Stream LIST
    header.LIST_strl = FOURCC("LIST");
    header.LIST_strl_size = LILEND4(132);
    header.LIST_strl_name = FOURCC("strl");
    header.STRH_name = FOURCC("strh");
    header.STRH_size = LILEND4(48);
    header.strh_fccType = FOURCC("vids");
    header.strh_fccHandler = FOURCC("MJPG");
    header.strh_flags = LILEND4(0);
    header.strh_priority = LILEND4(0);
    header.strh_init_frames = LILEND4(0);
    header.strh_scale = LILEND4(1);
    header.strh_rate = LILEND4(fps);
    header.strh_start = LILEND4(0);
    header.strh_length = LILEND4(frames);
    header.strh_sugg_buff_sz = LILEND4(width * height * 3);
    header.strh_quality = LILEND4(0);
    header.strh_sample_sz = LILEND4(0);

    // Stream format
    header.LIST_strf = FOURCC("strf");
    header.strf_size_list = LILEND4(40);
    header.strf_size = LILEND4(40);
    header.strf_width = LILEND4(width);
    header.strf_height = LILEND4(height);
    header.strf_planes_bit_cnt = LILEND4(1 | (24<<16));  // 1 plane, 24 bits
    header.strf_compression = FOURCC("MJPG");
    header.strf_image_size = LILEND4(width * height * 3);
    header.strf_xpels_meter = LILEND4(0);
    header.strf_ypels_meter = LILEND4(0);
    header.strf_num_colors = LILEND4(0);
    header.strf_imp_colors = LILEND4(0);

    // ODML
    header.LIST_ODML = FOURCC("LIST");
    header.LIST_ODML_Size = LILEND4(16);
    header.LIST_ODML_type = FOURCC("odml");
    header.odml_fourCC = FOURCC("dmlh");
    header.odml_size = LILEND4(4);
    header.odml_frames = LILEND4(frames);

    // Movie data
	header.LIST_movi = FOURCC("LIST");
	header.LIST_movi_size = LILEND4(4 + totalJPEGSize + (frames * sizeof(LIST_INDEX)));
    header.LIST_movi_name = FOURCC("movi");
	fseek(f, 0, SEEK_SET);
    fwrite(&header, sizeof(AVI_HEADER), 1, f);
}

static int avi_initialize_index(FILE* file) {
    AVIOLDINDEX header;

    if (!file) return 0;

    header.fourCC = FOURCC("idx1");
    header.cb = LILEND4(0);  // Initial size is 0
	fseek(file, 0, SEEK_SET);
    return fwrite(&header, sizeof(AVIOLDINDEX), 1, file) == 1;
}

static int avi_add_index_entry(FILE* file, unsigned int frames, unsigned int jpeg_size) {
    AVI_INDEX_ENTRY index_entry;
    AVI_INDEX_ENTRY prev_entry;
    AVIOLDINDEX header;
    size_t offset;
	LOG_TRACE("%s: Frames = %d \n",__func__, frames);
    if (!file) return 0;

    // Update index header with correct size
    fseek(file, 0, SEEK_SET);
    header.fourCC = FOURCC("idx1");
    header.cb = LILEND4(frames * sizeof(AVI_INDEX_ENTRY));
    fwrite(&header, sizeof(AVIOLDINDEX), 1, file);

    // Calculate offset based on previous frame
    if (frames > 1) {
        fseek(file, -sizeof(AVI_INDEX_ENTRY), SEEK_END);
        fread(&prev_entry, sizeof(AVI_INDEX_ENTRY), 1, file);
        offset = LILEND4(prev_entry.offset) + LILEND4(prev_entry.size) + sizeof(LIST_INDEX);
    } else {
        offset = 4;  // First frame starts after "movi" tag
    }

    // Create index entry
    index_entry.fourCC = FOURCC("00db");
    index_entry.flags = LILEND4(0);
    index_entry.offset = LILEND4(offset);
    index_entry.size = LILEND4(jpeg_size);

    fseek(file, 0, SEEK_END);
    return fwrite(&index_entry, sizeof(AVI_INDEX_ENTRY), 1, file) == 1;
}

static size_t write_avi_frame(FILE* f, const unsigned char* data, size_t size) {
    // Calculate padding needed for 4-byte alignment
	fseek(f, 0, SEEK_END);
    unsigned int padding = (4-(size%4)) % 4;
    size_t total_size = size + padding;

	LOG_TRACE("%s:\n",__func__);


    LIST_INDEX lindex;
    lindex.fourCC = FOURCC("00db");
    lindex.size = LILEND4(size);

    fwrite(&lindex, sizeof(LIST_INDEX), 1, f);
    fwrite((void*)data, 1, size, f);

    // Write padding if needed
    if (padding > 0) {
        char pad[4] = {0};
        fwrite(pad, 1, padding, f);
    }

    return total_size;
}

// Helper function to ensure a directory exists
static void ensure_profile_directory(const char* profileId) {

    char path[PATH_MAX_LEN];
    char error[256];
    if (storage_profile_dir(path, sizeof(path), profileId)) {
        storage_ensure_directory(path, error, sizeof(error));
    }
}

static void ensure_directory(const char *path) {
	LOG_TRACE("%s: %s\n",__func__,path);
    struct stat st = {0};
    if (stat(path, &st) == -1) {
        mkdir(path, 0755);
    }
}

static int append_file(const char *source, const char *destination) {
    FILE *src = fopen(source, "rb");
    FILE *dest = fopen(destination, "rb+");  // Open in read/write mode
    if (!src || !dest) {
        if (src) fclose(src);
        if (dest) fclose(dest);
        return -1;
    }

    // Get file sizes
    fseek(dest, 0, SEEK_END);
    long aviSize = ftell(dest);
    fseek(src, 0, SEEK_END);
    long idxSize = ftell(src);

    // Update RIFF size in header
    fseek(dest, 4, SEEK_SET);
    DWORD newSize = LILEND4(aviSize + idxSize - 8);
    fwrite(&newSize, sizeof(DWORD), 1, dest);

    // Append index data at end
    fseek(dest, aviSize, SEEK_SET);
    fseek(src, 0, SEEK_SET);

    char buffer[65536];
    size_t bytesRead;
    while ((bytesRead = fread(buffer, 1, sizeof(buffer), src)) > 0) {
        fwrite(buffer, 1, bytesRead, dest);
    }

    fclose(src);
    fclose(dest);
    return 0;
}

static void load_archive_list() {
	LOG_TRACE("%s: Entry",__func__);
    g_rec_mutex_lock(&archive_list_mutex);

    char path[PATH_MAX_LEN];
    if (!storage_archive_index_path(path, sizeof(path))) {
        LOG_WARN("%s: Failed to build archive index path\n", __func__);
        ArchiveList = cJSON_CreateArray();
        g_rec_mutex_unlock(&archive_list_mutex);
        return;
    }

    FILE *file = fopen(path, "r");
    if (!file) {
        ArchiveList = cJSON_CreateArray();
        g_rec_mutex_unlock(&archive_list_mutex);
        return;
    }

    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);

    char *json = malloc(size + 1);
    if (!json) {
        fclose(file);
        ArchiveList = cJSON_CreateArray();
        g_rec_mutex_unlock(&archive_list_mutex);
        return;
    }

    fread(json, 1, size, file);
    json[size] = '\0';
    fclose(file);

    ArchiveList = cJSON_Parse(json);
	if(!ArchiveList)
		LOG_WARN("Error parsing archive index");
    free(json);

    if (!ArchiveList) {
        ArchiveList = cJSON_CreateArray();
    }
    g_rec_mutex_unlock(&archive_list_mutex);
}

/* Returns -1 if the rename succeeded but directory synchronization failed. */
static int save_archive_list(void) {
	LOG_TRACE("%s: Entry",__func__);
    char archive_dir[PATH_MAX_LEN];
    char path[PATH_MAX_LEN];
    char temp_path[PATH_MAX_LEN + 16];
    char error[256];
    if (!storage_archive_dir(archive_dir, sizeof(archive_dir)) ||
        !storage_archive_index_path(path, sizeof(path))) {
        LOG_WARN("%s: Failed to build archive index path\n", __func__);
        return 0;
    }

    if (!storage_ensure_directory(archive_dir, error, sizeof(error))) {
        LOG_WARN("%s: Failed to prepare archive directory: %s\n", __func__, error);
        return 0;
    }

    g_rec_mutex_lock(&archive_list_mutex);
    char *jsonString = cJSON_PrintUnformatted(ArchiveList);
    if (!jsonString) {
        LOG_WARN("%s: Failed to serialize archive index\n", __func__);
        g_rec_mutex_unlock(&archive_list_mutex);
        return 0;
    }

    int n = snprintf(temp_path, sizeof(temp_path), "%s.tmp.XXXXXX", path);
    int fd = n > 0 && (size_t)n < sizeof(temp_path) ? g_mkstemp(temp_path) : -1;
    FILE *file = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!file) {
        LOG_WARN("%s: Failed to create temporary archive index: %s\n", __func__, strerror(errno));
        if (fd >= 0) {
            close(fd);
            unlink(temp_path);
        }
        free(jsonString);
        g_rec_mutex_unlock(&archive_list_mutex);
        return 0;
    }

    size_t len = strlen(jsonString);
    int ok = fwrite(jsonString, 1, len, file) == len && fflush(file) == 0 &&
             fsync(fileno(file)) == 0;
    if (fclose(file) != 0) {
        ok = 0;
    }
    free(jsonString);
    if (!ok || rename(temp_path, path) != 0) {
        LOG_WARN("%s: Failed to write archive index: %s\n", __func__, strerror(errno));
        unlink(temp_path);
        g_rec_mutex_unlock(&archive_list_mutex);
        return 0;
    }

    int dir_fd = open(archive_dir, O_RDONLY | O_DIRECTORY);
    ok = dir_fd >= 0 && fsync(dir_fd) == 0;
    if (dir_fd >= 0) {
        close(dir_fd);
    }
    if (!ok) {
        LOG_WARN("%s: Archive index was renamed but directory sync failed: %s\n",
                 __func__, strerror(errno));
    }
    g_rec_mutex_unlock(&archive_list_mutex);
    return ok ? 1 : -1;
}

static void Retention_Cleanup() {
    // Get retention period from settings
    int retentionMonths = 12;
    cJSON* settings = ACAP_Get_Config_Copy("settings");
    if (settings && cJSON_GetObjectItem(settings, "retentionMonths")) {
        retentionMonths = cJSON_GetObjectItem(settings, "retentionMonths")->valueint;
    } else {
		LOG_WARN("%s: Invalid settings retentionMonths configuration\n",__func__);
	}
    cJSON_Delete(settings);


    g_rec_mutex_lock(&archive_list_mutex);

    // Load archive list if not loaded
    if (!ArchiveList) {
        load_archive_list();
    }

    if (!ArchiveList) {
        g_rec_mutex_unlock(&archive_list_mutex);
        return;
    }

    // Check each archive
    cJSON* archive = ArchiveList->child;
    while(archive) {
		double archive_timestamp = cJSON_GetObjectItem(archive, "last")?cJSON_GetObjectItem(archive, "last")->valuedouble:0;
		if( archive_timestamp ) {
			double age_in_days = (ACAP_DEVICE_Timestamp() - archive_timestamp) / (24 * 3600 * 1000);
			if (age_in_days >= retentionMonths * 31) {
				const char* filename = cJSON_GetObjectItem(archive, "filename")->valuestring;
				LOG("Removing archived recording %s\n",filename);
				archive = Recordings_Delete_Archive(filename) ? ArchiveList->child : archive->next;
			} else {
				archive = archive->next;
			}
		} else {
			archive = archive->next;
		}
    }

    g_rec_mutex_unlock(&archive_list_mutex);
}

int Recordings_Clear(const char* profileId) {
    media_exclusive_lock();
    int result = recording_store_clear(profileId);
    media_exclusive_unlock();
    return result ? 0 : -1;
}

static void update_avi_fps(FILE* f, unsigned int fps) {
	LOG_TRACE("%s: Updating FPS=%d\n",__func__,fps);
    // Update microseconds per frame
    fseek(f, offsetof(AVI_HEADER, AVIH_MicroSecPerFrame), SEEK_SET);
    DWORD usec = LILEND4(1000000/fps);
    fwrite(&usec, sizeof(DWORD), 1, f);

    // Update rate in stream header
    fseek(f, offsetof(AVI_HEADER, strh_rate), SEEK_SET);
    DWORD rate = LILEND4(fps);
    fwrite(&rate, sizeof(DWORD), 1, f);
}

static void normalize_mp4_filename(char* out, size_t out_len, const char* filename) {
    if (!out || out_len == 0) return;

    // Copy the source out first: callers may pass out==filename, and snprintf's
    // behavior when source and destination overlap is undefined (seen in practice
    // to silently truncate to an empty string).
    char source_copy[512];
    const char* source = filename && filename[0] ? filename : "timelapse.mp4";
    snprintf(source_copy, sizeof(source_copy), "%s", source);
    snprintf(out, out_len, "%s", source_copy);

    char* extension = strrchr(out, '.');
    if (extension) {
        snprintf(extension, out_len - (size_t)(extension - out), ".mp4");
    } else {
        size_t len = strlen(out);
        if (len + 4 < out_len) {
            strcat(out, ".mp4");
        }
    }
}

static int build_download_filename(char* out, size_t out_len, const char* profile_name,
                                   double date_ms, double first_ms, double last_ms,
                                   int archive_style) {
    if (!out || !out_len || !isfinite(date_ms) || date_ms <= 0 ||
        !isfinite(first_ms) || first_ms <= 0 || !isfinite(last_ms) || last_ms < first_ms) {
        LOG_WARN("%s: Invalid recording timestamps\n", __func__);
        return 0;
    }

    const char* source_name = (profile_name && profile_name[0]) ? profile_name : "timelapse";

    char safe_name[256];
    size_t src_i = 0;
    size_t dst_i = 0;
    while (source_name[src_i] != '\0' && dst_i + 1 < sizeof(safe_name)) {
        unsigned char ch = (unsigned char)source_name[src_i++];
        if (isalnum(ch) || ch == '-' || ch == '_') {
            safe_name[dst_i++] = (char)ch;
        } else if (ch == ' ' || ch == '.') {
            safe_name[dst_i++] = '_';
        }
    }
    safe_name[dst_i] = '\0';

    if (safe_name[0] == '\0') {
        snprintf(safe_name, sizeof(safe_name), "timelapse");
    }

    GDateTime* date = g_date_time_new_from_unix_local((gint64)(date_ms / 1000));
    if (!date) {
        LOG_WARN("%s: Invalid filename date\n", __func__);
        return 0;
    }
    gchar* date_part = g_date_time_format(date, "%Y-%m-%d");
    double days = fmax(1, ceil((last_ms - first_ms) / (24.0 * 3600 * 1000)));
    int written = snprintf(out, out_len, "%s_%s_%.0f%s.mp4", safe_name, date_part,
                           days, archive_style ? "days" : (days == 1 ? "-day" : "-days"));
    g_free(date_part);
    g_date_time_unref(date);
    if (written <= 0 || (size_t)written >= out_len) {
        LOG_WARN("%s: Download filename is too long\n", __func__);
        return 0;
    }
    return 1;
}

/* Ranges are what makes <video> playback work: the browser aborts the progressive
   stream and re-requests from an offset whenever it seeks or refills its buffer,
   and answering that with a 200 from byte zero leaves the player stuck on a
   spinner. Returns 1 for a satisfiable range, 0 for "send the whole file"
   (absent, malformed, or multi-range), -1 for unsatisfiable. */
static int parse_byte_range(const char* header, long long file_size, long long* out_start, long long* out_end) {
    if (!header || strncmp(header, "bytes=", 6) != 0 || file_size <= 0) {
        return 0;
    }

    const char* spec = header + 6;
    while (*spec == ' ') spec++;
    if (strchr(spec, ',')) {
        return 0;  // Multi-range: rare from media players, not worth a multipart body.
    }

    const char* dash = strchr(spec, '-');
    if (!dash) {
        return 0;
    }

    long long start = 0;
    long long end = file_size - 1;

    if (dash == spec) {
        // "bytes=-N": the last N bytes. Players use this to find the moov atom.
        long long suffix = atoll(dash + 1);
        if (suffix <= 0) {
            return -1;
        }
        start = (suffix >= file_size) ? 0 : file_size - suffix;
    } else {
        start = atoll(spec);
        if (dash[1] != '\0') {
            end = atoll(dash + 1);
        }
    }

    if (start < 0 || start >= file_size) {
        return -1;
    }
    if (end >= file_size) {
        end = file_size - 1;
    }
    if (end < start) {
        return -1;
    }

    *out_start = start;
    *out_end = end;
    return 1;
}

static int stream_file_response(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request, const char* path, const char* content_type, const char* disposition, const char* filename) {
    long long started_ms = monotonic_ms();
    LOG("%s: start path=%s disposition=%s filename=%s\n", __func__, path ? path : "(null)", disposition ? disposition : "(null)", filename ? filename : "(null)");

    FILE* file = fopen(path, "rb");
    if (!file) {
        LOG_WARN("%s: open failed path=%s err=%s\n", __func__, path ? path : "(null)", strerror(errno));
        ACAP_HTTP_Respond_Error(response, 404, "File not found");
        return 0;
    }

    // FastCGI exposes no public per-request timeout API. Bound writes on the accepted
    // connection so a client that stops reading cannot make shutdown wait forever.
    if (response && response->ipcFd >= 0) {
        struct timeval send_timeout = { .tv_sec = 2, .tv_usec = 0 };
        setsockopt(response->ipcFd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
    }

    fseek(file, 0, SEEK_END);
    long long file_size = (long long)ftell(file);
    fseek(file, 0, SEEK_SET);

    /* A live recording keeps growing, so the export/preview file behind this path
       can be rebuilt and renamed while a player is part-way through it. The open
       handle above keeps this response consistent, but a later ranged request
       reopens the path and would splice bytes from a different file into the same
       playback. Tag the response with size+mtime and honour If-Range: when the
       browser asks for more of a file that no longer exists, it gets the whole
       current one (200) instead of a corrupt mix. */
    char etag[96];
    struct stat file_st;
    if (fstat(fileno(file), &file_st) == 0) {
        snprintf(etag, sizeof(etag), "\"%lld-%lld\"",
                 (long long)file_st.st_size, (long long)file_st.st_mtime);
    } else {
        snprintf(etag, sizeof(etag), "\"%lld\"", file_size);
    }

    const char* if_range = ACAP_HTTP_Request_Header(request, "HTTP_IF_RANGE");
    const char* range_header = ACAP_HTTP_Request_Header(request, "HTTP_RANGE");
    if (if_range && strcmp(if_range, etag) != 0) {
        LOG("%s: file changed since range was issued path=%s if_range=%s etag=%s\n",
            __func__, path ? path : "(null)", if_range, etag);
        range_header = NULL;
    }
    long long range_start = 0;
    long long range_end = file_size > 0 ? file_size - 1 : 0;
    int range = parse_byte_range(range_header, file_size, &range_start, &range_end);

    if (range < 0) {
        LOG_WARN("%s: unsatisfiable range path=%s range=%s size=%lld\n",
                 __func__, path ? path : "(null)", range_header, file_size);
        ACAP_HTTP_Respond_String(response, "Status: 416 Range Not Satisfiable\r\n");
        ACAP_HTTP_Respond_String(response, "Content-Range: bytes */%lld\r\n", file_size);
        ACAP_HTTP_Respond_String(response, "Content-Length: 0\r\n");
        ACAP_HTTP_Respond_String(response, "\r\n");
        fclose(file);
        return 0;
    }

    long long send_bytes = range ? (range_end - range_start + 1) : file_size;

    ACAP_HTTP_Respond_String(response, range ? "Status: 206 Partial Content\r\n" : "Status: 200 OK\r\n");
    ACAP_HTTP_Respond_String(response, "Content-Type: %s\r\n", content_type);
    ACAP_HTTP_Respond_String(response, "Content-Disposition: %s; filename=\"%s\"; filename*=UTF-8''%s\r\n", disposition, filename, filename);
    ACAP_HTTP_Respond_String(response, "Accept-Ranges: bytes\r\n");
    ACAP_HTTP_Respond_String(response, "ETag: %s\r\n", etag);
    ACAP_HTTP_Respond_String(response, "Cache-Control: no-cache\r\n");
    if (range) {
        ACAP_HTTP_Respond_String(response, "Content-Range: bytes %lld-%lld/%lld\r\n", range_start, range_end, file_size);
    }
    ACAP_HTTP_Respond_String(response, "Content-Length: %lld\r\n", send_bytes);
    ACAP_HTTP_Respond_String(response, "\r\n");

    char* buffer = malloc(65536);
    if (!buffer) {
        fclose(file);
        ACAP_HTTP_Respond_Error(response, 500, "Memory allocation failed");
        return 0;
    }

    if (range && fseek(file, (long)range_start, SEEK_SET) != 0) {
        LOG_WARN("%s: seek failed path=%s offset=%lld err=%s\n",
                 __func__, path ? path : "(null)", range_start, strerror(errno));
        free(buffer);
        fclose(file);
        return 0;
    }

    size_t bytes_read;
    long long bytes_sent = 0;
    long long remaining = send_bytes;
    while (remaining > 0) {
        if (ACAP_Shutdown_Requested()) {
            LOG("%s: shutdown interrupted stream path=%s bytes_sent=%lld\n",
                __func__, path ? path : "(null)", bytes_sent);
            break;
        }
        size_t want = remaining < 65536 ? (size_t)remaining : 65536;
        bytes_read = fread(buffer, 1, want, file);
        if (bytes_read == 0) {
            break;
        }
        if (ACAP_HTTP_Respond_Data(response, bytes_read, buffer) != 1) {
            // Normally just the browser cancelling a download or seeking in a
            // video, not a server fault - the completion line below has the detail.
            LOG("%s: client closed early path=%s bytes_sent=%lld\n", __func__, path ? path : "(null)", bytes_sent);
            break;
        }
        bytes_sent += (long long)bytes_read;
        remaining -= (long long)bytes_read;
    }

    free(buffer);
    fclose(file);
    LOG("%s: done path=%s size=%lld range=%lld-%lld sent=%lld elapsed_ms=%lld\n",
        __func__, path ? path : "(null)", file_size,
        range ? range_start : 0, range ? range_end : (file_size > 0 ? file_size - 1 : 0),
        bytes_sent, monotonic_ms() - started_ms);
    return 1;
}

cJSON* Recordings_Get_List(void) {
    return recording_store_snapshot();
}

cJSON* Recordings_Get_Metadata(const char* profileId) {
    return recording_store_get_copy(profileId);
}

int Recordings_Capture(cJSON* profile) {
    int result = recording_store_capture_profile(profile);
    return result ? 0 : -1;
}

static int Archive_Sealed(const cJSON* sealed) {
    const char* archive_id = sealed->string;
    const char* profileID = cJSON_GetStringValue(cJSON_GetObjectItem(sealed, "profileId"));
    const char* key = cJSON_GetStringValue(cJSON_GetObjectItem(sealed, "mediaKey"));
    const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(sealed, "profileName"));
    char archivePath[PATH_MAX_LEN];
    char archiveFilename[PATH_MAX_LEN];
    char archiveFullPath[PATH_MAX_LEN];
    char stagingPath[PATH_MAX_LEN];
    char stagingMetadataPath[PATH_MAX_LEN + 6];
    char error[256] = "";

    long long started_ms = monotonic_ms();

    if (!profileID || !key || !name || !archive_id || !g_uuid_string_is_valid(archive_id)) {
        LOG_WARN("%s: Invalid sealed archive metadata\n", __func__);
        return -1;
    }

	LOG_TRACE("%s: Entry %s",__func__,profileID);
    if (!storage_archive_dir(archivePath, sizeof(archivePath)) ||
        !storage_ensure_directory(archivePath, error, sizeof(error))) {
        LOG_WARN("%s: Failed to prepare archive directory: %s\n", __func__, error);
        return -1;
    }

    double first = cJSON_GetNumberValue(cJSON_GetObjectItem(sealed, "first"));
    double last = cJSON_GetNumberValue(cJSON_GetObjectItem(sealed, "last"));
    double cutoff = cJSON_GetNumberValue(cJSON_GetObjectItem(sealed, "cutoff"));
    if (!build_download_filename(archiveFilename, sizeof(archiveFilename), name,
                                 cutoff, first, last, 1)) {
        return -1;
    }
    char stagingName[64];
    snprintf(stagingName, sizeof(stagingName), ".archive-%s.mp4", archive_id);
    if (!storage_join(archiveFullPath, sizeof(archiveFullPath), archivePath, archiveFilename)) {
        LOG_WARN("%s: Archive filename is too long\n", __func__);
        return -1;
    }
    if (!storage_join(stagingPath, sizeof(stagingPath), archivePath, stagingName)) {
        LOG_WARN("%s: Archive staging path is too long\n", __func__);
        return -1;
    }
    snprintf(stagingMetadataPath, sizeof(stagingMetadataPath), "%s.json", stagingPath);

    g_rec_mutex_lock(&archive_list_mutex);
    if (!ArchiveList) load_archive_list();
    for (cJSON* item = ArchiveList ? ArchiveList->child : NULL; item; item = item->next) {
        const char* filename = cJSON_GetStringValue(cJSON_GetObjectItem(item, "filename"));
        const char* published_id = cJSON_GetStringValue(cJSON_GetObjectItem(item, "archiveId"));
        if (g_strcmp0(published_id, archive_id) != 0 &&
            g_strcmp0(filename, archiveFilename) != 0) continue;
        struct stat st;
        double indexed_size = cJSON_GetNumberValue(cJSON_GetObjectItem(item, "size"));
        if (g_strcmp0(published_id, archive_id) != 0) {
            g_rec_mutex_unlock(&archive_list_mutex);
            LOG_WARN("%s: Archive filename is already in use: %s\n", __func__, archiveFilename);
            return -1;
        }
        if (!storage_name_is_safe(filename) ||
            !storage_join(archiveFullPath, sizeof(archiveFullPath), archivePath, filename)) {
            g_rec_mutex_unlock(&archive_list_mutex);
            LOG_WARN("%s: Invalid published archive path\n", __func__);
            return -1;
        }
        if (stat(archiveFullPath, &st) == 0 && st.st_size > 0 && st.st_size == indexed_size) {
            int saved = save_archive_list();
            g_rec_mutex_unlock(&archive_list_mutex);
            if (saved == 1) {
                if (unlink(stagingPath) != 0 && errno != ENOENT) {
                    LOG_WARN("%s: Could not remove archive staging link: %s\n", __func__, strerror(errno));
                }
                if (unlink(stagingMetadataPath) != 0 && errno != ENOENT) {
                    LOG_WARN("%s: Could not remove archive staging metadata: %s\n", __func__, strerror(errno));
                }
                media_exclusive_lock();
                saved = recording_store_finish_archive(archive_id);
                media_exclusive_unlock();
            }
            return saved == 1 ? 0 : -1;
        }
        g_rec_mutex_unlock(&archive_list_mutex);
        LOG_WARN("%s: Indexed archive is missing or changed: %s\n", __func__, archiveFilename);
        return -1;
    }
    g_rec_mutex_unlock(&archive_list_mutex);

    struct stat existing;
    int already_published = lstat(archiveFullPath, &existing) == 0;
    if (already_published && !archive_file_is_staged(stagingPath, archiveFullPath)) {
        LOG_WARN("%s: Archive filename is already in use: %s\n", __func__, archiveFilename);
        return -1;
    }
    if (!already_published && errno != ENOENT) {
        LOG_WARN("%s: Could not check archive filename: %s\n", __func__, strerror(errno));
        return -1;
    }
    cJSON *fpsItem = cJSON_GetObjectItem(sealed, "fps");
    int fps = fpsItem ? fpsItem->valueint : 10;
    LOG("%s: profile=%s fps=%d output=%s\n", __func__, profileID, fps, archiveFullPath);
    cJSON *recordingMetadata = NULL;
    if (already_published) {
        gchar* json = NULL;
        GError* read_error = NULL;
        if (!g_file_get_contents(stagingMetadataPath, &json, NULL, &read_error)) {
            LOG_WARN("%s: Could not recover archive metadata: %s\n", __func__, read_error->message);
            g_error_free(read_error);
            return -1;
        }
        recordingMetadata = cJSON_Parse(json);
        g_free(json);
        if (!cJSON_IsObject(recordingMetadata)) {
            LOG_WARN("%s: Invalid archive staging metadata\n", __func__);
            cJSON_Delete(recordingMetadata);
            return -1;
        }
    }
    if (!already_published && !media_generate_archive(key, fps, stagingPath, &recordingMetadata)) {
        LOG_WARN("%s: Failed to create archive MP4 profile=%s fps=%d output=%s err=%s\n",
                 __func__, profileID, fps, archiveFullPath, media_last_error());
        unlink(stagingPath);
        cJSON_Delete(recordingMetadata);
        return -1;
    }
    if (!already_published) {
        char* json = cJSON_PrintUnformatted(recordingMetadata);
        GError* write_error = NULL;
        int saved = json && g_file_set_contents_full(stagingMetadataPath, json, -1,
                    G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0644, &write_error);
        free(json);
        if (!saved) {
            LOG_WARN("%s: Could not save archive staging metadata: %s\n", __func__,
                     write_error ? write_error->message : "serialization failed");
            if (write_error) g_error_free(write_error);
            cJSON_Delete(recordingMetadata);
            return -1;
        }
        if (link(stagingPath, archiveFullPath) != 0) {
            LOG_WARN("%s: Could not publish archive %s without overwriting: %s\n",
                     __func__, archiveFilename, strerror(errno));
            cJSON_Delete(recordingMetadata);
            return -1;
        }
    }
    fpsItem = cJSON_GetObjectItem(recordingMetadata, "fps");

    struct stat archiveStat;
    if (stat(archiveFullPath, &archiveStat) == -1) {
        LOG_WARN("%s: Failed to stat archive MP4 %s\n", __func__, archiveFullPath);
        cJSON_Delete(recordingMetadata);
        return -1;
    }
    int archive_fd = open(archiveFullPath, O_RDONLY);
    int archive_dir_fd = open(archivePath, O_RDONLY | O_DIRECTORY);
    int archive_synced = archive_fd >= 0 && fsync(archive_fd) == 0 &&
                         archive_dir_fd >= 0 && fsync(archive_dir_fd) == 0;
    if (archive_fd >= 0) close(archive_fd);
    if (archive_dir_fd >= 0) close(archive_dir_fd);
    if (!archive_synced) {
        LOG_WARN("%s: Failed to synchronize archive: %s\n", __func__, strerror(errno));
        cJSON_Delete(recordingMetadata);
        return -1;
    }

    // Validate metadata fields before creating archive entry
    cJSON *sizeItem   = cJSON_GetObjectItem(recordingMetadata, "sizeBytes") ? cJSON_GetObjectItem(recordingMetadata, "sizeBytes") : cJSON_GetObjectItem(recordingMetadata, "size");
    cJSON *imagesItem = cJSON_GetObjectItem(recordingMetadata, "images");
    cJSON *firstItem  = cJSON_GetObjectItem(recordingMetadata, "first");
    cJSON *lastItem   = cJSON_GetObjectItem(recordingMetadata, "last");
    if (!sizeItem || !imagesItem || !fpsItem || !firstItem || !lastItem) {
        LOG_WARN("%s: Incomplete metadata for profile %s\n", __func__, profileID);
        cJSON_Delete(recordingMetadata);
        return -1;
    }

    // Create archive entry
    cJSON *recordingInfo = cJSON_CreateObject();
    cJSON_AddStringToObject(recordingInfo, "archiveId", archive_id);
    cJSON_AddStringToObject(recordingInfo, "profileName", name);
    cJSON_AddNumberToObject(recordingInfo, "cutoff",
                           cJSON_GetNumberValue(cJSON_GetObjectItem(sealed, "cutoff")));
    cJSON_AddStringToObject(recordingInfo, "id", profileID);
    cJSON_AddStringToObject(recordingInfo, "filename", archiveFilename);
    cJSON_AddNumberToObject(recordingInfo, "size",   archiveStat.st_size);
    cJSON_AddNumberToObject(recordingInfo, "sourceSize", sizeItem->valuedouble);
    cJSON_AddNumberToObject(recordingInfo, "frames", imagesItem->valueint);
    cJSON_AddNumberToObject(recordingInfo, "fps",    fpsItem->valueint);
    cJSON_AddNumberToObject(recordingInfo, "first",  firstItem->valuedouble);
    cJSON_AddNumberToObject(recordingInfo, "last",   lastItem->valuedouble);
    cJSON_AddStringToObject(recordingInfo, "container", "mp4");
    cJSON_AddStringToObject(recordingInfo, "codec", "h264");

    // Add to archive list and save
    g_rec_mutex_lock(&archive_list_mutex);
    if (!ArchiveList) {
        load_archive_list();
    }
    int added = cJSON_AddItemToArray(ArchiveList, recordingInfo);
    int index_saved = added ? save_archive_list() : 0;
    if (!index_saved) {
        cJSON_Delete(added ? cJSON_DetachItemViaPointer(ArchiveList, recordingInfo) : recordingInfo);
    }
    g_rec_mutex_unlock(&archive_list_mutex);
    if (index_saved != 1) {
        LOG_WARN("%s: Archive index was not durably saved for profile=%s\n", __func__, profileID);
        cJSON_Delete(recordingMetadata);
        return -1;
    }
    if (unlink(stagingPath) != 0) {
        LOG_WARN("%s: Could not remove archive staging link: %s\n", __func__, strerror(errno));
    }
    if (unlink(stagingMetadataPath) != 0) {
        LOG_WARN("%s: Could not remove archive staging metadata: %s\n", __func__, strerror(errno));
    }
    media_exclusive_lock();
    int finished = recording_store_finish_archive(archive_id);
    media_exclusive_unlock();
    if (!finished) LOG_WARN("%s: Published archive %s still needs cleanup\n", __func__, archive_id);

    cJSON_Delete(recordingMetadata);

    // Update profile archived timestamp. Goes through the store so the profile
    // tree is only ever touched under its lock - see the note in timelapse.c.
    Timelapse_Set_Profile_Number(profileID, "archived", ACAP_DEVICE_Timestamp());

    LOG("%s: success profile=%s file=%s size=%lld elapsed_ms=%lld\n",
        __func__, profileID, archiveFilename, (long long)archiveStat.st_size, monotonic_ms() - started_ms);
	//pthread_mutex_unlock(&recordings_mutex);
    return 0;
}

int Recordings_Delete_Archive(const char* filename) {
    if (!filename) {
        LOG_WARN("%s: Missing filename\n", __func__);
        return 0;
    }

    g_rec_mutex_lock(&archive_list_mutex);

    // Load archive list if not loaded
    if (!ArchiveList) {
        load_archive_list();
    }

    for (cJSON* item = ArchiveList ? ArchiveList->child : NULL; item; item = item->next) {
        const char* id = cJSON_GetStringValue(cJSON_GetObjectItem(item, "filename"));
        const char* archive_id = cJSON_GetStringValue(cJSON_GetObjectItem(item, "archiveId"));
        if (g_strcmp0(id, filename) == 0 && recording_store_archive_is_pending(archive_id)) {
            LOG_WARN("%s: Archive cleanup is still pending for %s\n", __func__, filename);
            g_rec_mutex_unlock(&archive_list_mutex);
            return 0;
        }
    }

    // Find and remove the entry in ArchiveList
    int found = 0;
    cJSON *newArchiveList = cJSON_CreateArray();
    cJSON *item = ArchiveList->child;
    while(item) {
        const char *id = cJSON_GetObjectItem(item, "filename")->valuestring;
        if (strcmp(id, filename) == 0) {
            found = 1;
            char filepath[PATH_MAX_LEN];
            char archive_dir[PATH_MAX_LEN];
            if (storage_archive_dir(archive_dir, sizeof(archive_dir)) &&
                storage_join(filepath, sizeof(filepath), archive_dir, filename)) {
                unlink(filepath);
            }
        } else {
            cJSON_AddItemToArray(newArchiveList, cJSON_Duplicate(item, 1));
        }
		item = item->next;
    }


    // Update and save archive list
    if (found) {
        cJSON_Delete(ArchiveList);
        ArchiveList = newArchiveList;
        save_archive_list();
    } else {
        cJSON_Delete(newArchiveList);
	}

    g_rec_mutex_unlock(&archive_list_mutex);

    return found;
}

int Recordings_Delete_Profile_Media(const char* profileId) {
    if (!profileId || !media_job_try_admit()) {
        return 0;
    }

    media_storage_transaction_lock();
    media_exclusive_lock();

    cJSON* pending = recording_store_pending_snapshot();
    if (!pending) {
        media_exclusive_unlock();
        media_storage_transaction_unlock();
        media_job_release();
        return 0;
    }
    for (cJSON* entry = pending->child; entry; entry = entry->next) {
        const char* source_id = cJSON_GetStringValue(cJSON_GetObjectItem(entry, "profileId"));
        if (g_strcmp0(source_id, profileId) == 0 && !recording_store_finish_archive(entry->string)) {
            cJSON_Delete(pending);
            media_exclusive_unlock();
            media_storage_transaction_unlock();
            media_job_release();
            return 0;
        }
    }
    cJSON_Delete(pending);

    g_rec_mutex_lock(&archive_list_mutex);

    if (!ArchiveList) {
        load_archive_list();
    }

    int removed_archives = 0;
    cJSON* newArchiveList = cJSON_CreateArray();
    if (!newArchiveList) {
        g_rec_mutex_unlock(&archive_list_mutex);
        media_exclusive_unlock();
        media_storage_transaction_unlock();
        media_job_release();
        return 0;
    }

    cJSON* item = ArchiveList ? ArchiveList->child : NULL;
    while (item) {
        const char* source_id = cJSON_GetStringValue(cJSON_GetObjectItem(item, "id"));
        const char* filename = cJSON_GetStringValue(cJSON_GetObjectItem(item, "filename"));
        if (source_id && strcmp(source_id, profileId) == 0) {
            if (filename) {
                char filepath[PATH_MAX_LEN];
                char archive_dir[PATH_MAX_LEN];
                if (storage_archive_dir(archive_dir, sizeof(archive_dir)) &&
                    storage_join(filepath, sizeof(filepath), archive_dir, filename)) {
                    unlink(filepath);
                }
            }
            removed_archives++;
        } else {
            cJSON_AddItemToArray(newArchiveList, cJSON_Duplicate(item, 1));
        }
        item = item->next;
    }

    if (removed_archives > 0) {
        cJSON_Delete(ArchiveList);
        ArchiveList = newArchiveList;
        save_archive_list();
    } else {
        cJSON_Delete(newArchiveList);
    }

    g_rec_mutex_unlock(&archive_list_mutex);

    int clear_ok = recording_store_clear(profileId);
    media_exclusive_unlock();
    media_storage_transaction_unlock();
    media_job_release();
    LOG("%s: profile=%s clear=%s removed_archives=%d\n",
        __func__, profileId, clear_ok ? "ok" : "failed", removed_archives);
    return clear_ok;
}

static void
HTTP_Endpoint_Image(const ACAP_HTTP_Response response,
                              const ACAP_HTTP_Request request) {
    const char* method = ACAP_HTTP_Get_Method(request);
    LOG_TRACE("%s: %s\n", __func__, method);

    if (strcmp(method, "GET") != 0) {
        ACAP_HTTP_Respond_Error(response, 405, "Method not allowed");
        return;
    }

    const char* profileId = ACAP_HTTP_Request_Param(request, "id");
    const char* indexStr = ACAP_HTTP_Request_Param(request, "index");

    LOG_TRACE("%s: %s %s\n", __func__, profileId, indexStr);

    if (!profileId || !indexStr) {
        ACAP_HTTP_Respond_Error(response, 400, "Missing parameters");
        return;
    }

    int index = atoi(indexStr);

    // Read frame index
    char framepath[PATH_MAX_LEN];
    g_autofree char* key = recording_store_live_key(profileId);
    if (!key || !storage_frame_path(framepath, sizeof(framepath), key, (unsigned)index)) {
        ACAP_HTTP_Respond_Error(response, 500, "Failed to build frame path");
        return;
    }

    FILE* framefile = fopen(framepath, "rb");
    if (!framefile) {
        ACAP_HTTP_Respond_Error(response, 404, "Frame not found");
        return;
    }

    fseek(framefile, 0, SEEK_END);
    long frame_size = ftell(framefile);
    fseek(framefile, 0, SEEK_SET);

	char* buffer = malloc(frame_size);
	if (!buffer) {
		fclose(framefile);
		ACAP_HTTP_Respond_Error(response, 500, "Memory allocation failed");
		return;
	}

	fread(buffer, 1, frame_size, framefile);
    fclose(framefile);

    ACAP_HTTP_Respond_String(response, "Status: 200 OK\r\n");
    ACAP_HTTP_Respond_String(response, "Content-Type: image/jpeg\r\n");
    ACAP_HTTP_Respond_String(response, "Content-Length: %ld\r\n", frame_size);
    ACAP_HTTP_Respond_String(response, "\r\n");

    int result = ACAP_HTTP_Respond_Data(response, (size_t)frame_size, buffer);
    if (result != 1) {
        LOG_WARN("%s: Failed to send image data\n", __func__);
    }

    free(buffer);
}

static void HTTP_Endpoint_Export(const ACAP_HTTP_Response response,
                               const ACAP_HTTP_Request request) {
    const char* method = ACAP_HTTP_Get_Method(request);
	long long started_ms = monotonic_ms();
	LOG_TRACE("%s: %s\n", __func__,method);
    if (strcmp(method, "GET") != 0) {
        ACAP_HTTP_Respond_Error(response, 405, "Method not allowed");
        return;
    }

    const char* profileId = ACAP_HTTP_Request_Param(request, "id");
    if (!profileId) {
        ACAP_HTTP_Respond_Error(response, 400, "Missing parameters");
        return;
    }

    cJSON* profile = Timelapse_Get_Profile(profileId);
    int fps = 10;
    char profile_name[PATH_MAX_LEN];
    g_strlcpy(profile_name, profileId, sizeof(profile_name));
    if (profile) {
        cJSON* fps_item = cJSON_GetObjectItem(profile, "fps");
        cJSON* name_item = cJSON_GetObjectItem(profile, "name");
        if (fps_item && fps_item->type == cJSON_Number) {
            fps = fps_item->valueint;
        }
        if (name_item && name_item->valuestring && name_item->valuestring[0]) {
            g_strlcpy(profile_name, name_item->valuestring, sizeof(profile_name));
        }
        cJSON_Delete(profile);
    }

	if( fps < 1 ) fps = 1;
	if (fps > 60) fps = 60;
	LOG_TRACE("%s: %s fps=%d\n", __func__, profileId, fps );

    char output_path[PATH_MAX_LEN];
    g_autofree char* key = recording_store_live_key(profileId);
    if (!key || !storage_export_path(output_path, sizeof(output_path), key, fps)) {
        ACAP_HTTP_Respond_Error(response, 500, "Failed to build export path");
        return;
    }

    // The frontend always does a background PUT (forces a full catch-up) + poll before this
    // GET, so the export is normally already exactly what's needed - just stream it. Only build
    // synchronously here as a fallback for a direct GET with no preceding PUT (bookmark, API
    // caller, old page). Deliberately NOT re-forcing a catch-up when the file already exists:
    // doing so would chase whatever's been captured in the meantime, which is exactly the
    // "images keep landing while the job runs" churn this avoids, per how this app's meant to
    // be used - a click either prepares (PUT) or fetches (GET), never both in one request.
    struct stat export_stat;
    int export_exists = stat(output_path, &export_stat) == 0 && S_ISREG(export_stat.st_mode) && export_stat.st_size > 0;
    if (!export_exists) {
        if (!media_job_try_admit()) {
            ACAP_HTTP_Respond_Error(response, 409, "Another media operation is already running");
            return;
        }
        int generated = media_process_pending_force(profileId, fps);
        media_job_release();
        if (!generated) {
            int status = media_ffmpeg_available() ? 500 : 503;
            LOG_WARN("%s: failed profile=%s fps=%d status=%d err=%s\n", __func__, profileId, fps, status, media_last_error());
            ACAP_HTTP_Respond_Error(response, status, media_last_error());
            return;
        }
        g_clear_pointer(&key, g_free);
        key = recording_store_live_key(profileId);
        if (!key || !storage_export_path(output_path, sizeof(output_path), key, fps) ||
            access(output_path, R_OK) != 0) {
            ACAP_HTTP_Respond_Error(response, 409, "Recording changed during export; try again");
            return;
        }
    }

    LOG("%s: generated profile=%s fps=%d path=%s elapsed_ms=%lld\n", __func__, profileId, fps, output_path, monotonic_ms() - started_ms);

    char download_name[PATH_MAX_LEN];
    cJSON* metadata = recording_store_get_media_copy(key);
    double first = cJSON_GetNumberValue(cJSON_GetObjectItem(metadata, "first"));
    double last = cJSON_GetNumberValue(cJSON_GetObjectItem(metadata, "last"));
    cJSON_Delete(metadata);
    if (!build_download_filename(download_name, sizeof(download_name), profile_name,
                                 ACAP_DEVICE_Timestamp(), first, last, 0)) {
        ACAP_HTTP_Respond_Error(response, 500, "Failed to build recording download filename");
        return;
    }
    stream_file_response(response, request, output_path, "video/mp4", "attachment", download_name);
}

static void HTTP_Endpoint_Video(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
    const char* method = ACAP_HTTP_Get_Method(request);
    long long started_ms = monotonic_ms();

    const char* profileId = ACAP_HTTP_Request_Param(request, "id");
    const char* fpsString = ACAP_HTTP_Request_Param(request, "fps");
    if (!profileId) {
        ACAP_HTTP_Respond_Error(response, 400, "Missing profile id");
        return;
    }

    int fps = fpsString ? atoi(fpsString) : 10;
    if( fps < 1 ) fps = 1;
    if (fps > 60) fps = 60;

    // Queue (or refresh) the disposable preview in the background - see Queue_Preview_Media's
    // comment for why this must not block. The follow-up GET below picks up whatever it built.
    if (strcmp(method, "PUT") == 0) {
        LOG("%s: queueing preview profile=%s fps=%d\n", __func__, profileId, fps);
        if (Queue_Preview_Media(profileId, fps)) {
            ACAP_HTTP_Respond_Text(response, "Preview started");
        } else {
            ACAP_HTTP_Respond_Error(response, 500, "Failed to start preview");
        }
        return;
    }

    if (strcmp(method, "GET") != 0) {
        ACAP_HTTP_Respond_Error(response, 405, "Method not allowed");
        return;
    }

    LOG("%s: request profile=%s fps=%d\n", __func__, profileId, fps);

    // Never touches the permanent export cache - see media_generate_preview()'s own comment.
    // Try fetch-only first: the frontend always does a background PUT + poll before this GET,
    // so the preview is normally already exactly what that PUT built - serve it as-is rather
    // than re-checking against a possibly-newer frame count (which is exactly the "images land
    // while the job runs" churn this avoids). Only fall back to building here for a direct GET
    // with no preceding PUT (bookmark, API caller, old page).
    char output_path[PATH_MAX_LEN];
    int preview_ready = media_generate_preview(profileId, fps, output_path, sizeof(output_path), 0);
    if (!preview_ready) {
        if (!media_job_try_admit()) {
            ACAP_HTTP_Respond_Error(response, 409, "Another media operation is already running");
            return;
        }
        preview_ready = media_generate_preview(profileId, fps, output_path, sizeof(output_path), 1);
        media_job_release();
    }
    if (!preview_ready) {
        int status = media_ffmpeg_available() ? 500 : 503;
        LOG_WARN("%s: failed profile=%s fps=%d status=%d err=%s\n", __func__, profileId, fps, status, media_last_error());
        ACAP_HTTP_Respond_Error(response, status, media_last_error());
        return;
    }

    LOG("%s: generated profile=%s fps=%d path=%s elapsed_ms=%lld\n", __func__, profileId, fps, output_path, monotonic_ms() - started_ms);

    stream_file_response(response, request, output_path, "video/mp4", "inline", "preview.mp4");
}

// Adds an "estimatedSize" field (projected final export MP4 size) to a recording
// object for API responses. Only ever called on a snapshot from recording_store,
// never on the live tree - that one gets persisted verbatim on the next capture.
static void Attach_Estimated_Video_Size(cJSON* recording, const char* profileId) {
    if (!recording || !profileId) {
        return;
    }
    cJSON* framesItem = cJSON_GetObjectItem(recording, "frames");
    cJSON* fpsItem = cJSON_GetObjectItem(recording, "fps");
    int frames = framesItem ? framesItem->valueint : 0;
    int fps = (fpsItem && fpsItem->valueint > 0) ? fpsItem->valueint : 10;
    if (frames < 1) {
        return;
    }

    long long estimate = media_estimate_export_size(profileId, fps, frames);
    if (estimate < 0) {
        return;
    }

    cJSON_DeleteItemFromObject(recording, "estimatedSize");
    cJSON_AddNumberToObject(recording, "estimatedSize", (double)estimate);
}

static void
HTTP_Endpoint_Recordings(const ACAP_HTTP_Response response,
                                     const ACAP_HTTP_Request request) {
    const char* method = ACAP_HTTP_Get_Method(request);

	LOG_TRACE("%s: %s\n",__func__,method);

    if (strcmp(method, "GET") == 0) {
        const char* profileId = ACAP_HTTP_Request_Param(request, "id");
        if (profileId) {
            cJSON* out = Recordings_Get_Metadata(profileId);
            if (!out) {
                ACAP_HTTP_Respond_Error(response, 404, "Recording not found");
                return;
            }
            Attach_Estimated_Video_Size(out, profileId);
            ACAP_HTTP_Respond_JSON(response, out);
            cJSON_Delete(out);
        } else {
            cJSON* out = Recordings_Get_List();
            for (cJSON* item = out->child; item; item = item->next) {
                Attach_Estimated_Video_Size(item, item->string);
            }
            ACAP_HTTP_Respond_JSON(response, out);
            cJSON_Delete(out);
        }
        return;
    }

	if (strcmp(method, "DELETE") == 0) {
		const char* profileId = ACAP_HTTP_Request_Param(request, "id");
		if (!profileId) {
			ACAP_HTTP_Respond_Error(response, 400, "Missing profile ID");
			return;
		}

        if (Queue_Reset_Media(profileId)) {
            ACAP_HTTP_Respond_Text(response, "Recording media reset started");
		} else {
            ACAP_HTTP_Respond_Error(response, 500, "Failed to start recording media reset");
		}
		return;
	}

    if (strcmp(method, "PUT") == 0) {
        const char* profileId = ACAP_HTTP_Request_Param(request, "id");
        if (!profileId) {
            ACAP_HTTP_Respond_Error(response, 400, "Missing profile ID");
            return;
        }

        cJSON* profile = Timelapse_Get_Profile(profileId);
        if (!profile) {
            ACAP_HTTP_Respond_Error(response, 404, "Profile not found");
            return;
        }
        cJSON* fpsItem = cJSON_GetObjectItem(profile, "fps");
        int fps = fpsItem ? fpsItem->valueint : 10;
        cJSON_Delete(profile);

        LOG("%s: queueing force-process of pending chunks profile=%s fps=%d\n", __func__, profileId, fps);
        // Runs on a background thread - see the Queue_Refresh_Media comment above for why this
        // request must not block on media_process_pending_force() itself.
        if (Queue_Refresh_Media(profileId, fps)) {
            ACAP_HTTP_Respond_Text(response, "Refresh started");
        } else {
            ACAP_HTTP_Respond_Error(response, 500, "Failed to start refresh");
        }
        return;
    }

    ACAP_HTTP_Respond_Error(response, 405, "Method not allowed");
}

static int archive_download_filename(char* out, size_t out_len, const char* filename,
                                     const cJSON* metadata) {
    if (g_strlcpy(out, filename, out_len) >= out_len) {
        LOG_WARN("%s: Archive filename is too long\n", __func__);
        return 0;
    }
    if (!metadata) return 1;

    const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(metadata, "profileName"));
    cJSON* profile = NULL;
    if (!name) {
        const char* id = cJSON_GetStringValue(cJSON_GetObjectItem(metadata, "id"));
        if (id) profile = Timelapse_Get_Profile(id);
        name = cJSON_GetStringValue(cJSON_GetObjectItem(profile, "name"));
    }
    double first = cJSON_GetNumberValue(cJSON_GetObjectItem(metadata, "first"));
    double last = cJSON_GetNumberValue(cJSON_GetObjectItem(metadata, "last"));
    cJSON* cutoff = cJSON_GetObjectItem(metadata, "cutoff");
    int ok = !name || cJSON_IsNumber(cutoff) ||
             build_download_filename(out, out_len, name, last, first, last, 0);
    cJSON_Delete(profile);
    return ok;
}

// HTTP endpoint implementation for archive
static void HTTP_Endpoint_Archive(const ACAP_HTTP_Response response,
                                  const ACAP_HTTP_Request request) {
    const char *method = ACAP_HTTP_Get_Method(request);
	long long started_ms = monotonic_ms();
	LOG_TRACE("%s: %s\n",__func__,method);
    // Handle GET request: Provide the archive/recordings.json
    if (strcmp(method, "GET") == 0) {
        g_rec_mutex_lock(&archive_list_mutex);
        if (!ArchiveList) {
            load_archive_list();
        }
        cJSON* out = cJSON_Duplicate(ArchiveList, 1);
        g_rec_mutex_unlock(&archive_list_mutex);
        if (!out) {
            ACAP_HTTP_Respond_Error(response, 500, "Failed to read archive list");
            return;
        }
        for (cJSON* entry = out->child; entry; entry = entry->next) {
            const char* filename = cJSON_GetStringValue(cJSON_GetObjectItem(entry, "filename"));
            char display_name[PATH_MAX_LEN];
            if (!filename || !archive_download_filename(display_name, sizeof(display_name),
                                                        filename, entry)) {
                LOG_WARN("%s: Failed to build archive display filename\n", __func__);
                continue;
            }
            cJSON_DeleteItemFromObject(entry, "displayName");
            if (!cJSON_AddStringToObject(entry, "displayName", display_name)) {
                cJSON_Delete(out);
                ACAP_HTTP_Respond_Error(response, 500, "Failed to prepare archive list");
                return;
            }
        }
        ACAP_HTTP_Respond_JSON(response, out);
        cJSON_Delete(out);
        return;
    }

    // Handle DELETE request: Remove an entry from recordings.json and delete the file
	if (strcmp(method, "DELETE") == 0) {
		const char *filename = ACAP_HTTP_Request_Param(request, "filename");
		if (!filename) {
			ACAP_HTTP_Respond_Error(response, 400, "Missing profile filename");
			return;
		}

		if (Recordings_Delete_Archive(filename)) {
			ACAP_HTTP_Respond_Text(response, "Recording deleted");
		} else {
			ACAP_HTTP_Respond_Error(response, 404, "Recording not found");
		}
		return;
	}

    // Handle PUT request: Archive a recording by profile ID
    if (strcmp(method, "PUT") == 0) {
        const char *profileID = ACAP_HTTP_Request_Param(request, "id");
        if (!profileID) {
            ACAP_HTTP_Respond_Error(response, 400, "Missing profile ID");
            return;
        }

        LOG("%s: request profile=%s\n", __func__, profileID);

        // Run the actual (potentially slow) archive on a background thread - see the
        // Queue_Archive_Media comment above for why this can't block this request.
        if (Queue_Archive_Media(profileID)) {
            LOG("%s: queued profile=%s elapsed_ms=%lld\n", __func__, profileID, monotonic_ms() - started_ms);
            ACAP_HTTP_Respond_Text(response, "Archive started");
        } else {
            LOG_WARN("%s: failed to queue profile=%s elapsed_ms=%lld\n", __func__, profileID, monotonic_ms() - started_ms);
            ACAP_HTTP_Respond_Error(response, 500, "Failed to start archive");
        }
        return;
    }

    // If method is not GET or DELETE
    ACAP_HTTP_Respond_Error(response, 405, "Method not allowed");
}

static void HTTP_Endpoint_Download(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
    const char* method = ACAP_HTTP_Get_Method(request);
    if (strcmp(method, "GET") != 0) {
        ACAP_HTTP_Respond_Error(response, 405, "Method not allowed");
        return;
    }

    const char* filename = ACAP_HTTP_Request_Param(request, "filename");
    if (!filename) {
        ACAP_HTTP_Respond_Error(response, 400, "Missing filename parameter");
        return;
    }
    if (!storage_name_is_safe(filename)) {
        ACAP_HTTP_Respond_Error(response, 400, "Invalid filename parameter");
        return;
    }
    const char* inline_param = ACAP_HTTP_Request_Param(request, "inline");

    char filepath[PATH_MAX_LEN];
    char archive_dir[PATH_MAX_LEN];
    if (!storage_archive_dir(archive_dir, sizeof(archive_dir)) ||
        !storage_join(filepath, sizeof(filepath), archive_dir, filename)) {
        ACAP_HTTP_Respond_Error(response, 500, "Failed to build archive path");
        return;
    }

    char download_name[PATH_MAX_LEN];
    g_rec_mutex_lock(&archive_list_mutex);
    if (!ArchiveList) load_archive_list();
    cJSON* metadata = NULL;
    for (cJSON* entry = ArchiveList ? ArchiveList->child : NULL; entry; entry = entry->next) {
        if (g_strcmp0(filename, cJSON_GetStringValue(cJSON_GetObjectItem(entry, "filename"))) == 0) {
            metadata = cJSON_Duplicate(entry, 1);
            break;
        }
    }
    g_rec_mutex_unlock(&archive_list_mutex);
    int ok = archive_download_filename(download_name, sizeof(download_name), filename, metadata);
    cJSON_Delete(metadata);
    if (!ok) {
        ACAP_HTTP_Respond_Error(response, 500, "Failed to build archive download filename");
        return;
    }
    stream_file_response(response, request, filepath, "video/mp4", inline_param && strcmp(inline_param, "1") == 0 ? "inline" : "attachment", download_name);
}


static void HTTP_Endpoint_Test(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
    const char* method = ACAP_HTTP_Get_Method(request);
    if (strcmp(method, "GET") != 0) {
        ACAP_HTTP_Respond_Error(response, 405, "Method not allowed");
        return;
    }
	Retention_Cleanup();
	ACAP_HTTP_Respond_Text(response,"OK");
}

void
Recordings_Reset() {
    recording_store_reset();
    g_rec_mutex_lock(&archive_list_mutex);
	if( ArchiveList )
		cJSON_Delete( ArchiveList );
	ArchiveList = cJSON_CreateArray();
	save_archive_list();
    g_rec_mutex_unlock(&archive_list_mutex);
}

static gboolean check_scheduled_archives(gpointer user_data) {
    (void)user_data;
    if (ACAP_Shutdown_Requested()) return G_SOURCE_REMOVE;
    double now = ACAP_DEVICE_Timestamp();
    cJSON *recordings = Recordings_Get_List();
    for (cJSON *recording = recordings->child; recording; recording = recording->next) {
        cJSON* profile = Timelapse_Get_Profile(recording->string);
        if (profile && recording_store_seal(profile, now, 0, NULL) < 0) {
            LOG_WARN("%s: could not seal profile %s; will retry\n", __func__, recording->string);
        }
        cJSON_Delete(profile);
    }
    cJSON_Delete(recordings);

    GDateTime* local_now = g_date_time_new_now_local();
    static int retention_date;
    if (local_now) {
        int date = g_date_time_get_year(local_now) * 1000 + g_date_time_get_day_of_year(local_now);
        g_date_time_unref(local_now);
        if (date != retention_date) {
            Retention_Cleanup();
            retention_date = date;
        }
    }
    if (!media_job_try_admit()) return G_SOURCE_CONTINUE;
    cJSON* pending = recording_store_pending_snapshot();
    if (pending && pending->child) {
        ACAP_Background_Job_Begin();
        GError* error = NULL;
        GThread* thread = g_thread_try_new("pending-archives", Pending_Archive_Thread, pending, &error);
        if (thread) {
            g_thread_unref(thread);
            return G_SOURCE_CONTINUE;
        }
        LOG_WARN("%s: failed to start archive worker: %s\n", __func__, error->message);
        g_error_free(error);
        ACAP_Background_Job_End();
    }
    cJSON_Delete(pending);
    media_job_release();
    return G_SOURCE_CONTINUE;
}

// This is what actually bounds raw-JPEG disk usage during long unattended stretches: without it,
// nothing would ever fold captured frames into the export cache (and purge the source JPEGs)
// unless someone happened to open the GUI. media_process_pending() only does real work once a
// profile has crossed INCREMENTAL_MIN_PENDING_FRAMES or gone quiet for INCREMENTAL_QUIET_WINDOW_MS
// (see should_process_incremental_update() in media.c) - most ticks are a no-op for most profiles.
static gint chunk_sweep_running = 0;

static gpointer process_chunks_thread(gpointer user_data) {
    (void)user_data;
    // A snapshot, not the live tree: capture on the main thread mutates the real
    // one while this sweep walks it, and encoding a batch below takes real time.
    cJSON *recordings = Recordings_Get_List();
    int processed = 0;
    int skipped = 0;

    for (cJSON *recording = recordings->child; recording; recording = recording->next) {
        const char* profile_id = recording->string;
        cJSON* images = cJSON_GetObjectItem(recording, "images");
        int image_count = images ? images->valueint : 0;
        if (!profile_id || image_count < 1) {
            skipped++;
            continue;
        }

        int fps = Timelapse_Get_Profile_Int(profile_id, "fps", 10);

        if (!media_process_pending(profile_id, fps)) {
            LOG_WARN("%s: skip profile=%s fps=%d err=%s\n", __func__, profile_id, fps, media_last_error());
            skipped++;
        } else {
            processed++;
        }
    }
    cJSON_Delete(recordings);

    LOG("%s: done processed=%d skipped=%d\n", __func__, processed, skipped);
    g_atomic_int_set(&chunk_sweep_running, 0);
    ACAP_Background_Job_End();
    return NULL;
}

// A batch that actually crosses the (now much larger) threshold can take real time to encode -
// this must not run on the main loop thread, or it blocks capture handling for every profile
// for however long that encode takes. Runs on its own GThread instead, same reasoning as the
// Refresh/Archive background jobs above.
static gboolean process_chunks_hourly(gpointer user_data) {
    (void)user_data;
    if (media_job_is_active()) {
        LOG("%s: archive run in progress, skipping this sweep\n", __func__);
        return TRUE;
    }
    if (g_atomic_int_compare_and_exchange(&chunk_sweep_running, 0, 1)) {
        ACAP_Background_Job_Begin();
        GThread* thread = g_thread_new("chunk-sweep", process_chunks_thread, NULL);
        if (thread) {
            g_thread_unref(thread);
        } else {
            ACAP_Background_Job_End();
            g_atomic_int_set(&chunk_sweep_running, 0);
            LOG_WARN("%s: failed to start background sweep thread\n", __func__);
        }
    } else {
        LOG_TRACE("%s: previous sweep still running, skipping this tick\n", __func__);
    }
    return TRUE;
}


int
Recordings_Init(void) {
    LOG_TRACE("%s:\n", __func__);
	recording_store_init();
	load_archive_list();

    check_scheduled_archives(NULL);
    g_timeout_add_seconds(60, check_scheduled_archives, NULL);
    g_timeout_add_seconds(3600, process_chunks_hourly, NULL);


    ACAP_HTTP_Node("recordings", HTTP_Endpoint_Recordings);
    ACAP_HTTP_Node("video", HTTP_Endpoint_Video);
    ACAP_HTTP_Node("export", HTTP_Endpoint_Export);
    ACAP_HTTP_Node("archive", HTTP_Endpoint_Archive);
    ACAP_HTTP_Node("download", HTTP_Endpoint_Download);
    ACAP_HTTP_Node("test", HTTP_Endpoint_Test);

    return 0;
}
