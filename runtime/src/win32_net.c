/*
 * Native cross-platform multiplayer HLE for Dungeon Keeper 2:
 *   - weanetr.dll (MLDPlay): LAN UDP auto-discovery + Direct TCP/IP (star topology)
 *   - WSOCK32.dll: local hostname / LAN IPv4 resolution for the multiplayer UI
 *
 * Threading model:
 *   - A background POSIX/Win32 I/O thread handles TCP accept/recv/routing and UDP
 *     discovery responses without ever touching CpuState.
 *   - Incoming messages are pushed to a mutex-protected FIFO queue and drained onto
 *     the single-threaded CpuState via win32_net_pump() on the main thread.
 */

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET dk2_sock_t;
#define DK2_INVALID_SOCK INVALID_SOCKET
#define dk2_close_sock closesocket
#define dk2_poll WSAPoll
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
typedef int dk2_sock_t;
#define DK2_INVALID_SOCK (-1)
#define dk2_close_sock close
#define dk2_poll poll
#endif

#include "win32_hle.h"
#include "recomp_log.h"

#include <SDL.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

/* -------------------------------------------------------------------------- */
/* Constants & Binary-Exact MLDPlay Structs                                   */
/* -------------------------------------------------------------------------- */

#define MLDPLAY_CONNECTING       0x00000001u
#define MLDPLAY_OK               0x00000002u
#define MLDPLAY_SESSIONLOST      0x00000004u
#define MLDPLAY_BUSY             0x00000008u
#define MLDPLAY_BUFFERTOOSMALL   0x00000010u
#define MLDPLAY_ERROR            0x00000020u
#define MLDPLAY_INVALIDPLAYER    0x00000040u
#define MLDPLAY_ACCESSDENIED     0x00000400u
#define MLDPLAY_NOTHOST          0x00080000u
#define MLDPLAY_INVALIDPARAMS    0x00100000u

#define MLDPLAY_MSG_PLAYER_JOIN  1u
#define MLDPLAY_MSG_PLAYER_LEFT  2u
#define MLDPLAY_MSG_DATA         4u
#define MLDPLAY_MSG_GUARANTEED   5u
#define MLDPLAY_MSG_CHAT         6u
#define MLDPLAY_MSG_HOST_MIGRATE 10u
#define MLDPLAY_MSG_SESSION_LOST 12u

#define MLDPLAY_TARGET_ALL       0xFFFFu
#define MLDPLAY_TARGET_ALL2      0xFFFCu
#define MLDPLAY_TARGET_HOST      0xFFFEu

#define MLDPLAY_MAX_PLAYERS      8u
#define MLDPLAY_DEFAULT_PORT     7575u
#define NET_MAX_PAYLOAD          (256u * 1024u)
#define NET_SCRATCH_SIZE         (260u * 1024u)
#define NET_MAX_DISCOVERED       32
#define NET_MAX_INBOUND_EVENTS   256
#define NET_MAX_PENDING_ACKS     64

/* Exact GUID bytes verified from DKII.EXE and WEANETR.dll */
static const uint8_t GUID_BFAID_INET[16] = {
    0x40, 0x5c, 0x89, 0xb1, 0x8a, 0x20, 0xd1, 0x11,
    0xb4, 0xdf, 0x00, 0xa0, 0xc9, 0x28, 0x19, 0x4c
};
static const uint8_t GUID_BFAID_MODEM[16] = {
    0xe2, 0xc7, 0x95, 0xda, 0xd7, 0x45, 0xd2, 0x11,
    0xb4, 0xdf, 0x00, 0xa0, 0xc9, 0x28, 0x19, 0x4c
};
static const uint8_t GUID_BFSPGUID_TCPIP[16] = {
    0x41, 0x5c, 0x89, 0xb1, 0x8a, 0x20, 0xd1, 0x11,
    0xb4, 0xdf, 0x00, 0xa0, 0xc9, 0x28, 0x19, 0x4c
};
static const uint8_t GUID_LAN_SP[16] = {
    0x45, 0x5c, 0x89, 0xb1, 0x8a, 0x20, 0xd1, 0x11,
    0xb4, 0xdf, 0x00, 0xa0, 0xc9, 0x28, 0x19, 0x4c
};
static const uint8_t GUID_DPAID_SERVICEPROVIDER[16] = {
    0xc0, 0x16, 0xd9, 0x07, 0xaf, 0xe0, 0xcf, 0x11,
    0x9c, 0x4e, 0x00, 0xa0, 0xc9, 0x05, 0x42, 0x5e
};
static const uint8_t GUID_DPAID_INET[16] = {
    0xa0, 0x32, 0x32, 0xe6, 0xbf, 0x9d, 0xd0, 0x11,
    0x9c, 0xc1, 0x00, 0xa0, 0xc9, 0x05, 0x42, 0x5e
};
static const uint8_t GUID_DPAID_INETW[16] = {
    0xa0, 0x4d, 0xa5, 0xc4, 0xaf, 0xe0, 0xcf, 0x11,
    0x9c, 0x4e, 0x00, 0xa0, 0xc9, 0x05, 0x42, 0x5e
};

#pragma pack(push, 1)
typedef struct {
    uint32_t dwVersion;           /* +0x00: (major << 16) | minor from CreateSession creds+0x04 */
    uint8_t  guidInstance[16];    /* +0x04 */
    uint8_t  guidApplication[16]; /* +0x14 */
    uint32_t dwMaxPlayers;        /* +0x24 */
    uint32_t dwCurrentPlayers;    /* +0x28 */
    uint32_t dwUnknown2C;         /* +0x2C */
    uint32_t dwUnknown30;         /* +0x30 */
    uint32_t dwUnknown34;         /* +0x34 */
    uint32_t dwUnknown38;         /* +0x38 */
    uint32_t dwFlags;             /* +0x3C */
    uint32_t dwUser1;             /* +0x40 */
    uint32_t dwUser2;             /* +0x44 */
    uint32_t dwUser3;             /* +0x48 */
    uint32_t dwUser4;             /* +0x4C */
    uint32_t dwUnknown50;         /* +0x50 */
    uint32_t dwUnknown54;         /* +0x54 */
    uint32_t dwUnknown58;         /* +0x58 */
    uint32_t dwUnknown5C;         /* +0x5C */
    uint32_t dwUnknown60;         /* +0x60 */
    uint16_t wszSessionName[32];  /* +0x64..+0xA3 */
} MldSessionDesc;

typedef struct {
    uint8_t  flags;               /* +0x00: 0x01=active, 0x10=host */
    uint32_t unknown_01;          /* +0x01 */
    uint8_t  slot_id;             /* +0x05: 0..7 */
    uint16_t name[16];            /* +0x06..+0x25: UTF-16LE */
    uint32_t dpid;                /* +0x26..+0x29: unique ID */
} MldPlayerInfo;

typedef struct {
    uint32_t magic;               /* 'DK2A' */
    uint8_t  sp_guid[16];
    uint16_t port;
    uint16_t flags;
    char     host[128];
} NetAddressBlob;

/* Wire protocol structures */
#define UDP_MAGIC 0x324B444Eu /* "NDK2" */
#define TCP_MAGIC 0x324B4454u /* "TDK2" */

enum {
    UDP_DISCOVER_REQ = 1,
    UDP_DISCOVER_RSP = 2
};

enum {
    PKT_QUERY_SESSION     = 1,
    PKT_QUERY_SESSION_RSP = 2,
    PKT_JOIN_REQ          = 3,
    PKT_JOIN_RSP          = 4,
    PKT_PLAYER_JOINED     = 5,
    PKT_PLAYER_LEFT       = 6,
    PKT_SESSION_DESC      = 7,
    PKT_DATA              = 8,
    PKT_DATA_GUARANTEED   = 9,
    PKT_GUARANTEED_ACK    = 10,
    PKT_CHAT              = 11,
    PKT_KICK              = 12,
    PKT_LEAVE             = 13
};

typedef struct {
    uint32_t magic;
    uint8_t  type;
    uint8_t  pad[3];
    uint8_t  app_guid[16];
} UdpDiscoverReq;

typedef struct {
    uint32_t       magic;
    uint8_t        type;
    uint8_t        pad;
    uint16_t       tcp_port;
    MldSessionDesc desc;
} UdpDiscoverRsp;

typedef struct {
    uint32_t magic;
    uint8_t  pkt_type;
    uint8_t  src_slot;
    uint16_t dst_slot;
    uint32_t payload_len;
} NetFrameHdr;

typedef struct {
    uint8_t  app_guid[16];
    uint16_t player_name[16];
    uint32_t version;
} PktJoinReq;

typedef struct {
    uint32_t       status;
    uint32_t       assigned_slot;
    uint32_t       assigned_dpid;
    MldSessionDesc desc;
    MldPlayerInfo  players[MLDPLAY_MAX_PLAYERS];
} PktJoinRsp;

typedef struct {
    uint32_t slot_id;
    uint32_t dpid;
} PktPlayerLeft;

typedef struct {
    uint32_t msg_id;
    uint32_t orig_sender_slot;
} PktGuaranteedAck;
#pragma pack(pop)

_Static_assert(sizeof(MldSessionDesc) == 0xA4, "MldSessionDesc must be 164 bytes");
_Static_assert(sizeof(MldPlayerInfo)  == 0x2A, "MldPlayerInfo must be 42 bytes");

/* -------------------------------------------------------------------------- */
/* Runtime State                                                              */
/* -------------------------------------------------------------------------- */

typedef struct {
    bool           used;
    MldSessionDesc desc;
    uint32_t       host_ip_be;
    uint16_t       tcp_port;
    uint32_t       last_seen_ms;
} DiscoveredSession;

typedef struct {
    uint32_t player_id;
    uint32_t msg_type;
    uint32_t data_size;
    bool     is_delivery_ack;
    uint32_t ack_msg_id;
    uint32_t ack_status; /* 1 = delivered OK, 3 = failed */
    uint8_t *data;
} InboundEvent;

typedef struct {
    bool     used;
    uint32_t msg_id;
    uint8_t  pending_mask; /* bit i = waiting for ACK from slot i */
    uint32_t sent_ms;
} PendingGuaranteedAck;

typedef struct {
    dk2_sock_t sock;
    uint8_t   *rx_buf;
    uint32_t   rx_len;
    uint32_t   rx_cap;
    bool       is_probing; /* newly accepted before JOIN_REQ / QUERY_SESSION */
} PeerConn;

static pthread_mutex_t g_net_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool            g_sock_inited = false;
static bool            g_net_started = false;
static bool            g_net_pumping = false;

/* Guest callback & memory pointers */
static uint32_t g_mldplay_cb_va    = 0;
static uint32_t g_user_ctx_va      = 0;
static uint32_t g_scratch_va       = 0;
static uint32_t g_enum_scratch_va  = 0;
static uint32_t g_game_net_mgr_va  = 0;
static uint32_t g_svc0_va          = 0;
static uint32_t g_svc1_va         = 0;
static uint32_t g_guid_inet_va    = 0;
static uint32_t g_guid_modem_va   = 0;
static uint32_t g_wsock_hostent_va = 0;
static uint32_t g_wsock_ntoa_va    = 0;

/* Connection config from SetupConnection */
static uint8_t  g_app_guid[16];
static char     g_target_host[128];
static uint16_t g_target_port     = MLDPLAY_DEFAULT_PORT;

/* Session state */
static bool           g_in_session        = false;
static bool           g_is_host           = false;
static bool           g_allow_new_players = true;
static uint32_t       g_local_slot        = 0;
static uint32_t       g_next_dpid         = 1001;
static uint32_t       g_next_msg_id       = 1;
static MldSessionDesc g_session_desc;
static MldPlayerInfo  g_players[MLDPLAY_MAX_PLAYERS];

/* Discovery state */
static dk2_sock_t        g_disc_sock = DK2_INVALID_SOCK;
static DiscoveredSession g_discovered[NET_MAX_DISCOVERED];
static uint32_t          g_last_tcp_probe_ms = 0;

/* Active sockets & I/O thread */
static dk2_sock_t g_listen_sock   = DK2_INVALID_SOCK;
static dk2_sock_t g_host_udp_sock = DK2_INVALID_SOCK;
static PeerConn   g_host_conn     = { DK2_INVALID_SOCK, NULL, 0, 0, false };
static PeerConn   g_client_conns[MLDPLAY_MAX_PLAYERS];
static PeerConn   g_pending_conns[8]; /* accepted sockets awaiting JOIN_REQ or QUERY_SESSION */

static pthread_t     g_io_thread;
static bool          g_io_running = false;
static volatile bool g_io_stop    = false;

/* Thread-safe inbound event queue (drained on main thread in win32_net_pump) */
static InboundEvent         g_in_q[NET_MAX_INBOUND_EVENTS];
static uint32_t             g_in_head = 0;
static uint32_t             g_in_tail = 0;
static volatile uint32_t    g_in_count = 0;
static PendingGuaranteedAck g_pending_acks[NET_MAX_PENDING_ACKS];

