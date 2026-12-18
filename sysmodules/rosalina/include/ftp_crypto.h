/*
*   This file is part of Luma3DS.
*
*   SPDX-License-Identifier: GPL-3.0-or-later
*/
#pragma once

#include <3ds/types.h>
#include <sys/types.h>
#include "ftp_server.h"

typedef struct FtpTlsConnection
{
    int socket;
    bool active;
    bool data;
    bool failed;
    void *ssl;
} FtpTlsConnection;

void FtpCrypto_Init(void);
bool FtpCrypto_SetPassword(FtpPassword *out, const char *password);
bool FtpCrypto_CheckPassword(const FtpPassword *password, const char *input);
void FtpCrypto_Wipe(void *data, size_t size);

Result FtpTls_Start(u8 fingerprint[FTP_CERT_FINGERPRINT_SIZE]);
void FtpTls_Stop(void);
bool FtpTls_Open(FtpTlsConnection *connection, bool data, bool (*shouldStop)(void));
bool FtpTls_Close(FtpTlsConnection *connection, bool graceful, bool (*shouldStop)(void));
ssize_t FtpTls_Read(FtpTlsConnection *connection, void *buffer, size_t size, bool (*shouldStop)(void));
ssize_t FtpTls_Write(FtpTlsConnection *connection, const void *buffer, size_t size, bool (*shouldStop)(void));
