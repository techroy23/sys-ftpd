/* Shared between the sys-ftpd sysmodule (writer) and the overlay (reader).
 *
 * The sysmodule writes this structure to SYSFTPD_STATUS_PATH_SDMC while a
 * file transfer is running, at most four times per second, and once more when
 * the transfer ends. The overlay polls the file and draws the HUD from it.
 * Keeping it a plain file avoids any IPC between the sysmodule and the
 * applet: either side can be restarted or absent without breaking the other.
 */
#pragma once

#include <stdint.h>

#define SYSFTPD_STATUS_MAGIC 0x53465450u /* "SFTP" */
#define SYSFTPD_STATUS_VERSION 1u

#define SYSFTPD_STATUS_PATH_LEN 256
#define SYSFTPD_STATUS_NAME_LEN 128

#define SYSFTPD_FILES_UNKNOWN 0xFFFFFFFFu

#define SYSFTPD_STATUS_PATH "/config/sys-ftpd/status.bin"
#define SYSFTPD_STATUS_PATH_SDMC "sdmc:/config/sys-ftpd/status.bin"

typedef struct sysftpd_transfer_status
{
    uint32_t magic;   /* SYSFTPD_STATUS_MAGIC */
    uint32_t version; /* SYSFTPD_STATUS_VERSION */

    uint64_t written_tick_ns; /* armGetSystemTick() converted to ns, when written */

    uint32_t active;    /* 1 while a file transfer is running, 0 when idle */
    uint32_t is_upload; /* 1 = STOR (PC to console), 0 = RETR (console to PC) */

    uint64_t file_size;           /* total size of the current file, 0 when unknown (STOR) */
    uint64_t file_done;           /* bytes of the current file transferred so far */
    uint64_t session_done_bytes;  /* bytes transferred in this control session */
    uint64_t speed_bytes_per_sec; /* smoothed rate over the last second or so */

    uint32_t files_done; /* completed file transfers in this control session */
    uint32_t files_left; /* files left to fetch from the last listing, SYSFTPD_FILES_UNKNOWN if unknown */

    char path[SYSFTPD_STATUS_PATH_LEN]; /* full path of the current file, /switch/foo.nsp */
    char name[SYSFTPD_STATUS_NAME_LEN]; /* file name only */
} sysftpd_transfer_status_t;
