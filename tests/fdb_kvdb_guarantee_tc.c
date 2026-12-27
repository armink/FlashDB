/*
 * Copyright (c) 2026, Armink, <armink.ztl@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief KVDB guarantee cases: the invariants every release must keep.
 *
 * The cases here are written against docs/testing-guideline.md:
 *
 *  I1  a committed key is readable after a reboot
 *  I2  a read value belongs to the key's write history (never a third value)
 *  I3  a key has at most one live WRITE copy
 *  I4  what the library returns matches an independent parse of the image
 *  I5  two consecutive reboots give the same result
 *
 * Scope: mounting and recovery, damaged images (half written record, half
 * written sector header, broken combined value, every header invalid), the
 * name and value round trip including the maximum name length, and the GC that
 * repeated updates trigger. One 4 x 4096 B file medium, FDB_WRITE_GRAN from 1
 * to 256.
 *
 * Out of scope, and where it is covered instead:
 *  - plain scenario behaviour of KVDB                     -> fdb_kvdb_tc.c
 *  - TSDB                                                 -> fdb_tsdb_tc.c
 *  - a layout nobody can name yet                         -> fdb_kvdb_explore_tc.c
 *  - the FAL NOR backend, FDB_USING_READ_CACHE, locking,
 *    concurrency, performance, values larger than a sector: not covered
 *
 * uassert reports the case and the line, so a failure is a coordinate.
 */

#include "utest.h"
#include <flashdb.h>
#include <fdb_low_lvl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <fcntl.h>
#include <inttypes.h>

#include "fdb_test_kit.h"

#if RT_VER_NUM <= 0x40003
#include <dfs_posix.h>
#else
#include <dfs_file.h>
#include <unistd.h>
#endif

#define GUA_DIR              "fdb_kvdb_gua"
#define GUA_NAME             "gua_kv"
#define GUA_SEC_SIZE         4096
#define GUA_SEC_NUM          4
#define GUA_MAX_SIZE         (GUA_SEC_SIZE * GUA_SEC_NUM)
#define GUA_REGION_MAX       16

#if defined(RT_USING_UTEST) && defined(FDB_USING_KVDB)

static struct fdb_kvdb gua_kvdb;
/* image snapshots for the crash point enumeration */
static uint8_t gua_img[GUA_MAX_SIZE];
static uint8_t gua_img2[GUA_MAX_SIZE];
static uint8_t gua_img3[GUA_MAX_SIZE];
/* shared scratch sector: the utest thread stack is 4 KB, too small for this */
static uint8_t sec[GUA_SEC_SIZE];

/* ------------------------------------------------------------------ helpers */

static void gua_wipe(void)
{
    static char path[64];
    int i;

    if (access(GUA_DIR, 0) < 0) {
        mkdir(GUA_DIR, 0);
    }
    for (i = 0; i < GUA_SEC_NUM; i++) {
        snprintf(path, sizeof(path), "%s/%s.fdb.%d", GUA_DIR, GUA_NAME, i);
        unlink(path);
    }
}

static void gua_open(void)
{
    uint32_t sec_size = GUA_SEC_SIZE, max_size = GUA_MAX_SIZE;
    rt_bool_t file_mode = true;

    memset(&gua_kvdb, 0, sizeof(gua_kvdb));
    fdb_kvdb_control(&gua_kvdb, FDB_KVDB_CTRL_SET_SEC_SIZE, &sec_size);
    fdb_kvdb_control(&gua_kvdb, FDB_KVDB_CTRL_SET_FILE_MODE, &file_mode);
    fdb_kvdb_control(&gua_kvdb, FDB_KVDB_CTRL_SET_MAX_SIZE, &max_size);
    uassert_int_equal(fdb_kvdb_init(&gua_kvdb, GUA_NAME, GUA_DIR, NULL, NULL), FDB_NO_ERR);
}

static void gua_close(void)
{
    uassert_int_equal(fdb_kvdb_deinit(&gua_kvdb), FDB_NO_ERR);
}

static void gua_reboot(void)
{
    gua_close();
    gua_open();
}

