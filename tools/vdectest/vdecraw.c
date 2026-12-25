/*
 * vdecraw - raw V4L2 test of the meson-vdec decoder, without Android's media stack.
 *
 *   vdecraw guard FILE [FRAMES]                    do the frames fit into their buffers?
 *   vdecraw leak  FILE SECONDS                     loop one stream, print the video memory
 *   vdecraw speed FILE SECONDS                     how many frames per second can the hardware do?
 *   vdecraw stress LIST SECONDS MIN_MS MAX_MS [kill|stop|mix] [SEED]
 *                                                  start and end sessions at random moments
 *
 * FILE: *.h264 / *.hevc (Annex B with access unit delimiters) or *.ivf (VP9), see mkclips.sh.
 * LIST: a text file with one FILE per line.
 *
 * stress writes every step to the kernel log. After a lock-up the last ones can be read from
 * /sys/fs/pstore/console-ramoops-0. Exit status: 0 good, 1 something was found, 2 cannot run.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/videodev2.h>

#define OUT		V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
#define CAP		V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
#define PATTERN		0xa5
#define ALIGN(x, a)	(((x) + (a) - 1) / (a) * (a))

enum kind { H264, HEVC, VP9 };

struct clip {
	enum kind kind;
	char name[160];
	uint8_t *data;
	size_t size;
};

struct decoder {
	int fd;
	const struct clip *clip;
	size_t pos;
	int loop;			/* start again at the end of the stream */
	int fill;			/* fill the picture buffers with PATTERN */
	void *out[8];
	size_t out_len;
	int n_out;
	struct {
		void *p[2];
		size_t len[2];
	} cap[32];
	int n_cap;
	int width, height;
	int changes;
	int64_t time_us;
};

static int kmsg = -1;

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* to the terminal, and to the kernel log when that is open */
static void say(const char *fmt, ...)
{
	char line[256];
	va_list args;
	int n;

	va_start(args, fmt);
	n = vsnprintf(line, sizeof(line), fmt, args);
	va_end(args);
	if (kmsg < 0) {
		printf("%s\n", line);
		return;
	}
	dprintf(kmsg, "<4>h96stress: %.*s\n", n, line);
}

static int try_ioctl(int fd, unsigned long request, void *arg)
{
	int ret;

	do
		ret = ioctl(fd, request, arg);
	while (ret < 0 && errno == EINTR);
	return ret;
}

static void must(int fd, unsigned long request, void *arg, const char *what)
{
	if (try_ioctl(fd, request, arg) < 0) {
		say("%s failed: %s", what, strerror(errno));
		_exit(2);
	}
}
#define MUST(fd, request, arg) must(fd, request, arg, #request)

static int load(struct clip *c, const char *name)
{
	const char *ext = strrchr(name, '.');
	FILE *f = fopen(name, "rb");

	if (!f || !ext) {
		perror(name);
		return -1;
	}
	c->kind = !strcmp(ext, ".h264") ? H264 : !strcmp(ext, ".hevc") ? HEVC : VP9;
	snprintf(c->name, sizeof(c->name), "%s", name);
	fseek(f, 0, SEEK_END);
	c->size = ftell(f);
	rewind(f);
	c->data = malloc(c->size);
	if (!c->data || fread(c->data, 1, c->size, f) != c->size) {
		perror(name);
		return -1;
	}
	fclose(f);
	return 0;
}

/* one access unit (H.264, HEVC: up to the next delimiter) or one IVF packet; 0 = end */
static size_t next_packet(struct decoder *d, const uint8_t **packet)
{
	const uint8_t *es = d->clip->data;
	size_t len = d->clip->size, start, i;
	uint32_t n;

	if (d->clip->kind == VP9) {
		if (!d->pos)
			d->pos = 32;		/* file header */
		if (d->pos + 12 > len) {
			if (!d->loop)
				return 0;
			d->pos = 32;
		}
		memcpy(&n, es + d->pos, 4);
		*packet = es + d->pos + 12;
		d->pos += 12 + n;
		return n;
	}

	if (d->pos >= len) {
		if (!d->loop)
			return 0;
		d->pos = 0;
	}
	start = d->pos;
	for (i = start + 5; i + 4 < len; i++) {
		if (es[i] || es[i + 1] || es[i + 2] || es[i + 3] != 1)
			continue;
		if (d->clip->kind == H264 ? (es[i + 4] & 31) == 9 :
					    ((es[i + 4] >> 1) & 63) == 35)
			break;
	}
	if (i + 4 >= len)
		i = len;
	*packet = es + start;
	d->pos = i;
	return i - start;
}

