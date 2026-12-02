/*
 * End-to-end receive-path checks for RTP from sources other than the call's remote address,
 * over real UDP sockets on the loopback interface and real SRTP. Only the public RTP API is
 * used, so the same file builds against older cores for comparison.
 *
 * - Established call: a sustained flood of RTP or forged SRTP from another source, with and
 *   without a jitter buffer, must not end the call, stop or reorder its audio, or let foreign
 *   payload through; break, socket close and RTCP (muxed or on its own port) are still served.
 * - A slow foreign trickle must not lengthen the reads of a call waiting for media.
 * - BUNDLE without AVPF: the remote's audio and video both drive learning, then both are
 *   checked against the learned tuple.
 * - Auto-adjust window: with rtp_auto_adjustment_wait_for_advertised_ms set, a source that
 *   sends first must not keep the call's media once the advertised address sends.
 */

#include <switch.h>
#include <test/switch_test.h>
#include <unistd.h>
#include <sys/resource.h>
#include "../../libs/srtp/include/srtp.h"

#pragma weak srtp_create
#pragma weak srtp_protect
#pragma weak srtp_dealloc
#pragma weak srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80

#define RS_HOST "127.0.0.1"
#define RS_OTHER_HOST "127.0.0.2"
#define RS_PT 0
#define RS_PAYLOAD 160
#define RS_PACKET (12 + RS_PAYLOAD)

typedef struct {
	switch_memory_pool_t *pool;
	switch_core_session_t *session;
	switch_rtp_t *rtp;
	switch_pollfd_t *poll;
	payload_map_t map, *maps;
	switch_port_t port;      /* the session's local RTP port */
	int peer_fd;             /* the remote, at the address the session was created with */
	switch_port_t peer_port;
	int foreign_fd;          /* another source */
	switch_port_t foreign_port;
	srtp_t srtp_tx;          /* the remote's sending context, NULL for plain RTP */
	switch_secure_settings_t ssec;
} rs_call_t;

static int rs_socket(const char *ip, switch_port_t *port)
{
	struct sockaddr_in addr;
	socklen_t addr_len = sizeof(addr);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	if (fd < 0) return -1;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = inet_addr(ip);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
		getsockname(fd, (struct sockaddr *)&addr, &addr_len) < 0) {
		close(fd);
		return -1;
	}
	if (port) *port = ntohs(addr.sin_port);
	return fd;
}

static int rs_last_errno;

static switch_bool_t rs_send(int fd, switch_port_t port, const uint8_t *buf, size_t len)
{
	struct sockaddr_in addr;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = inet_addr(RS_HOST);
	addr.sin_port = htons(port);
	if (sendto(fd, buf, len, 0, (struct sockaddr *)&addr, sizeof(addr)) == (ssize_t)len) return SWITCH_TRUE;
	rs_last_errno = errno;
	return SWITCH_FALSE;
}

/* Waits up to timeout_ms for a datagram on fd; returns its length, or -1. */
static int rs_recv(int fd, uint8_t *buf, size_t size, int timeout_ms)
{
	fd_set fds;
	struct timeval tv;

	FD_ZERO(&fds);
	FD_SET(fd, &fds);
	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000) * 1000;
	if (select(fd + 1, &fds, NULL, NULL, &tv) != 1) return -1;
	return (int)recv(fd, buf, size, 0);
}

/* A PCMU packet whose payload bytes all carry the low byte of seq; timestamps advance two
 * frames per packet, so none matches comfort noise a read generated. */
static void rs_rtp_pt(uint8_t *buf, uint16_t seq, uint32_t ssrc, switch_payload_t pt)
{
	uint32_t ts = htonl(16000 + (uint32_t)seq * 320);
	uint16_t nseq = htons(seq);

	memset(buf, seq & 0xff, RS_PACKET);
	buf[0] = 0x80;
	buf[1] = pt;
	memcpy(buf + 2, &nseq, 2);
	memcpy(buf + 4, &ts, 4);
	ssrc = htonl(ssrc);
	memcpy(buf + 8, &ssrc, 4);
}


static void rs_close(rs_call_t *call)
{
	if (call->srtp_tx) srtp_dealloc(call->srtp_tx);
	if (call->rtp) switch_rtp_destroy(&call->rtp);
	if (call->peer_fd >= 0) close(call->peer_fd);
	if (call->foreign_fd >= 0) close(call->foreign_fd);
	if (call->pool) switch_core_destroy_memory_pool(&call->pool);
	if (call->session) {
		switch_channel_hangup(switch_core_session_get_channel(call->session), SWITCH_CAUSE_NORMAL_CLEARING);
		switch_core_session_rwunlock(call->session);
	}
	memset(call, 0, sizeof(*call));
	call->peer_fd = call->foreign_fd = -1;
}

/* A call leg: a channel (so channel variables and hangup-on-error apply), an RTP session whose
 * remote is peer_fd, and a second sender bound to foreign_ip. wait_ms, when set, is the
 * rtp_auto_adjustment_wait_for_advertised_ms value; srtp gives the session an inbound key. */
