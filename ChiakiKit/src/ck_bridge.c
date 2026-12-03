// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Implementation of ck_bridge.h on top of chiaki-ng's lib.

#include "ck_bridge.h"
#include "psn_trace.h"

#include <chiaki/common.h>
#include <chiaki/controller.h>
#include <chiaki/discovery.h>
#include <chiaki/discoveryservice.h>
#include <chiaki/log.h>
#include <chiaki/opusdecoder.h>
#include <chiaki/opusencoder.h>
#include <chiaki/orientation.h>
#include <chiaki/regist.h>
#include <chiaki/session.h>
#include <chiaki/remote/holepunch.h>
#include <chiaki/thread.h>

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ------------------------------------------------------------------ helpers

static void copy_str(char *dst, size_t dst_size, const char *src)
{
	if(!dst_size)
		return;
	if(!src)
	{
		dst[0] = '\0';
		return;
	}
	strncpy(dst, src, dst_size - 1);
	dst[dst_size - 1] = '\0';
}

// ---------------------------------------------------------------- library

static CKLogCallback g_log_cb = NULL;
static void *g_log_user = NULL;
static ChiakiLog g_log;

static void global_log_cb(ChiakiLogLevel level, const char *msg, void *user)
{
	(void)user;
	if(g_log_cb)
		g_log_cb(g_log_user, (int)level, msg);
}

int ck_lib_init(void)
{
	chiaki_log_init(&g_log, CHIAKI_LOG_ALL & ~CHIAKI_LOG_VERBOSE, global_log_cb, NULL);
	return (int)chiaki_lib_init();
}

void ck_set_log_callback(CKLogCallback cb, void *user)
{
	g_log_user = user;
	g_log_cb = cb;
}

// -------------------------------------------------------- host discovery

struct CKHostMonitor
{
	ChiakiDiscoveryService service;
	CKHostStatusCallback cb;
	void *user;
	char *host;
	bool had_host;
};

static void fill_status(CKHostStatus *status, ChiakiDiscoveryHost *h)
{
	switch(h->state)
	{
		case CHIAKI_DISCOVERY_HOST_STATE_READY: status->state = CK_HOST_STATE_READY; break;
		case CHIAKI_DISCOVERY_HOST_STATE_STANDBY: status->state = CK_HOST_STATE_STANDBY; break;
		default: status->state = CK_HOST_STATE_UNKNOWN; break;
	}
	status->ps5 = chiaki_discovery_host_is_ps5(h);
	if(h->host_addr)
		copy_str(status->host_addr, sizeof(status->host_addr), h->host_addr);
	copy_str(status->host_name, sizeof(status->host_name), h->host_name);
	copy_str(status->host_id, sizeof(status->host_id), h->host_id);
	copy_str(status->system_version, sizeof(status->system_version), h->system_version);
	copy_str(status->running_app_name, sizeof(status->running_app_name), h->running_app_name);
	copy_str(status->running_app_titleid, sizeof(status->running_app_titleid), h->running_app_titleid);
}

static void host_monitor_cb(ChiakiDiscoveryHost *hosts, size_t hosts_count, void *user)
{
	CKHostMonitor *m = user;
	CKHostStatus status;
	memset(&status, 0, sizeof(status));
	copy_str(status.host_addr, sizeof(status.host_addr), m->host);
	if(hosts_count == 0)
	{
		if(!m->had_host)
			return;
		m->had_host = false;
		status.state = CK_HOST_STATE_UNKNOWN;
		m->cb(m->user, &status);
		return;
	}
	m->had_host = true;
	fill_status(&status, &hosts[0]);
	m->cb(m->user, &status);
}

CKHostMonitor *ck_host_monitor_start(const char *host, CKHostStatusCallback cb, void *user)
{
	if(!host || !cb)
		return NULL;
	CKHostMonitor *m = calloc(1, sizeof(CKHostMonitor));
	if(!m)
		return NULL;
	m->cb = cb;
	m->user = user;
	m->host = strdup(host);

	ChiakiDiscoveryServiceOptions options;
	memset(&options, 0, sizeof(options));
	options.ping_ms = 500;
	options.ping_initial_ms = 0;
	options.hosts_max = 1;
	options.host_drop_pings = 3;
	options.cb = host_monitor_cb;
	options.cb_user = m;
	options.send_host = m->host;

	struct sockaddr_storage addr;
	memset(&addr, 0, sizeof(addr));
	if(strchr(host, ':'))
	{
		addr.ss_family = AF_INET6;
		options.send_addr_size = sizeof(struct sockaddr_in6);
	}
	else
	{
		addr.ss_family = AF_INET;
		options.send_addr_size = sizeof(struct sockaddr_in);
	}
	options.send_addr = &addr;

	if(chiaki_discovery_service_init(&m->service, &options, &g_log) != CHIAKI_ERR_SUCCESS)
	{
		free(m->host);
		free(m);
		return NULL;
	}
	return m;
}

void ck_host_monitor_stop(CKHostMonitor *monitor)
{
	if(!monitor)
		return;
	chiaki_discovery_service_fini(&monitor->service);
	free(monitor->host);
	free(monitor);
}

int ck_wakeup(const char *host, const uint8_t regist_key[16], bool ps5)
{
	// The regist key is an ASCII hex string padded with zero bytes; the wake
	// credential is that string parsed as a 64-bit hex number.
	char key[17];
	memcpy(key, regist_key, 16);
	key[16] = '\0';
	size_t len = strnlen(key, 16);
	if(len == 0 || len > 8)
		return CHIAKI_ERR_INVALID_DATA;
	char *end = NULL;
	uint64_t credential = strtoull(key, &end, 16);
	if(!end || *end != '\0')
		return CHIAKI_ERR_INVALID_DATA;
	return (int)chiaki_discovery_wakeup(&g_log, NULL, host, credential, ps5);
}

