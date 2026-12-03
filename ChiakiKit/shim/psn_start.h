// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
#ifndef IPLAY5_PSN_START_H
#define IPLAY5_PSN_START_H

#include <curl/curl.h>
#include <json-c/json_object.h>
#include <json-c/json_pointer.h>
#include <chiaki/base64.h>
#include <string.h>
#include "psn_trace.h"

// A POST can reach the PS5 even when the client never receives an HTTP reply.
static inline ChiakiErrorCode psn_perform_start_post(CURL *curl, size_t body_size,
		ChiakiLog *log, bool *reply_lost)
{
	*reply_lost = false;
	for (unsigned attempt = 1; attempt <= 2; attempt++)
	{
		uint64_t start = chiaki_time_now_monotonic_ms();
		CURLcode res = curl_easy_perform(curl);
		long http = 0, request_size = -1;
		curl_off_t uploaded = -1, pretransfer = -1;
		bool have_http = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http) == CURLE_OK;
		bool have_request = curl_easy_getinfo(curl, CURLINFO_REQUEST_SIZE, &request_size) == CURLE_OK;
		bool have_upload = curl_easy_getinfo(curl, CURLINFO_SIZE_UPLOAD_T, &uploaded) == CURLE_OK;
		bool have_pretransfer = curl_easy_getinfo(curl, CURLINFO_PRETRANSFER_TIME_T, &pretransfer) == CURLE_OK;
		bool full = have_upload && body_size > 0 && uploaded == (curl_off_t)body_size;
		const char *upload = !have_upload ? "unknown" : full ? "complete" : uploaded ? "partial" : "none";
		PSN_TRACE(log, CHIAKI_LOG_INFO,
			"PS5 start command attempt=%u curl=%d HTTP=%ld request=%s upload=%s, %" PRIu64 " ms",
			attempt, (int)res, http, !have_request ? "unknown" : request_size ? "sent" : "none",
			upload, chiaki_time_now_monotonic_ms() - start);
		if (res == CURLE_ABORTED_BY_CALLBACK)
			return CHIAKI_ERR_CANCELED;
		if (!have_http)
			return CHIAKI_ERR_NETWORK;
		if (http >= 300)
			return CHIAKI_ERR_HTTP_NONOK;
		if (res == CURLE_OK)
			return http >= 200 ? CHIAKI_ERR_SUCCESS : CHIAKI_ERR_HTTP_NONOK;

		bool before_send = have_request && request_size == 0 && have_upload && uploaded == 0 && http == 0;
		bool connect_failed = res == CURLE_COULDNT_RESOLVE_HOST || res == CURLE_COULDNT_CONNECT ||
			(res == CURLE_OPERATION_TIMEDOUT && have_pretransfer && pretransfer == 0);
		if (attempt == 1 && before_send && connect_failed)
		{
			if (curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 1L) != CURLE_OK)
				return CHIAKI_ERR_NETWORK;
			continue;
		}

		bool lost_response = res == CURLE_OPERATION_TIMEDOUT || res == CURLE_RECV_ERROR ||
			res == CURLE_GOT_NOTHING || res == CURLE_PARTIAL_FILE || res == CURLE_SEND_ERROR;
		if (full && lost_response)
		{
			*reply_lost = true;
			PSN_TRACE(log, CHIAKI_LOG_INFO, "PS5 start command reply incomplete; waiting for console confirmation");
			return CHIAKI_ERR_SUCCESS;
		}
		return CHIAKI_ERR_NETWORK;
	}
	return CHIAKI_ERR_NETWORK;
}

typedef struct {
	bool joined;
	bool data_received;
	uint8_t console_uid[32];
	uint8_t custom_data1[16];
} PsnStartConfirmation;

static inline bool psn_start_read_uid(json_object *value, uint8_t uid[32])
{
	if (!json_object_is_type(value, json_type_string) || json_object_get_string_len(value) != 64)
		return false;
	const char *s = json_object_get_string(value);
	for (size_t i = 0; i < 64; i++)
	{
		char c = s[i];
		unsigned digit;
		if (c >= '0' && c <= '9') digit = (unsigned)(c - '0');
		else if (c >= 'a' && c <= 'f') digit = (unsigned)(c - 'a' + 10);
		else if (c >= 'A' && c <= 'F') digit = (unsigned)(c - 'A' + 10);
		else return false;
		if ((i & 1) == 0) uid[i / 2] = (uint8_t)(digit << 4);
		else uid[i / 2] |= (uint8_t)digit;
	}
	return true;
}

