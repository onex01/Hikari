#include "https.h"
#include "log.h"
#include "psp_net.h"
#include "api.h"
#include "osk.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pspctrl.h>
#include <pspdebug.h>
#include <pspkernel.h>
#include <psputility_netparam.h>

PSP_MODULE_INFO("Hikari", PSP_MODULE_USER, 1, 2);
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_USER);
PSP_MAIN_THREAD_STACK_SIZE_KB(64);
PSP_HEAP_SIZE_KB(12288);

#define HIKARI_VERSION "0.3.1"

static void report(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void report(const char *format, ...)
{
    char message[256];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    pspDebugScreenPrintf("%s\n", message);
    hikari_log("%s", message);
}

static int exit_callback(int arg1, int arg2, void *context)
{
    (void)arg1;
    (void)arg2;
    (void)context;
    sceKernelExitGame();
    return 0;
}

static int exit_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    SceUID callback = sceKernelCreateCallback("Hikari Exit", exit_callback, NULL);
    if (callback >= 0 && sceKernelRegisterExitCallback(callback) >= 0)
        sceKernelSleepThreadCB();
    return 0;
}

/* Never log path, form, response bodies or JSON parser error pointers. */
static cJSON *request_json(const char *stage, const char *path, const char *form)
{
    char *body = malloc(HTTP_BODY_LIMIT + 1);
    if (!body) { report("%s: out of memory", stage); return NULL; }
    HttpResponse response;
    char diagnostic[160];
    int rc = https_api_request(path, form, &response, body, HTTP_BODY_LIMIT,
                               diagnostic, sizeof(diagnostic));
    report("%s: transport %d, HTTP %d", stage, rc, response.status);
    if (rc != 0) report("%s", diagnostic); /* Transport diagnostics contain no request data. */
    cJSON *root = NULL;
    if (rc == 0 && response.status == 200 && response.is_json) {
        body[response.length] = '\0';
        root = api_json_parse(body, response.length);
        if (!root) report("%s: invalid JSON or memory limit", stage);
    }
    secret_clear(body, HTTP_BODY_LIMIT + 1);
    free(body);
    return root;
}

static int check_token(const char *token)
{
    char encoded[TOKEN_CAPACITY * 3], path[TOKEN_CAPACITY * 3 + 64];
    if (url_encode(token, encoded, sizeof(encoded))) return -1;
    snprintf(path, sizeof(path), "/profile/info?token=%s", encoded);
    cJSON *root = request_json("Verify login", path, NULL);
    secret_clear(encoded, sizeof(encoded));
    secret_clear(path, sizeof(path));
    int code = -1;
    int parsed = api_code(root, &code);
    cJSON_Delete(root);
    if (parsed == 0) report("Verify login: API code %d", code);
    return parsed == 0 && code == 0 ? 0 : -1;
}

static int wait_login_choice(void)
{
    report("Press X to sign in with OSK; Circle to cancel.");
    hikari_log_sync();
    SceCtrlData pad;
    do { sceCtrlReadBufferPositive(&pad, 1); } while (pad.Buttons & (PSP_CTRL_CROSS | PSP_CTRL_CIRCLE));
    do { sceCtrlReadBufferPositive(&pad, 1); } while (!(pad.Buttons & (PSP_CTRL_CROSS | PSP_CTRL_CIRCLE)));
    if (pad.Buttons & PSP_CTRL_CIRCLE) return -1;
    do { sceCtrlReadBufferPositive(&pad, 1); } while (pad.Buttons & PSP_CTRL_CROSS);
    return 0;
}

static int sign_in(char token[TOKEN_CAPACITY])
{
    char login[513] = {0}, password[513] = {0};
    char encoded_login[1537] = {0}, encoded_password[1537] = {0}, form[3100] = {0};
    int rc = -1;
    if (wait_login_choice()) return -1;
    report("OSK password input may be visible. Keep screen private.");
    int input = osk_input("Anixart email", login, sizeof(login));
    if (input == 0 && strchr(login, '@') == NULL) {
        report("Enter your Anixart email address.");
        goto done;
    }
    if (input == 0) input = osk_input("Anixart password", password, sizeof(password));
    if (input != 0) {
        report(input == 1 ? "Sign-in cancelled." : "OSK failed or input is empty.");
        goto done;
    }
    if (url_encode(login, encoded_login, sizeof(encoded_login)) ||
        url_encode(password, encoded_password, sizeof(encoded_password))) goto done;
    snprintf(form, sizeof(form), "login=%s&password=%s", encoded_login, encoded_password);
    cJSON *root = request_json("Sign in", "/auth/signIn", form);
    int code;
    if (api_code(root, &code) == 0) report("Sign in: API code %d", code);
    rc = api_login_token(root, token);
    cJSON_Delete(root);
done:
    secret_clear(login, sizeof(login));
    secret_clear(password, sizeof(password));
    secret_clear(encoded_login, sizeof(encoded_login));
    secret_clear(encoded_password, sizeof(encoded_password));
    secret_clear(form, sizeof(form));
    if (rc == 0) rc = check_token(token);
    if (rc) report("Sign-in not completed. No authenticated session.");
    return rc;
}

