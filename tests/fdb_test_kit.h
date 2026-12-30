/*
 * Copyright (c) 2026, Armink, <armink.ztl@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Helpers shared by the FlashDB utest suites.
 *
 * The kit only *observes* the storage: it reads the flash image through the same
 * low level helpers the library uses and parses it on its own. It never calls
 * back into the KVDB lookups to validate their result, otherwise a bug shared by
 * the read and the write path would validate itself.
 *
 * The on-flash structures below are mirrors of the private ones in
 * src/fdb_kvdb.c and src/fdb_tsdb.c. They are verified at run time by
 * tkit_hdr_size_check() and tkit_tsl_hdr_size_check(), so a layout change makes
 * the cases fail instead of silently computing wrong addresses.
 */

#ifndef _FDB_TEST_KIT_H_
#define _FDB_TEST_KIT_H_

#include <flashdb.h>
#include <fdb_low_lvl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Backend of the main scenarios (fdb_kvdb_tc.c and fdb_tsdb_tc.c).
 *
 * A BSP whose flash simulator exposes the fault injection API (see
 * FDB_TEST_USING_FLASH_SIM in fdb_cfg.h) runs them on FAL by default; every
 * other BSP keeps the file backend. CI also runs the file backend on FAL BSPs
 * with -DFDB_TEST_USING_FILE_MODE=1. The suites never test this macro, only
 * fdb_test_kit does. The guarantee/explore suites always open their own file
 * databases.
 */
#ifndef FDB_TEST_USING_FILE_MODE
#if defined(FDB_USING_FAL_MODE) && defined(FDB_TEST_USING_FLASH_SIM)
#define FDB_TEST_USING_FILE_MODE       0
#else
#define FDB_TEST_USING_FILE_MODE       1
#endif
#endif

#if !FDB_TEST_USING_FILE_MODE
#if !defined(FDB_USING_FAL_MODE)
#error "FDB_TEST_USING_FILE_MODE=0 requires FDB_USING_FAL_MODE"
#endif
#include <fal.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* no record / no sector */
#define TKIT_NONE                     0xFFFFFFFFu

