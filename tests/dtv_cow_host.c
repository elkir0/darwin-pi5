/*
 * Host driver for the layer that keeps what is written to the disk of DarwinTV
 * (bsd/dev/dtv_cow.c, patch 0063): the file of the layer is compiled unchanged.
 * In the repository: tests/dtv_cow_host.c, built and run by tests/test_dtv_cow.py.
 *
 * The layer takes memory, a lock and the read of a host from four functions
 * and one (struct dtv_cow_env, dtv_cow_config.read).  Here the memory is
 * calloc(), counted, and can be refused once or for good; the lock is a flag
 * that says whether it is held, so that the test knows when the layer lets it
 * go; the host reads a medium that nothing can write (it has no function to
 * write with, as a host of the kernel): a buffer for a small medium, or, for
 * the card of the board, bytes made from their place.
 *
 * What is checked, each on a line "not ok N - ..." when it fails ("ok" with
 * the argument -v):
 *   - the configuration refused, and what a layer made holds;
 *   - the reads of a layer that keeps nothing: the calls of the host, the end of
 *     the medium, a host that fails;
 *   - whole chunks written: nothing read from the host, reads answered from the
 *     chunks, around them and through them;
 *   - partial chunks: the chunk read whole from the host first, once; the last
 *     chunk of a medium that is not a whole number of chunks; outside the medium;
 *   - a host that fails where a chunk is completed: nothing half kept, and the
 *     blocks written before in the same request;
 *   - the limit: ENOSPC past it, what is kept stays writable, no memory leaked;
 *   - memory not at once there: asked for with the lock let go; a chunk kept by
 *     another turn meanwhile; memory that never comes: ENOMEM; a write that must not
 *     wait (the pager): ENOMEM at once, the lock never let go;
 *   - a model of the medium against 40000 transfers at random, failures of the
 *     host among them;
 *   - the medium of the card of the board, 30540800 blocks: the size of its
 *     index, and writes on the lines of its file system reading no host;
 *   - at the end of each: the medium as it was, the lock not held, every piece
 *     of memory accounted for.
 *
 *   dtv_cow_host [-v]
 *
 * Prints "N checks, F failed" last and exits with 1 when F is not 0.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_cow.c"

#define MEDIUM_BLOCKS   12308u          /* 1538 chunks and 4 blocks: the last chunk is not whole */
#define CARD_BLOCKS     30540800ull     /* the card of the board: disk0 (logs/uart_20261207-141537.log, line 375) */

/* --- The checks --- */

static bool             verbose;
static unsigned int    checks;
static unsigned int    failures;

static void
check(int ok, const char *what, ...)
{
	va_list         args;
	unsigned int    n = ++checks;

	if (verbose || !ok) {
		printf("%s %u - ", ok ? "ok" : "not ok", n);
		va_start(args, what);
		vprintf(what, args);
		va_end(args);
		putchar('\n');
	}
	if (!ok) {
		failures++;
	}
}

/* --- The memory and the lock of the test --- */

struct piece {
	void *          address;
	uint32_t        bytes;
	bool            waited;         /* allocated with wait true */
};

static struct {
	struct piece    live[65536];
	unsigned int    count;          /* the pieces alive */
	int             refused_now;    /* the allocations with wait false refused yet */
	int             refused_wait;   /* the allocations with wait true refused yet */
	bool            held;           /* the lock is held */
	unsigned int    waits;          /* the allocations that waited since the hook was set */
	void            (*during_wait)(unsigned int wait);
} mem;

static void *
mem_alloc(void *context, uint32_t bytes, bool wait)
{
	struct piece *  p;

	(void)context;
	if (mem.count >= sizeof(mem.live) / sizeof(mem.live[0])) {
		check(false, "memory: no room to account for a piece of %u bytes", bytes);
		exit(2);
	}
	if (!wait && mem.refused_now > 0) {
		mem.refused_now--;
		return NULL;
	}
	if (wait) {
		check(!mem.held, "memory: %u bytes asked with wait true while the lock is held", bytes);
		if (mem.during_wait != NULL) {
			mem.waits++;
			mem.during_wait(mem.waits);
		}
		if (mem.refused_wait > 0) {
			mem.refused_wait--;
			return NULL;
		}
	}
	p = &mem.live[mem.count++];
	p->address = calloc(1, bytes);
	p->bytes = bytes;
	p->waited = wait;
	if (p->address == NULL) {
		check(false, "memory: the host has no %u bytes", bytes);
		exit(2);
	}
	return p->address;
}

