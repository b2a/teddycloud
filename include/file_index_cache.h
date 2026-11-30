#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <time.h>

void file_index_cache_init(void);
void file_index_cache_deinit(void);

/* Returns a newly allocated copy of the cached JSON entry string if path + mtime + size match, or NULL on miss. Caller must free with osFreeMem(). */
char *file_index_cache_get(const char *path, time_t mtime, uint64_t size);

/* Stores a copy of json_entry_str in the cache for (path, mtime, size). */
void file_index_cache_put(const char *path, time_t mtime, uint64_t size, const char *json_entry_str);

/* Invalidates a single file path from the cache (e.g. when listened flag or sidecar changes). */
void file_index_cache_invalidate_file(const char *path);

/* Invalidates all cached entries (e.g. when tonies.json / tonies.custom.json is reloaded). */
void file_index_cache_invalidate_all(void);
