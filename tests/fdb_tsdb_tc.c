/*
 * Copyright (c) 2020, Armink, <armink.ztl@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief TSDB testcases.
 *
 * This testcases is be used in RT-Thread Utest framework.
 * If you want run it, please add it to RT-Thread project.
 */

#include "utest.h"
#include <flashdb.h>
#include <fdb_low_lvl.h>
#include <stdio.h>
#include <stdlib.h>

#include "fdb_test_kit.h"

#if defined(RT_USING_UTEST) && defined(FDB_USING_TSDB)

#define TEST_TS_PART_NAME             "fdb_tsdb1"
#define TEST_TS_COUNT                 256
#define TEST_TS_USER_STATUS1_COUNT    (TEST_TS_COUNT/2)
#define TEST_TS_DELETED_COUNT         (TEST_TS_COUNT - TEST_TS_USER_STATUS1_COUNT)
#define TEST_SECTOR_SIZE              4096
#define TEST_TIME_STEP                2

/* Dynamically compute how many variable-size TSLs (blob = int) fit in one sector.
 * This ensures test_fdb_tsl_iter_by_time_1 always spans exactly TEST_ITER1_SECTORS
 * (3 < N < sizeof(test_secs_info)) physical sectors for any FDB_WRITE_GRAN value,
 * avoiding both the "array overflow" (gran=64) and "rollover" (gran=128) failures. */
#define _TSIL_TSL_STATUS_SZ  FDB_STATUS_TABLE_SIZE(FDB_TSL_STATUS_NUM)
#define _TSIL_IDX_BASE_SZ    (_TSIL_TSL_STATUS_SZ + sizeof(fdb_time_t) + sizeof(uint32_t) * 2)
#define _TSIL_IDX_DATA_SZ    FDB_WG_ALIGN(_TSIL_IDX_BASE_SZ)
#define _TSIL_U32_ALIGN_SZ   FDB_WG_ALIGN(sizeof(uint32_t))
#define _TSIL_TIME_ALIGN_SZ  FDB_WG_ALIGN(sizeof(fdb_time_t))
#define _TSIL_SEC_HDR_RAW_SZ (FDB_STORE_STATUS_TABLE_SIZE + _TSIL_U32_ALIGN_SZ + _TSIL_TIME_ALIGN_SZ \
                              + 2 * (_TSIL_TIME_ALIGN_SZ + _TSIL_U32_ALIGN_SZ + _TSIL_TSL_STATUS_SZ) \
                              + sizeof(uint32_t))
#define _TSIL_SEC_HDR_SZ     FDB_WG_ALIGN(_TSIL_SEC_HDR_RAW_SZ)
#define _TSIL_PER_SECTOR     ((TEST_SECTOR_SIZE - _TSIL_SEC_HDR_SZ) \
                              / (_TSIL_IDX_DATA_SZ + FDB_WG_ALIGN(sizeof(int))))
/* Fill 5 sectors — always > 2 (required by assertions) and < 10 (test_secs_info size) */
#define TEST_ITER1_SECTORS   5
#define TEST_ITER1_COUNT     (TEST_ITER1_SECTORS * _TSIL_PER_SECTOR)

/* TSLs per sector when blob is logbuf-sized string */
#define _TSIL_LOGBUF_ALIGN_SZ  FDB_WG_ALIGN(sizeof(logbuf))
#define _TSIL_PER_SECTOR_STR   ((TEST_SECTOR_SIZE - _TSIL_SEC_HDR_SZ) \
                                / (_TSIL_IDX_DATA_SZ + _TSIL_LOGBUF_ALIGN_SZ))

/* Cap at 256 to avoid timeout on small write granularities (e.g. gran=1/8/32),
 * while still being dynamic enough to avoid ring-buffer wrap-around on large
 * granularities (e.g. gran=64/128/256). */
#define TEST_TS_COUNT          ((_TSIL_PER_SECTOR_STR * 14) < 256 \
                                ? (_TSIL_PER_SECTOR_STR * 14) : 256)


struct test_tls_data {
    int data;
    fdb_time_t time;
    uint32_t addr;
    rt_slist_t list;
};

struct test_tls_sector {
    uint32_t addr;                               /**< sector start address */
    fdb_time_t start_time;                       /**< the first start node's timestamp, 0x7FFFFFFF: unused */
    fdb_time_t end_time;
};

static char logbuf[10];
static struct fdb_tsdb test_tsdb;
static struct tkit_storage test_tsdb_storage;
static struct tkit_storage issue_249_storage;
static struct tkit_storage issue_457_storage;
static struct tkit_storage issue_291_storage;
static struct tkit_storage issue_448_storage;
static int cur_times = 0;
static struct test_tls_sector test_secs_info[10];
static fdb_time_t test_db_start_time = 0x7FFFFFFF, test_db_end_time = 0;

static fdb_time_t get_time(void)
{
    cur_times += TEST_TIME_STEP;
    return cur_times;
}

static void test_fdb_tsdb_init_ex(void)
{
    uint32_t sec_size = TEST_SECTOR_SIZE, db_size = sec_size * 16;

    memset(&test_tsdb, 0, sizeof(struct fdb_tsdb));
    uassert_true(tkit_storage_resize(&test_tsdb_storage, db_size));
    tkit_storage_apply(&test_tsdb_storage, (fdb_db_t)&test_tsdb);

    uassert_true(fdb_tsdb_init(&test_tsdb, "test_ts", TEST_TS_PART_NAME, get_time, 128, NULL) == FDB_NO_ERR);
}

static void test_fdb_tsdb_deinit(void)
{
    uassert_true(fdb_tsdb_deinit(&test_tsdb) == FDB_NO_ERR);
}

/* check reboot status */
static void fdb_reboot(void)
{
    test_fdb_tsdb_deinit();
    test_fdb_tsdb_init_ex();
}