static void
mem_free(void *context, void *memory, uint32_t bytes)
{
	unsigned int    i;

	(void)context;
	for (i = 0; i < mem.count; i++) {
		if (mem.live[i].address == memory) {
			check(mem.live[i].bytes == bytes, "memory: a piece of %u bytes freed as %u", mem.live[i].bytes, bytes);
			mem.live[i] = mem.live[--mem.count];
			free(memory);
			return;
		}
	}
	check(false, "memory: a piece freed that was not accounted for (%p, %u bytes)", memory, bytes);
	exit(2);
}

static void
mem_lock(void *context)
{
	(void)context;
	check(!mem.held, "lock: taken while held");
	mem.held = true;
}

static void
mem_unlock(void *context)
{
	(void)context;
	check(mem.held, "lock: let go while not held");
	mem.held = false;
}

/* The pieces alive: the layer itself, its index, its nodes and its chunks. */
static unsigned int
pieces_expected(const struct dtv_cow *layer)
{
	return 2u + (unsigned int)layer->nodes + (unsigned int)layer->held;
}

static struct dtv_cow_env
test_env(void)
{
	struct dtv_cow_env      e = {
		.context = NULL,
		.alloc = mem_alloc,
		.free = mem_free,
		.lock = mem_lock,
		.unlock = mem_unlock,
	};

	return e;
}

/* --- The host: a medium that is read, never written --- */

static uint8_t
medium_byte(uint64_t index)
{
	return (uint8_t)(index * 7u + (index >> 9) * 13u + 1u);
}

static struct {
	uint8_t *       medium;         /* what the medium holds; NULL: made from the place (medium_byte) */
	uint64_t        blocks;
	unsigned int    calls;          /* the reads of the host since the last reset */
	struct {
		uint64_t    first;
		uint32_t    count;
	} log[8];
	int             fail_at;        /* the read fail_at from now fails (1 is the next); 0: none */
} host;

static int
host_read(void *context, void *buffer, uint64_t first_block, uint32_t block_count)
{
	size_t          i;
	size_t          bytes = (size_t)block_count * DTV_DISK_BLOCK_SIZE;

	(void)context;
	check(mem.held, "host: read with the lock held");
	check(first_block <= host.blocks && block_count <= host.blocks - first_block,
	    "host: blocks %llu + %u are in the medium of %llu", (unsigned long long)first_block,
	    block_count, (unsigned long long)host.blocks);
	if (host.calls < sizeof(host.log) / sizeof(host.log[0])) {
		host.log[host.calls].first = first_block;
		host.log[host.calls].count = block_count;
	}
	host.calls++;
	if (host.fail_at > 0 && --host.fail_at == 0) {
		return EIO;
	}
	if (host.medium != NULL) {
		memcpy(buffer, host.medium + (size_t)first_block * DTV_DISK_BLOCK_SIZE, bytes);
	} else {
		uint8_t *       out = buffer;

		for (i = 0; i < bytes; i++) {
			out[i] = medium_byte((size_t)first_block * DTV_DISK_BLOCK_SIZE + i);
		}
	}
	return 0;
}

static void
host_reset(void)
{
	host.calls = 0;
	host.fail_at = 0;
}

/* What the host was asked since the last reset: `calls` calls, first block and count of each. */
static void
host_asked(unsigned int calls, ...)
{
	va_list         args;
	unsigned int    i;
	bool            ok = host.calls == calls;

	va_start(args, calls);
	for (i = 0; ok && i < calls; i++) {
		uint64_t        first = va_arg(args, uint64_t);
		uint32_t        count = va_arg(args, unsigned int);

		ok = host.log[i].first == first && host.log[i].count == count;
		if (!ok) {
			check(false, "host: call %u is %llu + %u, not %llu + %u", i,
			    (unsigned long long)host.log[i].first, host.log[i].count,
			    (unsigned long long)first, count);
		}
	}
	va_end(args);
	check(ok, "host: %u calls, as listed (%u)", host.calls, calls);
}

/* --- The layer under test, and its model --- */

static struct dtv_cow *        cow;
static uint8_t *               model;          /* what the layer must answer: the medium, then the writes */
static uint8_t *               pristine;       /* the medium as made */
static uint8_t *               touched;        /* per chunk of the model: written by a write that succeeded */
static uint8_t *               data;           /* what a write puts */
static uint8_t *               got;            /* what a read returns */
static uint64_t                chunks_touched;

