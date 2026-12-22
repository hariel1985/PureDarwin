// miditest - CoreMIDI from the command line: the setup, notifications, virtual endpoints between processes and
// the IAC Driver's round trip
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
//
//   miditest list                 every device, entity and endpoint with its properties
//   miditest watch [seconds]      the notifications the server sends
//   miditest source NAME [n]      a virtual source that sends n notes (default 20), one every 100 ms
//   miditest dest NAME [seconds]  a virtual destination that prints what it gets
//   miditest send NAME [n]        n notes (default 20) to the destination of that name, one every 100 ms
//   miditest listen [seconds]     an input port connected to every source, printing what comes
//   miditest iac [n]              n notes through the IAC Driver's first bus, the time each takes
//   miditest online [0|1]         whether the IAC Driver is online, or puts it online or offline
//   miditest ports [NAME...]      the IAC Driver's buses, or makes them these (a bus keeps its ID by its name)
//   miditest sysex                a system exclusive message and a running status split over two lists, through the
//                                 IAC Driver to a MIDI 1.0 UMP port: the words that arrive
//   miditest sendsysex NAME BYTES [STOP]  MIDISendSysex to the destination of that name, twice at once, the time each
//                                 takes; with STOP the first is stopped after that many milliseconds
//   miditest umplisten 1|2 [seconds]  an input port of that protocol connected to every source, printing the words
//   miditest umpsend NAME 1|2 WORD...  an event list of that protocol with these words in hex, one message
//   miditest dispose              MIDIClientDispose with references that are no client: the process's own clients
//                                 keep their notifications and ports
//   miditest inject NAME          MIDIReceived on another process's source of that name (the server drops it)

#include <CoreMIDI/CoreMIDI.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static mach_timebase_info_data_t sTimebase;

static double hostToMicros(UInt64 t)
{
    return (double)t * sTimebase.numer / sTimebase.denom / 1000.0;
}

static void printString(MIDIObjectRef o, CFStringRef key, const char *label, int indent)
{
    CFStringRef s = NULL;
    char buf[256];
    if (MIDIObjectGetStringProperty(o, key, &s) == noErr && s) {
        CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8);
        printf("%*s%s: %s\n", indent, "", label, buf);
        CFRelease(s);
    }
}

static void printInteger(MIDIObjectRef o, CFStringRef key, const char *label, int indent)
{
    SInt32 v;
    if (MIDIObjectGetIntegerProperty(o, key, &v) == noErr)
        printf("%*s%s: %d\n", indent, "", label, (int)v);
}

static void printEndpoint(MIDIEndpointRef e, const char *kind, int indent)
{
    printf("%*s%s %u\n", indent, "", kind, (unsigned)e);
    printString(e, kMIDIPropertyName, "name", indent + 2);
    printString(e, kMIDIPropertyDisplayName, "display name", indent + 2);
    printInteger(e, kMIDIPropertyUniqueID, "unique ID", indent + 2);
    printInteger(e, kMIDIPropertyOffline, "offline", indent + 2);
    printInteger(e, kMIDIPropertyProtocolID, "protocol", indent + 2);
}

static int list(void)
{
    ItemCount nd = MIDIGetNumberOfDevices();
    printf("%lu devices\n", (unsigned long)nd);
    for (ItemCount i = 0; i < nd; i++) {
        MIDIDeviceRef d = MIDIGetDevice(i);
        printf("device %u\n", (unsigned)d);
        printString(d, kMIDIPropertyName, "name", 2);
        printString(d, kMIDIPropertyManufacturer, "manufacturer", 2);
        printString(d, kMIDIPropertyModel, "model", 2);
        printString(d, kMIDIPropertyDriverOwner, "driver", 2);
        printInteger(d, kMIDIPropertyUniqueID, "unique ID", 2);
        printInteger(d, kMIDIPropertyOffline, "offline", 2);
        ItemCount ne = MIDIDeviceGetNumberOfEntities(d);
        for (ItemCount j = 0; j < ne; j++) {
            MIDIEntityRef en = MIDIDeviceGetEntity(d, j);
            printf("  entity %u\n", (unsigned)en);
            printString(en, kMIDIPropertyName, "name", 4);
            for (ItemCount k = 0; k < MIDIEntityGetNumberOfSources(en); k++)
                printEndpoint(MIDIEntityGetSource(en, k), "source", 4);
            for (ItemCount k = 0; k < MIDIEntityGetNumberOfDestinations(en); k++)
                printEndpoint(MIDIEntityGetDestination(en, k), "destination", 4);
        }
    }
    ItemCount ns = MIDIGetNumberOfSources(), nt = MIDIGetNumberOfDestinations();
    printf("%lu sources, %lu destinations online\n", (unsigned long)ns, (unsigned long)nt);
    for (ItemCount i = 0; i < ns; i++)
        printEndpoint(MIDIGetSource(i), "source", 0);
    for (ItemCount i = 0; i < nt; i++)
        printEndpoint(MIDIGetDestination(i), "destination", 0);
    return 0;
}

