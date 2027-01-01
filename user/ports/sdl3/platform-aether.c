#include "SDL_internal.h"
#include "filesystem/SDL_sysfilesystem.h"
#include "time/SDL_time_c.h"
#include <aether-c.h>
#include <aether/exec.h>
#include <aether/syscall.h>
#include <stdlib.h>
#include <time.h>

Uint64 SDL_GetPerformanceCounter(void) {
    return aether_clock(AETHER_CLOCK_MONOTONIC);
}

Uint64 SDL_GetPerformanceFrequency(void) { return SDL_NS_PER_SECOND; }

void SDL_SYS_DelayNS(Uint64 ns) {
    if (!ns) {
        aether_yield();
        return;
    }
    uint64_t now = SDL_GetPerformanceCounter();
    uint64_t deadline = ns > UINT64_MAX - now ? UINT64_MAX : now + ns;
    const uint32_t word = 0;
    while (aether_futex_wait(&word, 0, deadline) == AETHER_INTERRUPTED) {
    }
}

bool SDL_GetCurrentTime(SDL_Time *time) {
    if (!time)
        return SDL_InvalidParamError("time");
    *time = aether_clock(AETHER_CLOCK_REALTIME);
    return *time >= 0 || SDL_SetError("Cannot read Aether realtime clock");
}

bool SDL_TimeToDateTime(SDL_Time time, SDL_DateTime *date, bool local) {
    if (!date)
        return SDL_InvalidParamError("date");
    int64_t seconds = time / (int64_t)SDL_NS_PER_SECOND;
    int nanos = time % (int64_t)SDL_NS_PER_SECOND;
    if (nanos < 0) {
        --seconds;
        nanos += SDL_NS_PER_SECOND;
    }
    struct tm tm;
    if (!aether_c_utc(seconds, &tm))
        return SDL_SetError("Time out of range");
    *date = (SDL_DateTime){
        tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
        tm.tm_sec,         nanos,         tm.tm_wday, 0};
    return true;
}

void SDL_GetSystemTimeLocalePreferences(SDL_DateFormat *date,
                                        SDL_TimeFormat *time) {
    if (date)
        *date = SDL_DATE_FORMAT_YYYYMMDD;
    if (time)
        *time = SDL_TIME_FORMAT_24HR;
}

char *SDL_SYS_GetBasePath(void) {
    char *path = SDL_strdup(aether_executable_path());
    if (!path)
        return NULL;
    char *slash = SDL_strrchr(path, '/');
    if (!slash) {
        SDL_free(path);
        return SDL_SYS_GetCurrentDirectory();
    }
    slash[1] = 0;
    return path;
}

char *SDL_SYS_GetExeName(void) {
    const char *path = aether_executable_path();
    const char *slash = SDL_strrchr(path, '/');
    return SDL_strdup(slash ? slash + 1 : path);
}

static char *directory(const char *path) {
    if (!path || !*path) {
        SDL_SetError("Directory unavailable");
        return NULL;
    }
    char *result = NULL;
    SDL_asprintf(&result, "%s%s", path,
                 path[SDL_strlen(path) - 1] == '/' ? "" : "/");
    return result;
}

char *SDL_SYS_GetCurrentDirectory(void) {
    const char *cwd = getenv("PWD");
    return directory(cwd ? cwd : "/");
}

char *SDL_SYS_GetUserFolder(SDL_Folder folder) {
    if (folder == SDL_FOLDER_HOME)
        return directory(getenv("HOME"));
    SDL_Unsupported();
    return NULL;
}

char *SDL_SYS_GetPrefPath(const char *org, const char *app) {
    const char *base = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    if (!base && !home) {
        SDL_SetError("No user data directory");
        return NULL;
    }
    char *path = NULL;
    SDL_asprintf(&path, "%s%s/%s%s%s/", base ? base : home,
                 base ? "" : "/.local/share", org ? org : "",
                 org && *org ? "/" : "", app);
    if (path && !SDL_CreateDirectory(path)) {
        SDL_free(path);
        return NULL;
    }
    return path;
}