/* sparse: the medium is made from the place and there is no model (the card). */
static void
layer_make(uint64_t blocks, uint32_t max_read_blocks, uint64_t max_bytes, bool sparse)
{
	struct dtv_cow_config    config = {
		.env = test_env(),
		.read = host_read,
		.read_context = NULL,
		.block_count = blocks,
		.max_read_blocks = max_read_blocks,
		.max_bytes = max_bytes,
	};
	uint64_t                chunks = (blocks + DTV_COW_CHUNK_BLOCKS - 1) / DTV_COW_CHUNK_BLOCKS;
	size_t                  bytes = (size_t)blocks * DTV_DISK_BLOCK_SIZE;
	size_t                  i;
	int                     error;

	free(host.medium);
	free(pristine);
	free(model);
	free(touched);
	host.medium = NULL;
	pristine = NULL;
	model = NULL;
	touched = NULL;
	host.blocks = blocks;
	if (!sparse) {
		host.medium = malloc(bytes);
		pristine = malloc(bytes);
		model = malloc(bytes);
		touched = calloc(1, (size_t)chunks);
		for (i = 0; i < bytes; i++) {
			host.medium[i] = medium_byte(i);
		}
		memcpy(pristine, host.medium, bytes);
		memcpy(model, host.medium, bytes);
	}
	chunks_touched = 0;
	mem.count = 0;
	mem.held = false;
	mem.refused_now = 0;
	mem.refused_wait = 0;
	mem.waits = 0;
	mem.during_wait = NULL;
	host_reset();
	error = dtv_cow_create(&cow, &config);
	check(error == 0 && cow != NULL, "the layer is made of a medium of %llu blocks: error %d",
	    (unsigned long long)blocks, error);
	host_reset();
}

static void
layer_drop(void)
{
	struct dtv_cow_env      e = cow->config.env;

	check(!mem.held, "lock: not held between transfers");
	check(mem.count == pieces_expected(cow), "memory: %u pieces alive: the layer, its index, %llu nodes, %llu chunks",
	    mem.count, (unsigned long long)cow->nodes, (unsigned long long)cow->held);
	e.free(e.context, cow->top, (uint32_t)(cow->top_count * sizeof(void *)));
	e.free(e.context, cow, (uint32_t)sizeof(struct dtv_cow));
	for (unsigned int i = 0; i < mem.count; i++) {
		free(mem.live[i].address);
	}
	mem.count = 0;
	if (host.medium != NULL) {
		check(memcmp(host.medium, pristine, (size_t)host.blocks * DTV_DISK_BLOCK_SIZE) == 0,
		    "the medium of %llu blocks is as it was", (unsigned long long)host.blocks);
	}
	cow = NULL;
}

static void
fill(uint8_t *buffer, size_t bytes, uint64_t seed)
{
	for (size_t i = 0; i < bytes; i++) {
		seed = seed * 6364136223846793005ull + 1442695040888963407ull;
		buffer[i] = (uint8_t)(seed >> 37);
	}
}

static void
model_written(uint64_t first, uint32_t done)
{
	uint64_t        first_chunk = first >> DTV_COW_BLOCK_SHIFT;
	uint64_t        last_chunk = (first + done - 1) >> DTV_COW_BLOCK_SHIFT;

	memcpy(model + (size_t)first * DTV_DISK_BLOCK_SIZE, data, (size_t)done * DTV_DISK_BLOCK_SIZE);
	for (uint64_t c = first_chunk; c <= last_chunk; c++) {
		if (!touched[c]) {
			touched[c] = 1;
			chunks_touched++;
		}
	}
}

/* A write through the layer that may wait for memory, and the model told of what it wrote. */
static int
write_blocks(uint64_t first, uint32_t count, int wanted, uint32_t wanted_done)
{
	size_t          bytes = (size_t)count * DTV_DISK_BLOCK_SIZE;
	uint32_t        done = count + 1u;
	int             error;

	fill(data, bytes, first * 31u + count);
	error = dtv_cow_write(cow, first, count, data, &done, true);
	check(error == wanted && done == wanted_done,
	    "write %llu + %u: error %d (wanted %d), %u blocks written (wanted %u)",
	    (unsigned long long)first, count, error, wanted, done, wanted_done);
	if (done > 0 && model != NULL) {
		model_written(first, done);
	}
	return error;
}

static void
read_blocks(uint64_t first, uint32_t count)
{
	size_t          bytes = (size_t)count * DTV_DISK_BLOCK_SIZE;
	uint32_t        done = count + 1u;
	int             error;

	memset(got, 0xA5, bytes);
	error = dtv_cow_read(cow, first, count, got, &done);
	check(error == 0 && done == count, "read %llu + %u: error %d, %u blocks read",
	    (unsigned long long)first, count, error, done);
	check(done <= count &&
	    memcmp(got, model + (size_t)first * DTV_DISK_BLOCK_SIZE, (size_t)done * DTV_DISK_BLOCK_SIZE) == 0,
	    "read %llu + %u: as the model", (unsigned long long)first, count);
}

static struct dtv_cow_info
info(void)
{
	struct dtv_cow_info      i;

	dtv_cow_info(cow, &i);
	return i;
}

