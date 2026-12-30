/*
 * Copyright (c) 2020, Armink, <armink.ztl@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief KVDB testcases.
 *
 * This testcases is be used in RT-Thread Utest framework.
 * If you want run it, please add it to RT-Thread project.
 */

#include "utest.h"
#include <flashdb.h>
#include <fdb_low_lvl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <fcntl.h>
#include <inttypes.h>

#include "fdb_test_kit.h"

#define RT_USING_UTEST

#if RT_VER_NUM <= 0x40003
#include <dfs_posix.h>
#else
#include <dfs_file.h>
#include <unistd.h>
#endif

#define TEST_TS_PART_NAME             "fdb_kvdb1"
#define TEST_KVDB_NAME                "test_kv"
#define TEST_KV_BLOB_NAME             "kv_blob_test"
#define TEST_KV_NAME                  "kv_test"

/* ------------------------------------------------------------------
 * Dynamically compute TEST_KV_VALUE_LEN so that exactly 3 KVs fit
 * per TEST_KVDB_SECTOR_SIZE-byte sector for ANY FDB_WRITE_GRAN value,
 * AND so that the test_fdb_gc2 GC path works correctly.
 *
 * Let:
 *   B       = _TKV_BASE  = KV_HDR_SZ + aligned_name
 *   V       = TEST_KV_VALUE_LEN  (aligned to W)
 *   kv_size = B + V
 *   kv5_size= B + 2V  (kv5 value = 2×V)
 *   kv4_size= B + 3V  (kv4 value = 3×V)
 *   th      = _TKV_THRESHOLD = KV_HDR_SZ + FDB_KV_NAME_MAX
 *   usable  = TEST_KVDB_SECTOR_SIZE - _TKV_SEC_HDR_SZ
 *
 * Three constraints, from LEAST to MOST strict:
 *
 *  [A] 4th KV does NOT fit (exactly 3 per sector):
 *      V >= ceil((usable - 5B - 64) / 4)
 *
 *  [B] kv4 (3×V) occupies a full sector (no normal KV fits after it):
 *      usable - (B+3V) <= (B+V) + th
 *      V >= ceil((usable - 3B - 64) / 4)
 *
 *  [C] GC does NOT stop early when kv1+kv2 are moved into the initially
 *      empty sector (sector3).  do_gc() stops when remain > free_size,
 *      where free_size = kv5_size = B+2V.  We need:
 *        usable - 2*(B+V)  <=  B + 2V
 *        3984 - 3B  <=  4V
 *      V >= ceil((usable - 3B) / 4)   ← STRICTEST BOUND (no -64 term)
 *
 * All three constraints reduce to the same form; [C] dominates.
 * The minimum V satisfying [C] (ceiling integer division: (N+3)/4):
 *
 *   V_min = FDB_WG_ALIGN( (usable - 3B + 3) / 4 )
 * ------------------------------------------------------------------*/

/* write-gran alignment unit in bytes */
#define _TKV_W                    ((FDB_WRITE_GRAN + 7) / 8)

/* Header sizes come from the mirrors in fdb_test_kit.h: summing the fields
 * ignores the compiler padding, and every address below is then off by it */
#define _TKV_SEC_HDR_SZ           TKIT_SEC_HDR_SIZE
#define _TKV_KV_HDR_SZ            TKIT_KV_HDR_SIZE

/* FDB_SEC_REMAIN_THRESHOLD equivalent: KV_HDR_DATA_SIZE + FDB_KV_NAME_MAX */
#define _TKV_THRESHOLD            (_TKV_KV_HDR_SZ + FDB_KV_NAME_MAX)

/* name length of "kv0".."kv5", aligned */
#define _TKV_NAME_ALIGNED         FDB_WG_ALIGN(3)

/* usable data space per sector */
#define _TKV_USABLE               (TEST_KVDB_SECTOR_SIZE - _TKV_SEC_HDR_SZ)

/* per-KV base overhead: header + aligned name */
#define _TKV_BASE                 (_TKV_KV_HDR_SZ + _TKV_NAME_ALIGNED)

/* Minimum V satisfying constraint [C] (the strictest).
 * Uses ceiling integer division: (N + 3) / 4. */
#define _TKV_MAX_VAL_ALIGNED      FDB_WG_ALIGN((_TKV_USABLE - 3 * _TKV_BASE + 3) / 4)

/* TEST_KV_VALUE_LEN: use aligned size directly (already a multiple of W) */
#define TEST_KV_VALUE_LEN         _TKV_MAX_VAL_ALIGNED

#define TEST_KV_MAX_NUM                8
#define TEST_KVDB_SECTOR_SIZE          4096
#define TEST_KVDB_SECTOR_NUM           4

#define FDB_ARRAY_SIZE(array)          (sizeof(array) / sizeof(array[0]))

#if defined(RT_USING_UTEST) && defined(FDB_USING_KVDB)

struct test_kv{
    char name[32];
    char *value;
    size_t value_len;
    uint32_t addr;
    uint32_t saved_data_size;
    bool is_changed;
};

static struct fdb_kvdb test_kvdb;

static struct tkit_storage test_kvdb_storage;

static void test_fdb_kvdb_deinit(void);

static void test_fdb_kvdb_init_by_sector_num(size_t sector_num)
{
    uint32_t db_size = TEST_KVDB_SECTOR_SIZE * sector_num;

    uassert_true(tkit_storage_resize(&test_kvdb_storage, db_size));
    tkit_storage_apply(&test_kvdb_storage, (fdb_db_t)&test_kvdb);

    uassert_true(fdb_kvdb_init(&test_kvdb, TEST_KVDB_NAME, TEST_TS_PART_NAME, NULL, NULL) == FDB_NO_ERR);
}

static void test_fdb_kvdb_init(void)
{
    test_fdb_kvdb_init_by_sector_num(TEST_KVDB_SECTOR_NUM);
}

static void test_fdb_kvdb_init_by_8_sectors(void)
{
    test_fdb_kvdb_init_by_sector_num(8);
}

static void test_fdb_kvdb_init_check(void)
{
    /* check the oldest address */
    uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
}

static void test_fdb_kvdb_deinit(void)
{
    uassert_true(fdb_kvdb_deinit(&test_kvdb) == FDB_NO_ERR);
}

static void test_fdb_create_kv_blob(void)
{
    fdb_err_t result = FDB_NO_ERR;
    rt_tick_t tick = rt_tick_get(), read_tick;
    size_t read_len;
    struct fdb_kv kv_obj;
    struct fdb_blob blob;
    uint8_t value_buf[sizeof(tick)];

    result = fdb_kv_set_blob(&test_kvdb, TEST_KV_BLOB_NAME, fdb_blob_make(&blob, &tick, sizeof(tick)));
    uassert_true(result == FDB_NO_ERR);

    read_len = fdb_kv_get_blob(&test_kvdb, TEST_KV_BLOB_NAME, fdb_blob_make(&blob, &read_tick, sizeof(read_tick)));
    uassert_int_equal(blob.saved.len, sizeof(read_tick));
    uassert_int_equal(blob.saved.len, read_len);
    uassert_int_equal(tick, read_tick);

    uassert_true(fdb_kv_get_obj(&test_kvdb, TEST_KV_BLOB_NAME, &kv_obj) != NULL);

    fdb_blob_make(&blob, value_buf, sizeof(value_buf));
    read_len = fdb_blob_read((fdb_db_t)&test_kvdb, fdb_kv_to_blob(&kv_obj, &blob));
    uassert_int_equal(read_len, sizeof(value_buf));
    uassert_buf_equal(&tick, value_buf, sizeof(value_buf));
}

static void test_fdb_change_kv_blob(void)
{
    fdb_err_t result = FDB_NO_ERR;
    rt_tick_t tick = 0, read_tick;
    size_t read_len;
    struct fdb_blob blob_obj, *blob = &blob_obj;

    read_len = fdb_kv_get_blob(&test_kvdb, TEST_KV_BLOB_NAME, fdb_blob_make(&blob_obj, &read_tick, sizeof(read_tick)));
    uassert_int_equal(blob->saved.len, sizeof(read_tick));
    uassert_int_equal(blob->saved.len, read_len);
    rt_thread_mdelay(1);
    tick = rt_tick_get();
    uassert_int_not_equal(tick, read_tick);

    result = fdb_kv_set_blob(&test_kvdb, TEST_KV_BLOB_NAME, fdb_blob_make(&blob_obj, &tick, sizeof(tick)));
    uassert_true(result == FDB_NO_ERR);

    read_len = fdb_kv_get_blob(&test_kvdb, TEST_KV_BLOB_NAME, fdb_blob_make(&blob_obj, &read_tick, sizeof(read_tick)));
    uassert_int_equal(blob->saved.len, sizeof(read_tick));
    uassert_int_equal(blob->saved.len, read_len);
    uassert_int_equal(tick, read_tick);
}

static void test_fdb_del_kv_blob(void)
{
    fdb_err_t result = FDB_NO_ERR;
    rt_tick_t tick = 0, read_tick;
    size_t read_len;
    struct fdb_blob blob;

    read_len = fdb_kv_get_blob(&test_kvdb, TEST_KV_BLOB_NAME, fdb_blob_make(&blob, &read_tick, sizeof(read_tick)));
    uassert_int_equal(blob.saved.len, sizeof(read_tick));
    uassert_int_equal(blob.saved.len, read_len);
    rt_thread_mdelay(1);
    tick = rt_tick_get();
    uassert_int_not_equal(tick, read_tick);

    result = fdb_kv_set_blob(&test_kvdb, TEST_KV_BLOB_NAME, fdb_blob_make(&blob, NULL, 0));
    uassert_true(result == FDB_NO_ERR);

    read_len = fdb_kv_get_blob(&test_kvdb, TEST_KV_BLOB_NAME, fdb_blob_make(&blob, &read_tick, sizeof(read_tick)));
    uassert_int_equal(blob.saved.len, 0);
    uassert_int_equal(read_len, 0);
}

static void test_fdb_create_kv(void)
{
    fdb_err_t result = FDB_NO_ERR;
    rt_tick_t tick = rt_tick_get(), read_tick;
    char value_buf[14], *read_value;

    snprintf(value_buf, sizeof(value_buf), "%" PRIu32, tick);
    result = fdb_kv_set(&test_kvdb, TEST_KV_NAME, value_buf);
    uassert_true(result == FDB_NO_ERR);

    read_value = fdb_kv_get(&test_kvdb, TEST_KV_NAME);
    uassert_not_null(read_value);
    read_tick = atoi(read_value);
    uassert_int_equal(tick, read_tick);
}

