/*
 * Minimal read-only reader for flat DVD CHD images created by chdman.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "qemu/osdep.h"
#include "qemu/chd-reader.h"

#include <libchdr/chd.h>

#include <stdarg.h>

#define CHD_DVD_SECTOR_SIZE 2048
#define CHD_MAX_HUNK_SIZE (1024 * 1024)

struct XemuChdReader {
    XemuChdIO io;
    void *opaque;
    uint64_t position;
    chd_file *chd;
    uint8_t *hunk_buffer;
    uint32_t hunk_bytes;
    uint32_t current_hunk;
    uint64_t logical_bytes;
};

static void chd_set_error(char *error, size_t error_size, const char *fmt, ...)
    G_GNUC_PRINTF(3, 4);

static void chd_set_error(char *error, size_t error_size, const char *fmt, ...)
{
    va_list ap;

    if (!error || error_size == 0) {
        return;
    }

    va_start(ap, fmt);
    vsnprintf(error, error_size, fmt, ap);
    va_end(ap);
}

static uint64_t chd_core_size(void *opaque)
{
    XemuChdReader *reader = opaque;

    return reader->io.get_size(reader->opaque);
}

static size_t chd_core_read(void *ptr, size_t size, size_t nmemb, void *opaque)
{
    XemuChdReader *reader = opaque;
    size_t bytes;

    if (size == 0 || nmemb == 0 || nmemb > SIZE_MAX / size) {
        return 0;
    }
    bytes = size * nmemb;
    if (reader->position > UINT64_MAX - bytes ||
        reader->io.pread(reader->opaque, reader->position, ptr, bytes) < 0) {
        return 0;
    }

    reader->position += bytes;
    return nmemb;
}

static int chd_core_close(void *opaque)
{
    /* The caller owns the I/O context. */
    return 0;
}

static int chd_core_seek(void *opaque, int64_t offset, int whence)
{
    XemuChdReader *reader = opaque;
    uint64_t base;
    uint64_t position;

    switch (whence) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = reader->position;
        break;
    case SEEK_END:
        base = chd_core_size(reader);
        if (base == UINT64_MAX) {
            return -1;
        }
        break;
    default:
        return -1;
    }

    if (offset < 0) {
        uint64_t magnitude = (uint64_t)(-(offset + 1)) + 1;

        if (magnitude > base) {
            return -1;
        }
        position = base - magnitude;
    } else {
        if (base > UINT64_MAX - (uint64_t)offset) {
            return -1;
        }
        position = base + (uint64_t)offset;
    }

    reader->position = position;
    return 0;
}

static const core_file_callbacks chd_core_callbacks = {
    .fsize = chd_core_size,
    .fread = chd_core_read,
    .fclose = chd_core_close,
    .fseek = chd_core_seek,
};

static bool chd_parent_sha1_present(const chd_header *header)
{
    size_t i;

    for (i = 0; i < sizeof(header->parentsha1); i++) {
        if (header->parentsha1[i] != 0) {
            return true;
        }
    }
    return false;
}

