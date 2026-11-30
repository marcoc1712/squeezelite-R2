#include "squeezelite.h"
#include "slimproto.h"
#include "snap.h"

#if SNAP

static log_level loglevel;

extern struct buffer *streambuf;
extern struct buffer *outputbuf;
extern struct outputstate output;

#define LOCK_O   mutex_lock(outputbuf->mutex)
#define UNLOCK_O mutex_unlock(outputbuf->mutex)

static volatile bool snap_running = false;
static volatile bool snap_active = false;
static volatile bool snap_yielded = false;
static char snap_room_name[SNAP_NAME_LEN] = "Strambo-SNAP";
static unsigned snap_target_ms = 20;

static pthread_t ctrl_thread;
static pthread_t audio_thread;

static struct sockaddr_in dongle_ctrl_addr;
static volatile bool dongle_known = false;
static mutex_type ctrl_mutex;

bool snap_is_active(void) {
	return snap_active;
}

void snap_yield(void) {
	if (!snap_active) return;
	LOG_INFO("SNAP: yielding output to LMS playback");
	snap_active = false;
	snap_yielded = true;
}

static void *snap_ctrl_worker(void *arg) {
	(void)arg;
	int sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0) {
		LOG_ERROR("SNAP: unable to create control socket");
		return NULL;
	}

	int reuse = 1;
	setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, (const void *)&reuse, sizeof(reuse));

	struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const void *)&tv, sizeof(tv));

	struct sockaddr_in addr = {0};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(SNAP_CTRL_PORT);
	addr.sin_addr.s_addr = INADDR_ANY;

	if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		LOG_ERROR("SNAP: unable to bind control port %d: %s", SNAP_CTRL_PORT, strerror(errno));
		closesocket(sock);
		return NULL;
	}

	snap_offer_t offer = {0};
	memcpy(offer.magic, SNAP_MAGIC_OFFER, SNAP_MAGIC_LEN);
	offer.audio_port = htons(SNAP_AUDIO_PORT);
	snprintf(offer.room_name, sizeof(offer.room_name), "%s", snap_room_name);

	uint8_t buf[SNAP_RX_BUF_LEN];
	struct sockaddr_in sender;
	socklen_t slen = sizeof(sender);

	LOG_INFO("SNAP: discovery listening on UDP %d as '%s'", SNAP_CTRL_PORT, snap_room_name);

	while (snap_running) {
		ssize_t n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&sender, &slen);
		if (n >= 4 && memcmp(buf, SNAP_MAGIC_DISCOVERY, 4) == 0) {
			mutex_lock(ctrl_mutex);
			dongle_ctrl_addr = sender;
			dongle_known = true;
			mutex_unlock(ctrl_mutex);

			sendto(sock, &offer, sizeof(offer), 0, (struct sockaddr *)&sender, slen);
			LOG_DEBUG("SNAP: discovery from %s -> sent offer", inet_ntoa(sender.sin_addr));
		}
	}

	closesocket(sock);
	return NULL;
}

static void snap_stop_stream(void) {
	if (!snap_active) return;
	LOG_INFO("SNAP: stream timeout/idle -> releasing output");
	snap_active = false;
	buf_flush(outputbuf);
	LOCK_O;
	output.fade = FADE_INACTIVE; if (output.gainL == 0 && output.gainR == 0) { output.gainL = 0x10000; output.gainR = 0x10000; }
	if (output.state != OUTPUT_OFF) {
		output.state = OUTPUT_STOPPED;
		output.stop_time = gettime_ms();
	}
	output.frames_played = 0;
	UNLOCK_O;
}

