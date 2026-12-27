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
 * Coverage matrix: the classes the search reaches are compared with a constant
 * set per write granularity (docs/testing-guideline.md 4.2). Reaching a class
 * nobody classified, or losing one that used to be reached, fails the case
 * instead of passing quietly. The set is that budgeted prefix, so it is
 * regenerated from the printed "exp: cover" line whenever the budget, the
 * action set or the state definition changes.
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

/*
 * A stable id for a layout class: the state is hashed by content (FNV-1a 32
 * bit) rather than by its position in the search, so inserting a class does not
 * shift the ids of all the others.
 */
static uint32_t exp_state_hash(const struct exp_state *st)
{
    const uint8_t *p = (const uint8_t *)st;
    uint32_t h = 2166136261u;
    size_t i;

    for (i = 0; i < sizeof(*st); i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

/*
 * The coverage matrix (docs/testing-guideline.md 4.2): the layout classes the
 * search reaches at each write granularity, sorted by hash. A class that is
 * reached and absent here is a new reachable layout - the matrix is updated and
 * the class is added to the invariant. A class listed here that is no longer
 * reached is a coverage regression and turns the case red.
 *
 * The set is the budgeted prefix of the search, so it is regenerated whenever
 * the budget, the action set or the state definition changes: run the case and
 * paste the "exp: cover" line it prints.
 */
#if FDB_WRITE_GRAN == 1
/* n=64 */
static const uint32_t exp_cover_expected[] = {
    0x0BEA80B9, 0x0D481044, 0x1322FE51, 0x1DB688E9, 0x289427DE, 0x2A329A90,
    0x2A9D541A, 0x30C7EFF3, 0x33C7F4AC, 0x370BC673, 0x3A73F089, 0x3DC8046A,
    0x3EC3AD48, 0x45C0EDBE, 0x495083FC, 0x4EADA9F9, 0x5505434F, 0x5955000E,
    0x5AB4CED2, 0x5F9E2F00, 0x64B41B07, 0x656B0913, 0x6749F601, 0x68470996,
    0x686B0DCC, 0x6F6B18D1, 0x75F28792, 0x76FF5F40, 0x77C24C63, 0x78F28C4B,
    0x7B07BDB8, 0x7BF29104, 0x80426E35, 0x80FF6EFE, 0x8158A5AA, 0x833B178B,
    0x85FF76DD, 0x91943231, 0x965EC2EC, 0x96F8DF42, 0x99A9739A, 0x9CBED118,
    0x9F359B7E, 0xABA30810, 0xAC7B5FC4, 0xAD844B54, 0xB59A532C, 0xB8AFF2A2,
    0xB9389F98, 0xBCFF8E21, 0xBDAF3604, 0xD0BDECD0, 0xD529C122, 0xD951653C,
    0xD9AAA90B, 0xDD3C37F4, 0xDEBA04CB, 0xDF688EBB, 0xE56BDFE7, 0xE74D90D3,
    0xEE1330A6, 0xF07B6A55, 0xF7182DA6, 0xFCD01155
};
#elif FDB_WRITE_GRAN == 8
/* n=64 */
static const uint32_t exp_cover_expected[] = {
    0x0BEA80B9, 0x0D481044, 0x1322FE51, 0x1DB688E9, 0x289427DE, 0x2A329A90,
    0x2A9D541A, 0x30C7EFF3, 0x33C7F4AC, 0x370BC673, 0x3A73F089, 0x3DC8046A,
    0x3EC3AD48, 0x45C0EDBE, 0x495083FC, 0x4EADA9F9, 0x5505434F, 0x5955000E,
    0x5AB4CED2, 0x5F9E2F00, 0x64B41B07, 0x656B0913, 0x6749F601, 0x68470996,
    0x686B0DCC, 0x6F6B18D1, 0x75F28792, 0x76FF5F40, 0x77C24C63, 0x78F28C4B,
    0x7B07BDB8, 0x7BF29104, 0x80426E35, 0x80FF6EFE, 0x8158A5AA, 0x833B178B,
    0x85FF76DD, 0x91943231, 0x965EC2EC, 0x96F8DF42, 0x99A9739A, 0x9CBED118,
    0x9F359B7E, 0xABA30810, 0xAC7B5FC4, 0xAD844B54, 0xB59A532C, 0xB8AFF2A2,
    0xB9389F98, 0xBCFF8E21, 0xBDAF3604, 0xD0BDECD0, 0xD529C122, 0xD951653C,
    0xD9AAA90B, 0xDD3C37F4, 0xDEBA04CB, 0xDF688EBB, 0xE56BDFE7, 0xE74D90D3,
    0xEE1330A6, 0xF07B6A55, 0xF7182DA6, 0xFCD01155
};
#elif FDB_WRITE_GRAN == 32
/* n=64 */
static const uint32_t exp_cover_expected[] = {
    0x05C1F516, 0x069F4A71, 0x0BEA80B9, 0x0CED6840, 0x11ED701F, 0x1235E0FF,
    0x16B19913, 0x16ED77FE, 0x1B8465A0, 0x22906BFB, 0x298F1AFC, 0x2E000DC2,
    0x308F2601, 0x338F2ABA, 0x35534EF5, 0x38D9A976, 0x39F2E803, 0x4182AB58,
    0x45DACD74, 0x498042D2, 0x4BD0B434, 0x4D1501BC, 0x503EBF60, 0x5144707F,
    0x5A21EC4E, 0x5D73CCE2, 0x5F7AC30F, 0x5F9E2F00, 0x6485795A, 0x69062346,
    0x6AA96ACD, 0x70EFE42C, 0x74914649, 0x78A6B9AC, 0x8F22990F, 0x8FE669C6,
    0x93380C72, 0x93BA85DB, 0x9773E3D5, 0x9873E568, 0x9D73ED47, 0x9F61AC93,
    0xA679154D, 0xAB910ED6, 0xB0328A8D, 0xB241DD38, 0xC08AB441, 0xC7E97C4E,
    0xC987C817, 0xD0578DC6, 0xD523AB84, 0xD6579738, 0xD9C944F9, 0xDB579F17,
    0xE49EEE51, 0xE6128F4D, 0xE86CB140, 0xE9B02D15, 0xE9D0D38C, 0xECC35DAF,
    0xF07B6A55, 0xF6A701E4, 0xF6DE222E, 0xFF8E455B
};
#elif FDB_WRITE_GRAN == 64
/* n=64 */
static const uint32_t exp_cover_expected[] = {
    0x003A02DA, 0x02DE01D3, 0x05DE068C, 0x07F4BA59, 0x0B4D356F, 0x0BEA80B9,
    0x0C7F4F89, 0x0CDE1191, 0x107084EA, 0x13658052, 0x14725800, 0x1665850B,
    0x196589C4, 0x1E7267BE, 0x23726F9D, 0x2767A0FC, 0x314FAFD8, 0x32850AA5,
    0x4AA92808, 0x4C45ECA5, 0x4D40D162, 0x53BC6B09, 0x543F814F, 0x5B222EC4,
    0x62C351E4, 0x6730E0F1, 0x68370E2F, 0x697C2FAD, 0x699FADA2, 0x6BF25706,
    0x840D8273, 0x848624C7, 0x85F8DA40, 0x889817A3, 0x948B2666, 0x9C6AA1EA,
    0xA1A7CF50, 0xA673D77D, 0xAA2AAA22, 0xAB6FCBA0, 0xAD844B54, 0xBA60D245,
    0xBB2981A9, 0xBCFF8E21, 0xBFC1B217, 0xCE3AE8B3, 0xCF3EC1FE, 0xD13AED6C,
    0xD1CF2F6C, 0xD47EBF33, 0xD651F3CF, 0xDB3AFD2A, 0xDB86635D, 0xDEB96A1B,
    0xDEDC19FE, 0xDFB68809, 0xE09914B3, 0xE256ADEB, 0xE55A8AC8, 0xE594F7C7,
    0xF0BBE2A9, 0xF1413BA3, 0xF614F1AE, 0xFFEBDD8E
};
#elif FDB_WRITE_GRAN == 128
/* n=64 */
static const uint32_t exp_cover_expected[] = {
    0x074258A9, 0x07F69852, 0x0BEA80B9, 0x10729782, 0x12729AA8, 0x1672A0F4,
    0x1E5DD5D5, 0x1FAA95F9, 0x229B47D0, 0x254BDC28, 0x26FB83B0, 0x3063BF58,
    0x35B42110, 0x3A40668A, 0x413CFDB2, 0x44F054BA, 0x49086BB0, 0x49B8FCE2,
    0x49BBA957, 0x4D0871FC, 0x4E151887, 0x4E49E844, 0x5156FB5A, 0x55BC2E2E,
    0x570881BA, 0x59A1BB06, 0x5EE21A4C, 0x60E17644, 0x61FE657F, 0x63AA1B46,
    0x63EE895A, 0x67AA2192, 0x69AA24B8, 0x6AB6FC66, 0x6CE5A5FD, 0x70B705D8,
    0x74B70C24, 0x76651D54, 0x76F6FEDC, 0x7AF162CE, 0x941192FE, 0x9472AF40,
    0x97D5B74C, 0x9BC35E13, 0x9C3AEA20, 0xA00081F6, 0xAFB808B7, 0xB62D25EA,
    0xBD55C5CC, 0xBEFEB696, 0xC197D162, 0xD06DB594, 0xD1FC506D, 0xD25737C3,
    0xD523AB84, 0xDC53FA6C, 0xDCFA3E5E, 0xDEED1538, 0xE8418832, 0xE89631BD,
    0xE9C2F31E, 0xEC0576C8, 0xECA6BB06, 0xFF70E652
};
#elif FDB_WRITE_GRAN == 256
/* n=64 */
static const uint32_t exp_cover_expected[] = {
    0x043BA2AE, 0x0BEA80B9, 0x1C32D49E, 0x212C0356, 0x22086426, 0x272D74C0,
    0x2EE0FB84, 0x2F2D8158, 0x2F37FCA2, 0x332D87A4, 0x344B226E, 0x37AB612C,
    0x3A40668A, 0x3C109400, 0x3C124DE6, 0x3FCEFDDC, 0x4B1EC6D2, 0x4FF7E68C,
    0x5A1FDFD2, 0x5ADC21CC, 0x5EDC2818, 0x5F4BCFEA, 0x600BADB0, 0x62DC2E64,
    0x6C2D6582, 0x6C31B90A, 0x79FB8602, 0x7AF162CE, 0x7B329A1A, 0x7EEF393C,
    0x87DE7D28, 0x892219B2, 0x8E353F7E, 0x981F8D90, 0x9C1F93DC, 0x9C4138CA,
    0x9FC507A0, 0xA01F9A28, 0xA5AA2676, 0xA7C51438, 0xABC51A84, 0xB2D9BEF2,
    0xB6D5CFD8, 0xB8DE6E02, 0xB935ECFA, 0xBD0122B4, 0xBD74466E, 0xC5CB885C,
    0xC6178292, 0xC741E646, 0xCA30BB30, 0xD427CF66, 0xDB81D85A, 0xDFD8F418,
    0xE001E9D4, 0xE08EC1E4, 0xE2ED923A, 0xE4F3F4B8, 0xEBF87564, 0xEDBE5A60,
    0xF4C2DB0C, 0xF62B55DA, 0xF659C3B2, 0xFB6151A2
};
#else
/* no matrix for this granularity: the case prints the set instead of checking it */
#define EXP_COVER_UNSUPPORTED 1
#endif

/* exp_hit[] holds the reached classes in layout order, exp_cover[] sorted by hash */
static uint32_t exp_hit[EXP_MAX_STATES];
static uint32_t exp_cover[EXP_MAX_STATES];

static void exp_cover_collect(void)
{
    uint32_t i, j;

    for (i = 0; i < exp_node_num; i++) {
        exp_hit[i] = exp_state_hash(&exp_queue[i].st);
        exp_cover[i] = exp_hit[i];
    }
    for (i = 1; i < exp_node_num; i++) {
        uint32_t v = exp_cover[i];

        for (j = i; j > 0 && exp_cover[j - 1] > v; j--) {
            exp_cover[j] = exp_cover[j - 1];
        }
        exp_cover[j] = v;
    }
}

static void exp_cover_print(void)
{
    uint32_t i;

    rt_kprintf("exp: cover GRAN=%d n=%" PRIu32 " { ", FDB_WRITE_GRAN, exp_node_num);
    for (i = 0; i < exp_node_num; i++) {
        rt_kprintf("%s0x%08" PRIX32, i ? ", " : "", exp_cover[i]);
    }
    rt_kprintf(" };\n");
}

#ifdef EXP_COVER_UNSUPPORTED

static void exp_cover_check(void)
{
    rt_kprintf("exp: no cover matrix for FDB_WRITE_GRAN=%d, take the set above\n",
            FDB_WRITE_GRAN);
}

#else

static bool exp_cover_has(const uint32_t *set, uint32_t n, uint32_t v)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        if (set[i] == v) {
            return true;
        }
    }
    return false;
}