static void test_fdb_tsl_append(void)
{
    struct fdb_blob blob;
    int i;

    for (i = 0; i < TEST_TS_COUNT * TEST_TIME_STEP; ) {
        i += TEST_TIME_STEP;
        rt_snprintf(logbuf, sizeof(logbuf), "%d", i);
        uassert_true(fdb_tsl_append(&test_tsdb, fdb_blob_make(&blob, logbuf, rt_strnlen(logbuf, sizeof(logbuf)))) == FDB_NO_ERR);
    }
}

static bool test_fdb_tsl_iter_cb(fdb_tsl_t tsl, void *arg)
{
    struct fdb_blob blob;
    char data[sizeof(logbuf)];
    size_t read_len;

    fdb_blob_make(&blob, data, tsl->log_len);
    read_len = fdb_blob_read((fdb_db_t) &test_tsdb, fdb_tsl_to_blob(tsl, &blob));

    data[read_len] = '\0';

    if (arg == NULL) {
        uassert_true(tsl->time == atoi(data));
    } else {
        uassert_true(tsl->time == *((fdb_time_t *)arg));
    }

    return false;
}

static void test_fdb_tsl_iter(void)
{
    fdb_reboot();
    fdb_tsl_iter(&test_tsdb, test_fdb_tsl_iter_cb, NULL);
}

static void test_fdb_tsl_iter_by_time(void)
{
    fdb_time_t from = 0, to = TEST_TS_COUNT * TEST_TIME_STEP - 1;

    fdb_reboot();
    for (fdb_time_t cur = from; cur <= to; cur += TEST_TIME_STEP) {
        fdb_tsl_iter_by_time(&test_tsdb, cur, cur, test_fdb_tsl_iter_cb, &cur);
    }
    fdb_tsl_iter_by_time(&test_tsdb, from, to, test_fdb_tsl_iter_cb, NULL);
}

static void test_fdb_tsl_query_count(void)
{
    fdb_time_t from = 0, to = TEST_TS_COUNT * TEST_TIME_STEP;
    uint32_t count;

    fdb_reboot();
    count = fdb_tsl_query_count(&test_tsdb, from, to, FDB_TSL_WRITE);
    rt_kprintf("query_count from=%d to=%d => %u, expected=%u\n",
               (int)from, (int)to, (unsigned)count, TEST_TS_COUNT);

    uassert_true(count == TEST_TS_COUNT);
}

static bool est_fdb_tsl_set_status_cb(fdb_tsl_t tsl, void *arg)
{
	fdb_tsdb_t db = arg;

    if (tsl->time >= 0 && tsl->time <= TEST_TS_USER_STATUS1_COUNT * TEST_TIME_STEP) {
        uassert_true(fdb_tsl_set_status(db, tsl, FDB_TSL_USER_STATUS1) == FDB_NO_ERR);
    } else {
        uassert_true(fdb_tsl_set_status(db, tsl, FDB_TSL_DELETED) == FDB_NO_ERR);
    }

    return false;
}

static void test_fdb_tsl_set_status(void)
{
    fdb_time_t from = 0, to = TEST_TS_COUNT * TEST_TIME_STEP;

    fdb_reboot();
    fdb_tsl_iter_by_time(&test_tsdb, from, to, est_fdb_tsl_set_status_cb, &test_tsdb);

    uassert_true(fdb_tsl_query_count(&test_tsdb, from, to, FDB_TSL_USER_STATUS1) == TEST_TS_USER_STATUS1_COUNT);
    uassert_true(fdb_tsl_query_count(&test_tsdb, from, to, FDB_TSL_DELETED) == TEST_TS_DELETED_COUNT);
}

static bool test_fdb_tsl_clean_cb(fdb_tsl_t tsl, void *arg)
{
    size_t *count = arg;

    (*count) ++;

    return false;
}

static void test_fdb_tsl_clean(void)
{
    size_t count = 0;

    cur_times = 0;

    fdb_reboot();
    fdb_tsl_clean(&test_tsdb);
    fdb_tsl_iter(&test_tsdb, test_fdb_tsl_clean_cb, &count);
    uassert_true(count == 0);

    fdb_reboot();
    fdb_tsl_iter(&test_tsdb, test_fdb_tsl_clean_cb, &count);

    uassert_true(count == 0);
}

static rt_err_t utest_tc_init(void)
{
    cur_times = 0;
    rt_memset(&test_tsdb, 0, sizeof(struct fdb_tsdb));

    tkit_storage_init(&test_tsdb_storage, TEST_TS_PART_NAME, TEST_SECTOR_SIZE,
                      TEST_SECTOR_SIZE * 16);
    uassert_true(tkit_storage_format(&test_tsdb_storage));

    return RT_EOK;
}

static rt_err_t utest_tc_cleanup(void)
{
    tkit_fault_clear();
    tkit_storage_done();
    return RT_EOK;
}

static bool query_cb(fdb_tsl_t tsl, void *arg)
{
    struct fdb_blob blob;
    int data;
    struct test_tls_data *node;
    rt_slist_t *tsl_list = (rt_slist_t *)arg;
    fdb_blob_read((fdb_db_t) &test_tsdb, fdb_tsl_to_blob(tsl, fdb_blob_make(&blob, &data, sizeof(data))));
    node = rt_malloc(sizeof(struct test_tls_data));
    RT_ASSERT(node != RT_NULL);

    node->data = data;
    node->time = tsl->time;
    rt_slist_append(tsl_list,&node->list);
    return false;
}

static bool get_sector_info_cb(fdb_tsl_t tsl, void *arg)
{
    int i = tsl->addr.log / TEST_SECTOR_SIZE;

    if (i < sizeof(test_secs_info) / sizeof(test_secs_info[0])) {
        test_secs_info[i].addr = RT_ALIGN_DOWN(tsl->addr.log, TEST_SECTOR_SIZE);
        if (test_secs_info[i].start_time > tsl->time) {
            test_secs_info[i].start_time = tsl->time;
        }
        if (test_secs_info[i].end_time < tsl->time) {
            test_secs_info[i].end_time = tsl->time;
        }
        if (test_db_start_time > tsl->time) {
            test_db_start_time = tsl->time;
        }
        if (test_db_end_time < tsl->time) {
            test_db_end_time = tsl->time;
        }
        return false;
    } else {
        return true;
    }
}

