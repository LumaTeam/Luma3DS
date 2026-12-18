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
#include "draw.h"
#include "fmt.h"
#include "ftp_server.h"
#include "ftp_crypto.h"
#include "ifile.h"
#include "menu.h"
#include "menus/ftp.h"

#define FTP_SETTINGS_PATH "/luma/ftp-settings.bin"

static const char ftpCredentialChars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.!@#$%&+";
static const FtpServerSettings ftpMenuDefaults = { .port = FTP_DEFAULT_PORT };
static FtpServerSettings ftpMenuSettings;
static bool ftpMenuSettingsLoaded;

typedef struct FtpMenuLegacyConfig
{
    char version[4];
    u8 portLo;
    u8 portHi;
    u8 getMtime;
    char user[FTP_CREDENTIAL_SIZE];
    char password[FTP_CREDENTIAL_SIZE];
} FtpMenuLegacyConfig;

typedef struct FtpMenuConfigFile
{
    char version[4];
    u8 portLo;
    u8 portHi;
    u8 getMtime;
    u8 useTls;
    char user[FTP_CREDENTIAL_SIZE];
    u8 passwordSet;
    u8 salt[FTP_PASSWORD_SALT_SIZE];
    u8 hash[FTP_PASSWORD_HASH_SIZE];
} FtpMenuConfigFile;

static bool FtpMenu_SaveSettings(const FtpServerSettings *settings)
{
    FtpMenuConfigFile config = {
        .version = { 'F', 'T', 'P', '2' },
        .portLo = (u8)settings->port,
        .portHi = (u8)(settings->port >> 8),
        .getMtime = settings->getMtime,
        .useTls = settings->useTls,
        .passwordSet = settings->password.set,
    };
    strcpy(config.user, settings->user);
    memcpy(config.salt, settings->password.salt, sizeof(config.salt));
    memcpy(config.hash, settings->password.hash, sizeof(config.hash));

    IFile file;
    if(R_FAILED(IFile_Open(&file, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""),
                           fsMakePath(PATH_ASCII, FTP_SETTINGS_PATH), FS_OPEN_WRITE | FS_OPEN_CREATE)))
        return false;

    u32 count = 0;
    Result res = FSFILE_Write(file.handle, &count, 0, &config, sizeof(config), FS_WRITE_FLUSH);
    if(R_SUCCEEDED(res) && count == sizeof(config))
        res = IFile_SetSize(&file, sizeof(config));
    Result closeRes = IFile_Close(&file);
    return R_SUCCEEDED(res) && count == sizeof(config) && R_SUCCEEDED(closeRes);
}

static bool FtpMenu_ValidCredential(const char *text)
{
    return text[FTP_CREDENTIAL_SIZE - 1] == 0 && text[strspn(text, ftpCredentialChars)] == 0;
}

static bool FtpMenu_LoadSettings(void)
{
    ftpMenuSettings = ftpMenuDefaults;
    FtpServerSettings pending = ftpMenuDefaults;

    union {
        FtpMenuConfigFile current;
        FtpMenuLegacyConfig legacy;
    } config = {0};
    IFile file;
    Result res = IFile_Open(&file, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""),
                            fsMakePath(PATH_ASCII, FTP_SETTINGS_PATH), FS_OPEN_READ);
    if(R_FAILED(res))
        return (u32)res == 0xC8804478 || R_SUMMARY(res) == RS_NOTFOUND;

    u64 count = 0, fileSize = 0;
    res = IFile_GetSize(&file, &fileSize);
    if(R_SUCCEEDED(res))
        res = IFile_Read(&file, &count, &config, sizeof(config));
    IFile_Close(&file);
    bool ok = false;
    if(R_FAILED(res) || fileSize != count)
        goto end;

    if(count == sizeof(config.current) && memcmp(config.current.version, "FTP2", 4) == 0)
    {
        const FtpMenuConfigFile *cur = &config.current;
        if(cur->getMtime > 1 || cur->useTls > 1 || cur->passwordSet > 1 ||
           !FtpMenu_ValidCredential(cur->user))
            goto end;

        pending.port = cur->portLo | (cur->portHi << 8);
        pending.getMtime = cur->getMtime;
        pending.useTls = cur->useTls;
        memcpy(pending.user, cur->user, sizeof(pending.user));
        pending.password.set = cur->passwordSet;
        memcpy(pending.password.salt, cur->salt, sizeof(cur->salt));
        memcpy(pending.password.hash, cur->hash, sizeof(cur->hash));
        ok = pending.port != 0;
    }
    else if(count == sizeof(config.legacy) && memcmp(config.legacy.version, "FTP1", 4) == 0)
    {
        const FtpMenuLegacyConfig *old = &config.legacy;
        if(old->getMtime > 1 || !FtpMenu_ValidCredential(old->user) || !FtpMenu_ValidCredential(old->password))
            goto end;

        pending.port = old->portLo | (old->portHi << 8);
        pending.getMtime = old->getMtime;
        memcpy(pending.user, old->user, sizeof(pending.user));
        // Convert and overwrite the old plaintext configuration before use.
        ok = pending.port != 0 && FtpCrypto_SetPassword(&pending.password, old->password) &&
             FtpMenu_SaveSettings(&pending);
    }
