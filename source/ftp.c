// This file is under the terms of the unlicense (https://github.com/DavidBuchanan314/ftpd/blob/master/LICENSE)

#define ENABLE_LOGGING 1
/* This FTP server implementation is based on RFC 959,
 * (https://tools.ietf.org/html/rfc959), RFC 3659
 * (https://tools.ietf.org/html/rfc3659) and suggested implementation details
 * from https://cr.yp.to/ftp/filesystem.html
 */
#include "ftp.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <malloc.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#ifdef _3DS
#    include <3ds.h>
#    define lstat stat
#elif defined(__SWITCH__)
#    include <switch.h>
#    define lstat stat
#else
#    include <stdbool.h>
#    define BIT(x) (1 << (x))
#endif
#include "console.h"
#include "led.h"
#include "util.h"
#include "status.h"

/* [HUD] enabled: -> on-screen Ultrahand toast while a transfer runs */
static bool g_hud_enabled = true;

void
ftp_set_hud_enabled(bool enabled)
{
    g_hud_enabled = enabled;
}

#define POLL_UNKNOWN (~(POLLIN | POLLPRI | POLLOUT))

#define XFER_BUFFERSIZE 0x10000
#define FILE_BUFFERSIZE 0x40000
#define CMD_BUFFERSIZE 0x1000

int LISTEN_PORT;
/* Default port when config.ini leaves it out or holds a bad value. 5111 keeps
 * clear of the Sphaira / ftpsrv FTP (5000) and of ftpd (5001) on the same
 * console. */
#define DEFAULT_LISTEN_PORT 5111
#ifdef _3DS
#    define DATA_PORT (LISTEN_PORT + 1)
#else
#    define DATA_PORT 0 /* ephemeral port */
#endif

#include "minIni.h"
#include <assert.h>

int Callback(const char* section, const char* key, const char* value, void* userdata)
{
    (void)userdata; /* this parameter is not used in this example */
    printf("    [%s]\t%s=%s\n", section, key, value);
    return 1;
}

#define FTP_DECLARE(x) static void x(ftp_session_t* session, const char* args)
FTP_DECLARE(ABOR);
FTP_DECLARE(ALLO);
FTP_DECLARE(APPE);
FTP_DECLARE(CDUP);
FTP_DECLARE(CWD);
FTP_DECLARE(DELE);
FTP_DECLARE(FEAT);
FTP_DECLARE(HELP);
FTP_DECLARE(LIST);
FTP_DECLARE(MDTM);
FTP_DECLARE(MKD);
FTP_DECLARE(MLSD);
FTP_DECLARE(MLST);
FTP_DECLARE(MODE);
FTP_DECLARE(NLST);
FTP_DECLARE(NOOP);
FTP_DECLARE(OPTS);
FTP_DECLARE(PASS);
FTP_DECLARE(PASV);
FTP_DECLARE(PORT);
FTP_DECLARE(PWD);
FTP_DECLARE(QUIT);
FTP_DECLARE(REST);
FTP_DECLARE(RETR);
FTP_DECLARE(RMD);
FTP_DECLARE(RNFR);
FTP_DECLARE(RNTO);
FTP_DECLARE(SIZE);
FTP_DECLARE(STAT);
FTP_DECLARE(STOR);
FTP_DECLARE(STOU);
FTP_DECLARE(STRU);
FTP_DECLARE(SYST);
FTP_DECLARE(TYPE);
FTP_DECLARE(USER);

/*! session state */
typedef enum
{
    COMMAND_STATE,       /*!< waiting for a command */
    DATA_CONNECT_STATE,  /*!< waiting for connection after PASV command */
    DATA_TRANSFER_STATE, /*!< data transfer in progress */
} session_state_t;

/*! ftp_session_set_state flags */
typedef enum
{
    CLOSE_PASV = BIT(0), /*!< Close the pasv_fd */
    CLOSE_DATA = BIT(1), /*!< Close the data_fd */
} set_state_flags_t;

/*! ftp_session_t flags */
typedef enum
{
    SESSION_BINARY = BIT(0), /*!< data transfers in binary mode */
    SESSION_PASV = BIT(1),   /*!< have pasv_addr ready for data transfer command */
    SESSION_PORT = BIT(2),   /*!< have peer_addr ready for data transfer command */
    SESSION_RECV = BIT(3),   /*!< data transfer in source mode */
    SESSION_SEND = BIT(4),   /*!< data transfer in sink mode */
    SESSION_RENAME = BIT(5), /*!< last command was RNFR and buffer contains path */
    SESSION_URGENT = BIT(6), /*!< in telnet urgent mode */
} session_flags_t;

/*! ftp_xfer_dir mode */
typedef enum
{
    XFER_DIR_LIST, /*!< Long list */
    XFER_DIR_MLSD, /*!< Machine list directory */
    XFER_DIR_MLST, /*!< Machine list */
    XFER_DIR_NLST, /*!< Short list */
    XFER_DIR_STAT, /*!< Stat command */
} xfer_dir_mode_t;

typedef enum
{
    SESSION_MLST_TYPE = BIT(0),
    SESSION_MLST_SIZE = BIT(1),
    SESSION_MLST_MODIFY = BIT(2),
    SESSION_MLST_PERM = BIT(3),
    SESSION_MLST_UNIX_MODE = BIT(4),
} session_mlst_flags_t;

/*! ftp session */
struct ftp_session_t
{
    char cwd[4096];                  /*!< current working directory */
    char lwd[4096];                  /*!< list working directory */
    struct sockaddr_in peer_addr;    /*!< peer address for data connection */
    struct sockaddr_in pasv_addr;    /*!< listen address for PASV connection */
    int cmd_fd;                      /*!< socket for command connection */
    int pasv_fd;                     /*!< listen socket for PASV */
    int data_fd;                     /*!< socket for data transfer */
    time_t timestamp;                /*!< time from last command */
    session_flags_t flags;           /*!< session flags */
    xfer_dir_mode_t dir_mode;        /*!< dir transfer mode */
    session_mlst_flags_t mlst_flags; /*!< session MLST flags */
    session_state_t state;           /*!< session state */
    ftp_session_t* next;             /*!< link to next session */
    ftp_session_t* prev;             /*!< link to prev session */

    loop_status_t (*transfer)(ftp_session_t*); /*! data transfer callback */
    char buffer[XFER_BUFFERSIZE];              /*! persistent data between callbacks */
    char file_buffer[FILE_BUFFERSIZE];         /*! stdio file buffer */
    char cmd_buffer[CMD_BUFFERSIZE];           /*! command buffer */
    size_t bufferpos;                          /*! persistent buffer position between callbacks */
    size_t buffersize;                         /*! persistent buffer size between callbacks */
    size_t cmd_buffersize;
    uint64_t filepos;  /*! persistent file position between callbacks */
    uint64_t filesize; /*! persistent file size between callbacks */
    FILE* fp;          /*! persistent open file pointer between callbacks */
    DIR* dp;           /*! persistent open directory pointer between callbacks */
    /* transfer status for the overlay (see status.h) */
    bool xfer_is_upload;                     /*!< current file transfer goes PC -> console */
    uint32_t xfer_files_done;                /*!< completed file transfers this session */
    uint32_t xfer_listed_files;              /*!< files in the last directory listing */
    uint32_t xfer_listed_done;               /*!< transfers completed since that listing */
    uint32_t xfer_list_count;                /*!< entries counted in the listing in progress */
    uint64_t xfer_session_bytes;             /*!< bytes of completed files this session */
    char xfer_path[SYSFTPD_STATUS_PATH_LEN]; /*!< path of the current file */
    char xfer_name[SYSFTPD_STATUS_NAME_LEN]; /*!< name of the current file */
    bool user_ok;
    bool pass_ok;
    bool led;
};

/*! ftp command descriptor */
typedef struct ftp_command
{
    const char* name;                             /*!< command name */
    void (*handler)(ftp_session_t*, const char*); /*!< command callback */
} ftp_command_t;

/*! ftp command list */
static ftp_command_t ftp_commands[] =
    {
/*! ftp command */
#define FTP_COMMAND(x) \
    {                  \
#        x, x,         \
    }
/*! ftp alias */
#define FTP_ALIAS(x, y) \
    {                   \
#        x, y,          \
    }
        FTP_COMMAND(ABOR),
        FTP_COMMAND(ALLO),
        FTP_COMMAND(APPE),
        FTP_COMMAND(CDUP),
        FTP_COMMAND(CWD),
        FTP_COMMAND(DELE),
        FTP_COMMAND(FEAT),
        FTP_COMMAND(HELP),
        FTP_COMMAND(LIST),
        FTP_COMMAND(MDTM),
        FTP_COMMAND(MKD),
        FTP_COMMAND(MLSD),
        FTP_COMMAND(MLST),
        FTP_COMMAND(MODE),
        FTP_COMMAND(NLST),
        FTP_COMMAND(NOOP),
        FTP_COMMAND(OPTS),
        FTP_COMMAND(PASS),
        FTP_COMMAND(PASV),
        FTP_COMMAND(PORT),
        FTP_COMMAND(PWD),
        FTP_COMMAND(QUIT),
        FTP_COMMAND(REST),
        FTP_COMMAND(RETR),
        FTP_COMMAND(RMD),
        FTP_COMMAND(RNFR),
        FTP_COMMAND(RNTO),
        FTP_COMMAND(SIZE),
        FTP_COMMAND(STAT),
        FTP_COMMAND(STOR),
        FTP_COMMAND(STOU),
        FTP_COMMAND(STRU),
        FTP_COMMAND(SYST),
        FTP_COMMAND(TYPE),
        FTP_COMMAND(USER),
        FTP_ALIAS(XCUP, CDUP),
        FTP_ALIAS(XCWD, CWD),
        FTP_ALIAS(XMKD, MKD),
        FTP_ALIAS(XPWD, PWD),
        FTP_ALIAS(XRMD, RMD),
};
/*! number of ftp commands */
static const size_t num_ftp_commands = sizeof(ftp_commands) / sizeof(ftp_commands[0]);

static void update_free_space(void);
static bool get_session_led_setting();
static bool is_session_authenticated(ftp_session_t* session);
static void user_pass_not_set(ftp_session_t* session);

/*! compare ftp command descriptors
 *
 *  @param[in] p1 left side of comparison (ftp_command_t*)
 *  @param[in] p2 right side of comparison (ftp_command_t*)
 *
 *  @returns <0 if p1 <  p2
 *  @returns 0 if  p1 == p2
 *  @returns >0 if p1 >  p2
 */
static int
ftp_command_cmp(const void* p1,
                const void* p2)
{
    ftp_command_t* c1 = (ftp_command_t*)p1;
    ftp_command_t* c2 = (ftp_command_t*)p2;

    /* ordered by command name */
    return strcasecmp(c1->name, c2->name);
}

#ifdef _3DS
/*! SOC service buffer */
static u32* SOCU_buffer = NULL;

/*! Whether LCD is powered */
static bool lcd_power = true;

/*! aptHook cookie */
static aptHookCookie cookie;
#elif defined(__SWITCH__)

/*! appletHook cookie */
static AppletHookCookie cookie;
#endif

/*! server listen address */
static struct sockaddr_in serv_addr;
/*! listen file descriptor */
static int listenfd = -1;
#ifdef _3DS
/*! current data port */
static in_port_t data_port = DATA_PORT;
#endif
/*! list of ftp sessions */
static ftp_session_t* sessions = NULL;
/*! consecutive accept() failures on the listener, triggers a rebuild at 50 */
static unsigned consecutive_accept_failures = 0;
/*! server start time */
static time_t start_time = 0;

/*! Allocate a new data port
 *
 *  @returns next data port
 */
static in_port_t
next_data_port(void)
{
#ifdef _3DS
    if (++data_port >= 10000)
        data_port = DATA_PORT;
    return data_port;
#else
    return 0; /* ephemeral port */
#endif
}

/*! set a socket to non-blocking
 *
 *  @param[in] fd socket
 *
 *  @returns error
 */
static int
ftp_set_socket_nonblocking(int fd)
{
    int rc, flags;

    /* get the socket flags */
    flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1)
    {
        console_print(RED "fcntl: %d %s\n" RESET, errno, strerror(errno));
        return -1;
    }

    /* add O_NONBLOCK to the socket flags */
    rc = fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    if (rc != 0)
    {
        console_print(RED "fcntl: %d %s\n" RESET, errno, strerror(errno));
        return -1;
    }

    return 0;
}

/*! set socket options
 *
 *  @param[in] fd socket
 *
 *  @returns failure (always 0: options are best effort)
 */
static int
ftp_set_socket_options(int fd)
{
    int rc;
    int option = 1;

    /* Send small FTP replies and directory listings without Nagle delay.
     * This mirrors the reference ftpsrv server that Sphaira ships. */
    rc = setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &option, sizeof(option));
    if (rc != 0)
        console_print(RED "setsockopt: TCP_NODELAY %d %s\n" RESET, errno, strerror(errno));

    /* Do not force SO_SNDBUF / SO_RCVBUF here. The buffer sizes come from the
     * BSD socket configuration in main.c (4 KB initial, 64 KB maximum, grown
     * on demand), the same values the Sphaira / ftpsrv server uses. Asking
     * for a fixed 16 KB receive and send buffer per socket carved chunks out
     * of the small shared buffer pool, so after a couple of large transfers
     * the next PASV could not get buffer memory and was refused (451) until
     * the old sockets finished tearing down. */
    return 0;
}

/*! close a socket
 *
 *  @param[in] fd        socket to close
 *  @param[in] connected whether this socket is connected
 */
static void
ftp_closesocket(int fd,
                bool connected)
{
    int rc;
    struct sockaddr_in addr;
    socklen_t addrlen = sizeof(addr);
    struct pollfd pollinfo;

    //  console_print("0x%X\n", socketGetLastBsdResult());

    if (connected)
    {
        /* get peer address and print */
        rc = getpeername(fd, (struct sockaddr*)&addr, &addrlen);
        if (rc != 0)
        {
            console_print(RED "getpeername: %d %s\n" RESET, errno, strerror(errno));
            console_print(YELLOW "closing connection to fd=%d\n" RESET, fd);
        }
        else
            console_print(YELLOW "closing connection to %s:%u\n" RESET,
                          inet_ntoa(addr.sin_addr), ntohs(addr.sin_port));

        /* shutdown connection */
        rc = shutdown(fd, SHUT_WR);
        if (rc != 0)
            console_print(RED "shutdown: %d %s\n" RESET, errno, strerror(errno));

        /* wait for client to close connection */
        pollinfo.fd = fd;
        pollinfo.events = POLLIN;
        pollinfo.revents = 0;
        rc = poll(&pollinfo, 1, 250);
        if (rc < 0)
            console_print(RED "poll: %d %s\n" RESET, errno, strerror(errno));
    }

    /* Close abortively so this end never enters the TIME_WAIT state. A TCP
     * socket sitting in TIME_WAIT still owns its buffers in the BSD service
     * for tens of seconds, and those buffers come out of the small shared
     * socket pool the sysmodule registered; that is what made the next few
     * PASV attempts fail with errno 105 (ENOBUFS) after a burst of large
     * transfers. The waiting client has already finished reading (the poll
     * above waits for its FIN), so the reset costs nothing. */
    struct linger linger;
    linger.l_onoff = 1;
    linger.l_linger = 0;
    rc = setsockopt(fd, SOL_SOCKET, SO_LINGER,
                    &linger, sizeof(linger));
    if (rc != 0)
        console_print(RED "setsockopt: SO_LINGER %d %s\n" RESET,
                      errno, strerror(errno));

    /* close socket */
    rc = close(fd);
    if (rc != 0)
        console_print(RED "close: %d %s\n" RESET, errno, strerror(errno));
}

/*! close command socket on ftp session
 *
 *  @param[in] session ftp session
 */
static void
ftp_session_close_cmd(ftp_session_t* session)
{
    /* close command socket */
    if (session->cmd_fd >= 0)
        ftp_closesocket(session->cmd_fd, true);
    session->cmd_fd = -1;
}

/*! close listen socket on ftp session
 *
 *  @param[in] session ftp session
 */
static void
ftp_session_close_pasv(ftp_session_t* session)
{
    /* close pasv socket */
    if (session->pasv_fd >= 0)
    {
        console_print(YELLOW "stop listening on %s:%u\n" RESET,
                      inet_ntoa(session->pasv_addr.sin_addr),
                      ntohs(session->pasv_addr.sin_port));

        ftp_closesocket(session->pasv_fd, false);
    }

    session->pasv_fd = -1;
}

/*! close data socket on ftp session
 *
 *  @param[in] session ftp session
 */
static void
ftp_session_close_data(ftp_session_t* session)
{
    /* close data connection */
    if (session->data_fd >= 0 && session->data_fd != session->cmd_fd)
        ftp_closesocket(session->data_fd, true);
    session->data_fd = -1;

    /* clear send/recv flags */
    session->flags &= ~(SESSION_RECV | SESSION_SEND);
}

/*! close open file for ftp session
 *
 *  @param[in] session ftp session
 */
