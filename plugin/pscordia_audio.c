/*
 * PSCordia In-Game Audio Bridge (GoldHEN PRX Plugin)
 *
 * Firmware-agnostic MIT-licensed freestanding C11 plugin loaded into CUSA games
 * by GoldHEN Plugins Loader. Opens a 48 kHz S16 stereo libSceAudioOut port
 * inside the foreground game process and connects to PSCD00002's AudioFrameServer
 * on 127.0.0.1:41909 using the PSAU / PSAF / PSAI lease protocol.
 */

#include "pscordia_audio_host.h"

#include <stdatomic.h>

_Static_assert(sizeof(PscNotifReq) == 3120, "Orbis notification struct must be 3120 bytes");
_Static_assert(sizeof(struct psc_pollfd) == 8, "pollfd must be 8 bytes");
_Static_assert(sizeof(struct psc_sockaddr_in) == 16, "sockaddr_in must be 16 bytes");
_Static_assert(sizeof(struct psc_timeval) == 16, "timeval must be 16 bytes");

#define PSC_BRIDGE_PORT         41909u
#define PSC_MAGIC_PSAU          0x50534155u
#define PSC_MAGIC_PSAF          0x46415350u
#define PSC_MAGIC_PSAI          0x49415350u

#define PSC_SYSMOD_AUDIOOUT     0x80000001u
#define PSC_AUDIO_NOT_STARTED   0x8026000Fu
#define PSC_AUDIO_USER_SYSTEM   0xFF
#define PSC_AUDIO_PORT_MAIN     0
#define PSC_AUDIO_PORT_VOICE    2
#define PSC_AUDIO_PORT_PERSONAL 3
#define PSC_AUDIO_PORT_AUX      127
#define PSC_AUDIO_FMT_S16_ST    1u
#define PSC_AUDIO_ATTR_MIX_TO_MAIN 0x20000u
#define PSC_AUDIO_RATE          48000u
#define PSC_HW_GRAIN_FRAMES     256u
#define PSC_MAX_RX_FRAMES       1024u
#define PSC_ACCUM_CAP_FRAMES    2048u

#define PSC_SEND_BUDGET_MS      60u
#define PSC_CONNECT_TIMEOUT_MS  300u

/* ---- Lifecycle state machine (PRX-1) ---- */
enum {
    PSC_STOPPED  = 0,
    PSC_STARTING = 1,
    PSC_RUNNING  = 2,
    PSC_STOPPING = 3
};

#ifndef PSC_PRX_HOST_TEST
/* ---- Orbis kernel & system imports (direct-linked, no /system/common/lib loads) ---- */
struct psc_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

int32_t getpid(void);
int32_t clock_gettime(int32_t clk_id, struct psc_timespec* tp);
int32_t sceKernelGetAppInfo(int32_t pid, PscAppInfo* info);
int32_t sceKernelSendNotificationRequest(int32_t device, PscNotifReq* req, size_t size, int32_t blocking);
int32_t sceKernelUsleep(uint32_t usec);
int32_t scePthreadCreate(PscPthread* thread, const void* attr, void* (*entry)(void*), void* arg, const char* name);
int32_t scePthreadJoin(PscPthread thread, void** value_ptr);

int32_t sceSysmoduleLoadModuleInternal(uint32_t id);
int32_t sceUserServiceInitialize(void* params);
int32_t sceUserServiceGetLoginUserIdList(int32_t* ids);

int32_t sceAudioOutInit(void);
int32_t sceAudioOutOpen(int32_t user_id, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param);
int32_t sceAudioOutSetVolume(int32_t handle, int32_t flag, int32_t* vol);
int32_t sceAudioOutOutput(int32_t handle, const void* ptr);
int32_t sceAudioOutClose(int32_t handle);

int32_t socket(int32_t domain, int32_t type, int32_t protocol);
int32_t connect(int32_t fd, const struct psc_sockaddr* addr, uint32_t addrlen);
int32_t fcntl(int32_t fd, int32_t cmd, int32_t arg);
int64_t send(int32_t fd, const void* buf, size_t len, int32_t flags);
int64_t recv(int32_t fd, void* buf, size_t len, int32_t flags);
int32_t setsockopt(int32_t fd, int32_t level, int32_t optname, const void* optval, uint32_t optlen);
int32_t getsockopt(int32_t fd, int32_t level, int32_t optname, void* optval, uint32_t* optlen);
int32_t poll(struct psc_pollfd* fds, uint32_t nfds, int32_t timeout);
int32_t shutdown(int32_t fd, int32_t how);
int32_t close(int32_t fd);
int32_t* __error(void);

#define PSC_AF_INET             2
#define PSC_SOCK_STREAM         1
#define PSC_IPPROTO_TCP         6
#define PSC_TCP_NODELAY         1
#define PSC_SOL_SOCKET          0xFFFF
#define PSC_SO_NOSIGPIPE        0x0800
#define PSC_SO_SNDTIMEO         0x1005
#define PSC_SO_RCVTIMEO         0x1006
#define PSC_SO_ERROR            0x1007
#define PSC_MSG_NOSIGNAL        0x20000
#define PSC_F_GETFL             3
#define PSC_F_SETFL             4
#define PSC_O_NONBLOCK          0x0004
#define PSC_ERR_EINTR           4
#define PSC_ERR_EAGAIN          35
#define PSC_ERR_EWOULDBLOCK     35
#define PSC_ERR_EINPROGRESS     36
#define PSC_POLLIN              0x0001
#define PSC_POLLOUT             0x0004
#define PSC_POLLERR             0x0008
#define PSC_POLLHUP             0x0010
#define PSC_POLLNVAL            0x0020
#define PSC_SHUT_RDWR           2