static void test_tsdb_data_by_time(fdb_time_t from, fdb_time_t to)
{
    rt_slist_t tsl_list;
    rt_slist_init(&tsl_list);
    fdb_time_t i, cur_time = from, valid_to = to, last_tsl_time;
    uint32_t tsl_num, j;

    if (from <= to) {
        if (from < test_db_start_time) {
            cur_time = test_db_start_time;
        }
        if (to > test_db_end_time) {
            valid_to = test_db_end_time;
        }
    } else {
        if (from > test_db_end_time) {
            cur_time = test_db_end_time;
        }
        if (to < test_db_start_time) {
            valid_to = test_db_start_time;
        }
    }

    fdb_tsl_iter_by_time(&test_tsdb, from, to, query_cb, &tsl_list);

    struct test_tls_data *tls;
    rt_slist_t* node = RT_NULL;

    tsl_num = rt_slist_len(&tsl_list);
    /* check the tsl number */
    if (from <= to) {
        for (i = cur_time, j = 0; i <= valid_to; i++) {
            if (i % TEST_TIME_STEP == 0) {
                j++;
            }
        }
    } else {
        for (i = cur_time, j = 0; i >= valid_to; i--) {
            if (i % TEST_TIME_STEP == 0) {
                j++;
            }
        }
    }
    uassert_true(tsl_num == j);
    /* check the tsl time */
    for (node = (&tsl_list)->next; node != RT_NULL; node = node->next, rt_free(tls))
    {
        tls = rt_slist_entry(node, struct test_tls_data, list);
        if (from <= to) {
            uassert_true(tls->time == RT_ALIGN(cur_time, TEST_TIME_STEP));
            cur_time += TEST_TIME_STEP;
        } else {
            uassert_true(tls->time == RT_ALIGN_DOWN(cur_time, TEST_TIME_STEP));
            cur_time -= TEST_TIME_STEP;
        }
        last_tsl_time = tls->time;
    }

    if (tsl_num > 0) {
        /* check the last tsl */
        if (from <= to) {
            uassert_true(last_tsl_time == RT_ALIGN_DOWN(valid_to, TEST_TIME_STEP));
        } else {
            uassert_true(last_tsl_time == RT_ALIGN(valid_to, TEST_TIME_STEP));
        }
    }
}

static void test_fdb_tsl_sector_bound_test(int start_sec_index, int end_sec_index)
{
    test_tsdb_data_by_time(test_secs_info[start_sec_index].start_time - 1, test_secs_info[end_sec_index].end_time + 1);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].start_time - 1, test_secs_info[end_sec_index].end_time + 0);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].start_time - 1, test_secs_info[end_sec_index].end_time - 1);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].start_time + 0, test_secs_info[end_sec_index].end_time + 1);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].start_time + 0, test_secs_info[end_sec_index].end_time + 0);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].start_time + 0, test_secs_info[end_sec_index].end_time - 1);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].start_time + 1, test_secs_info[end_sec_index].end_time + 1);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].start_time + 1, test_secs_info[end_sec_index].end_time + 0);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].start_time + 1, test_secs_info[end_sec_index].end_time - 1);

    test_tsdb_data_by_time(test_secs_info[start_sec_index].end_time - 1, test_secs_info[end_sec_index].start_time + 1);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].end_time - 1, test_secs_info[end_sec_index].start_time + 0);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].end_time - 1, test_secs_info[end_sec_index].start_time - 1);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].end_time + 0, test_secs_info[end_sec_index].start_time + 1);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].end_time + 0, test_secs_info[end_sec_index].start_time + 0);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].end_time + 0, test_secs_info[end_sec_index].start_time - 1);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].end_time + 1, test_secs_info[end_sec_index].start_time + 1);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].end_time + 1, test_secs_info[end_sec_index].start_time + 0);
    test_tsdb_data_by_time(test_secs_info[start_sec_index].end_time + 1, test_secs_info[end_sec_index].start_time - 1);
}

