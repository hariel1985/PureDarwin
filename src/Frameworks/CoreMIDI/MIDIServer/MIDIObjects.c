// MIDIObjects.c - the MIDI server's objects (clients, ports, devices, entities, endpoints), their properties, the
// requests on them, the notifications they cause, and how MIDI goes from sources and senders to its receivers, at
// its time
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause

#include "MIDIServer.h"
#include <mach/mach_time.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#ifndef paramErr
#define paramErr (-50)
#endif

static pthread_mutex_t gLock;

static pthread_once_t sLockOnce = PTHREAD_ONCE_INIT;

static void makeLock(void)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    // drivers call back into the server from inside calls the server makes to them
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&gLock, &attr);
    pthread_mutexattr_destroy(&attr);
}

void serverLock(void)
{
    pthread_once(&sLockOnce, makeLock);
    pthread_mutex_lock(&gLock);
}

void serverUnlock(void)
{
    pthread_mutex_unlock(&gLock);
}

// --- objects ---

// in blocks that never move, so a pointer to an object stays good while the lock is held
#define kBlockSize 256
#define kMaxBlocks 255
static struct object *sBlocks[kMaxBlocks];
static UInt32 sGeneration;

MIDIObjectRef refOf(const struct object *o)
{
    for (UInt32 b = 0; b < kMaxBlocks && sBlocks[b]; b++) {
        if (o >= sBlocks[b] && o < sBlocks[b] + kBlockSize)
            return (o->generation << 16) | (b * kBlockSize + (UInt32)(o - sBlocks[b]) + 1);
    }
    return 0;
}

struct object *objectFor(MIDIObjectRef ref, UInt32 kind)
{
    UInt32 slot = (ref & 0xffff) - 1;
    if (ref == 0 || slot >= kMaxBlocks * kBlockSize || sBlocks[slot / kBlockSize] == NULL)
        return NULL;
    struct object *o = &sBlocks[slot / kBlockSize][slot % kBlockSize];
    if (!o->kind || o->generation != ref >> 16 || (kind && o->kind != kind))
        return NULL;
    return o;
}

static struct object *newObjectLocked(UInt32 kind)
{
    for (UInt32 b = 0; b < kMaxBlocks; b++) {
        if (sBlocks[b] == NULL)
            sBlocks[b] = calloc(kBlockSize, sizeof(struct object));
        if (sBlocks[b] == NULL)
            return NULL;
        for (UInt32 i = 0; i < kBlockSize; i++) {
            struct object *o = &sBlocks[b][i];
            if (o->kind)
                continue;
            UInt32 generation = ++sGeneration & 0x7fff;
            if (generation == 0)
                generation = ++sGeneration & 0x7fff;
            memset(o, 0, sizeof(*o));
            o->kind = kind;
            o->generation = generation;
            o->props = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            return o;
        }
    }
    return NULL;
}

static void freeObjectLocked(struct object *o)
{
    if (o->props)
        CFRelease(o->props);
    free(o->items);
    free(o->dests);
    UInt32 generation = o->generation;
    memset(o, 0, sizeof(*o));
    o->generation = generation;
}

static void eachObject(void (^f)(struct object *o))
{
    for (UInt32 b = 0; b < kMaxBlocks && sBlocks[b]; b++) {
        for (UInt32 i = 0; i < kBlockSize; i++) {
            if (sBlocks[b][i].kind)
                f(&sBlocks[b][i]);
        }
    }
}

static Boolean isEndpoint(const struct object *o)
{
    return o->kind == kObjSource || o->kind == kObjDestination;
}

static Boolean isSetupObject(const struct object *o)
{
    return o->kind == kObjDevice || o->kind == kObjEntity || isEndpoint(o);
}

static struct object *parentOf(const struct object *o)
{
    return o->parent ? objectFor(o->parent, 0) : NULL;
}

static struct object *deviceOf(const struct object *o)
{
    while (o && o->kind != kObjDevice)
        o = parentOf(o);
    return (struct object *)o;
}

static MIDIObjectType objectTypeOf(const struct object *o)
{
    struct object *d = deviceOf(o);
    MIDIObjectType external = d && d->external ? kMIDIObjectType_ExternalMask : 0;
    switch (o->kind) {
    case kObjDevice:
        return kMIDIObjectType_Device | external;
    case kObjEntity:
        return kMIDIObjectType_Entity | external;
    case kObjSource:
        return kMIDIObjectType_Source | external;
    case kObjDestination:
        return kMIDIObjectType_Destination | external;
    }
    return kMIDIObjectType_Other;
}

// false when there is no memory for it; the list is as it was
static Boolean addItem(MIDIObjectRef **items, UInt32 *count, MIDIObjectRef ref)
{
    MIDIObjectRef *more = realloc(*items, (*count + 1) * sizeof(MIDIObjectRef));
    if (more == NULL)
        return false;
    *items = more;
    more[(*count)++] = ref;
    return true;
}

static Boolean removeItem(MIDIObjectRef *items, UInt32 *count, MIDIObjectRef ref)
{
    for (UInt32 i = 0; i < *count; i++) {
        if (items[i] == ref) {
            memmove(&items[i], &items[i + 1], (*count - i - 1) * sizeof(MIDIObjectRef));
            (*count)--;
            return true;
        }
    }
    return false;
}

// --- properties ---

static CFTypeRef ownProperty(const struct object *o, CFStringRef key)
{
    return o->props ? CFDictionaryGetValue(o->props, key) : NULL;
}

// endpoints and entities inherit what they do not have from their entity and device
static CFTypeRef property(const struct object *o, CFStringRef key)
{
    CFTypeRef v = NULL;
    while (o && !(v = ownProperty(o, key)) && !CFEqual(key, kMIDIPropertyUniqueID))
        o = parentOf(o);
    return v;
}

static SInt32 intProperty(const struct object *o, CFStringRef key, SInt32 otherwise)
{
    CFTypeRef v = property(o, key);
    SInt32 n = otherwise;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID())
        CFNumberGetValue(v, kCFNumberSInt32Type, &n);
    return n;
}

static void setInt(struct object *o, CFStringRef key, SInt32 value)
{
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &value);
    CFDictionarySetValue(o->props, key, n);
    CFRelease(n);
}

static void setString(struct object *o, CFStringRef key, CFStringRef value)
{
    if (value)
        CFDictionarySetValue(o->props, key, value);
}

static Boolean uniqueIDTaken(MIDIUniqueID id)
{
    __block Boolean taken = false;
    eachObject(^(struct object *o) {
        if (isSetupObject(o) && intProperty(o, kMIDIPropertyUniqueID, 0) == id && ownProperty(o, kMIDIPropertyUniqueID))
            taken = true;
    });
    return taken;
}

static void giveUniqueID(struct object *o)
{
    MIDIUniqueID id;
    do
        id = (MIDIUniqueID)arc4random();
    while (id == kMIDIInvalidUniqueID || uniqueIDTaken(id));
    setInt(o, kMIDIPropertyUniqueID, id);
}

// a device in the setup whose driver is not there; it is offline whatever its own property says, which stays as the
// driver or the person left it for when the driver is back
static Boolean isOrphan(const struct object *o)
{
    struct object *d = deviceOf(o);
    return d && d->inSetup && !d->external && d->driver == NULL;
}

static Boolean isOffline(const struct object *o)
{
    struct object *d = deviceOf(o);
    if (d && !d->inSetup)
        return true;
    return isOrphan(o) || intProperty(o, kMIDIPropertyOffline, 0) != 0;
}

// the device's and the endpoint's names together, unless one already says the other; for a virtual endpoint its name
static CFStringRef copyDisplayName(const struct object *o)
{
    CFStringRef name = ownProperty(o, kMIDIPropertyName);
    struct object *entity = parentOf(o), *device = deviceOf(o);
    if (!isEndpoint(o) || entity == NULL) {
        return name ? CFRetain(name) : NULL;
    }
    if (name == NULL)
        name = ownProperty(entity, kMIDIPropertyName);
    CFStringRef deviceName = device ? ownProperty(device, kMIDIPropertyName) : NULL;
    if (name == NULL || CFStringGetLength(name) == 0)
        return deviceName ? CFRetain(deviceName) : NULL;
    if (deviceName == NULL || CFStringGetLength(deviceName) == 0 || CFStringHasPrefix(name, deviceName))
        return CFRetain(name);
    return CFStringCreateWithFormat(NULL, NULL, CFSTR("%@ %@"), deviceName, name);
}