static switch_bool_t rs_open(rs_call_t *call, switch_bool_t timed, const char *foreign_ip, const char *wait_ms, switch_bool_t srtp)
{
	switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID] = {0};
	switch_call_cause_t cause;
	const char *error = NULL;

	memset(call, 0, sizeof(*call));
	call->peer_fd = call->foreign_fd = -1;
	if (switch_ivr_originate(NULL, &call->session, &cause, "null/+15553334444", 2,
			NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) != SWITCH_STATUS_SUCCESS) return SWITCH_FALSE;
	if (wait_ms) {
		switch_channel_set_variable(switch_core_session_get_channel(call->session),
			"rtp_auto_adjustment_wait_for_advertised_ms", wait_ms);
	}
	if (switch_core_new_memory_pool(&call->pool) != SWITCH_STATUS_SUCCESS) return SWITCH_FALSE;
	switch_core_memory_pool_set_data(call->pool, "__session", call->session);
	if ((call->peer_fd = rs_socket(RS_HOST, &call->peer_port)) < 0) return SWITCH_FALSE;
	if ((call->foreign_fd = rs_socket(foreign_ip, &call->foreign_port)) < 0) return SWITCH_FALSE;
	if (!(call->port = switch_rtp_request_port(RS_HOST))) return SWITCH_FALSE;
	flags[SWITCH_RTP_FLAG_USE_TIMER] = timed;
	call->rtp = switch_rtp_new(RS_HOST, call->port, RS_HOST, call->peer_port, RS_PT, RS_PAYLOAD, 20000,
		flags, timed ? "soft" : NULL, &error, call->pool);
	if (!call->rtp) return SWITCH_FALSE;
	switch_rtp_clear_flag(call->rtp, SWITCH_RTP_FLAG_PAUSE);
	switch_rtp_clear_flag(call->rtp, SWITCH_RTP_FLAG_FLUSH);
	switch_rtp_set_max_missed_packets(call->rtp, 100000);
	call->map.allocated = call->map.negotiated = 1;
	call->maps = &call->map;
	if (switch_rtp_set_payload_map(call->rtp, &call->maps) != SWITCH_STATUS_SUCCESS) return SWITCH_FALSE;
	if (switch_socket_create_pollfd(&call->poll, switch_rtp_get_rtp_socket(call->rtp), SWITCH_POLLIN,
			NULL, call->pool) != SWITCH_STATUS_SUCCESS) return SWITCH_FALSE;

	if (srtp) {
		srtp_policy_t policy;
		int i;

		call->ssec.crypto_type = AES_CM_128_HMAC_SHA1_80;
		for (i = 0; i < 30; i++) call->ssec.remote_raw_key[i] = (unsigned char)(i * 11 + 3);
		if (switch_rtp_add_crypto_key(call->rtp, SWITCH_RTP_CRYPTO_RECV, 1, &call->ssec) != SWITCH_STATUS_SUCCESS) return SWITCH_FALSE;
		memset(&policy, 0, sizeof(policy));
		srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtp);
		srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtcp);
		policy.ssrc.type = ssrc_any_outbound;
		policy.window_size = 1024;
		policy.key = call->ssec.remote_raw_key;
		if (srtp_create(&call->srtp_tx, &policy) != srtp_err_status_ok) return SWITCH_FALSE;
		switch_rtp_set_flag(call->rtp, SWITCH_RTP_FLAG_SRTP_HANGUP_ON_ERROR);
	}
	return SWITCH_TRUE;
}

/* ---- Established call under a sustained foreign flood ---- */

#define RS_MARK_REMOTE 'R'
#define RS_MARK_FOREIGN 'F'
#define RS_WARMUP 5    /* remote frames sent before the scored interval (jitter buffer fill) */
#define RS_TAIL 10     /* remote frames sent after it, so the scored ones are played out */

/* A flood-test packet as a 20 ms PCMU stream carries it: timestamps advance 160 per packet.
 * The payload starts with the sequence number and a marker naming the sender, so a read frame
 * is identified exactly. A forged packet carries the remote's SSRC but no key: on an SRTP call
 * it is the plain packet with a made-up 10-byte tag. Returns the length, or 0. */
static int rs_flood_packet(rs_call_t *call, uint16_t seq, uint8_t marker, switch_bool_t forged, uint8_t *buf)
{
	uint32_t ts = htonl(16000 + (uint32_t)seq * RS_PAYLOAD);
	uint32_t ssrc = htonl(0x11223344);
	uint16_t nseq = htons(seq);
	int len = RS_PACKET;

	memset(buf, 0xd5, RS_PACKET);
	buf[0] = 0x80;
	buf[1] = RS_PT;
	memcpy(buf + 2, &nseq, 2);
	memcpy(buf + 4, &ts, 4);
	memcpy(buf + 8, &ssrc, 4);
	memcpy(buf + 12, &nseq, 2);
	buf[14] = marker;
	if (!call->srtp_tx) return len;
	if (forged) {
		memset(buf + len, 0xa5, 10);
		return len + 10;
	}
	if (srtp_protect(call->srtp_tx, buf, &len) != srtp_err_status_ok) return 0;
	return len;
}

typedef struct {
	rs_call_t *call;
	int flood_per_frame;     /* foreign datagrams per 20 ms */
	switch_bool_t flood_from_remote; /* negative control: the flood comes from the remote's own tuple */
	volatile int stop;
	int send_errors;
	int sent;                /* foreign datagrams sent */
	/* The remote's stream and the reader */
	int total;               /* remote packets to send */
	volatile int reads;      /* reads the reader has completed */
	volatile switch_time_t last_read_at;
	volatile int remote_done;
	volatile int reader_done;
	int remote_errors;
	int stalled;             /* the reader did not finish in time; the watchdog closed the socket */
} rs_flood_t;

/* The remote: each packet goes out 8 ms after the reader's previous read returned, so it is
 * queued well before the next timer tick and the stream itself is never late; if no read
 * returns, it keeps a 20 ms pace on its own, as a real peer does. Then it waits for the reader
 * and, if the reader is stuck past its deadline, closes the socket so the test can go on. */
static void *SWITCH_THREAD_FUNC rs_remote_sender(switch_thread_t *thread, void *obj)
{
	rs_flood_t *f = obj;
	rs_call_t *call = f->call;
	uint8_t buf[256];
	int seq, len;
	switch_time_t last_send = 0, deadline;

	for (seq = 1; seq <= f->total && !f->stop; seq++) {
		for (;;) {
			switch_time_t now = switch_time_now();

			if (f->stop) break;
			if (seq == 1 || (f->reads >= seq - 1 && now >= f->last_read_at + 8000) || now >= last_send + 20000) break;
			switch_yield(500);
		}
		if (!(len = rs_flood_packet(call, (uint16_t)seq, RS_MARK_REMOTE, SWITCH_FALSE, buf)) ||
			!rs_send(call->peer_fd, call->port, buf, len)) f->remote_errors++;
		last_send = switch_time_now();
	}
	f->remote_done = 1;
	deadline = switch_time_now() + 2000000;
	while (!f->reader_done && switch_time_now() < deadline) switch_yield(5000);
	if (!f->reader_done) {
		f->stalled = 1;
		switch_rtp_kill_socket(call->rtp);
	}
	return NULL;
}

/* The flood: a free-running sender, spread over 2 ms slices so foreign datagrams keep arriving
 * between the remote's packets. Plain floods carry the remote's SSRC and payload type with
 * sequence numbers far ahead; SRTP floods fail authentication. */
