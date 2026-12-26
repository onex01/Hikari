#include "playback.h"
#include "tilefinch_media.h"
#include "log.h"

#include <pspkernel.h>
#include <psploadexec_kernel.h>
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
    /* The launcher owns slot selection. For a single-slot install the only
       executable is unambiguous; do not guess when both slots are populated. */
    int slots = 0;
    for (int i = 0; i < 2; ++i) {
        snprintf(path, sizeof(path), "%s/slot-%c/EBOOT.PBP", root, 'a' + i);
        if (regular_file(path)) slots |= 1 << i;
    }
    return slots == 1 ? 'a' : slots == 2 ? 'b' : 0;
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

int playback_launch_tilefinch(const char *executable, const char *url, int network_profile)
{
    char html[TF_HTML_CAPACITY];
    unsigned char index[TF_INDEX_CAPACITY];
    size_t index_size;
    int length = tilefinch_media_document(url, html, index, &index_size);
    if (length < 0) return VIDEO_SOURCE_ERROR;
    static const char *const roots[] = { "ms0:/PSP/GAME/TILEFINCH", "ef0:/PSP/GAME/TILEFINCH" };
    const char *root = NULL;
    int slot = 0;
    for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); ++i) {
        slot = active_slot(roots[i]);
        if (slot) { root = roots[i]; break; }
    }
    if (!root) return VIDEO_PLAYER_MISSING;

    char dir[128], eboot[168], path[168];
    handoff_dir(executable, dir);
    if (!*dir) return VIDEO_CONFIG_ERROR;
    snprintf(path, sizeof(path), "%.*s", (int)(strrchr(dir, '/') - dir), dir);
    sceIoMkdir(path, 0777);
    sceIoMkdir(dir, 0777);
    snprintf(path, sizeof(path), "%s/offline", dir);
    sceIoMkdir(path, 0777);
    clear_handoff(dir);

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
    for (size_t i = 0; i < sizeof(assets) / sizeof(assets[0]); ++i) {
        snprintf(original, sizeof(original), "%s/slot-%c/%s", root, slot, assets[i]);
        snprintf(path, sizeof(path), "%s/%s", dir, assets[i]);
        if ((i < 2 || regular_file(original)) && copy_player_file(original, path) != 0) return VIDEO_CONFIG_ERROR;
    }
    snprintf(eboot, sizeof(eboot), "%s/EBOOT.PBP", dir);

    char config[128];
    int config_length = snprintf(config, sizeof(config), "url=%s\nnetwork_profile=%d\n", TF_STARTUP_URL, network_profile);
    snprintf(path, sizeof(path), "%s/boot.cfg", dir);
    if (write_file(path, config, (size_t)config_length) != 0) return VIDEO_CONFIG_ERROR;
    snprintf(path, sizeof(path), "%s/offline/00000001.article.html", dir);
    if (write_file(path, html, (size_t)length) != 0) return VIDEO_CONFIG_ERROR;
    snprintf(path, sizeof(path), "%s/offline/library.bin", dir);
    if (write_file(path, index, index_size) != 0) { clear_handoff(dir); return VIDEO_CONFIG_ERROR; }

    hikari_log("Video: launching isolated Tilefinch instance");
    hikari_log_sync();
    SceKernelLoadExecVSHParam params = {
        .size = sizeof(params), .args = strlen(eboot) + 1,
        .argp = eboot, .key = "game", .unk5 = 0x10000
    };
    int rc = eboot[0] == 'e' ? sctrlKernelLoadExecVSHEf2(eboot, &params) : sctrlKernelLoadExecVSHMs2(eboot, &params);
    hikari_log("Video: Tilefinch handoff returned 0x%08X", (unsigned int)rc);
    clear_handoff(dir);
    return VIDEO_LAUNCH_ERROR;
}
