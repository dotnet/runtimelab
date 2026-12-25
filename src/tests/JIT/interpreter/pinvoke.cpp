// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

#include "stdio.h"
#include <stdint.h>
#include <stdlib.h>
#include <platformdefines.h>

#define EXPORT_IT extern "C" DLL_EXPORT

EXPORT_IT void writeToStdout (const char *str)
{
    puts(str);
}

EXPORT_IT int sumTwoInts (int x, int y)
{
    return x + y;
}

EXPORT_IT double sumTwoDoubles (double x, double y)
{
    return x + y;
}

EXPORT_IT int callFunction (int (STDMETHODCALLTYPE *function)(int), int x)
{
    return function(x);
}

// Return the bytes at source, rotated by one. The result is written byte by byte, so it is wrong if the caller passes
// the same memory as the source and as the buffer for the result. The accesses are volatile to keep their order.
#if defined(_WIN32) && defined(_M_X64)
// Structs of these sizes are returned in a buffer that the caller passes as a hidden first argument. This spells out
// that convention, because the compiler could otherwise use a temporary.
#define ROTATE_BYTES(n)                                                             \
    EXPORT_IT void* rotateBytes##n(uint8_t* result, const volatile uint8_t* source) \
    {                                                                               \
        for (int i = 0; i < n; i++)                                                 \
        {                                                                           \
            ((volatile uint8_t*)result)[i] = source[(i + 1) % n];                   \
        }                                                                           \
        return result;                                                              \
    }
#else
#define ROTATE_BYTES(n)                                                             \
    struct Bytes##n                                                                 \
    {                                                                               \
        uint8_t bytes[n];                                                           \
    };                                                                              \
    EXPORT_IT Bytes##n rotateBytes##n(const volatile uint8_t* source)               \
    {                                                                               \
        Bytes##n result;                                                            \
        for (int i = 0; i < n; i++)                                                 \
        {                                                                           \
            ((volatile uint8_t*)result.bytes)[i] = source[(i + 1) % n];             \
        }                                                                           \
        return result;                                                              \
    }
#endif

ROTATE_BYTES(3)
ROTATE_BYTES(5)
ROTATE_BYTES(6)
ROTATE_BYTES(7)
ROTATE_BYTES(24)
