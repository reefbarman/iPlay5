// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

// Exercise the production wait predicate and result mapping without a PS5.
#include <stdio.h>
#include "streamconnection.c"

int main(void)
{
	ChiakiSession session = { 0 };
	ChiakiStreamConnection connection = { .session = &session, .state = STATE_EXPECT_BANG };
	assert(chiaki_mutex_init(&connection.state_mutex, false) == CHIAKI_ERR_SUCCESS);
	assert(chiaki_cond_init(&connection.state_cond) == CHIAKI_ERR_SUCCESS);
	assert(chiaki_mutex_lock(&connection.state_mutex) == CHIAKI_ERR_SUCCESS);

	connection.state_finished = true;
	assert(wait_for_startup_reply(&connection) == CHIAKI_ERR_SUCCESS);
	connection.state_finished = false;
	connection.state_failed = true;
	assert(wait_for_startup_reply(&connection) == CHIAKI_ERR_INVALID_RESPONSE);
	connection.state = STATE_TAKION_CONNECT;
	assert(wait_for_startup_reply(&connection) == CHIAKI_ERR_DISCONNECTED);
	connection.state_failed = false;
	connection.remote_disconnected = true;
	assert(wait_for_startup_reply(&connection) == CHIAKI_ERR_DISCONNECTED);
	connection.should_stop = true;
	assert(wait_for_startup_reply(&connection) == CHIAKI_ERR_CANCELED);
	connection.should_stop = false;
	connection.remote_disconnected = false;
	assert(wait_for_startup_reply(&connection) == CHIAKI_ERR_TIMEOUT);

	chiaki_mutex_unlock(&connection.state_mutex);
	chiaki_cond_fini(&connection.state_cond);
	chiaki_mutex_fini(&connection.state_mutex);
	puts("Media startup accepted, rejected, disconnected, canceled and unanswered replies passed");
	return 0;
}
