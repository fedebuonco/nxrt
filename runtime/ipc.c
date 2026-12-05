// IPC message parsing/serialization and session management.
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "ipc.h"

extern const ServiceDef __start_services[] __asm__("section$start$__DATA$__services");
extern const ServiceDef __stop_services[] __asm__("section$end$__DATA$__services");

static void stub_handler(Service *s, IpcReq *req, IpcResp *resp) {
    LOG("[ipc] STUB %s cmd %u (in %u bytes, x%d a%d b%d c%d) -> ok\n", s->name, req->cmd, req->data_size, req->nx,
        req->na, req->nb, req->nc);
    resp->result = 0;
    resp_size(resp, 0x40);  // zeroed outputs
}

Service *service_new(const char *name, ServiceHandler h, void *state) {
    Service *s = calloc(1, sizeof *s);
    s->name = strdup(name);
    s->handler = h;
    s->state = state;
    return s;
}

Service *service_lookup(const char *name) {
    const ServiceDef *start = __start_services, *stop = __stop_services;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    for (const ServiceDef *d = start; d < stop; d++)
        if (d->name && !strcmp(d->name, name)) return service_new(name, d->handler, NULL);
    LOG("[ipc] no HLE implementation for service '%s', using logging stub\n", name);
    return service_new(name, stub_handler, NULL);
}

#define IPC_SLOTS 8                   // IpcReq / IpcResp keep 8 of each buffer, handle and domain-object kind
#define R_IPC_REPLY_TOO_LARGE 0xDC01  // the reply doesn't fit the caller's message area

void ipc_return_object(IpcResp *resp, Service *s) {
    if (resp->nobjects >= IPC_SLOTS) {
        LOG("[ipc] %s: more than %d objects in one reply, dropped\n", s->name, IPC_SLOTS);
        return;
    }
    resp->objects[resp->nobjects++] = s;
}

// The header has room for 15 descriptors of a kind (13 C descriptors); IpcReq keeps 8. The message is still walked in
// full, so the raw data is found where the guest put it; the ones past the 8th are dropped.
static int ipc_slots(int n, const char *what, const Service *s) {
    if (n <= IPC_SLOTS) return n;
    LOG("[ipc] %s: %d %s in one request, keeping %d\n", s->name, n, what, IPC_SLOTS);
    return IPC_SLOTS;
}

// A reply's handles go in 8-slot arrays (new_sessions are the returned objects that become move handles), and its
// data comes from the 0x200-byte resp->data.
static bool reply_fits_resp(const IpcResp *resp, int new_sessions) {
    return resp->ncopy >= 0 && resp->ncopy <= IPC_SLOTS && resp->nmove >= 0 &&
           resp->nmove + new_sessions <= IPC_SLOTS && resp->data_size <= sizeof resp->data;
}

static uint32_t session_new(Service *s) {
    KSession *k = calloc(1, sizeof *k);
    k->obj.type = KOBJ_SESSION;
    k->svc = s;
    s->refs++;
    return kernel_new_handle(&k->obj);
}

static void service_release(Service *s) {
    if (s && --s->refs == 0 && s->on_close) s->on_close(s);
}

uint32_t ipc_connect_named_port(const char *name) {
    if (!strcmp(name, "sm:") || !strcmp(name, "ldr:ro")) return session_new(service_lookup(name));
    LOG("[ipc] ConnectToNamedPort('%s') unsupported\n", name);
    return 0;
}

// ------------------------------------------------------------------ sm:
SERVICE("sm:", sm_handler) {
    (void)s;
    switch (req->cmd) {
    case 0:  // RegisterClient
        break;
    case 1: {  // GetServiceHandle(name)
        char name[9] = {0};
        memcpy(name, req->data, 8);
        LOG("[sm] GetService %s\n", name);
        ipc_return_object(resp, service_lookup(name));
        break;
    }
    default:
        LOG("[sm] unknown cmd %u\n", req->cmd);
    }
}

// ------------------------------------------------------------------ message codec
static uint64_t buf_addr(const uint32_t *w) {
    return w[1] | ((uint64_t)(w[2] >> 28) << 32) | ((uint64_t)((w[2] >> 2) & 7) << 36);
}

