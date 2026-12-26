/*
 * vdecraw - raw V4L2 test of the meson-vdec decoder, without Android's media stack.
 *
 *   vdecraw guard FILE [FRAMES] [half] [cap=N]     do the frames fit into their buffers?
 *   vdecraw leak  FILE SECONDS [dma] [half]        loop one stream, print the video memory
 *   vdecraw speed FILE SECONDS [dma] [half] [cap=N]
 *                                                  how many frames per second can the hardware do?
 *                                                  dma: into buffers of the display
 *   vdecraw frames FILE [dma] [swap] [half] [hold=N] [pause=N:MS] [cap=N]
 *                                                  the checksums of every picture, for pixels.py raw
 *             dma    into buffers of the display, both planes in one piece, as Android does it
 *             swap   dma, and the buffers change places all the time, as after a new Surface
 *             half   the decoder writes the pictures at half their size (kernel 0083)
 *             hold   the last N pictures come back late: does the decoder wait for them?
 *             pause  after N pictures none comes back for so many milliseconds; the rest of the
 *                    stream is fed in the meantime: is the end reported too early?
 *             cap    number of buffers, 16 if not given
 *             save   write the pictures into this file as well (NV12 without padding)
 *   vdecraw long FILE [GIB]                        feed 5 GiB in one go: the positions in the stream
 *                                                  start again after 4. FILE must have no B pictures,
 *                                                  every packet is filled up to 3.5 MB
 *   vdecraw stress LIST SECONDS MIN_MS MAX_MS [kill|stop|mix] [SEED]
 *                                                  start and end sessions at random moments
 *
 * FILE: *.h264 / *.hevc (Annex B with access unit delimiters) or *.ivf (VP9), see mkclips.sh.
 * LIST: a text file with one FILE per line.
 *
 * stress writes every step to the kernel log. After a lock-up the last ones can be read from
 * /sys/fs/pstore/console-ramoops-0. Exit status: 0 good, 1 something was found, 2 cannot run.
 */
#pragma GCC target("+crc")
#include <arm_acle.h>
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
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <linux/dma-buf.h>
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

struct picture {			/* a buffer of the display */
	int fd;
	uint32_t handle;
	uint8_t *p;
	size_t size;
};

struct decoder {
	int fd;
	const struct clip *clip;
	size_t pos;
	int loop;			/* start again at the end of the stream */
	int fill;			/* fill the picture buffers with PATTERN */
	int cached;			/* the pictures are read: ask for cached memory */
	int want_cap;			/* number of picture buffers, 0 = 16 */
	void *out[8];
	size_t out_len;
	int n_out;
	int queued_out;			/* packets the driver has not finished yet */
	struct {
		void *p[2];
		size_t len[2];
	} cap[32];
	int n_cap;
	int cap_memory;
	int stride, chroma_stride;
	int width, height;
	int changes;
	int64_t time_us;
	int64_t picture_us;		/* time stamp of the last picture */
	int last;			/* the driver has reported the end of the stream */

	size_t fill_to;			/* put filler into every packet up to this size */
	uint64_t fed;

	int dma, swap;
	int drm;
	int half, full_width, full_height;	/* asked for, and the size of the stream then */
	FILE *save;
	struct picture pool[40];
	int n_pool;
	int slot[32];			/* V4L2 buffer -> pool */
	int spare[40], n_spare;		/* oldest first */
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
	if (d->fill_to > n + 8 && d->clip->kind != VP9) {
		uint8_t *p = (uint8_t *)d->out[index] + n;

		/* a NAL unit of filler data: decoders skip it */
		memcpy(p, "\0\0\0\1", 4);
		p += 4;
		if (d->clip->kind == HEVC) {
			*p++ = 38 << 1;
			*p++ = 1;
		} else {
			*p++ = 12;
		}
		memset(p, 0xff, (uint8_t *)d->out[index] + d->fill_to - 1 - p);
		((uint8_t *)d->out[index])[d->fill_to - 1] = 0x80;
		n = d->fill_to;
	}
	d->fed += n;
	plane.bytesused = n;
	d->time_us += 40000;
	b.timestamp.tv_sec = d->time_us / 1000000;
	b.timestamp.tv_usec = d->time_us % 1000000;
	MUST(d->fd, VIDIOC_QBUF, &b);
	d->queued_out++;
	return 1;
}

