/*
 * Copyright (c) 2026, Armink, <armink.ztl@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Reachable layout exploration for KVDB (breadth first search).
 *
 * The cases in fdb_kvdb_guarantee_tc.c are hand built: someone has to know
 * which layout triggers the defect. This suite turns that around. It walks the
 * layouts the public API can actually produce, classifies every one of them
 * from the flash image alone, and applies the recovery invariant to the ones
 * that matter. A layout nobody can reach is not worth a test case, and a layout
 * the library can reach must be covered by the invariant.
 *
 * The search is breadth first, so a layout that is found is found through a
 * shortest public API sequence and that sequence is the reproducible fixture.
 * The real library is the transition function - there is no model of the write
 * path in this file, only of the *observation* of the flash image.
 *
 * The invariant checked on every reachable layout: rewriting a key and losing
 * power before the new record is complete must leave the previous value
 * readable after the reboot. That is the property PR #437 violated.
 *
 * What this case does not cover: the scan direction in which the unfinished
 * record sits *before* the copy it replaces is only reached after the cursor
 * wraps, which is deeper than EXP_MAX_DEPTH. It is covered by the deterministic
 * test_gua_unfinished_write_recovery() in fdb_kvdb_guarantee_tc.c. The
 * new_first counter in the report says whether the search reached it, so the
 * gap stays visible instead of being assumed away.
 *
 * Budget: EXP_MAX_STATES layouts, EXP_MAX_DEPTH actions per layout,
 * EXP_MAX_CHECKS fault injections. The suite fails if the budget is too small
 * to reach a cross sector rewrite, so shrinking the search cannot silently
 * turn it into a no-op. The printed layout table is a prefix of the reachable
 * set; states_full=1 and depth_cut in the report say where it was cut, and the
 * budget is raised whenever a granularity fills it.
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

#define EXP_DIR              "fdb_kvdb_exp"
#define EXP_NAME             "exp_kv"
#define EXP_SEC_SIZE         4096
#define EXP_SEC_NUM          4
#define EXP_MAX_SIZE         (EXP_SEC_SIZE * EXP_SEC_NUM)

#define EXP_KEY_NUM          2
/* 2400 B does not fit next to another 2400 B record in one 4096 B sector,
 * so the second write of it has to move to the next sector */
#define EXP_LARGE_LEN        2400
#define EXP_SMALL_LEN        16

#define EXP_MAX_STATES       128
#define EXP_MAX_DEPTH        5
#define EXP_MAX_CHECKS       16

#if defined(RT_USING_UTEST) && defined(FDB_USING_KVDB)

enum {
    EXP_SET_LARGE = 0,
    EXP_SET_SMALL,
    EXP_DEL,
    EXP_ACT_TYPE_NUM
};

#define EXP_ACT_NUM          (EXP_ACT_TYPE_NUM * EXP_KEY_NUM)

/* the value pattern identifies the key, the length identifies the action */
static const char *exp_keys[EXP_KEY_NUM] = { "exp_a", "exp_b" };
static const char *exp_act_types[EXP_ACT_TYPE_NUM] = { "large", "small", "del" };

/*
 * What the search remembers about a layout. It must be coarse enough to keep
 * the search finite and fine enough to separate the layouts the write path
 * treats differently: which sectors hold data, which one is being garbage
 * collected and how much of each is used.
 */
struct exp_state {
    uint8_t store[EXP_SEC_NUM];
    uint8_t dirty[EXP_SEC_NUM];
    uint8_t used[EXP_SEC_NUM];          /* written bytes / 256 */
};

struct exp_node {
    struct exp_state st;
    uint8_t depth;
    uint8_t path[EXP_MAX_DEPTH];        /* encoded actions, replayable */
};

static struct fdb_kvdb exp_db;
static bool exp_opened;

/* the utest thread stack is 4 KB, every large buffer has to be static */
static uint8_t exp_img[EXP_MAX_SIZE];
static uint8_t exp_sec[EXP_SEC_SIZE];
static char exp_val[EXP_LARGE_LEN + 1];
static uint8_t exp_chk[EXP_LARGE_LEN + 1];
static struct exp_node exp_queue[EXP_MAX_STATES];
static uint32_t exp_node_num;
static uint32_t exp_checks;
static uint32_t exp_kept;
static uint32_t exp_danger;
static uint32_t exp_depth_cut;
static bool exp_truncated;
static bool exp_witnessed;

