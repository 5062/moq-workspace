#include <doca_dpa_dev.h>
#include <doca_dpa_dev_sync_event.h>
#include <dpaintrin.h>

#include "aes_block.h"

struct aes_params {
	uint64_t tables, keys, nkeys, iters, results, n, done;
};

struct aes_thread_arg {
	uint64_t params, t;
};

struct aes_result {
	uint64_t cycles, insts;
	uint8_t block[16];
};

/* One pinned DPA thread; each notification runs one measurement. */
__dpa_global__ void aes_thread(uint64_t arg)
{
	const struct aes_thread_arg *a = (const struct aes_thread_arg *)arg;
	const struct aes_params *p = (const struct aes_params *)a->params;
	const uint32_t *te = (const uint32_t *)p->tables;
	struct aes_result *r = (struct aes_result *)p->results + a->t;
	uint8_t b[16];

	uint64_t c0 = __dpa_thread_cycles(), i0 = __dpa_thread_inst_ret();
	aes_chain(te, (const uint8_t *)(te + 256), (const uint32_t *)p->keys, p->nkeys, a->t, p->n, p->iters, b);
	r->cycles = __dpa_thread_cycles() - c0;
	r->insts = __dpa_thread_inst_ret() - i0;
	for (int i = 0; i < 16; i++)
		r->block[i] = b[i];
	__dpa_thread_system_fence();
	doca_dpa_dev_sync_event_update_add((doca_dpa_dev_sync_event_t)p->done, 1);
	doca_dpa_dev_thread_reschedule();
}

__dpa_rpc__ uint64_t aes_start(uint64_t completions, uint64_t n)
{
	for (uint64_t i = 0; i < n; i++)
		doca_dpa_dev_thread_notify(((doca_dpa_dev_notification_completion_t *)completions)[i]);
	return 0;
}
