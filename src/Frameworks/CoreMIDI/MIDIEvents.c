// MIDIEvents.c - packet lists, Universal MIDI Packet event lists and the translations between MIDI 1.0 bytes,
// MIDI 1.0 UMPs and MIDI 2.0 UMPs, by the default translation of the UMP and MIDI 2.0 Protocol specification
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause

#include "MIDIPrivate.h"
#include <stdlib.h>
#include <string.h>

// the words of one UMP by its message type
static const UInt8 kWordsForType[16] = { 1, 1, 1, 2, 2, 4, 1, 1, 2, 2, 2, 3, 3, 4, 4, 4 };

// min-centre-max scaling, the default translation of the MIDI 2.0 Protocol specification
static UInt32 scaleUp(UInt32 v, int srcBits, int dstBits)
{
    int scaleBits = dstBits - srcBits;
    UInt32 shifted = v << scaleBits;
    if (v <= (1u << (srcBits - 1)))
        return shifted;
    int repeatBits = srcBits - 1;
    UInt32 repeat = v & ((1u << repeatBits) - 1);
    repeat = scaleBits > repeatBits ? repeat << (scaleBits - repeatBits) : repeat >> (repeatBits - scaleBits);
    while (repeat) {
        shifted |= repeat;
        repeat >>= repeatBits;
    }
    return shifted;
}

