/*
 * Copyright (c) 2026, Armink, <armink.ztl@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief TSDB guarantee cases: the invariants every release must keep.
 *
 * The cases here are written against docs/testing-guideline.md:
 *
 *  S1  a committed log is readable after a reboot with the same timestamp and payload
 *  S2  iteration returns the committed logs in time order, without a hole in the middle
 *  S3  when the database rolls over only a prefix of the oldest logs is dropped
 *  S4  an append that was interrupted is never reported as committed
 *  S5  what the library returns matches an independent parse of the image
 *
 * Scope: appending, iterating, rollover reclamation, an interrupted append, a
 * damaged sector header, the not-format init check. One 4 x 4096 B file medium,
 * variable size blobs, FDB_WRITE_GRAN from 1 to 256.
 *
 * Out of scope, and where it is covered instead:
 *  - plain scenario behaviour of TSDB                     -> fdb_tsdb_tc.c
 *  - KVDB                                                -> fdb_kvdb_tc.c
 *  - a layout nobody can name yet                        -> fdb_kvdb_explore_tc.c
 *  - FDB_TSDB_FIXED_BLOB_SIZE (the kit derives the log
 *    address from the entry position and cannot parse it yet),
 *    the FAL NOR backend, FDB_USING_READ_CACHE, locking,
 *    concurrency, performance, logs larger than db->max_len: not covered
 *
 * uassert reports the case and the line, so a failure is a coordinate.
 */

#include "utest.h"
#include <flashdb.h>
#include <fdb_low_lvl.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <inttypes.h>

#include "fdb_test_kit.h"

#if RT_VER_NUM <= 0x40003
#include <dfs_posix.h>
#else
#include <dfs_file.h>
#include <unistd.h>
#endif

#define GUA_DIR              "fdb_tsdb_gua"
#define GUA_NAME             "gua_ts"
/* the init-check-failure case needs its own files: a failed init leaves the
 * backend's file handles open, and an open file here cannot be unlinked.
 * The file backend truncates the database name to 8 characters (DB_NAME_MAX in
 * src/fdb_file.c), so both names below must stay within it */
#define GUA_NF_DIR           "fdb_tsdb_gua_nf"
#define GUA_NF_NAME          "gua_tsnf"
#define GUA_SEC_SIZE         4096
#define GUA_SEC_NUM          4
#define GUA_MAX_SIZE         (GUA_SEC_SIZE * GUA_SEC_NUM)
#define GUA_MAX_LEN          64
#define GUA_TIME_BASE        1000

/* one log, small enough that many of them fit in a sector at every granularity */
struct gua_log {
    uint32_t seq;
    uint32_t check;
};
#define GUA_LOG_SIZE         ((uint32_t)sizeof(struct gua_log))
#define GUA_LOG_SLOT         FDB_WG_ALIGN(GUA_LOG_SIZE)
/* records that fit in one sector, derived from the real header and index sizes */
#define GUA_TSL_CAP          ((GUA_SEC_SIZE - TKIT_TSL_SEC_HDR_SIZE) / (TKIT_TSL_IDX_SIZE + GUA_LOG_SLOT))

#if defined(RT_USING_UTEST) && defined(FDB_USING_TSDB) && !defined(FDB_TSDB_FIXED_BLOB_SIZE)

static struct fdb_tsdb gua_tsdb;
static uint8_t gua_img[GUA_MAX_SIZE];
static fdb_time_t gua_fake_time;

/* what one iteration pass observed */
struct gua_obs {
    uint32_t count;                                  /**< WRITE logs returned */
    uint32_t pending;                                /**< logs returned in another status */
    uint32_t first_seq;
    uint32_t last_seq;
    fdb_time_t first_time;
    fdb_time_t last_time;
    uint32_t last_log_addr;
    bool order_ok;                                   /**< timestamps strictly increase */
    bool chain_ok;                                   /**< seq grows by one, no hole */
    bool content_ok;                                 /**< the payload matches its own seq */
};

/* ------------------------------------------------------------------ helpers */

static fdb_time_t gua_get_time(void)
{
    return ++gua_fake_time;
}

static void gua_wipe_at(const char *dir, const char *name)
{
    static char path[64];
    int i;

    if (access(dir, 0) < 0) {
        mkdir(dir, 0);
    }
    for (i = 0; i < GUA_SEC_NUM; i++) {
        snprintf(path, sizeof(path), "%s/%s.fdb.%d", dir, name, i);
        unlink(path);
    }
}