static void test_fdb_change_kv(void)
{
    fdb_err_t result = FDB_NO_ERR;
    rt_tick_t tick = 0, read_tick;
    char value_buf[14], *read_value;

    read_value = fdb_kv_get(&test_kvdb, TEST_KV_NAME);
    uassert_not_null(read_value);
    read_tick = atoi(read_value);
    rt_thread_mdelay(1);
    tick = rt_tick_get();
    uassert_int_not_equal(tick, read_tick);

    snprintf(value_buf, sizeof(value_buf), "%" PRIu32, tick);
    result = fdb_kv_set(&test_kvdb, TEST_KV_NAME, value_buf);
    uassert_true(result == FDB_NO_ERR);

    read_value = fdb_kv_get(&test_kvdb, TEST_KV_NAME);
    uassert_not_null(read_value);
    read_tick = atoi(read_value);
    uassert_int_equal(tick, read_tick);
}

/* check the oldest address is already right when kvdb reinit */
static void fdb_reboot(void)
{
    test_fdb_kvdb_deinit();
    test_fdb_kvdb_init();
}

static void test_fdb_del_kv(void)
{
    fdb_err_t result = FDB_NO_ERR;
    rt_tick_t tick = 0, read_tick;
    char *read_value;

    read_value = fdb_kv_get(&test_kvdb, TEST_KV_NAME);
    uassert_not_null(read_value);
    read_tick = atoi(read_value);
    rt_thread_mdelay(1);
    tick = rt_tick_get();
    uassert_int_not_equal(tick, read_tick);

    result = fdb_kv_del(&test_kvdb, TEST_KV_NAME);
    uassert_true(result == FDB_NO_ERR);

    read_value = fdb_kv_get(&test_kvdb, TEST_KV_NAME);
    uassert_null(read_value);

    {
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
        fdb_reboot();
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
    }
}

static int iter_all_kv(fdb_kvdb_t db, struct test_kv *kv_tbl, size_t len)
{
    struct fdb_kv_iterator iterator;
    fdb_kv_t cur_kv;
    size_t data_size = 0;
    int index = 0;
    struct fdb_blob fdb_blob;

    fdb_kv_iterator_init(db, &iterator);
    while (fdb_kv_iterate(db, &iterator) == RT_TRUE && index < len)
    {
        /* get data len */
        cur_kv = &(iterator.curr_kv);
        data_size = (size_t)cur_kv->value_len;

        size_t name_len = cur_kv->name_len;

        if (name_len >= sizeof(kv_tbl[index].name))
        {
            name_len = sizeof(kv_tbl[index].name) - 1;
        }
        memcpy(kv_tbl[index].name, cur_kv->name, name_len);
        kv_tbl[index].name[name_len] = '\0';
        kv_tbl[index].saved_data_size = data_size;
        kv_tbl[index].addr = cur_kv->addr.start;
        kv_tbl[index].value = (char *)rt_malloc(data_size);
        if (kv_tbl[index].value == NULL)
            RT_ASSERT(0 && "no memory for value");
        /* read data */
        fdb_blob_read((fdb_db_t)db, fdb_kv_to_blob(cur_kv, fdb_blob_make(&fdb_blob, kv_tbl[index].value, data_size)));
        index++;
    }

    return index;
}

static void test_save_fdb_by_kvs(const struct test_kv *kv_tbl, size_t len)
{
    struct fdb_blob blob_obj, *blob = &blob_obj;

    for (size_t i = 0; i < len; i++)
    {
        if (kv_tbl[i].is_changed)
        {
            int result = fdb_kv_set_blob(&test_kvdb, kv_tbl[i].name, fdb_blob_make(blob, kv_tbl[i].value, kv_tbl[i].value_len));
            uassert_true(result == FDB_NO_ERR);
        }
    }
}

static void test_check_fdb_by_kvs(const struct test_kv *kv_tbl, size_t len)
{
    static struct test_kv saved_kv_tbl[TEST_KV_MAX_NUM] = { 0 };

    RT_ASSERT(len <= FDB_ARRAY_SIZE(saved_kv_tbl));

    iter_all_kv(&test_kvdb, saved_kv_tbl, FDB_ARRAY_SIZE(saved_kv_tbl));

    for (size_t i = 0, j = 0; i < len; i++)
    {
        for (j = 0; j < FDB_ARRAY_SIZE(saved_kv_tbl); j++)
        {
            if (rt_strcmp(saved_kv_tbl[j].name, kv_tbl[i].name) == 0)
                break;
        }
        if (j < FDB_ARRAY_SIZE(saved_kv_tbl))
        {
            uassert_str_equal(saved_kv_tbl[j].name, kv_tbl[i].name);
            uassert_str_equal(saved_kv_tbl[j].value, kv_tbl[i].value);
            uassert_true(RT_ALIGN_DOWN(saved_kv_tbl[j].addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * kv_tbl[i].addr);
        }
        else
        {
            /* kv not found */
            uassert_true(0);
        }
    }
}

static void test_fdb_by_kvs(const struct test_kv *kv_tbl, size_t len)
{
    test_save_fdb_by_kvs(kv_tbl, len);
    test_check_fdb_by_kvs(kv_tbl, len);
}

static void test_fdb_gc(void)
{
    fdb_kv_set_default(&test_kvdb);

    {
        /*
         * prepare1: add 4 KVs
         *
         * +---------------------------------------------------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    using     |    using    |    empty     |    empty    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |    kv0       |    kv3      |              |             |
         * |    new       |    new      |              |             |
         * +----------------------------+              |             |
         * |              |             |              |             |
         * |    kv1       |             |              |             |
         * |    new       |             |              |             |
         * +--------------+             |              |             |
         * |              |             |              |             |
         * |    kv2       |             |              |             |
         * |    new       |             |              |             |
         * +--------------+             |              |             |
         * |              |             |              |             |
         * +---------------------------------------------------------+
         */
        static const struct test_kv kv_tbl[] = {
            {"kv0", "0", TEST_KV_VALUE_LEN, 0, 0, 1},
            {"kv1", "1", TEST_KV_VALUE_LEN, 0, 0, 1},
            {"kv2", "2", TEST_KV_VALUE_LEN, 0, 0, 1},
            {"kv3", "3", TEST_KV_VALUE_LEN, 1, 0, 1},
        };

        test_fdb_by_kvs(kv_tbl, FDB_ARRAY_SIZE(kv_tbl));
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
        fdb_reboot();
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
    }

    {
        /*
         * prepare2: change kv0 and kv3
         *
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    using     |    using    |    empty     |    empty    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |    kv0       |     kv3     |              |             |
         * |    delete    |     delete  |              |             |
         * +----------------------------+              |             |
         * |              |             |              |             |
         * |    kv1       |     kv0     |              |             |
         * |    new       |     new     |              |             |
         * +----------------------------+              |             |
         * |              |             |              |             |
         * |    kv2       |     kv3     |              |             |
         * |    new       |     new     |              |             |
         * +----------------------------+              |             |
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         */
        static const struct test_kv kv_tbl[] = {
            {"kv1", "1", TEST_KV_VALUE_LEN, 0, 0, 0},
            {"kv2", "2", TEST_KV_VALUE_LEN, 0, 0, 0},
            {"kv0", "00", TEST_KV_VALUE_LEN, 1, 0, 1},
            {"kv3", "33", TEST_KV_VALUE_LEN, 1, 0, 1},
        };

        test_fdb_by_kvs(kv_tbl, FDB_ARRAY_SIZE(kv_tbl));
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
        fdb_reboot();
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
    }

    {
        /*
         * change kv0, kv1, kv2 and kv3, trigger GC
         *
         * step1: change kv0, kv1 and kv2
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    using     |    using    |     using    |    empty    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |    kv0       |     kv3     |     kv0      |             |
         * |    delete    |     delete  |     new      |             |
         * +-------------------------------------------+             |
         * |              |             |              |             |
         * |    kv1       |     kv0     |     kv1      |             |
         * |    delete    |     delete  |     new      |             |
         * +-------------------------------------------+             |
         * |              |             |              |             |
         * |    kv2       |     kv3     |     kv2      |             |
         * |    delete    |     new     |     new      |             |
         * +-------------------------------------------+             |
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         *
         * step2.1: change kv3, start GC, only GC 1 sector on FlashDB V1.2
         *
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    empty     |    using    |     using    |    empty    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |              |     kv3     |     kv0      |             |
         * |              |     delete  |     new      |             |
         * |              +----------------------------+             |
         * |              |             |              |             |
         * |              |     kv0     |     kv1      |             |
         * |              |     delete  |     new      |             |
         * |              +----------------------------+             |
         * |              |             |              |             |
         * |              |     kv3     |     kv2      |             |
         * |              |     new     |     new      |             |
         * |              +----------------------------+             |
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         *
         * step2.2: change kv3
         *
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    empty     |    using    |     using    |    using    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |              |     kv3     |     kv0      |     kv3     |
         * |              |     delete  |     new      |     new     |
         * |              +------------------------------------------+
         * |              |             |              |             |
         * |              |     kv0     |     kv1      |             |
         * |              |     delete  |     new      |             |
         * |              +----------------------------+             |
         * |              |             |              |             |
         * |              |     kv3     |     kv2      |             |
         * |              |     delete  |     new      |             |
         * |              +----------------------------+             |
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         *
         */
        static const struct test_kv kv_tbl[] = {
            {"kv0", "000", TEST_KV_VALUE_LEN, 2, 0, 1},
            {"kv1", "111", TEST_KV_VALUE_LEN, 2, 0, 1},
            {"kv2", "222", TEST_KV_VALUE_LEN, 2, 0, 1},
            {"kv3", "333", TEST_KV_VALUE_LEN, 3, 0, 1},
        };

        test_fdb_by_kvs(kv_tbl, FDB_ARRAY_SIZE(kv_tbl));
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 1);
        fdb_reboot();
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 1);
    }

    {
        /*
         * change kv0, kv1, kv2 and kv3, trigger GC
         *
         * change kv0 and kv1
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    empty     |    using    |     using    |    using    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |              |     kv3     |     kv0      |     kv3     |
         * |              |     delete  |     delete   |     new     |
         * |              +------------------------------------------+
         * |              |             |              |             |
         * |              |     kv0     |     kv1      |     kv0     |
         * |              |     delete  |     delete   |     new     |
         * |              +------------------------------------------+
         * |              |             |              |             |
         * |              |     kv3     |     kv2      |     kv1     |
         * |              |     delete  |     new      |     new     |
         * |              +------------------------------------------+
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         *
         * step2.1: change kv2, start GC, only GC 1 sector on FlashDB V1.2
         *
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    empty     |    empty    |     using    |    using    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |              |             |     kv0      |     kv3     |
         * |              |             |     delete   |     new     |
         * |              |             +----------------------------+
         * |              |             |              |             |
         * |              |             |     kv1      |     kv0     |
         * |              |             |     delete   |     new     |
         * |              |             +----------------------------+
         * |              |             |              |             |
         * |              |             |     kv2      |     kv1     |
         * |              |             |     new      |     new     |
         * |              |             +----------------------------+
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         *
         * step2.2: change kv2
         *
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    uings     |    empty    |     using    |    using    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |     kv2      |             |     kv0      |     kv3     |
         * |     new      |             |     delete   |     new     |
         * +--------------+             +----------------------------+
         * |              |             |              |             |
         * |              |             |     kv1      |     kv0     |
         * |              |             |     delete   |     new     |
         * |              |             +----------------------------+
         * |              |             |              |             |
         * |              |             |     kv2      |     kv1     |
         * |              |             |     delete   |     new     |
         * |              |             +----------------------------+
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         *
         * step3: change kv3
         *
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    using     |    empty    |     using    |    using    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |     kv2      |             |     kv0      |     kv3     |
         * |     new      |             |     delete   |     delete  |
         * +--------------+             +----------------------------+
         * |              |             |              |             |
         * |     kv3      |             |     kv1      |     kv0     |
         * |     new      |             |     delete   |     new     |
         * +--------------+             +----------------------------+
         * |              |             |              |             |
         * |              |             |     kv2      |     kv1     |
         * |              |             |     delete   |     new     |
         * |              |             +----------------------------+
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         */
        static const struct test_kv kv_tbl[] = {
            {"kv0", "0000", TEST_KV_VALUE_LEN, 3, 0, 1},
            {"kv1", "1111", TEST_KV_VALUE_LEN, 3, 0, 1},
            {"kv2", "2222", TEST_KV_VALUE_LEN, 0, 0, 1},
            {"kv3", "3333", TEST_KV_VALUE_LEN, 0, 0, 1},
        };

        test_fdb_by_kvs(kv_tbl, FDB_ARRAY_SIZE(kv_tbl));
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 2);
        fdb_reboot();
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 2);

    }
}