/* ------------------------------------------------------------------ helpers */

static void exp_wipe(void)
{
    static char path[64];
    int i;

    if (access(EXP_DIR, 0) < 0) {
        mkdir(EXP_DIR, 0);
    }
    for (i = 0; i < EXP_SEC_NUM; i++) {
        snprintf(path, sizeof(path), "%s/%s.fdb.%d", EXP_DIR, EXP_NAME, i);
        unlink(path);
    }
}

static void exp_open(void)
{
    uint32_t sec_size = EXP_SEC_SIZE, max_size = EXP_MAX_SIZE;
    rt_bool_t file_mode = true;

    memset(&exp_db, 0, sizeof(exp_db));
    fdb_kvdb_control(&exp_db, FDB_KVDB_CTRL_SET_SEC_SIZE, &sec_size);
    fdb_kvdb_control(&exp_db, FDB_KVDB_CTRL_SET_FILE_MODE, &file_mode);
    fdb_kvdb_control(&exp_db, FDB_KVDB_CTRL_SET_MAX_SIZE, &max_size);
    uassert_int_equal(fdb_kvdb_init(&exp_db, EXP_NAME, EXP_DIR, NULL, NULL), FDB_NO_ERR);
    exp_opened = true;
}

static void exp_close(void)
{
    if (exp_opened) {
        uassert_int_equal(fdb_kvdb_deinit(&exp_db), FDB_NO_ERR);
        exp_opened = false;
    }
}

static void exp_reboot(void)
{
    exp_close();
    exp_open();
}

/* a fresh, fully formatted database */
static void exp_format(void)
{
    exp_close();
    exp_wipe();
    /* init formats every sector of an empty image, no second format needed */
    exp_open();
}

/* the backend serves one sector per call, so both helpers walk sector by sector */
static void exp_snapshot(uint8_t *img)
{
    uint32_t i;

    for (i = 0; i < EXP_SEC_NUM; i++) {
        uassert_int_equal(tkit_read((fdb_db_t)&exp_db, i * EXP_SEC_SIZE,
                img + i * EXP_SEC_SIZE, EXP_SEC_SIZE), FDB_NO_ERR);
    }
}

static void exp_restore(const uint8_t *img)
{
    uint32_t i;

    for (i = 0; i < EXP_SEC_NUM; i++) {
        uassert_int_equal(tkit_write((fdb_db_t)&exp_db, i * EXP_SEC_SIZE,
                img + i * EXP_SEC_SIZE, EXP_SEC_SIZE), FDB_NO_ERR);
    }
}

static void exp_fill_value(int key, uint32_t len)
{
    memset(exp_val, 'a' + key, len);
    exp_val[len] = '\0';
}

/* one public API call; a rejected call just prunes that edge of the search */
static fdb_err_t exp_apply(uint8_t act)
{
    struct fdb_blob blob;
    int type = act / EXP_KEY_NUM, key = act % EXP_KEY_NUM;
    uint32_t len;

    if (type == EXP_DEL) {
        return fdb_kv_del(&exp_db, exp_keys[key]);
    }
    len = (type == EXP_SET_LARGE) ? EXP_LARGE_LEN : EXP_SMALL_LEN;
    exp_fill_value(key, len);
    /* a blob keeps the stored length equal to the written length, a string
     * value would add its terminator and make the length action dependent */
    return fdb_kv_set_blob(&exp_db, exp_keys[key], fdb_blob_make(&blob, exp_val, len));
}

static void exp_replay(const uint8_t *path, uint8_t depth)
{
    uint8_t i;

    exp_format();
    for (i = 0; i < depth; i++) {
        (void)exp_apply(path[i]);
    }
}

/* absolute address of the live copy of @p key, read sector by sector */
static bool exp_live_addr(int key, uint32_t *abs_out, uint32_t *len_out)
{
    static char name[FDB_KV_NAME_MAX + 1];
    uint32_t s, addr;
    static struct tkit_sec info;
    static struct tkit_rec rec;

    for (s = 0; s < EXP_SEC_NUM; s++) {
        uassert_int_equal(tkit_read((fdb_db_t)&exp_db, s * EXP_SEC_SIZE,
                exp_sec, EXP_SEC_SIZE), FDB_NO_ERR);
        tkit_sec_decode(exp_sec, &info);
        if (!info.hdr_ok) {
            continue;
        }
        addr = TKIT_SEC_HDR_SIZE;
        for (;;) {
            uint32_t next = tkit_rec_decode(exp_sec, EXP_SEC_SIZE, addr, &rec);

            if (next == TKIT_NONE) {
                break;
            }
            if (rec.status == FDB_KV_WRITE &&
                    tkit_rec_name(exp_sec, EXP_SEC_SIZE, &rec, name, sizeof(name)) &&
                    strcmp(name, exp_keys[key]) == 0) {
                if (abs_out != NULL) {
                    *abs_out = s * EXP_SEC_SIZE + rec.addr;
                }
                if (len_out != NULL) {
                    *len_out = rec.value_len;
                }
                return true;
            }
            addr = next;
        }
    }
    return false;
}

