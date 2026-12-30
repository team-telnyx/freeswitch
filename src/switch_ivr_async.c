/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2015, Anthony Minessale II <anthm@freeswitch.org>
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
 * Michael Jerris <mike@jerris.com>
 * Bret McDanel <bret AT 0xdecafbad dot com>
 * Luke Dashjr <luke@openmethods.com> (OpenMethods, LLC)
 * Christopher M. Rienzo <chris@rienzo.com>
 *
 * switch_ivr_async.c -- IVR Library (async operations)
 *
 */

#include <switch.h>
#include "private/switch_core_pvt.h"
#include <speex/speex_preprocess.h>
#include <speex/speex_echo.h>

/* Timeout in microseconds for recording thread condition waits.
   Allows periodic re-check of channel state to avoid deadlock during session teardown. */
#define RECORDING_THREAD_COND_TIMEOUT_US 1000000

struct switch_ivr_dmachine_binding {
	char *digits;
	char *repl;
	int first_match;
	char *substituted;
	int32_t key;
	uint8_t rmatch;
	switch_ivr_dmachine_callback_t callback;
	switch_byte_t is_regex;
	switch_byte_t is_priority;
	void *user_data;
	struct switch_ivr_dmachine_binding *next;
};
typedef struct switch_ivr_dmachine_binding switch_ivr_dmachine_binding_t;

typedef struct {
	switch_ivr_dmachine_binding_t *binding_list;
	switch_ivr_dmachine_binding_t *tail;
	char *name;
	char *terminators;
} dm_binding_head_t;

struct switch_ivr_dmachine {
	switch_memory_pool_t *pool;
	switch_byte_t my_pool;
	char *name;
	uint32_t digit_timeout_ms;
	uint32_t input_timeout_ms;
	switch_hash_t *binding_hash;
	switch_ivr_dmachine_match_t match;
	switch_digit_action_target_t target;
	char digits[DMACHINE_MAX_DIGIT_LEN];
	char last_matching_digits[DMACHINE_MAX_DIGIT_LEN];
	char last_failed_digits[DMACHINE_MAX_DIGIT_LEN];
	uint32_t cur_digit_len;
	uint32_t max_digit_len;
	switch_time_t last_digit_time;
	switch_byte_t is_match;
	switch_ivr_dmachine_callback_t match_callback;
	switch_ivr_dmachine_callback_t nonmatch_callback;
	dm_binding_head_t *realm;
	switch_ivr_dmachine_binding_t *last_matching_binding;
	void *user_data;
	switch_mutex_t *mutex;
	switch_status_t last_return;
	uint8_t pinging;
};

/* Byte-size buffers for decoded/PCM frames:
   Opus worst case (48k, 60ms, stereo, 16-bit) ≈ 11,520 bytes */

#ifndef SWITCH_MAX_L16
#define SWITCH_MAX_L16 16384
#endif

static const char *get_recording_var(switch_channel_t *channel, switch_event_t *vars, const char *name);
static int recording_var_true(switch_channel_t *channel, switch_event_t *vars, const char *name);
static switch_status_t speech_on_dtmf(switch_core_session_t *session, const switch_dtmf_t *dtmf, switch_dtmf_direction_t direction);

SWITCH_DECLARE(switch_status_t) switch_ivr_dmachine_last_ping(switch_ivr_dmachine_t *dmachine)
{
	return dmachine->last_return;
}

SWITCH_DECLARE(switch_digit_action_target_t) switch_ivr_dmachine_get_target(switch_ivr_dmachine_t *dmachine)
{
	switch_assert(dmachine);
	return dmachine->target;
}

SWITCH_DECLARE(void) switch_ivr_dmachine_set_target(switch_ivr_dmachine_t *dmachine, switch_digit_action_target_t target)
{
	switch_assert(dmachine);
	dmachine->target = target;
}


SWITCH_DECLARE(void) switch_ivr_dmachine_set_match_callback(switch_ivr_dmachine_t *dmachine, switch_ivr_dmachine_callback_t match_callback)
{

	switch_assert(dmachine);
	dmachine->match_callback = match_callback;

}

SWITCH_DECLARE(void) switch_ivr_dmachine_set_nonmatch_callback(switch_ivr_dmachine_t *dmachine, switch_ivr_dmachine_callback_t nonmatch_callback)
{

	switch_assert(dmachine);
	dmachine->nonmatch_callback = nonmatch_callback;

}

SWITCH_DECLARE(const char *) switch_ivr_dmachine_get_name(switch_ivr_dmachine_t *dmachine)
{
	return (const char *) dmachine->name;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_dmachine_create(switch_ivr_dmachine_t **dmachine_p,
														   const char *name,
														   switch_memory_pool_t *pool,
														   uint32_t digit_timeout_ms,
														   uint32_t input_timeout_ms,
														   switch_ivr_dmachine_callback_t match_callback,
														   switch_ivr_dmachine_callback_t nonmatch_callback,
														   void *user_data)
{
	switch_byte_t my_pool = 0;
	switch_ivr_dmachine_t *dmachine;

	if (!pool) {
		switch_core_new_memory_pool(&pool);
		my_pool = 1;
	}

	dmachine = switch_core_alloc(pool, sizeof(*dmachine));
	dmachine->pool = pool;
	dmachine->my_pool = my_pool;
	dmachine->digit_timeout_ms = digit_timeout_ms;
	dmachine->input_timeout_ms = input_timeout_ms;
	dmachine->match.dmachine = dmachine;
	dmachine->name = switch_core_strdup(dmachine->pool, name);
	switch_mutex_init(&dmachine->mutex, SWITCH_MUTEX_NESTED, dmachine->pool);

	switch_core_hash_init(&dmachine->binding_hash);

	if (match_callback) {
		dmachine->match_callback = match_callback;
	}

	if (nonmatch_callback) {
		dmachine->nonmatch_callback = nonmatch_callback;
	}

	dmachine->user_data = user_data;

	*dmachine_p = dmachine;

	return SWITCH_STATUS_SUCCESS;
}


SWITCH_DECLARE(void) switch_ivr_dmachine_set_digit_timeout_ms(switch_ivr_dmachine_t *dmachine, uint32_t digit_timeout_ms)
{
	dmachine->digit_timeout_ms = digit_timeout_ms;
}

SWITCH_DECLARE(void) switch_ivr_dmachine_set_input_timeout_ms(switch_ivr_dmachine_t *dmachine, uint32_t input_timeout_ms)
{
	dmachine->input_timeout_ms = input_timeout_ms;
}

SWITCH_DECLARE(void) switch_ivr_dmachine_destroy(switch_ivr_dmachine_t **dmachine)
{
	switch_memory_pool_t *pool;

	if (!(dmachine && *dmachine)) return;

	pool = (*dmachine)->pool;

	switch_core_hash_destroy(&(*dmachine)->binding_hash);

	if ((*dmachine)->my_pool) {
		switch_core_destroy_memory_pool(&pool);
	}
}

SWITCH_DECLARE(switch_status_t) switch_ivr_dmachine_set_terminators(switch_ivr_dmachine_t *dmachine, const char *terminators)
{
	if (!dmachine->realm) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "No realm selected.\n");
		return SWITCH_STATUS_FALSE;
	}


	dmachine->realm->terminators = switch_core_strdup(dmachine->pool, terminators);
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Digit parser %s: Setting terminators for realm '%s' to '%s'\n",
					  dmachine->name, dmachine->realm->name, terminators);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_dmachine_set_realm(switch_ivr_dmachine_t *dmachine, const char *realm)
{
	dm_binding_head_t *headp = switch_core_hash_find(dmachine->binding_hash, realm);

	if (headp) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Digit parser %s: Setting realm to '%s'\n", dmachine->name, realm);
		dmachine->realm = headp;
		return SWITCH_STATUS_SUCCESS;
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Digit parser %s: Error Setting realm to '%s'\n", dmachine->name, realm);

	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_dmachine_clear_realm(switch_ivr_dmachine_t *dmachine, const char *realm)
{
	dm_binding_head_t *headp;

	if (zstr(realm)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Digit parser %s: Error unknown realm: '%s'\n", dmachine->name, realm);
		return SWITCH_STATUS_FALSE;
	}

	headp = switch_core_hash_find(dmachine->binding_hash, realm);

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Digit parser %s: Clearing realm '%s'\n", dmachine->name, realm);

	if (headp == dmachine->realm) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "Digit parser %s: '%s' was the active realm, no realm currently selected.\n", dmachine->name, realm);
		dmachine->realm = NULL;
	}

	/* pool alloc'd just ditch it and it will give back the memory when we destroy ourselves */
	switch_core_hash_delete(dmachine->binding_hash, realm);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_dmachine_bind(switch_ivr_dmachine_t *dmachine,
														 const char *realm,
														 const char *digits,
														 switch_byte_t is_priority,
														 int32_t key,
														 switch_ivr_dmachine_callback_t callback,
														 void *user_data)
{
	switch_ivr_dmachine_binding_t *binding = NULL, *ptr;
	switch_size_t len;
	dm_binding_head_t *headp;
	const char *msg = "";
	char *repl = NULL;
	char *digits_;

	if (strlen(digits) > DMACHINE_MAX_DIGIT_LEN -1) {
		return SWITCH_STATUS_FALSE;
	}

	if (zstr(realm)) {
		realm = "default";
	}

	if (!(headp = switch_core_hash_find(dmachine->binding_hash, realm))) {
		headp = switch_core_alloc(dmachine->pool, sizeof(*headp));
		headp->name = switch_core_strdup(dmachine->pool, realm);
		switch_core_hash_insert(dmachine->binding_hash, realm, headp);
	}

	for(ptr = headp->binding_list; ptr; ptr = ptr->next) {
		if ((ptr->is_regex && !strcmp(ptr->digits, digits+1)) || !strcmp(ptr->digits, digits)) {
			msg = "Reuse Existing ";
			binding = ptr;
			binding->callback = callback;
			binding->user_data = user_data;
			goto done;
		}
	}


	binding = switch_core_alloc(dmachine->pool, sizeof(*binding));

	digits_ = switch_core_strdup(dmachine->pool, digits);

	if (*digits_ == '=') {
		binding->first_match = 1;
		digits_++;
	}
	
	if (*digits_ == '~') {
		binding->is_regex = 1;
		digits_++;
		if ((repl = strchr(digits_, '~')) && *(repl+1) == '~') {
			*repl++ = '\0';
			*repl++ = '\0';
		}
	}

	binding->key = key;
	binding->digits = digits_;
	binding->is_priority = is_priority;
	binding->callback = callback;
	binding->user_data = user_data;
	binding->repl = repl;

	if (headp->tail) {
		headp->tail->next = binding;
	} else {
		headp->binding_list = binding;
	}

	headp->tail = binding;

	len = strlen(digits);

	if (dmachine->realm != headp) {
		switch_ivr_dmachine_set_realm(dmachine, realm);
	}

	if (binding->is_regex && dmachine->max_digit_len != DMACHINE_MAX_DIGIT_LEN -1) {
		dmachine->max_digit_len = DMACHINE_MAX_DIGIT_LEN -1;
	} else if (len > dmachine->max_digit_len) {
		dmachine->max_digit_len = (uint32_t) len;
	}

 done:

	if (binding->is_regex) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "%sDigit parser %s: binding %s/%s/%d callback: %p data: %p\n",
						  msg, dmachine->name, digits, realm, key, (void *)(intptr_t) callback, user_data);
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "%sDigit parser %s: binding %s/%s/%d callback: %p data: %p\n",
						  msg, dmachine->name, digits, realm, key, (void *)(intptr_t) callback, user_data);
	}

	return SWITCH_STATUS_SUCCESS;
}

typedef enum {
	DM_MATCH_NONE,
	DM_MATCH_EXACT,
	DM_MATCH_PARTIAL,
	DM_MATCH_BOTH,
	DM_MATCH_NEVER
} dm_match_t;


static dm_match_t switch_ivr_dmachine_check_match(switch_ivr_dmachine_t *dmachine, switch_bool_t is_timeout)
{
	dm_match_t best = DM_MATCH_NONE;
	switch_ivr_dmachine_binding_t *bp, *exact_bp = NULL, *partial_bp = NULL, *both_bp = NULL, *r_bp = NULL;
	int pmatches = 0, ematches = 0, rmatches = 0;

	if (!dmachine->cur_digit_len || !dmachine->realm) goto end;

	for(bp = dmachine->realm->binding_list; bp; bp = bp->next) {
		if (bp->is_regex) {
			if (bp->repl) {
				int ovector[30] = { 0 };
				int proceed = 0;
				switch_regex_t *re = NULL;

				
				proceed = switch_regex_perform(dmachine->digits, bp->digits, &re, ovector, sizeof(ovector) / sizeof(ovector[0]));
				
				if (proceed) {
					char *substituted = NULL;
					switch_size_t len;
				
					len = (strlen(dmachine->digits) + strlen(bp->digits) + 10) * proceed;
					substituted = malloc(len);
					switch_assert(substituted);
					memset(substituted, 0, len);
					switch_perform_substitution(re, proceed, bp->repl, dmachine->digits, substituted, len, ovector);

					if (!bp->substituted || strcmp(substituted, bp->substituted)) {
						bp->substituted = switch_core_strdup(dmachine->pool, substituted);
					}
					free(substituted);
					switch_regex_safe_free(re);
					bp->rmatch = 1;
				} else {
					bp->substituted = NULL;
					bp->rmatch = 0;
				}
			} else {
				switch_status_t r_status = switch_regex_match(dmachine->digits, bp->digits);
				bp->rmatch = r_status == SWITCH_STATUS_SUCCESS;
			}

			rmatches++;
			pmatches++;

			if (bp->rmatch && bp->first_match) break;
			
		} else {
			if (!strncmp(dmachine->digits, bp->digits, strlen(dmachine->digits))) {
				pmatches++;
				if (dmachine->cur_digit_len == strlen(bp->digits)) {
					ematches++;
				}
			}
		}
	}

	if (!zstr(dmachine->realm->terminators)) {
		char *p = dmachine->realm->terminators;
		char *q;

		while(p && *p) {
			if ((q=strrchr(dmachine->digits, *p))) {
				*q = '\0';
				is_timeout = 1;
				break;
			}
			p++;
		}
	}

	for(bp = dmachine->realm->binding_list; bp; bp = bp->next) {
		if (bp->is_regex) {
			if (bp->rmatch) {
				if (bp->first_match || (bp->is_priority && ! ematches) || is_timeout || (bp == dmachine->realm->binding_list && !bp->next)) {
					best = DM_MATCH_EXACT;
					exact_bp = bp;
					break;
				}
				best = DM_MATCH_PARTIAL;
			}
		} else {
			int pmatch = !strncmp(dmachine->digits, bp->digits, strlen(dmachine->digits));

			if (!exact_bp && pmatch && (bp->first_match || !rmatches || bp->is_priority || is_timeout) && !strcmp(bp->digits, dmachine->digits)) {
				best = DM_MATCH_EXACT;
				exact_bp = bp;
				if (bp->first_match || bp->is_priority || dmachine->cur_digit_len == dmachine->max_digit_len) break;
			}

			if (!(both_bp && partial_bp) && strlen(bp->digits) != strlen(dmachine->digits) && pmatch) {

				if (exact_bp) {
					best = DM_MATCH_BOTH;
					both_bp = bp;
				} else {
					best = DM_MATCH_PARTIAL;
					partial_bp = bp;
				}
			}

			if (both_bp && exact_bp && partial_bp) break;
		}
	}

	if (!pmatches) {
		best = DM_MATCH_NEVER;
	}


 end:

	if (is_timeout) {
		if (both_bp) {
			r_bp = exact_bp;
		}
	}

	if (best == DM_MATCH_EXACT && exact_bp) {
		r_bp = exact_bp;
	}


	if (r_bp) {
		dmachine->last_matching_binding = r_bp;

		if (r_bp->substituted) {
			switch_set_string(dmachine->last_matching_digits, r_bp->substituted);
		} else {
			switch_set_string(dmachine->last_matching_digits, dmachine->digits);
		}
		best = DM_MATCH_EXACT;
	}

	return best;

}

static switch_bool_t switch_ivr_dmachine_check_timeout(switch_ivr_dmachine_t *dmachine)
{
	switch_time_t now = switch_time_now();
	uint32_t timeout = dmachine->cur_digit_len ? dmachine->digit_timeout_ms : dmachine->input_timeout_ms;

	if (!dmachine->last_digit_time) dmachine->last_digit_time = now;

	if (timeout) {
		if ((uint32_t)((now - dmachine->last_digit_time) / 1000) > timeout) {
			return SWITCH_TRUE;
		}
	}

	return SWITCH_FALSE;
}

SWITCH_DECLARE(switch_ivr_dmachine_match_t *) switch_ivr_dmachine_get_match(switch_ivr_dmachine_t *dmachine)
{
	if (dmachine->is_match) {
		dmachine->is_match = 0;
		return &dmachine->match;
	}

	return NULL;
}

SWITCH_DECLARE(const char *) switch_ivr_dmachine_get_failed_digits(switch_ivr_dmachine_t *dmachine)
{

	return dmachine->last_failed_digits;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_dmachine_ping(switch_ivr_dmachine_t *dmachine, switch_ivr_dmachine_match_t **match_p)
{
	switch_bool_t is_timeout = switch_ivr_dmachine_check_timeout(dmachine);
	dm_match_t is_match = switch_ivr_dmachine_check_match(dmachine, is_timeout);
	switch_status_t r, s;
	int clear = 0;

	if (is_match == DM_MATCH_NEVER) {
		is_timeout++;
	}

	if (switch_mutex_trylock(dmachine->mutex) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_SUCCESS;
	}

	if (dmachine->pinging) {
		switch_mutex_unlock(dmachine->mutex);
		return SWITCH_STATUS_BREAK;
	}

	dmachine->pinging = 1;

	if (zstr(dmachine->digits) && !is_timeout) {
		r = SWITCH_STATUS_SUCCESS;
	} else if (dmachine->cur_digit_len > dmachine->max_digit_len) {
		r = SWITCH_STATUS_FALSE;
	} else if (is_match == DM_MATCH_EXACT || (is_match == DM_MATCH_BOTH && is_timeout)) {
		r = SWITCH_STATUS_FOUND;

		dmachine->match.match_digits = dmachine->last_matching_digits;
		dmachine->match.match_key = dmachine->last_matching_binding->key;
		dmachine->match.user_data = dmachine->last_matching_binding->user_data;

		if (match_p) {
			*match_p = &dmachine->match;
		}

		dmachine->is_match = 1;

		dmachine->match.type = DM_MATCH_POSITIVE;

		if (dmachine->last_matching_binding->callback) {
			s = dmachine->last_matching_binding->callback(&dmachine->match);

			switch(s) {
			case SWITCH_STATUS_CONTINUE:
				r = SWITCH_STATUS_SUCCESS;
				break;
			case SWITCH_STATUS_SUCCESS:
				break;
			default:
				r = SWITCH_STATUS_BREAK;
				break;
			}
		}

		if (dmachine->match_callback) {
			dmachine->match.user_data = dmachine->user_data;
			s = dmachine->match_callback(&dmachine->match);

			switch(s) {
			case SWITCH_STATUS_CONTINUE:
				r = SWITCH_STATUS_SUCCESS;
				break;
			case SWITCH_STATUS_SUCCESS:
				break;
			default:
				r = SWITCH_STATUS_BREAK;
				break;
			}

		}

		clear++;
	} else if (is_timeout) {
		r = SWITCH_STATUS_TIMEOUT;
	} else if (is_match == DM_MATCH_NONE && dmachine->cur_digit_len == dmachine->max_digit_len) {
		r = SWITCH_STATUS_NOTFOUND;
	} else {
		r = SWITCH_STATUS_SUCCESS;
	}

	if (r != SWITCH_STATUS_FOUND && r != SWITCH_STATUS_SUCCESS && r != SWITCH_STATUS_BREAK) {
		switch_set_string(dmachine->last_failed_digits, dmachine->digits);
		dmachine->match.match_digits = dmachine->last_failed_digits;

		dmachine->match.type = DM_MATCH_NEGATIVE;

		if (dmachine->nonmatch_callback) {
			dmachine->match.user_data = dmachine->user_data;
			s = dmachine->nonmatch_callback(&dmachine->match);

			switch(s) {
			case SWITCH_STATUS_CONTINUE:
				r = SWITCH_STATUS_SUCCESS;
				break;
			case SWITCH_STATUS_SUCCESS:
				break;
			default:
				r = SWITCH_STATUS_BREAK;
				break;
			}

		}

		clear++;
	}

	if (clear) {
		switch_ivr_dmachine_clear(dmachine);
	}

	dmachine->last_return = r;

	dmachine->pinging = 0;

	switch_mutex_unlock(dmachine->mutex);

	return r;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_dmachine_feed(switch_ivr_dmachine_t *dmachine, const char *digits, switch_ivr_dmachine_match_t **match)
{
	const char *p;
	switch_status_t status = SWITCH_STATUS_BREAK;

	if (!zstr(digits)) {
		status = SWITCH_STATUS_SUCCESS;
	}

	for (p = digits; p && *p; p++) {
		switch_mutex_lock(dmachine->mutex);
		if (dmachine->cur_digit_len < dmachine->max_digit_len) {
			switch_status_t istatus;
			char *e = dmachine->digits + strlen(dmachine->digits);

			*e++ = *p;
			*e = '\0';
			dmachine->cur_digit_len++;
			switch_mutex_unlock(dmachine->mutex);
			dmachine->last_digit_time = switch_time_now();
			if (status == SWITCH_STATUS_SUCCESS && (istatus = switch_ivr_dmachine_ping(dmachine, match)) != SWITCH_STATUS_SUCCESS) {
				status = istatus;
			}
		} else {
			switch_mutex_unlock(dmachine->mutex);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "dmachine overflow error!\n");
			status = SWITCH_STATUS_FALSE;
		}
	}

	return status;
}

SWITCH_DECLARE(switch_bool_t) switch_ivr_dmachine_is_parsing(switch_ivr_dmachine_t *dmachine)
{
	return !!dmachine->cur_digit_len;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_dmachine_clear(switch_ivr_dmachine_t *dmachine)
{

	memset(dmachine->digits, 0, sizeof(dmachine->digits));
	dmachine->cur_digit_len = 0;
	dmachine->last_digit_time = 0;
	return SWITCH_STATUS_SUCCESS;
}



SWITCH_DECLARE(switch_status_t) switch_ivr_session_echo(switch_core_session_t *session, switch_input_args_t *args)
{
	switch_status_t status;
	switch_frame_t *read_frame;
	switch_channel_t *channel = switch_core_session_get_channel(session);

	if (switch_channel_pre_answer(channel) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	arg_recursion_check_start(args);
	
	if (switch_channel_var_true(channel, "echo_decode_video")) {
		switch_channel_set_flag_recursive(channel, CF_VIDEO_DECODED_READ);
	}

	if (switch_channel_var_true(channel, "echo_decode_audio")) {
		switch_core_session_raw_read(session);
	}

	switch_channel_set_flag(channel, CF_VIDEO_ECHO);
	switch_channel_set_flag(channel, CF_TEXT_ECHO);

	while (switch_channel_ready(channel)) {
		status = switch_core_session_read_frame(session, &read_frame, SWITCH_IO_FLAG_NONE, 0);
		if (!SWITCH_READ_ACCEPTABLE(status)) {
			break;
		}

		switch_ivr_parse_all_events(session);

		if (args && (args->input_callback || args->buf || args->buflen)) {
			switch_dtmf_t dtmf = {0};

			/*
			   dtmf handler function you can hook up to be executed when a digit is dialed during playback
			   if you return anything but SWITCH_STATUS_SUCCESS the playback will stop.
			 */
			if (switch_channel_has_dtmf(channel)) {
				if (!args->input_callback && !args->buf) {
					break;
				}
				switch_channel_dequeue_dtmf(channel, &dtmf);
				if (args->input_callback) {
					status = args->input_callback(session, (void *) &dtmf, SWITCH_INPUT_TYPE_DTMF, args->buf, args->buflen);
				} else {
					*((char *) args->buf) = dtmf.digit;
					status = SWITCH_STATUS_BREAK;
				}
			}

			if (args->input_callback) {
				switch_event_t *event = NULL;

				if (switch_core_session_dequeue_event(session, &event, SWITCH_FALSE) == SWITCH_STATUS_SUCCESS) {
					status = args->input_callback(session, event, SWITCH_INPUT_TYPE_EVENT, args->buf, args->buflen);
					switch_event_destroy(&event);
				}
			}

			if (status != SWITCH_STATUS_SUCCESS) {
				break;
			}
		}

		switch_core_session_write_frame(session, read_frame, SWITCH_IO_FLAG_NONE, 0);

		if (switch_channel_test_flag(channel, CF_BREAK)) {
			switch_channel_clear_flag(channel, CF_BREAK);
			break;
		}
	}

	if (switch_channel_var_true(channel, "echo_decode_video")) {
		switch_channel_clear_flag_recursive(channel, CF_VIDEO_DECODED_READ);
	}

	switch_core_session_video_reset(session);
	switch_core_session_reset(session, SWITCH_TRUE, SWITCH_TRUE);
	switch_channel_clear_flag(channel, CF_TEXT_ECHO);

	return SWITCH_STATUS_SUCCESS;
}

typedef struct {
	switch_file_handle_t fh;
	int mux;
	int loop;
	char *file;
	char *id;
	switch_buffer_t *wbuffer; // only in r&w mode
	switch_mutex_t *mutex;
} displace_helper_t;

static switch_bool_t write_displace_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	displace_helper_t *dh = (displace_helper_t *) user_data;

	switch (type) {
	case SWITCH_ABC_TYPE_INIT:
		break;
	case SWITCH_ABC_TYPE_CLOSE:
		if (dh) {
			switch_core_session_t *session = switch_core_media_bug_get_session(bug);
			switch_channel_t *channel;

			switch_core_file_close(&dh->fh);

			if (session && (channel = switch_core_session_get_channel(session))) {
				switch_channel_set_private(channel, dh->id, NULL);
			}
		}
		break;
	case SWITCH_ABC_TYPE_READ_REPLACE:
		{
			switch_frame_t *rframe = switch_core_media_bug_get_read_replace_frame(bug);
			if (dh && !dh->mux) {
				memset(rframe->data, 255, rframe->datalen);
			}
			switch_core_media_bug_set_read_replace_frame(bug, rframe);
		}
		break;
	case SWITCH_ABC_TYPE_WRITE_REPLACE:
		if (dh) {
			switch_frame_t *rframe = NULL;
			switch_size_t len;
			switch_status_t st;

			rframe = switch_core_media_bug_get_write_replace_frame(bug);
			len = rframe->samples;

			if (dh->mux) {
				int16_t buf[SWITCH_RECOMMENDED_BUFFER_SIZE];
				int16_t *fp = rframe->data;
				uint32_t x;

				st = switch_core_file_read(&dh->fh, buf, &len);

				for (x = 0; x < (uint32_t) len * dh->fh.channels; x++) {
					int32_t mixed = fp[x] + buf[x];
					switch_normalize_to_16bit(mixed);
					fp[x] = (int16_t) mixed;
				}
			} else {
				st = switch_core_file_read(&dh->fh, rframe->data, &len);
				if (len < rframe->samples) {
					memset((char *)rframe->data + (len * 2 * dh->fh.channels), 0, (rframe->samples - len) * 2 * dh->fh.channels);
				}
			}

			rframe->datalen = rframe->samples * 2 * dh->fh.channels;

			if (st != SWITCH_STATUS_SUCCESS || len == 0) {
				if (dh->loop) {
					uint32_t pos = 0;
					switch_core_file_seek(&dh->fh, &pos, 0, SEEK_SET);
				} else {
					switch_core_session_t *session = switch_core_media_bug_get_session(bug);
					switch_channel_t *channel;

					if (session && (channel = switch_core_session_get_channel(session))) {
						switch_channel_set_private(channel, dh->id, NULL);
					}
					return SWITCH_FALSE;
				}
			}

			switch_core_media_bug_set_write_replace_frame(bug, rframe);
		}
		break;
	case SWITCH_ABC_TYPE_WRITE:
	default:
		break;
	}

	return SWITCH_TRUE;
}

static switch_bool_t read_displace_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	displace_helper_t *dh = (displace_helper_t *) user_data;

	switch (type) {
	case SWITCH_ABC_TYPE_INIT:
		break;
	case SWITCH_ABC_TYPE_CLOSE:
		if (dh) {
			switch_core_session_t *session = switch_core_media_bug_get_session(bug);
			switch_channel_t *channel;

			if (dh->wbuffer) switch_buffer_destroy(&dh->wbuffer);
			if (dh->mutex) switch_mutex_destroy(dh->mutex);

			switch_core_file_close(&dh->fh);

			if (session && (channel = switch_core_session_get_channel(session))) {
				switch_channel_set_private(channel, dh->id, NULL);
			}
		}
		break;
	case SWITCH_ABC_TYPE_WRITE_REPLACE:
		{
			switch_frame_t *rframe = switch_core_media_bug_get_write_replace_frame(bug);

			if (dh) {
				if (dh->wbuffer) {
					switch_mutex_lock(dh->mutex);
					if (switch_buffer_inuse(dh->wbuffer) >= rframe->datalen) {
						switch_buffer_read(dh->wbuffer, rframe->data, rframe->datalen);
					} else {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(switch_core_media_bug_get_session(bug)),
							SWITCH_LOG_WARNING, "not enough data %" SWITCH_SIZE_T_FMT "\n",
							switch_buffer_inuse(dh->wbuffer));
						memset(rframe->data, 255, rframe->datalen);
					}
					switch_mutex_unlock(dh->mutex);
				} else if (!dh->mux) {
					memset(rframe->data, 255, rframe->datalen);
				}
			}

			switch_core_media_bug_set_write_replace_frame(bug, rframe);
		}
		break;
	case SWITCH_ABC_TYPE_READ_REPLACE:
		if (dh) {
			switch_frame_t *rframe = NULL;
			switch_size_t len;
			switch_status_t st;
			rframe = switch_core_media_bug_get_read_replace_frame(bug);
			len = rframe->samples;

			if (dh->mux) {
				int16_t buf[SWITCH_RECOMMENDED_BUFFER_SIZE];
				int16_t *fp = rframe->data;
				uint32_t x;

				st = switch_core_file_read(&dh->fh, buf, &len);

				for (x = 0; x < (uint32_t) len * dh->fh.channels; x++) {
					int32_t mixed = fp[x] + buf[x];
					switch_normalize_to_16bit(mixed);
					fp[x] = (int16_t) mixed;
				}

			} else {
				st = switch_core_file_read(&dh->fh, rframe->data, &len);
				rframe->samples = (uint32_t) len;

				if (dh->wbuffer) {
					switch_mutex_lock(dh->mutex);
					switch_buffer_write(dh->wbuffer, rframe->data, len * 2 * dh->fh.channels);
					switch_mutex_unlock(dh->mutex);
				}
			}

			rframe->datalen = rframe->samples * 2 * dh->fh.channels;


			if (st != SWITCH_STATUS_SUCCESS || len == 0) {
				if (dh->loop) {
					uint32_t pos = 0;
					switch_core_file_seek(&dh->fh, &pos, 0, SEEK_SET);
				} else {
					switch_core_session_t *session = switch_core_media_bug_get_session(bug);
					switch_channel_t *channel;

					if (session && (channel = switch_core_session_get_channel(session))) {
						switch_channel_set_private(channel, dh->id, NULL);
					}
					return SWITCH_FALSE;
				}
			}

			switch_core_media_bug_set_read_replace_frame(bug, rframe);
		}
		break;
	case SWITCH_ABC_TYPE_WRITE:
	default:
		break;
	}

	return SWITCH_TRUE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_stop_displace_session(switch_core_session_t *session, const char *file)
{
	switch_media_bug_t *bug;
	switch_channel_t *channel = switch_core_session_get_channel(session);

	if ((bug = switch_channel_get_private(channel, file))) {
		switch_channel_set_private(channel, file, NULL);
		switch_core_media_bug_remove(session, &bug);
		return SWITCH_STATUS_SUCCESS;
	}

	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_displace_session(switch_core_session_t *session, const char *file, uint32_t limit, const char *flags)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_media_bug_t *bug;
	switch_status_t status;
	time_t to = 0;
	char *ext;
	const char *prefix;
	const char *id = NULL;
	displace_helper_t *dh;
	const char *p;
	switch_bool_t hangup_on_error = SWITCH_FALSE;
	switch_media_bug_flag_enum_t bug_flags = 0;
	switch_codec_implementation_t read_impl = { 0 };
	switch_core_session_get_read_impl(session, &read_impl);

	if ((p = switch_channel_get_variable(channel, "DISPLACE_HANGUP_ON_ERROR"))) {
		hangup_on_error = switch_true(p);
	}

	if (zstr(file)) {
		return SWITCH_STATUS_FALSE;
	}

	if (switch_channel_pre_answer(channel) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	if (!switch_channel_media_up(channel) || !switch_core_session_get_read_codec(session)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Can not displace session.  Media not enabled on channel\n");
		return SWITCH_STATUS_FALSE;
	}

	if ((bug = switch_channel_get_private(channel, file))) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Only 1 of the same file per channel please!\n");
		return SWITCH_STATUS_FALSE;
	}

	if (!(dh = switch_core_session_alloc(session, sizeof(*dh)))) {
		return SWITCH_STATUS_MEMERR;
	}

	if (!(prefix = switch_channel_get_variable(channel, "sound_prefix"))) {
		prefix = SWITCH_GLOBAL_dirs.base_dir;
	}

	if (!strstr(file, SWITCH_URL_SEPARATOR)) {
		if (!switch_is_file_path(file)) {
			char *tfile = NULL;
			char *e;

			if (*file == '[') {
				tfile = switch_core_session_strdup(session, file);
				if ((e = switch_find_end_paren(tfile, '[', ']'))) {
					*e = '\0';
					file = e + 1;
				} else {
					tfile = NULL;
				}
			}

			file = switch_core_session_sprintf(session, "%s%s%s%s%s", switch_str_nil(tfile), tfile ? "]" : "", prefix, SWITCH_PATH_SEPARATOR, file);
		}
		if ((ext = strrchr(file, '.'))) {
			ext++;
		} else {
			ext = read_impl.iananame;
			file = switch_core_session_sprintf(session, "%s.%s", file, ext);
		}
	}

	dh->fh.channels = read_impl.number_of_channels;
	dh->fh.samplerate = read_impl.actual_samples_per_second;
	dh->file = switch_core_session_strdup(session, file);
	dh->id = dh->file;

	if (switch_core_file_open(&dh->fh,
							  file,
							  read_impl.number_of_channels,
							  read_impl.actual_samples_per_second, SWITCH_FILE_FLAG_READ | SWITCH_FILE_DATA_SHORT, NULL) != SWITCH_STATUS_SUCCESS) {
		if (hangup_on_error) {
			switch_channel_hangup(channel, SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER);
			switch_core_session_reset(session, SWITCH_TRUE, SWITCH_TRUE);
		}
		return SWITCH_STATUS_GENERR;
	}

	if((dh->fh.params && (id = switch_event_get_header(dh->fh.params, "id")))) {
		dh->id = switch_core_session_strdup(session, id);

		if ((bug = switch_channel_get_private(channel, id))) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Only 1 of the same file per channel please!\n");
			switch_core_file_close(&dh->fh);
			return SWITCH_STATUS_FALSE;
		}
	}

	if (limit) {
		to = switch_epoch_time_now(NULL) + limit;
	}

	if (flags && strchr(flags, 'm')) {
		dh->mux++;
	}

	if (flags && strchr(flags, 'l')) {
		dh->loop++;
	}

	if (flags && strchr(flags, 'f')) {
		bug_flags &= ~SMBF_LAST;
		bug_flags |= SMBF_FIRST;
	}

	if (flags && strchr(flags, 'b')) {
		bug_flags &= ~SMBF_FIRST;
		bug_flags |= SMBF_LAST;
	}

	if (flags && strchr(flags, 'r')) {
		if (strchr(flags, 'w')) { // r&w mode, both sides can hear the same file
			int len = dh->fh.samplerate / 10 * 2 * dh->fh.channels; // init with 100ms

			switch_mutex_init(&dh->mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(session));
			switch_buffer_create_dynamic(&dh->wbuffer, len, len, 0);
		}

		status = switch_core_media_bug_add(session, "displace", file,
										   read_displace_callback, dh, to, bug_flags | SMBF_WRITE_REPLACE | SMBF_READ_REPLACE | SMBF_NO_PAUSE, &bug);
	} else {
		status = switch_core_media_bug_add(session, "displace", file,
										   write_displace_callback, dh, to, bug_flags | SMBF_WRITE_REPLACE | SMBF_READ_REPLACE | SMBF_NO_PAUSE, &bug);
	}

	if (status != SWITCH_STATUS_SUCCESS) {
		switch_core_file_close(&dh->fh);
		return status;
	}

	switch_channel_set_private(channel, dh->id, bug);

	return SWITCH_STATUS_SUCCESS;
}


