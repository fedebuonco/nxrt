// nfp:user - amiibo. Behaves like a console with NFC available. With no tag file, no amiibo is ever touched: the
// game's own "no amiibo" path runs (issue #282: a null IUser used to crash Dampe's amiibo option).
//
// NXRT_AMIIBO=<file>: an amiibo dump (NTAG215, at least 0x208 bytes; the usual .bin of 540 or 572) lies on the
// reader whenever the game searches. Without the console's amiibo keys only what a tag stores in the clear is read:
// its UID and its model info (character, variant, type, model number, series), which is what most games ask. The
// owner's Mii, the nickname and the application area are encrypted on the tag, so the tag is reported as not
// registered and without an application area; one the game creates lives in memory for the run and isn't written back.
//
// Command ids follow the public IUser interface layout.
#include <stdio.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"

enum { NFP_STATE_NONE = 0, NFP_STATE_INITIALIZED = 1 };
enum { DEV_INITIALIZED = 0, DEV_SEARCHING = 1, DEV_TAG_FOUND = 2, DEV_TAG_REMOVED = 3, DEV_TAG_MOUNTED = 4 };

// Results (module 115)
#define NFP_RESULT(desc) (0x73u | ((uint32_t)(desc) << 9))
#define RESULT_DEVICE_NOT_FOUND NFP_RESULT(64)  // no tag in range
#define RESULT_WRONG_AREA_SIZE NFP_RESULT(68)
#define RESULT_WRONG_DEVICE_STATE NFP_RESULT(73)
#define RESULT_NOT_REGISTERED NFP_RESULT(120)
#define RESULT_AREA_NOT_INITIALIZED NFP_RESULT(128)
#define RESULT_WRONG_AREA_ID NFP_RESULT(152)
#define RESULT_AREA_EXISTS NFP_RESULT(168)

// The tag dump: NTAG215 pages as read, from page 0
#define TAG_MIN_SIZE 0x208
#define TAG_MAGIC 0x10          // 0xA5
#define TAG_WRITE_COUNTER 0x11  // big-endian
#define TAG_MODEL_INFO 0x54     // character id (big-endian), variant, type, model number (big-endian), series
#define APP_AREA_SIZE 0xD8

typedef struct {
    uint8_t uid[7];  // the 7-byte serial: page 0's first three bytes and page 1 (page 0's last byte is a check byte)
    uint8_t model[8];
    uint16_t write_counter;
} NfpTag;

typedef struct {
    int state, dev_state;
    KEvent *activate, *deactivate;
    bool area_created, area_open;  // (in memory only: see the top)
    uint32_t area_id;
    uint8_t area[APP_AREA_SIZE];
} NfpUser;

static NfpUser g_nfp;  // one IUser at a time is all a game opens

RT_ON_RESET(nfp_reset) {  // (reboot: the events were the last boot's handles)
    memset(&g_nfp, 0, sizeof g_nfp);
}

static void event_signal(KEvent *ev) {
    if (!ev) return;
    pthread_mutex_lock(&g_klock);
    kernel_signal(ev);
    pthread_mutex_unlock(&g_klock);
}

static uint32_t new_event_handle(KEvent **keep) {
    uint32_t w, r;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    if (keep) *keep = ev;
    return r;
}

// The tag in NXRT_AMIIBO, read again at each detection (so a dump replaced between scans is the new one).
static bool tag_load(NfpTag *t) {
    const char *path = ENV("NXRT_AMIIBO");
    if (!path || !*path) return false;
    uint8_t d[TAG_MIN_SIZE];
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(d, 1, sizeof d, f) : 0;
    if (f) fclose(f);
    if (n < sizeof d || d[TAG_MAGIC] != 0xA5 || d[0] != 0x04) {  // (0x04: NXP, the maker of every amiibo's chip)
        LOG("[nfp] NXRT_AMIIBO=%s: not an amiibo dump (%zu bytes read)\n", path, n);
        return false;
    }
    memcpy(t->uid, d, 3);
    memcpy(t->uid + 3, d + 4, 4);
    memcpy(t->model, d + TAG_MODEL_INFO, 8);
    t->write_counter = (uint16_t)(d[TAG_WRITE_COUNTER] << 8 | d[TAG_WRITE_COUNTER + 1]);
    if (!t->model[0] && !t->model[1]) {
        LOG("[nfp] NXRT_AMIIBO=%s: no character id\n", path);
        return false;
    }
    return true;
}

static NfpTag g_tag;

