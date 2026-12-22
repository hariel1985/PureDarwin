// MIDIClient.c - the CoreMIDI calls: the objects live in the MIDI server, which a process reaches by Mach messages
// (inside the server, where drivers run, the same calls go straight to it)
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause

// A process has one connection to the server, made by its first MIDIClientCreate: the server sends deliveries and
// notifications to the process's port, where a high-priority receive thread of the framework calls the read procs
// and blocks; notifications go to a notify proc on the run loop that was current when MIDIClientCreate was first
// called, and to a notify block on a queue of their own, as macOS's CoreMIDI does. What is sent or received goes to
// the server's I/O port without waiting for an answer; everything else is a request with a reply.

#include "MIDIPrivate.h"
#include <Block.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <servers/bootstrap.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

const CFStringRef kMIDIPropertyName = CFSTR("name");
const CFStringRef kMIDIPropertyManufacturer = CFSTR("manufacturer");
const CFStringRef kMIDIPropertyModel = CFSTR("model");
const CFStringRef kMIDIPropertyUniqueID = CFSTR("uniqueID");
const CFStringRef kMIDIPropertyDeviceID = CFSTR("deviceID");
const CFStringRef kMIDIPropertyReceiveChannels = CFSTR("receiveChannels");
const CFStringRef kMIDIPropertyTransmitChannels = CFSTR("transmitChannels");
const CFStringRef kMIDIPropertyMaxSysExSpeed = CFSTR("maxSysExSpeed");
const CFStringRef kMIDIPropertyAdvanceScheduleTimeMuSec = CFSTR("scheduleAheadMuSec");
const CFStringRef kMIDIPropertyIsEmbeddedEntity = CFSTR("embedded");
const CFStringRef kMIDIPropertyIsBroadcast = CFSTR("broadcast");
const CFStringRef kMIDIPropertySingleRealtimeEntity = CFSTR("single realtime entity");
const CFStringRef kMIDIPropertyConnectionUniqueID = CFSTR("connUniqueID");
const CFStringRef kMIDIPropertyOffline = CFSTR("offline");
const CFStringRef kMIDIPropertyPrivate = CFSTR("private");
const CFStringRef kMIDIPropertyDriverOwner = CFSTR("driver");
const CFStringRef kMIDIPropertyFactoryPatchNameFile = CFSTR("factoryPatchFile");
const CFStringRef kMIDIPropertyUserPatchNameFile = CFSTR("userPatchFile");
const CFStringRef kMIDIPropertyNameConfiguration = CFSTR("nameConfiguration");
const CFStringRef kMIDIPropertyNameConfigurationDictionary = CFSTR("nameConfigurationDictionary");
const CFStringRef kMIDIPropertyImage = CFSTR("image");
const CFStringRef kMIDIPropertyDriverVersion = CFSTR("driverVersion");
const CFStringRef kMIDIPropertySupportsGeneralMIDI = CFSTR("supports General MIDI");
const CFStringRef kMIDIPropertySupportsMMC = CFSTR("supports MMC");
const CFStringRef kMIDIPropertyCanRoute = CFSTR("can route");
const CFStringRef kMIDIPropertyReceivesClock = CFSTR("receives clock");
const CFStringRef kMIDIPropertyReceivesMTC = CFSTR("receives MTC");
const CFStringRef kMIDIPropertyReceivesNotes = CFSTR("receives notes");
const CFStringRef kMIDIPropertyReceivesProgramChanges = CFSTR("receives program changes");
const CFStringRef kMIDIPropertyReceivesBankSelectMSB = CFSTR("receives bank select MSB");
const CFStringRef kMIDIPropertyReceivesBankSelectLSB = CFSTR("receives bank select LSB");
const CFStringRef kMIDIPropertyTransmitsClock = CFSTR("transmits clock");
const CFStringRef kMIDIPropertyTransmitsMTC = CFSTR("transmits MTC");
const CFStringRef kMIDIPropertyTransmitsNotes = CFSTR("transmits notes");
const CFStringRef kMIDIPropertyTransmitsProgramChanges = CFSTR("transmits program changes");
const CFStringRef kMIDIPropertyTransmitsBankSelectMSB = CFSTR("transmits bank select MSB");
const CFStringRef kMIDIPropertyTransmitsBankSelectLSB = CFSTR("transmits bank select LSB");
const CFStringRef kMIDIPropertyPanDisruptsStereo = CFSTR("pan disrupts stereo");
const CFStringRef kMIDIPropertyIsSampler = CFSTR("is sampler");
const CFStringRef kMIDIPropertyIsDrumMachine = CFSTR("is drum machine");
const CFStringRef kMIDIPropertyIsMixer = CFSTR("is mixer");
const CFStringRef kMIDIPropertyIsEffectUnit = CFSTR("is effect unit");
const CFStringRef kMIDIPropertyMaxReceiveChannels = CFSTR("max receive channels");
const CFStringRef kMIDIPropertyMaxTransmitChannels = CFSTR("max transmit channels");
const CFStringRef kMIDIPropertyDriverDeviceEditorApp = CFSTR("editorApp");
const CFStringRef kMIDIPropertySupportsShowControl = CFSTR("supports MSC");
const CFStringRef kMIDIPropertyDisplayName = CFSTR("displayName");
const CFStringRef kMIDIPropertyProtocolID = CFSTR("protocol");
const CFStringRef kMIDIPropertyUMPActiveGroupBitmap = CFSTR("active group bitmap");
const CFStringRef kMIDIPropertyUMPCanTransmitGroupless = CFSTR("ump endpoint");
const CFStringRef kMIDIPropertyAssociatedEndpoint = CFSTR("associated endpoint");
const CFStringRef kMIDIDriverPropertyUsesSerial = CFSTR("MIDIDriverUsesSerial");

// MacErrors.h's, which CoreMIDI returns for a bad argument
#ifndef paramErr
#define paramErr (-50)
#endif

// how long a send to the server may wait for room in its queue
// what goes to the I/O port gives up after this; requests wait for the server however long it takes
#define kSendTimeoutMS 1000

// --- this process's own records: what the server cannot call ---

enum { kLocalClient = 1, kLocalInputPort, kLocalOutputPort, kLocalDestination };

struct local {
    MIDIObjectRef ref;
    UInt32 kind;
    MIDIClientRef client;
    MIDIProtocolID protocol;   // the protocol of the event lists a receiver takes
    Boolean takesPackets;      // receivers made with a read proc or read block take packet lists
    MIDINotifyProc notifyProc;
    MIDIReadProc readProc;
    void *refCon;
    void *block;               // MIDINotifyBlock, MIDIReadBlock or MIDIReceiveBlock, copied
    struct _MIDIByteStream stream;  // destinations: the bytes sent to it, read into event lists
};

struct localConnection {
    MIDIPortRef port;
    MIDIEndpointRef source;
    void *refCon;
    struct _MIDIByteStream stream;  // the bytes from the source, read into event lists
};

static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sDelivered = PTHREAD_COND_INITIALIZER;
static struct local *sLocals;
static size_t sLocalCount, sLocalCapacity;
static struct localConnection *sConnections;
static size_t sConnectionCount, sConnectionCapacity;
static MIDIObjectRef sDelivering;     // the receiver whose read proc or block runs now
static MIDIClientRef sDeliveringClient;  // and its client
static pthread_t sDeliveryThread;     // where it runs
static Boolean sReceiving;            // the receive thread has started
static UInt32 sCreating;              // ports and destinations being made
static CFRunLoopRef sNotifyRunLoop;   // the current run loop of the first MIDIClientCreate
static dispatch_queue_t sNotifyQueue; // notify blocks
static dispatch_queue_t sLocalQueue;  // deliveries inside the server

static const MIDIServerBackend *sBackend;
static mach_port_t sServer, sIOPort, sClientPort;
static pthread_key_t sReplyPortKey;

static struct local *findLocal(MIDIObjectRef ref, UInt32 kind)
{
    for (size_t i = 0; i < sLocalCount; i++) {
        if (sLocals[i].ref == ref && (kind == 0 || sLocals[i].kind == kind))
            return &sLocals[i];
    }
    return NULL;
}

// false when there is no memory for the record; the list is as it was
static Boolean addLocal(const struct local *l)
{
    if (sLocalCount == sLocalCapacity) {
        size_t capacity = sLocalCapacity ? sLocalCapacity * 2 : 16;
        struct local *more = realloc(sLocals, capacity * sizeof(*sLocals));
        if (more == NULL)
            return false;
        sLocals = more;
        sLocalCapacity = capacity;
    }
    sLocals[sLocalCount++] = *l;
    return true;
}

static void removeConnectionsLocked(MIDIObjectRef ref)
{
    for (size_t i = 0; i < sConnectionCount;) {
        if (sConnections[i].port == ref || sConnections[i].source == ref)
            sConnections[i] = sConnections[--sConnectionCount];
        else
            i++;
    }
}

static void removeLocalLocked(struct local *l)
{
    removeConnectionsLocked(l->ref);
    if (l->block)
        Block_release(l->block);
    *l = sLocals[--sLocalCount];
}

// a read proc or block that is running when its receiver (or the receiver's client) goes runs to its end before the
// dispose call returns
static void waitForDeliveryLocked(MIDIObjectRef ref, MIDIClientRef client)
{
    while (sDelivering && (sDelivering == ref || sDeliveringClient == client) && !pthread_equal(sDeliveryThread, pthread_self()))
        pthread_cond_wait(&sDelivered, &sLock);
}

// --- the connection to the server ---

static void releaseReplyPort(void *p)
{
    mach_port_mod_refs(mach_task_self(), (mach_port_t)(uintptr_t)p, MACH_PORT_RIGHT_RECEIVE, -1);
}

static void makeReplyKey(void)
{
    pthread_key_create(&sReplyPortKey, releaseReplyPort);
}

// each thread waits for its replies on a port of its own
static mach_port_t replyPort(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, makeReplyKey);
    mach_port_t port = (mach_port_t)(uintptr_t)pthread_getspecific(sReplyPortKey);
    if (port == MACH_PORT_NULL) {
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS)
            return MACH_PORT_NULL;
        pthread_setspecific(sReplyPortKey, (void *)(uintptr_t)port);
    }
    return port;
}

typedef union {
    MIDIMessage m;
    uint8_t bytes[kMIDIMessageMax];
} MessageBuffer;

// the reply to a message just sent with replyPort(); a dead server sends the send-once notification instead
static kern_return_t receiveReply(mach_port_t port, MessageBuffer *buf)
{
    kern_return_t kr = mach_msg(&buf->m.header, MACH_RCV_MSG, 0, sizeof(*buf), port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    if (kr == MACH_MSG_SUCCESS && buf->m.header.msgh_id != kMIDIMsgReply) {
        mach_msg_destroy(&buf->m.header);
        return MACH_RCV_INVALID_NAME;
    }
    return kr;
}

static void incoming(mach_msg_id_t msgID, const int64_t a[6], const void *payload, size_t size);

// the buffer it is given is its own from then on
static void *receiveThread(void *arg)
{
    MessageBuffer *buf = arg;
    _MIDIThreadSetRealtime();
    for (;;) {
        kern_return_t kr = mach_msg(&buf->m.header, MACH_RCV_MSG, 0, sizeof(*buf), sClientPort, MACH_MSG_TIMEOUT_NONE,
                                    MACH_PORT_NULL);
        if (kr != MACH_MSG_SUCCESS) {
            if (kr == MACH_RCV_INVALID_NAME || kr == MACH_RCV_PORT_DIED)
                break;
            continue;
        }
        size_t size;
        const void *payload = (buf->m.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) ? _MIDIMessagePayload(&buf->m, &size) : NULL;
        if (payload)
            incoming(buf->m.header.msgh_id, buf->m.a, payload, size);
        if (buf->m.header.msgh_bits & MACH_MSGH_BITS_COMPLEX)
            _MIDIMessageRelease(&buf->m);
        else
            mach_msg_destroy(&buf->m.header);
    }
    free(buf);
    return NULL;
}

static void dropConnectionLocked(void)
{
    if (sServer)
        mach_port_deallocate(mach_task_self(), sServer);
    if (sIOPort)
        mach_port_deallocate(mach_task_self(), sIOPort);
    sServer = sIOPort = MACH_PORT_NULL;
}

// the first client of a process connects it; the server, a LaunchAgent, starts on demand
static OSStatus connectLocked(void)
{
    if (sBackend || sServer)
        return noErr;
    mach_port_t server = MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port, kMIDIServerServiceName, &server) != KERN_SUCCESS)
        return kMIDINoConnection;
    if (sClientPort == MACH_PORT_NULL) {
        mach_port_t port;
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS) {
            mach_port_deallocate(mach_task_self(), server);
            return kMIDIServerStartErr;
        }
        mach_port_limits_t limits = { MACH_PORT_QLIMIT_LARGE };
        mach_port_set_attributes(mach_task_self(), port, MACH_PORT_LIMITS_INFO, (mach_port_info_t)&limits, MACH_PORT_LIMITS_INFO_COUNT);
        sClientPort = port;
    }
    mach_port_t reply = replyPort();
    MessageBuffer *buf = malloc(sizeof(*buf));
    if (buf == NULL) {
        mach_port_deallocate(mach_task_self(), server);
        return kMIDIServerStartErr;
    }
    int64_t a[6] = { getpid() };
    // the reply carries this process's connection, where its requests go
    kern_return_t kr = _MIDIMessageSend(server, MACH_MSG_TYPE_COPY_SEND, kMIDIMsgConnect, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE, 0, 0, a,
                                        NULL, 0, sClientPort, MACH_MSG_TYPE_MAKE_SEND, -1);
    mach_port_deallocate(mach_task_self(), server);
    mach_port_t connection = MACH_PORT_NULL, io = MACH_PORT_NULL;
    if (kr == MACH_MSG_SUCCESS && (kr = receiveReply(reply, buf)) == MACH_MSG_SUCCESS) {
        if (buf->m.status == noErr) {
            connection = buf->m.port.name;
            buf->m.port.name = MACH_PORT_NULL;
        }
        _MIDIMessageRelease(&buf->m);
    }
    // and the server's I/O port, where what is sent and received goes
    int64_t none[6] = { 0 };
    if (MACH_PORT_VALID(connection) &&
        _MIDIMessageSend(connection, MACH_MSG_TYPE_COPY_SEND, kMIDIMsgRequest, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE, kMIDIReqIOPort, 0,
                         none, NULL, 0, MACH_PORT_NULL, 0, -1) == MACH_MSG_SUCCESS &&
        receiveReply(reply, buf) == MACH_MSG_SUCCESS) {
        if (buf->m.status == noErr) {
            io = buf->m.port.name;
            buf->m.port.name = MACH_PORT_NULL;
        }
        _MIDIMessageRelease(&buf->m);
    }
    OSStatus err = noErr;
    if (MACH_PORT_VALID(connection) && MACH_PORT_VALID(io)) {
        sServer = connection;
        sIOPort = io;
    } else {
        if (MACH_PORT_VALID(connection))
            mach_port_deallocate(mach_task_self(), connection);
        if (MACH_PORT_VALID(io))
            mach_port_deallocate(mach_task_self(), io);
        err = kMIDINoConnection;
    }
    if (err == noErr && !sReceiving) {
        pthread_t thread;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        sReceiving = pthread_create(&thread, &attr, receiveThread, buf) == 0;
        pthread_attr_destroy(&attr);
        if (sReceiving) {
            buf = NULL;
        } else {  // nothing would receive what the server sends: no connection, and the next call tries again
            dropConnectionLocked();
            err = kMIDIServerStartErr;
        }
    }
    free(buf);
    return err;
}

