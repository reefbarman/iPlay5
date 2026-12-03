// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#ifndef IPLAY5_PSN_TRACE_H
#define IPLAY5_PSN_TRACE_H

#include <chiaki/log.h>
#include <chiaki/time.h>
#include <inttypes.h>

// Use only fixed labels, numeric metadata and Chiaki error names. The bridge drops
// all other PSN logs, which can include peer-supplied text and credential dumps.
#define PSN_TRACE_PREFIX "PSN connection: "
#define PSN_TRACE(log, level, ...) chiaki_log(log, level, PSN_TRACE_PREFIX __VA_ARGS__)

static inline uint64_t psn_trace_begin(ChiakiLog *log, const char *stage)
{
	PSN_TRACE(log, CHIAKI_LOG_INFO, "%s started", stage);
	return chiaki_time_now_monotonic_ms();
}

static inline void psn_trace_result(ChiakiLog *log, const char *stage,
		uint64_t started, ChiakiErrorCode result)
{
	PSN_TRACE(log, result == CHIAKI_ERR_SUCCESS ? CHIAKI_LOG_INFO : CHIAKI_LOG_ERROR,
		"%s: %s (%d), %" PRIu64 " ms", stage, chiaki_error_string(result),
		(int)result, chiaki_time_now_monotonic_ms() - started);
}

static inline void psn_trace_http(ChiakiLog *log, const char *stage,
		int status, uint32_t reason)
{
	PSN_TRACE(log, status == 200 ? CHIAKI_LOG_INFO : CHIAKI_LOG_ERROR,
		"%s HTTP=%d RP-Application-Reason=0x%08" PRIx32, stage, status, reason);
}

#endif