static uint64_t psc_orbis_now_ms(void) {
    struct psc_timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    if (clock_gettime(4 /* FreeBSD/Orbis CLOCK_MONOTONIC */, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
    }
    return 0;
}

static int32_t psc_orbis_errno(void) {
    int32_t* ep = __error();
    return ep ? *ep : 0;
}

static int32_t psc_getpid(void) { return getpid(); }
static int32_t psc_get_app_info(int32_t pid, PscAppInfo* info) { return sceKernelGetAppInfo(pid, info); }
static int32_t psc_send_notif(int32_t dev, PscNotifReq* req, size_t sz, int32_t blk) { return sceKernelSendNotificationRequest(dev, req, sz, blk); }
static int32_t psc_usleep(uint32_t us) { return sceKernelUsleep(us); }
static uint64_t psc_now_ms(void) { return psc_orbis_now_ms(); }
static int32_t psc_thread_create(PscPthread* t, const void* a, void* (*e)(void*), void* arg, const char* n) { return scePthreadCreate(t, a, e, arg, n); }
static int32_t psc_thread_join(PscPthread t, void** v) { return scePthreadJoin(t, v); }
static int32_t psc_sysmod_load(uint32_t id) { return sceSysmoduleLoadModuleInternal(id); }
static int32_t psc_user_init(void* p) { return sceUserServiceInitialize(p); }
static int32_t psc_user_list(int32_t* ids) { return sceUserServiceGetLoginUserIdList(ids); }
static int32_t psc_aud_init(void) { return sceAudioOutInit(); }
static int32_t psc_aud_open(int32_t u, int32_t t, int32_t idx, uint32_t len, uint32_t f, uint32_t p) { return sceAudioOutOpen(u, t, idx, len, f, p); }
static int32_t psc_aud_vol(int32_t h, int32_t fl, int32_t* v) { return sceAudioOutSetVolume(h, fl, v); }
/* Never import/call sceAudioOutGetPortState on PS4: hard-crashes (CE-34878-0) on FW 9.00/10.x (see 0d5a7ec). */
static int32_t psc_aud_state(int32_t h, void* st) { (void)h; (void)st; return -1; }
static int32_t psc_aud_out(int32_t h, const void* p) { return sceAudioOutOutput(h, p); }
static int32_t psc_aud_close(int32_t h) { return sceAudioOutClose(h); }
static int32_t psc_sock(int32_t d, int32_t t, int32_t p) { return socket(d, t, p); }
static int32_t psc_conn(int32_t fd, const struct psc_sockaddr* a, uint32_t l) { return connect(fd, a, l); }
static int32_t psc_fcntl(int32_t fd, int32_t cmd, int32_t arg) { return fcntl(fd, cmd, arg); }
static int64_t psc_send_raw(int32_t fd, const void* b, size_t l, int32_t f) { return send(fd, b, l, f); }
static int64_t psc_recv_raw(int32_t fd, void* b, size_t l, int32_t f) { return recv(fd, b, l, f); }
static int32_t psc_setsockopt(int32_t fd, int32_t lv, int32_t op, const void* v, uint32_t ol) { return setsockopt(fd, lv, op, v, ol); }
static int32_t psc_getsockopt(int32_t fd, int32_t lv, int32_t op, void* v, uint32_t* ol) { return getsockopt(fd, lv, op, v, ol); }
static int32_t psc_poll_raw(struct psc_pollfd* fds, uint32_t n, int32_t ms) { return poll(fds, n, ms); }
static int32_t psc_shutdown(int32_t fd, int32_t how) { return shutdown(fd, how); }
static int32_t psc_close(int32_t fd) { return close(fd); }
static int32_t psc_errno(void) { return psc_orbis_errno(); }
static uint16_t psc_target_port(void) { return PSC_BRIDGE_PORT; }
static int32_t psc_eintr(void) { return PSC_ERR_EINTR; }
static int32_t psc_eagain(void) { return PSC_ERR_EAGAIN; }
static int32_t psc_ewouldblock(void) { return PSC_ERR_EWOULDBLOCK; }
static int32_t psc_einprogress(void) { return PSC_ERR_EINPROGRESS; }
static int32_t psc_f_getfl(void) { return PSC_F_GETFL; }
static int32_t psc_f_setfl(void) { return PSC_F_SETFL; }
static int32_t psc_o_nonblock(void) { return PSC_O_NONBLOCK; }
static int32_t psc_af_inet(void) { return PSC_AF_INET; }
static int32_t psc_sock_stream(void) { return PSC_SOCK_STREAM; }
static int32_t psc_ipproto_tcp(void) { return PSC_IPPROTO_TCP; }
static int32_t psc_tcp_nodelay(void) { return PSC_TCP_NODELAY; }
static int32_t psc_sol_socket(void) { return PSC_SOL_SOCKET; }
static int32_t psc_so_error(void) { return PSC_SO_ERROR; }
static int32_t psc_msg_nosignal(void) { return PSC_MSG_NOSIGNAL; }
static int16_t psc_poll_in(void) { return PSC_POLLIN; }
static int16_t psc_poll_out(void) { return PSC_POLLOUT; }
static int16_t psc_poll_err(void) { return PSC_POLLERR; }
static int16_t psc_poll_hup(void) { return PSC_POLLHUP; }
static int16_t psc_poll_nval(void) { return PSC_POLLNVAL; }

/* Hidden freestanding memory primitives so compiler-generated calls stay internal (PRX-3). */
__attribute__((visibility("hidden"))) void* memset(void* dst, int val, size_t n) {
    uint8_t* p = (uint8_t*)dst;
    for (size_t i = 0; i < n; ++i) {
        p[i] = (uint8_t)val;
    }
    return dst;
}

__attribute__((visibility("hidden"))) void* memcpy(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (size_t i = 0; i < n; ++i) {
        d[i] = s[i];
    }
    return dst;
}

__attribute__((visibility("hidden"))) void* memmove(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    if ((uintptr_t)d < (uintptr_t)s) {
        for (size_t i = 0; i < n; ++i) {
            d[i] = s[i];
        }
    } else if ((uintptr_t)d > (uintptr_t)s) {
        for (size_t i = n; i > 0; --i) {
            d[i - 1] = s[i - 1];
        }
    }
    return dst;
}

#else
static const PscPrxHostOps* g_ops = NULL;
void psc_prx_set_host_ops(const PscPrxHostOps* ops) { g_ops = ops; }
#define PSC_SHUT_RDWR 2

static int32_t psc_getpid(void) { return g_ops->getpid(); }
static int32_t psc_get_app_info(int32_t pid, PscAppInfo* info) { return g_ops->get_app_info(pid, info); }
static int32_t psc_send_notif(int32_t dev, PscNotifReq* req, size_t sz, int32_t blk) { return g_ops->send_notification(dev, req, sz, blk); }
static int32_t psc_usleep(uint32_t us) { return g_ops->usleep(us); }
static uint64_t psc_now_ms(void) { return g_ops->now_ms(); }
static int32_t psc_thread_create(PscPthread* t, const void* a, void* (*e)(void*), void* arg, const char* n) { return g_ops->pthread_create(t, a, e, arg, n); }
static int32_t psc_thread_join(PscPthread t, void** v) { return g_ops->pthread_join(t, v); }
static int32_t psc_sysmod_load(uint32_t id) { return g_ops->sysmod_load_internal(id); }
static int32_t psc_user_init(void* p) { return g_ops->user_service_init(p); }
static int32_t psc_user_list(int32_t* ids) { return g_ops->user_service_get_login_list(ids); }
static int32_t psc_aud_init(void) { return g_ops->audio_out_init(); }
static int32_t psc_aud_open(int32_t u, int32_t t, int32_t idx, uint32_t len, uint32_t f, uint32_t p) { return g_ops->audio_out_open(u, t, idx, len, f, p); }
static int32_t psc_aud_vol(int32_t h, int32_t fl, int32_t* v) { return g_ops->audio_out_set_volume(h, fl, v); }
static int32_t psc_aud_state(int32_t h, void* st) { return g_ops->audio_out_get_port_state(h, st); }
static int32_t psc_aud_out(int32_t h, const void* p) { return g_ops->audio_out_output(h, p); }
static int32_t psc_aud_close(int32_t h) { return g_ops->audio_out_close(h); }
static int32_t psc_sock(int32_t d, int32_t t, int32_t p) { return g_ops->sock_open(d, t, p); }
static int32_t psc_conn(int32_t fd, const struct psc_sockaddr* a, uint32_t l) { return g_ops->sock_connect(fd, a, l); }
static int32_t psc_fcntl(int32_t fd, int32_t cmd, int32_t arg) { return g_ops->sock_fcntl(fd, cmd, arg); }
static int64_t psc_send_raw(int32_t fd, const void* b, size_t l, int32_t f) { return g_ops->sock_send(fd, b, l, f); }
static int64_t psc_recv_raw(int32_t fd, void* b, size_t l, int32_t f) { return g_ops->sock_recv(fd, b, l, f); }
static int32_t psc_setsockopt(int32_t fd, int32_t lv, int32_t op, const void* v, uint32_t ol) { return g_ops->sock_setsockopt(fd, lv, op, v, ol); }
static int32_t psc_getsockopt(int32_t fd, int32_t lv, int32_t op, void* v, uint32_t* ol) { return g_ops->sock_getsockopt(fd, lv, op, v, ol); }
static int32_t psc_poll_raw(struct psc_pollfd* fds, uint32_t n, int32_t ms) { return g_ops->sock_poll(fds, n, ms); }
static int32_t psc_shutdown(int32_t fd, int32_t how) { return g_ops->sock_shutdown(fd, how); }
static int32_t psc_close(int32_t fd) { return g_ops->sock_close(fd); }
static int32_t psc_errno(void) { return g_ops->get_errno(); }
static uint16_t psc_target_port(void) { return g_ops->bridge_port ? g_ops->bridge_port : PSC_BRIDGE_PORT; }
static int32_t psc_eintr(void) { return g_ops->err_eintr; }
static int32_t psc_eagain(void) { return g_ops->err_eagain; }
static int32_t psc_ewouldblock(void) { return g_ops->err_ewouldblock; }
static int32_t psc_einprogress(void) { return g_ops->err_einprogress; }
static int32_t psc_f_getfl(void) { return g_ops->f_getfl; }
static int32_t psc_f_setfl(void) { return g_ops->f_setfl; }
static int32_t psc_o_nonblock(void) { return g_ops->o_nonblock; }
static int32_t psc_af_inet(void) { return g_ops->af_inet; }
static int32_t psc_sock_stream(void) { return g_ops->sock_stream; }
static int32_t psc_ipproto_tcp(void) { return g_ops->ipproto_tcp; }
static int32_t psc_tcp_nodelay(void) { return g_ops->tcp_nodelay; }
static int32_t psc_sol_socket(void) { return g_ops->sol_socket; }
static int32_t psc_so_error(void) { return g_ops->so_error; }
static int32_t psc_msg_nosignal(void) { return g_ops->msg_nosignal; }
static int16_t psc_poll_in(void) { return g_ops->poll_in; }
static int16_t psc_poll_out(void) { return g_ops->poll_out; }
static int16_t psc_poll_err(void) { return g_ops->poll_err; }
static int16_t psc_poll_hup(void) { return g_ops->poll_hup; }
static int16_t psc_poll_nval(void) { return g_ops->poll_nval; }
#endif

/* ---- Static memory helpers ---- */
static void psc_zero(void* dst, size_t n) {
    uint8_t* p = (uint8_t*)dst;
    for (size_t i = 0; i < n; ++i) {
        p[i] = 0;
    }
}

static void psc_copy(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (size_t i = 0; i < n; ++i) {
        d[i] = s[i];
    }
}

static void psc_move_left(int16_t* buf, size_t drop_samples, size_t total_samples) {
    size_t keep = total_samples - drop_samples;
    for (size_t i = 0; i < keep; ++i) {
        buf[i] = buf[i + drop_samples];
    }
}

static uint16_t psc_bswap16(uint16_t v) {
    return (uint16_t)((v << 8) | (v >> 8));
}

static uint32_t psc_bswap32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) |
           ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8) |
           ((v & 0xFF000000u) >> 24);
}