static void *SWITCH_THREAD_FUNC rs_flood_sender(switch_thread_t *thread, void *obj)
{
	rs_flood_t *f = obj;
	rs_call_t *call = f->call;
	uint8_t buf[256];
	int slice = 0, len, n;
	uint16_t flood_seq = 30000;
	int flood_fd = f->flood_from_remote ? call->peer_fd : call->foreign_fd;
	switch_time_t next = switch_time_now();

	while (!f->stop) {
		/* per_frame datagrams over ten slices, the remainder in the first slices */
		n = f->flood_per_frame / 10 + (slice < f->flood_per_frame % 10 ? 1 : 0);
		while (n-- > 0) {
			if (!(len = rs_flood_packet(call, flood_seq++, RS_MARK_FOREIGN, SWITCH_TRUE, buf)) ||
				!rs_send(flood_fd, call->port, buf, len)) f->send_errors++;
			else f->sent++;
		}
		slice = (slice + 1) % 10;
		next += 2000;
		while (!f->stop && switch_time_now() < next) switch_yield(500);
	}
	return NULL;
}

/* Closes the session's socket if the reader is not done by the deadline, so a read that never
 * returns ends its test instead of hanging the suite. */
typedef struct {
	switch_rtp_t *rtp;
	switch_time_t deadline;
	volatile int done;
	volatile int fired;
} rs_watchdog_t;

static void *SWITCH_THREAD_FUNC rs_watchdog(switch_thread_t *thread, void *obj)
{
	rs_watchdog_t *w = obj;

	while (!w->done && switch_time_now() < w->deadline) switch_yield(5000);
	if (!w->done) {
		w->fired = 1;
		switch_rtp_kill_socket(w->rtp);
	}
	return NULL;
}

typedef struct {
	int frames;              /* scored remote packets */
	int delivered;           /* distinct scored remote packets read as audio */
	int max_gap;             /* longest run of scored packets never read */
	int duplicates;
	int out_of_order;
	int foreign;             /* frames carrying a foreign packet's payload */
	int send_errors;         /* harness failures: datagrams the sender could not send */
	int flood_sent;          /* foreign datagrams sent, against flood_expected for the run */
	int flood_expected;
	int stalled;             /* a read did not return: the call's audio stopped */
	long cpu_us;             /* the reader thread's CPU time while reading */
	switch_bool_t up;        /* the channel is still up at the end */
	switch_call_cause_t cause;
} rs_flood_result_t;

/* Runs the flood on a timed call and reads it as a call does, one read per 20 ms. */
static switch_bool_t rs_run_flood(switch_bool_t srtp, switch_bool_t jb, int frames, int flood_per_frame, switch_bool_t from_remote, rs_flood_result_t *r)
{
	rs_call_t call;
	rs_flood_t f;
	switch_thread_t *thread = NULL, *remote_thread = NULL;
	switch_threadattr_t *attr;
	switch_status_t status;
	switch_frame_t frame;
	switch_channel_t *channel;
	uint8_t seen[RS_WARMUP + 1024 + RS_TAIL + 1];
	struct rusage ru0, ru1;
	int last = 0, extra = 0, i, gap = 0;

	memset(r, 0, sizeof(*r));
	memset(seen, 0, sizeof(seen));
	if (frames > 1024) return SWITCH_FALSE;
	r->frames = frames;
	if (!rs_open(&call, SWITCH_TRUE, RS_HOST, NULL, srtp)) {
		rs_close(&call);
		return SWITCH_FALSE;
	}
	channel = switch_core_session_get_channel(call.session);
	/* Established: the auto-adjust window is closed. */
	switch_rtp_clear_flag(call.rtp, SWITCH_RTP_FLAG_AUTOADJ);
	if (jb && switch_rtp_activate_jitter_buffer(call.rtp, 3, 10, RS_PAYLOAD, 8000) != SWITCH_STATUS_SUCCESS) {
		rs_close(&call);
		return SWITCH_FALSE;
	}

	memset(&f, 0, sizeof(f));
	f.call = &call;
	f.flood_per_frame = flood_per_frame;
	f.flood_from_remote = from_remote;
	f.total = RS_WARMUP + frames + RS_TAIL;
	r->flood_expected = flood_per_frame * f.total;
	switch_threadattr_create(&attr, call.pool);
	if (flood_per_frame && switch_thread_create(&thread, attr, rs_flood_sender, &f, call.pool) != SWITCH_STATUS_SUCCESS) {
		rs_close(&call);
		return SWITCH_FALSE;
	}
	if (switch_thread_create(&remote_thread, attr, rs_remote_sender, &f, call.pool) != SWITCH_STATUS_SUCCESS) {
		f.stop = 1;
		if (thread) switch_thread_join(&status, thread);
		rs_close(&call);
		return SWITCH_FALSE;
	}

	/* Read as a call does, until the remote has sent everything and 15 more reads ran. */
	getrusage(RUSAGE_THREAD, &ru0);
	while (extra < 15) {
		memset(&frame, 0, sizeof(frame));
		status = switch_rtp_zerocopy_read_frame(call.rtp, &frame, SWITCH_IO_FLAG_NONE);
		f.last_read_at = switch_time_now();
		f.reads++;
		if (f.remote_done) extra++;
		if (status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_BREAK) break;
		if (!switch_channel_up(channel)) break;
		if (status != SWITCH_STATUS_SUCCESS || (frame.flags & (SFF_CNG | SFF_PLC)) || frame.datalen != RS_PAYLOAD || !frame.data) continue;
		{
			const uint8_t *d = frame.data;
			int seq = (d[0] << 8) | d[1];

			if (d[2] == RS_MARK_FOREIGN) {
				r->foreign++;
				continue;
			}
			if (d[2] != RS_MARK_REMOTE || seq < 1 || seq > f.total) continue;
			if (seq <= last) r->out_of_order++;
			else last = seq;
			if (seen[seq]) r->duplicates++;
			seen[seq] = 1;
		}
	}
	getrusage(RUSAGE_THREAD, &ru1);
	r->cpu_us = (ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec + ru1.ru_stime.tv_sec - ru0.ru_stime.tv_sec) * 1000000L +
		(ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec + ru1.ru_stime.tv_usec - ru0.ru_stime.tv_usec);
	f.reader_done = 1;
	f.stop = 1;
	switch_thread_join(&status, remote_thread);
	if (thread) switch_thread_join(&status, thread);
	for (i = RS_WARMUP + 1; i <= RS_WARMUP + frames; i++) {
		if (seen[i]) {
			r->delivered++;
			gap = 0;
		} else if (++gap > r->max_gap) {
			r->max_gap = gap;
		}
	}
	r->up = switch_channel_up(channel) ? SWITCH_TRUE : SWITCH_FALSE;
	r->cause = switch_channel_get_cause(channel);
	r->send_errors = f.send_errors + f.remote_errors;
	r->flood_sent = f.sent;
	r->stalled = f.stalled;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
		"flood result: srtp %d jb %d per_frame %d from_remote %d: delivered %d of %d, max gap %d, dup %d, out of order %d, foreign %d, stalled %d, send errors %d (errno %d), up %d, cause %d, reader cpu %ld us\n",
		srtp, jb, flood_per_frame, from_remote, r->delivered, frames, r->max_gap, r->duplicates, r->out_of_order,
		r->foreign, r->stalled, r->send_errors, rs_last_errno, r->up, r->cause, r->cpu_us);
	rs_close(&call);
	return SWITCH_TRUE;
}

