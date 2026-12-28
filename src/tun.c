/*
 *
 * Copyright (c) OpenIPC  https://openipc.org  MIT License
 *
 * tun.c — TUN device creation and I/O (Linux / macOS / Windows WinTUN)
 *
 */

#include "tun.h"
#include "util.h"
#include "log.h"
#include "camex.h"
#include "offload.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#ifndef _WIN32
#include <unistd.h>
#endif

#if !defined(_WIN32) && !defined(__APPLE__)
#include <arpa/inet.h>
#include <linux/if_tun.h>
#include <sys/uio.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#elif defined(__APPLE__)
#include <arpa/inet.h>
#include <net/if.h>
#include <net/if_utun.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/kern_control.h>
/* SYSPROTO_CONTROL may not be in newer macOS SDKs; fallback to value 2 */
#ifndef SYSPROTO_CONTROL
#define SYSPROTO_CONTROL 2
#endif
#endif

#ifdef _WIN32
#include "wintun.h"
#include "tapwin.h"
#include <process.h>   /* _beginthreadex */
#if !defined(EWOULDBLOCK) && defined(WSAEWOULDBLOCK)
#define EWOULDBLOCK WSAEWOULDBLOCK
#endif
#endif

#ifdef _WIN32
intptr_t tun_fd = -1;
#else
int tun_fd = -1;
#endif
char tun_name[IFNAMSIZ];
static int tun_from_env = 0; /* 1 = fd was passed via CAMEX_TUN_FD */
static int tun_inherited = 0; /* 1 = that fd came from CAMEX_TUN_FD itself */
#ifndef _WIN32
/* 1 = the interface outlives our fd (/dev/camex of camex.ko, #99): closing
 * it does not remove the interface, so its address and flags are ours to
 * clear */
static int tun_persistent = 0;
#endif

/* Accept a TUN fd from environment variable CAMEX_TUN_FD (Android VpnService).
 * Returns the accepted fd number or -1 if not set / invalid. */
int tun_accept_fd(void)
{
    const char *env;
    long fd;

    env = getenv("CAMEX_TUN_FD");
    if (env == NULL || *env == '\0') {
        return -1;
    }

    errno = 0;
    fd = strtol(env, NULL, 10);
    if (errno != 0 || fd < 0 || fd != (int)fd) {
        return -1;
    }

    tun_fd = (int)fd;
    tun_from_env = 1;
    tun_inherited = 1;
    /* The main loop drains the TUN fd until EAGAIN: it must not block */
    if (set_fd_nonblocking(tun_fd) != 0) {
        print_errno_message(LOG_WARNING, "fcntl(O_NONBLOCK) on CAMEX_TUN_FD");
    }
    snprintf(tun_name, sizeof(tun_name), "camex-android");
    log_message(LOG_INFO, "TUN backend: fd %d from environment (Android VpnService)", (int)fd);
    return tun_fd;
}

static camex_tun_provider_t tun_provider = NULL;
static void *tun_provider_ctx = NULL;

void tun_set_provider(camex_tun_provider_t provider, void *ctx)
{
    tun_provider = provider;
    tun_provider_ctx = ctx;
}

int tun_open_provided(const char *local_ip, const char *netmask, int mtu,
                      const char routes[][32], uint8_t route_count)
{
    struct in_addr mask;
    uint32_t bits;
    int prefix = 0;
    int fd;

    if (tun_provider == NULL || local_ip == NULL || netmask == NULL ||
        inet_pton(AF_INET, netmask, &mask) != 1) {
        return -1;
    }
    for (bits = ntohl(mask.s_addr); bits & 0x80000000U; bits <<= 1) {
        ++prefix;
    }

    fd = tun_provider(local_ip, prefix, mtu, routes, route_count,
                      tun_provider_ctx);
    if (fd < 0) {
        log_message(LOG_ERR, "TUN provider failed for %s/%d", local_ip, prefix);
        return -1;
    }

    tun_fd = fd;
    tun_from_env = 1;
    if (set_fd_nonblocking(tun_fd) != 0) {
        print_errno_message(LOG_WARNING, "fcntl(O_NONBLOCK) on provided TUN");
    }
    snprintf(tun_name, sizeof(tun_name), "camex-provided");
    log_message(LOG_INFO, "TUN backend: fd %d from provider (%s/%d, mtu %d)",
                fd, local_ip, prefix, mtu);
    return tun_fd;
}

int tun_is_external(void)
{
    return tun_from_env;
}

int tun_is_inherited(void)
{
    return tun_inherited;
}

static int tun_l2 = 0;
static uint8_t tun_l2_mac[6];

void tun_set_l2(int l2, const uint8_t *mac)
{
    tun_l2 = l2 ? 1 : 0;
    if (l2 && mac != NULL) {
        memcpy(tun_l2_mac, mac, sizeof(tun_l2_mac));
    }
}

/* TUN offloads (offload.h): Linux, a TUN device camex makes itself */
#define CAMEX_IOC_VNET _IOW(0xCA, 1, int)   /* camex-k.c */
static int tun_offload_ok = 1;
#if defined(__linux__)
static int tun_vnet = 0;
/* camex.ko has write() only: writev() would reach it as two writes, so
 * header and packet go in one buffer */
static int tun_vnet_one_buffer = 0;
static offload_seg_t tun_seg;
/* Allocated when a device takes offloads (tun_offload_buffers()), so a
 * camex without them carries none of it: camex locks all its memory */
static offload_gro_t *tun_gro = NULL;
static uint8_t *tun_raw = NULL;   /* a TSO packet with its vnet header */

static int tun_offload_buffers(void)
{
    if (tun_gro == NULL) {
        tun_gro = calloc(1U, sizeof(*tun_gro));
    }
    if (tun_raw == NULL) {
        tun_raw = malloc(OFFLOAD_VNET_LEN + OFFLOAD_MAX);
    }
    return tun_gro != NULL && tun_raw != NULL ? 0 : -1;
}
#endif

void tun_set_offload(int on)
{
    tun_offload_ok = on ? 1 : 0;
}

