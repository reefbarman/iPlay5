// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/session.h>
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

typedef struct {
	uint16_t type;
	uint16_t size;
} ControlFrame;

static void read_frame(int fd, bool psn, ControlFrame expected)
{
	uint8_t packet[128];
	const uint8_t *header = packet;
	if(psn)
	{
		ssize_t n = recv(fd, packet, sizeof(packet), 0);
		assert(n >= 18);
		assert(packet[6] == (CTRL_MESSAGE >> 8) && packet[7] == (CTRL_MESSAGE & 0xff));
		header += 10; // RUDP header and sequence number
		if(n != 18 + expected.size)
			fprintf(stderr, "Expected CTRL 0x%02x (%u bytes), received 0x%02x (%zd bytes)\n",
					expected.type, expected.size, (header[4] << 8) | header[5], n - 18);
		assert(n == 18 + expected.size);
	}
	else
	{
		size_t length = 8 + expected.size;
		assert(recv(fd, packet, length, MSG_WAITALL) == (ssize_t)length);
	}
	uint32_t size;
	uint16_t type;
	memcpy(&size, header, sizeof(size));
	memcpy(&type, header + 4, sizeof(type));
	assert(ntohl(size) == expected.size && ntohs(type) == expected.type);
}

static void expect_quiet(int fd)
{
	uint8_t byte;
	assert(recv(fd, &byte, 1, MSG_DONTWAIT) == -1);
	assert(errno == EAGAIN || errno == EWOULDBLOCK);
}

static void check_startup(bool psn)
{
	int pair[2];
	assert(socketpair(AF_UNIX, psn ? SOCK_DGRAM : SOCK_STREAM, 0, pair) == 0);
	struct timeval limit = { .tv_sec = 2 };
	assert(setsockopt(pair[1], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) == 0);

	ChiakiLog log;
	chiaki_log_init(&log, 0, NULL, NULL);
	ChiakiSession session = { 0 };
	session.log = &log;
	session.ctrl.session = &session;
	session.ctrl.sock = pair[0];
	session.connect_info.enable_keyboard = true;
	session.connect_info.enable_dualsense = true;
	uint8_t fixture_key[CHIAKI_RPCRYPT_KEY_SIZE] = { 1 };
	chiaki_rpcrypt_init_auth(&session.rpcrypt, CHIAKI_TARGET_PS5_1, fixture_key, fixture_key);
	assert(chiaki_mutex_init(&session.state_mutex, false) == CHIAKI_ERR_SUCCESS);
	assert(chiaki_cond_init(&session.state_cond) == CHIAKI_ERR_SUCCESS);
	assert(chiaki_stop_pipe_init(&session.ctrl.stop_pipe) == CHIAKI_ERR_SUCCESS);
	if(psn)
	{
		session.rudp = chiaki_rudp_init(&pair[0], &log);
		assert(session.rudp);
	}

	ctrl_enable_features(&session.ctrl);
	read_frame(pair[1], psn, (ControlFrame){ 0x13, 3 }); // enable DualSense
	read_frame(pair[1], psn, (ControlFrame){ 0x11, 16 }); // attach controller
	if(!psn)
	{
		read_frame(pair[1], false, (ControlFrame){ 0x0d, 16 });
		read_frame(pair[1], false, (ControlFrame){ 0x20, 1 });
	}
	read_frame(pair[1], psn, (ControlFrame){ 0x36, 4 }); // microphone
	read_frame(pair[1], psn, (ControlFrame){ 0x36, 4 });
	read_frame(pair[1], psn, (ControlFrame){ 0x910, 4 }); // display devices
	expect_quiet(pair[1]);
	if(psn)
	{
		// A 0x34 before the switch must never satisfy the later wait.
		assert(chiaki_session_set_stream_connection_switch_received(&session) == CHIAKI_ERR_SUCCESS);
		assert(!session.stream_connection_switch_received);
		assert(chiaki_rudp_send_switch_to_stream_connection_message(session.rudp) == CHIAKI_ERR_SUCCESS);
		read_frame(pair[1], true, (ControlFrame){ 0x0d, 16 });
		assert(!session.stream_connection_switch_received);
		assert(chiaki_session_set_stream_connection_switch_received(&session) == CHIAKI_ERR_SUCCESS);
		assert(session.stream_connection_switch_received);
		assert(chiaki_session_set_stream_connection_switch_received(&session) == CHIAKI_ERR_SUCCESS);
		chiaki_rudp_fini(session.rudp);
	}
	else
		close(pair[0]);
	close(pair[1]);
	chiaki_stop_pipe_fini(&session.ctrl.stop_pipe);
	chiaki_cond_fini(&session.state_cond);
	chiaki_mutex_fini(&session.state_mutex);
}

int main(void)
{
	check_startup(false);
	check_startup(true);
	puts("LAN keyboard and DualSense, PSN control frames and stream-switch ACK order passed");
	return 0;
}
