/*
 * Copyright (c) 2026, Armink, <armink.ztl@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Implementation of the observation helpers used by the utest suites.
 */

#include "fdb_test_kit.h"

#include <string.h>

#if FDB_TEST_USING_FILE_MODE
#include <rtthread.h>
#include <stdio.h>
#include <fcntl.h>
#if RT_VER_NUM <= 0x40003
#include <dfs_posix.h>
#else
#include <dfs_file.h>
#include <unistd.h>
#endif
#else
#if defined(FDB_TEST_USING_FLASH_SIM)
#include "flash_sim.h"
#endif
#endif

fdb_err_t tkit_read(fdb_db_t db, uint32_t addr, void *buf, size_t size)
{
    return _fdb_flash_read(db, addr, buf, size);
}

fdb_err_t tkit_write(fdb_db_t db, uint32_t addr, const void *buf, size_t size)
{
    return _fdb_flash_write(db, addr, buf, size, true);
}

void tkit_erase_buf(void *buf, size_t size)
{
    memset(buf, FDB_BYTE_ERASED, size);
}

bool tkit_hdr_size_check(uint32_t magic, uint32_t record_len,
                         uint8_t name_len, uint32_t value_len)
{
    uint32_t hdr_len;

    if (magic != TKIT_KV_MAGIC || record_len < FDB_WG_ALIGN(name_len) + FDB_WG_ALIGN(value_len)) {
        return false;
    }
    hdr_len = record_len - FDB_WG_ALIGN(name_len) - FDB_WG_ALIGN(value_len);

    /* the record length is the only place the real header size can be read back
     * from, so a mirror which misses the compiler padding fails right here */
    return hdr_len == TKIT_KV_HDR_SIZE;
}

void tkit_sec_decode(const uint8_t *sec, struct tkit_sec *out)
{
    struct tkit_sec_hdr hdr;

    memcpy(&hdr, sec, sizeof(hdr));
    out->combined = hdr.combined;
    out->hdr_ok = hdr.magic == TKIT_SEC_MAGIC &&
                  (hdr.combined == FDB_DATA_UNUSED || hdr.combined == 0);
    if (!out->hdr_ok) {
        out->store = FDB_SECTOR_STORE_UNUSED;
        out->dirty = FDB_SECTOR_DIRTY_UNUSED;
        return;
    }
    out->store = _fdb_get_status(hdr.status_table.store, FDB_SECTOR_STORE_STATUS_NUM);
    out->dirty = _fdb_get_status(hdr.status_table.dirty, FDB_SECTOR_DIRTY_STATUS_NUM);
}

void tkit_sec_encode(uint8_t *sec, size_t store, size_t dirty, uint32_t combined)
{
    struct tkit_sec_hdr hdr;
    size_t i;

    memset(&hdr, FDB_BYTE_ERASED, sizeof(hdr));
    _fdb_set_status(hdr.status_table.store, FDB_SECTOR_STORE_STATUS_NUM, store);
    _fdb_set_status(hdr.status_table.dirty, FDB_SECTOR_DIRTY_STATUS_NUM, dirty);
    hdr.magic = TKIT_SEC_MAGIC;
    hdr.combined = combined;
    hdr.reserved = FDB_DATA_UNUSED;

    /* keep the record area untouched: only the header bytes are refreshed */
    memcpy(sec, &hdr, sizeof(hdr));
    /* the padding of the mirror is not part of the real header */
    for (i = sizeof(hdr); i < TKIT_SEC_HDR_SIZE; i++) {
        sec[i] = FDB_BYTE_ERASED;
    }
}

uint32_t tkit_rec_decode(const uint8_t *sec, size_t sec_size, uint32_t addr,
                         struct tkit_rec *rec)
{
    struct tkit_kv_hdr hdr;

    if (addr + TKIT_KV_HDR_SIZE > sec_size) {
        return TKIT_NONE;
    }
    memcpy(&hdr, sec + addr, sizeof(hdr));

    rec->addr = addr;
    rec->len = hdr.len;
    rec->name_len = hdr.name_len;
    rec->value_len = hdr.value_len;
    rec->status = _fdb_get_status(hdr.status_table, FDB_KV_STATUS_NUM);
    rec->hdr_ok = hdr.magic == TKIT_KV_MAGIC &&
                  hdr.len >= TKIT_KV_HDR_SIZE &&
                  hdr.len <= sec_size - TKIT_SEC_HDR_SIZE &&
                  addr + hdr.len <= sec_size;
    if (!rec->hdr_ok) {
        return TKIT_NONE;
    }

