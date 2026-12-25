// Host stand-in for Android's <log/log.h>: arguments are checked by the compiler, nothing is printed.
#pragma once
#include <cstdio>

#define H96_HOST_LOG(...) do { if (false) fprintf(stderr, __VA_ARGS__); } while (0)
#define ALOGV(...) H96_HOST_LOG(__VA_ARGS__)
#define ALOGD(...) H96_HOST_LOG(__VA_ARGS__)
#define ALOGI(...) H96_HOST_LOG(__VA_ARGS__)
#define ALOGW(...) H96_HOST_LOG(__VA_ARGS__)
#define ALOGE(...) H96_HOST_LOG(__VA_ARGS__)