static void exp_classify(struct exp_state *st)
{
    uint32_t s, addr;
    static struct tkit_sec info;
    static struct tkit_rec rec;

    memset(st, 0, sizeof(*st));
    for (s = 0; s < EXP_SEC_NUM; s++) {
        uassert_int_equal(tkit_read((fdb_db_t)&exp_db, s * EXP_SEC_SIZE,
                exp_sec, EXP_SEC_SIZE), FDB_NO_ERR);
        tkit_sec_decode(exp_sec, &info);
        st->store[s] = (uint8_t)info.store;
        st->dirty[s] = (uint8_t)info.dirty;
        if (info.hdr_ok) {
            addr = TKIT_SEC_HDR_SIZE;
            for (;;) {
                uint32_t next = tkit_rec_decode(exp_sec, EXP_SEC_SIZE, addr, &rec);

                if (next == TKIT_NONE) {
                    break;
                }
                addr = next;
            }
        } else {
            addr = 0;
        }
        /* sectors are 4096 B, so this fits in a byte */
        st->used[s] = (uint8_t)(addr / 256);
    }
}

static bool exp_state_equal(const struct exp_state *a, const struct exp_state *b)
{
    return memcmp(a, b, sizeof(*a)) == 0;
}

/* a copy of @p key in @p img that carries @p status, with its absolute address */
static bool exp_find_copy(const uint8_t *img, int key, size_t status,
        uint32_t *abs_out, uint32_t *len_out)
{
    static char name[FDB_KV_NAME_MAX + 1];
    uint32_t s, addr;
    static struct tkit_sec info;
    static struct tkit_rec rec;

    for (s = 0; s < EXP_SEC_NUM; s++) {
        const uint8_t *sec = img + s * EXP_SEC_SIZE;

        tkit_sec_decode(sec, &info);
        if (!info.hdr_ok) {
            continue;
        }
        addr = TKIT_SEC_HDR_SIZE;
        for (;;) {
            uint32_t next = tkit_rec_decode(sec, EXP_SEC_SIZE, addr, &rec);

            if (next == TKIT_NONE) {
                break;
            }
            if (rec.status == status &&
                    tkit_rec_name(sec, EXP_SEC_SIZE, &rec, name, sizeof(name)) &&
                    strcmp(name, exp_keys[key]) == 0) {
                if (abs_out != NULL) {
                    *abs_out = s * EXP_SEC_SIZE + rec.addr;
                }
                if (len_out != NULL) {
                    *len_out = rec.value_len;
                }
                return true;
            }
            addr = next;
        }
    }
    return false;
}

/* ------------------------------------------------------------------- checks */

/*
 * Turn the successor image of a rewrite into "the rewrite was cut short": the
 * old copy still holds the value but is marked PRE_DELETE, the new slot holds a
 * header whose payload never reached the flash. Then reboot and read.
 *
 * @param old_abs absolute address of the copy that is being replaced
 * @param old_len length of that copy, i.e. the value that must survive
 * @param new_abs absolute address the replacement was written to
 * @param new_len length of the replacement value
 */
