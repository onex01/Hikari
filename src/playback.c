#include "playback.h"
#include "tilefinch_media.h"
#include "log.h"

#include <pspkernel.h>
#include <psploadexec_kernel.h>
#include <pspmodulemgr.h>
#include <mbedtls/sha256.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern int sctrlKernelLoadExecVSHMs2(const char *, SceKernelLoadExecVSHParam *);
extern int sctrlKernelLoadExecVSHEf2(const char *, SceKernelLoadExecVSHParam *);

static int regular_file(const char *path)
{
    SceIoStat stat;
    return sceIoGetstat(path, &stat) == 0 && FIO_S_ISREG(stat.st_mode);
}

static int active_slot(const char *root)
{
    char path[112];
    /* Tilefinch TFUSv1 journal: highest valid generation, active slot only. */
    int slots = 0;
    for (int i = 0; i < 2; ++i) {
        snprintf(path, sizeof(path), "%s/slot-%c/EBOOT.PBP", root, 'a' + i);
        if (regular_file(path)) slots |= 1 << i;
    }
    if (slots != 3) return slots == 1 ? 'a' : slots == 2 ? 'b' : 0;
    unsigned char generation[8] = {0};
    int active = 0;
    for (int i = 0; i < 2; ++i) {
        snprintf(path, sizeof(path), "%s/data/update-state.%d", root, i);
        FILE *file = fopen(path, "rb");
        if (!file) continue;
        unsigned char state[174], hash[32];
        int valid = fread(state, 1, sizeof(state), file) == sizeof(state) && fgetc(file) == EOF && !ferror(file);
        fclose(file);
        if (!valid || memcmp(state, "TFUSv1\0\0\0\1", 10) || state[18] < 1 || state[18] > 2 ||
            mbedtls_sha256_ret(state, 142, hash, 0) || memcmp(hash, state + 142, sizeof(hash))) continue;
        if (!active || memcmp(state + 10, generation, sizeof(generation)) > 0) {
            memcpy(generation, state + 10, sizeof(generation));
            active = 'a' + state[18] - 1;
        }
    }
    return active;
}

static int write_file(const char *path, const void *contents, size_t size)
{
    FILE *file = fopen(path, "wb");
    if (!file) return -1;
    int ok = fwrite(contents, 1, size, file) == size;
    if (fclose(file) != 0) ok = 0;
    if (!ok) remove(path);
    return ok ? 0 : -1;
}

static void handoff_dir(const char *executable, char dir[128])
{
    const char *slash = executable ? strrchr(executable, '/') : NULL;
    dir[0] = '\0';
    if (slash && (size_t)(slash - executable) + sizeof("/cache/tilefinch") <= 128)
        snprintf(dir, 128, "%.*s/cache/tilefinch", (int)(slash - executable), executable);
}

static void clear_handoff(const char *dir)
{
    char path[168];
    snprintf(path, sizeof(path), "%s/episode.txt", dir);
    remove(path);
    snprintf(path, sizeof(path), "%s/boot.cfg", dir);
    remove(path);
    snprintf(path, sizeof(path), "%s/offline/00000001.article.html", dir);
    remove(path);
    snprintf(path, sizeof(path), "%s/offline/library.bin", dir);
    remove(path);
    snprintf(path, sizeof(path), "%s/offline/library.bin.bak", dir);
    remove(path);
    snprintf(path, sizeof(path), "%s/offline/library.bin.tmp", dir);
    remove(path);
}

void playback_restore_tilefinch(const char *executable)
{
    char dir[128];
    handoff_dir(executable, dir);
    if (*dir) clear_handoff(dir);
}

static int copy_player_file(const char *source, const char *destination)
{
    SceIoStat original, installed;
    if (sceIoGetstat(source, &original) != 0) return -1;
    /* The installed slot is read-only to Hikari. Reuse a complete local copy. */
    if (sceIoGetstat(destination, &installed) == 0 && original.st_size == installed.st_size &&
        !memcmp(&original.sce_st_mtime, &installed.sce_st_mtime, sizeof(original.sce_st_mtime))) return 0;

    char staged[172];
    if (snprintf(staged, sizeof(staged), "%s.new", destination) >= (int)sizeof(staged)) return -1;
    FILE *in = fopen(source, "rb"), *out = in ? fopen(staged, "wb") : NULL;
    int ok = out != NULL;
    unsigned char buffer[8192];
    if (ok) {
        size_t size;
        while (ok && (size = fread(buffer, 1, sizeof(buffer), in)) > 0) ok = fwrite(buffer, 1, size, out) == size;
        ok = ok && !ferror(in);
        if (fclose(out) != 0) ok = 0;
    }
    if (in) fclose(in);
    if (ok) {
        enum { CHSTAT_MODIFICATION_TIME = 0x20 };
        sceIoChstat(staged, &original, CHSTAT_MODIFICATION_TIME);
        if (rename(staged, destination) == 0) return 0;
        if (remove(destination) == 0 && rename(staged, destination) == 0) return 0;
    }
    remove(staged);
    return -1;
}