// --- notifications ---

struct note {
    int64_t a[6];
    CFStringRef name;
};

static struct note *sNotes;
static size_t sNoteCount, sNoteCapacity;
static Boolean sSetupChanged;  // the system's setup changed: devices, entities or endpoints came or went
static Boolean sSaveNeeded;    // and so did the saved setup

static void noteLocked(int32_t id, int64_t a1, int64_t a2, int64_t a3, int64_t a4, CFStringRef name)
{
    if (sNoteCount == sNoteCapacity) {
        size_t capacity = sNoteCapacity ? sNoteCapacity * 2 : 32;
        struct note *more = realloc(sNotes, capacity * sizeof(*sNotes));
        if (more == NULL) {  // the notification is lost, the server goes on
            syslog(LOG_ERR, "no memory for a notification");
            return;
        }
        sNotes = more;
        sNoteCapacity = capacity;
    }
    sNotes[sNoteCount++] = (struct note){ { id, a1, a2, a3, a4, 0 }, name ? CFStringCreateCopy(NULL, name) : NULL };
}

static void noteAddedLocked(struct object *o, Boolean added)
{
    struct object *p = parentOf(o);
    noteLocked(added ? kMIDIMsgObjectAdded : kMIDIMsgObjectRemoved, p ? refOf(p) : 0, p ? objectTypeOf(p) : kMIDIObjectType_Other,
               refOf(o), objectTypeOf(o), NULL);
    sSetupChanged = true;
    sSaveNeeded = sSaveNeeded || deviceOf(o) != NULL;
}

// a device's objects are seen once it is in the setup; virtual endpoints always
static Boolean visible(const struct object *o)
{
    struct object *d = deviceOf(o);
    return d ? d->inSetup : isEndpoint(o);
}

struct sink {
    mach_port_t port;   // a send right of our own, or MACH_PORT_NULL for the server's own clients
};

