/*
 * The dynamic linker, for the WebAssembly tool conventions:
 * https://github.com/WebAssembly/tool-conventions/blob/main/DynamicLinking.md
 *
 * It reads each library's sections, gives it memory and table entries, and
 * decides what every import binds to. The kernel then links the module into
 * every thread. The program's own image is the first object in the search
 * order. In a dynamically linked program that is libc.so, which is also the
 * interpreter; in a static one linked with -rdynamic it is the program.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <unistd.h>
#include "dynlink.h"
#include "libc.h"
#include "pthread_impl.h"
#include "syscall.h"
#include "wasm_code.h"

enum { SEC_CUSTOM, SEC_TYPE, SEC_IMPORT, SEC_FUNCTION, SEC_TABLE, SEC_MEMORY,
	SEC_GLOBAL, SEC_EXPORT, SEC_START, SEC_ELEMENT, SEC_CODE };
enum { FUNC, TABLE, MEMORY, GLOBAL, TAG };
enum { DYLINK_MEM_INFO = 1, DYLINK_NEEDED, DYLINK_EXPORT_INFO,
	DYLINK_IMPORT_INFO, DYLINK_RUNTIME_PATH };
#define SYMBOL_BINDING_WEAK 1
#define SYMBOL_TLS 0x100
/* Stands in for a handle until the thunks have one. */
#define WASM_CODE_THUNK -100

struct reader { const unsigned char *p, *end; int bad; };

struct sym {
	const char *name;
	uint32_t len, hash, next;
	/* A function's index, or a data symbol's address. */
	uint32_t value;
	/* A function's table entry, or 0. */
	uint32_t slot;
	unsigned char kind, tls;
};

struct plan { struct wasm_code_link *links; uint32_t nr_imports, nr_slots, cap; };

struct dso {
	struct dso *next, *global_next;
	char *name;
	const char *shortname;
	dev_t dev;
	ino_t ino;
	int fd, code;
	unsigned char *sections[SEC_CODE], *dylink;
	uint32_t sizes[SEC_CODE], dylink_size;
	uint32_t mem_size, mem_align, table_size, table_base;
	unsigned char *base;
	struct reader import_info;
	struct sym *syms;
	uint32_t nsyms, *buckets, mask;
	struct dso **deps;
	int ndeps;
	uint32_t init_tls, tls_size, tls_align;
	/* The table entries this one fills, after its own elements. */
	struct plan slots;
	uint32_t first_slot;
	char global, placed, linked, constructed, visiting;
};

static struct dso image, *tail = &image, *global_tail = &image;
static uint32_t next_slot;

/*
 * The image's symbols, which the linker writes for -rdynamic. Functions are
 * in the table. Without it, the image exports them, and each thread pays for
 * the exports.
 */
struct image_symbols { struct sym *syms; uint32_t nsyms, *buckets, mask; };
extern hidden weak struct image_symbols __dl_image_symbols;
static pthread_mutex_t lock = { ._m_type = PTHREAD_MUTEX_RECURSIVE };

/* The file the program's image came from; the interpreter sets it. */
hidden const char *__dl_image_path;

static uint32_t leb(struct reader *r)
{
	uint32_t v = 0;
	for (int shift = 0; shift < 35; shift += 7) {
		if (r->p == r->end) break;
		unsigned char b = *r->p++;
		v |= (uint32_t)(b & 0x7f) << shift;
		if (!(b & 0x80)) return v;
	}
	r->bad = 1;
	return 0;
}

static int32_t sleb(struct reader *r)
{
	uint32_t v = 0;
	for (int shift = 0; shift < 35; ) {
		if (r->p == r->end) break;
		unsigned char b = *r->p++;
		v |= (uint32_t)(b & 0x7f) << shift;
		shift += 7;
		if (!(b & 0x80)) {
			if (shift < 32 && (b & 0x40)) v |= -1U << shift;
			return v;
		}
	}
	r->bad = 1;
	return 0;
}

static const char *str(struct reader *r, uint32_t *len)
{
	const char *s;
	*len = leb(r);
	s = (const char *)r->p;
	if (*len > r->end - r->p) { r->bad = 1; *len = 0; return ""; }
	r->p += *len;
	return s;
}

static struct reader section(struct dso *p, int id)
{
	return (struct reader){ p->sections[id], p->sections[id] + p->sizes[id] };
}

