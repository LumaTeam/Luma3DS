/*
*   This file is part of Luma3DS
*   Copyright (C) 2016-2020 Aurora Wright, TuxSH
*
*   This program is free software: you can redistribute it and/or modify
*   it under the terms of the GNU General Public License as published by
*   the Free Software Foundation, either version 3 of the License, or
*   (at your option) any later version.
*
*   This program is distributed in the hope that it will be useful,
*   but WITHOUT ANY WARRANTY; without even the implied warranty of
*   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
*   GNU General Public License for more details.
*
*   You should have received a copy of the GNU General Public License
*   along with this program.  If not, see <http://www.gnu.org/licenses/>.
*
*   Additional Terms 7.b and 7.c of GPLv3 apply to this file:
*       * Requiring preservation of specified reasonable legal notices or
*         author attributions in that material or in the Appropriate Legal
*         Notices displayed by works containing it.
*       * Prohibiting misrepresentation of the origin of that material, or
*         requiring that modified versions of such material be marked in
*         reasonable ways as different from the original version.
*/

#include <3ds.h>
#include <string.h>
#include <strings.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <poll.h>
#include <time.h>

#include "fmt.h"
#include "ftp_server.h"
#include "ftp_crypto.h"
#include "minisoc.h"
#include "ifile.h"
#include "menu.h"
#include "utils.h"

#define FTP_LINE_MAX            256
#define FTP_RESP_MAX            512
#define FTP_DATA_PORT_MIN       5001
#define FTP_DATA_PORT_MAX       5050
#define FTP_SOCKET_BUF          (32 * 1024)
#define FTP_XFER_BUF            (64 * 1024)
#define FTP_UPLOAD_BUF          (128 * 1024)
#define FTP_POLL_MS             100
#define FTP_READ_POLL_MS        200
#define FTP_DATA_ACCEPT_TRIES   50
#define FTP_IDLE_POLLS          (60 * 1000 / FTP_READ_POLL_MS)

static LightLock ftpStatusLock;
static FtpServerStatus ftpStatus;
static FtpServerSettings ftpSettings;
static u64 ftpTransferStarted;
static u8 CTR_ALIGN(0x1000) ftpTransferBuffer[FTP_UPLOAD_BUF];
static Handle ftpServerThreadStartedEvent;
static Result ftpServerStartResult;
static bool ftpServerStopRequested;
static int ftpListenSock = -1;
static bool ftpSessionActive;
static u64 ftpLastRejectCheck;

static MyThread ftpServerThread;
static u8 CTR_ALIGN(8) ftpServerThreadStack[0x8000];

typedef struct
{
    FtpTlsConnection ctrl;
    bool pbszSet;
    bool protectedData;
    bool closeRequested;
    unsigned loginFailures;
    char cwd[256]; // Absolute path on the SD card
    bool userAccepted;
    bool loggedIn;
    u32 clientAddress;
    int pasvSock; // -1 if no passive socket is open
    u8 input[512];
    size_t inputPos;
    size_t inputEnd;
} FtpSession;

static void ftpServerThreadMain(void);

typedef enum FtpLedState
{
    FTP_LED_OFF,
    FTP_LED_READY,
    FTP_LED_TRANSFER,
    FTP_LED_ERROR,
} FtpLedState;

static void FtpServer_LedSet(FtpLedState state)
{
    InfoLedPattern pattern = {0};
    pattern.delay = 4; // One pattern sample every 250 ms.
    if(state == FTP_LED_READY)
        memset(pattern.greenPattern, 0xFF, sizeof(pattern.greenPattern));
    else if(state == FTP_LED_TRANSFER)
    {
        for(size_t i = 0; i < sizeof(pattern.greenPattern); i += 2)
            pattern.greenPattern[i] = 0xFF;
    }
    else if(state == FTP_LED_ERROR)
        memset(pattern.redPattern, 0xFF, sizeof(pattern.redPattern));

    if(R_SUCCEEDED(mcuHwcInit()))
    {
        MCUHWC_SetInfoLedPattern(&pattern);
        mcuHwcExit();
    }
}

void FtpServer_Init(void)
{
    LightLock_Init(&ftpStatusLock);
    FtpCrypto_Init();
}

void FtpServer_GetStatus(FtpServerStatus *out)
{
    LightLock_Lock(&ftpStatusLock);
    *out = ftpStatus;
    if(out->transfer == FTP_TRANSFER_UPLOAD || out->transfer == FTP_TRANSFER_DOWNLOAD)
        out->elapsedTicks = svcGetSystemTick() - ftpTransferStarted;
    LightLock_Unlock(&ftpStatusLock);
}

static void FtpServer_SetProgress(u64 bytes, u64 total)
{
    LightLock_Lock(&ftpStatusLock);
    ftpStatus.bytes = bytes;
    ftpStatus.total = total;
    LightLock_Unlock(&ftpStatusLock);
}

static void FtpServer_BeginTransfer(FtpTransferState transfer, const char *path)
{
    LightLock_Lock(&ftpStatusLock);
    ftpStatus.transfer = transfer;
    ftpStatus.bytes = 0;
    ftpStatus.total = 0;
    snprintf(ftpStatus.path, sizeof(ftpStatus.path), "%s", path);
    ftpTransferStarted = svcGetSystemTick();
    LightLock_Unlock(&ftpStatusLock);
    FtpServer_LedSet(FTP_LED_TRANSFER);
}

