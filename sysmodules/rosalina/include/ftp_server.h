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

#pragma once

#include <3ds/types.h>

#define FTP_DEFAULT_PORT 5000
#define FTP_CREDENTIAL_SIZE 25
#define FTP_PASSWORD_SALT_SIZE 16
#define FTP_PASSWORD_HASH_SIZE 32
#define FTP_CERT_FINGERPRINT_SIZE 32

typedef struct FtpPassword
{
    bool set;
    u8 salt[FTP_PASSWORD_SALT_SIZE];
    u8 hash[FTP_PASSWORD_HASH_SIZE];
} FtpPassword;

typedef struct FtpServerSettings
{
    u16 port;
    bool getMtime;
    bool useTls;
    char user[FTP_CREDENTIAL_SIZE];
    FtpPassword password;
} FtpServerSettings;

typedef enum FtpTransferState
{
    FTP_TRANSFER_NONE,
    FTP_TRANSFER_UPLOAD,
    FTP_TRANSFER_DOWNLOAD,
    FTP_TRANSFER_COMPLETE,
    FTP_TRANSFER_FAILED,
} FtpTransferState;

typedef struct FtpServerStatus
{
    bool running;
    bool useTls;
    u8 fingerprint[FTP_CERT_FINGERPRINT_SIZE];
    u32 address;
    u32 clientAddress;
    FtpTransferState transfer;
    u64 bytes;
    u64 total;
    u64 elapsedTicks;
    char path[256];
} FtpServerStatus;

void FtpServer_Init(void);
void FtpServer_GetStatus(FtpServerStatus *out);
Result FtpServer_Enable(const FtpServerSettings *settings, s64 timeout);
Result FtpServer_Disable(s64 timeout);
