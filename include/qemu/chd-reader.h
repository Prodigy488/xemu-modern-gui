/*
 * Minimal read-only reader for flat DVD CHD images created by chdman.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QEMU_CHD_READER_H
#define QEMU_CHD_READER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XemuChdIO {
    /* Return the compressed file size, or UINT64_MAX on error. */
    uint64_t (*get_size)(void *opaque);

    /* Read exactly length bytes. Return 0 on success and -1 on error. */
    int (*pread)(void *opaque, uint64_t offset, void *buffer, size_t length);
} XemuChdIO;

typedef struct XemuChdReader XemuChdReader;

/*
 * Open a chdman createdvd image. The caller retains ownership of the I/O
 * context and must keep it alive until xemu_chd_reader_close().
 */
XemuChdReader *xemu_chd_reader_open(const XemuChdIO *io, void *opaque,
                                    char *error, size_t error_size);
void xemu_chd_reader_close(XemuChdReader *reader);

uint64_t xemu_chd_reader_size(const XemuChdReader *reader);

/* Readers are not thread-safe; callers must serialize access to each one. */
int xemu_chd_reader_pread(XemuChdReader *reader, uint64_t offset, void *buffer,
                          size_t length, char *error, size_t error_size);

#ifdef __cplusplus
}
#endif

#endif
