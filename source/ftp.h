// This file is under the terms of the unlicense (https://github.com/DavidBuchanan314/ftpd/blob/master/LICENSE)

#pragma once

#include <stdbool.h>

/*! Loop status */
typedef enum
{
    LOOP_CONTINUE, /*!< Continue looping */
    LOOP_RESTART,  /*!< Reinitialize */
    LOOP_EXIT,     /*!< Terminate looping */
} loop_status_t;

typedef struct ftp_session_t ftp_session_t;

void ftp_pre_init(void);
int ftp_init(void);
loop_status_t ftp_loop(void);
void ftp_exit(void);
void ftp_post_exit(void);
/*! True while any session is inside a data transfer, used to poll faster. */
bool ftp_has_active_transfer(void);