static size_t sinksLocked(struct sink **out)
{
    size_t n = 1;
    for (struct connection *c = gConnections; c; c = c->next)
        n++;
    struct sink *s = calloc(n, sizeof(*s));
    if (s == NULL) {  // no one is told
        *out = NULL;
        return 0;
    }
    size_t i = 0;
    s[i++].port = MACH_PORT_NULL;
    for (struct connection *c = gConnections; c; c = c->next) {
        if (MACH_PORT_VALID(c->port) && mach_port_mod_refs(mach_task_self(), c->port, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS)
            s[i++].port = c->port;
    }
    *out = s;
    return i;
}

static void sendTo(mach_port_t port, mach_msg_id_t id, const int64_t a[6], const void *payload, size_t size)
{
    if (port == MACH_PORT_NULL)
        _MIDIClientIncoming(id, a, payload, size);
    else  // a process that does not take its messages loses them, not the server its time
        _MIDIMessageSend(port, MACH_MSG_TYPE_COPY_SEND, id, MACH_PORT_NULL, 0, 0, 0, a, payload, size, MACH_PORT_NULL, 0, 0);
}

void flushNotifications(void)
{
    serverLock();
    struct note *notes = sNotes;
    size_t count = sNoteCount;
    Boolean changed = sSetupChanged, save = sSaveNeeded;
    sNotes = NULL;
    sNoteCount = sNoteCapacity = 0;
    sSetupChanged = sSaveNeeded = false;
    struct sink *sinks = NULL;
    size_t sinkCount = count || changed ? sinksLocked(&sinks) : 0;
    serverUnlock();

    for (size_t i = 0; i < count; i++) {
        // the name goes whole, however long
        UInt8 *name = NULL;
        CFIndex length = 0;
        if (notes[i].name) {
            CFRange all = CFRangeMake(0, CFStringGetLength(notes[i].name));
            CFStringGetBytes(notes[i].name, all, kCFStringEncodingUTF8, 0, false, NULL, 0, &length);
            if ((name = malloc((size_t)length + 1)) == NULL)
                length = 0;
            else
                CFStringGetBytes(notes[i].name, all, kCFStringEncodingUTF8, 0, false, name, length, &length);
        }
        for (size_t s = 0; s < sinkCount; s++)
            sendTo(sinks[s].port, kMIDIMsgNotify, notes[i].a, name ? (const void *)name : "", (size_t)length);
        free(name);
        if (notes[i].name)
            CFRelease(notes[i].name);
    }
    if (changed) {
        int64_t a[6] = { kMIDIMsgSetupChanged };
        for (size_t s = 0; s < sinkCount; s++)
            sendTo(sinks[s].port, kMIDIMsgNotify, a, "", 0);
    }
    for (size_t s = 0; s < sinkCount; s++) {
        if (sinks[s].port)
            mach_port_deallocate(mach_task_self(), sinks[s].port);
    }
    free(sinks);
    free(notes);
    if (save)
        setupChanged();
}

// --- calls into drivers, made once the lock is let go ---

struct outcall {
    enum { kEnableSource, kFlush } what;
    struct driver *driver;
    MIDIObjectRef object;
    Boolean enabled;
    void *ref1, *ref2;
};

static struct outcall *sOutcalls;
static size_t sOutcallCount, sOutcallCapacity;
static Boolean sRestart;

static void outcallLocked(struct outcall c)
{
    if (sOutcallCount == sOutcallCapacity) {
        size_t capacity = sOutcallCapacity ? sOutcallCapacity * 2 : 16;
        struct outcall *more = realloc(sOutcalls, capacity * sizeof(*sOutcalls));
        if (more == NULL) {  // the call to the driver is lost, the server goes on
            syslog(LOG_ERR, "no memory for a call to a driver");
            return;
        }
        sOutcalls = more;
        sOutcallCapacity = capacity;
    }
    sOutcalls[sOutcallCount++] = c;
}

static void runOutcalls(void)
{
    serverLock();
    struct outcall *calls = sOutcalls;
    size_t count = sOutcallCount;
    Boolean restart = sRestart;
    sOutcalls = NULL;
    sOutcallCount = sOutcallCapacity = 0;
    sRestart = false;
    serverUnlock();
    for (size_t i = 0; i < count; i++) {
        MIDIDriverRef d = calls[i].driver->ref;
        if (calls[i].what == kEnableSource && (*d)->EnableSource)
            (*d)->EnableSource(d, calls[i].object, calls[i].enabled);
        else if (calls[i].what == kFlush && calls[i].driver->version >= 2 && (*d)->Flush)
            (*d)->Flush(d, calls[i].object, calls[i].ref1, calls[i].ref2);
    }
    free(calls);
    if (restart)
        restartDrivers();
}

// --- connections between input ports and sources ---

struct link {
    MIDIObjectRef port, source;
};

static struct link *sLinks;
static size_t sLinkCount, sLinkCapacity;

static void listenersChangedLocked(struct object *src, int delta)
{
    UInt32 before = src->listeners;
    src->listeners += delta;
    struct object *d = deviceOf(src);
    if (d && d->driver && (before == 0) != (src->listeners == 0))
        outcallLocked((struct outcall){ kEnableSource, d->driver, refOf(src), src->listeners != 0 });
}

static void dropLinksLocked(MIDIObjectRef ref)
{
    for (size_t i = 0; i < sLinkCount;) {
        if (sLinks[i].port == ref || sLinks[i].source == ref) {
            // a port that goes takes its listening with it; a source that goes has no one left to tell
            struct object *src = objectFor(sLinks[i].source, kObjSource);
            if (src && sLinks[i].source != ref)
                listenersChangedLocked(src, -1);
            sLinks[i] = sLinks[--sLinkCount];
        } else {
            i++;
        }
    }
}

// --- disposing ---

static void flushScheduled(MIDIObjectRef dest);

static void disposeEndpointLocked(struct object *e, Boolean notify)
{
    if (notify && visible(e))
        noteAddedLocked(e, false);
    MIDIObjectRef ref = refOf(e);
    dropLinksLocked(ref);
    freeObjectLocked(e);
}

static void disposeEntityLocked(struct object *en, Boolean notify)
{
    if (notify && visible(en))
        noteAddedLocked(en, false);
    for (UInt32 i = 0; i < en->itemCount; i++) {
        struct object *e = objectFor(en->items[i], 0);
        if (e)
            disposeEndpointLocked(e, false);
    }
    for (UInt32 i = 0; i < en->destCount; i++) {
        struct object *e = objectFor(en->dests[i], 0);
        if (e)
            disposeEndpointLocked(e, false);
    }
    freeObjectLocked(en);
}

static void disposeDeviceLocked(struct object *d, Boolean notify)
{
    if (notify && d->inSetup)
        noteAddedLocked(d, false);
    for (UInt32 i = 0; i < d->itemCount; i++) {
        struct object *en = objectFor(d->items[i], kObjEntity);
        if (en)
            disposeEntityLocked(en, false);
    }
    freeObjectLocked(d);
}

static void disposeClientLocked(struct object *c)
{
    MIDIObjectRef client = refOf(c);
    eachObject(^(struct object *o) {
        if (o->client != client)
            return;
        if (isEndpoint(o))
            disposeEndpointLocked(o, true);
        else {
            dropLinksLocked(refOf(o));
            freeObjectLocked(o);
        }
    });
    freeObjectLocked(c);
}

void connectionGone(struct connection *c)
{
    serverLock();
    eachObject(^(struct object *o) {
        if (o->kind == kObjClient && o->connection == c)
            disposeClientLocked(o);
        else if (o->kind == kObjDevice && o->connection == c && !o->inSetup)
            disposeDeviceLocked(o, false);
    });
    serverUnlock();
    flushNotifications();
    runOutcalls();
}

// --- devices, entities, endpoints ---

MIDIObjectRef newDeviceLocked(struct driver *driver, CFStringRef name, CFStringRef manufacturer, CFStringRef model)
{
    struct object *d = newObjectLocked(kObjDevice);
    if (d == NULL)
        return 0;
    d->driver = driver;
    d->external = driver == NULL;
    setString(d, kMIDIPropertyName, name);
    setString(d, kMIDIPropertyManufacturer, manufacturer);
    setString(d, kMIDIPropertyModel, model);
    if (driver)
        setString(d, kMIDIPropertyDriverOwner, driver->bundleID);
    giveUniqueID(d);
    return refOf(d);
}

static MIDIObjectRef newEndpointLocked(UInt32 kind, struct object *entity, MIDIProtocolID protocol)
{
    MIDIObjectRef parent = refOf(entity);
    struct object *e = newObjectLocked(kind);
    if (e == NULL)
        return 0;
    e->parent = parent;
    setInt(e, kMIDIPropertyProtocolID, protocol ? protocol : kMIDIProtocol_1_0);
    giveUniqueID(e);
    MIDIObjectRef ref = refOf(e);
    entity = objectFor(parent, kObjEntity);
    if (!(kind == kObjSource ? addItem(&entity->items, &entity->itemCount, ref) : addItem(&entity->dests, &entity->destCount, ref))) {
        freeObjectLocked(objectFor(ref, kind));
        return 0;
    }
    return ref;
}

// endpoints added to an entity, or the last ones taken away
static void setEndpointCountLocked(struct object *entity, UInt32 kind, UInt32 n, MIDIProtocolID protocol, Boolean notify)
{
    MIDIObjectRef ref = refOf(entity);
    for (;;) {
        entity = objectFor(ref, kObjEntity);
        UInt32 have = kind == kObjSource ? entity->itemCount : entity->destCount;
        if (have == n)
            break;
        if (have < n) {
            MIDIObjectRef e = newEndpointLocked(kind, entity, protocol);
            if (e == 0)
                break;
            if (notify && visible(objectFor(e, 0)))
                noteAddedLocked(objectFor(e, 0), true);
        } else {
            MIDIObjectRef *list = kind == kObjSource ? entity->items : entity->dests;
            UInt32 *count = kind == kObjSource ? &entity->itemCount : &entity->destCount;
            struct object *e = objectFor(list[have - 1], 0);
            (*count)--;
            if (e)
                disposeEndpointLocked(e, notify);
        }
    }
}

static MIDIObjectRef newEntityLocked(struct object *device, CFStringRef name, MIDIProtocolID protocol, Boolean embedded,
                                     UInt32 sources, UInt32 destinations)
{
    MIDIObjectRef dref = refOf(device);
    struct object *en = newObjectLocked(kObjEntity);
    if (en == NULL)
        return 0;
    en->parent = dref;
    setString(en, kMIDIPropertyName, name);
    setInt(en, kMIDIPropertyIsEmbeddedEntity, embedded);
    if (protocol)
        setInt(en, kMIDIPropertyProtocolID, protocol);
    giveUniqueID(en);
    MIDIObjectRef ref = refOf(en);
    device = objectFor(dref, kObjDevice);
    if (!addItem(&device->items, &device->itemCount, ref)) {
        freeObjectLocked(objectFor(ref, kObjEntity));
        return 0;
    }
    setEndpointCountLocked(objectFor(ref, kObjEntity), kObjSource, sources, protocol, false);
    setEndpointCountLocked(objectFor(ref, kObjEntity), kObjDestination, destinations, protocol, false);
    return ref;
}

// --- lists of devices and endpoints ---

static Boolean listed(const struct object *e)
{
    return !intProperty(e, kMIDIPropertyPrivate, 0) && !isOffline(e);
}

// the objects counted by kMIDIReqCount: devices in the setup, or the system's sources and destinations (those of the
// online devices, then the virtual ones), or an entity's or device's own
static size_t listLocked(int64_t what, MIDIObjectRef parentRef, MIDIObjectRef **out)
{
    __block MIDIObjectRef *items = NULL;
    __block UInt32 n = 0;
    struct object *parent = parentRef ? objectFor(parentRef, 0) : NULL;

    switch (what) {
    case kMIDIWhatDevices:
    case kMIDIWhatExternalDevices:
        eachObject(^(struct object *o) {
            if (o->kind == kObjDevice && o->inSetup && o->external == (what == kMIDIWhatExternalDevices))
                addItem(&items, &n, refOf(o));
        });
        break;
    case kMIDIWhatSources:
    case kMIDIWhatDestinations: {
        UInt32 kind = what == kMIDIWhatSources ? kObjSource : kObjDestination;
        eachObject(^(struct object *o) {
            if (o->kind == kind && o->parent && !deviceOf(o)->external && listed(o))
                addItem(&items, &n, refOf(o));
        });
        eachObject(^(struct object *o) {
            if (o->kind == kind && o->parent == 0 && !intProperty(o, kMIDIPropertyPrivate, 0))
                addItem(&items, &n, refOf(o));
        });
        break;
    }
    case kMIDIWhatEntities:
        if (parent && parent->kind == kObjDevice)
            for (UInt32 i = 0; i < parent->itemCount; i++)
                addItem(&items, &n, parent->items[i]);
        break;
    case kMIDIWhatEntitySources:
        if (parent && parent->kind == kObjEntity)
            for (UInt32 i = 0; i < parent->itemCount; i++)
                addItem(&items, &n, parent->items[i]);
        break;
    case kMIDIWhatEntityDestinations:
        if (parent && parent->kind == kObjEntity)
            for (UInt32 i = 0; i < parent->destCount; i++)
                addItem(&items, &n, parent->dests[i]);
        break;
    }
    *out = items;
    return n;
}

static CFMutableDictionaryRef copyPropertiesLocked(const struct object *o, Boolean deep)
{
    CFMutableDictionaryRef d = CFDictionaryCreateMutableCopy(NULL, 0, o->props);
    if (o->kind == kObjDevice && isOrphan(o)) {
        SInt32 one = 1;
        CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &one);
        CFDictionarySetValue(d, kMIDIPropertyOffline, n);
        CFRelease(n);
    }
    if (!deep)
        return d;
    struct { CFStringRef key; MIDIObjectRef *items; UInt32 count; } lists[2] = { { NULL, NULL, 0 }, { NULL, NULL, 0 } };
    if (o->kind == kObjDevice) {
        lists[0] = (typeof(lists[0])){ CFSTR("entities"), o->items, o->itemCount };
    } else if (o->kind == kObjEntity) {
        lists[0] = (typeof(lists[0])){ CFSTR("sources"), o->items, o->itemCount };
        lists[1] = (typeof(lists[1])){ CFSTR("destinations"), o->dests, o->destCount };
    }
    for (int l = 0; l < 2; l++) {
        if (lists[l].key == NULL)
            continue;
        CFMutableArrayRef a = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
        for (UInt32 i = 0; i < lists[l].count; i++) {
            struct object *c = objectFor(lists[l].items[i], 0);
            if (c) {
                CFMutableDictionaryRef cd = copyPropertiesLocked(c, true);
                CFArrayAppendValue(a, cd);
                CFRelease(cd);
            }
        }
        CFDictionarySetValue(d, lists[l].key, a);
        CFRelease(a);
    }
    return d;
}