static int psc_is_cusa_game(const char* tid) {
    if (tid[0] != 'C' || tid[1] != 'U' || tid[2] != 'S' || tid[3] != 'A') {
        return 0;
    }
    for (int i = 4; i < 9; ++i) {
        if (tid[i] < '0' || tid[i] > '9') {
            return 0;
        }
    }
    return 1;
}

/* ---- Synchronized static plugin state (zero heap allocation) ---- */
static _Atomic int g_state = PSC_STOPPED;
static _Atomic int g_stop_req = 0;
static _Atomic int g_fd_lock = 0;
static int32_t g_active_fd = -1;
static uint32_t g_active_gen = 0;
static PscPthread g_thread = NULL;

static PscNotifReq g_notif;
static PscNotifReq g_active_notif;
static PscAppInfo g_app_info;
static uint8_t g_port_state[64] __attribute__((aligned(8)));
static int16_t g_rx_buf[PSC_MAX_RX_FRAMES * 2u];
static int16_t g_accum[PSC_ACCUM_CAP_FRAMES * 2u];
static int16_t g_hw_bufs[2][PSC_HW_GRAIN_FRAMES * 2u] __attribute__((aligned(64)));

static int psc_should_stop(void) {
    return atomic_load_explicit(&g_stop_req, memory_order_acquire) != 0;
}

static void psc_fd_lock_acquire(void) {
    while (atomic_exchange_explicit(&g_fd_lock, 1, memory_order_acquire) != 0) {
        /* short bounded spin; held only around fd store/clear/shutdown */
    }
}

static void psc_fd_lock_release(void) {
    atomic_store_explicit(&g_fd_lock, 0, memory_order_release);
}

static uint32_t psc_publish_active_fd(int32_t fd) {
    psc_fd_lock_acquire();
    uint32_t gen = ++g_active_gen;
    g_active_fd = fd;
    psc_fd_lock_release();
    return gen;
}

static void psc_clear_active_fd(uint32_t gen) {
    psc_fd_lock_acquire();
    if (g_active_gen == gen) {
        g_active_fd = -1;
    }
    psc_fd_lock_release();
}

static void psc_shutdown_active_fd(void) {
    psc_fd_lock_acquire();
    int32_t fd = g_active_fd;
    if (fd >= 0) {
        psc_shutdown(fd, PSC_SHUT_RDWR);
    }
    psc_fd_lock_release();
}

static void psc_sleep_interruptible_ms(uint32_t total_ms) {
    uint32_t done = 0;
    while (!psc_should_stop() && done < total_ms) {
        uint32_t step = (total_ms - done > 25u) ? 25u : (total_ms - done);
        psc_usleep(step * 1000u);
        done += step;
    }
}

static void psc_send_notification_buf(PscNotifReq* req, const char* msg) {
    psc_zero(req, sizeof(*req));
    req->type = 0;
    req->target_id = -1;
    req->use_icon = 1;
    for (size_t i = 0; msg[i] && i + 1u < sizeof(req->message); ++i) {
        req->message[i] = msg[i];
    }
    const char* icon = "cxml://psnotification/tex_icon_system";
    for (size_t i = 0; icon[i] && i + 1u < sizeof(req->icon_uri); ++i) {
        req->icon_uri[i] = icon[i];
    }
    psc_send_notif(0, req, sizeof(*req), 0);
}

static void psc_send_notification(const char* msg) {
    psc_send_notification_buf(&g_notif, msg);
}

static void* psc_notify_active_worker(void* arg) {
    (void)arg;
    psc_send_notification_buf(&g_active_notif, "PSCordia: Audio In-Game activo");
    return NULL;
}

static int psc_is_transient_io_err(int32_t err) {
    return err == psc_eagain() || err == psc_ewouldblock();
}

static int psc_send_all(int32_t fd, const uint8_t* data, size_t len, int is_nonblock) {
    size_t sent = 0;
    const uint64_t deadline = psc_now_ms() + PSC_SEND_BUDGET_MS;
    while (sent < len && !psc_should_stop()) {
        if (!is_nonblock) {
            uint64_t now = psc_now_ms();
            if (now >= deadline) {
                return 0;
            }
            struct psc_pollfd pfd;
            pfd.fd = fd;
            pfd.events = psc_poll_out();
            pfd.revents = 0;
            uint64_t rem = deadline - now;
            int32_t wait_ms = (rem > 15u) ? 15 : (int32_t)rem;
            int32_t prc = psc_poll_raw(&pfd, 1u, wait_ms);
            if (prc < 0) {
                if (psc_errno() == psc_eintr()) {
                    continue;
                }
                return 0;
            }
            if (prc == 0) {
                continue;
            }
            if ((pfd.revents & (psc_poll_err() | psc_poll_hup() | psc_poll_nval())) != 0) {
                return 0;
            }
        }
        int64_t n = psc_send_raw(fd, data + sent, len - sent, psc_msg_nosignal());
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0) {
            int32_t err = psc_errno();
            if (err == psc_eintr()) {
                continue;
            }
            if (psc_is_transient_io_err(err)) {
                uint64_t now = psc_now_ms();
                if (now >= deadline) {
                    return 0;
                }
                struct psc_pollfd pfd;
                pfd.fd = fd;
                pfd.events = psc_poll_out();
                pfd.revents = 0;
                uint64_t rem = deadline - now;
                int32_t wait_ms = (rem > 15u) ? 15 : (int32_t)rem;
                int32_t prc = psc_poll_raw(&pfd, 1u, wait_ms);
                if (prc < 0 && psc_errno() != psc_eintr()) {
                    return 0;
                }
                if (prc > 0 && (pfd.revents & (psc_poll_err() | psc_poll_hup() | psc_poll_nval())) != 0) {
                    return 0;
                }
                continue;
            }
        }
        return 0;
    }
    return sent == len;
}

static int psc_send_ack(int32_t fd, uint32_t magic, uint32_t seq, int is_nonblock) {
    uint32_t pkt[2];
    pkt[0] = magic;
    pkt[1] = seq;
    return psc_send_all(fd, (const uint8_t*)pkt, sizeof(pkt), is_nonblock);
}