/* -------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* -------------------------------------------------------------------------- */

static inline uint32_t stdcall_arg(const CpuState *c, uint32_t idx) {
    return mem_r32(c, c->esp + 4u + idx * 4u);
}

static inline void stdcall_ret(CpuState *c, uint32_t nargs, uint32_t retval) {
    c->eip = cpu_pop32(c);
    c->esp += nargs * 4u;
    c->eax = retval;
}

static uint32_t net_now_ms(void) {
    return (uint32_t)SDL_GetTicks();
}

static uint16_t net_default_port(void) {
    const char *env = getenv("DK2_NET_PORT");
    if (env && env[0]) {
        int p = atoi(env);
        if (p > 0 && p <= 65535) return (uint16_t)p;
    }
    return MLDPLAY_DEFAULT_PORT;
}

static void net_ensure_sock_init(void) {
    if (g_sock_inited) return;
    g_sock_inited = true;
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    for (int i = 0; i < (int)MLDPLAY_MAX_PLAYERS; i++) {
        g_client_conns[i].sock = DK2_INVALID_SOCK;
    }
    for (int i = 0; i < 8; i++) {
        g_pending_conns[i].sock = DK2_INVALID_SOCK;
    }
}

static void sock_set_nonblock(dk2_sock_t s, bool nb) {
#ifdef _WIN32
    u_long mode = nb ? 1ul : 0ul;
    ioctlsocket(s, FIONBIO, &mode);
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(s, F_SETFL, nb ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
    }
#endif
}

static void sock_set_nodelay(dk2_sock_t s) {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
#ifdef SO_NOSIGPIPE
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&one, sizeof(one));
#endif
}

static bool sock_would_block(void) {
#ifdef _WIN32
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
#else
    return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS;
#endif
}

static void peer_close(PeerConn *p) {
    if (p->sock != DK2_INVALID_SOCK) {
        dk2_close_sock(p->sock);
        p->sock = DK2_INVALID_SOCK;
    }
    free(p->rx_buf);
    p->rx_buf = NULL;
    p->rx_len = 0;
    p->rx_cap = 0;
    p->is_probing = false;
}

static bool sock_send_all(dk2_sock_t s, const void *buf, size_t len) {
    if (s == DK2_INVALID_SOCK) return false;
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    int retries = 0;
    while (sent < len) {
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags |= MSG_NOSIGNAL;
#endif
        int n = (int)send(s, (const char *)(p + sent), (int)(len - sent), flags);
        if (n > 0) {
            sent += (size_t)n;
            retries = 0;
        } else if (n < 0 && sock_would_block() && retries < 200) {
            struct pollfd pfd;
            pfd.fd = s;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            dk2_poll(&pfd, 1, 10);
            retries++;
        } else {
            return false;
        }
    }
    return true;
}

static bool send_frame(dk2_sock_t s, uint8_t pkt_type, uint8_t src_slot,
                       uint16_t dst_slot, const void *payload, uint32_t payload_len) {
    if (s == DK2_INVALID_SOCK) return false;
    NetFrameHdr hdr;
    hdr.magic       = TCP_MAGIC;
    hdr.pkt_type    = pkt_type;
    hdr.src_slot    = src_slot;
    hdr.dst_slot    = dst_slot;
    hdr.payload_len = payload_len;
    if (!sock_send_all(s, &hdr, sizeof(hdr))) return false;
    if (payload_len > 0 && payload) {
        if (!sock_send_all(s, payload, payload_len)) return false;
    }
    return true;
}

static bool recv_exact(dk2_sock_t s, void *buf, size_t len, int timeout_ms) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    uint32_t start = net_now_ms();
    while (got < len) {
        int rem = timeout_ms - (int)(net_now_ms() - start);
        if (rem <= 0) return false;
        struct pollfd pfd;
        pfd.fd = s;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int r = dk2_poll(&pfd, 1, rem);
        if (r <= 0) return false;
        int n = (int)recv(s, (char *)(p + got), (int)(len - got), 0);
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}

static void utf16_copy_guest(const CpuState *c, uint32_t va, uint16_t *dst, size_t max_chars) {
    memset(dst, 0, max_chars * sizeof(uint16_t));
    if (!va || va >= c->mem_size || max_chars == 0) return;
    size_t i = 0;
    for (; i + 1 < max_chars && va + (uint32_t)(i * 2u) + 2u <= c->mem_size; i++) {
        uint16_t ch = mem_r16(c, va + (uint32_t)(i * 2u));
        dst[i] = ch;
        if (ch == 0) break;
    }
    dst[max_chars - 1] = 0;
}

static void utf16_to_utf8(const uint16_t *src, size_t max_wchars, char *dst, size_t dst_cap) {
    size_t o = 0;
    for (size_t i = 0; i < max_wchars && src[i] != 0 && o + 1 < dst_cap; i++) {
        uint16_t ch = src[i];
        dst[o++] = (ch < 128u) ? (char)ch : '?';
    }
    if (dst_cap > 0) dst[o] = '\0';
}

static void ascii_to_utf16_guest(CpuState *c, uint32_t dst_va, const char *s) {
    size_t i = 0;
    for (; s[i]; i++) {
        mem_w16(c, dst_va + (uint32_t)(i * 2u), (uint16_t)(unsigned char)s[i]);
    }
    mem_w16(c, dst_va + (uint32_t)(i * 2u), 0);
}

static bool resolve_ipv4(const char *host, uint32_t *out_ip_be) {
    if (!host || !host[0]) return false;
    struct in_addr ina;
    if (inet_pton(AF_INET, host, &ina) == 1) {
        *out_ip_be = ina.s_addr;
        return true;
    }
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) == 0 && res) {
        struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
        *out_ip_be = sin->sin_addr.s_addr;
        freeaddrinfo(res);
        return true;
    }
    return false;
}

static uint32_t get_best_local_ipv4_be(void) {
    uint32_t best = htonl(INADDR_LOOPBACK);
#ifndef _WIN32
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) == 0) {
        for (struct ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
            struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
            if (sin->sin_addr.s_addr != 0) {
                best = sin->sin_addr.s_addr;
                break;
            }
        }
        freeifaddrs(ifaddr);
    }
#else
    char hname[256];
    if (gethostname(hname, sizeof(hname)) == 0) {
        uint32_t ip = 0;
        if (resolve_ipv4(hname, &ip) && ip != htonl(INADDR_LOOPBACK)) {
            best = ip;
        }
    }
#endif
    return best;
}

static dk2_sock_t tcp_connect_timeout(uint32_t ip_be, uint16_t port, int timeout_ms) {
    dk2_sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == DK2_INVALID_SOCK) return DK2_INVALID_SOCK;
    sock_set_nonblock(s, true);
    sock_set_nodelay(s);

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = ip_be;
    sin.sin_port = htons(port);

    int rc = connect(s, (struct sockaddr *)&sin, sizeof(sin));
    if (rc < 0) {
        if (!sock_would_block()) {
            dk2_close_sock(s);
            return DK2_INVALID_SOCK;
        }
        struct pollfd pfd;
        pfd.fd = s;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        if (dk2_poll(&pfd, 1, timeout_ms) <= 0) {
            dk2_close_sock(s);
            return DK2_INVALID_SOCK;
        }
        int err = 0;
        socklen_t elen = sizeof(err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &elen) != 0 || err != 0) {
            dk2_close_sock(s);
            return DK2_INVALID_SOCK;
        }
    }
    return s;
}

static void recount_players_locked(void) {
    uint32_t cnt = 0;
    for (uint32_t i = 0; i < MLDPLAY_MAX_PLAYERS; i++) {
        if (g_players[i].flags & 0x0Fu) cnt++;
    }
    g_session_desc.dwCurrentPlayers = cnt;
}

/* -------------------------------------------------------------------------- */
/* Inbound Guest Event Queue (called with g_net_mutex held)                   */
/* -------------------------------------------------------------------------- */

static void enqueue_event_locked(uint32_t player_id, uint32_t msg_type,
                                 const void *data, uint32_t data_size,
                                 bool is_ack, uint32_t ack_msg_id, uint32_t ack_status) {
    if (g_in_count >= NET_MAX_INBOUND_EVENTS) {
        LOG_WARN("win32-net", "Inbound event queue full, dropping msg_type=%u", msg_type);
        return;
    }
    InboundEvent *ev = &g_in_q[g_in_tail];
    memset(ev, 0, sizeof(*ev));
    ev->player_id       = player_id;
    ev->msg_type        = msg_type;
    ev->data_size       = data_size;
    ev->is_delivery_ack = is_ack;
    ev->ack_msg_id      = ack_msg_id;
    ev->ack_status      = ack_status;
    if (data && data_size > 0) {
        ev->data = (uint8_t *)malloc(data_size);
        if (!ev->data) return;
        memcpy(ev->data, data, data_size);
    }
    g_in_tail = (g_in_tail + 1u) % NET_MAX_INBOUND_EVENTS;
    g_in_count++;
}

static void enqueue_guaranteed_rx_locked(uint32_t src_slot, uint32_t msg_id,
                                         const uint8_t *payload, uint32_t payload_len) {
    uint32_t total = payload_len + 12u;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return;
    memcpy(buf + 0, &msg_id, 4);
    uint32_t one = 1u;
    uint32_t zero = 0u;
    memcpy(buf + 4, &one, 4);
    memcpy(buf + 8, &zero, 4);
    if (payload_len > 0 && payload) memcpy(buf + 12, payload, payload_len);

    if (g_in_count >= NET_MAX_INBOUND_EVENTS) {
        free(buf);
        return;
    }
    InboundEvent *ev = &g_in_q[g_in_tail];
    memset(ev, 0, sizeof(*ev));
    ev->player_id = src_slot;
    ev->msg_type  = MLDPLAY_MSG_GUARANTEED;
    ev->data_size = total;
    ev->data      = buf;
    g_in_tail = (g_in_tail + 1u) % NET_MAX_INBOUND_EVENTS;
    g_in_count++;
}

static void register_pending_ack_locked(uint32_t msg_id, uint8_t mask) {
    if (mask == 0) {
        enqueue_event_locked(g_local_slot, MLDPLAY_MSG_GUARANTEED, NULL, 12u, true, msg_id, 1u);
        return;
    }
    for (int i = 0; i < NET_MAX_PENDING_ACKS; i++) {
        if (!g_pending_acks[i].used) {
            g_pending_acks[i].used = true;
            g_pending_acks[i].msg_id = msg_id;
            g_pending_acks[i].pending_mask = mask;
            g_pending_acks[i].sent_ms = net_now_ms();
            return;
        }
    }
    /* Fallback if table is full: notify immediately */
    enqueue_event_locked(g_local_slot, MLDPLAY_MSG_GUARANTEED, NULL, 12u, true, msg_id, 1u);
}

static void complete_pending_ack_bit_locked(uint32_t msg_id, uint32_t from_slot) {
    if (from_slot >= MLDPLAY_MAX_PLAYERS) return;
    uint8_t bit = (uint8_t)(1u << from_slot);
    for (int i = 0; i < NET_MAX_PENDING_ACKS; i++) {
        if (g_pending_acks[i].used && g_pending_acks[i].msg_id == msg_id) {
            g_pending_acks[i].pending_mask &= (uint8_t)~bit;
            if (g_pending_acks[i].pending_mask == 0) {
                g_pending_acks[i].used = false;
                enqueue_event_locked(g_local_slot, MLDPLAY_MSG_GUARANTEED, NULL, 12u, true, msg_id, 1u);
            }
            return;
        }
    }
}

static void clear_pending_acks_for_slot_locked(uint32_t slot) {
    if (slot >= MLDPLAY_MAX_PLAYERS) return;
    uint8_t bit = (uint8_t)(1u << slot);
    for (int i = 0; i < NET_MAX_PENDING_ACKS; i++) {
        if (g_pending_acks[i].used && (g_pending_acks[i].pending_mask & bit)) {
            g_pending_acks[i].pending_mask &= (uint8_t)~bit;
            if (g_pending_acks[i].pending_mask == 0) {
                uint32_t mid = g_pending_acks[i].msg_id;
                g_pending_acks[i].used = false;
                enqueue_event_locked(g_local_slot, MLDPLAY_MSG_GUARANTEED, NULL, 12u, true, mid, 1u);
            }
        }
    }
}

static void flush_stale_pending_acks_locked(void) {
    uint32_t now = net_now_ms();
    for (int i = 0; i < NET_MAX_PENDING_ACKS; i++) {
        if (g_pending_acks[i].used && (now - g_pending_acks[i].sent_ms) > 3000u) {
            uint32_t mid = g_pending_acks[i].msg_id;
            g_pending_acks[i].used = false;
            enqueue_event_locked(g_local_slot, MLDPLAY_MSG_GUARANTEED, NULL, 12u, true, mid, 1u);
        }
    }
}

