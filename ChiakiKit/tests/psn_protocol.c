// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <chiaki/rpcrypt.h>
#include "utils.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void registration_key_lengths(void)
{
	const char encoded[] = "a100b2c3d4e5ff00";
	char key[CHIAKI_RPCRYPT_KEY_SIZE] = { 0 };
	char hex[sizeof(key) * 2 + 1];
	size_t length = sizeof(key);
	assert(parse_hex((uint8_t *)key, &length, encoded, strlen(encoded)) == CHIAKI_ERR_SUCCESS);
	assert(length == 8);
	assert(format_session_regist_key(hex, sizeof(hex), key, sizeof(key), true, length) == CHIAKI_ERR_SUCCESS);
	assert(strcmp(hex, encoded) == 0);

	const char legacy_key[CHIAKI_RPCRYPT_KEY_SIZE] = { 0x11, 0x22, 0x33 };
	assert(format_session_regist_key(hex, sizeof(hex), legacy_key, sizeof(legacy_key), false, 0) == CHIAKI_ERR_SUCCESS);
	assert(strcmp(hex, "112233") == 0);

	assert(format_session_regist_key(hex, sizeof(hex), key, sizeof(key), true, 0) == CHIAKI_ERR_INVALID_DATA);
	assert(format_session_regist_key(hex, sizeof(hex), key, sizeof(key), true, sizeof(key) + 1) == CHIAKI_ERR_INVALID_DATA);
	assert(format_session_regist_key(hex, 2, key, sizeof(key), true, length) == CHIAKI_ERR_BUF_TOO_SMALL);
}

static void registration_key_hex_digits(void)
{
	for(unsigned int byte = 0; byte <= UINT8_MAX; byte++)
	{
		const uint8_t key = (uint8_t)byte;
		char actual[3], expected[3];
		snprintf(expected, sizeof(expected), "%02x", byte);
		assert(format_session_regist_key(actual, sizeof(actual), (const char *)&key,
				sizeof(key), true, sizeof(key)) == CHIAKI_ERR_SUCCESS);
		assert(strcmp(actual, expected) == 0);
	}
}

static void verify_registration_crypto(ChiakiTarget target, const uint8_t expected_iv[16])
{
	// Known-answer inputs from Chiaki-ng's test_iv_regist_ps4/test_iv_regist_ps5.
	static const uint8_t ambassador[16] = {
		0x3e, 0x7e, 0x7a, 0x82, 0x59, 0x73, 0xad, 0xab,
		0x2f, 0x69, 0x43, 0x46, 0xbd, 0x44, 0xda, 0xb5
	};
	uint8_t custom_data[16] = { 0x01, 0x8a, 0x00, 0x21 };
	uint8_t data1[16] = { 0x71, 0xca, 0x00, 0x48 };
	uint8_t data2[16] = { 0x38, 0xab, 0x00, 0x20 };
	static const uint8_t payload[] = "Synthetic Remote Play registration payload";
	ChiakiRPCrypt crypt;
	uint8_t iv[16], encrypted[sizeof(payload)], decrypted[sizeof(payload)];

	assert(chiaki_rpcrypt_init_regist(&crypt, target, ambassador, 0, 0) == CHIAKI_ERR_SUCCESS);
	assert(chiaki_rpcrypt_generate_iv(&crypt, iv, 0) == CHIAKI_ERR_SUCCESS);
	assert(memcmp(iv, expected_iv, sizeof(iv)) == 0);

	assert(chiaki_rpcrypt_init_regist_psn(&crypt, target, ambassador, 7, custom_data, data1, data2) == CHIAKI_ERR_SUCCESS);
	assert(chiaki_rpcrypt_encrypt(&crypt, UINT64_C(0x0102030405060708), payload, encrypted, sizeof(payload)) == CHIAKI_ERR_SUCCESS);
	assert(chiaki_rpcrypt_decrypt(&crypt, UINT64_C(0x0102030405060708), encrypted, decrypted, sizeof(payload)) == CHIAKI_ERR_SUCCESS);
	assert(memcmp(payload, decrypted, sizeof(payload)) == 0);
	for(size_t i = 0; i < sizeof(encrypted); i++)
		printf("%02x", (unsigned int)encrypted[i]);
	putchar('\n');
}

int main(void)
{
	static const uint8_t ps4_iv[16] = {
		0xac, 0x48, 0x99, 0x77, 0xf9, 0x2a, 0xc5, 0x5b, 0xb9, 0x09, 0x3c, 0x33, 0xb6, 0x11, 0x3c, 0x46
	};
	static const uint8_t ps5_iv[16] = {
		0x90, 0x44, 0x40, 0x82, 0x73, 0xf8, 0x04, 0x4d, 0xca, 0x76, 0x7b, 0x5a, 0x16, 0x39, 0x4d, 0x64
	};
	registration_key_lengths();
	registration_key_hex_digits();
	verify_registration_crypto(CHIAKI_TARGET_PS4_10, ps4_iv);
	verify_registration_crypto(CHIAKI_TARGET_PS5_1, ps5_iv);
	return 0;
}