#if !defined(_WIN32)
static void copy_ifreq_name(struct ifreq *req, const char *name)
{
    memset(req, 0, sizeof(*req));
    snprintf(req->ifr_name, sizeof(req->ifr_name), "%s", name);
}

static void reset_tun_backend(void)
{
    tun_name[0] = '\0';
    tun_persistent = 0;
}

#if !defined(__APPLE__)
#ifdef O_CLOEXEC
#define TUN_OPEN_CLOEXEC O_CLOEXEC  /* no child keeps camex.ko busy */
#else
#define TUN_OPEN_CLOEXEC 0
#endif

/* What disable_ipv6 was before we set it ('0'), to put back when the
 * interface outlives us (#103); 0 = nothing to put back */
static char tun_ipv6_was = 0;

static int tun_ipv6_path(char *path, size_t size, const char *ifname)
{
    return snprintf(path, size, "/proc/sys/net/ipv6/conf/%s/disable_ipv6",
                    ifname) < (int)size;
}

/* IPv4 only: no link-local address, router solicitations or MLD reports
 * from the interface into the tunnel. A kernel without IPv6 has no such
 * file: nothing to turn off */
static void tun_disable_ipv6(const char *ifname)
{
    char path[64];
    char cur = 0;
    int fd;

    tun_ipv6_was = 0;
    if (!tun_ipv6_path(path, sizeof(path), ifname)) {
        return;
    }
    fd = open(path, O_RDONLY | TUN_OPEN_CLOEXEC);
    if (fd < 0) {
        if (errno != ENOENT) {
            log_message(LOG_WARNING, "IPv6 stays on for %s: %s: %s", ifname,
                        path, strerror(errno));
        }
        return;
    }
    if (read(fd, &cur, 1) != 1) {
        /* Unknown before: changing it could not be undone, leave it */
        log_message(LOG_WARNING, "IPv6 stays on for %s: %s: unreadable",
                    ifname, path);
        close(fd);
        return;
    }
    close(fd);
    if (cur == '1') {
        return;     /* already off */
    }
    fd = open(path, O_WRONLY | TUN_OPEN_CLOEXEC);
    if (fd < 0 || write(fd, "1", 1) != 1) {
        log_message(LOG_WARNING, "IPv6 stays on for %s: %s: %s", ifname, path,
                    strerror(errno));
    } else if (cur == '0') {
        tun_ipv6_was = cur;
    }
    if (fd >= 0) {
        close(fd);
    }
}

/* Puts disable_ipv6 back as we found it: an interface that outlives us is
 * left as it was (a /dev/net/tun interface goes away anyway) */
static void tun_restore_ipv6(void)
{
    char path[64];
    int fd;

    if (tun_ipv6_was == 0 || tun_name[0] == '\0' ||
        !tun_ipv6_path(path, sizeof(path), tun_name)) {
        tun_ipv6_was = 0;
        return;
    }
    fd = open(path, O_WRONLY | TUN_OPEN_CLOEXEC);
    if (fd >= 0) {
        if (write(fd, &tun_ipv6_was, 1) != 1) {
            log_message(LOG_DEBUG, "disable_ipv6 of %s not put back", tun_name);
        }
        close(fd);
    }
    tun_ipv6_was = 0;
}
#endif

static void close_tun_creation(int sock, int fd)
{
#if !defined(__APPLE__)
    tun_restore_ipv6();
#endif
    if (sock >= 0) {
        close(sock);
    }
    if (fd >= 0) {
        close(fd);
    }
    reset_tun_backend();
}
#endif /* !_WIN32 */

#if defined(__APPLE__)
/* macOS: create utun interface via kernel control API */
static int tun_open_macos(void)
{
    struct sockaddr_ctl sc;
    struct ctl_info ctlInfo;
    socklen_t optlen;
    int unit;
    int fd;

    memset(&ctlInfo, 0, sizeof(ctlInfo));
    snprintf(ctlInfo.ctl_name, sizeof(ctlInfo.ctl_name), "%s",
             UTUN_CONTROL_NAME);

    fd = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
    if (fd < 0) {
        print_errno_message(LOG_ERR, "socket(PF_SYSTEM) for utun");
        return -1;
    }

    if (ioctl(fd, CTLIOCGINFO, &ctlInfo) < 0) {
        print_errno_message(LOG_ERR, "ioctl(CTLIOCGINFO) for utun");
        close(fd);
        return -1;
    }

    sc.sc_id = ctlInfo.ctl_id;
    sc.sc_len = sizeof(sc);
    sc.sc_family = AF_SYSTEM;
    sc.ss_sysaddr = SYSPROTO_CONTROL;
    sc.sc_unit = 0;  /* 0 = dynamic allocation */

    if (connect(fd, (struct sockaddr *)&sc, sizeof(sc)) < 0) {
        print_errno_message(LOG_ERR, "connect(utun)");
        close(fd);
        return -1;
    }

    /* Get the assigned unit number */
    optlen = sizeof(sc);
    if (getsockname(fd, (struct sockaddr *)&sc, &optlen) == 0) {
        unit = sc.sc_unit;
    } else {
        unit = 0;
    }

    snprintf(tun_name, sizeof(tun_name), "utun%d", unit);
    log_message(LOG_INFO, "TUN backend: %s (macOS utun)", tun_name);
    return fd;
}