    return addr + hdr.len;
}

bool tkit_rec_name(const uint8_t *sec, size_t sec_size, const struct tkit_rec *rec,
                   char *out, size_t out_size)
{
    size_t len = rec->name_len;

    if (out_size == 0) {
        return false;
    }
    if (len > out_size - 1) {
        len = out_size - 1;
    }
    if (rec->addr + TKIT_KV_HDR_SIZE + len > sec_size) {
        out[0] = '\0';
        return false;
    }
    memcpy(out, sec + rec->addr + TKIT_KV_HDR_SIZE, len);
    out[len] = '\0';

    return true;
}

bool tkit_find_record(const uint8_t *img, uint32_t sec_num, uint32_t sec_size,
                      const char *name, size_t status, uint32_t *abs, uint32_t *len)
{
    char found[FDB_KV_NAME_MAX + 1];
    uint32_t s, addr;
    struct tkit_sec info;
    struct tkit_rec rec;

    for (s = 0; s < sec_num; s++) {
        const uint8_t *sec = img + s * sec_size;

        tkit_sec_decode(sec, &info);
        if (!info.hdr_ok) {
            continue;
        }
        addr = TKIT_SEC_HDR_SIZE;
        for (;;) {
            uint32_t next = tkit_rec_decode(sec, sec_size, addr, &rec);

            if (next == TKIT_NONE) {
                break;
            }
            if (rec.status == status &&
                    tkit_rec_name(sec, sec_size, &rec, found, sizeof(found)) &&
                    strcmp(found, name) == 0) {
                if (abs != NULL) {
                    *abs = s * sec_size + rec.addr;
                }
                if (len != NULL) {
                    *len = rec.value_len;
                }
                return true;
            }
            addr = next;
        }
    }

    return false;
}

void tkit_tsl_sec_decode(const uint8_t *img, uint32_t sec_addr, struct tkit_tsl_sec *out)
{
    struct tkit_tsl_sec_hdr hdr;
    uint32_t magic;

    memcpy(&hdr, img + sec_addr, sizeof(hdr));
    memcpy(&magic, hdr.magic, sizeof(magic));
    out->hdr_ok = magic == TKIT_TSL_SEC_MAGIC;
    if (!out->hdr_ok) {
        out->store = FDB_SECTOR_STORE_UNUSED;
        out->start_time = 0;
        out->end_status[0] = FDB_TSL_UNUSED;
        out->end_status[1] = FDB_TSL_UNUSED;
        return;
    }
    out->store = _fdb_get_status(hdr.status, FDB_SECTOR_STORE_STATUS_NUM);
    memcpy(&out->start_time, hdr.start_time, sizeof(fdb_time_t));
    out->end_status[0] = _fdb_get_status(hdr.end_info[0].status, FDB_TSL_STATUS_NUM);
    out->end_status[1] = _fdb_get_status(hdr.end_info[1].status, FDB_TSL_STATUS_NUM);
}

void tkit_tsl_idx_decode(const uint8_t *img, uint32_t addr, struct tkit_tsl_tsl *out)
{
    struct tkit_tsl_idx idx;

    memcpy(&idx, img + addr, sizeof(idx));
    out->addr = addr;
    out->status = _fdb_get_status(idx.status_table, FDB_TSL_STATUS_NUM);
    out->time = idx.time;
#ifndef FDB_TSDB_FIXED_BLOB_SIZE
    out->log_len = idx.log_len;
    out->log_addr = idx.log_addr;
#else
    /* the fixed blob build derives the log address from the entry position,
     * which needs the sector size: not supported by this kit */
    out->log_len = FDB_TSDB_FIXED_BLOB_SIZE;
    out->log_addr = TKIT_NONE;
#endif
}

bool tkit_tsl_sec_count(const uint8_t *img, uint32_t sec_addr, size_t sec_size,
                        uint32_t *committed, uint32_t *pending)
{
    struct tkit_tsl_usage usage;

    if (!tkit_tsl_sec_usage(img, sec_addr, sec_size, &usage)) {
        *committed = 0;
        *pending = 0;
        return false;
    }
    *committed = usage.committed;
    *pending = usage.pending;

    return true;
}

bool tkit_tsl_sec_usage(const uint8_t *img, uint32_t sec_addr, size_t sec_size,
                        struct tkit_tsl_usage *out)
{
    struct tkit_tsl_sec sec;
    struct tkit_tsl_tsl tsl;
    uint32_t addr, i, slot_num, log_len;