static void psc_fmt_diag_hex(char* out, size_t cap, const char* prefix, uint32_t v1, const char* mid, uint32_t v2) {
    static const char kHex[] = "0123456789ABCDEF";
    size_t pos = 0;
    for (size_t i = 0; prefix[i] && pos + 1u < cap; ++i) {
        out[pos++] = prefix[i];
    }
    for (int sh = 28; sh >= 0 && pos + 1u < cap; sh -= 4) {
        out[pos++] = kHex[(v1 >> sh) & 0xFu];
    }
    for (size_t i = 0; mid[i] && pos + 1u < cap; ++i) {
        out[pos++] = mid[i];
    }
    for (int sh = 28; sh >= 0 && pos + 1u < cap; sh -= 4) {
        out[pos++] = kHex[(v2 >> sh) & 0xFu];
    }
    if (pos < cap) {
        out[pos] = '\0';
    }
}

static int32_t psc_try_open_port(int32_t user_id,
                                 int32_t port_type,
                                 uint32_t param,
                                 int require_routed,
                                 int32_t* out_last_rc) {
    int32_t h = psc_aud_open(user_id, port_type, 0, PSC_HW_GRAIN_FRAMES, PSC_AUDIO_RATE, param);
    if ((uint32_t)h == PSC_AUDIO_NOT_STARTED) {
        (void)psc_aud_init();
        h = psc_aud_open(user_id, port_type, 0, PSC_HW_GRAIN_FRAMES, PSC_AUDIO_RATE, param);
    }
    if (h < 0) {
        if (out_last_rc) {
            *out_last_rc = h;
        }
        return h;
    }
    if (require_routed) {
        psc_zero(g_port_state, sizeof(g_port_state));
        int32_t st_rc = psc_aud_state(h, g_port_state);
        uint16_t st_out = 0;
        psc_copy(&st_out, g_port_state, sizeof(st_out));
        if (st_rc >= 0 && st_out == 0) {
            psc_aud_close(h);
            if (out_last_rc) {
                *out_last_rc = -1;
            }
            return -1;
        }
    }
    int32_t vols[8];
    for (int i = 0; i < 8; ++i) {
        vols[i] = 32768;
    }
    psc_aud_vol(h, 0x3, vols);

    /* Probe one silent grain before claiming bridge ownership (AUD-2). */
    psc_zero(g_hw_bufs[0], sizeof(g_hw_bufs[0]));
    int32_t probe_rc = psc_aud_out(h, g_hw_bufs[0]);
    if (probe_rc < 0) {
        psc_aud_close(h);
        if (out_last_rc) {
            *out_last_rc = probe_rc;
        }
        return -1;
    }
    return h;
}

static int32_t psc_open_game_audio_out_once(int32_t* out_last_rc) {
    /* Never call sceUserServiceInitialize(NULL) or sceAudioOutInit() upfront inside a game:
     * games may assert rc == 0 on their own init. Init AudioOut lazily on NOT_STARTED only. */
    (void)psc_sysmod_load(PSC_SYSMOD_AUDIOOUT);

    int32_t ids[4] = { -1, -1, -1, -1 };
    int32_t login_user = 0x10000000;
    if (psc_user_list(ids) >= 0) {
        for (int i = 0; i < 4; ++i) {
            if (ids[i] > 0) {
                login_user = ids[i];
                break;
            }
        }
    }

    int32_t h;
    /* 1. PERSONAL with MIX_TO_MAIN (routes cleanly on both DS4 3.5mm headsets & HDMI/TV). */
    h = psc_try_open_port(login_user, PSC_AUDIO_PORT_PERSONAL, PSC_AUDIO_FMT_S16_ST | PSC_AUDIO_ATTR_MIX_TO_MAIN, 1, out_last_rc);
    if (h >= 0) return h;
    /* 2. MAIN system user (routed; avoids silent VOICE on TV/HDMI setups without GetPortState). */
    h = psc_try_open_port(PSC_AUDIO_USER_SYSTEM, PSC_AUDIO_PORT_MAIN, PSC_AUDIO_FMT_S16_ST, 1, out_last_rc);
    if (h >= 0) return h;
    /* 3. VOICE (routed headset port). */
    h = psc_try_open_port(login_user, PSC_AUDIO_PORT_VOICE, PSC_AUDIO_FMT_S16_ST, 1, out_last_rc);
    if (h >= 0) return h;
    /* 4. Unrouted/relaxed fallbacks across MAIN, PERSONAL, AUX, VOICE. */
    h = psc_try_open_port(PSC_AUDIO_USER_SYSTEM, PSC_AUDIO_PORT_MAIN, PSC_AUDIO_FMT_S16_ST, 0, out_last_rc);
    if (h >= 0) return h;
    h = psc_try_open_port(login_user, PSC_AUDIO_PORT_MAIN, PSC_AUDIO_FMT_S16_ST, 0, out_last_rc);
    if (h >= 0) return h;
    h = psc_try_open_port(0x10000000, PSC_AUDIO_PORT_MAIN, PSC_AUDIO_FMT_S16_ST, 0, out_last_rc);
    if (h >= 0) return h;
    h = psc_try_open_port(login_user, PSC_AUDIO_PORT_PERSONAL, PSC_AUDIO_FMT_S16_ST, 0, out_last_rc);
    if (h >= 0) return h;
    h = psc_try_open_port(PSC_AUDIO_USER_SYSTEM, PSC_AUDIO_PORT_AUX, PSC_AUDIO_FMT_S16_ST, 0, out_last_rc);
    if (h >= 0) return h;
    return psc_try_open_port(login_user, PSC_AUDIO_PORT_VOICE, PSC_AUDIO_FMT_S16_ST, 0, out_last_rc);
}

