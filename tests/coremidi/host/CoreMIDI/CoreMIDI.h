// the framework's public headers a commit has, but the driver one (it names CFPlugIn and run loops), as <CoreMIDI/CoreMIDI.h>
// on the machine that builds the tests
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
#include "../../../../src/Frameworks/CoreMIDI/MIDIServices.h"
#if __has_include("../../../../src/Frameworks/CoreMIDI/MIDIMessages.h")
#include "../../../../src/Frameworks/CoreMIDI/MIDIMessages.h"
#endif
#include "../../../../src/Frameworks/CoreMIDI/MIDISetup.h"
#if __has_include("../../../../src/Frameworks/CoreMIDI/MIDIThruConnection.h")
#include "../../../../src/Frameworks/CoreMIDI/MIDIThruConnection.h"
#endif

// what MIDIDriver.h would give MIDIPrivate.h
typedef void **MIDIDriverRef;
typedef UInt32 MIDIDeviceListRef;