    memset(out, 0, sizeof(*out));
    tkit_tsl_sec_decode(img, sec_addr, &sec);
    if (!sec.hdr_ok) {
        return false;
    }
    out->empty_idx = sec_addr + TKIT_TSL_SEC_HDR_SIZE;
    out->empty_data = sec_addr + sec_size;
    if (sec.store != FDB_SECTOR_STORE_USING && sec.store != FDB_SECTOR_STORE_FULL) {
        return true;
    }

    addr = sec_addr + TKIT_TSL_SEC_HDR_SIZE;
    slot_num = (sec_size - TKIT_TSL_SEC_HDR_SIZE) / TKIT_TSL_IDX_SIZE;
    for (i = 0; i < slot_num; i++, addr += TKIT_TSL_IDX_SIZE) {
        /* the index area grows up and the log area grows down; once the two meet
         * there is no next entry, and reading one more would decode a log payload
         * as an index entry. The library stops on the same condition. */
        if (addr + TKIT_TSL_IDX_SIZE > out->empty_data) {
            break;
        }
        tkit_tsl_idx_decode(img, addr, &tsl);
        if (tsl.status == FDB_TSL_UNUSED) {
            break;
        }
        if (tsl.status == FDB_TSL_WRITE) {
            out->committed++;
        } else if (tsl.status == FDB_TSL_PRE_WRITE) {
            out->pending++;
        }
        /* an interrupted entry may not have its length written yet; the library
         * charges max_len to it then, a sector size is the closest bound here */
        log_len = tsl.log_len < sec_size ? tsl.log_len : sec_size;
        out->used_idx += TKIT_TSL_IDX_SIZE;
        out->used_data += FDB_WG_ALIGN(log_len);
        out->empty_idx = addr + TKIT_TSL_IDX_SIZE;
        out->empty_data = sec_addr + sec_size - out->used_data;
    }

    return true;
}

bool tkit_tsl_hdr_size_check(const uint8_t *img, uint32_t sec_addr, size_t sec_size,
                             fdb_time_t time, uint32_t log_len)
{
    struct tkit_tsl_sec sec;
    struct tkit_tsl_tsl tsl;

    tkit_tsl_sec_decode(img, sec_addr, &sec);
    if (!sec.hdr_ok || sec.store != FDB_SECTOR_STORE_USING) {
        return false;
    }
    tkit_tsl_idx_decode(img, sec_addr + TKIT_TSL_SEC_HDR_SIZE, &tsl);

    return tsl.status == FDB_TSL_WRITE && tsl.time == time && tsl.log_len == log_len &&
           tsl.log_addr == sec_addr + sec_size - FDB_WG_ALIGN(log_len);
}

/* ---------------------------------------------------------- storage ---- */

#define TKIT_SECTOR_MAX               4096u

#if FDB_TEST_USING_FILE_MODE

static rt_err_t tkit_dir_delete(const char *path)
{
    DIR *dir = NULL;
    struct dirent *dirent = NULL;
    char *full_path;
    rt_err_t res = RT_EOK;

    if (path == RT_NULL || path[0] == '\0')
        return -ENOENT;

    full_path = (char *)rt_malloc(DFS_PATH_MAX);
    if (full_path == RT_NULL)
        return -ENOMEM;

    dir = opendir(path);
    if (dir == RT_NULL)
    {
        rt_free(full_path);
        return -ENOENT;
    }

    while (1)
    {
        dirent = readdir(dir);
        if (dirent == RT_NULL)
            break;
        if (rt_strcmp(".", dirent->d_name) != 0 &&
            rt_strcmp("..", dirent->d_name) != 0)
        {
            rt_snprintf(full_path, DFS_PATH_MAX, "%s/%s", path, dirent->d_name);
            if (dirent->d_type == DT_REG)
            {
                if (unlink(full_path) != 0)
                {
                    rt_kprintf("cannot remove '%s'\n", full_path);
                    res = -RT_ERROR;
                }
            }
            else if (dirent->d_type == DT_DIR)
            {
                if (tkit_dir_delete(full_path) != RT_EOK)
                {
                    res = -RT_ERROR;
                }
            }
        }
    }
    closedir(dir);
    rt_free(full_path);

    if (path[rt_strlen(path) - 1] != '/')
    {
        if (unlink(path) != 0)
        {
            rt_kprintf("cannot remove '%s'\n", path);
            res = -RT_ERROR;
        }
    }

    return res;
}

