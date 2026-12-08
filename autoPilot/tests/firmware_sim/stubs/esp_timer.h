#pragma once
#include <cstdint>
extern unsigned long g_ms;
inline int64_t esp_timer_get_time() { return (int64_t)g_ms * 1000; }