/* The flood oracle for one variant: the call stays up and keeps its audio, in order. A macro:
 * the checks need the test's context. */
#define rs_check_flood(r, min_delivered) do { \
		fst_check_int_equals((r)->send_errors, 0); \
		fst_check((r)->flood_sent >= (r)->flood_expected * 8 / 10); \
		fst_check_int_equals((r)->stalled, 0); \
		fst_check((r)->up); \
		fst_check_int_equals((r)->cause, SWITCH_CAUSE_NONE); \
		fst_check((r)->delivered >= (min_delivered)); \
		fst_check((r)->max_gap <= 2); \
		fst_check_int_equals((r)->duplicates, 0); \
		fst_check_int_equals((r)->out_of_order, 0); \
		fst_check_int_equals((r)->foreign, 0); \
	} while (0)

/* ---- Control service while a flood is being drained ---- */

typedef enum { RS_ACT_BREAK, RS_ACT_KILL, RS_ACT_RTCP, RS_ACT_RTCP_SEPARATE } rs_action_t;

typedef struct {
	rs_call_t *call;
	rs_action_t action;
	int rtcp_fd;                 /* the remote's RTCP socket for RS_ACT_RTCP_SEPARATE */
	volatile switch_time_t t0;   /* when the action was started */
	volatile int issued;         /* set once the action has been taken */
} rs_actor_t;

static void *SWITCH_THREAD_FUNC rs_actor(switch_thread_t *thread, void *obj)
{
	rs_actor_t *a = obj;
	uint8_t rr[32] = { 0x81, 201, 0, 7, 0x12, 0x34, 0x56, 0x78 };
	uint32_t report_ssrc;

	switch_sleep(300000);
	a->t0 = switch_time_now();
	switch (a->action) {
	case RS_ACT_BREAK:
		switch_rtp_break(a->call->rtp);
		break;
	case RS_ACT_KILL:
		switch_rtp_kill_socket(a->call->rtp);
		break;
	case RS_ACT_RTCP:
	case RS_ACT_RTCP_SEPARATE:
		report_ssrc = htonl(switch_rtp_get_ssrc(a->call->rtp));
		memcpy(rr + 8, &report_ssrc, sizeof(report_ssrc));
		if (a->action == RS_ACT_RTCP) rs_send(a->call->peer_fd, a->call->port, rr, sizeof(rr));
		else rs_send(a->rtcp_fd, a->call->port + 1, rr, sizeof(rr));
		break;
	}
	a->issued = 1;
	return NULL;
}

typedef struct {
	switch_time_t seen;      /* action -> seen by the reader, microseconds, or -1 */
	int media_before;        /* the remote's frames read before the action */
	int flood_sent;
	int fired;               /* the watchdog had to close the socket */
} rs_action_result_t;

/* A timed call with the remote's media under a 5500/s foreign flood; 300 ms in, another thread
 * breaks the read (the remote has stopped after 200 ms, so reads wait for media), closes the
 * socket, or the remote sends a receiver report (muxed, or on the separate RTCP port) while
 * media flows. Reports how long until the reader saw it (break served, read failed, report
 * delivered). A break is served by a read that finds no media; while media flows reads return
 * every packet time anyway, so a break is not measured there. */
