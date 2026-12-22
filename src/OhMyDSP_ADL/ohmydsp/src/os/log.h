#pragma once
#include <IOKit/IOLib.h>
#define OS_LOG_DEFAULT 0
#define os_log(log, fmt, ...) IOLog(fmt "\n", ##__VA_ARGS__)
