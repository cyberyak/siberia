// Shared OSC UDP listener for bus-bridge and cv-osc (SIB-31).
// Binds "[host:]port" (no host = all interfaces) and takes datagrams only from loopback or private
// addresses, the same rule the bus library applies (sbus_addr_is_lan). Link libsiberia_bus.a.
#ifndef OSC_LISTEN_H
#define OSC_LISTEN_H
#include "siberia_bus.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Binds a UDP socket for spec "port" or "host:port". Returns the socket, or -1. */
static int osc_listen_open(const char *spec) {
  char host[256] = "";
  const char *colon = strrchr(spec, ':');
  const char *port = spec;
  if (colon) {
    size_t n = (size_t)(colon - spec);
    if (n >= sizeof host) return -1;
    memcpy(host, spec, n);
    host[n] = 0;
    port = colon + 1;
  }
  int p = atoi(port);
  if (p <= 0 || p > 65535) return -1;
  struct sockaddr_in a = { 0 };
  a.sin_family = AF_INET;
  a.sin_port = htons((uint16_t)p);
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  if (host[0] && inet_pton(AF_INET, host, &a.sin_addr) != 1) return -1;
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  if (s < 0) return -1;
  if (bind(s, (struct sockaddr *)&a, sizeof a)) { close(s); return -1; }
  fcntl(s, F_SETFL, O_NONBLOCK);
  return s;
}

/* 1 when a datagram from this source may be used. */
static int osc_source_ok(const struct sockaddr_in *from) {
  return from->sin_family == AF_INET && sbus_addr_is_lan(from->sin_addr.s_addr);
}

/* Next datagram from an allowed source: its length; 0 = one was dropped (call again); -1 = nothing waiting. */
static ssize_t osc_recv_lan(int sock, void *buf, size_t cap) {
  struct sockaddr_in from;
  socklen_t fl = sizeof from;
  ssize_t n = recvfrom(sock, buf, cap, 0, (struct sockaddr *)&from, &fl);
  if (n < 0) return -1;
  return osc_source_ok(&from) ? n : 0;
}
#endif
