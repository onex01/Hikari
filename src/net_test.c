#include "https.h"
#include "log.h"
#include "psp_net.h"
#include "api.h"
#include "catalog_ui.h"
#include "catalog_disk.h"
#include "osk.h"
#include "catalog_shutdown.h"
#include "artwork.h"
#include "diagnostics.h"
#include "power_state.h"
#include <limits.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pspkernel.h>
#include <psputility_netparam.h>

PSP_MODULE_INFO("Hikari", PSP_MODULE_USER, 1, 2);
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_USER);
PSP_MAIN_THREAD_STACK_SIZE_KB(64);
PSP_HEAP_SIZE_KB(12288);

static Settings settings;
static int active_profile_id, disk_cache_quarantined;
static int wifi_profile, wifi_active;
/* Main owns Wi-Fi/TLS during startup; reset before starting any catalog worker. */
static int startup_owner, startup_network_failed;
static int restore_wifi(void);

static int startup_network_ready(void)
{
    if (!startup_owner) return 0;
    if (startup_network_failed || power_state_connect_startup(wifi_active, restore_wifi) < 0) {
        startup_network_failed = 1;
        return -1;
    }
    return 0;
}

static void report(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void report(const char *format, ...)
{
    char message[256];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    hikari_log("%s", message);
}

static int exit_callback(int arg1, int arg2, void *context)
{
    (void)arg1;
    (void)arg2;
    (void)context;
    power_state_request_exit();
    return 0;
}

static int exit_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    SceUID callback = sceKernelCreateCallback("Hikari Exit", exit_callback, NULL);
    power_state_register();
    if (callback < 0 || sceKernelRegisterExitCallback(callback) < 0) {
        hikari_log("System exit callback unavailable");
        if (callback >= 0) sceKernelDeleteCallback(callback);
    }
    /* Keep servicing power notifications even if HOME registration failed. */
    for (;;) sceKernelSleepThreadCB();
    return 0;
}

typedef struct {
    ApiRequest kind;
    const char *path, *form;
    HttpResponse response;
    char *body;
    char diagnostic[160];
    int attempted, transport_rc;
} JsonRequest;

static int request_json_transport(void *context)
{
    JsonRequest *request = context;
    request->attempted = 1;
    request->transport_rc = https_api_request(request->kind, request->path, request->form, &request->response,
                                             request->body, HTTP_BODY_LIMIT, request->diagnostic, sizeof(request->diagnostic));
    /* An authenticated HTTPS status line already establishes a denial. A
       truncated error body must not make startup replay the denied request. */
    return api_http_auth_denied(request->response.status) ? 0 : request->transport_rc;
}

/* Never log path, form, response bodies or JSON parser error pointers. */
static cJSON *request_json(const char *stage, const char *path, const char *form, int quiet, ApiRequest kind,
                           int retry_startup_read, int *http_status)
{
    if (http_status) *http_status = 0;
    void (*message)(const char *, ...) = quiet ? hikari_log : report;
    char *body = malloc(HTTP_BODY_LIMIT + 1);
    if (!body) { message("%s: out of memory", stage); return NULL; }
    diagnostics_sample_heap();
    JsonRequest request = { .kind = kind, .path = path, .form = form, .body = body };
    int rc = startup_owner ? power_state_request_startup(startup_network_ready, request_json_transport,
                                                          &request, retry_startup_read) : request_json_transport(&request);
    if (request.attempted) rc = request.transport_rc;
    message("%s: transport %d, HTTP %d", stage, rc, request.response.status);
    if (http_status) *http_status = request.response.status;
    if (rc != 0 && request.attempted) message("%s", request.diagnostic);
    cJSON *root = NULL;
    if (rc == 0 && request.response.status == 200 && request.response.is_json) {
        body[request.response.length] = '\0';
        root = api_json_parse(body, request.response.length);
        if (!root) message("%s: invalid JSON or memory limit", stage);
    }
    diagnostics_sample_heap();
    secret_clear(body, HTTP_BODY_LIMIT + 1);
    free(body);
    return root;
}

