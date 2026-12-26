#include "https.h"
#include "log.h"
#include "psp_net.h"
#include "api.h"
#include "catalog_ui.h"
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

#define HIKARI_VERSION "dev.2"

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
static cJSON *request_json(const char *stage, const char *path, const char *form, int quiet, int search)
{
    void (*message)(const char *, ...) = quiet ? hikari_log : report;
    char *body = malloc(HTTP_BODY_LIMIT + 1);
    if (!body) { message("%s: out of memory", stage); return NULL; }
    HttpResponse response;
    char diagnostic[160];
    int rc = search ? https_api_search(path, form, &response, body, HTTP_BODY_LIMIT,
                                       diagnostic, sizeof(diagnostic)) :
                      https_api_request(path, form, &response, body, HTTP_BODY_LIMIT,
                                        diagnostic, sizeof(diagnostic));
    message("%s: transport %d, HTTP %d", stage, rc, response.status);
    if (rc != 0) message("%s", diagnostic);
    cJSON *root = NULL;
    if (rc == 0 && response.status == 200 && response.is_json) {
        body[response.length] = '\0';
        root = api_json_parse(body, response.length);
        if (!root) message("%s: invalid JSON or memory limit", stage);
    }
    secret_clear(body, HTTP_BODY_LIMIT + 1);
    free(body);
    return root;
}

static cJSON *authenticated_request(const char *stage, const char *route, const char *token,
                                    const char *body, int quiet, int search)
{
    char encoded[TOKEN_CAPACITY * 3], path[TOKEN_CAPACITY * 3 + 128];
    if (url_encode(token, encoded, sizeof(encoded))) return NULL;
    int length = snprintf(path, sizeof(path), "%s%ctoken=%s", route, strchr(route, '?') ? '&' : '?', encoded);
    cJSON *root = NULL;
    if (length >= 0 && (size_t)length < sizeof(path))
        root = request_json(stage, path, body, quiet, search);
    secret_clear(encoded, sizeof(encoded));
    secret_clear(path, sizeof(path));
    return root;
}

static int check_token(const char *token, Profile *profile)
{
    cJSON *root = authenticated_request("Verify login", "/profile/info", token, NULL, 0, 0);
    int code = -1;
    int parsed = api_code(root, &code);
    if (parsed == 0 && code == 0) api_profile(root, profile);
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

static int sign_in(char token[TOKEN_CAPACITY], Profile *profile)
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
    cJSON *root = request_json("Sign in", "/auth/signIn", form, 0, 0);
    int code;
    if (api_code(root, &code) == 0) report("Sign in: API code %d", code);
    rc = api_login_token(root, token);
    if (rc == 0) api_profile(root, profile);
    cJSON_Delete(root);
done:
    secret_clear(login, sizeof(login));
    secret_clear(password, sizeof(password));
    secret_clear(encoded_login, sizeof(encoded_login));
    secret_clear(encoded_password, sizeof(encoded_password));
    secret_clear(form, sizeof(form));
    if (rc == 0) rc = check_token(token, profile);
    if (rc) report("Sign-in not completed. No authenticated session.");
    return rc;
}

static int load_catalog(const char *executable, Catalog *catalog, char token[TOKEN_CAPACITY], Profile *profile)
{
    static const char *const file_messages[] = {
        "Token file loaded.", "Token file not found.", "Token file read error.",
        "Token file is empty or invalid.", "Cannot determine EBOOT directory."
    };
    int file = token_file_read(executable, token);
    report("%s", file_messages[file]);
    int authenticated = file == TOKEN_FILE_OK && check_token(token, profile) == 0;
    if (!authenticated) {
        if (file == TOKEN_FILE_OK) report("Token rejected or verification unavailable.");
        secret_clear(token, TOKEN_CAPACITY);
        authenticated = sign_in(token, profile) == 0;
        if (authenticated) {
            int saved = token_file_save(executable, token);
            if (saved == 0) report("Session token saved.");
            else report("Could not save session token: %d (current session active)", saved);
        }
    }
    if (!authenticated) return -1;
    report("Login verified.");
    cJSON *root = authenticated_request("Catalog", "/discover/hub", token, NULL, 0, 0);
    int code;
    if (api_code(root, &code) == 0) report("Catalog: API code %d", code);
    int rc = api_catalog(root, catalog);
    cJSON_Delete(root);
    hikari_log("JSON allocation peak: %u bytes (limit %u)",
               (unsigned int)api_json_peak(), JSON_MEMORY_LIMIT);
    if (rc) {
        catalog->count = 0;
        catalog->truncated = 0;
        catalog->unavailable = 1;
        report("Discover is unavailable; other tabs can still be opened.");
    } else hikari_log("Catalog ready: %u releases", (unsigned int)catalog->count);
    hikari_log_sync();
    return 0;
}

static int load_page(const char *token, enum LibraryList list, int page, const char *query,
                     Catalog *catalog, int *has_next, int *total)
{
    char route[96];
    char *body = NULL;
    if (list == SEARCH) {
        cJSON *data = cJSON_CreateObject();
        if (data && cJSON_AddStringToObject(data, "query", query) &&
            cJSON_AddNumberToObject(data, "searchBy", 0) && cJSON_AddNumberToObject(data, "page", page))
            body = cJSON_PrintUnformatted(data);
        cJSON_Delete(data);
        if (!body) return -1;
        snprintf(route, sizeof(route), "/search/releases/%d", page);
    } else if (list == FAVORITES) {
        snprintf(route, sizeof(route), "/favorite/all/%d?sort=1&filter_announce=0", page);
    } else if (list == HISTORY) {
        snprintf(route, sizeof(route), "/history/%d", page);
    } else {
        snprintf(route, sizeof(route), "/profile/list/all/%d/%d?sort=1&filter_announce=0", list + 1, page);
    }
    const char *stage = list == SEARCH ? "Search" : list == FAVORITES ? "Favorites" :
                        list == HISTORY ? "History" : "Bookmarks";
    hikari_log("%s: list %d, page %d", stage, list, page);
    cJSON *root = authenticated_request(stage, route, token, body, 1, list == SEARCH);
    cJSON_free(body);
    int code;
    if (api_code(root, &code) == 0) hikari_log("%s: API code %d", stage, code);
    int rc = api_catalog_page(root, catalog, page, has_next, total);
    cJSON_Delete(root);
    if (rc == 0) hikari_log("%s: %u releases, next=%d", stage, (unsigned int)catalog->count, *has_next);
    hikari_log_sync();
    return rc;
}

static int run_session(const char *executable, Catalog *catalog, char token[TOKEN_CAPACITY], Profile *profile)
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

    return load_catalog(executable, catalog, token, profile);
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
    static Catalog catalog;
    char token[TOKEN_CAPACITY] = {0};
    Profile profile = { .rating = -1, .watched = -1, .favorites = -1, .counts = {-1, -1, -1, -1, -1} };
    int ui_status = -1;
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
        if (run_session(argc > 0 ? argv[0] : NULL, &catalog, token, &profile) == 0) {
            ui_status = catalog_ui_run(&catalog, &profile, HIKARI_VERSION, log_status, token, load_page);
            if (ui_status < 0) report("Could not initialize the UI font.");
        }
        psp_net_stop();
    }

    secret_clear(token, sizeof(token));
    hikari_log("Network session finished");
    if (log_status == 0) log_status = hikari_log_close();
    if (ui_status == 0 && log_status < 0) {
        pspDebugScreenInit();
        ui_status = -1;
    }
    if (ui_status != 0) {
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