static int episode_path(const char *executable, const Playback *video, int profile, int episode, char path[224])
{
    const char *slash = executable ? strrchr(executable, '/') : NULL;
    if (!slash) return -1;
    int length = snprintf(path, 224, "%.*s/progress/%d-%d-%d.txt", (int)(slash - executable), executable,
                          profile, video->release, episode);
    return length > 0 && length < 224 ? 0 : -1;
}

void playback_progress(const char *executable, Playback *video, int profile)
{
    for (int i = 0; i < video->count; ++i) {
        VideoChoice *choice = &video->choices[i];
        choice->seconds = 0;
        choice->watched = 0;
        char path[224], line[64];
        if (episode_path(executable, video, profile, choice->id, path)) continue;
        FILE *file = fopen(path, "r");
        if (!file) continue;
        while (fgets(line, sizeof(line), file)) {
            unsigned seconds;
            int watched, end;
            if (sscanf(line, "%u %d%n", &seconds, &watched, &end) == 2 && line[end] == '\n' &&
                seconds <= 86400 && (watched == 0 || watched == 1)) {
                choice->seconds = seconds;
                choice->watched = watched;
            }
        }
        fclose(file);
    }
}

int playback_toggle(const char *executable, Playback *video, int profile)
{
    VideoChoice *choice = &video->choices[video->selected];
    char path[224];
    if (episode_path(executable, video, profile, choice->id, path)) return -1;
    char *slash = strrchr(path, '/');
    *slash = 0;
    sceIoMkdir(path, 0777);
    *slash = '/';
    FILE *file = fopen(path, "a");
    if (!file) return -1;
    int written = fprintf(file, "%u %d\n", choice->seconds, !choice->watched);
    if (fclose(file) != 0 || written < 0) return -1;
    choice->watched = !choice->watched;
    return 0;
}