static void FtpServer_EndTransfer(bool success)
{
    LightLock_Lock(&ftpStatusLock);
    ftpStatus.transfer = success ? FTP_TRANSFER_COMPLETE : FTP_TRANSFER_FAILED;
    ftpStatus.elapsedTicks = svcGetSystemTick() - ftpTransferStarted;
    LightLock_Unlock(&ftpStatusLock);
    FtpServer_LedSet(success ? FTP_LED_READY : FTP_LED_ERROR);
}

static u32 FtpServer_HostIp(void)
{
    u32 h = (u32)socGethostid();
    return (h == 0xFFFFFFFFu) ? INADDR_ANY : h; // socGethostid() == -1 on error
}

// Only one control session is served at a time. Answer any other client with 421
// instead of leaving it in the listen backlog until it times out.
static void FtpServer_RejectExtraClients(void)
{
    if(!ftpSessionActive || ftpListenSock < 0)
        return;

    u64 now = svcGetSystemTick();
    if(now - ftpLastRejectCheck < SYSCLOCK_ARM11 / 4)
        return;
    ftpLastRejectCheck = now;

    struct pollfd pfd = { .fd = ftpListenSock, .events = POLLIN };
    if(socPoll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN))
        return;

    int client = socAccept(ftpListenSock, NULL, NULL);
    if(client < 0)
        return;
    static const char msg[] = "421 Too many connections, only one session is supported\r\n";
    socSendNonblocking(client, msg, sizeof(msg) - 1);
    socClose(client);
}

// Called from every wait loop of the server thread, so it also services extra clients
static bool FtpServer_ShouldStop(void)
{
    FtpServer_RejectExtraClients();
    return __atomic_load_n(&ftpServerStopRequested, __ATOMIC_ACQUIRE) || preTerminationRequested;
}

static int FtpServer_SendAll(FtpTlsConnection *connection, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    size_t left = len;
    unsigned idlePolls = 0;
    while(left > 0 && !FtpServer_ShouldStop())
    {
        ssize_t n = connection->active ? FtpTls_Write(connection, p, left, FtpServer_ShouldStop) :
                                         socSendNonblocking(connection->socket, p, left);
        if(n == -EAGAIN || n == -EWOULDBLOCK)
        {
            struct pollfd pfd = { .fd = connection->socket, .events = POLLOUT };
            int pr = socPoll(&pfd, 1, FTP_READ_POLL_MS);
            if(pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) || ++idlePolls >= FTP_IDLE_POLLS)
                return -1;
            continue;
        }
        if(n <= 0)
            return -1;

        idlePolls = 0;
        p += n;
        left -= (size_t)n;
    }
    return left == 0 ? 0 : -1;
}

static int FtpServer_SendStr(FtpTlsConnection *connection, const char *s)
{
    return FtpServer_SendAll(connection, s, strlen(s));
}

