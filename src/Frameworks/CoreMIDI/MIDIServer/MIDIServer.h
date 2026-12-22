// MIDIServer.h - inside the MIDI server: processes, drivers, the objects of the MIDI setup, and how MIDI moves
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
#ifndef MIDISERVER_H
#define MIDISERVER_H

#include "../MIDIPrivate.h"
#include <pthread.h>

// a process connected to the server; the server's own clients (drivers') have a connection with no port
struct connection {
    mach_port_t requests;     // its requests come here (a receive right)
    CFMachPortRef cfRequests;
    mach_port_t port;         // where its deliveries and notifications go (a send right)
    pid_t pid;
    mach_port_t io;           // what it sends and receives comes here (a receive right), on the I/O thread
    CFMachPortRef cfIO;
    struct connection *next;
};

struct driver {
    MIDIDriverRef ref;
    int version;              // 1, 2 or 3
    CFPlugInRef plugin;
    CFStringRef bundleID;     // its persistent ID, the devices' kMIDIPropertyDriverOwner
    Boolean monitoring;
    MIDIDeviceListRef started;  // the list Start got, the system's until Stop
    struct driver *next;
};

enum { kObjClient = 1, kObjInputPort, kObjOutputPort, kObjDevice, kObjEntity, kObjSource, kObjDestination, kObjDeviceList };

struct object {
    UInt32 kind;
    UInt32 generation;
    struct connection *connection;  // clients, ports and virtual endpoints: the process they belong to
    MIDIObjectRef client;           // ports and virtual endpoints
    MIDIObjectRef parent;           // entities: their device; endpoints: their entity (0: a virtual endpoint)
    struct driver *driver;          // devices: their driver (NULL: an external device, or a driver that is not there)
    Boolean external, inSetup;      // devices
    CFMutableDictionaryRef props;   // devices, entities, endpoints: every property; clients and ports: the name
    MIDIObjectRef *items;           // devices: entities; entities: sources; device lists: devices
    UInt32 itemCount;
    MIDIObjectRef *dests;           // entities: destinations
    UInt32 destCount;
    void *refCon1, *refCon2;        // driver endpoints
    UInt32 listeners;               // sources: the input ports connected to it
    struct _MIDIByteStream toDriver, toMonitors;  // driver destinations: the bytes sent to it, read into event lists
};

// the lock over the objects; it may be taken again by the thread that holds it
void serverLock(void);
void serverUnlock(void);
extern struct driver *gDrivers;
extern struct connection *gConnections;
extern struct connection gServerConnection;
extern CFRunLoopRef gMainRunLoop, gIORunLoop;

// MIDIObjects.c
struct object *objectFor(MIDIObjectRef ref, UInt32 kind);
MIDIObjectRef refOf(const struct object *o);
OSStatus handleRequest(struct connection *c, int32_t op, const int64_t a[6], CFArrayRef args, int64_t out[4], CFTypeRef *outValue);
OSStatus routeSend(MIDIPortRef port, MIDIEndpointRef dest, const MIDIPacketList *pl, const MIDIEventList *el);
OSStatus routeReceived(MIDIEndpointRef src, const MIDIPacketList *pl, const MIDIEventList *el);
Boolean ioAllowed(struct connection *c, Boolean send, MIDIObjectRef ref);
void scheduleFire(void);
void connectionGone(struct connection *c);
MIDIObjectRef newDeviceLocked(struct driver *d, CFStringRef name, CFStringRef manufacturer, CFStringRef model);
MIDIObjectRef newDeviceListLocked(void);
void deviceListAddLocked(MIDIObjectRef list, MIDIObjectRef device);
void disposeDeviceListLocked(MIDIObjectRef list);
CFPropertyListRef setupPlistLocked(void);
void loadSetupLocked(CFPropertyListRef plist);
void flushNotifications(void);
void schedulerStart(CFRunLoopRef runLoop);
MIDIObjectRef driverDevicesLocked(struct driver *driver, Boolean claim);
void noteOrphansLocked(void);
void releaseDriverDevicesLocked(struct driver *driver);
void adoptSavedLocked(struct driver *driver, MIDIObjectRef found);

// MIDIServer.c
void setupChanged(void);   // the saved setup is written a moment later
void restartDrivers(void);

#endif