static void queue_capture(struct decoder *d, int index)
{
	struct v4l2_plane planes[2] = { 0 };
	struct v4l2_buffer b = { .type = CAP, .memory = d->cap_memory, .index = index,
				 .length = 2, .m.planes = planes };

	if (d->cap_memory == V4L2_MEMORY_DMABUF) {
		if (d->swap && d->n_spare) {
			int old = d->slot[index];

			d->slot[index] = d->spare[0];
			memmove(d->spare, d->spare + 1, --d->n_spare * sizeof(int));
			d->spare[d->n_spare++] = old;
		}
		/* the chroma is behind the luma: the first plane has to announce everything */
		planes[0].m.fd = planes[1].m.fd = d->pool[d->slot[index]].fd;
		planes[0].length = d->pool[d->slot[index]].size;
		planes[1].length = d->cap[index].len[1];
	}
	MUST(d->fd, VIDIOC_QBUF, &b);
}

/* What Android's gralloc does: one contiguous buffer of the display driver per picture. */
static void allocate_pool(struct decoder *d, int count, size_t size)
{
	int i;

	if (!d->drm) {
		for (i = 0; i < 4; i++) {
			struct drm_mode_create_dumb c = { .width = 64, .height = 64, .bpp = 8 };
			struct drm_gem_close g = { 0 };
			char name[32];

			snprintf(name, sizeof(name), "/dev/dri/card%d", i);
			d->drm = open(name, O_RDWR | O_CLOEXEC);
			if (d->drm < 0)
				continue;
			if (!try_ioctl(d->drm, DRM_IOCTL_MODE_CREATE_DUMB, &c)) {
				g.handle = c.handle;
				MUST(d->drm, DRM_IOCTL_GEM_CLOSE, &g);
				break;
			}
			close(d->drm);
		}
		if (i == 4) {
			say("no display driver that gives buffers");
			_exit(2);
		}
	}
	for (i = 0; i < d->n_pool; i++) {
		struct drm_gem_close g = { .handle = d->pool[i].handle };

		munmap(d->pool[i].p, d->pool[i].size);
		close(d->pool[i].fd);
		MUST(d->drm, DRM_IOCTL_GEM_CLOSE, &g);
	}
	for (i = 0; i < count; i++) {
		struct drm_mode_create_dumb c = { .width = 4096, .height = (size + 4095) / 4096,
						  .bpp = 8 };
		struct drm_prime_handle h = { .flags = DRM_CLOEXEC | DRM_RDWR };

		MUST(d->drm, DRM_IOCTL_MODE_CREATE_DUMB, &c);
		h.handle = c.handle;
		MUST(d->drm, DRM_IOCTL_PRIME_HANDLE_TO_FD, &h);
		d->pool[i] = (struct picture){ .fd = h.fd, .handle = c.handle, .size = c.size };
		d->pool[i].p = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, h.fd, 0);
		if (d->pool[i].p == MAP_FAILED) {
			say("mmap: %s", strerror(errno));
			_exit(2);
		}
	}
	d->n_pool = count;
}

static void stream(struct decoder *d, int type, int on)
{
	if (on)
		MUST(d->fd, VIDIOC_STREAMON, &type);
	else
		MUST(d->fd, VIDIOC_STREAMOFF, &type);
}