static void
ftp_session_close_file(ftp_session_t* session)
{
    int rc;

    if (session->fp != NULL)
    {
        rc = fclose(session->fp);
        if (rc != 0)
            console_print(RED "fclose: %d %s\n" RESET, errno, strerror(errno));
        /* Refresh the free-space figure once per closed file instead of on
         * every 16 KB write chunk (see ftp_session_write_file). */
        update_free_space();
    }

    session->fp = NULL;
    session->filepos = 0;
}

/*! open file for reading for ftp session
 *
 *  @param[in] session ftp session
 *
 *  @returns -1 for error
 */
static int
ftp_session_open_file_read(ftp_session_t* session)
{
    int rc;
    struct stat st;

    /* open file in read mode */
    if (!strcmp("/config/sys-ftpd/logs/ftpd.log", session->buffer))
    {
        console_print(RED "Tried to open ftpd.log for reading. That's not allowed!\n");
        return -1;
    }

    session->fp = fopen(session->buffer, "rb");
    if (session->fp == NULL)
    {
        console_print(RED "fopen '%s': %d %s\n" RESET, session->buffer, errno, strerror(errno));
        return -1;
    }

    /* it's okay if this fails */
    errno = 0;
    rc = setvbuf(session->fp, session->file_buffer, _IOFBF, FILE_BUFFERSIZE);
    if (rc != 0)
    {
        console_print(RED "setvbuf: %d %s\n" RESET, errno, strerror(errno));
    }

    /* get the file size */
    rc = fstat(fileno(session->fp), &st);
    if (rc != 0)
    {
        console_print(RED "fstat '%s': %d %s\n" RESET, session->buffer, errno, strerror(errno));
        return -1;
    }
    session->filesize = st.st_size;

    if (session->filepos != 0)
    {
        rc = fseek(session->fp, session->filepos, SEEK_SET);
        if (rc != 0)
        {
            console_print(RED "fseek '%s': %d %s\n" RESET, session->buffer, errno, strerror(errno));
            return -1;
        }
    }

    return 0;
}

/*! read from an open file for ftp session
 *
 *  @param[in] session ftp session
 *
 *  @returns bytes read
 */
static ssize_t
ftp_session_read_file(ftp_session_t* session)
{
    ssize_t rc;

    /* read file at current position */
    rc = fread(session->buffer, 1, sizeof(session->buffer), session->fp);
    if (rc < 0)
    {
        console_print(RED "fread: %d %s\n" RESET, errno, strerror(errno));
        return -1;
    }

    /* adjust file position */
    session->filepos += rc;

    return rc;
}

/*! open file for writing for ftp session
 *
 *  @param[in] session ftp session
 *  @param[in] append  whether to append
 *
 *  @returns -1 for error
 *
 *  @note truncates file
 */
static int
ftp_session_open_file_write(ftp_session_t* session,
                            bool append)
{
    int rc;
    const char* mode = "wb";

    if (!strcmp("/config/sys-ftpd/logs/ftpd.log", session->buffer))
    {
        console_print(RED "Tried to open ftpd.log for writing. That's not allowed!");
        return -1;
    }

    /* upload size is unknown to the server until the transfer ends */
    session->filesize = 0;

    if (append)
        mode = "ab";
    else if (session->filepos != 0)
    {
        mode = "r+b";
    }

    if (!append)
    {
        unlink(session->buffer);
        // Opening an exisiting file for writing can apparently result in corruption D:
    }

    /* open file in write mode */
    session->fp = fopen(session->buffer, mode);
    if (session->fp == NULL)
    {
        console_print(RED "fopen '%s': %d %s\n" RESET, session->buffer, errno, strerror(errno));
        return -1;
    }

    update_free_space();

    /* it's okay if this fails */
    errno = 0;
    rc = setvbuf(session->fp, session->file_buffer, _IOFBF, FILE_BUFFERSIZE);
    if (rc != 0)
    {
        console_print(RED "setvbuf: %d %s\n" RESET, errno, strerror(errno));
    }

    /* check if this had REST but not APPE */
    if (session->filepos != 0 && !append)
    {
        /* seek to the REST offset */
        rc = fseek(session->fp, session->filepos, SEEK_SET);
        if (rc != 0)
        {
            console_print(RED "fseek '%s': %d %s\n" RESET, session->buffer, errno, strerror(errno));
            return -1;
        }
    }

    return 0;
}

/*! write to an open file for ftp session
 *
 *  @param[in] session ftp session
 *
 *  @returns bytes written
 */
static ssize_t
ftp_session_write_file(ftp_session_t* session)
{
    ssize_t rc;

    /* write to file at current position */
    rc = fwrite(session->buffer + session->bufferpos,
                1, session->buffersize - session->bufferpos,
                session->fp);
    if (rc < 0)
    {
        console_print(RED "fwrite: %d %s\n" RESET, errno, strerror(errno));
        return -1;
    }
    else if (rc == 0)
        console_print(RED "fwrite: wrote 0 bytes\n" RESET);

    /* adjust file position */
    session->filepos += rc;

    /* Do NOT call update_free_space() here: it runs statvfs("sdmc:/") on every
     * chunk, and each statvfs is a round trip into the FS service. On a
     * sysmodule that cost ~0.1 s per 16 KB chunk, capping uploads at about
     * 100 KB/s. The free-space figure is refreshed once when the file closes
     * (and on the commands that change space). */
    return rc;
}

/*! close current working directory for ftp session
 *
 *   @param[in] session ftp session
 */
static void
ftp_session_close_cwd(ftp_session_t* session)
{
    int rc;

    /* close open directory pointer */
    if (session->dp != NULL)
    {
        rc = closedir(session->dp);
        if (rc != 0)
            console_print(RED "closedir: %d %s\n" RESET, errno, strerror(errno));
    }
    session->dp = NULL;
}

/*! open current working directory for ftp session
 *
 *  @param[in] session ftp session
 *
 *  @return -1 for failure
 */
static int
ftp_session_open_cwd(ftp_session_t* session)
{
    /* open current working directory */
    session->dp = opendir(session->cwd);
    if (session->dp == NULL)
    {
        console_print(RED "opendir '%s': %d %s\n" RESET, session->cwd, errno, strerror(errno));
        return -1;
    }

    return 0;
}

/*! set state for ftp session
 *
 *  @param[in] session ftp session
 *  @param[in] state   state to set
 *  @param[in] flags   flags
 */
static void
ftp_session_set_state(ftp_session_t* session,
                      session_state_t state,
                      set_state_flags_t flags)
{
    session->state = state;

    /* close pasv and data sockets */
    if (flags & CLOSE_PASV)
        ftp_session_close_pasv(session);
    if (flags & CLOSE_DATA)
        ftp_session_close_data(session);

    if (state == COMMAND_STATE)
    {
        /* close file/cwd */
        ftp_session_close_file(session);
        ftp_session_close_cwd(session);
    }
}

/*! fill directory entry
 *
 *  @param[in] session ftp session
 *  @param[in] st      stat data
 *  @param[in] path    path to fill
 *  @param[in] len     path length
 *  @param[in] type    type fact
 *
 *  @returns errno
 */
static int
ftp_session_fill_dirent_type(ftp_session_t* session, const struct stat* st,
                             const char* path, size_t len, const char* type)
{
    session->buffersize = 0;

    if (session->dir_mode == XFER_DIR_MLSD || session->dir_mode == XFER_DIR_MLST)
    {
        if (session->dir_mode == XFER_DIR_MLST)
            session->buffer[session->buffersize++] = ' ';

        if (session->mlst_flags & SESSION_MLST_TYPE)
        {
            /* type fact */
            if (!type)
            {
                type = "???";
                if (S_ISREG(st->st_mode))
                    type = "file";
                else if (S_ISDIR(st->st_mode))
                    type = "dir";
#if !defined(_3DS) && !defined(__SWITCH__)
                else if (S_ISLNK(st->st_mode))
                    type = "os.unix=symlink";
                else if (S_ISCHR(st->st_mode))
                    type = "os.unix=character";
                else if (S_ISBLK(st->st_mode))
                    type = "os.unix=block";
                else if (S_ISFIFO(st->st_mode))
                    type = "os.unix=fifo";
                else if (S_ISSOCK(st->st_mode))
                    type = "os.unix=socket";
#endif
            }

            session->buffersize +=
                sprintf(session->buffer + session->buffersize, "Type=%s;", type);
        }

        if (session->mlst_flags & SESSION_MLST_SIZE)
        {
            /* size fact */
            session->buffersize +=
                sprintf(session->buffer + session->buffersize, "Size=%lld;",
                        (signed long long)st->st_size);
        }

        if (session->mlst_flags & SESSION_MLST_MODIFY)
        {
            /* mtime fact */
            struct tm* tm = gmtime(&st->st_mtime);
            if (tm == NULL)
                return errno;

            session->buffersize +=
                strftime(session->buffer + session->buffersize,
                         sizeof(session->buffer) - session->buffersize,
                         "Modify=%Y%m%d%H%M%S;", tm);
            if (session->buffersize == 0)
                return EOVERFLOW;
        }

        if (session->mlst_flags & SESSION_MLST_PERM)
        {
            /* permission fact */
            strcpy(session->buffer + session->buffersize, "Perm=");
            session->buffersize += strlen("Perm=");

            /* append permission */
            if (S_ISREG(st->st_mode) && (st->st_mode & S_IWUSR))
                session->buffer[session->buffersize++] = 'a';

            /* create permission */
            if (S_ISDIR(st->st_mode) && (st->st_mode & S_IWUSR))
                session->buffer[session->buffersize++] = 'c';

            /* delete permission */
            session->buffer[session->buffersize++] = 'd';

            /* chdir permission */
            if (S_ISDIR(st->st_mode) && (st->st_mode & S_IXUSR))
                session->buffer[session->buffersize++] = 'e';

            /* rename permission */
            session->buffer[session->buffersize++] = 'f';

            /* list permission */
            if (S_ISDIR(st->st_mode) && (st->st_mode & S_IRUSR))
                session->buffer[session->buffersize++] = 'l';

            /* mkdir permission */
            if (S_ISDIR(st->st_mode) && (st->st_mode & S_IWUSR))
                session->buffer[session->buffersize++] = 'm';

            /* delete permission */
            if (S_ISDIR(st->st_mode) && (st->st_mode & S_IWUSR))
                session->buffer[session->buffersize++] = 'p';

            /* read permission */
            if (S_ISREG(st->st_mode) && (st->st_mode & S_IRUSR))
                session->buffer[session->buffersize++] = 'r';

            /* write permission */
            if (S_ISREG(st->st_mode) && (st->st_mode & S_IWUSR))
                session->buffer[session->buffersize++] = 'w';

            session->buffer[session->buffersize++] = ';';
        }

        if (session->mlst_flags & SESSION_MLST_UNIX_MODE)
        {
            /* unix mode fact */
            mode_t mask = S_IRWXU | S_IRWXG | S_IRWXO | S_ISVTX | S_ISGID | S_ISUID;
            session->buffersize +=
                sprintf(session->buffer + session->buffersize, "UNIX.mode=0%lo;",
                        (unsigned long)(st->st_mode & mask));
        }

        /* make sure space precedes name */
        if (session->buffer[session->buffersize - 1] != ' ')
            session->buffer[session->buffersize++] = ' ';
    }
    else if (session->dir_mode != XFER_DIR_NLST)
    {
        if (session->dir_mode == XFER_DIR_STAT)
            session->buffer[session->buffersize++] = ' ';

        /* perms nlinks owner group size */
        session->buffersize +=
            sprintf(session->buffer + session->buffersize,
                    "%c%c%c%c%c%c%c%c%c%c %lu 3DS 3DS %lld ",
                    S_ISREG(st->st_mode) ? '-' : S_ISDIR(st->st_mode) ? 'd' :
#if !defined(_3DS) && !defined(__SWITCH__)
                                                                      S_ISLNK(st->st_mode) ? 'l' : S_ISCHR(st->st_mode) ? 'c' : S_ISBLK(st->st_mode) ? 'b' : S_ISFIFO(st->st_mode) ? 'p' : S_ISSOCK(st->st_mode) ? 's' :
#endif
                                                                                                                                                                                                                 '?',
                    st->st_mode & S_IRUSR ? 'r' : '-',
                    st->st_mode & S_IWUSR ? 'w' : '-',
                    st->st_mode & S_IXUSR ? 'x' : '-',
                    st->st_mode & S_IRGRP ? 'r' : '-',
                    st->st_mode & S_IWGRP ? 'w' : '-',
                    st->st_mode & S_IXGRP ? 'x' : '-',
                    st->st_mode & S_IROTH ? 'r' : '-',
                    st->st_mode & S_IWOTH ? 'w' : '-',
                    st->st_mode & S_IXOTH ? 'x' : '-',
                    (unsigned long)st->st_nlink,
                    (signed long long)st->st_size);

        /* timestamp */
        struct tm* tm = gmtime(&st->st_mtime);
        if (tm)
        {
            const char* fmt = "%b %e %Y ";
            if (session->timestamp > st->st_mtime && session->timestamp - st->st_mtime < (60 * 60 * 24 * 365 / 2))
            {
                fmt = "%b %e %H:%M ";
            }

            session->buffersize +=
                strftime(session->buffer + session->buffersize,
                         sizeof(session->buffer) - session->buffersize,
                         fmt, tm);
        }
        else
        {
            session->buffersize +=
                sprintf(session->buffer + session->buffersize, "Jan 1 1970 ");
        }
    }

    if (session->buffersize + len + 2 > sizeof(session->buffer))
    {
        /* buffer will overflow */
        return EOVERFLOW;
    }

    /* copy path */
    memcpy(session->buffer + session->buffersize, path, len);
    len = session->buffersize + len;
    session->buffer[len++] = '\r';
    session->buffer[len++] = '\n';
    session->buffersize = len;

    return 0;
}

/*! fill directory entry
 *
 *  @param[in] session ftp session
 *  @param[in] st      stat data
 *  @param[in] path    path to fill
 *  @param[in] len     path length
 *
 *  @returns errno
 */
static int
ftp_session_fill_dirent(ftp_session_t* session, const struct stat* st,
                        const char* path, size_t len)
{
    return ftp_session_fill_dirent_type(session, st, path, len, NULL);
}

/*! Count one finished file transfer (226 sent) for the status overlay.
 *
 *  @param[in] session ftp session */
/* Last completed counts, for the toast's closing summary: it is written after
 * the session went idle, when the session state is no longer published. */
static uint32_t g_notify_files_done = 0;
static uint32_t g_notify_files_left = SYSFTPD_FILES_UNKNOWN;

static void
ftp_status_file_finished(ftp_session_t* session)
{
    session->xfer_files_done++;
    session->xfer_session_bytes += session->filepos;

    if (session->xfer_listed_files != SYSFTPD_FILES_UNKNOWN)
    {
        if (session->xfer_listed_done < session->xfer_listed_files)
            session->xfer_listed_done++;
        g_notify_files_left = session->xfer_listed_files - session->xfer_listed_done;
    }
    else
    {
        g_notify_files_left = SYSFTPD_FILES_UNKNOWN;
    }
    g_notify_files_done = session->xfer_files_done;
}

/*! Record the number of entries of a finished directory listing. The overlay
 *  uses it as the "files left" estimate for the transfers that follow.
 *
 *  @param[in] session ftp session */
static void
ftp_status_listing_finished(ftp_session_t* session)
{
    if (session->dir_mode == XFER_DIR_LIST || session->dir_mode == XFER_DIR_NLST ||
        session->dir_mode == XFER_DIR_MLSD)
    {
        session->xfer_listed_files = session->xfer_list_count;
        session->xfer_listed_done = 0;
    }
}

/*! transfer loop
 *
 *  Try to transfer as much data as the sockets will allow without blocking
 *
 *  @param[in] session ftp session
 */
static void
ftp_session_transfer(ftp_session_t* session)
{
    int rc;
    do
    {
        rc = session->transfer(session);
    } while (rc == 0);
}

/*! encode a path
 *
 *  @param[in]     path   path to encode
 *  @param[in,out] len    path length
 *  @param[in]     quotes whether to encode quotes
 *
 *  @returns encoded path
 *
 *  @note The caller must free the returned path
 */
static char*
encode_path(const char* path,
            size_t* len,
            bool quotes)
{
    bool enc = false;
    size_t i, diff = 0;
    char *out, *p = (char*)path;

    /* check for \n that needs to be encoded */
    if (memchr(p, '\n', *len) != NULL)
        enc = true;

    if (quotes)
    {
        /* check for " that needs to be encoded */
        p = (char*)path;
        do
        {
            p = memchr(p, '"', path + *len - p);
            if (p != NULL)
            {
                ++p;
                ++diff;
            }
        } while (p != NULL);
    }

    /* check if an encode was needed */
    if (!enc && diff == 0)
        return strdup(path);

    /* allocate space for encoded path */
    p = out = (char*)malloc(*len + diff);
    if (out == NULL)
        return NULL;

    /* copy the path while performing encoding */
    for (i = 0; i < *len; ++i)
    {
        if (*path == '\n')
        {
            /* encoded \n is \0 */
            *p++ = 0;
        }
        else if (quotes && *path == '"')
        {
            /* encoded " is "" */
            *p++ = '"';
            *p++ = '"';
        }
        else
            *p++ = *path;
        ++path;
    }

    *len += diff;
    return out;
}

/*! decode a path
 *
 *  @param[in] session ftp session
 *  @param[in] len     command length
 */
