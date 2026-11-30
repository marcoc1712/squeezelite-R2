#ifndef SNAP_H
#define SNAP_H


#if defined(SNAP)
#undef SNAP
#define SNAP 1
#else
#define SNAP 0
#endif

#if SNAP

#define SNAP_CTRL_PORT        45454
#define SNAP_AUDIO_PORT       45455

#define SNAP_MAGIC_DISCOVERY  "SNPD"
#define SNAP_MAGIC_OFFER      "SNPO"
#define SNAP_MAGIC_AUDIO      "SNPA"
#define SNAP_MAGIC_FEEDBACK   "SNPF"

#define SNAP_FMT_PCM_16       16
#define SNAP_FMT_PCM_24_3LE   24
#define SNAP_FMT_PCM_32       32
#define SNAP_FMT_DSD_DOP      1
#define SNAP_FMT_DSD_NATIVE   2

#define SNAP_MAX_PAYLOAD      1400
#define SNAP_MAGIC_LEN        4
#define SNAP_MAC_LEN          6
#define SNAP_NAME_LEN         32
#define SNAP_RX_BUF_LEN       64

typedef struct __attribute__((packed)) {
	char     magic[SNAP_MAGIC_LEN];
	uint8_t  mac[SNAP_MAC_LEN];
	char     name[SNAP_NAME_LEN];
} snap_discovery_t;

typedef struct __attribute__((packed)) {
	char     magic[SNAP_MAGIC_LEN];
	uint16_t audio_port;
	char     room_name[SNAP_NAME_LEN];
} snap_offer_t;

typedef struct __attribute__((packed)) {
	char     magic[SNAP_MAGIC_LEN];
	uint32_t seq_num;
	uint32_t sample_rate;
	uint8_t  format;
	uint8_t  channels;
	uint16_t payload_len;
} snap_audio_header_t;

typedef struct __attribute__((packed)) {
	char     magic[SNAP_MAGIC_LEN];
	int16_t  buffer_delta;
	uint8_t  volume;
	uint8_t  reserved;
} snap_feedback_t;

void snap_init(log_level level, const char *room_name, unsigned buffer_ms);
void snap_close(void);
bool snap_is_active(void);
void snap_yield(void);
void slimproto_notify_stop(void);

#else

#define snap_init(...)
#define snap_close()
#define snap_is_active() false
#define snap_yield()

#endif

#endif