static int queue_output(struct decoder *d, int index)
{
	struct v4l2_plane plane = { 0 };
	struct v4l2_buffer b = { .type = OUT, .memory = V4L2_MEMORY_MMAP, .index = index,
				 .length = 1, .m.planes = &plane };
	const uint8_t *packet;
	size_t n = next_packet(d, &packet);

	if (!n)
		return 0;
	if (n > d->out_len) {
		say("a packet of %zu bytes is larger than the buffers", n);
		_exit(2);
	}
	memcpy(d->out[index], packet, n);
	plane.bytesused = n;
	d->time_us += 40000;
	b.timestamp.tv_sec = d->time_us / 1000000;
	b.timestamp.tv_usec = d->time_us % 1000000;
	MUST(d->fd, VIDIOC_QBUF, &b);
	return 1;
}

static void queue_capture(struct decoder *d, int index)
{
	struct v4l2_plane planes[2] = { 0 };
	struct v4l2_buffer b = { .type = CAP, .memory = V4L2_MEMORY_MMAP, .index = index,
				 .length = 2, .m.planes = planes };

	MUST(d->fd, VIDIOC_QBUF, &b);
}

static void stream(struct decoder *d, int type, int on)
{
	if (on)
		MUST(d->fd, VIDIOC_STREAMON, &type);
	else
		MUST(d->fd, VIDIOC_STREAMOFF, &type);
}

static void allocate_capture(struct decoder *d, int width, int height, int count)
{
	struct v4l2_requestbuffers r = { .type = CAP, .memory = V4L2_MEMORY_MMAP };
	struct v4l2_format f = { .type = CAP };
	int i, k;

	for (i = 0; i < d->n_cap; i++)
		for (k = 0; k < 2; k++)
			munmap(d->cap[i].p[k], d->cap[i].len[k]);
	MUST(d->fd, VIDIOC_REQBUFS, &r);

	f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12M;
	f.fmt.pix_mp.width = width;
	f.fmt.pix_mp.height = height;
	MUST(d->fd, VIDIOC_S_FMT, &f);
	r.count = count;
	MUST(d->fd, VIDIOC_REQBUFS, &r);
	d->n_cap = r.count > 32 ? 32 : r.count;

	for (i = 0; i < d->n_cap; i++) {
		struct v4l2_plane planes[2] = { 0 };
		struct v4l2_buffer b = { .type = CAP, .memory = V4L2_MEMORY_MMAP, .index = i,
					 .length = 2, .m.planes = planes };

		MUST(d->fd, VIDIOC_QUERYBUF, &b);
		for (k = 0; k < 2; k++) {
			void *p = mmap(NULL, planes[k].length, PROT_READ | PROT_WRITE, MAP_SHARED,
				       d->fd, planes[k].m.mem_offset);

			if (p == MAP_FAILED) {
				say("mmap: %s", strerror(errno));
				_exit(2);
			}
			d->cap[i].p[k] = p;
			d->cap[i].len[k] = planes[k].length;
			if (d->fill)
				memset(p, PATTERN, planes[k].length);
		}
		queue_capture(d, i);
	}
}

/*
 * The hardware writes whole macroblock rows, 32-byte aligned lines apart. There is no IOMMU:
 * what does not fit lands in memory that belongs to somebody else.
 */
static size_t needed(const struct decoder *d)
{
	return (size_t)ALIGN(d->width, 32) * ALIGN(d->height, 16);
}