/* One input rate change, and the position in the recording thread's byte stream at which it
   takes effect.  Queued by the session thread, applied by the recording thread. */
struct record_rate_boundary {
	switch_size_t pos;
	uint32_t rate;
};

/* Below this a ceiling would discard audio continuously rather than absorb a stall,
 * so such a value is refused outright as a misconfiguration. */
#define RECORD_BUFFER_MIN_MS 100

/* 24h.  An upper bound matters as much as the lower one: without it a value beyond
 * INT_MAX truncates on the way into an int and can land on a small positive number,
 * turning a fat-fingered setting into an aggressively short timeout rather than a
 * disabled one. */
#define RECORD_TIMEOUT_MAX_MS 86400000

/* Default for how long a run of consecutive write failures is tolerated before the
 * recording is abandoned.  Long enough to ride out a hiccup, short enough that a dead
 * destination does not spin at frame rate for the rest of the call.  Overridable per
 * recording or globally; 0 never gives up, which is the pre-existing behaviour, spin
 * included.  RECORD_STOP_WRITE_ON_ERROR still gives up on the first failure. */
#define RECORD_WRITE_ERROR_GRACE_MS 1000

/* Track 20 ms intervals across the existing recorder queue. A blank is
 * provisional until the same stream catches up without advancing the timer. */
/* Allow 20 missing reads and 20 groups of 11 reads for recovery.
 * Keep this below 256: gap_span stores a distance in one byte. */
#define RECORD_LOOKAHEAD 240
#define RECORD_TRACK 1024
enum record_slot { NORMAL_AUDIO, POSSIBLE_FILL, CONFIRMED_REPEAT, OPENING_WAIT };
struct record_timing {
	struct record_epoch epoch;
	switch_atomic_t completed_batches;
	unsigned opening_repeats, opening_steps;
	switch_mutex_t *mutex;
	uint32_t step, bytes, ssrc, ts, tick, count, first, oldest, blanks, skipped;
	switch_timer_t *timer;
	switch_time_t last_read;
	uint16_t seq;
	int bypass;
	unsigned char state[RECORD_TRACK];
	unsigned char gap_span[RECORD_TRACK];
};

/* A forwarder may omit intervals before numbering packets. Downstream
 * loss can then advance the sequence by fewer steps than the media clock.
 * Allow only forward progress within the 400 ms gap window for a mismatch. */
static uint32_t record_distance(uint32_t delta, uint32_t step, uint16_t packets)
{
	uint32_t frames = delta / step;
	if (!frames || delta % step || frames > 500) return 0;
	if (packets == frames || (packets && packets < frames && frames <= 21)) return frames;
	return 0;
}

static void observe_interval(struct record_timing *t, switch_frame_t *f, uint32_t flags, uint32_t ts, uint32_t ss,
							 uint16_t seq, switch_timer_t *timer, int exclude, uint32_t opening_distance)
{
	uint32_t i = t->count, delta = ts - t->ts, tick = timer->samplecount, advance = tick - t->tick, j;
	switch_time_t now = switch_mono_micro_time_now();
	int same_tick;
	const int16_t *x = f->data;
	if (t->bypass) return;
	/* An unpaced soft timer resync can round one tick either way during RTP catch-up. */
	if (t->timer == timer && timer->last_samplecount == tick && timer->samples == t->step &&
		(advance == t->step || t->tick - tick == t->step) &&
		now >= t->last_read && now - t->last_read < 10000 &&
		(flags & SFF_RAW_RTP) && !(flags & (SFF_CNG | SFF_PLC | SFF_NOT_AUDIO | SFF_RTCP)) &&
		ss) {
		uint32_t distance = t->ssrc == ss ? record_distance(delta, t->step, (uint16_t)(seq - t->seq)) : opening_distance;
		if (distance && distance <= 21) advance = 0;
	}
	same_tick = !advance;
	if (i == UINT32_MAX || i - t->first >= RECORD_TRACK || !tick ||
		(i && (advance % t->step || advance / t->step > 500)) || (!ss && !(flags & SFF_CNG)) ||
		f->channels != 1 || f->datalen != t->bytes / 2) {
		t->bypass = 1;
		return;
	}
	if (i && !same_tick) t->skipped += advance / t->step - 1;
	t->last_read = now;
	t->timer = timer;
	if (same_tick && t->skipped) {
		t->skipped--;
		same_tick = 0;
	}
	t->state[i % RECORD_TRACK] = NORMAL_AUDIO;
	t->gap_span[i % RECORD_TRACK] = 0;
	t->count++;
	t->tick = tick;
	if (exclude) {
		/* Do not establish the recorded stream from a pre-start packet. */
		t->state[i % RECORD_TRACK] = OPENING_WAIT;
		if (same_tick) t->opening_repeats++;
		return;
	}
	if (flags & SFF_CNG) {
		if (t->ssrc || t->epoch.ready) {
			for (j = 0; j < f->datalen / 2; j++)
				if (x[j] != -1) {
					t->bypass = 1;
					return;
				}
			t->state[i % RECORD_TRACK] = t->ssrc ? POSSIBLE_FILL : OPENING_WAIT;
			if (t->ssrc) t->blanks++;
		}
		return;
	}
	if (!(flags & SFF_RAW_RTP) || (flags & SFF_PLC)) {
		t->bypass = 1;
		return;
	}
	if (t->ssrc) {
		uint32_t frames = record_distance(delta, t->step, (uint16_t)(seq - t->seq));
		if (t->ssrc != ss || !frames) {
			t->bypass = 1;
			return;
		}
		if (t->oldest < t->first) t->oldest = t->first;
		if (frames > 1) {
			uint32_t missing = frames - 1;
			/* Reserve the nearest pending blanks for this gap only. Earlier
			 * blanks remain eligible for independent catch-up. */
			for (j = i; missing && j > t->oldest && i - j < RECORD_LOOKAHEAD;) {
				unsigned slot = --j % RECORD_TRACK;
				if (t->state[slot] != POSSIBLE_FILL) continue;
				t->state[slot] = NORMAL_AUDIO;
				t->gap_span[slot] = (unsigned char)(i - j);
				missing--;
			}
		}
		/* A jump can also arrive on a catch-up read. */
		if (same_tick && !t->blanks) {
			while (t->oldest < i) {
				j = t->oldest++;
				if (i - j <= RECORD_LOOKAHEAD && t->state[j % RECORD_TRACK] == POSSIBLE_FILL) {
					t->state[j % RECORD_TRACK] = CONFIRMED_REPEAT;
					break;
				}
			}
		}
	}
	t->seq = seq;
	t->ssrc = ss;
	t->ts = ts;
	t->blanks = 0;
}

/* Consume the resolved prefix only. Verify both channels before omitting
 * synthetic fill; on ambiguity or shutdown keep unresolved audio. */
static switch_size_t record_prefix(struct record_timing *t, unsigned char *data, switch_size_t held,
								   switch_size_t *used, int finish)
{
	switch_size_t out = 0;
	*used = 0;
	switch_mutex_lock(t->mutex);
	while (!t->bypass && held - *used >= t->bytes && out + t->bytes <= SWITCH_RECOMMENDED_BUFFER_SIZE) {
		uint32_t i = t->first, k;
		unsigned char state = t->state[i % RECORD_TRACK];
		const int16_t *x = (const int16_t *)(data + *used);
		if (i >= t->count) {
			t->bypass = 1;
			break;
		}
		if (!finish && state == OPENING_WAIT && t->epoch.ready) break;
		if (!finish && state == POSSIBLE_FILL && i >= t->oldest && t->count - i <= RECORD_LOOKAHEAD) break;
		/* A retained blank can precede speech that arrived before the
		 * actual loss. Rotate it to that gap, never past the held prefix.
		 * Reservations nest (newest blank first); inner spans move with
		 * their samples. No unresolved slot lies inside a reservation. */
		while (t->gap_span[i % RECORD_TRACK] > 1) {
			uint32_t span = t->gap_span[i % RECORD_TRACK];
			unsigned char *start = data + *used;
			if (held - *used < span * t->bytes) {
				if (!finish) goto done;
				break;
			}
			for (k = 0; k < t->bytes / 2; k += 2) {
				if (x[k] != -1 || x[k + 1] != 0) {
					t->bypass = 1;
					goto done;
				}
			}
			for (k = 1; k < span; k++) {
				t->gap_span[(i + k - 1) % RECORD_TRACK] = t->gap_span[(i + k) % RECORD_TRACK];
			}
			t->gap_span[(i + span - 1) % RECORD_TRACK] = 0;
			memmove(start, start + t->bytes, (span - 1) * t->bytes);
			for (k = 0; k < t->bytes / 2; k += 2) {
				int16_t *blank = (int16_t *)(start + (span - 1) * t->bytes);
				blank[k] = -1;
				blank[k + 1] = 0;
			}
		}
		if (state == CONFIRMED_REPEAT) {
			for (k = 0; k < t->bytes / 2; k += 2)
				if (x[k] != -1 || x[k + 1] != 0) {
					t->bypass = 1;
					break;
				}
			if (t->bypass) break;
		} else {
			if (*used != out) memmove(data + out, data + *used, t->bytes);
			out += t->bytes;
		}
		*used += t->bytes;
		t->first++;
	}
done:
	if (!*used && (t->bypass || finish)) {
		if (held && !t->bypass) t->bypass = 1;
		*used = out = held > SWITCH_RECOMMENDED_BUFFER_SIZE ? SWITCH_RECOMMENDED_BUFFER_SIZE : held;
	}
	switch_mutex_unlock(t->mutex);
	return out;
}

struct record_helper {
	struct record_timing *timing;
	switch_media_bug_t *bug;                       /* protected by flag_mutex */
	switch_memory_pool_t *helper_pool;
	switch_core_session_t *recording_session;      /* protected by flag_mutex */
	switch_core_session_t *transfer_from_session;  /* protected by flag_mutex */
	uint8_t transfer_complete;                     /* protected by flag_mutex */
	char *file;
	switch_file_handle_t *fh;
	switch_file_handle_t in_fh;
	switch_file_handle_t out_fh;
	int native;
	uint32_t packet_len;
	int min_sec;
	int final_timeout_ms;
	int initial_timeout_ms;
	int silence_threshold;
	int silence_timeout_ms;
	switch_time_t silence_time;
	int rready;
	int wready;
	switch_time_t last_read_time;
	switch_time_t last_write_time;
	switch_bool_t hangup_on_error;
	switch_bool_t stop_write_on_error;
	switch_codec_implementation_t read_impl;       /* protected by flag_mutex */
	switch_bool_t speech_detected;
	switch_buffer_t *rate_buffer;
	switch_size_t bytes_out;
	uint32_t queued_native_rate;
	switch_buffer_t *thread_buffer;
	/* Ceiling on thread_buffer, in bytes; 0 means unbounded (the historical behaviour).
	 * Guards against a stalled writer letting the queue grow for the whole call. */
	switch_size_t buffer_max_bytes;
	switch_size_t buffer_dropped_bytes;
	switch_time_t last_drop_log;
	/* Set by the recording thread as it exits, so the close path can tell "still
	 * flushing" from "wedged" without an untimed join.  Written by that thread and
	 * polled by the closing one, so it is atomic rather than a plain int. */
	switch_atomic_t thread_done;
	int close_timeout_ms;
	/* Consecutive write failures, and when the run of them began. */
	uint32_t write_errors;
	switch_time_t first_write_error;
	switch_time_t last_write_error_log;
	int write_error_grace_ms;
	/* rh->file as the caller gave it, reduced to a form that is safe to log: it can
	 * carry {auth_username=...,auth_password=...} and, for RTMP, a stream key. */
	const char *log_file;
	switch_thread_t *thread;
	switch_mutex_t *buffer_mutex;
	int thread_ready;                              /* protected by flag_mutex */
	uint8_t thread_needs_transfer;                 /* protected by flag_mutex */
	/* Serializes the recording-thread transfer handshake and shared ownership
	 * state between record_callback() (media threads), recording_thread() and
	 * switch_ivr_record_user_data_dup() (transfer path). Leaf lock: never hold
	 * it while acquiring any other lock. Formerly these fields were accessed
	 * bare from three threads - a data race (UB) behind the record_callback
	 * SEGV at the ownership guard (TELCORE-339). */
	switch_mutex_t *flag_mutex;
	uint32_t writes;
	uint32_t vwrites;
	const char *completion_cause;
	int start_event_sent;
	switch_event_t *variables;
	switch_mutex_t *cond_mutex;
	switch_thread_cond_t *cond;
	char *record_label;
	uint8_t stereo;
	uint8_t stereo_swap;
};

static switch_status_t record_helper_destroy(struct record_helper **rh, switch_core_session_t *session);

/* Bytes still queued for the recording thread; 0 when there is no queue at all. */
static switch_size_t record_buffer_inuse(struct record_helper *rh)
{
	switch_size_t inuse = 0;
	switch_buffer_t *tb;

	/* thread_buffer is published under flag_mutex together with the buffer it
	 * points at, so take the same snapshot every other reader takes.  Reading it
	 * bare can see it before the buffer behind it is fully created, and can see
	 * stale NULL while a recording thread is starting -- which here would read as
	 * an empty queue and cut the close budget short on a thread that is draining
	 * normally. */
	switch_mutex_lock(rh->flag_mutex);
	tb = rh->thread_buffer;
	switch_mutex_unlock(rh->flag_mutex);

	if (tb && rh->buffer_mutex) {
		switch_mutex_lock(rh->buffer_mutex);
		inuse = switch_buffer_inuse(tb);
		switch_mutex_unlock(rh->buffer_mutex);
	}

	return inuse;
}

/* Absolute position in the recording thread's byte stream: what has left the
 * queue plus what is still in it.  Queued rate boundaries are recorded against
 * this, so it must not move when the ceiling discards -- a discard leaves the
 * queue without being read, and is counted as drained for exactly that reason. */
static switch_size_t record_stream_pos(struct record_helper *rh)
{
	switch_size_t pos = 0;
	switch_buffer_t *tb;

	switch_mutex_lock(rh->flag_mutex);
	tb = rh->thread_buffer;
	switch_mutex_unlock(rh->flag_mutex);

	if (tb && rh->buffer_mutex) {
		/* Both halves under one lock: read apart they can come from different
		 * moments and the sum means nothing. */
		switch_mutex_lock(rh->buffer_mutex);
		pos = rh->bytes_out + switch_buffer_inuse(tb);
		switch_mutex_unlock(rh->buffer_mutex);
	}

	return pos;
}

/**
 * Set the recording completion cause. The cause can only be set once, to minimize the logic in the record_callback.
 * [The completion_cause strings are essentially those of an MRCP Recorder resource.]
 */
static void set_completion_cause(struct record_helper *rh, const char *completion_cause)
{
	if (!rh->completion_cause) {
		rh->completion_cause = completion_cause;
	}
}

static switch_bool_t is_silence_frame(switch_frame_t *frame, int silence_threshold, switch_codec_implementation_t *codec_impl)
{
	int16_t *fdata = (int16_t *) frame->data;
	uint32_t samples = frame->datalen / sizeof(*fdata);
	switch_bool_t is_silence = SWITCH_TRUE;
	uint32_t channel_num = 0;

	int divisor = 0;
	if (!(divisor = codec_impl->samples_per_second / 8000)) {
		divisor = 1;
	}

	/* is silence only if every channel is silent */
	for (channel_num = 0; channel_num < codec_impl->number_of_channels && is_silence; channel_num++) {
		uint32_t count = 0, j = channel_num;
		double energy = 0;
		for (count = 0; count < samples; count++) {
			energy += abs(fdata[j]);
			j += codec_impl->number_of_channels;
		}
		is_silence &= (uint32_t) ((energy / (samples / divisor)) < silence_threshold);
	}

	return is_silence;
}

static void merge_recording_variables(struct record_helper *rh, switch_event_t *event)
{
	switch_event_header_t *hi;
	if (rh->variables) {
		for (hi = rh->variables->headers; hi; hi = hi->next) {
			char buf[1024];
			char *vvar = NULL, *vval = NULL;

			vvar = (char *) hi->name;
			vval = (char *) hi->value;

			switch_assert(vvar && vval);
			switch_snprintf(buf, sizeof(buf), "Recording-Variable-%s", vvar);
			switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, buf, vval);
		}
	}
}

static void send_record_stop_event(switch_channel_t *channel, switch_codec_implementation_t *read_impl, struct record_helper *rh)
{
	switch_event_t *event;

	if (rh->fh) {
		uint32_t rate = rh->fh->samplerate ? rh->fh->samplerate : read_impl->actual_samples_per_second;
		switch_size_t current_samples_out = rh->fh->samples_out;
		switch_size_t updated_samples_out = current_samples_out;
		const char *last_record_index_str = switch_channel_get_variable(channel, "last_record_index");
		const char *prev_record_samples_str = switch_channel_get_variable(channel, "record_samples");
		int record_index = 1;

		if (!zstr(last_record_index_str) && switch_is_number(last_record_index_str)) {
			record_index = atoi(last_record_index_str) + 1;
		}
		switch_channel_set_variable_printf(channel, "last_record_index", "%d", record_index);

		if (!zstr(prev_record_samples_str) && switch_is_number(prev_record_samples_str)) {
			updated_samples_out += atoi(prev_record_samples_str);
		}

		switch_channel_set_variable_printf(channel, "record_samples", "%d", updated_samples_out);

		/* samples_out counts samples in the file, so it counts in the file's rate.  Scale before
		   dividing: record_sample_rate accepts 11025/22050/44100, and rate/1000 would truncate
		   those to 11/22/44 and report a few tenths of a percent long. */
		if (rate >= 1000) {
			switch_size_t current_record_seconds = rh->fh->samples_out / rate;
			switch_size_t current_record_ms = (switch_size_t) ((uint64_t) rh->fh->samples_out * 1000 / rate);
			switch_size_t updated_record_seconds = current_record_seconds;
			switch_size_t updated_record_ms = current_record_ms;
			const char *prev_record_sec_str = switch_channel_get_variable(channel, "record_seconds");
			const char *prev_record_ms_str = switch_channel_get_variable(channel, "record_ms");
			char buffer_name[128];

			snprintf(buffer_name, sizeof(buffer_name), "record_samples_%d", record_index);
			switch_channel_set_variable_printf(channel, buffer_name, "%d", current_samples_out);
			snprintf(buffer_name, sizeof(buffer_name), "record_seconds_%d", record_index);
			switch_channel_set_variable_printf(channel, buffer_name, "%d", current_record_seconds);
			snprintf(buffer_name, sizeof(buffer_name), "record_ms_%d", record_index);
			switch_channel_set_variable_printf(channel, buffer_name, "%d", current_record_ms);
			snprintf(buffer_name, sizeof(buffer_name), "record_url_%d", record_index);
			switch_channel_set_variable_printf(channel, buffer_name, "%s", !zstr(rh->file) ? rh->file : "");

			/* Handle labeled CDR variables if record_label is set */
			if (!zstr(rh->record_label)) {
				/* For labeled recordings, accumulate in label-specific variables */
				switch_size_t labeled_record_seconds = current_record_seconds;
				switch_size_t labeled_record_ms = current_record_ms;
				const char *prev_labeled_sec_str;
				const char *prev_labeled_ms_str;
				
				/* Get previous labeled seconds and ms if they exist */
				snprintf(buffer_name, sizeof(buffer_name), "record_%s_seconds", rh->record_label);
				prev_labeled_sec_str = switch_channel_get_variable(channel, buffer_name);
				
				snprintf(buffer_name, sizeof(buffer_name), "record_%s_ms", rh->record_label);
				prev_labeled_ms_str = switch_channel_get_variable(channel, buffer_name);
				
				/* Add to previous values if both exist (like original code) */
				if ((!zstr(prev_labeled_sec_str) && switch_is_number(prev_labeled_sec_str))
					&& (!zstr(prev_labeled_ms_str) && switch_is_number(prev_labeled_ms_str))) {
					int prev_sec = switch_safe_atoi(prev_labeled_sec_str, 0);
					int prev_ms = switch_safe_atoi(prev_labeled_ms_str, 0);
					if (prev_sec >= 0 && prev_ms >= 0) {
						labeled_record_seconds += (switch_size_t)prev_sec;
						labeled_record_ms += (switch_size_t)prev_ms;
					} else {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							"Skipping negative recording values for label '%s': seconds=%d, ms=%d\n",
							rh->record_label, prev_sec, prev_ms);
					}
				}
				
				/* Set the labeled CDR variables */
				snprintf(buffer_name, sizeof(buffer_name), "record_%s_seconds", rh->record_label);
				switch_channel_set_variable_printf(channel, buffer_name, "%d", labeled_record_seconds);
				
				snprintf(buffer_name, sizeof(buffer_name), "record_%s_ms", rh->record_label);
				switch_channel_set_variable_printf(channel, buffer_name, "%d", labeled_record_ms);
				
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
					"Recording stopped with label '%s': current=%ds/%dms, total=%ds/%dms\n",
					rh->record_label, 
					(int)current_record_seconds, (int)current_record_ms,
					(int)labeled_record_seconds, (int)labeled_record_ms);
			} else {
				/* For non-labeled recordings, accumulate in record_seconds and record_ms */
				/* Use same logic as original code - both variables must exist */
				if ((!zstr(prev_record_sec_str) && switch_is_number(prev_record_sec_str))
					&& (!zstr(prev_record_ms_str) && switch_is_number(prev_record_ms_str))) {
					int prev_sec = switch_safe_atoi(prev_record_sec_str, 0);
					int prev_ms = switch_safe_atoi(prev_record_ms_str, 0);
					if (prev_sec >= 0 && prev_ms >= 0) {
						updated_record_seconds += (switch_size_t)prev_sec;
						updated_record_ms += (switch_size_t)prev_ms;
					} else {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							"Skipping negative recording values: seconds=%d, ms=%d\n",
							prev_sec, prev_ms);
					}
				}

				switch_channel_set_variable_printf(channel, "record_seconds", "%d", updated_record_seconds);
				switch_channel_set_variable_printf(channel, "record_ms", "%d", updated_record_ms);
				
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
					"Recording stopped without label: current=%ds/%dms, total=%ds/%dms\n",
					(int)current_record_seconds, (int)current_record_ms,
					(int)updated_record_seconds, (int)updated_record_ms);
			}
		}
	}

	if (!zstr(rh->completion_cause)) {
		switch_channel_set_variable_printf(channel, "record_completion_cause", "%s", rh->completion_cause);
	}

	if (switch_event_create(&event, SWITCH_EVENT_RECORD_STOP) == SWITCH_STATUS_SUCCESS) {
		switch_channel_event_set_data(channel, event);
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Record-File-Path", rh->file);
		merge_recording_variables(rh, event);
		if (!zstr(rh->completion_cause)) {
			switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Record-Completion-Cause", rh->completion_cause);
		}
		switch_event_fire(&event);
	}

	if (rh->start_event_sent) {
		if (rh->variables) {
			const char *exec_app = NULL;
			exec_app = switch_event_get_header(rh->variables, "execute_on_record_stop");
			if (exec_app) {
				switch_channel_execute_on_value(channel, exec_app);
			}
		}
		switch_channel_execute_on(channel, "execute_on_record_stop");
		switch_channel_api_on(channel, "api_on_record_stop");
	}

	rh->start_event_sent = 0;
}

static void send_record_error_event(switch_channel_t *channel, const char* file, const char* error)
{
	switch_event_t *event;
	if (switch_event_create_subclass(&event, SWITCH_EVENT_CUSTOM, "record_session_error") == SWITCH_STATUS_SUCCESS) {
		switch_channel_event_set_data(channel, event);
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Record-File-Path", file);
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Record-Error", error);
		switch_event_fire(&event);
	}
}

/* Hand a new input rate to whoever owns fh->native_rate.

   With a recording thread that owner is the thread, not us, so the rate travels with the
   point in the byte stream where it takes effect: the change is queued as a boundary at the
   absolute position of everything enqueued so far.  The thread applies a boundary only once
   it has drained up to it, and never reads across one, so no chunk is ever written at a rate
   it was not recorded at.  Publishing the rate on its own would be applied to whatever chunk
   the thread happens to read next -- up to a full bsize of purely old-rate audio, more if the
   thread is behind -- which is what the boundary exists to prevent.

   Every boundary is kept.  thread_buffer is unbounded by design, so a blocking sink can leave
   an arbitrary backlog and several rate changes can be in flight at once; a single slot would
   write the audio between the first two at the rate that preceded both. */
static void record_set_native_rate(struct record_helper *rh, uint32_t rate, switch_buffer_t *thread_buffer)
{
	if (thread_buffer) {
		struct record_rate_boundary boundary;

		switch_mutex_lock(rh->buffer_mutex);
		boundary.pos = rh->bytes_out + switch_buffer_inuse(thread_buffer);
		boundary.rate = rate;
		switch_buffer_write(rh->rate_buffer, &boundary, sizeof(boundary));
		rh->queued_native_rate = rate;
		switch_mutex_unlock(rh->buffer_mutex);
	} else {
		rh->fh->native_rate = rate;
	}
}

/* The bug hands out audio at the session read codec rate, which can change mid-call.  The
   file keeps the rate it was opened with, so tell the file handle the new input rate and let
   it resample.

   thread_buffer is the caller's snapshot of rh->thread_buffer, which is published under
   flag_mutex and so is never read bare here or in record_set_native_rate(); NULL means no
   recording thread is running and the file handle is the caller's to touch. */
static void record_follow_frame_rate(struct record_helper *rh, switch_core_session_t *session, switch_frame_t *frame,
									 switch_buffer_t *thread_buffer)
{
	uint32_t old_rate;

	if (!rh->fh || !frame->rate) {
		return;
	}

	if (thread_buffer) {
		switch_mutex_lock(rh->buffer_mutex);
		old_rate = switch_buffer_inuse(rh->rate_buffer) ? rh->queued_native_rate : rh->fh->native_rate;
		switch_mutex_unlock(rh->buffer_mutex);
	} else {
		old_rate = rh->fh->native_rate;
	}

	if (frame->rate == old_rate) {
		return;
	}

	record_set_native_rate(rh, frame->rate, thread_buffer);

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
					  "Record session %s input sample rate changed: %d -> %d\n", rh->file, old_rate, frame->rate);
}

static void *SWITCH_THREAD_FUNC recording_thread(switch_thread_t *thread, void *obj)
{
	switch_media_bug_t *bug = (switch_media_bug_t *) obj;
	switch_core_session_t *session = switch_core_media_bug_get_session(bug);
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct record_helper *rh;
	switch_size_t held = 0, used = 0;
	switch_size_t bsize = SWITCH_RECOMMENDED_BUFFER_SIZE, samples = 0, inuse = 0, readlen = 0, bytes = 0;
	struct record_rate_boundary boundary;
	unsigned char *data;
	int channels = 1;
	switch_buffer_t *thread_buffer = NULL, *rate_buffer = NULL;
	switch_codec_implementation_t read_impl = { 0 };

	if (switch_core_session_read_lock(session) != SWITCH_STATUS_SUCCESS) {
		return NULL;
	}

	rh = switch_core_media_bug_get_user_data(bug);
	switch_buffer_create_dynamic(&rate_buffer, sizeof(struct record_rate_boundary) * 8, sizeof(struct record_rate_boundary) * 8, 0);
	switch_buffer_create_dynamic(&thread_buffer, SWITCH_MAX_L16, SWITCH_MAX_L16, 0);

	/* Publish the buffers and readiness together, so a media-thread callback
	 * that observes the buffer pointer also observes a fully created buffer -
	 * rate_buffer included, since record_set_native_rate() writes a boundary
	 * into it on the strength of having seen thread_buffer. */
	switch_mutex_lock(rh->flag_mutex);
	rh->rate_buffer = rate_buffer;
	rh->thread_buffer = thread_buffer;
	rh->thread_ready = 1;
	channels = switch_core_media_bug_test_flag(bug, SMBF_STEREO) ? 2 : rh->read_impl.number_of_channels;
	switch_mutex_unlock(rh->flag_mutex);

	data = switch_core_alloc(rh->helper_pool,
							 SWITCH_MAX_L16 + (rh->timing ? (RECORD_LOOKAHEAD + 1) * rh->timing->bytes : 0));

	while(switch_test_flag(rh->fh, SWITCH_FILE_OPEN)) {
		int thread_ready, needs_transfer;
		int finish = 0;
		if (used) {
			held -= used;
			if (held) memmove(data, data + used, held);
			used = 0;
		}

		switch_mutex_lock(rh->flag_mutex);
		thread_ready = rh->thread_ready;
		needs_transfer = rh->thread_needs_transfer;
		switch_mutex_unlock(rh->flag_mutex);

		if (held && (needs_transfer || held >= rh->timing->bytes)) {
			samples = record_prefix(rh->timing, data, held, &used, needs_transfer) / 2 / channels;
			if (samples) goto write_audio;
			if (used) continue;
		}
		if (needs_transfer) {
			switch_core_session_t *target;
			switch_media_bug_t *new_bug = NULL;
			int committed = 0;

			switch_mutex_lock(rh->flag_mutex);
			target = rh->recording_session;
			switch_mutex_unlock(rh->flag_mutex);

			if (switch_core_session_read_lock(target) != SWITCH_STATUS_SUCCESS) {
				/* Wait until recording is reverted to the original session */
				switch_mutex_lock(rh->cond_mutex);
				switch_thread_cond_timedwait(rh->cond, rh->cond_mutex, RECORDING_THREAD_COND_TIMEOUT_US);
				switch_mutex_unlock(rh->cond_mutex);
				continue;
			}

			/* Commit the transfer atomically: the offer may have been
			 * withdrawn by record_callback(INIT)'s sanity timeout while we
			 * were acquiring the lock - its cancel and our commit are mutually
			 * exclusive under flag_mutex, so exactly one side wins. */
			switch_mutex_lock(rh->flag_mutex);
			if (rh->thread_needs_transfer && rh->recording_session == target) {
				new_bug = rh->bug;
				rh->thread_needs_transfer = 0;
				committed = 1;
			}
			switch_mutex_unlock(rh->flag_mutex);

			if (!committed) {
				/* Offer withdrawn (INIT timed out and reverted); stay put. */
				switch_core_session_rwunlock(target);
				continue;
			}

			switch_core_session_rwunlock(session);
			session = target;
			channel = switch_core_session_get_channel(session);
			bug = new_bug;

			switch_mutex_lock(rh->flag_mutex);
			channels = switch_core_media_bug_test_flag(bug, SMBF_STEREO) ? 2 : rh->read_impl.number_of_channels;
			switch_mutex_unlock(rh->flag_mutex);

			/* Erasing the obj variable for safety because we transferred (we are under another bug) */
			obj = NULL;
		}

		if (switch_core_file_has_video(rh->fh, SWITCH_TRUE)) {
			switch_core_session_get_read_impl(session, &read_impl);
			if (read_impl.decoded_bytes_per_packet > 0 && read_impl.decoded_bytes_per_packet <= SWITCH_RECOMMENDED_BUFFER_SIZE) {
				bsize = read_impl.decoded_bytes_per_packet;
			}
		}

		switch_mutex_lock(rh->buffer_mutex);
		inuse = switch_buffer_inuse(rh->thread_buffer);

		if (rh->timing && held && (!thread_ready || switch_channel_down_nosig(channel)) && !inuse) {
			switch_mutex_unlock(rh->buffer_mutex);
			finish = 1;
			goto select_audio;
		}
		if ((!thread_ready || switch_channel_down_nosig(channel)) && !inuse) {
			switch_mutex_unlock(rh->buffer_mutex);
			break;
		}

		if (!inuse) {
			switch_mutex_unlock(rh->buffer_mutex);
			if (thread_ready) {
				/* Hold cond_mutex only while actually waiting. Holding it
				 * across the whole loop body (as before) meant a busy drain -
				 * e.g. slow storage - blocked record_callback(INIT/CLOSE) on
				 * this mutex indefinitely. Signals sent while we are not
				 * waiting are compensated by the timedwait timeout and the
				 * flag re-check at the top of the loop. */
				switch_mutex_lock(rh->cond_mutex);
				switch_thread_cond_timedwait(rh->cond, rh->cond_mutex, RECORDING_THREAD_COND_TIMEOUT_US);
				switch_mutex_unlock(rh->cond_mutex);
			}
			continue;
		}

		readlen = bsize;

		while (switch_buffer_peek(rh->rate_buffer, &boundary, sizeof(boundary)) == sizeof(boundary)) {
			if (boundary.pos > rh->bytes_out) {
				if (boundary.pos - rh->bytes_out < readlen) {
					/* stop short of the change so this chunk is all one rate */
					readlen = boundary.pos - rh->bytes_out;
				}
				break;
			}

			if (held) {
				switch_mutex_unlock(rh->buffer_mutex);
				finish = 1;
				goto select_audio;
			}
			/* the audio recorded at the old rate has drained, so the change takes effect here */
			rh->fh->native_rate = boundary.rate;
			switch_buffer_toss(rh->rate_buffer, sizeof(boundary));
		}

		if (rh->timing && held >= RECORD_LOOKAHEAD * rh->timing->bytes) {
			switch_mutex_unlock(rh->buffer_mutex);
			finish = 1;
			goto select_audio;
		}
		bytes = switch_buffer_read(rh->thread_buffer, data + held, readlen);
		samples = bytes / 2 / channels;
		rh->bytes_out += bytes;

		switch_mutex_unlock(rh->buffer_mutex);

		if (rh->timing) {
			held += bytes;
		select_audio:
			samples = record_prefix(rh->timing, data, held, &used, finish) / 2 / channels;
			if (!samples) continue;
		}
	write_audio:
		if (switch_core_file_write(rh->fh, data, &samples) != SWITCH_STATUS_SUCCESS) {
			switch_time_t now = switch_micro_time_now();

			rh->write_errors++;

			if (!rh->first_write_error) {
				rh->first_write_error = now;
			}

			/* Rate limited.  A write that fails immediately -- an unreachable recorder,
			 * rather than one that blocks -- would otherwise log once per frame, about
			 * fifty lines a second for every affected recording. */
			if (rh->write_errors == 1 || (now - rh->last_write_error_log) > 5000000) {
				rh->last_write_error_log = now;
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
								  "Error writing %s (%u consecutive)\n", rh->log_file, rh->write_errors);
			}

			/* File write failed */
			set_completion_cause(rh, "uri-failure");
			if (rh->hangup_on_error) {
				switch_channel_hangup(channel, SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER);
				switch_core_session_reset(session, SWITCH_TRUE, SWITCH_TRUE);
			}

			/* Give up once the failure is plainly not transient.  While writes could
			 * only fail slowly this loop just blocked; now that a dead destination
			 * fails instantly, carrying on would spin at frame rate for the rest of
			 * the call.  The grace period still rides out a brief hiccup. */
			if (rh->stop_write_on_error ||
				(rh->write_error_grace_ms > 0 && (now - rh->first_write_error) >= (switch_time_t) rh->write_error_grace_ms * 1000)) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
								  "Giving up on %s after %u write errors over %dms (grace %dms); stopping this recording\n",
								  rh->log_file, rh->write_errors, (int) ((now - rh->first_write_error) / 1000),
								  rh->write_error_grace_ms);
				switch_set_flag(bug, SMBF_PRUNE);
				break;
			}
		} else {
			/* A held prefix can drain across many writes after the queue is empty. */
			if (rh->timing && rh->close_timeout_ms > 0 && samples) {
				switch_atomic_inc(&rh->timing->completed_batches);
			}
			/* Consecutive, so a recovered write clears the tally. */
			rh->write_errors = 0;
			rh->first_write_error = 0;
		}
	}

	switch_core_session_rwunlock(session);

	/* Last thing before exiting: the close path polls this to decide whether the thread
	 * is still flushing normally or is stuck and needs its I/O aborted. */
	switch_atomic_set(&rh->thread_done, 1);

	return NULL;
}

