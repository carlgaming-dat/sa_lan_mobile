#include "protocol.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>

static int g_sock = -1;
static sockaddr_in g_peer;
static bool g_hasPeer = false;

static bool OpenSocket() {
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_sock < 0) return false;
    fcntl(g_sock, F_SETFL, fcntl(g_sock, F_GETFL, 0) | O_NONBLOCK);
    return true;
}

bool NetHost(uint16_t port) {
    if (!OpenSocket()) return false;
    sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    return bind(g_sock, (sockaddr*)&a, sizeof(a)) == 0;
}

bool NetJoin(const char* ip, uint16_t port) {
    if (!OpenSocket()) return false;
    memset(&g_peer, 0, sizeof(g_peer));
    g_peer.sin_family = AF_INET;
    g_peer.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &g_peer.sin_addr) != 1) return false;
    g_hasPeer = true;
    PlayerState hello;
    memset(&hello, 0, sizeof(hello));
    hello.type = PKT_HELLO;
    sendto(g_sock, &hello, sizeof(hello), 0, (sockaddr*)&g_peer, sizeof(g_peer));
    return true;
}

void NetSend(const PlayerState& s) {
    if (g_sock < 0 || !g_hasPeer) return;
    sendto(g_sock, &s, sizeof(s), 0, (sockaddr*)&g_peer, sizeof(g_peer));
}

bool NetPoll(PlayerState& out) {
    if (g_sock < 0) return false;
    bool got = false;
    PlayerState p;
    sockaddr_in from;
    socklen_t len = sizeof(from);
    while (recvfrom(g_sock, &p, sizeof(p), 0, (sockaddr*)&from, &len) == (ssize_t)sizeof(p)) {
        if (!g_hasPeer) { g_peer = from; g_hasPeer = true; } // host learns the friend's address
        if (p.type == PKT_STATE) { out = p; got = true; }
        len = sizeof(from);
    }
    return got;
}