static void test_fdb_tsl_iter_by_time_1(void)
{
    struct fdb_blob blob;
    int data, i;

    fdb_tsl_clean(&test_tsdb);
    /* make test data for more than 2 sectors.
     * TEST_ITER1_COUNT is computed from FDB_WRITE_GRAN so that exactly
     * TEST_ITER1_SECTORS physical sectors are used, regardless of write granularity. */
    for (data = 0; data < TEST_ITER1_COUNT; data++) {
        fdb_tsl_append(&test_tsdb, fdb_blob_make(&blob, &data, sizeof(data)));
    }

    fdb_reboot();

    /* init all test sectors info */
    for (i = 0; i < sizeof(test_secs_info) / sizeof(test_secs_info[0]); i++) {
        test_secs_info[i].addr = TEST_SECTOR_SIZE * i;
        test_secs_info[i].start_time = 0x7FFFFFFF;
        test_secs_info[i].end_time = 0;
    }
    /* reset global DB time range before scanning */
    test_db_start_time = 0x7FFFFFFF;
    test_db_end_time = 0;
    /* get the the sectors info by iterator */
    fdb_tsl_iter_by_time(&test_tsdb, 0, 0x7FFFFFFF, get_sector_info_cb, RT_NULL);
    /* must found more than 2 sectors */
    uassert_true(test_secs_info[2].start_time != 0x7FFFFFFF);
    /* check the database bound */
    test_tsdb_data_by_time(test_db_start_time - 1, test_db_end_time + 1);
    test_tsdb_data_by_time(test_db_start_time - 2, test_db_start_time - 1);
    test_tsdb_data_by_time(test_db_start_time - 1, test_db_start_time - 2);
    test_tsdb_data_by_time(test_db_end_time + 1, test_db_end_time + 2);
    test_tsdb_data_by_time(test_db_end_time + 2, test_db_end_time + 1);

    /* check 1st sector */
    test_tsdb_data_by_time(test_secs_info[0].start_time - 1, test_secs_info[0].end_time);
    test_tsdb_data_by_time(test_secs_info[0].start_time, test_secs_info[0].end_time);
    test_tsdb_data_by_time(test_secs_info[0].start_time, test_secs_info[0].end_time + 1);
    test_tsdb_data_by_time(test_secs_info[0].end_time + 1, test_secs_info[0].start_time);
    test_tsdb_data_by_time(test_secs_info[0].end_time, test_secs_info[0].start_time);
    test_tsdb_data_by_time(test_secs_info[0].end_time, test_secs_info[0].start_time - 1);

    /* check last sector */
    struct test_tls_sector *last_secs = NULL;
    for (i = 0; i < sizeof(test_secs_info) / sizeof(test_secs_info[0]); i++) {
        if (test_secs_info[i].end_time == 0) {
            last_secs = &test_secs_info[i];
            break;
        }
    }
    uassert_true(i >= 3);
    uassert_true(last_secs != NULL);
    test_tsdb_data_by_time(last_secs->start_time - 1, last_secs->end_time);
    test_tsdb_data_by_time(last_secs->start_time, last_secs->end_time);
    test_tsdb_data_by_time(last_secs->start_time, last_secs->end_time + 1);
    test_tsdb_data_by_time(last_secs->end_time + 1, last_secs->start_time);
    test_tsdb_data_by_time(last_secs->end_time, last_secs->start_time);
    test_tsdb_data_by_time(last_secs->end_time, last_secs->start_time - 1);

    /* check less then 1 sector */
    test_tsdb_data_by_time(test_secs_info[0].start_time + 1, test_secs_info[0].end_time - 1);
    test_tsdb_data_by_time(test_secs_info[0].end_time - 1, test_secs_info[0].start_time + 1);

    /* check equal 1 sector */
    test_tsdb_data_by_time(test_secs_info[0].start_time, test_secs_info[0].end_time);
    test_tsdb_data_by_time(test_secs_info[0].end_time, test_secs_info[0].start_time);

    /* check 1~2 sector */
    test_fdb_tsl_sector_bound_test(0, 0);
    test_fdb_tsl_sector_bound_test(0, 1);
    test_fdb_tsl_sector_bound_test(1, 0);
    test_fdb_tsl_sector_bound_test(1, 1);

    /* check more than 2 sectors */
    test_fdb_tsl_sector_bound_test(0, 2);
    test_fdb_tsl_sector_bound_test(2, 0);
    test_fdb_tsl_sector_bound_test(2, 2);
}

static void test_fdb_github_issue_249(void)
{
    uint32_t sec_size = 16 * 1024, db_size = 512 * 1024, test_data_size = 0;
    rt_bool_t flag_not_format = false;
    struct fdb_blob blob;
    uint8_t *data = NULL;

    memset(&test_tsdb, 0, sizeof(struct fdb_tsdb));
    tkit_storage_init(&issue_249_storage, "storage_tsdb", sec_size, db_size);
    uassert_true(tkit_storage_format(&issue_249_storage));
    tkit_storage_apply(&issue_249_storage, (fdb_db_t)&test_tsdb);
    fdb_tsdb_control((fdb_tsdb_t)&test_tsdb, FDB_TSDB_CTRL_SET_NOT_FORMAT, &flag_not_format);

    uassert_true(fdb_tsdb_init(&test_tsdb, "storage_tsdb", "storage_tsdb", get_time, 10*1024, NULL) == FDB_NO_ERR);
    /* clean status */
    fdb_tsl_clean(&test_tsdb);
    cur_times = 0;

    test_data_size = 7 * 1024;
    data = rt_malloc(test_data_size);
    uassert_true(data != NULL);
    uassert_true(fdb_tsl_append(&test_tsdb, fdb_blob_make(&blob, data, test_data_size)) == FDB_NO_ERR);
    rt_free(data);

    test_data_size = 8 * 1024;
    data = rt_malloc(test_data_size);
    uassert_true(data != NULL);
    uassert_true(fdb_tsl_append(&test_tsdb, fdb_blob_make(&blob, data, test_data_size)) == FDB_NO_ERR);
    rt_free(data);

    test_data_size = 9 * 1024;
    data = rt_malloc(test_data_size);
    uassert_true(data != NULL);
    uassert_true(fdb_tsl_append(&test_tsdb, fdb_blob_make(&blob, data, test_data_size)) == FDB_NO_ERR);
    rt_free(data);

    { /* reboot simulation */
        uassert_true(fdb_tsdb_deinit(&test_tsdb) == FDB_NO_ERR);
        uassert_true(fdb_tsdb_init(&test_tsdb, "storage_tsdb", "storage_tsdb", get_time, 10 * 1024, NULL) == FDB_NO_ERR);
    }
    uassert_true(fdb_tsl_query_count(&test_tsdb, 2, 6, FDB_TSL_WRITE) == 3);
    uassert_true(fdb_tsl_query_count(&test_tsdb, 0, INT32_MAX, FDB_TSL_WRITE) == 3);
    uassert_true(fdb_tsdb_deinit(&test_tsdb) == FDB_NO_ERR);
}

/*
 * issue #457: fdb_tsl_clean() must not erase a sector that is already a valid
 * EMPTY sector. The test uses its own database and storage so it is independent
 * of test_fdb_github_issue_249.
 */
#define TEST_TS457_DIR         "fdb_ts457"
#define TEST_TS457_NAME        "fdb_ts457"
#define TEST_TS457_BLOB_SIZE   64

static struct fdb_tsdb issue_457_tsdb;

static fdb_time_t issue_457_get_time(void)
{
    static fdb_time_t time = 0;

    time += TEST_TIME_STEP;
    return time;
}

static bool issue_457_read_cb(fdb_tsl_t tsl, void *arg)
{
    struct fdb_blob blob;
    uint8_t *data = arg;
    size_t read_len;

    read_len = fdb_blob_read((fdb_db_t)&issue_457_tsdb,
            fdb_tsl_to_blob(tsl, fdb_blob_make(&blob, data, TEST_TS457_BLOB_SIZE)));
    uassert_true(read_len == TEST_TS457_BLOB_SIZE);

    return true;
}