static void test_fdb_gc2(void)
{
    fdb_kv_set_default(&test_kvdb);

    {
        /*
         * prepare1: add 4 KVs
         *
         * +---------------------------------------------------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    using     |    using    |    empty     |    empty    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |    kv0       |    kv3      |              |             |
         * |    new       |    new      |              |             |
         * +----------------------------+              |             |
         * |              |             |              |             |
         * |    kv1       |             |              |             |
         * |    new       |             |              |             |
         * +--------------+             |              |             |
         * |              |             |              |             |
         * |    kv2       |             |              |             |
         * |    new       |             |              |             |
         * +--------------+             |              |             |
         * |              |             |              |             |
         * +---------------------------------------------------------+
         */
        static const struct test_kv kv_tbl[] = {
            {"kv0", "0", TEST_KV_VALUE_LEN, 0, 0, 1},
            {"kv1", "1", TEST_KV_VALUE_LEN, 0, 0, 1},
            {"kv2", "2", TEST_KV_VALUE_LEN, 0, 0, 1},
            {"kv3", "3", TEST_KV_VALUE_LEN, 1, 0, 1},
        };

        test_fdb_by_kvs(kv_tbl, FDB_ARRAY_SIZE(kv_tbl));
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
        fdb_reboot();
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
    }

    {
        /*
         * prepare2: change kv0 and kv3
         *
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    using     |    using    |    empty     |    empty    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |    kv0       |     kv3     |              |             |
         * |    delete    |     delete  |              |             |
         * +----------------------------+              |             |
         * |              |             |              |             |
         * |    kv1       |     kv0     |              |             |
         * |    new       |     new     |              |             |
         * +----------------------------+              |             |
         * |              |             |              |             |
         * |    kv2       |     kv3     |              |             |
         * |    new       |     new     |              |             |
         * +----------------------------+              |             |
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         */
        static const struct test_kv kv_tbl[] = {
            {"kv1", "1", TEST_KV_VALUE_LEN, 0, 0, 0},
            {"kv2", "2", TEST_KV_VALUE_LEN, 0, 0, 0},
            {"kv0", "00", TEST_KV_VALUE_LEN, 1, 0, 1},
            {"kv3", "33", TEST_KV_VALUE_LEN, 1, 0, 1},
        };

        test_fdb_by_kvs(kv_tbl, FDB_ARRAY_SIZE(kv_tbl));
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
        fdb_reboot();
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
    }

    {
        /*
         * prepare3: add big kv4
         *
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    using     |    using    |    using     |    empty    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |    kv0       |     kv3     |              |             |
         * |    delete    |     delete  |              |             |
         * +----------------------------+     kv4      |             |
         * |              |             |     new      |             |
         * |    kv1       |     kv0     |              |             |
         * |    new       |     new     |              |             |
         * +----------------------------+              |             |
         * |              |             |              |             |
         * |    kv2       |     kv3     |--------------|             |
         * |    new       |     new     |              |             |
         * +----------------------------+              |             |
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         */
        static const struct test_kv kv_tbl[] = {
            {"kv1", "1", TEST_KV_VALUE_LEN, 0, 0, 0},
            {"kv2", "2", TEST_KV_VALUE_LEN, 0, 0, 0},
            {"kv0", "00", TEST_KV_VALUE_LEN, 1, 0, 0},
            {"kv3", "33", TEST_KV_VALUE_LEN, 1, 0, 0},
            {"kv4", "4", TEST_KV_VALUE_LEN * 3, 2, 0, 1},
        };

        test_fdb_by_kvs(kv_tbl, FDB_ARRAY_SIZE(kv_tbl));
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
        fdb_reboot();
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 0);
    }

    {
        /*
         * add kv5, trigger GC

         * step1: move kv1 and kv2
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    empty     |    using    |    using     |    using    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |              |     kv3     |              |    kv1      |
         * |              |     delete  |              |    new      |
         * |              +-------------+     kv4      |-------------|
         * |              |             |     new      |             |
         * |              |     kv0     |              |    kv2      |
         * |              |     new     |              |    new      |
         * |              +-------------+              |-------------|
         * |              |             |              |             |
         * |              |     kv3     |--------------|             |
         * |              |     new     |              |             |
         * |              +-------------+              |             |
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         * 
         * step2: move kv0 and kv3
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    using     |    empty    |    using     |    using    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |     kv3      |             |              |    kv1      |
         * |     new      |             |              |    new      |
         * +--------------+             |     kv4      |-------------|
         * |              |             |     new      |             |
         * |              |             |              |    kv2      |
         * |              |             |              |    new      |
         * |              |             |              |-------------|
         * |              |             |              |             |
         * |              |             |--------------|    kv0      |
         * |              |             |              |    new      |
         * |              |             |              |-------------|
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         * 
         * step3: add kv5
         * +--------------+-------------+--------------+-------------+
         * |   sector0    |   sector1   |   sector2    |   sector3   |
         * |    using     |    empty    |    using     |    using    |
         * +---------------------------------------------------------+
         * |              |             |              |             |
         * |     kv3      |             |              |    kv1      |
         * |     new      |             |              |    new      |
         * +--------------+             |              |-------------|
         * |              |             |      kv4     |             |
         * |              |             |      new     |    kv2      |
         * |     kv5      |             |              |    new      |
         * |     new      |             |              |-------------|
         * |              |             |              |             |
         * |              |             |--------------|    kv0      |
         * |--------------|             |              |    new      |
         * |              |             |              |-------------|
         * |              |             |              |             |
         * +--------------+-------------+--------------+-------------+
         * 
         */
        static const struct test_kv kv_tbl[] = {
            {"kv3", "33", TEST_KV_VALUE_LEN, 0, 0, 0},
            {"kv5", "5", TEST_KV_VALUE_LEN * 2, 0, 0, 1},
            {"kv4", "4", TEST_KV_VALUE_LEN * 3, 2, 0, 0},
            {"kv1", "1", TEST_KV_VALUE_LEN, 3, 0, 0},
            {"kv2", "2", TEST_KV_VALUE_LEN, 3, 0, 0},
            {"kv0", "00", TEST_KV_VALUE_LEN, 3, 0, 0},
        };

        test_fdb_by_kvs(kv_tbl, FDB_ARRAY_SIZE(kv_tbl));
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 2);
        fdb_reboot();
        uassert_true(RT_ALIGN_DOWN(test_kvdb.parent.oldest_addr, TEST_KVDB_SECTOR_SIZE) == TEST_KVDB_SECTOR_SIZE * 2);
    }
}

static void test_fdb_scale_up(void)
{
    fdb_kv_set_default(&test_kvdb);

    static const struct test_kv old_kv_tbl[] = {
        {"kv0", "0", TEST_KV_VALUE_LEN, 0, 0, 1},
        {"kv1", "1", TEST_KV_VALUE_LEN, 0, 0, 1},
        {"kv2", "2", TEST_KV_VALUE_LEN, 0, 0, 1},
        {"kv3", "3", TEST_KV_VALUE_LEN, 1, 0, 1},
    };
    /* save some data */
    test_save_fdb_by_kvs(old_kv_tbl, FDB_ARRAY_SIZE(old_kv_tbl));

     /* reboot, scale up from 4 sectors to 8 sectors */
    test_fdb_kvdb_deinit();
    test_fdb_kvdb_init_by_8_sectors();

    /* check old data */
    test_check_fdb_by_kvs(old_kv_tbl, FDB_ARRAY_SIZE(old_kv_tbl));

    /* save some new data */
    static const struct test_kv new_kv_tbl[] = {
        {"kv4", "4", TEST_KV_VALUE_LEN, 4, 0, 1},
        {"kv5", "5", TEST_KV_VALUE_LEN, 4, 0, 1},
        {"kv6", "6", TEST_KV_VALUE_LEN, 4, 0, 1},
        {"kv7", "7", TEST_KV_VALUE_LEN, 5, 0, 1},
    };
    /* kv4: sector1, kv5: sector1, kv6: sector2, kv7: sector2 */
    test_save_fdb_by_kvs(new_kv_tbl, FDB_ARRAY_SIZE(new_kv_tbl));
    /* kv4: sector2, kv5: sector3, kv6: sector3, kv7: sector3 */
    test_save_fdb_by_kvs(new_kv_tbl, FDB_ARRAY_SIZE(new_kv_tbl));
    /* kv4: sector4, kv5: sector4, kv6: sector4, kv7: sector5 */
    test_save_fdb_by_kvs(new_kv_tbl, FDB_ARRAY_SIZE(new_kv_tbl));
    /* check new data */
    test_check_fdb_by_kvs(new_kv_tbl, FDB_ARRAY_SIZE(new_kv_tbl));
    /* check old data */
    test_check_fdb_by_kvs(old_kv_tbl, FDB_ARRAY_SIZE(old_kv_tbl));
}