// a request to the server, or straight to it inside the server
static OSStatus call(int32_t op, const int64_t a[6], CFArrayRef args, int64_t out[4], CFTypeRef *outValue)
{
    int64_t ignored[4] = { 0 };
    if (out == NULL)
        out = ignored;
    if (outValue)
        *outValue = NULL;
    if (sBackend)
        return sBackend->request(op, a, args, out, outValue);

    pthread_mutex_lock(&sLock);
    OSStatus err = connectLocked();
    mach_port_t server = sServer;
    if (server)
        mach_port_mod_refs(mach_task_self(), server, MACH_PORT_RIGHT_SEND, 1);
    pthread_mutex_unlock(&sLock);
    if (err)
        return err;

    CFDataRef blob = args ? CFPropertyListCreateData(NULL, args, kCFPropertyListBinaryFormat_v1_0, 0, NULL) : NULL;
    mach_port_t reply = replyPort();
    MessageBuffer *buf = malloc(sizeof(*buf));
    if (buf == NULL) {
        if (blob)
            CFRelease(blob);
        mach_port_deallocate(mach_task_self(), server);
        return kMIDIUnknownError;
    }
    kern_return_t kr = _MIDIMessageSend(server, MACH_MSG_TYPE_COPY_SEND, kMIDIMsgRequest, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE, op, 0, a,
                                        blob ? CFDataGetBytePtr(blob) : NULL, blob ? (size_t)CFDataGetLength(blob) : 0,
                                        MACH_PORT_NULL, 0, -1);
    if (blob)
        CFRelease(blob);
    if (kr == MACH_MSG_SUCCESS)
        kr = receiveReply(reply, buf);
    mach_port_deallocate(mach_task_self(), server);
    if (kr != MACH_MSG_SUCCESS) {
        free(buf);
        if (kr == MACH_SEND_INVALID_DEST || kr == MACH_RCV_INVALID_NAME) {  // the server is gone
            pthread_mutex_lock(&sLock);
            if (sServer == server)
                dropConnectionLocked();
            pthread_mutex_unlock(&sLock);
        }
        return kMIDINoConnection;
    }
    err = buf->m.status;
    memcpy(out, buf->m.a, 4 * sizeof(int64_t));
    size_t size;
    const void *payload = _MIDIMessagePayload(&buf->m, &size);
    if (outValue && size) {
        CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, payload, (CFIndex)size, kCFAllocatorNull);
        *outValue = CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL);
        CFRelease(data);
    }
    _MIDIMessageRelease(&buf->m);
    free(buf);
    return err;
}

// request arguments: a missing string goes as false, which the server takes for none
static CFArrayRef argsOf(CFTypeRef a0, CFTypeRef a1, CFTypeRef a2)
{
    const void *v[3] = { a0 ? a0 : kCFBooleanFalse, a1 ? a1 : kCFBooleanFalse, a2 ? a2 : kCFBooleanFalse };
    return CFArrayCreate(NULL, v, 3, &kCFTypeArrayCallBacks);
}

static OSStatus callWith(int32_t op, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, CFTypeRef s0, CFTypeRef s1,
                         CFTypeRef s2, int64_t out[4], CFTypeRef *outValue)
{
    int64_t a[6] = { a0, a1, a2, a3, a4, 0 };
    CFArrayRef args = argsOf(s0, s1, s2);
    OSStatus err = call(op, a, args, out, outValue);
    CFRelease(args);
    return err;
}

// --- deliveries and notifications ---

static void deliver(const int64_t a[6], const void *payload, size_t size)
{
    MIDIObjectRef receiver = (MIDIObjectRef)a[0], source = (MIDIObjectRef)a[1];
    Boolean packets = a[2] == kMIDIListPackets;

    pthread_mutex_lock(&sLock);
    struct local *r = findLocal(receiver, 0);
    // a destination another process sends to as soon as it learns of it may not have its record yet
    while (r == NULL && sCreating) {
        pthread_cond_wait(&sDelivered, &sLock);
        r = findLocal(receiver, 0);
    }
    if (r == NULL || (r->kind != kLocalInputPort && r->kind != kLocalDestination)) {
        pthread_mutex_unlock(&sLock);
        return;
    }
    struct local l = *r;
    void *connRefCon = NULL;
    struct _MIDIByteStream *stream = r->kind == kLocalDestination ? &r->stream : NULL;
    for (size_t i = 0; i < sConnectionCount; i++) {
        if (sConnections[i].port == receiver && sConnections[i].source == source) {
            connRefCon = sConnections[i].refCon;
            stream = &sConnections[i].stream;
        }
    }

    // the list as the receiver takes lists; a byte stream is read on where its last list left off
    void *list = NULL;
    const void *given = payload;
    if (packets && size >= offsetof(MIDIPacketList, packet) && _MIDIPacketListSize(payload) <= size) {
        if (!l.takesPackets)
            given = list = _MIDIEventsFromPackets(payload, l.protocol, stream);
    } else if (!packets && size >= offsetof(MIDIEventList, packet) && _MIDIEventListSize(payload) <= size) {
        const MIDIEventList *el = payload;
        if (l.takesPackets)
            given = list = _MIDIPacketsFromEvents(el);
        else if (el->protocol != l.protocol)
            given = list = _MIDIEventsInProtocol(el, l.protocol);
    } else {
        given = NULL;
    }
    if (l.block)
        l.block = Block_copy(l.block);
    sDelivering = receiver;
    sDeliveringClient = l.client;
    sDeliveryThread = pthread_self();
    pthread_mutex_unlock(&sLock);

    if (given) {
        if (l.takesPackets && l.readProc)
            l.readProc(given, l.refCon, connRefCon);
        else if (l.takesPackets && l.block)
            ((MIDIReadBlock)l.block)(given, connRefCon);
        else if (l.block)
            ((MIDIReceiveBlock)l.block)(given, connRefCon);
    }
    free(list);
    if (l.block)
        Block_release(l.block);

    pthread_mutex_lock(&sLock);
    sDelivering = 0;
    sDeliveringClient = 0;
    pthread_cond_broadcast(&sDelivered);
    pthread_mutex_unlock(&sLock);
}