static void record_helper_post_process(struct record_helper *rh, switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	const char *var = NULL;
	const char *post_process_exec = NULL;
	if (rh->variables && (post_process_exec = switch_event_get_header(rh->variables, SWITCH_RECORD_POST_PROCESS_EXEC_APP_VARIABLE))) {
		switch_channel_execute_on_value(channel, post_process_exec);
	}
	switch_channel_execute_on(channel, SWITCH_RECORD_POST_PROCESS_EXEC_APP_VARIABLE);

	if ((var = switch_channel_get_variable(channel, SWITCH_RECORD_POST_PROCESS_EXEC_API_VARIABLE))) {
		char *cmd = switch_core_session_strdup(session, var);
		char *data, *expanded = NULL;
		switch_stream_handle_t stream = { 0 };

		SWITCH_STANDARD_STREAM(stream);

		if ((data = strchr(cmd, ':'))) {
			*data++ = '\0';
			expanded = switch_channel_expand_variables(channel, data);
		}

		switch_api_execute(cmd, expanded, session, &stream);

		if (expanded && expanded != data) {
			free(expanded);
		}

		switch_safe_free(stream.data);

	}

}

static switch_bool_t record_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type);
int record_observe(switch_media_bug_t *b, switch_frame_t *f, uint32_t flags, uint32_t ts, uint32_t ss, uint16_t seq, int replaced)
{
	struct record_helper *rh;
	struct record_timing *t;
	switch_timer_t *tm;
	int exclude = 0;
	if (b->callback != record_callback || !b->user_data) return 0;
	rh = b->user_data;
	if (!(t = rh->timing)) return 0;
	tm = switch_core_media_get_timer(b->session, SWITCH_MEDIA_TYPE_AUDIO);
	switch_mutex_lock(t->mutex);
	if (replaced || !tm || switch_test_flag(b, SMBF_MASK)) t->bypass = 1;
	if (!t->bypass) {
		struct record_epoch *e = &t->epoch;
		uint32_t opening_distance = 0;
		if (e->ready && (e->timer != tm || t->count >= 50)) e->ready = 0;
		if (e->ready && !(flags & SFF_CNG)) {
			uint32_t delta = ts - e->ts;
			uint32_t advance = record_distance(delta, t->step, (uint16_t)(seq - e->seq));
			uint32_t distance = t->opening_steps + advance;
			if (!(flags & SFF_RAW_RTP) || (flags & SFF_PLC) || ss != e->ssrc || !advance ||
				distance > e->fill + 1 + t->count || f->channels != 1 ||
				f->datalen != t->bytes / 2 || f->datalen > 1920) {
				e->ready = 0;
			} else {
				opening_distance = advance;
				if (distance <= e->fill) {
					/* Validate adjacent packets, but count elapsed media from
					 * the original boundary even across regenerated sequences. */
					e->seq = seq;
					e->ts = ts;
					t->opening_steps = distance;
					exclude = 1;
				} else {
					/* Resolve all opening slots once, relative to the recording
					 * boundary, not the last excluded packet. Preserve true loss. */
					uint32_t lost = distance - e->fill - 1;
					uint32_t j;
					for (j = lost; j < t->count; j++) {
						if (t->opening_repeats) {
							t->state[j] = CONFIRMED_REPEAT;
							t->opening_repeats--;
						} else {
							t->state[j] = POSSIBLE_FILL;
						}
					}
					e->ready = 0;
				}
			}
		}
		observe_interval(t, f, flags, ts, ss, seq, tm, exclude, opening_distance);
	}
	switch_mutex_unlock(t->mutex);
	return exclude;
}
static switch_bool_t record_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	switch_core_session_t *session = switch_core_media_bug_get_session(bug);
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct record_helper *rh = (struct record_helper *) user_data;
	switch_event_t *event;
	switch_frame_t *nframe;
	switch_size_t len = 0;
	int mask = switch_core_media_bug_test_flag(bug, SMBF_MASK);
	unsigned char null_data[SWITCH_RECOMMENDED_BUFFER_SIZE] = {0};
	int transferred_away;

	/* CLOSE clears the core's handle, and switch_core_media_bug_close() calls
	 * back without checking user_data, so we can arrive with none. */
	if (!rh) {
		return SWITCH_FALSE;
	}

	/* Check if the recording was transferred (see recording_follow_transfer) */
	switch_mutex_lock(rh->flag_mutex);
	transferred_away = (rh->recording_session != session);
	switch_mutex_unlock(rh->flag_mutex);
	if (transferred_away) {
		return SWITCH_FALSE;
	}

	switch (type) {
	case SWITCH_ABC_TYPE_INIT:
		{
			const char *var = get_recording_var(channel, rh->variables, "RECORD_USE_THREAD");
			switch_codec_implementation_t read_impl_tmp = { 0 };
			int transfer_pending, thread_ready;

			switch_core_session_get_read_impl(session, &read_impl_tmp);
			switch_mutex_lock(rh->flag_mutex);
			rh->read_impl = read_impl_tmp;

			/* Check if recording is transferred from another session */
			transfer_pending = (rh->transfer_from_session && rh->transfer_from_session != rh->recording_session);
			if (transfer_pending && rh->timing) {
				switch_mutex_lock(rh->timing->mutex);
				rh->timing->bypass = 1;
				switch_mutex_unlock(rh->timing->mutex);
			}
			thread_ready = rh->thread_ready;
			switch_mutex_unlock(rh->flag_mutex);

			if (transfer_pending) {

				/* If there is a thread, we need to re-initiate it */
				if (thread_ready) {
					switch_media_bug_t *oldbug;
					int sanity = 200;
					int cancelled = 0;

					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Re-initiating recording thread for file %s\n", rh->file);

					/* Publish the transfer offer atomically. */
					switch_mutex_lock(rh->flag_mutex);
					oldbug = rh->bug;
					rh->bug = bug;
					rh->thread_needs_transfer = 1;
					switch_mutex_unlock(rh->flag_mutex);

					switch_mutex_lock(rh->cond_mutex);
					switch_thread_cond_signal(rh->cond);
					switch_mutex_unlock(rh->cond_mutex);

					while (--sanity > 0) {
						int pending;

						switch_mutex_lock(rh->flag_mutex);
						pending = rh->thread_needs_transfer;
						switch_mutex_unlock(rh->flag_mutex);
						if (!pending) break;
						switch_yield(10000);
					}

					/* Withdraw the offer atomically: either we cancel it here
					 * or the thread commits it in recording_thread() - never
					 * both. The old bare-field check raced the thread's commit
					 * (its retries and this timeout are both ~2s), and the
					 * loser worked with a bug that no longer existed. */
					switch_mutex_lock(rh->flag_mutex);
					if (rh->thread_needs_transfer) {
						rh->bug = oldbug;
						rh->thread_needs_transfer = 0;
						cancelled = 1;
					}
					switch_mutex_unlock(rh->flag_mutex);

					if (cancelled) {
						switch_core_session_t *from;

						switch_mutex_lock(rh->flag_mutex);
						from = rh->transfer_from_session;
						switch_mutex_unlock(rh->flag_mutex);

						switch_core_session_get_read_impl(from, &read_impl_tmp);

						switch_mutex_lock(rh->flag_mutex);
						rh->read_impl = read_impl_tmp;
						switch_mutex_unlock(rh->flag_mutex);

						return SWITCH_FALSE;
					}
				}

				if (rh->fh) {
					uint32_t native_rate;
					switch_buffer_t *tb;

					switch_mutex_lock(rh->flag_mutex);
					native_rate = rh->read_impl.actual_samples_per_second;
					tb = rh->thread_buffer;
					switch_mutex_unlock(rh->flag_mutex);

					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Record session sample rate: %d -> %d\n", rh->fh->native_rate, rh->fh->samplerate);
					/* The recording thread is running and owns fh->native_rate, so go through the
					   publisher rather than assigning it here.  This rate is queued as a boundary at
					   the end of whatever the old session left behind, so that audio still drains at
					   the rates it was recorded at and the transfer's rate takes effect only after
					   it. */
					record_set_native_rate(rh, native_rate, tb);
					if (switch_core_file_has_video(rh->fh, SWITCH_TRUE)) {
						switch_core_media_bug_set_media_params(bug, &rh->fh->mm);
					}
				}

				switch_mutex_lock(rh->flag_mutex);
				rh->transfer_from_session = NULL;
				rh->transfer_complete = 1;
				switch_mutex_unlock(rh->flag_mutex);

				break;
			}

			/* Required for potential record_transfer */
			switch_mutex_lock(rh->flag_mutex);
			rh->bug = bug;
			switch_mutex_unlock(rh->flag_mutex);
			
			if (!rh->native && rh->fh && (zstr(var) || switch_true(var))) {
				switch_threadattr_t *thd_attr = NULL;
				int sanity = 200;

				switch_mutex_init(&rh->buffer_mutex, SWITCH_MUTEX_NESTED, rh->helper_pool);
				switch_mutex_init(&rh->cond_mutex, SWITCH_MUTEX_NESTED, rh->helper_pool);
				switch_thread_cond_create(&rh->cond, rh->helper_pool);
				switch_threadattr_create(&thd_attr, rh->helper_pool);
				switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);
				switch_threadattr_priority_set(thd_attr, SWITCH_PRI_LOW);
				switch_thread_create(&rh->thread, thd_attr, recording_thread, bug, rh->helper_pool);

				while (--sanity > 0) {
					int ready;

					switch_mutex_lock(rh->flag_mutex);
					ready = rh->thread_ready;
					switch_mutex_unlock(rh->flag_mutex);
					if (ready) break;
					switch_yield(10000);
				}
			}

			/* Only a ready worker can resolve the intervals marked by the producer. */
			if (rh->timing) {
				switch_mutex_lock(rh->flag_mutex);
				thread_ready = rh->thread_ready && rh->thread_buffer;
				switch_mutex_unlock(rh->flag_mutex);
				if (!thread_ready) {
					switch_mutex_lock(rh->timing->mutex);
					rh->timing->bypass = 1;
					switch_mutex_unlock(rh->timing->mutex);
				}
			}

			if(rh->start_event_sent == 0) {
				rh->start_event_sent = 1;
				if (switch_event_create(&event, SWITCH_EVENT_RECORD_START) == SWITCH_STATUS_SUCCESS) {
					switch_channel_event_set_data(channel, event);
					switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Record-File-Path", rh->file);
					merge_recording_variables(rh, event);
					switch_event_fire(&event);
				}
				if (rh->variables) {
					const char *exec_app = NULL;
					exec_app = switch_event_get_header(rh->variables, "execute_on_record_start");
					if (exec_app) {
						switch_channel_execute_on_value(channel, exec_app);
					}
				}
				switch_channel_execute_on(channel, "execute_on_record_start");
				switch_channel_api_on(channel, "api_on_record_start");
			}

			rh->silence_time = switch_micro_time_now();
			rh->silence_timeout_ms = rh->initial_timeout_ms;
			rh->speech_detected = SWITCH_FALSE;
			rh->completion_cause = NULL;

			if (rh->fh) {
				switch_buffer_t *tb;

				switch_mutex_lock(rh->flag_mutex);
				tb = rh->thread_buffer;
				switch_mutex_unlock(rh->flag_mutex);

				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Record session sample rate: %d -> %d\n", rh->fh->native_rate, rh->fh->samplerate);
				/* The recording thread was started just above and owns fh->native_rate from here on.
				   Nothing is queued yet, so the publisher applies this before the first write. */
				record_set_native_rate(rh, rh->read_impl.actual_samples_per_second, tb);
				if (switch_core_file_has_video(rh->fh, SWITCH_TRUE)) {
					switch_core_media_bug_set_media_params(bug, &rh->fh->mm);
					switch_core_session_request_video_refresh(session);
					switch_core_media_gen_key_frame(session);
				}
			}
		}
		break;
	case SWITCH_ABC_TYPE_TAP_NATIVE_READ:
		{
			switch_time_t now = switch_time_now();
			switch_time_t diff;

			rh->rready = 1;

			nframe = switch_core_media_bug_get_native_read_frame(bug);
			len = nframe->datalen;

			if (!rh->wready) {
				unsigned char fill_data[SWITCH_RECOMMENDED_BUFFER_SIZE] = {0};
				switch_size_t fill_len = len;

				switch_core_gen_encoded_silence(fill_data, &rh->read_impl, len);
				switch_core_file_write(&rh->out_fh, fill_data, &fill_len);
			}


			if (rh->last_read_time && rh->last_read_time < now) {
				diff = (now - rh->last_read_time) / rh->read_impl.microseconds_per_packet;

				if (diff > 3) {
					unsigned char fill_data[SWITCH_RECOMMENDED_BUFFER_SIZE] = {0};
					switch_core_gen_encoded_silence(fill_data, &rh->read_impl, len);

					while(diff > 1) {
						switch_size_t fill_len = len;
						switch_core_file_write(&rh->in_fh, fill_data, &fill_len);
						diff--;
					}
				}
			}

			switch_core_file_write(&rh->in_fh, mask ? null_data : nframe->data, &len);
			rh->last_read_time = now;
			rh->writes++;
		}
		break;
	case SWITCH_ABC_TYPE_TAP_NATIVE_WRITE:
		{
			switch_time_t now = switch_time_now();
			switch_time_t diff;
			rh->wready = 1;

			nframe = switch_core_media_bug_get_native_write_frame(bug);
			len = nframe->datalen;

			if (!rh->rready) {
				unsigned char fill_data[SWITCH_RECOMMENDED_BUFFER_SIZE] = {0};
				switch_size_t fill_len = len;
				switch_core_gen_encoded_silence(fill_data, &rh->read_impl, len);
				switch_core_file_write(&rh->in_fh, fill_data, &fill_len);
			}




			if (rh->last_write_time && rh->last_write_time < now) {
				diff = (now - rh->last_write_time) / rh->read_impl.microseconds_per_packet;

				if (diff > 3) {
					unsigned char fill_data[SWITCH_RECOMMENDED_BUFFER_SIZE] = {0};
					switch_core_gen_encoded_silence(fill_data, &rh->read_impl, len);

					while(diff > 1) {
						switch_size_t fill_len = len;
						switch_core_file_write(&rh->out_fh, fill_data, &fill_len);
						diff--;
					}
				}
			}

			switch_core_file_write(&rh->out_fh, mask ? null_data : nframe->data, &len);
			rh->last_write_time = now;
			rh->writes++;
		}
		break;
	case SWITCH_ABC_TYPE_CLOSE:
		{
			switch_codec_implementation_t read_impl = { 0 };
			switch_core_session_get_read_impl(session, &read_impl);

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Stop recording file %s\n", rh->file);
			switch_channel_set_private(channel, rh->file, NULL);

			if (rh->native) {
				switch_core_file_close(&rh->in_fh);
				switch_core_file_close(&rh->out_fh);
			} else if (rh->fh) {
				switch_size_t len;
				uint8_t data[SWITCH_MAX_L16];
				switch_frame_t frame = { 0 };
				const char *file_trimmed_ms = NULL;
				const char *file_size = NULL;
				const char *file_trimmed = NULL;

				/* Join whenever a thread was created, not only when it reached
				 * thread_ready: closing during thread startup used to skip the
				 * join and then free the helper pool under the starting
				 * thread's feet. */
				if (rh->thread) {
					switch_status_t st;

					switch_mutex_lock(rh->flag_mutex);
					rh->thread_ready = 0;
					switch_mutex_unlock(rh->flag_mutex);

					/* trylock, not lock: the recording thread holds cond_mutex for its
					 * whole loop and only drops it inside cond_timedwait, so a blocking
					 * acquire here would wait out the very write we are trying to bound
					 * -- before reaching the budget below.  Failing to acquire means the
					 * thread is working rather than waiting, so there is no one to wake;
					 * it rechecks thread_ready within RECORDING_THREAD_COND_TIMEOUT_US
					 * anyway.  Same reasoning as the trylock on the READ_PING path. */
					if (switch_mutex_trylock(rh->cond_mutex) == SWITCH_STATUS_SUCCESS) {
						switch_thread_cond_signal(rh->cond);
						switch_mutex_unlock(rh->cond_mutex);
					}

					/* The join is what lets the recording thread flush whatever is still
					 * queued, so it must not be cut short in the normal case.  But if that
					 * thread is blocked writing to an unresponsive recorder, an untimed
					 * join holds up the hangup for as long as the write blocks.  Give it a
					 * budget, then abort its I/O so the join can complete. */
					if (rh->close_timeout_ms > 0) {
						int stalled_ms = 0, total_ms = 0;
						int max_total_ms = rh->close_timeout_ms * 10;
						switch_size_t last_inuse = record_buffer_inuse(rh);
						uint32_t completed = rh->timing ? switch_atomic_read(&rh->timing->completed_batches) : 0;

						/* The budget measures lack of *progress*, not elapsed time.  A
						 * thread draining a backlog to a slow-but-working recorder is
						 * doing exactly what this join exists to allow, and cutting it
						 * off would discard audio already captured.  Check both queue drain
						 * and successful writes of already dequeued audio.  The total
						 * cap is the backstop, so trickling progress cannot hold the
						 * channel up indefinitely either. */
						while (!switch_atomic_read(&rh->thread_done) && stalled_ms < rh->close_timeout_ms && total_ms < max_total_ms) {
							switch_size_t inuse;
							uint32_t written;

							switch_yield(10000);
							stalled_ms += 10;
							total_ms += 10;

							inuse = record_buffer_inuse(rh);

							written = rh->timing ? switch_atomic_read(&rh->timing->completed_batches) : 0;
							if (inuse < last_inuse || written != completed) {
								stalled_ms = 0;
							}

							completed = written;
							last_inuse = inuse;
						}

						if (!switch_atomic_read(&rh->thread_done)) {
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
											  "Recording thread for %s made no progress for %dms (%dms total); aborting its I/O "
											  "so the channel can go down\n", rh->log_file, stalled_ms, total_ms);
							set_completion_cause(rh, "uri-failure");
							switch_core_file_command(rh->fh, SCFC_ABORT_IO);
						}
					}

					switch_thread_join(&st, rh->thread);
					rh->thread = NULL;
				}

				if (rh->thread_buffer) {
					switch_buffer_destroy(&rh->thread_buffer);
					switch_buffer_destroy(&rh->rate_buffer);
				}

				frame.data = data;
				frame.buflen = SWITCH_MAX_L16;

				while (switch_core_media_bug_read(bug, &frame, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS) {
					len = (switch_size_t) frame.datalen / 2;

					/* the recording thread is joined and its buffer destroyed above */
					record_follow_frame_rate(rh, session, &frame, NULL);

					if (len && switch_core_file_write(rh->fh, mask ? null_data : data, &len) != SWITCH_STATUS_SUCCESS) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error writing %s\n", rh->file);
						/* File write failed */
						set_completion_cause(rh, "uri-failure");
						if (rh->hangup_on_error) {
							switch_channel_hangup(channel, SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER);
							switch_core_session_reset(session, SWITCH_TRUE, SWITCH_TRUE);
						}
						send_record_stop_event(channel, &read_impl, rh);

						if (rh->file && switch_channel_get_private(channel, rh->file) == bug) {
							switch_channel_set_private(channel, rh->file, NULL);
						}

						/* Clear before releasing: the core hands user_data back at
						 * SWITCH_ABC_TYPE_DESTROY_USER_DATA, and video_bug_thread()
						 * reads it until close() clears bug->ready after this returns.
						 * This narrows that race to the few instructions between the
						 * read and the lock - it does not close it, since remove() and
						 * prune() release bug_rwlock before closing. Joining the video
						 * thread before CLOSE would. */
						switch_core_media_bug_set_user_data(bug, NULL);
						record_helper_destroy(&rh, session);

						return SWITCH_FALSE;
					}
				}


				//if (switch_core_file_has_video(rh->fh, SWITCH_TRUE)) {
					//switch_core_media_set_video_file(session, NULL, SWITCH_RW_READ);
					//switch_channel_clear_flag_recursive(session->channel, CF_VIDEO_DECODED_READ);
				//}


				switch_core_file_pre_close(rh->fh);
				switch_core_file_get_string(rh->fh, SWITCH_AUDIO_COL_STR_FILE_SIZE, &file_size);
				switch_core_file_get_string(rh->fh, SWITCH_AUDIO_COL_STR_FILE_TRIMMED, &file_trimmed);
				switch_core_file_get_string(rh->fh, SWITCH_AUDIO_COL_STR_FILE_TRIMMED_MS, &file_trimmed_ms);
				if (file_trimmed_ms) switch_channel_set_variable(channel, "record_trimmed_ms", file_trimmed_ms);
				if (file_size) switch_channel_set_variable(channel, "record_file_size", file_size);
				if (file_trimmed) switch_channel_set_variable(channel, "record_trimmed", file_trimmed);
				switch_core_file_close(rh->fh);

				if (!rh->writes && !rh->vwrites && !switch_test_flag(rh->fh, SWITCH_FILE_WRITE_APPEND)) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Discarding empty file %s\n", rh->file);
					switch_channel_set_variable(channel, "RECORD_DISCARDED", "true");
					switch_file_remove(rh->file, switch_core_session_get_pool(session));
					set_completion_cause(rh, "empty-file");
				} else if ((rh->fh->samples_out < rh->fh->samplerate * rh->min_sec) && !switch_test_flag(rh->fh, SWITCH_FILE_WRITE_APPEND)) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Discarding short file %s\n", rh->file);
					switch_channel_set_variable(channel, "RECORD_DISCARDED", "true");
					switch_file_remove(rh->file, switch_core_session_get_pool(session));
					set_completion_cause(rh, "input-too-short");
				} else {

					if (switch_channel_down_nosig(channel)) {
						/* We got hung up */
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Channel is hung up\n");
						if (rh->speech_detected) {
							/* Treat it as equivalent with final-silence */
							set_completion_cause(rh, "success-silence");
						} else {
							/* Treat it as equivalent with inital-silence timeout */
							set_completion_cause(rh, "no-input-timeout");
						}
					} else {
						/* Set the completion_cause to maxtime reached, unless it's already set */
						set_completion_cause(rh, "success-maxtime");
					}
				}
			}

			send_record_stop_event(channel, &read_impl, rh);
			record_helper_post_process(rh, session);

			/* Drop the channel-private handle if it still points at this bug,
			 * so a stopped/closed recording never leaves a dangling handle
			 * behind (which would both crash by-name operations and block
			 * re-recording the same file on this channel). */
			if (rh->file && switch_channel_get_private(channel, rh->file) == bug) {
				switch_channel_set_private(channel, rh->file, NULL);
			}

			/* Clear before releasing (see the write-failure path above). */
			switch_core_media_bug_set_user_data(bug, NULL);
			record_helper_destroy(&rh, session);
		}

		break;
	case SWITCH_ABC_TYPE_READ_PING:

		{
			switch_media_bug_t *cur_bug;

			switch_mutex_lock(rh->flag_mutex);
			cur_bug = rh->bug;
			switch_mutex_unlock(rh->flag_mutex);

			if (cur_bug && switch_test_flag(cur_bug, SMBF_PRUNE) == SWITCH_TRUE) {
				// recording_thread detected failure, need to clean up
				return SWITCH_FALSE;
			}
		}
		
		if (rh->fh) {
			switch_size_t len;
			uint8_t data[SWITCH_MAX_L16];
			switch_frame_t frame = { 0 };
			switch_status_t status;
			int i = 0;

			frame.data = data;
			frame.buflen = SWITCH_MAX_L16;

			for (;;) {
				status = switch_core_media_bug_read(bug, &frame, i++ == 0 ? SWITCH_FALSE : SWITCH_TRUE);

				if (status != SWITCH_STATUS_SUCCESS || !frame.datalen) {
					break;
				} else {
					switch_buffer_t *tb;

					len = (switch_size_t) frame.datalen / 2 / frame.channels;

					switch_mutex_lock(rh->flag_mutex);
					tb = rh->thread_buffer;
					switch_mutex_unlock(rh->flag_mutex);

					record_follow_frame_rate(rh, session, &frame, tb);

					if (tb) {
						switch_size_t dropped = 0;

						switch_mutex_lock(rh->buffer_mutex);

						/* If the recording thread is stalled -- typically blocked writing to
						 * an unresponsive recorder -- this queue would otherwise grow for the
						 * rest of the call.  Discard the oldest audio to stay under the
						 * ceiling: the recording is already damaged, and unbounded growth
						 * would put the whole box at risk rather than just this call. */
						if (rh->buffer_max_bytes) {
							switch_size_t inuse = switch_buffer_inuse(tb);

							if (inuse + frame.datalen > rh->buffer_max_bytes) {
								switch_size_t align = 2 * (frame.channels ? frame.channels : 1);
								switch_size_t excess = (inuse + frame.datalen) - rh->buffer_max_bytes;

								/* Round the discard up to a whole sample frame.  Dropping a
								 * partial one would byte-shift every sample after it, and
								 * swap the channels in stereo -- corruption rather than a
								 * gap.  The arithmetic keeps this aligned today; making it
								 * explicit stops a later change to the ceiling from
								 * quietly breaking it. */
								excess = ((excess + align - 1) / align) * align;

								/* switch_buffer_toss() returns what is left, not what it
								 * discarded, so work out the loss ourselves: it drops
								 * min(excess, inuse). */
								dropped = excess > inuse ? inuse : excess;
								switch_buffer_toss(tb, excess);
								rh->buffer_dropped_bytes += dropped;

								/* Queued rate changes are absolute positions in this stream
								 * (bytes_out + inuse), and the recording thread only advances
								 * bytes_out for what it reads.  Discarded bytes leave the queue
								 * without being read, so without this the two drift apart by
								 * every byte ever dropped and a rate change is applied that far
								 * into the wrong audio.  Counting the discard as drained keeps
								 * bytes_out + inuse invariant, and lets the thread apply and
								 * retire any boundary the discard swallowed. */
								rh->bytes_out += dropped;
							}
						}

						if (rh->timing &&
							(dropped || mask || frame.channels != 2 || frame.datalen != rh->timing->bytes ||
							 frame.rate != rh->timing->bytes * 50 / 4)) {
							switch_mutex_lock(rh->timing->mutex);
							rh->timing->bypass = 1;
							switch_mutex_unlock(rh->timing->mutex);
						}
						switch_buffer_write(tb, mask ? null_data : data, frame.datalen);
						switch_mutex_unlock(rh->buffer_mutex);

						/* Rate limited: once a recorder stalls this would fire every frame. */
						if (dropped && (!rh->last_drop_log || (switch_micro_time_now() - rh->last_drop_log) > 5000000)) {
							rh->last_drop_log = switch_micro_time_now();
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
											  "Recording buffer for %s is full; discarding oldest audio (%" SWITCH_SIZE_T_FMT
											  " bytes dropped so far, stream position %" SWITCH_SIZE_T_FMT ")\n",
											  rh->log_file, rh->buffer_dropped_bytes, record_stream_pos(rh));
						}

						if (switch_mutex_trylock(rh->cond_mutex) == SWITCH_STATUS_SUCCESS) {
							switch_thread_cond_signal(rh->cond);
							switch_mutex_unlock(rh->cond_mutex);
						}
					} else if (switch_core_file_write(rh->fh, mask ? null_data : data, &len) != SWITCH_STATUS_SUCCESS) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error writing %s\n", rh->file);
						/* File write failed */
						set_completion_cause(rh, "uri-failure");
						if (rh->hangup_on_error) {
							switch_channel_hangup(channel, SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER);
							switch_core_session_reset(session, SWITCH_TRUE, SWITCH_TRUE);
						}
						return SWITCH_FALSE;
					}

					rh->writes++;

					/* check for silence timeout */
					if (rh->silence_threshold) {
						switch_codec_implementation_t read_impl = { 0 };
						switch_core_session_get_read_impl(session, &read_impl);
						if (is_silence_frame(&frame, rh->silence_threshold, &read_impl)) {
							if (!rh->silence_time) {
								/* start of silence */
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Start of silence detected\n");
								rh->silence_time = switch_micro_time_now();
							} else {
								/* continuing silence */
								int duration_ms = (int)((switch_micro_time_now() - rh->silence_time) / 1000);
								if (rh->silence_timeout_ms > 0 && duration_ms >= rh->silence_timeout_ms) {
									switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Recording file %s timeout: %i >= %i\n", rh->file, duration_ms, rh->silence_timeout_ms);
									switch_core_media_bug_set_flag(bug, SMBF_PRUNE);
									if (rh->speech_detected) {
										/* Reached final silence timeout */
										set_completion_cause(rh, "success-silence");
									} else {
										/* Reached initial silence timeout */
										set_completion_cause(rh, "no-input-timeout");
										/* Discard the silent file? */
									}
								}
							}
						} else { /* not silence */
							if (rh->silence_time) {
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Start of speech detected\n");
								rh->speech_detected = SWITCH_TRUE;
								/* end of silence */
								rh->silence_time = 0;
								/* switch from initial timeout to final timeout */
								rh->silence_timeout_ms = rh->final_timeout_ms;
							}
						}
					} else {
						/* no silence detection */
						if (!rh->speech_detected) {
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "No silence detection configured; assuming start of speech\n");
							rh->speech_detected = SWITCH_TRUE;
						}
					}
				}
			}
		}
		break;
	case SWITCH_ABC_TYPE_READ_VIDEO_PING:
	case SWITCH_ABC_TYPE_STREAM_VIDEO_PING:
		if (rh->fh && switch_test_flag(rh->fh, SWITCH_FILE_OPEN)) {
			if (!bug->video_ping_frame) break;

			if (bug->video_ping_frame->img && switch_core_file_write_video(rh->fh, bug->video_ping_frame) != SWITCH_STATUS_SUCCESS &&
				rh->hangup_on_error) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error writing video to %s\n", rh->file);
				switch_channel_hangup(channel, SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER);
				switch_core_session_reset(session, SWITCH_TRUE, SWITCH_TRUE);
				return SWITCH_FALSE;
			}
			rh->vwrites++;
		}
		break;

	case SWITCH_ABC_TYPE_WRITE:
	case SWITCH_ABC_TYPE_READ:
		{
			switch_media_bug_t *cur_bug;

			switch_mutex_lock(rh->flag_mutex);
			cur_bug = rh->bug;
			switch_mutex_unlock(rh->flag_mutex);

			if (cur_bug && switch_test_flag(cur_bug, SMBF_PRUNE) == SWITCH_TRUE) {
				// recording_thread detected failure, need to clean up
				return SWITCH_FALSE;
			}
		}
		break;
	default:
		break;
	}

	return SWITCH_TRUE;
}


static switch_bool_t text_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{

	switch (type) {
	case SWITCH_ABC_TYPE_READ_TEXT:
		{
			const char *text = switch_core_media_bug_get_text(bug);


			if (!zstr(text)) {
				switch_event_t *event = NULL;
				switch_core_session_t *session = switch_core_media_bug_get_session(bug);
				//switch_channel_t *channel = switch_core_session_get_channel(session);

				if (switch_event_create(&event, SWITCH_EVENT_TEXT) == SWITCH_STATUS_SUCCESS) {
					switch_event_add_body(event, text, SWITCH_VA_NONE);

					if (switch_true(switch_core_get_variable("fire_text_events"))) {
						switch_event_t *clone = NULL;

						switch_event_dup(&clone, event);
						switch_event_fire(&clone);
					}

					switch_core_session_queue_event(session, &event);
				}
			}
		}
		break;
	default:
		break;
	}

	return SWITCH_TRUE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_capture_text(switch_core_session_t *session, switch_bool_t on)
{
	switch_media_bug_t *bug;
	switch_channel_t *channel = switch_core_session_get_channel(session);

	bug = (switch_media_bug_t *) switch_channel_get_private(channel, "capture_text");

	if (on) {

		if (bug) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "text bug already attached\n");
			return SWITCH_STATUS_FALSE;
		}


		if (switch_core_media_bug_add(session, "capture_text", switch_core_session_get_uuid(session),
									  text_callback, NULL, 0,
									  SMBF_READ_TEXT_STREAM,
									  &bug) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Cannot attach bug\n");
			return SWITCH_STATUS_FALSE;
		}

		switch_channel_set_private(channel, "capture_text", bug);
		return SWITCH_STATUS_SUCCESS;

	} else {

		if (bug) {
			switch_channel_set_private(channel, "capture_text", NULL);
			switch_core_media_bug_remove(session, &bug);
			return SWITCH_STATUS_SUCCESS;
		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "text bug not attached\n");
			return SWITCH_STATUS_FALSE;
		}

	}
}