static const char *messageName(MIDINotificationMessageID id)
{
    switch (id) {
    case kMIDIMsgSetupChanged: return "setup changed";
    case kMIDIMsgObjectAdded: return "object added";
    case kMIDIMsgObjectRemoved: return "object removed";
    case kMIDIMsgPropertyChanged: return "property changed";
    case kMIDIMsgThruConnectionsChanged: return "thru connections changed";
    case kMIDIMsgSerialPortOwnerChanged: return "serial port owner changed";
    case kMIDIMsgIOError: return "I/O error";
    default: return "?";
    }
}

static void notified(const MIDINotification *n, void *refCon)
{
    (void)refCon;
    printf("notification: %s", messageName(n->messageID));
    if (n->messageID == kMIDIMsgObjectAdded || n->messageID == kMIDIMsgObjectRemoved) {
        const MIDIObjectAddRemoveNotification *a = (const MIDIObjectAddRemoveNotification *)n;
        printf(" child %u (type %d) of %u", (unsigned)a->child, (int)a->childType, (unsigned)a->parent);
    } else if (n->messageID == kMIDIMsgPropertyChanged) {
        const MIDIObjectPropertyChangeNotification *p = (const MIDIObjectPropertyChangeNotification *)n;
        char buf[128] = "";
        if (p->propertyName)
            CFStringGetCString(p->propertyName, buf, sizeof buf, kCFStringEncodingUTF8);
        printf(" %u: %s", (unsigned)p->object, buf);
    }
    printf("\n");
    fflush(stdout);
}

static void printPackets(const MIDIPacketList *pl, const char *who)
{
    const MIDIPacket *p = &pl->packet[0];
    UInt64 now = mach_absolute_time();
    for (UInt32 i = 0; i < pl->numPackets; i++) {
        printf("%s:", who);
        for (UInt16 j = 0; j < p->length; j++)
            printf(" %02x", p->data[j]);
        if (p->timeStamp)
            printf("  (%.0f us after its time stamp)", hostToMicros(now) - hostToMicros(p->timeStamp));
        printf("\n");
        p = MIDIPacketNext(p);
    }
    fflush(stdout);
}

static void destRead(const MIDIPacketList *pl, void *readRefCon, void *srcRefCon)
{
    (void)readRefCon;
    (void)srcRefCon;
    printPackets(pl, "dest");
}

static void portRead(const MIDIPacketList *pl, void *readRefCon, void *srcRefCon)
{
    (void)readRefCon;
    char who[64];
    snprintf(who, sizeof who, "from %u", (unsigned)(uintptr_t)srcRefCon);
    printPackets(pl, who);
}

static void runFor(int seconds)
{
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds > 0 ? seconds : 1e9, false);
}

static MIDIClientRef newClient(void)
{
    MIDIClientRef client = 0;
    OSStatus err = MIDIClientCreate(CFSTR("miditest"), notified, NULL, &client);
    if (err) {
        fprintf(stderr, "MIDIClientCreate: %d\n", (int)err);
        exit(1);
    }
    return client;
}

static int sAdded[2], sReceived;

static void countAdded(const MIDINotification *n, void *refCon)
{
    if (n->messageID == kMIDIMsgObjectAdded)
        sAdded[(uintptr_t)refCon]++;
}

