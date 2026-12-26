#ifndef _SYS_TMAP_H
#define _SYS_TMAP_H

#ifdef __cplusplus
extern "C" {
#endif

#define __NEED_size_t
#define __NEED_off_t
#include <bits/alltypes.h>

typedef void (*tmap_slot)(void);

#define TMAP_FAILED ((tmap_slot) -1)

#define TMAP_RESERVE 1
#define TMAP_FIXED   2
#define TMAP_NOWAIT  4
#define TMAP_THREAD  8

tmap_slot tmap(tmap_slot, size_t, int, int, off_t, size_t, void *);
int tunmap(tmap_slot, size_t, int);

#ifdef __cplusplus
}
#endif

#endif
