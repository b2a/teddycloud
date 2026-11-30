#include "tonie_history.h"
#include "mutex_manager.h"
#include "handler.h"
#include "handler_sse.h"
#include "toniesJson.h"
#include "server_helpers.h"
#include "fs_ext.h"
#include "str_ext.h"
#include "cJSON.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <time.h>

static char *history_file_path = NULL;
static char *history_tmp_path = NULL;
static cJSON *history_array = NULL;
static uint64_t next_entry_id = 1;

static void tonie_history_record_at(const char *ruid, settings_t *settings, const char *event_type, time_t timestamp, bool emit_sse);

static const char *source_type_to_string(ct_source_t type)
{
    switch (type)
    {
    case CT_SOURCE_TAF:
        return "TAF";
    case CT_SOURCE_TAF_INCOMPLETE:
        return "TAF (incomplete)";
    case CT_SOURCE_TAP_STREAM:
        return "TAP Stream";
    case CT_SOURCE_TAP_CACHED:
        return "TAP Cached";
    case CT_SOURCE_STREAM:
        return "Stream";
    case CT_SOURCE_NONE:
    default:
        return "None";
    }
}

static void format_uid_from_ruid(const char *ruid, char huid[24])
{
    for (size_t i = 0; i < 8; i++)
    {
        size_t hcharId = i * 3;
        size_t rcharId = 16 - (i * 2) - 1;
        huid[hcharId] = (char)toupper((unsigned char)ruid[rcharId - 1]);
        huid[hcharId + 1] = (char)toupper((unsigned char)ruid[rcharId]);
        huid[hcharId + 2] = ':';
    }
    huid[23] = '\0';
}

static bool tonie_history_save_locked(void)
{
    if (history_file_path == NULL || history_tmp_path == NULL || history_array == NULL)
    {
        return false;
    }

    char *json_str = cJSON_PrintUnformatted(history_array);
    if (json_str == NULL)
    {
        TRACE_ERROR("tonie_history: failed to serialize history JSON\r\n");
        return false;
    }

    FsFile *file = fsOpenFile(history_tmp_path, FS_FILE_MODE_WRITE | FS_FILE_MODE_CREATE | FS_FILE_MODE_TRUNC);
    if (file == NULL)
    {
        TRACE_ERROR("tonie_history: failed to open %s for writing\r\n", history_tmp_path);
        osFreeMem(json_str);
        return false;
    }

    size_t len = osStrlen(json_str);
    error_t err = fsWriteFile(file, json_str, len);
    fsCloseFile(file);
    osFreeMem(json_str);

    if (err != NO_ERROR)
    {
        TRACE_ERROR("tonie_history: failed to write %s\r\n", history_tmp_path);
        fsDeleteFile(history_tmp_path);
        return false;
    }

    if (fsFileExists(history_file_path))
    {
        fsDeleteFile(history_file_path);
    }
    err = fsRenameFile(history_tmp_path, history_file_path);
    if (err != NO_ERROR)
    {
        TRACE_ERROR("tonie_history: failed to rename %s to %s\r\n", history_tmp_path, history_file_path);
        return false;
    }

    return true;
}