static void
decode_path(ftp_session_t* session,
            size_t len)
{
    size_t i;

    /* decode \0 from the first command */
    for (i = 0; i < len; ++i)
    {
        /* this is an encoded \n */
        if (session->cmd_buffer[i] == 0)
            session->cmd_buffer[i] = '\n';
    }
}

/*! fill cdir directory entry
 *
 *  @param[in] session ftp session
 *  @param[in] path    path to fill
 *
 *  @returns errno
 */
static int
ftp_session_fill_dirent_cdir(ftp_session_t* session, const char* path)
{
    int rc;
    struct stat st;
    char* buffer;
    size_t len;

    rc = stat(path, &st);
    /* double-check this was a directory */
    if (rc == 0 && !S_ISDIR(st.st_mode))
    {
        /* shouldn't happen but just in case */
        rc = -1;
        errno = ENOTDIR;
    }
    if (rc != 0)
        return errno;

    /* encode \n in path */
    len = strlen(path);
    buffer = encode_path(path, &len, false);
    if (!buffer)
        return ENOMEM;

    /* fill dirent with listed directory as type=cdir */
    rc = ftp_session_fill_dirent_type(session, &st, buffer, len, "cdir");
    free(buffer);

    return rc;
}

/*! send a response on the command socket
 *
 *  @param[in] session ftp session
 *  @param[in] buffer  buffer to send
 *  @param[in] len     buffer length
 */
static void
ftp_send_response_buffer(ftp_session_t* session,
                         const char* buffer,
                         size_t len)
{
    ssize_t rc, to_send;

    if (session->cmd_fd < 0)
        return;

    /* send response */
    to_send = len;
    console_print(GREEN "%s" RESET, buffer);
    rc = send(session->cmd_fd, buffer, to_send, 0);
    if (rc < 0)
    {
        console_print(RED "send: %d %s\n" RESET, errno, strerror(errno));
        ftp_session_close_cmd(session);
    }
    else if (rc != to_send)
    {
        console_print(RED "only sent %u/%u bytes\n" RESET,
                      (unsigned int)rc, (unsigned int)to_send);
        ftp_session_close_cmd(session);
    }
}

__attribute__((format(printf, 3, 4)))
/*! send ftp response to ftp session's peer
 *
 *  @param[in] session ftp session
 *  @param[in] code    response code
 *  @param[in] fmt     format string
 *  @param[in] ...     format arguments
 */
static void
ftp_send_response(ftp_session_t* session,
                  int code,
                  const char* fmt, ...)
{
    static char buffer[CMD_BUFFERSIZE];
    ssize_t rc;
    va_list ap;

    if (session->cmd_fd < 0)
        return;

    /* print response code and message to buffer */
    va_start(ap, fmt);
    if (code > 0)
        rc = sprintf(buffer, "%d ", code);
    else
        rc = sprintf(buffer, "%d-", -code);
    rc += vsnprintf(buffer + rc, sizeof(buffer) - rc, fmt, ap);
    va_end(ap);

    if (rc >= sizeof(buffer))
    {
        /* couldn't fit message; just send code */
        console_print(RED "%s: buffersize too small\n" RESET, __func__);
        if (code > 0)
            rc = sprintf(buffer, "%d \r\n", code);
        else
            rc = sprintf(buffer, "%d-\r\n", -code);
    }

    ftp_send_response_buffer(session, buffer, rc);
}

/*! destroy ftp session
 *
 *  @param[in] session ftp session
 *
 *  @returns the next session in the list
 */
static ftp_session_t*
ftp_session_destroy(ftp_session_t* session)
{
    ftp_session_t* next = session->next;

    /* close all sockets/files */
    ftp_session_close_cmd(session);
    ftp_session_close_pasv(session);
    ftp_session_close_data(session);
    ftp_session_close_file(session);
    ftp_session_close_cwd(session);

    /* unlink from sessions list */
    if (session->next)
        session->next->prev = session->prev;
    if (session == sessions)
        sessions = session->next;
    else
    {
        session->prev->next = session->next;
        if (session == sessions->prev)
            sessions->prev = session->prev;
    }

    /* deallocate */
    free(session);

    return next;
}

/*! allocate new ftp session
 *
 *  @param[in] listen_fd socket to accept connection from
 */
static int
ftp_session_new(int listen_fd)
{
    ssize_t rc;
    int new_fd;
    ftp_session_t* session;
    struct sockaddr_in addr;
    socklen_t addrlen = sizeof(addr);

    /* accept connection */
    new_fd = accept(listen_fd, (struct sockaddr*)&addr, &addrlen);
    if (new_fd < 0)
    {
        /* Before the network is up (and while the pool is full) accept fails
         * in bursts; log the first and every 25th so the SD log stays sane. */
        static unsigned accept_log_counter = 0;
        if (accept_log_counter++ % 25 == 0)
            console_print(RED "accept: %d %s (%u)\n" RESET, errno, strerror(errno), accept_log_counter);
        return -1;
    }

    console_print(CYAN "accepted connection from %s:%u\n" RESET,
                  inet_ntoa(addr.sin_addr), ntohs(addr.sin_port));

    /* allocate a new session */
    session = (ftp_session_t*)calloc(1, sizeof(ftp_session_t));
    if (session == NULL)
    {
        console_print(RED "failed to allocate session\n" RESET);
        ftp_closesocket(new_fd, true);
        return -1;
    }
    session->xfer_listed_files = SYSFTPD_FILES_UNKNOWN;

    /* initialize session */
    strcpy(session->cwd, "/");
    session->peer_addr.sin_addr.s_addr = INADDR_ANY;
    session->cmd_fd = new_fd;
    session->pasv_fd = -1;
    session->data_fd = -1;
    session->mlst_flags = SESSION_MLST_TYPE | SESSION_MLST_SIZE | SESSION_MLST_MODIFY | SESSION_MLST_PERM;
    session->state = COMMAND_STATE;
    session->user_ok = false;
    session->pass_ok = false;
    session->led = get_session_led_setting();

    /* link to the sessions list */
    if (sessions == NULL)
    {
        sessions = session;
        session->prev = session;
    }
    else
    {
        sessions->prev->next = session;
        session->prev = sessions->prev;
        sessions->prev = session;
    }

    /* copy socket address to pasv address */
    addrlen = sizeof(session->pasv_addr);
    rc = getsockname(new_fd, (struct sockaddr*)&session->pasv_addr, &addrlen);
    if (rc != 0)
    {
        console_print(RED "getsockname: %d %s\n" RESET, errno, strerror(errno));
        ftp_send_response(session, 451, "Failed to get connection info\r\n");
        ftp_session_destroy(session);
        return -1;
    }

    session->cmd_fd = new_fd;

    /* send initiator response */
    ftp_send_response(session, 220, "Hello!\r\n");
    return 0;
}

/*! accept PASV connection for ftp session
 *
 *  @param[in] session ftp session
 *
 *  @returns -1 for failure
 */
static int
ftp_session_accept(ftp_session_t* session)
{
    int rc, new_fd;
    struct sockaddr_in addr;
    socklen_t addrlen = sizeof(addr);

    if (session->flags & SESSION_PASV)
    {
        /* clear PASV flag */
        session->flags &= ~SESSION_PASV;

        /* tell the peer that we're ready to accept the connection */
        ftp_send_response(session, 150, "Ready\r\n");

        /* accept connection from peer */
        new_fd = accept(session->pasv_fd, (struct sockaddr*)&addr, &addrlen);
        if (new_fd < 0)
        {
            console_print(RED "accept: %d %s\n" RESET, errno, strerror(errno));
            ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
            ftp_send_response(session, 425, "Failed to establish connection\r\n");
            return -1;
        }

        /* set the socket to non-blocking */
        rc = ftp_set_socket_nonblocking(new_fd);
        if (rc != 0)
        {
            ftp_closesocket(new_fd, true);
            ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
            ftp_send_response(session, 425, "Failed to establish connection\r\n");
            return -1;
        }

        console_print(CYAN "accepted connection from %s:%u\n" RESET,
                      inet_ntoa(addr.sin_addr), ntohs(addr.sin_port));

        /* we are ready to transfer data */
        ftp_session_set_state(session, DATA_TRANSFER_STATE, CLOSE_PASV);
        session->data_fd = new_fd;

        return 0;
    }
    else
    {
        /* peer didn't send PASV command */
        ftp_send_response(session, 503, "Bad sequence of commands\r\n");
        return -1;
    }
}

/*! connect to peer for ftp session
 *
 *  @param[in] session ftp session
 *
 *  @returns -1 for failure
 */
static int
ftp_session_connect(ftp_session_t* session)
{
    int rc;

    /* clear PORT flag */
    session->flags &= ~SESSION_PORT;

    /* create a new socket */
    session->data_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (session->data_fd < 0)
    {
        console_print(RED "socket: %d %s\n" RESET, errno, strerror(errno));
        return -1;
    }

    /* set socket options */
    rc = ftp_set_socket_options(session->data_fd);
    if (rc != 0)
    {
        ftp_closesocket(session->data_fd, false);
        session->data_fd = -1;
        return -1;
    }

    /* set socket to non-blocking */
    rc = ftp_set_socket_nonblocking(session->data_fd);
    if (rc != 0)
        return -1;

    /* connect to peer */
    rc = connect(session->data_fd, (struct sockaddr*)&session->peer_addr,
                 sizeof(session->peer_addr));
    if (rc != 0)
    {
        if (errno != EINPROGRESS)
        {
            console_print(RED "connect: %d %s\n" RESET, errno, strerror(errno));
            ftp_closesocket(session->data_fd, false);
            session->data_fd = -1;
            return -1;
        }
    }
    else
    {
        console_print(CYAN "connected to %s:%u\n" RESET,
                      inet_ntoa(session->peer_addr.sin_addr),
                      ntohs(session->peer_addr.sin_port));

        ftp_session_set_state(session, DATA_TRANSFER_STATE, CLOSE_PASV);
        ftp_send_response(session, 150, "Ready\r\n");
    }

    return 0;
}

/*! read command for ftp session
 *
 *  @param[in] session ftp session
 *  @param[in] events  poll events
 */
static void
ftp_session_read_command(ftp_session_t* session,
                         int events)
{
    char *buffer, *args, *next = NULL;
    size_t i, len;
    int atmark;
    ssize_t rc;
    ftp_command_t key, *command;

    /* check out-of-band data */
    if (events & POLLPRI)
    {
        session->flags |= SESSION_URGENT;

        /* check if we are at the urgent marker */
        atmark = sockatmark(session->cmd_fd);
        if (atmark < 0)
        {
            console_print(RED "sockatmark: %d %s\n" RESET, errno, strerror(errno));
            ftp_session_close_cmd(session);
            return;
        }

        if (!atmark)
        {
            /* discard in-band data */
            rc = recv(session->cmd_fd, session->cmd_buffer, sizeof(session->cmd_buffer), 0);
            if (rc < 0 && errno != EWOULDBLOCK)
            {
                console_print(RED "recv: %d %s\n" RESET, errno, strerror(errno));
                ftp_session_close_cmd(session);
            }

            return;
        }

        /* retrieve the urgent data */
        rc = recv(session->cmd_fd, session->cmd_buffer, sizeof(session->cmd_buffer), MSG_OOB);
        if (rc < 0)
        {
            /* EWOULDBLOCK means out-of-band data is on the way */
            if (errno == EWOULDBLOCK)
                return;

            /* error retrieving out-of-band data */
            console_print(RED "recv (oob): %d %s\n" RESET, errno, strerror(errno));
            ftp_session_close_cmd(session);
            return;
        }

        /* reset the command buffer */
        session->cmd_buffersize = 0;
        return;
    }

    /* prepare to receive data */
    buffer = session->cmd_buffer + session->cmd_buffersize;
    len = sizeof(session->cmd_buffer) - session->cmd_buffersize;
    if (len == 0)
    {
        /* error retrieving command */
        console_print(RED "Exceeded command buffer size\n" RESET);
        ftp_session_close_cmd(session);
        return;
    }

    /* retrieve command data */
    rc = recv(session->cmd_fd, buffer, len, 0);
    if (rc < 0)
    {
        /* error retrieving command */
        console_print(RED "recv: %d %s\n" RESET, errno, strerror(errno));
        ftp_session_close_cmd(session);
        return;
    }
    if (rc == 0)
    {
        /* peer closed connection */
        debug_print("peer closed connection\n");
        ftp_session_close_cmd(session);
        return;
    }
    else
    {
        session->cmd_buffersize += rc;
        len = sizeof(session->cmd_buffer) - session->cmd_buffersize;

        if (session->flags & SESSION_URGENT)
        {
            /* look for telnet data mark */
            for (i = 0; i < session->cmd_buffersize; ++i)
            {
                if ((unsigned char)session->cmd_buffer[i] == 0xF2)
                {
                    /* ignore all data that precedes the data mark */
                    if (i < session->cmd_buffersize - 1)
                        memmove(session->cmd_buffer, session->cmd_buffer + i + 1, len - i - 1);
                    session->cmd_buffersize -= i + 1;
                    session->flags &= ~SESSION_URGENT;
                    break;
                }
            }
        }

        /* loop through commands */
        while (true)
        {
            /* must have at least enough data for the delimiter */
            if (session->cmd_buffersize < 1)
                return;

            /* look for \r\n or \n delimiter */
            for (i = 0; i < session->cmd_buffersize; ++i)
            {
                if (i < session->cmd_buffersize - 1 && session->cmd_buffer[i] == '\r' && session->cmd_buffer[i + 1] == '\n')
                {
                    /* we found a \r\n delimiter */
                    session->cmd_buffer[i] = 0;
                    next = &session->cmd_buffer[i + 2];
                    break;
                }
                else if (session->cmd_buffer[i] == '\n')
                {
                    /* we found a \n delimiter */
                    session->cmd_buffer[i] = 0;
                    next = &session->cmd_buffer[i + 1];
                    break;
                }
            }

            /* check if a delimiter was found */
            if (i == session->cmd_buffersize)
                return;

            /* decode the command */
            decode_path(session, i);

            /* split command from arguments */
            args = buffer = session->cmd_buffer;
            while (*args && !isspace((int)*args))
                ++args;
            if (*args)
                *args++ = 0;

            /* look up the command */
            key.name = buffer;
            command = bsearch(&key, ftp_commands,
                              num_ftp_commands, sizeof(ftp_command_t),
                              ftp_command_cmp);

            /* update command timestamp */
            session->timestamp = time(NULL);

            /* execute the command */
            if (command == NULL)
            {
                /* send header */
                ftp_send_response(session, 502, "Invalid command \"");

                /* send command */
                len = strlen(buffer);
                buffer = encode_path(buffer, &len, false);
                if (buffer != NULL)
                    ftp_send_response_buffer(session, buffer, len);
                else
                    ftp_send_response_buffer(session, key.name, strlen(key.name));
                free(buffer);

                /* send args (if any) */
                if (*args != 0)
                {
                    ftp_send_response_buffer(session, " ", 1);

                    len = strlen(args);
                    buffer = encode_path(args, &len, false);
                    if (buffer != NULL)
                        ftp_send_response_buffer(session, buffer, len);
                    else
                        ftp_send_response_buffer(session, args, strlen(args));
                    free(buffer);
                }

                /* send footer */
                ftp_send_response_buffer(session, "\"\r\n", 3);
            }
            else if (session->state != COMMAND_STATE)
            {
                /* only some commands are available during data transfer */
                if (strcasecmp(command->name, "ABOR") != 0 && strcasecmp(command->name, "STAT") != 0 && strcasecmp(command->name, "QUIT") != 0)
                {
                    ftp_send_response(session, 503, "Invalid command during transfer\r\n");
                    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                    ftp_session_close_cmd(session);
                }
                else
                    command->handler(session, args);
            }
            else
            {
                /* clear RENAME flag for all commands except RNTO */
                if (strcasecmp(command->name, "RNTO") != 0)
                    session->flags &= ~SESSION_RENAME;

                command->handler(session, args);
            }

            /* remove executed command from the command buffer */
            len = session->cmd_buffer + session->cmd_buffersize - next;
            if (len > 0)
                memmove(session->cmd_buffer, next, len);
            session->cmd_buffersize = len;
        }
    }
}

/*! poll sockets for ftp session
 *
 *  @param[in] session ftp session
 *
 *  @returns next session
 */