// ------------------------------------------------------------ LAN discovery
//
// iOS drops broadcast/multicast UDP unless the app has Apple's multicast
// entitlement, so instead of one broadcast we send the same search packet to
// every address on the local Wi-Fi subnet. The console answers exactly as it
// would to a broadcast.

struct CKDiscovery
{
	ChiakiDiscovery discovery;
	ChiakiDiscoveryThread thread;
	CKHostStatusCallback cb;
	void *user;
	pthread_t sender;
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	bool stop;
};

static void lan_discovery_cb(ChiakiDiscoveryHost *host, void *user)
{
	CKDiscovery *d = user;
	CKHostStatus status;
	memset(&status, 0, sizeof(status));
	fill_status(&status, host);
	d->cb(d->user, &status);
}

static void lan_send_srch(CKDiscovery *d, const char *packet, size_t len, uint32_t addr)
{
	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_len = sizeof(sin);
	sin.sin_family = AF_INET;
	sin.sin_port = htons(CHIAKI_DISCOVERY_PORT_PS5);
	sin.sin_addr.s_addr = htonl(addr);
	// Errors (unreachable hosts, broadcast without entitlement) are expected; ignore them
	sendto(d->discovery.socket, packet, len, 0, (struct sockaddr *)&sin, sizeof(sin));
}