void tonie_history_init(void)
{
    mutex_lock(MUTEX_HISTORY);

    if (history_file_path != NULL)
    {
        osFreeMem(history_file_path);
        history_file_path = NULL;
    }
    if (history_tmp_path != NULL)
    {
        osFreeMem(history_tmp_path);
        history_tmp_path = NULL;
    }
    if (history_array != NULL)
    {
        cJSON_Delete(history_array);
        history_array = NULL;
    }

    const char *config_dir = settings_get_string("internal.configdirfull");
    history_file_path = custom_asprintf("%s%c%s", config_dir, PATH_SEPARATOR, TONIE_HISTORY_FILE);
    history_tmp_path = custom_asprintf("%s%c%s.tmp", config_dir, PATH_SEPARATOR, TONIE_HISTORY_FILE);

    bool existed = fsFileExists(history_file_path);
    if (existed)
    {
        uint32_t file_size = 0;
        if (fsGetFileSize(history_file_path, &file_size) == NO_ERROR && file_size > 0 && file_size < 16 * 1024 * 1024)
        {
            FsFile *file = fsOpenFile(history_file_path, FS_FILE_MODE_READ);
            if (file != NULL)
            {
                char *buf = osAllocMem(file_size + 1);
                if (buf != NULL)
                {
                    size_t read_len = 0;
                    if (fsReadFile(file, buf, file_size, &read_len) == NO_ERROR)
                    {
                        buf[read_len] = '\0';
                        cJSON *parsed = cJSON_Parse(buf);
                        if (parsed != NULL && cJSON_IsArray(parsed))
                        {
                            history_array = parsed;
                        }
                        else if (parsed != NULL)
                        {
                            cJSON_Delete(parsed);
                        }
                    }
                    osFreeMem(buf);
                }
                fsCloseFile(file);
            }
        }
    }

    if (history_array == NULL)
    {
        history_array = cJSON_CreateArray();
    }

    next_entry_id = 1;
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, history_array)
    {
        cJSON *id_obj = cJSON_GetObjectItemCaseSensitive(item, "id");
        if (cJSON_IsNumber(id_obj) && id_obj->valuedouble >= (double)next_entry_id)
        {
            next_entry_id = (uint64_t)id_obj->valuedouble + 1;
        }
    }

    TRACE_INFO("tonie_history: initialized with %d entries from %s\r\n", cJSON_GetArraySize(history_array), history_file_path);

    mutex_unlock(MUTEX_HISTORY);

    /* On first start without history file, seed with each box's last known placed Tonie */
    if (!existed)
    {
        for (size_t i = 1; i < MAX_OVERLAYS; i++)
        {
            settings_t *box_settings = get_settings_id(i);
            if (!box_settings->internal.config_used)
            {
                continue;
            }
            const char *last_ruid = box_settings->internal.last_ruid;
            uint32_t last_time = settings_get_unsigned_id("internal.last_ruid_time", i);
            if (last_ruid != NULL && osStrlen(last_ruid) == 16 &&
                osStrcmp(last_ruid, "ffffffffffffffff") != 0 &&
                osStrcmp(last_ruid, "FFFFFFFFFFFFFFFF") != 0 &&
                last_time > 0)
            {
                tonie_history_record_at(last_ruid, box_settings, "last_seen", (time_t)last_time, false);
            }
        }
    }
}

void tonie_history_deinit(void)
{
    mutex_lock(MUTEX_HISTORY);

    if (history_array != NULL)
    {
        cJSON_Delete(history_array);
        history_array = NULL;
    }
    if (history_file_path != NULL)
    {
        osFreeMem(history_file_path);
        history_file_path = NULL;
    }
    if (history_tmp_path != NULL)
    {
        osFreeMem(history_tmp_path);
        history_tmp_path = NULL;
    }

    mutex_unlock(MUTEX_HISTORY);
}

void tonie_history_record_uid(uint64_t uid, settings_t *settings, const char *event_type)
{
    uint16_t cuid[9];
    osSprintf((char *)cuid, "%016" PRIX64 "", uid);
    uint16_t cruid[9];
    for (uint8_t i = 0; i < 8; i++)
    {
        cruid[i] = cuid[7 - i];
    }
    cruid[8] = 0;

    tonie_history_record((const char *)cruid, settings, event_type);
}

void tonie_history_record(const char *ruid, settings_t *settings, const char *event_type)
{
    tonie_history_record_at(ruid, settings, event_type, time(NULL), true);
}

