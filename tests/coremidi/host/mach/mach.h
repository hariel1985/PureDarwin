// the Mach types MIDIPrivate.h names, for the tests that run on the machine that builds
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
#include <stdint.h>
typedef unsigned int mach_port_t;
typedef int kern_return_t;
typedef unsigned int mach_msg_bits_t, mach_msg_size_t, mach_msg_id_t, mach_msg_type_name_t, mach_msg_descriptor_type_t;
typedef unsigned int mach_msg_copy_options_t, mach_msg_type_number_t, mach_msg_port_name_t;
typedef int mach_msg_return_t;
typedef struct { mach_msg_bits_t msgh_bits; mach_msg_size_t msgh_size; mach_port_t msgh_remote_port, msgh_local_port, msgh_voucher_port; mach_msg_id_t msgh_id; } mach_msg_header_t;
typedef struct { mach_msg_size_t msgh_descriptor_count; } mach_msg_body_t;
typedef struct { mach_port_t name; unsigned pad1; unsigned pad2 : 16; unsigned disposition : 8; unsigned type : 8; } mach_msg_port_descriptor_t;
typedef struct { void *address; mach_msg_size_t size; unsigned deallocate : 8; unsigned copy : 8; unsigned pad1 : 8; unsigned type : 8; } mach_msg_ool_descriptor_t;
