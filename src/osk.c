/* Dialog lifecycle based on YMPSP src/services/osk_input.c, commit
 * 3e474dc118f0386cf8e85481459009a05651351d. See licenses/YMPSP-MIT.txt. */
#include "osk.h"
#include "api.h"
#include "log.h"
#include <pspdisplay.h>
#include <psputility.h>
#include <psputility_osk.h>

int osk_input(const char *title, char *output, size_t capacity)
{
    unsigned short text[129] = {0}, empty[1] = {0}, desc[64] = {0};
    SceUtilityOskData data = {0};
    SceUtilityOskParams params = {0};
    output[0] = 0;
    for (size_t i = 0; title[i] && i < 63; ++i) desc[i] = (unsigned char)title[i];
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
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_UNKNOWN, &params.base.buttonSwap);
    params.base.graphicsThread = 17;
    params.base.accessThread = 19;
    params.base.fontThread = 18;
    params.base.soundThread = 16;
    params.datacount = 1;
    params.data = &data;
    int rc = sceUtilityOskInitStart(&params);
    hikari_log("OSK init: %d", rc);
    if (rc < 0) goto done;
    int shutdown = 0, status;
    while ((status = sceUtilityOskGetStatus()) != PSP_UTILITY_DIALOG_NONE) {
        sceDisplayWaitVblankStart();
        if (status == PSP_UTILITY_DIALOG_VISIBLE) sceUtilityOskUpdate(1);
        else if (status == PSP_UTILITY_DIALOG_QUIT && !shutdown) {
            int result = sceUtilityOskShutdownStart();
            hikari_log("OSK shutdown: %d", result);
            if (result >= 0) shutdown = 1;
        }
    }
    rc = 1;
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