static void *snap_audio_worker(void *arg) {
	(void)arg;
	int sock = socket(AF_INET, SOCK_DGRAM, 0);
	int fb_sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0) {
		LOG_ERROR("SNAP: unable to create audio socket");
		return NULL;
	}

	int reuse = 1;
	setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, (const void *)&reuse, sizeof(reuse));

	struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const void *)&tv, sizeof(tv));

	struct sockaddr_in addr = {0};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(SNAP_AUDIO_PORT);
	addr.sin_addr.s_addr = INADDR_ANY;

	if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		LOG_ERROR("SNAP: unable to bind audio port %d: %s", SNAP_AUDIO_PORT, strerror(errno));
		closesocket(sock);
		if (fb_sock >= 0) closesocket(fb_sock);
		return NULL;
	}

	uint8_t pkt[sizeof(snap_audio_header_t) + SNAP_MAX_PAYLOAD];
	uint32_t current_rate = 0;
	uint8_t current_fmt = 0;
	u32_t last_rx_ms = 0;
	u32_t pkt_count = 0;

	LOG_INFO("SNAP: audio receiver ready on UDP %d (target buffer: %u ms)", SNAP_AUDIO_PORT, snap_target_ms);

	while (snap_running) {
		ssize_t n = recvfrom(sock, pkt, sizeof(pkt), 0, NULL, NULL);
		u32_t now = gettime_ms();

		if (n < 0) {
			if (snap_active && (now - last_rx_ms > 1000)) {
				snap_stop_stream();
				current_rate = 0;
				current_fmt = 0;
			}
			if (snap_yielded && (now - last_rx_ms > 1000)) {
				snap_yielded = false;
			}
			continue;
		}

		if (n < (ssize_t)sizeof(snap_audio_header_t)) continue;

		snap_audio_header_t *hdr = (snap_audio_header_t *)pkt;
		if (memcmp(hdr->magic, SNAP_MAGIC_AUDIO, 4) != 0) continue;

		if (snap_yielded) {
			last_rx_ms = now;
			continue;
		}

		uint32_t rate = ntohl(hdr->sample_rate);
		uint16_t plen = ntohs(hdr->payload_len);
		uint8_t  fmt  = hdr->format;
		uint8_t  ch   = hdr->channels;

		if (ch != 2 || rate == 0 || n < (ssize_t)(sizeof(snap_audio_header_t) + plen)) continue;

		unsigned bytes_per_sample = 2;
		if (fmt == SNAP_FMT_PCM_24_3LE) bytes_per_sample = 3;
		else if (fmt == SNAP_FMT_PCM_32) bytes_per_sample = 4;
		else if (fmt != SNAP_FMT_PCM_16) continue;

		unsigned in_frame_bytes = ch * bytes_per_sample;
		frames_t frames = plen / in_frame_bytes;
		if (frames == 0) continue;

		last_rx_ms = now;

		if (!snap_active) {
			LOG_INFO("SNAP: incoming stream detected -> taking control of output");
			decode_flush();
			stream_disconnect();
			slimproto_notify_stop();
			buf_flush(streambuf);
			buf_flush(outputbuf);
			snap_active = true;
			current_rate = 0;
		}

		if (rate != current_rate || fmt != current_fmt) {
			LOG_INFO("SNAP: stream format %u Hz / %u-bit (%u ch)", rate, fmt, ch);
			LOCK_O;
			output.track_start = outputbuf->writep;
			output.next_sample_rate = rate;
			output.threshold = (rate * snap_target_ms) / 1000;
			output.fade = FADE_INACTIVE; if (output.gainL == 0 && output.gainR == 0) { output.gainL = 0x10000; output.gainR = 0x10000; }
#if DSD
			output.next_fmt = PCM;
#endif
			if (output.state == OUTPUT_OFF || output.state == OUTPUT_STOPPED) {
				output.state = OUTPUT_BUFFER;
			}
			UNLOCK_O;
			current_rate = rate;
			current_fmt = fmt;
		}

		uint8_t *iptr = pkt + sizeof(snap_audio_header_t);
		frames_t rem = frames;

		LOCK_O;
		while (rem > 0) {
			frames_t space = _buf_space(outputbuf) / BYTES_PER_FRAME;
			frames_t cont  = _buf_cont_write(outputbuf) / BYTES_PER_FRAME;
			frames_t chunk = min(rem, min(space, cont));

			if (chunk == 0) {
				break;
			}

			u32_t *optr = (u32_t *)outputbuf->writep;
			unsigned samples = chunk * 2;

			if (fmt == SNAP_FMT_PCM_16) {
                                while (samples--) {
                                        *optr++ = ((u32_t)*(iptr + 0)) << 16 | ((u32_t)*(iptr + 1)) << 24;
                                        iptr += 2;
                                }
                        } else if (fmt == SNAP_FMT_PCM_24_3LE) {
                                while (samples--) {
                                        *optr++ = ((u32_t)*(iptr + 0)) << 8 | ((u32_t)*(iptr + 1)) << 16 | ((u32_t)*(iptr + 2)) << 24;
                                        iptr += 3;
                                }
                        } else if (fmt == SNAP_FMT_PCM_32) {
                                while (samples--) {
                                        *optr++ = ((u32_t)*(iptr + 0)) | ((u32_t)*(iptr + 1)) << 8 | ((u32_t)*(iptr + 2)) << 16 | ((u32_t)*(iptr + 3)) << 24;
                                        iptr += 4;
                                }
                        }

			_buf_inc_writep(outputbuf, chunk * BYTES_PER_FRAME);
			rem -= chunk;
		}

		unsigned used_frames = _buf_used(outputbuf) / BYTES_PER_FRAME;
		unsigned target_frames = (rate * snap_target_ms) / 1000;
		if (output.state == OUTPUT_BUFFER && used_frames >= target_frames) {
			output.state = OUTPUT_RUNNING;
		}
		UNLOCK_O;

		if (fb_sock >= 0 && (++pkt_count % 250 == 0)) {
			int16_t delta = (int16_t)(((int)used_frames - (int)target_frames) * 1000 / (int)rate);

			mutex_lock(ctrl_mutex);
			bool has_dongle = dongle_known;
			struct sockaddr_in daddr = dongle_ctrl_addr;
			mutex_unlock(ctrl_mutex);

			if (has_dongle) {
				snap_feedback_t fb = {0};
				memcpy(fb.magic, SNAP_MAGIC_FEEDBACK, SNAP_MAGIC_LEN);
				fb.buffer_delta = (int16_t)htons((uint16_t)delta);
				fb.volume = 255;
				sendto(fb_sock, &fb, sizeof(fb), 0, (struct sockaddr *)&daddr, sizeof(daddr));
			}
		}
	}

	closesocket(sock);
	if (fb_sock >= 0) closesocket(fb_sock);
	return NULL;
}

void snap_init(log_level level, const char *room_name, unsigned buffer_ms) {
	loglevel = level;
	if (room_name && strlen(room_name) > 0) {
		strncpy(snap_room_name, room_name, sizeof(snap_room_name) - 1);
		snap_room_name[sizeof(snap_room_name) - 1] = '\0';
	}
	if (buffer_ms >= 5 && buffer_ms <= 500) {
		snap_target_ms = buffer_ms;
	}

	mutex_create(ctrl_mutex);
	snap_running = true;

	pthread_create(&ctrl_thread, NULL, snap_ctrl_worker, NULL);
	pthread_create(&audio_thread, NULL, snap_audio_worker, NULL);
}

void snap_close(void) {
	if (!snap_running) return;
	LOG_INFO("SNAP: shutting down");
	snap_running = false;
	pthread_join(ctrl_thread, NULL);
	pthread_join(audio_thread, NULL);
	mutex_destroy(ctrl_mutex);
}

#endif
