#ifndef ILOOK_UTIL_H
#define ILOOK_UTIL_H

#include <pthread.h>
#include <stddef.h>

long long ms_now(void);                       /* monotonic: the glasses' clock jumps when it is set */
void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_secret(const char *key);             /* never written to the log from now on */
int send_all(int fd, const void *data, size_t len);
int send_text(int fd, int status, const char *type, const char *body, size_t len);

void cond_init(pthread_cond_t *c);
void cond_wait_ms(pthread_cond_t *c, pthread_mutex_t *m, int ms);
int spawn(void *(*fn)(void *), void *arg);    /* detached thread, 0 = started */

#endif