static cJSON *authenticated_request_status(const char *stage, const char *route, const char *token,
                                           const char *body, int quiet, ApiRequest kind, int *http_status)
{
    if (http_status) *http_status = 0;
    char encoded[TOKEN_CAPACITY * 3], path[TOKEN_CAPACITY * 3 + 128];
    if (url_encode(token, encoded, sizeof(encoded))) return NULL;
    int length = snprintf(path, sizeof(path), "%s%ctoken=%s", route, strchr(route, '?') ? '&' : '?', encoded);
    cJSON *root = NULL;
    if (length >= 0 && (size_t)length < sizeof(path))
        root = request_json(stage, path, body, quiet, kind, 1, http_status);
    secret_clear(encoded, sizeof(encoded));
    secret_clear(path, sizeof(path));
    return root;
}

static cJSON *authenticated_request(const char *stage, const char *route, const char *token,
                                    const char *body, int quiet, ApiRequest kind)
{
    return authenticated_request_status(stage, route, token, body, quiet, kind, NULL);
}

static int auth_denied(const cJSON *root, int http_status)
{
    int code = -1;
    api_code(root, &code);
    return api_response_auth_denied(http_status, code);
}

static int check_token(const char *token, Profile *profile)
{
    cJSON *root = authenticated_request("Verify login", "/profile/info", token, NULL, 0, API_READ);
    int code = -1;
    int parsed = api_code(root, &code);
    const cJSON *own = cJSON_GetObjectItemCaseSensitive(root, "is_my_profile");
    int valid = parsed == 0 && code == 0 && (!own || cJSON_IsTrue(own));
    if (valid) api_profile(root, profile);
    cJSON_Delete(root);
    if (parsed == 0) report("Verify login: API code %d", code);
    return valid ? 0 : -1;
}

static ProfileVerification fetch_profile(const char *token, int id, Profile *profile)
{
    char route[64];
    snprintf(route, sizeof(route), "/profile/%d", id);
    int http_status;
    cJSON *root = authenticated_request_status("Profile", route, token, NULL, 1, API_READ, &http_status);
    ProfileVerification verification = api_http_auth_denied(http_status) ? PROFILE_AUTH_REQUIRED :
        api_own_profile(root, id, profile);
    cJSON_Delete(root);
    return verification;
}

static void bind_profile(int confirmed_id)
{
    if (!confirmed_id && active_profile_id > 0) disk_cache_quarantined = 1;
    active_profile_id = confirmed_id;
}

static cJSON *catalog_request(const char *stage, const char *route, const char *token,
                             const char *body, int quiet, ApiRequest kind, int *http_status)
{
    return active_profile_id > 0 ? authenticated_request_status(stage, route, token, body, quiet, kind, http_status) :
        request_json(stage, route, body, quiet, kind, 1, http_status);
}

static int load_discovery(const char *token, Catalog *catalog)
{
    int http_status;
    cJSON *root = catalog_request("Catalog", "/discover/hub", token, NULL, 0, API_READ, &http_status);
    int denied = active_profile_id > 0 && auth_denied(root, http_status);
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
    } else {
        hikari_log("Catalog ready: %u releases", (unsigned int)catalog->count);
        if (active_profile_id > 0) catalog_disk_write(settings.executable, active_profile_id, 0, catalog, sizeof(*catalog));
    }
    hikari_log_sync();
    return denied ? CATALOG_AUTH_REQUIRED : rc;
}

static int sign_in(char token[TOKEN_CAPACITY], Profile *profile)
{
    Profile candidate = { .rating = -1, .watched = -1, .favorites = -1, .counts = {-1, -1, -1, -1, -1} };
    char login[513] = {0}, password[513] = {0};
    char encoded_login[1537] = {0}, encoded_password[1537] = {0}, form[3100] = {0};
    int rc = -1;
    report("OSK password input may be visible. Keep screen private.");
    int input = osk_input(ui_string(&settings, "Логин или почта Anixart", "Anixart login or email"), login, sizeof(login));
    if (input == 0) input = osk_input(ui_string(&settings, "Пароль Anixart", "Anixart password"), password, sizeof(password));
    if (input != 0) {
        report(input == 1 ? "Sign-in cancelled." : "OSK failed or input is empty.");
        goto done;
    }
    if (url_encode(login, encoded_login, sizeof(encoded_login)) ||
        url_encode(password, encoded_password, sizeof(encoded_password))) goto done;
    snprintf(form, sizeof(form), "login=%s&password=%s", encoded_login, encoded_password);
    startup_screen(&settings, "Проверяем вход", "Verifying sign-in", 0, NULL);
    cJSON *root = request_json("Sign in", "/auth/signIn", form, 0, API_FORM, 0, NULL);
    int code;
    if (api_code(root, &code) == 0) report("Sign in: API code %d", code);
    rc = api_login_session(root, token, &candidate);
    cJSON_Delete(root);
done:
    secret_clear(login, sizeof(login));
    secret_clear(password, sizeof(password));
    secret_clear(encoded_login, sizeof(encoded_login));
    secret_clear(encoded_password, sizeof(encoded_password));
    secret_clear(form, sizeof(form));
    if (rc == 0) {
        Profile token_profile = candidate;
        rc = check_token(token, &token_profile);
        /* /profile/info is not required to return an ID. Preserve the account
           from this login response until /profile/<id> confirms ownership. */
        if (candidate.id <= 0) candidate = token_profile;
    }
    if (rc == 0) *profile = candidate;
    if (rc) {
        https_api_close();
        report("Sign-in not completed. No authenticated session.");
    }
    return rc;
}

