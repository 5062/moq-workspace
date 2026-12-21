/* Single-block AES-128 cost on the BlueField-3 DPA versus its Arm cores, for QUIC
 * header protection. Usage: aes_bench [ibdev [blocks per thread]] (mlx5_0, 100000). */
#include <arm_neon.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <doca_dev.h>
#include <doca_dpa.h>
#include <doca_error.h>
#include <doca_sync_event.h>

#include "aes_block.h"

#define CHECK(x)                                                                         \
	do {                                                                             \
		doca_error_t e_ = (x);                                                   \
		if (e_ != DOCA_SUCCESS) {                                                \
			fprintf(stderr, "%s: %s\n", #x, doca_error_get_descr(e_));       \
			exit(1);                                                         \
		}                                                                        \
	} while (0)

struct aes_result {
	uint64_t cycles, insts;
	uint8_t block[16];
};

extern struct doca_dpa_app *aes_app;
extern doca_dpa_func_t aes_thread, aes_start;

static uint32_t te[256];
static uint8_t sbox[256];

static double now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e9 + ts.tv_nsec;
}

/* ARMv8 AESE/AESMC: what header protection costs if it stays on the Arm cores. */
static void aes128_aese(const uint8x16_t k[11], uint8_t b[16])
{
	uint8x16_t s = vld1q_u8(b);
	for (int r = 0; r < 9; r++)
		s = vaesmcq_u8(vaeseq_u8(s, k[r]));
	vst1q_u8(b, veorq_u8(vaeseq_u8(s, k[9]), k[10]));
}

static void aese_keys(const uint32_t *rk, uint8x16_t k[11])
{
	for (int r = 0; r < 11; r++) {
		uint8_t bytes[16];
		for (int w = 0; w < 4; w++)
			aes_store(bytes + 4 * w, rk[4 * r + w]);
		k[r] = vld1q_u8(bytes);
	}
}