SWITCH_DECLARE(switch_status_t) switch_ivr_record_session_mask(switch_core_session_t *session, const char *file, switch_bool_t on)
{
	switch_media_bug_t *bug;
	switch_channel_t *channel = switch_core_session_get_channel(session);

	if ((bug = switch_channel_get_private(channel, file))) {
		if (on) {
			switch_core_media_bug_set_flag(bug, SMBF_MASK);
		} else {
			switch_core_media_bug_clear_flag(bug, SMBF_MASK);
		}
		return SWITCH_STATUS_SUCCESS;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_record_session_pause(switch_core_session_t *session, const char *file, switch_bool_t on)
{
	switch_media_bug_t *bug;
	switch_channel_t *channel = switch_core_session_get_channel(session);

	if ((bug = switch_channel_get_private(channel, file))) {
		if (on) {
			switch_core_media_bug_set_flag(bug, SMBF_PAUSE);
		} else {
			switch_core_media_bug_clear_flag(bug, SMBF_PAUSE);
		}
		return SWITCH_STATUS_SUCCESS;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_stop_record_session(switch_core_session_t *session, const char *file)
{
	switch_media_bug_t *bug;
	switch_channel_t *channel = switch_core_session_get_channel(session);

	if (!strcasecmp(file, "all")) {
		return switch_core_media_bug_remove_callback(session, record_callback);
	} else if ((bug = switch_channel_get_private(channel, file))) {
		/* Propagate the real status: with a stale handle (e.g. after the
		 * recording was transferred to another session) the bug is not in this
		 * session's list and nothing is removed - reporting SUCCESS here used
		 * to hide that. Clear the handle once the bug is actually gone. */
		switch_status_t status = switch_core_media_bug_remove(session, &bug);
		if (status == SWITCH_STATUS_SUCCESS) {
			switch_channel_set_private(channel, file, NULL);
		}
		return status;
	}
	return SWITCH_STATUS_FALSE;
}

static void* switch_ivr_record_user_data_dup(switch_core_session_t *session, void *user_data)
{
	struct record_helper *rh = (struct record_helper *) user_data;

	switch_mutex_lock(rh->flag_mutex);
	if (!rh->transfer_complete && session == rh->transfer_from_session) {
		/* Transfer failed and now we are called to put the original session back */
		rh->recording_session = rh->transfer_from_session;
		rh->transfer_from_session = NULL;
	} else {
		rh->transfer_from_session = rh->recording_session;
		rh->recording_session = session;
		rh->transfer_complete = 0;
	}
	switch_mutex_unlock(rh->flag_mutex);

	return rh;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_transfer_recordings(switch_core_session_t *orig_session, switch_core_session_t *new_session)
{
	const char *var = NULL;
	switch_channel_t *orig_channel = switch_core_session_get_channel(orig_session);
	switch_channel_t *new_channel = switch_core_session_get_channel(new_session);

	if ((var = switch_channel_get_variable(orig_channel, SWITCH_RECORD_POST_PROCESS_EXEC_API_VARIABLE))) {
		switch_channel_set_variable(new_channel, SWITCH_RECORD_POST_PROCESS_EXEC_API_VARIABLE, var);
	}
	switch_channel_transfer_variable_prefix(orig_channel, new_channel, SWITCH_RECORD_POST_PROCESS_EXEC_APP_VARIABLE);

	return switch_core_media_bug_transfer_callback(orig_session, new_session, record_callback, switch_ivr_record_user_data_dup);
}

struct eavesdrop_pvt {
	switch_buffer_t *buffer;
	switch_mutex_t *mutex;
	switch_buffer_t *r_buffer;
	switch_mutex_t *r_mutex;
	switch_buffer_t *w_buffer;
	switch_mutex_t *w_mutex;
	switch_core_session_t *eavesdropper;
	uint32_t flags;
	switch_frame_t demux_frame;
	int set_decoded_read;
	int errs;
	switch_codec_implementation_t read_impl;
	switch_codec_implementation_t tread_impl;
	switch_audio_resampler_t *resampler;
	switch_mutex_t *resample_mutex;
	switch_audio_resampler_t *reverse_resampler;
	switch_mutex_t *reverse_resample_mutex;
	switch_audio_resampler_t *r_reverse_resampler;
	switch_mutex_t *r_reverse_resample_mutex;
	switch_audio_resampler_t *w_reverse_resampler;
	switch_mutex_t *w_reverse_resample_mutex;
	uint8_t *r_data;
	uint8_t *w_data;
	uint8_t *resample_data;
	uint8_t *r_reverse_resample_data;
	uint8_t *w_reverse_resample_data;
	uint8_t *frame_data;
	uint8_t *demux_data;
};

static void handle_replace_frame(switch_media_bug_t *bug, struct eavesdrop_pvt *ep, switch_core_session_t *session, switch_bool_t is_read)
{
	switch_buffer_t *buffer = is_read ? ep->r_buffer : ep->w_buffer;
	uint32_t flag = is_read ? ED_MUX_READ : ED_MUX_WRITE;
	const char *log_prefix = is_read ? "read" : "write";
	switch_frame_t *rframe;
	uint32_t required_bytes;
	uint8_t *data_buffer = is_read ? ep->r_data : ep->w_data;
	void *data_to_merge = data_buffer;
	uint32_t merge_samples = 0;
	uint32_t buffer_inuse;
	uint32_t input_samples;
	int channels;
	switch_audio_resampler_t *resampler_to_check;
	switch_audio_resampler_t *resampler_to_use;
	switch_mutex_t *mutex_to_use;

	if (!switch_test_flag(ep, flag)) {
		if (flag == ED_MUX_READ) {
			switch_core_media_bug_set_read_demux_frame(bug, NULL);
		}
		return;
	}

	rframe = is_read ? switch_core_media_bug_get_read_replace_frame(bug) : switch_core_media_bug_get_write_replace_frame(bug);
	if (!rframe) {
		return;
	}

	channels = rframe->channels ? rframe->channels : 1;

	/* Validate and fix rframe->samples if datalen is set */
	if (rframe->datalen > 0 && rframe->channels > 0) {
		uint32_t expected_samples = rframe->datalen / 2 / rframe->channels;
		if (rframe->samples != expected_samples) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG10,
							  "Eavesdrop %s: Fixing rframe->samples mismatch - had %u, expected %u (datalen=%u, channels=%u)\n",
							  log_prefix, rframe->samples, expected_samples, rframe->datalen, rframe->channels);
			rframe->samples = expected_samples;
		}
	}

	/* Calculate how much data we need from buffer */
	/* Check if we have a resampler for this direction */
	resampler_to_check = is_read ? ep->r_reverse_resampler : ep->w_reverse_resampler;
	if (resampler_to_check) {
		/* The buffer contains data at ep->read_impl.actual_samples_per_second (already resampled)
		 * We need to reverse resample it to ep->tread_impl.actual_samples_per_second
		 * rframe->samples is at the target rate (tread_impl), so calculate input samples at buffer rate (read_impl) */
		/* rfactor = from_rate / to_rate = read_impl / tread_impl */
		/* So input_samples at read_impl rate = rframe->samples * rfactor */
		input_samples = (uint32_t)((double)rframe->samples * resampler_to_check->rfactor);
		/* Buffer data is at read_impl rate, so calculate bytes needed */
		required_bytes = input_samples * 2 * ep->read_impl.number_of_channels;
	} else {
		/* No resampling needed, buffer data should match frame exactly */
		required_bytes = rframe->datalen;
	}

	buffer_inuse = switch_buffer_inuse(buffer);

	/* Use available data even if less than required, to avoid choppy audio from skipping frames */
	if (buffer_inuse > 0) {
		uint32_t bytes;
		uint32_t bytes_to_read = buffer_inuse < required_bytes ? buffer_inuse : required_bytes;

		switch_buffer_lock(buffer);
		bytes = (uint32_t) switch_buffer_read(buffer, data_buffer, bytes_to_read);

		/* Apply reverse resampling if needed */
		/* Use separate resamplers for read and write to avoid state corruption */
		resampler_to_use = is_read ? ep->r_reverse_resampler : ep->w_reverse_resampler;
		mutex_to_use = is_read ? ep->r_reverse_resample_mutex : ep->w_reverse_resample_mutex;

		if (resampler_to_use && bytes > 0) {
			int16_t *original_data = (int16_t *)data_buffer;
			int original_samples = bytes / 2 / ep->read_impl.number_of_channels;
			uint8_t *reverse_resample_buffer = is_read ? ep->r_reverse_resample_data : ep->w_reverse_resample_data;

			switch_mutex_lock(mutex_to_use);
			switch_resample_process(resampler_to_use, original_data, original_samples);

			/* Copy resampled data to thread-specific reverse resample buffer */
			{
				/* Use resampler's channel count, not read_impl (they should match but be explicit) */
				uint32_t out_bytes = resampler_to_use->to_len * 2 * resampler_to_use->channels;
				if (out_bytes > SWITCH_MAX_L16) out_bytes = SWITCH_MAX_L16;
				memcpy(reverse_resample_buffer, resampler_to_use->to, out_bytes);
			}
			data_to_merge = reverse_resample_buffer;
			merge_samples = resampler_to_use->to_len;

			switch_mutex_unlock(mutex_to_use);
		} else {
			/* Calculate samples per channel (switch_merge_sln expects per-channel samples)
			 * Use ep->read_impl.number_of_channels since buffer data is stored with that channel count */
			merge_samples = bytes / 2 / ep->read_impl.number_of_channels;
		}

		/* Ensure rframe->channels matches what we're using */
		rframe->channels = channels;

		/* Only merge if we have valid data - switch_merge_sln handles sample count mismatches by merging minimum */
		if (merge_samples > 0 && bytes > 0) {
			/* switch_merge_sln will merge min(rframe->samples, merge_samples) samples */
			rframe->samples = switch_merge_sln(rframe->data, rframe->samples, (int16_t *) data_to_merge, merge_samples, channels);
			rframe->datalen = rframe->samples * 2 * channels;

			/* Save READ audio stream for unmerge */
			if (is_read && switch_test_flag(ep, ED_MUX_READ)) {
				uint32_t demux_bytes = merge_samples * 2 * channels;
				if (demux_bytes <= SWITCH_MAX_L16) {
					memcpy(ep->demux_data, data_to_merge, demux_bytes);
					ep->demux_frame.data = ep->demux_data;
					ep->demux_frame.datalen = demux_bytes;
					ep->demux_frame.samples = merge_samples;
					ep->demux_frame.channels = channels;
				}
			}
		} else {
			if (is_read) {
				ep->demux_frame.data = NULL;
				ep->demux_frame.datalen = 0;
				ep->demux_frame.samples = 0;
			}
		}

		switch_buffer_unlock(buffer);

		if (is_read) {
			switch_core_media_bug_set_read_replace_frame(bug, rframe);
			if (switch_test_flag(ep, ED_DEMUX_READ)) {
				switch_core_media_bug_set_read_demux_frame(bug, &ep->demux_frame);
			} else {
				switch_core_media_bug_set_read_demux_frame(bug, NULL);
			}
		} else {
			switch_core_media_bug_set_write_replace_frame(bug, rframe);
		}
	} else {
		/* Buffer is empty - pass through original frame unchanged */
		if (is_read) {
			switch_core_media_bug_set_read_replace_frame(bug, rframe);
		} else {
			switch_core_media_bug_set_write_replace_frame(bug, rframe);
		}
	}
}

static switch_status_t video_eavesdrop_callback(switch_core_session_t *session, switch_frame_t *frame, void *user_data)
{
	switch_media_bug_t *bug = (switch_media_bug_t *) user_data;

	if (frame->img) {
		if (switch_core_media_bug_test_flag(bug, SMBF_SPY_VIDEO_STREAM)) {
			switch_core_media_bug_push_spy_frame(bug, frame, SWITCH_RW_READ);
		}

		if (switch_core_media_bug_test_flag(bug, SMBF_SPY_VIDEO_STREAM_BLEG)) {
			switch_core_media_bug_push_spy_frame(bug, frame, SWITCH_RW_WRITE);
		}
	}

	return SWITCH_STATUS_SUCCESS;
}

static switch_bool_t eavesdrop_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	struct eavesdrop_pvt *ep = (struct eavesdrop_pvt *) user_data;
	switch_frame_t frame = { 0 };
	switch_core_session_t *session = switch_core_media_bug_get_session(bug);
	switch_channel_t *e_channel = switch_core_session_get_channel(ep->eavesdropper);
	int show_spy = 0;
	switch_frame_t *nframe = NULL;

	frame.data = ep->frame_data;
	frame.buflen = SWITCH_MAX_L16;

	show_spy = switch_core_media_bug_test_flag(bug, SMBF_SPY_VIDEO_STREAM) || switch_core_media_bug_test_flag(bug, SMBF_SPY_VIDEO_STREAM_BLEG);
	
	if (show_spy) {
		if (!ep->set_decoded_read) {
			ep->set_decoded_read = 1;
			switch_channel_set_flag_recursive(e_channel, CF_VIDEO_DECODED_READ);
			switch_core_session_request_video_refresh(ep->eavesdropper);
		}
	} else {
		if (ep->set_decoded_read) {
			ep->set_decoded_read = 0;
			switch_channel_clear_flag_recursive(e_channel, CF_VIDEO_DECODED_READ);
			switch_core_session_request_video_refresh(ep->eavesdropper);
		}
	}

	switch (type) {
	case SWITCH_ABC_TYPE_INIT:

		if (switch_core_media_bug_test_flag(bug, SMBF_READ_VIDEO_STREAM) ||
			switch_core_media_bug_test_flag(bug, SMBF_WRITE_VIDEO_STREAM) ||
			switch_core_media_bug_test_flag(bug, SMBF_READ_VIDEO_PING)) {
			switch_core_session_set_video_read_callback(ep->eavesdropper, video_eavesdrop_callback, (void *)bug);
			switch_channel_set_flag_recursive(switch_core_session_get_channel(session), CF_VIDEO_DECODED_READ);
		}
		break;
	case SWITCH_ABC_TYPE_CLOSE:
		if (ep->set_decoded_read) {
			switch_channel_clear_flag_recursive(e_channel, CF_VIDEO_DECODED_READ);
		}

		if (switch_core_media_bug_test_flag(bug, SMBF_READ_VIDEO_STREAM) ||
			switch_core_media_bug_test_flag(bug, SMBF_WRITE_VIDEO_STREAM) ||
			switch_core_media_bug_test_flag(bug, SMBF_READ_VIDEO_PING)) {
			switch_core_session_set_video_read_callback(ep->eavesdropper, NULL, NULL);
		}

		switch_channel_clear_flag_recursive(switch_core_session_get_channel(session), CF_VIDEO_DECODED_READ);

		break;
	case SWITCH_ABC_TYPE_TAP_NATIVE_WRITE:
		nframe = switch_core_media_bug_get_native_write_frame(bug);
		break;
	case SWITCH_ABC_TYPE_TAP_NATIVE_READ:
		nframe = switch_core_media_bug_get_native_read_frame(bug);
		break;
	case SWITCH_ABC_TYPE_WRITE:
		break;
	case SWITCH_ABC_TYPE_READ_PING:
		if (ep->buffer) {
			if (switch_core_media_bug_read(bug, &frame, SWITCH_FALSE) != SWITCH_STATUS_FALSE) {
				void *data_to_write = frame.data;
				uint32_t datalen_to_write = frame.datalen;

				/* Apply resampling if needed */
				if (ep->tread_impl.actual_samples_per_second != ep->read_impl.actual_samples_per_second &&
				    ep->resampler && frame.datalen > 0) {
					int16_t *original_data = (int16_t *)frame.data;
					int original_samples = frame.datalen / 2 / frame.channels;

					switch_mutex_lock(ep->resample_mutex);
					switch_resample_process(ep->resampler, original_data, original_samples);

					/* Copy resampled data to resample buffer */
					{
						uint32_t out_bytes = ep->resampler->to_len * 2 * ep->tread_impl.number_of_channels;
						if (out_bytes > SWITCH_MAX_L16) out_bytes = SWITCH_MAX_L16;
						memcpy(ep->resample_data, ep->resampler->to, out_bytes);
					}
					data_to_write = ep->resample_data;
					datalen_to_write = ep->resampler->to_len * 2 * ep->tread_impl.number_of_channels;

					switch_mutex_unlock(ep->resample_mutex);

					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG10,
									  "Eavesdrop callback: Resampled %d->%d samples (%u->%u bytes), %dHz->%dHz, %d channels\n",
									  original_samples, (int)ep->resampler->to_len,
									  frame.datalen, datalen_to_write,
									  ep->tread_impl.actual_samples_per_second,
									  ep->read_impl.actual_samples_per_second,
									  ep->tread_impl.number_of_channels);
				}

				switch_buffer_lock(ep->buffer);
				switch_buffer_zwrite(ep->buffer, data_to_write, datalen_to_write);
				switch_buffer_unlock(ep->buffer);
			}
		}
		break;
	case SWITCH_ABC_TYPE_READ:
		break;

	case SWITCH_ABC_TYPE_READ_REPLACE:
		handle_replace_frame(bug, ep, session, SWITCH_TRUE);
		break;

	case SWITCH_ABC_TYPE_WRITE_REPLACE:
		handle_replace_frame(bug, ep, session, SWITCH_FALSE);
		break;

	case SWITCH_ABC_TYPE_READ_VIDEO_PING:
	case SWITCH_ABC_TYPE_STREAM_VIDEO_PING:
		{

			if (!bug->video_ping_frame || !bug->video_ping_frame->img) {
				break;
			}

			if (switch_core_session_read_lock(ep->eavesdropper) == SWITCH_STATUS_SUCCESS) {
				if (switch_core_session_write_video_frame(ep->eavesdropper, bug->video_ping_frame, SWITCH_IO_FLAG_NONE, 0) != SWITCH_STATUS_SUCCESS) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error writing video to %s\n", switch_core_session_get_name(ep->eavesdropper));
					ep->errs++;

					if (ep->errs > 10) {
						switch_channel_hangup(e_channel, SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER);
						switch_core_session_reset(ep->eavesdropper, SWITCH_TRUE, SWITCH_TRUE);
						switch_core_session_rwunlock(ep->eavesdropper);
						return SWITCH_FALSE;
					}
				} else {
					ep->errs = 0;
				}
				switch_core_session_rwunlock(ep->eavesdropper);
			}
		}
		break;
	default:
		break;
	}

	if (nframe) {
		switch_frame_t frame = *nframe;

		memset(ep->frame_data, 0, SWITCH_MAX_L16);
		frame.data = ep->frame_data;
		frame.codec = nframe->codec;

		memcpy(frame.data, nframe->data, nframe->datalen > SWITCH_MAX_L16 ? SWITCH_MAX_L16 : nframe->datalen);

		if (switch_core_session_write_frame(ep->eavesdropper, &frame, SWITCH_IO_FLAG_NONE, 0) != SWITCH_STATUS_SUCCESS) {
			return SWITCH_FALSE;
		}
	}
	
	return SWITCH_TRUE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_eavesdrop_pop_eavesdropper(switch_core_session_t *session, switch_core_session_t **sessionp)
{
	switch_media_bug_t *bug;
	switch_status_t status = SWITCH_STATUS_FALSE;

	if (switch_core_media_bug_pop(session, "eavesdrop", &bug) == SWITCH_STATUS_SUCCESS) {
		struct eavesdrop_pvt *ep = (struct eavesdrop_pvt *) switch_core_media_bug_get_user_data(bug);

		if (ep && ep->eavesdropper && ep->eavesdropper != session) {
			if (switch_core_session_read_lock(ep->eavesdropper) == SWITCH_STATUS_SUCCESS) {
				*sessionp = ep->eavesdropper;
				switch_core_media_bug_set_flag(bug, SMBF_PRUNE);
				status = SWITCH_STATUS_SUCCESS;
			}
		}
	}


	return status;
}

struct exec_cb_data {
	switch_core_session_t *caller;
	char *var;
	char *val;
};

static void exec_cb(switch_media_bug_t *bug, void *user_data)
{
	struct exec_cb_data *data = (struct exec_cb_data *) user_data;
	struct eavesdrop_pvt *ep = (struct eavesdrop_pvt *) switch_core_media_bug_get_user_data(bug);

	if (ep && ep->eavesdropper && ep->eavesdropper != data->caller) {
		switch_channel_t *a = switch_core_session_get_channel(ep->eavesdropper);
		switch_channel_t *b = switch_core_session_get_channel(data->caller);

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "%s telling %s to exec %s:%s\n",
						  switch_channel_get_name(b), switch_channel_get_name(a), data->var, data->val);

		switch_core_session_execute_application(ep->eavesdropper, data->var, data->val);
	}
}

static void display_exec_cb(switch_media_bug_t *bug, void *user_data)
{
	struct exec_cb_data *data = (struct exec_cb_data *) user_data;
	struct eavesdrop_pvt *ep = (struct eavesdrop_pvt *) switch_core_media_bug_get_user_data(bug);

	if (ep && ep->eavesdropper && ep->eavesdropper != data->caller) {
		switch_core_session_message_t msg = { 0 };

		msg.from = __FILE__;
		msg.message_id = SWITCH_MESSAGE_INDICATE_DISPLAY;
		msg.string_array_arg[0] = data->var;
		msg.string_array_arg[1] = data->val;

		switch_core_session_receive_message(ep->eavesdropper, &msg);
	}
}

SWITCH_DECLARE(switch_status_t) switch_ivr_eavesdrop_exec_all(switch_core_session_t *session, const char *app, const char *arg)
{
	struct exec_cb_data *data = NULL;

	data = switch_core_session_alloc(session, sizeof(*data));
	data->var = switch_core_session_strdup(session, app);
	data->val = switch_core_session_strdup(session, arg);
	data->caller = session;

	return switch_core_media_bug_exec_all(session, "eavesdrop", exec_cb, data);
}


SWITCH_DECLARE(switch_status_t) switch_ivr_eavesdrop_update_display(switch_core_session_t *session, const char *name, const char *number)
{
	struct exec_cb_data *data = NULL;
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_status_t status = SWITCH_STATUS_FALSE;

	data = switch_core_session_alloc(session, sizeof(*data));
	data->var = switch_core_session_strdup(session, name);
	data->val = switch_core_session_strdup(session, number);
	data->caller = session;

	if (!switch_channel_test_app_flag_key("EAVESDROP", channel, 1)) {
		switch_channel_set_app_flag_key("EAVESDROP", channel, 1);
		status = switch_core_media_bug_exec_all(session, "eavesdrop", display_exec_cb, data);
		switch_channel_clear_app_flag_key("EAVESDROP", channel, 1);
	}

	return status;
}

/*Greatest Common Divisor*/
static uint32_t switch_gcd(uint32_t x, uint32_t y)
{
	if (y == 0) {
		return x;
	} 

	return switch_gcd(y, x % y);
}

