// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
// Exercise the production POST and websocket confirmation logic with synthetic
// data. The HTTP peer listens on loopback and counts complete requests.
#include "../shim/psn_start.h"
#include <json-c/json_tokener.h>
#include <arpa/inet.h>
#include <assert.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

static const char body[] = "{\"fixture\":\"synthetic-command\"}";
typedef struct {
	int listener;
	int status;
	int requests;
} HttpPeer;

static void *serve_one_post(void *context)
{
	HttpPeer *peer = context;
	struct pollfd watch = { .fd = peer->listener, .events = POLLIN };
	assert(poll(&watch, 1, 4000) == 1);
	int client = accept(peer->listener, NULL, NULL);
	assert(client >= 0);
	struct timeval timeout = { .tv_sec = 3 };
	assert(setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
	char request[4096] = {0};
	size_t used = 0;
	while (!strstr(request, body))
	{
		assert(used < sizeof(request) - 1);
		ssize_t n = recv(client, request + used, sizeof(request) - used - 1, 0);
		assert(n > 0);
		used += (size_t)n;
	}
	assert(strncmp(request, "POST /start HTTP/", 17) == 0);
	const char *data = strstr(request, "\r\n\r\n");
	assert(data && strcmp(data + 4, body) == 0);
	peer->requests++;
	if (peer->status > 0)
	{
		char reply[128];
		int n = snprintf(reply, sizeof(reply), "HTTP/1.1 %d Test\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", peer->status);
		assert(send(client, reply, (size_t)n, 0) == n);
	}
	else if (peer->status < 0)
		usleep(650000); // Hold the reply beyond the transfer deadline after receiving the entire POST.
	close(client);
	return NULL;
}

typedef struct {
	int reject_first;
	int opened;
} Dial;
static curl_socket_t open_socket(void *context, curlsocktype purpose, struct curl_sockaddr *address)
{
	Dial *dial = context;
	assert(purpose == CURLSOCKTYPE_IPCXN);
	if (++dial->opened <= dial->reject_first)
		return CURL_SOCKET_BAD;
	return socket(address->family, address->socktype, address->protocol);
}

static int listen_on_loopback(uint16_t *port)
{
	int listener = socket(AF_INET, SOCK_STREAM, 0);
	assert(listener >= 0);
	struct sockaddr_in address = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t len = sizeof(address);
	assert(bind(listener, (struct sockaddr *)&address, len) == 0);
	assert(getsockname(listener, (struct sockaddr *)&address, &len) == 0);
	assert(listen(listener, 4) == 0);
	*port = ntohs(address.sin_port);
	return listener;
}

static void run_post(int status, int reject_first, ChiakiErrorCode expected, bool ambiguous)
{
	uint16_t port;
	HttpPeer peer = { .listener = listen_on_loopback(&port), .status = status };
	pthread_t thread;
	if (reject_first < 2)
		assert(pthread_create(&thread, NULL, serve_one_post, &peer) == 0);
	char url[80];
	snprintf(url, sizeof(url), "http://127.0.0.1:%u/start", (unsigned)port);
	CURL *curl = curl_easy_init();
	assert(curl);
	Dial dial = { .reject_first = reject_first };
	assert(curl_easy_setopt(curl, CURLOPT_URL, url) == CURLE_OK);
	assert(curl_easy_setopt(curl, CURLOPT_PROXY, "") == CURLE_OK);
	assert(curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, status < 0 ? 300L : 3000L) == CURLE_OK);
	assert(curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L) == CURLE_OK);
	assert(curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body) == CURLE_OK);
	assert(curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, open_socket) == CURLE_OK);
	assert(curl_easy_setopt(curl, CURLOPT_OPENSOCKETDATA, &dial) == CURLE_OK);
	ChiakiLogSniffer logs;
	chiaki_log_sniffer_init(&logs, CHIAKI_LOG_ALL, NULL);
	bool reply_lost = !ambiguous;
	assert(psn_perform_start_post(curl, strlen(body), chiaki_log_sniffer_get_log(&logs), &reply_lost) == expected);
	assert(reply_lost == ambiguous);
	assert(dial.opened == (reject_first ? 2 : 1));
	if (reject_first < 2)
		assert(pthread_join(thread, NULL) == 0);
	assert(peer.requests == (reject_first < 2 ? 1 : 0));
	const char *trace = chiaki_log_sniffer_get_buffer(&logs);
	assert(trace && !strstr(trace, "synthetic-command") && !strstr(trace, "127.0.0.1"));
	assert(strstr(trace, "PS5 start command attempt=1"));
	if (status < 0)
		assert(strstr(trace, "curl=28 HTTP=0 request=sent upload=complete"));
	if (reject_first > 0)
		assert(strstr(trace, "request=none upload=none") && strstr(trace, "attempt=2"));
	chiaki_log_sniffer_fini(&logs);
	curl_easy_cleanup(curl);
	close(peer.listener);
}