static void fips197_check(void)
{
	uint8_t key[16], pt[16], out[16];
	static const uint8_t want[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
					 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
	uint32_t rk[AES_RK_WORDS];
	uint8x16_t k[11];
	for (int i = 0; i < 16; i++)
		key[i] = i, pt[i] = (uint8_t)(i * 0x11);
	aes128_expand(sbox, key, rk);
	aes128_block(te, sbox, rk, pt, out);
	if (memcmp(out, want, 16) != 0) {
		fprintf(stderr, "table AES fails the FIPS-197 C.1 vector\n");
		exit(1);
	}
	memcpy(out, pt, 16);
	aese_keys(rk, k);
	aes128_aese(k, out);
	if (memcmp(out, want, 16) != 0) {
		fprintf(stderr, "AESE fails the FIPS-197 C.1 vector\n");
		exit(1);
	}
}

static void arm_baseline(const uint32_t *rks)
{
	const uint64_t iters = 10000000;
	uint8_t b[16] = {0};
	uint8x16_t k[11];
	double t0 = now_ns();
	aes_chain(te, sbox, rks, 1, 0, 1, iters, b);
	double table = (now_ns() - t0) / iters;
	aese_keys(rks, k);
	t0 = now_ns();
	for (uint64_t i = 0; i < iters; i++)
		aes128_aese(k, b);
	double aese = (now_ns() - t0) / iters;
	printf("arm one core, chained blocks: table %.1f ns/block, AESE %.1f ns/block (check byte %02x)\n\n", table,
	       aese, b[0]);
}

struct aes_params {
	uint64_t tables, keys, nkeys, iters, results, n, done;
};

struct aes_thread_arg {
	uint64_t params, t;
};

/* Thread t runs on core t % 16, hart 1 + t / 16: n <= 16 threads get a core each,
 * and 240 fill 15 of each core's 16 harts (EU 0 is not available). */
#define MAX_THREADS 240
#define EU_OF(t, eus_per_core, cores) (((t) % (cores)) * (eus_per_core) + 1 + (t) / (cores))

static struct doca_dpa *dpa;
static struct doca_sync_event *done;
static uint64_t finished;
static struct aes_params params;
static doca_dpa_dev_uintptr_t dev_params, dev_completions;

/* Runs n pinned threads once and returns host wall time in ns. */
static double launch(unsigned threads, uint64_t nkeys, uint64_t iters, struct aes_result *out)
{
	uint64_t ret;
	params.nkeys = nkeys, params.iters = iters, params.n = threads;
	CHECK(doca_dpa_h2d_memcpy(dpa, dev_params, &params, sizeof(params)));
	double t0 = now_ns();
	CHECK(doca_dpa_rpc(dpa, &aes_start, &ret, (uint64_t)dev_completions, (uint64_t)threads));
	finished += threads;
	CHECK(doca_sync_event_wait_gt(done, finished - 1, UINT64_MAX));
	double wall = now_ns() - t0;
	CHECK(doca_dpa_d2h_memcpy(dpa, out, params.results, threads * sizeof(*out)));
	return wall;
}

static unsigned start_threads(struct doca_dev *dev, unsigned cores, unsigned eus_per_core, unsigned total_eus)
{
	struct doca_dpa_eu_affinity *affinity;
	doca_dpa_dev_uintptr_t dev_args;
	uint64_t done_handle;
	CHECK(doca_sync_event_create(&done));
	CHECK(doca_sync_event_add_publisher_location_dpa(done, dpa));
	CHECK(doca_sync_event_add_subscriber_location_cpu(done, dev));
	CHECK(doca_sync_event_start(done));
	CHECK(doca_sync_event_get_dpa_handle(done, dpa, (doca_dpa_dev_sync_event_t *)&done_handle));
	params.done = done_handle;
	CHECK(doca_dpa_mem_alloc(dpa, sizeof(params), &dev_params));
	CHECK(doca_dpa_mem_alloc(dpa, MAX_THREADS * sizeof(struct aes_thread_arg), &dev_args));
	CHECK(doca_dpa_mem_alloc(dpa, MAX_THREADS * sizeof(doca_dpa_dev_notification_completion_t),
				 &dev_completions));
	CHECK(doca_dpa_eu_affinity_create(dpa, &affinity));
	unsigned t = 0;
	printf("dpa: EUs that refused a thread:");
	for (unsigned slot = 0; slot < cores * (eus_per_core - 1) && t < MAX_THREADS; slot++) {
		struct doca_dpa_thread *thread;
		struct doca_dpa_notification_completion *comp;
		doca_dpa_dev_notification_completion_t handle;
		struct aes_thread_arg arg = {dev_params, t};
		unsigned eu = EU_OF(slot, eus_per_core, cores);
		if (eu >= total_eus)
			continue;
		CHECK(doca_dpa_h2d_memcpy(dpa, dev_args + t * sizeof(arg), &arg, sizeof(arg)));
		CHECK(doca_dpa_eu_affinity_set(affinity, eu));
		CHECK(doca_dpa_thread_create(dpa, &thread));
		CHECK(doca_dpa_thread_set_affinity(thread, affinity));
		CHECK(doca_dpa_thread_set_func_arg(thread, &aes_thread, dev_args + t * sizeof(arg)));
		if (doca_dpa_thread_start(thread) != DOCA_SUCCESS) {
			printf(" %u", eu);
			CHECK(doca_dpa_thread_destroy(thread));
			continue;
		}
		CHECK(doca_dpa_notification_completion_create(dpa, thread, &comp));
		CHECK(doca_dpa_notification_completion_start(comp));
		CHECK(doca_dpa_notification_completion_get_dpa_handle(comp, &handle));
		CHECK(doca_dpa_h2d_memcpy(dpa, dev_completions + t * sizeof(handle), &handle, sizeof(handle)));
		CHECK(doca_dpa_thread_run(thread));
		t++;
	}
	printf("\n");
	return t;
}

static void verify(unsigned threads, uint64_t nkeys, const uint32_t *rks, struct aes_result *out)
{
	const uint64_t iters = 1000;
	launch(threads, nkeys, iters, out);
	for (unsigned t = 0; t < threads; t++) {
		uint8_t b[16];
		aes_chain(te, sbox, rks, nkeys, t, threads, iters, b);
		if (memcmp(b, out[t].block, 16) != 0) {
			fprintf(stderr, "DPA thread %u of %u, %lu keys: wrong ciphertext\n", t, threads,
				(unsigned long)nkeys);
			exit(1);
		}
	}
}

/* Aggregate rate comes from each thread's own cycle count, not host wall time:
 * starting threads one notification at a time skews short runs. */
static void run(unsigned threads, uint64_t nkeys, uint64_t iters, double ghz, const uint32_t *rks,
		struct aes_result *out)
{
	verify(threads, nkeys, rks, out);
	launch(threads, nkeys, iters, out);
	double cyc = 0, cyc_max = 0, ins = 0, rate = 0;
	for (unsigned t = 0; t < threads; t++) {
		double c = (double)out[t].cycles / iters;
		cyc += c / threads;
		ins += (double)out[t].insts / iters / threads;
		rate += ghz * 1e3 / c;
		if (c > cyc_max)
			cyc_max = c;
	}
	printf("%7u %8lu %9.0f %11.0f %11.0f %9.0f %10.0f %12.2f\n", threads, (unsigned long)nkeys,
	       nkeys * AES_RK_WORDS * 4 / 1024.0, cyc, cyc_max, ins, cyc / ghz, rate);
}

int main(int argc, char **argv)
{
	const char *ibdev = argc > 1 ? argv[1] : "mlx5_0";
	const uint64_t max_keys = 65536, iters = argc > 2 ? strtoull(argv[2], NULL, 0) : 100000;

	setvbuf(stdout, NULL, _IOLBF, 0);
	aes_tables(te, sbox);
	fips197_check();

	uint32_t *rks = malloc(max_keys * AES_RK_WORDS * 4);
	uint64_t seed = 0x9e3779b97f4a7c15;
	for (uint64_t i = 0; i < max_keys; i++) {
		uint8_t key[16];
		for (int j = 0; j < 16; j++) {
			seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
			key[j] = (uint8_t)(seed >> 56);
		}
		aes128_expand(sbox, key, rks + AES_RK_WORDS * i);
	}
	arm_baseline(rks);

	struct doca_devinfo **list;
	struct doca_dev *dev = NULL;
	uint32_t ndev;
	CHECK(doca_devinfo_create_list(&list, &ndev));
	for (uint32_t i = 0; i < ndev && dev == NULL; i++) {
		char name[DOCA_DEVINFO_IBDEV_NAME_SIZE] = {0};
		if (doca_devinfo_get_ibdev_name(list[i], name, sizeof(name)) == DOCA_SUCCESS &&
		    strcmp(name, ibdev) == 0 && doca_dpa_cap_is_supported(list[i]) == DOCA_SUCCESS)
			CHECK(doca_dev_open(list[i], &dev));
	}
	CHECK(doca_devinfo_destroy_list(list));
	if (dev == NULL) {
		fprintf(stderr, "no DPA-capable device named %s\n", ibdev);
		return 1;
	}
	CHECK(doca_dpa_create(dev, &dpa));
	CHECK(doca_dpa_set_app(dpa, aes_app));
	CHECK(doca_dpa_start(dpa));

	unsigned cores, eus_per_core, eus;
	CHECK(doca_dpa_get_core_num(dpa, &cores));
	CHECK(doca_dpa_get_num_eus_per_core(dpa, &eus_per_core));
	CHECK(doca_dpa_get_total_num_eus_available(dpa, &eus));
	uint8_t tables[AES_TABLES_BYTES];
	memcpy(tables, te, sizeof(te));
	memcpy(tables + sizeof(te), sbox, sizeof(sbox));
	CHECK(doca_dpa_mem_alloc(dpa, sizeof(tables), &params.tables));
	CHECK(doca_dpa_mem_alloc(dpa, max_keys * AES_RK_WORDS * 4, &params.keys));
	CHECK(doca_dpa_mem_alloc(dpa, MAX_THREADS * sizeof(struct aes_result), &params.results));
	CHECK(doca_dpa_h2d_memcpy(dpa, params.tables, tables, sizeof(tables)));
	CHECK(doca_dpa_h2d_memcpy(dpa, params.keys, rks, max_keys * AES_RK_WORDS * 4));
	unsigned max_threads = start_threads(dev, cores, eus_per_core, eus);
	struct aes_result *out = calloc(max_threads, sizeof(*out));

	/* DPA clock: one thread's cycles against host wall time, net of an empty run. */
	double overhead = 1e300;
	for (int i = 0; i < 20; i++) {
		double w = launch(1, 1, 0, out);
		if (w < overhead)
			overhead = w;
	}
	double wall = launch(1, 1, 200000, out) - overhead;
	double ghz = out[0].cycles / wall;
	printf("dpa: %u cores x %u EUs, %u EUs available, %u pinned threads, clock %.3f GHz, %lu blocks per thread\n",
	       cores, eus_per_core, eus, max_threads, ghz, (unsigned long)iters);
	printf("%7s %8s %9s %11s %11s %9s %10s %12s\n", "threads", "keys", "keys_KiB", "cyc/blk", "cyc/blk_max",
	       "ins/blk", "ns/blk", "Mblocks/s");

	/* Thread scaling with one key per thread (one thread per core up to 16, then
	 * more harts per core), then connection count at full width. */
	for (unsigned t = 1; t < max_threads; t *= 2)
		run(t, t, iters, ghz, rks, out);
	run(max_threads, max_threads, iters, ghz, rks, out);
	for (uint64_t k = 1024; k <= max_keys; k *= 2)
		run(max_threads, k, iters, ghz, rks, out);
	return 0;
}
