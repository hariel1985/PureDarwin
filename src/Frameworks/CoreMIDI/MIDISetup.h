// MIDISetup.h - devices, entities and endpoints in the system's MIDI setup
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
#ifndef __MIDISetup_h__
#define __MIDISetup_h__

#include <CoreMIDI/MIDIServices.h>

#ifdef __cplusplus
extern "C" {
#endif

OSStatus MIDIDeviceNewEntity(MIDIDeviceRef device, CFStringRef name, MIDIProtocolID protocol, Boolean embedded,
                             ItemCount numSourceEndpoints, ItemCount numDestinationEndpoints, MIDIEntityRef *newEntity);
OSStatus MIDIDeviceAddEntity(MIDIDeviceRef device, CFStringRef name, Boolean embedded, ItemCount numSourceEndpoints,
                             ItemCount numDestinationEndpoints, MIDIEntityRef *newEntity);
OSStatus MIDIDeviceRemoveEntity(MIDIDeviceRef device, MIDIEntityRef entity);
OSStatus MIDIEntityAddOrRemoveEndpoints(MIDIEntityRef entity, ItemCount numSourceEndpoints, ItemCount numDestinationEndpoints);
OSStatus MIDISetupAddDevice(MIDIDeviceRef device);
OSStatus MIDISetupRemoveDevice(MIDIDeviceRef device);
OSStatus MIDISetupAddExternalDevice(MIDIDeviceRef device);
OSStatus MIDISetupRemoveExternalDevice(MIDIDeviceRef device);
OSStatus MIDIExternalDeviceCreate(CFStringRef name, CFStringRef manufacturer, CFStringRef model, MIDIDeviceRef *outDevice);

#ifdef __cplusplus
}
#endif

#endif