static void test_fdb_kvdb_set_default(void)
{
    uassert_true(fdb_kv_set_default(&test_kvdb) == FDB_NO_ERR);
}

#if FDB_USING_READ_CACHE
/*
 * The read cache is borrowed, not owned: it is allocated while the database is
 * loaded and given back when that loading phase ends, so a running database never
 * keeps a sector sized buffer in RAM. This case pins down that contract, and that
 * a run which goes through the cache reads back what was written.
 */
static void test_fdb_read_cache(void)
{
    struct fdb_kv_iterator itr;
    char key[16], value[16], *read_value;
    fdb_err_t result = FDB_NO_ERR;
    uint32_t i, loaded = 0;

    /* no phase is open here, so no window may be held */
    uassert_null(test_kvdb.parent.read_cache);

    for (i = 0; i < TEST_KV_MAX_NUM; i++) {
        snprintf(key, sizeof(key), "rc_%u", i);
        snprintf(value, sizeof(value), "%u", i);
        result = fdb_kv_set(&test_kvdb, key, value);
        uassert_true(result == FDB_NO_ERR);
        /* a single key write at run time must not allocate the window */
        uassert_null(test_kvdb.parent.read_cache);
    }

    /* a full iteration loads the database, so it may borrow the window ... */
    fdb_kv_iterator_init(&test_kvdb, &itr);
    while (fdb_kv_iterate(&test_kvdb, &itr)) {
        loaded++;
    }
    uassert_int_equal(loaded, TEST_KV_MAX_NUM);
    /* ... and it is given back as soon as the iteration ends */
    uassert_null(test_kvdb.parent.read_cache);

    /* what the cached run reads back must be what was written */
    for (i = 0; i < TEST_KV_MAX_NUM; i++) {
        snprintf(key, sizeof(key), "rc_%u", i);
        snprintf(value, sizeof(value), "%u", i);
        read_value = fdb_kv_get(&test_kvdb, key);
        uassert_not_null(read_value);
        uassert_str_equal(read_value, value);
    }

    /* leave the database as the following cases expect it */
    for (i = 0; i < TEST_KV_MAX_NUM; i++) {
        snprintf(key, sizeof(key), "rc_%u", i);
        uassert_true(fdb_kv_del(&test_kvdb, key) == FDB_NO_ERR);
    }
}
#endif /* FDB_USING_READ_CACHE */


#ifdef FDB_KV_USING_CACHE
static size_t issue_59_cache_index(fdb_kvdb_t db, uint32_t addr)
{
    size_t i;

    for (i = 0; i < FDB_KV_CACHE_TABLE_SIZE; i++) {
        if (db->kv_cache_table[i].addr == addr) {
            return i;
        }
    }
    return FDB_KV_CACHE_TABLE_SIZE;
}

/*
 * Mirror of the private struct kv_hdr_data in src/fdb_kvdb.c. A case damages a
 * stored header, so these offsets must follow that definition (including the
 * compiler padding and the per-granularity padding array) just like the _TKV_*
 * macros above.
 */
struct issue_59_kv_hdr
{
    uint8_t status_table[FDB_STATUS_TABLE_SIZE(FDB_KV_STATUS_NUM)];
    uint32_t magic;
    uint32_t len;
    uint32_t crc32;
    uint8_t name_len;
    uint32_t value_len;
#if (FDB_WRITE_GRAN == 64)
    uint8_t padding[4];
#elif (FDB_WRITE_GRAN == 128)
    uint8_t padding[12];
#elif (FDB_WRITE_GRAN == 256)
    uint8_t padding[15];
#endif
};

/* Patch one header field of the persisted record and keep the other bytes. */
static void issue_59_patch_kv(fdb_kv_t kv, size_t field_offset, uint32_t value)
{
    uint32_t addr = kv->addr.start + (uint32_t)field_offset;

    uassert_int_equal(tkit_patch_bytes((fdb_db_t)&test_kvdb, addr, &value, sizeof(value)),
            FDB_NO_ERR);
}

/* Format the database and store one small blob, then return its cache index. */
static size_t issue_59_prepare(const char *key, const void *value, size_t value_len, fdb_kv_t kv)
{
    struct fdb_blob blob;
    size_t index;

    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
    uassert_int_equal(fdb_kv_set_blob(&test_kvdb, key,
            fdb_blob_make(&blob, value, value_len)), FDB_NO_ERR);
    uassert_not_null(fdb_kv_get_obj(&test_kvdb, key, kv));
    index = issue_59_cache_index(&test_kvdb, kv->addr.start);
    uassert_true(index < FDB_KV_CACHE_TABLE_SIZE);

    return index;
}