static void clear_inbound_queue_locked(void) {
    while (g_in_count > 0) {
        free(g_in_q[g_in_head].data);
        g_in_q[g_in_head].data = NULL;
        g_in_head = (g_in_head + 1u) % NET_MAX_INBOUND_EVENTS;
        g_in_count--;
    }
    memset(g_pending_acks, 0, sizeof(g_pending_acks));
}

/* -------------------------------------------------------------------------- */
/* Host & Client Frame Processing (called with g_net_mutex held)              */
/* -------------------------------------------------------------------------- */

static void host_drop_client_locked(uint32_t slot) {
    if (slot == 0 || slot >= MLDPLAY_MAX_PLAYERS) return;
    peer_close(&g_client_conns[slot]);
    if (!(g_players[slot].flags & 0x0Fu)) return;

    uint32_t dpid = g_players[slot].dpid;
    char pname[32];
    utf16_to_utf8(g_players[slot].name, 16, pname, sizeof(pname));
    LOG_INFO("win32-net", "Host: player slot %u ('%s', dpid=%u) left", slot, pname, dpid);

    memset(&g_players[slot], 0, sizeof(g_players[slot]));
    recount_players_locked();
    clear_pending_acks_for_slot_locked(slot);

    PktPlayerLeft pl;
    pl.slot_id = slot;
    pl.dpid    = dpid;
    for (uint32_t i = 1; i < MLDPLAY_MAX_PLAYERS; i++) {
        if (g_client_conns[i].sock != DK2_INVALID_SOCK) {
            send_frame(g_client_conns[i].sock, PKT_PLAYER_LEFT, 0, (uint16_t)i, &pl, sizeof(pl));
        }
    }
    enqueue_event_locked(MLDPLAY_TARGET_HOST, MLDPLAY_MSG_PLAYER_LEFT, &dpid, 4u, false, 0, 0);
}

static void host_handle_pending_frame_locked(int pidx, const NetFrameHdr *hdr, const uint8_t *payload) {
    PeerConn *pc = &g_pending_conns[pidx];
    if (hdr->pkt_type == PKT_QUERY_SESSION) {
        if (g_allow_new_players) {
            send_frame(pc->sock, PKT_QUERY_SESSION_RSP, 0, 0xFF, &g_session_desc, sizeof(g_session_desc));
        }
        peer_close(pc);
        return;
    }
    if (hdr->pkt_type == PKT_JOIN_REQ && hdr->payload_len >= sizeof(PktJoinReq)) {
        PktJoinReq req;
        memcpy(&req, payload, sizeof(req));

        PktJoinRsp rsp;
        memset(&rsp, 0, sizeof(rsp));
        uint32_t max_p = g_session_desc.dwMaxPlayers;
        if (max_p == 0 || max_p > MLDPLAY_MAX_PLAYERS) max_p = MLDPLAY_MAX_PLAYERS;

        int free_slot = -1;
        if (g_allow_new_players) {
            for (uint32_t s = 1; s < max_p; s++) {
                if ((g_players[s].flags & 0x0Fu) == 0 && g_client_conns[s].sock == DK2_INVALID_SOCK) {
                    free_slot = (int)s;
                    break;
                }
            }
        }
        if (free_slot < 0) {
            rsp.status = MLDPLAY_ACCESSDENIED;
            send_frame(pc->sock, PKT_JOIN_RSP, 0, 0xFF, &rsp, sizeof(rsp));
            peer_close(pc);
            return;
        }

        uint32_t s = (uint32_t)free_slot;
        uint32_t dpid = ++g_next_dpid;
        memset(&g_players[s], 0, sizeof(g_players[s]));
        g_players[s].flags   = 0x01u; /* active client */
        g_players[s].slot_id = (uint8_t)s;
        memcpy(g_players[s].name, req.player_name, sizeof(g_players[s].name));
        g_players[s].name[15] = 0;
        g_players[s].dpid    = dpid;
        recount_players_locked();

        /* Move connection from pending pool to active client slot */
        g_client_conns[s] = *pc;
        g_client_conns[s].is_probing = false;
        memset(pc, 0, sizeof(*pc));
        pc->sock = DK2_INVALID_SOCK;

        rsp.status        = MLDPLAY_OK;
        rsp.assigned_slot = s;
        rsp.assigned_dpid = dpid;
        rsp.desc          = g_session_desc;
        memcpy(rsp.players, g_players, sizeof(g_players));
        send_frame(g_client_conns[s].sock, PKT_JOIN_RSP, 0, (uint16_t)s, &rsp, sizeof(rsp));

        char pname[32];
        utf16_to_utf8(g_players[s].name, 16, pname, sizeof(pname));
        LOG_INFO("win32-net", "Host: player '%s' joined slot %u (dpid=%u, players=%u/%u)",
                 pname, s, dpid, g_session_desc.dwCurrentPlayers, g_session_desc.dwMaxPlayers);

        /* Notify all OTHER clients about the newly joined player */
        for (uint32_t i = 1; i < MLDPLAY_MAX_PLAYERS; i++) {
            if (i != s && g_client_conns[i].sock != DK2_INVALID_SOCK) {
                send_frame(g_client_conns[i].sock, PKT_PLAYER_JOINED, 0, (uint16_t)i,
                           &g_players[s], sizeof(g_players[s]));
            }
        }
        /* Notify host guest code */
        enqueue_event_locked(MLDPLAY_TARGET_HOST, MLDPLAY_MSG_PLAYER_JOIN,
                             &g_players[s], sizeof(g_players[s]), false, 0, 0);
        return;
    }
    peer_close(pc);
}

static void host_handle_client_frame_locked(uint32_t src_slot, const NetFrameHdr *hdr, const uint8_t *payload) {
    uint16_t dst = hdr->dst_slot;

    switch (hdr->pkt_type) {
        case PKT_LEAVE:
            host_drop_client_locked(src_slot);
            break;

        case PKT_DATA:
            if (dst == MLDPLAY_TARGET_ALL || dst == MLDPLAY_TARGET_ALL2) {
                enqueue_event_locked(src_slot, MLDPLAY_MSG_DATA, payload, hdr->payload_len, false, 0, 0);
                for (uint32_t i = 1; i < MLDPLAY_MAX_PLAYERS; i++) {
                    if (i != src_slot && g_client_conns[i].sock != DK2_INVALID_SOCK) {
                        send_frame(g_client_conns[i].sock, PKT_DATA, (uint8_t)src_slot, (uint16_t)i,
                                   payload, hdr->payload_len);
                    }
                }
            } else if (dst == MLDPLAY_TARGET_HOST || dst == g_local_slot) {
                enqueue_event_locked(src_slot, MLDPLAY_MSG_DATA, payload, hdr->payload_len, false, 0, 0);
            } else if (dst < MLDPLAY_MAX_PLAYERS && g_client_conns[dst].sock != DK2_INVALID_SOCK) {
                send_frame(g_client_conns[dst].sock, PKT_DATA, (uint8_t)src_slot, dst,
                           payload, hdr->payload_len);
            }
            break;

        case PKT_DATA_GUARANTEED:
            if (hdr->payload_len < 4u) break;
            {
                uint32_t msg_id = 0;
                memcpy(&msg_id, payload, 4);
                const uint8_t *body = payload + 4;
                uint32_t body_len = hdr->payload_len - 4u;
                PktGuaranteedAck ack = { msg_id, src_slot };

                if (dst == MLDPLAY_TARGET_ALL || dst == MLDPLAY_TARGET_ALL2) {
                    enqueue_guaranteed_rx_locked(src_slot, msg_id, body, body_len);
                    send_frame(g_client_conns[src_slot].sock, PKT_GUARANTEED_ACK,
                               (uint8_t)g_local_slot, (uint16_t)src_slot, &ack, sizeof(ack));
                    for (uint32_t i = 1; i < MLDPLAY_MAX_PLAYERS; i++) {
                        if (i != src_slot && g_client_conns[i].sock != DK2_INVALID_SOCK) {
                            send_frame(g_client_conns[i].sock, PKT_DATA_GUARANTEED,
                                       (uint8_t)src_slot, (uint16_t)i, payload, hdr->payload_len);
                        }
                    }
                } else if (dst == MLDPLAY_TARGET_HOST || dst == g_local_slot) {
                    enqueue_guaranteed_rx_locked(src_slot, msg_id, body, body_len);
                    send_frame(g_client_conns[src_slot].sock, PKT_GUARANTEED_ACK,
                               (uint8_t)g_local_slot, (uint16_t)src_slot, &ack, sizeof(ack));
                } else if (dst < MLDPLAY_MAX_PLAYERS && g_client_conns[dst].sock != DK2_INVALID_SOCK) {
                    send_frame(g_client_conns[dst].sock, PKT_DATA_GUARANTEED,
                               (uint8_t)src_slot, dst, payload, hdr->payload_len);
                }
            }
            break;

        case PKT_GUARANTEED_ACK:
            if (hdr->payload_len >= sizeof(PktGuaranteedAck)) {
                PktGuaranteedAck ack;
                memcpy(&ack, payload, sizeof(ack));
                if (ack.orig_sender_slot == g_local_slot) {
                    complete_pending_ack_bit_locked(ack.msg_id, src_slot);
                } else if (ack.orig_sender_slot < MLDPLAY_MAX_PLAYERS &&
                           g_client_conns[ack.orig_sender_slot].sock != DK2_INVALID_SOCK) {
                    send_frame(g_client_conns[ack.orig_sender_slot].sock, PKT_GUARANTEED_ACK,
                               (uint8_t)src_slot, (uint16_t)ack.orig_sender_slot, &ack, sizeof(ack));
                }
            }
            break;

        case PKT_CHAT:
            if (dst == MLDPLAY_TARGET_ALL || dst == MLDPLAY_TARGET_ALL2) {
                enqueue_event_locked(src_slot, MLDPLAY_MSG_CHAT, payload, hdr->payload_len, false, 0, 0);
                /* Echo to all clients including sender so DK2 displays sender's own chat */
                for (uint32_t i = 1; i < MLDPLAY_MAX_PLAYERS; i++) {
                    if (g_client_conns[i].sock != DK2_INVALID_SOCK) {
                        send_frame(g_client_conns[i].sock, PKT_CHAT, (uint8_t)src_slot, (uint16_t)i,
                                   payload, hdr->payload_len);
                    }
                }
            } else if (dst == MLDPLAY_TARGET_HOST || dst == g_local_slot) {
                enqueue_event_locked(src_slot, MLDPLAY_MSG_CHAT, payload, hdr->payload_len, false, 0, 0);
            } else if (dst < MLDPLAY_MAX_PLAYERS && g_client_conns[dst].sock != DK2_INVALID_SOCK) {
                send_frame(g_client_conns[dst].sock, PKT_CHAT, (uint8_t)src_slot, dst,
                           payload, hdr->payload_len);
            }
            break;

        default:
            break;
    }
}

static void client_handle_frame_locked(const NetFrameHdr *hdr, const uint8_t *payload) {
    switch (hdr->pkt_type) {
        case PKT_PLAYER_JOINED:
            if (hdr->payload_len >= sizeof(MldPlayerInfo)) {
                MldPlayerInfo pi;
                memcpy(&pi, payload, sizeof(pi));
                if (pi.slot_id < MLDPLAY_MAX_PLAYERS) {
                    g_players[pi.slot_id] = pi;
                    recount_players_locked();
                    enqueue_event_locked(MLDPLAY_TARGET_HOST, MLDPLAY_MSG_PLAYER_JOIN,
                                         &pi, sizeof(pi), false, 0, 0);
                }
            }
            break;

        case PKT_PLAYER_LEFT:
            if (hdr->payload_len >= sizeof(PktPlayerLeft)) {
                PktPlayerLeft pl;
                memcpy(&pl, payload, sizeof(pl));
                if (pl.slot_id < MLDPLAY_MAX_PLAYERS) {
                    memset(&g_players[pl.slot_id], 0, sizeof(g_players[pl.slot_id]));
                    recount_players_locked();
                    clear_pending_acks_for_slot_locked(pl.slot_id);
                    enqueue_event_locked(MLDPLAY_TARGET_HOST, MLDPLAY_MSG_PLAYER_LEFT,
                                         &pl.dpid, 4u, false, 0, 0);
                }
            }
            break;

        case PKT_SESSION_DESC:
            if (hdr->payload_len >= sizeof(MldSessionDesc)) {
                memcpy(&g_session_desc, payload, sizeof(g_session_desc));
                recount_players_locked();
            }
            break;

        case PKT_DATA:
            enqueue_event_locked(hdr->src_slot, MLDPLAY_MSG_DATA, payload, hdr->payload_len, false, 0, 0);
            break;

        case PKT_DATA_GUARANTEED:
            if (hdr->payload_len >= 4u) {
                uint32_t msg_id = 0;
                memcpy(&msg_id, payload, 4);
                enqueue_guaranteed_rx_locked(hdr->src_slot, msg_id, payload + 4, hdr->payload_len - 4u);
                PktGuaranteedAck ack = { msg_id, hdr->src_slot };
                send_frame(g_host_conn.sock, PKT_GUARANTEED_ACK,
                           (uint8_t)g_local_slot, hdr->src_slot, &ack, sizeof(ack));
            }
            break;

        case PKT_GUARANTEED_ACK:
            if (hdr->payload_len >= sizeof(PktGuaranteedAck)) {
                PktGuaranteedAck ack;
                memcpy(&ack, payload, sizeof(ack));
                complete_pending_ack_bit_locked(ack.msg_id, hdr->src_slot);
            }
            break;

        case PKT_CHAT:
            enqueue_event_locked(hdr->src_slot, MLDPLAY_MSG_CHAT, payload, hdr->payload_len, false, 0, 0);
            break;

        case PKT_KICK:
        case PKT_LEAVE:
            peer_close(&g_host_conn);
            g_in_session = false;
            enqueue_event_locked(MLDPLAY_TARGET_HOST, MLDPLAY_MSG_SESSION_LOST, NULL, 0, false, 0, 0);
            break;

        default:
            break;
    }
}