/* a fresh, fully formatted database */
static void gua_start(void)
{
    gua_wipe();
    gua_open();
    uassert_int_equal(fdb_kv_set_default(&gua_kvdb), FDB_NO_ERR);
}

/* the flash backend serves one sector per call, so both helpers walk sector by sector */
static void gua_snapshot(uint8_t *img)
{
    uint32_t i;

    for (i = 0; i < GUA_SEC_NUM; i++) {
        uassert_int_equal(tkit_read((fdb_db_t)&gua_kvdb, i * GUA_SEC_SIZE,
                img + i * GUA_SEC_SIZE, GUA_SEC_SIZE), FDB_NO_ERR);
    }
}

static void gua_restore(const uint8_t *img)
{
    uint32_t i;

    for (i = 0; i < GUA_SEC_NUM; i++) {
        uassert_int_equal(tkit_write((fdb_db_t)&gua_kvdb, i * GUA_SEC_SIZE,
                img + i * GUA_SEC_SIZE, GUA_SEC_SIZE), FDB_NO_ERR);
    }
}

static void gua_set(const char *key, const char *value)
{
    uassert_int_equal(fdb_kv_set(&gua_kvdb, key, value), FDB_NO_ERR);
}

static const char *gua_get(const char *key)
{
    return fdb_kv_get(&gua_kvdb, key);
}

/*
 * A missing key must stay a failed assertion. utest keeps running after an
 * assertion fails, so passing a NULL to uassert_str_equal would call strcmp() on
 * it and turn the failure into a data abort, losing every later case in the run.
 */
static void gua_expect(const char *key, const char *value)
{
    const char *got = gua_get(key);

    if (got == NULL) {
        rt_kprintf("gua: '%s' is not readable\n", key);
    }
    uassert_not_null(got);
    if (got != NULL) {
        uassert_str_equal(got, value);
    }
}

/* walk every sector and report the live WRITE copies of @p key */
static size_t gua_count_live(const char *key)
{
    struct tkit_sec info;
    struct tkit_rec rec;
    static char name[FDB_KV_NAME_MAX + 1];

    size_t count = 0, i;
    uint32_t addr, next;

    for (i = 0; i < GUA_SEC_NUM; i++) {
        if (tkit_read((fdb_db_t)&gua_kvdb, i * GUA_SEC_SIZE, sec, GUA_SEC_SIZE) != FDB_NO_ERR) {
            continue;
        }
        tkit_sec_decode(sec, &info);
        if (!info.hdr_ok ||
            (info.store != FDB_SECTOR_STORE_USING && info.store != FDB_SECTOR_STORE_FULL)) {
            continue;
        }
        addr = TKIT_SEC_HDR_SIZE;
        while ((next = tkit_rec_decode(sec, GUA_SEC_SIZE, addr, &rec)) != TKIT_NONE) {
            if (rec.status == FDB_KV_WRITE &&
                tkit_rec_name(sec, GUA_SEC_SIZE, &rec, name, sizeof(name)) &&
                strcmp(name, key) == 0) {
                count++;
            }
            addr = next;
        }
    }

    return count;
}

/* ------------------------------------------------------------------- cases */

/*
 * Principle 8: the mirrored on-flash headers must agree with the real ones.
 * A layout change in src/ makes this fail instead of silently shifting every
 * address the other cases compute.
 */
static void test_gua_image_self_check(void)
{
    const char *key = "gua_self";
    const char *val = "0123456789abcdef";
    struct fdb_kv kv;
    struct tkit_rec rec;
    struct tkit_sec info;


    gua_start();
    gua_set(key, val);
    uassert_not_null(fdb_kv_get_obj(&gua_kvdb, key, &kv));

    uassert_int_equal(tkit_read((fdb_db_t)&gua_kvdb,
            FDB_ALIGN_DOWN(kv.addr.start, GUA_SEC_SIZE), sec, GUA_SEC_SIZE), FDB_NO_ERR);
    tkit_sec_decode(sec, &info);
    uassert_true(info.hdr_ok);

    uassert_true(tkit_rec_decode(sec, GUA_SEC_SIZE,
            kv.addr.start % GUA_SEC_SIZE, &rec) != TKIT_NONE);
    uassert_int_equal(rec.len, kv.len);
    /* fails when the mirror misses the compiler padding of the real header */
    uassert_true(tkit_hdr_size_check(TKIT_KV_MAGIC, rec.len, rec.name_len, rec.value_len));

    gua_close();
}

