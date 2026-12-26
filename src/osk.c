/* Dialog lifecycle based on YMPSP src/services/osk_input.c, commit
 * 3e474dc118f0386cf8e85481459009a05651351d. See licenses/YMPSP-MIT.txt. */
#include "osk.h"
#include "api.h"
#include "log.h"
#include <pspdisplay.h>
#include <pspgu.h>
#include <psputility.h>
#include <psputility_osk.h>

enum { BUFFER_WIDTH = 512, SCREEN_WIDTH = 480, SCREEN_HEIGHT = 272,
       FRAME_BYTES = BUFFER_WIDTH * SCREEN_HEIGHT * 4 };
static unsigned int __attribute__((aligned(16))) display_list[4096];

static void prepare_dialog_display(void)
{
    sceGuInit();
    sceGuStart(GU_DIRECT, display_list);
    sceGuDrawBuffer(GU_PSM_8888, (void *)0, BUFFER_WIDTH);
    sceGuDispBuffer(SCREEN_WIDTH, SCREEN_HEIGHT, (void *)FRAME_BYTES, BUFFER_WIDTH);
    sceGuOffset(2048 - SCREEN_WIDTH / 2, 2048 - SCREEN_HEIGHT / 2);
    sceGuViewport(2048, 2048, SCREEN_WIDTH, SCREEN_HEIGHT);
    sceGuScissor(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuFinish();
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
}

int osk_input(const char *title, char *output, size_t capacity)
{
    unsigned short text[129] = {0}, empty[1] = {0}, desc[64] = {0};
    SceUtilityOskData data = {0};
    SceUtilityOskParams params = {0};
    output[0] = 0;
    const unsigned char *label = (const unsigned char *)title;
    for (size_t i = 0; i < 63 && *label; ++i) {
        unsigned int cp = utf8_next(&label);
        if (cp <= 0xffff) desc[i] = (unsigned short)cp;
        else {
            if (i == 62) break;
            cp -= 0x10000;
            desc[i++] = (unsigned short)(0xd800 | (cp >> 10));
            desc[i] = (unsigned short)(0xdc00 | (cp & 0x3ff));
        }
    }
    data.language = PSP_UTILITY_OSK_LANGUAGE_DEFAULT;
    data.lines = 1;
    data.unk_24 = 1;
    data.inputtype = PSP_UTILITY_OSK_INPUTTYPE_ALL;
    data.desc = desc;
    data.intext = empty;
    data.outtext = text;
    data.outtextlength = 129;
    data.outtextlimit = 128;
    params.base.size = sizeof(params);
    params.base.language = PSP_SYSTEMPARAM_LANGUAGE_ENGLISH;
    params.base.buttonSwap = 1;
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_LANGUAGE, &params.base.language);
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_BUTTON_SWAP, &params.base.buttonSwap);
    params.base.graphicsThread = 17;
    params.base.accessThread = 19;
    params.base.fontThread = 18;
    params.base.soundThread = 16;
    params.datacount = 1;
    params.data = &data;
    prepare_dialog_display();
    int rc = sceUtilityOskInitStart(&params);
    hikari_log("OSK init: 0x%08X", (unsigned int)rc);
    hikari_log_sync();
    int previous = -1;
    int shutdown = 0;
    int update_error = 0;
    while (rc >= 0) {
        sceGuStart(GU_DIRECT, display_list);
        sceGuClearColor(0xff18100e);
        sceGuClear(GU_COLOR_BUFFER_BIT);
        sceGuFinish();
        sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);

        int status = sceUtilityOskGetStatus();
        if (status != previous) {
            hikari_log("OSK state: %d", status);
            hikari_log_sync();
            previous = status;
        }
        if (status == PSP_UTILITY_DIALOG_NONE) break;
        if (status < 0) { rc = status; break; }
        if (status == PSP_UTILITY_DIALOG_VISIBLE) {
            int result = sceUtilityOskUpdate(1);
            if (result < 0 && !update_error) {
                update_error = result;
                hikari_log("OSK update: 0x%08X", (unsigned int)result);
                hikari_log_sync();
            }
        } else if (status == PSP_UTILITY_DIALOG_QUIT && !shutdown) {
            rc = sceUtilityOskShutdownStart();
            hikari_log("OSK shutdown: 0x%08X", (unsigned int)rc);
            shutdown = rc >= 0;
        }
        sceDisplayWaitVblankStart();
        sceGuSwapBuffers();
    }
    sceGuTerm();
    if (rc < 0) goto done;
    rc = data.result == PSP_UTILITY_OSK_RESULT_CANCELLED ? 1 : -1;
    if (data.result != PSP_UTILITY_OSK_RESULT_CHANGED) goto done;
    size_t pos = 0;
    rc = -1;
    for (size_t i = 0; i < 128 && text[i]; ++i) {
        unsigned int cp = text[i];
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (i + 1 >= 128 || text[i + 1] < 0xDC00 || text[i + 1] > 0xDFFF) goto done;
            cp = 0x10000 + ((cp - 0xD800) << 10) + text[++i] - 0xDC00;
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) goto done;
        size_t bytes = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        if (pos + bytes >= capacity) goto done;
        if (bytes == 1) output[pos++] = (char)cp;
        else {
            output[pos++] = (char)((bytes == 2 ? 0xC0 : bytes == 3 ? 0xE0 : 0xF0) |
                                      (cp >> (6 * (bytes - 1))));
            for (size_t j = bytes - 1; j > 0; --j)
                output[pos++] = (char)(0x80 | ((cp >> (6 * (j - 1))) & 63));
        }
    }
    output[pos] = 0;
    if (pos) rc = 0;
done:
    secret_clear(text, sizeof(text));
    if (rc) secret_clear(output, capacity);
    hikari_log("OSK finished: %d", rc);
    return rc;
}