end:
    FtpCrypto_Wipe(&config, sizeof(config));
    if(ok)
        ftpMenuSettings = pending;
    return ok;
}

static bool FtpMenu_EditText(const char *title, char *text, size_t capacity, bool secret, bool digits)
{
    const char *choices = digits ? "0123456789" : ftpCredentialChars;
    const unsigned count = strlen(choices);
    unsigned selected = 0;
    char draft[FTP_CREDENTIAL_SIZE];
    strcpy(draft, text);
    size_t len = strlen(draft);

    Draw_Lock();
    Draw_ClearFramebuffer();
    Draw_FlushFramebuffer();
    Draw_Unlock();

    while(!menuShouldExit)
    {
        Draw_Lock();
        Draw_DrawString(10, 10, COLOR_TITLE, title);
        char shown[FTP_CREDENTIAL_SIZE];
        if(secret)
        {
            memset(shown, '*', len);
            shown[len] = 0;
        }
        else
            strcpy(shown, draft);
        Draw_DrawFormattedString(10, 34, COLOR_WHITE, "%s_%*s", shown, (int)(FTP_CREDENTIAL_SIZE - 1 - len), "");
        Draw_DrawFormattedString(10, 58, COLOR_TITLE, "Character: [%c]", choices[selected]);
        Draw_DrawString(10, 88, COLOR_WHITE, "Left/Right: choose   L/R: jump");
        Draw_DrawString(10, 104, COLOR_WHITE, "X: append   Y: erase   Select: clear");
        Draw_DrawString(10, 120, COLOR_WHITE, "A: confirm   B: cancel");
        Draw_FlushFramebuffer();
        Draw_Unlock();

        u32 keys = waitInput();
        if(keys & KEY_B)
            break;
        if(keys & KEY_A)
        {
            strcpy(text, draft);
            FtpCrypto_Wipe(draft, sizeof(draft));
            return true;
        }
        if(keys & KEY_LEFT)
            selected = (selected + count - 1) % count;
        if(keys & KEY_RIGHT)
            selected = (selected + 1) % count;
        unsigned step = digits ? 5 : 10;
        if(keys & KEY_L)
            selected = (selected + count - step) % count;
        if(keys & KEY_R)
            selected = (selected + step) % count;
        if((keys & KEY_X) && len + 1 < capacity)
        {
            draft[len++] = choices[selected];
            draft[len] = 0;
        }
        if((keys & KEY_Y) && len != 0)
            draft[--len] = 0;
        if(keys & KEY_SELECT)
        {
            len = 0;
            draft[0] = 0;
        }
    }
    FtpCrypto_Wipe(draft, sizeof(draft));
    return false;
}