static int is(const char *s, uint32_t len, const char *lit)
{
	return len == strlen(lit) && !memcmp(s, lit, len);
}

static uint32_t hash(const char *s, uint32_t len)
{
	uint32_t h = 5381;
	while (len--) h = h * 33 + (unsigned char)*s++;
	return h;
}

static struct sym *find_in(struct dso *p, const char *s, uint32_t len, uint32_t h)
{
	if (!p->nsyms) return 0;
	for (uint32_t i = p->buckets[h & p->mask]; i; i = p->syms[i-1].next) {
		struct sym *sym = &p->syms[i-1];
		if (sym->hash == h && sym->len == len && !memcmp(sym->name, s, len))
			return sym;
	}
	return 0;
}

static struct sym *own(struct dso *p, const char *s)
{
	uint32_t len = strlen(s);
	return find_in(p, s, len, hash(s, len));
}

/* Searches the image, the global objects, then self and what it needs. */
static struct sym *find(struct dso *self, const char *s, uint32_t len, struct dso **where)
{
	uint32_t h = hash(s, len);
	struct sym *sym;
	for (struct dso *p = &image; p; p = p->global_next)
		if ((sym = find_in(p, s, len, h))) return *where = p, sym;
	if (!self) return 0;
	if ((sym = find_in(self, s, len, h))) return *where = self, sym;
	for (int i = 0; i < self->ndeps; i++)
		if ((sym = find_in(self->deps[i], s, len, h)))
			return *where = self->deps[i], sym;
	return 0;
}

/* Reads every section before the code. */
static int read_sections(struct dso *p)
{
	unsigned char head[16];
	off_t pos = 8;
	if (pread(p->fd, head, 8, 0) != 8 || memcmp(head, "\0asm\1\0\0", 8)) return -1;
	for (;;) {
		ssize_t n = pread(p->fd, head, sizeof head, pos);
		if (n < 2) return n ? -1 : 0;
		struct reader r = { head, head + n };
		int id = *r.p++;
		uint32_t size = leb(&r);
		if (r.bad) return -1;
		pos += r.p - head;
		if (id == SEC_CODE) return 0;
		if (id == SEC_TYPE || id == SEC_IMPORT || id == SEC_TABLE || id == SEC_GLOBAL ||
		    id == SEC_EXPORT || id == SEC_ELEMENT ||
		    (id == SEC_CUSTOM && !p->dylink && p != &image)) {
			unsigned char *buf = malloc(size + 1);
			if (!buf || pread(p->fd, buf, size, pos) != size) return -1;
			if (id == SEC_CUSTOM) p->dylink = buf, p->dylink_size = size;
			else p->sections[id] = buf, p->sizes[id] = size;
		}
		pos += size;
	}
}

static void skip_limits(struct reader *r)
{
	int flags = leb(r);
	leb(r);
	if (flags & 1) leb(r);
}

/* Reads the next import, and the type of a function. */
static int read_import(struct reader *r, const char **space, uint32_t *slen,
	const char **name, uint32_t *len, uint32_t *type)
{
	*space = str(r, slen);
	*name = str(r, len);
	int kind = leb(r);
	switch (kind) {
	case FUNC: *type = leb(r); break;
	case TABLE: leb(r); skip_limits(r); break;
	case MEMORY: skip_limits(r); break;
	case GLOBAL: leb(r); leb(r); break;
	case TAG: leb(r); leb(r); break;
	default: r->bad = 1;
	}
	return kind;
}