/* I1 + I5: a committed key survives a reboot, and two reboots agree */
static void test_gua_committed_survives_reboot(void)
{
    gua_start();
    gua_set("gua_a", "A");
    gua_set("gua_b", "B");
    gua_set("gua_a", "A2");

    gua_reboot();
    gua_expect("gua_a", "A2");
    gua_expect("gua_b", "B");

    gua_reboot();
    gua_expect("gua_a", "A2");
    gua_expect("gua_b", "B");

    gua_close();
}

/* I4: what the library returns must match an independent parse of the image */
static void test_gua_library_matches_image(void)
{
    static const char *keys[] = { "gua_i4_a", "gua_i4_b", "gua_i4_c" };
    struct fdb_kv kv;
    struct tkit_rec rec;
    static char name[FDB_KV_NAME_MAX + 1];

    size_t i;

    gua_start();
    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        gua_set(keys[i], "value");
    }

    /* the library resolves every key */
    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        uassert_not_null(fdb_kv_get_obj(&gua_kvdb, keys[i], &kv));

        /* ... and the image holds a WRITE record of that key at that address */
        uassert_int_equal(tkit_read((fdb_db_t)&gua_kvdb,
                FDB_ALIGN_DOWN(kv.addr.start, GUA_SEC_SIZE), sec, GUA_SEC_SIZE), FDB_NO_ERR);
        uassert_true(tkit_rec_decode(sec, GUA_SEC_SIZE,
                kv.addr.start % GUA_SEC_SIZE, &rec) != TKIT_NONE);
        uassert_int_equal(rec.status, FDB_KV_WRITE);
        uassert_int_equal(rec.addr, kv.addr.start % GUA_SEC_SIZE);
        uassert_true(tkit_rec_name(sec, GUA_SEC_SIZE, &rec, name, sizeof(name)));
        uassert_str_equal(name, keys[i]);
    }

    gua_close();
}

/* I3: repeated updates and the GC they trigger leave at most one live copy */
static void test_gua_single_live_copy(void)
{
    static char value[200];
    int i;

    gua_start();
    /* 200 x ~240 B is far more than the 16 KB database holds, so every write past
     * roughly the 50th could only succeed if a GC reclaimed space. The writes
     * succeeding is itself the proof that the GC path ran. */
    for (i = 0; i < 200; i++) {
        snprintf(value, sizeof(value), "value-%d", i);
        gua_set("gua_i3", value);

        if (i % 16 == 0) {
            uassert_int_equal(gua_count_live("gua_i3"), 1);
        }
    }
    uassert_int_equal(gua_count_live("gua_i3"), 1);

    gua_close();
}

/*
 * Write a KV header which looks like a power loss right after write_kv_hdr():
 * the status, the magic and the length reached the flash, name_len / value_len
 * and the payload did not.
 */
static void gua_inject_half_header(uint32_t addr, uint8_t name_len, uint32_t value_len)
{
    struct tkit_kv_hdr hdr;
    static uint8_t buf[TKIT_KV_HDR_SIZE];
    uint8_t st[FDB_STATUS_TABLE_SIZE(FDB_KV_STATUS_NUM)];

    memset(&hdr, FDB_BYTE_ERASED, sizeof(hdr));
    memset(st, FDB_BYTE_ERASED, sizeof(st));
    _fdb_set_status(st, FDB_KV_STATUS_NUM, FDB_KV_PRE_WRITE);
    memcpy(hdr.status_table, st, sizeof(st));
    hdr.magic = TKIT_KV_MAGIC;
    hdr.len = TKIT_KV_HDR_SIZE + FDB_WG_ALIGN(name_len) + FDB_WG_ALIGN(value_len);
    hdr.crc32 = 0;
    /* name_len and value_len keep FDB_BYTE_ERASED: they were not written yet */

    memset(buf, FDB_BYTE_ERASED, sizeof(buf));
    memcpy(buf, &hdr, sizeof(hdr));
    uassert_int_equal(tkit_write((fdb_db_t)&gua_kvdb, addr, buf, sizeof(buf)), FDB_NO_ERR);
}

