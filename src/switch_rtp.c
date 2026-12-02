/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2014, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 1.1
 *
 * The contents of this file are subject to the Mozilla Public License Version
 * 1.1 (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 * http://www.mozilla.org/MPL/
 *
 * Software distributed under the License is distributed on an "AS IS" basis,
 * WITHOUT WARRANTY OF ANY KIND, either express or implied. See the License
 * for the specific language governing rights and limitations under the
 * License.
 *
 * The Original Code is FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 *
 * The Initial Developer of the Original Code is
 * Anthony Minessale II <anthm@freeswitch.org>
 * Portions created by the Initial Developer are Copyright (C)
 * the Initial Developer. All Rights Reserved.
 *
 * Contributor(s):
 *
 * Anthony Minessale II <anthm@freeswitch.org>
 * Marcel Barbulescu <marcelbarbulescu@gmail.com>
 * Seven Du <dujinfang@gmail.com>
 * Noah Mehl - Open Telecom Foundation <https://opentelecom.foundation>
 *
 * switch_rtp.c -- RTP
 *
 */
#include <switch.h>
#ifndef _MSC_VER
#include <switch_private.h>
#endif
#include <switch_stun.h>
#include <fspr_network_io.h>
#undef PACKAGE_NAME
#undef PACKAGE_STRING
#undef PACKAGE_TARNAME
#undef PACKAGE_VERSION
#undef PACKAGE_BUGREPORT
#undef VERSION
#undef PACKAGE
#undef inline
#include <srtp.h>
#include <srtp_priv.h>
#include <switch_ssl.h>
#include <switch_jitterbuffer.h>
#include <switch_estimators.h>
#include "private/switch_rtp_pvt.h"
#include "private/switch_dtls_ready.h"

#define DEBUG_RTP 0
//#define DEBUG_TS_ROLLOVER
#ifdef DEBUG_TS_ROLLOVER
#define TS_ROLLOVER_START 4294951295
#endif

//#define DEBUG_2833
//#define RTP_DEBUG_WRITE_DELTA
//#define DEBUG_MISSED_SEQ
//#define DEBUG_EXTRA
//#define DEBUG_RTCP
//#define DEBUG_ESTIMATORS_
//#define DEBUG_HOMER

#define HIGH_JITTER_LOG_THRESHOLD 100000000
#define RTCP_BUG_SSRC 2177499142u


#define JITTER_LEAD_FRAMES 10
#define READ_INC(rtp_session) switch_mutex_lock(rtp_session->read_mutex); rtp_session->reading++
#define READ_DEC(rtp_session) rtp_session->reading--; switch_mutex_unlock(rtp_session->read_mutex)
#define WRITE_INC(rtp_session) switch_mutex_lock(rtp_session->write_mutex); rtp_session->writing++
#define WRITE_DEC(rtp_session) rtp_session->writing--; switch_mutex_unlock(rtp_session->write_mutex)

#define RTP_STUN_FREQ 1000000
#define DEFAULT_ICE_NOMINATION_FALLBACK_MS 10000
#define DEFAULT_ICE_MID_CALL_FAILOVER_MS 5000
#define ICE_CONTROLLING_LOCK_MAX_CONFLICTS 4
#define ICE_CONTROLLING_LOCK_REPLAY_SLOTS 32
#define ICE_CONTROLLING_LOCK_REPLAY_US ((switch_time_t)40000000)
#define ICE_CONTROLLING_LOCK_CONFLICT_US ((switch_time_t)5000000)
#define DEFAULT_ICE_CONTROLLING_FAILOVER_MS 5000
#define ICE_CONTROLLING_FAILOVER_TRANSACTION_MS 5000
#define ICE_CONTROLLING_FAILOVER_RTO_MS 1000
#define ICE_CONTROLLING_FAILOVER_MAX_ATTEMPTS 4
#define ICE_LOCAL_PRFLX_PRIORITY 0x6effffffU
#define DEFAULT_ICE_PRFLX_BOOTSTRAP_MS 10000
#define rtp_header_len 12
#define RTP_START_PORT 16384
#define RTP_END_PORT 32768
#define RTP_START_SEQUENCE 0
#define RTP_END_SEQUENCE 64000
#define MASTER_KEY_LEN   30
#define RTP_MAGIC_NUMBER 42
#define WARN_SRTP_ERRS 10
#define MAX_SRTP_ERRS 100
/* Datagrams one public read may reject (sources, payload types) before it stops reading the
 * socket; shared by every receive step of that read. */
#define RTP_MAX_REJECTED_PACKETS_PER_READ SWITCH_RTP_PVT_MAX_REJECTED_PER_READ
#define RTP_MOS_PACKET_LOSS_PENALTY 2.5
#define RTP_MOS_JITTER_PENALTY 2.0
#define RTP_PUBLISH_STATS_INTERVAL_MS 5000
#define NTP_TIME_OFFSET 2208988800UL
#define PP_MOS_PACKET_COUNTER_MAX_SIZE 256
static const switch_payload_t INVALID_PT = 255;

#define DTMF_SANITY (rtp_session->one_second * 30)

#define rtp_session_name(_rtp_session) _rtp_session->session ? switch_core_session_get_name(_rtp_session->session) : "-"

/* Maximum request: header + USERNAME(512) + SOFTWARE(127) + ICE/auth attributes = 724 bytes.
 * Also covers legacy responses with USERNAME, IPv6 mapped address and authentication. */
#define RTP_STUN_PACKET_SIZE 1024
#define STUN_USERNAME_MAX_SIZE 513 /* From RFC5389:  "It MUST contain a UTF-8 [RFC3629] encoded sequence of less than 513 bytes" */
#define SDP_UFRAG_MAX_SIZE 256 	/* From draft-ietf-mmusic-ice-sip-sdp-24: "the ice-ufrag attribute MUST NOT be longer than 32
								 * characters when sending, but an implementation MUST accept up to 256
								 * characters when receiving." */

#define SWITCH_HAVE_ICE 1 
static switch_port_t START_PORT = RTP_START_PORT;
static switch_port_t END_PORT = RTP_END_PORT;
static uint16_t START_SEQUENCE = RTP_START_SEQUENCE;
static uint16_t END_SEQUENCE = RTP_END_SEQUENCE;
static switch_mutex_t *port_lock = NULL;
/* Guards lazy creation of the per-pool socket mutex (see rtp_get_pool_sock_mutex). */
static switch_mutex_t *sock_mutex_init_lock = NULL;
static switch_size_t do_flush(switch_rtp_t *rtp_session, int force, switch_size_t bytes_in);
static rtp_create_probe_func create_probe = 0;

static double rtp_mos_packet_loss_penalty = RTP_MOS_PACKET_LOSS_PENALTY;
static double rtp_mos_jitter_penalty = RTP_MOS_JITTER_PENALTY;
static int rtp_publish_stats_interval_ms = RTP_PUBLISH_STATS_INTERVAL_MS;

typedef srtp_hdr_t rtp_hdr_t;


#ifdef _MSC_VER
#pragma pack(4)
#endif

#ifdef _MSC_VER
#pragma pack()
#define ENABLE_SRTP
#endif

static switch_hash_t *alloc_hash = NULL;

typedef struct {
	srtp_hdr_t header;
	char body[SWITCH_RTP_MAX_BUF_LEN+4+sizeof(char *)];
	switch_rtp_hdr_ext_t *ext;
	char *ebody;
	uint8_t mid_ext_id;
} rtp_msg_t;

/* Jitter-buffer APIs copy/cast between these packet layouts. Keep the public
 * and private definitions identical so MID provenance survives reordering. */
typedef char rtp_packet_layout_size_must_match[
	sizeof(rtp_msg_t) == sizeof(switch_rtp_packet_t) ? 1 : -1];
typedef char rtp_packet_layout_mid_offset_must_match[
	offsetof(rtp_msg_t, mid_ext_id) == offsetof(switch_rtp_packet_t, mid_ext_id) ? 1 : -1];

#define RTP_BODY(_s) (char *) (_s->recv_msg.ebody ? _s->recv_msg.ebody : _s->recv_msg.body)
#define RTP_SET_ERR(e, s) do { if ((e)) *(e) = (s); } while (0)

typedef struct {
	uint32_t ssrc;
	uint8_t seq;
	uint8_t r1;
	uint8_t r2;
	uint8_t r3;
} rtcp_fir_t;

#ifdef _MSC_VER
#pragma pack(push, r1, 1)
#endif

typedef struct switch_rtcp_sdes_unit_s {
	unsigned char type;
	unsigned char length;
	char value[];
} switch_rtcp_sdes_unit_t;

typedef struct {
	uint32_t ssrc;
	uint8_t parts[4];
} rtcp_tmmbx_t;

#if SWITCH_BYTE_ORDER == __BIG_ENDIAN

typedef struct {
	unsigned version:2;
	unsigned p:1;
	unsigned fmt:5;
	unsigned pt:8;
	unsigned length:16;
	uint32_t send_ssrc;
	uint32_t recv_ssrc;
} switch_rtcp_ext_hdr_t;

#else /*  BIG_ENDIAN */

typedef struct {
	unsigned fmt:5;
	unsigned p:1;
	unsigned version:2;
	unsigned pt:8;
	unsigned length:16;
	uint32_t send_ssrc;
	uint32_t recv_ssrc;
} switch_rtcp_ext_hdr_t;

#endif

#ifdef _MSC_VER
#pragma pack(pop, r1)
#endif

#define KALMAN_SYSTEM_MODELS 3 /*loss, jitter, rtt*/
#define EST_LOSS 0
#define EST_JITTER 1
#define EST_RTT 2

typedef struct {
	switch_rtcp_ext_hdr_t header;
	char body[SWITCH_RTCP_MAX_BUF_LEN];
} rtcp_ext_msg_t;

typedef struct {
	switch_rtcp_hdr_t header;
	char body[SWITCH_RTCP_MAX_BUF_LEN];
} rtcp_msg_t;

typedef struct {
	switch_rtcp_hdr_t header;
	uint32_t ssrc;
} sdes_ssrc_t;

typedef enum {
	VAD_FIRE_TALK = (1 << 0),
	VAD_FIRE_NOT_TALK = (1 << 1)
} vad_talk_mask_t;

struct switch_rtp_vad_data {
	switch_core_session_t *session;
	switch_codec_t vad_codec;
	switch_codec_t *read_codec;
	uint32_t bg_level;
	uint32_t bg_count;
	uint32_t bg_len;
	uint32_t diff_level;
	uint8_t hangunder;
	uint8_t hangunder_hits;
	uint8_t hangover;
	uint8_t hangover_hits;
	uint8_t cng_freq;
	uint8_t cng_count;
	switch_vad_flag_t flags;
	uint32_t ts;
	uint8_t start;
	uint8_t start_count;
	uint8_t scan_freq;
	time_t next_scan;
	switch_time_t start_talking;
	switch_time_t stop_talking;
	switch_time_t total_talk_time;
	switch_payload_t agreed_pt;
	int fire_events;
};

struct switch_ext_audio_level_data {
	switch_core_session_t *session;
	switch_codec_t ext_codec;
	switch_codec_t *read_codec;
	uint8_t ext_id;
	switch_payload_t agreed_pt;
};

struct switch_rtp_rfc2833_data {
	switch_queue_t *dtmf_queue;
	char out_digit;
	unsigned char out_digit_packet[4];
	unsigned int out_digit_sofar;
	unsigned int out_digit_sub_sofar;
	unsigned int out_digit_dur;
	int32_t out_digit_flags;			/* Kept from the queued digit so the sent event can honour the sensitive flags. */
	switch_dtmf_source_t out_digit_source;	/* Kept from the queued digit so the sent event can report where it came from. */
	switch_time_t out_digit_last_progress_us; /* Prevents sub-ptime do_2833() wakeups. */
	uint16_t in_digit_seq;
	uint32_t in_digit_ts;
	uint32_t last_in_digit_ts;
	uint32_t in_digit_sanity;
	uint32_t in_interleaved;
	uint32_t timestamp_dtmf;
	uint16_t last_duration;
	uint32_t flip;
	char first_digit;
	char last_digit;
	switch_queue_t *dtmf_inqueue;
	switch_mutex_t *dtmf_mutex;
	uint8_t in_digit_queued;
};

struct switch_rtp;

static void switch_rtp_dtls_init(void);
static void switch_rtp_dtls_destroy(void);

#define MAX_DTLS_MTU 4096
#define MAX_DTLS_FLIGHT_PACKETS 32

typedef struct switch_dtls_s {
	/* DTLS */
	SSL_CTX *ssl_ctx;
	SSL *ssl;
	BIO *read_bio;
	BIO *write_bio;
	BIO *filter_bio;
	dtls_fingerprint_t *local_fp;
	dtls_fingerprint_t *remote_fp;
	dtls_state_t state;
	dtls_state_t last_state;
	uint8_t new_state;
	dtls_type_t type;
	switch_size_t bytes;
	void *data;
	switch_socket_t *sock_output;
	switch_sockaddr_t *remote_addr;
	switch_sockaddr_t *handshake_peer_addr;
	uint8_t handshake_peer_set;
	switch_dtls_ready_t ready_receive;
	char *rsa;
	char *pvt;
	char *ca;
	char *pem;
	struct switch_rtp *rtp_session;
	int mtu;
	switch_rtp_pvt_dtls_identity_t association_identity;
	switch_rtp_pvt_dtls_identity_t restart_prepared_identity;
	switch_time_t association_started_us;
	switch_time_t restart_deadline_us;
	switch_time_t restart_prepared_deadline_us;
	uint32_t setup_timeout_ms;
	switch_sockaddr_t *restart_old_peer_addr;
	char *restart_expected_remote_ufrag;
	char *restart_expected_local_ufrag;
	char *restart_expected_local_pwd;
	char *restart_expected_remote_pwd;
	char *restart_active_ice_user;
	char *restart_active_local_pwd;
	char *restart_active_remote_pwd;
	uint8_t preserve_restart_prepared;
	uint8_t preserve_restart_pending;
	uint8_t preserve_restart_migrated;
	uint8_t restart_tuple_authoritative;
	switch_size_t last_flight_len;
	switch_time_t last_flight_sent_us;
	uint16_t last_flight_packet_count;
	uint8_t last_flight_capture_failed;
	unsigned char *last_peer_packet;
	uint16_t last_peer_packet_len;
	uint16_t last_peer_packet_capacity;
	unsigned char *last_flight_packets[MAX_DTLS_FLIGHT_PACKETS];
	uint16_t last_flight_packet_sizes[MAX_DTLS_FLIGHT_PACKETS];
	uint16_t last_flight_packet_capacities[MAX_DTLS_FLIGHT_PACKETS];
} switch_dtls_t;

typedef int (*dtls_state_handler_t)(switch_rtp_t *, switch_dtls_t *);


static int dtls_state_handshake(switch_rtp_t *rtp_session, switch_dtls_t *dtls);
static int dtls_state_ready(switch_rtp_t *rtp_session, switch_dtls_t *dtls);
static int dtls_state_setup(switch_rtp_t *rtp_session, switch_dtls_t *dtls);
static int dtls_state_fail(switch_rtp_t *rtp_session, switch_dtls_t *dtls);
static void dtls_preserved_restart_fail(switch_rtp_t *rtp_session, switch_dtls_t *dtls);

dtls_state_handler_t dtls_states[DS_INVALID] = {NULL, dtls_state_handshake, dtls_state_setup, dtls_state_ready, dtls_state_fail};

typedef struct ts_normalize_s {
	uint32_t last_ssrc;
	uint32_t last_frame;
	uint32_t ts;
	uint32_t delta;
	uint32_t delta_ttl;
	int last_external;
} ts_normalize_t;

typedef struct ts_normalised_s {
	uint32_t ts;
	uint32_t dtmf_ts;
} ts_normalised_t;

struct switch_rtp_write_state {
	uint8_t initialized;
	uint16_t seq;
	uint32_t ts;
	uint32_t last_write_ts;
	uint32_t last_write_samplecount;
	switch_time_t last_write_timestamp;
	uint32_t reset;
	uint8_t need_mark;
	ts_normalize_t ts_norm;
	uint16_t last_write_seq;
	uint8_t video_delta_mode;
	uint8_t video_frame_open;
	uint8_t video_frame_last_set;
	uint32_t video_frame_src_ts;
	uint32_t video_frame_out_ts;
	uint32_t video_frame_last_src_ts;
	uint32_t video_frame_last_out_ts;
	switch_time_t video_frame_last_timestamp;
};

static switch_status_t rtp_add_mid_extension(rtp_msg_t *send_msg, switch_size_t *bytes, uint8_t ext_id, const char *mid, switch_bool_t drop_peer_extensions, switch_size_t trusted_payload_offset);
static switch_status_t rtp_strip_header_extensions(rtp_msg_t *send_msg, switch_size_t *bytes, switch_size_t trusted_payload_offset);
static switch_status_t rtp_remove_mid_extension(rtp_msg_t *send_msg, switch_size_t *bytes, uint8_t ext_id, switch_size_t trusted_payload_offset);
static switch_status_t rtp_apply_mid_extension(switch_rtp_t *rtp_session, rtp_msg_t *send_msg, switch_size_t *bytes, uint8_t ext_id, const char *mid, switch_bool_t drop_peer_extensions, switch_size_t trusted_payload_offset, uint8_t source_mid_ext_id);
struct trickle_cb_ctx {
	switch_ice_candidate_cb_t cb;
	void *user_data;
};

/* Forward decls */
static switch_status_t parse_cand_line(const char *line, switch_rtp_ice_cand_t *out);
typedef struct switch_rtp_inject_auto_adj_source_s switch_rtp_inject_auto_adj_source_t;

/* Learning-source tracking capacity. The index has four times as many slots as there are entries,
 * and a source sits within RTP_AUTO_ADJ_SOURCE_PROBES slots of its home slot, so a lookup or an
 * insert touches at most that many slots. */
#define RTP_AUTO_ADJ_SOURCES_MAX 256
#define RTP_AUTO_ADJ_SOURCE_SLOTS 1024
#define RTP_AUTO_ADJ_SOURCE_PROBES 8
/* Expired sources removed per maintenance pass. */
#define RTP_AUTO_ADJ_SOURCE_EXPIRE_PER_STEP 8
#define RTP_AUTO_ADJ_SLOT_EMPTY 0
#define RTP_AUTO_ADJ_SLOT_TOMBSTONE UINT16_MAX

struct switch_rtp_inject_auto_adj_source_s {
	int count;
	int pppt;
	switch_time_t ts;
	uint8_t init;
	switch_time_t last_seen;
	/* Index slot that holds this entry. */
	uint16_t slot;
	switch_rtp_inject_auto_adj_source_t *lru_prev;
	/* Next in the expiry order, or next free entry. */
	switch_rtp_inject_auto_adj_source_t *lru_next;
	char key[50];
};

/* Allocated once, at creation, when the opt-in is enabled. Index slots hold an entry number plus
 * one, RTP_AUTO_ADJ_SLOT_EMPTY or RTP_AUTO_ADJ_SLOT_TOMBSTONE. */
typedef struct {
	switch_rtp_inject_auto_adj_source_t entries[RTP_AUTO_ADJ_SOURCES_MAX];
	uint16_t slots[RTP_AUTO_ADJ_SOURCE_SLOTS];
	switch_rtp_inject_auto_adj_source_t *free_list;
	/* Per-session seed for the home-slot hash. */
	uint32_t seed;
} switch_rtp_inject_auto_adj_table_t;

typedef struct {
	const char *name;
	/* Datagrams in the current one-second window; saturates. */
	uint32_t count;
	/* Rate of the last complete window, or of the open first window. */
	uint32_t pps;
	/* Window start; 0 until the next maintenance opens the window. */
	switch_time_t ts;
	switch_sockaddr_t *last_address;
	switch_time_t last_alert_log;
	uint8_t init;
	switch_rtp_inject_auto_adj_table_t *auto_adj_sources;
	switch_rtp_inject_auto_adj_source_t *lru_head;
	switch_rtp_inject_auto_adj_source_t *lru_tail;
	uint32_t auto_adj_sources_count;
	/* Datagrams rejected because their source could not be tracked; wraps. */
	uint32_t auto_adj_untracked;
} switch_rtp_inject_dos_packet_t;

typedef struct {
	switch_rtp_inject_dos_packet_t rtp;
	switch_rtp_inject_dos_packet_t rtcp;
	switch_rtp_inject_dos_packet_t dtls;
	switch_rtp_inject_dos_packet_t stun;
	switch_rtp_inject_dos_packet_t unknown;
	uint16_t packet_not_advertised_reject_thr;
	/* Datagrams rejected by the admission checks; wraps, only differences are meaningful. */
	uint32_t rejected;
	/* Rejects the current public read may still consume from the socket; set when it starts. */
	uint32_t read_rejects_left;
	/* Set when a category counts a datagram; cleared once every category is idle again. */
	uint8_t maintain;
	/* Maintenance passes run; wraps, only differences are meaningful. */
	uint32_t maintenance_runs;
	/* Tests only: when set, maintenance on the receive path uses this time. */
	switch_time_t clock_pin;
	/* The packet time in microseconds, set at creation and on every interval change. */
	switch_time_t ptime_us;
} switch_rtp_inject_dos_t;

#define RTP_PACKET_NOT_ADVERTISED_REJECT_THR_MIN 5
#define RTP_AUTO_ADJ_SOURCE_AGE_LIMIT_MAX_US 5000000
#define RTP_AUTO_ADJ_SOURCE_AGE_LIMIT_MIN_US 500000
/* Expiry shortens linearly from the maximum to the minimum age as the table fills, from a
 * sixteenth of capacity (the proportion upstream used) to full. */
#define RTP_AUTO_ADJ_SOURCE_PRESSURE_LOW (RTP_AUTO_ADJ_SOURCES_MAX / 16)
#define RTP_AUTO_ADJ_SOURCE_PRESSURE_HIGH RTP_AUTO_ADJ_SOURCES_MAX
#define RTP_AUTO_ADJ_SOURCE_AGE_LIMIT_PTIME_FACTOR 4

/* Each component owns an unresolved episode and a bounded replay cache. */
typedef struct {
	uint8_t conflicts;
	switch_time_t request_expires[ICE_CONTROLLING_LOCK_REPLAY_SLOTS];
	switch_time_t request_suppressed_until;
	char request_id[ICE_CONTROLLING_LOCK_REPLAY_SLOTS][12];
	const char *request_user[ICE_CONTROLLING_LOCK_REPLAY_SLOTS];
	const char *request_pass[ICE_CONTROLLING_LOCK_REPLAY_SLOTS];
	const char *request_rpass[ICE_CONTROLLING_LOCK_REPLAY_SLOTS];
	switch_time_t deadline;
} switch_ice_controlling_lock_component_t;

typedef struct {
	uint8_t cached;
	uint8_t enabled;
	uint8_t failed;
	switch_ice_controlling_lock_component_t component[2];
} switch_ice_controlling_lock_t;

static switch_rtp_inject_auto_adj_table_t *switch_rtp_inject_auto_adj_table_new(switch_memory_pool_t *pool);

struct switch_rtp {
	switch_rtp_pvt_dtls_destination_hook_t dtls_destination_hook;
	void *dtls_destination_hook_data;
	/*
	 * Two sockets are needed because we might be transcoding protocol families
	 * (e.g. receive over IPv4 and send over IPv6). In case the protocol
	 * families are equal, sock_input == sock_output and only one socket is
	 * used.
	 */
	switch_socket_t *sock_input, *sock_output, *rtcp_sock_input, *rtcp_sock_output;
	switch_pollfd_t *read_pollfd, *rtcp_read_pollfd;
	switch_pollfd_t *jb_pollfd;
	uint32_t poll_timeout_s;

	switch_sockaddr_t *local_addr, *rtcp_local_addr;
	rtp_msg_t send_msg;
	rtcp_msg_t rtcp_send_msg;
	switch_rtcp_frame_t rtcp_frame;

	uint8_t send_rr;
	uint8_t fir_seq;
	uint16_t fir_count;
	uint16_t pli_count;
	uint32_t cur_tmmbr;
	uint32_t tmmbr;
	uint32_t tmmbn;

	ts_normalize_t ts_norm;
	ts_normalised_t ts_normalised;
	switch_sockaddr_t *remote_addr, *rtcp_remote_addr;
	rtp_msg_t recv_msg;
	rtcp_msg_t rtcp_recv_msg;
	rtcp_msg_t *rtcp_recv_msg_p;
	rtp_msg_t last_recv_msg;
	switch_status_t last_poll_status;
	switch_size_t last_recv_bytes;

	uint32_t autoadj_window;
	uint32_t autoadj_threshold;
	uint32_t autoadj_tally;
	uint32_t autoadj_wait_for_advertised_interval;
	switch_time_t autoadj_last_ts;

	uint32_t rtcp_autoadj_window;
	uint32_t rtcp_autoadj_threshold;
	uint32_t rtcp_autoadj_tally;

	srtp_ctx_t *send_ctx[2];
	srtp_ctx_t *recv_ctx[2];

	srtp_policy_t send_policy[2];
	srtp_policy_t recv_policy[2];

	uint32_t srtp_errs[2];
	uint32_t srctp_errs[2];

	int srtp_idx_rtp;
	int srtp_idx_rtcp;

	switch_fork_state_t fork;

	switch_dtls_t *dtls;
	switch_dtls_t *rtcp_dtls;
	switch_time_t dtls_checks_started;
	uint32_t dtls_destroy_count;
	rtp_hdr_t last_rtp_hdr;

	uint16_t seq;
	uint32_t ssrc;
	uint32_t remote_ssrc;
	uint32_t rtcp_fb_local_ssrc;
	uint32_t rtcp_fb_remote_ssrc;
	uint32_t last_jb_read_ssrc;
	int8_t sending_dtmf;
	uint8_t need_mark;
	switch_payload_t payload;
	switch_rtp_invalid_handler_t invalid_handler;
	void *private_data;
	uint32_t ts;
	//uint32_t last_clock_ts;
	uint32_t last_write_ts;
	uint32_t sent_frames;
	uint32_t sent_frame_ts;
	switch_bool_t sent_frame_ts_kept;
	uint32_t raw_ts_offset;		/* added to forwarded audio ts after generated frames */
	uint8_t raw_ts_forwarded;
	uint8_t raw_ts_generated;
	uint32_t raw_ts_anchor;		/* last forwarded audio ts sent */
	switch_time_t raw_ts_anchor_time;
	uint32_t last_read_ts;
	uint32_t prev_read_ts;
	uint32_t last_cng_ts;
	uint32_t last_write_samplecount;
	uint32_t delay_samples;
	uint32_t next_write_samplecount;
	uint32_t max_next_write_samplecount;
	uint32_t queue_delay;
	switch_time_t last_write_timestamp;
	uint32_t raw_ts_rebase_offset;
	uint32_t raw_ts_rebase_anchor_ts;
	switch_time_t raw_ts_rebase_anchor_time;
	uint8_t raw_ts_rebase_anchor_valid;
	uint32_t raw_ts_rate;
	uint32_t flags[SWITCH_RTP_FLAG_INVALID];
	uint8_t bundle_has_video;
	switch_memory_pool_t *pool;
	switch_sockaddr_t *from_addr, *rtp_from_addr, *rtcp_from_addr, *bundle_internal_addr, *bundle_external_addr;
	char *rx_host;
	switch_port_t rx_port;
	switch_rtp_ice_t ice;
	switch_rtp_ice_t rtcp_ice;
	char ice_tie_breaker[8];
	/* Opt-in controlling lock; unresolved episodes survive trickle/reset. */
	switch_ice_controlling_lock_t controlling_lock;
	char *timer_name;
	char *local_host_str;
	char *remote_host_str;
	char *eff_remote_host_str;
	char from_host_str[50];
	switch_time_t first_stun;
	switch_time_t last_stun;
	uint32_t samples_per_interval;
	uint32_t samples_per_second;
	uint32_t conf_samples_per_interval;
	switch_time_t rtcp_last_sent;
	uint32_t rsamples_per_interval;
	uint32_t ms_per_packet;
	uint32_t one_second;
	uint32_t consecutive_flaws;
	uint32_t jitter_lead;
	double old_mean;
	switch_time_t next_stat_check_time;
	switch_port_t local_port;
	switch_port_t remote_port;
	switch_port_t eff_remote_port;
	switch_port_t remote_rtcp_port;

	struct switch_rtp_vad_data vad_data;
	struct switch_rtp_rfc2833_data dtmf_data;
	struct switch_ext_audio_level_data ext_audio_level_data;
	switch_payload_t te;
	switch_payload_t recv_te;
	switch_payload_t cng_pt;
	switch_mutex_t *flag_mutex;
	switch_mutex_t *read_mutex;
	switch_mutex_t *write_mutex;
	switch_mutex_t *mid_mutex;
	switch_mutex_t *bundle_video_frame_lock;  /* serializes video frame burst vs audio */
	/* Drain-open-frame-first: the video writer signals that a VP8 frame is
	   mid-emission so the audio writer can briefly defer, keeping fragments
	   contiguous on the shared BUNDLE 5-tuple.  All reads/writes of these
	   two fields are protected by bundle_video_frame_lock. */
	uint8_t bundle_video_frame_in_progress;
	switch_time_t bundle_video_frame_open_us;
	uint32_t bundle_audio_pt_restamped_total;
	uint32_t mid_rewrite_drop_total;
	switch_payload_t bundle_audio_pt;  /* local egress audio PT, immune to video set_default_payload on shared BUNDLE session */
	switch_mutex_t *ice_mutex;
	switch_rtp_pvt_lock_test_hook_t pvt_write_locked_hook;
	switch_rtp_pvt_lock_test_hook_t pvt_rtcp_stun_dispatch_hook;
	switch_rtp_pvt_lock_test_hook_t pvt_dtls_destination_update_hook;
	switch_rtp_pvt_lock_test_hook_t pvt_rtcp_dtls_post_process_hook;
	void *pvt_lock_test_hook_data;
	switch_rtp_pvt_lock_test_hook_t pvt_dtls_restart_prepare_hook;
	void *pvt_dtls_restart_prepare_hook_data;
	switch_rtp_pvt_lock_test_hook_t pvt_dtls_restart_transport_hook;
	void *pvt_dtls_restart_transport_hook_data;
	uint8_t pvt_dtls_restart_transport_fail;
	switch_mutex_t *sock_mutex;
	switch_timer_t timer;
	switch_timer_t write_timer;
	uint8_t ready;
	uint8_t cn;
	switch_jb_t *jb;
	switch_jb_t *vb;
	switch_jb_t *vbw;
	uint32_t max_missed_packets;
	uint32_t missed_count;
	switch_time_t last_media;
	uint32_t media_timeout;
	rtp_msg_t write_msg;
	switch_rtp_crypto_key_t *crypto_keys[SWITCH_RTP_CRYPTO_MAX];
	int reading;
	int writing;
	char *stun_ip;
	switch_port_t stun_port;
	int from_auto;
	uint32_t cng_count;
	switch_rtp_bug_flag_t rtp_bugs;
	switch_rtp_stats_t stats;
	switch_rtcp_video_stats_t rtcp_vstats;
	uint32_t clean_stream;
	uint32_t bad_stream;
	uint32_t recovering_stream;

	uint32_t hot_hits;
	uint32_t sync_packets;
	int rtcp_interval;
	int rtcp_sent_packets;
	switch_bool_t rtcp_fresh_frame;

	switch_time_t send_time;
	switch_byte_t auto_adj_used;
	switch_byte_t rtcp_auto_adj_used;
	uint8_t pause_jb;
	uint16_t last_seq;
	uint16_t last_write_seq;
	uint8_t video_delta_mode;
	uint8_t video_frame_open;
	uint8_t video_frame_last_set;
	uint32_t video_frame_src_ts;
	uint32_t video_frame_out_ts;
	uint32_t video_frame_last_src_ts;
	uint32_t video_frame_last_out_ts;
	switch_time_t video_frame_last_timestamp;
	switch_time_t last_read_time;
	switch_time_t last_publish_stats;
	int publish_stats_interval_ms;
	switch_size_t last_flush_packet_count;
	uint32_t interdigit_delay;
	uint32_t ignore_rtp_during_dtmf_timeout;
	switch_core_session_t *session;
	payload_map_t **pmaps;
	payload_map_t *pmap_tail;
	kalman_estimator_t *estimators[KALMAN_SYSTEM_MODELS];
	cusum_kalman_detector_t *detectors[KALMAN_SYSTEM_MODELS];
	switch_time_t last_adj;
	switch_time_t adj_window;
	uint32_t elapsed_stun;
	uint32_t elapsed_media;
	uint32_t elapsed_adj;
	uint8_t has_rtp;
	uint8_t has_rtcp;
	uint8_t has_ice;
	uint8_t has_dtls;
	uint8_t punts;
	uint8_t clean;
	uint32_t last_max_vb_frames;
	int skip_timer;
	uint32_t prev_nacks_inflight;
	rtcp_probe_func rtcp_probe;
	uint8_t send_rtp_exts_size;
	uint8_t send_rtp_exts_written;
	uint32_t recv_rtp_exts_size;
	uint8_t num_remote_extensions;
	rtp_extension_t remote_extensions[MAX_RTP_EXTENSIONS];
	uint8_t ext_total_len;
	ext_mid_t ext_mid;
	struct trickle_cb_ctx trickle;
	switch_rtp_inject_dos_t inject_dos;
};

#if 0
struct switch_rtcp_report_block {
	uint32_t ssrc; /* The SSRC identifier of the source to which the information in this reception report block pertains. */
	unsigned int fraction :8; /* The fraction of RTP data packets from source SSRC_n lost since the previous SR or RR packet was sent */
	int lost :24; /* The total number of RTP data packets from source SSRC_n that have been lost since the beginning of reception */
	uint32_t highest_sequence_number_received;
	uint32_t jitter; /* An estimate of the statistical variance of the RTP data packet interarrival time, measured in timestamp units and expressed as an unsigned integer. */
	uint32_t lsr; /* The middle 32 bits out of 64 in the NTP timestamp */
	uint32_t dlsr; /* The delay, expressed in units of 1/65536 seconds, between receiving the last SR packet from source SSRC_n and sending this reception report block */
};
#endif

struct switch_rtcp_sr_head {
	uint32_t ssrc;
	uint32_t ntp_msw;
	uint32_t ntp_lsw;
	uint32_t ts;
	uint32_t pc;
	uint32_t oc;
};

#if 0
struct switch_rtcp_sender_info {
	uint32_t ntp_msw;
	uint32_t ntp_lsw;
	uint32_t ts;
	uint32_t pc;
	uint32_t oc;
};
#endif

struct switch_rtcp_sender_report {
	uint32_t ssrc;
	struct switch_rtcp_sender_info sender_info;
	struct switch_rtcp_report_block report_block;
};

struct switch_rtcp_receiver_report {
	uint32_t ssrc;
	struct switch_rtcp_report_block report_block;
};

typedef enum {
	RESULT_CONTINUE,
	RESULT_GOTO_END,
	RESULT_GOTO_RECVFROM,
	RESULT_GOTO_TIMERCHECK
} handle_rfc2833_result_t;

SWITCH_DECLARE(switch_status_t) switch_rtp_handle_extensions(switch_rtp_t *rtp_session, switch_size_t packet_bytes);
SWITCH_DECLARE(void) do_2833(switch_rtp_t *rtp_session);
static switch_status_t switch_rtp_sendto(switch_rtp_t *rtp_session, switch_socket_t *sock, switch_sockaddr_t *where, int32_t flags, rtp_msg_t *send_msg, switch_size_t *len);

SWITCH_DECLARE(switch_status_t) switch_rtp_get_extension_info(
        switch_rtp_t *rtp_session,
        switch_rtp_ext_info_t *info)
{
	if (!rtp_session || !info) return SWITCH_STATUS_FALSE;

	memset(info, 0, sizeof(*info));

	switch_mutex_lock(rtp_session->write_mutex);

	if (rtp_session->write_msg.header.x && rtp_session->write_msg.ext) {
		info->has_ext = SWITCH_TRUE;
		info->profile = (uint16_t)ntohs(rtp_session->write_msg.ext->profile);
		info->length_words = (uint16_t)ntohs(rtp_session->write_msg.ext->length);
	} else if (rtp_session->send_msg.header.x && rtp_session->send_msg.ext) {
		info->has_ext = SWITCH_TRUE;
		info->profile = (uint16_t)ntohs(rtp_session->send_msg.ext->profile);
		info->length_words = (uint16_t)ntohs(rtp_session->send_msg.ext->length);
	}

	switch_mutex_unlock(rtp_session->write_mutex);
	return SWITCH_STATUS_SUCCESS;
}

#define rtp_type(rtp_session) rtp_session->flags[SWITCH_RTP_FLAG_TEXT] ?  "text" : (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] ? "video" : "audio")
#define rtp_has_video_feedback(rtp_session) ((rtp_session)->flags[SWITCH_RTP_FLAG_VIDEO] || (rtp_session)->bundle_has_video)
#define rtp_feedback_local_ssrc(rtp_session) (((rtp_session)->bundle_has_video && !(rtp_session)->flags[SWITCH_RTP_FLAG_VIDEO] && (rtp_session)->rtcp_fb_local_ssrc) ? (rtp_session)->rtcp_fb_local_ssrc : (rtp_session)->ssrc)
#define rtp_feedback_remote_ssrc(rtp_session) (((rtp_session)->bundle_has_video && !(rtp_session)->flags[SWITCH_RTP_FLAG_VIDEO] && (rtp_session)->rtcp_fb_remote_ssrc) ? (rtp_session)->rtcp_fb_remote_ssrc : (rtp_session)->remote_ssrc)

#define FORK_SSRC_CHECK 0

#ifndef TRICKLE_EOC_MAX_ENTRIES
#define TRICKLE_EOC_MAX_ENTRIES 4096
#endif

typedef struct trickle_eoc_kv_s {
	const void *rtp;
	char        mid[64];
	int         mline_index;
	struct trickle_eoc_kv_s *next;
} trickle_eoc_kv_t;

static trickle_eoc_kv_t *g_trickle_eoc_head = NULL;
static int g_trickle_eoc_size = 0;
static switch_mutex_t *g_trickle_eoc_mutex = NULL;

static int trickle_eoc_is_sealed(const void *rtp, const char *mid, int mline_index)
{
	trickle_eoc_kv_t *it;
	int found = 0;

	if (g_trickle_eoc_mutex) {
		switch_mutex_lock(g_trickle_eoc_mutex);
	}

	it = g_trickle_eoc_head;
	while (it) {
		if (it->rtp == rtp && it->mline_index == mline_index && strcmp(it->mid, mid ? mid : "") == 0) {
			found = 1;
			break;
		}
		it = it->next;
	}

	if (g_trickle_eoc_mutex) {
		switch_mutex_unlock(g_trickle_eoc_mutex);
	}

	return found;
}

static void trickle_eoc_seal(switch_rtp_t *rtp_session, const char *mid, int mline_index)
{
	trickle_eoc_kv_t *n;
	size_t len;
	const char *mmid;

	if (!rtp_session) {
		return;
	}

	mmid = mid ? mid : "";

	if (trickle_eoc_is_sealed((const void *)rtp_session, mmid, mline_index)) {
		return;
	}

	switch_zmalloc(n, sizeof(*n));
	n->rtp = (const void *)rtp_session;
	n->mline_index = mline_index;

	len = strlen(mmid);
	if (len >= sizeof(n->mid)) {
		len = sizeof(n->mid) - 1;
	}

	if (len) {
		memcpy(n->mid, mmid, len);
		n->mid[len] = '\0';
	} else {
		n->mid[0] = '\0';
	}

	if (g_trickle_eoc_mutex) {
		switch_mutex_lock(g_trickle_eoc_mutex);
	}

	if (g_trickle_eoc_size >= TRICKLE_EOC_MAX_ENTRIES) {
		trickle_eoc_kv_t *it = g_trickle_eoc_head, *prev = NULL;
		while (it && it->next) { prev = it; it = it->next; }
		if (it) {
			if (prev) {
				prev->next = NULL;
			} else {
				g_trickle_eoc_head = NULL;
			}
			switch_safe_free(it);
			if (g_trickle_eoc_size > 0) g_trickle_eoc_size--;
		}
	}

	n->next = g_trickle_eoc_head;
	g_trickle_eoc_head = n;
	g_trickle_eoc_size++;

	if (g_trickle_eoc_mutex) {
		switch_mutex_unlock(g_trickle_eoc_mutex);
	}
}

static void trickle_eoc_cleanup(const void *rtp)
{
	trickle_eoc_kv_t *it, *prev = NULL;

	if (g_trickle_eoc_mutex) {
		switch_mutex_lock(g_trickle_eoc_mutex);
	}

	it = g_trickle_eoc_head;
	while (it) {
		if (it->rtp == rtp) {
			trickle_eoc_kv_t *stale = it;
			if (prev) {
				prev->next = it->next;
			} else {
				g_trickle_eoc_head = it->next;
			}
			it = it->next;
			switch_safe_free(stale);
			 if (g_trickle_eoc_size > 0) g_trickle_eoc_size--;
			continue;
		}
		prev = it;
		it = it->next;
	}

	if (g_trickle_eoc_mutex) {
		switch_mutex_unlock(g_trickle_eoc_mutex);
	}
}

static switch_bool_t ice_candidate_matches_addr(const icand_t *cand, const char *host, switch_port_t port)
{
	return cand && cand->con_addr && host && !strcmp(cand->con_addr, host) && cand->con_port == port;
}

static switch_bool_t ice_candidate_matches_host(const icand_t *cand, const char *host)
{
	return cand && cand->con_addr && host && !strcmp(cand->con_addr, host);
}

static switch_bool_t ice_candidate_is_relay(const icand_t *cand)
{
	return cand && cand->cand_type && !strcasecmp(cand->cand_type, "relay");
}

static const char *ice_candidate_addr_safe(const icand_t *cand)
{
	return (cand && cand->con_addr) ? cand->con_addr : "(null)";
}

static const char *ice_candidate_type_safe(const icand_t *cand)
{
	return (cand && cand->cand_type) ? cand->cand_type : "(unknown)";
}

static void ice_track_inbound_media_candidate(switch_rtp_ice_t *ice, switch_sockaddr_t *from_addr)
{
	char media_buf[80] = "";
	const char *media_host;
	switch_port_t media_port;
	int i;

	if (!ice || !ice->ice_params || !from_addr) {
		return;
	}

	media_host = switch_get_addr(media_buf, sizeof(media_buf), from_addr);
	media_port = switch_sockaddr_get_port(from_addr);

	if (ice->inbound_media_idx > -1 && ice->inbound_media_idx < ice->ice_params->cand_idx[ice->proto] &&
		ice_candidate_matches_addr(&ice->ice_params->cands[ice->inbound_media_idx][ice->proto], media_host, media_port)) {
		ice->inbound_media_us = switch_micro_time_now();
		return;
	}

	for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; ++i) {
		if (ice_candidate_matches_addr(&ice->ice_params->cands[i][ice->proto], media_host, media_port)) {
			ice->inbound_media_idx = i;
			ice->inbound_media_us = switch_micro_time_now();
			break;
		}
	}
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_should_preserve_active_dtls_tuple(switch_sockaddr_t *current_addr,
	switch_sockaddr_t *handshake_peer_addr, dtls_state_t dtls_state, switch_bool_t handshake_peer_set, switch_bool_t is_rtcp)
{
	if (is_rtcp || !current_addr || !handshake_peer_set || !handshake_peer_addr) {
		return SWITCH_FALSE;
	}

	if (dtls_state <= DS_OFF || dtls_state >= DS_READY) {
		return SWITCH_FALSE;
	}

	return switch_cmp_addr(current_addr, handshake_peer_addr, SWITCH_FALSE) ? SWITCH_TRUE : SWITCH_FALSE;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_ice_selection_complete(const ice_t *ice, switch_bool_t rtcp_muxed)
{
	if (!ice || !ice->is_chosen[IPR_RTP]) {
		return SWITCH_FALSE;
	}

	return (rtcp_muxed || ice->is_chosen[IPR_RTCP]) ? SWITCH_TRUE : SWITCH_FALSE;
}

static switch_bool_t ice_selected_tuple_unchanged(const switch_rtp_pvt_ice_tuple_t *tuple)
{
	if (!tuple || !tuple->selected || !tuple->ready || zstr(tuple->transport) ||
		strcasecmp(tuple->transport, "udp") || !tuple->current_addr || !tuple->selected_addr) {
		return SWITCH_FALSE;
	}

	return switch_cmp_addr(tuple->current_addr, tuple->selected_addr, SWITCH_FALSE) ? SWITCH_TRUE : SWITCH_FALSE;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_should_preserve_trickle_dtls(switch_bool_t new_ice,
	switch_bool_t rtp_ready, const switch_rtp_pvt_ice_tuple_t *rtp_tuple,
	switch_bool_t rtcp_muxed, const char *active_remote_ufrag, const char *active_remote_pwd,
	const char *engine_remote_ufrag, const char *engine_remote_pwd,
	dtls_state_t dtls_state, switch_bool_t is_trickle_recheck)
{
	/* Keep separate RTCP on the established reactivation path: its address and
	 * socket are consumed by senders that do not share one retarget lock. */
	if (!new_ice || !rtp_ready || !rtcp_muxed || !is_trickle_recheck || dtls_state != DS_HANDSHAKE ||
		zstr(active_remote_ufrag) || zstr(active_remote_pwd) ||
		zstr(engine_remote_ufrag) || zstr(engine_remote_pwd)) {
		return SWITCH_FALSE;
	}

	if (strcmp(active_remote_ufrag, engine_remote_ufrag) ||
		strcmp(active_remote_pwd, engine_remote_pwd)) {
		return SWITCH_FALSE;
	}

	if (!ice_selected_tuple_unchanged(rtp_tuple)) {
		return SWITCH_FALSE;
	}

	return SWITCH_TRUE;
}

SWITCH_DECLARE(switch_rtp_recovery_nomination_proof_t) switch_rtp_pvt_recovery_dtls_nomination_proof(
	switch_bool_t authenticated_vanilla_use_candidate, switch_bool_t direct_username_match)
{
	return authenticated_vanilla_use_candidate && direct_username_match ?
		SWITCH_RTP_RECOVERY_NOMINATION_AUTHENTICATED_CURRENT : SWITCH_RTP_RECOVERY_NOMINATION_NONE;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_should_guard_recovery_dtls_tuple(switch_sockaddr_t *current_addr,
	switch_sockaddr_t *packet_addr, dtls_state_t dtls_state, switch_bool_t is_rtcp,
	switch_bool_t recovering, switch_rtp_recovery_nomination_proof_t nomination_proof)
{
	if (is_rtcp || !recovering || !current_addr || !packet_addr ||
		(dtls_state != DS_HANDSHAKE && dtls_state != DS_SETUP) ||
		switch_cmp_addr(packet_addr, current_addr, SWITCH_FALSE)) {
		return SWITCH_FALSE;
	}

	return nomination_proof == SWITCH_RTP_RECOVERY_NOMINATION_AUTHENTICATED_CURRENT ? SWITCH_FALSE : SWITCH_TRUE;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_sync_authenticated_recovery_ice_addr(switch_sockaddr_t **ice_addr,
	switch_sockaddr_t *remote_addr, switch_sockaddr_t *nominated_addr, dtls_state_t dtls_state,
	switch_bool_t is_rtcp, switch_bool_t rtcp_mux, switch_bool_t recovering,
	switch_rtp_recovery_nomination_proof_t nomination_proof)
{
	if (!ice_addr || !remote_addr || !nominated_addr || is_rtcp || rtcp_mux || !recovering ||
		(dtls_state != DS_HANDSHAKE && dtls_state != DS_SETUP) ||
		nomination_proof != SWITCH_RTP_RECOVERY_NOMINATION_AUTHENTICATED_CURRENT ||
		!switch_cmp_addr(remote_addr, nominated_addr, SWITCH_FALSE)) {
		return SWITCH_FALSE;
	}

	*ice_addr = remote_addr;
	return SWITCH_TRUE;
}

static switch_bool_t ice_should_preserve_active_dtls_tuple(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice, switch_dtls_t *dtls, switch_bool_t is_rtcp)
{
	if (!rtp_session || !ice || !dtls) {
		return SWITCH_FALSE;
	}

	return switch_rtp_pvt_should_preserve_active_dtls_tuple(ice->addr, dtls->handshake_peer_addr, dtls->state,
		dtls->handshake_peer_set ? SWITCH_TRUE : SWITCH_FALSE, is_rtcp);
}

static uint32_t ice_prflx_bootstrap_ms(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice)
{
	if (!ice->prflx_bootstrap_cached) {
		switch_channel_t *channel = rtp_session->session ? switch_core_session_get_channel(rtp_session->session) : NULL;

		if (channel) {
			const char *bootstrap_var = switch_channel_get_variable(channel, "rtp_ice_prflx_bootstrap");
			const char *require_use_candidate_var = switch_channel_get_variable(channel, "rtp_ice_prflx_bootstrap_require_use_candidate");
			int raw = switch_safe_atoi(
				switch_channel_get_variable(channel, "rtp_ice_prflx_bootstrap_ms"),
				DEFAULT_ICE_PRFLX_BOOTSTRAP_MS);

			ice->prflx_bootstrap_enabled = bootstrap_var && switch_true(bootstrap_var);
			ice->prflx_bootstrap_require_use_candidate = zstr(require_use_candidate_var) || switch_true(require_use_candidate_var);
			ice->prflx_bootstrap_ms = (raw > 0) ? (uint32_t)raw : 0;
		} else {
			ice->prflx_bootstrap_enabled = 0;
			ice->prflx_bootstrap_require_use_candidate = 1;
			ice->prflx_bootstrap_ms = 0;
		}

		ice->prflx_bootstrap_cached = 1;
	}

	return ice->prflx_bootstrap_enabled ? ice->prflx_bootstrap_ms : 0;
}

static int switch_rtp_find_prflx_candidate(switch_rtp_ice_t *ice)
{
	int i;

	if (!ice || !ice->ice_params) {
		return -1;
	}

	for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; ++i) {
		if (ice->ice_params->cands[i][ice->proto].cand_type &&
			!strcasecmp(ice->ice_params->cands[i][ice->proto].cand_type, "prflx")) {
			return i;
		}
	}

	return -1;
}

static int switch_rtp_add_prflx_candidate(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice, const char *host,
	switch_port_t port, uint32_t priority, switch_bool_t use_candidate, switch_bool_t mark_ready)
{
	icand_t *cand;
	int idx;
	int prflx_idx;

	if (!rtp_session || !ice || !ice->ice_params || zstr(host) || !port) {
		return -1;
	}

	for (idx = 0; idx < ice->ice_params->cand_idx[ice->proto]; ++idx) {
		if (ice_candidate_matches_addr(&ice->ice_params->cands[idx][ice->proto], host, port)) {
			cand = &ice->ice_params->cands[idx][ice->proto];
			if (mark_ready) {
				cand->responsive = 1;
				cand->ready = 1;
			}
			if (use_candidate) {
				cand->use_candidate = 1;
			}
			return idx;
		}
	}

	prflx_idx = switch_rtp_find_prflx_candidate(ice);
	if (prflx_idx > -1) {
		return -1;
	}

	if (ice->ice_params->cand_idx[ice->proto] >= MAX_CAND) {
		return -1;
	}

	idx = ice->ice_params->cand_idx[ice->proto]++;
	cand = &ice->ice_params->cands[idx][ice->proto];
	memset(cand, 0, sizeof(*cand));
	cand->foundation = switch_core_strdup(rtp_session->pool, "prflx");
	cand->component_id = ice->proto == IPR_RTCP ? 2 : 1;
	cand->transport = switch_core_strdup(rtp_session->pool, "udp");
	cand->priority = priority;
	cand->con_addr = switch_core_strdup(rtp_session->pool, host);
	cand->con_port = port;
	cand->cand_type = switch_core_strdup(rtp_session->pool, "prflx");
	cand->responsive = mark_ready ? 1 : 0;
	cand->ready = mark_ready ? 1 : 0;
	cand->use_candidate = use_candidate ? 1 : 0;

	return idx;
}

static void switch_rtp_change_ice_dest(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice, const char *host, switch_port_t port)
{
	int is_rtcp = ice == &rtp_session->rtcp_ice;
	const char *err = "";
	int i;
	int ice_cand_found_idx = -1;

	for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; ++i) {
		if (ice_candidate_matches_addr(&ice->ice_params->cands[i][ice->proto], host, port)) {
			ice_cand_found_idx = i;
		}
	}

	if (ice_cand_found_idx < 0) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "ICE candidate [%s:%d] replaced with [%s:%d]\n",
			ice_candidate_addr_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]), ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port, host, port);
		ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_addr = switch_core_strdup(rtp_session->pool, host);
		ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port = port;
	} else {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "ICE chosen candidate [%s:%d] set to idx [%d]\n", host, port, ice_cand_found_idx);
		ice->ice_params->chosen[ice->proto] = ice_cand_found_idx;
	}

	ice->missed_count = 0;

	if (is_rtcp) {
		ice->addr = rtp_session->rtcp_remote_addr;
	} else {
		switch_rtp_set_remote_address(rtp_session, host, port, 0, SWITCH_FALSE, &err);

		if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
			ice->addr = rtp_session->remote_addr;
		}
	}

}

static inline switch_channel_t *cand_get_channel(const switch_rtp_t *rtp_session);
static inline switch_log_level_t ice_dbg_level(const switch_rtp_t *rtp_session);
static inline void ice_log_cand(const switch_rtp_t *rtp_session, const char *action, const char *reason,
                                const char *mid, int mline_index,
                                int component_id, const char *transport,
                                const char *ip, int port,
                                const char *extra_fmt, ...);
static inline int addr_family_guess(const char *ip);
static inline switch_bool_t ice_remote_ip_is_acceptable(const switch_rtp_t *rtp_session, const char *ip, const char *transport, int *out_family);


static handle_rfc2833_result_t handle_rfc2833(switch_rtp_t *rtp_session, switch_size_t bytes, int *do_cng)
{

	if (rtp_session->flags[SWITCH_RTP_FLAG_DTMF_ON]) {
		rtp_session->flags[SWITCH_RTP_FLAG_DTMF_ON]++;

		if (rtp_session->flags[SWITCH_RTP_FLAG_DTMF_ON] > DTMF_SANITY) {
			rtp_session->flags[SWITCH_RTP_FLAG_DTMF_ON] = 0;
		} else {
			rtp_session->stats.inbound.last_processed_seq = 0;
		}
	}


#ifdef DEBUG_2833
	if (rtp_session->dtmf_data.in_digit_sanity && !(rtp_session->dtmf_data.in_digit_sanity % 100)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "sanity %d %ld\n", rtp_session->dtmf_data.in_digit_sanity, bytes);
	}
#endif

	if (rtp_session->dtmf_data.in_digit_sanity && !--rtp_session->dtmf_data.in_digit_sanity) {

		rtp_session->dtmf_data.last_digit = 0;
		rtp_session->dtmf_data.in_digit_ts = 0;
		rtp_session->dtmf_data.in_digit_queued = 0;
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Failed DTMF sanity check.\n");
	}

	if (!bytes) return RESULT_CONTINUE;


	/* RFC2833 ... like all RFC RE: VoIP, guaranteed to drive you to insanity!
	   We know the real rules here, but if we enforce them, it's an interop nightmare so,
	   we put up with as much as we can so we don't have to deal with being punished for
	   doing it right. Nice guys finish last!
	*/

	if (bytes > rtp_header_len && !rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] &&
		rtp_session->last_rtp_hdr.pt == rtp_session->recv_te) {
		switch_size_t len = bytes - rtp_header_len;
		unsigned char *packet = (unsigned char *) RTP_BODY(rtp_session);
		int end;
		uint16_t duration;
		char key;
		uint16_t in_digit_seq;
		uint32_t ts;

		rtp_session->stats.inbound.last_processed_seq = 0;

		if (!(packet[0] || packet[1] || packet[2] || packet[3]) && len >= 8) {
			packet += 4;
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "DTMF payload offset by 4 bytes.\n");
		}

		if (!(packet[0] || packet[1] || packet[2] || packet[3]) && rtp_session->dtmf_data.in_digit_ts) {
			switch_core_session_t *session = switch_core_memory_pool_get_data(rtp_session->pool, "__session");
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Failed DTMF payload check.\n");
			rtp_session->dtmf_data.last_digit = 0;
			rtp_session->dtmf_data.in_digit_ts = 0;
			rtp_session->dtmf_data.in_digit_sanity = 0;
			rtp_session->dtmf_data.in_digit_queued = 0;
		}

		end = packet[1] & 0x80 ? 1 : 0;
		duration = (packet[2] << 8) + packet[3];
		key = switch_rfc2833_to_char(packet[0]);
		in_digit_seq = ntohs((uint16_t) rtp_session->last_rtp_hdr.seq);
		ts = htonl(rtp_session->last_rtp_hdr.ts);

		if (rtp_session->flags[SWITCH_RTP_FLAG_PASS_RFC2833]) {

			if (end) {
				rtp_session->flags[SWITCH_RTP_FLAG_DTMF_ON] = DTMF_SANITY - 3;
			} else if (!rtp_session->flags[SWITCH_RTP_FLAG_DTMF_ON]) {
				rtp_session->flags[SWITCH_RTP_FLAG_DTMF_ON] = 1;
			}

			return RESULT_CONTINUE;
		}

		if (in_digit_seq < rtp_session->dtmf_data.in_digit_seq) {
			if (rtp_session->dtmf_data.in_digit_seq - in_digit_seq > 100) {
				rtp_session->dtmf_data.in_digit_seq = 0;
			}
		}
#ifdef DEBUG_2833
		if (!(packet[0] || packet[1] || packet[2] || packet[3]) && len >= 8) {
			len -= 4;
		}
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "packet[%d]: %02x %02x %02x %02x\n", (int) len, (unsigned char) packet[0], (unsigned char) packet[1], (unsigned char) packet[2], (unsigned char) packet[3]);
#endif

		if (in_digit_seq > rtp_session->dtmf_data.in_digit_seq) {

			rtp_session->dtmf_data.in_digit_seq = in_digit_seq;
#ifdef DEBUG_2833

			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "read: %c %u %u %u %u %d %d %s\n",
							  key, in_digit_seq, rtp_session->dtmf_data.in_digit_seq,
				   ts, duration, rtp_session->last_rtp_hdr.m, end, end && !rtp_session->dtmf_data.in_digit_ts ? "ignored" : "");
#endif


			if (rtp_session->dtmf_data.in_digit_ts && rtp_session->dtmf_data.in_digit_ts != ts) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "TS changed from last packet, resetting....\n");
				rtp_session->dtmf_data.last_digit = 0;
				rtp_session->dtmf_data.in_digit_ts = 0;
				rtp_session->dtmf_data.in_digit_sanity = 0;
				rtp_session->dtmf_data.in_digit_queued = 0;
			}


			if (!rtp_session->dtmf_data.in_digit_queued && rtp_session->dtmf_data.in_digit_ts) {
				if ((rtp_session->rtp_bugs & RTP_BUG_IGNORE_DTMF_DURATION)) {
					switch_dtmf_t dtmf = { key, switch_core_min_dtmf_duration(0), 0, SWITCH_DTMF_RTP };
#ifdef DEBUG_2833
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Early Queuing digit %c:%d\n", dtmf.digit, dtmf.duration / 8);
#endif
					switch_rtp_queue_rfc2833_in(rtp_session, &dtmf);
					rtp_session->dtmf_data.in_digit_queued = 1;
				}

				if (rtp_session->jb && (rtp_session->rtp_bugs & RTP_BUG_FLUSH_JB_ON_DTMF)) {
					switch_jb_reset(rtp_session->jb);
				}

			}

			/* only set sanity if we do NOT ignore the packet */
			if (rtp_session->dtmf_data.in_digit_ts) {
				rtp_session->dtmf_data.in_digit_sanity = 2000;
			}

			if (rtp_session->dtmf_data.last_duration > duration &&
				rtp_session->dtmf_data.last_duration > 0xFC17 && ts == rtp_session->dtmf_data.in_digit_ts) {
				rtp_session->dtmf_data.flip++;
			}

			if (end) {
				if (!rtp_session->dtmf_data.in_digit_ts && rtp_session->dtmf_data.last_in_digit_ts != ts) {
#ifdef DEBUG_2833
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "start with end packet %d\n", ts);
#endif
					rtp_session->dtmf_data.last_in_digit_ts = ts;
					rtp_session->dtmf_data.in_digit_ts = ts;
					rtp_session->dtmf_data.first_digit = key;
					rtp_session->dtmf_data.in_digit_sanity = 2000;
				}
				if (rtp_session->dtmf_data.in_digit_ts) {
					switch_dtmf_t dtmf = { key, duration, 0, SWITCH_DTMF_RTP };

					if (ts > rtp_session->dtmf_data.in_digit_ts) {
						dtmf.duration += (ts - rtp_session->dtmf_data.in_digit_ts);
					}
					if (rtp_session->dtmf_data.flip) {
						dtmf.duration += rtp_session->dtmf_data.flip * 0xFFFF;
						rtp_session->dtmf_data.flip = 0;
#ifdef DEBUG_2833
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "you're welcome!\n");
#endif
					}
#ifdef DEBUG_2833
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "done digit=%c ts=%u start_ts=%u dur=%u ddur=%u\n",
						   dtmf.digit, ts, rtp_session->dtmf_data.in_digit_ts, duration, dtmf.duration);
#endif

					if (!(rtp_session->rtp_bugs & RTP_BUG_IGNORE_DTMF_DURATION) && !rtp_session->dtmf_data.in_digit_queued) {
#ifdef DEBUG_2833
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Queuing digit %c:%d\n", dtmf.digit, dtmf.duration / 8);
#endif
						switch_rtp_queue_rfc2833_in(rtp_session, &dtmf);
					}

					rtp_session->dtmf_data.last_digit = rtp_session->dtmf_data.first_digit;

					rtp_session->dtmf_data.in_digit_ts = 0;
					rtp_session->dtmf_data.in_digit_sanity = 0;
					rtp_session->dtmf_data.in_digit_queued = 0;
					*do_cng = 1;
				} else {
					if (!switch_rtp_ready(rtp_session)) {
						return RESULT_GOTO_END;
					}
					switch_cond_next();
					return RESULT_GOTO_RECVFROM;
				}

			} else if (!rtp_session->dtmf_data.in_digit_ts) {
#ifdef DEBUG_2833
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "start %u [%c]\n", ts, key);
#endif
				rtp_session->dtmf_data.in_digit_ts = ts;
				rtp_session->dtmf_data.last_in_digit_ts = ts;
				rtp_session->dtmf_data.first_digit = key;
				rtp_session->dtmf_data.in_digit_sanity = 2000;
			}

			rtp_session->dtmf_data.last_duration = duration;
		} else {
#ifdef DEBUG_2833
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "drop: %c %u %u %u %u %d %d\n",
				   key, in_digit_seq, rtp_session->dtmf_data.in_digit_seq, ts, duration, rtp_session->last_rtp_hdr.m, end);
#endif
			switch_cond_next();
			return RESULT_GOTO_RECVFROM;
		}
	}

	if (rtp_session->dtmf_data.in_digit_ts) {
		if (!switch_rtp_ready(rtp_session)) {
			return RESULT_GOTO_END;
		}

		if (!rtp_session->dtmf_data.in_interleaved && rtp_session->last_rtp_hdr.pt != rtp_session->recv_te) {
			/* Drat, they are sending audio still as well as DTMF ok fine..... *sigh* */
			rtp_session->dtmf_data.in_interleaved = 1;
		}

		if (rtp_session->dtmf_data.in_interleaved || (rtp_session->rtp_bugs & RTP_BUG_IGNORE_DTMF_DURATION)) {
			if (rtp_session->last_rtp_hdr.pt == rtp_session->recv_te) {
				return RESULT_GOTO_RECVFROM;
			}
		} else {
			*do_cng = 1;
			return RESULT_GOTO_TIMERCHECK;
		}
	}

	return RESULT_CONTINUE;
}

static int rtp_add_extension_header(switch_rtp_t *rtp_session, rtp_msg_t *send_msg, uint8_t score, void *data, switch_size_t *datalen);
static int rtp_write_ready(switch_rtp_t *rtp_session, uint32_t bytes, int line);
static int global_init = 0;
static void rtp_log_mid_rewrite_drop(switch_rtp_t *rtp_session, rtp_msg_t *send_msg, switch_size_t bytes, switch_size_t trusted_payload_offset, const char *path)
{
	uint32_t total = ++rtp_session->mid_rewrite_drop_total;
	uint8_t ext_id = 0;
	char mid[SWITCH_RTP_MID_MAX_LEN + 1] = "";

	switch_mutex_lock(rtp_session->mid_mutex);
	ext_id = rtp_session->ext_mid.send_ext_id;
	switch_copy_string(mid, rtp_session->ext_mid.local_mid, sizeof(mid));
	switch_mutex_unlock(rtp_session->mid_mutex);

	if (total <= 5 || !(total % 500)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
			"RTP MID rewrite dropped packet path=%s ext_id=%u mid=%s pt=%u seq=%u ssrc=%u bytes=%" SWITCH_SIZE_T_FMT " trusted_payload_offset=%" SWITCH_SIZE_T_FMT " total=%u\n",
			switch_str_nil(path), ext_id, mid,
			send_msg ? send_msg->header.pt : 0, send_msg ? ntohs(send_msg->header.seq) : 0,
			send_msg ? ntohl(send_msg->header.ssrc) : 0, bytes, trusted_payload_offset, total);
	}
}

static int rtp_common_write(switch_rtp_t *rtp_session,
							rtp_msg_t *send_msg, void *data, uint32_t datalen, switch_payload_t payload, uint32_t timestamp, switch_frame_flag_t *flags, switch_rtp_write_state_t *write_state, uint32_t ssrc, uint8_t mid_ext_id, const char *mid, switch_bool_t force_video, switch_size_t trusted_payload_offset, uint8_t source_mid_ext_id);
static int rtp_write_manual_state(switch_rtp_t *rtp_session, switch_rtp_write_state_t *write_state,
							  void *data, uint32_t datalen, uint8_t m, switch_payload_t payload, uint32_t ts,
							  switch_frame_flag_t *flags, uint32_t ssrc, uint8_t mid_ext_id, const char *mid,
							  switch_payload_t in_payload, uint16_t in_seq, uint32_t in_ssrc, uint8_t source_mid_ext_id);


#define MEDIA_TOO_LONG 2000
#define STUN_TOO_LONG 20000
#define ADJ_TOO_LONG 1000

static void calc_elapsed(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice)
{
	switch_time_t ref_point;
	switch_time_t now;

	now = switch_micro_time_now();

	if (ice->last_ok && (!rtp_session->dtls || rtp_session->dtls->state == DS_READY)) {
		ref_point = ice->last_ok;
	} else {
		ref_point = rtp_session->first_stun;
	}

	if (!ref_point) ref_point = now;

	rtp_session->elapsed_stun = (unsigned int) ((now - ref_point) / 1000);

	if (rtp_session->last_media) {
		rtp_session->elapsed_media = (unsigned int) ((now - rtp_session->last_media) / 1000);
	} else {
		rtp_session->elapsed_media = MEDIA_TOO_LONG + 1;
	}

	if (rtp_session->last_adj) {
		rtp_session->elapsed_adj = (unsigned int) ((now - rtp_session->last_adj) / 1000);
	} else {
		rtp_session->elapsed_adj = ADJ_TOO_LONG + 1;
	}
}

static uint32_t ice_mid_call_failover_ms(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice)
{
	if (!ice->mid_call_failover_cached) {
		/* Mid-call ICE failover is default-on, but only after DTLS is ready, the active pair has stale STUN,
		 * media/consent also looks unhealthy, and the peer sent a fresh USE-CANDIDATE for the new pair.
		 * Set rtp_ice_mid_call_failover=false or rtp_ice_mid_call_failover_ms=0 to disable for this leg. */
		switch_channel_t *channel = rtp_session->session ? switch_core_session_get_channel(rtp_session->session) : NULL;
		if (channel) {
			const char *failover_var = switch_channel_get_variable(channel, "rtp_ice_mid_call_failover");
			int raw = switch_safe_atoi(
				switch_channel_get_variable(channel, "rtp_ice_mid_call_failover_ms"),
				DEFAULT_ICE_MID_CALL_FAILOVER_MS);
			ice->mid_call_failover_enabled = zstr(failover_var) || switch_true(failover_var);
			ice->mid_call_failover_ms = (raw > 0) ? (uint32_t)raw : 0;
		} else {
			ice->mid_call_failover_enabled = 1;
			ice->mid_call_failover_ms = DEFAULT_ICE_MID_CALL_FAILOVER_MS;
		}
		ice->mid_call_failover_cached = 1;
	}

	return ice->mid_call_failover_enabled ? ice->mid_call_failover_ms : 0;
}

static void ice_controlling_failover_reset(switch_rtp_ice_t *ice, switch_bool_t clear_candidate)
{
	if (!ice) {
		return;
	}

	ice->controlling_failover_state = SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE;
	ice->controlling_failover_started_us = 0;
	ice->controlling_failover_sent_us = 0;
	ice->controlling_failover_attempts = 0;
	ice->controlling_failover_receive_socket = NULL;
	ice->controlling_failover_send_socket = NULL;
	ice->controlling_failover_local_port = 0;
	ice->controlling_failover_local_family = SWITCH_UNSPEC;
	memset(ice->controlling_failover_probe_id, 0, sizeof(ice->controlling_failover_probe_id));
	memset(ice->controlling_failover_nomination_id, 0, sizeof(ice->controlling_failover_nomination_id));

	if (clear_candidate) {
		ice->controlling_failover_idx = -1;
		ice->controlling_failover_candidate_us = 0;
	}
}

static void ice_selected_pair_check_reset(switch_rtp_ice_t *ice)
{
	if (!ice) {
		return;
	}

	memset(ice->selected_pair_check_ids, 0, sizeof(ice->selected_pair_check_ids));
	memset(ice->selected_pair_check_controlling, 0, sizeof(ice->selected_pair_check_controlling));
	memset(ice->selected_pair_check_remote_addr, 0, sizeof(ice->selected_pair_check_remote_addr));
	ice->selected_pair_check_pos = 0;
	ice->selected_pair_check_count = 0;
	ice->selected_pair_check_socket = NULL;
	ice->selected_pair_check_local_port = 0;
	ice->selected_pair_check_local_family = SWITCH_UNSPEC;
}

SWITCH_DECLARE(void) switch_rtp_pvt_ice_role_conflict_cancel(switch_rtp_ice_t *ice)
{
	if (!ice) {
		return;
	}

	ice_controlling_failover_reset(ice, SWITCH_TRUE);
	ice_selected_pair_check_reset(ice);
	memset(ice->last_sent_id, 0, sizeof(ice->last_sent_id));
}

SWITCH_DECLARE(void) switch_rtp_pvt_ice_role_conflict_apply(switch_rtp_ice_t *ice, switch_bool_t sent_controlling)
{
	if (!ice || !(ice->type & ICE_VANILLA)) {
		return;
	}

	if (sent_controlling) {
		ice->type |= ICE_CONTROLLED;
		if (ice->promoted_to_controlling) {
			ice->nomination_fallback_enabled = 0;
		}
	} else {
		ice->type &= ~ICE_CONTROLLED;
	}
	ice->promoted_to_controlling = 0;
}

SWITCH_DECLARE(void) switch_rtp_pvt_ice_role_conflict_rotate_tie_breaker(char tie_breaker[8])
{
	if (tie_breaker) {
		switch_stun_random_string(tie_breaker, 8, NULL);
	}
}

/* Caller owns ice_mutex. Failure is terminal, including across ICE reactivation. */
static switch_bool_t ice_controlling_lock_check(switch_rtp_t *rtp_session, switch_time_t now, int component)
{
	switch_channel_t *channel;
	int i;

	if (!rtp_session->controlling_lock.enabled) return SWITCH_TRUE;
	if (rtp_session->controlling_lock.failed) return SWITCH_FALSE;
	for (i = 0; i < 2; i++) {
		if (rtp_session->controlling_lock.component[i].deadline && now >= rtp_session->controlling_lock.component[i].deadline) break;
	}
	if (i == 2 && (component < 0 || rtp_session->controlling_lock.component[component].conflicts < ICE_CONTROLLING_LOCK_MAX_CONFLICTS)) {
		if (component >= 0) rtp_session->controlling_lock.component[component].conflicts++;
		return SWITCH_TRUE;
	}
	rtp_session->controlling_lock.failed = 1;
	switch_rtp_pvt_ice_role_conflict_cancel(&rtp_session->ice);
	switch_rtp_pvt_ice_role_conflict_cancel(&rtp_session->rtcp_ice);
	channel = switch_core_session_get_channel(rtp_session->session);
	switch_channel_set_variable(channel, "rtp_ice_controlling_policy_failure", "role_conflict_exhausted");
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
		"ICE controlling lock failed: unresolved role conflict (RTP repairs:%u RTCP repairs:%u)\n",
		rtp_session->controlling_lock.component[0].conflicts, rtp_session->controlling_lock.component[1].conflicts);
	switch_channel_hangup(channel, SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER);
	return SWITCH_FALSE;
}

static switch_bool_t ice_controlling_lock_conflict(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice, switch_time_t now)
{
	int component = ice == &rtp_session->rtcp_ice ? 1 : 0;

	if (!ice_controlling_lock_check(rtp_session, now, component)) return SWITCH_FALSE;
	if (!rtp_session->controlling_lock.component[component].deadline) {
		rtp_session->controlling_lock.component[component].deadline = now + ICE_CONTROLLING_LOCK_CONFLICT_US;
	}
	return SWITCH_TRUE;
}

/* Caller holds ice_mutex; only authenticated, admissible requests reach this helper.
 * RFC 8489 section 6.3.1: retain transactions seen in the last 40 seconds.
 * A live entry is never evicted. If storage fills, unmatched requests remain
 * uncounted until 40 seconds without another unmatched request. Otherwise an
 * unrecorded retransmission could become "new" as soon as a slot expires.
 * This conservatively delays new incoming-only episodes under saturation;
 * existing deadlines and received-487 accounting remain effective. */
static switch_bool_t ice_controlling_lock_request_is_new(switch_rtp_t *rtp_session,
	switch_rtp_ice_t *ice, const char *id, switch_time_t now)
{
	switch_ice_controlling_lock_component_t *component =
		&rtp_session->controlling_lock.component[ice == &rtp_session->rtcp_ice ? 1 : 0];
	int i, available = -1;

	for (i = 0; i < ICE_CONTROLLING_LOCK_REPLAY_SLOTS; i++) {
		if (component->request_expires[i] <= now) {
			if (available < 0) available = i;
			continue;
		}
		if (!memcmp(component->request_id[i], id, 12) &&
			!strcmp(component->request_user[i], ice->user_ice) &&
			!strcmp(component->request_pass[i], ice->pass) &&
			!strcmp(component->request_rpass[i], ice->rpass)) {
			component->request_expires[i] = now + ICE_CONTROLLING_LOCK_REPLAY_US;
			return SWITCH_FALSE;
		}
	}
	if (available < 0 || component->request_suppressed_until > now) {
		component->request_suppressed_until = now + ICE_CONTROLLING_LOCK_REPLAY_US;
		return SWITCH_FALSE;
	}
	component->request_expires[available] = now + ICE_CONTROLLING_LOCK_REPLAY_US;
	memcpy(component->request_id[available], id, 12);
	/* Activation credentials are immutable pool strings, including across restarts. */
	component->request_user[available] = ice->user_ice;
	component->request_pass[available] = ice->pass;
	component->request_rpass[available] = ice->rpass;
	return SWITCH_TRUE;
}

/* Retire an episode only at an authenticated controlling nomination's commit boundary. */
static void ice_controlling_lock_resolved(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice)
{
	if (rtp_session->controlling_lock.enabled && !(ice->type & ICE_CONTROLLED)) {
		switch_ice_controlling_lock_component_t *component = &rtp_session->controlling_lock.component[ice == &rtp_session->rtcp_ice ? 1 : 0];

		component->deadline = 0;
		component->conflicts = 0;
		/* Keep replay history: a delayed request is not a fresh conflict. */
	}
}

SWITCH_DECLARE(uint32_t) switch_rtp_pvt_ice_local_prflx_priority(switch_bool_t is_rtcp, switch_bool_t rtcp_mux)
{
	return is_rtcp && !rtcp_mux ? ICE_LOCAL_PRFLX_PRIORITY - 1 : ICE_LOCAL_PRFLX_PRIORITY;
}

static uint32_t ice_controlling_failover_ms(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice)
{
	if (!ice->controlling_failover_cached) {
		switch_channel_t *channel = rtp_session->session ? switch_core_session_get_channel(rtp_session->session) : NULL;

		if (channel) {
			const char *failover_var = switch_channel_get_variable(channel, "rtp_ice_controlling_mid_call_failover");
			int raw = switch_safe_atoi(
				switch_channel_get_variable(channel, "rtp_ice_controlling_mid_call_failover_ms"),
				DEFAULT_ICE_CONTROLLING_FAILOVER_MS);

			ice->controlling_failover_enabled = failover_var && switch_true(failover_var);
			ice->controlling_failover_ms = (raw > 0) ? (uint32_t)raw : 0;
		} else {
			ice->controlling_failover_enabled = 0;
			ice->controlling_failover_ms = 0;
		}

		ice->controlling_failover_cached = 1;
	}

	return ice->controlling_failover_enabled ? ice->controlling_failover_ms : 0;
}

static switch_bool_t ice_controlling_failover_ready(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice)
{
	switch_channel_t *channel;

	if (!rtp_session || !ice || ice != &rtp_session->ice || !ice->ice_params || !ice->addr ||
		!(ice->type & ICE_VANILLA) || (ice->type & (ICE_CONTROLLED | ICE_LITE | ICE_LITE_INBOUND)) ||
		ice->initializing || !ice->ready || !rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX] ||
		!rtp_session->dtls || rtp_session->dtls->state != DS_READY ||
		!ice_controlling_failover_ms(rtp_session, ice)) {
		return SWITCH_FALSE;
	}

	channel = rtp_session->session ? switch_core_session_get_channel(rtp_session->session) : NULL;
	if (channel && switch_channel_test_flag(channel, CF_RECOVERING)) {
		return SWITCH_FALSE;
	}

	return SWITCH_TRUE;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_controlling_failover_response_matches(switch_rtp_ice_t *ice,
	switch_rtp_ice_controlling_failover_state_t expected_state, int candidate_idx, const char *transaction_id,
	switch_bool_t authenticated, switch_socket_t *local_socket, switch_port_t local_port, int local_family)
{
	const char *expected_id;

	if (!ice || !transaction_id || !authenticated || candidate_idx < 0 ||
		ice->controlling_failover_state != expected_state || ice->controlling_failover_idx != candidate_idx ||
		!local_socket || ice->controlling_failover_receive_socket != local_socket ||
		!ice->controlling_failover_local_port || ice->controlling_failover_local_port != local_port ||
		ice->controlling_failover_local_family == SWITCH_UNSPEC ||
		ice->controlling_failover_local_family != local_family) {
		return SWITCH_FALSE;
	}

	if (expected_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_PROBING) {
		expected_id = ice->controlling_failover_probe_id;
	} else if (expected_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_NOMINATING ||
		expected_state == SWITCH_RTP_ICE_CONTROLLING_STARTUP_NOMINATING ||
		expected_state == SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING) {
		expected_id = ice->controlling_failover_nomination_id;
	} else {
		return SWITCH_FALSE;
	}

	return memcmp(transaction_id, expected_id, 12) ? SWITCH_FALSE : SWITCH_TRUE;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_controlling_failover_transport_matches(switch_rtp_ice_t *ice,
	switch_socket_t *send_socket, switch_port_t local_port, int local_family)
{
	if (!ice || !send_socket || ice->controlling_failover_send_socket != send_socket ||
		!ice->controlling_failover_local_port || ice->controlling_failover_local_port != local_port ||
		ice->controlling_failover_local_family == SWITCH_UNSPEC ||
		ice->controlling_failover_local_family != local_family) {
		return SWITCH_FALSE;
	}

	return SWITCH_TRUE;
}

SWITCH_DECLARE(switch_rtp_ice_controlling_timer_action_t) switch_rtp_pvt_controlling_failover_timer_action(
	switch_rtp_ice_controlling_failover_state_t state, switch_time_t started_us, switch_time_t sent_us,
	uint8_t attempts, switch_time_t now)
{
	uint64_t elapsed_ms;
	uint64_t sent_elapsed_ms;

	if ((state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_PROBING &&
		 state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_NOMINATING &&
		 state != SWITCH_RTP_ICE_CONTROLLING_STARTUP_NOMINATING &&
		 state != SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING) ||
		!started_us || !sent_us || now < started_us || now < sent_us) {
		return state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE ?
			SWITCH_RTP_ICE_CONTROLLING_TIMER_NONE : SWITCH_RTP_ICE_CONTROLLING_TIMER_EXPIRE;
	}

	elapsed_ms = (uint64_t)(now - started_us) / 1000;
	sent_elapsed_ms = (uint64_t)(now - sent_us) / 1000;
	if (elapsed_ms >= ICE_CONTROLLING_FAILOVER_TRANSACTION_MS ||
		(attempts >= ICE_CONTROLLING_FAILOVER_MAX_ATTEMPTS && sent_elapsed_ms >= ICE_CONTROLLING_FAILOVER_RTO_MS)) {
		return SWITCH_RTP_ICE_CONTROLLING_TIMER_EXPIRE;
	}

	if (attempts < ICE_CONTROLLING_FAILOVER_MAX_ATTEMPTS && sent_elapsed_ms >= ICE_CONTROLLING_FAILOVER_RTO_MS) {
		return SWITCH_RTP_ICE_CONTROLLING_TIMER_RETRANSMIT;
	}

	return SWITCH_RTP_ICE_CONTROLLING_TIMER_NONE;
}

static void ice_selected_pair_check_record(switch_rtp_ice_t *ice, const char *transaction_id,
	switch_bool_t sent_controlling, switch_socket_t *local_socket, switch_sockaddr_t *local_addr,
	switch_sockaddr_t *remote_addr)
{
	uint8_t pos;

	if (!ice || !transaction_id || !local_socket || !local_addr || !remote_addr) {
		return;
	}

	if (ice->selected_pair_check_socket != local_socket ||
		ice->selected_pair_check_local_port != switch_sockaddr_get_port(local_addr) ||
		ice->selected_pair_check_local_family != switch_sockaddr_get_family(local_addr)) {
		ice_selected_pair_check_reset(ice);
	}
	ice->selected_pair_check_socket = local_socket;
	ice->selected_pair_check_local_port = switch_sockaddr_get_port(local_addr);
	ice->selected_pair_check_local_family = switch_sockaddr_get_family(local_addr);

	pos = ice->selected_pair_check_pos % SWITCH_RTP_ICE_SELECTED_PAIR_CHECK_HISTORY;
	memcpy(ice->selected_pair_check_ids[pos], transaction_id, 12);
	ice->selected_pair_check_ids[pos][12] = '\0';
	ice->selected_pair_check_controlling[pos] = sent_controlling ? 1 : 0;
	ice->selected_pair_check_remote_addr[pos] = remote_addr;
	ice->selected_pair_check_pos = (uint8_t)((pos + 1) % SWITCH_RTP_ICE_SELECTED_PAIR_CHECK_HISTORY);
	if (ice->selected_pair_check_count < SWITCH_RTP_ICE_SELECTED_PAIR_CHECK_HISTORY) {
		ice->selected_pair_check_count++;
	}
}

static switch_bool_t ice_selected_pair_response_matches(switch_rtp_ice_t *ice, const char *transaction_id,
	switch_sockaddr_t *from_addr, switch_socket_t *local_socket, switch_port_t local_port, int local_family,
	switch_bool_t consume, switch_bool_t *sent_controlling)
{
	int i;

	if (!ice || !transaction_id || !from_addr || !local_socket || ice->selected_pair_check_socket != local_socket ||
		ice->selected_pair_check_local_port != local_port ||
		ice->selected_pair_check_local_family != local_family) {
		return SWITCH_FALSE;
	}

	for (i = 0; i < ice->selected_pair_check_count; ++i) {
		if (!memcmp(transaction_id, ice->selected_pair_check_ids[i], 12) &&
			ice->selected_pair_check_remote_addr[i] &&
			switch_cmp_addr(from_addr, ice->selected_pair_check_remote_addr[i], SWITCH_FALSE)) {
			if (sent_controlling) {
				*sent_controlling = ice->selected_pair_check_controlling[i] ? SWITCH_TRUE : SWITCH_FALSE;
			}
			if (consume) {
				memset(ice->selected_pair_check_ids[i], 0, sizeof(ice->selected_pair_check_ids[i]));
				ice->selected_pair_check_controlling[i] = 0;
				ice->selected_pair_check_remote_addr[i] = NULL;
			}
			return SWITCH_TRUE;
		}
	}

	return SWITCH_FALSE;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_ice_role_conflict_response_matches(switch_rtp_ice_t *ice,
	switch_sockaddr_t *from_addr,
	int candidate_idx, const char *transaction_id, switch_bool_t authenticated,
	switch_socket_t *local_socket, switch_port_t local_port, int local_family, switch_bool_t *sent_controlling)
{
	char *matched_id;

	if (!ice || !from_addr || !transaction_id || !authenticated || !sent_controlling) {
		return SWITCH_FALSE;
	}

	if (ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_PROBING ||
		ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_NOMINATING ||
		ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_STARTUP_NOMINATING ||
		ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING) {
		if (!switch_rtp_pvt_controlling_failover_response_matches(ice,
			ice->controlling_failover_state, candidate_idx, transaction_id, authenticated,
			local_socket, local_port, local_family)) {
			return SWITCH_FALSE;
		}

		*sent_controlling = SWITCH_TRUE;
		matched_id = ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_PROBING ?
			ice->controlling_failover_probe_id : ice->controlling_failover_nomination_id;
		memset(matched_id, 0, 13);
		return SWITCH_TRUE;
	}

	return ice_selected_pair_response_matches(ice, transaction_id, from_addr,
		local_socket, local_port, local_family,
			SWITCH_TRUE, sent_controlling) ?
		SWITCH_TRUE : SWITCH_FALSE;
}

static switch_status_t ice_send_controlling_check(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice,
	int candidate_idx, switch_bool_t use_candidate, char *transaction_id, switch_bool_t new_transaction)
{
	uint8_t buf[RTP_STUN_PACKET_SIZE] = { 0 };
	char sw[128] = "";
	switch_stun_packet_t *packet;
	switch_sockaddr_t *candidate_addr = NULL;
	switch_sockaddr_t *local_addr;
	switch_socket_t *sock_output;
	switch_size_t bytes;
	switch_status_t status;
	icand_t *candidate;
	const char *context;

	if (!rtp_session || !ice || !ice->ice_params || candidate_idx < 0 ||
		candidate_idx >= ice->ice_params->cand_idx[ice->proto] || !transaction_id) {
		return SWITCH_STATUS_FALSE;
	}

	candidate = &ice->ice_params->cands[candidate_idx][ice->proto];
	context = ice->restart_started_us && ice->initializing ? "restart" :
		(!ice->addr && ice->initializing ? "startup" : "failover");
	if (zstr(candidate->con_addr) || !candidate->con_port ||
		switch_sockaddr_info_get(&candidate_addr, candidate->con_addr, SWITCH_UNSPEC, candidate->con_port, 0,
			rtp_session->pool) != SWITCH_STATUS_SUCCESS || !candidate_addr) {
		return SWITCH_STATUS_FALSE;
	}

	sock_output = ice == &rtp_session->rtcp_ice && rtp_session->rtcp_sock_output ?
		rtp_session->rtcp_sock_output : rtp_session->sock_output;
	local_addr = ice == &rtp_session->rtcp_ice && rtp_session->rtcp_local_addr ?
		rtp_session->rtcp_local_addr : rtp_session->local_addr;
	if (!sock_output || !local_addr) {
		return SWITCH_STATUS_FALSE;
	}

	switch_snprintf(sw, sizeof(sw), "FreeSWITCH (%s)", switch_version_revision_human());
	packet = switch_stun_packet_build_ice_request(buf, sizeof(buf), new_transaction ? NULL : transaction_id,
		ice->ice_user, sw, switch_rtp_pvt_ice_local_prflx_priority(ice == &rtp_session->rtcp_ice,
			rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX] ? SWITCH_TRUE : SWITCH_FALSE),
		ice->rpass, rtp_session->ice_tie_breaker, SWITCH_TRUE, use_candidate);
	if (!packet) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Cannot build ICE controlling request\n");
		return SWITCH_STATUS_FALSE;
	}
	bytes = switch_stun_packet_length(packet);
	if (new_transaction) {
		memcpy(transaction_id, packet->header.id, 12);
		transaction_id[12] = '\0';
		ice->controlling_failover_local_port = switch_sockaddr_get_port(local_addr);
		ice->controlling_failover_local_family = switch_sockaddr_get_family(local_addr);
		ice->controlling_failover_send_socket = sock_output;
		ice->controlling_failover_receive_socket = ice == &rtp_session->rtcp_ice && rtp_session->rtcp_sock_input ?
			rtp_session->rtcp_sock_input : rtp_session->sock_input;
		if (!ice->controlling_failover_receive_socket) {
			ice->controlling_failover_receive_socket = sock_output;
		}
	}

	switch_mutex_lock(rtp_session->ice_mutex);
	status = ice_controlling_lock_check(rtp_session, switch_micro_time_now(), -1) ?
		switch_socket_sendto(sock_output, candidate_addr, 0, (void *)packet, &bytes) : SWITCH_STATUS_FALSE;
	switch_mutex_unlock(rtp_session->ice_mutex);

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session),
		status == SWITCH_STATUS_SUCCESS ? SWITCH_LOG_DEBUG : SWITCH_LOG_WARNING,
		"ICE controlling %s: sent %s%s check to %s:%u idx:%d\n", context,
		new_transaction ? "" : "retransmitted ", use_candidate ? "nomination" : "probe",
		candidate->con_addr, candidate->con_port, candidate_idx);

	return status;
}

/* Retain the explicit generation marker after expiry so late packets cannot bypass nomination. */
static switch_bool_t ice_restart_pending(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice)
{
	return ice == &rtp_session->ice && ice->restart_started_us && ice->initializing &&
		(ice->type & ICE_VANILLA) && !(ice->type & (ICE_LITE | ICE_LITE_INBOUND)) &&
		rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX] && rtp_session->dtls &&
		rtp_session->dtls->state == DS_READY ? SWITCH_TRUE : SWITCH_FALSE;
}

/* Includes expired restarts: trickle must not bypass the nomination guard. */
SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_ice_restart_pending(switch_rtp_t *rtp_session)
{
	switch_bool_t pending;

	if (!rtp_session) return SWITCH_FALSE;
	switch_mutex_lock(rtp_session->ice_mutex);
	pending = ice_restart_pending(rtp_session, &rtp_session->ice);
	switch_mutex_unlock(rtp_session->ice_mutex);
	return pending;
}

SWITCH_DECLARE(void) switch_rtp_pvt_set_dtls_destination_hook(switch_rtp_t *rtp_session,
	switch_rtp_pvt_dtls_destination_hook_t hook, void *data)
{
	switch_mutex_lock(rtp_session->write_mutex);
	rtp_session->dtls_destination_hook = hook;
	rtp_session->dtls_destination_hook_data = data;
	switch_mutex_unlock(rtp_session->write_mutex);
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_sync_ice_dtls_destination(switch_rtp_t *rtp_session, const char **err)
{
	switch_rtp_pvt_dtls_destination_hook_t hook;
	void *hook_data;
	switch_rtp_ice_t *ice;
	icand_t *candidate;
	int chosen;
	switch_status_t status = SWITCH_STATUS_SUCCESS;

	*err = "Success";
	if (!rtp_session) return SWITCH_STATUS_FALSE;
	/* Separate RTCP receives with ICE held before requesting write. It is
	 * ineligible for this mux-only fix and must not enter write -> ICE. */
	if (!rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) return SWITCH_STATUS_SUCCESS;
	switch_mutex_lock(rtp_session->write_mutex);
	hook = rtp_session->dtls_destination_hook;
	hook_data = rtp_session->dtls_destination_hook_data;
	if (hook) {
		rtp_session->dtls_destination_hook = NULL;
		rtp_session->dtls_destination_hook_data = NULL;
		switch_mutex_unlock(rtp_session->write_mutex);
		hook(rtp_session, hook_data);
		switch_mutex_lock(rtp_session->write_mutex);
	}
	switch_mutex_lock(rtp_session->ice_mutex);
	ice = &rtp_session->ice;
	/* Nomination may have completed before these locks. Never replay a cached tuple. */
	if (ice_restart_pending(rtp_session, ice) && ice->ice_params) {
		chosen = ice->ice_params->chosen[0];
		if (chosen >= 0 && chosen < ice->ice_params->cand_idx[0] && chosen < MAX_CAND) {
			candidate = &ice->ice_params->cands[chosen][0];
			if (candidate->ready) {
				/* Both mutexes are recursive; retain write -> ICE order through the setter. */
				status = switch_rtp_set_remote_address(rtp_session, candidate->con_addr,
					candidate->con_port, 0, SWITCH_TRUE, err);
			}
		}
	}
	switch_mutex_unlock(rtp_session->ice_mutex);
	switch_mutex_unlock(rtp_session->write_mutex);
	return status;
}

static switch_bool_t ice_restart_ready(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice,
	switch_time_t now)
{
	uint32_t window_ms;

	if (!ice_restart_pending(rtp_session, ice) || !ice->ice_params ||
		now < ice->restart_started_us) {
		return SWITCH_FALSE;
	}
	window_ms = ice_prflx_bootstrap_ms(rtp_session, ice);
	return window_ms && (uint64_t)(now - ice->restart_started_us) / 1000 < window_ms ? SWITCH_TRUE : SWITCH_FALSE;
}

/* Advertised candidates remain usable after the peer-reflexive learning window. */
static switch_bool_t ice_restart_check_ready(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice,
	int candidate_idx, switch_time_t now)
{
	icand_t *candidate;

	if (ice_restart_ready(rtp_session, ice, now)) return SWITCH_TRUE;
	if (!ice_restart_pending(rtp_session, ice) || !ice->ice_params || candidate_idx < 0 ||
		candidate_idx >= ice->ice_params->cand_idx[ice->proto]) return SWITCH_FALSE;
	candidate = &ice->ice_params->cands[candidate_idx][ice->proto];
	return !zstr(candidate->cand_type) && strcmp(candidate->cand_type, "prflx") ?
		SWITCH_TRUE : SWITCH_FALSE;
}

static switch_bool_t ice_controlling_startup_ready(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice)
{
	if (!rtp_session || !ice || (rtp_session->dtls && rtp_session->dtls->state == DS_READY) ||
		ice->proto != IPR_RTP || !ice->ice_params || ice->addr ||
		!(ice->type & ICE_VANILLA) || (ice->type & (ICE_CONTROLLED | ICE_LITE | ICE_LITE_INBOUND)) ||
		!ice->initializing || ice->ready || ice->cand_responsive ||
		!rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX] || !ice_prflx_bootstrap_ms(rtp_session, ice)) {
		return SWITCH_FALSE;
	}

	return SWITCH_TRUE;
}

static void ice_controlling_failover_tick(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice, switch_time_t now)
{
	switch_dtls_t *dtls;
	uint32_t failover_ms;
	uint64_t selected_age_ms;
	uint64_t candidate_age_ms;
	switch_rtp_ice_controlling_timer_action_t timer_action;
	switch_sockaddr_t *local_addr;
	switch_socket_t *send_socket;
	char *transaction_id;
	switch_bool_t use_candidate;

	if (ice && (ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_STARTUP_NOMINATING ||
		ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING)) {
		if (!(ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING ?
			ice_restart_check_ready(rtp_session, ice, ice->controlling_failover_idx, now) : ice_controlling_startup_ready(rtp_session, ice))) {
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
			return;
		}

		local_addr = rtp_session->local_addr;
		send_socket = rtp_session->sock_output;
		if (!local_addr || !switch_rtp_pvt_controlling_failover_transport_matches(ice,
			send_socket, switch_sockaddr_get_port(local_addr), switch_sockaddr_get_family(local_addr))) {
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
			return;
		}

		timer_action = switch_rtp_pvt_controlling_failover_timer_action(ice->controlling_failover_state,
			ice->controlling_failover_started_us, ice->controlling_failover_sent_us,
			ice->controlling_failover_attempts, now);
		if (timer_action == SWITCH_RTP_ICE_CONTROLLING_TIMER_EXPIRE) {
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
			return;
		}
		if (timer_action == SWITCH_RTP_ICE_CONTROLLING_TIMER_RETRANSMIT &&
			ice_send_controlling_check(rtp_session, ice, ice->controlling_failover_idx, SWITCH_TRUE,
				ice->controlling_failover_nomination_id, SWITCH_FALSE) == SWITCH_STATUS_SUCCESS) {
			ice->controlling_failover_sent_us = now;
			ice->controlling_failover_attempts++;
		}
		return;
	}

	dtls = rtp_session ? rtp_session->dtls : NULL;
	if (ice && dtls && dtls->preserve_restart_pending &&
		(!dtls->restart_deadline_us || now >= dtls->restart_deadline_us)) {
		dtls_preserved_restart_fail(rtp_session, dtls);
		if (ice->controlling_failover_state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) {
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
		}
		return;
	}
	if (ice && dtls && dtls->preserve_restart_pending &&
		ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_NOMINATING) {
		local_addr = rtp_session->local_addr;
		send_socket = rtp_session->sock_output;
		if (!dtls->restart_deadline_us || now >= dtls->restart_deadline_us ||
			!local_addr || !switch_rtp_pvt_controlling_failover_transport_matches(ice,
				send_socket, switch_sockaddr_get_port(local_addr), switch_sockaddr_get_family(local_addr))) {
			dtls_preserved_restart_fail(rtp_session, dtls);
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
			return;
		}

		timer_action = switch_rtp_pvt_controlling_failover_timer_action(ice->controlling_failover_state,
			ice->controlling_failover_started_us, ice->controlling_failover_sent_us,
			ice->controlling_failover_attempts, now);
		if (timer_action == SWITCH_RTP_ICE_CONTROLLING_TIMER_EXPIRE) {
			dtls_preserved_restart_fail(rtp_session, dtls);
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
			return;
		}
		if (timer_action == SWITCH_RTP_ICE_CONTROLLING_TIMER_RETRANSMIT &&
			ice_send_controlling_check(rtp_session, ice, ice->controlling_failover_idx, SWITCH_TRUE,
				ice->controlling_failover_nomination_id, SWITCH_FALSE) == SWITCH_STATUS_SUCCESS) {
			ice->controlling_failover_sent_us = now;
			ice->controlling_failover_attempts++;
		}
		return;
	}

	if (!ice_controlling_failover_ready(rtp_session, ice)) {
		if (ice && ice->controlling_failover_state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) {
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
		}
		return;
	}

	failover_ms = ice_controlling_failover_ms(rtp_session, ice);
	if (!ice->selected_pair_last_response_us) {
		ice->selected_pair_last_response_us = now;
		return;
	}

	if (ice->controlling_failover_state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) {
		local_addr = ice == &rtp_session->rtcp_ice && rtp_session->rtcp_local_addr ?
			rtp_session->rtcp_local_addr : rtp_session->local_addr;
		send_socket = ice == &rtp_session->rtcp_ice && rtp_session->rtcp_sock_output ?
			rtp_session->rtcp_sock_output : rtp_session->sock_output;
		if (!local_addr || !switch_rtp_pvt_controlling_failover_transport_matches(ice,
			send_socket, switch_sockaddr_get_port(local_addr), switch_sockaddr_get_family(local_addr))) {
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
			return;
		}

		timer_action = switch_rtp_pvt_controlling_failover_timer_action(ice->controlling_failover_state,
			ice->controlling_failover_started_us, ice->controlling_failover_sent_us,
			ice->controlling_failover_attempts, now);
		if (timer_action == SWITCH_RTP_ICE_CONTROLLING_TIMER_EXPIRE) {
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
			return;
		}
		if (timer_action == SWITCH_RTP_ICE_CONTROLLING_TIMER_RETRANSMIT) {
			use_candidate = ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_NOMINATING ?
				SWITCH_TRUE : SWITCH_FALSE;
			transaction_id = use_candidate ? ice->controlling_failover_nomination_id :
				ice->controlling_failover_probe_id;
			if (ice_send_controlling_check(rtp_session, ice, ice->controlling_failover_idx,
				use_candidate, transaction_id, SWITCH_FALSE) == SWITCH_STATUS_SUCCESS) {
				ice->controlling_failover_sent_us = now;
				ice->controlling_failover_attempts++;
			}
		}
		return;
	}

	if (ice->controlling_failover_idx < 0 || !ice->controlling_failover_candidate_us ||
		now < ice->controlling_failover_candidate_us) {
		return;
	}

	selected_age_ms = (uint64_t)(now - ice->selected_pair_last_response_us) / 1000;
	candidate_age_ms = (uint64_t)(now - ice->controlling_failover_candidate_us) / 1000;
	if (selected_age_ms < failover_ms || candidate_age_ms > ((uint64_t)failover_ms * 2)) {
		return;
	}

	if (ice_send_controlling_check(rtp_session, ice, ice->controlling_failover_idx, SWITCH_FALSE,
		ice->controlling_failover_probe_id, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS) {
		ice->controlling_failover_state = SWITCH_RTP_ICE_CONTROLLING_FAILOVER_PROBING;
		ice->controlling_failover_started_us = now;
		ice->controlling_failover_sent_us = now;
		ice->controlling_failover_attempts = 1;
	}
}

static switch_status_t ice_out(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice, switch_bool_t force)
{
	uint8_t buf[RTP_STUN_PACKET_SIZE];
	switch_stun_packet_t *packet;
	unsigned int elapsed;
	switch_size_t bytes;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	//switch_sockaddr_t *remote_addr = rtp_session->remote_addr;
	switch_socket_t *sock_output = rtp_session->sock_output;
	switch_socket_t *response_socket = rtp_session->sock_input;
	switch_sockaddr_t *local_addr = rtp_session->local_addr;
	switch_time_t now = switch_micro_time_now();
	switch_bool_t sent_controlling = SWITCH_FALSE;
	char tie_breaker[8] = { 0 };

	if (ice->type & ICE_LITE) {
		// no connectivity checks for ICE-Lite
		return SWITCH_STATUS_BREAK;
	}

	if (!force && ice->next_run && ice->next_run >= now) {
		return SWITCH_STATUS_BREAK;
	}

	ice->next_run = now + RTP_STUN_FREQ;
	if (!force) {
		/* RTP read, write, and ping paths can all drive the periodic ICE timer.
		 * Serialize the controlling-side failover state machine independently of
		 * the pre-existing next_run best-effort gate.  The mutex is nested because
		 * the tick may send a probe through ice_send_controlling_check(). */
		switch_mutex_lock(rtp_session->ice_mutex);
		if (!ice_controlling_lock_check(rtp_session, now, -1)) {
			switch_mutex_unlock(rtp_session->ice_mutex);
			return SWITCH_STATUS_FALSE;
		}
		ice_controlling_failover_tick(rtp_session, ice, now);
		switch_mutex_unlock(rtp_session->ice_mutex);
	}

	/* Non-DTLS ICE-CONTROLLED peers that never send USE-CANDIDATE hang media
	 * forever. After the fallback window since first responsive STUN,
	 * self-promote to controlling and nominate. */
	switch_mutex_lock(rtp_session->ice_mutex);
	if (!ice->generation_invalidated && (ice->type & ICE_VANILLA) && (ice->type & ICE_CONTROLLED)
		&& !(ice->type & (ICE_LITE | ICE_LITE_INBOUND))
		&& !rtp_session->dtls
		&& !ice->promoted_to_controlling && ice->cand_responsive && ice->first_responsive_us) {
		if (!ice->nomination_fallback_cached) {
			/* rtp_ice_nomination_fallback_ms=0 (or negative) disables the fallback for this leg. */
			switch_channel_t *channel = rtp_session->session ? switch_core_session_get_channel(rtp_session->session) : NULL;
			if (channel) {
				const char *fb_var = switch_channel_get_variable(channel, "rtp_ice_nomination_fallback");
				int raw = switch_safe_atoi(
					switch_channel_get_variable(channel, "rtp_ice_nomination_fallback_ms"),
					DEFAULT_ICE_NOMINATION_FALLBACK_MS);
				ice->nomination_fallback_enabled = zstr(fb_var) || switch_true(fb_var);
				ice->nomination_fallback_ms = (raw > 0) ? (uint32_t)raw : 0;
			} else {
				ice->nomination_fallback_enabled = 1;
				ice->nomination_fallback_ms = DEFAULT_ICE_NOMINATION_FALLBACK_MS;
			}
			ice->nomination_fallback_cached = 1;
		}
		if (ice->nomination_fallback_enabled && ice->nomination_fallback_ms > 0
			&& (now - ice->first_responsive_us) >= ((switch_time_t)ice->nomination_fallback_ms * 1000)) {
			uint32_t i;
			int peer_use_candidate = 0;
			if (ice->ice_params && ice->ice_params->cand_idx[ice->proto] > 0) {
				for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; i++) {
					if (ice->ice_params->cands[i][ice->proto].use_candidate) {
						peer_use_candidate = 1;
						break;
					}
				}
			}
			if (!peer_use_candidate) {
				ice->type &= ~ICE_CONTROLLED;
				ice->promoted_to_controlling = 1;
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
					"%s ICE peer never nominated in %u ms; promoting to CONTROLLING\n",
					rtp_type(rtp_session), ice->nomination_fallback_ms);
			}
		}
	}

	switch_mutex_unlock(rtp_session->ice_mutex);

	if (ice == &rtp_session->rtcp_ice && rtp_session->rtcp_sock_output) {
		sock_output = rtp_session->rtcp_sock_output;
		response_socket = rtp_session->rtcp_sock_input;
		local_addr = rtp_session->rtcp_local_addr;
	}
	if (!response_socket) {
		response_socket = sock_output;
	}

	if (!sock_output || !response_socket || !local_addr) {
		return SWITCH_STATUS_FALSE;
	}

	switch_assert(rtp_session != NULL);
	switch_assert(ice->ice_user != NULL);

	READ_INC(rtp_session);

	if (rtp_session->last_stun) {
		elapsed = (unsigned int) ((switch_micro_time_now() - rtp_session->last_stun) / 1000);

		if (elapsed > 30000) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "No %s stun for a long time!\n", rtp_type(rtp_session));
			rtp_session->last_stun = switch_micro_time_now();
			//status = SWITCH_STATUS_GENERR;
			//goto end;
		}
	}

	switch_mutex_lock(rtp_session->ice_mutex);
	if (!ice_controlling_lock_check(rtp_session, now, -1)) {
		switch_mutex_unlock(rtp_session->ice_mutex);
		READ_DEC(rtp_session);
		return SWITCH_STATUS_FALSE;
	}
	sent_controlling = ice->type & ICE_CONTROLLED ? SWITCH_FALSE : SWITCH_TRUE;
	memcpy(tie_breaker, rtp_session->ice_tie_breaker, sizeof(tie_breaker));

	{
		char sw[128] = "";

		switch_snprintf(sw, sizeof(sw), "FreeSWITCH (%s)", switch_version_revision_human());
		packet = switch_stun_packet_build_ice_request(buf, sizeof(buf), NULL, ice->ice_user,
			(ice->type & ICE_VANILLA) ? sw : NULL,
			switch_rtp_pvt_ice_local_prflx_priority(ice == &rtp_session->rtcp_ice,
				rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX] ? SWITCH_TRUE : SWITCH_FALSE),
			ice->rpass, tie_breaker, sent_controlling, sent_controlling);
	}
	if (!packet) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Cannot build ICE request\n");
		switch_mutex_unlock(rtp_session->ice_mutex);
		READ_DEC(rtp_session);
		return SWITCH_STATUS_FALSE;
	}

	bytes = switch_stun_packet_length(packet);

	if (ice->addr) {
		char buf_host[16];
		const char *tx_host = switch_get_addr(buf_host, sizeof(buf_host), ice->addr);
		memcpy(ice->last_sent_id, packet->header.id, 12);
		ice_selected_pair_check_record(ice, packet->header.id, sent_controlling,
			response_socket, local_addr, ice->addr);
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "%s send %s STUN to %s:%d\n", rtp_session_name(rtp_session), rtp_type(rtp_session), tx_host, switch_sockaddr_get_port(ice->addr));             
		switch_socket_sendto(sock_output, ice->addr, 0, (void *) packet, &bytes);
	}
	switch_mutex_unlock(rtp_session->ice_mutex);

	ice->sending = 3;

	// end:
	READ_DEC(rtp_session);

	return status;
}

SWITCH_DECLARE(void) switch_rtp_prepare_ice_restart(switch_rtp_t *rtp_session, ice_proto_t proto, switch_bool_t explicit_restart)
{
	switch_rtp_ice_t *ice;

	if (!rtp_session || (proto != IPR_RTP && proto != IPR_RTCP)) {
		return;
	}

	switch_mutex_lock(rtp_session->ice_mutex);
	ice = proto == IPR_RTP ? &rtp_session->ice : &rtp_session->rtcp_ice;
	/* Successful activation, not preparation, replaces the active generation. */
	ice->restart_pending = explicit_restart ? 1 : 0;
	if (!explicit_restart && !ice_restart_pending(rtp_session, ice)) {
		ice->restart_provisional = 0;
		ice->restart_provisional_us = 0;
	}
	switch_mutex_unlock(rtp_session->ice_mutex);
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_get_ice_state(switch_rtp_t *rtp_session, ice_proto_t proto,
	char *ice_user, switch_size_t ice_user_len, char *local_pwd, switch_size_t local_pwd_len,
	char *remote_pwd, switch_size_t remote_pwd_len, switch_bool_t *has_addr)
{
	switch_rtp_ice_t *ice;

	if (!rtp_session || (proto != IPR_RTP && proto != IPR_RTCP) ||
		!ice_user || !ice_user_len || !local_pwd || !local_pwd_len ||
		!remote_pwd || !remote_pwd_len || !has_addr) {
		return SWITCH_STATUS_FALSE;
	}

	switch_mutex_lock(rtp_session->ice_mutex);
	ice = proto == IPR_RTP ? &rtp_session->ice : &rtp_session->rtcp_ice;
	switch_snprintf(ice_user, ice_user_len, "%s", ice->ice_user ? ice->ice_user : "");
	switch_snprintf(local_pwd, local_pwd_len, "%s", ice->pass ? ice->pass : "");
	switch_snprintf(remote_pwd, remote_pwd_len, "%s", ice->rpass ? ice->rpass : "");
	*has_addr = ice->addr ? SWITCH_TRUE : SWITCH_FALSE;
	switch_mutex_unlock(rtp_session->ice_mutex);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_get_controlling_nomination_id(switch_rtp_t *rtp_session,
	ice_proto_t proto, char *transaction_id, switch_size_t transaction_id_len)
{
	switch_rtp_ice_t *ice;

	if (!rtp_session || (proto != IPR_RTP && proto != IPR_RTCP) ||
		!transaction_id || transaction_id_len < 13) {
		return SWITCH_STATUS_FALSE;
	}

	switch_mutex_lock(rtp_session->ice_mutex);
	ice = proto == IPR_RTP ? &rtp_session->ice : &rtp_session->rtcp_ice;
	if ((ice->controlling_failover_state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_NOMINATING &&
		 ice->controlling_failover_state != SWITCH_RTP_ICE_CONTROLLING_STARTUP_NOMINATING &&
		 ice->controlling_failover_state != SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING) ||
		!ice->controlling_failover_nomination_id[0]) {
		switch_mutex_unlock(rtp_session->ice_mutex);
		return SWITCH_STATUS_FALSE;
	}
	memcpy(transaction_id, ice->controlling_failover_nomination_id, 12);
	transaction_id[12] = '\0';
	switch_mutex_unlock(rtp_session->ice_mutex);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_ice_timer_tick(switch_rtp_t *rtp_session,
	ice_proto_t proto, switch_time_t now)
{
	switch_rtp_ice_t *ice;

	if (!rtp_session || (proto != IPR_RTP && proto != IPR_RTCP) || !now) {
		return SWITCH_STATUS_FALSE;
	}

	switch_mutex_lock(rtp_session->ice_mutex);
	ice = proto == IPR_RTP ? &rtp_session->ice : &rtp_session->rtcp_ice;
	if (ice_controlling_lock_check(rtp_session, now, -1)) {
		ice_controlling_failover_tick(rtp_session, ice, now);
	}
	switch_mutex_unlock(rtp_session->ice_mutex);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_send_ice_check(switch_rtp_t *rtp_session,
	ice_proto_t proto, char *transaction_id, switch_size_t transaction_id_len)
{
	switch_rtp_ice_t *ice;
	switch_status_t status;

	if (!rtp_session || (proto != IPR_RTP && proto != IPR_RTCP) ||
		!transaction_id || transaction_id_len < 13) {
		return SWITCH_STATUS_FALSE;
	}

	switch_mutex_lock(rtp_session->ice_mutex);
	ice = proto == IPR_RTP ? &rtp_session->ice : &rtp_session->rtcp_ice;
	status = ice_out(rtp_session, ice, SWITCH_TRUE);
	if (status == SWITCH_STATUS_SUCCESS && ice->last_sent_id[0]) {
		memcpy(transaction_id, ice->last_sent_id, 12);
		transaction_id[12] = '\0';
	} else {
		status = SWITCH_STATUS_FALSE;
	}
	switch_mutex_unlock(rtp_session->ice_mutex);

	return status;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_get_transport_snapshot(switch_rtp_t *rtp_session,
	ice_proto_t proto, switch_rtp_pvt_transport_snapshot_t *snapshot)
{
	switch_rtp_ice_t *ice;
	switch_dtls_t *dtls;

	if (!rtp_session || (proto != IPR_RTP && proto != IPR_RTCP) || !snapshot) {
		return SWITCH_STATUS_FALSE;
	}

	memset(snapshot, 0, sizeof(*snapshot));
	switch_mutex_lock(rtp_session->ice_mutex);
	ice = proto == IPR_RTP ? &rtp_session->ice : &rtp_session->rtcp_ice;
	snapshot->ice_type = ice->type;
	snapshot->ice_ready = ice->ready ? SWITCH_TRUE : SWITCH_FALSE;
	snapshot->ice_rready = ice->rready ? SWITCH_TRUE : SWITCH_FALSE;
	snapshot->ice_selected_pair_last_response_us = ice->selected_pair_last_response_us;
	snapshot->ice_remote_port = ice->addr ? switch_sockaddr_get_port(ice->addr) : 0;
	snapshot->nomination_state = ice->controlling_failover_state;
	snapshot->rtp_remote_port = rtp_session->remote_addr ? switch_sockaddr_get_port(rtp_session->remote_addr) : 0;
	snapshot->rtcp_remote_port = rtp_session->rtcp_remote_addr ?
		switch_sockaddr_get_port(rtp_session->rtcp_remote_addr) : 0;
	snapshot->rtp_remote_addr = rtp_session->remote_addr;
	if (ice->ice_params) {
		snapshot->rtp_chosen = ice->ice_params->is_chosen[IPR_RTP] ? SWITCH_TRUE : SWITCH_FALSE;
		snapshot->rtcp_chosen = ice->ice_params->is_chosen[IPR_RTCP] ? SWITCH_TRUE : SWITCH_FALSE;
	}

	dtls = proto == IPR_RTP ? rtp_session->dtls : rtp_session->rtcp_dtls;
	if (dtls) {
		snapshot->dtls_state = dtls->state;
		snapshot->dtls_context = dtls;
		snapshot->dtls_ssl = dtls->ssl;
		snapshot->dtls_read_bio = dtls->read_bio;
		snapshot->dtls_write_bio = dtls->write_bio;
		snapshot->dtls_restart_pending = dtls->preserve_restart_pending ? SWITCH_TRUE : SWITCH_FALSE;
		snapshot->dtls_restart_migrated = dtls->preserve_restart_migrated ? SWITCH_TRUE : SWITCH_FALSE;
		snapshot->dtls_tuple_authoritative = dtls->restart_tuple_authoritative ? SWITCH_TRUE : SWITCH_FALSE;
		snapshot->dtls_association_started_us = dtls->association_started_us;
		snapshot->dtls_restart_deadline_us = dtls->restart_deadline_us;
		snapshot->dtls_remote_port = dtls->remote_addr ? switch_sockaddr_get_port(dtls->remote_addr) : 0;
		snapshot->dtls_remote_addr = dtls->remote_addr;
	}
	snapshot->dtls_destroy_count = rtp_session->dtls_destroy_count;
	snapshot->srtp_send_ready = rtp_session->send_ctx[rtp_session->srtp_idx_rtp] ? SWITCH_TRUE : SWITCH_FALSE;
	snapshot->srtp_recv_ready = rtp_session->recv_ctx[rtp_session->srtp_idx_rtp] ? SWITCH_TRUE : SWITCH_FALSE;
	snapshot->socket = proto == IPR_RTP ?
		(const void *)rtp_session->sock_input : (const void *)rtp_session->rtcp_sock_input;
	snapshot->output_socket = proto == IPR_RTP ?
		(const void *)rtp_session->sock_output : (const void *)rtp_session->rtcp_sock_output;
	snapshot->ice_selected_pair_check_socket = ice->selected_pair_check_socket;
	snapshot->ice_selected_pair_check_local_port = ice->selected_pair_check_local_port;
	snapshot->ice_selected_pair_check_local_family = ice->selected_pair_check_local_family;
	snapshot->ice_selected_pair_check_count = ice->selected_pair_check_count;
	if (ice->selected_pair_check_count) {
		uint8_t pos = ice->selected_pair_check_pos ?
			(uint8_t)(ice->selected_pair_check_pos - 1) :
			(uint8_t)(SWITCH_RTP_ICE_SELECTED_PAIR_CHECK_HISTORY - 1);
		snapshot->ice_selected_pair_check_remote_port = ice->selected_pair_check_remote_addr[pos] ?
			switch_sockaddr_get_port(ice->selected_pair_check_remote_addr[pos]) : 0;
	}
	switch_mutex_unlock(rtp_session->ice_mutex);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_read_lock_held(switch_rtp_t *rtp_session)
{
	if (!rtp_session || !rtp_session->read_mutex) {
		return SWITCH_FALSE;
	}
	if (switch_mutex_trylock(rtp_session->read_mutex) == SWITCH_STATUS_SUCCESS) {
		switch_mutex_unlock(rtp_session->read_mutex);
		return SWITCH_FALSE;
	}

	return SWITCH_TRUE;
}

SWITCH_DECLARE(void) switch_rtp_pvt_set_lock_test_hooks(switch_rtp_t *rtp_session,
	switch_rtp_pvt_lock_test_hook_t write_locked_hook,
	switch_rtp_pvt_lock_test_hook_t rtcp_stun_dispatch_hook,
	switch_rtp_pvt_lock_test_hook_t dtls_destination_update_hook,
	switch_rtp_pvt_lock_test_hook_t rtcp_dtls_post_process_hook, void *data)
{
	if (!rtp_session) {
		return;
	}

	rtp_session->pvt_write_locked_hook = write_locked_hook;
	rtp_session->pvt_rtcp_stun_dispatch_hook = rtcp_stun_dispatch_hook;
	rtp_session->pvt_dtls_destination_update_hook = dtls_destination_update_hook;
	rtp_session->pvt_rtcp_dtls_post_process_hook = rtcp_dtls_post_process_hook;
	rtp_session->pvt_lock_test_hook_data = data;
}

SWITCH_DECLARE(void) switch_rtp_pvt_set_dtls_restart_prepare_test_hook(switch_rtp_t *rtp_session,
	switch_rtp_pvt_lock_test_hook_t hook, void *data)
{
	if (!rtp_session) {
		return;
	}

	rtp_session->pvt_dtls_restart_prepare_hook = hook;
	rtp_session->pvt_dtls_restart_prepare_hook_data = data;
}

SWITCH_DECLARE(void) switch_rtp_pvt_run_dtls_restart_prepare_test_hook(switch_rtp_t *rtp_session)
{
	if (rtp_session && rtp_session->pvt_dtls_restart_prepare_hook) {
		rtp_session->pvt_dtls_restart_prepare_hook(
			rtp_session->pvt_dtls_restart_prepare_hook_data);
	}
}

SWITCH_DECLARE(void) switch_rtp_pvt_set_dtls_restart_transport_test_hook(switch_rtp_t *rtp_session,
	switch_rtp_pvt_lock_test_hook_t hook, void *data)
{
	if (!rtp_session) {
		return;
	}

	rtp_session->pvt_dtls_restart_transport_hook = hook;
	rtp_session->pvt_dtls_restart_transport_hook_data = data;
}

SWITCH_DECLARE(void) switch_rtp_pvt_set_dtls_restart_transport_test_failure(switch_rtp_t *rtp_session,
	switch_bool_t fail)
{
	if (rtp_session) {
		rtp_session->pvt_dtls_restart_transport_fail = fail ? 1 : 0;
	}
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_mark_ice_candidate_nominated(
	switch_rtp_t *rtp_session, ice_proto_t proto, const char *host, switch_port_t port)
{
	switch_rtp_ice_t *ice;
	switch_status_t status = SWITCH_STATUS_FALSE;
	int i;

	if (!rtp_session || zstr(host) || !port || (proto != IPR_RTP && proto != IPR_RTCP)) {
		return SWITCH_STATUS_FALSE;
	}

	ice = proto == IPR_RTP ? &rtp_session->ice : &rtp_session->rtcp_ice;
	switch_mutex_lock(rtp_session->ice_mutex);
	if (!ice->ice_params) {
		goto done;
	}

	for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; ++i) {
		icand_t *candidate = &ice->ice_params->cands[i][ice->proto];

		if (ice_candidate_matches_addr(candidate, host, port)) {
			candidate->ready = 1;
			candidate->use_candidate = 1;
			ice->ready = 1;
			ice->rready = 1;
			ice->cand_responsive = 1;
			status = SWITCH_STATUS_SUCCESS;
			break;
		}
	}

 done:
	switch_mutex_unlock(rtp_session->ice_mutex);
	return status;
}

#ifdef ENABLE_SRTP
static switch_status_t srtp_round_trip_one(srtp_ctx_t *send_ctx, srtp_ctx_t *recv_ctx,
	uint16_t sequence, uint32_t ssrc)
{
	uint8_t packet[128] = { 0x80, 0x00 };
	uint8_t original[32];
	int packet_len = 13;
	int original_len = packet_len;

	packet[2] = (uint8_t)(sequence >> 8);
	packet[3] = (uint8_t)sequence;
	packet[8] = (uint8_t)(ssrc >> 24);
	packet[9] = (uint8_t)(ssrc >> 16);
	packet[10] = (uint8_t)(ssrc >> 8);
	packet[11] = (uint8_t)ssrc;
	packet[12] = 0x5a;
	memcpy(original, packet, (switch_size_t)original_len);
	if (srtp_protect(send_ctx, packet, &packet_len) != srtp_err_status_ok ||
		srtp_unprotect(recv_ctx, packet, &packet_len) != srtp_err_status_ok ||
		packet_len != original_len || memcmp(packet, original, (switch_size_t)original_len)) {
		return SWITCH_STATUS_FALSE;
	}

	return SWITCH_STATUS_SUCCESS;
}
#endif

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_srtp_round_trip(switch_rtp_t *left, switch_rtp_t *right)
{
#ifdef ENABLE_SRTP
	switch_rtp_t *first;
	switch_rtp_t *second;
	switch_status_t status;

	if (!left || !right || left == right) {
		return SWITCH_STATUS_FALSE;
	}
	first = (uintptr_t)left < (uintptr_t)right ? left : right;
	second = (uintptr_t)left < (uintptr_t)right ? right : left;
	switch_mutex_lock(first->ice_mutex);
	switch_mutex_lock(second->ice_mutex);
	if (!left->send_ctx[left->srtp_idx_rtp] || !left->recv_ctx[left->srtp_idx_rtp] ||
		!right->send_ctx[right->srtp_idx_rtp] || !right->recv_ctx[right->srtp_idx_rtp]) {
		status = SWITCH_STATUS_FALSE;
	} else if (srtp_round_trip_one(left->send_ctx[left->srtp_idx_rtp],
		right->recv_ctx[right->srtp_idx_rtp], 1, 0x11223344) != SWITCH_STATUS_SUCCESS ||
		srtp_round_trip_one(right->send_ctx[right->srtp_idx_rtp],
		left->recv_ctx[left->srtp_idx_rtp], 1, 0x55667788) != SWITCH_STATUS_SUCCESS) {
		status = SWITCH_STATUS_FALSE;
	} else {
		status = SWITCH_STATUS_SUCCESS;
	}
	switch_mutex_unlock(second->ice_mutex);
	switch_mutex_unlock(first->ice_mutex);
	return status;
#else
	(void)left;
	(void)right;
	return SWITCH_STATUS_NOTIMPL;
#endif
}

static switch_bool_t dtls_identity_compatible(const switch_rtp_pvt_dtls_identity_t *left,
	const switch_rtp_pvt_dtls_identity_t *right)
{
	uint8_t i;

	if (!left || !right || !left->valid || !right->valid ||
		left->rtcp_mux != right->rtcp_mux || left->bundled != right->bundled ||
		left->owns_rtp != right->owns_rtp || left->tls_id_present != right->tls_id_present ||
		left->media_type != right->media_type || left->component != right->component ||
		left->remote_fingerprint_count != right->remote_fingerprint_count ||
		left->local_role != right->local_role ||
		strcasecmp(left->local_algorithm, right->local_algorithm) ||
		strcasecmp(left->local_value, right->local_value) ||
		strcmp(left->bundle_group, right->bundle_group) ||
		strcmp(left->bundle_tag, right->bundle_tag) ||
		strcmp(left->mid, right->mid)) {
		return SWITCH_FALSE;
	}

	if (left->tls_id_present && strcmp(left->tls_id, right->tls_id)) {
		return SWITCH_FALSE;
	}

	for (i = 0; i < left->remote_fingerprint_count; ++i) {
		if (strcasecmp(left->remote_fingerprints[i].algorithm, right->remote_fingerprints[i].algorithm) ||
			strcasecmp(left->remote_fingerprints[i].value, right->remote_fingerprints[i].value)) {
			return SWITCH_FALSE;
		}
	}

	return SWITCH_TRUE;
}

static switch_bool_t dtls_identity_equal(const switch_rtp_pvt_dtls_identity_t *left,
	const switch_rtp_pvt_dtls_identity_t *right)
{
	return left && right && left->valid && right->valid &&
		dtls_identity_compatible(left, right) ? SWITCH_TRUE : SWITCH_FALSE;
}

static void dtls_restart_preparation_clear(switch_dtls_t *dtls)
{
	if (!dtls) {
		return;
	}

	memset(&dtls->restart_prepared_identity, 0, sizeof(dtls->restart_prepared_identity));
	dtls->restart_prepared_deadline_us = 0;
	dtls->restart_expected_remote_ufrag = NULL;
	dtls->restart_expected_local_ufrag = NULL;
	dtls->restart_expected_local_pwd = NULL;
	dtls->restart_expected_remote_pwd = NULL;
	dtls->preserve_restart_prepared = 0;
}

static void dtls_restart_handshake_clear(switch_dtls_t *dtls)
{
	if (!dtls) {
		return;
	}

	dtls->preserve_restart_pending = 0;
	dtls->preserve_restart_migrated = 0;
	dtls->restart_old_peer_addr = NULL;
	dtls->restart_deadline_us = 0;
	dtls_restart_preparation_clear(dtls);
}

static void dtls_restart_migration_clear(switch_dtls_t *dtls)
{
	if (!dtls) {
		return;
	}

	dtls_restart_handshake_clear(dtls);
	dtls->restart_active_ice_user = NULL;
	dtls->restart_active_local_pwd = NULL;
	dtls->restart_active_remote_pwd = NULL;
	dtls->restart_tuple_authoritative = 0;
}

static switch_bool_t dtls_lifetime_lock(switch_rtp_t *rtp_session)
{
	if (!rtp_session || !rtp_session->write_mutex || !rtp_session->ice_mutex) {
		return SWITCH_FALSE;
	}

	/* Serialize DTLS lifetime through the established write -> ICE lock order. */
	WRITE_INC(rtp_session);
	if (rtp_session->pvt_write_locked_hook) {
		rtp_session->pvt_write_locked_hook(rtp_session->pvt_lock_test_hook_data);
	}
	switch_mutex_lock(rtp_session->ice_mutex);
	return SWITCH_TRUE;
}

static void dtls_lifetime_unlock(switch_rtp_t *rtp_session)
{
	switch_mutex_unlock(rtp_session->ice_mutex);
	WRITE_DEC(rtp_session);
}

SWITCH_DECLARE(void) switch_rtp_pvt_set_dtls_association_identity(switch_rtp_t *rtp_session,
	dtls_type_t type, const switch_rtp_pvt_dtls_identity_t *identity)
{
	switch_dtls_t *dtls;

	if (!rtp_session || !identity) {
		return;
	}

	if (!dtls_lifetime_lock(rtp_session)) {
		return;
	}
	if (!rtp_session->ready || rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN]) {
		dtls_lifetime_unlock(rtp_session);
		return;
	}
	dtls = type & DTLS_TYPE_RTP ? rtp_session->dtls : rtp_session->rtcp_dtls;
	if (dtls) {
		dtls->association_identity = *identity;
		if (!dtls->association_started_us) {
			dtls->association_started_us = switch_micro_time_now();
		}
		dtls_restart_migration_clear(dtls);
	}
	dtls_lifetime_unlock(rtp_session);
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_get_dtls_association_identity(switch_rtp_t *rtp_session,
	dtls_type_t type, switch_rtp_pvt_dtls_identity_t *identity)
{
	switch_dtls_t *dtls;

	if (!rtp_session || !identity) {
		return SWITCH_STATUS_FALSE;
	}

	if (!dtls_lifetime_lock(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}
	if (!rtp_session->ready || rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN]) {
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_STATUS_FALSE;
	}
	dtls = (type & DTLS_TYPE_RTCP) && !(type & DTLS_TYPE_RTP) ?
		rtp_session->rtcp_dtls : rtp_session->dtls;
	if (!dtls || !dtls->association_identity.valid) {
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_STATUS_FALSE;
	}
	*identity = dtls->association_identity;
	dtls_lifetime_unlock(rtp_session);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_dtls_association_identity_matches(switch_rtp_t *rtp_session,
	const switch_rtp_pvt_dtls_identity_t *identity)
{
	switch_bool_t matches = SWITCH_FALSE;

	if (!rtp_session || !identity) {
		return SWITCH_FALSE;
	}
	if (!dtls_lifetime_lock(rtp_session)) {
		return SWITCH_FALSE;
	}
	if (!rtp_session->ready || rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN]) {
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_FALSE;
	}
	if (rtp_session->dtls) {
		matches = dtls_identity_equal(&rtp_session->dtls->association_identity, identity);
		if (!matches) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
				"DTLS ICE-restart identity mismatch: current(valid=%d bundle=%s tag=%s mid=%s role=%d) "
				"offered(valid=%d bundle=%s tag=%s mid=%s role=%d)\n",
				rtp_session->dtls->association_identity.valid,
				rtp_session->dtls->association_identity.bundle_group,
				rtp_session->dtls->association_identity.bundle_tag,
				rtp_session->dtls->association_identity.mid,
				rtp_session->dtls->association_identity.local_role,
				identity->valid, identity->bundle_group, identity->bundle_tag, identity->mid,
				identity->local_role);
		}
	}
	dtls_lifetime_unlock(rtp_session);
	return matches;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_dtls_association_identity_compatible(switch_rtp_t *rtp_session,
	const switch_rtp_pvt_dtls_identity_t *identity)
{
	switch_bool_t compatible = SWITCH_FALSE;

	if (!rtp_session || !identity) {
		return SWITCH_FALSE;
	}
	if (!dtls_lifetime_lock(rtp_session)) {
		return SWITCH_FALSE;
	}
	if (!rtp_session->ready || rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN]) {
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_FALSE;
	}
	if (rtp_session->dtls) {
		compatible = dtls_identity_compatible(&rtp_session->dtls->association_identity, identity);
	}
	dtls_lifetime_unlock(rtp_session);
	return compatible;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_dtls_ice_restart_socket_compatible(
	switch_rtp_t *rtp_session, switch_sockaddr_t *selected_addr)
{
	switch_sockaddr_t *output_addr = NULL;
	switch_bool_t compatible = SWITCH_FALSE;

	if (!rtp_session || !selected_addr || !rtp_session->write_mutex) {
		return SWITCH_FALSE;
	}

	switch_mutex_lock(rtp_session->write_mutex);
	if (rtp_session->ready && !rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN] &&
		rtp_session->sock_output &&
		switch_socket_addr_get(&output_addr, SWITCH_FALSE, rtp_session->sock_output) ==
			SWITCH_STATUS_SUCCESS && output_addr &&
		switch_sockaddr_get_family(output_addr) == switch_sockaddr_get_family(selected_addr)) {
		compatible = SWITCH_TRUE;
	}
	switch_mutex_unlock(rtp_session->write_mutex);

	return compatible;
}

SWITCH_DECLARE(switch_rtp_pvt_dtls_restart_result_t) switch_rtp_pvt_prepare_dtls_ice_restart(switch_rtp_t *rtp_session,
	const switch_rtp_pvt_dtls_identity_t *identity, uint32_t setup_timeout_ms,
	switch_core_media_ice_type_t ice_type, const char *remote_ufrag, const char *local_ufrag,
	const char *local_pwd, const char *remote_pwd)
{
	switch_dtls_t *dtls;
	switch_time_t now;
	switch_time_t started;
	switch_time_t deadline;
	uint32_t effective_timeout_ms;

	if (!rtp_session || !identity) {
		return SWITCH_RTP_PVT_DTLS_RESTART_RESET;
	}

	now = switch_micro_time_now();
	if (!dtls_lifetime_lock(rtp_session)) {
		return SWITCH_RTP_PVT_DTLS_RESTART_RESET;
	}
	if (!rtp_session->ready || rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN]) {
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_RTP_PVT_DTLS_RESTART_RESET;
	}
	dtls = rtp_session->dtls;
	if (dtls && rtp_session->rtcp_dtls == dtls && dtls->state == DS_READY &&
		dtls_identity_equal(&dtls->association_identity, identity)) {
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_RTP_PVT_DTLS_RESTART_READY;
	}
	if (!setup_timeout_ms || !(ice_type & ICE_VANILLA) ||
		(ice_type & (ICE_LITE | ICE_LITE_INBOUND)) ||
		zstr(remote_ufrag) || zstr(local_ufrag) || zstr(local_pwd) || zstr(remote_pwd) ||
		!dtls || rtp_session->rtcp_dtls != dtls ||
		(dtls->preserve_restart_pending &&
		 (!dtls->restart_deadline_us || zstr(dtls->restart_active_ice_user) ||
		  zstr(dtls->restart_active_local_pwd) || zstr(dtls->restart_active_remote_pwd))) ||
		(dtls->state != DS_SETUP && dtls->state != DS_HANDSHAKE) ||
		(dtls->state == DS_SETUP &&
		 (dtls->last_flight_capture_failed || !dtls->last_flight_packet_count)) ||
		!rtp_session->ice.addr || !rtp_session->remote_addr ||
		!identity->rtcp_mux || !identity->owns_rtp || identity->component != 1 ||
		!dtls_identity_equal(&dtls->association_identity, identity)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
			"DTLS ICE-restart preparation rejected: dtls=%d mux_shared=%d pending=%d state=%d "
			"ice_addr=%d remote_addr=%d rtcp_mux=%d bundle=%d owns_rtp=%d component=%u identity=%d\n",
			dtls ? 1 : 0, dtls && rtp_session->rtcp_dtls == dtls ? 1 : 0,
			dtls ? dtls->preserve_restart_pending : 0, dtls ? dtls->state : DS_OFF,
			rtp_session->ice.addr ? 1 : 0, rtp_session->remote_addr ? 1 : 0,
			identity->rtcp_mux, identity->bundled, identity->owns_rtp, identity->component,
			dtls ? dtls_identity_equal(&dtls->association_identity, identity) : 0);
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_RTP_PVT_DTLS_RESTART_RESET;
	}

	if ((dtls->preserve_restart_pending || dtls->preserve_restart_migrated) &&
		dtls->restart_deadline_us) {
		started = dtls->association_started_us;
		deadline = dtls->restart_deadline_us;
	} else {
		effective_timeout_ms = dtls->setup_timeout_ms && dtls->setup_timeout_ms < setup_timeout_ms ?
			dtls->setup_timeout_ms : setup_timeout_ms;
		started = rtp_session->dtls_checks_started ?
			rtp_session->dtls_checks_started : dtls->association_started_us;
		deadline = started + (switch_time_t)effective_timeout_ms * 1000;
	}
	if (!started || deadline <= started || now >= deadline) {
		dtls_preserved_restart_fail(rtp_session, dtls);
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_RTP_PVT_DTLS_RESTART_EXPIRED;
	}

	dtls->restart_prepared_identity = *identity;
	dtls->restart_prepared_deadline_us = deadline;
	dtls->restart_expected_remote_ufrag = switch_core_strdup(rtp_session->pool, remote_ufrag);
	dtls->restart_expected_local_ufrag = switch_core_strdup(rtp_session->pool, local_ufrag);
	dtls->restart_expected_local_pwd = switch_core_strdup(rtp_session->pool, local_pwd);
	dtls->restart_expected_remote_pwd = switch_core_strdup(rtp_session->pool, remote_pwd);
	dtls->preserve_restart_prepared = 1;
	dtls_lifetime_unlock(rtp_session);

	return SWITCH_RTP_PVT_DTLS_RESTART_PRESERVE;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_dtls_ice_restart_transport_authoritative(switch_rtp_t *rtp_session)
{
	switch_bool_t pending = SWITCH_FALSE;

	if (!rtp_session) {
		return SWITCH_FALSE;
	}
	if (!dtls_lifetime_lock(rtp_session)) {
		return SWITCH_FALSE;
	}
	if (!rtp_session->ready || rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN]) {
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_FALSE;
	}
	if (rtp_session->dtls && (rtp_session->dtls->preserve_restart_prepared ||
		rtp_session->dtls->preserve_restart_pending ||
		rtp_session->dtls->preserve_restart_migrated ||
		rtp_session->dtls->restart_tuple_authoritative)) {
		pending = SWITCH_TRUE;
	}
	dtls_lifetime_unlock(rtp_session);
	return pending;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_set_remote_sdp_address(switch_rtp_t *rtp_session,
	const char *host, switch_port_t port, switch_port_t remote_rtcp_port,
	switch_bool_t change_adv_addr, const char **err)
{
	switch_status_t status;

	if (!rtp_session || zstr(host) || !port || !err) {
		return SWITCH_STATUS_FALSE;
	}
	if (!dtls_lifetime_lock(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}
	if (!rtp_session->ready || rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN]) {
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_STATUS_FALSE;
	}
	if (rtp_session->dtls && (rtp_session->dtls->preserve_restart_prepared ||
		rtp_session->dtls->preserve_restart_pending ||
		rtp_session->dtls->preserve_restart_migrated ||
		rtp_session->dtls->restart_tuple_authoritative)) {
		*err = "Authenticated ICE nomination owns remote address";
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
			"Deferring SDP remote address %s:%u while authenticated ICE-restart tuple is authoritative\n",
			host, (unsigned)port);
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_STATUS_SUCCESS;
	}
	status = switch_rtp_set_remote_address(rtp_session, host, port, remote_rtcp_port,
		change_adv_addr, err);
	dtls_lifetime_unlock(rtp_session);
	return status;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_reset_dtls_ice_restart_transport(switch_rtp_t *rtp_session,
	const switch_rtp_pvt_dtls_identity_t *identity, const char *host, switch_port_t port,
	switch_port_t remote_rtcp_port, switch_bool_t change_adv_addr,
	switch_rtp_pvt_dtls_restart_result_t *result, const char **err)
{
	switch_dtls_t *dtls;
	switch_status_t status;

	if (!rtp_session || !identity || zstr(host) || !port || !result || !err) {
		return SWITCH_STATUS_FALSE;
	}
	*result = SWITCH_RTP_PVT_DTLS_RESTART_RESET;
	if (rtp_session->pvt_dtls_restart_transport_hook) {
		rtp_session->pvt_dtls_restart_transport_hook(
			rtp_session->pvt_dtls_restart_transport_hook_data);
	}
	if (!dtls_lifetime_lock(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}
	if (!rtp_session->ready || rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN]) {
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_STATUS_FALSE;
	}

	dtls = rtp_session->dtls;
	if (dtls && rtp_session->rtcp_dtls == dtls && dtls->state == DS_READY &&
		dtls_identity_equal(&dtls->association_identity, identity)) {
		*result = SWITCH_RTP_PVT_DTLS_RESTART_READY;
	}
	status = switch_rtp_set_remote_address(rtp_session, host, port, remote_rtcp_port,
		change_adv_addr, err);
	if (status == SWITCH_STATUS_SUCCESS) {
		dtls_restart_migration_clear(dtls);
		if (*result == SWITCH_RTP_PVT_DTLS_RESTART_RESET && dtls) {
			switch_rtp_del_dtls(rtp_session, DTLS_TYPE_RTP | DTLS_TYPE_RTCP);
		}
	}
	dtls_lifetime_unlock(rtp_session);
	return status;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_expire_prepared_dtls_ice_restart(switch_rtp_t *rtp_session)
{
	if (!rtp_session) {
		return SWITCH_STATUS_FALSE;
	}

	if (!dtls_lifetime_lock(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}
	if (!rtp_session->ready || rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN]) {
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_STATUS_FALSE;
	}
	if (!rtp_session->dtls || !rtp_session->dtls->preserve_restart_prepared) {
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_STATUS_FALSE;
	}
	rtp_session->dtls->restart_prepared_deadline_us = switch_micro_time_now() - 1;
	dtls_lifetime_unlock(rtp_session);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_pvt_restart_prflx_allowed(switch_rtp_ice_t *ice, dtls_state_t dtls_state,
	switch_bool_t provisional_ice, switch_bool_t direct_username_match, switch_bool_t stun_auth_valid,
	switch_bool_t got_message_integrity, switch_bool_t got_fingerprint, switch_bool_t got_use_candidate,
	switch_bool_t got_use_candidate_covered, switch_bool_t has_priority, switch_bool_t within_bootstrap_window,
	uint32_t bootstrap_ms, switch_time_t now)
{
	uint64_t age_ms;

	if (!ice || !ice->restart_provisional) {
		return SWITCH_FALSE;
	}

	if (!ice->restart_provisional_us || !bootstrap_ms || now < ice->restart_provisional_us) {
		ice->restart_provisional = 0;
		ice->restart_provisional_us = 0;
		return SWITCH_FALSE;
	}

	age_ms = (uint64_t)(now - ice->restart_provisional_us) / 1000;
	if (age_ms > bootstrap_ms) {
		ice->restart_provisional = 0;
		ice->restart_provisional_us = 0;
		return SWITCH_FALSE;
	}

	return dtls_state == DS_READY && provisional_ice && direct_username_match && stun_auth_valid &&
		got_message_integrity && got_fingerprint && got_use_candidate && got_use_candidate_covered &&
		has_priority && within_bootstrap_window ? SWITCH_TRUE : SWITCH_FALSE;
}

int icecmp(const char *them, switch_rtp_ice_t *ice)
{
	if (strchr(them, ':')) {
		return strcmp(them, ice->user_ice);
	}

	return strcmp(them, ice->luser_ice);
}

static int ice_find_candidate_by_addr(switch_rtp_ice_t *ice, const char *host, switch_port_t port)
{
	int i;

	if (!ice || !ice->ice_params || zstr(host) || !port) {
		return -1;
	}

	for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; ++i) {
		if (ice_candidate_matches_addr(&ice->ice_params->cands[i][ice->proto], host, port)) {
			return i;
		}
	}

	return -1;
}

static int ice_note_authenticated_prflx_candidate(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice,
	const char *host, switch_port_t port, uint32_t priority, switch_bool_t authenticated_current_request,
	switch_bool_t mark_ready)
{
	int candidate_family = AF_UNSPEC;
	int candidate_idx = -1;

	if (!rtp_session || !ice || !ice->ice_params || !authenticated_current_request ||
		zstr(host) || !port || !priority) {
		return -1;
	}

	candidate_idx = ice_find_candidate_by_addr(ice, host, port);

	if (candidate_idx < 0 && ice_remote_ip_is_acceptable(rtp_session, host, "udp", &candidate_family)) {
		candidate_idx = switch_rtp_add_prflx_candidate(rtp_session, ice, host, port, priority,
			SWITCH_FALSE, mark_ready);
		if (candidate_idx > -1) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
				"ICE learned authenticated peer-reflexive candidate %s:%u idx:%d\n",
				host, port, candidate_idx);
		}
	}

	return candidate_idx;
}

SWITCH_DECLARE(int) switch_rtp_pvt_reuse_pending_startup_prflx_candidate(switch_rtp_t *rtp_session,
	switch_rtp_ice_t *ice, const char *host, switch_port_t port, uint32_t priority)
{
	icand_t *candidate;
	int candidate_idx;

	if (!rtp_session || !ice || !ice->ice_params || zstr(host) || !port || !priority ||
		ice->controlling_failover_state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) {
		return -1;
	}

	candidate_idx = ice->prflx_bootstrap_idx;
	if (candidate_idx < 0 || candidate_idx >= ice->ice_params->cand_idx[ice->proto] ||
		candidate_idx == ice->ice_params->chosen[ice->proto]) {
		return -1;
	}

	candidate = &ice->ice_params->cands[candidate_idx][ice->proto];
	if (zstr(candidate->cand_type) || strcasecmp(candidate->cand_type, "prflx") ||
		candidate->use_candidate || candidate->responsive || candidate->ready) {
		return -1;
	}

	candidate->con_addr = switch_core_strdup(rtp_session->pool, host);
	candidate->con_port = port;
	candidate->priority = priority;
	return candidate_idx;
}

static int ice_controlling_failover_note_alternative(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice,
	const char *host, switch_port_t port, uint32_t priority, switch_bool_t authenticated_current_request,
	switch_time_t now)
{
	int candidate_idx = -1;

	if (!authenticated_current_request || !ice_controlling_failover_ready(rtp_session, ice) || zstr(host) || !port) {
		return -1;
	}

	if (ice->addr) {
		char active_buf[80] = "";
		const char *active_host = switch_get_addr(active_buf, sizeof(active_buf), ice->addr);

		if (active_host && !strcmp(active_host, host) && switch_sockaddr_get_port(ice->addr) == port) {
			return -1;
		}
	}

	if (ice->controlling_failover_state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) {
		candidate_idx = ice_find_candidate_by_addr(ice, host, port);
		if (candidate_idx == ice->controlling_failover_idx) {
			ice->controlling_failover_candidate_us = now;
			return candidate_idx;
		}
		return -1;
	}

	candidate_idx = ice_note_authenticated_prflx_candidate(rtp_session, ice, host, port, priority,
		authenticated_current_request, SWITCH_TRUE);

	if (candidate_idx < 0 || candidate_idx == ice->ice_params->chosen[ice->proto]) {
		return -1;
	}

	ice->controlling_failover_idx = candidate_idx;
	ice->controlling_failover_candidate_us = now;
	return candidate_idx;
}

static int ice_controlling_bootstrap_note_candidate(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice,
	const char *host, switch_port_t port, uint32_t priority, switch_bool_t authenticated_current_request,
	switch_time_t now)
{
	int candidate_family = AF_UNSPEC;
	int candidate_idx;

	if (!authenticated_current_request ||
		!(ice_controlling_startup_ready(rtp_session, ice) || ice_restart_ready(rtp_session, ice, now)) ||
		!ice_remote_ip_is_acceptable(rtp_session, host, "udp", &candidate_family)) {
		return -1;
	}

	if (ice->controlling_failover_state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) {
		candidate_idx = ice_find_candidate_by_addr(ice, host, port);
		if ((ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_STARTUP_NOMINATING ||
			ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING) &&
			candidate_idx == ice->controlling_failover_idx) {
			ice->controlling_failover_candidate_us = now;
			return candidate_idx;
		}
		return -1;
	}

	candidate_idx = ice_note_authenticated_prflx_candidate(rtp_session, ice, host, port, priority,
		authenticated_current_request, SWITCH_FALSE);
	if (candidate_idx < 0) {
		candidate_idx = switch_rtp_pvt_reuse_pending_startup_prflx_candidate(rtp_session, ice,
			host, port, priority);
	}
	if (candidate_idx < 0) {
		return -1;
	}

	ice->controlling_failover_idx = candidate_idx;
	ice->controlling_failover_candidate_us = now;
	ice->prflx_bootstrap_idx = candidate_idx;
	ice->prflx_bootstrap_us = now;
	return candidate_idx;
}

static void ice_controlling_failover_commit(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice,
	int candidate_idx, switch_time_t now)
{
	char old_buf[80] = "";
	const char *old_host;
	icand_t *candidate;
	int i;

	candidate = &ice->ice_params->cands[candidate_idx][ice->proto];
	old_host = switch_get_addr(old_buf, sizeof(old_buf), ice->addr);

	for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; ++i) {
		ice->ice_params->cands[i][ice->proto].use_candidate = 0;
	}
	ice->ice_params->cands[candidate_idx][ice->proto].use_candidate = 1;
	ice->ice_params->chosen[ice->proto] = candidate_idx;
	ice->ice_params->is_chosen[ice->proto] = 1;

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE,
		"ICE controlling failover: nomination succeeded, switching %s from %s:%u to %s:%u idx:%d\n",
		rtp_type(rtp_session), old_host, switch_sockaddr_get_port(ice->addr),
		candidate->con_addr, candidate->con_port, candidate_idx);

	switch_rtp_change_ice_dest(rtp_session, ice, candidate->con_addr, candidate->con_port);
	if (rtp_session->dtls && rtp_session->dtls->remote_addr) {
		if (switch_sockaddr_info_get(&rtp_session->dtls->remote_addr, candidate->con_addr, SWITCH_UNSPEC,
			candidate->con_port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
				"ICE controlling failover: failed to update DTLS remote addr to %s:%u\n",
				candidate->con_addr, candidate->con_port);
		}
	}

	ice->missed_count = 0;
	ice->rready = 1;
	ice->cand_responsive = 1;
	ice->initializing = 0;
	ice->last_ok = now;
	ice->selected_pair_last_response_us = now;
	ice_selected_pair_check_reset(ice);
	rtp_session->last_adj = now;
	if (rtp_session->session) {
		switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
		switch_channel_set_flag(channel, CF_VIDEO_REFRESH_REQ);
		switch_core_media_gen_key_frame(rtp_session->session);
	}
	ice_controlling_lock_resolved(rtp_session, ice);
	ice_controlling_failover_reset(ice, SWITCH_TRUE);
}

static void ice_controlling_bootstrap_commit(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice,
	int candidate_idx, switch_time_t now)
{
	switch_sockaddr_t *candidate_addr = NULL;
	switch_sockaddr_t *dtls_addr = NULL;
	switch_channel_t *channel;
	icand_t *candidate;
	int i;
	switch_bool_t restarting = ice && ice_restart_pending(rtp_session, ice);

	if (!rtp_session || !ice || !ice->ice_params || candidate_idx < 0 ||
		candidate_idx >= ice->ice_params->cand_idx[ice->proto]) {
		ice_controlling_failover_reset(ice, SWITCH_TRUE);
		return;
	}

	candidate = &ice->ice_params->cands[candidate_idx][ice->proto];
	if (zstr(candidate->con_addr) || !candidate->con_port ||
		switch_sockaddr_info_get(&candidate_addr, candidate->con_addr, SWITCH_UNSPEC,
			candidate->con_port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS || !candidate_addr ||
		(rtp_session->dtls &&
		 switch_sockaddr_info_get(&dtls_addr, candidate->con_addr, SWITCH_UNSPEC,
			candidate->con_port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
			"ICE controlling startup: failed to resolve nominated tuple %s:%u\n",
			ice_candidate_addr_safe(candidate), candidate->con_port);
		ice_controlling_failover_reset(ice, SWITCH_TRUE);
		return;
	}

	if (restarting && (!rtp_session->local_addr ||
		switch_sockaddr_get_family(candidate_addr) != switch_sockaddr_get_family(rtp_session->local_addr) ||
		rtp_session->sock_output != rtp_session->sock_input)) {
		ice_controlling_failover_reset(ice, SWITCH_TRUE);
		return;
	}

	for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; ++i) {
		ice->ice_params->cands[i][ice->proto].use_candidate = 0;
	}
	candidate->use_candidate = 1;
	candidate->responsive = 1;
	candidate->ready = 1;
	ice->ice_params->chosen[ice->proto] = candidate_idx;
	ice->ice_params->is_chosen[ice->proto] = 1;

	if (restarting) {
		/* Commit under handle_ice's write/ICE locks without replacing the established SSL/SRTP transport. */
		rtp_session->remote_addr = candidate_addr;
		rtp_session->eff_remote_host_str = switch_core_strdup(rtp_session->pool, candidate->con_addr);
		rtp_session->eff_remote_port = candidate->con_port;
		rtp_session->rtcp_remote_addr = candidate_addr;
		rtp_session->remote_rtcp_port = candidate->con_port;
	} else {
		switch_rtp_change_ice_dest(rtp_session, ice, candidate->con_addr, candidate->con_port);
	}
	ice->addr = candidate_addr;
	if (rtp_session->dtls) {
		rtp_session->dtls->remote_addr = dtls_addr;
	}

	ice->missed_count = 0;
	ice->ready = 1;
	ice->rready = 1;
	ice->cand_responsive = 1;
	ice->initializing = 0;
	ice->prflx_bootstrap_idx = candidate_idx;
	ice->prflx_bootstrap_us = now;
	ice->restart_started_us = 0;
	ice->restart_provisional = 0;
	ice->restart_provisional_us = 0;
	ice->last_ok = now;
	ice->selected_pair_last_response_us = now;
	if (!ice->first_responsive_us) {
		ice->first_responsive_us = now;
	}
	ice_selected_pair_check_reset(ice);
	rtp_session->last_adj = now;

	channel = rtp_session->session ? switch_core_session_get_channel(rtp_session->session) : NULL;
	if (channel) {
		switch_channel_clear_flag(channel, CF_NO_ICE);
		switch_channel_set_flag(channel, CF_VIDEO_REFRESH_REQ);
		switch_core_media_gen_key_frame(rtp_session->session);
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE,
		"ICE controlling %s: nomination succeeded, selected %s candidate %s:%u idx:%d\n",
		restarting ? "restart" : "startup", rtp_type(rtp_session), candidate->con_addr, candidate->con_port, candidate_idx);
	ice_controlling_lock_resolved(rtp_session, ice);
	ice_controlling_failover_reset(ice, SWITCH_TRUE);
}

static switch_bool_t dtls_preserved_restart_commit(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice,
	switch_dtls_t *dtls, int candidate_idx, switch_sockaddr_t *from_addr, switch_time_t now)
{
	icand_t *candidate;
	switch_sockaddr_t *remote_addr = NULL;
	switch_sockaddr_t *dtls_addr = NULL;
	int i;

	if (!rtp_session || !ice || !dtls || !dtls->preserve_restart_pending ||
		!dtls->restart_deadline_us || now >= dtls->restart_deadline_us ||
		zstr(dtls->restart_active_ice_user) || zstr(dtls->restart_active_local_pwd) ||
		zstr(dtls->restart_active_remote_pwd) ||
		strcmp(dtls->restart_active_ice_user, ice->ice_user ? ice->ice_user : "") ||
		strcmp(dtls->restart_active_local_pwd, ice->pass ? ice->pass : "") ||
		strcmp(dtls->restart_active_remote_pwd, ice->rpass ? ice->rpass : "") ||
		!ice->ice_params || candidate_idx < 0 ||
		candidate_idx >= ice->ice_params->cand_idx[ice->proto] || !from_addr) {
		return SWITCH_FALSE;
	}

	candidate = &ice->ice_params->cands[candidate_idx][ice->proto];
	if (zstr(candidate->con_addr) || !candidate->con_port ||
		switch_sockaddr_info_get(&remote_addr, candidate->con_addr, SWITCH_UNSPEC,
			candidate->con_port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS || !remote_addr ||
		!switch_cmp_addr(remote_addr, from_addr, SWITCH_FALSE) ||
		switch_sockaddr_info_get(&dtls_addr, candidate->con_addr, SWITCH_UNSPEC,
			candidate->con_port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS || !dtls_addr) {
		return SWITCH_FALSE;
	}

	for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; ++i) {
		ice->ice_params->cands[i][ice->proto].use_candidate = 0;
	}
	candidate->use_candidate = 1;
	candidate->responsive = 1;
	ice->ice_params->chosen[ice->proto] = candidate_idx;
	ice->ice_params->is_chosen[ice->proto] = 1;

	rtp_session->remote_addr = remote_addr;
	rtp_session->remote_port = candidate->con_port;
	rtp_session->eff_remote_host_str = switch_core_strdup(rtp_session->pool, candidate->con_addr);
	rtp_session->eff_remote_port = candidate->con_port;
	if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
		rtp_session->rtcp_remote_addr = remote_addr;
		rtp_session->remote_rtcp_port = candidate->con_port;
	}
	ice->addr = remote_addr;
	ice->ready = 1;
	ice->rready = 1;
	ice->cand_responsive = 1;
	ice->initializing = 0;
	ice->missed_count = 0;
	ice->last_ok = now;
	if (!ice->first_responsive_us) {
		ice->first_responsive_us = now;
	}

	dtls->remote_addr = dtls_addr;
	dtls->handshake_peer_addr = dtls_addr;
	dtls->handshake_peer_set = 1;
	dtls->preserve_restart_pending = 0;
	dtls->preserve_restart_migrated = 1;
	dtls->restart_tuple_authoritative = 1;

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE,
		"ICE restart preserved in-progress DTLS association and migrated output to %s:%u\n",
		candidate->con_addr, candidate->con_port);

	ice_controlling_lock_resolved(rtp_session, ice);
	return SWITCH_TRUE;
}

static switch_bool_t ice_controlling_failover_handle_response(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice,
	switch_sockaddr_t *from_addr, int candidate_idx, const char *transaction_id,
	switch_bool_t authenticated_response, switch_socket_t *local_socket, switch_port_t local_port,
	int local_family, switch_time_t now)
{
	uint32_t failover_ms;
	uint64_t selected_age_ms;
	switch_bool_t current_tuple;
	switch_bool_t response_sent_controlling = SWITCH_FALSE;

	if (ice && (ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_STARTUP_NOMINATING ||
		ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING)) {
		if (!(ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING ?
			ice_restart_check_ready(rtp_session, ice, ice->controlling_failover_idx, now) : ice_controlling_startup_ready(rtp_session, ice))) {
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
			return SWITCH_TRUE;
		}

		if (switch_rtp_pvt_controlling_failover_timer_action(ice->controlling_failover_state,
			ice->controlling_failover_started_us, ice->controlling_failover_sent_us,
			ice->controlling_failover_attempts, now) == SWITCH_RTP_ICE_CONTROLLING_TIMER_EXPIRE) {
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
			return SWITCH_TRUE;
		}

		if (switch_rtp_pvt_controlling_failover_response_matches(ice,
			ice->controlling_failover_state, candidate_idx, transaction_id,
			authenticated_response, local_socket, local_port, local_family)) {
			ice_controlling_bootstrap_commit(rtp_session, ice, candidate_idx, now);
		}
		return SWITCH_TRUE;
	}

	if (ice && rtp_session->dtls && rtp_session->dtls->preserve_restart_pending &&
		ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_NOMINATING) {
		switch_dtls_t *dtls = rtp_session->dtls;
		switch_bool_t response_matches;
		switch_bool_t committed;

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
			"ICE controlling restart response candidate=%d authenticated=%d id_match=%d socket_match=%d "
			"local_port=%u/%u family=%d/%d\n",
			candidate_idx, authenticated_response,
			transaction_id && !memcmp(transaction_id, ice->controlling_failover_nomination_id, 12),
			local_socket == ice->controlling_failover_receive_socket,
			(unsigned)local_port, (unsigned)ice->controlling_failover_local_port,
			local_family, ice->controlling_failover_local_family);
		response_matches = switch_rtp_pvt_controlling_failover_response_matches(ice,
			SWITCH_RTP_ICE_CONTROLLING_FAILOVER_NOMINATING, candidate_idx, transaction_id,
			authenticated_response, local_socket, local_port, local_family);
		if (!response_matches) {
			return SWITCH_TRUE;
		}
		committed = dtls_preserved_restart_commit(rtp_session, ice, dtls,
			candidate_idx, from_addr, now);
		if (committed) {
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
		} else if (!dtls->restart_deadline_us || now >= dtls->restart_deadline_us) {
			dtls_preserved_restart_fail(rtp_session, dtls);
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
		}
		return SWITCH_TRUE;
	}

	current_tuple = ice->addr && switch_cmp_addr(from_addr, ice->addr, SWITCH_FALSE) ? SWITCH_TRUE : SWITCH_FALSE;
	/* A selected pair is live only after an authenticated response matches a
	 * check that we sent to that pair.  RTP or an unauthenticated STUN packet
	 * proves neither bidirectional consent nor current-generation ownership and
	 * must not suppress a controlling-side failover attempt. */
	if (current_tuple && authenticated_response && ice_selected_pair_response_matches(ice, transaction_id,
		from_addr, local_socket, local_port, local_family, SWITCH_FALSE,
		&response_sent_controlling)) {
		ice->selected_pair_last_response_us = now;
		if (ice_restart_pending(rtp_session, ice)) {
			if (response_sent_controlling && candidate_idx >= 0) {
				ice_controlling_bootstrap_commit(rtp_session, ice, candidate_idx, now);
			}
			return SWITCH_FALSE;
		}
		if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
			rtp_session->ice.rready = 1;
			rtp_session->rtcp_ice.rready = 1;
		} else {
			ice->rready = 1;
		}
		ice->cand_responsive = 1;
		ice->initializing = 0;
		ice->missed_count = 0;
		ice->last_ok = now;
		if (!ice->first_responsive_us) {
			ice->first_responsive_us = now;
		}
		if (ice->ice_params && candidate_idx >= 0 &&
			candidate_idx < ice->ice_params->cand_idx[ice->proto]) {
			ice->ice_params->cands[candidate_idx][ice->proto].responsive = 1;
		}
		/* Preserved DTLS retires the episode only after its own commit succeeds.
		 * Other successful nominations are single-use, so a replay cannot retire
		 * a later conflict from an unlisted tuple. Keep pending checks intact. */
		if (response_sent_controlling && !(ice == &rtp_session->ice &&
			rtp_session->dtls && rtp_session->dtls->preserve_restart_pending)) {
			if (rtp_session->controlling_lock.enabled) {
				ice_selected_pair_response_matches(ice, transaction_id, from_addr,
					local_socket, local_port, local_family, SWITCH_TRUE, NULL);
			}
			ice_controlling_lock_resolved(rtp_session, ice);
		}
		ice_controlling_failover_reset(ice, SWITCH_TRUE);
		return SWITCH_FALSE;
	}

	if (!ice_controlling_failover_ready(rtp_session, ice)) {
		ice_controlling_failover_reset(ice, SWITCH_TRUE);
		return SWITCH_FALSE;
	}

	if (current_tuple || candidate_idx < 0 || candidate_idx == ice->ice_params->chosen[ice->proto]) {
		return SWITCH_FALSE;
	}

	/* With the feature enabled, an alternative response is never allowed to fall through to the
	 * legacy responsive-candidate auto-adjust path. Only this transaction state machine may commit it. */
	if (ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) {
		return SWITCH_TRUE;
	}

	failover_ms = ice_controlling_failover_ms(rtp_session, ice);
	selected_age_ms = ice->selected_pair_last_response_us && now >= ice->selected_pair_last_response_us ?
		(uint64_t)(now - ice->selected_pair_last_response_us) / 1000 : 0;
	if (selected_age_ms < failover_ms) {
		ice_controlling_failover_reset(ice, SWITCH_TRUE);
		return SWITCH_TRUE;
	}

	if (ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_PROBING) {
		if (!switch_rtp_pvt_controlling_failover_response_matches(ice,
			SWITCH_RTP_ICE_CONTROLLING_FAILOVER_PROBING, candidate_idx, transaction_id,
			authenticated_response, local_socket, local_port, local_family)) {
			return SWITCH_TRUE;
		}

		if (ice_send_controlling_check(rtp_session, ice, candidate_idx, SWITCH_TRUE,
			ice->controlling_failover_nomination_id, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS) {
			ice->controlling_failover_state = SWITCH_RTP_ICE_CONTROLLING_FAILOVER_NOMINATING;
			ice->controlling_failover_started_us = now;
			ice->controlling_failover_sent_us = now;
			ice->controlling_failover_attempts = 1;
		} else {
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
		}
		return SWITCH_TRUE;
	}

	if (switch_rtp_pvt_controlling_failover_response_matches(ice,
		SWITCH_RTP_ICE_CONTROLLING_FAILOVER_NOMINATING, candidate_idx, transaction_id,
		authenticated_response, local_socket, local_port, local_family)) {
		/* handle_ice acquired the nested write mutex before ice_mutex.  The
		 * destination update re-enters write_mutex and therefore preserves the
		 * established write -> ICE lock order. */
		if (rtp_session->dtls && rtp_session->dtls->preserve_restart_pending) {
			if (!dtls_preserved_restart_commit(rtp_session, ice, rtp_session->dtls,
				candidate_idx, from_addr, now)) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
					"ICE controlling restart nomination response failed preserved DTLS commit\n");
			}
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
		} else {
			ice_controlling_failover_commit(rtp_session, ice, candidate_idx, now);
		}
	}

	return SWITCH_TRUE;
}

/* An incoming role conflict does not reject our independent outstanding check.
 * Selected-pair checks use history while the special nomination state is IDLE. */
static switch_bool_t ice_controlling_lock_check_pending(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice)
{
	switch_socket_t *socket = rtp_session->sock_input;
	switch_socket_t *output = rtp_session->sock_output;
	switch_sockaddr_t *local = rtp_session->local_addr;
	int i;

	if (ice->controlling_failover_state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) return SWITCH_TRUE;
	if (ice == &rtp_session->rtcp_ice && rtp_session->rtcp_sock_output) {
		socket = rtp_session->rtcp_sock_input;
		output = rtp_session->rtcp_sock_output;
		local = rtp_session->rtcp_local_addr;
	}
	if (!socket) socket = output;
	if (!socket || !local || !ice->addr || ice->selected_pair_check_socket != socket ||
		ice->selected_pair_check_local_port != switch_sockaddr_get_port(local) ||
		ice->selected_pair_check_local_family != switch_sockaddr_get_family(local)) return SWITCH_FALSE;
	for (i = 0; i < ice->selected_pair_check_count; i++) {
		if (ice->selected_pair_check_controlling[i] && ice->selected_pair_check_remote_addr[i] &&
			switch_cmp_addr(ice->selected_pair_check_remote_addr[i], ice->addr, SWITCH_FALSE)) return SWITCH_TRUE;
	}
	return SWITCH_FALSE;
}

/* Replace only this component's transaction; a role-retaining repair must not
 * cancel another component or turn a provisional nomination into an addr-less ice_out. */
static void ice_controlling_lock_retry(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice,
	int candidate_idx, switch_time_t now)
{
	switch_rtp_ice_controlling_failover_state_t state = ice->controlling_failover_state;
	switch_bool_t nominate;
	switch_time_t candidate_us = ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE ?
		now : ice->controlling_failover_candidate_us;
	char *transaction;
	int family = AF_UNSPEC;

	if (state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) {
		candidate_idx = ice->controlling_failover_idx;
	} else if (ice_restart_check_ready(rtp_session, ice, candidate_idx, now)) {
		state = SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING;
	} else if (ice_controlling_startup_ready(rtp_session, ice)) {
		state = SWITCH_RTP_ICE_CONTROLLING_STARTUP_NOMINATING;
	}
	/* New bootstrap nominations retain the existing address/family admission. */
	if (ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE &&
		state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE &&
		(!ice->ice_params || candidate_idx < 0 || candidate_idx >= ice->ice_params->cand_idx[ice->proto] ||
		 !ice_remote_ip_is_acceptable(rtp_session, ice->ice_params->cands[candidate_idx][ice->proto].con_addr,
			"udp", &family) || !rtp_session->local_addr ||
		 family != switch_sockaddr_get_family(rtp_session->local_addr))) {
		switch_rtp_pvt_ice_role_conflict_cancel(ice);
		return;
	}
	switch_rtp_pvt_ice_role_conflict_cancel(ice);
	if (state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) {
		ice_out(rtp_session, ice, SWITCH_TRUE);
		return;
	}
	/* Reuse the existing state's eligibility and nomination/commit machinery. */
	if (!ice->ice_params || candidate_idx < 0 || candidate_idx >= ice->ice_params->cand_idx[ice->proto]) return;
	ice->controlling_failover_idx = candidate_idx;
	ice->controlling_failover_candidate_us = candidate_us;
	nominate = state != SWITCH_RTP_ICE_CONTROLLING_FAILOVER_PROBING;
	transaction = nominate ? ice->controlling_failover_nomination_id : ice->controlling_failover_probe_id;
	if (ice_send_controlling_check(rtp_session, ice, candidate_idx, nominate,
		transaction, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS) {
		ice->controlling_failover_state = state;
		ice->controlling_failover_started_us = now;
		ice->controlling_failover_sent_us = now;
		ice->controlling_failover_attempts = 1;
	} else {
		ice_controlling_failover_reset(ice, SWITCH_TRUE);
	}
}

static void handle_ice_at(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice, void *data, switch_size_t len, switch_time_t packet_now)
{
	switch_stun_packet_t *packet;
	switch_stun_packet_attribute_t *attr;
	void *end_buf;
	char username[STUN_USERNAME_MAX_SIZE] = { 0 };
	unsigned char buf[1500] = { 0 };
	switch_size_t cpylen = len;
	int xlen = 0;
	int ok = 1;
	uint32_t *pri = NULL;
	int is_rtcp = ice == &rtp_session->rtcp_ice;
	switch_channel_t *channel;
	int i;
	switch_sockaddr_t *from_addr = rtp_session->from_addr;
	switch_sockaddr_t *response_local_addr = rtp_session->local_addr;
	switch_socket_t *response_local_socket = rtp_session->sock_input;
	const char *from_host = NULL;
	switch_port_t from_port = 0;
	switch_port_t response_local_port = 0;
	int response_local_family = SWITCH_UNSPEC;
	char faddr_buf[80] = "";
	int got_use_candidate = 0;
	int got_use_candidate_covered = 0;
	int got_message_integrity = 0;
	int got_fingerprint = 0;
	int got_ice_controlled = 0;
	int got_ice_controlling = 0;
	int invalid_ice_role = 0;
	const char *peer_tie_breaker = NULL;
	uint32_t prflx_bootstrap_ms = 0;
	uint32_t stun_packet_len = 0;
	uint16_t raw_packet_type = 0;
	switch_bool_t provisional_ice = SWITCH_FALSE;
	switch_bool_t stun_auth_valid = SWITCH_FALSE;
	switch_bool_t stun_response_auth_valid = SWITCH_FALSE;
	switch_bool_t trusted_use_candidate = SWITCH_FALSE;
	switch_bool_t authenticated_vanilla_use_candidate = SWITCH_FALSE;
	switch_bool_t authenticated_current_request = SWITCH_FALSE;
	switch_bool_t authenticated_current_response = SWITCH_FALSE;
	switch_bool_t authoritative_dtls_tuple = SWITCH_FALSE;
	switch_bool_t controlling_startup_request = SWITCH_FALSE;
	switch_bool_t direct_username_match = SWITCH_FALSE;
	switch_bool_t recovering = SWITCH_FALSE;
	switch_rtp_recovery_nomination_proof_t nomination_proof = SWITCH_RTP_RECOVERY_NOMINATION_NONE;
	int response_candidate_idx = -1;
	int role_conflict_487 = 0;
	switch_bool_t role_conflict_sent_controlling = SWITCH_FALSE;
	switch_bool_t role_conflict_was_promoted = SWITCH_FALSE;
	switch_bool_t restart_response_sent_controlling = SWITCH_FALSE;

	if (is_rtcp) {
		from_addr = rtp_session->rtcp_from_addr;
		response_local_addr = rtp_session->rtcp_local_addr;
		response_local_socket = rtp_session->rtcp_sock_input;
	}

	from_host = switch_get_addr(faddr_buf, sizeof(faddr_buf), from_addr);
	from_port = switch_sockaddr_get_port(from_addr);
	if (response_local_addr) {
		response_local_port = switch_sockaddr_get_port(response_local_addr);
		response_local_family = switch_sockaddr_get_family(response_local_addr);
	}

	if (!switch_rtp_ready(rtp_session)) {
		return;
	}

	READ_INC(rtp_session);
	WRITE_INC(rtp_session);

	switch_mutex_lock(rtp_session->ice_mutex);

	if (!switch_rtp_ready(rtp_session) || ice->generation_invalidated ||
		zstr(ice->user_ice) || zstr(ice->ice_user)) {
		goto end;
	}

	if (cpylen > sizeof(buf)) {
		cpylen = sizeof(buf);
	}

	channel = switch_core_session_get_channel(rtp_session->session);
	recovering = channel && switch_channel_test_flag(channel, CF_RECOVERING) ? SWITCH_TRUE : SWITCH_FALSE;
	provisional_ice = ice->addr ? SWITCH_FALSE : SWITCH_TRUE;
	if (cpylen >= sizeof(switch_stun_packet_header_t)) {
		memcpy(&raw_packet_type, data, sizeof(raw_packet_type));
		raw_packet_type = ntohs(raw_packet_type);
	}
	if (raw_packet_type == SWITCH_STUN_BINDING_REQUEST && (ice->type & ICE_VANILLA)) {
		stun_auth_valid = switch_stun_packet_validate_auth(data, (uint32_t)cpylen, ice->pass) ? SWITCH_TRUE : SWITCH_FALSE;
	}
	if ((raw_packet_type == SWITCH_STUN_BINDING_RESPONSE ||
		raw_packet_type == SWITCH_STUN_BINDING_ERROR_RESPONSE) && (ice->type & ICE_VANILLA)) {
		stun_response_auth_valid = switch_stun_packet_validate_auth(data, (uint32_t)cpylen, ice->rpass) ? SWITCH_TRUE : SWITCH_FALSE;
	}
	if (raw_packet_type == SWITCH_STUN_BINDING_REQUEST) {
		prflx_bootstrap_ms = ice_prflx_bootstrap_ms(rtp_session, ice);
	}
	if (provisional_ice &&
		!((raw_packet_type == SWITCH_STUN_BINDING_REQUEST && prflx_bootstrap_ms && stun_auth_valid) ||
		  ((raw_packet_type == SWITCH_STUN_BINDING_RESPONSE ||
		    raw_packet_type == SWITCH_STUN_BINDING_ERROR_RESPONSE) && stun_response_auth_valid &&
		   (ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_STARTUP_NOMINATING ||
		    ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING)))) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
			"ICE peer-reflexive bootstrap: rejected unvalidated %s STUN packet from %s:%d (bootstrap:%u request_auth:%d response_auth:%d state:%d)\n",
			rtp_type(rtp_session), from_host, from_port, prflx_bootstrap_ms, stun_auth_valid,
			stun_response_auth_valid, ice->controlling_failover_state);
		goto end;
	}

	memcpy(buf, data, cpylen);
	packet = switch_stun_packet_parse(buf, (uint32_t)cpylen);
	if (!packet) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Invalid STUN/ICE packet received %ld bytes\n", (long)cpylen);
		goto end;

	}

	rtp_session->last_stun = switch_micro_time_now();

	if (!rtp_session->first_stun) {
		rtp_session->first_stun = rtp_session->last_stun;
	}

	calc_elapsed(rtp_session, ice);

	stun_packet_len = sizeof(switch_stun_packet_header_t) + packet->header.length;
	if (stun_packet_len > cpylen) {
		stun_packet_len = (uint32_t)cpylen;
	}
	end_buf = buf + stun_packet_len;

	switch_stun_packet_first_attribute(packet, attr);
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG8, "%s STUN PACKET TYPE: %s\n",
					  rtp_type(rtp_session), switch_stun_value_to_name(SWITCH_STUN_TYPE_PACKET_TYPE, packet->header.type));
	do {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG8, "|---: %s STUN ATTR %d %x %s\n", rtp_type(rtp_session), attr->type, attr->type,
						  switch_stun_value_to_name(SWITCH_STUN_TYPE_ATTRIBUTE, attr->type));

		switch (attr->type) {
		case SWITCH_STUN_ATTR_USE_CAND:
			got_use_candidate = 1;
			if (!got_message_integrity) {
				got_use_candidate_covered = 1;
			}
			break;
		case SWITCH_STUN_ATTR_MESSAGE_INTEGRITY:
			got_message_integrity = 1;
			break;
		case SWITCH_STUN_ATTR_FINGERPRINT:
			got_fingerprint = 1;
			break;
		case SWITCH_STUN_ATTR_CONTROLLED:
			if (attr->length == 8) {
				got_ice_controlled++;
				if (!got_message_integrity) {
					peer_tie_breaker = attr->value;
				}
			} else {
				invalid_ice_role = 1;
			}
			break;
		case SWITCH_STUN_ATTR_CONTROLLING:
			if (attr->length == 8) {
				got_ice_controlling++;
				if (!got_message_integrity) {
					peer_tie_breaker = attr->value;
				}
			} else {
				invalid_ice_role = 1;
			}
			break;
		case SWITCH_STUN_ATTR_ERROR_CODE:
			{
				switch_stun_error_code_t *err = (switch_stun_error_code_t *) attr->value;
				uint32_t code = (err->code * 100) + err->number;

				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "%s got %s stun binding response %u\n",
								  rtp_session_name(rtp_session),
								  rtp_type(rtp_session),
								  code
								  );

				if ((ice->type & ICE_VANILLA) && code == 487) {
					role_conflict_487 = 1;
				}

			}
			break;
		case SWITCH_STUN_ATTR_MAPPED_ADDRESS:
			{
				char ip[50];
				uint16_t port;
				switch_stun_packet_attribute_get_mapped_address(attr, ip, sizeof(ip), &port);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG8, "|------: %s:%d\n", ip, port);
			}
			break;
		case SWITCH_STUN_ATTR_XOR_MAPPED_ADDRESS:
			{
				char ip[50];
				uint16_t port;
				switch_stun_packet_attribute_get_xor_mapped_address(attr, &packet->header, ip, sizeof(ip), &port);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG8, "|------: %s:%d\n", ip, port);
			}
			break;
		case SWITCH_STUN_ATTR_USERNAME:
			{
				if (attr->length >= sizeof(username)) {
					goto end;
				}
				switch_stun_packet_attribute_get_username(attr, username, sizeof(username));
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG8, "|------: %s\n", username);
			}
			break;

		case SWITCH_STUN_ATTR_PRIORITY:
			{
				uint32_t priority = 0;
				pri = (uint32_t *) attr->value;
				priority = ntohl(*pri);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG8, "|------: %u\n", priority);
				ok = priority == ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].priority;
			}
			break;
		}

		if (!switch_stun_packet_next_attribute(attr, end_buf)) {
			break;
		}

		xlen += 4 + switch_stun_attribute_padded_length(attr);
	} while (xlen <= packet->header.length);

	if (invalid_ice_role) {
		goto end;
	}

	if ((raw_packet_type == SWITCH_STUN_BINDING_RESPONSE ||
		raw_packet_type == SWITCH_STUN_BINDING_ERROR_RESPONSE) && ice->ice_params) {
		for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; ++i) {
			if (ice_candidate_matches_addr(&ice->ice_params->cands[i][ice->proto], from_host, from_port)) {
				response_candidate_idx = i;
				break;
			}
		}
	}

	if (raw_packet_type == SWITCH_STUN_BINDING_ERROR_RESPONSE) {
		switch_bool_t authenticated_error = stun_response_auth_valid && got_message_integrity && got_fingerprint ?
			SWITCH_TRUE : SWITCH_FALSE;

		if (ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING &&
			(!ice_restart_check_ready(rtp_session, ice, ice->controlling_failover_idx, packet_now) ||
			 switch_rtp_pvt_controlling_failover_timer_action(ice->controlling_failover_state,
				ice->controlling_failover_started_us, ice->controlling_failover_sent_us,
				ice->controlling_failover_attempts, packet_now) == SWITCH_RTP_ICE_CONTROLLING_TIMER_EXPIRE)) {
			ice_controlling_failover_reset(ice, SWITCH_TRUE);
			goto end;
		}

		if (!role_conflict_487 || !switch_rtp_pvt_ice_role_conflict_response_matches(ice, from_addr,
			response_candidate_idx, packet->header.id, authenticated_error,
			response_local_socket, response_local_port, response_local_family,
			&role_conflict_sent_controlling)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
				"Ignoring unauthenticated or unmatched %s STUN error response from %s:%u\n",
				rtp_type(rtp_session), from_host, from_port);
			goto end;
		}

		if (rtp_session->controlling_lock.enabled) {
			if (!ice_controlling_lock_conflict(rtp_session, ice, packet_now)) goto end;
			/* Keep the maximum tie and the candidate-bound nomination owner. */
			ice_controlling_lock_retry(rtp_session, ice, response_candidate_idx, packet_now);
			goto end;
		}

		role_conflict_was_promoted = ice->promoted_to_controlling ? SWITCH_TRUE : SWITCH_FALSE;
		switch_rtp_pvt_ice_role_conflict_cancel(&rtp_session->ice);
		switch_rtp_pvt_ice_role_conflict_cancel(&rtp_session->rtcp_ice);
		switch_rtp_pvt_ice_role_conflict_rotate_tie_breaker(rtp_session->ice_tie_breaker);
		switch_rtp_pvt_ice_role_conflict_apply(&rtp_session->ice, role_conflict_sent_controlling);
		switch_rtp_pvt_ice_role_conflict_apply(&rtp_session->rtcp_ice, role_conflict_sent_controlling);
		/* A role-conflict response is allowed to mutate role state only after
		 * authentication and exact transaction/transport matching above.  Apply
		 * the role carried by the matched request, not mutable current state. */
		if (role_conflict_sent_controlling && role_conflict_was_promoted) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
				"%s STUN got authenticated role-conflict 487 after fallback promotion; reverting to CONTROLLED\n",
				rtp_type(rtp_session));
		} else if (!role_conflict_sent_controlling) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
				"%s STUN authenticated role-conflict 487; changing role to CONTROLLING\n", rtp_type(rtp_session));
		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
				"%s STUN authenticated role-conflict 487; changing role to CONTROLLED\n", rtp_type(rtp_session));
		}
		goto end;
	}

	if (raw_packet_type == SWITCH_STUN_BINDING_REQUEST && got_use_candidate) {
		authenticated_vanilla_use_candidate = ((ice->type & ICE_VANILLA) && got_use_candidate_covered &&
			got_message_integrity && got_fingerprint && stun_auth_valid) ? SWITCH_TRUE : SWITCH_FALSE;
		trusted_use_candidate = (!(ice->type & ICE_VANILLA) || authenticated_vanilla_use_candidate) ? SWITCH_TRUE : SWITCH_FALSE;
	}

	if (raw_packet_type == SWITCH_STUN_BINDING_REQUEST && !zstr(username) && !icecmp(username, ice)) {
		direct_username_match = SWITCH_TRUE;
	}
	authenticated_current_request = raw_packet_type == SWITCH_STUN_BINDING_REQUEST && direct_username_match &&
		got_message_integrity && got_fingerprint && stun_auth_valid ? SWITCH_TRUE : SWITCH_FALSE;
	authenticated_current_response = raw_packet_type == SWITCH_STUN_BINDING_RESPONSE &&
		stun_response_auth_valid && got_message_integrity && got_fingerprint ? SWITCH_TRUE : SWITCH_FALSE;
	if (rtp_session->controlling_lock.enabled) {
		if (!ice_controlling_lock_check(rtp_session, packet_now, -1)) goto end;
		if (raw_packet_type == SWITCH_STUN_BINDING_REQUEST && got_ice_controlling) {
			uint8_t response_buf[128] = { 0 };
			switch_stun_packet_t *response;
			switch_stun_packet_attribute_t *error;
			switch_socket_t *output = is_rtcp ? rtp_session->rtcp_sock_output : rtp_session->sock_output;
			switch_size_t response_bytes;
			int candidate_idx, candidate_family = AF_UNSPEC;
			switch_bool_t new_request;

			if (!authenticated_current_request || got_ice_controlling != 1 || got_ice_controlled ||
				!peer_tie_breaker || !pri || !ntohl(*pri) || !output) goto end;
			candidate_idx = ice_find_candidate_by_addr(ice, from_host, from_port);
			/* An eligible observed tuple may resolve roles before peer-reflexive learning.
			 * Answering a conflict does not authorize candidate selection or nomination. */
			if (candidate_idx < 0 && (!response_local_addr ||
				switch_sockaddr_get_family(from_addr) != switch_sockaddr_get_family(response_local_addr) ||
				!ice_remote_ip_is_acceptable(rtp_session, from_host, "udp", &candidate_family))) goto end;
			new_request = ice_controlling_lock_request_is_new(rtp_session, ice, packet->header.id, packet_now);
			if (new_request && !ice_controlling_lock_conflict(rtp_session, ice, packet_now)) goto end;
			response = switch_stun_packet_build_header(SWITCH_STUN_BINDING_ERROR_RESPONSE, packet->header.id, response_buf);
			error = (switch_stun_packet_attribute_t *)(response_buf + sizeof(response->header));
			error->type = htons(SWITCH_STUN_ATTR_ERROR_CODE);
			error->length = htons(4);
			error->value[2] = 4;
			error->value[3] = 87;
			response->header.length = htons(8);
			switch_stun_packet_attribute_add_integrity(response, ice->pass);
			switch_stun_packet_attribute_add_fingerprint(response);
			response_bytes = switch_stun_packet_length(response);
			switch_socket_sendto(output, from_addr, 0, (void *)response, &response_bytes);
			/* Neither a known crossing check nor an unlisted competitor owns our pending check. */
			if (new_request && candidate_idx >= 0 && !ice_controlling_lock_check_pending(rtp_session, ice)) {
				ice_controlling_lock_retry(rtp_session, ice, candidate_idx, packet_now);
			}
			goto end;
		}
	}
	authoritative_dtls_tuple = !is_rtcp && rtp_session->dtls &&
		rtp_session->dtls->preserve_restart_migrated ? SWITCH_TRUE : SWITCH_FALSE;
	if (authoritative_dtls_tuple &&
		((raw_packet_type == SWITCH_STUN_BINDING_REQUEST && !authenticated_current_request) ||
		 (raw_packet_type == SWITCH_STUN_BINDING_RESPONSE && !authenticated_current_response) ||
		 (raw_packet_type != SWITCH_STUN_BINDING_REQUEST &&
		  raw_packet_type != SWITCH_STUN_BINDING_RESPONSE))) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
			"ICE restart ignoring stale or non-request STUN traffic after authenticated tuple migration from %s:%d\n",
			from_host, from_port);
		goto end;
	}
	if (!is_rtcp && rtp_session->dtls && rtp_session->dtls->preserve_restart_pending &&
		authenticated_current_request) {
		ok = 1;
	}
	if (ice_restart_pending(rtp_session, ice)) {
		int restart_idx, candidate_family = AF_UNSPEC;
		switch_bool_t learning_open = ice_restart_ready(rtp_session, ice, packet_now);
		switch_bool_t controlling = !(ice->type & ICE_CONTROLLED);
		switch_stun_packet_t *response;
		uint8_t response_buf[128] = { 0 };
		switch_size_t response_bytes;

		if (raw_packet_type == SWITCH_STUN_BINDING_RESPONSE) {
			ice_controlling_failover_handle_response(rtp_session, ice, from_addr, response_candidate_idx,
				packet->header.id, stun_response_auth_valid, response_local_socket,
				response_local_port, response_local_family, packet_now);
			goto end;
		}
		if (!authenticated_current_request || !pri || !ntohl(*pri) || !response_local_addr ||
			switch_sockaddr_get_family(from_addr) != switch_sockaddr_get_family(response_local_addr) ||
			!ice_remote_ip_is_acceptable(rtp_session, from_host, "udp", &candidate_family) ||
			!peer_tie_breaker || got_ice_controlled + got_ice_controlling != 1) {
			goto end;
		}
		if ((controlling && got_ice_controlling) || (!controlling && got_ice_controlled)) {
			int tie_cmp = memcmp(rtp_session->ice_tie_breaker, peer_tie_breaker, 8);

			if ((controlling && tie_cmp >= 0) || (!controlling && tie_cmp < 0)) {
				switch_stun_packet_attribute_t *error;

				response = switch_stun_packet_build_header(SWITCH_STUN_BINDING_ERROR_RESPONSE, packet->header.id, response_buf);
				error = (switch_stun_packet_attribute_t *)(response_buf + sizeof(response->header));
				error->type = htons(SWITCH_STUN_ATTR_ERROR_CODE);
				error->length = htons(4);
				error->value[2] = 4;
				error->value[3] = 87;
				response->header.length = htons(8);
				switch_stun_packet_attribute_add_integrity(response, ice->pass);
				switch_stun_packet_attribute_add_fingerprint(response);
				response_bytes = switch_stun_packet_length(response);
				switch_socket_sendto(rtp_session->sock_output, from_addr, 0, (void *)response, &response_bytes);
				goto end;
			}
			switch_rtp_pvt_ice_role_conflict_cancel(&rtp_session->ice);
			switch_rtp_pvt_ice_role_conflict_cancel(&rtp_session->rtcp_ice);
			switch_rtp_pvt_ice_role_conflict_apply(&rtp_session->ice, controlling);
			switch_rtp_pvt_ice_role_conflict_apply(&rtp_session->rtcp_ice, controlling);
		}
		restart_idx = ice_find_candidate_by_addr(ice, from_host, from_port);
		if (!ice_restart_check_ready(rtp_session, ice, restart_idx, packet_now)) goto end;
		if (ice->type & ICE_CONTROLLED) {
			/* Connectivity checks need a response before the controlling peer can nominate. */
			if (!got_ice_controlling || got_ice_controlled) {
				goto end;
			}
			if (got_use_candidate) {
				if (!authenticated_vanilla_use_candidate) goto end;
				if (learning_open) {
					restart_idx = ice_note_authenticated_prflx_candidate(rtp_session, ice, from_host, from_port,
						ntohl(*pri), authenticated_current_request, SWITCH_FALSE);
					if (restart_idx < 0) {
						restart_idx = switch_rtp_pvt_reuse_pending_startup_prflx_candidate(rtp_session, ice,
							from_host, from_port, ntohl(*pri));
					}
				}
				if (restart_idx < 0) goto end;
				ice_controlling_bootstrap_commit(rtp_session, ice, restart_idx, packet_now);
				if (ice->initializing) goto end;
			}
		} else if (!got_ice_controlled || got_ice_controlling || got_use_candidate) {
			goto end;
		}
		if (!(ice->type & ICE_CONTROLLED)) {
			ice_controlling_failover_tick(rtp_session, ice, packet_now);
			if (learning_open) {
				restart_idx = ice_controlling_bootstrap_note_candidate(rtp_session, ice, from_host, from_port,
					ntohl(*pri), authenticated_current_request, packet_now);
			} else if (ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) {
				ice->controlling_failover_idx = restart_idx;
				ice->controlling_failover_candidate_us = packet_now;
			} else if (restart_idx != ice->controlling_failover_idx) {
				restart_idx = -1;
			}
		}
		/* Answer valid checks independently of whether this pair can be nominated. */
		response = switch_stun_packet_build_header(SWITCH_STUN_BINDING_RESPONSE, packet->header.id, response_buf);
		switch_stun_packet_attribute_add_xor_binded_address(response, (char *)from_host, from_port, from_addr->family);
		switch_stun_packet_attribute_add_integrity(response, ice->pass);
		switch_stun_packet_attribute_add_fingerprint(response);
		response_bytes = switch_stun_packet_length(response);
		switch_socket_sendto(rtp_session->sock_output, from_addr, 0, (void *)response, &response_bytes);
		if (!(ice->type & ICE_CONTROLLED) && restart_idx >= 0 &&
			ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) {
			if (ice_send_controlling_check(rtp_session, ice, restart_idx, SWITCH_TRUE,
				ice->controlling_failover_nomination_id, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS) {
				ice->controlling_failover_state = SWITCH_RTP_ICE_CONTROLLING_RESTART_NOMINATING;
				ice->controlling_failover_started_us = packet_now;
				ice->controlling_failover_sent_us = packet_now;
				ice->controlling_failover_attempts = 1;
			} else {
				ice_controlling_failover_reset(ice, SWITCH_TRUE);
			}
		}
		goto end;
	}
	controlling_startup_request = provisional_ice && authenticated_current_request && pri &&
		got_ice_controlled && !got_ice_controlling &&
		rtp_session->elapsed_stun <= prflx_bootstrap_ms && ice_controlling_startup_ready(rtp_session, ice) ?
		SWITCH_TRUE : SWITCH_FALSE;
	nomination_proof = switch_rtp_pvt_recovery_dtls_nomination_proof(authenticated_vanilla_use_candidate, direct_username_match);

	if ((ice->type & ICE_GOOGLE_JINGLE) && ok) {
		ok = !strcmp(ice->user_ice, username);
	}

	if (packet->header.type != SWITCH_STUN_BINDING_REQUEST && packet->header.type != SWITCH_STUN_BINDING_RESPONSE) {
		goto end;
	}

	if ((ice->type & ICE_VANILLA)) {
		if (!ok) ok = !memcmp(packet->header.id, ice->last_sent_id, 12);

		if (packet->header.type == SWITCH_STUN_BINDING_RESPONSE) {
			if (!is_rtcp && rtp_session->dtls && rtp_session->dtls->preserve_restart_pending) {
				switch_bool_t committed = SWITCH_FALSE;

				if (ice_controlling_failover_handle_response(rtp_session, ice, from_addr,
					response_candidate_idx, packet->header.id, authenticated_current_response,
					response_local_socket, response_local_port, response_local_family, packet_now)) {
					goto end;
				}

				if (response_candidate_idx > -1 && authenticated_current_response &&
					ice_selected_pair_response_matches(ice, packet->header.id, from_addr,
						response_local_socket, response_local_port, response_local_family,
						SWITCH_TRUE, &restart_response_sent_controlling) &&
					restart_response_sent_controlling) {
					committed = dtls_preserved_restart_commit(rtp_session, ice, rtp_session->dtls,
						response_candidate_idx, from_addr, packet_now);
				}
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
					"ICE restart preserving in-progress DTLS tuple, %s STUN response from %s:%d\n",
					committed ? "committed authenticated nomination" : "ignored non-nominating or unmatched",
					from_host, from_port);
				goto end;
			}
			if (ice_controlling_failover_handle_response(rtp_session, ice, from_addr, response_candidate_idx,
				packet->header.id, authenticated_current_response, response_local_socket, response_local_port,
				response_local_family, packet_now)) {
				goto end;
			}
			if (authoritative_dtls_tuple) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
					"ICE restart ignoring unmatched or non-nominating STUN response while tuple is authoritative from %s:%d\n",
					from_host, from_port);
				goto end;
			}

			ok = 1;

			if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
				rtp_session->ice.rready = 1;
				rtp_session->rtcp_ice.rready = 1;
			} else {
				ice->rready = 1;
			}


			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG6, "Received %s STUN Binding Response from %s:%d\n", rtp_type(rtp_session), from_host, from_port);

			if (ice->ice_params) {
				for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; i++) {
					if (ice_candidate_matches_addr(&ice->ice_params->cands[i][ice->proto], from_host, from_port)) {
						int is_relay = 0;

						ice->ice_params->cands[i][ice->proto].responsive = 1;
						if (ice_candidate_is_relay(&ice->ice_params->cands[i][ice->proto])) {
							is_relay = 1;
						}

						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "Marked %s ICE candidate %s:%d as responsive (is_relay: %d)\n", rtp_type(rtp_session), ice->ice_params->cands[i][ice->proto].con_addr, ice->ice_params->cands[i][ice->proto].con_port, is_relay);

						if (!ice->cand_responsive && ice->addr && !switch_cmp_addr(from_addr, ice->addr, SWITCH_FALSE) && (!is_relay || rtp_session->elapsed_stun >= 1000) &&
							!ice_should_preserve_active_dtls_tuple(rtp_session, ice, is_rtcp ? rtp_session->rtcp_dtls : rtp_session->dtls, is_rtcp) &&
							!switch_rtp_pvt_should_guard_recovery_dtls_tuple(ice->addr, from_addr,
								is_rtcp ? (rtp_session->rtcp_dtls ? rtp_session->rtcp_dtls->state : DS_OFF) :
									(rtp_session->dtls ? rtp_session->dtls->state : DS_OFF),
								is_rtcp ? SWITCH_TRUE : SWITCH_FALSE, recovering,
								ice->ice_params->cands[i][ice->proto].use_candidate ?
									SWITCH_RTP_RECOVERY_NOMINATION_PERSISTED : SWITCH_RTP_RECOVERY_NOMINATION_NONE)) {
							switch_channel_t *channel = NULL;
							char ice_cur_buf[80] = "";
							const char *ice_cur_host = switch_get_addr(ice_cur_buf, sizeof(ice_cur_buf), ice->addr);
							uint16_t ice_cur_port = switch_sockaddr_get_port(ice->addr);

							if (rtp_session->session) {
								channel = switch_core_session_get_channel(rtp_session->session);
							}

							ice->missed_count = 0;
						ice->rready = 1;

							ice->ice_params->chosen[ice->proto] = i;

							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE,
											  "On candidate responsive auto changing %s stun/%s/dtls port from %s:%u "
											  "to %s:%u idx:%d\n",
											  rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp", ice_cur_host,
											  ice_cur_port, from_host, from_port, i);

							switch_channel_set_flag(channel, CF_VIDEO_REFRESH_REQ);
							switch_core_media_gen_key_frame(rtp_session->session);

							switch_rtp_change_ice_dest(rtp_session, ice, from_host, from_port);

							ice->last_ok = switch_micro_time_now();
						}

						if (ice_candidate_matches_addr(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto], from_host, from_port)) {
							ice->cand_responsive = 1;
							ice->initializing = 0;
							if (!ice->first_responsive_us) {
								ice->first_responsive_us = switch_micro_time_now();
							}
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "Chosen %s ICE candidate %s:%d is responsive (is_relay: %d)\n", rtp_type(rtp_session), ice->ice_params->cands[i][ice->proto].con_addr, ice->ice_params->cands[i][ice->proto].con_port, is_relay);
						}
					}
				}
			}
		}
			

		if (!provisional_ice && !ok && ice == &rtp_session->ice && rtp_session->rtcp_ice.ice_params && pri &&
			*pri == rtp_session->rtcp_ice.ice_params->cands[rtp_session->rtcp_ice.ice_params->chosen[1]][1].priority) {
			ice = &rtp_session->rtcp_ice;
			ok = 1;
		}

		if (!zstr(username)) {
			if (direct_username_match) {
				ok = 1;
			} else if(!provisional_ice && !zstr(rtp_session->rtcp_ice.user_ice) && !icecmp(username, &rtp_session->rtcp_ice)) {
				ice = &rtp_session->rtcp_ice;
				ok = 1;
			}
		}
		if (provisional_ice) {
			ok = direct_username_match && pri &&
				(!ice->prflx_bootstrap_require_use_candidate || got_use_candidate || controlling_startup_request);
		}

		if (ok && !provisional_ice) {
			ice->missed_count = 0;
		} else if (!provisional_ice) {
			switch_rtp_ice_t *icep[2] = { &rtp_session->ice, &rtp_session->rtcp_ice };
			switch_port_t port = 0;
			char *host = NULL;

			if (rtp_session->elapsed_stun > STUN_TOO_LONG && pri) {
				int i, j;
				uint32_t old;
				const char *old_host, *err = NULL;
				char bufb[50];
				char adj_port[6];
				switch_channel_t *channel = NULL;


				ice->missed_count++;


				if (rtp_session->session) {
					channel = switch_core_session_get_channel(rtp_session->session);
				}

				for (j = 0; j < 2; j++) {
					if (!icep[j] || !icep[j]->ice_params) {
						continue;
					}
					for (i = 0; i < icep[j]->ice_params->cand_idx[icep[j]->proto]; i++) {
						if (icep[j]->ice_params &&  icep[j]->ice_params->cands[i][icep[j]->proto].priority == *pri) {
							if (j == IPR_RTP && rtp_session->dtls &&
								(rtp_session->dtls->preserve_restart_pending ||
								 rtp_session->dtls->preserve_restart_migrated)) {
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
									"ICE restart preserving in-progress DTLS tuple, ignoring missed-candidate fallback from %s:%d\n",
								from_host, from_port);
								continue;
							}
							if (j == IPR_RTP && switch_rtp_pvt_should_guard_recovery_dtls_tuple(icep[j]->addr, from_addr,
								rtp_session->dtls ? rtp_session->dtls->state : DS_OFF, SWITCH_FALSE, recovering,
								nomination_proof == SWITCH_RTP_RECOVERY_NOMINATION_AUTHENTICATED_CURRENT ? nomination_proof :
									(icep[j]->ice_params->cands[i][icep[j]->proto].use_candidate ?
										SWITCH_RTP_RECOVERY_NOMINATION_PERSISTED : SWITCH_RTP_RECOVERY_NOMINATION_NONE))) {
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
									"ICE preserving recovery DTLS restart tuple, ignoring missed-candidate fallback from %s:%d\n",
									from_host, from_port);
								continue;
							}

							if (j == IPR_RTP) {
								icep[j]->ice_params->chosen[j] = i;
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO, "Change candidate index to %d\n", i);
							}

							ice = icep[j];
							ok = 1;

							if (j != IPR_RTP) {
								break;
							}

							old = rtp_session->remote_port;

							old_host = switch_get_addr(bufb, sizeof(bufb), rtp_session->remote_addr);

							host = ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_addr;
							port = ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port;

							if (!host || !port) {
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Error setting remote host!\n");
								goto end;
							}

							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO,
											  "%s ICE Auto Changing port from %s:%u to %s:%u\n", rtp_type(rtp_session), old_host, old, host, port);


							if (channel) {
								switch_channel_set_variable(channel, "remote_media_ip_reported", switch_channel_get_variable(channel, "remote_media_ip"));
								switch_channel_set_variable(channel, "remote_media_ip", host);
								switch_channel_set_variable(channel, "rtp_auto_adjust_ip", host);
								switch_snprintf(adj_port, sizeof(adj_port), "%u", port);
								switch_channel_set_variable(channel, "remote_media_port_reported", switch_channel_get_variable(channel, "remote_media_port"));
								switch_channel_set_variable(channel, "remote_media_port", adj_port);
								switch_channel_set_variable(channel, "rtp_auto_adjust_port", adj_port);
								switch_channel_set_variable(channel, "rtp_auto_candidate_adjust", "true");
							}
							rtp_session->auto_adj_used = 1;


							switch_rtp_set_remote_address(rtp_session, host, port, 0, SWITCH_FALSE, &err);
							if (switch_sockaddr_info_get(&ice->addr, host, SWITCH_UNSPEC, port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS ||
								!ice->addr) {
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Error setting remote host!\n");
								goto end;
							}

							if ((rtp_session->rtp_bugs & RTP_BUG_ALWAYS_AUTO_ADJUST)) {
								switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_AUTOADJ);
							} else {
								switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_AUTOADJ);
							}

						}
					}
				}
			}
		}
	}

	if (!provisional_ice && ice->missed_count > 5 && !(ice->type & ICE_GOOGLE_JINGLE)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "missed too many: %d, looking for new ICE dest.\n",
						  ice->missed_count);
		ice->rready = 0;
		ice->cand_responsive = 0;
		ok = 1;
	}

	if (ok) {
		const char *host2 = NULL;
		switch_port_t port2 = 0;
		char buf2[80] = "";

		if (packet->header.type == SWITCH_STUN_BINDING_REQUEST) {
			uint8_t stunbuf[RTP_STUN_PACKET_SIZE];
			switch_stun_packet_t *rpacket;
			const char *remote_ip;
			switch_size_t bytes;
			char ipbuf[50];
			switch_socket_t *sock_output = rtp_session->sock_output;
			uint8_t do_adj = 0;
			switch_time_t now = switch_micro_time_now();
			switch_sockaddr_t *prflx_ice_addr = NULL;
			switch_sockaddr_t *prflx_dtls_addr = NULL;
			int cmp = 0;
			int same_host = 0;
			int cur_idx = -1, is_relay = 0, is_responsive = 0, use_candidate = 0;
			int failover_candidate_idx = -1;
			int startup_nomination_idx = -1;
			uint32_t mid_call_failover_ms = 0;
			uint32_t nomination_age_ms = 0;
			uint32_t nomination_fresh_ms = 0;
			uint32_t prflx_age_ms = 0;
			uint32_t prflx_priority = 0;
			switch_bool_t dtls_ready = SWITCH_FALSE;
			switch_bool_t fresh_nomination = SWITCH_FALSE;
			switch_bool_t nominated_media_recent = SWITCH_FALSE;
			switch_bool_t media_unhealthy = SWITCH_FALSE;
			switch_bool_t mid_call_failover = SWITCH_FALSE;
			switch_bool_t prflx_addr_ok = SWITCH_FALSE;
			switch_bool_t prflx_bootstrap_installed = SWITCH_FALSE;
			switch_bool_t restart_prflx_allowed = SWITCH_FALSE;
			switch_bool_t guard_recovery_dtls_tuple = SWITCH_FALSE;
			switch_bool_t guard_recovery_nomination = SWITCH_FALSE;
			switch_dtls_t *dtls = is_rtcp ? rtp_session->rtcp_dtls : rtp_session->dtls;
			switch_bool_t preserved_restart_active = !is_rtcp && dtls &&
				(dtls->preserve_restart_pending || dtls->preserve_restart_migrated) ?
				SWITCH_TRUE : SWITCH_FALSE;
			switch_bool_t valid_preserved_request_role = (ice->type & ICE_CONTROLLED) &&
				got_ice_controlling && !got_ice_controlled ? SWITCH_TRUE : SWITCH_FALSE;

			if (is_rtcp) {
				sock_output = rtp_session->rtcp_sock_output;
			}

			if (!provisional_ice) {
				if (!ice->ready) {
					ice->ready = 1;
				}
				switch_channel_clear_flag(channel, CF_NO_ICE);
			}
			memset(stunbuf, 0, sizeof(stunbuf));
			rpacket = switch_stun_packet_build_header(SWITCH_STUN_BINDING_RESPONSE, packet->header.id, stunbuf);

			if ((ice->type & ICE_GOOGLE_JINGLE)) {
				switch_stun_packet_attribute_add_username(rpacket, username, (uint16_t)strlen(username));
			}

			remote_ip = switch_get_addr(ipbuf, sizeof(ipbuf), from_addr);

			switch_stun_packet_attribute_add_xor_binded_address(rpacket, (char *) remote_ip, switch_sockaddr_get_port(from_addr), from_addr->family);

			if ((ice->type & ICE_VANILLA)) {
				switch_stun_packet_attribute_add_integrity(rpacket, ice->pass);
				switch_stun_packet_attribute_add_fingerprint(rpacket);
			}

			bytes = switch_stun_packet_length(rpacket);

			guard_recovery_nomination = switch_rtp_pvt_should_guard_recovery_dtls_tuple(ice->addr, from_addr,
				dtls ? dtls->state : DS_OFF, is_rtcp ? SWITCH_TRUE : SWITCH_FALSE, recovering, nomination_proof);

			if (got_use_candidate && !provisional_ice &&
				(!guard_recovery_nomination || preserved_restart_active)) {
				uint32_t mid_call_failover_ms = 0;
				uint32_t nomination_age_ms = 0;
				uint32_t nomination_fresh_ms = 0;
				uint32_t pre_dtls_prflx_bootstrap_ms = 0;
				switch_bool_t allow_mid_call_failover = SWITCH_FALSE;
				switch_bool_t peer_candidate = SWITCH_FALSE;
				switch_bool_t fresh_nomination = SWITCH_FALSE;
				switch_bool_t nominated_media_recent = SWITCH_FALSE;
				switch_bool_t media_unhealthy = SWITCH_FALSE;
				switch_bool_t defer_to_prflx_bootstrap = SWITCH_FALSE;
				switch_bool_t preserve_dtls_tuple = SWITCH_FALSE;
				switch_bool_t preserved_restart_commit = SWITCH_FALSE;
				const char *active_host = NULL;
				switch_port_t active_port = 0;
				char active_buf[80] = "";
				int peer_candidate_idx = -1;

				if (ice->addr) {
					active_host = switch_get_addr(active_buf, sizeof(active_buf), ice->addr);
					active_port = switch_sockaddr_get_port(ice->addr);
				}

				for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; ++i) {
					if (ice_candidate_matches_addr(&ice->ice_params->cands[i][ice->proto], from_host, from_port)) {
						peer_candidate = SWITCH_TRUE;
						peer_candidate_idx = i;
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG6,
							"Got USE-CANDIDATE on %s cand %s:%d\n", rtp_type(rtp_session),
							ice->ice_params->cands[i][ice->proto].con_addr, ice->ice_params->cands[i][ice->proto].con_port);
					}
				}
				if (!is_rtcp && peer_candidate_idx < 0 && dtls && dtls->preserve_restart_pending &&
					authenticated_vanilla_use_candidate && direct_username_match &&
					valid_preserved_request_role && pri) {
					peer_candidate_idx = ice_note_authenticated_prflx_candidate(rtp_session, ice,
						from_host, from_port, ntohl(*pri), authenticated_current_request, SWITCH_FALSE);
					if (peer_candidate_idx > -1) {
						peer_candidate = SWITCH_TRUE;
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
							"ICE restart learned authenticated nominated peer-reflexive tuple %s:%d idx:%d\n",
							from_host, from_port, peer_candidate_idx);
					}
				}

				dtls_ready = dtls && dtls->state >= DS_READY && ice->ready;
				if (!is_rtcp && peer_candidate_idx > -1 && dtls &&
					dtls->preserve_restart_pending &&
					authenticated_vanilla_use_candidate && direct_username_match &&
					valid_preserved_request_role) {
					preserved_restart_commit = dtls_preserved_restart_commit(rtp_session, ice, dtls,
						peer_candidate_idx, from_addr, now);
				}
				if (!preserved_restart_active || preserved_restart_commit) {
					ice->rready = 1;
				}
				preserve_dtls_tuple = peer_candidate && active_host && !switch_cmp_addr(from_addr, ice->addr, SWITCH_FALSE) &&
					ice_should_preserve_active_dtls_tuple(rtp_session, ice, dtls, is_rtcp) ? SWITCH_TRUE : SWITCH_FALSE;

				if (!preserved_restart_active && peer_candidate_idx > -1 && !preserve_dtls_tuple && !preserved_restart_commit) {
					for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; ++i) {
						ice->ice_params->cands[i][ice->proto].use_candidate = 0;
					}
					ice->ice_params->cands[peer_candidate_idx][ice->proto].use_candidate = 1;
					ice->mid_call_nominated_idx = peer_candidate_idx;
					ice->mid_call_nominated_us = now;
				}

				/* Peer nominated after we self-promoted: yield, peer wins. */
				if (!preserved_restart_active && ice->promoted_to_controlling) {
					ice->type |= ICE_CONTROLLED;
					ice->promoted_to_controlling = 0;
					ice->nomination_fallback_enabled = 0;
					ice_controlling_failover_reset(ice, SWITCH_TRUE);
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
						"%s late peer USE-CANDIDATE after fallback promotion; reverting to CONTROLLED\n", rtp_type(rtp_session));
				}

				if (!is_rtcp && rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX] && dtls_ready && (ice->type & ICE_CONTROLLED)) {
					mid_call_failover_ms = ice_mid_call_failover_ms(rtp_session, ice);
					if (mid_call_failover_ms > 0) {
						media_unhealthy = rtp_session->elapsed_media >= mid_call_failover_ms || !ice->cand_responsive || !ice->rready;
					}
					if (peer_candidate && mid_call_failover_ms > 0 && ice->mid_call_nominated_us) {
						nomination_age_ms = (uint32_t)((now - ice->mid_call_nominated_us) / 1000);
						nomination_fresh_ms = mid_call_failover_ms > (UINT_MAX / 2) ? UINT_MAX : (mid_call_failover_ms * 2);
						fresh_nomination = ice->mid_call_nominated_idx == peer_candidate_idx && nomination_age_ms <= nomination_fresh_ms;
						nominated_media_recent = ice->inbound_media_idx == peer_candidate_idx && ice->inbound_media_us &&
							(uint32_t)((now - ice->inbound_media_us) / 1000) <= nomination_fresh_ms;
					}
					if (fresh_nomination && trusted_use_candidate &&
						((media_unhealthy && rtp_session->elapsed_stun >= mid_call_failover_ms) || nominated_media_recent || (authenticated_vanilla_use_candidate && peer_candidate))) {
						allow_mid_call_failover = SWITCH_TRUE;
					}
				}

				pre_dtls_prflx_bootstrap_ms = ice_prflx_bootstrap_ms(rtp_session, ice);
				defer_to_prflx_bootstrap = pre_dtls_prflx_bootstrap_ms > 0 && pri && rtp_session->elapsed_stun <= pre_dtls_prflx_bootstrap_ms &&
					ice->initializing && !ice->cand_responsive && (!dtls || dtls->state < DS_READY) &&
					got_message_integrity && got_fingerprint &&
					(!ice->prflx_bootstrap_require_use_candidate || got_use_candidate) ? SWITCH_TRUE : SWITCH_FALSE;
				if (ice->addr && !switch_cmp_addr(from_addr, ice->addr, SWITCH_TRUE)) {
					if (preserved_restart_commit) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
							"ICE restart nomination committed preserved in-progress DTLS tuple to %s:%d\n",
							from_host, from_port);
					} else if (preserved_restart_active) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
							"ICE restart preserving in-progress DTLS tuple, ignoring unverified nomination from %s:%d\n",
							from_host, from_port);
					} else if (dtls_ready) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), allow_mid_call_failover ? SWITCH_LOG_DEBUG : SWITCH_LOG_DEBUG5,
							"USE-CANDIDATE: DTLS already READY, %s %s nomination from %s:%d (elapsed_stun=%u, elapsed_media=%u, mid_call_failover_ms=%u, controlled=%d, known_candidate=%d, fresh_nomination=%d, nomination_age_ms=%u, media_unhealthy=%d, nominated_media_recent=%d, trusted_use=%d, vanilla_auth_use=%d, rtcp_mux=%d)\n",
							allow_mid_call_failover ? "accepted" : "ignoring", rtp_type(rtp_session), from_host, from_port, rtp_session->elapsed_stun, rtp_session->elapsed_media, mid_call_failover_ms,
							!!(ice->type & ICE_CONTROLLED), peer_candidate, fresh_nomination, nomination_age_ms, media_unhealthy, nominated_media_recent,
							trusted_use_candidate, authenticated_vanilla_use_candidate, !!rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]);
					} else if (preserve_dtls_tuple) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
							"USE-CANDIDATE: preserving active %s DTLS tuple %s:%d during handshake, ignoring nomination from %s:%d\n",
							rtp_type(rtp_session), active_host, active_port, from_host, from_port);
					} else if (peer_candidate || !defer_to_prflx_bootstrap) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
							"USE-CANDIDATE: switching %s ice dest from current to nominated %s:%d\n",
							rtp_type(rtp_session), from_host, from_port);
						switch_rtp_change_ice_dest(rtp_session, ice, from_host, from_port);
						switch_rtp_pvt_sync_authenticated_recovery_ice_addr(&ice->addr, rtp_session->remote_addr, from_addr,
							dtls ? dtls->state : DS_OFF, is_rtcp ? SWITCH_TRUE : SWITCH_FALSE,
							rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX] ? SWITCH_TRUE : SWITCH_FALSE,
							recovering, nomination_proof);

						/* Update DTLS remote addr for future DTLS writes. */
						if (dtls && dtls->remote_addr) {
							if (switch_sockaddr_info_get(&dtls->remote_addr, from_host, SWITCH_UNSPEC, from_port, 0, rtp_session->pool) == SWITCH_STATUS_SUCCESS) {
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
									"USE-CANDIDATE: updated DTLS remote addr to %s:%d\n", from_host, from_port);
							} else {
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
									"USE-CANDIDATE: failed to resolve DTLS remote addr %s:%d\n", from_host, from_port);
							}
						}
					} else {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
							"USE-CANDIDATE: deferring unknown %s nomination from %s:%d to peer-reflexive bootstrap\n",
							rtp_type(rtp_session), from_host, from_port);
					}
				}
			} else if (got_use_candidate && !provisional_ice && guard_recovery_nomination) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
					"ICE preserving recovery DTLS restart tuple, ignoring untrusted USE-CANDIDATE from %s:%d\n",
					from_host, from_port);
			}

			if (pri) {
				prflx_priority = ntohl(*pri);
			}
			if (ice->prflx_bootstrap_us) {
				prflx_age_ms = (uint32_t)((now - ice->prflx_bootstrap_us) / 1000);
			}

			if (ice->addr) {
				host2 = switch_get_addr(buf2, sizeof(buf2), ice->addr);
				port2 = switch_sockaddr_get_port(ice->addr);
				cmp = switch_cmp_addr(from_addr, ice->addr, SWITCH_FALSE);
				same_host = switch_cmp_addr(from_addr, ice->addr, SWITCH_TRUE);
			} else {
				host2 = "unselected";
			}

			for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; i++) {
				if (ice_candidate_matches_addr(&ice->ice_params->cands[i][ice->proto], from_host, from_port)) {
					cur_idx = i;
					if (ice_candidate_is_relay(&ice->ice_params->cands[i][ice->proto])) {
						is_relay = 1;
					}

					if (ice->ice_params->cands[i][ice->proto].responsive) {
						is_responsive = 1;
					}

					if (ice->ice_params->cands[i][ice->proto].use_candidate) {
						use_candidate = 1;
					}
				}
			}

			if (!cmp && pri && authenticated_current_request) {
				failover_candidate_idx = ice_controlling_failover_note_alternative(rtp_session, ice,
					from_host, from_port, prflx_priority, authenticated_current_request, now);
				if (failover_candidate_idx > -1) {
					cur_idx = failover_candidate_idx;
					is_relay = ice_candidate_is_relay(&ice->ice_params->cands[cur_idx][ice->proto]) ? 1 : 0;
					is_responsive = ice->ice_params->cands[cur_idx][ice->proto].responsive ? 1 : 0;
					use_candidate = ice->ice_params->cands[cur_idx][ice->proto].use_candidate ? 1 : 0;
				}
			}

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
							  "%s %s STUN from %s:%d %s is_relay: %d is_responsive: %d use_candidate: %d ready: %d, rready: %d dtls_handshake: %d\n", switch_channel_get_name(channel), rtp_type(rtp_session), from_host, from_port, cmp ? "EXPECTED" : "IGNORED", is_relay, is_responsive, use_candidate, ice->ready, ice->rready, rtp_session->ice.dtls_handshake);

			guard_recovery_dtls_tuple = switch_rtp_pvt_should_guard_recovery_dtls_tuple(ice->addr, from_addr,
				dtls ? dtls->state : DS_OFF, is_rtcp ? SWITCH_TRUE : SWITCH_FALSE, recovering,
				nomination_proof == SWITCH_RTP_RECOVERY_NOMINATION_AUTHENTICATED_CURRENT ? nomination_proof :
					(use_candidate ? SWITCH_RTP_RECOVERY_NOMINATION_PERSISTED : SWITCH_RTP_RECOVERY_NOMINATION_NONE));

			restart_prflx_allowed = switch_rtp_pvt_restart_prflx_allowed(ice, dtls ? dtls->state : DS_OFF,
				provisional_ice, direct_username_match, stun_auth_valid, got_message_integrity, got_fingerprint,
				got_use_candidate, got_use_candidate_covered, pri ? SWITCH_TRUE : SWITCH_FALSE,
				(rtp_session->elapsed_stun <= prflx_bootstrap_ms &&
				 (!ice->prflx_bootstrap_us || prflx_age_ms <= prflx_bootstrap_ms)) ? SWITCH_TRUE : SWITCH_FALSE,
				prflx_bootstrap_ms, now);

			if (controlling_startup_request && !cmp && ok && !guard_recovery_dtls_tuple &&
				(!dtls || dtls->state < DS_READY) &&
				(!ice->prflx_bootstrap_us || prflx_age_ms <= prflx_bootstrap_ms)) {
				startup_nomination_idx = ice_controlling_bootstrap_note_candidate(rtp_session, ice,
					from_host, from_port, prflx_priority, authenticated_current_request, now);
				if (startup_nomination_idx > -1) {
					cur_idx = startup_nomination_idx;
					is_relay = ice_candidate_is_relay(&ice->ice_params->cands[cur_idx][ice->proto]) ? 1 : 0;
					is_responsive = 1;
					use_candidate = 0;
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE,
						"ICE controlling startup: learned authenticated %s candidate %s:%d idx:%d priority:%u; pending FS nomination\n",
						rtp_type(rtp_session), from_host, from_port, startup_nomination_idx, prflx_priority);
				}
			}

			if (!preserved_restart_active && !controlling_startup_request && prflx_bootstrap_ms > 0 && pri && cur_idx < 0 && rtp_session->elapsed_stun <= prflx_bootstrap_ms && ice->initializing && !ice->cand_responsive && !cmp && ok && !guard_recovery_dtls_tuple &&
				(!dtls || dtls->state < DS_READY || restart_prflx_allowed) && stun_auth_valid &&
				(!ice->prflx_bootstrap_require_use_candidate || got_use_candidate) &&
				(!ice->prflx_bootstrap_us || prflx_age_ms <= prflx_bootstrap_ms)) {
				int prflx_family = AF_UNSPEC;
				int prflx_idx = -1;

				prflx_addr_ok = ice_remote_ip_is_acceptable(rtp_session, from_host, "udp", &prflx_family);
				if (prflx_addr_ok) {
					if (switch_sockaddr_info_get(&prflx_ice_addr, from_host, SWITCH_UNSPEC, from_port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS || !prflx_ice_addr ||
						(dtls && (switch_sockaddr_info_get(&prflx_dtls_addr, from_host, SWITCH_UNSPEC, from_port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS || !prflx_dtls_addr))) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
							"ICE peer-reflexive bootstrap: failed to resolve learned tuple %s:%d\n", from_host, from_port);
					} else {
						prflx_idx = switch_rtp_add_prflx_candidate(rtp_session, ice, from_host, from_port,
							prflx_priority, got_use_candidate ? SWITCH_TRUE : SWITCH_FALSE, SWITCH_TRUE);
					}
				}

				if (prflx_idx > -1) {
					cur_idx = prflx_idx;
					use_candidate = got_use_candidate ? 1 : 0;
					is_responsive = 1;
					ice->ice_params->chosen[ice->proto] = prflx_idx;
					ice->ice_params->is_chosen[ice->proto] = 1;
					ice->missed_count = 0;
					ice->ready = 1;
					ice->rready = 1;
					ice->cand_responsive = 1;
					ice->prflx_bootstrap_idx = prflx_idx;
					ice->prflx_bootstrap_us = now;
					ice->restart_provisional = 0;
					ice->restart_provisional_us = 0;
					prflx_bootstrap_installed = SWITCH_TRUE;
					ice->initializing = 0;
					if (!ice->first_responsive_us) {
						ice->first_responsive_us = now;
					}
					switch_rtp_change_ice_dest(rtp_session, ice, from_host, from_port);
					ice->addr = prflx_ice_addr;
					if (dtls && prflx_dtls_addr) {
						dtls->remote_addr = prflx_dtls_addr;
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
							"ICE peer-reflexive bootstrap: updated DTLS remote addr to %s:%d\n", from_host, from_port);
					}
					switch_channel_clear_flag(channel, CF_NO_ICE);
					switch_channel_set_flag(channel, CF_VIDEO_REFRESH_REQ);
					switch_core_media_gen_key_frame(rtp_session->session);
					do_adj++;
					ice->last_ok = now;
					rtp_session->last_adj = now;
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE,
						"ICE peer-reflexive bootstrap: learned %s candidate %s:%d idx:%d priority:%u use_candidate:%d\n",
						rtp_type(rtp_session), from_host, from_port, prflx_idx, prflx_priority, got_use_candidate);
				} else {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
						"ICE peer-reflexive bootstrap: ignored %s candidate %s:%d addr_ok:%d existing_idx:%d elapsed_stun:%u window_ms:%u use_candidate:%d mi:%d fp:%d\n",
						rtp_type(rtp_session), from_host, from_port, prflx_addr_ok, switch_rtp_find_prflx_candidate(ice), rtp_session->elapsed_stun,
						prflx_bootstrap_ms, got_use_candidate, got_message_integrity, got_fingerprint);
				}
			}

			if (!preserved_restart_active && !guard_recovery_dtls_tuple && !provisional_ice && ice->initializing && !cmp && !rtp_session->ice.dtls_handshake) {
				if (!rtp_session->adj_window && (!ice->ready || !ice->rready || (!rtp_session->dtls || rtp_session->dtls->state != DS_READY))) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "%s %s %s ICE set ADJUST window to 10 seconds on binding request from %s:%d (is_relay: %d, is_responsivie: %d, use_candidate: %d) Current cand: %s:%d typ: %s\n",
									switch_channel_get_name(channel), rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp", from_host, from_port, is_relay, is_responsive, use_candidate,
									ice_candidate_addr_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]), ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port, ice_candidate_type_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]));

					rtp_session->adj_window = now + 10000000;
				}

				if (rtp_session->adj_window) {
					if (rtp_session->adj_window > now) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "%s %s %s ICE check: %d >= 3000 or window closed and not from relay on binding request from %s:%d (is_relay: %d, is_responsive: %d, use_candidate: %d) Current cand: %s:%d typ: %s\n",
										switch_channel_get_name(channel), rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp", rtp_session->elapsed_stun, from_host, from_port, is_relay, is_responsive, use_candidate,
										ice_candidate_addr_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]), ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port, ice_candidate_type_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]));

						if (!is_relay && (rtp_session->elapsed_stun >= 3000 || rtp_session->adj_window == (now + 10000000))) {
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "%s %s %s ICE ADJUST HIT 1 on binding request from %s:%d (is_relay: %d, is_responsive: %d, use_candidate: %d) Current cand: %s:%d typ: %s\n",
											switch_channel_get_name(channel), rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp", from_host, from_port, is_relay, is_responsive, use_candidate,
											ice_candidate_addr_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]), ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port, ice_candidate_type_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]));

							do_adj++;
							rtp_session->last_adj = now;
						}
					} else {
						rtp_session->adj_window = 0;
					}
				}

				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "%s %s %s ICE CHECK SAME IP DIFFT PORT %d %d on binding request from %s:%d (is_relay: %d, is_responsive: %d, use_candidate: %d) Current cand: %s:%d typ: %s\n",
								switch_channel_get_name(channel), rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp",ice->initializing, same_host, from_host, from_port, is_relay, is_responsive, use_candidate,
								ice_candidate_addr_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]), ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port, ice_candidate_type_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]));

				if (!do_adj && (same_host || (use_candidate && !is_relay))) {
					do_adj++;
					rtp_session->last_adj = now;

					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "%s %s %s ICE ADJUST HIT 2 on binding request from %s:%d (is_relay: %d, is_responsive: %d, use_candidate: %d) Current cand: %s:%d typ: %s\n",
									switch_channel_get_name(channel), rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp", from_host, from_port, is_relay, is_responsive, use_candidate,
									ice_candidate_addr_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]), ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port, ice_candidate_type_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]));
				}
			}

			dtls_ready = dtls && dtls->state >= DS_READY && ice->ready;

			if (preserved_restart_active) {
					do_adj = 0;
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
						"ICE restart preserving in-progress DTLS tuple, suppressing pre-nomination auto-adjust from %s:%d\n",
						from_host, from_port);
				} else if (!provisional_ice && cmp) {
				ice->last_ok = now;
			} else if (!provisional_ice && !do_adj && !is_rtcp && rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX] && dtls_ready && (ice->type & ICE_CONTROLLED) && got_use_candidate && use_candidate) {
				mid_call_failover_ms = ice_mid_call_failover_ms(rtp_session, ice);
				if (mid_call_failover_ms > 0) {
					media_unhealthy = rtp_session->elapsed_media >= mid_call_failover_ms || !ice->cand_responsive || !ice->rready;
				}
				if (mid_call_failover_ms > 0 && ice->mid_call_nominated_us && cur_idx == ice->mid_call_nominated_idx) {
					nomination_age_ms = (uint32_t)((now - ice->mid_call_nominated_us) / 1000);
					nomination_fresh_ms = mid_call_failover_ms > (UINT_MAX / 2) ? UINT_MAX : (mid_call_failover_ms * 2);
					fresh_nomination = nomination_age_ms <= nomination_fresh_ms;
					nominated_media_recent = ice->inbound_media_idx == cur_idx && ice->inbound_media_us &&
						(uint32_t)((now - ice->inbound_media_us) / 1000) <= nomination_fresh_ms;
				}
				if (fresh_nomination && trusted_use_candidate &&
					((media_unhealthy && rtp_session->elapsed_stun >= mid_call_failover_ms) || nominated_media_recent || (authenticated_vanilla_use_candidate && cur_idx > -1))) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE,
						"%s %s %s ICE mid-call failover accepting freshly nominated %s:%d (elapsed_stun=%u, elapsed_media=%u, nomination_age_ms=%u, nominated_media_recent=%d, trusted_use=%d, vanilla_auth_use=%d, current: %s:%d typ: %s)\n",
						switch_channel_get_name(channel), rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp", from_host, from_port, rtp_session->elapsed_stun,
						rtp_session->elapsed_media, nomination_age_ms, nominated_media_recent, trusted_use_candidate, authenticated_vanilla_use_candidate,
						ice_candidate_addr_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]),
						ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port,
						ice_candidate_type_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]));

					if (cur_idx > -1) {
						ice->ice_params->cands[cur_idx][ice->proto].responsive = 1;
					}
					is_responsive = 1;
					mid_call_failover = SWITCH_TRUE;
					do_adj++;
					rtp_session->last_adj = now;
				}
			} else if (guard_recovery_dtls_tuple) {
				do_adj = 0;
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
					"ICE preserving recovery DTLS restart tuple, ignoring non-nominated auto-adjust from %s:%d\n",
					from_host, from_port);
			} else if (!provisional_ice && failover_candidate_idx > -1 &&
				ice_controlling_failover_ready(rtp_session, ice)) {
				do_adj = 0;
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
					"ICE controlling failover: authenticated alternative %s:%d is pending FS nomination; suppressing legacy auto-adjust\n",
					from_host, from_port);
			} else if (!provisional_ice && !do_adj && !rtp_session->ice.dtls_handshake) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "ICE %d/%d dt:%d i:%d i2:%d cmp:%d\n", rtp_session->elapsed_stun, rtp_session->elapsed_media, (rtp_session->dtls && rtp_session->dtls->state != DS_READY), !ice->ready, !ice->rready, same_host);

				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "%s %s %s ICE ADJUST ELAPSED vs 1000 %d on binding request from %s:%d (is_relay: %d, is_responsive: %d, use_candidate: %d) Current cand: %s:%d typ: %s\n",
								switch_channel_get_name(channel), rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp" ,rtp_session->elapsed_adj, from_host, from_port, is_relay, is_responsive, use_candidate,
								ice_candidate_addr_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]), ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port, ice_candidate_type_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]));

				if (rtp_session->elapsed_adj > 1000) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "%s %s %s ICE IF DTLS NOT READY or %d >= 3000 or media too long %d or stun too long %d on binding request from %s:%d (is_relay: %d, is_responsive: %d, use_candidate: %d) Current cand: %s:%d typ: %s\n",
									switch_channel_get_name(channel), rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp", rtp_session->elapsed_stun, rtp_session->elapsed_media >= MEDIA_TOO_LONG,
									rtp_session->elapsed_stun >= STUN_TOO_LONG, from_host, from_port, is_relay, is_responsive, use_candidate,
									ice_candidate_addr_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]), ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port, ice_candidate_type_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]));

					if (!is_relay && ((rtp_session->dtls && rtp_session->dtls->state != DS_READY) ||
						((!ice->ready || !ice->rready) && (rtp_session->elapsed_stun >= 3000 || same_host)))) {

						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "%s %s %s ICE ADJUST HIT 3 on binding request from %s:%d (is_relay: %d, is_responsive: %d, use_candidate: %d) Current cand: %s:%d typ: %s\n",
										switch_channel_get_name(channel), rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp", from_host, from_port, is_relay, is_responsive, use_candidate,
										ice_candidate_addr_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]), ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port, ice_candidate_type_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]));

						do_adj++;
						rtp_session->last_adj = now;
					} else if (is_relay && ice->initializing && rtp_session->elapsed_stun >= 1000) {

						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "%s %s %s ICE ADJUST HIT 4 (FLIP TO TURN) on binding request from %s:%d (is_relay: %d, is_responsive: %d, use_candidate: %d) Current cand: %s:%d typ: %s\n",
										switch_channel_get_name(channel), rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp", from_host, from_port, is_relay, is_responsive, use_candidate,
										ice_candidate_addr_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]), ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port, ice_candidate_type_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]));

						do_adj++;
						rtp_session->last_adj = now;
					} else if ((ice->initializing && rtp_session->elapsed_stun >= 3000) ||
							   (rtp_session->elapsed_media >= MEDIA_TOO_LONG || rtp_session->elapsed_stun >= STUN_TOO_LONG)) {

						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "%s %s %s ICE ADJUST HIT 5 on binding request from %s:%d (is_relay: %d, is_responsive: %d, use_candidate: %d) Current cand: %s:%d typ: %s\n",
										switch_channel_get_name(channel), rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp", from_host, from_port, is_relay, is_responsive, use_candidate,
										ice_candidate_addr_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]), ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto].con_port, ice_candidate_type_safe(&ice->ice_params->cands[ice->ice_params->chosen[ice->proto]][ice->proto]));

						do_adj++;
						rtp_session->last_adj = now;
					}

					for (i = 0; i < ice->ice_params->cand_idx[ice->proto]; i++) {
						if (ice_candidate_matches_host(&ice->ice_params->cands[i][ice->proto], from_host)) {
							cur_idx = i;
						}
					}
				}
			}

			if (!provisional_ice && !prflx_bootstrap_installed && (ice->type & ICE_VANILLA) && ice->ice_params && do_adj &&
				ice_should_preserve_active_dtls_tuple(rtp_session, ice, dtls, is_rtcp)) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
					"ICE preserving active %s DTLS tuple during handshake, ignoring auto-adjust from %s:%d (idx:%d)\n",
					rtp_type(rtp_session), from_host, from_port, cur_idx);
				do_adj = 0;
			}

			if (!provisional_ice && !prflx_bootstrap_installed && (ice->type & ICE_VANILLA) && ice->ice_params && do_adj) {
				switch_channel_t *channel = NULL;

				if (rtp_session->session) {
					channel = switch_core_session_get_channel(rtp_session->session);
				}

				ice->missed_count = 0;
				ice->rready = 1;

				if (cur_idx > -1) {
					ice->ice_params->chosen[ice->proto] = cur_idx;
				}

				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE,
						"Auto Changing %s stun/%s/dtls port from %s:%u to %s:%u idx:%d\n", rtp_type(rtp_session), is_rtcp ? "rtcp" : "rtp",
						host2, port2,
						from_host, from_port, cur_idx);

				switch_channel_set_flag(channel, CF_VIDEO_REFRESH_REQ);
				switch_core_media_gen_key_frame(rtp_session->session);

				switch_rtp_change_ice_dest(rtp_session, ice, from_host, from_port);
				if (mid_call_failover && !is_rtcp && dtls && dtls->remote_addr) {
					if (switch_sockaddr_info_get(&dtls->remote_addr, from_host, SWITCH_UNSPEC, from_port, 0, rtp_session->pool) == SWITCH_STATUS_SUCCESS) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
							"ICE mid-call failover: updated DTLS remote addr to %s:%d\n", from_host, from_port);
					} else {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
							"ICE mid-call failover: failed to resolve DTLS remote addr %s:%d\n", from_host, from_port);
					}
				}

				ice->cand_responsive = is_responsive;
				if (ice->cand_responsive) {
					ice->initializing = 0;
					if (!ice->first_responsive_us) {
						ice->first_responsive_us = switch_micro_time_now();
					}
				}

				ice->last_ok = now;
			}

			if (startup_nomination_idx > -1 || !switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_ICE_NO_RESPONSE_IGNORED) || cmp || do_adj) {
				switch_socket_sendto(sock_output, from_addr, 0, (void *) rpacket, &bytes);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG6, "Send %s STUN Binding Response to %s:%u\n", rtp_type(rtp_session), from_host, from_port);
				if (startup_nomination_idx > -1 &&
					ice->controlling_failover_state == SWITCH_RTP_ICE_CONTROLLING_FAILOVER_IDLE) {
					if (ice_send_controlling_check(rtp_session, ice, startup_nomination_idx, SWITCH_TRUE,
						ice->controlling_failover_nomination_id, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS) {
						ice->controlling_failover_state = SWITCH_RTP_ICE_CONTROLLING_STARTUP_NOMINATING;
						ice->controlling_failover_started_us = now;
						ice->controlling_failover_sent_us = now;
						ice->controlling_failover_attempts = 1;
					} else {
						ice_controlling_failover_reset(ice, SWITCH_TRUE);
					}
				}
				if (!(rtp_session->ice.type & ICE_LITE) && ice->initializing && !is_responsive) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5, "Send %s STUN Binding Request on ICE candidate still unresponsive to %s:%u\n", rtp_type(rtp_session), from_host, from_port);
					if (ice_out(rtp_session, ice, SWITCH_TRUE) != SWITCH_STATUS_SUCCESS)
					{
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "Error sending %s STUN Binding Request on ICE candidate still unresponsive to %s:%u\n", rtp_type(rtp_session), from_host, from_port);
					}
				}
			}
		} else if (packet->header.type == SWITCH_STUN_BINDING_RESPONSE && (ice->type & ICE_LITE_INBOUND)) {
			if (!ice->ready) {
				ice->ready = 1;
			}
		}

	} else if (packet->header.type == SWITCH_STUN_BINDING_ERROR_RESPONSE) {

		if (rtp_session->session) {
			switch_core_session_message_t msg = { 0 };
			msg.from = __FILE__;
			msg.numeric_arg = packet->header.type;
			msg.pointer_arg = packet;
			msg.message_id = SWITCH_MESSAGE_INDICATE_STUN_ERROR;
			switch_core_session_receive_message(rtp_session->session, &msg);
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
							  "STUN/ICE binding error received on %s channel\n", rtp_type(rtp_session));
		}

	}

 end:
	switch_mutex_unlock(rtp_session->ice_mutex);
	WRITE_DEC(rtp_session);
	READ_DEC(rtp_session);
}

void switch_rtp_pvt_handle_ice(switch_rtp_t *rtp_session, switch_rtp_ice_t *ice, void *data, switch_size_t len)
{
	handle_ice_at(rtp_session, ice, data, len, switch_micro_time_now());
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_handle_ice_from_at(switch_rtp_t *rtp_session, ice_proto_t proto,
	const char *host, switch_port_t port, void *data, switch_size_t len, switch_time_t now)
{
	switch_rtp_ice_t *ice;
	switch_sockaddr_t *from_addr = NULL;
	switch_sockaddr_t *saved_addr;
	switch_sockaddr_t **active_addr;
	switch_status_t status = SWITCH_STATUS_FALSE;

	if (!rtp_session || (proto != IPR_RTP && proto != IPR_RTCP) || zstr(host) || !port || !data || !len || !now) {
		return SWITCH_STATUS_FALSE;
	}

	READ_INC(rtp_session);
	WRITE_INC(rtp_session);
	if (!switch_rtp_ready(rtp_session)) {
		goto end;
	}

	if (switch_sockaddr_info_get(&from_addr, host, SWITCH_UNSPEC, port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS ||
		!from_addr) {
		goto end;
	}

	if (proto == IPR_RTP) {
		ice = &rtp_session->ice;
		active_addr = &rtp_session->from_addr;
	} else {
		ice = &rtp_session->rtcp_ice;
		active_addr = &rtp_session->rtcp_from_addr;
	}

	saved_addr = *active_addr;
	*active_addr = from_addr;
	handle_ice_at(rtp_session, ice, data, len, now);
	*active_addr = saved_addr;
	status = SWITCH_STATUS_SUCCESS;

 end:
	WRITE_DEC(rtp_session);
	READ_DEC(rtp_session);
	return status;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_handle_ice_from(switch_rtp_t *rtp_session, ice_proto_t proto,
	const char *host, switch_port_t port, void *data, switch_size_t len)
{
	return switch_rtp_pvt_handle_ice_from_at(rtp_session, proto, host, port, data, len, switch_micro_time_now());
}

#ifdef ENABLE_SRTP
SWITCH_DECLARE(void) switch_srtp_err_to_txt(srtp_err_status_t stat, char **msg)
{
	if (stat == srtp_err_status_replay_fail) *msg="replay check failed";
	else if (stat == srtp_err_status_auth_fail) *msg="auth check failed";
	else if (stat == srtp_err_status_fail) *msg="unspecified failure";
	else if (stat == srtp_err_status_bad_param) *msg="unsupported parameter";
	else if (stat == srtp_err_status_alloc_fail) *msg="couldn't allocate memory";
	else if (stat == srtp_err_status_dealloc_fail) *msg="couldn't deallocate properly";
	else if (stat == srtp_err_status_init_fail) *msg="couldn't initialize";
	else if (stat == srtp_err_status_terminus) *msg="can't process as much data as requested";
	else if (stat == srtp_err_status_cipher_fail) *msg="cipher failure";
	else if (stat == srtp_err_status_replay_old) *msg="replay check failed";
	else if (stat == srtp_err_status_algo_fail) *msg="algorithm failed test routine";
	else if (stat == srtp_err_status_no_such_op) *msg="unsupported operation";
	else if (stat == srtp_err_status_no_ctx) *msg="no appropriate context found";
	else if (stat == srtp_err_status_cant_check) *msg="auth check failed";
	else if (stat == srtp_err_status_key_expired) *msg="can't use key any more";
	else if (stat == srtp_err_status_socket_err) *msg="error in use of socket";
	else if (stat == srtp_err_status_signal_err) *msg="error in use POSIX signals";
	else if (stat == srtp_err_status_nonce_bad) *msg="nonce check failed";
	else if (stat == srtp_err_status_read_fail) *msg="couldn't read data";
	else if (stat == srtp_err_status_write_fail) *msg="couldn't write data";
	else if (stat == srtp_err_status_parse_err) *msg="error parsing data";
	else if (stat == srtp_err_status_encode_err) *msg="error encoding data";
	else if (stat == srtp_err_status_semaphore_err) *msg="error while using semaphores";
	else if (stat == srtp_err_status_pfkey_err) *msg="error while using pfkey ";
	else if (stat == srtp_err_status_bad_mki) *msg="error MKI present in packet is invalid";
	else if (stat == srtp_err_status_pkt_idx_old) *msg="packet index is too old to consider";
	else if (stat == srtp_err_status_pkt_idx_adv) *msg="packet index advanced, reset needed";
	else *msg="";
}
#endif

SWITCH_DECLARE(void) switch_rtp_init(switch_memory_pool_t *pool)
{
	if (global_init) {
		return;
	}
	switch_core_hash_init(&alloc_hash);
#ifdef ENABLE_SRTP
	{
		srtp_err_status_t stat = srtp_init();
		if (stat == srtp_err_status_ok) { 
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "SRTP (%s) initialized.\n", srtp_get_version_string());
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error initializing SRTP (%d).\n", stat);
		}
	}
#endif
	switch_mutex_init(&port_lock, SWITCH_MUTEX_NESTED, pool);
	switch_mutex_init(&sock_mutex_init_lock, SWITCH_MUTEX_NESTED, pool);
	switch_mutex_init(&g_trickle_eoc_mutex, SWITCH_MUTEX_NESTED, pool);
	switch_rtp_dtls_init();
	global_init = 1;
}

static uint32_t raw_ts_offset(switch_rtp_t *rtp_session, uint32_t rate)
{
	return rtp_session->raw_ts_rate == rate ? rtp_session->raw_ts_rebase_offset : 0;
}

static uint32_t rebase_raw_write_ts(switch_rtp_t *rtp_session, uint32_t src_ts, uint32_t rate, uint32_t *offset)
{
	uint8_t anchor_valid = rtp_session->raw_ts_rate == rate && rtp_session->raw_ts_rebase_anchor_valid;
	uint32_t out = src_ts + raw_ts_offset(rtp_session, rate);
	uint32_t ref = anchor_valid ? rtp_session->raw_ts_rebase_anchor_ts : rtp_session->last_write_ts;
	int64_t delta = (int32_t) (out - ref);
	int64_t limit = (int64_t) rate * 2;

	*offset = raw_ts_offset(rtp_session, rate);

	if (delta >= -limit && delta <= limit) {
		return out;
	}

	if (delta > 0 && anchor_valid) {
		switch_time_t elapsed_usec = switch_time_ref() - rtp_session->raw_ts_rebase_anchor_time;

		if (elapsed_usec > 0) {
			int64_t elapsed = (int64_t) elapsed_usec * rate / 1000000;
			int64_t tolerance = rate / 5;

			if (tolerance < (int64_t) rtp_session->samples_per_interval * 3) {
				tolerance = (int64_t) rtp_session->samples_per_interval * 3;
			}
			/* A late packet after the pause only makes elapsed larger, so there is no
			 * upper bound on elapsed. The tolerance covers the packet before the pause
			 * arriving late, which makes elapsed shorter than the source gap. */
			if (delta <= elapsed + tolerance) {
				return out;
			}
		}
	}

	out = ref + rtp_session->samples_per_interval;
	*offset = out - src_ts;

	return out;
}

/* RAW_WRITE audio: generated frames (ts 0) follow the time since the last forwarded frame (whole
 * intervals, rounded down, at least one past the last ts sent); forwarded frames after them never go
 * backwards. 0 means "no timestamp" further down: a result of 0 is sent as 0xffffffff and what follows
 * is shifted by -1. The rebase on jump (raw_ts_offset()) is added after this, so compare with the last
 * ts sent before it. */
static uint32_t raw_write_audio_ts(switch_rtp_t *rtp_session, uint32_t ts)
{
	switch_time_t now = switch_mono_micro_time_now();
	uint32_t last = rtp_session->last_write_ts - raw_ts_offset(rtp_session, rtp_session->samples_per_second);
	uint32_t out;

	if (!ts) {
		uint32_t elapsed;

		if (!rtp_session->raw_ts_forwarded) {
			return 0;
		}
		rtp_session->raw_ts_generated = 1;
		elapsed = (uint32_t) ((uint64_t) (now - rtp_session->raw_ts_anchor_time) * rtp_session->samples_per_second / 1000000);
		out = rtp_session->raw_ts_anchor + elapsed / rtp_session->samples_per_interval * rtp_session->samples_per_interval;
		if ((int32_t) (out - last) < (int32_t) rtp_session->samples_per_interval) {
			out = last + rtp_session->samples_per_interval;
		}
		if (!out) {
			rtp_session->raw_ts_offset--;
			rtp_session->raw_ts_anchor--;
			out = 0xffffffff;
		}
		return out;
	}

	if (rtp_session->raw_ts_generated) {
		if ((int32_t) (ts + rtp_session->raw_ts_offset - last) <= 0) {
			rtp_session->raw_ts_offset = last + rtp_session->samples_per_interval - ts;
		}
		rtp_session->raw_ts_generated = 0;
	}
	rtp_session->raw_ts_forwarded = 1;
	out = ts + rtp_session->raw_ts_offset;
	if (!out) {
		rtp_session->raw_ts_offset--;
		out = 0xffffffff;
	}
	rtp_session->raw_ts_anchor = out;
	rtp_session->raw_ts_anchor_time = now;

	return out;
}

static uint8_t get_next_write_ts(switch_rtp_t *rtp_session, uint32_t timestamp, switch_bool_t timestamp_given)
{
	uint8_t m = 0, changed = 0;

	if (!(rtp_session->rtp_bugs & RTP_BUG_SEND_LINEAR_TIMESTAMPS)) {
		if (timestamp_given) {
			rtp_session->ts = (uint32_t) timestamp;
			changed++;
		} else if (switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_USE_TIMER)) {
			switch_core_timer_next(&rtp_session->write_timer);
			rtp_session->ts = rtp_session->write_timer.samplecount;
			changed++;
		}
	}

	if (!changed) {
		rtp_session->ts = rtp_session->last_write_ts + rtp_session->samples_per_interval;
	} else {
		/* Send marker bit if timestamp is lower/same as before (resetted/new timer) */
		if (abs((int32_t)(rtp_session->ts - rtp_session->last_write_ts)) > rtp_session->samples_per_interval 
			&& !(rtp_session->rtp_bugs & RTP_BUG_NEVER_SEND_MARKER)) {
			m++;
		}
	}

	return m;
}

static uint32_t normalised_ts_get_next(switch_rtp_t *rtp_session)
{
	uint32_t next_ts = 0;
	if (!rtp_session) return 0;
	next_ts = rtp_session->ts_normalised.ts + rtp_session->samples_per_interval;
	return next_ts;
}

static void normalised_ts_commit(switch_rtp_t *rtp_session, uint32_t ts)
{
	if (!rtp_session) return;
	rtp_session->ts_normalised.ts = ts;
}

static uint32_t normalised_ts_get_dtmf_ts(switch_rtp_t *rtp_session)
{
	if (!rtp_session) return 0;
	return rtp_session->ts_normalised.dtmf_ts;
}

static void normalised_ts_commit_dtmf_ts(switch_rtp_t *rtp_session, uint32_t ts)
{
	if (!rtp_session) return;
	rtp_session->ts_normalised.dtmf_ts = ts;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_write_state_create(switch_rtp_write_state_t **write_state, switch_memory_pool_t *pool)
{
	if (!write_state || !pool) {
		return SWITCH_STATUS_FALSE;
	}

	*write_state = switch_core_alloc(pool, sizeof(**write_state));
	switch_rtp_write_state_reset(*write_state);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(void) switch_rtp_write_state_reset(switch_rtp_write_state_t *write_state)
{
	if (!write_state) {
		return;
	}

	memset(write_state, 0, sizeof(*write_state));
}

static void do_cumulative_pp_mos(switch_rtp_t *rtp_session)
{
	double R = 0;
	double mos = 0;

	rtp_session->stats.inbound.cumulative_R_count++;
	rtp_session->stats.inbound.cumulative_R_total += rtp_session->stats.inbound.pp_R;
	
	R = (rtp_session->stats.inbound.cumulative_R_total / rtp_session->stats.inbound.cumulative_R_count);
	if (R < 0) {
		R = 0.0;
	} else if (R > 100) {
		R = 100;
	}
	
	mos = 1.0 + (0.035) * R + (.000007) * R * (R-60) * (100-R);

	rtp_session->stats.inbound.cumulative_R = R;
	rtp_session->stats.inbound.cumulative_mos = mos;
}

static void do_pp_mos(switch_rtp_t *rtp_session)
{
	double R = 0;
	switch_time_t now = switch_micro_time_now();

	// Calculate packet loss percentage;
	if (rtp_session->stats.inbound.pp_packet_counter >= PP_MOS_PACKET_COUNTER_MAX_SIZE) {
		if (rtp_session->stats.inbound.pp_packet_lost >= PP_MOS_PACKET_COUNTER_MAX_SIZE) {
			rtp_session->stats.inbound.pp_lost_percentage = 100;
		} else {
			rtp_session->stats.inbound.pp_lost_percentage = ((double)rtp_session->stats.inbound.pp_packet_lost/PP_MOS_PACKET_COUNTER_MAX_SIZE * 100.0);
		}
		rtp_session->stats.inbound.pp_packet_counter = 0;
		rtp_session->stats.inbound.pp_packet_lost = 0;
	}

	if (rtp_session->stats.inbound.recved > 0) {
		// RTT is calculated when RTCP is enabled
		double rtt = (rtp_session->rtcp_sock_output && rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) ? rtp_session->stats.rtcp.rtt_avg : 0;
		unsigned int packet_loss = rtp_session->stats.inbound.pp_lost_percentage;
		double mos = 0;

		// Take the average latency, add jitter, but add an impact to jitter
		// then add 10 for protocol latencies
		R = (rtt/1000 + rtp_session->stats.inbound.mean_interval * rtp_mos_jitter_penalty + 10);
		
		// Implement a basic curve - deduct 4 for the R value at 160ms of latency
		// (round trip).  Anything over that gets a much more agressive deduction
		if (R < 160) {
			R = 100 - R / 40.0;
		} else {
			R = 100 - (R - 120) / 10.0;
		}

		// Let's deduct penalty R values per percentage of packet loss
		R = R - (packet_loss * rtp_mos_packet_loss_penalty);

		if (R < 0) {
			R = 0.0;
		} else if (R > 100) {
			R = 100;
		}

		mos = 1.0 + (0.035) * R + (.000007) * R * (R-60) * (100-R);
		rtp_session->stats.inbound.pp_R = R;
		rtp_session->stats.inbound.pp_mos = mos;

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3, "PP Mos R:%0.2f M:%0.2f RTT:%0.2f PL:%d JV:%0.2f LP:%0.2f/%0.2f JP:%0.2f/%0.2f\n"
			, R, mos, rtt, packet_loss, rtp_session->stats.inbound.mean_interval
			, (packet_loss * rtp_mos_packet_loss_penalty), rtp_mos_packet_loss_penalty
			, (rtt/1000 + rtp_session->stats.inbound.mean_interval * rtp_mos_jitter_penalty + 10), rtp_mos_jitter_penalty);

		do_cumulative_pp_mos(rtp_session);
	}

	if (rtp_session->publish_stats_interval_ms && ((now - rtp_session->last_publish_stats)/1000) > rtp_session->publish_stats_interval_ms) {
		switch_telnyx_process_audio_quality(rtp_session->session, R);
		rtp_session->last_publish_stats = now;
	}
}

static void do_mos(switch_rtp_t *rtp_session) {
	int R;
	
	if ((switch_size_t)rtp_session->stats.inbound.recved < rtp_session->stats.inbound.flaws) {
		rtp_session->stats.inbound.flaws = 0;
	}

	if (rtp_session->stats.inbound.recved > 0 &&
		rtp_session->stats.inbound.flaws && (rtp_session->stats.inbound.last_flaw != rtp_session->stats.inbound.flaws)) {
		
		if (rtp_session->consecutive_flaws++) {
			int penalty = rtp_session->consecutive_flaws;

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "%s %s %d consecutive flaws, adding %d flaw penalty\n",
							  rtp_session_name(rtp_session), rtp_type(rtp_session),
							  rtp_session->consecutive_flaws, penalty);
			rtp_session->bad_stream++;
			rtp_session->stats.inbound.flaws += penalty;
			rtp_session->stats.inbound.cumulative_flaws += penalty;
			rtp_session->stats.inbound.last_flaw = rtp_session->stats.inbound.flaws;
			
			if (rtp_session->stats.inbound.error_log) {
				rtp_session->stats.inbound.error_log->flaws += penalty;
				rtp_session->stats.inbound.error_log->consecutive_flaws++;
			}
			switch_telnyx_process_flaws(rtp_session, penalty);
		}
	} else {
		rtp_session->consecutive_flaws = 0;
	}

	R = (int)((double)((double)(rtp_session->stats.inbound.recved - rtp_session->stats.inbound.flaws) / (double)rtp_session->stats.inbound.recved) * 100.0);

	if (R < 0 || R > 100) R = 100;

	rtp_session->stats.inbound.R = R;
	rtp_session->stats.inbound.mos = 1 + (0.035) * R + (.000007) * R * (R-60) * (100-R);

	do_pp_mos(rtp_session);
		
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3, "%s %s stat %0.2f %ld/%d flaws: %ld mos: %0.2f jitter: %0.2f v: %0.2f %0.2f/%0.2f\n",
					  rtp_session_name(rtp_session),
					  rtp_type(rtp_session),
					  rtp_session->stats.inbound.R,
					  (long int)(rtp_session->stats.inbound.recved - rtp_session->stats.inbound.flaws), rtp_session->stats.inbound.recved,
					  (long int)rtp_session->stats.inbound.flaws,
					  rtp_session->stats.inbound.mos,
					  rtp_session->stats.inbound.mean_interval,
					  rtp_session->stats.inbound.variance,
					  rtp_session->stats.inbound.min_variance,
					  rtp_session->stats.inbound.max_variance
					  );
	
}

void burstr_calculate ( int loss[], int received, double *burstr, double *lossr )
{
	int lost = 0;
	int bursts = 0;
	int i;

	for ( i = 0; i < LOST_BURST_ANALYZE; i++ ) {
		lost += i * loss[i];
		bursts += loss[i];
	}
	if (received > 0 && bursts > 0) {
		*burstr = (double)((double)lost / (double)bursts) / (double)(1.0 / ( 1.0 - (double)lost / (double)received ));
		if (*burstr < 0) {
			*burstr = - *burstr;
		}
	} else {
		*burstr = 0;
	}
	if (received > 0) {
		*lossr = (double)((double)lost / (double)received);
	} else {
		*lossr = 0;
	}
}

static void reset_jitter_seq(switch_rtp_t *rtp_session)
{
	rtp_session->stats.inbound.last_proc_time = 0;
	rtp_session->stats.inbound.last_processed_seq = 0;
	rtp_session->jitter_lead = 0;
	rtp_session->consecutive_flaws = 0;
	rtp_session->stats.inbound.last_flaw = 0;
}

static void check_jitter(switch_rtp_t *rtp_session)
{
	switch_time_t current_time;
	int64_t diff_time = 0, cur_diff = 0;
	int seq;

	current_time = switch_micro_time_now() / 1000;

	if (rtp_session->flags[SWITCH_RTP_FLAG_PAUSE] || rtp_session->flags[SWITCH_RTP_FLAG_DTMF_ON] || rtp_session->dtmf_data.in_digit_ts) {
		reset_jitter_seq(rtp_session);
		return;
	}

	if (++rtp_session->jitter_lead < JITTER_LEAD_FRAMES || !rtp_session->stats.inbound.last_proc_time) {
		rtp_session->stats.inbound.last_proc_time = current_time;
		return;
	}

	diff_time = (current_time - rtp_session->stats.inbound.last_proc_time);
	seq = (int)(uint16_t) ntohs((uint16_t) rtp_session->last_rtp_hdr.seq);

	/* Burst and Packet Loss */
	rtp_session->stats.inbound.recved++;

	if (rtp_session->stats.inbound.last_processed_seq > 0 && seq > (int)(rtp_session->stats.inbound.last_processed_seq + 1)) {
		int lost = (seq - rtp_session->stats.inbound.last_processed_seq - 1);

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "%s Got: %s seq %d but expected: %d lost: %d\n",
						  rtp_session_name(rtp_session),
						  rtp_type(rtp_session),
						  seq,
						  (rtp_session->stats.inbound.last_processed_seq + 1), lost);
		rtp_session->stats.inbound.last_loss++;

		if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
			switch_core_session_request_video_refresh(rtp_session->session);
		}

		if (rtp_session->stats.inbound.last_loss > 0 && rtp_session->stats.inbound.last_loss < LOST_BURST_CAPTURE) {
			rtp_session->stats.inbound.loss[rtp_session->stats.inbound.last_loss] += lost;
		}

		rtp_session->bad_stream++;
		rtp_session->stats.inbound.flaws += lost;
		rtp_session->stats.inbound.cumulative_flaws += lost;
		rtp_session->stats.inbound.pp_packet_lost += lost;
		rtp_session->stats.inbound.pp_packet_counter += lost;

		if (rtp_session->stats.inbound.error_log) {
			rtp_session->stats.inbound.error_log->flaws += lost;
		}

		switch_telnyx_process_flaws(rtp_session, lost);
		switch_telnyx_process_packet_loss(rtp_session, lost);
	} else {
		rtp_session->stats.inbound.last_loss = 0;
	}

	rtp_session->stats.inbound.last_processed_seq = seq;

	/* Burst and Packet Loss */

	if (current_time > rtp_session->next_stat_check_time) {
		rtp_session->next_stat_check_time = current_time + 5000;
		burstr_calculate(rtp_session->stats.inbound.loss, rtp_session->stats.inbound.recved,
						 &(rtp_session->stats.inbound.burstrate), &(rtp_session->stats.inbound.lossrate));
		do_mos(rtp_session);
	} else {
		do_mos(rtp_session);
	}

	if (rtp_session->stats.inbound.last_loss || rtp_session->bad_stream) {
		if (rtp_session->session && (!rtp_session->stats.inbound.error_log || rtp_session->stats.inbound.error_log->stop)) {
			struct error_period *error = switch_core_session_alloc(rtp_session->session, sizeof(*error));
			error->start = switch_micro_time_now();
			error->next = rtp_session->stats.inbound.error_log;
			rtp_session->stats.inbound.error_log = error;
		}

		if (!rtp_session->stats.inbound.last_loss) {
			if (++rtp_session->recovering_stream > (rtp_session->one_second * 3)) {
				if (rtp_session->session && rtp_session->stats.inbound.error_log) {
					rtp_session->stats.inbound.error_log->stop = switch_micro_time_now();
				}

				rtp_session->bad_stream = 0;
			}
		} else {
			rtp_session->recovering_stream = 0;
			rtp_session->bad_stream++;
		}
	} else {
		rtp_session->recovering_stream = 0;
		rtp_session->clean_stream++;
	}


	if ( diff_time < 0 ) {
		diff_time = -diff_time;
	}

	rtp_session->stats.inbound.jitter_n++;
	rtp_session->stats.inbound.jitter_add += diff_time;

	if (rtp_session->stats.inbound.mean_interval) {
		cur_diff = (int64_t)(diff_time - rtp_session->stats.inbound.mean_interval);
	} else {
		cur_diff = 0;
	}

	rtp_session->stats.inbound.jitter_addsq += (cur_diff * cur_diff);
	rtp_session->stats.inbound.last_proc_time = current_time;

	if (rtp_session->stats.inbound.jitter_n > 0) {
		double ipdv;

		rtp_session->stats.inbound.mean_interval = (double)rtp_session->stats.inbound.jitter_add / (double)rtp_session->stats.inbound.jitter_n;

		if (!rtp_session->old_mean) {
			rtp_session->old_mean = rtp_session->stats.inbound.mean_interval;
		}

		rtp_session->stats.inbound.variance = (double)rtp_session->stats.inbound.jitter_addsq / (double)rtp_session->stats.inbound.jitter_n;

		//printf("CHECK %d +%ld +%ld %f %f\n", rtp_session->write_timer.samplecount, diff_time, (diff_time * diff_time), rtp_session->stats.inbound.mean_interval, rtp_session->stats.inbound.variance);

		ipdv = rtp_session->old_mean - rtp_session->stats.inbound.mean_interval;

		if ( ipdv > IPDV_THRESHOLD ) { /* It shows Increasing Delays */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG3, "Calculated Instantaneous Packet Delay Variation: %s packet %lf\n",
							  rtp_type(rtp_session), ipdv);
		}

		if ( rtp_session->stats.inbound.variance < rtp_session->stats.inbound.min_variance || rtp_session->stats.inbound.min_variance == 0 ) {
			rtp_session->stats.inbound.min_variance = rtp_session->stats.inbound.variance;
		}

		if ( rtp_session->stats.inbound.variance > rtp_session->stats.inbound.max_variance ) {
			rtp_session->stats.inbound.max_variance = rtp_session->stats.inbound.variance;
		}

		rtp_session->old_mean = rtp_session->stats.inbound.mean_interval;
	}
}

static void rtcp_generate_sender_info(switch_rtp_t *rtp_session, struct switch_rtcp_sender_info *sr){
	switch_core_session_t *session = switch_core_memory_pool_get_data(rtp_session->pool, "__session");
	switch_time_t now;
	uint32_t sec, ntp_sec, ntp_usec;
	switch_time_exp_t now_hr;
	now = switch_micro_time_now();
	sec = (uint32_t)(now/1000000);        /* convert to seconds     */
	ntp_sec = sec+NTP_TIME_OFFSET;  /* convert to NTP seconds */
	sr->ntp_msw = htonl(ntp_sec);   /* store result in "most significant word" */
	ntp_usec = (uint32_t)(now - (sec*1000000)); /* remove seconds to keep only the microseconds */
	sr->ntp_lsw = htonl((u_long)(ntp_usec*(double)(((uint64_t)1)<<32)*1.0e-6)); /* convert microseconds to fraction of 32bits and store result in "least significatn word" */

	sr->ts = htonl(rtp_session->last_write_ts);
	sr->pc = htonl(rtp_session->stats.outbound.packet_count);
	sr->oc = htonl(rtp_session->stats.outbound.raw_bytes - rtp_session->stats.outbound.packet_count * sizeof(srtp_hdr_t));

	switch_time_exp_gmt(&now_hr,now);
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG10,"Sending an RTCP packet[%04d-%02d-%02d %02d:%02d:%02d.%d] lsr[%u] msw[%u] lsw[%u] stats_ssrc[%u] packet_count[%u] OC[%u]\n",
			1900 + now_hr.tm_year,  now_hr.tm_mday, now_hr.tm_mon, now_hr.tm_hour, now_hr.tm_min, now_hr.tm_sec, now_hr.tm_usec,
			(ntohl(sr->ntp_lsw)&0xffff0000)>>16 | (ntohl(sr->ntp_msw)&0x0000ffff)<<16,
			ntohl(sr->ntp_msw),ntohl(sr->ntp_lsw), rtp_session->stats.rtcp.ssrc, ntohl(sr->pc), ntohl(sr->oc)
			);
}

static inline uint32_t calc_local_lsr_now(void)
{
	switch_time_t now;
	uint32_t ntp_sec, ntp_usec, lsr_now, sec;
	now = switch_micro_time_now();
	sec = (uint32_t)(now/1000000);        /* convert to seconds     */
	ntp_sec = sec+NTP_TIME_OFFSET;  /* convert to NTP seconds */
	ntp_usec = (uint32_t)(now - ((switch_time_t) sec*1000000)); /* remove seconds to keep only the microseconds */

	lsr_now = (uint32_t)(ntp_usec*0.065536) | (ntp_sec&0x0000ffff)<<16; /* 0.065536 is used for convertion from useconds to fraction of 65536 (x65536/1000000) */

	return lsr_now;
}

//#define DEBUG_RTCP
/* extra param is for duplicates (received NACKed packets) */ 
static void rtcp_generate_report_block(switch_rtp_t *rtp_session, struct switch_rtcp_report_block *rtcp_report_block, 
		int16_t extra_expected)
{
#ifdef DEBUG_RTCP
	switch_core_session_t *session = switch_core_memory_pool_get_data(rtp_session->pool, "__session");
#endif
	switch_rtcp_numbers_t * stats=&rtp_session->stats.rtcp;
	uint32_t expected_pkt, dlsr = 0;
	int32_t pkt_lost;

	/* Packet loss */
	if (stats->rtcp_rtp_count == 0) {
		expected_pkt = stats->high_ext_seq_recv - stats->base_seq + 1;
	} else {
		expected_pkt = stats->high_ext_seq_recv - stats->last_rpt_ext_seq + extra_expected;
	}

	pkt_lost = expected_pkt - stats->period_pkt_count;
	if (pkt_lost < 0) pkt_lost = 0;

	stats->cum_lost=stats->cum_lost+pkt_lost;
	if (expected_pkt > 0 && pkt_lost > 0) {
		rtcp_report_block->fraction = (pkt_lost == expected_pkt ? 255 : (uint8_t) (pkt_lost * 256 / expected_pkt));             /* if X packets were expected and X was lost, we want 0xff to be reported, not 0 */
	} else {
		rtcp_report_block->fraction = 0;
	}
	stats->fraction_lost = rtcp_report_block->fraction;
#if SWITCH_BYTE_ORDER == __BIG_ENDIAN
	rtcp_report_block->lost = stats->cum_lost;
#else
	/* Reversing byte order for 24bits */
	rtcp_report_block->lost = htonl(stats->cum_lost) >> 8;
#endif

#ifdef DEBUG_RTCP
			if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO])
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_CRIT, "rtcp_generate_sr: stats_ssrc[%u]\nreceived[%d]\nexpected[%d]\ncum[%d]\nlost[%d|%d/256]pkt\nlast_seq[%d]\ncyc[%d]\nlast_rpt_seq[%d]\ncyc[%d]\nssrc[%d]\n",
						rtp_session->remote_ssrc, stats->period_pkt_count, expected_pkt,
						stats->cum_lost, pkt_lost, rtcp_report_block->fraction, stats->high_ext_seq_recv&0x0000ffff,
						stats->cycle, stats->last_rpt_ext_seq&0x0000ffff, stats->last_rpt_cycle, rtp_session->stats.rtcp.peer_ssrc
						);
#endif
	rtcp_report_block->highest_sequence_number_received = htonl(stats->high_ext_seq_recv);

	/* Jitter */
	rtcp_report_block->jitter = htonl((uint32_t)stats->inter_jitter);

	/* Delay since Last Sender Report (DLSR) : 32bits, 1/65536 seconds */
	if (stats->last_recv_lsr_local) {
		uint32_t lsr_now = calc_local_lsr_now();
		/* check lsr_now: what we just read from clock may be in the past (race cond), don't send huge dlsr due to uint wrap around */
		if (lsr_now > stats->last_recv_lsr_local) {
			dlsr = lsr_now - stats->last_recv_lsr_local;
		}
	}
	rtcp_report_block->lsr = stats->last_recv_lsr_peer;
	rtcp_report_block->dlsr = htonl(dlsr);
	if (rtp_session->stats.rtcp.peer_ssrc) {
		rtcp_report_block->ssrc = htonl(rtp_session->stats.rtcp.peer_ssrc ? rtp_session->stats.rtcp.peer_ssrc : rtp_session->remote_ssrc);
	} else {
		/* if remote is not sending rtcp reports, take ssrc as assigned from rtp */
		rtcp_report_block->ssrc = htonl(rtp_session->remote_ssrc);
	}
	
	stats->rtcp_rtp_count++;
}

static void rtcp_stats_init(switch_rtp_t *rtp_session)
{
	switch_rtcp_numbers_t * stats = &rtp_session->stats.rtcp;
	srtp_hdr_t * hdr = &rtp_session->last_rtp_hdr;
	switch_core_session_t *session = switch_core_memory_pool_get_data(rtp_session->pool, "__session");
	stats->ssrc = ntohl(hdr->ssrc);
	stats->last_rpt_ts = rtp_session->write_timer.samplecount;
	stats->init = 1;
	stats->last_rpt_ext_seq = 0;
	stats->last_rpt_cycle = 0;
	stats->last_pkt_tsdiff = 0;
	stats->inter_jitter = 0;
	stats->cycle = 0;
	stats->high_ext_seq_recv = ntohs((uint16_t)hdr->seq);
	stats->base_seq = ntohs((uint16_t)hdr->seq);
	stats->bad_seq = (1<<16) + 1; /* Make sure we wont missmatch 2 consecutive packets, so seq == bad_seq is false */
	stats->cum_lost = 0;
	stats->period_pkt_count = 0;
	stats->sent_pkt_count = 0;
	stats->pkt_count = 0;
	stats->rtcp_rtp_count = 0;

	if (!rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "rtcp_stats_init: %s rtcp disabled\n", rtp_type(rtp_session));
	} else if (!rtp_session->rtcp_sock_output) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "rtcp_stats_init: %s no rtcp socket\n", rtp_type(rtp_session));
	} else if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_PASSTHRU]) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "rtcp_stats_init: %s rtcp passthru\n", rtp_type(rtp_session));
	} else {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "rtcp_stats_init: %s ssrc[%u] base_seq[%u]\n", rtp_type(rtp_session), stats->ssrc, stats->base_seq);
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP] && (switch_core_media_codec_get_cap(rtp_session->session,
															SWITCH_MEDIA_TYPE_AUDIO, SWITCH_CODEC_FLAG_HAS_ADJ_BITRATE))) {
			kalman_estimator_t *estimators[KALMAN_SYSTEM_MODELS];
			cusum_kalman_detector_t *detectors[KALMAN_SYSTEM_MODELS];

			rtp_session->flags[SWITCH_RTP_FLAG_ADJ_BITRATE_CAP] = 1;
			rtp_session->flags[SWITCH_RTP_FLAG_ESTIMATORS] = 1;

			rtp_session->estimators[EST_LOSS] = switch_core_alloc(rtp_session->pool, sizeof(*estimators[0]));
			switch_kalman_init(rtp_session->estimators[EST_LOSS],0.1,0.1);
			rtp_session->estimators[EST_RTT] = switch_core_alloc(rtp_session->pool, sizeof(*estimators[0]));
			switch_kalman_init(rtp_session->estimators[EST_RTT],0.03,1);
			rtp_session->detectors[EST_RTT] = switch_core_alloc(rtp_session->pool, sizeof(*detectors[0]));
			switch_kalman_cusum_init(rtp_session->detectors[EST_RTT],0.005,0.5);
			rtp_session->detectors[EST_LOSS] = switch_core_alloc(rtp_session->pool, sizeof(*detectors[0]));
			switch_kalman_cusum_init(rtp_session->detectors[EST_LOSS], 0.5, 1);
	}
}

static int rtcp_stats(switch_rtp_t *rtp_session)
{
	switch_core_session_t *session = switch_core_memory_pool_get_data(rtp_session->pool, "__session");
	srtp_hdr_t * hdr = &rtp_session->last_rtp_hdr;
	switch_rtcp_numbers_t * stats = &rtp_session->stats.rtcp;
	uint32_t packet_spacing_diff = 0, pkt_tsdiff, pkt_extended_seq;
	uint16_t pkt_seq, seq_diff, max_seq;
	const int MAX_DROPOUT = 3000;
	const int MAX_MISORDER = 100;
	const int RTP_SEQ_MOD = (1<<16);

	if(!rtp_session->rtcp_sock_output || !rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP] || rtp_session->flags[SWITCH_RTP_FLAG_RTCP_PASSTHRU] || !rtp_session->rtcp_interval)
		return 0; /* do not process RTCP in current state */

	/* In BUNDLE mode the shared audio RTP session receives both audio
	 * and video packets with different SSRCs and independent seq number spaces.
	 * Running rtcp_stats on video packets corrupts audio RTCP stats (seq tracking,
	 * jitter, loss) and triggers rtcp_stats_init on every SSRC flip (~2000+/call).
	 * Skip RTCP stats entirely for packets whose SSRC matches the known video SSRC. */
	if (rtp_session->bundle_has_video && !rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
		uint32_t pkt_ssrc = ntohl(hdr->ssrc);
		if (rtp_session->rtcp_fb_remote_ssrc && pkt_ssrc == rtp_session->rtcp_fb_remote_ssrc) {
			return 0;
		}
	}

	pkt_seq = (uint16_t) ntohs((uint16_t) rtp_session->last_rtp_hdr.seq);

	/* Detect sequence number cycle change */
	max_seq = stats->high_ext_seq_recv&0x0000ffff;
	seq_diff = pkt_seq - max_seq;

	if (seq_diff < MAX_DROPOUT) {  /* in order, with permissible gap */
		if (pkt_seq < max_seq) {
			stats->cycle++;
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "rtcp_stats:[cycle change] pkt_seq[%d] cycle[%d] max_seq[%d] stats_ssrc[%u] local_ts[%u]\n",
					pkt_seq, stats->cycle, max_seq, stats->ssrc, rtp_session->timer.samplecount);
		}
		pkt_extended_seq = stats->cycle << 16 | pkt_seq; /* getting the extended packet extended sequence ID */
		if (pkt_extended_seq > stats->high_ext_seq_recv) {
			stats->high_ext_seq_recv = pkt_extended_seq;
		}
	}
	else if (seq_diff <= (RTP_SEQ_MOD - MAX_MISORDER)) {   /* the sequence number made a very large jump */
		if (pkt_seq == stats->bad_seq) {
			rtcp_stats_init(rtp_session);
		} else {
			stats->bad_seq = (pkt_seq + 1) & (RTP_SEQ_MOD-1);
		}
		return 0; /* no stats, packet is out of sync and will be accounted as lost */
	} else {
		/* duplicate or reordered packet */
	}

	/* Verify that we are on the same stream source (we do not support multiple sources) */
	if (ntohl(hdr->ssrc) != stats->ssrc || !stats->init) {
		rtcp_stats_init(rtp_session);
	}

	stats->period_pkt_count++;
	stats->pkt_count++;
#ifdef DEBUG_RTCP
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG10, "rtcp_stats: period_pkt_count[%d]last_seq[%d]cycle[%d]stats_ssrc[%u]local_ts[%u]\n",
			stats->period_pkt_count, pkt_seq, stats->cycle, stats->ssrc, rtp_session->write_timer.samplecount);
#endif
	/* Interarrival jitter calculation */
	pkt_tsdiff = abs((int32_t)(rtp_session->timer.samplecount - ntohl(hdr->ts)));  /* relative transit times for this packet */
	if (stats->pkt_count < 2) { /* Can not compute Jitter with only one packet */
		stats->last_pkt_tsdiff = pkt_tsdiff;
	} else {
		/* Jitter : difference of relative transit times for the two packets */
		packet_spacing_diff = abs((int32_t)(pkt_tsdiff - stats->last_pkt_tsdiff));
		stats->last_pkt_tsdiff = pkt_tsdiff;
		/* Interarrival jitter estimation, "J(i) = J(i-1) + ( |D(i-1,i)| - J(i-1) )/16" */
		stats->inter_jitter = (stats->inter_jitter + (((double)packet_spacing_diff - stats->inter_jitter) /16.));
	}

#ifdef DEBUG_RTCP
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG10, "rtcp_stats: pkt_ts[%d]local_ts[%d]diff[%d]pkt_spacing[%d]inter_jitter[%f]seq[%d]stats_ssrc[%d]",
			ntohl(hdr->ts), rtp_session->timer.samplecount, pkt_tsdiff, packet_spacing_diff, stats->inter_jitter, ntohs(hdr->seq), stats->ssrc);
#endif
	return 1;
}

static void calc_bw_exp(uint32_t bps, uint8_t bits, rtcp_tmmbx_t *tmmbx)
{
	uint32_t mantissa_max, i = 0;
	uint8_t exp = 0;
	uint32_t mantissa = 0;
	uint16_t overhead = 60;

	switch_assert(bits<=32);

	mantissa_max = (1 << bits) - 1;

	for (i = 0; i < 32; ++i) {
		if (bps <= (mantissa_max << i)) {
			exp = i;
			break;
		}
	}

	mantissa = (bps >> exp);

	tmmbx->parts[0] = (uint8_t) ((exp << 2) + ((mantissa >> 15) & 0x03));
	tmmbx->parts[1] = (uint8_t) (mantissa >> 7);
	tmmbx->parts[2] = (uint8_t) ((mantissa >> 1) + ((overhead >> 8) & 0x01));
	tmmbx->parts[3] = (uint8_t) (overhead);
}

static int using_ice(switch_rtp_t *rtp_session)
{
	if (rtp_session->ice.ice_user || rtp_session->rtcp_ice.ice_user) {
		return 1;
	}

	return 0;
}

static void switch_send_rtcp_event(switch_rtp_t *rtp_session ,struct switch_rtcp_sender_report *sr,struct switch_rtcp_report_block *rtcp_report_block)
{
	if (sr && rtcp_report_block) {
		switch_event_t *event;

		if (switch_event_create(&event, SWITCH_EVENT_SEND_RTCP_MESSAGE) == SWITCH_STATUS_SUCCESS) {
				char value[30];
				char header[50];
				uint32_t tmpLost;
				char *uuid = switch_core_session_get_uuid(rtp_session->session);
				if (uuid) {
						switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Unique-ID", switch_core_session_get_uuid(rtp_session->session));
				}

				snprintf(value, sizeof(value), "%.8x", rtp_session->stats.rtcp.ssrc);
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "SSRC", value);

				snprintf(value, sizeof(value), "%u", ntohl(sr->sender_info.ntp_msw));
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "NTP-Most-Significant-Word", value);

				snprintf(value, sizeof(value), "%u", ntohl(sr->sender_info.ntp_lsw));
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "NTP-Least-Significant-Word", value);

				snprintf(value, sizeof(value), "%u", ntohl(sr->sender_info.ts));
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "RTP-Timestamp", value);

				snprintf(value, sizeof(value), "%u", ntohl(sr->sender_info.pc));
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Sender-Packet-Count", value);

				snprintf(value, sizeof(value), "%u", ntohl(sr->sender_info.oc));
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Octect-Packet-Count", value);

				snprintf(value, sizeof(value), "%u", ntohl(sr->sender_info.ts));
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Last-RTP-Timestamp", value);

				snprintf(value, sizeof(value), "%" SWITCH_TIME_T_FMT, switch_time_now());
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Capture-Time", value);

				/* Add sources info */
				snprintf(header, sizeof(header), "Source-SSRC");
				snprintf(value, sizeof(value), "%.8x", rtp_session->stats.rtcp.peer_ssrc);
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, header, value);
				snprintf(header, sizeof(header), "Source-Fraction");
				snprintf(value, sizeof(value), "%u", (uint8_t)rtcp_report_block->fraction);
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, header, value);
				snprintf(header, sizeof(header), "Source-Lost");
#if SWITCH_BYTE_ORDER == __BIG_ENDIAN
				tmpLost = rtcp_report_block->lost; /* signed 24bit will extended signess to int32_t automatically */
#else
				tmpLost = ntohl(rtcp_report_block->lost)>>8;
				tmpLost = tmpLost | ((tmpLost & 0x00800000) ? 0xff000000 : 0x00000000); /* ...and signess compensation */
#endif
				snprintf(value, sizeof(value), "%u", tmpLost);
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, header, value);
				snprintf(header, sizeof(header), "Source-Highest-Sequence-Number-Received");
				snprintf(value, sizeof(value), "%u", ntohl(rtcp_report_block->highest_sequence_number_received));
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, header, value);
				snprintf(header, sizeof(header), "Source-Jitter");
				snprintf(value, sizeof(value), "%u", ntohl(rtcp_report_block->jitter));
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, header, value);
				snprintf(header, sizeof(header), "Source-LSR");
				snprintf(value, sizeof(value), "%u", ntohl(rtcp_report_block->lsr));
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, header, value);
				snprintf(header, sizeof(header), "Source-DLSR");
				snprintf(value, sizeof(value), "%u", ntohl(rtcp_report_block->dlsr));
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, header, value);

				switch_event_fire(&event);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG10, "Dispatched RTCP SEND event\n");
		}
	}
}

#define MAX_NACK 10
static int check_rtcp_and_ice(switch_rtp_t *rtp_session)
{
	int ret = 0;
	int rtcp_ok = 0, rtcp_cyclic = 0, rtcp_fb = 0, force_send_rr = 0;
	switch_time_t now = switch_micro_time_now();
	int rate = 0, nack_ttl = 0, nack_dup = 0; 
	uint32_t cur_nack[MAX_NACK] = { 0 };
	uint16_t seq = 0;


	if (!rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] &&
		rtp_session->flags[SWITCH_RTP_FLAG_AUTO_CNG] &&
		rtp_session->send_msg.header.ts &&
		rtp_session->cng_pt != INVALID_PT &&
		(rtp_session->write_timer.samplecount - rtp_session->last_write_samplecount >= rtp_session->samples_per_interval * 60)) {
		uint8_t data[10] = { 0 };
		switch_frame_flag_t frame_flags = SFF_NONE;
		data[0] = 65;
		rtp_session->cn++;

		get_next_write_ts(rtp_session, 0, SWITCH_FALSE);
		rtp_session->send_msg.header.ts = htonl(rtp_session->ts);

		switch_rtp_write_manual(rtp_session, (void *) data, 2, 0, rtp_session->cng_pt, ntohl(rtp_session->send_msg.header.ts), &frame_flags);

		if (switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_USE_TIMER)) {
			rtp_session->last_write_samplecount = rtp_session->write_timer.samplecount;
		}
	}

	rate = rtp_session->rtcp_interval;

	if (rtp_session->flags[SWITCH_RTP_FLAG_NACK] && rtp_session->vb) {
		int n;
		for (n = 0; n < MAX_NACK; n++) {
			uint32_t nack = switch_jb_pop_nack(rtp_session->vb);

			if (!nack) break;

			seq = ntohs(nack & 0xFFFF);

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "%s Got NACK [%u][0x%x] for seq %u\n",
					switch_core_session_get_name(rtp_session->session), nack, nack, seq);

			cur_nack[nack_ttl++] = nack;
		}
		if (nack_ttl) {
			rtcp_ok = 1;
			rtcp_fb = 1;
		}
	}



	if (rtp_session->rtcp_sent_packets < 4) {
		rate = 4000;
	}

	/* Video feedback (PLI/FIR/TMMBR/TMMBN) is latency-critical and must not be gated by RTCP warmup;
	 * the warmup rate only throttles cyclic SR/RR. */
	if (rtp_session->pli_count || rtp_session->fir_count || rtp_session->tmmbr || rtp_session->tmmbn) {
		rtcp_ok = 1;
		rtcp_fb = 1;
	}

	if (rtp_session->send_rr) {
		rtp_session->send_rr = 0;
		rtcp_ok = 1;
		force_send_rr = 1;
	}

	//switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "TIME CHECK %d > %d\n", (int)((now - rtp_session->rtcp_last_sent) / 1000), rate);

	if (!rtcp_ok && (!rtp_session->rtcp_last_sent || (int)((now - rtp_session->rtcp_last_sent) / 1000) > rate)) {
		//switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "TIME UP\n");
		rtcp_cyclic = 1;
		rtcp_ok = 1;
	}

	if (rtcp_ok && using_ice(rtp_session)) {
		if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
			if (!rtp_session->ice.rready) {
				rtcp_ok = 0;
			}
		} else {
			if (!rtp_session->rtcp_ice.rready) {
				rtcp_ok = 0;
			}
		}
	}

	//switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "WTF %d %d %d %d\n", rate, rtp_session->rtcp_sent_packets, rtcp_ok, nack_ttl);

	/* Skip RTCP report sending when rtcp_interval is 0 (ICE-only activation) */
	if (rtp_session->rtcp_sock_output && rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP] && !rtp_session->flags[SWITCH_RTP_FLAG_RTCP_PASSTHRU] && rtp_session->rtcp_interval && rtcp_ok) {
		switch_rtcp_numbers_t * stats = &rtp_session->stats.rtcp;
		struct switch_rtcp_receiver_report *rr;
		struct switch_rtcp_sender_report *sr;
		struct switch_rtcp_report_block *rtcp_report_block = NULL;
		switch_size_t rtcp_bytes = sizeof(struct switch_rtcp_hdr_s)+sizeof(uint32_t); /* add size of the packet header and the ssrc */
		switch_rtcp_hdr_t *sdes;
		sdes_ssrc_t *sdes_ssrc;
		uint8_t *p;
		switch_size_t sdes_bytes = sizeof(struct switch_rtcp_hdr_s);
		switch_rtcp_sdes_unit_t *unit;
		struct switch_rtcp_sender_info *rtcp_sender_info = 0;
		switch_bool_t is_only_receiver = FALSE;
		switch_bool_t report_sent = FALSE;
		if (!rtcp_fb) {
			rtp_session->rtcp_last_sent = now;
			rtp_session->rtcp_sent_packets++;
		}

		if (rtp_has_video_feedback(rtp_session) &&
				rtp_session->vb && rtcp_cyclic) {
				nack_dup = rtp_session->prev_nacks_inflight;
				rtp_session->prev_nacks_inflight = 0;
		}

		rtp_session->rtcp_send_msg.header.version = 2;
		rtp_session->rtcp_send_msg.header.p = 0;

		if ((switch_core_session_media_flow(rtp_session->session, SWITCH_MEDIA_TYPE_AUDIO) == SWITCH_MEDIA_FLOW_RECVONLY) ||
				switch_core_session_media_flow(rtp_session->session, SWITCH_MEDIA_TYPE_VIDEO) == SWITCH_MEDIA_FLOW_RECVONLY) {
			is_only_receiver = TRUE;
		}
		if (!rtp_session->stats.rtcp.sent_pkt_count || is_only_receiver || force_send_rr) {
			rtp_session->rtcp_send_msg.header.type = _RTCP_PT_RR; /* Receiver report */
			rr=(struct switch_rtcp_receiver_report*) rtp_session->rtcp_send_msg.body;
			rr->ssrc = htonl(rtp_session->ssrc);
			rtcp_report_block = &rr->report_block;
			rtcp_bytes += sizeof(struct switch_rtcp_report_block);
			rtcp_generate_report_block(rtp_session, rtcp_report_block, nack_dup);
			rtp_session->rtcp_send_msg.header.count = 1; /* reception report block count */
			report_sent = TRUE;
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "Sending RTCP RR (ssrc=%u)\n", rtp_session->ssrc);

		} else {
			rtp_session->rtcp_send_msg.header.type = _RTCP_PT_SR; /* Sender report */
			sr = (struct switch_rtcp_sender_report*) rtp_session->rtcp_send_msg.body;
			sr->ssrc = htonl(rtp_session->ssrc);
			rtcp_sender_info = &sr->sender_info;
			rtcp_generate_sender_info(rtp_session, rtcp_sender_info);
			rtcp_bytes += sizeof(struct switch_rtcp_sender_info);
			if (!rtcp_cyclic && rtcp_fb) {
				 /* rtcp-fb only, don't send receive report block */
				rtp_session->rtcp_send_msg.header.count = 0;
			} else {
				rtcp_report_block = &sr->report_block;
				rtcp_bytes += sizeof(struct switch_rtcp_report_block);
				rtcp_generate_report_block(rtp_session, rtcp_report_block, nack_dup);
				rtp_session->rtcp_send_msg.header.count = 1; /* reception report block count */
				report_sent = TRUE;
				stats->sent_pkt_count = 0;
				if ((!rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && rtp_session->flags[SWITCH_RTP_FLAG_AUDIO_FIRE_SEND_RTCP_EVENT]) ||
					(rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && rtp_session->flags[SWITCH_RTP_FLAG_VIDEO_FIRE_SEND_RTCP_EVENT])) {
 					switch_send_rtcp_event(rtp_session, sr, rtcp_report_block);
				}
			}
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "Sending RTCP SR (ssrc=%u)\n", rtp_session->ssrc);
		}

		if (report_sent && rtp_session->rtcp_probe) {
			switch_rtcp_report_data_t report_data = {0};
			rtcp_pt_t type = (rtp_session->stats.rtcp.sent_pkt_count || force_send_rr) ? _RTCP_PT_RR : _RTCP_PT_SR;
			switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
			report_data.rtcp_type = type;
			report_data.ssrc = rtcp_report_block ? rtcp_report_block->ssrc : 0;
			report_data.rtcp_data.report_block = rtcp_report_block;
			if (channel && switch_channel_test_flag(channel, CF_ENABLE_RTCP_PROBE)) {
#ifdef DEBUG_HOMER
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "[ours] RTCP probe report block (pt=%u, ssrc=%u, ia_jitter=%u) [type=%s remote_ssrc=%u peer_ssrc=%u]\n",
					type, ntohl(rtcp_report_block->ssrc), ntohl(rtcp_report_block->jitter), rtp_type(rtp_session), rtp_session->remote_ssrc, rtp_session->stats.rtcp.peer_ssrc);
#endif
				if (rtp_session->remote_ssrc != ntohl(rtcp_report_block->ssrc)) {
#ifdef DEBUG_HOMER
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Skip RTCP probe report for %s with pt=%u and probably sloppy jitter of %u, as ssrc=%u does not match selected remote ssrc=%u\n",
						rtp_type(rtp_session), rtp_session->rtcp_send_msg.header.type, ntohl(rtcp_report_block->jitter), ntohl(rtcp_report_block->ssrc), rtp_session->remote_ssrc);
#endif
				} else if (RTCP_BUG_SSRC == ntohl(rtcp_report_block->ssrc)) {
#ifdef DEBUG_HOMER
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Skip RTCP probe report for %s with pt=%u and probably sloppy jitter of %u, as ssrc=%u matches RTCP bug ssrc=%u\n",
						rtp_type(rtp_session), rtp_session->rtcp_send_msg.header.type, ntohl(rtcp_report_block->jitter), ntohl(rtcp_report_block->ssrc), RTCP_BUG_SSRC);
#endif
				} else {
					if (ntohl(rtcp_report_block->jitter) > HIGH_JITTER_LOG_THRESHOLD) {
#ifdef DEBUG_HOMER
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "(huge jitter) [ours] RTCP probe report block (pt=%u, ssrc=%u, ia_jitter=%u) [type=%s remote_ssrc=%u peer_ssrc=%u]\n",
							type, ntohl(rtcp_report_block->ssrc), ntohl(rtcp_report_block->jitter), rtp_type(rtp_session), rtp_session->remote_ssrc, rtp_session->stats.rtcp.peer_ssrc);
#endif
					}
					rtp_session->rtcp_probe(channel, rtp_session, TRUE, &report_data, rtcp_sender_info);
				}
			}
		}

		rtp_session->rtcp_send_msg.header.length = htons((uint16_t)(rtcp_bytes / 4) - 1);

		if (rtp_has_video_feedback(rtp_session)) {
			if (rtp_session->pli_count) {
				switch_rtcp_ext_hdr_t *ext_hdr;

				p = (uint8_t *) (&rtp_session->rtcp_send_msg) + rtcp_bytes;
				ext_hdr = (switch_rtcp_ext_hdr_t *) p;

				ext_hdr->version = 2;
				ext_hdr->p = 0;
				ext_hdr->fmt = _RTCP_PSFB_PLI;
				ext_hdr->pt = _RTCP_PT_PSFB;

				ext_hdr->send_ssrc = htonl(rtp_feedback_local_ssrc(rtp_session));
				ext_hdr->recv_ssrc = htonl(rtp_feedback_remote_ssrc(rtp_session));
				rtp_session->rtcp_vstats.video_in.pli_count++;
				if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_WRITE]) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG_CLEAN(rtp_session->session), SWITCH_LOG_CONSOLE,
						"RTCP feedback send PLI local_ssrc=%u remote_ssrc=%u\n",
						rtp_feedback_local_ssrc(rtp_session), rtp_feedback_remote_ssrc(rtp_session));
				}
				ext_hdr->length = htons((uint8_t)(sizeof(switch_rtcp_ext_hdr_t) / 4) - 1);
				rtcp_bytes += sizeof(switch_rtcp_ext_hdr_t);
				rtp_session->pli_count = 0;
			}

			if (rtp_session->flags[SWITCH_RTP_FLAG_NACK] && nack_ttl > 0) {
				int n = 0;

				rtp_session->rtcp_vstats.video_in.nack_count++;
				for (n = 0; n < nack_ttl; n++) {
					switch_rtcp_ext_hdr_t *ext_hdr;
					uint32_t *nack;
					p = (uint8_t *) (&rtp_session->rtcp_send_msg) + rtcp_bytes;
					ext_hdr = (switch_rtcp_ext_hdr_t *) p;

					ext_hdr->version = 2;
					ext_hdr->p = 0;
					ext_hdr->fmt = _RTCP_RTPFB_NACK;
					ext_hdr->pt = _RTCP_PT_RTPFB;
					ext_hdr->send_ssrc = htonl(rtp_feedback_local_ssrc(rtp_session));
					ext_hdr->recv_ssrc = htonl(rtp_feedback_remote_ssrc(rtp_session));
					ext_hdr->length = htons(3);
					p += sizeof(switch_rtcp_ext_hdr_t);
					nack = (uint32_t *) p;
					*nack = cur_nack[n];
					if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_WRITE]) {
						uint32_t nack_word = ntohl(cur_nack[n]);
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG_CLEAN(rtp_session->session), SWITCH_LOG_CONSOLE,
							"RTCP feedback send NACK local_ssrc=%u remote_ssrc=%u pid=%u blp=0x%04x\n",
							rtp_feedback_local_ssrc(rtp_session), rtp_feedback_remote_ssrc(rtp_session),
							(uint16_t)(nack_word >> 16), (uint16_t)nack_word);
					}

					rtcp_bytes += sizeof(switch_rtcp_ext_hdr_t) + sizeof(cur_nack[n]);
					cur_nack[n] = 0;
				}
				rtp_session->prev_nacks_inflight = n;
			}

			if (rtp_session->fir_count) {
				switch_rtcp_ext_hdr_t *ext_hdr;
				rtcp_fir_t *fir;

				if (switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_OLD_FIR)) {
					p = (uint8_t *) (&rtp_session->rtcp_send_msg) + rtcp_bytes;
					ext_hdr = (switch_rtcp_ext_hdr_t *) p;

					ext_hdr->version = 2;
					ext_hdr->pt = _RTCP_PT_FIR;
					rtcp_bytes += sizeof(switch_rtcp_ext_hdr_t);
				}


				p = (uint8_t *) (&rtp_session->rtcp_send_msg) + rtcp_bytes;
				ext_hdr = (switch_rtcp_ext_hdr_t *) p;

				p += sizeof(switch_rtcp_ext_hdr_t);
				fir = (rtcp_fir_t *) p;

				ext_hdr->version = 2;
				ext_hdr->p = 0;
				ext_hdr->fmt = _RTCP_PSFB_FIR;
				ext_hdr->pt = _RTCP_PT_PSFB;

				ext_hdr->send_ssrc = htonl(rtp_feedback_local_ssrc(rtp_session));
				ext_hdr->recv_ssrc = htonl(rtp_feedback_remote_ssrc(rtp_session));

				fir->ssrc = htonl(rtp_feedback_remote_ssrc(rtp_session));
				fir->seq = rtp_session->fir_seq;
				fir->r1 = fir->r2 = fir->r3 = 0;

				rtp_session->rtcp_vstats.video_in.fir_count++;
				if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_WRITE]) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG_CLEAN(rtp_session->session), SWITCH_LOG_CONSOLE,
						"RTCP feedback send FIR local_ssrc=%u remote_ssrc=%u fir_seq=%u\n",
						rtp_feedback_local_ssrc(rtp_session), rtp_feedback_remote_ssrc(rtp_session), rtp_session->fir_seq);
				}
				rtp_session->fir_seq++;

				ext_hdr->length = htons((uint8_t)((sizeof(switch_rtcp_ext_hdr_t) + sizeof(rtcp_fir_t)) / 4) - 1);
				rtcp_bytes += sizeof(switch_rtcp_ext_hdr_t) + sizeof(rtcp_fir_t);
				rtp_session->fir_count = 0;
			}

			//if (!rtp_session->tmmbr && rtp_session->cur_tmmbr) {
			//	rtp_session->tmmbr = rtp_session->cur_tmmbr;
			//}

			while (rtp_session->tmmbr || rtp_session->tmmbn) {
				switch_rtcp_ext_hdr_t *ext_hdr;
				rtcp_tmmbx_t *tmmbx;
				uint32_t bps = 0;
				p = (uint8_t *) (&rtp_session->rtcp_send_msg) + rtcp_bytes;
				ext_hdr = (switch_rtcp_ext_hdr_t *) p;

				p += sizeof(switch_rtcp_ext_hdr_t);
				tmmbx = (rtcp_tmmbx_t *) p;

				ext_hdr->version = 2;
				ext_hdr->p = 0;
				ext_hdr->pt = _RTCP_PT_RTPFB;
				ext_hdr->send_ssrc = htonl(rtp_feedback_local_ssrc(rtp_session));
				ext_hdr->recv_ssrc = 0;

				if (rtp_session->tmmbr) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG2, "Sending RTCP TMMBR %u\n", rtp_session->tmmbr);
					ext_hdr->fmt = _RTCP_RTPFB_TMMBR;
					bps = rtp_session->tmmbr;
					rtp_session->tmmbr = 0;
				} else {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG2, "Sending RTCP TMMBN %u\n", rtp_session->tmmbr);
					ext_hdr->fmt = _RTCP_RTPFB_TMMBN;
					bps = rtp_session->tmmbn;
					rtp_session->tmmbn = 0;
				}

				tmmbx->ssrc = htonl(rtp_feedback_remote_ssrc(rtp_session));
				calc_bw_exp(bps, 17, tmmbx);

				ext_hdr->length = htons((uint8_t)((sizeof(switch_rtcp_ext_hdr_t) + sizeof(rtcp_tmmbx_t)) / 4) - 1);
				rtcp_bytes += sizeof(switch_rtcp_ext_hdr_t) + sizeof(rtcp_tmmbx_t);
			}

		}

		//SDES + CNAME
		p = (uint8_t *) (&rtp_session->rtcp_send_msg) + rtcp_bytes;
		sdes_ssrc = (sdes_ssrc_t *) p;
		sdes = &sdes_ssrc->header;
		sdes->version = 2;
		sdes->type = _RTCP_PT_SDES;
		sdes->count = 1;
		sdes->p = 0;
		sdes_ssrc->ssrc = htonl(rtp_session->ssrc);
		sdes_bytes += sizeof(uint32_t);


		p = (uint8_t *) (sdes) + sdes_bytes;
		unit = (switch_rtcp_sdes_unit_t *) p;
		unit->type = _RTCP_SDES_CNAME;
		snprintf((char *)unit->value, 80, "%x", rtp_session->ssrc);
		unit->length = strlen((char *)unit->value);
		sdes_bytes += sizeof(switch_rtcp_sdes_unit_t) + unit->length;


		p += sizeof(switch_rtcp_sdes_unit_t) + unit->length;
		unit = (switch_rtcp_sdes_unit_t *) p;
		unit->type = _RTCP_SDES_NOTE;
		snprintf((char *)unit->value, 80, "FreeSWITCH.org -- Come to ClueCon.com");
		unit->length = strlen((char *)unit->value);
		sdes_bytes += sizeof(switch_rtcp_sdes_unit_t) + unit->length;

		sdes_bytes ++;//END

		sdes_bytes += 4 - (sdes_bytes % 4);

		sdes->length = htons((uint16_t)(sdes_bytes / 4) - 1);
		rtcp_bytes += sdes_bytes;

		/* Prepare next report */
		if (rtp_session->rtcp_send_msg.header.count) {
			stats->last_rpt_cycle = stats->cycle;
			stats->last_rpt_ext_seq = stats->high_ext_seq_recv;
			stats->last_rpt_ts = rtp_session->write_timer.samplecount;
			stats->period_pkt_count = 0;
		}



#ifdef ENABLE_SRTP
		switch_mutex_lock(rtp_session->ice_mutex);
		if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND]) {
			int stat = 0;
			int sbytes = (int) rtcp_bytes;

			if (!rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_MKI]) {
				stat = srtp_protect_rtcp(rtp_session->send_ctx[rtp_session->srtp_idx_rtcp], &rtp_session->rtcp_send_msg.header, &sbytes);
			} else {
				stat = srtp_protect_rtcp_mki(rtp_session->send_ctx[rtp_session->srtp_idx_rtcp], &rtp_session->rtcp_send_msg.header, &sbytes, 1, SWITCH_CRYPTO_MKI_INDEX);
			}

			if (stat) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Error: SRTP RTCP protection failed with code %d\n", stat);
				switch_mutex_unlock(rtp_session->ice_mutex);
				goto end;
			} else {
				rtcp_bytes = sbytes;
			}
		}
		switch_mutex_unlock(rtp_session->ice_mutex);
#endif

		//#define DEBUG_EXTRA
#ifdef DEBUG_EXTRA
		{
			const char *old_host;
			char bufb[50];
			old_host = switch_get_addr(bufb, sizeof(bufb), rtp_session->rtcp_remote_addr);
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_CRIT, "%s SEND %s RTCP %s:%d %ld\n",
							  rtp_session_name(rtp_session),
							  rtp_type(rtp_session),
							  old_host,
							  switch_sockaddr_get_port(rtp_session->rtcp_remote_addr),
							  rtcp_bytes);
		}
#endif
		if (switch_rtp_sendto(rtp_session, rtp_session->rtcp_sock_output, rtp_session->rtcp_remote_addr, 0, (void *)&rtp_session->rtcp_send_msg, &rtcp_bytes ) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,"RTCP packet not written\n");
		} else {
			rtp_session->stats.inbound.period_packet_count = 0;
		}
	}

	if (rtp_session->ice.ice_user) {
		if (ice_out(rtp_session, &rtp_session->ice, SWITCH_FALSE) == SWITCH_STATUS_GENERR) {
			ret = -1;
			goto end;
		}
	}

	if (!rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
		if (rtp_session->rtcp_ice.ice_user) {
			if (ice_out(rtp_session, &rtp_session->rtcp_ice, SWITCH_FALSE) == SWITCH_STATUS_GENERR) {
				ret = -1;
				goto end;
			}
		}
	}

 end:

	return ret;
}

SWITCH_DECLARE(void) switch_rtp_ping(switch_rtp_t *rtp_session)
{
	check_rtcp_and_ice(rtp_session);
}

SWITCH_DECLARE(void) switch_rtp_get_random(void *buf, uint32_t len)
{
#ifdef HAVE_OPENSSL
	RAND_bytes(buf, len);
#else
	switch_stun_random_string(buf, len, NULL);
#endif
}


SWITCH_DECLARE(void) switch_rtp_shutdown(void)
{
	switch_core_port_allocator_t *alloc = NULL;
	switch_hash_index_t *hi;
	const void *var;
	void *val;

	if (!global_init) {
		return;
	}

	switch_mutex_lock(port_lock);

	for (hi = switch_core_hash_first(alloc_hash); hi; hi = switch_core_hash_next(&hi)) {
		switch_core_hash_this(hi, &var, NULL, &val);
		if ((alloc = (switch_core_port_allocator_t *) val)) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Destroy port allocator for %s\n", (char *) var);
			switch_core_port_allocator_destroy(&alloc);
		}
	}

	switch_core_hash_destroy(&alloc_hash);
	switch_mutex_unlock(port_lock);

#ifdef ENABLE_SRTP
	srtp_crypto_kernel_shutdown();
#endif
	switch_rtp_dtls_destroy();
}

SWITCH_DECLARE(switch_port_t) switch_rtp_set_start_port(switch_port_t port)
{
	if (port) {
		if (port_lock) {
			switch_mutex_lock(port_lock);
		}
		START_PORT = port;
		if (port_lock) {
			switch_mutex_unlock(port_lock);
		}
	}
	return START_PORT;
}

SWITCH_DECLARE(switch_port_t) switch_rtp_set_end_port(switch_port_t port)
{
	if (port) {
		if (port_lock) {
			switch_mutex_lock(port_lock);
		}
		END_PORT = port;
		if (port_lock) {
			switch_mutex_unlock(port_lock);
		}
	}
	return END_PORT;
}

SWITCH_DECLARE(uint16_t) switch_rtp_set_start_sequence(uint16_t sequence)
{
	if (sequence) {
		START_SEQUENCE = sequence;
	}
	return START_SEQUENCE;
}

SWITCH_DECLARE(uint16_t) switch_rtp_set_end_sequence(uint16_t sequence)
{
	if (sequence) {
		END_SEQUENCE = sequence;
	}
	return END_SEQUENCE;
}

SWITCH_DECLARE(uint16_t) switch_rtp_request_sequence(void)
{
	return (((uint16_t)rand()) % (END_SEQUENCE - START_SEQUENCE + 1) + START_SEQUENCE);
}

SWITCH_DECLARE(double) switch_rtp_set_mos_packet_loss_penalty(double penalty)
{
	if (penalty) {
		rtp_mos_packet_loss_penalty = penalty;
	}
	return rtp_mos_packet_loss_penalty;
}

SWITCH_DECLARE(double) switch_rtp_set_mos_jitter_penalty(double penalty)
{
	if (penalty) {
		rtp_mos_jitter_penalty = penalty;
	}
	return rtp_mos_jitter_penalty;	
}

SWITCH_DECLARE(double) switch_rtp_set_publish_stats_interval_ms(int interval)
{
	if (interval >= 0) {
		rtp_publish_stats_interval_ms = interval;
	}
	return rtp_publish_stats_interval_ms;	
}

SWITCH_DECLARE(void) switch_rtp_release_port(const char *ip, switch_port_t port)
{
	switch_core_port_allocator_t *alloc = NULL;

	if (!ip || !port) {
		return;
	}

	switch_mutex_lock(port_lock);
	if ((alloc = switch_core_hash_find(alloc_hash, ip))) {
		switch_core_port_allocator_free_port(alloc, port);
	}
	switch_mutex_unlock(port_lock);

}

SWITCH_DECLARE(switch_port_t) switch_rtp_request_port(const char *ip)
{
	switch_port_t port = 0;
	switch_core_port_allocator_t *alloc = NULL;

	switch_mutex_lock(port_lock);
	alloc = switch_core_hash_find(alloc_hash, ip);
	if (!alloc) {
		if (switch_core_port_allocator_new(ip, START_PORT, END_PORT, SPF_EVEN, &alloc) != SWITCH_STATUS_SUCCESS) {
			abort();
		}

		switch_core_hash_insert(alloc_hash, ip, alloc);
	}

	if (switch_core_port_allocator_request_port(alloc, &port) != SWITCH_STATUS_SUCCESS) {
		port = 0;
	}

	switch_mutex_unlock(port_lock);
	return port;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_set_payload_map(switch_rtp_t *rtp_session, payload_map_t **pmap)
{

	if (rtp_session) {
		switch_mutex_lock(rtp_session->flag_mutex);
		rtp_session->pmaps = pmap;
		switch_mutex_unlock(rtp_session->flag_mutex);
		return SWITCH_STATUS_SUCCESS;
	}

	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(void) switch_rtp_intentional_bugs(switch_rtp_t *rtp_session, switch_rtp_bug_flag_t bugs)
{
	rtp_session->rtp_bugs = bugs;

	if ((rtp_session->rtp_bugs & RTP_BUG_START_SEQ_AT_ZERO)) {
		rtp_session->seq = 0;
	}

}


/* The cleanup list guarded by sock_mutex lives on the pool, and the audio, video
 * and T.38 rtp_sessions of one call share one pool. So the mutex is attached to
 * the pool (userdata), not to the rtp_session: every session on a pool gets the
 * same lock. Allocated from the pool, so it outlives all of them. */
static switch_mutex_t *rtp_get_pool_sock_mutex(switch_memory_pool_t *pool)
{
	switch_mutex_t *sock_mutex;

	switch_mutex_lock(sock_mutex_init_lock);
	sock_mutex = (switch_mutex_t *) switch_core_memory_pool_get_data(pool, "_rtp_sock_mutex");
	if (!sock_mutex) {
		switch_mutex_init(&sock_mutex, SWITCH_MUTEX_NESTED, pool);
		switch_core_memory_pool_set_data(pool, "_rtp_sock_mutex", sock_mutex);
	}
	switch_mutex_unlock(sock_mutex_init_lock);

	return sock_mutex;
}

/* Socket create/close/pollset all mutate the pool's APR cleanup list from several
 * threads under different outer locks, which can corrupt it into a cycle. These
 * wrappers serialize them under sock_mutex, always taken innermost (leaf lock, so
 * no new lock-order hazard). Use them instead of switch_socket_* on the RTP pool. */
static switch_status_t rtp_socket_create(switch_rtp_t *rtp_session, switch_socket_t **new_sock, int family)
{
	switch_status_t status;
	switch_mutex_lock(rtp_session->sock_mutex);
	status = switch_socket_create(new_sock, family, SOCK_DGRAM, 0, rtp_session->pool);
	switch_mutex_unlock(rtp_session->sock_mutex);
	return status;
}

static void rtp_socket_close(switch_rtp_t *rtp_session, switch_socket_t *sock)
{
	/* switch_socket_close() derefs sock->pool; switch_rtp_destroy can pass a NULL
	 * sock_output (remote never set), so guard here rather than at each caller. */
	if (!sock) {
		return;
	}
	switch_mutex_lock(rtp_session->sock_mutex);
	switch_socket_close(sock);
	switch_mutex_unlock(rtp_session->sock_mutex);
}

static switch_status_t rtp_socket_create_pollset(switch_rtp_t *rtp_session, switch_pollfd_t **pollfd, switch_socket_t *sock, int16_t pollflags)
{
	switch_status_t status;
	switch_mutex_lock(rtp_session->sock_mutex);
	status = switch_socket_create_pollset(pollfd, sock, pollflags, rtp_session->pool);
	switch_mutex_unlock(rtp_session->sock_mutex);
	return status;
}

static switch_status_t enable_remote_rtcp_socket(switch_rtp_t *rtp_session, const char **err) {

	switch_status_t status = SWITCH_STATUS_SUCCESS;

	if (rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) {

		if (switch_sockaddr_info_get(&rtp_session->rtcp_remote_addr, rtp_session->eff_remote_host_str, SWITCH_UNSPEC,
									 rtp_session->remote_rtcp_port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS || !rtp_session->rtcp_remote_addr) {
			RTP_SET_ERR(err, "Local Address Error!");
			return SWITCH_STATUS_FALSE;
		} else {
			const char *host;
			char bufa[50];

			host = switch_get_addr(bufa, sizeof(bufa), rtp_session->rtcp_remote_addr);

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
							  "Setting RTCP remote addr to %s:%d %d\n", host, rtp_session->remote_rtcp_port, rtp_session->rtcp_remote_addr->family);
		}

		if (rtp_session->rtcp_sock_input && switch_sockaddr_get_family(rtp_session->rtcp_remote_addr) ==
			switch_sockaddr_get_family(rtp_session->rtcp_local_addr)) {
			rtp_session->rtcp_sock_output = rtp_session->rtcp_sock_input;
		} else {

			if (rtp_session->rtcp_sock_output && rtp_session->rtcp_sock_output != rtp_session->rtcp_sock_input) {
				rtp_socket_close(rtp_session, rtp_session->rtcp_sock_output);
				rtp_session->rtcp_sock_output = NULL;
			}

			if ((status = rtp_socket_create(rtp_session, &rtp_session->rtcp_sock_output,
											switch_sockaddr_get_family(rtp_session->rtcp_remote_addr))) != SWITCH_STATUS_SUCCESS) {
				RTP_SET_ERR(err, "RTCP Socket Error!");
			}
		}

	} else {
		RTP_SET_ERR(err, "RTCP NOT ACTIVE!");
	}

	return status;

}

static switch_status_t enable_local_rtcp_socket(switch_rtp_t *rtp_session, const char **err) {

	const char *host = rtp_session->local_host_str;
	switch_port_t port = rtp_session->local_port;
	switch_socket_t *rtcp_new_sock = NULL, *rtcp_old_sock = NULL;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	char bufa[50];

	if (rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) {
		if (switch_sockaddr_info_get(&rtp_session->rtcp_local_addr, host, SWITCH_UNSPEC, port+1, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS) {
			RTP_SET_ERR(err, "RTCP Local Address Error!");
			goto done;
		}

		if (rtp_socket_create(rtp_session, &rtcp_new_sock, switch_sockaddr_get_family(rtp_session->rtcp_local_addr)) != SWITCH_STATUS_SUCCESS) {
			RTP_SET_ERR(err, "RTCP Socket Error!");
			goto done;
		}

		if (switch_socket_opt_set(rtcp_new_sock, SWITCH_SO_REUSEADDR, 1) != SWITCH_STATUS_SUCCESS) {
			RTP_SET_ERR(err, "RTCP Socket Error!");
			goto done;
		}

		if (switch_socket_bind(rtcp_new_sock, rtp_session->rtcp_local_addr) != SWITCH_STATUS_SUCCESS) {
			RTP_SET_ERR(err, "RTCP Bind Error!");
			goto done;
		}

		if (switch_sockaddr_info_get(&rtp_session->rtcp_from_addr, switch_get_addr(bufa, sizeof(bufa), rtp_session->from_addr),
											 SWITCH_UNSPEC, switch_sockaddr_get_port(rtp_session->from_addr) + 1, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS) {
			RTP_SET_ERR(err, "RTCP From Address Error!");
			goto done;
		}

		rtcp_old_sock = rtp_session->rtcp_sock_input;
		rtp_session->rtcp_sock_input = rtcp_new_sock;
		rtcp_new_sock = NULL;

		rtp_socket_create_pollset(rtp_session, &rtp_session->rtcp_read_pollfd, rtp_session->rtcp_sock_input, SWITCH_POLLIN | SWITCH_POLLERR);

 done:

		if (*err) {

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Error allocating rtcp [%s]\n", *err);
			status = SWITCH_STATUS_FALSE;
		}

		if (rtcp_new_sock) {
			rtp_socket_close(rtp_session, rtcp_new_sock);
		}

		if (rtcp_old_sock) {
			rtp_socket_close(rtp_session, rtcp_old_sock);
		}
	} else {
		status = SWITCH_STATUS_FALSE;
	}

	return status;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_set_local_address(switch_rtp_t *rtp_session, const char *host, switch_port_t port, const char **err)
{
	switch_socket_t *new_sock = NULL, *old_sock = NULL;
	switch_status_t status = SWITCH_STATUS_FALSE;
	int j = 0;
#ifndef WIN32
	char o[5] = "TEST", i[5] = "";
	switch_size_t len, ilen = 0;
	int x;
#endif

	if (rtp_session->ready != 1) {
		if (!switch_rtp_ready(rtp_session)) {
			return SWITCH_STATUS_FALSE;
		}

		READ_INC(rtp_session);
		WRITE_INC(rtp_session);

		if (!switch_rtp_ready(rtp_session)) {
			goto done;
		}
	}


	*err = NULL;

	if (zstr(host) || !port) {
		*err = "Address Error";
		goto done;
	}


	rtp_session->local_host_str = switch_core_strdup(rtp_session->pool, host);
	rtp_session->local_port = port;


	if (switch_sockaddr_info_get(&rtp_session->local_addr, host, SWITCH_UNSPEC, port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS) {
		*err = "Local Address Error!";
		goto done;
	}


	if (rtp_session->sock_input) {
		switch_rtp_kill_socket(rtp_session);
	}

	if (rtp_socket_create(rtp_session, &new_sock, switch_sockaddr_get_family(rtp_session->local_addr)) != SWITCH_STATUS_SUCCESS) {
		*err = "Socket Error!";
		goto done;
	}

	if (switch_socket_opt_set(new_sock, SWITCH_SO_REUSEADDR, 1) != SWITCH_STATUS_SUCCESS) {
		*err = "Socket Error!";
		goto done;
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
		switch_socket_opt_set(new_sock, SWITCH_SO_RCVBUF, 1572864);
		switch_socket_opt_set(new_sock, SWITCH_SO_SNDBUF, 1572864);
	} else {
		switch_socket_opt_set(new_sock, SWITCH_SO_RCVBUF, 851968);
		switch_socket_opt_set(new_sock, SWITCH_SO_SNDBUF, 851968);
	}

	if (switch_socket_bind(new_sock, rtp_session->local_addr) != SWITCH_STATUS_SUCCESS) {
		char *em = switch_core_sprintf(rtp_session->pool, "Bind Error! %s:%d", host, port);
		*err = em;
		goto done;
	}


	if ((j = atoi(host)) && j > 223 && j < 240) { /* mcast */
		if (switch_mcast_interface(new_sock, rtp_session->local_addr) != SWITCH_STATUS_SUCCESS) {
			*err = "Multicast Socket interface Error";
			goto done;
		}

		if (switch_mcast_join(new_sock, rtp_session->local_addr, NULL, NULL) != SWITCH_STATUS_SUCCESS) {
			*err = "Multicast Error";
			goto done;
		}

		if (rtp_session->session) {
			switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
			const char *var;

			if ((var = switch_channel_get_variable(channel, "multicast_ttl"))) {
				int ttl = atoi(var);

				if (ttl > 0 && ttl < 256) {
					if (switch_mcast_hops(new_sock, (uint8_t) ttl) != SWITCH_STATUS_SUCCESS) {
						*err = "Mutlicast TTL set failed";
						goto done;
					}

				}
			}

		}

	}



#ifndef WIN32
	len = sizeof(i);
	switch_socket_opt_set(new_sock, SWITCH_SO_NONBLOCK, TRUE);

	switch_socket_sendto(new_sock, rtp_session->local_addr, 0, (void *) o, &len);

	x = 0;
	while (!ilen) {
		switch_status_t status;
		ilen = len;
		status = switch_socket_recvfrom(rtp_session->from_addr, new_sock, 0, (void *) i, &ilen);

		if (status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_BREAK) {
			break;
		}

		if (++x > 1000) {
			break;
		}
		switch_cond_next();
	}
	switch_socket_opt_set(new_sock, SWITCH_SO_NONBLOCK, FALSE);

#endif

	old_sock = rtp_session->sock_input;
	rtp_session->sock_input = new_sock;
	new_sock = NULL;

	if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] || rtp_session->flags[SWITCH_RTP_FLAG_NOBLOCK] || rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
		switch_socket_opt_set(rtp_session->sock_input, SWITCH_SO_NONBLOCK, TRUE);
		switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_NOBLOCK);
	}

	rtp_socket_create_pollset(rtp_session, &rtp_session->read_pollfd, rtp_session->sock_input, SWITCH_POLLIN | SWITCH_POLLERR);

	if (rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) {
		if ((status = enable_local_rtcp_socket(rtp_session, err)) == SWITCH_STATUS_SUCCESS) {
			*err = "Success";
		}
	} else {
		status = SWITCH_STATUS_SUCCESS;
		*err = "Success";
	}

	switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_IO);

 done:

	if (new_sock) {
		rtp_socket_close(rtp_session, new_sock);
	}

	if (old_sock) {
		rtp_socket_close(rtp_session, old_sock);
	}


	if (rtp_session->ready != 1) {
		WRITE_DEC(rtp_session);
		READ_DEC(rtp_session);
	}

	return status;
}

SWITCH_DECLARE(void) switch_rtp_set_media_timeout(switch_rtp_t *rtp_session, uint32_t ms)
{
	if (!switch_rtp_ready(rtp_session) || rtp_session->flags[SWITCH_RTP_FLAG_UDPTL]) {
		return;
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1,
					  "%s MEDIA TIMEOUT %s set to %u\n", switch_core_session_get_name(rtp_session->session), rtp_type(rtp_session), ms);
	rtp_session->media_timeout = ms;
	switch_rtp_reset_media_timer(rtp_session);
}

SWITCH_DECLARE(void) switch_rtp_set_max_missed_packets(switch_rtp_t *rtp_session, uint32_t max)
{
	if (!switch_rtp_ready(rtp_session) || rtp_session->flags[SWITCH_RTP_FLAG_UDPTL]) {
		return;
	}

	if (rtp_session->missed_count > max) {

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
						  "new max missed packets(%d->%d) greater than current missed packets(%d). RTP will timeout.\n",
						  rtp_session->max_missed_packets, max, rtp_session->missed_count);
	}

	rtp_session->max_missed_packets = max;
}

SWITCH_DECLARE(void) switch_rtp_reset_jb(switch_rtp_t *rtp_session)
{
	if (switch_rtp_ready(rtp_session)) {
		if (rtp_session->jb) {
			switch_jb_reset(rtp_session->jb);
		}
	}
}

SWITCH_DECLARE(void) switch_rtp_reset_vb(switch_rtp_t *rtp_session)
{

	if (rtp_session->vb) {
		switch_jb_reset(rtp_session->vb);
	}

	if (rtp_session->vbw) {
		switch_jb_reset(rtp_session->vbw);
	}
}

SWITCH_DECLARE(void) switch_rtp_pvt_clear_ice_params(switch_rtp_t *rtp_session, ice_t *shared_params,
	char **remote_ufrag, char **remote_pwd)
{
	switch_rtp_ice_t *ices[2];
	int i, have_credentials = 0;

	if (!rtp_session || !shared_params || !remote_ufrag || !remote_pwd) return;
	switch_mutex_lock(rtp_session->ice_mutex);
	ices[0] = &rtp_session->ice;
	ices[1] = &rtp_session->rtcp_ice;
	for (i = 0; i < 2; i++) {
		switch_rtp_ice_t *ice = ices[i];

		/* The parser may reject the replacement; its scratch list is not live ICE. */
		if (ice->ice_params == shared_params) {
			if (!ice->saved_ice_params) ice->saved_ice_params = switch_core_alloc(rtp_session->pool, sizeof(*shared_params));
			*ice->saved_ice_params = *shared_params;
			ice->saved_ice_source = shared_params;
			ice->ice_params = ice->saved_ice_params;
			ice->pending_trickle_candidates = 0;
		}
		if (!have_credentials && ice->ice_params == ice->saved_ice_params && ice->saved_ice_source == shared_params) {
			*remote_ufrag = ice->saved_ice_params->ufrag;
			*remote_pwd = ice->saved_ice_params->pwd;
			have_credentials = 1;
		}
	}
	memset(shared_params, 0, sizeof(*shared_params));
	switch_mutex_unlock(rtp_session->ice_mutex);
}

static void reset_ice(switch_rtp_t *rtp_session, ice_t *shared_params, switch_bool_t invalidate)
{
	switch_bool_t reset_video;

	if (!rtp_session) {
		return;
	}

	/* ICE alone excludes nomination commits without waiting for a control-only receive loop. */
	switch_mutex_lock(rtp_session->ice_mutex);
	switch_rtp_pvt_ice_role_conflict_cancel(&rtp_session->ice);
	switch_rtp_pvt_ice_role_conflict_cancel(&rtp_session->rtcp_ice);
	if (invalidate) {
		rtp_session->ice.generation_invalidated = rtp_session->rtcp_ice.generation_invalidated = 1;
		rtp_session->ice.ice_params = NULL;
		rtp_session->rtcp_ice.ice_params = NULL;
		rtp_session->ice.pending_trickle_candidates = rtp_session->rtcp_ice.pending_trickle_candidates = 0;
		rtp_session->ice.addr = NULL;
		rtp_session->rtcp_ice.addr = NULL;
	}
	if (shared_params) memset(shared_params, 0, sizeof(*shared_params));
	rtp_session->ice.remote_eoc_received = 0;
	rtp_session->rtcp_ice.remote_eoc_received = 0;
	rtp_session->ice.restart_pending = 0;
	rtp_session->ice.restart_started_us = 0;
	rtp_session->ice.restart_provisional = 0;
	rtp_session->ice.restart_provisional_us = 0;
	rtp_session->rtcp_ice.restart_pending = 0;
	rtp_session->rtcp_ice.restart_started_us = 0;
	rtp_session->rtcp_ice.restart_provisional = 0;
	rtp_session->rtcp_ice.restart_provisional_us = 0;
	reset_video = rtp_session->ice.ready ? SWITCH_TRUE : SWITCH_FALSE;
	rtp_session->ice.ready = rtp_session->ice.rready = 0;
	rtp_session->ice.cand_responsive = rtp_session->rtcp_ice.cand_responsive = 0;
	rtp_session->rtcp_ice.ready = rtp_session->rtcp_ice.rready = 0;
	switch_mutex_unlock(rtp_session->ice_mutex);

	memset(&rtp_session->ts_norm, 0, sizeof(rtp_session->ts_norm));
	rtp_session->last_stun = rtp_session->first_stun = 0;
	rtp_session->rtcp_sent_packets = 0;
	rtp_session->rtcp_last_sent = 0;
	rtp_session->last_adj = 0;
	switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_PAUSE);
	switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_MUTE);
	rtcp_stats_init(rtp_session);
	if (reset_video) switch_rtp_reset_vb(rtp_session);
}

SWITCH_DECLARE(void) switch_rtp_pvt_reset_ice(switch_rtp_t *rtp_session, ice_t *shared_params)
{
	reset_ice(rtp_session, shared_params, SWITCH_TRUE);
}

SWITCH_DECLARE(void) switch_rtp_reset(switch_rtp_t *rtp_session)
{
	reset_ice(rtp_session, NULL, SWITCH_FALSE);
}

SWITCH_DECLARE(void) switch_rtp_reset_media_timer(switch_rtp_t *rtp_session)
{
	rtp_session->missed_count = 0;
	rtp_session->last_media = switch_micro_time_now();
}

SWITCH_DECLARE(char *) switch_rtp_get_remote_host(switch_rtp_t *rtp_session)
{
	return zstr(rtp_session->remote_host_str) ? "0.0.0.0" : rtp_session->remote_host_str;
}

SWITCH_DECLARE(switch_port_t) switch_rtp_get_remote_port(switch_rtp_t *rtp_session)
{
	return rtp_session->remote_port;
}

SWITCH_DECLARE(char *) switch_rtp_get_eff_remote_host(switch_rtp_t *rtp_session)
{
	return zstr(rtp_session->eff_remote_host_str) ? "0.0.0.0" : rtp_session->eff_remote_host_str;
}

SWITCH_DECLARE(char *) switch_rtp_get_local_host(switch_rtp_t *rtp_session)
{
	return zstr(rtp_session->local_host_str) ? "0.0.0.0" : rtp_session->local_host_str;
}

SWITCH_DECLARE(switch_port_t) switch_rtp_get_local_port(switch_rtp_t *rtp_session)
{
	return rtp_session->local_port;
}

SWITCH_DECLARE(switch_port_t) switch_rtp_get_eff_remote_port(switch_rtp_t *rtp_session)
{
	return rtp_session->eff_remote_port;
}

SWITCH_DECLARE(switch_port_t) switch_rtcp_get_remote_port(switch_rtp_t *rtp_session)
{
	return rtp_session->remote_rtcp_port;
}

static void ping_socket(switch_rtp_t *rtp_session)
{
	uint32_t o = UINT_MAX;
	switch_size_t len = sizeof(o);
	switch_socket_sendto(rtp_session->sock_input, rtp_session->local_addr, 0, (void *) &o, &len);

	if (rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP] && rtp_session->rtcp_sock_input && rtp_session->rtcp_sock_input != rtp_session->sock_input) {
		switch_socket_sendto(rtp_session->rtcp_sock_input, rtp_session->rtcp_local_addr, 0, (void *) &o, &len);
	}
}

SWITCH_DECLARE(switch_status_t) switch_rtp_udptl_mode(switch_rtp_t *rtp_session)
{
	switch_socket_t *sock;

	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	if (switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_PROXY_MEDIA)) {
		ping_socket(rtp_session);
	}

	READ_INC(rtp_session);
	WRITE_INC(rtp_session);

	if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] || rtp_session->timer.timer_interface) {
		switch_core_timer_destroy(&rtp_session->timer);
		memset(&rtp_session->timer, 0, sizeof(rtp_session->timer));
		switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_USE_TIMER);
	}

	rtp_session->missed_count = 0;
	rtp_session->max_missed_packets = 0;

	rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP] = 0;

	if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
		rtp_session->rtcp_sock_input = NULL;
		rtp_session->rtcp_sock_output = NULL;
	} else {
		if (rtp_session->rtcp_sock_input && rtp_session->rtcp_sock_input != rtp_session->sock_input) {
			ping_socket(rtp_session);
			switch_socket_shutdown(rtp_session->rtcp_sock_input, SWITCH_SHUTDOWN_READWRITE);
		}

		if (rtp_session->rtcp_sock_output && rtp_session->rtcp_sock_output != rtp_session->rtcp_sock_input &&
			rtp_session->rtcp_sock_output != rtp_session->sock_input) {
			switch_socket_shutdown(rtp_session->rtcp_sock_output, SWITCH_SHUTDOWN_READWRITE);
		}

		if ((sock = rtp_session->rtcp_sock_input)) {
			rtp_session->rtcp_sock_input = NULL;
			rtp_socket_close(rtp_session, sock);

			if (rtp_session->rtcp_sock_output && rtp_session->rtcp_sock_output != sock) {
				sock = rtp_session->rtcp_sock_output;
				rtp_session->rtcp_sock_output = NULL;
				rtp_socket_close(rtp_session, sock);
			}
		}
	}

	switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_UDPTL);
	switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_PROXY_MEDIA);
	switch_socket_opt_set(rtp_session->sock_input, SWITCH_SO_NONBLOCK, FALSE);
	switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_NOBLOCK);

	WRITE_DEC(rtp_session);
	READ_DEC(rtp_session);

	switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_STICKY_FLUSH);
	switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_FLUSH);

	switch_rtp_break(rtp_session);

	return SWITCH_STATUS_SUCCESS;

}


SWITCH_DECLARE(switch_status_t) switch_rtp_set_remote_address(switch_rtp_t *rtp_session, const char *host, switch_port_t port, switch_port_t remote_rtcp_port,
															  switch_bool_t change_adv_addr, const char **err)
{
	switch_socket_t *old_sock_output;
	switch_socket_t *new_sock_output = NULL;
	switch_sockaddr_t *remote_addr;
	switch_sockaddr_t *dtls_remote_addr = NULL;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	switch_bool_t created_output_socket = SWITCH_FALSE;
	*err = "Success";

	if (switch_sockaddr_info_get(&remote_addr, host, SWITCH_UNSPEC, port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS || !remote_addr) {
		*err = "Remote Address Error!";
		return SWITCH_STATUS_FALSE;
	}


	switch_mutex_lock(rtp_session->write_mutex);

	if (rtp_session->dtls && rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
		switch_mutex_lock(rtp_session->ice_mutex);
		status = switch_sockaddr_info_get(&dtls_remote_addr, host, SWITCH_UNSPEC, port, 0, rtp_session->pool);
		switch_mutex_unlock(rtp_session->ice_mutex);
		if (status != SWITCH_STATUS_SUCCESS || !dtls_remote_addr) {
			*err = "DTLS Remote Address Error!";
			status = SWITCH_STATUS_FALSE;
			goto done;
		}
	}

	if (rtp_session->sock_input && switch_sockaddr_get_family(remote_addr) == switch_sockaddr_get_family(rtp_session->local_addr)) {
		new_sock_output = rtp_session->sock_input;
	} else {
		if (rtp_session->pvt_dtls_restart_transport_fail) {
			status = SWITCH_STATUS_FALSE;
		} else {
			status = rtp_socket_create(rtp_session, &new_sock_output,
				switch_sockaddr_get_family(remote_addr));
		}
		if (status != SWITCH_STATUS_SUCCESS) {
			*err = "Socket Error!";
			goto done;
		}
		created_output_socket = SWITCH_TRUE;
	}

	old_sock_output = rtp_session->sock_output;
	rtp_session->remote_addr = remote_addr;
	rtp_session->sock_output = new_sock_output;

	if (change_adv_addr) {
		rtp_session->remote_host_str = switch_core_strdup(rtp_session->pool, host);
		rtp_session->remote_port = port;
	}

	rtp_session->eff_remote_host_str = switch_core_strdup(rtp_session->pool, host);
	rtp_session->eff_remote_port = port;

	if (rtp_session->dtls) {
		switch_mutex_lock(rtp_session->ice_mutex);
		rtp_session->dtls->sock_output = new_sock_output;
		if (dtls_remote_addr) {
			rtp_session->dtls->remote_addr = dtls_remote_addr;
		}
		switch_mutex_unlock(rtp_session->ice_mutex);
	}


	if (rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) {
		if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
			rtp_session->rtcp_remote_addr = rtp_session->remote_addr;
			rtp_session->rtcp_sock_output = rtp_session->sock_output;
		}/* else {
			if (remote_rtcp_port) {
				rtp_session->remote_rtcp_port = remote_rtcp_port;
			} else {
				rtp_session->remote_rtcp_port = rtp_session->eff_remote_port + 1;
			}
			status = enable_remote_rtcp_socket(rtp_session, err);

			if (rtp_session->rtcp_dtls) {
				//switch_sockaddr_info_get(&rtp_session->rtcp_dtls->remote_addr, host, SWITCH_UNSPEC, port, 0, rtp_session->pool);
				rtp_session->rtcp_dtls->remote_addr = rtp_session->rtcp_remote_addr;
				rtp_session->rtcp_dtls->sock_output = rtp_session->rtcp_sock_output;
			}
			}*/
	}

	if (created_output_socket && old_sock_output && old_sock_output != rtp_session->sock_input &&
		old_sock_output != new_sock_output) {
		rtp_socket_close(rtp_session, old_sock_output);
	}

 done:
	switch_mutex_unlock(rtp_session->write_mutex);

	return status;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_fork_set(switch_rtp_t *rtp_session, switch_fork_direction_t direction, const char *host, switch_port_t port, uint32_t ssrc, const char *cmd, const char *codec_iananame)
{
	switch_sockaddr_t *addr = NULL;
	switch_fork_session_t *fork = NULL;
	int transcoding = 0;
	switch_channel_t *channel = NULL;
	const char *rtp_codec_iananame = NULL;
	char codec_lwc[FORK_CODEC_NAME_LEN] = { 0 };
	const char *rtp_pt = NULL;

	if (!rtp_session) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: no RTP session\n");
		return SWITCH_STATUS_FALSE;
	}

	channel = switch_core_session_get_channel(rtp_session->session);

	fork = (direction == FORK_DIRECTION_RX ? &rtp_session->fork.fork_rx : &rtp_session->fork.fork_tx);

	if (switch_sockaddr_info_get(&addr, host, SWITCH_UNSPEC, port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS || !addr) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: cannot resolve IP address\n");
		return SWITCH_STATUS_FALSE;
	}

	switch_copy_string(codec_lwc, codec_iananame, FORK_CODEC_NAME_LEN);
	codec_lwc[FORK_CODEC_NAME_LEN - 1] = 0;
	switch_string_tolower(codec_lwc);

	rtp_codec_iananame = switch_channel_get_variable(channel, direction == FORK_DIRECTION_RX ? "read_codec" : "write_codec");
	if (zstr(rtp_codec_iananame)) {
		rtp_codec_iananame = switch_channel_get_variable(channel, "rtp_use_codec_name");
	}

	rtp_pt = switch_channel_get_variable(channel, "rtp_use_pt");
	if (zstr(rtp_pt)) {
		rtp_pt = switch_channel_get_variable(channel, "rtp_audio_recv_pt");
	}

	switch_copy_string(fork->rtp_codec, rtp_codec_iananame, FORK_CODEC_NAME_LEN);
	fork->rtp_codec[FORK_CODEC_NAME_LEN - 1] = 0;
	switch_string_tolower(fork->rtp_codec);

	switch_copy_string(fork->fork_codec, fork->rtp_codec, FORK_CODEC_NAME_LEN);

	// Transcode audio to requested fork codec if necessary
	if (!zstr(codec_iananame)) {

		uint32_t rate_in = 8000, rate_out = 8000;
		uint32_t bitrate_in = 0, bitrate_out = 0;
		uint32_t channels_in = 1, channels_out = 1;
		uint32_t ptime_in = 20, ptime_out = 20;
		uint8_t pt = 0;

		if ((strncmp(fork->rtp_codec, "pcma", 5)) && (strncmp(fork->rtp_codec, "pcmu", 5))) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: requested transcoding not supported (%s -> %s), only PCMA -> PCMU and PCMU -> PCMA is supported (fork will forward packets without transcoding)\n", fork->rtp_codec, codec_lwc);
			goto fork_setup;
		}

		if ((pt = strncmp(codec_lwc, "pcma", 5)) && (strncmp(codec_lwc, "pcmu", 5))) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: requested transcoding not supported (%s -> %s), only PCMA -> PCMU and PCMU -> PCMA is supported (fork will forward packets without transcoding)\n", fork->rtp_codec, codec_lwc);
			goto fork_setup;
		}

		if (zstr(rtp_codec_iananame)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: transcode fail. RTP codec is not set\n");
			goto fork_setup;
		}

		if (!strncmp(fork->rtp_codec, codec_lwc, FORK_CODEC_NAME_LEN)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "Fork: ignoring transcoding request from %s to %s (transcoding not needed)\n", fork->rtp_codec, codec_lwc);
			goto fork_setup;
		}

		switch_copy_string(fork->fork_codec, codec_lwc, FORK_CODEC_NAME_LEN);
		fork->transcoding_pt = (pt == 0 ? 8 : 0);
		fork->rtp_pt = atoi(rtp_pt);

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "Fork: transcoding from %s to %s is needed\n", fork->rtp_codec, fork->fork_codec);

		if (SWITCH_STATUS_SUCCESS != switch_core_codec_init_with_bitrate(&fork->codec_in, fork->rtp_codec, NULL, "", rate_in, ptime_in, channels_in, bitrate_in, 
					SWITCH_CODEC_FLAG_ENCODE|SWITCH_CODEC_FLAG_DECODE, NULL, rtp_session->pool)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: couldn't initialize codec for input: %s@%dhz@%d\n", fork->rtp_codec, rate_in, ptime_in);
			goto fork_setup;
		}

		if (SWITCH_STATUS_SUCCESS != switch_core_codec_init_with_bitrate(&fork->codec_out, fork->fork_codec, NULL, "", rate_out, ptime_out, channels_out, bitrate_out, 
					SWITCH_CODEC_FLAG_ENCODE|SWITCH_CODEC_FLAG_DECODE, NULL, rtp_session->pool)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: couldn't initialize codec for output: %s@%dhz@%d\n", fork->fork_codec, rate_out, ptime_out);
			switch_core_codec_destroy(&fork->codec_in);
			goto fork_setup;
		}

		transcoding = 1;
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO, "Fork: transcoding %s -> %s (pt: %u -> %u)\n", fork->rtp_codec, fork->fork_codec, fork->rtp_pt, fork->transcoding_pt);
	}

fork_setup:

	switch_mutex_lock(direction == FORK_DIRECTION_RX ? rtp_session->read_mutex : rtp_session->write_mutex);

	fork->addr = addr;
	fork->host_str = switch_core_strdup(rtp_session->pool, host);
	fork->port = port;
	fork->ssrc = ssrc;
	if (!zstr(codec_iananame)) {
		switch_copy_string(fork->codec_iananame, codec_iananame, FORK_CODEC_NAME_LEN);
		fork->codec_iananame[FORK_CODEC_NAME_LEN - 1] = 0;
	}
	fork->transcoding = transcoding;
	if (!zstr(cmd)) {
		switch_copy_string(fork->cmd, cmd, 500);
		fork->cmd[499] = '\0';
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "%s Fork (%s): ready (%s to %s:%d)\n", switch_channel_get_name(channel), direction == FORK_DIRECTION_RX ? "rx" : "tx", fork->fork_codec, host, port);

	switch_mutex_unlock(direction == FORK_DIRECTION_RX ? rtp_session->read_mutex : rtp_session->write_mutex);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_fork_set_id(switch_rtp_t *rtp_session, const char *id)
{
	if (!rtp_session) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: no RTP session\n");
		return SWITCH_STATUS_FALSE;
	}

	if (zstr(id)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: empty id\n");
		return SWITCH_STATUS_FALSE;
	}

	switch_copy_string(rtp_session->fork.id, id, 40);
	rtp_session->fork.id[39] = '\0';

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_fork_set_wait_ssrc(switch_rtp_t *rtp_session, int timeout_ms)
{
	if (!rtp_session) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: no RTP session\n");
		return SWITCH_STATUS_FALSE;
	}

	rtp_session->fork.wait_ssrc = 1;
	rtp_session->fork.wait_ssrc_timeout_ms = timeout_ms;
	rtp_session->fork.wait_ssrc_time_start_us = switch_micro_time_now();

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_fork_set_local_address(switch_rtp_t *rtp_session, const char *ip, uint16_t port)
{
	if (!rtp_session) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: no RTP session\n");
		return SWITCH_STATUS_FALSE;
	}

	if (!ip || !strlen(ip)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: empty ip\n");
		return SWITCH_STATUS_FALSE;
	}

	switch_copy_string(rtp_session->fork.local_ip, ip, 100);
	rtp_session->fork.local_ip[99] = '\0';
	rtp_session->fork.local_port = port;

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_fork_reset_state(switch_rtp_t *rtp_session)
{
	if (!rtp_session) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: no RTP session\n");
		return SWITCH_STATUS_FALSE;
	}

	rtp_session->fork.start_event_fired = 0;
	rtp_session->fork.stop_event_fired = 0;
	rtp_session->fork.start_time = 0;
	rtp_session->fork.stop_time = 0;

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_fork_activate(switch_rtp_t *rtp_session, switch_fork_direction_t direction)
{
	switch_fork_session_t *fork = NULL;
	switch_status_t status = SWITCH_STATUS_SUCCESS;

	if (!rtp_session) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: no RTP session\n");
		return SWITCH_STATUS_FALSE;
	}

	fork = (direction == FORK_DIRECTION_RX ? &rtp_session->fork.fork_rx : &rtp_session->fork.fork_tx);

	switch_mutex_lock(direction == FORK_DIRECTION_RX ? rtp_session->read_mutex : rtp_session->write_mutex);
	fork->active = 1;
	switch_mutex_unlock(direction == FORK_DIRECTION_RX ? rtp_session->read_mutex : rtp_session->write_mutex);

	return status;
}

SWITCH_DECLARE(void) switch_rtp_fork_deactivate(switch_rtp_t *rtp_session, switch_fork_direction_t direction)
{
	switch_fork_session_t *fork = NULL;

	if (!rtp_session) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork: no RTP session\n");
		return;
	}

	fork = (direction == FORK_DIRECTION_RX ? &rtp_session->fork.fork_rx : &rtp_session->fork.fork_tx);

	switch_mutex_lock(direction == FORK_DIRECTION_RX ? rtp_session->read_mutex : rtp_session->write_mutex);
	fork->active = 0;
	switch_mutex_unlock(direction == FORK_DIRECTION_RX ? rtp_session->read_mutex : rtp_session->write_mutex);
}

static const char *dtls_state_names_t[] = {"OFF", "HANDSHAKE", "SETUP", "READY", "FAIL", "INVALID"};
static const char *dtls_state_names(dtls_state_t s)
{
	if (s > DS_INVALID) {
		s = DS_INVALID;
	}

	return dtls_state_names_t[s];
}

static switch_bool_t dtls_capture_flight_packet(switch_rtp_t *rtp_session, switch_dtls_t *dtls,
	const void *packet, switch_size_t packet_len, switch_bool_t first_packet)
{
	uint16_t packet_idx;

	if (!rtp_session || !dtls || !packet || !packet_len || packet_len > UINT16_MAX) {
		return SWITCH_FALSE;
	}
	if (first_packet) {
		dtls->last_flight_len = 0;
		dtls->last_flight_packet_count = 0;
		dtls->last_flight_capture_failed = 0;
	}
	if (dtls->last_flight_packet_count >= MAX_DTLS_FLIGHT_PACKETS) {
		dtls->last_flight_len = 0;
		dtls->last_flight_packet_count = 0;
		dtls->last_flight_capture_failed = 1;
		return SWITCH_FALSE;
	}

	packet_idx = dtls->last_flight_packet_count;
	if (dtls->last_flight_packet_capacities[packet_idx] < packet_len) {
		dtls->last_flight_packets[packet_idx] = switch_core_alloc(rtp_session->pool, packet_len);
		dtls->last_flight_packet_capacities[packet_idx] = (uint16_t)packet_len;
	}
	if (!dtls->last_flight_packets[packet_idx]) {
		dtls->last_flight_len = 0;
		dtls->last_flight_packet_count = 0;
		dtls->last_flight_capture_failed = 1;
		return SWITCH_FALSE;
	}
	memcpy(dtls->last_flight_packets[packet_idx], packet, packet_len);
	dtls->last_flight_packet_sizes[packet_idx] = (uint16_t)packet_len;
	dtls->last_flight_packet_count++;
	dtls->last_flight_len += packet_len;
	dtls->last_flight_sent_us = switch_micro_time_now();
	return SWITCH_TRUE;
}

static switch_bool_t dtls_capture_peer_packet(switch_rtp_t *rtp_session, switch_dtls_t *dtls,
	const void *packet, switch_size_t packet_len)
{
	if (!rtp_session || !dtls || !packet || !packet_len || packet_len > UINT16_MAX) {
		return SWITCH_FALSE;
	}
	if (dtls->last_peer_packet_capacity < packet_len) {
		dtls->last_peer_packet = switch_core_alloc(rtp_session->pool, packet_len);
		dtls->last_peer_packet_capacity = (uint16_t)packet_len;
	}
	if (!dtls->last_peer_packet) {
		dtls->last_peer_packet_len = 0;
		return SWITCH_FALSE;
	}
	memcpy(dtls->last_peer_packet, packet, packet_len);
	dtls->last_peer_packet_len = (uint16_t)packet_len;

	return SWITCH_TRUE;
}

static switch_bool_t dtls_peer_packet_is_duplicate(switch_dtls_t *dtls,
	const void *packet, switch_size_t packet_len)
{
	return dtls && packet && packet_len && packet_len == dtls->last_peer_packet_len &&
		dtls->last_peer_packet && !memcmp(dtls->last_peer_packet, packet, packet_len) ?
		SWITCH_TRUE : SWITCH_FALSE;
}

static int dtls_replay_last_flight(switch_rtp_t *rtp_session, switch_dtls_t *dtls)
{
	switch_size_t offset = 0;
	switch_size_t bytes;
	switch_status_t status;
	uint16_t i;

	if (!rtp_session || !dtls || !dtls->last_flight_len ||
		!dtls->last_flight_packet_count || !dtls->sock_output || !dtls->remote_addr) {
		return -1;
	}

	for (i = 0; i < dtls->last_flight_packet_count; ++i) {
		bytes = dtls->last_flight_packet_sizes[i];
		if (!bytes || !dtls->last_flight_packets[i] || offset + bytes > dtls->last_flight_len) {
			return -1;
		}
		status = switch_socket_sendto(dtls->sock_output, dtls->remote_addr, 0,
			(const char *)dtls->last_flight_packets[i], &bytes);
		if (status != SWITCH_STATUS_SUCCESS || bytes != dtls->last_flight_packet_sizes[i]) {
			return -1;
		}
		offset += bytes;
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
		"Replayed preserved %s DTLS flight (%u packets, %lu bytes) on nominated ICE tuple\n",
		rtp_type(rtp_session), (unsigned)dtls->last_flight_packet_count,
		(unsigned long)dtls->last_flight_len);
	dtls->last_flight_sent_us = switch_micro_time_now();
	return 0;
}

#define dtls_set_state(_dtls, _state) switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO, "Changing %s DTLS state from %s to %s\n", rtp_type(rtp_session), dtls_state_names(_dtls->state), dtls_state_names(_state)); _dtls->new_state = 1; _dtls->last_state = _dtls->state; _dtls->state = _state

static void dtls_preserved_restart_fail(switch_rtp_t *rtp_session, switch_dtls_t *dtls)
{
	switch_bool_t active_ready_restart;

	if (!rtp_session || !dtls) {
		return;
	}
	active_ready_restart = dtls->state >= DS_READY &&
		(dtls->preserve_restart_pending || dtls->preserve_restart_migrated) ? SWITCH_TRUE : SWITCH_FALSE;
	if (dtls->state >= DS_READY) {
		dtls_restart_handshake_clear(dtls);
		if (active_ready_restart) {
			dtls->restart_tuple_authoritative = 1;
		}
		return;
	}
	dtls_set_state(dtls, DS_FAIL);
	dtls_state_fail(rtp_session, dtls);
}

#define cr_keylen 16
#define cr_saltlen 14
#define cr_kslen 30

static int dtls_state_setup(switch_rtp_t *rtp_session, switch_dtls_t *dtls)
{
	X509 *cert;
	switch_secure_settings_t	ssec;	/* Used just to wrap over params in a call to switch_rtp_add_crypto_key. */
	int r = 0;

	uint8_t raw_key_data[cr_kslen * 2];
	unsigned char local_key_buf[cr_kslen];
	unsigned char remote_key_buf[cr_kslen];

	memset(&ssec, 0, sizeof(ssec));
	memset(&raw_key_data, 0, cr_kslen * 2 * sizeof(uint8_t));
	memset(&local_key_buf, 0, cr_kslen * sizeof(unsigned char));
	memset(&remote_key_buf, 0, cr_kslen * sizeof(unsigned char));

	if ((dtls->type & DTLS_TYPE_SERVER)) {
		r = 1;
	} else if ((cert = SSL_get_peer_certificate(dtls->ssl))) {
		dtls_fingerprint_t fp = {0};

		fp.type = dtls->remote_fp->type;

		switch_core_cert_extract_fingerprint(cert, &fp);
		r = (!zstr(fp.str) && !strncasecmp(fp.str, dtls->remote_fp->str, MAX_FPSTRLEN));

		X509_free(cert);
	}

	if (!r) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s Fingerprint Verification Failed!\n", rtp_type(rtp_session));
		dtls_set_state(dtls, DS_FAIL);
		return dtls_state_fail(rtp_session, dtls);
	} else {
		unsigned char *local_key, *remote_key, *local_salt, *remote_salt;

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO, "%s Fingerprint Verified.\n", rtp_type(rtp_session));

#ifdef HAVE_OPENSSL_DTLS_SRTP
		if (!SSL_export_keying_material(dtls->ssl, raw_key_data, sizeof(raw_key_data), "EXTRACTOR-dtls_srtp", 19, NULL, 0, 0)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s Key material export failure\n", rtp_type(rtp_session));
			dtls_set_state(dtls, DS_FAIL);
			return dtls_state_fail(rtp_session, dtls);
		}
#else
		return -1;
#endif

		if ((dtls->type & DTLS_TYPE_CLIENT)) {
			local_key = raw_key_data;
			remote_key = local_key + cr_keylen;
			local_salt = remote_key + cr_keylen;
			remote_salt = local_salt + cr_saltlen;

		} else {
			remote_key = raw_key_data;
			local_key = remote_key + cr_keylen;
			remote_salt = local_key + cr_keylen;
			local_salt = remote_salt + cr_saltlen;
		}

		memcpy(ssec.local_raw_key, local_key, cr_keylen);
		memcpy(ssec.local_raw_key + cr_keylen, local_salt, cr_saltlen);

		memcpy(ssec.remote_raw_key, remote_key, cr_keylen);
		memcpy(ssec.remote_raw_key + cr_keylen, remote_salt, cr_saltlen);

		ssec.crypto_type = AES_CM_128_HMAC_SHA1_80;

		if (dtls == rtp_session->rtcp_dtls && rtp_session->rtcp_dtls != rtp_session->dtls) {
			switch_rtp_add_crypto_key(rtp_session, SWITCH_RTP_CRYPTO_SEND_RTCP, 0, &ssec);
			switch_rtp_add_crypto_key(rtp_session, SWITCH_RTP_CRYPTO_RECV_RTCP, 0, &ssec);
		} else {
			switch_rtp_add_crypto_key(rtp_session, SWITCH_RTP_CRYPTO_SEND, 0, &ssec);
			switch_rtp_add_crypto_key(rtp_session, SWITCH_RTP_CRYPTO_RECV, 0, &ssec);
		}
	}

	dtls_restart_handshake_clear(dtls);
	dtls_set_state(dtls, DS_READY);

	return 0;
}

static int dtls_state_ready(switch_rtp_t *rtp_session, switch_dtls_t *dtls)
{

	if (dtls->new_state) {
		dtls_restart_handshake_clear(dtls);
		if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
			switch_core_session_t *other_session;

			if (rtp_session->session && switch_core_session_get_partner(rtp_session->session, &other_session) == SWITCH_STATUS_SUCCESS) {
				switch_core_session_request_video_refresh(other_session);
				switch_core_session_rwunlock(other_session);
			}
		}
		dtls->new_state = 0;
	}
	return 0;
}

static int dtls_state_fail(switch_rtp_t *rtp_session, switch_dtls_t *dtls)
{
	dtls_restart_migration_clear(dtls);
	if (rtp_session->session) {
		switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
		switch_channel_hangup(channel, SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER);
	}

	rtp_session->ice.dtls_handshake = 0;
	return -1;
}


static int dtls_state_handshake(switch_rtp_t *rtp_session, switch_dtls_t *dtls)
{
	int ret;

	rtp_session->ice.dtls_handshake = 1;
	if ((ret = SSL_do_handshake(dtls->ssl)) != 1){
		switch((ret = SSL_get_error(dtls->ssl, ret))){
		case SSL_ERROR_WANT_READ:
		case SSL_ERROR_WANT_WRITE:
		case SSL_ERROR_NONE:
			break;
		default:
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "%s Handshake failure %d. This may happen when you use legacy DTLS v1.0 (legacyDTLS channel var is set) but endpoint requires DTLS v1.2.\n", rtp_type(rtp_session), ret);
			dtls_set_state(dtls, DS_FAIL);
			return dtls_state_fail(rtp_session, dtls);
		}
	}

	if (SSL_is_init_finished(dtls->ssl)) {
		dtls_set_state(dtls, DS_SETUP);
	}

	return 0;
}

static void free_dtls(switch_dtls_t **dtlsp)
{
	switch_dtls_t *dtls;

	if (!dtlsp) {
		return;
	}

	dtls = *dtlsp;
	*dtlsp = NULL;

	if (dtls->ssl) {
		SSL_free(dtls->ssl);
	}

	if (dtls->ssl_ctx) {
		SSL_CTX_free(dtls->ssl_ctx);
	}
}

/* Reorder ICE under write, then revalidate before publishing the tuple. */
static switch_bool_t dtls_update_nominated_destination(switch_rtp_t *rtp_session,
	switch_dtls_t *dtls, const char *host, switch_port_t port)
{
	switch_bool_t nominated = SWITCH_FALSE;
	switch_bool_t updated = SWITCH_FALSE;
	const char *current_host;
	char current_host_buf[80] = "";
	switch_port_t current_port;
	int ci;

	if (!rtp_session || !dtls || zstr(host) || !port) {
		return SWITCH_FALSE;
	}

	if (rtp_session->pvt_dtls_destination_update_hook) {
		rtp_session->pvt_dtls_destination_update_hook(rtp_session->pvt_lock_test_hook_data);
	}

	switch_mutex_unlock(rtp_session->ice_mutex);
	WRITE_INC(rtp_session);
	switch_mutex_lock(rtp_session->ice_mutex);

	if (!switch_rtp_ready(rtp_session) || rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN] ||
		(dtls != rtp_session->dtls && dtls != rtp_session->rtcp_dtls) ||
		!rtp_session->ice.ice_params) {
		goto done;
	}

	for (ci = 0; ci < rtp_session->ice.ice_params->cand_idx[rtp_session->ice.proto]; ++ci) {
		icand_t *candidate = &rtp_session->ice.ice_params->cands[ci][rtp_session->ice.proto];

		if (candidate->use_candidate && ice_candidate_matches_addr(candidate, host, port)) {
			nominated = SWITCH_TRUE;
			break;
		}
	}

	if (!nominated) {
		goto done;
	}

	current_host = switch_get_addr(current_host_buf, sizeof(current_host_buf), rtp_session->ice.addr);
	current_port = rtp_session->ice.addr ? switch_sockaddr_get_port(rtp_session->ice.addr) : 0;
	if (!rtp_session->ice.addr || zstr(current_host) || strcmp(current_host, host) || current_port != port) {
		switch_rtp_change_ice_dest(rtp_session, &rtp_session->ice, host, port);
	}
	if (dtls->remote_addr &&
		switch_sockaddr_info_get(&dtls->remote_addr, host, SWITCH_UNSPEC, port, 0,
			rtp_session->pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
			"DTLS: failed to resolve nominated addr %s:%d\n", host, port);
		goto done;
	}
	updated = SWITCH_TRUE;

 done:
	WRITE_DEC(rtp_session);
	return updated;
}

static int do_dtls(switch_rtp_t *rtp_session, switch_dtls_t *dtls)
{
	int r = 0, ret = 0, len;
	int capture_started = 0;
	int setup;
	int migrated_setup = 0;
	switch_size_t bytes;
	unsigned int ready_responses = 0;
	unsigned char buf[MAX_DTLS_MTU] = "";
	uint8_t is_ice = rtp_session->ice.ice_user ? 1 : 0;
	int ready = is_ice ? (rtp_session->ice.rready && rtp_session->ice.ready) : 1;
	int pending;
	switch_channel_t *channel = NULL;
	switch_bool_t is_rtcp = SWITCH_FALSE;
	switch_time_t now = switch_micro_time_now();

	if (dtls->state < DS_READY &&
		(dtls->preserve_restart_pending || dtls->preserve_restart_migrated) &&
		(!dtls->restart_deadline_us || now >= dtls->restart_deadline_us)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
			"%s DTLS association expired during ICE-restart tuple migration; failing closed\n",
			rtp_type(rtp_session));
		dtls_set_state(dtls, DS_FAIL);
		return dtls_state_fail(rtp_session, dtls);
	}

	if (!dtls->bytes && !ready && !dtls->preserve_restart_migrated) {
		return 0;
	}

	if (is_ice && !rtp_session->ice.addr) {
		return 0;
	}

	if (is_ice && !(rtp_session->ice.type & ICE_LITE) && !rtp_session->ice.cand_responsive &&
		!dtls->preserve_restart_migrated) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG6, "Got DTLS packet but candidate is not responsive\n");

		return 0;
	}

	if (rtp_session->session) {
		channel = switch_core_session_get_channel(rtp_session->session);
	}

	is_rtcp = (dtls == rtp_session->rtcp_dtls && rtp_session->dtls != rtp_session->rtcp_dtls) ? SWITCH_TRUE : SWITCH_FALSE;

	if (dtls->bytes && is_ice && !switch_cmp_addr(rtp_session->from_addr, rtp_session->ice.addr, SWITCH_FALSE)) {
		char tmp_buf1[80] = "";
		char tmp_buf2[80] = "";
		const char *host_from = switch_get_addr(tmp_buf1, sizeof(tmp_buf1), rtp_session->from_addr);
		const char *host_ice_cur_addr = switch_get_addr(tmp_buf2, sizeof(tmp_buf2), rtp_session->ice.addr);
		switch_port_t from_port = switch_sockaddr_get_port(rtp_session->from_addr);
		switch_bool_t guard_recovery_dtls_tuple = SWITCH_FALSE;
		int nominated = 0;

		if (dtls->preserve_restart_pending) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
				"DTLS packet from %s:%u rejected before authenticated ICE-restart nomination\n",
				host_from, from_port);
			return 0;
		}

		if (dtls->preserve_restart_migrated) {
			if (dtls->restart_old_peer_addr && dtls->restart_deadline_us && now < dtls->restart_deadline_us &&
				switch_cmp_addr(rtp_session->from_addr, dtls->restart_old_peer_addr, SWITCH_FALSE)) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
					"Accepting bounded old-tuple DTLS input from %s:%u after ICE-restart migration\n",
					host_from, from_port);
				goto dtls_input_accepted;
			}
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
				"DTLS packet from non-current tuple %s:%u rejected after ICE-restart migration\n",
				host_from, from_port);
			return 0;
		}

		/* Accept DTLS from a USE-CANDIDATE nominated address (e.g. relay). */
		if (zstr(host_from)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
				"Got DTLS packet from unresolvable address. Ignored.\n");
			return 0;
		}

		if (rtp_session->ice.ice_params) {
			int ci;
			for (ci = 0; ci < rtp_session->ice.ice_params->cand_idx[rtp_session->ice.proto]; ++ci) {
				icand_t *c = &rtp_session->ice.ice_params->cands[ci][rtp_session->ice.proto];
				if (c->use_candidate && c->con_addr &&
				    !strcmp(c->con_addr, host_from) &&
				    c->con_port == from_port) {
					nominated = 1;
					break;
				}
			}
		}

		guard_recovery_dtls_tuple = switch_rtp_pvt_should_guard_recovery_dtls_tuple(rtp_session->ice.addr, rtp_session->from_addr,
			dtls->state, is_rtcp, channel && switch_channel_test_flag(channel, CF_RECOVERING) ? SWITCH_TRUE : SWITCH_FALSE,
			nominated ? SWITCH_RTP_RECOVERY_NOMINATION_PERSISTED : SWITCH_RTP_RECOVERY_NOMINATION_NONE);

		if (guard_recovery_dtls_tuple) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
				"Got DTLS packet from [%s:%d] during recovery DTLS restart while current ICE is [%s]. Ignored.\n",
				host_from, from_port, host_ice_cur_addr);
			return 0;
		} else if (!nominated && dtls->state < DS_READY) {
			/* Pre-READY: accept non-nominated DTLS for handshake (fingerprint auth) but don't switch dest. */
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
				"DTLS packet from [%s] (not nominated), processing for handshake (current ICE [%s]).\n",
				host_from, host_ice_cur_addr);
		} else if (!nominated) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
				"Got DTLS packet from [%s] whilst current ICE negotiated address is [%s]. Ignored.\n",
				host_from, host_ice_cur_addr);
			return 0;
		} else if (dtls->state >= DS_READY && rtp_session->ice.ready) {
			/* DTLS established + ICE settled: don't flip-flop from competing nominations. */
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
				"DTLS READY + ICE settled, ignoring nomination from [%s:%d] (current [%s]).\n",
				host_from, from_port, host_ice_cur_addr);
			return 0;
		} else {
			/* Nominated addr - accept and update ICE under write -> ICE order. */
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
				"DTLS from nominated addr [%s:%d], switching from [%s]. Accepted.\n",
				host_from, from_port, host_ice_cur_addr);
			if (!dtls_update_nominated_destination(rtp_session, dtls, host_from, from_port)) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
					"DTLS nominated tuple %s:%u changed while reordering destination locks; ignored\n",
					host_from, from_port);
				return 0;
			}
		}
	}

 dtls_input_accepted:
	if (dtls->preserve_restart_migrated && dtls->state < DS_READY &&
		dtls->state != DS_SETUP && dtls_peer_packet_is_duplicate(dtls, dtls->data, dtls->bytes)) {
		if (dtls_replay_last_flight(rtp_session, dtls) != 0) {
			dtls_set_state(dtls, DS_FAIL);
			return dtls_state_fail(rtp_session, dtls);
		}
		return 0;
	}

	if (dtls->preserve_restart_migrated && dtls->state == DS_SETUP &&
		dtls->bytes > 0 && dtls->data) {
		if (!dtls->last_flight_packet_count || !dtls->last_flight_len) {
			dtls_set_state(dtls, DS_FAIL);
			return dtls_state_fail(rtp_session, dtls);
		}
		migrated_setup = 1;
	}

	if (is_ice && dtls->bytes > 0 && dtls->data && dtls->state > DS_OFF && dtls->state < DS_READY && !dtls->handshake_peer_set) {
		char dtls_peer_buf[80] = "";
		const char *dtls_peer_host = switch_get_addr(dtls_peer_buf, sizeof(dtls_peer_buf), rtp_session->from_addr);
		switch_port_t dtls_peer_port = switch_sockaddr_get_port(rtp_session->from_addr);

		if (!zstr(dtls_peer_host) && switch_sockaddr_info_get(&dtls->handshake_peer_addr, dtls_peer_host, SWITCH_UNSPEC, dtls_peer_port, 0, rtp_session->pool) == SWITCH_STATUS_SUCCESS) {
			dtls->handshake_peer_set = 1;
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG5,
				"DTLS handshake peer locked to %s:%d until READY\n", dtls_peer_host, dtls_peer_port);
		}
	}

	/* Finish server setup before dispatching a retry on the same association. */
	setup = dtls->state == DS_SETUP && (dtls->type & DTLS_TYPE_SERVER);
	if (setup) {
		r = dtls_state_setup(rtp_session, dtls);
	}

	if (dtls->state == DS_READY) {
		ready_responses = dtls->ready_receive.responses;
		/* Keep the existing association and output path for a lost server final flight. */
		if ((dtls->type & DTLS_TYPE_SERVER) && dtls->bytes > 0 && dtls->data &&
			switch_dtls_ready_receive(&dtls->ready_receive, dtls->ssl, dtls->read_bio, dtls->write_bio,
				dtls->data, dtls->bytes, (uint64_t)switch_mono_micro_time_now()) < 0) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
				"%s Disabling post-handshake DTLS receive processing (SSL error %d); retaining SRTP state\n",
				rtp_type(rtp_session), dtls->ready_receive.ssl_error);
		}
		if (migrated_setup && dtls->ready_receive.responses == ready_responses &&
			dtls_replay_last_flight(rtp_session, dtls) != 0) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
				"%s Failed to replay preserved DTLS flight after migrated setup\n",
				rtp_type(rtp_session));
			dtls_set_state(dtls, DS_FAIL);
			return dtls_state_fail(rtp_session, dtls);
		}
	} else if (!setup && dtls->bytes > 0 && dtls->data) {
		ret = BIO_write(dtls->read_bio, dtls->data, (int)dtls->bytes);
		if (ret <= 0) {
			ret = SSL_get_error(dtls->ssl, ret);
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s DTLS packet decode err: SSL err %d\n", rtp_type(rtp_session), ret);
		} else if (ret != (int)dtls->bytes) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s DTLS packet decode err: read %d bytes instead of %d\n", rtp_type(rtp_session), ret, (int)dtls->bytes);
		}
	}

	if (!dtls->bytes && dtls->state > DS_OFF && dtls->state < DS_READY) {
		ret = DTLSv1_handle_timeout(dtls->ssl);
		if (ret < 0) {
			dtls_set_state(dtls, DS_FAIL);
			return dtls_state_fail(rtp_session, dtls);
		}
		if (!ret && dtls->preserve_restart_migrated && dtls->last_flight_packet_count &&
			dtls->last_flight_sent_us && now >= dtls->last_flight_sent_us + 1000000 &&
			dtls_replay_last_flight(rtp_session, dtls) != 0) {
			dtls_set_state(dtls, DS_FAIL);
			return dtls_state_fail(rtp_session, dtls);
		}
	}

	if (!setup && dtls_states[dtls->state]) {
		r = dtls_states[dtls->state](rtp_session, dtls);
	}

	while ((pending = BIO_ctrl_pending(dtls->filter_bio)) > 0) {
		switch_assert(pending <= sizeof(buf));

		len = BIO_read(dtls->write_bio, buf, pending);
		if (len > 0) {
			if (!dtls_capture_flight_packet(rtp_session, dtls, buf, (switch_size_t)len,
				capture_started ? SWITCH_FALSE : SWITCH_TRUE)) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
					"Failed to retain %s DTLS flight for retransmission\n", rtp_type(rtp_session));
			}
			capture_started = 1;
			bytes = len;
			ret = switch_socket_sendto(dtls->sock_output, dtls->remote_addr, 0, (void *)buf, &bytes);

			if (ret != SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s DTLS packet not written to socket: %d\n", rtp_type(rtp_session), ret);
			} else if (bytes != len) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s DTLS packet write err: written %d bytes instead of %d\n", rtp_type(rtp_session), (int)bytes, len);
			}
			if (ret == SWITCH_STATUS_SUCCESS && bytes == (switch_size_t)len) {
				dtls->last_flight_sent_us = now;
			}
		} else {
			ret = SSL_get_error(dtls->ssl, len);
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s DTLS packet encode err: SSL err %d\n", rtp_type(rtp_session), ret);
		}
	}
	if (capture_started && dtls->bytes > 0 &&
		!dtls_capture_peer_packet(rtp_session, dtls, dtls->data, dtls->bytes)) {
		dtls_set_state(dtls, DS_FAIL);
		return dtls_state_fail(rtp_session, dtls);
	}

	return r;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_dtls_input_from(switch_rtp_t *rtp_session,
	dtls_type_t type, const char *host, switch_port_t port, const void *input, switch_size_t input_len)
{
	switch_dtls_t *dtls;
	switch_sockaddr_t *from_addr = NULL;
	switch_sockaddr_t *saved_from_addr;
	int state_result;

	if (!rtp_session || zstr(host) || !port || !input || !input_len || !switch_rtp_ready(rtp_session) ||
		switch_sockaddr_info_get(&from_addr, host, SWITCH_UNSPEC, port, 0, rtp_session->pool) !=
			SWITCH_STATUS_SUCCESS || !from_addr) {
		return SWITCH_STATUS_FALSE;
	}

	READ_INC(rtp_session);
	WRITE_INC(rtp_session);
	switch_mutex_lock(rtp_session->ice_mutex);
	if (!switch_rtp_ready(rtp_session)) {
		switch_mutex_unlock(rtp_session->ice_mutex);
		WRITE_DEC(rtp_session);
		READ_DEC(rtp_session);
		return SWITCH_STATUS_FALSE;
	}
	dtls = (type & DTLS_TYPE_RTCP) && !(type & DTLS_TYPE_RTP) ?
		rtp_session->rtcp_dtls : rtp_session->dtls;
	if (!dtls) {
		switch_mutex_unlock(rtp_session->ice_mutex);
		WRITE_DEC(rtp_session);
		READ_DEC(rtp_session);
		return SWITCH_STATUS_FALSE;
	}
	saved_from_addr = rtp_session->from_addr;
	rtp_session->from_addr = from_addr;
	dtls->bytes = input_len;
	dtls->data = (void *)input;
	state_result = do_dtls(rtp_session, dtls);
	dtls->bytes = 0;
	dtls->data = NULL;
	rtp_session->from_addr = saved_from_addr;
	switch_mutex_unlock(rtp_session->ice_mutex);
	WRITE_DEC(rtp_session);
	READ_DEC(rtp_session);

	return state_result < 0 ? SWITCH_STATUS_FALSE : SWITCH_STATUS_SUCCESS;
}

/* Media liveness: a datagram counts as activity once its source is admitted, whatever the
 * payload checks after admission then do with it. */
static inline void rtp_note_admitted_activity(switch_rtp_t *rtp_session)
{
	if (rtp_session->media_timeout || rtp_session->ice.ice_user) {
		rtp_session->last_media = switch_micro_time_now();
	}
}

/* Without ICE a DTLS-SRTP peer can send from a tuple other than its SDP address (NAT,
 * multi-homed host), and no SRTP media precedes the keys for auto-adjust to learn from.
 * Feed its handshake, and the server's bounded final-flight recovery at READY, to the
 * association; replies still go to dtls->remote_addr. The association can be replaced
 * under ice_mutex, so decide from one snapshot taken under it. */
static switch_bool_t non_ice_dtls_accepts_foreign_tuple(switch_rtp_t *rtp_session)
{
	switch_dtls_t *dtls;
	switch_bool_t accept = SWITCH_FALSE;

	switch_mutex_lock(rtp_session->ice_mutex);
	dtls = rtp_session->dtls;
	if (dtls && (dtls->state == DS_HANDSHAKE || dtls->state == DS_SETUP ||
			(dtls->state == DS_READY && (dtls->type & DTLS_TYPE_SERVER)))) {
		accept = SWITCH_TRUE;
	}
	switch_mutex_unlock(rtp_session->ice_mutex);

	return accept;
}

static switch_status_t read_rtp_packet(switch_rtp_t *rtp_session, switch_size_t *bytes, switch_frame_flag_t *flags,
									   payload_map_t **pmapP, switch_status_t poll_status, switch_bool_t return_jb_packet,
									   switch_bool_t *retry_rejected);

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_get_media_liveness(switch_rtp_t *rtp_session,
	switch_time_t *last_media, uint32_t *missed_count)
{
	if (!rtp_session || !last_media || !missed_count) {
		return SWITCH_STATUS_FALSE;
	}

	*last_media = rtp_session->last_media;
	*missed_count = rtp_session->missed_count;

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_get_rejected_total(switch_rtp_t *rtp_session, uint32_t *rejected)
{
	if (!rtp_session || !rejected) {
		return SWITCH_STATUS_FALSE;
	}

	*rejected = rtp_session->inject_dos.rejected;

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_get_srtp_recv_errors(switch_rtp_t *rtp_session, uint32_t *errors)
{
	if (!rtp_session || !errors) {
		return SWITCH_STATUS_FALSE;
	}

	*errors = rtp_session->srtp_errs[rtp_session->srtp_idx_rtp];

	return SWITCH_STATUS_SUCCESS;
}

static void switch_rtp_inject_dos_maintain(switch_rtp_t *rtp_session, switch_time_t now);
static inline switch_bool_t switch_rtp_inject_dos_due(switch_rtp_t *rtp_session);
static inline uint32_t switch_rtp_inject_auto_adj_home(const switch_rtp_inject_auto_adj_table_t *table, const char *key);
static switch_rtp_inject_auto_adj_source_t *switch_rtp_inject_auto_adj_find(switch_rtp_inject_dos_packet_t *packet,
	const char *src_host, switch_bool_t insert);
static switch_bool_t switch_rtp_inject_auto_adj_check(switch_rtp_t *rtp_session, switch_rtp_inject_dos_packet_t *packet,
	const char *src_host, switch_time_t now);
static switch_time_t switch_rtp_inject_auto_adj_age_limit(uint32_t count, switch_time_t ptime_us);
static inline switch_time_t switch_rtp_inject_ptime_us(switch_rtp_t *rtp_session);
static void switch_rtp_inject_auto_adj_configure(switch_rtp_t *rtp_session, switch_channel_t *channel, switch_bool_t table_fails);

static switch_rtp_inject_dos_packet_t *pvt_inject_dos_category(switch_rtp_t *rtp_session,
	switch_rtp_pvt_inject_dos_category_t category)
{
	switch (category) {
	case SWITCH_RTP_PVT_INJECT_DOS_RTP: return &rtp_session->inject_dos.rtp;
	case SWITCH_RTP_PVT_INJECT_DOS_RTCP: return &rtp_session->inject_dos.rtcp;
	case SWITCH_RTP_PVT_INJECT_DOS_DTLS: return &rtp_session->inject_dos.dtls;
	case SWITCH_RTP_PVT_INJECT_DOS_STUN: return &rtp_session->inject_dos.stun;
	case SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN: return &rtp_session->inject_dos.unknown;
	}

	return NULL;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_get_inject_dos_state(switch_rtp_t *rtp_session,
	switch_rtp_pvt_inject_dos_category_t category, switch_rtp_pvt_inject_dos_state_t *state)
{
	switch_rtp_inject_dos_packet_t *packet;

	if (!rtp_session || !state || !(packet = pvt_inject_dos_category(rtp_session, category))) {
		return SWITCH_STATUS_FALSE;
	}

	memset(state, 0, sizeof(*state));
	state->count = packet->count;
	state->pps = packet->pps;
	state->window_start = packet->ts;
	state->last_alert = packet->last_alert_log;
	state->first_window = packet->init ? SWITCH_TRUE : SWITCH_FALSE;
	state->maintain = rtp_session->inject_dos.maintain ? SWITCH_TRUE : SWITCH_FALSE;
	state->maintenance_runs = rtp_session->inject_dos.maintenance_runs;

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_set_inject_dos_count(switch_rtp_t *rtp_session,
	switch_rtp_pvt_inject_dos_category_t category, uint32_t count)
{
	switch_rtp_inject_dos_packet_t *packet;

	if (!rtp_session || !(packet = pvt_inject_dos_category(rtp_session, category))) {
		return SWITCH_STATUS_FALSE;
	}

	packet->count = count;
	if (packet->init) {
		packet->pps = count;
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_pin_inject_dos_clock(switch_rtp_t *rtp_session, switch_time_t now)
{
	if (!rtp_session) {
		return SWITCH_STATUS_FALSE;
	}

	rtp_session->inject_dos.clock_pin = now;

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_inject_dos_tick_at(switch_rtp_t *rtp_session, switch_time_t now)
{
	if (!rtp_session) {
		return SWITCH_STATUS_FALSE;
	}

	if (switch_rtp_inject_dos_due(rtp_session)) {
		switch_rtp_inject_dos_maintain(rtp_session, now);
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_get_auto_adj_state(switch_rtp_t *rtp_session, switch_rtp_pvt_auto_adj_state_t *state)
{
	switch_rtp_inject_dos_packet_t *packet;
	uint32_t i;

	if (!rtp_session || !state) {
		return SWITCH_STATUS_FALSE;
	}

	packet = &rtp_session->inject_dos.rtp;
	memset(state, 0, sizeof(*state));
	state->available = packet->auto_adj_sources ? SWITCH_TRUE : SWITCH_FALSE;
	state->tracked = packet->auto_adj_sources_count;
	state->capacity = RTP_AUTO_ADJ_SOURCES_MAX;
	state->slots = RTP_AUTO_ADJ_SOURCE_SLOTS;
	state->probes = RTP_AUTO_ADJ_SOURCE_PROBES;
	state->expire_per_step = RTP_AUTO_ADJ_SOURCE_EXPIRE_PER_STEP;
	state->untracked = packet->auto_adj_untracked;
	state->age_limit = switch_rtp_inject_auto_adj_age_limit(packet->auto_adj_sources_count, switch_rtp_inject_ptime_us(rtp_session));
	state->threshold = rtp_session->inject_dos.packet_not_advertised_reject_thr;
	state->wait_for_advertised_us = rtp_session->autoadj_wait_for_advertised_interval;
	state->ptime_us = switch_rtp_inject_ptime_us(rtp_session);

	if (packet->auto_adj_sources) {
		for (i = 0; i < RTP_AUTO_ADJ_SOURCE_SLOTS; i++) {
			if (packet->auto_adj_sources->slots[i] == RTP_AUTO_ADJ_SLOT_TOMBSTONE) {
				state->tombstones++;
			}
		}
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_auto_adj_check_at(switch_rtp_t *rtp_session, const char *host,
	switch_time_t now, switch_bool_t *reject)
{
	if (!rtp_session || zstr(host) || !reject ||
		rtp_session->inject_dos.packet_not_advertised_reject_thr < RTP_PACKET_NOT_ADVERTISED_REJECT_THR_MIN) {
		return SWITCH_STATUS_FALSE;
	}

	*reject = switch_rtp_inject_auto_adj_check(rtp_session, &rtp_session->inject_dos.rtp, host, now);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_get_auto_adj_source(switch_rtp_t *rtp_session, const char *host,
	int *pppt, switch_time_t *last_seen)
{
	switch_rtp_inject_auto_adj_source_t *src;

	if (!rtp_session || zstr(host)) {
		return SWITCH_STATUS_FALSE;
	}

	if (!(src = switch_rtp_inject_auto_adj_find(&rtp_session->inject_dos.rtp, host, SWITCH_FALSE))) {
		return SWITCH_STATUS_NOTFOUND;
	}

	if (pppt) {
		*pppt = src->pppt;
	}

	if (last_seen) {
		*last_seen = src->last_seen;
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_get_auto_adj_home_slot(switch_rtp_t *rtp_session, const char *host, uint32_t *slot)
{
	if (!rtp_session || zstr(host) || !slot || !rtp_session->inject_dos.rtp.auto_adj_sources) {
		return SWITCH_STATUS_FALSE;
	}

	*slot = switch_rtp_inject_auto_adj_home(rtp_session->inject_dos.rtp.auto_adj_sources, host);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_drop_auto_adj_table(switch_rtp_t *rtp_session)
{
	if (!rtp_session) {
		return SWITCH_STATUS_FALSE;
	}

	rtp_session->inject_dos.rtp.auto_adj_sources = NULL;
	rtp_session->inject_dos.rtp.lru_head = NULL;
	rtp_session->inject_dos.rtp.lru_tail = NULL;
	rtp_session->inject_dos.rtp.auto_adj_sources_count = 0;

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_auto_adj_reconfigure(switch_rtp_t *rtp_session, switch_bool_t table_fails)
{
	if (!rtp_session) {
		return SWITCH_STATUS_FALSE;
	}

	switch_rtp_inject_auto_adj_configure(rtp_session,
		rtp_session->session ? switch_core_session_get_channel(rtp_session->session) : NULL, table_fails);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_receive_once(switch_rtp_t *rtp_session, uint32_t timeout_ms,
	switch_rtp_pvt_receive_result_t *result)
{
	switch_size_t bytes = 0;
	switch_frame_flag_t flags = 0;
	payload_map_t *pmap = NULL;
	int32_t fdr = 0;
	switch_time_t deadline;
	switch_bool_t got_any = SWITCH_FALSE;
	uint32_t rejected_before;

	if (!rtp_session || !result || !switch_rtp_ready(rtp_session) || !rtp_session->read_pollfd) {
		return SWITCH_STATUS_FALSE;
	}

	memset(result, 0, sizeof(*result));
	deadline = switch_micro_time_now() + (switch_time_t)timeout_ms * 1000;
	READ_INC(rtp_session);
	rejected_before = rtp_session->inject_dos.rejected;

	/* Wait up to timeout_ms for the first datagram, then keep reading what arrives within 50ms of
	 * that first read. The bound applies to the waits between reads only: read_rtp_packet() may
	 * wait internally after consuming a DTLS or STUN datagram, within its own read limits.
	 * Classification is only reported for datagrams it returns on (RTP, RTCP); rejected
	 * datagrams are counted in result->rejected. */
	for (;;) {
		switch_time_t now = switch_micro_time_now();

		if (now >= deadline || switch_poll(rtp_session->read_pollfd, 1, &fdr, deadline - now) != SWITCH_STATUS_SUCCESS) {
			break;
		}

		bytes = 0;
		flags = 0;
		if (!got_any) {
			switch_time_t drain_end = switch_micro_time_now() + 50000;

			if (drain_end < deadline) {
				deadline = drain_end;
			}
			got_any = SWITCH_TRUE;
		}
		rtp_session->inject_dos.read_rejects_left = RTP_MAX_REJECTED_PACKETS_PER_READ;
		result->status = read_rtp_packet(rtp_session, &bytes, &flags, &pmap, SWITCH_STATUS_SUCCESS, SWITCH_FALSE, NULL);
		result->bytes = bytes;
		if (rtp_session->has_rtp) result->has_rtp = SWITCH_TRUE;
		if (rtp_session->has_rtcp) result->has_rtcp = SWITCH_TRUE;
		if (rtp_session->has_ice) result->has_ice = SWITCH_TRUE;
		if (rtp_session->has_dtls) result->has_dtls = SWITCH_TRUE;
		if (result->status == SWITCH_STATUS_GENERR) {
			break;
		}
	}

	if (!got_any) {
		READ_DEC(rtp_session);
		return SWITCH_STATUS_TIMEOUT;
	}

	result->autoadj = switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_AUTOADJ) ? SWITCH_TRUE : SWITCH_FALSE;
	result->rejected = rtp_session->inject_dos.rejected - rejected_before;
	result->rtp_dos_count = rtp_session->inject_dos.rtp.count;
	result->dtls_dos_count = rtp_session->inject_dos.dtls.count;
	result->stun_dos_count = rtp_session->inject_dos.stun.count;

	switch_mutex_lock(rtp_session->ice_mutex);
	result->inbound_media_idx = rtp_session->ice.inbound_media_idx;
	switch_mutex_unlock(rtp_session->ice_mutex);

	READ_DEC(rtp_session);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_dtls_timer_tick(switch_rtp_t *rtp_session, dtls_type_t type)
{
	switch_dtls_t *dtls;
	int state_result;

	if (!rtp_session || !switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	READ_INC(rtp_session);
	WRITE_INC(rtp_session);
	switch_mutex_lock(rtp_session->ice_mutex);
	dtls = (type & DTLS_TYPE_RTCP) && !(type & DTLS_TYPE_RTP) ?
		rtp_session->rtcp_dtls : rtp_session->dtls;
	if (!switch_rtp_ready(rtp_session) || !dtls) {
		switch_mutex_unlock(rtp_session->ice_mutex);
		WRITE_DEC(rtp_session);
		READ_DEC(rtp_session);
		return SWITCH_STATUS_FALSE;
	}
	dtls->bytes = 0;
	dtls->data = NULL;
	state_result = do_dtls(rtp_session, dtls);
	switch_mutex_unlock(rtp_session->ice_mutex);
	WRITE_DEC(rtp_session);
	READ_DEC(rtp_session);

	return state_result < 0 ? SWITCH_STATUS_FALSE : SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pvt_dtls_step(switch_rtp_t *rtp_session, dtls_type_t type,
	const void *input, switch_size_t input_len, void *output, switch_size_t output_capacity,
	switch_size_t *output_len)
{
	switch_dtls_t *dtls;
	switch_size_t total = 0;
	switch_time_t now;
	int pending;
	int len;
	int state_result = 0;
	int capture_started = 0;
	uint16_t replay_idx;
	switch_size_t replay_bytes;

	if (!rtp_session || !output_len || (input_len && !input) || (output_capacity && !output)) {
		return SWITCH_STATUS_FALSE;
	}
	*output_len = 0;
	now = switch_micro_time_now();

	READ_INC(rtp_session);
	WRITE_INC(rtp_session);
	if (!switch_rtp_ready(rtp_session)) {
		WRITE_DEC(rtp_session);
		READ_DEC(rtp_session);
		return SWITCH_STATUS_FALSE;
	}

	switch_mutex_lock(rtp_session->ice_mutex);
	dtls = type & DTLS_TYPE_RTP ? rtp_session->dtls : rtp_session->rtcp_dtls;
	if (!dtls) {
		switch_mutex_unlock(rtp_session->ice_mutex);
		WRITE_DEC(rtp_session);
		READ_DEC(rtp_session);
		return SWITCH_STATUS_FALSE;
	}
	if (dtls->state < DS_READY &&
		(dtls->preserve_restart_pending || dtls->preserve_restart_migrated) &&
		(!dtls->restart_deadline_us || now >= dtls->restart_deadline_us)) {
		dtls_set_state(dtls, DS_FAIL);
		state_result = dtls_state_fail(rtp_session, dtls);
	} else if (dtls->preserve_restart_migrated && dtls->state == DS_SETUP && input_len) {
		if (!dtls->last_flight_len || !dtls->last_flight_packet_count) {
			dtls_set_state(dtls, DS_FAIL);
			state_result = dtls_state_fail(rtp_session, dtls);
		} else if (dtls->last_flight_len > output_capacity) {
			state_result = -1;
		} else {
			for (replay_idx = 0; replay_idx < dtls->last_flight_packet_count; ++replay_idx) {
				replay_bytes = dtls->last_flight_packet_sizes[replay_idx];
				if (!replay_bytes || !dtls->last_flight_packets[replay_idx] ||
					total + replay_bytes > output_capacity) {
					state_result = -1;
					break;
				}
				memcpy((unsigned char *)output + total,
					dtls->last_flight_packets[replay_idx], replay_bytes);
				total += replay_bytes;
			}
		}
	} else if (input_len && BIO_write(dtls->read_bio, input, (int)input_len) != (int)input_len) {
		state_result = -1;
	} else if (dtls_states[dtls->state]) {
		state_result = dtls_states[dtls->state](rtp_session, dtls);
	}

	while (state_result >= 0 && (pending = BIO_ctrl_pending(dtls->filter_bio)) > 0) {
		if (total + (switch_size_t)pending > output_capacity) {
			state_result = -1;
			break;
		}
		len = BIO_read(dtls->write_bio, (unsigned char *)output + total, pending);
		if (len <= 0) {
			state_result = -1;
			break;
		}
		if (!dtls_capture_flight_packet(rtp_session, dtls, (unsigned char *)output + total,
			(switch_size_t)len, capture_started ? SWITCH_FALSE : SWITCH_TRUE)) {
			state_result = -1;
			break;
		}
		capture_started = 1;
		total += (switch_size_t)len;
	}
	if (state_result >= 0 && capture_started && input_len &&
		!dtls_capture_peer_packet(rtp_session, dtls, input, input_len)) {
		state_result = -1;
	}
	*output_len = total;
	switch_mutex_unlock(rtp_session->ice_mutex);
	WRITE_DEC(rtp_session);
	READ_DEC(rtp_session);

	return state_result < 0 ? SWITCH_STATUS_FALSE : SWITCH_STATUS_SUCCESS;
}

#if VERIFY
static int cb_verify_peer(int preverify_ok, X509_STORE_CTX *ctx)
{
	SSL *ssl = NULL;
	switch_dtls_t *dtls;
	X509 *cert;
	int r = 0;

	ssl = X509_STORE_CTX_get_app_data(ctx);
	dtls = (switch_dtls_t *) SSL_get_app_data(ssl);

	if (!(ssl && dtls)) {
		return 0;
	}

	if ((cert = SSL_get_peer_certificate(dtls->ssl))) {
		dtls_fingerprint_t fp = {0};

		fp.type = dtls->remote_fp->type;

		switch_core_cert_extract_fingerprint(cert, &fp);
		r = (!zstr(fp.str) && !strncasecmp(fp.str, dtls->remote_fp->str, MAX_FPSTRLEN));

		X509_free(cert);
	} else {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(dtls->rtp_session->session), SWITCH_LOG_ERROR, "%s CERT ERR!\n", rtp_type(dtls->rtp_session));
	}

	return r;
}
#endif


////////////

#if OPENSSL_VERSION_NUMBER < 0x10100000L
static BIO_METHOD dtls_bio_filter_methods;
#else
static BIO_METHOD *dtls_bio_filter_methods;
#endif

BIO_METHOD *BIO_dtls_filter(void) {
#if OPENSSL_VERSION_NUMBER < 0x10100000L	
	return(&dtls_bio_filter_methods);
#else
	return(dtls_bio_filter_methods);
#endif
}

typedef struct packet_list_s {
	//void *packet;
	int size;
	struct packet_list_s *next;
} packet_list_t;
 
/* Helper struct to keep the filter state */
typedef struct dtls_bio_filter {
	packet_list_t *packets;
	packet_list_t *unused;
	packet_list_t *tail;
	switch_mutex_t *mutex;
	switch_memory_pool_t *pool;
	long mtu;
} dtls_bio_filter;
 
 
static int dtls_bio_filter_new(BIO *bio) {
	/* Create a filter state struct */
	dtls_bio_filter *filter;
	switch_memory_pool_t *pool;

	switch_core_new_memory_pool(&pool);
	filter = switch_core_alloc(pool, sizeof(*filter));
	filter->pool = pool;

	filter->packets = NULL;
	switch_mutex_init(&filter->mutex, SWITCH_MUTEX_NESTED, filter->pool);
 
	/* Set the BIO as initialized */
#if OPENSSL_VERSION_NUMBER < 0x10100000L
	bio->init = 1;
	bio->ptr = filter;
	bio->flags = 0;
#else
	BIO_set_init(bio, 1);
	BIO_set_data(bio, filter);
	BIO_clear_flags(bio, ~0);
#endif
	
	return 1;
}
 
static int dtls_bio_filter_free(BIO *bio) {
	dtls_bio_filter *filter;

	if (bio == NULL) {
		return 0;
	}
 
	/* Get rid of the filter state */
#if OPENSSL_VERSION_NUMBER < 0x10100000L
	filter = (dtls_bio_filter *)bio->ptr;
#else
	filter = (dtls_bio_filter *)BIO_get_data(bio);
#endif

	if (filter != NULL) {
		switch_memory_pool_t *pool = filter->pool;
		switch_core_destroy_memory_pool(&pool);
		pool = NULL;
		filter = NULL;
	}

#if OPENSSL_VERSION_NUMBER < 0x10100000L
	bio->ptr = NULL;
	bio->init = 0;
	bio->flags = 0;
#else
	BIO_set_init(bio, 0);
	BIO_set_data(bio, NULL);
	BIO_clear_flags(bio, ~0);
#endif
	return 1;
}
 
static int dtls_bio_filter_write(BIO *bio, const char *in, int inl) {
	long ret;
	dtls_bio_filter *filter;
	
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG1, "dtls_bio_filter_write: %p, %d\n", (void *)in, inl);
	/* Forward data to the write BIO */
#if OPENSSL_VERSION_NUMBER < 0x10100000L
	ret = BIO_write(bio->next_bio, in, inl);
#else
	ret = BIO_write(BIO_next(bio), in, inl);
#endif
	
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG1, "  -- %ld\n", ret);
 
	/* Keep track of the packet, as we'll advertize them one by one after a pending check */
#if OPENSSL_VERSION_NUMBER < 0x10100000L
	filter = (dtls_bio_filter *)bio->ptr;
#else
	filter = (dtls_bio_filter *)BIO_get_data(bio);
#endif

	if (filter != NULL) {
		packet_list_t *node;

		switch_mutex_lock(filter->mutex);
		if (filter->unused) {
			node = filter->unused;
			node->next = NULL;
			filter->unused = filter->unused->next;
		} else {
			node = switch_core_alloc(filter->pool, sizeof(*node));
		}

		node->size = ret;

		if (filter->tail) {
			filter->tail->next = node;
		} else {
			filter->packets = node;
		}

		filter->tail = node;

		switch_mutex_unlock(filter->mutex);
		//switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "New list length: %d\n", g_list_length(filter->packets));
	}
	return ret;
}
 
static long dtls_bio_filter_ctrl(BIO *bio, int cmd, long num, void *ptr) {
#if OPENSSL_VERSION_NUMBER < 0x10100000L
	dtls_bio_filter *filter = (dtls_bio_filter *)bio->ptr;
#else
	dtls_bio_filter *filter = (dtls_bio_filter *)BIO_get_data(bio);
#endif

	switch(cmd) {
	case BIO_CTRL_DGRAM_GET_FALLBACK_MTU:
		return 1200;
	case BIO_CTRL_DGRAM_SET_MTU:
		filter->mtu = num;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG1, "Setting MTU: %ld\n", filter->mtu);
		return num;
	case BIO_CTRL_FLUSH:
		return 1;
	case BIO_CTRL_DGRAM_QUERY_MTU:
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG1, "Advertizing MTU: %ld\n", filter->mtu);
		return filter->mtu;
	case BIO_CTRL_WPENDING:
		return 0L;
	case BIO_CTRL_PENDING: {
		int pending = 0;
		packet_list_t *top;

		if (filter == NULL) {
			return 0;
		}

		switch_mutex_lock(filter->mutex);
		if ((top = filter->packets)) {
			filter->packets = filter->packets->next;
			
			if (top == filter->tail || !filter->packets) {
				filter->tail = NULL;
			}
			
			pending = top->size;
			top->next = filter->unused;
			filter->unused = top;
		}
		switch_mutex_unlock(filter->mutex);

		return pending;
	}
	default:
		//switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "dtls_bio_filter_ctrl: %d\n", cmd);
		break;
	}
	return 0;
}

#if OPENSSL_VERSION_NUMBER < 0x10100000L
static BIO_METHOD dtls_bio_filter_methods = {
	BIO_TYPE_FILTER,
	"DTLS filter",
	dtls_bio_filter_write,
	NULL,
	NULL,
	NULL,
	dtls_bio_filter_ctrl,
	dtls_bio_filter_new,
	dtls_bio_filter_free,
	NULL
};
#else
static BIO_METHOD *dtls_bio_filter_methods = NULL;
#endif

static void switch_rtp_dtls_init(void) {
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
	dtls_bio_filter_methods = BIO_meth_new(BIO_TYPE_FILTER | BIO_get_new_index(), "DTLS filter");
	BIO_meth_set_write(dtls_bio_filter_methods, dtls_bio_filter_write);
	BIO_meth_set_ctrl(dtls_bio_filter_methods, dtls_bio_filter_ctrl);
	BIO_meth_set_create(dtls_bio_filter_methods, dtls_bio_filter_new);
	BIO_meth_set_destroy(dtls_bio_filter_methods, dtls_bio_filter_free);
#endif
}

static void switch_rtp_dtls_destroy(void) {
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
	if (dtls_bio_filter_methods) {
		BIO_meth_free(dtls_bio_filter_methods);
		dtls_bio_filter_methods = NULL;
	}
#endif
}

///////////



SWITCH_DECLARE(int) switch_rtp_has_dtls(void) {
#ifdef HAVE_OPENSSL_DTLS_SRTP
	return 1;
#else
	return 0;
#endif
}

SWITCH_DECLARE(dtls_state_t) switch_rtp_dtls_state(switch_rtp_t *rtp_session, dtls_type_t type)
{
	dtls_state_t s = DS_OFF;

	if (!rtp_session) {
		return s;
	}

	switch_mutex_lock(rtp_session->ice_mutex);

	if (!rtp_session->dtls && !rtp_session->rtcp_dtls) {
		s = DS_OFF;
		goto done;
	}

	if ((type == DTLS_TYPE_RTP) && rtp_session->dtls) {
		s = rtp_session->dtls->state;
		goto done;
	}

	if ((type == DTLS_TYPE_RTCP) && rtp_session->rtcp_dtls) {
		s = rtp_session->rtcp_dtls->state;
	}

 done:

	switch_mutex_unlock(rtp_session->ice_mutex);

	return s;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_del_dtls(switch_rtp_t *rtp_session, dtls_type_t type)
{
	switch_status_t status = SWITCH_STATUS_SUCCESS;

	if (!rtp_session) {
		return SWITCH_STATUS_FALSE;
	}

	switch_mutex_lock(rtp_session->ice_mutex);

	if (!rtp_session->dtls && !rtp_session->rtcp_dtls) {
		switch_goto_status(SWITCH_STATUS_FALSE, done);
	}

	if ((type & DTLS_TYPE_RTP)) {
		if (rtp_session->dtls && rtp_session->dtls == rtp_session->rtcp_dtls) {
			rtp_session->rtcp_dtls = NULL;
		}

		if (rtp_session->dtls) {
			rtp_session->dtls_destroy_count++;
			free_dtls(&rtp_session->dtls);
		}

		if (rtp_session->jb) {
			switch_jb_reset(rtp_session->jb);
		}

		if (rtp_session->vb) {
			switch_jb_reset(rtp_session->vb);
		}

		if (rtp_session->vbw) {
			switch_jb_reset(rtp_session->vbw);
		}

	}

	if ((type & DTLS_TYPE_RTCP) && rtp_session->rtcp_dtls) {
		rtp_session->dtls_destroy_count++;
		free_dtls(&rtp_session->rtcp_dtls);
	}


#ifdef ENABLE_SRTP
	if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND]) {
		int x;

		rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND] = 0;

		for(x = 0; x < 2; x++) {
			if (rtp_session->send_ctx[x]) {
				srtp_dealloc(rtp_session->send_ctx[x]);
				rtp_session->send_ctx[x] = NULL;
			}
		}
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV]) {
		int x;

		rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV] = 0;

		for (x = 0; x < 2; x++) {
			if (rtp_session->recv_ctx[x]) {
				srtp_dealloc(rtp_session->recv_ctx[x]);
				rtp_session->recv_ctx[x] = NULL;
			}
		}
	}
#endif

 done:

	switch_mutex_unlock(rtp_session->ice_mutex);

	return status;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_add_dtls(switch_rtp_t *rtp_session, dtls_fingerprint_t *local_fp, dtls_fingerprint_t *remote_fp, dtls_type_t type, uint8_t want_DTLSv1_2)
{
	switch_dtls_t *dtls;
	const char *var;
	int ret;
	const char *kind = "";
	unsigned long ssl_method_error = 0;
	unsigned long ssl_ctx_error = 0;
	const SSL_METHOD *ssl_method;
	SSL_CTX *ssl_ctx;
#if OPENSSL_VERSION_NUMBER < 0x30000000
	BIO *bio;
	DH *dh;
#endif
	switch_status_t status = SWITCH_STATUS_SUCCESS;
#ifndef OPENSSL_NO_EC
#if OPENSSL_VERSION_NUMBER < 0x10002000L
	EC_KEY* ecdh;
#endif
#endif

#ifndef HAVE_OPENSSL_DTLS_SRTP
	return SWITCH_STATUS_FALSE;
#endif

	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	switch_mutex_lock(rtp_session->ice_mutex);

	if (!((type & DTLS_TYPE_RTP) || (type & DTLS_TYPE_RTCP)) || !((type & DTLS_TYPE_CLIENT) || (type & DTLS_TYPE_SERVER))) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_CRIT, "INVALID TYPE!\n");
	}

	switch_rtp_del_dtls(rtp_session, type);

	/* Reset dtls_handshake flag when starting new DTLS handshake to allow ICE auto-adjust */
	rtp_session->ice.dtls_handshake = 0;

	if ((type & DTLS_TYPE_RTP) && (type & DTLS_TYPE_RTCP)) {
		kind = "RTP/RTCP";
	} else if ((type & DTLS_TYPE_RTP)) {
		kind = "RTP";
	} else {
		kind = "RTCP";
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO,
					  "Activate %s %s DTLS %s\n", kind, rtp_type(rtp_session), (type & DTLS_TYPE_SERVER) ? "server" : "client");

	if (((type & DTLS_TYPE_RTP) && rtp_session->dtls) || ((type & DTLS_TYPE_RTCP) && rtp_session->rtcp_dtls)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "DTLS ALREADY INIT\n");
		switch_goto_status(SWITCH_STATUS_FALSE, done);
	}

	dtls = switch_core_alloc(rtp_session->pool, sizeof(*dtls));
	dtls->handshake_peer_addr = NULL;
	dtls->handshake_peer_set = 0;
	dtls->association_started_us = switch_micro_time_now();
	dtls->setup_timeout_ms = 30000;

	dtls->pem = switch_core_sprintf(rtp_session->pool, "%s%s%s.pem", SWITCH_GLOBAL_dirs.certs_dir, SWITCH_PATH_SEPARATOR, DTLS_SRTP_FNAME);

	if (switch_file_exists(dtls->pem, rtp_session->pool) == SWITCH_STATUS_SUCCESS) {
		dtls->pvt = dtls->rsa = dtls->pem;
	} else {
		dtls->pvt = switch_core_sprintf(rtp_session->pool, "%s%s%s.key", SWITCH_GLOBAL_dirs.certs_dir, SWITCH_PATH_SEPARATOR, DTLS_SRTP_FNAME);
		dtls->rsa = switch_core_sprintf(rtp_session->pool, "%s%s%s.crt", SWITCH_GLOBAL_dirs.certs_dir, SWITCH_PATH_SEPARATOR, DTLS_SRTP_FNAME);
	}

	dtls->ca = switch_core_sprintf(rtp_session->pool, "%s%sca-bundle.crt", SWITCH_GLOBAL_dirs.certs_dir, SWITCH_PATH_SEPARATOR);

#if OPENSSL_VERSION_NUMBER >= 0x10100000
	ssl_method = (type & DTLS_TYPE_SERVER) ? DTLS_server_method() : DTLS_client_method();
#else
    #ifdef HAVE_OPENSSL_DTLSv1_2_method
		ssl_method = (type & DTLS_TYPE_SERVER) ? (want_DTLSv1_2 ? DTLSv1_2_server_method() : DTLSv1_server_method()) : (want_DTLSv1_2 ? DTLSv1_2_client_method() : DTLSv1_client_method());
	#else
		ssl_method = (type & DTLS_TYPE_SERVER) ? DTLSv1_server_method() : DTLSv1_client_method();
    #endif // HAVE_OPENSSL_DTLSv1_2_method
#endif

	if (!ssl_method) {
		ssl_method_error = ERR_peek_error();
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s ssl_method is NULL [%lu]\n", rtp_type(rtp_session), ssl_method_error);
	}

	dtls->ssl_ctx = ssl_ctx = SSL_CTX_new(ssl_method);

	if (!ssl_ctx) {
		ssl_ctx_error = ERR_peek_error();
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s SSL_CTX_new failed [%lu]\n", rtp_type(rtp_session), ssl_ctx_error);
		switch_channel_hangup(switch_core_session_get_channel(rtp_session->session), SWITCH_CAUSE_NORMAL_TEMPORARY_FAILURE);
		switch_goto_status(SWITCH_STATUS_FALSE, done);
	}

	switch_assert(dtls->ssl_ctx);

#if OPENSSL_VERSION_NUMBER < 0x30000000
	bio = BIO_new_file(dtls->pem, "r");
	dh = PEM_read_bio_DHparams(bio, NULL, NULL, NULL);
	BIO_free(bio);
	if (dh) {
		SSL_CTX_set_tmp_dh(dtls->ssl_ctx, dh);
		DH_free(dh);
	}
#else
	if(!SSL_CTX_set_dh_auto(dtls->ssl_ctx, 1)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Failed enable auto DH!\n");
	}
#endif
	SSL_CTX_set_mode(dtls->ssl_ctx, SSL_MODE_AUTO_RETRY);

	//SSL_CTX_set_verify(dtls->ssl_ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
	SSL_CTX_set_verify(dtls->ssl_ctx, SSL_VERIFY_NONE, NULL);

	//SSL_CTX_set_cipher_list(dtls->ssl_ctx, "ECDH:!RC4:!SSLv3:RSA_WITH_AES_128_CBC_SHA");
	//SSL_CTX_set_cipher_list(dtls->ssl_ctx, "ECDHE-RSA-AES256-GCM-SHA384");
	SSL_CTX_set_cipher_list(dtls->ssl_ctx, "ALL:!ADH:!LOW:!EXP:!MD5:@STRENGTH");
	//SSL_CTX_set_cipher_list(dtls->ssl_ctx, "SUITEB128");
	SSL_CTX_set_read_ahead(dtls->ssl_ctx, 1);
#ifdef HAVE_OPENSSL_DTLS_SRTP
	//SSL_CTX_set_tlsext_use_srtp(dtls->ssl_ctx, "SRTP_AES128_CM_SHA1_80:SRTP_AES128_CM_SHA1_32");
	SSL_CTX_set_tlsext_use_srtp(dtls->ssl_ctx, "SRTP_AES128_CM_SHA1_80");
#endif

	dtls->type = type;
	dtls->read_bio = BIO_new(BIO_s_mem());
	switch_assert(dtls->read_bio);

	dtls->write_bio = BIO_new(BIO_s_mem());
	switch_assert(dtls->write_bio);

	BIO_set_mem_eof_return(dtls->read_bio, -1);
	BIO_set_mem_eof_return(dtls->write_bio, -1);

	if ((ret=SSL_CTX_use_certificate_file(dtls->ssl_ctx, dtls->rsa, SSL_FILETYPE_PEM)) != 1) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s DTLS cert err [%d]\n", rtp_type(rtp_session), SSL_get_error(dtls->ssl, ret));
		switch_goto_status(SWITCH_STATUS_FALSE, done);
	}

	if ((ret=SSL_CTX_use_PrivateKey_file(dtls->ssl_ctx, dtls->pvt, SSL_FILETYPE_PEM)) != 1) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s DTLS key err [%d]\n", rtp_type(rtp_session), SSL_get_error(dtls->ssl, ret));
		switch_goto_status(SWITCH_STATUS_FALSE, done);
	}

	if (SSL_CTX_check_private_key(dtls->ssl_ctx) == 0) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s DTLS check key failed\n", rtp_type(rtp_session));
		switch_goto_status(SWITCH_STATUS_FALSE, done);
	}

	if (!zstr(dtls->ca) && switch_file_exists(dtls->ca, rtp_session->pool) == SWITCH_STATUS_SUCCESS
		&& (ret = SSL_CTX_load_verify_locations(dtls->ssl_ctx, dtls->ca, NULL)) != 1) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "%s DTLS check chain cert failed [%d]\n",
						  rtp_type(rtp_session) ,
						  SSL_get_error(dtls->ssl, ret));
		switch_goto_status(SWITCH_STATUS_FALSE, done);
	}

	dtls->ssl = SSL_new(dtls->ssl_ctx);

#if OPENSSL_VERSION_NUMBER < 0x10100000L
	dtls->filter_bio = BIO_new(BIO_dtls_filter());
#else
	switch_assert(dtls_bio_filter_methods);
	dtls->filter_bio = BIO_new(dtls_bio_filter_methods);
#endif

	switch_assert(dtls->filter_bio);

	BIO_push(dtls->filter_bio, dtls->write_bio);

	SSL_set_bio(dtls->ssl, dtls->read_bio, dtls->filter_bio);

	SSL_set_mode(dtls->ssl, SSL_MODE_AUTO_RETRY);
	SSL_set_read_ahead(dtls->ssl, 1);


	//SSL_set_verify(dtls->ssl, (SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT), cb_verify_peer);

#ifndef OPENSSL_NO_EC
#if OPENSSL_VERSION_NUMBER < 0x10002000L
	ecdh = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
	if (!ecdh) {
		switch_goto_status(SWITCH_STATUS_FALSE, done);
	}
	SSL_set_options(dtls->ssl, SSL_OP_SINGLE_ECDH_USE);
	SSL_set_tmp_ecdh(dtls->ssl, ecdh);
	EC_KEY_free(ecdh);
#elif OPENSSL_VERSION_NUMBER < 0x10100000L
	SSL_set_ecdh_auto(dtls->ssl, 1);
	SSL_set_options(dtls->ssl, SSL_OP_SINGLE_ECDH_USE);
#endif
#endif

	SSL_set_verify(dtls->ssl, SSL_VERIFY_NONE, NULL);
	SSL_set_app_data(dtls->ssl, dtls);

	dtls->local_fp = local_fp;
	dtls->remote_fp = remote_fp;
	dtls->rtp_session = rtp_session;
	dtls->mtu = 1200;

	if (rtp_session->session) {
		switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
		int setup_timeout_ms = 0;

		if ((var = switch_channel_get_variable(channel, "media_dtls_setup_timeout"))) {
			setup_timeout_ms = atoi(var);
			if (setup_timeout_ms > 0) {
				dtls->setup_timeout_ms = (uint32_t)setup_timeout_ms;
			}
		}
		if ((var = switch_channel_get_variable(channel, "rtp_dtls_mtu"))) {
			int mtu = atoi(var);

			if (mtu > 0 && mtu < MAX_DTLS_MTU) {
				dtls->mtu = mtu;
			}

		}
	}
	
	BIO_ctrl(dtls->filter_bio, BIO_CTRL_DGRAM_SET_MTU, dtls->mtu, NULL);

	if ((type & DTLS_TYPE_RTP)) {
		rtp_session->dtls = dtls;
		dtls->sock_output = rtp_session->sock_output;
		dtls->remote_addr = rtp_session->remote_addr;
	}

	if ((type & DTLS_TYPE_RTCP)) {
		rtp_session->rtcp_dtls = dtls;
		if (!(type & DTLS_TYPE_RTP)) {
			dtls->sock_output = rtp_session->rtcp_sock_output;
			dtls->remote_addr = rtp_session->rtcp_remote_addr;
		}
	}

	if ((type & DTLS_TYPE_SERVER)) {
		SSL_set_accept_state(dtls->ssl);
	} else {
		SSL_set_connect_state(dtls->ssl);
	}

	dtls_set_state(dtls, DS_HANDSHAKE);

	rtp_session->flags[SWITCH_RTP_FLAG_VIDEO_BREAK] = 1;
	switch_rtp_break(rtp_session);

 done:

	switch_mutex_unlock(rtp_session->ice_mutex);

	return status;

}

SWITCH_DECLARE(void) switch_rtp_set_rtcp_probe(switch_rtp_t * rtp_session, rtcp_probe_func probe)
{
	rtp_session->rtcp_probe = probe;
}

SWITCH_DECLARE(rtcp_probe_func) switch_rtp_get_rtcp_probe(switch_rtp_t * rtp_session)
{
	return rtp_session->rtcp_probe;
}

SWITCH_DECLARE(void) switch_rtp_set_create_probe(rtp_create_probe_func probe)
{
	create_probe = probe;
}

SWITCH_DECLARE(switch_core_session_t*) switch_rtp_get_session(switch_rtp_t * rtp_session)
{
	return rtp_session->session;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_add_crypto_key(switch_rtp_t *rtp_session, switch_rtp_crypto_direction_t direction, uint32_t index, switch_secure_settings_t *ssec)
{
#ifndef ENABLE_SRTP
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_CRIT, "SRTP NOT SUPPORTED IN THIS BUILD!\n");
	return SWITCH_STATUS_FALSE;
#else
	switch_rtp_crypto_key_t *crypto_key;
	srtp_policy_t *policy;
	srtp_err_status_t stat;
	switch_status_t status = SWITCH_STATUS_SUCCESS;

	switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
	switch_event_t *fsevent = NULL;
	int idx = 0;
	const char *var;
	unsigned char b64_key[512] = "";
	
	unsigned char	*keysalt = NULL;
	switch_size_t	keysalt_len = 0;
	
	switch_crypto_key_material_t	*key_material = NULL;
	unsigned long					*key_material_n = NULL;
	srtp_master_key_t		**mkis = NULL;
	srtp_master_key_t		*mki = NULL;
	int mki_idx = 0;
	int prev_recv_mki = rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV_MKI] ? 1 : 0;
	int prev_send_mki = rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_MKI] ? 1 : 0;

	keysalt_len = switch_core_media_crypto_keysalt_len(ssec->crypto_type);

	if (direction >= SWITCH_RTP_CRYPTO_MAX || keysalt_len > SWITCH_RTP_MAX_CRYPTO_LEN) {
		return SWITCH_STATUS_FALSE;
	}

	if (direction == SWITCH_RTP_CRYPTO_RECV_RTCP) {
		direction = SWITCH_RTP_CRYPTO_RECV;
		rtp_session->srtp_idx_rtcp = idx = 1;
	} else if (direction == SWITCH_RTP_CRYPTO_SEND_RTCP) {
		direction = SWITCH_RTP_CRYPTO_SEND;
		rtp_session->srtp_idx_rtcp = idx = 1;
	}

	if (direction == SWITCH_RTP_CRYPTO_RECV) {
		policy = &rtp_session->recv_policy[idx];
		keysalt = ssec->remote_raw_key;
		key_material = ssec->remote_key_material_next;
		key_material_n = &ssec->remote_key_material_n;
	} else {
		policy = &rtp_session->send_policy[idx];
		keysalt = ssec->local_raw_key;
		key_material = ssec->local_key_material_next;
		key_material_n = &ssec->local_key_material_n;
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "CRYPTO: Adding crypto (idx=%u, direction=%s)\n", index, direction == SWITCH_RTP_CRYPTO_SEND ? "SEND" : "RECV");

	switch_b64_encode(keysalt, keysalt_len, b64_key, sizeof(b64_key));

	if (switch_true(switch_core_get_variable("rtp_retain_crypto_keys"))) {

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "CRYPTO: Retaining crypto due to rtp_retain_crypto_keys is set\n");

		switch(direction) {
			case SWITCH_RTP_CRYPTO_SEND:
				switch_channel_set_variable(channel, "srtp_local_crypto_key", (const char *)b64_key);
				break;
			case SWITCH_RTP_CRYPTO_RECV:
				switch_channel_set_variable(channel, "srtp_remote_crypto_key", (const char *)b64_key);
				break;
			default:
				break;
		}

		if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
			switch(direction) {
			case SWITCH_RTP_CRYPTO_SEND:
				switch_channel_set_variable(channel, "srtp_local_video_crypto_key", (const char *)b64_key);
				break;
			case SWITCH_RTP_CRYPTO_RECV:
				switch_channel_set_variable(channel, "srtp_remote_video_crypto_key", (const char *)b64_key);
				break;
			default:
				break;
			}

		} else {
			switch(direction) {
			case SWITCH_RTP_CRYPTO_SEND:
				switch_channel_set_variable(channel, "srtp_local_audio_crypto_key", (const char *)b64_key);
				break;
			case SWITCH_RTP_CRYPTO_RECV:
				switch_channel_set_variable(channel, "srtp_remote_audio_crypto_key", (const char *)b64_key);
				break;
			default:
				break;
			}
		}
	}

	crypto_key = switch_core_alloc(rtp_session->pool, sizeof(*crypto_key));

	crypto_key->type = ssec->crypto_type;
	crypto_key->index = index;
	crypto_key->keylen = keysalt_len;
	memcpy(crypto_key->keysalt, keysalt, keysalt_len);
	crypto_key->next = rtp_session->crypto_keys[direction];
	rtp_session->crypto_keys[direction] = crypto_key;

	memset(policy, 0, sizeof(*policy));

	/* many devices can't handle gaps in SRTP streams */
	if (!((var = switch_channel_get_variable(channel, "srtp_allow_idle_gaps"))
		  && switch_true(var))
		&& (!(var = switch_channel_get_variable(channel, "send_silence_when_idle"))
			|| !(atoi(var)))) {
		switch_channel_set_variable(channel, "send_silence_when_idle", "-1");
	}

	switch (crypto_key->type) {
	case AES_CM_128_HMAC_SHA1_80:
		srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy->rtp);
		srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy->rtcp);

		if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_OUTBOUND) {
			switch_channel_set_variable(channel, "rtp_has_crypto", "AES_CM_128_HMAC_SHA1_80");
		}
		break;
	case AES_CM_128_HMAC_SHA1_32:
		srtp_crypto_policy_set_aes_cm_128_hmac_sha1_32(&policy->rtp);
		srtp_crypto_policy_set_aes_cm_128_hmac_sha1_32(&policy->rtcp);


		if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_OUTBOUND) {
			switch_channel_set_variable(channel, "rtp_has_crypto", "AES_CM_128_HMAC_SHA1_32");
		}
		break;

	case AEAD_AES_256_GCM_8:
		srtp_crypto_policy_set_aes_gcm_256_8_auth(&policy->rtp);
		srtp_crypto_policy_set_aes_gcm_256_8_auth(&policy->rtcp);

		if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_OUTBOUND) {
			switch_channel_set_variable(channel, "rtp_has_crypto", "AEAD_AES_256_GCM_8");
		}
		break;

	case AEAD_AES_256_GCM:
		srtp_crypto_policy_set_aes_gcm_256_16_auth(&policy->rtp);
		srtp_crypto_policy_set_aes_gcm_256_16_auth(&policy->rtcp);

		if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_OUTBOUND) {
			switch_channel_set_variable(channel, "rtp_has_crypto", "AEAD_AES_256_GCM");
		}
		break;

	case AEAD_AES_128_GCM_8:
		srtp_crypto_policy_set_aes_gcm_128_8_auth(&policy->rtp);
		srtp_crypto_policy_set_aes_gcm_128_8_auth(&policy->rtcp);

		if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_OUTBOUND) {
			switch_channel_set_variable(channel, "rtp_has_crypto", "AEAD_AES_128_GCM_8");
		}
		break;

	case AEAD_AES_128_GCM:
		srtp_crypto_policy_set_aes_gcm_128_16_auth(&policy->rtp);
		srtp_crypto_policy_set_aes_gcm_128_16_auth(&policy->rtcp);

		if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_OUTBOUND) {
			switch_channel_set_variable(channel, "rtp_has_crypto", "AEAD_AES_128_GCM");
		}
		break;

	case AES_CM_256_HMAC_SHA1_80:
		srtp_crypto_policy_set_aes_cm_256_hmac_sha1_80(&policy->rtp);
		srtp_crypto_policy_set_aes_cm_256_hmac_sha1_80(&policy->rtcp);
		if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_OUTBOUND) {
			switch_channel_set_variable(channel, "rtp_has_crypto", "AES_CM_256_HMAC_SHA1_80");
		}
		break;
	case AES_CM_256_HMAC_SHA1_32:
		srtp_crypto_policy_set_aes_cm_256_hmac_sha1_32(&policy->rtp);
		srtp_crypto_policy_set_aes_cm_256_hmac_sha1_32(&policy->rtcp);
		if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_OUTBOUND) {
			switch_channel_set_variable(channel, "rtp_has_crypto", "AES_CM_256_HMAC_SHA1_32");
		}
		break;
	case AES_CM_192_HMAC_SHA1_80:
		srtp_crypto_policy_set_aes_cm_192_hmac_sha1_80(&policy->rtp);
		srtp_crypto_policy_set_aes_cm_192_hmac_sha1_80(&policy->rtcp);
		if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_OUTBOUND) {
			switch_channel_set_variable(channel, "rtp_has_crypto", "AES_CM_192_HMAC_SHA1_80");
		}
		break;
	case AES_CM_192_HMAC_SHA1_32:
		srtp_crypto_policy_set_aes_cm_192_hmac_sha1_32(&policy->rtp);
		srtp_crypto_policy_set_aes_cm_192_hmac_sha1_32(&policy->rtcp);
		if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_OUTBOUND) {
			switch_channel_set_variable(channel, "rtp_has_crypto", "AES_CM_192_HMAC_SHA1_32");
		}
		break;
	case AES_CM_128_NULL_AUTH:
		srtp_crypto_policy_set_aes_cm_128_null_auth(&policy->rtp);
		srtp_crypto_policy_set_aes_cm_128_null_auth(&policy->rtcp);

		if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_OUTBOUND) {
			switch_channel_set_variable(channel, "rtp_has_crypto", "AES_CM_128_NULL_AUTH");
		}
		break;
	default:
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Missing crypto type!\n");
		break;
	}

	/* Setup the policy with MKI if they are used. Number of key materials must be positive to use MKI. */
	if (key_material && (*key_material_n > 0)) {

		if (direction == SWITCH_RTP_CRYPTO_RECV) {
			rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV_MKI] = 1;	/* tell the rest of the environment MKI is used */
		} else {
			rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_MKI] = 1;	/* tell the rest of the environment MKI is used */
		}

		/* key must be NULL for libsrtp to work correctly with MKI. */
		policy->key = NULL;

		/* Allocate array for MKIs. */
		mkis = switch_core_alloc(rtp_session->pool, *key_material_n * sizeof(srtp_master_key_t*));
		if (!mkis) {
			return SWITCH_STATUS_FALSE;
		}

		/* Build array of MKIs. */
		mki_idx = 0;

		while (key_material && (mki_idx < *key_material_n)) {

			if (key_material->mki_size < 1) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "MKI bad key size at MKI %d\n", mki_idx);
				return SWITCH_STATUS_FALSE;
			}

			mki = switch_core_alloc(rtp_session->pool, sizeof(srtp_master_key_t));
			if (!mki) {
				return SWITCH_STATUS_FALSE;
			}

			/* Setup MKI. */
			mki->mki_id = switch_core_alloc(rtp_session->pool, sizeof(key_material->mki_size));
			if (!mki->mki_id) {
				return SWITCH_STATUS_FALSE;
			}

			mki->key = switch_core_alloc(rtp_session->pool, keysalt_len);
			if (!mki->key) {
				return SWITCH_STATUS_FALSE;
			}

			memcpy(mki->mki_id, &key_material->mki_id, key_material->mki_size);
			mki->mki_size = key_material->mki_size;
			memcpy(mki->key, key_material->raw_key, keysalt_len);

			mkis[mki_idx] = mki;

			key_material = key_material->next;
			++mki_idx;
		}

		/* And pass the array of MKIs to libsrtp. */
		policy->keys = mkis;
		policy->num_master_keys = mki_idx;

	} else {
		policy->key = (uint8_t *) crypto_key->keysalt;
		rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV_MKI] = 0;
	}

	policy->next = NULL;

	policy->window_size = 1024;
	policy->allow_repeat_tx = 1;

	//policy->rtp.sec_serv = sec_serv_conf_and_auth;
	//policy->rtcp.sec_serv = sec_serv_conf_and_auth;

	switch (direction) {
	case SWITCH_RTP_CRYPTO_RECV:
		policy->ssrc.type = ssrc_any_inbound;

		if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV] && idx == 0 && rtp_session->recv_ctx[idx]) {
			/* Check if crypto suite and key material have actually changed - if not, preserve SRTP session state (ROC, replay window) */
			switch_rtp_crypto_key_t *prev_key = crypto_key->next;
			int key_changed = 1;
			int mki_changed = 0;
			int new_mki_used = rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV_MKI] ? 1 : 0;

			if (prev_recv_mki != new_mki_used) {
				mki_changed = 1;
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO,
								  "CRYPTO: RECV MKI usage changed (was=%d, now=%d) - resetting SRTP context\n",
								  prev_recv_mki, new_mki_used);
			}

			if (!mki_changed && prev_key && prev_key->type == crypto_key->type &&
			    prev_key->keylen == keysalt_len &&
			    memcmp(prev_key->keysalt, crypto_key->keysalt, keysalt_len) == 0) {
				key_changed = 0;
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO,
								  "CRYPTO: RECV key unchanged (tag=%u->%u, type=%d, suite same, key same, mki=%d->%d) - preserving SRTP session state\n",
								  prev_key->index, index, crypto_key->type, prev_recv_mki, new_mki_used);
			}

			if (key_changed || mki_changed) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO,
								  "CRYPTO: RECV key changed (tag=%u->%u, type=%d->%d, mki_changed=%d) - resetting SRTP context\n",
								  prev_key ? prev_key->index : 0, index,
								  prev_key ? prev_key->type : 0, crypto_key->type, mki_changed);
				rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV_RESET] = 1;
			}
		} else {
			if ((stat = srtp_create(&rtp_session->recv_ctx[idx], policy)) || !rtp_session->recv_ctx[idx]) {
				status = SWITCH_STATUS_FALSE;
			}

			if (status == SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO, "Activating %s Secure %s RECV%s\n",
								  rtp_type(rtp_session), idx ? "RTCP" : "RTP", rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV_MKI] ? " (with MKI)" : "");
				rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV] = 1;
			} else {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Error allocating srtp [%d]\n", stat);
				return status;
			}
		}
		break;
	case SWITCH_RTP_CRYPTO_SEND:
		policy->ssrc.type = ssrc_any_outbound;
		//policy->ssrc.type = ssrc_specific;
		//policy->ssrc.value = rtp_session->ssrc;

		if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND] && idx == 0 && rtp_session->send_ctx[idx]) {
			/* Check if crypto suite and key material have actually changed - if not, preserve SRTP session state */
			switch_rtp_crypto_key_t *prev_key = crypto_key->next;
			int key_changed = 1;
			int mki_changed = 0;
			int new_mki_used = rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_MKI] ? 1 : 0;

			if (prev_send_mki != new_mki_used) {
				mki_changed = 1;
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO,
								  "CRYPTO: SEND MKI usage changed (was=%d, now=%d) - resetting SRTP context\n",
								  prev_send_mki, new_mki_used);
			}

			if (!mki_changed && prev_key && prev_key->type == crypto_key->type &&
			    prev_key->keylen == keysalt_len &&
			    memcmp(prev_key->keysalt, crypto_key->keysalt, keysalt_len) == 0) {
				key_changed = 0;
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO,
								  "CRYPTO: SEND key unchanged (tag=%u->%u, type=%d, suite same, key same, mki=%d->%d) - preserving SRTP session state\n",
								  prev_key->index, index, crypto_key->type, prev_send_mki, new_mki_used);
			}

			if (key_changed || mki_changed) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO,
								  "CRYPTO: SEND key changed (tag=%u->%u, type=%d->%d, mki_changed=%d) - resetting SRTP context\n",
								  prev_key ? prev_key->index : 0, index,
								  prev_key ? prev_key->type : 0, crypto_key->type, mki_changed);
				rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_RESET] = 1;
			}
		} else {
			if ((stat = srtp_create(&rtp_session->send_ctx[idx], policy)) || !rtp_session->send_ctx[idx]) {
				status = SWITCH_STATUS_FALSE;
			}

			if (status == SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO, "Activating %s Secure %s SEND%s\n",
								  rtp_type(rtp_session), idx ? "RTCP" : "RTP", rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_MKI] ? " (with MKI)" : "");
				rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND] = 1;
			} else {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Error allocating SRTP [%d]\n", stat);
				return status;
			}
		}

		break;
	default:
		abort();
		break;
	}

	if (switch_event_create(&fsevent, SWITCH_EVENT_CALL_SECURE) == SWITCH_STATUS_SUCCESS) {
		if (rtp_session->dtls) {
			switch_event_add_header(fsevent, SWITCH_STACK_BOTTOM, "secure_type", "srtp:dtls:AES_CM_128_HMAC_SHA1_80");
			switch_channel_set_variable(channel, "rtp_has_crypto", "srtp:dtls:AES_CM_128_HMAC_SHA1_80");
		} else {
			switch_event_add_header(fsevent, SWITCH_STACK_BOTTOM, "secure_type", "srtp:sdes:%s", switch_channel_get_variable(channel, "rtp_has_crypto"));
		}
		switch_event_add_header_string(fsevent, SWITCH_STACK_BOTTOM, "caller-unique-id", switch_channel_get_uuid(channel));
		switch_event_fire(&fsevent);
	}


	return SWITCH_STATUS_SUCCESS;
#endif
}

SWITCH_DECLARE(switch_status_t) switch_rtp_set_interval(switch_rtp_t *rtp_session, uint32_t ms_per_packet, uint32_t samples_per_interval)
{
	rtp_session->ms_per_packet = ms_per_packet;
	rtp_session->samples_per_interval = rtp_session->conf_samples_per_interval = samples_per_interval;
	rtp_session->missed_count = 0;
	rtp_session->samples_per_second =
		(uint32_t) ((double) (1000.0f / (double) (rtp_session->ms_per_packet / 
		(switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_USE_MILLISECONDS_PER_PACKET) ? 1:1000)))) * 
		(double) rtp_session->samples_per_interval;

	rtp_session->one_second = (rtp_session->samples_per_second / rtp_session->samples_per_interval);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_change_interval(switch_rtp_t *rtp_session, uint32_t ms_per_packet, uint32_t samples_per_interval)
{
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	int change_timer = 0;

	if (rtp_session->ms_per_packet != ms_per_packet || rtp_session->samples_per_interval != samples_per_interval) {
		change_timer = 1;
	}

	switch_rtp_set_interval(rtp_session, ms_per_packet, samples_per_interval);
	/* Callers pass microseconds here, whatever unit the session was created with. */
	rtp_session->inject_dos.ptime_us = ms_per_packet;

	if (change_timer && rtp_session->timer_name) {
		READ_INC(rtp_session);
		WRITE_INC(rtp_session);

		if (rtp_session->timer.timer_interface) {
			switch_core_timer_destroy(&rtp_session->timer);
		}

		if (rtp_session->write_timer.timer_interface) {
			switch_core_timer_destroy(&rtp_session->write_timer);
		}

		if ((status = switch_core_timer_init(&rtp_session->timer,
											 rtp_session->timer_name, ms_per_packet / 1000,
											 samples_per_interval, rtp_session->pool)) == SWITCH_STATUS_SUCCESS) {

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
							  "RE-Starting timer [%s] %d bytes per %dms\n", rtp_session->timer_name, samples_per_interval, ms_per_packet / 1000);
			switch_core_timer_init(&rtp_session->write_timer, rtp_session->timer_name, (ms_per_packet / 1000), samples_per_interval, rtp_session->pool);
		} else {

			memset(&rtp_session->timer, 0, sizeof(rtp_session->timer));
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
							  "Problem RE-Starting timer [%s] %d bytes per %dms\n", rtp_session->timer_name, samples_per_interval, ms_per_packet / 1000);
		}

		/* The new timer's samplecount restarts near zero, so any DTMF delay floor
		   armed against the old timer's epoch would hold digits for the rest of the leg. */
		if (rtp_session->next_write_samplecount || rtp_session->max_next_write_samplecount) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
							  "Timer re-created, clearing pending DTMF delay floor (%u/%u)\n",
							  rtp_session->next_write_samplecount, rtp_session->max_next_write_samplecount);
			rtp_session->next_write_samplecount = 0;
			rtp_session->max_next_write_samplecount = 0;
		}

		WRITE_DEC(rtp_session);
		READ_DEC(rtp_session);
	}

	return status;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_set_ssrc(switch_rtp_t *rtp_session, uint32_t ssrc)
{
	rtp_session->ssrc = ssrc;
	rtp_session->send_msg.header.ssrc = htonl(rtp_session->ssrc);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_set_remote_ssrc(switch_rtp_t *rtp_session, uint32_t ssrc)
{
	if (!rtp_session) return SWITCH_STATUS_FALSE;
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Assign remote ssrc (current: %u, new: %u)\n", rtp_session->remote_ssrc, ssrc);
	rtp_session->remote_ssrc = ssrc;
	rtp_session->flags[SWITCH_RTP_FLAG_DETECT_SSRC] = 0;
	return SWITCH_STATUS_SUCCESS;
}

static inline const char *rtp_channel_var_dup(switch_channel_t *ch, const char *name)
{
	return ch ? switch_channel_get_variable_dup(ch, name, SWITCH_TRUE, -1) : NULL;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_create(switch_rtp_t **new_rtp_session,
												  switch_payload_t payload,
												  uint32_t samples_per_interval,
												  uint32_t ms_per_pkt,
												  switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID], char *timer_name, const char **err, switch_memory_pool_t *pool, uint32_t poll_timeout_s)
{
	switch_rtp_t *rtp_session = NULL;
	switch_core_session_t *session = switch_core_memory_pool_get_data(pool, "__session");
	uint32_t ms_per_packet = ms_per_pkt;
	uint32_t us_per_packet = 1000 * ms_per_packet;
	switch_channel_t *channel = session ? switch_core_session_get_channel(session) : NULL;

	*new_rtp_session = NULL;

	if (samples_per_interval > SWITCH_RTP_MAX_BUF_LEN) {
		*err = "Packet Size Too Large!";
		return SWITCH_STATUS_FALSE;
	}

	if (!(rtp_session = switch_core_alloc(pool, sizeof(*rtp_session)))) {
		*err = "Memory Error!";
		return SWITCH_STATUS_MEMERR;
	}

	rtp_session->pool = pool;
	rtp_session->te = INVALID_PT;
	rtp_session->recv_te = INVALID_PT;
	rtp_session->cng_pt = INVALID_PT;
	rtp_session->bundle_audio_pt = INVALID_PT;  /* until BUNDLE setup captures the local audio PT */
	rtp_session->session = session;
	rtp_session->rtcp_probe = 0;
	rtp_session->ignore_rtp_during_dtmf_timeout = SWITCH_RTP_DEFAULT_IGNORE_DTMF_TIMEOUT_MS;

	switch_mutex_init(&rtp_session->flag_mutex, SWITCH_MUTEX_NESTED, pool);
	switch_mutex_init(&rtp_session->read_mutex, SWITCH_MUTEX_NESTED, pool);
	switch_mutex_init(&rtp_session->write_mutex, SWITCH_MUTEX_NESTED, pool);
	switch_mutex_init(&rtp_session->mid_mutex, SWITCH_MUTEX_NESTED, pool);
	switch_mutex_init(&rtp_session->bundle_video_frame_lock, SWITCH_MUTEX_NESTED, pool);
	switch_mutex_init(&rtp_session->ice_mutex, SWITCH_MUTEX_NESTED, pool);
	/* Pool-scoped: shared with every rtp_session on this pool, not per-session. */
	rtp_session->sock_mutex = rtp_get_pool_sock_mutex(pool);
	switch_mutex_init(&rtp_session->dtmf_data.dtmf_mutex, SWITCH_MUTEX_NESTED, pool);
	switch_queue_create(&rtp_session->dtmf_data.dtmf_queue, 100, rtp_session->pool);
	switch_queue_create(&rtp_session->dtmf_data.dtmf_inqueue, 100, rtp_session->pool);

	switch_rtp_set_flags(rtp_session, flags);

	/* for from address on recvfrom calls */
	switch_sockaddr_create(&rtp_session->from_addr, pool);
	switch_sockaddr_create(&rtp_session->rtp_from_addr, pool);

	switch_sockaddr_create(&rtp_session->inject_dos.rtp.last_address, pool);
	switch_sockaddr_create(&rtp_session->inject_dos.rtcp.last_address, pool);
	switch_sockaddr_create(&rtp_session->inject_dos.dtls.last_address, pool);
	switch_sockaddr_create(&rtp_session->inject_dos.stun.last_address, pool);
	switch_sockaddr_create(&rtp_session->inject_dos.unknown.last_address, pool);

	rtp_session->inject_dos.rtp.name = "RTP";
	rtp_session->inject_dos.rtcp.name = "RTCP";
	rtp_session->inject_dos.dtls.name = "DTLS";
	rtp_session->inject_dos.stun.name = "STUN";
	rtp_session->inject_dos.unknown.name = "UNKNOWN";

	if (rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) {
		switch_sockaddr_create(&rtp_session->rtcp_from_addr, pool);
	}
	rtp_session->seq = switch_rtp_request_sequence();
	rtp_session->ssrc = (uint32_t) ((intptr_t) rtp_session + (uint32_t) switch_epoch_time_now(NULL));
#ifdef DEBUG_TS_ROLLOVER
	rtp_session->last_write_ts = TS_ROLLOVER_START;
#endif
	rtp_session->stats.inbound.R = 100.0;
	rtp_session->stats.inbound.mos = 4.5;
	rtp_session->stats.inbound.pp_R = 0;
	rtp_session->stats.inbound.pp_mos = 1;
	rtp_session->stats.inbound.cumulative_R = 0;
	rtp_session->stats.inbound.cumulative_mos = 1;
	rtp_session->stats.inbound.pp_packet_counter = 0;
	rtp_session->stats.inbound.pp_packet_lost = 0;
	rtp_session->stats.inbound.pp_lost_percentage = 0.0;
	rtp_session->send_msg.header.ssrc = htonl(rtp_session->ssrc);
	rtp_session->send_msg.header.ts = 0;
	rtp_session->send_msg.header.m = 0;
	rtp_session->send_msg.header.pt = (switch_payload_t) htonl(payload);
	rtp_session->send_msg.header.version = 2;
	rtp_session->send_msg.header.p = 0;
	rtp_session->send_msg.header.x = 0;
	rtp_session->send_msg.header.cc = 0;

	rtp_session->recv_msg.header.ssrc = 0;
	rtp_session->recv_msg.header.ts = 0;
	rtp_session->recv_msg.header.seq = 0;
	rtp_session->recv_msg.header.m = 0;
	rtp_session->recv_msg.header.pt = (switch_payload_t) htonl(payload);
	rtp_session->recv_msg.header.version = 2;
	rtp_session->recv_msg.header.p = 0;
	rtp_session->recv_msg.header.x = 0;
	rtp_session->recv_msg.header.cc = 0;

	rtp_session->last_recv_msg.header.ssrc = 0;
	rtp_session->last_recv_msg.header.ts = 0;
	rtp_session->last_recv_msg.header.seq = 0;
	rtp_session->last_recv_msg.header.m = 0;
	rtp_session->last_recv_msg.header.pt = (switch_payload_t) htonl(payload);
	rtp_session->last_recv_msg.header.version = 2;
	rtp_session->last_recv_msg.header.p = 0;
	rtp_session->last_recv_msg.header.x = 0;
	rtp_session->last_recv_msg.header.cc = 0;

	rtp_session->last_poll_status = SWITCH_STATUS_FALSE;

	rtp_session->payload = payload;
	rtp_session->rtcp_last_sent = switch_micro_time_now();

	/* If not using MILLISECONDS_PER_PACKET then ms_per_packet must be us per packet */
	
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "ms per packet is %ums, %uus\n", ms_per_packet, us_per_packet);

	if (!switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_USE_MILLISECONDS_PER_PACKET)) {
		ms_per_packet = ms_per_pkt / 1000;
		us_per_packet = ms_per_pkt;
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Nop, ms per packet is actually %ums, %uus\n", ms_per_packet, us_per_packet);
	}	

	switch_rtp_set_interval(rtp_session, ms_per_pkt, samples_per_interval);
	rtp_session->conf_samples_per_interval = samples_per_interval;
	rtp_session->inject_dos.ptime_us = us_per_packet;

	if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] && zstr(timer_name)) {
		timer_name = "soft";
	}

	if (!zstr(timer_name) && !strcasecmp(timer_name, "none")) {
		timer_name = NULL;
	}

	memset(&rtp_session->ts_normalised, 0, sizeof(rtp_session->ts_normalised));

	if (!zstr(timer_name)) {
		rtp_session->timer_name = switch_core_strdup(pool, timer_name);
		switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_USE_TIMER);
		switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_NOBLOCK);

		if (switch_core_timer_init(&rtp_session->timer, timer_name, ms_per_packet, samples_per_interval, pool) == SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
							  "Starting timer [%s] %d bytes per %dms\n", timer_name, samples_per_interval, ms_per_packet);
			switch_core_timer_init(&rtp_session->write_timer, timer_name, ms_per_packet, samples_per_interval, pool);
#ifdef DEBUG_TS_ROLLOVER
			rtp_session->timer.tick = TS_ROLLOVER_START / samples_per_interval;
#endif
		} else {
			memset(&rtp_session->timer, 0, sizeof(rtp_session->timer));
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
							  "Error Starting timer [%s] %d bytes per %dms, async RTP disabled\n", timer_name, samples_per_interval, ms_per_packet);
			switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_USE_TIMER);
		}
	} else {
		if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
			if (switch_core_timer_init(&rtp_session->timer, "soft", 1, 90, pool) == SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Starting video timer.\n");
			}

			//switch_jb_create(&rtp_session->vb, 3, 10, rtp_session->pool);
			//switch_jb_debug_level(rtp_session->vb, 10);

		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Not using a timer\n");
		}

		switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_USE_TIMER);
		switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_NOBLOCK);
	}


	/* The "__rtcp_audio_rtp_session" private pointer is published by
	 * switch_rtp_new once setup completes successfully. Doing it here
	 * would leave a dangling pointer in the channel if any subsequent
	 * step in switch_rtp_new (set_local_address / set_remote_address)
	 * fails, since the rtp_session lives in the session pool that the
	 * caller will then tear down. */


	/* Jitter */
	rtp_session->stats.inbound.last_proc_time = switch_micro_time_now() / 1000;
	rtp_session->stats.inbound.jitter_n = 0;
	rtp_session->stats.inbound.jitter_add = 0;
	rtp_session->stats.inbound.jitter_addsq = 0;
	rtp_session->stats.inbound.min_variance = 0;
	rtp_session->stats.inbound.max_variance = 0;

	/* Burst and Packet Loss */
	rtp_session->stats.inbound.lossrate = 0;
	rtp_session->stats.inbound.burstrate = 0;
	memset(rtp_session->stats.inbound.loss, 0, sizeof(rtp_session->stats.inbound.loss));
	rtp_session->stats.inbound.last_loss = 0;
	rtp_session->stats.inbound.last_processed_seq = -1;

	memset(&rtp_session->fork, 0, sizeof(rtp_session->fork));

	{
		const char *v = rtp_channel_var_dup(channel, "debug_rtp");
		if (!zstr(v) && switch_true(v)) {
			rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_READ]++;
			rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_WRITE]++;
		}
	}

	rtp_session->poll_timeout_s = poll_timeout_s;

	{
		const char *v = rtp_channel_var_dup(channel, "telnyx_rtp_poll_timeout_s");
		if (!zstr(v)) {
			if (!switch_is_number(v)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "RTP blocking mode poll timeout variable set but is not a number - ignoring\n");
			} else {
				rtp_session->poll_timeout_s = atoi(v);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "Setting RTP poll timeout to %us (based on variable)\n", rtp_session->poll_timeout_s);
			}
		}
	}
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "RTP poll timeout set to %us\n", rtp_session->poll_timeout_s);

	rtp_session->last_publish_stats = switch_micro_time_now();
	rtp_session->publish_stats_interval_ms = RTP_PUBLISH_STATS_INTERVAL_MS;
	
	{
		const char *v = rtp_channel_var_dup(channel, "telnyx_rtp_publish_stats_interval_ms");
		if (!zstr(v)) {
			if (!switch_is_number(v)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "RTP publish stats interval variable is set but is not a number - ignoring\n");
			} else {
				rtp_session->publish_stats_interval_ms = atoi(v);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "Setting RTP publish stats interval to %ums\n", rtp_session->publish_stats_interval_ms);
			}
		} else {
			rtp_session->publish_stats_interval_ms = rtp_publish_stats_interval_ms;
		}
	}

	switch_rtp_inject_auto_adj_configure(rtp_session, channel, SWITCH_FALSE);

	rtp_session->ready = 1;
	*new_rtp_session = rtp_session;

	/* The homer RTCP probe (if registered) is created by switch_rtp_new
	 * once setup completes successfully, not here. Creating it before
	 * set_local_address / set_remote_address would register a probe on a
	 * session that switch_rtp_new abandons on a failed bind/retry. */

	return SWITCH_STATUS_SUCCESS;
}

/* Synchronously close any RTP/RTCP sockets owned by an rtp_session that is
 * about to be abandoned mid-setup. Mirrors the close sequence at the end of
 * switch_rtp_destroy: handles sock_input == sock_output aliasing (used when
 * the local and remote ends share an address family) and rtcp_sock_*
 * aliasing onto sock_*.
 *
 * Used by switch_rtp_new's failure paths. The session pool is destroyed
 * asynchronously by the pool_thread (~1s sleep cycle), but the port is
 * returned to the allocator immediately on failure. Without an explicit
 * close here the kernel bind outlives the port release, and the next caller
 * that picks the same port hits EADDRINUSE. The session has not been
 * published to other threads at this point, so no shutdown/ping is needed --
 * a plain close is enough to drop the kernel bind.
 */
static void close_rtp_sockets(switch_rtp_t *rtp_session)
{
	switch_socket_t *sock;

	if (rtp_session->rtcp_sock_input == rtp_session->sock_input) {
		rtp_session->rtcp_sock_input = NULL;
	}
	if (rtp_session->rtcp_sock_output == rtp_session->sock_output) {
		rtp_session->rtcp_sock_output = NULL;
	}

	sock = rtp_session->sock_input;
	rtp_session->sock_input = NULL;
	if (sock) {
		rtp_socket_close(rtp_session, sock);
	}

	if (rtp_session->sock_output && rtp_session->sock_output != sock) {
		sock = rtp_session->sock_output;
		rtp_session->sock_output = NULL;
		rtp_socket_close(rtp_session, sock);
	}

	if ((sock = rtp_session->rtcp_sock_input)) {
		rtp_session->rtcp_sock_input = NULL;
		rtp_socket_close(rtp_session, sock);
	}

	if (rtp_session->rtcp_sock_output && rtp_session->rtcp_sock_output != sock) {
		sock = rtp_session->rtcp_sock_output;
		rtp_session->rtcp_sock_output = NULL;
		rtp_socket_close(rtp_session, sock);
	}
}

SWITCH_DECLARE(switch_rtp_t *) switch_rtp_new(const char *rx_host,
											  switch_port_t rx_port,
											  const char *tx_host,
											  switch_port_t tx_port,
											  switch_payload_t payload,
											  uint32_t samples_per_interval,
											  uint32_t ms_per_packet,
											  switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID], char *timer_name, const char **err, switch_memory_pool_t *pool)
{
	switch_rtp_t *rtp_session = NULL;

	// Use static global default from RTP poll timeout
	uint32_t poll_timeout_s = TELNYX_RTP_DEFAULT_POLL_TIMEOUT_S;

	if (zstr(rx_host)) {
		RTP_SET_ERR(err, "Missing local host");
		goto end;
	}

	if (!rx_port) {
		RTP_SET_ERR(err, "Missing local port");
		goto end;
	}

	if (zstr(tx_host)) {
		RTP_SET_ERR(err, "Missing remote host");
		goto end;
	}

	if (!tx_port) {
		RTP_SET_ERR(err, "Missing remote port");
		goto end;
	}

	// If global XML setting is defined, use that
	{
		char *val = switch_core_get_variable("telnyx_rtp_poll_timeout_s");
		if (!zstr(val) && switch_is_number(val)) {
			poll_timeout_s = atoi(val);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "Using XML setting for RTP poll timeout (%us)\n", poll_timeout_s);
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "Using static global setting for RTP poll timeout (%us)\n", poll_timeout_s);
		}
	}

	if (switch_rtp_create(&rtp_session, payload, samples_per_interval, ms_per_packet, flags, timer_name, err, pool, poll_timeout_s) != SWITCH_STATUS_SUCCESS) {
		goto end;
	}

	switch_mutex_lock(rtp_session->flag_mutex);

	if (switch_rtp_set_local_address(rtp_session, rx_host, rx_port, err) != SWITCH_STATUS_SUCCESS) {
		close_rtp_sockets(rtp_session);
		switch_mutex_unlock(rtp_session->flag_mutex);
		rtp_session = NULL;
		goto end;
	}

	if (switch_rtp_set_remote_address(rtp_session, tx_host, tx_port, 0, SWITCH_TRUE, err) != SWITCH_STATUS_SUCCESS) {
		close_rtp_sockets(rtp_session);
		switch_mutex_unlock(rtp_session->flag_mutex);
		rtp_session = NULL;
		goto end;
	}
#if DEBUG_RTP
	rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_READ]++;
	rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_WRITE]++;
#endif
 end:

	if (rtp_session) {
		switch_mutex_unlock(rtp_session->flag_mutex);
		rtp_session->ready = 2;
		rtp_session->rx_host = switch_core_strdup(rtp_session->pool, rx_host);
		rtp_session->rx_port = rx_port;
		switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_FLUSH);
		switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_DETECT_SSRC);

		/* Publish on the channel only once setup has fully succeeded.
		 * Readers (e.g. RTCP relay on the partner leg) rely on this key
		 * pointing to a live rtp_session whose pool is still owned. */
		if (rtp_session->session) {
			switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
			if (channel) {
				switch_channel_set_private(channel, "__rtcp_audio_rtp_session", rtp_session);

				/* Register the homer RTCP probe (if any) now that setup has
				 * succeeded, rather than in switch_rtp_create before the
				 * bind: keeps probe registration off sessions abandoned on a
				 * failed bind/retry, symmetric with the publish above. */
				if (create_probe) {
					create_probe(rtp_session, channel);
				}
			}
		}
	} else {
		switch_rtp_release_port(rx_host, rx_port);
	}

	return rtp_session;
}

SWITCH_DECLARE(void) switch_rtp_set_telephony_event(switch_rtp_t *rtp_session, switch_payload_t te)
{
	if (te > 95) {
		rtp_session->te = te;
	}
}


SWITCH_DECLARE(void) switch_rtp_set_telephony_recv_event(switch_rtp_t *rtp_session, switch_payload_t te)
{
	if (te > 95) {
		rtp_session->recv_te = te;
	}
}


SWITCH_DECLARE(void) switch_rtp_set_cng_pt(switch_rtp_t *rtp_session, switch_payload_t pt)
{
	rtp_session->cng_pt = pt;
	rtp_session->flags[SWITCH_RTP_FLAG_AUTO_CNG] = 1;
}

SWITCH_DECLARE(switch_timer_t *) switch_rtp_get_media_timer(switch_rtp_t *rtp_session)
{

	if (rtp_session && rtp_session->timer.timer_interface) {
		if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
			switch_core_timer_sync(&rtp_session->timer);
		}
		return &rtp_session->timer;
	}

	return NULL;
}


SWITCH_DECLARE(switch_jb_t *) switch_rtp_get_jitter_buffer(switch_rtp_t *rtp_session)
{
	if (!switch_rtp_ready(rtp_session)) {
		return NULL;
	}

	return rtp_session->jb ? rtp_session->jb : rtp_session->vb;
}

SWITCH_DECLARE(switch_jb_t *) switch_rtp_get_jitter_buffer_for_stats(switch_rtp_t *rtp_session)
{
	/* Bypass ready check - used for stats export during shutdown
	 * when rtp_session may not be "ready" but JB still exists */
	if (!rtp_session) {
		return NULL;
	}

	return rtp_session->jb ? rtp_session->jb : rtp_session->vb;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_pause_jitter_buffer(switch_rtp_t *rtp_session, switch_bool_t pause)
{
	int new_val;

	if (rtp_session->pause_jb && !pause) {
		if (rtp_session->jb) {
			switch_jb_reset(rtp_session->jb);
		}

		if (rtp_session->vb) {
			switch_jb_reset(rtp_session->vb);
		}
	}

	new_val = pause ? 1 : -1;

	if (rtp_session->pause_jb + new_val > -1) {
		rtp_session->pause_jb += new_val;
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1,
					  "Jitterbuffer %s is %s\n", rtp_type(rtp_session), rtp_session->pause_jb ? "paused" : "enabled");
	
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_deactivate_jitter_buffer(switch_rtp_t *rtp_session)
{

	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	rtp_session->flags[SWITCH_RTP_FLAG_KILL_JB]++;

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_get_video_buffer_size(switch_rtp_t *rtp_session, uint32_t *min_frame_len, uint32_t *max_frame_len, uint32_t *cur_frame_len, uint32_t *highest_frame_len)
{

	if (rtp_session->vb) {
		return switch_jb_get_frames(rtp_session->vb, min_frame_len, max_frame_len, cur_frame_len, highest_frame_len);
	}

	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_set_video_buffer_size(switch_rtp_t *rtp_session, uint32_t frames, uint32_t max_frames)
{
	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	if (!max_frames) {
		max_frames = rtp_session->last_max_vb_frames;
	}

	if (!max_frames || frames >= max_frames) {
		max_frames = frames * 10;
	}

	rtp_session->last_max_vb_frames = max_frames;

	if (!rtp_session->vb) {
		switch_jb_create(&rtp_session->vb, rtp_session->flags[SWITCH_RTP_FLAG_TEXT] ? SJB_TEXT : SJB_VIDEO, frames, max_frames, rtp_session->pool);
		switch_jb_set_session(rtp_session->vb, rtp_session->session);
	} else {
		switch_jb_set_frames(rtp_session->vb, frames, max_frames);
	}

	//switch_rtp_flush(rtp_session);
	switch_core_session_request_video_refresh(rtp_session->session);

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "Setting video buffer %u Frames.\n", frames);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_debug_jitter_buffer(switch_rtp_t *rtp_session, const char *name)
{
	int x = 0;

	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	if (name) x = atoi(name);
	if (x < 0) x = 0;

	if (rtp_session->jb) {
		switch_jb_debug_level(rtp_session->jb, x);
	} else if (rtp_session->vb) {
		switch_jb_debug_level(rtp_session->vb, x);
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_activate_jitter_buffer(switch_rtp_t *rtp_session,
																  uint32_t queue_frames,
																  uint32_t max_queue_frames,
																  uint32_t samples_per_packet,
																  uint32_t samples_per_second)
{
	switch_status_t status = SWITCH_STATUS_FALSE;

	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	if (queue_frames < 1) {
		queue_frames = 3;
	}

	if (max_queue_frames < queue_frames) {
		max_queue_frames = queue_frames * 3;
	}



	if (rtp_session->jb) {
		status = switch_jb_set_frames(rtp_session->jb, queue_frames, max_queue_frames);
	} else {
		READ_INC(rtp_session);
		status = switch_jb_create(&rtp_session->jb, SJB_AUDIO, queue_frames, max_queue_frames, rtp_session->pool);
		switch_jb_set_session(rtp_session->jb, rtp_session->session);
		switch_jb_set_jitter_estimator(rtp_session->jb, &rtp_session->stats.rtcp.inter_jitter, samples_per_packet, samples_per_second);
		if (switch_true(switch_channel_get_variable_dup(switch_core_session_get_channel(rtp_session->session), "jb_use_timestamps", SWITCH_FALSE, -1))) {
			switch_jb_ts_mode(rtp_session->jb, samples_per_packet, samples_per_second);
		}
		//switch_jb_debug_level(rtp_session->jb, 10);
		READ_DEC(rtp_session);
	}



	return status;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_activate_rtcp(switch_rtp_t *rtp_session, int send_rate, switch_port_t remote_port, switch_bool_t mux)
{
	const char *err = NULL;

	if (!rtp_session->ms_per_packet) {
		return SWITCH_STATUS_FALSE;
	}

	rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP] = 1;

	if (!(rtp_session->remote_rtcp_port = remote_port)) {
		rtp_session->remote_rtcp_port = rtp_session->remote_port + 1;
	}

	if (mux) {
		rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]++;
	}


	if (send_rate == -1) {

		rtp_session->flags[SWITCH_RTP_FLAG_RTCP_PASSTHRU] = 1;
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "RTCP passthru enabled. Remote Port: %d\n", rtp_session->remote_rtcp_port);
	} else {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "RTCP send rate is: %d and packet rate is: %d Remote Port: %d\n", 						  send_rate, rtp_session->ms_per_packet, rtp_session->remote_rtcp_port);

		rtp_session->rtcp_interval = send_rate;
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {

		if (switch_sockaddr_info_get(&rtp_session->rtcp_remote_addr, rtp_session->eff_remote_host_str, SWITCH_UNSPEC,
									 rtp_session->remote_rtcp_port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS || !rtp_session->rtcp_remote_addr) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "RTCP MUX Remote Address Error!");
			return SWITCH_STATUS_FALSE;
		}

		rtp_session->rtcp_local_addr = rtp_session->local_addr;
		rtp_session->rtcp_from_addr = rtp_session->from_addr;
		rtp_session->rtcp_sock_input = rtp_session->sock_input;
		rtp_session->rtcp_sock_output = rtp_session->sock_output;

		rtp_session->rtcp_recv_msg_p = (rtcp_msg_t *) &rtp_session->recv_msg;

		return SWITCH_STATUS_SUCCESS;

		//return enable_remote_rtcp_socket(rtp_session, &err);
	} else {
		rtp_session->rtcp_recv_msg_p = (rtcp_msg_t *) &rtp_session->rtcp_recv_msg;
	}

	return enable_local_rtcp_socket(rtp_session, &err) || enable_remote_rtcp_socket(rtp_session, &err);

}

SWITCH_DECLARE(switch_status_t) switch_rtp_activate_ice(switch_rtp_t *rtp_session, char *login, char *rlogin,
														const char *password, const char *rpassword, ice_proto_t proto,
														switch_core_media_ice_type_t type, ice_t *ice_params)
{
	char ice_user[STUN_USERNAME_MAX_SIZE];
	char user_ice[STUN_USERNAME_MAX_SIZE];
	char luser_ice[SDP_UFRAG_MAX_SIZE];
	switch_rtp_ice_t *ice;
	switch_rtp_ice_t bootstrap = { 0 };
	switch_sockaddr_t *new_addr = NULL;
	char *host = NULL;
	switch_port_t port = 0;
	char bufc[50];
	int provisional = 0;
	icand_t *candidate = NULL;
	switch_bool_t explicit_restart = SWITCH_FALSE;
	switch_bool_t generation_changed = SWITCH_FALSE;
	switch_bool_t preserve_dtls_restart = SWITCH_FALSE;
	switch_bool_t preserve_ice_tuple = SWITCH_FALSE;
	switch_sockaddr_t *preserved_addr = NULL;

	if (!rtp_session || !dtls_lifetime_lock(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}
	if (!rtp_session->ready || rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN] || rtp_session->controlling_lock.failed) {
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_STATUS_FALSE;
	}

	if (proto == IPR_RTP) {
		ice = &rtp_session->ice;
		rtp_session->flags[SWITCH_RTP_FLAG_PAUSE] = 0;
		rtp_session->flags[SWITCH_RTP_FLAG_MUTE] = 0;
	} else {
		ice = &rtp_session->rtcp_ice;
	}

	explicit_restart = ice->restart_pending ? SWITCH_TRUE : SWITCH_FALSE;
	if (proto == IPR_RTP && explicit_restart && rtp_session->dtls &&
		!rtp_session->dtls->preserve_restart_prepared &&
		(rtp_session->dtls->preserve_restart_pending || rtp_session->dtls->preserve_restart_migrated)) {
		rtp_session->dtls->preserve_restart_pending = 0;
		rtp_session->dtls->preserve_restart_migrated = 0;
		rtp_session->dtls->restart_deadline_us = 0;
		rtp_session->dtls->restart_old_peer_addr = NULL;
		rtp_session->dtls->restart_active_ice_user = NULL;
		rtp_session->dtls->restart_active_local_pwd = NULL;
		rtp_session->dtls->restart_active_remote_pwd = NULL;
	}
	/* VANILLA ICE requires all four creds to sign outbound STUN; refuse and log
	   loudly rather than emit USERNAME with NULL/empty values. */
	if ((type & ICE_VANILLA) &&
		(zstr(login) || zstr(rlogin) || zstr(password) || zstr(rpassword))) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
			"Refusing to activate %s ICE: missing credentials "
			"(login=%s rlogin=%s password=%s rpassword=%s)\n",
			proto == IPR_RTP ? "RTP" : "RTCP",
			zstr(login) ? "EMPTY" : "set",
			zstr(rlogin) ? "EMPTY" : "set",
			zstr(password) ? "EMPTY" : "set",
			zstr(rpassword) ? "EMPTY" : "set");
		if (proto == IPR_RTP) {
			if (rtp_session->dtls && rtp_session->dtls->preserve_restart_prepared) {
				dtls_preserved_restart_fail(rtp_session, rtp_session->dtls);
			} else {
				dtls_restart_preparation_clear(rtp_session->dtls);
			}
		}
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_STATUS_FALSE;
	}


	if ((type & ICE_VANILLA)) {
		switch_snprintf(ice_user, sizeof(ice_user), "%s:%s", login, rlogin);
		switch_snprintf(user_ice, sizeof(user_ice), "%s:%s", rlogin, login);
		switch_snprintf(luser_ice, sizeof(luser_ice), "%s%s", rlogin, login);
	} else {
		switch_snprintf(ice_user, sizeof(ice_user), "%s%s", login, rlogin);
		switch_snprintf(user_ice, sizeof(user_ice), "%s%s", rlogin, login);
		switch_snprintf(luser_ice, sizeof(luser_ice), "");
	}

	if ((type & ICE_VANILLA) && ice_restart_pending(rtp_session, ice) &&
		!strcmp(ice->ice_user, ice_user) && !strcmp(ice->pass, password) && !strcmp(ice->rpass, rpassword)) {
		/* Same-generation trickle preserves role/deadline/transaction unless a new list invalidates its indices. */
		ice->restart_pending = 0;
		if (ice->ice_params != ice_params) {
			switch_rtp_pvt_ice_role_conflict_cancel(ice);
			ice->ice_params = ice_params;
			ice->pending_trickle_candidates = 0;
			ice->prflx_bootstrap_idx = -1;
		}
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_STATUS_SUCCESS;
	}
	if ((type & ICE_VANILLA) && ice_params) {
		if (ice_params->chosen[proto] < 0 || ice_params->chosen[proto] >= MAX_CAND) {
			if (proto == IPR_RTP && rtp_session->dtls && rtp_session->dtls->preserve_restart_prepared) {
				dtls_preserved_restart_fail(rtp_session, rtp_session->dtls);
			}
			dtls_lifetime_unlock(rtp_session);
			return SWITCH_STATUS_FALSE;
		}
		candidate = &ice_params->cands[ice_params->chosen[proto]][proto];
		host = candidate->con_addr;
		port = candidate->con_port;
		if (!candidate->ready) {
			if (!ice_prflx_bootstrap_ms(rtp_session, &bootstrap)) {
				if (proto == IPR_RTP && rtp_session->dtls && rtp_session->dtls->preserve_restart_prepared) {
					dtls_preserved_restart_fail(rtp_session, rtp_session->dtls);
				}
				dtls_lifetime_unlock(rtp_session);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Cannot activate ICE with an unready remote candidate\n");
				return SWITCH_STATUS_FALSE;
			}
			provisional = 1;
		} else if (!host || !port || switch_sockaddr_info_get(&new_addr, host, SWITCH_UNSPEC,
			port, 0, rtp_session->pool) != SWITCH_STATUS_SUCCESS || !new_addr) {
			if (proto == IPR_RTP && rtp_session->dtls && rtp_session->dtls->preserve_restart_prepared) {
				dtls_preserved_restart_fail(rtp_session, rtp_session->dtls);
			}
			dtls_lifetime_unlock(rtp_session);
			return SWITCH_STATUS_FALSE;
		}
	} else {
		new_addr = proto == IPR_RTP ? rtp_session->remote_addr : rtp_session->rtcp_remote_addr;
		host = (char *)switch_get_addr(bufc, sizeof(bufc), new_addr);
		port = switch_sockaddr_get_port(new_addr);
	}
	ice->proto = proto;

	switch_rtp_pvt_ice_role_conflict_cancel(ice);
	ice->restart_started_us = 0;
	ice->restart_provisional = 0;
	ice->restart_provisional_us = 0;
	if (type & ICE_VANILLA) {
		ice->ready = ice->rready = 0;
		ice->remote_eoc_received = 0;
		ice->cand_responsive = 0;
	}
	if (explicit_restart && !zstr(ice->ice_user) &&
		(strcmp(ice->ice_user, ice_user) || strcmp(ice->pass ? ice->pass : "", password ? password : "") ||
		 strcmp(ice->rpass ? ice->rpass : "", rpassword ? rpassword : ""))) {
		generation_changed = SWITCH_TRUE;
	}
	if (proto == IPR_RTP && rtp_session->dtls && rtp_session->dtls->preserve_restart_prepared) {
		switch_dtls_t *dtls = rtp_session->dtls;
		switch_time_t now = switch_micro_time_now();

		if (dtls->restart_prepared_deadline_us <= now) {
			dtls_preserved_restart_fail(rtp_session, dtls);
			dtls_lifetime_unlock(rtp_session);
			return SWITCH_STATUS_TIMEOUT;
		}

		if (explicit_restart && generation_changed && (type & ICE_VANILLA) &&
			!(type & (ICE_LITE | ICE_LITE_INBOUND)) &&
			(dtls->state == DS_SETUP || dtls->state == DS_HANDSHAKE) &&
			dtls_identity_equal(&dtls->association_identity, &dtls->restart_prepared_identity) &&
			!strcmp(dtls->restart_expected_remote_ufrag, login) &&
			!strcmp(dtls->restart_expected_local_ufrag, rlogin) &&
			!strcmp(dtls->restart_expected_local_pwd, password) &&
			!strcmp(dtls->restart_expected_remote_pwd, rpassword)) {
			preserve_dtls_restart = SWITCH_TRUE;
			preserved_addr = ice->addr;
		} else {
			dtls_preserved_restart_fail(rtp_session, dtls);
			dtls_lifetime_unlock(rtp_session);
			return SWITCH_STATUS_FALSE;
		}
	}
	if (proto == IPR_RTP && explicit_restart && rtp_session->dtls &&
		rtp_session->dtls->restart_tuple_authoritative) {
		preserve_ice_tuple = SWITCH_TRUE;
		preserved_addr = ice->addr;
	}
	if (preserve_dtls_restart && (!ice_params || ice_params->chosen[proto] < 0 ||
		ice_params->chosen[proto] >= ice_params->cand_idx[proto] ||
		!ice_params->cands[ice_params->chosen[proto]][proto].ready ||
		zstr(ice_params->cands[ice_params->chosen[proto]][proto].con_addr) ||
		!ice_params->cands[ice_params->chosen[proto]][proto].con_port)) {
		dtls_preserved_restart_fail(rtp_session, rtp_session->dtls);
		dtls_lifetime_unlock(rtp_session);
		return SWITCH_STATUS_FALSE;
	}
	ice->restart_pending = 0;
	ice->restart_provisional = 0;
	ice->restart_provisional_us = 0;
	if ((type & ICE_VANILLA)) {
		ice->ready = ice->rready = 0;
	} else {
		ice->ready = ice->rready = 1;
	}
	ice->remote_eoc_received = 0;
	ice->cand_responsive = 0;
	ice->first_responsive_us = 0;
	ice->promoted_to_controlling = 0;
	ice->nomination_fallback_cached = 0;
	ice->nomination_fallback_enabled = 0;
	ice->nomination_fallback_ms = 0;
	ice->mid_call_failover_cached = 0;
	ice->mid_call_failover_enabled = 0;
	ice->mid_call_failover_ms = 0;
	ice->mid_call_nominated_idx = -1;
	ice->mid_call_nominated_us = 0;
	ice->controlling_failover_cached = 0;
	ice->controlling_failover_enabled = 0;
	ice->controlling_failover_ms = 0;
	ice->controlling_failover_idx = -1;
	ice->controlling_failover_candidate_us = 0;
	if (!rtp_session->controlling_lock.cached) {
		rtp_session->controlling_lock.cached = 1;
		rtp_session->controlling_lock.enabled = (type & ICE_VANILLA) &&
			!(type & (ICE_CONTROLLED | ICE_LITE | ICE_LITE_INBOUND)) &&
			switch_channel_var_true(switch_core_session_get_channel(rtp_session->session), "rtp_ice_controlling_lock");
		if (rtp_session->controlling_lock.enabled) {
			/* Deliberate per-profile exception to randomized ICE ties: no peer can have a higher value. */
			memset(rtp_session->ice_tie_breaker, 0xff, sizeof(rtp_session->ice_tie_breaker));
		}
	}
	if (rtp_session->controlling_lock.enabled) type &= ~ICE_CONTROLLED;
	if (!rtp_session->ice_tie_breaker[0]) {
		switch_rtp_pvt_ice_role_conflict_rotate_tie_breaker(rtp_session->ice_tie_breaker);
	}
	ice->selected_pair_last_response_us = switch_micro_time_now();
	ice_selected_pair_check_reset(ice);
	ice_controlling_failover_reset(ice, SWITCH_TRUE);
	ice->inbound_media_idx = -1;
	ice->inbound_media_us = 0;
	ice->prflx_bootstrap_cached = 0;
	ice->prflx_bootstrap_enabled = 0;
	ice->prflx_bootstrap_require_use_candidate = 1;
	ice->prflx_bootstrap_ms = 0;
	ice->prflx_bootstrap_idx = -1;
	ice->prflx_bootstrap_us = 0;

	ice->ice_user = switch_core_strdup(rtp_session->pool, ice_user);
	ice->user_ice = switch_core_strdup(rtp_session->pool, user_ice);
	ice->luser_ice = switch_core_strdup(rtp_session->pool, luser_ice);
	ice->type = type;
	if (ice->ice_params != ice_params) {
		ice->pending_trickle_candidates = 0;
	}
	ice->ice_params = ice_params;
	ice->pass = "";
	ice->rpass = "";
	ice->next_run = switch_micro_time_now();
	ice->initializing = 1;

	if (password) {
		ice->pass = switch_core_strdup(rtp_session->pool, password);
	}

	if (rpassword) {
		ice->rpass = switch_core_strdup(rtp_session->pool, rpassword);
	}

	ice->addr = !provisional && (preserve_dtls_restart || preserve_ice_tuple) ? preserved_addr : new_addr;

	if (switch_channel_var_true(switch_core_session_get_channel(rtp_session->session), "ice_no_response_to_ignored_candidate")) {
		switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_ICE_NO_RESPONSE_IGNORED);
	}

	if (generation_changed && ice_prflx_bootstrap_ms(rtp_session, ice)) {
		ice->restart_started_us = switch_micro_time_now();
	}

	if (provisional && generation_changed) {
		ice->restart_provisional = 1;
		ice->restart_provisional_us = switch_micro_time_now();
	}

	ice->generation_invalidated = 0;
	if (provisional) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE,
			"Armed %s %s ICE for peer-reflexive bootstrap: %s\n",
			proto == IPR_RTP ? "RTP" : "RTCP", rtp_type(rtp_session), ice_user);
	} else {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "Activating %s %s ICE: %s %s:%d\n",
					  proto == IPR_RTP ? "RTP" : "RTCP", rtp_type(rtp_session), ice_user, host, port);
	}


	rtp_session->rtp_bugs |= RTP_BUG_ACCEPT_ANY_PACKETS;


	if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
		rtp_session->flags[SWITCH_RTP_FLAG_VIDEO_BREAK] = 1;
		switch_rtp_break(rtp_session);
	}

	if (preserve_dtls_restart) {
		switch_dtls_t *dtls = rtp_session->dtls;
		int candidate_idx = ice->ice_params ? ice->ice_params->chosen[ice->proto] : -1;

		dtls->restart_old_peer_addr = dtls->handshake_peer_set ? dtls->handshake_peer_addr : preserved_addr;
		dtls->restart_deadline_us = dtls->restart_prepared_deadline_us;
		dtls->restart_active_ice_user = ice->ice_user;
		dtls->restart_active_local_pwd = ice->pass;
		dtls->restart_active_remote_pwd = ice->rpass;
		dtls->preserve_restart_pending = 1;
		dtls->preserve_restart_migrated = 0;
		dtls_restart_preparation_clear(dtls);

		if (!(ice->type & ICE_CONTROLLED)) {
			if (candidate_idx < 0 || ice_send_controlling_check(rtp_session, ice, candidate_idx,
				SWITCH_TRUE, ice->controlling_failover_nomination_id, SWITCH_TRUE) != SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
					"ICE controlling restart could not send nomination; failing preserved DTLS association closed\n");
				dtls_preserved_restart_fail(rtp_session, dtls);
				dtls_lifetime_unlock(rtp_session);
				return SWITCH_STATUS_FALSE;
			} else {
				ice->controlling_failover_state = SWITCH_RTP_ICE_CONTROLLING_FAILOVER_NOMINATING;
				ice->controlling_failover_idx = candidate_idx;
				ice->controlling_failover_started_us = switch_micro_time_now();
				ice->controlling_failover_sent_us = ice->controlling_failover_started_us;
				ice->controlling_failover_attempts = 1;
			}
		}
	}

	dtls_lifetime_unlock(rtp_session);

	return SWITCH_STATUS_SUCCESS;
}


SWITCH_DECLARE(void) switch_rtp_flush(switch_rtp_t *rtp_session)
{
	if (!switch_rtp_ready(rtp_session)) {
		return;
	}

	switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_FLUSH);
}

SWITCH_DECLARE(switch_status_t) switch_rtp_req_bitrate(switch_rtp_t *rtp_session, uint32_t bps)
{
	if (!rtp_write_ready(rtp_session, 0, __LINE__) || rtp_session->tmmbr) {
		return SWITCH_STATUS_FALSE;
	}

	rtp_session->tmmbr = bps;

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_ack_bitrate(switch_rtp_t *rtp_session, uint32_t bps)
{
	if (!rtp_write_ready(rtp_session, 0, __LINE__) || rtp_session->tmmbn) {
		return SWITCH_STATUS_FALSE;
	}

	rtp_session->tmmbn = bps;

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(void) switch_rtp_video_refresh(switch_rtp_t *rtp_session)
{

	if (!rtp_write_ready(rtp_session, 0, __LINE__)) {
		return;
	}

	if (rtp_has_video_feedback(rtp_session) && (rtp_session->ice.ice_user || rtp_session->flags[SWITCH_RTP_FLAG_FIR] || rtp_session->flags[SWITCH_RTP_FLAG_OLD_FIR])) {
		rtp_session->fir_count = 1;
	}
}

SWITCH_DECLARE(void) switch_rtp_video_loss(switch_rtp_t *rtp_session)
{

	if (!rtp_write_ready(rtp_session, 0, __LINE__)) {
		return;
	}

	if (rtp_has_video_feedback(rtp_session) && (rtp_session->ice.ice_user || rtp_session->flags[SWITCH_RTP_FLAG_PLI])) {
		rtp_session->pli_count = 1;
	}
}

SWITCH_DECLARE(void) switch_rtp_break(switch_rtp_t *rtp_session)
{
	if (!switch_rtp_ready(rtp_session)) {
		return;
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
		int ret = 1;

		if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO_BREAK]) {
			rtp_session->flags[SWITCH_RTP_FLAG_VIDEO_BREAK] = 0;
			ret = 0;
		} else if (rtp_session->session) {
			switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
			if (switch_channel_test_flag(channel, CF_VIDEO_BREAK)) {
				switch_channel_clear_flag(channel, CF_VIDEO_BREAK);
				ret = 0;
			}
		}

		if (ret) return;

		switch_rtp_video_refresh(rtp_session);
	}

	switch_mutex_lock(rtp_session->flag_mutex);
	rtp_session->flags[SWITCH_RTP_FLAG_BREAK] = 1;

	if (rtp_session->flags[SWITCH_RTP_FLAG_NOBLOCK]) {
		switch_mutex_unlock(rtp_session->flag_mutex);
		return;
	}

	if (rtp_session->sock_input) {
		ping_socket(rtp_session);
	}

	switch_mutex_unlock(rtp_session->flag_mutex);
}

SWITCH_DECLARE(void) switch_rtp_kill_socket(switch_rtp_t *rtp_session)
{
	switch_assert(rtp_session != NULL);
	switch_mutex_lock(rtp_session->flag_mutex);
	if (rtp_session->flags[SWITCH_RTP_FLAG_IO]) {
		rtp_session->flags[SWITCH_RTP_FLAG_IO] = 0;
		if (rtp_session->sock_input) {
			ping_socket(rtp_session);
			switch_socket_shutdown(rtp_session->sock_input, SWITCH_SHUTDOWN_READWRITE);
		}
		if (rtp_session->sock_output && rtp_session->sock_output != rtp_session->sock_input) {
			switch_socket_shutdown(rtp_session->sock_output, SWITCH_SHUTDOWN_READWRITE);
		}

		if (rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) {
			if (rtp_session->sock_input && rtp_session->rtcp_sock_input && rtp_session->rtcp_sock_input != rtp_session->sock_input) {
				ping_socket(rtp_session);
				switch_socket_shutdown(rtp_session->rtcp_sock_input, SWITCH_SHUTDOWN_READWRITE);
			}
			if (rtp_session->rtcp_sock_output && rtp_session->rtcp_sock_output != rtp_session->sock_output && rtp_session->rtcp_sock_output != rtp_session->rtcp_sock_input) {
				switch_socket_shutdown(rtp_session->rtcp_sock_output, SWITCH_SHUTDOWN_READWRITE);
			}
		}
	}
	switch_mutex_unlock(rtp_session->flag_mutex);
}

SWITCH_DECLARE(uint8_t) switch_rtp_ready(switch_rtp_t *rtp_session)
{
	uint8_t ret;

	if (!rtp_session || !rtp_session->flag_mutex || rtp_session->flags[SWITCH_RTP_FLAG_SHUTDOWN]) {
		return 0;
	}

	switch_mutex_lock(rtp_session->flag_mutex);
	ret = (rtp_session->flags[SWITCH_RTP_FLAG_IO] && rtp_session->sock_input && rtp_session->sock_output && rtp_session->remote_addr
		   && rtp_session->ready == 2) ? 1 : 0;
	switch_mutex_unlock(rtp_session->flag_mutex);

	return ret;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_sync_stats(switch_rtp_t *rtp_session)
{
	if (!rtp_session) {
		return SWITCH_STATUS_FALSE;
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_VAD]) {
		switch_channel_t *channel = switch_core_session_get_channel(rtp_session->vad_data.session);

		switch_channel_set_variable_printf(channel, "vad_total_talk_time_ms", "%u", (uint32_t)rtp_session->vad_data.total_talk_time / 1000);
		switch_channel_set_variable_printf(channel, "vad_total_talk_time_sec", "%u", (uint32_t)rtp_session->vad_data.total_talk_time / 1000000);
	}

	do_mos(rtp_session);

	if (rtp_session->stats.inbound.error_log && !rtp_session->stats.inbound.error_log->stop) {
		rtp_session->stats.inbound.error_log->stop = switch_micro_time_now();
	}

	return SWITCH_STATUS_SUCCESS;
}


SWITCH_DECLARE(void) switch_rtp_destroy(switch_rtp_t **rtp_session)
{
	void *pop;
	switch_socket_t *sock;
#ifdef ENABLE_SRTP
	int x;
#endif

	if (!rtp_session || !*rtp_session || !(*rtp_session)->ready) {
		return;
	}

	trickle_eoc_cleanup((const void *)*rtp_session);

	if ((*rtp_session)->vb) {
		/* retrieve counter for ALL received NACKed packets */
		uint32_t nack_jb_ok = switch_jb_get_nack_success((*rtp_session)->vb);
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG((*rtp_session)->session), SWITCH_LOG_DEBUG, 
				"NACK: Added to JB: [%u]\n", nack_jb_ok);
	}

	(*rtp_session)->flags[SWITCH_RTP_FLAG_SHUTDOWN] = 1;

	READ_INC((*rtp_session));
	WRITE_INC((*rtp_session));

	(*rtp_session)->ready = 0;

	WRITE_DEC((*rtp_session));
	READ_DEC((*rtp_session));

	if ((*rtp_session)->flags[SWITCH_RTP_FLAG_VAD]) {
		switch_rtp_disable_vad(*rtp_session);
	}

	if ((*rtp_session)->flags[SWITCH_RTP_FLAG_EXT_AUDIO_LEVEL]) {
		switch_rtp_disable_audio_level_extension(*rtp_session);
	}

	switch_mutex_lock((*rtp_session)->flag_mutex);

	switch_rtp_kill_socket(*rtp_session);

	while (switch_queue_trypop((*rtp_session)->dtmf_data.dtmf_inqueue, &pop) == SWITCH_STATUS_SUCCESS) {
		switch_safe_free(pop);
	}

	while (switch_queue_trypop((*rtp_session)->dtmf_data.dtmf_queue, &pop) == SWITCH_STATUS_SUCCESS) {
		switch_safe_free(pop);
	}

	/* Export jitter buffer stats before destroying them */
	if ((*rtp_session)->jb) {
		switch_jb_export_stats((*rtp_session)->jb);
		switch_jb_destroy(&(*rtp_session)->jb);
	}

	if ((*rtp_session)->vb) {
		switch_jb_export_stats((*rtp_session)->vb);
		switch_jb_destroy(&(*rtp_session)->vb);
	}

	if ((*rtp_session)->vbw) {
		switch_jb_export_stats((*rtp_session)->vbw);
		switch_jb_destroy(&(*rtp_session)->vbw);
	}

	if ((*rtp_session)->dtls && (*rtp_session)->dtls == (*rtp_session)->rtcp_dtls) {
		(*rtp_session)->rtcp_dtls = NULL;
	}

	if ((*rtp_session)->dtls) {
		(*rtp_session)->dtls_destroy_count++;
		free_dtls(&(*rtp_session)->dtls);
	}

	if ((*rtp_session)->rtcp_dtls) {
		(*rtp_session)->dtls_destroy_count++;
		free_dtls(&(*rtp_session)->rtcp_dtls);
	}

	if ((*rtp_session)->rtcp_sock_input == (*rtp_session)->sock_input) {
		(*rtp_session)->rtcp_sock_input = NULL;
	}

	if ((*rtp_session)->rtcp_sock_output == (*rtp_session)->sock_output) {
		(*rtp_session)->rtcp_sock_output = NULL;
	}

	sock = (*rtp_session)->sock_input;
	(*rtp_session)->sock_input = NULL;
	if (sock) {
		rtp_socket_close(*rtp_session, sock);
	}

	if ((*rtp_session)->sock_output != sock) {
		sock = (*rtp_session)->sock_output;
		(*rtp_session)->sock_output = NULL;
		rtp_socket_close(*rtp_session, sock);
	}

	if ((sock = (*rtp_session)->rtcp_sock_input)) {
		(*rtp_session)->rtcp_sock_input = NULL;
		rtp_socket_close(*rtp_session, sock);
	}

	if ((*rtp_session)->rtcp_sock_output && (*rtp_session)->rtcp_sock_output != sock) {
		sock = (*rtp_session)->rtcp_sock_output;
		(*rtp_session)->rtcp_sock_output = NULL;
		rtp_socket_close(*rtp_session, sock);
	}

#ifdef ENABLE_SRTP
	if ((*rtp_session)->flags[SWITCH_RTP_FLAG_SECURE_SEND]) {
		for(x = 0; x < 2; x++) {
			if ((*rtp_session)->send_ctx[x]) {
				srtp_dealloc((*rtp_session)->send_ctx[x]);
				(*rtp_session)->send_ctx[x] = NULL;
			}
		}
		(*rtp_session)->flags[SWITCH_RTP_FLAG_SECURE_SEND] = 0;
	}

	if ((*rtp_session)->flags[SWITCH_RTP_FLAG_SECURE_RECV]) {
		for (x = 0; x < 2; x++) {
			if ((*rtp_session)->recv_ctx[x]) {
				srtp_dealloc((*rtp_session)->recv_ctx[x]);
				(*rtp_session)->recv_ctx[x] = NULL;
			}
		}
		(*rtp_session)->flags[SWITCH_RTP_FLAG_SECURE_RECV] = 0;
	}
#endif

	if ((*rtp_session)->timer.timer_interface) {
		switch_core_timer_destroy(&(*rtp_session)->timer);
	}

	if ((*rtp_session)->write_timer.timer_interface) {
		switch_core_timer_destroy(&(*rtp_session)->write_timer);
	}

	if ((*rtp_session)->fork.fork_rx.transcoding) {
		(*rtp_session)->fork.fork_rx.transcoding = 0;
		switch_core_codec_destroy(&(*rtp_session)->fork.fork_rx.codec_in);
		switch_core_codec_destroy(&(*rtp_session)->fork.fork_rx.codec_out);
	}

	if ((*rtp_session)->fork.fork_tx.transcoding) {
		(*rtp_session)->fork.fork_tx.transcoding = 0;
		switch_core_codec_destroy(&(*rtp_session)->fork.fork_tx.codec_in);
		switch_core_codec_destroy(&(*rtp_session)->fork.fork_tx.codec_out);
	}

	switch_rtp_release_port((*rtp_session)->rx_host, (*rtp_session)->rx_port);
	switch_mutex_unlock((*rtp_session)->flag_mutex);

	if ((*rtp_session)->inject_dos.rtp.auto_adj_sources) {
		/* The table belongs to the session pool. */
		(*rtp_session)->inject_dos.rtp.auto_adj_sources = NULL;
		(*rtp_session)->inject_dos.rtp.lru_head = NULL;
		(*rtp_session)->inject_dos.rtp.lru_tail = NULL;
		(*rtp_session)->inject_dos.rtp.auto_adj_sources_count = 0;
	}

	return;
}

SWITCH_DECLARE(void) switch_rtp_set_interdigit_delay(switch_rtp_t *rtp_session, uint32_t delay)
{
	rtp_session->interdigit_delay = delay;
}

SWITCH_DECLARE(void) switch_rtp_set_ignore_rtp_during_dtmf_timeout(switch_rtp_t *rtp_session, uint32_t timeout_ms)
{
	rtp_session->ignore_rtp_during_dtmf_timeout = timeout_ms;
}

SWITCH_DECLARE(switch_socket_t *) switch_rtp_get_rtp_socket(switch_rtp_t *rtp_session)
{
	return rtp_session->sock_input;
}

SWITCH_DECLARE(uint32_t) switch_rtp_get_default_samples_per_interval(switch_rtp_t *rtp_session)
{
	return rtp_session->samples_per_interval;
}

SWITCH_DECLARE(void) switch_rtp_set_default_payload(switch_rtp_t *rtp_session, switch_payload_t payload)
{
	rtp_session->payload = payload;
}

SWITCH_DECLARE(uint32_t) switch_rtp_get_default_payload(switch_rtp_t *rtp_session)
{
	return rtp_session->payload;
}

SWITCH_DECLARE(void) switch_rtp_set_invalid_handler(switch_rtp_t *rtp_session, switch_rtp_invalid_handler_t on_invalid)
{
	rtp_session->invalid_handler = on_invalid;
}

SWITCH_DECLARE(void) switch_rtp_set_flags(switch_rtp_t *rtp_session, switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID])
{
	int i;

	for(i = 0; i < SWITCH_RTP_FLAG_INVALID; i++) {
		if (flags[i]) {
			switch_rtp_set_flag(rtp_session, i);
		}
	}
}

SWITCH_DECLARE(void) switch_rtp_clear_flags(switch_rtp_t *rtp_session, switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID])
{
	int i;

	for(i = 0; i < SWITCH_RTP_FLAG_INVALID; i++) {
		if (flags[i]) {
			switch_rtp_clear_flag(rtp_session, i);
		}
	}
}

SWITCH_DECLARE(void) switch_rtp_set_bundle_has_video(switch_rtp_t *rtp_session, switch_bool_t enabled)
{
	if (!rtp_session) {
		return;
	}

	switch_mutex_lock(rtp_session->flag_mutex);
	rtp_session->bundle_has_video = enabled ? 1 : 0;
	if (!enabled) {
		rtp_session->rtcp_fb_local_ssrc = 0;
		rtp_session->rtcp_fb_remote_ssrc = 0;
	}
	switch_mutex_unlock(rtp_session->flag_mutex);

	/* Clear drain-open-frame state when BUNDLE video is disabled.  Taken
	   AFTER releasing flag_mutex: the audio write path acquires
	   bundle_video_frame_lock and then flag_mutex, so nesting them in the
	   reverse order here would risk an AB-BA deadlock. */
	if (!enabled && rtp_session->bundle_video_frame_lock) {
		switch_mutex_lock(rtp_session->bundle_video_frame_lock);
		rtp_session->bundle_video_frame_in_progress = 0;
		rtp_session->bundle_video_frame_open_us = 0;
		switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
	}
}

SWITCH_DECLARE(void) switch_rtp_set_bundle_audio_pt(switch_rtp_t *rtp_session, switch_payload_t pt)
{
	if (!rtp_session) {
		return;
	}
	switch_mutex_lock(rtp_session->flag_mutex);
	rtp_session->bundle_audio_pt = pt;
	switch_mutex_unlock(rtp_session->flag_mutex);
}

SWITCH_DECLARE(void) switch_rtp_set_bundle_video_ssrcs(switch_rtp_t *rtp_session, uint32_t local_ssrc, uint32_t remote_ssrc)
{
	if (!rtp_session) {
		return;
	}

	switch_mutex_lock(rtp_session->flag_mutex);
	rtp_session->rtcp_fb_local_ssrc = local_ssrc;
	rtp_session->rtcp_fb_remote_ssrc = remote_ssrc;
	switch_mutex_unlock(rtp_session->flag_mutex);
}

SWITCH_DECLARE(void) switch_rtp_set_flag(switch_rtp_t *rtp_session, switch_rtp_flag_t flag)
{
	int old_flag;

	if (!rtp_session) {
		return;
	}

	old_flag = rtp_session->flags[flag];

	switch_mutex_lock(rtp_session->flag_mutex);
	rtp_session->flags[flag] = 1;
	switch_mutex_unlock(rtp_session->flag_mutex);

	if (flag == SWITCH_RTP_FLAG_PASSTHRU) {
		if (!old_flag) {
			switch_rtp_pause_jitter_buffer(rtp_session, SWITCH_TRUE);
		}
	} else if (flag == SWITCH_RTP_FLAG_DTMF_ON) {
		rtp_session->stats.inbound.last_processed_seq = 0;
	} else if (flag == SWITCH_RTP_FLAG_FLUSH) {
		reset_jitter_seq(rtp_session);
	} else if (flag == SWITCH_RTP_FLAG_AUTOADJ) {
		rtp_session->autoadj_window = 20;
		rtp_session->autoadj_threshold = 10;
		rtp_session->autoadj_tally = 0;

		switch_mutex_lock(rtp_session->flag_mutex);
		rtp_session->flags[SWITCH_RTP_FLAG_RTCP_AUTOADJ] = 1;
		switch_mutex_unlock(rtp_session->flag_mutex);

		rtp_session->rtcp_autoadj_window = 20;
		rtp_session->rtcp_autoadj_threshold = 1;
		rtp_session->rtcp_autoadj_tally = 0;

		if (rtp_session->session) {
			switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
			const char *x = switch_channel_get_variable(channel, "rtp_auto_adjust_threshold");
			if (x && *x) {
				int xn = atoi(x);
				if (xn > 0 && xn <= 65535) {
					rtp_session->autoadj_window = xn*2;
					rtp_session->autoadj_threshold = xn;
				}
			}
		}


		rtp_flush_read_buffer(rtp_session, SWITCH_RTP_FLUSH_ONCE);


		if (rtp_session->jb) {
			switch_jb_reset(rtp_session->jb);
		}
	} else if (flag == SWITCH_RTP_FLAG_NOBLOCK && rtp_session->sock_input) {
		switch_socket_opt_set(rtp_session->sock_input, SWITCH_SO_NONBLOCK, TRUE);
	}

}

SWITCH_DECLARE(uint32_t) switch_rtp_test_flag(switch_rtp_t *rtp_session, switch_rtp_flag_t flags)
{
	return (uint32_t) rtp_session->flags[flags];
}

SWITCH_DECLARE(void) switch_rtp_clear_flag(switch_rtp_t *rtp_session, switch_rtp_flag_t flag)
{
	int old_flag;

	if (!rtp_session) {
		return;
	}

	old_flag = rtp_session->flags[flag];

	switch_mutex_lock(rtp_session->flag_mutex);
	rtp_session->flags[flag] = 0;
	switch_mutex_unlock(rtp_session->flag_mutex);

	if (flag == SWITCH_RTP_FLAG_PASSTHRU) {
		if (old_flag) {
			switch_rtp_pause_jitter_buffer(rtp_session, SWITCH_FALSE);
		}
	} else if (flag == SWITCH_RTP_FLAG_DTMF_ON) {
		rtp_session->stats.inbound.last_processed_seq = 0;
	} else if (flag == SWITCH_RTP_FLAG_PAUSE) {
		reset_jitter_seq(rtp_session);
	} else if (flag == SWITCH_RTP_FLAG_NOBLOCK && rtp_session->sock_input) {
		switch_socket_opt_set(rtp_session->sock_input, SWITCH_SO_NONBLOCK, FALSE);
	}
}

static void set_dtmf_delay(switch_rtp_t *rtp_session, uint32_t ms)
{
	uint32_t upsamp = ms * (rtp_session->samples_per_second / 1000);

	rtp_session->sending_dtmf = 0;
	rtp_session->queue_delay = upsamp;

	if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER]) {
		/* Floor and ceiling are the same instant: the queued digit is held until
		   the media clock reaches next_write_samplecount and released right there.
		   Upstream arms a 10x ceiling for the interdigit case, but in this fork
		   queue_delay is only cleared by an outbound write, so a stalled write
		   path would turn that window into an extra hold of up to 10x the delay. */
		rtp_session->next_write_samplecount = rtp_session->timer.samplecount + upsamp;
		rtp_session->max_next_write_samplecount = rtp_session->next_write_samplecount;
		rtp_session->last_write_ts += upsamp;
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Queue digit delay of %dms\n", ms);
}

SWITCH_DECLARE(void) do_2833(switch_rtp_t *rtp_session)
{
	switch_frame_flag_t flags = 0;
	uint32_t samples = rtp_session->samples_per_interval;
	uint32_t gap_samples = 0;
	uint32_t gap_ms = 0;

	//switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "do_2833 %s / %p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", (void*) rtp_session);

	if (rtp_session->dtmf_data.out_digit_dur > 0) {
		int x, loops = 1, end_packets_sent = 0;
		switch_time_t now_us = switch_micro_time_now();

		/* Ignore sub-ptime wakeups so tight read loops cannot collapse the digit. */
		if (rtp_session->dtmf_data.out_digit_last_progress_us &&
			rtp_session->samples_per_second &&
			rtp_session->samples_per_interval) {
			switch_time_t min_us =
				((switch_time_t) rtp_session->samples_per_interval * 1000000)
				/ rtp_session->samples_per_second / 2;

			if ((now_us - rtp_session->dtmf_data.out_digit_last_progress_us) < min_us) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
								  "Skipping do_2833 tick: %" SWITCH_TIME_T_FMT "us since last progress < %" SWITCH_TIME_T_FMT "us min\n",
								  now_us - rtp_session->dtmf_data.out_digit_last_progress_us, min_us);
				return;
			}
		}
		rtp_session->dtmf_data.out_digit_last_progress_us = now_us;

		if (!rtp_session->last_write_ts) {
			if (rtp_session->timer.timer_interface) {
				//switch_core_timer_sync(&rtp_session->write_timer);
				rtp_session->last_write_ts = rtp_session->write_timer.samplecount;
			} else {
				rtp_session->last_write_ts = rtp_session->samples_per_interval;
			}
		}

		rtp_session->dtmf_data.out_digit_sofar += samples;
		rtp_session->dtmf_data.out_digit_sub_sofar += samples;

		if (rtp_session->dtmf_data.out_digit_sub_sofar > 0xFFFF) {
			rtp_session->dtmf_data.out_digit_sub_sofar = samples;
			rtp_session->dtmf_data.timestamp_dtmf += 0xFFFF;
		}

		if (rtp_session->dtmf_data.out_digit_sofar >= rtp_session->dtmf_data.out_digit_dur) {
			rtp_session->dtmf_data.out_digit_packet[1] |= 0x80;
			loops = 3;
		}

		rtp_session->dtmf_data.out_digit_packet[2] = (unsigned char) (rtp_session->dtmf_data.out_digit_sub_sofar >> 8);
		rtp_session->dtmf_data.out_digit_packet[3] = (unsigned char) rtp_session->dtmf_data.out_digit_sub_sofar;

		for (x = 0; x < loops; x++) {

			int wrote = 0;

			if (rtp_session->rtp_bugs & RTP_BUG_SEND_NORMALISED_TIMESTAMPS) {
				wrote = switch_rtp_write_manual(rtp_session,
						rtp_session->dtmf_data.out_digit_packet, 4, 0,
						rtp_session->te, normalised_ts_get_dtmf_ts(rtp_session), &flags);
			} else {
				wrote = switch_rtp_write_manual(rtp_session, rtp_session->dtmf_data.out_digit_packet, 4, 0, rtp_session->te, rtp_session->dtmf_data.timestamp_dtmf, &flags);
			}

			/* switch_rtp_write_manual() returns -1 when RTP is not writable or the socket
			   /SRTP send failed, and 0 when the packet was dropped before it reached the
			   socket. Only count what left the switch: the previous unsigned assignment
			   turned -1 into SIZE_MAX and added it to raw_bytes. */
			if (wrote > 0) {
				rtp_session->stats.outbound.raw_bytes += wrote;
				rtp_session->stats.outbound.dtmf_packet_count++;

				if (loops != 1) {
					end_packets_sent++;
				}
			}

			if (loops == 1) {
				rtp_session->last_write_ts += samples;

				if (rtp_session->rtp_bugs & RTP_BUG_SONUS_SEND_INVALID_TIMESTAMP_2833) {
					rtp_session->dtmf_data.timestamp_dtmf = rtp_session->last_write_ts;
				}
			}

			if (rtp_session->rtp_bugs & RTP_BUG_SEND_NORMALISED_TIMESTAMPS) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Send %s packet for [%c] ts=%u dur=%d/%d/%d seq=%d lw=%u\n",
							  loops == 1 ? "middle" : "end", rtp_session->dtmf_data.out_digit,
							  normalised_ts_get_dtmf_ts(rtp_session),
							  rtp_session->dtmf_data.out_digit_sofar,
							  rtp_session->dtmf_data.out_digit_sub_sofar, rtp_session->dtmf_data.out_digit_dur, rtp_session->seq, rtp_session->last_write_ts);
			} else {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Send %s packet for [%c] ts=%u dur=%d/%d/%d seq=%d lw=%u\n",
                                                          loops == 1 ? "middle" : "end", rtp_session->dtmf_data.out_digit,
                                                          rtp_session->dtmf_data.timestamp_dtmf,
                                                          rtp_session->dtmf_data.out_digit_sofar,
                                                          rtp_session->dtmf_data.out_digit_sub_sofar, rtp_session->dtmf_data.out_digit_dur, rtp_session->seq, rtp_session->last_write_ts);
			}
		}

		if (loops != 1) {
			rtp_session->sending_dtmf = 0;
			rtp_session->need_mark = 1;

			if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER]) {
				//switch_core_timer_sync(&rtp_session->write_timer);
				rtp_session->last_write_samplecount = rtp_session->write_timer.samplecount;
			}

			/* The end packets are on the wire: this digit is done, confirm what we sent.
			   Nothing is confirmed when every end write was rejected -- claiming a digit
			   the socket never accepted is the exact false positive this event removes.

			   out_digit_sofar is a whole number of packet intervals and this branch is
			   only reached once it has passed out_digit_dur, so within one clock domain
			   the reported figure lands on or past the requested one: it measures
			   overshoot from scheduling gaps, never a short digit. A digit cut short by
			   teardown never gets here and is reported by nothing at all. */
			if (rtp_session->session && end_packets_sent) {
				switch_dtmf_t sent_dtmf = { rtp_session->dtmf_data.out_digit,
											rtp_session->dtmf_data.out_digit_dur,
											rtp_session->dtmf_data.out_digit_flags,
											rtp_session->dtmf_data.out_digit_source };

				switch_channel_fire_dtmf_sent_event(switch_core_session_get_channel(rtp_session->session), &sent_dtmf,
													rtp_session->dtmf_data.out_digit_sofar, rtp_session->samples_per_second, "RFC2833");
			}

			rtp_session->dtmf_data.out_digit_dur = 0;

			if (rtp_session->interdigit_delay) {
				set_dtmf_delay(rtp_session, rtp_session->interdigit_delay);
			}

			return;
		}
	}

	if (!rtp_session->dtmf_data.out_digit_dur && rtp_session->dtmf_data.dtmf_queue && switch_queue_size(rtp_session->dtmf_data.dtmf_queue)) {
		void *pop;

		if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER]) {
			//switch_core_timer_sync(&rtp_session->write_timer);
			if (rtp_session->timer.samplecount < rtp_session->next_write_samplecount) {
				return;
			}

			if (rtp_session->timer.samplecount >= rtp_session->max_next_write_samplecount) {
				rtp_session->queue_delay = 0;
			}

		} else if (rtp_session->queue_delay) {
			if (rtp_session->delay_samples >= rtp_session->samples_per_interval) {
				rtp_session->delay_samples -= rtp_session->samples_per_interval;
			} else {
				rtp_session->delay_samples = 0;
			}

			if (!rtp_session->delay_samples) {
				rtp_session->queue_delay = 0;
			}
		}

		if (rtp_session->queue_delay) {
			return;
		}

		if (!rtp_session->sending_dtmf) {
			rtp_session->sending_dtmf = 1;
		}

		if (switch_queue_trypop(rtp_session->dtmf_data.dtmf_queue, &pop) == SWITCH_STATUS_SUCCESS) {
			switch_dtmf_t *rdigit = pop;
			int wrote;
			uint32_t shift = 0, new_ts = 0;

			if (rdigit->digit == 'w') {
				set_dtmf_delay(rtp_session, 500);
				free(rdigit);
				return;
			}

			if (rdigit->digit == 'W') {
				set_dtmf_delay(rtp_session, 1000);
				free(rdigit);
				return;
			}

			memset(rtp_session->dtmf_data.out_digit_packet, 0, 4);
			rtp_session->dtmf_data.out_digit_sofar = samples;
			rtp_session->dtmf_data.out_digit_sub_sofar = samples;
			rtp_session->dtmf_data.out_digit_dur = rdigit->duration;
			rtp_session->dtmf_data.out_digit = rdigit->digit;
			rtp_session->dtmf_data.out_digit_flags = rdigit->flags;
			rtp_session->dtmf_data.out_digit_source = rdigit->source;
			rtp_session->dtmf_data.out_digit_last_progress_us = switch_micro_time_now(); /* seed gate */
			rtp_session->dtmf_data.out_digit_packet[0] = (unsigned char) switch_char_to_rfc2833(rdigit->digit);
			rtp_session->dtmf_data.out_digit_packet[1] = 13;
			rtp_session->dtmf_data.out_digit_packet[2] = (unsigned char) (rtp_session->dtmf_data.out_digit_sub_sofar >> 8);
			rtp_session->dtmf_data.out_digit_packet[3] = (unsigned char) rtp_session->dtmf_data.out_digit_sub_sofar;

			if (switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_USE_MILLISECONDS_PER_PACKET) && rtp_session->rtp_bugs & RTP_BUG_ADJUST_DTMF_TIMESTAMPS) {

				if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] &&
						(rtp_session->write_timer.samplecount - rtp_session->last_write_samplecount) > rtp_session->samples_per_interval) {
					gap_samples = rtp_session->write_timer.samplecount - rtp_session->last_write_samplecount - rtp_session->samples_per_interval;
#ifdef DEBUG_2833
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "DTMF: gap from last RTP write timestamp: %u samples\n", gap_samples);
#endif
				}

				gap_ms = (unsigned) ((switch_micro_time_now() - rtp_session->last_write_timestamp)) / 1000;
				if (!rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] && gap_ms > (rtp_session->ms_per_packet * 2)) {
					gap_samples = gap_ms * rtp_session->samples_per_second / 1000;
#ifdef DEBUG_2833
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "DTMF: gap from last RTP write timestamp: %u ms, %u samples\n", gap_ms, gap_samples);
#endif
				}

				rtp_session->last_write_timestamp = switch_micro_time_now();
			}

			rtp_session->dtmf_data.timestamp_dtmf = rtp_session->last_write_ts + samples + gap_samples;
			rtp_session->last_write_ts = rtp_session->dtmf_data.timestamp_dtmf;

			if (rtp_session->rtp_bugs & RTP_BUG_SEND_NORMALISED_TIMESTAMPS) {
				{
					uint32_t ts = normalised_ts_get_next(rtp_session);
					shift = rdigit->duration;
					new_ts = ts + shift + gap_samples;
#if DEBUG_RTP
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: NORM ts: %u shift by %u (gap: %u) to %u (RFC 2833, START) %p/%p\n", ts, shift, gap_samples, new_ts, (void*)rtp_session->session, (void*)rtp_session);
#endif
					// Have to commit new_ts minus one packet, for get_next to return  new_ts
					normalised_ts_commit(rtp_session, new_ts - (samples ? samples : 160));
					normalised_ts_commit_dtmf_ts(rtp_session, ts);
				}
				rtp_session->flags[SWITCH_RTP_FLAG_RESET] = 0;

				wrote = switch_rtp_write_manual(rtp_session,
						rtp_session->dtmf_data.out_digit_packet,
						4,
						rtp_session->rtp_bugs & RTP_BUG_CISCO_SKIP_MARK_BIT_2833 ? 0 : 1,
						rtp_session->te, normalised_ts_get_dtmf_ts(rtp_session) + gap_samples, &flags);


				rtp_session->stats.outbound.raw_bytes += wrote;
				rtp_session->stats.outbound.dtmf_packet_count++;

				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Send start packet for [%c] ts=%u dur=%d/%d/%d seq=%d lw=%u\n",
						rtp_session->dtmf_data.out_digit,
						normalised_ts_get_dtmf_ts(rtp_session),
						rtp_session->dtmf_data.out_digit_sofar,
						rtp_session->dtmf_data.out_digit_sub_sofar, rtp_session->dtmf_data.out_digit_dur, rtp_session->seq, rtp_session->last_write_ts);
			} else {
				rtp_session->flags[SWITCH_RTP_FLAG_RESET] = 0;

				wrote = switch_rtp_write_manual(rtp_session,
						rtp_session->dtmf_data.out_digit_packet,
						4,
						rtp_session->rtp_bugs & RTP_BUG_CISCO_SKIP_MARK_BIT_2833 ? 0 : 1,
						rtp_session->te, rtp_session->dtmf_data.timestamp_dtmf, &flags);


				if (wrote > 0) {
					rtp_session->stats.outbound.raw_bytes += wrote;
					rtp_session->stats.outbound.dtmf_packet_count++;
				}

				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Send start packet for [%c] ts=%u dur=%d/%d/%d seq=%d lw=%u\n",
						rtp_session->dtmf_data.out_digit,
						rtp_session->dtmf_data.timestamp_dtmf,
						rtp_session->dtmf_data.out_digit_sofar,
						rtp_session->dtmf_data.out_digit_sub_sofar, rtp_session->dtmf_data.out_digit_dur, rtp_session->seq, rtp_session->last_write_ts);
			}
			free(rdigit);
		}
	}
}

SWITCH_DECLARE(void) rtp_flush_read_buffer(switch_rtp_t *rtp_session, switch_rtp_flush_t flush)
{

	if (rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] ||
		rtp_session->flags[SWITCH_RTP_FLAG_UDPTL]) {
		return;
	}


	if (switch_rtp_ready(rtp_session)) {
		rtp_session->flags[SWITCH_RTP_FLAG_RESET] = 1;
		rtp_session->flags[SWITCH_RTP_FLAG_FLUSH] = 1;
		reset_jitter_seq(rtp_session);

		switch (flush) {
		case SWITCH_RTP_FLUSH_STICK:
			switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_STICKY_FLUSH);
			break;
		case SWITCH_RTP_FLUSH_UNSTICK:
			switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_STICKY_FLUSH);
			break;
		default:
				break;
		}
	}
}

static int jb_valid(switch_rtp_t *rtp_session)
{
	if (rtp_session->ice.ice_user) {
		if (!rtp_session->ice.ready && rtp_session->ice.rready) {
			return 0;
		}
	}

	if (rtp_session->dtls && rtp_session->dtls->state != DS_READY) {
		return 0;
	}

	return 1;
}


static switch_size_t do_flush(switch_rtp_t *rtp_session, int force, switch_size_t bytes_in)
{
	int was_blocking = 0;
	switch_size_t bytes;
	switch_size_t bytes_out = 0;

	if (!switch_rtp_ready(rtp_session)) {
		return 0;
	}

	reset_jitter_seq(rtp_session);

	if (!force) {
		if ((rtp_session->jb && !rtp_session->pause_jb && jb_valid(rtp_session)) ||
			rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] ||
			rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] ||
			rtp_session->flags[SWITCH_RTP_FLAG_DTMF_ON]
			) {
			return bytes_in;
		}
	}

	READ_INC(rtp_session);

	if (switch_rtp_ready(rtp_session) ) {

		if (rtp_session->jb && !rtp_session->pause_jb && jb_valid(rtp_session)) {
			//switch_jb_reset(rtp_session->jb);
			bytes_out = bytes_in;
			goto end;
		}

		if (rtp_session->vbw) {
			switch_jb_reset(rtp_session->vbw);
		}

		if (rtp_session->vb) {
			//switch_jb_reset(rtp_session->vb);
			bytes_out = bytes_in;
			goto end;
		}

		if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_READ]) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session),
							  SWITCH_LOG_CONSOLE, "%s FLUSH\n",
							  rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName"
							  );
		}

		if (!rtp_session->flags[SWITCH_RTP_FLAG_NOBLOCK]) {
			was_blocking = 1;
			switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_NOBLOCK);
			switch_socket_opt_set(rtp_session->sock_input, SWITCH_SO_NONBLOCK, TRUE);
		}

		// before processing/flushing packets, if current packet is rfc2833, handle it (else it would be lost)
		if (bytes_in > rtp_header_len && rtp_session->last_rtp_hdr.version == 2 && rtp_session->last_rtp_hdr.pt == rtp_session->recv_te) {
		    int do_cng = 0;
#ifdef DEBUG_2833
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "*** Handling current RTP packet before flushing. seq=%u ***\n", ntohs(rtp_session->last_rtp_hdr.seq));
#endif
		    handle_rfc2833(rtp_session, bytes_in, &do_cng);
		}

		do {
			if (switch_rtp_ready(rtp_session)) {
				bytes = sizeof(rtp_msg_t);
				switch_socket_recvfrom(rtp_session->from_addr, rtp_session->sock_input, 0, (void *) &rtp_session->recv_msg, &bytes);

				if (bytes) {
					int do_cng = 0;

					/* Flushed datagrams skip source admission; only the current remote counts as activity. */
					if (rtp_session->media_timeout && switch_cmp_addr(rtp_session->from_addr, rtp_session->remote_addr, SWITCH_FALSE)) {
						rtp_session->last_media = switch_micro_time_now();
					}

					/* Make sure to handle RFC2833 packets, even if we're flushing the packets */
					if (bytes > rtp_header_len && rtp_session->recv_msg.header.version == 2 && rtp_session->recv_msg.header.pt == rtp_session->recv_te) {
						rtp_session->last_rtp_hdr = rtp_session->recv_msg.header;
						handle_rfc2833(rtp_session, bytes, &do_cng);
#ifdef DEBUG_2833
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "*** RTP packet handled in flush loop %d ***\n", do_cng);
#endif
					}

					rtp_session->stats.inbound.raw_bytes += bytes;
					rtp_session->stats.inbound.flush_packet_count++;
					rtp_session->stats.inbound.packet_count++;
				}
			} else {
				break;
			}
		} while (bytes > 0);

#ifdef DEBUG_2833
        if (flushed) {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "*** do_flush: total flushed packets: %ld ***\n",(long)flushed);
        }
#endif


		if (was_blocking && switch_rtp_ready(rtp_session)) {
			switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_NOBLOCK);
			switch_socket_opt_set(rtp_session->sock_input, SWITCH_SO_NONBLOCK, FALSE);
		}


		if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && rtp_session->session) {
			//int type = 1; // sum flags: 1 encoder; 2; decoder
			//switch_core_media_codec_control(rtp_session->session, SWITCH_MEDIA_TYPE_VIDEO, SWITCH_IO_READ, SCC_VIDEO_RESET, SCCT_INT, (void *)&type, NULL, NULL);
			switch_core_session_request_video_refresh(rtp_session->session);
		}
	}

 end:

	READ_DEC(rtp_session);

	return bytes_out;
}

static switch_bool_t rtp_payload_is_negotiated(switch_rtp_t *rtp_session, switch_payload_t pt, payload_map_t **pmapP)
{
	payload_map_t *pmap;
	switch_bool_t ok = SWITCH_TRUE;

	if (pmapP) {
		*pmapP = NULL;
	}

	if (!(rtp_session->pmaps && *rtp_session->pmaps)) {
		return SWITCH_TRUE;
	}

	ok = SWITCH_FALSE;
	switch_mutex_lock(rtp_session->flag_mutex);

	for (pmap = *rtp_session->pmaps; pmap && pmap->allocated; pmap = pmap->next) {
		if (!pmap->negotiated) {
			continue;
		}

		if (pt == pmap->pt) {
			ok = SWITCH_TRUE;
			if (pmapP) {
				*pmapP = pmap;
			}
			break;
		}
	}
	switch_mutex_unlock(rtp_session->flag_mutex);

	return ok;
}

static switch_bool_t rtp_should_bypass_audio_jb(switch_rtp_t *rtp_session)
{
	switch_payload_t pt;

	if (!rtp_session->has_rtp ||
		rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] ||
		rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] ||
		rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] ||
		!rtp_session->flags[SWITCH_RTP_FLAG_BUNDLE_ACCEPT_ANY_PT]) {
		return SWITCH_FALSE;
	}

	pt = rtp_session->last_rtp_hdr.pt;

	if (pt == 13 || pt == rtp_session->recv_te || pt == rtp_session->cng_pt) {
		return SWITCH_FALSE;
	}

	return rtp_payload_is_negotiated(rtp_session, pt, NULL) ? SWITCH_FALSE : SWITCH_TRUE;
}

static int check_recv_payload(switch_rtp_t *rtp_session)
{
	return (rtp_session->rtp_bugs & RTP_BUG_ACCEPT_ANY_PAYLOAD) ||
		rtp_payload_is_negotiated(rtp_session, rtp_session->last_rtp_hdr.pt, NULL) ? 1 : 0;
}

static int get_recv_payload(switch_rtp_t *rtp_session)
{
	int r = -1;

	if (rtp_session->pmaps && *rtp_session->pmaps) {
		payload_map_t *pmap;

		switch_mutex_lock(rtp_session->flag_mutex);

		for (pmap = *rtp_session->pmaps; pmap && pmap->allocated; pmap = pmap->next) {
			if (pmap->negotiated) {
				r = pmap->pt;
				break;
			}
		}
		switch_mutex_unlock(rtp_session->flag_mutex);
	}

	return r;
}

static void switch_rtp_inject_dos_alert_log(switch_rtp_t *rtp_session, switch_rtp_inject_dos_packet_t *packet, switch_time_t now)
{
	char host[100] = { 0 };

	if (!packet->last_alert_log || now - packet->last_alert_log >= 1000000) {
		switch_print_host(packet->last_address, host, sizeof(host));
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
							"Inject DoS of %s packets detected! PPS: [%u] (last packet from: [%s])\n",
								packet->name, packet->pps, host);

		packet->last_alert_log = now;
	}

	return;
}

#define INJECT_DOS_PPS_RTP_ALERT_THRESHOLD 40000 /* accounts with a surplus for high res, high fps VP8 video */
#define INJECT_DOS_PPS_OTHER_ALERT_THRESHOLD 250
#define INJECT_DOS_PPS_STUN_REJECT_THRESHOLD 500 /* we don't expect more STUN packets arrving within a second */

static inline void switch_rtp_inject_dos_wipe_recv_msg(switch_rtp_t *rtp_session, switch_size_t *bytes)
{
	memset(&rtp_session->recv_msg, 0, sizeof(rtp_session->recv_msg));
	*bytes = 0;

	return;
}

/* Count one datagram of a category. Fixed work and no clock read: the one-second windows
 * are opened and closed by switch_rtp_inject_dos_tick() once per receive call. */
static void switch_rtp_inject_dos_check(switch_rtp_t *rtp_session, switch_rtp_inject_dos_packet_t *packet)
{
	if (!packet->pps) {
		/* First datagram after an idle window: the rate follows the count until a full window
		 * has passed, and the window opens at the next maintenance. */
		packet->init = 1;
		packet->ts = 0;
	}

	if (packet->count < UINT32_MAX) {
		packet->count++;
	}

	if (packet->init) {
		packet->pps = packet->count;
	}

	switch_cp_addr(packet->last_address, rtp_session->from_addr);
	rtp_session->inject_dos.maintain = 1;

	return;
}

/* Advance one category's window to now. Returns whether the category is still active. */
static switch_bool_t switch_rtp_inject_dos_window(switch_rtp_inject_dos_packet_t *packet, switch_time_t now)
{
	if (!packet->count && !packet->pps) {
		packet->init = 0;
		packet->ts = 0;
		return SWITCH_FALSE;
	}

	if (!packet->ts || now < packet->ts) {
		packet->ts = now;
	} else if (now - packet->ts >= 1000000) {
		packet->pps = packet->count;
		packet->count = 0;
		packet->init = 0;
		packet->ts = now;
	}

	return SWITCH_TRUE;
}

static inline void switch_rtp_inject_auto_adj_lru_unlink(switch_rtp_inject_dos_packet_t *packet, switch_rtp_inject_auto_adj_source_t *src)
{
	if (src->lru_prev) {
		src->lru_prev->lru_next = src->lru_next;
	} else {
		packet->lru_head = src->lru_next;
	}

	if (src->lru_next) {
		src->lru_next->lru_prev = src->lru_prev;
	} else {
		packet->lru_tail = src->lru_prev;
	}

	src->lru_prev = NULL;
	src->lru_next = NULL;
}

static inline void switch_rtp_inject_auto_adj_lru_append_tail(switch_rtp_inject_dos_packet_t *packet, switch_rtp_inject_auto_adj_source_t *src)
{
	src->lru_prev = packet->lru_tail;
	src->lru_next = NULL;

	if (packet->lru_tail) {
		packet->lru_tail->lru_next = src;
	} else {
		packet->lru_head = src;
	}

	packet->lru_tail = src;
}

static inline uint32_t switch_rtp_inject_auto_adj_home(const switch_rtp_inject_auto_adj_table_t *table, const char *key)
{
	uint32_t h = 2166136261U ^ table->seed;
	size_t i;

	/* Only the part of the key an entry can hold, as compared below. */
	for (i = 0; i < sizeof(((switch_rtp_inject_auto_adj_source_t *)0)->key) - 1 && key[i]; i++) {
		h ^= (unsigned char)key[i];
		h *= 16777619U;
	}

	h ^= h >> 16;
	h *= 0x85ebca6bU;
	h ^= h >> 13;
	h *= 0xc2b2ae35U;
	h ^= h >> 16;

	return h & (RTP_AUTO_ADJ_SOURCE_SLOTS - 1);
}

static switch_rtp_inject_auto_adj_table_t *switch_rtp_inject_auto_adj_table_new(switch_memory_pool_t *pool)
{
	switch_rtp_inject_auto_adj_table_t *table = switch_core_alloc(pool, sizeof(*table));
	int i;

	if (!table) {
		return NULL;
	}

	for (i = RTP_AUTO_ADJ_SOURCES_MAX - 1; i >= 0; i--) {
		table->entries[i].lru_next = table->free_list;
		table->free_list = &table->entries[i];
	}

	table->seed = ((uint32_t)switch_rand() << 16) ^ (uint32_t)switch_rand();

	return table;
}

/* Finds a tracked source, or with insert set, starts tracking it. NULL when it is not tracked
 * and, for an insert, when every entry is in use or its probe slots are all taken. */
static switch_rtp_inject_auto_adj_source_t *switch_rtp_inject_auto_adj_find(switch_rtp_inject_dos_packet_t *packet,
	const char *src_host, switch_bool_t insert)
{
	switch_rtp_inject_auto_adj_table_t *table = packet->auto_adj_sources;
	switch_rtp_inject_auto_adj_source_t *src;
	uint32_t home, i, slot;
	int free_slot = -1;

	if (!table) {
		return NULL;
	}

	home = switch_rtp_inject_auto_adj_home(table, src_host);

	for (i = 0; i < RTP_AUTO_ADJ_SOURCE_PROBES; i++) {
		uint16_t value;

		slot = (home + i) & (RTP_AUTO_ADJ_SOURCE_SLOTS - 1);
		value = table->slots[slot];

		if (value == RTP_AUTO_ADJ_SLOT_EMPTY) {
			if (free_slot < 0) {
				free_slot = (int)slot;
			}
			break;
		}

		if (value == RTP_AUTO_ADJ_SLOT_TOMBSTONE) {
			if (free_slot < 0) {
				free_slot = (int)slot;
			}
			continue;
		}

		src = &table->entries[value - 1];
		if (!strncmp(src->key, src_host, sizeof(src->key) - 1)) {
			return src;
		}
	}

	if (!insert || free_slot < 0 || !table->free_list) {
		return NULL;
	}

	src = table->free_list;
	table->free_list = src->lru_next;
	memset(src, 0, sizeof(*src));
	switch_copy_string(src->key, src_host, sizeof(src->key));
	src->slot = (uint16_t)free_slot;
	table->slots[free_slot] = (uint16_t)(src - table->entries) + 1;
	switch_rtp_inject_auto_adj_lru_append_tail(packet, src);
	packet->auto_adj_sources_count++;

	return src;
}

static void switch_rtp_inject_auto_adj_remove(switch_rtp_inject_dos_packet_t *packet, switch_rtp_inject_auto_adj_source_t *src)
{
	switch_rtp_inject_auto_adj_table_t *table = packet->auto_adj_sources;
	uint32_t slot = src->slot, i;

	switch_rtp_inject_auto_adj_lru_unlink(packet, src);
	table->slots[slot] = RTP_AUTO_ADJ_SLOT_TOMBSTONE;

	/* A tombstone followed by an empty slot ends no live probe sequence, so it can be emptied,
	 * and so can the tombstones before it; at most one probe span is walked. */
	for (i = 0; i < RTP_AUTO_ADJ_SOURCE_PROBES; i++) {
		uint32_t next = (slot + 1) & (RTP_AUTO_ADJ_SOURCE_SLOTS - 1);

		if (table->slots[slot] != RTP_AUTO_ADJ_SLOT_TOMBSTONE || table->slots[next] != RTP_AUTO_ADJ_SLOT_EMPTY) {
			break;
		}

		table->slots[slot] = RTP_AUTO_ADJ_SLOT_EMPTY;
		slot = (slot - 1) & (RTP_AUTO_ADJ_SOURCE_SLOTS - 1);
	}

	src->lru_next = table->free_list;
	table->free_list = src;
	packet->auto_adj_sources_count--;
}

/* Counts a datagram from a source outside the SDP address while the opt-in learning window is
 * open; TRUE when it is to be rejected. A source that cannot be tracked is rejected rather than
 * admitted uncounted, and no tracked source is evicted to make room. */
static switch_bool_t switch_rtp_inject_auto_adj_check(switch_rtp_t *rtp_session, switch_rtp_inject_dos_packet_t *packet,
	const char *src_host, switch_time_t now)
{
	switch_rtp_inject_auto_adj_source_t *src = switch_rtp_inject_auto_adj_find(packet, src_host, SWITCH_TRUE);

	if (!src) {
		packet->auto_adj_untracked++;

		return SWITCH_TRUE;
	}

	if (src != packet->lru_tail) {
		switch_rtp_inject_auto_adj_lru_unlink(packet, src);
		switch_rtp_inject_auto_adj_lru_append_tail(packet, src);
	}

	src->last_seen = now;

	if (!src->ts) {
		src->ts = now;
	}

	if (!src->pppt) {
		src->init = 1;
		src->ts = now;
	}

	src->count++;

	if (now - src->ts >= switch_rtp_inject_ptime_us(rtp_session)) {
		src->pppt = src->count;
		src->count = 0;
		src->init = 0;
		src->ts = now;
	}

	if (src->init) {
		src->pppt = src->count;
	}

	return src->pppt >= rtp_session->inject_dos.packet_not_advertised_reject_thr ? SWITCH_TRUE : SWITCH_FALSE;
}

/* The packet time in microseconds. ms_per_packet holds milliseconds after a creation with
 * SWITCH_RTP_FLAG_USE_MILLISECONDS_PER_PACKET and microseconds after an interval change, with the
 * flag still set, so the unit is recorded where each value is written. */
static inline switch_time_t switch_rtp_inject_ptime_us(switch_rtp_t *rtp_session)
{
	return rtp_session->inject_dos.ptime_us;
}

/* A whole decimal number in [0, max]: digits only, no sign, spaces or fraction. */
static switch_bool_t switch_rtp_parse_config_uint(const char *str, uint32_t max, uint32_t *value)
{
	uint64_t v = 0;
	const char *p;

	if (zstr(str)) {
		return SWITCH_FALSE;
	}

	for (p = str; *p; p++) {
		if (*p < '0' || *p > '9') {
			return SWITCH_FALSE;
		}

		v = v * 10 + (uint64_t)(*p - '0');

		if (v > max) {
			return SWITCH_FALSE;
		}
	}

	*value = (uint32_t)v;

	return SWITCH_TRUE;
}

/* Reads the learning-window settings, once, before the session is published; changing the
 * channel variables later has no effect on the session. Both apply to RTP learning on calls
 * without ICE while the auto-adjust window is open:
 *
 * rtp_auto_adjustment_wait_for_advertised_ms: whole milliseconds, 0..4294967. A source other than
 * the SDP (advertised) address may still move the media, but the window then stays open until
 * the advertised address sends (the media moves back and the window closes) or this long has
 * passed since the latest move.
 *
 * rtp_packet_not_advertised_reject_threshold: 0, or 5..65535 packets per packet time. A source IP
 * other than the advertised one that reaches this rate is dropped instead of counted toward
 * learning; so is a source the bounded source table cannot track. Needs a packet time.
 *
 * Unset or 0 leaves a feature off. A value that is not valid leaves it off with a warning. An
 * enabled threshold without its source table rejects every untracked source and says so. */
static void switch_rtp_inject_auto_adj_configure(switch_rtp_t *rtp_session, switch_channel_t *channel, switch_bool_t table_fails)
{
	switch_rtp_inject_dos_packet_t *packet = &rtp_session->inject_dos.rtp;
	const char *var;
	uint32_t value;

	rtp_session->autoadj_wait_for_advertised_interval = 0;
	rtp_session->inject_dos.packet_not_advertised_reject_thr = 0;
	packet->auto_adj_sources = NULL;
	packet->lru_head = NULL;
	packet->lru_tail = NULL;
	packet->auto_adj_sources_count = 0;
	packet->auto_adj_untracked = 0;

	if (!channel) {
		return;
	}

	if (!zstr(var = switch_channel_get_variable(channel, "rtp_auto_adjustment_wait_for_advertised_ms"))) {
		if (switch_rtp_parse_config_uint(var, UINT32_MAX / 1000, &value)) {
			rtp_session->autoadj_wait_for_advertised_interval = value * 1000;
		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
				"Ignoring rtp_auto_adjustment_wait_for_advertised_ms [%s]: not a whole number of milliseconds in [0, %u]; "
				"not waiting for the advertised address\n", var, UINT32_MAX / 1000);
		}
	}

	if (!zstr(var = switch_channel_get_variable(channel, "rtp_packet_not_advertised_reject_threshold"))) {
		if (!switch_rtp_parse_config_uint(var, UINT16_MAX, &value) || (value && value < RTP_PACKET_NOT_ADVERTISED_REJECT_THR_MIN)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
				"Ignoring rtp_packet_not_advertised_reject_threshold [%s]: not 0 or a whole number in [%d, %d]; feature not enabled\n",
				var, RTP_PACKET_NOT_ADVERTISED_REJECT_THR_MIN, UINT16_MAX);
		} else if (value && !switch_rtp_inject_ptime_us(rtp_session)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
				"Ignoring rtp_packet_not_advertised_reject_threshold [%s]: the session has no packet time; feature not enabled\n", var);
		} else if (value) {
			rtp_session->inject_dos.packet_not_advertised_reject_thr = (uint16_t)value;
			packet->auto_adj_sources = table_fails ? NULL : switch_rtp_inject_auto_adj_table_new(rtp_session->pool);

			if (!packet->auto_adj_sources) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
					"No source table for rtp_packet_not_advertised_reject_threshold; the learning check rejects every "
					"untracked source outside the SDP address\n");
			}
		}
	}
}

static switch_time_t switch_rtp_inject_auto_adj_age_limit(uint32_t count, switch_time_t ptime_us)
{
	switch_time_t age_limit;
	switch_time_t safe_min;

	if (count <= RTP_AUTO_ADJ_SOURCE_PRESSURE_LOW) {
		age_limit = RTP_AUTO_ADJ_SOURCE_AGE_LIMIT_MAX_US;
	} else if (count >= RTP_AUTO_ADJ_SOURCE_PRESSURE_HIGH) {
		age_limit = RTP_AUTO_ADJ_SOURCE_AGE_LIMIT_MIN_US;
	} else {
		age_limit = (switch_time_t)RTP_AUTO_ADJ_SOURCE_AGE_LIMIT_MAX_US -
			((switch_time_t)(count - RTP_AUTO_ADJ_SOURCE_PRESSURE_LOW) *
			 ((switch_time_t)RTP_AUTO_ADJ_SOURCE_AGE_LIMIT_MAX_US - (switch_time_t)RTP_AUTO_ADJ_SOURCE_AGE_LIMIT_MIN_US)) /
			(RTP_AUTO_ADJ_SOURCE_PRESSURE_HIGH - RTP_AUTO_ADJ_SOURCE_PRESSURE_LOW);
	}

	safe_min = ptime_us * RTP_AUTO_ADJ_SOURCE_AGE_LIMIT_PTIME_FACTOR;
	if (safe_min > age_limit) {
		age_limit = safe_min;
	}

	return age_limit;
}

/* Removes up to RTP_AUTO_ADJ_SOURCE_EXPIRE_PER_STEP sources, oldest first. */
static void switch_rtp_inject_auto_adj_cleanup(switch_rtp_inject_dos_packet_t *packet, switch_time_t ptime_us, switch_time_t now)
{
	switch_rtp_inject_auto_adj_source_t *src;
	switch_time_t age_limit;
	int expired;

	if (!packet->auto_adj_sources || packet->auto_adj_sources_count == 0) {
		return;
	}

	/* The age limit is taken from the occupancy at the start of the pass. */
	age_limit = switch_rtp_inject_auto_adj_age_limit(packet->auto_adj_sources_count, ptime_us);

	for (expired = 0; expired < RTP_AUTO_ADJ_SOURCE_EXPIRE_PER_STEP && (src = packet->lru_head) != NULL; expired++) {
		if (now - src->last_seen <= age_limit) {
			break;
		}

		switch_rtp_inject_auto_adj_remove(packet, src);
	}
}

static void switch_rtp_inject_dos_maintain(switch_rtp_t *rtp_session, switch_time_t now)
{
	switch_rtp_inject_dos_t *dos = &rtp_session->inject_dos;
	struct {
		switch_rtp_inject_dos_packet_t *packet;
		uint32_t alert_threshold;
	} categories[] = {
		{ &dos->rtp, INJECT_DOS_PPS_RTP_ALERT_THRESHOLD },
		{ &dos->rtcp, INJECT_DOS_PPS_OTHER_ALERT_THRESHOLD },
		{ &dos->dtls, INJECT_DOS_PPS_OTHER_ALERT_THRESHOLD },
		{ &dos->stun, INJECT_DOS_PPS_OTHER_ALERT_THRESHOLD },
		{ &dos->unknown, INJECT_DOS_PPS_OTHER_ALERT_THRESHOLD }
	};
	switch_bool_t active = SWITCH_FALSE;
	size_t i;

	dos->maintenance_runs++;

	if (dos->maintain) {
		for (i = 0; i < sizeof(categories) / sizeof(categories[0]); i++) {
			if (switch_rtp_inject_dos_window(categories[i].packet, now)) {
				active = SWITCH_TRUE;
			}

			if (categories[i].packet->pps > categories[i].alert_threshold) {
				switch_rtp_inject_dos_alert_log(rtp_session, categories[i].packet, now);
			}
		}

		dos->maintain = active ? 1 : 0;
	}

	if (dos->packet_not_advertised_reject_thr >= RTP_PACKET_NOT_ADVERTISED_REJECT_THR_MIN) {
		switch_rtp_inject_auto_adj_cleanup(&dos->rtp, switch_rtp_inject_ptime_us(rtp_session), now);
	}
}

/* Runs where a receive pass finishes its admission checks, whatever it read: accepted,
 * rejected or nothing, and on the retry-limit exit. Ordinary media with no rejected traffic and
 * no tracked learning sources costs two tests here; otherwise one clock sample serves every
 * category. */
static inline switch_bool_t switch_rtp_inject_dos_due(switch_rtp_t *rtp_session)
{
	return (rtp_session->inject_dos.maintain || rtp_session->inject_dos.rtp.auto_adj_sources_count) ? SWITCH_TRUE : SWITCH_FALSE;
}

static inline void switch_rtp_inject_dos_tick(switch_rtp_t *rtp_session)
{
	if (switch_rtp_inject_dos_due(rtp_session)) {
		switch_rtp_inject_dos_maintain(rtp_session, rtp_session->inject_dos.clock_pin ?
			rtp_session->inject_dos.clock_pin : switch_micro_time_now());
	}
}

static switch_bool_t rtp_is_remote_address_advertised_host(switch_rtp_t *rtp_session, const char *tx_host)
{
	return (!zstr(rtp_session->remote_host_str) && !strcasecmp(rtp_session->remote_host_str, tx_host));
}

#define return_cng_frame() do_cng = 1; goto timer_check

/* Charges one rejected datagram to the current public read; true while the read may still
 * read the socket for another datagram. */
static inline switch_bool_t rtp_read_reject_charge(switch_rtp_t *rtp_session)
{
	if (rtp_session->inject_dos.read_rejects_left) rtp_session->inject_dos.read_rejects_left--;
	return rtp_session->inject_dos.read_rejects_left ? SWITCH_TRUE : SWITCH_FALSE;
}

static switch_status_t read_rtp_packet(switch_rtp_t *rtp_session, switch_size_t *bytes, switch_frame_flag_t *flags,
									   payload_map_t **pmapP, switch_status_t poll_status, switch_bool_t return_jb_packet,
									   switch_bool_t *retry_rejected)
{
	switch_status_t status = SWITCH_STATUS_FALSE;
	uint32_t ts = 0;
	unsigned char *b = NULL;
	int sync = 0;
	switch_time_t now;
	switch_size_t xcheck_jitter = 0;
	int tries = 0;
	int block = 0;
	int accelerate = 0;
	int rejected_packets = 0; /* this call rejected a datagram */
	int pass_rejected = 0;    /* this pass ended empty after rejecting datagrams */
	int resume_wait = 0;
	switch_time_t block_deadline = 0; /* end of the current blocking wait */

	switch_assert(bytes);

	if (rtp_session->session) {
		accelerate = switch_channel_var_true(switch_core_session_get_channel(rtp_session->session), "rtp_jitter_buffer_accelerate") ? 1 : 0;
	}

 more:

	/* A blocking wait that a rejected datagram woke is not a retry: it goes on waiting until the
	 * same deadline, so a flood can neither run the retries out (and reset the jitter buffer)
	 * nor make the wait longer than an unflooded one. */
	resume_wait = pass_rejected && block && block_deadline && switch_time_now() < block_deadline;
	if (!resume_wait) {
		tries++;
	}
	pass_rejected = 0;

	if (tries > 20 && (!accelerate || tries > 100)) {
		if (rtp_session->jb && !rtp_session->pause_jb && jb_valid(rtp_session)) {
			switch_jb_reset(rtp_session->jb);
		}
		rtp_session->punts++;
		rtp_session->clean = 0;
		*bytes = 0;
		/* Datagrams counted before the retries ran out still need their window serviced. */
		switch_rtp_inject_dos_tick(rtp_session);
		return SWITCH_STATUS_BREAK;
	}

	if (block) {
		int to = 20000;
		int fdr = 0;

		if (resume_wait) {
			to = (int) (block_deadline - switch_time_now());
			if (to < 0) to = 0;
		} else {
			if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
				to = 100000;
			} else {
				if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] && rtp_session->timer.interval) {
					to = rtp_session->timer.interval * 1000;
				}
			}
			block_deadline = switch_time_now() + to;
		}

		poll_status = switch_poll(rtp_session->read_pollfd, 1, &fdr, to);

		if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] && rtp_session->timer.interval) {
			switch_core_timer_sync(&rtp_session->timer);
		}

		if (rtp_session->session) {
			switch_ivr_parse_all_messages(rtp_session->session);
		}

		block = 0;
	}

	*bytes = sizeof(rtp_msg_t);
	sync = 0;

	rtp_session->has_rtp = 0;
	rtp_session->has_ice = 0;
	rtp_session->has_rtcp = 0;
	rtp_session->has_dtls = 0;

	switch_mutex_lock(rtp_session->ice_mutex);
	if (rtp_session->dtls) {
		rtp_session->dtls->bytes = 0;
		rtp_session->dtls->data = NULL;
	}

	switch_mutex_unlock(rtp_session->ice_mutex);

	memset(&rtp_session->last_rtp_hdr, 0, sizeof(rtp_session->last_rtp_hdr));

	/* A post-timer retry must retain the pre-read fork snapshot. */
	if (rtp_session->fork.fork_rx.active && !(retry_rejected && *retry_rejected)) {
		// To apply media bug modification to fork stream
		// get the last read frame data instead
		if (rtp_session->last_poll_status == SWITCH_STATUS_SUCCESS)  {
			switch_size_t last_datalen = 0;
			rtp_session->last_recv_msg = rtp_session->recv_msg;
			if (switch_core_session_get_fork_read_frame_data(rtp_session->session, (void*) &rtp_session->last_recv_msg.body
				, (sizeof(rtp_session->last_recv_msg.body) / sizeof(rtp_session->last_recv_msg.body[0])), &last_datalen) == SWITCH_STATUS_SUCCESS) {
				switch_frame_t *saved_frame = NULL;
				if (switch_core_session_get_fork_read_frame(rtp_session->session, &saved_frame) == SWITCH_STATUS_SUCCESS && saved_frame) {
					rtp_session->last_recv_msg.header.pt = saved_frame->payload;
					switch_frame_free(&saved_frame);
				}
				// The last frame size should have a minimum header length
				if (rtp_session->last_recv_bytes >= rtp_header_len) {
					rtp_session->last_recv_bytes = rtp_header_len + last_datalen;
				}
			} else {
				rtp_session->last_recv_bytes = 0;
			}
			rtp_session->last_recv_msg.ebody = NULL;
		} else {
			rtp_session->last_recv_bytes = 0;
		}
		rtp_session->last_poll_status = poll_status;
	}

	if (retry_rejected) *retry_rejected = SWITCH_FALSE;

	recv_again:
	/* Re-read after the previous fork frame was saved so skipped packets cannot overwrite it. */
	*bytes = sizeof(rtp_msg_t);
	rtp_session->has_rtp = 0;
	rtp_session->has_ice = 0;
	rtp_session->has_rtcp = 0;
	rtp_session->has_dtls = 0;
	memset(&rtp_session->last_rtp_hdr, 0, sizeof(rtp_session->last_rtp_hdr));

	if (rejected_packets) {
		/* A rejected DTLS record must not stay attached to the next datagram. */
		switch_mutex_lock(rtp_session->ice_mutex);
		if (rtp_session->dtls) {
			rtp_session->dtls->bytes = 0;
			rtp_session->dtls->data = NULL;
		}
		switch_mutex_unlock(rtp_session->ice_mutex);
	}

	/* Once the public read has used its reject budget it takes nothing more from the socket. */
	if (poll_status == SWITCH_STATUS_SUCCESS && rtp_session->inject_dos.read_rejects_left) {
		status = switch_socket_recvfrom(rtp_session->from_addr, rtp_session->sock_input, 0, (void *) &rtp_session->recv_msg, bytes);
	} else {
		*bytes = 0;
	}

	if (*bytes) {
		b = (unsigned char *) &rtp_session->recv_msg;

		/* version 2 probably rtp */
		rtp_session->has_rtp = (rtp_session->recv_msg.header.version == 2);

		if ((*b >= 20) && (*b <= 64)) {
			switch_mutex_lock(rtp_session->ice_mutex);
			if (rtp_session->dtls) {
				rtp_session->dtls->bytes = *bytes;
				rtp_session->dtls->data = (void *) &rtp_session->recv_msg;
			}

			switch_mutex_unlock(rtp_session->ice_mutex);

			rtp_session->has_dtls = 1;
			rtp_session->has_ice = 0;
			rtp_session->has_rtp = 0;
			rtp_session->has_rtcp = 0;
		} else if (*b == 0 || *b == 1) {
			rtp_session->has_ice = 1;
			rtp_session->has_rtp = 0;
			rtp_session->has_rtcp = 0;
			rtp_session->has_dtls = 0;
		} else {
			if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
				switch(rtp_session->recv_msg.header.pt) {
				case 64:        //  192 Full INTRA-frame request.
				case 72:        //  200 Sender report.
				case 73:        //  201 Receiver report.
				case 74:        //  202 Source description.
				case 75:        //  203 Goodbye.
				case 76:        //  204 Application-defined.
				case 77:        //  205 Transport layer FB message.
				case 78:        //  206 Payload-specific FB message.
				case 79:        //  207 Extended report.
					rtp_session->has_rtcp = 1;
					rtp_session->has_rtp = 0;
					rtp_session->has_ice = 0;
					rtp_session->has_dtls = 0;
					break;
				default:
					if (rtp_session->rtcp_recv_msg_p && rtp_session->rtcp_recv_msg_p->header.version == 2 &&
						rtp_session->rtcp_recv_msg_p->header.type > 199 && rtp_session->rtcp_recv_msg_p->header.type < 208) {
						rtp_session->has_rtcp = 1;
						rtp_session->has_rtp = 0;
						rtp_session->has_ice = 0;
						rtp_session->has_dtls = 0;
					}
					break;
				}
			}
		}

		if (!rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] &&
			((!using_ice(rtp_session) && !(rtp_session->rtp_bugs & RTP_BUG_ACCEPT_ANY_PACKETS)) || using_ice(rtp_session))) {

			if (!switch_cmp_addr(rtp_session->from_addr, rtp_session->remote_addr, SWITCH_FALSE)) {
				/* got packet which seems to not belong to us, let's make more checks */
				switch_rtp_inject_dos_packet_t *packet = NULL;

				if ((rtp_session->has_rtp || rtp_session->has_rtcp) && !switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_AUTOADJ)) {
					/* it's RTP or RTCP (rtcpmux) packet and we aren't in auto-adjustment window anymore. Ignore it! */
					if (rtp_session->has_rtp && rtp_session->ice.ice_user) {
						/* The packet is dropped, but media arriving from a known candidate is still
						 * evidence for an authenticated mid-call nomination of that candidate. */
						switch_mutex_lock(rtp_session->ice_mutex);
						ice_track_inbound_media_candidate(&rtp_session->ice, rtp_session->from_addr);
						switch_mutex_unlock(rtp_session->ice_mutex);
					}
					packet = rtp_session->has_rtp ? &rtp_session->inject_dos.rtp : &rtp_session->inject_dos.rtcp;
					switch_rtp_inject_dos_check(rtp_session, packet);
					goto inject_dos_reject;
				}

				if (rtp_session->has_dtls && using_ice(rtp_session)) {
					/* do_dtls() decides which tuples may feed the DTLS association: the current and
					 * nominated ones, and the previous tuple for a bounded time after an ICE restart,
					 * which is no longer on the candidate list. */
					rtp_note_admitted_activity(rtp_session);
					goto done_inject_dos_checks;
				}

				if (rtp_session->has_ice && using_ice(rtp_session)) {
						/**
						* check if this packet is being sourced from any of the ICE candidate,
						* which currently exists on the ICE cand list.
						* Accept it if exists.
						**/

					switch_rtp_ice_t *ice = &rtp_session->ice;
					int i = 0;
					char tmp_buf[80] = "";
					const char *from_host = switch_get_addr(tmp_buf, sizeof(tmp_buf), rtp_session->from_addr);
					uint16_t from_port = switch_sockaddr_get_port(rtp_session->from_addr);
					int found = 0;

					switch_mutex_lock(rtp_session->ice_mutex);

					for (i = 0; ice->ice_params && i < ice->ice_params->cand_idx[ice->proto]; i++) {
						if (!strcmp(ice->ice_params->cands[i][ice->proto].con_addr, from_host) &&
							ice->ice_params->cands[i][ice->proto].con_port == from_port) {

							/* this packet is already known legit ICE candidate, accept it! */
							found++;
							break;
						}
					}

					switch_mutex_unlock(rtp_session->ice_mutex);

					if (found) {
						rtp_note_admitted_activity(rtp_session);
						goto done_inject_dos_checks;
					}

						/**
						* this can be malicious packet, but it can be also prflx candidate.
						* Further along the path it's allowed to adjust to prflx candidate,
						* so we can't simply ignore it here.
						* Let's check the rate of those packets and decide.
						**/
					switch_rtp_inject_dos_check(rtp_session, &rtp_session->inject_dos.stun);

					if (rtp_session->inject_dos.stun.pps < INJECT_DOS_PPS_STUN_REJECT_THRESHOLD) {
						rtp_note_admitted_activity(rtp_session);
						goto done_inject_dos_checks;
					}

					goto inject_dos_reject;
				} else if (rtp_session->has_dtls && non_ice_dtls_accepts_foreign_tuple(rtp_session)) {
					rtp_note_admitted_activity(rtp_session);
					goto done_inject_dos_checks;
				} else if (rtp_session->has_dtls || rtp_session->has_ice) {
					/* we don't expect STUN/DTLS if not using ICE. Ignore it! */
					packet = rtp_session->has_dtls ? &rtp_session->inject_dos.dtls : &rtp_session->inject_dos.stun;
					switch_rtp_inject_dos_check(rtp_session, packet);
					goto inject_dos_reject;
				}

				if (!rtp_session->has_rtp && !rtp_session->has_rtcp) {
					/* we don't want any other non-rtp packet at all. Ignore it! */
					switch_rtp_inject_dos_check(rtp_session, &rtp_session->inject_dos.unknown);
					goto inject_dos_reject;
				}
			}

			if (!using_ice(rtp_session) && rtp_session->has_rtp && switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_AUTOADJ) &&
					(rtp_session->inject_dos.packet_not_advertised_reject_thr >= RTP_PACKET_NOT_ADVERTISED_REJECT_THR_MIN ||
					rtp_session->autoadj_wait_for_advertised_interval)) {
				switch_get_addr(rtp_session->from_host_str, sizeof(rtp_session->from_host_str), rtp_session->from_addr);

				/* being in auto-adjustment window, for packets from a source not advertised in SDP, track per-source packets-per-ptime and discard packets from sources exceeding the threshold */
				if (rtp_session->inject_dos.packet_not_advertised_reject_thr >= RTP_PACKET_NOT_ADVERTISED_REJECT_THR_MIN &&
						!rtp_is_remote_address_advertised_host(rtp_session, rtp_session->from_host_str)) {
					/* Per-ptime windows need the time of each packet. */
					switch_time_t learn_now = rtp_session->inject_dos.clock_pin ? rtp_session->inject_dos.clock_pin : switch_micro_time_now();

					if (switch_rtp_inject_auto_adj_check(rtp_session, &rtp_session->inject_dos.rtp, rtp_session->from_host_str, learn_now)) {
						goto inject_dos_reject;
					}
				}
			}
		}

		rtp_note_admitted_activity(rtp_session);

		if (rtp_session->has_rtp || rtp_session->flags[SWITCH_RTP_FLAG_UDPTL]) {
			rtp_session->missed_count = 0;
			switch_cp_addr(rtp_session->rtp_from_addr, rtp_session->from_addr);
		}

		if (rtp_session->has_rtp) {
			int accept_packet = 1;
			rtp_session->last_rtp_hdr = rtp_session->recv_msg.header;

			if (!rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] && !rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] &&
				rtp_session->last_rtp_hdr.pt != 13 &&
				rtp_session->last_rtp_hdr.pt != rtp_session->recv_te &&
				rtp_session->last_rtp_hdr.pt != rtp_session->cng_pt) {

				if (!(rtp_session->flags[SWITCH_RTP_FLAG_BUNDLE_ACCEPT_ANY_PT]) &&
					!(rtp_session->rtp_bugs & RTP_BUG_ACCEPT_ANY_PAYLOAD) &&
					!(rtp_session->rtp_bugs & RTP_BUG_ACCEPT_ANY_PACKETS) && rtp_session->pmaps && *rtp_session->pmaps) {
					payload_map_t *pmap;
					accept_packet = 0;

					switch_mutex_lock(rtp_session->flag_mutex);
					for (pmap = *rtp_session->pmaps; pmap && pmap->allocated; pmap = pmap->next) {

						if (!pmap->negotiated) {
							continue;
						}

						if (rtp_session->last_rtp_hdr.pt == pmap->pt) {
							accept_packet = 1;
							if (pmapP) {
								*pmapP = pmap;
							}
							break;
						}
					}
					switch_mutex_unlock(rtp_session->flag_mutex);
				}

				if (!accept_packet) {
					int fdr = 0;
					switch_status_t rejected_poll_status;

					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1,
									  "Invalid Packet SEQ: %d TS: %d PT:%d ignored\n",
									  ntohs(rtp_session->recv_msg.header.seq), ntohl(rtp_session->last_rtp_hdr.ts), rtp_session->last_rtp_hdr.pt);
					*bytes = 0;
					/* Bound rejection draining to packets already queued. */
					rejected_packets = 1;
					if (rtp_read_reject_charge(rtp_session) && rtp_session->read_pollfd) {
						rejected_poll_status = switch_poll(rtp_session->read_pollfd, 1, &fdr, 0);
						if (rejected_poll_status == SWITCH_STATUS_SUCCESS) goto recv_again;
						if (retry_rejected && rejected_poll_status == SWITCH_STATUS_TIMEOUT) *retry_rejected = SWITCH_TRUE;
					}
					pass_rejected = 1;
				}
			}


			/* Drop audio packets during active DTMF events to prevent corruption (MS Teams RFC2833 workaround) */
			if (accept_packet &&
				rtp_session->flags[SWITCH_RTP_FLAG_IGNORE_RTP_DURING_DTMF] &&
				rtp_session->dtmf_data.in_digit_ts != 0 &&
				rtp_session->last_rtp_hdr.pt != rtp_session->recv_te &&
				rtp_session->last_rtp_hdr.pt != rtp_session->cng_pt) {
				uint32_t current_ts;
				uint32_t elapsed_samples;
				uint32_t elapsed_ms;

				current_ts = ntohl(rtp_session->last_rtp_hdr.ts);

				/* Check for timestamp progression to avoid wraparound issues */
				if (current_ts >= rtp_session->dtmf_data.in_digit_ts) {
					elapsed_samples = current_ts - rtp_session->dtmf_data.in_digit_ts;
					if (rtp_session->samples_per_second > 0) {
						elapsed_ms = (elapsed_samples * 1000) / rtp_session->samples_per_second;
					} else {
						/* Guard against division by zero - force timeout */
						elapsed_ms = rtp_session->ignore_rtp_during_dtmf_timeout + 1;
					}
				} else {
					/* Timestamp wrapped around or went backwards - treat as timeout to be safe */
					elapsed_ms = rtp_session->ignore_rtp_during_dtmf_timeout + 1;
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session),
									  SWITCH_LOG_WARNING,
									  "DTMF timestamp anomaly: current_ts=%u < dtmf_ts=%u, forcing timeout\n",
									  current_ts,
									  rtp_session->dtmf_data.in_digit_ts);
				}

				/* Timeout to handle lost DTMF END packets (configurable via ignore_rtp_during_dtmf_timeout) */
				if (elapsed_ms > rtp_session->ignore_rtp_during_dtmf_timeout) {
					if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_READ]) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session),
										  SWITCH_LOG_DEBUG,
										  "DTMF timeout: No END packet received after %ums, resuming audio (dtmf_ts=%u current_ts=%u)\n",
										  elapsed_ms,
										  rtp_session->dtmf_data.in_digit_ts,
										  current_ts);
					}

					rtp_session->dtmf_data.in_digit_ts = 0;
					rtp_session->dtmf_data.last_digit = 0;
					rtp_session->dtmf_data.in_digit_sanity = 0;
					rtp_session->dtmf_data.in_digit_queued = 0;
					/* Do not drop this packet, let it process normally */
				} else {
					/* Drop audio packet during active DTMF */
					if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_READ]) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session),
										  SWITCH_LOG_DEBUG,
										  "Dropping audio packet (pt=%d seq=%d ts=%u elapsed=%ums) during active DTMF event (dtmf_ts=%u) - RFC2833 workaround\n",
										  rtp_session->last_rtp_hdr.pt,
										  ntohs(rtp_session->recv_msg.header.seq),
										  current_ts,
										  elapsed_ms,
										  rtp_session->dtmf_data.in_digit_ts);
					}

					*bytes = 0;
					goto more;
				}
			}

			if (accept_packet && rtp_session->flags[SWITCH_RTP_FLAG_DETECT_SSRC]) {
				//if (rtp_session->remote_ssrc != rtp_session->stats.rtcp.peer_ssrc && rtp_session->stats.rtcp.peer_ssrc) {
				//	rtp_session->remote_ssrc = rtp_session->stats.rtcp.peer_ssrc;
				//}
				uint32_t ssrc = ntohl(rtp_session->last_rtp_hdr.ssrc);

				if (rtp_session->remote_ssrc != ssrc && ssrc) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Assign remote ssrc (current: %u, new: %u, local: %u)\n", rtp_session->remote_ssrc, ssrc, rtp_session->ssrc);
					rtp_session->remote_ssrc = ssrc;
				}
			}
		}
	}

	goto done_inject_dos_checks;

 inject_dos_reject:
	/* Consume a rejected datagram the way a rejected payload type is consumed: read what is
	 * already queued, within the same per-call budget, and otherwise finish as an empty read so
	 * the caller's timing, RTCP and ICE service still run for this cycle. */
	switch_rtp_inject_dos_wipe_recv_msg(rtp_session, bytes);
	rtp_session->inject_dos.rejected++;
	if (rtp_session->has_dtls) {
		switch_mutex_lock(rtp_session->ice_mutex);
		if (rtp_session->dtls) {
			rtp_session->dtls->bytes = 0;
			rtp_session->dtls->data = NULL;
		}
		switch_mutex_unlock(rtp_session->ice_mutex);
	}
	rtp_session->has_rtp = 0;
	rtp_session->has_ice = 0;
	rtp_session->has_rtcp = 0;
	rtp_session->has_dtls = 0;

	rejected_packets = 1;
	if (rtp_read_reject_charge(rtp_session) && rtp_session->read_pollfd) {
		int fdr = 0;
		switch_status_t rejected_poll_status = switch_poll(rtp_session->read_pollfd, 1, &fdr, 0);

		if (rejected_poll_status == SWITCH_STATUS_SUCCESS) goto recv_again;
		if (retry_rejected && rejected_poll_status == SWITCH_STATUS_TIMEOUT) *retry_rejected = SWITCH_TRUE;
	}
	pass_rejected = 1;

 done_inject_dos_checks:

	switch_rtp_inject_dos_tick(rtp_session);

	if (!rtp_session->vb && (!rtp_session->jb || rtp_session->pause_jb || !jb_valid(rtp_session))) {
		if (*bytes > rtp_header_len && (rtp_session->has_rtp && check_recv_payload(rtp_session))) {
			xcheck_jitter = *bytes;
			check_jitter(rtp_session);
		}
	}

	if (check_rtcp_and_ice(rtp_session) == -1) {
		//if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
		//switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "WTF CHECK FAIL\n");
		//}
		return SWITCH_STATUS_GENERR;
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_UDPTL]) {
		goto udptl;
	}


	if (*bytes) {
		*flags &= ~SFF_PROXY_PACKET;

		//if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
		//	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "WTF BYTES %ld b=%d\n", *bytes, *b);
		//}


		if (rtp_session->has_ice) {
			if (rtp_session->ice.ice_user) {
				switch_rtp_pvt_handle_ice(rtp_session, &rtp_session->ice, (void *) &rtp_session->recv_msg, *bytes);
			}
			*bytes = 0;
			sync = 1;
		}
	}

	switch_mutex_lock(rtp_session->ice_mutex);

	if (*bytes && rtp_session->has_rtp && rtp_session->ice.ice_user) {
		ice_track_inbound_media_candidate(&rtp_session->ice, rtp_session->from_addr);
	}

	if (rtp_session->dtls) {

		if (rtp_session->rtcp_dtls && rtp_session->rtcp_dtls != rtp_session->dtls) {
			rtp_session->rtcp_dtls->bytes = 0;
			rtp_session->rtcp_dtls->data = NULL;
			do_dtls(rtp_session, rtp_session->rtcp_dtls);
		}

		do_dtls(rtp_session, rtp_session->dtls);

		if (rtp_session->dtls && rtp_session->dtls->bytes) {
			*bytes = 0;
			sync = 1;
		}
	}



	if (status == SWITCH_STATUS_SUCCESS && *bytes) {
		if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
			*flags &= ~SFF_RTCP;
			if (rtp_session->has_rtcp) {
				*flags |= SFF_RTCP;

#ifdef ENABLE_SRTP
				if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV]) {
					int sbytes = (int) *bytes;
					srtp_err_status_t stat = 0;

					if (!rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV_MKI]) {
						stat = srtp_unprotect_rtcp(rtp_session->recv_ctx[rtp_session->srtp_idx_rtcp], &rtp_session->rtcp_recv_msg_p->header, &sbytes);
					} else {
						stat = srtp_unprotect_rtcp_mki(rtp_session->recv_ctx[rtp_session->srtp_idx_rtcp], &rtp_session->rtcp_recv_msg_p->header, &sbytes, 1);
					}

					if (stat) {
						//++rtp_session->srtp_errs[rtp_session->srtp_idx_rtp]++;
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "RTCP UNPROTECT ERR\n");
					} else {
						//rtp_session->srtp_errs[rtp_session->srtp_idx_rtp] = 0;
					}

					*bytes = sbytes;
				}
#endif
				switch_mutex_unlock(rtp_session->ice_mutex);
				return SWITCH_STATUS_SUCCESS;
			}
		}
	}

	switch_mutex_unlock(rtp_session->ice_mutex);

	if ((*bytes && (!rtp_write_ready(rtp_session, *bytes, __LINE__) || !rtp_session->has_rtp || rtp_session->has_rtcp)) || sync) {
		rtp_session->hot_hits = 0;
		block = 1;
		*bytes = 0;
		goto more;
	}

	if (*bytes && rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_READ]) {
		const char *tx_host;
		const char *old_host;
		const char *my_host;

		char bufa[50], bufb[50], bufc[50];


		tx_host = switch_get_addr(bufa, sizeof(bufa), rtp_session->rtp_from_addr);
		old_host = switch_get_addr(bufb, sizeof(bufb), rtp_session->remote_addr);
		my_host = switch_get_addr(bufc, sizeof(bufc), rtp_session->local_addr);

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG_CLEAN(rtp_session->session), SWITCH_LOG_CONSOLE,
						  "R %s b=%4ld %s:%u %s:%u %s:%u pt=%d ts=%u seq=%u m=%d\n",
						  rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "No-Name",
						  (long) *bytes,
						  my_host, switch_sockaddr_get_port(rtp_session->local_addr),
						  old_host, rtp_session->remote_port,
						  tx_host, switch_sockaddr_get_port(rtp_session->rtp_from_addr),
						  rtp_session->last_rtp_hdr.pt, ntohl(rtp_session->last_rtp_hdr.ts), ntohs(rtp_session->last_rtp_hdr.seq),
						  rtp_session->last_rtp_hdr.m);

	}

#ifdef RTP_READ_PLOSS
	{
		int r = (rand() % 10000) + 1;
		if (r <= 200) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ALERT,
							  "Simulate dropped packet ......... ts: %u seq: %u\n", ntohl(rtp_session->last_rtp_hdr.ts), ntohs(rtp_session->last_rtp_hdr.seq));
			*bytes = 0;
		}
	}
#endif



 udptl:

	ts = 0;
	rtp_session->recv_msg.ebody = NULL;
	now = switch_micro_time_now();

	if (*bytes) {
		uint16_t seq = ntohs((uint16_t) rtp_session->last_rtp_hdr.seq);
		ts = ntohl(rtp_session->last_rtp_hdr.ts);

#ifdef DEBUG_MISSED_SEQ
		if (rtp_session->last_seq && rtp_session->last_seq+1 != seq) {
			//2012-11-28 18:33:11.799070 [ERR] switch_rtp.c:2883 Missed -65536 RTP frames from sequence [65536] to [-1] (missed). Time since last read [20021]
			switch_size_t flushed_packets_diff = rtp_session->stats.inbound.flush_packet_count - rtp_session->last_flush_packet_count;
			switch_size_t num_missed = (switch_size_t)seq - (rtp_session->last_seq+1);

			if (num_missed == 1) { /* We missed one packet */
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Missed one RTP frame with sequence [%d]%s. Time since last read [%ld]\n",
								  rtp_session->last_seq+1, (flushed_packets_diff == 1) ? " (flushed by FS)" : " (missed)",
								  rtp_session->last_read_time ? now-rtp_session->last_read_time : 0);
			} else { /* We missed multiple packets */
				if (flushed_packets_diff == 0) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
									  "Missed %ld RTP frames from sequence [%d] to [%d] (missed). Time since last read [%ld]\n",
									  num_missed, rtp_session->last_seq+1, seq-1,
									  rtp_session->last_read_time ? now-rtp_session->last_read_time : 0);
				} else if (flushed_packets_diff == num_missed) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
									  "Missed %ld RTP frames from sequence [%d] to [%d] (flushed by FS). Time since last read [%ld]\n",
									  num_missed, rtp_session->last_seq+1, seq-1,
									  rtp_session->last_read_time ? now-rtp_session->last_read_time : 0);
				} else if (num_missed > flushed_packets_diff) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
									  "Missed %ld RTP frames from sequence [%d] to [%d] (%ld packets flushed by FS, %ld packets missed)."
									  " Time since last read [%ld]\n",
									  num_missed, rtp_session->last_seq+1, seq-1,
									  flushed_packets_diff, num_missed-flushed_packets_diff,
									  rtp_session->last_read_time ? now-rtp_session->last_read_time : 0);
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
									  "Missed %ld RTP frames from sequence [%d] to [%d] (%ld packets flushed by FS). Time since last read [%ld]\n",
									  num_missed, rtp_session->last_seq+1, seq-1,
									  flushed_packets_diff, rtp_session->last_read_time ? now-rtp_session->last_read_time : 0);
				}
			}

		}
#endif
		rtp_session->last_seq = seq;


		rtp_session->last_flush_packet_count = rtp_session->stats.inbound.flush_packet_count;


		if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && now - rtp_session->last_read_time > 5000000) {
			switch_rtp_video_refresh(rtp_session);
		}

		rtp_session->last_read_time = now;
	}

	if (*bytes && rtp_session->has_rtp && rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]){
		rtcp_stats(rtp_session);
	}


	if (!rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] && !rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] && !rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] &&
		*bytes && rtp_session->last_rtp_hdr.pt != rtp_session->recv_te &&
		ts && !rtp_session->jb && !rtp_session->pause_jb && jb_valid(rtp_session) && ts == rtp_session->last_cng_ts) {
		/* we already sent this frame..... */
		*bytes = 0;
		return SWITCH_STATUS_SUCCESS;
	}

	if (rtp_session->fork.fork_rx.active) {

		switch_fork_state_t *fork = &rtp_session->fork;

		if (!rtp_session->fork.start_event_fired) {

			if (!rtp_session->remote_ssrc) {
				switch_time_t now = switch_micro_time_now();
				uint8_t timeout = ((now - rtp_session->fork.wait_ssrc_time_start_us) / 1000 > rtp_session->fork.wait_ssrc_timeout_ms ? 1 : 0);
				if (timeout) {
					switch_rtp_fork_fire_start_event(rtp_session);
				}

				goto fork_done;
			}

			if (!fork->fork_rx.ssrc) {
				fork->fork_rx.ssrc = rtp_session->remote_ssrc;
				if (fork->wait_ssrc) {
					switch_rtp_fork_fire_start_event(rtp_session);
				}
			}
		}
	}

fork_done:

	if (*bytes) {
		if (!rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] && !rtp_session->flags[SWITCH_RTP_FLAG_UDPTL]) {

#ifdef ENABLE_SRTP
			switch_mutex_lock(rtp_session->ice_mutex);
			if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV] && rtp_session->has_rtp &&
				(check_recv_payload(rtp_session) ||
				 rtp_session->flags[SWITCH_RTP_FLAG_BUNDLE_ACCEPT_ANY_PT] ||
				 rtp_session->last_rtp_hdr.pt == rtp_session->recv_te ||
				 rtp_session->last_rtp_hdr.pt == rtp_session->cng_pt)) {
				//if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV] && (!rtp_session->ice.ice_user || rtp_session->has_rtp)) {
				int sbytes = (int) *bytes;
				srtp_err_status_t stat = 0;

				if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV_RESET] || !rtp_session->recv_ctx[rtp_session->srtp_idx_rtp]) {
					switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_SECURE_RECV_RESET);
					srtp_dealloc(rtp_session->recv_ctx[rtp_session->srtp_idx_rtp]);
					rtp_session->recv_ctx[rtp_session->srtp_idx_rtp] = NULL;
					if ((stat = srtp_create(&rtp_session->recv_ctx[rtp_session->srtp_idx_rtp],
											&rtp_session->recv_policy[rtp_session->srtp_idx_rtp])) || !rtp_session->recv_ctx[rtp_session->srtp_idx_rtp]) {

						rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV] = 0;
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Error! RE-Activating Secure RTP RECV\n");
						rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV] = 0;
						switch_mutex_unlock(rtp_session->ice_mutex);
						return SWITCH_STATUS_FALSE;
					} else {

						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO, "RE-Activating Secure RTP RECV\n");
						rtp_session->srtp_errs[rtp_session->srtp_idx_rtp] = 0;
					}
				}

				if (!(*flags & SFF_PLC) && rtp_session->recv_ctx[rtp_session->srtp_idx_rtp]) {
					if (!rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV_MKI]) {
						stat = srtp_unprotect(rtp_session->recv_ctx[rtp_session->srtp_idx_rtp], &rtp_session->recv_msg.header, &sbytes);
					} else {
						stat = srtp_unprotect_mki(rtp_session->recv_ctx[rtp_session->srtp_idx_rtp], &rtp_session->recv_msg.header, &sbytes, 1);
					}

					if (rtp_session->flags[SWITCH_RTP_FLAG_NACK] && stat == srtp_err_status_replay_fail) {
						/* false alarm nack */
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "REPLAY ERR, FALSE NACK\n");
						sbytes = 0;
						*bytes = 0;
						if (rtp_session->stats.rtcp.pkt_count) {
							rtp_session->stats.rtcp.period_pkt_count--;
							rtp_session->stats.rtcp.pkt_count--;
						}
						switch_mutex_unlock(rtp_session->ice_mutex);
						goto more;
					}
				}

				if (stat && rtp_session->recv_msg.header.pt != rtp_session->recv_te && rtp_session->recv_msg.header.pt != rtp_session->cng_pt) {
					int errs = ++rtp_session->srtp_errs[rtp_session->srtp_idx_rtp];
					if (stat != srtp_err_status_replay_old) {
						char *msg;
						switch_srtp_err_to_txt(stat, &msg);
						if (errs >= WARN_SRTP_ERRS && !(errs % WARN_SRTP_ERRS)) {
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
											  "SRTP %s unprotect failed with code %d (%s) %ld bytes %d errors\n",
											  rtp_type(rtp_session), stat, msg, (long)*bytes, errs);
							if (rtp_session->flags[SWITCH_RTP_FLAG_SRTP_HANGUP_ON_ERROR] && errs >= MAX_SRTP_ERRS) {
								switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
											  "Ending call due to SRTP error\n");
								switch_channel_hangup(channel, SWITCH_CAUSE_SRTP_READ_ERROR);
							}
						}
					}
					sbytes = 0;
				} else {
					rtp_session->srtp_errs[rtp_session->srtp_idx_rtp] = 0;
				}

				*bytes = sbytes;
			}
			switch_mutex_unlock(rtp_session->ice_mutex);
#endif
		}

		if (rtp_session->fork.fork_rx.active) {
			if (rtp_session->sock_output && (rtp_session->last_recv_bytes > 0)) {

				size_t lbytes = rtp_session->last_recv_bytes;
				switch_fork_state_t *fork = &rtp_session->fork;
				char payload_in[2048] = { 0 };
				char payload_out[2048] = { 0 };
				char packet[2048] = { 0 };
				int pt = rtp_session->last_recv_msg.header.pt;
				int recv_pt = get_recv_payload(rtp_session);
				//switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);

				// IF Send only SSRC that was fired in event ?
				if (FORK_SSRC_CHECK && (rtp_session->remote_ssrc != fork->fork_rx.ssrc)) {
					uint32_t ssrc = rtp_session->remote_ssrc;
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "Fork (rx): skip transmit %zu bytes as ssrc %u does not match fork ssrc %u\n", lbytes, ssrc, fork->fork_rx.ssrc);
					goto fork_end;
				}

				memcpy(packet, (void*) &rtp_session->last_recv_msg.header, lbytes);

				if (pt == recv_pt) {

					// Transcode audio to requested fork codec if necessary
					if (fork->fork_rx.transcoding) {

						uint32_t len_in = lbytes;
						uint32_t len_out = 2048 - 12;
						uint32_t rate_in = 8000, rate_out = 8000;

						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "Fork (rx): transcoding to %s\n", fork->fork_rx.codec_iananame);

						if (lbytes > 12) {
							len_in = lbytes - 12 > 2048 - 12 ? 2048 - 12 : lbytes - 12;
							memcpy(payload_in, ((char*) &rtp_session->last_recv_msg.header) + 12, len_in);
							if (SWITCH_STATUS_SUCCESS != switch_rtp_transcode(&fork->fork_rx.codec_in, &fork->fork_rx.codec_out, payload_in, len_in, payload_out, &len_out, rate_in, rate_out)) {
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork (rx): failed to transcode %d bytes of payload\n", len_in);
								goto fork_end;
							}
							packet[1] = fork->fork_rx.transcoding_pt;
							memcpy(&packet[12], payload_out, len_out);
							lbytes = len_out + 12;
						}
					}
				}

				if (switch_socket_sendto(rtp_session->sock_output, fork->fork_rx.addr, 0, (void *) &packet, &lbytes) != SWITCH_STATUS_SUCCESS) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork (rx): failed to transmit %zu bytes\n", lbytes);
				}
			}
		}

fork_end:

		if (switch_rtp_handle_extensions(rtp_session, *bytes) != SWITCH_STATUS_SUCCESS) {
			*bytes = 0;
			goto more;
		}

		rtp_session->last_recv_bytes = *bytes;
		if (rtp_session->has_rtp) {
			/* recalculate body length in case rtp extension used */
			if (!rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] && !rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] &&
				rtp_session->recv_msg.header.x) { /* header extensions */
				uint16_t length;

				length = ntohs((uint16_t)rtp_session->recv_msg.ext->length);

				if (length < SWITCH_RTP_MAX_BUF_LEN_WORDS) {
					rtp_session->recv_msg.ebody = (char *)rtp_session->recv_msg.ext + (length * 4) + 4;
					if (*bytes > (length * 4 + 4)) {
						*bytes -= (length * 4 + 4);
					} else {
						*bytes = 0;
					}
				}
			}


#ifdef DEBUG_CHROME

			if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && rtp_session->has_rtp) {

				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
								  "VIDEO: seq: %d ts: %u len: %ld %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x mark: %d\n",
								  ntohs(rtp_session->last_rtp_hdr.seq), ntohl(rtp_session->last_rtp_hdr.ts), *bytes,
								  *((uint8_t *)RTP_BODY(rtp_session)), *((uint8_t *)RTP_BODY(rtp_session) + 1),
								  *((uint8_t *)RTP_BODY(rtp_session) + 2), *((uint8_t *)RTP_BODY(rtp_session) + 3),
								  *((uint8_t *)RTP_BODY(rtp_session) + 4), *((uint8_t *)RTP_BODY(rtp_session) + 5),
								  *((uint8_t *)RTP_BODY(rtp_session) + 6), *((uint8_t *)RTP_BODY(rtp_session) + 7),
								  *((uint8_t *)RTP_BODY(rtp_session) + 8), *((uint8_t *)RTP_BODY(rtp_session) + 9),
								  *((uint8_t *)RTP_BODY(rtp_session) + 10), rtp_session->last_rtp_hdr.m);

			}
#endif



		}
		/* skip stats/JB for video packets on audio session */
		if (*bytes && rtp_should_bypass_audio_jb(rtp_session)) {
			return SWITCH_STATUS_SUCCESS;
		}



		rtp_session->stats.inbound.raw_bytes += *bytes;

		if (rtp_session->last_rtp_hdr.pt == rtp_session->recv_te) {
			rtp_session->stats.inbound.dtmf_packet_count++;
		} else if (rtp_session->last_rtp_hdr.pt == rtp_session->cng_pt || rtp_session->last_rtp_hdr.pt == 13) {
			rtp_session->stats.inbound.cng_packet_count++;
		} else {
			rtp_session->stats.inbound.media_packet_count++;
			rtp_session->stats.inbound.media_bytes += *bytes;
			rtp_session->stats.inbound.pp_packet_counter++;
		}

		rtp_session->stats.inbound.packet_count++;
	}

	if (!rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] &&
		((rtp_session->recv_te && rtp_session->last_rtp_hdr.pt == rtp_session->recv_te) ||
		 (*bytes < rtp_header_len && *bytes > 0 && !(rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] || rtp_session->flags[SWITCH_RTP_FLAG_UDPTL])))) {
		return SWITCH_STATUS_BREAK;
	}

	if (ts) {
		rtp_session->prev_read_ts = rtp_session->last_read_ts;
		rtp_session->last_read_ts = ts;
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_BYTESWAP] && check_recv_payload(rtp_session)) {
		switch_swap_linear((int16_t *)RTP_BODY(rtp_session), (int) *bytes - rtp_header_len);
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_KILL_JB]) {
		rtp_session->flags[SWITCH_RTP_FLAG_KILL_JB] = 0;

		/* Export jitter buffer stats before destroying them */
		if (rtp_session->jb) {
			switch_jb_export_stats(rtp_session->jb);
			switch_jb_destroy(&rtp_session->jb);
		}

		if (rtp_session->vb) {
			switch_jb_export_stats(rtp_session->vb);
			switch_jb_destroy(&rtp_session->vb);
		}

		if (rtp_session->vbw) {
			switch_jb_export_stats(rtp_session->vbw);
			switch_jb_destroy(&rtp_session->vbw);
		}

	}


	if (rtp_session->has_rtp && *bytes) {
		uint32_t read_ssrc = ntohl(rtp_session->last_rtp_hdr.ssrc);

		if (rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] || rtp_session->flags[SWITCH_RTP_FLAG_UDPTL]) {
			return SWITCH_STATUS_SUCCESS;
		}

		if (rtp_session->vb && !rtp_session->pause_jb && jb_valid(rtp_session)) {
			status = switch_jb_put_packet(rtp_session->vb, (switch_rtp_packet_t *) &rtp_session->recv_msg, *bytes);

			if (status == SWITCH_STATUS_TOO_LATE) {
				goto more;
			}

			status = SWITCH_STATUS_FALSE;
			*bytes = 0;

			if (!return_jb_packet) {
				return status;
			}
		}

		if (rtp_session->jb && jb_valid(rtp_session)) {
			if (rtp_session->last_jb_read_ssrc && rtp_session->last_jb_read_ssrc != read_ssrc) {
				switch_jb_reset(rtp_session->jb);
			}

			rtp_session->last_jb_read_ssrc = read_ssrc;
		}

		if (rtp_session->jb && !rtp_session->pause_jb && jb_valid(rtp_session)) {

			status = switch_jb_put_packet(rtp_session->jb, (switch_rtp_packet_t *) &rtp_session->recv_msg, *bytes);
			if (status == SWITCH_STATUS_TOO_LATE) {
				goto more;
			}


			status = SWITCH_STATUS_FALSE;
			*bytes = 0;

			if (!return_jb_packet) {
				return status;
			}
		} else {
			if (rtp_session->last_rtp_hdr.m && rtp_session->last_rtp_hdr.pt != rtp_session->recv_te &&
				!rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] &&
				!rtp_session->flags[SWITCH_RTP_FLAG_BUNDLE_ACCEPT_ANY_PT] &&
				!(rtp_session->rtp_bugs & RTP_BUG_IGNORE_MARK_BIT) &&
				rtp_session->last_read_ts - rtp_session->prev_read_ts < rtp_session->samples_per_interval * 3) {  
				switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_FLUSH);
			} else if (rtp_session->last_jb_read_ssrc && rtp_session->last_jb_read_ssrc != read_ssrc) {
				switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_FLUSH);
			}
		}
	}

	if (!*bytes || rtp_session->has_rtp) {

		/* A read that only fills the jitter buffer (return_jb_packet false) never takes a packet
		 * out of it, also when it ends empty after rejected datagrams. */
		if (return_jb_packet && rtp_session->jb && !rtp_session->pause_jb && jb_valid(rtp_session)) {
			switch_status_t jstatus = switch_jb_get_packet(rtp_session->jb, (switch_rtp_packet_t *) &rtp_session->recv_msg, bytes);

			status = jstatus;

			switch(jstatus) {
			case SWITCH_STATUS_MORE_DATA:
				/* No blocking wait once the read's reject budget is used up. */
				if (rtp_session->punts < 4 && rtp_session->inject_dos.read_rejects_left) {
					block = 1;
					goto more;
				}
				*bytes = 0;
				break;
			case SWITCH_STATUS_NOTFOUND:
				{
					int pt = get_recv_payload(rtp_session);
					(*flags) |= SFF_PLC;
					status = SWITCH_STATUS_SUCCESS;
					*bytes = switch_jb_get_last_read_len(rtp_session->jb);
					rtp_session->last_rtp_hdr = rtp_session->recv_msg.header;
					rtp_session->last_rtp_hdr.pt = pt;
				}
				break;
			case SWITCH_STATUS_BREAK:
				break;
			case SWITCH_STATUS_SUCCESS:
			case SWITCH_STATUS_TIMEOUT:
			default:
				{
					if (status == SWITCH_STATUS_TIMEOUT) {
						rtp_session->skip_timer = 1;
					}
					rtp_session->stats.inbound.jb_packet_count++;
					status = SWITCH_STATUS_SUCCESS;
					rtp_session->last_rtp_hdr = rtp_session->recv_msg.header;
					if (++rtp_session->clean > 200) {
						rtp_session->punts = 0;
					}
					if (!xcheck_jitter) {
						check_jitter(rtp_session);
					}
				}
				break;
			}
		}

		if (rtp_session->vb && !rtp_session->pause_jb && jb_valid(rtp_session)) {
			switch_status_t vstatus = switch_jb_get_packet(rtp_session->vb, (switch_rtp_packet_t *) &rtp_session->recv_msg, bytes);
			status = vstatus;

			switch(vstatus) {
			case SWITCH_STATUS_RESTART:
				switch_core_session_request_video_refresh(rtp_session->session);
				status = SWITCH_STATUS_BREAK;
				break;
			case SWITCH_STATUS_MORE_DATA:
				status = SWITCH_STATUS_BREAK;
				break;
			case SWITCH_STATUS_BREAK:
			default:
				break;
			}

			if (vstatus == SWITCH_STATUS_NOTFOUND && rtp_session->flags[SWITCH_RTP_FLAG_TEXT]) {
				int pt = get_recv_payload(rtp_session);
				(*flags) |= SFF_PLC;
				status = SWITCH_STATUS_SUCCESS;
				*bytes = switch_jb_get_last_read_len(rtp_session->vb);
				rtp_session->last_rtp_hdr = rtp_session->recv_msg.header;
				if (pt > -1) {
					rtp_session->last_rtp_hdr.pt = pt;
				}
			}

			if (vstatus == SWITCH_STATUS_SUCCESS) {
				rtp_session->last_rtp_hdr = rtp_session->recv_msg.header;

				if (!xcheck_jitter) {
					check_jitter(rtp_session);
				}
			}
		}
	}

	return status;
}

static void handle_nack(switch_rtp_t *rtp_session, uint32_t nack)
{
	switch_size_t bytes = 0;
	rtp_msg_t send_msg[1] = {{{0}}};
	uint16_t seq = (uint16_t) (nack & 0xFFFF);
	uint16_t blp = (uint16_t) (nack >> 16);
	int i;
	const char *tx_host = NULL;
	const char *old_host = NULL;
	const char *my_host = NULL;
	char bufa[50], bufb[50], bufc[50];

	if (!(rtp_session->flags[SWITCH_RTP_FLAG_NACK] && rtp_session->vbw)) {
		return;  /* not enabled */
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_WRITE]) {
		tx_host = switch_get_addr(bufa, sizeof(bufa), rtp_session->rtcp_from_addr);
		old_host = switch_get_addr(bufb, sizeof(bufb), rtp_session->remote_addr);
		my_host = switch_get_addr(bufc, sizeof(bufc), rtp_session->local_addr);
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG2, "%s Got NACK [%u][0x%x] for seq %u\n", 
					  switch_core_session_get_name(rtp_session->session), nack, nack, ntohs(seq));

	if (switch_jb_get_packet_by_seq(rtp_session->vbw, seq, (switch_rtp_packet_t *) send_msg, &bytes) == SWITCH_STATUS_SUCCESS) {

		if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_WRITE]) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG_CLEAN(rtp_session->session), SWITCH_LOG_CONSOLE,
							  "X %s b=%4ld %s:%u %s:%u %s:%u pt=%d ts=%u seq=%u m=%d\n",
							  rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName",
							  (long) bytes,
							  my_host, switch_sockaddr_get_port(rtp_session->local_addr),
							  old_host, rtp_session->remote_port,
							  tx_host, switch_sockaddr_get_port(rtp_session->rtcp_from_addr),
							  send_msg->header.pt, ntohl(send_msg->header.ts), ntohs(send_msg->header.seq), send_msg->header.m);

		}
		//switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG2, "RE----SEND %u\n", ntohs(send_msg->header.seq));
		switch_rtp_write_raw(rtp_session, (void *) send_msg, &bytes, SWITCH_FALSE);
	} else {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG2, "Cannot send NACK for seq %u\n", ntohs(seq));
	}

	blp = ntohs(blp);
	for (i = 0; i < 16; i++) {
		if (blp & (1 << i)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG2, "%s Also Got NACK for seq %u\n", 
							  switch_core_session_get_name(rtp_session->session), ntohs(seq) + i + 1);
			/* If they are missing more than one, may as well gen a key frame for good measure */
			//switch_core_media_gen_key_frame(rtp_session->session);
			if (switch_jb_get_packet_by_seq(rtp_session->vbw, htons(ntohs(seq) + i + 1), (switch_rtp_packet_t *) &send_msg, &bytes) == SWITCH_STATUS_SUCCESS) {
				if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_WRITE]) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG_CLEAN(rtp_session->session), SWITCH_LOG_CONSOLE,
									  "X %s b=%4ld %s:%u %s:%u %s:%u pt=%d ts=%u seq=%u m=%d\n",
									  rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName",
									  (long) bytes,
									  my_host, switch_sockaddr_get_port(rtp_session->local_addr),
									  old_host, rtp_session->remote_port,
									  tx_host, switch_sockaddr_get_port(rtp_session->rtcp_from_addr),
									  send_msg->header.pt, ntohl(send_msg->header.ts), ntohs(send_msg->header.seq), send_msg->header.m);

				}
				//switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG1, "RE----SEND %u\n", ntohs(send_msg->header.seq));

				switch_rtp_write_raw(rtp_session, (void *) &send_msg, &bytes, SWITCH_FALSE);
			} else {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG2, "Cannot send NACK for seq %u\n", ntohs(seq) + i);
			}
		}
	}
}

#ifdef SWITCH_RTCP_PROCESS_XR
static switch_status_t process_rtcp_xr_report(switch_rtcp_report_data_t *report_data, switch_rtp_t *rtp_session, rtcp_msg_t *msg, switch_size_t bytes)
{
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	const switch_rtcp_xr_packet *packet = (switch_rtcp_xr_packet *) msg->body;
	const switch_rtcp_xr_rb_header *header = &packet->rb_header;
	uint16_t plen = ntohs(msg->header.length);
	uint16_t blen = 0;
	uint16_t count = 0;

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1,
					  "RTCP XR packet bytes %" SWITCH_SIZE_T_FMT " ssrc %u type %02x block len %d\n",
					  bytes, ntohl(packet->ssrc), header->bt & 0xff, plen);

	report_data->ssrc = packet->ssrc;

	if (plen + 1 > bytes) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
						  "RTCP XR packet too short!\n");
		return SWITCH_STATUS_FALSE;
	}

	// Count the number of report blocks
	while ((int32_t *)header < (int32_t *)msg->body + plen) {
		blen = ntohs(header->length);
		if (blen) {
			++count;
		}
		header = (switch_rtcp_xr_rb_header *)((int32_t *)header + blen + 1);
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "Found %d report blocks\n", count);

	if (!count) {
		// No report blocks found
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "No report blocks found\n");
		return status;
	}

	switch_malloc(report_data->rtcp_data.xr_blocks, sizeof(switch_rtcp_xr_report) * count);
	header = &packet->rb_header;
	count = 0;

	// Parse the report blocks
	while ((int32_t *)header < (int32_t *)msg->body + plen) {
		blen = ntohs(header->length);

		// Skip any block with length == 0
		if (blen) {
			switch (header->bt) {
			case XR_RR_TIME:
				{
					switch_rtcp_xr_rb_rr_time *rr_time = (switch_rtcp_xr_rb_rr_time *) header;
					uint32_t lsr = ntohl(rr_time->ntp_sec);
					uint32_t dlsr = ntohl(rr_time->ntp_frac);
					uint32_t rtt = 0;

					if (lsr) {
						rtt = (switch_micro_time_now() - lsr) - dlsr;
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1,
										  "RTCP XR RR Time: LSR: %u DLSR: %u RTT: %u\n",
										  lsr, dlsr, rtt);
					}
					report_data->rtcp_data.xr_blocks[count].xr_pt = header->bt;
					report_data->rtcp_data.xr_blocks[count].report_data.rr_time = rr_time;
					++count;
				}
				break;
			case XR_VOIP_METRICS:
				{
					switch_rtcp_xr_rb_voip_metrics *voip_metrics = (switch_rtcp_xr_rb_voip_metrics *) header;
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1,
						"RTCP XR VoIP metrics: loss rate: %02x rt delay: %d es delay: %d \n", voip_metrics->loss_rate, voip_metrics->round_trip_delay, voip_metrics->end_system_delay);
					report_data->rtcp_data.xr_blocks[count].xr_pt = header->bt;
					report_data->rtcp_data.xr_blocks[count].report_data.voip_metrics = voip_metrics;
					++count;
				}
				break;
			case XR_STATS:
				{
					switch_rtcp_xr_rb_stats *stats = (switch_rtcp_xr_rb_stats *) header;
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1,
						"RTCP XR Statistics summary: begin seq %d, end seq %d, lost packets %d\n", stats->begin_seq, stats->end_seq, stats->lost_packets);
					report_data->rtcp_data.xr_blocks[count].xr_pt = header->bt;
					report_data->rtcp_data.xr_blocks[count].report_data.stats = stats;
					++count;
				}
			default:
				break;
			}
		}
		header = (switch_rtcp_xr_rb_header *)((int32_t *)header + blen + 1);
	}
	report_data->xr_count = count;
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "Parsed %d report blocks\n", count);

	return status;
}
#endif

static switch_status_t process_rtcp_report(switch_rtp_t *rtp_session, rtcp_msg_t *msg, switch_size_t bytes)
{
	switch_status_t status = SWITCH_STATUS_FALSE;

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3,
					  "RTCP packet bytes %" SWITCH_SIZE_T_FMT " type %d pad %d\n",
					  bytes, msg->header.type, msg->header.p);

	if (rtp_has_video_feedback(rtp_session) && (msg->header.type == _RTCP_PT_RTPFB || msg->header.type == _RTCP_PT_PSFB || msg->header.type < 200)) {
		rtcp_ext_msg_t *extp = (rtcp_ext_msg_t *) msg;

		if (extp->header.fmt != 15) { // <---- REMOVE WHEN BRIA STOPS SENDING UNSOLICITED REMB
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG2, "%s PICKED UP %s XRTCP type: %d fmt: %d\n",
							  switch_core_session_get_name(rtp_session->session), rtp_type(rtp_session), msg->header.type, extp->header.fmt);
		}

		if (msg->header.type == _RTCP_PT_FIR ||
			(msg->header.type == _RTCP_PT_PSFB && (extp->header.fmt == _RTCP_PSFB_FIR || extp->header.fmt == _RTCP_PSFB_PLI))) {
			if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_READ]) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG_CLEAN(rtp_session->session), SWITCH_LOG_CONSOLE,
					"RTCP feedback recv %s sender_ssrc=%u media_ssrc=%u\n",
					extp->header.fmt == _RTCP_PSFB_PLI ? "PLI" : "FIR",
					ntohl(extp->header.send_ssrc), ntohl(extp->header.recv_ssrc));
			}
#if 0
			if (msg->header.type == _RTCP_PT_FIR) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "Ancient FIR Received. Hello from 1996!\n");

				if (!switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_OLD_FIR)) {
					switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_OLD_FIR);
					switch_core_session_request_video_refresh(rtp_session->session);
				}
			}
#endif
			
			if (switch_core_session_media_flow(rtp_session->session, SWITCH_MEDIA_TYPE_VIDEO) == SWITCH_MEDIA_FLOW_RECVONLY) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG2, "%s Ignoring FIR/PLI from a sendonly stream.\n", 
								  switch_core_session_get_name(rtp_session->session));
			} else if (rtp_session->bundle_has_video && !rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
				/* BUNDLE shared audio session received FIR/PLI from the far end (e.g. Safari).
				 * The video refresh must propagate to the bridged partner (SIP caller) whose
				 * video engine can forward it to the actual video source (SIP callee).
				 * Do it directly to avoid the CF_VIDEO_REFRESH_REQ race between the two
				 * bridge threads, but keep it throttled through VIDEO_REFRESH_FREQ. A forced
				 * request here runs once per inbound FIR/PLI and has been observed to flood
				 * browsers at 10+ FIR/s, stalling the encoder during call setup.
				 *
				 * BUNDLE hangup-race guard: a stray RTCP packet can be drained after the
				 * local BUNDLE channel has begun teardown. Calling refresh propagation on the
				 * partner during that window has been observed to delay the partner's
				 * CS_HANGUP transition (partner stuck in CS_EXCHANGE_MEDIA until the far-end
				 * timeout fires). Skip partner propagation once either side is no longer up. */
				switch_channel_t *local_channel = switch_core_session_get_channel(rtp_session->session);

				if (switch_channel_up_nosig(local_channel)) {
					switch_core_session_t *partner_session = NULL;

					if (switch_core_session_get_partner(rtp_session->session, &partner_session) == SWITCH_STATUS_SUCCESS) {
						switch_channel_t *partner_channel = switch_core_session_get_channel(partner_session);

						if (switch_channel_up_nosig(partner_channel)) {
							switch_core_media_gen_key_frame(partner_session);
							switch_core_session_request_video_refresh(partner_session);
							switch_channel_set_flag(partner_channel, CF_VIDEO_REFRESH_REQ);
						}
						switch_core_session_rwunlock(partner_session);
					} else {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
									  "BUNDLE RTCP recv FIR/PLI %s but no bridged partner found\n",
									  switch_core_session_get_name(rtp_session->session));
					}
					/* Also flag local channel for bridge thread b_channel visibility (belt-and-suspenders) */
					switch_channel_set_flag(local_channel, CF_VIDEO_REFRESH_REQ);
				}
			} else {
				switch_core_media_gen_key_frame(rtp_session->session);
				switch_core_session_request_video_refresh(rtp_session->session);
				switch_channel_set_flag(switch_core_session_get_channel(rtp_session->session), CF_VIDEO_REFRESH_REQ);
			}
		}

		if (msg->header.type == _RTCP_PT_RTPFB && extp->header.fmt == _RTCP_RTPFB_NACK) {
			uint32_t *nack = (uint32_t *) extp->body;
			int i;

			if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_READ]) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG_CLEAN(rtp_session->session), SWITCH_LOG_CONSOLE,
					"RTCP feedback recv NACK sender_ssrc=%u media_ssrc=%u entries=%u\n",
					ntohl(extp->header.send_ssrc), ntohl(extp->header.recv_ssrc),
					ntohs(extp->header.length) > 2 ? ntohs(extp->header.length) - 2 : 0);
			}

			for (i = 0; i < ntohs(extp->header.length) - 2; i++) {
				handle_nack(rtp_session, nack[i]);
			}

			//switch_core_media_gen_key_frame(rtp_session->session);
		}
		
	} else {
		if (msg->header.type == _RTCP_PT_SR || msg->header.type == _RTCP_PT_RR || msg->header.type == _RTCP_PT_XR) {
			struct switch_rtcp_report_block *report = NULL;
			int i;
#ifdef DEBUG_RTCP
			switch_time_t now = switch_micro_time_now();
#endif 
			uint32_t lsr_now;
			uint32_t lsr;
			uint32_t packet_ssrc;
			double rtt_now = 0;
			uint8_t rtt_valid = 0;
			int rtt_increase = 0, packet_loss_increase=0;
			struct switch_rtcp_sender_info *rtcp_sender_info = 0;
			switch_rtcp_report_data_t report_data = {0};

			//if (msg->header.type == _RTCP_PT_SR && rtp_session->ice.ice_user) {
			//	rtp_session->send_rr = 1;
			//}

			lsr_now = calc_local_lsr_now();

			if (msg->header.type == _RTCP_PT_XR) {
#ifdef SWITCH_RTCP_PROCESS_XR
				status = process_rtcp_xr_report(&report_data, rtp_session, msg, bytes);
#else
				return SWITCH_STATUS_SUCCESS;
#endif
			} else if (msg->header.type == _RTCP_PT_SR) { /* Sender report */
				struct switch_rtcp_sender_report* sr = (struct switch_rtcp_sender_report*)msg->body;

				rtp_session->stats.rtcp.packet_count = ntohl(sr->sender_info.pc);
				rtp_session->stats.rtcp.octet_count = ntohl(sr->sender_info.oc);
				packet_ssrc = sr->ssrc;
				/* Extracting LSR from NTP timestamp and save it */
				lsr = (ntohl(sr->sender_info.ntp_lsw)&0xffff0000)>>16 | (ntohl(sr->sender_info.ntp_msw)&0x0000ffff)<<16; /* The middle 32 bits out of 64 in the NTP timestamp */
				rtp_session->stats.rtcp.last_recv_lsr_peer = htonl(lsr);  /* Save it include it in the next SR */
				rtp_session->stats.rtcp.last_recv_lsr_local = lsr_now;    /* Save it to calculate DLSR when generating next SR */
				rtcp_sender_info = &sr->sender_info;
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3,"Received a SR with %d report blocks, " \
								  "length in words = %d, " \
								  "SSRC = 0x%X, " \
								  "NTP MSW = %u, " \
								  "NTP LSW = %u, " \
								  "RTP timestamp = %u, " \
								  "Sender Packet Count = %u, " \
								  "Sender Octet Count = %u\n",
								  msg->header.count,
								  ntohs((uint16_t)msg->header.length),
								  ntohl(sr->ssrc),
								  ntohl(sr->sender_info.ntp_msw),
								  ntohl(sr->sender_info.ntp_lsw),
								  ntohl(sr->sender_info.ts),
								  ntohl(sr->sender_info.pc),
								  ntohl(sr->sender_info.oc));


				rtp_session->rtcp_frame.ssrc = ntohl(sr->ssrc);
				rtp_session->rtcp_frame.packet_type = (uint16_t)rtp_session->rtcp_recv_msg_p->header.type;
				rtp_session->rtcp_frame.ntp_msw = ntohl(sr->sender_info.ntp_msw);
				rtp_session->rtcp_frame.ntp_lsw = ntohl(sr->sender_info.ntp_lsw);
				rtp_session->rtcp_frame.timestamp = ntohl(sr->sender_info.ts);
				rtp_session->rtcp_frame.packet_count =  ntohl(sr->sender_info.pc);
				rtp_session->rtcp_frame.octect_count = ntohl(sr->sender_info.oc);

				if (msg->header.count > 0) {
					report = &sr->report_block;
					report_data.ssrc = report->ssrc;
					report_data.rtcp_data.report_block = report;
				} else {
					/* SR with no report blocks (e.g. WebRTC compound RTCP: SR+SDES).
					 * Use the packet SSRC so the probe can still deliver sender_info to Homer. */
					report_data.ssrc = sr->ssrc;
					report_data.rtcp_data.report_block = NULL;
				}
			} else { /* Receiver report */
				struct switch_rtcp_receiver_report* rr = (struct switch_rtcp_receiver_report*)msg->body;
				packet_ssrc = rr->ssrc;
				//memset(&rtp_session->rtcp_frame, 0, sizeof(rtp_session->rtcp_frame));
				report = &rr->report_block;
				report_data.ssrc = report->ssrc;
				report_data.rtcp_data.report_block = report;

				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3,"Received a RR with %d report blocks, " \
								  "length in words = %d, " \
								  "SSRC = 0x%X, ",
								  msg->header.count,
								  ntohs((uint16_t)msg->header.length),
								  ntohl(rr->ssrc));

			}
			
			if (rtp_session->rtcp_probe) {
				switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
				report_data.rtcp_type = msg->header.type;
				if (channel && switch_channel_test_flag(channel, CF_ENABLE_RTCP_PROBE)) {
					if (report) {
						/* We have a report block -- validate SSRC before forwarding */
#ifdef DEBUG_HOMER
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "[not ours] RTCP probe report block (pt=%u, ssrc=%u, ia_jitter=%u) [type=%s remote_ssrc=%u peer_ssrc=%u local ssrc=%u]\n",
							msg->header.type, ntohl(report->ssrc), ntohl(report->jitter), rtp_type(rtp_session), rtp_session->remote_ssrc, rtp_session->stats.rtcp.peer_ssrc, rtp_session->ssrc);
#endif
						if (ntohl(report_data.ssrc) != rtp_session->ssrc && report_data.rtcp_type != _RTCP_PT_XR) {
#ifdef DEBUG_HOMER
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Skip RTCP probe report for %s with pt=%u and probably sloppy jitter of %u, as ssrc=%u does not match local ssrc=%u\n",
								rtp_type(rtp_session), msg->header.type, ntohl(report->jitter), ntohl(report_data.ssrc), rtp_session->ssrc);
#endif
						} else if (RTCP_BUG_SSRC == ntohl(report_data.ssrc)) {
#ifdef DEBUG_HOMER
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Skip RTCP probe report for %s with pt=%u and probably sloppy jitter of %u, as ssrc=%u matches RTCP bug ssrc=%u\n",
								rtp_type(rtp_session), msg->header.type, ntohl(report->jitter), ntohl(report_data.ssrc), RTCP_BUG_SSRC);
#endif
						} else {
							if (ntohl(report->jitter) > HIGH_JITTER_LOG_THRESHOLD) {
#ifdef DEBUG_HOMER
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "(huge jitter) [not ours] RTCP probe report block (pt=%u, ssrc=%u, ia_jitter=%u) [type=%s remote_ssrc=%u peer_ssrc=%u local ssrc=%u]\n",
									msg->header.type, ntohl(report_data.ssrc), ntohl(report->jitter), rtp_type(rtp_session), rtp_session->remote_ssrc, rtp_session->stats.rtcp.peer_ssrc, rtp_session->ssrc);
#endif
							}
							rtp_session->rtcp_probe(channel, rtp_session, FALSE, &report_data, rtcp_sender_info);
						}
					} else if (report_data.rtcp_type == _RTCP_PT_SR && rtcp_sender_info) {
						/* SR with no report blocks (RC=0) -- still forward sender_info to the probe.
						 * This happens with WebRTC compound RTCP (SR+SDES) where the SR has RC=0. */
#ifdef DEBUG_HOMER
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "[not ours] RTCP probe SR sender-only (pt=%u, packet_ssrc=0x%X) [type=%s]\n",
							msg->header.type, ntohl(report_data.ssrc), rtp_type(rtp_session));
#endif
						rtp_session->rtcp_probe(channel, rtp_session, FALSE, &report_data, rtcp_sender_info);
					}
				}
			}

			if (!report) {
				switch_safe_free(report_data.rtcp_data.xr_blocks)
				return status; // we received only XR report in this packet, do not calculate internal stats
			}

			for (i = 0; i < (int)msg->header.count && i < MAX_REPORT_BLOCKS ; i++) {
				uint32_t old_avg = rtp_session->rtcp_frame.reports[i].loss_avg;
				uint8_t percent_fraction = (uint8_t)((uint16_t/* prevent overflow when '* 100' */)(uint8_t)report->fraction * 100 / 255);
				if (!rtp_session->rtcp_frame.reports[i].loss_avg) {
					rtp_session->rtcp_frame.reports[i].loss_avg = percent_fraction;
				} else {
					rtp_session->rtcp_frame.reports[i].loss_avg = (uint32_t)(((float)rtp_session->rtcp_frame.reports[i].loss_avg * .7) +
																			 ((float)percent_fraction * .3));
				}

				rtp_session->rtcp_frame.reports[i].ssrc = ntohl(report->ssrc);
				rtp_session->rtcp_frame.reports[i].fraction = (uint8_t)report->fraction;
#if SWITCH_BYTE_ORDER == __BIG_ENDIAN
				rtp_session->rtcp_frame.reports[i].lost = report->lost; // signed 24bit will extended signess to int32_t automatically
#else
				rtp_session->rtcp_frame.reports[i].lost = ntohl(report->lost)>>8; // signed 24bit casted to uint32_t need >>8 after ntohl()...
				rtp_session->rtcp_frame.reports[i].lost = rtp_session->rtcp_frame.reports[i].lost | ((rtp_session->rtcp_frame.reports[i].lost & 0x00800000) ? 0xff000000 : 0x00000000); // ...and signess compensation
#endif
				rtp_session->rtcp_frame.reports[i].highest_sequence_number_received = ntohl(report->highest_sequence_number_received);
				rtp_session->rtcp_frame.reports[i].jitter = ntohl(report->jitter);
				rtp_session->rtcp_frame.reports[i].lsr = ntohl(report->lsr);
				rtp_session->rtcp_frame.reports[i].dlsr = ntohl(report->dlsr);
				
				if (rtp_session->rtcp_frame.reports[i].lsr && !rtp_session->flags[SWITCH_RTP_FLAG_RTCP_PASSTHRU]) {

					/* Calculating RTT = A - DLSR - LSR */
					rtt_now = ((double)(((int64_t)lsr_now) - rtp_session->rtcp_frame.reports[i].dlsr - rtp_session->rtcp_frame.reports[i].lsr))/65536;

					/* Only account RTT if it didn't overflow. */
					if (lsr_now > rtp_session->rtcp_frame.reports[i].dlsr + rtp_session->rtcp_frame.reports[i].lsr) {
#ifdef DEBUG_RTCP
						switch_time_exp_t now_hr;
						switch_time_exp_gmt(&now_hr,now);
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3,
								"Receiving an RTCP packet\n[%04d-%02d-%02d %02d:%02d:%02d.%d] SSRC[0x%x]\n"
								"RTT[%f] = A[%u] - DLSR[%u] - LSR[%u]\n",
								1900 + now_hr.tm_year, now_hr.tm_mday, now_hr.tm_mon, now_hr.tm_hour, now_hr.tm_min, now_hr.tm_sec, now_hr.tm_usec,
								rtp_session->rtcp_frame.reports[i].ssrc, rtt_now,
								lsr_now, rtp_session->rtcp_frame.reports[i].dlsr, rtp_session->rtcp_frame.reports[i].lsr);
#endif 
						rtt_valid = 1;
						if (!rtp_session->rtcp_frame.reports[i].rtt_avg) {
							rtp_session->rtcp_frame.reports[i].rtt_avg = rtt_now;
						} else {
							rtp_session->rtcp_frame.reports[i].rtt_avg = (double)((rtp_session->rtcp_frame.reports[i].rtt_avg * .7) + (rtt_now * .3 ));
						}
						rtp_session->stats.rtcp.rtt_avg = rtp_session->rtcp_frame.reports[i].rtt_avg;
					} else {
#ifdef DEBUG_RTCP
						switch_time_exp_t now_hr;
						switch_time_exp_gmt(&now_hr,now);
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
								"Receiving RTCP packet\n[%04d-%02d-%02d %02d:%02d:%02d.%d] SSRC[0x%x]\n"
								"Ignoring erroneous RTT[%f] = A[%u] - DLSR[%u] - LSR[%u]\n",
								1900 + now_hr.tm_year, now_hr.tm_mday, now_hr.tm_mon, now_hr.tm_hour, now_hr.tm_min, now_hr.tm_sec, now_hr.tm_usec,
								rtp_session->rtcp_frame.reports[i].ssrc, rtt_now,
								lsr_now, rtp_session->rtcp_frame.reports[i].dlsr, rtp_session->rtcp_frame.reports[i].lsr);
#endif
						rtt_valid = 0;
						rtt_now = 0;
					}


					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3, "RTT average %f\n",
							rtp_session->rtcp_frame.reports[i].rtt_avg);
				}

				if (rtp_session->flags[SWITCH_RTP_FLAG_ADJ_BITRATE_CAP] && rtp_session->flags[SWITCH_RTP_FLAG_ESTIMATORS] && !rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {

					/* SWITCH_RTP_FLAG_ADJ_BITRATE_CAP : Can the codec change its bitrate on the fly per API command ? */
#ifdef DEBUG_ESTIMATORS_
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3, "Current packet loss: [%d %%] Current RTT: [%f ms]\n", percent_fraction, rtt_now);
#endif

					if (rtt_valid) {

						switch_kalman_estimate(rtp_session->estimators[EST_RTT], rtt_now, EST_RTT);

						if (switch_kalman_cusum_detect_change(rtp_session->detectors[EST_RTT], rtt_now, rtp_session->estimators[EST_RTT]->val_estimate_last)) {
							/* sudden change in the mean value of RTT */
#ifdef DEBUG_ESTIMATORS_
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3,"Sudden change in the mean value of RTT !\n");
#endif
							rtt_increase = 1;
						}
					}

					switch_kalman_estimate(rtp_session->estimators[EST_LOSS], percent_fraction, EST_LOSS);

					if (switch_kalman_cusum_detect_change(rtp_session->detectors[EST_LOSS], percent_fraction, rtp_session->estimators[EST_LOSS]->val_estimate_last)){
						/* sudden change in the mean value of packet loss */
#ifdef DEBUG_ESTIMATORS_
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3,"Sudden change in the mean value of packet loss!\n");
#endif
						packet_loss_increase = 1;
					}
#ifdef DEBUG_ESTIMATORS_
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3, "ESTIMATORS: Packet loss will be: [%f] RTT will be: [%f ms]\n",
									  rtp_session->estimators[EST_LOSS]->val_estimate_last, rtp_session->estimators[EST_RTT]->val_estimate_last);
#endif

					if (rtp_session->rtcp_frame.reports[i].loss_avg != old_avg) {
						/*getting bad*/
						if (switch_kalman_is_slow_link(rtp_session->estimators[EST_LOSS],
													   rtp_session->estimators[EST_RTT])) {
							/* going to minimum bitrate */
#ifdef DEBUG_ESTIMATORS_
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3, "Slow link conditions: Loss average: [%d %%], Previous loss: [%d %%]. \
																	Going to minimum bitrate!",rtp_session->rtcp_frame.reports[i].loss_avg, old_avg);
#endif
							switch_core_media_codec_control(rtp_session->session, SWITCH_MEDIA_TYPE_AUDIO,
															SWITCH_IO_WRITE, SCC_AUDIO_ADJUST_BITRATE, SCCT_STRING, "minimum", SCCT_NONE, NULL, NULL, NULL);
							/* if after going to minimum bitrate we still have packet loss then we increase ptime. TODO */

						} else if (packet_loss_increase && (rtp_session->estimators[EST_LOSS]->val_estimate_last >= 5)) {
							/* sudden change in the mean value of packet loss percentage */
							switch_core_media_codec_control(rtp_session->session, SWITCH_MEDIA_TYPE_AUDIO,
															SWITCH_IO_WRITE, SCC_AUDIO_ADJUST_BITRATE,
															SCCT_STRING, "decrease",
															SCCT_NONE, NULL, NULL, NULL);
#ifdef DEBUG_ESTIMATORS_
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3,"Sudden change in the mean value of packet loss percentage !\n");
#endif
							switch_core_media_codec_control(rtp_session->session, SWITCH_MEDIA_TYPE_AUDIO,
															SWITCH_IO_WRITE, SCC_AUDIO_PACKET_LOSS, SCCT_INT,
															(void *)&rtp_session->rtcp_frame.reports[i].loss_avg,
															SCCT_NONE, NULL, NULL, NULL);

						} else if (rtt_valid && !rtt_increase && rtp_session->estimators[EST_LOSS]->val_estimate_last >= rtp_session->rtcp_frame.reports[i].loss_avg ) {
							/* lossy because of congestion (queues full somewhere -> some packets are dropped , but RTT is good ), packet loss with many small gaps */
#ifdef DEBUG_ESTIMATORS_
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3, "packet loss, but RTT is not bad\n");
#endif
							switch_core_media_codec_control(rtp_session->session, SWITCH_MEDIA_TYPE_AUDIO,
															SWITCH_IO_WRITE, SCC_AUDIO_PACKET_LOSS, SCCT_INT,
															(void *)&rtp_session->rtcp_frame.reports[i].loss_avg,
															SCCT_NONE, NULL, NULL, NULL);

						} else if ((rtp_session->estimators[EST_LOSS]->val_estimate_last < 1) && packet_loss_increase) {
#ifdef DEBUG_ESTIMATORS_
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3, "small packet loss average\n");
#endif
							/*small loss_avg*/
							switch_core_media_codec_control(rtp_session->session, SWITCH_MEDIA_TYPE_AUDIO,
															SWITCH_IO_WRITE, SCC_AUDIO_ADJUST_BITRATE,
															SCCT_STRING, "default",
															SCCT_NONE, NULL, NULL, NULL);

							switch_core_media_codec_control(rtp_session->session, SWITCH_MEDIA_TYPE_AUDIO,
															SWITCH_IO_WRITE, SCC_AUDIO_PACKET_LOSS, SCCT_INT,
															(void *)&rtp_session->rtcp_frame.reports[i].loss_avg,
															SCCT_NONE, NULL, NULL, NULL);

						} else if ((rtp_session->estimators[EST_LOSS]->val_estimate_last < 5) &&
								   (rtp_session->rtcp_frame.reports[i].rtt_avg < rtp_session->estimators[EST_RTT]->val_estimate_last))  {

							/* estimate that packet loss will decrease, we can increase the bitrate */
							switch_core_media_codec_control(rtp_session->session, SWITCH_MEDIA_TYPE_AUDIO,
															SWITCH_IO_WRITE, SCC_AUDIO_ADJUST_BITRATE,
															SCCT_STRING, "increase",
															SCCT_NONE, NULL, NULL, NULL);

							switch_core_media_codec_control(rtp_session->session, SWITCH_MEDIA_TYPE_AUDIO,
															SWITCH_IO_WRITE, SCC_AUDIO_PACKET_LOSS, SCCT_INT,
															(void *)&rtp_session->rtcp_frame.reports[i].loss_avg,
															SCCT_NONE, NULL, NULL, NULL);

						} else {
							/* *do nothing about bitrate, just pass the packet loss to the codec */
#ifdef DEBUG_ESTIMATORS_
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3,"do nothing about bitrate, just pass the packet loss to the codec\n");
#endif
							switch_core_media_codec_control(rtp_session->session, SWITCH_MEDIA_TYPE_AUDIO,
															SWITCH_IO_WRITE, SCC_AUDIO_PACKET_LOSS, SCCT_INT,
															(void *)&rtp_session->rtcp_frame.reports[i].loss_avg,
															SCCT_NONE, NULL, NULL, NULL);
						}
					}
				} else {
					if (!rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && rtp_session->rtcp_frame.reports[i].loss_avg != old_avg) {
						switch_core_media_codec_control(rtp_session->session, SWITCH_MEDIA_TYPE_AUDIO,
														SWITCH_IO_WRITE, SCC_AUDIO_PACKET_LOSS, SCCT_INT,
														(void *)&rtp_session->rtcp_frame.reports[i].loss_avg,
														SCCT_NONE, NULL, NULL, NULL);
					}
				}

				report++;
			}
			rtp_session->rtcp_frame.report_count = (uint16_t)i;
				




			rtp_session->rtcp_fresh_frame = 1;
			rtp_session->stats.rtcp.peer_ssrc = ntohl(packet_ssrc);
		}
	}

	if (msg->header.type > 194 && msg->header.type < 255) {
		status = SWITCH_STATUS_SUCCESS;
	}

	return status;
}


static switch_status_t process_rtcp_packet(switch_rtp_t *rtp_session, switch_size_t *bytes)
{
	switch_size_t len;
	switch_size_t remain = *bytes;
	switch_status_t status = SWITCH_STATUS_FALSE;
	rtcp_msg_t *msg = rtp_session->rtcp_recv_msg_p;

	if (remain < sizeof(switch_rtcp_ext_hdr_t) || remain > sizeof(rtcp_msg_t)) {
		return status;
	}
	if (msg->header.version != 2) {
		if (msg->header.version == 0) {
			if (rtp_session->ice.ice_user) {
				switch_rtp_pvt_handle_ice(rtp_session, &rtp_session->rtcp_ice, (void *) msg, *bytes);
			}
			return SWITCH_STATUS_SUCCESS;
		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session),
							  SWITCH_LOG_WARNING, "Received an unsupported RTCP packet version %d\n", msg->header.version);
			return SWITCH_STATUS_FALSE;
		}
	}

	do {
		len = ((switch_size_t)ntohs(msg->header.length) * 4) + 4;

		if (msg->header.version != 2 || !(msg->header.type > 191 && msg->header.type < 210)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
							  "INVALID RTCP PACKET TYPE %d VER %d LEN %" SWITCH_SIZE_T_FMT "\n", msg->header.type,
							  msg->header.version, len);
			status = SWITCH_STATUS_BREAK;
			break;
		}

		//switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_CRIT,
		//"WTF BYTES %ld REMAIN %ld PACKET TYPE %d LEN %ld\n", *bytes, remain, msg->header.type, len);

		if (len > remain) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
							  "RTCP INVALID LENGTH %" SWITCH_SIZE_T_FMT "\n", len);
			len = remain;
		}

		status = process_rtcp_report(rtp_session, msg, len);

		if (remain > len) {
			unsigned char *p = (unsigned char *) msg;
			p += len;
			msg = (rtcp_msg_t *) p;
		}

		remain -= len;

	} while (remain >= 4);

	return status;
}

static switch_status_t read_rtcp_packet(switch_rtp_t *rtp_session, switch_size_t *bytes, switch_frame_flag_t *flags)
{
	switch_status_t status = SWITCH_STATUS_FALSE;
	switch_dtls_t *rtcp_dtls = NULL;
	switch_bool_t rtcp_dtls_input = SWITCH_FALSE;
	char *b;

	if (!rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) {
		return SWITCH_STATUS_FALSE;
	}

	switch_assert(bytes);

	*bytes = sizeof(rtcp_msg_t);

	if ((status = switch_socket_recvfrom(rtp_session->rtcp_from_addr, rtp_session->rtcp_sock_input, 0, (void *) rtp_session->rtcp_recv_msg_p, bytes))
		!= SWITCH_STATUS_SUCCESS) {
		*bytes = 0;
	}
	b = (char *) rtp_session->rtcp_recv_msg_p;
	if (*bytes && (*b == 0 || *b == 1)) {
		if (rtp_session->pvt_rtcp_stun_dispatch_hook) {
			rtp_session->pvt_rtcp_stun_dispatch_hook(rtp_session->pvt_lock_test_hook_data);
		}
		switch_rtp_pvt_handle_ice(rtp_session, &rtp_session->rtcp_ice,
			(void *) rtp_session->rtcp_recv_msg_p, *bytes);
		*bytes = 0;
	}

	switch_mutex_lock(rtp_session->ice_mutex);
	if (rtp_session->rtcp_dtls) {
		rtcp_dtls = rtp_session->rtcp_dtls;
		if (*bytes && (*b >= 20) && (*b <= 64)) {
			rtcp_dtls_input = SWITCH_TRUE;
			rtcp_dtls->bytes = *bytes;
			rtcp_dtls->data = (void *) rtp_session->rtcp_recv_msg_p;
		} else {
			rtcp_dtls->bytes = 0;
			rtcp_dtls->data = NULL;
		}

		do_dtls(rtp_session, rtcp_dtls);
		if (rtp_session->pvt_rtcp_dtls_post_process_hook) {
			rtp_session->pvt_rtcp_dtls_post_process_hook(rtp_session->pvt_lock_test_hook_data);
		}

		if (rtp_session->rtcp_dtls != rtcp_dtls) {
			if (rtcp_dtls_input) {
				*bytes = 0;
			}
		} else if (rtcp_dtls->bytes) {
			*bytes = 0;
		}
	}

#ifdef ENABLE_SRTP
	if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV] && rtp_session->rtcp_recv_msg_p->header.version == 2) {
		//if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV] && (!rtp_session->ice.ice_user || rtp_session->rtcp_recv_msg_p->header.version == 2)) {
		int sbytes = (int) *bytes;
		srtp_err_status_t stat = 0;


		if (!rtp_session->flags[SWITCH_RTP_FLAG_SECURE_RECV_MKI]) {
			stat = srtp_unprotect_rtcp(rtp_session->recv_ctx[rtp_session->srtp_idx_rtcp], &rtp_session->rtcp_recv_msg_p->header, &sbytes);
		} else {
			stat = srtp_unprotect_rtcp_mki(rtp_session->recv_ctx[rtp_session->srtp_idx_rtcp], &rtp_session->rtcp_recv_msg_p->header, &sbytes, 1);
		}

		if (stat) {
			//++rtp_session->srtp_errs[rtp_session->srtp_idx_rtp]++;
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "RTCP UNPROTECT ERR\n");
		} else {
			//rtp_session->srtp_errs[rtp_session->srtp_idx_rtp] = 0;
		}

		*bytes = sbytes;

	}
#endif

	switch_mutex_unlock(rtp_session->ice_mutex);


	/* RTCP Auto ADJ */
	if (*bytes && rtp_session->flags[SWITCH_RTP_FLAG_RTCP_AUTOADJ] &&  switch_sockaddr_get_port(rtp_session->rtcp_from_addr)) {
		if (!switch_cmp_addr(rtp_session->rtcp_from_addr, rtp_session->rtcp_remote_addr, SWITCH_FALSE)) {
				if (++rtp_session->rtcp_autoadj_tally >= rtp_session->rtcp_autoadj_threshold) {
					const char *err;
					uint32_t old = rtp_session->remote_rtcp_port;
					const char *tx_host;
					const char *old_host;
					char bufa[50], bufb[50];

					tx_host = switch_get_addr(bufa, sizeof(bufa), rtp_session->rtcp_from_addr);
					old_host = switch_get_addr(bufb, sizeof(bufb), rtp_session->rtcp_remote_addr);

					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO,
									  "Auto Changing %s RTCP port from %s:%u to %s:%u\n", rtp_type(rtp_session), old_host, old, tx_host,
									  switch_sockaddr_get_port(rtp_session->rtcp_from_addr));


					rtp_session->eff_remote_host_str = switch_core_strdup(rtp_session->pool, tx_host);
					rtp_session->remote_rtcp_port = switch_sockaddr_get_port(rtp_session->rtcp_from_addr);
					status = enable_remote_rtcp_socket(rtp_session, &err);
					rtp_session->rtcp_auto_adj_used = 1;

					if ((rtp_session->rtp_bugs & RTP_BUG_ALWAYS_AUTO_ADJUST)) {
						switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_RTCP_AUTOADJ);
					} else {
						switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_RTCP_AUTOADJ);
					}
				}
			} else {

				if ((rtp_session->rtp_bugs & RTP_BUG_ALWAYS_AUTO_ADJUST)) {
					switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_RTCP_AUTOADJ);
				} else {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session),
									  SWITCH_LOG_DEBUG, "Correct %s RTCP ip/port confirmed.\n", rtp_type(rtp_session));
					switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_RTCP_AUTOADJ);
				}
				rtp_session->rtcp_auto_adj_used = 0;

			}
	}

	if (*bytes) {
		return process_rtcp_packet(rtp_session, bytes);
	}

	return status;
}

static void check_timeout(switch_rtp_t *rtp_session)
{

	switch_time_t now = switch_micro_time_now();
	uint32_t elapsed = 0;

	if (now >= rtp_session->last_media) {
		elapsed = (now - rtp_session->last_media) / 1000;
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1,
					  "%s MEDIA TIMEOUT %s %d/%d", switch_core_session_get_name(rtp_session->session), rtp_type(rtp_session),
					  elapsed, rtp_session->media_timeout);

	if (elapsed > rtp_session->media_timeout) {
		switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);

		if (switch_channel_has_variable_prefix(channel, "execute_on_media_timeout") == SWITCH_STATUS_SUCCESS) {
			if (!switch_channel_test_flag(channel, CF_MEDIA_TIMEOUT_FIRED)) {
				switch_channel_set_flag(channel, CF_MEDIA_TIMEOUT_FIRED);
				switch_channel_execute_on(channel, "execute_on_media_timeout");
				switch_channel_clear_flag(channel, CF_MEDIA_READABLE_FIRED);
			}
		} else {
			if (switch_telnyx_sip_on_media_timeout(channel, rtp_session)) {
				switch_channel_hangup(channel, SWITCH_CAUSE_MEDIA_TIMEOUT);
			} else {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "%s Reset rtp media timer\n", rtp_session_name(rtp_session));
				switch_rtp_reset_media_timer(rtp_session);
			}
		}
	}
}

static int rtp_common_read(switch_rtp_t *rtp_session, switch_payload_t *payload_type,
						   payload_map_t **pmapP, switch_frame_flag_t *flags, switch_io_flag_t io_flags)
{

	switch_channel_t *channel = NULL;
	switch_size_t bytes = 0;
	switch_size_t rtcp_bytes = 0;
	switch_status_t status = SWITCH_STATUS_SUCCESS, poll_status = SWITCH_STATUS_SUCCESS;
	switch_status_t rtcp_status = SWITCH_STATUS_SUCCESS, rtcp_poll_status = SWITCH_STATUS_SUCCESS;
	int check = 0;
	int ret = -1;
	int sleep_mss = 1000;
	int poll_sec = TELNYX_RTP_DEFAULT_POLL_TIMEOUT_S;
	int poll_loop = 0;
	int fdr = 0;
	int rtcp_fdr = 0;
	int hot_socket = 0;
	int read_loops = 0;
	int slept = 0;
	switch_bool_t got_jb = SWITCH_FALSE;
	switch_bool_t remote_addr_advertised = SWITCH_FALSE;

	if (!switch_rtp_ready(rtp_session)) {
		return -1;
	}

	if (rtp_session->session) {
		channel = switch_core_session_get_channel(rtp_session->session);
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER]) {
		sleep_mss = rtp_session->timer.interval * 1000;
	}
	poll_sec = rtp_session->poll_timeout_s;

	READ_INC(rtp_session);
	rtp_session->inject_dos.read_rejects_left = RTP_MAX_REJECTED_PACKETS_PER_READ;

	//io_flags = io_flags | SWITCH_IO_FLAG_NOBLOCK;
	//rtp_session->flags[SWITCH_RTP_FLAG_AUTOADJ] = 1;
	{
		const char *val = NULL;
		if ((channel && (val = switch_channel_get_variable(channel, "telnyx_voicemail")) && switch_true(val))) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG7, "Turning SWITCH_RTP_FLAG_AUTOADJ on, as required by telnyx_voicemail\n");
			rtp_session->flags[SWITCH_RTP_FLAG_AUTOADJ] = 1;
		}
	}

	while (switch_rtp_ready(rtp_session)) {
		int do_cng = 0;
		int read_pretriggered = 0;
		switch_bool_t retry_rejected = SWITCH_FALSE;
		int has_rtcp = 0;
		int got_rtp_poll = 0;

		bytes = 0;

		/* A read that has used its reject budget ends here instead of going round again
		 * (DATAWAIT, a late timed read): it would only find the socket readable and take
		 * nothing from it. The next read starts with a new budget. */
		if (!rtp_session->inject_dos.read_rejects_left) {
			return_cng_frame();
		}

		if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] &&
			!(io_flags & SWITCH_IO_FLAG_BUNDLE_DRAIN) &&
			!(io_flags & SWITCH_IO_FLAG_NOBLOCK) &&
			!rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] &&
			!rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] &&
			!rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] &&
			rtp_session->read_pollfd) {

			if (rtp_session->jb && !rtp_session->pause_jb && jb_valid(rtp_session)) {
				while (switch_rtp_ready(rtp_session) && switch_poll(rtp_session->read_pollfd, 1, &fdr, 0) == SWITCH_STATUS_SUCCESS) {
					status = read_rtp_packet(rtp_session, &bytes, flags, pmapP, SWITCH_STATUS_SUCCESS, SWITCH_FALSE, NULL);

					if (status == SWITCH_STATUS_GENERR) {
						ret = -1;
						goto end;
					}

					if (bytes && rtp_should_bypass_audio_jb(rtp_session)) {
						read_pretriggered = 1;
						break;
					}

					if ((*flags & SFF_RTCP)) {
						*flags &= ~SFF_RTCP;
						has_rtcp = 1;
						read_pretriggered = 0;
						goto rtcp;
					}

					if (status == SWITCH_STATUS_BREAK) {
						read_pretriggered = 1;
						break;
					}

					/* After this read's own result is handled: once the public read has used its
					 * reject budget, a sender that keeps the socket readable must not keep this
					 * drain going. */
					if (!rtp_session->inject_dos.read_rejects_left) {
						break;
					}
				}

			} else if ((rtp_session->flags[SWITCH_RTP_FLAG_AUTOFLUSH] || rtp_session->flags[SWITCH_RTP_FLAG_STICKY_FLUSH])) {

				if (switch_poll(rtp_session->read_pollfd, 1, &fdr, 0) == SWITCH_STATUS_SUCCESS) {
					status = read_rtp_packet(rtp_session, &bytes, flags, pmapP, SWITCH_STATUS_SUCCESS, SWITCH_FALSE, &retry_rejected);
					if (status == SWITCH_STATUS_GENERR) {
						ret = -1;
						goto end;
					}

					if ((*flags & SFF_RTCP)) {
						*flags &= ~SFF_RTCP;
						has_rtcp = 1;
						read_pretriggered = 0;
						goto rtcp;
					}

					/* switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Initial (%i) %d\n", status, bytes); */
					if (status != SWITCH_STATUS_FALSE && !retry_rejected) {
						read_pretriggered = 1;
					}

					if (bytes) {
						if (switch_poll(rtp_session->read_pollfd, 1, &fdr, 0) == SWITCH_STATUS_SUCCESS) {
							rtp_session->hot_hits++;//+= rtp_session->samples_per_interval;

							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG10, "%s Hot Hit %d\n",
											  rtp_session_name(rtp_session),
											  rtp_session->hot_hits);
						} else {
							rtp_session->hot_hits = 0;
						}
					}

					if (rtp_session->hot_hits > 1 && !rtp_session->sync_packets) {// >= (rtp_session->samples_per_second * 30)) {
						hot_socket = 1;
					}
				} else {
					rtp_session->hot_hits = 0;
				}
			}

			if (rtp_session->flags[SWITCH_RTP_FLAG_TEXT]) {
				///NOOP
			} else if (hot_socket && (rtp_session->hot_hits % 10) != 0) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG10, "%s timer while HOT\n", rtp_session_name(rtp_session));
				switch_core_timer_next(&rtp_session->timer);
			} else if (hot_socket) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG10, "%s skip timer once\n", rtp_session_name(rtp_session));
				rtp_session->sync_packets++;
				switch_core_timer_sync(&rtp_session->timer);
				reset_jitter_seq(rtp_session);
			} else {

				if (rtp_session->sync_packets) {

					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG10,
									  "%s Auto-Flush catching up %d packets (%d)ms.\n",
									  rtp_session_name(rtp_session),
									  rtp_session->sync_packets, (rtp_session->ms_per_packet * rtp_session->sync_packets) / 1000);
					if (!rtp_session->flags[SWITCH_RTP_FLAG_PAUSE]) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3, "%s syncing %d %s packet(s)\n",
										 rtp_session_name(rtp_session),
										  rtp_session->sync_packets, rtp_type(rtp_session));

						rtp_session->bad_stream++;
						rtp_session->stats.inbound.flaws += rtp_session->sync_packets;
						rtp_session->stats.inbound.cumulative_flaws += rtp_session->sync_packets;
						rtp_session->stats.inbound.pp_packet_lost += rtp_session->sync_packets;
						rtp_session->stats.inbound.pp_packet_counter += rtp_session->sync_packets;

						if (rtp_session->stats.inbound.error_log) {
							rtp_session->stats.inbound.error_log->flaws += rtp_session->sync_packets;
						}
					}

					switch_core_timer_sync(&rtp_session->timer);
					reset_jitter_seq(rtp_session);
					rtp_session->hot_hits = 0;
				} else {
					if (slept) {
						switch_cond_next();
					} else {
						if (rtp_session->skip_timer) {
							rtp_session->skip_timer = 0;
							switch_cond_next();
						} else {
							switch_core_timer_next(&rtp_session->timer);
						}
						slept++;
					}

				}

				rtp_session->sync_packets = 0;
			}
		}

		rtp_session->stats.read_count++;

	recvfrom:

		if (!read_pretriggered) {
			bytes = 0;
		}
		read_loops++;
		//poll_loop = 0;

		if (!switch_rtp_ready(rtp_session)) {
			break;
		}

		if ((io_flags & SWITCH_IO_FLAG_BUNDLE_DRAIN) && rtp_session->read_pollfd) {
			int pt = (io_flags & SWITCH_IO_FLAG_NOBLOCK) ? 0 : 1000;

			do_2833(rtp_session);
			poll_status = switch_poll(rtp_session->read_pollfd, 1, &fdr, pt);

		} else if (!rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] && rtp_session->read_pollfd) {
			int pt = poll_sec * 1000000;

			do_2833(rtp_session);

			if (rtp_session->dtmf_data.out_digit_dur > 0 || rtp_session->dtmf_data.in_digit_sanity || rtp_session->sending_dtmf ||
				switch_queue_size(rtp_session->dtmf_data.dtmf_queue) || switch_queue_size(rtp_session->dtmf_data.dtmf_inqueue)) {
				pt = 20000;
			}

			if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && !rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA]) {
				pt = 100000;
			}

			if (rtp_session->vb && !rtp_session->pause_jb) {
				if (switch_jb_poll(rtp_session->vb)) {
					pt = 1000;
				}
			}

			if ((io_flags & SWITCH_IO_FLAG_NOBLOCK)) {
				pt = 0;
			}

			//switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "POLL\n");
			poll_status = switch_poll(rtp_session->read_pollfd, 1, &fdr, pt);

			if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && poll_status != SWITCH_STATUS_SUCCESS && rtp_session->media_timeout && rtp_session->last_media) {
				check_timeout(rtp_session);
			}

			if (!rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && rtp_session->dtmf_data.out_digit_dur > 0) {
				return_cng_frame();
			}

			if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && rtp_session->flags[SWITCH_RTP_FLAG_BREAK]) {
				switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_BREAK);
				bytes = 0;
				reset_jitter_seq(rtp_session);
				return_cng_frame();
			}

		}

		if (io_flags & SWITCH_IO_FLAG_BUNDLE_DRAIN) {
			got_jb = SWITCH_FALSE;
		} else if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
			got_jb = (rtp_session->vb && !rtp_session->pause_jb && switch_jb_poll(rtp_session->vb));
		} else {
			got_jb = SWITCH_TRUE;
		}

		if (poll_status == SWITCH_STATUS_SUCCESS || got_jb) {

			got_rtp_poll = 1;

			if (read_pretriggered) {
				read_pretriggered = 0;
			} else {
				
				
				status = read_rtp_packet(rtp_session, &bytes, flags, pmapP, poll_status, got_jb, &retry_rejected);

				if (status == SWITCH_STATUS_GENERR) {
					ret = -1;
					goto end;
				}

				if (rtp_session->max_missed_packets && read_loops == 1 && !rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] &&
					!rtp_session->flags[SWITCH_RTP_FLAG_UDPTL]) {
					if (bytes && status == SWITCH_STATUS_SUCCESS) {
						rtp_session->missed_count = 0;
					} else {
						if (rtp_session->media_timeout && rtp_session->last_media) {
							check_timeout(rtp_session);
						} else {
							if (++rtp_session->missed_count >= rtp_session->max_missed_packets) {
								ret = -2;
								goto end;
							}
						}
					}
				}

				if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
					//switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_CRIT, "Read bytes (%i) %ld\n", status, bytes);

					if (bytes == 0) {
						if (check_rtcp_and_ice(rtp_session) == -1) {
							ret = -1;
							goto end;
						}
						// This is dumb
						//switch_rtp_video_refresh(rtp_session);
						goto  rtcp;
					}
				}

				if ((*flags & SFF_PROXY_PACKET)) {
					ret = (int) bytes;
					goto end;
				}

				if ((*flags & SFF_RTCP)) {
					*flags &= ~SFF_RTCP;
					has_rtcp = 1;
					goto rtcp;
				}


			}
			poll_loop = 0;
		} else {

			if (!switch_rtp_ready(rtp_session)) {
				ret = -1;
				goto end;
			}

			if (!SWITCH_STATUS_IS_BREAK(poll_status) && poll_status != SWITCH_STATUS_TIMEOUT) {
				char tmp[128] = "";
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Poll failed with error: %d [%s]\n",
								  poll_status, switch_strerror_r(poll_status, tmp, sizeof(tmp)));
				ret = -1;
				goto end;
			}

			if (!rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] && !rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
				rtp_session->missed_count += (poll_sec * 1000) / (rtp_session->ms_per_packet ? rtp_session->ms_per_packet / 1000 : 20);
				bytes = 0;

				if (rtp_session->media_timeout && rtp_session->last_media) {
					check_timeout(rtp_session);
				} else if (rtp_session->max_missed_packets) {
					if (rtp_session->missed_count >= rtp_session->max_missed_packets) {
						ret = -2;
						goto end;
					}
				}
			}


			if (check_rtcp_and_ice(rtp_session) == -1) {
				ret = -1;
				goto end;
			}


			if ((!(io_flags & SWITCH_IO_FLAG_NOBLOCK)) &&
				(rtp_session->dtmf_data.out_digit_dur == 0) && !rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) {
				return_cng_frame();
			}
		}

	rtcp:

		if (rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) {
			rtcp_poll_status = SWITCH_STATUS_FALSE;

			if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX] && has_rtcp) {
				if (rtp_session->rtcp_recv_msg_p->header.version == 2) { //rtcp muxed
					rtp_session->rtcp_from_addr = rtp_session->from_addr;
					rtcp_status = rtcp_poll_status = SWITCH_STATUS_SUCCESS;
					rtcp_bytes = bytes;
				}

				has_rtcp = 0;

			} else if (rtp_session->rtcp_read_pollfd) {
				rtcp_poll_status = switch_poll(rtp_session->rtcp_read_pollfd, 1, &rtcp_fdr, 0);
			}

			if (rtcp_poll_status == SWITCH_STATUS_SUCCESS) {

				if (!rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
					rtcp_status = read_rtcp_packet(rtp_session, &rtcp_bytes, flags);
				}

				if (rtcp_status == SWITCH_STATUS_SUCCESS) {
					switch_rtp_reset_media_timer(rtp_session);
					
					if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_PASSTHRU]) {
						switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
						const char *uuid = switch_channel_get_partner_uuid(channel);

						if (uuid) {
							switch_core_session_t *other_session;
							switch_rtp_t *other_rtp_session = NULL;

							if ((other_session = switch_core_session_locate(uuid))) {
								switch_channel_t *other_channel = switch_core_session_get_channel(other_session);
								if ((other_rtp_session = switch_channel_get_private(other_channel, "__rtcp_audio_rtp_session")) &&
									other_rtp_session->rtcp_sock_output &&
									switch_rtp_test_flag(other_rtp_session, SWITCH_RTP_FLAG_ENABLE_RTCP)) {
									other_rtp_session->rtcp_send_msg = rtp_session->rtcp_recv_msg;

#ifdef ENABLE_SRTP
									switch_mutex_lock(other_rtp_session->ice_mutex);
									if (switch_rtp_test_flag(other_rtp_session, SWITCH_RTP_FLAG_SECURE_SEND)) {
										int stat = 0;
										int sbytes = (int) rtcp_bytes;
										
										if (!other_rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_MKI]) {
											stat = srtp_protect_rtcp(other_rtp_session->send_ctx[rtp_session->srtp_idx_rtcp], &other_rtp_session->rtcp_send_msg.header, &sbytes);
										} else {
											stat = srtp_protect_rtcp_mki(other_rtp_session->send_ctx[other_rtp_session->srtp_idx_rtcp], &other_rtp_session->rtcp_send_msg.header, &sbytes, 1, SWITCH_CRYPTO_MKI_INDEX);
										}

										if (stat) {
											switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Error: SRTP RTCP protection failed with code %d\n", stat);
										}
										rtcp_bytes = sbytes;
									}
									switch_mutex_unlock(other_rtp_session->ice_mutex);
#endif

									if (switch_socket_sendto(other_rtp_session->rtcp_sock_output, other_rtp_session->rtcp_remote_addr, 0,
															 (const char*)&other_rtp_session->rtcp_send_msg, &rtcp_bytes ) != SWITCH_STATUS_SUCCESS) {
										switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,"RTCP packet not written\n");
									}


								}
								switch_core_session_rwunlock(other_session);
							}
						}

					}

					if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
						process_rtcp_packet(rtp_session, &rtcp_bytes);
						ret = 1;

						continue;
					}
				}
			}
		}

		if ((!(io_flags & SWITCH_IO_FLAG_NOBLOCK)) &&
			(rtp_session->dtmf_data.out_digit_dur == 0) && !got_rtp_poll) {
			return_cng_frame();
		}

		if (!bytes && (io_flags & SWITCH_IO_FLAG_NOBLOCK)) {
			rtp_session->missed_count = 0;
			ret = 0;
			goto end;
		}

		/* ignore packets not meant for us unless the auto-adjust window is open (ice mode has its own alternatives to this) */
#ifdef IGNORE_CN_AUTOADJUST
		if (!using_ice(rtp_session) && bytes) {
			if (rtp_session->flags[SWITCH_RTP_FLAG_AUTOADJ]) {
				if (rtp_session->last_rtp_hdr.pt == rtp_session->cng_pt || rtp_session->last_rtp_hdr.pt == 13) {
					goto recvfrom;

				}
			} else if (!(rtp_session->rtp_bugs & RTP_BUG_ACCEPT_ANY_PACKETS) && !switch_cmp_addr(rtp_session->rtp_from_addr, rtp_session->remote_addr, SWITCH_FALSE)) {
				goto recvfrom;
			}
		}
#else
		if (!using_ice(rtp_session) && bytes) {
			if (!rtp_session->flags[SWITCH_RTP_FLAG_AUTOADJ] && !(rtp_session->rtp_bugs & RTP_BUG_ACCEPT_ANY_PACKETS) && !switch_cmp_addr(rtp_session->rtp_from_addr, rtp_session->remote_addr, SWITCH_FALSE)) {
				goto recvfrom;
			}
		}
#endif

		remote_addr_advertised = SWITCH_FALSE;

		if (bytes >= 5 && rtp_session->autoadj_wait_for_advertised_interval && switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_AUTOADJ) &&
				!using_ice(rtp_session) && !(rtp_session->rtp_bugs & RTP_BUG_ACCEPT_ANY_PACKETS)) {
			/* Decide from the source the adjustment below moves to. from_host_str is written only for
			 * RTP on the learning path, so it can name an earlier datagram (UDPTL never writes it). */
			char from_host[64];

			remote_addr_advertised = rtp_is_remote_address_advertised_host(rtp_session,
				switch_get_addr(from_host, sizeof(from_host), rtp_session->rtp_from_addr));
		}

		if (bytes >= 5 && rtp_session->flags[SWITCH_RTP_FLAG_AUTOADJ] && switch_sockaddr_get_port(rtp_session->rtp_from_addr)) {
			const char *rtp_auto_adjust_always = NULL;
			if (channel) {
				rtp_auto_adjust_always = switch_channel_get_variable(channel, "rtp_auto_adjust_always");
			}

			if (!switch_cmp_addr(rtp_session->rtp_from_addr, rtp_session->remote_addr, SWITCH_FALSE)) {
				if (++rtp_session->autoadj_tally >= rtp_session->autoadj_threshold || (rtp_session->autoadj_wait_for_advertised_interval && remote_addr_advertised)) {
					const char *err;
					uint32_t old = rtp_session->eff_remote_port;
					const char *tx_host;
					const char *old_host;
					char bufa[50], bufb[50];
					char adj_port[6];

					tx_host = switch_get_addr(bufa, sizeof(bufa), rtp_session->rtp_from_addr);
					old_host = switch_get_addr(bufb, sizeof(bufb), rtp_session->remote_addr);

					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO,
									  "Auto Changing %s port from %s:%u to %s:%u\n", rtp_type(rtp_session), old_host, old, tx_host,
									  switch_sockaddr_get_port(rtp_session->rtp_from_addr));

					rtp_session->autoadj_last_ts = switch_time_now();

					if (channel) {
						char varname[80] = "";

						switch_snprintf(varname, sizeof(varname), "remote_%s_ip_reported", rtp_type(rtp_session));
						switch_channel_set_variable(channel, varname, switch_channel_get_variable(channel, "remote_media_ip"));

						switch_snprintf(varname, sizeof(varname), "remote_%s_ip", rtp_type(rtp_session));
						switch_channel_set_variable(channel, varname, tx_host);

						switch_snprintf(varname, sizeof(varname), "remote_%s_port_reported", rtp_type(rtp_session));
						switch_snprintf(adj_port, sizeof(adj_port), "%u", switch_sockaddr_get_port(rtp_session->rtp_from_addr));
						switch_channel_set_variable(channel, varname, switch_channel_get_variable(channel, "remote_media_port"));

						switch_snprintf(varname, sizeof(varname), "remote_%s_port", rtp_type(rtp_session));
						switch_channel_set_variable(channel, varname, adj_port);

						switch_snprintf(varname, sizeof(varname), "rtp_auto_adjust_%s", rtp_type(rtp_session));
						switch_channel_set_variable(channel, varname, "true");
					}

					rtp_session->auto_adj_used = 1;
					switch_rtp_set_remote_address(rtp_session, tx_host, switch_sockaddr_get_port(rtp_session->rtp_from_addr), 0, SWITCH_FALSE, &err);
					if ((!zstr(rtp_auto_adjust_always) && switch_true(rtp_auto_adjust_always)) || (rtp_session->rtp_bugs & RTP_BUG_ALWAYS_AUTO_ADJUST)) {
						switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_AUTOADJ);
						switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_RTCP_AUTOADJ);
					} else if (!rtp_session->autoadj_wait_for_advertised_interval || remote_addr_advertised) {
						switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_AUTOADJ);
					}

					if (rtp_session->ice.ice_user) {
						rtp_session->ice.addr = rtp_session->remote_addr;
					}
				}
			} else {
				if ((!zstr(rtp_auto_adjust_always) && switch_true(rtp_auto_adjust_always)) || (rtp_session->rtp_bugs & RTP_BUG_ALWAYS_AUTO_ADJUST) ||
					(rtp_session->autoadj_wait_for_advertised_interval && !remote_addr_advertised)) {
					switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_AUTOADJ);
					switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_RTCP_AUTOADJ);
				} else {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "Correct %s ip/port confirmed.\n", rtp_type(rtp_session));
					switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_AUTOADJ);
				}

				rtp_session->auto_adj_used = 0;
			}
		}

		if (bytes >= 5 && rtp_session->flags[SWITCH_RTP_FLAG_AUTOADJ] && !(rtp_session->rtp_bugs & RTP_BUG_ALWAYS_AUTO_ADJUST) && rtp_session->autoadj_window) {
			if ((!rtp_session->autoadj_wait_for_advertised_interval || remote_addr_advertised) && --rtp_session->autoadj_window == 0) {
				switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_AUTOADJ);
			} else if (rtp_session->autoadj_wait_for_advertised_interval && !remote_addr_advertised && rtp_session->autoadj_last_ts &&
							switch_time_now() - rtp_session->autoadj_last_ts >= rtp_session->autoadj_wait_for_advertised_interval) {

				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO, "Closing auto-adjustment window after [%dms]", rtp_session->autoadj_wait_for_advertised_interval / 1000);
				switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_AUTOADJ);
			}
		}

		check = !bytes;

		if (rtp_session->flags[SWITCH_RTP_FLAG_FLUSH]) {
			bytes = do_flush(rtp_session, SWITCH_FALSE, bytes);
			switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_FLUSH);
		}

		if ((!bytes && rtp_session->flags[SWITCH_RTP_FLAG_BREAK]) || (bytes && bytes == 4 && *((int *) &rtp_session->recv_msg) == UINT_MAX)) {
			switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_BREAK);

			if (!rtp_session->flags[SWITCH_RTP_FLAG_NOBLOCK] || !rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] ||
				rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] || rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] ||
				(bytes && bytes < 5) || (!bytes && poll_loop)) {
				bytes = 0;
				reset_jitter_seq(rtp_session);
				return_cng_frame();
			}
		}

		if (bytes && bytes < 5) {
			continue;
		}

		if (!bytes && poll_loop) {
			goto recvfrom;
		}

		if (bytes && rtp_session->last_rtp_hdr.m && rtp_session->last_rtp_hdr.pt != rtp_session->recv_te &&
			!rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] &&
			!rtp_session->flags[SWITCH_RTP_FLAG_TEXT] &&
			!rtp_session->flags[SWITCH_RTP_FLAG_BUNDLE_ACCEPT_ANY_PT] &&
			!(rtp_session->rtp_bugs & RTP_BUG_IGNORE_MARK_BIT)) {
			rtp_flush_read_buffer(rtp_session, SWITCH_RTP_FLUSH_ONCE);
		}

		if (rtp_session->last_rtp_hdr.pt == rtp_session->cng_pt || rtp_session->last_rtp_hdr.pt == 13) {
			*flags |= SFF_NOT_AUDIO;
		} else {
			*flags &= ~SFF_NOT_AUDIO; /* If this flag was already set, make sure to remove it when we get real audio */
		}

		if (rtp_session->flags[SWITCH_RTP_FLAG_TEXT]) {
			if (!bytes) {
				if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER]) {
					switch_core_timer_next(&rtp_session->timer);
				}
				return_cng_frame();
			} else {
				*payload_type = rtp_session->last_rtp_hdr.pt;
				ret = (int) bytes;
				goto end;
			}
		}

		if (bytes && (rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] || rtp_session->flags[SWITCH_RTP_FLAG_UDPTL])) {
			/* Fast PASS! */
			*flags |= SFF_PROXY_PACKET;

			if (rtp_session->flags[SWITCH_RTP_FLAG_UDPTL]) {
#if 0
				if (rtp_session->has_rtp && check_recv_payload(rtp_session)) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
									  "Ignoring udptl packet of size of %ld bytes that looks strikingly like a RTP packet.\n", (long)bytes);
					bytes = 0;
					goto do_continue;
				}
#endif
				*flags |= SFF_UDPTL_PACKET;
			}

			ret = (int) bytes;
			goto end;
		}

		if (bytes) {
			rtp_session->missed_count = 0;

			if (bytes < rtp_header_len) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "Ignoring invalid RTP packet size of %ld bytes.\n", (long)bytes);
				bytes = 0;
				goto do_continue;
			}

			if (rtp_session->last_rtp_hdr.pt && (rtp_session->last_rtp_hdr.pt == rtp_session->cng_pt || rtp_session->last_rtp_hdr.pt == 13)) {
				return_cng_frame();
			}
		}

		if (check || bytes) {
			do_2833(rtp_session);
		}

		if (bytes && rtp_session->recv_msg.header.version != 2) {
			uint8_t *data = (uint8_t *) RTP_BODY(rtp_session);

			//if (rtp_session->recv_msg.header.version == 0) {
			//	if (rtp_session->ice.ice_user) {
			//		switch_rtp_pvt_handle_ice(rtp_session, &rtp_session->ice, (void *) &rtp_session->recv_msg, bytes);
			//		goto recvfrom;
			//	}
			//}

			if (rtp_session->invalid_handler) {
				rtp_session->invalid_handler(rtp_session, rtp_session->sock_input, (void *) &rtp_session->recv_msg, bytes, rtp_session->rtp_from_addr);
			}

			memset(data, 0, 2);
			data[0] = 65;

			rtp_session->last_rtp_hdr.pt = rtp_session->cng_pt != INVALID_PT ? rtp_session->cng_pt : SWITCH_RTP_CNG_PAYLOAD;
			*flags |= SFF_CNG;
			*payload_type = (switch_payload_t) rtp_session->last_rtp_hdr.pt;
			ret = 2 + rtp_header_len;
			goto end;
		} else if (bytes) {
			rtp_session->stats.inbound.period_packet_count++;
		}


		/* Handle incoming RFC2833 packets */
		switch (handle_rfc2833(rtp_session, bytes, &do_cng)) {
		case RESULT_GOTO_END:
			goto end;
		case RESULT_GOTO_RECVFROM:
			goto recvfrom;
		case RESULT_GOTO_TIMERCHECK:
			goto timer_check;
		case RESULT_CONTINUE:
			status = SWITCH_STATUS_SUCCESS;
			goto result_continue;
		}

	result_continue:
	timer_check:

		if (!rtp_session->media_timeout && rtp_session->flags[SWITCH_RTP_FLAG_MUTE]) {
			do_cng++;
		}

		if (do_cng) {
			uint8_t *data = (uint8_t *) RTP_BODY(rtp_session);

			do_2833(rtp_session);

			if (rtp_session->last_cng_ts == rtp_session->last_read_ts + rtp_session->samples_per_interval) {
				rtp_session->last_cng_ts = 0;
			} else {
				rtp_session->last_cng_ts = rtp_session->last_read_ts + rtp_session->samples_per_interval;
			}

			memset(data, 0, 2);
			data[0] = 65;
			rtp_session->last_rtp_hdr.pt = rtp_session->cng_pt != INVALID_PT ? rtp_session->cng_pt : SWITCH_RTP_CNG_PAYLOAD;
			*flags |= SFF_CNG;
			*payload_type = (switch_payload_t) rtp_session->last_rtp_hdr.pt;
			ret = 2 + rtp_header_len;
			/* BUNDLE drain thread poll-timeouts produce CNG returns at ~1ms
			 * intervals. These are not real packet skips -- do not inflate the counter
			 * which is shared with the video engine stats via BUNDLE RTP session. */
			if (!(io_flags & SWITCH_IO_FLAG_BUNDLE_DRAIN)) {
				rtp_session->stats.inbound.skip_packet_count++;
			}
			goto end;
		}


		if (check || (bytes && !rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER])) {
			if (!bytes && rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER]) {	/* We're late! We're Late! */
				if (!rtp_session->flags[SWITCH_RTP_FLAG_NOBLOCK] && status == SWITCH_STATUS_BREAK) {
					switch_cond_next();
					continue;
				}



				if (!rtp_session->flags[SWITCH_RTP_FLAG_PAUSE] && !rtp_session->flags[SWITCH_RTP_FLAG_DTMF_ON] && !rtp_session->dtmf_data.in_digit_ts
					&& rtp_session->cng_count > (rtp_session->one_second * 2) && rtp_session->jitter_lead > JITTER_LEAD_FRAMES) {

					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "%s %s timeout\n",
									  rtp_session_name(rtp_session), rtp_type(rtp_session));

					if (rtp_session->media_timeout && rtp_session->last_media) {
						check_timeout(rtp_session);
					}

					if (rtp_session->stats.inbound.error_log) {
						rtp_session->stats.inbound.error_log->flaws++;
					}
					rtp_session->stats.inbound.flaws++;
					rtp_session->stats.inbound.cumulative_flaws++;
					rtp_session->stats.inbound.pp_packet_lost++;
					rtp_session->stats.inbound.pp_packet_counter++;
					do_mos(rtp_session);
				}

				rtp_session->cng_count++;
				return_cng_frame();
			}
		}

		rtp_session->cng_count = 0;

		if (status == SWITCH_STATUS_BREAK || bytes == 0) {
			if (!(io_flags & SWITCH_IO_FLAG_SINGLE_READ) && rtp_session->flags[SWITCH_RTP_FLAG_DATAWAIT]) {
				goto do_continue;
			}
			return_cng_frame();
		}

		if (rtp_session->flags[SWITCH_RTP_FLAG_GOOGLEHACK] && rtp_session->last_rtp_hdr.pt == 102) {
			rtp_session->last_rtp_hdr.pt = 97;
		}

		break;

	do_continue:

		if (!bytes && !rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] && !switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_VIDEO)) {

			if (sleep_mss) {
				switch_yield(sleep_mss);
			}
		}

	}

	if (switch_rtp_ready(rtp_session)) {
		*payload_type = (switch_payload_t) rtp_session->last_rtp_hdr.pt;

		if (*payload_type == SWITCH_RTP_CNG_PAYLOAD) {
			*flags |= SFF_CNG;
		}

		ret = (int) bytes;
	} else {
		ret = -1;
	}

 end:

	READ_DEC(rtp_session);

	return ret;
}


SWITCH_DECLARE(switch_byte_t) switch_rtp_check_auto_adj(switch_rtp_t *rtp_session)
{
	return rtp_session->auto_adj_used;
}

SWITCH_DECLARE(switch_size_t) switch_rtp_has_dtmf(switch_rtp_t *rtp_session)
{
	switch_size_t has = 0;

	if (switch_rtp_ready(rtp_session)) {
		switch_mutex_lock(rtp_session->dtmf_data.dtmf_mutex);
		has = switch_queue_size(rtp_session->dtmf_data.dtmf_inqueue);
		switch_mutex_unlock(rtp_session->dtmf_data.dtmf_mutex);
	}

	return has;
}

SWITCH_DECLARE(switch_size_t) switch_rtp_dequeue_dtmf(switch_rtp_t *rtp_session, switch_dtmf_t *dtmf)
{
	switch_size_t bytes = 0;
	switch_dtmf_t *_dtmf = NULL;
	void *pop;

	if (!switch_rtp_ready(rtp_session)) {
		return bytes;
	}

	switch_mutex_lock(rtp_session->dtmf_data.dtmf_mutex);
	if (switch_queue_trypop(rtp_session->dtmf_data.dtmf_inqueue, &pop) == SWITCH_STATUS_SUCCESS) {

		_dtmf = (switch_dtmf_t *)pop;
		*dtmf = *_dtmf;
		/* Only log DTMF buffer if sensitive_dtmf channel variable not set to true */
		if (!(switch_channel_var_true(switch_core_session_get_channel(rtp_session->session), SWITCH_SENSITIVE_DTMF_VARIABLE))) {			
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,"RTP RECV DTMF %c:%d\n", dtmf->digit, dtmf->duration);
		}
		bytes++;
		free(pop);
	}
	switch_mutex_unlock(rtp_session->dtmf_data.dtmf_mutex);

	return bytes;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_queue_rfc2833(switch_rtp_t *rtp_session, const switch_dtmf_t *dtmf)
{

	switch_dtmf_t *rdigit;

	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	if ((rdigit = malloc(sizeof(*rdigit))) != 0) {
		*rdigit = *dtmf;
		if (rdigit->duration < switch_core_min_dtmf_duration(0)) {
			rdigit->duration = switch_core_min_dtmf_duration(0);
		}

		if ((switch_queue_trypush(rtp_session->dtmf_data.dtmf_queue, rdigit)) != SWITCH_STATUS_SUCCESS) {
			free(rdigit);
			return SWITCH_STATUS_FALSE;
		}
	} else {
		abort();
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_queue_rfc2833_in(switch_rtp_t *rtp_session, const switch_dtmf_t *dtmf)
{
	switch_dtmf_t *rdigit;

	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	if ((rdigit = malloc(sizeof(*rdigit))) != 0) {
		*rdigit = *dtmf;
		if (rdigit->duration < switch_core_min_dtmf_duration(0)) {
			rdigit->duration = switch_core_min_dtmf_duration(0);
		}

		if ((switch_queue_trypush(rtp_session->dtmf_data.dtmf_inqueue, rdigit)) != SWITCH_STATUS_SUCCESS) {
			free(rdigit);
			return SWITCH_STATUS_FALSE;
		}
	} else {
		abort();
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_read(switch_rtp_t *rtp_session, void *data, uint32_t *datalen,
												switch_payload_t *payload_type, switch_frame_flag_t *flags, switch_io_flag_t io_flags)
{
	int bytes = 0;

	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	bytes = rtp_common_read(rtp_session, payload_type, NULL, flags, io_flags);

	if (bytes < 0) {
		*datalen = 0;
		return bytes == -2 ? SWITCH_STATUS_TIMEOUT : SWITCH_STATUS_GENERR;
	} else if (bytes == 0) {
		*datalen = 0;
		return SWITCH_STATUS_BREAK;
	} else {
		if (bytes > rtp_header_len) {
			bytes -= rtp_header_len;
		}
	}

	*datalen = bytes;

	memcpy(data, RTP_BODY(rtp_session), bytes);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtcp_zerocopy_read_frame(switch_rtp_t *rtp_session, switch_rtcp_frame_t *frame)
{

	if (!rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) {
		return SWITCH_STATUS_FALSE;
	}

	/* A fresh frame has been found! */
	if (rtp_session->rtcp_fresh_frame) {
		/* turn the flag off! */
		rtp_session->rtcp_fresh_frame = 0;

		*frame = rtp_session->rtcp_frame;

		return SWITCH_STATUS_SUCCESS;
	}

	return SWITCH_STATUS_TIMEOUT;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_zerocopy_read_frame(switch_rtp_t *rtp_session, switch_frame_t *frame, switch_io_flag_t io_flags)
{
	int bytes = 0;

	frame->rtp_extensions.mid = 0;

	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	bytes = rtp_common_read(rtp_session, &frame->payload, &frame->pmap, &frame->flags, io_flags);

	frame->data = RTP_BODY(rtp_session);

	if (!rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] && (bytes < rtp_header_len || switch_test_flag(frame, SFF_CNG))) {
		frame->packet = NULL;
		frame->timestamp = 0;
		frame->seq = 0;
		frame->ssrc = 0;
		frame->m = 0;
	} else {
		frame->packet = &rtp_session->recv_msg;
		/* read_rtp_packet strips only the RTP header extension from `bytes` (which still
		 * includes header + CSRC + payload). Add just the extension back, derived from the
		 * returned frame's payload offset, so packetlen is the full datagram length: correct
		 * for any extension size, does not double-count CSRC, and -- being taken from the
		 * returned frame rather than session state -- stays correct under jitter-buffer
		 * reordering / fork rx/tx. */
		{
			uint32_t csrc_len = rtp_session->recv_msg.header.cc * 4;
			uint32_t payload_offset = (uint32_t)((char *)frame->data - (char *)&rtp_session->recv_msg);
			uint32_t ext_len = payload_offset >= (uint32_t)(rtp_header_len + csrc_len) ? payload_offset - rtp_header_len - csrc_len : 0;
			frame->packetlen = bytes + ext_len;
		}
		frame->source = __FILE__;
		/* Preserve the source mapping captured with this packet across renegotiation and JB reordering. */
		frame->rtp_extensions.mid = rtp_session->recv_msg.mid_ext_id;

		switch_set_flag(frame, SFF_RAW_RTP);
		switch_set_flag(frame, SFF_EXTERNAL);
		if (frame->payload == rtp_session->recv_te) {
			switch_set_flag(frame, SFF_RFC2833);
		}
		frame->timestamp = ntohl(rtp_session->last_rtp_hdr.ts);
		frame->seq = (uint16_t) ntohs((uint16_t) rtp_session->last_rtp_hdr.seq);
		frame->ssrc = ntohl(rtp_session->last_rtp_hdr.ssrc);
		frame->m = rtp_session->last_rtp_hdr.m ? SWITCH_TRUE : SWITCH_FALSE;
	}

	if (rtp_session->fork.fork_rx.active) {
		switch_set_flag(frame, SFF_FORK_RTP);
	}

	if (bytes < 0) {
		frame->datalen = 0;
		return bytes == -2 ? SWITCH_STATUS_TIMEOUT : SWITCH_STATUS_GENERR;
	} else if (!rtp_session->flags[SWITCH_RTP_FLAG_UDPTL]) {
		if (bytes < rtp_header_len) {
			frame->datalen = 0;
			return SWITCH_STATUS_BREAK;
		} else {
			bytes -= rtp_header_len;
		}
	}

	frame->datalen = bytes;
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_zerocopy_read(switch_rtp_t *rtp_session,
														 void **data, uint32_t *datalen, switch_payload_t *payload_type, switch_frame_flag_t *flags,
														 switch_io_flag_t io_flags)
{
	int bytes = 0;

	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	bytes = rtp_common_read(rtp_session, payload_type, NULL, flags, io_flags);
	*data = RTP_BODY(rtp_session);

	if (bytes < 0) {
		*datalen = 0;
		return SWITCH_STATUS_GENERR;
	} else {
		if (bytes > rtp_header_len) {
			bytes -= rtp_header_len;
		}
	}

	*datalen = bytes;
	return SWITCH_STATUS_SUCCESS;
}

static int rtp_write_ready(switch_rtp_t *rtp_session, uint32_t bytes, int line)
{
	if (!rtp_session) return 0;

	if (rtp_session->ice.ice_user && (!rtp_session->ice.addr || !(rtp_session->ice.rready || rtp_session->ice.ready))) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3, "Skip sending %s packet %ld bytes (ice not ready @ line %d!)\n",
						  rtp_type(rtp_session), (long)bytes, line);
		return 0;
	}

	if (rtp_session->dtls && rtp_session->dtls->state != DS_READY) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG3, "Skip sending %s packet %ld bytes (dtls not ready @ line %d!)\n",
						  rtp_type(rtp_session), (long)bytes, line);
		return 0;
	}

	return 1;
}

SWITCH_DECLARE(int) switch_rtp_write_ready(switch_rtp_t *rtp_session, uint32_t bytes)
{
	return rtp_write_ready(rtp_session, bytes, __LINE__);
}

#define RTP_EXT_MIN_AUDIO_LEVEL -127
#define RTP_EXT_MAX_AUDIO_LEVEL 0

static int8_t calculate_audio_level(int16_t* samples, int offset, int length, int overload)
{
	double rms = 0, db = 0;

	for (; offset < length; offset++)
	{
		double sample = abs(samples[offset]);
		sample /= overload;
		rms += sample * sample;
	}
	rms = (length == 0) ? 0 : sqrt(rms / length);

	if (rms > 0)
	{
		db = 20 * log10(rms);
		if (db < RTP_EXT_MIN_AUDIO_LEVEL)
			db = RTP_EXT_MIN_AUDIO_LEVEL;
		else if (db > RTP_EXT_MAX_AUDIO_LEVEL)
			db = RTP_EXT_MAX_AUDIO_LEVEL;
	}
	else
	{
		db = RTP_EXT_MIN_AUDIO_LEVEL;
	}

	return (int)round(db);
}

static switch_size_t rtp_advance_trusted_payload_offset(switch_size_t trusted_payload_offset, switch_size_t before, switch_size_t after)
{
	if (trusted_payload_offset && after > before) trusted_payload_offset += after - before;
	return trusted_payload_offset;
}

static int rtp_add_extension_header(switch_rtp_t *rtp_session, rtp_msg_t *send_msg, uint8_t score, void *data, switch_size_t *datalen)
{
	int finallen = 0;
	int extensionlen = 1;
	int maxlen = 0;
	int shiftlen = 0;
	switch_channel_t *channel = NULL;

	if (!(rtp_session && send_msg && data && datalen)) {
		return 0;
	}

	if (!(channel = switch_core_session_get_channel(rtp_session->session))) {
		return 0;
	}

	shiftlen = ((extensionlen * 4) + 4);
	finallen = *datalen + shiftlen;
	maxlen = SWITCH_RTP_MAX_BUF_LEN - shiftlen;
	if (finallen < maxlen) {
		int id = 1;
		char ext_hdr[4] = {(char)0xbe, (char)0xde, 0x00, 0x01};
		char ext_data[4] = {id << 4, (char)(score), 0x00, 0x00};

		send_msg->header.x = 1;

		// Shift data packet to the right
		memmove(&send_msg->body[shiftlen], send_msg->body, *datalen - shiftlen); 
		// Add extension header/data
		memcpy(send_msg->body, ext_hdr, 4);
		memcpy(send_msg->body + 4, ext_data, 4);
		*datalen = finallen;
	}

	return finallen;
}

static int rtp_common_write(switch_rtp_t *rtp_session,
							rtp_msg_t *send_msg, void *data, uint32_t datalen, switch_payload_t payload, uint32_t timestamp, switch_frame_flag_t *flags, switch_rtp_write_state_t *write_state, uint32_t ssrc, uint8_t mid_ext_id, const char *mid, switch_bool_t force_video, switch_size_t trusted_payload_offset, uint8_t source_mid_ext_id)
{
	switch_size_t bytes;
	uint8_t send = 1;
	uint32_t this_ts = 0;
	uint32_t raw_ts_rebase_offset = 0;
	uint32_t raw_ts_rate = 0;
	uint8_t raw_ts_rebase = 0;
	switch_bool_t timestamp_given = SWITCH_FALSE;
	int ret;
	switch_time_t now;
	uint8_t m = 0;
	uint16_t *seq = NULL;
	uint32_t *ts = NULL;
	uint32_t *last_write_ts = NULL;
	uint32_t *last_write_samplecount = NULL;
	switch_time_t *last_write_timestamp = NULL;
	uint32_t *reset = NULL;
	uint8_t *need_mark = NULL;
	ts_normalize_t *ts_norm = NULL;
	uint16_t *last_write_seq = NULL;
	uint8_t *video_delta_mode = NULL;
	uint8_t video_frame_commit_marker = 0;
	uint32_t video_frame_commit_src_ts = 0;
	uint32_t video_frame_commit_out_ts = 0;
	switch_time_t video_frame_commit_timestamp = 0;
	uint8_t *video_frame_open = NULL;
	uint8_t *video_frame_last_set = NULL;
	uint32_t *video_frame_src_ts = NULL;
	uint32_t *video_frame_out_ts = NULL;
	uint32_t *video_frame_last_src_ts = NULL;
	uint32_t *video_frame_last_out_ts = NULL;
	switch_time_t *video_frame_last_timestamp = NULL;
#if DEBUG_RTP
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: common_write, timestamp: %s %u %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", timestamp, (void*)rtp_session->session, (void*)rtp_session);
#endif
	if (!switch_rtp_ready(rtp_session)) {
		return -1;
	}

	if (!rtp_write_ready(rtp_session, datalen, __LINE__)) {
		return 0;
	}

	WRITE_INC(rtp_session);

	if (write_state) {
		if (!write_state->initialized) {
			write_state->seq = switch_rtp_request_sequence();
			write_state->last_write_timestamp = switch_micro_time_now();
			write_state->initialized = 1;
		}

		seq = &write_state->seq;
		ts = &write_state->ts;
		last_write_ts = &write_state->last_write_ts;
		last_write_samplecount = &write_state->last_write_samplecount;
		last_write_timestamp = &write_state->last_write_timestamp;
		reset = &write_state->reset;
		need_mark = &write_state->need_mark;
		ts_norm = &write_state->ts_norm;
		last_write_seq = &write_state->last_write_seq;
		video_delta_mode = &write_state->video_delta_mode;
		video_frame_open = &write_state->video_frame_open;
		video_frame_last_set = &write_state->video_frame_last_set;
		video_frame_src_ts = &write_state->video_frame_src_ts;
		video_frame_out_ts = &write_state->video_frame_out_ts;
		video_frame_last_src_ts = &write_state->video_frame_last_src_ts;
		video_frame_last_out_ts = &write_state->video_frame_last_out_ts;
		video_frame_last_timestamp = &write_state->video_frame_last_timestamp;
	} else {
		seq = &rtp_session->seq;
		ts = &rtp_session->ts;
		last_write_ts = &rtp_session->last_write_ts;
		last_write_samplecount = &rtp_session->last_write_samplecount;
		last_write_timestamp = &rtp_session->last_write_timestamp;
		reset = &rtp_session->flags[SWITCH_RTP_FLAG_RESET];
		need_mark = &rtp_session->need_mark;
		ts_norm = &rtp_session->ts_norm;
		last_write_seq = &rtp_session->last_write_seq;
		video_delta_mode = &rtp_session->video_delta_mode;
		video_frame_open = &rtp_session->video_frame_open;
		video_frame_last_set = &rtp_session->video_frame_last_set;
		video_frame_src_ts = &rtp_session->video_frame_src_ts;
		video_frame_out_ts = &rtp_session->video_frame_out_ts;
		video_frame_last_src_ts = &rtp_session->video_frame_last_src_ts;
		video_frame_last_out_ts = &rtp_session->video_frame_last_out_ts;
		video_frame_last_timestamp = &rtp_session->video_frame_last_timestamp;
	}

	raw_ts_rate = rtp_session->samples_per_second;

	if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER]) {
		//switch_core_timer_sync(&rtp_session->write_timer);
	}

	if (send_msg) {
#if DEBUG_RTP
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: common_write [send_msg] ts: %s %u %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", ntohl(send_msg->header.ts), (void*)rtp_session->session, (void*)rtp_session);
#endif
		bytes = datalen;

		m = (uint8_t) send_msg->header.m;
		if (!write_state && !force_video && !(rtp_session->rtp_bugs & RTP_BUG_SEND_NORMALISED_TIMESTAMPS) &&
			rtp_session->flags[SWITCH_RTP_FLAG_REBASE_TS_ON_JUMP] && !rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
			if (flags && (*flags & SFF_RFC2833)) {
				send_msg->header.ts = htonl(ntohl(send_msg->header.ts) + raw_ts_offset(rtp_session, raw_ts_rate));
			} else {
				send_msg->header.ts = htonl(rebase_raw_write_ts(rtp_session, ntohl(send_msg->header.ts), raw_ts_rate, &raw_ts_rebase_offset));
				raw_ts_rebase = 1;
			}
		} else if (!write_state && !(rtp_session->rtp_bugs & RTP_BUG_SEND_NORMALISED_TIMESTAMPS)) {
			{
				uint32_t ts_delta;
				this_ts = ntohl(send_msg->header.ts);
				ts_delta = abs((int32_t)(this_ts - *last_write_ts));

				if (ts_delta > rtp_session->samples_per_second * 2) {
					*ts = *last_write_ts + rtp_session->samples_per_interval;
					send_msg->header.ts = htonl(*ts);
#if DEBUG_RTP
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "RTP: common_write: %s [NO RESET] sticking to linear timestamp (last: %u this: %u) %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", *last_write_ts, *ts, (void*)rtp_session->session, (void*) rtp_session);
#endif
				}
			}
		}
		*ts = ntohl(send_msg->header.ts);

		if (flags && *flags & SFF_RFC2833) {
#if DEBUG_RTP
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: common_write: %s [send_msg] RFC2833 ts: %u %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", ntohl(send_msg->header.ts), (void*)rtp_session->session, (void*)rtp_session);
#endif
			if (rtp_session->te == INVALID_PT) {
#if DEBUG_RTP
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: common_write: %s [send_msg] RFC2833 INVALID PT ts: %u %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", ntohl(send_msg->header.ts), (void*)rtp_session->session, (void*)rtp_session);
#endif
				ret = 0;
				goto end;
			}
			send_msg->header.pt = rtp_session->te;
		}
		/* BUNDLE shared send_msg buffer can carry a stale video PT into an audio
		 * write because the audio defer clusters audio packets at video frame boundaries
		 * (where header.pt was just stamped 107). Re-stamp PT defensively on BUNDLE audio
		 * writes — guarded by bundle_has_video and !force_video so this is a no-op for
		 * video writes and non-BUNDLE sessions. payload is the correct PT from the caller. */
		if (rtp_session->bundle_has_video && !force_video && payload != INVALID_PT && send_msg->header.pt != payload) {
			uint32_t restamped = ++rtp_session->bundle_audio_pt_restamped_total;
			uint8_t stale_pt = send_msg->header.pt;
			send_msg->header.pt = payload;
			if (restamped <= 5 || (restamped % 500) == 0) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
					"BUNDLE audio PT contamination: had=%u expected=%u ssrc=%u seq=%u total=%u — restamping\n",
					stale_pt, payload, ntohl(send_msg->header.ssrc), ntohs(send_msg->header.seq), restamped);
			}
		}
		data = send_msg->body;
		if (datalen > rtp_header_len) {
			datalen -= rtp_header_len;
		}
	} else {
#if DEBUG_RTP
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: common_write: %s [!send_msg], ts: %u %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", timestamp, (void*)rtp_session->session, (void*)rtp_session);
#endif
		if (*flags & SFF_RFC2833) {
#if DEBUG_RTP
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: common_write: %s [!send_msg] RFC2833, ts: %u %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", timestamp, (void*)rtp_session->session, (void*)rtp_session);
#endif
			if (rtp_session->te == INVALID_PT) {
#if DEBUG_RTP
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: common_write: %s [!send_msg] RFC2833 INVALID PT, ts: %u %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", timestamp, (void*)rtp_session->session, (void*)rtp_session);
#endif
				ret = 0;
				goto end;
			}
			payload = rtp_session->te;
		}

		send_msg = &rtp_session->send_msg;
		send_msg->header.x = 0;
		send_msg->ext = NULL;
		send_msg->ebody = NULL;
		send_msg->header.pt = payload;

		timestamp_given = timestamp != 0;

		if (!write_state && !force_video && timestamp && rtp_session->flags[SWITCH_RTP_FLAG_REBASE_TS_ON_JUMP] && rtp_session->flags[SWITCH_RTP_FLAG_RAW_WRITE] &&
			!(rtp_session->rtp_bugs & RTP_BUG_SEND_NORMALISED_TIMESTAMPS) && !rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
			if (*flags & SFF_RFC2833) {
				timestamp += raw_ts_offset(rtp_session, raw_ts_rate);
			} else {
				timestamp = rebase_raw_write_ts(rtp_session, timestamp, raw_ts_rate, &raw_ts_rebase_offset);
				raw_ts_rebase = 1;
			}
		}
		if (write_state) {
			if (timestamp) {
				*ts = timestamp;
			} else {
				*ts = *last_write_ts + rtp_session->samples_per_interval;
			}
			m = 0;
		} else {
			m = get_next_write_ts(rtp_session, timestamp, timestamp_given);
			*ts = rtp_session->ts;
		}
#if DEBUG_RTP
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: common_write: %s [!send_msg] next ts: %u %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", *ts, (void*)rtp_session->session, (void*)rtp_session);
#endif

		rtp_session->send_msg.header.ts = htonl(*ts);

		memcpy(send_msg->body, data, datalen);
		bytes = datalen + rtp_header_len;
	}

	if (!force_video && !switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_VIDEO)) {
		
		if ((rtp_session->rtp_bugs & RTP_BUG_NEVER_SEND_MARKER)) {
			m = 0;
		} else {
			int delta = *ts - *last_write_ts;

			if (!rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] &&
				((!*reset && (abs(delta) > rtp_session->samples_per_interval * 10))
				|| *ts == rtp_session->samples_per_interval)) {
				m++;
			}

			if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER]) {
				//switch_core_timer_sync(&rtp_session->write_timer);
			}

			if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] &&
				(rtp_session->write_timer.samplecount - *last_write_samplecount) > rtp_session->samples_per_interval * 10) {
				m++;
			}

			if (!rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER] &&
				((unsigned) ((switch_micro_time_now() - *last_write_timestamp)))
					/ (switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_USE_MILLISECONDS_PER_PACKET) ? 1000:1) > (rtp_session->ms_per_packet * 10)) {
				m++;
			}

			if (rtp_session->cn && payload != rtp_session->cng_pt) {
				rtp_session->cn = 0;
				m++;
			}

			if (*need_mark && !rtp_session->sending_dtmf) {
				m++;
				*need_mark = 0;
			}
		}

		if (m) {
			*reset = 1;
			if (!(rtp_session->rtp_bugs & RTP_BUG_SEND_NORMALISED_TIMESTAMPS)) {
				*ts = 0;
			}
		}

		/* If the marker was set, and the timestamp seems to have started over - set a new SSRC, to indicate this is a new stream */
		if (m && !switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_SECURE_SEND) && (rtp_session->rtp_bugs & RTP_BUG_CHANGE_SSRC_ON_MARKER) &&
			(*reset || (*ts <= *last_write_ts && *last_write_ts > 0))) {
			switch_rtp_set_ssrc(rtp_session, (uint32_t) ((intptr_t) rtp_session + (switch_time_t) switch_epoch_time_now(NULL)));
		}

		if (!force_video && !switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_VIDEO) && !switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_UDPTL)) {
			send_msg->header.m = (m && !(rtp_session->rtp_bugs & RTP_BUG_NEVER_SEND_MARKER)) ? 1 : 0;
		}
	}

	if (force_video || switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_VIDEO)) {
		int external = (flags && *flags & SFF_EXTERNAL);

		if ((force_video || rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) && external) {
			uint32_t src_ts = ntohl(send_msg->header.ts);
			switch_time_t frame_now = switch_micro_time_now();

			/* Some WebRTC sources advance the RTP timestamp on individual
			   fragments.  Do not treat every source timestamp change as a new
			   output video frame; keep one output timestamp until the source
			   marker closes the frame.  If the source never sends a marker and
			   the timestamp drift grows past ~100ms, synthesize a marker to avoid
			   pinning the downstream jitter buffer forever. */
			if (*video_frame_open && src_ts != *video_frame_src_ts && !send_msg->header.m) {
				uint32_t open_src_delta = src_ts - *video_frame_src_ts;

				if (open_src_delta > 9000) {
					send_msg->header.m = 1;
				}
			}

			if (!*video_frame_open) {
				uint32_t out_ts = src_ts;

				if (*video_frame_last_set) {
					uint32_t src_delta = src_ts - *video_frame_last_src_ts;
					uint32_t clock_delta = 1;

					if (frame_now > *video_frame_last_timestamp) {
						switch_time_t elapsed = frame_now - *video_frame_last_timestamp;
						clock_delta = (uint32_t) ((elapsed * 90) / 1000);
					}

					/* Some upstream video sources provide RTP timestamps that are static or
					   advance per packet instead of per encoded frame. Hold one timestamp
					   for all fragments in a marker-bounded frame and synthesize a
					   conservative 30fps delta when the source delta is implausible for a
					   90 kHz video clock. Packet burst timing can be much shorter than the
					   encoded frame interval, so do not let wall-clock fallback produce
					   one-tick frames. */
					if (!src_delta || src_delta < 90 || src_delta > 90000) {
						if (clock_delta < 3000 || clock_delta > 90000) {
							clock_delta = 3000;
						}
						out_ts = *video_frame_last_out_ts + clock_delta;
					} else {
						out_ts = *video_frame_last_out_ts + src_delta;
					}
				}

				*video_frame_src_ts = src_ts;
				*video_frame_out_ts = out_ts;
				*video_frame_open = 1;

				/* Signal audio writer that a video frame is being emitted. */
				if (rtp_session->bundle_has_video) {
					switch_mutex_lock(rtp_session->bundle_video_frame_lock);
					rtp_session->bundle_video_frame_open_us = frame_now;
					rtp_session->bundle_video_frame_in_progress = 1;
					switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
				}
			}

			send_msg->header.ts = htonl(*video_frame_out_ts);

			if (send_msg->header.m) {
				video_frame_commit_marker = 1;
				video_frame_commit_src_ts = src_ts;
				video_frame_commit_out_ts = *video_frame_out_ts;
				video_frame_commit_timestamp = frame_now;
			}
		}

		/* Normalize the timestamps to our own base by generating a made up starting point then adding the measured deltas to that base
		   so if the timestamps and ssrc of the source change, it will not break the other end's jitter buffer / decoder etc *cough* CHROME *cough*
		 */

		if (!ts_norm->ts) {
			ts_norm->ts = (uint32_t) switch_rand() % 1000000 + 1;
		}

		if (!ts_norm->last_ssrc || send_msg->header.ssrc != ts_norm->last_ssrc || ts_norm->last_external != external) {
			switch_core_session_t *other_session;
			
			switch_core_session_request_video_refresh(rtp_session->session);
			switch_core_media_gen_key_frame(rtp_session->session);

			if (switch_core_session_get_partner(rtp_session->session, &other_session) == SWITCH_STATUS_SUCCESS) {
				switch_core_session_request_video_refresh(other_session);
				switch_core_media_gen_key_frame(other_session);
				switch_core_session_rwunlock(other_session);
			}

			if (ts_norm->last_ssrc) {
				ts_norm->delta_ttl = 0;
				ts_norm->ts++;
			}

			ts_norm->last_ssrc = send_msg->header.ssrc;
			ts_norm->last_frame = ntohl(send_msg->header.ts);
		}

		ts_norm->last_external = external;

		if (ntohl(send_msg->header.ts) != ts_norm->last_frame) {
			int32_t delta = ntohl(send_msg->header.ts) - ts_norm->last_frame;

			if (delta < 0 || delta > 90000) {
				switch_core_media_gen_key_frame(rtp_session->session);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, 
								  "Timestamp shift detected last: %d this: %d delta: %d stick with prev delta: %d\n", 
								  ts_norm->last_frame, ntohl(send_msg->header.ts), delta, ts_norm->delta);
			} else {
				ts_norm->delta = delta;
			}

			ts_norm->ts += ts_norm->delta;

		}
		
		ts_norm->last_frame = ntohl(send_msg->header.ts);
		send_msg->header.ts = htonl(ts_norm->ts);
		this_ts = ts_norm->ts;
		*ts = this_ts;
	}
	send_msg->header.ssrc = htonl(ssrc ? ssrc : rtp_session->ssrc);

	if (rtp_session->flags[SWITCH_RTP_FLAG_GOOGLEHACK] && rtp_session->send_msg.header.pt == 97) {
		rtp_session->last_rtp_hdr.pt = 102;
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_VAD] &&
		((rtp_session->last_rtp_hdr.pt == rtp_session->vad_data.read_codec->implementation->ianacode) ||
		(rtp_session->last_rtp_hdr.pt == rtp_session->vad_data.agreed_pt))) {

		int16_t decoded[SWITCH_RECOMMENDED_BUFFER_SIZE / sizeof(int16_t)] = { 0 };
		uint32_t rate = 0;
		uint32_t codec_flags = 0;
		uint32_t len = sizeof(decoded);
		time_t now = switch_epoch_time_now(NULL);
		send = 0;

		if (rtp_session->vad_data.scan_freq && rtp_session->vad_data.next_scan <= now) {
			rtp_session->vad_data.bg_count = rtp_session->vad_data.bg_level = 0;
			rtp_session->vad_data.next_scan = now + rtp_session->vad_data.scan_freq;
		}

		if (switch_core_codec_decode(&rtp_session->vad_data.vad_codec,
									 rtp_session->vad_data.read_codec,
									 data,
									 datalen,
									 rtp_session->vad_data.read_codec->implementation->actual_samples_per_second,
									 decoded, &len, &rate, &codec_flags) == SWITCH_STATUS_SUCCESS) {

			uint32_t energy = 0;
			uint32_t x, y = 0, z = len / sizeof(int16_t);
			uint32_t score = 0;
			int divisor = 0;
			if (z) {

				if (!(divisor = rtp_session->vad_data.read_codec->implementation->actual_samples_per_second / 8000)) {
					divisor = 1;
				}

				for (x = 0; x < z; x++) {
					energy += abs(decoded[y]);
					y += rtp_session->vad_data.read_codec->implementation->number_of_channels;
				}

				if (++rtp_session->vad_data.start_count < rtp_session->vad_data.start) {
					send = 1;
				} else {
					score = (energy / (z / divisor));
					if (score && (rtp_session->vad_data.bg_count < rtp_session->vad_data.bg_len)) {
						rtp_session->vad_data.bg_level += score;
						if (++rtp_session->vad_data.bg_count == rtp_session->vad_data.bg_len) {
							rtp_session->vad_data.bg_level /= rtp_session->vad_data.bg_len;
						}
						send = 1;
					} else {
						if (score > rtp_session->vad_data.bg_level && !switch_test_flag(&rtp_session->vad_data, SWITCH_VAD_FLAG_TALKING)) {
							uint32_t diff = score - rtp_session->vad_data.bg_level;

							if (rtp_session->vad_data.hangover_hits) {
								rtp_session->vad_data.hangover_hits--;
							}

							if (diff >= rtp_session->vad_data.diff_level || ++rtp_session->vad_data.hangunder_hits >= rtp_session->vad_data.hangunder) {

								switch_set_flag(&rtp_session->vad_data, SWITCH_VAD_FLAG_TALKING);

								rtp_session->vad_data.start_talking = switch_micro_time_now();

								if (!(rtp_session->rtp_bugs & RTP_BUG_NEVER_SEND_MARKER)) {
									send_msg->header.m = 1;
								}
								rtp_session->vad_data.hangover_hits = rtp_session->vad_data.hangunder_hits = rtp_session->vad_data.cng_count = 0;
								if (switch_test_flag(&rtp_session->vad_data, SWITCH_VAD_FLAG_EVENTS_TALK)) {

									if ((rtp_session->vad_data.fire_events & VAD_FIRE_TALK)) {
										switch_event_t *event;
										if (switch_event_create(&event, SWITCH_EVENT_TALK) == SWITCH_STATUS_SUCCESS) {
											switch_channel_event_set_data(switch_core_session_get_channel(rtp_session->vad_data.session), event);
											switch_event_fire(&event);
										}
									}
								}
							}
						} else {
							if (rtp_session->vad_data.hangunder_hits) {
								rtp_session->vad_data.hangunder_hits--;
							}
							if (switch_test_flag(&rtp_session->vad_data, SWITCH_VAD_FLAG_TALKING)) {
								if (++rtp_session->vad_data.hangover_hits >= rtp_session->vad_data.hangover) {
									rtp_session->vad_data.stop_talking = switch_micro_time_now();
									rtp_session->vad_data.total_talk_time += (rtp_session->vad_data.stop_talking - rtp_session->vad_data.start_talking);

									switch_clear_flag(&rtp_session->vad_data, SWITCH_VAD_FLAG_TALKING);

									rtp_session->vad_data.hangover_hits = rtp_session->vad_data.hangunder_hits = rtp_session->vad_data.cng_count = 0;
									if (switch_test_flag(&rtp_session->vad_data, SWITCH_VAD_FLAG_EVENTS_NOTALK)) {

										if ((rtp_session->vad_data.fire_events & VAD_FIRE_NOT_TALK)) {
											switch_event_t *event;
											if (switch_event_create(&event, SWITCH_EVENT_NOTALK) == SWITCH_STATUS_SUCCESS) {
												switch_channel_event_set_data(switch_core_session_get_channel(rtp_session->vad_data.session), event);
												switch_event_fire(&event);
											}
										}
									}
								}
							}
						}
					}
				}

				if (switch_test_flag(&rtp_session->vad_data, SWITCH_VAD_FLAG_TALKING)) {
					send = 1;
				}
			}
		} else {
			ret = -1;
			goto end;
		}
	}

	if (!force_video && !switch_rtp_test_flag(rtp_session, SWITCH_RTP_FLAG_VIDEO)) {
		uint32_t ts_delta;
		this_ts = ntohl(send_msg->header.ts);
		ts_delta = abs((int32_t)(this_ts - *last_write_ts));

		if (ts_delta > rtp_session->samples_per_second * 2) {
			*reset = 1;
		}
#ifdef DEBUG_TS_ROLLOVER
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "WRITE TS LAST:%u THIS:%u DELTA:%u\n", *last_write_ts, this_ts, ts_delta);
#endif
		if ((!(flags && *flags & SFF_RFC2833) && ts_delta == 0) || !switch_rtp_ready(rtp_session) || rtp_session->sending_dtmf) {
			send = 0;
		}
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_PAUSE]) {
		send = 0;
	}
#if DEBUG_RTP
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: %s send %u %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", send, (void*)rtp_session->session, (void*) rtp_session);
#endif

	if (send) {
		int delta = 1;

		if ((force_video || rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) && (*flags & SFF_EXTERNAL) &&
			rtp_session->stats.outbound.packet_count && rtp_session->flags[SWITCH_RTP_FLAG_PASSTHRU]) {
			int32_t x = *last_write_seq;
			int32_t y = ntohs(send_msg->header.seq);

			if (!*video_delta_mode) {
				*video_delta_mode = 1;
			} else {
				if (x > UINT16_MAX / 2 && y < UINT16_MAX / 2) {
					x -= (int32_t)UINT16_MAX+1;
				}
			
				delta = y-x;
			}
			
			*last_write_seq = y;
		}

		if (!rtp_session->flags[SWITCH_RTP_FLAG_PASSTHRU]) {
			*video_delta_mode = 0;
		}

		*seq += delta;

		send_msg->header.seq = htons(*seq);
		
		if (rtp_session->flags[SWITCH_RTP_FLAG_BYTESWAP] && send_msg->header.pt == rtp_session->payload) {
			switch_swap_linear((int16_t *)send_msg->body, (int) datalen);
		}

		if (rtp_session->fork.fork_tx.active) {

			if (rtp_session->sock_output && (bytes > 0)) {
				size_t lbytes = bytes;
				switch_fork_state_t *fork = &rtp_session->fork;
				char payload_in[2048] = { 0};
				char payload_out[2048] = { 0};
				char packet[2048] = { 0};
				int pt = send_msg->header.pt;

				// IF Send only SSRC that was fired in event ?
				if (FORK_SSRC_CHECK && (rtp_session->ssrc != rtp_session->fork.fork_tx.ssrc)) {
					uint32_t ssrc = rtp_session->ssrc;
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "Fork (tx): skip transmit %zu bytes as ssrc %u does not match fork ssrc %u\n", lbytes, ssrc, rtp_session->fork.fork_tx.ssrc);
					goto fork_done;
				}

				memcpy(packet, (void*) &send_msg->header, lbytes);

				if (pt == fork->fork_tx.rtp_pt) {

					// Transcode audio to requested fork codec if necessary
					if (fork->fork_tx.transcoding) {

						uint32_t len_in = lbytes;
						uint32_t len_out = 2048 - 12;
						uint32_t rate_in = 8000, rate_out = 8000;

						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG1, "Fork (tx): transcoding to %s\n", fork->fork_tx.codec_iananame);

						if (lbytes > 12) {
							len_in = lbytes - 12 > 2048 - 12 ? 2048 - 12 : lbytes - 12;
							memcpy(payload_in, ((char*) &send_msg->header) + 12, len_in);
							if (SWITCH_STATUS_SUCCESS != switch_rtp_transcode(&fork->fork_tx.codec_in, &fork->fork_tx.codec_out, payload_in, len_in, payload_out, &len_out, rate_in, rate_out)) {
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork (tx): failed to transcode %d bytes of payload\n", len_in);
								goto fork_done;
							}
							packet[1] = fork->fork_tx.transcoding_pt;
							memcpy(&packet[12], payload_out, len_out);
							lbytes = len_out + 12;
						}
					}
				}

				if (switch_socket_sendto(rtp_session->sock_output, rtp_session->fork.fork_tx.addr, 0, (void *) packet, &lbytes) != SWITCH_STATUS_SUCCESS) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Fork (tx): failed to transmit %zu bytes\n", lbytes);
				}
			}
		}

fork_done:

		if (rtp_session->flags[SWITCH_RTP_FLAG_EXT_AUDIO_LEVEL] &&
			((rtp_session->last_rtp_hdr.pt == rtp_session->ext_audio_level_data.read_codec->implementation->ianacode) ||
			(rtp_session->last_rtp_hdr.pt == rtp_session->ext_audio_level_data.agreed_pt))) {

			int16_t decoded[SWITCH_RECOMMENDED_BUFFER_SIZE / sizeof(int16_t)] = { 0 };
			uint32_t len = sizeof(decoded);
			uint32_t rate = 0;
			uint32_t codec_flags = 0;

			if (switch_core_codec_decode(&rtp_session->ext_audio_level_data.ext_codec,
										rtp_session->ext_audio_level_data.read_codec,
										data,
										datalen,
										rtp_session->ext_audio_level_data.read_codec->implementation->actual_samples_per_second,
										decoded, &len, &rate, &codec_flags) == SWITCH_STATUS_SUCCESS) {
				int8_t score = calculate_audio_level(decoded, 0, len, SHRT_MAX);
				switch_size_t bytes_before_audio_level = bytes;
				rtp_add_extension_header(rtp_session, send_msg, abs(score), data, &bytes);
				trusted_payload_offset = rtp_advance_trusted_payload_offset(trusted_payload_offset, bytes_before_audio_level, bytes);
			}
		}
			{
				/* Rewrite outbound MID after dropping peer-scoped extensions; BUNDLE video supplies an explicit MID. */
				switch_bool_t drop_peer_extensions = (flags && (*flags & (SFF_RAW_RTP | SFF_RAW_RTP_PARSE_FRAME | SFF_EXTERNAL | SFF_PROXY_PACKET))) ? SWITCH_TRUE : SWITCH_FALSE;
				switch_status_t mid_status = rtp_apply_mid_extension(rtp_session, send_msg, &bytes, mid_ext_id, mid, drop_peer_extensions, trusted_payload_offset, source_mid_ext_id);

				if (mid_status != SWITCH_STATUS_SUCCESS) {
					if (mid_ext_id > 0 && mid && *mid) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
							"Unable to apply RTP MID extension override id=%u mid=%s\n", mid_ext_id, switch_str_nil(mid));
						ret = -1;
						goto end;
					}

					/* Reject malformed packets without a trusted payload boundary to avoid moving extension bytes into media. */
					rtp_log_mid_rewrite_drop(rtp_session, send_msg, bytes, trusted_payload_offset, "common");
					*seq -= delta;
					ret = -1;
					goto end;
				}
			}


		/* Apply normalised timestamps before SRTP protection so the authentication
		   tag covers the correct timestamp value in the RTP header.
		   Commit is deferred until after successful send to avoid advancing
		   ts_normalised.ts on failed-send paths. */
		if (!write_state && rtp_session->rtp_bugs & RTP_BUG_SEND_NORMALISED_TIMESTAMPS) {
			uint32_t norm_ts = normalised_ts_get_next(rtp_session);
			send_msg->header.ts = htonl(norm_ts);
			*ts = norm_ts;
			this_ts = norm_ts;
		}

		/* Defensive pre-SRTP re-stamp: on a BUNDLE shared session the video
		   write path can leave a stale video PT in the shared send_msg buffer.
		   Force the correct audio PT right before SRTP so the auth tag covers
		   the right value.  No-op for non-BUNDLE or video writes. */
		if (rtp_session->bundle_has_video && !force_video && payload != INVALID_PT && send_msg->header.pt != payload) {
			uint32_t restamped = ++rtp_session->bundle_audio_pt_restamped_total;
			uint8_t stale_pt = send_msg->header.pt;
			send_msg->header.pt = payload;
			if (restamped <= 5 || (restamped % 500) == 0) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
					"BUNDLE audio PT contamination pre-SRTP: had=%u expected=%u ssrc=%u seq=%u total=%u -- restamping\n",
					stale_pt, payload, ntohl(send_msg->header.ssrc), ntohs(send_msg->header.seq), restamped);
			}
		}

#ifdef ENABLE_SRTP
		switch_mutex_lock(rtp_session->ice_mutex);
		if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND]) {
			int sbytes = (int) bytes;
			srtp_err_status_t stat;


			if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_RESET] || !rtp_session->send_ctx[rtp_session->srtp_idx_rtp]) {

				switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_SECURE_SEND_RESET);
				srtp_dealloc(rtp_session->send_ctx[rtp_session->srtp_idx_rtp]);
				rtp_session->send_ctx[rtp_session->srtp_idx_rtp] = NULL;
				if (srtp_create(&rtp_session->send_ctx[rtp_session->srtp_idx_rtp],
										&rtp_session->send_policy[rtp_session->srtp_idx_rtp]) || !rtp_session->send_ctx[rtp_session->srtp_idx_rtp]) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
									  "Error! RE-Activating %s Secure RTP SEND\n", rtp_type(rtp_session));
					rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND] = 0;
					ret = -1;
					switch_mutex_unlock(rtp_session->ice_mutex);
					goto end;
				} else {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO,
									  "RE-Activating %s Secure RTP SEND\n", rtp_type(rtp_session));
				}
			}

			if (!rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_MKI]) {
				stat = srtp_protect(rtp_session->send_ctx[rtp_session->srtp_idx_rtp], send_msg, &sbytes);
			} else {
				stat = srtp_protect_mki(rtp_session->send_ctx[rtp_session->srtp_idx_rtp], send_msg, &sbytes, 1, SWITCH_CRYPTO_MKI_INDEX);
			}

			if (stat) {
				char *srtp_err = NULL;
				switch_srtp_err_to_txt(stat, &srtp_err);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
							  "BUNDLE SRTP protect failed common media=%s code=%d text=%s pt=%u seq=%u ts=%u ssrc=%u marker=%d bytes_before=%" SWITCH_SIZE_T_FMT " bytes_after=%d flags=0x%x secure_mki=%d mid_override=%s mid_ext_id=%u header_x=%d ext=%p\n",
							  rtp_type(rtp_session), stat, switch_str_nil(srtp_err), send_msg->header.pt, ntohs(send_msg->header.seq),
							  ntohl(send_msg->header.ts), ntohl(send_msg->header.ssrc), send_msg->header.m, bytes, sbytes,
							  flags ? *flags : 0, rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_MKI], switch_str_nil(mid),
							  mid_ext_id, send_msg->header.x,
							  (void *)(send_msg->body + (size_t)send_msg->header.cc * sizeof(uint32_t)));
				ret = -1;
				switch_mutex_unlock(rtp_session->ice_mutex);
				goto end;
			}

			bytes = sbytes;
		}
		switch_mutex_unlock(rtp_session->ice_mutex);
#endif

		now = switch_micro_time_now();
#ifdef RTP_DEBUG_WRITE_DELTA
		{
			int delta = (int) (now - rtp_session->send_time) / 1000;
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "WRITE %d delta %d\n", (int) bytes, delta);
		}
#endif
		rtp_session->send_time = now;

		if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_WRITE]) {
			const char *tx_host;
			const char *old_host;
			const char *my_host;

			char bufa[50], bufb[50], bufc[50];


			tx_host = switch_get_addr(bufa, sizeof(bufa), rtp_session->rtp_from_addr);
			old_host = switch_get_addr(bufb, sizeof(bufb), rtp_session->remote_addr);
			my_host = switch_get_addr(bufc, sizeof(bufc), rtp_session->local_addr);

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG_CLEAN(rtp_session->session), SWITCH_LOG_CONSOLE,
							  "W WW %s b=%4ld %s:%u %s:%u %s:%u pt=%d ts=%u seq=%u m=%d\n",
							  rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName",
							  (long) bytes,
							  my_host, switch_sockaddr_get_port(rtp_session->local_addr),
							  old_host, rtp_session->remote_port,
							  tx_host, switch_sockaddr_get_port(rtp_session->rtp_from_addr),
							  send_msg->header.pt, ntohl(send_msg->header.ts), ntohs(send_msg->header.seq), send_msg->header.m);

		}

		if (rtp_session->flags[SWITCH_RTP_FLAG_NACK]) {
			switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);

			if (!rtp_session->vbw) {
				int nack_size = 100;
				const char *var;
				
				if ((var = switch_channel_get_variable(channel, "rtp_nack_buffer_size"))) {
					int tmp = atoi(var);
					
					if (tmp > 0 && tmp < 500) {
						nack_size = tmp;
					}
				}

				switch_jb_create(&rtp_session->vbw, SJB_VIDEO, nack_size, nack_size, rtp_session->pool);

				if (rtp_session->vbw) {
					switch_jb_set_flag(rtp_session->vbw, SJB_QUEUE_ONLY);
					//switch_jb_debug_level(rtp_session->vbw, 10);
				}
			}
			switch_jb_put_packet(rtp_session->vbw, (switch_rtp_packet_t *)send_msg, bytes);
		}

#ifdef RTP_WRITE_PLOSS
		{
			int r = (rand() % 10000) + 1;

			if (r <= 200) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ALERT,
								  "Simulate dropping packet ......... ts: %u seq: %u\n", ntohl(send_msg->header.ts), ntohs(send_msg->header.seq));
			} else {
				if (switch_rtp_sendto(rtp_session, rtp_session->sock_output, rtp_session->remote_addr, 0, (void *) send_msg, &bytes) != SWITCH_STATUS_SUCCESS) {
					(*seq)--;
					ret = -1;
					goto end;
				}
			}
		}
#else
		//if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
		//
		//	rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_READ]++;
		//
		//	//switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "SEND %u\n", ntohs(send_msg->header.seq));
		//}

			if (switch_rtp_sendto(rtp_session, rtp_session->sock_output, rtp_session->remote_addr, 0, (void *) send_msg, &bytes) != SWITCH_STATUS_SUCCESS) {
				*seq -= delta;

				ret = -1;
				goto end;
			}
#endif

		if (video_frame_commit_marker) {
			*video_frame_last_src_ts = video_frame_commit_src_ts;
			*video_frame_last_out_ts = video_frame_commit_out_ts;
			*video_frame_last_timestamp = video_frame_commit_timestamp;
			*video_frame_last_set = 1;
			*video_frame_open = 0;
			/* Frame fully emitted -- release deferred audio. */
			if (rtp_session->bundle_has_video) {
				switch_mutex_lock(rtp_session->bundle_video_frame_lock);
				rtp_session->bundle_video_frame_in_progress = 0;
				switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
			}
		}

		*last_write_ts = this_ts;
		*reset = 0;

		/* Shared BUNDLE video must not publish audio send/timestamp state. */
		if (!write_state && !force_video && !rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
			rtp_session->sent_frame_ts = this_ts;
			rtp_session->sent_frame_ts_kept = timestamp_given &&
				!(rtp_session->rtp_bugs & (RTP_BUG_SEND_LINEAR_TIMESTAMPS | RTP_BUG_SEND_NORMALISED_TIMESTAMPS));
			rtp_session->sent_frames++;

			if (rtp_session->flags[SWITCH_RTP_FLAG_REBASE_TS_ON_JUMP] && rtp_session->raw_ts_rate != raw_ts_rate) {
				rtp_session->raw_ts_rebase_offset = 0;
				rtp_session->raw_ts_rebase_anchor_valid = 0;
				rtp_session->raw_ts_rate = raw_ts_rate;
			}

			if (raw_ts_rebase) {
				rtp_session->raw_ts_rebase_offset = raw_ts_rebase_offset;
			}

			if (rtp_session->flags[SWITCH_RTP_FLAG_REBASE_TS_ON_JUMP] && !rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && !(flags && (*flags & SFF_RFC2833))) {
				rtp_session->raw_ts_rebase_anchor_ts = this_ts;
				rtp_session->raw_ts_rebase_anchor_time = switch_time_ref();
				rtp_session->raw_ts_rebase_anchor_valid = 1;
			}

		}

		if (!write_state && rtp_session->rtp_bugs & RTP_BUG_SEND_NORMALISED_TIMESTAMPS) {
			normalised_ts_commit(rtp_session, this_ts);
		}

		if (!write_state && rtp_session->queue_delay) {
			rtp_session->delay_samples = rtp_session->queue_delay;
			rtp_session->queue_delay = 0;
		}

		rtp_session->stats.outbound.raw_bytes += bytes;
		rtp_session->stats.outbound.packet_count++;

		if (rtp_session->flags[SWITCH_RTP_FLAG_ENABLE_RTCP]) {
			rtp_session->stats.rtcp.sent_pkt_count++;
		}

		if (send_msg->header.pt == rtp_session->cng_pt) {
			rtp_session->stats.outbound.cng_packet_count++;
		} else {
			rtp_session->stats.outbound.media_packet_count++;
			rtp_session->stats.outbound.media_bytes += bytes;
		}

		if (rtp_session->flags[SWITCH_RTP_FLAG_USE_TIMER]) {
			//switch_core_timer_sync(&rtp_session->write_timer);
			*last_write_samplecount = rtp_session->write_timer.samplecount;
		}

		*last_write_timestamp = switch_micro_time_now();
	}

	ret = (int) bytes;

 end:

	/* Error path: if a video frame was opened but send failed before
	   marker-commit, clear the in-progress flag so it cannot get stuck. */
	if (ret < 0 && video_frame_open && *video_frame_open && rtp_session->bundle_has_video) {
		switch_mutex_lock(rtp_session->bundle_video_frame_lock);
		rtp_session->bundle_video_frame_in_progress = 0;
		rtp_session->bundle_video_frame_open_us = 0;
		switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
	}

	WRITE_DEC(rtp_session);

	return ret;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_disable_vad(switch_rtp_t *rtp_session)
{

	if (!rtp_session) {
		return SWITCH_STATUS_FALSE;
	}

	if (!rtp_session->flags[SWITCH_RTP_FLAG_VAD]) {
		return SWITCH_STATUS_GENERR;
	}
	switch_core_codec_destroy(&rtp_session->vad_data.vad_codec);
	switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_VAD);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_enable_vad(switch_rtp_t *rtp_session, switch_core_session_t *session, switch_codec_t *codec,
													  switch_vad_flag_t flags)
{
	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_VAD]) {
		return SWITCH_STATUS_GENERR;
	}

	memset(&rtp_session->vad_data, 0, sizeof(rtp_session->vad_data));

	if (switch_true(switch_channel_get_variable(switch_core_session_get_channel(rtp_session->session), "fire_talk_events"))) {
		rtp_session->vad_data.fire_events |= VAD_FIRE_TALK;
	}

	if (switch_true(switch_channel_get_variable(switch_core_session_get_channel(rtp_session->session), "fire_not_talk_events"))) {
		rtp_session->vad_data.fire_events |= VAD_FIRE_NOT_TALK;
	}


	if (switch_core_codec_init(&rtp_session->vad_data.vad_codec,
							   codec->implementation->iananame,
							   codec->implementation->modname,
							   NULL,
							   codec->implementation->samples_per_second,
							   codec->implementation->microseconds_per_packet / 1000,
							   codec->implementation->number_of_channels,
							   SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, NULL, rtp_session->pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Can't load codec?\n");
		return SWITCH_STATUS_FALSE;
	}
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Activate VAD codec %s %dms\n", codec->implementation->iananame,
					  codec->implementation->microseconds_per_packet / 1000);
	rtp_session->vad_data.diff_level = 400;
	rtp_session->vad_data.hangunder = 15;
	rtp_session->vad_data.hangover = 40;
	rtp_session->vad_data.bg_len = 5;
	rtp_session->vad_data.bg_count = 5;
	rtp_session->vad_data.bg_level = 300;
	rtp_session->vad_data.read_codec = codec;
	rtp_session->vad_data.session = session;
	rtp_session->vad_data.flags = flags;
	rtp_session->vad_data.cng_freq = 50;
	rtp_session->vad_data.ts = 1;
	rtp_session->vad_data.start = 0;
	rtp_session->vad_data.next_scan = switch_epoch_time_now(NULL);
	rtp_session->vad_data.scan_freq = 0;
	rtp_session->vad_data.agreed_pt = codec->agreed_pt;
	if (switch_test_flag(&rtp_session->vad_data, SWITCH_VAD_FLAG_TALKING)) {
		rtp_session->vad_data.start_talking = switch_micro_time_now();
	}
	switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_VAD);
	switch_set_flag(&rtp_session->vad_data, SWITCH_VAD_FLAG_CNG);
	return SWITCH_STATUS_SUCCESS;
}

#define SWITCH_MEDIA_EXTENSIONS_AUDIO_LEVEL "urn:ietf:params:rtp-hdrext:ssrc-audio-level"

SWITCH_DECLARE(switch_status_t) switch_rtp_enable_audio_level_extension(switch_rtp_t *rtp_session, switch_core_session_t *session,
													  switch_codec_t *codec)
{
	int ext_id = 1;
	const char *val = NULL;

	if (!switch_rtp_ready(rtp_session)) {
		return SWITCH_STATUS_FALSE;
	}

	if (rtp_session->flags[SWITCH_RTP_FLAG_EXT_AUDIO_LEVEL]) {
		return SWITCH_STATUS_GENERR;
	}

	memset(&rtp_session->ext_audio_level_data, 0, sizeof(rtp_session->ext_audio_level_data));

	if ((val = switch_channel_get_variable(switch_core_session_get_channel(rtp_session->session), "rtp_ext_audio_level_id"))) {
		ext_id = atoi(val);
	}

	if (switch_core_codec_init(&rtp_session->ext_audio_level_data.ext_codec,
							   codec->implementation->iananame,
							   codec->implementation->modname,
							   NULL,
							   codec->implementation->samples_per_second,
							   codec->implementation->microseconds_per_packet / 1000,
							   codec->implementation->number_of_channels,
							   SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, NULL, rtp_session->pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Can't load codec?\n");
		return SWITCH_STATUS_FALSE;
	}
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "Activate RTP EXT audio level codec %s %dms\n", codec->implementation->iananame,
					  codec->implementation->microseconds_per_packet / 1000);
	rtp_session->ext_audio_level_data.read_codec = codec;
	rtp_session->ext_audio_level_data.agreed_pt = codec->agreed_pt;
	rtp_session->ext_audio_level_data.ext_id = ext_id > 0 ? ext_id : 1;

	switch_rtp_set_flag(rtp_session, SWITCH_RTP_FLAG_EXT_AUDIO_LEVEL);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_disable_audio_level_extension(switch_rtp_t *rtp_session)
{
	if (!rtp_session) {
		return SWITCH_STATUS_FALSE;
	}

	if (!rtp_session->flags[SWITCH_RTP_FLAG_EXT_AUDIO_LEVEL]) {
		return SWITCH_STATUS_GENERR;
	}

	switch_core_codec_destroy(&rtp_session->vad_data.vad_codec);
	switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_EXT_AUDIO_LEVEL);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_offer_audio_level_extension(switch_core_session_t *session, char *buf, uint32_t buflen)
{
	int ext_id = 1;
	const char *val = NULL;

	if ((val = switch_channel_get_variable(switch_core_session_get_channel(session), "rtp_ext_audio_level_id"))) {
		ext_id = atoi(val);
	}

	switch_snprintf(buf + strlen(buf), buflen - strlen(buf), "a=extmap:%d/%s %s\r\n"
		, ext_id > 0 ? ext_id : 1
		, "sendonly"
		, SWITCH_MEDIA_EXTENSIONS_AUDIO_LEVEL);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(int) switch_rtp_write_frame(switch_rtp_t *rtp_session, switch_frame_t *frame)
{
	return switch_rtp_write_frame_ex(rtp_session, frame, 0, 0, NULL);
}

/* Hard upper bound for how long a single audio packet may defer waiting
   for an open BUNDLE video frame to drain.  Real video frames span up
   to ~205ms (mean ~33ms) of fragments on the wire, so the primary exit
   is "frame closed (in_progress == 0)"; this bound is only a starvation
   guard for the case where the video thread stalls or the marker is
   lost.

   Deliberate tradeoff: 150ms is below the observed ~205ms worst-case
   frame, so a rare frame longer than 150ms (typically a bootstrap
   keyframe, ~1 per call) can still see audio released into its tail.
   Accepted: the visible blockiness was driven by steady-state 50-150ms
   frames, which this fully covers; capping audio one-way delay at 150ms
   is preferred over fully protecting outlier frames. Raise toward
   ~250ms if a retest shows residual blockiness on the long-frame tail. */
#define BUNDLE_AUDIO_DEFER_MAX_US 150000

/* Frame-boundary defer: hold an audio/CNG/DTMF packet on a BUNDLE
   transport until the open video frame closes (marker emitted) so VP8
   fragments stay contiguous on the shared socket.  Primary exit is
   bundle_video_frame_in_progress == 0; the deadline is only a safety
   bound (BUNDLE_AUDIO_DEFER_MAX_US) that releases the audio if
   the frame never closes.  All flag reads are under
   bundle_video_frame_lock (brief lock/copy/unlock per poll); the mutex
   is NEVER held across switch_yield -- deadlock-safe.  The absolute
   deadline lets the caller share one safety budget across the pre-lock
   call and the per-packet re-check loop so worst-case audio latency
   cannot accumulate beyond a single deadline. */
static void bundle_audio_defer_until(switch_rtp_t *rtp_session, switch_time_t deadline_us)
{
	switch_time_t defer_start;
	switch_time_t frame_open_us;
	uint8_t in_progress;
	switch_time_t age_us = 0;

	if (!rtp_session->bundle_has_video) return;

	/* Snapshot the flag under lock. */
	switch_mutex_lock(rtp_session->bundle_video_frame_lock);
	in_progress = rtp_session->bundle_video_frame_in_progress;
	frame_open_us = rtp_session->bundle_video_frame_open_us;
	switch_mutex_unlock(rtp_session->bundle_video_frame_lock);

	if (!in_progress) return;

	defer_start = switch_micro_time_now();
	age_us = (frame_open_us && defer_start > frame_open_us) ? (defer_start - frame_open_us) : 0;

	if (age_us > BUNDLE_AUDIO_DEFER_MAX_US) {
		/* Stale frame: open longer than the safety bound, presumed stuck
		   (encoder stall or lost marker) -- force-clear so audio cannot starve. */
		switch_mutex_lock(rtp_session->bundle_video_frame_lock);
		if (rtp_session->bundle_video_frame_in_progress) {
			rtp_session->bundle_video_frame_in_progress = 0;
			rtp_session->bundle_video_frame_open_us = 0;
		}
		switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
	} else if (defer_start >= deadline_us) {
		/* Caller already burned the shared budget; do not wait further. */
	} else {
		while (1) {
			switch_time_t now_us;
			switch_time_t open_us;

			switch_mutex_lock(rtp_session->bundle_video_frame_lock);
			in_progress = rtp_session->bundle_video_frame_in_progress;
			open_us = rtp_session->bundle_video_frame_open_us;
			switch_mutex_unlock(rtp_session->bundle_video_frame_lock);

			if (!in_progress) break;

			now_us = switch_micro_time_now();
			if (now_us >= deadline_us) break;
			if (open_us && now_us > open_us && (now_us - open_us) > BUNDLE_AUDIO_DEFER_MAX_US) {
				switch_mutex_lock(rtp_session->bundle_video_frame_lock);
				if (rtp_session->bundle_video_frame_in_progress) {
					rtp_session->bundle_video_frame_in_progress = 0;
					rtp_session->bundle_video_frame_open_us = 0;
				}
				switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
				break;
			}
			switch_yield(500);
		}
	}
}

/* Thin wrapper: callers without a shared deadline (CNG/DTMF) get their
   own fresh safety budget; primary exit is still frame close. */
static void bundle_audio_defer(switch_rtp_t *rtp_session)
{
	bundle_audio_defer_until(rtp_session, switch_micro_time_now() + BUNDLE_AUDIO_DEFER_MAX_US);
}

SWITCH_DECLARE(int) switch_rtp_write_frame_ex(switch_rtp_t *rtp_session, switch_frame_t *frame, uint32_t ssrc, uint8_t mid_ext_id, const char *mid)
{
	return switch_rtp_write_frame_ex_state(rtp_session, frame, NULL, ssrc, mid_ext_id, mid, SWITCH_FALSE, INVALID_PT);
}

SWITCH_DECLARE(int) switch_rtp_write_frame_ex_state(switch_rtp_t *rtp_session, switch_frame_t *frame, switch_rtp_write_state_t *write_state, uint32_t ssrc, uint8_t mid_ext_id, const char *mid, switch_bool_t force_video, switch_payload_t payload_override)
{
	uint8_t fwd = 0;
	void *data = NULL;
	uint32_t len, ts = 0;
	switch_payload_t payload = 0;
	rtp_msg_t *send_msg = NULL;
	srtp_hdr_t local_header;
	int r = 0;
	switch_status_t status;
	switch_time_t audio_defer_deadline = 0;
	switch_bool_t bundle_video_frame_lock_held = SWITCH_FALSE;
	switch_size_t trusted_payload_offset = 0;

#if DEBUG_RTP
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: write frame %s %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", (void*)rtp_session->session, (void*)rtp_session);
#endif

	if (!switch_rtp_ready(rtp_session) || !rtp_session->remote_addr) {
		return -1;
	}

	if (!rtp_write_ready(rtp_session, frame->datalen, __LINE__)) {
		return 0;
	}

	if (frame->packet && frame->data) {
		const uint8_t *packet_start = (const uint8_t *) frame->packet;
		const uint8_t *payload_start = (const uint8_t *) frame->data;

		if (payload_start >= packet_start &&
			(switch_size_t)(payload_start - packet_start) <= frame->packetlen) {
			trusted_payload_offset = (switch_size_t)(payload_start - packet_start);
		}
	}

	/* Bundled video borrows the audio RTP transport, but it must not inherit
	   audio-session proxy-media/UDPTL write shortcuts.  Those shortcuts can
	   return 0 for non-proxy video frames, which makes BUNDLE video disappear
	   before it reaches rtp_common_write(). */
	if (switch_test_flag(frame, SFF_PROXY_PACKET) || switch_test_flag(frame, SFF_UDPTL_PACKET) ||
		(!force_video && (rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] || rtp_session->flags[SWITCH_RTP_FLAG_UDPTL]))) {

		switch_size_t bytes;

#if DEBUG_RTP
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: write frame UDPTL %p/%p\n", (void*)rtp_session->session, (void*)rtp_session); 
#endif

		/* Fast PASS! */
		if (!switch_test_flag(frame, SFF_PROXY_PACKET) && !switch_test_flag(frame, SFF_UDPTL_PACKET)) {
#if DEBUG_RTP
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: write frame !UDPTL %p/%p\n", (void*)rtp_session->session, (void*)rtp_session); 
#endif
			return 0;
		}
		bytes = frame->packetlen;
		send_msg = frame->packet;
		WRITE_INC(rtp_session);

		if (write_state && !write_state->initialized) {
			write_state->seq = switch_rtp_request_sequence();
			write_state->last_write_timestamp = switch_micro_time_now();
			write_state->initialized = 1;
		}

		if (!rtp_session->flags[SWITCH_RTP_FLAG_UDPTL] && !switch_test_flag(frame, SFF_UDPTL_PACKET)) {

			if (force_video && payload_override != INVALID_PT) {
				send_msg->header.pt = payload_override;
			} else if (!force_video && rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && rtp_session->payload > 0) {
				/* On a shared BUNDLE session rtp_session->payload holds the VIDEO PT
				 * (set_default_payload overwrote it when the video engine reused the audio
				 * session). frame->payload carries the bridge PEER's audio PT on a bridged
				 * leg, not the local egress PT. Prefer the captured local audio PT. */
				if (rtp_session->bundle_has_video && rtp_session->bundle_audio_pt != INVALID_PT) {
					send_msg->header.pt = rtp_session->bundle_audio_pt;
				} else if (rtp_session->bundle_has_video && frame->payload != INVALID_PT) {
					send_msg->header.pt = frame->payload;
				} else {
					send_msg->header.pt = rtp_session->payload;
				}
			}

			send_msg->header.seq = htons(write_state ? ++write_state->seq : ++rtp_session->seq);
			send_msg->header.ssrc = htonl(ssrc ? ssrc : rtp_session->ssrc);
			{
				if (rtp_apply_mid_extension(rtp_session, send_msg, &bytes, mid_ext_id, mid, SWITCH_TRUE, trusted_payload_offset, frame->rtp_extensions.mid) != SWITCH_STATUS_SUCCESS) {
					if (mid_ext_id > 0 && mid && *mid) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
							"Unable to apply RTP MID extension override id=%u mid=%s on proxy packet\n", mid_ext_id, switch_str_nil(mid));
						WRITE_DEC(rtp_session);
						return -1;
					}
					rtp_log_mid_rewrite_drop(rtp_session, send_msg, bytes, trusted_payload_offset, "proxy");
					if (write_state) {
						write_state->seq--;
					} else {
						rtp_session->seq--;
					}
					WRITE_DEC(rtp_session);
					return -1;
				}
			}
		}

		if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_WRITE]) {
			const char *tx_host;
			const char *old_host;
			const char *my_host;

			char bufa[50], bufb[50], bufc[50];


			tx_host = switch_get_addr(bufa, sizeof(bufa), rtp_session->rtp_from_addr);
			old_host = switch_get_addr(bufb, sizeof(bufb), rtp_session->remote_addr);
			my_host = switch_get_addr(bufc, sizeof(bufc), rtp_session->local_addr);

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG_CLEAN(rtp_session->session), SWITCH_LOG_CONSOLE,
							  "W %s b=%4ld %s:%u %s:%u %s:%u pt=%d ts=%u seq=%u m=%d\n",
							  rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName",
							  (long) bytes,
							  my_host, switch_sockaddr_get_port(rtp_session->local_addr),
							  old_host, rtp_session->remote_port,
							  tx_host, switch_sockaddr_get_port(rtp_session->rtp_from_addr),
							  send_msg->header.pt, ntohl(send_msg->header.ts), ntohs(send_msg->header.seq), send_msg->header.m);

		}
#if DEBUG_RTP
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: write frame SOCKET SENDTO %s %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", (void*)rtp_session->session, (void*)rtp_session);
#endif

		if ((status = switch_rtp_sendto(rtp_session, rtp_session->sock_output, rtp_session->remote_addr, 0, frame->packet, &bytes)) != SWITCH_STATUS_SUCCESS) {
			if (rtp_session->flags[SWITCH_RTP_FLAG_DEBUG_RTP_WRITE]) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG_CLEAN(rtp_session->session), SWITCH_LOG_ERROR, "bytes: %" SWITCH_SIZE_T_FMT ", status: %d", bytes, status);
			}

			WRITE_DEC(rtp_session);
			return -1 * status;
		}

		rtp_session->stats.outbound.raw_bytes += bytes;
		rtp_session->stats.outbound.media_bytes += bytes;
		rtp_session->stats.outbound.media_packet_count++;
		rtp_session->stats.outbound.packet_count++;
		WRITE_DEC(rtp_session);
		return (int) bytes;
	}

	fwd = (rtp_session->flags[SWITCH_RTP_FLAG_RAW_WRITE] &&
		   (switch_test_flag(frame, SFF_RAW_RTP) || switch_test_flag(frame, SFF_RAW_RTP_PARSE_FRAME))) ? 1 : 0;
	if (fwd && !frame->packet) { fwd = 0; }   /* never raw-forward without a packet */
#if DEBUG_RTP
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: write frame fwd: %s %u (%u %u %u / %u %u %u) %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName",fwd, rtp_session->flags[SWITCH_RTP_FLAG_RAW_WRITE], switch_test_flag(frame, SFF_RAW_RTP), switch_test_flag(frame, SFF_RAW_RTP_PARSE_FRAME), rtp_session->sending_dtmf, rtp_session->queue_delay, (rtp_session->rtp_bugs & RTP_BUG_GEN_ONE_GEN_ALL), (void*)rtp_session->session, (void*)rtp_session);
#endif
	if (!fwd && !force_video && !rtp_session->sending_dtmf && !rtp_session->queue_delay && !rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] &&
		rtp_session->flags[SWITCH_RTP_FLAG_RAW_WRITE] && (rtp_session->rtp_bugs & RTP_BUG_GEN_ONE_GEN_ALL)) {

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "Generating RTP locally but timestamp passthru is configured, disabling.... %s\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName");
		rtp_session->flags[SWITCH_RTP_FLAG_RAW_WRITE] = 0;
		rtp_session->flags[SWITCH_RTP_FLAG_RESET] = 1;
#if DEBUG_RTP
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: write frame fwd: %s %u GENERATING RTP locally %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", fwd, (void*)rtp_session->session, (void*)rtp_session); 
#endif
	}

	switch_assert(frame != NULL);

	if (switch_test_flag(frame, SFF_CNG)) {
#if DEBUG_RTP
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: write frame fwd: %s %u COMFORT %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", fwd, (void*)rtp_session->session, (void*)rtp_session); 
#endif
		if (rtp_session->cng_pt != INVALID_PT) {
			payload = rtp_session->cng_pt;
#if DEBUG_RTP
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: write frame fwd: %s %u COMFORT pt %u != %u %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", fwd, payload, INVALID_PT, (void*)rtp_session->session, (void*)rtp_session);
#endif
		} else {
#if DEBUG_RTP
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: write frame fwd: %s %u COMFORT/return %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", fwd, (void*)rtp_session->session, (void*)rtp_session);
#endif
			//goto after;
			return (int) frame->packetlen;
		}
	} else {
		payload = payload_override != INVALID_PT ? payload_override : rtp_session->payload;
		/* On a shared BUNDLE session rtp_session->payload holds the VIDEO PT
		 * (e.g. 107) because the video engine reused the audio RTP session and
		 * set_default_payload overwrote it. frame->payload carries the bridge PEER's
		 * audio PT (e.g. 102) on a bridged leg, NOT the local egress audio PT. Prefer
		 * the captured local audio PT (e.g. 111 from the WebRTC answer). */
		if (!force_video && rtp_session->bundle_has_video) {
			if (rtp_session->bundle_audio_pt != INVALID_PT) {
				payload = rtp_session->bundle_audio_pt;
			} else if (frame->payload != INVALID_PT) {
				payload = frame->payload;
			}
		}
#if DEBUG_RTP
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: write frame fwd: %s %u pt: %u %p/%p\n", rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName", fwd, payload, (void*)rtp_session->session, (void*)rtp_session); 
#endif
#if 0
		if (rtp_session->pmaps && *rtp_session->pmaps) {
			payload_map_t *pmap;
			for (pmap = *rtp_session->pmaps; pmap; pmap = pmap->next) {
				if (pmap->current) {
					payload = pmap->pt;
				}
			}
		}
#endif
	}

//after:

	/* Frame-boundary defer: audio packets on BUNDLE wait for the open
	   video frame to close (marker emitted) so VP8 fragments stay
	   contiguous on the shared socket.  One shared safety deadline
	   (BUNDLE_AUDIO_DEFER_MAX_US) is threaded into the pre-lock
	   helper AND the re-check-loop helper below, so the cumulative wait
	   for a single audio packet is hard-capped at the safety bound
	   (not per-call). */
	if (!force_video) {
		audio_defer_deadline = switch_micro_time_now() + BUNDLE_AUDIO_DEFER_MAX_US;
		bundle_audio_defer_until(rtp_session, audio_defer_deadline);
	}

	/* BUNDLE audio/video packet serialization (per-packet).
	   Serialize each individual packet write against the shared UDP socket to prevent
	   kernel-level reordering between audio and video on the BUNDLE transport.
	   Per-PACKET (not per-frame): holding the lock across an entire video frame burst
	   caused fatal deadlocks when the video bridge thread exited mid-frame (lock held
	   forever, audio thread blocked permanently -> SIP caller stuck in CS_EXCHANGE_MEDIA).
	   Per-packet is safe: the browser demuxes by SSRC regardless of interleave order. */
	if (rtp_session->bundle_has_video) {
		int recheck_count = 0;
		switch_mutex_lock(rtp_session->bundle_video_frame_lock);
		bundle_video_frame_lock_held = SWITCH_TRUE;
		/* Re-check: a video frame may have opened while we waited for the
		   per-packet lock.  Re-defer if so, bounded by recheck_count AND by
		   the shared audio_defer_deadline so total wait stays within the
		   safety bound (BUNDLE_AUDIO_DEFER_MAX_US). */
		while (!force_video && rtp_session->bundle_video_frame_in_progress && recheck_count < 2) {
			recheck_count++;
			switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
			bundle_video_frame_lock_held = SWITCH_FALSE;
			bundle_audio_defer_until(rtp_session, audio_defer_deadline);
			switch_mutex_lock(rtp_session->bundle_video_frame_lock);
			bundle_video_frame_lock_held = SWITCH_TRUE;
		}
	}

	if (switch_test_flag(frame, SFF_RTP_HEADER) || rtp_session->flags[SWITCH_RTP_FLAG_TEXT]) {
		int wrote;
		wrote = rtp_write_manual_state(rtp_session, write_state, frame->data, frame->datalen,
								   frame->m, force_video && payload_override != INVALID_PT ? payload_override : frame->payload, (uint32_t) (frame->timestamp), &frame->flags,
								   force_video ? ssrc : 0, force_video ? mid_ext_id : 0, force_video ? mid : NULL,
								   frame->payload, frame->seq, frame->ssrc, frame->rtp_extensions.mid);

		if (wrote > 0) {
			rtp_session->stats.outbound.raw_bytes += (switch_size_t)wrote;
			rtp_session->stats.outbound.media_bytes += (switch_size_t)wrote;
			rtp_session->stats.outbound.media_packet_count++;
			rtp_session->stats.outbound.packet_count++;
		}
#if DEBUG_RTP
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "RTP: write frame fwd: %u WROTE_MANUAL %p/%p\n", fwd, (void*)rtp_session->session, (void*)rtp_session);
#endif

		/* Release per-packet BUNDLE lock after manual write path */
		if (bundle_video_frame_lock_held) {
			switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
			bundle_video_frame_lock_held = SWITCH_FALSE;
		}

		return wrote;
	}

	if (!force_video && frame->pmap && rtp_session->pmaps && *rtp_session->pmaps) {
		payload_map_t *pmap;

		switch_mutex_lock(rtp_session->flag_mutex);
		for (pmap = *rtp_session->pmaps; pmap; pmap = pmap->next) {
			if (pmap->negotiated && pmap->hash == frame->pmap->hash) {
				payload = pmap->recv_pt;
				break;
			}
		}
		switch_mutex_unlock(rtp_session->flag_mutex);
	}

	if (fwd) {
		send_msg = frame->packet;
		local_header = send_msg->header;
		len = frame->packetlen;
		ts = 0;

		send_msg->header.pt = payload;

		if (switch_test_flag(frame, SFF_RAW_RTP_PARSE_FRAME)) {
			send_msg->header.version = 2;
			send_msg->header.m = frame->m;

			send_msg->header.ts = htonl(frame->timestamp);
			if (frame->ssrc) {
				send_msg->header.ssrc = htonl(frame->ssrc);
			} else {
				send_msg->header.ssrc = htonl(rtp_session->ssrc);
			}
		}

	} else {
		data = frame->data;
		len = frame->datalen;
		if (rtp_session->flags[SWITCH_RTP_FLAG_RAW_WRITE] || force_video ||
			(rtp_session->flags[SWITCH_RTP_FLAG_VIDEO] && frame->timestamp)) {
			ts = (uint32_t) frame->timestamp;
		} else {
			ts = 0;
		}
		if (!write_state && !force_video && rtp_session->flags[SWITCH_RTP_FLAG_RAW_WRITE] &&
			!rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
			ts = raw_write_audio_ts(rtp_session, ts);
		}
	}

	/*
	  if (rtp_session->flags[SWITCH_RTP_FLAG_VIDEO]) {
	  send_msg->header.pt = rtp_session->payload;
	  }
	*/


	r = rtp_common_write(rtp_session, send_msg, data, len, payload, ts, &frame->flags, write_state, ssrc, mid_ext_id, mid, force_video,
		fwd ? trusted_payload_offset : 0, frame->rtp_extensions.mid);

	/* Release per-packet BUNDLE lock after common write path */
	if (bundle_video_frame_lock_held) {
		switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
		bundle_video_frame_lock_held = SWITCH_FALSE;
	}

	if (send_msg) {
		send_msg->header = local_header;
	}

	return r;

}

SWITCH_DECLARE(switch_rtp_stats_t *) switch_rtp_get_stats(switch_rtp_t *rtp_session, switch_memory_pool_t *pool)
{
	switch_rtp_stats_t *s;

	if (!rtp_session) {
		return NULL;
	}

	switch_mutex_lock(rtp_session->flag_mutex);
	if (pool) {
		s = switch_core_alloc(pool, sizeof(*s));
		*s = rtp_session->stats;
	} else {
		s = &rtp_session->stats;
	}

	if (rtp_session->jb) {
		switch_jb_get_frames(rtp_session->jb, NULL, NULL, NULL, (uint32_t *)&s->inbound.largest_jb_size);
	}

	do_mos(rtp_session);

	switch_mutex_unlock(rtp_session->flag_mutex);

	return s;
}

SWITCH_DECLARE(int) switch_rtp_write_manual(switch_rtp_t *rtp_session,
											void *data, uint32_t datalen, uint8_t m, switch_payload_t payload, uint32_t ts, switch_frame_flag_t *flags)
{
	switch_size_t bytes;
	int ret = -1;
	switch_bool_t bundle_video_frame_lock_held = SWITCH_FALSE;

	if (!switch_rtp_ready(rtp_session) || !rtp_session->remote_addr || datalen > SWITCH_RTP_MAX_BUF_LEN) {
		return -1;
	}

	if (!rtp_write_ready(rtp_session, datalen, __LINE__)) {
		return 0;
	}

	if (payload == INVALID_PT) {
		return 0;
	}

	/* Drain-open-frame-first: defer CNG/DTMF while a video frame is mid-emission. */
	bundle_audio_defer(rtp_session);

	/* Block audio/DTMF while BUNDLE video frame burst in progress */
	if (rtp_session->bundle_has_video) {
		switch_mutex_lock(rtp_session->bundle_video_frame_lock);
		bundle_video_frame_lock_held = SWITCH_TRUE;
	}

	WRITE_INC(rtp_session);

	rtp_session->write_msg = rtp_session->send_msg;
	rtp_session->write_msg.header.x = 0;
	rtp_session->write_msg.ext = NULL;
	rtp_session->write_msg.ebody = NULL;
	rtp_session->write_msg.header.seq = htons(++rtp_session->seq);
	rtp_session->write_msg.header.ts = htonl(ts);
	rtp_session->write_msg.header.pt = payload;
	rtp_session->write_msg.header.m = m;
	memcpy(rtp_session->write_msg.body, data, datalen);

	bytes = rtp_header_len + datalen;

	if (switch_rtp_write_raw(rtp_session, (void *) &rtp_session->write_msg, &bytes, SWITCH_TRUE) != SWITCH_STATUS_SUCCESS) {
		rtp_session->seq--;
		ret = -1;
		goto end;
	}

	if (((*flags) & SFF_RTP_HEADER)) {
		rtp_session->last_write_ts = ts;
		rtp_session->flags[SWITCH_RTP_FLAG_RESET] = 0;
	}

	ret = (int) bytes;

 end:

	WRITE_DEC(rtp_session);

	/* Release BUNDLE video frame burst lock */
	if (bundle_video_frame_lock_held) {
		switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
		bundle_video_frame_lock_held = SWITCH_FALSE;
	}

	return ret;
}

static int rtp_write_manual_state(switch_rtp_t *rtp_session, switch_rtp_write_state_t *write_state,
							  void *data, uint32_t datalen, uint8_t m, switch_payload_t payload, uint32_t ts,
							  switch_frame_flag_t *flags, uint32_t ssrc, uint8_t mid_ext_id, const char *mid,
							  switch_payload_t in_payload, uint16_t in_seq, uint32_t in_ssrc, uint8_t source_mid_ext_id)
{
	switch_size_t bytes;
	uint16_t *seq;
	uint32_t *last_write_ts;
	uint32_t *reset;
	uint8_t *video_frame_open;
	uint8_t *video_frame_last_set;
	uint32_t *video_frame_src_ts;
	uint32_t *video_frame_out_ts;
	uint32_t *video_frame_last_src_ts;
	uint32_t *video_frame_last_out_ts;
	switch_time_t *video_frame_last_timestamp;
	uint8_t video_frame_commit_marker = 0;
	uint32_t video_frame_commit_src_ts = 0;
	uint32_t video_frame_commit_out_ts = 0;
	switch_time_t video_frame_commit_timestamp = 0;
	int ret = -1;

	if (!switch_rtp_ready(rtp_session) || !rtp_session->remote_addr || datalen > SWITCH_RTP_MAX_BUF_LEN) {
		return -1;
	}

	if (!rtp_write_ready(rtp_session, datalen, __LINE__)) {
		return 0;
	}

	if (payload == INVALID_PT) {
		return 0;
	}

	WRITE_INC(rtp_session);

	if (write_state) {
		if (!write_state->initialized) {
			write_state->seq = switch_rtp_request_sequence();
			write_state->last_write_timestamp = switch_micro_time_now();
			write_state->initialized = 1;
		}

		seq = &write_state->seq;
		last_write_ts = &write_state->last_write_ts;
		reset = &write_state->reset;
		video_frame_open = &write_state->video_frame_open;
		video_frame_last_set = &write_state->video_frame_last_set;
		video_frame_src_ts = &write_state->video_frame_src_ts;
		video_frame_out_ts = &write_state->video_frame_out_ts;
		video_frame_last_src_ts = &write_state->video_frame_last_src_ts;
		video_frame_last_out_ts = &write_state->video_frame_last_out_ts;
		video_frame_last_timestamp = &write_state->video_frame_last_timestamp;
	} else {
		seq = &rtp_session->seq;
		last_write_ts = &rtp_session->last_write_ts;
		reset = &rtp_session->flags[SWITCH_RTP_FLAG_RESET];
		video_frame_open = &rtp_session->video_frame_open;
		video_frame_last_set = &rtp_session->video_frame_last_set;
		video_frame_src_ts = &rtp_session->video_frame_src_ts;
		video_frame_out_ts = &rtp_session->video_frame_out_ts;
		video_frame_last_src_ts = &rtp_session->video_frame_last_src_ts;
		video_frame_last_out_ts = &rtp_session->video_frame_last_out_ts;
		video_frame_last_timestamp = &rtp_session->video_frame_last_timestamp;
	}

	if (flags && ((*flags) & SFF_EXTERNAL) && ssrc && mid_ext_id > 0 && mid && *mid) {
		switch_time_t frame_now = switch_micro_time_now();
		uint32_t src_ts = ts;

		/* Manual BUNDLE video writes can carry per-fragment source timestamps.
		   Hold one output timestamp until a source marker closes the frame, but
		   synthesize a marker if timestamp drift grows past ~100ms without one. */
		if (*video_frame_open && src_ts != *video_frame_src_ts && !m) {
			uint32_t open_src_delta = src_ts - *video_frame_src_ts;

			if (open_src_delta > 9000) {
				m = 1;
			}
		}

		if (!*video_frame_open) {
			uint32_t out_ts = src_ts;

			if (*video_frame_last_set) {
				uint32_t src_delta = src_ts - *video_frame_last_src_ts;
				uint32_t clock_delta = 1;

				if (frame_now > *video_frame_last_timestamp) {
					switch_time_t elapsed = frame_now - *video_frame_last_timestamp;
					clock_delta = (uint32_t) ((elapsed * 90) / 1000);
				}

				if (!src_delta || src_delta < 90 || src_delta > 90000) {
					if (clock_delta < 3000 || clock_delta > 90000) {
						clock_delta = 3000;
					}
					out_ts = *video_frame_last_out_ts + clock_delta;
				} else {
					out_ts = *video_frame_last_out_ts + src_delta;
				}
			}

			*video_frame_src_ts = src_ts;
			*video_frame_out_ts = out_ts;
			*video_frame_open = 1;

			/* Signal audio writer that a video frame is being emitted. */
			if (rtp_session->bundle_has_video) {
				switch_mutex_lock(rtp_session->bundle_video_frame_lock);
				rtp_session->bundle_video_frame_open_us = frame_now;
				rtp_session->bundle_video_frame_in_progress = 1;
				switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
			}
		}

		ts = *video_frame_out_ts;

		if (m) {
			video_frame_commit_marker = 1;
			video_frame_commit_src_ts = src_ts;
			video_frame_commit_out_ts = *video_frame_out_ts;
			video_frame_commit_timestamp = frame_now;
		}
	}

	rtp_session->write_msg = rtp_session->send_msg;
	rtp_session->write_msg.header.x = 0;
	rtp_session->write_msg.ext = NULL;
	rtp_session->write_msg.ebody = NULL;
	rtp_session->write_msg.header.seq = htons(++(*seq));
	rtp_session->write_msg.header.ts = htonl(ts);
	rtp_session->write_msg.header.pt = payload;
	rtp_session->write_msg.header.m = m;
	rtp_session->write_msg.header.ssrc = htonl(ssrc ? ssrc : rtp_session->ssrc);
	memcpy(rtp_session->write_msg.body, data, datalen);

	bytes = rtp_header_len + datalen;
	{
		if (rtp_apply_mid_extension(rtp_session, &rtp_session->write_msg, &bytes, mid_ext_id, mid, (flags && (*flags & (SFF_RAW_RTP | SFF_RAW_RTP_PARSE_FRAME | SFF_EXTERNAL | SFF_PROXY_PACKET))) ? SWITCH_TRUE : SWITCH_FALSE, 0, source_mid_ext_id) != SWITCH_STATUS_SUCCESS) {
			if (mid_ext_id > 0 && mid && *mid) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
					"Unable to apply RTP MID extension override id=%u mid=%s on manual packet\n", mid_ext_id, switch_str_nil(mid));
				(*seq)--;
				goto end;
			}
			rtp_log_mid_rewrite_drop(rtp_session, &rtp_session->write_msg, bytes, 0, "manual");
			(*seq)--;
			ret = -1;
			goto end;
		}
	}

	if (switch_rtp_write_raw(rtp_session, (void *) &rtp_session->write_msg, &bytes, SWITCH_TRUE) != SWITCH_STATUS_SUCCESS) {
		(*seq)--;
		ret = -1;
		goto end;
	}

	if (video_frame_commit_marker) {
		*video_frame_last_src_ts = video_frame_commit_src_ts;
		*video_frame_last_out_ts = video_frame_commit_out_ts;
		*video_frame_last_timestamp = video_frame_commit_timestamp;
		*video_frame_last_set = 1;
		*video_frame_open = 0;
		/* Frame fully emitted -- release deferred audio. */
		if (rtp_session->bundle_has_video) {
			switch_mutex_lock(rtp_session->bundle_video_frame_lock);
			rtp_session->bundle_video_frame_in_progress = 0;
			switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
		}
	}

	if (flags && ((*flags) & SFF_RTP_HEADER)) {
		*last_write_ts = ts;
		*reset = 0;
	}

	ret = (int) bytes;

 end:

	/* Error path: if a video frame was opened but send failed before
	   marker-commit, clear the in-progress flag so it cannot get stuck. */
	if (ret < 0 && video_frame_open && *video_frame_open && rtp_session->bundle_has_video) {
		switch_mutex_lock(rtp_session->bundle_video_frame_lock);
		rtp_session->bundle_video_frame_in_progress = 0;
		rtp_session->bundle_video_frame_open_us = 0;
		switch_mutex_unlock(rtp_session->bundle_video_frame_lock);
	}

	WRITE_DEC(rtp_session);

	return ret;
}



SWITCH_DECLARE(switch_status_t) switch_rtp_write_raw(switch_rtp_t *rtp_session, void *data, switch_size_t *bytes, switch_bool_t process_encryption)
{
	switch_status_t status = SWITCH_STATUS_FALSE;

	switch_assert(bytes);

	if (!switch_rtp_ready(rtp_session) || !rtp_session->remote_addr || *bytes > SWITCH_RTP_MAX_BUF_LEN) {
		return status;
	}

	if (!rtp_write_ready(rtp_session, *bytes, __LINE__)) {
		return SWITCH_STATUS_NOT_INITALIZED;
	}

	WRITE_INC(rtp_session);

	if (process_encryption) {
#ifdef ENABLE_SRTP
		switch_mutex_lock(rtp_session->ice_mutex);
		if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND]) {

			int sbytes = (int) *bytes;
			srtp_err_status_t stat;


			if (rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_RESET]) {
				switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_SECURE_SEND_RESET);
				srtp_dealloc(rtp_session->send_ctx[rtp_session->srtp_idx_rtp]);
				rtp_session->send_ctx[rtp_session->srtp_idx_rtp] = NULL;
				if (srtp_create(&rtp_session->send_ctx[rtp_session->srtp_idx_rtp],
										&rtp_session->send_policy[rtp_session->srtp_idx_rtp]) || !rtp_session->send_ctx[rtp_session->srtp_idx_rtp]) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR, "Error! RE-Activating Secure RTP SEND\n");
					rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND] = 0;
					status = SWITCH_STATUS_FALSE;
					switch_mutex_unlock(rtp_session->ice_mutex);
					goto end;
				} else {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO, "RE-Activating Secure RTP SEND\n");
				}
			}

			if (!rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_MKI]) {
				stat = srtp_protect(rtp_session->send_ctx[rtp_session->srtp_idx_rtp], &rtp_session->write_msg, &sbytes);
			} else {
				stat = srtp_protect_mki(rtp_session->send_ctx[rtp_session->srtp_idx_rtp], &rtp_session->write_msg, &sbytes, 1, SWITCH_CRYPTO_MKI_INDEX);
			}

			if (stat) {
				char *srtp_err = NULL;
				switch_srtp_err_to_txt(stat, &srtp_err);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_ERROR,
							  "BUNDLE SRTP protect failed raw media=%s code=%d text=%s pt=%u seq=%u ts=%u ssrc=%u marker=%d bytes_before=%" SWITCH_SIZE_T_FMT " bytes_after=%d secure_mki=%d header_x=%d ext=%p\n",
							  rtp_type(rtp_session), stat, switch_str_nil(srtp_err), rtp_session->write_msg.header.pt,
							  ntohs(rtp_session->write_msg.header.seq), ntohl(rtp_session->write_msg.header.ts),
							  ntohl(rtp_session->write_msg.header.ssrc), rtp_session->write_msg.header.m, *bytes, sbytes,
							  rtp_session->flags[SWITCH_RTP_FLAG_SECURE_SEND_MKI], rtp_session->write_msg.header.x, (void *)rtp_session->write_msg.ext);
				status = SWITCH_STATUS_FALSE;
				switch_mutex_unlock(rtp_session->ice_mutex);
				goto end;
			}
			*bytes = sbytes;
		}
		switch_mutex_unlock(rtp_session->ice_mutex);
#endif
	}

	status = switch_socket_sendto(rtp_session->sock_output, rtp_session->remote_addr, 0, data, bytes);
#if defined(ENABLE_SRTP)
 end:
#endif

	WRITE_DEC(rtp_session);

	return status;
}

SWITCH_DECLARE(uint32_t) switch_rtp_get_ssrc(switch_rtp_t *rtp_session)
{
	return rtp_session->ssrc;
}

SWITCH_DECLARE(uint32_t) switch_rtp_get_sent_frames(switch_rtp_t *rtp_session, uint32_t *ts, switch_bool_t *kept)
{
	if (!rtp_session) {
		return 0;
	}
	if (ts) {
		*ts = rtp_session->sent_frame_ts;
	}
	if (kept) {
		*kept = rtp_session->sent_frame_ts_kept;
	}

	return rtp_session->sent_frames;
}

SWITCH_DECLARE(uint32_t) switch_rtp_get_remote_ssrc(switch_rtp_t *rtp_session)
{
	return rtp_session->remote_ssrc;
}

SWITCH_DECLARE(uint32_t) switch_rtp_get_new_ssrc(switch_rtp_t *rtp_session)
{
	if (!rtp_session) return 0;
	rtp_session->ssrc = (uint32_t) ((intptr_t) rtp_session + (switch_time_t)switch_epoch_time_now(NULL));
	return rtp_session->ssrc;
}

SWITCH_DECLARE(void) switch_rtp_set_private(switch_rtp_t *rtp_session, void *private_data)
{
	rtp_session->private_data = private_data;
}

SWITCH_DECLARE(void *) switch_rtp_get_private(switch_rtp_t *rtp_session)
{
	return rtp_session->private_data;
}

SWITCH_DECLARE(switch_core_session_t*) switch_rtp_get_core_session(switch_rtp_t *rtp_session)
{
	return rtp_session->session;
}

SWITCH_DECLARE(void) switch_rtp_fork_fire_start_event(switch_rtp_t *rtp_session)
{
	switch_fork_state_t *fork = NULL;
	switch_fork_session_t *fork_rx = NULL, *fork_tx = NULL;
	char *s = NULL;
	cJSON *f = NULL;
	cJSON *forkInfo = NULL;

	if (!rtp_session) {
		goto end;
	}

	fork = &rtp_session->fork;

	if (fork->start_event_fired) {
		goto end;
	}

	f = cJSON_CreateObject();
	forkInfo = cJSON_CreateObject();
	if (!f || !forkInfo) {
		goto end;
	}

	fork_rx = &fork->fork_rx;
	fork_tx = &fork->fork_tx;

	{
		// fill in 'fork' content

		if (strlen(fork->id)) {
			if (cJSON_AddStringToObject(forkInfo, "id", fork->id) == NULL) {
				goto end;
			}
		}

		if (cJSON_AddStringToObject(forkInfo, "ip_address", fork->local_ip) == NULL) {
			goto end;
		}

		if (cJSON_AddNumberToObject(forkInfo, "tx_port", fork->local_port) == NULL) {
			goto end;
		}

		if (cJSON_AddNumberToObject(forkInfo, "rx_port", fork->local_port) == NULL) {
			goto end;
		}

		cJSON_AddItemToObject(f, "fork", forkInfo);
	}


	if (fork_rx->active) {

		cJSON *rx = cJSON_CreateObject();

		// fill in 'rx' content

		if (cJSON_AddNumberToObject(rx, "ssrc", fork_rx->ssrc) == NULL) {
			goto end;
		}

		if (cJSON_AddStringToObject(rx, "ip", fork_rx->host_str) == NULL) {
			goto end;
		}

		if (cJSON_AddNumberToObject(rx, "port", fork_rx->port) == NULL) {
			goto end;
		}

		if (fork_rx->transcoding) {
			cJSON_AddBoolToObject(rx, "transcoding", 1);
			cJSON_AddStringToObject(rx, "transcoding_codec_in", fork_rx->rtp_codec);
			cJSON_AddStringToObject(rx, "transcoding_codec_out", fork_rx->fork_codec);
			cJSON_AddNumberToObject(rx, "transcoding_pt_in", fork_rx->rtp_pt);
			cJSON_AddNumberToObject(rx, "transcoding_pt_out", fork_rx->transcoding_pt);
		} else {
			cJSON_AddBoolToObject(rx, "transcoding", 0);
		}

		cJSON_AddItemToObject(f, "rx", rx);
	}


	if (fork_tx->active) {

		cJSON *tx = cJSON_CreateObject();
		// fill in 'tx' content

		if (cJSON_AddNumberToObject(tx, "ssrc", fork_tx->ssrc) == NULL) {
			goto end;
		}

		if (cJSON_AddStringToObject(tx, "ip", fork_tx->host_str) == NULL) {
			goto end;
		}

		if (cJSON_AddNumberToObject(tx, "port", fork_tx->port) == NULL) {
			goto end;
		}

		if (fork_tx->transcoding) {
			cJSON_AddBoolToObject(tx, "transcoding", 1);
			cJSON_AddStringToObject(tx, "transcoding_codec_in", fork_tx->rtp_codec);
			cJSON_AddStringToObject(tx, "transcoding_codec_out", fork_tx->fork_codec);
			cJSON_AddNumberToObject(tx, "transcoding_pt_in", fork_tx->rtp_pt);
			cJSON_AddNumberToObject(tx, "transcoding_pt_out", fork_tx->transcoding_pt);
		} else {
			cJSON_AddBoolToObject(tx, "transcoding", 0);
		}

		cJSON_AddItemToObject(f, "tx", tx);
	}

	fork->start_time = switch_time_now() / 1000;

	if (f) {
		s = cJSON_Print(f);
		if (s == NULL) {
			goto end;
		}

		switch_core_media_fork_do_fire_start_event(rtp_session->session, fork, s);
		fork->start_event_fired = 1;
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "%s Fork: fired start event with variable_media_fork_request:\n%s\n", (rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName"), s);
	}

end:
    if (f) cJSON_Delete(f);
	if (s) free(s);
}

SWITCH_DECLARE(void) switch_rtp_fork_fire_stop_event(switch_rtp_t *rtp_session)
{
	switch_fork_state_t *fork = NULL;
	uint32_t current_duration = 0, last_duration = 0;

	fork = &rtp_session->fork;
	if (fork->stop_event_fired) {
		return;
	}

	fork->stop_time = switch_time_now() / 1000;
	last_duration = fork->duration;
	current_duration = (fork->start_time && fork->stop_time >= fork->start_time) ? (fork->stop_time - fork->start_time) : 0;
	fork->duration = current_duration + last_duration;

	switch_core_media_fork_do_fire_stop_event(rtp_session->session, fork, last_duration);
	fork->stop_event_fired = 1;
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_NOTICE, "%s Fork: fired stop event with duration of %d -> %d:\n", (rtp_session->session ? switch_channel_get_name(switch_core_session_get_channel(rtp_session->session)) : "NoName"), current_duration, fork->duration);
}

static switch_status_t switch_rtp_sendto(switch_rtp_t *rtp_session, switch_socket_t *sock, switch_sockaddr_t *where, int32_t flags, rtp_msg_t *send_msg, switch_size_t *len)
{
	if (!rtp_session) {
		return SWITCH_STATUS_GENERR;
	}

	return switch_socket_sendto(sock, where, 0, (void *) send_msg, len);
}

SWITCH_DECLARE(switch_status_t) switch_rtp_transcode(switch_codec_t *codec_in, switch_codec_t *codec_out, char *payload_in, uint32_t len_in, char *payload_out, uint32_t *len_out, uint32_t rate_in, uint32_t rate_out)
{
	char buf[2048] = { 0 };
	uint32_t buf_len = 2048;
	unsigned int flags = 0;

	if (!codec_in || !codec_out || !payload_in || len_in == 0 || !payload_out || len_out == 0) {
		return SWITCH_STATUS_TERM;
	}

	if (switch_core_codec_decode(codec_in, NULL, payload_in, len_in, rate_in, buf, &buf_len, &rate_in, &flags) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Transcoding: decoder error\n");
		return SWITCH_STATUS_BREAK;
	}


	if (switch_core_codec_encode(codec_out, NULL, buf, buf_len, rate_out, payload_out, len_out, &rate_out, &flags) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Transcoding: encoder error\n");
		return SWITCH_STATUS_BREAK;
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_time_t) switch_rtp_session_get_dtls_checks_started(switch_rtp_t *rtp_session)
{
	return rtp_session->dtls_checks_started;
}

SWITCH_DECLARE(switch_time_t) switch_rtp_session_set_dtls_checks_started(switch_rtp_t *rtp_session, switch_time_t dtls_checks_started)
{
	rtp_session->dtls_checks_started = dtls_checks_started;

	return rtp_session->dtls_checks_started;
}

SWITCH_DECLARE(switch_sockaddr_t*) switch_rtp_session_get_remote_addr(switch_rtp_t *rtp_session)
{
	return rtp_session->remote_addr;
}
 
 SWITCH_DECLARE(switch_sockaddr_t*) switch_rtp_session_get_rtcp_remote_addr(switch_rtp_t *rtp_session)
 {
 	return rtp_session->rtcp_remote_addr;
 }
 
 SWITCH_DECLARE(char *) switch_rtp_session_get_type(switch_rtp_t *rtp_session)
 {
 	return rtp_type(rtp_session);
 }


rtp_extension_t *switch_rtp_find_extension(switch_rtp_t *rtp_session, uint8_t id) 
{
	int i;

	for (i = 0; i < rtp_session->num_remote_extensions; i++) {
		if (rtp_session->remote_extensions[i].id == id) {
			return &rtp_session->remote_extensions[i];
		}
	}
	return NULL;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_handle_extensions(switch_rtp_t *rtp_session, switch_size_t packet_bytes)
{
	uint8_t mid_recv_enabled = 0, mid_recv_ext_id = 0;

	rtp_session->recv_msg.ext = NULL;
	rtp_session->recv_msg.ebody = NULL;
	rtp_session->recv_rtp_exts_size = 0;
	rtp_session->ext_total_len = 0;

	switch_mutex_lock(rtp_session->mid_mutex);
	mid_recv_enabled = rtp_session->ext_mid.recv_enabled;
	mid_recv_ext_id = rtp_session->ext_mid.recv_ext_id;
	rtp_session->recv_msg.mid_ext_id = mid_recv_enabled ? mid_recv_ext_id : 0;
	if (mid_recv_enabled) {
		memset(rtp_session->ext_mid.remote_mid, 0, sizeof(rtp_session->ext_mid.remote_mid));
	}
	switch_mutex_unlock(rtp_session->mid_mutex);

	/* Do not advance recv_msg.ebody past the CSRC list here; read_rtp_packet() does that
	 * once. Advancing it in both places double-counted CSRC, mislocating the extension so
	 * it was never reliably stripped when cc > 0. This function only needs to *read* the
	 * extension, so it locates it at body + CSRC locally below. */

	if (!rtp_session->has_rtp || rtp_session->flags[SWITCH_RTP_FLAG_UDPTL]) return SWITCH_STATUS_SUCCESS;

	{
		uint8_t *packet_start = (uint8_t *) &rtp_session->recv_msg.header;
		uint8_t *packet_end = packet_start + packet_bytes;
		switch_size_t base_hdr_len = rtp_header_len + (rtp_session->recv_msg.header.cc * 4);

		if (packet_bytes < base_hdr_len || packet_end < packet_start) {
			return SWITCH_STATUS_FALSE;
		}

		rtp_session->recv_msg.ebody = (char *)packet_start + base_hdr_len;


	if (!rtp_session->flags[SWITCH_RTP_FLAG_PROXY_MEDIA] &&
		rtp_session->recv_msg.header.x) {

		switch_rtp_hdr_ext_t *recv_ext = NULL;
		uint16_t ext_len_field = 0;
		uint16_t ext_profile = 0;
		uint32_t total_ext_bytes = 0;
		uint8_t *ext_data_ptr = NULL;
		uint8_t *ext_end = NULL;
		uint8_t ext_id = 0, ext_len = 0;
		uint8_t ext_header_len = 1;
		uint16_t ext_payload_len = 0;

		recv_ext = (switch_rtp_hdr_ext_t *) rtp_session->recv_msg.ebody;
		if ((uint8_t *)recv_ext + 4 > packet_end) {
			return SWITCH_STATUS_FALSE;
		}
		ext_len_field = ntohs(recv_ext->length);
		total_ext_bytes = ext_len_field * 4;
		ext_data_ptr = (uint8_t *) recv_ext + 4;
		if (total_ext_bytes > (uint32_t)(packet_end - ext_data_ptr)) {
			return SWITCH_STATUS_FALSE;
		}

		rtp_session->recv_msg.ext = recv_ext;

		if (ext_len_field > 0) {
			rtp_session->recv_rtp_exts_size = total_ext_bytes + 4;
			ext_profile = ntohs(recv_ext->profile);

			if (ext_profile == 0xbede) {
				ext_end = ext_data_ptr + total_ext_bytes;

				while (ext_data_ptr < ext_end) {
					uint32_t remaining_ext_bytes = (uint32_t)(ext_end - ext_data_ptr);
					ext_id = (*ext_data_ptr & 0xF0) >> 4;
					ext_len = *ext_data_ptr & 0x0F;
					ext_payload_len = ext_len + 1;

					if (ext_id == 0) {
						if (*ext_data_ptr == 0x00) {
							ext_data_ptr++;
							continue;
						}
						/* RFC 8285 padding is only zero bytes. A non-zero id=0 nibble
						 * is not a valid one-byte element, but the RTP payload itself is
						 * still usable; stop parsing extensions instead of dropping media. */
						break;
					}

					if (ext_id == 15) {
						/* Reserved in the one-byte header form. Treat it as end-of-parse,
						 * not a packet-level failure. */
						break;
					}

					if ((uint32_t)(ext_header_len + ext_payload_len) > remaining_ext_bytes) {
						return SWITCH_STATUS_FALSE;
					}

					if (mid_recv_enabled && ext_id == mid_recv_ext_id) {
						const size_t copy_len = (ext_payload_len > sizeof(rtp_session->ext_mid.remote_mid) - 1) ? sizeof(rtp_session->ext_mid.remote_mid) - 1 : ext_payload_len;

						switch_mutex_lock(rtp_session->mid_mutex);
						if (rtp_session->ext_mid.recv_enabled && rtp_session->ext_mid.recv_ext_id == mid_recv_ext_id) {
							memset(rtp_session->ext_mid.remote_mid, 0, sizeof(rtp_session->ext_mid.remote_mid));
							memcpy(rtp_session->ext_mid.remote_mid, ext_data_ptr + 1, copy_len);
						}
						switch_mutex_unlock(rtp_session->mid_mutex);
					}

					rtp_session->ext_total_len = ext_header_len + ext_payload_len;
					ext_data_ptr += rtp_session->ext_total_len;
				}
			}
		}
	}
	}
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_enable_mid_receive(switch_rtp_t *rtp_session, uint8_t ext_id)
{
	if (!rtp_session || !ext_id || ext_id > 14) return SWITCH_STATUS_FALSE;
	return switch_rtp_configure_mid(rtp_session, 0, NULL, ext_id);
}

SWITCH_DECLARE(switch_status_t) switch_rtp_enable_mid(switch_rtp_t *rtp_session, uint8_t ext_id, const char *mid)
{
	if (!rtp_session || !ext_id || ext_id > 14) return SWITCH_STATUS_FALSE;
	return switch_rtp_configure_mid(rtp_session, ext_id, mid, ext_id);
}

SWITCH_DECLARE(switch_status_t) switch_rtp_configure_mid(switch_rtp_t *rtp_session, uint8_t send_ext_id, const char *mid, uint8_t recv_ext_id)
{
	size_t L = 0;

	if (!rtp_session || send_ext_id > 14 || recv_ext_id > 14 || (send_ext_id && zstr(mid))) return SWITCH_STATUS_FALSE;
	if (send_ext_id) {
		L = strlen(mid);
		if (L > SWITCH_RTP_MID_MAX_LEN) return SWITCH_STATUS_FALSE;
	}

	switch_mutex_lock(rtp_session->mid_mutex);
	memset(&rtp_session->ext_mid, 0, sizeof(rtp_session->ext_mid));
	if (send_ext_id) {
		rtp_session->ext_mid.send_ext_id = send_ext_id;
		rtp_session->ext_mid.send_enabled = 1;
		memcpy(rtp_session->ext_mid.local_mid, mid, L);
	}
	if (recv_ext_id) {
		rtp_session->ext_mid.recv_ext_id = recv_ext_id;
		rtp_session->ext_mid.recv_enabled = 1;
	}
	switch_mutex_unlock(rtp_session->mid_mutex);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_disable_mid(switch_rtp_t *rtp_session)
{
	return switch_rtp_configure_mid(rtp_session, 0, NULL, 0);
}

SWITCH_DECLARE(const char *) switch_rtp_get_received_mid(switch_rtp_t *rtp_session)
{
	const char *mid = NULL;

	if (!rtp_session) return NULL;

	switch_mutex_lock(rtp_session->mid_mutex);
	if (rtp_session->ext_mid.recv_enabled && !zstr(rtp_session->ext_mid.remote_mid)) {
		mid = rtp_session->ext_mid.remote_mid;
	}
	switch_mutex_unlock(rtp_session->mid_mutex);
	return mid;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_copy_received_mid(switch_rtp_t *rtp_session, char *mid, switch_size_t mid_len)
{
	if (!rtp_session || !mid || !mid_len) return SWITCH_STATUS_FALSE;
	mid[0] = '\0';

	switch_mutex_lock(rtp_session->mid_mutex);
	if (rtp_session->ext_mid.recv_enabled && !zstr(rtp_session->ext_mid.remote_mid)) {
		switch_copy_string(mid, rtp_session->ext_mid.remote_mid, mid_len);
	}
	switch_mutex_unlock(rtp_session->mid_mutex);

	return zstr(mid) ? SWITCH_STATUS_FALSE : SWITCH_STATUS_SUCCESS;
}

static switch_status_t rtp_strip_header_extensions(rtp_msg_t *send_msg, switch_size_t *bytes, switch_size_t trusted_payload_offset)
{
	switch_rtp_hdr_ext_t *ext_hdr;
	size_t csrc_bytes, body_header_bytes, old_ext_total, payload_bytes;

	if (!send_msg || !bytes || *bytes < rtp_header_len) return SWITCH_STATUS_FALSE;
	if (!send_msg->header.x) return SWITCH_STATUS_SUCCESS;

	csrc_bytes = (size_t)send_msg->header.cc * sizeof(uint32_t);
	body_header_bytes = csrc_bytes;
	if (*bytes < rtp_header_len + body_header_bytes + 4) return SWITCH_STATUS_FALSE;

	ext_hdr = (switch_rtp_hdr_ext_t *)(send_msg->body + body_header_bytes);
	old_ext_total = 4 + ((size_t)ntohs(ext_hdr->length) * 4);
	if (trusted_payload_offset) {
		if (trusted_payload_offset < rtp_header_len + body_header_bytes + 4 || trusted_payload_offset > *bytes) {
			return SWITCH_STATUS_FALSE;
		}
		old_ext_total = trusted_payload_offset - rtp_header_len - body_header_bytes;
	} else if (*bytes < rtp_header_len + body_header_bytes + old_ext_total) {
		return SWITCH_STATUS_FALSE;
	}

	payload_bytes = *bytes - rtp_header_len - body_header_bytes - old_ext_total;
	memmove(send_msg->body + body_header_bytes,
		send_msg->body + body_header_bytes + old_ext_total,
		payload_bytes);
	send_msg->header.x = 0;
	*bytes = (switch_size_t)(rtp_header_len + body_header_bytes + payload_bytes);
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t rtp_remove_mid_extension(rtp_msg_t *send_msg, switch_size_t *bytes, uint8_t ext_id, switch_size_t trusted_payload_offset)
{
	switch_rtp_hdr_ext_t *ext_hdr;
	uint8_t *ext_data;
	size_t csrc_bytes, body_header_bytes, old_ext_data_bytes, old_ext_total, payload_bytes;
	size_t read_offset = 0, write_offset = 0, new_ext_data_bytes, new_ext_total;
	switch_bool_t found = SWITCH_FALSE;

	if (!send_msg || !bytes || *bytes < rtp_header_len || !ext_id || ext_id > 14) return SWITCH_STATUS_FALSE;
	if (!send_msg->header.x) return SWITCH_STATUS_SUCCESS;

	csrc_bytes = (size_t)send_msg->header.cc * sizeof(uint32_t);
	body_header_bytes = csrc_bytes;
	if (*bytes < rtp_header_len + body_header_bytes + 4) return SWITCH_STATUS_SUCCESS;

	ext_hdr = (switch_rtp_hdr_ext_t *)(send_msg->body + body_header_bytes);
	if (ntohs(ext_hdr->profile) != 0xBEDE) return SWITCH_STATUS_SUCCESS;

	old_ext_data_bytes = (size_t)ntohs(ext_hdr->length) * 4;
	old_ext_total = 4 + old_ext_data_bytes;
	if (trusted_payload_offset) {
		size_t trusted_ext_total;

		if (trusted_payload_offset < rtp_header_len + body_header_bytes + 4 || trusted_payload_offset > *bytes) {
			return SWITCH_STATUS_SUCCESS;
		}
		trusted_ext_total = trusted_payload_offset - rtp_header_len - body_header_bytes;
		if (trusted_ext_total != old_ext_total) return SWITCH_STATUS_SUCCESS;
	} else if (*bytes < rtp_header_len + body_header_bytes + old_ext_total) {
		return SWITCH_STATUS_SUCCESS;
	}

	ext_data = (uint8_t *)ext_hdr + 4;
	while (read_offset < old_ext_data_bytes) {
		uint8_t element = ext_data[read_offset];
		uint8_t element_id;
		size_t element_len;

		if (!element) {
			read_offset++;
			continue;
		}
		element_id = (uint8_t)(element >> 4);
		if (element_id == 15) return SWITCH_STATUS_SUCCESS;
		element_len = 2 + (size_t)(element & 0x0f);
		if (read_offset + element_len > old_ext_data_bytes) return SWITCH_STATUS_SUCCESS;
		if (element_id == ext_id) found = SWITCH_TRUE;
		read_offset += element_len;
	}

	if (!found) return SWITCH_STATUS_SUCCESS;

	read_offset = 0;
	while (read_offset < old_ext_data_bytes) {
		uint8_t element = ext_data[read_offset];
		uint8_t element_id;
		size_t element_len;

		if (!element) {
			read_offset++;
			continue;
		}
		element_id = (uint8_t)(element >> 4);
		element_len = 2 + (size_t)(element & 0x0f);
		if (element_id != ext_id) {
			memmove(ext_data + write_offset, ext_data + read_offset, element_len);
			write_offset += element_len;
		}
		read_offset += element_len;
	}

	payload_bytes = *bytes - rtp_header_len - body_header_bytes - old_ext_total;
	if (!write_offset) {
		memmove(send_msg->body + body_header_bytes,
			send_msg->body + body_header_bytes + old_ext_total,
			payload_bytes);
		send_msg->header.x = 0;
		*bytes = (switch_size_t)(rtp_header_len + body_header_bytes + payload_bytes);
		return SWITCH_STATUS_SUCCESS;
	}

	new_ext_data_bytes = (write_offset + 3) & ~(size_t)3;
	new_ext_total = 4 + new_ext_data_bytes;
	memmove(send_msg->body + body_header_bytes + new_ext_total,
		send_msg->body + body_header_bytes + old_ext_total,
		payload_bytes);
	memset(ext_data + write_offset, 0, new_ext_data_bytes - write_offset);
	ext_hdr->length = htons((uint16_t)(new_ext_data_bytes / 4));
	*bytes = (switch_size_t)(rtp_header_len + body_header_bytes + new_ext_total + payload_bytes);
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t rtp_apply_mid_extension(switch_rtp_t *rtp_session, rtp_msg_t *send_msg, switch_size_t *bytes, uint8_t ext_id, const char *mid, switch_bool_t drop_peer_extensions, switch_size_t trusted_payload_offset, uint8_t source_mid_ext_id)
{
	uint8_t effective_ext_id = ext_id;
	char mid_snapshot[SWITCH_RTP_MID_MAX_LEN + 1] = "";
	const char *effective_mid = mid;

	if (!(effective_ext_id && !zstr(effective_mid))) {
		if (!rtp_session) return SWITCH_STATUS_SUCCESS;

		switch_mutex_lock(rtp_session->mid_mutex);
		if (rtp_session->ext_mid.send_enabled && rtp_session->ext_mid.send_ext_id && !zstr(rtp_session->ext_mid.local_mid)) {
			effective_ext_id = rtp_session->ext_mid.send_ext_id;
			switch_copy_string(mid_snapshot, rtp_session->ext_mid.local_mid, sizeof(mid_snapshot));
		}
		switch_mutex_unlock(rtp_session->mid_mutex);

		if (!effective_ext_id || zstr(mid_snapshot)) {
			return drop_peer_extensions && source_mid_ext_id >= 1 && source_mid_ext_id <= 14
				? rtp_remove_mid_extension(send_msg, bytes, source_mid_ext_id, trusted_payload_offset)
				: SWITCH_STATUS_SUCCESS;
		}
		effective_mid = mid_snapshot;
	}

	return rtp_add_mid_extension(send_msg, bytes, effective_ext_id, effective_mid, drop_peer_extensions, trusted_payload_offset);
}

static switch_status_t rtp_add_mid_extension(rtp_msg_t *send_msg, switch_size_t *bytes, uint8_t ext_id, const char *mid, switch_bool_t drop_peer_extensions, switch_size_t trusted_payload_offset)
{
	uint8_t *ext_ptr, *ext_data;
	uint16_t words;
	size_t payload_len, ext_data_bytes, ext_data_padded, old_ext_data_bytes = 0, old_ext_total = 0, new_ext_total, payload_bytes, off;
	size_t csrc_bytes, body_header_bytes;
	uint8_t len_field, pad, mid_ext_id = ext_id;
	const char *mid_value = mid;
	switch_rtp_hdr_ext_t *ext_hdr;

	if (!send_msg || !bytes || *bytes < rtp_header_len) return SWITCH_STATUS_FALSE;

	csrc_bytes = (size_t)send_msg->header.cc * sizeof(uint32_t);
	body_header_bytes = csrc_bytes;

	if (*bytes < rtp_header_len + body_header_bytes) return SWITCH_STATUS_FALSE;

	/* Locate the extension through body because caller-owned packet buffers are smaller than rtp_msg_t. */
	ext_hdr = (switch_rtp_hdr_ext_t *) (send_msg->body + body_header_bytes);

	if (!mid_ext_id || mid_ext_id > 14 || zstr(mid_value)) return SWITCH_STATUS_FALSE;

	payload_len = strlen(mid_value);
	if (!payload_len) return SWITCH_STATUS_FALSE;
	/* Reject rather than truncate MIDs beyond the one-byte extension limit because BUNDLE matching is exact. */
	if (payload_len > SWITCH_RTP_MID_MAX_LEN) return SWITCH_STATUS_FALSE;
	if (send_msg->header.x) {
		words = ntohs(ext_hdr->length);
		old_ext_data_bytes = (size_t)words * 4;
		old_ext_total = 4 + old_ext_data_bytes;

		if (trusted_payload_offset) {
			if (trusted_payload_offset < rtp_header_len + body_header_bytes + 4 || trusted_payload_offset > *bytes) {
				return SWITCH_STATUS_FALSE;
			}
			old_ext_total = trusted_payload_offset - rtp_header_len - body_header_bytes;
			if (old_ext_total != 4 + old_ext_data_bytes) old_ext_data_bytes = 0;
		} else if (*bytes < rtp_header_len + body_header_bytes + old_ext_total) {
			return SWITCH_STATUS_FALSE;
		}

		if (old_ext_total && ntohs(ext_hdr->profile) == 0xBEDE && drop_peer_extensions) {
			/* Drop peer-scoped BEDE elements before stamping the outbound leg's negotiated MID. */
			old_ext_data_bytes = 0;
		} else if (old_ext_total && ntohs(ext_hdr->profile) == 0xBEDE) {
			ext_data = (uint8_t *)ext_hdr + 4;

			for (off = 0; off < old_ext_data_bytes;) {
				uint8_t hdr = ext_data[off];
				uint8_t elem_id;
				size_t elem_payload_len, elem_len;

				if (!hdr) {
					off++;
					continue;
				}

				elem_id = (uint8_t)(hdr >> 4);
				elem_payload_len = (size_t)((hdr & 0x0F) + 1);
				elem_len = 1 + elem_payload_len;
				if (off + elem_len > old_ext_data_bytes) return SWITCH_STATUS_FALSE;

				if (elem_id == mid_ext_id) {
					/* For locally generated outbound extensions, preserve negotiated
					   elements such as audio-level and replace only any existing MID. */
					memmove(ext_data + off, ext_data + off + elem_len, old_ext_data_bytes - off - elem_len);
					old_ext_data_bytes -= elem_len;
					memset(ext_data + old_ext_data_bytes, 0, elem_len);
					continue;
				}

				off += elem_len;
			}

			while (old_ext_data_bytes && !ext_data[old_ext_data_bytes - 1]) {
				old_ext_data_bytes--;
			}
		} else {
			/* Replace non-BEDE peer extensions so BUNDLE writes can stamp the outbound leg's negotiated MID. */
			old_ext_data_bytes = 0;
		}
	}

	ext_data_bytes = old_ext_data_bytes + 1 + payload_len;
	pad = (uint8_t)((4 - (ext_data_bytes & 3)) & 3);
	ext_data_padded = ext_data_bytes + pad;
	new_ext_total = 4 + ext_data_padded;
	payload_bytes = *bytes - rtp_header_len - body_header_bytes - old_ext_total;

	/* Reject rewrites whose complete RTP packet would exceed the caller-owned buffer. */
	if (rtp_header_len + body_header_bytes + new_ext_total + payload_bytes > SWITCH_RTP_MAX_BUF_LEN) {
		return SWITCH_STATUS_FALSE;
	}
	/* BUNDLE sanity: ensure the existing packet was large enough that payload_bytes
	 * is a valid (non-negative) span. Combined with the earlier "*bytes < rtp_header_len
	 * + body_header_bytes + old_ext_total" guard, this means the source memmove range is
	 * fully inside the input packet. */
	if (*bytes < rtp_header_len + body_header_bytes + old_ext_total) {
		return SWITCH_STATUS_FALSE;
	}

	memmove(send_msg->body + body_header_bytes + new_ext_total,
			send_msg->body + body_header_bytes + old_ext_total,
			payload_bytes);
	send_msg->header.x = 1;
	ext_hdr->profile = htons(0xBEDE);
	ext_hdr->length = htons((uint16_t)(ext_data_padded / 4));

	ext_ptr = (uint8_t *)ext_hdr + 4 + old_ext_data_bytes;
	len_field = (uint8_t)(payload_len - 1);
	*ext_ptr++ = (mid_ext_id << 4) | (len_field & 0x0F);
	memcpy(ext_ptr, mid_value, payload_len);
	ext_ptr += payload_len;
	if (pad) {
		memset(ext_ptr, 0, pad);
	}

	*bytes = (switch_size_t)(rtp_header_len + body_header_bytes + new_ext_total + payload_bytes);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_rtp_test_rewrite_mid_extension(switch_rtp_packet_t *packet, switch_size_t *bytes, uint8_t ext_id, const char *mid, switch_bool_t drop_peer_extensions, switch_size_t trusted_payload_offset)
{
	if (!packet) return SWITCH_STATUS_FALSE;
	return rtp_add_mid_extension((rtp_msg_t *) packet, bytes, ext_id, mid, drop_peer_extensions, trusted_payload_offset);
}

SWITCH_DECLARE(switch_status_t) switch_rtp_test_strip_header_extensions(switch_rtp_packet_t *packet, switch_size_t *bytes, switch_size_t trusted_payload_offset)
{
	if (!packet) return SWITCH_STATUS_FALSE;
	return rtp_strip_header_extensions((rtp_msg_t *)packet, bytes, trusted_payload_offset);
}

SWITCH_DECLARE(switch_status_t) switch_rtp_test_add_audio_level_and_rewrite_mid(switch_rtp_t *rtp_session, switch_rtp_packet_t *packet, switch_size_t *bytes, uint8_t ext_id, const char *mid, switch_size_t trusted_payload_offset)
{
	switch_size_t before;

	if (!rtp_session || !packet || !bytes) return SWITCH_STATUS_FALSE;
	before = *bytes;
	if (!rtp_add_extension_header(rtp_session, (rtp_msg_t *)packet, 42, packet->body, bytes) || *bytes <= before) {
		return SWITCH_STATUS_FALSE;
	}
	trusted_payload_offset = rtp_advance_trusted_payload_offset(trusted_payload_offset, before, *bytes);
	return rtp_add_mid_extension((rtp_msg_t *)packet, bytes, ext_id, mid, SWITCH_TRUE, trusted_payload_offset);
}

SWITCH_DECLARE(switch_status_t) switch_rtp_test_set_received_mid(switch_rtp_t *rtp_session, const char *mid)
{
	if (!rtp_session || zstr(mid) || strlen(mid) > SWITCH_RTP_MID_MAX_LEN) return SWITCH_STATUS_FALSE;
	switch_mutex_lock(rtp_session->mid_mutex);
	memset(rtp_session->ext_mid.remote_mid, 0, sizeof(rtp_session->ext_mid.remote_mid));
	switch_copy_string(rtp_session->ext_mid.remote_mid, mid, sizeof(rtp_session->ext_mid.remote_mid));
	switch_mutex_unlock(rtp_session->mid_mutex);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(void) switch_rtp_set_ice_candidate_cb(switch_rtp_t *rtp_session, switch_ice_candidate_cb_t cb, void *user_data)
{
	if (!rtp_session) return;
	rtp_session->trickle.cb = cb;
	rtp_session->trickle.user_data = user_data;
}


 /* Choose RTP vs RTCP ICE context based on candidate component and RTCP-MUX */
 static switch_rtp_ice_t *select_ice_for_component(switch_rtp_t *rtp_session, int component_id)
 {    
	switch_rtp_ice_t *ice = &rtp_session->ice; /* component 1 (RTP) by default */
	if (component_id == 2 && !rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX]) {
		ice = &rtp_session->rtcp_ice;          /* component 2 (RTCP), when not muxed */
	}
	return ice;
 }

/* Ingest an incoming "a=candidate" (trickle) into the active ICE agent */
static switch_status_t switch_rtp_internal_add_remote_candidate(switch_rtp_t *rtp_session, const switch_rtp_ice_cand_t *cand, int mline_index, const char *mid)
{
#ifdef SWITCH_HAVE_ICE
	switch_rtp_ice_t *ice;
	uint32_t idx;
	uint32_t insert_at = 0;
	int fam = AF_UNSPEC; 

	if (!rtp_session || !cand) {
		return SWITCH_STATUS_FALSE;
	}

	if (!ice_remote_ip_is_acceptable(rtp_session, cand->ip, cand->transport, &fam)) {
		ice_log_cand(rtp_session, "drop", "invalid-addr", mid, mline_index, cand->component_id, cand->transport, cand->ip, cand->port, 
				"family=%s", (fam == AF_INET) ? "ipv4" : (fam == AF_INET6) ? "ipv6" : "unspec");
		return SWITCH_STATUS_SUCCESS;
	}

	ice = select_ice_for_component(rtp_session, cand->component_id);
	if (!ice || !ice->ice_params) {
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
					"Trickle ICE: ICE not initialized yet for component %d (mid=%s index=%d), dropping candidate\n",
					 cand->component_id, mid ? mid : "(null)", mline_index);
	return SWITCH_STATUS_FALSE;
	}

	
	/* Bail if the session is being torn down — pool and ice_params may be freed imminently */
	if (rtp_session->session) {
		switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
		if (channel && (switch_channel_down_nosig(channel) || switch_channel_get_state(channel) >= CS_HANGUP)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
					"Trickle ICE: session hanging up, dropping candidate (mid=%s idx=%d comp=%d)\n",
					mid ? mid : "(null)", mline_index, cand->component_id);
			return SWITCH_STATUS_FALSE;
		}
	}

	switch_mutex_lock(rtp_session->ice_mutex);

	/* Re-check ice_params under lock — may have been freed during teardown */
	if (!ice->ice_params) {
		switch_mutex_unlock(rtp_session->ice_mutex);
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
					"Trickle ICE: ice_params gone after lock (mid=%s idx=%d comp=%d)\n",
					mid ? mid : "(null)", mline_index, cand->component_id);
		return SWITCH_STATUS_FALSE;
	}

	/* RFC 8838: ignore late trickled candidates after explicit end-of-candidates. */
	if (ice->remote_eoc_received) {
		switch_mutex_unlock(rtp_session->ice_mutex);
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
					"Trickle ICE: ignoring late remote candidate after end-of-candidates (mid=%s idx=%d, comp=%d)",
					mid ? mid : "(null)", mline_index, cand->component_id);
		return SWITCH_STATUS_SUCCESS;
	}

	{
		uint32_t existing = ice->ice_params->cand_idx[ice->proto];
		uint32_t i;
		uint32_t j;

		for (i = 0; i < existing; i++) {
			const char *e_addr = ice->ice_params->cands[i][ice->proto].con_addr;
			switch_port_t e_port = ice->ice_params->cands[i][ice->proto].con_port;
			const char *e_found = ice->ice_params->cands[i][ice->proto].foundation;
			const char *e_type  = ice->ice_params->cands[i][ice->proto].cand_type;
			/* match on foundation +addr +port + type if available */
			if (cand->foundation[0] && e_found && e_type && cand->cand_type[0] && e_addr) {
				if (!strcasecmp(e_found, cand->foundation) &&
					!strcasecmp(e_type, cand->cand_type) &&
					!strcasecmp(e_addr, cand->ip) &&
					e_port == (switch_port_t)cand->port) {
					switch_mutex_unlock(rtp_session->ice_mutex);
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
						"Trickle ICE: dropping duplicate (foundation=%s type=%s %s:%d) mid=%s comp=%d\n",
						cand->foundation, cand->cand_type, cand->ip, cand->port, mid ? mid : "(null)", cand->component_id);
					return SWITCH_STATUS_SUCCESS;
				}
			}

			if (e_addr && !strcasecmp(e_addr, cand->ip) && e_port == (switch_port_t)cand->port) {
				switch_mutex_unlock(rtp_session->ice_mutex);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
							"Trickle ICE: dropping duplicate remote candidate %s:%d (mid=%s idx=%d comp=%d)",
							cand->ip, cand->port, mid ? mid : "(null)", mline_index, cand->component_id);
				return SWITCH_STATUS_SUCCESS;
			}

			if (cand->priority <= ice->ice_params->cands[i][ice->proto].priority) {
				insert_at = i + 1;
			}
		}

		/* Bounds check before shift — prevent writing past cands[MAX_CAND-1] */
		if (existing >= MAX_CAND) {
			switch_mutex_unlock(rtp_session->ice_mutex);
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING,
				"Trickle ICE: dropping candidate capacity full (%d/%d) (mid=%s comp=%d)\n",
				existing, MAX_CAND, mid ? mid : "(null)", cand->component_id);
			return SWITCH_STATUS_SUCCESS;
		}

		if (existing > insert_at) {
			for (j = existing; j > insert_at; j--) {
				ice->ice_params->cands[j][ice->proto] = ice->ice_params->cands[j-1][ice->proto];
			}

			if (ice->ice_params->chosen[ice->proto] >= (int)insert_at) {
				ice->ice_params->chosen[ice->proto]++;
			}

			if (ice->mid_call_nominated_idx >= (int)insert_at) {
				ice->mid_call_nominated_idx++;
			}

			if (ice->controlling_failover_idx >= (int)insert_at) {
				ice->controlling_failover_idx++;
			}

			if (ice->inbound_media_idx >= (int)insert_at) {
				ice->inbound_media_idx++;
			}

			if (ice->prflx_bootstrap_idx >= (int)insert_at) {
				ice->prflx_bootstrap_idx++;
			}
		}
	}

	idx = insert_at;

	ice->ice_params->cand_idx[ice->proto]++;
	ice->ice_params->cands[idx][ice->proto].con_addr = switch_core_strdup(rtp_session->pool, cand->ip);
	ice->ice_params->cands[idx][ice->proto].con_port = (switch_port_t)cand->port;
	ice->ice_params->cands[idx][ice->proto].component_id = cand->component_id;
	ice->ice_params->cands[idx][ice->proto].ready = 0;
	ice->ice_params->cands[idx][ice->proto].priority = cand->priority;

	if (cand->foundation[0]) {
		ice->ice_params->cands[idx][ice->proto].foundation = switch_core_strdup(rtp_session->pool, cand->foundation);
	}
	
	if (cand->cand_type[0]) {
		ice->ice_params->cands[idx][ice->proto].cand_type = switch_core_strdup(rtp_session->pool, cand->cand_type);
	}
	
	if (cand->transport[0]) {
		ice->ice_params->cands[idx][ice->proto].transport = switch_core_strdup(rtp_session->pool, cand->transport);
	}
	
	if (cand->rel_addr[0]) {
		ice->ice_params->cands[idx][ice->proto].raddr = switch_core_strdup(rtp_session->pool, cand->rel_addr);
	}
	
	if (cand->rel_port) {
		ice->ice_params->cands[idx][ice->proto].rport = (switch_port_t)cand->rel_port;
	}
	ice->pending_trickle_candidates++;

	switch_mutex_unlock(rtp_session->ice_mutex);

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO,
					"Trickle ICE: appended remote candidate (mid=%s idx=%d) %s %s:%d prio %lu (component %d)\n",
					mid ? mid : "(null)", mline_index,
					cand->transport, cand->ip, cand->port,
					(unsigned long)cand->priority, cand->component_id);

		return SWITCH_STATUS_SUCCESS;
#else
	(void)rtp_session; (void)cand; (void)mline_index; (void)mid;
	return SWITCH_STATUS_FALSE;
#endif
}


static switch_status_t switch_rtp_internal_end_of_candidates(switch_rtp_t *rtp_session, int mline_index, const char *mid)
{
#ifdef SWITCH_HAVE_ICE
	if (!rtp_session) {
		return SWITCH_STATUS_FALSE;
	}

	switch_mutex_lock(rtp_session->ice_mutex);

	/* Mark that the remote finished listing candidates. */
	if (rtp_session->ice.ice_params) {
		rtp_session->ice.rready = 1;  /* RTP */
		rtp_session->ice.remote_eoc_received = 1;
	}

	if (!rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX] && rtp_session->rtcp_ice.ice_params) {
		rtp_session->rtcp_ice.rready = 1; /* RTCP */
		rtp_session->rtcp_ice.remote_eoc_received = 1;
	}

	switch_mutex_unlock(rtp_session->ice_mutex);

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_INFO, 
			 "Trickle ICE: end-of-candidates (mid=%s idx=%d)\n", mid ? mid : "(null)", mline_index);
	return SWITCH_STATUS_SUCCESS;
#else
	(void)rtp_session; (void)mline_index; (void)mid;
	return SWITCH_STATUS_FALSE;
 #endif
}


SWITCH_DECLARE(switch_status_t) switch_rtp_add_trickle_remote_candidate(switch_rtp_t *rtp_session, int mline_index, const char *mid, const char *cand_line)
{
	switch_rtp_ice_cand_t cand;
	switch_status_t status;

	if (!rtp_session || !cand_line) return SWITCH_STATUS_FALSE;
	memset(&cand, 0, sizeof(cand));
	status = parse_cand_line(cand_line, &cand);
	if (status != SWITCH_STATUS_SUCCESS) return SWITCH_STATUS_FALSE;

	if (rtp_session->flags[SWITCH_RTP_FLAG_RTCP_MUX] && cand.component_id != 1) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
			"Trickle ICE: dropping component %d candidate due to RTCP-MUX (mid=%s)\n", cand.component_id, mid ? mid : "(null)"); 
		return SWITCH_STATUS_SUCCESS;
	}

#ifdef SWITCH_HAVE_ICE
	status = switch_rtp_internal_add_remote_candidate(rtp_session, &cand, mline_index, mid);
	return status;
#else
	(void)mline_index; (void)mid;
	return SWITCH_STATUS_FALSE;
#endif
}

SWITCH_DECLARE(switch_status_t) switch_rtp_trickle_end_of_candidates(switch_rtp_t *rtp_session, int mline_index, const char *mid)
{
#ifdef SWITCH_HAVE_ICE
	/* Inform ICE agent no more candidates will arrive for this m-line */
	return switch_rtp_internal_end_of_candidates(rtp_session, mline_index, mid);
#else
	(void)rtp_session; (void)mline_index; (void)mid;
	return SWITCH_STATUS_FALSE;
#endif
}

/* Utility: parse "a=candidate:..." into a struct. */
static switch_status_t get_token(const char *s, int idx, char *out, int outsz)
{
    /* tokens are space-separated after the prefix; idx starting at 0 for foundation */
    const char *p;
    int i, n, len;
    p = s;
    n = 0;
    len = 0;
    for (i = 0; s[i]; ++i) {
        if (s[i] == ' ') {
            if (len > 0) {
                if (n == idx) {
                    int cplen = len < outsz - 1 ? len : outsz - 1;
                    memcpy(out, p, (size_t)cplen);
                    out[cplen] = '\0';
                    return SWITCH_STATUS_SUCCESS;
                }
                n++;
            }
            len = 0;
            p = s + i + 1;
        } else {
            if (len == 0) p = s + i;
            len++;
        }
    }
    if (len > 0 && n == idx) {
        int cplen2 = len < outsz - 1 ? len : outsz - 1;
        memcpy(out, p, (size_t)cplen2);
        out[cplen2] = '\0';
        return SWITCH_STATUS_SUCCESS;
    }
    return SWITCH_STATUS_FALSE;
}

static switch_status_t parse_cand_line(const char *line, switch_rtp_ice_cand_t *out)
{
    /* Accept both "a=candidate:" and raw "candidate:" */
	
   const char *s;
     char tok[128];
    long prio;
    int port;
    int ok;

    if (!line || !out) return SWITCH_STATUS_FALSE;
    s = line;
    if (!strncmp(line, "a=candidate:", 12)) s = line + 12;
    else if (!strncmp(line, "candidate:", 10)) s = line + 10;

    memset(out, 0, sizeof(*out));

    ok = (get_token(s, 0, out->foundation, (int)sizeof(out->foundation)) == SWITCH_STATUS_SUCCESS);
    if (!ok) return SWITCH_STATUS_FALSE;
    if (get_token(s, 1, tok, sizeof(tok)) != SWITCH_STATUS_SUCCESS) return SWITCH_STATUS_FALSE;
    out->component_id = atoi(tok);
    if (get_token(s, 2, out->transport, (int)sizeof(out->transport)) != SWITCH_STATUS_SUCCESS) return SWITCH_STATUS_FALSE;
    if (get_token(s, 3, tok, sizeof(tok)) != SWITCH_STATUS_SUCCESS) return SWITCH_STATUS_FALSE;
    prio = strtol(tok, NULL, 10);
    out->priority = (unsigned long)prio;
    if (get_token(s, 4, out->ip, (int)sizeof(out->ip)) != SWITCH_STATUS_SUCCESS) return SWITCH_STATUS_FALSE;
    if (get_token(s, 5, tok, sizeof(tok)) != SWITCH_STATUS_SUCCESS) return SWITCH_STATUS_FALSE;
    port = atoi(tok);
    out->port = port;

    /* Scan the rest for typ/ raddr/ rport */
    {
        const char *typ = strstr(s, " typ ");
        const char *raddr = strstr(s, " raddr ");
        const char *rport = strstr(s, " rport ");
        if (typ) {
            typ += 5;
            get_token(typ, 0, out->cand_type, (int)sizeof(out->cand_type));
        }
        if (raddr) {
            raddr += 7;
            get_token(raddr, 0, out->rel_addr, (int)sizeof(out->rel_addr));
        }
        if (rport) {
            rport += 7;
            if (get_token(rport, 0, tok, sizeof(tok)) == SWITCH_STATUS_SUCCESS) {
                out->rel_port = atoi(tok);
            }
        }
    }
    return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_trickle_is_registered(switch_rtp_t *rtp_session)
{
	if (!rtp_session) {
		return SWITCH_FALSE;
	}
	return rtp_session->trickle.cb ? SWITCH_TRUE : SWITCH_FALSE;
}

SWITCH_DECLARE(void) switch_rtp_trickle_emit_local_candidate(switch_rtp_t *rtp_session, const switch_rtp_ice_cand_t *cand, const char *mid, int mline_index, int end_of_candidates)
{
	switch_ice_candidate_cb_t cb;
	void *ud;

	if (!rtp_session) return;
	cb = rtp_session->trickle.cb;
	ud = rtp_session->trickle.user_data;
	if (!cb) return;

	if (cand && trickle_eoc_is_sealed(rtp_session, mid ? mid : "", mline_index)) {
		return;
	}

	if (!cand && end_of_candidates) {
		/* Check if EOC is already sealed to avoid duplicate EOC emissions */
		if (trickle_eoc_is_sealed(rtp_session, mid ? mid : "", mline_index)) {
			return;
		}
		cb(ud, mid, mline_index, NULL, 1);
		trickle_eoc_seal(rtp_session, mid ? mid : "", mline_index);
		return;
	}

	if (cand) {
		cb(ud, mid, mline_index, cand, end_of_candidates ? 1 : 0);
		if (end_of_candidates) {
			trickle_eoc_seal(rtp_session, mid ? mid : "", mline_index);
		}
	}
}

SWITCH_DECLARE(switch_status_t) switch_rtp_extmap_register(switch_rtp_t *rtp_session, uint8_t id, const char *uri)
{
#ifdef SWITCH_HAVE_RTP
	if (!rtp_session || !uri || !*uri) return SWITCH_STATUS_FALSE;
	/* store in a tiny fixed map (ids 1..14 commonly used) */
	if (id == 0) return SWITCH_STATUS_FALSE;
	if (id < 16) {
		rtp_session->extmap_uri[id] = switch_core_strdup(rtp_session->pool, uri);
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG,
		                  "RTP extmap registered id=%u uri=%s\n", id, uri);
		return SWITCH_STATUS_SUCCESS;
	}
	return SWITCH_STATUS_FALSE;
#else
	(void)rtp_session; (void)id; (void)uri;
	return SWITCH_STATUS_FALSE;
#endif
}

SWITCH_DECLARE(void) switch_rtp_dtls_init_once(switch_rtp_t *rtp_session)
{
#if defined(SWITCH_HAVE_RTP) && defined(SWITCH_HAVE_DTLS)
	if (!rtp_session) return;
	/* Use the existing RTP session mutex (opaque to outside) to guard init. */
	switch_mutex_lock(rtp_session->flag_mutex);
	if (!rtp_session->flags[SWITCH_RTP_FLAG_DTLS_OK]) {
	/* Underlying DTLS init (implementation already present in RTP). */
	if (switch_rtp_dtls_init(rtp_session) == SWITCH_STATUS_SUCCESS) {
			rtp_session->flags[SWITCH_RTP_FLAG_DTLS_OK] = 1;
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_DEBUG, "DTLS initialized\n");
		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "DTLS init failed (will retry once later)\n");
		}
	}
	switch_mutex_unlock(rtp_session->flag_mutex);
#else
	(void)rtp_session;
#endif
}

SWITCH_DECLARE(void) switch_rtp_mark_ice_connectivity_failed(switch_rtp_t *rtp_session, const char *reason)
{
#ifdef SWITCH_HAVE_ICE
	switch_event_t *event = NULL;
	if (!rtp_session) return;
	rtp_session->flags[SWITCH_RTP_FLAG_ICE_FAILED] = 1;
	switch_event_create_subclass(&event, SWITCH_EVENT_CUSTOM, "rtp::ice-check-failed");
	if (event) {
		switch_channel_t *channel = switch_core_session_get_channel(rtp_session->session);
		if (channel) switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Unique-ID", switch_channel_get_uuid(channel));
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Reason", reason ? reason : "checks_failed");
		switch_event_fire(&event);
	}
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session->session), SWITCH_LOG_WARNING, "ICE connectivity checks failed: %s\n", reason ? reason : "n/a");
#else
	(void)rtp_session; (void)reason;
#endif
}

SWITCH_DECLARE(uint32_t) switch_rtp_get_poll_timeout_ms(switch_rtp_t *r)
{
	if (!r) return 0;
#if defined(HAVE_POLL_TIMEOUT_FIELD)
	return r->poll_timeout;
#else
	return 5000;
#endif
}

SWITCH_DECLARE(uint32_t) switch_rtp_get_ms_per_packet(switch_rtp_t *r)
{
	return r ? r->ms_per_packet : 0;
}

SWITCH_DECLARE(uint32_t) switch_rtp_get_us_per_packet(switch_rtp_t *r)
{
	if (!r) return 0;
	if (r->ms_per_packet) {
		return r->ms_per_packet * 1000;
	}
#if defined(HAVE_SAMPLES_PER_INTERVAL) && defined(HAVE_SAMPLES_PER_SECOND)
	if (r->samples_per_interval && r->samples_per_second) {
		return (1000000U * r->samples_per_interval) / r->samples_per_second;
	}
#endif
	return 0;
}

SWITCH_DECLARE(switch_bool_t) switch_rtp_using_timer(switch_rtp_t *r)
{
	return (r && r->timer.timer_interface) ? SWITCH_TRUE : SWITCH_FALSE;
}

SWITCH_DECLARE(void) switch_rtp_prepare_trickle_ice(switch_rtp_t *rtp_session,  ice_proto_t proto, ice_t *ice_params)
{
	switch_rtp_ice_t *ice;
	if (!rtp_session || !ice_params) return;

	switch_mutex_lock(rtp_session->ice_mutex);
	if (proto == IPR_RTP) {
		ice = &rtp_session->ice;
	} else {
		ice = &rtp_session->rtcp_ice;
	}

	if (ice->ice_params != ice_params) {
		ice->pending_trickle_candidates = 0;
	}
	ice->proto = proto;
	ice->ice_params = ice_params;
	ice->remote_eoc_received = 0;
	switch_mutex_unlock(rtp_session->ice_mutex);
}


SWITCH_DECLARE(int) switch_rtp_merge_remote_ice_candidates_into_engine(switch_rtp_t *rtp, switch_core_session_t *session, ice_t *ice_in)
{
	switch_rtp_ice_t *ices[2] = { NULL, NULL };
	const int comp_id_for_ice[2] = { 1, 2 };
	int added = 0;
	int i, cid;

	if (!rtp || !session || !ice_in) {
		return 0;
	}

	if (!rtp->pool) {
		return 0;
	}

	switch_mutex_lock(rtp->ice_mutex);

	ices[0] = rtp->ice.ice_params      ? &rtp->ice      : NULL;
	ices[1] = rtp->rtcp_ice.ice_params ? &rtp->rtcp_ice : NULL;

	if (!ices[0] && !ices[1]) {
		switch_mutex_unlock(rtp->ice_mutex);
		return 0;
	}

	for (i = 0; i < 2; ++i) {
		switch_rtp_ice_t *ice = ices[i];
		int comp_id = comp_id_for_ice[i];
		uint32_t n, ii;

		if (!ice || !ice->ice_params) continue;

		cid = (ice->proto >= 0 && ice->proto <= 1) ? ice->proto : 0;
		n = (uint32_t)ice->ice_params->cand_idx[cid];

		for (ii = 0; ii < n; ++ii) {
			const char *found = ice->ice_params->cands[ii][cid].foundation;
			const char *addr  = ice->ice_params->cands[ii][cid].con_addr;
			switch_port_t port = ice->ice_params->cands[ii][cid].con_port;
			uint32_t prio      = ice->ice_params->cands[ii][cid].priority;
			const char *ctype  = ice->ice_params->cands[ii][cid].cand_type;
			const char *transport = ice->ice_params->cands[ii][cid].transport;
			const char *raddr  = ice->ice_params->cands[ii][cid].raddr;
			switch_port_t rport = ice->ice_params->cands[ii][cid].rport;
			int engine_cid = comp_id - 1;
			int j, idx;
			icand_t *dst, *e;

			if (engine_cid < 0 || engine_cid > 1) continue;

			/* Dedup: skip if already in engine list */
			for (j = 0; j < ice_in->cand_idx[engine_cid]; ++j) {
				e = &ice_in->cands[j][engine_cid];
				if (e->component_id == comp_id &&
				    e->con_addr && addr && !strcmp(e->con_addr, addr) &&
				    e->con_port == port) {
					goto next_merge_cand;
				}
			}

			idx = ice_in->cand_idx[engine_cid];
			if (idx >= MAX_CAND) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
					"Trickle ICE merge: capacity full (%d/%d), dropping %s:%d comp=%d\n",
					idx, MAX_CAND, addr ? addr : "?", (int)port, comp_id);
				goto next_merge_cand;
			}

			dst = &ice_in->cands[idx][engine_cid];
			dst->foundation   = found ? switch_core_session_strdup(session, found) : NULL;
			dst->component_id = comp_id;
			dst->transport    = transport ? switch_core_session_strdup(session, transport) : NULL;
			dst->priority     = prio;
			dst->con_addr     = addr ? switch_core_session_strdup(session, addr) : NULL;
			dst->con_port     = port;
			dst->cand_type    = ctype ? switch_core_session_strdup(session, ctype) : NULL;
			dst->raddr        = raddr ? switch_core_session_strdup(session, raddr) : NULL;
			dst->rport        = rport;
			dst->ready        = 1;

			ice_in->cand_idx[engine_cid] = idx + 1;
			added++;

		next_merge_cand:
			;
		}

		if (ice->ice_params == ice_in) {
			added += ice->pending_trickle_candidates;
			ice->pending_trickle_candidates = 0;
		}
	}

	switch_mutex_unlock(rtp->ice_mutex);

	return added;
}

SWITCH_DECLARE(void) switch_rtp_invalidate_remote_ice_candidates(switch_rtp_t *rtp, ice_t *ice_params)
{
	if (!rtp || !ice_params) {
		return;
	}

	switch_mutex_lock(rtp->ice_mutex);
	if (rtp->ice.ice_params == ice_params) {
		rtp->ice.pending_trickle_candidates = 0;
	}
	if (rtp->rtcp_ice.ice_params == ice_params) {
		rtp->rtcp_ice.pending_trickle_candidates = 0;
	}
	memset(ice_params, 0, sizeof(*ice_params));
	switch_mutex_unlock(rtp->ice_mutex);
}
static inline switch_channel_t *cand_get_channel(const switch_rtp_t *rtp_session)
{
	switch_channel_t *ch;
	
	if (!rtp_session || !rtp_session->session) return NULL;
	ch = switch_core_session_get_channel(rtp_session->session);
	return ch;
}

static inline switch_bool_t cand_channel_bool(const switch_rtp_t *rtp_session, const char *var, switch_bool_t dflt)
{
	switch_channel_t *ch;
	const char *v;
	
	ch = cand_get_channel(rtp_session);
	if (!ch) return dflt;
	v = switch_channel_get_variable(ch, var);
	return v ? (switch_true(v) ? SWITCH_TRUE : SWITCH_FALSE) : dflt;
}

static inline int addr_family_guess(const char *ip)
{
	const char *p;

	if (!ip || !*ip) return AF_UNSPEC;
	for (p = ip; *p; ++p) {
		if (*p == ':') return AF_INET6;
		if (*p == '.') return AF_INET;
	}
	return AF_UNSPEC;
}

static inline switch_bool_t ipv4_is_unspecified(const char *ip) { return !strcmp(ip, "0.0.0.0") ? SWITCH_TRUE : SWITCH_FALSE; }
static inline switch_bool_t ipv4_is_loopback(const char *ip)   { return !strncmp(ip, "127.", 4) ? SWITCH_TRUE : SWITCH_FALSE; }
static inline switch_bool_t ipv4_is_linklocal(const char *ip)  { return !strncmp(ip, "169.254.", 8) ? SWITCH_TRUE : SWITCH_FALSE; }
static inline switch_bool_t ipv4_is_multicast(const char *ip)
{
	int o1 = 0;
	const char *p;
	
	if (!ip || !*ip) return SWITCH_FALSE;
	for (p = ip; *p && *p != '.'; ++p) {
		if (*p < '0' || *p > '9') return SWITCH_FALSE;
		o1 = o1*10 + (*p - '0');
		if (o1 > 255) return SWITCH_FALSE;
	}
	return (o1 >= 224 && o1 <= 239) ? SWITCH_TRUE : SWITCH_FALSE;
}

static inline switch_bool_t ipv6_eq(const char *ip, const char *lit)
{
	return (ip && lit && !strcasecmp(ip, lit)) ? SWITCH_TRUE : SWITCH_FALSE;
}
static inline switch_bool_t ipv6_has_prefix(const char *ip, const char *prefix)
{
	size_t n = strlen(prefix);

	if (!ip || !prefix) return SWITCH_FALSE;

	return strncasecmp(ip, prefix, n) == 0 ? SWITCH_TRUE : SWITCH_FALSE;
}
static inline switch_bool_t ipv6_is_unspecified(const char *ip) { return ipv6_eq(ip, "::"); }
static inline switch_bool_t ipv6_is_loopback(const char *ip)    { return ipv6_eq(ip, "::1"); }
static inline switch_bool_t ipv6_is_linklocal(const char *ip)   { return ipv6_has_prefix(ip, "fe80:") || ipv6_has_prefix(ip, "FE80:"); } /* fe80::/10 */
static inline switch_bool_t ipv6_is_multicast(const char *ip)   { return ipv6_has_prefix(ip, "ff")   || ipv6_has_prefix(ip, "FF"); }     /* ff00::/8  */
static inline switch_bool_t ipv6_is_ula(const char *ip)         { return ipv6_has_prefix(ip, "fc")   || ipv6_has_prefix(ip, "fd") ||
                                                                          ipv6_has_prefix(ip, "FC")   || ipv6_has_prefix(ip, "FD"); }   /* fc00::/7  */

static switch_bool_t ice_remote_ip_is_acceptable(const switch_rtp_t *rtp_session, const char *ip, const char *transport, int *out_family)
{
	int fam = addr_family_guess(ip);

	switch_bool_t allow_v6 = cand_channel_bool(rtp_session, "rtp_allow_ipv6", SWITCH_TRUE);
	switch_bool_t reject_ula = cand_channel_bool(rtp_session, "rtp_reject_unique_local_v6", SWITCH_FALSE);

	if (out_family) *out_family = fam;

	if (fam == AF_UNSPEC) {
		return SWITCH_FALSE;
	}

	if (fam == AF_INET) {
		if (ipv4_is_unspecified(ip) || ipv4_is_loopback(ip) ||
		    ipv4_is_linklocal(ip)   || ipv4_is_multicast(ip)) {
			return SWITCH_FALSE;
		}
		return SWITCH_TRUE;
	}

	if (fam == AF_INET6) {
		if (!allow_v6) {
			return SWITCH_FALSE;
		}
		if (ipv6_is_unspecified(ip) || ipv6_is_loopback(ip) ||
		    ipv6_is_linklocal(ip)   || ipv6_is_multicast(ip)) {
			return SWITCH_FALSE;
		}
		if (reject_ula && ipv6_is_ula(ip)) {
			return SWITCH_FALSE;
		}
		return SWITCH_TRUE;
	}

	return SWITCH_FALSE;
}

static inline switch_log_level_t ice_dbg_level(const switch_rtp_t *rtp_session)
{
	switch_channel_t *ch;
	const char *v;

	ch = (rtp_session && rtp_session->session) ? switch_core_session_get_channel(rtp_session->session) : NULL;
	v = ch ? switch_channel_get_variable(ch, "rtp_ice_debug") : NULL;

	return switch_true(v) ? SWITCH_LOG_INFO : SWITCH_LOG_DEBUG;
}

static void ice_log_cand(const switch_rtp_t *rtp_session,
                         const char *action, const char *reason,
                         const char *mid, int mline_index,
                         int component_id, const char *transport,
                         const char *ip, int port,
                         const char *extra_fmt, ...)
{
	char extra[256] = {0};
	switch_log_level_t lvl;

	if (extra_fmt && *extra_fmt) {
			va_list ap; va_start(ap, extra_fmt);
		vsnprintf(extra, sizeof(extra), extra_fmt, ap);
		va_end(ap);
	}
	lvl = ice_dbg_level(rtp_session);
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session ? rtp_session->session : NULL), lvl,
	                  "Trickle ICE: %s%s mid=%s idx=%d comp=%d %s %s:%d%s%s\n",
	                  action, reason ? " (" : "",
	                  mid ? mid : "(null)", mline_index, component_id, transport ? transport : "-", ip ? ip : "-", port, reason ? ") " : "", reason ? reason : extra);
	if (!reason && extra[0]) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(rtp_session ? rtp_session->session : NULL), lvl,
		                  "  %s\n", extra);
	}
}

/* For Emacs:
 * Local Variables:
 * mode:c
 * indent-tabs-mode:t
 * tab-width:4
 * c-basic-offset:4
 * End:
 * For VIM:
 * vim:set softtabstop=4 shiftwidth=4 tabstop=4 noet:
 */
