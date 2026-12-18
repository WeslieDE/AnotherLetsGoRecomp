// Network services of a console that is offline (issue #1, from the second patch there): nifm (no internet), ssl.
// (bsd:u and ldn:u were here too: now runtime/services/bsd.c and ldn.c, local wireless over the LAN.) Before, sm handed the game a logging stub for them,
// which answers without the objects the game asks for (CreateGeneralService, CreateRequest...): the game used a null
// session and closed when opening local wireless, Mystery Gift or internet co-op. Now those screens open and wait;
// local wireless and the GO Park settings leave with B, the Mystery Gift / internet screens keep their spinner (the
// game polls RecvFrom with no timeout and no cancel there: nothing to download without Nintendo's servers).
// Command shapes as in switchbrew (nn::nifm IGeneralService / IRequest, nn::ldn, bsd).
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "../nex.h"
#include "../settings.h"

// An event the game can wait on, signalled already: nothing will ever happen, so a wait on it ends at once.
static uint32_t signalled_event(void) {
    uint32_t w, r;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    pthread_mutex_lock(&g_klock);
    kernel_signal(ev);
    pthread_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ nifm:u
static void nifm_request(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    // GetRequestState: online on (runtime/online.c): accepted (3), else free (1: done, not accepted)
    case 0: OUT(uint32_t, 0) = g_settings.online ? 3 : 1; resp_size(resp, 4); break;
    case 1: {  // GetResult: online: ok, else no internet connection (2110-0300); LARECOMP_NIFM_ERROR=<result> for experiments
        const char *e = getenv("LARECOMP_NIFM_ERROR");
        resp->result = e && *e ? (uint32_t)strtoul(e, NULL, 0) : g_settings.online ? 0 : MAKE_RESULT(110, 300);
        break;
    }
    case 2:  // GetSystemEventReadableHandles: two events
        resp->copy_handles[resp->ncopy++] = signalled_event();
        resp->copy_handles[resp->ncopy++] = signalled_event();
        break;
    case 4: break;  // Submit: done at once (GetRequestState)
    default: LOG("[nifm] IRequest cmd %u (ok)\n", req->cmd);
    }
}

static void nifm_general(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1: memset(resp->data, 0, 4); resp_size(resp, 4); break;                               // GetClientId
    case 4: ipc_return_object(resp, service_new("IRequest", nifm_request, NULL)); break;      // CreateRequest
    case 18:  // GetInternetConnectionStatus {u8 type (1 wifi), u8 wifi strength, u8 state (4 connected)}
        memset(resp->data, 0, 4);
        if (g_settings.online) resp->data[0] = 1, resp->data[1] = 3, resp->data[2] = 4;
        resp_size(resp, 4);
        break;
    case 12:  // GetCurrentIpAddress: online play's own (services/nexnet.c)
        OUT(uint32_t, 0) = g_settings.online ? nexnet_own_ip() : 0;
        resp_size(resp, 4);
        break;
    case 21:  // IsAnyInternetRequestAccepted(ClientId): online on
        OUT(uint8_t, 0) = g_settings.online;
        resp_size(resp, 1);
        break;
    default: LOG("[nifm] IGeneralService cmd %u (ok)\n", req->cmd);
    }
}

SERVICE("nifm:u", nifm_u) {
    (void)s;
    if (req->cmd == 5) ipc_return_object(resp, service_new("IGeneralService", nifm_general, NULL));  // CreateGeneralService
    else LOG("[nifm] nifm:u cmd %u (ok)\n", req->cmd);
}

// ssl, nsd:u, sfdnsres: services/nexnet.c (online play)
// bsd:u and ldn:u: runtime/services/bsd.c and ldn.c (local wireless over the LAN)