static int resolve_profile_hint(const char *token)
{
    cJSON *root = authenticated_request("Own login", "/profile/preference/login/info", token, "", 1, API_FORM);
    Profile candidate = {0};
    int rc = api_profile(root, &candidate);
    cJSON_Delete(root);
    if (rc) return 0;
    if (candidate.id > 0) return candidate.id;
    if (!candidate.login[0]) return 0;
    cJSON *query = cJSON_CreateObject();
    char *body = NULL;
    if (query && cJSON_AddStringToObject(query, "query", candidate.login) &&
        cJSON_AddNumberToObject(query, "searchBy", 0)) body = cJSON_PrintUnformatted(query);
    cJSON_Delete(query);
    if (!body) return 0;
    root = authenticated_request("Find own profile", "/search/profiles/0", token, body, 1, API_SEARCH_JSON);
    secret_clear(body, strlen(body));
    cJSON_free(body);
    int id = api_profile_search_id(root, candidate.login);
    cJSON_Delete(root);
    return id;
}

static int load_catalog(const char *executable, Catalog *catalog, char token[TOKEN_CAPACITY], Profile *profile)
{
    static const char *const file_messages[] = {
        "Token file loaded.", "Token file not found.", "Token file read error.",
        "Token file is empty or invalid.", "Cannot determine EBOOT directory."
    };
    bind_profile(0);
    disk_cache_quarantined = 0; /* New login; no personal read until verified. */
    *profile = (Profile){ .rating = -1, .watched = -1, .favorites = -1, .counts = {-1, -1, -1, -1, -1} };
    Profile candidate = *profile;
    int file = token_file_read(executable, token);
    report("%s", file_messages[file]);
    int authenticated = file == TOKEN_FILE_OK && check_token(token, &candidate) == 0;
    if (!authenticated) {
        https_api_close();
        if (file == TOKEN_FILE_OK) report("Token rejected or verification unavailable.");
        secret_clear(token, TOKEN_CAPACITY);
        const char *ru = "Войти в Anixart", *en = "Sign in to Anixart";
        while (!authenticated && !startup_network_failed && startup_screen(&settings, ru, en, 1, startup_network_ready) == 0) {
            secret_clear(token, TOKEN_CAPACITY);
            authenticated = sign_in(token, &candidate) == 0;
            ru = "Вход не подтверждён";
            en = "Sign-in wasn't completed";
        }
        if (authenticated) {
            int saved = token_file_save(executable, token);
            if (saved == 0) {
                report("Session token saved.");
            }
            else report("Could not save session token: %d (current session active)", saved);
        }
    }
    if (!authenticated || startup_network_failed || power_state_exit_requested()) return -1;
    int hint = candidate.id;
    if (hint <= 0) hint = profile_id_load(executable, token);
    if (hint <= 0) hint = resolve_profile_hint(token);
    /* The token response and saved ID are hints, not permission to use personal data. */
    if (hint > 0 && fetch_profile(token, hint, &candidate) == PROFILE_CONFIRMED) {
        *profile = candidate;
        bind_profile(profile->id);
        profile_id_save(executable, token, active_profile_id);
    } else report("Own profile not confirmed; personal data and playback disabled.");
    report("Login verified.");
    startup_screen(&settings, "Загружаем обзор", "Loading discovery", 0, NULL);
    if (active_profile_id > 0 && !disk_cache_quarantined &&
        !catalog_disk_read(executable, active_profile_id, 0, catalog, sizeof(*catalog)) &&
        catalog->count <= CATALOG_LIMIT && !catalog->unavailable) {
        report("Catalog disk cache: %u releases", (unsigned)catalog->count);
        return startup_network_ready();
    }
    if (load_discovery(token, catalog) == CATALOG_AUTH_REQUIRED) {
        bind_profile(0);
        *profile = (Profile){ .rating = -1, .watched = -1, .favorites = -1, .counts = {-1, -1, -1, -1, -1} };
        secret_clear(catalog, sizeof(*catalog));
        load_discovery(token, catalog); /* Anonymous overview, never reuse private cache. */
    }
    return startup_network_ready();
}