static int read_symbols(struct dso *p)
{
	const char *s, *t;
	uint32_t len, tlen, n, nglobals = 0, first = 0, *globals = 0;
	uint32_t type;
	struct reader r = section(p, SEC_IMPORT);

	if (p->sections[SEC_IMPORT]) for (n = leb(&r); n && !r.bad; n--)
		first += read_import(&r, &t, &tlen, &s, &len, &type) == GLOBAL;
	if (r.bad) return -1;

	/* Only constants, and so data symbols, matter here. */
	if (p->sections[SEC_GLOBAL]) {
		r = section(p, SEC_GLOBAL);
		nglobals = leb(&r);
		if (nglobals > p->sizes[SEC_GLOBAL] || !(globals = calloc(nglobals + 1, 4))) return -1;
		for (n = 0; n < nglobals && !r.bad; n++) {
			leb(&r); leb(&r);
			if (leb(&r) == 0x41) globals[n] = sleb(&r);
			while (r.p < r.end && *r.p++ != 0x0b);
		}
	}
	if (!p->sections[SEC_EXPORT]) return -1;
	r = section(p, SEC_EXPORT);
	p->nsyms = leb(&r);
	if (p->nsyms > p->sizes[SEC_EXPORT]) return -1;
	for (p->mask = 15; p->mask < p->nsyms; p->mask = p->mask * 2 + 1);
	p->syms = calloc(p->nsyms + 1, sizeof *p->syms);
	p->buckets = calloc(p->mask + 1, sizeof *p->buckets);
	if (!p->syms || !p->buckets) return -1;
	for (n = 0; n < p->nsyms && !r.bad; n++) {
		struct sym *sym = &p->syms[n];
		sym->name = str(&r, &sym->len);
		sym->kind = leb(&r);
		sym->value = leb(&r);
		if (sym->kind == GLOBAL && sym->value >= first && sym->value - first < nglobals)
			sym->value = globals[sym->value - first];
		sym->hash = hash(sym->name, sym->len);
		sym->next = p->buckets[sym->hash & p->mask];
		p->buckets[sym->hash & p->mask] = n + 1;
	}
	free(globals);
	return r.bad ? -1 : 0;
}

static int init_image(void)
{
	if (image.name) return 0;
	if (&__dl_image_symbols) {
		image.syms = __dl_image_symbols.syms;
		image.nsyms = __dl_image_symbols.nsyms;
		image.buckets = __dl_image_symbols.buckets;
		image.mask = __dl_image_symbols.mask;
		__asm__(".tabletype __indirect_function_table, funcref\n"
			"table.size __indirect_function_table\n"
			"local.set %0" : "=r"(next_slot));
		goto done;
	}
	const char *path = __dl_image_path ? __dl_image_path : "/proc/self/exe";
	image.fd = open(path, O_RDONLY | O_CLOEXEC);
	if (image.fd < 0 && (path = (char *)getauxval(AT_EXECFN)))
		image.fd = open(path, O_RDONLY | O_CLOEXEC);
	if (image.fd < 0 || read_sections(&image) || read_symbols(&image)) goto bad;
	close(image.fd);

	struct reader r = section(&image, SEC_TABLE);
	leb(&r); leb(&r); leb(&r);
	next_slot = leb(&r);
	if (!image.sections[SEC_TABLE] || r.bad) goto bad;

	/*
	 * A function whose address the image takes has a table entry already,
	 * and has to keep it: function pointers compare equal everywhere.
	 */
	uint32_t *slots = 0, nslots = 0;
	r = section(&image, SEC_ELEMENT);
	for (uint32_t n = image.sections[SEC_ELEMENT] ? leb(&r) : 0; n && !r.bad; n--) {
		if (leb(&r) != 0 || leb(&r) != 0x41) break;
		uint32_t slot = sleb(&r);
		leb(&r);
		for (uint32_t count = leb(&r); count && !r.bad; count--, slot++) {
			uint32_t f = leb(&r);
			if (f >= nslots) {
				uint32_t *more = realloc(slots, (f + 256) * 4);
				if (!more) goto bad;
				memset(more + nslots, 0, (f + 256 - nslots) * 4);
				slots = more;
				nslots = f + 256;
			}
			slots[f] = slot;
		}
	}
	for (uint32_t i = 0; i < image.nsyms; i++)
		if (image.syms[i].kind == FUNC && image.syms[i].value < nslots)
			image.syms[i].slot = slots[image.syms[i].value];
	free(slots);
done:
	image.name = "";
	image.shortname = "libc.so";
	image.global = image.placed = image.linked = image.constructed = 1;
	return 0;
bad:
	__dl_seterr("This program was not linked to load libraries (use -rdynamic)");
	return -1;
}