/*Least Common Multiple*/
static uint32_t switch_lcm(uint32_t x, uint32_t y) 
{
	uint32_t gcd = switch_gcd(x, y); 

	if (gcd) return (x * y) / gcd;

	return 0;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_eavesdrop_session(switch_core_session_t *session,
															 const char *uuid, const char *require_group, switch_eavesdrop_flag_t flags)
{
	switch_core_session_t *tsession;
	switch_status_t status = SWITCH_STATUS_FALSE;
	switch_channel_t *channel = switch_core_session_get_channel(session);
	int codec_initialized = 0;
	const char *name, *num;

	if ((tsession = switch_core_session_locate(uuid))) {
		struct eavesdrop_pvt *ep = NULL;
		switch_media_bug_t *bug = NULL;
		switch_channel_t *tchannel = switch_core_session_get_channel(tsession);
		switch_frame_t *read_frame, write_frame = { 0 };
		switch_codec_t codec = { 0 };
		int16_t buf[SWITCH_RECOMMENDED_BUFFER_SIZE / 2];
		uint32_t tlen;
		const char *macro_name = "eavesdrop_announce";
		const char *id_name = NULL;
		switch_codec_implementation_t tread_impl = { 0 }, read_impl = { 0 };
		switch_core_session_message_t msg = { 0 };
		char cid_buf[1024] = "";
		switch_caller_profile_t *cp = NULL;
		uint32_t sanity = 600;
		switch_media_bug_flag_t read_flags = 0, write_flags = 0, stereo_flag = 0, pos_flag = 0;
		const char *vval;
		int buf_size = 0;
		int channels;
		int lcm, buff_min_len, buffered = 1;

		if (!switch_channel_media_up(channel)) {
			goto end;
		}

		if (tsession == session) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Eavesdrop target invalid.\n");
			goto end;
		}

		while(switch_channel_state_change_pending(tchannel) || !switch_channel_media_up(tchannel)) {
			switch_yield(10000);
			if (!--sanity) break;
		}

		if (!switch_channel_media_up(tchannel)) {
			goto end;
		}

		if ((flags & ED_TAP_READ) || (flags & ED_TAP_WRITE)) {
			switch_core_session_get_real_read_impl(tsession, &tread_impl);
			switch_core_session_get_real_read_impl(session, &read_impl);
			
			if (strcasecmp(tread_impl.iananame, read_impl.iananame)) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Codecs do not match which is required for this mode\n");
				goto end;
			}
		}

		if ((flags & ED_MUX_READ) || (flags & ED_MUX_WRITE)) {
			const char *svar = switch_channel_get_variable(tchannel, SWITCH_SEND_SILENCE_WHEN_IDLE_VARIABLE);
			if (zstr(svar) || (atoi(svar) == 0)) {
				// Eavesdrop whisper will not work during PARK if not sending any silence.
				switch_channel_set_variable(tchannel, SWITCH_SEND_SILENCE_WHEN_IDLE_VARIABLE, "-1");
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "Eavesdrop setting channel var %s=-1 to %s\n", SWITCH_SEND_SILENCE_WHEN_IDLE_VARIABLE, uuid);
			}

			if (switch_channel_test_flag(tchannel, CF_PARK)) {
				switch_channel_set_flag(tchannel, CF_PARK_CHECK_SEND_SILENCE);
			}
		}

		switch_core_session_get_read_impl(tsession, &tread_impl);
		switch_core_session_get_read_impl(session, &read_impl);

		if ((id_name = switch_channel_get_variable(tchannel, "eavesdrop_announce_id"))) {
			const char *tmp = switch_channel_get_variable(tchannel, "eavesdrop_announce_macro");
			if (tmp) {
				macro_name = tmp;
			}

			switch_ivr_phrase_macro(session, macro_name, id_name, NULL, NULL);
		}


		if (!zstr(require_group)) {
			int argc, i;
			int ok = 0;
			char *argv[10] = { 0 };
			char *data;

			const char *group_name = switch_channel_get_variable(tchannel, "eavesdrop_group");
			/* If we don't have a group, then return */
			if (!group_name) {
				switch_goto_status(SWITCH_STATUS_BREAK, end);
			}
			/* Separate the group */
			data = strdup(group_name);
			if ((argc = switch_separate_string(data, ',', argv, (sizeof(argv) / sizeof(argv[0]))))) {
				for (i = 0; i < argc; i++) {
					/* If one of the group matches, then ok */
					if (argv[i] && !strcmp(argv[i], require_group)) {
						ok = 1;
					}
				}
			}
			switch_safe_free(data);
			/* If we didn't find any match, then end */
			if (!ok) {
				switch_goto_status(SWITCH_STATUS_BREAK, end);
			}
		}


		ep = switch_core_session_alloc(session, sizeof(*ep));

		switch_zmalloc(ep->r_data, SWITCH_MAX_L16);
		switch_zmalloc(ep->w_data, SWITCH_MAX_L16);
		switch_zmalloc(ep->resample_data, SWITCH_MAX_L16);
		switch_zmalloc(ep->r_reverse_resample_data, SWITCH_MAX_L16);
		switch_zmalloc(ep->w_reverse_resample_data, SWITCH_MAX_L16);
		switch_zmalloc(ep->frame_data, SWITCH_MAX_L16);
		switch_zmalloc(ep->demux_data, SWITCH_MAX_L16);

		if (switch_channel_pre_answer(channel) != SWITCH_STATUS_SUCCESS) {
			goto end;
		}

		if (switch_core_codec_init(&codec,
								   "L16",
								   NULL,
								   NULL,
								   read_impl.actual_samples_per_second,
								   read_impl.microseconds_per_packet / 1000,
								   read_impl.number_of_channels,
								   SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE,
								   NULL, switch_core_session_get_pool(session)) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Cannot init codec\n");
			goto end;
		}

		ep->read_impl = read_impl;
		ep->tread_impl = tread_impl;

		/* Initialize resampler if sample rates differ */
		if (tread_impl.actual_samples_per_second != read_impl.actual_samples_per_second) {
			switch_mutex_init(&ep->resample_mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(session));

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG10,
							  "Eavesdrop: Creating resampler %dHz->%dHz for sample rate conversion, %d channels\n",
							  tread_impl.actual_samples_per_second, read_impl.actual_samples_per_second,
							  read_impl.number_of_channels);

			if (switch_resample_create(&ep->resampler,
									   tread_impl.actual_samples_per_second,
									   read_impl.actual_samples_per_second,
									   read_impl.decoded_bytes_per_packet,
									   SWITCH_RESAMPLE_QUALITY,
									   read_impl.number_of_channels) != SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
								  "Eavesdrop: Unable to create resampler\n");
				goto end;
			}

			/* Initialize reverse resampler for write direction */
			switch_mutex_init(&ep->reverse_resample_mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(session));

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG,
							  "Eavesdrop: Creating reverse resampler %dHz->%dHz for write direction (decoded_bytes_per_packet=%u, channels=%d)\n",
							  read_impl.actual_samples_per_second, tread_impl.actual_samples_per_second,
							  read_impl.decoded_bytes_per_packet, read_impl.number_of_channels);

			/* Create separate resamplers for read and write to avoid state corruption */
			/* Resamplers are stateful, so sharing one between read/write causes broken audio */
			switch_mutex_init(&ep->r_reverse_resample_mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(tsession));
			if (switch_resample_create(&ep->r_reverse_resampler,
								   read_impl.actual_samples_per_second,
								   tread_impl.actual_samples_per_second,
								   tread_impl.decoded_bytes_per_packet,
								   SWITCH_RESAMPLE_QUALITY,
								   read_impl.number_of_channels) != SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
								  "Eavesdrop: Unable to create read reverse resampler\n");
				goto end;
			}

			switch_mutex_init(&ep->w_reverse_resample_mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(tsession));
			if (switch_resample_create(&ep->w_reverse_resampler,
								   read_impl.actual_samples_per_second,
								   tread_impl.actual_samples_per_second,
								   tread_impl.decoded_bytes_per_packet,
								   SWITCH_RESAMPLE_QUALITY,
								   read_impl.number_of_channels) != SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
								  "Eavesdrop: Unable to create write reverse resampler\n");
				goto end;
			}

			/* Keep old resampler for backward compatibility, but use separate ones for read/write */
			ep->reverse_resampler = ep->r_reverse_resampler;  /* Default to read resampler */
			ep->reverse_resample_mutex = ep->r_reverse_resample_mutex;
		}

		codec_initialized = 1;

		switch_core_session_set_read_codec(session, &codec);
		write_frame.codec = &codec;
		write_frame.data = buf;
		write_frame.buflen = sizeof(buf);
		write_frame.rate = codec.implementation->actual_samples_per_second;

		/* Make sure that at least one leg is bridged, default to both */
		if (! (flags & (ED_BRIDGE_READ | ED_BRIDGE_WRITE))) {
			flags |= ED_BRIDGE_READ | ED_BRIDGE_WRITE;
		}

		buf_size = codec.implementation->decoded_bytes_per_packet * 10;

		ep->eavesdropper = session;
		ep->flags = flags;

		if (!(flags & ED_TAP_READ) && !(flags & ED_TAP_WRITE)) {
			switch_mutex_init(&ep->mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(tsession));
			switch_buffer_create_dynamic(&ep->buffer, buf_size, buf_size, buf_size);
			switch_buffer_add_mutex(ep->buffer, ep->mutex);
			
			switch_mutex_init(&ep->w_mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(tsession));
			switch_buffer_create_dynamic(&ep->w_buffer, buf_size, buf_size, buf_size);
			switch_buffer_add_mutex(ep->w_buffer, ep->w_mutex);
			
			switch_mutex_init(&ep->r_mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(tsession));
			switch_buffer_create_dynamic(&ep->r_buffer, buf_size, buf_size, buf_size);
			switch_buffer_add_mutex(ep->r_buffer, ep->r_mutex);
		}
		
		if (flags & ED_BRIDGE_READ) {
			read_flags = SMBF_READ_STREAM | SMBF_READ_REPLACE;
		}

		if (flags & ED_BRIDGE_WRITE) {
			write_flags = SMBF_WRITE_STREAM | SMBF_WRITE_REPLACE;
		}

		if (flags & ED_TAP_READ) {
			read_flags = SMBF_TAP_NATIVE_READ;
			write_flags = 0;
		}

		if (flags & ED_TAP_WRITE) {
			write_flags = SMBF_TAP_NATIVE_WRITE;
			read_flags = 0;
		}

		if (flags & ED_STEREO) {
			stereo_flag = SMBF_STEREO;
		}
		if (flags & ED_BUG_TOP) {
			pos_flag = SMBF_FIRST;
		} else if (flags & ED_BUG_BOTTOM) {
			pos_flag = SMBF_LAST;
		}

		if (switch_channel_test_flag(session->channel, CF_VIDEO) && switch_channel_test_flag(tsession->channel, CF_VIDEO)) {
			if ((vval = switch_channel_get_variable(session->channel, "eavesdrop_show_listener_video"))) {
				if (switch_true(vval) || !strcasecmp(vval, "aleg") || !strcasecmp(vval, "bleg") || !strcasecmp(vval, "both")) {
					read_flags |= SMBF_SPY_VIDEO_STREAM;
				}
				if (switch_true(vval) || !strcasecmp(vval, "bleg") || !strcasecmp(vval, "both")) {
					read_flags |= SMBF_SPY_VIDEO_STREAM_BLEG;
				}
			}

			if ((vval = switch_channel_get_variable(session->channel, "eavesdrop_concat_video")) && switch_true(vval)) {
				read_flags |= SMBF_READ_VIDEO_STREAM;
				read_flags |= SMBF_WRITE_VIDEO_STREAM;
			} else {
				read_flags |= SMBF_READ_VIDEO_PING;
			}
		} else {
			read_flags &= ~SMBF_READ_VIDEO_PING;
			read_flags &= ~SMBF_READ_VIDEO_STREAM;
			read_flags &= ~SMBF_WRITE_VIDEO_STREAM;
			read_flags &= ~SMBF_SPY_VIDEO_STREAM;
			read_flags &= ~SMBF_SPY_VIDEO_STREAM_BLEG;
		}


		if (switch_core_media_bug_add_ex(tsession, "eavesdrop", uuid,
										 eavesdrop_callback, ep, 0,
										 read_flags | write_flags | SMBF_READ_PING | SMBF_THREAD_LOCK | SMBF_NO_PAUSE | stereo_flag | pos_flag,
										 SMBF_EXT_NO_READ_DEMUX,
										 &bug) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Cannot attach bug\n");
			goto end;
		}

		if ((vval = switch_channel_get_variable(session->channel, "eavesdrop_video_spy_fmt"))) {
			switch_media_bug_set_spy_fmt(bug, switch_media_bug_parse_spy_fmt(vval));
		}

		msg.from = __FILE__;

		/* Tell the channel we are going to be in a bridge */
		msg.message_id = SWITCH_MESSAGE_INDICATE_BRIDGE;
		switch_core_session_receive_message(session, &msg);
		cp = switch_channel_get_caller_profile(tchannel);

		name = cp->caller_id_name;
		num = cp->caller_id_number;

		if ((flags & ED_TAP_READ) || (flags & ED_TAP_WRITE)) {
			flags &= ~ED_DTMF;
			flags &= ~ED_DTMF_EVENTS_ONLY;
			flags &= ~ED_BRIDGE_READ;
			flags &= ~ED_BRIDGE_WRITE;
		}
		
		if (flags & ED_COPY_DISPLAY) {
			if (switch_channel_test_flag(tchannel, CF_BRIDGE_ORIGINATOR) || !switch_channel_test_flag(tchannel, CF_BRIDGED)) {
				name = cp->callee_id_name;
				num = cp->callee_id_number;
			} else {
				name = cp->caller_id_name;
				num = cp->caller_id_number;
			}
		}

		sanity = 300;
		while(switch_channel_up(channel) && !switch_channel_media_ack(channel) && --sanity) {
			switch_yield(10000);
		}


		switch_snprintf(cid_buf, sizeof(cid_buf), "%s|%s", name, num);
		msg.string_arg = cid_buf;
		msg.message_id = SWITCH_MESSAGE_INDICATE_DISPLAY;
		switch_core_session_receive_message(session, &msg);

		if (switch_channel_test_flag(tchannel, CF_VIDEO)) {

			msg.message_id = SWITCH_MESSAGE_INDICATE_VIDEO_REFRESH_REQ;

			switch_core_session_receive_message(tsession, &msg);
		}

		lcm = switch_lcm(tread_impl.decoded_bytes_per_packet, read_impl.decoded_bytes_per_packet);

		while (switch_channel_up_nosig(tchannel) && switch_channel_ready(channel)) {
			uint32_t len = sizeof(buf);
			switch_event_t *event = NULL;
			char *fcommand = NULL;
			char db[2] = "";
			int vid_bug = 0, vid_dual = 0;

			status = switch_core_session_read_frame(session, &read_frame, SWITCH_IO_FLAG_NONE, 0);

			if (!SWITCH_READ_ACCEPTABLE(status)) {
				goto end_loop;
			}

			if (switch_core_session_dequeue_event(session, &event, SWITCH_FALSE) == SWITCH_STATUS_SUCCESS) {
				char *command = switch_event_get_header(event, "eavesdrop-command");
				if (command) {
					fcommand = switch_core_session_strdup(session, command);
				}
				switch_event_destroy(&event);
			}

			if (((flags & ED_DTMF) || (flags & ED_DTMF_EVENTS_ONLY)) && switch_channel_has_dtmf(channel)) {
				switch_dtmf_t dtmf = { 0 };
				switch_channel_dequeue_dtmf(channel, &dtmf);
				db[0] = dtmf.digit;
				if (flags & ED_DTMF) {
					fcommand = db;
				}
			}

			if (switch_core_media_bug_test_flag(bug, SMBF_READ_VIDEO_STREAM) ||
				switch_core_media_bug_test_flag(bug, SMBF_WRITE_VIDEO_STREAM)) {
				vid_dual = 1;
			}

			if (vid_dual || switch_core_media_bug_test_flag(bug, SMBF_READ_VIDEO_PING)) {
				vid_bug = 1;
			}

			if (fcommand) {
				char *d;
				for (d = fcommand; *d; d++) {
					int z = 1;

					switch (*d) {
					case '1':
						switch_set_flag(ep, ED_MUX_READ);
						switch_clear_flag(ep, ED_MUX_WRITE);
						if (vid_bug) {
							switch_core_media_bug_set_flag(bug, SMBF_SPY_VIDEO_STREAM);
							switch_core_media_bug_clear_flag(bug, SMBF_SPY_VIDEO_STREAM_BLEG);
							switch_core_session_request_video_refresh(tsession);
						}
						break;
					case '2':
						switch_set_flag(ep, ED_MUX_WRITE);
						switch_clear_flag(ep, ED_MUX_READ);
						if (vid_bug) {
							switch_core_media_bug_set_flag(bug, SMBF_SPY_VIDEO_STREAM_BLEG);
							switch_core_media_bug_clear_flag(bug, SMBF_SPY_VIDEO_STREAM);
							switch_core_session_request_video_refresh(tsession);
						}
						break;
					case '3':
						switch_set_flag(ep, ED_MUX_READ);
						switch_set_flag(ep, ED_MUX_WRITE);
						if (vid_bug) {
							switch_core_media_bug_set_flag(bug, SMBF_SPY_VIDEO_STREAM);
							switch_core_media_bug_set_flag(bug, SMBF_SPY_VIDEO_STREAM_BLEG);
							switch_core_session_request_video_refresh(tsession);
						}
						break;

					case '4':
						switch_media_bug_set_spy_fmt(bug, switch_media_bug_parse_spy_fmt("dual-crop"));
						break;
					case '5':
						switch_media_bug_set_spy_fmt(bug, switch_media_bug_parse_spy_fmt("lower-right-small"));
						break;
					case '6':
						switch_media_bug_set_spy_fmt(bug, switch_media_bug_parse_spy_fmt("lower-right-large"));
						break;
					case '7':
						switch_set_flag(ep, ED_DEMUX_READ);
						break;
					case '8':
						switch_clear_flag(ep, ED_DEMUX_READ);
						break;
					case '0':
						switch_clear_flag(ep, ED_MUX_READ);
						switch_clear_flag(ep, ED_MUX_WRITE);
						if (vid_bug) {
							switch_core_media_bug_clear_flag(bug, SMBF_SPY_VIDEO_STREAM);
							switch_core_media_bug_clear_flag(bug, SMBF_SPY_VIDEO_STREAM_BLEG);
							switch_core_session_request_video_refresh(tsession);
						}
						break;
					case '*':
						goto end_loop;
					default:
						z = 0;
						break;

					}

					if (z) {
						if (ep->r_buffer) {
							switch_buffer_lock(ep->r_buffer);
							switch_buffer_zero(ep->r_buffer);
							switch_buffer_unlock(ep->r_buffer);
						}

						if (ep->w_buffer) {
							switch_buffer_lock(ep->w_buffer);
							switch_buffer_zero(ep->w_buffer);
							switch_buffer_unlock(ep->w_buffer);
						}
					}
				}
			}

			if (ep->r_buffer && ep->w_buffer && !switch_test_flag(read_frame, SFF_CNG)) {
				switch_buffer_lock(ep->r_buffer);
				switch_buffer_zwrite(ep->r_buffer, read_frame->data, read_frame->datalen);
				switch_buffer_unlock(ep->r_buffer);

				switch_buffer_lock(ep->w_buffer);
				switch_buffer_zwrite(ep->w_buffer, read_frame->data, read_frame->datalen);
				switch_buffer_unlock(ep->w_buffer);
			}

			channels = switch_core_media_bug_test_flag(bug, SMBF_STEREO) ? 2 : tread_impl.number_of_channels;

			if (channels == 0) {
				channels = 1;
			}

			tlen = ep->read_impl.decoded_bytes_per_packet * channels;

			if (len > tlen) {
				len = tlen;
			}

			if (buffered) {
				uint32_t buffer_inuse = switch_buffer_inuse(ep->buffer);
				buff_min_len = lcm * 2;

				/* Cap excessive buffer requirements for high sample rate mismatches */
				if (buff_min_len > SWITCH_RECOMMENDED_BUFFER_SIZE * 4) {
					buff_min_len = SWITCH_RECOMMENDED_BUFFER_SIZE * 2;
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG10,
									  "Eavesdrop: Capping excessive buff_min_len from %d to %d\n",
									  (int)(lcm * 2), buff_min_len);
				}

				/* If buffer has data but less than ideal size, process what we have */
				if (buffer_inuse < buff_min_len) {
					if (buffer_inuse >= len) {
						/* We have at least one packet worth of data, use it */
						buff_min_len = len;
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG10,
										  "Eavesdrop: Processing partial buffer %d bytes (wanted %d)\n",
										  buffer_inuse, (int)(lcm * 2));
					} else {
						/* Not enough for even one packet, wait for more */
						continue;
					}
				}
			} else {
				buff_min_len = len;
			}

			if (ep->buffer) {
				switch_buffer_lock(ep->buffer);
				while (switch_buffer_inuse(ep->buffer) >= buff_min_len) {
					int tchanged = 0, changed = 0;

					write_frame.datalen = (uint32_t) switch_buffer_read(ep->buffer, buf, len);
					write_frame.samples = write_frame.datalen / 2 / channels;
					write_frame.channels = channels;

					switch_core_session_get_read_impl(tsession, &tread_impl);
					switch_core_session_get_read_impl(session, &read_impl);

					if (tread_impl.number_of_channels != ep->tread_impl.number_of_channels ||
						tread_impl.actual_samples_per_second != ep->tread_impl.actual_samples_per_second) {
						tchanged = 1;
					}

					if (read_impl.number_of_channels != ep->read_impl.number_of_channels ||
						read_impl.actual_samples_per_second != ep->read_impl.actual_samples_per_second) {
						changed = 1;
					}

					if (changed || tchanged) {

						if (changed) {
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG,
											  "SPYING CHANNEL CODEC CHANGE FROM %dhz@%dc to %dhz@%dc\n",
											  ep->read_impl.actual_samples_per_second,
											  ep->read_impl.number_of_channels,
											  read_impl.actual_samples_per_second,
											  read_impl.number_of_channels);

							tlen = read_impl.decoded_bytes_per_packet * channels;

							if (len > tlen) {
								len = tlen;
							}

						}

						if (tchanged) {
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG,
											  "SPYED CHANNEL CODEC CHANGE FROM %dhz@%dc to %dhz@%dc\n",
											  ep->tread_impl.actual_samples_per_second,
											  ep->tread_impl.number_of_channels,
											  tread_impl.actual_samples_per_second,
											  tread_impl.number_of_channels);
						}
						

						switch_core_codec_destroy(&codec);

						if (tread_impl.decoded_bytes_per_packet < read_impl.decoded_bytes_per_packet) {
							if (switch_core_codec_init(&codec,
													   "L16",
													   NULL,
													   NULL,
													   read_impl.actual_samples_per_second,
													   read_impl.microseconds_per_packet / 1000,
													   read_impl.number_of_channels,
													   SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE,
													   NULL, switch_core_session_get_pool(session)) != SWITCH_STATUS_SUCCESS) {
									switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Cannot init codec\n");
									switch_buffer_unlock(ep->buffer);
									goto end;
							} 
							buffered = 1;
							lcm = switch_lcm(tread_impl.decoded_bytes_per_packet, read_impl.decoded_bytes_per_packet);
						} else {
							if (switch_core_codec_init(&codec,
												   "L16",
												   NULL,
												   NULL,
												   tread_impl.actual_samples_per_second,
												   tread_impl.microseconds_per_packet / 1000,
												   tread_impl.number_of_channels,
												   SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE,
												   NULL, switch_core_session_get_pool(session)) != SWITCH_STATUS_SUCCESS) {
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Cannot init codec\n");
								switch_buffer_unlock(ep->buffer);
								goto end;
							}
							if (buffered == 1) {
								buffered = 0;
							}
						}

						ep->read_impl = read_impl;
						ep->tread_impl = tread_impl;
					}


					if (ep->tread_impl.number_of_channels != ep->read_impl.number_of_channels) {
						uint32_t rlen = write_frame.datalen / 2 / ep->tread_impl.number_of_channels;

						switch_mux_channels((int16_t *) write_frame.data, rlen, ep->tread_impl.number_of_channels, ep->read_impl.number_of_channels);
						write_frame.datalen = rlen * 2 * ep->read_impl.number_of_channels;
						write_frame.samples = write_frame.datalen / 2;
					}

					if ((status = switch_core_session_write_frame(session, &write_frame, SWITCH_IO_FLAG_NONE, 0)) != SWITCH_STATUS_SUCCESS) {
						break;
					}

					switch_buffer_unlock(ep->buffer);
					switch_buffer_lock(ep->buffer);

					if (ep->tread_impl.decoded_bytes_per_packet == ep->read_impl.decoded_bytes_per_packet) {
						/* push just the number of samples worth of a packet. */
						break;
					}
				}
				switch_buffer_unlock(ep->buffer);
			}
		}

	  end_loop:

		/* Tell the channel we are no longer going to be in a bridge */
		msg.message_id = SWITCH_MESSAGE_INDICATE_UNBRIDGE;
		switch_core_session_receive_message(session, &msg);

		status = SWITCH_STATUS_SUCCESS;
	  end:

		if (codec_initialized)
			switch_core_codec_destroy(&codec);

		if (bug) {
			switch_core_media_bug_remove(tsession, &bug);
		}

		if (ep) {
			if (ep->buffer) {
				switch_buffer_destroy(&ep->buffer);
			}

			if (ep->r_buffer) {
				switch_buffer_destroy(&ep->r_buffer);
			}

			if (ep->w_buffer) {
				switch_buffer_destroy(&ep->w_buffer);
			}

			if (ep->resampler) {
				switch_resample_destroy(&ep->resampler);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG10, "Eavesdrop: Destroyed resampler\n");
			}

			switch_safe_free(ep->r_data);
			switch_safe_free(ep->w_data);
			switch_safe_free(ep->resample_data);
			switch_safe_free(ep->r_reverse_resample_data);
			switch_safe_free(ep->w_reverse_resample_data);
			switch_safe_free(ep->frame_data);
			switch_safe_free(ep->demux_data);

			if (ep->r_reverse_resampler) {
				switch_resample_destroy(&ep->r_reverse_resampler);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG10, "Eavesdrop: Destroyed read reverse resampler\n");
			}
			if (ep->w_reverse_resampler) {
				switch_resample_destroy(&ep->w_reverse_resampler);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG10, "Eavesdrop: Destroyed write reverse resampler\n");
			}
			/* Keep old resampler pointer for backward compatibility */
			if (ep->reverse_resampler) {
				ep->reverse_resampler = NULL;  /* Already destroyed above */
			}
		}

		switch_core_session_rwunlock(tsession);

		switch_core_session_reset(session, SWITCH_TRUE, SWITCH_TRUE);
	}

	return status;
}

static switch_status_t record_helper_create(struct record_helper **rh, switch_core_session_t *session)
{
	switch_status_t status;
	switch_memory_pool_t *pool;
	struct record_helper *newrh;

	assert(rh);
	assert(session);

	if ((status = switch_core_new_memory_pool(&pool)) != SWITCH_STATUS_SUCCESS) {
		return status;
	}

	if (!(newrh = switch_core_alloc(pool, sizeof(*newrh)))) {
		switch_core_destroy_memory_pool(&pool);
		return SWITCH_STATUS_MEMERR;
	}

	newrh->helper_pool = pool;
	newrh->recording_session = session;
	switch_mutex_init(&newrh->flag_mutex, SWITCH_MUTEX_NESTED, pool);

	*rh = newrh;

	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t record_helper_destroy(struct record_helper **rh, switch_core_session_t *session)
{
	switch_memory_pool_t *pool;

	assert(rh);
	assert(*rh);
	assert(session);

	{
		int foreign;

		switch_mutex_lock((*rh)->flag_mutex);
		foreign = ((*rh)->recording_session != session);
		switch_mutex_unlock((*rh)->flag_mutex);

		if (foreign) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Destroying a record helper of another session!\n");
		}
	}

	if ((*rh)->native) {
		switch_core_file_close(&(*rh)->in_fh);
		switch_core_file_close(&(*rh)->out_fh);
	} else if((*rh)->fh) {
		switch_core_file_close((*rh)->fh);
	}

	switch_event_safe_destroy((*rh)->variables);

	pool = (*rh)->helper_pool;
	switch_core_destroy_memory_pool(&pool);
	*rh = NULL;

	return SWITCH_STATUS_SUCCESS;
}

/* Recorder network settings that a session may override, and the mod_av file param each
 * one maps to.  The channel-variable spelling matches the RECORD_* settings beside it;
 * the param spelling matches avformat.conf.  All four timeouts are milliseconds -- the
 * rw_timeout file param is microseconds, being ffmpeg's own, and is not one of these. */
static const struct {
	const char *var;
	const char *param;
} record_net_vars[] = {
	{ "RECORD_NETWORK_RESILIENCY", "network_resiliency" },
	{ "RECORD_NETWORK_CONNECT_TIMEOUT_MS", "network_connect_timeout" },
	{ "RECORD_NETWORK_RW_TIMEOUT_MS", "network_rw_timeout" },
	{ "RECORD_NETWORK_MAX_RW_TIMEOUT_MS", "network_max_rw_timeout" },
	{ "RECORD_NETWORK_ASYNC_OPEN", "network_async_open" }
};

static const char *get_recording_var(switch_channel_t *channel, switch_event_t *vars, const char *name)
{
	const char *val = NULL;
	if (!vars || !(val = switch_event_get_header(vars, name))) {
		val = switch_channel_get_variable(channel, name);
	}
	return val;
}

static int recording_var_true(switch_channel_t *channel, switch_event_t *vars, const char *name)
{
	return switch_true(get_recording_var(channel, vars, name));
}

static switch_status_t parse_recording_file_params(switch_core_session_t *session, const char *file, switch_event_t **file_params)
{
	char *file_params_data = NULL;
	char *file_params_path = NULL;

	if (zstr(file) || *file != '{') {
		return SWITCH_STATUS_SUCCESS;
	}

	file_params_data = switch_core_session_strdup(session, file);

	while (*file_params_data == '{') {
		if (switch_event_create_brackets(file_params_data, '{', '}', ',', file_params, &file_params_path, SWITCH_FALSE) != SWITCH_STATUS_SUCCESS || !file_params_path) {
			switch_event_safe_destroy(*file_params);
			return SWITCH_STATUS_FALSE;
		}

		file_params_data = file_params_path;
		while (*file_params_data == ' ') file_params_data++;
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_record_session_event(switch_core_session_t *session, const char *file, uint32_t limit, switch_file_handle_t *fh, switch_event_t *vars)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	const char *p;
	const char *vval;
	switch_media_bug_t *bug;
	switch_status_t status;
	time_t to = 0;
	switch_media_bug_flag_t flags = SMBF_READ_STREAM | SMBF_WRITE_STREAM | SMBF_READ_PING;
	uint8_t channels;
	switch_codec_implementation_t read_impl = { 0 };
	struct record_helper *rh = NULL;
	int file_flags = SWITCH_FILE_FLAG_WRITE | SWITCH_FILE_DATA_SHORT;
	switch_bool_t hangup_on_error = SWITCH_FALSE;
	char *file_path = NULL;
	char redacted[512];
	char *ext;
	char *in_file = NULL, *out_file = NULL;
	/* Keep file as the caller-visible recording identity; file_open_path may
	 * include effective writer params used only for switch_core_file_open(). */
	const char *file_open_path = file;
	/* What is actually handed to switch_core_file_open(): file_open_path plus any
	 * params meant only for the writer, which must not leak into logs or events. */
	const char *file_open_arg = NULL;
	switch_event_t *file_params = NULL;
	int have_recording_file_param_override = 0;
	struct record_epoch history = {0};
	if (recording_var_true(channel, vars, "RECORD_CORRECT_TIMING") && session->record_epoch_mutex) {
		switch_mutex_lock(session->record_epoch_mutex);
		history = session->record_epoch;
		switch_mutex_unlock(session->record_epoch_mutex);
		if (history.ready == 8 && history.timer) {
			switch_time_t elapsed = switch_mono_micro_time_now() - history.last;
			int ticks = (int)((elapsed + 5000) / 20000);
			/* Before the first missing read, keep the anchor but exclude no packets. */
			if (!history.fill) {
				if (elapsed < 0 || elapsed > 20000) history.ready = 0;
			} else if (elapsed < 15000 || elapsed > 1015000 || abs(ticks - (int)history.fill) > 1)
				history.ready = 0;
			else {
				if (ticks < (int)history.fill) history.fill = ticks;
				if (!history.phase) history.fill--;
				/* A partial interval is also a zero-exclusion start. */
			}
		} else
			history.ready = 0;
	}

	if ((p = get_recording_var(channel, vars, "RECORD_HANGUP_ON_ERROR"))) {
		hangup_on_error = switch_true(p);
	}

	if (switch_channel_pre_answer(channel) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	if (!switch_channel_media_up(channel) || !switch_core_session_get_read_codec(session)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Can not record session.  Media not enabled on channel\n");
		return SWITCH_STATUS_FALSE;
	}

	switch_core_session_get_read_impl(session, &read_impl);
	channels = read_impl.number_of_channels;

	if ((bug = switch_channel_get_private(channel, file))) {
		if (recording_var_true(channel, vars, "RECORD_TOGGLE_ON_REPEAT")) {
			return switch_ivr_stop_record_session(session, file);
		}

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "Already recording [%s]\n", file);
		return SWITCH_STATUS_SUCCESS;
	}


	if (recording_var_true(channel, vars, "RECORD_CHECK_BRIDGE")) {
		switch_core_session_t *other_session;
		int exist = 0;
		switch_status_t rstatus = SWITCH_STATUS_SUCCESS;

		if (switch_core_session_get_partner(session, &other_session) == SWITCH_STATUS_SUCCESS) {
			switch_channel_t *other_channel = switch_core_session_get_channel(other_session);
			if ((bug = switch_channel_get_private(other_channel, file))) {
				if (switch_true(switch_channel_get_variable(other_channel, "RECORD_TOGGLE_ON_REPEAT"))) {
					rstatus = switch_ivr_stop_record_session(other_session, file);
				} else {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(other_session), SWITCH_LOG_WARNING, "Already recording [%s]\n", file);
				}
				exist = 1;
			}
			switch_core_session_rwunlock(other_session);
		}

		if (exist) {
			return rstatus;
		}
	}

	if ((status = record_helper_create(&rh, session)) != SWITCH_STATUS_SUCCESS) {
		return status;
	}

	if (fh) {
		switch_file_handle_t *newfh;

		if ((status = switch_core_file_handle_dup(fh, &newfh, rh->helper_pool)) != SWITCH_STATUS_SUCCESS) {
			switch_goto_status(status, err);
		}

		fh = newfh;
	} else {
		if (!(fh = switch_core_alloc(rh->helper_pool, sizeof(*fh)))) {
			switch_goto_status(SWITCH_STATUS_MEMERR, err);
		}
	}

	if ((status = parse_recording_file_params(session, file, &file_params)) != SWITCH_STATUS_SUCCESS) {
		switch_goto_status(status, err);
	}
	
	if (recording_var_true(channel, vars, "RECORD_WRITE_ONLY")) {
		flags &= ~SMBF_READ_STREAM;
		flags |= SMBF_WRITE_STREAM;
	}

	if (recording_var_true(channel, vars, "RECORD_READ_ONLY")) {
		flags &= ~SMBF_WRITE_STREAM;
		flags |= SMBF_READ_STREAM;
	}

	if (recording_var_true(channel, vars, "RECORD_BUG_TOP")) {
		flags &= ~SMBF_LAST;
		flags |= SMBF_FIRST;
	}

	if (recording_var_true(channel, vars, "RECORD_BUG_BOTTOM")) {
		flags &= ~SMBF_FIRST;
		flags |= SMBF_LAST;
	}

	/* Per-recording 'stereo'/'stereo_swap' vars take precedence over channel-level
	 * RECORD_STEREO, preventing cross-contamination between concurrent recordings.
	 * Leading file params are also checked so record_session media-bug channel mode
	 * matches file params that switch_core_file_open() already honors. */
	{
		int want_stereo = 0, want_swap = 0;
		int have_override = 0;
		int have_force_channels = 0;
		int force_channels = 0;
		int stereo_force_channels = 0;
		const char *fc = NULL;
		const char *file_after_params = NULL;
		const char *file_param_end = NULL;

		if (vars) {
			const char *sv = switch_event_get_header(vars, "stereo");
			const char *sw = switch_event_get_header(vars, "stereo_swap");
			if (sv || sw) {
				/* Per-recording override: resolve both from vars only, no channel fallback */
				have_override = 1;
				if (sv) want_stereo = switch_true(sv);
				if (sw) want_swap = switch_true(sw);
				if (want_swap) want_stereo = 1;
				stereo_force_channels = want_stereo ? 2 : 1;
			}
		}

		fc = vars ? switch_event_get_header(vars, "force_channels") : NULL;

		if (file_params) {
			const char *sv = switch_event_get_header(file_params, "stereo");
			const char *sw = switch_event_get_header(file_params, "stereo_swap");

			if (!fc) {
				fc = switch_event_get_header(file_params, "force_channels");
			}

			if (!have_override && (sv || sw)) {
				/* Leading file-param override: resolve both from file params only, no channel fallback */
				have_override = 1;
				if (sv) want_stereo = switch_true(sv);
				if (sw) want_swap = switch_true(sw);
				if (want_swap) want_stereo = 1;
				stereo_force_channels = want_stereo ? 2 : 1;
			}

			if (sv || sw || fc) {
				have_recording_file_param_override = 1;
			}
		}

		if (fc) {
			have_recording_file_param_override = 1;
		}

		if (!zstr(fc)) {
			force_channels = atoi(fc);
			if (force_channels > 0 && force_channels < 3) {
				have_force_channels = 1;
			}
		}

		if (!have_override && have_force_channels) {
			/* Match the media bug frame layout to the requested file channel count. */
			have_override = 1;
			want_stereo = (force_channels == 2) ? 1 : 0;
			want_swap = 0;
		}

		if (!have_override) {
			want_stereo = recording_var_true(channel, vars, "RECORD_STEREO");
			want_swap = recording_var_true(channel, vars, "RECORD_STEREO_SWAP");
		}

		if (channels == 1) {
			if (want_swap == 1) {
				flags |= SMBF_STEREO | SMBF_STEREO_SWAP;
				channels = 2;
			} else if (want_stereo == 1) {
				flags |= SMBF_STEREO;
				flags &= ~SMBF_STEREO_SWAP;
				channels = 2;
			}
		} else if (channels == 2) {
			flags |= SMBF_REAL_STEREO;
			if (want_swap == 1) {
				flags |= SMBF_STEREO | SMBF_STEREO_SWAP;
			} else if (want_stereo == 1) {
				flags |= SMBF_STEREO;
				flags &= ~SMBF_STEREO_SWAP;
			}
			if (!(flags & SMBF_STEREO)) {
				channels = 1;
			}
		}

		if (stereo_force_channels && have_force_channels && force_channels != stereo_force_channels && !zstr(file) && *file == '{') {
			/* Keep switch_core_file_open() aligned with explicit stereo=true/false when
			 * an older force_channels value is present in the leading file params. */
			file_after_params = file;
			while (!zstr(file_after_params) && *file_after_params == '{') {
				file_param_end = switch_find_end_paren(file_after_params, '{', '}');
				if (!file_param_end) {
					switch_goto_status(SWITCH_STATUS_FALSE, err);
				}
				file_after_params = file_param_end + 1;
				while (*file_after_params == ' ') file_after_params++;
			}
			if (file_after_params && file_after_params != file) {
				file_open_path = switch_core_sprintf(rh->helper_pool, "%.*s{force_channels=%d}%s",
										 (int)(file_after_params - file), file, stereo_force_channels, file_after_params);
				have_recording_file_param_override = 1;
			}
		}
	}

	switch_event_safe_destroy(file_params);

	if (recording_var_true(channel, vars, "RECORD_ANSWER_REQ")) {
		flags |= SMBF_ANSWER_REQ;
	}

	if (recording_var_true(channel, vars, "RECORD_BRIDGE_REQ")) {
		flags |= SMBF_BRIDGE_REQ;
	}

	if (recording_var_true(channel, vars, "RECORD_STEREO_NO_DOWN_MIX")) {
		flags |= SMBF_STEREO_NO_DOWN_MIX;
	}

	if (recording_var_true(channel, vars, "RECORD_CONTINUE_ON_HOLD")) {
		flags |= SMBF_CONTINUE_ON_HOLD;
	}

	if (recording_var_true(channel, vars, "RECORD_APPEND")) {
		file_flags |= SWITCH_FILE_WRITE_APPEND;
	}

	fh->samplerate = 0;
	if ((vval = get_recording_var(channel, vars, "record_sample_rate"))) {
		int tmp = 0;

		tmp = atoi(vval);

		if (switch_is_valid_rate(tmp)) {
			fh->samplerate = tmp;
		}
	}

	if (!fh->samplerate) {
		fh->samplerate = read_impl.actual_samples_per_second;
	}

	fh->channels = channels;

	if ((vval = get_recording_var(channel, vars, "enable_file_write_buffering"))) {
		int tmp = atoi(vval);

		if (tmp > 0) {
			fh->pre_buffer_datalen = tmp;
		} else if (switch_true(vval)) {
			fh->pre_buffer_datalen = SWITCH_DEFAULT_FILE_BUFFER_LEN;
		}

	} else {
		fh->pre_buffer_datalen = SWITCH_DEFAULT_FILE_BUFFER_LEN;
	}

	if (!switch_is_file_path(file_open_path)) {
		char *tfile = NULL;
		char *e;
		const char *prefix;

		prefix = get_recording_var(channel, vars, "sound_prefix");

		if (!prefix) {
			prefix = SWITCH_GLOBAL_dirs.base_dir;
		}

		if (*file_open_path == '[') {
			tfile = switch_core_strdup(rh->helper_pool, file_open_path);
			if ((e = switch_find_end_paren(tfile, '[', ']'))) {
				*e = '\0';
				file_open_path = e + 1;
			} else {
				tfile = NULL;
			}
		} else {
			file_path = switch_core_sprintf(rh->helper_pool, "%s%s%s", prefix, SWITCH_PATH_SEPARATOR, file_open_path);
		}

		file_open_path = switch_core_sprintf(rh->helper_pool, "%s%s%s%s%s", switch_str_nil(tfile), tfile ? "]" : "", prefix, SWITCH_PATH_SEPARATOR, file_open_path);
	} else {
		file_path = switch_core_strdup(rh->helper_pool, file_open_path);
	}

	if (file_path && !strstr(file_path, SWITCH_URL_SEPARATOR)) {
		char *p;
		char *path = switch_core_strdup(rh->helper_pool, file_path);
		char *path_param_end = NULL;

		if ((p = strrchr(path, *SWITCH_PATH_SEPARATOR))) {
			*p = '\0';

			while (*path == '{') {
				path_param_end = switch_find_end_paren(path, '{', '}');
				if (!path_param_end) {
					break;
				}
				path = path_param_end + 1;
				while (*path == ' ') path++;
			}

			if (switch_dir_make_recursive(path, SWITCH_DEFAULT_DIR_PERMS, switch_core_session_get_pool(session)) != SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error creating %s\n", path);
				set_completion_cause(rh, "uri-failure");
				switch_goto_status(SWITCH_STATUS_GENERR, err);
			}

		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error finding the folder path section in '%s'\n", path);
			path = NULL;
		}
	}

	if ((ext = strrchr(file_open_path, '.'))) {
		ext++;

		if (switch_channel_test_flag(channel, CF_VIDEO)) {
			file_flags |= SWITCH_FILE_FLAG_VIDEO;
		}

		/* Tell the format that writes will be driven by a dedicated thread, so one that
		 * talks to the network may postpone connecting rather than doing it here, on
		 * the session thread.  Mirrors the condition record_callback uses when it
		 * decides whether to create that thread; kept out of file_open_path so log and
		 * event text still name the recording as the caller wrote it.
		 *
		 * The recorder network settings ride along in the same block.  It is prepended
		 * rather than appended so that a value the caller wrote in its own brace block
		 * wins: switch_event_create_brackets sets EF_UNIQ_HEADERS, so the later of two
		 * occurrences replaces the earlier.  Precedence is therefore
		 *
		 *     {} on the record command  >  channel variable  >  avformat.conf  */
		{
			const char *use_thread = get_recording_var(channel, vars, "RECORD_USE_THREAD");
			const char *params = "";
			size_t i;

			if (zstr(use_thread) || switch_true(use_thread)) {
				params = "writer_thread=true";
			}

			for (i = 0; i < switch_arraylen(record_net_vars); i++) {
				const char *val = get_recording_var(channel, vars, record_net_vars[i].var);

				if (zstr(val)) {
					continue;
				}

				/* A value carrying a delimiter would not just be ignored downstream, it
				 * would truncate the brace block and corrupt the recording path. */
				if (strpbrk(val, "{},")) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
									  "Ignoring %s '%s': it contains a brace or comma\n",
									  record_net_vars[i].var, val);
					continue;
				}

				params = switch_core_sprintf(rh->helper_pool, "%s%s%s=%s", params,
											 zstr(params) ? "" : ",", record_net_vars[i].param, val);
			}

			file_open_arg = zstr(params) ? file_open_path :
				switch_core_sprintf(rh->helper_pool, "{%s}%s", params, file_open_path);
		}

		if (switch_core_file_open(fh, file_open_arg, channels, read_impl.actual_samples_per_second, file_flags, NULL) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error opening %s\n", file_open_path);
			if (hangup_on_error) {
				switch_channel_hangup(channel, SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER);
				switch_core_session_reset(session, SWITCH_TRUE, SWITCH_TRUE);
			}
			send_record_error_event(channel, file_open_path, "Error opening file");
			set_completion_cause(rh, "uri-failure");
			switch_goto_status(SWITCH_STATUS_GENERR, err);
		}

		if (fh->params) {
			if ((p = switch_event_get_header(fh->params,"record_write_only")) && switch_true(p)) {
				flags &= ~SMBF_READ_STREAM;
				flags |= SMBF_WRITE_STREAM;
			}


			if ((p = switch_event_get_header(fh->params, "record_read_only")) && switch_true(p)) {
				flags &= ~SMBF_WRITE_STREAM;
				flags |= SMBF_READ_STREAM;
			}
		}

		if (switch_core_file_has_video(fh, SWITCH_TRUE)) {
			//switch_core_media_set_video_file(session, fh, SWITCH_RW_READ);
			//switch_channel_set_flag_recursive(session->channel, CF_VIDEO_DECODED_READ);

			if (recording_var_true(channel, vars, "record_concat_video")) {
				flags |= SMBF_READ_VIDEO_STREAM;
				flags |= SMBF_WRITE_VIDEO_STREAM;
			} else if (recording_var_true(channel, vars, "record_bleg_video")) {
				flags |= SMBF_WRITE_VIDEO_STREAM;
			} else {
				flags |= SMBF_READ_VIDEO_STREAM;
			}
		} else {
			flags &= ~SMBF_READ_VIDEO_PING;
			flags &= ~SMBF_READ_VIDEO_STREAM;
			flags &= ~SMBF_WRITE_VIDEO_STREAM;
		}

	} else {
		int tflags = 0;

		ext = read_impl.iananame;

		in_file = switch_core_sprintf(rh->helper_pool, "%s-in.%s", file_open_path, ext);
		out_file = switch_core_sprintf(rh->helper_pool, "%s-out.%s", file_open_path, ext);
		rh->in_fh.pre_buffer_datalen = rh->out_fh.pre_buffer_datalen = fh->pre_buffer_datalen;
		channels = 1;
		switch_set_flag(&rh->in_fh, SWITCH_FILE_NATIVE);
		switch_set_flag(&rh->out_fh, SWITCH_FILE_NATIVE);

		if (switch_core_file_open(&rh->in_fh, in_file, channels, read_impl.actual_samples_per_second, file_flags, NULL) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error opening %s\n", in_file);
			if (hangup_on_error) {
				switch_channel_hangup(channel, SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER);
				switch_core_session_reset(session, SWITCH_TRUE, SWITCH_TRUE);
			}
			send_record_error_event(channel, in_file, "Error opening file");
			set_completion_cause(rh, "uri-failure");
			switch_goto_status(SWITCH_STATUS_GENERR, err);
		}

		if (switch_core_file_open(&rh->out_fh, out_file, channels, read_impl.actual_samples_per_second, file_flags, NULL) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error opening %s\n", out_file);
			switch_core_file_close(&rh->in_fh);
			if (hangup_on_error) {
				switch_channel_hangup(channel, SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER);
				switch_core_session_reset(session, SWITCH_TRUE, SWITCH_TRUE);
			}
			send_record_error_event(channel, out_file, "Error opening file");
			set_completion_cause(rh, "uri-failure");
			switch_goto_status(SWITCH_STATUS_GENERR, err);
		}

		rh->native = 1;
		fh = NULL;

		if ((flags & SMBF_WRITE_STREAM)) {
			tflags |= SMBF_TAP_NATIVE_WRITE;
		}

		if ((flags & SMBF_READ_STREAM)) {
			tflags |= SMBF_TAP_NATIVE_READ;
		}

		flags = tflags;
	}

	if ((p = get_recording_var(channel, vars, "RECORD_TITLE"))) {
		vval = (const char *) switch_core_strdup(rh->helper_pool, p);
		if (fh) switch_core_file_set_string(fh, SWITCH_AUDIO_COL_STR_TITLE, vval);
		switch_channel_set_variable(channel, "RECORD_TITLE", NULL);
	}

	if ((p = get_recording_var(channel, vars, "RECORD_COPYRIGHT"))) {
		vval = (const char *) switch_core_strdup(rh->helper_pool, p);
		if (fh) switch_core_file_set_string(fh, SWITCH_AUDIO_COL_STR_COPYRIGHT, vval);
		switch_channel_set_variable(channel, "RECORD_COPYRIGHT", NULL);
	}

	if ((p = get_recording_var(channel, vars, "RECORD_SOFTWARE"))) {
		vval = (const char *) switch_core_strdup(rh->helper_pool, p);
		if (fh) switch_core_file_set_string(fh, SWITCH_AUDIO_COL_STR_SOFTWARE, vval);
		switch_channel_set_variable(channel, "RECORD_SOFTWARE", NULL);
	}

	if ((p = get_recording_var(channel, vars, "RECORD_ARTIST"))) {
		vval = (const char *) switch_core_strdup(rh->helper_pool, p);
		if (fh) switch_core_file_set_string(fh, SWITCH_AUDIO_COL_STR_ARTIST, vval);
		switch_channel_set_variable(channel, "RECORD_ARTIST", NULL);
	}

	if ((p = get_recording_var(channel, vars, "RECORD_COMMENT"))) {
		vval = (const char *) switch_core_strdup(rh->helper_pool, p);
		if (fh) switch_core_file_set_string(fh, SWITCH_AUDIO_COL_STR_COMMENT, vval);
		switch_channel_set_variable(channel, "RECORD_COMMENT", NULL);
	}

	if ((p = get_recording_var(channel, vars, "RECORD_DATE"))) {
		vval = (const char *) switch_core_strdup(rh->helper_pool, p);
		if (fh) switch_core_file_set_string(fh, SWITCH_AUDIO_COL_STR_DATE, vval);
		switch_channel_set_variable(channel, "RECORD_DATE", NULL);
	}

	if (limit) {
		to = switch_epoch_time_now(NULL) + limit;
	}

	rh->fh = fh;
	rh->file = switch_core_strdup(rh->helper_pool, file);
	rh->log_file = switch_core_strdup(rh->helper_pool, switch_redact_file_target(file, redacted, sizeof(redacted)));
	rh->packet_len = read_impl.decoded_bytes_per_packet;

	if (file_flags & SWITCH_FILE_WRITE_APPEND) {
		rh->min_sec = 3;
	}

	if ((p = get_recording_var(channel, vars, "RECORD_STOP_WRITE_ON_ERROR"))) {
		rh->stop_write_on_error = switch_true(p);
	} else {
		// Default is disabled
		rh->stop_write_on_error = SWITCH_FALSE;
	}
	
	/* Ceiling on how much audio may queue for the recording thread.  Per-recording
	 * variable first, then a global default so it can be set fleet-wide without the
	 * caller having to know about it; unset means unbounded, as before. */
	if (!(p = get_recording_var(channel, vars, "RECORD_BUFFER_MAX_MS"))) {
		/* _pdup, not the plain getter: that one returns the pointer after dropping the
		 * lock, so a concurrent global_setvar could free it under us. */
		p = switch_core_get_variable_pdup("record_buffer_max_ms", rh->helper_pool);
	}

	if (!zstr(p)) {
		char *endptr = NULL;
		long tmp = strtol(p, &endptr, 10);

		/* Strict: atoi("2s") would yield 2, i.e. a 2ms ceiling that discards audio on
		 * every frame for the whole call while looking like a working recording.  A
		 * typo here has to be refused, not silently honoured. */
		if (!endptr || *endptr != '\0' || tmp < RECORD_BUFFER_MIN_MS || tmp > RECORD_TIMEOUT_MAX_MS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
							  "Ignoring RECORD_BUFFER_MAX_MS '%s' (expected %d-%d ms as a plain integer); "
							  "recording buffer stays unbounded\n", p, RECORD_BUFFER_MIN_MS, RECORD_TIMEOUT_MAX_MS);
		} else {
			/* ms of 16-bit samples at the rate and channel count we actually write.
			 * Multiply before dividing so rates that are not a multiple of 1000 are
			 * not truncated away. */
			rh->buffer_max_bytes = (switch_size_t) tmp * read_impl.actual_samples_per_second / 1000 * 2 * channels;
		}
	}

	/* How long a run of consecutive write failures is tolerated before this recording is
	 * abandoned.  Unlike the other settings this one has a working default rather than
	 * being off, because the alternative is retrying a dead destination on every frame;
	 * it is configurable so a deployment that would rather wait longer can, and 0 turns
	 * it off. */
	rh->write_error_grace_ms = RECORD_WRITE_ERROR_GRACE_MS;

	if (!(p = get_recording_var(channel, vars, "RECORD_WRITE_ERROR_GRACE_MS"))) {
		p = switch_core_get_variable_pdup("record_write_error_grace_ms", rh->helper_pool);
	}

	if (!zstr(p)) {
		char *endptr = NULL;
		long tmp = strtol(p, &endptr, 10);

		if (!endptr || *endptr != '\0' || tmp < 0 || tmp > RECORD_TIMEOUT_MAX_MS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
							  "Ignoring RECORD_WRITE_ERROR_GRACE_MS '%s' (expected 0-%d milliseconds as a plain integer); "
							  "keeping the %dms default\n", p, RECORD_TIMEOUT_MAX_MS, rh->write_error_grace_ms);
		} else {
			rh->write_error_grace_ms = (int) tmp;
		}
	}

	/* How long the close path waits for the recording thread to finish flushing before
	 * aborting its I/O.  Unset means wait indefinitely, as before. */
	if (!(p = get_recording_var(channel, vars, "RECORD_CLOSE_TIMEOUT_MS"))) {
		p = switch_core_get_variable_pdup("record_close_timeout_ms", rh->helper_pool);
	}

	if (!zstr(p)) {
		char *endptr = NULL;
		long tmp = strtol(p, &endptr, 10);

		if (!endptr || *endptr != '\0' || tmp < 0 || tmp > RECORD_TIMEOUT_MAX_MS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
							  "Ignoring RECORD_CLOSE_TIMEOUT_MS '%s' (expected 0-%d milliseconds as a plain integer); "
							  "close will wait indefinitely\n", p, RECORD_TIMEOUT_MAX_MS);
		} else {
			/* Rounded up to the 10ms polling granularity below. */
			rh->close_timeout_ms = (int) tmp;
		}
	}

	if ((p = get_recording_var(channel, vars, "RECORD_MIN_SEC"))) {
		int tmp = atoi(p);
		if (tmp >= 0) {
			rh->min_sec = tmp;
		}
	}

	if ((p = get_recording_var(channel, vars, "RECORD_INITIAL_TIMEOUT_MS"))) {
		int tmp = atoi(p);
		if (tmp >= 0) {
			rh->initial_timeout_ms = tmp;
			rh->silence_threshold = 200;
		}
	}

	if ((p = get_recording_var(channel, vars, "RECORD_FINAL_TIMEOUT_MS"))) {
		int tmp = atoi(p);
		if (tmp >= 0) {
			rh->final_timeout_ms = tmp;
			rh->silence_threshold = 200;
		}
	}

	if ((p = get_recording_var(channel, vars, "RECORD_SILENCE_THRESHOLD"))) {
		int tmp = atoi(p);
		if (tmp >= 0) {
			rh->silence_threshold = tmp;
		}
	}

	if (vars) {
		switch_event_dup(&rh->variables, vars);
	}

	/* Get record_label from fh->params if present (parsed by switch_core_file_open) */
	rh->record_label = NULL;
	
	if (fh && fh->params) {
		const char *label = switch_event_get_header(fh->params, "record_label");
		if (!zstr(label)) {
			rh->record_label = switch_core_strdup(rh->helper_pool, label);
		}
	}

	rh->hangup_on_error = hangup_on_error;
	rh->stereo = (flags & SMBF_STEREO) ? 1 : 0;
	rh->stereo_swap = (flags & SMBF_STEREO_SWAP) ? 1 : 0;

	{
		const char *recording_override_label = "";

		if (vars && (switch_event_get_header(vars, "stereo") || switch_event_get_header(vars, "stereo_swap"))) {
			recording_override_label = " (per-recording override)";
		} else if (have_recording_file_param_override) {
			recording_override_label = " (file-param override)";
		}

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG,
			"Recording %s: channels=%d stereo=%d stereo_swap=%d%s\n",
			file_open_path, channels, rh->stereo, rh->stereo_swap, recording_override_label);
	}

	if (recording_var_true(channel, vars, "RECORD_CORRECT_TIMING") && !rh->native && rh->stereo && !rh->stereo_swap &&
		(flags & SMBF_READ_STREAM) && !(flags & SMBF_WRITE_STREAM) && !rh->silence_threshold &&
		!rh->initial_timeout_ms && !rh->final_timeout_ms && read_impl.microseconds_per_packet == 20000 &&
		fh->samplerate == 16000 && read_impl.number_of_channels == 1 && read_impl.samples_per_second >= 8000 &&
		(read_impl.actual_samples_per_second == 16000 || read_impl.actual_samples_per_second == 48000) &&
		!switch_test_flag(fh, SWITCH_FILE_WRITE_APPEND) && strlen(file) > 4 &&
		!strcasecmp(file + strlen(file) - 4, ".wav")) {
		rh->timing = switch_core_alloc(rh->helper_pool, sizeof(*rh->timing));
		rh->timing->bytes = 4 * read_impl.actual_samples_per_second / 50;
		rh->timing->step = read_impl.samples_per_second / 50;
		if (history.ready && history.step == rh->timing->step) rh->timing->epoch = history;
		switch_mutex_init(&rh->timing->mutex, SWITCH_MUTEX_NESTED, rh->helper_pool);
	}
	if ((status = switch_core_media_bug_add(session, "session_record", file, record_callback, rh, to, flags, &bug)) !=
		SWITCH_STATUS_SUCCESS) {
		if (switch_channel_ready(channel)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error adding media bug for file %s\n", file);
		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "Error adding media bug for file %s\n", file);
		}
		switch_goto_status(status, err);
	}

	if ((p = get_recording_var(channel, vars, "RECORD_PRE_BUFFER_FRAMES"))) {
		int tmp = atoi(p);

		if (tmp > 0) {
			switch_core_media_bug_set_pre_buffer_framecount(bug, tmp);
		}
	} else {
		switch_core_media_bug_set_pre_buffer_framecount(bug, 25);
	}

	switch_channel_set_private(channel, file, bug);

	if (switch_channel_test_flag(channel, CF_VIDEO)) {
		switch_core_session_message_t msg = { 0 };

		msg.from = __FILE__;
		msg.message_id = SWITCH_MESSAGE_INDICATE_VIDEO_REFRESH_REQ;

		switch_core_session_receive_message(session, &msg);
	}

	return SWITCH_STATUS_SUCCESS;