static int dataBytesFor(Byte status)
{
    if (status < 0xF0)
        return (status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0 ? 1 : 2;
    return status == 0xF2 ? 2 : status == 0xF1 || status == 0xF3 ? 1 : 0;
}

struct umpWriter {
    MIDIEventList *list;
    ByteCount size;
    MIDIEventPacket *cur;
    MIDITimeStamp time;
};

static void putWords(struct umpWriter *w, const UInt32 *words, int n)
{
    MIDIEventPacket *p = MIDIEventListAdd(w->list, w->size, w->cur, w->time, n, words);
    if (p)
        w->cur = p;
}

// one MIDI 1.0 channel voice or system message as a UMP in the given protocol; MIDI 1.0 control changes stay
// control changes (bank select and RPN sequences are not gathered into MIDI 2.0 messages)
static void putMessage(struct umpWriter *w, MIDIProtocolID protocol, UInt32 group, Byte status, Byte d1, Byte d2)
{
    UInt32 m[2];

    group = (group & 0xF) << 24;
    if (status >= 0xF0) {
        m[0] = 0x10000000 | group | (UInt32)status << 16 | (UInt32)d1 << 8 | d2;
        putWords(w, m, 1);
        return;
    }
    if (protocol != kMIDIProtocol_2_0) {
        m[0] = 0x20000000 | group | (UInt32)status << 16 | (UInt32)d1 << 8 | d2;
        putWords(w, m, 1);
        return;
    }
    UInt32 op = status & 0xF0, ch = status & 0x0F;
    m[0] = 0x40000000 | group | (op | ch) << 16;
    switch (op) {
    case 0x90:
        if (d2 == 0) {  // a note on with no velocity is a note off
            m[0] = 0x40000000 | group | (0x80 | ch) << 16 | (UInt32)d1 << 8;
            m[1] = scaleUp(0x40, 7, 16) << 16;
            break;
        }
        // fall through
    case 0x80:
        m[0] |= (UInt32)d1 << 8;
        m[1] = scaleUp(d2, 7, 16) << 16;
        break;
    case 0xA0:
    case 0xB0:
        m[0] |= (UInt32)d1 << 8;
        m[1] = scaleUp(d2, 7, 32);
        break;
    case 0xC0:
        m[1] = (UInt32)d1 << 24;
        break;
    case 0xD0:
        m[1] = scaleUp(d1, 7, 32);
        break;
    default:  // 0xE0, pitch bend
        m[1] = scaleUp(d1 | (UInt32)d2 << 7, 14, 32);
        break;
    }
    putWords(w, m, 2);
}

static void putSysex(struct umpWriter *w, UInt32 group, struct _MIDIByteStream *s, Boolean last)
{
    UInt32 form = last ? (s->sysexStarted ? 3 : 0) : (s->sysexStarted ? 2 : 1);
    Byte b[6] = { 0 };
    memcpy(b, s->sysex, s->sysexCount);
    UInt32 m[2] = { 0x30000000 | (group & 0xF) << 24 | form << 20 | (UInt32)s->sysexCount << 16 | (UInt32)b[0] << 8 | b[1],
                    (UInt32)b[2] << 24 | (UInt32)b[3] << 16 | (UInt32)b[4] << 8 | b[5] };
    putWords(w, m, 2);
    s->sysexStarted = !last;
    s->sysexCount = 0;
}

// the bytes go out as UMPs of the given group
static void parseBytes(struct umpWriter *w, MIDIProtocolID protocol, UInt32 group, struct _MIDIByteStream *s, const Byte *bytes, UInt32 n)
{
    for (UInt32 i = 0; i < n; i++) {
        Byte b = bytes[i];
        if (b >= 0xF8) {  // real time, also inside a system exclusive message
            putMessage(w, protocol, group, b, 0, 0);
            continue;
        }
        if (s->inSysex && b < 0x80) {
            if (s->sysexCount == 6)
                putSysex(w, group, s, false);
            s->sysex[s->sysexCount++] = b;
            continue;
        }
        if (s->inSysex) {  // F7 or any other status ends it
            putSysex(w, group, s, true);
            s->inSysex = false;
            if (b == 0xF7)
                continue;
        }
        if (b == 0xF0) {
            s->inSysex = true;
            s->sysexStarted = false;
            s->sysexCount = 0;
            s->status = 0;
            continue;
        }
        if (b >= 0x80) {
            s->status = b;
            s->have = 0;
            if (b >= 0xF0 && dataBytesFor(b) == 0) {  // tune request, a stray F7
                if (b != 0xF7)
                    putMessage(w, protocol, group, b, 0, 0);
                s->status = 0;
            }
            continue;
        }
        if (s->status == 0)  // data with no status to run on
            continue;
        s->data[s->have++] = b;
        if (s->have == dataBytesFor(s->status)) {
            putMessage(w, protocol, group, s->status, s->data[0], s->have > 1 ? s->data[1] : 0);
            s->have = 0;
            if (s->status >= 0xF0)  // system common messages cancel running status
                s->status = 0;
        }
    }
}

static Byte scaleDown(UInt32 v, int srcBits)
{
    return (Byte)(v >> (srcBits - 7));
}

// one UMP as MIDI 1.0 bytes, nothing for the messages MIDI 1.0 has no form of; at most 12 bytes
static int umpToBytes(const UInt32 *m, Byte *out)
{
    UInt32 type = m[0] >> 28, status = (m[0] >> 16) & 0xFF, ch = status & 0x0F;
    int n = 0;

    switch (type) {
    case 1:
        out[n++] = status;
        for (int i = 0; i < dataBytesFor(status); i++)
            out[n++] = (m[0] >> (8 - 8 * i)) & 0x7F;
        return n;
    case 2:
        if (status < 0x80)
            return 0;
        out[n++] = status;
        for (int i = 0; i < dataBytesFor(status); i++)
            out[n++] = (m[0] >> (8 - 8 * i)) & 0x7F;
        return n;
    case 3: {
        UInt32 form = (m[0] >> 20) & 0xF, count = (m[0] >> 16) & 0xF;
        Byte b[6] = { (m[0] >> 8) & 0x7F, m[0] & 0x7F, (m[1] >> 24) & 0x7F, (m[1] >> 16) & 0x7F, (m[1] >> 8) & 0x7F, m[1] & 0x7F };
        if (form == 0 || form == 1)
            out[n++] = 0xF0;
        for (UInt32 i = 0; i < count && i < 6; i++)
            out[n++] = b[i];
        if (form == 0 || form == 3)
            out[n++] = 0xF7;
        return n;
    }
    case 4:
        switch (status & 0xF0) {
        case 0x80:
            out[n++] = status, out[n++] = (m[0] >> 8) & 0x7F, out[n++] = scaleDown(m[1] >> 16, 16);
            return n;
        case 0x90: {
            Byte v = scaleDown(m[1] >> 16, 16);
            out[n++] = status, out[n++] = (m[0] >> 8) & 0x7F, out[n++] = v ? v : 1;
            return n;
        }
        case 0xA0:
        case 0xB0:
            out[n++] = status, out[n++] = (m[0] >> 8) & 0x7F, out[n++] = scaleDown(m[1], 32);
            return n;
        case 0xC0:
            if (m[0] & 1) {  // bank valid
                out[n++] = 0xB0 | ch, out[n++] = 0, out[n++] = (m[1] >> 8) & 0x7F;
                out[n++] = 0xB0 | ch, out[n++] = 32, out[n++] = m[1] & 0x7F;
            }
            out[n++] = status, out[n++] = (m[1] >> 24) & 0x7F;
            return n;
        case 0xD0:
            out[n++] = status, out[n++] = scaleDown(m[1], 32);
            return n;
        case 0xE0:
            out[n++] = status, out[n++] = (m[1] >> 18) & 0x7F, out[n++] = (m[1] >> 25) & 0x7F;
            return n;
        case 0x20:  // registered and assignable controllers as their MIDI 1.0 control change sequences
        case 0x30: {
            Byte msb = (status & 0xF0) == 0x20 ? 101 : 99, lsb = (status & 0xF0) == 0x20 ? 100 : 98;
            Byte cc[4][2] = { { msb, (m[0] >> 8) & 0x7F }, { lsb, m[0] & 0x7F }, { 6, (m[1] >> 25) & 0x7F }, { 38, (m[1] >> 18) & 0x7F } };
            for (int i = 0; i < 4; i++)
                out[n++] = 0xB0 | ch, out[n++] = cc[i][0], out[n++] = cc[i][1];
            return n;
        }
        }
        return 0;
    }
    return 0;
}

ByteCount _MIDIPacketListSize(const MIDIPacketList *pl)
{
    const MIDIPacket *p = &pl->packet[0];
    for (UInt32 i = 0; i < pl->numPackets; i++)
        p = MIDIPacketNext(p);
    return (const Byte *)p - (const Byte *)pl;
}

ByteCount _MIDIEventListSize(const MIDIEventList *el)
{
    const MIDIEventPacket *p = &el->packet[0];
    for (UInt32 i = 0; i < el->numPackets; i++)
        p = MIDIEventPacketNext(p);
    return (const Byte *)p - (const Byte *)el;
}

// a byte stream with no state of its own starts afresh with this list
MIDIEventList *_MIDIEventsFromPackets(const MIDIPacketList *pl, MIDIProtocolID protocol, struct _MIDIByteStream *stream)
{
    ByteCount bytes = 0;
    const MIDIPacket *p = &pl->packet[0];
    for (UInt32 i = 0; i < pl->numPackets; i++, p = MIDIPacketNext(p))
        bytes += p->length;
    // at most 12 bytes for each that came: empty system exclusive messages and real time ones in turn, in packets of
    // their own
    ByteCount size = 64 + bytes * 12 + (pl->numPackets * 2 + 1) * sizeof(MIDITimeStamp) * 2;
    struct umpWriter w = { malloc(size), size, NULL, 0 };
    if (w.list == NULL)
        return NULL;
    struct _MIDIByteStream fresh = { 0 }, *s = stream ? stream : &fresh;
    w.cur = MIDIEventListInit(w.list, protocol);
    p = &pl->packet[0];
    for (UInt32 i = 0; i < pl->numPackets; i++, p = MIDIPacketNext(p)) {
        w.time = p->timeStamp;
        parseBytes(&w, protocol, 0, s, p->data, p->length);
    }
    if (s->inSysex && s->sysexCount)  // what came of a message that goes on in a later list
        putSysex(&w, 0, s, false);
    return w.list;
}

MIDIPacketList *_MIDIPacketsFromEvents(const MIDIEventList *el)
{
    ByteCount words = 0;
    const MIDIEventPacket *p = &el->packet[0];
    for (UInt32 i = 0; i < el->numPackets; i++, p = MIDIEventPacketNext(p))
        words += p->wordCount;
    ByteCount size = 64 + words * 32;
    MIDIPacketList *pl = malloc(size);
    if (pl == NULL)
        return NULL;
    MIDIPacket *cur = MIDIPacketListInit(pl);
    p = &el->packet[0];
    for (UInt32 i = 0; i < el->numPackets; i++, p = MIDIEventPacketNext(p)) {
        for (UInt32 j = 0; j < p->wordCount;) {
            UInt32 n = kWordsForType[p->words[j] >> 28];
            Byte bytes[12];
            int len = j + n <= p->wordCount ? umpToBytes(&p->words[j], bytes) : 0;
            MIDIPacket *next = len ? MIDIPacketListAdd(pl, size, cur, p->timeStamp, len, bytes) : NULL;
            if (next)
                cur = next;
            j += n;
        }
    }
    return pl;
}

// MIDI 1.0 channel voice UMPs to MIDI 2.0 ones and back; the messages both protocols share stay as they are
MIDIEventList *_MIDIEventsInProtocol(const MIDIEventList *el, MIDIProtocolID protocol)
{
    ByteCount words = 0;
    const MIDIEventPacket *p = &el->packet[0];
    for (UInt32 i = 0; i < el->numPackets; i++, p = MIDIEventPacketNext(p))
        words += p->wordCount;
    // at most 40 bytes for three words: system exclusive messages and notes in turn, in packets of their own
    ByteCount size = 64 + words * 14 + (el->numPackets * 2 + 1) * 16;
    struct umpWriter w = { malloc(size), size, NULL, 0 };
    if (w.list == NULL)
        return NULL;
    w.cur = MIDIEventListInit(w.list, protocol);
    p = &el->packet[0];
    for (UInt32 i = 0; i < el->numPackets; i++, p = MIDIEventPacketNext(p)) {
        w.time = p->timeStamp;
        for (UInt32 j = 0; j < p->wordCount;) {
            UInt32 type = p->words[j] >> 28, n = kWordsForType[type];
            if (j + n > p->wordCount)
                break;
            if ((type == 2 && protocol == kMIDIProtocol_2_0) || (type == 4 && protocol == kMIDIProtocol_1_0)) {
                Byte bytes[12];
                struct _MIDIByteStream s = { 0 };
                parseBytes(&w, protocol, (p->words[j] >> 24) & 0xF, &s, bytes, umpToBytes(&p->words[j], bytes));
            } else {
                putWords(&w, &p->words[j], n);
            }
            j += n;
        }
    }
    return w.list;
}

// --- packet and event lists ---

MIDIPacket *MIDIPacketListInit(MIDIPacketList *pktlist)
{
    pktlist->numPackets = 0;
    return &pktlist->packet[0];
}

// appends to the last packet when it shares the time stamp, as Apple's does, NULL once the list is full
MIDIPacket *MIDIPacketListAdd(MIDIPacketList *pktlist, ByteCount listSize, MIDIPacket *cur, MIDITimeStamp time, ByteCount nData,
                              const Byte *data)
{
    Byte *end = (Byte *)pktlist + listSize;
    MIDIPacket *last = NULL;

    if (pktlist->numPackets > 0) {
        last = &pktlist->packet[0];
        for (UInt32 i = 1; i < pktlist->numPackets; i++)
            last = MIDIPacketNext(last);
    }
    if (last && last == cur && last->timeStamp == time && nData > 0 && data[0] < 0xF0 && last->data[0] < 0xF0 &&
        (Byte *)&last->data[last->length + nData] <= end && last->length + nData <= sizeof(last->data)) {
        memcpy(&last->data[last->length], data, nData);
        last->length += (UInt16)nData;
        return last;
    }

    MIDIPacket *next = last ? MIDIPacketNext(last) : &pktlist->packet[0];
    if ((Byte *)&next->data[nData] > end || nData > 65535)
        return NULL;
    next->timeStamp = time;
    next->length = (UInt16)nData;
    memcpy(next->data, data, nData);
    pktlist->numPackets++;
    return next;
}

MIDIEventPacket *MIDIEventListInit(MIDIEventList *evtlist, MIDIProtocolID protocol)
{
    evtlist->protocol = protocol;
    evtlist->numPackets = 0;
    return &evtlist->packet[0];
}

// the messages of the words: 1 when there is a system exclusive one (type 3), 2 when there is another, 3 both
static int kindsOfMessages(const UInt32 *words, ByteCount n)
{
    int kinds = 0;
    for (ByteCount j = 0; j < n; j += kWordsForType[words[j] >> 28])
        kinds |= words[j] >> 28 == 3 ? 1 : 2;
    return kinds;
}

// every message with the current packet's time stamp goes into it while it has room, as Apple's does, however long the
// packet grows (measured on macOS 26.6.2: 300 words in one call or one by one are one packet), except that a system
// exclusive message and a message of another kind are never in one packet, in either order and at one time stamp too
// (measured); NULL once the list is full
MIDIEventPacket *MIDIEventListAdd(MIDIEventList *evtlist, ByteCount listSize, MIDIEventPacket *cur, MIDITimeStamp time,
                                  ByteCount wordCount, const UInt32 *words)
{
    Byte *end = (Byte *)evtlist + listSize;

    if (wordCount == 0)
        return NULL;
    if (evtlist->numPackets == 0 || cur == NULL)
        cur = NULL;
    // a packet made here holds messages of one kind, so its first word tells which
    int kind = cur ? kindsOfMessages(words, wordCount) : 0;
    if (cur && cur->timeStamp == time && cur->wordCount > 0 && kind != 3 &&
        kind == (cur->words[0] >> 28 == 3 ? 1 : 2) && (Byte *)&cur->words[cur->wordCount + wordCount] <= end) {
        memcpy(&cur->words[cur->wordCount], words, wordCount * sizeof(UInt32));
        cur->wordCount += (UInt32)wordCount;
        return cur;
    }
    MIDIEventPacket *next = cur ? MIDIEventPacketNext(cur) : &evtlist->packet[0];
    if ((Byte *)&next->words[wordCount] > end)
        return NULL;
    next->timeStamp = time;
    next->wordCount = (UInt32)wordCount;
    memcpy(next->words, words, wordCount * sizeof(UInt32));
    evtlist->numPackets++;
    return next;
}