static void lan_sweep(CKDiscovery *d)
{
	char packet[512];
	ChiakiDiscoveryPacket p;
	memset(&p, 0, sizeof(p));
	p.cmd = CHIAKI_DISCOVERY_CMD_SRCH;
	p.protocol_version = (char *)CHIAKI_DISCOVERY_PROTOCOL_VERSION_PS5;
	int len = chiaki_discovery_packet_fmt(packet, sizeof(packet), &p);
	if(len < 0 || (size_t)len >= sizeof(packet))
		return;

	struct ifaddrs *ifs = NULL;
	if(getifaddrs(&ifs) != 0)
		return;
	for(struct ifaddrs *i = ifs; i; i = i->ifa_next)
	{
		if(!i->ifa_addr || !i->ifa_netmask || i->ifa_addr->sa_family != AF_INET)
			continue;
		if(!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK))
			continue;
		// Wi-Fi / Ethernet / personal hotspot only; skip cellular and VPN tunnels
		if(strncmp(i->ifa_name, "en", 2) != 0 && strncmp(i->ifa_name, "bridge", 6) != 0)
			continue;
		uint32_t ip = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
		uint32_t mask = ntohl(((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr);
		if(mask < 0xFFFFFC00) // bigger than a /22: only sweep our own /24
			mask = 0xFFFFFF00;
		uint32_t net = ip & mask;
		uint32_t bcast = net | ~mask;
		lan_send_srch(d, packet, (size_t)len + 1, bcast);
		unsigned sent = 0;
		for(uint32_t a = net + 1; a < bcast; a++)
		{
			if(a == ip)
				continue;
			lan_send_srch(d, packet, (size_t)len + 1, a);
			if(++sent % 64 == 0)
				usleep(2000); // don't overrun the socket send buffer
		}
	}
	freeifaddrs(ifs);
}

static void *lan_sender_func(void *user)
{
	CKDiscovery *d = user;
	pthread_mutex_lock(&d->mutex);
	while(!d->stop)
	{
		pthread_mutex_unlock(&d->mutex);
		lan_sweep(d);
		pthread_mutex_lock(&d->mutex);
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += 3;
		while(!d->stop && pthread_cond_timedwait(&d->cond, &d->mutex, &ts) != ETIMEDOUT) {}
	}
	pthread_mutex_unlock(&d->mutex);
	return NULL;
}

CKDiscovery *ck_discovery_start(CKHostStatusCallback cb, void *user)
{
	if(!cb)
		return NULL;
	CKDiscovery *d = calloc(1, sizeof(CKDiscovery));
	if(!d)
		return NULL;
	d->cb = cb;
	d->user = user;
	if(chiaki_discovery_init(&d->discovery, &g_log, AF_INET) != CHIAKI_ERR_SUCCESS)
	{
		free(d);
		return NULL;
	}
	if(chiaki_discovery_thread_start(&d->thread, &d->discovery, lan_discovery_cb, d) != CHIAKI_ERR_SUCCESS)
	{
		chiaki_discovery_fini(&d->discovery);
		free(d);
		return NULL;
	}
	pthread_mutex_init(&d->mutex, NULL);
	pthread_cond_init(&d->cond, NULL);
	if(pthread_create(&d->sender, NULL, lan_sender_func, d) != 0)
	{
		chiaki_discovery_thread_stop(&d->thread);
		chiaki_discovery_fini(&d->discovery);
		pthread_mutex_destroy(&d->mutex);
		pthread_cond_destroy(&d->cond);
		free(d);
		return NULL;
	}
	return d;
}

void ck_discovery_stop(CKDiscovery *d)
{
	if(!d)
		return;
	pthread_mutex_lock(&d->mutex);
	d->stop = true;
	pthread_cond_signal(&d->cond);
	pthread_mutex_unlock(&d->mutex);
	pthread_join(d->sender, NULL);
	chiaki_discovery_thread_stop(&d->thread);
	chiaki_discovery_fini(&d->discovery);
	pthread_mutex_destroy(&d->mutex);
	pthread_cond_destroy(&d->cond);
	free(d);
}

// ------------------------------------------------------------ registration

struct CKRegist
{
	ChiakiRegist regist;
	CKRegistCallback cb;
	void *user;
	bool started;
};

static void regist_cb(ChiakiRegistEvent *event, void *user)
{
	CKRegist *r = user;
	switch(event->type)
	{
		case CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS: {
			CKRegisteredHost out;
			memset(&out, 0, sizeof(out));
			ChiakiRegisteredHost *h = event->registered_host;
			out.target = (int)h->target;
			out.ps5 = chiaki_target_is_ps5(h->target);
			copy_str(out.server_nickname, sizeof(out.server_nickname), h->server_nickname);
			memcpy(out.server_mac, h->server_mac, sizeof(out.server_mac));
			memcpy(out.regist_key, h->rp_regist_key, sizeof(out.regist_key));
			memcpy(out.rp_key, h->rp_key, sizeof(out.rp_key));
			out.rp_key_type = h->rp_key_type;
			r->cb(r->user, true, &out, NULL);
			break;
		}
		case CHIAKI_REGIST_EVENT_TYPE_FINISHED_CANCELED:
			r->cb(r->user, false, NULL, "Registration cancelled");
			break;
		case CHIAKI_REGIST_EVENT_TYPE_FINISHED_FAILED:
		default:
			r->cb(r->user, false, NULL, "Registration failed. Check the PIN, PSN account ID and that the console is awake.");
			break;
	}
}

CKRegist *ck_regist_start(const char *host, bool ps5, const uint8_t psn_account_id[8], uint32_t pin,
	CKRegistCallback cb, void *user)
{
	if(!host || !cb)
		return NULL;
	CKRegist *r = calloc(1, sizeof(CKRegist));
	if(!r)
		return NULL;
	r->cb = cb;
	r->user = user;

	ChiakiRegistInfo info;
	memset(&info, 0, sizeof(info));
	info.target = ps5 ? CHIAKI_TARGET_PS5_1 : CHIAKI_TARGET_PS4_10;
	info.host = host;
	info.broadcast = false;
	info.psn_online_id = NULL;
	memcpy(info.psn_account_id, psn_account_id, CHIAKI_PSN_ACCOUNT_ID_SIZE);
	info.pin = pin;
	info.console_pin = 0;
	info.holepunch_info = NULL;
	info.rudp = NULL;

	if(chiaki_regist_start(&r->regist, &g_log, &info, regist_cb, r) != CHIAKI_ERR_SUCCESS)
	{
		free(r);
		return NULL;
	}
	r->started = true;
	return r;
}

void ck_regist_destroy(CKRegist *regist)
{
	if(!regist)
		return;
	if(regist->started)
	{
		chiaki_regist_stop(&regist->regist);
		chiaki_regist_fini(&regist->regist);
	}
	free(regist);
}

// ----------------------------------------------------------------- session

#define AUDIO_RING_FRAMES 16384 // ~340 ms of 48 kHz stereo
#define AUDIO_MAX_LATENCY_FRAMES 4800 // trim back when more than 100 ms is queued
#define MIC_RATE 48000
#define MIC_FRAME_SAMPLES 480 // 10 ms, what the console expects per Opus frame

struct CKSession
{
	ChiakiLog log;
	ChiakiSession session;
	ChiakiOpusDecoder opus;
	CKSessionCallbacks cb;
	char *host;
	bool psn;
	bool initialized;
	bool started;

	pthread_mutex_t state_mutex;
	ChiakiControllerState state;
	ChiakiOrientationTracker orient;

	pthread_mutex_t audio_mutex;
	int16_t audio_ring[AUDIO_RING_FRAMES * 2];
	size_t audio_read;  // frame index
	size_t audio_count; // frames buffered
	uint32_t audio_channels;

	// Microphone: mono 48 kHz in, 10 ms stereo Opus frames out
	pthread_mutex_t mic_mutex;
	ChiakiOpusEncoder mic_encoder;
	bool mic_encoder_ready;
	bool mic_streaming; // stream connection is up
	bool mic_connected; // console has been told a mic is attached
	int16_t mic_buf[MIC_FRAME_SAMPLES * 2];
	size_t mic_fill; // frames in mic_buf
};

static void session_log_cb(ChiakiLogLevel level, const char *msg, void *user)
{
	CKSession *s = user;
	if(s->psn && strncmp(msg, PSN_TRACE_PREFIX, sizeof(PSN_TRACE_PREFIX) - 1) != 0)
		return;
	if(s->cb.on_log)
		s->cb.on_log(s->cb.user, (int)level, msg);
}

static bool video_cb(uint8_t *buf, size_t buf_size, int32_t frames_lost, bool frame_recovered, void *user)
{
	CKSession *s = user;
	if(!s->cb.on_video)
		return true;
	return s->cb.on_video(s->cb.user, buf, buf_size, frames_lost, frame_recovered);
}

static uint8_t ck_intensity(ChiakiDualSenseEffectIntensity intensity)
{
	switch(intensity)
	{
		case Off: return CK_INTENSITY_OFF;
		case Weak: return CK_INTENSITY_WEAK;
		case Medium: return CK_INTENSITY_MEDIUM;
		default: return CK_INTENSITY_STRONG;
	}
}

static void event_cb(ChiakiEvent *event, void *user)
{
	CKSession *s = user;
	switch(event->type)
	{
		case CHIAKI_EVENT_CONNECTED:
			pthread_mutex_lock(&s->mic_mutex);
			s->mic_streaming = true;
			pthread_mutex_unlock(&s->mic_mutex);
			if(s->cb.on_event)
				s->cb.on_event(s->cb.user, CK_EVENT_CONNECTED, 0, NULL);
			break;
		case CHIAKI_EVENT_QUIT: {
			pthread_mutex_lock(&s->mic_mutex);
			s->mic_streaming = false;
			s->mic_connected = false;
			s->mic_fill = 0;
			pthread_mutex_unlock(&s->mic_mutex);
			if(!s->cb.on_event)
				break;
			const char *category = chiaki_quit_reason_string(event->quit.reason);
			if(s->psn && event->quit.reason == CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_CRASH)
				category = "Console rejected the session request (0x80108b15)";
			const char *detail = s->psn ? NULL : event->quit.reason_str;
			if(s->psn && event->quit.reason == CHIAKI_QUIT_REASON_STREAM_CONNECTION_UNKNOWN
					&& s->session.stream_connection.startup_stage)
			{
				category = s->session.stream_connection.startup_stage;
				detail = chiaki_error_string(s->session.stream_connection.startup_result);
			}
			char msg[512];
			snprintf(msg, sizeof(msg), "%s%s%s", category, detail ? ": " : "", detail ? detail : "");
			s->cb.on_event(s->cb.user, CK_EVENT_QUIT, (int)event->quit.reason, msg);
			break;
		}
		case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
			if(s->cb.on_event)
				s->cb.on_event(s->cb.user, CK_EVENT_LOGIN_PIN_REQUEST, event->login_pin_request.pin_incorrect ? 1 : 0, NULL);
			break;
		case CHIAKI_EVENT_NICKNAME_RECEIVED:
			if(s->cb.on_event)
				s->cb.on_event(s->cb.user, CK_EVENT_NICKNAME, 0, event->server_nickname);
			break;
		case CHIAKI_EVENT_KEYBOARD_OPEN:
			if(s->cb.on_event)
				s->cb.on_event(s->cb.user, CK_EVENT_KEYBOARD_OPEN, 0, event->keyboard.text_str);
			break;
		case CHIAKI_EVENT_KEYBOARD_TEXT_CHANGE:
			if(s->cb.on_event)
				s->cb.on_event(s->cb.user, CK_EVENT_KEYBOARD_TEXT, 0, event->keyboard.text_str);
			break;
		case CHIAKI_EVENT_KEYBOARD_REMOTE_CLOSE:
			if(s->cb.on_event)
				s->cb.on_event(s->cb.user, CK_EVENT_KEYBOARD_CLOSE, 0, NULL);
			break;
		case CHIAKI_EVENT_RUMBLE:
			if(s->cb.on_rumble)
				s->cb.on_rumble(s->cb.user, event->rumble.left, event->rumble.right);
			break;
		case CHIAKI_EVENT_TRIGGER_EFFECTS:
			if(s->cb.on_trigger_effects)
				s->cb.on_trigger_effects(s->cb.user,
					event->trigger_effects.type_left, event->trigger_effects.left,
					event->trigger_effects.type_right, event->trigger_effects.right);
			break;
		case CHIAKI_EVENT_MOTION_RESET:
			// The console asked to recentre motion (e.g. a game's "reset view")
			pthread_mutex_lock(&s->state_mutex);
			chiaki_orientation_tracker_init(&s->orient);
			pthread_mutex_unlock(&s->state_mutex);
			break;
		case CHIAKI_EVENT_LED_COLOR:
			if(s->cb.on_pad_info)
				s->cb.on_pad_info(s->cb.user, CK_PAD_INFO_LIGHTBAR, event->led_state[0], event->led_state[1], event->led_state[2]);
			break;
		case CHIAKI_EVENT_PLAYER_INDEX:
			if(s->cb.on_pad_info)
				s->cb.on_pad_info(s->cb.user, CK_PAD_INFO_PLAYER, event->player_index, 0, 0);
			break;
		case CHIAKI_EVENT_HAPTIC_INTENSITY:
			if(s->cb.on_pad_info)
				s->cb.on_pad_info(s->cb.user, CK_PAD_INFO_HAPTIC_INTENSITY, ck_intensity(event->intensity), 0, 0);
			break;
		case CHIAKI_EVENT_TRIGGER_INTENSITY:
			if(s->cb.on_pad_info)
				s->cb.on_pad_info(s->cb.user, CK_PAD_INFO_TRIGGER_INTENSITY, ck_intensity(event->intensity), 0, 0);
			break;
		default:
			break;
	}
}

static void audio_settings_cb(uint32_t channels, uint32_t rate, void *user)
{
	CKSession *s = user;
	CHIAKI_LOGI(&s->log, "Audio: %u channels at %u Hz", channels, rate);
	pthread_mutex_lock(&s->audio_mutex);
	s->audio_channels = channels;
	s->audio_read = 0;
	s->audio_count = 0;
	pthread_mutex_unlock(&s->audio_mutex);
}

static void audio_frame_cb(int16_t *buf, size_t samples_count, void *user)
{
	CKSession *s = user;
	pthread_mutex_lock(&s->audio_mutex);
	uint32_t ch = s->audio_channels ? s->audio_channels : 2;
	for(size_t i = 0; i < samples_count; i++)
	{
		int16_t l = buf[i * ch];
		int16_t r = ch > 1 ? buf[i * ch + 1] : l;
		if(s->audio_count == AUDIO_RING_FRAMES)
		{
			// full: drop the oldest frame
			s->audio_read = (s->audio_read + 1) % AUDIO_RING_FRAMES;
			s->audio_count--;
		}
		size_t w = (s->audio_read + s->audio_count) % AUDIO_RING_FRAMES;
		s->audio_ring[w * 2] = l;
		s->audio_ring[w * 2 + 1] = r;
		s->audio_count++;
	}
	// keep latency bounded if the consumer fell behind (e.g. after a hitch)
	if(s->audio_count > AUDIO_MAX_LATENCY_FRAMES * 2)
	{
		size_t drop = s->audio_count - AUDIO_MAX_LATENCY_FRAMES;
		s->audio_read = (s->audio_read + drop) % AUDIO_RING_FRAMES;
		s->audio_count -= drop;
	}
	pthread_mutex_unlock(&s->audio_mutex);
}

static void haptics_cb(uint8_t *buf, size_t buf_size, void *user)
{
	CKSession *s = user;
	if(!s->cb.on_haptics || buf_size < 4 || buf_size % 4)
		return;
	s->cb.on_haptics(s->cb.user, (const int16_t *)buf, buf_size / 4);
}



// ------------------------------------------------------------ PSN discovery

bool ck_psn_available(void)
{
#ifdef IPLAY5_PSN_ENABLED
    return true;
#else
    return false;
#endif
}

int ck_psn_list_devices(
    const char *token,
    bool ps5,
    CKPSNDeviceCallback callback,
    void *user)
{
#ifdef IPLAY5_PSN_ENABLED
    if(!token || !token[0] || !callback)
        return CHIAKI_ERR_INVALID_DATA;

    ChiakiHolepunchDeviceInfo *devices = NULL;
    size_t count = 0;
    ChiakiLog quiet_log;
    chiaki_log_init(&quiet_log, 0, NULL, NULL);

    ChiakiErrorCode err = chiaki_holepunch_list_devices(
        token,
        ps5 ? CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5
            : CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS4,
        &devices,
        &count,
        &quiet_log);

    if(err == CHIAKI_ERR_SUCCESS)
    {
        for(size_t i = 0; i < count; i++)
        {
            char uid[65];
            char name[33];

            memcpy(name, devices[i].device_name, 32);
            name[32] = 0;

            for(size_t j = 0; j < 32; j++)
                snprintf(uid + j * 2, 3, "%02x",
                    (unsigned int)devices[i].device_uid[j]);

            uid[64] = 0;

            callback(user, name, uid, ps5,
                devices[i].remoteplay_enabled);
        }
    }

    if(devices)
        chiaki_holepunch_free_device_list(&devices);

    return (int)err;
#else
    (void)token;
    (void)ps5;
    (void)callback;
    (void)user;
    return CHIAKI_ERR_UNKNOWN;
#endif
}

struct CKPSNCancellation
{
	pthread_mutex_t mutex;
	bool canceled;
	ChiakiHolepunchSession holepunch;
};

CKPSNCancellation *ck_psn_cancellation_create(void)
{
	CKPSNCancellation *cancel = calloc(1, sizeof(*cancel));
	if(cancel && pthread_mutex_init(&cancel->mutex, NULL) != 0)
	{
		free(cancel);
		return NULL;
	}
	return cancel;
}

void ck_psn_cancellation_request(CKPSNCancellation *cancel)
{
	if(!cancel)
		return;
	pthread_mutex_lock(&cancel->mutex);
	if(!cancel->canceled)
	{
		cancel->canceled = true;
		if(cancel->holepunch)
			chiaki_holepunch_main_thread_cancel(cancel->holepunch, true);
	}
	pthread_mutex_unlock(&cancel->mutex);
}

void ck_psn_cancellation_destroy(CKPSNCancellation *cancel)
{
	if(!cancel)
		return;
	pthread_mutex_destroy(&cancel->mutex);
	free(cancel);
}

#ifdef IPLAY5_PSN_ENABLED
static bool ck_psn_is_canceled(CKPSNCancellation *cancel)
{
	pthread_mutex_lock(&cancel->mutex);
	bool canceled = cancel->canceled;
	pthread_mutex_unlock(&cancel->mutex);
	return canceled;
}

static ChiakiErrorCode ck_psn_negotiate(ChiakiHolepunchSession holepunch, ChiakiLog *log,
		const uint8_t *console_uid, bool ps5, CKPSNCancellation *cancel)
{
	ChiakiHolepunchConsoleType console_type = ps5
		? CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5 : CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS4;
#define PSN_STEP(name, call) do { \
	if(ck_psn_is_canceled(cancel)) \
		return CHIAKI_ERR_CANCELED; \
	uint64_t started = psn_trace_begin(log, name); \
	ChiakiErrorCode result = (call); \
	psn_trace_result(log, name, started, result); \
	if(result != CHIAKI_ERR_SUCCESS) \
		return result; \
} while(0)
	PSN_STEP("UPnP discovery", chiaki_holepunch_upnp_discover(holepunch));
	PSN_STEP("PSN session creation", chiaki_holepunch_session_create(holepunch));
	PSN_STEP("CTRL offer", holepunch_session_create_offer(holepunch));
	PSN_STEP("PSN session start", chiaki_holepunch_session_start(holepunch, console_uid, console_type));
	PSN_STEP("CTRL holepunch", chiaki_holepunch_session_punch_hole(holepunch, CHIAKI_HOLEPUNCH_PORT_TYPE_CTRL));
#undef PSN_STEP

	chiaki_socket_t *sock = chiaki_get_holepunch_sock(holepunch, CHIAKI_HOLEPUNCH_PORT_TYPE_CTRL);
	struct sockaddr_storage peer;
	socklen_t peer_size = sizeof(peer);
	if(sock && getpeername(*sock, (struct sockaddr *)&peer, &peer_size) == 0)
		PSN_TRACE(log, CHIAKI_LOG_INFO, "CTRL transport: %s",
				peer.ss_family == AF_INET6 ? "IPv6" : peer.ss_family == AF_INET ? "IPv4" : "other");
	bool random_allocation;
	if(chiaki_holepunch_session_get_stun_allocation(holepunch, NULL, &random_allocation))
		PSN_TRACE(log, CHIAKI_LOG_INFO, "STUN port allocation: %s",
				random_allocation ? "random" : "predictable");
	return CHIAKI_ERR_SUCCESS;
}
#endif

