/*
 *
 * Copyright (c) OpenIPC  https://openipc.org  MIT License
 *
 * web.h — the start page and nginx's lookup served by the server itself
 * (#203, docs/nginx.md): web_listen= in [server]
 *
 *   GET /             the start page (nginxmap.c), every server on this
 *                     host unless web_scope = self
 *   GET /status.json  {"servers":[...]}, as camex --status --json
 *   GET /resolve      for nginx's auth_request: 204 with X-Camex-Upstream:
 *                     <address>:<port> of the device X-Camex-Host names
 *                     (empty: no such device); from 127.0.0.1 only
 *
 * Read only: nothing here changes the server. Without CAMEX_WEB (a
 * client-only build, #204) the functions do nothing. On Windows the page
 * has this server only: no control sockets there to ask the others.
 *
 */

#ifndef CAMEX_WEB_H
#define CAMEX_WEB_H

/* No server, no start page (#203, #204): a build that leaves out the
 * server (CAMEX_NO_SERVER, as the Android library's) leaves it out too */
#if defined(CAMEX_NO_SERVER) && !defined(CAMEX_NO_WEB)
#define CAMEX_NO_WEB
#endif

#if !defined(CAMEX_NO_WEB)

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/select.h>
#endif

/* Connections served at once; the listener and these are the sockets the
 * page can put in the loop's fd_set (Windows counts them, camex.c) */
#define WEB_CONNS   16
#define WEB_SOCKETS (1 + WEB_CONNS)

/* web_listen=, web_password=, web_scope= of server_db.globals in effect:
 * opens, moves or closes the listener; 0, or -1 when it cannot run (a
 * port taken, a LAN address without web_password=): the server stops */
int web_apply(void);

void web_close(void);

int web_fdset(fd_set *readset, fd_set *writeset, int maxfd);

void web_handle(const fd_set *readset, const fd_set *writeset);

#else

#define WEB_SOCKETS 0

static inline int web_apply(void)
{
    return 0;
}

static inline void web_close(void)
{
}

#endif

#endif /* CAMEX_WEB_H */