static int read_dylink(struct dso *p, struct reader *needed)
{
	uint32_t len;
	struct reader r = { p->dylink, p->dylink + p->dylink_size };
	const char *s = p->dylink ? str(&r, &len) : 0;
	if (!s || !is(s, len, "dylink.0")) return -1;
	while (r.p < r.end && !r.bad) {
		int id = *r.p++;
		len = leb(&r);
		if (r.bad || len > r.end - r.p) return -1;
		struct reader sub = { r.p, r.p + len };
		r.p += len;
		if (id == DYLINK_MEM_INFO) {
			p->mem_size = leb(&sub);
			p->mem_align = 1U << (leb(&sub) & 31);
			p->table_size = leb(&sub);
		} else if (id == DYLINK_NEEDED) {
			*needed = sub;
		} else if (id == DYLINK_IMPORT_INFO) {
			p->import_info = sub;
		} else if (id == DYLINK_EXPORT_INFO) {
			for (uint32_t n = leb(&sub); n && !sub.bad; n--) {
				s = str(&sub, &len);
				struct sym *sym = find_in(p, s, len, hash(s, len));
				if (leb(&sub) & SYMBOL_TLS && sym) sym->tls = 1;
			}
		}
	}
	return r.bad ? -1 : 0;
}

static int open_library(const char *name, char *buf)
{
	if (strchr(name, '/')) {
		snprintf(buf, PATH_MAX, "%s", name);
		return open(name, O_RDONLY | O_CLOEXEC);
	}
	const char *paths[] = { libc.secure ? 0 : getenv("LD_LIBRARY_PATH"),
		"/lib:/usr/local/lib:/usr/lib" };
	for (int i = 0; i < 2; i++) for (const char *s = paths[i]; s && *s; ) {
		int len = strcspn(s, ":");
		if (snprintf(buf, PATH_MAX, "%.*s/%s", len, s, name) < PATH_MAX) {
			int fd = open(buf, O_RDONLY | O_CLOEXEC);
			if (fd >= 0) return fd;
		}
		s += len + !!s[len];
	}
	errno = ENOENT;
	return -1;
}

static int add_dep(struct dso *p, struct dso *dep)
{
	for (int i = 0; i < p->ndeps; i++) if (p->deps[i] == dep) return 0;
	struct dso **deps = realloc(p->deps, (p->ndeps + 1) * sizeof *deps);
	if (!deps) return -1;
	p->deps = deps;
	deps[p->ndeps++] = dep;
	return 0;
}

/* Reads a library and those it needs, without linking any. */
static struct dso *load(const char *name, int fd)
{
	char path[PATH_MAX], dep[NAME_MAX + 1];
	struct reader needed = {0};
	struct stat st;
	struct dso *p;

	/* libc is the image, whatever name it goes by. */
	if (fd < 0 && !strcmp(name, "libc.so")) return &image;
	if (fd < 0 && !strchr(name, '/'))
		for (p = &image; p; p = p->next)
			if (!strcmp(p->shortname, name)) return p;
	if (fd < 0) fd = open_library(name, path);
	else snprintf(path, sizeof path, "%s", name);
	if (fd < 0 || fstat(fd, &st)) {
		__dl_seterr("Error loading shared library %s: %m", name);
		if (fd >= 0) close(fd);
		return 0;
	}
	for (p = image.next; p; p = p->next)
		if (p->dev == st.st_dev && p->ino == st.st_ino) return close(fd), p;

	p = calloc(1, sizeof *p);
	if (!p || !(p->name = strdup(path))) goto bad;
	p->shortname = strrchr(p->name, '/');
	p->shortname = p->shortname ? p->shortname + 1 : p->name;
	p->dev = st.st_dev;
	p->ino = st.st_ino;
	p->fd = fd;
	if (read_sections(p) || read_symbols(p) || read_dylink(p, &needed)) {
		__dl_seterr("%s: not a shared library", path);
		goto bad;
	}
	tail = tail->next = p;
	for (uint32_t n = needed.p ? leb(&needed) : 0; n && !needed.bad; n--) {
		uint32_t len;
		const char *s = str(&needed, &len);
		if (len > NAME_MAX) continue;
		memcpy(dep, s, len);
		dep[len] = 0;
		struct dso *d = load(dep, -1);
		if (!d || add_dep(p, d)) return 0;
	}
	/* A library sees what the ones it needs were linked with, too. */
	for (int i = 0; i < p->ndeps; i++)
		for (int j = 0; j < p->deps[i]->ndeps; j++)
			if (add_dep(p, p->deps[i]->deps[j])) return 0;
	return p;
bad:
	close(fd);
	return 0;
}