static CKSession *ck_session_create_internal(
    const CKSessionConfig *config,
    const CKSessionCallbacks *callbacks,
    const char *access_token,
    const uint8_t *console_uid,
    const uint8_t *account_id,
    bool force_port_guessing,
    CKPSNCancellation *cancel)
{
	if(!config || !callbacks || (!access_token && !config->host))
        return NULL;

    if(access_token && (!access_token[0] || !console_uid || !account_id || !cancel))
		return NULL;
	CKSession *s = calloc(1, sizeof(CKSession));
	if(!s)
		return NULL;
	s->cb = *callbacks;
	s->psn = access_token != NULL;
	s->host = strdup(config->host ? config->host : "");
    if(!s->host)
    {
        free(s);
        return NULL;
    }
	s->audio_channels = 2;
	pthread_mutex_init(&s->state_mutex, NULL);
	pthread_mutex_init(&s->audio_mutex, NULL);
	pthread_mutex_init(&s->mic_mutex, NULL);
	chiaki_controller_state_set_idle(&s->state);
	chiaki_orientation_tracker_init(&s->orient);

	uint32_t mask = CHIAKI_LOG_ALL;
	if(s->psn || !config->verbose_log)
		mask &= ~(CHIAKI_LOG_VERBOSE | CHIAKI_LOG_DEBUG);
	chiaki_log_init(&s->log, mask, session_log_cb, s);

	ChiakiConnectInfo info;
	memset(&info, 0, sizeof(info));
	info.ps5 = config->ps5;
	info.host = s->host;
	memcpy(info.regist_key, config->regist_key, sizeof(info.regist_key));
	memcpy(info.morning, config->rp_key, sizeof(info.morning));
	info.video_profile.width = config->width;
	info.video_profile.height = config->height;
	info.video_profile.max_fps = config->max_fps;
	info.video_profile.bitrate = config->bitrate_kbps;
	info.video_profile.codec = config->ps5 ? (ChiakiCodec)config->codec : CHIAKI_CODEC_H264;
	info.video_profile_auto_downgrade = true;
	info.enable_keyboard = config->enable_keyboard;
	info.enable_dualsense = config->enable_dualsense;
	info.audio_video_disabled = 0;
	info.auto_regist = false;
	info.holepunch_session = NULL;
	info.rudp_sock = NULL;
	info.packet_loss_max = config->packet_loss_max > 0 ? config->packet_loss_max : 0.05;
	info.enable_idr_on_fec_failure = true;
	info.enable_takion_v20 = config->enable_takion_v20;
	info.network_smoothing = config->network_smoothing;


    if(access_token)
    {
#ifdef IPLAY5_PSN_ENABLED
		uint64_t started = psn_trace_begin(&s->log, "Holepunch initialization");
		ChiakiHolepunchSession hp = chiaki_holepunch_session_init(access_token, &s->log);
		psn_trace_result(&s->log, "Holepunch initialization", started,
				hp ? CHIAKI_ERR_SUCCESS : CHIAKI_ERR_MEMORY);
		if(!hp)
			goto create_failed;

		pthread_mutex_lock(&cancel->mutex);
		cancel->holepunch = hp;
		pthread_mutex_unlock(&cancel->mutex);

		chiaki_holepunch_session_force_port_guessing(hp, force_port_guessing);
		PSN_TRACE(&s->log, CHIAKI_LOG_INFO, "Forced port guessing: %s", force_port_guessing ? "on" : "off");
		ChiakiErrorCode err = ck_psn_negotiate(hp, &s->log, console_uid, config->ps5, cancel);

		pthread_mutex_lock(&cancel->mutex);
		cancel->holepunch = NULL;
		if(cancel->canceled)
			err = CHIAKI_ERR_CANCELED;
		pthread_mutex_unlock(&cancel->mutex);
		if(err != CHIAKI_ERR_SUCCESS)
		{
			PSN_TRACE(&s->log, CHIAKI_LOG_INFO, "PSN setup ended with result %d", (int)err);
			chiaki_holepunch_session_fini(hp);
			goto create_failed;
		}

		info.holepunch_session = hp;
		memcpy(info.psn_account_id, account_id, CHIAKI_PSN_ACCOUNT_ID_SIZE);
#else
        goto create_failed;
#endif
    }

    // Chiaki takes ownership of holepunch_session here.
    // It also releases it if initialization fails.
	uint64_t started = s->psn ? psn_trace_begin(&s->log, "Chiaki session initialization") : 0;
	ChiakiErrorCode init_result = chiaki_session_init(&s->session, &info, &s->log);
	if(s->psn)
		psn_trace_result(&s->log, "Chiaki session initialization", started, init_result);
	if(init_result != CHIAKI_ERR_SUCCESS)
		goto create_failed;

	s->initialized = true;

	chiaki_opus_decoder_init(&s->opus, &s->log);
	chiaki_opus_decoder_set_cb(&s->opus, audio_settings_cb, audio_frame_cb, s);
	ChiakiAudioSink audio_sink;
	chiaki_opus_decoder_get_sink(&s->opus, &audio_sink);
	chiaki_session_set_audio_sink(&s->session, &audio_sink);

	// Same format the desktop client sends: stereo 16-bit, 48 kHz, 10 ms frames
	chiaki_opus_encoder_init(&s->mic_encoder, &s->log);
	ChiakiAudioHeader mic_header;
	chiaki_audio_header_set(&mic_header, 2, 16, MIC_RATE, MIC_FRAME_SAMPLES);
	chiaki_opus_encoder_header(&mic_header, &s->mic_encoder, &s->session);
	s->mic_encoder_ready = s->mic_encoder.opus_encoder && s->mic_encoder.audio_sender;

	if(config->enable_dualsense)
	{
		ChiakiAudioSink haptics_sink;
		memset(&haptics_sink, 0, sizeof(haptics_sink));
		haptics_sink.user = s;
		haptics_sink.frame_cb = haptics_cb;
		chiaki_session_set_haptics_sink(&s->session, &haptics_sink);
	}

	chiaki_session_set_video_sample_cb(&s->session, video_cb, s);
	chiaki_session_set_event_cb(&s->session, event_cb, s);
	return s;

create_failed:
    pthread_mutex_destroy(&s->state_mutex);
    pthread_mutex_destroy(&s->audio_mutex);
    pthread_mutex_destroy(&s->mic_mutex);
    free(s->host);
    free(s);
    return NULL;
}