static void countReceived(const MIDIPacketList *pl, void *readRefCon, void *srcRefCon)
{
    (void)readRefCon;
    (void)srcRefCon;
    __atomic_add_fetch(&sReceived, (int)pl->numPackets, __ATOMIC_SEQ_CST);
}

// a new destination of the client: how many clients hear of it, and whether a note gets there
static int stillWorks(const char *after, MIDIClientRef client, MIDIPortRef out)
{
    MIDIEndpointRef dst = 0;
    sAdded[0] = sAdded[1] = 0;
    __atomic_store_n(&sReceived, 0, __ATOMIC_SEQ_CST);
    OSStatus err = MIDIDestinationCreate(client, CFSTR("miditest dispose"), countReceived, NULL, &dst);
    MIDIPacketList pl = { .numPackets = 1, .packet = { { .length = 3, .data = { 0x90, 60, 100 } } } };
    OSStatus sent = MIDISend(out, dst, &pl);
    runFor(1);
    int got = __atomic_load_n(&sReceived, __ATOMIC_SEQ_CST), ok = !err && !sent && sAdded[0] && sAdded[1] && got == 1;
    printf("%s: after %s: create %d, send %d, the clients heard %d and %d times, %d notes came\n", ok ? "ok" : "FAILED",
           after, (int)err, (int)sent, sAdded[0], sAdded[1], got);
    MIDIEndpointDispose(dst);
    return !ok;
}

static int disposeWrong(void)
{
    MIDIClientRef one = 0, two = 0;
    MIDIPortRef out = 0;
    if (MIDIClientCreate(CFSTR("one"), countAdded, (void *)0, &one) || MIDIClientCreate(CFSTR("two"), countAdded, (void *)1, &two) ||
        MIDIOutputPortCreate(two, CFSTR("out"), &out)) {
        fprintf(stderr, "no clients\n");
        return 1;
    }
    int failed = stillWorks("nothing", two, out);
    struct { const char *what; MIDIObjectRef ref; } wrong[] = {
        { "disposing 0", 0 }, { "disposing a port as a client", out }, { "disposing no object", 0x7ffffff0 } };
    for (size_t i = 0; i < sizeof wrong / sizeof *wrong; i++) {
        OSStatus err = MIDIClientDispose(wrong[i].ref);
        printf("%s: %s: %d\n", err == kMIDIInvalidClient ? "ok" : "FAILED", wrong[i].what, (int)err);
        failed += err != kMIDIInvalidClient;
        failed += stillWorks(wrong[i].what, two, out);
    }
    OSStatus first = MIDIClientDispose(one), second = MIDIClientDispose(one);
    printf("%s: a client disposed twice: %d, %d\n", !first && second == kMIDIInvalidClient ? "ok" : "FAILED", (int)first, (int)second);
    failed += first || second != kMIDIInvalidClient;
    MIDIClientDispose(two);
    printf("%d failures\n", failed);
    return failed != 0;
}

static int source(const char *name, int n)
{
    MIDIClientRef client = newClient();
    MIDIEndpointRef src;
    CFStringRef cfName = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    OSStatus err = MIDISourceCreate(client, cfName, &src);
    if (err) {
        fprintf(stderr, "MIDISourceCreate: %d\n", (int)err);
        return 1;
    }
    printf("source %u \"%s\"\n", (unsigned)src, name);
    fflush(stdout);
    runFor(1);
    for (int i = 0; i < n; i++) {
        Byte buffer[256];
        MIDIPacketList *pl = (MIDIPacketList *)buffer;
        MIDIPacket *p = MIDIPacketListInit(pl);
        Byte on[3] = { 0x90, (Byte)(60 + i % 12), 100 }, off[3] = { 0x80, (Byte)(60 + i % 12), 0 };
        p = MIDIPacketListAdd(pl, sizeof buffer, p, mach_absolute_time(), 3, on);
        p = MIDIPacketListAdd(pl, sizeof buffer, p, 0, 3, off);
        err = MIDIReceived(src, pl);
        if (err)
            fprintf(stderr, "MIDIReceived: %d\n", (int)err);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
    }
    MIDIEndpointDispose(src);
    MIDIClientDispose(client);
    printf("sent %d\n", n);
    return 0;
}