static void test_fdb_github_issue_59_max_key(void)
{
    char key[FDB_KV_NAME_MAX + 1];
    struct fdb_blob blob;
    struct fdb_kv kv;
    uint8_t value[_TKV_W + 1], read_value[sizeof(value)];
    size_t i;

    memset(key, 'm', FDB_KV_NAME_MAX);
    key[FDB_KV_NAME_MAX] = '\0';
    memset(value, 0x5A, sizeof(value));
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
    uassert_int_equal(fdb_kv_set_blob(&test_kvdb, key,
            fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);

    /* The cached lookup must accept a maximum-length key even though read_kv()
     * NUL-truncates kv->name for it. */
    for (i = 0; i < 2; i++) {
        memset(&kv, 0, sizeof(kv));
        uassert_not_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
        uassert_true(kv.crc_is_ok);
        uassert_int_equal(kv.status, FDB_KV_WRITE);
        uassert_int_equal(kv.name_len, FDB_KV_NAME_MAX);
        uassert_int_equal(kv.value_len, sizeof(value));
        memset(read_value, 0, sizeof(read_value));
        uassert_int_equal(fdb_kv_get_blob(&test_kvdb, key,
                fdb_blob_make(&blob, read_value, sizeof(read_value))), sizeof(value));
        uassert_buf_equal(read_value, value, sizeof(value));
    }
    uassert_int_equal(fdb_kv_del(&test_kvdb, key), FDB_NO_ERR);
}

static void test_fdb_github_issue_59_cached_name_read_error(void)
{
    const char *key = "issue59_name";
    struct fdb_kv kv;
    uint8_t value[_TKV_W + 1];
    size_t index;

    memset(value, 0x59, sizeof(value));
    index = issue_59_prepare(key, value, sizeof(value), &kv);

    /* The name behind the cached address cannot be read: the hint must be
     * dropped instead of returning the record. */
    uassert_true(tkit_fault_read_cut((fdb_db_t)&test_kvdb, kv.addr.start + 1));
    uassert_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
    uassert_int_equal(test_kvdb.kv_cache_table[index].addr, FDB_DATA_UNUSED);
    tkit_fault_clear();
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

static void test_fdb_github_issue_59_header_read_error(void)
{
    const char *key = "issue59_hdr";
    struct fdb_kv kv;
    uint8_t value[_TKV_W + 1];
    size_t index;

    memset(value, 0x59, sizeof(value));
    index = issue_59_prepare(key, value, sizeof(value), &kv);

    /* Drop the cache hint, otherwise its name read fails before the header. */
    test_kvdb.kv_cache_table[index].addr = FDB_DATA_UNUSED;
    uassert_true(tkit_fault_read_cut((fdb_db_t)&test_kvdb, kv.addr.start));
    uassert_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
    tkit_fault_clear();
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

static void test_fdb_github_issue_59_crc_data_read_error(void)
{
    const char *key = "issue59_crcrd";
    struct fdb_blob blob;
    struct fdb_kv kv;
    uint8_t value[FDB_KV_NAME_MAX + _TKV_W + 1], read_value[sizeof(value)];
    uint32_t name_addr;
    size_t index;

    memset(value, 0x59, sizeof(value));
    index = issue_59_prepare(key, value, sizeof(value), &kv);

    /* Keep the cached name readable and cut the value: the record read must
     * report the failed read instead of returning the damaged record. */
    name_addr = kv.addr.value - FDB_WG_ALIGN(kv.name_len);
    uassert_true(tkit_fault_read_cut((fdb_db_t)&test_kvdb, name_addr + FDB_KV_NAME_MAX + 1));
    uassert_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
    uassert_int_equal(test_kvdb.kv_cache_table[index].addr, FDB_DATA_UNUSED);
    uassert_int_equal(fdb_kv_get_blob(&test_kvdb, key,
            fdb_blob_make(&blob, read_value, sizeof(read_value))), 0);
    tkit_fault_clear();
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

static void test_fdb_github_issue_59_record_name_read_error(void)
{
    char key[41];
    struct fdb_kv kv;
    uint8_t value[_TKV_W + 1], name_crc_data[sizeof(uint32_t)], data[32];
    uint32_t value_len, crc = 0, data_len = FDB_WG_ALIGN(1);
    uint32_t name_addr, new_len;
    size_t index;

    memset(key, 'n', sizeof(key) - 1);
    key[sizeof(key) - 1] = '\0';
    memset(value, 0x5A, sizeof(value));
    index = issue_59_prepare(key, value, sizeof(value), &kv);
    if (FDB_WG_ALIGN(kv.name_len) <= data_len + 8) {
        uassert_true(false);
        return;
    }

    /* Forge a header whose CRC still matches but whose length ends before the
     * name, so the name read below starts past the truncated record. */
    name_addr = kv.addr.value - FDB_WG_ALIGN(kv.name_len);
    new_len = (uint32_t)FDB_WG_ALIGN(sizeof(struct issue_59_kv_hdr)) + data_len;
    uassert_int_equal(_fdb_flash_read((fdb_db_t)&test_kvdb,
            kv.addr.start + (uint32_t)offsetof(struct issue_59_kv_hdr, name_len),
            name_crc_data, sizeof(name_crc_data)), FDB_NO_ERR);
    uassert_int_equal(_fdb_flash_read((fdb_db_t)&test_kvdb,
            kv.addr.start + (uint32_t)offsetof(struct issue_59_kv_hdr, value_len),
            &value_len, sizeof(value_len)), FDB_NO_ERR);
    uassert_int_equal(_fdb_flash_read((fdb_db_t)&test_kvdb, name_addr, data, data_len), FDB_NO_ERR);
    crc = fdb_calc_crc32(crc, name_crc_data, sizeof(name_crc_data));
    crc = fdb_calc_crc32(crc, &value_len, sizeof(value_len));
    crc = fdb_calc_crc32(crc, data, data_len);
    issue_59_patch_kv(&kv, offsetof(struct issue_59_kv_hdr, len), new_len);
    issue_59_patch_kv(&kv, offsetof(struct issue_59_kv_hdr, crc32), crc);

    /* The crafted record is self-consistent: the scan finds it before the cut. */
    test_kvdb.kv_cache_table[index].addr = FDB_DATA_UNUSED;
    uassert_not_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
    index = issue_59_cache_index(&test_kvdb, kv.addr.start);
    if (index < FDB_KV_CACHE_TABLE_SIZE) {
        test_kvdb.kv_cache_table[index].addr = FDB_DATA_UNUSED;
    }

    /* Cut the name in half: the CRC read still succeeds, the name read fails. */
    uassert_true(tkit_fault_read_cut((fdb_db_t)&test_kvdb, name_addr + data_len + 8));
    uassert_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
    tkit_fault_clear();
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

static void test_fdb_github_issue_59_crc_name_read_error(void)
{
    char key[41];
    struct fdb_kv kv;
    uint8_t value[_TKV_W + 1];
    uint32_t data_len = FDB_WG_ALIGN(1), name_addr, new_len;
    size_t index;

    memset(key, 'c', sizeof(key) - 1);
    key[sizeof(key) - 1] = '\0';
    memset(value, 0x11, sizeof(value));
    index = issue_59_prepare(key, value, sizeof(value), &kv);
    if (FDB_WG_ALIGN(kv.name_len) <= data_len + 8) {
        uassert_true(false);
        return;
    }

    /* Keep the stored CRC (it covers the whole record), so the shortened length
     * makes the CRC check fail and then the name read of that branch fails too. */
    name_addr = kv.addr.value - FDB_WG_ALIGN(kv.name_len);
    new_len = (uint32_t)FDB_WG_ALIGN(sizeof(struct issue_59_kv_hdr)) + data_len;
    issue_59_patch_kv(&kv, offsetof(struct issue_59_kv_hdr, len), new_len);

    test_kvdb.kv_cache_table[index].addr = FDB_DATA_UNUSED;
    uassert_true(tkit_fault_read_cut((fdb_db_t)&test_kvdb, name_addr + data_len + 8));
    uassert_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
    tkit_fault_clear();
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

static void test_fdb_github_issue_59_iterator_read_error(void)
{
    struct fdb_kv first, second;
    struct fdb_kv_iterator itr;
    struct fdb_blob blob;
    uint8_t value[_TKV_W + 1], damaged[FDB_WG_ALIGN(1)];

    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
    memset(value, 0x11, sizeof(value));
    uassert_int_equal(fdb_kv_set_blob(&test_kvdb, "it59a",
            fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);
    uassert_not_null(fdb_kv_get_obj(&test_kvdb, "it59a", &first));
    memset(value, 0x22, sizeof(value));
    uassert_int_equal(fdb_kv_set_blob(&test_kvdb, "it59b",
            fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);
    uassert_not_null(fdb_kv_get_obj(&test_kvdb, "it59b", &second));

    /* Damage only the value of the second record, its KV magic stays readable. */
    uassert_int_equal(_fdb_flash_read((fdb_db_t)&test_kvdb, second.addr.value,
            damaged, sizeof(damaged)), FDB_NO_ERR);
    damaged[0] ^= 1;
    uassert_int_equal(tkit_patch_bytes((fdb_db_t)&test_kvdb, second.addr.value,
            damaged, sizeof(damaged)), FDB_NO_ERR);

    fdb_kv_iterator_init(&test_kvdb, &itr);
    uassert_true(fdb_kv_iterate(&test_kvdb, &itr));
    uassert_int_equal(itr.curr_kv.addr.start, first.addr.start);
    uassert_true(!fdb_kv_iterate(&test_kvdb, &itr));

    /* The failed read must not leave the previous record in the iterator. */
    uassert_true(!itr.curr_kv.crc_is_ok);
    uassert_int_equal(itr.curr_kv.name_len, 0);
    uassert_int_equal(itr.curr_kv.value_len, 0);
    uassert_int_equal(itr.curr_kv.addr.value, FDB_DATA_UNUSED);
    uassert_int_equal(itr.iterated_cnt, 1);
    uassert_int_equal(itr.iterated_value_bytes, first.value_len);
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

static void test_fdb_github_issue_59_crc(void)
{
    const char *key = "issue59_crc";
    struct fdb_blob blob;
    struct fdb_kv kv;
    uint8_t value[_TKV_W + 1], damaged[FDB_WG_ALIGN(1)];
    size_t index;

    memset(value, 0xA5, sizeof(value));
    uassert_int_equal(fdb_kv_set_blob(&test_kvdb, key,
            fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);
    uassert_not_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
    index = issue_59_cache_index(&test_kvdb, kv.addr.start);
    uassert_true(index < FDB_KV_CACHE_TABLE_SIZE);

    /* Damage the value through the sector image: strict NOR programming rejects
     * writing a 1 bit back over a 0 bit, an erase and rewrite is always legal. */
    uassert_int_equal(_fdb_flash_read((fdb_db_t)&test_kvdb, kv.addr.value,
            damaged, sizeof(damaged)), FDB_NO_ERR);
    damaged[0] ^= 1;
    uassert_int_equal(tkit_patch_bytes((fdb_db_t)&test_kvdb, kv.addr.value,
            damaged, sizeof(damaged)), FDB_NO_ERR);
    uassert_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
    if (index < FDB_KV_CACHE_TABLE_SIZE) {
        uassert_int_equal(test_kvdb.kv_cache_table[index].addr, FDB_DATA_UNUSED);
    }
    uassert_int_equal(fdb_kv_get_blob(&test_kvdb, key,
            fdb_blob_make(&blob, value, sizeof(value))), 0);
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

static void test_fdb_github_issue_59_stale_cache(void)
{
    const char *key = "issue59_stale";
    struct fdb_blob blob;
    struct fdb_kv kv;
    uint8_t old_value[_TKV_W + 1], new_value[_TKV_W + 2], read_value[sizeof(new_value)];
    uint32_t old_addr, new_addr;
    size_t index;

    memset(old_value, 0x11, sizeof(old_value));
    memset(new_value, 0x22, sizeof(new_value));
    uassert_int_equal(fdb_kv_set_blob(&test_kvdb, key,
            fdb_blob_make(&blob, old_value, sizeof(old_value))), FDB_NO_ERR);
    uassert_not_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
    old_addr = kv.addr.start;
    uassert_int_equal(fdb_kv_set_blob(&test_kvdb, key,
            fdb_blob_make(&blob, new_value, sizeof(new_value))), FDB_NO_ERR);
    uassert_not_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
    new_addr = kv.addr.start;
    index = issue_59_cache_index(&test_kvdb, new_addr);
    uassert_true(index < FDB_KV_CACHE_TABLE_SIZE);
    if (index >= FDB_KV_CACHE_TABLE_SIZE) {
        return;
    }

    /* Restore an obsolete address deliberately; normal API calls need not create it. */
    test_kvdb.kv_cache_table[index].addr = old_addr;
    uassert_int_equal(fdb_kv_get_blob(&test_kvdb, key,
            fdb_blob_make(&blob, read_value, sizeof(read_value))), sizeof(new_value));
    uassert_buf_equal(read_value, new_value, sizeof(new_value));
    uassert_int_equal(test_kvdb.kv_cache_table[index].addr, new_addr);

    uassert_int_equal(fdb_kv_del(&test_kvdb, key), FDB_NO_ERR);
    test_kvdb.kv_cache_table[index].addr = new_addr;
    uassert_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
    uassert_int_equal(test_kvdb.kv_cache_table[index].addr, FDB_DATA_UNUSED);

    /* A committed empty blob must remain distinguishable from a failed lookup. */
    uassert_int_equal(fdb_kv_set_blob(&test_kvdb, key,
            fdb_blob_make(&blob, new_value, 0)), FDB_NO_ERR);
    uassert_not_null(fdb_kv_get_obj(&test_kvdb, key, &kv));
    uassert_int_equal(kv.value_len, 0);
    uassert_int_equal(fdb_kv_del(&test_kvdb, key), FDB_NO_ERR);
}

static void test_fdb_github_issue_59_gc(void)
{
    struct fdb_blob blob;
    uint8_t value[TEST_KV_VALUE_LEN];
    uint32_t previous_oldest = test_kvdb.parent.oldest_addr;
    size_t i, count = 2 * test_kvdb.parent.max_size / sizeof(value);
    bool gc_ran = false;

    memset(value, 0x59, sizeof(value));
    for (i = 0; i < count; i++) {
        value[0] = (uint8_t)i;
        uassert_int_equal(fdb_kv_set_blob(&test_kvdb, "issue59_gc",
                fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);
        if (test_kvdb.parent.oldest_addr != previous_oldest) {
            gc_ran = true;
        }
        previous_oldest = test_kvdb.parent.oldest_addr;
    }
    uassert_true(gc_ran);
    test_fdb_github_issue_59_stale_cache();
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

#endif /* FDB_KV_USING_CACHE */

/* Recovery fixtures restore interrupted-write status snapshots by patching the sector image. */
static void recovery_set_status(uint32_t addr, fdb_kv_status_t status)
{
    uint8_t table[FDB_STATUS_TABLE_SIZE(FDB_KV_STATUS_NUM)];

    _fdb_set_status(table, FDB_KV_STATUS_NUM, status);
    uassert_int_equal(tkit_patch_bytes((fdb_db_t)&test_kvdb, addr,
            table, sizeof(table)), FDB_NO_ERR);
}

static void recovery_scan_case(bool next_sector, bool replacement_committed, bool damaged_value)
{
    const char *pending_keys[] = {"unfinished0", "unfinished1"};
    const char *old_key = "recover_old";
    struct fdb_blob blob;
    struct fdb_kv kv;
    struct fdb_kv_iterator itr;
    uint32_t pending_addr[2], old_addr;
    uint8_t old_value[_TKV_W + 1], new_value[_TKV_W + 1], value[_TKV_W + 1];
    uint8_t table[FDB_STATUS_TABLE_SIZE(FDB_KV_STATUS_NUM)];
    size_t i, count = 0;

    memset(old_value, 0x11, sizeof(old_value));
    memset(new_value, 0x22, sizeof(new_value));
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);

    for (i = 0; i < FDB_ARRAY_SIZE(pending_keys); i++)
    {
        uassert_int_equal(fdb_kv_set_blob(&test_kvdb, pending_keys[i],
                fdb_blob_make(&blob, old_value, sizeof(old_value))), FDB_NO_ERR);
        uassert_not_null(fdb_kv_get_obj(&test_kvdb, pending_keys[i], &kv));
        pending_addr[i] = kv.addr.start;
    }

    if (next_sector)
    {
        /* Close this sector before creating the record whose old value must be recovered. */
        uassert_int_equal(_fdb_write_status((fdb_db_t)&test_kvdb,
                FDB_ALIGN_DOWN(pending_addr[0], TEST_KVDB_SECTOR_SIZE), table,
                FDB_SECTOR_STORE_STATUS_NUM, FDB_SECTOR_STORE_FULL, true), FDB_NO_ERR);
        test_fdb_kvdb_deinit();
        test_fdb_kvdb_init();
    }

    uassert_int_equal(fdb_kv_set_blob(&test_kvdb, old_key,
            fdb_blob_make(&blob, old_value, sizeof(old_value))), FDB_NO_ERR);
    uassert_not_null(fdb_kv_get_obj(&test_kvdb, old_key, &kv));
    old_addr = kv.addr.start;
    uassert_true(pending_addr[1] < old_addr);

    if (next_sector)
    {
        uassert_true(FDB_ALIGN_DOWN(pending_addr[1], TEST_KVDB_SECTOR_SIZE)
                != FDB_ALIGN_DOWN(old_addr, TEST_KVDB_SECTOR_SIZE));
    }

    if (replacement_committed)
    {
        uassert_int_equal(fdb_kv_set_blob(&test_kvdb, old_key,
                fdb_blob_make(&blob, new_value, sizeof(new_value))), FDB_NO_ERR);
    }

    uassert_int_equal(fdb_kv_set_blob(&test_kvdb, "tail",
            fdb_blob_make(&blob, new_value, sizeof(new_value))), FDB_NO_ERR);

    /* Model two unfinished writes before a pending deletion, including a torn value. */
    if (damaged_value)
    {
        uassert_not_null(fdb_kv_get_obj(&test_kvdb, pending_keys[0], &kv));
        uassert_int_equal(_fdb_flash_read((fdb_db_t)&test_kvdb, kv.addr.value,
                value, _TKV_W), FDB_NO_ERR);
        value[0] ^= 1;
        uassert_int_equal(tkit_patch_bytes((fdb_db_t)&test_kvdb, kv.addr.value,
                value, _TKV_W), FDB_NO_ERR);
    }

    for (i = 0; i < FDB_ARRAY_SIZE(pending_addr); i++)
    {
        recovery_set_status(pending_addr[i], FDB_KV_PRE_WRITE);
    }
    recovery_set_status(old_addr, FDB_KV_PRE_DELETE);

    /* A single initialization must finish the scan, with and without a newer committed copy. */
    test_fdb_kvdb_deinit();
    test_fdb_kvdb_init();
    for (i = 0; i < FDB_ARRAY_SIZE(pending_keys); i++)
    {
        uassert_null(fdb_kv_get_obj(&test_kvdb, pending_keys[i], &kv));
        uassert_int_equal(_fdb_read_status((fdb_db_t)&test_kvdb, pending_addr[i],
                table, FDB_KV_STATUS_NUM), FDB_KV_ERR_HDR);
    }
    uassert_int_equal(fdb_kv_get_blob(&test_kvdb, old_key,
            fdb_blob_make(&blob, value, sizeof(value))), sizeof(value));
    uassert_buf_equal(value, replacement_committed ? new_value : old_value, sizeof(value));
    uassert_int_equal(fdb_kv_get_blob(&test_kvdb, "tail",
            fdb_blob_make(&blob, value, sizeof(value))), sizeof(value));
    uassert_buf_equal(value, new_value, sizeof(value));

    fdb_kv_iterator_init(&test_kvdb, &itr);
    while (fdb_kv_iterate(&test_kvdb, &itr))
    {
        if (itr.curr_kv.name_len == strlen(old_key)
                && memcmp(itr.curr_kv.name, old_key, strlen(old_key)) == 0)
        {
            count++;
        }
    }
    uassert_int_equal(count, 1);
    test_fdb_kvdb_deinit();
    test_fdb_kvdb_init();
    uassert_int_equal(fdb_kv_get_blob(&test_kvdb, old_key,
            fdb_blob_make(&blob, value, sizeof(value))), sizeof(value));
    uassert_buf_equal(value, replacement_committed ? new_value : old_value, sizeof(value));
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

static void test_fdb_recovery_after_pre_write(void)
{
    recovery_scan_case(false, false, false);
}

static void test_fdb_recovery_after_torn_value(void)
{
    recovery_scan_case(true, false, true);
}

static void test_fdb_recovery_keeps_committed_replacement(void)
{
    recovery_scan_case(false, true, false);
}

/* Match the private sector header, including its per-granularity padding. */
struct unused_status_sector_header
{
    uint8_t store[FDB_STORE_STATUS_TABLE_SIZE];
    uint8_t dirty[FDB_DIRTY_STATUS_TABLE_SIZE];
    uint32_t magic, combined, reserved;
#if (FDB_WRITE_GRAN == 64) || (FDB_WRITE_GRAN == 128)
    uint8_t padding[4];
#elif (FDB_WRITE_GRAN == 256)
    uint8_t padding[20];
#endif
};

static void test_fdb_github_issue_443_sector_status(void)
{
    struct fdb_blob blob;
    union
    {
        struct unused_status_sector_header header;
        uint8_t bytes[FDB_WG_ALIGN(sizeof(struct unused_status_sector_header))];
    } image;
    uint8_t read_header[sizeof(image)];
    uint8_t residual[FDB_WG_ALIGN(1)], read_residual[sizeof(residual)];
    uint8_t value[_TKV_W + 1], read_value[sizeof(value)];
    uint32_t victim = test_kvdb.parent.max_size - test_kvdb.parent.sec_size;
    size_t mode;
    bool not_format;
    fdb_err_t result;

    memset(value, 0x5A, sizeof(value));
    for (mode = 0; mode < 3; mode++)
    {
        uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
        uassert_int_equal(fdb_kv_set_blob(&test_kvdb, "status_guard",
                fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);
        uassert_int_equal(_fdb_flash_read((fdb_db_t)&test_kvdb, victim,
                image.bytes, sizeof(image)), FDB_NO_ERR);

        /* Keep valid magic/combined fields; erase either or both status tables. */
        if (mode != 1)
        {
            memset(image.header.store, FDB_BYTE_ERASED, sizeof(image.header.store));
        }
        if (mode != 0)
        {
            memset(image.header.dirty, FDB_BYTE_ERASED, sizeof(image.header.dirty));
        }
        memset(residual, 0xA5, sizeof(residual));
        uassert_int_equal(_fdb_flash_erase((fdb_db_t)&test_kvdb,
                victim, test_kvdb.parent.sec_size), FDB_NO_ERR);
        uassert_int_equal(_fdb_flash_write((fdb_db_t)&test_kvdb, victim,
                image.bytes, sizeof(image), true), FDB_NO_ERR);
        uassert_int_equal(_fdb_flash_write((fdb_db_t)&test_kvdb, victim + sizeof(image),
                residual, sizeof(residual), true), FDB_NO_ERR);
        uassert_int_equal(fdb_kvdb_deinit(&test_kvdb), FDB_NO_ERR);

        not_format = true;
        fdb_kvdb_control(&test_kvdb, FDB_KVDB_CTRL_SET_NOT_FORMAT, &not_format);
        result = fdb_kvdb_init(&test_kvdb, TEST_KVDB_NAME, TEST_TS_PART_NAME, NULL, NULL);
        uassert_int_equal(result, FDB_READ_ERR);
        uassert_int_equal(_fdb_flash_read((fdb_db_t)&test_kvdb,
                victim, read_header, sizeof(read_header)), FDB_NO_ERR);
        uassert_buf_equal(read_header, image.bytes, sizeof(image));
        uassert_int_equal(_fdb_flash_read((fdb_db_t)&test_kvdb, victim + sizeof(image),
                read_residual, sizeof(read_residual)), FDB_NO_ERR);
        uassert_buf_equal(read_residual, residual, sizeof(residual));

        /* Deinit also permits cleanup when the unpatched implementation accepts it. */
        uassert_int_equal(fdb_kvdb_deinit(&test_kvdb), FDB_NO_ERR);
        not_format = false;
        fdb_kvdb_control(&test_kvdb, FDB_KVDB_CTRL_SET_NOT_FORMAT, &not_format);
        uassert_int_equal(fdb_kvdb_init(&test_kvdb, TEST_KVDB_NAME,
                TEST_TS_PART_NAME, NULL, NULL), FDB_NO_ERR);
        uassert_int_equal(_fdb_flash_read((fdb_db_t)&test_kvdb,
                victim, read_header, sizeof(read_header)), FDB_NO_ERR);
        _fdb_set_status(image.header.store, FDB_SECTOR_STORE_STATUS_NUM, FDB_SECTOR_STORE_EMPTY);
        _fdb_set_status(image.header.dirty, FDB_SECTOR_DIRTY_STATUS_NUM, FDB_SECTOR_DIRTY_FALSE);
        uassert_buf_equal(read_header, image.bytes, sizeof(image));
        uassert_int_equal(_fdb_flash_read((fdb_db_t)&test_kvdb, victim + sizeof(image),
                read_residual, sizeof(read_residual)), FDB_NO_ERR);
        memset(residual, FDB_BYTE_ERASED, sizeof(residual));
        uassert_buf_equal(read_residual, residual, sizeof(residual));
        uassert_int_equal(fdb_kv_get_blob(&test_kvdb, "status_guard",
                fdb_blob_make(&blob, read_value, sizeof(read_value))), sizeof(value));
        uassert_int_equal(blob.saved.len, sizeof(value));
        uassert_buf_equal(read_value, value, sizeof(value));
        uassert_int_equal(fdb_kvdb_check(&test_kvdb), FDB_NO_ERR);
    }
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

/* After a reboot, the end of the used area of a sector is searched as the byte after the last one
 * that is not 0xFF. The next two cases have it inside a KV, where no other KV may go. */
static void free_addr_reboot(void)
{
    test_fdb_kvdb_deinit();
    test_fdb_kvdb_init();
}

static void free_addr_check(const char *key, const uint8_t *value, size_t len)
{
    static uint8_t read_value[TEST_KV_VALUE_LEN];
    struct fdb_blob blob;

    uassert_int_equal(fdb_kv_get_blob(&test_kvdb, key,
            fdb_blob_make(&blob, read_value, sizeof(read_value))), len);
    uassert_int_equal(blob.saved.len, len);
    uassert_buf_equal(read_value, value, len);
}

/* Power went when only the status of the first KV in a sector was written: neither the old value
 * that the recovery moves to this sector, nor the next KVs, may go into its header. */
static void test_fdb_github_issue_441(void)
{
    const char *keys[] = {"moved", "next0", "next1"};
    uint8_t value[_TKV_W + 1], table[FDB_STORE_STATUS_TABLE_SIZE];
    struct fdb_blob blob;
    struct fdb_kv kv;
    uint32_t old_sector, new_sector;
    size_t i, k;

    memset(value, 0x5A, sizeof(value));
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
    uassert_int_equal(fdb_kv_set_blob(&test_kvdb, keys[0],
            fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);
    uassert_not_null(fdb_kv_get_obj(&test_kvdb, keys[0], &kv));

    /* the sector of the old value is full, and the new value has just begun in the next one */
    old_sector = FDB_ALIGN_DOWN(kv.addr.start, TEST_KVDB_SECTOR_SIZE);
    new_sector = (old_sector + TEST_KVDB_SECTOR_SIZE) % test_kvdb.parent.max_size;
    uassert_int_equal(_fdb_write_status((fdb_db_t)&test_kvdb, old_sector, table,
            FDB_SECTOR_STORE_STATUS_NUM, FDB_SECTOR_STORE_FULL, true), FDB_NO_ERR);
    recovery_set_status(kv.addr.start, FDB_KV_PRE_DELETE);
    uassert_int_equal(_fdb_write_status((fdb_db_t)&test_kvdb, new_sector, table,
            FDB_SECTOR_STORE_STATUS_NUM, FDB_SECTOR_STORE_USING, true), FDB_NO_ERR);
    recovery_set_status(new_sector + _TKV_SEC_HDR_SZ, FDB_KV_PRE_WRITE);

    free_addr_reboot();
    free_addr_check(keys[0], value, sizeof(value));
    for (i = 1; i < FDB_ARRAY_SIZE(keys); i++)
    {
        uassert_int_equal(fdb_kv_set_blob(&test_kvdb, keys[i],
                fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);
        free_addr_reboot();
        for (k = 0; k <= i; k++)
        {
            free_addr_check(keys[k], value, sizeof(value));
        }
    }
}

/* A value may end with bytes that look erased, for example the integer -1. */
static void test_fdb_github_issue_458(void)
{
    static uint8_t value[TEST_KV_VALUE_LEN];
    const size_t lens[] = {1, _TKV_W, _TKV_W + 1, 2 * _TKV_W + 1};
    const char *keys[] = {"ff_tail0", "ff_tail1", "ff_tail2"};
    const uint8_t next_value[] = {0x12, 0x34};
    uint8_t versions[FDB_ARRAY_SIZE(keys)] = {0};
    struct fdb_blob blob;
    uint32_t oldest;
    size_t i, k;
    bool gc_ran = false;

    /* the first KV after a reboot, behind values shorter and longer than the write granularity */
    memset(value, 0xFF, sizeof(value));
    for (i = 0; i < FDB_ARRAY_SIZE(lens); i++)
    {
        uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
        uassert_int_equal(fdb_kv_set_blob(&test_kvdb, "ff_tail",
                fdb_blob_make(&blob, value, lens[i])), FDB_NO_ERR);
        free_addr_reboot();
        uassert_int_equal(fdb_kv_set_blob(&test_kvdb, "next",
                fdb_blob_make(&blob, next_value, sizeof(next_value))), FDB_NO_ERR);
        free_addr_check("ff_tail", value, lens[i]);
        free_addr_check("next", next_value, sizeof(next_value));
        free_addr_reboot();
        free_addr_check("ff_tail", value, lens[i]);
        free_addr_check("next", next_value, sizeof(next_value));
    }

    /* a reboot before every write, through full sectors and until GC has moved such values */
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
    oldest = test_kvdb.parent.oldest_addr;
    for (i = 0; i < 2 * test_kvdb.parent.max_size / sizeof(value); i++)
    {
        free_addr_reboot();
        value[0] = versions[i % FDB_ARRAY_SIZE(keys)] = (uint8_t)(i + 1);
        uassert_int_equal(fdb_kv_set_blob(&test_kvdb, keys[i % FDB_ARRAY_SIZE(keys)],
                fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);
        for (k = 0; k < FDB_ARRAY_SIZE(keys); k++)
        {
            if (versions[k])
            {
                value[0] = versions[k];
                free_addr_check(keys[k], value, sizeof(value));
            }
        }
        if (test_kvdb.parent.oldest_addr != oldest)
        {
            gc_ran = true;
        }
    }
    uassert_true(gc_ran);
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

static void issue_454_sec_status(uint32_t sec_addr, struct tkit_sec *sec)
{
    uint8_t hdr[TKIT_SEC_HDR_SIZE];

    uassert_int_equal(_fdb_flash_read((fdb_db_t)&test_kvdb, sec_addr, hdr, sizeof(hdr)), FDB_NO_ERR);
    tkit_sec_decode(hdr, sec);
}

/* the recovery of an interrupted GC reuses its DIRTY_GC marker, it must not
 * program that status phrase again */
static void test_fdb_github_issue_454(void)
{
    const char *keys[] = {"k00", "k01", "k02", "k03", "k04", "k05", "k06"};
    static uint8_t value[TEST_KV_VALUE_LEN], read_value[TEST_KV_VALUE_LEN];
    struct fdb_blob blob;
    struct tkit_sec sec;
    uint8_t dirty[FDB_DIRTY_STATUS_TABLE_SIZE];
    size_t i, hits = 0, marker_off, marker_len;
    uint32_t victim = 0, marker_addr;
    bool not_format;
    fdb_err_t result;

    memset(value, 0x54, sizeof(value));
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);

    /* Three of the four sectors hold 3 KVs each, so only one stays empty: at that
     * threshold the recovery of a DIRTY_GC sector runs the GC itself. */
    for (i = 0; i < FDB_ARRAY_SIZE(keys); i++) {
        uassert_int_equal(fdb_kv_set_blob(&test_kvdb, keys[i],
                fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);
    }
    for (i = 0; i < TEST_KVDB_SECTOR_NUM; i++) {
        issue_454_sec_status((uint32_t)(i * TEST_KVDB_SECTOR_SIZE), &sec);
        uassert_true(sec.hdr_ok);
        uassert_int_equal(sec.store, i < TEST_KVDB_SECTOR_NUM - 1 ?
                FDB_SECTOR_STORE_USING : FDB_SECTOR_STORE_EMPTY);
    }

    /* The GC of sector 0 had programmed its marker and was cut before moving its KVs. */
    _fdb_set_status(dirty, FDB_SECTOR_DIRTY_STATUS_NUM, FDB_SECTOR_DIRTY_GC);
    uassert_int_equal(tkit_patch_bytes((fdb_db_t)&test_kvdb,
            victim + FDB_STORE_STATUS_TABLE_SIZE, dirty, sizeof(dirty)), FDB_NO_ERR);
    uassert_int_equal(_fdb_read_status((fdb_db_t)&test_kvdb,
            victim + FDB_STORE_STATUS_TABLE_SIZE, dirty, FDB_SECTOR_DIRTY_STATUS_NUM),
            FDB_SECTOR_DIRTY_GC);

    /* the exact program request do_gc() would make for the marker at this granularity */
    marker_off = _fdb_set_status(dirty, FDB_SECTOR_DIRTY_STATUS_NUM, FDB_SECTOR_DIRTY_GC);
    marker_len = _TKV_W;
    marker_addr = victim + FDB_STORE_STATUS_TABLE_SIZE + (uint32_t)marker_off;
    tkit_program_watch((fdb_db_t)&test_kvdb, marker_addr, dirty + marker_off, marker_len);

    uassert_int_equal(fdb_kvdb_deinit(&test_kvdb), FDB_NO_ERR);
    not_format = true;
    fdb_kvdb_control(&test_kvdb, FDB_KVDB_CTRL_SET_NOT_FORMAT, &not_format);
    result = fdb_kvdb_init(&test_kvdb, TEST_KVDB_NAME, TEST_TS_PART_NAME, NULL, NULL);
    hits = tkit_program_watch_hits();
    tkit_program_watch_clear();
    if (hits != 0) {
        rt_kprintf("[issue454] reprogrammed DIRTY_GC marker addr=0x%08" PRIX32
                " len=%" PRIu32 " gran=%d hits=%" PRIu32 "\n",
                marker_addr, (uint32_t)marker_len, (int)FDB_WRITE_GRAN, (uint32_t)hits);
    }
    uassert_int_equal(result, FDB_NO_ERR);
    uassert_int_equal((int)hits, 0);

    /* the GC had to run: the victim sector is formatted and every KV survived */
    issue_454_sec_status(victim, &sec);
    uassert_true(sec.hdr_ok);
    uassert_int_equal(sec.store, FDB_SECTOR_STORE_EMPTY);
    uassert_int_equal(sec.dirty, FDB_SECTOR_DIRTY_FALSE);
    for (i = 0; i < FDB_ARRAY_SIZE(keys); i++) {
        uassert_int_equal(fdb_kv_get_blob(&test_kvdb, keys[i],
                fdb_blob_make(&blob, read_value, sizeof(read_value))), sizeof(value));
        uassert_buf_equal(read_value, value, sizeof(value));
    }

    uassert_int_equal(fdb_kvdb_deinit(&test_kvdb), FDB_NO_ERR);
    not_format = false;
    fdb_kvdb_control(&test_kvdb, FDB_KVDB_CTRL_SET_NOT_FORMAT, &not_format);
    test_fdb_kvdb_init();
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

struct issue_453_kv
{
    const char *key;
    uint8_t seed;
};

static const struct issue_453_kv issue_453_live_kvs[] = {
    {"a00", 0xAA},
    {"a01", 0xA1},
    {"a02", 0xA2},
    {"b00", 0xB0},
    {"b01", 0xB1},
    {"b02", 0xB2},
    {"c01", 0xC1},
    {"c02", 0xC2},
};

static void issue_453_value_fill(uint8_t *buf, size_t len, uint8_t seed)
{
    memset(buf, 0x5A, len);
    buf[0] = seed;
}

static void issue_453_set(const char *key, uint8_t seed)
{
    static uint8_t value[TEST_KV_VALUE_LEN];
    struct fdb_blob blob;

    issue_453_value_fill(value, sizeof(value), seed);
    uassert_int_equal(fdb_kv_set_blob(&test_kvdb, key,
            fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);
}

static void issue_453_check(const char *key, uint8_t seed)
{
    static uint8_t value[TEST_KV_VALUE_LEN], read_value[TEST_KV_VALUE_LEN];
    struct fdb_blob blob;
    size_t read_len;

    issue_453_value_fill(value, sizeof(value), seed);
    read_len = fdb_kv_get_blob(&test_kvdb, key,
            fdb_blob_make(&blob, read_value, sizeof(read_value)));
    if (read_len != sizeof(value) || blob.saved.len != sizeof(value)
            || memcmp(read_value, value, sizeof(value)) != 0)
    {
        rt_kprintf("[issue453] key '%s' mismatch: read_len=%" PRIu32
                " saved=%" PRIu32 " gran=%d\n", key, (uint32_t)read_len,
                (uint32_t)blob.saved.len, (int)FDB_WRITE_GRAN);
    }
    uassert_int_equal(read_len, sizeof(value));
    uassert_int_equal(blob.saved.len, sizeof(value));
    uassert_buf_equal(read_value, value, sizeof(value));
}

static bool issue_453_live_record(const uint8_t *sec, uint32_t sec_size,
        const char *name)
{
    struct tkit_rec rec;
    char found[FDB_KV_NAME_MAX + 1];
    uint32_t addr = TKIT_SEC_HDR_SIZE;

    for (;;)
    {
        uint32_t next = tkit_rec_decode(sec, sec_size, addr, &rec);

        if (next == TKIT_NONE)
        {
            break;
        }
        if ((rec.status == FDB_KV_WRITE || rec.status == FDB_KV_PRE_DELETE)
                && tkit_rec_name(sec, sec_size, &rec, found, sizeof(found))
                && rt_strcmp(found, name) == 0)
        {
            return true;
        }
        addr = next;
    }

    return false;
}

/* A failed GC move must preserve the source sector and report the write error. */
static void test_fdb_github_issue_453(void)
{
    static uint8_t sec_buf[TEST_KVDB_SECTOR_SIZE];
    static uint8_t value[TEST_KV_VALUE_LEN];
    const uint32_t sec_size = TEST_KVDB_SECTOR_SIZE;
    struct fdb_blob blob;
    struct tkit_sec sec;
    uint32_t source = TKIT_NONE, dest = TKIT_NONE;
    size_t i, using = 0, dirty = 0;
    bool faulted, not_format;
    fdb_err_t result;

    uassert_int_equal(fdb_kvdb_deinit(&test_kvdb), FDB_NO_ERR);
    test_fdb_kvdb_init();
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
    uassert_int_equal(test_kvdb.parent.max_size,
            TEST_KVDB_SECTOR_SIZE * TEST_KVDB_SECTOR_NUM);

    issue_453_set("a00", 0xA0);
    issue_453_set("a01", 0xA1);
    issue_453_set("a02", 0xA2);
    issue_453_set("b00", 0xB0);
    issue_453_set("b01", 0xB1);
    issue_453_set("b02", 0xB2);
    /* rewrite a00 in sector 2: sector 0 turns dirty with live a01 and a02 */
    issue_453_set("a00", 0xAA);
    issue_453_set("c01", 0xC1);
    issue_453_set("c02", 0xC2);

    for (i = 0; i < TEST_KVDB_SECTOR_NUM; i++)
    {
        uint32_t addr = (uint32_t)(i * sec_size);

        uassert_int_equal(tkit_read((fdb_db_t)&test_kvdb, addr, sec_buf,
                sizeof(sec_buf)), FDB_NO_ERR);
        tkit_sec_decode(sec_buf, &sec);
        uassert_true(sec.hdr_ok);
        if (sec.store == FDB_SECTOR_STORE_EMPTY)
        {
            uassert_int_equal(dest, TKIT_NONE);
            dest = addr;
        }
        else
        {
            uassert_int_equal(sec.store, FDB_SECTOR_STORE_USING);
            using++;
            if (sec.dirty == FDB_SECTOR_DIRTY_TRUE)
            {
                source = addr;
                dirty++;
            }
            else
            {
                uassert_int_equal(sec.dirty, FDB_SECTOR_DIRTY_FALSE);
            }
        }
    }
    uassert_int_equal(using, TEST_KVDB_SECTOR_NUM - 1);
    uassert_int_equal(dirty, 1);
    uassert_int_not_equal(source, TKIT_NONE);
    uassert_int_not_equal(dest, TKIT_NONE);

    /* the relocation write into the empty GC destination fails */
    faulted = tkit_fault_write_set((fdb_db_t)&test_kvdb,
            dest + _TKV_SEC_HDR_SZ, sec_size - _TKV_SEC_HDR_SZ);
    issue_453_value_fill(value, sizeof(value), 0xD0);
    result = fdb_kv_set_blob(&test_kvdb, "d00",
            fdb_blob_make(&blob, value, sizeof(value)));

    if (faulted)
    {
        uassert_int_equal(tkit_read((fdb_db_t)&test_kvdb, source, sec_buf,
                sizeof(sec_buf)), FDB_NO_ERR);
        tkit_sec_decode(sec_buf, &sec);
        uassert_true(sec.hdr_ok);
        uassert_int_equal(sec.store, FDB_SECTOR_STORE_USING);
        uassert_int_equal(sec.dirty, FDB_SECTOR_DIRTY_GC);
        uassert_true(issue_453_live_record(sec_buf, sizeof(sec_buf), "a01"));
        uassert_true(issue_453_live_record(sec_buf, sizeof(sec_buf), "a02"));
        uassert_int_equal(result, FDB_WRITE_ERR);
    }
    else
    {
        uassert_int_equal(result, FDB_NO_ERR);
    }

    tkit_fault_clear();
    uassert_int_equal(fdb_kvdb_deinit(&test_kvdb), FDB_NO_ERR);
    not_format = true;
    fdb_kvdb_control(&test_kvdb, FDB_KVDB_CTRL_SET_NOT_FORMAT, &not_format);
    uassert_int_equal(fdb_kvdb_init(&test_kvdb, TEST_KVDB_NAME,
            TEST_TS_PART_NAME, NULL, NULL), FDB_NO_ERR);

    for (i = 0; i < FDB_ARRAY_SIZE(issue_453_live_kvs); i++)
    {
        issue_453_check(issue_453_live_kvs[i].key, issue_453_live_kvs[i].seed);
    }
    if (!faulted)
    {
        issue_453_check("d00", 0xD0);
    }

    uassert_int_equal(fdb_kvdb_deinit(&test_kvdb), FDB_NO_ERR);
    not_format = false;
    fdb_kvdb_control(&test_kvdb, FDB_KVDB_CTRL_SET_NOT_FORMAT, &not_format);
    test_fdb_kvdb_init();
    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
}

/* When power goes after the status of a KV was written and before its header, the KVs after it
 * start a little further. After a reboot, no KV may go on top of the last one because of this gap. */
static void test_fdb_github_issue_461(void)
{
    const char *keys[] = {"before", "ff_tail", "next"};
    uint8_t values[FDB_ARRAY_SIZE(keys)][_TKV_W + 1];
    struct fdb_blob blob;
    struct fdb_kv kv;
    size_t i;

    /* only a value that looks erased at its end can be hit without anyone noticing at once */
    memset(values, 0x5A, sizeof(values));
    memset(values[1], 0xFF, sizeof(values[1]));

    uassert_int_equal(fdb_kv_set_default(&test_kvdb), FDB_NO_ERR);
    for (i = 0; i < FDB_ARRAY_SIZE(keys); i++)
    {
        uassert_int_equal(fdb_kv_set_blob(&test_kvdb, keys[i],
                fdb_blob_make(&blob, values[i], sizeof(values[i]))), FDB_NO_ERR);
        if (i == 0)
        {
            uassert_not_null(fdb_kv_get_obj(&test_kvdb, keys[i], &kv));
            recovery_set_status(kv.addr.start + kv.len, FDB_KV_PRE_WRITE);
        }
        free_addr_reboot();
    }
    for (i = 0; i < FDB_ARRAY_SIZE(keys); i++)
    {
        free_addr_check(keys[i], values[i], sizeof(values[i]));
    }
}

static rt_err_t utest_tc_init(void)
{
    tkit_storage_init(&test_kvdb_storage, TEST_TS_PART_NAME, TEST_KVDB_SECTOR_SIZE,
                      TEST_KVDB_SECTOR_SIZE * TEST_KVDB_SECTOR_NUM);
    uassert_true(tkit_storage_format(&test_kvdb_storage));
    return RT_EOK;
}

static rt_err_t utest_tc_cleanup(void)
{
    tkit_fault_clear();
    if (test_kvdb.parent.init_ok)
    {
        fdb_kv_set_default(&test_kvdb);
        fdb_kvdb_deinit(&test_kvdb);
    }

    tkit_storage_done();

    return RT_EOK;
}

static void testcase(void)
{
    UTEST_UNIT_RUN(test_fdb_kvdb_init);
    UTEST_UNIT_RUN(test_fdb_kvdb_init_check);
    UTEST_UNIT_RUN(test_fdb_create_kv_blob);
    UTEST_UNIT_RUN(test_fdb_change_kv_blob);
    UTEST_UNIT_RUN(test_fdb_del_kv_blob);
    UTEST_UNIT_RUN(test_fdb_create_kv);
    UTEST_UNIT_RUN(test_fdb_change_kv);
    UTEST_UNIT_RUN(test_fdb_del_kv);
    UTEST_UNIT_RUN(test_fdb_gc);
    UTEST_UNIT_RUN(test_fdb_gc2);
    UTEST_UNIT_RUN(test_fdb_scale_up);
    UTEST_UNIT_RUN(test_fdb_kvdb_set_default);
    UTEST_UNIT_RUN(test_fdb_recovery_after_pre_write);
    UTEST_UNIT_RUN(test_fdb_recovery_after_torn_value);
    UTEST_UNIT_RUN(test_fdb_recovery_keeps_committed_replacement);
    UTEST_UNIT_RUN(test_fdb_github_issue_443_sector_status);
    UTEST_UNIT_RUN(test_fdb_github_issue_441);
    UTEST_UNIT_RUN(test_fdb_github_issue_458);
    UTEST_UNIT_RUN(test_fdb_github_issue_454);
    UTEST_UNIT_RUN(test_fdb_github_issue_453);
    UTEST_UNIT_RUN(test_fdb_github_issue_461);
#ifdef FDB_KV_USING_CACHE
    UTEST_UNIT_RUN(test_fdb_github_issue_59_max_key);
    UTEST_UNIT_RUN(test_fdb_github_issue_59_cached_name_read_error);
    UTEST_UNIT_RUN(test_fdb_github_issue_59_header_read_error);
    UTEST_UNIT_RUN(test_fdb_github_issue_59_crc_data_read_error);
    UTEST_UNIT_RUN(test_fdb_github_issue_59_record_name_read_error);
    UTEST_UNIT_RUN(test_fdb_github_issue_59_crc_name_read_error);
    UTEST_UNIT_RUN(test_fdb_github_issue_59_iterator_read_error);
    UTEST_UNIT_RUN(test_fdb_github_issue_59_crc);
    UTEST_UNIT_RUN(test_fdb_github_issue_59_stale_cache);
    UTEST_UNIT_RUN(test_fdb_github_issue_59_gc);
#endif
#if FDB_USING_READ_CACHE
    UTEST_UNIT_RUN(test_fdb_read_cache);
#endif
    UTEST_UNIT_RUN(test_fdb_kvdb_deinit);
}
UTEST_TC_EXPORT(testcase, "packages.system.flashdb.kvdb", utest_tc_init, utest_tc_cleanup, 60);

#endif /* defined(RT_USING_UTEST) && defined(FDB_USING_KVDB) */
