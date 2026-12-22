// MIDIServer.c - the MIDI server: one per person's session, a LaunchAgent started when a process first looks for it.
// It keeps the MIDI setup (saved under ~/Library/Audio/MIDI Configurations), loads the MIDI drivers and runs them on
// its main thread, takes each process's requests there and what processes send and receive on its I/O thread.
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause

#include "MIDIServer.h"
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <unistd.h>

struct driver *gDrivers;
struct connection *gConnections;
struct connection gServerConnection;
CFRunLoopRef gMainRunLoop, gIORunLoop;

static mach_port_t sServicePort;
static struct driver *sLoading;  // the driver whose factory runs now

static Boolean messageFits(const MIDIMessage *m, CFIndex size)
{
    return size >= (CFIndex)sizeof(MIDIMessage) && (m->header.msgh_bits & MACH_MSGH_BITS_COMPLEX) && m->body.msgh_descriptor_count == 2 &&
           m->port.type == MACH_MSG_PORT_DESCRIPTOR && m->ool.type == MACH_MSG_OOL_DESCRIPTOR;
}

static void setQueueLarge(mach_port_t port)
{
    mach_port_limits_t limits = { MACH_PORT_QLIMIT_LARGE };
    mach_port_set_attributes(mach_task_self(), port, MACH_PORT_LIMITS_INFO, (mach_port_info_t)&limits, MACH_PORT_LIMITS_INFO_COUNT);
}

// a list from another process: every packet inside what came
static Boolean listFits(Boolean packets, const void *payload, size_t size)
{
    const uint8_t *p = payload, *end = p + size;
    if (packets) {
        if (size < offsetof(MIDIPacketList, packet))
            return false;
        const MIDIPacketList *pl = payload;
        const MIDIPacket *k = &pl->packet[0];
        for (UInt32 i = 0; i < pl->numPackets; i++) {
            if ((const uint8_t *)k + offsetof(MIDIPacket, data) > end || &k->data[k->length] > end)
                return false;
            k = MIDIPacketNext(k);
        }
        return pl->numPackets > 0;
    }
    if (size < offsetof(MIDIEventList, packet))
        return false;
    const MIDIEventList *el = payload;
    const MIDIEventPacket *k = &el->packet[0];
    for (UInt32 i = 0; i < el->numPackets; i++) {
        if ((const uint8_t *)k + offsetof(MIDIEventPacket, words) > end ||
            k->wordCount > (size_t)(end - (const uint8_t *)k->words) / sizeof(UInt32))
            return false;
        k = MIDIEventPacketNext(k);
    }
    return el->numPackets > 0 && (el->protocol == kMIDIProtocol_1_0 || el->protocol == kMIDIProtocol_2_0);
}

static kern_return_t reply(mach_port_t to, OSStatus status, const int64_t out[4], CFTypeRef value, mach_port_t carry,
                           mach_msg_type_name_t carryDisposition)
{
    int64_t a[6] = { 0 };
    if (out)
        memcpy(a, out, 4 * sizeof(int64_t));
    CFDataRef data = value ? CFPropertyListCreateData(NULL, value, kCFPropertyListBinaryFormat_v1_0, 0, NULL) : NULL;
    kern_return_t kr = _MIDIMessageSend(to, MACH_MSG_TYPE_MOVE_SEND_ONCE, kMIDIMsgReply, MACH_PORT_NULL, 0, 0, status, a,
                                        data ? CFDataGetBytePtr(data) : NULL, data ? (size_t)CFDataGetLength(data) : 0, carry,
                                        carryDisposition, 100);
    if (kr != MACH_MSG_SUCCESS && kr != MACH_SEND_TIMED_OUT)
        mach_port_deallocate(mach_task_self(), to);
    if (data)
        CFRelease(data);
    return kr;
}

// --- connections ---

static void ioArrived(CFMachPortRef port, void *msg, CFIndex size, void *info);