static fdb_err_t gua_try_open_at(const char *dir, const char *name, bool not_format)
{
    uint32_t sec_size = GUA_SEC_SIZE, max_size = GUA_MAX_SIZE;
    rt_bool_t file_mode = true;

    memset(&gua_tsdb, 0, sizeof(gua_tsdb));
    fdb_tsdb_control(&gua_tsdb, FDB_TSDB_CTRL_SET_SEC_SIZE, &sec_size);
    fdb_tsdb_control(&gua_tsdb, FDB_TSDB_CTRL_SET_FILE_MODE, &file_mode);
    fdb_tsdb_control(&gua_tsdb, FDB_TSDB_CTRL_SET_MAX_SIZE, &max_size);
    fdb_tsdb_control(&gua_tsdb, FDB_TSDB_CTRL_SET_NOT_FORMAT, &not_format);

    return fdb_tsdb_init(&gua_tsdb, name, dir, gua_get_time, GUA_MAX_LEN, NULL);
}

static void gua_open(void)
{
    uassert_int_equal(gua_try_open_at(GUA_DIR, GUA_NAME, false), FDB_NO_ERR);
}

static void gua_close(void)
{
    uassert_int_equal(fdb_tsdb_deinit(&gua_tsdb), FDB_NO_ERR);
}

static void gua_reboot(void)
{
    gua_close();
    gua_open();
}

/* a fresh, fully formatted database */
static void gua_start(void)
{
    gua_wipe_at(GUA_DIR, GUA_NAME);
    gua_open();
    fdb_tsl_clean(&gua_tsdb);
    gua_fake_time = 0;
    uassert_true(GUA_TSL_CAP > 8);
}

/* the flash backend serves one sector per call, so both helpers walk sector by sector */
static void gua_snapshot(uint8_t *img)
{
    uint32_t i;

    for (i = 0; i < GUA_SEC_NUM; i++) {
        uassert_int_equal(tkit_read((fdb_db_t)&gua_tsdb, i * GUA_SEC_SIZE,
                img + i * GUA_SEC_SIZE, GUA_SEC_SIZE), FDB_NO_ERR);
    }
}

static void gua_restore(const uint8_t *img)
{
    uint32_t i;

    for (i = 0; i < GUA_SEC_NUM; i++) {
        uassert_int_equal(tkit_write((fdb_db_t)&gua_tsdb, i * GUA_SEC_SIZE,
                img + i * GUA_SEC_SIZE, GUA_SEC_SIZE), FDB_NO_ERR);
    }
}

static void gua_append(uint32_t seq)
{
    struct gua_log log;
    struct fdb_blob blob;

    log.seq = seq;
    log.check = ~seq;
    uassert_int_equal(fdb_tsl_append_with_ts(&gua_tsdb, fdb_blob_make(&blob, &log, sizeof(log)),
            GUA_TIME_BASE + seq), FDB_NO_ERR);
}

static bool gua_iter_cb(fdb_tsl_t tsl, void *arg)
{
    struct gua_obs *obs = arg;
    struct gua_log log;
    struct fdb_blob blob;
    size_t read_len;

    if (tsl->status != FDB_TSL_WRITE) {
        obs->pending++;
        return false;
    }

    memset(&log, 0, sizeof(log));
    if (tsl->log_len != GUA_LOG_SIZE) {
        obs->content_ok = false;
    } else {
        fdb_blob_make(&blob, &log, sizeof(log));
        read_len = fdb_blob_read((fdb_db_t)&gua_tsdb, fdb_tsl_to_blob(tsl, &blob));
        if (read_len != sizeof(log) || log.check != ~log.seq) {
            obs->content_ok = false;
        }
    }

    if (obs->count == 0) {
        obs->first_seq = log.seq;
        obs->first_time = tsl->time;
    } else {
        if (tsl->time <= obs->last_time) {
            obs->order_ok = false;
        }
        if (log.seq != obs->last_seq + 1) {
            obs->chain_ok = false;
        }
    }
    obs->count++;
    obs->last_seq = log.seq;
    obs->last_time = tsl->time;
    obs->last_log_addr = tsl->addr.log;

    return false;
}

/* one iteration pass over the whole database */
static void gua_observe(struct gua_obs *obs)
{
    memset(obs, 0, sizeof(*obs));
    obs->order_ok = true;
    obs->chain_ok = true;
    obs->content_ok = true;
    fdb_tsl_iter(&gua_tsdb, gua_iter_cb, obs);
}