static int dest(const char *name, int seconds)
{
    MIDIClientRef client = newClient();
    MIDIEndpointRef dst;
    CFStringRef cfName = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    OSStatus err = MIDIDestinationCreate(client, cfName, destRead, NULL, &dst);
    if (err) {
        fprintf(stderr, "MIDIDestinationCreate: %d\n", (int)err);
        return 1;
    }
    printf("destination %u \"%s\"\n", (unsigned)dst, name);
    fflush(stdout);
    runFor(seconds);
    return 0;
}

static int send_(const char *name, int n)
{
    MIDIClientRef client = newClient();
    MIDIEndpointRef dst = 0;
    CFStringRef cfName = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    for (ItemCount i = 0; i < MIDIGetNumberOfDestinations() && !dst; i++) {
        CFStringRef s = NULL;
        MIDIEndpointRef d = MIDIGetDestination(i);
        if (MIDIObjectGetStringProperty(d, kMIDIPropertyName, &s) == noErr && s) {
            if (CFEqual(s, cfName))
                dst = d;
            CFRelease(s);
        }
    }
    if (!dst) {
        fprintf(stderr, "no destination \"%s\"\n", name);
        return 1;
    }
    MIDIPortRef out;
    MIDIOutputPortCreate(client, CFSTR("out"), &out);
    for (int i = 0; i < n; i++) {
        Byte buffer[64];
        MIDIPacketList *pl = (MIDIPacketList *)buffer;
        MIDIPacket *p = MIDIPacketListInit(pl);
        Byte cc[3] = { 0xB0, 7, (Byte)i };
        MIDIPacketListAdd(pl, sizeof buffer, p, mach_absolute_time(), 3, cc);
        OSStatus err = MIDISend(out, dst, pl);
        if (err)
            fprintf(stderr, "MIDISend: %d\n", (int)err);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
    }
    printf("sent %d to %u\n", n, (unsigned)dst);
    MIDIClientDispose(client);
    return 0;
}

static int listen_(int seconds)
{
    MIDIClientRef client = newClient();
    MIDIPortRef port;
    MIDIInputPortCreate(client, CFSTR("in"), portRead, NULL, &port);
    for (ItemCount i = 0; i < MIDIGetNumberOfSources(); i++) {
        MIDIEndpointRef s = MIDIGetSource(i);
        MIDIPortConnectSource(port, s, (void *)(uintptr_t)s);
        printf("listening to %u\n", (unsigned)s);
    }
    fflush(stdout);
    runFor(seconds);
    return 0;
}

// the IAC round trip: each note out through the bus's destination, the time until its source gives it back
static volatile UInt64 sSentAt, sGotAt;
static dispatch_semaphore_t sGot;

static void iacRead(const MIDIPacketList *pl, void *readRefCon, void *srcRefCon)
{
    (void)pl;
    (void)readRefCon;
    (void)srcRefCon;
    sGotAt = mach_absolute_time();
    dispatch_semaphore_signal(sGot);
}

static MIDIEndpointRef iacEndpoint(Boolean wantSource)
{
    for (ItemCount i = 0; i < MIDIGetNumberOfDevices(); i++) {
        MIDIDeviceRef d = MIDIGetDevice(i);
        CFStringRef driver = NULL;
        Boolean iac = false;
        if (MIDIObjectGetStringProperty(d, kMIDIPropertyDriverOwner, &driver) == noErr && driver) {
            iac = CFStringFind(driver, CFSTR("IAC"), 0).location != kCFNotFound;
            CFRelease(driver);
        }
        if (!iac || MIDIDeviceGetNumberOfEntities(d) == 0)
            continue;
        MIDIEntityRef e = MIDIDeviceGetEntity(d, 0);
        return wantSource ? MIDIEntityGetSource(e, 0) : MIDIEntityGetDestination(e, 0);
    }
    return 0;
}