/* macOS: configure interface IP/MTU and bring it up */
static int tun_configure_macos(int fd, const char *local_ip,
                               const char *netmask, int mtu)
{
    struct ifreq cfg;
    struct sockaddr_in *sin;
    int sock;
    int ret = -1;

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        print_errno_message(LOG_ERR, "socket for ifconfig");
        return -1;
    }

    copy_ifreq_name(&cfg, tun_name);
    sin = (struct sockaddr_in *)&cfg.ifr_addr;
    sin->sin_family = AF_INET;
    if (inet_pton(AF_INET, local_ip, &sin->sin_addr) != 1 ||
        ioctl(sock, SIOCSIFADDR, &cfg) < 0) {
        print_errno_message(LOG_ERR, "ioctl(SIOCSIFADDR)");
        goto done;
    }

    copy_ifreq_name(&cfg, tun_name);
    sin = (struct sockaddr_in *)&cfg.ifr_addr;
    sin->sin_family = AF_INET;
    if (inet_pton(AF_INET, netmask, &sin->sin_addr) != 1 ||
        ioctl(sock, SIOCSIFNETMASK, &cfg) < 0) {
        print_errno_message(LOG_ERR, "ioctl(SIOCSIFNETMASK)");
        goto done;
    }

    copy_ifreq_name(&cfg, tun_name);
    cfg.ifr_mtu = mtu;
    if (ioctl(sock, SIOCSIFMTU, &cfg) < 0) {
        print_errno_message(LOG_WARNING, "ioctl(SIOCSIFMTU)");
    }

    copy_ifreq_name(&cfg, tun_name);
    if (ioctl(sock, SIOCGIFFLAGS, &cfg) < 0) {
        print_errno_message(LOG_ERR, "ioctl(SIOCGIFFLAGS)");
        goto done;
    }

    cfg.ifr_flags |= IFF_UP | IFF_RUNNING;
    if (ioctl(sock, SIOCSIFFLAGS, &cfg) < 0) {
        print_errno_message(LOG_ERR, "ioctl(SIOCSIFFLAGS)");
        goto done;
    }

    ret = 0;
done:
    close(sock);
    return ret;
}
#endif /* __APPLE__ */

#ifdef _WIN32
/* WinTUN reader thread: waits for packets from WinTUN and forwards
 * them to a UDP signal socket so the main select() loop can work. */
struct wintun_thread_arg {
    WINTUN_SESSION_HANDLE sess;
    SOCKET signal_sock;
    volatile int *running;
};

static unsigned int __stdcall wintun_reader_thread(void *arg)
{
    struct wintun_thread_arg *a = (struct wintun_thread_arg *)arg;
    HANDLE wait_ev;
    BYTE *packet;
    DWORD packet_size;
    int ret;
    WINTUN_SESSION_HANDLE sess = a->sess;
    SOCKET sock = a->signal_sock;
    volatile int *thread_running = a->running;

    /* All values copied — free the malloc'd argument immediately */
    free(a);

    wait_ev = pWintunGetReadWaitEvent(sess);
    if (wait_ev == NULL) {
        log_message(LOG_ERR, "WinTUN: WintunGetReadWaitEvent failed");
        return 1;
    }

    while (*thread_running) {
        ret = WaitForSingleObject(wait_ev, 1000);
        if (ret == WAIT_TIMEOUT) {
            continue;
        }
        if (!*thread_running) {
            break;
        }
        /* Drain all available packets */
        for (;;) {
            packet = pWintunReceivePacket(sess, &packet_size);
            if (packet == NULL) {
                break;  /* no more packets */
            }
            /* Forward to UDP signal socket for main loop */
            /* the socket is connected to itself: send, not sendto */
            (void)send(sock, (const char *)packet, (int)packet_size, 0);
            pWintunReleaseReceivePacket(sess, packet);
        }
    }
    return 0;
}
#endif /* _WIN32 */

#ifdef _WIN32
/* Use netsh for IP/MTU config — avoids dependency on MIB_* structs
 * that are missing in older MinGW-w64 headers. */
static int set_ip_windows(const char *adapter_name,
                          const char *local_ip, const char *netmask_str,
                          int mtu)
{
    char cmd[512];
    int ret;

    /* Set IP, netmask, and bring interface up */
    snprintf(cmd, sizeof(cmd),
             "netsh interface ip set address name=\"%s\" "
             "static %s %s >nul 2>&1",
             adapter_name, local_ip, netmask_str);
    ret = system(cmd);
    if (ret != 0) {
        log_message(LOG_ERR,
                    "netsh set address of \"%s\" failed (%d): camex runs as "
                    "Administrator", adapter_name, ret);
        /* Continue anyway — interface may already have an address */
    }

    /* Set MTU */
    snprintf(cmd, sizeof(cmd),
             "netsh interface ipv4 set subinterface \"%s\" mtu=%d "
             "store=persist >nul 2>&1",
             adapter_name, mtu);
    ret = system(cmd);
    if (ret != 0) {
        log_message(LOG_WARNING,
                    "netsh set MTU of \"%s\" failed (%d)", adapter_name, ret);
    }

    return 0;
}
#endif

#ifdef _WIN32
/* A TAP network: a tap-windows6 adapter the user installed (tapwin.h),
 * named by --tun-dev or the first free one */
static int tun_create_tap_windows(const char *local_ip, const char *netmask,
                                  int mtu, const char *adapter)
{
    char name[256];
    int fd;

    if (local_ip == NULL || netmask == NULL || mtu <= 0) {
        return -1;
    }
    fd = tapwin_open(adapter, tun_l2_mac, name, sizeof(name));
    if (fd < 0) {
        return -1;
    }
    /* 0.0.0.0: a network without addresses, the adapter keeps its own
     * (DHCP from a bridged LAN, say); its MTU all the same */
    if (strcmp(local_ip, "0.0.0.0") != 0) {
        (void)set_ip_windows(name, local_ip, netmask, mtu);
    } else {
        char cmd[384];

        snprintf(cmd, sizeof(cmd),
                 "netsh interface ipv4 set subinterface \"%s\" mtu=%d "
                 "store=persist >nul 2>&1", name, mtu);
        if (system(cmd) != 0) {
            log_message(LOG_WARNING, "netsh set MTU of \"%s\" failed", name);
        }
    }
    tun_fd = (intptr_t)fd;
    snprintf(tun_name, sizeof(tun_name), "%s", name);
    return 0;
}
#endif