static void forget(struct connection *c)
{
    serverLock();
    for (struct connection **p = &gConnections; *p; p = &(*p)->next) {
        if (*p == c) {
            *p = c->next;
            break;
        }
    }
    serverUnlock();
    connectionGone(c);
    CFMachPortInvalidate(c->cfRequests);
    CFRelease(c->cfRequests);
    mach_port_mod_refs(mach_task_self(), c->requests, MACH_PORT_RIGHT_RECEIVE, -1);
    mach_port_deallocate(mach_task_self(), c->port);
    if (c->cfIO == NULL) {
        free(c);
        return;
    }
    // its I/O port goes on the I/O thread, where nothing can be reading what came on it any more
    CFRunLoopPerformBlock(gIORunLoop, kCFRunLoopCommonModes, ^{
        CFMachPortInvalidate(c->cfIO);
        CFRelease(c->cfIO);
        mach_port_mod_refs(mach_task_self(), c->io, MACH_PORT_RIGHT_RECEIVE, -1);
        free(c);
    });
    CFRunLoopWakeUp(gIORunLoop);
}

// a connection's own I/O port, made when it first asks for it
static Boolean makeIOPort(struct connection *c)
{
    if (c->cfIO)
        return true;
    mach_port_t io;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &io) != KERN_SUCCESS)
        return false;
    setQueueLarge(io);
    CFMachPortContext context = { 0, c, NULL, NULL, NULL };
    CFMachPortRef cf = CFMachPortCreateWithPort(NULL, io, ioArrived, &context, NULL);
    if (cf == NULL) {
        mach_port_mod_refs(mach_task_self(), io, MACH_PORT_RIGHT_RECEIVE, -1);
        return false;
    }
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(NULL, cf, 0);
    CFRunLoopAddSource(gIORunLoop, source, kCFRunLoopCommonModes);
    CFRelease(source);
    CFRunLoopWakeUp(gIORunLoop);
    c->io = io;
    c->cfIO = cf;
    return true;
}

static void requestArrived(CFMachPortRef port, void *msg, CFIndex size, void *info)
{
    (void)port;
    struct connection *c = info;
    MIDIMessage *m = msg;

    // the process is gone: nothing holds its connection any more (the kernel's notice carries no rights or memory;
    // one a process sends itself with them is only destroyed)
    if (m->header.msgh_id == MACH_NOTIFY_NO_SENDERS) {
        Boolean notice = !(m->header.msgh_bits & MACH_MSGH_BITS_COMPLEX);
        mach_msg_destroy(&m->header);
        if (notice) {
            syslog(LOG_INFO, "process %d disconnected", c->pid);
            forget(c);
        }
        return;
    }
    if (m->header.msgh_id != kMIDIMsgRequest || !messageFits(m, size) ||
        MACH_MSGH_BITS_REMOTE(m->header.msgh_bits) != MACH_MSG_TYPE_MOVE_SEND_ONCE) {
        mach_msg_destroy(&m->header);
        return;
    }
    size_t payloadSize;
    const void *payload = _MIDIMessagePayload(m, &payloadSize);
    mach_port_t to = m->header.msgh_remote_port;
    if (m->op == kMIDIReqIOPort) {
        if (makeIOPort(c))
            reply(to, noErr, NULL, NULL, c->io, MACH_MSG_TYPE_MAKE_SEND);
        else
            reply(to, kMIDIServerStartErr, NULL, NULL, MACH_PORT_NULL, 0);
    } else {
        CFArrayRef args = NULL;
        if (payloadSize) {
            CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, payload, (CFIndex)payloadSize, kCFAllocatorNull);
            args = CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL);
            CFRelease(data);
        }
        int64_t out[4] = { 0 };
        CFTypeRef value = NULL;
        OSStatus err = handleRequest(c, m->op, m->a, args, out, &value);
        reply(to, err, out, value, MACH_PORT_NULL, 0);
        if (value)
            CFRelease(value);
        if (args)
            CFRelease(args);
    }
    _MIDIMessageRelease(m);
}

