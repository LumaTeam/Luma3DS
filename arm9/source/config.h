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
*       * Prohibiting misrepresentation of the origin of that material,
*         or requiring that modified versions of such material be marked in
*         reasonable ways as different from the original version.
*/

#pragma once

#include "types.h"

#define AUTOBOOT_DEFAULT_TWL_TID    0x0003000448424C41ull

#define CONFIG(a)        (((configData.config >> (a)) & 1) != 0)
#define MULTICONFIG(a)   ((configData.multiConfig >> (2 * (a))) & 3)
#define BOOTCONFIG(a, b) ((configData.bootConfig >> (a)) & (b))

#define CONFIG_FILE         "config.ini"
#define CONFIG_VERSIONMAJOR 3
#define CONFIG_VERSIONMINOR 16

#define BOOTCFG_NAND         BOOTCONFIG(0, 1)
#define BOOTCFG_EMUINDEX     BOOTCONFIG(1, 3)
#define BOOTCFG_NOFORCEFLAG  BOOTCONFIG(3, 1)
#define BOOTCFG_NTRCARDBOOT  BOOTCONFIG(4, 1)

// MCU-stored config flags (CfgDataMcu::flags)
#define MCUCFG_FLAG_ENHANCE_TOP_SCREEN_COLORS       (1u << 0)
#define MCUCFG_FLAG_ENHANCE_BOTTOM_SCREEN_COLORS    (1u << 1)
#define MCUCFG_FLAGS_AUDIO_ROUTING_SHIFT            2 // 2 bits: 0 = auto, 1 = speakers, 2 = headphones
#define MCUCFG_FLAGS_AUDIO_ROUTING_MASK             (3u << MCUCFG_FLAGS_AUDIO_ROUTING_SHIFT)
#define MCUCFG_FLAG_TEMPERATURE_IN_FAHRENHEIT       (1u << 4)
#define MCUCFG_FLAGS_AUTO_WIFI_SLOT_SHIFT           5 // 2 bits: 0 = disabled, 1-3 = connection slot
#define MCUCFG_FLAGS_AUTO_WIFI_SLOT_MASK            (3u << MCUCFG_FLAGS_AUTO_WIFI_SLOT_SHIFT)

#define MCUCFG_UNSET_PERCENTAGE_OVERRIDE            0xFF // disabled and not set

enum multiOptions
{
    DEFAULTEMU = 0,
    BRIGHTNESS,
    SPLASH,
    PIN,
    NEWCPU,
    AUTOBOOTMODE,
};

enum singleOptions
{
    AUTOBOOTEMU = 0,
    LOADEXTFIRMSANDMODULES,
    PATCHGAMES,
    REDIRECTAPPTHREADS,
    PATCHVERSTRING,
    SHOWGBABOOT,
    PATCHUNITINFO,
    ENABLEDSIEXTFILTER,
    DISABLEARM11EXCHANDLERS,
    ENABLESAFEFIRMROSALINA,

    NUMCONFIGURABLE = PATCHUNITINFO,
};

typedef enum ConfigurationStatus
{
    DONT_CONFIGURE = 0,
    MODIFY_CONFIGURATION,
    CREATE_CONFIGURATION
} ConfigurationStatus;

extern CfgData configData;

bool readConfig(void);
void writeConfig(bool isConfigOptions);
void configMenu(bool oldPinStatus, u32 oldPinMode);
