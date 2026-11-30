#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "settings.h"

#define TONIE_HISTORY_FILE "tonie_history.json"
#define TONIE_HISTORY_MAX_ENTRIES 1000
#define TONIE_HISTORY_DEDUP_SECONDS 15

void tonie_history_init(void);
void tonie_history_deinit(void);

void tonie_history_record(const char *ruid, settings_t *settings, const char *event_type);
void tonie_history_record_uid(uint64_t uid, settings_t *settings, const char *event_type);

char *tonie_history_get_json(const char *box_id_filter, size_t limit);
bool tonie_history_clear(void);
bool tonie_history_delete_entry(uint64_t id);