static int load_catalog(const char *executable, Catalog *catalog)
{
    char token[TOKEN_CAPACITY] = {0};
    static const char *const file_messages[] = {
        "Token file loaded.", "Token file not found.", "Token file read error.",
        "Token file is empty or invalid.", "Cannot determine EBOOT directory."
    };
    int file = token_file_read(executable, token);
    report("%s", file_messages[file]);
    int authenticated = file == TOKEN_FILE_OK && check_token(token) == 0;
    if (!authenticated) {
        if (file == TOKEN_FILE_OK) report("Token rejected or verification unavailable.");
        secret_clear(token, sizeof(token));
        authenticated = sign_in(token) == 0;
    }
    if (!authenticated) { secret_clear(token, sizeof(token)); return -1; }
    report("Login verified.");
    char encoded[TOKEN_CAPACITY * 3], path[TOKEN_CAPACITY * 3 + 64];
    url_encode(token, encoded, sizeof(encoded));
    snprintf(path, sizeof(path), "/discover/hub?token=%s", encoded);
    cJSON *root = request_json("Catalog", path, NULL);
    secret_clear(token, sizeof(token));
    secret_clear(encoded, sizeof(encoded));
    secret_clear(path, sizeof(path));
    int code;
    if (api_code(root, &code) == 0) report("Catalog: API code %d", code);
    int rc = api_catalog(root, catalog);
    cJSON_Delete(root);
    hikari_log("JSON allocation peak: %u bytes (limit %u)",
               (unsigned int)api_json_peak(), JSON_MEMORY_LIMIT);
    if (rc) { report("Catalog unavailable or invalid release arrays."); return -1; }
    hikari_log("Catalog ready: %u releases", (unsigned int)catalog->count);
    hikari_log_sync();
    return 0;
}

static int run_session(const char *executable, Catalog *catalog)
{
    int rc = psp_net_seed();
    if (rc != 0) {
        report("ARK KIRK RNG failed: %d", rc);
        return -1;
    }

    static const char *const ntp_hosts[] = { "0.pool.ntp.org", "1.pool.ntp.org" };
    const char *clock_source = NULL;
    for (size_t i = 0; i < sizeof(ntp_hosts) / sizeof(ntp_hosts[0]); ++i) {
        hikari_log("Trying NTP %s", ntp_hosts[i]);
        rc = psp_net_sync_clock(ntp_hosts[i]);
        if (rc == 0) {
            clock_source = ntp_hosts[i];
            break;
        }
        report("NTP %s failed: 0x%08X", ntp_hosts[i], (unsigned int)rc);
    }
    if (clock_source == NULL) {
        if (psp_net_use_rtc() != 0) {
            report("RTC date invalid. Set date in PSP settings.");
            return -1;
        }
        clock_source = "PSP RTC (NTP unavailable)";
    }

    time_t utc = time(NULL);
    struct tm date;
    if (gmtime_r(&utc, &date) == NULL) {
        report("Could not read TLS clock.");
        return -1;
    }
    report("UTC %04d-%02d-%02d %02d:%02d:%02d",
           date.tm_year + 1900, date.tm_mon + 1, date.tm_mday,
           date.tm_hour, date.tm_min, date.tm_sec);
    report("Clock: %s", clock_source);

    return load_catalog(executable, catalog);
}