#ifdef HIKARI_PROFILE_LIST_DIAGNOSTICS
/* Compare both read-only list routes on the API owner's thread. Never log IDs,
   credentials, routes, release names or response bodies. Not enabled in production. */
static void profile_list_diagnostic(const char *token, enum LibraryList list, int page)
{
    char route[96];
    snprintf(route, sizeof(route), "/profile/list/all/%d/%d?sort=1&filter_announce=0&filter=0", list + 1, page);
    int http_status = 0, code = -1;
    cJSON *root = catalog_request("Bookmarks self diagnostic", route, token, NULL, 1, API_READ, &http_status);
    api_code(root, &code);
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "content");
    if (!items) items = cJSON_GetObjectItemCaseSensitive(root, "releases");
    const cJSON *total = cJSON_GetObjectItemCaseSensitive(root, "total_count");
    hikari_log("Bookmarks self diagnostic: list %d page %d HTTP %d API %d count %d total %d",
               list, page, http_status, code, cJSON_IsArray(items) ? cJSON_GetArraySize(items) : -1,
               cJSON_IsNumber(total) ? total->valueint : -1);
    cJSON_Delete(root);
}
#endif

static int load_page(const char *token, enum LibraryList list, int page, const char *query,
                     Catalog *catalog, int *has_next, int *total)
{
    if ((list <= HISTORY || list == MORE_RECOMMENDED) && active_profile_id <= 0) return -1;
    char route[96];
    char *body = NULL;
    const char *post = NULL;
    ApiRequest kind = API_READ;
    if (list == SEARCH) {
        cJSON *data = cJSON_CreateObject();
        if (data && cJSON_AddStringToObject(data, "query", query) &&
            cJSON_AddNumberToObject(data, "searchBy", 0) && cJSON_AddNumberToObject(data, "page", page))
            body = cJSON_PrintUnformatted(data);
        cJSON_Delete(data);
        if (!body) return -1;
        post = body;
        kind = API_SEARCH_JSON;
        snprintf(route, sizeof(route), "/search/releases/%d", page);
    } else if (list == MORE_RECOMMENDED) {
        snprintf(route, sizeof(route), "/discover/recommendations/%d?previous_page=%d", page, page - 1);
        post = "";
        kind = API_FORM;
    } else if (list == MORE_WATCHING) {
        snprintf(route, sizeof(route), "/discover/watching/%d", page);
        post = "";
        kind = API_FORM;
    } else if (list == MORE_RELEASES) {
        snprintf(route, sizeof(route), "/filter/%d", page);
        post = "{\"sort\":3}";
        kind = API_JSON;
    } else if (list == FAVORITES) {
        snprintf(route, sizeof(route), "/favorite/all/%d?sort=1&filter_announce=0", page);
    } else if (list == HISTORY) {
        snprintf(route, sizeof(route), "/history/%d", page);
    } else {
#ifdef HIKARI_PROFILE_LIST_DIAGNOSTICS
        profile_list_diagnostic(token, list, page);
#endif
        /* Match Anixapp's profileListByProfile using only the confirmed owner. */
        snprintf(route, sizeof(route), "/profile/list/all/%d/%d/%d?sort=1&filter_announce=0&filter=0",
                 active_profile_id, list + 1, page);
    }
    const char *stage = list == SEARCH ? "Search" : list == FAVORITES ? "Favorites" :
                        list == HISTORY ? "History" : list >= MORE_RECOMMENDED ? "Discovery page" : "Bookmarks";
    hikari_log("%s: list %d, page %d", stage, list, page);
    int http_status;
    cJSON *root = catalog_request(stage, route, token, post, 1, kind, &http_status);
    cJSON_free(body);
    int code;
    if (api_code(root, &code) == 0) hikari_log("%s: API code %d", stage, code);
    int denied = active_profile_id > 0 && auth_denied(root, http_status);
    int rc = api_catalog_page(root, catalog, page, has_next, total);
    /* /filter reports the size of this page as total_count, even on later pages. */
    if (rc == 0 && list == MORE_RELEASES) *has_next = catalog->count >= 25;
    cJSON_Delete(root);
    if (rc == 0) hikari_log("%s: %u releases, total=%d, next=%d", stage, (unsigned int)catalog->count, *total, *has_next);
    hikari_log_sync();
    return denied ? CATALOG_AUTH_REQUIRED : rc;
}