static void FtpMenu_Settings(void)
{
    const char *items[] = { "Username", "Password", "Port", "Read modification times", "FTPS (explicit TLS)", "Save settings", "Reset defaults" };
    const unsigned count = sizeof(items) / sizeof(items[0]);
    FtpServerSettings pending = ftpMenuSettings;
    const char *notice = "";
    u32 selected = 0;

    Draw_Lock();
    Draw_ClearFramebuffer();
    Draw_FlushFramebuffer();
    Draw_Unlock();

    while(!menuShouldExit)
    {
        Draw_Lock();
        Draw_DrawString(10, 10, COLOR_TITLE, "FTP settings");
        for(unsigned i = 0; i < count; i++)
        {
            unsigned y = 32 + i * 14;
            Draw_DrawString(30, y, COLOR_WHITE, items[i]);
            Draw_DrawCharacter(10, y, COLOR_TITLE, i == selected ? '>' : ' ');
        }
        Draw_DrawFormattedString(167, 32, COLOR_WHITE, "%-24s", pending.user[0] ? pending.user : "Any");
        Draw_DrawFormattedString(167, 46, COLOR_WHITE, "%-4s", pending.password.set ? "Set" : "None");
        Draw_DrawFormattedString(167, 60, COLOR_WHITE, "%-5u", (unsigned)pending.port);
        Draw_DrawFormattedString(180, 74, COLOR_WHITE, "%-3s", pending.getMtime ? "On" : "Off");
        Draw_DrawFormattedString(180, 88, COLOR_WHITE, "%-3s", pending.useTls ? "On" : "Off");
        Draw_DrawString(10, 146, COLOR_WHITE, "A: select   B: discard changes");
        Draw_DrawFormattedString(10, 160, COLOR_WHITE, "%-50s",
                                 selected == 3 ? "Reading file dates may slow directory listings." : "");
        Draw_DrawFormattedString(10, 174, COLOR_WHITE, "%-50s", pending.useTls ?
                                 "FTPS: Verify certificate fingerprint." : "FTP credentials are sent unencrypted.");
        Draw_DrawFormattedString(10, 194, COLOR_RED, "%-50s", notice);
        Draw_FlushFramebuffer();
        Draw_Unlock();

        u32 keys = waitInput();
        if(keys & KEY_B)
            break;
        if(keys & KEY_UP)
            selected = (selected + count - 1) % count;
        if(keys & KEY_DOWN)
            selected = (selected + 1) % count;
        if(!(keys & KEY_A))
            continue;

        notice = "";
        switch(selected)
        {
            case 0:
                FtpMenu_EditText("FTP username", pending.user, sizeof(pending.user), false, false);
                break;
            case 1:
            {
                char password[FTP_CREDENTIAL_SIZE] = {0};
                if(FtpMenu_EditText("New FTP password (empty clears)", password, sizeof(password), true, false))
                {
                    if(password[0] != 0)
                    {
                        Draw_Lock();
                        Draw_ClearFramebuffer();
                        Draw_DrawString(10, 10, COLOR_TITLE, "FTP settings");
                        Draw_DrawString(10, 30, COLOR_WHITE, "Protecting password...");
                        Draw_FlushFramebuffer();
                        Draw_Unlock();
                    }
                    if(!FtpCrypto_SetPassword(&pending.password, password))
                        notice = "Could not protect password.";
                }
                FtpCrypto_Wipe(password, sizeof(password));
                break;
            }
            case 2:
            {
                char digits[6];
                snprintf(digits, sizeof(digits), "%u", (unsigned)pending.port);
                if(FtpMenu_EditText("FTP port", digits, sizeof(digits), false, true))
                {
                    unsigned port = 0;
                    for(const char *p = digits; *p; p++)
                        port = port * 10 + (*p - '0');
                    if(port != 0 && port <= 65535)
                        pending.port = port;
                    else
                        notice = "Enter a port between 1 and 65535.";
                }
                break;
            }
            case 3:
                pending.getMtime = !pending.getMtime;
                break;
            case 4:
                pending.useTls = !pending.useTls;
                break;
            case 5:
                if(FtpMenu_SaveSettings(&pending))
                {
                    ftpMenuSettings = pending;
                    return;
                }
                notice = "Could not save FTP settings to SD.";
                break;
            case 6:
                pending = ftpMenuDefaults;
                break;
        }

        if(selected <= 2)
        {
            Draw_Lock();
            Draw_ClearFramebuffer();
            Draw_FlushFramebuffer();
            Draw_Unlock();
        }
    }
}

static void FtpMenu_FormatSize(char *out, size_t size, u64 bytes)
{
    static const char *const units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    unsigned index = 0;
    u64 unit = 1;
    while(index + 1 < sizeof(units) / sizeof(units[0]) && bytes / unit >= 1024)
    {
        index++;
        unit *= 1024;
    }

    if(index == 0)
        snprintf(out, size, "%llu %s", bytes, units[index]);
    else
    {
        u64 tenths = (bytes / unit) * 10 + ((bytes % unit) * 10 + unit / 2) / unit;
        if(tenths == 10240 && index + 1 < sizeof(units) / sizeof(units[0]))
        {
            tenths = 10;
            index++;
        }
        snprintf(out, size, "%llu.%llu %s", tenths / 10, tenths % 10, units[index]);
    }
}