static void FtpServer_Sendf(FtpSession *s, const char *fmt, ...)
{
    char buf[FTP_RESP_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if(FtpServer_SendAll(&s->ctrl, buf, strlen(buf)) != 0)
        s->closeRequested = true;
}

// Keep any bytes after the newline for the following command.
static int FtpServer_ReadLine(FtpSession *s, char *out, size_t outsz)
{
    size_t pos = 0;
    unsigned idlePolls = 0;
    while(!FtpServer_ShouldStop())
    {
        if(s->inputPos == s->inputEnd)
        {
            ssize_t n;
            if(s->ctrl.active)
                n = FtpTls_Read(&s->ctrl, s->input, sizeof(s->input), FtpServer_ShouldStop);
            else
            {
                struct pollfd pfd = { .fd = s->ctrl.socket, .events = POLLIN };
                int pr = socPoll(&pfd, 1, FTP_READ_POLL_MS);
                if(pr < 0 || (pfd.revents & (POLLERR | POLLNVAL)) ||
                   (!(pfd.revents & POLLIN) && (pfd.revents & POLLHUP)))
                    return -1;
                if(!(pfd.revents & POLLIN))
                {
                    if(++idlePolls >= FTP_IDLE_POLLS)
                        return -1;
                    continue;
                }
                n = socRecv(s->ctrl.socket, s->input, sizeof(s->input), 0);
            }
            if(n <= 0)
                return -1;
            idlePolls = 0;
            s->inputPos = 0;
            s->inputEnd = (size_t)n;
        }

        char c = (char)s->input[s->inputPos];
        s->input[s->inputPos++] = 0;
        if(c == '\n')
        {
            if(pos > 0 && out[pos - 1] == '\r')
                pos--;
            out[pos] = 0;
            return (int)pos;
        }
        if(c == 0 || pos + 1 >= outsz)
            return -1;
        out[pos++] = c;
    }
    return -1;
}

static char FtpServer_Toupper(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

// Converts a directory entry's UTF-16 name into a NUL-terminated UTF-8 string.
static void FtpServer_EntryName(char *out, size_t outsz, const u16 *in)
{
    ssize_t r = utf16_to_utf8((u8 *)out, in, outsz - 1);
    if(r < 0)
        r = 0;
    if(r > (ssize_t)(outsz - 1))
        r = (ssize_t)(outsz - 1); // truncated
    out[r] = 0;
}

// Resolve "." and ".." without going above the SD root.
static void FtpServer_Normalize(char *path)
{
    char out[256];
    int o = 0;
    const char *p = path;

    out[o++] = '/';
    out[o] = 0;
    while(*p)
    {
        while(*p == '/')
            p++; // skip runs of slashes and any leading ones
        if(!*p)
            break;

        const char *seg = p;
        while(*p && *p != '/')
            p++;
        size_t len = (size_t)(p - seg);

        if(len == 1 && seg[0] == '.')
            continue; // "." -> ignore
        if(len == 2 && seg[0] == '.' && seg[1] == '.')
        {
            if(o > 1)
            {
                while(o > 1 && out[o - 1] != '/')
                    o--;
                if(o > 1)
                    o--;
                out[o] = 0;
            }
            continue;
        }

        if((size_t)o + (o > 1 ? 1 : 0) + len >= sizeof(out))
            return;
        if(o > 1)
            out[o++] = '/';
        memcpy(out + o, seg, len);
        o += (int)len;
        out[o] = 0;
    }
    out[o] = 0;
    strcpy(path, out);
}

static bool FtpServer_Resolve(FtpSession *s, const char *arg, char *out, size_t outsz)
{
    int len;
    if(arg != NULL && arg[0] == '/')
        len = snprintf(out, outsz, "%s", arg);
    else
        len = snprintf(out, outsz, "%s/%s", s->cwd, arg != NULL ? arg : "");

    if(len < 0 || (size_t)len >= outsz || len >= 256)
        return false;
    FtpServer_Normalize(out);
    return true;
}

static void FtpServer_TuneDataSocket(int sock)
{
    int size = FTP_SOCKET_BUF;
    socSetsockopt(sock, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    socSetsockopt(sock, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
}

static void FtpServer_CmdPasv(FtpSession *s)
{
    if(s->pasvSock >= 0)
    {
        socClose(s->pasvSock);
        s->pasvSock = -1;
    }

    u32 host = FtpServer_HostIp();
    int sock = -1;
    u16 port = 0;

    for(u16 p = FTP_DATA_PORT_MIN; p <= FTP_DATA_PORT_MAX; p++)
    {
        if(p == ftpSettings.port)
            continue;
        int fd = socSocket(AF_INET, SOCK_STREAM, 0);
        if(fd < 0)
            continue;

        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_port = htons(p);
        a.sin_addr.s_addr = host;

        FtpServer_TuneDataSocket(fd);
        if(socBind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 && socListen(fd, 1) == 0)
        {
            sock = fd;
            port = p;
            break;
        }
        socClose(fd);
    }

    if(sock < 0)
    {
        FtpServer_Sendf(s, "425 Can't open passive connection\r\n");
        return;
    }

    s->pasvSock = sock;
    u8 *b = (u8 *)&host;
    FtpServer_Sendf(s, "227 Entering Passive Mode (%d,%d,%d,%d,%d,%d)\r\n",
              b[0], b[1], b[2], b[3], port >> 8, port & 0xFF);
}

// Close the passive listening socket after each transfer connection.
static bool FtpServer_DataAccept(FtpSession *s, FtpTlsConnection *connection)
{
    if(s->pasvSock < 0)
        return false;

    if(s->closeRequested)
    {
        socClose(s->pasvSock);
        s->pasvSock = -1;
        return false;
    }

    int data = -1;
    for(int i = 0; i < FTP_DATA_ACCEPT_TRIES; i++)
    {
        struct pollfd pfd;
        pfd.fd = s->pasvSock;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = socPoll(&pfd, 1, FTP_POLL_MS);
        if(pr > 0 && (pfd.revents & POLLIN))
        {
            struct sockaddr_in peer = {0};
            socklen_t peerlen = sizeof(peer);
            data = socAccept(s->pasvSock, (struct sockaddr *)&peer, &peerlen);
            if(data < 0)
                break;
            if(peer.sin_family == AF_INET && peer.sin_addr.s_addr == s->clientAddress)
            {
                FtpServer_TuneDataSocket(data);
                break;
            }
            socClose(data);
            data = -1;
        }
        if(pr < 0 || FtpServer_ShouldStop())
            break;
    }

    socClose(s->pasvSock);
    s->pasvSock = -1;
    if(data < 0)
        return false;

    connection->socket = data;
    if(ftpSettings.useTls && (!s->protectedData || !FtpTls_Open(connection, true, FtpServer_ShouldStop)))
    {
        socClose(data);
        return false;
    }
    return true;
}

static bool FtpServer_DataClose(FtpTlsConnection *connection, bool success)
{
    bool closed = FtpTls_Close(connection, success, FtpServer_ShouldStop);
    socClose(connection->socket);
    return success && closed;
}

static bool FtpServer_IsDir(const char *path)
{
    FS_Archive sdmc;
    if(R_FAILED(FSUSER_OpenArchive(&sdmc, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""))))
        return false;

    Handle dir;
    bool isdir = R_SUCCEEDED(FSUSER_OpenDirectory(&dir, sdmc, fsMakePath(PATH_ASCII, path)));
    if(isdir)
        FSDIR_Close(dir);
    FSUSER_CloseArchive(sdmc);
    return isdir;
}

static const char *const FtpServer_MonthNames[12] = {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};

// archive_getmtime() uses libctru's filesystem TLS buffers, which are not
// initialized in Rosalina threads.
static bool FtpServer_GetMtime(FS_Archive archive, const char *path, u64 *out)
{
    u16 wpath[264];
    ssize_t n = utf8_to_utf16(wpath, (const u8 *)path, strlen(path));
    if(n < 0 || (size_t)n + 1 >= sizeof(wpath) / sizeof(wpath[0]))
        return false;
    wpath[n] = 0;

    u64 raw = 0;
    if(R_FAILED(FSUSER_ControlArchive(archive, ARCHIVE_ACTION_GET_TIMESTAMP,
                                       wpath, (u32)((n + 1) * 2), &raw, sizeof(raw))))
        return false;

    *out = raw / 1000u + 946684800ULL; // Convert milliseconds since 2000 to Unix seconds
    return true;
}

// FTP LIST uses hours and minutes for recent files and the year otherwise.
static void FtpServer_FormatMtime(char *out, size_t outsz, u64 mtime, bool valid, s64 now)
{
    s64 t = (s64)mtime;
    if(!valid || t < 0 || t > 4294967295LL)
    {
        snprintf(out, outsz, "Jan 01  1980");
        return;
    }

    CalendarTime date;
    calendarTimeFromMsSince1900(&date, (mtime + 2208988800ULL) * 1000);
    if(now > t && now - t < (60LL * 60 * 24 * 365 / 2))
        snprintf(out, outsz, "%s %02d %02d:%02d", FtpServer_MonthNames[date.month - 1], date.day, date.hour, date.minute);
    else
        snprintf(out, outsz, "%s %02d  %04ld", FtpServer_MonthNames[date.month - 1], date.day, date.year);
}

static void FtpServer_CmdList(FtpSession *s, const char *arg, bool nlst)
{
    // Many clients (e.g. wget) send ls-style options such as "LIST -a" or "LIST -al": skip them
    while(arg != NULL && arg[0] == '-')
    {
        arg = strchr(arg, ' ');
        while(arg != NULL && *arg == ' ')
            arg++;
        if(arg != NULL && *arg == '\0')
            arg = NULL;
    }

    char path[256];
    if(!FtpServer_Resolve(s, arg, path, sizeof(path)))
    {
        FtpServer_Sendf(s, "550 Path too long\r\n");
        return;
    }

    FS_Archive sdmc;
    if(R_FAILED(FSUSER_OpenArchive(&sdmc, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""))))
    {
        FtpServer_Sendf(s, "550 Could not open SD card\r\n");
        return;
    }

    Handle dir;
    if(R_FAILED(FSUSER_OpenDirectory(&dir, sdmc, fsMakePath(PATH_ASCII, path))))
    {
        FSUSER_CloseArchive(sdmc);
        FtpServer_Sendf(s, "550 Could not open directory\r\n");
        return;
    }

    FtpServer_Sendf(s, "150 Here comes the directory listing\r\n");

    FtpTlsConnection data = {0};
    if(!FtpServer_DataAccept(s, &data))
    {
        FSDIR_Close(dir);
        FSUSER_CloseArchive(sdmc);
        FtpServer_Sendf(s, "426 Can't open data connection\r\n");
        return;
    }

    // Keep directory entries off the thread stack
    static FS_DirectoryEntry entries[16];
    const s64 now = ftpSettings.getMtime ? (s64)time(NULL) : 0; // for the LIST 6-month rule
    bool ok = true;
    for(;;)
    {
        if(FtpServer_ShouldStop())
        {
            ok = false;
            break;
        }
        u32 n = 0;
        if(R_FAILED(FSDIR_Read(dir, &n, 16, entries)))
        {
            ok = false;
            break;
        }
        if(n == 0)
            break;
        for(u32 i = 0; i < n; i++)
        {
            if(!entries[i].valid)
                continue;
            if(entries[i].name[0] == u'.' && entries[i].name[1] == 0)
                continue;
            if(entries[i].name[0] == u'.' && entries[i].name[1] == u'.' && entries[i].name[2] == 0)
                continue;

            char name[280];
            FtpServer_EntryName(name, sizeof(name), entries[i].name);

            if(nlst)
            {
                if(name[0])
                {
                    char line[300];
                    snprintf(line, sizeof(line), "%s\r\n", name);
                    if(FtpServer_SendStr(&data, line) != 0)
                    {
                        ok = false;
                        break;
                    }
                }
            }
            else
            {
                char date[16];
                char fullpath[544];
                snprintf(fullpath, sizeof(fullpath), "%s%s%s", path, strcmp(path, "/") ? "/" : "", name);
                u64 mtime = 0;
                bool haveMtime = ftpSettings.getMtime && FtpServer_GetMtime(sdmc, fullpath, &mtime);
                FtpServer_FormatMtime(date, sizeof(date), mtime, haveMtime, now);
                char line[352];
                snprintf(line, sizeof(line), "%s 1 ftp ftp %12llu %s %s\r\n",
                         (entries[i].attributes & 1) ? "drwxrwxrwx" : "-rw-rw-rw-", entries[i].fileSize, date, name);
                if(FtpServer_SendStr(&data, line) != 0)
                {
                    ok = false;
                    break;
                }
            }
        }
        if(!ok)
            break;
    }

    FSDIR_Close(dir);
    FSUSER_CloseArchive(sdmc);
    ok = FtpServer_DataClose(&data, ok);
    FtpServer_Sendf(s, ok ? "226 Directory send OK\r\n" : "426 Transfer aborted\r\n");
}

static bool FtpServer_CmdRetr(FtpSession *s, const char *arg)
{
    char path[256];
    if(!FtpServer_Resolve(s, arg, path, sizeof(path)))
    {
        FtpServer_Sendf(s, "550 Path too long\r\n");
        return false;
    }

    IFile f;
    if(R_FAILED(IFile_Open(&f, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), fsMakePath(PATH_ASCII, path), FS_OPEN_READ)))
    {
        FtpServer_Sendf(s, "550 Could not open file\r\n");
        return false;
    }

    u64 size = 0;
    if(R_FAILED(IFile_GetSize(&f, &size)))
    {
        IFile_Close(&f);
        FtpServer_Sendf(s, "550 Could not read file size\r\n");
        return false;
    }

    FtpServer_Sendf(s, "150 Opening BINARY mode data connection\r\n");

    FtpTlsConnection data = {0};
    if(!FtpServer_DataAccept(s, &data))
    {
        IFile_Close(&f);
        FtpServer_Sendf(s, "426 Can't open data connection\r\n");
        return false;
    }

    u8 *buf = ftpTransferBuffer;
    FtpServer_SetProgress(0, size);
    u64 pos = 0;
    bool ok = true;
    while(pos < size)
    {
        if(FtpServer_ShouldStop())
        {
            ok = false;
            break;
        }
        u64 got = 0;
        u32 chunk = (u32)((size - pos > FTP_XFER_BUF) ? FTP_XFER_BUF : (size - pos));
        if(R_FAILED(IFile_Read(&f, &got, buf, chunk)) || got == 0)
        {
            ok = false;
            break;
        }
        if(FtpServer_SendAll(&data, buf, (size_t)got) != 0)
        {
            ok = false;
            break;
        }
        pos += got;
        FtpServer_SetProgress(pos, size);
    }

    IFile_Close(&f);
    ok = FtpServer_DataClose(&data, ok);
    FtpServer_Sendf(s, ok ? "226 Transfer complete\r\n" : "426 Transfer aborted\r\n");
    return ok;
}

static bool FtpServer_ReceiveFile(FtpTlsConnection *data, Handle file)
{
    // Batch short TCP reads into larger SD writes. Poll only when recv would block.
    size_t buffered = 0;
    unsigned idlePolls = 0;
    u64 stored = 0;
    u64 lastProgress = 0;
    bool ok = true;
    while(!FtpServer_ShouldStop())
    {
        size_t room = sizeof(ftpTransferBuffer) - buffered;
        size_t limit = room < FTP_XFER_BUF ? room : FTP_XFER_BUF;
        ssize_t n = data->active ?
                    FtpTls_Read(data, ftpTransferBuffer + buffered, limit, FtpServer_ShouldStop) :
                    socRecvNonblocking(data->socket, ftpTransferBuffer + buffered, limit);
        if(n == -EAGAIN || n == -EWOULDBLOCK)
        {
            struct pollfd pfd = { .fd = data->socket, .events = POLLIN };
            int pr = socPoll(&pfd, 1, FTP_READ_POLL_MS);
            if(pr < 0 || (pfd.revents & (POLLERR | POLLNVAL)) || ++idlePolls >= FTP_IDLE_POLLS)
            {
                ok = false;
                break;
            }
            continue;
        }
        if(n < 0)
        {
            ok = false;
            break;
        }

        idlePolls = 0;
        buffered += (size_t)n;
        if(buffered == sizeof(ftpTransferBuffer) || (n == 0 && buffered != 0))
        {
            u32 written = 0;
            if(R_FAILED(FSFILE_Write(file, &written, stored, ftpTransferBuffer, (u32)buffered, 0)) ||
               written != buffered)
            {
                ok = false;
                break;
            }
            stored += written;
            buffered = 0;
        }
        u64 received = stored + buffered;
        if(n == 0 || received - lastProgress >= 16 * 1024)
        {
            FtpServer_SetProgress(received, 0);
            lastProgress = received;
        }
        if(n == 0)
            break;
    }
    ok = ok && !FtpServer_ShouldStop();
    FtpServer_SetProgress(ok ? stored : stored + buffered, 0);

    return ok;
}

static bool FtpServer_CmdStor(FtpSession *s, const char *arg)
{
    char path[256];
    if(!FtpServer_Resolve(s, arg, path, sizeof(path)))
    {
        FtpServer_Sendf(s, "550 Path too long\r\n");
        return false;
    }

    FtpServer_Sendf(s, "150 Ok to send data\r\n");
    FtpTlsConnection data = {0};
    if(!FtpServer_DataAccept(s, &data))
    {
        FtpServer_Sendf(s, "426 Can't open data connection\r\n");
        return false;
    }

    IFile f;
    if(R_FAILED(IFile_Open(&f, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), fsMakePath(PATH_ASCII, path),
                            FS_OPEN_WRITE | FS_OPEN_CREATE)))
    {
        FtpServer_DataClose(&data, false);
        FtpServer_Sendf(s, "550 Could not create file\r\n");
        return false;
    }

    if(R_FAILED(IFile_SetSize(&f, 0)))
    {
        IFile_Close(&f);
        FtpServer_DataClose(&data, false);
        FtpServer_Sendf(s, "451 Could not truncate file\r\n");
        return false;
    }

    bool ok = FtpServer_ReceiveFile(&data, f.handle);
    if(R_FAILED(IFile_Flush(&f)))
        ok = false;
    if(R_FAILED(IFile_Close(&f)))
        ok = false;
    ok = FtpServer_DataClose(&data, ok);
    FtpServer_Sendf(s, ok ? "226 Transfer complete\r\n" : "426 Transfer aborted\r\n");
    return ok;
}

