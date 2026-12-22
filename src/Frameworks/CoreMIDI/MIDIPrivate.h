// MIDIPrivate.h - between the CoreMIDI framework and the MIDI server: the Mach messages they exchange, the server's
// side of the framework's calls when they are made inside the server (by drivers), and the list translations both use.
// Not installed with the framework's headers.
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
#ifndef __MIDIPrivate_h__
#define __MIDIPrivate_h__

#include <CoreMIDI/CoreMIDI.h>
#include <mach/mach.h>

#ifdef __cplusplus
extern "C" {
#endif

// the launchd job's Mach service; the server runs in each person's session, as a LaunchAgent
#define kMIDIServerServiceName "org.puredarwin.midiserver"

// message IDs
enum {
    kMIDIMsgConnect = 0x4D494400,  // client -> server: the process's receive port; reply: its connection's request port
    kMIDIMsgRequest,               // client -> its connection: one of the requests below; reply: status, out[], a value
    kMIDIMsgSend,                  // client -> server I/O: a0 output port, a1 destination, a2 list kind
    kMIDIMsgReceived,              // client -> server I/O: a0 virtual source, a2 list kind
    kMIDIMsgDeliver,               // server -> client: a0 input port or virtual destination, a1 source, a2 list kind
    kMIDIMsgNotify,                // server -> client: a0 notification ID, a1..a4 its fields; payload: property name
    kMIDIMsgReply = kMIDIMsgConnect + 0x100,
};

// list kinds
enum { kMIDIListPackets = 0, kMIDIListEvents = 1 };

// every message has this shape: a port and out-of-line memory (either may be empty), then the fields and as much
// payload inline as fits; a larger payload goes out of line
typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t port;
    mach_msg_ool_descriptor_t ool;
    int32_t op;
    int32_t status;
    int64_t a[6];
    uint32_t inlineSize;
    uint32_t reserved;
    uint8_t data[];
} MIDIMessage;

#define kMIDIInlineMax 8192
#define kMIDIMessageMax (sizeof(MIDIMessage) + kMIDIInlineMax + sizeof(mach_msg_max_trailer_t))

// timeoutMS < 0 waits for room in the destination's queue as long as it takes
kern_return_t _MIDIMessageSend(mach_port_t dest, mach_msg_type_name_t destDisposition, mach_msg_id_t msgID, mach_port_t reply,
                               mach_msg_type_name_t replyDisposition, int32_t op, int32_t status, const int64_t a[6],
                               const void *payload, size_t size, mach_port_t carry, mach_msg_type_name_t carryDisposition,
                               int timeoutMS);
const void *_MIDIMessagePayload(const MIDIMessage *m, size_t *size);
// gives back the message's out-of-line memory and destroys the port it carries unless taken (port set to 0)
void _MIDIMessageRelease(MIDIMessage *m);

// the calling thread becomes a real-time one, as MIDI's I/O threads are: the kernel neither delays nor coalesces
// its timers and wakes it ahead of ordinary threads
void _MIDIThreadSetRealtime(void);

// requests: a0..a5 and the arguments (a property list array) in; status, out0..out3 and a value back
enum {
    kMIDIReqClientCreate = 1,  // args: name -> out0 client
    kMIDIReqClientDispose,     // a0 client
    kMIDIReqPortCreate,        // a0 client, a1 input (1) or output (0), a2 protocol; args: name -> out0
    kMIDIReqPortDispose,       // a0 port
    kMIDIReqPortConnect,       // a0 port, a1 source
    kMIDIReqPortDisconnect,    // a0 port, a1 source
    kMIDIReqEndpointCreate,    // a0 client, a1 source (1) or destination (0), a2 protocol; args: name -> out0
    kMIDIReqEndpointDispose,   // a0 endpoint
    kMIDIReqCount,             // a0 what, a1 parent -> out0
    kMIDIReqItem,              // a0 what, a1 parent, a2 index -> out0
    kMIDIReqParent,            // a0 entity or endpoint -> out0 its device or entity
    kMIDIReqPropertyGet,       // a0 object; args: name -> value
    kMIDIReqPropertySet,       // a0 object; args: name, value
    kMIDIReqPropertyRemove,    // a0 object; args: name
    kMIDIReqProperties,        // a0 object, a1 deep -> value
    kMIDIReqFindUniqueID,      // a0 unique ID -> out0 object, out1 type
    kMIDIReqFlush,             // a0 destination or 0
    kMIDIReqRestart,
    kMIDIReqDeviceCreate,      // args: name, manufacturer, model -> out0 (a device no driver owns)
    kMIDIReqDeviceDispose,     // a0 device
    kMIDIReqDeviceAddEntity,   // a0 device, a1 protocol (0: MIDIDeviceAddEntity), a2 embedded, a3 sources, a4 destinations; args: name -> out0
    kMIDIReqDeviceRemoveEntity,// a0 device, a1 entity
    kMIDIReqEntityEndpoints,   // a0 entity, a1 sources, a2 destinations
    kMIDIReqSetupAddDevice,    // a0 device
    kMIDIReqSetupRemoveDevice,
    kMIDIReqSetupAddExternal,
    kMIDIReqSetupRemoveExternal,
    kMIDIReqIOPort,            // -> the server's I/O port, carried by the reply
};