// a process connects: it gets a port of its own for its requests, where the server also hears when it goes
static void connectArrived(CFMachPortRef port, void *msg, CFIndex size, void *info)
{
    (void)port;
    (void)info;
    MIDIMessage *m = msg;
    if (m->header.msgh_id != kMIDIMsgConnect || !messageFits(m, size) || !MACH_PORT_VALID(m->port.name) ||
        m->port.disposition != MACH_MSG_TYPE_PORT_SEND ||
        MACH_MSGH_BITS_REMOTE(m->header.msgh_bits) != MACH_MSG_TYPE_MOVE_SEND_ONCE) {
        mach_msg_destroy(&m->header);
        return;
    }
    mach_port_t to = m->header.msgh_remote_port;
    struct connection *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        _MIDIMessageRelease(m);
        reply(to, kMIDIServerStartErr, NULL, NULL, MACH_PORT_NULL, 0);
        return;
    }
    c->port = m->port.name;
    c->pid = (pid_t)m->a[0];
    m->port.name = MACH_PORT_NULL;
    _MIDIMessageRelease(m);

    mach_port_t previous = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &c->requests) != KERN_SUCCESS ||
        mach_port_insert_right(mach_task_self(), c->requests, c->requests, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS ||
        mach_port_request_notification(mach_task_self(), c->requests, MACH_NOTIFY_NO_SENDERS, 1, c->requests,
                                       MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) != KERN_SUCCESS) {
        reply(to, kMIDIServerStartErr, NULL, NULL, MACH_PORT_NULL, 0);
        mach_port_deallocate(mach_task_self(), c->port);
        free(c);
        return;
    }
    setQueueLarge(c->requests);
    CFMachPortContext context = { 0, c, NULL, NULL, NULL };
    c->cfRequests = CFMachPortCreateWithPort(NULL, c->requests, requestArrived, &context, NULL);
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(NULL, c->cfRequests, 0);
    CFRunLoopAddSource(gMainRunLoop, source, kCFRunLoopCommonModes);
    CFRelease(source);
    serverLock();
    c->next = gConnections;
    gConnections = c;
    serverUnlock();
    // the send right made above goes to the process; a process gone already never gets it, and its connection goes
    // (one that timed out lost the right with the message, and the connection goes when it hears there are no senders)
    kern_return_t kr = reply(to, noErr, NULL, NULL, c->requests, MACH_MSG_TYPE_MOVE_SEND);
    if (kr != MACH_MSG_SUCCESS && kr != MACH_SEND_TIMED_OUT && kr != MACH_SEND_INTERRUPTED) {
        mach_port_deallocate(mach_task_self(), c->requests);
        forget(c);
        return;
    }
    syslog(LOG_INFO, "process %d connected", c->pid);
}

// what processes send and receive, on the I/O thread
static void ioArrived(CFMachPortRef port, void *msg, CFIndex size, void *info)
{
    (void)port;
    struct connection *c = info;
    MIDIMessage *m = msg;
    if (!messageFits(m, size) || (m->header.msgh_id != kMIDIMsgSend && m->header.msgh_id != kMIDIMsgReceived)) {
        mach_msg_destroy(&m->header);
        return;
    }
    if (!ioAllowed(c, m->header.msgh_id == kMIDIMsgSend, (MIDIObjectRef)m->a[0])) {
        mach_msg_destroy(&m->header);
        return;
    }
    size_t payloadSize;
    const void *payload = _MIDIMessagePayload(m, &payloadSize);
    Boolean packets = m->a[2] == kMIDIListPackets;
    if (listFits(packets, payload, payloadSize)) {
        const MIDIPacketList *pl = packets ? payload : NULL;
        const MIDIEventList *el = packets ? NULL : payload;
        if (m->header.msgh_id == kMIDIMsgSend)
            routeSend((MIDIPortRef)m->a[0], (MIDIEndpointRef)m->a[1], pl, el);
        else
            routeReceived((MIDIEndpointRef)m->a[0], pl, el);
    }
    // I/O has no reply: whatever right or memory the message brought goes back
    mach_msg_destroy(&m->header);
}