/* Reads available bytes from a non-blocking TCP peer and returns false on EOF/error. */
static bool peer_recv_bytes(PeerConn *pc) {
    uint8_t tmp[8192];
    for (;;) {
        int n = (int)recv(pc->sock, (char *)tmp, sizeof(tmp), 0);
        if (n > 0) {
            if (pc->rx_len + (uint32_t)n > pc->rx_cap) {
                uint32_t ncap = pc->rx_cap ? pc->rx_cap * 2u : 16384u;
                while (ncap < pc->rx_len + (uint32_t)n) ncap *= 2u;
                if (ncap > NET_MAX_PAYLOAD + 1024u) return false;
                uint8_t *nb = (uint8_t *)realloc(pc->rx_buf, ncap);
                if (!nb) return false;
                pc->rx_buf = nb;
                pc->rx_cap = ncap;
            }
            memcpy(pc->rx_buf + pc->rx_len, tmp, (size_t)n);
            pc->rx_len += (uint32_t)n;
        } else if (n == 0) {
            return false;
        } else {
            return sock_would_block();
        }
    }
}

/* Extracts complete frames from pc->rx_buf. Returns false on protocol error. */
static bool peer_drain_frames(PeerConn *pc, int kind, int slot_or_idx) {
    while (pc->sock != DK2_INVALID_SOCK && pc->rx_len >= sizeof(NetFrameHdr)) {
        NetFrameHdr hdr;
        memcpy(&hdr, pc->rx_buf, sizeof(hdr));
        if (hdr.magic != TCP_MAGIC || hdr.payload_len > NET_MAX_PAYLOAD) {
            return false;
        }
        uint32_t need = (uint32_t)sizeof(NetFrameHdr) + hdr.payload_len;
        if (pc->rx_len < need) break;

        uint8_t *payload = pc->rx_buf + sizeof(NetFrameHdr);
        /* Copy payload out so handlers can safely move/close pc */
        uint8_t stack_buf[512];
        uint8_t *copy = stack_buf;
        if (hdr.payload_len > sizeof(stack_buf)) {
            copy = (uint8_t *)malloc(hdr.payload_len);
            if (!copy) return false;
        }
        if (hdr.payload_len > 0) memcpy(copy, payload, hdr.payload_len);

        uint32_t rem = pc->rx_len - need;
        if (rem > 0) memmove(pc->rx_buf, pc->rx_buf + need, rem);
        pc->rx_len = rem;

        if (kind == 0) {
            host_handle_pending_frame_locked(slot_or_idx, &hdr, copy);
            if (copy != stack_buf) free(copy);
            return true; /* pending conn was moved or closed */
        } else if (kind == 1) {
            host_handle_client_frame_locked((uint32_t)slot_or_idx, &hdr, copy);
        } else {
            client_handle_frame_locked(&hdr, copy);
        }

        if (copy != stack_buf) free(copy);
    }
    return true;
}

/* -------------------------------------------------------------------------- */
/* Background Network I/O Thread                                              */
/* -------------------------------------------------------------------------- */

static void *net_io_thread_main(void *arg) {
    (void)arg;
    while (!g_io_stop) {
        struct pollfd pfds[20];
        int pkind[20]; /* 0=listen, 1=host_udp, 2=pending, 3=client, 4=host_conn */
        int pidx[20];
        int nfds = 0;

        pthread_mutex_lock(&g_net_mutex);
        if (!g_in_session) {
            pthread_mutex_unlock(&g_net_mutex);
            break;
        }
        flush_stale_pending_acks_locked();

        if (g_is_host) {
            if (g_listen_sock != DK2_INVALID_SOCK) {
                pfds[nfds].fd = g_listen_sock; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
                pkind[nfds] = 0; pidx[nfds] = 0; nfds++;
            }
            if (g_host_udp_sock != DK2_INVALID_SOCK) {
                pfds[nfds].fd = g_host_udp_sock; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
                pkind[nfds] = 1; pidx[nfds] = 0; nfds++;
            }
            for (int i = 0; i < 8; i++) {
                if (g_pending_conns[i].sock != DK2_INVALID_SOCK) {
                    pfds[nfds].fd = g_pending_conns[i].sock; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
                    pkind[nfds] = 2; pidx[nfds] = i; nfds++;
                }
            }
            for (int i = 1; i < (int)MLDPLAY_MAX_PLAYERS; i++) {
                if (g_client_conns[i].sock != DK2_INVALID_SOCK) {
                    pfds[nfds].fd = g_client_conns[i].sock; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
                    pkind[nfds] = 3; pidx[nfds] = i; nfds++;
                }
            }
        } else {
            if (g_host_conn.sock != DK2_INVALID_SOCK) {
                pfds[nfds].fd = g_host_conn.sock; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
                pkind[nfds] = 4; pidx[nfds] = 0; nfds++;
            }
        }
        pthread_mutex_unlock(&g_net_mutex);

        if (nfds == 0) {
            SDL_Delay(10);
            continue;
        }
        int r = dk2_poll(pfds, (unsigned int)nfds, 15);
        if (r <= 0) continue;

        pthread_mutex_lock(&g_net_mutex);
        if (!g_in_session) {
            pthread_mutex_unlock(&g_net_mutex);
            break;
        }

        for (int i = 0; i < nfds; i++) {
            if (!(pfds[i].revents & (POLLIN | POLLERR | POLLHUP))) continue;

            if (pkind[i] == 0) {
                /* Accept new TCP connection on host */
                for (;;) {
                    struct sockaddr_in caddr;
                    socklen_t clen = sizeof(caddr);
                    dk2_sock_t cs = accept(g_listen_sock, (struct sockaddr *)&caddr, &clen);
                    if (cs == DK2_INVALID_SOCK) break;
                    sock_set_nonblock(cs, true);
                    sock_set_nodelay(cs);
                    int slot = -1;
                    for (int k = 0; k < 8; k++) {
                        if (g_pending_conns[k].sock == DK2_INVALID_SOCK) { slot = k; break; }
                    }
                    if (slot >= 0) {
                        g_pending_conns[slot].sock = cs;
                        g_pending_conns[slot].is_probing = true;
                    } else {
                        dk2_close_sock(cs);
                    }
                }
            } else if (pkind[i] == 1) {
                /* Respond to UDP discovery probes */
                for (;;) {
                    UdpDiscoverReq req;
                    struct sockaddr_in from;
                    socklen_t flen = sizeof(from);
                    int n = (int)recvfrom(g_host_udp_sock, (char *)&req, sizeof(req), 0,
                                          (struct sockaddr *)&from, &flen);
                    if (n < (int)sizeof(req)) break;
                    if (req.magic == UDP_MAGIC && req.type == UDP_DISCOVER_REQ &&
                        g_allow_new_players &&
                        memcmp(req.app_guid, g_session_desc.guidApplication, 16) == 0) {
                        UdpDiscoverRsp rsp;
                        memset(&rsp, 0, sizeof(rsp));
                        rsp.magic    = UDP_MAGIC;
                        rsp.type     = UDP_DISCOVER_RSP;
                        rsp.tcp_port = g_target_port;
                        rsp.desc     = g_session_desc;
                        sendto(g_host_udp_sock, (const char *)&rsp, sizeof(rsp), 0,
                               (struct sockaddr *)&from, flen);
                    }
                }
            } else if (pkind[i] == 2) {
                int idx = pidx[i];
                PeerConn *pc = &g_pending_conns[idx];
                if (pc->sock != DK2_INVALID_SOCK) {
                    if (!peer_recv_bytes(pc) || !peer_drain_frames(pc, 0, idx)) {
                        peer_close(pc);
                    }
                }
            } else if (pkind[i] == 3) {
                int slot = pidx[i];
                PeerConn *pc = &g_client_conns[slot];
                if (pc->sock != DK2_INVALID_SOCK) {
                    if (!peer_recv_bytes(pc) || !peer_drain_frames(pc, 1, slot)) {
                        host_drop_client_locked((uint32_t)slot);
                    }
                }
            } else if (pkind[i] == 4) {
                if (g_host_conn.sock != DK2_INVALID_SOCK) {
                    if (!peer_recv_bytes(&g_host_conn) || !peer_drain_frames(&g_host_conn, 2, 0)) {
                        LOG_INFO("win32-net", "Client: lost connection to host");
                        peer_close(&g_host_conn);
                        g_in_session = false;
                        enqueue_event_locked(MLDPLAY_TARGET_HOST, MLDPLAY_MSG_SESSION_LOST, NULL, 0, false, 0, 0);
                    }
                }
            }
        }
        pthread_mutex_unlock(&g_net_mutex);
    }
    return NULL;
}

static void net_stop_session(void) {
    pthread_mutex_lock(&g_net_mutex);
    bool was_in = g_in_session;
    if (was_in) {
        if (g_is_host) {
            for (uint32_t i = 1; i < MLDPLAY_MAX_PLAYERS; i++) {
                if (g_client_conns[i].sock != DK2_INVALID_SOCK) {
                    send_frame(g_client_conns[i].sock, PKT_LEAVE, 0, (uint16_t)i, NULL, 0);
                }
            }
        } else if (g_host_conn.sock != DK2_INVALID_SOCK) {
            send_frame(g_host_conn.sock, PKT_LEAVE, (uint8_t)g_local_slot, MLDPLAY_TARGET_HOST, NULL, 0);
        }
    }
    g_in_session = false;
    g_io_stop = true;
    pthread_mutex_unlock(&g_net_mutex);

    if (g_io_running) {
        pthread_join(g_io_thread, NULL);
        g_io_running = false;
    }

    pthread_mutex_lock(&g_net_mutex);
    if (g_listen_sock != DK2_INVALID_SOCK) {
        dk2_close_sock(g_listen_sock);
        g_listen_sock = DK2_INVALID_SOCK;
    }
    if (g_host_udp_sock != DK2_INVALID_SOCK) {
        dk2_close_sock(g_host_udp_sock);
        g_host_udp_sock = DK2_INVALID_SOCK;
    }
    peer_close(&g_host_conn);
    for (int i = 0; i < (int)MLDPLAY_MAX_PLAYERS; i++) peer_close(&g_client_conns[i]);
    for (int i = 0; i < 8; i++) peer_close(&g_pending_conns[i]);
    memset(g_players, 0, sizeof(g_players));
    memset(&g_session_desc, 0, sizeof(g_session_desc));
    clear_inbound_queue_locked();
    g_is_host = false;
    g_allow_new_players = true;
    pthread_mutex_unlock(&g_net_mutex);
}

/* -------------------------------------------------------------------------- */
/* Discovery Helpers                                                          */
/* -------------------------------------------------------------------------- */

static void upsert_discovered_session(const MldSessionDesc *desc, uint32_t ip_be, uint16_t port) {
    uint32_t now = net_now_ms();
    int free_idx = -1;
    for (int i = 0; i < NET_MAX_DISCOVERED; i++) {
        if (g_discovered[i].used &&
            memcmp(g_discovered[i].desc.guidInstance, desc->guidInstance, 16) == 0) {
            g_discovered[i].desc = *desc;
            g_discovered[i].host_ip_be = ip_be;
            g_discovered[i].tcp_port = port;
            g_discovered[i].last_seen_ms = now;
            return;
        }
        if (!g_discovered[i].used && free_idx < 0) free_idx = i;
    }
    if (free_idx >= 0) {
        g_discovered[free_idx].used = true;
        g_discovered[free_idx].desc = *desc;
        g_discovered[free_idx].host_ip_be = ip_be;
        g_discovered[free_idx].tcp_port = port;
        g_discovered[free_idx].last_seen_ms = now;
    }
}