CKSession *ck_session_create(
    const CKSessionConfig *config,
    const CKSessionCallbacks *callbacks)
{
    return ck_session_create_internal(
        config, callbacks, NULL, NULL, NULL, false, NULL);
}

CKSession *ck_session_create_psn(
    const CKSessionConfig *config,
    const CKSessionCallbacks *callbacks,
    const char *access_token,
    const uint8_t console_uid[32],
    const uint8_t account_id[8],
    bool force_port_guessing,
    CKPSNCancellation *cancel)
{
    if(!access_token)
        return NULL;

    return ck_session_create_internal(
        config, callbacks, access_token,
        console_uid, account_id, force_port_guessing, cancel);
}

int ck_session_start(CKSession *s)
{
	if(!s || s->started)
		return CHIAKI_ERR_UNKNOWN;
	ChiakiErrorCode err = chiaki_session_start(&s->session);
	if(err == CHIAKI_ERR_SUCCESS)
		s->started = true;
	return (int)err;
}

void ck_session_stop(CKSession *s)
{
	if(s && s->started)
		chiaki_session_stop(&s->session);
}

void ck_session_destroy(CKSession *s)
{
	if(!s)
		return;
	if(s->started)
	{
		chiaki_session_stop(&s->session);
		chiaki_session_join(&s->session);
	}
	if(s->initialized)
	{
		// Wait out a mic push in flight before freeing the encoder
		pthread_mutex_lock(&s->mic_mutex);
		s->mic_streaming = false;
		s->mic_encoder_ready = false;
		chiaki_opus_encoder_fini(&s->mic_encoder);
		pthread_mutex_unlock(&s->mic_mutex);
		chiaki_session_fini(&s->session);
		chiaki_opus_decoder_fini(&s->opus);
	}
	pthread_mutex_destroy(&s->state_mutex);
	pthread_mutex_destroy(&s->audio_mutex);
	pthread_mutex_destroy(&s->mic_mutex);
	free(s->host);
	free(s);
}