static void check_buffers(const struct decoder *d)
{
	size_t need = needed(d);

	if (d->cap[0].len[0] >= need && d->cap[0].len[1] >= need / 2)
		return;
	say("%s: %dx%d needs %zu + %zu bytes, the driver gave %zu + %zu: TOO SMALL, not decoding",
	    d->clip->name, d->width, d->height, need, need / 2, d->cap[0].len[0], d->cap[0].len[1]);
	_exit(1);
}

static void start(struct decoder *d, const struct clip *clip)
{
	struct v4l2_event_subscription s = { .type = V4L2_EVENT_SOURCE_CHANGE };
	struct v4l2_requestbuffers r = { .type = OUT, .memory = V4L2_MEMORY_MMAP, .count = 6 };
	struct v4l2_format f = { .type = OUT };
	int i;

	d->clip = clip;
	d->fd = open("/dev/video0", O_RDWR | O_NONBLOCK);
	if (d->fd < 0) {
		say("/dev/video0: %s (is Android's own player holding it?)", strerror(errno));
		_exit(2);
	}
	MUST(d->fd, VIDIOC_SUBSCRIBE_EVENT, &s);
	f.fmt.pix_mp.pixelformat = clip->kind == H264 ? V4L2_PIX_FMT_H264 :
				   clip->kind == HEVC ? V4L2_PIX_FMT_HEVC : V4L2_PIX_FMT_VP9;
	f.fmt.pix_mp.width = 320;
	f.fmt.pix_mp.height = 240;
	f.fmt.pix_mp.num_planes = 1;
	f.fmt.pix_mp.plane_fmt[0].sizeimage = 4 << 20;
	MUST(d->fd, VIDIOC_S_FMT, &f);
	MUST(d->fd, VIDIOC_REQBUFS, &r);
	d->n_out = r.count > 8 ? 8 : r.count;
	for (i = 0; i < d->n_out; i++) {
		struct v4l2_plane plane = { 0 };
		struct v4l2_buffer b = { .type = OUT, .memory = V4L2_MEMORY_MMAP, .index = i,
					 .length = 1, .m.planes = &plane };

		MUST(d->fd, VIDIOC_QUERYBUF, &b);
		d->out_len = plane.length;
		d->out[i] = mmap(NULL, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd,
				 plane.m.mem_offset);
	}
	/* like Codec2: provisional buffers first, the real ones after the SOURCE_CHANGE event */
	allocate_capture(d, 256, 144, 4);
	for (i = 0; i < d->n_out; i++)
		queue_output(d, i);
	stream(d, OUT, 1);
	stream(d, CAP, 1);
}

/* Returns the index of a finished picture, -1 = nothing yet, -2 = the decoder gave up. */
static int step(struct decoder *d)
{
	struct pollfd p = { .fd = d->fd, .events = POLLIN | POLLOUT | POLLPRI };
	struct v4l2_plane planes[2] = { 0 };
	struct v4l2_buffer b = { .type = OUT, .memory = V4L2_MEMORY_MMAP, .length = 1,
				 .m.planes = planes };
	struct v4l2_event e;

	if (poll(&p, 1, 50) <= 0)
		return -1;
	if ((p.revents & POLLERR) && !(p.revents & (POLLIN | POLLOUT | POLLPRI)))
		return -2;

	while (!try_ioctl(d->fd, VIDIOC_DQEVENT, &e)) {
		struct v4l2_format f = { .type = CAP };

		if (e.type != V4L2_EVENT_SOURCE_CHANGE)
			continue;
		MUST(d->fd, VIDIOC_G_FMT, &f);
		d->width = f.fmt.pix_mp.width;
		d->height = f.fmt.pix_mp.height;
		d->changes++;
		stream(d, CAP, 0);
		allocate_capture(d, d->width, d->height, 16);
		if (d->fill)
			check_buffers(d);
		stream(d, CAP, 1);
	}
	if (!try_ioctl(d->fd, VIDIOC_DQBUF, &b))
		queue_output(d, b.index);

	memset(planes, 0, sizeof(planes));
	b = (struct v4l2_buffer){ .type = CAP, .memory = V4L2_MEMORY_MMAP, .length = 2,
				  .m.planes = planes };
	if (try_ioctl(d->fd, VIDIOC_DQBUF, &b)) {
		usleep(2000);
		return -1;
	}
	if (b.flags & V4L2_BUF_FLAG_ERROR) {
		queue_capture(d, b.index);
		return -1;
	}
	return b.index;
}

