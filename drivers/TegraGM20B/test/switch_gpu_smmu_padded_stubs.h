// SPDX-License-Identifier: MIT
#pragma once

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

typedef uint32_t IOOptionBits;
class IOBufferMemoryDescriptor;

struct IOLock {
	bool held;
};

inline IOLock *IOLockAlloc()
{
	return new IOLock{};
}

inline void IOLockFree(IOLock *lock)
{
	delete lock;
}

inline void IOLockLock(IOLock *lock)
{
	lock->held = true;
}

inline void IOLockUnlock(IOLock *lock)
{
	lock->held = false;
}

inline void IOLog(const char *format, ...) __attribute__((format(printf, 1, 2)));

inline void IOLog(const char *format, ...)
{
	char line[256];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
}

[[noreturn]] inline void panic(const char *format, ...) __attribute__((format(printf, 1, 2)));

inline void panic(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	abort();
}

#define IONew(type, count) static_cast<type *>(calloc(count, sizeof(type)))
#define IODelete(ptr, type, count) \
	do {                       \
		(void)(count);     \
		free(ptr);         \
	} while (0)

#ifndef SWITCH_DCACHE_OP
#define SWITCH_DCACHE_OP(op, address) \
	do {                          \
		(void)(op);           \
		(void)(address);      \
	} while (0)
#endif
#ifndef SWITCH_DCACHE_BARRIER
#define SWITCH_DCACHE_BARRIER() \
	do {                    \
	} while (0)
#endif
