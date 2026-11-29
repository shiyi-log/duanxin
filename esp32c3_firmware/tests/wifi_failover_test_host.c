#include "wifi_failover.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    wifi_failover_state_t state;
    wifi_failover_init(&state, false);
    assert(!wifi_failover_on_disconnect(&state));
    assert(state.active_network == 0);

    wifi_failover_init(&state, true);
    assert(!wifi_failover_on_disconnect(&state));
    assert(!wifi_failover_on_disconnect(&state));
    assert(state.active_network == 0);
    assert(wifi_failover_on_disconnect(&state));
    assert(state.active_network == 1);
    assert(state.consecutive_disconnects == 0);

    assert(!wifi_failover_on_disconnect(&state));
    wifi_failover_on_connected(&state);
    assert(state.consecutive_disconnects == 0);
    assert(!wifi_failover_on_disconnect(&state));
    assert(!wifi_failover_on_disconnect(&state));
    assert(wifi_failover_on_disconnect(&state));
    assert(state.active_network == 0);
    puts("Wi-Fi failover host tests passed");
    return 0;
}