static switch_bool_t rs_run_action(switch_bool_t jb, rs_action_t action, rs_action_result_t *r)
{
	rs_call_t call;
	rs_flood_t f;
	rs_actor_t a;
	rs_watchdog_t w;
	switch_thread_t *flood = NULL, *actor = NULL, *remote = NULL, *watchdog = NULL;
	switch_threadattr_t *attr;
	switch_status_t status;
	switch_frame_t frame;
	switch_time_t end;
	switch_port_t rtcp_port;
	switch_bool_t ok = SWITCH_FALSE;

	memset(r, 0, sizeof(*r));
	r->seen = -1;
	memset(&a, 0, sizeof(a));
	memset(&f, 0, sizeof(f));
	memset(&w, 0, sizeof(w));
	a.rtcp_fd = -1;
	if (!rs_open(&call, SWITCH_TRUE, RS_HOST, NULL, SWITCH_FALSE)) goto done;
	switch_rtp_clear_flag(call.rtp, SWITCH_RTP_FLAG_AUTOADJ);
	if (action == RS_ACT_RTCP) {
		switch_rtp_set_flag(call.rtp, SWITCH_RTP_FLAG_RTCP_MUX);
		if (switch_rtp_activate_rtcp(call.rtp, -1, call.peer_port, SWITCH_TRUE) != SWITCH_STATUS_SUCCESS) goto done;
	} else if (action == RS_ACT_RTCP_SEPARATE) {
		if ((a.rtcp_fd = rs_socket(RS_HOST, &rtcp_port)) < 0) goto done;
		if (switch_rtp_activate_rtcp(call.rtp, -1, rtcp_port, SWITCH_FALSE) != SWITCH_STATUS_SUCCESS) goto done;
	}
	if (jb && switch_rtp_activate_jitter_buffer(call.rtp, 3, 10, RS_PAYLOAD, 8000) != SWITCH_STATUS_SUCCESS) goto done;

	f.call = &call;
	f.flood_per_frame = 110;
	/* The remote's stream. A break wakes a read that waits, so for it the remote sends 200 ms
	 * (the jitter buffer holds frames but less than it needs) and stops; the others keep media
	 * flowing for 2 s, longer than the measurement. */
	f.total = action == RS_ACT_BREAK ? 10 : 100;
	a.call = &call;
	a.action = action;
	w.rtp = call.rtp;
	w.deadline = switch_time_now() + 4000000;
	switch_threadattr_create(&attr, call.pool);
	if (switch_thread_create(&watchdog, attr, rs_watchdog, &w, call.pool) != SWITCH_STATUS_SUCCESS) goto done;
	if (switch_thread_create(&remote, attr, rs_remote_sender, &f, call.pool) != SWITCH_STATUS_SUCCESS) goto stop;
	if (switch_thread_create(&flood, attr, rs_flood_sender, &f, call.pool) != SWITCH_STATUS_SUCCESS) goto stop;
	if (switch_thread_create(&actor, attr, rs_actor, &a, call.pool) != SWITCH_STATUS_SUCCESS) goto stop;
	ok = SWITCH_TRUE;

	end = switch_time_now() + 1500000;
	while (switch_time_now() < end) {
		switch_time_t t0;

		memset(&frame, 0, sizeof(frame));
		status = switch_rtp_zerocopy_read_frame(call.rtp, &frame, SWITCH_IO_FLAG_NONE);
		f.last_read_at = switch_time_now();
		f.reads++;
		if (!a.issued) {
			if (status == SWITCH_STATUS_SUCCESS && !(frame.flags & (SFF_CNG | SFF_PLC)) && frame.datalen == RS_PAYLOAD &&
				frame.data && ((const uint8_t *)frame.data)[2] == RS_MARK_REMOTE) {
				r->media_before++;
			}
			if (status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_BREAK) {
				/* The read failed before the actor reported its action done: a closed socket
				 * can be seen before the actor gets to set issued. Wait for it, then judge. */
				switch_time_t failed_at = switch_time_now(), wait_end = failed_at + 1000000;

				while (!a.issued && switch_time_now() < wait_end) switch_yield(1000);
				if (action == RS_ACT_KILL && a.issued && a.t0 && a.t0 <= failed_at) {
					r->seen = failed_at - a.t0;
				}
				break;
			}
			continue;
		}
		t0 = a.t0;
		if (action == RS_ACT_BREAK && !switch_rtp_test_flag(call.rtp, SWITCH_RTP_FLAG_BREAK)) {
			r->seen = switch_time_now() - t0;
			break;
		}
		if (action == RS_ACT_KILL && status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_BREAK) {
			r->seen = switch_time_now() - t0;
			break;
		}
		if (action == RS_ACT_RTCP || action == RS_ACT_RTCP_SEPARATE) {
			switch_rtcp_frame_t report;

			memset(&report, 0, sizeof(report));
			if (switch_rtcp_zerocopy_read_frame(call.rtp, &report) == SWITCH_STATUS_SUCCESS &&
				report.report_count && report.reports[0].ssrc == switch_rtp_get_ssrc(call.rtp)) {
				r->seen = switch_time_now() - t0;
				break;
			}
		}
		if (status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_BREAK) break;
		if (switch_time_now() - t0 > 1000000) break;
	}
stop:
	f.reader_done = 1;
	f.stop = 1;
	w.done = 1;
	if (actor) switch_thread_join(&status, actor);
	if (flood) switch_thread_join(&status, flood);
	if (remote) switch_thread_join(&status, remote);
	if (watchdog) switch_thread_join(&status, watchdog);
	r->flood_sent = f.sent;
	r->fired = w.fired;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
		"action result: jb %d action %d: seen after %ld us, media before %d, flood sent %d, watchdog %d\n",
		jb, (int)action, (long)r->seen, r->media_before, r->flood_sent, r->fired);
done:
	if (a.rtcp_fd >= 0) close(a.rtcp_fd);
	rs_close(&call);
	return ok;
}

/* ---- Underfilled jitter buffer, slow foreign trickle, separate-port RTCP ---- */

typedef struct {
	rs_call_t *call;
	int rtcp_fd;             /* the remote's RTCP socket */
	volatile int stop;
	volatile switch_time_t rr_sent; /* when the receiver report went out */
	int trickle;             /* send one foreign datagram every 19 ms */
	int sent;                /* foreign datagrams sent */
} rs_trickle_t;

static void *SWITCH_THREAD_FUNC rs_trickle_sender(switch_thread_t *thread, void *obj)
{
	rs_trickle_t *t = obj;
	uint8_t buf[256], rr[32] = { 0x81, 201, 0, 7, 0x12, 0x34, 0x56, 0x78 };
	uint32_t report_ssrc = htonl(switch_rtp_get_ssrc(t->call->rtp));
	switch_time_t start = switch_time_now(), next = start;
	uint16_t seq = 30000;
	int len;

	memcpy(rr + 8, &report_ssrc, sizeof(report_ssrc));
	while (!t->stop) {
		switch_time_t now = switch_time_now();

		if (!t->rr_sent && now >= start + 300000) {
			t->rr_sent = switch_time_now();
			rs_send(t->rtcp_fd, t->call->port + 1, rr, sizeof(rr));
		}
		if (t->trickle && now >= next) {
			if ((len = rs_flood_packet(t->call, seq++, RS_MARK_FOREIGN, SWITCH_TRUE, buf)) &&
				rs_send(t->call->foreign_fd, t->call->port, buf, len)) t->sent++;
			next += 19000;
		}
		switch_yield(1000);
	}
	return NULL;
}

typedef struct {
	switch_time_t longest_read; /* the longest single public read, microseconds */
	switch_time_t rtcp_after;   /* receiver report sent -> seen by the reader, or -1 */
	int fired;                  /* the watchdog had to close the socket */
	int sent;                   /* foreign datagrams the trickle sent */
} rs_trickle_result_t;

/* A timed call with an underfilled jitter buffer (one packet, then no media) and separate-port
 * RTCP, read for one second, with or without a slow foreign trickle. */