/* --- The hook of a wait: what another turn does while the lock is let go --- */

static void
another_turn_writes_the_chunk(unsigned int wait)
{
	static uint8_t        other[DTV_COW_CHUNK_SIZE];
	uint64_t              chunk = 3200u >> DTV_COW_BLOCK_SHIFT;   /* the chunk of the write under way */
	uint32_t              done = 0;
	int                   error;

	if (wait != 2) {            /* the first wait is for the node of the index, the second for the chunk */
		return;
	}
	fill(other, sizeof(other), 99u);
	error = dtv_cow_write(cow, chunk << DTV_COW_BLOCK_SHIFT, DTV_COW_CHUNK_BLOCKS, other, &done, true);
	check(error == 0 && done == DTV_COW_CHUNK_BLOCKS && !mem.held,
	    "another turn wrote chunk %llu while the lock was let go: error %d, and the lock is free again",
	    (unsigned long long)chunk, error);
	memcpy(model + (size_t)(chunk << DTV_COW_BLOCK_SHIFT) * DTV_DISK_BLOCK_SIZE, other, sizeof(other));
	touched[chunk] = 1;
	chunks_touched++;
}

/* --- A random generator of the test (xorshift64*) --- */

static uint64_t        seed = 0x20261207u;

static uint64_t
random_next(void)
{
	seed ^= seed >> 12;
	seed ^= seed << 25;
	seed ^= seed >> 27;
	return seed * 2685821657736338717ull;
}

/* --- The tests --- */

static void
test_configuration(void)
{
	struct dtv_cow_config    config = {
		.env = test_env(),
		.read = host_read,
		.block_count = MEDIUM_BLOCKS,
		.max_bytes = 64u * 1024u * 1024u,
	};
	struct dtv_cow *         c = (struct dtv_cow *)(uintptr_t)1;
	struct dtv_cow_env       e;
	int                     error;
	struct dtv_cow_info      i;

	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	layer_drop();                                   /* the medium, the model and the counters of the test are set */
	config.block_count = 0;
	check(dtv_cow_create(&c, &config) == EINVAL && c == NULL, "a medium of no block is refused: EINVAL");
	config.block_count = MEDIUM_BLOCKS;
	config.read = NULL;
	check(dtv_cow_create(&c, &config) == EINVAL, "no read of a host is refused: EINVAL");
	config.read = host_read;
	config.max_bytes = 0;
	check(dtv_cow_create(&c, &config) == EINVAL, "no room for a chunk is refused: EINVAL");
	config.max_bytes = DTV_COW_CHUNK_SIZE - 1u;
	check(dtv_cow_create(&c, &config) == EINVAL, "less room than a chunk is refused: EINVAL");
	config.max_bytes = 64u * 1024u * 1024u;
	e = config.env;
	e.alloc = NULL;
	config.env = e;
	check(dtv_cow_create(&c, &config) == EINVAL, "no way to ask for memory is refused: EINVAL");
	config.env = test_env();
	config.block_count = UINT64_MAX - 100u;
	check(dtv_cow_create(&c, &config) == ENOMEM, "an index no single piece of memory holds is refused: ENOMEM");
	config.block_count = MEDIUM_BLOCKS;
	check(mem.count == 0 && host.calls == 0, "a refused layer keeps nothing and reads no host");

	error = dtv_cow_create(&c, &config);
	check(error == 0 && c != NULL, "the layer is made: error %d", error);
	check(c->top_count == 4u, "the index of %u blocks (%llu chunks) has %llu entries: 32 bytes", MEDIUM_BLOCKS,
	    (unsigned long long)((MEDIUM_BLOCKS + DTV_COW_CHUNK_BLOCKS - 1u) / DTV_COW_CHUNK_BLOCKS),
	    (unsigned long long)c->top_count);
	check(c->held == 0 && c->nodes == 0 && mem.count == 2 && mem.live[0].waited && mem.live[1].waited &&
	    mem.live[1].bytes == 32u,
	    "made of two pieces that waited for memory: the layer and its index of 32 bytes");
	dtv_cow_info(c, &i);
	check(i.chunks == 0 && i.chunk_limit == (64u * 1024u * 1024u) / DTV_COW_CHUNK_SIZE &&
	    i.blocks_written == 0 && i.blocks_answered == 0 && i.blocks_fetched == 0 && i.completed == 0 &&
	    i.refused == 0,
	    "a new layer keeps nothing and has done nothing; its limit is %llu chunks",
	    (unsigned long long)i.chunk_limit);
	check(i.memory == 32u + sizeof(struct dtv_cow), "a new layer holds %llu bytes: its index and itself",
	    (unsigned long long)i.memory);
	check(host.calls == 0 && !mem.held, "a new layer reads no host, and holds no lock");
	e = c->config.env;
	e.free(e.context, c->top, 32u);
	e.free(e.context, c, (uint32_t)sizeof(struct dtv_cow));
	check(mem.count == 0 && memcmp(host.medium, pristine, (size_t)host.blocks * DTV_DISK_BLOCK_SIZE) == 0,
	    "given back, and the medium is as it was");
}