static void test_fdb_github_issue_457(void)
{
    static const uint32_t used_sec_addr = 0;
    static const uint32_t empty_sec_addr = TEST_SECTOR_SIZE;
    uint32_t sec_size = TEST_SECTOR_SIZE, db_size = TEST_SECTOR_SIZE * 2;
    struct fdb_blob blob;
    uint8_t data[TEST_TS457_BLOB_SIZE], buf[TEST_TS457_BLOB_SIZE];
    uint8_t status_table[FDB_STORE_STATUS_TABLE_SIZE];
    size_t item_size, remain_before, count = 0, i;

    memset(data, 0xA5, sizeof(data));
    memset(&issue_457_tsdb, 0, sizeof(struct fdb_tsdb));
    tkit_storage_init(&issue_457_storage, TEST_TS457_DIR, sec_size, db_size);
    uassert_true(tkit_storage_format(&issue_457_storage));
    tkit_storage_apply(&issue_457_storage, (fdb_db_t)&issue_457_tsdb);
    uassert_true(fdb_tsdb_init(&issue_457_tsdb, TEST_TS457_NAME, TEST_TS457_DIR,
            issue_457_get_time, TEST_TS457_BLOB_SIZE, NULL) == FDB_NO_ERR);

    fdb_tsl_clean(&issue_457_tsdb);

    /* Fill the first sector up to the point where the next record would roll
     * over, so it stays USING while the second sector stays EMPTY. */
    remain_before = issue_457_tsdb.cur_sec.remain;
    uassert_true(fdb_tsl_append(&issue_457_tsdb,
            fdb_blob_make(&blob, data, sizeof(data))) == FDB_NO_ERR);
    item_size = remain_before - issue_457_tsdb.cur_sec.remain;
    count++;
    while (issue_457_tsdb.cur_sec.remain >= item_size) {
        uassert_true(fdb_tsl_append(&issue_457_tsdb,
                fdb_blob_make(&blob, data, sizeof(data))) == FDB_NO_ERR);
        count++;
    }

    uassert_true(fdb_tsl_query_count(&issue_457_tsdb, 0, INT32_MAX, FDB_TSL_WRITE) == count);
    uassert_true(_fdb_read_status((fdb_db_t)&issue_457_tsdb, used_sec_addr, status_table,
            FDB_SECTOR_STORE_STATUS_NUM) == FDB_SECTOR_STORE_USING);
    uassert_true(_fdb_read_status((fdb_db_t)&issue_457_tsdb, empty_sec_addr, status_table,
            FDB_SECTOR_STORE_STATUS_NUM) == FDB_SECTOR_STORE_EMPTY);

    /* the first record sits at the bottom of the used sector */
    memset(buf, 0x00, sizeof(buf));
    uassert_true(_fdb_flash_read((fdb_db_t)&issue_457_tsdb,
            used_sec_addr + TEST_SECTOR_SIZE - sizeof(buf), buf, sizeof(buf)) == FDB_NO_ERR);
    for (i = 0; i < sizeof(buf); i++) {
        uassert_true(buf[i] == 0xA5);
    }

    /* Plant a mark in the data area of the EMPTY sector, without touching its
     * header. fdb_tsl_clean() must keep it: the sector is skipped. */
    memset(buf, 0x5A, sizeof(buf));
    uassert_true(_fdb_flash_write((fdb_db_t)&issue_457_tsdb,
            empty_sec_addr + TEST_SECTOR_SIZE - sizeof(buf), buf, sizeof(buf), true) == FDB_NO_ERR);

    fdb_tsl_clean(&issue_457_tsdb);

    memset(buf, 0x00, sizeof(buf));
    uassert_true(_fdb_flash_read((fdb_db_t)&issue_457_tsdb,
            empty_sec_addr + TEST_SECTOR_SIZE - sizeof(buf), buf, sizeof(buf)) == FDB_NO_ERR);
    for (i = 0; i < sizeof(buf); i++) {
        uassert_true(buf[i] == 0x5A);
    }
    /* the sector that held records is erased and formatted back to EMPTY */
    memset(buf, 0x00, sizeof(buf));
    uassert_true(_fdb_flash_read((fdb_db_t)&issue_457_tsdb,
            used_sec_addr + TEST_SECTOR_SIZE - sizeof(buf), buf, sizeof(buf)) == FDB_NO_ERR);
    for (i = 0; i < sizeof(buf); i++) {
        uassert_true(buf[i] == FDB_BYTE_ERASED);
    }
    uassert_true(_fdb_read_status((fdb_db_t)&issue_457_tsdb, used_sec_addr, status_table,
            FDB_SECTOR_STORE_STATUS_NUM) == FDB_SECTOR_STORE_EMPTY);
    uassert_true(fdb_tsl_query_count(&issue_457_tsdb, 0, INT32_MAX, FDB_TSL_WRITE) == 0);

    /* reboot simulation */
    uassert_true(fdb_tsdb_deinit(&issue_457_tsdb) == FDB_NO_ERR);
    uassert_true(fdb_tsdb_init(&issue_457_tsdb, TEST_TS457_NAME, TEST_TS457_DIR,
            issue_457_get_time, TEST_TS457_BLOB_SIZE, NULL) == FDB_NO_ERR);
    uassert_true(fdb_tsl_query_count(&issue_457_tsdb, 0, INT32_MAX, FDB_TSL_WRITE) == 0);

    {
        uint8_t read_data[TEST_TS457_BLOB_SIZE];

        memset(read_data, 0x00, sizeof(read_data));
        uassert_true(fdb_tsl_append(&issue_457_tsdb,
                fdb_blob_make(&blob, data, sizeof(data))) == FDB_NO_ERR);
        fdb_tsl_iter(&issue_457_tsdb, issue_457_read_cb, read_data);
        for (i = 0; i < sizeof(read_data); i++) {
            uassert_true(read_data[i] == 0xA5);
        }
    }

    uassert_true(fdb_tsdb_deinit(&issue_457_tsdb) == FDB_NO_ERR);
}

/*
 * issue #291: after a reboot with every sector FULL (non-rollover), fdb_tsdb_init()
 * must pick a valid current sector instead of FDB_DATA_UNUSED and restore last_time.
 */
