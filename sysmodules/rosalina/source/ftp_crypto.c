/*
*   This file is part of Luma3DS.
*
*   SPDX-License-Identifier: GPL-3.0-or-later
*/

#include <3ds.h>
#include <string.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/constant_time.h>
#include <mbedtls/ecp.h>
#include <mbedtls/memory_buffer_alloc.h>
#include <mbedtls/pk.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/platform.h>
#include <mbedtls/ssl.h>
#include <mbedtls/sha256.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/net_sockets.h>
#include "ftp_crypto.h"
#include "csvc.h"
#include "minisoc.h"

#define FTP_CRYPTO_ARENA_ADDR 0x0E000000
#define FTP_CRYPTO_ARENA_SIZE (256 * 1024)
#define FTP_PASSWORD_ITERATIONS 120000
#define FTP_TLS_WAIT_MS 200
#define FTP_TLS_IO_TIMEOUT_MS 60000
#define FTP_TLS_HANDSHAKE_TIMEOUT_MS 15000

// Rosalina has no general-purpose libc heap. Use a system-memory arena
// shared by the menu and the FTP thread.
static LightLock cryptoLock;
static u8 *cryptoArena;
static bool tlsStarted;
static mbedtls_ctr_drbg_context tlsRng;
static mbedtls_pk_context tlsKey;
static mbedtls_x509_crt tlsCertificate;
static mbedtls_ssl_config tlsConfig;

// Only the current control connection's TLS session may be resumed on a
// data socket. Session tickets and TLS renegotiation are disabled.
static u8 sessionId[32];
static size_t sessionIdSize;
static u8 sessionBytes[512];
static size_t sessionSize;
static bool dataHandshake;
static bool dataResumed;

void FtpCrypto_Init(void)
{
    LightLock_Init(&cryptoLock);
}

void FtpCrypto_Wipe(void *data, size_t size)
{
    mbedtls_platform_zeroize(data, size);
}

static bool FtpCrypto_Allocate(void)
{
    if(cryptoArena != NULL)
        return true;

    u32 addr;
    Result res = svcControlMemoryEx(&addr, FTP_CRYPTO_ARENA_ADDR, 0, FTP_CRYPTO_ARENA_SIZE,
                                    MEMOP_ALLOC | MEMOP_REGION_SYSTEM, MEMPERM_READWRITE, true);
    if(R_FAILED(res))
        return false;

    cryptoArena = (u8 *)addr;
    mbedtls_memory_buffer_alloc_init(cryptoArena, FTP_CRYPTO_ARENA_SIZE);
    return true;
}

static void FtpCrypto_Free(void)
{
    if(cryptoArena == NULL)
        return;

    mbedtls_memory_buffer_alloc_free();
    FtpCrypto_Wipe(cryptoArena, FTP_CRYPTO_ARENA_SIZE);
    u32 tmp;
    svcControlMemory(&tmp, (u32)cryptoArena, 0, FTP_CRYPTO_ARENA_SIZE, MEMOP_FREE, 0);
    cryptoArena = NULL;
}

static int FtpCrypto_Random(void *ctx, unsigned char *out, size_t size)
{
    (void)ctx;
    Result res = psInit();
    if(R_FAILED(res))
        return MBEDTLS_ERR_CTR_DRBG_ENTROPY_SOURCE_FAILED;

    res = PS_GenerateRandomBytes(out, size);
    psExit();
    return R_SUCCEEDED(res) ? 0 : MBEDTLS_ERR_CTR_DRBG_ENTROPY_SOURCE_FAILED;
}

static bool FtpCrypto_Derive(const char *password, const u8 *salt, u8 *hash)
{
    return mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256,
        (const u8 *)password, strlen(password), salt, FTP_PASSWORD_SALT_SIZE,
        FTP_PASSWORD_ITERATIONS, FTP_PASSWORD_HASH_SIZE, hash) == 0;
}