// The output buffer of a Get*Info, zeroed; NULL (and the result set) when the device has no tag on it.
static uint8_t *info_out(IpcReq *req, IpcResp *resp, NfpUser *u, uint64_t size) {
    if (u->dev_state != DEV_TAG_FOUND && u->dev_state != DEV_TAG_MOUNTED) {
        resp->result = RESULT_DEVICE_NOT_FOUND;
        return NULL;
    }
    IpcBuf *b = out_buf(req, 0);
    if (!b || !b->addr || b->size < size) {
        resp->result = RESULT_WRONG_AREA_SIZE;
        return NULL;
    }
    memset((void *)(uintptr_t)b->addr, 0, size);
    return (uint8_t *)(uintptr_t)b->addr;
}

static bool mounted(IpcResp *resp, NfpUser *u) {
    if (u->dev_state == DEV_TAG_MOUNTED) return true;
    resp->result = u->dev_state == DEV_TAG_FOUND ? RESULT_WRONG_DEVICE_STATE : RESULT_DEVICE_NOT_FOUND;
    return false;
}

// CreateApplicationArea / RecreateApplicationArea / SetApplicationArea: the data in the first input buffer
static void area_store(IpcReq *req, IpcResp *resp, NfpUser *u) {
    IpcBuf *b = in_buf(req, 0);
    if (!b || !b->addr || !b->size || b->size > APP_AREA_SIZE) {
        resp->result = RESULT_WRONG_AREA_SIZE;
        return;
    }
    memset(u->area, 0, sizeof u->area);
    memcpy(u->area, (const void *)(uintptr_t)b->addr, b->size);
}