#ifdef HIKARI_PROFILE_LIST_DIAGNOSTICS
static void profile_lists_startup_diagnostic(const char *token)
{
    /* Startup still owns API/JSON. Keep the overview and personal disk cache intact. */
    if (!startup_owner || active_profile_id <= 0 || power_state_exit_requested()) return;
    Catalog *probe = calloc(1, sizeof(*probe));
    if (!probe) { hikari_log("Bookmarks startup diagnostic: allocation failed"); return; }
    hikari_log("Bookmarks startup diagnostic: begin");
    for (enum LibraryList list = WATCHING; list <= DROPPED; ++list) {
        if (active_profile_id <= 0 || power_state_exit_requested()) break;
        int next = 0, total = 0;
        int rc = load_page(token, list, 0, NULL, probe, &next, &total);
        if (rc != 0) {
            hikari_log("Bookmarks startup diagnostic: stopped, result %d", rc);
            break;
        }
    }
    secret_clear(probe, sizeof(*probe));
    free(probe);
    hikari_log("Bookmarks startup diagnostic: end");
    hikari_log_sync();
}
#endif

static int load_details(const char *token, int id, ReleaseDetails *details)
{
    /* Release responses include personal list status. Read it freshly instead
       of masking changes made by another client with the disk metadata cache. */
    char route[96];
    snprintf(route, sizeof(route), "/release/%d", id);
    int http_status;
    cJSON *root = catalog_request("Release", route, token, NULL, 1, API_READ, &http_status);
    int denied = active_profile_id > 0 && auth_denied(root, http_status);
    int rc = api_release_details(root, id, details);
    cJSON_Delete(root);
    if (!rc && active_profile_id > 0) catalog_disk_write(settings.executable, active_profile_id, id, details, sizeof(*details));
    return denied ? CATALOG_AUTH_REQUIRED : rc;
}

static int load_comments(const char *token, int id, int page, ReleaseComment *comments, size_t capacity)
{
    char route[96];
    snprintf(route, sizeof(route), "/release/comment/all/%d/%d", id, page);
    int http_status;
    cJSON *root = catalog_request("Comments", route, token, NULL, 1, API_READ, &http_status);
    if (active_profile_id > 0 && auth_denied(root, http_status)) {
        cJSON_Delete(root);
        return CATALOG_AUTH_REQUIRED;
    }
    int result = 0;
    while ((size_t)result < capacity) {
        int rc = api_release_comment(root, (size_t)result, &comments[result]);
        if (rc < 0) { result = -1; break; }
        if (rc == 0) break;
        ++result;
    }
    cJSON_Delete(root);
    return result;
}

static int change_bookmark(const char *token, int id, int old_status, int new_status)
{
    if (active_profile_id <= 0) return -1;
    if (new_status == old_status && new_status >= 0) return 0;
    if (new_status < 0 || new_status > 5 || (new_status == 0 && (old_status < 1 || old_status > 5))) return -1;
    char route[96];
    snprintf(route, sizeof(route), "/profile/list/%s/%d/%d", new_status ? "add" : "delete",
             new_status ? new_status : old_status, id);
    int http_status;
    cJSON *root = authenticated_request_status("Update bookmark", route, token, NULL, 1, API_FORM, &http_status);
    int denied = auth_denied(root, http_status);
    int code;
    int rc = api_code(root, &code) == 0 && code == 0 ? 0 : -1;
    cJSON_Delete(root);
    if (!rc) {
        catalog_disk_forget(settings.executable, id);
        catalog_disk_forget(settings.executable, 0);
    }
    return denied ? CATALOG_AUTH_REQUIRED : rc;
}

