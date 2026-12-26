#ifndef HIKARI_LOG_H
#define HIKARI_LOG_H

int hikari_log_open(const char *executable);
void hikari_log_sync(void);
int hikari_log_close(void);
void hikari_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif
