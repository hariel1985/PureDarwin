# Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
{ stdenv
, lib
, darwinCrossToolchain
, nativeLd
, appleSdk
, libSystem
, corefoundation
, targetTriple ? "x86_64-apple-darwin20.4"
}:

# CoreMIDI: the framework programs link, and the MIDI server it talks to (a LaunchAgent in each person's session),
# which loads the MIDI drivers in /System/Library/Extensions
stdenv.mkDerivation {
  pname = "puredarwin-coremidi";
  version = "0.1";

  src = lib.fileset.toSource {
    root = ../../../src/Frameworks/CoreMIDI;
    fileset = ../../../src/Frameworks/CoreMIDI;
  };

  dontConfigure = true;

  buildPhase = ''
    runHook preBuild
    CC=${darwinCrossToolchain}/bin/${targetTriple}-clang
    SDK=${appleSdk}/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk

    # the public headers as <CoreMIDI/...> finds them; MIDIPrivate.h stays between the framework and the server
    mkdir -p include/CoreMIDI
    cp CoreMIDI.h MIDIServices.h MIDISetup.h MIDIDriver.h include/CoreMIDI/

    CFLAGS="-isysroot $SDK -mmacosx-version-min=26.5 -O2 -Wall -fblocks -D_DARWIN_C_SOURCE \
      -Iinclude -I. -I${libSystem}/usr/include -I${corefoundation}/include"
    LDBASE="-isysroot $SDK -mmacosx-version-min=26.5 -fuse-ld=${nativeLd}/bin/ld -nostdlib \
      -L${libSystem}/usr/lib -L${corefoundation}/usr/lib \
      -Wl,-dylib_file,/usr/lib/system/libdyld.dylib:${libSystem}/usr/lib/system/libdyld.dylib \
      -Wl,-platform_version,macos,26.5,26.5"
    FW=/System/Library/Frameworks/CoreMIDI.framework/Versions/A/CoreMIDI

    for f in MIDIClient MIDIEvents MIDIMessage; do
      $CC $CFLAGS -c $f.c -o $f.o
    done
    $CC $LDBASE -dynamiclib -install_name $FW -compatibility_version 1 -current_version 1 \
      MIDIClient.o MIDIEvents.o MIDIMessage.o -lCoreFoundation -lSystem -o CoreMIDI

    for f in MIDIServer MIDIObjects; do
      $CC $CFLAGS -c MIDIServer/$f.c -o $f.o
    done
    $CC $LDBASE -Wl,-Z -Wl,-dylinker_install_name,/usr/lib/dyld -Wl,-dylib_file,$FW:CoreMIDI \
      MIDIServer.o MIDIObjects.o CoreMIDI -lCoreFoundation -lSystem -o MIDIServer.bin

    runHook postBuild
  '';

  installPhase = ''
    runHook preInstall
    F=$out/System/Library/Frameworks/CoreMIDI.framework
    install -Dm755 CoreMIDI $F/Versions/A/CoreMIDI
    install -Dm755 MIDIServer.bin $F/Versions/A/MIDIServer
    mkdir -p $F/Versions/A/Headers $F/Versions/A/Resources
    cp include/CoreMIDI/*.h $F/Versions/A/Headers/
    cat > $F/Versions/A/Resources/Info.plist <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleExecutable</key>
	<string>CoreMIDI</string>
	<key>CFBundleIdentifier</key>
	<string>com.apple.audio.midi.CoreMIDI</string>
	<key>CFBundlePackageType</key>
	<string>FMWK</string>
	<key>CFBundleShortVersionString</key>
	<string>1.0</string>
</dict>
</plist>
PLIST
    ln -s A $F/Versions/Current
    ln -s Versions/Current/CoreMIDI $F/CoreMIDI
    ln -s Versions/Current/MIDIServer $F/MIDIServer
    ln -s Versions/Current/Headers $F/Headers
    ln -s Versions/Current/Resources $F/Resources

    install -Dm644 MIDIServer/org.puredarwin.midiserver.plist \
      $out/System/Library/LaunchAgents/org.puredarwin.midiserver.plist
    runHook postInstall
  '';

  dontFixup = true;
  dontStrip = true;

  meta = with lib; {
    description = "CoreMIDI with its MIDI server";
    platforms = platforms.unix;
    license = [ licenses.mpl20 licenses.bsd2 ];
  };
}
