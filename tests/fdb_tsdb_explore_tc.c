/*
 * Copyright (c) 2026, Armink, <armink.ztl@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Reachable layout exploration for TSDB (breadth first search).
 *
 * The cases in fdb_tsdb_guarantee_tc.c are hand built: someone has to know which
 * layout triggers the defect. This suite turns that around. It walks the layouts
 * the public API can actually produce, classifies every one of them from the
 * flash image alone, and applies the recovery invariant to the ones that matter.
 *
 * The real library is the transition function - there is no model of the write
 * path in this file, only of the *observation* of the flash image.
 *
 * Why the actions are sized the way they are: a TSDB sector holds hundreds of
 * small records, so a search over single appends would need a depth of hundreds
 * to reach a rollover, which no budget can pay for. One action therefore appends
 * a record that fills almost a whole sector, and rollover is only a handful of
 * actions away. The other two actions keep a mid sized and a small record in the
 * search, so a sector that is partially full is reachable as well.
 *
 * The invariants checked on every reachable layout:
 *
 *  T1  iteration returns the committed records in timestamp order
 *  T2  their sequence numbers are contiguous, no record is missing in the middle
 *  T3  every payload matches its own sequence number
 *  T4  the count equals an independent parse of the image
 *
 * and, on the layouts where another record still fits, an append is interrupted
 * after its index was marked PRE_WRITE and half of its payload was written:
 *
 *  T5  the interrupted record never becomes visible, and no committed record is lost
 *
 * Budget: EXP_MAX_STATES layouts, EXP_MAX_DEPTH actions per layout,
 * EXP_MAX_CHECKS fault injections. The printed layout table is a prefix of the
 * reachable set; states_full=1 and depth_cut in the report say where it was cut.
 *
 * Out of scope: FDB_TSDB_FIXED_BLOB_SIZE (the kit cannot derive the log address
 * there), the FAL NOR backend, FDB_USING_READ_CACHE, locking, concurrency,
 * performance, and a crash in the middle of the sector status bookkeeping, which
 * fdb_tsdb_guarantee_tc.c covers deterministically.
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

#define EXP_DIR              "fdb_tsdb_exp"
#define EXP_NAME             "exp_ts"
#define EXP_SEC_SIZE         4096
#define EXP_SEC_NUM          4
#define EXP_MAX_SIZE         (EXP_SEC_SIZE * EXP_SEC_NUM)

#define EXP_HDR              TKIT_TSL_SEC_HDR_SIZE
#define EXP_IDX              TKIT_TSL_IDX_SIZE
/* one record of this size fills a whole sector, so rollover is a few actions away */
#define EXP_BIG              FDB_WG_ALIGN_DOWN(EXP_SEC_SIZE - EXP_HDR - EXP_IDX)
#define EXP_MID              FDB_WG_ALIGN_DOWN(EXP_BIG / 3)
#define EXP_SMALL            FDB_WG_ALIGN(16)
#define EXP_MAX_LEN          EXP_BIG

#define EXP_MAX_STATES       64
#define EXP_MAX_DEPTH        6
#define EXP_MAX_CHECKS       12

#if defined(RT_USING_UTEST) && defined(FDB_USING_TSDB) && !defined(FDB_TSDB_FIXED_BLOB_SIZE)

enum {
    EXP_APPEND_BIG = 0,
    EXP_APPEND_MID,
    EXP_APPEND_SMALL,
    EXP_ACT_NUM
};

static const char *exp_act_name[EXP_ACT_NUM] = { "big", "mid", "small" };

/*
 * What the search remembers about a layout. It must be coarse enough to keep the
 * search finite and fine enough to separate the layouts the write path treats
 * differently: the store status decides whether a sector is still appended to,
 * the two end node statuses decide what an interrupted sector close looks like,
 * and the two usage figures separate "has room" from "is about to roll over".
 */
struct exp_state {
    uint8_t store[EXP_SEC_NUM];
    uint8_t end0[EXP_SEC_NUM];
    uint8_t end1[EXP_SEC_NUM];
    uint8_t idx[EXP_SEC_NUM];           /* index bytes in use / 16 */
    uint8_t data[EXP_SEC_NUM];          /* log bytes in use / 256 */
};

struct exp_node {
    struct exp_state st;
    uint8_t depth;
    uint8_t path[EXP_MAX_DEPTH];        /* encoded actions, replayable */
};

/* what one iteration pass observed */
struct exp_obs {
    uint32_t count;
    uint32_t pending;
    uint32_t last_seq;
    fdb_time_t last_time;
    bool order_ok;
    bool chain_ok;
    bool content_ok;
};