static void send_udp_discover_probes(void) {
    if (g_disc_sock == DK2_INVALID_SOCK) {
        g_disc_sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (g_disc_sock == DK2_INVALID_SOCK) return;
        int one = 1;
        setsockopt(g_disc_sock, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof(one));
        sock_set_nonblock(g_disc_sock, true);
    }

    UdpDiscoverReq req;
    memset(&req, 0, sizeof(req));
    req.magic = UDP_MAGIC;
    req.type  = UDP_DISCOVER_REQ;
    memcpy(req.app_guid, g_app_guid, 16);

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port   = htons(g_target_port);

    /* 1. Localhost probe (supports multiple instances on the same machine) */
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(g_disc_sock, (const char *)&req, sizeof(req), 0, (struct sockaddr *)&dst, sizeof(dst));

    /* 2. Global LAN broadcast */
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(g_disc_sock, (const char *)&req, sizeof(req), 0, (struct sockaddr *)&dst, sizeof(dst));

#ifndef _WIN32
    /* 3. Per-interface directed subnet broadcasts (reliable on multi-NIC Linux/macOS) */
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) == 0) {
        for (struct ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_broadaddr || ifa->ifa_broadaddr->sa_family != AF_INET) continue;
            if (!(ifa->ifa_flags & IFF_UP) || !(ifa->ifa_flags & IFF_BROADCAST)) continue;
            if (ifa->ifa_flags & IFF_LOOPBACK) continue;
            struct sockaddr_in *b = (struct sockaddr_in *)ifa->ifa_broadaddr;
            dst.sin_addr.s_addr = b->sin_addr.s_addr;
            sendto(g_disc_sock, (const char *)&req, sizeof(req), 0, (struct sockaddr *)&dst, sizeof(dst));
        }
        freeifaddrs(ifaddr);
    }
#endif

    /* 4. Unicast UDP + TCP direct probe if a specific target host was specified */
    if (g_target_host[0]) {
        uint32_t ip_be = 0;
        if (resolve_ipv4(g_target_host, &ip_be)) {
            dst.sin_addr.s_addr = ip_be;
            sendto(g_disc_sock, (const char *)&req, sizeof(req), 0, (struct sockaddr *)&dst, sizeof(dst));

            uint32_t now = net_now_ms();
            if (now - g_last_tcp_probe_ms >= 800u) {
                g_last_tcp_probe_ms = now;
                dk2_sock_t ts = tcp_connect_timeout(ip_be, g_target_port, 120);
                if (ts != DK2_INVALID_SOCK) {
                    if (send_frame(ts, PKT_QUERY_SESSION, 0xFF, 0, NULL, 0)) {
                        NetFrameHdr rh;
                        if (recv_exact(ts, &rh, sizeof(rh), 150) &&
                            rh.magic == TCP_MAGIC &&
                            rh.pkt_type == PKT_QUERY_SESSION_RSP &&
                            rh.payload_len == sizeof(MldSessionDesc)) {
                            MldSessionDesc sd;
                            if (recv_exact(ts, &sd, sizeof(sd), 150)) {
                                upsert_discovered_session(&sd, ip_be, g_target_port);
                            }
                        }
                    }
                    dk2_close_sock(ts);
                }
            }
        }
    }
}