static int32_t psc_connect_bridge(uint32_t* out_gen, int* out_nonblock, int32_t* out_step, int32_t* out_err) {
    if (out_nonblock) *out_nonblock = 0;
    if (out_step) *out_step = 1;
    if (out_err) *out_err = 0;
    int32_t fd = psc_sock(psc_af_inet(), psc_sock_stream(), 0);
    if (fd < 0) {
        if (out_err) *out_err = psc_errno();
        return -1;
    }

    if (out_step) *out_step = 2;
    /* Best-effort O_NONBLOCK: sandboxed PS4 retail games may reject fcntl with EACCES (0xD). */
    int is_nonblock = 0;
    int32_t flags = psc_fcntl(fd, psc_f_getfl(), 0);
    if (flags >= 0 && psc_fcntl(fd, psc_f_setfl(), flags | psc_o_nonblock()) >= 0) {
        is_nonblock = 1;
    }
    if (out_nonblock) *out_nonblock = is_nonblock;

    int32_t one = 1;
    /* Best-effort TCP_NODELAY, SO_NOSIGPIPE & socket timeouts: never abort bridge connect if a FW rejects them. */
    (void)psc_setsockopt(fd, psc_ipproto_tcp(), psc_tcp_nodelay(), &one, (uint32_t)sizeof(one));
#ifndef PSC_PRX_HOST_TEST
    (void)psc_setsockopt(fd, psc_sol_socket(), PSC_SO_NOSIGPIPE, &one, (uint32_t)sizeof(one));
    struct psc_timeval snd_tv;
    snd_tv.tv_sec = 0;
    snd_tv.tv_usec = 60000;
    (void)psc_setsockopt(fd, psc_sol_socket(), PSC_SO_SNDTIMEO, &snd_tv, (uint32_t)sizeof(snd_tv));
    struct psc_timeval rcv_tv;
    rcv_tv.tv_sec = 0;
    rcv_tv.tv_usec = 200000;
    (void)psc_setsockopt(fd, psc_sol_socket(), PSC_SO_RCVTIMEO, &rcv_tv, (uint32_t)sizeof(rcv_tv));
#endif

    uint32_t gen = psc_publish_active_fd(fd);
    *out_gen = gen;

    struct psc_sockaddr_in addr;
    psc_zero(&addr, sizeof(addr));
    addr.sin_len = (uint8_t)sizeof(addr);
    addr.sin_family = (uint8_t)psc_af_inet();
    addr.sin_port = psc_bswap16(psc_target_port());
    addr.sin_addr.s_addr = psc_bswap32(0x7F000001u);

    if (out_step) *out_step = 3;
    int32_t rc = psc_conn(fd, (const struct psc_sockaddr*)&addr, (uint32_t)sizeof(addr));
    if (rc != 0) {
        int32_t err = psc_errno();
        if (err != psc_einprogress() && err != psc_eintr()) {
            if (out_err) *out_err = err;
            psc_clear_active_fd(gen);
            psc_close(fd);
            return -1;
        }
        if (out_step) *out_step = 4;
        const uint64_t deadline = psc_now_ms() + PSC_CONNECT_TIMEOUT_MS;
        int connected = 0;
        int32_t last_err = 0;
        while (!psc_should_stop()) {
            uint64_t now = psc_now_ms();
            if (now >= deadline) {
                break;
            }
            uint64_t rem = deadline - now;
            int32_t wait_ms = (rem > 20u) ? 20 : (int32_t)rem;
            struct psc_pollfd pfd;
            pfd.fd = fd;
            pfd.events = psc_poll_out();
            pfd.revents = 0;
            int32_t prc = psc_poll_raw(&pfd, 1u, wait_ms);
            if (prc < 0) {
                last_err = psc_errno();
                if (last_err == psc_eintr()) {
                    continue;
                }
                break;
            }
            if (prc == 0) {
                continue;
            }
            int32_t so_err = 0;
            uint32_t so_len = (uint32_t)sizeof(so_err);
            if (psc_getsockopt(fd, psc_sol_socket(), psc_so_error(), &so_err, &so_len) == 0 && so_err == 0) {
                connected = 1;
            } else {
                last_err = (so_err != 0) ? so_err : psc_errno();
            }
            break;
        }
        if (!connected || psc_should_stop()) {
            if (out_err) *out_err = last_err;
            psc_clear_active_fd(gen);
            psc_close(fd);
            return -1;
        }
    }

    return fd;
}