/* mirror of struct kv_hdr_data (src/fdb_kvdb.c) */
struct tkit_kv_hdr {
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

/* mirror of struct sector_hdr_data (src/fdb_kvdb.c) */
struct tkit_sec_hdr {
    struct {
        uint8_t store[FDB_STORE_STATUS_TABLE_SIZE];
        uint8_t dirty[FDB_DIRTY_STATUS_TABLE_SIZE];
    } status_table;
    uint32_t magic;
    uint32_t combined;
    uint32_t reserved;
#if (FDB_WRITE_GRAN == 64) || (FDB_WRITE_GRAN == 128)
    uint8_t padding[4];
#elif (FDB_WRITE_GRAN == 256)
    uint8_t padding[20];
#endif
};

#define TKIT_KV_HDR_SIZE              FDB_WG_ALIGN(sizeof(struct tkit_kv_hdr))
#define TKIT_SEC_HDR_SIZE             FDB_WG_ALIGN(sizeof(struct tkit_sec_hdr))
#define TKIT_KV_MAGIC                 0x3030564Bu   /* 'K', 'V', '0', '0' */
#define TKIT_SEC_MAGIC                0x30424446u   /* 'F', 'D', 'B', '0' */

/* one record found by walking a sector image */
struct tkit_rec {
    uint32_t addr;                                  /**< offset inside the sector */
    uint32_t len;                                   /**< total record length */
    uint8_t name_len;
    uint32_t value_len;
    size_t status;                                  /**< fdb_kv_status_t */
    bool hdr_ok;                                    /**< magic and length plausible */
};

/* decoded sector header */
struct tkit_sec {
    bool hdr_ok;
    size_t store;                                   /**< fdb_sector_store_status_t */
    size_t dirty;                                   /**< fdb_sector_dirty_status_t */
    uint32_t combined;
};

/** read a flash range through the backend of @p db */
fdb_err_t tkit_read(fdb_db_t db, uint32_t addr, void *buf, size_t size);
/** program a flash range through the backend of @p db (test only, no erase rule) */
fdb_err_t tkit_write(fdb_db_t db, uint32_t addr, const void *buf, size_t size);
/** fill a buffer with the erased byte */
void tkit_erase_buf(void *buf, size_t size);

/** does @p magic and @p size agree with the real KV header? (principle 8 self-check) */
bool tkit_hdr_size_check(uint32_t magic, uint32_t record_len,
                         uint8_t name_len, uint32_t value_len);

/** decode the sector header of the sector image @p sec */
void tkit_sec_decode(const uint8_t *sec, struct tkit_sec *out);
/** build a sector header with the given status into @p sec */
void tkit_sec_encode(uint8_t *sec, size_t store, size_t dirty, uint32_t combined);

/**
 * Decode the record at @p addr inside @p sec.
 *
 * @return offset of the next record, or TKIT_NONE when the record is not
 *         plausible (erased area, broken header, length out of range)
 */
uint32_t tkit_rec_decode(const uint8_t *sec, size_t sec_size, uint32_t addr,
                         struct tkit_rec *rec);

/** copy the record name of @p rec into @p out (always NUL terminated) */
bool tkit_rec_name(const uint8_t *sec, size_t sec_size, const struct tkit_rec *rec,
                   char *out, size_t out_size);

/**
 * Find the first record named @p name that carries @p status in the image @p img.
 *
 * @param abs absolute address of the record when found
 * @param len value length of the record when found
 *
 * @return true when found
 */
bool tkit_find_record(const uint8_t *img, uint32_t sec_num, uint32_t sec_size,
                      const char *name, size_t status, uint32_t *abs, uint32_t *len);

/* ---------------------------------------------------------------- TSDB ---- */

#define TKIT_TSL_SEC_MAGIC            0x304C5354u   /* 'T', 'S', 'L', '0' */
#define TKIT_TSL_STATUS_SIZE          FDB_STATUS_TABLE_SIZE(FDB_TSL_STATUS_NUM)

/* the preprocessor cannot evaluate sizeof(), and the padding size is decided by
 * #if below, so the timestamp width is repeated here */
#ifdef FDB_USING_TIMESTAMP_64BIT
#define TKIT_TSL_TIME_SIZE            8
#else
#define TKIT_TSL_TIME_SIZE            4
#endif

/* mirror of struct log_idx_data (src/fdb_tsdb.c); the padding follows the same
 * expression the library uses, so the mirror keeps the compiler layout */
#ifdef FDB_TSDB_FIXED_BLOB_SIZE
#define TKIT_TSL_IDX_BASE_SIZE        (TKIT_TSL_STATUS_SIZE + TKIT_TSL_TIME_SIZE)
#else
#define TKIT_TSL_IDX_BASE_SIZE        (TKIT_TSL_STATUS_SIZE + TKIT_TSL_TIME_SIZE + 4 * 2)
#endif
#define TKIT_TSL_IDX_PADDING_SIZE     (FDB_WG_ALIGN(TKIT_TSL_IDX_BASE_SIZE) - TKIT_TSL_IDX_BASE_SIZE)

struct tkit_tsl_idx {
    uint8_t status_table[TKIT_TSL_STATUS_SIZE];
    fdb_time_t time;
#ifndef FDB_TSDB_FIXED_BLOB_SIZE
    uint32_t log_len;
    uint32_t log_addr;
#endif
#if TKIT_TSL_IDX_PADDING_SIZE > 0
    uint8_t padding[TKIT_TSL_IDX_PADDING_SIZE];
#endif
};

/* mirror of struct sector_hdr_data (src/fdb_tsdb.c) */
struct tkit_tsl_sec_hdr {
    uint8_t status[FDB_STORE_STATUS_TABLE_SIZE];
    uint8_t magic[FDB_WG_ALIGN(sizeof(uint32_t))];
    uint8_t start_time[FDB_WG_ALIGN(sizeof(fdb_time_t))];
    struct {
        uint8_t time[FDB_WG_ALIGN(sizeof(fdb_time_t))];
        uint8_t index[FDB_WG_ALIGN(sizeof(uint32_t))];
        uint8_t status[TKIT_TSL_STATUS_SIZE];
    } end_info[2];
    uint32_t reserved;
#if (FDB_WG_ALIGN(4) - 4) > 0
    uint8_t padding[FDB_WG_ALIGN(4) - 4];
#endif
};

#define TKIT_TSL_IDX_SIZE             FDB_WG_ALIGN(sizeof(struct tkit_tsl_idx))
#define TKIT_TSL_SEC_HDR_SIZE         FDB_WG_ALIGN(sizeof(struct tkit_tsl_sec_hdr))

/* decoded TSDB sector header */
struct tkit_tsl_sec {
    bool hdr_ok;
    size_t store;                                   /**< fdb_sector_store_status_t */
    fdb_time_t start_time;
    size_t end_status[2];                           /**< fdb_tsl_status_t of the two end nodes */
};

/* how much of a sector is in use, parsed from the index area alone */
struct tkit_tsl_usage {
    uint32_t committed;                             /**< WRITE entries */
    uint32_t pending;                               /**< PRE_WRITE entries */
    uint32_t used_idx;                              /**< bytes of the index area in use */
    uint32_t used_data;                             /**< bytes of the log area in use */
    uint32_t empty_idx;                             /**< where the next index entry goes */
    uint32_t empty_data;                            /**< top of the free log area */
};

/* decoded TSL index entry */
struct tkit_tsl_tsl {
    uint32_t addr;                                  /**< absolute address of the index entry */
    size_t status;                                  /**< fdb_tsl_status_t */
    fdb_time_t time;
    uint32_t log_len;
    uint32_t log_addr;                              /**< absolute address of the log data */
};

/** decode the sector header at @p sec_addr inside @p img */
void tkit_tsl_sec_decode(const uint8_t *img, uint32_t sec_addr, struct tkit_tsl_sec *out);
/** decode the index entry at @p addr inside @p img */
void tkit_tsl_idx_decode(const uint8_t *img, uint32_t addr, struct tkit_tsl_tsl *out);

/**
 * Walk the index area of the sector at @p sec_addr.
 *
 * @param committed WRITE entries seen
 * @param pending PRE_WRITE entries seen (an append that was interrupted)
 *
 * @return false when the sector header is not a valid one
 */
bool tkit_tsl_sec_count(const uint8_t *img, uint32_t sec_addr, size_t sec_size,
                        uint32_t *committed, uint32_t *pending);

/**
 * Walk the index area of the sector at @p sec_addr and report how much of it is
 * in use. The log area grows down from the sector end, so @p empty_data is the
 * top of the free log area.
 *
 * @return false when the sector header is not a valid one
 */
bool tkit_tsl_sec_usage(const uint8_t *img, uint32_t sec_addr, size_t sec_size,
                        struct tkit_tsl_usage *out);

/**
 * Does the mirror agree with an image the library wrote? Called after exactly one
 * append on a fresh sector: the first index entry must carry @p time, @p log_len
 * and must point at the log at the bottom of the sector.
 *
 * @return false when the header size or a field offset is wrong
 */
bool tkit_tsl_hdr_size_check(const uint8_t *img, uint32_t sec_addr, size_t sec_size,
                             fdb_time_t time, uint32_t log_len);

/* ---------------------------------------------------------- storage ---- */

#ifndef TKIT_STORAGE_FLASH_NAME
#define TKIT_STORAGE_FLASH_NAME       "flash_sim"
#endif

/*
 * A database backing store hiding the backend from the cases.
 *
 * In FAL mode it owns a temporary single-entry partition on the flash device;
 * the original default partition table is saved once and restored by
 * tkit_storage_done(). In file mode it owns a directory, deleted and recreated
 * by tkit_storage_format().
 */
struct tkit_storage {
    const char *name;                               /**< partition / directory name */
    uint32_t sec_size;                              /**< sector size */
    uint32_t max_size;                              /**< current size in bytes */
#if !FDB_TEST_USING_FILE_MODE
    struct fal_partition part;                      /**< temporary partition entry */
#endif
};

/**
 * Prepare a storage of @p max_size bytes. Nothing is erased yet, call
 * tkit_storage_format() to start from an empty medium.
 */
void tkit_storage_init(struct tkit_storage *s, const char *name,
                       uint32_t sec_size, uint32_t max_size);

/** wipe the whole storage content, @return true on success */
bool tkit_storage_format(struct tkit_storage *s);

/**
 * Resize the storage to @p max_size bytes. Growing erases only the new tail and
 * keeps the old data; shrinking keeps the data; an unchanged size does nothing.
 *
 * @return true on success
 */
bool tkit_storage_resize(struct tkit_storage *s, uint32_t max_size);

/** configure @p db for this storage before its fdb_xxx_init() call */
void tkit_storage_apply(struct tkit_storage *s, fdb_db_t db);

/** release the storage: restore the default FAL partition table (file: no-op) */
void tkit_storage_done(void);

/* ------------------------------------------------------- faults / damage ---- */

/**
 * Emulate a truncated medium which ends at absolute address @p addr: every read
 * which reaches @p addr or goes past it inside that sector fails with
 * FDB_READ_ERR. The data itself stays intact and tkit_fault_clear() restores
 * the medium.
 *
 * @return false when the backend cannot inject a read fault
 */
bool tkit_fault_read_cut(fdb_db_t db, uint32_t addr);

/**
 * Fail every program request which overlaps [addr, addr + size) inside @p db
 * with FDB_WRITE_ERR, until tkit_fault_clear() is called. Reads and erases are
 * untouched.
 *
 * @return false when the backend cannot inject a write fault
 */
bool tkit_fault_write_set(fdb_db_t db, uint32_t addr, size_t size);

/** undo the read cut or write fault and forget the saved state */
void tkit_fault_clear(void);

/**
 * Watch program requests whose address, length and data equal @p buf at
 * @p addr. A backend which cannot report program requests (file mode) counts
 * zero: it has no program-once rule to violate.
 *
 * @param db database whose backend is watched
 * @param addr address inside the database
 * @param buf bytes of the watched request
 * @param size length of the watched request
 */
void tkit_program_watch(fdb_db_t db, uint32_t addr, const void *buf, size_t size);

/** matching program requests observed since tkit_program_watch() */
size_t tkit_program_watch_hits(void);

/** stop watching; tkit_fault_clear() also clears the watch */
void tkit_program_watch_clear(void);

/**
 * Replace @p len bytes at absolute address @p addr of the persisted image by
 * @p buf. The sector is read, patched, erased and written back, so this is
 * legal on strict NOR flash too. The patch must stay inside one sector.
 *
 * @return FDB_WRITE_ERR when the sector is too large or the patch crosses it
 */
fdb_err_t tkit_patch_bytes(fdb_db_t db, uint32_t addr, const void *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* _FDB_TEST_KIT_H_ */
