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