static struct fdb_tsdb exp_db;
static bool exp_opened;
/* the utest thread stack is 4 KB, every large buffer has to be static */
static uint8_t exp_img[EXP_MAX_SIZE];
static uint8_t exp_buf[EXP_BIG];
static uint8_t exp_chk[EXP_BIG];
static struct exp_node exp_queue[EXP_MAX_STATES];
static fdb_time_t exp_time;
static uint32_t exp_seq;
static uint32_t exp_node_num;
static uint32_t exp_checks;
static uint32_t exp_kept;
static uint32_t exp_depth_cut;
static bool exp_truncated;
static bool exp_witnessed;

/* ------------------------------------------------------------------ helpers */

static fdb_time_t exp_get_time(void)
{
    return ++exp_time;
}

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
    fdb_tsdb_control(&exp_db, FDB_TSDB_CTRL_SET_SEC_SIZE, &sec_size);
    fdb_tsdb_control(&exp_db, FDB_TSDB_CTRL_SET_FILE_MODE, &file_mode);
    fdb_tsdb_control(&exp_db, FDB_TSDB_CTRL_SET_MAX_SIZE, &max_size);
    uassert_int_equal(fdb_tsdb_init(&exp_db, EXP_NAME, EXP_DIR, exp_get_time, EXP_MAX_LEN, NULL),
            FDB_NO_ERR);
    exp_opened = true;
}

/*
 * Every replay reopens the database, and a file mode database holds one handle
 * per sector. Reopening without closing first would leak them until DFS runs out
 * of descriptors and the next open fails for a reason that has nothing to do
 * with the layout under test.
 */
static void exp_close(void)
{
    if (exp_opened) {
        uassert_int_equal(fdb_tsdb_deinit(&exp_db), FDB_NO_ERR);
        exp_opened = false;
    }
}

/*
 * A fresh, fully formatted database with an empty clock.
 *
 * It formats in place instead of removing the files: the search replays hundreds
 * of times, and every create/unlink pair churns the FAT of the shared sd.bin,
 * which slows down every suite that runs after this one in the same boot.
 */
static void exp_format(void)
{
    exp_close();
    exp_open();
    fdb_tsl_clean(&exp_db);
    exp_time = 0;
    exp_seq = 0;
}

static void exp_snapshot(uint8_t *img)
{
    uint32_t i;

    for (i = 0; i < EXP_SEC_NUM; i++) {
        uassert_int_equal(tkit_read((fdb_db_t)&exp_db, i * EXP_SEC_SIZE,
                img + i * EXP_SEC_SIZE, EXP_SEC_SIZE), FDB_NO_ERR);
    }
}

/* the payload carries its own sequence number, so a mixed up record is visible */
static void exp_fill(uint32_t size, uint32_t seq)
{
    uint32_t check = ~seq;

    memset(exp_buf, 0x5A, size);
    if (size >= 2 * sizeof(uint32_t)) {
        memcpy(exp_buf, &seq, sizeof(seq));
        memcpy(exp_buf + sizeof(seq), &check, sizeof(check));
    }
}

static fdb_err_t exp_append(uint32_t size)
{
    struct fdb_blob blob;
    uint32_t seq = ++exp_seq;

    exp_fill(size, seq);

    return fdb_tsl_append_with_ts(&exp_db, fdb_blob_make(&blob, exp_buf, size), ++exp_time);
}

static fdb_err_t exp_apply(uint8_t act)
{
    if (act == EXP_APPEND_BIG) {
        return exp_append(EXP_BIG);
    } else if (act == EXP_APPEND_MID) {
        return exp_append(EXP_MID);
    }
    return exp_append(EXP_SMALL);
}

static bool exp_iter_cb(fdb_tsl_t tsl, void *arg)
{
    struct exp_obs *obs = arg;
    struct fdb_blob blob;
    uint32_t seq = 0, check = 0;
    size_t read_len;

    if (tsl->status != FDB_TSL_WRITE) {
        obs->pending++;
        return false;
    }

    if (tsl->log_len >= 2 * sizeof(uint32_t)) {
        fdb_blob_make(&blob, exp_chk, tsl->log_len);
        read_len = fdb_blob_read((fdb_db_t)&exp_db, fdb_tsl_to_blob(tsl, &blob));
        if (read_len != tsl->log_len) {
            obs->content_ok = false;
        } else {
            memcpy(&seq, exp_chk, sizeof(seq));
            memcpy(&check, exp_chk + sizeof(seq), sizeof(check));
            if (check != ~seq) {
                obs->content_ok = false;
            }
        }
    }

    if (obs->count > 0) {
        if (tsl->time <= obs->last_time) {
            obs->order_ok = false;
        }
        if (seq != obs->last_seq + 1) {
            obs->chain_ok = false;
        }
    }
    obs->count++;
    obs->last_seq = seq;
    obs->last_time = tsl->time;

    return false;
}