err:
	switch_event_safe_destroy(file_params);

	if (!zstr(rh->completion_cause)) {
		switch_channel_set_variable_printf(channel, "record_completion_cause", "%s", rh->completion_cause);
	}
	record_helper_destroy(&rh, session);

	return status;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_record_session(switch_core_session_t *session, const char *file, uint32_t limit, switch_file_handle_t *fh)
{
	return switch_ivr_record_session_event(session, file, limit, fh, NULL);
}

typedef struct {
	SpeexPreprocessState *read_st;
	SpeexPreprocessState *write_st;
	SpeexEchoState *read_ec;
	SpeexEchoState *write_ec;
	switch_byte_t read_data[2048];
	switch_byte_t write_data[2048];
	switch_byte_t read_out[2048];
	switch_byte_t write_out[2048];
	switch_mutex_t *read_mutex;
	switch_mutex_t *write_mutex;
	int done;
} pp_cb_t;

static switch_bool_t preprocess_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	switch_core_session_t *session = switch_core_media_bug_get_session(bug);
	switch_channel_t *channel = switch_core_session_get_channel(session);
	pp_cb_t *cb = (pp_cb_t *) user_data;
	switch_codec_implementation_t read_impl = { 0 };
	switch_frame_t *frame = NULL;

	switch_core_session_get_read_impl(session, &read_impl);

	switch (type) {
	case SWITCH_ABC_TYPE_INIT:
		{
			switch_mutex_init(&cb->read_mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(session));
			switch_mutex_init(&cb->write_mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(session));
		}
		break;
	case SWITCH_ABC_TYPE_CLOSE:
		{
			if (cb->read_st) {
				speex_preprocess_state_destroy(cb->read_st);
			}

			if (cb->write_st) {
				speex_preprocess_state_destroy(cb->write_st);
			}

			if (cb->read_ec) {
				speex_echo_state_destroy(cb->read_ec);
			}

			if (cb->write_ec) {
				speex_echo_state_destroy(cb->write_ec);
			}

			switch_channel_set_private(channel, "_preprocess", NULL);
		}
		break;
	case SWITCH_ABC_TYPE_READ_REPLACE:
		{
			if (cb->done)
				return SWITCH_FALSE;
			frame = switch_core_media_bug_get_read_replace_frame(bug);

			if (cb->read_st) {

				if (cb->read_ec) {
					speex_echo_cancellation(cb->read_ec, (int16_t *) frame->data, (int16_t *) cb->write_data, (int16_t *) cb->read_out);
					memcpy(frame->data, cb->read_out, frame->datalen);
				}

				speex_preprocess_run(cb->read_st, frame->data);
			}

			if (cb->write_ec) {
				memcpy(cb->read_data, frame->data, frame->datalen);
			}
		}
		break;
	case SWITCH_ABC_TYPE_WRITE_REPLACE:
		{
			if (cb->done)
				return SWITCH_FALSE;
			frame = switch_core_media_bug_get_write_replace_frame(bug);

			if (cb->write_st) {

				if (cb->write_ec) {
					speex_echo_cancellation(cb->write_ec, (int16_t *) frame->data, (int16_t *) cb->read_data, (int16_t *) cb->write_out);
					memcpy(frame->data, cb->write_out, frame->datalen);
				}

				speex_preprocess_run(cb->write_st, frame->data);
			}

			if (cb->read_ec) {
				memcpy(cb->write_data, frame->data, frame->datalen);
			}
		}
		break;
	default:
		break;
	}

	return SWITCH_TRUE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_preprocess_session(switch_core_session_t *session, const char *cmds)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_media_bug_t *bug;
	switch_status_t status;
	time_t to = 0;
	switch_media_bug_flag_t flags = SMBF_NO_PAUSE;
	switch_codec_implementation_t read_impl = { 0 };
	pp_cb_t *cb;
	int update = 0;
	int argc;
	char *mydata = NULL, *argv[5];
	int i = 0;

	switch_core_session_get_read_impl(session, &read_impl);

	if ((cb = switch_channel_get_private(channel, "_preprocess"))) {
		update = 1;
	} else {
		cb = switch_core_session_alloc(session, sizeof(*cb));
	}


	if (update) {
		if (!strcasecmp(cmds, "stop")) {
			cb->done = 1;
			return SWITCH_STATUS_SUCCESS;
		}
	}

	mydata = strdup(cmds);
	argc = switch_separate_string(mydata, ',', argv, (sizeof(argv) / sizeof(argv[0])));

	for (i = 0; i < argc; i++) {
		char *var = argv[i];
		char *val = NULL;
		char rw;
		int tr;
		int err = 1;
		SpeexPreprocessState *st = NULL;
		SpeexEchoState *ec = NULL;
		switch_mutex_t *mutex = NULL;
		int r = 0;

		if (var) {
			if ((val = strchr(var, '='))) {
				*val++ = '\0';

				rw = *var++;
				while (*var == '.' || *var == '_') {
					var++;
				}

				if (rw == 'r') {
					if (!cb->read_st) {
						cb->read_st = speex_preprocess_state_init(read_impl.samples_per_packet, read_impl.samples_per_second);
						flags |= SMBF_READ_REPLACE;
					}
					st = cb->read_st;
					ec = cb->read_ec;
					mutex = cb->read_mutex;
				} else if (rw == 'w') {
					if (!cb->write_st) {
						cb->write_st = speex_preprocess_state_init(read_impl.samples_per_packet, read_impl.samples_per_second);
						flags |= SMBF_WRITE_REPLACE;
					}
					st = cb->write_st;
					ec = cb->write_ec;
					mutex = cb->write_mutex;
				}

				if (mutex)
					switch_mutex_lock(mutex);

				if (st) {
					err = 0;
					tr = switch_true(val);
					if (!strcasecmp(var, "agc")) {
						int l = read_impl.samples_per_second;
						int tmp = atoi(val);

						if (!tr) {
							l = tmp;
						}

						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Setting AGC on %c to %d\n", rw, tr);
						speex_preprocess_ctl(st, SPEEX_PREPROCESS_SET_AGC, &tr);
						speex_preprocess_ctl(st, SPEEX_PREPROCESS_SET_AGC_LEVEL, &l);

					} else if (!strcasecmp(var, "noise_suppress")) {
						int db = atoi(val);
						if (db < 0) {
							r = speex_preprocess_ctl(st, SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &db);
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Setting NOISE_SUPPRESS on %c to %d [%d]\n", rw, db,
											  r);
						} else {
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Syntax error noise_suppress should be in -db\n");
						}
					} else if (!strcasecmp(var, "echo_cancel")) {
						int tail = 1024;
						int tmp = atoi(val);

						if (!tr && tmp > 0) {
							tail = tmp;
						} else if (!tr) {
							if (ec) {
								if (rw == 'r') {
									speex_echo_state_destroy(cb->read_ec);
									cb->read_ec = NULL;
								} else {
									speex_echo_state_destroy(cb->write_ec);
									cb->write_ec = NULL;
								}
							}

							ec = NULL;
						}

						if (!ec) {
							if (rw == 'r') {
								ec = cb->read_ec = speex_echo_state_init(read_impl.samples_per_packet, tail);
								speex_echo_ctl(ec, SPEEX_ECHO_SET_SAMPLING_RATE, &read_impl.samples_per_second);
								flags |= SMBF_WRITE_REPLACE;
							} else {
								ec = cb->write_ec = speex_echo_state_init(read_impl.samples_per_packet, tail);
								speex_echo_ctl(ec, SPEEX_ECHO_SET_SAMPLING_RATE, &read_impl.samples_per_second);
								flags |= SMBF_READ_REPLACE;
							}
							speex_preprocess_ctl(st, SPEEX_PREPROCESS_SET_ECHO_STATE, ec);
						}


					} else if (!strcasecmp(var, "echo_suppress")) {
						int db = atoi(val);
						if (db < 0) {
							speex_preprocess_ctl(st, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS, &db);
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Setting ECHO_SUPPRESS on %c to %d [%d]\n", rw, db,
											  r);
						} else {
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Syntax error echo_suppress should be in -db\n");
						}
					} else {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "Warning unknown parameter [%s] \n", var);
					}
				}
			}

			if (mutex)
				switch_mutex_unlock(mutex);

			if (err) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Syntax error parsing preprocessor commands\n");
			}

		} else {
			break;
		}
	}


	switch_safe_free(mydata);

	if (update) {
		return SWITCH_STATUS_SUCCESS;
	}


	if ((status = switch_core_media_bug_add(session, "preprocess", NULL,
											preprocess_callback, cb, to, flags, &bug)) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error adding media bug.\n");
		if (cb->read_st) {
			speex_preprocess_state_destroy(cb->read_st);
		}

		if (cb->write_st) {
			speex_preprocess_state_destroy(cb->write_st);
		}

		if (cb->read_ec) {
			speex_echo_state_destroy(cb->read_ec);
		}

		if (cb->write_ec) {
			speex_echo_state_destroy(cb->write_ec);
		}

		return status;
	}

	switch_channel_set_private(channel, "_preprocess", cb);

	return SWITCH_STATUS_SUCCESS;
}


typedef struct {
	switch_core_session_t *session;
	int mute;
	int read_level;
	int write_level;
	int read_mute;
	int write_mute;
} switch_session_audio_t;

static switch_bool_t session_audio_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	switch_session_audio_t *pvt = (switch_session_audio_t *) user_data;
	switch_frame_t *frame = NULL;
	int level = 0, mute = 0;
	switch_core_session_t *session = switch_core_media_bug_get_session(bug);
	switch_codec_implementation_t read_impl = { 0 };

	switch_core_session_get_read_impl(session, &read_impl);


	if (type == SWITCH_ABC_TYPE_READ_REPLACE || type == SWITCH_ABC_TYPE_WRITE_REPLACE) {
		if (!(pvt->read_level || pvt->write_level || pvt->read_mute || pvt->write_mute)) {
			switch_channel_set_private(switch_core_session_get_channel(pvt->session), "__audio", NULL);
			return SWITCH_FALSE;
		}
	}

	if (type == SWITCH_ABC_TYPE_READ_REPLACE) {
		level = pvt->read_level;
		mute = pvt->read_mute;
		frame = switch_core_media_bug_get_read_replace_frame(bug);
	} else if (type == SWITCH_ABC_TYPE_WRITE_REPLACE) {
		level = pvt->write_level;
		mute = pvt->write_mute;
		frame = switch_core_media_bug_get_write_replace_frame(bug);
	}

	if (frame) {
		if (mute) {
			if (mute > 1) {
				switch_generate_sln_silence(frame->data, frame->datalen / 2, read_impl.number_of_channels, mute);
			} else {
				memset(frame->data, 0, frame->datalen);
			}
		} else if (level) {
			switch_change_sln_volume(frame->data, frame->datalen / 2, level);
		}

		if (type == SWITCH_ABC_TYPE_READ_REPLACE) {
			switch_core_media_bug_set_read_replace_frame(bug, frame);
		} else if (type == SWITCH_ABC_TYPE_WRITE_REPLACE) {
			switch_core_media_bug_set_write_replace_frame(bug, frame);
		}
	}

	return SWITCH_TRUE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_stop_session_audio(switch_core_session_t *session)
{
	switch_media_bug_t *bug;
	switch_channel_t *channel = switch_core_session_get_channel(session);

	if ((bug = switch_channel_get_private(channel, "__audio"))) {
		switch_channel_set_private(channel, "__audio", NULL);
		switch_core_media_bug_remove(session, &bug);
		return SWITCH_STATUS_SUCCESS;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_session_audio(switch_core_session_t *session, const char *cmd, const char *direction, int level)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_media_bug_t *bug;
	switch_status_t status;
	switch_session_audio_t *pvt;
	switch_codec_implementation_t read_impl = { 0 };
	int existing = 0, c_read = 0, c_write = 0, flags = SMBF_NO_PAUSE;

	if (switch_channel_pre_answer(channel) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	switch_core_session_get_read_impl(session, &read_impl);


	if ((bug = switch_channel_get_private(channel, "__audio"))) {
		pvt = switch_core_media_bug_get_user_data(bug);
		existing = 1;
	} else {
		if (!(pvt = switch_core_session_alloc(session, sizeof(*pvt)))) {
			return SWITCH_STATUS_MEMERR;
		}

		pvt->session = session;
	}


	if (!strcasecmp(direction, "write")) {
		flags = SMBF_WRITE_REPLACE;
		c_write = 1;
	} else if (!strcasecmp(direction, "read")) {
		flags = SMBF_READ_REPLACE;
		c_read = 1;
	} else if (!strcasecmp(direction, "both")) {
		flags = SMBF_READ_REPLACE | SMBF_WRITE_REPLACE;
		c_read = c_write = 1;
	}


	if (!strcasecmp(cmd, "mute")) {
		if (c_read) {
			pvt->read_mute = level;
			pvt->read_level = 0;
		}
		if (c_write) {
			pvt->write_mute = level;
			pvt->write_level = 0;
		}
	} else if (!strcasecmp(cmd, "level")) {
		if (level < 5 && level > -5) {
			if (c_read) {
				pvt->read_level = level;
			}
			if (c_write) {
				pvt->write_level = level;
			}
		}
	}

	if (existing) {
		switch_core_media_bug_set_flag(bug, flags);
	} else {
		if ((status = switch_core_media_bug_add(session, "audio", cmd,
												session_audio_callback, pvt, 0, flags, &bug)) != SWITCH_STATUS_SUCCESS) {
			return status;
		}

		switch_channel_set_private(channel, "__audio", bug);
	}


	return SWITCH_STATUS_SUCCESS;
}


typedef struct {
	switch_core_session_t *session;
	teletone_dtmf_detect_state_t dtmf_detect;
} switch_inband_dtmf_t;

static switch_bool_t inband_dtmf_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	switch_inband_dtmf_t *pvt = (switch_inband_dtmf_t *) user_data;
	switch_frame_t *frame = NULL;
	switch_channel_t *channel = switch_core_session_get_channel(pvt->session);

	switch (type) {
	case SWITCH_ABC_TYPE_INIT:
		break;
	case SWITCH_ABC_TYPE_CLOSE:
		break;
	case SWITCH_ABC_TYPE_READ_REPLACE:
		if ((frame = switch_core_media_bug_get_read_replace_frame(bug))) {
			if (teletone_dtmf_detect(&pvt->dtmf_detect, frame->data, frame->samples) == TT_HIT_END) {
				switch_dtmf_t dtmf = {0};

				teletone_dtmf_get(&pvt->dtmf_detect, &dtmf.digit, &dtmf.duration);
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(switch_core_media_bug_get_session(bug)), SWITCH_LOG_DEBUG, "DTMF DETECTED: [%c][%d]\n",
								  dtmf.digit, dtmf.duration);
				dtmf.source = SWITCH_DTMF_INBAND_AUDIO;
				switch_channel_queue_dtmf(channel, &dtmf);
			}
			switch_core_media_bug_set_read_replace_frame(bug, frame);
		}
		break;
	case SWITCH_ABC_TYPE_WRITE:
	default:
		break;
	}

	return SWITCH_TRUE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_stop_inband_dtmf_session(switch_core_session_t *session)
{
	switch_media_bug_t *bug;
	switch_channel_t *channel = switch_core_session_get_channel(session);

	if ((bug = switch_channel_get_private(channel, "dtmf"))) {
		switch_channel_set_private(channel, "dtmf", NULL);
		switch_core_media_bug_remove(session, &bug);
		return SWITCH_STATUS_SUCCESS;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_inband_dtmf_session(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_media_bug_t *bug;
	switch_status_t status;
	switch_inband_dtmf_t *pvt;
	switch_codec_implementation_t read_impl = { 0 };

	switch_core_session_get_read_impl(session, &read_impl);

	if (!(pvt = switch_core_session_alloc(session, sizeof(*pvt)))) {
		return SWITCH_STATUS_MEMERR;
	}

	teletone_dtmf_detect_init(&pvt->dtmf_detect, read_impl.actual_samples_per_second);

	pvt->session = session;


	if (switch_channel_pre_answer(channel) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	if ((status = switch_core_media_bug_add(session, "inband_dtmf", NULL,
											inband_dtmf_callback, pvt, 0, SMBF_READ_REPLACE | SMBF_NO_PAUSE | SMBF_ONE_ONLY, &bug)) != SWITCH_STATUS_SUCCESS) {
		return status;
	}

	switch_channel_set_private(channel, "dtmf", bug);

	return SWITCH_STATUS_SUCCESS;
}

typedef struct {
	switch_core_session_t *session;
	teletone_generation_session_t ts;
	switch_queue_t *digit_queue;
	switch_buffer_t *audio_buffer;
	switch_mutex_t *mutex;
	int read;
	int ready;
	int skip;
} switch_inband_dtmf_generate_t;

static int teletone_dtmf_generate_handler(teletone_generation_session_t *ts, teletone_tone_map_t *map)
{
	switch_buffer_t *audio_buffer = ts->user_data;
	int wrote;

	if (!audio_buffer) {
		return -1;
	}

	wrote = teletone_mux_tones(ts, map);
	switch_buffer_write(audio_buffer, ts->buffer, wrote * 2);

	return 0;
}

static switch_status_t generate_on_dtmf(switch_core_session_t *session, const switch_dtmf_t *dtmf, switch_dtmf_direction_t direction)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_media_bug_t *bug = switch_channel_get_private(channel, "dtmf_generate");
	switch_status_t status = SWITCH_STATUS_SUCCESS;

	if (bug) {
		switch_inband_dtmf_generate_t *pvt = (switch_inband_dtmf_generate_t *) switch_core_media_bug_get_user_data(bug);

		if (pvt) {
			switch_mutex_lock(pvt->mutex);

			if (pvt->ready) {
				switch_dtmf_t *dt = NULL;
				switch_zmalloc(dt, sizeof(*dt));
				*dt = *dtmf;
				if (!switch_buffer_inuse(pvt->audio_buffer)) {
					pvt->skip = 10;
				}
				if (switch_queue_trypush(pvt->digit_queue, dt) == SWITCH_STATUS_SUCCESS) {
					switch_event_t *event;

					if (switch_event_create(&event, SWITCH_EVENT_DTMF) == SWITCH_STATUS_SUCCESS) {
						switch_channel_event_set_data(channel, event);
						switch_event_add_header(event, SWITCH_STACK_BOTTOM, "DTMF-Digit", "%c", dtmf->digit);
						switch_event_add_header(event, SWITCH_STACK_BOTTOM, "DTMF-Duration", "%u", dtmf->duration);
						switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "DTMF-Source", "APP");
						switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "DTMF-Conversion", "native:inband");
						if (switch_channel_test_flag(channel, CF_DIVERT_EVENTS)) {
							switch_core_session_queue_event(session, &event);
						} else {
							switch_event_fire(&event);
						}
					}

					dt = NULL;
					/*
					   SWITCH_STATUS_FALSE indicates pretend there never was a DTMF
					   since we will be generating it inband now.
					 */
					status = SWITCH_STATUS_FALSE;
				} else {
					free(dt);
				}
			}
			switch_mutex_unlock(pvt->mutex);
		}
	}

	return status;
}


static switch_bool_t inband_dtmf_generate_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	switch_inband_dtmf_generate_t *pvt = (switch_inband_dtmf_generate_t *) user_data;
	switch_frame_t *frame;
	switch_codec_implementation_t read_impl = { 0 };
	switch_core_session_get_read_impl(pvt->session, &read_impl);

	switch (type) {
	case SWITCH_ABC_TYPE_INIT:
		{
			switch_queue_create(&pvt->digit_queue, 100, switch_core_session_get_pool(pvt->session));
			switch_buffer_create_dynamic(&pvt->audio_buffer, 512, 1024, 0);
			teletone_init_session(&pvt->ts, 0, teletone_dtmf_generate_handler, pvt->audio_buffer);
			pvt->ts.rate = read_impl.actual_samples_per_second;
			pvt->ts.channels = 1;
			switch_mutex_init(&pvt->mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(pvt->session));
			if (pvt->read) {
				switch_core_event_hook_add_recv_dtmf(pvt->session, generate_on_dtmf);
			} else {
				switch_core_event_hook_add_send_dtmf(pvt->session, generate_on_dtmf);
			}
			switch_mutex_lock(pvt->mutex);
			pvt->ready = 1;
			switch_mutex_unlock(pvt->mutex);
		}
		break;
	case SWITCH_ABC_TYPE_CLOSE:
		{
			switch_mutex_lock(pvt->mutex);
			pvt->ready = 0;
			switch_core_event_hook_remove_recv_dtmf(pvt->session, generate_on_dtmf);
			switch_buffer_destroy(&pvt->audio_buffer);
			teletone_destroy_session(&pvt->ts);
			switch_mutex_unlock(pvt->mutex);
		}
		break;
	case SWITCH_ABC_TYPE_READ_REPLACE:
	case SWITCH_ABC_TYPE_WRITE_REPLACE:
		{
			switch_size_t bytes;
			void *pop;

			if (pvt->skip) {
				pvt->skip--;
				return SWITCH_TRUE;
			}


			switch_mutex_lock(pvt->mutex);

			if (!pvt->ready) {
				switch_mutex_unlock(pvt->mutex);
				return SWITCH_FALSE;
			}

			if (pvt->read) {
				frame = switch_core_media_bug_get_read_replace_frame(bug);
			} else {
				frame = switch_core_media_bug_get_write_replace_frame(bug);
			}

			if (!switch_buffer_inuse(pvt->audio_buffer)) {
				if (switch_queue_trypop(pvt->digit_queue, &pop) == SWITCH_STATUS_SUCCESS) {
					switch_dtmf_t *dtmf = (switch_dtmf_t *) pop;


					if (dtmf->source != SWITCH_DTMF_INBAND_AUDIO) {
						char buf[2] = "";
						int duration = dtmf->duration;

						buf[0] = dtmf->digit;
						if (duration > (int)switch_core_max_dtmf_duration(0)) {
							duration = switch_core_default_dtmf_duration(0);
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(switch_core_media_bug_get_session(bug)),
										  SWITCH_LOG_WARNING, "%s Truncating DTMF duration %d ms to %d ms\n",
											  switch_channel_get_name(switch_core_session_get_channel(pvt->session)), dtmf->duration / 8, duration);
						}


						pvt->ts.duration = duration;
						teletone_run(&pvt->ts, buf);
					}
					free(pop);
				}
			}

			if (switch_buffer_inuse(pvt->audio_buffer) && (bytes = switch_buffer_read(pvt->audio_buffer, frame->data, frame->datalen))) {
				if (bytes < frame->datalen) {
					switch_byte_t *dp = frame->data;
					memset(dp + bytes, 0, frame->datalen - bytes);
				}
			}

			if (pvt->read) {
				switch_core_media_bug_set_read_replace_frame(bug, frame);
			} else {
				switch_core_media_bug_set_write_replace_frame(bug, frame);
			}

			switch_mutex_unlock(pvt->mutex);
		}
		break;
	default:
		break;
	}

	return SWITCH_TRUE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_stop_inband_dtmf_generate_session(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_media_bug_t *bug = switch_channel_get_private(channel, "dtmf_generate");

	if (bug) {
		switch_channel_set_private(channel, "dtmf_generate", NULL);
		switch_core_media_bug_remove(session, &bug);
		return SWITCH_STATUS_SUCCESS;
	}

	return SWITCH_STATUS_FALSE;

}