static void allocate_capture(struct decoder *d, int width, int height, int count, int memory)
{
	struct v4l2_requestbuffers r = { .type = CAP, .memory = V4L2_MEMORY_MMAP };
	struct v4l2_format f = { .type = CAP };
	int i, k;

	for (i = 0; i < d->n_cap; i++)
		for (k = 0; k < 2; k++)
			if (d->cap[i].p[k])
				munmap(d->cap[i].p[k], d->cap[i].len[k]);
	memset(d->cap, 0, sizeof(d->cap));
	if (d->cap_memory)
		r.memory = d->cap_memory;
	MUST(d->fd, VIDIOC_REQBUFS, &r);

	f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12M;
	f.fmt.pix_mp.width = width;
	f.fmt.pix_mp.height = height;
	MUST(d->fd, VIDIOC_S_FMT, &f);
	if (d->full_width) {
		struct v4l2_selection from = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
					       .target = V4L2_SEL_TGT_CROP };
		struct v4l2_selection to = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
					     .target = V4L2_SEL_TGT_COMPOSE };

		/* an older kernel takes every size, and writes the whole picture all the same */
		if (try_ioctl(d->fd, VIDIOC_G_SELECTION, &from) ||
		    try_ioctl(d->fd, VIDIOC_G_SELECTION, &to) ||
		    from.r.width != (unsigned int)d->full_width ||
		    from.r.height != (unsigned int)d->full_height ||
		    to.r.width != (unsigned int)width || to.r.height != (unsigned int)height) {
			say("%s: the driver cannot write %dx%d at half its size", d->clip->name,
			    d->full_width, d->full_height);
			_exit(3);
		}
	}
	d->stride = f.fmt.pix_mp.plane_fmt[0].bytesperline;
	d->chroma_stride = f.fmt.pix_mp.plane_fmt[1].bytesperline;
	r.count = count;
	r.memory = d->cap_memory = memory;
	if (d->cached && memory == V4L2_MEMORY_MMAP)
		r.flags = V4L2_MEMORY_FLAG_NON_COHERENT;
	MUST(d->fd, VIDIOC_REQBUFS, &r);
	d->n_cap = r.count > 32 ? 32 : r.count;

	if (memory == V4L2_MEMORY_DMABUF) {
		size_t size = (size_t)ALIGN(width, 64) * ALIGN(height, 32) * 3 / 2;

		if (d->stride != ALIGN(width, 64)) {
			say("%dx%d: the display wants other rows than the decoder writes", width,
			    height);
			_exit(3);
		}
		if (size < f.fmt.pix_mp.plane_fmt[0].sizeimage)
			size = f.fmt.pix_mp.plane_fmt[0].sizeimage;
		allocate_pool(d, d->n_cap + (d->swap ? 5 : 0), size);
		d->n_spare = 0;
		for (i = 0; i < d->n_pool; i++) {
			if (i < d->n_cap)
				d->slot[i] = i;
			else
				d->spare[d->n_spare++] = i;
		}
	}

	for (i = 0; i < d->n_cap; i++) {
		struct v4l2_plane planes[2] = { 0 };
		struct v4l2_buffer b = { .type = CAP, .memory = memory, .index = i,
					 .length = 2, .m.planes = planes };

		MUST(d->fd, VIDIOC_QUERYBUF, &b);
		for (k = 0; k < 2; k++) {
			void *p;

			d->cap[i].len[k] = planes[k].length;
			if (memory == V4L2_MEMORY_DMABUF)
				continue;
			p = mmap(NULL, planes[k].length, PROT_READ | PROT_WRITE, MAP_SHARED,
				 d->fd, planes[k].m.mem_offset);
			if (p == MAP_FAILED) {
				say("mmap: %s", strerror(errno));
				_exit(2);
			}
			d->cap[i].p[k] = p;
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
	allocate_capture(d, 256, 144, 20, V4L2_MEMORY_MMAP);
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

	if (!try_ioctl(d->fd, VIDIOC_DQBUF, &b)) {
		d->queued_out--;
		queue_output(d, b.index);
	}

	memset(planes, 0, sizeof(planes));
	b = (struct v4l2_buffer){ .type = CAP, .memory = d->cap_memory, .length = 2,
				  .m.planes = planes };
	if (!try_ioctl(d->fd, VIDIOC_DQBUF, &b)) {
		if (b.flags & V4L2_BUF_FLAG_LAST)
			d->last = 1;
		if (!planes[0].bytesused || (b.flags & V4L2_BUF_FLAG_ERROR)) {
			queue_capture(d, b.index);
			return -1;
		}
		d->picture_us = b.timestamp.tv_sec * 1000000LL + b.timestamp.tv_usec;
		return b.index;
	}

	/*
	 * No picture left: now the new size, STREAMOFF would throw the rest away. An event that
	 * came after poll() has to wait, there may be new pictures in front of it.
	 */
	while ((p.revents & POLLPRI) && !try_ioctl(d->fd, VIDIOC_DQEVENT, &e)) {
		struct v4l2_format f = { .type = CAP };

		if (e.type != V4L2_EVENT_SOURCE_CHANGE)
			continue;
		MUST(d->fd, VIDIOC_G_FMT, &f);
		d->width = f.fmt.pix_mp.width;
		d->height = f.fmt.pix_mp.height;
		if (d->half) {
			d->full_width = d->width;
			d->full_height = d->height;
			d->width = d->width / 2 & ~1;
			d->height = d->height / 2 & ~1;
		}
		d->changes++;
		stream(d, CAP, 0);
		allocate_capture(d, d->width, d->height, d->want_cap ? d->want_cap : 16,
				 d->dma ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP);
		if (d->fill)
			check_buffers(d);
		d->last = 0;		/* also marks the last picture of the old size */
		stream(d, CAP, 1);
		return -1;
	}
	usleep(2000);
	return -1;
}

static size_t written(struct decoder *d, int index, int plane)
{
	const uint8_t *p = d->cap[index].p[plane];
	size_t end = d->cap[index].len[plane];

	while (end && p[end - 1] == PATTERN)
		end--;
	return end;
}

/* what most of the tests understand; 0: something else */
static int common_option(struct decoder *d, const char *option)
{
	if (!strcmp(option, "dma"))
		d->dma = 1;
	else if (!strcmp(option, "swap"))
		d->dma = d->swap = 1;
	else if (!strcmp(option, "half"))
		d->half = 1;
	else if (sscanf(option, "cap=%d", &d->want_cap) != 1)
		return 0;
	return d->want_cap <= 32;
}

static int guard(const char *name, char **options)
{
	struct decoder d = { .fill = 1 };
	size_t luma = 0, chroma = 0;
	int frames = 0, want = 40, i;
	struct clip clip;
	double quiet;

	for (; *options; options++)
		if (!common_option(&d, *options) && sscanf(*options, "%d", &want) != 1)
			return 2;
	if (d.dma || load(&clip, name))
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

static int leak(const char *name, int seconds, char **options)
{
	long before, during, after, frames = 0;
	struct decoder d = { .loop = 1 };
	struct clip clip;
	double end;
	int i;

	for (; *options; options++)
		if (!common_option(&d, *options))
			return 2;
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
static int speed(const char *name, int seconds, char **options)
{
	double first = 0, last = 0, longest = 0, t;
	struct decoder d = { .loop = 1 };
	struct clip clip;
	long frames = 0;
	int i;

	for (; *options; options++)
		if (!common_option(&d, *options))
			return 2;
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

/* the checksum that Python's zlib.crc32() gives */
static uint32_t crc(const uint8_t *p, int stride, int width, int rows)
{
	uint32_t c = ~0u;
	int i;

	for (; rows--; p += stride) {
		for (i = 0; i + 8 <= width; i += 8)
			c = __crc32d(c, *(const uint64_t *)(p + i));
		for (; i < width; i++)
			c = __crc32b(c, p[i]);
	}
	return ~c;
}

static void print_picture(struct decoder *d, int index)
{
	const uint8_t *y = d->cap[index].p[0], *uv = d->cap[index].p[1];
	struct picture *s = NULL;
	struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };

	if (d->cap_memory == V4L2_MEMORY_DMABUF) {
		s = &d->pool[d->slot[index]];
		y = s->p;
		uv = y + (size_t)d->stride * ALIGN(d->height, 32);
		MUST(s->fd, DMA_BUF_IOCTL_SYNC, &sync);
	}
	printf("%lld %dx%d %08x %08x%s\n", (long long)(d->picture_us / 40000 - 1),
	       d->half ? d->full_width : d->width, d->half ? d->full_height : d->height,
	       crc(y, d->stride, d->width, d->height),
	       crc(uv, d->chroma_stride, (d->width + 1) / 2 * 2, (d->height + 1) / 2),
	       d->half ? " half" : "");
	if (d->save) {
		int i;

		for (i = 0; i < d->height; i++)
			fwrite(y + (size_t)i * d->stride, 1, d->width, d->save);
		for (i = 0; i < (d->height + 1) / 2; i++)
			fwrite(uv + (size_t)i * d->chroma_stride, 1, (d->width + 1) / 2 * 2,
			       d->save);
	}
	if (s) {
		sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
		MUST(s->fd, DMA_BUF_IOCTL_SYNC, &sync);
	}
}

/* One line per picture: its place in the stream, the size, the checksums of luma and chroma. */
static int frames(const char *name, char **options)
{
	struct v4l2_decoder_cmd stop = { .cmd = V4L2_DEC_CMD_STOP };
	int hold = 0, n_held = 0, stopped = 0, changes = 0, count = 0, i;
	int pause_at = 0, pause_ms = 0;
	struct decoder d = { .cached = 1 };
	double quiet, begin = now(), go_on = 0;
	struct clip clip;
	int held[32];

	for (; *options; options++) {
		if (!strncmp(*options, "save=", 5))
			d.save = fopen(*options + 5, "wb");
		else if (sscanf(*options, "hold=%d", &hold) != 1 &&
			 sscanf(*options, "pause=%d:%d", &pause_at, &pause_ms) != 2 &&
			 !common_option(&d, *options))
			return 2;
	}
	if (hold > 30 || load(&clip, name))
		return 2;
	start(&d, &clip);
	for (quiet = now(); now() < quiet + 3 && !(stopped && d.last);) {
		if (!stopped && !d.queued_out) {
			d.last = 0;
			MUST(d.fd, VIDIOC_DECODER_CMD, &stop);
			stopped = 1;
		}
		i = step(&d);
		if (d.changes != changes) {	/* all buffers are new */
			changes = d.changes;
			n_held = 0;
			stopped = 0;	/* and STREAMOFF has ended the drain: ask again */
		}
		if (i == -2) {
			printf("the decoder stopped with an error\n");
			break;
		}
		if (i >= 0) {
			quiet = now();
			count++;
			print_picture(&d, i);
			held[n_held++] = i;
		}
		if (pause_at && count >= pause_at) {
			pause_at = 0;
			go_on = now() + pause_ms / 1000.0;
		}
		if (now() < go_on) {
			quiet = now();
			continue;
		}
		/* a slow player: the oldest picture comes back when it wants none at all */
		if (n_held > hold || (n_held && now() > quiet + 0.1)) {
			queue_capture(&d, held[0]);
			memmove(held, held + 1, --n_held * sizeof(int));
		}
	}
	if (d.save && fclose(d.save))
		printf("the pictures could not be written\n");
	printf("%d pictures, %d packets, %d size changes, %s, %.1f s\n", count,
	       (int)(d.time_us / 40000), d.changes, d.last ? "end reported" : "NO END REPORTED",
	       now() - begin);
	return !count || !d.last;
}

/* Without B pictures every picture must carry the time stamp after the last one. */
static int longrun(const char *name, double gib)
{
	struct decoder d = { .loop = 1, .fill_to = 3500000 };
	double begin = now(), quiet;
	long count = 0, wrong = 0;
	int64_t expected = 0;
	struct clip clip;
	int i;

	if (load(&clip, name))
		return 2;
	start(&d, &clip);
	for (quiet = now(); d.fed < gib * (1 << 30) && now() < quiet + 5;) {
		i = step(&d);
		if (i == -2) {
			say("the decoder stopped with an error");
			break;
		}
		if (i < 0)
			continue;
		quiet = now();
		if (d.picture_us != expected + 40000 && count++ && wrong++ < 5)
			say("%.3f GiB: time stamp %lld ms instead of %lld", d.fed / 1073741824.0,
			    (long long)d.picture_us / 1000, (long long)expected / 1000 + 40);
		else
			count++;
		expected = d.picture_us > expected ? d.picture_us : expected + 40000;
		queue_capture(&d, i);
	}
	say("%s: %.2f GiB, %ld pictures, %ld wrong time stamps, %.0f s%s", name,
	    d.fed / 1073741824.0, count, wrong, now() - begin,
	    d.fed < gib * (1 << 30) ? ": STOPPED" : "");
	return wrong || d.fed < gib * (1 << 30);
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
		return guard(argv[2], argv + 3);
	if (argc >= 4 && !strcmp(argv[1], "leak"))
		return leak(argv[2], atoi(argv[3]), argv + 4);
	if (argc >= 4 && !strcmp(argv[1], "speed"))
		return speed(argv[2], atoi(argv[3]), argv + 4);
	if (argc >= 3 && !strcmp(argv[1], "frames"))
		return frames(argv[2], argv + 3);
	if (argc >= 3 && !strcmp(argv[1], "long"))
		return longrun(argv[2], argc > 3 ? atof(argv[3]) : 5);
	if (argc >= 6 && !strcmp(argv[1], "stress"))
		return stress(argv[2], atoi(argv[3]), atoi(argv[4]), atoi(argv[5]),
			      argc > 6 ? argv[6] : "kill",
			      argc > 7 ? (unsigned int)atoi(argv[7]) : (unsigned int)time(NULL));
	fprintf(stderr, "vdecraw guard FILE [FRAMES] [half] [cap=N] | leak FILE SECONDS [dma] [half] | speed FILE SECONDS [dma] [half] [cap=N] | frames FILE [dma] [swap] [half] [hold=N] [pause=N:MS] [cap=N] [save=FILE] | long FILE [GIB] | stress LIST SECONDS MIN_MS MAX_MS [kill|stop|mix] [SEED]\n");
	return 2;
}