static ftp_session_t*
ftp_session_poll(ftp_session_t* session)
{
    int rc;
    struct pollfd pollinfo[2];
    nfds_t nfds = 1;

    /* the first pollfd is the command socket */
    pollinfo[0].fd = session->cmd_fd;
    pollinfo[0].events = POLLIN | POLLPRI;
    pollinfo[0].revents = 0;

    switch (session->state)
    {
    case COMMAND_STATE:
        /* we are waiting to read a command */
        break;

    case DATA_CONNECT_STATE:
        /* Never wait forever for the data connection. Besides a peer that
         * forgot to connect, the BSD service can refuse the accepted socket
         * when its buffer pool is briefly exhausted; without this the client
         * hangs until its own timeout. Give the peer 5 seconds, then abort
         * the transfer with a clean 425 so the client can retry. */
        if (time(NULL) - session->timestamp > 5)
        {
            console_print(RED "data connection timed out\n" RESET);
            ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
            ftp_send_response(session, 425, "can't open data connection\r\n");
            break;
        }

        if (session->flags & SESSION_PASV)
        {
            /* we are waiting for a PASV connection */
            pollinfo[1].fd = session->pasv_fd;
            pollinfo[1].events = POLLIN;
        }
        else
        {
            /* we are waiting to complete a PORT connection */
            pollinfo[1].fd = session->data_fd;
            pollinfo[1].events = POLLOUT;
        }
        pollinfo[1].revents = 0;
        nfds = 2;
        break;

    case DATA_TRANSFER_STATE:
        /* we need to transfer data */
        pollinfo[1].fd = session->data_fd;
        if (session->flags & SESSION_RECV)
            pollinfo[1].events = POLLIN;
        else
            pollinfo[1].events = POLLOUT;
        pollinfo[1].revents = 0;
        nfds = 2;
        break;
    }

    /* poll the selected sockets */
    rc = poll(pollinfo, nfds, 0);
    if (rc < 0)
    {
        console_print(RED "poll: %d %s\n" RESET, errno, strerror(errno));
        ftp_session_close_cmd(session);
    }
    else if (rc > 0)
    {
        /* check the command socket */
        if (pollinfo[0].revents != 0)
        {
            /* handle command */
            if (pollinfo[0].revents & POLL_UNKNOWN)
                console_print(YELLOW "cmd_fd: revents=0x%08X\n" RESET, pollinfo[0].revents);

            /* we need to read a new command */
            if (pollinfo[0].revents & (POLLERR | POLLHUP))
            {
                debug_print("cmd revents=0x%x\n", pollinfo[0].revents);
                ftp_session_close_cmd(session);
            }
            else if (pollinfo[0].revents & (POLLIN | POLLPRI))
                ftp_session_read_command(session, pollinfo[0].revents);
        }

        /* check the data/pasv socket */
        if (nfds > 1 && pollinfo[1].revents != 0)
        {
            switch (session->state)
            {
            case COMMAND_STATE:
                /* this shouldn't happen? */
                break;

            case DATA_CONNECT_STATE:
                if (pollinfo[1].revents & POLL_UNKNOWN)
                    console_print(YELLOW "pasv_fd: revents=0x%08X\n" RESET, pollinfo[1].revents);

                /* we need to accept the PASV connection */
                if (pollinfo[1].revents & (POLLERR | POLLHUP))
                {
                    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                    ftp_send_response(session, 426, "Data connection failed\r\n");
                }
                else if (pollinfo[1].revents & POLLIN)
                {
                    if (ftp_session_accept(session) != 0)
                        ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                }
                else if (pollinfo[1].revents & POLLOUT)
                {

                    console_print(CYAN "connected to %s:%u\n" RESET,
                                  inet_ntoa(session->peer_addr.sin_addr),
                                  ntohs(session->peer_addr.sin_port));

                    ftp_session_set_state(session, DATA_TRANSFER_STATE, CLOSE_PASV);
                    ftp_send_response(session, 150, "Ready\r\n");
                }
                break;

            case DATA_TRANSFER_STATE:
                if (pollinfo[1].revents & POLL_UNKNOWN)
                    console_print(YELLOW "data_fd: revents=0x%08X\n" RESET, pollinfo[1].revents);

                /* we need to transfer data */
                if (pollinfo[1].revents & (POLLERR | POLLHUP))
                {
                    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                    ftp_send_response(session, 426, "Data connection failed\r\n");
                }
                else if (pollinfo[1].revents & (POLLIN | POLLOUT))
                    ftp_session_transfer(session);
                break;
            }
        }
    }

    /* still connected to peer; return next session */
    if (session->cmd_fd >= 0)
        return session->next;

    /* disconnected from peer; destroy it and return next session */
    debug_print("disconnected from peer\n");
    if (session->led)
    {
        flash_led_disconnect();
    }

    return ftp_session_destroy(session);
}

/* Update free space in status bar */
static void
update_free_space(void)
{
#if defined(_3DS) || defined(__SWITCH__)
#    define KiB (1024.0)
#    define MiB (1024.0 * KiB)
#    define GiB (1024.0 * MiB)
    char buffer[16];
    struct statvfs st;
    double bytes_free;
    int rc, len;

    rc = statvfs("sdmc:/", &st);
    if (rc != 0)
        console_print(RED "statvfs: %d %s\n" RESET, errno, strerror(errno));
    else
    {
        bytes_free = (double)st.f_bsize * st.f_bfree;

        if (bytes_free < 1000.0)
            len = snprintf(buffer, sizeof(buffer), "%.0lfB", bytes_free);
        else if (bytes_free < 10.0 * KiB)
            len = snprintf(buffer, sizeof(buffer), "%.2lfKiB", floor((bytes_free * 100.0) / KiB) / 100.0);
        else if (bytes_free < 100.0 * KiB)
            len = snprintf(buffer, sizeof(buffer), "%.1lfKiB", floor((bytes_free * 10.0) / KiB) / 10.0);
        else if (bytes_free < 1000.0 * KiB)
            len = snprintf(buffer, sizeof(buffer), "%.0lfKiB", floor(bytes_free / KiB));
        else if (bytes_free < 10.0 * MiB)
            len = snprintf(buffer, sizeof(buffer), "%.2lfMiB", floor((bytes_free * 100.0) / MiB) / 100.0);
        else if (bytes_free < 100.0 * MiB)
            len = snprintf(buffer, sizeof(buffer), "%.1lfMiB", floor((bytes_free * 10.0) / MiB) / 10.0);
        else if (bytes_free < 1000.0 * MiB)
            len = snprintf(buffer, sizeof(buffer), "%.0lfMiB", floor(bytes_free / MiB));
        else if (bytes_free < 10.0 * GiB)
            len = snprintf(buffer, sizeof(buffer), "%.2lfGiB", floor((bytes_free * 100.0) / GiB) / 100.0);
        else if (bytes_free < 100.0 * GiB)
            len = snprintf(buffer, sizeof(buffer), "%.1lfGiB", floor((bytes_free * 10.0) / GiB) / 10.0);
        else
            len = snprintf(buffer, sizeof(buffer), "%.0lfGiB", floor(bytes_free / GiB));

        console_set_status("\x1b[0;%dH" GREEN "%s", 50 - len, buffer);
    }
#endif
}

/*! Update status bar */
static int
update_status(void)
{
#if defined(_3DS) || defined(__SWITCH__)
//  console_set_status("\n" GREEN STATUS_STRING " "
#    ifdef ENABLE_LOGGING
//                     "DEBUG "
#    endif
    //                    CYAN "%s:%u" RESET,
    //                  inet_ntoa(serv_addr.sin_addr),
    //                ntohs(serv_addr.sin_port));
    update_free_space();
#elif 0 //defined(__SWITCH__)
    char hostname[128];
    socklen_t addrlen = sizeof(serv_addr);
    int rc;
    rc = gethostname(hostname, sizeof(hostname));
    if (rc != 0)
    {
        console_print(RED "gethostname: %d %s\n" RESET, errno, strerror(errno));
        return -1;
    }
    console_set_status("\n" GREEN STATUS_STRING " test "
#    ifdef ENABLE_LOGGING
                       "DEBUG "
#    endif
                       CYAN "%s:%u" RESET,
                       hostname,
                       ntohs(serv_addr.sin_port));
    update_free_space();
#else
    char hostname[128];
    socklen_t addrlen = sizeof(serv_addr);
    int rc;

    rc = getsockname(listenfd, (struct sockaddr*)&serv_addr, &addrlen);
    if (rc != 0)
    {
        console_print(RED "getsockname: %d %s\n" RESET, errno, strerror(errno));
        return -1;
    }

    rc = gethostname(hostname, sizeof(hostname));
    if (rc != 0)
    {
        console_print(RED "gethostname: %d %s\n" RESET, errno, strerror(errno));
        return -1;
    }

    console_set_status(GREEN STATUS_STRING " "
#    ifdef ENABLE_LOGGING
                                           "DEBUG "
#    endif
                       YELLOW "IP:" CYAN "%s " YELLOW "Port:" CYAN "%u" RESET,
                       hostname,
                       ntohs(serv_addr.sin_port));
#endif

    return 0;
}

#ifdef _3DS
/*! Handle apt events
 *
 *  @param[in] type    Event type
 *  @param[in] closure Callback closure
 */
static void
apt_hook(APT_HookType type,
         void* closure)
{
    switch (type)
    {
    case APTHOOK_ONSUSPEND:
    case APTHOOK_ONSLEEP:
        /* turn on backlight, or you can't see the home menu! */
        if (R_SUCCEEDED(gspLcdInit()))
        {
            GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH);
            gspLcdExit();
        }
        break;

    case APTHOOK_ONRESTORE:
    case APTHOOK_ONWAKEUP:
        /* restore backlight power state */
        if (R_SUCCEEDED(gspLcdInit()))
        {
            (lcd_power ? GSPLCD_PowerOnBacklight : GSPLCD_PowerOffBacklight)(GSPLCD_SCREEN_BOTH);
            gspLcdExit();
        }
        break;

    default:
        break;
    }
}
#elif defined(__SWITCH__)
/*! Handle applet events
 *
 *  @param[in] type    Event type
 *  @param[in] closure Callback closure
 */
static void
applet_hook(AppletHookType type,
            void* closure)
{
    (void)closure;
    (void)type;
    /* stubbed for now */
    switch (type)
    {
    default:
        break;
    }
}
#endif

void ftp_pre_init(void)
{
    start_time = time(NULL);

    /* register applet hook */
    appletHook(&cookie, applet_hook, NULL);
}

/*! initialize ftp subsystem */
int ftp_init(void)
{
    int rc = 0;

    /* allocate socket to listen for clients */
    listenfd = socket(AF_INET, SOCK_STREAM, 0);
    if (listenfd < 0)
    {
        console_print(RED "socket: %d %s\n" RESET, errno, strerror(errno));
        ftp_exit();
        return -1;
    }

    /* get address to listen on */
    serv_addr.sin_family = AF_INET;

    serv_addr.sin_addr.s_addr = INADDR_ANY;
    char str_port[100];
    ini_gets("Port", "port:", "5111", str_port, sizearray(str_port), CONFIGPATH);
    LISTEN_PORT = atoi(str_port);
    if (LISTEN_PORT <= 0 || LISTEN_PORT > 0xFFFF)
    {
        /* Missing or malformed port in the config: fall back to the default
         * instead of binding an ephemeral port the user cannot find. */
        console_print(RED "invalid port '%s', using %d\n" RESET, str_port, DEFAULT_LISTEN_PORT);
        LISTEN_PORT = DEFAULT_LISTEN_PORT;
    }
    serv_addr.sin_port = htons(LISTEN_PORT);

    /* reuse address */
    {
        int yes = 1;
        rc = setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        if (rc != 0)
        {
            console_print(RED "setsockopt: %d %s\n" RESET, errno, strerror(errno));
            ftp_exit();
            return -1;
        }
    }

    /* bind socket to listen address */
    rc = bind(listenfd, (struct sockaddr*)&serv_addr, sizeof(serv_addr));
    if (rc != 0)
    {
        console_print(RED "bind: %d %s\n" RESET, errno, strerror(errno));
        ftp_exit();
        return -1;
    }

    /* listen on socket */
    rc = listen(listenfd, 5);
    if (rc != 0)
    {
        console_print(RED "listen: %d %s\n" RESET, errno, strerror(errno));
        ftp_exit();
        return -1;
    }

    /* print server address */
    rc = update_status();
    if (rc != 0)
    {
        ftp_exit();
        return -1;
    }

    return 0;
}

/*! deinitialize ftp subsystem */
void ftp_exit(void)
{

    debug_print("exiting ftp server\n");

    /* clean up all sessions */
    while (sessions != NULL)
        ftp_session_destroy(sessions);

    /* stop listening for new clients */
    if (listenfd >= 0)
        ftp_closesocket(listenfd, false);

    /* deinitialize socket driver */
    console_render();
    console_print(CYAN "Waiting for socketExit()...\n" RESET);
}

/*! True while any session is inside a data transfer.
 *
 * main() uses this to poll at a faster cadence (2 ms instead of 10 ms) while
 * bytes are moving, which raises throughput without keeping the CPU awake
 * when the server is idle. */
bool
ftp_has_active_transfer(void)
{
    for (ftp_session_t* session = sessions; session != NULL; session = session->next)
    {
        if (session->state == DATA_TRANSFER_STATE)
            return true;
    }
    return false;
}

void ftp_post_exit(void)
{
}

/*! ftp look
 *
 *  @returns whether to keep looping
 */
loop_status_t
ftp_loop(void)
{
    int rc;
    struct pollfd pollinfo;
    ftp_session_t* session;

    /* we will poll for new client connections */
    pollinfo.fd = listenfd;
    pollinfo.events = POLLIN;
    pollinfo.revents = 0;

    /* poll for a new client */
    rc = poll(&pollinfo, 1, 0);
    if (rc < 0)
    {
        /* Transient socket-layer errors happen around sleep/wake and when the
         * Wi-Fi link drops. Rebuild the listener loop instead of exiting the
         * whole sysmodule (main() waits a second before each restart). */
        console_print(RED "poll: FAILED! errno=%d %s, restarting\n" RESET, errno, strerror(errno));
        return LOOP_RESTART;
    }
    else if (rc > 0)
    {
        if (pollinfo.revents & POLLIN)
        {
            /* we got a new client.
             *
             * accept() can fail for two very different reasons: a momentary
             * socket buffer shortage (retry is right, keep serving other
             * clients) or a listener that went dead after the console woke
             * from sleep (every accept fails with ECONNABORTED forever).
             * Count consecutive failures: log the first one and every 50th,
             * and rebuild the listener once they run on. */
            if (ftp_session_new(listenfd) == 0)
            {
                consecutive_accept_failures = 0;
            }
            else
            {
                if (++consecutive_accept_failures == 1 || (consecutive_accept_failures % 50) == 0)
                    console_print(RED "failed to set up new client (%u in a row), still serving\n" RESET, consecutive_accept_failures);

                if (consecutive_accept_failures >= 50)
                {
                    console_print(YELLOW "listener stopped accepting, rebuilding it\n" RESET);
                    consecutive_accept_failures = 0;
                    return LOOP_RESTART;
                }
            }
        }
        else if (pollinfo.revents & (POLLERR | POLLHUP | POLLNVAL))
        {
            console_print(RED "listenfd: revents=0x%08X, rebuilding listener\n" RESET, pollinfo.revents);
            return LOOP_RESTART;
        }
        else
        {
            console_print(YELLOW "listenfd: revents=0x%08X\n" RESET, pollinfo.revents);
        }
    }

    /* poll each session */
    session = sessions;
    while (session != NULL)
        session = ftp_session_poll(session);

#ifdef _3DS
    /* check if the user wants to exit */
    hidScanInput();
    u32 down = hidKeysDown();

    if (down & KEY_B)
        return LOOP_EXIT;

    /* check if the user wants to toggle the LCD power */
    if (down & KEY_START)
    {
        lcd_power = !lcd_power;
        apt_hook(APTHOOK_ONRESTORE, NULL);
    }
#elif defined(__SWITCH__)
        /* check if the user wants to exit */
#endif

    return LOOP_CONTINUE;
}

/*! change to parent directory
 *
 *  @param[in] session ftp session
 */
static void
cd_up(ftp_session_t* session)
{
    char *slash = NULL, *p;

    /* remove basename from cwd */
    for (p = session->cwd; *p; ++p)
    {
        if (*p == '/')
            slash = p;
    }
    *slash = 0;
    if (strlen(session->cwd) == 0)
        strcat(session->cwd, "/");
}

/*! validate a path
 *
 *  @param[in] args path to validate
 */
static int
validate_path(const char* args)
{
    const char* p;

    /* make sure no path components are '..' */
    p = args;
    while ((p = strstr(p, "/..")) != NULL)
    {
        if (p[3] == 0 || p[3] == '/')
            return -1;
    }

    /* make sure there are no '//' */
    if (strstr(args, "//") != NULL)
        return -1;

    return 0;
}

/*! get a path relative to cwd
 *
 *  @param[in] session ftp session
 *  @param[in] cwd     working directory
 *  @param[in] args    path to make
 *
 *  @returns error
 *
 *  @note the output goes to session->buffer
 */
static int
build_path(ftp_session_t* session,
           const char* cwd,
           const char* args)
{
    int rc;
    char* p;

    session->buffersize = 0;
    memset(session->buffer, 0, sizeof(session->buffer));

    /* make sure the input is a valid path */
    if (validate_path(args) != 0)
    {
        errno = EINVAL;
        return -1;
    }

    if (args[0] == '/')
    {
        /* this is an absolute path */
        size_t len = strlen(args);
        if (len > sizeof(session->buffer) - 1)
        {
            errno = ENAMETOOLONG;
            return -1;
        }

        memcpy(session->buffer, args, len);
        session->buffersize = len;
    }
    else
    {
        /* this is a relative path */
        if (strcmp(cwd, "/") == 0)
            rc = snprintf(session->buffer, sizeof(session->buffer), "/%s",
                          args);
        else
            rc = snprintf(session->buffer, sizeof(session->buffer), "%s/%s",
                          cwd, args);

        if (rc >= sizeof(session->buffer))
        {
            errno = ENAMETOOLONG;
            return -1;
        }

        session->buffersize = rc;
    }

    /* remove trailing / */
    p = session->buffer + session->buffersize;
    while (p > session->buffer && *--p == '/')
    {
        *p = 0;
        --session->buffersize;
    }

    /* if we ended with an empty path, it is the root directory */
    if (session->buffersize == 0)
        session->buffer[session->buffersize++] = '/';

    return 0;
}