static int iac(int n)
{
    MIDIClientRef client = newClient();
    MIDIEndpointRef src = iacEndpoint(true), dst = iacEndpoint(false);
    if (!src || !dst) {
        fprintf(stderr, "no IAC Driver bus\n");
        return 1;
    }
    MIDIPortRef in, out;
    MIDIInputPortCreate(client, CFSTR("in"), iacRead, NULL, &in);
    MIDIOutputPortCreate(client, CFSTR("out"), &out);
    MIDIPortConnectSource(in, src, NULL);
    sGot = dispatch_semaphore_create(0);
    double total = 0, worst = 0, best = 1e12;
    int lost = 0;
    for (int i = 0; i < n; i++) {
        Byte buffer[64];
        MIDIPacketList *pl = (MIDIPacketList *)buffer;
        MIDIPacket *p = MIDIPacketListInit(pl);
        Byte on[3] = { 0x90, 60, 100 };
        MIDIPacketListAdd(pl, sizeof buffer, p, 0, 3, on);
        sSentAt = mach_absolute_time();
        MIDISend(out, dst, pl);
        if (dispatch_semaphore_wait(sGot, dispatch_time(DISPATCH_TIME_NOW, 1000000000)) != 0) {
            lost++;
            continue;
        }
        double us = hostToMicros(sGotAt) - hostToMicros(sSentAt);
        total += us;
        if (us > worst)
            worst = us;
        if (us < best)
            best = us;
        usleep(5000);
    }
    int got = n - lost;
    printf("IAC: %d of %d back, %.0f us average, %.0f best, %.0f worst\n", got, n, got ? total / got : 0, got ? best : 0, worst);

    // a note stamped 200 ms ahead: the server holds it until then
    Byte buffer[64];
    MIDIPacketList *pl = (MIDIPacketList *)buffer;
    MIDIPacket *p = MIDIPacketListInit(pl);
    Byte on[3] = { 0x90, 64, 100 };
    UInt64 when = mach_absolute_time() + (UInt64)(200000000.0 * sTimebase.denom / sTimebase.numer);
    MIDIPacketListAdd(pl, sizeof buffer, p, when, 3, on);
    MIDISend(out, dst, pl);
    if (dispatch_semaphore_wait(sGot, dispatch_time(DISPATCH_TIME_NOW, 2000000000)) == 0)
        printf("scheduled: %+.0f us from its time stamp\n", hostToMicros(sGotAt) - hostToMicros(when));
    else
        printf("scheduled: never came\n");
    MIDIClientDispose(client);
    return lost ? 1 : 0;
}

static MIDIDeviceRef iacDevice(void)
{
    for (ItemCount i = 0; i < MIDIGetNumberOfDevices(); i++) {
        MIDIDeviceRef d = MIDIGetDevice(i);
        CFStringRef driver = NULL;
        Boolean iac = false;
        if (MIDIObjectGetStringProperty(d, kMIDIPropertyDriverOwner, &driver) == noErr && driver) {
            iac = CFStringFind(driver, CFSTR("IAC"), 0).location != kCFNotFound;
            CFRelease(driver);
        }
        if (iac)
            return d;
    }
    return 0;
}

static int online(int argc, char **argv)
{
    MIDIDeviceRef d = iacDevice();
    if (!d) {
        fprintf(stderr, "no IAC Driver\n");
        return 1;
    }
    if (argc > 2) {
        OSStatus err = MIDIObjectSetIntegerProperty(d, kMIDIPropertyOffline, atoi(argv[2]) ? 0 : 1);
        if (err)
            fprintf(stderr, "set offline: %d\n", (int)err);
        runFor(1);
    }
    SInt32 offline = 0;
    MIDIObjectGetIntegerProperty(d, kMIDIPropertyOffline, &offline);
    printf("IAC Driver %s, %lu sources and %lu destinations in the system\n", offline ? "offline" : "online",
           (unsigned long)MIDIGetNumberOfSources(), (unsigned long)MIDIGetNumberOfDestinations());
    return 0;
}

#define kPortsProperty CFSTR("org.puredarwin.IAC.ports")

