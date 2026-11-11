/* OSC listener source filter (SIB-31): loopback datagrams pass, public sources are refused,
 * "host:port" binds one address. */
#include <stdio.h>
#include <unistd.h>
#include "../tools/osc_listen.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s (line %d)\n", #c, __LINE__); fails++; } } while (0)

static struct sockaddr_in addr(const char *ip) {
  struct sockaddr_in a = { 0 };
  a.sin_family = AF_INET;
  inet_pton(AF_INET, ip, &a.sin_addr);
  return a;
}

int main(void) {
  struct sockaddr_in a = addr("8.8.8.8");
  CHECK(!osc_source_ok(&a));
  a = addr("203.0.113.9"); CHECK(!osc_source_ok(&a));
  a = addr("172.32.0.1"); CHECK(!osc_source_ok(&a));
  a = addr("127.0.0.1"); CHECK(osc_source_ok(&a));
  a = addr("192.168.1.20"); CHECK(osc_source_ok(&a));
  a = addr("10.1.2.3"); CHECK(osc_source_ok(&a));
  a = addr("172.16.5.5"); CHECK(osc_source_ok(&a));

  int s = osc_listen_open("127.0.0.1:47931");
  CHECK(s >= 0);
  struct sockaddr_in bound; socklen_t bl = sizeof bound;
  CHECK(getsockname(s, (struct sockaddr *)&bound, &bl) == 0);
  CHECK(bound.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && ntohs(bound.sin_port) == 47931);
  int out = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in to = addr("127.0.0.1"); to.sin_port = htons(47931);
  CHECK(sendto(out, "hi", 2, 0, (struct sockaddr *)&to, sizeof to) == 2);
  char buf[16]; ssize_t n = -1;
  for (int i = 0; i < 100 && n < 0; i++) { n = osc_recv_lan(s, buf, sizeof buf); if (n < 0) usleep(10000); }
  CHECK(n == 2);
  CHECK(osc_recv_lan(s, buf, sizeof buf) == -1);
  close(s); close(out);

  int w = osc_listen_open("47932");
  CHECK(w >= 0);
  bl = sizeof bound;
  getsockname(w, (struct sockaddr *)&bound, &bl);
  CHECK(bound.sin_addr.s_addr == htonl(INADDR_ANY));
  close(w);
  CHECK(osc_listen_open("nonsense:99999") < 0);
  CHECK(osc_listen_open("not.an.ip:9000") < 0);
  printf(fails ? "osc listen: %d failed\n" : "osc listen: ok\n", fails);
  return fails != 0;
}
