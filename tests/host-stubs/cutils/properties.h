// Host stand-in for Android's <cutils/properties.h>: every property is unset.
#pragma once
#include <cstdint>
#include <cstring>

#ifndef PROPERTY_VALUE_MAX
#define PROPERTY_VALUE_MAX 92
#endif

inline int property_get(const char*, char* value, const char* def) {
    if (!def) def = "";
    strncpy(value, def, PROPERTY_VALUE_MAX - 1);
    value[PROPERTY_VALUE_MAX - 1] = '\0';
    return static_cast<int>(strlen(value));
}
inline bool property_get_bool(const char*, bool def) { return def; }
inline int32_t property_get_int32(const char*, int32_t def) { return def; }
inline int64_t property_get_int64(const char*, int64_t def) { return def; }