static void exp_observe(struct exp_obs *obs)
{
    memset(obs, 0, sizeof(*obs));
    obs->order_ok = true;
    obs->chain_ok = true;
    obs->content_ok = true;
    fdb_tsl_iter(&exp_db, exp_iter_cb, obs);
}

/* committed records counted by parsing the image ourselves */
static uint32_t exp_image_count(uint32_t *pending)
{
    uint32_t s, committed, pend, sum = 0;
    struct tkit_tsl_usage usage;

    *pending = 0;
    exp_snapshot(exp_img);
    for (s = 0; s < EXP_SEC_NUM; s++) {
        if (!tkit_tsl_sec_usage(exp_img, s * EXP_SEC_SIZE, EXP_SEC_SIZE, &usage)) {
            continue;
        }
        sum += usage.committed;
        *pending += usage.pending;
    }

    return sum;
}

static void exp_classify(struct exp_state *st)
{
    uint32_t s;
    struct tkit_tsl_sec sec;
    struct tkit_tsl_usage usage;

    exp_snapshot(exp_img);
    memset(st, 0, sizeof(*st));
    for (s = 0; s < EXP_SEC_NUM; s++) {
        tkit_tsl_sec_decode(exp_img, s * EXP_SEC_SIZE, &sec);
        tkit_tsl_sec_usage(exp_img, s * EXP_SEC_SIZE, EXP_SEC_SIZE, &usage);
        st->store[s] = sec.hdr_ok ? (uint8_t)sec.store : 0xFF;
        st->end0[s] = (uint8_t)sec.end_status[0];
        st->end1[s] = (uint8_t)sec.end_status[1];
        st->idx[s] = (uint8_t)(usage.used_idx / 16);
        st->data[s] = (uint8_t)(usage.used_data / 256);
    }
}

static bool exp_state_equal(const struct exp_state *a, const struct exp_state *b)
{
    return memcmp(a, b, sizeof(*a)) == 0;
}

static void exp_replay(const uint8_t *path, uint8_t depth)
{
    uint8_t i;

    exp_format();
    for (i = 0; i < depth; i++) {
        uassert_int_equal(exp_apply(path[i]), FDB_NO_ERR);
    }
}

/*
 * Interrupt one append in the sector being appended to, reboot, and require the
 * invariants above to hold: the half written record must stay invisible and no
 * committed record may be lost.
 */
static bool exp_interrupt_check(uint32_t committed)
{
    struct tkit_tsl_idx idx;
    uint8_t raw[TKIT_TSL_IDX_SIZE];
    struct exp_obs obs;
    uint32_t idx_addr = exp_db.cur_sec.empty_idx;
    uint32_t log_addr = exp_db.cur_sec.empty_data - FDB_WG_ALIGN(EXP_SMALL);

    memset(&idx, FDB_BYTE_ERASED, sizeof(idx));
    _fdb_set_status(idx.status_table, FDB_TSL_STATUS_NUM, FDB_TSL_PRE_WRITE);
    idx.time = ++exp_time;
    idx.log_len = EXP_SMALL;
    idx.log_addr = log_addr;
    memset(raw, FDB_BYTE_ERASED, sizeof(raw));
    memcpy(raw, &idx, sizeof(idx));
    uassert_int_equal(tkit_write((fdb_db_t)&exp_db, idx_addr, raw, sizeof(raw)), FDB_NO_ERR);

    /* the payload is only half there */
    exp_fill(EXP_SMALL, 0xFFFFFFFEu);
    uassert_int_equal(tkit_write((fdb_db_t)&exp_db, log_addr, exp_buf, EXP_SMALL / 2), FDB_NO_ERR);

    exp_close();
    exp_open();

    exp_observe(&obs);
    if (obs.count != committed || !obs.order_ok || !obs.chain_ok || !obs.content_ok) {
        rt_kprintf("exp: interrupted append changed the visible set %" PRIu32 " -> %" PRIu32 "\n",
                committed, obs.count);
        return false;
    }
    if (exp_image_count(&obs.pending) != committed) {
        return false;
    }

    /* the database must still accept a record after that */
    uassert_int_equal(exp_append(EXP_SMALL), FDB_NO_ERR);
    exp_close();
    exp_open();
    exp_observe(&obs);
    if (!obs.order_ok || !obs.content_ok || obs.count < 1 || obs.last_seq != exp_seq) {
        return false;
    }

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
        len += snprintf(out + len, out_size - len, "%s%s", i ? " " : "",
                exp_act_name[node->path[i]]);
    }
}