static int push(struct plan *plan, int from, uint32_t value)
{
	uint32_t n = plan->nr_imports + plan->nr_slots;
	if (n == plan->cap) {
		plan->cap = plan->cap * 2 + 64;
		void *more = realloc(plan->links, plan->cap * sizeof *plan->links);
		if (!more) return -1;
		plan->links = more;
	}
	plan->links[n] = (struct wasm_code_link){ from, value };
	return 0;
}

static int code_load(struct dso *p, struct plan *plan, uint32_t first_slot)
{
	static const unsigned char empty[] = "\0asm\1\0\0";
	struct wasm_code_load args = {
		.fd = p ? p->fd : -1,
		.code = p ? 0 : (uintptr_t)empty,
		.size = p ? 0 : 8,
		.links = (uintptr_t)plan->links,
		.nr_imports = plan->nr_imports,
		.nr_slots = plan->nr_slots,
		.first_slot = first_slot,
		.table_base = p ? p->table_base : first_slot,
		.table_size = plan->nr_slots + (p ? p->table_size : 0),
	};
	return __syscall(SYS_wasm_code_load, &args, sizeof args);
}

/* Gives a function of the image a table entry in every thread. */
static int give_slot(struct sym *sym)
{
	struct plan plan = {0};
	int ret = push(&plan, 0, sym - image.syms);
	plan.nr_slots = 1;
	if (!ret) ret = code_load(0, &plan, next_slot);
	free(plan.links);
	if (ret < 0) return -1;
	sym->slot = next_slot++;
	return 0;
}

static void call(uint32_t slot)
{
	((void (*)(void))(uintptr_t)slot)();
}

/* Thread-local storage of a library, for threads that already run. */
struct tls_blocks { struct dso *p; unsigned char *mem; volatile int next; pthread_t self; };

static void init_tls_in_thread(void *arg)
{
	struct tls_blocks *b = arg;
	if (__pthread_self() == b->self) return;
	int i = a_fetch_add(&b->next, 1);
	((void (*)(void *))(uintptr_t)b->p->init_tls)(b->mem + i * b->p->tls_size);
}

static int init_tls_in_threads(struct dso *p)
{
	struct tls_blocks b = { .p = p, .self = __pthread_self() };
	if (!p->tls_size || !libc.threads_minus_1) return 0;
	/* As many as there can be: a thread needs the loader lock to add one. */
	int n = libc.threads_minus_1 + 1;
	b.mem = aligned_alloc(p->tls_align, n * (size_t)p->tls_size);
	if (!b.mem) return -1;
	__synccall(init_tls_in_thread, &b);
	return 0;
}

/* pthread_create.c calls this in each new thread. */
void __dl_thread_init(void)
{
	for (struct dso *p = image.next; p; p = p->next) {
		if (!p->linked || !p->tls_size) continue;
		void *mem = aligned_alloc(p->tls_align, p->tls_size);
		if (!mem) a_crash();
		((void (*)(void *))(uintptr_t)p->init_tls)(mem);
	}
}

static int is_weak(struct dso *p, const char *s, uint32_t len)
{
	struct reader r = p->import_info;
	for (uint32_t n = r.p ? leb(&r) : 0; n && !r.bad; n--) {
		uint32_t tlen;
		str(&r, &tlen);
		const char *t = str(&r, &tlen);
		if (leb(&r) & SYMBOL_BINDING_WEAK && tlen == len && !memcmp(s, t, len)) return 1;
	}
	return 0;
}

/*
 * A library can import a function that has no instance yet: its own, when
 * another library could have replaced it, or that of a library it is in a
 * cycle with. It calls those through the table, where they already have an
 * entry. These thunks are the procedure linkage table, in a module of its own.
 */
struct thunks { uint32_t n, cap; struct { uint32_t type, slot; } *v; };

static int add_thunk(struct thunks *t, uint32_t type, uint32_t slot)
{
	if (t->n == t->cap) {
		t->cap = t->cap * 2 + 16;
		void *more = realloc(t->v, t->cap * sizeof *t->v);
		if (!more) return -1;
		t->v = more;
	}
	t->v[t->n].type = type;
	t->v[t->n++].slot = slot;
	return 0;
}