bool FtpCrypto_SetPassword(FtpPassword *out, const char *password)
{
    if(password[0] == 0)
    {
        FtpCrypto_Wipe(out, sizeof(*out));
        return true;
    }

    FtpPassword pending = {0};
    LightLock_Lock(&cryptoLock);
    bool ok = FtpCrypto_Allocate() &&
              FtpCrypto_Random(NULL, pending.salt, sizeof(pending.salt)) == 0 &&
              FtpCrypto_Derive(password, pending.salt, pending.hash);
    if(!tlsStarted)
        FtpCrypto_Free();
    LightLock_Unlock(&cryptoLock);

    if(ok)
    {
        pending.set = true;
        *out = pending;
    }
    FtpCrypto_Wipe(&pending, sizeof(pending));
    return ok;
}

bool FtpCrypto_CheckPassword(const FtpPassword *password, const char *input)
{
    if(!password->set)
        return true;
    if(input == NULL || strlen(input) >= FTP_CREDENTIAL_SIZE)
        return false;

    u8 hash[FTP_PASSWORD_HASH_SIZE];
    LightLock_Lock(&cryptoLock);
    bool ok = FtpCrypto_Allocate() && FtpCrypto_Derive(input, password->salt, hash);
    if(!tlsStarted)
        FtpCrypto_Free();
    LightLock_Unlock(&cryptoLock);

    if(ok)
        ok = mbedtls_ct_memcmp(hash, password->hash, sizeof(hash)) == 0;
    FtpCrypto_Wipe(hash, sizeof(hash));
    return ok;
}

static void FtpTls_ClearSession(void)
{
    FtpCrypto_Wipe(sessionId, sizeof(sessionId));
    FtpCrypto_Wipe(sessionBytes, sizeof(sessionBytes));
    sessionIdSize = sessionSize = 0;
}

static int FtpTls_CacheGet(void *ctx, const u8 *id, size_t len, mbedtls_ssl_session *session)
{
    (void)ctx;
    if(!dataHandshake || sessionSize == 0 || len != sessionIdSize ||
       mbedtls_ct_memcmp(id, sessionId, len) != 0)
        return 1;

    int ret = mbedtls_ssl_session_load(session, sessionBytes, sessionSize);
    dataResumed = ret == 0;
    return ret;
}

static int FtpTls_CacheSet(void *ctx, const u8 *id, size_t len, const mbedtls_ssl_session *session)
{
    (void)ctx;
    if(dataHandshake)
    {
        // A full handshake on a data socket cannot authenticate it.
        dataResumed = false;
        return 1;
    }

    FtpTls_ClearSession();
    if(len > sizeof(sessionId))
        return 1;

    int ret = mbedtls_ssl_session_save(session, sessionBytes, sizeof(sessionBytes), &sessionSize);
    if(ret != 0)
    {
        FtpTls_ClearSession();
        return ret;
    }
    memcpy(sessionId, id, len);
    sessionIdSize = len;
    return 0;
}

static bool FtpTls_GenerateCertificate(void)
{
    mbedtls_x509write_cert writer;
    mbedtls_x509write_crt_init(&writer);
    u8 serial[16];
    u8 der[768];
    bool ok = false;
    int n;

    if(mbedtls_pk_setup(&tlsKey, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) != 0 ||
       mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(tlsKey),
                           mbedtls_ctr_drbg_random, &tlsRng) != 0 ||
       mbedtls_ctr_drbg_random(&tlsRng, serial, sizeof(serial)) != 0)
        goto end;

    serial[0] |= 1;
    mbedtls_x509write_crt_set_subject_key(&writer, &tlsKey);
    mbedtls_x509write_crt_set_issuer_key(&writer, &tlsKey);
    mbedtls_x509write_crt_set_md_alg(&writer, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_version(&writer, MBEDTLS_X509_CRT_VERSION_3);
    if(mbedtls_x509write_crt_set_serial_raw(&writer, serial, sizeof(serial)) != 0 ||
       mbedtls_x509write_crt_set_subject_name(&writer, "CN=Luma3DS FTPS") != 0 ||
       mbedtls_x509write_crt_set_issuer_name(&writer, "CN=Luma3DS FTPS") != 0 ||
       mbedtls_x509write_crt_set_validity(&writer, "20200101000000", "20491231235959") != 0 ||
       mbedtls_x509write_crt_set_basic_constraints(&writer, 0, -1) != 0 ||
       mbedtls_x509write_crt_set_key_usage(&writer, MBEDTLS_X509_KU_DIGITAL_SIGNATURE) != 0)
        goto end;

    // A fresh key is generated for each server start. It never reaches the SD
    // card, whose entire contents FTP clients can read.
    n = mbedtls_x509write_crt_der(&writer, der, sizeof(der), mbedtls_ctr_drbg_random, &tlsRng);
    if(n > 0)
        ok = mbedtls_x509_crt_parse_der(&tlsCertificate, der + sizeof(der) - n, n) == 0;

end:
    mbedtls_x509write_crt_free(&writer);
    FtpCrypto_Wipe(serial, sizeof(serial));
    return ok;
}