static int video_choices(const char *token, Playback *video)
{
    if (active_profile_id <= 0) return -1;
    char path[96];
    const char *array, *key;
    if (video->level == VIDEO_DUB) {
        snprintf(path, sizeof(path), "/episode/%d", video->release);
        array = "types";
        key = "id";
    } else if (video->level == VIDEO_SOURCE) {
        snprintf(path, sizeof(path), "/episode/%d/%d", video->release, video->dub);
        array = "sources";
        key = "id";
    } else {
        snprintf(path, sizeof(path), "/episode/%d/%d/%d?sort=1", video->release, video->dub, video->source);
        array = "episodes";
        key = "position";
    }
    int http_status;
    cJSON *root = authenticated_request_status("Episode list", path, token, NULL, 1, API_READ, &http_status);
    if (auth_denied(root, http_status)) {
        cJSON_Delete(root);
        return CATALOG_AUTH_REQUIRED;
    }
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, array);
    int code, count = 0;
    if (api_code(root, &code) != 0 || code != 0 || !cJSON_IsArray(items)) count = -1;
    else {
        const cJSON *item;
        cJSON_ArrayForEach(item, items) {
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(item, key);
            if (!cJSON_IsNumber(id) || id->valueint < 0 || id->valuedouble != id->valueint) continue;
            const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
            VideoChoice *choice = &video->choices[count++];
            *choice = (VideoChoice){ .id = id->valueint };
            if (video->level == VIDEO_EPISODE) {
                choice->remote_watched = api_episode_watched(item);
                choice->watched = choice->remote_watched == 1;
            }
            if (cJSON_IsString(name) && *name->valuestring) utf8_copy(choice->name, sizeof(choice->name), name->valuestring);
            else snprintf(choice->name, sizeof(choice->name), "#%d", choice->id);
            if (count == VIDEO_CHOICES) break;
        }
    }
    cJSON_Delete(root);
    return count;
}

static int episode_watch(const char *token, const Playback *video, int watched)
{
    if (active_profile_id <= 0 || video->selected < 0 || video->selected >= video->count ||
        video->level != VIDEO_EPISODE || (watched != 0 && watched != 1)) return -1;
    char route[96];
    snprintf(route, sizeof(route), "/episode/%s/%d/%d/%d", watched ? "watch" : "unwatch",
             video->release, video->source, video->choices[video->selected].id);
    int http_status, code;
    cJSON *root = authenticated_request_status("Episode watched", route, token, "", 1, API_FORM, &http_status);
    int denied = auth_denied(root, http_status);
    int rc = api_code(root, &code) == 0 && code == 0 ? 0 : -1;
    cJSON_Delete(root);
    return denied ? CATALOG_AUTH_REQUIRED : rc;
}

static int video_url(const char *token, const Playback *video, char url[VIDEO_URL_SIZE])
{
    if (active_profile_id <= 0) return VIDEO_SOURCE_ERROR;
    char path[96], provider[VIDEO_URL_SIZE];
    snprintf(path, sizeof(path), "/episode/target/%d/%d/%d", video->release, video->source, video->episode);
    int http_status;
    cJSON *root = authenticated_request_status("Episode target", path, token, NULL, 1, API_READ, &http_status);
    if (auth_denied(root, http_status)) {
        cJSON_Delete(root);
        return CATALOG_AUTH_REQUIRED;
    }
    const cJSON *episode = cJSON_GetObjectItemCaseSensitive(root, "episode");
    const cJSON *link = cJSON_GetObjectItemCaseSensitive(episode, "url");
    int code, valid = api_code(root, &code) == 0 && code == 0 && cJSON_IsString(link) && playback_url_valid(link->valuestring);
    if (valid) strcpy(provider, link->valuestring);
    cJSON_Delete(root);
    if (!valid) return VIDEO_SOURCE_ERROR;
    if (!strncmp(provider, "https://anixart.libria.fun/", sizeof("https://anixart.libria.fun/") - 1)) {
        enum { PAGE_LIMIT = 128 * 1024 };
        char *body = malloc(PAGE_LIMIT + 1);
        if (!body) return VIDEO_SOURCE_ERROR;
        HttpResponse response;
        char diagnostic[128];
        int rc = https_libria_page(provider, &response, body, PAGE_LIMIT, diagnostic, sizeof(diagnostic));
        hikari_log("Libria player page: transport %d, HTTP %d, bytes=%u", rc, response.status, (unsigned)response.length);
        if (!rc && response.status == 200) {
            body[response.length] = '\0';
            int resolved = playback_libria_url(body, video->episode, url);
            free(body);
            if (resolved == 0) return VIDEO_OK;
        } else free(body);
        return VIDEO_SOURCE_ERROR;
    }
    if (playback_kodik_embed(provider)) {
        strcpy(url, provider);
        return VIDEO_OK;
    }
    if (!playback_media_url(provider)) return VIDEO_SOURCE_ERROR;
    strcpy(url, provider);
    return VIDEO_OK;
}