int ck_session_request_idr(CKSession *s)
{
	if(!s || !s->started)
		return CHIAKI_ERR_UNINITIALIZED;
	return (int)chiaki_session_request_idr(&s->session);
}

int ck_session_set_login_pin(CKSession *s, const char *pin)
{
	if(!s || !pin)
		return CHIAKI_ERR_UNKNOWN;
	return (int)chiaki_session_set_login_pin(&s->session, (const uint8_t *)pin, strlen(pin));
}

int ck_session_goto_bed(CKSession *s)
{
	if(!s || !s->started)
		return CHIAKI_ERR_UNINITIALIZED;
	return (int)chiaki_session_goto_bed(&s->session);
}

double ck_session_measured_bitrate_mbps(CKSession *s)
{
	if(!s || !s->started)
		return 0.0;
	return s->session.stream_connection.measured_bitrate;
}

double ck_session_packet_loss(CKSession *s)
{
	if(!s || !s->started)
		return 0.0;
	return s->session.stream_connection.congestion_control.packet_loss;
}

double ck_session_rtt_ms(CKSession *s)
{
	if(!s || !s->started)
		return 0.0;
	return (double)s->session.rtt_us / 1000.0;
}

int ck_session_takion_version(CKSession *s)
{
	if(!s || !s->started)
		return 0;
	uint8_t version = s->session.stream_connection.takion.version;
	return (version >= 7 && version <= 20) ? version : 0;
}

