/*
 *
 * Copyright (c) OpenIPC  https://openipc.org  MIT License
 *
 * tapwin.c — a TAP network's client on Windows: a tap-windows6 adapter
 *            (tapwin.h)
 *
 */

#ifdef _WIN32

#include "tapwin.h"
#include "log.h"

/* winsock2.h before windows.h (MinGW) */
#include <winsock2.h>
#include <windows.h>
#include <winioctl.h>
#include <ws2tcpip.h>
#include <process.h>   /* _beginthreadex */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The driver's interface (tap-windows.h of tap-windows6) */
#define TAP_CTL(req) CTL_CODE(FILE_DEVICE_UNKNOWN, (req), METHOD_BUFFERED, \
                              FILE_ANY_ACCESS)
#define TAP_IOCTL_GET_MAC          TAP_CTL(1)
#define TAP_IOCTL_GET_VERSION      TAP_CTL(2)
#define TAP_IOCTL_SET_MEDIA_STATUS TAP_CTL(6)

/* The network adapters' class: each adapter's driver key under the first
 * (ComponentId, NetCfgInstanceId, its properties as "MAC"), its
 * connection name under the second */
#define NET_CLASS       "{4D36E972-E325-11CE-BFC1-08002BE10318}"
#define ADAPTER_KEY     "SYSTEM\\CurrentControlSet\\Control\\Class\\" NET_CLASS
#define CONNECTIONS_KEY "SYSTEM\\CurrentControlSet\\Control\\Network\\" NET_CLASS

#define TAP_FRAME_BUF   16384   /* the driver's frames: MTU 1500 and its header */
#define TAP_REOPEN_MS   10000   /* the adapter back after a restart */

static HANDLE tap_dev = INVALID_HANDLE_VALUE;
static SOCKET tap_sock = INVALID_SOCKET;
static HANDLE tap_thread = NULL;
static HANDLE tap_write_ev = NULL;
static volatile LONG tap_running = 0;

/* A REG_SZ value of HKLM\path: 0, or -1 */
static int reg_str(const char *path, const char *value, char *out, DWORD size)
{
    HKEY k;
    DWORD type = 0, len = size - 1U;
    LONG rc;

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &k) !=
        ERROR_SUCCESS) {
        return -1;
    }
    rc = RegQueryValueExA(k, value, NULL, &type, (LPBYTE)out, &len);
    RegCloseKey(k);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return -1;
    }
    out[len < size ? len : size - 1U] = '\0';
    return 0;
}

static HANDLE dev_open(const char *guid)
{
    char path[128];

    snprintf(path, sizeof(path), "\\\\.\\Global\\%s.tap", guid);
    return CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                       OPEN_EXISTING,
                       FILE_ATTRIBUTE_SYSTEM | FILE_FLAG_OVERLAPPED, NULL);
}

/* An ioctl of the driver (the handle is an overlapped one): bytes back,
 * or -1 */
static long dev_ioctl(HANDLE h, DWORD code, void *in, DWORD in_len,
                      void *out, DWORD out_len)
{
    OVERLAPPED ov;
    DWORD got = 0;
    long rc = -1;

    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (ov.hEvent == NULL) {
        return -1;
    }
    if (DeviceIoControl(h, code, in, in_len, out, out_len, &got, &ov) ||
        GetLastError() == ERROR_IO_PENDING) {
        if (GetOverlappedResult(h, &ov, &got, TRUE)) {
            rc = (long)got;
        }
    }
    CloseHandle(ov.hEvent);
    return rc;
}

static int mac_get(HANDLE h, uint8_t mac[6])
{
    uint8_t buf[16];

    if (dev_ioctl(h, TAP_IOCTL_GET_MAC, NULL, 0, buf, sizeof(buf)) < 6) {
        return -1;
    }
    memcpy(mac, buf, 6);
    return 0;
}

static void mac_text(const uint8_t mac[6], char text[18])
{
    snprintf(text, 18, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1],
             mac[2], mac[3], mac[4], mac[5]);
}

/* The tap0901 adapters in turn: the one named (want), else each until
 * one opens (an adapter in use by another program does not). Its GUID,
 * driver key and connection name come back with its handle. */