#define TEST_TS291_DIR         "fdb_ts291"
#define TEST_TS291_NAME        "fdb_ts291"
#define TEST_TS291_BLOB_SIZE   256

static struct fdb_tsdb issue_291_tsdb;

static void test_fdb_github_issue_291(void)
{
    uint32_t sec_size = TEST_SECTOR_SIZE, db_size = TEST_SECTOR_SIZE * 2, max_len = TEST_TS291_BLOB_SIZE;
    rt_bool_t flag_not_format = false;
    bool rollover = false;
    struct fdb_blob blob;
    uint8_t payload[TEST_TS291_BLOB_SIZE];
    fdb_err_t result;
    fdb_time_t last_time = 0, read_time = 0;
    size_t written = 0, count;

    memset(payload, 0x5A, sizeof(payload));
    memset(&issue_291_tsdb, 0, sizeof(struct fdb_tsdb));
    tkit_storage_init(&issue_291_storage, TEST_TS291_DIR, sec_size, db_size);
    uassert_true(tkit_storage_format(&issue_291_storage));
    tkit_storage_apply(&issue_291_storage, (fdb_db_t)&issue_291_tsdb);
    fdb_tsdb_control((fdb_tsdb_t)&issue_291_tsdb, FDB_TSDB_CTRL_SET_NOT_FORMAT, &flag_not_format);

    uassert_true(fdb_tsdb_init(&issue_291_tsdb, TEST_TS291_NAME, TEST_TS291_DIR,
            get_time, max_len, NULL) == FDB_NO_ERR);
    fdb_tsl_clean(&issue_291_tsdb);
    cur_times = 0;
    fdb_tsdb_control((fdb_tsdb_t)&issue_291_tsdb, FDB_TSDB_CTRL_SET_ROLLOVER, &rollover);

    do {
        result = fdb_tsl_append(&issue_291_tsdb, fdb_blob_make(&blob, payload, sizeof(payload)));
        if (result == FDB_NO_ERR) {
            written++;
            last_time = cur_times;
        }
    } while (result == FDB_NO_ERR && written < 256);

    /* the last append must stop because every sector is FULL */
    uassert_true(result == FDB_SAVED_FULL);
    uassert_true(written > 0);
    uassert_true(fdb_tsl_query_count(&issue_291_tsdb, 0, INT32_MAX, FDB_TSL_WRITE) == written);

    /* reboot simulation with every sector FULL */
    uassert_true(fdb_tsdb_deinit(&issue_291_tsdb) == FDB_NO_ERR);
    flag_not_format = true;
    memset(&issue_291_tsdb, 0, sizeof(struct fdb_tsdb));
    tkit_storage_apply(&issue_291_storage, (fdb_db_t)&issue_291_tsdb);
    fdb_tsdb_control((fdb_tsdb_t)&issue_291_tsdb, FDB_TSDB_CTRL_SET_NOT_FORMAT, &flag_not_format);
    uassert_true(fdb_tsdb_init(&issue_291_tsdb, TEST_TS291_NAME, TEST_TS291_DIR,
            get_time, max_len, NULL) == FDB_NO_ERR);

    /* the reopened database must still expose every record and the last timestamp */
    fdb_tsdb_control((fdb_tsdb_t)&issue_291_tsdb, FDB_TSDB_CTRL_GET_LAST_TIME, &read_time);
    uassert_true(read_time == last_time);
    count = fdb_tsl_query_count(&issue_291_tsdb, 0, INT32_MAX, FDB_TSL_WRITE);
    uassert_true(count == written);

    /* still non-rollover: the database is full but must stay readable and uncorrupted */
    fdb_tsdb_control((fdb_tsdb_t)&issue_291_tsdb, FDB_TSDB_CTRL_SET_ROLLOVER, &rollover);
    uassert_true(fdb_tsl_append(&issue_291_tsdb, fdb_blob_make(&blob, payload, sizeof(payload))) == FDB_SAVED_FULL);
    uassert_true(fdb_tsl_query_count(&issue_291_tsdb, 0, INT32_MAX, FDB_TSL_WRITE) == written);
    /*
     * Appending with rollover enabled is not covered here: update_sec_status()
     * still short-circuits on a FULL current sector, which is a separate issue
     * from the invalid cur_sector this fix addresses.
     */

    uassert_true(fdb_tsdb_deinit(&issue_291_tsdb) == FDB_NO_ERR);
}

/*
 * issue #448: read_sector_info() ignored the result of the sector header read.
 * On a fresh file mode database the sector files do not exist yet, so the read
 * fails and the uninitialized stack header could still hold the magic of the
 * previous sector. A failed read must be reported, never accepted.
 */
#define TEST_TS448_DIR         "fdb_ts448"
#define TEST_TS448_NAME        "fdb_ts448"
#define TEST_TS448_BLOB_SIZE   64

static struct fdb_tsdb issue_448_tsdb;

static fdb_time_t issue_448_get_time(void)
{
    static fdb_time_t time = 0;

    time += TEST_TIME_STEP;
    return time;
}

static bool issue_448_read_cb(fdb_tsl_t tsl, void *arg)
{
    struct fdb_blob blob;
    uint8_t *data = arg;
    size_t read_len;

    read_len = fdb_blob_read((fdb_db_t)&issue_448_tsdb,
            fdb_tsl_to_blob(tsl, fdb_blob_make(&blob, data, TEST_TS448_BLOB_SIZE)));
    uassert_true(read_len == TEST_TS448_BLOB_SIZE);

    return true;
}

static void issue_448_set_not_format(bool not_format)
{
    fdb_tsdb_control(&issue_448_tsdb, FDB_TSDB_CTRL_SET_NOT_FORMAT, &not_format);
}

static fdb_err_t issue_448_open(void)
{
    return fdb_tsdb_init(&issue_448_tsdb, TEST_TS448_NAME, TEST_TS448_DIR,
            issue_448_get_time, TEST_TS448_BLOB_SIZE, NULL);
}