/* committed and interrupted entries counted by parsing the image ourselves */
static uint32_t gua_image_count(uint32_t *pending)
{
    uint32_t i, committed, pend, sum = 0;

    *pending = 0;
    gua_snapshot(gua_img);
    for (i = 0; i < GUA_SEC_NUM; i++) {
        uassert_true(tkit_tsl_sec_count(gua_img, i * GUA_SEC_SIZE, GUA_SEC_SIZE, &committed, &pend));
        sum += committed;
        *pending += pend;
    }

    return sum;
}

/* find the committed entry carrying @p time, parsed from the image */
static bool gua_image_find_time(fdb_time_t time, struct tkit_tsl_tsl *out)
{
    uint32_t s, slot, addr;
    struct tkit_tsl_tsl tsl;
    struct tkit_tsl_sec sec;

    for (s = 0; s < GUA_SEC_NUM; s++) {
        tkit_tsl_sec_decode(gua_img, s * GUA_SEC_SIZE, &sec);
        if (!sec.hdr_ok) {
            continue;
        }
        addr = s * GUA_SEC_SIZE + TKIT_TSL_SEC_HDR_SIZE;
        for (slot = 0; slot < (GUA_SEC_SIZE - TKIT_TSL_SEC_HDR_SIZE) / TKIT_TSL_IDX_SIZE; slot++) {
            tkit_tsl_idx_decode(gua_img, addr, &tsl);
            if (tsl.status == FDB_TSL_UNUSED) {
                break;
            }
            if (tsl.status == FDB_TSL_WRITE && tsl.time == time) {
                *out = tsl;
                return true;
            }
            addr += TKIT_TSL_IDX_SIZE;
        }
    }

    return false;
}

/* overwrite the magic of a sector header with a value no release writes */
static void gua_break_magic(uint32_t sec_idx)
{
    uint8_t buf[FDB_WG_ALIGN(sizeof(uint32_t))];
    uint32_t bad = 0x12345678u;

    memset(buf, FDB_BYTE_ERASED, sizeof(buf));
    memcpy(buf, &bad, sizeof(bad));
    uassert_int_equal(tkit_write((fdb_db_t)&gua_tsdb, sec_idx * GUA_SEC_SIZE + FDB_STORE_STATUS_TABLE_SIZE,
            buf, sizeof(buf)), FDB_NO_ERR);
}

/* ------------------------------------------------------------------- cases */

/*
 * Principle 8: the mirrored TSDB headers must agree with the real ones. A layout
 * change in src/fdb_tsdb.c makes this fail instead of silently shifting every
 * address the other cases compute.
 */
static void test_gua_tsl_image_self_check(void)
{
    gua_start();
    gua_append(1);
    gua_snapshot(gua_img);

    /* a longer name would be truncated inside the file backend, and the wipe
     * helpers below would then remove files nobody uses */
    uassert_true(strlen(GUA_NAME) <= 8);
    uassert_true(strlen(GUA_NF_NAME) <= 8);

    uassert_true(tkit_tsl_hdr_size_check(gua_img, 0, GUA_SEC_SIZE,
            GUA_TIME_BASE + 1, GUA_LOG_SIZE));

    gua_close();
}

/* S1 + S2: a committed log survives a reboot, and the order has no hole */
static void test_gua_tsl_committed_survives_reboot(void)
{
    struct gua_obs obs;
    uint32_t n = GUA_TSL_CAP / 2, i, pending;

    gua_start();
    for (i = 1; i <= n; i++) {
        gua_append(i);
    }
    gua_observe(&obs);
    uassert_int_equal(obs.count, n);
    uassert_true(obs.chain_ok);
    uassert_true(obs.order_ok);
    uassert_true(obs.content_ok);

    gua_reboot();
    gua_observe(&obs);
    uassert_int_equal(obs.count, n);
    uassert_int_equal(obs.first_seq, 1);
    uassert_int_equal(obs.last_seq, n);
    uassert_true(obs.chain_ok);
    uassert_true(obs.order_ok);
    uassert_true(obs.content_ok);
    uassert_int_equal(gua_image_count(&pending), n);
    uassert_int_equal(pending, 0);

    gua_close();
}

