/*
 * Copyright (c) 2020, Armink, <armink.ztl@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Initialize interface.
 *
 * Some initialize interface for this library.
 */

#include <flashdb.h>
#include <fdb_low_lvl.h>
#include <string.h>
#include <inttypes.h>

#ifdef FDB_USING_FILE_POSIX_MODE
#if !defined(_MSC_VER)
#include <unistd.h>
#endif
#endif /* FDB_USING_FILE_POSIX_MODE */

#define FDB_LOG_TAG ""

#if !defined(FDB_USING_FAL_MODE) && !defined(FDB_USING_FILE_MODE)
#error "Please defined the FDB_USING_FAL_MODE or FDB_USING_FILE_MODE macro"
#endif

fdb_err_t _fdb_init_ex(fdb_db_t db, const char *name, const char *path, fdb_db_type type, void *user_data)
{
    FDB_ASSERT(db);
    FDB_ASSERT(name);
    FDB_ASSERT(path);

    if (db->init_ok) {
        return FDB_NO_ERR;
    }

    db->name = name;
    db->type = type;
    db->user_data = user_data;

#if FDB_USING_READ_CACHE
    /* the cache serves the loading phases only: it is allocated while a database
     * loads and never again afterwards, see fdb_read_cache.c. fdb_kvdb_init()
     * opens that phase */
    db->read_cache = NULL;
    db->read_cache_sec = FDB_FAILED_ADDR;
    db->read_cache_load = false;
#endif

    if (db->file_mode) {
#ifdef FDB_USING_FILE_MODE
        memset(db->cur_file_sec, FDB_FAILED_ADDR, FDB_FILE_CACHE_TABLE_SIZE * sizeof(db->cur_file_sec[0]));
        /* must set when using file mode */
        FDB_ASSERT(db->sec_size != 0);
        FDB_ASSERT(db->max_size != 0);
#ifdef FDB_USING_FILE_POSIX_MODE
        memset(db->cur_file, -1, FDB_FILE_CACHE_TABLE_SIZE * sizeof(db->cur_file[0]));
#else
        memset(db->cur_file, 0, FDB_FILE_CACHE_TABLE_SIZE * sizeof(db->cur_file[0]));
#endif
        db->storage.dir = path;
        FDB_ASSERT(strlen(path) != 0)
#endif
    } else {
#ifdef FDB_USING_FAL_MODE
        size_t block_size;

        /* FAL (Flash Abstraction Layer) initialization */
        fal_init();
        /* check the flash partition */
        if ((db->storage.part = fal_partition_find(path)) == NULL) {
            FDB_INFO("Error: Partition (%s) not found.\n", path);
            return FDB_PART_NOT_FOUND;
        }

        block_size = fal_flash_device_find(db->storage.part->flash_name)->blk_size;
        if (db->sec_size == 0) {
            db->sec_size = block_size;
        } else {
            /* must be aligned with block size */
            if (db->sec_size % block_size != 0) {
                FDB_INFO("Error: db sector size (%" PRIu32 ") MUST align with block size (%zu).\n", db->sec_size, block_size);
                return FDB_INIT_FAILED;
            }
        }

        db->max_size = db->storage.part->len;
#endif /* FDB_USING_FAL_MODE */
    }

    /* the block size MUST to be the Nth power of 2 */
    FDB_ASSERT((db->sec_size & (db->sec_size - 1)) == 0);
    /* must align with sector size */
    if (db->max_size % db->sec_size != 0) {
        FDB_INFO("Error: db total size (%" PRIu32 ") MUST align with sector size (%" PRIu32 ").\n", db->max_size, db->sec_size);
        return FDB_INIT_FAILED;
    }
    /* must has more than or equal 2 sectors */
    if (db->max_size / db->sec_size < 2) {
        FDB_INFO("Error: db MUST has more than or equal 2 sectors, current has %" PRIu32 " sector(s)\n", db->max_size / db->sec_size);
        return FDB_INIT_FAILED;
    }

    return FDB_NO_ERR;
}

/* the handles a file mode database opened while it was loading must not outlive
 * an init that failed half way: the file stays locked against unlink() and the
 * next run starts on stale data */
static void _fdb_close_files(fdb_db_t db)
{
#ifdef FDB_USING_FILE_MODE
    int i;

    if (!db->file_mode) {
        return;
    }
    for (i = 0; i < FDB_FILE_CACHE_TABLE_SIZE; i++) {
#ifdef FDB_USING_FILE_POSIX_MODE
        if (db->cur_file[i] > 0) {
            close(db->cur_file[i]);
        }
        db->cur_file[i] = -1;
#else
        if (db->cur_file[i] != NULL) {
            fclose(db->cur_file[i]);
        }
        db->cur_file[i] = 0;
#endif /* FDB_USING_FILE_POSIX_MODE */
        db->cur_file_sec[i] = FDB_FAILED_ADDR;
    }
#else
    (void)db;
#endif /* FDB_USING_FILE_MODE */
}

void _fdb_init_finish(fdb_db_t db, fdb_err_t result)
{
    static bool log_is_show = false;
    if (result == FDB_NO_ERR) {
        db->init_ok = true;
        if (!log_is_show) {
            FDB_INFO("FlashDB V%s is initialize success.\n", FDB_SW_VERSION);
            FDB_INFO("You can get the latest version on https://github.com/armink/FlashDB .\n");
            log_is_show = true;
        }
    } else {
        _fdb_close_files(db);
        if (!db->not_formatable) {
            FDB_INFO("Error: %s (%s@%s) is initialize fail (%d).\n", db->type == FDB_DB_TYPE_KV ? "KVDB" : "TSDB",
                    db->name, _fdb_db_path(db), (int)result);
        }
    }
}

void _fdb_deinit(fdb_db_t db)
{
    FDB_ASSERT(db);

    /* the read cache never outlives the database it belongs to */
#if FDB_USING_READ_CACHE
    _fdb_read_cache_release(db);
#endif

    if (db->init_ok) {
#ifdef FDB_USING_FILE_MODE
        for (int i = 0; i < FDB_FILE_CACHE_TABLE_SIZE; i++) {
#ifdef FDB_USING_FILE_POSIX_MODE
            if (db->cur_file[i] > 0) {
                close(db->cur_file[i]);
            }
#else
            if (db->cur_file[i] != 0) {
                fclose(db->cur_file[i]);
            }
#endif /* FDB_USING_FILE_POSIX_MODE */
        }
#endif /* FDB_USING_FILE_MODE */
    }

    db->init_ok = false;
}

const char *_fdb_db_path(fdb_db_t db)
{
    if (db->file_mode) {
#ifdef FDB_USING_FILE_MODE
        return db->storage.dir;
#else
        return NULL;
#endif
    }
    else {
#ifdef FDB_USING_FAL_MODE
        return db->storage.part->name;
#else
        return NULL;
#endif
    }
}