static void test_fdb_github_issue_448(void)
{
    uint32_t sec_size = TEST_SECTOR_SIZE, db_size = TEST_SECTOR_SIZE * 2;
    struct fdb_blob blob;
    uint8_t data[TEST_TS448_BLOB_SIZE], read_data[TEST_TS448_BLOB_SIZE];

    memset(data, 0xA5, sizeof(data));
    memset(&issue_448_tsdb, 0, sizeof(struct fdb_tsdb));
    tkit_storage_init(&issue_448_storage, TEST_TS448_DIR, sec_size, db_size);

    /* an empty storage is formatted by a normal init and then works */
    uassert_true(tkit_storage_format(&issue_448_storage));
    tkit_storage_apply(&issue_448_storage, (fdb_db_t)&issue_448_tsdb);
    uassert_int_equal(issue_448_open(), FDB_NO_ERR);
    uassert_int_equal(fdb_tsl_append(&issue_448_tsdb,
            fdb_blob_make(&blob, data, sizeof(data))), FDB_NO_ERR);
    uassert_int_equal(fdb_tsdb_deinit(&issue_448_tsdb), FDB_NO_ERR);

    /* the record written before the reboot is still there */
    issue_448_set_not_format(true);
    uassert_int_equal(issue_448_open(), FDB_NO_ERR);
    uassert_int_equal(fdb_tsl_query_count(&issue_448_tsdb, 0, INT32_MAX, FDB_TSL_WRITE), 1);
    uassert_int_equal(fdb_tsdb_deinit(&issue_448_tsdb), FDB_NO_ERR);

    /* the storage is empty again and init without format must fail */
    uassert_true(tkit_storage_format(&issue_448_storage));
    uassert_int_equal(issue_448_open(), FDB_READ_ERR);

    /* a normal init formats the storage again */
    issue_448_set_not_format(false);
    uassert_int_equal(issue_448_open(), FDB_NO_ERR);
    uassert_int_equal(fdb_tsl_query_count(&issue_448_tsdb, 0, INT32_MAX, FDB_TSL_WRITE), 0);
    uassert_int_equal(fdb_tsdb_deinit(&issue_448_tsdb), FDB_NO_ERR);

    /* sector 0 is readable while the header read of sector 1 fails: the failed
     * read must not reuse the header of sector 0 */
    uassert_true(tkit_fault_read_cut((fdb_db_t)&issue_448_tsdb, sec_size));
    issue_448_set_not_format(true);
    uassert_int_equal(issue_448_open(), FDB_READ_ERR);

    /* after the read fault is gone the database opens normally again */
    tkit_fault_clear();
    uassert_int_equal(issue_448_open(), FDB_NO_ERR);
    uassert_int_equal(fdb_tsl_append(&issue_448_tsdb,
            fdb_blob_make(&blob, data, sizeof(data))), FDB_NO_ERR);
    uassert_int_equal(fdb_tsdb_deinit(&issue_448_tsdb), FDB_NO_ERR);

    uassert_int_equal(issue_448_open(), FDB_NO_ERR);
    uassert_int_equal(fdb_tsl_query_count(&issue_448_tsdb, 0, INT32_MAX, FDB_TSL_WRITE), 1);
    memset(read_data, 0x00, sizeof(read_data));
    fdb_tsl_iter(&issue_448_tsdb, issue_448_read_cb, read_data);
    uassert_buf_equal(read_data, data, sizeof(data));
    uassert_int_equal(fdb_tsdb_deinit(&issue_448_tsdb), FDB_NO_ERR);
}

/*
 * A failed sector format during rollover must fail fdb_tsl_append().
 *
 * When the current sector is full enough, update_sec_status() calls
 * format_sector() for the next (non-empty) sector. The erase can succeed while
 * programming the new sector header fails. tkit_fault_write_set() fails only
 * the header range, so the remaining writes of write_tsl() can still succeed.
 * The append must report the format error, not success.
 */
#define TEST_TS_ROLLOVER_FMT_NAME  "fmtroll"
#define TEST_TS_ROLLOVER_FMT_DIR   "fmtroll"
#define TEST_TS_ROLLOVER_FMT_BLOB  128

static struct fdb_tsdb test_rollover_fmt_tsdb;
static struct tkit_storage test_rollover_fmt_storage;

static void test_fdb_github_issue_464_roll(void)
{
    uint32_t sec_size = TEST_SECTOR_SIZE, db_size = sec_size * 2;
    uint32_t target = TKIT_NONE, sector, full = 0;
    size_t per_sector, total, i;
    uint8_t payload[TEST_TS_ROLLOVER_FMT_BLOB];
    uint8_t header[TKIT_TSL_SEC_HDR_SIZE];
    struct tkit_tsl_sec info;
    struct fdb_blob blob;
    fdb_err_t result;
    bool faulted;

    memset(payload, 0xA5, sizeof(payload));
    memset(&test_rollover_fmt_tsdb, 0, sizeof(test_rollover_fmt_tsdb));
    tkit_storage_init(&test_rollover_fmt_storage, TEST_TS_ROLLOVER_FMT_DIR,
            sec_size, db_size);
    uassert_true(tkit_storage_format(&test_rollover_fmt_storage));
    tkit_storage_apply(&test_rollover_fmt_storage,
            (fdb_db_t)&test_rollover_fmt_tsdb);
    uassert_int_equal(fdb_tsdb_init(&test_rollover_fmt_tsdb,
            TEST_TS_ROLLOVER_FMT_NAME, TEST_TS_ROLLOVER_FMT_DIR, get_time,
            TEST_TS_ROLLOVER_FMT_BLOB, NULL), FDB_NO_ERR);

    total = fdb_tsl_max_blob_count(&test_rollover_fmt_tsdb);
    uassert_int_equal(total % 2, 0);
    per_sector = total / 2;
    uassert_true(per_sector > 0);

    /* Fill both sectors. The next append must roll over into the non-empty
     * sector and call format_sector() on it. */
    for (i = 0; i < 2 * per_sector; i++)
    {
        result = fdb_tsl_append_with_ts(&test_rollover_fmt_tsdb,
                fdb_blob_make(&blob, payload, sizeof(payload)),
                (fdb_time_t)(i + 1));
        uassert_int_equal(result, FDB_NO_ERR);
    }

    for (sector = 0; sector < 2; sector++)
    {
        uassert_int_equal(tkit_read((fdb_db_t)&test_rollover_fmt_tsdb,
                sector * sec_size, header, sizeof(header)), FDB_NO_ERR);
        tkit_tsl_sec_decode(header, 0, &info);
        uassert_true(info.hdr_ok);
        if (info.store == FDB_SECTOR_STORE_FULL)
        {
            target = sector * sec_size;
            full++;
        }
    }
    uassert_int_equal(full, 1);
    uassert_int_not_equal(target, TKIT_NONE);

    /* Only the target sector header fails; the erase and the index/log data
     * writes outside the header range still work. */
    faulted = tkit_fault_write_set((fdb_db_t)&test_rollover_fmt_tsdb,
            target, TKIT_TSL_SEC_HDR_SIZE);
    result = fdb_tsl_append_with_ts(&test_rollover_fmt_tsdb,
            fdb_blob_make(&blob, payload, sizeof(payload)),
            (fdb_time_t)(2 * per_sector + 1));
    tkit_fault_clear();

    if (faulted)
    {
        uassert_int_equal(result, FDB_WRITE_ERR);
    }
    else
    {
        /* File mode does not expose program-fault injection. */
        uassert_int_equal(result, FDB_NO_ERR);
    }

    uassert_int_equal(fdb_tsdb_deinit(&test_rollover_fmt_tsdb), FDB_NO_ERR);
    tkit_storage_done();
}