/* S2 + S5: a database spanning several sectors agrees with the image */
static void test_gua_tsl_library_matches_image(void)
{
    struct gua_obs obs;
    struct tkit_tsl_tsl tsl;
    struct gua_log log;
    uint32_t n = GUA_TSL_CAP * 2 + GUA_TSL_CAP / 2, i, pending;

    gua_start();
    for (i = 1; i <= n; i++) {
        gua_append(i);
    }
    gua_reboot();
    gua_observe(&obs);

    uassert_int_equal(obs.count, n);
    uassert_int_equal(obs.first_seq, 1);
    uassert_int_equal(obs.last_seq, n);
    uassert_true(obs.chain_ok);
    uassert_true(obs.order_ok);
    uassert_true(obs.content_ok);

    /* the count and the coordinates of the newest log must match the image */
    uassert_int_equal(gua_image_count(&pending), n);
    uassert_int_equal(pending, 0);
    uassert_true(gua_image_find_time(obs.last_time, &tsl));
    uassert_int_equal(tsl.log_addr, obs.last_log_addr);
    uassert_int_equal(tsl.log_len, GUA_LOG_SIZE);
    memcpy(&log, gua_img + tsl.log_addr, sizeof(log));
    uassert_int_equal(log.seq, n);
    uassert_int_equal(log.check, ~(uint32_t)n);

    gua_close();
}

/* S3: rolling over drops a prefix of the oldest logs, never a hole in the middle */
static void test_gua_tsl_rollover_keeps_suffix(void)
{
    struct gua_obs obs;
    uint32_t total = GUA_SEC_NUM * GUA_TSL_CAP + GUA_TSL_CAP / 2 + 1, i, pending;

    gua_start();
    for (i = 1; i <= total; i++) {
        gua_append(i);
    }

    gua_observe(&obs);
    uassert_true(obs.count > 0);
    uassert_true(obs.count < total);
    uassert_int_equal(obs.last_seq, total);
    uassert_int_equal(obs.first_seq, total - obs.count + 1);
    uassert_true(obs.chain_ok);
    uassert_true(obs.order_ok);
    uassert_true(obs.content_ok);
    uassert_int_equal(gua_image_count(&pending), obs.count);
    uassert_int_equal(pending, 0);

    /* the reboot must not change what is visible */
    gua_reboot();
    {
        struct gua_obs again;

        gua_observe(&again);
        uassert_int_equal(again.count, obs.count);
        uassert_int_equal(again.first_seq, obs.first_seq);
        uassert_int_equal(again.last_seq, obs.last_seq);
        uassert_true(again.chain_ok);
        uassert_true(again.content_ok);
    }

    gua_close();
}

/* S4: an append interrupted before its status was committed is never visible as committed */
static void test_gua_tsl_half_written_append(void)
{
    struct tkit_tsl_idx idx;
    uint8_t raw[TKIT_TSL_IDX_SIZE];
    uint8_t data[GUA_LOG_SLOT];
    struct tkit_tsl_tsl prev;
    struct gua_obs obs;
    uint32_t committed, pending, idx_addr, log_addr, seq, i;

    gua_start();
    for (i = 1; i <= 5; i++) {
        gua_append(i);
    }

    gua_snapshot(gua_img);
    uassert_true(tkit_tsl_sec_count(gua_img, 0, GUA_SEC_SIZE, &committed, &pending));
    uassert_int_equal(committed, 5);

    /* stand where the next append would write, and leave it half done */
    idx_addr = TKIT_TSL_SEC_HDR_SIZE + committed * TKIT_TSL_IDX_SIZE;
    tkit_tsl_idx_decode(gua_img, idx_addr - TKIT_TSL_IDX_SIZE, &prev);
    log_addr = prev.log_addr - GUA_LOG_SLOT;

    memset(&idx, FDB_BYTE_ERASED, sizeof(idx));
    _fdb_set_status(idx.status_table, FDB_TSL_STATUS_NUM, FDB_TSL_PRE_WRITE);
    idx.time = GUA_TIME_BASE + committed + 1;
    idx.log_len = GUA_LOG_SIZE;
    idx.log_addr = log_addr;
    memset(raw, FDB_BYTE_ERASED, sizeof(raw));
    memcpy(raw, &idx, sizeof(idx));
    uassert_int_equal(tkit_write((fdb_db_t)&gua_tsdb, idx_addr, raw, sizeof(raw)), FDB_NO_ERR);

    /* the payload is only partly there, the rest is still erased */
    seq = committed + 1;
    memset(data, FDB_BYTE_ERASED, sizeof(data));
    memcpy(data, &seq, sizeof(seq));
    uassert_int_equal(tkit_write((fdb_db_t)&gua_tsdb, log_addr, data, sizeof(data)), FDB_NO_ERR);

    gua_reboot();
    gua_observe(&obs);
    uassert_int_equal(obs.count, 5);
    uassert_int_equal(obs.first_seq, 1);
    uassert_int_equal(obs.last_seq, 5);
    uassert_true(obs.pending > 0);
    uassert_true(obs.chain_ok);
    uassert_true(obs.order_ok);
    uassert_true(obs.content_ok);

    /* the database must still accept a new append after that */
    gua_append(9);
    gua_reboot();
    gua_observe(&obs);
    uassert_int_equal(obs.count, 6);
    uassert_int_equal(obs.last_seq, 9);
    uassert_true(obs.order_ok);
    uassert_true(obs.content_ok);

    gua_close();
}