void ck_session_net_stats(CKSession *s, CKNetStats *out)
{
	if(!out)
		return;
	memset(out, 0, sizeof(*out));
	if(!s || !s->started)
		return;
	ChiakiStreamConnection *sc = &s->session.stream_connection;
	// Counters are written by chiaki's threads without a lock; a torn read only skews a stat.
	// The video receiver is freed under state_mutex, so hold it while reading that.
	chiaki_mutex_lock(&sc->state_mutex);
	if(sc->video_receiver)
	{
		out->packets_late = sc->takion.av_packets_late;
		out->packets_skipped = sc->takion.av_packets_skipped;
		out->reorder_wait_ms = (double)sc->takion.av_reorder_timeout_us / 1000.0;
		out->fec_failures = sc->video_receiver->fec_failures;
		out->frames_patched = sc->video_receiver->frames_patched;
	}
	chiaki_mutex_unlock(&sc->state_mutex);
}

int ck_session_keyboard_set_text(CKSession *s, const char *text)
{
	if(!s || !s->started || !text)
		return CHIAKI_ERR_UNINITIALIZED;
	return (int)chiaki_session_keyboard_set_text(&s->session, text);
}

int ck_session_keyboard_accept(CKSession *s)
{
	if(!s || !s->started)
		return CHIAKI_ERR_UNINITIALIZED;
	return (int)chiaki_session_keyboard_accept(&s->session);
}

int ck_session_keyboard_reject(CKSession *s)
{
	if(!s || !s->started)
		return CHIAKI_ERR_UNINITIALIZED;
	return (int)chiaki_session_keyboard_reject(&s->session);
}

