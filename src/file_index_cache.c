#include "file_index_cache.h"
#include "mutex_manager.h"
#include "os_port.h"
#include "debug.h"

#include <string.h>

#define FILE_INDEX_CACHE_BUCKETS 2048
#define FILE_INDEX_CACHE_MAX_ENTRIES 8192

typedef struct file_index_cache_entry_s
{
    char *path;
    time_t mtime;
    uint64_t size;
    char *json_str;
    uint64_t access_seq;
    struct file_index_cache_entry_s *next;
} file_index_cache_entry_t;

static file_index_cache_entry_t *cache_buckets[FILE_INDEX_CACHE_BUCKETS];
static size_t cache_count = 0;
static uint64_t cache_access_counter = 0;
static bool cache_initialized = false;

static size_t hash_path(const char *str)
{
    uint64_t hash = 1469598103934665603ULL;
    while (*str)
    {
        hash ^= (unsigned char)(*str++);
        hash *= 1099511628211ULL;
    }
    return (size_t)(hash % FILE_INDEX_CACHE_BUCKETS);
}

static void free_entry(file_index_cache_entry_t *entry)
{
    if (entry == NULL)
    {
        return;
    }
    if (entry->path != NULL)
    {
        osFreeMem(entry->path);
    }
    if (entry->json_str != NULL)
    {
        osFreeMem(entry->json_str);
    }
    osFreeMem(entry);
}

static void clear_locked(void)
{
    for (size_t i = 0; i < FILE_INDEX_CACHE_BUCKETS; i++)
    {
        file_index_cache_entry_t *curr = cache_buckets[i];
        while (curr != NULL)
        {
            file_index_cache_entry_t *next = curr->next;
            free_entry(curr);
            curr = next;
        }
        cache_buckets[i] = NULL;
    }
    cache_count = 0;
}

static void evict_oldest_locked(void)
{
    size_t oldest_bucket = 0;
    file_index_cache_entry_t *oldest_prev = NULL;
    file_index_cache_entry_t *oldest_node = NULL;
    uint64_t min_seq = UINT64_MAX;

    for (size_t i = 0; i < FILE_INDEX_CACHE_BUCKETS; i++)
    {
        file_index_cache_entry_t *prev = NULL;
        file_index_cache_entry_t *curr = cache_buckets[i];
        while (curr != NULL)
        {
            if (curr->access_seq < min_seq)
            {
                min_seq = curr->access_seq;
                oldest_bucket = i;
                oldest_prev = prev;
                oldest_node = curr;
            }
            prev = curr;
            curr = curr->next;
        }
    }

    if (oldest_node != NULL)
    {
        if (oldest_prev != NULL)
        {
            oldest_prev->next = oldest_node->next;
        }
        else
        {
            cache_buckets[oldest_bucket] = oldest_node->next;
        }
        free_entry(oldest_node);
        if (cache_count > 0)
        {
            cache_count--;
        }
    }
}

void file_index_cache_init(void)
{
    mutex_lock(MUTEX_FILE_INDEX_CACHE);
    if (!cache_initialized)
    {
        osMemset(cache_buckets, 0, sizeof(cache_buckets));
        cache_count = 0;
        cache_access_counter = 0;
        cache_initialized = true;
    }
    mutex_unlock(MUTEX_FILE_INDEX_CACHE);
}

void file_index_cache_deinit(void)
{
    mutex_lock(MUTEX_FILE_INDEX_CACHE);
    if (cache_initialized)
    {
        clear_locked();
        cache_initialized = false;
    }
    mutex_unlock(MUTEX_FILE_INDEX_CACHE);
}