// what kMIDIReqCount and kMIDIReqItem count
enum {
    kMIDIWhatDevices = 1,
    kMIDIWhatExternalDevices,
    kMIDIWhatSources,
    kMIDIWhatDestinations,
    kMIDIWhatEntities,            // of the device a1
    kMIDIWhatEntitySources,       // of the entity a1
    kMIDIWhatEntityDestinations,
};

// the server's side of the calls the framework makes for code running inside the server
typedef struct MIDIServerBackend {
    OSStatus (*request)(int32_t op, const int64_t a[6], CFArrayRef args, int64_t out[4], CFTypeRef *outValue);
    OSStatus (*send)(MIDIPortRef port, MIDIEndpointRef dest, const MIDIPacketList *pl, const MIDIEventList *el);
    OSStatus (*received)(MIDIEndpointRef src, const MIDIPacketList *pl, const MIDIEventList *el);
    OSStatus (*deviceCreate)(MIDIDriverRef owner, CFStringRef name, CFStringRef manufacturer, CFStringRef model, MIDIDeviceRef *out);
    ItemCount (*deviceListCount)(MIDIDeviceListRef list);
    MIDIDeviceRef (*deviceListGet)(MIDIDeviceListRef list, ItemCount index);
    OSStatus (*deviceListAdd)(MIDIDeviceListRef list, MIDIDeviceRef device);
    OSStatus (*deviceListDispose)(MIDIDeviceListRef list);
    OSStatus (*setRefCons)(MIDIEndpointRef endpoint, void *ref1, void *ref2);
    OSStatus (*getRefCons)(MIDIEndpointRef endpoint, void **ref1, void **ref2);
    CFRunLoopRef (*ioRunLoop)(void);
    MIDIDeviceListRef (*driverDeviceList)(MIDIDriverRef driver);
    OSStatus (*enableMonitoring)(MIDIDriverRef driver, Boolean enabled);
} MIDIServerBackend;

// the server installs its side before it loads a driver; from then on this process is the server
void _MIDIServerInstall(const MIDIServerBackend *backend);
// a delivery or notification for the clients the server process has itself
void _MIDIClientIncoming(mach_msg_id_t msgID, const int64_t a[6], const void *payload, size_t size);

// list sizes and the translations between MIDI 1.0 bytes, MIDI 1.0 UMPs and MIDI 2.0 UMPs; new lists are malloc'd
ByteCount _MIDIPacketListSize(const MIDIPacketList *pl);
ByteCount _MIDIEventListSize(const MIDIEventList *el);
// a MIDI 1.0 byte stream as it is read: its running status and a system exclusive message going on across lists;
// one for each stream, from one sender to one receiver, starting zeroed
struct _MIDIByteStream {
    Byte status, data[2];
    int have;
    Boolean inSysex, sysexStarted;
    Byte sysex[6];
    int sysexCount;
};
MIDIEventList *_MIDIEventsFromPackets(const MIDIPacketList *pl, MIDIProtocolID protocol, struct _MIDIByteStream *stream);
MIDIPacketList *_MIDIPacketsFromEvents(const MIDIEventList *el);
MIDIEventList *_MIDIEventsInProtocol(const MIDIEventList *el, MIDIProtocolID protocol);

#ifdef __cplusplus
}
#endif

#endif