// --- the saved setup ---

static char sSetupDir[1024], sSetupPath[1024];
static Boolean sSaveScheduled;

// on the main thread; the plist holds the objects' own dictionaries, so it is written out while they cannot change
static void saveSetup(void)
{
    if (sSetupPath[0] == 0)
        return;
    serverLock();
    CFPropertyListRef plist = setupPlistLocked();
    CFDataRef data = CFPropertyListCreateData(NULL, plist, kCFPropertyListXMLFormat_v1_0, 0, NULL);
    serverUnlock();
    CFRelease(plist);
    if (data == NULL) {
        syslog(LOG_ERR, "cannot save the MIDI setup: it does not make a property list");
        return;
    }
    // ~/Library/Audio/MIDI Configurations, made as needed
    char dir[1024];
    strlcpy(dir, sSetupDir, sizeof(dir));
    for (char *p = dir + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(dir, 0755);
            *p = '/';
        }
    }
    mkdir(dir, 0755);
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s.new", sSetupPath);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        syslog(LOG_ERR, "cannot save the MIDI setup in %s: %s", tmp, strerror(errno));
    else {
        Boolean ok = write(fd, CFDataGetBytePtr(data), (size_t)CFDataGetLength(data)) == CFDataGetLength(data);
        ok = fsync(fd) == 0 && ok;
        close(fd);
        if (!ok || rename(tmp, sSetupPath) != 0) {
            syslog(LOG_ERR, "cannot save the MIDI setup in %s: %s", sSetupPath, strerror(errno));
            unlink(tmp);
        }
    }
    CFRelease(data);
}

static void saveTimerFired(CFRunLoopTimerRef timer, void *info)
{
    (void)info;
    sSaveScheduled = false;
    CFRelease(timer);
    saveSetup();
}

// written a second after the first change since the last save, on the main thread, so a stream of changes is saved too
void setupChanged(void)
{
    CFRunLoopPerformBlock(gMainRunLoop, kCFRunLoopCommonModes, ^{
        if (sSaveScheduled)
            return;
        sSaveScheduled = true;
        CFRunLoopTimerRef t = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1, 0, 0, 0, saveTimerFired, NULL);
        CFRunLoopAddTimer(gMainRunLoop, t, kCFRunLoopCommonModes);
    });
    CFRunLoopWakeUp(gMainRunLoop);
}

static void loadSetup(void)
{
    int fd = open(sSetupPath, O_RDONLY);
    if (fd < 0)
        return;
    struct stat st;
    CFMutableDataRef data = NULL;
    if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < 16 * 1024 * 1024) {
        data = CFDataCreateMutable(NULL, st.st_size);
        CFDataSetLength(data, st.st_size);
        if (read(fd, CFDataGetMutableBytePtr(data), (size_t)st.st_size) != st.st_size) {
            CFRelease(data);
            data = NULL;
        }
    }
    close(fd);
    if (data == NULL)
        return;
    CFPropertyListRef plist = CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL);
    CFRelease(data);
    if (plist == NULL) {
        syslog(LOG_ERR, "the saved MIDI setup in %s cannot be read", sSetupPath);
        return;
    }
    serverLock();
    loadSetupLocked(plist);
    serverUnlock();
    CFRelease(plist);
}

// --- drivers ---

static Boolean loaded(CFStringRef bundleID)
{
    for (struct driver *d = gDrivers; d; d = d->next) {
        if (bundleID && d->bundleID && CFEqual(d->bundleID, bundleID))
            return true;
    }
    return false;
}