static void FtpMenu_DrawStatus(const FtpServerStatus *status)
{
    char buf[80];

    Draw_DrawString(10, 62, COLOR_TITLE, "Connection");
    if(status->address != 0)
    {
        const u8 *ip = (const u8 *)&status->address;
        snprintf(buf, sizeof(buf), "%hhu.%hhu.%hhu.%hhu:%hu",
                 ip[0], ip[1], ip[2], ip[3], ftpMenuSettings.port);
    }
    else
        snprintf(buf, sizeof(buf), "Offline (port %hu)", ftpMenuSettings.port);
    Draw_DrawFormattedString(16, 76, COLOR_WHITE, "Address: %-40.40s", buf);

    if(status->clientAddress != 0)
    {
        const u8 *ip = (const u8 *)&status->clientAddress;
        snprintf(buf, sizeof(buf), "%hhu.%hhu.%hhu.%hhu", ip[0], ip[1], ip[2], ip[3]);
    }
    else
        strcpy(buf, status->running ? "Waiting for a client" : "None");
    Draw_DrawFormattedString(16, 76 + SPACING_Y, COLOR_WHITE, "Client:  %-40.40s", buf);
    const char *access = ftpMenuSettings.password.set ? "Password required" :
                         ftpMenuSettings.user[0] ? "Username required" : "Anonymous";
    Draw_DrawFormattedString(16, 76 + 2 * SPACING_Y, COLOR_WHITE, "Access:  %-40s", access);
    Draw_DrawFormattedString(16, 76 + 3 * SPACING_Y, COLOR_WHITE, "Mode:    %-40s",
                             ftpMenuSettings.useTls ? "FTPS (explicit TLS)" : "FTP (unencrypted)");

    static const char *const transferNames[] = { "Idle", "Receiving", "Sending", "Completed", "Failed" };
    u32 transferColor = COLOR_WHITE;
    if(status->transfer == FTP_TRANSFER_FAILED)
        transferColor = COLOR_RED;
    else if(status->transfer == FTP_TRANSFER_COMPLETE)
        transferColor = COLOR_GREEN;
    else if(status->transfer != FTP_TRANSFER_NONE)
        transferColor = COLOR_TITLE;

    Draw_DrawString(10, 121, COLOR_TITLE, "Transfer");
    Draw_DrawFormattedString(202, 121, transferColor, "%18s", transferNames[status->transfer]);
    if(status->transfer == FTP_TRANSFER_NONE)
    {
        Draw_DrawFormattedString(16, 135, COLOR_WHITE, "%-49s", "No transfers yet");
        Draw_DrawFormattedString(16, 151, COLOR_WHITE, "%49s", "");
        Draw_DrawFormattedString(16, 151 + SPACING_Y, COLOR_WHITE, "%49s", "");
        return;
    }

    const char *name = strrchr(status->path, '/');
    name = name != NULL && name[1] != 0 ? name + 1 : status->path;
    size_t len = 0;
    for(; len < 49 && name[len]; len++)
    {
        unsigned char c = (unsigned char)name[len];
        buf[len] = c >= ' ' && c <= '~' ? (char)c : '?';
    }
    if(name[len] != 0)
        memcpy(buf + len - 3, "...", 3);
    buf[len] = 0;
    Draw_DrawFormattedString(16, 135, COLOR_WHITE, "%-49.49s", buf);

    char size[32];
    FtpMenu_FormatSize(size, sizeof(size), status->bytes);
    snprintf(buf, sizeof(buf), "Data: %s", size);
    Draw_DrawFormattedString(16, 151, COLOR_WHITE, "%-28.28s", buf);

    u64 elapsedMs = status->elapsedTicks * 1000 / SYSCLOCK_ARM11;
    if(elapsedMs >= 100)
    {
        FtpMenu_FormatSize(size, sizeof(size), status->bytes * 1000 / elapsedMs);
        snprintf(buf, sizeof(buf), "Avg: %s/s", size);
    }
    else
        strcpy(buf, "Avg: --");
    Draw_DrawFormattedString(184, 151, COLOR_WHITE, "%-21.21s", buf);

    if(status->total > 0)
    {
        FtpMenu_FormatSize(size, sizeof(size), status->total);
        snprintf(buf, sizeof(buf), "Total: %s (%llu%%)", size, status->bytes * 100 / status->total);
    }
    else if(status->transfer == FTP_TRANSFER_UPLOAD)
        strcpy(buf, "Total: unknown");
    else
        buf[0] = 0;
    Draw_DrawFormattedString(16, 151 + SPACING_Y, COLOR_WHITE, "%-28.28s", buf);

    u64 seconds = elapsedMs / 1000;
    snprintf(buf, sizeof(buf), "Time: %02llu:%02llu:%02llu", seconds / 3600, (seconds / 60) % 60, seconds % 60);
    Draw_DrawFormattedString(184, 151 + SPACING_Y, COLOR_WHITE, "%-21.21s", buf);
}

