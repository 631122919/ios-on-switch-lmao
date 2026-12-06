// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_COMPAT_INJECT_RULES_H
#define SWITCH_COMPAT_INJECT_RULES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SWITCH_P_LCOMPAT                   0x02000000u
#define SWITCH_COMPAT_LOCATION_LIBRARY     "/usr/lib/libSwitchLocation.dylib"
#define SWITCH_COMPAT_ACTIVATION_LIBRARY   "/usr/lib/libSwitchActivation.dylib"
#define SWITCH_COMPAT_APPLEID_LIBRARY      "/usr/lib/libSwitchAppleID.dylib"
#define SWITCH_COMPAT_PRETRANSLATED_PREFIX "/private/var/Switch/pretranslated"
#define SWITCH_COMPAT_APPLEID_AND_ACTIVATION_LIBRARIES \
    SWITCH_COMPAT_APPLEID_LIBRARY ":" SWITCH_COMPAT_ACTIVATION_LIBRARY

static inline bool switch_compat_path_clean(const char *path)
{
    if (!path || path[0] != '/' || !path[1])
        return false;
    for (const char *part = path + 1; *part;) {
        const char *slash = strchr(part, '/');
        const size_t len = slash ? (size_t)(slash - part) : strlen(part);
        if (!len || (len == 1 && part[0] == '.') || (len == 2 && part[0] == '.' && part[1] == '.'))
            return false;
        part += len;
        if (*part) {
            ++part;
            if (!*part)
                return false;
        }
    }
    return true;
}

static inline bool switch_compat_contains_case(const char *path, const char *word)
{
    for (; *path; ++path) {
        size_t n = 0;
        while (word[n]) {
            unsigned char c = (unsigned char)path[n];
            unsigned char w = (unsigned char)word[n];
            if (c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
            if (w >= 'A' && w <= 'Z')
                w += 'a' - 'A';
            if (!c || c != w)
                break;
            ++n;
        }
        if (!word[n])
            return true;
    }
    return false;
}

static inline bool switch_compat_has_appleid_root(const char *path)
{
    static const char *const roots[] = {
        "/Applications/",
        "/System/Applications/",
        "/private/var/containers/Bundle/Application/",
        "/var/containers/Bundle/Application/",
        "/System/Library/Frameworks/",
        "/System/Library/PrivateFrameworks/",
        "/System/Cryptexes/",
        "/usr/libexec/",
    };
    for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); ++i) {
        const size_t len = strlen(roots[i]);
        if (!strncmp(path, roots[i], len) && path[len] != '\0')
            return true;
    }
    return false;
}

static inline bool switch_compat_appleid_excluded_path(const char *path)
{
    static const char *const excluded_substrings[] = {
        "WebKit.framework/",
        "BlastDoor",
        ".dext/",
        "Security.framework/",
        "CryptoTokenKit.framework/",
        "LocalAuthentication.framework/",
        "UserFS.framework/",
        "UVFSXPCService.framework/",
        "fskit",
        "GSS.framework/",
        "CoreSymbolication.framework/",
        "MobileInstallation.framework/",
        "TCC.framework/",
        "CoreAnalytics.framework/",
        "SwitchHWTest.app/",
    };
    for (size_t i = 0; i < sizeof(excluded_substrings) / sizeof(excluded_substrings[0]); ++i) {
        if (switch_compat_contains_case(path, excluded_substrings[i]))
            return true;
    }

    static const char libexec_prefix[] = "/usr/libexec/";
    const size_t libexec_len = sizeof(libexec_prefix) - 1;
    if (strncmp(path, libexec_prefix, libexec_len))
        return false;

    const char *name = path + libexec_len;
    if (!strncmp(name, "switch-", 7))
        return true;

    static const char *const excluded_libexec[] = {
        "sapd",
        "modern-adi",
        "joyconpaird",
        "SwitchShaderCompiler",
        "amfid",
        "xpcproxy",
        "securityd",
        "secd",
        "trustd",
        "keybagd",
        "sandboxd",
        "driverkitd",
        "fseventsd",
        "fskitd",
        "diskarbitrationd",
        "online-auth-agent",
        "logd",
        "logd_helper",
        "diagnosticd",
        "syslogd",
        "crash_mover",
        "ASPCarryLog",
        "watchdogd",
        "runningboardd",
        "backboardd",
        "UserEventAgent",
        "usermanagerd",
        "containermanagerd",
        "containermanagerd_system",
        "splashboardd",
        "configd",
        "installd",
        "lockdownd",
        "remoted",
        "MobileGestaltHelper",
        "thermalmonitord",
        "powerexceptionsd",
        "powerexperienced",
        "PowerUIAgent",
        "PerfPowerServices",
        "batterytrapd",
        "locationd",
        "ptpd",
        "wifip2pd",
        "nfcd",
        "cameracaptured",
        "audiomxd",
        "audioanalyticsd",
        "audioaccessoryd",
        "bluetoothuserd",
        "aned",
        "aonsensed",
        "videocodecd",
        "mediaparserd",
        "mediaplaybackd",
        "lsd",
        "pkd",
        "nehelper",
        "networkserviceproxy",
        "nsurlsessiond",
        "symptomsd",
        "symptomsd-diag",
        "dasd",
        "coreduetd",
        "duetexpertd",
        "timed",
        "milod",
        "nearbyd",
    };
    for (size_t i = 0; i < sizeof(excluded_libexec) / sizeof(excluded_libexec[0]); ++i) {
        if (!strcmp(name, excluded_libexec[i]))
            return true;
    }
    return false;
}

static inline const char *switch_compat_library_for_path(const char *path, bool location_disabled,
                                                         bool appleid_disabled)
{
    if (!switch_compat_path_clean(path))
        return NULL;
    const size_t pretranslated_len = sizeof(SWITCH_COMPAT_PRETRANSLATED_PREFIX) - 1;
    if (!strncmp(path, SWITCH_COMPAT_PRETRANSLATED_PREFIX, pretranslated_len) && path[pretranslated_len] == '/')
        path += pretranslated_len;
    if (!strcmp(path, "/usr/libexec/locationd"))
        return location_disabled ? NULL : SWITCH_COMPAT_LOCATION_LIBRARY;
    if (appleid_disabled)
        return NULL;
    if (!strcmp(path, "/usr/libexec/mobileactivationd"))
        return SWITCH_COMPAT_APPLEID_AND_ACTIVATION_LIBRARIES;
    if (!switch_compat_has_appleid_root(path) || switch_compat_appleid_excluded_path(path))
        return NULL;
    return SWITCH_COMPAT_APPLEID_LIBRARY;
}

#endif