static void show_catalog(const Catalog *catalog, int log_status)
{
    size_t selected = 0;
    int details = 0;
    unsigned int previous = PSP_CTRL_CROSS | PSP_CTRL_CIRCLE;
    for (;;) {
        pspDebugScreenClear();
        pspDebugScreenSetTextColor(0xffefcb78);
        pspDebugScreenPrintf("HIKARI " HIKARI_VERSION "  /  %s\n\n", details ? "RELEASE" : "CATALOG");
        pspDebugScreenSetTextColor(0xffffffff);
        if (log_status < 0) pspDebugScreenPrintf("Log I/O error: 0x%08X\n\n", (unsigned int)log_status);
        if (details) {
            const Release *release = &catalog->items[selected];
            pspDebugScreenPrintf("%.48s\n%s\n\nID: %d\nYear: %s\n", release->title,
                                 release->title + strnlen(release->title, 48),
                                 release->id, release->year[0] ? release->year : "--");
            if (release->episodes_total > 0 || release->episodes_released > 0) {
                if (release->episodes_total > 0)
                    pspDebugScreenPrintf("Episodes: %d / %d\n", release->episodes_released, release->episodes_total);
                else
                    pspDebugScreenPrintf("Episodes released: %d\n", release->episodes_released);
            }
            pspDebugScreenPrintf("\nCircle: back\n");
        } else {
            if (!catalog->count) pspDebugScreenPrintf("No releases in supported arrays.\n");
            for (size_t i = 0; i < catalog->count; ++i) {
                const Release *release = &catalog->items[i];
                pspDebugScreenSetTextColor(i == selected ? 0xffefcb78 : 0xffffffff);
                pspDebugScreenPrintf("%c %10d  %.43s\n", i == selected ? '>' : ' ', release->id, release->title);
            }
            pspDebugScreenSetTextColor(0xffffffff);
            pspDebugScreenPrintf("\nUp/Down: select   X: details   Circle: exit\n");
        }

        for (;;) {
            SceCtrlData pad;
            sceCtrlReadBufferPositive(&pad, 1);
            unsigned int pressed = pad.Buttons & ~previous;
            previous = pad.Buttons;
            if (pressed & PSP_CTRL_CIRCLE) {
                if (!details) return;
                details = 0;
                break;
            }
            if (!details && catalog->count) {
                if (pressed & PSP_CTRL_CROSS) details = 1;
                else if (pressed & PSP_CTRL_UP) selected = (selected + catalog->count - 1) % catalog->count;
                else if (pressed & PSP_CTRL_DOWN) selected = (selected + 1) % catalog->count;
                else continue;
                break;
            }
        }
    }
}

int main(int argc, char *argv[])
{
    pspDebugScreenInit();
    api_json_init();
    int log_status = hikari_log_open(argc > 0 ? argv[0] : NULL);
    SceUID thread = sceKernelCreateThread("Hikari Exit", exit_thread, 0x11, 0x1000, 0, NULL);
    if (thread >= 0)
        sceKernelStartThread(thread, 0, NULL);

    report("Hikari " HIKARI_VERSION " - Login and catalog");
    if (log_status != 0)
        report("Could not open hikari.log: 0x%08X", (unsigned int)log_status);
    hikari_log_sync();
    report("Preferred Wi-Fi profile: %d", HIKARI_WIFI_PROFILE);
    Catalog catalog;
    int catalog_status = -1;
    const char *stage;
    int selected_profile;
    int rc = psp_net_start(HIKARI_WIFI_PROFILE, &selected_profile, &stage);
    if (selected_profile != 0)
        report("Selected Wi-Fi profile: %d", selected_profile);
    if (rc < 0) {
        report("%s: 0x%08X", stage, (unsigned int)rc);
        if (selected_profile == 0 && (unsigned int)rc == PSP_NETPARAM_ERROR_BAD_NETCONF)
            report("Create a profile in Network Settings / Infrastructure.");
    } else {
        report("Wi-Fi connected (GOT_IP)");
        catalog_status = run_session(argc > 0 ? argv[0] : NULL, &catalog);
        psp_net_stop();
    }

    hikari_log("Network session finished");
    if (log_status == 0) log_status = hikari_log_close();
    if (catalog_status == 0) {
        show_catalog(&catalog, log_status);
    } else {
        if (log_status < 0)
            pspDebugScreenPrintf("\nLog I/O error: 0x%08X\n", (unsigned int)log_status);
        pspDebugScreenPrintf("\nPress Circle to exit.\n");
        SceCtrlData pad;
        do { sceCtrlReadBufferPositive(&pad, 1); } while (pad.Buttons & PSP_CTRL_CIRCLE);
        do { sceCtrlReadBufferPositive(&pad, 1); } while (!(pad.Buttons & PSP_CTRL_CIRCLE));
    }
    sceKernelExitGame();
    return 0;
}