static int ports(int argc, char **argv)
{
    MIDIDeviceRef d = iacDevice();
    if (!d) {
        fprintf(stderr, "no IAC Driver\n");
        return 1;
    }
    CFDictionaryRef dict = NULL;
    MIDIObjectGetDictionaryProperty(d, kPortsProperty, &dict);
    CFArrayRef now = dict ? CFDictionaryGetValue(dict, CFSTR("ports")) : NULL;
    if (argc > 2) {
        // a name already there keeps its bus
        CFMutableArrayRef list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
        for (int a = 2; a < argc; a++) {
            CFStringRef name = CFStringCreateWithCString(NULL, argv[a], kCFStringEncodingUTF8);
            CFMutableDictionaryRef port = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFDictionarySetValue(port, CFSTR("name"), name);
            for (CFIndex i = 0; now && i < CFArrayGetCount(now); i++) {
                CFDictionaryRef old = CFArrayGetValueAtIndex(now, i);
                CFTypeRef oldName = CFDictionaryGetValue(old, CFSTR("name")), id = CFDictionaryGetValue(old, CFSTR("uniqueID"));
                if (oldName && id && CFEqual(oldName, name))
                    CFDictionarySetValue(port, CFSTR("uniqueID"), id);
            }
            CFArrayAppendValue(list, port);
            CFRelease(port);
            CFRelease(name);
        }
        const void *key = CFSTR("ports"), *value = list;
        CFDictionaryRef want = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        OSStatus err = MIDIObjectSetDictionaryProperty(d, kPortsProperty, want);
        if (err)
            fprintf(stderr, "set ports: %d\n", (int)err);
        CFRelease(want);
        CFRelease(list);
        runFor(1);
    }
    if (dict)
        CFRelease(dict);
    for (ItemCount i = 0; i < MIDIDeviceGetNumberOfEntities(d); i++) {
        MIDIEntityRef e = MIDIDeviceGetEntity(d, i);
        printString(e, kMIDIPropertyName, "bus", 0);
        printInteger(e, kMIDIPropertyUniqueID, "  uniqueID", 0);
    }
    return 0;
}

static int sysex(void)
{
    MIDIClientRef client = newClient();
    MIDIEndpointRef src = iacEndpoint(true), dst = iacEndpoint(false);
    if (!src || !dst) {
        fprintf(stderr, "no IAC Driver bus (is it online?)\n");
        return 1;
    }
    MIDIPortRef in, out;
    __block int lists = 0;
    MIDIInputPortCreateWithProtocol(client, CFSTR("ump"), kMIDIProtocol_1_0, &in, ^(const MIDIEventList *el, void *srcConnRefCon) {
        (void)srcConnRefCon;
        const MIDIEventPacket *p = &el->packet[0];
        for (UInt32 i = 0; i < el->numPackets; i++, p = MIDIEventPacketNext(p)) {
            printf("list %d:", ++lists);
            for (UInt32 w = 0; w < p->wordCount; w++)
                printf(" %08X", (unsigned)p->words[w]);
            printf("\n");
        }
    });
    MIDIOutputPortCreate(client, CFSTR("out"), &out);
    MIDIPortConnectSource(in, src, NULL);
    // F0 7D 01 02 03 | 04 05 06 07 08 F7, then 90 3C 64 | 3E 64 on its running status
    static const Byte parts[4][8] = { { 0xF0, 0x7D, 0x01, 0x02, 0x03 }, { 0x04, 0x05, 0x06, 0x07, 0x08, 0xF7 },
                                      { 0x90, 0x3C, 0x64 }, { 0x3E, 0x64 } };
    static const int lengths[4] = { 5, 6, 3, 2 };
    for (int i = 0; i < 4; i++) {
        Byte buffer[64];
        MIDIPacketList *pl = (MIDIPacketList *)buffer;
        MIDIPacketListAdd(pl, sizeof buffer, MIDIPacketListInit(pl), 0, lengths[i], parts[i]);
        OSStatus err = MIDISend(out, dst, pl);
        if (err)
            fprintf(stderr, "MIDISend: %d\n", (int)err);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
    }
    runFor(1);
    printf("expected: 30147D01 02030000 | 30350405 06070800 | 20903C64 | 20903E64\n");
    MIDIClientDispose(client);
    return 0;
}