static bool exp_interrupt_check(int key, uint32_t old_abs, uint32_t old_len,
        uint32_t new_abs, uint32_t new_len)
{
    static uint8_t st[FDB_STATUS_TABLE_SIZE(FDB_KV_STATUS_NUM)];
    static struct tkit_kv_hdr hdr;
    static uint8_t hdr_buf[TKIT_KV_HDR_SIZE];
    uint32_t off, name_len = (uint32_t)strlen(exp_keys[key]);
    uint8_t *sec_new;
    static struct fdb_kv kv;
    static struct fdb_blob blob;

    exp_checks++;
    if (new_abs < old_abs) {
        exp_danger++;
    }
    rt_kprintf("exp: check %" PRIu32 " key=%s old=0x%08" PRIx32 " new=0x%08" PRIx32 " dir=%s\n",
            exp_checks, exp_keys[key], old_abs, new_abs, new_abs < old_abs ? "new-first" : "new-last");

    /* the copy that is being replaced keeps its value, only the status moved */
    memset(st, FDB_BYTE_ERASED, sizeof(st));
    _fdb_set_status(st, FDB_KV_STATUS_NUM, FDB_KV_PRE_DELETE);
    memcpy(exp_img + old_abs, st, sizeof(st));

    /* the replacement slot: status, magic and length reached the flash only */
    memset(&hdr, FDB_BYTE_ERASED, sizeof(hdr));
    memset(st, FDB_BYTE_ERASED, sizeof(st));
    _fdb_set_status(st, FDB_KV_STATUS_NUM, FDB_KV_PRE_WRITE);
    memcpy(hdr.status_table, st, sizeof(st));
    hdr.magic = TKIT_KV_MAGIC;
    hdr.len = TKIT_KV_HDR_SIZE + FDB_WG_ALIGN(name_len) + FDB_WG_ALIGN(new_len);
    hdr.crc32 = 0;
    memset(hdr_buf, FDB_BYTE_ERASED, sizeof(hdr_buf));
    memcpy(hdr_buf, &hdr, sizeof(hdr));

    sec_new = exp_img + (new_abs / EXP_SEC_SIZE) * EXP_SEC_SIZE;
    off = new_abs % EXP_SEC_SIZE;
    memset(sec_new + off, FDB_BYTE_ERASED, EXP_SEC_SIZE - off);
    memcpy(sec_new + off, hdr_buf, sizeof(hdr_buf));

    exp_restore(exp_img);
    exp_reboot();

    /* the interrupted write must not be able to hide the committed value */
    if (fdb_kv_get_obj(&exp_db, exp_keys[key], &kv) == NULL) {
        rt_kprintf("exp: check %" PRIu32 " lost the key\n", exp_checks);
        return false;
    }
    if (fdb_kv_get_blob(&exp_db, exp_keys[key],
            fdb_blob_make(&blob, exp_chk, sizeof(exp_chk))) != old_len) {
        rt_kprintf("exp: check %" PRIu32 " lost the value\n", exp_checks);
        return false;
    }
    exp_fill_value(key, old_len);
    if (memcmp(exp_chk, exp_val, old_len) != 0) {
        rt_kprintf("exp: check %" PRIu32 " restored garbage\n", exp_checks);
        return false;
    }
    rt_kprintf("exp: check %" PRIu32 " ok\n", exp_checks);
    return true;
}

/* -------------------------------------------------------------------- cases */

/* the replayable action sequence of a layout, for a human to read */
static void exp_path_str(const struct exp_node *node, char *out, size_t out_size)
{
    size_t len = 0;
    uint32_t i;

    out[0] = '\0';
    for (i = 0; i < node->depth && len + 1 < out_size; i++) {
        len += snprintf(out + len, out_size - len, "%s%s:%s", i ? " " : "",
                exp_keys[node->path[i] % EXP_KEY_NUM],
                exp_act_types[node->path[i] / EXP_KEY_NUM]);
    }
}

/*
 * Print what the search actually walked. The table is the reviewable artefact:
 * a layout that is missing from it is a layout nobody checked, and the path
 * column is the fixture that reproduces it.
 */
static void exp_dump_layouts(void)
{
    static char path[96];
    uint32_t i;

    rt_kprintf("exp: layout table, %" PRIu32 " layouts, budget %d states / %d depth\n",
            exp_node_num, EXP_MAX_STATES, EXP_MAX_DEPTH);
    for (i = 0; i < exp_node_num; i++) {
        const struct exp_state *st = &exp_queue[i].st;

        exp_path_str(&exp_queue[i], path, sizeof(path));
        rt_kprintf("exp:  [%02" PRIu32 "] d=%u store=%u,%u,%u,%u dirty=%u,%u,%u,%u used256=%u,%u,%u,%u %s\n",
                i, exp_queue[i].depth,
                st->store[0], st->store[1], st->store[2], st->store[3],
                st->dirty[0], st->dirty[1], st->dirty[2], st->dirty[3],
                st->used[0], st->used[1], st->used[2], st->used[3], path);
    }
}

