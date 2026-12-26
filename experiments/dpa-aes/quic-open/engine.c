// quic-open's engine mode: seals QUIC packets in place on the BlueField-3 AES-GCM engine
// through DOCA (engine.h), many in flight, one context per thread. Only a group's last seal
// asks DOCA to flush, so the group reaches the engine at once. Built by build.rs when DOCA's
// headers are there.
//
// DOCA is loaded with dlopen rather than linked, as quinn-proto/doca/shim.c on the Quinn
// fork's doca-sealer branch does: this program is built against Nix's glibc, whose loader
// never searches the system library paths that DOCA and its dependencies live in. Those
// dependencies are loaded by absolute path first, so DOCA binds to them by soname.
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <doca_aes_gcm.h>
#include <doca_buf.h>
#include <doca_buf_inventory.h>
#include <doca_ctx.h>
#include <doca_dev.h>
#include <doca_error.h>
#include <doca_mmap.h>
#include <doca_pe.h>

#include "engine.h"

#define DOCA_FUNCTIONS(X)                                     \
	X(doca_error_get_descr)                               \
	X(doca_devinfo_create_list)                           \
	X(doca_devinfo_destroy_list)                          \
	X(doca_aes_gcm_cap_task_encrypt_is_supported)         \
	X(doca_aes_gcm_cap_task_encrypt_is_tag_128_supported) \
	X(doca_dev_open)                                      \
	X(doca_pe_create)                                     \
	X(doca_pe_progress)                                   \
	X(doca_aes_gcm_create)                                \
	X(doca_aes_gcm_as_ctx)                                \
	X(doca_aes_gcm_task_encrypt_set_conf)                 \
	X(doca_pe_connect_ctx)                                \
	X(doca_ctx_start)                                     \
	X(doca_ctx_get_state)                                 \
	X(doca_ctx_set_user_data)                             \
	X(doca_aes_gcm_key_create)                            \
	X(doca_aes_gcm_key_destroy)                           \
	X(doca_mmap_create)                                   \
	X(doca_mmap_set_memrange)                             \
	X(doca_mmap_add_dev)                                  \
	X(doca_mmap_start)                                    \
	X(doca_buf_inventory_create)                          \
	X(doca_buf_inventory_start)                           \
	X(doca_buf_inventory_buf_get_by_args)                 \
	X(doca_buf_dec_refcount)                              \
	X(doca_aes_gcm_task_encrypt_alloc_init)               \
	X(doca_aes_gcm_task_encrypt_as_task)                  \
	X(doca_task_submit_ex)                                \
	X(doca_task_get_status)                               \
	X(doca_task_free)

#define DECLARE(name) static __typeof__(name) *p_##name;
DOCA_FUNCTIONS(DECLARE)

static struct doca_dev *dev;

// One thread's engine: its context, and a slot for each seal it may have in flight.
struct slot {
	struct doca_buf *src, *dst;
	uint64_t user;
	uint32_t next_free;
};

struct qe {
	struct doca_pe *pe;
	struct doca_aes_gcm *gcm;
	struct doca_buf_inventory *inventory;
	struct doca_mmap *mmap; // the one buffer it seals in
	struct slot *slots;
	uint32_t free;   // first free slot, or depth when none is
	uint32_t depth;
	uint64_t *done;  // users of seals completed since the last poll
	uint32_t ndone;
	uint32_t failed;
};

static int fail(const char *what, doca_error_t err)
{
	fprintf(stderr, "quic-open engine: %s: %s\n", what, p_doca_error_get_descr(err));
	return -1;
}