static void loadDriver(const char *path)
{
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), true);
    CFBundleRef bundle = url ? CFBundleCreate(NULL, url) : NULL;
    CFStringRef bundleID = bundle ? CFBundleGetIdentifier(bundle) : NULL;
    // the same driver in more than one place: the first found is used
    if (bundle == NULL || bundleID == NULL || loaded(bundleID)) {
        if (bundle)
            CFRelease(bundle);
        if (url)
            CFRelease(url);
        return;
    }
    CFRelease(bundle);
    CFPlugInRef plugin = CFPlugInCreate(NULL, url);
    CFRelease(url);
    if (plugin == NULL)
        return;
    CFArrayRef factories = CFPlugInFindFactoriesForPlugInTypeInPlugIn(kMIDIDriverTypeID, plugin);
    for (CFIndex i = 0; factories && i < CFArrayGetCount(factories); i++) {
        CFUUIDRef factory = CFArrayGetValueAtIndex(factories, i);
        struct driver *d = calloc(1, sizeof(*d));
        if (d == NULL)
            break;
        d->plugin = (CFPlugInRef)CFRetain(plugin);
        d->bundleID = CFStringCreateCopy(NULL, CFBundleGetIdentifier(CFPlugInGetBundle(plugin)));
        sLoading = d;
        IUnknownVTbl **iunknown = CFPlugInInstanceCreate(NULL, factory, kMIDIDriverTypeID);
        sLoading = NULL;
        if (iunknown) {
            void *ref = NULL;
            if ((*iunknown)->QueryInterface(iunknown, CFUUIDGetUUIDBytes(kMIDIDriverInterface3ID), &ref) == S_OK && ref)
                d->version = 3;
            else if ((*iunknown)->QueryInterface(iunknown, CFUUIDGetUUIDBytes(kMIDIDriverInterface2ID), &ref) == S_OK && ref)
                d->version = 2;
            else if ((*iunknown)->QueryInterface(iunknown, CFUUIDGetUUIDBytes(kMIDIDriverInterfaceID), &ref) == S_OK && ref)
                d->version = 1;
            (*iunknown)->Release(iunknown);
            d->ref = ref;
        }
        if (d->ref == NULL) {
            syslog(LOG_ERR, "MIDI driver %s: no driver interface", path);
            CFRelease(d->plugin);
            CFRelease(d->bundleID);
            free(d);
            continue;
        }
        serverLock();
        struct driver **tail = &gDrivers;
        while (*tail)
            tail = &(*tail)->next;
        *tail = d;
        serverUnlock();
        syslog(LOG_INFO, "MIDI driver %s, version %d", path, d->version);
    }
    if (factories)
        CFRelease(factories);
    CFRelease(plugin);
}

static void loadDriversIn(const char *dir)
{
    DIR *d = opendir(dir);
    if (d == NULL)
        return;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n > 7 && strcmp(e->d_name + n - 7, ".plugin") == 0) {
            char path[2048];
            snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
            loadDriver(path);
        }
    }
    closedir(d);
}

static void startDriver(struct driver *d)
{
    MIDIDriverRef ref = d->ref;
    if (d->version == 1) {
        // a version 1 driver finds its devices itself; one found again keeps the unique IDs it was saved with
        serverLock();
        releaseDriverDevicesLocked(d);
        MIDIDeviceListRef found = newDeviceListLocked();
        serverUnlock();
        if ((*ref)->FindDevices)
            (*ref)->FindDevices(ref, found);
        for (ItemCount i = 0; i < MIDIDeviceListGetNumberOfDevices(found); i++) {
            MIDIDeviceRef dev = MIDIDeviceListGetDevice(found, i);
            serverLock();
            adoptSavedLocked(d, dev);
            serverUnlock();
            MIDISetupAddDevice(dev);
        }
        d->started = found;
    } else {
        serverLock();
        d->started = driverDevicesLocked(d, true);
        serverUnlock();
    }
    if ((*ref)->Start)
        (*ref)->Start(ref, d->started);
}

static void stopDriver(struct driver *d)
{
    if ((*d->ref)->Stop)
        (*d->ref)->Stop(d->ref);
    serverLock();
    disposeDeviceListLocked(d->started);
    d->started = 0;
    serverUnlock();
}

