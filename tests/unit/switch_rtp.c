
#define SWITCH_RTP_TEST_HOOKS
#include <switch.h>
#include <signal.h>
#include <stdlib.h>
#include <test/switch_test.h>
#include <private/switch_rtp_pvt.h>
#include <unistd.h>
#include "../../libs/srtp/include/srtp.h"

#pragma weak srtp_create
#pragma weak srtp_unprotect
#pragma weak srtp_dealloc
#pragma weak srtp_crypto_policy_set_rtp_default

#ifndef MSG_CONFIRM
#define MSG_CONFIRM 0
#endif

static const char *rx_host = "127.0.0.1";
static switch_port_t rx_port = 1234;
static const char *tx_host = "127.0.0.1";
static switch_port_t tx_port = 54320;
static switch_memory_pool_t *pool = NULL;
static switch_rtp_t *rtp_session = NULL;
static switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID] = {0};
const char *err = NULL;
static const switch_payload_t TEST_PT = 8;
#define TEST_MID_EXT_ID 10
#define SOURCE_MID_EXT_ID 4
#define TEST_MID_TOGGLE_TIMEOUT_SEC 15
switch_rtp_packet_t rtp_packet;
switch_frame_flag_t *frame_flags;
switch_io_flag_t io_flags;
switch_payload_t read_pt;
int send_rtcp_test_success = 0;

static switch_memory_pool_t *media_pool = NULL;
static switch_rtp_t *media_rtp = NULL;
static switch_core_session_t *media_session = NULL;
static switch_pollfd_t *media_poll = NULL;
static payload_map_t media_map, *media_maps = &media_map;
static switch_port_t media_port;
static int media_fd = -1, media_fork_fd = -1, media_foreign_fd = -1;
static int media_learn_fd[2] = { -1, -1 };
static int media_ms_ptime = 0; /* create with SWITCH_RTP_FLAG_USE_MILLISECONDS_PER_PACKET and a 20 ms ptime */
static srtp_t media_srtp_tx = NULL; /* test-side SRTP sender; freed by media_cleanup */

static void media_cleanup(void)
{
	if (media_session) switch_core_session_set_fork_read_frame(media_session, NULL);
	if (media_srtp_tx) {
		srtp_dealloc(media_srtp_tx);
		media_srtp_tx = NULL;
	}
	if (media_rtp) {
		switch_rtp_fork_deactivate(media_rtp, FORK_DIRECTION_RX);
		switch_rtp_destroy(&media_rtp);
		media_rtp = NULL;
	}
	media_port = 0;
	if (media_fd >= 0) close(media_fd);
	if (media_fork_fd >= 0) close(media_fork_fd);
	if (media_foreign_fd >= 0) close(media_foreign_fd);
	media_fd = media_fork_fd = media_foreign_fd = -1;
	if (media_learn_fd[0] >= 0) close(media_learn_fd[0]);
	if (media_learn_fd[1] >= 0) close(media_learn_fd[1]);
	media_learn_fd[0] = media_learn_fd[1] = -1;
	media_ms_ptime = 0;
	media_poll = NULL;
	if (media_pool) switch_core_destroy_memory_pool(&media_pool);
	if (media_session) {
		switch_channel_hangup(switch_core_session_get_channel(media_session), SWITCH_CAUSE_NORMAL_CLEARING);
		switch_core_session_rwunlock(media_session);
		media_session = NULL;
	}
}

static switch_bool_t send_udp_packet(int fd, switch_port_t port, const uint8_t *packet, size_t packet_len)
{
	struct sockaddr_in addr;
	ssize_t sent;

	if (fd < 0 || !port || !packet || !packet_len) return SWITCH_FALSE;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = htons(port);
	sent = sendto(fd, packet, packet_len, 0, (const struct sockaddr *)&addr, sizeof(addr));
	return sent == (ssize_t)packet_len ? SWITCH_TRUE : SWITCH_FALSE;
}

static switch_bool_t recv_rtp_packet(int fd, uint8_t *packet, size_t packet_size, size_t *packet_len, int timeout_ms)
{
	fd_set read_fds;
	struct timeval timeout;
	ssize_t bytes;
	int ready;

	if (fd < 0 || !packet || !packet_size || !packet_len || timeout_ms < 0) return SWITCH_FALSE;
	FD_ZERO(&read_fds);
	FD_SET(fd, &read_fds);
	timeout.tv_sec = timeout_ms / 1000;
	timeout.tv_usec = (timeout_ms % 1000) * 1000;
	ready = select(fd + 1, &read_fds, NULL, NULL, &timeout);
	if (ready != 1) return SWITCH_FALSE;

	bytes = recvfrom(fd, packet, packet_size, 0, NULL, NULL);
	if (bytes < SWITCH_RTP_HEADER_LEN) return SWITCH_FALSE;
	*packet_len = (size_t)bytes;
	return SWITCH_TRUE;
}

static void media_fork_packet(uint8_t *packet, uint16_t seq)
{
	uint32_t ts = htonl(16000 + (uint32_t)seq * 160);
	uint16_t net_seq = htons(seq);
	uint32_t ssrc = htonl(0x11223344);

	memset(packet, seq & 0xff, 172);
	packet[0] = 0x80;
	packet[1] = 0;
	memcpy(packet + 2, &net_seq, sizeof(net_seq));
	memcpy(packet + 4, &ts, sizeof(ts));
	memcpy(packet + 8, &ssrc, sizeof(ssrc));
}

static int make_udp_sink(switch_port_t *port)
{
	struct sockaddr_in addr;
	socklen_t addr_len = sizeof(addr);
	int fd;

	if (!port) return -1;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return -1;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
		getsockname(fd, (struct sockaddr *)&addr, &addr_len) < 0) {
		close(fd);
		return -1;
	}

	*port = ntohs(addr.sin_port);
	return fd;
}

static switch_bool_t media_open(int timed)
{
	switch_rtp_flag_t test_flags[SWITCH_RTP_FLAG_INVALID] = {0};
	switch_port_t peer_port;
	const char *error = NULL;

	if (switch_core_new_memory_pool(&media_pool) != SWITCH_STATUS_SUCCESS) return SWITCH_FALSE;
	if (media_session) switch_core_memory_pool_set_data(media_pool, "__session", media_session);
	media_fd = make_udp_sink(&peer_port);
	if (media_fd < 0 || !(media_port = switch_rtp_request_port(rx_host))) return SWITCH_FALSE;
	test_flags[SWITCH_RTP_FLAG_USE_TIMER] = timed;
	test_flags[SWITCH_RTP_FLAG_USE_MILLISECONDS_PER_PACKET] = media_ms_ptime;
	media_rtp = switch_rtp_new(rx_host, media_port, tx_host, peer_port, 0, 160, media_ms_ptime ? 20 : 20000,
		test_flags, timed ? "soft" : NULL, &error, media_pool);
	if (!media_rtp) return SWITCH_FALSE;
	switch_rtp_clear_flag(media_rtp, SWITCH_RTP_FLAG_PAUSE);
	switch_rtp_clear_flag(media_rtp, SWITCH_RTP_FLAG_FLUSH);
	memset(&media_map, 0, sizeof(media_map));
	media_map.allocated = media_map.negotiated = 1;
	return switch_rtp_set_payload_map(media_rtp, &media_maps) == SWITCH_STATUS_SUCCESS &&
		switch_socket_create_pollfd(&media_poll, switch_rtp_get_rtp_socket(media_rtp), SWITCH_POLLIN,
			NULL, media_pool) == SWITCH_STATUS_SUCCESS;
}

static switch_bool_t media_ready(void)
{
	int ready = 0;

	/* Wait for queued input without retrying the RTP operation under test. */
	return switch_poll(media_poll, 1, &ready, 1000000) == SWITCH_STATUS_SUCCESS;
}

static switch_status_t media_read(switch_frame_t *frame, switch_io_flag_t io_flags)
{
	memset(frame, 0, sizeof(*frame));
	return switch_rtp_zerocopy_read_frame(media_rtp, frame, io_flags);
}

static void media_wait_for_clock(switch_time_t since)
{
	int i;

	/* switch_micro_time_now() follows the core runtime's tick; wait until it has moved past
	 * since, so an unchanged timestamp means nothing stamped it. */
	for (i = 0; i < 200 && switch_micro_time_now() <= since + 1000; i++) switch_sleep(5000);
}

static const unsigned char srtp_test_mki_id = 0x01;

typedef struct {
	switch_secure_settings_t ssec;
	switch_crypto_key_material_t key_material;
	srtp_master_key_t master_key;
	srtp_master_key_t *master_keys[1];
	switch_bool_t mki;
} srtp_test_peer_t;

/* Give media_rtp an inbound SRTP key (optionally as an MKI key) and build the peer's sending
 * context (media_srtp_tx, freed by media_cleanup) from the same key. */
static switch_bool_t srtp_test_peer_init(srtp_test_peer_t *peer, switch_bool_t mki)
{
	srtp_policy_t policy;
	int i;

	memset(peer, 0, sizeof(*peer));
	peer->mki = mki;
	peer->ssec.crypto_type = AES_CM_128_HMAC_SHA1_80;
	for (i = 0; i < 30; i++) {
		peer->ssec.remote_raw_key[i] = (unsigned char)(i * 11 + 3);
	}
	if (mki) {
		memcpy(peer->key_material.raw_key, peer->ssec.remote_raw_key, 30);
		peer->key_material.mki_id = srtp_test_mki_id;
		peer->key_material.mki_size = 1;
		peer->ssec.remote_key_material_next = &peer->key_material;
		peer->ssec.remote_key_material_n = 1;
	}
	if (switch_rtp_add_crypto_key(media_rtp, SWITCH_RTP_CRYPTO_RECV, 1, &peer->ssec) != SWITCH_STATUS_SUCCESS) return SWITCH_FALSE;
	if (!switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_SECURE_RECV)) return SWITCH_FALSE;
	if (!!switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_SECURE_RECV_MKI) != !!mki) return SWITCH_FALSE;

	memset(&policy, 0, sizeof(policy));
	srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtp);
	srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtcp);
	policy.ssrc.type = ssrc_any_outbound;
	policy.window_size = 1024;
	if (mki) {
		peer->master_key.key = peer->ssec.remote_raw_key;
		peer->master_key.mki_id = (unsigned char *)&srtp_test_mki_id;
		peer->master_key.mki_size = 1;
		peer->master_keys[0] = &peer->master_key;
		policy.keys = peer->master_keys;
		policy.num_master_keys = 1;
	} else {
		policy.key = peer->ssec.remote_raw_key;
	}
	if (media_srtp_tx) return SWITCH_FALSE;
	return srtp_create(&media_srtp_tx, &policy) == srtp_err_status_ok ? SWITCH_TRUE : SWITCH_FALSE;
}

/* One 160-byte PCMU packet with sequence number seq, protected by the peer; returns its length,
 * or 0. corrupt flips a bit of the authentication tag. */
static int srtp_test_rtp(srtp_test_peer_t *peer, uint16_t seq, switch_bool_t corrupt, uint8_t *buf)
{
	int len = 172;

	media_fork_packet(buf, seq);
	if ((peer->mki ? srtp_protect_mki(media_srtp_tx, buf, &len, 1, 0) : srtp_protect(media_srtp_tx, buf, &len)) != srtp_err_status_ok) return 0;
	if (corrupt) buf[len - 1] ^= 0x01;
	return len;
}

/* A 32-byte receiver report, protected as SRTCP by the peer; returns its length, or 0. */
static int srtp_test_rtcp(srtp_test_peer_t *peer, uint8_t *buf)
{
	const uint8_t rr[32] = { 0x81, 201, 0, 7, 0x12, 0x34, 0x56, 0x78 };
	int len = sizeof(rr);

	memcpy(buf, rr, sizeof(rr));
	if ((peer->mki ? srtp_protect_rtcp_mki(media_srtp_tx, buf, &len, 1, 0) : srtp_protect_rtcp(media_srtp_tx, buf, &len)) != srtp_err_status_ok) return 0;
	return len;
}

static uint32_t media_srtp_errors(void)
{
	uint32_t errors = UINT32_MAX;

	switch_rtp_pvt_get_srtp_recv_errors(media_rtp, &errors);
	return errors;
}

static switch_rtp_pvt_inject_dos_state_t dos_state(switch_rtp_pvt_inject_dos_category_t category)
{
	switch_rtp_pvt_inject_dos_state_t state;

	memset(&state, 0, sizeof(state));
	switch_rtp_pvt_get_inject_dos_state(media_rtp, category, &state);
	return state;
}

/* Send count copies of a datagram from the foreign socket and read them all; returns the
 * number the receive path rejected, or -1. */
static int dos_send_foreign(const uint8_t *datagram, size_t len, int count)
{
	switch_rtp_pvt_receive_result_t result;
	int sent = 0, rejected = 0;

	while (sent < count) {
		int batch = count - sent > 50 ? 50 : count - sent, i;

		for (i = 0; i < batch; i++) {
			if (!send_udp_packet(media_foreign_fd, media_port, datagram, len)) return -1;
		}
		sent += batch;
		if (!media_ready() || switch_rtp_pvt_receive_once(media_rtp, 200, &result) != SWITCH_STATUS_SUCCESS) return -1;
		rejected += (int)result.rejected;
	}

	return rejected;
}

static switch_bool_t dos_open(switch_bool_t mux)
{
	switch_port_t foreign_port;

	if (!media_open(0)) return SWITCH_FALSE;
	switch_rtp_set_max_missed_packets(media_rtp, 100000);
	if (mux) {
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_RTCP_MUX);
		if (switch_rtp_activate_rtcp(media_rtp, -1, media_port, SWITCH_TRUE) != SWITCH_STATUS_SUCCESS) return SWITCH_FALSE;
	}
	if (switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ)) return SWITCH_FALSE;
	media_foreign_fd = make_udp_sink(&foreign_port);
	return media_foreign_fd >= 0;
}

/* Learning-source tracking: a media session whose channel carries the opt-in threshold. */
static switch_bool_t learn_open(const char *threshold)
{
	switch_call_cause_t cause;

	if (switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
			NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_FALSE;
	}
	if (threshold) {
		switch_channel_set_variable(switch_core_session_get_channel(media_session),
			"rtp_packet_not_advertised_reject_threshold", threshold);
	}
	return dos_open(SWITCH_FALSE);
}

/* Sets (or with NULL clears) a learning setting and reads the settings again. */
static switch_bool_t learn_reconfigure(const char *name, const char *value, switch_bool_t table_fails)
{
	switch_channel_set_variable(switch_core_session_get_channel(media_session), name, value);
	return switch_rtp_pvt_auto_adj_reconfigure(media_rtp, table_fails) == SWITCH_STATUS_SUCCESS;
}

static const char *learn_host(char *buf, size_t len, uint32_t i)
{
	switch_snprintf(buf, len, "198.%u.%u.%u", 18 + ((i >> 16) & 1), (i >> 8) & 0xff, i & 0xff);
	return buf;
}

static switch_rtp_pvt_auto_adj_state_t learn_state(void)
{
	switch_rtp_pvt_auto_adj_state_t state;

	memset(&state, 0, sizeof(state));
	switch_rtp_pvt_get_auto_adj_state(media_rtp, &state);
	return state;
}

/* One learning-path datagram from host at now; 1 rejected, 0 admitted, -1 on error. */
static int learn_check(const char *host, switch_time_t now)
{
	switch_bool_t reject = SWITCH_FALSE;

	if (switch_rtp_pvt_auto_adj_check_at(media_rtp, host, now, &reject) != SWITCH_STATUS_SUCCESS) return -1;
	return reject ? 1 : 0;
}

/* Tracks new sources at now until the table is full; returns how many distinct hosts that took,
 * hosts numbered from first. */
static uint32_t learn_fill(uint32_t first, switch_time_t now)
{
	char host[32];
	uint32_t i;

	for (i = first; i < first + 4096 && learn_state().tracked < learn_state().capacity; i++) {
		if (learn_check(learn_host(host, sizeof(host), i), now) < 0) break;
	}
	return i - first;
}

static int make_udp_socket_at(const char *ip)
{
	struct sockaddr_in addr;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	if (fd < 0) return -1;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = inet_addr(ip);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* Sends count RTP packets from fd and reads them; returns how many were rejected, or -1. */
static int learn_send(int fd, int count, uint16_t *seq)
{
	switch_rtp_pvt_receive_result_t result;
	uint8_t packet[172];
	int i;

	for (i = 0; i < count; i++) {
		media_fork_packet(packet, (*seq)++);
		if (!send_udp_packet(fd, media_port, packet, sizeof(packet))) return -1;
	}
	if (!media_ready() || switch_rtp_pvt_receive_once(media_rtp, 200, &result) != SWITCH_STATUS_SUCCESS) return -1;
	return (int)result.rejected;
}

/* Adjustment order: one datagram from fd, then blocking reads through rtp_common_read until the
 * socket is empty (a read can return comfort noise before it reads the socket). Fails when the
 * datagram was not sent, never arrived, no read ran or a read failed. */
static switch_bool_t adj_send_read(int fd, const uint8_t *datagram, size_t len)
{
	switch_frame_t frame;
	int ready = 0, i;

	if (!send_udp_packet(fd, media_port, datagram, len)) return SWITCH_FALSE;
	if (!media_ready()) return SWITCH_FALSE;
	for (i = 0; i < 8 && switch_poll(media_poll, 1, &ready, 0) == SWITCH_STATUS_SUCCESS; i++) {
		switch_status_t status = media_read(&frame, SWITCH_IO_FLAG_NONE);

		/* Audio, comfort noise, proxy and UDPTL frames read as success; a break is the break test. */
		if (status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_BREAK) return SWITCH_FALSE;
	}
	return i > 0 && i < 8 ? SWITCH_TRUE : SWITCH_FALSE;
}

/* An RTP packet for the adjustment tests; mark sets the marker bit, pt the payload type.
 * Timestamps advance two frames per packet, so none matches comfort noise a read generated
 * (the read drops a packet whose timestamp it already filled). */
static void adj_rtp_packet(uint8_t *packet, uint16_t *seq, switch_payload_t pt, switch_bool_t mark)
{
	uint32_t ts = htonl(16000 + (uint32_t)*seq * 320);

	media_fork_packet(packet, (*seq)++);
	memcpy(packet + 4, &ts, sizeof(ts));
	packet[1] = (uint8_t)((mark ? 0x80 : 0) | (pt & 0x7f));
}

/* Sends count RTP packets from fd, one datagram and its reads at a time; false if any failed. */
static switch_bool_t adj_send_rtp(int fd, int count, uint16_t *seq, switch_payload_t pt, switch_bool_t mark)
{
	uint8_t packet[172];
	int i;

	for (i = 0; i < count; i++) {
		adj_rtp_packet(packet, seq, pt, mark);
		if (!adj_send_read(fd, packet, sizeof(packet))) return SWITCH_FALSE;
	}
	return SWITCH_TRUE;
}

/* The first reads of a session return comfort noise; read a few packets from the remote first,
 * so each later datagram goes through the learning step on its own read. */
static switch_bool_t adj_open_window(uint16_t *seq)
{
	if (!adj_send_rtp(media_fd, 3, seq, 0, SWITCH_FALSE)) return SWITCH_FALSE;
	switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ);
	return SWITCH_TRUE;
}

/* Sends count UDPTL-sized datagrams (not RTP: version 0) from fd, one at a time. */
static switch_bool_t adj_send_udptl(int fd, int count)
{
	uint8_t udptl[40];
	int i;

	memset(udptl, 0, sizeof(udptl));
	udptl[0] = 0x06;
	for (i = 0; i < count; i++) {
		udptl[1] = (uint8_t)i;
		if (!adj_send_read(fd, udptl, sizeof(udptl))) return SWITCH_FALSE;
	}
	return SWITCH_TRUE;
}

static switch_bool_t adj_target_is(const char *host)
{
	return !strcmp(switch_rtp_get_eff_remote_host(media_rtp), host) ? SWITCH_TRUE : SWITCH_FALSE;
}

static const uint8_t dos_unknown[] = { 0x7f, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t dos_rtcp[] = { 0x81, 201, 0, 7, 0x12, 0x34, 0x56, 0x78, 0, 0, 0, 0, 0, 0, 0, 0,
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t dos_dtls[] = { 0x16, 0xfe, 0xfd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0 };
static const uint8_t dos_stun[] = { 0x00, 0x01, 0, 0, 0x21, 0x12, 0xa4, 0x42, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };

static switch_bool_t recv_rtp_pt_ts(int fd, switch_payload_t pt, uint32_t *ts, uint8_t *m, int timeout_ms)
{
	fd_set read_fds;
	struct timeval timeout;
	uint8_t packet[SWITCH_RTP_MAX_PACKET_LEN];
	ssize_t bytes;

	if (fd < 0 || !ts || timeout_ms < 0) return SWITCH_FALSE;

	FD_ZERO(&read_fds);
	FD_SET(fd, &read_fds);
	timeout.tv_sec = timeout_ms / 1000;
	timeout.tv_usec = (timeout_ms % 1000) * 1000;
	if (select(fd + 1, &read_fds, NULL, NULL, &timeout) != 1) return SWITCH_FALSE;

	bytes = recvfrom(fd, packet, sizeof(packet), 0, NULL, NULL);
	if (bytes < SWITCH_RTP_HEADER_LEN) return SWITCH_FALSE;
	if ((packet[1] & 0x7f) != pt) return recv_rtp_pt_ts(fd, pt, ts, m, timeout_ms);

	*ts = ((uint32_t)packet[4] << 24) | ((uint32_t)packet[5] << 16) | ((uint32_t)packet[6] << 8) | packet[7];
	if (m) *m = packet[1] >> 7;
	return SWITCH_TRUE;
}

static switch_bool_t recv_rtp_ts(int fd, uint32_t *ts, uint8_t *m, int timeout_ms)
{
	return recv_rtp_pt_ts(fd, TEST_PT, ts, m, timeout_ms);
}

static switch_bool_t raw_write_event_ts(switch_rtp_t *raw_rtp, int sink_fd, uint32_t src_ts, uint32_t *out_ts)
{
	switch_rtp_packet_t packet;
	switch_frame_t frame = { 0 };

	memset(&packet, 0, sizeof(packet));
	packet.header.version = 2;
	packet.header.pt = 101;
	packet.header.ts = htonl(src_ts);
	packet.header.ssrc = htonl(0x11223344);
	packet.body[0] = 1;
	packet.body[1] = 10;

	frame.packet = &packet;
	frame.packetlen = SWITCH_RTP_HEADER_LEN + 4;
	frame.data = packet.body;
	frame.datalen = 4;
	frame.payload = 101;
	frame.timestamp = src_ts;
	frame.flags = SFF_RAW_RTP | SFF_EXTERNAL | SFF_RFC2833;

	if (switch_rtp_write_frame(raw_rtp, &frame) <= 0) return SWITCH_FALSE;

	return recv_rtp_pt_ts(sink_fd, 101, out_ts, NULL, 1000);
}

static switch_bool_t raw_write_srtp_ts(switch_rtp_t *raw_rtp, int sink_fd, srtp_t srtp_rx, uint32_t src_ts, uint32_t *out_ts, uint16_t *out_seq)
{
	switch_rtp_packet_t packet;
	switch_frame_t frame = { 0 };
	uint8_t buf[SWITCH_RTP_MAX_PACKET_LEN];
	struct timeval timeout = { 1, 0 };
	fd_set read_fds;
	ssize_t bytes;
	int len;

	memset(&packet, 0, sizeof(packet));
	packet.header.version = 2;
	packet.header.pt = TEST_PT;
	packet.header.ts = htonl(src_ts);
	packet.header.ssrc = htonl(0x11223344);
	packet.body[0] = (char)0xaa;

	frame.packet = &packet;
	frame.packetlen = SWITCH_RTP_HEADER_LEN + 1;
	frame.data = packet.body;
	frame.datalen = 1;
	frame.payload = TEST_PT;
	frame.timestamp = src_ts;
	frame.flags = SFF_RAW_RTP | SFF_EXTERNAL;

	if (switch_rtp_write_frame(raw_rtp, &frame) <= 0) return SWITCH_FALSE;

	FD_ZERO(&read_fds);
	FD_SET(sink_fd, &read_fds);
	if (select(sink_fd + 1, &read_fds, NULL, NULL, &timeout) != 1) return SWITCH_FALSE;
	bytes = recvfrom(sink_fd, buf, sizeof(buf), 0, NULL, NULL);
	if (bytes < SWITCH_RTP_HEADER_LEN) return SWITCH_FALSE;

	len = (int) bytes;
	if (srtp_unprotect(srtp_rx, buf, &len) != srtp_err_status_ok) return SWITCH_FALSE;

	*out_seq = (uint16_t)(((uint16_t)buf[2] << 8) | buf[3]);
	*out_ts = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) | ((uint32_t)buf[6] << 8) | buf[7];
	return SWITCH_TRUE;
}

static switch_rtp_t *new_raw_write_rtp(switch_memory_pool_t *test_pool, switch_port_t sink_port, switch_bool_t rebase);

static switch_bool_t run_srtp_rebase_case(const char **why)
{
	switch_memory_pool_t *test_pool = NULL;
	switch_core_session_t *session = NULL;
	switch_call_cause_t cause;
	switch_rtp_t *raw_rtp = NULL;
	switch_port_t sink_port = 0;
	switch_secure_settings_t ssec;
	srtp_policy_t policy;
	srtp_t srtp_rx = NULL;
	switch_time_t sent_at;
	uint32_t out = 0, step;
	uint16_t seq = 0, prev_seq = 0;
	int sink_fd = -1, i;
	switch_bool_t ok = SWITCH_FALSE;

	*why = "setup";
	if (switch_ivr_originate(NULL, &session, &cause, "null/+15553334444", 2, NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) != SWITCH_STATUS_SUCCESS || !session) goto end;
	if (switch_core_new_memory_pool(&test_pool) != SWITCH_STATUS_SUCCESS) goto end;
	switch_core_memory_pool_set_data(test_pool, "__session", session);
	if ((sink_fd = make_udp_sink(&sink_port)) < 0) goto end;
	if (!(raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_TRUE))) goto end;

	memset(&ssec, 0, sizeof(ssec));
	ssec.crypto_type = AES_CM_128_HMAC_SHA1_80;
	for (i = 0; i < 30; i++) {
		ssec.local_raw_key[i] = (unsigned char)(i * 7 + 1);
	}
	*why = "send key";
	if (switch_rtp_add_crypto_key(raw_rtp, SWITCH_RTP_CRYPTO_SEND, 1, &ssec) != SWITCH_STATUS_SUCCESS) goto end;

	memset(&policy, 0, sizeof(policy));
	srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtp);
	srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtcp);
	policy.ssrc.type = ssrc_any_inbound;
	policy.key = ssec.local_raw_key;
	policy.window_size = 1024;
	*why = "receive context";
	if (srtp_create(&srtp_rx, &policy) != srtp_err_status_ok) goto end;

	*why = "first packet";
	if (!raw_write_srtp_ts(raw_rtp, sink_fd, srtp_rx, 1000, &out, &prev_seq) || out != 1000) goto end;
	*why = "inconsistent jump not corrected once";
	if (!raw_write_srtp_ts(raw_rtp, sink_fd, srtp_rx, 1000 + 48000, &out, &seq) || out != 1320 || seq != (uint16_t)(prev_seq + 1)) goto end;
	prev_seq = seq;
	*why = "source spacing after the correction";
	if (!raw_write_srtp_ts(raw_rtp, sink_fd, srtp_rx, 1000 + 48000 + 2560, &out, &seq) || out != 3880 || seq != (uint16_t)(prev_seq + 1)) goto end;
	prev_seq = seq;
	sent_at = switch_time_ref();

	switch_yield(2500000);
	step = (uint32_t) ((switch_time_ref() - sent_at) * 16000 / 1000000);
	*why = "real pause not kept";
	if (step <= 32000) goto end;
	if (!raw_write_srtp_ts(raw_rtp, sink_fd, srtp_rx, 1000 + 48000 + 2560 + step, &out, &seq) || out != 3880 + step || seq != (uint16_t)(prev_seq + 1)) goto end;

	ok = SWITCH_TRUE;
	*why = NULL;

 end:
	if (srtp_rx) srtp_dealloc(srtp_rx);
	if (raw_rtp) switch_rtp_destroy(&raw_rtp);
	if (sink_fd >= 0) close(sink_fd);
	if (test_pool) switch_core_destroy_memory_pool(&test_pool);
	if (session) {
		switch_channel_hangup(switch_core_session_get_channel(session), SWITCH_CAUSE_NORMAL_CLEARING);
		switch_core_session_rwunlock(session);
	}
	return ok;
}