/*
 * Mirror of fdb_file.c's private get_db_file_path(): the database name is
 * truncated to 8 characters and the sector index follows the ".fdb." suffix.
 */
static void tkit_file_sector_path(fdb_db_t db, uint32_t addr, char *path, size_t size)
{
    uint32_t sec_addr = FDB_ALIGN_DOWN(addr, db->sec_size);

    snprintf(path, size, "%s/%.8s.fdb.%u", db->storage.dir, db->name,
             (unsigned int)(sec_addr / db->sec_size));
}

struct tkit_cut_state {
    bool active;
    fdb_db_t db;
    uint32_t addr;
    char path[128];
    uint32_t offset;
    size_t len;
    uint8_t tail[TKIT_SECTOR_MAX];
};
static struct tkit_cut_state tkit_cut;

#else /* !FDB_TEST_USING_FILE_MODE */

/* FAL keeps its partition magic word private to fal_partition.c */
#define TKIT_FAL_PART_MAGIC_WORD      0x45503130u

static const struct fal_partition *tkit_fal_def_table;
static size_t tkit_fal_def_len;

static void tkit_fal_save_default(void)
{
    if (tkit_fal_def_table == NULL) {
        fal_init();
        tkit_fal_def_table = fal_get_partition_table(&tkit_fal_def_len);
    }
}

#endif /* FDB_TEST_USING_FILE_MODE */

void tkit_storage_init(struct tkit_storage *s, const char *name,
                       uint32_t sec_size, uint32_t max_size)
{
    memset(s, 0, sizeof(*s));
    s->name = name;
    s->sec_size = sec_size;
    s->max_size = max_size;

#if !FDB_TEST_USING_FILE_MODE
    tkit_fal_save_default();
    s->part.magic_word = TKIT_FAL_PART_MAGIC_WORD;
    strncpy(s->part.name, name, FAL_DEV_NAME_MAX - 1);
    strncpy(s->part.flash_name, TKIT_STORAGE_FLASH_NAME, FAL_DEV_NAME_MAX - 1);
    s->part.offset = 0;
    s->part.len = max_size;
#endif
}

bool tkit_storage_format(struct tkit_storage *s)
{
#if !FDB_TEST_USING_FILE_MODE
    fal_set_partition_table_temp(&s->part, 1);
    return fal_partition_erase(&s->part, 0, s->max_size) >= 0;
#else
    tkit_dir_delete(s->name);
    if (access(s->name, 0) < 0) {
        return mkdir(s->name, 0) == 0;
    }
    return true;
#endif
}

bool tkit_storage_resize(struct tkit_storage *s, uint32_t max_size)
{
    uint32_t old_size = s->max_size;

    s->max_size = max_size;
#if !FDB_TEST_USING_FILE_MODE
    s->part.len = max_size;
    fal_set_partition_table_temp(&s->part, 1);
    if (max_size > old_size) {
        /* only the new tail is erased, the old data below stays valid */
        return fal_partition_erase(&s->part, old_size, max_size - old_size) >= 0;
    }
#endif
    return true;
}

/* the control commands of KVDB and TSDB differ, the storage only needs three */
enum tkit_storage_ctrl {
    TKIT_CTRL_SEC_SIZE,
    TKIT_CTRL_FILE_MODE,
    TKIT_CTRL_MAX_SIZE,
};

static void tkit_storage_control(fdb_db_t db, enum tkit_storage_ctrl ctrl, void *arg)
{
    if (db->type == FDB_DB_TYPE_KV) {
        int cmd = FDB_KVDB_CTRL_SET_MAX_SIZE;

        if (ctrl == TKIT_CTRL_SEC_SIZE) {
            cmd = FDB_KVDB_CTRL_SET_SEC_SIZE;
        } else if (ctrl == TKIT_CTRL_FILE_MODE) {
            cmd = FDB_KVDB_CTRL_SET_FILE_MODE;
        }
        fdb_kvdb_control((fdb_kvdb_t)db, cmd, arg);
    } else {
        int cmd = FDB_TSDB_CTRL_SET_MAX_SIZE;

        if (ctrl == TKIT_CTRL_SEC_SIZE) {
            cmd = FDB_TSDB_CTRL_SET_SEC_SIZE;
        } else if (ctrl == TKIT_CTRL_FILE_MODE) {
            cmd = FDB_TSDB_CTRL_SET_FILE_MODE;
        }
        fdb_tsdb_control((fdb_tsdb_t)db, cmd, arg);
    }
}