static HANDLE tap_find(const char *want, char guid[64], char key[512],
                       char name[256])
{
    HKEY cls;
    DWORD i;
    DWORD last_err = 0;
    int seen = 0, named = 0;

    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, ADAPTER_KEY, 0, KEY_READ, &cls) !=
        ERROR_SUCCESS) {
        log_message(LOG_ERR, "TAP: cannot read the network adapters (%lu)",
                    (unsigned long)GetLastError());
        return INVALID_HANDLE_VALUE;
    }
    for (i = 0U;; ++i) {
        char sub[256], comp[256], conn[512];
        DWORD sub_len = sizeof(sub);
        HANDLE h;
        LONG rc = RegEnumKeyExA(cls, i, sub, &sub_len, NULL, NULL, NULL,
                                NULL);

        if (rc == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (rc != ERROR_SUCCESS) {
            continue;
        }
        snprintf(key, 512, "%s\\%s", ADAPTER_KEY, sub);
        if (reg_str(key, "ComponentId", comp, sizeof(comp)) != 0 ||
            (_stricmp(comp, "tap0901") != 0 &&
             _stricmp(comp, "root\\tap0901") != 0)) {
            continue;
        }
        if (reg_str(key, "NetCfgInstanceId", guid, 64) != 0) {
            continue;
        }
        snprintf(conn, sizeof(conn), "%s\\%s\\Connection", CONNECTIONS_KEY,
                 guid);
        if (reg_str(conn, "Name", name, 256) != 0) {
            continue;
        }
        seen++;
        if (want != NULL && want[0] != '\0' && strcmp(name, want) != 0) {
            continue;
        }
        named++;
        h = dev_open(guid);
        if (h != INVALID_HANDLE_VALUE) {
            RegCloseKey(cls);
            return h;
        }
        last_err = GetLastError();
        log_message(LOG_DEBUG, "TAP: adapter \"%s\" does not open (%lu): in "
                    "use or disabled", name, (unsigned long)last_err);
    }
    RegCloseKey(cls);
    if (seen == 0) {
        log_message(LOG_ERR, "TAP networks on Windows need a TAP-Windows "
                    "adapter (tap0901): install tap-windows6, OpenVPN's TAP "
                    "driver, with an adapter");
    } else if (named == 0) {
        log_message(LOG_ERR, "TAP: no TAP-Windows adapter is named \"%s\" "
                    "(--tun-dev takes its name in Network Connections)",
                    want);
    } else {
        log_message(LOG_ERR, "TAP: %s (%lu): another program has it, or it "
                    "is disabled; add an adapter or name a free one with "
                    "--tun-dev",
                    named == 1 ? "the TAP-Windows adapter does not open"
                               : "no TAP-Windows adapter opens",
                    (unsigned long)last_err);
    }
    return INVALID_HANDLE_VALUE;
}

/* Run a netsh command; its output is not shown */
static int run_netsh(const char *args)
{
    char cmd[512];

    snprintf(cmd, sizeof(cmd), "netsh %s >nul 2>&1", args);
    return system(cmd);
}

/* The MAC the server derived as the adapter's "MAC" property, then the
 * adapter restarted to take it: a handle on it again, or
 * INVALID_HANDLE_VALUE (logged) */
static HANDLE mac_set(const char *guid, const char *key, const char *name,
                      const uint8_t mac[6])
{
    char text[18], args[384];
    HKEY k;
    LONG rc;
    DWORD waited = 0;
    HANDLE h;

    mac_text(mac, text);
    rc = RegOpenKeyExA(HKEY_LOCAL_MACHINE, key, 0, KEY_SET_VALUE, &k);
    if (rc == ERROR_SUCCESS) {
        char plain[13];

        /* "MAC" is tap-windows6's MAC Address property (AA:BB:...);
         * NetworkAddress (twelve hex digits) is NDIS's own override, read
         * by NdisReadNetworkAddress: both, as the driver versions differ,
         * and the MAC read back below says whether it took */
        snprintf(plain, sizeof(plain), "%02X%02X%02X%02X%02X%02X", mac[0],
                 mac[1], mac[2], mac[3], mac[4], mac[5]);
        rc = RegSetValueExA(k, "MAC", 0, REG_SZ, (const BYTE *)text,
                            (DWORD)strlen(text) + 1U);
        if (rc == ERROR_SUCCESS) {
            rc = RegSetValueExA(k, "NetworkAddress", 0, REG_SZ,
                                (const BYTE *)plain,
                                (DWORD)strlen(plain) + 1U);
        }
        RegCloseKey(k);
    }
    if (rc != ERROR_SUCCESS) {
        log_message(LOG_ERR, "TAP: cannot set the MAC of \"%s\" (%ld): camex "
                    "runs as Administrator, or its MAC Address property is "
                    "set to %s by hand", name, (long)rc, text);
        return INVALID_HANDLE_VALUE;
    }
    snprintf(args, sizeof(args),
             "interface set interface name=\"%s\" admin=disabled", name);
    (void)run_netsh(args);
    snprintf(args, sizeof(args),
             "interface set interface name=\"%s\" admin=enabled", name);
    if (run_netsh(args) != 0) {
        log_message(LOG_WARNING, "TAP: netsh could not enable \"%s\" again",
                    name);
    }
    /* The device is back a moment after the adapter */
    while ((h = dev_open(guid)) == INVALID_HANDLE_VALUE &&
           waited < TAP_REOPEN_MS) {
        Sleep(250);
        waited += 250U;
    }
    if (h == INVALID_HANDLE_VALUE) {
        log_message(LOG_ERR, "TAP: \"%s\" did not come back after its MAC "
                    "was set (%lu)", name, (unsigned long)GetLastError());
    }
    return h;
}