static void poll_udp_discover_responses(int wait_ms) {
    if (g_disc_sock == DK2_INVALID_SOCK) return;
    uint32_t start = net_now_ms();
    do {
        struct pollfd pfd;
        pfd.fd = g_disc_sock;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int rem = wait_ms - (int)(net_now_ms() - start);
        if (rem < 0) rem = 0;
        int r = dk2_poll(&pfd, 1, rem);
        if (r <= 0) break;
        for (;;) {
            UdpDiscoverRsp rsp;
            struct sockaddr_in from;
            socklen_t flen = sizeof(from);
            int n = (int)recvfrom(g_disc_sock, (char *)&rsp, sizeof(rsp), 0,
                                  (struct sockaddr *)&from, &flen);
            if (n < (int)sizeof(rsp)) break;
            if (rsp.magic == UDP_MAGIC && rsp.type == UDP_DISCOVER_RSP) {
                upsert_discovered_session(&rsp.desc, from.sin_addr.s_addr,
                                          rsp.tcp_port ? rsp.tcp_port : g_target_port);
            }
        }
        /* Once we have at least one response on a synchronous call, stop waiting early */
        if (wait_ms > 20) break;
    } while ((int)(net_now_ms() - start) < wait_ms);

    /* Expire stale entries (> 5s old) */
    uint32_t now = net_now_ms();
    for (int i = 0; i < NET_MAX_DISCOVERED; i++) {
        if (g_discovered[i].used && (now - g_discovered[i].last_seen_ms) > 5000u) {
            g_discovered[i].used = false;
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Guest Callback Pumping (Main Thread Only)                                  */
/* -------------------------------------------------------------------------- */

void win32_net_set_game_mgr(uint32_t mgr_va) {
    g_game_net_mgr_va = mgr_va;
    LOG_DEBUG("win32-net", "Registered in-game net sync timer mgr=0x%08x", mgr_va);
}

void win32_net_pump(CpuState *c) {
    if (!c || g_net_pumping) return;

    /* 1. Pump in-game multiplayer retransmit/heartbeat timer (normally thread 0x00522870) */
    if (g_game_net_mgr_va) {
        if ((uint64_t)g_game_net_mgr_va + 0xFE00u > c->mem_size ||
            mem_r32(c, g_game_net_mgr_va + 0xFDF6u) == 0) {
            g_game_net_mgr_va = 0;
        } else {
            uint32_t now = net_now_ms();
            bool any_due = false;
            for (uint32_t i = 0; i < 4u; i++) {
                uint32_t slot_va = g_game_net_mgr_va + 0xFD64u + i * 0x10u;
                uint32_t active  = mem_r32(c, slot_va + 0x00u);
                if (active != 0) {
                    uint32_t interval = mem_r32(c, slot_va + 0x08u);
                    uint32_t last_ms  = mem_r32(c, slot_va + 0x0Cu);
                    if ((uint32_t)(last_ms + interval) < now) {
                        any_due = true;
                        break;
                    }
                }
            }
            if (any_due) {
                g_net_pumping = true;
                uint32_t saved_eax = c->eax, saved_ecx = c->ecx, saved_edx = c->edx;
                uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi;
                uint32_t saved_ebp = c->ebp, saved_eip = c->eip, saved_esp = c->esp;
                uint32_t mgr = g_game_net_mgr_va;
                uint32_t vt  = mem_r32(c, mgr);
                uint32_t fn  = (vt >= 0x00400000u && vt + 0x24u <= c->mem_size) ? mem_r32(c, vt + 0x20u) : 0;
                uint32_t local_pid = mem_r32(c, 0x00758334u);
                for (uint32_t i = 0; i < 4u; i++) {
                    uint32_t slot_va = mgr + 0xFD64u + i * 0x10u;
                    uint32_t active  = mem_r32(c, slot_va + 0x00u);
                    if (active == 0) continue;
                    uint32_t interval = mem_r32(c, slot_va + 0x08u);
                    uint32_t last_ms  = mem_r32(c, slot_va + 0x0Cu);
                    if ((uint32_t)(last_ms + interval) < now) {
                        if (active == 1u && fn >= 0x00400000u && fn < 0x00700000u && local_pid < 8u) {
                            uint32_t idx = mem_r32(c, slot_va + 0x04u);
                            uint32_t row = local_pid + 0x059Fu;
                            uint32_t off = (row * 11u + idx) * 4u;
                            uint32_t val = (mgr + off + 4u <= c->mem_size) ? mem_r32(c, mgr + off) : 0;
                            c->ecx = mgr;
                            cpu_push32(c, val);
                            cpu_push32(c, idx);
                            cpu_push32(c, 0xDEAD0023u);
                            recomp_call_indirect(c, fn);
                            c->esp = saved_esp;
                        }
                        mem_w32(c, slot_va + 0x0Cu, now);
                    }
                }
                c->eax = saved_eax; c->ecx = saved_ecx; c->edx = saved_edx;
                c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi;
                c->ebp = saved_ebp; c->eip = saved_eip; c->esp = saved_esp;
                g_net_pumping = false;
            }
        }
    }

    if (!g_mldplay_cb_va || !g_scratch_va || g_in_count == 0) return;

    g_net_pumping = true;
    uint32_t saved_eax = c->eax, saved_ecx = c->ecx, saved_edx = c->edx;
    uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi;
    uint32_t saved_ebp = c->ebp, saved_eip = c->eip;
    uint32_t saved_esp = c->esp;

    for (int burst = 0; burst < 64; burst++) {
        InboundEvent ev;
        bool has_ev = false;

        pthread_mutex_lock(&g_net_mutex);
        if (g_in_count > 0) {
            ev = g_in_q[g_in_head];
            g_in_q[g_in_head].data = NULL;
            g_in_head = (g_in_head + 1u) % NET_MAX_INBOUND_EVENTS;
            g_in_count--;
            has_ev = true;
        }
        pthread_mutex_unlock(&g_net_mutex);

        if (!has_ev) break;

        uint32_t data_va = 0;
        uint32_t size = ev.data_size;

        if (ev.is_delivery_ack) {
            /* 12-byte header + 16-byte delivery summary struct (0 failed players) */
            data_va = g_scratch_va;
            memset(c->mem + data_va, 0, 28);
            mem_w32(c, data_va + 0u, ev.ack_msg_id);
            mem_w32(c, data_va + 4u, ev.ack_status);
            mem_w32(c, data_va + 8u, data_va + 12u);
            size = 12u;
        } else if (ev.data && size > 0 && size <= NET_SCRATCH_SIZE) {
            data_va = g_scratch_va;
            memcpy(c->mem + data_va, ev.data, size);
        }

        free(ev.data);

        if (g_mldplay_cb_va) {
            /* void __stdcall cb(uint32_t player_id, void *data, uint32_t size, uint32_t msg_type, void *ctx) */
            cpu_push32(c, g_user_ctx_va);
            cpu_push32(c, ev.msg_type);
            cpu_push32(c, size);
            cpu_push32(c, data_va);
            cpu_push32(c, ev.player_id);
            cpu_push32(c, 0xDEAD0020u);
            recomp_call_indirect(c, g_mldplay_cb_va);
            c->esp = saved_esp;
        }
    }

    c->eax = saved_eax; c->ecx = saved_ecx; c->edx = saved_edx;
    c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi;
    c->ebp = saved_ebp; c->eip = saved_eip; c->esp = saved_esp;
    g_net_pumping = false;
}

/* -------------------------------------------------------------------------- */
/* Lifecycle & IAT Data GUID Initialization                                   */
/* -------------------------------------------------------------------------- */

void win32_net_init_iat_data(CpuState *cpu, uint32_t iat_va, const char *name) {
    if (strstr(name, "BFAID_INet")) {
        if (!g_guid_inet_va) {
            g_guid_inet_va = win32_guest_alloc(cpu, 16, true);
            memcpy(cpu->mem + g_guid_inet_va, GUID_BFAID_INET, 16);
        }
        mem_w32(cpu, iat_va, g_guid_inet_va);
    } else if (strstr(name, "BFAID_MODEM")) {
        if (!g_guid_modem_va) {
            g_guid_modem_va = win32_guest_alloc(cpu, 16, true);
            memcpy(cpu->mem + g_guid_modem_va, GUID_BFAID_MODEM, 16);
        }
        mem_w32(cpu, iat_va, g_guid_modem_va);
    }
}

void win32_net_shutdown(void) {
    net_stop_session();
    if (g_disc_sock != DK2_INVALID_SOCK) {
        dk2_close_sock(g_disc_sock);
        g_disc_sock = DK2_INVALID_SOCK;
    }
    g_game_net_mgr_va = 0;
    g_net_started = false;
    g_mldplay_cb_va = 0;
}

/* -------------------------------------------------------------------------- */
/* WSOCK32.dll Dispatcher (5 imported ordinals)                               */
/* -------------------------------------------------------------------------- */

bool win32_dispatch_wsock32(CpuState *c, const char *name, uint16_t ordinal) {
    net_ensure_sock_init();

    /* ord_115: int WSAStartup(WORD wVersionRequested, LPWSADATA lpWSAData) */
    if (ordinal == 115 || strcmp(name, "ord_115") == 0 || strcmp(name, "WSAStartup") == 0) {
        uint32_t wsa_va = stdcall_arg(c, 1);
        if (wsa_va && (uint64_t)wsa_va + 400u <= c->mem_size) {
            memset(c->mem + wsa_va, 0, 400);
            mem_w16(c, wsa_va + 0u, 0x0101u);
            mem_w16(c, wsa_va + 2u, 0x0101u);
            snprintf((char *)(c->mem + wsa_va + 4u), 256, "dk2-recomp WinSock 1.1");
        }
        stdcall_ret(c, 2, 0);
        return true;
    }

    /* ord_116: int WSACleanup(void) */
    if (ordinal == 116 || strcmp(name, "ord_116") == 0 || strcmp(name, "WSACleanup") == 0) {
        stdcall_ret(c, 0, 0);
        return true;
    }

    /* ord_57: int gethostname(char *name, int namelen) */
    if (ordinal == 57 || strcmp(name, "ord_57") == 0 || strcmp(name, "gethostname") == 0) {
        uint32_t buf_va = stdcall_arg(c, 0);
        uint32_t buflen = stdcall_arg(c, 1);
        char hname[256] = "dk2-host";
        if (gethostname(hname, sizeof(hname) - 1) == 0) {
            hname[sizeof(hname) - 1] = '\0';
        }
        if (buf_va && buflen > 0 && (uint64_t)buf_va + buflen <= c->mem_size) {
            snprintf((char *)(c->mem + buf_va), buflen, "%s", hname);
            stdcall_ret(c, 2, 0);
        } else {
            stdcall_ret(c, 2, 0xFFFFFFFFu);
        }
        return true;
    }

    /* ord_52: struct hostent *gethostbyname(const char *name) */
    if (ordinal == 52 || strcmp(name, "ord_52") == 0 || strcmp(name, "gethostbyname") == 0) {
        uint32_t name_va = stdcall_arg(c, 0);
        const char *qname = (name_va && name_va < c->mem_size) ? (const char *)(c->mem + name_va) : "";
        if (!g_wsock_hostent_va) {
            g_wsock_hostent_va = win32_guest_alloc(c, 512, true);
        }
        /* Layout inside g_wsock_hostent_va:
         * +0x00: struct hostent (16B): h_name, h_aliases, h_addrtype(2B), h_length(2B), h_addr_list
         * +0x10: aliases[1] = { 0 }
         * +0x18: addr_list[2] = { &addr_bytes, 0 }
         * +0x20: addr_bytes (4B)
         * +0x40: hostname string (256B)
         */
        uint32_t ip_be = 0;
        char local_hname[256] = "";
        gethostname(local_hname, sizeof(local_hname) - 1);
        if (!qname[0] || strcasecmp(qname, local_hname) == 0) {
            ip_be = get_best_local_ipv4_be();
        } else if (!resolve_ipv4(qname, &ip_be)) {
            ip_be = get_best_local_ipv4_be();
        }

        uint32_t base = g_wsock_hostent_va;
        snprintf((char *)(c->mem + base + 0x40u), 256, "%s", qname[0] ? qname : local_hname);
        memcpy(c->mem + base + 0x20u, &ip_be, 4);
        mem_w32(c, base + 0x10u, 0u);
        mem_w32(c, base + 0x18u, base + 0x20u);
        mem_w32(c, base + 0x1Cu, 0u);
        mem_w32(c, base + 0x00u, base + 0x40u);
        mem_w32(c, base + 0x04u, base + 0x10u);
        mem_w16(c, base + 0x08u, 2u /* AF_INET */);
        mem_w16(c, base + 0x0Au, 4u);
        mem_w32(c, base + 0x0Cu, base + 0x18u);

        stdcall_ret(c, 1, base);
        return true;
    }

    /* ord_11: char *inet_ntoa(struct in_addr in) */
    if (ordinal == 11 || strcmp(name, "ord_11") == 0 || strcmp(name, "inet_ntoa") == 0) {
        uint32_t ip_be = stdcall_arg(c, 0);
        if (!g_wsock_ntoa_va) {
            g_wsock_ntoa_va = win32_guest_alloc(c, 32, true);
        }
        struct in_addr ina;
        ina.s_addr = ip_be;
        char txt[32] = "127.0.0.1";
        inet_ntop(AF_INET, &ina, txt, sizeof(txt));
        snprintf((char *)(c->mem + g_wsock_ntoa_va), 32, "%s", txt);
        stdcall_ret(c, 1, g_wsock_ntoa_va);
        return true;
    }

    return false;
}

/* -------------------------------------------------------------------------- */
/* weanetr.dll (MLDPlay) Dispatcher                                           */
/* -------------------------------------------------------------------------- */

static uint32_t alloc_service_info(CpuState *c, const uint8_t sp_guid[16],
                                   const char *label, const uint8_t *addr_guid_or_null) {
    /*
     * MLDPLAY_SERVICEINFO:
     * +0x00 (16B): service GUID
     * +0x10 (4B):  num_addr_types
     * +0x14 (4B):  extra_data_size = 0
     * +0x18 (4B):  name_wstr_va
     * +0x1c (4B):  next_va = 0
     * +0x20 (4B):  extra_data_va = 0
     * +0x24 (4B):  addr_types_va
     * +0x28:       UTF-16LE name (128B)
     * +0xA8:       optional GUID (16B)
     */
    uint32_t va = win32_guest_alloc(c, 0xC0u, true);
    if (!va) return 0;
    memcpy(c->mem + va + 0x00u, sp_guid, 16);
    uint32_t name_va = va + 0x28u;
    ascii_to_utf16_guest(c, name_va, label);
    mem_w32(c, va + 0x18u, name_va);
    if (addr_guid_or_null) {
        uint32_t g_va = va + 0xA8u;
        memcpy(c->mem + g_va, addr_guid_or_null, 16);
        mem_w32(c, va + 0x10u, 1u);
        mem_w32(c, va + 0x24u, g_va);
    } else {
        mem_w32(c, va + 0x10u, 0u);
        mem_w32(c, va + 0x24u, 0u);
    }
    return va;
}

bool win32_dispatch_weanetr(CpuState *c, const char *name) {
    net_ensure_sock_init();

    /* 1. StartupNetwork(cb) */
    if (strstr(name, "StartupNetwork")) {
        uint32_t cb_va = stdcall_arg(c, 0);
        g_mldplay_cb_va = cb_va;
        g_net_started   = true;
        g_target_port   = net_default_port();
        g_target_host[0] = '\0';
        if (!g_scratch_va) {
            g_scratch_va = win32_guest_alloc(c, NET_SCRATCH_SIZE, true);
        }
        if (!g_enum_scratch_va) {
            g_enum_scratch_va = win32_guest_alloc(c, 256, true);
        }
        LOG_DEBUG("win32-net", "MLDPlay::StartupNetwork(cb=0x%08x)", cb_va);
        stdcall_ret(c, 1, 1);
        return true;
    }

    /* 2. ShutdownNetwork() */
    if (strstr(name, "ShutdownNetwork")) {
        LOG_DEBUG("win32-net", "MLDPlay::ShutdownNetwork()");
        net_stop_session();
        g_net_started = false;
        g_mldplay_cb_va = 0;
        stdcall_ret(c, 0, 1);
        return true;
    }

    /* 3. GetCurrentMs() */
    if (strstr(name, "GetCurrentMs")) {
        win32_net_pump(c);
        stdcall_ret(c, 0, net_now_ms());
        return true;
    }

    /* 4. EnumerateServices(cb, ctx) */
    if (strstr(name, "EnumerateServices")) {
        uint32_t cb_va  = stdcall_arg(c, 0);
        uint32_t ctx_va = stdcall_arg(c, 1);
        if (!g_net_started) {
            stdcall_ret(c, 2, 0);
            return true;
        }
        LOG_DEBUG("win32-net", "MLDPlay::EnumerateServices(cb=0x%08x, ctx=0x%08x)", cb_va, ctx_va);

        if (!g_svc0_va) {
            g_svc0_va = alloc_service_info(c, GUID_LAN_SP, "LAN (Auto-Discover)", NULL);
        }
        if (!g_svc1_va) {
            g_svc1_va = alloc_service_info(c, GUID_BFSPGUID_TCPIP, "TCP/IP (Direct IP / LAN)", GUID_BFAID_INET);
        }

        if (cb_va) {
            uint32_t svcs[2] = { g_svc0_va, g_svc1_va };
            for (int i = 0; i < 2; i++) {
                uint32_t sva = svcs[i];
                if (!sva) continue;
                uint32_t name_va = mem_r32(c, sva + 0x18u);
                uint32_t guid_va = mem_r32(c, sva + 0x24u);
                uint32_t num_g   = mem_r32(c, sva + 0x10u);
                /* void __stdcall cb(void *svc, uint16_t *name, GUID *addr_types, uint32_t num, void *ctx) */
                cpu_push32(c, ctx_va);
                cpu_push32(c, num_g);
                cpu_push32(c, guid_va);
                cpu_push32(c, name_va);
                cpu_push32(c, sva);
                cpu_push32(c, 0xDEAD0021u);
                recomp_call_indirect(c, cb_va);
            }
        }
        stdcall_ret(c, 2, 1);
        return true;
    }

    /* 5. CreateNetworkAddress(elems, num_elems, out_addr, inout_size) */
    if (strstr(name, "CreateNetworkAddress")) {
        uint32_t elems_va  = stdcall_arg(c, 0);
        uint32_t num_elems = stdcall_arg(c, 1);
        uint32_t out_va    = stdcall_arg(c, 2);
        uint32_t size_va   = stdcall_arg(c, 3);

        uint32_t req_size = (uint32_t)sizeof(NetAddressBlob);
        uint32_t avail = size_va ? mem_r32(c, size_va) : 0;
        if (!out_va || avail < req_size) {
            if (size_va) mem_w32(c, size_va, req_size);
            stdcall_ret(c, 4, MLDPLAY_BUFFERTOOSMALL);
            return true;
        }

        NetAddressBlob blob;
        memset(&blob, 0, sizeof(blob));
        blob.magic = 0x41324B44u; /* "DK2A" */
        blob.port  = net_default_port();

        for (uint32_t i = 0; i < num_elems && i < 16u; i++) {
            uint32_t eva = elems_va + i * 24u;
            if (eva + 24u > c->mem_size) break;
            const uint8_t *g = c->mem + eva;
            uint32_t dsz  = mem_r32(c, eva + 16u);
            uint32_t dptr = mem_r32(c, eva + 20u);

            if (memcmp(g, GUID_DPAID_SERVICEPROVIDER, 16) == 0 && dptr && dsz >= 16u && dptr + 16u <= c->mem_size) {
                memcpy(blob.sp_guid, c->mem + dptr, 16);
            } else if (memcmp(g, GUID_BFAID_INET, 16) == 0 && dptr && dsz >= 10u && dptr + 10u <= c->mem_size) {
                uint32_t host_wstr_va = mem_r32(c, dptr + 0u);
                uint16_t port         = mem_r16(c, dptr + 8u);
                if (port > 0) blob.port = port;
                if (host_wstr_va && host_wstr_va < c->mem_size) {
                    uint16_t wtmp[128];
                    utf16_copy_guest(c, host_wstr_va, wtmp, 128);
                    utf16_to_utf8(wtmp, 128, blob.host, sizeof(blob.host));
                }
            } else if (memcmp(g, GUID_DPAID_INETW, 16) == 0 && dptr && dptr < c->mem_size) {
                uint16_t wtmp[128];
                utf16_copy_guest(c, dptr, wtmp, 128);
                utf16_to_utf8(wtmp, 128, blob.host, sizeof(blob.host));
            } else if (memcmp(g, GUID_DPAID_INET, 16) == 0 && dptr && dptr < c->mem_size) {
                snprintf(blob.host, sizeof(blob.host), "%s", (const char *)(c->mem + dptr));
            }
        }

        memcpy(c->mem + out_va, &blob, sizeof(blob));
        if (size_va) mem_w32(c, size_va, req_size);
        stdcall_ret(c, 4, MLDPLAY_OK);
        return true;
    }

    /* 6. SetupConnection(net_addr, app_guid, user_ctx) */
    if (strstr(name, "SetupConnection")) {
        uint32_t addr_va     = stdcall_arg(c, 0);
        uint32_t app_guid_va = stdcall_arg(c, 1);
        uint32_t ctx_va      = stdcall_arg(c, 2);

        net_stop_session();
        memset(g_discovered, 0, sizeof(g_discovered));
        g_user_ctx_va = ctx_va;
        g_target_host[0] = '\0';
        g_target_port = net_default_port();

        if (app_guid_va && app_guid_va + 16u <= c->mem_size) {
            memcpy(g_app_guid, c->mem + app_guid_va, 16);
        }
        if (addr_va && addr_va + sizeof(NetAddressBlob) <= c->mem_size) {
            NetAddressBlob blob;
            memcpy(&blob, c->mem + addr_va, sizeof(blob));
            if (blob.magic == 0x41324B44u) {
                snprintf(g_target_host, sizeof(g_target_host), "%s", blob.host);
                if (blob.port > 0) g_target_port = blob.port;
            }
        }
        /* Trim whitespace from target host */
        char *h = g_target_host;
        while (*h == ' ' || *h == '\t') h++;
        if (h != g_target_host) memmove(g_target_host, h, strlen(h) + 1);
        size_t hl = strlen(g_target_host);
        while (hl > 0 && (g_target_host[hl - 1] == ' ' || g_target_host[hl - 1] == '\t')) {
            g_target_host[--hl] = '\0';
        }

        LOG_DEBUG("win32-net", "MLDPlay::SetupConnection(host='%s', port=%u, ctx=0x%08x)",
                  g_target_host, g_target_port, ctx_va);
        stdcall_ret(c, 3, 1);
        return true;
    }

    /* 7. EnumerateSessions(timeout_ms, cb, flags, ctx) */
    if (strstr(name, "EnumerateSessions")) {
        uint32_t timeout_ms = stdcall_arg(c, 0);
        uint32_t cb_va      = stdcall_arg(c, 1);
        uint32_t flags      = stdcall_arg(c, 2);
        uint32_t ctx_va     = stdcall_arg(c, 3);
        (void)timeout_ms;

        if (!g_in_session) {
            send_udp_discover_probes();
            /* Blocking brief wait on initial query (flags==0), snappy poll on UI refresh */
            int wait = (flags == 0) ? 120 : 10;
            poll_udp_discover_responses(wait);

            if (cb_va && g_enum_scratch_va) {
                for (int i = 0; i < NET_MAX_DISCOVERED; i++) {
                    if (!g_discovered[i].used) continue;
                    memcpy(c->mem + g_enum_scratch_va, &g_discovered[i].desc, sizeof(MldSessionDesc));
                    /* void __stdcall cb(MLDPLAY_SESSIONDESC *desc, void *ctx) */
                    cpu_push32(c, ctx_va);
                    cpu_push32(c, g_enum_scratch_va);
                    cpu_push32(c, 0xDEAD0022u);
                    recomp_call_indirect(c, cb_va);
                }
            }
        }
        stdcall_ret(c, 4, MLDPLAY_OK);
        return true;
    }

    /* 8. CreateSession(out_player_id, session_name, player_name, creds, flags) */
    if (strstr(name, "CreateSession")) {
        uint32_t out_pid_va = stdcall_arg(c, 0);
        uint32_t sname_va   = stdcall_arg(c, 1);
        uint32_t pname_va   = stdcall_arg(c, 2);
        uint32_t creds_va   = stdcall_arg(c, 3);
        uint32_t flags      = stdcall_arg(c, 4);
        (void)flags;

        net_stop_session();

        uint32_t max_players = 4u;
        uint32_t game_version = 0u;
        if (creds_va && creds_va + 0x30u <= c->mem_size) {
            game_version = mem_r32(c, creds_va + 0x04u);
            uint32_t mp = mem_r32(c, creds_va + 0x10u);
            if (mp >= 2u && mp <= MLDPLAY_MAX_PLAYERS) max_players = mp;
        }

        /* Bind TCP listening socket */
        dk2_sock_t ls = socket(AF_INET, SOCK_STREAM, 0);
        if (ls == DK2_INVALID_SOCK) {
            LOG_ERROR("win32-net", "CreateSession: socket() failed");
            stdcall_ret(c, 5, MLDPLAY_ERROR);
            return true;
        }
        int one = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
        struct sockaddr_in sin;
        memset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = htonl(INADDR_ANY);
        const char *bind_env = getenv("DK2_NET_BIND");
        if (bind_env && bind_env[0]) {
            uint32_t bind_ip = 0;
            if (resolve_ipv4(bind_env, &bind_ip)) {
                sin.sin_addr.s_addr = bind_ip;
            }
        }
        sin.sin_port = htons(g_target_port);
        if (bind(ls, (struct sockaddr *)&sin, sizeof(sin)) != 0 || listen(ls, 8) != 0) {
            LOG_ERROR("win32-net", "CreateSession: TCP bind/listen on port %u failed", g_target_port);
            dk2_close_sock(ls);
            stdcall_ret(c, 5, MLDPLAY_ERROR);
            return true;
        }
        sock_set_nonblock(ls, true);

        /* Bind UDP discovery responder socket (non-fatal if another local instance already holds it) */
        dk2_sock_t us = socket(AF_INET, SOCK_DGRAM, 0);
        if (us != DK2_INVALID_SOCK) {
            setsockopt(us, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
#ifdef SO_REUSEPORT
            setsockopt(us, SOL_SOCKET, SO_REUSEPORT, (const char *)&one, sizeof(one));
#endif
            setsockopt(us, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof(one));
            if (bind(us, (struct sockaddr *)&sin, sizeof(sin)) == 0) {
                sock_set_nonblock(us, true);
            } else {
                dk2_close_sock(us);
                us = DK2_INVALID_SOCK;
            }
        }

        pthread_mutex_lock(&g_net_mutex);
        memset(&g_session_desc, 0, sizeof(g_session_desc));
        g_session_desc.dwVersion = game_version;
        /* Generate unique session instance GUID */
        uint32_t seed = net_now_ms() ^ (uint32_t)time(NULL) ^ (uint32_t)getpid();
        for (int i = 0; i < 4; i++) {
            seed = seed * 1664525u + 1013904223u;
            memcpy(g_session_desc.guidInstance + i * 4, &seed, 4);
        }
        memcpy(g_session_desc.guidApplication, g_app_guid, 16);
        g_session_desc.dwMaxPlayers     = max_players;
        g_session_desc.dwCurrentPlayers = 1u;
        utf16_copy_guest(c, sname_va, g_session_desc.wszSessionName, 32);

        memset(g_players, 0, sizeof(g_players));
        g_players[0].flags   = 0x11u; /* active + host */
        g_players[0].slot_id = 0u;
        g_players[0].dpid    = ++g_next_dpid;
        utf16_copy_guest(c, pname_va, g_players[0].name, 16);

        g_local_slot        = 0u;
        g_is_host           = true;
        g_allow_new_players = true;
        g_in_session        = true;
        g_listen_sock       = ls;
        g_host_udp_sock     = us;
        g_io_stop           = false;
        pthread_mutex_unlock(&g_net_mutex);

        if (pthread_create(&g_io_thread, NULL, net_io_thread_main, NULL) == 0) {
            g_io_running = true;
        }

        if (out_pid_va) mem_w32(c, out_pid_va, 0u);
        char sname_u8[64], pname_u8[32];
        utf16_to_utf8(g_session_desc.wszSessionName, 32, sname_u8, sizeof(sname_u8));
        utf16_to_utf8(g_players[0].name, 16, pname_u8, sizeof(pname_u8));
        LOG_INFO("win32-net", "MLDPlay::CreateSession('%s', host='%s', ver=%u.%u, max=%u, port=%u) -> OK",
                 sname_u8, pname_u8, game_version >> 16, game_version & 0xFFFFu, max_players, g_target_port);

        stdcall_ret(c, 5, MLDPLAY_OK);
        return true;
    }

    /* 9. JoinSession(desc, out_player_id, player_name, creds) */
    if (strstr(name, "JoinSession")) {
        uint32_t desc_va    = stdcall_arg(c, 0);
        uint32_t out_pid_va = stdcall_arg(c, 1);
        uint32_t pname_va   = stdcall_arg(c, 2);
        uint32_t creds_va   = stdcall_arg(c, 3);

        net_stop_session();

        uint32_t ip_be = htonl(INADDR_LOOPBACK);
        uint16_t port  = g_target_port;
        bool found_addr = false;

        if (desc_va && desc_va + sizeof(MldSessionDesc) <= c->mem_size) {
            MldSessionDesc want;
            memcpy(&want, c->mem + desc_va, sizeof(want));
            for (int i = 0; i < NET_MAX_DISCOVERED; i++) {
                if (g_discovered[i].used &&
                    memcmp(g_discovered[i].desc.guidInstance, want.guidInstance, 16) == 0) {
                    ip_be = g_discovered[i].host_ip_be;
                    port  = g_discovered[i].tcp_port;
                    found_addr = true;
                    break;
                }
            }
        }
        if (!found_addr && g_target_host[0]) {
            resolve_ipv4(g_target_host, &ip_be);
        }

        struct in_addr ina;
        ina.s_addr = ip_be;
        char ip_txt[32] = "";
        inet_ntop(AF_INET, &ina, ip_txt, sizeof(ip_txt));
        LOG_INFO("win32-net", "MLDPlay::JoinSession connecting to %s:%u...", ip_txt, port);

        dk2_sock_t s = tcp_connect_timeout(ip_be, port, 3000);
        if (s == DK2_INVALID_SOCK) {
            LOG_ERROR("win32-net", "JoinSession: TCP connect to %s:%u failed", ip_txt, port);
            stdcall_ret(c, 4, MLDPLAY_ERROR);
            return true;
        }

        PktJoinReq req;
        memset(&req, 0, sizeof(req));
        memcpy(req.app_guid, g_app_guid, 16);
        utf16_copy_guest(c, pname_va, req.player_name, 16);
        if (creds_va && creds_va + 8u <= c->mem_size) {
            req.version = mem_r32(c, creds_va + 4u);
        }

        if (!send_frame(s, PKT_JOIN_REQ, 0xFF, 0, &req, sizeof(req))) {
            dk2_close_sock(s);
            stdcall_ret(c, 4, MLDPLAY_ERROR);
            return true;
        }

        NetFrameHdr rh;
        PktJoinRsp rsp;
        if (!recv_exact(s, &rh, sizeof(rh), 3000) ||
            rh.magic != TCP_MAGIC ||
            rh.pkt_type != PKT_JOIN_RSP ||
            rh.payload_len != sizeof(rsp) ||
            !recv_exact(s, &rsp, sizeof(rsp), 3000)) {
            dk2_close_sock(s);
            stdcall_ret(c, 4, MLDPLAY_ERROR);
            return true;
        }

        if (rsp.status != MLDPLAY_OK || rsp.assigned_slot >= MLDPLAY_MAX_PLAYERS) {
            dk2_close_sock(s);
            stdcall_ret(c, 4, rsp.status ? rsp.status : MLDPLAY_ACCESSDENIED);
            return true;
        }

        pthread_mutex_lock(&g_net_mutex);
        g_session_desc = rsp.desc;
        memcpy(g_players, rsp.players, sizeof(g_players));
        recount_players_locked();
        g_local_slot = rsp.assigned_slot;
        g_is_host    = false;
        g_in_session = true;
        g_host_conn.sock = s;
        g_io_stop = false;
        pthread_mutex_unlock(&g_net_mutex);

        if (pthread_create(&g_io_thread, NULL, net_io_thread_main, NULL) == 0) {
            g_io_running = true;
        }

        if (out_pid_va) mem_w32(c, out_pid_va, g_local_slot);
        LOG_INFO("win32-net", "MLDPlay::JoinSession -> OK (slot=%u, dpid=%u, players=%u/%u)",
                 g_local_slot, rsp.assigned_dpid, g_session_desc.dwCurrentPlayers, g_session_desc.dwMaxPlayers);

        stdcall_ret(c, 4, MLDPLAY_OK);
        return true;
    }

    /* 10. DestroySession() */
    if (strstr(name, "DestroySession")) {
        LOG_INFO("win32-net", "MLDPlay::DestroySession()");
        net_stop_session();
        stdcall_ret(c, 0, 1);
        return true;
    }

    /* 11. GetSessionDesc(out_desc, inout_size) */
    if (strstr(name, "GetSessionDesc")) {
        uint32_t out_va  = stdcall_arg(c, 0);
        uint32_t size_va = stdcall_arg(c, 1);
        pthread_mutex_lock(&g_net_mutex);
        if (!g_in_session) {
            pthread_mutex_unlock(&g_net_mutex);
            stdcall_ret(c, 2, MLDPLAY_ERROR);
            return true;
        }
        recount_players_locked();
        if (!out_va) {
            if (size_va) mem_w32(c, size_va, (uint32_t)sizeof(MldSessionDesc));
            pthread_mutex_unlock(&g_net_mutex);
            stdcall_ret(c, 2, MLDPLAY_OK);
            return true;
        }
        uint32_t avail = size_va ? mem_r32(c, size_va) : (uint32_t)sizeof(MldSessionDesc);
        if (avail < sizeof(MldSessionDesc)) {
            if (size_va) mem_w32(c, size_va, (uint32_t)sizeof(MldSessionDesc));
            pthread_mutex_unlock(&g_net_mutex);
            stdcall_ret(c, 2, MLDPLAY_BUFFERTOOSMALL);
            return true;
        }
        if (out_va + sizeof(MldSessionDesc) <= c->mem_size) {
            memcpy(c->mem + out_va, &g_session_desc, sizeof(MldSessionDesc));
        }
        pthread_mutex_unlock(&g_net_mutex);
        stdcall_ret(c, 2, MLDPLAY_OK);
        return true;
    }

    /* 12. SetSessionDesc(desc, size) */
    if (strstr(name, "SetSessionDesc")) {
        uint32_t desc_va = stdcall_arg(c, 0);
        uint32_t size    = stdcall_arg(c, 1);
        pthread_mutex_lock(&g_net_mutex);
        if (!g_in_session || !desc_va || size < sizeof(MldSessionDesc) ||
            desc_va + sizeof(MldSessionDesc) > c->mem_size) {
            pthread_mutex_unlock(&g_net_mutex);
            stdcall_ret(c, 2, MLDPLAY_ERROR);
            return true;
        }
        MldSessionDesc in_sd;
        memcpy(&in_sd, c->mem + desc_va, sizeof(in_sd));
        if (in_sd.dwVersion != 0) g_session_desc.dwVersion = in_sd.dwVersion;
        g_session_desc.dwUser1 = in_sd.dwUser1;
        g_session_desc.dwUser2 = in_sd.dwUser2;
        g_session_desc.dwUser3 = in_sd.dwUser3;
        g_session_desc.dwUser4 = in_sd.dwUser4;
        g_session_desc.dwFlags = in_sd.dwFlags;
        if (in_sd.dwMaxPlayers >= 2u && in_sd.dwMaxPlayers <= MLDPLAY_MAX_PLAYERS) {
            g_session_desc.dwMaxPlayers = in_sd.dwMaxPlayers;
        }
        if (in_sd.wszSessionName[0] != 0) {
            memcpy(g_session_desc.wszSessionName, in_sd.wszSessionName, sizeof(g_session_desc.wszSessionName));
        }
        recount_players_locked();
        LOG_DEBUG("win32-net", "MLDPlay::SetSessionDesc(ver=%u.%u, cur=%u/%u, u1=0x%08x, u2=0x%08x, u3=0x%08x)",
                  g_session_desc.dwVersion >> 16, g_session_desc.dwVersion & 0xFFFFu,
               g_session_desc.dwCurrentPlayers, g_session_desc.dwMaxPlayers,
               g_session_desc.dwUser1, g_session_desc.dwUser2, g_session_desc.dwUser3);
        if (g_is_host) {
            for (uint32_t i = 1; i < MLDPLAY_MAX_PLAYERS; i++) {
                if (g_client_conns[i].sock != DK2_INVALID_SOCK) {
                    send_frame(g_client_conns[i].sock, PKT_SESSION_DESC, 0, (uint16_t)i,
                               &g_session_desc, sizeof(g_session_desc));
                }
            }
        }
        pthread_mutex_unlock(&g_net_mutex);
        stdcall_ret(c, 2, MLDPLAY_OK);
        return true;
    }

    /* 13. EnableNewPlayers(BOOL enable) */
    if (strstr(name, "EnableNewPlayers")) {
        uint32_t enable = stdcall_arg(c, 0);
        pthread_mutex_lock(&g_net_mutex);
        g_allow_new_players = (enable != 0);
        if (enable) g_session_desc.dwFlags &= ~0x08u;
        else        g_session_desc.dwFlags |=  0x08u;
        pthread_mutex_unlock(&g_net_mutex);
        LOG_DEBUG("win32-net", "MLDPlay::EnableNewPlayers(%u)", enable);
        stdcall_ret(c, 1, 0);
        return true;
    }

    /* 14. GetPlayerInfo(MLDPLAY_PLAYERINFO out[8]) */
    if (strstr(name, "GetPlayerInfo")) {
        uint32_t out_va = stdcall_arg(c, 0);
        win32_net_pump(c);
        pthread_mutex_lock(&g_net_mutex);
        if (!g_in_session || !out_va || out_va + sizeof(g_players) > c->mem_size) {
            pthread_mutex_unlock(&g_net_mutex);
            stdcall_ret(c, 1, 0);
            return true;
        }
        memcpy(c->mem + out_va, g_players, sizeof(g_players));
        pthread_mutex_unlock(&g_net_mutex);
        stdcall_ret(c, 1, 1);
        return true;
    }

    /* 15. GetPlayerDesc(MLDPLAY_PLAYERINFO *out, uint32_t player_slot) */
    if (strstr(name, "GetPlayerDesc")) {
        uint32_t out_va = stdcall_arg(c, 0);
        uint32_t slot   = stdcall_arg(c, 1);
        pthread_mutex_lock(&g_net_mutex);
        if (!g_in_session || !out_va || out_va + sizeof(MldPlayerInfo) > c->mem_size) {
            pthread_mutex_unlock(&g_net_mutex);
            stdcall_ret(c, 2, MLDPLAY_ERROR);
            return true;
        }
        if (slot == MLDPLAY_TARGET_HOST) slot = 0;
        if (slot >= MLDPLAY_MAX_PLAYERS || !(g_players[slot].flags & 0x0Fu)) {
            pthread_mutex_unlock(&g_net_mutex);
            stdcall_ret(c, 2, MLDPLAY_INVALIDPLAYER);
            return true;
        }
        memcpy(c->mem + out_va, &g_players[slot], sizeof(MldPlayerInfo));
        pthread_mutex_unlock(&g_net_mutex);
        stdcall_ret(c, 2, MLDPLAY_OK);
        return true;
    }

    /* 16. DumpPlayer(uint32_t player_slot) */
    if (strstr(name, "DumpPlayer")) {
        uint32_t slot = stdcall_arg(c, 0);
        uint32_t ok = 0;
        pthread_mutex_lock(&g_net_mutex);
        if (g_in_session && g_is_host && slot > 0 && slot < MLDPLAY_MAX_PLAYERS &&
            (g_players[slot].flags & 0x0Fu)) {
            if (g_client_conns[slot].sock != DK2_INVALID_SOCK) {
                send_frame(g_client_conns[slot].sock, PKT_KICK, 0, (uint16_t)slot, NULL, 0);
            }
            host_drop_client_locked(slot);
            ok = 1;
        }
        pthread_mutex_unlock(&g_net_mutex);
        stdcall_ret(c, 1, ok);
        return true;
    }

    /* 17. SendData(target, data, size, flags, out_msg_id) */
    if (strstr(name, "SendData")) {
        uint32_t target    = stdcall_arg(c, 0);
        uint32_t data_va   = stdcall_arg(c, 1);
        uint32_t size      = stdcall_arg(c, 2);
        uint32_t flags     = stdcall_arg(c, 3);
        uint32_t msgid_va  = stdcall_arg(c, 4);

        win32_net_pump(c);

        if (!data_va || size == 0 || size > NET_MAX_PAYLOAD || (uint64_t)data_va + size > c->mem_size) {
            stdcall_ret(c, 5, MLDPLAY_INVALIDPARAMS);
            return true;
        }

        const uint8_t *src = c->mem + data_va;
        bool guaranteed = (flags & 2u) != 0;

        pthread_mutex_lock(&g_net_mutex);
        if (!g_in_session) {
            pthread_mutex_unlock(&g_net_mutex);
            stdcall_ret(c, 5, MLDPLAY_ERROR);
            return true;
        }

        uint32_t msg_id = 0;
        uint8_t  pkt_type = guaranteed ? PKT_DATA_GUARANTEED : PKT_DATA;
        uint8_t  stack_tmp[1024];
        uint8_t *wire_buf = (uint8_t *)src;
        uint32_t wire_len = size;
        bool     heap_wire = false;

        if (guaranteed) {
            msg_id = ++g_next_msg_id;
            if (msgid_va) mem_w32(c, msgid_va, msg_id);
            wire_len = size + 4u;
            if (wire_len <= sizeof(stack_tmp)) {
                wire_buf = stack_tmp;
            } else {
                wire_buf = (uint8_t *)malloc(wire_len);
                if (!wire_buf) {
                    pthread_mutex_unlock(&g_net_mutex);
                    stdcall_ret(c, 5, MLDPLAY_ERROR);
                    return true;
                }
                heap_wire = true;
            }
            memcpy(wire_buf, &msg_id, 4);
            memcpy(wire_buf + 4, src, size);
        }

        uint8_t ack_mask = 0;
        if (g_is_host) {
            if (target == MLDPLAY_TARGET_ALL || target == MLDPLAY_TARGET_ALL2) {
                for (uint32_t i = 1; i < MLDPLAY_MAX_PLAYERS; i++) {
                    if (g_client_conns[i].sock != DK2_INVALID_SOCK) {
                        if (send_frame(g_client_conns[i].sock, pkt_type, (uint8_t)g_local_slot,
                                       (uint16_t)i, wire_buf, wire_len)) {
                            ack_mask |= (uint8_t)(1u << i);
                        }
                    }
                }
            } else if (target < MLDPLAY_MAX_PLAYERS && target != g_local_slot &&
                       g_client_conns[target].sock != DK2_INVALID_SOCK) {
                if (send_frame(g_client_conns[target].sock, pkt_type, (uint8_t)g_local_slot,
                               (uint16_t)target, wire_buf, wire_len)) {
                    ack_mask |= (uint8_t)(1u << target);
                }
            }
        } else {
            if (g_host_conn.sock != DK2_INVALID_SOCK) {
                if (send_frame(g_host_conn.sock, pkt_type, (uint8_t)g_local_slot,
                               (uint16_t)target, wire_buf, wire_len)) {
                    if (target == MLDPLAY_TARGET_ALL || target == MLDPLAY_TARGET_ALL2) {
                        for (uint32_t i = 0; i < MLDPLAY_MAX_PLAYERS; i++) {
                            if (i != g_local_slot && (g_players[i].flags & 0x0Fu)) {
                                ack_mask |= (uint8_t)(1u << i);
                            }
                        }
                    } else if (target == MLDPLAY_TARGET_HOST) {
                        ack_mask |= 1u;
                    } else if (target < MLDPLAY_MAX_PLAYERS && target != g_local_slot &&
                               (g_players[target].flags & 0x0Fu)) {
                        ack_mask |= (uint8_t)(1u << target);
                    }
                }
            }
        }

        if (guaranteed) {
            register_pending_ack_locked(msg_id, ack_mask);
        }
        if (heap_wire) free(wire_buf);

        pthread_mutex_unlock(&g_net_mutex);
        stdcall_ret(c, 5, MLDPLAY_OK);
        return true;
    }

    /* 18. SendChat(target, msg_wstr, flags, out_msg_id) */
    if (strstr(name, "SendChat")) {
        uint32_t target   = stdcall_arg(c, 0);
        uint32_t msg_va   = stdcall_arg(c, 1);
        uint32_t flags    = stdcall_arg(c, 2);
        uint32_t msgid_va = stdcall_arg(c, 3);
        (void)flags;

        if (!msg_va || msg_va >= c->mem_size) {
            stdcall_ret(c, 4, MLDPLAY_INVALIDPARAMS);
            return true;
        }

        uint16_t wbuf[512];
        utf16_copy_guest(c, msg_va, wbuf, 512);
        uint32_t wlen = 0;
        while (wlen < 511 && wbuf[wlen] != 0) wlen++;
        uint32_t byte_len = (wlen + 1u) * 2u;

        pthread_mutex_lock(&g_net_mutex);
        if (!g_in_session) {
            pthread_mutex_unlock(&g_net_mutex);
            stdcall_ret(c, 4, MLDPLAY_ERROR);
            return true;
        }
        uint32_t msg_id = ++g_next_msg_id;
        if (msgid_va) mem_w32(c, msgid_va, msg_id);

        if (g_is_host) {
            if (target == MLDPLAY_TARGET_ALL || target == MLDPLAY_TARGET_ALL2) {
                enqueue_event_locked(g_local_slot, MLDPLAY_MSG_CHAT, wbuf, byte_len, false, 0, 0);
                for (uint32_t i = 1; i < MLDPLAY_MAX_PLAYERS; i++) {
                    if (g_client_conns[i].sock != DK2_INVALID_SOCK) {
                        send_frame(g_client_conns[i].sock, PKT_CHAT, (uint8_t)g_local_slot,
                                   (uint16_t)i, wbuf, byte_len);
                    }
                }
            } else if (target == MLDPLAY_TARGET_HOST || target == g_local_slot) {
                enqueue_event_locked(g_local_slot, MLDPLAY_MSG_CHAT, wbuf, byte_len, false, 0, 0);
            } else if (target < MLDPLAY_MAX_PLAYERS && g_client_conns[target].sock != DK2_INVALID_SOCK) {
                send_frame(g_client_conns[target].sock, PKT_CHAT, (uint8_t)g_local_slot,
                           (uint16_t)target, wbuf, byte_len);
            }
        } else if (g_host_conn.sock != DK2_INVALID_SOCK) {
            send_frame(g_host_conn.sock, PKT_CHAT, (uint8_t)g_local_slot,
                       (uint16_t)target, wbuf, byte_len);
        }
        pthread_mutex_unlock(&g_net_mutex);

        stdcall_ret(c, 4, MLDPLAY_OK);
        return true;
    }

    LOG_WARN("win32-net", "Unhandled weanetr.dll!%s", name);
    stdcall_ret(c, 0, 0);
    return true;
}