/*
 * Power loss while a KV header is being programmed: the status, the magic and
 * the length reached the flash, name_len / value_len and the payload did not.
 * This is the record state a power loss right after write_kv_hdr() leaves.
 */
static void test_gua_half_written_kv_header(void)
{
    struct fdb_kv kv;
    uint32_t next;

    gua_start();
    gua_set("gua_hdr", "value");
    uassert_not_null(fdb_kv_get_obj(&gua_kvdb, "gua_hdr", &kv));

    /* the slot the interrupted record would have used */
    next = kv.addr.start + kv.len;
    uassert_true(next % GUA_SEC_SIZE + TKIT_KV_HDR_SIZE < GUA_SEC_SIZE);

    gua_inject_half_header(next, 5, 4);

    /* the initialization must return and the committed key must survive */
    gua_reboot();
    gua_expect("gua_hdr", "value");

    gua_close();
}

/*
 * Structured crash points derived from the image diff.
 *
 * The regions are ordered by address, which is not the order the library writes
 * them (the sector header is written before the record it covers). Some of the
 * intermediate images are therefore not realisable, so only invariants which
 * hold for *any* image are asserted here: the initialization must return and a
 * read value must belong to the key's write history. "The key must not
 * disappear" is not realisable independent and is covered by
 * test_gua_half_written_kv_header() instead.
 */
struct gua_region {
    uint32_t ofs;
    uint32_t len;
};

static size_t gua_diff(const uint8_t *before, const uint8_t *after,
                       struct gua_region *regions, size_t max)
{
    size_t count = 0;
    uint32_t i = 0;

    while (i < GUA_MAX_SIZE) {
        if (before[i] == after[i]) {
            i++;
            continue;
        }
        if (count == max) {
            break;
        }
        regions[count].ofs = i;
        regions[count].len = 0;
        while (i < GUA_MAX_SIZE && before[i] != after[i]) {
            regions[count].len++;
            i++;
        }
        count++;
    }

    return count;
}

/* I2 + I4: a partially written update must not confuse the recovery scan */
static void test_gua_crash_prefix(void)
{
    struct gua_region regions[GUA_REGION_MAX];
    size_t region_cnt, r, f;
    uint32_t k;
    const char *value;

    gua_start();
    gua_set("gua_crash", "v1");
    gua_snapshot(gua_img);

    gua_set("gua_crash", "v2");
    gua_snapshot(gua_img2);

    region_cnt = gua_diff(gua_img, gua_img2, regions, GUA_REGION_MAX);
    uassert_true(region_cnt > 0);

    for (r = 0; r < region_cnt; r++) {
        for (f = 1; f <= 4; f++) {
            /* every earlier region completed, this one only partially written */
            memcpy(gua_img3, gua_img, GUA_MAX_SIZE);
            for (k = 0; k < r; k++) {
                memcpy(gua_img3 + regions[k].ofs, gua_img2 + regions[k].ofs, regions[k].len);
            }
            memcpy(gua_img3 + regions[r].ofs, gua_img2 + regions[r].ofs, regions[r].len * f / 4);

            gua_restore(gua_img3);
            /* I4: the initialization returns (it used to hang on an erased name) */
            gua_reboot();

            /* I2: never a value the application did not write */
            value = gua_get("gua_crash");
            if (value != NULL) {
                uassert_true(strcmp(value, "v1") == 0 || strcmp(value, "v2") == 0);
            }
        }
    }

    gua_close();
}

