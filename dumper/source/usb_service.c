// SPDX-License-Identifier: MIT
// Switch 2's usb:hs isn't the one libnx knows. Its root session opens a client for the interfaces that match a filter, the client gives
// an interface, and that opens endpoints. An endpoint gets its data buffer and a ring for finished transfers once.
#include "usb_service.h"

#include "usb_drive.h"

#include <stdlib.h>
#include <string.h>
#include <switch.h>

#define PAGE 0x1000u
#define RECORD_SIZE 0x128
#define WAIT_NS 30000000000ull  // a drive can take long to answer while it empties its cache

typedef struct {
    u8 has;
    u8 pad;
    u16 value;
} Filter16;

typedef struct {
    u8 has, value;
} Filter8;

typedef struct {
    Filter16 vid, pid, version_least, version_most;
    Filter8 device_class, device_subclass, device_protocol;
    Filter8 interface_class, interface_subclass, interface_protocol;
    u8 pad[4];
    u64 name;
} ClientIn;
_Static_assert(sizeof(ClientIn) == 0x28, "ClientIn is 0x28 bytes");

typedef struct {
    u32 valid, result;
    u64 data, moved;
} Finished;
_Static_assert(sizeof(Finished) == 0x18, "Finished is 0x18 bytes");

typedef struct {
    Service s;
    u8 address;
    u8 *data;  // HS_DATA_SIZE bytes for data, then a page for what isn't
    volatile Finished *ring;
    TransferMemory memory;
    Event event;
    bool has_memory, has_event, busy;
    u32 last;
} Endpoint;

static Service g_root, g_client, g_interface;
static Event g_available;
static Endpoint g_in, g_out;
static bool g_open, g_has_event, g_taken, g_broken;

static Result getEvent(Service *s, u32 command, Event *out) {
    Handle h = INVALID_HANDLE;
    const Result rc = serviceDispatch(s, command, .out_handle_attrs = {SfOutHandleAttr_HipcCopy}, .out_handles = &h);
    if (R_SUCCEEDED(rc)) eventLoadRemote(out, h, false);
    return rc;
}

uint32_t hsOpen(void) {
    Result rc = smGetService(&g_root, "usb:hs");
    if (R_SUCCEEDED(rc)) {
        rc = serviceConvertToDomain(&g_root);
        if (R_FAILED(rc)) serviceClose(&g_root);
    }
    say("usb:hs: %08X\n", rc);
    if (R_FAILED(rc)) return rc;
    // Only USB sticks and disks that take SCSI commands match, so no controller is ever taken.
    const ClientIn in = {.interface_class = {1, 0x08}, .interface_subclass = {1, 0x06}, .interface_protocol = {1, 0x50}};
    rc = serviceDispatchIn(&g_root, 0, in, .in_num_handles = 1, .in_handles = {CUR_PROCESS_HANDLE}, .out_num_objects = 1, .out_objects = &g_client);
    say("usb:hs client: %08X\n", rc);
    if (R_FAILED(rc)) {
        serviceClose(&g_root);
        return rc;
    }
    g_has_event = R_SUCCEEDED(getEvent(&g_client, 0, &g_available));
    g_open = true;
    return 0;
}

static bool endpointOpen(Endpoint *e, u8 address) {
    memset(e, 0, sizeof *e);
    e->address = address;
    const struct {
        u8 address, pad[3];
        u32 most;
    } open = {address, {0}, HS_URBS_MOST};
    Result rc = serviceDispatchIn(&g_interface, 4, open, .out_num_objects = 1, .out_objects = &e->s);
    say("endpoint %02X: %08X\n", address, rc);
    if (R_FAILED(rc)) return false;
    e->data = aligned_alloc(HS_URB_MOST, HS_DATA_SIZE + HS_URB_MOST);
    e->ring = aligned_alloc(PAGE, PAGE);
    if (!e->data || !e->ring) return false;
    memset(e->data, 0, HS_DATA_SIZE + PAGE);
    memset((void *)e->ring, 0, PAGE);
    rc = tmemCreateFromMemory(&e->memory, (void *)e->ring, PAGE, Perm_Rw);
    if (R_FAILED(rc)) return say("  ring: %08X\n", rc), false;
    e->has_memory = true;
    const struct {
        u32 data_size, ring_size;
        u64 data;
    } share = {HS_DATA_SIZE + PAGE, PAGE, (u64)(uintptr_t)e->data};
    rc = serviceDispatchIn(&e->s, 0, share, .in_num_handles = 1, .in_handles = {e->memory.handle});
    say("  buffers: %08X\n", rc);
    if (R_SUCCEEDED(rc)) rc = getEvent(&e->s, 1, &e->event);
    e->has_event = R_SUCCEEDED(rc);
    return e->has_event;
}

static u16 get16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }

int hsTake(HsDrive *out) {
    static u8 record[RECORD_SIZE];
    static bool asked;
    if (!g_open || g_taken) return -1;
    if (g_has_event && R_SUCCEEDED(eventWait(&g_available, 100000000))) eventClear(&g_available);
    else if (asked) return 0;
    asked = true;
    memset(record, 0, sizeof record);
    Result rc = serviceDispatch(&g_client, 1, .buffer_attrs = {SfBufferAttr_Out | SfBufferAttr_HipcPointer | SfBufferAttr_FixedSize},
                                .buffers = {{record, sizeof record}});
    if (R_FAILED(rc)) return 0;
    HsDrive d = {.vid = get16(record + 0x20), .pid = get16(record + 0x22), .speed = record[0x33]};
    memcpy(&d.id, record, 4);
    for (unsigned i = 0; i < 30; i++) {
        const u8 *e = record + 0x36 + 8 * i;  // whether it is there, then its descriptor
        if (!e[0] || e[2] != 5 || (e[4] & 3) != 2) continue;
        if (e[3] & 0x80) d.in = e[3], d.in_packet = get16(e + 5);
        else d.out = e[3], d.out_packet = get16(e + 5);
    }
    say("drive %u, %04X:%04X, speed %u, in %02X/%u, out %02X/%u\n", d.id, d.vid, d.pid, d.speed, d.in, d.in_packet, d.out, d.out_packet);
    if (!d.in || !d.out) return -1;
    rc = serviceDispatchIn(&g_client, 2, d.id, .out_num_objects = 1, .out_objects = &g_interface);
    say("taken: %08X\n", rc);
    if (R_FAILED(rc)) return -1;
    g_taken = true;
    g_broken = !endpointOpen(&g_out, d.out) || !endpointOpen(&g_in, d.in);
    *out = d;
    return g_broken ? -1 : 1;
}

// Counts the transfers that have finished, and frees their places in the ring.
static u32 collect(Endpoint *e, u64 *moved, u32 *bad) {
    u32 count = 0;
    for (u32 i = 0; i < HS_URBS_MOST; i++) {
        volatile Finished *f = &e->ring[i];
        if (!f->valid) continue;
        __sync_synchronize();
        if (f->result) *bad = f->result;
        *moved += f->moved;
        __sync_synchronize();
        f->valid = 0;
        count++;
    }
    return count;
}

static bool transfer(Endpoint *e, u32 at, u32 size, u32 urb, u32 *got) {
    u32 sizes[HS_URBS_MOST], count = 0, bad = 0, done = 0, id = 0;
    u64 moved = 0;
    if (g_broken || !g_taken || !size || !urb || urb > HS_URB_MOST || (HS_URB_MOST % urb && size > urb)) return false;
    for (u32 left = size; left; left -= sizes[count++]) {
        if (count == HS_URBS_MOST) return false;
        sizes[count] = left < urb ? left : urb;
    }
    armDCacheFlush(e->data + at, size);
    const struct {
        u32 at, zero;
    } in = {at, 0};
    Result rc = serviceDispatchInOut(&e->s, 2, in, id, .buffer_attrs = {SfBufferAttr_In | SfBufferAttr_HipcPointer},
                                     .buffers = {{sizes, count * sizeof *sizes}});
    if (R_FAILED(rc)) {
        say("transfer on %02X of %u: %08X\n", e->address, size, rc);
        g_broken = true;
        return false;
    }
    e->busy = true;
    e->last = id;
    while ((done += collect(e, &moved, &bad)) < count) {
        rc = eventWait(&e->event, WAIT_NS);
        if (R_FAILED(rc)) {
            say("transfer on %02X of %u: %u of %u finished, %08X\n", e->address, size, done, count, rc);
            g_broken = true;
            return false;
        }
        eventClear(&e->event);
    }
    e->busy = false;
    if (bad || moved > size) {
        say("transfer on %02X of %u: %08X, %llu moved\n", e->address, size, bad, (unsigned long long)moved);
        g_broken = true;
        return false;
    }
    *got = (u32)moved;
    return true;
}

// Data has the start of the buffer. Commands and answers, which are small, have the page after it.
static u32 place(u32 size) { return size < 512 ? HS_DATA_SIZE : 0; }

bool hsSend(const void *data, uint32_t size, uint32_t urb) {
    u32 got = 0;
    if (size > HS_DATA_SIZE || !g_out.data) return false;
    memcpy(g_out.data + place(size), data, size);
    return transfer(&g_out, place(size), size, urb, &got) && got == size;
}

bool hsReceive(void *data, uint32_t size, uint32_t urb, uint32_t *got) {
    if (size > HS_DATA_SIZE || !g_in.data || !transfer(&g_in, place(size), size, urb, got)) return false;
    armDCacheFlush(g_in.data + place(size), size);
    memcpy(data, g_in.data + place(size), *got);
    return true;
}

static void endpointClose(Endpoint *e) {
    if (e->busy) {
        const Result rc = serviceDispatchIn(&e->s, 3, e->last);
        u64 moved = 0;
        u32 bad = 0;
        if (R_SUCCEEDED(rc) && R_SUCCEEDED(eventWait(&e->event, 2000000000)) && collect(e, &moved, &bad)) e->busy = false;
        say("cancelled %02X: %08X, %s\n", e->address, rc, e->busy ? "still running" : "finished");
    }
    if (serviceIsActive(&e->s)) serviceClose(&e->s);
    if (e->has_event) eventClose(&e->event);
    if (e->has_memory) tmemClose(&e->memory);
    if (e->busy) return;  // the console may still use the buffers, so they stay until the app exits
    free(e->data);
    free((void *)e->ring);
}

void hsClose(void) {
    if (g_taken) {
        endpointClose(&g_out);
        endpointClose(&g_in);
        serviceClose(&g_interface);
    }
    if (g_has_event) eventClose(&g_available);
    if (g_open) {
        serviceClose(&g_client);
        serviceClose(&g_root);
    }
    g_open = g_taken = g_has_event = false;
}