/*
 * Compare the reached classes with the matrix. Both directions fail: a class
 * nobody listed has not been judged yet, a class that disappeared means the
 * search stopped reaching something it used to.
 */
static void exp_cover_check(void)
{
    const uint32_t expected_n =
            (uint32_t)(sizeof(exp_cover_expected) / sizeof(exp_cover_expected[0]));
    uint32_t i, added = 0, missing = 0;

    for (i = 0; i < exp_node_num; i++) {
        if (!exp_cover_has(exp_cover_expected, expected_n, exp_hit[i])) {
            added++;
            rt_kprintf("exp: cover new class 0x%08" PRIX32 " at layout [%" PRIu32
                    "] of the table above\n", exp_hit[i], i);
        }
    }
    for (i = 0; i < expected_n; i++) {
        if (!exp_cover_has(exp_hit, exp_node_num, exp_cover_expected[i])) {
            missing++;
            rt_kprintf("exp: cover lost class 0x%08" PRIX32 "\n", exp_cover_expected[i]);
        }
    }
    rt_kprintf("exp: cover check n=%" PRIu32 " expected=%" PRIu32
            " added=%" PRIu32 " missing=%" PRIu32 "\n",
            exp_node_num, expected_n, added, missing);
    uassert_true(added == 0);
    uassert_true(missing == 0);
}

#endif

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
    exp_cover_collect();
    exp_cover_print();
    exp_cover_check();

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
