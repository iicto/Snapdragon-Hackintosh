/*
 * Host ASan/UBSan unit test for 0070-x1e-cs-native4k-parallel-prehash.patch
 * (cs_native4k_policy.h + k27 0070 review M4 CS_NATIVE4K_SKIP_PUBLISHED semantics).
 */
#include "cs_native4k_policy.h"

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	const uint8_t *file_data;
	uint64_t       file_len;
	uint64_t       fail_block;
	int            fail_errno;
	uint64_t      *page_digests;
	uint64_t       total_pages;
	uint64_t       verify_calls;
	uint64_t       derive_calls;
} mock_ctx_t;

static uint64_t
fnv64(const uint8_t *data, uint32_t len)
{
	uint64_t h = 1469598103934665603ULL;
	for (uint32_t i = 0; i < len; i++) {
		h ^= data[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static int
mock_read(void *context, uint8_t *buffer, uint32_t length, uint64_t position)
{
	mock_ctx_t *m = (mock_ctx_t *)context;
	if (position + length > m->file_len) {
		return 5; /* EIO */
	}
	memcpy(buffer, m->file_data + position, length);
	return 0;
}

static int
mock_verify(void *context, uint64_t block, const uint8_t *data, uint32_t length)
{
	mock_ctx_t *m = (mock_ctx_t *)context;
	__atomic_fetch_add(&m->verify_calls, 1, __ATOMIC_RELAXED);
	(void)data;
	(void)length;
	if (m->fail_errno != 0 && block == m->fail_block) {
		return m->fail_errno;
	}
	return 0;
}

static void
mock_derive(void *context, uint64_t page, const uint8_t *data, uint32_t length)
{
	mock_ctx_t *m = (mock_ctx_t *)context;
	assert(page < m->total_pages);
	m->page_digests[page] = fnv64(data, length);
	__atomic_fetch_add(&m->derive_calls, 1, __ATOMIC_RELAXED);
}

static const struct cs4k_ops k_ops = { mock_read, mock_verify, mock_derive };

typedef struct {
	mock_ctx_t *ctx;
	uint64_t    limit;
	uint32_t    chunk;
	uint64_t    chunks;
	uint64_t   *next;
	int        *error;
} worker_arg_t;

static void *
worker_fn(void *arg)
{
	worker_arg_t *w = (worker_arg_t *)arg;
	uint8_t *buf = (uint8_t *)malloc(w->chunk);
	assert(buf != NULL);
	cs4k_participate(&k_ops, w->ctx, w->limit, w->chunk, w->chunks, w->next, w->error, buf, w->chunk);
	free(buf);
	return NULL;
}

static void
test_sizing_helpers(void)
{
	assert(cs4k_chunk_bytes(0) == CS4K_DEFAULT_CHUNK);
	assert(cs4k_chunk_bytes(1) == CS4K_BLOCK);
	assert(cs4k_chunk_bytes(31) == CS4K_BLOCK);
	assert(cs4k_chunk_bytes(32) == 32u * 1024u);
	assert(cs4k_chunk_bytes(999999u) == CS4K_MAX_CHUNK);

	assert(cs4k_participants(0, 12, 100) == 1);
	assert(cs4k_participants(8, 12, 100) == 8);
	assert(cs4k_participants(16, 12, 100) == 12);
	assert(cs4k_participants(32, 32, 100) == CS4K_MAX_THREADS);
	assert(cs4k_participants(12, 12, 3) == 3);
	assert(cs4k_participants(12, 12, 0) == 1);
}

static void
test_parallel_equivalence_and_error_stop(void)
{
	/* Unaligned tail (non-multiple of 16 KiB and 4 KiB) to exercise partial block/page paths */
	const uint64_t limit = (uint64_t)(3u * 1024u * 1024u) + 21000u;
	const uint64_t total_pages = (limit + CS4K_PAGE - 1) / CS4K_PAGE;
	uint8_t *data = (uint8_t *)malloc(limit);
	assert(data != NULL);
	for (uint64_t i = 0; i < limit; i++) {
		data[i] = (uint8_t)((i * 131u + 17u) & 0xFFu);
	}

	uint64_t *ref_digests = (uint64_t *)calloc(total_pages, sizeof(uint64_t));
	uint64_t *par_digests = (uint64_t *)calloc(total_pages, sizeof(uint64_t));
	assert(ref_digests && par_digests);

	/* Single-thread 16 KiB reference pass */
	mock_ctx_t ref_ctx = { data, limit, 0, 0, ref_digests, total_pages, 0, 0 };
	uint64_t next = 0;
	int err = 0;
	uint8_t buf16[CS4K_BLOCK];
	uint64_t chunks16 = cs4k_chunks(limit, CS4K_BLOCK);
	cs4k_participate(&k_ops, &ref_ctx, limit, CS4K_BLOCK, chunks16, &next, &err, buf16, CS4K_BLOCK);
	assert(err == 0);
	assert(ref_ctx.derive_calls == total_pages);

	/* 8-thread 256 KiB parallel pass must produce byte-identical page digests */
	const uint32_t chunk = cs4k_chunk_bytes(256u);
	const uint64_t chunks = cs4k_chunks(limit, chunk);
	mock_ctx_t par_ctx = { data, limit, 0, 0, par_digests, total_pages, 0, 0 };
	next = 0;
	err = 0;
	pthread_t tids[8];
	worker_arg_t warg = { &par_ctx, limit, chunk, chunks, &next, &err };
	for (int i = 0; i < 8; i++) {
		assert(pthread_create(&tids[i], NULL, worker_fn, &warg) == 0);
	}
	for (int i = 0; i < 8; i++) {
		assert(pthread_join(tids[i], NULL) == 0);
	}
	assert(err == 0);
	assert(par_ctx.derive_calls == total_pages);
	assert(memcmp(ref_digests, par_digests, total_pages * sizeof(uint64_t)) == 0);

	/* Error injection: first error stops pass and is preserved */
	mock_ctx_t err_ctx = { data, limit, 5u, 85 /* EBADEXEC */, par_digests, total_pages, 0, 0 };
	next = 0;
	err = 0;
	worker_arg_t earg = { &err_ctx, limit, chunk, chunks, &next, &err };
	for (int i = 0; i < 4; i++) {
		assert(pthread_create(&tids[i], NULL, worker_fn, &earg) == 0);
	}
	for (int i = 0; i < 4; i++) {
		assert(pthread_join(tids[i], NULL) == 0);
	}
	assert(err == 85);

	free(ref_digests);
	free(par_digests);
	free(data);
}

static void
test_skip_and_m4_published_guard(void)
{
	int nx = -1;
	/* Default skip=0 MUST NEVER accept unhashed pages */
	assert(cs4k_skip_accepts(0, 0, 0, 65536, &nx) == 0);

	/* Table present (or NOT skip-published: !skip_published == 1) MUST NEVER accept unhashed */
	assert(cs4k_skip_accepts(1, 1, 0, 65536, &nx) == 0);

	/* Simulated k27 0070 M4 check: table-less blob WITHOUT CS_NATIVE4K_SKIP_PUBLISHED mark is rejected */
	const size_t skip_mark = (size_t)-1;
	int fake_table_is_null = 1;
	size_t bogus_hash_count = 0; /* NOT skip_mark */
	int skip_published = fake_table_is_null && (bogus_hash_count == skip_mark);
	assert(cs4k_skip_accepts(1, !skip_published, 0, 65536, &nx) == 0);

	/* Properly stamped blob when skip=1: regular page -> nx=0; tail page crossing codeLimit -> nx=1 */
	size_t stamped_hash_count = skip_mark;
	skip_published = fake_table_is_null && (stamped_hash_count == skip_mark);
	assert(cs4k_skip_accepts(1, !skip_published, 0, 10000, &nx) == 1 && nx == 0);
	assert(cs4k_skip_accepts(1, !skip_published, 8192, 10000, &nx) == 1 && nx == 1);
	/* Past codeLimit or unaligned offset -> rejected */
	assert(cs4k_skip_accepts(1, !skip_published, 12288, 10000, &nx) == 0);
	assert(cs4k_skip_accepts(1, !skip_published, 1024, 10000, &nx) == 0);
}

int
main(void)
{
	test_sizing_helpers();
	test_parallel_equivalence_and_error_stop();
	test_skip_and_m4_published_guard();
	printf("test_cs_native4k_policy: all assertions passed\n");
	return 0;
}