static switch_bool_t payload_write_ts(switch_rtp_t *raw_rtp, int sink_fd, uint32_t src_ts, uint32_t *out_ts)
{
	uint8_t data = 0xaa;
	switch_frame_t frame = { 0 };

	frame.data = &data;
	frame.datalen = 1;
	frame.payload = TEST_PT;
	frame.timestamp = src_ts;

	if (switch_rtp_write_frame(raw_rtp, &frame) <= 0) return SWITCH_FALSE;

	return recv_rtp_ts(sink_fd, out_ts, NULL, 1000);
}

static switch_rtp_t *new_raw_write_rtp(switch_memory_pool_t *test_pool, switch_port_t sink_port, switch_bool_t rebase)
{
	switch_rtp_flag_t raw_flags[SWITCH_RTP_FLAG_INVALID] = { 0 };
	const char *raw_err = NULL;
	switch_port_t local_port = switch_rtp_request_port(rx_host);
	switch_rtp_t *raw_rtp;

	if (!local_port) return NULL;

	raw_flags[SWITCH_RTP_FLAG_RAW_WRITE] = 1;
	if (rebase) {
		raw_flags[SWITCH_RTP_FLAG_REBASE_TS_ON_JUMP] = 1;
	}
	raw_rtp = switch_rtp_new(rx_host, local_port, tx_host, sink_port, TEST_PT, 320, 20 * 1000,
		raw_flags, "soft", &raw_err, test_pool);
	if (raw_rtp) {
		switch_rtp_clear_flag(raw_rtp, SWITCH_RTP_FLAG_PAUSE);
	}

	return raw_rtp;
}

static switch_bool_t raw_write_ts(switch_rtp_t *raw_rtp, int sink_fd, uint32_t src_ts, uint32_t *out_ts)
{
	switch_rtp_packet_t packet;
	switch_frame_t frame = { 0 };

	memset(&packet, 0, sizeof(packet));
	packet.header.version = 2;
	packet.header.pt = TEST_PT;
	packet.header.ts = htonl(src_ts);
	packet.header.ssrc = htonl(0x11223344);
	packet.body[0] = (char)0xaa;

	frame.packet = &packet;
	frame.packetlen = SWITCH_RTP_HEADER_LEN + 1;
	frame.data = packet.body;
	frame.datalen = 1;
	frame.payload = TEST_PT;
	frame.timestamp = src_ts;
	frame.flags = SFF_RAW_RTP | SFF_EXTERNAL;

	if (switch_rtp_write_frame(raw_rtp, &frame) <= 0) return SWITCH_FALSE;

	return recv_rtp_ts(sink_fd, out_ts, NULL, 1000);
}

static switch_bool_t recv_rtp_hdr(int fd, switch_payload_t pt, uint32_t *ts, uint16_t *seq, uint8_t *m, int timeout_ms)
{
	fd_set read_fds;
	struct timeval timeout;
	uint8_t packet[SWITCH_RTP_MAX_PACKET_LEN];
	ssize_t bytes;

	FD_ZERO(&read_fds);
	FD_SET(fd, &read_fds);
	timeout.tv_sec = timeout_ms / 1000;
	timeout.tv_usec = (timeout_ms % 1000) * 1000;
	if (select(fd + 1, &read_fds, NULL, NULL, &timeout) != 1) return SWITCH_FALSE;

	bytes = recvfrom(fd, packet, sizeof(packet), 0, NULL, NULL);
	if (bytes < SWITCH_RTP_HEADER_LEN) return SWITCH_FALSE;
	if ((packet[1] & 0x7f) != pt) return recv_rtp_hdr(fd, pt, ts, seq, m, timeout_ms);

	*m = (packet[1] & 0x80) ? 1 : 0;
	*seq = (uint16_t)(((uint16_t)packet[2] << 8) | packet[3]);
	*ts = ((uint32_t)packet[4] << 24) | ((uint32_t)packet[5] << 16) | ((uint32_t)packet[6] << 8) | packet[7];
	return SWITCH_TRUE;
}

static switch_bool_t payload_write_hdr(switch_rtp_t *raw_rtp, int sink_fd, uint32_t src_ts, switch_bool_t event,
									   uint32_t *out_ts, uint16_t *out_seq, uint8_t *out_m)
{
	uint8_t data[4] = { 0xaa, 0, 0, 0 };
	switch_frame_t frame = { 0 };

	if (event) {
		data[0] = 1;
		data[1] = 10;
	}
	frame.data = data;
	frame.datalen = event ? 4 : 1;
	frame.payload = TEST_PT;
	frame.timestamp = src_ts;
	if (event) {
		frame.flags = SFF_RFC2833;
	}

	if (switch_rtp_write_frame(raw_rtp, &frame) <= 0) return SWITCH_FALSE;

	return recv_rtp_hdr(sink_fd, event ? 101 : TEST_PT, out_ts, out_seq, out_m, 1000);
}

static switch_bool_t run_generated_after_rebase_case(const char **why)
{
	switch_memory_pool_t *test_pool = NULL;
	switch_rtp_t *raw_rtp = NULL;
	switch_port_t sink_port = 0;
	uint32_t out = 0, prev;
	int sink_fd = -1;
	switch_bool_t ok = SWITCH_FALSE;

	*why = "setup";
	if (switch_core_new_memory_pool(&test_pool) != SWITCH_STATUS_SUCCESS) goto end;
	if ((sink_fd = make_udp_sink(&sink_port)) < 0) goto end;
	if (!(raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_TRUE))) goto end;

	*why = "first packet";
	if (!payload_write_ts(raw_rtp, sink_fd, 1000, &out) || out != 1000) goto end;
	*why = "jump not rebased";
	if (!payload_write_ts(raw_rtp, sink_fd, 1000 + 48000, &out) || out != 1320) goto end;
	prev = out;
	/* generated frame (no timestamp) right after the rebased jump */
	*why = "generated frame not sent after the last ts";
	if (!payload_write_ts(raw_rtp, sink_fd, 0, &out) || (int32_t) (out - prev) <= 0) goto end;
	prev = out;
	*why = "forwarded frame not after the generated one";
	if (!payload_write_ts(raw_rtp, sink_fd, 1000 + 48000 + 320, &out) || (int32_t) (out - prev) <= 0) goto end;

	ok = SWITCH_TRUE;
	*why = NULL;

 end:
	if (raw_rtp) switch_rtp_destroy(&raw_rtp);
	if (sink_fd >= 0) close(sink_fd);
	if (test_pool) switch_core_destroy_memory_pool(&test_pool);
	return ok;
}

static switch_bool_t run_mapped_zero_case(int which, const char **why)
{
	static const uint32_t jump_in[] = { 0xfffffec0, 100000, 100320, 100640 };
	static const uint32_t jump_out[] = { 0xfffffec0, 0, 320, 640 };
	static const uint32_t cross_in[] = { 0xfffffd80, 100000, 100320, 100640, 100960 };
	static const uint32_t cross_out[] = { 0xfffffd80, 0xfffffec0, 0, 320, 640 };
	static const uint32_t off_in[] = { 0xfffffec0, 100000, 100320 };
	const uint32_t *in = NULL, *expect = NULL;
	switch_memory_pool_t *test_pool = NULL;
	switch_rtp_t *raw_rtp = NULL;
	switch_port_t sink_port = 0;
	uint32_t out = 0;
	uint16_t seq = 0, prev_seq = 0;
	uint8_t m = 0;
	int sink_fd = -1, n = 0, i;
	switch_bool_t ok = SWITCH_FALSE;

	*why = "setup";
	if (switch_core_new_memory_pool(&test_pool) != SWITCH_STATUS_SUCCESS) goto end;
	if ((sink_fd = make_udp_sink(&sink_port)) < 0) goto end;
	if (!(raw_rtp = new_raw_write_rtp(test_pool, sink_port, which == 3 ? SWITCH_FALSE : SWITCH_TRUE))) goto end;
	switch_rtp_set_telephony_event(raw_rtp, 101);

	switch (which) {
	case 0:
		*why = "jump mapped to zero";
		in = jump_in;
		expect = jump_out;
		n = 4;
		break;
	case 1:
	case 2:
		*why = which == 1 ? "existing offset crossing zero" : "event mapped to zero";
		in = cross_in;
		expect = cross_out;
		n = which == 1 ? 5 : 2;
		break;
	case 3:
		*why = "rebase off";
		in = off_in;
		expect = off_in;
		n = 3;
		break;
	case 4:
		*why = "absent timestamp";
		in = cross_in;
		expect = cross_out;
		n = 2;
		break;
	}

	for (i = 0; i < n; i++) {
		if (!payload_write_hdr(raw_rtp, sink_fd, in[i], SWITCH_FALSE, &out, &seq, &m)) goto end;
		if (out != expect[i]) goto end;
		if (i && seq != (uint16_t)(prev_seq + 1)) goto end;
		if (which == 1 && i == 2 && m) goto end;
		prev_seq = seq;
	}

	if (which == 2) {
		for (i = 0; i < 3; i++) {
			if (!payload_write_hdr(raw_rtp, sink_fd, 100320, SWITCH_TRUE, &out, &seq, &m)) goto end;
			if (out != 0 || seq != (uint16_t)(prev_seq + 1)) goto end;
			prev_seq = seq;
		}
		if (!payload_write_hdr(raw_rtp, sink_fd, 100640, SWITCH_FALSE, &out, &seq, &m)) goto end;
		if (out != 320 || seq != (uint16_t)(prev_seq + 1)) goto end;
		prev_seq = seq;
		if (!payload_write_hdr(raw_rtp, sink_fd, 100960, SWITCH_FALSE, &out, &seq, &m)) goto end;
		if (out != 640 || seq != (uint16_t)(prev_seq + 1)) goto end;
	}

	if (which == 4) {
		if (!payload_write_hdr(raw_rtp, sink_fd, 0, SWITCH_FALSE, &out, &seq, &m)) goto end;
		/* no timestamp: a generated frame, on the forwarded clock after the last ts sent */
		if ((int32_t) (out - 0xfffffec0) <= 0 || (out - 0xfffffec0) % 320 || seq != (uint16_t)(prev_seq + 1)) goto end;
	}

	ok = SWITCH_TRUE;
	*why = NULL;

 end:
	if (raw_rtp) switch_rtp_destroy(&raw_rtp);
	if (sink_fd >= 0) close(sink_fd);
	if (test_pool) switch_core_destroy_memory_pool(&test_pool);
	return ok;
}

/* write 20 ms audio frames on a RAW_WRITE session (timestamp 0: generated locally), collect the sent ts and M;
 * delay_ms: optional pause before each frame */
static switch_bool_t write_raw_audio_ts(const uint32_t *in, const int *delay_ms, int n, uint32_t *out, uint8_t *m)
{
	switch_memory_pool_t *test_pool = NULL;
	switch_rtp_t *raw_rtp = NULL;
	switch_rtp_flag_t raw_flags[SWITCH_RTP_FLAG_INVALID] = { 0 };
	const char *raw_err = NULL;
	switch_port_t local_port, sink_port = 0;
	switch_frame_t frame = { 0 };
	uint8_t payload[160];
	switch_bool_t ok = SWITCH_TRUE;
	int sink_fd, i;

	if (switch_core_new_memory_pool(&test_pool) != SWITCH_STATUS_SUCCESS) return SWITCH_FALSE;
	sink_fd = make_udp_sink(&sink_port);
	local_port = switch_rtp_request_port(rx_host);
	/* default for audio legs unless rtp_rewrite_timestamps is set */
	raw_flags[SWITCH_RTP_FLAG_RAW_WRITE] = 1;
	if (sink_fd < 0 || !local_port ||
		!(raw_rtp = switch_rtp_new(rx_host, local_port, tx_host, sink_port, TEST_PT, 160, 20 * 1000, raw_flags, "soft", &raw_err, test_pool))) {
		ok = SWITCH_FALSE;
		goto end;
	}
	switch_rtp_clear_flag(raw_rtp, SWITCH_RTP_FLAG_PAUSE);
	memset(payload, 0xd5, sizeof(payload));

	for (i = 0; ok && i < n; i++) {
		if (delay_ms && delay_ms[i]) {
			switch_yield(delay_ms[i] * 1000);
		}
		memset(&frame, 0, sizeof(frame));
		frame.data = payload;
		frame.datalen = sizeof(payload);
		frame.samples = 160;
		frame.payload = TEST_PT;
		frame.timestamp = in[i];
		ok = switch_rtp_write_frame(raw_rtp, &frame) > 0 && recv_rtp_ts(sink_fd, &out[i], &m[i], 1000);
	}

end:
	if (raw_rtp) switch_rtp_destroy(&raw_rtp);
	if (sink_fd >= 0) close(sink_fd);
	switch_core_destroy_memory_pool(&test_pool);
	return ok;
}


/* Closes the session's socket if the reader has not finished within two seconds, so a read that
 * never returns fails its test instead of hanging the suite. */
typedef struct {
	switch_rtp_t *rtp;
	volatile int done;
	volatile int fired;
} read_watchdog_t;

static void *SWITCH_THREAD_FUNC read_watchdog(switch_thread_t *thread, void *obj)
{
	read_watchdog_t *w = obj;
	switch_time_t deadline = switch_time_now() + 2000000;

	while (!w->done && switch_time_now() < deadline) switch_yield(5000);
	if (!w->done) {
		w->fired = 1;
		switch_rtp_kill_socket(w->rtp);
	}
	return NULL;
}

static void show_event(switch_event_t *event) {
	char *str;
	/*print the event*/
	switch_event_serialize_json(event, &str);
	if (str) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "%s\n", str);
		switch_safe_free(str);
	}
}

static void send_rtcp_event_handler(switch_event_t *event)
{
	const char *new_ev = switch_event_get_header(event, "Event-Name");

	if (new_ev && !strcmp(new_ev, "SEND_RTCP_MESSAGE")) {
		send_rtcp_test_success = 1;
	}

	show_event(event);
}

static switch_timer_interface_t arrival_timer_interface;
static switch_timer_interface_t *arrival_original_interface;
static switch_bool_t arrival_sent, arrival_empty;

static switch_status_t media_arrival_next(switch_timer_t *timer)
{
	uint8_t packet[172];
	int ready = 0;

	arrival_empty = switch_poll(media_poll, 1, &ready, 0) == SWITCH_STATUS_TIMEOUT;
	media_fork_packet(packet, 2);
	arrival_sent = send_udp_packet(media_fd, media_port, packet, sizeof(packet)) && media_ready();
	return arrival_original_interface->timer_next(timer);
}

static switch_bool_t media_arrival_case(int mode, int rejects, switch_bool_t foreign)
{
	switch_call_cause_t cause;
	switch_port_t fork_port;
	switch_timer_t *timer;
	switch_frame_t frame;
	switch_status_t status;
	uint8_t packet[172], received[2048], processed[160];
	const uint8_t rejected[] = {0x80, 20, 0, 7, 0, 0, 0x7d, 0, 0x55, 0x66, 0x77, 0x88};
	const uint8_t foreign_audio[] = {0x80, 0, 0, 2, 0, 0, 0x7d, 0x40, 0x11, 0x22, 0x33, 0x44, 0x7e, 0x7e};
	const uint8_t foreign_unknown[] = {0x7f, 0, 0, 0, 0, 0, 0, 0};
	size_t received_len;
	switch_port_t foreign_port;
	int i, j;
	switch_bool_t ok = SWITCH_FALSE;

	if (switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
		NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) != SWITCH_STATUS_SUCCESS) goto done;
	switch_channel_set_variable(switch_core_session_get_channel(media_session), "read_codec", "PCMU");
	if (!media_open(1)) goto done;
	if (foreign && (media_foreign_fd = make_udp_sink(&foreign_port)) < 0) goto done;
	media_fork_fd = make_udp_sink(&fork_port);
	if (media_fork_fd < 0 || switch_rtp_fork_set(media_rtp, FORK_DIRECTION_RX, rx_host, fork_port,
		0x11223344, "start", "PCMU") != SWITCH_STATUS_SUCCESS ||
		switch_rtp_fork_activate(media_rtp, FORK_DIRECTION_RX) != SWITCH_STATUS_SUCCESS) goto done;
	if (mode == 1) switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_AUTOFLUSH);
	if (mode == 2) switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_STICKY_FLUSH);
	timer = switch_rtp_get_media_timer(media_rtp);
	if (!timer) goto done;
	arrival_original_interface = timer->timer_interface;
	arrival_timer_interface = *arrival_original_interface;
	arrival_timer_interface.timer_next = media_arrival_next;

	for (i = 1; i <= 4; i++) {
		if (i == 2) {
			for (j = 0; j < rejects; j++) {
				if (foreign) {
					/* Foreign-source datagrams, one of them shaped like the next audio packet. */
					if (!(j & 1) ? !send_udp_packet(media_foreign_fd, media_port, foreign_audio, sizeof(foreign_audio)) :
						!send_udp_packet(media_foreign_fd, media_port, foreign_unknown, sizeof(foreign_unknown))) goto done;
				} else if (!send_udp_packet(media_fd, media_port, rejected, sizeof(rejected))) goto done;
			}
			if (rejects && !media_ready()) goto done;
			arrival_sent = SWITCH_FALSE;
			/* Inject after any pre-read, before the original timer returns. */
			timer->timer_interface = &arrival_timer_interface;
		} else {
			media_fork_packet(packet, (uint16_t)i);
			if (!send_udp_packet(media_fd, media_port, packet, sizeof(packet)) || !media_ready()) goto done;
		}
		status = media_read(&frame, SWITCH_IO_FLAG_NONE);
		timer->timer_interface = arrival_original_interface;
		if (i == 2 && (!arrival_sent || (mode && !arrival_empty))) goto done;
		if (status != SWITCH_STATUS_SUCCESS || switch_test_flag(&frame, SFF_CNG)) goto done;
		media_fork_packet(packet, (uint16_t)i);
		if (frame.seq != i || frame.payload != 0 || frame.timestamp != 16000 + i * 160 ||
			frame.datalen != 160 || memcmp(frame.data, packet + 12, 160)) goto done;
		memcpy(processed, frame.data, sizeof(processed));
		processed[0] ^= 0x5a;
		frame.packet = NULL;
		frame.data = processed;
		frame.buflen = sizeof(processed);
		if (switch_core_session_set_fork_read_frame(media_session, &frame) != SWITCH_STATUS_SUCCESS) goto done;
		if (i > 1) {
			if (!recv_rtp_packet(media_fork_fd, received, sizeof(received), &received_len, 1000)) goto done;
			media_fork_packet(packet, (uint16_t)(i - 1));
			packet[12] ^= 0x5a;
			if (received_len != sizeof(packet) || memcmp(received, packet, sizeof(packet))) goto done;
		}
	}
	ok = SWITCH_TRUE;
 done:
	media_cleanup();
	return ok;
}

static void mid_toggle_timeout_handler(int signal_number)
{
	static const char message[] = "switch_rtp: MID toggle stress test timed out\n";

	(void)signal_number;
	(void)write(STDERR_FILENO, message, sizeof(message) - 1);
	_exit(EXIT_FAILURE);
}



static switch_bool_t recv_rtp_seq(int fd, uint16_t *seq, int timeout_ms)
{
	fd_set read_fds;
	struct timeval timeout;
	uint8_t packet[SWITCH_RTP_MAX_PACKET_LEN];
	ssize_t bytes;
	int ready;

	if (fd < 0 || !seq || timeout_ms < 0) return SWITCH_FALSE;

	FD_ZERO(&read_fds);
	FD_SET(fd, &read_fds);
	timeout.tv_sec = timeout_ms / 1000;
	timeout.tv_usec = (timeout_ms % 1000) * 1000;
	ready = select(fd + 1, &read_fds, NULL, NULL, &timeout);
	if (ready != 1) return SWITCH_FALSE;

	bytes = recvfrom(fd, packet, sizeof(packet), 0, NULL, NULL);
	if (bytes < SWITCH_RTP_HEADER_LEN) return SWITCH_FALSE;

	*seq = (uint16_t)(((uint16_t)packet[2] << 8) | packet[3]);
	return SWITCH_TRUE;
}


typedef struct received_mid_packet_s {
	switch_bool_t has_extension;
	switch_bool_t has_complete_mid;
	char mid[SWITCH_RTP_MID_MAX_LEN + 1];
	size_t mid_len;
	uint8_t payload;
} received_mid_packet_t;

static switch_bool_t recv_rtp_mid_packet(int fd, received_mid_packet_t *state, int timeout_ms)
{
	fd_set read_fds;
	struct timeval timeout;
	uint8_t packet[SWITCH_RTP_MAX_PACKET_LEN];
	size_t offset, ext_data_bytes, ext_offset;
	ssize_t bytes;
	int ready;

	if (fd < 0 || !state || timeout_ms < 0) return SWITCH_FALSE;
	memset(state, 0, sizeof(*state));

	FD_ZERO(&read_fds);
	FD_SET(fd, &read_fds);
	timeout.tv_sec = timeout_ms / 1000;
	timeout.tv_usec = (timeout_ms % 1000) * 1000;
	ready = select(fd + 1, &read_fds, NULL, NULL, &timeout);
	if (ready != 1) return SWITCH_FALSE;

	bytes = recvfrom(fd, packet, sizeof(packet), 0, NULL, NULL);
	if (bytes < SWITCH_RTP_HEADER_LEN) return SWITCH_FALSE;

	offset = SWITCH_RTP_HEADER_LEN + ((size_t)(packet[0] & 0x0f) * sizeof(uint32_t));
	if (offset > (size_t)bytes) return SWITCH_FALSE;
	state->has_extension = packet[0] & 0x10 ? SWITCH_TRUE : SWITCH_FALSE;
	if (state->has_extension) {
		if (offset + 4 > (size_t)bytes || packet[offset] != 0xbe || packet[offset + 1] != 0xde) return SWITCH_FALSE;
		ext_data_bytes = (size_t)(((uint16_t)packet[offset + 2] << 8) | packet[offset + 3]) * 4;
		offset += 4;
		if (offset + ext_data_bytes > (size_t)bytes) return SWITCH_FALSE;
		for (ext_offset = 0; ext_offset < ext_data_bytes;) {
			uint8_t element = packet[offset + ext_offset];
			uint8_t ext_id;
			size_t ext_len;

			if (!element) {
				ext_offset++;
				continue;
			}
			ext_id = (uint8_t)(element >> 4);
			if (ext_id == 15) break;
			ext_len = (size_t)(element & 0x0f) + 1;
			if (ext_offset + 1 + ext_len > ext_data_bytes) return SWITCH_FALSE;
			if (ext_id == TEST_MID_EXT_ID && ext_len <= SWITCH_RTP_MID_MAX_LEN) {
				memcpy(state->mid, packet + offset + ext_offset + 1, ext_len);
				state->mid_len = ext_len;
				state->has_complete_mid = SWITCH_TRUE;
			}
			ext_offset += 1 + ext_len;
		}
		offset += ext_data_bytes;
	}
	if (offset >= (size_t)bytes) return SWITCH_FALSE;
	state->payload = packet[offset];
	return SWITCH_TRUE;
}

static void prepare_mid_write_packet(switch_rtp_packet_t *packet, switch_bool_t malformed, uint32_t timestamp)
{
	switch_rtp_hdr_ext_t *ext;

	memset(packet, 0, sizeof(*packet));
	packet->header.version = 2;
	packet->header.pt = TEST_PT;
	packet->header.ts = htonl(timestamp);
	packet->header.ssrc = htonl(0x11223344);

	if (malformed) {
		packet->header.x = 1;
		ext = (switch_rtp_hdr_ext_t *)packet->body;
		ext->profile = htons(0xBEDE);
		ext->length = htons(16);
		packet->ext = ext;
		packet->ebody = packet->body;
		packet->body[4] = (char)(TEST_MID_EXT_ID << 4);
		packet->body[5] = '0';
		packet->body[8] = (char)0xaa;
	} else {
		packet->body[0] = (char)0xaa;
	}
}

static void prepare_peer_mid_write_packet(switch_rtp_packet_t *packet, uint32_t timestamp, uint8_t mid_ext_id)
{
	switch_rtp_hdr_ext_t *ext;

	memset(packet, 0, sizeof(*packet));
	packet->header.version = 2;
	packet->header.pt = TEST_PT;
	packet->header.ts = htonl(timestamp);
	packet->header.ssrc = htonl(0x11223344);
	packet->header.x = 1;
	ext = (switch_rtp_hdr_ext_t *)packet->body;
	ext->profile = htons(0xBEDE);
	ext->length = htons(1);
	packet->body[4] = (char)(mid_ext_id << 4);
	packet->body[5] = '1';
	packet->body[8] = (char)0xaa;
}

static void prepare_peer_audio_level_and_mid_write_packet(switch_rtp_packet_t *packet, uint32_t timestamp, uint8_t mid_ext_id)
{
	switch_rtp_hdr_ext_t *ext;

	memset(packet, 0, sizeof(*packet));
	packet->header.version = 2;
	packet->header.pt = TEST_PT;
	packet->header.ts = htonl(timestamp);
	packet->header.ssrc = htonl(0x11223344);
	packet->header.x = 1;
	ext = (switch_rtp_hdr_ext_t *)packet->body;
	ext->profile = htons(0xBEDE);
	ext->length = htons(2);
	packet->body[4] = 0x10;
	packet->body[5] = 0x55;
	packet->body[6] = (char)(mid_ext_id << 4);
	packet->body[7] = '1';
	packet->body[12] = (char)0xaa;
}

static void prepare_peer_audio_level_write_packet(switch_rtp_packet_t *packet, uint32_t timestamp)
{
	switch_rtp_hdr_ext_t *ext;

	memset(packet, 0, sizeof(*packet));
	packet->header.version = 2;
	packet->header.pt = TEST_PT;
	packet->header.ts = htonl(timestamp);
	packet->header.ssrc = htonl(0x11223344);
	packet->header.x = 1;
	ext = (switch_rtp_hdr_ext_t *)packet->body;
	ext->profile = htons(0xBEDE);
	ext->length = htons(1);
	packet->body[4] = 0;
	packet->body[5] = 0x10;
	packet->body[6] = 0x55;
	packet->body[8] = (char)0xaa;
}

typedef struct mid_toggle_context_s {
	switch_rtp_t *rtp_session;
	int iterations;
	volatile int failed;
} mid_toggle_context_t;

static void *SWITCH_THREAD_FUNC toggle_mid_state(switch_thread_t *thread, void *obj)
{
	mid_toggle_context_t *context = (mid_toggle_context_t *)obj;
	int i;

	(void)thread;
	for (i = 0; i < context->iterations; i++) {
		if (switch_rtp_configure_mid(context->rtp_session, 0, NULL, TEST_MID_EXT_ID) != SWITCH_STATUS_SUCCESS ||
			switch_rtp_test_set_received_mid(context->rtp_session, "video") != SWITCH_STATUS_SUCCESS) {
			context->failed = 1;
			break;
		}
		switch_yield(10);
		if (switch_rtp_configure_mid(context->rtp_session, TEST_MID_EXT_ID, "audio", TEST_MID_EXT_ID) != SWITCH_STATUS_SUCCESS) {
			context->failed = 1;
			break;
		}
		switch_yield(10);
		if (switch_rtp_disable_mid(context->rtp_session) != SWITCH_STATUS_SUCCESS) {
			context->failed = 1;
			break;
		}
		switch_yield(10);
	}

	return NULL;
}


/* Exercise both clocks through the shared transport, including generated audio
 * after video. Keep ownership here so a failed check still tears down the call. */
static switch_bool_t bundle_audio_write_state_case(const char **why, switch_bool_t rebase, switch_bool_t raw_video)
{
	switch_core_session_t *session = NULL;
	switch_memory_pool_t *test_pool = NULL;
	switch_rtp_t *shared_rtp = NULL;
	switch_rtp_write_state_t *video_state = NULL;
	switch_call_cause_t cause;
	switch_port_t sink_port;
	switch_frame_t video = { 0 };
	switch_rtp_packet_t video_packet = { 0 };
	uint8_t data = 0xaa;
	uint32_t audio_ts, report_ts, video_ts, first_video_ts = 0, count;
	switch_bool_t kept, ok = SWITCH_FALSE;
	int sink_fd = -1, i;

	*why = "session";
	if (switch_ivr_originate(NULL, &session, &cause, "null/+15553334444", 2,
		NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) != SWITCH_STATUS_SUCCESS) goto end;
	*why = "pool";
	if (switch_core_new_memory_pool(&test_pool) != SWITCH_STATUS_SUCCESS) goto end;
	switch_core_memory_pool_set_data(test_pool, "__session", session);
	*why = "sink";
	sink_fd = make_udp_sink(&sink_port);
	if (sink_fd < 0) goto end;
	*why = "shared RTP";
	shared_rtp = new_raw_write_rtp(test_pool, sink_port, rebase);
	if (!shared_rtp) goto end;
	switch_rtp_set_bundle_has_video(shared_rtp, SWITCH_TRUE);
	switch_rtp_set_bundle_audio_pt(shared_rtp, TEST_PT);
	if (switch_rtp_write_state_create(&video_state, test_pool) != SWITCH_STATUS_SUCCESS) goto end;

	for (i = 0; i < 3; i++) {
		*why = "audio timestamp and send report";
		if (!payload_write_ts(shared_rtp, sink_fd, rebase && i ? 1000000 + (i - 1) * 320 : 1000 + i * 320, &audio_ts) || audio_ts != 1000 + i * 320) goto end;
		count = switch_rtp_get_sent_frames(shared_rtp, &report_ts, &kept);
		if (count != (uint32_t)(i + 1) || report_ts != audio_ts || !kept) goto end;

		video.data = &data;
		video.datalen = video.buflen = 1;
		video.payload = 96;
		video.timestamp = 900000 + i * 3000;
		if (raw_video) {
			video_packet.header.version = 2;
			video_packet.header.pt = 96;
			video_packet.header.ts = htonl(video.timestamp);
			video_packet.header.ssrc = htonl(0x55667788);
			video_packet.body[0] = data;
			video.packet = &video_packet;
			video.packetlen = 13;
			video.data = video_packet.body;
			video.flags = SFF_RAW_RTP;
		}
		*why = "video write";
		if (switch_rtp_write_frame_ex_state(shared_rtp, &video, video_state,
			0x55667788, 0, NULL, SWITCH_TRUE, 96) <= 0) goto end;
		if (!recv_rtp_pt_ts(sink_fd, 96, &video_ts, NULL, 1000)) goto end;
		if (!i) first_video_ts = video_ts;
		*why = "independent video clock";
		if (video_ts != first_video_ts + i * 3000) goto end;
		*why = "video must not change the audio send report";
		if (switch_rtp_get_sent_frames(shared_rtp, &report_ts, &kept) != count || report_ts != audio_ts || !kept) goto end;
	}
	*why = "generated audio must not inherit the video clock";
	if (!payload_write_ts(shared_rtp, sink_fd, 0, &audio_ts) || audio_ts < 1960 || audio_ts >= 900000) goto end;
	if (switch_rtp_get_sent_frames(shared_rtp, &report_ts, &kept) != 4 || report_ts != audio_ts) goto end;
	ok = SWITCH_TRUE;
	*why = NULL;
 end:
	if (shared_rtp) switch_rtp_destroy(&shared_rtp);
	if (sink_fd >= 0) close(sink_fd);
	if (test_pool) switch_core_destroy_memory_pool(&test_pool);
	if (session) {
		switch_channel_hangup(switch_core_session_get_channel(session), SWITCH_CAUSE_NORMAL_CLEARING);
		switch_core_session_rwunlock(session);
	}
	return ok;
}