static void FtpServer_CmdSize(FtpSession *s, const char *arg)
{
    char path[256];
    if(!FtpServer_Resolve(s, arg, path, sizeof(path)))
    {
        FtpServer_Sendf(s, "550 Path too long\r\n");
        return;
    }

    IFile f;
    if(R_FAILED(IFile_Open(&f, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), fsMakePath(PATH_ASCII, path), FS_OPEN_READ)))
    {
        FtpServer_Sendf(s, "550 Could not open file\r\n");
        return;
    }
    u64 size = 0;
    Result res = IFile_GetSize(&f, &size);
    IFile_Close(&f);
    if(R_FAILED(res))
    {
        FtpServer_Sendf(s, "550 Could not read file size\r\n");
        return;
    }

    FtpServer_Sendf(s, "213 %llu\r\n", size);
}

static void FtpServer_HandleCommand(FtpSession *s, char *line)
{
    char verb[8];
    int i = 0;
    char *p = line;
    while(*p && *p != ' ' && i < (int)sizeof(verb) - 1)
    {
        verb[i++] = FtpServer_Toupper(*p);
        p++;
    }
    verb[i] = 0;

    char *arg = NULL;
    if(*p == ' ')
    {
        arg = p + 1;
        while(*arg == ' ')
            arg++;
        if(!*arg)
            arg = NULL;
    }

    if(!strcmp(verb, "FEAT"))
    {
        FtpServer_Sendf(s, ftpSettings.useTls ?
                        "211-Features\r\n AUTH TLS\r\n PBSZ\r\n PROT\r\n SIZE\r\n211 End\r\n" :
                        "211-Features\r\n SIZE\r\n211 End\r\n");
        return;
    }
    if(!strcmp(verb, "AUTH"))
    {
        if(!ftpSettings.useTls || arg == NULL || strcasecmp(arg, "TLS") != 0)
            FtpServer_Sendf(s, "504 TLS unavailable\r\n");
        else if(s->ctrl.active)
            FtpServer_Sendf(s, "503 TLS already active\r\n");
        else
        {
            FtpServer_Sendf(s, "234 AUTH TLS successful\r\n");
            if(s->closeRequested || s->inputPos != s->inputEnd ||
               !FtpTls_Open(&s->ctrl, false, FtpServer_ShouldStop))
                s->closeRequested = true;
        }
        return;
    }
    if(!strcmp(verb, "PBSZ"))
    {
        if(!s->ctrl.active)
            FtpServer_Sendf(s, "503 AUTH TLS required\r\n");
        else if(arg == NULL || strcmp(arg, "0") != 0)
            FtpServer_Sendf(s, "501 PBSZ must be zero\r\n");
        else
        {
            s->pbszSet = true;
            FtpServer_Sendf(s, "200 PBSZ=0\r\n");
        }
        return;
    }
    if(!strcmp(verb, "PROT"))
    {
        if(!s->ctrl.active || !s->pbszSet)
            FtpServer_Sendf(s, "503 AUTH TLS and PBSZ required\r\n");
        else if(arg == NULL || strcasecmp(arg, "P") != 0)
            FtpServer_Sendf(s, "536 Private data connections required\r\n");
        else
        {
            s->protectedData = true;
            FtpServer_Sendf(s, "200 Protection level P\r\n");
        }
        return;
    }
    if(!strcmp(verb, "CCC"))
    {
        FtpServer_Sendf(s, "534 Clear command channel not permitted\r\n");
        return;
    }

    // Commands that don't require login.
    if(!strcmp(verb, "USER"))
    {
        if(ftpSettings.useTls && !s->ctrl.active)
        {
            FtpServer_Sendf(s, "534 AUTH TLS required before login\r\n");
            return;
        }
        s->loggedIn = false;
        s->userAccepted = ftpSettings.user[0] == 0 || (arg && !strcmp(arg, ftpSettings.user));
        FtpServer_Sendf(s, "331 Password required\r\n");
        return;
    }
    if(!strcmp(verb, "PASS"))
    {
        if(ftpSettings.useTls && !s->ctrl.active)
        {
            FtpServer_Sendf(s, "534 AUTH TLS required before login\r\n");
            return;
        }
        bool passwordOk = FtpCrypto_CheckPassword(&ftpSettings.password, arg);
        s->loggedIn = s->userAccepted && passwordOk;
        FtpServer_Sendf(s, s->loggedIn ? "230 Login successful\r\n" : "530 Login incorrect\r\n");
        if(s->loggedIn)
            s->loginFailures = 0;
        else
        {
            if(++s->loginFailures >= 3)
                s->closeRequested = true;
            svcSleepThread(500 * 1000 * 1000LL);
        }
        return;
    }
    if(!strcmp(verb, "QUIT"))
    {
        FtpServer_Sendf(s, "221 Goodbye\r\n");
        return;
    }
    if(!strcmp(verb, "SYST"))
    {
        FtpServer_Sendf(s, "215 UNIX Type: L8\r\n");
        return;
    }
    if(!strcmp(verb, "NOOP"))
    {
        FtpServer_Sendf(s, "200 NOOP ok\r\n");
        return;
    }

    if(!s->loggedIn)
    {
        FtpServer_Sendf(s, "530 Please login with USER and PASS\r\n");
        return;
    }

    if(!strcmp(verb, "TYPE"))
    {
        FtpServer_Sendf(s, "200 Type set to %s\r\n", (arg && arg[0] == 'A') ? "ASCII" : "Binary");
        return;
    }
    if(!strcmp(verb, "PWD"))
    {
        FtpServer_Sendf(s, "257 \"%s\" is the current directory\r\n", s->cwd);
        return;
    }
    if(!strcmp(verb, "CWD"))
    {
        char path[256];
        if(!FtpServer_Resolve(s, arg, path, sizeof(path)))
        {
            FtpServer_Sendf(s, "550 Path too long\r\n");
            return;
        }
        if(FtpServer_IsDir(path))
        {
            strcpy(s->cwd, path);
            FtpServer_Sendf(s, "250 Directory successfully changed\r\n");
        }
        else
            FtpServer_Sendf(s, "550 That is not a directory\r\n");
        return;
    }
    if(!strcmp(verb, "CDUP"))
    {
        char path[256];
        if(!FtpServer_Resolve(s, "..", path, sizeof(path)))
        {
            FtpServer_Sendf(s, "550 Path too long\r\n");
            return;
        }
        if(FtpServer_IsDir(path))
        {
            strcpy(s->cwd, path);
            FtpServer_Sendf(s, "250 Directory successfully changed\r\n");
        }
        else
            FtpServer_Sendf(s, "550 Could not change directory\r\n");
        return;
    }
    if(ftpSettings.useTls && !s->protectedData &&
       (!strcmp(verb, "LIST") || !strcmp(verb, "NLST") || !strcmp(verb, "RETR") || !strcmp(verb, "STOR") ||
        !strcmp(verb, "PASV")))
    {
        FtpServer_Sendf(s, "534 PROT P required for data connections\r\n");
        return;
    }
    if(!strcmp(verb, "LIST") || !strcmp(verb, "NLST"))
    {
        FtpServer_CmdList(s, arg, !strcmp(verb, "NLST"));
        return;
    }
    if(!strcmp(verb, "RETR"))
    {
        if(!arg)
        {
            FtpServer_Sendf(s, "501 Syntax error\r\n");
            return;
        }
        FtpServer_BeginTransfer(FTP_TRANSFER_DOWNLOAD, arg);
        FtpServer_EndTransfer(FtpServer_CmdRetr(s, arg));
        return;
    }
    if(!strcmp(verb, "STOR"))
    {
        if(!arg)
        {
            FtpServer_Sendf(s, "501 Syntax error\r\n");
            return;
        }
        FtpServer_BeginTransfer(FTP_TRANSFER_UPLOAD, arg);
        FtpServer_EndTransfer(FtpServer_CmdStor(s, arg));
        return;
    }
    if(!strcmp(verb, "SIZE"))
    {
        if(!arg)
        {
            FtpServer_Sendf(s, "501 Syntax error\r\n");
            return;
        }
        FtpServer_CmdSize(s, arg);
        return;
    }
    if(!strcmp(verb, "PASV"))
    {
        FtpServer_CmdPasv(s);
        return;
    }
    if(!strcmp(verb, "PORT"))
    {
        // socConnect is synchronous. An unreachable peer could stall soc:U
        // until its connection attempt times out.
        FtpServer_Sendf(s, "500 Active mode (PORT) not supported, use PASV\r\n");
        return;
    }
    if(!strcmp(verb, "DELE"))
    {
        char path[256];
        if(!arg || !FtpServer_Resolve(s, arg, path, sizeof(path)))
        {
            FtpServer_Sendf(s, "501 Invalid path\r\n");
            return;
        }
        FS_Archive sdmc;
        bool ok = R_SUCCEEDED(FSUSER_OpenArchive(&sdmc, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")));
        if(ok)
        {
            ok = R_SUCCEEDED(FSUSER_DeleteFile(sdmc, fsMakePath(PATH_ASCII, path)));
            FSUSER_CloseArchive(sdmc);
        }
        FtpServer_Sendf(s, ok ? "250 File deleted\r\n" : "550 Could not delete file\r\n");
        return;
    }
    if(!strcmp(verb, "MKD"))
    {
        char path[256];
        if(!arg || !FtpServer_Resolve(s, arg, path, sizeof(path)))
        {
            FtpServer_Sendf(s, "501 Invalid path\r\n");
            return;
        }
        FS_Archive sdmc;
        bool ok = R_SUCCEEDED(FSUSER_OpenArchive(&sdmc, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")));
        if(ok)
        {
            ok = R_SUCCEEDED(FSUSER_CreateDirectory(sdmc, fsMakePath(PATH_ASCII, path), 0));
            FSUSER_CloseArchive(sdmc);
        }
        FtpServer_Sendf(s, ok ? "257 \"%s\" directory created\r\n" : "550 Could not create directory\r\n", ok ? path : "");
        return;
    }
    if(!strcmp(verb, "RMD"))
    {
        char path[256];
        if(!arg || !FtpServer_Resolve(s, arg, path, sizeof(path)))
        {
            FtpServer_Sendf(s, "501 Invalid path\r\n");
            return;
        }
        FS_Archive sdmc;
        bool ok = R_SUCCEEDED(FSUSER_OpenArchive(&sdmc, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")));
        if(ok)
        {
            ok = R_SUCCEEDED(FSUSER_DeleteDirectory(sdmc, fsMakePath(PATH_ASCII, path)));
            FSUSER_CloseArchive(sdmc);
        }
        FtpServer_Sendf(s, ok ? "250 Directory deleted\r\n" : "550 Could not delete directory\r\n");
        return;
    }

    FtpServer_Sendf(s, "500 Unknown command '%s'\r\n", verb);
}

static void FtpServer_ControlSession(int ctrl, u32 clientAddress)
{
    FtpSession s = {0};
    s.clientAddress = clientAddress;
    s.ctrl.socket = ctrl;
    strcpy(s.cwd, "/");
    s.loggedIn = false;
    s.pasvSock = -1;

    FtpServer_SendStr(&s.ctrl, "220 Luma3DS FTP server ready\r\n");

    char line[FTP_LINE_MAX];
    while(!FtpServer_ShouldStop() && !s.closeRequested)
    {
        int n = FtpServer_ReadLine(&s, line, sizeof(line));
        if(n < 0)
            break;
        if(n == 0)
            continue;
        bool quit = !strcasecmp(line, "QUIT");
        FtpServer_HandleCommand(&s, line);
        FtpCrypto_Wipe(line, sizeof(line));
        if(quit)
            break;
    }

    if(s.pasvSock >= 0)
        socClose(s.pasvSock);
    FtpTls_Close(&s.ctrl, !s.closeRequested, FtpServer_ShouldStop);
    FtpCrypto_Wipe(s.input, sizeof(s.input));
    FtpCrypto_Wipe(line, sizeof(line));
}

static void ftpServerThreadMain(void)
{
    ftpServerStartResult = 0;

    Result res = miniSocInit();
    if(R_FAILED(res))
    {
        ftpServerStartResult = (int)res;
        svcSignalEvent(ftpServerThreadStartedEvent);
        return;
    }

    int listenSock = socSocket(AF_INET, SOCK_STREAM, 0);
    if(listenSock < 0)
    {
        ftpServerStartResult = -1;
        miniSocExit();
        svcSignalEvent(ftpServerThreadStartedEvent);
        return;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(ftpSettings.port);
    addr.sin_addr.s_addr = FtpServer_HostIp();
    if(addr.sin_addr.s_addr == INADDR_ANY)
    {
        socClose(listenSock);
        miniSocExit();
        ftpServerStartResult = -3;
        svcSignalEvent(ftpServerThreadStartedEvent);
        return;
    }

    int reuse = 1;
    socSetsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if(socBind(listenSock, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        socListen(listenSock, 1) != 0)
    {
        socClose(listenSock);
        ftpServerStartResult = -2;
        miniSocExit();
        svcSignalEvent(ftpServerThreadStartedEvent);
        return;
    }

    u8 fingerprint[FTP_CERT_FINGERPRINT_SIZE] = {0};
    if(ftpSettings.useTls)
    {
        res = FtpTls_Start(fingerprint);
        if(R_FAILED(res))
        {
            socClose(listenSock);
            miniSocExit();
            ftpServerStartResult = res;
            svcSignalEvent(ftpServerThreadStartedEvent);
            return;
        }
    }

    ftpListenSock = listenSock;
    LightLock_Lock(&ftpStatusLock);
    ftpStatus = (FtpServerStatus){ .running = true, .useTls = ftpSettings.useTls, .address = addr.sin_addr.s_addr };
    memcpy(ftpStatus.fingerprint, fingerprint, sizeof(fingerprint));
    LightLock_Unlock(&ftpStatusLock);
    FtpServer_LedSet(FTP_LED_READY);
    svcSignalEvent(ftpServerThreadStartedEvent);

    while(!FtpServer_ShouldStop())
    {
        struct pollfd pfd;
        pfd.fd = listenSock;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = socPoll(&pfd, 1, FTP_POLL_MS);
        if(pr < 0)
            break;
        if(pr == 0)
            continue;

        if(pfd.revents & POLLIN)
        {
            struct sockaddr_in peer = {0};
            socklen_t peerlen = sizeof(peer);
            int client = socAccept(listenSock, (struct sockaddr *)&peer, &peerlen);
            if(client < 0)
                continue;
            if(peer.sin_family == AF_INET && peer.sin_addr.s_addr != INADDR_ANY)
            {
                LightLock_Lock(&ftpStatusLock);
                ftpStatus.clientAddress = peer.sin_addr.s_addr;
                LightLock_Unlock(&ftpStatusLock);
                ftpSessionActive = true;
                FtpServer_ControlSession(client, peer.sin_addr.s_addr);
                ftpSessionActive = false;
                LightLock_Lock(&ftpStatusLock);
                ftpStatus.clientAddress = 0;
                LightLock_Unlock(&ftpStatusLock);
            }
            socClose(client);
        }
    }

    ftpListenSock = -1;
    socClose(listenSock);
    FtpTls_Stop();
    FtpServer_LedSet(FTP_LED_OFF);
    miniSocExit();
    LightLock_Lock(&ftpStatusLock);
    ftpStatus.running = false;
    ftpStatus.address = 0;
    LightLock_Unlock(&ftpStatusLock);
}

Result FtpServer_Disable(s64 timeout)
{
    __atomic_store_n(&ftpServerStopRequested, true, __ATOMIC_RELEASE);
    if(ftpServerThread.handle == 0)
        return 0;

    // A timeout is not necessarily a failure result. Keep the handle until the thread exits.
    Result res = svcWaitSynchronization(ftpServerThread.handle, timeout);
    if(res != 0)
        return res;

    svcCloseHandle(ftpServerThread.handle);
    ftpServerThread.handle = 0;
    if(ftpServerThreadStartedEvent != 0)
    {
        svcCloseHandle(ftpServerThreadStartedEvent);
        ftpServerThreadStartedEvent = 0;
    }
    return 0;
}

Result FtpServer_Enable(const FtpServerSettings *settings, s64 timeout)
{
    Result res = FtpServer_Disable(0);
    if(res != 0)
        return res;

    res = svcCreateEvent(&ftpServerThreadStartedEvent, RESET_STICKY);
    if(R_FAILED(res))
        return res;

    ftpSettings = *settings;
    ftpServerStartResult = 0;
    __atomic_store_n(&ftpServerStopRequested, false, __ATOMIC_RELEASE);
    res = MyThread_Create(&ftpServerThread, ftpServerThreadMain, ftpServerThreadStack,
                          sizeof(ftpServerThreadStack), 0x20, CORE_SYSTEM);
    if(R_FAILED(res))
    {
        svcCloseHandle(ftpServerThreadStartedEvent);
        ftpServerThreadStartedEvent = 0;
        return res;
    }

    res = svcWaitSynchronization(ftpServerThreadStartedEvent, timeout);
    if(res == 0)
        res = ftpServerStartResult;
    if(res != 0)
        FtpServer_Disable(0);
    return res;
}
