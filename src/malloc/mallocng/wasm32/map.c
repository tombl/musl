#define _BSD_SOURCE
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include "../meta.h"

struct free_map {
	struct free_map *next;
	size_t len;
};

/*
 * mallocng normally gets these regions from mmap. wasm instead owns one
 * sbrk-backed arena whose free extents are address-ordered and coalesced.
 * Like mmap, these functions round lengths up to 4096 and may be called with
 * or without mallocng's lock. Theirs is always taken after it.
 */
static struct free_map *free_maps;
static volatile int lock[1];

static void release(void *base, size_t len)
{
	uintptr_t start = (uintptr_t)base;
	uintptr_t end = start + len;
	struct free_map **link = &free_maps;
	struct free_map *previous = 0;
	struct free_map *next;
	struct free_map *map;

	assert(!(start & 4095));
	assert(end >= start);

	while (*link && (uintptr_t)*link < start) {
		previous = *link;
		link = &previous->next;
	}
	next = *link;

	assert(!previous ||
		(uintptr_t)previous + previous->len <= start);
	assert(!next || end <= (uintptr_t)next);

	if (previous && (uintptr_t)previous + previous->len == start) {
		map = previous;
		map->len += len;
	} else {
		map = base;
		map->next = next;
		map->len = len;
		*link = map;
	}

	if (next && (uintptr_t)map + map->len == (uintptr_t)next) {
		map->next = next->next;
		map->len += next->len;
	}
}

/* The program moved the break in the meantime, so this block isn't where it was
 * needed. Keep its whole pages for later. */
static void keep(char *p, size_t len)
{
	size_t pad = -(uintptr_t)p & 4095;

	if (len >= pad + 4096)
		release(p + pad, len - pad & -4096);
}

static void *extend(size_t len)
{
	if (len > INTPTR_MAX - 4095) {
		errno = ENOMEM;
		return (void *)-1;
	}
	for (;;) {
		size_t pad = -(uintptr_t)sbrk(0) & 4095;
		char *p = sbrk((intptr_t)(pad + len));
		if (p == (void *)-1)
			return p;
		if (!((uintptr_t)(p + pad) & 4095))
			return p + pad;
		keep(p, pad + len);
	}
}

void *__malloc_map_alloc(size_t len)
{
	struct free_map **best = 0;

	len += -len & 4095;
	LOCK(lock);
	for (struct free_map **link = &free_maps; *link;
	     link = &(*link)->next) {
		if ((*link)->len < len)
			continue;
		if (!best || (*link)->len < (*best)->len)
			best = link;
	}

	void *result;
	if (!best) {
		/* Fresh wasm linear memory has anonymous mmap's zero-fill semantics. */
		result = extend(len);
		UNLOCK(lock);
		return result;
	}

	struct free_map *map = *best;
	if (map->len == len) {
		*best = map->next;
		result = map;
	} else {
		map->len -= len;
		result = (char *)map + map->len;
	}
	UNLOCK(lock);

	/* mallocng expects mapped groups to start with anonymous mmap's zeroes. */
	memset(result, 0, len);
	return result;
}

void __malloc_map_free(void *base, size_t len)
{
	len += -len & 4095;
	LOCK(lock);
	release(base, len);
	UNLOCK(lock);
}

static int grow(char *end, size_t more)
{
	struct free_map **link = &free_maps;

	while (*link && (char *)*link < end)
		link = &(*link)->next;

	struct free_map *next = *link;
	size_t room = (char *)next == end ? next->len : 0;

	if (room > more) {
		struct free_map rest = { next->next, room - more };
		*link = (void *)(end + more);
		**link = rest;
		return 0;
	}
	if (room < more) {
		char *top = end + room;
		if (more - room > INTPTR_MAX || sbrk(0) != top)
			return -1;
		char *p = sbrk((intptr_t)(more - room));
		if (p == (void *)-1)
			return -1;
		if (p != top) {
			keep(p, more - room);
			return -1;
		}
	}
	if (room)
		*link = next->next;
	return 0;
}

/*
 * mremap without MREMAP_MAYMOVE for realloc. A region can grow into the free
 * extent behind it and past the end of the heap. The new part may be dirty.
 */
void *__malloc_map_resize(void *base, size_t old, size_t len)
{
	int ret = 0;

	old += -old & 4095;
	len += -len & 4095;
	LOCK(lock);
	if (len < old)
		release((char *)base + len, old - len);
	else if (len > old)
		ret = grow((char *)base + old, len - old);
	UNLOCK(lock);
	return ret ? (void *)-1 : base;
}