static unsigned char *put(unsigned char *b, uint32_t v)
{
	/* Always five bytes, so that sizes are known before their contents. */
	for (int i = 0; i < 4; i++, v >>= 7) *b++ = v | 0x80;
	*b++ = v;
	return b;
}

static unsigned char *begin(unsigned char *b, int id)
{
	*b++ = id;
	return b + 5;
}

static void end(unsigned char *start, unsigned char *b)
{
	put(start - 5, b - start);
}

static int load_thunks(struct dso *p, struct thunks *t)
{
	static const char table[] = "\1\3env\5table\1\x70\0";
	struct reader r = section(p, SEC_TYPE);
	uint32_t ntypes = leb(&r), *params = calloc(ntypes + 1, 4), total = 0;
	unsigned char *buf = 0, *b, *s, *f;
	struct plan plan = {0};
	int ret = -ENOMEM;

	if (!params) return ret;
	for (uint32_t i = 0; i < ntypes && !r.bad; i++) {
		if (leb(&r) != 0x60) { ret = -ENOEXEC; goto out; }
		params[i] = leb(&r);
		r.p += params[i];
		uint32_t results = leb(&r);
		r.p += results;
	}
	for (uint32_t i = 0; i < t->n; i++) total += 48 + 6 * params[t->v[i].type];
	b = buf = malloc(128 + p->sizes[SEC_TYPE] + total);
	if (!buf || push(&plan, WASM_CODE_PROCESS, 0)) goto out;
	plan.nr_imports = 1;

	memcpy(b, "\0asm\1\0\0", 8);
	s = b = begin(b + 8, SEC_TYPE);
	memcpy(b, p->sections[SEC_TYPE], p->sizes[SEC_TYPE]);
	end(s, b += p->sizes[SEC_TYPE]);
	s = b = begin(b, SEC_IMPORT);
	memcpy(b, table, sizeof table);
	end(s, b += sizeof table);
	s = b = begin(b, SEC_FUNCTION);
	b = put(b, t->n);
	for (uint32_t i = 0; i < t->n; i++) b = put(b, t->v[i].type);
	end(s, b);
	s = b = begin(b, SEC_EXPORT);
	b = put(b, t->n);
	for (uint32_t i = 0; i < t->n; i++) {
		int len = sprintf((char *)b + 1, "%u", i);
		*b = len;
		b += 1 + len;
		*b++ = FUNC;
		b = put(b, i);
	}
	end(s, b);
	s = b = begin(b, SEC_CODE);
	b = put(b, t->n);
	for (uint32_t i = 0; i < t->n; i++) {
		f = b += 5;
		*b++ = 0;
		for (uint32_t j = 0; j < params[t->v[i].type]; j++) {
			*b++ = 0x20;
			b = put(b, j);
		}
		*b++ = 0x41;
		b = put(b, t->v[i].slot);
		*b++ = 0x11;
		b = put(b, t->v[i].type);
		*b++ = 0;
		*b++ = 0x0b;
		end(f, b);
	}
	end(s, b);
	struct wasm_code_load args = {
		.fd = -1,
		.code = (uintptr_t)buf,
		.size = b - buf,
		.links = (uintptr_t)plan.links,
		.nr_imports = 1,
	};
	ret = __syscall(SYS_wasm_code_load, &args, sizeof args);
out:
	free(plan.links);
	free(params);
	free(buf);
	return ret;
}

/*
 * Gives a library and those it needs their memory and table entries, so that
 * the address of everything is known before anything is linked.
 */