static void* psc_audio_worker(void* arg) {
    (void)arg;

    psc_zero(&g_app_info, sizeof(g_app_info));
    if (psc_get_app_info(psc_getpid(), &g_app_info) != 0) {
        return NULL;
    }
    g_app_info.title_id[9] = '\0';
    if (!psc_is_cusa_game(g_app_info.title_id)) {
        return NULL;
    }

    psc_send_notification("PSCordia: Plugin de audio cargado");
    psc_sleep_interruptible_ms(3500u);

    int32_t out_h = -1;
    uint32_t open_backoff_ms = 250u;
    uint32_t net_backoff_ms = 100u;
    uint32_t open_fail_count = 0;
    uint32_t net_fail_count = 0;
    int reported_open_fail = 0;
    int reported_net_fail = 0;
    int buf_idx = 0;
    uint32_t idle_seq = 0;
    int announced_active = 0;
    PscPthread notif_th = NULL;

    while (!psc_should_stop()) {
        if (out_h < 0) {
            int32_t last_rc = 0;
            out_h = psc_open_game_audio_out_once(&last_rc);
            if (out_h < 0) {
                ++open_fail_count;
                if (open_fail_count == 4u && !reported_open_fail) {
                    reported_open_fail = 1;
                    char msg[96];
                    psc_fmt_diag_hex(msg, sizeof(msg), "PSCordia AudioOut err=0x", (uint32_t)last_rc, " cnt=0x", open_fail_count);
                    psc_send_notification(msg);
                }
                psc_sleep_interruptible_ms(open_backoff_ms);
                if (open_backoff_ms < 2000u) {
                    open_backoff_ms = (open_backoff_ms * 2u > 2000u) ? 2000u : (open_backoff_ms * 2u);
                }
                continue;
            }
            open_fail_count = 0;
            open_backoff_ms = 250u;
        }

        uint32_t fd_gen = 0;
        int fd_nonblock = 0;
        int32_t conn_step = 0;
        int32_t conn_err = 0;
        int32_t fd = psc_connect_bridge(&fd_gen, &fd_nonblock, &conn_step, &conn_err);
        if (fd < 0) {
            ++net_fail_count;
            if (net_fail_count == 4u && !reported_net_fail) {
                reported_net_fail = 1;
                char msg[96];
                psc_fmt_diag_hex(msg, sizeof(msg), "PSCordia Relay step=0x", (uint32_t)conn_step, " err=0x", (uint32_t)conn_err);
                psc_send_notification(msg);
            }
            psc_sleep_interruptible_ms(net_backoff_ms);
            if (net_backoff_ms < 500u) {
                net_backoff_ms = (net_backoff_ms * 2u > 500u) ? 500u : (net_backoff_ms * 2u);
            }
            continue;
        }
        net_fail_count = 0;

        if (!psc_send_ack(fd, PSC_MAGIC_PSAI, ++idle_seq, fd_nonblock)) {
            psc_clear_active_fd(fd_gen);
            psc_close(fd);
            psc_sleep_interruptible_ms(net_backoff_ms);
            continue;
        }

        uint8_t hdr_bytes[8];
        size_t hdr_got = 0;
        size_t body_expected = 0;
        size_t body_got = 0;
        int reading_body = 0;
        size_t accum_frames = 0;
        uint32_t total_played_frames = 0;
        int pcm_pending = 0;
        int out_failed = 0;
        int session_ok = 0;

        while (!psc_should_stop()) {
            struct psc_pollfd pfd;
            pfd.fd = fd;
            pfd.events = psc_poll_in();
            pfd.revents = 0;

            int32_t prc = psc_poll_raw(&pfd, 1u, 20);
            if (prc < 0) {
                if (psc_errno() == psc_eintr()) {
                    continue;
                }
                break;
            }
            if (prc == 0) {
                if (accum_frames > 0 && pcm_pending) {
                    size_t real_frames = accum_frames;
                    size_t copy_samples = real_frames * 2u;
                    psc_zero(g_hw_bufs[buf_idx], sizeof(g_hw_bufs[0]));
                    psc_copy(g_hw_bufs[buf_idx], g_accum, copy_samples * sizeof(int16_t));
                    accum_frames = 0;
                    if (psc_aud_out(out_h, g_hw_bufs[buf_idx]) < 0) {
                        out_failed = 1;
                        break;
                    }
                    buf_idx ^= 1;
                    pcm_pending = 0;
                    total_played_frames += (uint32_t)real_frames;
                    session_ok = 1;
                    if (!psc_send_ack(fd, PSC_MAGIC_PSAF, total_played_frames, fd_nonblock)) {
                        break;
                    }
                    if (!announced_active) {
                        announced_active = 1;
                        if (notif_th == NULL) {
                            (void)psc_thread_create(&notif_th, NULL, psc_notify_active_worker, NULL, "pscordia_ntf");
                        }
                    }
                } else if (!psc_send_ack(fd, PSC_MAGIC_PSAI, ++idle_seq, fd_nonblock)) {
                    break;
                }
                continue;
            }

            if ((pfd.revents & (psc_poll_err() | psc_poll_hup() | psc_poll_nval())) != 0) {
                break;
            }

            if ((pfd.revents & psc_poll_in()) != 0) {
                if (!reading_body) {
                    int64_t n = psc_recv_raw(fd, hdr_bytes + hdr_got, sizeof(hdr_bytes) - hdr_got, 0);
                    if (n == 0) {
                        break;
                    }
                    if (n < 0) {
                        int32_t err = psc_errno();
                        if (err == psc_eintr() || psc_is_transient_io_err(err)) {
                            continue;
                        }
                        break;
                    }
                    hdr_got += (size_t)n;
                    if (hdr_got == sizeof(hdr_bytes)) {
                        uint32_t hdr[2];
                        psc_copy(hdr, hdr_bytes, sizeof(hdr));
                        hdr_got = 0;
                        if (hdr[0] != PSC_MAGIC_PSAU || hdr[1] == 0u || hdr[1] > PSC_MAX_RX_FRAMES) {
                            break;
                        }
                        body_expected = (size_t)hdr[1] * 2u * sizeof(int16_t);
                        body_got = 0;
                        reading_body = 1;
                    }
                } else {
                    uint8_t* dst = (uint8_t*)g_rx_buf;
                    int64_t n = psc_recv_raw(fd, dst + body_got, body_expected - body_got, 0);
                    if (n == 0) {
                        break;
                    }
                    if (n < 0) {
                        int32_t err = psc_errno();
                        if (err == psc_eintr() || psc_is_transient_io_err(err)) {
                            continue;
                        }
                        break;
                    }
                    body_got += (size_t)n;
                    if (body_got == body_expected) {
                        size_t rx_frames = body_expected / (2u * sizeof(int16_t));
                        reading_body = 0;
                        body_got = 0;
                        body_expected = 0;

                        if (accum_frames + rx_frames > PSC_ACCUM_CAP_FRAMES) {
                            size_t drop = (accum_frames + rx_frames) - PSC_ACCUM_CAP_FRAMES;
                            if (drop >= accum_frames) {
                                accum_frames = 0;
                            } else {
                                psc_move_left(g_accum, drop * 2u, accum_frames * 2u);
                                accum_frames -= drop;
                            }
                        }

                        if (rx_frames <= PSC_ACCUM_CAP_FRAMES) {
                            psc_copy(g_accum + accum_frames * 2u, g_rx_buf, rx_frames * 2u * sizeof(int16_t));
                            accum_frames += rx_frames;
                            pcm_pending = 1;
                        }

                        int send_failed = 0;
                        while (accum_frames >= PSC_HW_GRAIN_FRAMES && !psc_should_stop()) {
                            psc_copy(g_hw_bufs[buf_idx], g_accum, PSC_HW_GRAIN_FRAMES * 2u * sizeof(int16_t));
                            if (accum_frames > PSC_HW_GRAIN_FRAMES) {
                                psc_move_left(g_accum, PSC_HW_GRAIN_FRAMES * 2u, accum_frames * 2u);
                            }
                            accum_frames -= PSC_HW_GRAIN_FRAMES;
                            if (psc_aud_out(out_h, g_hw_bufs[buf_idx]) < 0) {
                                out_failed = 1;
                                break;
                            }
                            buf_idx ^= 1;
                            total_played_frames += PSC_HW_GRAIN_FRAMES;
                            session_ok = 1;
                            if (!psc_send_ack(fd, PSC_MAGIC_PSAF, total_played_frames, fd_nonblock)) {
                                send_failed = 1;
                                break;
                            }
                            if (!announced_active) {
                                announced_active = 1;
                                if (notif_th == NULL) {
                                    (void)psc_thread_create(&notif_th, NULL, psc_notify_active_worker, NULL, "pscordia_ntf");
                                }
                            }
                        }
                        if (out_failed || send_failed) {
                            break;
                        }
                        pcm_pending = (accum_frames > 0) ? 1 : 0;
                    }
                }
            }
        }

        psc_clear_active_fd(fd_gen);
        psc_close(fd);

        if (out_failed) {
            /* Return ownership to daemon immediately and reopen AudioOut (AUD-2). */
            if (notif_th != NULL) {
                psc_thread_join(notif_th, NULL);
                notif_th = NULL;
            }
            psc_aud_close(out_h);
            out_h = -1;
            announced_active = 0;
            psc_sleep_interruptible_ms(open_backoff_ms);
            if (open_backoff_ms < 2000u) {
                open_backoff_ms = (open_backoff_ms * 2u > 2000u) ? 2000u : (open_backoff_ms * 2u);
            }
        } else {
            if (session_ok) {
                net_backoff_ms = 100u;
            }
            psc_sleep_interruptible_ms(net_backoff_ms);
            if (!session_ok && net_backoff_ms < 500u) {
                net_backoff_ms = (net_backoff_ms * 2u > 500u) ? 500u : (net_backoff_ms * 2u);
            }
        }
    }

    if (notif_th != NULL) {
        psc_thread_join(notif_th, NULL);
        notif_th = NULL;
    }
    if (out_h >= 0) {
        psc_aud_close(out_h);
    }
    return NULL;
}

