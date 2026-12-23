/*
 * QEMU block driver for flat DVD CHD images created by chdman.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "qemu/osdep.h"
#include "qemu/chd-reader.h"
#include "qapi/error.h"
#include "block/block-io.h"
#include "block/block_int.h"
#include "qemu/error-report.h"
#include "qemu/module.h"

typedef struct BDRVChdState {
    CoMutex lock;
    XemuChdReader *reader;
} BDRVChdState;

static int chd_probe(const uint8_t *buf, int buf_size, const char *filename)
{
    return buf_size >= 8 && memcmp(buf, "MComprHD", 8) == 0 ? 100 : 0;
}

static uint64_t chd_io_get_size(void *opaque)
{
    BdrvChild *file = opaque;
    int64_t size = bdrv_getlength(file->bs);

    return size < 0 ? UINT64_MAX : (uint64_t)size;
}

static int chd_io_pread(void *opaque, uint64_t offset, void *buffer,
                        size_t length)
{
    BdrvChild *file = opaque;

    if (offset > INT64_MAX || length > INT64_MAX) {
        return -1;
    }
    return bdrv_pread(file, offset, length, buffer, 0) < 0 ? -1 : 0;
}

static int chd_open(BlockDriverState *bs, QDict *options, int flags,
                    Error **errp)
{
    BDRVChdState *s = bs->opaque;
    static const XemuChdIO io = {
        .get_size = chd_io_get_size,
        .pread = chd_io_pread,
    };
    char error[256];
    uint64_t size;
    int ret;

    GLOBAL_STATE_CODE();

    bdrv_graph_rdlock_main_loop();
    ret = bdrv_apply_auto_read_only(bs, NULL, errp);
    bdrv_graph_rdunlock_main_loop();
    if (ret < 0) {
        return ret;
    }

    ret = bdrv_open_file_child(NULL, options, "file", bs, errp);
    if (ret < 0) {
        return ret;
    }

    GRAPH_RDLOCK_GUARD_MAINLOOP();

    s->reader = xemu_chd_reader_open(&io, bs->file, error, sizeof(error));
    if (!s->reader) {
        error_setg(errp, "%s", error);
        return -EINVAL;
    }

    size = xemu_chd_reader_size(s->reader);
    bs->total_sectors = size / BDRV_SECTOR_SIZE;
    qemu_co_mutex_init(&s->lock);
    return 0;
}

static void chd_close(BlockDriverState *bs)
{
    BDRVChdState *s = bs->opaque;

    xemu_chd_reader_close(s->reader);
    s->reader = NULL;
}

static void chd_refresh_limits(BlockDriverState *bs, Error **errp)
{
    bs->bl.request_alignment = BDRV_SECTOR_SIZE;
}

static int coroutine_fn GRAPH_RDLOCK chd_co_preadv(BlockDriverState *bs,
                                                   int64_t offset,
                                                   int64_t bytes,
                                                   QEMUIOVector *qiov,
                                                   BdrvRequestFlags flags)
{
    BDRVChdState *s = bs->opaque;
    uint8_t buffer[2048];
    int64_t done = 0;
    int ret = 0;

    if (offset < 0 || bytes < 0) {
        return -EINVAL;
    }
    assert(QEMU_IS_ALIGNED(offset, BDRV_SECTOR_SIZE));
    assert(QEMU_IS_ALIGNED(bytes, BDRV_SECTOR_SIZE));

    qemu_co_mutex_lock(&s->lock);
    while (done < bytes) {
        size_t chunk = MIN((int64_t)sizeof(buffer), bytes - done);
        char error[256];

        if (xemu_chd_reader_pread(s->reader, offset + done, buffer, chunk,
                                  error, sizeof(error)) < 0) {
            error_report("chd: %s", error);
            ret = -EIO;
            break;
        }
        qemu_iovec_from_buf(qiov, done, buffer, chunk);
        done += chunk;
    }
    qemu_co_mutex_unlock(&s->lock);
    return ret;
}

static int coroutine_fn GRAPH_RDLOCK chd_co_pwritev(BlockDriverState *bs,
                                                    int64_t offset,
                                                    int64_t bytes,
                                                    QEMUIOVector *qiov,
                                                    BdrvRequestFlags flags)
{
    return -EROFS;
}

static BlockDriver bdrv_chd = {
    .format_name = "chd",
    .instance_size = sizeof(BDRVChdState),
    .bdrv_probe = chd_probe,
    .bdrv_open = chd_open,
    .bdrv_close = chd_close,
    .bdrv_child_perm = bdrv_default_perms,
    .bdrv_refresh_limits = chd_refresh_limits,
    .bdrv_co_preadv = chd_co_preadv,
    .bdrv_co_pwritev = chd_co_pwritev,
    .is_format = true,
};

static void bdrv_chd_init(void)
{
    bdrv_register(&bdrv_chd);
}

block_init(bdrv_chd_init);