static void notify(const int64_t a[6], const void *payload, size_t size)
{
    union {
        MIDINotification n;
        MIDIObjectAddRemoveNotification addRemove;
        MIDIObjectPropertyChangeNotification property;
        MIDIIOErrorNotification ioError;
    } n;
    CFStringRef name = NULL;

    memset(&n, 0, sizeof(n));
    n.n.messageID = (MIDINotificationMessageID)a[0];
    switch (n.n.messageID) {
    case kMIDIMsgObjectAdded:
    case kMIDIMsgObjectRemoved:
        n.addRemove = (MIDIObjectAddRemoveNotification){ n.n.messageID, sizeof(n.addRemove), (MIDIObjectRef)a[1],
                                                         (MIDIObjectType)a[2], (MIDIObjectRef)a[3], (MIDIObjectType)a[4] };
        break;
    case kMIDIMsgPropertyChanged:
        name = CFStringCreateWithBytes(NULL, payload, (CFIndex)size, kCFStringEncodingUTF8, false);
        if (name == NULL)
            return;
        n.property = (MIDIObjectPropertyChangeNotification){ n.n.messageID, sizeof(n.property), (MIDIObjectRef)a[1],
                                                             (MIDIObjectType)a[2], name };
        break;
    case kMIDIMsgIOError:
        n.ioError = (MIDIIOErrorNotification){ n.n.messageID, sizeof(n.ioError), (MIDIDeviceRef)a[1], (OSStatus)a[2] };
        break;
    default:
        n.n.messageSize = sizeof(n.n);
        break;
    }

    pthread_mutex_lock(&sLock);
    for (size_t i = 0; i < sLocalCount; i++) {
        struct local *c = &sLocals[i];
        if (c->kind != kLocalClient || (!c->notifyProc && !c->block))
            continue;
        MIDIClientRef client = c->ref;
        MIDINotifyProc proc = c->notifyProc;
        void *refCon = c->refCon;
        MIDINotifyBlock block = c->block ? Block_copy(c->block) : NULL;
        if (name)
            CFRetain(name);
        // the client may be gone by the time its run loop gets to it
        void (^call)(void) = ^{
            pthread_mutex_lock(&sLock);
            Boolean alive = findLocal(client, kLocalClient) != NULL;
            pthread_mutex_unlock(&sLock);
            if (alive && proc)
                proc(&n.n, refCon);
            else if (alive && block)
                block(&n.n);
            if (block)
                Block_release(block);
            if (name)
                CFRelease(name);
        };
        if (proc && sNotifyRunLoop) {
            CFRunLoopPerformBlock(sNotifyRunLoop, kCFRunLoopCommonModes, call);
            CFRunLoopWakeUp(sNotifyRunLoop);
        } else {
            dispatch_async(sNotifyQueue, call);
        }
    }
    pthread_mutex_unlock(&sLock);
    if (name)
        CFRelease(name);
}

static void incoming(mach_msg_id_t msgID, const int64_t a[6], const void *payload, size_t size)
{
    if (msgID == kMIDIMsgDeliver)
        deliver(a, payload, size);
    else if (msgID == kMIDIMsgNotify)
        notify(a, payload, size);
}

void _MIDIClientIncoming(mach_msg_id_t msgID, const int64_t a[6], const void *payload, size_t size)
{
    int64_t *fields = malloc(6 * sizeof(int64_t) + size);
    if (fields == NULL)
        return;
    memcpy(fields, a, 6 * sizeof(int64_t));
    memcpy(fields + 6, payload, size);
    dispatch_async(sLocalQueue, ^{
        incoming(msgID, fields, fields + 6, size);
        free(fields);
    });
}