static switch_bool_t rs_run_trickle(int trickle, rs_trickle_result_t *r)
{
	rs_call_t call;
	rs_trickle_t t;
	rs_watchdog_t w;
	switch_thread_t *thread = NULL, *watchdog = NULL;
	switch_threadattr_t *attr;
	switch_status_t status;
	switch_frame_t frame;
	switch_port_t rtcp_port;
	uint8_t buf[256];
	switch_time_t end;
	int len;

	r->longest_read = 0;
	r->rtcp_after = -1;
	r->fired = 0;
	r->sent = 0;
	memset(&t, 0, sizeof(t));
	memset(&w, 0, sizeof(w));
	t.rtcp_fd = -1;
	if (!rs_open(&call, SWITCH_TRUE, RS_OTHER_HOST, NULL, SWITCH_FALSE)) goto fail;
	switch_rtp_clear_flag(call.rtp, SWITCH_RTP_FLAG_AUTOADJ);
	if ((t.rtcp_fd = rs_socket(RS_HOST, &rtcp_port)) < 0) goto fail;
	if (switch_rtp_activate_rtcp(call.rtp, -1, rtcp_port, SWITCH_FALSE) != SWITCH_STATUS_SUCCESS) goto fail;
	if (switch_rtp_activate_jitter_buffer(call.rtp, 3, 10, RS_PAYLOAD, 8000) != SWITCH_STATUS_SUCCESS) goto fail;
	if (!(len = rs_flood_packet(&call, 1, RS_MARK_REMOTE, SWITCH_FALSE, buf)) || !rs_send(call.peer_fd, call.port, buf, len)) goto fail;

	t.call = &call;
	t.trickle = trickle;
	w.rtp = call.rtp;
	w.deadline = switch_time_now() + 4000000;
	switch_threadattr_create(&attr, call.pool);
	if (switch_thread_create(&watchdog, attr, rs_watchdog, &w, call.pool) != SWITCH_STATUS_SUCCESS) goto fail;
	if (switch_thread_create(&thread, attr, rs_trickle_sender, &t, call.pool) != SWITCH_STATUS_SUCCESS) {
		w.done = 1;
		switch_thread_join(&status, watchdog);
		goto fail;
	}
	end = switch_time_now() + 1000000;
	while (switch_time_now() < end) {
		switch_time_t started = switch_time_now(), took;
		switch_rtcp_frame_t report;

		memset(&frame, 0, sizeof(frame));
		status = switch_rtp_zerocopy_read_frame(call.rtp, &frame, SWITCH_IO_FLAG_NONE);
		took = switch_time_now() - started;
		if (took > r->longest_read) r->longest_read = took;
		if (status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_BREAK) break;
		memset(&report, 0, sizeof(report));
		if (r->rtcp_after < 0 && t.rr_sent && switch_rtcp_zerocopy_read_frame(call.rtp, &report) == SWITCH_STATUS_SUCCESS &&
			report.report_count && report.reports[0].ssrc == switch_rtp_get_ssrc(call.rtp)) {
			r->rtcp_after = switch_time_now() - t.rr_sent;
		}
	}
	t.stop = 1;
	w.done = 1;
	switch_thread_join(&status, thread);
	switch_thread_join(&status, watchdog);
	r->fired = w.fired;
	r->sent = t.sent;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "trickle result: trickle %d: longest read %ld us, rtcp after %ld us, sent %d, watchdog %d\n",
		trickle, (long)r->longest_read, (long)r->rtcp_after, r->sent, r->fired);
	if (t.rtcp_fd >= 0) close(t.rtcp_fd);
	rs_close(&call);
	return SWITCH_TRUE;

fail:
	if (t.rtcp_fd >= 0) close(t.rtcp_fd);
	rs_close(&call);
	return SWITCH_FALSE;
}

/* ---- Auto-adjust race ---- */

/* One datagram from fd, then reads until the socket is empty (a timerless read can return
 * comfort noise before it reads the socket). */
static switch_bool_t rs_send_read(rs_call_t *call, int fd, uint16_t *seq)
{
	uint8_t buf[256];
	switch_frame_t frame;
	int ready = 0, i, len = RS_PACKET;

	rs_rtp_pt(buf, (*seq)++, 0x11223344, RS_PT);
	if (!rs_send(fd, call->port, buf, len)) return SWITCH_FALSE;
	if (switch_poll(call->poll, 1, &ready, 1000000) != SWITCH_STATUS_SUCCESS) return SWITCH_FALSE;
	for (i = 0; i < 8 && switch_poll(call->poll, 1, &ready, 0) == SWITCH_STATUS_SUCCESS; i++) {
		switch_status_t status;

		memset(&frame, 0, sizeof(frame));
		status = switch_rtp_zerocopy_read_frame(call->rtp, &frame, SWITCH_IO_FLAG_NONE);
		if (status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_BREAK) return SWITCH_FALSE;
	}
	return i > 0 && i < 8 ? SWITCH_TRUE : SWITCH_FALSE;
}

/* Writes one packet and reports which socket received it: 1 the remote, 2 the other source,
 * 0 neither. */
static int rs_written_to(rs_call_t *call)
{
	uint8_t payload[RS_PAYLOAD], buf[512];
	switch_frame_flag_t fflags = SFF_NONE;
	static uint32_t ts = 8000;

	memset(payload, 0xd5, sizeof(payload));
	ts += RS_PAYLOAD;
	if (switch_rtp_write_manual(call->rtp, payload, sizeof(payload), 0, RS_PT, ts, &fflags) <= 0) return 0;
	if (rs_recv(call->peer_fd, buf, sizeof(buf), 200) > 0) return 1;
	if (rs_recv(call->foreign_fd, buf, sizeof(buf), 200) > 0) return 2;
	return 0;
}

static switch_bool_t rs_target_is(rs_call_t *call, switch_port_t port)
{
	return !strcmp(switch_rtp_get_eff_remote_host(call->rtp), RS_HOST) &&
		switch_rtp_get_eff_remote_port(call->rtp) == port ? SWITCH_TRUE : SWITCH_FALSE;
}

/* The race: the auto-adjust window opens, another source sends first (past the auto-adjust
 * threshold), then the advertised remote starts, then the other source keeps sending.
 * Returns which socket the call's media goes to at the end (as rs_written_to). */