static size_t written(struct decoder *d, int index, int plane)
{
	const uint8_t *p = d->cap[index].p[plane];
	size_t end = d->cap[index].len[plane];

	while (end && p[end - 1] == PATTERN)
		end--;
	return end;
}

static int guard(const char *name, int want)
{
	struct decoder d = { .fill = 1 };
	size_t luma = 0, chroma = 0;
	struct clip clip;
	int frames = 0, i;
	double quiet;

	if (load(&clip, name))
		return 2;
	start(&d, &clip);
	for (quiet = now(); frames < want && now() < quiet + 4;) {
		i = step(&d);
		if (i == -2) {
			say("the decoder stopped with an error");
			break;
		}
		if (i < 0)
			continue;
		quiet = now();
		frames++;
		if (written(&d, i, 0) > luma)
			luma = written(&d, i, 0);
		if (written(&d, i, 1) > chroma)
			chroma = written(&d, i, 1);
		queue_capture(&d, i);
	}
	if (!frames) {
		say("%s: no picture at all, %d size changes", name, d.changes);
		return 1;
	}
	say("%s: %d frames of %dx%d, buffers %zu + %zu, last byte written %zu + %zu: ok", name, frames,
	    d.width, d.height, d.cap[0].len[0], d.cap[0].len[1], luma, chroma);
	return 0;
}

static long meminfo(const char *key)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char name[64];
	long kb;

	while (f && fscanf(f, "%63s %ld kB\n", name, &kb) == 2)
		if (!strcmp(name, key)) {
			fclose(f);
			return kb;
		}
	if (f)
		fclose(f);
	return -1;
}

static int leak(const char *name, int seconds)
{
	long before, during, after, frames = 0;
	struct decoder d = { .loop = 1 };
	struct clip clip;
	double end;
	int i;

	if (load(&clip, name))
		return 2;
	before = meminfo("CmaFree:");
	start(&d, &clip);
	for (end = now() + seconds; now() < end;) {
		i = step(&d);
		if (i == -2) {
			say("the decoder stopped with an error");
			break;
		}
		if (i < 0)
			continue;
		frames++;
		queue_capture(&d, i);
	}
	during = meminfo("CmaFree:");
	for (i = 0; i < d.n_cap; i++) {
		munmap(d.cap[i].p[0], d.cap[i].len[0]);
		munmap(d.cap[i].p[1], d.cap[i].len[1]);
	}
	for (i = 0; i < d.n_out; i++)
		munmap(d.out[i], d.out_len);
	close(d.fd);
	usleep(500000);
	after = meminfo("CmaFree:");
	say("%s: %ld frames, %d sizes; CmaFree %ld kB before, %ld while decoding, %ld after closing: %ld kB missing, %ld per change",
	    name, frames, d.changes, before, during, after, before - after,
	    d.changes ? (before - after) / d.changes : 0);
	return 0;
}

/* The hardware alone: nothing reads the pictures, nothing shows them, no clock slows it down. */
static int speed(const char *name, int seconds)
{
	double first = 0, last = 0, longest = 0, t;
	struct decoder d = { .loop = 1 };
	struct clip clip;
	long frames = 0;
	int i;

	if (load(&clip, name))
		return 2;
	start(&d, &clip);
	for (t = now(); now() < t + seconds;) {
		i = step(&d);
		if (i == -2) {
			say("the decoder stopped with an error");
			return 1;
		}
		if (i < 0)
			continue;
		if (!frames++)
			first = last = now();
		if (now() - last > longest)
			longest = now() - last;
		last = now();
		queue_capture(&d, i);
	}
	if (frames < 2) {
		say("%s: no pictures", name);
		return 1;
	}
	say("%s: %dx%d, %ld frames, %.1f per second, longest pause %.0f ms", name, d.width, d.height,
	    frames, (frames - 1) / (last - first), longest * 1000);
	return 0;
}