/* a sector header that does not carry our magic is reformatted, it never bricks the database */
static void test_gua_tsl_sector_header_broken(void)
{
    struct gua_obs obs;
    uint32_t i;

    gua_start();
    for (i = 1; i <= 3; i++) {
        gua_append(i);
    }
    gua_break_magic(0);

    gua_reboot();
    gua_observe(&obs);
    uassert_int_equal(obs.count, 0);

    gua_append(4);
    gua_reboot();
    gua_observe(&obs);
    uassert_int_equal(obs.count, 1);
    uassert_int_equal(obs.first_seq, 4);
    uassert_true(obs.content_ok);

    gua_close();
}

/* the init check failure boundary: not formatable means init reports the error instead of erasing */
static void test_gua_tsl_init_check_failure(void)
{
    struct gua_obs obs;

    gua_wipe_at(GUA_NF_DIR, GUA_NF_NAME);
    uassert_int_equal(gua_try_open_at(GUA_NF_DIR, GUA_NF_NAME, false), FDB_NO_ERR);
    fdb_tsl_clean(&gua_tsdb);
    gua_append(1);
    gua_append(2);
    gua_append(3);
    gua_break_magic(0);
    gua_close();

    uassert_int_equal(gua_try_open_at(GUA_NF_DIR, GUA_NF_NAME, true), FDB_READ_ERR);

    /* a normal init is allowed to reformat, and the database works again */
    uassert_int_equal(gua_try_open_at(GUA_NF_DIR, GUA_NF_NAME, false), FDB_NO_ERR);
    gua_observe(&obs);
    uassert_int_equal(obs.count, 0);

    gua_append(4);
    uassert_int_equal(fdb_tsdb_deinit(&gua_tsdb), FDB_NO_ERR);
    uassert_int_equal(gua_try_open_at(GUA_NF_DIR, GUA_NF_NAME, false), FDB_NO_ERR);
    gua_observe(&obs);
    uassert_int_equal(obs.count, 1);
    uassert_int_equal(obs.first_seq, 4);

    gua_close();
}

/* a failed init must not keep the sector file open: an open file cannot be removed */
static void test_gua_tsl_init_failure_releases_file(void)
{
    static char path[64];

    gua_wipe_at(GUA_NF_DIR, GUA_NF_NAME);
    uassert_int_equal(gua_try_open_at(GUA_NF_DIR, GUA_NF_NAME, false), FDB_NO_ERR);
    fdb_tsl_clean(&gua_tsdb);
    gua_append(1);
    gua_break_magic(0);
    gua_close();

    uassert_int_equal(gua_try_open_at(GUA_NF_DIR, GUA_NF_NAME, true), FDB_READ_ERR);

    snprintf(path, sizeof(path), "%s/%s.fdb.%d", GUA_NF_DIR, GUA_NF_NAME, 0);
    uassert_int_equal(unlink(path), 0);
}

static void testcase(void)
{
    UTEST_UNIT_RUN(test_gua_tsl_image_self_check);
    UTEST_UNIT_RUN(test_gua_tsl_committed_survives_reboot);
    UTEST_UNIT_RUN(test_gua_tsl_library_matches_image);
    UTEST_UNIT_RUN(test_gua_tsl_rollover_keeps_suffix);
    UTEST_UNIT_RUN(test_gua_tsl_half_written_append);
    UTEST_UNIT_RUN(test_gua_tsl_sector_header_broken);
    UTEST_UNIT_RUN(test_gua_tsl_init_failure_releases_file);
    UTEST_UNIT_RUN(test_gua_tsl_init_check_failure);
}
UTEST_TC_EXPORT(testcase, "packages.system.flashdb.tsdb.guarantee", NULL, NULL, 60);

#endif /* defined(RT_USING_UTEST) && defined(FDB_USING_TSDB) && !defined(FDB_TSDB_FIXED_BLOB_SIZE) */