static int rs_run_race(const char *wait_ms, int *moved_back)
{
	rs_call_t call;
	uint16_t seq = 1;
	int i, where = -1;

	*moved_back = 0;
	if (!rs_open(&call, SWITCH_FALSE, RS_OTHER_HOST, wait_ms, SWITCH_FALSE)) goto end;
	/* The first reads of a session return comfort noise: read a few remote packets first. */
	for (i = 0; i < 3; i++) if (!rs_send_read(&call, call.peer_fd, &seq)) goto end;
	switch_rtp_set_flag(call.rtp, SWITCH_RTP_FLAG_AUTOADJ);

	for (i = 0; i < 30; i++) if (!rs_send_read(&call, call.foreign_fd, &seq)) goto end;
	for (i = 0; i < 5; i++) if (!rs_send_read(&call, call.peer_fd, &seq)) goto end;
	*moved_back = rs_target_is(&call, call.peer_port);
	for (i = 0; i < 30; i++) if (!rs_send_read(&call, call.foreign_fd, &seq)) goto end;
	where = rs_written_to(&call);
	if (where == 1 && !rs_target_is(&call, call.peer_port)) where = -1;

end:
	rs_close(&call);
	return where;
}


/* ---- BUNDLE without AVPF: audio and video share the audio session ---- */

/* The BUNDLE test's call and third source, closed by the teardown even when a required check
 * ends the test early. */
static rs_call_t rs_bundle_call = { .peer_fd = -1, .foreign_fd = -1 };
static int rs_bundle_third_fd = -1;

#define RS_VIDEO_PT 96

/* One RTP datagram (payload type pt, payload bytes = low byte of seq) from fd, then reads until
 * the socket is empty. Returns 1 when a read returned that packet's payload, 0 when none did,
 * -1 on error. */
static int rs_send_read_pt(rs_call_t *call, int fd, uint16_t *seq, switch_payload_t pt)
{
	uint8_t buf[256];
	switch_frame_t frame;
	uint8_t mark = (uint8_t)(*seq & 0xff);
	int ready = 0, i, got = 0;

	rs_rtp_pt(buf, (*seq)++, pt == RS_VIDEO_PT ? 0x55667788 : 0x11223344, pt);
	if (!rs_send(fd, call->port, buf, RS_PACKET)) return -1;
	if (switch_poll(call->poll, 1, &ready, 1000000) != SWITCH_STATUS_SUCCESS) return -1;
	for (i = 0; i < 8 && switch_poll(call->poll, 1, &ready, 0) == SWITCH_STATUS_SUCCESS; i++) {
		switch_status_t status;

		memset(&frame, 0, sizeof(frame));
		status = switch_rtp_zerocopy_read_frame(call->rtp, &frame, SWITCH_IO_FLAG_NONE);
		if (status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_BREAK) return -1;
		if (status == SWITCH_STATUS_SUCCESS && !(frame.flags & SFF_CNG) && frame.data && frame.datalen == RS_PAYLOAD &&
			((uint8_t *)frame.data)[0] == mark && frame.payload == pt) {
			got = 1;
		}
	}
	return i > 0 && i < 8 ? got : -1;
}

/* A shared BUNDLE audio session as an audio+video call without AVPF uses it: video on, any
 * payload type accepted, auto-adjust left to the learning step. */
static switch_bool_t rs_open_bundle(rs_call_t *call, const char *other_ip)
{
	if (!rs_open(call, SWITCH_FALSE, other_ip, NULL, SWITCH_FALSE)) return SWITCH_FALSE;
	switch_rtp_set_bundle_has_video(call->rtp, SWITCH_TRUE);
	switch_rtp_set_bundle_audio_pt(call->rtp, RS_PT);
	switch_rtp_set_flag(call->rtp, SWITCH_RTP_FLAG_BUNDLE_ACCEPT_ANY_PT);
	return SWITCH_TRUE;
}