char *file_index_cache_get(const char *path, time_t mtime, uint64_t size)
{
    if (path == NULL)
    {
        return NULL;
    }

    mutex_lock(MUTEX_FILE_INDEX_CACHE);
    if (!cache_initialized)
    {
        mutex_unlock(MUTEX_FILE_INDEX_CACHE);
        return NULL;
    }

    size_t bucket = hash_path(path);
    file_index_cache_entry_t *curr = cache_buckets[bucket];
    char *result = NULL;

    while (curr != NULL)
    {
        if (osStrcmp(curr->path, path) == 0)
        {
            if (curr->mtime == mtime && curr->size == size && curr->json_str != NULL)
            {
                curr->access_seq = ++cache_access_counter;
                size_t len = osStrlen(curr->json_str);
                result = osAllocMem(len + 1);
                if (result != NULL)
                {
                    osMemcpy(result, curr->json_str, len + 1);
                }
            }
            break;
        }
        curr = curr->next;
    }

    mutex_unlock(MUTEX_FILE_INDEX_CACHE);
    return result;
}

void file_index_cache_put(const char *path, time_t mtime, uint64_t size, const char *json_entry_str)
{
    if (path == NULL || json_entry_str == NULL)
    {
        return;
    }

    mutex_lock(MUTEX_FILE_INDEX_CACHE);
    if (!cache_initialized)
    {
        osMemset(cache_buckets, 0, sizeof(cache_buckets));
        cache_initialized = true;
    }

    size_t bucket = hash_path(path);
    file_index_cache_entry_t *curr = cache_buckets[bucket];

    while (curr != NULL)
    {
        if (osStrcmp(curr->path, path) == 0)
        {
            size_t jlen = osStrlen(json_entry_str);
            char *copy = osAllocMem(jlen + 1);
            if (copy != NULL)
            {
                osMemcpy(copy, json_entry_str, jlen + 1);
                if (curr->json_str != NULL)
                {
                    osFreeMem(curr->json_str);
                }
                curr->json_str = copy;
                curr->mtime = mtime;
                curr->size = size;
                curr->access_seq = ++cache_access_counter;
            }
            mutex_unlock(MUTEX_FILE_INDEX_CACHE);
            return;
        }
        curr = curr->next;
    }

    if (cache_count >= FILE_INDEX_CACHE_MAX_ENTRIES)
    {
        evict_oldest_locked();
    }

    file_index_cache_entry_t *entry = osAllocMem(sizeof(file_index_cache_entry_t));
    if (entry != NULL)
    {
        size_t plen = osStrlen(path);
        size_t jlen = osStrlen(json_entry_str);
        entry->path = osAllocMem(plen + 1);
        entry->json_str = osAllocMem(jlen + 1);
        if (entry->path != NULL && entry->json_str != NULL)
        {
            osMemcpy(entry->path, path, plen + 1);
            osMemcpy(entry->json_str, json_entry_str, jlen + 1);
            entry->mtime = mtime;
            entry->size = size;
            entry->access_seq = ++cache_access_counter;
            entry->next = cache_buckets[bucket];
            cache_buckets[bucket] = entry;
            cache_count++;
        }
        else
        {
            free_entry(entry);
        }
    }

    mutex_unlock(MUTEX_FILE_INDEX_CACHE);
}

void file_index_cache_invalidate_file(const char *path)
{
    if (path == NULL)
    {
        return;
    }

    mutex_lock(MUTEX_FILE_INDEX_CACHE);
    if (!cache_initialized)
    {
        mutex_unlock(MUTEX_FILE_INDEX_CACHE);
        return;
    }

    size_t bucket = hash_path(path);
    file_index_cache_entry_t *prev = NULL;
    file_index_cache_entry_t *curr = cache_buckets[bucket];

    while (curr != NULL)
    {
        if (osStrcmp(curr->path, path) == 0)
        {
            if (prev != NULL)
            {
                prev->next = curr->next;
            }
            else
            {
                cache_buckets[bucket] = curr->next;
            }
            free_entry(curr);
            if (cache_count > 0)
            {
                cache_count--;
            }
            break;
        }
        prev = curr;
        curr = curr->next;
    }

    mutex_unlock(MUTEX_FILE_INDEX_CACHE);
}

void file_index_cache_invalidate_all(void)
{
    mutex_lock(MUTEX_FILE_INDEX_CACHE);
    if (cache_initialized)
    {
        clear_locked();
    }
    mutex_unlock(MUTEX_FILE_INDEX_CACHE);
}