// Controller ---------------------------------------------------------------

static void push_state_locked(CKSession *s)
{
	if(s->started)
		chiaki_session_set_controller_state(&s->session, &s->state);
}

void ck_session_set_pad(CKSession *s, const CKPadState *pad)
{
	if(!s || !pad)
		return;
	pthread_mutex_lock(&s->state_mutex);
	s->state.buttons = pad->buttons;
	s->state.l2_state = pad->l2;
	s->state.r2_state = pad->r2;
	s->state.left_x = pad->left_x;
	s->state.left_y = pad->left_y;
	s->state.right_x = pad->right_x;
	s->state.right_y = pad->right_y;
	push_state_locked(s);
	pthread_mutex_unlock(&s->state_mutex);
}

void ck_session_set_motion(CKSession *s, float gx, float gy, float gz, float ax, float ay, float az, uint32_t timestamp_us)
{
	if(!s)
		return;
	pthread_mutex_lock(&s->state_mutex);
	// accel_zero_applied=true: no recentring, and accel_zero is never dereferenced
	chiaki_orientation_tracker_update(&s->orient, gx, gy, gz, ax, ay, az, NULL, true, timestamp_us);
	chiaki_orientation_tracker_apply_to_controller_state(&s->orient, &s->state);
	push_state_locked(s);
	pthread_mutex_unlock(&s->state_mutex);
}

int ck_session_touch_start(CKSession *s, uint16_t x, uint16_t y)
{
	if(!s)
		return -1;
	pthread_mutex_lock(&s->state_mutex);
	int id = chiaki_controller_state_start_touch(&s->state, x, y);
	push_state_locked(s);
	pthread_mutex_unlock(&s->state_mutex);
	return id;
}

void ck_session_touch_move(CKSession *s, int id, uint16_t x, uint16_t y)
{
	if(!s || id < 0)
		return;
	pthread_mutex_lock(&s->state_mutex);
	chiaki_controller_state_set_touch_pos(&s->state, (uint8_t)id, x, y);
	push_state_locked(s);
	pthread_mutex_unlock(&s->state_mutex);
}

void ck_session_touch_stop(CKSession *s, int id)
{
	if(!s || id < 0)
		return;
	pthread_mutex_lock(&s->state_mutex);
	chiaki_controller_state_stop_touch(&s->state, (uint8_t)id);
	push_state_locked(s);
	pthread_mutex_unlock(&s->state_mutex);
}

// Audio --------------------------------------------------------------------

size_t ck_session_audio_read(CKSession *s, int16_t *out, size_t frames)
{
	if(!s)
	{
		memset(out, 0, frames * 2 * sizeof(int16_t));
		return 0;
	}
	pthread_mutex_lock(&s->audio_mutex);
	size_t n = frames < s->audio_count ? frames : s->audio_count;
	for(size_t i = 0; i < n; i++)
	{
		size_t r = (s->audio_read + i) % AUDIO_RING_FRAMES;
		out[i * 2] = s->audio_ring[r * 2];
		out[i * 2 + 1] = s->audio_ring[r * 2 + 1];
	}
	s->audio_read = (s->audio_read + n) % AUDIO_RING_FRAMES;
	s->audio_count -= n;
	pthread_mutex_unlock(&s->audio_mutex);
	if(n < frames)
		memset(out + n * 2, 0, (frames - n) * 2 * sizeof(int16_t));
	return n;
}

size_t ck_session_audio_buffered(CKSession *s)
{
	if(!s)
		return 0;
	pthread_mutex_lock(&s->audio_mutex);
	size_t n = s->audio_count;
	pthread_mutex_unlock(&s->audio_mutex);
	return n;
}

// Microphone ---------------------------------------------------------------

int ck_session_mic_set_muted(CKSession *s, bool muted)
{
	if(!s || !s->started)
		return CHIAKI_ERR_UNINITIALIZED;
	pthread_mutex_lock(&s->mic_mutex);
	bool ready = s->mic_encoder_ready && s->mic_streaming;
	bool connect = ready && !muted && !s->mic_connected;
	if(connect)
		s->mic_connected = true;
	if(muted)
		s->mic_fill = 0;
	pthread_mutex_unlock(&s->mic_mutex);
	if(!ready)
		return CHIAKI_ERR_UNINITIALIZED;

	if(connect)
	{
		ChiakiErrorCode err = chiaki_session_connect_microphone(&s->session);
		if(err != CHIAKI_ERR_SUCCESS)
		{
			pthread_mutex_lock(&s->mic_mutex);
			s->mic_connected = false;
			pthread_mutex_unlock(&s->mic_mutex);
			return (int)err;
		}
	}
	// chiaki's flag is inverted: true asks the console to unmute
	return (int)chiaki_session_toggle_microphone(&s->session, !muted);
}

void ck_session_mic_push(CKSession *s, const int16_t *samples, size_t frames)
{
	if(!s || !samples)
		return;
	pthread_mutex_lock(&s->mic_mutex);
	if(!s->mic_encoder_ready || !s->mic_streaming || !s->mic_connected)
	{
		s->mic_fill = 0;
		pthread_mutex_unlock(&s->mic_mutex);
		return;
	}
	for(size_t i = 0; i < frames; i++)
	{
		s->mic_buf[s->mic_fill * 2] = samples[i];
		s->mic_buf[s->mic_fill * 2 + 1] = samples[i];
		if(++s->mic_fill == MIC_FRAME_SAMPLES)
		{
			chiaki_opus_encoder_frame(s->mic_buf, &s->mic_encoder);
			s->mic_fill = 0;
		}
	}
	pthread_mutex_unlock(&s->mic_mutex);
}
