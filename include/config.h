#pragma once
#include <stdint.h>

#define ROLE_GROUND 0
#define ROLE_SAT1   1
#define ROLE_SAT2   2

#ifndef ROLE
#define ROLE ROLE_GROUND   // Arduino IDE users: change this per board
#endif

// Each board prints its MAC on boot. Paste them here.
static const uint8_t MAC_GROUND[6] = {0x24, 0x6F, 0x28, 0x00, 0x00, 0x01};
static const uint8_t MAC_SAT1[6]   = {0x24, 0x6F, 0x28, 0x00, 0x00, 0x02};
static const uint8_t MAC_SAT2[6]   = {0x24, 0x6F, 0x28, 0x00, 0x00, 0x03};

#define WIFI_CHANNEL      1

// Ground station traffic
#define SEND_INTERVAL_MS  250   // gap between new messages
#define ACK_TIMEOUT_MS    400   // end-to-end ACK wait (ground) / hop ACK wait (SAT-1)
#define MAX_RETRIES       3     // ground re-sends per message before giving up
#define RETRY_DELAY_MS    50

// Store-and-forward (relay queues)
#define OUTBOX_CAP        32
#define OUTBOX_BACKOFF_MS 500   // wait before re-trying a peer that didn't answer
#define OUTBOX_TTL_MS     60000 // drop stored packets older than this