static void tonie_history_record_at(const char *ruid, settings_t *settings, const char *event_type, time_t now, bool emit_sse)
{
    if (ruid == NULL || osStrlen(ruid) != 16)
    {
        return;
    }

    char ruid_lower[17];
    for (size_t i = 0; i < 16; i++)
    {
        ruid_lower[i] = (char)tolower((unsigned char)ruid[i]);
    }
    ruid_lower[16] = '\0';

    /* Ignore system sound pseudo-UIDs */
    if (osStrncmp(ruid_lower, "0000000", 7) == 0)
    {
        return;
    }

    settings_t *eff_settings = settings != NULL ? settings : get_settings();
    const char *box_id = (eff_settings->internal.overlayUniqueId != NULL) ? eff_settings->internal.overlayUniqueId : "";
    const char *box_name = "";
    if (eff_settings->boxName != NULL && osStrlen(eff_settings->boxName) > 0)
    {
        box_name = eff_settings->boxName;
    }
    else if (eff_settings->commonName != NULL && osStrlen(eff_settings->commonName) > 0)
    {
        box_name = eff_settings->commonName;
    }
    else
    {
        box_name = "Default";
    }
    const char *box_model = (eff_settings->boxModel != NULL) ? eff_settings->boxModel : "";

    /* Quick dedup check before doing disk I/O */
    mutex_lock(MUTEX_HISTORY);
    if (history_array != NULL && cJSON_GetArraySize(history_array) > 0)
    {
        cJSON *latest = cJSON_GetArrayItem(history_array, 0);
        if (latest != NULL)
        {
            cJSON *prev_ruid = cJSON_GetObjectItemCaseSensitive(latest, "ruid");
            cJSON *prev_box = cJSON_GetObjectItemCaseSensitive(latest, "boxId");
            cJSON *prev_ts = cJSON_GetObjectItemCaseSensitive(latest, "timestamp");
            if (cJSON_IsString(prev_ruid) && cJSON_IsString(prev_box) && cJSON_IsNumber(prev_ts))
            {
                if (osStrcmp(prev_ruid->valuestring, ruid_lower) == 0 &&
                    osStrcmp(prev_box->valuestring, box_id) == 0 &&
                    (now - (time_t)prev_ts->valuedouble) < TONIE_HISTORY_DEDUP_SECONDS)
                {
                    mutex_unlock(MUTEX_HISTORY);
                    return;
                }
            }
        }
    }
    mutex_unlock(MUTEX_HISTORY);

    /* Resolve Tonie metadata outside MUTEX_HISTORY to avoid lock ordering issues */
    tonie_info_t *tonieInfo = getTonieInfoFromRuid(ruid_lower, false, eff_settings);

    char huid[24];
    format_uid_from_ruid(ruid_lower, huid);

    char content_rel[18];
    osSnprintf(content_rel, sizeof(content_rel), "%.8s/%.8s", ruid_lower, ruid_lower + 8);

    const char *model = "";
    const char *source = "";
    const char *source_model = "";
    const char *source_type = "None";
    uint32_t audio_id = 0;
    uint32_t length_seconds = 0;
    size_t track_count = 0;
    bool live = false;
    bool nocloud = false;
    bool valid = false;
    bool exists = false;

    toniesJson_item_t *item = NULL;
    toniesJson_item_t *source_item = NULL;

    cJSON *tracks_json = cJSON_CreateArray();

    if (tonieInfo != NULL)
    {
        valid = tonieInfo->valid;
        exists = tonieInfo->exists;
        live = tonieInfo->json.live;
        nocloud = tonieInfo->json.nocloud;

        if (tonieInfo->json.tonie_model != NULL)
        {
            model = tonieInfo->json.tonie_model;
            item = tonies_byModel(tonieInfo->json.tonie_model);
        }
        if (tonieInfo->json._source_model != NULL)
        {
            source_model = tonieInfo->json._source_model;
            source_item = tonies_byModel(tonieInfo->json._source_model);
        }
        if (tonieInfo->json.source != NULL)
        {
            source = tonieInfo->json.source;
        }
        source_type = source_type_to_string(tonieInfo->json._source_type);

        if (tonieInfo->tafHeader != NULL)
        {
            audio_id = tonieInfo->tafHeader->audio_id;
        }
        length_seconds = tonieInfo->additional.track_positions.length;
        track_count = tonieInfo->additional.track_positions.count;

        /* Populate track names: prefer source_item tracks if overridden, then TAP playlist files, then item tracks */
        if (source_item != NULL && source_item != item && source_item->tracks_count > 0)
        {
            for (size_t i = 0; i < source_item->tracks_count; i++)
            {
                if (source_item->tracks[i] != NULL)
                {
                    cJSON_AddItemToArray(tracks_json, cJSON_CreateString(source_item->tracks[i]));
                }
            }
            if (track_count == 0)
            {
                track_count = source_item->tracks_count;
            }
        }
        else if (tonieInfo->json._tap._valid && tonieInfo->json._tap.filesCount > 0)
        {
            for (size_t i = 0; i < tonieInfo->json._tap.filesCount; i++)
            {
                const char *tname = tonieInfo->json._tap.files[i].name;
                if (tname == NULL || osStrlen(tname) == 0)
                {
                    tname = tonieInfo->json._tap.files[i].filepath;
                }
                if (tname != NULL)
                {
                    cJSON_AddItemToArray(tracks_json, cJSON_CreateString(tname));
                }
            }
            if (track_count == 0)
            {
                track_count = tonieInfo->json._tap.filesCount;
            }
        }
        else if (item != NULL && item->tracks_count > 0)
        {
            for (size_t i = 0; i < item->tracks_count; i++)
            {
                if (item->tracks[i] != NULL)
                {
                    cJSON_AddItemToArray(tracks_json, cJSON_CreateString(item->tracks[i]));
                }
            }
            if (track_count == 0)
            {
                track_count = item->tracks_count;
            }
        }
    }

    cJSON *entry = cJSON_CreateObject();
    cJSON_AddNumberToObject(entry, "timestamp", (double)now);
    cJSON_AddStringToObject(entry, "eventType", event_type != NULL ? event_type : "unknown");
    cJSON_AddStringToObject(entry, "boxId", box_id);
    cJSON_AddStringToObject(entry, "boxName", box_name);
    cJSON_AddStringToObject(entry, "boxModel", box_model);
    cJSON_AddStringToObject(entry, "ruid", ruid_lower);
    cJSON_AddStringToObject(entry, "uid", huid);
    cJSON_AddStringToObject(entry, "model", model);
    cJSON_AddStringToObject(entry, "series", (item != NULL && item->series != NULL) ? item->series : "");
    cJSON_AddStringToObject(entry, "episode", (item != NULL && item->episodes != NULL) ? item->episodes : "");
    cJSON_AddStringToObject(entry, "title", (item != NULL && item->title != NULL) ? item->title : "");
    cJSON_AddStringToObject(entry, "picture", (item != NULL && item->picture != NULL) ? item->picture : "/img_unknown.png");
    cJSON_AddStringToObject(entry, "language", (item != NULL && item->language != NULL) ? item->language : "");
    cJSON_AddStringToObject(entry, "source", source);
    cJSON_AddStringToObject(entry, "sourceType", source_type);
    cJSON_AddStringToObject(entry, "sourceModel", source_model);
    cJSON_AddStringToObject(entry, "sourceSeries", (source_item != NULL && source_item->series != NULL) ? source_item->series : "");
    cJSON_AddStringToObject(entry, "sourceEpisode", (source_item != NULL && source_item->episodes != NULL) ? source_item->episodes : "");
    cJSON_AddStringToObject(entry, "sourceTitle", (source_item != NULL && source_item->title != NULL) ? source_item->title : "");
    cJSON_AddStringToObject(entry, "sourcePicture", (source_item != NULL && source_item->picture != NULL) ? source_item->picture : "");
    cJSON_AddStringToObject(entry, "contentPath", content_rel);
    cJSON_AddNumberToObject(entry, "audioId", (double)audio_id);
    cJSON_AddNumberToObject(entry, "lengthSeconds", (double)length_seconds);
    cJSON_AddNumberToObject(entry, "trackCount", (double)track_count);
    cJSON_AddItemToObject(entry, "tracks", tracks_json);
    cJSON_AddBoolToObject(entry, "live", live);
    cJSON_AddBoolToObject(entry, "nocloud", nocloud);
    cJSON_AddBoolToObject(entry, "valid", valid);
    cJSON_AddBoolToObject(entry, "exists", exists);

    if (tonieInfo != NULL)
    {
        freeTonieInfo(tonieInfo);
    }

    mutex_lock(MUTEX_HISTORY);
    if (history_array == NULL)
    {
        history_array = cJSON_CreateArray();
    }

    /* Re-check dedup under lock in case of concurrent events */
    if (cJSON_GetArraySize(history_array) > 0)
    {
        cJSON *latest = cJSON_GetArrayItem(history_array, 0);
        if (latest != NULL)
        {
            cJSON *prev_ruid = cJSON_GetObjectItemCaseSensitive(latest, "ruid");
            cJSON *prev_box = cJSON_GetObjectItemCaseSensitive(latest, "boxId");
            cJSON *prev_ts = cJSON_GetObjectItemCaseSensitive(latest, "timestamp");
            if (cJSON_IsString(prev_ruid) && cJSON_IsString(prev_box) && cJSON_IsNumber(prev_ts))
            {
                if (osStrcmp(prev_ruid->valuestring, ruid_lower) == 0 &&
                    osStrcmp(prev_box->valuestring, box_id) == 0 &&
                    (now - (time_t)prev_ts->valuedouble) < TONIE_HISTORY_DEDUP_SECONDS)
                {
                    cJSON_Delete(entry);
                    mutex_unlock(MUTEX_HISTORY);
                    return;
                }
            }
        }
    }

    cJSON_AddNumberToObject(entry, "id", (double)next_entry_id++);
    cJSON_InsertItemInArray(history_array, 0, entry);

    while (cJSON_GetArraySize(history_array) > TONIE_HISTORY_MAX_ENTRIES)
    {
        cJSON_DeleteItemFromArray(history_array, cJSON_GetArraySize(history_array) - 1);
    }

    tonie_history_save_locked();
    mutex_unlock(MUTEX_HISTORY);

    if (emit_sse)
    {
        sse_sendEvent("historyUpdate", ruid_lower, true);
    }
}