/*
 * If init has to repair invalid sector headers, a failed format_sector() must
 * fail fdb_tsdb_init(). Here sector 0 erase succeeds but its header program
 * fails; sector 1 is formatted normally. The init must not report success.
 */
#define TEST_TS_INIT_FMT_NAME  "fmtinit"
#define TEST_TS_INIT_FMT_DIR   "fmtinit"
#define TEST_TS_INIT_FMT_BLOB  64

static struct fdb_tsdb test_init_fmt_tsdb;
static struct tkit_storage test_init_fmt_storage;

static void test_fdb_github_issue_464_init(void)
{
    uint32_t sec_size = TEST_SECTOR_SIZE, db_size = sec_size * 2;
    fdb_err_t result;
    bool not_format = true;
    bool faulted;

    memset(&test_init_fmt_tsdb, 0, sizeof(test_init_fmt_tsdb));
    tkit_storage_init(&test_init_fmt_storage, TEST_TS_INIT_FMT_DIR,
            sec_size, db_size);
    uassert_true(tkit_storage_format(&test_init_fmt_storage));
    tkit_storage_apply(&test_init_fmt_storage,
            (fdb_db_t)&test_init_fmt_tsdb);

    /* First init (format disabled) binds the FAL partition to the database and
     * must fail because the freshly erased storage has invalid headers. */
    fdb_tsdb_control(&test_init_fmt_tsdb, FDB_TSDB_CTRL_SET_NOT_FORMAT,
            &not_format);
    uassert_int_equal(fdb_tsdb_init(&test_init_fmt_tsdb,
            TEST_TS_INIT_FMT_NAME, TEST_TS_INIT_FMT_DIR, get_time,
            TEST_TS_INIT_FMT_BLOB, NULL), FDB_READ_ERR);

    not_format = false;
    fdb_tsdb_control(&test_init_fmt_tsdb, FDB_TSDB_CTRL_SET_NOT_FORMAT,
            &not_format);
    faulted = tkit_fault_write_set((fdb_db_t)&test_init_fmt_tsdb, 0,
            TKIT_TSL_SEC_HDR_SIZE);
    if (!faulted)
    {
        /* File mode does not expose program-fault injection. */
        tkit_storage_done();
        return;
    }

    /* A freshly erased storage has invalid headers, so init must format both
     * sectors; sector 0 cannot program its header while the fault is active. */
    result = fdb_tsdb_init(&test_init_fmt_tsdb, TEST_TS_INIT_FMT_NAME,
            TEST_TS_INIT_FMT_DIR, get_time, TEST_TS_INIT_FMT_BLOB, NULL);
    tkit_fault_clear();

    uassert_int_equal(result, FDB_WRITE_ERR);
    uassert_true(!test_init_fmt_tsdb.parent.init_ok);
    if (test_init_fmt_tsdb.parent.init_ok)
    {
        (void)fdb_tsdb_deinit(&test_init_fmt_tsdb);
    }
    tkit_storage_done();
}

static void testcase(void)
{
    UTEST_UNIT_RUN(test_fdb_tsdb_init_ex);
    UTEST_UNIT_RUN(test_fdb_tsl_clean);
    UTEST_UNIT_RUN(test_fdb_tsl_append);
    UTEST_UNIT_RUN(test_fdb_tsl_iter);
    UTEST_UNIT_RUN(test_fdb_tsl_iter_by_time);
    UTEST_UNIT_RUN(test_fdb_tsl_query_count);
    UTEST_UNIT_RUN(test_fdb_tsl_set_status);
    UTEST_UNIT_RUN(test_fdb_tsl_clean);
    UTEST_UNIT_RUN(test_fdb_tsl_iter_by_time_1);
    UTEST_UNIT_RUN(test_fdb_tsdb_deinit);

    UTEST_UNIT_RUN(test_fdb_github_issue_249);
    UTEST_UNIT_RUN(test_fdb_github_issue_457);
    UTEST_UNIT_RUN(test_fdb_github_issue_291);
    UTEST_UNIT_RUN(test_fdb_github_issue_448);
    UTEST_UNIT_RUN(test_fdb_github_issue_464_roll);
    UTEST_UNIT_RUN(test_fdb_github_issue_464_init);
}

UTEST_TC_EXPORT(testcase, "packages.system.flashdb.tsdb", utest_tc_init, utest_tc_cleanup, 180);
#endif /* defined(RT_USING_UTEST) && defined(FDBTC_USING_TSDB) && defined(TC_USING_FDBTC_TSDB) */