static void session(const struct clip *clip, int ms, int stop, long *frames)
{
	struct decoder d = { .loop = 1 };
	double end = now() + ms / 1000.0;
	int i;

	start(&d, clip);
	while (!stop || now() < end) {
		i = step(&d);
		if (i == -2) {
			say("the decoder stopped with an error");
			_exit(1);
		}
		if (i < 0)
			continue;
		++*frames;
		queue_capture(&d, i);
	}
	stream(&d, CAP, 0);
	stream(&d, OUT, 0);
	close(d.fd);
	_exit(0);
}

static int stress(const char *list, int seconds, int lo, int hi, const char *mode, unsigned int seed)
{
	long *frames = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	long cycles = 0, total = 0, empty = 0, errors = 0;
	static struct clip clips[64];
	double begin = now();
	char name[160];
	FILE *f = fopen(list, "r");
	int n = 0;

	if (!f || frames == MAP_FAILED || hi < lo) {
		perror(list);
		return 2;
	}
	while (n < 64 && fscanf(f, "%159s", name) == 1)
		if (load(&clips[n++], name))
			return 2;
	fclose(f);
	if (!n)
		return 2;
	kmsg = open("/dev/kmsg", O_WRONLY);
	srand(seed);
	while (now() < begin + seconds) {
		struct clip *c = &clips[rand() % n];
		int ms = lo + rand() % (hi - lo + 1), status = 0;
		int stop = !strcmp(mode, "stop") || (!strcmp(mode, "mix") && (rand() & 1));
		const char *base = strrchr(c->name, '/');
		double limit;
		pid_t pid;

		*frames = 0;
		say("%ld %s %d ms %s", cycles, base ? base + 1 : c->name, ms, stop ? "stop" : "kill");
		pid = fork();
		if (!pid)
			session(c, ms, stop, frames);
		if (stop) {
			for (limit = now() + ms / 1000.0 + 4; !waitpid(pid, &status, WNOHANG);) {
				if (now() < limit) {
					usleep(1000);
					continue;
				}
				say("STUCK");
				kill(pid, SIGKILL);
				waitpid(pid, &status, 0);
				errors++;
				break;
			}
		} else {
			usleep(ms * 1000);
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
		}
		if (WIFEXITED(status) && WEXITSTATUS(status))
			errors++;
		say("%ld ended, %ld frames", cycles, *frames);
		total += *frames;
		if (!*frames && ms > 600)
			empty++;
		cycles++;
	}
	printf("%ld sessions, %ld frames, %ld long ones without a frame, %ld errors, %.0f s, seed %u\n",
	       cycles, total, empty, errors, now() - begin, seed);
	return empty || errors;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc >= 3 && !strcmp(argv[1], "guard"))
		return guard(argv[2], argc > 3 ? atoi(argv[3]) : 40);
	if (argc >= 4 && !strcmp(argv[1], "leak"))
		return leak(argv[2], atoi(argv[3]));
	if (argc >= 4 && !strcmp(argv[1], "speed"))
		return speed(argv[2], atoi(argv[3]));
	if (argc >= 6 && !strcmp(argv[1], "stress"))
		return stress(argv[2], atoi(argv[3]), atoi(argv[4]), atoi(argv[5]),
			      argc > 6 ? argv[6] : "kill",
			      argc > 7 ? (unsigned int)atoi(argv[7]) : (unsigned int)time(NULL));
	fprintf(stderr, "vdecraw guard FILE [FRAMES] | leak FILE SECONDS | speed FILE SECONDS | stress LIST SECONDS MIN_MS MAX_MS [kill|stop|mix] [SEED]\n");
	return 2;
}