static MIDIEndpointRef destinationNamed(const char *name)
{
    CFStringRef wanted = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    MIDIEndpointRef found = 0;
    for (ItemCount i = 0; i < MIDIGetNumberOfDestinations() && !found; i++) {
        CFStringRef s = NULL;
        MIDIEndpointRef e = MIDIGetDestination(i);
        if (MIDIObjectGetStringProperty(e, kMIDIPropertyName, &s) == noErr && s) {
            if (CFEqual(s, wanted))
                found = e;
            CFRelease(s);
        }
    }
    CFRelease(wanted);
    return found;
}

static int umpListen(int protocol, int seconds)
{
    MIDIClientRef client = newClient();
    MIDIPortRef in;
    MIDIInputPortCreateWithProtocol(client, CFSTR("ump"), protocol == 2 ? kMIDIProtocol_2_0 : kMIDIProtocol_1_0, &in,
                                    ^(const MIDIEventList *el, void *srcConnRefCon) {
        const MIDIEventPacket *p = &el->packet[0];
        for (UInt32 i = 0; i < el->numPackets; i++, p = MIDIEventPacketNext(p)) {
            printf("source %lu protocol %d:", (unsigned long)(uintptr_t)srcConnRefCon, (int)el->protocol);
            for (UInt32 w = 0; w < p->wordCount; w++)
                printf(" %08X", (unsigned)p->words[w]);
            printf("\n");
        }
    });
    for (ItemCount i = 0; i < MIDIGetNumberOfSources(); i++)
        MIDIPortConnectSource(in, MIDIGetSource(i), (void *)(uintptr_t)MIDIGetSource(i));
    runFor(seconds);
    return 0;
}

static int umpSend(const char *name, int protocol, int count, char **words)
{
    MIDIClientRef client = newClient();
    MIDIEndpointRef dst = destinationNamed(name);
    UInt32 ump[4];
    if (!dst || count > 4) {
        fprintf(stderr, "no destination \"%s\", or more than 4 words\n", name);
        return 1;
    }
    for (int i = 0; i < count; i++)
        ump[i] = (UInt32)strtoul(words[i], NULL, 16);
    MIDIPortRef out;
    MIDIEventList list;
    MIDIOutputPortCreate(client, CFSTR("out"), &out);
    MIDIEventPacket *p = MIDIEventListInit(&list, protocol == 2 ? kMIDIProtocol_2_0 : kMIDIProtocol_1_0);
    MIDIEventListAdd(&list, sizeof list, p, 0, (ByteCount)count, ump);
    printf("MIDISendEventList: %d\n", (int)MIDISendEventList(out, dst, &list));
    runFor(1);
    return 0;
}

static UInt64 sSysexStart;

static void sysexDone(MIDISysexSendRequest *r)
{
    printf("request %s: complete %d, %u bytes left, after %.1f ms\n", (const char *)r->completionRefCon, r->complete,
           (unsigned)r->bytesToSend, hostToMicros(mach_absolute_time() - sSysexStart) / 1000);
}

static int sendSysex(const char *name, int bytes, int stop)
{
    newClient();
    MIDIEndpointRef dst = destinationNamed(name);
    if (!dst || bytes < 2) {
        fprintf(stderr, "no destination \"%s\", or fewer than 2 bytes\n", name);
        return 1;
    }
    Byte *data = malloc((size_t)bytes);
    for (int i = 0; i < bytes; i++)
        data[i] = i == 0 ? 0xF0 : i == bytes - 1 ? 0xF7 : i == 1 ? 0x7D : (Byte)(i & 0x7F);
    static MIDISysexSendRequest r[2];
    sSysexStart = mach_absolute_time();
    for (int i = 0; i < 2; i++) {
        r[i] = (MIDISysexSendRequest){ .destination = dst, .data = data, .bytesToSend = (UInt32)bytes,
                                       .completionProc = sysexDone, .completionRefCon = i ? "2" : "1" };
        OSStatus err = MIDISendSysex(&r[i]);
        if (err)
            printf("MIDISendSysex: %d\n", (int)err);
    }
    if (stop) {
        usleep((useconds_t)stop * 1000);
        r[0].complete = true;
    }
    while (!r[0].complete || !r[1].complete)
        runFor(1);
    runFor(1);
    printf("expected at 3125 bytes a second: %.1f ms each, one after the other\n", bytes / 3.125);
    return 0;
}