SWITCH_DECLARE(switch_status_t) switch_ivr_inband_dtmf_generate_session(switch_core_session_t *session, switch_bool_t read_stream)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_media_bug_t *bug;
	switch_status_t status;
	switch_inband_dtmf_generate_t *pvt;

	if ((status = switch_channel_pre_answer(channel)) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	if (!switch_channel_media_up(channel) || !switch_core_session_get_read_codec(session)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Can not install inband dtmf generate.  Media not enabled on channel\n");
		return status;
	}

	if (!(pvt = switch_core_session_alloc(session, sizeof(*pvt)))) {
		return SWITCH_STATUS_MEMERR;
	}

	pvt->session = session;
	pvt->read = !!read_stream;

	if ((status = switch_core_media_bug_add(session, "inband_dtmf_generate", NULL,
											inband_dtmf_generate_callback, pvt, 0,
											SMBF_NO_PAUSE | (pvt->read ? SMBF_READ_REPLACE : SMBF_WRITE_REPLACE) , &bug)) != SWITCH_STATUS_SUCCESS) {
		return status;
	}

	switch_channel_set_private(channel, "dtmf_generate", bug);

	return SWITCH_STATUS_SUCCESS;
}

#define MAX_TONES 16
typedef struct {
	teletone_multi_tone_t mt;
	char *app;
	char *data;
	char *key;
	teletone_tone_map_t map;
	int up;
	int total_hits;
	int hits;
	int sleep;
	int expires;
	int default_sleep;
	int default_expires;
	int once;
	switch_time_t start_time;
	switch_tone_detect_callback_t callback;
} switch_tone_detect_t;

typedef struct {
	switch_tone_detect_t list[MAX_TONES + 1];
	int index;
	switch_media_bug_t *bug;
	switch_core_session_t *session;
	int bug_running;
	int detect_fax;
} switch_tone_container_t;


static void tone_detect_set_total_time(switch_tone_container_t *cont, int index)
{
	char *total_time = switch_mprintf("%d", (int)(switch_micro_time_now() - cont->list[index].start_time) / 1000);

	switch_channel_set_variable_name_printf(switch_core_session_get_channel(cont->session), total_time, "tone_detect_%s_total_time",
											cont->list[index].key);
	switch_safe_free(total_time);
}

static switch_status_t tone_on_dtmf(switch_core_session_t *session, const switch_dtmf_t *dtmf, switch_dtmf_direction_t direction)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_tone_container_t *cont = switch_channel_get_private(channel, "_tone_detect_");
	int i;

	if (!cont || !cont->detect_fax || dtmf->digit != 'f') {
		return SWITCH_STATUS_SUCCESS;
	}

	i = cont->detect_fax;

	tone_detect_set_total_time(cont, i);
	if (cont->list[i].callback) {
		cont->list[i].callback(cont->session, cont->list[i].app, cont->list[i].data);
	} else {
		switch_channel_execute_on(switch_core_session_get_channel(cont->session), SWITCH_CHANNEL_EXECUTE_ON_TONE_DETECT_VARIABLE);
		switch_channel_api_on(switch_core_session_get_channel(cont->session), SWITCH_CHANNEL_API_ON_TONE_DETECT_VARIABLE);

		if (cont->list[i].app) {
			switch_core_session_execute_application_async(cont->session, cont->list[i].app, cont->list[i].data);
		}
	}

	return SWITCH_STATUS_SUCCESS;

}

static switch_bool_t tone_detect_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	switch_tone_container_t *cont = (switch_tone_container_t *) user_data;
	switch_frame_t *frame = NULL;
	int i = 0;
	switch_bool_t rval = SWITCH_TRUE;

	switch (type) {
	case SWITCH_ABC_TYPE_INIT:
		if (cont) {
			cont->bug_running = 1;
		}
		break;
	case SWITCH_ABC_TYPE_CLOSE:
		break;
	case SWITCH_ABC_TYPE_READ_REPLACE:
	case SWITCH_ABC_TYPE_WRITE_REPLACE:
		{

			if (type == SWITCH_ABC_TYPE_READ_REPLACE) {
				frame = switch_core_media_bug_get_read_replace_frame(bug);
			} else {
				frame = switch_core_media_bug_get_write_replace_frame(bug);
			}

			for (i = 0; i < cont->index; i++) {
				int skip = 0;

				if (cont->list[i].sleep) {
					cont->list[i].sleep--;
					if (cont->list[i].sleep) {
						skip = 1;
					}
				}

				if (cont->list[i].expires) {
					cont->list[i].expires--;
					if (!cont->list[i].expires) {
						cont->list[i].hits = 0;
						cont->list[i].sleep = 0;
						cont->list[i].expires = 0;
					}
				}

				if (!cont->list[i].up)
					skip = 1;

				if (skip)
					continue;

				if (teletone_multi_tone_detect(&cont->list[i].mt, frame->data, frame->samples)) {
					switch_event_t *event;
					cont->list[i].hits++;

					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(switch_core_media_bug_get_session(bug)), SWITCH_LOG_DEBUG, "TONE %s HIT %d/%d\n",
									  cont->list[i].key, cont->list[i].hits, cont->list[i].total_hits);
					cont->list[i].sleep = cont->list[i].default_sleep;
					cont->list[i].expires = cont->list[i].default_expires;

					if (cont->list[i].hits >= cont->list[i].total_hits) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(switch_core_media_bug_get_session(bug)), SWITCH_LOG_DEBUG, "TONE %s DETECTED\n",
										  cont->list[i].key);
						tone_detect_set_total_time(cont, i);
						cont->list[i].up = 0;

						if (cont->list[i].callback) {
							if ((rval = cont->list[i].callback(cont->session, cont->list[i].app, cont->list[i].data)) == SWITCH_TRUE) {
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(switch_core_media_bug_get_session(bug)), SWITCH_LOG_DEBUG, "Re-enabling %s\n",
												  cont->list[i].key);
								cont->list[i].up = 1;
								cont->list[i].hits = 0;
								cont->list[i].sleep = 0;
								cont->list[i].expires = 0;
							}
						} else {
							switch_channel_execute_on(switch_core_session_get_channel(cont->session), SWITCH_CHANNEL_EXECUTE_ON_TONE_DETECT_VARIABLE);
							if (cont->list[i].app) {
								switch_core_session_execute_application_async(cont->session, cont->list[i].app, cont->list[i].data);
							}
						}

						if (cont->list[i].once) {
							rval = SWITCH_FALSE;
						}

						if (switch_event_create(&event, SWITCH_EVENT_DETECTED_TONE) == SWITCH_STATUS_SUCCESS) {
							switch_event_t *dup;
							switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Detected-Tone", cont->list[i].key);

							if (switch_event_dup(&dup, event) == SWITCH_STATUS_SUCCESS) {
								switch_event_fire(&dup);
							}

							if (switch_core_session_queue_event(cont->session, &event) != SWITCH_STATUS_SUCCESS) {
								switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(switch_core_media_bug_get_session(bug)), SWITCH_LOG_ERROR,
												  "Event queue failed!\n");
								switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "delivery-failure", "true");
								switch_event_fire(&event);
							}
						}
					}
				}
			}
		}
		break;
	case SWITCH_ABC_TYPE_WRITE:
	default:
		break;
	}

	if (rval == SWITCH_FALSE) {
		cont->bug_running = 0;
	}

	return rval;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_stop_tone_detect_session(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_tone_container_t *cont = switch_channel_get_private(channel, "_tone_detect_");
	int i = 0;

	if (cont) {
		switch_channel_set_private(channel, "_tone_detect_", NULL);
		for (i = 0; i < cont->index; i++) {
			cont->list[i].up = 0;
		}
		switch_core_media_bug_remove(session, &cont->bug);
		if (cont->detect_fax) {
			cont->detect_fax = 0;
		}
		return SWITCH_STATUS_SUCCESS;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_tone_detect_session(switch_core_session_t *session,
															   const char *key, const char *tone_spec,
															   const char *flags, time_t timeout,
															   int hits, const char *app, const char *data, switch_tone_detect_callback_t callback)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_status_t status;
	switch_tone_container_t *cont = switch_channel_get_private(channel, "_tone_detect_");
	char *p, *next;
	int i = 0, ok = 0, detect_fax = 0;
	switch_media_bug_flag_t bflags = 0;
	const char *var;
	switch_codec_implementation_t read_impl = { 0 };
	switch_core_session_get_read_impl(session, &read_impl);


	if (zstr(key)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "No Key Specified!\n");
		return SWITCH_STATUS_FALSE;
	}

	if (cont) {
		if (cont->index >= MAX_TONES) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Max Tones Reached!\n");
			return SWITCH_STATUS_FALSE;
		}

		for (i = 0; i < cont->index; i++) {
			if (!zstr(cont->list[i].key) && !strcasecmp(key, cont->list[i].key)) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Re-enabling %s\n", key);
				cont->list[i].up = 1;
				cont->list[i].hits = 0;
				cont->list[i].sleep = 0;
				cont->list[i].expires = 0;
				return SWITCH_STATUS_SUCCESS;
			}
		}
	}

	if (zstr(tone_spec)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "No Spec Specified!\n");
		return SWITCH_STATUS_FALSE;
	}

	if (!cont && !(cont = switch_core_session_alloc(session, sizeof(*cont)))) {
		return SWITCH_STATUS_MEMERR;
	}

	if ((var = switch_channel_get_variable(channel, "tone_detect_hits"))) {
		int tmp = atoi(var);
		if (tmp > 0) {
			hits = tmp;
		}
	}

	if (!hits) hits = 1;

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Adding tone spec %s index %d hits %d\n", tone_spec, cont->index, hits);

	i = 0;
	p = (char *) tone_spec;

	do {
		teletone_process_t this;
		next = strchr(p, ',');
		while (*p == ' ')
			p++;
		if ((this = (teletone_process_t) atof(p))) {
			ok++;
			cont->list[cont->index].map.freqs[i++] = this;
		}
		if (!strncasecmp(p, "1100", 4)) {
			detect_fax = cont->index;
		}

		if (next) {
			p = next + 1;
		}
	} while (next);
	cont->list[cont->index].map.freqs[i++] = 0;

	if (!ok) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Invalid tone spec!\n");
		return SWITCH_STATUS_FALSE;
	}

	cont->detect_fax = detect_fax;

	cont->list[cont->index].key = switch_core_session_strdup(session, key);

	if (app) {
		cont->list[cont->index].app = switch_core_session_strdup(session, app);
	}

	if (data) {
		cont->list[cont->index].data = switch_core_session_strdup(session, data);
	}

	cont->list[cont->index].callback = callback;
	cont->list[cont->index].hits = 0;
	cont->list[cont->index].total_hits = hits;
	cont->list[cont->index].start_time = switch_micro_time_now();

	cont->list[cont->index].up = 1;
	memset(&cont->list[cont->index].mt, 0, sizeof(cont->list[cont->index].mt));
	cont->list[cont->index].mt.sample_rate = read_impl.actual_samples_per_second;
	teletone_multi_tone_init(&cont->list[cont->index].mt, &cont->list[cont->index].map);
	cont->session = session;

	if (switch_channel_pre_answer(channel) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	cont->list[cont->index].default_sleep = 25;
	cont->list[cont->index].default_expires = 250;

	if ((var = switch_channel_get_variable(channel, "tone_detect_sleep"))) {
		int tmp = atoi(var);
		if (tmp > 0) {
			cont->list[cont->index].default_sleep = tmp;
		}
	}

	if ((var = switch_channel_get_variable(channel, "tone_detect_expires"))) {
		int tmp = atoi(var);
		if (tmp > 0) {
			cont->list[cont->index].default_expires = tmp;
		}
	}


	if (zstr(flags)) {
		bflags = SMBF_READ_REPLACE;
	} else {
		if (strchr(flags, 'o')) {
			cont->list[cont->index].once = 1;
		}

		if (strchr(flags, 'r')) {
			bflags |= SMBF_READ_REPLACE;
		} else if (strchr(flags, 'w')) {
			bflags |= SMBF_WRITE_REPLACE;
		}
	}

	bflags |= SMBF_NO_PAUSE;

	if (cont->bug_running) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "%s bug already running\n", switch_channel_get_name(channel));
	} else {
		cont->bug_running = 1;
		if (cont->detect_fax) {
			switch_core_event_hook_add_send_dtmf(session, tone_on_dtmf);
			switch_core_event_hook_add_recv_dtmf(session, tone_on_dtmf);
		}

		if ((status = switch_core_media_bug_add(session, "tone_detect", key,
												tone_detect_callback, cont, timeout, bflags, &cont->bug)) != SWITCH_STATUS_SUCCESS) {
			cont->bug_running = 0;
			return status;
		}
		switch_channel_set_private(channel, "_tone_detect_", cont);
	}

	cont->index++;

	return SWITCH_STATUS_SUCCESS;
}


typedef struct {
	const char *app;
	uint32_t flags;
	switch_bind_flag_t bind_flags;
} dtmf_meta_app_t;

typedef struct {
	dtmf_meta_app_t map[14];
	time_t last_digit;
	switch_bool_t meta_on;
	char meta;
	int up;
} dtmf_meta_settings_t;

typedef struct {
	dtmf_meta_settings_t sr[3];
} dtmf_meta_data_t;

#define SWITCH_META_VAR_KEY "__dtmf_meta"
#define SWITCH_BLOCK_DTMF_KEY "__dtmf_block"

typedef struct {
	switch_core_session_t *session;
	const char *app;
	int flags;
} bch_t;

static void *SWITCH_THREAD_FUNC bcast_thread(switch_thread_t *thread, void *obj)
{
	bch_t *bch = (bch_t *) obj;

	if (!bch->session) {
		return NULL;
	}

	if (switch_core_session_read_lock(bch->session) == SWITCH_STATUS_SUCCESS) {
		switch_ivr_broadcast(switch_core_session_get_uuid(bch->session), bch->app, bch->flags);
		switch_core_session_rwunlock(bch->session);
	}

	return NULL;

}
SWITCH_DECLARE(void) switch_ivr_broadcast_in_thread(switch_core_session_t *session, const char *app, int flags)
{
	switch_thread_t *thread;
	switch_threadattr_t *thd_attr = NULL;
	switch_memory_pool_t *pool;
	bch_t *bch;

	switch_assert(session);

	pool = switch_core_session_get_pool(session);

	bch = switch_core_session_alloc(session, sizeof(*bch));
	bch->session = session;
	bch->app = app;
	bch->flags = flags;


	switch_threadattr_create(&thd_attr, pool);
	switch_threadattr_detach_set(thd_attr, 1);
	switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);
	switch_thread_create(&thread, thd_attr, bcast_thread, bch, pool);
}

static switch_status_t meta_on_dtmf(switch_core_session_t *session, const switch_dtmf_t *dtmf, switch_dtmf_direction_t direction)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	dtmf_meta_data_t *md = switch_channel_get_private(channel, SWITCH_META_VAR_KEY);
	time_t now = switch_epoch_time_now(NULL);
	char digit[2] = "";
	int dval;

	if (!md || switch_channel_test_flag(channel, CF_INNER_BRIDGE)) {
		return SWITCH_STATUS_SUCCESS;
	}

	if (direction == SWITCH_DTMF_RECV && !md->sr[SWITCH_DTMF_RECV].up) {
		return SWITCH_STATUS_SUCCESS;
	}

	if (direction == SWITCH_DTMF_SEND && !md->sr[SWITCH_DTMF_SEND].up) {
		return SWITCH_STATUS_SUCCESS;
	}

	if (md->sr[direction].meta_on && now - md->sr[direction].last_digit > 5) {
		md->sr[direction].meta_on = SWITCH_FALSE;
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "%s Meta digit timeout parsing %c\n", switch_channel_get_name(channel),
						  dtmf->digit);
		return SWITCH_STATUS_SUCCESS;
	}

	md->sr[direction].last_digit = now;

	if (dtmf->digit == md->sr[direction].meta) {
		if (md->sr[direction].meta_on) {
			md->sr[direction].meta_on = SWITCH_FALSE;
			return SWITCH_STATUS_SUCCESS;
		} else {
			md->sr[direction].meta_on = SWITCH_TRUE;
			return SWITCH_STATUS_FALSE;
		}
	}

	if (md->sr[direction].meta_on) {
		if (is_dtmf(dtmf->digit)) {
			int ok = 0;
			*digit = dtmf->digit;
			dval = switch_dtmftoi(digit);

			if (direction == SWITCH_DTMF_RECV && (md->sr[direction].map[dval].bind_flags & SBF_DIAL_ALEG)) {
				ok = 1;
			} else if (direction == SWITCH_DTMF_SEND && (md->sr[direction].map[dval].bind_flags & SBF_DIAL_BLEG)) {
				ok = 1;
			}

			if (ok && md->sr[direction].map[dval].app) {
				uint32_t flags = md->sr[direction].map[dval].flags;

				if ((md->sr[direction].map[dval].bind_flags & SBF_EXEC_OPPOSITE)) {
					if (direction == SWITCH_DTMF_SEND) {
						flags |= SMF_ECHO_ALEG;
					} else {
						flags |= SMF_ECHO_BLEG;
					}
				} else if ((md->sr[direction].map[dval].bind_flags & SBF_EXEC_SAME)) {
					if (direction == SWITCH_DTMF_SEND) {
						flags |= SMF_ECHO_BLEG;
					} else {
						flags |= SMF_ECHO_ALEG;
					}
				} else if ((md->sr[direction].map[dval].bind_flags & SBF_EXEC_ALEG)) {
					flags |= SMF_ECHO_ALEG;
				} else if ((md->sr[direction].map[dval].bind_flags & SBF_EXEC_BLEG)) {
					flags |= SMF_ECHO_BLEG;
				} else {
					flags |= SMF_ECHO_ALEG;
				}

				if ((md->sr[direction].map[dval].bind_flags & SBF_EXEC_INLINE)) {
					flags |= SMF_EXEC_INLINE;
				}

				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "%s Processing meta digit '%c' [%s]\n",
								  switch_channel_get_name(channel), dtmf->digit, md->sr[direction].map[dval].app);

				if (switch_channel_test_flag(channel, CF_PROXY_MODE)) {
					switch_ivr_broadcast_in_thread(session, md->sr[direction].map[dval].app, flags | SMF_REBRIDGE);
				} else {
					switch_ivr_broadcast(switch_core_session_get_uuid(session), md->sr[direction].map[dval].app, flags);
				}

				if ((md->sr[direction].map[dval].bind_flags & SBF_ONCE)) {
					memset(&md->sr[direction].map[dval], 0, sizeof(md->sr[direction].map[dval]));
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "%s Unbinding meta digit '%c'\n",
									  switch_channel_get_name(channel), dtmf->digit);
				}

			} else {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "%s Ignoring meta digit '%c' not mapped\n",
								  switch_channel_get_name(channel), dtmf->digit);

			}
		}
		md->sr[direction].meta_on = SWITCH_FALSE;
		return SWITCH_STATUS_FALSE;
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_unbind_dtmf_meta_session(switch_core_session_t *session, uint32_t key)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);

	if (key) {
		dtmf_meta_data_t *md = switch_channel_get_private(channel, SWITCH_META_VAR_KEY);

		if (!md || key > 9) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Invalid key %u\n", key);
			return SWITCH_STATUS_FALSE;
		}

		memset(&md->sr[SWITCH_DTMF_RECV].map[key], 0, sizeof(md->sr[SWITCH_DTMF_RECV].map[key]));
		memset(&md->sr[SWITCH_DTMF_SEND].map[key], 0, sizeof(md->sr[SWITCH_DTMF_SEND].map[key]));
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO, "UnBound A-Leg: %d\n", key);

	} else {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO, "UnBound A-Leg: ALL\n");
		switch_channel_set_private(channel, SWITCH_META_VAR_KEY, NULL);
	}

	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t block_on_dtmf(switch_core_session_t *session, const switch_dtmf_t *dtmf, switch_dtmf_direction_t direction)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	uint8_t enabled = (uint8_t)(intptr_t)switch_channel_get_private(channel, SWITCH_BLOCK_DTMF_KEY);

	if (!enabled || switch_channel_test_flag(channel, CF_INNER_BRIDGE)) {
		return SWITCH_STATUS_SUCCESS;
	}

	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_unblock_dtmf_session(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	uint8_t enabled = (uint8_t)(intptr_t)switch_channel_get_private(channel, SWITCH_BLOCK_DTMF_KEY);

	if (enabled) {
		switch_channel_set_private(channel, SWITCH_BLOCK_DTMF_KEY, NULL);
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_block_dtmf_session(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	uint8_t enabled = (uint8_t)(intptr_t)switch_channel_get_private(channel, SWITCH_BLOCK_DTMF_KEY);

	if (!enabled) {
		switch_channel_set_private(channel, SWITCH_BLOCK_DTMF_KEY, (void *)(intptr_t)1);
		switch_core_event_hook_add_send_dtmf(session, block_on_dtmf);
		switch_core_event_hook_add_recv_dtmf(session, block_on_dtmf);
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_bind_dtmf_meta_session(switch_core_session_t *session, uint32_t key,
																  switch_bind_flag_t bind_flags, const char *app)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	dtmf_meta_data_t *md = switch_channel_get_private(channel, SWITCH_META_VAR_KEY);
	const char *meta_var = switch_channel_get_variable(channel, "bind_meta_key");
	char meta = '*';
	char str[2] = "";

	if (meta_var) {
		char t_meta = *meta_var;
		if (is_dtmf(t_meta)) {
			meta = t_meta;
		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "Invalid META KEY %c\n", t_meta);
		}
	}

	if (meta != '*' && meta != '#') {
		str[0] = meta;

		if (switch_dtmftoi(str) == (char)key) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Invalid key %u, same as META CHAR\n", key);
			return SWITCH_STATUS_FALSE;
		}
	}


	if (key > 13) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Invalid key %u\n", key);
		return SWITCH_STATUS_FALSE;
	}

	if (!md) {
		md = switch_core_session_alloc(session, sizeof(*md));
		switch_channel_set_private(channel, SWITCH_META_VAR_KEY, md);
		switch_core_event_hook_add_send_dtmf(session, meta_on_dtmf);
		switch_core_event_hook_add_recv_dtmf(session, meta_on_dtmf);
	}

	if (!zstr(app)) {
		if ((bind_flags & SBF_DIAL_ALEG)) {
			md->sr[SWITCH_DTMF_RECV].meta = meta;
			md->sr[SWITCH_DTMF_RECV].up = 1;
			md->sr[SWITCH_DTMF_RECV].map[key].app = switch_core_session_strdup(session, app);
			md->sr[SWITCH_DTMF_RECV].map[key].flags |= SMF_HOLD_BLEG;
			md->sr[SWITCH_DTMF_RECV].map[key].bind_flags = bind_flags;

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO, "Bound A-Leg: %c%c %s\n", meta, switch_itodtmf((char)key), app);
		}
		if ((bind_flags & SBF_DIAL_BLEG)) {
			md->sr[SWITCH_DTMF_SEND].meta = meta;
			md->sr[SWITCH_DTMF_SEND].up = 1;
			md->sr[SWITCH_DTMF_SEND].map[key].app = switch_core_session_strdup(session, app);
			md->sr[SWITCH_DTMF_SEND].map[key].flags |= SMF_HOLD_BLEG;
			md->sr[SWITCH_DTMF_SEND].map[key].bind_flags = bind_flags;
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO, "Bound B-Leg: %c%c %s\n", meta, switch_itodtmf((char)key), app);
		}

	} else {
		if ((bind_flags & SBF_DIAL_ALEG)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO, "UnBound A-Leg: %c%c\n", meta, switch_itodtmf((char)key));
			md->sr[SWITCH_DTMF_SEND].map[key].app = NULL;
		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO, "UnBound: B-Leg %c%d\n", meta, key);
			md->sr[SWITCH_DTMF_SEND].map[key].app = NULL;
		}
	}

	return SWITCH_STATUS_SUCCESS;
}

#define PLAY_AND_DETECT_DONE 1
#define PLAY_AND_DETECT_DONE_RECOGNIZING 2
typedef struct {
	int done;
	char *result;
	switch_input_args_t *original_args;
} play_and_detect_speech_state_t;

static void deliver_asr_event(switch_core_session_t *session, switch_event_t *event, switch_input_args_t *args)
{
	if (args && args->input_callback) {
		args->input_callback(session, (void *)event, SWITCH_INPUT_TYPE_EVENT, args->buf, args->buflen);
	}
}

static switch_status_t play_and_detect_input_callback(switch_core_session_t *session, void *input, switch_input_type_t input_type, void *data, unsigned int len)
{
	play_and_detect_speech_state_t *state = (play_and_detect_speech_state_t *)data;
	if (!state->done) {
		switch_channel_t *channel = switch_core_session_get_channel(session);
		if (input_type == SWITCH_INPUT_TYPE_EVENT) {
			switch_event_t *event;
			event = (switch_event_t *)input;
			if (event->event_id == SWITCH_EVENT_DETECTED_SPEECH) {
				const char *speech_type = switch_event_get_header(event, "Speech-Type");

				if (!zstr(speech_type)) {
					deliver_asr_event(session, event, state->original_args);

					if (!strcasecmp(speech_type, "detected-speech")) {
						const char *result;
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO, "(%s) DETECTED SPEECH\n", switch_channel_get_name(channel));
						result = switch_event_get_body(event);
						if (!zstr(result)) {
							state->result = switch_core_session_strdup(session, result);
						} else {
							state->result = "";
						}
						state->original_args = NULL;
						state->done = PLAY_AND_DETECT_DONE_RECOGNIZING;
						return SWITCH_STATUS_BREAK;
					} else if (!strcasecmp(speech_type, "detected-partial-speech")) {
						// ok
					} else if (!strcasecmp(speech_type, "begin-speaking")) {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO, "(%s) START OF SPEECH\n", switch_channel_get_name(channel));
						return SWITCH_STATUS_BREAK;
					} else if (!strcasecmp("closed", speech_type)) {
						state->done = PLAY_AND_DETECT_DONE_RECOGNIZING;
						state->result = "";
						return SWITCH_STATUS_BREAK;
					} else {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "unhandled speech type %s\n", speech_type);
					}
				}
			}
		} else if (input_type == SWITCH_INPUT_TYPE_DTMF) {
			switch_dtmf_t *dtmf = (switch_dtmf_t *) input;
			const char *terminators = switch_channel_get_variable(channel, SWITCH_PLAYBACK_TERMINATORS_VARIABLE);
			if (terminators) {
				if (!strcasecmp(terminators, "any")) {
					terminators = "1234567890*#";
				} else if (!strcasecmp(terminators, "none")) {
					terminators = NULL;
				}
			}
			if (terminators && strchr(terminators, dtmf->digit)) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "(%s) ACCEPT TERMINATOR %c\n", switch_channel_get_name(channel), dtmf->digit);
				switch_channel_set_variable_printf(channel, SWITCH_PLAYBACK_TERMINATOR_USED, "%c", dtmf->digit);
				state->result = switch_core_session_sprintf(session, "DIGIT: %c", dtmf->digit);
				state->done = PLAY_AND_DETECT_DONE;
				return SWITCH_STATUS_BREAK;
			} else {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "(%s) IGNORE NON-TERMINATOR DIGIT %c\n", switch_channel_get_name(channel), dtmf->digit);
			}
		}
	}
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_play_and_detect_speech(switch_core_session_t *session,
																  const char *file,
																  const char *mod_name,
																  const char *grammar,
																  char **result,
																  uint32_t input_timeout,
																  switch_input_args_t *args)
{
	switch_status_t status = SWITCH_STATUS_FALSE;
	int recognizing = 0;
	switch_input_args_t myargs = { 0 };
	play_and_detect_speech_state_t state = { 0, "", NULL };
	switch_channel_t *channel = switch_core_session_get_channel(session);

	arg_recursion_check_start(args);

	if (result == NULL) {
		goto done;
	}

	if (!input_timeout) input_timeout = 5000;

	/* start speech detection */
	if ((status = switch_ivr_detect_speech(session, mod_name, grammar, "", NULL, NULL)) != SWITCH_STATUS_SUCCESS) {
		/* map SWITCH_STATUS_FALSE to SWITCH_STATUS_GENERR to indicate grammar load failed
		SWITCH_STATUS_NOT_INITALIZED will be passed back to indicate ASR resource problem */
		if (status == SWITCH_STATUS_FALSE) {
			status = SWITCH_STATUS_GENERR;
		}
		goto done;
	}
	recognizing = 1;

	/* play the prompt, looking for detection result */

	if (args) {
		state.original_args = args;
		myargs.dmachine = args->dmachine;
		myargs.read_frame_callback = args->read_frame_callback;
		myargs.user_data = args->user_data;
	}

	myargs.input_callback = play_and_detect_input_callback;
	myargs.buf = &state;
	myargs.buflen = sizeof(state);

	status = switch_ivr_play_file(session, NULL, file, &myargs);

	if (args && args->dmachine && switch_ivr_dmachine_last_ping(args->dmachine) != SWITCH_STATUS_SUCCESS) {
		state.done |= PLAY_AND_DETECT_DONE;
		goto done;
	}

	if (status != SWITCH_STATUS_BREAK && status != SWITCH_STATUS_SUCCESS) {
		status = SWITCH_STATUS_FALSE;
		goto done;
	}

	/* wait for result if not done */
	if (!state.done) {
		switch_ivr_detect_speech_start_input_timers(session);
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO, "(%s) WAITING FOR RESULT\n", switch_channel_get_name(channel));
		while (!state.done && switch_channel_ready(channel)) {
			status = switch_ivr_sleep(session, input_timeout, SWITCH_FALSE, &myargs);

			if (args && args->dmachine && switch_ivr_dmachine_last_ping(args->dmachine) != SWITCH_STATUS_SUCCESS) {
				state.done |= PLAY_AND_DETECT_DONE;
				goto done;
			}

			if (status != SWITCH_STATUS_BREAK && status != SWITCH_STATUS_SUCCESS) {
				status = SWITCH_STATUS_FALSE;
				goto done;
			}
		}
	}

done:
	if (recognizing && !(state.done & PLAY_AND_DETECT_DONE_RECOGNIZING)) {
		switch_ivr_pause_detect_speech(session);
	}
	if (recognizing && switch_channel_var_true(channel, "play_and_detect_speech_close_asr")) {
		switch_ivr_stop_detect_speech(session);
	}

	if (state.done) {
		status = SWITCH_STATUS_SUCCESS;
	}
	if (result) {
		*result = state.result;
	}

	arg_recursion_check_stop(args);

	return status;
}

/* Only ever waits out a module callback already in flight, so this is far past
 * any healthy case; it is kept short because the hangup path runs CLOSE with
 * session->bug_rwlock held for write. */
#define SPEECH_THREAD_STOP_TIMEOUT_MS 2000

struct speech_thread_handle {
	switch_core_session_t *session;
	switch_asr_handle_t *ah;
	switch_media_bug_t *bug;
	switch_mutex_t *mutex;
	switch_thread_cond_t *cond;
	switch_memory_pool_t *pool;
	switch_thread_t *thread;
	int ready;
	int closing;
};

/* Wake speech_thread and wait until it can no longer be inside the ASR module.
 *
 * Taking the mutex is the whole test. speech_thread holds it for its entire run
 * and gives it up only inside switch_thread_cond_wait() and once on the way
 * out, so a successful trylock means the thread is parked in the cond wait and
 * takes the signal, has not locked yet -- and then its own lock orders it after
 * the closing store -- or has already left. Any of those means it is not inside
 * a module callback. Failing to take it is the wedged case, and that is all the
 * retry is for. No separate predicate is read here: an unsynchronised flag
 * would be a data race, and a synchronised one would say nothing the lock does
 * not already say.
 */
static int speech_thread_wait_stop(struct speech_thread_handle *sth, switch_time_t expires)
{
	while (switch_micro_time_now() < expires) {
		if (switch_mutex_trylock(sth->mutex) == SWITCH_STATUS_SUCCESS) {
			switch_thread_cond_signal(sth->cond);
			switch_mutex_unlock(sth->mutex);
			return 1;
		}
		switch_yield(1000);
	}

	return 0;
}

