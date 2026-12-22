// MIDIDriver.h - MIDI drivers: CFPlugIns the MIDI server loads, and the calls they make to it
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
//
// The server looks for drivers in /System/Library/Extensions, /Library/Audio/MIDI Drivers and
// ~/Library/Audio/MIDI Drivers. A driver runs inside the server: MIDISend and MIDIReceived may be called from any
// thread, the other calls from the server's main thread, the one the driver is created on and called on (but for
// Send and SendPackets, which come on the I/O thread whose run loop MIDIGetDriverIORunLoop gives).
#ifndef __MIDIDriver_h__
#define __MIDIDriver_h__

#include <CoreMIDI/MIDIServices.h>
#include <CoreFoundation/CFPlugInCOM.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MIDIDriverInterface MIDIDriverInterface;
typedef MIDIDriverInterface **MIDIDriverRef;
typedef MIDIObjectRef MIDIDeviceListRef;

struct MIDIDriverInterface {
    IUNKNOWN_C_GUTS;
    // version 1 only: the driver adds the devices it finds to devList
    OSStatus (*FindDevices)(MIDIDriverRef self, MIDIDeviceListRef devList);
    // version 1: the devices FindDevices found; version 2 and 3: the driver's devices in the current setup
    OSStatus (*Start)(MIDIDriverRef self, MIDIDeviceListRef devList);
    OSStatus (*Stop)(MIDIDriverRef self);
    OSStatus (*Configure)(MIDIDriverRef self, MIDIDeviceRef device);
    OSStatus (*Send)(MIDIDriverRef self, const MIDIPacketList *pktlist, void *destRefCon1, void *destRefCon2);
    OSStatus (*EnableSource)(MIDIDriverRef self, MIDIEndpointRef src, Boolean enabled);
    // version 2 and 3
    OSStatus (*Flush)(MIDIDriverRef self, MIDIEndpointRef dest, void *destRefCon1, void *destRefCon2);
    OSStatus (*Monitor)(MIDIDriverRef self, MIDIEndpointRef dest, const MIDIPacketList *pktlist);
    // version 3: Universal MIDI Packets in the destination's protocol
    OSStatus (*SendPackets)(MIDIDriverRef self, const MIDIEventList *pktlist, void *destRefCon1, void *destRefCon2);
    OSStatus (*MonitorEvents)(MIDIDriverRef self, MIDIEndpointRef dest, const MIDIEventList *pktlist);
};

// ECDE9574-0FE4-11D4-BB1A-0050E4CEA526, the CFPlugInTypes key of a driver bundle
#define kMIDIDriverTypeID \
    CFUUIDGetConstantUUIDWithBytes(NULL, 0xEC, 0xDE, 0x95, 0x74, 0x0F, 0xE4, 0x11, 0xD4, 0xBB, 0x1A, 0x00, 0x50, 0xE4, 0xCE, 0xA5, 0x26)
#define kMIDIDriverInterfaceID \
    CFUUIDGetConstantUUIDWithBytes(NULL, 0x49, 0xDF, 0xCA, 0x9E, 0x0F, 0xE5, 0x11, 0xD4, 0x95, 0x0D, 0x00, 0x50, 0xE4, 0xCE, 0xA5, 0x26)
#define kMIDIDriverInterface2ID \
    CFUUIDGetConstantUUIDWithBytes(NULL, 0x43, 0xC9, 0x8C, 0x3C, 0x30, 0x6C, 0x11, 0xD5, 0xAF, 0x73, 0x00, 0x30, 0x65, 0xA8, 0x30, 0x1E)
#define kMIDIDriverInterface3ID \
    CFUUIDGetConstantUUIDWithBytes(NULL, 0x2F, 0xD9, 0x4D, 0x0F, 0x8C, 0x2A, 0x48, 0x2A, 0x8A, 0xD8, 0x7D, 0x9E, 0xA3, 0x81, 0xC9, 0xC1)

extern const CFStringRef kMIDIDriverPropertyUsesSerial;

OSStatus MIDIDeviceCreate(MIDIDriverRef owner, CFStringRef name, CFStringRef manufacturer, CFStringRef model,
                          MIDIDeviceRef *outDevice);
OSStatus MIDIDeviceDispose(MIDIDeviceRef device);
ItemCount MIDIDeviceListGetNumberOfDevices(MIDIDeviceListRef devList);
MIDIDeviceRef MIDIDeviceListGetDevice(MIDIDeviceListRef devList, ItemCount index0);
OSStatus MIDIDeviceListAddDevice(MIDIDeviceListRef devList, MIDIDeviceRef dev);
OSStatus MIDIDeviceListDispose(MIDIDeviceListRef devList);
OSStatus MIDIEndpointSetRefCons(MIDIEndpointRef endpt, void *ref1, void *ref2);
OSStatus MIDIEndpointGetRefCons(MIDIEndpointRef endpt, void **ref1, void **ref2);
CFRunLoopRef MIDIGetDriverIORunLoop(void);
MIDIDeviceListRef MIDIGetDriverDeviceList(MIDIDriverRef driver);
OSStatus MIDIDriverEnableMonitoring(MIDIDriverRef driver, Boolean enabled);

#ifdef __cplusplus
}
#endif

#endif