void _MIDIServerInstall(const MIDIServerBackend *backend)
{
    sLocalQueue = dispatch_queue_create("org.puredarwin.midi.server-clients", NULL);
    dispatch_set_target_queue(sLocalQueue, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
    sBackend = backend;
}

// a port or destination made: its record, and deliveries that waited for it go on; false when the record has no memory
static Boolean createdLocal(const struct local *l)
{
    pthread_mutex_lock(&sLock);
    Boolean ok = l == NULL || addLocal(l);
    sCreating--;
    pthread_cond_broadcast(&sDelivered);
    pthread_mutex_unlock(&sLock);
    return ok;
}

// --- clients ---

static OSStatus createClient(CFStringRef name, MIDINotifyProc notifyProc, void *notifyRefCon, MIDINotifyBlock notifyBlock,
                             MIDIClientRef *outClient)
{
    if (outClient == NULL)
        return paramErr;
    *outClient = 0;
    pthread_mutex_lock(&sLock);
    if (sNotifyQueue == NULL)
        sNotifyQueue = dispatch_queue_create("org.puredarwin.midi.notifications", NULL);
    if (sNotifyRunLoop == NULL && notifyProc)
        sNotifyRunLoop = (CFRunLoopRef)CFRetain(CFRunLoopGetCurrent());
    pthread_mutex_unlock(&sLock);

    int64_t out[4];
    OSStatus err = callWith(kMIDIReqClientCreate, 0, 0, 0, 0, 0, name, NULL, NULL, out, NULL);
    if (err)
        return err;
    struct local l = { .ref = (MIDIObjectRef)out[0], .kind = kLocalClient, .notifyProc = notifyProc, .refCon = notifyRefCon,
                       .block = notifyBlock ? Block_copy(notifyBlock) : NULL };
    pthread_mutex_lock(&sLock);
    Boolean added = addLocal(&l);
    pthread_mutex_unlock(&sLock);
    if (!added) {  // no record: the client is no use, and no one else knows it
        if (l.block)
            Block_release(l.block);
        callWith(kMIDIReqClientDispose, l.ref, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
        return kMIDIUnknownError;
    }
    *outClient = l.ref;
    return noErr;
}

OSStatus MIDIClientCreate(CFStringRef name, MIDINotifyProc notifyProc, void *notifyRefCon, MIDIClientRef *outClient)
{
    return createClient(name, notifyProc, notifyRefCon, NULL, outClient);
}

OSStatus MIDIClientCreateWithBlock(CFStringRef name, MIDIClientRef *outClient, MIDINotifyBlock notifyBlock)
{
    return createClient(name, NULL, NULL, notifyBlock, outClient);
}

// a client takes its ports and virtual endpoints with it
OSStatus MIDIClientDispose(MIDIClientRef client)
{
    OSStatus err = callWith(kMIDIReqClientDispose, client, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
    pthread_mutex_lock(&sLock);
    // only a client of this process has records here; 0 stands for no client in the clients' own records
    if (findLocal(client, kLocalClient) == NULL) {
        pthread_mutex_unlock(&sLock);
        return err;
    }
    for (size_t i = 0; i < sLocalCount;) {
        if (sLocals[i].ref == client || sLocals[i].client == client)
            removeLocalLocked(&sLocals[i]);
        else
            i++;
    }
    waitForDeliveryLocked(0, client);
    pthread_mutex_unlock(&sLock);
    return err;
}

// --- ports ---

static OSStatus createPort(MIDIClientRef client, UInt32 kind, CFStringRef name, MIDIProtocolID protocol, MIDIReadProc readProc,
                           void *refCon, void *block, MIDIPortRef *outPort)
{
    if (outPort == NULL)
        return paramErr;
    *outPort = 0;
    int64_t out[4];
    pthread_mutex_lock(&sLock);
    sCreating++;
    pthread_mutex_unlock(&sLock);
    OSStatus err = callWith(kMIDIReqPortCreate, client, kind == kLocalInputPort, protocol, 0, 0, name, NULL, NULL, out, NULL);
    if (err) {
        createdLocal(NULL);
        return err;
    }
    struct local l = { .ref = (MIDIObjectRef)out[0], .kind = kind, .client = client,
                       .protocol = protocol ? protocol : kMIDIProtocol_1_0, .takesPackets = protocol == 0,
                       .readProc = readProc, .refCon = refCon, .block = block ? Block_copy(block) : NULL };
    if (!createdLocal(&l)) {
        if (l.block)
            Block_release(l.block);
        callWith(kMIDIReqPortDispose, l.ref, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
        return kMIDIUnknownError;
    }
    *outPort = l.ref;
    return noErr;
}

OSStatus MIDIInputPortCreate(MIDIClientRef client, CFStringRef portName, MIDIReadProc readProc, void *refCon, MIDIPortRef *outPort)
{
    return createPort(client, kLocalInputPort, portName, 0, readProc, refCon, NULL, outPort);
}

OSStatus MIDIInputPortCreateWithBlock(MIDIClientRef client, CFStringRef portName, MIDIPortRef *outPort, MIDIReadBlock readBlock)
{
    return createPort(client, kLocalInputPort, portName, 0, NULL, NULL, readBlock, outPort);
}

OSStatus MIDIInputPortCreateWithProtocol(MIDIClientRef client, CFStringRef portName, MIDIProtocolID protocol, MIDIPortRef *outPort,
                                         MIDIReceiveBlock receiveBlock)
{
    if (protocol != kMIDIProtocol_1_0 && protocol != kMIDIProtocol_2_0)
        return paramErr;
    return createPort(client, kLocalInputPort, portName, protocol, NULL, NULL, receiveBlock, outPort);
}

OSStatus MIDIOutputPortCreate(MIDIClientRef client, CFStringRef portName, MIDIPortRef *outPort)
{
    return createPort(client, kLocalOutputPort, portName, 0, NULL, NULL, NULL, outPort);
}

static void forgetLocal(MIDIObjectRef ref)
{
    pthread_mutex_lock(&sLock);
    struct local *l = findLocal(ref, 0);
    if (l)
        removeLocalLocked(l);
    waitForDeliveryLocked(ref, 0);
    pthread_mutex_unlock(&sLock);
}

OSStatus MIDIPortDispose(MIDIPortRef port)
{
    OSStatus err = callWith(kMIDIReqPortDispose, port, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
    if (err == noErr)
        forgetLocal(port);
    return err;
}

OSStatus MIDIPortConnectSource(MIDIPortRef port, MIDIEndpointRef source, void *connRefCon)
{
    // the refCon is in place before the first delivery from the source can come
    pthread_mutex_lock(&sLock);
    struct localConnection *same = NULL;
    for (size_t i = 0; i < sConnectionCount; i++) {
        if (sConnections[i].port == port && sConnections[i].source == source)
            same = &sConnections[i];
    }
    void *previous = same ? same->refCon : NULL;
    if (same) {
        same->refCon = connRefCon;
    } else {
        if (sConnectionCount == sConnectionCapacity) {
            size_t capacity = sConnectionCapacity ? sConnectionCapacity * 2 : 16;
            struct localConnection *more = realloc(sConnections, capacity * sizeof(*sConnections));
            if (more == NULL) {
                pthread_mutex_unlock(&sLock);
                return kMIDIUnknownError;
            }
            sConnections = more;
            sConnectionCapacity = capacity;
        }
        sConnections[sConnectionCount++] = (struct localConnection){ port, source, connRefCon, { 0 } };
    }
    pthread_mutex_unlock(&sLock);

    OSStatus err = callWith(kMIDIReqPortConnect, port, source, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
    if (err) {
        pthread_mutex_lock(&sLock);
        for (size_t i = 0; i < sConnectionCount; i++) {
            if (sConnections[i].port == port && sConnections[i].source == source) {
                if (same)
                    sConnections[i].refCon = previous;
                else
                    sConnections[i] = sConnections[--sConnectionCount];
                break;
            }
        }
        pthread_mutex_unlock(&sLock);
    }
    return err;
}

OSStatus MIDIPortDisconnectSource(MIDIPortRef port, MIDIEndpointRef source)
{
    OSStatus err = callWith(kMIDIReqPortDisconnect, port, source, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
    if (err == noErr) {
        pthread_mutex_lock(&sLock);
        for (size_t i = 0; i < sConnectionCount; i++) {
            if (sConnections[i].port == port && sConnections[i].source == source) {
                sConnections[i] = sConnections[--sConnectionCount];
                break;
            }
        }
        pthread_mutex_unlock(&sLock);
    }
    return err;
}

// --- devices, entities and endpoints ---

static ItemCount count(int64_t what, MIDIObjectRef parent)
{
    int64_t out[4] = { 0 };
    return callWith(kMIDIReqCount, what, parent, 0, 0, 0, NULL, NULL, NULL, out, NULL) == noErr ? (ItemCount)out[0] : 0;
}

static MIDIObjectRef item(int64_t what, MIDIObjectRef parent, ItemCount index)
{
    int64_t out[4] = { 0 };
    return callWith(kMIDIReqItem, what, parent, (int64_t)index, 0, 0, NULL, NULL, NULL, out, NULL) == noErr ? (MIDIObjectRef)out[0] : 0;
}

ItemCount MIDIGetNumberOfDevices(void) { return count(kMIDIWhatDevices, 0); }
MIDIDeviceRef MIDIGetDevice(ItemCount i) { return item(kMIDIWhatDevices, 0, i); }
ItemCount MIDIGetNumberOfExternalDevices(void) { return count(kMIDIWhatExternalDevices, 0); }
MIDIDeviceRef MIDIGetExternalDevice(ItemCount i) { return item(kMIDIWhatExternalDevices, 0, i); }
ItemCount MIDIDeviceGetNumberOfEntities(MIDIDeviceRef d) { return count(kMIDIWhatEntities, d); }
MIDIEntityRef MIDIDeviceGetEntity(MIDIDeviceRef d, ItemCount i) { return item(kMIDIWhatEntities, d, i); }
ItemCount MIDIEntityGetNumberOfSources(MIDIEntityRef e) { return count(kMIDIWhatEntitySources, e); }
MIDIEndpointRef MIDIEntityGetSource(MIDIEntityRef e, ItemCount i) { return item(kMIDIWhatEntitySources, e, i); }
ItemCount MIDIEntityGetNumberOfDestinations(MIDIEntityRef e) { return count(kMIDIWhatEntityDestinations, e); }
MIDIEndpointRef MIDIEntityGetDestination(MIDIEntityRef e, ItemCount i) { return item(kMIDIWhatEntityDestinations, e, i); }
ItemCount MIDIGetNumberOfSources(void) { return count(kMIDIWhatSources, 0); }
MIDIEndpointRef MIDIGetSource(ItemCount i) { return item(kMIDIWhatSources, 0, i); }
ItemCount MIDIGetNumberOfDestinations(void) { return count(kMIDIWhatDestinations, 0); }
MIDIEndpointRef MIDIGetDestination(ItemCount i) { return item(kMIDIWhatDestinations, 0, i); }

static OSStatus parentOf(MIDIObjectRef obj, MIDIObjectRef *out)
{
    int64_t o[4] = { 0 };
    OSStatus err = callWith(kMIDIReqParent, obj, 0, 0, 0, 0, NULL, NULL, NULL, o, NULL);
    if (out)
        *out = err == noErr ? (MIDIObjectRef)o[0] : 0;
    return err;
}

OSStatus MIDIEntityGetDevice(MIDIEntityRef inEntity, MIDIDeviceRef *outDevice)
{
    return parentOf(inEntity, outDevice);
}

OSStatus MIDIEndpointGetEntity(MIDIEndpointRef inEndpoint, MIDIEntityRef *outEntity)
{
    return parentOf(inEndpoint, outEntity);
}

// --- virtual endpoints ---

static OSStatus createEndpoint(MIDIClientRef client, Boolean source, CFStringRef name, MIDIProtocolID protocol, Boolean takesPackets,
                               MIDIReadProc readProc, void *refCon, void *block, MIDIEndpointRef *out)
{
    if (out == NULL || name == NULL)
        return paramErr;
    *out = 0;
    if (protocol != kMIDIProtocol_1_0 && protocol != kMIDIProtocol_2_0)
        return paramErr;
    int64_t out4[4];
    pthread_mutex_lock(&sLock);
    sCreating++;
    pthread_mutex_unlock(&sLock);
    OSStatus err = callWith(kMIDIReqEndpointCreate, client, source, protocol, 0, 0, name, NULL, NULL, out4, NULL);
    if (err || source) {
        createdLocal(NULL);
        if (err)
            return err;
    } else {
        struct local l = { .ref = (MIDIObjectRef)out4[0], .kind = kLocalDestination, .client = client, .protocol = protocol,
                           .takesPackets = takesPackets, .readProc = readProc, .refCon = refCon,
                           .block = block ? Block_copy(block) : NULL };
        if (!createdLocal(&l)) {
            if (l.block)
                Block_release(l.block);
            callWith(kMIDIReqEndpointDispose, l.ref, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
            return kMIDIUnknownError;
        }
    }
    *out = (MIDIEndpointRef)out4[0];
    return noErr;
}

OSStatus MIDISourceCreate(MIDIClientRef client, CFStringRef name, MIDIEndpointRef *outSrc)
{
    return createEndpoint(client, true, name, kMIDIProtocol_1_0, false, NULL, NULL, NULL, outSrc);
}

OSStatus MIDISourceCreateWithProtocol(MIDIClientRef client, CFStringRef name, MIDIProtocolID protocol, MIDIEndpointRef *outSrc)
{
    return createEndpoint(client, true, name, protocol, false, NULL, NULL, NULL, outSrc);
}

// destinations made with a read proc or a read block are MIDI 1.0 ones and take packet lists
OSStatus MIDIDestinationCreate(MIDIClientRef client, CFStringRef name, MIDIReadProc readProc, void *refCon, MIDIEndpointRef *outDest)
{
    return createEndpoint(client, false, name, kMIDIProtocol_1_0, true, readProc, refCon, NULL, outDest);
}

OSStatus MIDIDestinationCreateWithBlock(MIDIClientRef client, CFStringRef name, MIDIEndpointRef *outDest, MIDIReadBlock readBlock)
{
    return createEndpoint(client, false, name, kMIDIProtocol_1_0, true, NULL, NULL, readBlock, outDest);
}

OSStatus MIDIDestinationCreateWithProtocol(MIDIClientRef client, CFStringRef name, MIDIProtocolID protocol, MIDIEndpointRef *outDest,
                                           MIDIReceiveBlock readBlock)
{
    return createEndpoint(client, false, name, protocol, false, NULL, NULL, readBlock, outDest);
}

OSStatus MIDIEndpointDispose(MIDIEndpointRef endpt)
{
    OSStatus err = callWith(kMIDIReqEndpointDispose, endpt, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
    if (err == noErr)
        forgetLocal(endpt);
    return err;
}

// --- properties ---

static OSStatus getProperty(MIDIObjectRef obj, CFStringRef propertyID, CFTypeID type, CFTypeRef *out)
{
    if (out == NULL || propertyID == NULL)
        return paramErr;
    *out = NULL;
    CFTypeRef value = NULL;
    OSStatus err = callWith(kMIDIReqPropertyGet, obj, 0, 0, 0, 0, propertyID, NULL, NULL, NULL, &value);
    if (err == noErr && value == NULL)
        err = kMIDIUnknownProperty;
    if (err == noErr && CFGetTypeID(value) != type)
        err = kMIDIWrongPropertyType;
    if (err == noErr)
        *out = value;
    else if (value)
        CFRelease(value);
    return err;
}

static OSStatus setProperty(MIDIObjectRef obj, CFStringRef propertyID, CFTypeRef value)
{
    if (propertyID == NULL || value == NULL)
        return paramErr;
    return callWith(kMIDIReqPropertySet, obj, 0, 0, 0, 0, propertyID, value, NULL, NULL, NULL);
}

OSStatus MIDIObjectGetStringProperty(MIDIObjectRef obj, CFStringRef propertyID, CFStringRef *str)
{
    return getProperty(obj, propertyID, CFStringGetTypeID(), (CFTypeRef *)str);
}

OSStatus MIDIObjectSetStringProperty(MIDIObjectRef obj, CFStringRef propertyID, CFStringRef str)
{
    return setProperty(obj, propertyID, str);
}

OSStatus MIDIObjectGetIntegerProperty(MIDIObjectRef obj, CFStringRef propertyID, SInt32 *outValue)
{
    CFNumberRef n = NULL;

    if (outValue == NULL)
        return paramErr;
    OSStatus err = getProperty(obj, propertyID, CFNumberGetTypeID(), (CFTypeRef *)&n);
    if (err == noErr) {
        CFNumberGetValue(n, kCFNumberSInt32Type, outValue);
        CFRelease(n);
    }
    return err;
}

OSStatus MIDIObjectSetIntegerProperty(MIDIObjectRef obj, CFStringRef propertyID, SInt32 value)
{
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &value);
    OSStatus err = setProperty(obj, propertyID, n);
    CFRelease(n);
    return err;
}

OSStatus MIDIObjectGetDataProperty(MIDIObjectRef obj, CFStringRef propertyID, CFDataRef *outData)
{
    return getProperty(obj, propertyID, CFDataGetTypeID(), (CFTypeRef *)outData);
}

OSStatus MIDIObjectSetDataProperty(MIDIObjectRef obj, CFStringRef propertyID, CFDataRef data)
{
    return setProperty(obj, propertyID, data);
}

OSStatus MIDIObjectGetDictionaryProperty(MIDIObjectRef obj, CFStringRef propertyID, CFDictionaryRef *outDict)
{
    return getProperty(obj, propertyID, CFDictionaryGetTypeID(), (CFTypeRef *)outDict);
}

OSStatus MIDIObjectSetDictionaryProperty(MIDIObjectRef obj, CFStringRef propertyID, CFDictionaryRef dict)
{
    return setProperty(obj, propertyID, dict);
}

OSStatus MIDIObjectGetProperties(MIDIObjectRef obj, CFPropertyListRef *outProperties, Boolean deep)
{
    if (outProperties == NULL)
        return paramErr;
    *outProperties = NULL;
    CFTypeRef value = NULL;
    OSStatus err = callWith(kMIDIReqProperties, obj, deep, 0, 0, 0, NULL, NULL, NULL, NULL, &value);
    if (err == noErr)
        *outProperties = value;
    else if (value)
        CFRelease(value);
    return err;
}

OSStatus MIDIObjectRemoveProperty(MIDIObjectRef obj, CFStringRef propertyID)
{
    if (propertyID == NULL)
        return paramErr;
    return callWith(kMIDIReqPropertyRemove, obj, 0, 0, 0, 0, propertyID, NULL, NULL, NULL, NULL);
}

OSStatus MIDIObjectFindByUniqueID(MIDIUniqueID inUniqueID, MIDIObjectRef *outObject, MIDIObjectType *outObjectType)
{
    int64_t out[4] = { 0 };
    OSStatus err = callWith(kMIDIReqFindUniqueID, inUniqueID, 0, 0, 0, 0, NULL, NULL, NULL, out, NULL);
    if (outObject)
        *outObject = err == noErr ? (MIDIObjectRef)out[0] : 0;
    if (outObjectType && err == noErr)
        *outObjectType = (MIDIObjectType)out[1];
    return err;
}

// --- sending and receiving ---

static OSStatus toServer(mach_msg_id_t msgID, MIDIObjectRef a0, MIDIObjectRef a1, const MIDIPacketList *pl, const MIDIEventList *el)
{
    pthread_mutex_lock(&sLock);
    mach_port_t io = sIOPort;
    if (io)
        mach_port_mod_refs(mach_task_self(), io, MACH_PORT_RIGHT_SEND, 1);
    pthread_mutex_unlock(&sLock);
    if (io == MACH_PORT_NULL)
        return kMIDINoConnection;
    int64_t a[6] = { a0, a1, pl ? kMIDIListPackets : kMIDIListEvents };
    size_t size = pl ? _MIDIPacketListSize(pl) : _MIDIEventListSize(el);
    kern_return_t kr = _MIDIMessageSend(io, MACH_MSG_TYPE_COPY_SEND, msgID, MACH_PORT_NULL, 0, 0, 0, a, pl ? (const void *)pl : (const void *)el, size,
                                        MACH_PORT_NULL, 0, kSendTimeoutMS);
    mach_port_deallocate(mach_task_self(), io);
    return kr == MACH_MSG_SUCCESS ? noErr : kMIDIMessageSendErr;
}

static OSStatus sent(MIDIPortRef port, MIDIEndpointRef dest, const MIDIPacketList *pl, const MIDIEventList *el)
{
    if (pl == NULL && el == NULL)
        return kMIDIMessageSendErr;
    if (dest == 0)
        return kMIDIObjectNotFound;
    if (sBackend)
        return sBackend->send(port, dest, pl, el);
    pthread_mutex_lock(&sLock);
    Boolean ours = findLocal(port, kLocalOutputPort) != NULL;
    pthread_mutex_unlock(&sLock);
    if (!ours)
        return kMIDIInvalidPort;
    return toServer(kMIDIMsgSend, port, dest, pl, el);
}

OSStatus MIDISend(MIDIPortRef port, MIDIEndpointRef dest, const MIDIPacketList *pktlist)
{
    return sent(port, dest, pktlist, NULL);
}

OSStatus MIDISendEventList(MIDIPortRef port, MIDIEndpointRef dest, const MIDIEventList *evtlist)
{
    return sent(port, dest, NULL, evtlist);
}

static OSStatus received(MIDIEndpointRef src, const MIDIPacketList *pl, const MIDIEventList *el)
{
    if (pl == NULL && el == NULL)
        return kMIDIMessageSendErr;
    if (sBackend)
        return sBackend->received(src, pl, el);
    return toServer(kMIDIMsgReceived, src, 0, pl, el);
}

OSStatus MIDIReceived(MIDIEndpointRef src, const MIDIPacketList *pktlist)
{
    return received(src, pktlist, NULL);
}

OSStatus MIDIReceivedEventList(MIDIEndpointRef src, const MIDIEventList *evtlist)
{
    return received(src, NULL, evtlist);
}

// --- system exclusive messages, sent no faster than their destinations take them ---

// MIDI's own rate, for a destination that does not say
#define kDefaultSysExSpeed 3125

struct sysexSend {
    struct sysexSend *next;
    MIDISysexSendRequest *request;
    MIDIEndpointRef destination;
    UInt32 speed, part;   // bytes a second, bytes at a time
    UInt64 due;           // in nanoseconds, when the part before is through
};

static pthread_mutex_t sSysexLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sSysexAdded = PTHREAD_COND_INITIALIZER;
static struct sysexSend *sSysexSends;   // in the order they were asked for; only the thread takes any off
static Boolean sSysexThread;

static UInt64 nanosNow(void)
{
    static mach_timebase_info_data_t timebase;
    if (timebase.denom == 0)
        mach_timebase_info(&timebase);
    return mach_absolute_time() * timebase.numer / timebase.denom;
}

static OSStatus sendSysexPart(MIDIEndpointRef destination, const Byte *data, UInt32 n)
{
    ByteCount size = offsetof(MIDIPacketList, packet) + offsetof(MIDIPacket, data) + n + 4;
    MIDIPacketList *pl = malloc(size);
    if (pl == NULL)
        return kMIDIMessageSendErr;
    MIDIPacket *p = MIDIPacketListInit(pl);
    p->timeStamp = 0;
    p->length = (UInt16)n;
    memcpy(p->data, data, n);
    pl->numPackets = 1;
    OSStatus err = sBackend ? sBackend->send(0, destination, pl, NULL) : toServer(kMIDIMsgSend, 0, destination, pl, NULL);
    free(pl);
    return err;
}

// the first send of each destination goes on, one after it waits: their messages must not mix. Returns when there is
// something to do next.
static UInt64 sysexStepLocked(void)
{
    UInt64 next = UINT64_MAX;
    for (struct sysexSend **at = &sSysexSends; *at;) {
        struct sysexSend *s = *at;
        Boolean waits = false;
        for (struct sysexSend *e = sSysexSends; e != s && !waits; e = e->next)
            waits = e->destination == s->destination;
        MIDISysexSendRequest *r = s->request;
        // the program may set complete at any time, which ends it
        Boolean stopped = *(volatile Boolean *)&r->complete;
        if (!stopped && (waits || s->due > nanosNow())) {
            if (!waits && s->due < next)
                next = s->due;
            at = &s->next;
            continue;
        }
        if (!stopped && r->bytesToSend) {
            UInt32 n = r->bytesToSend < s->part ? r->bytesToSend : s->part;
            pthread_mutex_unlock(&sSysexLock);
            OSStatus err = sendSysexPart(s->destination, r->data, n);
            pthread_mutex_lock(&sSysexLock);
            if (err == noErr) {
                r->data += n;
                r->bytesToSend -= n;
                UInt64 now = nanosNow(), from = s->due && now - s->due < 100000000 ? s->due : now;
                s->due = from + (UInt64)n * 1000000000 / s->speed;
                continue;
            }
        }
        // sent, stopped, or the server is gone
        *at = s->next;
        pthread_mutex_unlock(&sSysexLock);
        free(s);
        r->complete = true;
        if (r->completionProc)
            r->completionProc(r);  // which may free the request
        pthread_mutex_lock(&sSysexLock);
        at = &sSysexSends;
    }
    return next;
}

static void *sysexThread(void *arg)
{
    (void)arg;
    pthread_setname_np("org.puredarwin.coremidi.sysex");
    pthread_mutex_lock(&sSysexLock);
    while (sSysexSends) {
        UInt64 next = sysexStepLocked(), now = nanosNow();
        if (sSysexSends == NULL || next <= now)
            continue;
        UInt64 wait = next - now;
        struct timespec ts = { (time_t)(wait / 1000000000), (long)(wait % 1000000000) };
        pthread_cond_timedwait_relative_np(&sSysexAdded, &sSysexLock, &ts);
    }
    sSysexThread = false;
    pthread_mutex_unlock(&sSysexLock);
    return NULL;
}

// the message goes in parts at the destination's maxSysExSpeed from a thread of its own, where the completion proc is
// called once its last byte is through or the program has set complete
OSStatus MIDISendSysex(MIDISysexSendRequest *request)
{
    if (request == NULL || (request->data == NULL && request->bytesToSend))
        return kMIDIMessageSendErr;
    if (sBackend == NULL) {
        pthread_mutex_lock(&sLock);
        Boolean connected = sIOPort != MACH_PORT_NULL;
        pthread_mutex_unlock(&sLock);
        if (!connected)
            return kMIDINoConnection;
    }
    SInt32 speed = 0;
    if (MIDIObjectGetIntegerProperty(request->destination, kMIDIPropertyMaxSysExSpeed, &speed) != noErr || speed <= 0)
        speed = kDefaultSysExSpeed;
    struct sysexSend *s = calloc(1, sizeof(*s));
    if (s == NULL)
        return kMIDIMessageSendErr;
    s->request = request;
    s->destination = request->destination;
    s->speed = (UInt32)speed;
    s->part = s->speed / 100 < 3 ? 3 : s->speed / 100 > 65535 ? 65535 : s->speed / 100;
    request->complete = false;

    OSStatus err = noErr;
    pthread_mutex_lock(&sSysexLock);
    struct sysexSend **tail = &sSysexSends;
    while (*tail)
        tail = &(*tail)->next;
    *tail = s;
    if (sSysexThread) {
        pthread_cond_signal(&sSysexAdded);
    } else {
        pthread_attr_t attr;
        pthread_t thread;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
        sSysexThread = pthread_create(&thread, &attr, sysexThread, NULL) == 0;
        pthread_attr_destroy(&attr);
        if (!sSysexThread) {
            *tail = NULL;
            free(s);
            err = kMIDIMessageSendErr;
        }
    }
    pthread_mutex_unlock(&sSysexLock);
    return err;
}

OSStatus MIDIFlushOutput(MIDIEndpointRef dest)
{
    return callWith(kMIDIReqFlush, dest, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
}

OSStatus MIDIRestart(void)
{
    return callWith(kMIDIReqRestart, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
}

// --- the setup ---

OSStatus MIDIDeviceNewEntity(MIDIDeviceRef device, CFStringRef name, MIDIProtocolID protocol, Boolean embedded,
                             ItemCount numSourceEndpoints, ItemCount numDestinationEndpoints, MIDIEntityRef *newEntity)
{
    if (protocol != kMIDIProtocol_1_0 && protocol != kMIDIProtocol_2_0)
        return paramErr;
    int64_t out[4] = { 0 };
    OSStatus err = callWith(kMIDIReqDeviceAddEntity, device, protocol, embedded, (int64_t)numSourceEndpoints,
                            (int64_t)numDestinationEndpoints, name, NULL, NULL, out, NULL);
    if (newEntity)
        *newEntity = err == noErr ? (MIDIEntityRef)out[0] : 0;
    return err;
}

OSStatus MIDIDeviceAddEntity(MIDIDeviceRef device, CFStringRef name, Boolean embedded, ItemCount numSourceEndpoints,
                             ItemCount numDestinationEndpoints, MIDIEntityRef *newEntity)
{
    int64_t out[4] = { 0 };
    OSStatus err = callWith(kMIDIReqDeviceAddEntity, device, 0, embedded, (int64_t)numSourceEndpoints,
                            (int64_t)numDestinationEndpoints, name, NULL, NULL, out, NULL);
    if (newEntity)
        *newEntity = err == noErr ? (MIDIEntityRef)out[0] : 0;
    return err;
}

OSStatus MIDIDeviceRemoveEntity(MIDIDeviceRef device, MIDIEntityRef entity)
{
    return callWith(kMIDIReqDeviceRemoveEntity, device, entity, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
}

OSStatus MIDIEntityAddOrRemoveEndpoints(MIDIEntityRef entity, ItemCount numSourceEndpoints, ItemCount numDestinationEndpoints)
{
    return callWith(kMIDIReqEntityEndpoints, entity, (int64_t)numSourceEndpoints, (int64_t)numDestinationEndpoints, 0, 0, NULL,
                    NULL, NULL, NULL, NULL);
}

OSStatus MIDISetupAddDevice(MIDIDeviceRef device)
{
    return callWith(kMIDIReqSetupAddDevice, device, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
}

OSStatus MIDISetupRemoveDevice(MIDIDeviceRef device)
{
    return callWith(kMIDIReqSetupRemoveDevice, device, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
}

OSStatus MIDISetupAddExternalDevice(MIDIDeviceRef device)
{
    return callWith(kMIDIReqSetupAddExternal, device, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
}

OSStatus MIDISetupRemoveExternalDevice(MIDIDeviceRef device)
{
    return callWith(kMIDIReqSetupRemoveExternal, device, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
}

// an application's device is an external one, which it adds to the setup with MIDISetupAddExternalDevice
OSStatus MIDIExternalDeviceCreate(CFStringRef name, CFStringRef manufacturer, CFStringRef model, MIDIDeviceRef *outDevice)
{
    if (outDevice == NULL || name == NULL)
        return paramErr;
    int64_t out[4] = { 0 };
    OSStatus err = callWith(kMIDIReqDeviceCreate, 0, 0, 0, 0, 0, name, manufacturer, model, out, NULL);
    *outDevice = err == noErr ? (MIDIDeviceRef)out[0] : 0;
    return err;
}

// --- the driver calls, which only code inside the server makes ---

OSStatus MIDIDeviceCreate(MIDIDriverRef owner, CFStringRef name, CFStringRef manufacturer, CFStringRef model, MIDIDeviceRef *outDevice)
{
    if (owner == NULL)
        return MIDIExternalDeviceCreate(name, manufacturer, model, outDevice);
    if (outDevice == NULL || name == NULL)
        return paramErr;
    *outDevice = 0;
    return sBackend ? sBackend->deviceCreate(owner, name, manufacturer, model, outDevice) : kMIDINotPermitted;
}

OSStatus MIDIDeviceDispose(MIDIDeviceRef device)
{
    return callWith(kMIDIReqDeviceDispose, device, 0, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
}

ItemCount MIDIDeviceListGetNumberOfDevices(MIDIDeviceListRef devList)
{
    return sBackend ? sBackend->deviceListCount(devList) : 0;
}

MIDIDeviceRef MIDIDeviceListGetDevice(MIDIDeviceListRef devList, ItemCount index0)
{
    return sBackend ? sBackend->deviceListGet(devList, index0) : 0;
}

OSStatus MIDIDeviceListAddDevice(MIDIDeviceListRef devList, MIDIDeviceRef dev)
{
    return sBackend ? sBackend->deviceListAdd(devList, dev) : kMIDINotPermitted;
}

OSStatus MIDIDeviceListDispose(MIDIDeviceListRef devList)
{
    return sBackend ? sBackend->deviceListDispose(devList) : kMIDINotPermitted;
}

OSStatus MIDIEndpointSetRefCons(MIDIEndpointRef endpt, void *ref1, void *ref2)
{
    return sBackend ? sBackend->setRefCons(endpt, ref1, ref2) : kMIDINotPermitted;
}

OSStatus MIDIEndpointGetRefCons(MIDIEndpointRef endpt, void **ref1, void **ref2)
{
    return sBackend ? sBackend->getRefCons(endpt, ref1, ref2) : kMIDINotPermitted;
}

CFRunLoopRef MIDIGetDriverIORunLoop(void)
{
    return sBackend ? sBackend->ioRunLoop() : NULL;
}

MIDIDeviceListRef MIDIGetDriverDeviceList(MIDIDriverRef driver)
{
    return sBackend ? sBackend->driverDeviceList(driver) : 0;
}

OSStatus MIDIDriverEnableMonitoring(MIDIDriverRef driver, Boolean enabled)
{
    return sBackend ? sBackend->enableMonitoring(driver, enabled) : kMIDINotPermitted;
}