static int place(struct dso *p)
{
	const char *space, *s;
	uint32_t slen, len, i, type;
	struct sym *sym;
	struct dso *q;

	if (p->placed) return 0;
	p->placed = 1;
	for (i = 0; i < p->ndeps; i++) if (place(p->deps[i])) return -1;

	if (p->mem_size) {
		size_t align = p->mem_align < 16 ? 16 : p->mem_align;
		p->base = aligned_alloc(align, (p->mem_size + align - 1) & -align);
		if (!p->base) goto nomem;
		memset(p->base, 0, p->mem_size);
	}

	/* The module's own elements, its functions, then the image's it points to. */
	p->table_base = next_slot;
	uint32_t slot = p->first_slot = next_slot + p->table_size;
	for (i = 0; i < p->nsyms; i++) {
		sym = &p->syms[i];
		if (sym->kind == FUNC) {
			sym->slot = slot++;
			if (push(&p->slots, WASM_CODE_SELF, i)) goto nomem;
			p->slots.nr_slots++;
		} else if (sym->kind == GLOBAL && !sym->tls) {
			if (is(sym->name, sym->len, "__tls_size")) p->tls_size = sym->value;
			else if (is(sym->name, sym->len, "__tls_align")) p->tls_align = sym->value;
			else sym->value += (uintptr_t)p->base;
		}
	}
	if ((sym = own(p, "__wasm_init_tls"))) p->init_tls = sym->slot;
	if (p->tls_align < 16) p->tls_align = 16;
	p->tls_size = (p->tls_size + p->tls_align - 1) & -p->tls_align;

	struct reader r = section(p, SEC_IMPORT);
	for (uint32_t n = p->sections[SEC_IMPORT] ? leb(&r) : 0; n && !r.bad; n--) {
		read_import(&r, &space, &slen, &s, &len, &type);
		if (!is(space, slen, "GOT.mem") && !is(space, slen, "GOT.func")) continue;
		sym = find(p, s, len, &q);
		if (!sym || sym->kind != FUNC || sym->slot || q != &image) continue;
		sym->slot = slot++;
		if (push(&p->slots, 0, sym - q->syms)) goto nomem;
		p->slots.nr_slots++;
	}
	next_slot = slot;
	return 0;
nomem:
	__dl_seterr("%s: out of memory, or malformed", p->name);
	return -1;
}

static int link_library(struct dso *p)
{
	const char *space, *s;
	uint32_t slen, len, i, type;
	struct plan plan = {0};
	struct thunks thunks = {0};
	struct sym *sym;
	struct dso *q;

	if (p->linked || p->visiting) return 0;
	p->visiting = 1;
	for (i = 0; i < p->ndeps; i++) if (link_library(p->deps[i])) return -1;

	struct reader r = section(p, SEC_IMPORT);
	for (uint32_t n = p->sections[SEC_IMPORT] ? leb(&r) : 0; n; n--) {
		int from = WASM_CODE_VALUE;
		uint32_t value = 0;
		int kind = read_import(&r, &space, &slen, &s, &len, &type);
		if (r.bad) goto nomem;
		if (kind == MEMORY || kind == TABLE || is(space, slen, "linux") ||
		    (kind == GLOBAL && is(s, len, "__stack_pointer"))) {
			from = WASM_CODE_PROCESS;
		} else if (is(space, slen, "GOT.mem") || is(space, slen, "GOT.func")) {
			from = WASM_CODE_CELL;
			sym = find(p, s, len, &q);
			if (sym) value = sym->kind == FUNC ? sym->slot : sym->value;
			else if (!is_weak(p, s, len)) goto missing;
		} else if (kind == GLOBAL && is(s, len, "__memory_base")) {
			value = (uintptr_t)p->base;
		} else if (kind == GLOBAL && is(s, len, "__table_base")) {
			value = p->table_base;
		} else {
			sym = find(p, s, len, &q);
			if (sym && sym->kind == kind && kind == FUNC && sym->slot && q->linked) {
				from = WASM_CODE_ENTRY;
				value = sym->slot;
			} else if (sym && sym->kind == kind && q->linked) {
				from = q->code;
				value = sym - q->syms;
			} else if (kind == FUNC && (sym ? sym->kind == FUNC : is_weak(p, s, len))) {
				/* A missing weak function is entry 0, which traps. */
				from = WASM_CODE_THUNK;
				value = thunks.n;
				if (add_thunk(&thunks, type, sym ? sym->slot : 0)) goto nomem;
			} else goto missing;
		}
		if (push(&plan, from, value)) goto nomem;
		plan.nr_imports++;
	}
	int ret = 0;
	if (thunks.n) {
		ret = load_thunks(p, &thunks);
		for (i = 0; i < plan.nr_imports; i++)
			if (plan.links[i].from == WASM_CODE_THUNK) plan.links[i].from = ret;
		free(thunks.v);
	}
	for (i = 0; i < p->slots.nr_slots; i++) {
		if (push(&plan, p->slots.links[i].from, p->slots.links[i].value)) goto nomem;
		plan.nr_slots++;
	}
	if (ret >= 0) ret = code_load(p, &plan, p->first_slot);
	free(plan.links);
	free(p->slots.links);
	if (ret < 0) {
		errno = -ret;
		__dl_seterr("%s: cannot link: %m", p->name);
		return -1;
	}
	p->code = ret;
	close(p->fd);
	p->fd = -1;
	if (init_tls_in_threads(p)) goto nomem;
	p->linked = 1;
	if ((sym = own(p, "__wasm_apply_data_relocs"))) call(sym->slot);
	return 0;
missing:
	__dl_seterr("Error relocating %s: %.*s: symbol not found", p->name, (int)len, s);
	return -1;
nomem:
	__dl_seterr("%s: out of memory, or malformed", p->name);
	return -1;
}