// --- requests ---

static CFStringRef argString(CFArrayRef args, CFIndex i)
{
    if (args == NULL || CFGetTypeID(args) != CFArrayGetTypeID() || i >= CFArrayGetCount(args))
        return NULL;
    CFTypeRef v = CFArrayGetValueAtIndex(args, i);
    return CFGetTypeID(v) == CFStringGetTypeID() ? v : NULL;
}

static CFTypeRef argValue(CFArrayRef args, CFIndex i)
{
    if (args == NULL || CFGetTypeID(args) != CFArrayGetTypeID() || i >= CFArrayGetCount(args))
        return NULL;
    return CFArrayGetValueAtIndex(args, i);
}

static struct object *ownedBy(struct connection *c, MIDIObjectRef ref, UInt32 kind)
{
    struct object *o = objectFor(ref, kind);
    return o && (o->connection == c || c == &gServerConnection) ? o : NULL;
}

// a driver's devices are changed by the driver (code in the server); external ones by anyone
static Boolean mayChange(struct connection *c, const struct object *device)
{
    return device && (device->external || c == &gServerConnection);
}

static OSStatus propertySetLocked(struct connection *c, struct object *o, CFStringRef key, CFTypeRef value)
{
    if (key == NULL || value == NULL)
        return paramErr;
    if (CFEqual(key, kMIDIPropertyName) && CFGetTypeID(value) != CFStringGetTypeID())
        return kMIDIWrongPropertyType;
    if (!isSetupObject(o) && !CFEqual(key, kMIDIPropertyName))
        return kMIDIUnknownProperty;
    if (CFEqual(key, kMIDIPropertyUniqueID)) {
        MIDIUniqueID id = 0;
        if (CFGetTypeID(value) != CFNumberGetTypeID())
            return kMIDIWrongPropertyType;
        CFNumberGetValue(value, kCFNumberSInt32Type, &id);
        if (id != intProperty(o, kMIDIPropertyUniqueID, 0) && (id == kMIDIInvalidUniqueID || uniqueIDTaken(id)))
            return kMIDIIDNotUnique;
    }
    if (CFEqual(key, kMIDIPropertyProtocolID) && c != &gServerConnection)
        return kMIDINotPermitted;
    CFDictionarySetValue(o->props, key, value);
    if (isSetupObject(o) && visible(o)) {
        noteLocked(kMIDIMsgPropertyChanged, refOf(o), objectTypeOf(o), 0, 0, key);
        // an offline device's endpoints leave the system's lists, an online one's come back
        sSetupChanged = sSetupChanged || CFEqual(key, kMIDIPropertyOffline);
    }
    sSaveNeeded = sSaveNeeded || deviceOf(o) != NULL;
    return noErr;
}

static OSStatus requestLocked(struct connection *c, int32_t op, const int64_t a[6], CFArrayRef args, int64_t out[4],
                              CFTypeRef *outValue)
{
    struct object *o = NULL;

    switch (op) {
    case kMIDIReqClientCreate:
        if ((o = newObjectLocked(kObjClient)) == NULL)
            return kMIDIServerStartErr;
        o->connection = c;
        setString(o, kMIDIPropertyName, argString(args, 0));
        out[0] = refOf(o);
        return noErr;

    case kMIDIReqClientDispose:
        if ((o = ownedBy(c, (MIDIObjectRef)a[0], kObjClient)) == NULL)
            return kMIDIInvalidClient;
        disposeClientLocked(o);
        return noErr;

    case kMIDIReqPortCreate: {
        MIDIObjectRef client = (MIDIObjectRef)a[0];
        if (ownedBy(c, client, kObjClient) == NULL)
            return kMIDIInvalidClient;
        if ((o = newObjectLocked(a[1] ? kObjInputPort : kObjOutputPort)) == NULL)
            return kMIDIInvalidPort;
        o->connection = c;
        o->client = client;
        setString(o, kMIDIPropertyName, argString(args, 0));
        out[0] = refOf(o);
        return noErr;
    }

    case kMIDIReqPortDispose:
        o = ownedBy(c, (MIDIObjectRef)a[0], 0);
        if (o == NULL || (o->kind != kObjInputPort && o->kind != kObjOutputPort))
            return kMIDIInvalidPort;
        dropLinksLocked(refOf(o));
        freeObjectLocked(o);
        return noErr;

    case kMIDIReqPortConnect: {
        MIDIObjectRef port = (MIDIObjectRef)a[0], source = (MIDIObjectRef)a[1];
        if (ownedBy(c, port, kObjInputPort) == NULL)
            return kMIDIInvalidPort;
        struct object *src = objectFor(source, 0);
        if (src == NULL)
            return source ? kMIDIUnknownEndpoint : kMIDIObjectNotFound;
        if (src->kind != kObjSource)
            return kMIDIWrongEndpointType;
        for (size_t i = 0; i < sLinkCount; i++) {
            if (sLinks[i].port == port && sLinks[i].source == source)
                return noErr;
        }
        if (sLinkCount == sLinkCapacity) {
            size_t capacity = sLinkCapacity ? sLinkCapacity * 2 : 32;
            struct link *more = realloc(sLinks, capacity * sizeof(*sLinks));
            if (more == NULL)
                return kMIDIUnknownError;
            sLinks = more;
            sLinkCapacity = capacity;
        }
        sLinks[sLinkCount++] = (struct link){ port, source };
        listenersChangedLocked(src, +1);
        return noErr;
    }

    case kMIDIReqPortDisconnect: {
        MIDIObjectRef port = (MIDIObjectRef)a[0], source = (MIDIObjectRef)a[1];
        if (ownedBy(c, port, kObjInputPort) == NULL)
            return kMIDIInvalidPort;
        for (size_t i = 0; i < sLinkCount; i++) {
            if (sLinks[i].port == port && sLinks[i].source == source) {
                sLinks[i] = sLinks[--sLinkCount];
                struct object *src = objectFor(source, kObjSource);
                if (src)
                    listenersChangedLocked(src, -1);
                return noErr;
            }
        }
        return kMIDINoConnection;
    }

    case kMIDIReqEndpointCreate: {
        MIDIObjectRef client = (MIDIObjectRef)a[0];
        if (ownedBy(c, client, kObjClient) == NULL)
            return kMIDIInvalidClient;
        if ((o = newObjectLocked(a[1] ? kObjSource : kObjDestination)) == NULL)
            return kMIDIUnknownError;
        o->connection = c;
        o->client = client;
        setString(o, kMIDIPropertyName, argString(args, 0));
        setInt(o, kMIDIPropertyProtocolID, a[2] == kMIDIProtocol_2_0 ? kMIDIProtocol_2_0 : kMIDIProtocol_1_0);
        giveUniqueID(o);
        noteAddedLocked(o, true);
        out[0] = refOf(o);
        return noErr;
    }

    case kMIDIReqEndpointDispose:
        o = objectFor((MIDIObjectRef)a[0], 0);
        if (o == NULL || !isEndpoint(o))
            return kMIDIObjectNotFound;
        if (o->parent || (o->connection != c && c != &gServerConnection))
            return kMIDINotPermitted;
        disposeEndpointLocked(o, true);
        return noErr;

    case kMIDIReqCount:
    case kMIDIReqItem: {
        MIDIObjectRef *items;
        size_t n = listLocked(a[0], (MIDIObjectRef)a[1], &items);
        OSStatus err = noErr;
        if (op == kMIDIReqCount)
            out[0] = (int64_t)n;
        else if (a[2] >= 0 && (size_t)a[2] < n)
            out[0] = items[a[2]];
        else
            err = kMIDIObjectNotFound;
        free(items);
        return err;
    }

    case kMIDIReqParent:
        o = objectFor((MIDIObjectRef)a[0], 0);
        if (o == NULL || (o->kind != kObjEntity && !isEndpoint(o)))
            return kMIDIObjectNotFound;
        out[0] = o->parent;
        return o->parent ? noErr : kMIDIObjectNotFound;

    case kMIDIReqPropertyGet: {
        CFStringRef key = argString(args, 0);
        if (key == NULL)
            return paramErr;
        if ((o = objectFor((MIDIObjectRef)a[0], 0)) == NULL || o->kind == kObjDeviceList)
            return kMIDIObjectNotFound;
        CFTypeRef v;
        SInt32 one = 1;
        if (CFEqual(key, kMIDIPropertyDisplayName))
            v = copyDisplayName(o);
        else if (CFEqual(key, kMIDIPropertyOffline) && isOrphan(o))
            v = CFNumberCreate(NULL, kCFNumberSInt32Type, &one);
        else if ((v = isSetupObject(o) ? property(o, key) : ownProperty(o, key)))
            CFRetain(v);
        if (v == NULL)
            return kMIDIUnknownProperty;
        *outValue = v;
        return noErr;
    }

    case kMIDIReqPropertySet:
        if ((o = objectFor((MIDIObjectRef)a[0], 0)) == NULL || o->kind == kObjDeviceList)
            return kMIDIObjectNotFound;
        return propertySetLocked(c, o, argString(args, 0), argValue(args, 1));

    case kMIDIReqPropertyRemove: {
        CFStringRef key = argString(args, 0);
        if ((o = objectFor((MIDIObjectRef)a[0], 0)) == NULL || o->kind == kObjDeviceList)
            return kMIDIObjectNotFound;
        if (key == NULL || !CFDictionaryContainsKey(o->props, key) || CFEqual(key, kMIDIPropertyUniqueID))
            return kMIDIUnknownProperty;
        CFDictionaryRemoveValue(o->props, key);
        if (isSetupObject(o) && visible(o))
            noteLocked(kMIDIMsgPropertyChanged, refOf(o), objectTypeOf(o), 0, 0, key);
        sSaveNeeded = sSaveNeeded || deviceOf(o) != NULL;
        return noErr;
    }

    case kMIDIReqProperties:
        if ((o = objectFor((MIDIObjectRef)a[0], 0)) == NULL || o->kind == kObjDeviceList)
            return kMIDIObjectNotFound;
        *outValue = copyPropertiesLocked(o, a[1] != 0);
        return noErr;

    case kMIDIReqFindUniqueID: {
        __block struct object *found = NULL;
        MIDIUniqueID id = (MIDIUniqueID)a[0];
        if (id != kMIDIInvalidUniqueID) {
            eachObject(^(struct object *x) {
                if (!found && isSetupObject(x) && ownProperty(x, kMIDIPropertyUniqueID) && intProperty(x, kMIDIPropertyUniqueID, 0) == id &&
                    visible(x))
                    found = x;
            });
        }
        if (found == NULL)
            return kMIDIObjectNotFound;
        out[0] = refOf(found);
        out[1] = objectTypeOf(found);
        return noErr;
    }

    case kMIDIReqFlush: {
        MIDIObjectRef dest = (MIDIObjectRef)a[0];
        if (dest && (o = objectFor(dest, kObjDestination)) == NULL)
            return kMIDIObjectNotFound;
        flushScheduled(dest);
        for (struct driver *d = gDrivers; d; d = d->next) {
            struct object *dev = dest ? deviceOf(o) : NULL;
            if (dest == 0 || (dev && dev->driver == d))
                outcallLocked((struct outcall){ kFlush, d, dest, false, dest ? o->refCon1 : NULL, dest ? o->refCon2 : NULL });
        }
        return noErr;
    }

    case kMIDIReqRestart:
        sRestart = true;
        return noErr;

    case kMIDIReqDeviceCreate:
        if ((out[0] = newDeviceLocked(NULL, argString(args, 0), argString(args, 1), argString(args, 2))) == 0)
            return kMIDIUnknownError;
        objectFor((MIDIObjectRef)out[0], kObjDevice)->connection = c;  // until it is in the setup, it goes with the process
        return noErr;

    case kMIDIReqDeviceDispose:
        if ((o = objectFor((MIDIObjectRef)a[0], kObjDevice)) == NULL)
            return kMIDIObjectNotFound;
        if (!mayChange(c, o) || o->inSetup)
            return kMIDINotPermitted;
        disposeDeviceLocked(o, false);
        return noErr;

    case kMIDIReqDeviceAddEntity:
        if ((o = objectFor((MIDIObjectRef)a[0], kObjDevice)) == NULL)
            return kMIDIObjectNotFound;
        if (!mayChange(c, o))
            return kMIDINotPermitted;
        // 0 is MIDIDeviceAddEntity's, with no protocol of its own
        if (a[3] < 0 || a[4] < 0 || a[3] > 256 || a[4] > 256 ||
            (a[1] != 0 && a[1] != kMIDIProtocol_1_0 && a[1] != kMIDIProtocol_2_0))
            return paramErr;
        if ((out[0] = newEntityLocked(o, argString(args, 0), (MIDIProtocolID)a[1], a[2] != 0, (UInt32)a[3], (UInt32)a[4])) == 0)
            return kMIDIUnknownError;
        if (visible(objectFor((MIDIObjectRef)out[0], 0)))
            noteAddedLocked(objectFor((MIDIObjectRef)out[0], 0), true);
        return noErr;

    case kMIDIReqDeviceRemoveEntity: {
        struct object *en = objectFor((MIDIObjectRef)a[1], kObjEntity);
        if ((o = objectFor((MIDIObjectRef)a[0], kObjDevice)) == NULL || en == NULL || en->parent != (MIDIObjectRef)a[0])
            return kMIDIObjectNotFound;
        if (!mayChange(c, o))
            return kMIDINotPermitted;
        disposeEntityLocked(en, o->inSetup);
        removeItem(o->items, &o->itemCount, (MIDIObjectRef)a[1]);
        return noErr;
    }

    case kMIDIReqEntityEndpoints: {
        struct object *en = objectFor((MIDIObjectRef)a[0], kObjEntity);
        if (en == NULL)
            return kMIDIObjectNotFound;
        if (!mayChange(c, deviceOf(en)))
            return kMIDINotPermitted;
        if (a[1] < 0 || a[2] < 0 || a[1] > 256 || a[2] > 256)
            return paramErr;
        MIDIProtocolID protocol = intProperty(en, kMIDIPropertyProtocolID, 0);
        setEndpointCountLocked(en, kObjSource, (UInt32)a[1], protocol, true);
        setEndpointCountLocked(objectFor((MIDIObjectRef)a[0], kObjEntity), kObjDestination, (UInt32)a[2], protocol, true);
        sSaveNeeded = true;
        return noErr;
    }

    case kMIDIReqSetupAddDevice:
    case kMIDIReqSetupAddExternal:
        if ((o = objectFor((MIDIObjectRef)a[0], kObjDevice)) == NULL)
            return kMIDIObjectNotFound;
        if (!mayChange(c, o) || o->external != (op == kMIDIReqSetupAddExternal))
            return kMIDINotPermitted;
        if (!o->inSetup) {
            o->inSetup = true;
            o->connection = NULL;  // the setup's now, not the process's
            noteAddedLocked(o, true);
        }
        return noErr;

    case kMIDIReqSetupRemoveDevice:
    case kMIDIReqSetupRemoveExternal:
        if ((o = objectFor((MIDIObjectRef)a[0], kObjDevice)) == NULL)
            return kMIDIObjectNotFound;
        if (!mayChange(c, o) || o->external != (op == kMIDIReqSetupRemoveExternal))
            return kMIDINotPermitted;
        disposeDeviceLocked(o, true);
        sSetupChanged = true;
        return noErr;
    }
    return kMIDIUnknownError;
}

OSStatus handleRequest(struct connection *c, int32_t op, const int64_t a[6], CFArrayRef args, int64_t out[4], CFTypeRef *outValue)
{
    serverLock();
    OSStatus err = requestLocked(c, op, a, args, out, outValue);
    serverUnlock();
    flushNotifications();
    runOutcalls();
    return err;
}

// --- device lists ---

MIDIObjectRef newDeviceListLocked(void)
{
    struct object *l = newObjectLocked(kObjDeviceList);
    return l ? refOf(l) : 0;
}

void deviceListAddLocked(MIDIObjectRef list, MIDIObjectRef device)
{
    struct object *l = objectFor(list, kObjDeviceList);
    if (l && objectFor(device, kObjDevice))
        addItem(&l->items, &l->itemCount, device);
}

void disposeDeviceListLocked(MIDIObjectRef list)
{
    struct object *l = objectFor(list, kObjDeviceList);
    if (l)
        freeObjectLocked(l);
}

// --- the saved setup ---

static CFMutableArrayRef propsOfAll(const MIDIObjectRef *items, UInt32 n)
{
    CFMutableArrayRef a = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    for (UInt32 i = 0; i < n; i++) {
        struct object *o = objectFor(items[i], 0);
        if (o)
            CFArrayAppendValue(a, o->props);
    }
    return a;
}

// the devices in the setup, with their entities and endpoints, every property of each
CFPropertyListRef setupPlistLocked(void)
{
    CFMutableArrayRef devices = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    eachObject(^(struct object *d) {
        if (d->kind != kObjDevice || !d->inSetup)
            return;
        CFMutableDictionaryRef dd = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(dd, CFSTR("properties"), d->props);
        CFDictionarySetValue(dd, CFSTR("external"), d->external ? kCFBooleanTrue : kCFBooleanFalse);
        CFMutableArrayRef entities = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
        for (UInt32 i = 0; i < d->itemCount; i++) {
            struct object *en = objectFor(d->items[i], kObjEntity);
            if (en == NULL)
                continue;
            CFMutableDictionaryRef ed = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFDictionarySetValue(ed, CFSTR("properties"), en->props);
            CFMutableArrayRef s = propsOfAll(en->items, en->itemCount), t = propsOfAll(en->dests, en->destCount);
            CFDictionarySetValue(ed, CFSTR("sources"), s);
            CFDictionarySetValue(ed, CFSTR("destinations"), t);
            CFRelease(s);
            CFRelease(t);
            CFArrayAppendValue(entities, ed);
            CFRelease(ed);
        }
        CFDictionarySetValue(dd, CFSTR("entities"), entities);
        CFRelease(entities);
        CFArrayAppendValue(devices, dd);
        CFRelease(dd);
    });
    CFMutableDictionaryRef setup = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    SInt32 version = 1;
    CFNumberRef v = CFNumberCreate(NULL, kCFNumberSInt32Type, &version);
    CFDictionarySetValue(setup, CFSTR("version"), v);
    CFRelease(v);
    CFDictionarySetValue(setup, CFSTR("devices"), devices);
    CFRelease(devices);
    return setup;
}

static CFTypeRef dictValue(CFTypeRef d, CFStringRef key, CFTypeID type)
{
    if (d == NULL || CFGetTypeID(d) != CFDictionaryGetTypeID())
        return NULL;
    CFTypeRef v = CFDictionaryGetValue(d, key);
    return v && CFGetTypeID(v) == type ? v : NULL;
}

static void takeProps(struct object *o, CFDictionaryRef props)
{
    if (props) {
        CFRelease(o->props);
        o->props = CFDictionaryCreateMutableCopy(NULL, 0, props);
    }
    MIDIUniqueID id = 0;
    CFTypeRef v = ownProperty(o, kMIDIPropertyUniqueID);
    if (v && CFGetTypeID(v) == CFNumberGetTypeID())
        CFNumberGetValue(v, kCFNumberSInt32Type, &id);
    CFDictionaryRemoveValue(o->props, kMIDIPropertyUniqueID);
    if (id == kMIDIInvalidUniqueID || uniqueIDTaken(id))
        giveUniqueID(o);
    else
        setInt(o, kMIDIPropertyUniqueID, id);
}

static void loadEndpoints(MIDIObjectRef entityRef, UInt32 kind, CFArrayRef list)
{
    for (CFIndex i = 0; list && i < CFArrayGetCount(list); i++) {
        CFTypeRef props = CFArrayGetValueAtIndex(list, i);
        MIDIObjectRef e = newEndpointLocked(kind, objectFor(entityRef, kObjEntity), kMIDIProtocol_1_0);
        if (e)
            takeProps(objectFor(e, 0), CFGetTypeID(props) == CFDictionaryGetTypeID() ? props : NULL);
    }
}

// the devices saved before, back in the setup; a driver takes its own when it starts
void loadSetupLocked(CFPropertyListRef plist)
{
    CFArrayRef devices = dictValue(plist, CFSTR("devices"), CFArrayGetTypeID());
    for (CFIndex i = 0; devices && i < CFArrayGetCount(devices); i++) {
        CFTypeRef dd = CFArrayGetValueAtIndex(devices, i);
        CFDictionaryRef props = dictValue(dd, CFSTR("properties"), CFDictionaryGetTypeID());
        struct object *d = newObjectLocked(kObjDevice);
        if (d == NULL || props == NULL) {
            if (d)
                freeObjectLocked(d);
            continue;
        }
        d->external = dictValue(dd, CFSTR("external"), CFBooleanGetTypeID()) == kCFBooleanTrue;
        d->inSetup = true;
        takeProps(d, props);
        MIDIObjectRef dref = refOf(d);
        CFArrayRef entities = dictValue(dd, CFSTR("entities"), CFArrayGetTypeID());
        for (CFIndex j = 0; entities && j < CFArrayGetCount(entities); j++) {
            CFTypeRef ed = CFArrayGetValueAtIndex(entities, j);
            struct object *en = newObjectLocked(kObjEntity);
            if (en == NULL)
                break;
            en->parent = dref;
            takeProps(en, dictValue(ed, CFSTR("properties"), CFDictionaryGetTypeID()));
            MIDIObjectRef eref = refOf(en);
            d = objectFor(dref, kObjDevice);
            if (!addItem(&d->items, &d->itemCount, eref)) {
                freeObjectLocked(objectFor(eref, kObjEntity));
                break;
            }
            loadEndpoints(eref, kObjSource, dictValue(ed, CFSTR("sources"), CFArrayGetTypeID()));
            loadEndpoints(eref, kObjDestination, dictValue(ed, CFSTR("destinations"), CFArrayGetTypeID()));
        }
    }
}

// a driver's saved devices: in the list Start gets; devices whose driver is gone stay in the setup, offline
MIDIObjectRef driverDevicesLocked(struct driver *driver, Boolean claim)
{
    MIDIObjectRef list = newDeviceListLocked();
    eachObject(^(struct object *o) {
        if (o->kind != kObjDevice || o->external || !o->inSetup)
            return;
        CFTypeRef owner = ownProperty(o, kMIDIPropertyDriverOwner);
        if (claim && o->driver == NULL && owner && CFEqual(owner, driver->bundleID))
            o->driver = driver;
        if (o->driver == driver)
            deviceListAddLocked(list, refOf(o));
    });
    return list;
}

// after a restart: the devices their drivers did not find again have gone offline
void noteOrphansLocked(void)
{
    eachObject(^(struct object *o) {
        if (o->kind == kObjDevice && isOrphan(o) && intProperty(o, kMIDIPropertyOffline, 0) == 0) {
            noteLocked(kMIDIMsgPropertyChanged, refOf(o), objectTypeOf(o), 0, 0, kMIDIPropertyOffline);
            sSetupChanged = true;
        }
    });
}

// a version 1 driver finds its devices anew each time; until it has, the ones it had in the setup are only saved
// ones, and the ones it never added to the setup go
void releaseDriverDevicesLocked(struct driver *driver)
{
    eachObject(^(struct object *o) {
        if (o->kind != kObjDevice || o->driver != driver)
            return;
        if (o->inSetup)
            o->driver = NULL;
        else
            disposeDeviceLocked(o, false);
    });
}

// a version 1 driver's device found again takes the unique IDs it had when it was saved, and the saved one goes
void adoptSavedLocked(struct driver *driver, MIDIObjectRef found)
{
    struct object *f = objectFor(found, kObjDevice);
    if (f == NULL)
        return;
    __block struct object *saved = NULL;
    eachObject(^(struct object *o) {
        if (saved || o == f || o->kind != kObjDevice || o->external || !o->inSetup || o->driver != NULL)
            return;
        CFTypeRef owner = ownProperty(o, kMIDIPropertyDriverOwner);
        if (owner == NULL || !CFEqual(owner, driver->bundleID))
            return;
        CFStringRef keys[3] = { kMIDIPropertyName, kMIDIPropertyManufacturer, kMIDIPropertyModel };
        for (int k = 0; k < 3; k++) {
            CFTypeRef x = ownProperty(o, keys[k]), y = ownProperty(f, keys[k]);
            if ((x == NULL) != (y == NULL) || (x && !CFEqual(x, y)))
                return;
        }
        saved = o;
    });
    if (saved == NULL)
        return;
    MIDIObjectRef savedRef = refOf(saved);
    // the IDs move: first off the saved objects, then onto the found ones
    enum { kPairs = 1 + 64 * 33 };
    struct { MIDIObjectRef from, to; } pairs[kPairs];
    UInt32 n = 0;
    pairs[n++] = (typeof(pairs[0])){ savedRef, found };
    for (UInt32 i = 0; i < f->itemCount && i < saved->itemCount && n + 33 <= kPairs; i++) {
        struct object *se = objectFor(saved->items[i], kObjEntity), *fe = objectFor(f->items[i], kObjEntity);
        if (se == NULL || fe == NULL)
            continue;
        pairs[n++] = (typeof(pairs[0])){ saved->items[i], f->items[i] };
        for (UInt32 j = 0; j < se->itemCount && j < fe->itemCount && j < 16; j++)
            pairs[n++] = (typeof(pairs[0])){ se->items[j], fe->items[j] };
        for (UInt32 j = 0; j < se->destCount && j < fe->destCount && j < 16; j++)
            pairs[n++] = (typeof(pairs[0])){ se->dests[j], fe->dests[j] };
    }
    CFTypeRef ids[kPairs];
    for (UInt32 i = 0; i < n; i++) {
        struct object *from = objectFor(pairs[i].from, 0);
        ids[i] = from ? ownProperty(from, kMIDIPropertyUniqueID) : NULL;
        if (ids[i])
            CFRetain(ids[i]);
    }
    disposeDeviceLocked(objectFor(savedRef, kObjDevice), true);
    for (UInt32 i = 0; i < n; i++) {
        struct object *to = objectFor(pairs[i].to, 0);
        if (to && ids[i])
            CFDictionarySetValue(to->props, kMIDIPropertyUniqueID, ids[i]);
        if (ids[i])
            CFRelease(ids[i]);
    }
}

// --- moving MIDI ---

static mach_timebase_info_data_t sTimebase;

static UInt64 nanosFrom(UInt64 ticks)
{
    if (sTimebase.denom == 0)
        mach_timebase_info(&sTimebase);
    return ticks * sTimebase.numer / sTimebase.denom;
}

// one copy of the list for a process: its port, or MACH_PORT_NULL for the server's own clients
static void deliverTo(mach_port_t port, MIDIObjectRef receiver, MIDIObjectRef source, const MIDIPacketList *pl, const MIDIEventList *el)
{
    int64_t a[6] = { receiver, source, pl ? kMIDIListPackets : kMIDIListEvents };
    size_t size = pl ? _MIDIPacketListSize(pl) : _MIDIEventListSize(el);
    sendTo(port, kMIDIMsgDeliver, a, pl ? (const void *)pl : (const void *)el, size);
}

// what a source received goes to every input port connected to it, at once
OSStatus routeReceived(MIDIEndpointRef src, const MIDIPacketList *pl, const MIDIEventList *el)
{
    struct target {
        mach_port_t port;
        MIDIObjectRef receiver;
    } *targets = NULL;
    size_t n = 0;

    serverLock();
    struct object *s = objectFor(src, 0);
    OSStatus err = s == NULL ? kMIDIObjectNotFound : s->kind != kObjSource ? kMIDIWrongEndpointType : noErr;
    for (size_t i = 0; err == noErr && i < sLinkCount; i++) {
        struct object *p;
        if (sLinks[i].source != src || (p = objectFor(sLinks[i].port, kObjInputPort)) == NULL)
            continue;
        mach_port_t port = p->connection == &gServerConnection ? MACH_PORT_NULL : p->connection->port;
        if (port && mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1) != KERN_SUCCESS)
            continue;
        struct target *more = realloc(targets, (n + 1) * sizeof(*targets));
        if (more == NULL) {
            if (port)
                mach_port_deallocate(mach_task_self(), port);
            continue;
        }
        targets = more;
        targets[n++] = (struct target){ port, sLinks[i].port };
    }
    serverUnlock();
    for (size_t i = 0; i < n; i++) {
        deliverTo(targets[i].port, targets[i].receiver, src, pl, el);
        if (targets[i].port)
            mach_port_deallocate(mach_task_self(), targets[i].port);
    }
    free(targets);
    return err;
}

// a destination gets its list now: a virtual one in its process, a driver's through the driver; drivers that monitor
// see it too
static void deliverToDestination(MIDIObjectRef dest, const MIDIPacketList *pl, const MIDIEventList *el)
{
    struct driver *monitors[16];
    int monitorCount = 0;

    serverLock();
    struct object *d = objectFor(dest, kObjDestination);
    if (d == NULL) {
        serverUnlock();
        return;
    }
    mach_port_t port = MACH_PORT_NULL;
    Boolean virtual = d->parent == 0, toServer = false;
    struct driver *driver = NULL;
    void *r1 = d->refCon1, *r2 = d->refCon2;
    MIDIProtocolID protocol = intProperty(d, kMIDIPropertyProtocolID, kMIDIProtocol_1_0);
    if (virtual) {
        toServer = d->connection == &gServerConnection;
        port = toServer ? MACH_PORT_NULL : d->connection->port;
        if (port && mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1) != KERN_SUCCESS)
            port = MACH_PORT_NULL, toServer = false, virtual = false;
    } else if (!isOffline(d)) {
        driver = deviceOf(d)->driver;
    }
    for (struct driver *m = gDrivers; m && monitorCount < 16; m = m->next) {
        if (m->monitoring)
            monitors[monitorCount++] = m;
    }
    // what the driver and the monitors take, made while the destination's byte streams are safe to read on
    void *forDriver = NULL, *forMonitors[2] = { NULL, NULL };
    const void *driverList = NULL;
    MIDIDriverRef driverRef = driver ? driver->ref : NULL;
    Boolean driverEvents = driver && driver->version >= 3 && (*driverRef)->SendPackets;
    if (driverEvents) {
        driverList = el;
        if (pl)
            driverList = forDriver = _MIDIEventsFromPackets(pl, protocol, &d->toDriver);
        else if (el->protocol != protocol)
            driverList = forDriver = _MIDIEventsInProtocol(el, protocol);
    } else if (driver && (*driverRef)->Send) {
        driverList = pl ? (const void *)pl : (forDriver = _MIDIPacketsFromEvents(el));
    }
    const MIDIEventList *monitorEvents = el;
    const MIDIPacketList *monitorPackets = pl;
    if (monitorCount && pl)
        monitorEvents = forMonitors[0] = _MIDIEventsFromPackets(pl, kMIDIProtocol_1_0, &d->toMonitors);
    if (monitorCount && el)
        monitorPackets = forMonitors[1] = _MIDIPacketsFromEvents(el);
    serverUnlock();

    if (virtual && (port || toServer)) {
        deliverTo(port, dest, 0, pl, el);
        if (port)
            mach_port_deallocate(mach_task_self(), port);
    }
    // a list that could not be converted (no memory) is not sent
    if (driverEvents && driverList)
        (*driverRef)->SendPackets(driverRef, driverList, r1, r2);
    else if (!driverEvents && driverList)
        (*driverRef)->Send(driverRef, driverList, r1, r2);
    free(forDriver);
    for (int i = 0; i < monitorCount; i++) {
        MIDIDriverRef ref = monitors[i]->ref;
        if (monitors[i]->version >= 3 && (*ref)->MonitorEvents) {
            if (monitorEvents)
                (*ref)->MonitorEvents(ref, dest, monitorEvents);
        } else if (monitors[i]->version >= 2 && (*ref)->Monitor && monitorPackets) {
            (*ref)->Monitor(ref, dest, monitorPackets);
        }
    }
    free(forMonitors[0]);
    free(forMonitors[1]);
}

// --- the schedule: what was sent ahead of its time waits on the I/O thread ---

struct scheduled {
    UInt64 when;
    UInt64 order;
    MIDIObjectRef dest;
    Boolean packets;
    void *list;
};

static pthread_mutex_t sScheduleLock = PTHREAD_MUTEX_INITIALIZER;
static struct scheduled *sHeap;
static size_t sHeapCount, sHeapCapacity;
static UInt64 sOrder;
static CFRunLoopTimerRef sTimer;

static Boolean earlier(const struct scheduled *x, const struct scheduled *y)
{
    return x->when < y->when || (x->when == y->when && x->order < y->order);
}

