// Fabricated user names for the demos. Defining getpwuid_r() in the executable
// takes precedence over libc's, so the names of this machine's users never
// end up in a recording.
#pragma once

#include <pwd.h>

#include <cerrno>
#include <cstdio>

extern "C" int getpwuid_r(uid_t uid, struct passwd *pwd, char *buf, size_t len,
                          struct passwd **result)
{
    const char *name = uid == 0 ? "root" : uid == 101 ? "resolver" : uid == 999 ? "postgres"
                     : uid == 1000 ? "alice" : nullptr;
    *result = nullptr;
    if (!name) return 0;
    if (std::snprintf(buf, len, "%s", name) >= static_cast<int>(len)) return ERANGE;
    *pwd = {};
    pwd->pw_name = buf;
    pwd->pw_uid  = uid;
    *result = pwd;
    return 0;
}