/* A loopback UDP socket connected to itself: the reader thread sends the
 * frames on it, the loop reads them; nothing else on this host can put
 * datagrams into it. Non-blocking: the loop reads until there is nothing
 * left (camex.c, handle_tun_packet), and the reader drops a frame when
 * the socket is full instead of waiting, so it always sees a stop. */
static SOCKET loop_socket(void)
{
    struct sockaddr_in a;
    int alen = sizeof(a);
    int rcvbuf = 1 << 20;
    u_long nb = 1;
    BOOL excl = TRUE;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);

    if (s == INVALID_SOCKET) {
        return s;
    }
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    /* Its port for itself: no other socket on the host can bind it with
     * SO_REUSEADDR and take its datagrams (a UDP socket has no TIME_WAIT,
     * so this costs nothing) */
    if (setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl,
                   sizeof(excl)) != 0 ||
        bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        getsockname(s, (struct sockaddr *)&a, &alen) != 0 ||
        connect(s, (struct sockaddr *)&a, alen) != 0 ||
        ioctlsocket(s, FIONBIO, &nb) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    (void)setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf,
                     sizeof(rcvbuf));
    return s;
}

/* The adapter's frames to the socket until tap_running is 0 */
static unsigned int __stdcall tap_reader(void *arg)
{
    static uint8_t buf[TAP_FRAME_BUF];
    OVERLAPPED ov;

    (void)arg;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (ov.hEvent == NULL) {
        log_message(LOG_ERR, "TAP: no event for the reader (%lu)",
                    (unsigned long)GetLastError());
        return 1;
    }
    while (tap_running) {
        DWORD n = 0;

        ResetEvent(ov.hEvent);
        if (!ReadFile(tap_dev, buf, sizeof(buf), NULL, &ov) &&
            GetLastError() != ERROR_IO_PENDING) {
            log_message(LOG_ERR, "TAP: reading the adapter failed (%lu)",
                        (unsigned long)GetLastError());
            break;
        }
        /* Woken now and then to see whether to stop */
        while (tap_running &&
               WaitForSingleObject(ov.hEvent, 500) == WAIT_TIMEOUT) {
        }
        if (!tap_running) {
            CancelIo(tap_dev);   /* this thread's read */
            (void)GetOverlappedResult(tap_dev, &ov, &n, TRUE);
            break;
        }
        if (!GetOverlappedResult(tap_dev, &ov, &n, FALSE)) {
            log_message(LOG_ERR, "TAP: reading the adapter failed (%lu)",
                        (unsigned long)GetLastError());
            break;
        }
        if (n > 0U) {
            (void)send(tap_sock, (const char *)buf, (int)n, 0);
        }
    }
    CloseHandle(ov.hEvent);
    return 0;
}