// Withhold the TLS handshake until the client times out. No HTTP bytes can have
// been sent, so the second connection is safe. Both attempts must be bounded.
static void *stall_tls(void *context)
{
	int listener = *(int *)context;
	for (int attempt = 0; attempt < 2; attempt++)
	{
		struct pollfd watch = { .fd = listener, .events = POLLIN };
		assert(poll(&watch, 1, 4000) == 1);
		int client = accept(listener, NULL, NULL);
		assert(client >= 0);
		struct timeval timeout = { .tv_sec = 3 };
		assert(setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
		unsigned char record[4096];
		assert(recv(client, record, sizeof(record), 0) > 0 && record[0] == 0x16);
		while (recv(client, record, sizeof(record), 0) > 0) {}
		close(client);
	}
	return NULL;
}

static void test_pretransfer_timeout(void)
{
	uint16_t port;
	int listener = listen_on_loopback(&port);
	pthread_t thread;
	assert(pthread_create(&thread, NULL, stall_tls, &listener) == 0);
	char url[80];
	snprintf(url, sizeof(url), "https://127.0.0.1:%u/start", (unsigned)port);
	CURL *curl = curl_easy_init();
	assert(curl);
	assert(curl_easy_setopt(curl, CURLOPT_URL, url) == CURLE_OK);
	assert(curl_easy_setopt(curl, CURLOPT_PROXY, "") == CURLE_OK);
	assert(curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 350L) == CURLE_OK);
	assert(curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body) == CURLE_OK);
	ChiakiLogSniffer logs;
	chiaki_log_sniffer_init(&logs, CHIAKI_LOG_ALL, NULL);
	bool lost = true;
	assert(psn_perform_start_post(curl, strlen(body), chiaki_log_sniffer_get_log(&logs), &lost) == CHIAKI_ERR_NETWORK);
	assert(!lost);
	const char *trace = chiaki_log_sniffer_get_buffer(&logs);
	assert(strstr(trace, "attempt=1 curl=28 HTTP=0 request=none upload=none"));
	assert(strstr(trace, "attempt=2 curl=28 HTTP=0 request=none upload=none"));
	chiaki_log_sniffer_fini(&logs);
	curl_easy_cleanup(curl);
	assert(pthread_join(thread, NULL) == 0);
	close(listener);
}

#define SELECTED "A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1"
#define OTHER    "B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2B2"
#define REG_DATA "QUFFQ0F3UUZCZ2NJQ1FvTERBME9Edz09"
#define MEMBERS "\"members\":[{\"deviceUniqueId\":\"" OTHER "\"},{\"deviceUniqueId\":\"" SELECTED "\"}]"
#define DATA "\"customData1\":\"" REG_DATA "\""
#define SID "\"sessionId\":\"active\","
#define FOREIGN "\"sessionId\":\"previous\","

static ChiakiErrorCode notice(PsnStartConfirmation *state, bool member, const char *fields,
		const uint8_t *selected, bool require_id)
{
	char json[512];
	snprintf(json, sizeof(json), "{\"body\":{\"data\":{%s}}}", fields);
	json_object *event = json_tokener_parse(json);
	assert(event);
	ChiakiErrorCode err = psn_start_accept_notice(state, event, member, "active", selected, require_id);
	json_object_put(event);
	return err;
}

static void test_notices(void)
{
	uint8_t selected[32];
	memset(selected, 0xa1, sizeof(selected));
	for (int data_first = 0; data_first <= 1; data_first++)
	{
		PsnStartConfirmation state = {0};
		assert(notice(&state, true, FOREIGN MEMBERS, selected, true) == CHIAKI_ERR_SUCCESS);
		assert(notice(&state, false, FOREIGN DATA, selected, true) == CHIAKI_ERR_SUCCESS);
		assert(notice(&state, true, MEMBERS, selected, true) == CHIAKI_ERR_SUCCESS);
		assert(notice(&state, false, DATA, selected, true) == CHIAKI_ERR_SUCCESS);
		assert(notice(&state, true, SID "\"members\":[{\"deviceUniqueId\":\"" OTHER "\"}]", selected, true) == CHIAKI_ERR_SUCCESS);
		assert(notice(&state, false, SID "\"customProperties\":{\"from\":{\"deviceUniqueId\":\"" OTHER "\"}}," DATA, selected, true) == CHIAKI_ERR_SUCCESS);
		assert(!state.joined && !state.data_received);
		assert(notice(&state, !data_first, data_first ? SID DATA : SID MEMBERS, selected, true) == CHIAKI_ERR_SUCCESS);
		assert(state.joined != state.data_received);
		assert(notice(&state, data_first, data_first ? SID MEMBERS : SID DATA, selected, true) == CHIAKI_ERR_SUCCESS);
		assert(state.joined && state.data_received);
		assert(memcmp(state.console_uid, selected, sizeof(selected)) == 0);
		for (size_t i = 0; i < sizeof(state.custom_data1); i++)
			assert(state.custom_data1[i] == (uint8_t)i);
	}
	PsnStartConfirmation state = {0};
	assert(notice(&state, false, SID "\"customData1\":\"invalid\"", selected, true) == CHIAKI_ERR_INVALID_DATA);
	assert(!state.data_received);
	// Preserve legacy notification shapes after an explicit HTTP acknowledgment.
	assert(notice(&state, true, MEMBERS, NULL, false) == CHIAKI_ERR_SUCCESS);
	assert(notice(&state, false, DATA, NULL, false) == CHIAKI_ERR_SUCCESS);
	assert(state.joined && state.data_received && state.console_uid[0] == 0xb2);
}

int main(void)
{
	assert(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
	run_post(202, 0, CHIAKI_ERR_SUCCESS, false);
	run_post(202, 1, CHIAKI_ERR_SUCCESS, false);
	run_post(202, 2, CHIAKI_ERR_NETWORK, false);
	run_post(-1, 0, CHIAKI_ERR_SUCCESS, true);
	run_post(0, 0, CHIAKI_ERR_SUCCESS, true);
	run_post(302, 0, CHIAKI_ERR_HTTP_NONOK, false);
	run_post(401, 0, CHIAKI_ERR_HTTP_NONOK, false);
	run_post(403, 0, CHIAKI_ERR_HTTP_NONOK, false);
	run_post(429, 0, CHIAKI_ERR_HTTP_NONOK, false);
	run_post(503, 0, CHIAKI_ERR_HTTP_NONOK, false);
	test_pretransfer_timeout();
	test_notices();
	curl_global_cleanup();
	puts("PS5 start POST, single-delivery recovery and correlated websocket confirmations passed");
	return 0;
}