static void nfp_iuser(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    NfpUser *u = &g_nfp;
    switch (req->cmd) {
    case 0:  // Initialize
        u->state = NFP_STATE_INITIALIZED;
        u->dev_state = DEV_INITIALIZED;
        break;
    case 1:  // Finalize
        u->state = NFP_STATE_NONE;
        u->dev_state = DEV_INITIALIZED;
        u->area_open = false;
        break;
    case 2: {  // ListDevices -> one NFC reader (the controller), so the game can search and time out / cancel
        IpcBuf *b = out_buf(req, 0);
        int n = 0;
        if (b && b->addr && b->size >= 8) {
            memset((void *)(uintptr_t)b->addr, 0, 8);  // device handle 0 (player 1 controller)
            n = 1;
        }
        OUT(uint32_t, 0) = (uint32_t)n;
        resp_size(resp, 4);
        break;
    }
    case 3: {  // StartDetection: a tag file is on the reader at once
        u->dev_state = DEV_SEARCHING;
        u->area_open = false;
        NfpTag t;
        if (tag_load(&t)) {
            if (memcmp(t.uid, g_tag.uid, sizeof t.uid)) u->area_created = false;  // (another tag: not its area)
            g_tag = t;
            u->dev_state = DEV_TAG_FOUND;
            LOG("[nfp] amiibo on the reader: character %02x%02x, variant %u, series %u\n", g_tag.model[0],
                g_tag.model[1], g_tag.model[2], g_tag.model[6]);
            event_signal(u->activate);
        }
        break;
    }
    case 4:  // StopDetection
        if (u->dev_state == DEV_TAG_FOUND || u->dev_state == DEV_TAG_MOUNTED) event_signal(u->deactivate);
        u->dev_state = DEV_INITIALIZED;
        u->area_open = false;
        break;
    case 5:  // Mount
        if (u->dev_state != DEV_TAG_FOUND) {
            resp->result = u->dev_state == DEV_TAG_MOUNTED ? RESULT_WRONG_DEVICE_STATE : RESULT_DEVICE_NOT_FOUND;
            break;
        }
        u->dev_state = DEV_TAG_MOUNTED;
        break;
    case 6:  // Unmount
        if (!mounted(resp, u)) break;
        u->dev_state = DEV_TAG_FOUND;
        u->area_open = false;
        break;
    case 7:  // OpenApplicationArea(handle, access_id)
        if (!mounted(resp, u)) break;
        if (!u->area_created)
            resp->result = RESULT_AREA_NOT_INITIALIZED;
        else if (IN(uint32_t, 8) != u->area_id)
            resp->result = RESULT_WRONG_AREA_ID;
        else
            u->area_open = true;
        break;
    case 8: {  // GetApplicationArea -> the area, its size
        if (!mounted(resp, u)) break;
        if (!u->area_open) {
            resp->result = RESULT_AREA_NOT_INITIALIZED;
            break;
        }
        IpcBuf *b = out_buf(req, 0);
        uint32_t n = b && b->addr ? (uint32_t)(b->size < APP_AREA_SIZE ? b->size : APP_AREA_SIZE) : 0;
        if (n) memcpy((void *)(uintptr_t)b->addr, u->area, n);
        OUT(uint32_t, 0) = n;
        resp_size(resp, 4);
        break;
    }
    case 9:  // SetApplicationArea(handle, data)
        if (!mounted(resp, u)) break;
        if (!u->area_open) {
            resp->result = RESULT_AREA_NOT_INITIALIZED;
            break;
        }
        area_store(req, resp, u);
        break;
    case 10:
    case 11:  // Flush, Restore (nothing to write back: see the top)
        mounted(resp, u);
        break;
    case 12:
    case 24:  // CreateApplicationArea / RecreateApplicationArea(handle, access_id, data)
        if (!mounted(resp, u)) break;
        if (req->cmd == 12 && u->area_created) {
            resp->result = RESULT_AREA_EXISTS;
            break;
        }
        area_store(req, resp, u);
        if (resp->result) break;
        u->area_created = true;
        u->area_id = IN(uint32_t, 8);
        break;
    case 13: {  // GetTagInfo: uuid[10], its length, then the protocol and tag type
        uint8_t *o = info_out(req, resp, u, 0x58);
        if (!o) break;
        memcpy(o, g_tag.uid, 7);
        o[10] = 7;
        *(uint32_t *)(o + 0x20) = 1;  // NFC-A
        *(uint32_t *)(o + 0x24) = 2;  // type 2 tag
        break;
    }
    case 14:  // GetRegisterInfo: the owner's Mii and nickname are in the tag's encrypted part
        if (info_out(req, resp, u, 0x100)) resp->result = RESULT_NOT_REGISTERED;
        break;
    case 15: {  // GetCommonInfo: last write date (encrypted: left 0), write counter, version, application area size
        uint8_t *o = info_out(req, resp, u, 0x40);
        if (!o) break;
        *(uint16_t *)(o + 4) = g_tag.write_counter;
        *(uint32_t *)(o + 8) = APP_AREA_SIZE;
        break;
    }
    case 16: {  // GetModelInfo: character id (as on the tag) and variant, series, model number, type
        uint8_t *o = info_out(req, resp, u, 0x40);
        if (!o) break;
        memcpy(o, g_tag.model, 3);
        o[3] = g_tag.model[6];
        *(uint16_t *)(o + 4) = (uint16_t)(g_tag.model[4] << 8 | g_tag.model[5]);
        o[6] = g_tag.model[3];
        break;
    }
    case 17:  // AttachActivateEvent (signalled at once if a tag is already on the reader)
        resp->copy_handles[resp->ncopy++] = new_event_handle(&u->activate);
        if (u->dev_state == DEV_TAG_FOUND || u->dev_state == DEV_TAG_MOUNTED) event_signal(u->activate);
        break;
    case 18:  // AttachDeactivateEvent
        resp->copy_handles[resp->ncopy++] = new_event_handle(&u->deactivate);
        break;
    case 23:  // AttachAvailabilityChangeEvent (never signalled: NFC stays available)
        resp->copy_handles[resp->ncopy++] = new_event_handle(NULL);
        break;
    case 19:  // GetState
        OUT(uint32_t, 0) = (uint32_t)u->state;
        resp_size(resp, 4);
        break;
    case 20:  // GetDeviceState
        OUT(uint32_t, 0) = (uint32_t)u->dev_state;
        resp_size(resp, 4);
        break;
    case 21:  // GetNpadId
        OUT(uint32_t, 0) = 0;  // player 1
        resp_size(resp, 4);
        break;
    case 22:  // GetApplicationAreaSize
        OUT(uint32_t, 0) = APP_AREA_SIZE;
        resp_size(resp, 4);
        break;
    default:
        LOG("[nfp] IUser cmd %u (ok)\n", req->cmd);
        resp_size(resp, 0x10);
    }
    if (req->cmd != 19 && req->cmd != 20) LOG("[nfp] IUser cmd %u -> %x\n", req->cmd, resp->result);
}

SERVICE("nfp:user", nfp_user) {
    (void)s;
    if (req->cmd == 0) {  // CreateUserInterface
        ipc_return_object(resp, service_new("nfp:IUser", nfp_iuser, NULL));
        return;
    }
    LOG("[nfp] IUserManager cmd %u (ok)\n", req->cmd);
}