/*! transfer a directory listing
 *
 *  @param[in] session ftp session
 *
 *  @returns whether to call again
 */
static loop_status_t
list_transfer(ftp_session_t* session)
{
    ssize_t rc;
    size_t len;
    char* buffer;
    struct stat st;
    struct dirent* dent;

    /* check if we sent all available data */
    if (session->bufferpos == session->buffersize)
    {
        /* check xfer dir type */
        if (session->dir_mode == XFER_DIR_STAT)
            rc = 213;
        else
            rc = 226;

        /* check if this was for a file */
        if (session->dp == NULL)
        {
            /* we already sent the file's listing */
            ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
            ftp_status_listing_finished(session);
            ftp_send_response(session, rc, "OK\r\n");
            return LOOP_EXIT;
        }

        /* get the next directory entry */
        dent = readdir(session->dp);
        if (dent == NULL)
        {
            /* we have exhausted the directory listing */
            ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
            ftp_status_listing_finished(session);
            ftp_send_response(session, rc, "OK\r\n");
            return LOOP_EXIT;
        }

        /* TODO I think we are supposed to return entries for . and .. */
        if (strcmp(dent->d_name, ".") == 0 || strcmp(dent->d_name, "..") == 0)
            return LOOP_CONTINUE;

        /* count the entries for the overlay's files-left estimate */
        if (session->dir_mode != XFER_DIR_STAT)
            session->xfer_list_count++;

        /* check if this was a NLST */
        if (session->dir_mode == XFER_DIR_NLST)
        {
            /* NLST gives the whole path name */
            session->buffersize = 0;
            if (build_path(session, session->lwd, dent->d_name) == 0)
            {
                /* encode \n in path */
                len = session->buffersize;
                buffer = encode_path(session->buffer, &len, false);
                if (buffer != NULL)
                {
                    /* copy to the session buffer to send */
                    memcpy(session->buffer, buffer, len);
                    free(buffer);
                    session->buffer[len++] = '\r';
                    session->buffer[len++] = '\n';
                    session->buffersize = len;
                }
            }
        }
        else
        {
#ifdef _3DS
            /* the sdmc directory entry already has the type and size, so no need to do a slow stat */
            u32 magic = *(u32*)session->dp->dirData->dirStruct;

            if (magic == SDMC_DIRITER_MAGIC)
            {
                sdmc_dir_t* dir = (sdmc_dir_t*)session->dp->dirData->dirStruct;
                FS_DirectoryEntry* entry = &dir->entry_data[dir->index];

                if (entry->attributes & FS_ATTRIBUTE_DIRECTORY)
                    st.st_mode = S_IFDIR | S_IRUSR | S_IRGRP | S_IROTH;
                else
                    st.st_mode = S_IFREG | S_IRUSR | S_IRGRP | S_IROTH;

                if (!(entry->attributes & FS_ATTRIBUTE_READ_ONLY))
                    st.st_mode |= S_IWUSR | S_IWGRP | S_IWOTH;

                st.st_size = entry->fileSize;
                st.st_mtime = 0;

                bool getmtime = true;
                if (session->dir_mode == XFER_DIR_MLSD || session->dir_mode == XFER_DIR_MLST)
                {
                    if (!(session->mlst_flags & SESSION_MLST_MODIFY))
                        getmtime = false;
                }
                else if (session->dir_mode == XFER_DIR_NLST)
                    getmtime = false;

                if ((rc = build_path(session, session->lwd, dent->d_name)) != 0)
                    console_print(RED "build_path: %d %s\n" RESET, errno, strerror(errno));
                else if (getmtime)
                {
                    uint64_t mtime = 0;
                    if ((rc = sdmc_getmtime(session->buffer, &mtime)) != 0)
                        console_print(RED "sdmc_getmtime '%s': 0x%x\n" RESET, session->buffer, rc);
                    else
                        st.st_mtime = mtime;
                }
            }
            else
            {
                /* lstat the entry */
                if ((rc = build_path(session, session->lwd, dent->d_name)) != 0)
                    console_print(RED "build_path: %d %s\n" RESET, errno, strerror(errno));
                else if ((rc = lstat(session->buffer, &st)) != 0)
                    console_print(RED "stat '%s': %d %s\n" RESET, session->buffer, errno, strerror(errno));

                if (rc != 0)
                {
                    /* an error occurred */
                    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                    ftp_send_response(session, 550, "unavailable\r\n");
                    return LOOP_EXIT;
                }
            }
#else
            /* lstat the entry */
            if ((rc = build_path(session, session->lwd, dent->d_name)) != 0)
                console_print(RED "build_path: %d %s\n" RESET, errno, strerror(errno));
            else if ((rc = lstat(session->buffer, &st)) != 0)
                console_print(RED "stat '%s': %d %s\n" RESET, session->buffer, errno, strerror(errno));

            if (rc != 0)
            {
#ifndef __SWITCH__
                /* an error occurred */
                ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                ftp_send_response(session, 550, "unavailable\r\n");
                return LOOP_EXIT;
#else
                // probably archive bit set; list name with dummy stats
                memset(&st, 0, sizeof(st));
                console_print(RED "%s: type %u\n" RESET, dent->d_name, dent->d_type);
                switch (dent->d_type)
                {
                case DT_BLK:
                    st.st_mode = S_IFBLK;
                    break;

                case DT_CHR:
                    st.st_mode = S_IFCHR;
                    break;

                case DT_DIR:
                    st.st_mode = S_IFDIR;
                    break;

                case DT_FIFO:
                    st.st_mode = S_IFIFO;
                    break;

                case DT_LNK:
                    st.st_mode = S_IFLNK;
                    break;

                case DT_REG:
                case DT_UNKNOWN:
                    st.st_mode = S_IFREG;
                    break;

                case DT_SOCK:
                    st.st_mode = S_IFSOCK;
                    break;
                }
#endif
            }
#endif
            /* encode \n in path */
            len = strlen(dent->d_name);
            buffer = encode_path(dent->d_name, &len, false);
            if (buffer != NULL)
            {
                rc = ftp_session_fill_dirent(session, &st, buffer, len);
                free(buffer);
                if (rc != 0)
                {
                    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                    ftp_send_response(session, 425, "%s\r\n", strerror(rc));
                    return LOOP_EXIT;
                }
            }
            else
                session->buffersize = 0;
        }
        session->bufferpos = 0;
    }

    /* send any pending data */
    rc = send(session->data_fd, session->buffer + session->bufferpos,
              session->buffersize - session->bufferpos, 0);
    if (rc <= 0)
    {
        /* error sending data */
        if (rc < 0)
        {
            if (errno == EWOULDBLOCK)
                return LOOP_EXIT;
            console_print(RED "send: %d %s\n" RESET, errno, strerror(errno));
        }
        else
            console_print(YELLOW "send: %d %s\n" RESET, ECONNRESET, strerror(ECONNRESET));

        ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
        ftp_send_response(session, 426, "Connection broken during transfer\r\n");
        return LOOP_EXIT;
    }

    /* we can try to send more data */
    session->bufferpos += rc;
    return LOOP_CONTINUE;
}

/*! send a file to the client
 *
 *  @param[in] session ftp session
 *
 *  @returns whether to call again
 */
static loop_status_t
retrieve_transfer(ftp_session_t* session)
{
    ssize_t rc;

    if (session->bufferpos == session->buffersize)
    {
        /* we have sent all the data so read some more */
        rc = ftp_session_read_file(session);
        if (rc <= 0)
        {
            /* can't read any more data */
            ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
            if (rc < 0)
                ftp_send_response(session, 451, "Failed to read file\r\n");
            else
            {
                ftp_status_file_finished(session);
                ftp_send_response(session, 226, "OK\r\n");
            }
            return LOOP_EXIT;
        }

        /* we read some data so reset the session buffer to send */
        session->bufferpos = 0;
        session->buffersize = rc;
    }

    /* send any pending data; 16 KB per call instead of the old 4 KB keeps the
     * IPC count down and lets a 64 KB socket buffer fill within one poll */
    size_t send_size = session->buffersize - session->bufferpos;
    if (send_size > 0x10000)
        send_size = 0x10000;
    rc = send(session->data_fd, session->buffer + session->bufferpos,
              send_size, 0);
    if (rc <= 0)
    {
        /* error sending data */
        if (rc < 0)
        {
            if (errno == EWOULDBLOCK)
                return LOOP_EXIT;
            console_print(RED "send: %d %s\n" RESET, errno, strerror(errno));
        }
        else
            console_print(YELLOW "send: %d %s\n" RESET, ECONNRESET, strerror(ECONNRESET));

        ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
        ftp_send_response(session, 426, "Connection broken during transfer\r\n");
        return LOOP_EXIT;
    }

    /* we can try to send more data */
    session->bufferpos += rc;
    return LOOP_CONTINUE;
}

/*! send a file to the client
 *
 *  @param[in] session ftp session
 *
 *  @returns whether to call again
 */
static loop_status_t
store_transfer(ftp_session_t* session)
{
    ssize_t rc;

    if (session->bufferpos == session->buffersize)
    {
        /* we have written all the received data, so try to get some more */
        rc = recv(session->data_fd, session->buffer, sizeof(session->buffer), 0);
        if (rc <= 0)
        {
            /* can't read any more data */
            if (rc < 0)
            {
                if (errno == EWOULDBLOCK)
                    return LOOP_EXIT;
                console_print(RED "recv: %d %s\n" RESET, errno, strerror(errno));
            }

            ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);

            if (rc == 0)
            {
                ftp_status_file_finished(session);
                ftp_send_response(session, 226, "OK\r\n");
            }
            else
                ftp_send_response(session, 426, "Connection broken during transfer\r\n");
            return LOOP_EXIT;
        }

        /* we received some data so reset the session buffer to write */
        session->bufferpos = 0;
        session->buffersize = rc;
    }

    rc = ftp_session_write_file(session);
    if (rc <= 0)
    {
        /* error writing data */
        ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
        ftp_send_response(session, 451, "Failed to write file\r\n");
        return LOOP_EXIT;
    }

    /* we can try to receive more data */
    session->bufferpos += rc;
    return LOOP_CONTINUE;
}

/*! ftp_xfer_file mode */
typedef enum
{
    XFER_FILE_RETR, /*!< Retrieve a file */
    XFER_FILE_STOR, /*!< Store a file */
    XFER_FILE_APPE, /*!< Append a file */
} xfer_file_mode_t;

/*! Transfer a file
 *
 *  @param[in] session ftp session
 *  @param[in] args    ftp arguments
 *  @param[in] mode    transfer mode
 *
 *  @returns failure
 */
static void
ftp_xfer_file(ftp_session_t* session,
              const char* args,
              xfer_file_mode_t mode)
{
    int rc;

    /* build the path of the file to transfer */
    if (build_path(session, session->cwd, args) != 0)
    {
        rc = errno;
        ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
        ftp_send_response(session, 553, "%s\r\n", strerror(rc));
        return;
    }

    /* open the file for retrieving or storing */
    if (mode == XFER_FILE_RETR)
        rc = ftp_session_open_file_read(session);
    else
        rc = ftp_session_open_file_write(session, mode == XFER_FILE_APPE);

    if (rc != 0)
    {
        /* error opening the file */
        ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
        ftp_send_response(session, 450, "failed to open file\r\n");
        return;
    }

    /* remember the file for the status overlay */
    snprintf(session->xfer_path, sizeof(session->xfer_path), "%s", session->buffer);
    {
        const char* base_name = strrchr(session->buffer, '/');
        snprintf(session->xfer_name, sizeof(session->xfer_name), "%s",
                 base_name != NULL ? base_name + 1 : session->buffer);
    }
    session->xfer_is_upload = (mode != XFER_FILE_RETR);

    if (session->flags & (SESSION_PORT | SESSION_PASV))
    {
        ftp_session_set_state(session, DATA_CONNECT_STATE, CLOSE_DATA);

        if (session->flags & SESSION_PORT)
        {
            /* setup connection */
            rc = ftp_session_connect(session);
            if (rc != 0)
            {
                /* error connecting */
                ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                ftp_send_response(session, 425, "can't open data connection\r\n");
                return;
            }
        }

        /* set up the transfer */
        session->flags &= ~(SESSION_RECV | SESSION_SEND);
        if (mode == XFER_FILE_RETR)
        {
            session->flags |= SESSION_SEND;
            session->transfer = retrieve_transfer;
        }
        else
        {
            session->flags |= SESSION_RECV;
            session->transfer = store_transfer;
        }

        session->bufferpos = 0;
        session->buffersize = 0;

        return;
    }

    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
    ftp_send_response(session, 503, "Bad sequence of commands\r\n");
}

/*! Transfer a directory
 *
 *  @param[in] session    ftp session
 *  @param[in] args       ftp arguments
 *  @param[in] mode       transfer mode
 *  @param[in] workaround whether to workaround LIST -a
 */
static void
ftp_xfer_dir(ftp_session_t* session,
             const char* args,
             xfer_dir_mode_t mode,
             bool workaround)
{
    ssize_t rc;
    size_t len;
    struct stat st;
    char* buffer;

    /* set up the transfer */
    session->dir_mode = mode;
    session->flags &= ~SESSION_RECV;
    session->flags |= SESSION_SEND;

    session->transfer = list_transfer;
    session->buffersize = 0;
    session->bufferpos = 0;
    session->xfer_list_count = 0;

    if (strlen(args) > 0)
    {
        /* an argument was provided */
        if (build_path(session, session->cwd, args) != 0)
        {
            /* error building path */
            ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
            ftp_send_response(session, 550, "%s\r\n", strerror(errno));
            return;
        }

        /* check if this is a directory */
        session->dp = opendir(session->buffer);
        if (session->dp == NULL)
        {
            /* not a directory; check if it is a file */
            rc = stat(session->buffer, &st);
            if (rc != 0)
            {
                /* error getting stat */
                rc = errno;

                /* work around broken clients that think LIST -a is valid */
                if (workaround && mode == XFER_DIR_LIST)
                {
                    if (args[0] == '-' && (args[1] == 'a' || args[1] == 'l'))
                    {
                        if (args[2] == 0)
                            buffer = strdup(args + 2);
                        else
                            buffer = strdup(args + 3);

                        if (buffer != NULL)
                        {
                            ftp_xfer_dir(session, buffer, mode, false);
                            free(buffer);
                            return;
                        }

                        rc = ENOMEM;
                    }
                }

                ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                ftp_send_response(session, 550, "%s\r\n", strerror(rc));
                return;
            }
            else if (mode == XFER_DIR_MLSD)
            {
                /* specified file instead of directory for MLSD */
                ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                ftp_send_response(session, 501, "%s\r\n", strerror(EINVAL));
                return;
            }
            else if (mode == XFER_DIR_NLST)
            {
                /* NLST uses full path name */
                len = session->buffersize;
                buffer = encode_path(session->buffer, &len, false);
            }
            else
            {
                /* everything else uses base name */
                const char* base = strrchr(session->buffer, '/') + 1;

                len = strlen(base);
                buffer = encode_path(base, &len, false);
            }

            if (buffer)
            {
                rc = ftp_session_fill_dirent(session, &st, buffer, len);
                free(buffer);
            }
            else
                rc = ENOMEM;

            if (rc != 0)
            {
                ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                ftp_send_response(session, 550, "%s\r\n", strerror(rc));
                return;
            }
        }
        else
        {
            /* it was a directory, so set it as the lwd */
            memcpy(session->lwd, session->buffer, session->buffersize);
            session->lwd[session->buffersize] = 0;
            session->buffersize = 0;

            if (session->dir_mode == XFER_DIR_MLSD && (session->mlst_flags & SESSION_MLST_TYPE))
            {
                /* send this directory as type=cdir */
                rc = ftp_session_fill_dirent_cdir(session, session->lwd);
                if (rc != 0)
                {
                    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                    ftp_send_response(session, 550, "%s\r\n", strerror(rc));
                    return;
                }
            }
        }
    }
    else if (ftp_session_open_cwd(session) != 0)
    {
        /* no argument, but opening cwd failed */
        ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
        ftp_send_response(session, 550, "%s\r\n", strerror(errno));
        return;
    }
    else
    {
        /* set the cwd as the lwd */
        strcpy(session->lwd, session->cwd);
        session->buffersize = 0;

        if (session->dir_mode == XFER_DIR_MLSD && (session->mlst_flags & SESSION_MLST_TYPE))
        {
            /* send this directory as type=cdir */
            rc = ftp_session_fill_dirent_cdir(session, session->lwd);
            if (rc != 0)
            {
                ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                ftp_send_response(session, 550, "%s\r\n", strerror(rc));
                return;
            }
        }
    }

    if (mode == XFER_DIR_MLST || mode == XFER_DIR_STAT)
    {
        /* this is a little different; we have to send the data over the command socket */
        ftp_session_set_state(session, DATA_TRANSFER_STATE, CLOSE_PASV | CLOSE_DATA);
        session->data_fd = session->cmd_fd;
        session->flags |= SESSION_SEND;
        ftp_send_response(session, -213, "Status\r\n");
        return;
    }
    else if (session->flags & (SESSION_PORT | SESSION_PASV))
    {
        ftp_session_set_state(session, DATA_CONNECT_STATE, CLOSE_DATA);

        if (session->flags & SESSION_PORT)
        {
            /* setup connection */
            rc = ftp_session_connect(session);
            if (rc != 0)
            {
                /* error connecting */
                ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
                ftp_send_response(session, 425, "can't open data connection\r\n");
            }
        }

        return;
    }

    /* we must have got LIST/MLSD/MLST/NLST without a preceding PORT or PASV */
    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
    ftp_send_response(session, 503, "Bad sequence of commands\r\n");
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *                                                                           *
 *                          F T P   C O M M A N D S                          *
 *                                                                           *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*! @fn static void ABOR(ftp_session_t *session, const char *args)
 *
 *  @brief abort a transfer
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(ABOR)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    if (session->state == COMMAND_STATE)
    {
        ftp_send_response(session, 225, "No transfer to abort\r\n");
        return;
    }

    /* abort the transfer */
    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);

    /* send response for this request */
    ftp_send_response(session, 225, "Aborted\r\n");

    /* send response for transfer */
    ftp_send_response(session, 425, "Transfer aborted\r\n");
}