int tun_create_device(const char *local_ip, const char *netmask,
                      int mtu, const char *tun_dev_override)
{
#if defined(__APPLE__)
    if (tun_l2) {
        log_message(LOG_ERR, "TAP networks need a Linux or Windows client");
        return -1;
    }
#endif
#if defined(_WIN32)
    if (tun_l2) {
        tun_from_env = 0;
        return tun_create_tap_windows(local_ip, netmask, mtu,
                                      tun_dev_override);
    }
#endif
    (void)local_ip;
    (void)netmask;
    (void)mtu;
    tun_from_env = 0;   /* a device created here is ours to route */

#if defined(_WIN32)
    (void)tun_dev_override;
    WINTUN_ADAPTER_HANDLE adapter;
    SOCKET signal_sock;
    BOOL excl = TRUE;   /* SO_EXCLUSIVEADDRUSE of the signal socket */
    struct sockaddr_in signal_addr;
    int socklen;
    HANDLE thread_h;
    unsigned int thread_id;
    struct wintun_thread_arg *targ;

    if (local_ip == NULL || netmask == NULL || mtu <= 0) {
        return -1;
    }

    /* Load wintun.dll */
    if (wintun_load_dll() != 0) {
        log_message(LOG_ERR, "WinTUN: failed to load wintun.dll");
        return -1;
    }

    /* Create adapter */
    adapter = pWintunCreateAdapter(L"Camex", L"Camex", NULL);
    if (adapter == NULL) {
        log_message(LOG_ERR, "WinTUN: WintunCreateAdapter failed (%lu)",
                    (unsigned long)GetLastError());
        wintun_unload_dll();
        return -1;
    }
    g_wintun_adapter = adapter;
    log_message(LOG_INFO, "WinTUN: adapter 'Camex' created");

    /* Set IP address, netmask, MTU */
    if (set_ip_windows("Camex", local_ip, netmask, mtu) != 0) {
        log_message(LOG_ERR, "WinTUN: failed to configure IP/MTU");
        pWintunDeleteAdapter(adapter, TRUE);   /* created above */
        pWintunCloseAdapter(adapter);
        g_wintun_adapter = NULL;
        wintun_unload_dll();
        return -1;
    }

    /* Start session */
    g_wintun_sess = pWintunStartSession(adapter, WINTUN_MIN_RING_CAPACITY);
    if (g_wintun_sess == NULL) {
        log_message(LOG_ERR, "WinTUN: WintunStartSession failed (%lu)",
                    (unsigned long)GetLastError());
        pWintunDeleteAdapter(adapter, TRUE);   /* created above */
        pWintunCloseAdapter(adapter);
        g_wintun_adapter = NULL;
        wintun_unload_dll();
        return -1;
    }

    /* Create UDP signal socket for the reader thread */
    signal_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (signal_sock == INVALID_SOCKET) {
        log_message(LOG_ERR, "WinTUN: signal socket creation failed (%lu)",
                    (unsigned long)WSAGetLastError());
        pWintunEndSession(g_wintun_sess);
        g_wintun_sess = NULL;
        pWintunDeleteAdapter(adapter, TRUE);   /* created above */
        pWintunCloseAdapter(adapter);
        g_wintun_adapter = NULL;
        wintun_unload_dll();
        return -1;
    }

    /* Bind to localhost:0 */
    memset(&signal_addr, 0, sizeof(signal_addr));
    signal_addr.sin_family = AF_INET;
    signal_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    signal_addr.sin_port = 0;
    /* Its port for itself (no SO_REUSEADDR bind of another socket takes
     * its datagrams), and below connected to itself: only the reader
     * thread's packets come in, not a datagram another program on this
     * host sends to the port */
    if (setsockopt(signal_sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   (const char *)&excl, sizeof(excl)) != 0 ||
        bind(signal_sock, (struct sockaddr *)&signal_addr,
             sizeof(signal_addr)) < 0) {
        log_message(LOG_ERR, "WinTUN: signal socket bind failed (%lu)",
                    (unsigned long)WSAGetLastError());
        closesocket(signal_sock);
        pWintunEndSession(g_wintun_sess);
        g_wintun_sess = NULL;
        pWintunDeleteAdapter(adapter, TRUE);   /* created above */
        pWintunCloseAdapter(adapter);
        g_wintun_adapter = NULL;
        wintun_unload_dll();
        return -1;
    }

    /* Get the port we bound to */
    socklen = sizeof(signal_addr);
    if (getsockname(signal_sock, (struct sockaddr *)&signal_addr,
                    &socklen) != 0 ||
        connect(signal_sock, (struct sockaddr *)&signal_addr,
                socklen) != 0) {
        log_message(LOG_ERR, "WinTUN: signal socket connect failed (%lu)",
                    (unsigned long)WSAGetLastError());
        closesocket(signal_sock);
        pWintunEndSession(g_wintun_sess);
        g_wintun_sess = NULL;
        pWintunDeleteAdapter(adapter, TRUE);   /* created above */
        pWintunCloseAdapter(adapter);
        g_wintun_adapter = NULL;
        wintun_unload_dll();
        return -1;
    }

    /* Start the reader thread */
    g_wintun_running = 1;
    targ = (struct wintun_thread_arg *)malloc(sizeof(*targ));
    if (targ == NULL) {
        closesocket(signal_sock);
        pWintunEndSession(g_wintun_sess);
        g_wintun_sess = NULL;
        pWintunDeleteAdapter(adapter, TRUE);   /* created above */
        pWintunCloseAdapter(adapter);
        g_wintun_adapter = NULL;
        wintun_unload_dll();
        return -1;
    }
    targ->sess = g_wintun_sess;
    targ->signal_sock = signal_sock;
    targ->running = &g_wintun_running;

    thread_h = (HANDLE)_beginthreadex(NULL, 0, wintun_reader_thread,
                                       targ, 0, &thread_id);
    if (thread_h == NULL) {
        log_message(LOG_ERR, "WinTUN: failed to start reader thread");
        free(targ);
        closesocket(signal_sock);
        pWintunEndSession(g_wintun_sess);
        g_wintun_sess = NULL;
        pWintunDeleteAdapter(adapter, TRUE);   /* created above */
        pWintunCloseAdapter(adapter);
        g_wintun_adapter = NULL;
        wintun_unload_dll();
        return -1;
    }
    g_wintun_thread = thread_h;

    tun_fd = (intptr_t)signal_sock;
    /* The loop reads until there is nothing left (camex.c,
     * handle_tun_packet): a blocking socket would hold it there until the
     * next packet */
    if (set_fd_nonblocking((int)tun_fd) != 0) {
        log_message(LOG_WARNING, "WinTUN: signal socket not non-blocking (%d)",
                    WSAGetLastError());
    }
    snprintf(tun_name, sizeof(tun_name), "wintun0");
    log_message(LOG_INFO, "TUN backend: wintun (session %p, signal fd %" PRIdPTR ")",
                (void *)g_wintun_sess, tun_fd);
    return 0;
#elif defined(__APPLE__)
    int fd;

    if (local_ip == NULL || netmask == NULL || mtu <= 0) {
        return -1;
    }

    /* macOS: use utun kernel control */
    fd = tun_open_macos();
    if (fd < 0) {
        log_message(LOG_ERR, "Failed to create utun interface");
        return -1;
    }

    /* Configure IP/MTU/UP */
    if (tun_configure_macos(fd, local_ip, netmask, mtu) != 0) {
        close_tun_creation(-1, fd);
        return -1;
    }

    tun_fd = fd;
    if (set_fd_nonblocking(tun_fd) != 0) {
        print_errno_message(LOG_WARNING, "fcntl(O_NONBLOCK)");
    }
    return 0;
#else
    /* Linux: original implementation */
    struct ifreq ifr;
    struct ifreq cfg;
    struct sockaddr_in *sin;
    int fd = -1;
    int sock;
    int use_tunsetiff = 0;
    const char *devpath_used = NULL;
    static const char DEV_NET_TUN[] = "/dev/net/tun";
    static const char DEV_CAMEX[]   = "/dev/camex";
    const char *p;
    int offload_want;

    if (local_ip == NULL || netmask == NULL || mtu <= 0) {
        return -1;
    }
    /* A failure before tun_disable_ipv6() must not put back a value saved
     * for an earlier interface */
    tun_ipv6_was = 0;
    offload_want = tun_offload_ok && !tun_l2 && tun_offload_buffers() == 0;

    if (tun_dev_override != NULL && tun_dev_override[0] != '\0') {
        devpath_used = tun_dev_override;
        log_message(LOG_INFO, "TUN device override: %s", devpath_used);
        fd = open(devpath_used, O_RDWR | TUN_OPEN_CLOEXEC);
        if (fd < 0) {
            print_errno_message(LOG_ERR, "open(tun_dev)");
            return -1;
        }
    } else {
        fd = open(DEV_NET_TUN, O_RDWR | TUN_OPEN_CLOEXEC);
        if (fd >= 0) {
            copy_ifreq_name(&ifr, tun_l2 ? "tap%d" : "tun%d");
            ifr.ifr_flags = (short)((tun_l2 ? IFF_TAP : IFF_TUN) | IFF_NO_PI |
                                    (offload_want ? IFF_VNET_HDR : 0));
            if (ioctl(fd, TUNSETIFF, (void *)&ifr) >= 0) {
                devpath_used  = DEV_NET_TUN;
                use_tunsetiff = 1;
                snprintf(tun_name, sizeof(tun_name), "%s", ifr.ifr_name);
            } else {
                close(fd);
                fd = -1;
            }
        }

        if (fd < 0) {
            fd = open(DEV_CAMEX, O_RDWR | TUN_OPEN_CLOEXEC);
            if (fd < 0) {
                log_message(LOG_ERR,
                    "No TUN backend: /dev/net/tun and /dev/camex both failed; "
                    "load tun.ko or camex.ko");
                return -1;
            }
            devpath_used = DEV_CAMEX;
        }
    }

    if (!use_tunsetiff) {
        if (strcmp(devpath_used, DEV_NET_TUN) == 0) {
            copy_ifreq_name(&ifr, tun_l2 ? "tap%d" : "tun%d");
            ifr.ifr_flags = (short)((tun_l2 ? IFF_TAP : IFF_TUN) | IFF_NO_PI |
                                    (offload_want ? IFF_VNET_HDR : 0));
            if (ioctl(fd, TUNSETIFF, (void *)&ifr) < 0) {
                print_errno_message(LOG_ERR, "ioctl(TUNSETIFF)");
                close_tun_creation(-1, fd);
                return -1;
            }
            snprintf(tun_name, sizeof(tun_name), "%s", ifr.ifr_name);
            use_tunsetiff = 1;
        } else {
            p = strrchr(devpath_used, '/');
            strncpy(tun_name, (p != NULL) ? p + 1 : devpath_used,
                    sizeof(tun_name) - 1U);
            tun_name[sizeof(tun_name) - 1U] = '\0';
        }
    }

    /* Offloads: TCP of up to 64 KB at once both ways, checksums left to
     * camex (TSO, CSUM). The vnet header stays even if the kernel takes
     * none of them */
    tun_vnet = use_tunsetiff && offload_want;
    tun_vnet_one_buffer = 0;
    memset(&tun_seg, 0, sizeof(tun_seg));
    if (tun_gro != NULL) {
        tun_gro->len = 0U;
    }
    {
        /* One line for the device: which, and its offloads */
        const char *offloads = "offloads off";

        if (!use_tunsetiff && offload_want) {
            /* camex.ko: the same vnet header by its own ioctl (camex-k.c);
             * a module without it answers ENOTTY and stays as it was */
            int on = 1;

            if (ioctl(fd, CAMEX_IOC_VNET, &on) == 0) {
                tun_vnet = 1;
                tun_vnet_one_buffer = 1;
                offloads = "offloads on (camex.ko)";
            }
        } else if (tun_vnet) {
            unsigned int off = TUN_F_CSUM | TUN_F_TSO4 | TUN_F_TSO6 |
                               TUN_F_TSO_ECN;

            offloads = ioctl(fd, TUNSETOFFLOAD, off) < 0
                           ? "offloads not taken by the kernel"
                           : "offloads on";
        }
        log_message(LOG_INFO, "%s backend: %s (%s), %s",
                    tun_l2 ? "TAP" : "TUN", tun_name, devpath_used, offloads);
    }

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        print_errno_message(LOG_ERR, "socket(AF_INET, SOCK_DGRAM)");
        close_tun_creation(-1, fd);
        return -1;
    }

    /* A TAP device: an Ethernet interface (camex.ko only when loaded with
     * mode=tap), and the MAC the server gave */
    if (tun_l2) {
        copy_ifreq_name(&cfg, tun_name);
        if (ioctl(sock, SIOCGIFHWADDR, &cfg) < 0 ||
            cfg.ifr_hwaddr.sa_family != ARPHRD_ETHER) {
            log_message(LOG_ERR, "%s is not an Ethernet device: a TAP "
                        "network needs /dev/net/tun, or camex.ko loaded "
                        "with mode=tap", tun_name);
            close_tun_creation(sock, fd);
            return -1;
        }
        copy_ifreq_name(&cfg, tun_name);
        cfg.ifr_hwaddr.sa_family = ARPHRD_ETHER;
        memcpy(cfg.ifr_hwaddr.sa_data, tun_l2_mac, 6);
        if (ioctl(sock, SIOCSIFHWADDR, &cfg) < 0) {
            print_errno_message(LOG_ERR, "ioctl(SIOCSIFHWADDR)");
            close_tun_creation(sock, fd);
            return -1;
        }
    }

    /* 0.0.0.0: a TAP network without addresses (the interface gets
     * none from camex) */
    if (strcmp(local_ip, "0.0.0.0") != 0) {
        copy_ifreq_name(&cfg, tun_name);
        sin = (struct sockaddr_in *)&cfg.ifr_addr;
        sin->sin_family = AF_INET;
        if (inet_pton(AF_INET, local_ip, &sin->sin_addr) != 1 ||
            ioctl(sock, SIOCSIFADDR, &cfg) < 0) {
            print_errno_message(LOG_ERR, "ioctl(SIOCSIFADDR)");
            close_tun_creation(sock, fd);
            return -1;
        }

        copy_ifreq_name(&cfg, tun_name);
        sin = (struct sockaddr_in *)&cfg.ifr_netmask;
        sin->sin_family = AF_INET;
        if (inet_pton(AF_INET, netmask, &sin->sin_addr) != 1 ||
            ioctl(sock, SIOCSIFNETMASK, &cfg) < 0) {
            print_errno_message(LOG_ERR, "ioctl(SIOCSIFNETMASK)");
            close_tun_creation(sock, fd);
            return -1;
        }
    }

    copy_ifreq_name(&cfg, tun_name);
    cfg.ifr_mtu = mtu;
    if (ioctl(sock, SIOCSIFMTU, &cfg) < 0) {
        print_errno_message(LOG_WARNING, "ioctl(SIOCSIFMTU)");
    }

    tun_disable_ipv6(tun_name);     /* IPv4 only (#103) */

    copy_ifreq_name(&cfg, tun_name);
    if (ioctl(sock, SIOCGIFFLAGS, &cfg) < 0) {
        print_errno_message(LOG_ERR, "ioctl(SIOCGIFFLAGS)");
        close_tun_creation(sock, fd);
        return -1;
    }

    cfg.ifr_flags |= IFF_UP | IFF_RUNNING;
    if (ioctl(sock, SIOCSIFFLAGS, &cfg) < 0) {
        print_errno_message(LOG_ERR, "ioctl(SIOCSIFFLAGS)");
        close_tun_creation(sock, fd);
        return -1;
    }

    close(sock);
    tun_fd = fd;
    /* Only /dev/net/tun interfaces go away with their fd */
    tun_persistent = strcmp(devpath_used, DEV_NET_TUN) != 0;
    if (set_fd_nonblocking(tun_fd) != 0) {
        print_errno_message(LOG_WARNING, "fcntl(O_NONBLOCK)");
    }
    return 0;
#endif
}

#if !defined(_WIN32) && !defined(__APPLE__)
/* A persistent interface (#99) is left as we found it: no address (that
 * also drops its connected route) and down (the kernel drops the routes
 * through it). The routes from CONFIG are removed before this. */
static void tun_release_persistent(void)
{
    struct ifreq cfg;
    struct sockaddr_in *sin;
    int down = 0, unaddressed = 0;
    int sock = socket(AF_INET, SOCK_DGRAM, 0);

    if (sock < 0) {
        print_errno_message(LOG_WARNING, "socket(AF_INET, SOCK_DGRAM)");
        log_message(LOG_WARNING, "Interface %s left as it is", tun_name);
        return;
    }
    copy_ifreq_name(&cfg, tun_name);
    if (ioctl(sock, SIOCGIFFLAGS, &cfg) < 0) {
        print_errno_message(LOG_WARNING, "ioctl(SIOCGIFFLAGS)");
    } else {
        cfg.ifr_flags &= ~(IFF_UP | IFF_RUNNING);
        if (ioctl(sock, SIOCSIFFLAGS, &cfg) < 0) {
            print_errno_message(LOG_WARNING, "ioctl(SIOCSIFFLAGS)");
        } else {
            down = 1;
        }
    }
    /* Setting 0.0.0.0 removes the address (none left: nothing to do) */
    copy_ifreq_name(&cfg, tun_name);
    sin = (struct sockaddr_in *)&cfg.ifr_addr;
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(INADDR_ANY);
    if (ioctl(sock, SIOCSIFADDR, &cfg) == 0 || errno == EADDRNOTAVAIL) {
        unaddressed = 1;
    } else {
        print_errno_message(LOG_WARNING, "ioctl(SIOCSIFADDR 0.0.0.0)");
    }
    close(sock);
    if (down && unaddressed) {
        log_message(LOG_INFO, "Interface %s down, address removed", tun_name);
    } else {
        log_message(LOG_WARNING, "Interface %s: %s", tun_name,
                    down ? "down, but its address is still there"
                         : unaddressed ? "address removed, but it is still up"
                                       : "still up with its address");
    }
}
#endif

