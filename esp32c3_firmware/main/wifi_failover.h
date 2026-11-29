#pragma once

#include <stdbool.h>
#include <stdint.h>

#define WIFI_FAILOVER_DISCONNECT_THRESHOLD 3

typedef struct {
    bool backup_configured;
    uint8_t active_network;
    uint8_t consecutive_disconnects;
} wifi_failover_state_t;

void wifi_failover_init(wifi_failover_state_t *state, bool backup_configured);
bool wifi_failover_on_disconnect(wifi_failover_state_t *state);
void wifi_failover_on_connected(wifi_failover_state_t *state);