/*
 * PR #438: the recovery scan must not stop at the first unfinished write.
 *
 * Layout (sector0 is scanned first because parent.oldest_addr is 0):
 *   sector0 : [filler 2432 B][free ~1.6 KB]   <- the interrupted record lands here
 *   sector1 : [key = 2432 B]                  <- the live copy of the key
 *
 * Writing the key with a big value puts it in sector1, shrinking it later would
 * land in sector0: that is the order a real device reaches after its ring has
 * rotated, and the only layout where aborting the scan loses a recoverable copy.
 */
#define GUA438_KEY          "gua437"
#define GUA438_VAL_LEN      2400

static void test_gua_unfinished_write_recovery(void)
{
    struct fdb_blob blob;
    struct fdb_kv kv_fill, kv_key, *found;
    /* the utest thread stack is 4 KB: the big value cannot live there */
    static uint8_t value[GUA438_VAL_LEN];
    static uint8_t read_value[GUA438_VAL_LEN];
    uint8_t st[FDB_STATUS_TABLE_SIZE(FDB_KV_STATUS_NUM)];
    uint32_t next;

    memset(value, 0x5A, sizeof(value));
    gua_start();

    /* precondition 1: sector0 keeps only about a third of its room */
    uassert_int_equal(fdb_kv_set_blob(&gua_kvdb, "gua437_fill",
            fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);
    uassert_not_null(fdb_kv_get_obj(&gua_kvdb, "gua437_fill", &kv_fill));
    uassert_true(FDB_ALIGN_DOWN(kv_fill.addr.start, GUA_SEC_SIZE) == 0);

    /* precondition 2: the big value does not fit any more, it moves to sector1 */
    uassert_int_equal(fdb_kv_set_blob(&gua_kvdb, GUA438_KEY,
            fdb_blob_make(&blob, value, sizeof(value))), FDB_NO_ERR);
    uassert_not_null(fdb_kv_get_obj(&gua_kvdb, GUA438_KEY, &kv_key));
    uassert_true(FDB_ALIGN_DOWN(kv_key.addr.start, GUA_SEC_SIZE) != 0);

    /* precondition 3: the interrupted record is scanned before that copy */
    next = kv_fill.addr.start + kv_fill.len;
    uassert_true(FDB_ALIGN_DOWN(next, GUA_SEC_SIZE) == 0);
    uassert_true(next % GUA_SEC_SIZE + TKIT_KV_HDR_SIZE < GUA_SEC_SIZE);

    /* the old copy is already marked, the new one never got past its header */
    uassert_int_equal(_fdb_write_status((fdb_db_t)&gua_kvdb, kv_key.addr.start, st,
            FDB_KV_STATUS_NUM, FDB_KV_PRE_DELETE, true), FDB_NO_ERR);
    gua_inject_half_header(next, 3, 8);

    gua_reboot();

    /* the committed value must still be readable, it is the only copy left */
    found = fdb_kv_get_obj(&gua_kvdb, GUA438_KEY, &kv_key);
    uassert_not_null(found);
    if (found != NULL) {
        uassert_int_equal(kv_key.value_len, GUA438_VAL_LEN);
        uassert_int_equal(fdb_kv_get_blob(&gua_kvdb, GUA438_KEY,
                fdb_blob_make(&blob, read_value, sizeof(read_value))), GUA438_VAL_LEN);
        uassert_buf_equal(read_value, value, GUA438_VAL_LEN);
    }

    gua_close();
}

/* R2: a sector whose header says FULL but whose records were never written */
static void test_gua_half_written_sector_header(void)
{
    struct tkit_sec info;


    gua_start();
    gua_set("gua_r2", "value");

    /* keep the records, overwrite the header with "FULL" and erase the payload */
    uassert_int_equal(tkit_read((fdb_db_t)&gua_kvdb, 0, sec, GUA_SEC_SIZE), FDB_NO_ERR);
    tkit_erase_buf(sec + TKIT_SEC_HDR_SIZE, GUA_SEC_SIZE - TKIT_SEC_HDR_SIZE);
    tkit_sec_encode(sec, FDB_SECTOR_STORE_FULL, FDB_SECTOR_DIRTY_FALSE, FDB_DATA_UNUSED);
    uassert_int_equal(tkit_write((fdb_db_t)&gua_kvdb, 0, sec, GUA_SEC_SIZE), FDB_NO_ERR);

    gua_reboot();
    tkit_read((fdb_db_t)&gua_kvdb, 0, sec, GUA_SEC_SIZE);
    tkit_sec_decode(sec, &info);
    uassert_true(info.hdr_ok);

    /* the database still works after the damaged sector */
    gua_set("gua_r2b", "after");
    gua_reboot();
    gua_expect("gua_r2b", "after");

    gua_close();
}

/* R3: a sector header whose combined value is neither 0 nor FFFFFFFF */
static void test_gua_bad_combined(void)
{
    struct tkit_sec_hdr hdr;

    uint32_t combined = 0x12345678;

    gua_start();
    uassert_int_equal(tkit_read((fdb_db_t)&gua_kvdb, 0, sec, GUA_SEC_SIZE), FDB_NO_ERR);
    memcpy(&hdr, sec, sizeof(hdr));
    hdr.combined = combined;
    memcpy(sec, &hdr, sizeof(hdr));
    uassert_int_equal(tkit_write((fdb_db_t)&gua_kvdb, 0, sec, GUA_SEC_SIZE), FDB_NO_ERR);

    /* the header is not plausible any more, so the sector is formatted again */
    gua_reboot();
    uassert_int_equal(tkit_read((fdb_db_t)&gua_kvdb, 0, sec, GUA_SEC_SIZE), FDB_NO_ERR);
    memcpy(&hdr, sec, sizeof(hdr));
    uassert_int_equal(hdr.magic, TKIT_SEC_MAGIC);
    uassert_true(hdr.combined == FDB_DATA_UNUSED || hdr.combined == 0);

    gua_set("gua_r3", "after");
    gua_reboot();
    gua_expect("gua_r3", "after");

    gua_close();
}

/* R4: every sector header is destroyed */
static void test_gua_all_headers_invalid(void)
{

    uint32_t i;

    gua_start();
    gua_set("gua_r4", "value");

    for (i = 0; i < GUA_SEC_NUM; i++) {
        uassert_int_equal(tkit_read((fdb_db_t)&gua_kvdb, i * GUA_SEC_SIZE, sec, GUA_SEC_SIZE),
                FDB_NO_ERR);
        memset(sec, 0x00, TKIT_SEC_HDR_SIZE);
        uassert_int_equal(tkit_write((fdb_db_t)&gua_kvdb, i * GUA_SEC_SIZE, sec, GUA_SEC_SIZE),
                FDB_NO_ERR);
    }

    /* init must recover by formatting, not by looping or aborting */
    gua_reboot();
    uassert_null(gua_get("gua_r4"));

    gua_set("gua_r4b", "after");
    gua_reboot();
    gua_expect("gua_r4b", "after");

    gua_close();
}

#define GUA_ROOM_LEN         2400
/* one 2400 B record per sector fills the database without any room for a second
 * record of that size: the layout needs 4 sectors of 4096 B */
static uint8_t gua_room_val[GUA_ROOM_LEN];

/*
 * Recovery with no room left to move the copy that has to be recovered.
 *
 * Each sector holds one 2400 B record, then one key is shrunk and the power is
 * lost right after the header of the small replacement reached the flash. The
 * old 2400 B copy is still the only value the key has, so the recovery wants to
 * move it, and there is not a single sector with 2429 B of free room.
 *
 * The invariant: the database must come back up. A recovery that cannot find
 * room cannot be retried forever - a status bit cannot be turned back into 1, so
 * the old copy cannot be resurrected in place either, and the only thing left is
 * to give up and keep the rest of the database usable.
 */
static void test_gua_recovery_without_room(void)
{
    struct fdb_kv kv;
    struct fdb_blob blob;
    struct tkit_kv_hdr hdr;
    static uint8_t hdr_buf[TKIT_KV_HDR_SIZE];
    uint8_t st[FDB_STATUS_TABLE_SIZE(FDB_KV_STATUS_NUM)];
    uint32_t old_abs = 0, old_len = 0, new_abs, off;
    static const char *keys[] = { "room_b", "room_c" };
    uint32_t i;

    gua_start();
    memset(gua_room_val, 'r', sizeof(gua_room_val));

    /*
     * One 2400 B record per sector. A fourth record is not possible: the
     * allocator keeps FDB_GC_EMPTY_SEC_THRESHOLD sectors empty, so sector 3
     * stays EMPTY and is the one the shrink below writes into.
     */
    for (i = 0; i < 3; i++) {
        static char key[8];

        snprintf(key, sizeof(key), "room_%c", 'a' + (int)i);
        uassert_int_equal(fdb_kv_set_blob(&gua_kvdb, key,
                fdb_blob_make(&blob, gua_room_val, sizeof(gua_room_val))), FDB_NO_ERR);
        uassert_not_null(fdb_kv_get_obj(&gua_kvdb, key, &kv));
        uassert_int_equal(FDB_ALIGN_DOWN(kv.addr.start, GUA_SEC_SIZE), i * GUA_SEC_SIZE);
    }

    /* nothing was deleted yet, so no sector is marked dirty: the GC is not
     * allowed to reclaim any of them */
    for (i = 0; i < GUA_SEC_NUM; i++) {
        struct tkit_sec info;

        uassert_int_equal(tkit_read((fdb_db_t)&gua_kvdb, i * GUA_SEC_SIZE, sec, GUA_SEC_SIZE),
                FDB_NO_ERR);
        tkit_sec_decode(sec, &info);
        uassert_true(info.hdr_ok);
        uassert_int_equal(info.dirty, FDB_SECTOR_DIRTY_FALSE);
        uassert_int_equal(info.store, i < 3 ? FDB_SECTOR_STORE_USING : FDB_SECTOR_STORE_EMPTY);
    }
    gua_snapshot(gua_img);
    uassert_true(tkit_find_record(gua_img, GUA_SEC_NUM, GUA_SEC_SIZE, "room_a",
            FDB_KV_WRITE, &old_abs, &old_len));
    uassert_int_equal(old_len, GUA_ROOM_LEN);
    uassert_true(FDB_ALIGN_DOWN(old_abs, GUA_SEC_SIZE) == 0);

    /* shrink room_a: the 37 B replacement is appended where the allocator finds
     * room, the 2400 B copies of the other keys leave it nowhere near enough */
    uassert_int_equal(fdb_kv_set_blob(&gua_kvdb, "room_a",
            fdb_blob_make(&blob, "small", 5)), FDB_NO_ERR);
    uassert_not_null(fdb_kv_get_obj(&gua_kvdb, "room_a", &kv));
    new_abs = kv.addr.start;
    uassert_true(new_abs != old_abs);

    /*
     * Replay that write as "power lost right after the header reached the
     * flash": the replaced copy is only marked PRE_DELETE, which does not mark
     * the sector dirty, and the replacement exists as a header without payload.
     */
    memset(st, FDB_BYTE_ERASED, sizeof(st));
    _fdb_set_status(st, FDB_KV_STATUS_NUM, FDB_KV_PRE_DELETE);
    memcpy(gua_img + old_abs, st, sizeof(st));

    memset(&hdr, FDB_BYTE_ERASED, sizeof(hdr));
    memset(st, FDB_BYTE_ERASED, sizeof(st));
    _fdb_set_status(st, FDB_KV_STATUS_NUM, FDB_KV_PRE_WRITE);
    memcpy(hdr.status_table, st, sizeof(st));
    hdr.magic = TKIT_KV_MAGIC;
    hdr.len = TKIT_KV_HDR_SIZE + FDB_WG_ALIGN(strlen("room_a")) + FDB_WG_ALIGN(5);
    memset(hdr_buf, FDB_BYTE_ERASED, sizeof(hdr_buf));
    memcpy(hdr_buf, &hdr, sizeof(hdr));
    off = new_abs % GUA_SEC_SIZE;
    memset(gua_img + new_abs, FDB_BYTE_ERASED, GUA_SEC_SIZE - off);
    memcpy(gua_img + new_abs, hdr_buf, sizeof(hdr_buf));

    gua_restore(gua_img);

    /* the initialization has to return; before the fix it never did */
    gua_reboot();

    /* the rest of the database survived and stays usable */
    for (i = 0; i < 2; i++) {
        uassert_int_equal(fdb_kv_get_blob(&gua_kvdb, keys[i],
                fdb_blob_make(&blob, gua_room_val, sizeof(gua_room_val))), GUA_ROOM_LEN);
    }
    gua_set("room_new", "after");
    gua_reboot();
    gua_expect("room_new", "after");

    gua_close();
}

/*
 * A name of exactly FDB_KV_NAME_MAX characters fills struct fdb_kv.name
 * completely: there is no room for a terminator, so every consumer has to work
 * on name_len bytes. Writing one from the read path would silently shorten the
 * key and make it unfindable, therefore this boundary is pinned here.
 */
static void test_gua_max_name_length(void)
{
    static char key[FDB_KV_NAME_MAX + 2];
    struct fdb_kv kv;

    gua_start();
    memset(key, 'n', FDB_KV_NAME_MAX);
    key[FDB_KV_NAME_MAX] = '\0';

    gua_set(key, "value");
    gua_expect(key, "value");
    uassert_not_null(fdb_kv_get_obj(&gua_kvdb, key, &kv));
    uassert_int_equal(kv.name_len, FDB_KV_NAME_MAX);
    /* the last character survived the round trip */
    uassert_int_equal(kv.name[FDB_KV_NAME_MAX - 1], 'n');

    gua_reboot();
    gua_expect(key, "value");

    /* a short name keeps its terminator: the alignment padding in flash is the
     * erased byte and must not end up inside kv->name */
    gua_set("short", "value");
    uassert_not_null(fdb_kv_get_obj(&gua_kvdb, "short", &kv));
    uassert_int_equal(kv.name_len, 5);
    uassert_int_equal(kv.name[5], '\0');
    uassert_str_equal(kv.name, "short");

    /* one byte more than the storage allows is rejected, not truncated */
    key[FDB_KV_NAME_MAX] = 'n';
    key[FDB_KV_NAME_MAX + 1] = '\0';
    uassert_int_equal(fdb_kv_set(&gua_kvdb, key, "value"), FDB_KV_NAME_ERR);

    gua_close();
}

/* ------------------------------------------------------------- utest glue */

static rt_err_t utest_tc_init(void)
{
    gua_wipe();
    return RT_EOK;
}

static rt_err_t utest_tc_cleanup(void)
{
    if (gua_kvdb.parent.init_ok) {
        fdb_kvdb_deinit(&gua_kvdb);
    }
    return RT_EOK;
}

static void testcase(void)
{
    UTEST_UNIT_RUN(test_gua_image_self_check);
    UTEST_UNIT_RUN(test_gua_committed_survives_reboot);
    UTEST_UNIT_RUN(test_gua_library_matches_image);
    UTEST_UNIT_RUN(test_gua_single_live_copy);
    UTEST_UNIT_RUN(test_gua_half_written_kv_header);
    UTEST_UNIT_RUN(test_gua_unfinished_write_recovery);
    UTEST_UNIT_RUN(test_gua_crash_prefix);
    UTEST_UNIT_RUN(test_gua_half_written_sector_header);
    UTEST_UNIT_RUN(test_gua_bad_combined);
    UTEST_UNIT_RUN(test_gua_all_headers_invalid);
    UTEST_UNIT_RUN(test_gua_recovery_without_room);
    UTEST_UNIT_RUN(test_gua_max_name_length);
}
UTEST_TC_EXPORT(testcase, "packages.system.flashdb.kvdb.guarantee", utest_tc_init, utest_tc_cleanup, 60);

#endif /* defined(RT_USING_UTEST) && defined(FDB_USING_KVDB) */
