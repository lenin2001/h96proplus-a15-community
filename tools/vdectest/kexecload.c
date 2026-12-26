/*
 * kexecload IMAGE RAMDISK CMDLINE_FILE [go]
 *
 * Loads an arm64 kernel (raw Image, not Image.gz) with kexec_file_load(); "go" starts it.
 * Nothing is written to the eMMC. Use it through kexec-try.sh.
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/if.h>
#include <linux/mii.h>
#include <linux/reboot.h>
#include <linux/sockios.h>

#ifndef __NR_kexec_file_load
#define __NR_kexec_file_load 294
#endif

/*
 * The network card goes on writing received packets into memory that belongs to the new kernel, until its
 * driver takes over. Now and then that kernel died in its first seconds, with a damaged list or
 * pointer somewhere. So let the PHY sleep: nothing is received any more, and the new kernel wakes it up.
 * Setting the link down is no way: that leaves the PHY in reset, and the new kernel does not find it.
 */
static void quiet_network(const char *name)
{
	struct ifreq ifr = { 0 };
	struct mii_ioctl_data *mii = (struct mii_ioctl_data *)&ifr.ifr_data;
	int s = socket(AF_INET, SOCK_DGRAM, 0);

	strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
	if (s < 0 || ioctl(s, SIOCGMIIPHY, &ifr))
		return;
	mii->reg_num = MII_BMCR;
	mii->val_in = BMCR_PDOWN;
	if (!ioctl(s, SIOCSMIIREG, &ifr))
		usleep(50000);
	close(s);
}

int main(int argc, char **argv)
{
	int kernel, ramdisk, file;
	char cmdline[2048] = "";
	ssize_t n;

	if (argc < 4) {
		fprintf(stderr, "kexecload IMAGE RAMDISK CMDLINE_FILE [go]\n");
		return 2;
	}
	kernel = open(argv[1], O_RDONLY);
	ramdisk = open(argv[2], O_RDONLY);
	file = open(argv[3], O_RDONLY);
	if (kernel < 0 || ramdisk < 0 || file < 0) {
		perror("open");
		return 2;
	}
	n = read(file, cmdline, sizeof(cmdline) - 1);
	while (n > 0 && (cmdline[n - 1] == '\n' || cmdline[n - 1] == ' '))
		cmdline[--n] = '\0';
	if (syscall(__NR_kexec_file_load, kernel, ramdisk, strlen(cmdline) + 1, cmdline, 0ul)) {
		perror("kexec_file_load");
		return 1;
	}
	printf("loaded\n");
	fflush(stdout);
	if (argc > 4 && !strcmp(argv[4], "go")) {
		sync();
		quiet_network("eth0");
		reboot(LINUX_REBOOT_CMD_KEXEC);
		perror("reboot");
		return 1;
	}
	return 0;
}
