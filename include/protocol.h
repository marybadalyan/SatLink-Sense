#pragma once
#include <stdint.h>

enum : uint8_t { PKT_DATA = 1, PKT_ACK = 2 };

// Same struct on every node. Ground -> SAT-1 -> SAT-2 for DATA, reverse for ACK.
struct __attribute__((packed)) Packet {
  uint8_t  type;      // PKT_DATA / PKT_ACK
  uint8_t  src;       // origin role
  uint8_t  dst;       // final destination role
  uint8_t  hops;      // incremented by each relay
  uint16_t boot;      // ground boot id, lets SAT-2 reset its seq tracking
  uint32_t seq;       // message sequence number (set by ground)
  int16_t  gap;       // ACK only: sequence gap SAT-2 saw before this seq
  int8_t   rssi_dst;  // ACK only: RSSI SAT-2 measured on the DATA frame
  char     payload[24];
};