static int launch_video(const char *url, const Playback *video, PlaybackStarted started, void *context,
                        PlaybackResult *played)
{
    if (active_profile_id <= 0) return VIDEO_LAUNCH_ERROR;
    https_api_close();
    if (power_state_begin_video() < 0) return VIDEO_LAUNCH_ERROR;
    hikari_log("Video: release=%d episode=%d source=%d player=%d heap=%u free=%u",
               video->release, video->episode, video->source, video->player,
               (unsigned)diagnostics_heap(0).used, (unsigned)sceKernelTotalFreeMemSize());
    int result = playback_launch_native(settings.executable, url, video, started, context, played);
    diagnostics_trace(TRACE_VIDEO, 0x230, result);
    diagnostics_trace(TRACE_VIDEO, 0x231, 0);
    power_state_end_video();
    diagnostics_trace(TRACE_VIDEO, 0x232, 0);
    return result;
}

static HistoryResult record_history(const char *token, int release, int source, int episode)
{
    if (active_profile_id <= 0) return HISTORY_AUTH_REQUIRED;
    char route[96];
    snprintf(route, sizeof(route), "/history/add/%d/%d/%d", release, source, episode);
    int http_status, code = -1;
    /* This mutation uses GET in Anixart. API_FORM disables stale-read replay. */
    cJSON *root = authenticated_request_status("Record history", route, token, NULL, 1, API_FORM, &http_status);
    int parsed = api_code(root, &code);
    cJSON_Delete(root);
    if (!parsed) hikari_log("Record history: API code %d", code);
    else if (api_http_auth_denied(http_status)) hikari_log("Record history: HTTP auth denied (%d)", http_status);
    else hikari_log("Record history: no API code, retry pending");
    HistoryResult result = history_result_from_response(http_status, code);
    if (result != HISTORY_RECORDED) return result;
    /* Anixapp marks the started episode watched as well as adding history.
       Keep the durable outbox item until both idempotent writes succeed. */
    snprintf(route, sizeof(route), "/episode/watch/%d/%d/%d", release, source, episode);
    code = -1;
    root = authenticated_request_status("Record watched episode", route, token, "", 1, API_FORM, &http_status);
    parsed = api_code(root, &code);
    cJSON_Delete(root);
    if (!parsed) hikari_log("Record watched episode: API code %d", code);
    else hikari_log("Record watched episode: retry pending, HTTP %d", http_status);
    return history_result_from_response(http_status, code);
}