static void construct(struct dso *p)
{
	struct sym *sym;
	if (p->constructed) return;
	p->constructed = 1;
	for (int i = 0; i < p->ndeps; i++) construct(p->deps[i]);
	if ((sym = own(p, "__wasm_call_ctors"))) call(sym->slot);
}

static void make_global(struct dso *p)
{
	if (p->global) return;
	p->global = 1;
	global_tail = global_tail->global_next = p;
	for (int i = 0; i < p->ndeps; i++) make_global(p->deps[i]);
}

static struct dso *open_at(const char *file, int fd, int mode)
{
	struct dso *old = tail, *p = 0;
	if (init_image()) return 0;
	if (!file) return &image;
	p = load(file, fd);
	/* First, for libraries that use what the program itself defines. */
	if (p && mode & RTLD_GLOBAL) make_global(p);
	if (p && (place(p) || link_library(p))) p = 0;
	if (!p) {
		/* Libraries that did link stay; forget those that did not. */
		global_tail = &image;
		for (struct dso *q = image.global_next; q; q = q->global_next)
			if (q->linked) global_tail = global_tail->global_next = q;
		global_tail->global_next = 0;
		for (struct dso *q = old; q->next; )
			if (q->next->linked) q = q->next;
			else { if (q->next == tail) tail = q; q->next = q->next->next; }
		return 0;
	}
	return p;
}

void *dlopen(const char *file, int mode)
{
	int cs;
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cs);
	pthread_mutex_lock(&lock);
	struct dso *p = open_at(file, -1, mode);
	if (p) construct(p);
	pthread_mutex_unlock(&lock);
	pthread_setcancelstate(cs, 0);
	return p;
}

static void *address(struct dso *p, struct sym *sym)
{
	if (sym->kind != FUNC) return (void *)(uintptr_t)sym->value;
	if (!sym->slot && give_slot(sym)) return 0;
	return (void *)(uintptr_t)sym->slot;
}

void *__dlsym(void *restrict handle, const char *restrict s, void *restrict ra)
{
	uint32_t len = strlen(s), h = hash(s, len);
	struct dso *p = handle, *q;
	struct sym *sym = 0;
	void *result = 0;

	pthread_mutex_lock(&lock);
	if (handle == RTLD_NEXT || handle == RTLD_DEFAULT || handle == &image) {
		if (!init_image()) sym = find(0, s, len, &q);
	} else {
		sym = find_in(q = p, s, len, h);
		for (int i = 0; !sym && i < p->ndeps; i++)
			sym = find_in(q = p->deps[i], s, len, h);
	}
	if (sym) result = address(q, sym);
	else __dl_seterr("Symbol not found: %s", s);
	pthread_mutex_unlock(&lock);
	return result;
}

int __dl_invalid_handle(void *h)
{
	for (struct dso *p = &image; p; p = p->next) if (h == p) return 0;
	__dl_seterr("Invalid library handle %p", h);
	return 1;
}

/* The interpreter's part: runs the program the kernel opened as fd. */
hidden int __dl_run(const char *name, int fd, int argc, char **argv)
{
	struct dso *p = open_at(name, fd, RTLD_GLOBAL);
	struct sym *start = p ? own(p, "_start") : 0;
	if (!start) {
		if (p) __dl_seterr("%s: no entry point", name);
		dprintf(2, "%s: %s\n", argv[0], dlerror());
		return 127;
	}
	/* The program runs its own constructors, after its libraries'. */
	p->constructed = 1;
	for (int i = 0; i < p->ndeps; i++) construct(p->deps[i]);
	return ((int (*)(int, char **, char **))(uintptr_t)start->slot)(argc, argv, __environ);
}