static void FtpTls_Cleanup(void)
{
    FtpTls_ClearSession();
    mbedtls_ssl_config_free(&tlsConfig);
    mbedtls_x509_crt_free(&tlsCertificate);
    mbedtls_pk_free(&tlsKey);
    mbedtls_ctr_drbg_free(&tlsRng);
    tlsStarted = false;
    FtpCrypto_Free();
}

Result FtpTls_Start(u8 fingerprint[FTP_CERT_FINGERPRINT_SIZE])
{
    LightLock_Lock(&cryptoLock);
    mbedtls_ctr_drbg_init(&tlsRng);
    mbedtls_pk_init(&tlsKey);
    mbedtls_x509_crt_init(&tlsCertificate);
    mbedtls_ssl_config_init(&tlsConfig);

    Result result = 0;
    if(!FtpCrypto_Allocate())
        result = -4;
    else if(mbedtls_ctr_drbg_seed(&tlsRng, FtpCrypto_Random, NULL, NULL, 0) != 0)
        result = -5;
    else if(!FtpTls_GenerateCertificate())
        result = -6;
    else if(mbedtls_ssl_config_defaults(&tlsConfig, MBEDTLS_SSL_IS_SERVER,
                                       MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0 ||
            mbedtls_ssl_conf_own_cert(&tlsConfig, &tlsCertificate, &tlsKey) != 0 ||
            mbedtls_sha256(tlsCertificate.raw.p, tlsCertificate.raw.len, fingerprint, 0) != 0)
        result = -7;
    if(result == 0)
    {
        mbedtls_ssl_conf_rng(&tlsConfig, mbedtls_ctr_drbg_random, &tlsRng);
        mbedtls_ssl_conf_min_tls_version(&tlsConfig, MBEDTLS_SSL_VERSION_TLS1_2);
        mbedtls_ssl_conf_max_tls_version(&tlsConfig, MBEDTLS_SSL_VERSION_TLS1_2);
        mbedtls_ssl_conf_authmode(&tlsConfig, MBEDTLS_SSL_VERIFY_NONE);
        mbedtls_ssl_conf_session_cache(&tlsConfig, NULL, FtpTls_CacheGet, FtpTls_CacheSet);
        tlsStarted = true;
    }
    else
        FtpTls_Cleanup();
    LightLock_Unlock(&cryptoLock);
    return result;
}

void FtpTls_Stop(void)
{
    LightLock_Lock(&cryptoLock);
    if(tlsStarted)
        FtpTls_Cleanup();
    LightLock_Unlock(&cryptoLock);
}

static int FtpTls_Send(void *ctx, const u8 *buf, size_t size)
{
    FtpTlsConnection *connection = ctx;
    ssize_t res = socSendNonblocking(connection->socket, buf, size);
    if(res == -EAGAIN || res == -EWOULDBLOCK)
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    return res < 0 ? MBEDTLS_ERR_NET_SEND_FAILED : (int)res;
}

static int FtpTls_Recv(void *ctx, u8 *buf, size_t size)
{
    FtpTlsConnection *connection = ctx;
    ssize_t res = socRecvNonblocking(connection->socket, buf, size);
    if(res == -EAGAIN || res == -EWOULDBLOCK)
        return MBEDTLS_ERR_SSL_WANT_READ;
    return res < 0 ? MBEDTLS_ERR_NET_RECV_FAILED : (int)res;
}

static bool FtpTls_Wait(FtpTlsConnection *connection, int err, u64 started, u32 timeoutMs, bool (*shouldStop)(void))
{
    if(err != MBEDTLS_ERR_SSL_WANT_READ && err != MBEDTLS_ERR_SSL_WANT_WRITE)
        return false;
    if(shouldStop() || svcGetSystemTick() - started >= (u64)timeoutMs * SYSCLOCK_ARM11 / 1000)
        return false;

    struct pollfd pfd = { .fd = connection->socket,
                          .events = err == MBEDTLS_ERR_SSL_WANT_READ ? POLLIN : POLLOUT };
    int res = socPoll(&pfd, 1, FTP_TLS_WAIT_MS);
    return res >= 0 && !(pfd.revents & (POLLERR | POLLNVAL)) &&
           (!(pfd.revents & POLLHUP) || (pfd.revents & POLLIN));
}

bool FtpTls_Open(FtpTlsConnection *connection, bool data, bool (*shouldStop)(void))
{
    LightLock_Lock(&cryptoLock);
    connection->ssl = mbedtls_calloc(1, sizeof(mbedtls_ssl_context));
    if(connection->ssl == NULL)
    {
        LightLock_Unlock(&cryptoLock);
        return false;
    }
    mbedtls_ssl_init(connection->ssl);
    dataHandshake = data;
    connection->data = data;
    dataResumed = false;
    if(!data)
        FtpTls_ClearSession();

    int res = mbedtls_ssl_setup(connection->ssl, &tlsConfig);
    if(res == 0)
    {
        mbedtls_ssl_set_bio(connection->ssl, connection, FtpTls_Send, FtpTls_Recv, NULL);
        u64 started = svcGetSystemTick();
        do
            res = mbedtls_ssl_handshake(connection->ssl);
        while(FtpTls_Wait(connection, res, started, FTP_TLS_HANDSHAKE_TIMEOUT_MS, shouldStop));
    }

    bool ok = res == 0 && (data ? dataResumed : sessionSize != 0) && !shouldStop();
    connection->active = ok;
    connection->failed = !ok;
    if(!ok)
    {
        mbedtls_ssl_free(connection->ssl);
        mbedtls_free(connection->ssl);
        connection->ssl = NULL;
        if(!data)
            FtpTls_ClearSession();
    }
    dataHandshake = false;
    LightLock_Unlock(&cryptoLock);
    return ok;
}

bool FtpTls_Close(FtpTlsConnection *connection, bool graceful, bool (*shouldStop)(void))
{
    if(!connection->active)
        return true;
    LightLock_Lock(&cryptoLock);
    bool ok = graceful && !connection->failed;
    if(ok)
    {
        u64 started = svcGetSystemTick();
        int res;
        do
            res = mbedtls_ssl_close_notify(connection->ssl);
        while(FtpTls_Wait(connection, res, started, 2000, shouldStop));
        ok = res == 0;
    }
    mbedtls_ssl_free(connection->ssl);
    mbedtls_free(connection->ssl);
    connection->ssl = NULL;
    connection->active = false;
    if(!connection->data)
        FtpTls_ClearSession();
    LightLock_Unlock(&cryptoLock);
    return ok;
}

ssize_t FtpTls_Read(FtpTlsConnection *connection, void *buffer, size_t size, bool (*shouldStop)(void))
{
    if(connection->failed || shouldStop())
        return -1;
    LightLock_Lock(&cryptoLock);
    u64 started = svcGetSystemTick();
    int res;
    do
        res = mbedtls_ssl_read(connection->ssl, buffer, size);
    while(FtpTls_Wait(connection, res, started, FTP_TLS_IO_TIMEOUT_MS, shouldStop));
    LightLock_Unlock(&cryptoLock);
    // A TCP FIN without TLS close_notify may indicate a truncated upload.
    if(res == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
        return 0;
    if(res <= 0)
        connection->failed = true;
    return res > 0 ? res : -1;
}

ssize_t FtpTls_Write(FtpTlsConnection *connection, const void *buffer, size_t size, bool (*shouldStop)(void))
{
    if(connection->failed || shouldStop())
        return -1;
    LightLock_Lock(&cryptoLock);
    u64 started = svcGetSystemTick();
    int res;
    do
        res = mbedtls_ssl_write(connection->ssl, buffer, size);
    while(FtpTls_Wait(connection, res, started, FTP_TLS_IO_TIMEOUT_MS, shouldStop));
    LightLock_Unlock(&cryptoLock);
    if(res <= 0)
        connection->failed = true;
    return res > 0 ? res : -1;
}
