#ifndef ILOOK_STREAM_H
#define ILOOK_STREAM_H

#include <stddef.h>

/* One film at a time, given to the player from 127.0.0.1.
 *
 * The portal's address holds the subscriber's key, so the player (and its log) never sees
 * it. Segments are fetched one after another over a single connection, a few ahead of the
 * player, and a connection that breaks goes on from the same byte. */
void stream_init(int buffer_mb);

/* Picks the best quality up to max_lines the glasses can decode. 0 = ready, *id names it;
 * otherwise err says why, for the viewer. */
int stream_open(const char *master, int max_lines, int *id, char *err, size_t cap);
void stream_close(void);
/* path: what follows /play/ */
void stream_serve(int fd, const char *path, const char *range, int head_only);

#endif