#define TRY(call)                               \
	do {                                    \
		doca_error_t e_ = (call);       \
		if (e_ != DOCA_SUCCESS)         \
			return fail(#call, e_); \
	} while (0)

// Loads DOCA and opens the first device that seals with a 128-bit tag.
static int load(uint32_t contexts, uint32_t depth, uint32_t keys)
{
	(void)contexts, (void)depth, (void)keys;
	const char *system = "/lib/aarch64-linux-gnu";
	const char *deps[] = {"libstdc++.so.6", "libnl-3.so.200", "libnl-route-3.so.200", "libibverbs.so.1",
			      "libmlx5.so.1"};
	char path[512];
	for (size_t i = 0; i < sizeof deps / sizeof *deps; i++) {
		snprintf(path, sizeof path, "%s/%s", system, deps[i]);
		if (!dlopen(path, RTLD_NOW | RTLD_GLOBAL)) {
			fprintf(stderr, "quic-open engine: %s\n", dlerror());
			return -1;
		}
	}
	void *handles[2];
	const char *libs[] = {"libdoca_common.so.2", "libdoca_aes_gcm.so.2"};
	for (int i = 0; i < 2; i++) {
		snprintf(path, sizeof path, "%s/%s", DOCA_LIB_DIR, libs[i]);
		if (!(handles[i] = dlopen(path, RTLD_NOW | RTLD_GLOBAL))) {
			fprintf(stderr, "quic-open engine: %s\n", dlerror());
			return -1;
		}
	}
#define RESOLVE(name)                                                      \
	if (!(p_##name = (__typeof__(name) *)dlsym(handles[0], #name)) && \
	    !(p_##name = (__typeof__(name) *)dlsym(handles[1], #name))) { \
		fprintf(stderr, "quic-open engine: missing %s\n", #name);  \
		return -1;                                                 \
	}
	DOCA_FUNCTIONS(RESOLVE)

	struct doca_devinfo **list;
	uint32_t n;
	TRY(p_doca_devinfo_create_list(&list, &n));
	for (uint32_t i = 0; i < n && !dev; i++)
		if (p_doca_aes_gcm_cap_task_encrypt_is_supported(list[i]) == DOCA_SUCCESS &&
		    p_doca_aes_gcm_cap_task_encrypt_is_tag_128_supported(list[i]) == DOCA_SUCCESS)
			TRY(p_doca_dev_open(list[i], &dev));
	p_doca_devinfo_destroy_list(list);
	if (!dev) {
		fprintf(stderr, "quic-open engine: no device seals AES-GCM with a 128-bit tag\n");
		return -1;
	}
	return 0;
}

static void on_done(struct doca_aes_gcm_task_encrypt *task, union doca_data user, union doca_data ctx_data)
{
	struct qe *qe = ctx_data.ptr;
	struct doca_task *t = p_doca_aes_gcm_task_encrypt_as_task(task);
	struct slot *s = &qe->slots[user.u64];
	if (p_doca_task_get_status(t) != DOCA_SUCCESS)
		qe->failed++;
	p_doca_task_free(t);
	p_doca_buf_dec_refcount(s->src, NULL);
	p_doca_buf_dec_refcount(s->dst, NULL);
	qe->done[qe->ndone++] = s->user;
	s->next_free = qe->free;
	qe->free = (uint32_t)user.u64;
}

static int start(struct qe *qe)
{
	TRY(p_doca_pe_create(&qe->pe));
	TRY(p_doca_aes_gcm_create(dev, &qe->gcm));
	// shortcut: a context reports seals done that are corrupt once enough are in flight,
	// though doca_aes_gcm_cap_get_max_num_tasks says 65536 (BlueField-3, DOCA 3.4.0112): every
	// run at 513 and more, 2 of 23 at 512, none of 34 at 256. Refuse more than 256; open
	// several contexts a thread if more ever need to be in flight.
	if (qe->depth > 256) {
		fprintf(stderr, "quic-open engine: a context seals correctly with at most 256 in flight, not %u\n", qe->depth);
		return -1;
	}
	struct doca_ctx *ctx = p_doca_aes_gcm_as_ctx(qe->gcm);
	TRY(p_doca_aes_gcm_task_encrypt_set_conf(qe->gcm, on_done, on_done, qe->depth));
	TRY(p_doca_ctx_set_user_data(ctx, (union doca_data){.ptr = qe}));
	TRY(p_doca_pe_connect_ctx(qe->pe, ctx));
	doca_error_t started = p_doca_ctx_start(ctx);
	if (started == DOCA_ERROR_IN_PROGRESS) {
		enum doca_ctx_states state;
		do
			p_doca_pe_progress(qe->pe);
		while (p_doca_ctx_get_state(ctx, &state) == DOCA_SUCCESS && state != DOCA_CTX_STATE_RUNNING);
	} else
		TRY(started);
	TRY(p_doca_buf_inventory_create(2 * qe->depth, &qe->inventory));
	TRY(p_doca_buf_inventory_start(qe->inventory));
	return 0;
}

static void *open_context(uint32_t index, uint32_t depth)
{
	(void)index;
	struct qe *qe = calloc(1, sizeof *qe);
	qe->depth = depth;
	qe->slots = calloc(depth, sizeof *qe->slots);
	qe->done = calloc(depth, sizeof *qe->done);
	for (uint32_t i = 0; i < depth; i++)
		qe->slots[i].next_free = i + 1;
	if (start(qe) != 0)
		return NULL;
	return qe;
}

static void *key(void *context, const uint8_t *raw)
{
	struct qe *qe = context;
	struct doca_aes_gcm_key *key = NULL;
	if (p_doca_aes_gcm_key_create(qe->gcm, raw, DOCA_AES_GCM_KEY_128, &key) != DOCA_SUCCESS)
		return NULL;
	return key;
}

static void key_free(void *context, void *key)
{
	(void)context;
	p_doca_aes_gcm_key_destroy(key);
}

static uint8_t *buffer(void *context, size_t len)
{
	struct qe *qe = context;
	len = (len + 4095) / 4096 * 4096;
	uint8_t *start = aligned_alloc(4096, len);
	if (!start || p_doca_mmap_create(&qe->mmap) != DOCA_SUCCESS ||
	    p_doca_mmap_set_memrange(qe->mmap, start, len) != DOCA_SUCCESS ||
	    p_doca_mmap_add_dev(qe->mmap, dev) != DOCA_SUCCESS || p_doca_mmap_start(qe->mmap) != DOCA_SUCCESS)
		return NULL;
	return start;
}

static int submit_one(struct qe *qe, const struct seal *seal, uint32_t flags)
{
	if (qe->free == qe->depth)
		return -1;
	uint32_t i = qe->free;
	struct slot *s = &qe->slots[i];
	uint32_t len = seal->header_len + seal->payload_len;
	if (p_doca_buf_inventory_buf_get_by_args(qe->inventory, qe->mmap, seal->start, len, seal->start, len, &s->src) !=
	    DOCA_SUCCESS)
		return -1;
	if (p_doca_buf_inventory_buf_get_by_args(qe->inventory, qe->mmap, seal->start, len + TAG, seal->start, 0,
						 &s->dst) != DOCA_SUCCESS) {
		p_doca_buf_dec_refcount(s->src, NULL);
		return -1;
	}
	struct doca_aes_gcm_task_encrypt *task;
	if (p_doca_aes_gcm_task_encrypt_alloc_init(qe->gcm, s->src, s->dst, seal->key, seal->nonce, NONCE, TAG,
						   seal->header_len, (union doca_data){.u64 = i}, &task) != DOCA_SUCCESS ||
	    p_doca_task_submit_ex(p_doca_aes_gcm_task_encrypt_as_task(task), flags) != DOCA_SUCCESS) {
		p_doca_buf_dec_refcount(s->src, NULL);
		p_doca_buf_dec_refcount(s->dst, NULL);
		return -1;
	}
	s->user = seal->user;
	qe->free = s->next_free;
	return 0;
}

static int submit(void *context, const struct seal *seals, uint32_t n)
{
	// Completions of all but the last may be reported with it, unless told otherwise
	static int reports = -1;
	if (reports < 0)
		reports = getenv("QUIC_OPEN_DOCA_EACH_REPORT") ? 0 : DOCA_TASK_SUBMIT_FLAG_OPTIMIZE_REPORTS;
	for (uint32_t i = 0; i < n; i++)
		if (submit_one(context, &seals[i], i == n - 1 ? DOCA_TASK_SUBMIT_FLAG_FLUSH : (uint32_t)reports) != 0)
			return -1;
	return 0;
}

static uint32_t poll(void *context, uint64_t *done, uint32_t *failed)
{
	struct qe *qe = context;
	while (p_doca_pe_progress(qe->pe))
		;
	uint32_t n = qe->ndone;
	memcpy(done, qe->done, n * sizeof *done);
	qe->ndone = 0;
	*failed += qe->failed;
	qe->failed = 0;
	return n;
}

const struct engine_ops engine_doca = {load, open_context, key, key_free, buffer, submit, poll};