void restartDrivers(void)
{
    for (struct driver *d = gDrivers; d; d = d->next) {
        stopDriver(d);
        startDriver(d);
    }
    serverLock();
    noteOrphansLocked();
    serverUnlock();
    flushNotifications();
}

// --- the server's side of the calls drivers make ---

static OSStatus backendRequest(int32_t op, const int64_t a[6], CFArrayRef args, int64_t out[4], CFTypeRef *outValue)
{
    return handleRequest(&gServerConnection, op, a, args, out, outValue);
}

static struct driver *driverFor(MIDIDriverRef ref)
{
    for (struct driver *d = gDrivers; d; d = d->next) {
        if (d->ref == ref)
            return d;
    }
    return sLoading;
}

static OSStatus backendDeviceCreate(MIDIDriverRef owner, CFStringRef name, CFStringRef manufacturer, CFStringRef model, MIDIDeviceRef *out)
{
    serverLock();
    struct driver *d = driverFor(owner);
    *out = d ? newDeviceLocked(d, name, manufacturer, model) : 0;
    serverUnlock();
    return *out ? noErr : d ? kMIDIUnknownError : kMIDINotPermitted;
}

static ItemCount backendDeviceListCount(MIDIDeviceListRef list)
{
    serverLock();
    struct object *l = objectFor(list, kObjDeviceList);
    ItemCount n = l ? l->itemCount : 0;
    serverUnlock();
    return n;
}

static MIDIDeviceRef backendDeviceListGet(MIDIDeviceListRef list, ItemCount index)
{
    serverLock();
    struct object *l = objectFor(list, kObjDeviceList);
    MIDIDeviceRef d = l && index < l->itemCount ? l->items[index] : 0;
    serverUnlock();
    return d;
}

static OSStatus backendDeviceListAdd(MIDIDeviceListRef list, MIDIDeviceRef device)
{
    serverLock();
    OSStatus err = objectFor(list, kObjDeviceList) && objectFor(device, kObjDevice) ? noErr : kMIDIObjectNotFound;
    if (err == noErr)
        deviceListAddLocked(list, device);
    serverUnlock();
    return err;
}

static OSStatus backendDeviceListDispose(MIDIDeviceListRef list)
{
    serverLock();
    OSStatus err = objectFor(list, kObjDeviceList) ? noErr : kMIDIObjectNotFound;
    for (struct driver *d = gDrivers; d; d = d->next) {
        if (d->started == list)
            err = kMIDINotPermitted;  // the system's until the driver stops
    }
    if (err == noErr)
        disposeDeviceListLocked(list);
    serverUnlock();
    return err;
}

static OSStatus backendSetRefCons(MIDIEndpointRef endpoint, void *ref1, void *ref2)
{
    serverLock();
    struct object *e = objectFor(endpoint, 0);
    OSStatus err = e && (e->kind == kObjSource || e->kind == kObjDestination) ? noErr : kMIDIObjectNotFound;
    if (err == noErr) {
        e->refCon1 = ref1;
        e->refCon2 = ref2;
    }
    serverUnlock();
    return err;
}

static OSStatus backendGetRefCons(MIDIEndpointRef endpoint, void **ref1, void **ref2)
{
    serverLock();
    struct object *e = objectFor(endpoint, 0);
    OSStatus err = e && (e->kind == kObjSource || e->kind == kObjDestination) ? noErr : kMIDIObjectNotFound;
    if (ref1)
        *ref1 = err == noErr ? e->refCon1 : NULL;
    if (ref2)
        *ref2 = err == noErr ? e->refCon2 : NULL;
    serverUnlock();
    return err;
}

static CFRunLoopRef backendIORunLoop(void)
{
    return gIORunLoop;
}

// a new list, which the caller disposes
static MIDIDeviceListRef backendDriverDeviceList(MIDIDriverRef ref)
{
    serverLock();
    struct driver *d = driverFor(ref);
    MIDIDeviceListRef list = d ? driverDevicesLocked(d, false) : 0;
    serverUnlock();
    return list;
}

