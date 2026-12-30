#pragma once
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>

/* The station with this address (network order) is on the air; returns the host
 * address that plays its part. */
bool sim_net_station(uint32_t ip, uint32_t *host);
/* The other way round: the station played by this host address. */
bool sim_net_from_host(uint32_t host, uint32_t *ip);
/* The station has gone: break its TCP connections. */
void sim_net_station_gone(uint32_t ip);
extern volatile double g_sim_net_loss;
