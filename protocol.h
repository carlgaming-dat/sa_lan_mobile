#pragma once
#include <stdint.h>

// Fixed-width, packed, little-endian: identical on 32-bit and 64-bit builds.
#pragma pack(push, 1)
struct PlayerState {
    uint8_t  type;     // 1 = HELLO, 2 = STATE
    uint32_t seq;
    float    x, y, z;
    float    heading;
    uint16_t anim;     // reserved for later (animation sync)
    uint8_t  health;
};
#pragma pack(pop)

enum { PKT_HELLO = 1, PKT_STATE = 2 };
const uint16_t LAN_PORT = 7777;

bool NetHost(uint16_t port);                 // host phone: listen
bool NetJoin(const char* ip, uint16_t port); // friend phone: connect to host IP
void NetSend(const PlayerState& s);          // no-op until a peer is known
bool NetPoll(PlayerState& out);              // true if a STATE packet arrived
