#include "save.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fat.h>
#include <nds.h>

#define SAVE_PATH_CAP 320
#define MAX_CANDIDATES 3

static char s_paths[MAX_CANDIDATES][SAVE_PATH_CAP];
static int s_numPaths;
static int s_curPath;

static bool is_dir(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return false;
    return S_ISDIR(st.st_mode);
}

static bool ensure_dir(const char *path)
{
    if (is_dir(path))
        return true;

    if (mkdir(path, 0777) == 0)
        return true;

    // Some FAT back-ends report an error when the directory already exists;
    // check the filesystem rather than trusting errno alone.
    return is_dir(path);
}

static bool add_candidate(const char *path)
{
    if (path == NULL || path[0] == '\0')
        return false;
    if (strlen(path) >= SAVE_PATH_CAP)
        return false;
    for (int i = 0; i < s_numPaths; i++) {
        if (strcmp(s_paths[i], path) == 0)
            return false;
    }
    if (s_numPaths >= MAX_CANDIDATES)
        return false;
    snprintf(s_paths[s_numPaths], SAVE_PATH_CAP, "%s", path);
    s_numPaths++;
    return true;
}

static void normalise_drive(char *out, size_t cap, const char *drive)
{
    if (drive == NULL || drive[0] == '\0')
        drive = "sd:/";

    snprintf(out, cap, "%s", drive);
    size_t len = strlen(out);
    if (len == 0 || out[len - 1] != '/') {
        if (len + 1 < cap) {
            out[len] = '/';
            out[len + 1] = '\0';
        }
    }
}

bool save_init(Game *g)
{
    s_numPaths = 0;
    s_curPath = 0;

    if (!fatInitDefault()) {
        s_numPaths = 0;
        return false;
    }

    char drive[32];
    normalise_drive(drive, sizeof(drive), fatGetDefaultDrive());

    char path[SAVE_PATH_CAP];

    // Candidate 1: <drive>/data/BlockBlastDS/save.dat
    char dir1[128], dir2[192];
    snprintf(dir1, sizeof(dir1), "%sdata", drive);
    snprintf(dir2, sizeof(dir2), "%s/BlockBlastDS", dir1);
    // Best-effort creation; even if stat/mkdir reports an error (some
    // filesystem wrappers do), still try the canonical path first and let
    // save_write() fall back to the other candidates if it fails.
    ensure_dir(dir1);
    ensure_dir(dir2);
    snprintf(path, sizeof(path), "%s/save.dat", dir2);
    add_candidate(path);

    // Candidate 2: next to the ROM, using the argv[0] helper from libnds.
    char *cwd = fatGetDefaultCwd();
    if (cwd != NULL && cwd[0] != '\0') {
        size_t len = strlen(cwd);
        bool slash = (len > 0 && cwd[len - 1] == '/');
        snprintf(path, sizeof(path), "%s%sblockblast_ds.sav", cwd, slash ? "" : "/");
        add_candidate(path);
    }
    if (cwd != NULL)
        free(cwd);

    // Candidate 3: root of the default drive.
    snprintf(path, sizeof(path), "%sblockblast_ds.sav", drive);
    add_candidate(path);

    if (s_numPaths == 0)
        return false;

    // Try each candidate in order.  A corrupt or missing file simply moves on
    // to the next candidate; game_load() itself falls back to the .bak copy.
    for (int i = 0; i < s_numPaths; i++) {
        if (game_load(g, s_paths[i])) {
            s_curPath = i;
            return true;
        }
    }

    s_curPath = 0;
    return false;
}

bool save_available(void)
{
    return s_numPaths > 0;
}

bool save_write(const Game *g)
{
    if (s_numPaths == 0)
        return false;

    for (int n = 0; n < s_numPaths; n++) {
        int i = (s_curPath + n) % s_numPaths;
        if (game_save(g, s_paths[i])) {
            s_curPath = i;
            return true;
        }
    }
    return false;
}

const char *save_path(void)
{
    if (s_numPaths == 0)
        return "(no FAT filesystem)";
    return s_paths[s_curPath];
}