static void
test_reads_of_an_empty_layer(void)
{
	uint32_t        done;

	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	read_blocks(3, 20);
	host_asked(1, 3ull, 20u);
	host_reset();
	read_blocks(0, 64);
	host_asked(1, 0ull, 64u);
	host_reset();
	read_blocks(MEDIUM_BLOCKS - 4u, 4);
	host_asked(1, MEDIUM_BLOCKS - 4ull, 4u);
	host_reset();

	done = 99u;
	check(dtv_cow_read(cow, MEDIUM_BLOCKS - 4u, 5, got, &done) == EINVAL && done == 99u,
	    "a read past the end of the medium is refused before it begins: EINVAL");
	check(dtv_cow_read(cow, MEDIUM_BLOCKS, 1, got, &done) == EINVAL, "a read that begins at the end of the medium is refused: EINVAL");
	done = 99u;
	check(dtv_cow_read(cow, 10, 0, got, &done) == 0 && done == 0, "a read of no block reads none");
	host_asked(0);

	host.fail_at = 1;
	memset(got, 0xA5, 512);
	done = 99u;
	check(dtv_cow_read(cow, 100, 8, got, &done) == EIO && done == 0 && got[0] == 0xA5,
	    "a host that fails: its error, nothing read, the buffer as it was");
	layer_drop();

	layer_make(MEDIUM_BLOCKS, 8, 64u * 1024u * 1024u, false);
	read_blocks(3, 20);
	host_asked(3, 3ull, 8u, 11ull, 8u, 19ull, 4u);         /* the pieces are cut from where the read stands */
	host_reset();
	host.fail_at = 2;
	done = 99u;
	check(dtv_cow_read(cow, 3, 20, got, &done) == EIO && done == 8,
	    "a host that fails on its second piece: EIO, the 8 blocks before read");
	layer_drop();
}

static void
test_whole_chunks(void)
{
	struct dtv_cow_info      i;

	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	write_blocks(8, 8, 0, 8);
	check(cow->held == 1 && cow->nodes == 1 && host.calls == 0, "a whole chunk written: kept, one node, no host");
	i = info();
	check(i.blocks_written == 8 && i.blocks_fetched == 0 && i.completed == 0 && i.chunks == 1,
	    "counters: 8 blocks written, none fetched, 1 chunk");
	host_reset();
	read_blocks(8, 8);
	host_asked(0);
	check(info().blocks_answered == 8, "counters: 8 blocks answered from a chunk");

	host_reset();
	read_blocks(0, 16);
	host_asked(1, 0ull, 8u);
	host_reset();
	read_blocks(4, 8);
	host_asked(1, 4ull, 4u);
	host_reset();
	read_blocks(12, 8);
	host_asked(1, 16ull, 4u);
	host_reset();

	write_blocks(16, 16, 0, 16);
	check(cow->held == 3 && cow->nodes == 1 && host.calls == 0, "two chunks in one write: kept, still one node");
	host_reset();
	read_blocks(0, 40);
	host_asked(2, 0ull, 8u, 32ull, 8u);
	layer_drop();
}

static void
test_partial_chunks(void)
{
	struct dtv_cow_info      i;
	uint32_t                done;

	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	write_blocks(2, 4, 0, 4);
	host_asked(1, 0ull, 8u);
	check(cow->held == 1, "a partial chunk is read whole from the host first, and kept once");
	i = info();
	check(i.completed == 1 && i.blocks_fetched == 8, "counters: 1 chunk completed, 8 blocks fetched");
	host_reset();
	read_blocks(0, 8);
	host_asked(0);

	host_reset();
	write_blocks(6, 2, 0, 2);
	host_asked(0);
	check(info().completed == 1, "a chunk kept is written in part without the host");

	host_reset();
	write_blocks(41, 10, 0, 10);
	host_asked(2, 40ull, 8u, 48ull, 8u);
	host_reset();
	read_blocks(40, 16);
	host_asked(0);
	check(cow->held == 3, "three chunks kept");

	host_reset();
	write_blocks(2055, 1, 0, 1);                     /* one sector, the last of chunk 256 */
	host_asked(1, 2048ull, 8u);
	host_reset();
	read_blocks(2052, 4);
	host_asked(0);

	host_reset();
	write_blocks(MEDIUM_BLOCKS - 1u, 1, 0, 1);      /* the last block: the last chunk holds four */
	host_asked(1, MEDIUM_BLOCKS - 4ull, 4u);
	host_reset();
	done = 99u;
	check(dtv_cow_write(cow, MEDIUM_BLOCKS - 2u, 4, data, &done, true) == EINVAL && done == 99u,
	    "a write past the end of the medium is refused before it begins: EINVAL");
	host_asked(0);
	read_blocks(MEDIUM_BLOCKS - 8u, 8);
	host_asked(1, MEDIUM_BLOCKS - 8ull, 4u);
	layer_drop();

	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	write_blocks(MEDIUM_BLOCKS - 4u, 4, 0, 4);      /* the whole last chunk: nothing to complete */
	host_asked(0);
	check(info().completed == 0, "the last chunk written whole: nothing completed");
	layer_drop();
}

