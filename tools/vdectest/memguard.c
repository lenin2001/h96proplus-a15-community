/*
 * memguard - owns memory filled with a known pattern and reports everybody else's writes.
 *
 *   memguard MEGABYTES SECONDS [RECYCLE_MS]
 *
 * A DMA master without an IOMMU (the video decoder of this SoC) can write anywhere. Run this
 * next to it: every page whose content changed is reported with its physical address and the
 * bytes found there. Video data looks like video data. Four megabytes are given back and taken
 * anew every RECYCLE_MS (1500), so that the guard wanders through the memory. Needs root for the
 * physical addresses. Exit status: 0 nothing found, 1 foreign writes.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PAGE	4096ul
#define CHUNK	(4ul << 20)
#define WORDS	(PAGE / 8)
#define THREADS	3

struct chunk {
	uint64_t *mem;
	uint64_t generation;
	pthread_mutex_t lock;
};

static struct chunk *chunks;
static int count, pagemap;
static volatile int stop;
static uint64_t generations = 1, bad_pages, passes;
static pthread_mutex_t print_lock = PTHREAD_MUTEX_INITIALIZER;

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static uint64_t pattern(uint64_t generation, uint64_t word)
{
	return (generation * 0x9e3779b97f4a7c15ull) ^ (word * 0xc2b2ae3d27d4eb4full) ^
	       0xf00dface12345678ull;
}

static uint64_t physical(const void *p)
{
	uint64_t entry = 0;

	if (pread(pagemap, &entry, 8, ((uintptr_t)p / PAGE) * 8) != 8 || !(entry >> 63))
		return 0;
	return (entry & ((1ull << 55) - 1)) * PAGE;
}

static void fill(struct chunk *c)
{
	uint64_t w;

	c->mem = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (c->mem == MAP_FAILED) {
		perror("mmap");
		exit(2);
	}
	madvise(c->mem, CHUNK, MADV_NOHUGEPAGE);
	c->generation = __sync_fetch_and_add(&generations, 1);
	for (w = 0; w < CHUNK / 8; w++)
		c->mem[w] = pattern(c->generation, w);
}

static void check(struct chunk *c)
{
	uint64_t page;

	for (page = 0; page < CHUNK / PAGE; page++) {
		uint64_t *w = c->mem + page * WORDS;
		int first = -1, last = -1, wrong = 0;
		const unsigned char *b;
		unsigned int i;

		for (i = 0; i < WORDS; i++) {
			if (w[i] == pattern(c->generation, page * WORDS + i))
				continue;
			if (first < 0)
				first = i;
			last = i;
			wrong++;
		}
		if (!wrong)
			continue;
		pthread_mutex_lock(&print_lock);
		bad_pages++;
		printf("BAD page %09llx: %d words from %d to %d:",
		       (unsigned long long)physical(w), wrong, first, last);
		for (i = 0, b = (const unsigned char *)(w + first); i < 24; i++)
			printf(" %02x", b[i]);
		printf("\n");
		pthread_mutex_unlock(&print_lock);
		for (i = 0; i < WORDS; i++)
			w[i] = pattern(c->generation, page * WORDS + i);
	}
}

static void *checker(void *arg)
{
	long id = (long)arg;
	int i;

	while (!stop) {
		for (i = id; i < count && !stop; i += THREADS) {
			pthread_mutex_lock(&chunks[i].lock);
			check(&chunks[i]);
			pthread_mutex_unlock(&chunks[i].lock);
			usleep(2000);
		}
		__sync_fetch_and_add(&passes, 1);
	}
	return NULL;
}

int main(int argc, char **argv)
{
	int recycle = argc > 3 ? atoi(argv[3]) : 1500, i, fd;
	pthread_t threads[THREADS];
	double end;

	if (argc < 3 || atoi(argv[1]) < 4 * THREADS) {
		fprintf(stderr, "memguard MEGABYTES SECONDS [RECYCLE_MS]\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	/* Android may take this memory back whenever it needs it: this process goes first */
	fd = open("/proc/self/oom_score_adj", O_WRONLY);
	if (fd >= 0) {
		if (write(fd, "1000", 4) != 4)
			perror("oom_score_adj");
		close(fd);
	}
	pagemap = open("/proc/self/pagemap", O_RDONLY);
	count = atoi(argv[1]) / 4;
	chunks = calloc(count, sizeof(*chunks));
	for (i = 0; i < count; i++) {
		pthread_mutex_init(&chunks[i].lock, NULL);
		fill(&chunks[i]);
	}
	printf("guarding %d MB\n", count * 4);
	for (i = 0; i < THREADS; i++)
		pthread_create(&threads[i], NULL, checker, (void *)(long)i);
	for (end = now() + atoi(argv[2]), i = 0; now() < end; i = (i + 1) % count) {
		usleep(recycle * 1000);
		pthread_mutex_lock(&chunks[i].lock);
		check(&chunks[i]);
		munmap(chunks[i].mem, CHUNK);
		fill(&chunks[i]);
		pthread_mutex_unlock(&chunks[i].lock);
	}
	stop = 1;
	for (i = 0; i < THREADS; i++)
		pthread_join(threads[i], NULL);
	printf("done: %llu pages with foreign writes, %llu passes\n", (unsigned long long)bad_pages,
	       (unsigned long long)passes);
	return bad_pages ? 1 : 0;
}
