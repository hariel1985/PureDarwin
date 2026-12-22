// the few CoreFoundation types and calls the framework's event list code uses, for the tests that run on the machine that builds
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
#ifndef HOST_COREFOUNDATION_H
#define HOST_COREFOUNDATION_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t UInt8, Byte;
typedef uint16_t UInt16;
typedef uint32_t UInt32;
typedef uint64_t UInt64;
typedef int8_t SInt8;
typedef int16_t SInt16;
typedef int32_t SInt32;
typedef int64_t SInt64;
typedef int32_t OSStatus;
typedef unsigned char Boolean;
typedef long CFIndex;
typedef const void *CFTypeRef;
typedef const struct __CFData *CFDataRef;
typedef const struct __CFString *CFStringRef;
typedef const struct __CFAllocator *CFAllocatorRef;
typedef const struct __CFArray *CFArrayRef;
typedef const struct __CFDictionary *CFDictionaryRef;
typedef struct { CFIndex location, length; } CFRange;
#define true 1
#define false 0
#ifndef NULL
#define NULL ((void *)0)
#endif
#define paramErr (-50)
#define CF_EXPORT extern
#define API_UNAVAILABLE(...)
#define API_AVAILABLE(...)
typedef CFTypeRef CFPropertyListRef;
typedef struct __CFRunLoop *CFRunLoopRef;
enum { noErr = 0 };
CFDataRef CFDataCreate(CFAllocatorRef allocator, const UInt8 *bytes, CFIndex length);
CFIndex CFDataGetLength(CFDataRef data);
const UInt8 *CFDataGetBytePtr(CFDataRef data);
void CFRelease(CFTypeRef cf);
#endif