// TIPC (the "tiny IPC" Horizon 12 added; SDK 12+ talks to sm: with it): the message type is 16 + the command id,
// 15 closes the session; the raw data words follow the header directly (no SFCI / SFCO header, no padding, no
// domains). The reply: result in the first raw word, then the output data; handles in the special header.
static int tipc_request(Cpu *c, KSession *sess, uint32_t handle, IpcReq *req, uint32_t *raw, uint32_t raw_words,
                        uint64_t msg_size) {
    uint32_t *msg = (uint32_t *)(uintptr_t)c->tpidrro;
    if (req->type == 15) {
        LOG("[ipc] close session %s (handle %x, tipc)\n", sess->svc->name, handle);
        service_release(sess->svc);
        return 0;
    }
    IpcResp resp = {0};
    req->cmd = req->type - 16;
    req->data = (const uint8_t *)raw;
    req->data_size = raw_words * 4;
    sess->svc->handler(sess->svc, req, &resp);
    // header, handle descriptor and handles, result word, data
    int nhandles = resp.ncopy + resp.nmove + resp.nobjects;
    uint64_t end = 4 * (2 + (nhandles ? 1 + nhandles : 0) + 1) + (uint64_t)resp.data_size;
    if (!reply_fits_resp(&resp, resp.nobjects) || end > msg_size) {
        LOG("[ipc] %s cmd %u (tipc): reply of %llu bytes, %d+%d+%d handles doesn't fit (room %llu)\n", sess->svc->name,
            req->cmd, (unsigned long long)end, resp.ncopy, resp.nmove, resp.nobjects, (unsigned long long)msg_size);
        return R_IPC_REPLY_TOO_LARGE;
    }
    for (int i = 0; i < resp.nobjects; i++) resp.move_handles[resp.nmove++] = session_new(resp.objects[i]);
    memset(msg, 0, msg_size < 0x100 ? msg_size : 0x100);
    uint32_t data_words = 1 + (resp.data_size + 3) / 4;
    int has_handles = resp.ncopy || resp.nmove;
    msg[0] = req->type;
    msg[1] = data_words | (has_handles ? 0x80000000u : 0);
    uint32_t *q = msg + 2;
    if (has_handles) {
        *q++ = (resp.ncopy << 1) | (resp.nmove << 5);
        for (int i = 0; i < resp.ncopy; i++) *q++ = resp.copy_handles[i];
        for (int i = 0; i < resp.nmove; i++) *q++ = resp.move_handles[i];
    }
    q[0] = resp.result;
    memcpy(q + 1, resp.data, resp.data_size);
    return 0;
}

