#!/system/bin/sh
# killtest.sh raw SECONDS | app ROUNDS | ui ROUNDS - runs ON THE BOX, as root: kill the parts of the
# video path in the middle of a video, again and again.
#
#   raw   vdecraw, on the streams in es/, killed or stopped after 20 to 900 ms
#   app   the test player, the codec service and mediaserver
#   ui    SurfaceFlinger and the composer. Android restarts its interface every time, and adbd with it:
#         start this one detached, see the end of this file
#
# It finds hardware that goes on writing into memory which was already freed. With a normal kernel that
# shows only by accident. Build one with CONFIG_PAGE_POISONING and CONFIG_PAGE_OWNER and start it from
# memory:
#   sh kexec-try.sh Image page_poison=1 page_owner=on
# It fills every freed page with a pattern, checks it before the page is used again, and prints who had
# allocated and who had freed it. This way 0094 was found within 90 seconds. All the time files are read
# and forgotten again, so that every page has its turn soon.
cd "$(dirname "$0")" || exit 1
W=$1 N=$2 APP=com.h96.dectest
case $W in raw|app|ui) [ -n "$N" ] || exit 2 ;; *) sed -n '2,11p' "$0"; exit 2 ;; esac
reports() { dmesg | grep -E "pagealloc: |Bad page|Oops|BUG:|GPU Fault|still in use" | head -"$1"; }
turn() { while :; do cat /data/app/*/*/*.apk > /dev/null 2>&1; echo 1 > /proc/sys/vm/drop_caches; done; }
dmesg -n 1; dmesg -C; turn & T=$!
trap 'kill -9 $T; am force-stop $APP' EXIT

if [ "$W" = raw ]; then
	ls es/* > streams.txt
	./vdecraw stress streams.txt "$N" 20 900 mix
	reports 10
	exit
fi

n=0
while [ $n -lt "$N" ]; do
	set -- h1920x1080.mp4 a1920x1080.mp4 v1920x1080.webm a640x360.mp4 h1384x1080.mp4 v640x360.webm
	shift $((n % 6))
	am start -S -n $APP/.MainActivity --es file "$PWD/clips/$1" --ez player true > /dev/null 2>&1
	sleep 1.$((RANDOM % 9))
	if [ "$W" = ui ]; then k=$((n % 2 + 4)); else k=$((n % 4)); fi
	case $k in
	0) p=$APP ;;
	1) p="android.hardware.media.c2@1.2-service-v4l2-64" ;;
	2) p=mediaserver64 ;;
	3) p="android.hardware.media.c2@1.2-service-v4l2-64 $APP" ;;
	4) p=surfaceflinger ;;
	5) p=android.hardware.composer.hwc3-service.drm ;;
	esac
	kill -9 $(pidof $p)
	if [ "$W" = ui ]; then
		sleep 3; i=0
		while [ $i -lt 40 ] && ! dumpsys activity activities 2>/dev/null | grep -q ResumedActivity; do
			sleep 1; i=$((i + 1))
		done
	fi
	n=$((n + 1))
	if [ -n "$(reports 1)" ]; then echo "round $n ($p, $1):"; reports 6; break; fi
	echo "$n of $N: nothing"
done

# Detached, so that it survives the restart of adbd:
#   su 0 sh -c 'echo $$ > /sys/fs/cgroup/cgroup.procs; setsid nohup sh killtest.sh ui 8 > kill.log 2>&1 &'
