// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
#include <assert.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include "remote/stun.h"

// Every datagram goes to a loopback socket. The reported mappings are fixture data.
typedef struct {
	const char *address;
	uint16_t port;
	bool xored;
} Mapping;

typedef struct {
	int socket;
	const Mapping *mappings;
	size_t count;
	size_t served;
} Responder;

static void *serve_bindings(void *arg)
{
	Responder *server = arg;
	for (size_t i = 0; i < server->count; i++)
	{
		struct pollfd fd = { .fd = server->socket, .events = POLLIN };
		if (poll(&fd, 1, 3000) != 1)
			break;
		uint8_t request[20];
		struct sockaddr_in client;
		socklen_t length = sizeof(client);
		assert(recvfrom(server->socket, request, sizeof(request), 0,
				(struct sockaddr *)&client, &length) == sizeof(request));
		assert(request[0] == 0 && request[1] == 1);
		const Mapping *mapping = &server->mappings[i];
		uint8_t reply[32] = {0x01, 0x01, 0x00, 0x0c};
		memcpy(reply + 4, request + 4, 16); // cookie and transaction ID
		reply[21] = mapping->xored ? 0x20 : 0x01;
		reply[23] = 8;
		reply[25] = 1;
		reply[26] = (uint8_t)(mapping->port >> 8);
		reply[27] = (uint8_t)mapping->port;
		assert(inet_pton(AF_INET, mapping->address, reply + 28) == 1);
		if (mapping->xored)
		{
			reply[26] ^= request[4];
			reply[27] ^= request[5];
			for (size_t j = 0; j < 4; j++)
				reply[28 + j] ^= request[4 + j];
		}
		assert(sendto(server->socket, reply, sizeof(reply), 0,
				(struct sockaddr *)&client, length) == sizeof(reply));
		server->served++;
	}
	return NULL;
}

typedef enum { SINGLE, DATA_LOOKUP, CTRL_SAMPLING } Query;

static void exercise(Query query, const Mapping *mappings, size_t count)
{
	Responder responder = { .socket = socket(AF_INET, SOCK_DGRAM, 0), .mappings = mappings, .count = count };
	assert(responder.socket >= 0);
	struct sockaddr_in local = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	assert(bind(responder.socket, (struct sockaddr *)&local, sizeof(local)) == 0);
	socklen_t size = sizeof(local);
	assert(getsockname(responder.socket, (struct sockaddr *)&local, &size) == 0);
	StunServer endpoint = { .host = "127.0.0.1", .port = ntohs(local.sin_port) };
	StunServer offered[8];
	assert(count <= sizeof(offered) / sizeof(offered[0]));
	for (size_t i = 0; i < count; i++)
		offered[i] = endpoint;
	// Keep the upstream fallback list local even if the code under test regresses.
	for (size_t i = 0; i < sizeof(STUN_SERVERS) / sizeof(STUN_SERVERS[0]); i++)
		STUN_SERVERS[i] = endpoint;

	int client = socket(AF_INET, SOCK_DGRAM, 0);
	assert(client >= 0);
	pthread_t thread;
	assert(pthread_create(&thread, NULL, serve_bindings, &responder) == 0);
	ChiakiLog log;
	chiaki_log_init(&log, 0, NULL, NULL);
	uint16_t port = 1234;
	char address[INET6_ADDRSTRLEN] = "untouched";
	if (query == SINGLE)
	{
		assert(!stun_get_external_address_from_server(&log, &endpoint, address, &port, &client, true));
		assert(port == 1234 && strcmp(address, "untouched") == 0);
	}
	else
	{
		if (query == DATA_LOOKUP)
			assert(stun_get_external_address(&log, address, &port, offered, count, &client, true));
		else
		{
			int32_t increment = -1;
			bool random = false;
			assert(stun_port_allocation_test(&log, address, &port, &increment, &random, offered, count, &client));
			assert(increment == 0 && !random);
		}
		assert(strcmp(address, mappings[count - 1].address) == 0);
		assert(port == mappings[count - 1].port);
	}
	assert(pthread_join(thread, NULL) == 0);
	assert(responder.served == count);
	close(client);
	close(responder.socket);
}

int main(void)
{
	const char *unusable[] = {"", "0.1.2.3", "127.0.0.1", "169.254.1.2", "172.31.255.255",
		"192.168.1.2", "100.127.255.255", "192.0.2.3", "198.19.0.1", "224.0.0.1", "255.255.255.255"};
	const char *usable[] = {"100.63.255.255", "100.128.0.0", "172.15.1.1", "172.32.1.1",
		"192.0.0.9", "192.0.0.10", "198.20.0.1"};
	for (size_t i = 0; i < sizeof(unusable) / sizeof(unusable[0]); i++)
		assert(!psn_external_ipv4(unusable[i]));
	for (size_t i = 0; i < sizeof(usable) / sizeof(usable[0]); i++)
		assert(psn_external_ipv4(usable[i]));
	const Mapping private_net = {"10.0.1.2", 41000, false};
	const Mapping shared_net = {"100.64.0.1", 42000, true};
	const Mapping zero_port = {"1.2.3.4", 0, true};
	const Mapping external = {"1.2.3.4", 43000, false};
	const Mapping external_xor = {"1.2.3.4", 43000, true};
	exercise(SINGLE, &private_net, 1);
	exercise(SINGLE, &shared_net, 1);
	exercise(SINGLE, &zero_port, 1);
	const Mapping data[] = {private_net, external_xor};
	exercise(DATA_LOOKUP, data, sizeof(data) / sizeof(data[0]));
	const Mapping ctrl[] = {shared_net, external, private_net, external_xor, external, external_xor};
	exercise(CTRL_SAMPLING, ctrl, sizeof(ctrl) / sizeof(ctrl[0]));
	puts("Loopback STUN passed for CTRL allocation and DATA fallback");
}