/*
 * Breadth first over the layouts the public API can produce. Every edge that
 * replaces a copy across a sector boundary is a candidate for the interrupted
 * write, and the invariant is checked on it.
 */
static void test_exp_reachable_layouts(void)
{
    uint32_t head, tail;

    exp_format();
    exp_classify(&exp_queue[0].st);
    exp_queue[0].depth = 0;
    exp_node_num = 1;
    head = 0;
    tail = 1;

    while (head < tail) {
        struct exp_node cur = exp_queue[head];
        uint8_t act;

        head++;

        if (cur.depth >= EXP_MAX_DEPTH) {
            exp_depth_cut++;
            continue;
        }

        for (act = 0; act < EXP_ACT_NUM; act++) {
            int type = act / EXP_KEY_NUM, key = act % EXP_KEY_NUM;
            uint32_t old_abs = 0, old_len = 0, new_abs = 0;
            bool have_old, have_new;
            struct exp_state next;
            fdb_err_t err;

            exp_replay(cur.path, cur.depth);

            err = exp_apply(act);
            if (err != FDB_NO_ERR) {
                continue;
            }
            exp_classify(&next);
            have_new = exp_live_addr(key, &new_abs, NULL);

            /* remember the layout once, the path is the fixture */
            if (tail < EXP_MAX_STATES) {
                uint32_t i;
                bool known = false;

                for (i = 0; i < tail; i++) {
                    if (exp_state_equal(&exp_queue[i].st, &next)) {
                        known = true;
                        break;
                    }
                }
                if (!known) {
                    exp_queue[tail].st = next;
                    exp_queue[tail].depth = (uint8_t)(cur.depth + 1);
                    memcpy(exp_queue[tail].path, cur.path, cur.depth);
                    exp_queue[tail].path[cur.depth] = act;
                    tail++;
                    exp_node_num++;
                }
            } else {
                exp_truncated = true;
            }

            if (type == EXP_DEL || !have_new || exp_checks >= EXP_MAX_CHECKS) {
                continue;
            }

            exp_snapshot(exp_img);
            /*
             * The copy the write replaced is the one the write marked DELETED.
             * If it is not there any more the write reorganised the sectors, so
             * there is nothing to interrupt and the layout is skipped.
             */
            have_old = exp_find_copy(exp_img, key, FDB_KV_DELETED, &old_abs, &old_len);
            /*
             * A replacement that leaves the sector of the copy it replaces is
             * the layout the interrupted write can hide a value in. The old
             * copy is kept small on purpose: a record that cannot be moved for
             * lack of room is a different defect, and this case is about the
             * scan order.
             */
            if (!have_old || old_len > EXP_SMALL_LEN ||
                    new_abs / EXP_SEC_SIZE == old_abs / EXP_SEC_SIZE) {
                continue;
            }

            if (exp_interrupt_check(key, old_abs, old_len, new_abs,
                        type == EXP_SET_LARGE ? EXP_LARGE_LEN : EXP_SMALL_LEN)) {
                exp_kept++;
            } else {
                uassert_true(false);
            }
            exp_witnessed = true;
        }
    }

    rt_kprintf("exp: layouts=%" PRIu32 " checks=%" PRIu32 " kept=%" PRIu32 " new_first=%" PRIu32 "\n",
            exp_node_num, exp_checks, exp_kept, exp_danger);
    rt_kprintf("exp: depth_cut=%" PRIu32 " states_full=%d\n", exp_depth_cut, exp_truncated);
    exp_dump_layouts();

    /*
     * The budget must be large enough to reach what the case is about. The table
     * itself is a budgeted prefix of the reachable layouts, so a full table is
     * reported (states_full=1) rather than failed: what matters is that an edge
     * was witnessed and the invariant was applied to it.
     */
    uassert_true(exp_node_num > EXP_KEY_NUM);
    uassert_true(exp_witnessed);
    uassert_true(exp_kept > 0);
}

static rt_err_t utest_tc_init(void)
{
    exp_wipe();
    return RT_EOK;
}

static rt_err_t utest_tc_cleanup(void)
{
    exp_close();
    exp_wipe();
    return RT_EOK;
}

static void testcase(void)
{
    UTEST_UNIT_RUN(test_exp_reachable_layouts);
}
UTEST_TC_EXPORT(testcase, "packages.system.flashdb.kvdb.explore", utest_tc_init, utest_tc_cleanup, 180);

#endif /* defined(RT_USING_UTEST) && defined(FDB_USING_KVDB) */

