// SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-HDF5

// This file may be used, modified, and distributed under either GPL-3.0-only
// or the HDF5 license, at the recipient's option. LicenseRef-HDF5 is the HDF5 license
// as HDF5 ships it, licenses/hdf5.txt.

// A pass-through file driver over HDF5's own sec2 driver, for a file system that runs full (or a quota
// that is reached) while a file is written.
//
// HDF5 has no handling of a failed write: the metadata still held in memory cannot be written at
// H5Fclose(), the close fails half way, and the library keeps the file's objects and memory for the rest
// of the process - one more with every such file, and at exit "HDF5: infinite loop closing library".
// Writes issued after the first failure can also be accepted into HDF5's buffers and only be lost at
// the close. A writer that has to go on with the next collection cannot live with either.
//
// What the driver does:
//  - the first failed write, flush or truncate marks the file as poisoned (and calls the callback);
//  - every later read or write of a poisoned file fails at once, with the first error's errno;
//  - between H5FD_poison_sec2_begin_fail_pass() and ..._end_fail_pass(), put around H5Fclose(), the
//    failing calls report success instead, so that the close runs to its end and releases everything;
//    the error is then taken from H5FD_poison_sec2_get_last_error(). HDF5File::Close() does this.
// The file left behind is incomplete and is not meant to be read.
//
// Checked with HDF5 2.2.0 and 2.3.1: both need it (tests/jfjoch_hdf5_enospc_test.cpp fails without it).
// Background: https://forum.hdfgroup.org/t/how-to-properly-close-hdf-files-when-disk-is-full/11714

#ifndef H5FD_POISON_SEC2_H
#define H5FD_POISON_SEC2_H

#include <hdf5.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*H5FD_poison_sec2_cb_t)(
    const char *filename,
    const char *operation,
    int error_number,
    void *user_data
);

hid_t H5FD_poison_sec2_init(void);

herr_t H5Pset_fapl_poison_sec2(hid_t fapl_id);

herr_t H5FD_poison_sec2_set_callback(
    H5FD_poison_sec2_cb_t cb,
    void *user_data
);

herr_t H5FD_poison_sec2_begin_fail_pass(void);
herr_t H5FD_poison_sec2_end_fail_pass(void);

/*
 * Returns:
 *   1  if an error is available
 *   0  if no error has been recorded since the last begin_fail_pass()
 *  -1  on invalid arguments
 *
 * filename and operation point to internal storage and remain valid until
 * the next H5FD_poison_sec2_begin_fail_pass() or recorded VFD error.
 */
int H5FD_poison_sec2_get_last_error(
    const char **filename,
    const char **operation,
    int *error_number
);

#ifdef __cplusplus
}
#endif

#endif /* H5FD_POISON_SEC2_H */