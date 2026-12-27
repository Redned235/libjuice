/* SPDX-License-Identifier: MPL-2.0 */
// Clients join and leave one shared port in a shuffled order. Every agent left must keep checking
// its own client, and a source must stop routing once its agent is gone.
#include "mux_test_helpers.h"
#include <stdlib.h>
#include <time.h>

#define LIVE 64
#define JOINS 2048

typedef struct client {
	juice_agent_t *agent;
	int fd;
	char ufrag[16];
} client_t;

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static juice_mux_stats_t stats_of(uint16_t port) {
	juice_mux_stats_t stats;
	assert(juice_mux_get_stats("127.0.0.1", port, &stats) == 0);
	return stats;
}

static void join(client_t *client, uint16_t port, int index) {
	snprintf(client->ufrag, sizeof(client->ufrag), "c%07d", index);
	juice_config_t config = {0};
	config.concurrency_mode = JUICE_CONCURRENCY_MODE_MUX;
	config.bind_address = "127.0.0.1";
	config.local_port_range_begin = config.local_port_range_end = port;
	client->agent = juice_create(&config);
	assert(client->agent);
	assert(juice_set_local_ice_attributes(client->agent, client->ufrag, test_password) == 0);
	assert(juice_set_remote_description(client->agent,
	    "a=ice-ufrag:peer\r\na=ice-pwd:012345678901234567890123456789\r\n") == 0);
	assert(juice_gather_candidates(client->agent) == 0);
	uint16_t source;
	client->fd = test_socket(&source);
	test_send(client->fd, port, client->ufrag, "peer", test_password);
	test_response(client->fd);
}

// Anything from a source whose agent is gone must be rejected, not handed to a freed agent
static void leave(client_t *client, uint16_t port, bool probe) {
	juice_destroy(client->agent);
	client->agent = NULL;
	if (probe) {
		juice_mux_stats_t before = stats_of(port);
		struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(port)};
		assert(inet_pton(AF_INET, "127.0.0.1", &to.sin_addr) == 1);
		char junk[16];
		memset(junk, 0xFF, sizeof(junk));
		assert(sendto(client->fd, junk, sizeof(junk), 0, (struct sockaddr *)&to, sizeof(to)) ==
		       sizeof(junk));
		juice_mux_stats_t after = before;
		for (double deadline = now_ms() + 2000; after.received == before.received && now_ms() < deadline;) {
			usleep(200);
			after = stats_of(port);
		}
		assert(after.received == before.received + 1);
		assert(after.rejected == before.rejected + 1);
	}
	close(client->fd);
}

static bool is_check_from(const unsigned char *data, ssize_t size, const char *ufrag) {
	stun_message_t message = {0};
	if (_juice_stun_read((void *)data, size, &message) <= 0 ||
	    message.msg_class != STUN_CLASS_REQUEST || message.msg_method != STUN_METHOD_BINDING)
		return false;
	char username[64];
	snprintf(username, sizeof(username), "peer:%s", ufrag);
	return strcmp(message.credentials.username, username) == 0 &&
	       _juice_stun_check_integrity((void *)data, size, &message, test_password);
}

// Each agent left retransmits its check to its client, which only its own timer does
static void expect_checks(client_t *clients) {
	unsigned char buffer[2048];
	for (int i = 0; i < LIVE; ++i)
		while (recv(clients[i].fd, buffer, sizeof(buffer), MSG_DONTWAIT) > 0) {
		}

	bool checked[LIVE] = {0};
	int remaining = LIVE;
	struct pollfd pfds[LIVE];
	for (double deadline = now_ms() + 10000; remaining > 0 && now_ms() < deadline;) {
		for (int i = 0; i < LIVE; ++i)
			pfds[i] = (struct pollfd){.fd = checked[i] ? -1 : clients[i].fd, .events = POLLIN};
		assert(poll(pfds, LIVE, 100) >= 0);
		for (int i = 0; i < LIVE; ++i) {
			if (!(pfds[i].revents & POLLIN))
				continue;
			ssize_t size = recv(clients[i].fd, buffer, sizeof(buffer), 0);
			if (size > 0 && is_check_from(buffer, size, clients[i].ufrag)) {
				checked[i] = true;
				--remaining;
			}
		}
	}
	assert(remaining == 0);
}

int main(void) {
	juice_set_log_level(JUICE_LOG_LEVEL_ERROR);
	uint16_t port = test_port();
	client_t clients[LIVE] = {0};
	int order[LIVE];
	for (int i = 0; i < LIVE; ++i)
		order[i] = i;

	srand(1);
	int joined = 0;
	while (joined < JOINS) {
		// Each round replaces every client in a new order, so the agents leave the timer heap
		// from every position
		for (int i = LIVE - 1; i > 0; --i) {
			int j = rand() % (i + 1);
			int swap = order[i];
			order[i] = order[j];
			order[j] = swap;
		}
		for (int i = 0; i < LIVE && joined < JOINS; ++i) {
			client_t *client = &clients[order[i]];
			if (client->agent)
				leave(client, port, joined % 16 == 0);
			join(client, port, joined++);
		}
		juice_mux_stats_t stats = stats_of(port);
		assert(stats.agents == LIVE && stats.mapped_tuples == LIVE);
	}

	expect_checks(clients);
	for (int i = 0; i < LIVE; ++i)
		leave(&clients[i], port, false);
	assert(juice_mux_get_stats("127.0.0.1", port, &(juice_mux_stats_t){0}) == JUICE_ERR_NOT_AVAIL);
	printf("Success\n");
	return 0;
}