/*! @fn static void ALLO(ftp_session_t *session, const char *args)
 *
 *  @brief allocate space
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(ALLO)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    ftp_session_set_state(session, COMMAND_STATE, 0);

    ftp_send_response(session, 202, "superfluous command\r\n");
}

/*! @fn static void APPE(ftp_session_t *session, const char *args)
 *
 *  @brief append data to a file
 *
 *  @note requires a PASV or PORT connection
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(APPE)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    if (!is_session_authenticated(session))
        return;

    /* open the file in append mode */
    ftp_xfer_file(session, args, XFER_FILE_APPE);
}

/*! @fn static void CDUP(ftp_session_t *session, const char *args)
 *
 *  @brief CWD to parent directory
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(CDUP)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    if (!is_session_authenticated(session))
        return;

    /* change to parent directory */
    cd_up(session);
    ftp_send_response(session, 200, "OK\r\n");
}

/*! @fn static void CWD(ftp_session_t *session, const char *args)
 *
 *  @brief change working directory
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(CWD)
{
    struct stat st;
    int rc;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    if (!is_session_authenticated(session))
        return;

    /* .. is equivalent to CDUP */
    if (strcmp(args, "..") == 0)
    {
        cd_up(session);
        ftp_send_response(session, 200, "OK\r\n");
        return;
    }

    /* build the new cwd path */
    if (build_path(session, session->cwd, args) != 0)
    {
        ftp_send_response(session, 553, "%s\r\n", strerror(errno));
        return;
    }

    /* get the path status */
    rc = stat(session->buffer, &st);
    if (rc != 0)
    {
        console_print(RED "stat '%s': %d %s\n" RESET, session->buffer, errno, strerror(errno));
        ftp_send_response(session, 550, "unavailable\r\n");
        return;
    }

    /* make sure it is a directory */
    if (!S_ISDIR(st.st_mode))
    {
        ftp_send_response(session, 553, "not a directory\r\n");
        return;
    }

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-truncation"

    /* copy the path into the cwd */
    strncpy(session->cwd, session->buffer, sizeof(session->cwd));

#pragma GCC diagnostic pop

    ftp_send_response(session, 200, "OK\r\n");
}

/*! @fn static void DELE(ftp_session_t *session, const char *args)
 *
 *  @brief delete a file
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(DELE)
{
    int rc;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    if (!is_session_authenticated(session))
        return;

    /* build the file path */
    if (build_path(session, session->cwd, args) != 0)
    {
        ftp_send_response(session, 553, "%s\r\n", strerror(errno));
        return;
    }

    /* try to unlink the path */
    rc = unlink(session->buffer);
    if (rc != 0)
    {
        /* error unlinking the file */
        console_print(RED "unlink: %d %s\n" RESET, errno, strerror(errno));
        ftp_send_response(session, 550, "failed to delete file\r\n");
        return;
    }

    update_free_space();
    ftp_send_response(session, 250, "OK\r\n");
}

/*! @fn static void FEAT(ftp_session_t *session, const char *args)
 *
 *  @brief list server features
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(FEAT)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    ftp_session_set_state(session, COMMAND_STATE, 0);

    /* list our features */
    ftp_send_response(session, -211, "\r\n"
                                     " MDTM\r\n"
                                     " MLST Type%s;Size%s;Modify%s;Perm%s;UNIX.mode%s;\r\n"
                                     " PASV\r\n"
                                     " SIZE\r\n"
                                     " TVFS\r\n"
                                     " UTF8\r\n"
                                     "\r\n"
                                     "211 End\r\n",
                      session->mlst_flags & SESSION_MLST_TYPE ? "*" : "",
                      session->mlst_flags & SESSION_MLST_SIZE ? "*" : "",
                      session->mlst_flags & SESSION_MLST_MODIFY ? "*" : "",
                      session->mlst_flags & SESSION_MLST_PERM ? "*" : "",
                      session->mlst_flags & SESSION_MLST_UNIX_MODE ? "*" : "");
}

/*! @fn static void HELP(ftp_session_t *session, const char *args)
 *
 *  @brief print server help
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(HELP)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    ftp_session_set_state(session, COMMAND_STATE, 0);

    /* list our accepted commands */
    ftp_send_response(session, -214,
                      "The following commands are recognized\r\n"
                      " ABOR ALLO APPE CDUP CWD DELE FEAT HELP LIST MDTM MKD MLSD MLST MODE\r\n"
                      " NLST NOOP OPTS PASS PASV PORT PWD QUIT REST RETR RMD RNFR RNTO STAT\r\n"
                      " STOR STOU STRU SYST TYPE USER XCUP XCWD XMKD XPWD XRMD\r\n"
                      "214 End\r\n");
}

/*! @fn static void LIST(ftp_session_t *session, const char *args)
 *
 *  @brief retrieve a directory listing
 *
 *  @note Requires a PORT or PASV connection
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(LIST)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    if (!is_session_authenticated(session))
        return;

    /* open the path in LIST mode */
    ftp_xfer_dir(session, args, XFER_DIR_LIST, true);
}

/*! @fn static void MDTM(ftp_session_t *session, const char *args)
 *
 *  @brief get last modification time
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(MDTM)
{
    int rc;
#ifdef _3DS
    uint64_t mtime;
#else
    struct stat st;
#endif
    time_t t_mtime;
    struct tm* tm;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    if (!is_session_authenticated(session))
        return;

    /* build the path */
    if (build_path(session, session->cwd, args) != 0)
    {
        ftp_send_response(session, 553, "%s\r\n", strerror(errno));
        return;
    }

#ifdef _3DS
    rc = sdmc_getmtime(session->buffer, &mtime);
    if (rc != 0)
    {
        ftp_send_response(session, 550, "Error getting mtime\r\n");
        return;
    }
    t_mtime = mtime;
#else
    rc = stat(session->buffer, &st);
    if (rc != 0)
    {
        ftp_send_response(session, 550, "Error getting mtime\r\n");
        return;
    }
    t_mtime = st.st_mtime;
#endif

    tm = gmtime(&t_mtime);
    if (tm == NULL)
    {
        ftp_send_response(session, 550, "Error getting mtime\r\n");
        return;
    }

    session->buffersize = strftime(session->buffer, sizeof(session->buffer), "%Y%m%d%H%M%S", tm);
    if (session->buffersize == 0)
    {
        ftp_send_response(session, 550, "Error getting mtime\r\n");
        return;
    }

    session->buffer[session->buffersize] = 0;

    ftp_send_response(session, 213, "%s\r\n", session->buffer);
}
/*! @fn static void MKD(ftp_session_t *session, const char *args)
 *
 *  @brief create a directory
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(MKD)
{
    int rc;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    if (!is_session_authenticated(session))
        return;

    /* build the path */
    if (build_path(session, session->cwd, args) != 0)
    {
        ftp_send_response(session, 553, "%s\r\n", strerror(errno));
        return;
    }

    /* try to create the directory */
    rc = mkdir(session->buffer, 0755);
    if (rc != 0 && errno != EEXIST)
    {
        /* mkdir failure */
        console_print(RED "mkdir: %d %s\n" RESET, errno, strerror(errno));
        ftp_send_response(session, 550, "failed to create directory\r\n");
        return;
    }

    update_free_space();
    ftp_send_response(session, 250, "OK\r\n");
}

/*! @fn static void MLSD(ftp_session_t *session, const char *args)
 *
 *  @brief set transfer mode
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(MLSD)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    if (!is_session_authenticated(session))
        return;

    /* open the path in MLSD mode */
    ftp_xfer_dir(session, args, XFER_DIR_MLSD, true);
}

/*! @fn static void MLST(ftp_session_t *session, const char *args)
 *
 *  @brief set transfer mode
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(MLST)
{
    struct stat st;
    int rc;
    char* path;
    size_t len;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    if (!is_session_authenticated(session))
        return;

    /* build the path */
    if (build_path(session, session->cwd, args) != 0)
    {
        ftp_send_response(session, 501, "%s\r\n", strerror(errno));
        return;
    }

    /* stat path */
    rc = lstat(session->buffer, &st);
    if (rc != 0)
    {
        ftp_send_response(session, 550, "%s\r\n", strerror(errno));
        return;
    }

    /* encode \n in path */
    len = session->buffersize;
    path = encode_path(session->buffer, &len, true);
    if (!path)
    {
        ftp_send_response(session, 550, "%s\r\n", strerror(ENOMEM));
        return;
    }

    session->dir_mode = XFER_DIR_MLST;
    rc = ftp_session_fill_dirent(session, &st, path, len);
    free(path);
    if (rc != 0)
    {
        ftp_send_response(session, 550, "%s\r\n", strerror(errno));
        return;
    }

    path = malloc(session->buffersize + 1);
    if (!path)
    {
        ftp_send_response(session, 550, "%s\r\n", strerror(ENOMEM));
        return;
    }

    memcpy(path, session->buffer, session->buffersize);
    path[session->buffersize] = 0;
    ftp_send_response(session, -250, "Status\r\n%s250 End\r\n", path);
    free(path);
}

/*! @fn static void MODE(ftp_session_t *session, const char *args)
 *
 *  @brief set transfer mode
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(MODE)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    /* we only accept S (stream) mode */
    if (strcasecmp(args, "S") == 0)
    {
        ftp_send_response(session, 200, "OK\r\n");
        return;
    }

    ftp_send_response(session, 504, "unavailable\r\n");
}

/*! @fn static void NLST(ftp_session_t *session, const char *args)
 *
 *  @brief retrieve a name list
 *
 *  @note Requires a PASV or PORT connection
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(NLST)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    if (!is_session_authenticated(session))
        return;

    /* open the path in NLST mode */
    return ftp_xfer_dir(session, args, XFER_DIR_NLST, false);
}

/*! @fn static void NOOP(ftp_session_t *session, const char *args)
 *
 *  @brief no-op
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(NOOP)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    /* this is a no-op */
    ftp_send_response(session, 200, "OK\r\n");
}

/*! @fn static void OPTS(ftp_session_t *session, const char *args)
 *
 *  @brief set options
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(OPTS)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    /* we accept the following UTF8 options */
    if (strcasecmp(args, "UTF8") == 0 || strcasecmp(args, "UTF8 ON") == 0 || strcasecmp(args, "UTF8 NLST") == 0)
    {
        ftp_send_response(session, 200, "OK\r\n");
        return;
    }

    /* check MLST options */
    if (strncasecmp(args, "MLST ", 5) == 0)
    {
        static const struct
        {
            const char* name;
            session_mlst_flags_t flag;
        } mlst_flags[] =
            {
                {
                    "Type;",
                    SESSION_MLST_TYPE,
                },
                {
                    "Size;",
                    SESSION_MLST_SIZE,
                },
                {
                    "Modify;",
                    SESSION_MLST_MODIFY,
                },
                {
                    "Perm;",
                    SESSION_MLST_PERM,
                },
                {
                    "UNIX.mode;",
                    SESSION_MLST_UNIX_MODE,
                },
            };
        static const size_t num_mlst_flags = sizeof(mlst_flags) / sizeof(mlst_flags[0]);

        session_mlst_flags_t flags = 0;
        args += 5;
        const char* p = args;
        while (*p)
        {
            for (size_t i = 0; i < num_mlst_flags; ++i)
            {
                if (strncasecmp(mlst_flags[i].name, p, strlen(mlst_flags[i].name)) == 0)
                {
                    flags |= mlst_flags[i].flag;
                    p += strlen(mlst_flags[i].name) - 1;
                    break;
                }
            }

            while (*p && *p != ';')
                ++p;

            if (*p == ';')
                ++p;
        }

        session->mlst_flags = flags;
        ftp_send_response(session, 200, "MLST OPTS%s%s%s%s%s%s\r\n",
                          flags ? " " : "",
                          flags & SESSION_MLST_TYPE ? "Type;" : "",
                          flags & SESSION_MLST_SIZE ? "Size;" : "",
                          flags & SESSION_MLST_MODIFY ? "Modify;" : "",
                          flags & SESSION_MLST_PERM ? "Perm;" : "",
                          flags & SESSION_MLST_UNIX_MODE ? "UNIX.mode;" : "");
        return;
    }

    ftp_send_response(session, 504, "invalid argument\r\n");
}

/*! @fn static void PASV(ftp_session_t *session, const char *args)
 *
 *  @brief request an address to connect to
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(PASV)
{
    int rc;
    char buffer[INET_ADDRSTRLEN + 10];
    char* p;
    in_port_t port;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    if (!is_session_authenticated(session))
        return;

    memset(buffer, 0, sizeof(buffer));

    /* reset the state */
    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
    session->flags &= ~(SESSION_PASV | SESSION_PORT);

    /* create a socket to listen on. socket() can fail with ENOBUFS (errno 105)
     * while buffers of just-closed connections are still being returned to the
     * shared BSD pool; give them a moment and retry rather than failing the
     * transfer right away. */
    session->pasv_fd = socket(AF_INET, SOCK_STREAM, 0);
    for (int retry = 0; session->pasv_fd < 0 && errno == ENOBUFS && retry < 5; ++retry)
    {
        console_print(YELLOW "socket: ENOBUFS, retry %d\n" RESET, retry + 1);
        svcSleepThread(50000000L); /* 50 ms */
        session->pasv_fd = socket(AF_INET, SOCK_STREAM, 0);
    }
    if (session->pasv_fd < 0)
    {
        console_print(RED "socket: %d %s\n" RESET, errno, strerror(errno));
        ftp_send_response(session, 451, "PASV socket failed (errno %d)\r\n", errno);
        return;
    }

    /* set the socket options */
    rc = ftp_set_socket_options(session->pasv_fd);
    if (rc != 0)
    {
        /* failed to set socket options */
        ftp_session_close_pasv(session);
        ftp_send_response(session, 451, "PASV socket options failed\r\n");
        return;
    }

    /* grab a new port */
    session->pasv_addr.sin_port = htons(next_data_port());

#if defined(_3DS) || defined(__SWITCH__)
    console_print(YELLOW "binding to %s:%u\n" RESET,
                  inet_ntoa(session->pasv_addr.sin_addr),
                  ntohs(session->pasv_addr.sin_port));
#endif

    /* bind to the port */
    rc = bind(session->pasv_fd, (struct sockaddr*)&session->pasv_addr,
              sizeof(session->pasv_addr));
    if (rc != 0)
    {
        /* failed to bind */
        console_print(RED "bind: %d %s\n" RESET, errno, strerror(errno));
        ftp_session_close_pasv(session);
        ftp_send_response(session, 451, "PASV bind failed\r\n");
        return;
    }

    /* listen on the socket */
    rc = listen(session->pasv_fd, 1);
    if (rc != 0)
    {
        /* failed to listen */
        console_print(RED "listen: %d %s\n" RESET, errno, strerror(errno));
        ftp_session_close_pasv(session);
        ftp_send_response(session, 451, "PASV listen failed\r\n");
        return;
    }

#ifndef _3DS
    {
        /* get the socket address since we requested an ephemeral port */
        socklen_t addrlen = sizeof(session->pasv_addr);
        rc = getsockname(session->pasv_fd, (struct sockaddr*)&session->pasv_addr,
                         &addrlen);
        if (rc != 0)
        {
            /* failed to get socket address */
            console_print(RED "getsockname: %d %s\n" RESET, errno, strerror(errno));
            ftp_session_close_pasv(session);
            ftp_send_response(session, 451, "PASV getsockname failed\r\n");
            return;
        }
    }
#endif

    /* we are now listening on the socket */
    console_print(YELLOW "listening on %s:%u\n" RESET,
                  inet_ntoa(session->pasv_addr.sin_addr),
                  ntohs(session->pasv_addr.sin_port));
    session->flags |= SESSION_PASV;

    /* print the address in the ftp format */
    port = ntohs(session->pasv_addr.sin_port);
    strcpy(buffer, inet_ntoa(session->pasv_addr.sin_addr));
    sprintf(buffer + strlen(buffer), ",%u,%u",
            port >> 8, port & 0xFF);
    for (p = buffer; *p; ++p)
    {
        if (*p == '.')
            *p = ',';
    }

    ftp_send_response(session, 227, "Entering Passive Mode (%s)\r\n", buffer);
}