void FtpMenu_Show(void)
{
    if(!ftpMenuSettingsLoaded)
    {
        if(!FtpMenu_LoadSettings())
        {
            DispMessage("FTP server", "Could not load or protect FTP settings.\nCheck the configuration on the SD card.");
            return;
        }
        ftpMenuSettingsLoaded = true;
    }

    Draw_Lock();
    Draw_ClearFramebuffer();
    Draw_FlushFramebuffer();
    Draw_Unlock();

    u32 selected = 0;
    Result result = 0;
    do
    {
        FtpServerStatus status;
        FtpServer_GetStatus(&status);

        Draw_Lock();
        Draw_DrawString(10, 10, COLOR_TITLE, "FTP server");
        Draw_DrawFormattedString(250, 10, status.running ? COLOR_GREEN : COLOR_RED,
                                 "%10s", status.running ? "Enabled" : "Disabled");
        Draw_DrawFormattedString(30, 30, COLOR_WHITE, "%-46s", status.running ? "Stop server" : "Start server");
        Draw_DrawFormattedString(30, 30 + SPACING_Y, COLOR_WHITE, "%-46s",
                                 status.running ? "Settings (stop server first)" : "Settings");
        Draw_DrawCharacter(10, 30, COLOR_TITLE, selected == 0 ? '>' : ' ');
        Draw_DrawCharacter(10, 30 + SPACING_Y, COLOR_TITLE, selected == 1 ? '>' : ' ');
        FtpMenu_DrawStatus(&status);
        if(status.running && status.useTls)
        {
            char hex[65];
            static const char digits[] = "0123456789ABCDEF";
            for(size_t i = 0; i < sizeof(status.fingerprint); i++)
            {
                hex[i * 2] = digits[status.fingerprint[i] >> 4];
                hex[i * 2 + 1] = digits[status.fingerprint[i] & 15];
            }
            hex[64] = 0;
            Draw_DrawFormattedString(10, 176, COLOR_WHITE, "SHA256: %.32s", hex);
            Draw_DrawFormattedString(10, 187, COLOR_WHITE, "        %.32s", hex + 32);
        }
        else
        {
            Draw_DrawFormattedString(10, 176, COLOR_WHITE, "%40s", "");
            Draw_DrawFormattedString(10, 187, COLOR_WHITE, "%40s", "");
        }
        if(result >= -7 && result <= -4)
        {
            static const char *const tlsErrors[] = { "TLS: not enough memory", "TLS: random service failed",
                                                     "TLS: certificate generation failed", "TLS: configuration failed" };
            Draw_DrawFormattedString(10, 198, COLOR_RED, "%-50s", tlsErrors[-result - 4]);
        }
        else if(result != 0)
            Draw_DrawFormattedString(10, 198, COLOR_RED, "Server error: 0x%08lx", (u32)result);
        else
            Draw_DrawFormattedString(10, 198, COLOR_WHITE, "%50s", "");
        Draw_DrawString(10, 214, COLOR_WHITE, "A: select   B: back");
        Draw_FlushFramebuffer();
        Draw_Unlock();

        u32 keys = waitInputWithTimeout(1000);
        if(keys & KEY_B)
            break;
        else if(keys & (KEY_UP | KEY_DOWN))
            selected = 1 - selected;
        else if(keys & KEY_A)
        {
            if(selected == 0)
            {
                if(!status.running && ftpMenuSettings.useTls)
                {
                    Draw_Lock();
                    Draw_DrawFormattedString(10, 198, COLOR_WHITE, "%-50s", "Starting FTPS server...");
                    Draw_FlushFramebuffer();
                    Draw_Unlock();
                }
                result = status.running ? FtpServer_Disable(5 * 1000 * 1000 * 1000LL) :
                                          FtpServer_Enable(&ftpMenuSettings, 20 * 1000 * 1000 * 1000LL);
            }
            else if(!status.running)
            {
                result = 0;
                FtpMenu_Settings();

                Draw_Lock();
                Draw_ClearFramebuffer();
                Draw_FlushFramebuffer();
                Draw_Unlock();
            }
        }
    }
    while(!menuShouldExit);
}