static void *SWITCH_THREAD_FUNC speech_thread(switch_thread_t *thread, void *obj)
{
	struct speech_thread_handle *sth = (struct speech_thread_handle *) obj;
	switch_channel_t *channel = switch_core_session_get_channel(sth->session);
	switch_asr_flag_t flags = SWITCH_ASR_FLAG_NONE;
	switch_status_t status;
	switch_event_t *event;

	if (switch_core_session_read_lock(sth->session) != SWITCH_STATUS_SUCCESS) {
		sth->ready = 0;
		return NULL;
	}

	switch_mutex_lock(sth->mutex);

	sth->ready = 1;

	while (switch_channel_up_nosig(channel) && !sth->closing && !switch_test_flag(sth->ah, SWITCH_ASR_FLAG_CLOSED)) {
		char *xmlstr = NULL;
		switch_event_t *headers = NULL;

		switch_thread_cond_wait(sth->cond, sth->mutex);

		if (switch_channel_down_nosig(channel) || sth->closing || switch_test_flag(sth->ah, SWITCH_ASR_FLAG_CLOSED)) {
			break;
		}

		if (switch_core_asr_check_results(sth->ah, &flags) == SWITCH_STATUS_SUCCESS) {

			status = switch_core_asr_get_results(sth->ah, &xmlstr, &flags);

			if (status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_BREAK && status != SWITCH_STATUS_MORE_DATA) {
				goto done;
			} else {
				/* Try to fetch extra information for this result, the return value doesn't really matter here - it's just optional data. */
				switch_core_asr_get_result_headers(sth->ah, &headers, &flags);
			}

			if (status == SWITCH_STATUS_SUCCESS && switch_true(switch_channel_get_variable(channel, "asr_intercept_dtmf"))) {
				const char *p;

				if ((p = switch_stristr("<input>", xmlstr))) {
					p += 7;
				}

				while (p && *p) {
					char c;

					if (*p == '<') {
						break;
					}

					if (!strncasecmp(p, "pound", 5)) {
						c = '#';
						p += 5;
					} else if (!strncasecmp(p, "hash", 4)) {
						c = '#';
						p += 4;
					} else if (!strncasecmp(p, "star", 4)) {
						c = '*';
						p += 4;
					} else if (!strncasecmp(p, "asterisk", 8)) {
						c = '*';
						p += 8;
					} else {
						c = *p;
						p++;
					}

					if (is_dtmf(c)) {
						switch_dtmf_t dtmf = {0};
						dtmf.digit = c;
						dtmf.duration = switch_core_default_dtmf_duration(0);
						dtmf.source = SWITCH_DTMF_INBAND_AUDIO;
						switch_log_printf(SWITCH_CHANNEL_CHANNEL_LOG(channel), SWITCH_LOG_DEBUG, "Queue speech detected dtmf %c\n", c);
						switch_channel_queue_dtmf(channel, &dtmf);
					}

				}
				switch_ivr_resume_detect_speech(sth->session);
			}

			if (switch_event_create(&event, SWITCH_EVENT_DETECTED_SPEECH) == SWITCH_STATUS_SUCCESS) {
				if (status == SWITCH_STATUS_SUCCESS) {
					switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Speech-Type", "detected-speech");

					if (headers) {
						switch_event_merge(event, headers);
					}

					switch_event_add_body(event, "%s", xmlstr);
				} else if (status == SWITCH_STATUS_MORE_DATA) {
					switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Speech-Type", "detected-partial-speech");

					if (headers) {
						switch_event_merge(event, headers);
					}

					switch_event_add_body(event, "%s", xmlstr);
				} else {
					switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Speech-Type", "begin-speaking");
				}

				if (switch_test_flag(sth->ah, SWITCH_ASR_FLAG_FIRE_EVENTS)) {
					switch_event_t *dup;

					if (switch_event_dup(&dup, event) == SWITCH_STATUS_SUCCESS) {
						switch_channel_event_set_data(channel, dup);
						switch_event_fire(&dup);
					}

				} 
				
				if (switch_test_flag(sth->ah, SWITCH_ASR_FLAG_QUEUE_EVENTS) && switch_core_session_queue_event(sth->session, &event) != SWITCH_STATUS_SUCCESS) {
					switch_log_printf(SWITCH_CHANNEL_CHANNEL_LOG(channel), SWITCH_LOG_ERROR, "Event queue failed!\n");
					switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "delivery-failure", "true");
					switch_event_fire(&event);
				} else {
					switch_event_destroy(&event);
				}
			}

			switch_safe_free(xmlstr);

			if (headers) {
				switch_event_destroy(&headers);
			}
		}
	}
  done:

	if (switch_event_create(&event, SWITCH_EVENT_DETECTED_SPEECH) == SWITCH_STATUS_SUCCESS) {
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Speech-Type", "closed");
		if (switch_test_flag(sth->ah, SWITCH_ASR_FLAG_FIRE_EVENTS)) {
			switch_event_t *dup;

			if (switch_event_dup(&dup, event) == SWITCH_STATUS_SUCCESS) {
				switch_channel_event_set_data(channel, dup);
				switch_event_fire(&dup);
			}

		}

		if (switch_test_flag(sth->ah, SWITCH_ASR_FLAG_QUEUE_EVENTS) && switch_core_session_queue_event(sth->session, &event) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_CHANNEL_LOG(channel), SWITCH_LOG_ERROR, "Event queue failed!\n");
			switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "delivery-failure", "true");
			switch_event_fire(&event);
		} else {
			switch_event_destroy(&event);
		}
	}

	switch_mutex_unlock(sth->mutex);
	switch_core_session_rwunlock(sth->session);

	return NULL;
}

static switch_bool_t speech_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	struct speech_thread_handle *sth = (struct speech_thread_handle *) user_data;
	uint8_t data[SWITCH_RECOMMENDED_BUFFER_SIZE];
	switch_frame_t frame = { 0 };
	switch_asr_flag_t flags = SWITCH_ASR_FLAG_NONE;

	frame.data = data;
	frame.buflen = SWITCH_RECOMMENDED_BUFFER_SIZE;

	switch (type) {
	case SWITCH_ABC_TYPE_INIT:
		{
			switch_threadattr_t *thd_attr = NULL;

			switch_threadattr_create(&thd_attr, sth->pool);
			switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);

			if (switch_thread_create(&sth->thread, thd_attr, speech_thread, sth, sth->pool) != SWITCH_STATUS_SUCCESS) {
				/* Without the thread nothing ever consumes a result: the read
				 * callbacks keep feeding the module, but sth->ready stays 0 so
				 * the condition is never signalled. Fail the bug instead, so
				 * the caller gets an error rather than a silently deaf ASR. */
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(switch_core_media_bug_get_session(bug)), SWITCH_LOG_ERROR,
								  "Failed to start speech thread\n");
				return SWITCH_FALSE;
			}
		}
		break;
	case SWITCH_ABC_TYPE_CLOSE:
		{
			switch_status_t st;
			switch_core_session_t *session = switch_core_media_bug_get_session(bug);
			switch_channel_t *channel = switch_core_session_get_channel(session);
			int quiesced = 1;

			switch_channel_set_private(channel, SWITCH_SPEECH_KEY, NULL);
			switch_channel_set_private(channel, SWITCH_SPEECH_KEY "_tmp", NULL);
			switch_core_event_hook_remove_recv_dtmf(session, speech_on_dtmf);
			
			sth->closing = 1;

			if (sth->thread) {
				switch_time_t started = switch_micro_time_now();

				quiesced = speech_thread_wait_stop(sth, started + (SPEECH_THREAD_STOP_TIMEOUT_MS * 1000) / 2);

				if (!quiesced) {
					/* Ask the module to abandon the request. That is what
					 * releases a thread blocked inside it, and unlike the close
					 * below it frees nothing, so the handle stays valid for the
					 * thread still reading it. A module without asr_try_cancel
					 * simply does nothing here.
					 */
					switch_core_asr_try_cancel(sth->ah);
					quiesced = speech_thread_wait_stop(sth, started + SPEECH_THREAD_STOP_TIMEOUT_MS * 1000);
				}
			}

			if (!quiesced) {
				/* try_cancel did not release it either. Close first so the
				 * module returns, giving up the window this ordering exists to
				 * shut: liveness wins over the narrower race.
				 */
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING,
								  "Speech thread still in the ASR module after %d ms, closing handle first\n",
								  SPEECH_THREAD_STOP_TIMEOUT_MS);
				switch_core_asr_close(sth->ah, &flags);
			}

			if (sth->thread) {
				switch_thread_join(&st, sth->thread);
			}

			if (quiesced) {
				switch_core_asr_close(sth->ah, &flags);
			}
		}
		break;
	case SWITCH_ABC_TYPE_READ_REPLACE:
		if (sth->ah) {
			switch_frame_t *rframe = switch_core_media_bug_get_read_replace_frame(bug);
			if (rframe) {
				if (switch_core_asr_feed(sth->ah, rframe->data, rframe->datalen, &flags) != SWITCH_STATUS_SUCCESS) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(switch_core_media_bug_get_session(bug)), SWITCH_LOG_DEBUG, "Error Feeding Data\n");
					return SWITCH_FALSE;
				}
				if (switch_core_asr_check_results(sth->ah, &flags) == SWITCH_STATUS_SUCCESS) {
					if (sth->ready) {
						switch_mutex_lock(sth->mutex);
						switch_thread_cond_signal(sth->cond);
						switch_mutex_unlock(sth->mutex);
					}
				}
			}
		}
		break;
	case SWITCH_ABC_TYPE_READ:
		if (sth->ah) {
			if (switch_core_media_bug_read(bug, &frame, SWITCH_FALSE) != SWITCH_STATUS_FALSE) {
				if (switch_core_asr_feed(sth->ah, frame.data, frame.datalen, &flags) != SWITCH_STATUS_SUCCESS) {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(switch_core_media_bug_get_session(bug)), SWITCH_LOG_DEBUG, "Error Feeding Data\n");
					return SWITCH_FALSE;
				}
				if (switch_core_asr_check_results(sth->ah, &flags) == SWITCH_STATUS_SUCCESS) {
					if (sth->ready) {
						switch_mutex_lock(sth->mutex);
						switch_thread_cond_signal(sth->cond);
						switch_mutex_unlock(sth->mutex);
					}
				}
			}
		}
		break;
	case SWITCH_ABC_TYPE_WRITE:
	default:
		break;
	}

	return SWITCH_TRUE;
}

static switch_status_t speech_on_dtmf(switch_core_session_t *session, const switch_dtmf_t *dtmf, switch_dtmf_direction_t direction)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct speech_thread_handle *sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY);
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	switch_asr_flag_t flags = SWITCH_ASR_FLAG_NONE;

	if (sth) {
		if (switch_core_asr_feed_dtmf(sth->ah, dtmf, &flags) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error Feeding DTMF\n");
		}
	}

	return status;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_try_cancel_detect_speech(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct speech_thread_handle *sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY);
	switch_asr_handle_t *ah = sth ? sth->ah : switch_channel_get_private(channel, SWITCH_SPEECH_KEY "_tmp");

	if (ah) {
		switch_core_asr_try_cancel(ah);
		return SWITCH_STATUS_SUCCESS;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_stop_detect_speech(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct speech_thread_handle *sth;
	switch_asr_handle_t *ah;

	switch_assert(channel != NULL);
	if ((sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY))) {
		switch_channel_set_private(channel, SWITCH_SPEECH_KEY "_tmp", NULL);
		switch_channel_set_private(channel, SWITCH_SPEECH_KEY, NULL);
		switch_core_event_hook_remove_recv_dtmf(session, speech_on_dtmf);
		switch_core_media_bug_remove(session, &sth->bug);
		return SWITCH_STATUS_SUCCESS;
	} else if ((ah = switch_channel_get_private(channel, SWITCH_SPEECH_KEY "_tmp"))) {
		switch_channel_set_private(channel, SWITCH_SPEECH_KEY "_tmp", NULL);
		switch_core_asr_try_cancel(ah);
		return SWITCH_STATUS_SUCCESS;
	}

	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_pause_detect_speech(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct speech_thread_handle *sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY);

	if (sth) {
		switch_core_asr_pause(sth->ah);
		return SWITCH_STATUS_SUCCESS;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_resume_detect_speech(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct speech_thread_handle *sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY);

	if (sth) {
		switch_channel_audio_sync(channel);
		switch_core_asr_resume(sth->ah);
		return SWITCH_STATUS_SUCCESS;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_detect_speech_load_grammar(switch_core_session_t *session, const char *grammar, const char *name)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct speech_thread_handle *sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY);
	switch_status_t status;

	if (sth) {
		if ((status = switch_core_asr_load_grammar(sth->ah, grammar, name)) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Error loading Grammar\n");
			switch_ivr_stop_detect_speech(session);
		}
		return status;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_set_param_detect_speech(switch_core_session_t *session, const char *name, const char *val)
{
	struct speech_thread_handle *sth = switch_channel_get_private(switch_core_session_get_channel(session), SWITCH_SPEECH_KEY);
	switch_status_t status = SWITCH_STATUS_FALSE;

	if (sth && sth->ah && name && val) {
		switch_core_asr_text_param(sth->ah, (char *) name, val);
		status = SWITCH_STATUS_SUCCESS;
	}

	return status;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_detect_speech_start_input_timers(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct speech_thread_handle *sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY);

	if (sth) {
		switch_core_asr_start_input_timers(sth->ah);
		return SWITCH_STATUS_SUCCESS;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_detect_speech_unload_grammar(switch_core_session_t *session, const char *name)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct speech_thread_handle *sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY);
	switch_status_t status;

	if (sth) {
		if ((status = switch_core_asr_unload_grammar(sth->ah, name)) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Error unloading Grammar\n");
			switch_ivr_stop_detect_speech(session);
		}
		return status;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_detect_speech_enable_grammar(switch_core_session_t *session, const char *name)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct speech_thread_handle *sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY);
	switch_status_t status;

	if (sth) {
		if ((status = switch_core_asr_enable_grammar(sth->ah, name)) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Error enabling Grammar\n");
			switch_ivr_stop_detect_speech(session);
		}
		return status;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_detect_speech_disable_grammar(switch_core_session_t *session, const char *name)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct speech_thread_handle *sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY);
	switch_status_t status;

	if (sth) {
		if ((status = switch_core_asr_disable_grammar(sth->ah, name)) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Error disabling Grammar\n");
			switch_ivr_stop_detect_speech(session);
		}
		return status;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_detect_speech_disable_all_grammars(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	struct speech_thread_handle *sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY);
	switch_status_t status;

	if (sth) {
		if ((status = switch_core_asr_disable_all_grammars(sth->ah)) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Error disabling all Grammars\n");
			switch_ivr_stop_detect_speech(session);
		}
		return status;
	}
	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_detect_speech_init(switch_core_session_t *session, const char *mod_name,
															  const char *dest, switch_asr_handle_t *ah)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_status_t status;
	switch_asr_flag_t flags = SWITCH_ASR_FLAG_NONE;
	struct speech_thread_handle *sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY);
	switch_codec_implementation_t read_impl = { 0 };
	const char *p;
	char key[512] = "";
	int bug_flags = SMBF_NO_PAUSE;

	if (sth) {
		/* Already initialized */
		return SWITCH_STATUS_SUCCESS;
	}

	if (!ah) {
		if (!(ah = switch_core_session_alloc(session, sizeof(*ah)))) {
			return SWITCH_STATUS_MEMERR;
		}
	}

	switch_channel_set_private(channel, SWITCH_SPEECH_KEY "_tmp", ah);

	switch_core_session_get_read_impl(session, &read_impl);

	if ((status = switch_core_asr_open(ah,
									   mod_name,
									   "L16",
									   read_impl.actual_samples_per_second, dest, &flags,
									   switch_core_session_get_pool(session))) != SWITCH_STATUS_SUCCESS) {
		switch_channel_set_private(channel, SWITCH_SPEECH_KEY "_tmp", NULL);
		return status;
	}

	sth = switch_core_session_alloc(session, sizeof(*sth));
	sth->pool = switch_core_session_get_pool(session);
	sth->session = session;
	sth->ah = ah;

	/* Created here rather than in speech_thread() so they exist before the bug
	 * is added: every caller can then signal without testing for them.
	 */
	if (switch_thread_cond_create(&sth->cond, sth->pool) != SWITCH_STATUS_SUCCESS ||
		switch_mutex_init(&sth->mutex, SWITCH_MUTEX_NESTED, sth->pool) != SWITCH_STATUS_SUCCESS) {
		switch_channel_set_private(channel, SWITCH_SPEECH_KEY "_tmp", NULL);
		switch_core_asr_close(ah, &flags);
		return SWITCH_STATUS_MEMERR;
	}

	if ((p = switch_channel_get_variable(channel, "fire_asr_events")) && switch_true(p)) {
		switch_set_flag(ah, SWITCH_ASR_FLAG_FIRE_EVENTS);
	}

	if ((p = switch_channel_get_variable(channel, "queue_asr_events")) && switch_false(p)) {
		switch_clear_flag(ah, SWITCH_ASR_FLAG_QUEUE_EVENTS);
	} else {
		switch_set_flag(ah, SWITCH_ASR_FLAG_QUEUE_EVENTS);
	}

	if (switch_channel_var_true(channel, "asr_bug_top")) {
		bug_flags &= ~SMBF_LAST;
		bug_flags |= SMBF_FIRST;
	} else if (switch_channel_var_true(channel, "asr_bug_bottom")) {
		bug_flags &= ~SMBF_FIRST;
		bug_flags |= SMBF_LAST;
	}

	if (switch_channel_var_true(channel, "asr_bug_use_read_replace")) {
		bug_flags |= SMBF_READ_REPLACE;
	} else {
		bug_flags |= SMBF_READ_STREAM;
	}

	switch_snprintf(key, sizeof(key), "%s/%s/%s/%s", mod_name, NULL, NULL, dest);

	if ((status = switch_core_media_bug_add(session, "detect_speech", key,
											speech_callback, sth, 0, bug_flags, &sth->bug)) != SWITCH_STATUS_SUCCESS) {
		switch_channel_set_private(channel, SWITCH_SPEECH_KEY "_tmp", NULL);
		switch_core_asr_close(ah, &flags);
		return status;
	}

	/* Published before the hook is added, not after: switch_ivr_stop_detect_speech()
	 * only tears the media bug down when it finds this key, and takes a try_cancel-only
	 * path when it finds just the "_tmp" one.  Called below with the key unset, it would
	 * leave the bug attached and the handle open. */
	switch_channel_set_private(channel, SWITCH_SPEECH_KEY, sth);

	if ((status = switch_core_event_hook_add_recv_dtmf(session, speech_on_dtmf)) != SWITCH_STATUS_SUCCESS) {
		switch_ivr_stop_detect_speech(session);
		return status;
	}

	switch_channel_set_private(channel, SWITCH_SPEECH_KEY "_tmp", NULL);

	return SWITCH_STATUS_SUCCESS;
}

static void asr_set_json_text_params(switch_core_session_t *session, switch_asr_handle_t *ah)
{
	switch_event_header_t *hp;
	switch_event_t *event, *cevent;
	const char *variable_prefix = "asr_json_param_";
	switch_channel_t *channel = switch_core_session_get_channel(session);

	switch_core_get_variables(&event);
	switch_channel_get_variables(channel, &cevent);
	switch_event_merge(event, cevent);

	for (hp = event->headers; hp; hp = hp->next) {
		char *var = hp->name;
		char *val = hp->value;

		if (!strncasecmp(var, variable_prefix, strlen(variable_prefix)) && !zstr(val)) {
			char *json_var = var + strlen(variable_prefix);

			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "setting json param %s = %s\n", json_var, val);
			switch_core_asr_text_param(ah, json_var, val);
		}
	}

	switch_event_destroy(&event);
	switch_event_destroy(&cevent);
}

SWITCH_DECLARE(switch_status_t) switch_ivr_detect_speech(switch_core_session_t *session,
														 const char *mod_name,
														 const char *grammar, const char *name, const char *dest, switch_asr_handle_t *ah)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_status_t status;
	struct speech_thread_handle *sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY);
	const char *p;
	int resume = 0;
	switch_event_t *event = NULL;
	int fire_asr_result = ((p = switch_channel_get_variable(channel, "fire_asr_events")) && switch_true(p));
	int disable_queue_asr_result = ((p = switch_channel_get_variable(channel, "queue_asr_events")) && switch_false(p));


	if (!sth) {
		/* No speech thread handle available yet, init speech detection first. */
		if ((status = switch_ivr_detect_speech_init(session, mod_name, dest, ah)) != SWITCH_STATUS_SUCCESS) {
			if(status == SWITCH_STATUS_BREAK && switch_event_create(&event, SWITCH_EVENT_DETECTED_SPEECH) == SWITCH_STATUS_SUCCESS) {
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Speech-Type", "cancel");
				if (fire_asr_result) {
					switch_event_t *dup;
					if (switch_event_dup(&dup, event) == SWITCH_STATUS_SUCCESS) {
						switch_channel_event_set_data(channel, dup);
						switch_event_fire(&dup);
					}
				}

				if (!disable_queue_asr_result && switch_core_session_queue_event(session, &event) != SWITCH_STATUS_SUCCESS) {
					switch_log_printf(SWITCH_CHANNEL_CHANNEL_LOG(channel), SWITCH_LOG_ERROR, "Event queue failed!\n");
					switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "delivery-failure", "true");
					switch_event_fire(&event);
				}
			}
			return SWITCH_STATUS_NOT_INITALIZED;
		}

		/* Fetch the new speech thread handle */
		if (!(sth = switch_channel_get_private(channel, SWITCH_SPEECH_KEY))) {
			return SWITCH_STATUS_NOT_INITALIZED;
		}
	} else {
		resume = 1;
	}

	asr_set_json_text_params(session, sth->ah);

	if (switch_core_asr_load_grammar(sth->ah, grammar, name) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Error loading Grammar\n");
		switch_ivr_stop_detect_speech(session);
		return SWITCH_STATUS_FALSE;
	}

	if (resume) {
		switch_ivr_resume_detect_speech(session);
	}

	if (fire_asr_result) {
		switch_set_flag(sth->ah, SWITCH_ASR_FLAG_FIRE_EVENTS);
	}

	if (disable_queue_asr_result) {
		switch_clear_flag(sth->ah, SWITCH_ASR_FLAG_QUEUE_EVENTS);
	} else {
		switch_set_flag(sth->ah, SWITCH_ASR_FLAG_QUEUE_EVENTS);
	}

	return SWITCH_STATUS_SUCCESS;
}

struct hangup_helper {
	char uuid_str[SWITCH_UUID_FORMATTED_LENGTH + 1];
	switch_bool_t bleg;
	switch_call_cause_t cause;
};

SWITCH_STANDARD_SCHED_FUNC(sch_hangup_callback)
{
	struct hangup_helper *helper;
	switch_core_session_t *session, *other_session;

	switch_assert(task);

	helper = (struct hangup_helper *) task->cmd_arg;

	if ((session = switch_core_session_locate(helper->uuid_str))) {
		switch_channel_t *channel = switch_core_session_get_channel(session);

		if (helper->bleg) {
			if (SWITCH_STATUS_SUCCESS == switch_core_session_get_partner(session, &other_session)) {
				switch_channel_t *other_channel = switch_core_session_get_channel(other_session);
				switch_channel_hangup(other_channel, helper->cause);
				switch_core_session_rwunlock(other_session);
			} else {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "No channel to hangup\n");
			}
		} else {
			switch_channel_hangup(channel, helper->cause);
		}

		switch_core_session_rwunlock(session);
	}
}

SWITCH_DECLARE(uint32_t) switch_ivr_schedule_hangup(time_t runtime, const char *uuid, switch_call_cause_t cause, switch_bool_t bleg)
{
	struct hangup_helper *helper;
	size_t len = sizeof(*helper);

	switch_zmalloc(helper, len);

	switch_copy_string(helper->uuid_str, uuid, sizeof(helper->uuid_str));
	helper->cause = cause;
	helper->bleg = bleg;

	return switch_scheduler_add_task(runtime, sch_hangup_callback, (char *) __SWITCH_FUNC__, uuid, 0, helper, SSHF_FREE_ARG);
}

struct transfer_helper {
	char uuid_str[SWITCH_UUID_FORMATTED_LENGTH + 1];
	char *extension;
	char *dialplan;
	char *context;
};

SWITCH_STANDARD_SCHED_FUNC(sch_transfer_callback)
{
	struct transfer_helper *helper;
	switch_core_session_t *session;

	switch_assert(task);

	helper = (struct transfer_helper *) task->cmd_arg;

	if ((session = switch_core_session_locate(helper->uuid_str))) {
		switch_ivr_session_transfer(session, helper->extension, helper->dialplan, helper->context);
		switch_core_session_rwunlock(session);
	}

}

SWITCH_DECLARE(uint32_t) switch_ivr_schedule_transfer(time_t runtime, const char *uuid, char *extension, char *dialplan, char *context)
{
	struct transfer_helper *helper;
	size_t len = sizeof(*helper);
	char *cur = NULL;

	if (extension) {
		len += strlen(extension) + 1;
	}

	if (dialplan) {
		len += strlen(dialplan) + 1;
	}

	if (context) {
		len += strlen(context) + 1;
	}

	switch_zmalloc(cur, len);
	helper = (struct transfer_helper *) cur;

	switch_copy_string(helper->uuid_str, uuid, sizeof(helper->uuid_str));

	cur += sizeof(*helper);

	if (extension) {
		switch_copy_string(cur, extension, strlen(extension) + 1);
		helper->extension = cur;
		cur += strlen(helper->extension) + 1;
	}

	if (dialplan) {
		switch_copy_string(cur, dialplan, strlen(dialplan) + 1);
		helper->dialplan = cur;
		cur += strlen(helper->dialplan) + 1;
	}

	if (context) {
		switch_copy_string(cur, context, strlen(context) + 1);
		helper->context = cur;
	}

	return switch_scheduler_add_task(runtime, sch_transfer_callback, (char *) __SWITCH_FUNC__, uuid, 0, helper, SSHF_FREE_ARG);
}

struct hold_helper {
	char uuid_str[SWITCH_UUID_FORMATTED_LENGTH + 1];
};

SWITCH_STANDARD_SCHED_FUNC(sch_hold_callback)
{
	struct hold_helper *helper;
	switch_assert(task);
	helper = (struct hold_helper *) task->cmd_arg;
	switch_ivr_hold_uuid(helper->uuid_str, 0, 1);
}

SWITCH_STANDARD_SCHED_FUNC(sch_unhold_callback)
{
	struct hold_helper *helper;
	switch_assert(task);
	helper = (struct hold_helper *) task->cmd_arg;
	switch_ivr_unhold_uuid(helper->uuid_str);
}

SWITCH_DECLARE(uint32_t) switch_ivr_schedule_hold(time_t runtime, const char *uuid)
{
	struct hold_helper *helper;
	size_t len = sizeof(*helper);
	char *cur = NULL;
	switch_zmalloc(cur, len);
	helper = (struct hold_helper *) cur;

	cur += sizeof(*helper);
	switch_copy_string(helper->uuid_str, uuid, sizeof(helper->uuid_str));

	return switch_scheduler_add_task(runtime, sch_hold_callback, (char *) __SWITCH_FUNC__, uuid, 0, helper, SSHF_FREE_ARG);
}

SWITCH_DECLARE(uint32_t) switch_ivr_schedule_unhold(time_t runtime, const char *uuid)
{
	struct hold_helper *helper;
	size_t len = sizeof(*helper);
	char *cur = NULL;
	switch_zmalloc(cur, len);
	helper = (struct hold_helper *) cur;

	cur += sizeof(*helper);
	switch_copy_string(helper->uuid_str, uuid, sizeof(helper->uuid_str));
	return switch_scheduler_add_task(runtime, sch_unhold_callback, (char *) __SWITCH_FUNC__, uuid, 0, helper, SSHF_FREE_ARG);
}

struct broadcast_helper {
	char uuid_str[SWITCH_UUID_FORMATTED_LENGTH + 1];
	char *path;
	switch_media_flag_t flags;
};

SWITCH_STANDARD_SCHED_FUNC(sch_broadcast_callback)
{
	struct broadcast_helper *helper;
	switch_assert(task);

	helper = (struct broadcast_helper *) task->cmd_arg;
	switch_ivr_broadcast(helper->uuid_str, helper->path, helper->flags);
}

SWITCH_DECLARE(uint32_t) switch_ivr_schedule_broadcast(time_t runtime, const char *uuid, const char *path, switch_media_flag_t flags)
{
	struct broadcast_helper *helper;
	size_t len = sizeof(*helper) + strlen(path) + 1;
	char *cur = NULL;

	switch_zmalloc(cur, len);
	helper = (struct broadcast_helper *) cur;

	cur += sizeof(*helper);
	switch_copy_string(helper->uuid_str, uuid, sizeof(helper->uuid_str));
	helper->flags = flags;

	switch_copy_string(cur, path, len - sizeof(*helper));
	helper->path = cur;

	return switch_scheduler_add_task(runtime, sch_broadcast_callback, (char *) __SWITCH_FUNC__, uuid, 0, helper, SSHF_FREE_ARG);
}

SWITCH_DECLARE(switch_status_t) switch_ivr_broadcast(const char *uuid, const char *path, switch_media_flag_t flags)
{
	switch_channel_t *channel;
	switch_core_session_t *session;
	switch_event_t *event;
	switch_core_session_t *other_session = NULL;
	const char *other_uuid = NULL;
	char *app = "playback";
	char *cause = NULL;
	char *mypath;
	char *p;
	int app_flags = 0, nomedia = 0;

	switch_assert(path);

	if (!(session = switch_core_session_locate(uuid))) {
		return SWITCH_STATUS_FALSE;
	}

	channel = switch_core_session_get_channel(session);

	mypath = strdup(path);
	switch_assert(mypath);

	if ((p = strchr(mypath, ':')) && *(p + 1) == ':') {
		app = mypath;
		*p++ = '\0';
		*p++ = '\0';
		path = p;
	}

	if (switch_channel_test_flag(channel, CF_PROXY_MODE)) {
		nomedia = 1;
		switch_ivr_media(uuid, SMF_REBRIDGE);
	}

	if ((cause = strchr(app, '!'))) {
		*cause++ = '\0';
		if (!*cause) {
			cause = "normal_clearing";
		}
	}

	if ((flags & SMF_ECHO_BLEG) && (other_uuid = switch_channel_get_partner_uuid(channel))
		&& (other_session = switch_core_session_locate(other_uuid))) {
		if ((flags & SMF_EXEC_INLINE)) {
			switch_core_session_execute_application_get_flags(other_session, app, path, &app_flags);
			nomedia = 0;
		} else {
			switch_core_session_get_app_flags(app, &app_flags);
			if (switch_event_create(&event, SWITCH_EVENT_COMMAND) == SWITCH_STATUS_SUCCESS) {
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "call-command", "execute");
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "execute-app-name", app);
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "execute-app-arg", path);
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, (flags & SMF_PRIORITY) ? "event-lock-pri" : "event-lock", "true");

				switch_event_add_header(event, SWITCH_STACK_BOTTOM, "lead-frames", "%d", 5);

				if ((flags & SMF_LOOP)) {
					switch_event_add_header(event, SWITCH_STACK_BOTTOM, "loops", "%d", -1);
				}

				/* Don't hold bleg if the application doesn't require media. */
				if ((flags & SMF_HOLD_BLEG)) {
					if (!(app_flags & SAF_SUPPORT_NOMEDIA)) {
						switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "hold-bleg", "true");
					} else {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session),
							SWITCH_LOG_DEBUG, "Ignore hold-bleg for app broadcast that doesn't require media: %s\n", app);
					}
				}

				switch_core_session_queue_private_event(other_session, &event, (flags & SMF_PRIORITY));
			}
		}

		switch_core_session_rwunlock(other_session);
		other_session = NULL;
	}

	if ((app_flags & SAF_MEDIA_TAP)) {
		nomedia = 0;
	}

	if ((flags & SMF_ECHO_ALEG)) {
		if ((flags & SMF_EXEC_INLINE)) {
			switch_core_session_execute_application(session, app, path);
		} else {
			switch_core_session_get_app_flags(app, &app_flags);
			if (switch_event_create(&event, SWITCH_EVENT_COMMAND) == SWITCH_STATUS_SUCCESS) {
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "call-command", "execute");
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "execute-app-name", app);
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "execute-app-arg", path);
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, (flags & SMF_PRIORITY) ? "event-lock-pri" : "event-lock", "true");
				switch_event_add_header(event, SWITCH_STACK_BOTTOM, "lead-frames", "%d", 5);

				if ((flags & SMF_LOOP)) {
					switch_event_add_header(event, SWITCH_STACK_BOTTOM, "loops", "%d", -1);
				}

				/* Don't hold bleg if the application doesn't require media. */
				if ((flags & SMF_HOLD_BLEG)) {
					if (!(app_flags & SAF_SUPPORT_NOMEDIA)) {
						switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "hold-bleg", "true");
					} else {
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session),
							SWITCH_LOG_DEBUG, "Ignore hold-bleg for app broadcast that doesn't require media: %s\n", app);
					}
				}

				switch_core_session_queue_private_event(session, &event, (flags & SMF_PRIORITY));

				if (nomedia)
					switch_channel_set_flag(channel, CF_BROADCAST_DROP_MEDIA);
			}
		}
	}

	if (cause) {
		if (switch_event_create(&event, SWITCH_EVENT_COMMAND) == SWITCH_STATUS_SUCCESS) {
			switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "call-command", "execute");
			switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "execute-app-name", "hangup");
			switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "execute-app-arg", cause);
			switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, (flags & SMF_PRIORITY) ? "event-lock-pri" : "event-lock", "true");
			switch_core_session_queue_private_event(session, &event, (flags & SMF_PRIORITY));
		}
	}

	switch_core_session_rwunlock(session);
	switch_safe_free(mypath);

	return SWITCH_STATUS_SUCCESS;
}


typedef struct oht_s {
	switch_image_t *img;
	switch_img_position_t pos;
	uint8_t alpha;
} overly_helper_t;

static switch_bool_t video_write_overlay_callback(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
	overly_helper_t *oht = (overly_helper_t *) user_data;
	switch_core_session_t *session = switch_core_media_bug_get_session(bug);
	switch_channel_t *channel = switch_core_session_get_channel(session);

	switch (type) {
	case SWITCH_ABC_TYPE_INIT:
		{
		}
		break;
	case SWITCH_ABC_TYPE_CLOSE:
		{
			switch_img_free(&oht->img);
		}
		break;
	case SWITCH_ABC_TYPE_WRITE_VIDEO_PING:
		if (switch_channel_test_flag(channel, CF_VIDEO_DECODED_READ)) {
			switch_frame_t *frame = switch_core_media_bug_get_video_ping_frame(bug);
			int x = 0, y = 0;
			switch_image_t *oimg = NULL;

			if (frame->img && oht->img) {
				switch_img_copy(oht->img, &oimg);
				switch_img_fit(&oimg, frame->img->d_w, frame->img->d_h, SWITCH_FIT_SIZE);
				switch_img_find_position(oht->pos, frame->img->d_w, frame->img->d_h, oimg->d_w, oimg->d_h, &x, &y);
				switch_img_overlay(frame->img, oimg, x, y, oht->alpha);
				//switch_img_patch(frame->img, oimg, x, y);
				switch_img_free(&oimg);
			}
		}
		break;
	default:
		break;
	}

	return SWITCH_TRUE;
}


SWITCH_DECLARE(switch_status_t) switch_ivr_stop_video_write_overlay_session(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_media_bug_t *bug = switch_channel_get_private(channel, "_video_write_overlay_bug_");

	if (bug) {
		switch_channel_set_private(channel, "_video_write_overlay_bug_", NULL);
		switch_core_media_bug_remove(session, &bug);
		return SWITCH_STATUS_SUCCESS;
	}

	return SWITCH_STATUS_FALSE;
}

SWITCH_DECLARE(switch_status_t) switch_ivr_video_write_overlay_session(switch_core_session_t *session, const char *img_path,
																	   switch_img_position_t pos, uint8_t alpha)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_status_t status;
	switch_media_bug_flag_t bflags = SMBF_WRITE_VIDEO_PING;
	switch_media_bug_t *bug;
	overly_helper_t *oht;
	switch_image_t *img;

	bflags |= SMBF_NO_PAUSE;

	if (switch_channel_get_private(channel, "_video_write_overlay_bug_")) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Only one of this type of bug per channel\n");
		return SWITCH_STATUS_FALSE;
	}

	if (!(img = switch_img_read_png(img_path, SWITCH_IMG_FMT_ARGB))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error opening file: %s\n", img_path);
		return SWITCH_STATUS_FALSE;
	}

	oht = switch_core_session_alloc(session, sizeof(*oht));
	oht->img = img;
	oht->pos = pos;
	oht->alpha = alpha;

	if ((status = switch_core_media_bug_add(session, "video_write_overlay", NULL,
											video_write_overlay_callback, oht, 0, bflags, &bug)) != SWITCH_STATUS_SUCCESS) {

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error creating bug, file: %s\n", img_path);
		switch_img_free(&oht->img);
		return status;
	}

	switch_channel_set_private(channel, "_video_write_overlay_bug_", bug);

	return SWITCH_STATUS_SUCCESS;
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