/*! @fn static void PORT(ftp_session_t *session, const char *args)
 *
 *  @brief provide an address for the server to connect to
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(PORT)
{
    char *addrstr, *p, *portstr = NULL;
    int commas = 0, rc;
    short port = 0;
    unsigned long val;
    struct sockaddr_in addr;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    if (!is_session_authenticated(session))
        return;

    /* reset the state */
    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
    session->flags &= ~(SESSION_PASV | SESSION_PORT);

    /* dup the args since they are const and we need to change it */
    addrstr = strdup(args);
    if (addrstr == NULL)
    {
        ftp_send_response(session, 425, "%s\r\n", strerror(ENOMEM));
        return;
    }

    /* replace a,b,c,d,e,f with a.b.c.d\0e.f */
    for (p = addrstr; *p; ++p)
    {
        if (*p == ',')
        {
            if (commas != 3)
                *p = '.';
            else
            {
                *p = 0;
                portstr = p + 1;
            }
            ++commas;
        }
    }

    /* make sure we got the right number of values */
    if (commas != 5 || portstr == NULL)
    {
        free(addrstr);
        ftp_send_response(session, 501, "%s\r\n", strerror(EINVAL));
        return;
    }

    /* parse the address */
    rc = inet_aton(addrstr, &addr.sin_addr);
    if (rc == 0)
    {
        free(addrstr);
        ftp_send_response(session, 501, "%s\r\n", strerror(EINVAL));
        return;
    }

    /* parse the port */
    val = 0;
    port = 0;
    for (p = portstr; *p; ++p)
    {
        if (!isdigit((int)*p))
        {
            if (p == portstr || *p != '.' || val > 0xFF)
            {
                free(addrstr);
                ftp_send_response(session, 501, "%s\r\n", strerror(EINVAL));
                return;
            }
            port <<= 8;
            port += val;
            val = 0;
        }
        else
        {
            val *= 10;
            val += *p - '0';
        }
    }

    /* validate the port */
    if (val > 0xFF || port > 0xFF)
    {
        free(addrstr);
        ftp_send_response(session, 501, "%s\r\n", strerror(EINVAL));
        return;
    }
    port <<= 8;
    port += val;

    /* fill in the address port and family */
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);

    free(addrstr);

    memcpy(&session->peer_addr, &addr, sizeof(addr));

    /* we are ready to connect to the client */
    session->flags |= SESSION_PORT;
    ftp_send_response(session, 200, "OK\r\n");
}

/*! @fn static void PWD(ftp_session_t *session, const char *args)
 *
 *  @brief print working directory
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(PWD)
{
    static char buffer[CMD_BUFFERSIZE];
    size_t len = sizeof(buffer), i;
    char* path;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    if (!is_session_authenticated(session))
        return;

    /* encode the cwd */
    len = strlen(session->cwd);
    path = encode_path(session->cwd, &len, true);
    if (path != NULL)
    {
        i = sprintf(buffer, "257 \"");
        if (i + len + 3 > sizeof(buffer))
        {
            /* buffer will overflow */
            free(path);
            ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
            ftp_send_response(session, 550, "unavailable\r\n");
            ftp_send_response(session, 425, "%s\r\n", strerror(EOVERFLOW));
            return;
        }
        memcpy(buffer + i, path, len);
        free(path);
        len += i;
        buffer[len++] = '"';
        buffer[len++] = '\r';
        buffer[len++] = '\n';

        ftp_send_response_buffer(session, buffer, len);
        return;
    }

    ftp_send_response(session, 425, "%s\r\n", strerror(ENOMEM));
}

/*! @fn static void QUIT(ftp_session_t *session, const char *args)
 *
 *  @brief terminate ftp session
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(QUIT)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    /* disconnect from the client */
    ftp_send_response(session, 221, "disconnecting\r\n");
    ftp_session_close_cmd(session);
}

/*! @fn static void REST(ftp_session_t *session, const char *args)
 *
 *  @brief restart a transfer
 *
 *  @note sets file position for a subsequent STOR operation
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(REST)
{
    const char* p;
    uint64_t pos = 0;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    if (!is_session_authenticated(session))
        return;

    /* make sure an argument is provided */
    if (args == NULL)
    {
        ftp_send_response(session, 504, "invalid argument\r\n");
        return;
    }

    /* parse the offset */
    for (p = args; *p; ++p)
    {
        if (!isdigit((int)*p))
        {
            ftp_send_response(session, 504, "invalid argument\r\n");
            return;
        }

        if (UINT64_MAX / 10 < pos)
        {
            ftp_send_response(session, 504, "invalid argument\r\n");
            return;
        }

        pos *= 10;

        if (UINT64_MAX - (*p - '0') < pos)
        {
            ftp_send_response(session, 504, "invalid argument\r\n");
            return;
        }

        pos += (*p - '0');
    }

    /* set the restart offset */
    session->filepos = pos;
    ftp_send_response(session, 200, "OK\r\n");
}

/*! @fn static void RETR(ftp_session_t *session, const char *args)
 *
 *  @brief retrieve a file
 *
 *  @note Requires a PASV or PORT connection
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(RETR)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    if (!is_session_authenticated(session))
        return;

    /* open the file to retrieve */
    return ftp_xfer_file(session, args, XFER_FILE_RETR);
}

/*! @fn static void RMD(ftp_session_t *session, const char *args)
 *
 *  @brief remove a directory
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(RMD)
{
    int rc;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    if (!is_session_authenticated(session))
        return;

    /* build the path to remove */
    if (build_path(session, session->cwd, args) != 0)
    {
        ftp_send_response(session, 553, "%s\r\n", strerror(errno));
        return;
    }

    /* remove the directory */
    rc = rmdir(session->buffer);
    if (rc != 0)
    {
        /* rmdir error */
        console_print(RED "rmdir: %d %s\n" RESET, errno, strerror(errno));
        ftp_send_response(session, 550, "failed to delete directory\r\n");
        return;
    }

    update_free_space();
    ftp_send_response(session, 250, "OK\r\n");
}

/*! @fn static void RNFR(ftp_session_t *session, const char *args)
 *
 *  @brief rename from
 *
 *  @note Must be followed by RNTO
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(RNFR)
{
    int rc;
    struct stat st;
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    if (!is_session_authenticated(session))
        return;

    /* build the path to rename from */
    if (build_path(session, session->cwd, args) != 0)
    {
        ftp_send_response(session, 553, "%s\r\n", strerror(errno));
        return;
    }

    /* make sure the path exists */
    rc = lstat(session->buffer, &st);
    if (rc != 0)
    {
        /* error getting path status */
        console_print(RED "lstat: %d %s\n" RESET, errno, strerror(errno));
        ftp_send_response(session, 450, "no such file or directory\r\n");
        return;
    }

    /* we are ready for RNTO */
    session->flags |= SESSION_RENAME;
    ftp_send_response(session, 350, "OK\r\n");
}

/*! @fn static void RNTO(ftp_session_t *session, const char *args)
 *
 *  @brief rename to
 *
 *  @note Must be preceded by RNFR
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(RNTO)
{
    static char rnfr[XFER_BUFFERSIZE]; // rename-from buffer
    int rc;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    if (!is_session_authenticated(session))
        return;

    /* make sure the previous command was RNFR */
    if (!(session->flags & SESSION_RENAME))
    {
        ftp_send_response(session, 503, "Bad sequence of commands\r\n");
        return;
    }

    /* clear the rename state */
    session->flags &= ~SESSION_RENAME;

    /* copy the RNFR path */
    memcpy(rnfr, session->buffer, XFER_BUFFERSIZE);

    /* build the path to rename to */
    if (build_path(session, session->cwd, args) != 0)
    {
        ftp_send_response(session, 554, "%s\r\n", strerror(errno));
        return;
    }

    /* rename the file */
    rc = rename(rnfr, session->buffer);
    if (rc != 0)
    {
        /* rename failure */
        console_print(RED "rename: %d %s\n" RESET, errno, strerror(errno));
        ftp_send_response(session, 550, "failed to rename file/directory\r\n");
        return;
    }

    update_free_space();
    ftp_send_response(session, 250, "OK\r\n");
}

/*! @fn static void SIZE(ftp_session_t *session, const char *args)
 *
 *  @brief get file size
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(SIZE)
{
    int rc;
    struct stat st;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    if (!is_session_authenticated(session))
        return;

    /* build the path to stat */
    if (build_path(session, session->cwd, args) != 0)
    {
        ftp_send_response(session, 553, "%s\r\n", strerror(errno));
        return;
    }

    rc = stat(session->buffer, &st);
    if (rc != 0 || !S_ISREG(st.st_mode))
    {
        ftp_send_response(session, 550, "Could not get file size.\r\n");
        return;
    }

    ftp_send_response(session, 213, "%" PRIu64 "\r\n",
                      (uint64_t)st.st_size);
}

/*! @fn static void STAT(ftp_session_t *session, const char *args)
 *
 *  @brief get status
 *
 *  @note If no argument is supplied, and a transfer is occurring, get the
 *        current transfer status. If no argument is supplied, and no transfer
 *        is occurring, get the server status. If an argument is supplied, this
 *        is equivalent to LIST, except the data is sent over the command
 *        socket.
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(STAT)
{
    time_t uptime = time(NULL) - start_time;
    int hours = uptime / 3600;
    int minutes = (uptime / 60) % 60;
    int seconds = uptime % 60;

    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    if (!is_session_authenticated(session))
        return;

    if (session->state == DATA_CONNECT_STATE)
    {
        /* we are waiting to connect to the client */
        ftp_send_response(session, -211, "FTP server status\r\n"
                                         " Waiting for data connection\r\n"
                                         "211 End\r\n");
        return;
    }
    else if (session->state == DATA_TRANSFER_STATE)
    {
        /* we are in the middle of a transfer */
        ftp_send_response(session, -211, "FTP server status\r\n"
                                         " Transferred %" PRIu64 " bytes\r\n"
                                         "211 End\r\n",
                          session->filepos);
        return;
    }

    if (strlen(args) == 0)
    {
        /* no argument provided, send the server status */
        ftp_send_response(session, -211, "FTP server status\r\n"
                                         " Uptime: %02d:%02d:%02d\r\n"
                                         "211 End\r\n",
                          hours, minutes, seconds);
        return;
    }

    /* argument provided, open the path in STAT mode */
    ftp_xfer_dir(session, args, XFER_DIR_STAT, false);
}

/*! @fn static void STOR(ftp_session_t *session, const char *args)
 *
 *  @brief store a file
 *
 *  @note Requires a PASV or PORT connection
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(STOR)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    if (!is_session_authenticated(session))
        return;

    /* open the file to store */
    return ftp_xfer_file(session, args, XFER_FILE_STOR);
}

/*! @fn static void STOU(ftp_session_t *session, const char *args)
 *
 *  @brief store a unique file
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(STOU)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");

    /* we do not support this yet */
    ftp_session_set_state(session, COMMAND_STATE, 0);
    ftp_send_response(session, 502, "unavailable\r\n");
}

/*! @fn static void STRU(ftp_session_t *session, const char *args)
 *
 *  @brief set file structure
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(STRU)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    /* we only support F (no structure) mode */
    if (strcasecmp(args, "F") == 0)
    {
        ftp_send_response(session, 200, "OK\r\n");
        return;
    }

    ftp_send_response(session, 504, "unavailable\r\n");
}

/*! @fn static void SYST(ftp_session_t *session, const char *args)
 *
 *  @brief identify system
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(SYST)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    /* we are UNIX compliant with 8-bit characters */
    ftp_send_response(session, 215, "UNIX Type: L8\r\n");
}

/*! @fn static void TYPE(ftp_session_t *session, const char *args)
 *
 *  @brief set transfer mode
 *
 *  @note transfer mode is always binary
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(TYPE)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    ftp_session_set_state(session, COMMAND_STATE, 0);

    /* we always transfer in binary mode */
    ftp_send_response(session, 200, "OK\r\n");
}

/*! @fn static void USER(ftp_session_t *session, const char *args)
 *
 *  @brief provide user name
 *
 *  @param[in] session ftp session
 *  @param[in] args    username
 */
FTP_DECLARE(USER)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    char str_anony[2];
    ini_gets("Anonymous", "anonymous:", "0", str_anony, sizearray(str_anony), CONFIGPATH);
    if (*str_anony == '1')
    {
        session->user_ok = true;
        session->pass_ok = true;
        ftp_send_response(session, 230, "OK\r\n");
        if (session->led)
            flash_led_connect();
        return;
    }

    // reset authentication state
    session->user_ok = false;
    session->pass_ok = false;
    char str_user[64];
    ini_gets("User", "user:", "dummy", str_user, sizearray(str_user), CONFIGPATH);
    if (*str_user == '\0')
    {
        user_pass_not_set(session);
        return;
    }
    if (strcmp(str_user, args) == 0)
    {
        // username is ok, wait for the password
        session->user_ok = true;
    }
    ftp_send_response(session, 331, "Password required\r\n");
}

/*! @fn static void PASS(ftp_session_t *session, const char *args)
 *
 *  @brief provide password
 *
 *  @param[in] session ftp session
 *  @param[in] args    arguments
 */
FTP_DECLARE(PASS)
{
    console_print(CYAN "%s %s\n" RESET, __func__, args ? args : "");
    char str_anony[2];
    ini_gets("Anonymous", "anonymous:", "0", str_anony, sizearray(str_anony), CONFIGPATH);
    if (*str_anony == '1')
    {
        session->user_ok = true;
        session->pass_ok = true;
        ftp_send_response(session, 230, "OK\r\n");
        if (session->led)
            flash_led_connect();
        return;
    }

    // reset authentication state
    session->pass_ok = false;
    char str_pass[64];
    ini_gets("Password", "password:", "dummy", str_pass, sizearray(str_pass), CONFIGPATH);
    if (*str_pass == '\0')
    {
        user_pass_not_set(session);
        return;
    }
    if (strcmp(str_pass, args) == 0)
    {
        // password is ok
        session->pass_ok = true;
    }

    // check username and password state
    if (is_session_authenticated(session))
    {
        ftp_session_set_state(session, COMMAND_STATE, 0);
        ftp_send_response(session, 230, "OK\r\n");
        if (session->led)
            flash_led_connect();
    }
}

/*! get the LED setting for connections from the ini file
 *
 *  @returns true if LED should light up on connection, false if not
 */
bool get_session_led_setting()
{
    char str_led[2];
    ini_gets("LED", "led:", "1", str_led, sizearray(str_led), CONFIGPATH);
    return *str_led == '1';
}

/*! check the session authentication and send out an error if not completely authenticated.
 *
 *  @returns true if authentication is ok, false if not
 */
bool is_session_authenticated(ftp_session_t* session)
{
    if (session->user_ok && session->pass_ok)
        return true;

    console_print(RED "command denied, not authenticated\n" RESET);
    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
    ftp_send_response(session, 430, "Unknown user or password, please check /config/sys-ftpd/config.ini\r\n");
    ftp_session_close_cmd(session);
    return false;
}

void user_pass_not_set(ftp_session_t* session)
{
    ftp_session_set_state(session, COMMAND_STATE, CLOSE_PASV | CLOSE_DATA);
    ftp_send_response(session, 430, "User or password are not set. They must be set in /config/sys-ftpd/config.ini\r\n");
    ftp_session_close_cmd(session);
}

/* ---- Ultrahand live notification (on-screen HUD without opening a menu) ----
 *
 * Ultrahand renders any .notify JSON dropped into
 * sdmc:/config/ultrahand/notifications/ as a toast over the running app, so a
 * sysmodule can show a HUD on its own. With "update": true the toast follows
 * its file: rewriting the same file swaps the text in place (README of the
 * format: NOTIFICATIONS.md in ppkantorski/libultrahand).
 *
 * While a file transfer runs this file is rewritten about three times a
 * second with the same fields the status overlay page shows. When the
 * transfer ends it is rewritten once with "update": false so Ultrahand times
 * it out; if the user dismisses the toast the file is gone and we stop
 * rewriting it until the next transfer.
 */
#if defined(__SWITCH__)
#define SYSFTPD_NOTIFY_DIR "sdmc:/config/ultrahand/notifications"

static char g_notify_path[192];
static bool g_notify_posted = false; /* a live toast file exists for this transfer */
static uint64_t g_notify_last_write_ns = 0;

static void ftp_notify_escape(char* dst, size_t cap, const char* src)
{
    size_t out = 0;
    for (const char* p = src; *p != '\0' && out + 2 < cap; ++p)
    {
        const char c = *p;
        if (c == '"' || c == '\\')
        {
            dst[out++] = '\\';
            dst[out++] = c;
        }
        else if ((unsigned char)c >= 0x20)
        {
            dst[out++] = c;
        }
    }
    dst[out] = '\0';
}

