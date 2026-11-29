#include "wifi_failover.h"

void wifi_failover_init(wifi_failover_state_t *state, bool backup_configured)
{
    if (!state) return;
    state->backup_configured = backup_configured;
    state->active_network = 0;
    state->consecutive_disconnects = 0;
}

bool wifi_failover_on_disconnect(wifi_failover_state_t *state)
{
    if (!state || !state->backup_configured) return false;
    if (state->consecutive_disconnects < WIFI_FAILOVER_DISCONNECT_THRESHOLD)
        ++state->consecutive_disconnects;
    if (state->consecutive_disconnects < WIFI_FAILOVER_DISCONNECT_THRESHOLD) return false;
    state->consecutive_disconnects = 0;
    state->active_network ^= 1u;
    return true;
}

void wifi_failover_on_connected(wifi_failover_state_t *state)
{
    if (state) state->consecutive_disconnects = 0;
}
