#!/system/bin/sh
# kexec-try.sh IMAGE - runs ON THE BOX, as root: start another kernel from memory.
#
# Nothing is written to the eMMC. A restart, a power cycle or the watchdog (about 30 s after a
# lock-up) brings the installed kernel back. IMAGE is the raw arm64 Image, not Image.gz.
# The directory also needs: kexecload (build.sh) and ramdisk.img, the one from the installed
# boot image (abootimg -x).
#
# Differences to a real start, do not take them for bugs of the new kernel:
# - 1 GiB of video memory in one piece is not free any more, hence cma=384M: enough for every
#   test up to 1920x1080, not for 4K. Never put this into a boot image;
# - Panfrost reports "power transition timeout" once;
# - the USB devices, the network and the HDMI output are set up a second time.
cd "$(dirname "$0")" || exit 1
[ -f "$1" ] && [ -f ramdisk.img ] || { sed -n '2,8p' "$0"; exit 2; }
echo "$(cat /proc/cmdline) cma=384M" > cmdline.txt
./kexecload "$1" ramdisk.img cmdline.txt || exit 1
# from here on a broken adb connection must not stop the script half-way
trap '' HUP PIPE
stop; sleep 3
# everything written, then read-only: the running system is about to vanish
sync; echo s > /proc/sysrq-trigger; sleep 1; echo u > /proc/sysrq-trigger; sleep 2
./kexecload "$1" ramdisk.img cmdline.txt go