void tkit_storage_apply(struct tkit_storage *s, fdb_db_t db)
{
    uint32_t sec_size = s->sec_size;

    tkit_storage_control(db, TKIT_CTRL_SEC_SIZE, &sec_size);
#if FDB_TEST_USING_FILE_MODE
    bool file_mode = true;
    uint32_t max_size = s->max_size;

    tkit_storage_control(db, TKIT_CTRL_FILE_MODE, &file_mode);
    tkit_storage_control(db, TKIT_CTRL_MAX_SIZE, &max_size);
#else
    /* the database size comes from the partition length */
    fal_set_partition_table_temp(&s->part, 1);
#endif
}

void tkit_storage_done(void)
{
#if !FDB_TEST_USING_FILE_MODE
    if (tkit_fal_def_table != NULL) {
        fal_set_partition_table_temp((struct fal_partition *)tkit_fal_def_table,
                                     tkit_fal_def_len);
    }
#endif
}

/* ------------------------------------------------------- faults / damage ---- */

#if FDB_TEST_USING_FILE_MODE

bool tkit_fault_write_set(fdb_db_t db, uint32_t addr, size_t size)
{
    (void)db;
    (void)addr;
    (void)size;
    return false;
}

bool tkit_fault_read_cut(fdb_db_t db, uint32_t addr)
{
    uint32_t sec = FDB_ALIGN_DOWN(addr, db->sec_size);
    uint32_t offset = addr - sec;
    size_t len;
    int fd, n;

    if (db->sec_size > TKIT_SECTOR_MAX || tkit_cut.active) {
        return false;
    }
    len = db->sec_size - offset;
    if (len == 0) {
        return false;
    }

    tkit_file_sector_path(db, addr, tkit_cut.path, sizeof(tkit_cut.path));
    fd = open(tkit_cut.path, O_RDWR);
    if (fd < 0) {
        return false;
    }
    /* the file can no longer be read past the cut, save the tail to put it back */
    if (lseek(fd, (off_t)offset, SEEK_SET) < 0) {
        close(fd);
        return false;
    }
    n = read(fd, tkit_cut.tail, len);
    if (n < 0 || (size_t)n != len || ftruncate(fd, (off_t)offset) != 0) {
        close(fd);
        return false;
    }
    close(fd);

    tkit_cut.active = true;
    tkit_cut.db = db;
    tkit_cut.addr = addr;
    tkit_cut.offset = offset;
    tkit_cut.len = len;
#if FDB_USING_READ_CACHE
    _fdb_read_cache_invalidate(db, addr);
#endif
    return true;
}

void tkit_fault_clear(void)
{
    int fd, n;

    tkit_program_watch_clear();
    if (!tkit_cut.active) {
        return;
    }
    fd = open(tkit_cut.path, O_RDWR);
    if (fd >= 0) {
        if (lseek(fd, (off_t)tkit_cut.offset, SEEK_SET) >= 0) {
            n = write(fd, tkit_cut.tail, tkit_cut.len);
            (void)n;
        }
        close(fd);
    }
#if FDB_USING_READ_CACHE
    _fdb_read_cache_invalidate(tkit_cut.db, tkit_cut.addr);
#endif
    tkit_cut.active = false;
    tkit_cut.db = NULL;
}

#else /* !FDB_TEST_USING_FILE_MODE */

bool tkit_fault_read_cut(fdb_db_t db, uint32_t addr)
{
#if defined(FDB_TEST_USING_FLASH_SIM)
    uint32_t sec_end;

    if (db->storage.part == NULL) {
        return false;
    }
    sec_end = FDB_ALIGN_DOWN(addr, db->sec_size) + db->sec_size;
    flash_sim_fault_set(FLASH_SIM_FAULT_READ,
                        db->storage.part->offset + (long)addr,
                        (size_t)(sec_end - addr));
#if FDB_USING_READ_CACHE
    _fdb_read_cache_invalidate(db, addr);
#endif
    return true;
#else
    (void)db;
    (void)addr;
    return false;
#endif
}

bool tkit_fault_write_set(fdb_db_t db, uint32_t addr, size_t size)
{
#if defined(FDB_TEST_USING_FLASH_SIM)
    if (db->storage.part == NULL || size == 0) {
        return false;
    }
    flash_sim_fault_set(FLASH_SIM_FAULT_WRITE,
                        db->storage.part->offset + (long)addr, size);
    return true;
#else
    (void)db;
    (void)addr;
    (void)size;
    return false;
#endif
}

