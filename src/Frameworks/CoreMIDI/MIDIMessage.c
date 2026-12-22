// MIDIMessage.c - the Mach messages between the CoreMIDI framework and the MIDI server
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause

#include "MIDIPrivate.h"
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

kern_return_t _MIDIMessageSend(mach_port_t dest, mach_msg_type_name_t destDisposition, mach_msg_id_t msgID, mach_port_t reply,
                               mach_msg_type_name_t replyDisposition, int32_t op, int32_t status, const int64_t a[6],
                               const void *payload, size_t size, mach_port_t carry, mach_msg_type_name_t carryDisposition,
                               int timeoutMS)
{
    union {
        MIDIMessage m;
        uint8_t bytes[sizeof(MIDIMessage) + kMIDIInlineMax];
    } buf;
    MIDIMessage *m = &buf.m;
    Boolean ool = size > kMIDIInlineMax;
    size_t inlineSize = ool ? 0 : size;

    memset(m, 0, sizeof(*m));
    m->header.msgh_bits = MACH_MSGH_BITS(destDisposition, reply ? replyDisposition : 0) | MACH_MSGH_BITS_COMPLEX;
    m->header.msgh_size = (mach_msg_size_t)((sizeof(MIDIMessage) + inlineSize + 3) & ~(size_t)3);
    m->header.msgh_remote_port = dest;
    m->header.msgh_local_port = reply;
    m->header.msgh_id = msgID;
    m->body.msgh_descriptor_count = 2;
    m->port.name = carry;
    m->port.disposition = carry ? carryDisposition : MACH_MSG_TYPE_COPY_SEND;
    m->port.type = MACH_MSG_PORT_DESCRIPTOR;
    m->ool.address = ool ? (void *)payload : NULL;
    m->ool.size = ool ? (mach_msg_size_t)size : 0;
    m->ool.deallocate = FALSE;
    m->ool.copy = MACH_MSG_VIRTUAL_COPY;
    m->ool.type = MACH_MSG_OOL_DESCRIPTOR;
    m->op = op;
    m->status = status;
    if (a)
        memcpy(m->a, a, sizeof(m->a));
    m->inlineSize = (uint32_t)inlineSize;
    if (inlineSize)
        memcpy(m->data, payload, inlineSize);

    mach_msg_option_t options = MACH_SEND_MSG | (timeoutMS >= 0 ? MACH_SEND_TIMEOUT : 0);
    kern_return_t kr = mach_msg(&m->header, options, m->header.msgh_size, 0, MACH_PORT_NULL,
                                timeoutMS >= 0 ? (mach_msg_timeout_t)timeoutMS : MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    // a message the kernel gave back undelivered still holds the rights and memory it carried
    if (kr == MACH_SEND_TIMED_OUT || kr == MACH_SEND_INTERRUPTED)
        mach_msg_destroy(&m->header);
    return kr;
}

const void *_MIDIMessagePayload(const MIDIMessage *m, size_t *size)
{
    if (m->ool.size) {
        *size = m->ool.size;
        return m->ool.address;
    }
    size_t room = m->header.msgh_size > sizeof(MIDIMessage) ? m->header.msgh_size - sizeof(MIDIMessage) : 0;
    *size = m->inlineSize <= room ? m->inlineSize : room;
    return m->data;
}

void _MIDIMessageRelease(MIDIMessage *m)
{
    if (!(m->header.msgh_bits & MACH_MSGH_BITS_COMPLEX))
        return;
    if (m->ool.size && m->ool.address) {
        vm_deallocate(mach_task_self(), (vm_address_t)m->ool.address, m->ool.size);
        m->ool.address = NULL;
        m->ool.size = 0;
    }
    if (MACH_PORT_VALID(m->port.name)) {
        if (m->port.disposition == MACH_MSG_TYPE_PORT_RECEIVE)
            mach_port_mod_refs(mach_task_self(), m->port.name, MACH_PORT_RIGHT_RECEIVE, -1);
        else
            mach_port_deallocate(mach_task_self(), m->port.name);
        m->port.name = MACH_PORT_NULL;
    }
}

void _MIDIThreadSetRealtime(void)
{
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    // at most half a millisecond of work in any two
    thread_time_constraint_policy_data_t policy = {
        .period = 0,
        .computation = (uint32_t)(500000ULL * tb.denom / tb.numer),
        .constraint = (uint32_t)(2000000ULL * tb.denom / tb.numer),
        .preemptible = TRUE,
    };
    thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&policy,
                      THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}
