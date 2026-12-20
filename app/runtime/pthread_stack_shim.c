/*
 * Jelly5 — Jellyfin for PS5
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Default pthread stack guard for the app module.
 *
 * The PS5's default stack when pthread_create() receives attr == NULL is only
 * 64 KiB, which overflows inside FFmpeg software decoders (for example HEVC
 * frame_worker_thread -> hevc_v_loop_filter_luma_10) and helper threads that
 * pass NULL attributes. Linked with --wrap=pthread_create so third-party
 * archives (FFmpeg, etc.) get a 1 MiB stack without patching them, while
 * callers that supply explicit pthread_attr_t keep their chosen size.
 */
#include <pthread.h>
#include <stddef.h>

#define JELLY5_DEFAULT_STACK_BYTES (1u << 20)

extern int __real_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                                 void *(*start_routine)(void *), void *arg);

int __wrap_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                          void *(*start_routine)(void *), void *arg)
{
    if (attr != NULL)
        return __real_pthread_create(thread, attr, start_routine, arg);

    pthread_attr_t local;
    if (pthread_attr_init(&local) != 0)
        return __real_pthread_create(thread, NULL, start_routine, arg);
    pthread_attr_setstacksize(&local, JELLY5_DEFAULT_STACK_BYTES);
    int rc = __real_pthread_create(thread, &local, start_routine, arg);
    pthread_attr_destroy(&local);
    return rc;
}