FST_CORE_BEGIN("./conf")
{
	FST_SUITE_BEGIN(switch_rtp_receive_sources)
	{
		FST_SETUP_BEGIN()
		{
		}
		FST_SETUP_END()

		FST_TEARDOWN_BEGIN()
		{
			if (rs_bundle_third_fd >= 0) close(rs_bundle_third_fd);
			rs_bundle_third_fd = -1;
			if (rs_bundle_call.rtp || rs_bundle_call.session || rs_bundle_call.pool ||
				rs_bundle_call.peer_fd >= 0 || rs_bundle_call.foreign_fd >= 0) {
				rs_close(&rs_bundle_call);
			}
		}
		FST_TEARDOWN_END()


		FST_TEST_BEGIN(test_established_call_keeps_audio_under_a_foreign_flood)
		{
			/* An established call gets a foreign flood at 500, 2000 and 5500 datagrams per
			 * second, plain RTP (the remote's SSRC and payload type, sequence numbers far
			 * ahead) or forged SRTP (on an SRTP call that hangs up after 100 SRTP errors), with
			 * and without a jitter buffer. The call stays up and keeps its audio, in order,
			 * with no foreign payload: at least 147 of 150 frames at 500/s and 98 of 100 at
			 * the higher rates, and never more than two in a row missing. */
			const int rates[] = { 10, 40, 110 };   /* foreign datagrams per 20 ms */
			rs_flood_result_t r;
			int srtp, jb, i;

			for (srtp = 0; srtp < 2; srtp++) {
				for (jb = 0; jb < 2; jb++) {
					for (i = 0; i < 3; i++) {
						int frames = rates[i] == 10 ? 150 : 100;

						fst_requires(rs_run_flood(srtp, jb, frames, rates[i], SWITCH_FALSE, &r));
						rs_check_flood(&r, frames == 150 ? 147 : 98);
					}
				}
			}
		}
		FST_TEST_END()

		FST_TEST_BEGIN(test_flood_oracle_negative_controls)
		{
			/* The oracle can fail: without a flood every frame arrives, and forged SRTP from the
			 * remote's own tuple counts as the remote's errors and ends the call. A valid packet
			 * resets that count, so the control sends runs of 110 (more than the limit of 100)
			 * between valid packets. */
			rs_flood_result_t r;
			int jb;

			for (jb = 0; jb < 2; jb++) {
				fst_requires(rs_run_flood(SWITCH_TRUE, jb, 50, 0, SWITCH_FALSE, &r));
				rs_check_flood(&r, 50);
			}

			fst_requires(rs_run_flood(SWITCH_TRUE, SWITCH_FALSE, 50, 110, SWITCH_TRUE, &r));
			fst_check(!r.up);
			fst_check_int_equals(r.cause, SWITCH_CAUSE_SRTP_READ_ERROR);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(test_flood_does_not_hold_back_break_shutdown_or_rtcp)
		{
			/* Under a 5500/s foreign flood, after the remote's media has filled (part of) the
			 * jitter buffer: a break wakes a read waiting for media, a closed socket ends the
			 * read, and a receiver report from the remote (muxed, or on the separate RTCP port)
			 * is delivered while media flows, each within 100 ms. */
			rs_action_result_t r;
			int jb, action;

			for (jb = 0; jb < 2; jb++) {
				for (action = RS_ACT_BREAK; action <= RS_ACT_RTCP_SEPARATE; action++) {
					fst_requires(rs_run_action(jb, (rs_action_t)action, &r));
					/* media was flowing (and, with a jitter buffer, buffered) and the flood ran */
					fst_check(r.media_before >= 5);
					fst_check(r.flood_sent >= 1000);
					fst_check(!r.fired);
					fst_check(r.seen >= 0);
					fst_check(r.seen <= 100000);
				}
			}
		}
		FST_TEST_END()

		FST_TEST_BEGIN(test_slow_foreign_trickle_does_not_lengthen_reads)
		{
			/* A call whose jitter buffer is underfilled waits for media in its reads. A slow
			 * foreign trickle (one datagram every 19 ms, each waking that wait) must not make a
			 * read last longer, nor delay a receiver report on the separate RTCP port, by more
			 * than 40 ms compared with the same call without it. */
			rs_trickle_result_t quiet, trickle;

			fst_requires(rs_run_trickle(0, &quiet));
			fst_requires(rs_run_trickle(1, &trickle));
			fst_check(!quiet.fired);
			fst_check(!trickle.fired);
			fst_check(trickle.sent >= 40);   /* one per 19 ms over the one-second read */
			fst_check(quiet.rtcp_after >= 0);
			fst_check(trickle.rtcp_after >= 0);
			fst_check(trickle.longest_read <= quiet.longest_read + 40000);
			fst_check(trickle.rtcp_after <= quiet.rtcp_after + 40000);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(test_bundle_without_avpf_learns_then_checks_audio_and_video)
		{
			/* Audio and video over one BUNDLE port without AVPF, the remote behind NAT: its
			 * audio and video from a new tuple both count toward learning, and the tenth moves
			 * the call there. After that, both kinds from that tuple are read, and both kinds
			 * from the SDP address and from a third source are dropped without moving it. */
			rs_call_t *call = &rs_bundle_call;
			uint16_t seq = 1;
			switch_port_t nat_port, third_port;
			int nat_fd = -1, i, got;

			fst_requires(rs_open_bundle(call, RS_OTHER_HOST));
			/* The first reads return comfort noise: read a few remote packets first. */
			for (i = 0; i < 3; i++) fst_requires(rs_send_read_pt(call, call->peer_fd, &seq, RS_PT) >= 0);
			switch_rtp_set_flag(call->rtp, SWITCH_RTP_FLAG_AUTOADJ);
			nat_fd = call->foreign_fd;   /* the remote's NAT tuple on 127.0.0.2 */
			nat_port = call->foreign_port;
			rs_bundle_third_fd = rs_socket(RS_HOST, &third_port);
			fst_requires(rs_bundle_third_fd >= 0);

			for (i = 0; i < 9; i++) {
				fst_requires(rs_send_read_pt(call, nat_fd, &seq, i % 2 ? RS_VIDEO_PT : RS_PT) >= 0);
			}
			fst_check(!strcmp(switch_rtp_get_eff_remote_host(call->rtp), RS_HOST));
			fst_check(switch_rtp_test_flag(call->rtp, SWITCH_RTP_FLAG_AUTOADJ));
			fst_requires(rs_send_read_pt(call, nat_fd, &seq, RS_VIDEO_PT) >= 0);
			fst_check(!strcmp(switch_rtp_get_eff_remote_host(call->rtp), RS_OTHER_HOST));
			fst_check_int_equals(switch_rtp_get_eff_remote_port(call->rtp), nat_port);
			fst_check(!switch_rtp_test_flag(call->rtp, SWITCH_RTP_FLAG_AUTOADJ));

			/* Established: the learned tuple's audio and video are read. */
			for (i = 0; i < 4; i++) {
				got = rs_send_read_pt(call, nat_fd, &seq, i % 2 ? RS_VIDEO_PT : RS_PT);
				fst_check_int_equals(got, 1);
			}
			/* The SDP address and a third source: nothing read, the target stays. */
			for (i = 0; i < 4; i++) {
				fst_check_int_equals(rs_send_read_pt(call, call->peer_fd, &seq, i % 2 ? RS_VIDEO_PT : RS_PT), 0);
				fst_check_int_equals(rs_send_read_pt(call, rs_bundle_third_fd, &seq, i % 2 ? RS_VIDEO_PT : RS_PT), 0);
			}
			fst_check(!strcmp(switch_rtp_get_eff_remote_host(call->rtp), RS_OTHER_HOST));
			fst_check_int_equals(switch_rtp_get_eff_remote_port(call->rtp), nat_port);
			/* And the learned tuple still gets through afterwards. */
			fst_check_int_equals(rs_send_read_pt(call, nat_fd, &seq, RS_VIDEO_PT), 1);
			fst_check_int_equals(rs_send_read_pt(call, nat_fd, &seq, RS_PT), 1);

			close(rs_bundle_third_fd);
			rs_bundle_third_fd = -1;
			rs_close(call);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(test_auto_adjust_race_advertised_remote_wins_with_the_wait)
		{
			/* With the wait for the advertised address on, a source that sends first moves the
			 * media only until the advertised remote sends; after that the call stays with the
			 * remote, and the other source's later packets do not move it again. */
			int moved_back;

			fst_check_int_equals(rs_run_race("5000", &moved_back), 1);
			fst_check(moved_back);
		}
		FST_TEST_END()

		FST_TEST_BEGIN(test_auto_adjust_race_without_the_wait_keeps_the_first_source)
		{
			/* Negative control and the shipped default: without the wait the first source past
			 * the threshold keeps the call's media (upstream behaviour, unchanged). */
			int moved_back;

			fst_check_int_equals(rs_run_race(NULL, &moved_back), 2);
			fst_check(!moved_back);
		}
		FST_TEST_END()
	}
	FST_SUITE_END()
}
FST_CORE_END()