/*
 * Print what the search actually walked: a layout that is missing from the table
 * is a layout nobody checked, and the path column reproduces it.
 */
static void exp_dump_layouts(void)
{
    static char path[64];
    uint32_t i;

    rt_kprintf("exp: layout table, %" PRIu32 " layouts, budget %d states / %d depth\n",
            exp_node_num, EXP_MAX_STATES, EXP_MAX_DEPTH);
    for (i = 0; i < exp_node_num; i++) {
        const struct exp_state *st = &exp_queue[i].st;

        exp_path_str(&exp_queue[i], path, sizeof(path));
        rt_kprintf("exp:  [%02" PRIu32 "] d=%u store=%u,%u,%u,%u end0=%u,%u,%u,%u "
                   "end1=%u,%u,%u,%u idx64=%u,%u,%u,%u data256=%u,%u,%u,%u %s\n",
                i, exp_queue[i].depth,
                st->store[0], st->store[1], st->store[2], st->store[3],
                st->end0[0], st->end0[1], st->end0[2], st->end0[3],
                st->end1[0], st->end1[1], st->end1[2], st->end1[3],
                st->idx[0], st->idx[1], st->idx[2], st->idx[3],
                st->data[0], st->data[1], st->data[2], st->data[3], path);
    }
}

/*
 * Breadth first over the layouts the public API can produce.
 *
 * T1-T4 are checked on every edge, before the layout is remembered, so a layout
 * that the state budget drops is still checked once; only its further expansion
 * is lost, and states_full in the report says the frontier was cut.
 * T5 is applied to the layouts that still have room for another record.
 */
static void test_exp_tsl_reachable_layouts(void)
{
    static char path[64];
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
            struct exp_state next;
            struct exp_obs obs;
            uint32_t committed;

            exp_replay(cur.path, cur.depth);
            if (exp_apply(act) != FDB_NO_ERR) {
                continue;
            }
            exp_classify(&next);

            /* T1-T4 on every reachable layout */
            exp_observe(&obs);
            committed = exp_image_count(&obs.pending);
            if (!obs.order_ok || !obs.chain_ok || !obs.content_ok) {
                exp_path_str(&cur, path, sizeof(path));
                rt_kprintf("exp: order=%d chain=%d content=%d after %s + %s\n",
                        obs.order_ok, obs.chain_ok, obs.content_ok, path,
                        exp_act_name[act]);
                uassert_true(false);
                return;
            }
            if (obs.count != committed || obs.pending != 0) {
                exp_path_str(&cur, path, sizeof(path));
                rt_kprintf("exp: library sees %" PRIu32 " records, the image holds %" PRIu32
                        " (%" PRIu32 " pending) after %s + %s\n",
                        obs.count, committed, obs.pending, path, exp_act_name[act]);
                uassert_true(false);
                return;
            }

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

            /* T5 where another record still fits in the sector being appended to */
            if (exp_checks >= EXP_MAX_CHECKS || exp_db.cur_sec.status != FDB_SECTOR_STORE_USING ||
                    exp_db.cur_sec.remain < EXP_IDX + FDB_WG_ALIGN(EXP_SMALL)) {
                continue;
            }
            exp_checks++;
            if (exp_interrupt_check(committed)) {
                exp_kept++;
            } else {
                uassert_true(false);
            }
            exp_witnessed = true;
        }
    }

    rt_kprintf("exp: layouts=%" PRIu32 " checks=%" PRIu32 " kept=%" PRIu32 "\n",
            exp_node_num, exp_checks, exp_kept);
    rt_kprintf("exp: depth_cut=%" PRIu32 " states_full=%d\n", exp_depth_cut, exp_truncated);
    exp_dump_layouts();

    /* the budget must be large enough to reach what the case is about */
    uassert_true(exp_node_num > EXP_ACT_NUM);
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
    UTEST_UNIT_RUN(test_exp_tsl_reachable_layouts);
}
UTEST_TC_EXPORT(testcase, "packages.system.flashdb.tsdb.explore", utest_tc_init, utest_tc_cleanup, 180);

#endif /* defined(RT_USING_UTEST) && defined(FDB_USING_TSDB) && !defined(FDB_TSDB_FIXED_BLOB_SIZE) */