static OSStatus backendEnableMonitoring(MIDIDriverRef ref, Boolean enabled)
{
    serverLock();
    struct driver *d = driverFor(ref);
    if (d)
        d->monitoring = enabled;
    serverUnlock();
    return d ? noErr : kMIDIObjectNotFound;
}

static const MIDIServerBackend sBackend = {
    backendRequest, routeSend, routeReceived, backendDeviceCreate, backendDeviceListCount, backendDeviceListGet,
    backendDeviceListAdd, backendDeviceListDispose, backendSetRefCons, backendGetRefCons, backendIORunLoop,
    backendDriverDeviceList, backendEnableMonitoring,
};

// --- threads ---

static dispatch_semaphore_t sIOReady;

static void *ioThread(void *arg)
{
    (void)arg;
    pthread_setname_np("org.puredarwin.midiserver.io");
    _MIDIThreadSetRealtime();
    gIORunLoop = (CFRunLoopRef)CFRetain(CFRunLoopGetCurrent());
    schedulerStart(gIORunLoop);
    dispatch_semaphore_signal(sIOReady);
    CFRunLoopRun();
    return NULL;
}

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    openlog("MIDIServer", LOG_PID, LOG_USER);
    gMainRunLoop = CFRunLoopGetMain();

    if (bootstrap_check_in(bootstrap_port, kMIDIServerServiceName, &sServicePort) != KERN_SUCCESS) {
        syslog(LOG_ERR, "%s: not started by launchd", kMIDIServerServiceName);
        return 1;
    }
    setQueueLarge(sServicePort);

    // the user's entry, then HOME, as CoreFoundation finds the home directory on macOS (before them CF also looks at
    // CFFIXED_USER_HOME, which the server does not)
    struct passwd *pw = getpwuid(getuid());
    const char *home = pw && pw->pw_dir ? pw->pw_dir : getenv("HOME");
    if (home) {
        snprintf(sSetupDir, sizeof(sSetupDir), "%s/Library/Audio/MIDI Configurations", home);
        snprintf(sSetupPath, sizeof(sSetupPath), "%s/Setup.plist", sSetupDir);
    }

    _MIDIServerInstall(&sBackend);
    sIOReady = dispatch_semaphore_create(0);
    pthread_t io;
    int started = pthread_create(&io, NULL, ioThread, NULL);
    if (started != 0) {
        syslog(LOG_ERR, "no thread for the MIDI I/O: %s", strerror(started));
        return 1;
    }
    if (dispatch_semaphore_wait(sIOReady, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) != 0) {
        syslog(LOG_ERR, "the MIDI I/O thread did not come up in 10 seconds");
        return 1;
    }

    loadSetup();
    if (home) {
        char dir[1024];
        snprintf(dir, sizeof(dir), "%s/Library/Audio/MIDI Drivers", home);
        loadDriversIn(dir);
    }
    loadDriversIn("/Library/Audio/MIDI Drivers");
    loadDriversIn("/System/Library/Extensions");
    for (struct driver *d = gDrivers; d; d = d->next)
        startDriver(d);
    flushNotifications();

    // launchd's stop: the setup is saved first
    signal(SIGTERM, SIG_IGN);
    dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_global_queue(0, 0));
    dispatch_source_set_event_handler(term, ^{
        CFRunLoopPerformBlock(gMainRunLoop, kCFRunLoopCommonModes, ^{
            saveSetup();
            exit(0);
        });
        CFRunLoopWakeUp(gMainRunLoop);
    });
    dispatch_resume(term);

    // processes connect once the drivers have made their devices
    CFMachPortContext context = { 0, NULL, NULL, NULL, NULL };
    CFMachPortRef service = CFMachPortCreateWithPort(NULL, sServicePort, connectArrived, &context, NULL);
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(NULL, service, 0);
    CFRunLoopAddSource(gMainRunLoop, source, kCFRunLoopCommonModes);
    CFRelease(source);
    syslog(LOG_INFO, "running");
    CFRunLoopRun();
    return 0;
}