FST_CORE_BEGIN("./conf")
{
FST_SUITE_BEGIN(switch_rtp)
{
FST_SETUP_BEGIN()
{
	fst_requires_module("mod_loopback");
}
FST_SETUP_END()

FST_TEARDOWN_BEGIN()
{
	media_cleanup();
}
FST_TEARDOWN_END()
	FST_TEST_BEGIN(test_udptl_receive_opaque_packets)
	{
		switch_frame_t frame = { 0 };
		char mid[SWITCH_RTP_MID_MAX_LEN + 1] = "";
		uint8_t packet_with_mid[] = {
			0x91, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0xa0, 0x11, 0x22, 0x33, 0x44,
			0x55, 0x55, 0x66, 0x66,
			0xbe, 0xde, 0x00, 0x01, (TEST_MID_EXT_ID << 4), '1', 0x00, 0x00, 0xff
		};
		uint8_t udptl[] = {
			0x86, 0x00, 0x01, 0x00, 0x00, 0x00,
			0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
			0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00
		};
		uint8_t sequence_high[] = { 0x86, 0x88, 0x80, 0x90, 0x9f, 0xbf, 0x7f, 0xc0 };
		size_t i, packet_len;

		fst_requires(media_open(0));
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_NOBLOCK);
		fst_requires(switch_rtp_enable_mid_receive(media_rtp, TEST_MID_EXT_ID) == SWITCH_STATUS_SUCCESS);
		fst_requires(send_udp_packet(media_fd, media_port, packet_with_mid, sizeof(packet_with_mid)));
		fst_requires(media_ready());
		fst_requires(media_read(&frame, SWITCH_IO_FLAG_NOBLOCK) == SWITCH_STATUS_SUCCESS);
		fst_requires(frame.packet != NULL);
		fst_check(frame.packetlen == sizeof(packet_with_mid));
		fst_requires(switch_rtp_copy_received_mid(media_rtp, mid, sizeof(mid)) == SWITCH_STATUS_SUCCESS);
		fst_check(!strcmp(mid, "1"));

		/* Model the negotiated flags without a mode-switch wakeup clearing the prior MID. */
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_UDPTL);
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_PROXY_MEDIA);
		for (i = 0; i < sizeof(sequence_high); ++i) {
			/* These sequence bytes resemble RTP version, CSRC and extension fields. */
			udptl[0] = sequence_high[i];
			packet_len = i < 2 ? sizeof(udptl) : 6;
			udptl[5] = i < 2 ? 10 : 0; /* Redundant copies of the no-signal indicator. */
			fst_requires(send_udp_packet(media_fd, media_port, udptl, packet_len));
			fst_requires(media_ready());
			fst_requires(media_read(&frame, SWITCH_IO_FLAG_NOBLOCK) == SWITCH_STATUS_SUCCESS);
			fst_check(switch_test_flag(&frame, SFF_UDPTL_PACKET));
			fst_check(switch_test_flag(&frame, SFF_PROXY_PACKET));
			fst_check(!switch_test_flag(&frame, SFF_CNG));
			fst_requires(frame.packet != NULL);
			fst_check(frame.packetlen == packet_len);
			fst_check(frame.datalen == packet_len);
			fst_check(!memcmp(frame.packet, udptl, packet_len));
			fst_check(switch_rtp_copy_received_mid(media_rtp, mid, sizeof(mid)) == SWITCH_STATUS_FALSE);
		}

		/* Ordinary and proxy RTP must still reject a truncated CSRC list. */
		switch_rtp_clear_flag(media_rtp, SWITCH_RTP_FLAG_UDPTL);
		udptl[0] = 0x86;
		for (i = 0; i < 2; ++i) {
			if (i) switch_rtp_clear_flag(media_rtp, SWITCH_RTP_FLAG_PROXY_MEDIA);
			fst_requires(send_udp_packet(media_fd, media_port, udptl, sizeof(udptl)));
			fst_requires(send_udp_packet(media_fd, media_port, packet_with_mid, sizeof(packet_with_mid)));
			fst_requires(media_ready());
			fst_requires(media_read(&frame, SWITCH_IO_FLAG_NOBLOCK) == SWITCH_STATUS_SUCCESS);
			fst_check(!switch_test_flag(&frame, SFF_UDPTL_PACKET));
			fst_requires(frame.packet != NULL);
			fst_check(frame.packetlen == sizeof(packet_with_mid));
			fst_check(!memcmp(frame.packet, packet_with_mid, sizeof(packet_with_mid)));
		}
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_received_mid_clears_per_packet)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *mid_rtp = NULL;
		switch_rtp_flag_t mid_flags[SWITCH_RTP_FLAG_INVALID] = {0};
		const char *mid_err = NULL;
		char mid[SWITCH_RTP_MID_MAX_LEN + 1] = "";
		switch_frame_t frame = { 0 };
		switch_frame_flag_t read_flags = SFF_NONE;
		uint8_t read_buf[SWITCH_RECOMMENDED_BUFFER_SIZE] = { 0 };
		uint32_t read_len;
		switch_payload_t malformed_pt = 0;
		switch_port_t local_port = 0;
		switch_port_t remote_port = 0;
		switch_status_t status;
		int read_attempts = 0;
		int send_fd = -1;
		switch_jb_t *mid_jb = NULL;
		switch_rtp_packet_t old_packet = { 0 }, new_packet = { 0 }, dequeued_packet = { 0 };
		switch_size_t old_packet_len = 0, new_packet_len = 0, dequeued_packet_len = 0;
		switch_size_t old_payload_offset = 0;
		uint8_t forwarded_packet[SWITCH_RTP_MAX_PACKET_LEN] = { 0 };
		size_t forwarded_len = 0;
		int wrote;
		uint8_t packet_with_mid[] = {
			0x90, TEST_PT, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x11, 0x22, 0x33, 0x44,
			0xbe, 0xde, 0x00, 0x01, (TEST_MID_EXT_ID << 4) | 0x00, '1', 0x00, 0x00,
			0xff
		};
		uint8_t packet_padding_before_mid[] = {
			0x90, TEST_PT, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x11, 0x22, 0x33, 0x44,
			0xbe, 0xde, 0x00, 0x01, 0x00, (TEST_MID_EXT_ID << 4) | 0x00, '1', 0x00,
			0xcc
		};
		uint8_t packet_malformed_mid_ext[] = {
			0x90, TEST_PT, 0x00, 0x03, 0x00, 0x00, 0x00, 0x03, 0x11, 0x22, 0x33, 0x44,
			0xbe, 0xde, 0x00, 0x01, (TEST_MID_EXT_ID << 4) | 0x0f, 0x00, 0x00, 0x00,
			0xdd
		};
		uint8_t packet_truncated_csrc_ext[] = {
			0x91, TEST_PT, 0x00, 0x03, 0x00, 0x00, 0x00, 0x03, 0x11, 0x22, 0x33, 0x44,
			0xcc
		};
		uint8_t packet_short_ext_header[] = {
			0x90, TEST_PT, 0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x11, 0x22, 0x33, 0x44,
			0xbe
		};
		uint8_t packet_oversized_ext_block[] = {
			0x90, TEST_PT, 0x00, 0x05, 0x00, 0x00, 0x00, 0x05, 0x11, 0x22, 0x33, 0x44,
			0xbe, 0xde, 0x00, 0x02, (TEST_MID_EXT_ID << 4) | 0x00, '2', 0x00, 0x00
		};
		uint8_t packet_malformed_padding[] = {
			0x90, TEST_PT, 0x00, 0x06, 0x00, 0x00, 0x00, 0x06, 0x11, 0x22, 0x33, 0x44,
			0xbe, 0xde, 0x00, 0x01, 0x0f, 0x00, 0x00, 0x00,
			0xaa
		};
		uint8_t packet_reserved_ext_id[] = {
			0x90, TEST_PT, 0x00, 0x07, 0x00, 0x00, 0x00, 0x07, 0x11, 0x22, 0x33, 0x44,
			0xbe, 0xde, 0x00, 0x01, 0xf0, 'r', 0x00, 0x00,
			0xbb
		};
		uint8_t packet_without_mid[] = {
			0x80, TEST_PT, 0x00, 0x08, 0x00, 0x00, 0x00, 0x08, 0x11, 0x22, 0x33, 0x44,
			0xee
		};
		uint8_t packet_mid_mapping_race[] = {
			0x90, TEST_PT, 0x00, 0x09, 0x00, 0x00, 0x00, 0x09, 0x11, 0x22, 0x33, 0x44,
			0xbe, 0xde, 0x00, 0x01, (TEST_MID_EXT_ID << 4) | 0x00, '1', 0x00, 0x00,
			0xef
		};
		uint8_t packet_after_mapping_change[] = {
			0x90, TEST_PT, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x0a, 0x11, 0x22, 0x33, 0x44,
			0xbe, 0xde, 0x00, 0x01, (SOURCE_MID_EXT_ID << 4) | 0x00, '2', 0x00, 0x00,
			0xf0
		};

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		local_port = switch_rtp_request_port(rx_host);
		fst_requires(local_port > 0);

		send_fd = make_udp_sink(&remote_port);
		fst_requires(send_fd >= 0);

		mid_rtp = switch_rtp_new(rx_host, local_port, tx_host, remote_port, TEST_PT, 8000, 20 * 1000, mid_flags, "soft", &mid_err, test_pool);
		fst_requires(mid_rtp != NULL);
		fst_requires(switch_rtp_ready(mid_rtp));
		fst_check(switch_rtp_enable_mid_receive(mid_rtp, TEST_MID_EXT_ID) == SWITCH_STATUS_SUCCESS);
		fst_check(switch_rtp_copy_received_mid(mid_rtp, mid, sizeof(mid)) == SWITCH_STATUS_FALSE);
		switch_rtp_clear_flag(mid_rtp, SWITCH_RTP_FLAG_PAUSE);

		fst_requires(send_udp_packet(send_fd, local_port, packet_with_mid, sizeof(packet_with_mid)));
		do {
			memset(&frame, 0, sizeof(frame));
			status = switch_rtp_zerocopy_read_frame(mid_rtp, &frame, SWITCH_IO_FLAG_NONE);
			fst_requires(status == SWITCH_STATUS_SUCCESS);
			read_attempts++;
			if (switch_test_flag(&frame, SFF_CNG) && read_attempts < 3) {
				fst_requires(send_udp_packet(send_fd, local_port, packet_with_mid, sizeof(packet_with_mid)));
			}
		} while (switch_test_flag(&frame, SFF_CNG) && read_attempts < 3);
		fst_requires(!switch_test_flag(&frame, SFF_CNG));
		fst_check(frame.rtp_extensions.mid == TEST_MID_EXT_ID);
		fst_requires(switch_rtp_copy_received_mid(mid_rtp, mid, sizeof(mid)) == SWITCH_STATUS_SUCCESS);
		fst_check(!strcmp(mid, "1"));

		fst_requires(send_udp_packet(send_fd, local_port, packet_padding_before_mid, sizeof(packet_padding_before_mid)));
		status = switch_rtp_zerocopy_read_frame(mid_rtp, &frame, SWITCH_IO_FLAG_NONE);
		fst_requires(status == SWITCH_STATUS_SUCCESS);
		fst_requires(switch_rtp_copy_received_mid(mid_rtp, mid, sizeof(mid)) == SWITCH_STATUS_SUCCESS);
		fst_check(!strcmp(mid, "1"));

		fst_requires(send_udp_packet(send_fd, local_port, packet_malformed_mid_ext, sizeof(packet_malformed_mid_ext)));
		fst_requires(send_udp_packet(send_fd, local_port, packet_truncated_csrc_ext, sizeof(packet_truncated_csrc_ext)));
		fst_requires(send_udp_packet(send_fd, local_port, packet_short_ext_header, sizeof(packet_short_ext_header)));
		fst_requires(send_udp_packet(send_fd, local_port, packet_oversized_ext_block, sizeof(packet_oversized_ext_block)));
		fst_requires(send_udp_packet(send_fd, local_port, packet_malformed_padding, sizeof(packet_malformed_padding)));

		/* Non-zero id=0 nibble is malformed padding, but the media packet is still
		 * usable. The extension parser should stop parsing, clear remote MID, and
		 * keep the packet instead of dropping media. */
		memset(&frame, 0, sizeof(frame));
		status = switch_rtp_zerocopy_read_frame(mid_rtp, &frame, SWITCH_IO_FLAG_NONE);
		fst_requires(status == SWITCH_STATUS_SUCCESS);
		fst_check(switch_rtp_copy_received_mid(mid_rtp, mid, sizeof(mid)) == SWITCH_STATUS_FALSE);
		fst_check(frame.datalen == 1);
		fst_check(((uint8_t *) frame.data)[0] == 0xaa);

		fst_requires(send_udp_packet(send_fd, local_port, packet_reserved_ext_id, sizeof(packet_reserved_ext_id)));

		/* id=15 is reserved in the one-byte form. Treat it as end-of-parse, not
		 * as a packet-level failure. */
		memset(&frame, 0, sizeof(frame));
		status = switch_rtp_zerocopy_read_frame(mid_rtp, &frame, SWITCH_IO_FLAG_NONE);
		fst_requires(status == SWITCH_STATUS_SUCCESS);
		fst_check(switch_rtp_copy_received_mid(mid_rtp, mid, sizeof(mid)) == SWITCH_STATUS_FALSE);
		fst_check(frame.datalen == 1);
		fst_check(((uint8_t *) frame.data)[0] == 0xbb);

		fst_requires(send_udp_packet(send_fd, local_port, packet_without_mid, sizeof(packet_without_mid)));

		read_len = sizeof(read_buf);
		status = switch_rtp_read(mid_rtp, read_buf, &read_len, &malformed_pt, &read_flags, SWITCH_IO_FLAG_NONE);
		fst_requires(status == SWITCH_STATUS_SUCCESS);
		fst_check(switch_rtp_copy_received_mid(mid_rtp, mid, sizeof(mid)) == SWITCH_STATUS_FALSE);
		fst_check(read_len == 1);
		fst_check(read_buf[0] == 0xee);

		/* Queue packets from two negotiation generations and prove the older packet
		 * retains its source-leg MID id through jitter-buffer reordering. */
		fst_check(switch_rtp_configure_mid(mid_rtp, 0, NULL, TEST_MID_EXT_ID) == SWITCH_STATUS_SUCCESS);
		fst_requires(send_udp_packet(send_fd, local_port, packet_mid_mapping_race, sizeof(packet_mid_mapping_race)));
		memset(&frame, 0, sizeof(frame));
		status = switch_rtp_zerocopy_read_frame(mid_rtp, &frame, SWITCH_IO_FLAG_NONE);
		fst_requires(status == SWITCH_STATUS_SUCCESS);
		fst_check(frame.rtp_extensions.mid == TEST_MID_EXT_ID);
		fst_requires(frame.packet != NULL);
		old_packet = *(switch_rtp_packet_t *)frame.packet;
		old_packet_len = frame.packetlen;
		old_payload_offset = (switch_size_t)((uint8_t *)frame.data - (uint8_t *)frame.packet);
		fst_check(old_packet.mid_ext_id == TEST_MID_EXT_ID);

		fst_check(switch_rtp_configure_mid(mid_rtp, 0, NULL, SOURCE_MID_EXT_ID) == SWITCH_STATUS_SUCCESS);
		fst_requires(send_udp_packet(send_fd, local_port, packet_after_mapping_change, sizeof(packet_after_mapping_change)));
		memset(&frame, 0, sizeof(frame));
		status = switch_rtp_zerocopy_read_frame(mid_rtp, &frame, SWITCH_IO_FLAG_NONE);
		fst_requires(status == SWITCH_STATUS_SUCCESS);
		fst_requires(frame.packet != NULL);
		new_packet = *(switch_rtp_packet_t *)frame.packet;
		new_packet_len = frame.packetlen;
		fst_check(new_packet.mid_ext_id == SOURCE_MID_EXT_ID);

		fst_requires(switch_jb_create(&mid_jb, SJB_AUDIO, 1, 2, test_pool) == SWITCH_STATUS_SUCCESS);
		fst_requires(switch_jb_put_packet(mid_jb, &old_packet, old_packet_len) == SWITCH_STATUS_SUCCESS);
		fst_requires(switch_jb_put_packet(mid_jb, &new_packet, new_packet_len) == SWITCH_STATUS_SUCCESS);
		fst_requires(switch_jb_get_packet_by_seq(mid_jb, old_packet.header.seq,
			&dequeued_packet, &dequeued_packet_len) == SWITCH_STATUS_SUCCESS);
		fst_check(dequeued_packet.mid_ext_id == TEST_MID_EXT_ID);

		dequeued_packet.ext = NULL;
		dequeued_packet.ebody = NULL;
		memset(&frame, 0, sizeof(frame));
		frame.packet = &dequeued_packet;
		frame.packetlen = dequeued_packet_len;
		frame.data = (uint8_t *)&dequeued_packet + old_payload_offset;
		frame.datalen = 1;
		frame.payload = TEST_PT;
		frame.timestamp = 9;
		frame.flags = SFF_RAW_RTP | SFF_EXTERNAL;
		frame.rtp_extensions.mid = dequeued_packet.mid_ext_id;
		wrote = switch_rtp_write_frame(mid_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_packet(send_fd, forwarded_packet, sizeof(forwarded_packet), &forwarded_len, 1000));
		fst_check(forwarded_len == SWITCH_RTP_HEADER_LEN + 1);
		fst_check((forwarded_packet[0] & 0x10) == 0);
		fst_check(forwarded_packet[SWITCH_RTP_HEADER_LEN] == 0xef);

		fst_requires(switch_jb_get_packet_by_seq(mid_jb, new_packet.header.seq,
			&dequeued_packet, &dequeued_packet_len) == SWITCH_STATUS_SUCCESS);
		fst_check(dequeued_packet.mid_ext_id == SOURCE_MID_EXT_ID);
		switch_jb_destroy(&mid_jb);

		close(send_fd);
		switch_rtp_destroy(&mid_rtp);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_disable_mid_stops_outbound_header_extension)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_core_session_t *test_session = NULL;
		switch_rtp_t *mid_rtp = NULL;
		switch_rtp_flag_t mid_flags[SWITCH_RTP_FLAG_INVALID] = { 0 };
		const char *mid_err = NULL;
		switch_call_cause_t cause = SWITCH_CAUSE_NONE;
		switch_port_t local_port = 0;
		switch_port_t sink_port = 0;
		switch_rtp_packet_t packet;
		switch_frame_t frame = { 0 };
		received_mid_packet_t received = { 0 };
		mid_toggle_context_t toggle_context = { 0 };
		switch_threadattr_t *thread_attr = NULL;
		switch_thread_t *toggle_thread = NULL;
		switch_status_t thread_status;
		int sink_fd = -1;
		int i;
		int wrote;
		int saw_stress_mid = 0;
		int saw_stress_without_mid = 0;
		int saw_received_mid = 0;
		char received_mid[SWITCH_RTP_MID_MAX_LEN + 1] = "";
		uint8_t forwarded_packet[SWITCH_RTP_MAX_PACKET_LEN];
		size_t forwarded_len = 0;
		const char *max_ascii_mid = "1234567890abcdef";
		const char *too_long_ascii_mid = "1234567890abcdefg";
		const char *max_utf8_mid = "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9";
		const char *too_long_utf8_mid = "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9";

		fst_requires(switch_ivr_originate(NULL, &test_session, &cause, "null/+15553334444", 2,
			NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
		fst_requires(test_session != NULL);
		test_pool = switch_core_session_get_pool(test_session);
		fst_requires(test_pool != NULL);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);
		local_port = switch_rtp_request_port(rx_host);
		fst_requires(local_port > 0);
		mid_flags[SWITCH_RTP_FLAG_RAW_WRITE] = 1;
		mid_rtp = switch_rtp_new(rx_host, local_port, tx_host, sink_port, TEST_PT, 8000, 20 * 1000,
			mid_flags, "soft", &mid_err, test_pool);
		fst_requires(mid_rtp != NULL);
		fst_requires(switch_rtp_ready(mid_rtp));
		switch_rtp_clear_flag(mid_rtp, SWITCH_RTP_FLAG_PAUSE);

		prepare_peer_mid_write_packet(&packet, 9000, SOURCE_MID_EXT_ID);
		frame.packet = &packet;
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 9;
		frame.data = packet.body + 8;
		frame.datalen = 1;
		frame.payload = TEST_PT;
		frame.timestamp = 9000;
		frame.flags = SFF_RAW_RTP | SFF_EXTERNAL;
		frame.rtp_extensions.mid = SOURCE_MID_EXT_ID;

		/* The packet carries the source leg's MID id even though the destination leg did not negotiate MID. */
		wrote = switch_rtp_write_frame(mid_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_mid_packet(sink_fd, &received, 1000));
		fst_check(received.has_extension == SWITCH_FALSE);
		fst_check(received.payload == 0xaa);

		/* The destination receive id must not be used against source-leg extensions. */
		fst_requires(switch_rtp_enable_mid_receive(mid_rtp, 1) == SWITCH_STATUS_SUCCESS);
		prepare_peer_audio_level_and_mid_write_packet(&packet, 9040, SOURCE_MID_EXT_ID);
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 13;
		frame.data = packet.body + 12;
		frame.timestamp = 9040;
		frame.flags = SFF_RAW_RTP | SFF_EXTERNAL;
		wrote = switch_rtp_write_frame(mid_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_packet(sink_fd, forwarded_packet, sizeof(forwarded_packet), &forwarded_len, 1000));
		fst_check(forwarded_len == SWITCH_RTP_HEADER_LEN + 9);
		fst_check((forwarded_packet[0] & 0x10) != 0);
		fst_check(forwarded_packet[SWITCH_RTP_HEADER_LEN + 4] == 0x10);
		fst_check(forwarded_packet[SWITCH_RTP_HEADER_LEN + 5] == 0x55);
		fst_check(forwarded_packet[SWITCH_RTP_HEADER_LEN + 8] == 0xaa);

		/* A BEDE block without the receive-side MID id is byte-preserved. */
		prepare_peer_audio_level_write_packet(&packet, 9060);
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 9;
		frame.data = packet.body + 8;
		frame.timestamp = 9060;
		frame.flags = SFF_RAW_RTP | SFF_EXTERNAL;
		wrote = switch_rtp_write_frame(mid_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_packet(sink_fd, forwarded_packet, sizeof(forwarded_packet), &forwarded_len, 1000));
		fst_check(forwarded_len == SWITCH_RTP_HEADER_LEN + 9);
		fst_check(!memcmp(forwarded_packet + SWITCH_RTP_HEADER_LEN, packet.body, 9));

		/* Without an outbound MID, malformed extensions pass through rather than dropping media. */
		prepare_mid_write_packet(&packet, SWITCH_TRUE, 9080);
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 9;
		frame.data = packet.body + 8;
		frame.timestamp = 9080;
		frame.flags = SFF_RAW_RTP | SFF_EXTERNAL;
		wrote = switch_rtp_write_frame(mid_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_packet(sink_fd, forwarded_packet, sizeof(forwarded_packet), &forwarded_len, 1000));
		fst_check(forwarded_len == SWITCH_RTP_HEADER_LEN + 9);
		fst_check((forwarded_packet[0] & 0x10) != 0);
		fst_check(!memcmp(forwarded_packet + SWITCH_RTP_HEADER_LEN, packet.body, 9));

		prepare_mid_write_packet(&packet, SWITCH_TRUE, 9120);
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 9;
		frame.data = packet.body + 8;
		frame.timestamp = 9120;
		frame.flags = SFF_PROXY_PACKET | SFF_EXTERNAL;
		wrote = switch_rtp_write_frame(mid_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_packet(sink_fd, forwarded_packet, sizeof(forwarded_packet), &forwarded_len, 1000));
		fst_check(forwarded_len == SWITCH_RTP_HEADER_LEN + 9);
		fst_check((forwarded_packet[0] & 0x10) != 0);
		fst_check(!memcmp(forwarded_packet + SWITCH_RTP_HEADER_LEN, packet.body, 9));

		prepare_mid_write_packet(&packet, SWITCH_FALSE, 9160);
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 1;
		frame.data = packet.body;
		frame.timestamp = 9160;
		frame.flags = SFF_RAW_RTP | SFF_EXTERNAL;
		fst_requires(switch_rtp_enable_mid(mid_rtp, TEST_MID_EXT_ID, "audio") == SWITCH_STATUS_SUCCESS);
		wrote = switch_rtp_write_frame(mid_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_mid_packet(sink_fd, &received, 1000));
		fst_check(received.has_extension == SWITCH_TRUE);
		fst_check(received.has_complete_mid == SWITCH_TRUE);
		fst_check(!strcmp(received.mid, "audio"));
		fst_check(received.payload == 0xaa);

		/* Audio-level insertion moves the trusted payload boundary before MID rewriting. */
		prepare_mid_write_packet(&packet, SWITCH_FALSE, 9200);
		forwarded_len = SWITCH_RTP_HEADER_LEN + 1;
		fst_check(switch_rtp_test_add_audio_level_and_rewrite_mid(mid_rtp, &packet, &forwarded_len,
			TEST_MID_EXT_ID, "audio", SWITCH_RTP_HEADER_LEN) == SWITCH_STATUS_SUCCESS);
		fst_check(forwarded_len == SWITCH_RTP_HEADER_LEN + 13);
		fst_check(packet.header.x == 1);
		fst_check((uint8_t)packet.body[0] == 0xbe);
		fst_check((uint8_t)packet.body[1] == 0xde);
		fst_check((uint8_t)packet.body[4] == (uint8_t)((TEST_MID_EXT_ID << 4) | 4));
		fst_check(!memcmp(packet.body + 5, "audio", 5));
		fst_check((uint8_t)packet.body[12] == 0xaa);

		fst_requires(switch_rtp_configure_mid(mid_rtp, TEST_MID_EXT_ID, max_ascii_mid, TEST_MID_EXT_ID) == SWITCH_STATUS_SUCCESS);
		prepare_mid_write_packet(&packet, SWITCH_FALSE, 9240);
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 1;
		frame.data = packet.body;
		frame.timestamp = 9240;
		wrote = switch_rtp_write_frame(mid_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_mid_packet(sink_fd, &received, 1000));
		fst_check(received.has_complete_mid == SWITCH_TRUE);
		fst_check(received.mid_len == SWITCH_RTP_MID_MAX_LEN);
		fst_check(!strcmp(received.mid, max_ascii_mid));

		fst_requires(switch_rtp_disable_mid(mid_rtp) == SWITCH_STATUS_SUCCESS);
		fst_check(switch_rtp_configure_mid(mid_rtp, TEST_MID_EXT_ID, too_long_ascii_mid, TEST_MID_EXT_ID) == SWITCH_STATUS_FALSE);
		prepare_mid_write_packet(&packet, SWITCH_FALSE, 9280);
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 1;
		frame.data = packet.body;
		frame.timestamp = 9280;
		wrote = switch_rtp_write_frame(mid_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_mid_packet(sink_fd, &received, 1000));
		fst_check(received.has_extension == SWITCH_FALSE);

		fst_requires(switch_rtp_configure_mid(mid_rtp, TEST_MID_EXT_ID, max_utf8_mid, TEST_MID_EXT_ID) == SWITCH_STATUS_SUCCESS);
		prepare_mid_write_packet(&packet, SWITCH_FALSE, 9300);
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 1;
		frame.data = packet.body;
		frame.timestamp = 9300;
		wrote = switch_rtp_write_frame(mid_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_mid_packet(sink_fd, &received, 1000));
		fst_check(received.has_complete_mid == SWITCH_TRUE);
		fst_check(received.mid_len == SWITCH_RTP_MID_MAX_LEN);
		fst_check(!memcmp(received.mid, max_utf8_mid, SWITCH_RTP_MID_MAX_LEN));

		fst_requires(switch_rtp_disable_mid(mid_rtp) == SWITCH_STATUS_SUCCESS);
		fst_check(switch_rtp_configure_mid(mid_rtp, TEST_MID_EXT_ID, too_long_utf8_mid, TEST_MID_EXT_ID) == SWITCH_STATUS_FALSE);

		fst_requires(switch_rtp_disable_mid(mid_rtp) == SWITCH_STATUS_SUCCESS);
		prepare_mid_write_packet(&packet, SWITCH_FALSE, 9320);
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 1;
		frame.data = packet.body;
		frame.timestamp = 9320;
		wrote = switch_rtp_write_frame(mid_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_mid_packet(sink_fd, &received, 1000));
		fst_check(received.has_extension == SWITCH_FALSE);
		fst_check(received.payload == 0xaa);

		/* A writer must observe either complete MID state or disabled state. */
		toggle_context.rtp_session = mid_rtp;
		toggle_context.iterations = 10000;
		fst_requires(switch_threadattr_create(&thread_attr, test_pool) == SWITCH_STATUS_SUCCESS);
		fst_requires(switch_thread_create(&toggle_thread, thread_attr, toggle_mid_state, &toggle_context, test_pool) == SWITCH_STATUS_SUCCESS);
		for (i = 0; i < 1000; i++) {
			prepare_mid_write_packet(&packet, SWITCH_FALSE, (uint32_t)(9480 + (i * 160)));
			frame.packetlen = SWITCH_RTP_HEADER_LEN + 1;
			frame.data = packet.body;
			frame.timestamp = (uint32_t)(9480 + (i * 160));
			wrote = switch_rtp_write_frame(mid_rtp, &frame);
			fst_requires(wrote > 0);
			fst_requires(recv_rtp_mid_packet(sink_fd, &received, 1000));
			fst_check(received.payload == 0xaa);
			if (received.has_extension) {
				fst_check(received.has_complete_mid == SWITCH_TRUE);
				saw_stress_mid = 1;
			} else {
				saw_stress_without_mid = 1;
			}
			if (switch_rtp_copy_received_mid(mid_rtp, received_mid, sizeof(received_mid)) == SWITCH_STATUS_SUCCESS) {
				fst_check(!strcmp(received_mid, "video"));
				saw_received_mid = 1;
			}
		}
		fst_requires(signal(SIGALRM, mid_toggle_timeout_handler) != SIG_ERR);
		alarm(TEST_MID_TOGGLE_TIMEOUT_SEC);
		switch_thread_join(&thread_status, toggle_thread);
		alarm(0);
		fst_check(toggle_context.failed == 0);
		fst_check(saw_stress_mid == 1);
		fst_check(saw_stress_without_mid == 1);
		fst_check(saw_received_mid == 1);

		close(sink_fd);
		switch_rtp_destroy(&mid_rtp);
		switch_channel_hangup(switch_core_session_get_channel(test_session), SWITCH_CAUSE_NORMAL_CLEARING);
		switch_core_session_rwunlock(test_session);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_mid_rewrite_drops_peer_extensions_but_preserves_local_extensions)
	{
		switch_rtp_packet_t packet = { 0 };
		switch_size_t bytes;
		uint8_t *body;
		const uint8_t exact_peer_mid_leak[] = { 0xbe, 0xde, 0x00, 0x01, 0x40, 0x30, 0x10, 0x30, 0xaa, 0xbb };
		const uint8_t expected_clean_mid[] = { 0xbe, 0xde, 0x00, 0x01, 0x10, 0x30, 0x00, 0x00, 0xaa, 0xbb };
		const uint8_t local_audio_level_plus_mid[] = { 0xbe, 0xde, 0x00, 0x01, 0x10, 0x55, 0x40, 0x39, 0xcc };
		const uint8_t expected_preserved_audio_level[] = { 0xbe, 0xde, 0x00, 0x01, 0x10, 0x55, 0x40, 0x30, 0xcc };
		const uint8_t csrc_peer_mid_leak[] = {
			0x11, 0x22, 0x33, 0x44,
			0xbe, 0xde, 0x00, 0x01, 0x40, 0x30, 0x10, 0x30, 0xdd
		};
		const uint8_t expected_csrc_clean_mid[] = {
			0x11, 0x22, 0x33, 0x44,
			0xbe, 0xde, 0x00, 0x01, 0x10, 0x30, 0x00, 0x00, 0xdd
		};
		const uint8_t malformed_length_mid[] = { 0xbe, 0xde, 0x00, 0x10, 0x40, 0x30, 0x00, 0x00, 0xaa, 0xbb };
		const uint8_t short_length_mid[] = { 0xbe, 0xde, 0x00, 0x00, 0x40, 0x30, 0x00, 0x00, 0xaa, 0xbb };
		const uint8_t expected_repaired_mid[] = { 0xbe, 0xde, 0x00, 0x01, 0x10, 0x30, 0x00, 0x00, 0xaa, 0xbb };

		body = (uint8_t *) packet.body;

		memset(&packet, 0, sizeof(packet));
		packet.header.x = 1;
		packet.ebody = packet.body;
		packet.ext = (switch_rtp_hdr_ext_t *) packet.body;
		memcpy(packet.body, exact_peer_mid_leak, sizeof(exact_peer_mid_leak));
		bytes = SWITCH_RTP_HEADER_LEN + sizeof(exact_peer_mid_leak);
		fst_check(switch_rtp_test_rewrite_mid_extension(&packet, &bytes, 1, "0", SWITCH_TRUE, 0) == SWITCH_STATUS_SUCCESS);
		fst_check(bytes == SWITCH_RTP_HEADER_LEN + sizeof(expected_clean_mid));
		fst_check(!memcmp(body, expected_clean_mid, sizeof(expected_clean_mid)));

		memset(&packet, 0, sizeof(packet));
		packet.header.x = 1;
		memcpy(packet.body, exact_peer_mid_leak, sizeof(exact_peer_mid_leak));
		bytes = SWITCH_RTP_HEADER_LEN + sizeof(exact_peer_mid_leak);
		fst_check(switch_rtp_test_strip_header_extensions(&packet, &bytes, 0) == SWITCH_STATUS_SUCCESS);
		fst_check(packet.header.x == 0);
		fst_check(bytes == SWITCH_RTP_HEADER_LEN + 2);
		fst_check((uint8_t)packet.body[0] == 0xaa);
		fst_check((uint8_t)packet.body[1] == 0xbb);

		memset(&packet, 0, sizeof(packet));
		packet.header.x = 1;
		packet.ebody = packet.body;
		packet.ext = (switch_rtp_hdr_ext_t *) packet.body;
		memcpy(packet.body, local_audio_level_plus_mid, sizeof(local_audio_level_plus_mid));
		bytes = SWITCH_RTP_HEADER_LEN + sizeof(local_audio_level_plus_mid);
		fst_check(switch_rtp_test_rewrite_mid_extension(&packet, &bytes, 4, "0", SWITCH_FALSE, 0) == SWITCH_STATUS_SUCCESS);
		fst_check(bytes == SWITCH_RTP_HEADER_LEN + sizeof(expected_preserved_audio_level));
		fst_check(!memcmp(body, expected_preserved_audio_level, sizeof(expected_preserved_audio_level)));

		memset(&packet, 0, sizeof(packet));
		packet.header.x = 1;
		packet.header.cc = 1;
		packet.ebody = packet.body + sizeof(uint32_t);
		packet.ext = (switch_rtp_hdr_ext_t *) packet.ebody;
		memcpy(packet.body, csrc_peer_mid_leak, sizeof(csrc_peer_mid_leak));
		bytes = SWITCH_RTP_HEADER_LEN + sizeof(csrc_peer_mid_leak);
		fst_check(switch_rtp_test_rewrite_mid_extension(&packet, &bytes, 1, "0", SWITCH_TRUE, 0) == SWITCH_STATUS_SUCCESS);
		fst_check(bytes == SWITCH_RTP_HEADER_LEN + sizeof(expected_csrc_clean_mid));
		fst_check(!memcmp(body, expected_csrc_clean_mid, sizeof(expected_csrc_clean_mid)));

		memset(&packet, 0, sizeof(packet));
		packet.header.x = 1;
		packet.ebody = packet.body;
		packet.ext = (switch_rtp_hdr_ext_t *) packet.body;
		memcpy(packet.body, malformed_length_mid, sizeof(malformed_length_mid));
		bytes = SWITCH_RTP_HEADER_LEN + sizeof(malformed_length_mid);
		fst_check(switch_rtp_test_rewrite_mid_extension(&packet, &bytes, 1, "0", SWITCH_TRUE, 0) == SWITCH_STATUS_FALSE);

		memset(&packet, 0, sizeof(packet));
		packet.header.x = 1;
		packet.ebody = packet.body;
		packet.ext = (switch_rtp_hdr_ext_t *) packet.body;
		memcpy(packet.body, malformed_length_mid, sizeof(malformed_length_mid));
		bytes = SWITCH_RTP_HEADER_LEN + sizeof(malformed_length_mid);
		fst_check(switch_rtp_test_rewrite_mid_extension(&packet, &bytes, 1, "0", SWITCH_TRUE,
			SWITCH_RTP_HEADER_LEN + 8) == SWITCH_STATUS_SUCCESS);
		fst_check(bytes == SWITCH_RTP_HEADER_LEN + sizeof(expected_repaired_mid));
		fst_check(!memcmp(body, expected_repaired_mid, sizeof(expected_repaired_mid)));

		memset(&packet, 0, sizeof(packet));
		packet.header.x = 1;
		memcpy(packet.body, short_length_mid, sizeof(short_length_mid));
		bytes = SWITCH_RTP_HEADER_LEN + sizeof(short_length_mid);
		fst_check(switch_rtp_test_rewrite_mid_extension(&packet, &bytes, 1, "0", SWITCH_TRUE,
			SWITCH_RTP_HEADER_LEN + 8) == SWITCH_STATUS_SUCCESS);
		fst_check(bytes == SWITCH_RTP_HEADER_LEN + sizeof(expected_repaired_mid));
		fst_check(!memcmp(body, expected_repaired_mid, sizeof(expected_repaired_mid)));

		memset(&packet, 0, sizeof(packet));
		packet.header.x = 1;
		memcpy(packet.body, malformed_length_mid, sizeof(malformed_length_mid));
		bytes = SWITCH_RTP_HEADER_LEN + sizeof(malformed_length_mid);
		fst_check(switch_rtp_test_strip_header_extensions(&packet, &bytes, 0) == SWITCH_STATUS_FALSE);
		fst_check(packet.header.x == 1);

		memset(&packet, 0, sizeof(packet));
		packet.header.x = 1;
		memcpy(packet.body, malformed_length_mid, sizeof(malformed_length_mid));
		bytes = SWITCH_RTP_HEADER_LEN + sizeof(malformed_length_mid);
		fst_check(switch_rtp_test_strip_header_extensions(&packet, &bytes, SWITCH_RTP_HEADER_LEN + 8) == SWITCH_STATUS_SUCCESS);
		fst_check(packet.header.x == 0);
		fst_check(bytes == SWITCH_RTP_HEADER_LEN + 2);
		fst_check((uint8_t)packet.body[0] == 0xaa);
		fst_check((uint8_t)packet.body[1] == 0xbb);

		memset(&packet, 0, sizeof(packet));
		packet.header.x = 1;
		memcpy(packet.body, short_length_mid, sizeof(short_length_mid));
		bytes = SWITCH_RTP_HEADER_LEN + sizeof(short_length_mid);
		fst_check(switch_rtp_test_strip_header_extensions(&packet, &bytes, SWITCH_RTP_HEADER_LEN + 8) == SWITCH_STATUS_SUCCESS);
		fst_check(packet.header.x == 0);
		fst_check(bytes == SWITCH_RTP_HEADER_LEN + 2);
		fst_check((uint8_t)packet.body[0] == 0xaa);
		fst_check((uint8_t)packet.body[1] == 0xbb);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_mid_rewrite_respects_caller_packet_buffer_size)
	{
		/* Exercise the real caller-owned packet capacity and guard its adjacent allocation. */
		struct pool_neighbour {
			uint8_t          packet_buf[SWITCH_RTP_MAX_BUF_LEN];
			switch_app_log_t node1;
			switch_app_log_t node2;
			uint8_t          guard[64];
		} *sim = malloc(sizeof(struct pool_neighbour));
		char app_name[] = "playback";
		char app_arg[] = "/tmp/greeting.wav";
		switch_rtp_hdr_t *hdr;
		switch_size_t bytes;
		int guard_ok = 1;
		size_t i;

		fst_requires(sim != NULL);

		memset(sim, 0, sizeof(struct pool_neighbour));
		memset(sim->guard, 0xDD, sizeof(sim->guard));

		sim->node1.app = app_name;
		sim->node1.arg = app_arg;
		sim->node1.next = &sim->node2;
		sim->node2.app = app_name;
		sim->node2.arg = app_arg;
		sim->node2.next = NULL;

		/* An ordinary outbound video packet: 12 byte header, no CSRC, no extension. */
		hdr = (switch_rtp_hdr_t *) sim->packet_buf;
		hdr->version = 2;
		hdr->pt = 96;
		memset(sim->packet_buf + SWITCH_RTP_HEADER_LEN, 0x41, 1200);
		bytes = SWITCH_RTP_HEADER_LEN + 1200;

		fst_check(switch_rtp_test_rewrite_mid_extension((switch_rtp_packet_t *) sim->packet_buf,
			&bytes, 1, "0", SWITCH_FALSE, 0) == SWITCH_STATUS_SUCCESS);

		/* The rewrite must stay inside the buffer it was given. */
		fst_check(bytes == SWITCH_RTP_HEADER_LEN + 1208);
		fst_check(sim->node1.next == &sim->node2);
		fst_check(sim->node1.app == app_name);
		fst_check(sim->node2.app == app_name);
		fst_check(sim->node2.arg == app_arg);

		for (i = 0; i < sizeof(sim->guard); i++) {
			if (sim->guard[i] != 0xDD) {
				guard_ok = 0;
			}
		}
		fst_check(guard_ok);

		/* A one-byte MID adds an eight-byte padded extension block. */
		memset(sim->packet_buf, 0, sizeof(sim->packet_buf));
		hdr = (switch_rtp_hdr_t *) sim->packet_buf;
		hdr->version = 2;
		hdr->pt = 96;
		memset(sim->packet_buf + SWITCH_RTP_HEADER_LEN, 0x42,
			SWITCH_RTP_MAX_BUF_LEN - SWITCH_RTP_HEADER_LEN - 8);
		bytes = SWITCH_RTP_MAX_BUF_LEN - 8;
		fst_check(switch_rtp_test_rewrite_mid_extension((switch_rtp_packet_t *) sim->packet_buf,
			&bytes, 1, "0", SWITCH_FALSE, 0) == SWITCH_STATUS_SUCCESS);
		fst_check(bytes == SWITCH_RTP_MAX_BUF_LEN);
		fst_check(sim->packet_buf[SWITCH_RTP_MAX_BUF_LEN - 1] == 0x42);
		fst_check(sim->node1.next == &sim->node2);
		fst_check(sim->node1.app == app_name);
		fst_check(sim->node2.app == app_name);
		fst_check(sim->node2.arg == app_arg);

		memset(sim->packet_buf, 0, sizeof(sim->packet_buf));
		hdr = (switch_rtp_hdr_t *) sim->packet_buf;
		hdr->version = 2;
		hdr->pt = 96;
		memset(sim->packet_buf + SWITCH_RTP_HEADER_LEN, 0x43,
			SWITCH_RTP_MAX_BUF_LEN - SWITCH_RTP_HEADER_LEN - 7);
		bytes = SWITCH_RTP_MAX_BUF_LEN - 7;
		fst_check(switch_rtp_test_rewrite_mid_extension((switch_rtp_packet_t *) sim->packet_buf,
			&bytes, 1, "0", SWITCH_FALSE, 0) == SWITCH_STATUS_FALSE);
		fst_check(bytes == SWITCH_RTP_MAX_BUF_LEN - 7);
		fst_check(sim->node1.next == &sim->node2);
		fst_check(sim->node1.app == app_name);
		fst_check(sim->node2.app == app_name);
		fst_check(sim->node2.arg == app_arg);

		free(sim);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_mid_rewrite_drop_is_not_transport_deferred)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *drop_rtp = NULL;
		switch_rtp_flag_t drop_flags[SWITCH_RTP_FLAG_INVALID] = { 0 };
		const char *drop_err = NULL;
		switch_port_t local_port = 0;
		switch_port_t sink_port = 0;
		switch_rtp_packet_t packet;
		switch_frame_t frame = { 0 };
		switch_rtp_stats_t *stats;
		uint8_t small_payload = 0xaa;
		uint8_t *large_payload = NULL;
		uint64_t packets_before_drop;
		uint16_t first_seq = 0;
		uint16_t second_seq = 0;
		int sink_fd = -1;
		int wrote;

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);
		fst_requires(sink_port > 0);

		local_port = switch_rtp_request_port(rx_host);
		fst_requires(local_port > 0);
		drop_flags[SWITCH_RTP_FLAG_RAW_WRITE] = 1;
		drop_rtp = switch_rtp_new(rx_host, local_port, tx_host, sink_port, TEST_PT, 8000, 20 * 1000,
			drop_flags, "soft", &drop_err, test_pool);
		fst_requires(drop_rtp != NULL);
		fst_requires(switch_rtp_ready(drop_rtp));
		fst_requires(switch_rtp_enable_mid(drop_rtp, TEST_MID_EXT_ID, "0") == SWITCH_STATUS_SUCCESS);
		switch_rtp_clear_flag(drop_rtp, SWITCH_RTP_FLAG_PAUSE);

		/* Common forwarded path: an untrusted malformed extension is a packet
		 * failure, not the transport-not-ready result. Its sequence is rolled back. */
		prepare_mid_write_packet(&packet, SWITCH_FALSE, 9000);
		memset(&frame, 0, sizeof(frame));
		frame.packet = &packet;
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 1;
		frame.data = packet.body;
		frame.datalen = 1;
		frame.payload = TEST_PT;
		frame.timestamp = 9000;
		frame.flags = SFF_RAW_RTP | SFF_EXTERNAL;
		wrote = switch_rtp_write_frame(drop_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_seq(sink_fd, &first_seq, 1000));

		prepare_mid_write_packet(&packet, SWITCH_TRUE, 9160);
		frame.packet = &packet;
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 9;
		frame.data = NULL;
		frame.timestamp = 9160;
		wrote = switch_rtp_write_frame(drop_rtp, &frame);
		fst_check(wrote < 0);
		fst_check(!recv_rtp_seq(sink_fd, &second_seq, 100));

		prepare_mid_write_packet(&packet, SWITCH_FALSE, 9160);
		frame.packet = &packet;
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 1;
		frame.data = packet.body;
		wrote = switch_rtp_write_frame(drop_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_seq(sink_fd, &second_seq, 1000));
		fst_check(second_seq == (uint16_t)(first_seq + 1));

		/* Proxy path has the same result and rollback contract. */
		prepare_mid_write_packet(&packet, SWITCH_FALSE, 9320);
		memset(&frame, 0, sizeof(frame));
		frame.packet = &packet;
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 1;
		frame.data = packet.body;
		frame.datalen = 1;
		frame.payload = TEST_PT;
		frame.timestamp = 9320;
		frame.flags = SFF_PROXY_PACKET | SFF_EXTERNAL;
		wrote = switch_rtp_write_frame(drop_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_seq(sink_fd, &first_seq, 1000));

		prepare_mid_write_packet(&packet, SWITCH_TRUE, 9480);
		frame.packet = &packet;
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 9;
		frame.data = NULL;
		frame.timestamp = 9480;
		wrote = switch_rtp_write_frame(drop_rtp, &frame);
		fst_check(wrote < 0);
		fst_check(!recv_rtp_seq(sink_fd, &second_seq, 100));

		prepare_mid_write_packet(&packet, SWITCH_FALSE, 9480);
		frame.packet = &packet;
		frame.packetlen = SWITCH_RTP_HEADER_LEN + 1;
		frame.data = packet.body;
		wrote = switch_rtp_write_frame(drop_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_seq(sink_fd, &second_seq, 1000));
		fst_check(second_seq == (uint16_t)(first_seq + 1));

		/* Manual path: a locally built packet that cannot fit the negotiated MID
		 * is dropped without being counted or consuming a sequence number. */
		memset(&frame, 0, sizeof(frame));
		frame.data = &small_payload;
		frame.datalen = 1;
		frame.payload = TEST_PT;
		frame.timestamp = 9640;
		frame.flags = SFF_RTP_HEADER;
		wrote = switch_rtp_write_frame(drop_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_seq(sink_fd, &first_seq, 1000));

		stats = switch_rtp_get_stats(drop_rtp, NULL);
		fst_requires(stats != NULL);
		packets_before_drop = stats->outbound.packet_count;
		large_payload = switch_core_alloc(test_pool, SWITCH_RTP_MAX_BUF_LEN - 4);
		memset(large_payload, 0xaa, SWITCH_RTP_MAX_BUF_LEN - 4);
		frame.data = large_payload;
		frame.datalen = SWITCH_RTP_MAX_BUF_LEN - 4;
		frame.timestamp = 9800;
		wrote = switch_rtp_write_frame(drop_rtp, &frame);
		fst_check(wrote < 0);
		fst_check(!recv_rtp_seq(sink_fd, &second_seq, 100));
		stats = switch_rtp_get_stats(drop_rtp, NULL);
		fst_requires(stats != NULL);
		fst_check(stats->outbound.packet_count == packets_before_drop);

		frame.data = &small_payload;
		frame.datalen = 1;
		frame.timestamp = 9800;
		wrote = switch_rtp_write_frame(drop_rtp, &frame);
		fst_requires(wrote > 0);
		fst_requires(recv_rtp_seq(sink_fd, &second_seq, 1000));
		fst_check(second_seq == (uint16_t)(first_seq + 1));

		switch_rtp_destroy(&drop_rtp);
		close(sink_fd);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_legacy_accept_any_payload_keeps_inbound_stats)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *legacy_rtp = NULL;
		switch_socket_t *send_sock = NULL;
		switch_sockaddr_t *send_bind_addr = NULL, *rtp_addr = NULL, *local_sa = NULL;
		switch_rtp_flag_t legacy_flags[SWITCH_RTP_FLAG_INVALID] = {0};
		payload_map_t negotiated_map = {0};
		payload_map_t *negotiated_maps = &negotiated_map;
		const char *legacy_err = NULL;
		switch_frame_t frame = { 0 };
		switch_rtp_stats_t *stats;
		switch_port_t local_port = 0;
		switch_port_t remote_port = 0;
		switch_size_t packet_len;
		switch_status_t status;
		uint8_t packet[] = {
			0x80, 96, 0x00, 0x01, 0x00, 0x00, 0x00, 0xa0, 0x11, 0x22, 0x33, 0x44,
			0x7f
		};

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		local_port = switch_rtp_request_port(rx_host);
		fst_requires(local_port > 0);
		fst_requires(switch_sockaddr_info_get(&send_bind_addr, rx_host, SWITCH_UNSPEC, 0, 0, test_pool) == SWITCH_STATUS_SUCCESS);
		fst_requires(switch_socket_create(&send_sock, switch_sockaddr_get_family(send_bind_addr), SOCK_DGRAM, 0, test_pool) == SWITCH_STATUS_SUCCESS);
		fst_requires(switch_socket_bind(send_sock, send_bind_addr) == SWITCH_STATUS_SUCCESS);
		fst_requires(switch_socket_addr_get(&local_sa, SWITCH_FALSE, send_sock) == SWITCH_STATUS_SUCCESS);
		remote_port = switch_sockaddr_get_port(local_sa);
		fst_requires(remote_port > 0);

		legacy_rtp = switch_rtp_new(rx_host, local_port, tx_host, remote_port, TEST_PT, 8000, 20 * 1000,
			legacy_flags, "soft", &legacy_err, test_pool);
		fst_requires(legacy_rtp != NULL);
		fst_requires(switch_rtp_ready(legacy_rtp));
		negotiated_map.allocated = 1;
		negotiated_map.negotiated = 1;
		negotiated_map.pt = TEST_PT;
		negotiated_map.recv_pt = TEST_PT;
		fst_requires(switch_rtp_set_payload_map(legacy_rtp, &negotiated_maps) == SWITCH_STATUS_SUCCESS);
		switch_rtp_intentional_bugs(legacy_rtp, RTP_BUG_ACCEPT_ANY_PAYLOAD);
		switch_rtp_clear_flag(legacy_rtp, SWITCH_RTP_FLAG_PAUSE);
		fst_requires(switch_sockaddr_info_get(&rtp_addr, rx_host, SWITCH_UNSPEC, local_port, 0, test_pool) == SWITCH_STATUS_SUCCESS);

		packet_len = sizeof(packet);
		fst_requires(switch_socket_sendto(send_sock, rtp_addr, 0, (const char *)packet, &packet_len) == SWITCH_STATUS_SUCCESS);
		status = switch_rtp_zerocopy_read_frame(legacy_rtp, &frame, SWITCH_IO_FLAG_NONE);
		fst_requires(status == SWITCH_STATUS_SUCCESS);
		/* The first returned frame may be jitter-buffer PLC using the negotiated PT.
		 * The regression invariant is that legacy accept-any packets reach stats/JB. */
		stats = switch_rtp_get_stats(legacy_rtp, NULL);
		fst_requires(stats != NULL);
		fst_check(stats->inbound.packet_count == 1);
		fst_check(stats->inbound.media_packet_count == 1);

		if (send_sock) {
			switch_socket_close(send_sock);
		}
		switch_rtp_destroy(&legacy_rtp);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_bundle_and_bounded_read_flags_are_independent)
	{
		fst_check((SWITCH_IO_FLAG_BUNDLE_DRAIN & SWITCH_IO_FLAG_BOUNDED_READ) == 0);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_bundle_payload_video_preserves_rebased_audio)
	{
		const char *why = NULL;
		switch_bool_t ok = bundle_audio_write_state_case(&why, SWITCH_TRUE, SWITCH_FALSE);
		if (!ok) fprintf(stderr, "BUNDLE rebase: %s\n", why);
		fst_check(ok);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_bundle_raw_video_preserves_rebased_audio)
	{
		const char *why = NULL;
		switch_bool_t ok = bundle_audio_write_state_case(&why, SWITCH_TRUE, SWITCH_TRUE);
		if (!ok) fprintf(stderr, "BUNDLE rebase: %s\n", why);
		fst_check(ok);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_bundle_video_preserves_audio_write_state)
	{
		const char *why = NULL;
		switch_bool_t ok = bundle_audio_write_state_case(&why, SWITCH_FALSE, SWITCH_FALSE);

		fst_xcheck(ok, why ? why : "independent BUNDLE audio/video write state");
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_rtp)
	{
		switch_rtp_stats_t *stats;
		switch_core_new_memory_pool(&pool);

		rtp_session = switch_rtp_new(rx_host, rx_port, tx_host, tx_port, TEST_PT, 8000, 20 * 1000, flags, "soft", &err, pool);
		fst_xcheck(rtp_session != NULL, "get RTP session");
		fst_requires(rtp_session);
		fst_requires(switch_rtp_ready(rtp_session));
		switch_rtp_activate_rtcp(rtp_session, 5, rx_port + 1, 0);
		switch_rtp_set_default_payload(rtp_session, TEST_PT);
		fst_xcheck(switch_rtp_get_default_payload(rtp_session) == TEST_PT, "get Payload Type");
		switch_rtp_set_ssrc(rtp_session, 0xabcd);
		switch_rtp_set_remote_ssrc(rtp_session, 0xcdef);
		fst_xcheck(switch_rtp_get_ssrc(rtp_session) == 0xabcd, "get SSRC");
		stats = switch_rtp_get_stats(rtp_session, pool);
		fst_requires(stats);
		switch_rtp_destroy(&rtp_session);

		switch_core_destroy_memory_pool(&pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_media_fork_rejected_preread)
	{
		int mode, rejects;
		char description[64];

		for (mode = 0; mode < 3; mode++) {
			for (rejects = 0; rejects <= 3; rejects += 3) {
				snprintf(description, sizeof(description), "arrival mode=%d rejects=%d", mode, rejects);
				fst_xcheck(media_arrival_case(mode, rejects, SWITCH_FALSE), description);
			}
			/* The processed fork frame survives foreign-source rejects the same way. */
			snprintf(description, sizeof(description), "arrival mode=%d foreign rejects=3", mode);
			fst_xcheck(media_arrival_case(mode, 3, SWITCH_TRUE), description);
		}
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_media_fork_unnegotiated_triplets)
	{
		switch_call_cause_t cause;
		switch_port_t fork_port;
		switch_frame_t frame = {0};
		uint8_t packet[172], received[2048], processed[160];
		const uint8_t rejected[] = {0x80, 20, 0, 7, 0, 0, 0x7d, 0, 0x55, 0x66, 0x77, 0x88};
		size_t received_len;
		int i, j;

		fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
			NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
		switch_channel_set_variable(switch_core_session_get_channel(media_session), "read_codec", "PCMU");
		fst_requires(media_open(1));
		media_fork_fd = make_udp_sink(&fork_port);
		fst_requires(media_fork_fd >= 0);
		fst_requires(switch_rtp_fork_set(media_rtp, FORK_DIRECTION_RX, rx_host, fork_port,
			0x11223344, "start", "PCMU") == SWITCH_STATUS_SUCCESS);
		fst_requires(switch_rtp_fork_activate(media_rtp, FORK_DIRECTION_RX) == SWITCH_STATUS_SUCCESS);

		for (i = 1; i <= 6; i++) {
			if (i == 2 || i == 4) {
				for (j = 0; j < 3; j++) fst_requires(send_udp_packet(media_fd, media_port, rejected, sizeof(rejected)));
			}
			media_fork_packet(packet, (uint16_t)i);
			fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
		}
		for (i = 1; i <= 6; i++) {
			fst_requires(media_ready());
			fst_requires(media_read(&frame, SWITCH_IO_FLAG_NONE) == SWITCH_STATUS_SUCCESS);
			fst_requires(!switch_test_flag(&frame, SFF_CNG));
			media_fork_packet(packet, (uint16_t)i);
			fst_check(frame.seq == i && frame.payload == 0 && frame.timestamp == 16000 + i * 160);
			fst_requires(frame.datalen == 160);
			fst_check(memcmp(frame.data, packet + 12, 160) == 0);

			memcpy(processed, frame.data, sizeof(processed));
			processed[0] ^= 0x5a;
			frame.packet = NULL;
			frame.data = processed;
			frame.buflen = sizeof(processed);
			fst_requires(switch_core_session_set_fork_read_frame(media_session, &frame) == SWITCH_STATUS_SUCCESS);
			if (i > 1) {
				fst_requires(recv_rtp_packet(media_fork_fd, received, sizeof(received), &received_len, 1000));
				media_fork_packet(packet, (uint16_t)(i - 1));
				packet[12] ^= 0x5a;
				fst_check(received_len == sizeof(packet) && memcmp(received, packet, sizeof(packet)) == 0);
			}
		}
	}
	FST_TEST_END()
	FST_TEST_BEGIN(test_foreign_source_rejects_share_the_read_budget)
	{
		/* Datagrams from a foreign source on an established, non-adjusting session are consumed
		 * by the same bounded reject-and-reread loop as unnegotiated payload types: up to one
		 * less than the read's reject budget are skipped inside one read, the last one ends the
		 * read as an empty one, and the valid packet queued behind them is still delivered in
		 * order with its payload.
		 * Modes: 0 timerless NOBLOCK, 1 timed NOBLOCK, 2 timerless blocking, 3 timed blocking,
		 * 4 timed blocking with a jitter buffer (the pre-read drain loop). */
		const uint8_t dtls_record[] = { 22, 0xfe, 0xfd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0x7f };
		const uint8_t stun_like[] = { 0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xa4, 0x42 };
		const uint8_t unknown[] = { 0x7f, 0, 0, 0, 0, 0, 0, 0 };
		const int counts[] = { SWITCH_RTP_PVT_MAX_REJECTED_PER_READ - 1, SWITCH_RTP_PVT_MAX_REJECTED_PER_READ, SWITCH_RTP_PVT_MAX_REJECTED_PER_READ + 1 };
		uint8_t packet[172];
		switch_frame_t frame = {0};
		switch_port_t foreign_port;
		int mode, c, i, reads;
		uint16_t seq;

		for (mode = 0; mode < 5; mode++) {
			switch_bool_t noblock = mode < 2;
			switch_io_flag_t io = noblock ? SWITCH_IO_FLAG_NOBLOCK : SWITCH_IO_FLAG_NONE;

			if (mode == 4) {
				switch_call_cause_t cause;

				/* The jitter buffer needs a session. */
				fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
					NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
			}
			fst_requires(media_open(mode == 1 || mode >= 3));
			if (mode == 4) {
				fst_requires(switch_rtp_activate_jitter_buffer(media_rtp, 1, 10, 160, 8000) == SWITCH_STATUS_SUCCESS);
			}
			fst_requires(!switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ));
			media_foreign_fd = make_udp_sink(&foreign_port);
			fst_requires(media_foreign_fd >= 0);
			seq = 1;

			/* accepted first, then rejects of every kind, then accepted again */
			media_fork_packet(packet, seq);
			fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));

			for (c = 0; c < (int)(sizeof(counts) / sizeof(counts[0])) + 1; c++) {
				int count = c ? counts[c - 1] : 0;

				if (c) {
					seq++;
					for (i = 0; i < count; i++) {
						switch (i % 5) {
						case 0:
							media_fork_packet(packet, seq);
							fst_requires(send_udp_packet(media_foreign_fd, media_port, packet, sizeof(packet)));
							break;
						case 1:
							fst_requires(send_udp_packet(media_foreign_fd, media_port, dtls_record, sizeof(dtls_record)));
							break;
						case 2:
							fst_requires(send_udp_packet(media_foreign_fd, media_port, stun_like, sizeof(stun_like)));
							break;
						case 3:
							fst_requires(send_udp_packet(media_foreign_fd, media_port, unknown, sizeof(unknown)));
							break;
						default:
							/* an unnegotiated payload type from the remote shares the budget */
							media_fork_packet(packet, seq);
							packet[1] = 20;
							fst_requires(send_udp_packet(media_fd, media_port, packet, 12));
							break;
						}
					}
					media_fork_packet(packet, seq);
					fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
				}
				media_fork_packet(packet, seq);
				fst_requires(media_ready());

				if (noblock) {
					if (count >= SWITCH_RTP_PVT_MAX_REJECTED_PER_READ) {
						/* The budget ends this read empty; the valid packet stays queued. */
						fst_check(media_read(&frame, io) == SWITCH_STATUS_BREAK);
						fst_requires(media_ready());
					}
					fst_requires(media_read(&frame, io) == SWITCH_STATUS_SUCCESS);
				} else {
					if (count >= SWITCH_RTP_PVT_MAX_REJECTED_PER_READ && mode != 4) {
						/* Without a jitter buffer the budget-ended read fills this packet's slot
						 * with comfort noise, and the packet itself is then discarded as already
						 * sent: the bounded work per read costs one frame. The stream carries on
						 * with the next packet. */
						seq++;
						media_fork_packet(packet, seq);
						fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
					}
					/* Blocking reads may return comfort noise for an empty cycle first; the
					 * expected packet must follow within a few reads. */
					for (reads = 0; reads < 25; reads++) {
						fst_requires(media_read(&frame, io) == SWITCH_STATUS_SUCCESS);
						if (!switch_test_flag(&frame, SFF_CNG)) break;
					}
					fst_requires(reads < 25);
				}
				fst_check(!switch_test_flag(&frame, SFF_CNG) && frame.seq == seq && frame.payload == 0);
				fst_requires(frame.datalen == 160);
				fst_check(memcmp(frame.data, packet + 12, 160) == 0);
			}

			media_cleanup();
		}
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_jb_fill_read_ending_in_rejects_keeps_the_next_frame)
	{
		/* The jitter-buffer drain before a timed read only fills the buffer. When its last read
		 * ends empty after rejected datagrams, the buffered frame must stay for the timed read:
		 * every remote packet comes out once, in order, with a few foreign datagrams queued behind
		 * each one. */
		const uint8_t unknown[] = { 0x7f, 0, 0, 0, 0, 0, 0, 0 };
		uint8_t packet[172];
		switch_frame_t frame = {0};
		switch_port_t foreign_port;
		switch_call_cause_t cause;
		uint16_t next = 0, seq;
		int i, j, delivered = 0, gaps = 0;

		fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
			NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
		fst_requires(media_open(1));
		switch_rtp_set_max_missed_packets(media_rtp, 100000);
		fst_requires(switch_rtp_activate_jitter_buffer(media_rtp, 1, 10, 160, 8000) == SWITCH_STATUS_SUCCESS);
		media_foreign_fd = make_udp_sink(&foreign_port);
		fst_requires(media_foreign_fd >= 0);

		for (i = 0, seq = 1; i < 60; i++) {
			media_fork_packet(packet, seq++);
			fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
			for (j = 0; j < 3; j++) fst_requires(send_udp_packet(media_foreign_fd, media_port, unknown, sizeof(unknown)));
			fst_requires(media_read(&frame, SWITCH_IO_FLAG_NONE) == SWITCH_STATUS_SUCCESS);
			if (switch_test_flag(&frame, SFF_CNG) || switch_test_flag(&frame, SFF_PLC) || frame.datalen != 160) continue;
			if (next && frame.seq != next) gaps++;
			next = (uint16_t)(frame.seq + 1);
			delivered++;
		}
		/* The jitter buffer holds a frame or two back; everything else comes out. */
		fst_check(delivered >= 55);
		fst_check_int_equals(gaps, 0);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_exhausted_reject_budget_ends_the_read)
	{
		/* One public read rejects at most a budget's worth of datagrams in all its receive steps
		 * together (the jitter-buffer drain and the main read), then reads nothing more from
		 * the socket and does not wait: the rest stays queued, and the next reads take it. Timed, with and without a jitter buffer; the jitter
		 * buffer is underfilled, so its read would otherwise wait for data. */
		const int queued = SWITCH_RTP_PVT_MAX_REJECTED_PER_READ + 44;
		uint8_t packet[172];
		switch_frame_t frame = {0};
		switch_port_t foreign_port;
		switch_call_cause_t cause;
		uint32_t before, after;
		switch_time_t started;
		int jb, i, reads, got;

		for (jb = 0; jb < 2; jb++) {
			fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
				NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
			fst_requires(media_open(1));
			switch_rtp_set_max_missed_packets(media_rtp, 100000);
			if (jb) {
				fst_requires(switch_rtp_activate_jitter_buffer(media_rtp, 3, 10, 160, 8000) == SWITCH_STATUS_SUCCESS);
			}
			media_foreign_fd = make_udp_sink(&foreign_port);
			fst_requires(media_foreign_fd >= 0);
			/* One valid packet first, read: the jitter buffer now holds less than it needs. */
			media_fork_packet(packet, 1);
			fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
			fst_requires(media_ready());
			media_read(&frame, SWITCH_IO_FLAG_NONE);

			media_fork_packet(packet, 40000);
			for (i = 0; i < queued; i++) fst_requires(send_udp_packet(media_foreign_fd, media_port, packet, sizeof(packet)));
			media_fork_packet(packet, 2);
			fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
			fst_requires(media_ready());

			fst_requires(switch_rtp_pvt_get_rejected_total(media_rtp, &before) == SWITCH_STATUS_SUCCESS);
			started = switch_time_now();
			media_read(&frame, SWITCH_IO_FLAG_NONE);
			fst_requires(switch_rtp_pvt_get_rejected_total(media_rtp, &after) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(after - before, SWITCH_RTP_PVT_MAX_REJECTED_PER_READ);
			/* No wait after the budget: one timer interval and some slack, not a retry series. */
			fst_check(switch_time_now() - started < 100000);
			fst_check(!(frame.seq == 2 && frame.datalen == 160 && !switch_test_flag(&frame, SFF_CNG)));

			/* The next reads take the rest, the valid packet included: by then its slot has been
			 * played out, so it may be dropped as late, but nothing stays in the socket. */
			for (reads = 0, got = 1; reads < 5 && got; reads++) {
				int ready = 0;

				media_read(&frame, SWITCH_IO_FLAG_NONE);
				got = switch_poll(media_poll, 1, &ready, 0) == SWITCH_STATUS_SUCCESS;
			}
			fst_check(!got);
			fst_requires(switch_rtp_pvt_get_rejected_total(media_rtp, &after) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(after - before, queued);
			media_cleanup();
		}
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_exhausted_reject_budget_ends_a_datawait_read)
	{
		/* Calls wait for data (DATAWAIT): a read that came back empty goes round again. Once
		 * the read has used its reject budget it must return instead, and not keep finding
		 * the socket readable while it takes nothing from it. Timerless, timed, and timed with
		 * a jitter buffer; the next reads take what is left. */
		const int queued = SWITCH_RTP_PVT_MAX_REJECTED_PER_READ + 44;
		uint8_t packet[172];
		switch_frame_t frame = {0};
		switch_port_t foreign_port;
		switch_call_cause_t cause;
		switch_thread_t *thread;
		switch_threadattr_t *attr;
		switch_status_t status;
		read_watchdog_t w;
		uint32_t before, after;
		switch_time_t started;
		int mode, i, reads, ready;

		for (mode = 0; mode < 3; mode++) {
			fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
				NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
			fst_requires(media_open(mode > 0));
			switch_rtp_set_max_missed_packets(media_rtp, 100000);
			switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_DATAWAIT);
			if (mode == 2) {
				fst_requires(switch_rtp_activate_jitter_buffer(media_rtp, 3, 10, 160, 8000) == SWITCH_STATUS_SUCCESS);
			}
			media_foreign_fd = make_udp_sink(&foreign_port);
			fst_requires(media_foreign_fd >= 0);
			media_fork_packet(packet, 1);
			fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
			fst_requires(media_ready());
			media_read(&frame, SWITCH_IO_FLAG_NONE);

			media_fork_packet(packet, 40000);
			for (i = 0; i < queued; i++) fst_requires(send_udp_packet(media_foreign_fd, media_port, packet, sizeof(packet)));
			media_fork_packet(packet, 2);
			fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
			fst_requires(media_ready());

			memset(&w, 0, sizeof(w));
			w.rtp = media_rtp;
			switch_threadattr_create(&attr, media_pool);
			switch_thread_create(&thread, attr, read_watchdog, &w, media_pool);
			fst_requires(switch_rtp_pvt_get_rejected_total(media_rtp, &before) == SWITCH_STATUS_SUCCESS);
			started = switch_time_now();
			media_read(&frame, SWITCH_IO_FLAG_NONE);
			fst_check(!w.fired);
			fst_check(switch_time_now() - started < 100000);
			fst_requires(switch_rtp_pvt_get_rejected_total(media_rtp, &after) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(after - before, SWITCH_RTP_PVT_MAX_REJECTED_PER_READ);

			/* Take the rest without blocking: a DATAWAIT read on an empty socket waits for data. */
			for (reads = 0, ready = 1; !w.fired && reads < 5 && ready; reads++) {
				int fdr = 0;

				media_read(&frame, SWITCH_IO_FLAG_NOBLOCK);
				ready = switch_poll(media_poll, 1, &fdr, 0) == SWITCH_STATUS_SUCCESS;
			}
			w.done = 1;
			switch_thread_join(&status, thread);
			fst_check(!w.fired);
			fst_check(!ready);
			fst_requires(switch_rtp_pvt_get_rejected_total(media_rtp, &after) == SWITCH_STATUS_SUCCESS);
			fst_check_int_equals(after - before, queued);
			media_cleanup();
		}
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_rejected_sources_do_not_refresh_media_liveness)
	{
		/* Media liveness (last_media, missed_count) follows admitted datagrams only: rejected
		 * foreign RTP, RTCP, STUN, DTLS and unknown datagrams must neither refresh the media
		 * timer nor clear the missed-packet count, while accepted RTP and muxed RTCP from the
		 * remote still do. */
		const uint8_t dtls_record[] = { 22, 0xfe, 0xfd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0x7f };
		const uint8_t stun_like[] = { 0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xa4, 0x42 };
		const uint8_t unknown[] = { 0x7f, 0, 0, 0, 0, 0, 0, 0 };
		uint8_t rr[32] = { 0x81, 201, 0, 7, 0x12, 0x34, 0x56, 0x78 };
		uint8_t packet[172];
		switch_frame_t frame = {0};
		switch_rtp_pvt_receive_result_t result;
		switch_time_t last_media, before;
		uint32_t missed, missed_before;
		switch_port_t foreign_port;
		switch_call_cause_t cause;

		fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
			NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
		fst_requires(media_open(0));
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_RTCP_MUX);
		fst_requires(switch_rtp_activate_rtcp(media_rtp, -1, media_port, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS);
		switch_rtp_set_media_timeout(media_rtp, 60000);
		switch_rtp_set_max_missed_packets(media_rtp, 100000);
		fst_requires(!switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ));
		media_foreign_fd = make_udp_sink(&foreign_port);
		fst_requires(media_foreign_fd >= 0);

		fst_requires(switch_rtp_pvt_get_media_liveness(media_rtp, &before, &missed_before) == SWITCH_STATUS_SUCCESS);
		fst_requires(before > 0);
		media_wait_for_clock(before);
		fst_requires(switch_micro_time_now() > before);

		media_fork_packet(packet, 1);
		fst_requires(send_udp_packet(media_foreign_fd, media_port, packet, sizeof(packet)));
		fst_requires(send_udp_packet(media_foreign_fd, media_port, rr, sizeof(rr)));
		fst_requires(send_udp_packet(media_foreign_fd, media_port, dtls_record, sizeof(dtls_record)));
		fst_requires(send_udp_packet(media_foreign_fd, media_port, stun_like, sizeof(stun_like)));
		fst_requires(send_udp_packet(media_foreign_fd, media_port, unknown, sizeof(unknown)));
		fst_requires(media_ready());
		fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
		fst_check(result.rejected == 5);
		fst_check(result.bytes == 0);
		fst_requires(switch_rtp_pvt_get_media_liveness(media_rtp, &last_media, &missed) == SWITCH_STATUS_SUCCESS);
		fst_check(last_media == before);

		/* Accepted RTP from the remote refreshes the timer. */
		fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
		fst_requires(media_ready());
		fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
		fst_check(result.rejected == 0 && result.has_rtp);
		fst_requires(switch_rtp_pvt_get_media_liveness(media_rtp, &last_media, &missed) == SWITCH_STATUS_SUCCESS);
		fst_check(last_media > before);

		/* Accepted muxed RTCP from the remote is still activity. */
		before = last_media;
		media_wait_for_clock(before);
		fst_requires(send_udp_packet(media_fd, media_port, rr, sizeof(rr)));
		fst_requires(media_ready());
		fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
		fst_check(result.rejected == 0 && result.has_rtcp);
		fst_requires(switch_rtp_pvt_get_media_liveness(media_rtp, &last_media, &missed) == SWITCH_STATUS_SUCCESS);
		fst_check(last_media > before);

		/* RTP from the remote that a payload check then discards is still activity. */
		before = last_media;
		media_wait_for_clock(before);
		media_fork_packet(packet, 2);
		packet[1] = 20;
		fst_requires(send_udp_packet(media_fd, media_port, packet, 12));
		fst_requires(media_ready());
		switch_rtp_pvt_receive_once(media_rtp, 200, &result);
		fst_check(result.bytes == 0);
		fst_requires(switch_rtp_pvt_get_media_liveness(media_rtp, &last_media, &missed) == SWITCH_STATUS_SUCCESS);
		fst_check(last_media > before);
		media_cleanup();

		/* Missed packets (no media timeout set): a timed read that only rejects counts as a
		 * miss, and only accepted RTP clears the count. */
		fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
			NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
		fst_requires(media_open(1));
		switch_rtp_set_max_missed_packets(media_rtp, 100000);
		media_foreign_fd = make_udp_sink(&foreign_port);
		fst_requires(media_foreign_fd >= 0);
		media_read(&frame, SWITCH_IO_FLAG_NONE);
		fst_requires(switch_rtp_pvt_get_media_liveness(media_rtp, &last_media, &missed_before) == SWITCH_STATUS_SUCCESS);
		media_fork_packet(packet, 1);
		fst_requires(send_udp_packet(media_foreign_fd, media_port, packet, sizeof(packet)));
		fst_requires(media_ready());
		media_read(&frame, SWITCH_IO_FLAG_NONE);
		fst_requires(switch_rtp_pvt_get_media_liveness(media_rtp, &last_media, &missed) == SWITCH_STATUS_SUCCESS);
		fst_check(missed > missed_before);
		fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
		fst_requires(media_ready());
		media_read(&frame, SWITCH_IO_FLAG_NONE);
		fst_requires(switch_rtp_pvt_get_media_liveness(media_rtp, &last_media, &missed) == SWITCH_STATUS_SUCCESS);
		fst_check(missed == 0);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_audio_dropped_during_dtmf_still_refreshes_media_liveness)
	{
		/* With the RFC 2833 workaround on, audio from the remote that arrives during an active
		 * DTMF event is dropped after source admission. It is still media activity. */
		uint8_t dtmf[16] = { 0x80, 101, 0, 1, 0, 0, 0x3e, 0x80, 0x11, 0x22, 0x33, 0x44, 1, 0x0a, 0, 0xa0 };
		uint8_t packet[172];
		switch_frame_t frame = {0};
		switch_time_t last_media, before;
		uint32_t missed;
		switch_call_cause_t cause;

		fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
			NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
		fst_requires(media_open(1));
		switch_rtp_set_telephony_recv_event(media_rtp, 101);
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_IGNORE_RTP_DURING_DTMF);
		switch_rtp_set_media_timeout(media_rtp, 60000);
		switch_rtp_set_max_missed_packets(media_rtp, 100000);

		/* DTMF start (event 1, no end bit) at ts 16000 */
		fst_requires(send_udp_packet(media_fd, media_port, dtmf, sizeof(dtmf)));
		fst_requires(media_ready());
		media_read(&frame, SWITCH_IO_FLAG_NONE);
		fst_requires(switch_rtp_pvt_get_media_liveness(media_rtp, &before, &missed) == SWITCH_STATUS_SUCCESS);
		media_wait_for_clock(before);
		fst_requires(switch_micro_time_now() > before);

		/* audio 40 ms into the event: dropped by the workaround */
		media_fork_packet(packet, 2);
		fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
		fst_requires(media_ready());
		media_read(&frame, SWITCH_IO_FLAG_NONE);
		fst_check(!(frame.seq == 2 && frame.datalen == 160));
		fst_requires(switch_rtp_pvt_get_media_liveness(media_rtp, &last_media, &missed) == SWITCH_STATUS_SUCCESS);
		fst_check(last_media > before);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_flushed_foreign_datagrams_do_not_refresh_media_liveness)
	{
		/* A flush drains the socket without source admission. Foreign datagrams it drains must
		 * not refresh the media timer: send more than one read's reject budget, so the read
		 * rejects a budget's worth and the flush drains the rest. */
		const uint8_t unknown[] = { 0x7f, 0, 0, 0, 0, 0, 0, 0 };
		uint8_t packet[172];
		switch_frame_t frame = {0};
		switch_time_t last_media, before;
		uint32_t missed;
		switch_port_t foreign_port;
		switch_call_cause_t cause;
		int i;

		fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
			NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
		fst_requires(media_open(1));
		switch_rtp_set_media_timeout(media_rtp, 60000);
		switch_rtp_set_max_missed_packets(media_rtp, 100000);
		media_foreign_fd = make_udp_sink(&foreign_port);
		fst_requires(media_foreign_fd >= 0);
		fst_requires(switch_rtp_pvt_get_media_liveness(media_rtp, &before, &missed) == SWITCH_STATUS_SUCCESS);
		media_wait_for_clock(before);
		fst_requires(switch_micro_time_now() > before);

		media_fork_packet(packet, 1);
		for (i = 0; i < SWITCH_RTP_PVT_MAX_REJECTED_PER_READ + 10; i++) {
			fst_requires(send_udp_packet(media_foreign_fd, media_port, i & 1 ? unknown : packet,
				i & 1 ? sizeof(unknown) : sizeof(packet)));
		}
		fst_requires(media_ready());
		switch_rtp_flush(media_rtp);
		media_read(&frame, SWITCH_IO_FLAG_NONE);
		fst_check(!switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_FLUSH));
		fst_requires(switch_rtp_pvt_get_media_liveness(media_rtp, &last_media, &missed) == SWITCH_STATUS_SUCCESS);
		fst_check(last_media == before);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_media_timeout_fires_during_sustained_rejection)
	{
		/* A call whose only inbound traffic is rejected foreign RTP must still reach its media
		 * timeout. Control: the same reads with RTP from the remote do not time out. */
		uint8_t packet[172];
		switch_frame_t frame = {0};
		switch_port_t foreign_port;
		switch_call_cause_t cause;
		switch_time_t start;
		int legit, reads;

		for (legit = 0; legit < 2; legit++) {
			switch_channel_t *channel;
			switch_bool_t timed_out = SWITCH_FALSE;

			fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
				NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
			channel = switch_core_session_get_channel(media_session);
			fst_requires(media_open(1));
			switch_rtp_set_media_timeout(media_rtp, 200);
			switch_rtp_set_max_missed_packets(media_rtp, 100000);
			media_foreign_fd = make_udp_sink(&foreign_port);
			fst_requires(media_foreign_fd >= 0);

			start = switch_micro_time_now();
			for (reads = 0; reads < 50 && !timed_out; reads++) {
				media_fork_packet(packet, (uint16_t)(reads + 1));
				fst_requires(send_udp_packet(legit ? media_fd : media_foreign_fd, media_port, packet, sizeof(packet)));
				fst_requires(media_ready());
				media_read(&frame, SWITCH_IO_FLAG_NONE);
				timed_out = switch_channel_get_cause(channel) == SWITCH_CAUSE_MEDIA_TIMEOUT;
			}
			if (legit) {
				fst_check(!timed_out);
				fst_check(reads == 50);
			} else {
				fst_check(timed_out);
				fst_check(switch_micro_time_now() - start >= 200000);
			}
			media_cleanup();
		}
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_foreign_srtp_never_reaches_unprotect)
	{
		/* SRTP from a rejected foreign source must never reach unprotect: it must not count as an
		 * SRTP error (nor end the call under hangup-on-error), must not take a replay-window slot
		 * of a packet the remote later sends, and must not reset the error count of the remote's
		 * own failures. Corrupt SRTP from the remote still counts and still ends the call. Run
		 * with plain keys and with MKI. */
		switch_rtp_pvt_receive_result_t result;
		srtp_test_peer_t peer;
		switch_channel_t *channel;
		switch_port_t foreign_port;
		switch_call_cause_t cause;
		uint8_t buf[256];
		int mki, i, batch, len;
		uint32_t rejected;

		for (mki = 0; mki < 2; mki++) {
			fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
				NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
			channel = switch_core_session_get_channel(media_session);
			/* Timed, as calls run: on a timerless (blocking) session a failed unprotect from the
			 * remote waits in recvfrom for the next datagram. */
			fst_requires(media_open(1));
			switch_rtp_set_max_missed_packets(media_rtp, 100000);
			switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_SRTP_HANGUP_ON_ERROR);
			fst_requires(!switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ));
			fst_requires(srtp_test_peer_init(&peer, mki));
			media_foreign_fd = make_udp_sink(&foreign_port);
			fst_requires(media_foreign_fd >= 0);

			/* Valid SRTP from the remote decrypts: the oracle sees the plaintext length. */
			fst_requires((len = srtp_test_rtp(&peer, 1, SWITCH_FALSE, buf)) > 172);
			fst_requires(send_udp_packet(media_fd, media_port, buf, len));
			fst_requires(media_ready());
			fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
			fst_check(result.rejected == 0 && result.has_rtp && result.bytes == 172);
			fst_check(media_srtp_errors() == 0);

			/* More foreign corrupt SRTP than the hangup limit: no error counted, call up. */
			rejected = 0;
			for (batch = 0; batch < 11; batch++) {
				for (i = 0; i < 10; i++) {
					fst_requires((len = srtp_test_rtp(&peer, (uint16_t)(100 + batch * 10 + i), SWITCH_TRUE, buf)) > 0);
					fst_requires(send_udp_packet(media_foreign_fd, media_port, buf, len));
				}
				fst_requires(media_ready());
				fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
				rejected += result.rejected;
			}
			fst_check(rejected == 110);
			fst_check(media_srtp_errors() == 0);
			fst_check(switch_channel_up(channel));

			/* A foreign copy of a valid packet is rejected before unprotect, so the remote's own
			 * copy still decrypts afterwards. */
			fst_requires((len = srtp_test_rtp(&peer, 2, SWITCH_FALSE, buf)) > 172);
			fst_requires(send_udp_packet(media_foreign_fd, media_port, buf, len));
			fst_requires(media_ready());
			fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
			fst_check(result.rejected == 1 && result.bytes == 0);
			fst_requires(send_udp_packet(media_fd, media_port, buf, len));
			fst_requires(media_ready());
			fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
			fst_check(result.rejected == 0 && result.bytes == 172);
			fst_check(media_srtp_errors() == 0);

			/* Control: replay protection is live, so a second copy from the remote fails and counts. */
			fst_requires(send_udp_packet(media_fd, media_port, buf, len));
			fst_requires(media_ready());
			fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
			fst_check(result.bytes == 0);
			fst_check(media_srtp_errors() == 1);
			fst_requires((len = srtp_test_rtp(&peer, 3, SWITCH_FALSE, buf)) > 172);
			fst_requires(send_udp_packet(media_fd, media_port, buf, len));
			fst_requires(media_ready());
			fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
			fst_check(result.bytes == 172);
			fst_check(media_srtp_errors() == 0);

			/* 99 corrupt packets from the remote count; a valid foreign packet does not reset the
			 * count, and the remote's 100th failure ends the call. */
			for (batch = 0; batch < 11; batch++) {
				for (i = 0; i < 9; i++) {
					fst_requires((len = srtp_test_rtp(&peer, (uint16_t)(300 + batch * 9 + i), SWITCH_TRUE, buf)) > 0);
					fst_requires(send_udp_packet(media_fd, media_port, buf, len));
				}
				fst_requires(media_ready());
				fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
			}
			fst_check(media_srtp_errors() == 99);
			fst_check(switch_channel_up(channel));
			fst_requires((len = srtp_test_rtp(&peer, 500, SWITCH_FALSE, buf)) > 172);
			fst_requires(send_udp_packet(media_foreign_fd, media_port, buf, len));
			fst_requires(media_ready());
			fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
			fst_check(result.rejected == 1);
			fst_check(media_srtp_errors() == 99);
			fst_requires((len = srtp_test_rtp(&peer, 501, SWITCH_TRUE, buf)) > 0);
			fst_requires(send_udp_packet(media_fd, media_port, buf, len));
			fst_requires(media_ready());
			switch_rtp_pvt_receive_once(media_rtp, 200, &result);
			fst_check(media_srtp_errors() == 100);
			fst_check(switch_channel_get_cause(channel) == SWITCH_CAUSE_SRTP_READ_ERROR);

			media_cleanup();
		}
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_foreign_srtcp_never_reaches_unprotect)
	{
		/* Muxed SRTCP from a rejected foreign source must never reach unprotect: a foreign copy
		 * of a valid packet must not take the replay-window slot of the remote's own copy. Run
		 * with plain keys and with MKI. */
		switch_rtp_pvt_receive_result_t result;
		srtp_test_peer_t peer;
		switch_port_t foreign_port;
		switch_call_cause_t cause;
		uint8_t buf[256];
		int mki, len;

		for (mki = 0; mki < 2; mki++) {
			fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
				NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
			fst_requires(media_open(0));
			switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_RTCP_MUX);
			fst_requires(switch_rtp_activate_rtcp(media_rtp, -1, media_port, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS);
			switch_rtp_set_max_missed_packets(media_rtp, 100000);
			fst_requires(!switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ));
			fst_requires(srtp_test_peer_init(&peer, mki));
			media_foreign_fd = make_udp_sink(&foreign_port);
			fst_requires(media_foreign_fd >= 0);

			fst_requires((len = srtp_test_rtcp(&peer, buf)) > 32);
			fst_requires(send_udp_packet(media_foreign_fd, media_port, buf, len));
			fst_requires(media_ready());
			fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
			fst_check(result.rejected == 1 && result.bytes == 0);

			fst_requires(send_udp_packet(media_fd, media_port, buf, len));
			fst_requires(media_ready());
			fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
			fst_check(result.rejected == 0 && result.has_rtcp && result.bytes == 32);

			/* Control: a second copy from the remote fails the replay check, so unprotect leaves
			 * the packet at its protected length. */
			fst_requires(send_udp_packet(media_fd, media_port, buf, len));
			fst_requires(media_ready());
			fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
			fst_check(result.has_rtcp && result.bytes == (switch_size_t)len);
			fst_check(media_srtp_errors() == 0);

			media_cleanup();
		}
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_inject_dos_accepted_media_skips_maintenance)
	{
		/* Ordinary media with no rejected traffic does no rate maintenance (no clock read, no
		 * window work); a rejected datagram opens it for the reads that follow. */
		switch_rtp_pvt_receive_result_t result;
		switch_rtp_pvt_inject_dos_state_t state;
		uint8_t packet[172];
		uint32_t runs;
		uint16_t seq;

		fst_requires(dos_open(SWITCH_FALSE));
		runs = dos_state(SWITCH_RTP_PVT_INJECT_DOS_RTP).maintenance_runs;
		for (seq = 1; seq <= 50; seq++) {
			media_fork_packet(packet, seq);
			fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
			fst_requires(media_ready());
			fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
			fst_check(result.bytes == sizeof(packet) && result.rejected == 0);
		}
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_RTP);
		fst_check(state.maintenance_runs == runs);
		fst_check(!state.maintain && state.count == 0 && state.window_start == 0);

		/* Control: one foreign packet runs maintenance in its own read and in the next one. */
		media_fork_packet(packet, 51);
		fst_requires(send_udp_packet(media_foreign_fd, media_port, packet, sizeof(packet)));
		fst_requires(media_ready());
		fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
		fst_check(result.rejected == 1);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_RTP);
		fst_check(state.maintenance_runs == runs + 1);
		fst_check(state.maintain && state.count == 1 && state.window_start != 0);
		fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
		fst_requires(media_ready());
		fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
		fst_check(result.bytes == sizeof(packet) && result.rejected == 0);
		fst_check(dos_state(SWITCH_RTP_PVT_INJECT_DOS_RTP).maintenance_runs == runs + 2);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_inject_dos_reject_only_traffic_windows_and_alerts)
	{
		/* With nothing but rejected traffic, the receive path still opens the one-second window
		 * and raises the alert; the window closes on the second boundary, not before; a quiet
		 * window clears the rate and then maintenance stops. The receive path's maintenance
		 * clock is pinned, so scheduling delay cannot cross a boundary. */
		switch_rtp_pvt_inject_dos_state_t state;
		switch_time_t opened, alerted;
		uint32_t runs;

		fst_requires(dos_open(SWITCH_FALSE));
		opened = switch_micro_time_now();
		fst_requires(switch_rtp_pvt_pin_inject_dos_clock(media_rtp, opened) == SWITCH_STATUS_SUCCESS);
		fst_check(dos_send_foreign(dos_unknown, sizeof(dos_unknown), 260) == 260);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN);
		fst_check(state.count == 260 && state.pps == 260 && state.first_window);
		fst_check(state.window_start == opened);
		fst_check(state.last_alert == opened);
		alerted = opened;
		fst_check(dos_state(SWITCH_RTP_PVT_INJECT_DOS_RTP).count == 0);

		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, opened + 999999) == SWITCH_STATUS_SUCCESS);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN);
		fst_check(state.count == 260 && state.first_window && state.window_start == opened);
		fst_check(state.last_alert == alerted);

		/* Second boundary: the window closes, and the alert repeats one second after the last. */
		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, alerted + 1000000) == SWITCH_STATUS_SUCCESS);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN);
		fst_check(state.count == 0 && state.pps == 260 && !state.first_window);
		fst_check(state.window_start == alerted + 1000000);
		fst_check(state.last_alert == alerted + 1000000);

		/* Within the rate limit: no second alert for the same second. */
		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, alerted + 1999999) == SWITCH_STATUS_SUCCESS);
		fst_check(dos_state(SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN).last_alert == alerted + 1000000);

		/* A quiet window clears the rate; the next pass finds every category idle. */
		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, alerted + 2000000) == SWITCH_STATUS_SUCCESS);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN);
		fst_check(state.count == 0 && state.pps == 0 && state.maintain);
		fst_check(state.last_alert == alerted + 1000000);
		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, alerted + 2000001) == SWITCH_STATUS_SUCCESS);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN);
		fst_check(!state.maintain && state.window_start == 0);
		runs = state.maintenance_runs;
		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, alerted + 3000000) == SWITCH_STATUS_SUCCESS);
		fst_check(dos_state(SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN).maintenance_runs == runs);

		/* The next rejected datagram starts a new first window. */
		fst_requires(switch_rtp_pvt_pin_inject_dos_clock(media_rtp, opened + 5000000) == SWITCH_STATUS_SUCCESS);
		fst_check(dos_send_foreign(dos_unknown, sizeof(dos_unknown), 1) == 1);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN);
		fst_check(state.count == 1 && state.pps == 1 && state.first_window && state.maintain);
		fst_check(state.window_start == opened + 5000000);
		fst_check(state.last_alert == alerted + 1000000);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_inject_dos_category_alert_thresholds)
	{
		/* Each category raises its alert only above its own threshold. */
		static const struct {
			switch_rtp_pvt_inject_dos_category_t category;
			const uint8_t *datagram;
			size_t len;
			uint32_t threshold;
		} cases[] = {
			{ SWITCH_RTP_PVT_INJECT_DOS_RTP, NULL, 172, 40000 },
			{ SWITCH_RTP_PVT_INJECT_DOS_RTCP, dos_rtcp, sizeof(dos_rtcp), 250 },
			{ SWITCH_RTP_PVT_INJECT_DOS_DTLS, dos_dtls, sizeof(dos_dtls), 250 },
			{ SWITCH_RTP_PVT_INJECT_DOS_STUN, dos_stun, sizeof(dos_stun), 250 },
			{ SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN, dos_unknown, sizeof(dos_unknown), 250 }
		};
		switch_rtp_pvt_inject_dos_state_t state;
		uint8_t packet[172];
		size_t i;

		fst_requires(dos_open(SWITCH_TRUE));
		fst_requires(switch_rtp_pvt_pin_inject_dos_clock(media_rtp, switch_micro_time_now()) == SWITCH_STATUS_SUCCESS);
		media_fork_packet(packet, 7);
		for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
			const uint8_t *datagram = cases[i].datagram ? cases[i].datagram : packet;
			switch_time_t opened;

			fst_check(dos_send_foreign(datagram, cases[i].len, 1) == 1);
			state = dos_state(cases[i].category);
			fst_check(state.count == 1 && state.first_window && state.last_alert == 0);
			opened = state.window_start;
			fst_requires(opened != 0);

			fst_requires(switch_rtp_pvt_set_inject_dos_count(media_rtp, cases[i].category, cases[i].threshold) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, opened + 1) == SWITCH_STATUS_SUCCESS);
			state = dos_state(cases[i].category);
			fst_check(state.pps == cases[i].threshold && state.last_alert == 0);

			fst_requires(switch_rtp_pvt_set_inject_dos_count(media_rtp, cases[i].category, cases[i].threshold + 1) == SWITCH_STATUS_SUCCESS);
			fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, opened + 2) == SWITCH_STATUS_SUCCESS);
			state = dos_state(cases[i].category);
			fst_check(state.pps == cases[i].threshold + 1 && state.last_alert == opened + 2);
		}
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_inject_dos_maintained_when_receive_retries_run_out)
	{
		/* A read that counts a rejected datagram and then runs out of retries (here on audio
		 * dropped during an active DTMF event) still services the counters before it returns. */
		uint8_t dtmf[16] = { 0x80, 101, 0, 1, 0, 0, 0x3e, 0x80, 0x11, 0x22, 0x33, 0x44, 1, 0x0a, 0, 0xa0 };
		switch_rtp_pvt_receive_result_t result;
		switch_rtp_pvt_inject_dos_state_t state;
		switch_call_cause_t cause;
		switch_port_t foreign_port;
		switch_time_t pinned;
		switch_frame_t frame;
		uint8_t packet[172];
		uint32_t runs;
		uint16_t seq;

		fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
			NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
		fst_requires(media_open(1));
		switch_rtp_set_telephony_recv_event(media_rtp, 101);
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_IGNORE_RTP_DURING_DTMF);
		switch_rtp_set_max_missed_packets(media_rtp, 100000);
		media_foreign_fd = make_udp_sink(&foreign_port);
		fst_requires(media_foreign_fd >= 0);
		pinned = switch_micro_time_now();
		fst_requires(switch_rtp_pvt_pin_inject_dos_clock(media_rtp, pinned) == SWITCH_STATUS_SUCCESS);

		/* DTMF start (event 1, no end bit) at ts 16000 */
		fst_requires(send_udp_packet(media_fd, media_port, dtmf, sizeof(dtmf)));
		fst_requires(media_ready());
		media_read(&frame, SWITCH_IO_FLAG_NONE);
		runs = dos_state(SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN).maintenance_runs;

		/* One reject, then 20 audio packets dropped during the event: the read retries 20
		 * times and gives up. */
		fst_requires(send_udp_packet(media_foreign_fd, media_port, dos_unknown, sizeof(dos_unknown)));
		for (seq = 2; seq < 22; seq++) {
			media_fork_packet(packet, seq);
			fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
		}
		fst_requires(media_ready());
		fst_requires(switch_rtp_pvt_receive_once(media_rtp, 200, &result) == SWITCH_STATUS_SUCCESS);
		fst_check(result.status == SWITCH_STATUS_BREAK);
		fst_check(result.rejected == 1);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN);
		fst_check(state.count == 1 && state.first_window);
		fst_check(state.window_start == pinned);
		fst_check(state.maintenance_runs == runs + 1);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_inject_dos_counter_saturates)
	{
		switch_rtp_pvt_inject_dos_state_t state;

		fst_requires(dos_open(SWITCH_FALSE));
		fst_requires(switch_rtp_pvt_pin_inject_dos_clock(media_rtp, switch_micro_time_now()) == SWITCH_STATUS_SUCCESS);
		fst_check(dos_send_foreign(dos_unknown, sizeof(dos_unknown), 1) == 1);
		fst_requires(switch_rtp_pvt_set_inject_dos_count(media_rtp, SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN, UINT32_MAX - 1) == SWITCH_STATUS_SUCCESS);
		fst_check(dos_send_foreign(dos_unknown, sizeof(dos_unknown), 3) == 3);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN);
		fst_check(state.count == UINT32_MAX && state.pps == UINT32_MAX && state.first_window);
		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, state.window_start + 1000000) == SWITCH_STATUS_SUCCESS);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_UNKNOWN);
		fst_check(state.count == 0 && state.pps == UINT32_MAX && !state.first_window);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_inject_dos_unknown_stun_rate_follows_its_window)
	{
		/* With ICE, STUN from a tuple not on the candidate list is admitted while its rate is
		 * under 500 per second. Within the first window the rate follows the count; a full
		 * window's rate keeps throttling for the next window only. */
		static ice_t ice_params;
		switch_rtp_pvt_inject_dos_state_t state;
		switch_call_cause_t cause;
		switch_time_t opened;

		fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
			NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
		fst_requires(dos_open(SWITCH_FALSE));
		memset(&ice_params, 0, sizeof(ice_params));
		ice_params.cand_idx[IPR_RTP] = 1;
		ice_params.cands[0][IPR_RTP].component_id = 1;
		ice_params.cands[0][IPR_RTP].transport = (char *)"udp";
		ice_params.cands[0][IPR_RTP].priority = 2000000000U;
		ice_params.cands[0][IPR_RTP].con_addr = (char *)tx_host;
		ice_params.cands[0][IPR_RTP].con_port = 9;
		ice_params.cands[0][IPR_RTP].cand_type = (char *)"host";
		ice_params.cands[0][IPR_RTP].ready = 1;
		fst_requires(switch_rtp_activate_ice(media_rtp, "localUfrag", "remoteUfrag", "test-local-ice-password",
			"test-remote-ice-password", IPR_RTP, ICE_VANILLA, &ice_params) == SWITCH_STATUS_SUCCESS);

		opened = switch_micro_time_now();
		fst_requires(switch_rtp_pvt_pin_inject_dos_clock(media_rtp, opened) == SWITCH_STATUS_SUCCESS);
		fst_check(dos_send_foreign(dos_stun, sizeof(dos_stun), 520) == 21);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_STUN);
		fst_check(state.count == 520 && state.pps == 520 && state.first_window);
		fst_check(state.window_start == opened);

		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, opened + 1000000) == SWITCH_STATUS_SUCCESS);
		fst_requires(switch_rtp_pvt_pin_inject_dos_clock(media_rtp, opened + 1000000) == SWITCH_STATUS_SUCCESS);
		fst_check(dos_send_foreign(dos_stun, sizeof(dos_stun), 1) == 1);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_STUN);
		fst_check(state.count == 1 && state.pps == 520 && !state.first_window);

		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, opened + 2000000) == SWITCH_STATUS_SUCCESS);
		fst_requires(switch_rtp_pvt_pin_inject_dos_clock(media_rtp, opened + 2000000) == SWITCH_STATUS_SUCCESS);
		fst_check(dos_send_foreign(dos_stun, sizeof(dos_stun), 1) == 0);
		state = dos_state(SWITCH_RTP_PVT_INJECT_DOS_STUN);
		fst_check(state.count == 1 && state.pps == 1);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_auto_adj_sources_allocated_at_creation_when_enabled)
	{
		/* The table exists only when the opt-in threshold is valid at creation; with it off the
		 * learning check is not reachable. */
		switch_rtp_pvt_auto_adj_state_t state;
		switch_bool_t reject;

		fst_requires(learn_open(NULL));
		state = learn_state();
		fst_check(!state.available && state.tracked == 0);
		fst_check(switch_rtp_pvt_auto_adj_check_at(media_rtp, "198.18.0.1", 1000000, &reject) == SWITCH_STATUS_FALSE);
		media_cleanup();

		fst_requires(learn_open("4"));
		fst_check(!learn_state().available);
		media_cleanup();

		fst_requires(learn_open("5"));
		state = learn_state();
		fst_check(state.available && state.tracked == 0 && state.untracked == 0 && state.tombstones == 0);
		fst_check(state.capacity == 256 && state.slots == 1024 && state.probes == 8 && state.expire_per_step == 8);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_auto_adj_sources_full_table_rejects_new_and_keeps_counters)
	{
		/* At capacity a new source is rejected and counted as untracked; no tracked source is
		 * evicted, and tracked sources keep counting against the threshold. */
		const switch_time_t t0 = 1000000000;
		switch_rtp_pvt_auto_adj_state_t state;
		uint32_t used;
		char host[32], first[32];
		int pppt = 0, i;

		fst_requires(learn_open("5"));
		used = learn_fill(0, t0);
		state = learn_state();
		fst_check(state.tracked == state.capacity);
		/* Probe exhaustion below capacity is rare at this load. */
		fst_check(used - state.capacity == state.untracked && state.untracked < 8);

		fst_check(learn_check(learn_host(host, sizeof(host), 100000), t0) == 1);
		state = learn_state();
		fst_check(state.tracked == state.capacity && state.untracked == used - state.capacity + 1);
		fst_check(switch_rtp_pvt_get_auto_adj_source(media_rtp, host, NULL, NULL) == SWITCH_STATUS_NOTFOUND);

		/* The first host tracked is still there and still counted: rejected from the fifth packet
		 * in one ptime, as before. */
		for (i = 0; i < (int)used; i++) {
			if (switch_rtp_pvt_get_auto_adj_source(media_rtp, learn_host(first, sizeof(first), i), NULL, NULL) == SWITCH_STATUS_SUCCESS) break;
		}
		fst_requires(i < (int)used);
		fst_check(learn_check(first, t0) == 0);
		fst_check(learn_check(first, t0) == 0);
		fst_check(learn_check(first, t0) == 0);
		fst_check(switch_rtp_pvt_get_auto_adj_source(media_rtp, first, &pppt, NULL) == SWITCH_STATUS_SUCCESS && pppt == 4);
		fst_check(learn_check(first, t0) == 1);
		fst_check(learn_state().tracked == learn_state().capacity);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_auto_adj_sources_probe_limit_and_collisions)
	{
		/* Sources sharing a home slot fill its probe span; one more is rejected while the table
		 * still has room. Expiring one in the middle leaves the later ones reachable with their
		 * counters, and its slot is reused. */
		const switch_time_t t0 = 1000000000;
		char hosts[9][32];
		uint32_t home = 0, slot, i;
		int found = 0, pppt[9], after;
		switch_rtp_pvt_auto_adj_state_t state;

		fst_requires(learn_open("5"));
		fst_requires(switch_rtp_pvt_get_auto_adj_home_slot(media_rtp, learn_host(hosts[0], sizeof(hosts[0]), 0), &home) == SWITCH_STATUS_SUCCESS);
		found = 1;
		for (i = 1; i < 1 << 17 && found < 9; i++) {
			learn_host(hosts[found], sizeof(hosts[found]), i);
			if (switch_rtp_pvt_get_auto_adj_home_slot(media_rtp, hosts[found], &slot) == SWITCH_STATUS_SUCCESS && slot == home) found++;
		}
		fst_requires(found == 9);

		for (i = 0; i < 8; i++) {
			fst_check(learn_check(hosts[i], t0) == 0);
			fst_check(learn_check(hosts[i], t0) == 0);
		}
		fst_check(learn_state().tracked == 8);
		fst_check(learn_check(hosts[8], t0) == 1);
		state = learn_state();
		fst_check(state.tracked == 8 && state.untracked == 1);

		/* Refresh all but the fourth, then expire it alone. */
		for (i = 0; i < 8; i++) {
			if (i != 3) fst_check(learn_check(hosts[i], t0 + 4000000) == 0);
			pppt[i] = -1;
			switch_rtp_pvt_get_auto_adj_source(media_rtp, hosts[i], &pppt[i], NULL);
		}
		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, t0 + 5000001) == SWITCH_STATUS_SUCCESS);
		state = learn_state();
		fst_check(state.tracked == 7 && state.tombstones == 1);
		fst_check(switch_rtp_pvt_get_auto_adj_source(media_rtp, hosts[3], NULL, NULL) == SWITCH_STATUS_NOTFOUND);
		for (i = 4; i < 8; i++) {
			after = -1;
			fst_check(switch_rtp_pvt_get_auto_adj_source(media_rtp, hosts[i], &after, NULL) == SWITCH_STATUS_SUCCESS);
			fst_check(after == pppt[i]);
		}

		fst_check(learn_check(hosts[8], t0 + 5000001) == 0);
		state = learn_state();
		fst_check(state.tracked == 8 && state.tombstones == 0 && state.untracked == 1);

		/* Everything expires; the span is left with no tombstones. */
		for (i = 0; i < 4; i++) {
			fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, t0 + 20000000) == SWITCH_STATUS_SUCCESS);
		}
		state = learn_state();
		fst_check(state.tracked == 0 && state.tombstones == 0);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_auto_adj_sources_probe_wraps_at_the_last_slot)
	{
		/* Sources homed on the last slot continue from slot 0: a removed entry at the end leaves
		 * the wrapped ones reachable, its slot is reused, and full expiry leaves no tombstones. */
		const switch_time_t t0 = 1000000000;
		char hosts[9][32];
		uint32_t last, slot, i;
		int found = 0, pppt[9], after;
		switch_rtp_pvt_auto_adj_state_t state;

		fst_requires(learn_open("5"));
		last = learn_state().slots - 1;
		for (i = 0; i < 1 << 17 && found < 9; i++) {
			learn_host(hosts[found], sizeof(hosts[found]), i);
			if (switch_rtp_pvt_get_auto_adj_home_slot(media_rtp, hosts[found], &slot) == SWITCH_STATUS_SUCCESS && slot == last) found++;
		}
		fst_requires(found == 9);

		for (i = 0; i < 8; i++) {
			fst_check(learn_check(hosts[i], t0) == 0);
			fst_check(learn_check(hosts[i], t0) == 0);
		}
		fst_check(learn_check(hosts[8], t0) == 1);
		state = learn_state();
		fst_check(state.tracked == 8 && state.untracked == 1);

		/* The first one sits on the last slot; expire it alone. */
		for (i = 1; i < 8; i++) {
			fst_check(learn_check(hosts[i], t0 + 4000000) == 0);
			pppt[i] = -1;
			switch_rtp_pvt_get_auto_adj_source(media_rtp, hosts[i], &pppt[i], NULL);
		}
		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, t0 + 5000001) == SWITCH_STATUS_SUCCESS);
		state = learn_state();
		fst_check(state.tracked == 7 && state.tombstones == 1);
		fst_check(switch_rtp_pvt_get_auto_adj_source(media_rtp, hosts[0], NULL, NULL) == SWITCH_STATUS_NOTFOUND);
		for (i = 1; i < 8; i++) {
			after = -1;
			fst_check(switch_rtp_pvt_get_auto_adj_source(media_rtp, hosts[i], &after, NULL) == SWITCH_STATUS_SUCCESS);
			fst_check(after == pppt[i]);
		}

		fst_check(learn_check(hosts[8], t0 + 5000001) == 0);
		state = learn_state();
		fst_check(state.tracked == 8 && state.tombstones == 0 && state.untracked == 1);

		for (i = 0; i < 2; i++) {
			fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, t0 + 20000000) == SWITCH_STATUS_SUCCESS);
		}
		state = learn_state();
		fst_check(state.tracked == 0 && state.tombstones == 0);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_auto_adj_sources_expiry_is_bounded_per_step)
	{
		/* Expiry removes at most eight sources per maintenance pass, oldest first, with an age
		 * limit set by occupancy at the start of the pass: half a second when full, five seconds
		 * at a sixteenth of capacity or less. Maintenance stops once nothing is tracked. */
		const switch_time_t t0 = 1000000000;
		switch_rtp_pvt_auto_adj_state_t state;
		switch_rtp_pvt_inject_dos_state_t dos;
		char host[32], fresh[32];
		uint32_t runs;
		int i;

		fst_requires(learn_open("5"));
		learn_fill(0, t0);
		state = learn_state();
		fst_requires(state.tracked == state.capacity);
		fst_check(state.age_limit == 500000);

		/* A source seen later outlives the others. */
		learn_host(fresh, sizeof(fresh), 0);
		for (i = 0; switch_rtp_pvt_get_auto_adj_source(media_rtp, fresh, NULL, NULL) != SWITCH_STATUS_SUCCESS; i++) {
			learn_host(fresh, sizeof(fresh), (uint32_t)i + 1);
		}
		fst_check(learn_check(fresh, t0 + 400000) == 0);
		fst_check(switch_rtp_pvt_get_auto_adj_source(media_rtp, fresh, NULL, NULL) == SWITCH_STATUS_SUCCESS);

		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, t0 + 500000) == SWITCH_STATUS_SUCCESS);
		fst_check(learn_state().tracked == state.capacity);
		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, t0 + 500001) == SWITCH_STATUS_SUCCESS);
		fst_check(learn_state().tracked == state.capacity - 8);
		/* At 248 tracked the limit is longer, so the same age no longer expires. */
		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, t0 + 500001) == SWITCH_STATUS_SUCCESS);
		fst_check(learn_state().tracked == state.capacity - 8);

		/* Past every age limit, eight per pass until only the refreshed source is left. */
		fst_check(learn_check(fresh, t0 + 3000000) == 0);
		for (i = 0; i < 40 && learn_state().tracked > 1; i++) {
			uint32_t before = learn_state().tracked;

			fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, t0 + 5500000) == SWITCH_STATUS_SUCCESS);
			fst_check(before - learn_state().tracked == (before - 1 < 8 ? before - 1 : 8));
		}
		state = learn_state();
		fst_check(i == 31 && state.tracked == 1 && state.age_limit == 5000000);
		fst_check(switch_rtp_pvt_get_auto_adj_source(media_rtp, fresh, NULL, NULL) == SWITCH_STATUS_SUCCESS);

		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, t0 + 3000000 + 5000000) == SWITCH_STATUS_SUCCESS);
		fst_check(learn_state().tracked == 1);
		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, t0 + 3000000 + 5000001) == SWITCH_STATUS_SUCCESS);
		state = learn_state();
		fst_check(state.tracked == 0);

		dos = dos_state(SWITCH_RTP_PVT_INJECT_DOS_RTP);
		runs = dos.maintenance_runs;
		fst_requires(switch_rtp_pvt_inject_dos_tick_at(media_rtp, t0 + 9000000) == SWITCH_STATUS_SUCCESS);
		fst_check(dos_state(SWITCH_RTP_PVT_INJECT_DOS_RTP).maintenance_runs == runs);
		fst_check(learn_check(learn_host(host, sizeof(host), 99999), t0 + 9000000) == 0);
		fst_check(learn_state().tracked == 1);

		/* Tombstones a full table leaves behind are reused: it fills to capacity again. */
		fst_check(learn_fill(110000, t0 + 9000000) > 0);
		state = learn_state();
		fst_check(state.tracked == state.capacity);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_auto_adj_sources_churn_reuses_storage)
	{
		/* Thousands of short-lived sources go through the same fixed storage: every one is
		 * tracked, and expiry leaves no tombstones behind. */
		const switch_time_t t0 = 1000000000;
		switch_rtp_pvt_auto_adj_state_t state;
		char host[32];
		int i, admitted = 0;

		fst_requires(learn_open("5"));
		for (i = 0; i < 5000; i++) {
			switch_time_t now = t0 + (switch_time_t)i * 6000000;

			if (learn_check(learn_host(host, sizeof(host), (uint32_t)i), now) == 0) admitted++;
			switch_rtp_pvt_inject_dos_tick_at(media_rtp, now + 5000001);
		}
		state = learn_state();
		fst_check(admitted == 5000);
		fst_check(state.tracked == 0 && state.untracked == 0 && state.tombstones == 0);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_auto_adj_sources_receive_path)
	{
		/* Real datagrams while learning: a non-advertised source is rejected from the fifth packet
		 * in one ptime; the advertised address is never tracked; with the table unavailable a
		 * non-advertised source is rejected rather than admitted uncounted. */
		switch_rtp_pvt_auto_adj_state_t state;
		uint16_t seq = 1;
		int pppt = 0;

		fst_requires(learn_open("5"));
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ);
		fst_requires(switch_rtp_pvt_pin_inject_dos_clock(media_rtp, 1000000000) == SWITCH_STATUS_SUCCESS);
		media_learn_fd[0] = make_udp_socket_at("127.0.0.2");
		media_learn_fd[1] = make_udp_socket_at("127.0.0.3");
		fst_requires(media_learn_fd[0] >= 0 && media_learn_fd[1] >= 0);

		fst_check(learn_send(media_learn_fd[0], 6, &seq) == 2);
		fst_check(switch_rtp_pvt_get_auto_adj_source(media_rtp, "127.0.0.2", &pppt, NULL) == SWITCH_STATUS_SUCCESS && pppt == 6);

		fst_check(learn_send(media_foreign_fd, 10, &seq) == 0);
		fst_check(switch_rtp_pvt_get_auto_adj_source(media_rtp, "127.0.0.1", NULL, NULL) == SWITCH_STATUS_NOTFOUND);
		fst_check(learn_state().tracked == 1);

		fst_requires(switch_rtp_pvt_drop_auto_adj_table(media_rtp) == SWITCH_STATUS_SUCCESS);
		fst_check(learn_send(media_learn_fd[1], 1, &seq) == 1);
		state = learn_state();
		fst_check(!state.available && state.untracked == 1);

		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_auto_adj_config_threshold_values)
	{
		/* Only 0 or a whole number in [5, 65535] is taken; anything else leaves the check off. */
		static const struct {
			const char *value;
			uint32_t threshold;
		} cases[] = {
			{ NULL, 0 }, { "", 0 }, { "0", 0 }, { "4", 0 }, { "5", 5 }, { "65535", 65535 },
			{ "65536", 0 }, { "-5", 0 }, { "+5", 0 }, { " 5", 0 }, { "5 ", 0 }, { "5.9", 0 },
			{ "5x", 0 }, { "0x10", 0 }, { "4294967301", 0 }, { "99999999999999999999999", 0 }
		};
		switch_rtp_pvt_auto_adj_state_t state;
		size_t i;

		fst_requires(learn_open("65536"));
		state = learn_state();
		fst_check(state.threshold == 0 && !state.available);
		fst_check(learn_check("198.18.0.1", 1000000) == -1);

		for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
			fst_requires(learn_reconfigure("rtp_packet_not_advertised_reject_threshold", cases[i].value, SWITCH_FALSE));
			state = learn_state();
			fst_check_int_equals(state.threshold, cases[i].threshold);
			fst_check(state.available == (cases[i].threshold ? SWITCH_TRUE : SWITCH_FALSE));
			fst_check(state.tracked == 0 && state.untracked == 0);
		}
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_auto_adj_config_wait_for_advertised_values)
	{
		/* Milliseconds in [0, UINT32_MAX / 1000], stored in microseconds; anything else is off. */
		static const struct {
			const char *value;
			uint32_t us;
		} cases[] = {
			{ NULL, 0 }, { "0", 0 }, { "1", 1000 }, { "250", 250000 }, { "4294967", 4294967000U },
			{ "4294968", 0 }, { "-1", 0 }, { "1.5", 0 }, { "250ms", 0 }, { "99999999999", 0 }
		};
		size_t i;

		fst_requires(learn_open(NULL));
		for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
			fst_requires(learn_reconfigure("rtp_auto_adjustment_wait_for_advertised_ms", cases[i].value, SWITCH_FALSE));
			fst_check_int_equals(learn_state().wait_for_advertised_us, cases[i].us);
		}
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_auto_adj_config_without_channel)
	{
		/* A session created without a channel has both settings off and no table. */
		switch_rtp_pvt_auto_adj_state_t state;

		fst_requires(dos_open(SWITCH_FALSE));
		state = learn_state();
		fst_check(state.threshold == 0 && state.wait_for_advertised_us == 0 && !state.available);
		fst_check(state.ptime_us == 20000);
		fst_check(learn_check("198.18.0.1", 1000000) == -1);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_auto_adj_config_table_failure_rejects)
	{
		/* An enabled threshold whose table could not be set up keeps the threshold and rejects
		 * every untracked source instead of admitting it. */
		switch_rtp_pvt_auto_adj_state_t state;

		fst_requires(learn_open("5"));
		fst_requires(learn_reconfigure("rtp_packet_not_advertised_reject_threshold", "5", SWITCH_TRUE));
		state = learn_state();
		fst_check(state.threshold == 5 && !state.available);
		fst_check(learn_check("198.18.0.1", 1000000) == 1);
		fst_check(learn_check("198.18.0.2", 1000001) == 1);
		fst_check_int_equals(learn_state().untracked, 2);

		fst_requires(learn_reconfigure("rtp_packet_not_advertised_reject_threshold", "5", SWITCH_FALSE));
		state = learn_state();
		fst_check(state.threshold == 5 && state.available && state.untracked == 0);
		fst_check(learn_check("198.18.0.1", 1000000) == 0);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_auto_adj_ptime_in_microseconds)
	{
		/* The per-ptime window is the packet time in microseconds whichever unit the session was
		 * created with: five packets 1 ms apart inside one 20 ms window reach the threshold. */
		const switch_time_t t0 = 1000000000;
		switch_rtp_pvt_auto_adj_state_t state;
		int pass, i;

		for (pass = 0; pass < 2; pass++) {
			media_ms_ptime = pass;
			fst_requires(learn_open("5"));
			state = learn_state();
			fst_check_int_equals(state.ptime_us, 20000);
			fst_check(state.available && state.threshold == 5);

			for (i = 0; i < 4; i++) {
				fst_check(learn_check("198.18.0.1", t0 + i * 1000) == 0);
			}
			fst_check(learn_check("198.18.0.1", t0 + 4 * 1000) == 1);
			media_cleanup();
		}

		/* An interval change passes microseconds even on a session created with milliseconds, as
		 * switch_core_media_set_codec does: 31 ms apart is one packet per 30 ms window. */
		media_ms_ptime = 1;
		fst_requires(learn_open("5"));
		fst_requires(switch_rtp_change_interval(media_rtp, 30000, 240) == SWITCH_STATUS_SUCCESS);
		fst_check_int_equals(learn_state().ptime_us, 30000);
		for (i = 0; i < 8; i++) {
			fst_check(learn_check("198.18.0.2", t0 + i * 31000) == 0);
		}
		for (i = 0; i < 4; i++) {
			fst_check(learn_check("198.18.0.3", t0 + i * 1000) == 0);
		}
		fst_check(learn_check("198.18.0.3", t0 + 4 * 1000) == 1);

		/* The age-limit floor is four packet times of the new interval. */
		fst_requires(switch_rtp_change_interval(media_rtp, 2000000, 16000) == SWITCH_STATUS_SUCCESS);
		state = learn_state();
		fst_check(state.ptime_us == 2000000 && state.age_limit == 8000000);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_adjust_order_legacy_modes)
	{
		/* Both opt-ins off (no channel, so the default count of 10): the legacy count still decides. The tenth datagram from a new
		 * source moves the target and closes the window, the ninth does not, in each read mode
		 * the learning step now runs before: comfort noise, marker bits (whose read-buffer
		 * flush runs after learning), marker bits on a BUNDLE session, proxy media and text. */
		enum { PLAIN, CN, MARKER, BUNDLE_MARKER, PROXY, TEXT, MODES };
		uint16_t seq = 1;
		int mode;

		for (mode = 0; mode < MODES; mode++) {
			fst_requires(dos_open(SWITCH_FALSE));
			if (mode == PROXY) switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_PROXY_MEDIA);
			if (mode == TEXT) switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_TEXT);
			if (mode == BUNDLE_MARKER) switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_BUNDLE_ACCEPT_ANY_PT);
			fst_requires(adj_open_window(&seq));
			media_learn_fd[0] = make_udp_socket_at("127.0.0.2");
			fst_requires(media_learn_fd[0] >= 0);

			fst_requires(adj_send_rtp(media_learn_fd[0], 9, &seq, mode == CN ? 13 : 0, mode == MARKER || mode == BUNDLE_MARKER));
			fst_check(adj_target_is("127.0.0.1"));
			fst_check(switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ));
			fst_requires(adj_send_rtp(media_learn_fd[0], 1, &seq, mode == CN ? 13 : 0, mode == MARKER || mode == BUNDLE_MARKER));
			fst_check(adj_target_is("127.0.0.2"));
			fst_check(!switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ));
			media_cleanup();
		}
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_adjust_order_flush_short_and_break)
	{
		/* Learning runs on the datagram just read, before a pending flush drains the socket:
		 * the datagram read when the flush runs counts (an intentional change from the order
		 * before, where the flush ran first and the datagram did not count). Datagrams shorter
		 * than 5 bytes and muxed RTCP never count; after a break the tenth still moves the target. A short
		 * datagram makes a blocking read wait for the next one, so a full packet is always
		 * queued behind it. On audio a datagram under 12 bytes ends the read before learning. */
		const uint8_t short_rtp[] = { 0x80, 0, 0, 1 };
		uint8_t packet[172];
		uint16_t seq = 1;
		switch_frame_t frame;

		fst_requires(dos_open(SWITCH_FALSE));
		fst_requires(adj_open_window(&seq));
		media_learn_fd[0] = make_udp_socket_at("127.0.0.2");
		fst_requires(media_learn_fd[0] >= 0);

		fst_requires(adj_send_rtp(media_learn_fd[0], 8, &seq, 0, SWITCH_FALSE));
		fst_requires(send_udp_packet(media_learn_fd[0], media_port, short_rtp, sizeof(short_rtp)));
		fst_requires(send_udp_packet(media_learn_fd[0], media_port, short_rtp, sizeof(short_rtp)));
		adj_rtp_packet(packet, &seq, 0, SWITCH_FALSE);
		fst_requires(adj_send_read(media_learn_fd[0], packet, sizeof(packet)));
		fst_check(adj_target_is("127.0.0.1"));
		fst_check(switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ));

		switch_rtp_flush(media_rtp);
		fst_requires(adj_send_rtp(media_learn_fd[0], 1, &seq, 0, SWITCH_FALSE));
		fst_check(!switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_FLUSH));
		fst_check(adj_target_is("127.0.0.2"));
		media_cleanup();

		/* The same on proxy media, where the size check that ends an audio read does not apply:
		 * eight full, two short and the ninth full leave the target. */
		fst_requires(dos_open(SWITCH_FALSE));
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_PROXY_MEDIA);
		fst_requires(adj_open_window(&seq));
		media_learn_fd[0] = make_udp_socket_at("127.0.0.2");
		fst_requires(media_learn_fd[0] >= 0);
		fst_requires(adj_send_rtp(media_learn_fd[0], 8, &seq, 0, SWITCH_FALSE));
		fst_requires(send_udp_packet(media_learn_fd[0], media_port, short_rtp, sizeof(short_rtp)));
		fst_requires(send_udp_packet(media_learn_fd[0], media_port, short_rtp, sizeof(short_rtp)));
		adj_rtp_packet(packet, &seq, 0, SWITCH_FALSE);
		fst_requires(adj_send_read(media_learn_fd[0], packet, sizeof(packet)));
		fst_check(adj_target_is("127.0.0.1"));
		fst_requires(adj_send_rtp(media_learn_fd[0], 1, &seq, 0, SWITCH_FALSE));
		fst_check(adj_target_is("127.0.0.2"));
		media_cleanup();

		/* The same on UDPTL, which takes any datagram: eight, two short and the ninth leave the
		 * target, the tenth moves it. */
		fst_requires(dos_open(SWITCH_FALSE));
		fst_requires(adj_open_window(&seq));
		fst_requires(switch_rtp_udptl_mode(media_rtp) == SWITCH_STATUS_SUCCESS);
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ);
		media_learn_fd[0] = make_udp_socket_at("127.0.0.2");
		fst_requires(media_learn_fd[0] >= 0);
		fst_requires(adj_send_udptl(media_learn_fd[0], 8));
		fst_requires(send_udp_packet(media_learn_fd[0], media_port, short_rtp, sizeof(short_rtp)));
		fst_requires(send_udp_packet(media_learn_fd[0], media_port, short_rtp, sizeof(short_rtp)));
		fst_requires(adj_send_udptl(media_learn_fd[0], 1));
		fst_check(adj_target_is("127.0.0.1"));
		fst_requires(adj_send_udptl(media_learn_fd[0], 1));
		fst_check(adj_target_is("127.0.0.2"));
		media_cleanup();

		/* Muxed RTCP from the new source is handled before the learning step and never counts:
		 * eight RTP, two RTCP and the ninth RTP leave the target; the tenth RTP moves it. */
		fst_requires(learn_open(NULL));
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_RTCP_MUX);
		fst_requires(switch_rtp_activate_rtcp(media_rtp, -1, media_port, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS);
		fst_requires(adj_open_window(&seq));
		media_learn_fd[0] = make_udp_socket_at("127.0.0.2");
		fst_requires(media_learn_fd[0] >= 0);
		fst_requires(adj_send_rtp(media_learn_fd[0], 8, &seq, 0, SWITCH_FALSE));
		fst_requires(send_udp_packet(media_learn_fd[0], media_port, dos_rtcp, sizeof(dos_rtcp)));
		fst_requires(send_udp_packet(media_learn_fd[0], media_port, dos_rtcp, sizeof(dos_rtcp)));
		adj_rtp_packet(packet, &seq, 0, SWITCH_FALSE);
		fst_requires(adj_send_read(media_learn_fd[0], packet, sizeof(packet)));
		fst_check(adj_target_is("127.0.0.1"));
		fst_requires(adj_send_rtp(media_learn_fd[0], 1, &seq, 0, SWITCH_FALSE));
		fst_check(adj_target_is("127.0.0.2"));
		media_cleanup();

		/* Break: nine counted, then the break's wake-up datagram and the tenth packet. */
		fst_requires(dos_open(SWITCH_FALSE));
		fst_requires(adj_open_window(&seq));
		media_learn_fd[0] = make_udp_socket_at("127.0.0.2");
		fst_requires(media_learn_fd[0] >= 0);
		fst_requires(adj_send_rtp(media_learn_fd[0], 9, &seq, 0, SWITCH_FALSE));
		fst_check(adj_target_is("127.0.0.1"));
		switch_rtp_break(media_rtp);
		adj_rtp_packet(packet, &seq, 0, SWITCH_FALSE);
		fst_requires(adj_send_read(media_learn_fd[0], packet, sizeof(packet)));
		if (!adj_target_is("127.0.0.2")) media_read(&frame, SWITCH_IO_FLAG_NOBLOCK);
		fst_check(adj_target_is("127.0.0.2"));
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_adjust_wait_for_advertised_follows_the_datagram)
	{
		/* With the wait on, whether a datagram comes from the advertised address is decided
		 * from the source the learning step moves to. A new source moves the target only at the
		 * count and keeps the window open; the advertised address from a new port moves it back
		 * at once and closes the window. */
		uint16_t seq = 1;
		switch_port_t port;
		int fd;

		fst_requires(learn_open(NULL));
		fst_requires(learn_reconfigure("rtp_auto_adjustment_wait_for_advertised_ms", "5000", SWITCH_FALSE));
		fst_requires(adj_open_window(&seq));
		media_learn_fd[0] = make_udp_socket_at("127.0.0.2");
		media_learn_fd[1] = make_udp_sink(&port);
		fst_requires(media_learn_fd[0] >= 0 && media_learn_fd[1] >= 0);

		fst_requires(adj_send_rtp(media_learn_fd[0], 9, &seq, 0, SWITCH_FALSE));
		fst_check(adj_target_is("127.0.0.1"));
		fst_requires(adj_send_rtp(media_learn_fd[0], 1, &seq, 0, SWITCH_FALSE));
		fst_check(adj_target_is("127.0.0.2"));
		fst_check(switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ));

		fst_requires(adj_send_rtp(media_learn_fd[1], 1, &seq, 0, SWITCH_FALSE));
		fst_check(adj_target_is("127.0.0.1"));
		fst_check_int_equals(switch_rtp_get_eff_remote_port(media_rtp), port);
		fst_check(!switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ));
		media_cleanup();

		/* Fax: after a switch to UDPTL the window reopens, as a T.38 re-INVITE does. The
		 * advertised address sent the last RTP datagram; a single UDPTL datagram from a new
		 * source is still one count, not an advertised-address match. */
		fst_requires(learn_open(NULL));
		fst_requires(learn_reconfigure("rtp_auto_adjustment_wait_for_advertised_ms", "5000", SWITCH_FALSE));
		fst_requires(adj_open_window(&seq));
		fst_requires(adj_send_rtp(media_fd, 1, &seq, 0, SWITCH_FALSE));
		fst_check(!switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ));
		fst_requires(switch_rtp_udptl_mode(media_rtp) == SWITCH_STATUS_SUCCESS);
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ);
		fd = make_udp_socket_at("127.0.0.2");
		media_learn_fd[0] = fd;
		fst_requires(fd >= 0);
		fst_requires(adj_send_udptl(fd, 1));
		fst_check(adj_target_is("127.0.0.1"));
		fst_check(switch_rtp_test_flag(media_rtp, SWITCH_RTP_FLAG_AUTOADJ));
		/* The datagrams are counted: the tenth from the same source moves the target. */
		fst_requires(adj_send_udptl(fd, 8));
		fst_check(adj_target_is("127.0.0.1"));
		fst_requires(adj_send_udptl(fd, 1));
		fst_check(adj_target_is("127.0.0.2"));
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_jb_drain_reject_budget_keeps_the_returned_report)
	{
		/* The jitter-buffer drain stops after one read's worth of rejects, but only after the
		 * packet the last read returned is handled: a receiver report queued right behind the
		 * last reject of the budget must still be processed, not dropped by the main read that
		 * follows. */
		const uint8_t unknown[] = { 0x7f, 0, 0, 0, 0, 0, 0, 0 };
		uint8_t packet[172];
		uint8_t rr[32] = { 0x81, 201, 0, 7, 0x12, 0x34, 0x56, 0x78 };
		uint32_t report_ssrc;
		switch_frame_t frame = {0};
		switch_rtcp_frame_t report;
		switch_port_t foreign_port;
		int i, reads, observed = 0;
		switch_call_cause_t cause;

		fst_requires(switch_ivr_originate(NULL, &media_session, &cause, "null/+15553334444", 2,
			NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS);
		fst_requires(media_open(1));
		switch_rtp_set_flag(media_rtp, SWITCH_RTP_FLAG_RTCP_MUX);
		fst_requires(switch_rtp_activate_rtcp(media_rtp, -1, media_port, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS);
		fst_requires(switch_rtp_activate_jitter_buffer(media_rtp, 1, 10, 160, 8000) == SWITCH_STATUS_SUCCESS);
		media_foreign_fd = make_udp_sink(&foreign_port);
		fst_requires(media_foreign_fd >= 0);
		report_ssrc = htonl(switch_rtp_get_ssrc(media_rtp));
		memcpy(rr + 8, &report_ssrc, sizeof(report_ssrc));

		for (i = 0; i < SWITCH_RTP_PVT_MAX_REJECTED_PER_READ - 1; i++) fst_requires(send_udp_packet(media_foreign_fd, media_port, unknown, sizeof(unknown)));
		media_fork_packet(packet, 1);
		fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
		fst_requires(send_udp_packet(media_foreign_fd, media_port, unknown, sizeof(unknown)));
		fst_requires(send_udp_packet(media_fd, media_port, rr, sizeof(rr)));
		fst_requires(media_ready());

		for (reads = 0; reads < 10 && !observed; reads++) {
			media_read(&frame, SWITCH_IO_FLAG_NONE);
			memset(&report, 0, sizeof(report));
			if (switch_rtcp_zerocopy_read_frame(media_rtp, &report) == SWITCH_STATUS_SUCCESS &&
				report.report_count && report.reports[0].ssrc == switch_rtp_get_ssrc(media_rtp)) {
				observed = 1;
			}
		}
		fst_check(observed);
		media_cleanup();
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_unnegotiated_payload_controls)
	{
		uint8_t packet[172];
		switch_frame_t frame = {0};
		int mode, i;

		for (mode = 0; mode < 2; mode++) {
			fst_requires(media_open(mode));
			media_fork_packet(packet, 1);
			packet[1] = 20;
			for (i = 0; i < 3; i++) fst_requires(send_udp_packet(media_fd, media_port, packet, 12));
			fst_requires(media_ready());
			fst_check(media_read(&frame, SWITCH_IO_FLAG_NOBLOCK) == SWITCH_STATUS_BREAK);
			/* Exhaust the discard budget, then read the remaining audio. */
			for (i = 0; i < SWITCH_RTP_PVT_MAX_REJECTED_PER_READ + 4; i++) fst_requires(send_udp_packet(media_fd, media_port, packet, 12));
			media_fork_packet(packet, 1);
			fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
			fst_requires(media_ready());
			fst_check(media_read(&frame, SWITCH_IO_FLAG_NOBLOCK) == SWITCH_STATUS_BREAK);
			fst_requires(media_ready());
			fst_requires(media_read(&frame, SWITCH_IO_FLAG_NOBLOCK) == SWITCH_STATUS_SUCCESS);
			fst_check(!switch_test_flag(&frame, SFF_CNG) && frame.seq == 1 && frame.payload == 0);
			fst_requires(frame.datalen == 160);
			fst_check(memcmp(frame.data, packet + 12, 160) == 0);

			for (i = 0; i < 2; i++) {
				switch_payload_t cn_pt = i ? 98 : 13;
				uint32_t speech_ts = htonl(16000 + (uint32_t)(4 + i * 2) * 160);
				switch_rtp_set_cng_pt(media_rtp, cn_pt);
				media_fork_packet(packet, (uint16_t)(2 + i * 2));
				packet[1] = cn_pt;
				packet[12] = 0x41;
				packet[13] = 0;
				fst_requires(send_udp_packet(media_fd, media_port, packet, 14));
				media_fork_packet(packet, (uint16_t)(3 + i * 2));
				/* Skip the timestamp already emitted by the CN path. */
				memcpy(packet + 4, &speech_ts, sizeof(speech_ts));
				fst_requires(send_udp_packet(media_fd, media_port, packet, sizeof(packet)));
				fst_requires(media_ready());
				fst_requires(media_read(&frame, SWITCH_IO_FLAG_NOBLOCK) == SWITCH_STATUS_SUCCESS);
				fst_check(switch_test_flag(&frame, SFF_CNG) && frame.payload == cn_pt && frame.datalen == 2);
				fst_requires(media_ready());
				fst_requires(media_read(&frame, SWITCH_IO_FLAG_NOBLOCK) == SWITCH_STATUS_SUCCESS);
				fst_check(!switch_test_flag(&frame, SFF_CNG) && frame.payload == 0 && frame.seq == 3 + i * 2);
				fst_requires(frame.datalen == 160);
				fst_check(memcmp(frame.data, packet + 12, 160) == 0);
			}
			media_cleanup();
		}
	}
	FST_TEST_END()
	FST_TEST_BEGIN(test_session_with_rtp)
	{
		switch_core_session_t *session = NULL;
		switch_channel_t *channel = NULL;
		switch_status_t status;
		switch_call_cause_t cause;

		switch_core_new_memory_pool(&pool);

		status = switch_ivr_originate(NULL, &session, &cause, "null/+15553334444", 2, NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL);
		fst_requires(session);
		fst_check(status == SWITCH_STATUS_SUCCESS);

		channel = switch_core_session_get_channel(session);
		fst_requires(channel);

		switch_core_memory_pool_set_data(pool, "__session", session);
		session = switch_core_memory_pool_get_data(pool, "__session");
		fst_requires(session);
		rtp_session = switch_rtp_new(rx_host, rx_port, tx_host, tx_port, TEST_PT, 8000, 20 * 1000, flags, "soft", &err, pool);
		fst_xcheck(rtp_session != NULL, "switch_rtp_new()");
		fst_requires(switch_rtp_ready(rtp_session));
		switch_rtp_activate_rtcp(rtp_session, 5, rx_port + 1, 0);
		switch_rtp_set_default_payload(rtp_session, TEST_PT);
		switch_core_media_set_rtp_session(session, SWITCH_MEDIA_TYPE_AUDIO, rtp_session);
		channel = switch_core_session_get_channel(session);
		fst_requires(channel);
		session = switch_rtp_get_core_session(rtp_session);
		fst_requires(session);
		status = switch_rtp_activate_jitter_buffer(rtp_session, 1, 10, 80, 8000);
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "switch_rtp_activate_jitter_buffer()");
		status = switch_rtp_debug_jitter_buffer(rtp_session, "debug");
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "switch_rtp_debug_jitter_buffer()");
		fst_requires(switch_rtp_get_jitter_buffer(rtp_session));
		status = switch_rtp_pause_jitter_buffer(rtp_session, SWITCH_TRUE);
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "switch_rtp_pause_jitter_buffer()");
		status = switch_rtp_deactivate_jitter_buffer(rtp_session);
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "switch_rtp_deactivate_jitter_buffer()");

		switch_rtp_destroy(&rtp_session);
		switch_core_session_rwunlock(session);
		switch_core_destroy_memory_pool(&pool);
	}
	FST_TEST_END()
	FST_TEST_BEGIN(test_send_rtcp_event_audio)
	{
		switch_core_session_t *session = NULL;
		switch_channel_t *channel = NULL;
		switch_status_t status;
		switch_call_cause_t cause;
		switch_stream_handle_t stream = { 0 };
		const unsigned char packet[]="\x80\x00\xcd\x15\xfd\x86\x00\x00\x61\x5a\xe1\x37";
		uint32_t plen = 12;
		char rpacket[SWITCH_RECOMMENDED_BUFFER_SIZE];
		switch_payload_t pt = { 0 };
		switch_frame_flag_t frameflags = { 0 };
		static switch_port_t audio_rx_port = 1234;
		switch_media_handle_t *media_handle;
		switch_core_media_params_t *mparams;
		char *r_sdp;
		uint8_t match = 0, p = 0;
		struct sockaddr_in sin;
		socklen_t len = sizeof(sin);
		int x;
		struct sockaddr_in servaddr_rtp;
		int sockfd_rtp;
		struct hostent *server;
		int ret;
		switch_frame_t *read_frame, *write_frame;

		switch_event_bind("", SWITCH_EVENT_ALL, SWITCH_EVENT_SUBCLASS_ANY, send_rtcp_event_handler, NULL);

		status = switch_ivr_originate(NULL, &session, &cause, "null/+15553334444", 2, NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL);
		fst_requires(session);
		fst_check(status == SWITCH_STATUS_SUCCESS);

		channel = switch_core_session_get_channel(session);
		fst_requires(channel);
		mparams  = switch_core_session_alloc(session, sizeof(switch_core_media_params_t));
		mparams->num_codecs = 1;
		mparams->inbound_codec_string = switch_core_session_strdup(session, "PCMU");
		mparams->outbound_codec_string = switch_core_session_strdup(session, "PCMU");
		mparams->rtpip = switch_core_session_strdup(session, (char *)rx_host);

		status = switch_media_handle_create(&media_handle, session, mparams);
		fst_requires(status == SWITCH_STATUS_SUCCESS);

		switch_channel_set_variable(channel, "absolute_codec_string", "PCMU");
		switch_channel_set_variable(channel, "fire_rtcp_events", "true");
		switch_channel_set_variable(channel, "send_silence_when_idle", "-1");

		switch_channel_set_variable(channel, SWITCH_LOCAL_MEDIA_IP_VARIABLE, rx_host);
		switch_channel_set_variable_printf(channel, SWITCH_LOCAL_MEDIA_PORT_VARIABLE, "%d", audio_rx_port);

		r_sdp = switch_core_session_sprintf(session,
		"v=0\n"
		"o=FreeSWITCH 1632033305 1632033306 IN IP4 %s\n"
		"s=-\n"
		"c=IN IP4 %s\n"
		"t=0 0\n"
		"m=audio 11114 RTP/AVP 0 101\n"
		"a=rtpmap:0 PCMU/8000\n"
		"a=rtpmap:101 telephone-event/8000\n"
		"a=rtcp:11115\n",
		tx_host, tx_host);

		switch_core_media_prepare_codecs(session, SWITCH_FALSE);

		match = switch_core_media_negotiate_sdp(session, r_sdp, &p, SDP_OFFER);
		fst_requires(match == 1);

		status = switch_core_media_choose_ports(session, SWITCH_TRUE, SWITCH_FALSE);
		fst_requires(status == SWITCH_STATUS_SUCCESS);

		status = switch_core_media_activate_rtp(session);
		fst_requires(status == SWITCH_STATUS_SUCCESS);

		switch_core_media_set_rtp_flag(session, SWITCH_MEDIA_TYPE_AUDIO, SWITCH_RTP_FLAG_DEBUG_RTP_READ);
		switch_core_media_set_rtp_flag(session, SWITCH_MEDIA_TYPE_AUDIO, SWITCH_RTP_FLAG_DEBUG_RTP_WRITE);
		switch_core_media_set_rtp_flag(session, SWITCH_MEDIA_TYPE_AUDIO, SWITCH_RTP_FLAG_AUDIO_FIRE_SEND_RTCP_EVENT);
		switch_core_media_set_rtp_flag(session, SWITCH_MEDIA_TYPE_AUDIO, SWITCH_RTP_FLAG_ENABLE_RTCP);


		switch_frame_alloc(&write_frame, SWITCH_RECOMMENDED_BUFFER_SIZE);
		write_frame->codec = switch_core_session_get_write_codec(session);

		SWITCH_STANDARD_STREAM(stream);
		switch_api_execute("fsctl", "debug_level 9", session, &stream);
		switch_safe_free(stream.data);

		if ((sockfd_rtp = socket(AF_INET, SOCK_DGRAM, 0)) < 0) {
			perror("socket creation failed");
			fst_requires(0); /*exit*/
		}

		memset(&servaddr_rtp, 0, sizeof(servaddr_rtp));

		servaddr_rtp.sin_family = AF_INET;
		servaddr_rtp.sin_port = htons(audio_rx_port);
		server = gethostbyname(rx_host);
		memcpy((char *)&servaddr_rtp.sin_addr.s_addr, (char *)server->h_addr, server->h_length);

		/*get local UDP port (tx side) to trick FS into accepting our packets*/
		ret = sendto(sockfd_rtp, NULL, 0, MSG_CONFIRM, (const struct sockaddr *) &servaddr_rtp, sizeof(servaddr_rtp));
		if (ret < 0){
			perror("sendto");
			fst_requires(0);
		}

		rtp_session = switch_core_media_get_rtp_session(session, SWITCH_MEDIA_TYPE_AUDIO);
		len = sizeof(sin);
		if (getsockname(sockfd_rtp, (struct sockaddr *)&sin, &len) == -1) {
			perror("getsockname");
			fst_requires(0);
		} else {
			switch_rtp_set_remote_address(rtp_session, tx_host, ntohs(sin.sin_port), 0, SWITCH_FALSE, &err);
			switch_rtp_reset(rtp_session);
		}

		write_frame->datalen = plen;
		memcpy(write_frame->data, &packet, plen);

		switch_rtp_clear_flag(rtp_session, SWITCH_RTP_FLAG_PAUSE);

		for (x = 0; x < 3; x++) {

			switch_rtp_write_frame(rtp_session, write_frame);  /* rtp_session->stats.rtcp.sent_pkt_count++; */

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Sent RTP. Packet size = [%u]\n", plen);
			ret = sendto(sockfd_rtp, (const char *) &packet, plen, MSG_CONFIRM, (const struct sockaddr *) &servaddr_rtp, sizeof(servaddr_rtp));
			if (ret < 0){
				perror("sendto");
				fst_requires(0);
			}

			status = switch_rtp_read(rtp_session, (void *)&rpacket, &plen, &pt, &frameflags, io_flags);
			fst_requires(status == SWITCH_STATUS_SUCCESS);
			plen = 12;
			if (pt == SWITCH_RTP_CNG_PAYLOAD /*timeout*/) continue;

			status = switch_core_session_read_frame(session, &read_frame, frameflags, 0);
			fst_requires(status == SWITCH_STATUS_SUCCESS);
		}
		switch_sleep(3000 * 1000);

		fst_requires(send_rtcp_test_success);
		switch_channel_hangup(channel, SWITCH_CAUSE_NORMAL_CLEARING);

		if (write_frame) switch_frame_free(&write_frame);

		switch_rtp_destroy(&rtp_session);

		switch_media_handle_destroy(session);

		switch_core_session_rwunlock(session);
	}
	FST_TEST_END()
	/* DTX: forwarded SIDs (far-end ts) with generated fill (ts 0) between them */
	FST_TEST_BEGIN(test_forwarded_and_generated_audio_frames_keep_rtp_timestamps_monotonic)
	{
		uint32_t in[24], out[24];
		uint8_t m[24];
		int i;

		for (i = 0; i < 24; i++) in[i] = (i % 8 == 0) ? 0x40000000 + (uint32_t) i * 160 : 0;
		fst_requires(write_raw_audio_ts(in, NULL, 24, out, m));
		for (i = 0; i < 24; i++) {
			fst_check_int_equals(out[i], 0x40000000 + (uint32_t) i * 160);
		}
		for (i = 1; i < 24; i++) {
			fst_check_int_equals(m[i], 0);
		}
	}
	FST_TEST_END()

	/* a 3-frame packet every 60 ms read out as 3 chunks: its timestamp, then two written back to back with none */
	FST_TEST_BEGIN(test_chunks_of_a_multi_frame_packet_get_consecutive_timestamps)
	{
		uint32_t in[9], out[9];
		uint8_t m[9];
		int delay[9], i;

		for (i = 0; i < 9; i++) {
			in[i] = (i % 3 == 0) ? 0x40000000 + (uint32_t) i * 160 : 0;
			delay[i] = (i && i % 3 == 0) ? 60 : 0;
		}
		fst_requires(write_raw_audio_ts(in, delay, 9, out, m));
		for (i = 0; i < 9; i++) {
			fst_check_int_equals(out[i], 0x40000000 + (uint32_t) i * 160);
		}
		for (i = 1; i < 9; i++) {
			fst_check_int_equals(m[i], 0);
		}
	}
	FST_TEST_END()

	/* locally generated audio before forwarding (e.g. ringback) leaves forwarded timestamps as they are */
	FST_TEST_BEGIN(test_generated_audio_before_forwarding_keeps_forwarded_timestamps)
	{
		uint32_t in[9] = { 0, 0, 0, 0, 0, 0x40000000, 0x40000000 + 160, 0x40000000 + 1600, 0x40000000 + 1760 };
		uint32_t out[9];
		uint8_t m[9];
		int i;

		fst_requires(write_raw_audio_ts(in, NULL, 9, out, m));
		for (i = 5; i < 9; i++) {
			fst_check_int_equals(out[i], in[i]);
		}
	}
	FST_TEST_END()

	/* far end resumes before the generated fill caught up: forwarded ts shifted by a constant, spacing kept */
	FST_TEST_BEGIN(test_forwarded_audio_after_fill_is_shifted_not_rewritten)
	{
		uint32_t in[11] = { 0x40000000, 0, 0, 0, 0, 0, 0, 0, 0x40000000 + 480, 0x40000000 + 640, 0x40000000 + 2240 };
		uint32_t out[11];
		uint8_t m[11];
		int i;

		fst_requires(write_raw_audio_ts(in, NULL, 11, out, m));
		for (i = 1; i < 9; i++) {
			fst_check_int_equals(out[i], out[0] + (uint32_t) i * 160);
			fst_check_int_equals(m[i], 0);
		}
		fst_check_int_equals(out[9], out[8] + 160);
		fst_check_int_equals(out[10], out[8] + 1760);
	}
	FST_TEST_END()
	/* nothing sent for 480 ms, then generated frames: the gap shows as a forward jump with M=1 */
	FST_TEST_BEGIN(test_generated_audio_after_a_gap_jumps_forward)
	{
		uint32_t in[4] = { 0x40000000, 0, 0, 0x40000000 + 4000 };
		int delay_ms[4] = { 0, 480, 0, 0 };
		uint32_t out[4];
		uint8_t m[4];

		fst_requires(write_raw_audio_ts(in, delay_ms, 4, out, m));
		fst_check((out[1] - out[0]) % 160 == 0);
		fst_check(out[1] - out[0] >= 1600 && out[1] - out[0] <= 4800);
		fst_check_int_equals(m[1], 1);
		fst_check_int_equals(out[2], out[1] + 160);
		fst_check_int_equals(m[2], 0);
		fst_check((int32_t) (out[3] - out[2]) > 0);
	}
	FST_TEST_END()

	/* generated frames follow the elapsed time from the last forwarded frame, rounded down: no drift from jitter */
	FST_TEST_BEGIN(test_generated_audio_timestamps_do_not_drift_with_jitter)
	{
		uint32_t in[4] = { 0x40000000, 0, 0, 0 };
		int delay_ms[4] = { 0, 31, 9, 25 };
		uint32_t out[4];
		uint8_t m[4];
		int i;

		fst_requires(write_raw_audio_ts(in, delay_ms, 4, out, m));
		for (i = 1; i < 4; i++) {
			fst_check_int_equals(out[i] - out[0], (uint32_t) i * 160);
			fst_check_int_equals(m[i], 0);
		}
	}
	FST_TEST_END()

	/* a computed ts of 0 at the 32-bit wrap is sent as 0xffffffff and what follows is shifted by -1:
	 * no jump to the local clock, no marker, steps stay one interval */
	FST_TEST_BEGIN(test_raw_write_audio_ts_wraps_through_zero)
	{
		/* generated frame landing on 0, then forwarded and generated after it */
		uint32_t gen[4] = { 0xffffff60, 0, 160, 0 };
		/* forwarded frame shifted onto 0, then forwarded and generated after it */
		uint32_t in[7] = { 0xfffffd80, 0, 0, 0, 0xfffffe20, 0xfffffec0, 0 };
		uint32_t out[7];
		uint8_t m[7];
		int i;

		fst_requires(write_raw_audio_ts(gen, NULL, 4, out, m));
		fst_check_int_equals(out[1], 0xffffffff);
		for (i = 1; i < 4; i++) {
			fst_check_int_equals(out[i] - out[i - 1], i == 1 ? 159 : 160);
			fst_check_int_equals(m[i], 0);
		}

		fst_requires(write_raw_audio_ts(in, NULL, 7, out, m));
		fst_check_int_equals(out[4], 0xffffffff);
		for (i = 1; i < 7; i++) {
			fst_check_int_equals(out[i] - out[i - 1], i == 4 ? 159 : 160);
			fst_check_int_equals(m[i], 0);
		}
	}
	FST_TEST_END()



	FST_TEST_BEGIN(test_raw_write_ts_jump_is_rebased_once)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *raw_rtp = NULL;
		switch_port_t sink_port = 0;
		uint32_t out = 0;
		int sink_fd;

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);
		raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_TRUE);
		fst_requires(raw_rtp);

		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000, &out));
		fst_check(out == 1000);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1320, &out));
		fst_check(out == 1320);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1320 + 48000, &out));
		fst_check(out == 1640);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1320 + 48000 + 320, &out));
		fst_check(out == 1960);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1320 + 48000 + 320 + 2560, &out));
		fst_check(out == 4520);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1320 + 48000 + 320 + 2560 + 320, &out));
		fst_check(out == 4840);

		switch_rtp_destroy(&raw_rtp);
		close(sink_fd);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_backward_jump_is_rebased_once)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *raw_rtp = NULL;
		switch_port_t sink_port = 0;
		uint32_t out = 0;
		int sink_fd;

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);
		raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_TRUE);
		fst_requires(raw_rtp);

		fst_requires(raw_write_ts(raw_rtp, sink_fd, 30000, &out));
		fst_check(out == 30000);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, (uint32_t)(30000 - 48000), &out));
		fst_check(out == 30320);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, (uint32_t)(30000 - 48000 + 2560), &out));
		fst_check(out == 32880);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, (uint32_t)(30000 - 48000 + 2560 + 320), &out));
		fst_check(out == 33200);

		switch_rtp_destroy(&raw_rtp);
		close(sink_fd);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_real_pause_is_kept)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *raw_rtp = NULL;
		switch_port_t sink_port = 0;
		uint32_t out = 0;
		switch_time_t sent_at;
		uint32_t step;
		int sink_fd;

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);
		raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_TRUE);
		fst_requires(raw_rtp);

		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000, &out));
		fst_check(out == 1000);
		sent_at = switch_time_ref();
		switch_yield(2500000);
		step = (uint32_t) ((switch_time_ref() - sent_at) * 16000 / 1000000);
		fst_requires(step > 32000);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000 + step, &out));
		fst_check(out == 1000 + step);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000 + step + 2560, &out));
		fst_check(out == 1000 + step + 2560);

		switch_rtp_destroy(&raw_rtp);
		close(sink_fd);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_real_pause_with_jitter_is_kept)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *raw_rtp = NULL;
		switch_port_t sink_port = 0;
		uint32_t out = 0, last, src;
		switch_time_t sent_at, before_anchor;
		uint32_t step, gap;
		int sink_fd;

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);
		raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_TRUE);
		fst_requires(raw_rtp);

		/* The packet after the pause arrives 1 s late: the source gap is 1 s
		 * shorter than the elapsed time. */
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000, &out));
		fst_check(out == 1000);
		sent_at = switch_time_ref();
		switch_yield(3500000);
		step = (uint32_t) ((switch_time_ref() - sent_at) * 16000 / 1000000);
		fst_requires(step > 48000);
		src = 1000 + step - 16000;
		fst_requires(raw_write_ts(raw_rtp, sink_fd, src, &out));
		fst_check(out == src);
		last = out;

		/* The packet before the pause arrived 150 ms late: the source gap is
		 * 150 ms longer than the elapsed time. */
		sent_at = switch_time_ref();
		switch_yield(2500000);
		step = (uint32_t) ((switch_time_ref() - sent_at) * 16000 / 1000000);
		fst_requires(step > 32000);
		src += step + 2400;
		before_anchor = switch_time_ref();
		fst_requires(raw_write_ts(raw_rtp, sink_fd, src, &out));
		fst_check(out == src);
		last = out;

		/* A source gap 10 s longer than the elapsed time is not a pause. A stall
		 * adds elapsed time, so the rejection is only asserted when the elapsed
		 * time, bounded from before the anchor write to after this write, is
		 * still too short to accept the gap; otherwise the case is inconclusive. */
		sent_at = switch_time_ref();
		switch_yield(2500000);
		step = (uint32_t) ((switch_time_ref() - sent_at) * 16000 / 1000000);
		fst_requires(step > 32000);
		gap = step + 160000;
		src += gap;
		fst_requires(raw_write_ts(raw_rtp, sink_fd, src, &out));
		if (gap > (uint32_t) ((switch_time_ref() - before_anchor) * 16000 / 1000000) + 3200) {
			fst_check(out == last + 320);
		}

		switch_rtp_destroy(&raw_rtp);
		close(sink_fd);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_two_second_boundary_and_wrap)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *raw_rtp = NULL;
		switch_port_t sink_port = 0;
		uint32_t out = 0;
		int sink_fd;

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);
		raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_TRUE);
		fst_requires(raw_rtp);

		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000, &out));
		fst_check(out == 1000);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000 + 32000, &out));
		fst_check(out == 33000);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 33000 + 32001, &out));
		fst_check(out == 33320);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 33000 + 32001 + 320, &out));
		fst_check(out == 33640);

		switch_rtp_destroy(&raw_rtp);

		raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_TRUE);
		fst_requires(raw_rtp);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 0xffffff00, &out));
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 0xffffff00 + 320, &out));
		fst_check(out == 0x40);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 0x40 + 320, &out));
		fst_check(out == 0x180);

		switch_rtp_destroy(&raw_rtp);
		close(sink_fd);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_jump_without_rebase_keeps_legacy_clamp)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *raw_rtp = NULL;
		switch_port_t sink_port = 0;
		uint32_t out = 0;
		int sink_fd;

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);
		raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_FALSE);
		fst_requires(raw_rtp);

		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000, &out));
		fst_check(out == 1000);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000 + 48000, &out));
		fst_check(out == 1320);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000 + 48000 + 2560, &out));
		fst_check(out == 1640);

		switch_rtp_destroy(&raw_rtp);
		close(sink_fd);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_rebase_applies_to_payload_frames)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *raw_rtp = NULL;
		switch_port_t sink_port = 0;
		uint32_t out = 0;
		int sink_fd;

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);
		raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_TRUE);
		fst_requires(raw_rtp);

		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000, &out));
		fst_check(out == 1000);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000 + 48000, &out));
		fst_check(out == 1320);
		fst_requires(payload_write_ts(raw_rtp, sink_fd, 1000 + 48000 + 320, &out));
		fst_check(out == 1640);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000 + 48000 + 640, &out));
		fst_check(out == 1960);
		fst_requires(payload_write_ts(raw_rtp, sink_fd, 1000 + 48000 + 640 + 48000, &out));
		fst_check(out == 2280);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000 + 48000 + 640 + 48000 + 2560, &out));
		fst_check(out == 4840);

		switch_rtp_destroy(&raw_rtp);
		close(sink_fd);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_generated_frame_after_rebase_moves_forward)
	{
		const char *why = NULL;
		switch_bool_t ok = run_generated_after_rebase_case(&why);

		fst_xcheck(ok, why ? why : "generated frame after rebase");
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_payload_frame_mapped_to_zero_is_kept)
	{
		const char *why = NULL;
		switch_bool_t ok;
		int i;

		for (i = 0; i < 5; i++) {
			why = NULL;
			ok = run_mapped_zero_case(i, &why);
			fst_xcheck(ok, why ? why : "mapped zero case");
		}
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_real_pause_after_generated_dtmf_is_kept)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *raw_rtp = NULL;
		switch_port_t sink_port = 0;
		switch_dtmf_t dtmf = { '1', 16000, 0, SWITCH_DTMF_RTP };
		switch_time_t sent_at;
		uint32_t out = 0, src;
		int sink_fd, i;

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);
		raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_TRUE);
		fst_requires(raw_rtp);
		switch_rtp_set_telephony_event(raw_rtp, 101);

		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000, &out));
		fst_check(out == 1000);
		sent_at = switch_time_ref();

		fst_requires(switch_rtp_queue_rfc2833(raw_rtp, &dtmf) == SWITCH_STATUS_SUCCESS);
		for (i = 0; i < 70; i++) {
			do_2833(raw_rtp);
			switch_yield(20000);
		}
		switch_yield(4000000 - (switch_time_ref() - sent_at));

		src = 1000 + (uint32_t) ((switch_time_ref() - sent_at) * 16000 / 1000000);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, src, &out));
		fst_check(out == src);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, src + 2560, &out));
		fst_check(out == src + 2560);

		switch_rtp_destroy(&raw_rtp);
		close(sink_fd);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_rate_change_drops_old_mapping)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *raw_rtp = NULL;
		switch_port_t sink_port = 0;
		uint32_t out = 0;
		int sink_fd;

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);
		raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_TRUE);
		fst_requires(raw_rtp);

		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000, &out));
		fst_check(out == 1000);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000 + 48000, &out));
		fst_check(out == 1320);

		fst_requires(switch_rtp_change_interval(raw_rtp, 20 * 1000, 160) == SWITCH_STATUS_SUCCESS);
		switch_rtp_clear_flag(raw_rtp, SWITCH_RTP_FLAG_PAUSE);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1640, &out));
		fst_check(out == 1640);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1800, &out));
		fst_check(out == 1800);

		switch_rtp_destroy(&raw_rtp);
		close(sink_fd);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_rebase_keeps_rfc2833_event_timestamp)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *raw_rtp = NULL;
		switch_port_t sink_port = 0;
		uint32_t out = 0;
		int sink_fd, i;

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);
		raw_rtp = new_raw_write_rtp(test_pool, sink_port, SWITCH_TRUE);
		fst_requires(raw_rtp);
		switch_rtp_set_telephony_event(raw_rtp, 101);

		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000, &out));
		fst_check(out == 1000);
		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000 + 48000, &out));
		fst_check(out == 1320);

		for (i = 0; i < 3; i++) {
			fst_requires(raw_write_event_ts(raw_rtp, sink_fd, 1000 + 48320, &out));
			fst_check(out == 1640);
		}

		fst_requires(raw_write_ts(raw_rtp, sink_fd, 1000 + 48640, &out));
		fst_check(out == 1960);

		switch_rtp_destroy(&raw_rtp);
		close(sink_fd);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_normalised_timestamps_unchanged_by_rebase)
	{
		switch_memory_pool_t *test_pool = NULL;
		switch_rtp_t *raw_rtp = NULL;
		switch_port_t sink_port = 0;
		uint32_t src[] = { 1000, 1000 + 48000, 1000 + 48320, 1000 + 48320 + 2560, 1000 - 48000 };
		uint32_t out[2][5] = { { 0 } };
		int sink_fd, pass;
		size_t i;

		fst_requires(switch_core_new_memory_pool(&test_pool) == SWITCH_STATUS_SUCCESS);
		sink_fd = make_udp_sink(&sink_port);
		fst_requires(sink_fd >= 0);

		for (pass = 0; pass < 2; pass++) {
			raw_rtp = new_raw_write_rtp(test_pool, sink_port, pass ? SWITCH_TRUE : SWITCH_FALSE);
			fst_requires(raw_rtp);
			switch_rtp_intentional_bugs(raw_rtp, RTP_BUG_SEND_NORMALISED_TIMESTAMPS);
			for (i = 0; i < sizeof(src) / sizeof(src[0]); i++) {
				fst_requires(raw_write_ts(raw_rtp, sink_fd, src[i], &out[pass][i]));
			}
			switch_rtp_destroy(&raw_rtp);
		}

		for (i = 0; i < sizeof(src) / sizeof(src[0]); i++) {
			fst_check(out[0][i] == out[1][i]);
		}

		close(sink_fd);
		switch_core_destroy_memory_pool(&test_pool);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_raw_write_ts_rebase_over_srtp)
	{
		const char *why = NULL;

		if (!srtp_create || !srtp_unprotect || !srtp_dealloc || !srtp_crypto_policy_set_rtp_default) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "SKIPPED test_raw_write_ts_rebase_over_srtp: no SRTP in this build\n");
		} else {
			switch_bool_t ok = run_srtp_rebase_case(&why);

			fst_xcheck(ok, why ? why : "srtp rebase case");
		}
	}
	FST_TEST_END()
}
FST_SUITE_END()
}
FST_CORE_END()