static void
test_a_host_that_fails(void)
{
	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	host.fail_at = 1;
	write_blocks(3008, 4, EIO, 0);
	check(host.calls == 1 && cow->held == 0 && mem.count == pieces_expected(cow),
	    "the chunk that could not be completed is not kept, and its memory is given back");
	host_reset();
	read_blocks(3008, 8);
	host_asked(1, 3008ull, 8u);
	check(cow->held == 0, "still nothing kept");

	host_reset();
	host.fail_at = 1;
	write_blocks(3072, 8, 0, 8);
	host_asked(0);

	host_reset();
	host.fail_at = 2;
	write_blocks(3212, 16, EIO, 12);
	host_asked(2, 3208ull, 8u, 3224ull, 8u);
	check(cow->held == 3 && mem.count == pieces_expected(cow),
	    "a host that fails on the third chunk of a write: the two before are kept, 12 blocks written");
	host_reset();
	read_blocks(3208, 32);
	host_asked(1, 3224ull, 16u);
	layer_drop();
}

static void
test_the_limit(void)
{
	struct dtv_cow_info      i;

	layer_make(MEDIUM_BLOCKS, 0, 3u * DTV_COW_CHUNK_SIZE, false);
	i = info();
	check(i.chunk_limit == 3, "the limit is 3 chunks");
	write_blocks(8, 24, 0, 24);
	check(cow->held == 3 && host.calls == 0, "three chunks written: at the limit");
	write_blocks(32, 8, ENOSPC, 0);
	i = info();
	check(i.refused == 1 && cow->held == 3 && host.calls == 0,
	    "a fourth chunk is refused: ENOSPC, counted once, nothing read");
	write_blocks(8, 8, 0, 8);
	write_blocks(13, 3, 0, 3);
	host_asked(0);
	write_blocks(24, 16, ENOSPC, 8);
	check(cow->held == 3 && info().refused == 2, "the chunk kept is written, the next refused: 8 blocks written");
	check(mem.count == pieces_expected(cow), "no piece of memory is left over from a refusal");
	layer_drop();
}