void tun_close_device(void)
{
    tun_from_env = 0;   /* the next run may open a different backend */
    tun_inherited = 0;
#if defined(_WIN32)
    if (tapwin_active()) {
        tapwin_close();   /* it closes its socket, tun_fd */
        tun_fd = -1;
        return;
    }
    /* Stop WinTUN reader thread */
    g_wintun_running = 0;
    if (g_wintun_thread != NULL) {
        WaitForSingleObject(g_wintun_thread, 3000);
        CloseHandle(g_wintun_thread);
        g_wintun_thread = NULL;
    }
    /* Close WinTUN session */
    if (g_wintun_sess != NULL) {
        pWintunEndSession(g_wintun_sess);
        g_wintun_sess = NULL;
    }
    /* Destroy WinTUN adapter */
    if (g_wintun_adapter != NULL) {
        pWintunDeleteAdapter(g_wintun_adapter, TRUE);
        pWintunCloseAdapter(g_wintun_adapter);
        g_wintun_adapter = NULL;
    }
    /* Close signal socket */
    if (tun_fd >= 0) {
        closesocket((SOCKET)tun_fd);
        tun_fd = -1;
    }
    wintun_unload_dll();
#else
#if !defined(__APPLE__)
    if (tun_fd >= 0 && tun_persistent && tun_name[0] != '\0') {
        tun_release_persistent();
        tun_restore_ipv6();
    }
    tun_ipv6_was = 0;   /* nothing saved outlives this interface */
#endif
    if (tun_fd >= 0) {
        close((int)tun_fd);
        tun_fd = -1;
    }
    reset_tun_backend();
#endif
}