XemuChdReader *xemu_chd_reader_open(const XemuChdIO *io, void *opaque,
                                    char *error, size_t error_size)
{
    XemuChdReader *reader;
    const chd_header *header;
    chd_error cerr;
    uint8_t metadata[16];
    uint32_t metadata_length = 0;
    uint32_t metadata_tag = 0;
    uint8_t metadata_flags = 0;

    if (error && error_size > 0) {
        error[0] = '\0';
    }
    if (!io || !io->get_size || !io->pread) {
        chd_set_error(error, error_size, "Invalid CHD I/O callbacks");
        return NULL;
    }

    reader = calloc(1, sizeof(*reader));
    if (!reader) {
        chd_set_error(error, error_size, "Out of memory opening CHD");
        return NULL;
    }
    reader->io = *io;
    reader->opaque = opaque;
    reader->current_hunk = UINT32_MAX;

    cerr = chd_open_core_file_callbacks(&chd_core_callbacks, reader,
                                        CHD_OPEN_READ, NULL, &reader->chd);
    if (cerr != CHDERR_NONE) {
        if (cerr == CHDERR_REQUIRES_PARENT) {
            chd_set_error(error, error_size,
                          "Delta CHD images with a parent are not supported");
        } else {
            chd_set_error(error, error_size, "Cannot open CHD: %s",
                          chd_error_string(cerr));
        }
        goto fail;
    }

    header = chd_get_header(reader->chd);
    if (header->version != 5 || header->unitbytes != CHD_DVD_SECTOR_SIZE ||
        chd_parent_sha1_present(header)) {
        chd_set_error(error, error_size,
                      "Only standalone CHD version 5 DVD images are supported");
        goto fail;
    }
    if (header->hunkbytes == 0 || header->hunkbytes > CHD_MAX_HUNK_SIZE ||
        header->hunkbytes % CHD_DVD_SECTOR_SIZE != 0) {
        chd_set_error(error, error_size, "Invalid CHD hunk size: %u",
                      header->hunkbytes);
        goto fail;
    }
    if (header->logicalbytes == 0 || header->logicalbytes > INT64_MAX ||
        header->logicalbytes % CHD_DVD_SECTOR_SIZE != 0) {
        chd_set_error(error, error_size, "Invalid CHD logical size: %" PRIu64,
                      header->logicalbytes);
        goto fail;
    }

    cerr = chd_get_metadata(reader->chd, DVD_METADATA_TAG, 0, metadata,
                            sizeof(metadata), &metadata_length, &metadata_tag,
                            &metadata_flags);
    if (cerr != CHDERR_NONE || metadata_tag != DVD_METADATA_TAG) {
        chd_set_error(error, error_size,
                      "Not a chdman createdvd image (DVD metadata missing)");
        goto fail;
    }

    reader->hunk_buffer = malloc(header->hunkbytes);
    if (!reader->hunk_buffer) {
        chd_set_error(error, error_size, "Out of memory reading CHD");
        goto fail;
    }
    reader->hunk_bytes = header->hunkbytes;
    reader->logical_bytes = header->logicalbytes;
    return reader;

fail:
    if (reader->chd) {
        chd_close(reader->chd);
    }
    free(reader->hunk_buffer);
    free(reader);
    return NULL;
}

void xemu_chd_reader_close(XemuChdReader *reader)
{
    if (!reader) {
        return;
    }

    chd_close(reader->chd);
    free(reader->hunk_buffer);
    free(reader);
}

uint64_t xemu_chd_reader_size(const XemuChdReader *reader)
{
    return reader ? reader->logical_bytes : 0;
}

int xemu_chd_reader_pread(XemuChdReader *reader, uint64_t offset, void *buffer,
                          size_t length, char *error, size_t error_size)
{
    size_t done = 0;

    if (error && error_size > 0) {
        error[0] = '\0';
    }
    if (!reader || (!buffer && length != 0)) {
        chd_set_error(error, error_size, "Invalid CHD read arguments");
        return -1;
    }
    if (length == 0) {
        return 0;
    }
    if (offset > reader->logical_bytes ||
        length > reader->logical_bytes - offset) {
        chd_set_error(error, error_size, "CHD read past end of image");
        return -1;
    }

    while (done < length) {
        uint64_t position = offset + done;
        uint64_t hunk_number = position / reader->hunk_bytes;
        size_t hunk_offset = position % reader->hunk_bytes;
        size_t chunk =
            MIN(length - done, (size_t)reader->hunk_bytes - hunk_offset);
        chd_error cerr;

        if (hunk_number > UINT32_MAX) {
            chd_set_error(error, error_size, "CHD hunk number is too large");
            return -1;
        }
        if (reader->current_hunk != (uint32_t)hunk_number) {
            cerr = chd_read(reader->chd, (uint32_t)hunk_number,
                            reader->hunk_buffer);
            if (cerr != CHDERR_NONE) {
                chd_set_error(error, error_size, "CHD read failed: %s",
                              chd_error_string(cerr));
                return -1;
            }
            reader->current_hunk = (uint32_t)hunk_number;
        }

        memcpy((uint8_t *)buffer + done, reader->hunk_buffer + hunk_offset,
               chunk);
        done += chunk;
    }

    return 0;
}
