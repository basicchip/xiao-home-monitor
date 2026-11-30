// mem.h -- ESP32 stand-in for CMSIS/include/mem.h (Coridium's libc-free
// memchr/memcmp/memcpy decls). ESP-IDF links newlib, so just use it.
#pragma once
#include <string.h>