int ipc_handle_request(Cpu *c, uint32_t handle, uint64_t msg_size) {
    KObject *o = handle_get(handle);
    if (!o || o->type != KOBJ_SESSION) {
        LOG("[ipc] SendSyncRequest on bad handle %x\n", handle);
        return 0xE401;
    }
    KSession *sess = (KSession *)o;
    uint32_t *msg = (uint32_t *)(uintptr_t)c->tpidrro;
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = msg[0] & 0xFFFF;
    int nx = (msg[0] >> 16) & 0xF, na = (msg[0] >> 20) & 0xF, nb = (msg[0] >> 24) & 0xF;
    uint32_t raw_words = msg[1] & 0x3FF;
    uint32_t cflags = (msg[1] >> 10) & 0xF;
    uint32_t *p = msg + 2;
    if (msg[1] & 0x80000000u) {
        uint32_t hd = *p++;
        if (hd & 1) { req.pid = p[0] | ((uint64_t)p[1] << 32); p += 2; }
        int ncopy = (hd >> 1) & 0xF, nmove = (hd >> 5) & 0xF;
        req.ncopy = ipc_slots(ncopy, "copy handles", sess->svc);
        req.nmove = ipc_slots(nmove, "move handles", sess->svc);
        for (int i = 0; i < ncopy; i++, p++)
            if (i < req.ncopy) req.copy_handles[i] = *p;
        for (int i = 0; i < nmove; i++, p++)
            if (i < req.nmove) req.move_handles[i] = *p;
    }
    req.nx = ipc_slots(nx, "X buffers", sess->svc);
    for (int i = 0; i < nx; i++, p += 2) {
        if (i >= req.nx) continue;
        req.x[i].addr = p[1] | ((uint64_t)((p[0] >> 12) & 0xF) << 32) | ((uint64_t)((p[0] >> 6) & 0x7) << 36);
        req.x[i].size = p[0] >> 16;
    }
    req.na = ipc_slots(na, "A buffers", sess->svc);
    for (int i = 0; i < na; i++, p += 3) {
        if (i >= req.na) continue;
        req.a[i].size = p[0] | ((uint64_t)((p[2] >> 24) & 0xF) << 32);
        req.a[i].addr = buf_addr(p);
    }
    req.nb = ipc_slots(nb, "B buffers", sess->svc);
    for (int i = 0; i < nb; i++, p += 3) {
        if (i >= req.nb) continue;
        req.b[i].size = p[0] | ((uint64_t)((p[2] >> 24) & 0xF) << 32);
        req.b[i].addr = buf_addr(p);
    }
    uint32_t *raw = p;
    // raw data is aligned to 16 bytes relative to the message start
    uint32_t *aligned = (uint32_t *)(((uintptr_t)raw + 15) & ~(uintptr_t)15);
    if (cflags >= 2) {
        uint32_t *cdesc = raw + raw_words;
        req.nc = ipc_slots(cflags == 2 ? 1 : (int)cflags - 2, "C buffers", sess->svc);
        for (int i = 0; i < req.nc; i++) {
            req.c[i].addr = cdesc[2 * i] | ((uint64_t)(cdesc[2 * i + 1] & 0xFFFF) << 32);
            req.c[i].size = cdesc[2 * i + 1] >> 16;
        }
    }

    if (req.type >= 15) return tipc_request(c, sess, handle, &req, raw, raw_words, msg_size);
    if (req.type == 2) {  // close
        LOG("[ipc] close session %s (handle %x)\n", sess->svc->name, handle);
        if (!sess->domain) service_release(sess->svc);  // (a domain's objects stay: closed one by one)
        return 0;
    }
    uint8_t *payload = (uint8_t *)aligned;
    bool dom = false;  // response is domain-wrapped
    if (req.type == 4 || req.type == 6) {
        if (sess->domain) {
            dom = true;
            uint8_t dcmd = payload[0];
            uint8_t nin = payload[1];
            uint16_t dsize = *(uint16_t *)(payload + 2);
            req.domain_obj = *(uint32_t *)(payload + 4);
            if (dcmd == 2) {  // close object
                if (req.domain_obj < 256) {
                    Service *o = sess->domain->objs[req.domain_obj];
                    sess->domain->objs[req.domain_obj] = NULL;
                    service_release(o);
                }
                goto write_response;
            }
            req.ndomain_in = ipc_slots(nin, "domain objects", sess->svc);
            for (int i = 0; i < req.ndomain_in; i++)
                req.domain_in_objs[i] = *(uint32_t *)(payload + 16 + dsize + 4 * i);
            payload += 16;
        }
        if (memcmp(payload, "SFCI", 4)) {
            LOG("[ipc] bad SFCI magic on %s (domain=%d):", sess->svc->name, sess->domain != NULL);
            for (int i = 0; i < 24; i++) LOG(" %08x", msg[i]);
            LOG("\n");
        }
        req.cmd = *(uint32_t *)(payload + 8);
        req.data = payload + 16;
        req.data_size = raw_words * 4 > 32 ? raw_words * 4 - 32 : 0;
        Service *target = sess->svc;
        if (sess->domain) {
            target = req.domain_obj < 256 ? sess->domain->objs[req.domain_obj] : NULL;
            if (!target) { LOG("[ipc] domain object %u missing\n", req.domain_obj); return 0xE401; }
        }
        target->handler(target, &req, &resp);
    } else if (req.type == 5 || req.type == 7) {  // control
        req.cmd = *(uint32_t *)(payload + 8);
        LOG("[ipc] control %u on %s (handle %x)\n", req.cmd, sess->svc->name, handle);
        switch (req.cmd) {
        case 0:  // ConvertCurrentObjectToDomain
            sess->domain = calloc(1, sizeof(Domain));
            sess->domain->objs[1] = sess->svc;
            resp_size(&resp, 4);
            *(uint32_t *)resp.data = 1;
            break;
        case 2: case 4: {  // CloneCurrentObject(Ex)
            uint32_t h = session_new(sess->svc);
            ((KSession *)handle_get(h))->domain = sess->domain;
            resp.move_handles[resp.nmove++] = h;
            break;
        }
        case 3:  // QueryPointerBufferSize
            *(uint16_t *)resp.data = 0x8000;
            resp_size(&resp, 4);
            break;
        default:
            LOG("[ipc] control cmd %u\n", req.cmd);
        }
    } else {
        LOG("[ipc] message type %u\n", req.type);
    }

write_response:;
    // the reply's end, before anything is written: header, handles, padding to 16, domain header, SFCO, data, ids
    {
        int new_sessions = dom ? 0 : resp.nobjects;
        int nhandles = resp.ncopy + resp.nmove + new_sessions;
        uintptr_t base = (uintptr_t)msg, hdr_end = base + 4 * (2 + (nhandles ? 1 + nhandles : 0));
        uint64_t end = ((hdr_end + 15) & ~(uintptr_t)15) - base + (dom ? 16 : 0) + 16;
        end += dom ? 4 * ((resp.data_size + 3) / 4 + (uint64_t)resp.nobjects) : resp.data_size;
        if (!reply_fits_resp(&resp, new_sessions) || end > msg_size) {
            LOG("[ipc] %s cmd %u: reply of %llu bytes, %d+%d+%d handles doesn't fit (room %llu)\n", sess->svc->name,
                req.cmd, (unsigned long long)end, resp.ncopy, resp.nmove, new_sessions, (unsigned long long)msg_size);
            return R_IPC_REPLY_TOO_LARGE;
        }
    }
    // returned objects: domain objects or new sessions
    uint32_t domain_out[8];
    int ndomain_out = 0;
    for (int i = 0; i < resp.nobjects; i++) {
        if (dom) {
            int id = 1;
            while (id < 256 && sess->domain->objs[id]) id++;
            sess->domain->objs[id] = resp.objects[i];
            resp.objects[i]->refs++;
            domain_out[ndomain_out++] = id;
        } else {
            resp.move_handles[resp.nmove++] = session_new(resp.objects[i]);
        }
    }
    memset(msg, 0, msg_size < 0x100 ? msg_size : 0x100);
    uint32_t *w = msg;
    int has_handles = resp.ncopy || resp.nmove;
    uint32_t payload_words = 4 + (resp.data_size + 3) / 4;   // SFCO header + data
    if (dom) payload_words += 4 + ndomain_out;
    uint32_t raw_size = payload_words + 4;  // + alignment padding
    w[0] = 0;  // type 0 response
    w[1] = raw_size | (has_handles ? 0x80000000u : 0);
    uint32_t *q = w + 2;
    if (has_handles) {
        *q++ = (resp.ncopy << 1) | (resp.nmove << 5);
        for (int i = 0; i < resp.ncopy; i++) *q++ = resp.copy_handles[i];
        for (int i = 0; i < resp.nmove; i++) *q++ = resp.move_handles[i];
    }
    uint32_t *out = (uint32_t *)(((uintptr_t)q + 15) & ~(uintptr_t)15);
    if (dom) {
        out[0] = ndomain_out;
        out += 4;
    }
    memcpy(out, "SFCO", 4);
    out[1] = 0;
    out[2] = resp.result;
    out[3] = 0;
    memcpy(out + 4, resp.data, resp.data_size);
    if (dom)
        for (int i = 0; i < ndomain_out; i++) out[4 + (resp.data_size + 3) / 4 + i] = domain_out[i];
    return 0;
}