static void
test_memory_not_at_once(void)
{
	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	mem.refused_now = 1;
	write_blocks(3200, 8, 0, 8);
	check(cow->held == 1 && cow->nodes == 1 && host.calls == 0,
	    "a node not at once there: asked for with the lock let go");
	layer_drop();

	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	mem.refused_now = 2;
	write_blocks(3200, 16, 0, 16);
	check(cow->held == 2 && cow->nodes == 1 && mem.count == pieces_expected(cow), "a node and a chunk not at once there");
	layer_drop();

	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	mem.refused_now = 1;
	mem.refused_wait = 1;
	write_blocks(3200, 8, ENOMEM, 0);
	check(cow->held == 0 && cow->nodes == 0 && host.calls == 0 && mem.count == pieces_expected(cow),
	    "memory that never comes: ENOMEM, nothing kept");
	layer_drop();

	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	write_blocks(3072, 8, 0, 8);                     /* the node of chunks 384 and 400 exists */
	mem.refused_now = 1;
	mem.refused_wait = 1;
	write_blocks(3200, 8, ENOMEM, 0);
	check(cow->held == 1 && cow->nodes == 1 && mem.count == pieces_expected(cow),
	    "a chunk whose memory never comes: ENOMEM, the chunk not kept");
	layer_drop();

	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	mem.refused_now = 2;
	mem.during_wait = another_turn_writes_the_chunk;
	write_blocks(3200, 8, 0, 8);
	mem.during_wait = NULL;
	check(cow->held == 1 && cow->nodes == 1 && mem.count == pieces_expected(cow),
	    "a chunk kept by another turn meanwhile: one chunk of it, ours given back");
	host_reset();
	read_blocks(3200, 8);
	host_asked(0);
	layer_drop();

	/* A write that must not wait for memory: the pager. */
	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	mem.during_wait = another_turn_writes_the_chunk;       /* counts the waits: there must be none */
	mem.refused_now = 2;
	{
		uint32_t        done = 99u;
		int             error = dtv_cow_write(cow, 3200, 8, data, &done, false);

		check(error == ENOMEM && done == 0 && mem.waits == 0 && cow->held == 0 && cow->nodes == 0,
		    "a write that must not wait, and a node not at once there: ENOMEM, nothing kept, no wait");
	}
	mem.refused_now = 0;
	mem.refused_wait = 100;                                  /* a waiting write would be refused: none is */
	{
		uint32_t        done = 99u;
		int             error = dtv_cow_write(cow, 3200, 8, data, &done, false);

		check(error == 0 && done == 8 && mem.waits == 0 && cow->held == 1,
		    "the same write with memory at once there: written whole, no wait");
	}
	mem.refused_wait = 0;
	mem.during_wait = NULL;
	host_reset();
	{
		uint32_t        done = 99u;
		int             error = dtv_cow_write(cow, 3208, 8, data, &done, false);

		check(error == 0 && done == 8 && cow->held == 2 && mem.waits == 0,
		    "the next chunk: no node to make, a chunk at once there: no wait");
	}
	mem.refused_now = 1;
	{
		uint32_t        done = 99u;
		int             error = dtv_cow_write(cow, 3216, 8, data, &done, false);

		check(error == ENOMEM && done == 0 && mem.waits == 0 && cow->held == 2 &&
		    mem.count == pieces_expected(cow),
		    "a chunk not at once there, and the write must not wait: ENOMEM, nothing kept");
	}
	mem.during_wait = another_turn_writes_the_chunk;
	mem.refused_now = 1;
	fill(data, 8u * DTV_DISK_BLOCK_SIZE, 7u);
	{
		uint32_t        done = 99u;
		int             error = dtv_cow_write(cow, 3216, 8, data, &done, true);

		check(error == 0 && done == 8 && mem.waits == 1 && cow->held == 3,
		    "a write that may wait does: the lock let go once, the chunk kept");
	}
	mem.during_wait = NULL;
	check(mem.count == pieces_expected(cow) && !mem.held, "and every piece of memory accounted for");
	layer_drop();
}

static void
test_the_model_at_random(void)
{
	struct dtv_cow_info      i;
	unsigned int            good_writes = 0, failed_writes = 0, failed_reads = 0;
	uint64_t                written = 0;

	layer_make(MEDIUM_BLOCKS, 0, 64u * 1024u * 1024u, false);
	for (unsigned int n = 0; n < 40000u; n++) {
		uint64_t        first = random_next() % MEDIUM_BLOCKS;
		uint32_t        count = (uint32_t)(random_next() % 600u) + 1u;
		size_t          bytes;
		uint32_t        done = 0;
		int             error;

		if (count > MEDIUM_BLOCKS - first) {
			count = (uint32_t)(MEDIUM_BLOCKS - first);
		}
		bytes = (size_t)count * DTV_DISK_BLOCK_SIZE;
		if (n % 2u != 0) {
			fill(data, bytes, n);
			if (n % 7u == 0) {
				host.fail_at = 1 + (int)(random_next() % 3u);
			}
			error = dtv_cow_write(cow, first, count, data, &done, true);
			if (error == 0) {
				check(done == count, "write %u: %llu + %u written whole (%u)", n,
				    (unsigned long long)first, count, done);
				good_writes++;
			} else {
				check(error == EIO, "write %u: error %d", n, error);
				failed_writes++;
			}
			check(done <= count, "write %u: %u blocks written of %u", n, done, count);
			if (done > 0) {
				model_written(first, done);
				written += done;
			}
		} else {
			memset(got, 0xA5, bytes);
			if (n % 11u == 0) {
				host.fail_at = 1 + (int)(random_next() % 2u);
			}
			error = dtv_cow_read(cow, first, count, got, &done);
			if (error != 0) {
				failed_reads++;
			}
			check(done <= count && (error == 0 || error == EIO) && (error == 0) == (done == count) &&
			    memcmp(got, model + (size_t)first * DTV_DISK_BLOCK_SIZE, (size_t)done * DTV_DISK_BLOCK_SIZE) == 0,
			    "read %u: %llu + %u, error %d, %u read, as the model", n, (unsigned long long)first,
			    count, error, done);
		}
	}
	i = info();
	check(cow->held == chunks_touched && i.chunks == chunks_touched,
	    "%llu chunks kept, as many as a write touched: %llu", (unsigned long long)cow->held,
	    (unsigned long long)chunks_touched);
	check(i.blocks_written == written, "%llu blocks written, as many as the model received: %llu",
	    (unsigned long long)i.blocks_written, (unsigned long long)written);
	check(i.completed <= cow->held && i.blocks_fetched >= 4u * i.completed,
	    "%llu chunks completed of %llu blocks fetched", (unsigned long long)i.completed,
	    (unsigned long long)i.blocks_fetched);
	check(i.memory == (cow->held + cow->nodes) * DTV_COW_CHUNK_SIZE + cow->top_count * sizeof(void *) +
	    sizeof(struct dtv_cow),
	    "the layer holds %llu KiB: %llu chunks, %llu nodes, an index of 32 bytes",
	    (unsigned long long)(i.memory >> 10), (unsigned long long)i.chunks, (unsigned long long)cow->nodes);
	check(failed_writes != 0 && failed_reads != 0, "the failures of the host were met: %u writes, %u reads",
	    failed_writes, failed_reads);
	check(good_writes != 0, "%u writes succeeded", good_writes);
	layer_drop();
}