int tapwin_open(const char *name, const uint8_t mac[6], char *ifname,
                size_t ifname_size)
{
    char guid[64], key[512], conn[256], want[18], have[18];
    uint8_t cur[6];
    ULONG ver[3] = { 0, 0, 0 };
    ULONG up = 1;
    unsigned int tid;

    tapwin_close();
    tap_dev = tap_find(name, guid, key, conn);
    if (tap_dev == INVALID_HANDLE_VALUE) {
        return -1;
    }
    /* Its name goes into netsh's command lines in quotes */
    if (strpbrk(conn, "\"%") != NULL) {
        log_message(LOG_ERR, "TAP: the adapter \"%s\" has a \" or %% in its "
                    "name: rename it", conn);
        tapwin_close();
        return -1;
    }
    mac_text(mac, want);
    if (mac_get(tap_dev, cur) != 0) {
        log_message(LOG_ERR, "TAP: cannot read the MAC of \"%s\" (%lu)", conn,
                    (unsigned long)GetLastError());
        tapwin_close();
        return -1;
    }
    if (memcmp(cur, mac, 6) != 0) {
        CloseHandle(tap_dev);
        tap_dev = mac_set(guid, key, conn, mac);
        if (tap_dev == INVALID_HANDLE_VALUE) {
            return -1;
        }
        if (mac_get(tap_dev, cur) != 0 || memcmp(cur, mac, 6) != 0) {
            mac_text(cur, have);
            log_message(LOG_ERR, "TAP: \"%s\" kept the MAC %s, the network "
                        "gave it %s: set its MAC Address property (Device "
                        "Manager, Advanced) to %s", conn, have, want, want);
            tapwin_close();
            return -1;
        }
        log_message(LOG_INFO, "TAP: \"%s\" has the MAC %s now (its MAC "
                    "Address property; the adapter was restarted)", conn,
                    want);
    }
    (void)dev_ioctl(tap_dev, TAP_IOCTL_GET_VERSION, NULL, 0, ver,
                    sizeof(ver));
    if (dev_ioctl(tap_dev, TAP_IOCTL_SET_MEDIA_STATUS, &up, sizeof(up), &up,
                  sizeof(up)) < 0) {
        log_message(LOG_ERR, "TAP: cannot bring the link of \"%s\" up (%lu)",
                    conn, (unsigned long)GetLastError());
        tapwin_close();
        return -1;
    }
    tap_write_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    tap_sock = loop_socket();
    if (tap_write_ev == NULL || tap_sock == INVALID_SOCKET) {
        log_message(LOG_ERR, "TAP: no socket for the adapter's frames (%d)",
                    WSAGetLastError());
        tapwin_close();
        return -1;
    }
    tap_running = 1;
    tap_thread = (HANDLE)_beginthreadex(NULL, 0, tap_reader, NULL, 0, &tid);
    if (tap_thread == NULL) {
        log_message(LOG_ERR, "TAP: cannot start the reader thread");
        tapwin_close();
        return -1;
    }
    snprintf(ifname, ifname_size, "%s", conn);
    log_message(LOG_INFO, "TUN backend: TAP-Windows %lu.%lu adapter \"%s\", "
                "MAC %s", (unsigned long)ver[0], (unsigned long)ver[1], conn,
                want);
    return (int)tap_sock;
}

int tapwin_write(const uint8_t *frame, size_t len)
{
    OVERLAPPED ov;
    DWORD n = 0;

    if (tap_dev == INVALID_HANDLE_VALUE || tap_write_ev == NULL) {
        return -1;
    }
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = tap_write_ev;
    ResetEvent(tap_write_ev);
    if (!WriteFile(tap_dev, frame, (DWORD)len, NULL, &ov) &&
        GetLastError() != ERROR_IO_PENDING) {
        return -1;
    }
    /* The driver takes a frame at once: no wait to speak of */
    if (!GetOverlappedResult(tap_dev, &ov, &n, TRUE)) {
        return -1;
    }
    return n == (DWORD)len ? 0 : -1;
}

int tapwin_active(void)
{
    return tap_dev != INVALID_HANDLE_VALUE;
}

void tapwin_close(void)
{
    tap_running = 0;
    if (tap_thread != NULL) {
        WaitForSingleObject(tap_thread, 3000);
        CloseHandle(tap_thread);
        tap_thread = NULL;
    }
    if (tap_dev != INVALID_HANDLE_VALUE) {
        ULONG down = 0;

        (void)dev_ioctl(tap_dev, TAP_IOCTL_SET_MEDIA_STATUS, &down,
                        sizeof(down), &down, sizeof(down));
        CloseHandle(tap_dev);
        tap_dev = INVALID_HANDLE_VALUE;
    }
    if (tap_sock != INVALID_SOCKET) {
        closesocket(tap_sock);
        tap_sock = INVALID_SOCKET;
    }
    if (tap_write_ev != NULL) {
        CloseHandle(tap_write_ev);
        tap_write_ev = NULL;
    }
}

#endif /* _WIN32 */
