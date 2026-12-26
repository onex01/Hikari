#ifndef HIKARI_SETTINGS_H
#define HIKARI_SETTINGS_H

typedef struct { int language, list_posters, hide_spoilers; const char *executable; } Settings;
enum { LANGUAGE_SYSTEM, LANGUAGE_RUSSIAN, LANGUAGE_ENGLISH };
void settings_load(Settings *settings, const char *executable);
int settings_save(const Settings *settings);
const char *ui_string(const Settings *settings, const char *ru, const char *en);
int profile_id_load(const char *executable, const char *token);
void profile_id_save(const char *executable, const char *token, int id);

#endif
