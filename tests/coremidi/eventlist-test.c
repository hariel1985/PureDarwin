// eventlist-test.c - UMP event lists as programs build them, with MIDIEventListAdd, run on the machine that builds. The
// expected values are what macOS 26.6.2 gave.
//   cc -fsanitize=address,undefined -Wall -Ihost eventlist-test.c ../../src/Frameworks/CoreMIDI/MIDIEvents.c
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause

#include <CoreMIDI/CoreMIDI.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// the one CoreFoundation call the list code makes
struct __CFData { CFIndex length; UInt8 bytes[1]; };
CFDataRef CFDataCreate(CFAllocatorRef allocator, const UInt8 *bytes, CFIndex length)
{
    (void)allocator;
    struct __CFData *d = malloc(sizeof(*d) + (size_t)length);
    d->length = length;
    memcpy(d->bytes, bytes, (size_t)length);
    return d;
}
CFIndex CFDataGetLength(CFDataRef data) { return data->length; }
const UInt8 *CFDataGetBytePtr(CFDataRef data) { return data->bytes; }
void CFRelease(CFTypeRef cf) { free((void *)cf); }

static int failures;
#define CHECK(x) do { if (!(x)) { failures++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)

static UInt32 *controlChanges(int n)
{
    UInt32 *w = malloc((size_t)n * 4);
    for (int i = 0; i < n; i++)
        w[i] = 0x20B00000 | (UInt32)(i / 128) << 8 | (UInt32)(i & 127);
    return w;
}

static MIDIEventList *newList(size_t size)
{
    MIDIEventList *l = calloc(1, size);
    MIDIEventListInit(l, kMIDIProtocol_1_0);
    return l;
}

// L1: one call with n words is one packet of n words
static void oneCall(void)
{
    int counts[] = { 1, 63, 64, 65, 66, 80, 128, 300 };
    for (int i = 0; i < 8; i++) {
        UInt32 *w = controlChanges(counts[i]);
        MIDIEventList *l = newList(70000);
        MIDIEventPacket *p = MIDIEventListAdd(l, 70000, &l->packet[0], 5, (ByteCount)counts[i], w);
        CHECK(p != NULL);
        CHECK(l->numPackets == 1);
        CHECK(l->packet[0].wordCount == (UInt32)counts[i]);
        CHECK(p == NULL || memcmp(l->packet[0].words, w, (size_t)counts[i] * 4) == 0);
        free(l);
        free(w);
    }
}

// L2: one word a call at one time stamp is one packet too
static void wordAtATime(void)
{
    int counts[] = { 63, 64, 65, 66, 80, 128, 300 };
    for (int i = 0; i < 7; i++) {
        UInt32 *w = controlChanges(counts[i]);
        MIDIEventList *l = newList(70000);
        MIDIEventPacket *p = MIDIEventListInit(l, kMIDIProtocol_1_0);
        int failed = 0;
        for (int j = 0; j < counts[i] && !failed; j++) {
            MIDIEventPacket *q = MIDIEventListAdd(l, 70000, p, 5, 1, w + j);
            if (q)
                p = q;
            else
                failed = j + 1;
        }
        CHECK(failed == 0);
        CHECK(l->numPackets == 1);
        CHECK(l->packet[0].wordCount == (UInt32)counts[i]);
        free(l);
        free(w);
    }
}

// L3: a system exclusive message and a note are two packets, in either order, at one time stamp or two
static void sysexAndNote(void)
{
    for (int k = 0; k < 4; k++) {
        UInt32 s[2] = { 0x30027D01, 0 }, n = 0x20903C5A;
        int noteFirst = k & 1;
        MIDIEventList *l = newList(1000);
        MIDIEventPacket *p = MIDIEventListInit(l, kMIDIProtocol_1_0);
        p = noteFirst ? MIDIEventListAdd(l, 1000, p, 5, 1, &n) : MIDIEventListAdd(l, 1000, p, 5, 2, s);
        p = noteFirst ? MIDIEventListAdd(l, 1000, p, 5 + (UInt64)(k / 2), 2, s) : MIDIEventListAdd(l, 1000, p, 5 + (UInt64)(k / 2), 1, &n);
        CHECK(p != NULL);
        CHECK(l->numPackets == 2);
        CHECK(l->packet[0].wordCount == (noteFirst ? 1u : 2u));
        free(l);
    }
    // messages of one kind still share a packet
    UInt32 a = 0x20903C5A, b = 0x20803C40;
    MIDIEventList *l = newList(1000);
    MIDIEventPacket *p = MIDIEventListInit(l, kMIDIProtocol_1_0);
    p = MIDIEventListAdd(l, 1000, p, 5, 1, &a);
    p = MIDIEventListAdd(l, 1000, p, 5, 1, &b);
    CHECK(l->numPackets == 1 && l->packet[0].wordCount == 2);
    free(l);
}

// a list with no room says so
static void full(void)
{
    UInt32 *w = controlChanges(300);
    size_t room = offsetof(MIDIEventList, packet) + offsetof(MIDIEventPacket, words) + 100 * 4;
    MIDIEventList *l = newList(room);
    MIDIEventPacket *p = MIDIEventListInit(l, kMIDIProtocol_1_0);
    CHECK(MIDIEventListAdd(l, room, p, 5, 300, w) == NULL);
    CHECK(l->numPackets == 0);
    CHECK(MIDIEventListAdd(l, room, p, 5, 100, w) != NULL);
    CHECK(MIDIEventListAdd(l, room, l->packet, 5, 1, w) == NULL);
    free(l);
    free(w);
}

int main(void)
{
    oneCall();
    wordAtATime();
    sysexAndNote();
    full();
    printf("%d failures\n", failures);
    return failures != 0;
}
