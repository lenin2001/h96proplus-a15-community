/* dumbfill SECONDS [LEAVE] - takes the video memory in pieces of one 1920x1080 picture until there is
 * none left, gives LEAVE pieces back, says "holding N" and keeps the rest for SECONDS. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct create { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };
struct destroy { uint32_t handle; };
#define CREATE _IOWR('d', 0xB2, struct create)
#define DESTROY _IOWR('d', 0xB4, struct destroy)

int main(int argc, char **argv)
{
	long seconds = argc > 1 ? strtol(argv[1], NULL, 10) : 0;
	long leave = argc > 2 ? strtol(argv[2], NULL, 10) : 0;
	uint32_t handle[1024];
	char path[32];
	int n = 0, fd = -1, i;

	if (seconds < 1 || seconds > 3600 || leave < 0 || leave > 1024) {
		fprintf(stderr, "usage: %s SECONDS(1..3600) [LEAVE(0..1024)]\n", argv[0]);
		return 2;
	}
	/* the display, not the GPU: only it has pictures of its own */
	for (i = 0; i < 4 && fd < 0; i++) {
		struct create t = { .height = 64, .width = 64, .bpp = 32 };

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR);
		if (fd >= 0 && ioctl(fd, CREATE, &t)) {
			close(fd);
			fd = -1;
		}
	}
	if (fd < 0) {
		fprintf(stderr, "no display device\n");
		return 1;
	}
	while (n < 1024) {
		struct create c = { .height = 1080, .width = 1920, .bpp = 32 };

		if (ioctl(fd, CREATE, &c)) {
			if (errno != ENOMEM) {
				perror("no buffer, and not for lack of memory");
				return 1;
			}
			break;
		}
		handle[n++] = c.handle;
	}
	if (n <= leave) {
		fprintf(stderr, "only %d pieces were free, nothing to hold\n", n);
		return 1;
	}
	for (i = 0; i < leave; i++) {
		struct destroy d = { handle[--n] };

		ioctl(fd, DESTROY, &d);
	}
	printf("holding %d\n", n);
	fflush(stdout);
	sleep(seconds);
	return 0;
}