// false when there is no memory for it, and what it holds is freed
static Boolean heapPush(struct scheduled s)
{
    if (sHeapCount == sHeapCapacity) {
        size_t capacity = sHeapCapacity ? sHeapCapacity * 2 : 64;
        struct scheduled *more = realloc(sHeap, capacity * sizeof(*sHeap));
        if (more == NULL) {  // what was to go later is lost, the server goes on
            syslog(LOG_ERR, "no memory for what is to be sent later");
            free(s.list);
            return false;
        }
        sHeap = more;
        sHeapCapacity = capacity;
    }
    size_t i = sHeapCount++;
    sHeap[i] = s;
    while (i > 0 && earlier(&sHeap[i], &sHeap[(i - 1) / 2])) {
        struct scheduled t = sHeap[i];
        sHeap[i] = sHeap[(i - 1) / 2];
        sHeap[(i - 1) / 2] = t;
        i = (i - 1) / 2;
    }
    return true;
}

static struct scheduled heapPop(void)
{
    struct scheduled top = sHeap[0];
    sHeap[0] = sHeap[--sHeapCount];
    for (size_t i = 0;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;
        if (l < sHeapCount && earlier(&sHeap[l], &sHeap[m]))
            m = l;
        if (r < sHeapCount && earlier(&sHeap[r], &sHeap[m]))
            m = r;
        if (m == i)
            break;
        struct scheduled t = sHeap[i];
        sHeap[i] = sHeap[m];
        sHeap[m] = t;
        i = m;
    }
    return top;
}

static void armTimer(UInt64 when)
{
    UInt64 now = mach_absolute_time();
    double seconds = when > now ? (double)nanosFrom(when - now) / 1e9 : 0;
    CFRunLoopTimerSetNextFireDate(sTimer, CFAbsoluteTimeGetCurrent() + seconds);
}

static void scheduleTimerFired(CFRunLoopTimerRef timer, void *info)
{
    (void)timer;
    (void)info;
    for (;;) {
        pthread_mutex_lock(&sScheduleLock);
        if (sHeapCount == 0) {
            pthread_mutex_unlock(&sScheduleLock);
            return;
        }
        // early by a quarter of a millisecond rather than late
        if (nanosFrom(sHeap[0].when) > nanosFrom(mach_absolute_time()) + 250000) {
            armTimer(sHeap[0].when);
            pthread_mutex_unlock(&sScheduleLock);
            return;
        }
        struct scheduled s = heapPop();
        pthread_mutex_unlock(&sScheduleLock);
        deliverToDestination(s.dest, s.packets ? s.list : NULL, s.packets ? NULL : s.list);
        free(s.list);
    }
}

void schedulerStart(CFRunLoopRef runLoop)
{
    sTimer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1e9, 1e9, 0, 0, scheduleTimerFired, NULL);
    CFRunLoopAddTimer(runLoop, sTimer, kCFRunLoopCommonModes);
}

static void schedule(MIDIObjectRef dest, UInt64 when, Boolean packets, void *list)
{
    pthread_mutex_lock(&sScheduleLock);
    if (!heapPush((struct scheduled){ when, ++sOrder, dest, packets, list })) {
        pthread_mutex_unlock(&sScheduleLock);
        return;
    }
    Boolean first = sHeap[0].list == list;
    if (first)
        armTimer(when);
    pthread_mutex_unlock(&sScheduleLock);
}

static void flushScheduled(MIDIObjectRef dest)
{
    pthread_mutex_lock(&sScheduleLock);
    struct scheduled *all = sHeap;
    size_t n = sHeapCount;
    sHeap = NULL;
    sHeapCount = sHeapCapacity = 0;
    for (size_t i = 0; i < n; i++) {
        if (dest == 0 || all[i].dest == dest)
            free(all[i].list);
        else
            heapPush(all[i]);
    }
    free(all);
    pthread_mutex_unlock(&sScheduleLock);
}

// what is sent goes now, or at its time stamp unless the destination schedules ahead itself
// a process sends through its own output ports (or none, as MIDISendSysex does) and receives only on its own sources
Boolean ioAllowed(struct connection *c, Boolean send, MIDIObjectRef ref)
{
    serverLock();
    struct object *o = ref ? objectFor(ref, send ? kObjOutputPort : kObjSource) : NULL;
    Boolean ok = send ? ref == 0 || (o && o->connection == c) : o && o->parent == 0 && o->connection == c;
    serverUnlock();
    return ok;
}

OSStatus routeSend(MIDIPortRef port, MIDIEndpointRef dest, const MIDIPacketList *pl, const MIDIEventList *el)
{
    serverLock();
    struct object *d = objectFor(dest, 0);
    OSStatus err = noErr;
    if (port && objectFor(port, kObjOutputPort) == NULL)
        err = kMIDIInvalidPort;
    else if (d == NULL)
        err = kMIDIUnknownEndpoint;
    else if (d->kind != kObjDestination)
        err = kMIDIWrongEndpointType;
    SInt32 ahead = d ? intProperty(d, kMIDIPropertyAdvanceScheduleTimeMuSec, 0) : 0;
    serverUnlock();
    if (err)
        return err;

    // drivers and the server's own clients send from their threads; what they send goes on from the I/O thread,
    // where drivers are sent to
    if (CFRunLoopGetCurrent() != gIORunLoop) {
        size_t size = pl ? _MIDIPacketListSize(pl) : _MIDIEventListSize(el);
        void *copy = malloc(size);
        if (copy == NULL)
            return kMIDIUnknownError;
        memcpy(copy, pl ? (const void *)pl : (const void *)el, size);
        Boolean packets = pl != NULL;
        CFRunLoopPerformBlock(gIORunLoop, kCFRunLoopCommonModes, ^{
            routeSend(port, dest, packets ? copy : NULL, packets ? NULL : copy);
            free(copy);
        });
        CFRunLoopWakeUp(gIORunLoop);
        return noErr;
    }
    if (ahead) {
        deliverToDestination(dest, pl, el);
        return noErr;
    }

    // the packets due now go together, each later one waits on its own
    UInt64 now = mach_absolute_time();
    if (pl) {
        ByteCount size = _MIDIPacketListSize(pl);
        MIDIPacketList *due = malloc(size);
        if (due == NULL)
            return kMIDIUnknownError;
        MIDIPacket *cur = MIDIPacketListInit(due);
        const MIDIPacket *p = &pl->packet[0];
        for (UInt32 i = 0; i < pl->numPackets; i++, p = MIDIPacketNext(p)) {
            if (p->timeStamp == 0 || p->timeStamp <= now) {
                MIDIPacket *next = MIDIPacketListAdd(due, size, cur, p->timeStamp, p->length, p->data);
                cur = next ? next : cur;
                continue;
            }
            ByteCount one = offsetof(MIDIPacketList, packet) + offsetof(MIDIPacket, data) + p->length + 4;
            MIDIPacketList *later = malloc(one);
            if (later == NULL)
                continue;
            MIDIPacketListAdd(later, one, MIDIPacketListInit(later), p->timeStamp, p->length, p->data);
            schedule(dest, p->timeStamp, true, later);
        }
        if (due->numPackets)
            deliverToDestination(dest, due, NULL);
        free(due);
    } else {
        ByteCount size = _MIDIEventListSize(el);
        MIDIEventList *due = malloc(size);
        if (due == NULL)
            return kMIDIUnknownError;
        MIDIEventPacket *cur = MIDIEventListInit(due, el->protocol);
        const MIDIEventPacket *p = &el->packet[0];
        for (UInt32 i = 0; i < el->numPackets; i++, p = MIDIEventPacketNext(p)) {
            if (p->wordCount == 0)
                continue;
            if (p->timeStamp == 0 || p->timeStamp <= now) {
                MIDIEventPacket *next = MIDIEventListAdd(due, size, cur, p->timeStamp, p->wordCount, p->words);
                cur = next ? next : cur;
                continue;
            }
            ByteCount one = offsetof(MIDIEventList, packet) + offsetof(MIDIEventPacket, words) + p->wordCount * 4;
            MIDIEventList *later = malloc(one);
            if (later == NULL)
                continue;
            MIDIEventListAdd(later, one, MIDIEventListInit(later, el->protocol), p->timeStamp, p->wordCount, p->words);
            schedule(dest, p->timeStamp, false, later);
        }
        if (due->numPackets)
            deliverToDestination(dest, NULL, due);
        free(due);
    }
    return noErr;
}