void tkit_fault_clear(void)
{
    tkit_program_watch_clear();
#if defined(FDB_TEST_USING_FLASH_SIM)
    flash_sim_fault_clear();
#endif
}

#endif /* FDB_TEST_USING_FILE_MODE */

/* --------------------------------------------------- program watch ---- */

#if !FDB_TEST_USING_FILE_MODE && defined(FDB_TEST_USING_FLASH_SIM)

#define TKIT_PROGRAM_WATCH_MAX        FDB_WG_ALIGN(1)

struct tkit_program_watch {
    bool active;
    long offset;
    size_t size;
    uint8_t data[TKIT_PROGRAM_WATCH_MAX];
    size_t hits;
    int (*orig_write)(long offset, const uint8_t *buf, size_t size);
};

static struct tkit_program_watch tkit_watch;

static int tkit_watch_write(long offset, const uint8_t *buf, size_t size)
{
    if (tkit_watch.active && offset == tkit_watch.offset &&
        size == tkit_watch.size && memcmp(buf, tkit_watch.data, size) == 0) {
        tkit_watch.hits++;
    }
    return tkit_watch.orig_write(offset, buf, size);
}

void tkit_program_watch(fdb_db_t db, uint32_t addr, const void *buf, size_t size)
{
    const struct fal_flash_dev *flash_dev;
    struct fal_flash_dev *editable;

    tkit_program_watch_clear();
    if (db->storage.part == NULL || buf == NULL || size == 0 ||
        size > sizeof(tkit_watch.data)) {
        return;
    }
    flash_dev = fal_flash_device_find(TKIT_STORAGE_FLASH_NAME);
    if (flash_dev == NULL || flash_dev->ops.write == NULL) {
        return;
    }
    /* flash_sim_dev lives in writable memory; tkit_program_watch_clear() puts
     * the original pointer back before any other test runs */
    editable = (struct fal_flash_dev *)(uintptr_t)flash_dev;
    tkit_watch.offset = (long)db->storage.part->offset + (long)addr;
    tkit_watch.size = size;
    memcpy(tkit_watch.data, buf, size);
    tkit_watch.hits = 0;
    tkit_watch.orig_write = editable->ops.write;
    tkit_watch.active = true;
    editable->ops.write = tkit_watch_write;
}

size_t tkit_program_watch_hits(void)
{
    return tkit_watch.hits;
}

void tkit_program_watch_clear(void)
{
    struct fal_flash_dev *editable;

    if (!tkit_watch.active) {
        return;
    }
    editable = (struct fal_flash_dev *)(uintptr_t)fal_flash_device_find(TKIT_STORAGE_FLASH_NAME);
    if (editable != NULL) {
        editable->ops.write = tkit_watch.orig_write;
    }
    tkit_watch.active = false;
}

#else

void tkit_program_watch(fdb_db_t db, uint32_t addr, const void *buf, size_t size)
{
    (void)db;
    (void)addr;
    (void)buf;
    (void)size;
}

size_t tkit_program_watch_hits(void)
{
    return 0;
}

void tkit_program_watch_clear(void)
{
}

#endif /* !FDB_TEST_USING_FILE_MODE && defined(FDB_TEST_USING_FLASH_SIM) */

fdb_err_t tkit_patch_bytes(fdb_db_t db, uint32_t addr, const void *buf, size_t len)
{
    static uint8_t sec_img[TKIT_SECTOR_MAX];
    uint32_t sec, offset;
    fdb_err_t result;

    if (db->sec_size == 0 || db->sec_size > sizeof(sec_img)) {
        return FDB_WRITE_ERR;
    }
    sec = FDB_ALIGN_DOWN(addr, db->sec_size);
    offset = addr - sec;
    if (len > db->sec_size - offset) {
        return FDB_WRITE_ERR;
    }

    result = _fdb_flash_read(db, sec, sec_img, db->sec_size);
    if (result != FDB_NO_ERR) {
        return result;
    }
    memcpy(sec_img + offset, buf, len);
    result = _fdb_flash_erase(db, sec, db->sec_size);
    if (result != FDB_NO_ERR) {
        return result;
    }
    return _fdb_flash_write(db, sec, sec_img, db->sec_size, true);
}