static void
test_the_card_of_the_board(void)
{
	uint64_t        slices[2] = { 2048ull, 2002944ull };    /* BOOT and TVOS: logs/uart_20261207-141537.log, entries 1 and 2 */

	layer_make(CARD_BLOCKS, 0, 2ull * 1024ull * 1024ull * 1024ull, true);
	check(cow->top_count == 7457u && mem.live[1].bytes == 7457u * 8u,
	    "the card: %llu chunks, an index of %llu entries (%u bytes)",
	    (unsigned long long)((CARD_BLOCKS + DTV_COW_CHUNK_BLOCKS - 1u) / DTV_COW_CHUNK_BLOCKS),
	    (unsigned long long)cow->top_count, 7457u * 8u);
	check(info().chunk_limit == (2ull * 1024ull * 1024ull * 1024ull) / DTV_COW_CHUNK_SIZE,
	    "the limit of 2 GiB is %llu chunks", (unsigned long long)info().chunk_limit);
	for (unsigned int s = 0; s < 2u; s++) {
		check(slices[s] % DTV_COW_CHUNK_BLOCKS == 0, "slice %u begins at block %llu: on the lines of a chunk",
		    s + 1u, (unsigned long long)slices[s]);
	}
	write_blocks(slices[1] + 2u, 2, 0, 2);                                     /* the volume header: two KiB at byte 1024 */
	host_asked(1, slices[1], 8u);
	check(info().completed == 1, "the volume header completes its chunk: one read of the host");
	host_reset();
	for (uint64_t c = 1u; c <= 16384u; c++) {      /* 64 MiB as a file system writes: allocation blocks, nodes, pages */
		write_blocks(slices[1] + c * DTV_COW_CHUNK_BLOCKS, DTV_COW_CHUNK_BLOCKS, 0, DTV_COW_CHUNK_BLOCKS);
	}
	host_asked(0);
	check(info().completed == 1 && info().chunks == 16385u,
	    "64 MiB written on the lines of the file system: no host, %llu chunks kept with the first",
	    (unsigned long long)info().chunks);

	host_reset();
	{
		uint64_t        first = slices[1] + 8u;              /* the first chunk after the volume header */
		uint32_t        done = 0;
		int             error = dtv_cow_read(cow, slices[0], 8, got, &done); /* BOOT, never written: the host */

		check(error == 0 && done == 8 && host.calls == 1, "a read of what was never written: the host");
		host_reset();
		error = dtv_cow_read(cow, first, 8, got, &done);
		fill(data, DTV_COW_CHUNK_SIZE, first * 31u + 8u);  /* what write_blocks() put there */
		check(error == 0 && done == 8 && host.calls == 0 &&
		    memcmp(got, data, DTV_COW_CHUNK_SIZE) == 0,
		    "a chunk of what was written reads back as written, without the host");
	}
	layer_drop();
}

int
main(int argc, char **argv)
{
	verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
	data = malloc(1024u * 1024u);
	got = malloc(1024u * 1024u);
	check(data != NULL && got != NULL, "the host has two buffers of 1 MiB");

	test_configuration();
	test_reads_of_an_empty_layer();
	test_whole_chunks();
	test_partial_chunks();
	test_a_host_that_fails();
	test_the_limit();
	test_memory_not_at_once();
	test_the_model_at_random();
	test_the_card_of_the_board();

	check(!mem.held && mem.count == 0, "at the end: the lock is not held and no piece of memory is alive");
	free(host.medium);
	free(pristine);
	free(model);
	free(touched);
	free(data);
	free(got);
	printf("%u checks, %u failed\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