static int inject(const char *name)
{
    newClient();
    CFStringRef cfName = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    MIDIEndpointRef src = 0;
    for (ItemCount i = 0; i < MIDIGetNumberOfSources() && !src; i++) {
        CFStringRef s = NULL;
        MIDIEndpointRef e = MIDIGetSource(i);
        if (MIDIObjectGetStringProperty(e, kMIDIPropertyName, &s) == noErr && s) {
            if (CFEqual(s, cfName))
                src = e;
            CFRelease(s);
        }
    }
    if (!src) {
        fprintf(stderr, "no source \"%s\"\n", name);
        return 1;
    }
    Byte buffer[64];
    MIDIPacketList *pl = (MIDIPacketList *)buffer;
    Byte on[3] = { 0x90, 0x7F, 0x7F };
    MIDIPacketListAdd(pl, sizeof buffer, MIDIPacketListInit(pl), 0, 3, on);
    OSStatus err = MIDIReceived(src, pl);
    printf("MIDIReceived on %u: %d (a listener must not get 90 7F 7F)\n", (unsigned)src, (int)err);
    runFor(1);
    return 0;
}

int main(int argc, char **argv)
{
    mach_timebase_info(&sTimebase);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc >= 2 && strcmp(argv[1], "list") == 0) {
        newClient();
        return list();
    }
    if (argc >= 2 && strcmp(argv[1], "watch") == 0) {
        newClient();
        runFor(argc > 2 ? atoi(argv[2]) : 0);
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "source") == 0)
        return source(argv[2], argc > 3 ? atoi(argv[3]) : 20);
    if (argc >= 3 && strcmp(argv[1], "dest") == 0)
        return dest(argv[2], argc > 3 ? atoi(argv[3]) : 0);
    if (argc >= 3 && strcmp(argv[1], "send") == 0)
        return send_(argv[2], argc > 3 ? atoi(argv[3]) : 20);
    if (argc >= 2 && strcmp(argv[1], "listen") == 0)
        return listen_(argc > 2 ? atoi(argv[2]) : 0);
    if (argc >= 2 && strcmp(argv[1], "iac") == 0)
        return iac(argc > 2 ? atoi(argv[2]) : 100);
    if (argc >= 2 && strcmp(argv[1], "online") == 0) {
        newClient();
        return online(argc, argv);
    }
    if (argc >= 2 && strcmp(argv[1], "ports") == 0) {
        newClient();
        return ports(argc, argv);
    }
    if (argc >= 2 && strcmp(argv[1], "sysex") == 0)
        return sysex();
    if (argc >= 3 && strcmp(argv[1], "umplisten") == 0)
        return umpListen(atoi(argv[2]), argc > 3 ? atoi(argv[3]) : 0);
    if (argc >= 5 && strcmp(argv[1], "umpsend") == 0)
        return umpSend(argv[2], atoi(argv[3]), argc - 4, argv + 4);
    if (argc >= 4 && strcmp(argv[1], "sendsysex") == 0)
        return sendSysex(argv[2], atoi(argv[3]), argc > 4 ? atoi(argv[4]) : 0);
    if (argc >= 2 && strcmp(argv[1], "dispose") == 0)
        return disposeWrong();
    if (argc >= 3 && strcmp(argv[1], "inject") == 0)
        return inject(argv[2]);
    fprintf(stderr, "usage: miditest list | watch [s] | source NAME [n] | dest NAME [s] | send NAME [n] | listen [s] | iac [n] | "
                    "online [0|1] | ports [NAME...] | sysex | sendsysex NAME BYTES [STOP] | umplisten 1|2 [s] | "
                    "umpsend NAME 1|2 WORD... | dispose | inject NAME\n");
    return 2;
}