int playback_launch_tilefinch(const char *executable, const char *url, int network_profile,
                              const Playback *video, int profile)
{
    char html[TF_HTML_CAPACITY];
    unsigned char index[TF_INDEX_CAPACITY];
    size_t index_size;
    int direct = video->player == PLAYER_TILEFINCH;
    int length = direct ? tilefinch_media_document(url, html, index, &index_size) : 0;
    if (!playback_url_valid(url)) return VIDEO_SOURCE_ERROR;
    if (length < 0) return VIDEO_SOURCE_ERROR;
    char dir[128], eboot[168], path[168];
    handoff_dir(executable, dir);
    if (!*dir) return VIDEO_CONFIG_ERROR;
    snprintf(eboot, sizeof(eboot), "%s/EBOOT.PBP", dir);
    char module[168];
    snprintf(module, sizeof(module), "%s/tilefinch-browser.prx", dir);
    char done[168];
    snprintf(done, sizeof(done), "%s/playback.done", dir);
    snprintf(path, sizeof(path), "%s/hikari-player.txt", dir);
    int custom = regular_file(path) && regular_file(eboot);
    static const char *const roots[] = { "ms0:/PSP/GAME/TILEFINCH", "ef0:/PSP/GAME/TILEFINCH" };
    const char *root = NULL;
    int slot = 0;
    for (size_t i = 0; !custom && i < sizeof(roots) / sizeof(roots[0]); ++i) {
        slot = active_slot(roots[i]);
        if (slot) { root = roots[i]; break; }
    }
    if (!custom && !root) return VIDEO_PLAYER_MISSING;

    snprintf(path, sizeof(path), "%.*s", (int)(strrchr(dir, '/') - dir), dir);
    sceIoMkdir(path, 0777);
    sceIoMkdir(dir, 0777);
    snprintf(path, sizeof(path), "%s/offline", dir);
    sceIoMkdir(path, 0777);
    clear_handoff(dir);
    remove(done);

    /* Standalone Tilefinch reads roots.pem next to EBOOT. Ship no alternative
       trust policy: use the root bundle from the installed player. */
    snprintf(path, sizeof(path), "%s/fonts", dir);
    sceIoMkdir(path, 0777);
    static const char *const assets[] = {
        "EBOOT.PBP", "roots.pem", "fonts/TilefinchSans-Regular.ttf", "fonts/TilefinchSans-Bold.ttf",
        "fonts/DejaVuSans-Latin.ttf", "fonts/DejaVuSans-Bold-Latin.ttf", "fonts/DejaVuSans-Oblique-Latin.ttf",
        "fonts/DejaVuSerif-Latin.ttf", "fonts/DejaVuSerif-Bold-Latin.ttf"
    };
    char original[168];
    for (size_t i = 0; !custom && i < sizeof(assets) / sizeof(assets[0]); ++i) {
        snprintf(original, sizeof(original), "%s/slot-%c/%s", root, slot, assets[i]);
        snprintf(path, sizeof(path), "%s/%s", dir, assets[i]);
        if ((i < 2 || regular_file(original)) && copy_player_file(original, path) != 0) return VIDEO_CONFIG_ERROR;
    }
    char config[768];
    int config_length = snprintf(config, sizeof(config), "url=%s\nnetwork_profile=%d\nexit_to=%s\n",
                                 direct ? TF_STARTUP_URL : url, network_profile,
                                 regular_file(module) ? done : executable);
    if (config_length < 0 || (size_t)config_length >= sizeof(config)) return VIDEO_CONFIG_ERROR;
    snprintf(path, sizeof(path), "%s/boot.cfg", dir);
    if (write_file(path, config, (size_t)config_length) != 0) return VIDEO_CONFIG_ERROR;
    if (direct) {
        snprintf(path, sizeof(path), "%s/offline/00000001.article.html", dir);
        if (write_file(path, html, (size_t)length) != 0) return VIDEO_CONFIG_ERROR;
        snprintf(path, sizeof(path), "%s/offline/library.bin", dir);
        if (write_file(path, index, index_size) != 0) { clear_handoff(dir); return VIDEO_CONFIG_ERROR; }
        if (custom) {
            char progress[224];
            if (episode_path(executable, video, profile, video->episode, progress)) return VIDEO_CONFIG_ERROR;
            char *slash = strrchr(progress, '/');
            *slash = 0;
            sceIoMkdir(progress, 0777);
            *slash = '/';
            int size = snprintf(config, sizeof(config), "%s\n%s\n", progress, url);
            snprintf(path, sizeof(path), "%s/episode.txt", dir);
            if (size < 0 || (size_t)size >= sizeof(config) || write_file(path, config, size)) return VIDEO_CONFIG_ERROR;
        }
    }

    /* The relocatable player runs as a child module. Hikari remains the
       owner of the process, so the catalog, artwork cache and API state stay
       alive while the video is playing. The EBOOT below remains the fallback
       for installations which only have the standalone player. */
    if (regular_file(module)) {
        hikari_log("Video: starting native Tilefinch module");
        hikari_log_sync();
        SceUID loaded = sceKernelLoadModule(module, 0, NULL);
        if (loaded >= 0) {
            int status = -1;
            int started = sceKernelStartModule(loaded, (SceSize)strlen(module) + 1,
                                               module, &status, NULL);
            hikari_log("Video: native Tilefinch module returned start=%d status=%d", started, status);
            if (started >= 0 && status == 0) {
                unsigned waited = 0;
                while (!regular_file(done) && waited++ < 36000) sceKernelDelayThread(100000);
                if (!regular_file(done)) {
                    hikari_log("Video: native Tilefinch did not signal exit");
                    sceKernelStopModule(loaded, 0, NULL, &status, NULL);
                    sceKernelUnloadModule(loaded);
                    clear_handoff(dir);
                    return VIDEO_LAUNCH_ERROR;
                }
                sceKernelStopModule(loaded, 0, NULL, &status, NULL);
                sceKernelUnloadModule(loaded);
                clear_handoff(dir);
                return VIDEO_OK;
            }
            sceKernelUnloadModule(loaded);
        }
        hikari_log("Video: native module unavailable; falling back to EBOOT");
    }

    hikari_log("Video: launching Tilefinch (%s)", custom ? "Hikari player" : "installed slot");
    hikari_log_sync();
    SceKernelLoadExecVSHParam params = {
        .size = sizeof(params), .args = strlen(eboot) + 1,
        .argp = eboot, .key = "game", .unk5 = 0x10000
    };
    int rc = eboot[0] == 'e' ? sctrlKernelLoadExecVSHEf2(eboot, &params) : sctrlKernelLoadExecVSHMs2(eboot, &params);
    hikari_log("Video: Tilefinch handoff returned 0x%08X", (unsigned int)rc);
    SceKernelLoadExecParam fallback = {
        .size = sizeof(fallback), .args = strlen(eboot) + 1, .argp = eboot, .key = "game"
    };
    rc = sceKernelLoadExec(eboot, &fallback);
    hikari_log("Video: standard loader returned 0x%08X", (unsigned int)rc);
    clear_handoff(dir);
    return VIDEO_LAUNCH_ERROR;
}