char *tonie_history_get_json(const char *box_id_filter, size_t limit)
{
    mutex_lock(MUTEX_HISTORY);

    cJSON *root = cJSON_CreateObject();
    cJSON *out_array = cJSON_AddArrayToObject(root, "history");

    if (history_array != NULL)
    {
        size_t count = 0;
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, history_array)
        {
            if (box_id_filter != NULL && osStrlen(box_id_filter) > 0)
            {
                cJSON *bid = cJSON_GetObjectItemCaseSensitive(item, "boxId");
                if (!cJSON_IsString(bid) || osStrcmp(bid->valuestring, box_id_filter) != 0)
                {
                    continue;
                }
            }
            cJSON_AddItemToArray(out_array, cJSON_Duplicate(item, true));
            count++;
            if (limit > 0 && count >= limit)
            {
                break;
            }
        }
    }

    cJSON_AddNumberToObject(root, "total", history_array != NULL ? cJSON_GetArraySize(history_array) : 0);

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    mutex_unlock(MUTEX_HISTORY);
    return json_str;
}

bool tonie_history_clear(void)
{
    mutex_lock(MUTEX_HISTORY);

    if (history_array != NULL)
    {
        cJSON_Delete(history_array);
    }
    history_array = cJSON_CreateArray();
    bool ok = tonie_history_save_locked();

    mutex_unlock(MUTEX_HISTORY);
    return ok;
}

bool tonie_history_delete_entry(uint64_t id)
{
    mutex_lock(MUTEX_HISTORY);

    bool found = false;
    if (history_array != NULL)
    {
        int size = cJSON_GetArraySize(history_array);
        for (int i = 0; i < size; i++)
        {
            cJSON *item = cJSON_GetArrayItem(history_array, i);
            cJSON *id_obj = cJSON_GetObjectItemCaseSensitive(item, "id");
            if (cJSON_IsNumber(id_obj) && (uint64_t)id_obj->valuedouble == id)
            {
                cJSON_DeleteItemFromArray(history_array, i);
                found = true;
                break;
            }
        }
        if (found)
        {
            tonie_history_save_locked();
        }
    }

    mutex_unlock(MUTEX_HISTORY);
    return found;
}