#if defined(__linux__)
/* A packet with its vnet header (none of the offloads: all zero) */
static int tun_writev(const offload_vnet_t *vh, const uint8_t *pkt, size_t len)
{
    uint8_t hdr[OFFLOAD_VNET_LEN];
    struct iovec iov[2];
    ssize_t written;

    offload_vnet_write(hdr, vh);
    if (tun_vnet_one_buffer) {
        /* A joined packet has the room for its header in front (no copy, no
         * second 64 KB buffer); another packet is at most an MTU's */
        uint8_t one[OFFLOAD_VNET_LEN + TUN_PACKET_MAX];
        uint8_t *start;

        if (pkt == tun_gro->buf) {
            memcpy(tun_gro->head, hdr, sizeof(hdr));
            start = tun_gro->head;
        } else if (len <= TUN_PACKET_MAX) {
            memcpy(one, hdr, sizeof(hdr));
            memcpy(one + sizeof(hdr), pkt, len);
            start = one;
        } else {
            return -1;
        }
        written = write(tun_fd, start, len + sizeof(hdr));
        return (written < 0 || (size_t)written != len + sizeof(hdr)) ? -1 : 0;
    }
    iov[0].iov_base = hdr;
    iov[0].iov_len = sizeof(hdr);
    iov[1].iov_base = (void *)(uintptr_t)pkt;
    iov[1].iov_len = len;
    written = writev(tun_fd, iov, 2);
    return (written < 0 || (size_t)written != len + sizeof(hdr)) ? -1 : 0;
}

void tun_flush(void)
{
    offload_vnet_t vh;
    const uint8_t *pkt;
    size_t len;

    if (!tun_vnet || tun_fd < 0) {
        return;
    }
    len = offload_gro_take(tun_gro, &vh, &pkt);
    if (len != 0U && tun_writev(&vh, pkt, len) != 0) {
        static log_limit_t limit;

        log_limited(&limit, LOG_WARNING, "write(tun) of %u bytes: %s",
                    (unsigned)len, strerror(errno));
    }
}

int tun_pending(void)
{
    return tun_vnet && tun_seg.active;
}

/* TCP packets of one connection wait to be written together (tun_flush(),
 * at the latest before the event loop sleeps); any other packet goes at
 * once, after the waiting ones of its own connection */
static int tun_write_vnet(const uint8_t *buffer, size_t len)
{
    offload_vnet_t none;
    int rc = offload_gro_add(tun_gro, buffer, len);

    if (rc == 0) {
        tun_flush();
        rc = offload_gro_add(tun_gro, buffer, len);
    }
    if (rc == 1) {
        if (tun_gro->closed) {
            tun_flush();
        }
        return 0;
    }
    if (offload_gro_same_flow(tun_gro, buffer, len)) {
        tun_flush();
    }
    memset(&none, 0, sizeof(none));
    return tun_writev(&none, buffer, len);
}

/* A TSO packet comes out as packets of the MTU one per call; checksums
 * left to the device are completed */
static ssize_t tun_read_vnet(uint8_t *buffer, size_t size)
{
    uint8_t *raw = tun_raw;

    for (;;) {
        offload_vnet_t vh;
        uint8_t *pkt = raw + OFFLOAD_VNET_LEN;
        ssize_t len;
        size_t plen;
        unsigned int gso;

        if (tun_seg.active) {
            len = offload_seg_next(&tun_seg, buffer, size);
            if (len > 0) {
                return len;
            }
            continue;   /* too large for the buffer: dropped */
        }
        len = read(tun_fd, raw, OFFLOAD_VNET_LEN + OFFLOAD_MAX);
        if (len < 0) {
            return -1;
        }
        if ((size_t)len <= OFFLOAD_VNET_LEN) {
            continue;
        }
        offload_vnet_parse(&vh, raw);
        plen = (size_t)len - OFFLOAD_VNET_LEN;
        gso = vh.gso_type & (unsigned int)~OFFLOAD_GSO_ECN;
        if (gso == OFFLOAD_GSO_TCPV4 || gso == OFFLOAD_GSO_TCPV6) {
            if (offload_seg_init(&tun_seg, pkt, plen, vh.gso_size) != 0) {
                continue;
            }
            continue;
        }
        if (gso != OFFLOAD_GSO_NONE || plen > size) {
            continue;   /* UDP fragmentation offload is never asked for */
        }
        if ((vh.flags & OFFLOAD_F_NEEDS_CSUM) != 0U &&
            offload_complete_csum(pkt, plen, vh.csum_start,
                                  vh.csum_offset) != 0) {
            continue;
        }
        memcpy(buffer, pkt, plen);
        return (ssize_t)plen;
    }
}
#else
void tun_flush(void)
{
}