static int32_t psc_start_worker(void) {
    int expected = PSC_STOPPED;
    if (!atomic_compare_exchange_strong_explicit(
            &g_state, &expected, PSC_STARTING, memory_order_acq_rel, memory_order_acquire)) {
        return 0;
    }
    atomic_store_explicit(&g_stop_req, 0, memory_order_release);
    psc_fd_lock_acquire();
    g_active_fd = -1;
    psc_fd_lock_release();
    g_thread = NULL;

    int32_t rc = psc_thread_create(&g_thread, NULL, psc_audio_worker, NULL, "pscordia_aud");
    if (rc != 0) {
        g_thread = NULL;
        atomic_store_explicit(&g_state, PSC_STOPPED, memory_order_release);
        return rc;
    }
    atomic_store_explicit(&g_state, PSC_RUNNING, memory_order_release);
    return 0;
}

static int32_t psc_stop_and_join(void) {
    for (;;) {
        int st = atomic_load_explicit(&g_state, memory_order_acquire);
        if (st == PSC_STOPPED) {
            return 0;
        }
        if (st == PSC_STARTING || st == PSC_STOPPING) {
            psc_usleep(1000u);
            continue;
        }
        if (atomic_compare_exchange_strong_explicit(
                &g_state, &st, PSC_STOPPING, memory_order_acq_rel, memory_order_acquire)) {
            atomic_store_explicit(&g_stop_req, 1, memory_order_release);
            psc_shutdown_active_fd();
            PscPthread th = g_thread;
            g_thread = NULL;
            if (th != NULL) {
                psc_thread_join(th, NULL);
            }
            atomic_store_explicit(&g_state, PSC_STOPPED, memory_order_release);
            return 0;
        }
    }
}

#ifndef PSC_PRX_HOST_TEST
/* ---- GoldHEN Plugin Metadata & Lifecycle Exports ---- */
#define PSC_PUBLIC __attribute__((visibility("default")))
#define PSC_WEAK_HIDDEN __attribute__((weak)) __attribute__((visibility("hidden")))

PSC_PUBLIC const char* g_pluginName = "pscordia_audio";
PSC_PUBLIC const char* g_pluginDesc = "PSCordia In-Game Discord Voice Audio Bridge";
PSC_PUBLIC const char* g_pluginAuth = "PSCordia";
PSC_PUBLIC uint32_t g_pluginVersion = 0x00010400u;

PSC_PUBLIC int32_t plugin_load(int32_t argc, const char* argv[]) {
    (void)argc;
    (void)argv;
    return psc_start_worker();
}

PSC_PUBLIC int32_t plugin_unload(int32_t argc, const char* argv[]) {
    (void)argc;
    (void)argv;
    return psc_stop_and_join();
}

PSC_WEAK_HIDDEN int32_t module_start(size_t args, const void* argp) {
    (void)args;
    (void)argp;
    return 0;
}

PSC_WEAK_HIDDEN int32_t module_stop(size_t args, const void* argp) {
    (void)args;
    (void)argp;
    return psc_stop_and_join();
}
#else
int32_t psc_prx_plugin_load(int32_t argc, const char* argv[]) {
    (void)argc;
    (void)argv;
    return psc_start_worker();
}

int32_t psc_prx_plugin_unload(int32_t argc, const char* argv[]) {
    (void)argc;
    (void)argv;
    return psc_stop_and_join();
}

int32_t psc_prx_module_stop(size_t args, const void* argp) {
    (void)args;
    (void)argp;
    return psc_stop_and_join();
}

int psc_prx_get_state(void) {
    return atomic_load_explicit(&g_state, memory_order_acquire);
}
#endif