static void ftp_notify_format_bytes(char* out, size_t cap, uint64_t bytes)
{
    if (bytes < 1024ULL)
        snprintf(out, cap, "%llu B", (unsigned long long)bytes);
    else if (bytes < 1024ULL * 1024ULL)
        snprintf(out, cap, "%.0f KB", (double)bytes / 1024.0);
    else if (bytes < 1024ULL * 1024ULL * 1024ULL)
        snprintf(out, cap, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    else
        snprintf(out, cap, "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
}

/* Speed in megabits per second (network convention: 1 Mbps = 1e6 bit/s). */
static void ftp_notify_format_bitrate(char* out, size_t cap, uint64_t bytes_per_sec)
{
    const double bits = (double)bytes_per_sec * 8.0;
    if (bits < 1000.0)
        snprintf(out, cap, "%.0f bps", bits);
    else if (bits < 1000000.0)
        snprintf(out, cap, "%.0f Kbps", bits / 1000.0);
    else if (bits < 1000000000.0)
        snprintf(out, cap, "%.1f Mbps", bits / 1000000.0);
    else
        snprintf(out, cap, "%.2f Gbps", bits / 1000000000.0);
}

/* Builds the JSON for the toast. `final` writes the closing summary
 * ("update": false) that times out after its duration.
 *
 * The toast box is 448 px wide on a 1280 px screen and Ultrahand fixes that
 * width (NOTIF_WIDTH in libtesla); the .notify format has no width key. So
 * the fields are packed into three rows that fit it:
 *   1. title: state, percentage and files left (bold, updated in place)
 *   2. the full path, which also carries the file name
 *   3. ASCII bar, bytes done / total, speed, ETA (or bytes sent + speed for
 *      uploads, whose size FTP never tells the server)
 * "scroll": true stays on so a path or line a bit too long scrolls sideways
 * instead of wrapping into more rows. */
static int ftp_notify_json(char* json, size_t cap, const sysftpd_transfer_status_t* st, bool final)
{
    char path[320];
    ftp_notify_escape(path, sizeof(path), st->path[0] ? st->path : "-");

    char done[40], size[40], speed[40];
    ftp_notify_format_bytes(done, sizeof(done), st->file_done);
    ftp_notify_format_bytes(size, sizeof(size), st->file_size);
    ftp_notify_format_bitrate(speed, sizeof(speed), st->speed_bytes_per_sec);

    const bool have_size = st->file_size > 0;

    /* 10 cell ASCII progress bar, fits any font */
    char bar[16];
    int filled = 0;
    if (have_size)
        filled = (int)((st->file_done * 10ULL) / st->file_size);
    if (filled > 10)
        filled = 10;
    bar[0] = '[';
    for (int i = 0; i < 10; ++i)
        bar[1 + i] = i < filled ? '#' : '-';
    bar[11] = ']';
    bar[12] = '\0';

    /* row 1: title */
    char title[96];
    if (final)
    {
        snprintf(title, sizeof(title), "sys-ftpd \xc2\xb7 Finished");
    }
    else if (st->is_upload)
    {
        if (st->files_left == SYSFTPD_FILES_UNKNOWN)
            snprintf(title, sizeof(title), "sys-ftpd \xc2\xb7 Uploading");
        else
            snprintf(title, sizeof(title), "sys-ftpd \xc2\xb7 Uploading \xc2\xb7 left %u", (unsigned)st->files_left);
    }
    else
    {
        char percent[16] = "";
        if (have_size)
        {
            u64 pct = (st->file_done * 100ULL) / st->file_size;
            if (pct > 100)
                pct = 100;
            snprintf(percent, sizeof(percent), " %llu%%", (unsigned long long)pct);
        }
        if (st->files_left == SYSFTPD_FILES_UNKNOWN)
            snprintf(title, sizeof(title), "sys-ftpd \xc2\xb7 Downloading%s", percent);
        else
            snprintf(title, sizeof(title), "sys-ftpd \xc2\xb7 Downloading%s \xc2\xb7 left %u", percent, (unsigned)st->files_left);
    }

    /* row 2: bytes / speed / time left */
    char stats[160];
    if (final)
    {
        char files[64] = "";
        if (st->files_left == SYSFTPD_FILES_UNKNOWN)
            snprintf(files, sizeof(files), "%u done", (unsigned)st->files_done);
        else
            snprintf(files, sizeof(files), "left %u (%u done)", (unsigned)st->files_left, (unsigned)st->files_done);
        if (have_size)
            snprintf(stats, sizeof(stats), "%s/%s \xc2\xb7 %s", done, size, files);
        else
            snprintf(stats, sizeof(stats), "%s sent \xc2\xb7 %s", done, files);
    }
    else if (st->is_upload)
    {
        snprintf(stats, sizeof(stats), "%s sent \xc2\xb7 %s", done, st->speed_bytes_per_sec > 0 ? speed : (char*)"-");
    }
    else if (have_size)
    {
        char eta[32] = "-";
        if (st->speed_bytes_per_sec > 0 && st->file_done < st->file_size)
            snprintf(eta, sizeof(eta), "%llu s", (unsigned long long)((st->file_size - st->file_done) / st->speed_bytes_per_sec));
        snprintf(stats, sizeof(stats), "%s %s/%s \xc2\xb7 %s \xc2\xb7 ETA %s", bar, done, size,
                 st->speed_bytes_per_sec > 0 ? speed : "-", eta);
    }
    else
    {
        snprintf(stats, sizeof(stats), "%s sent", done);
    }

    return snprintf(json, cap,
                    "{\n"
                    "    \"title\": \"%s\",\n"
                    "    \"text\": \"%s\\n%s\",\n"
                    "    \"font_size\": 18,\n"
                    "    \"duration\": 5000,\n"
                    "    \"priority\": 30,\n"
                    "    \"silent\": true,\n"
                    "    \"scroll\": true,\n"
                    "    \"update\": %s,\n"
                    "    \"live_timeout\": 12000\n"
                    "}\n",
                    title, path, stats, final ? "false" : "true");
}

static bool ftp_notify_directory_exists(void)
{
    struct stat st;
    return stat(SYSFTPD_NOTIFY_DIR, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool ftp_notify_file_listed(const char* path)
{
    const char* base = strrchr(path, '/');
    if (base == NULL)
        return false;
    base++;
    bool found = false;
    DIR* dir = opendir(SYSFTPD_NOTIFY_DIR);
    if (dir != NULL)
    {
        struct dirent* ent;
        while ((ent = readdir(dir)) != NULL)
        {
            if (strcmp(ent->d_name, base) == 0)
            {
                found = true;
                break;
            }
        }
        closedir(dir);
    }
    return found;
}

/* Post a new live toast: write "<name>.tmp" then rename, so Ultrahand never
 * reads a half-written file. */
static bool ftp_notify_post(const char* json, int len, uint64_t tick)
{
    snprintf(g_notify_path, sizeof(g_notify_path), "%s/sys-ftpd-%llu.notify", SYSFTPD_NOTIFY_DIR,
             (unsigned long long)tick);
    char tmp[sizeof(g_notify_path) + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_notify_path);
    FILE* fp = fopen(tmp, "wb");
    if (fp == NULL)
        return false;
    setvbuf(fp, NULL, _IONBF, 0);
    fwrite(json, 1, (size_t)len, fp);
    fclose(fp);
    if (rename(tmp, g_notify_path) != 0)
    {
        unlink(tmp);
        return false;
    }
    return true;
}

/* Rewrite the shown toast in place. A file opened for writing cannot be
 * written past its current end on Horizon, so truncate first. */
static bool ftp_notify_rewrite(const char* json, int len)
{
    FILE* fp = fopen(g_notify_path, "r+b");
    if (fp == NULL)
        return false;
    setvbuf(fp, NULL, _IONBF, 0);
    ftruncate(fileno(fp), len);
    fwrite(json, 1, (size_t)len, fp);
    fclose(fp);
    return true;
}

/* Live notifications ("update": true) are supported from Ultrahand 2.7.0 on.
 * Ourselves we cannot ask Ultrahand its version, but its overlay binary
 * carries the notification keys it parses, so look for the newest one
 * ("live_timeout") in sdmc:/switch/.overlays/ovlmenu.ovl. Checked once per
 * boot, on the first toast. */
static bool ftp_notify_live_supported(void)
{
    static int cached = -1;
    if (cached >= 0)
        return cached != 0;
    cached = 0;

    FILE* fp = fopen("sdmc:/switch/.overlays/ovlmenu.ovl", "rb");
    if (fp != NULL)
    {
        const char key[] = "live_timeout";
        const size_t key_len = sizeof(key) - 1;
        static char chunk[16384];
        size_t matched = 0;
        size_t got;
        while ((got = fread(chunk, 1, sizeof(chunk), fp)) > 0 && cached == 0)
        {
            for (size_t i = 0; i < got; ++i)
            {
                if (chunk[i] == key[matched])
                {
                    if (++matched == key_len)
                    {
                        cached = 1;
                        break;
                    }
                }
                else
                {
                    matched = chunk[i] == key[0] ? 1 : 0;
                }
            }
        }
        fclose(fp);
    }
    return cached != 0;
}

/* A rewrite failed and the file is no longer listed in the folder. Whose move:
 *  - live-capable Ultrahand: the user dismissed the toast. Stay down.
 *  - older Ultrahand (before 2.7.0, no "update" support): it showed the file
 *    as a plain toast, timed it out and deleted it. Post a fresh one with the
 *    current numbers so the HUD stays on screen while the transfer runs. */
static bool ftp_notify_after_loss(const sysftpd_transfer_status_t* st)
{
    if (ftp_notify_live_supported())
        return false;
    char json[1400];
    const int len = ftp_notify_json(json, sizeof(json), st, false);
    return ftp_notify_post(json, len, armGetSystemTick());
}

/* Called from ftp_status_publish once the status record is built.
 * `status.active` tells whether a file transfer is running now. */
static void ftp_notify_tick(const sysftpd_transfer_status_t* status, uint64_t now_ns)
{
    if (!g_hud_enabled)
    {
        /* HUD turned off (config.ini edited or the overlay page toggle): take a
         * live toast down at once and stop updating it. */
        if (g_notify_posted)
        {
            if (g_notify_path[0] != '\0')
                remove(g_notify_path);
            g_notify_posted = false;
            g_notify_path[0] = '\0';
        }
        return;
    }
    /* A batch of files has short gaps between them (226 sent, next STOR/RETR a
     * few ms later). Closing the toast on every gap would queue one summary per
     * file, so the toast stays live until the line has been quiet for 2 s. */
    constexpr uint64_t kIdleGraceNs = 2000000000ULL;

    static uint64_t last_active_ns = 0;
    static sysftpd_transfer_status_t last_active;
    static bool notify_dismissed = false; /* the user took this transfer's toast down */

    const bool active = status->active != 0;

    if (active)
    {
        last_active = *status;
        last_active_ns = now_ns;

        if (!g_notify_posted && !notify_dismissed)
        {
            g_notify_files_done = status->files_done;
            g_notify_files_left = status->files_left;

            /* first bytes of a transfer: post a fresh live toast */
            if (ftp_notify_directory_exists())
            {
                char json[1400];
                const int len = ftp_notify_json(json, sizeof(json), status, false);
                if (ftp_notify_post( json, len, armGetSystemTick()))
                {
                    g_notify_posted = true;
                    g_notify_last_write_ns = now_ns;
                }
            }
        }
        else if (now_ns - g_notify_last_write_ns >= 300000000ULL)
        {
            /* live update, about three times a second (Ultrahand polls every 300 ms) */
            char json[1400];
            const int len = ftp_notify_json(json, sizeof(json), status, false);
            if (ftp_notify_rewrite(json, len))
                g_notify_last_write_ns = now_ns;
            else if (!ftp_notify_file_listed(g_notify_path))
            {
                if (ftp_notify_after_loss(status))
                    g_notify_last_write_ns = now_ns;
                else
                {
                    /* dismissed on a live-capable Ultrahand: do not recreate it
                     * until the next transfer */
                    g_notify_posted = false;
                    g_notify_path[0] = '\0';
                    notify_dismissed = true;
                }
            }
        }
        return;
    }

    /* no transfer running now */
    if (g_notify_posted)
    {
        if (now_ns - last_active_ns < kIdleGraceNs)
        {
            /* keep the live toast as it is; a new file may start any moment */
            if (now_ns - g_notify_last_write_ns >= 300000000ULL)
            {
                char json[1400];
                const int len = ftp_notify_json(json, sizeof(json), &last_active, false);
                if (ftp_notify_rewrite(json, len))
                    g_notify_last_write_ns = now_ns;
                else if (!ftp_notify_file_listed(g_notify_path))
                {
                    if (ftp_notify_after_loss(&last_active))
                        g_notify_last_write_ns = now_ns;
                    else
                    {
                        g_notify_posted = false;
                        g_notify_path[0] = '\0';
                        notify_dismissed = true;
                    }
                }
            }
            return;
        }

        /* quiet for 2 s: closing summary, then Ultrahand times the toast out */
        last_active.files_done = g_notify_files_done;
        last_active.files_left = g_notify_files_left;
        char json[1400];
        const int len = ftp_notify_json(json, sizeof(json), &last_active, true);
        if (!ftp_notify_rewrite(json, len) && !ftp_notify_live_supported())
        {
            /* older Ultrahand deleted the toast file when its 5 s ran out: post
             * the summary as its own notification so the result still shows */
            (void)ftp_notify_post(json, len, armGetSystemTick());
        }
        g_notify_posted = false;
        g_notify_path[0] = '\0';
    }
    notify_dismissed = false; /* a later transfer gets a fresh toast */
}
#endif

/*! Publish transfer state for the overlay (see status.h).
 *
 *  Called from the main loop; at most every 100 ms. While a file transfer is
 *  running the status file is rewritten every 250 ms, plus once on each state
 *  change (transfer start, transfer end). */
void
ftp_status_publish(void)
{
#if defined(__SWITCH__)
    static uint64_t last_call_ns = 0;
    static sysftpd_transfer_status_t published;
    static uint64_t last_write_ns = 0;
    static const ftp_session_t* speed_session = NULL;
    static uint64_t speed_prev_bytes = 0;
    static uint64_t speed_prev_ns = 0;
    static uint64_t speed_ewma = 0;

    uint64_t now_ns = armTicksToNs(armGetSystemTick());
    if (now_ns - last_call_ns < 100000000ULL)
        return;
    last_call_ns = now_ns;

    /* Re-read [HUD] enabled: every 2 s, so the toggle on the overlay page applies
     * without rebooting the console. */
    static uint64_t hud_config_checked_ns = 0;
    if (now_ns - hud_config_checked_ns >= 2000000000ULL)
    {
        hud_config_checked_ns = now_ns;
        char hud_value[8];
        ini_gets("HUD", "enabled:", "1", hud_value, sizeof(hud_value), CONFIGPATH);
        ftp_set_hud_enabled(hud_value[0] == '1');
    }

    ftp_session_t* active = NULL;
    for (ftp_session_t* session = sessions; session != NULL; session = session->next)
    {
        if (session->state == DATA_TRANSFER_STATE &&
            (session->transfer == retrieve_transfer || session->transfer == store_transfer))
        {
            active = session;
            break;
        }
    }

    sysftpd_transfer_status_t status;
    memset(&status, 0, sizeof(status));
    status.magic = SYSFTPD_STATUS_MAGIC;
    status.version = SYSFTPD_STATUS_VERSION;
    status.written_tick_ns = now_ns;
    status.files_left = SYSFTPD_FILES_UNKNOWN;

    if (active != NULL)
    {
        status.active = 1;
        status.is_upload = active->xfer_is_upload ? 1u : 0u;
        status.file_size = active->filesize;
        status.file_done = active->filepos;
        status.session_done_bytes = active->xfer_session_bytes + active->filepos;
        status.files_done = active->xfer_files_done;
        if (active->xfer_listed_files != SYSFTPD_FILES_UNKNOWN)
        {
            status.files_left = active->xfer_listed_done < active->xfer_listed_files
                                    ? active->xfer_listed_files - active->xfer_listed_done
                                    : 0;
        }
        snprintf(status.path, sizeof(status.path), "%s", active->xfer_path);
        snprintf(status.name, sizeof(status.name), "%s", active->xfer_name);

        /* smoothed bytes per second, computed from the progress of this file */
        if (speed_session == active && now_ns > speed_prev_ns)
        {
            uint64_t delta = active->filepos > speed_prev_bytes ? active->filepos - speed_prev_bytes : 0;
            uint64_t instance = (delta * 1000000000ULL) / (now_ns - speed_prev_ns);
            speed_ewma = speed_ewma == 0 ? instance : (speed_ewma * 7 + instance) / 8;
        }
        else
        {
            speed_session = active;
            speed_ewma = 0;
        }
        speed_prev_bytes = active->filepos;
        speed_prev_ns = now_ns;
        status.speed_bytes_per_sec = speed_ewma;
    }
    else
    {
        speed_session = NULL;
        speed_ewma = 0;
    }

    bool state_changed = status.active != published.active;
    bool periodic = status.active && now_ns - last_write_ns >= 250000000ULL;
    if (state_changed || periodic)
    {
        FILE* fp = fopen(SYSFTPD_STATUS_PATH_SDMC, "wb");
        if (fp != NULL)
        {
            fwrite(&status, sizeof(status), 1, fp);
            fclose(fp);
            published = status;
            last_write_ns = now_ns;
        }
    }

    ftp_notify_tick(&status, now_ns);
#endif
}