int tun_pending(void)
{
    return 0;
}
#endif

ssize_t tun_read_packet(uint8_t *buffer, size_t size)
{
#if defined(__APPLE__)
    /* macOS utun: first 4 bytes are protocol family (AF_INET = 2) */
    uint8_t raw[TUN_PACKET_MAX + 4];
    ssize_t len;

    if (tun_fd < 0 || buffer == NULL || size == 0U) {
        return -1;
    }

    len = read(tun_fd, raw, sizeof(raw));
    if (len <= 4) {
        return -1;
    }

    len -= 4;
    if ((size_t)len > size) {
        return -1;
    }

    memcpy(buffer, raw + 4, (size_t)len);
    return len;
#elif defined(_WIN32)
    /* Windows WinTUN: read from UDP signal socket */
    ssize_t len;

    if (tun_fd < 0 || buffer == NULL || size == 0U) {
        return -1;
    }

    {
        int addr_len = 0;
        len = recvfrom((SOCKET)tun_fd, (char *)buffer, (int)size, 0,
                       NULL, &addr_len);
    }
    return (len < 0) ? -1 : len;
#else
    ssize_t len;

    if (tun_fd < 0 || buffer == NULL || size == 0U) {
        return -1;
    }

    if (tun_vnet) {
        return tun_read_vnet(buffer, size);
    }
    len = read(tun_fd, buffer, size);
    return len;
#endif
}

int tun_write_packet(const uint8_t *buffer, size_t len)
{
    if (tun_fd < 0 || buffer == NULL || len == 0U) {
        return -1;
    }

#if defined(__APPLE__)
    /* macOS utun: prepend 4-byte protocol family header */
    {
        uint8_t raw[TUN_PACKET_MAX + 4];
        uint32_t family = htonl(AF_INET);
        ssize_t written;

        if (len + 4 > sizeof(raw)) {
            return -1;
        }

        memcpy(raw, &family, 4);
        memcpy(raw + 4, buffer, len);
        written = write(tun_fd, raw, len + 4);
        if (written < 0 || (size_t)written != len + 4) {
            return -1;
        }
    }
#elif defined(_WIN32)
    if (tapwin_active()) {
        return tapwin_write(buffer, len);
    }
    /* Windows WinTUN: allocate and send */
    {
        BYTE *packet;

        if (g_wintun_sess == NULL) {
            return -1;
        }

        packet = pWintunAllocateSendPacket(g_wintun_sess, (DWORD)len);
        if (packet == NULL) {
            return -1;
        }

        memcpy(packet, buffer, len);
        pWintunSendPacket(g_wintun_sess, packet);
    }
#else
    {
        ssize_t written;

#if defined(__linux__)
        if (tun_vnet) {
            return tun_write_vnet(buffer, len);
        }
#endif
        written = write(tun_fd, buffer, len);
        if (written < 0 || (size_t)written != len) {
            return -1;
        }
    }
#endif

    return 0;
}


#if !defined(_WIN32) && !defined(__APPLE__)
static int tun_alias_name(char *buf, size_t size, unsigned int slot)
{
    int n = snprintf(buf, size, "%s:%u", tun_name, slot);

    return n > 0 && (size_t)n < size ? 0 : -1;
}

int tun_alias_set(unsigned int slot, uint32_t ip_host, uint8_t prefix)
{
    struct ifreq cfg;
    struct sockaddr_in *sin;
    char name[IFNAMSIZ];
    int sock;
    uint32_t mask = prefix == 0U ? 0U : 0xFFFFFFFFU << (32U - prefix);

    if (tun_name[0] == '\0' || tun_alias_name(name, sizeof(name), slot) != 0) {
        log_message(LOG_ERR, "No address alias on tunnel %s: name too long",
                    tun_name);
        return -1;
    }
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        print_errno_message(LOG_ERR, "socket for the tunnel alias");
        return -1;
    }
    memset(&cfg, 0, sizeof(cfg));
    copy_ifreq_name(&cfg, name);
    sin = (struct sockaddr_in *)&cfg.ifr_addr;
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(ip_host);
    if (ioctl(sock, SIOCSIFADDR, &cfg) < 0) {
        print_errno_message(LOG_ERR, "ioctl(SIOCSIFADDR alias)");
        close(sock);
        return -1;
    }
    memset(&cfg, 0, sizeof(cfg));
    copy_ifreq_name(&cfg, name);
    sin = (struct sockaddr_in *)&cfg.ifr_netmask;
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(mask);
    if (ioctl(sock, SIOCSIFNETMASK, &cfg) < 0) {
        print_errno_message(LOG_ERR, "ioctl(SIOCSIFNETMASK alias)");
        close(sock);
        tun_alias_clear(slot);
        return -1;
    }
    close(sock);
    return 0;
}

void tun_alias_clear(unsigned int slot)
{
    struct ifreq cfg;
    char name[IFNAMSIZ];
    int sock;

    if (tun_name[0] == '\0' || tun_alias_name(name, sizeof(name), slot) != 0) {
        return;
    }
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        return;
    }
    memset(&cfg, 0, sizeof(cfg));
    copy_ifreq_name(&cfg, name);
    /* An alias that is put down loses its address */
    if (ioctl(sock, SIOCGIFFLAGS, &cfg) == 0) {
        cfg.ifr_flags &= ~IFF_UP;
        (void)ioctl(sock, SIOCSIFFLAGS, &cfg);
    }
    close(sock);
}
#else
int tun_alias_set(unsigned int slot, uint32_t ip_host, uint8_t prefix)
{
    (void)slot;
    (void)ip_host;
    (void)prefix;
    log_message(LOG_ERR, "Named networks need a Linux server");
    return -1;
}

void tun_alias_clear(unsigned int slot)
{
    (void)slot;
}
#endif