static int restore_wifi(void)
{
    diagnostics_trace(TRACE_WIFI, 0x301, 0);
    report("Wi-Fi restore: restarting network");
    diagnostics_trace(TRACE_WIFI, 0x302, 0);
    https_api_close();
    diagnostics_trace(TRACE_WIFI, 0x303, 0);
    if (wifi_active) psp_net_stop();
    diagnostics_trace(TRACE_WIFI, 0x304, 0);
    const char *stage;
    int selected_profile;
    diagnostics_trace(TRACE_WIFI, 0x305, wifi_profile);
    int rc = psp_net_start(wifi_profile, &selected_profile, &stage);
    diagnostics_trace(TRACE_WIFI, 0x306, rc);
    wifi_active = rc >= 0;
    if (selected_profile) wifi_profile = selected_profile;
    if (rc < 0) report("Wi-Fi restore: %s: 0x%08X", stage, (unsigned)rc);
    else report("Wi-Fi restored (GOT_IP), profile %d", wifi_profile);
    if (selected_profile == 0 && (unsigned int)rc == PSP_NETPARAM_ERROR_BAD_NETCONF)
        report("Create a profile in Network Settings / Infrastructure.");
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
    for (size_t i = 0; i < sizeof(ntp_hosts) / sizeof(ntp_hosts[0]) && !power_state_exit_requested(); ++i) {
        hikari_log("Trying NTP %s", ntp_hosts[i]);
        do {
            if (startup_network_ready()) return -1;
            rc = psp_net_sync_clock(ntp_hosts[i]);
        } while (power_state_network_changed() && !power_state_exit_requested());
        if (rc == 0) {
            clock_source = ntp_hosts[i];
            break;
        }
        report("NTP %s failed: 0x%08X", ntp_hosts[i], (unsigned int)rc);
    }
    if (power_state_exit_requested()) return -1;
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
    const char *executable = argc > 0 ? argv[0] : NULL;
    settings_load(&settings, executable);
    api_json_init();
    int log_status = hikari_log_open(executable);
    SceUID thread = sceKernelCreateThread("Hikari Exit", exit_thread, 0x11, 0x1000, 0, NULL);
    if (thread < 0 || sceKernelStartThread(thread, 0, NULL) < 0) {
        if (thread >= 0) sceKernelDeleteThread(thread);
        hikari_log("Power and system exit callback thread unavailable");
    }

    report("Hikari " HIKARI_VERSION " - Login and catalog");
    hikari_log("Sleep trace: %p (%u bytes)", (void *)hikari_sleep_trace,
               (unsigned)sizeof(hikari_sleep_trace));
    if (log_status != 0)
        report("Could not open hikari.log: 0x%08X", (unsigned int)log_status);
    hikari_log_sync();
    report("Preferred Wi-Fi profile: %d", HIKARI_WIFI_PROFILE);
    static Catalog catalog;
    char token[TOKEN_CAPACITY] = {0};
    Profile profile = { .rating = -1, .watched = -1, .favorites = -1, .counts = {-1, -1, -1, -1, -1} };
    int ui_status = -1;
    startup_screen(&settings, "Подключаемся к Wi-Fi", "Connecting to Wi-Fi", 0, NULL);
    startup_owner = 1;
    wifi_profile = HIKARI_WIFI_PROFILE;
    if (!startup_network_ready()) {
        int session = run_session(executable, &catalog, token, &profile);
        while (session == 0 && !power_state_exit_requested()) {
#ifdef HIKARI_PROFILE_LIST_DIAGNOSTICS
            profile_lists_startup_diagnostic(token);
            if (power_state_exit_requested()) break;
#endif
            startup_owner = 0;
            const CatalogActions actions = {
                .discovery = load_discovery, .page = load_page, .details = load_details,
                .comments = load_comments, .bookmark = change_bookmark,
                .profile = fetch_profile, .bind_profile = bind_profile, .video_choices = video_choices,
                .video_url = video_url, .video_launch = launch_video, .restore_wifi = restore_wifi,
                .record_history = record_history, .episode_watch = episode_watch
            };
            if (artwork_start(executable) != 0) hikari_log("Artwork worker unavailable");
            ui_status = catalog_ui_run(&catalog, &profile, HIKARI_VERSION, log_status, token, &settings, &actions);
            artwork_stop();
            https_api_close();
            if (ui_status < 0) report("Could not initialize the UI font.");
            if (ui_status != UI_LOGOUT || power_state_exit_requested()) break;
            catalog_disk_clear(executable);
            secret_clear(token, sizeof(token));
            secret_clear(&catalog, sizeof(catalog));
            active_profile_id = 0;
            profile = (Profile){ .rating = -1, .watched = -1, .favorites = -1, .counts = {-1, -1, -1, -1, -1} };
            ui_status = 0;
            startup_owner = 1;
            session = load_catalog(executable, &catalog, token, &profile);
        }
    }
    https_api_close();
    if (wifi_active) psp_net_stop();

    /* Only startup can leave a utility here without a catalog owner having
       already spent the shutdown budget on it. Never start another GU screen. */
    if (startup_owner && osk_display_owned()) {
        uint64_t drain_start = sceKernelGetSystemTimeWide();
        while (osk_display_owned() && (uint64_t)sceKernelGetSystemTimeWide() - drain_start < SHUTDOWN_BUDGET_US) {
            power_state_poll_wake(1);
            osk_shutdown_poll();
            sceKernelDelayThread(16000);
        }
    }
    secret_clear(token, sizeof(token));
    hikari_log("Network session finished");
    if (log_status == 0) log_status = hikari_log_close();
    if (ui_status != 0 && !power_state_exit_requested()) {
        startup_screen(&settings, "Не удалось открыть сеанс", "Could not open the session", 2, NULL);
    }
    sceKernelExitGame();
    return 0;
}
