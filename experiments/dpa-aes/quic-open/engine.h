// The two ways quic-open reaches the BlueField-3 AES-GCM engine, DOCA (engine.c) and DPDK's
// crypto interface (dpdk.c), behind the same calls. src/engine.rs has the same layouts.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define TAG 16
#define NONCE 12

// A packet to seal in place: `header_len` bytes authenticated, then `payload_len` encrypted,
// then room for the tag. `user` comes back from poll once it is sealed.
struct seal {
	uint8_t *start;
	void *key;
	uint64_t user;
	uint32_t header_len, payload_len;
	uint8_t nonce[NONCE];
};

struct engine_ops {
	// Finds the engine and makes room for `contexts` contexts of `depth` seals in flight and
	// `keys` keys in all. Like every call that returns an int, 0 or, with the reason printed, -1.
	int (*load)(uint32_t contexts, uint32_t depth, uint32_t keys);
	// One thread's context, or NULL
	void *(*open)(uint32_t index, uint32_t depth);
	// A 16-byte AES key on the context, or NULL
	void *(*key)(void *context, const uint8_t *raw);
	void (*key_free)(void *context, void *key);
	// `len` bytes the context's engine can seal in, for good, or NULL
	uint8_t *(*buffer)(void *context, size_t len);
	// Posts `n` seals as one group. The caller keeps at most `depth` in flight.
	int (*submit)(void *context, const struct seal *seals, uint32_t n);
	// Collects the seals done since the last call into `done` (room for `depth`) and returns
	// how many. Adds the ones that failed to *failed.
	uint32_t (*poll)(void *context, uint64_t *done, uint32_t *failed);
};