static inline bool psn_start_base64_text(const uint8_t *s, size_t len)
{
	static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=";
	for (size_t i = 0; i < len; i++)
		if (!memchr(alphabet, s[i], sizeof(alphabet) - 1))
			return false;
	return true;
}

// PSN wraps customData1 in two layers of base64. Some consoles append up to four
// bytes to the 16 bytes used for registration.
static inline bool psn_start_decode_data(json_object *value, uint8_t out[16])
{
	if (!json_object_is_type(value, json_type_string) || json_object_get_string_len(value) != 32)
		return false;
	const char *encoded = json_object_get_string(value);
	uint8_t inner[24], decoded[24];
	size_t inner_size = sizeof(inner), size = sizeof(decoded);
	if (!psn_start_base64_text((const uint8_t *)encoded, 32) ||
		chiaki_base64_decode(encoded, 32, inner, &inner_size) != CHIAKI_ERR_SUCCESS ||
		!psn_start_base64_text(inner, inner_size) ||
		chiaki_base64_decode((const char *)inner, inner_size, decoded, &size) != CHIAKI_ERR_SUCCESS ||
		size < 16 || size > 20)
		return false;
	memcpy(out, decoded, 16);
	return true;
}

// A wakeup is confirmed by two independent websocket events in either order.
// Only a PS4 has no preselected console UID. An ambiguous POST always requires
// explicit session IDs, including on the customData1 event.
static inline ChiakiErrorCode psn_start_accept_notice(PsnStartConfirmation *confirmation,
		json_object *notice, bool member_event, const char *session_id,
		const uint8_t *selected_uid, bool require_session_id)
{
	json_object *data = NULL, *id = NULL;
	if (json_pointer_get(notice, "/body/data", &data) != 0 || !json_object_is_type(data, json_type_object))
		return CHIAKI_ERR_INVALID_DATA;
	if (json_object_object_get_ex(data, "sessionId", &id))
	{
		if (!json_object_is_type(id, json_type_string) ||
			(size_t)json_object_get_string_len(id) != strlen(session_id) ||
			memcmp(json_object_get_string(id), session_id, strlen(session_id)) != 0)
			return CHIAKI_ERR_SUCCESS;
	}
	else if (require_session_id)
		return CHIAKI_ERR_SUCCESS;

	if (member_event)
	{
		json_object *members = NULL;
		if (!json_object_object_get_ex(data, "members", &members) || !json_object_is_type(members, json_type_array))
			return CHIAKI_ERR_INVALID_DATA;
		for (size_t i = 0; i < json_object_array_length(members); i++)
		{
			json_object *member = json_object_array_get_idx(members, i), *uid_json = NULL;
			uint8_t uid[32];
			if (!json_object_object_get_ex(member, "deviceUniqueId", &uid_json) || !psn_start_read_uid(uid_json, uid))
				continue;
			if (selected_uid && memcmp(uid, selected_uid, sizeof(uid)) != 0)
				continue;
			memcpy(confirmation->console_uid, uid, sizeof(uid));
			confirmation->joined = true;
			break;
		}
		return CHIAKI_ERR_SUCCESS;
	}

	json_object *sender = NULL, *custom_data = NULL;
	if (require_session_id && selected_uid && json_pointer_get(data, "/customProperties/from/deviceUniqueId", &sender) == 0)
	{
		uint8_t uid[32];
		if (!psn_start_read_uid(sender, uid) || memcmp(uid, selected_uid, sizeof(uid)) != 0)
			return CHIAKI_ERR_SUCCESS;
	}
	if (!json_object_object_get_ex(data, "customData1", &custom_data) ||
		!psn_start_decode_data(custom_data, confirmation->custom_data1))
		return CHIAKI_ERR_INVALID_DATA;
	confirmation->data_received = true;
	return CHIAKI_ERR_SUCCESS;
}

#endif
