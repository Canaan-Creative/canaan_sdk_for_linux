// SPDX-License-Identifier: MIT
/*
 * Copyright (c) 2026, Pavlenex
 *
 * For the licensing terms, see the LICENSE file (MIT License).
 *
 * NO WARRANTY. The Software is provided "AS IS", without warranty of any kind, express or
 * implied, including but not limited to the warranties of merchantability, fitness for a
 * particular purpose and non-infringement. In no event shall the authors or copyright
 * holders be liable for any claim, damages or other liability arising from, out of or in
 * connection with the Software or the use or other dealings in the Software.
 */

#include "sv2.h"
#include "hex.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SV2_ACTIVE_JOB_STACKCAP 2048u

static Sv2FfiBytes ffi_str_clamped(const char *s)
{
    Sv2FfiBytes b = { .data = NULL, .len = 0 };
    if (!s || !*s)
        return b;
    size_t n = strlen(s);
    if (n > SV2_STR0_255_MAX)
        n = SV2_STR0_255_MAX;
    b.data = (const uint8_t *)s;
    b.len  = (uint32_t)n;
    return b;
}

static void copy_ffi_err(char *dst, size_t cap, Sv2FfiBytes b)
{
    if (!dst || cap == 0)
        return;
    size_t n = b.len < cap - 1 ? b.len : cap - 1;
    size_t o = 0;
    for (size_t i = 0; i < n && b.data; i++) {
        uint8_t ch = b.data[i];
        dst[o++]   = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '?';
    }
    dst[o] = '\0';
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void free_job(sv2_job *j)
{
    if (!j)
        return;
    free(j->coinb1);
    free(j->coinb2);
    for (size_t i = 0; i < j->n_merkle && i < SV2_MAX_MERKLE; i++)
        free(j->merkle[i]);
    memset(j, 0, sizeof *j);
}

static void fail_ev(sv2_client *c, sv2_event *ev, const char *msg)
{
    snprintf(c->err_msg, sizeof c->err_msg, "%s", msg);
    ev->type    = SV2_EV_ERROR;
    ev->err_msg = c->err_msg;
}

double sv2_target_le_to_be_and_diff(const uint8_t target_le[32], uint8_t target_be[32])
{
    static const uint8_t diff1_be[32] = { [4] = 0xff, [5] = 0xff };
    double               td = 0.0, dd = 0.0;
    for (int i = 0; i < 32; i++) {
        uint8_t b    = target_le[31 - i];
        target_be[i] = b;
        td           = td * 256.0 + (double)b;
        dd           = dd * 256.0 + (double)diff1_be[i];
    }
    return td > 0.0 ? dd / td : 0.0;
}

void sv2_prevhash_to_sv1_hex(const uint8_t prev_hash[32], char out[65])
{
    uint8_t swapped[32];
    for (int w = 0; w < 8; w++) {
        swapped[w * 4 + 0] = prev_hash[w * 4 + 3];
        swapped[w * 4 + 1] = prev_hash[w * 4 + 2];
        swapped[w * 4 + 2] = prev_hash[w * 4 + 1];
        swapped[w * 4 + 3] = prev_hash[w * 4 + 0];
    }
    hex_encode(out, swapped, sizeof swapped);
}

void sv2_init(sv2_client *c)
{
    if (!c)
        return;
    memset(c, 0, sizeof *c);
    c->next_req_id = 1;
}

void sv2_free(sv2_client *c)
{
    if (!c)
        return;
    sv2_ffi_client_extended_channel_free(c->ch);
    c->ch = NULL;
    free_job(&c->job);
}

int sv2_session_established(const sv2_client *c)
{
    return c && c->state >= SV2_OPEN;
}

void sv2_build_setup_connection(sv2_client *c, Sv2FfiMessage *m, const char *host, uint16_t port,
        const char *vendor, const char *hw_ver, const char *fw_ver, const char *dev_id)
{
    memset(m, 0, sizeof *m);
    m->msg_type                            = SV2_FFI_MSG_SETUP_CONNECTION;
    m->u.setup_connection.protocol         = SV2_PROTO_MINING;
    m->u.setup_connection.min_version      = SV2_VERSION;
    m->u.setup_connection.max_version      = SV2_VERSION;
    c->client_flags                        = c->no_vroll ? 0u : SV2_FLAG_REQUIRES_VERSION_ROLLING;
    m->u.setup_connection.flags            = c->client_flags;
    m->u.setup_connection.endpoint_host    = ffi_str_clamped(host);
    m->u.setup_connection.endpoint_port    = port;
    m->u.setup_connection.vendor           = ffi_str_clamped(vendor);
    m->u.setup_connection.hardware_version = ffi_str_clamped(hw_ver);
    m->u.setup_connection.firmware         = ffi_str_clamped(fw_ver);
    m->u.setup_connection.device_id        = ffi_str_clamped(dev_id);
    c->state                               = SV2_SETUP_SENT;
}

void sv2_build_open_extended(sv2_client *c, Sv2FfiMessage *m, const char *user,
        float nominal_hash_rate, uint16_t min_extranonce_size)
{
    memset(m, 0, sizeof *m);
    c->open_req_id       = c->next_req_id++;
    c->nominal_hash_rate = nominal_hash_rate > 0.0f ? nominal_hash_rate : 1.0e12f;
    Sv2FfiBytes u        = ffi_str_clamped(user);
    if (u.len > 0)
        memcpy(c->user, u.data, u.len);
    c->user[u.len]                                      = '\0';
    m->msg_type                                         = SV2_FFI_MSG_OPEN_EXTENDED_MINING_CHANNEL;
    m->u.open_extended_mining_channel.request_id        = c->open_req_id;
    m->u.open_extended_mining_channel.user_identity     = u;
    m->u.open_extended_mining_channel.nominal_hash_rate = c->nominal_hash_rate;
    memset(m->u.open_extended_mining_channel.max_target, 0xff, 32);
    m->u.open_extended_mining_channel.min_extranonce_size =
            min_extranonce_size ? min_extranonce_size : SV2_MIN_EXTRANONCE_SIZE;
    c->state = SV2_OPEN_SENT;
}

void sv2_track_submit(sv2_client *c, uint32_t seq_num, double diff)
{
    if (!c)
        return;
    int slot = -1;
    for (int i = 0; i < SV2_INFLIGHT_MAX; i++) {
        if (!c->inflight[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        /* Evict oldest sequence number */
        slot = 0;
        for (int i = 1; i < SV2_INFLIGHT_MAX; i++) {
            if ((int32_t)(c->inflight[i].seq_num - c->inflight[slot].seq_num) < 0)
                slot = i;
        }
    }
    c->inflight[slot].seq_num = seq_num;
    c->inflight[slot].diff    = diff;
    c->inflight[slot].active  = 1;
}

void sv2_untrack_submit(sv2_client *c, uint32_t seq_num)
{
    if (!c)
        return;
    for (int i = 0; i < SV2_INFLIGHT_MAX; i++) {
        if (c->inflight[i].active && c->inflight[i].seq_num == seq_num) {
            c->inflight[i].active = 0;
            return;
        }
    }
}

uint32_t sv2_clear_inflight(sv2_client *c, double *diff_out)
{
    uint32_t n = 0;
    double   d = 0.0;
    if (!c) {
        if (diff_out)
            *diff_out = 0.0;
        return 0;
    }
    for (int i = 0; i < SV2_INFLIGHT_MAX; i++) {
        if (c->inflight[i].active) {
            n++;
            d += c->inflight[i].diff;
            c->inflight[i].active = 0;
        }
    }
    c->stale += n;
    if (diff_out)
        *diff_out = d;
    return n;
}

static char *alloc_hex(const uint8_t *src, size_t len)
{
    char *s = malloc(len * 2u + 1u);
    if (!s)
        return NULL;
    if (len > 0 && src)
        hex_encode(s, src, len);
    else
        s[0] = '\0';
    return s;
}

static int activate_from_channel(sv2_client *c, int clean_jobs)
{
    Sv2FfiChainTip tip;
    if (sv2_ffi_client_extended_channel_chain_tip(c->ch, &tip) != SV2_FFI_OK)
        return -1;

    uint8_t                 stack_buf[SV2_ACTIVE_JOB_STACKCAP];
    uint8_t                *buf    = stack_buf;
    uint32_t                needed = 0;
    Sv2FfiClientExtendedJob aj;

    int32_t rc = sv2_ffi_client_extended_channel_active_job(c->ch, &aj, stack_buf,
            (uint32_t)sizeof stack_buf, &needed);
    if (rc == SV2_FFI_ERR_OVERFLOW && needed > 0) {
        buf = malloc(needed);
        if (!buf)
            return -1;
        rc = sv2_ffi_client_extended_channel_active_job(c->ch, &aj, buf, needed, NULL);
    }
    if (rc != SV2_FFI_OK || aj.merkle_path_count > SV2_MAX_MERKLE ||
            aj.extranonce_prefix.len > SV2_XNONCE_MAX) {
        if (buf != stack_buf)
            free(buf);
        return -1;
    }

    sv2_job nj;
    memset(&nj, 0, sizeof nj);
    nj.job_id = aj.job_id;
    snprintf(nj.job_id_str, sizeof nj.job_id_str, "%u", aj.job_id);
    sv2_prevhash_to_sv1_hex(tip.prev_hash, nj.prevhash);
    snprintf(nj.version, sizeof nj.version, "%08x", aj.version);
    snprintf(nj.nbits, sizeof nj.nbits, "%08x", tip.nbits);
    snprintf(nj.ntime, sizeof nj.ntime, "%08x", aj.ntime_start);
    if (aj.extranonce_prefix.len > 0)
        hex_encode(nj.xnonce1, aj.extranonce_prefix.data, aj.extranonce_prefix.len);
    else
        nj.xnonce1[0] = '\0';
    nj.xnonce2_size = c->xnonce2_size;
    nj.version_mask = (c->version_rolling && aj.version_rolling_allowed) ? SV2_VERSION_MASK_MAX :
                                                                           0u;
    nj.difficulty   = sv2_target_le_to_be_and_diff(aj.target, nj.target_be);
    nj.clean_jobs   = clean_jobs;

    nj.coinb1 = alloc_hex(aj.coinbase_tx_prefix.data, aj.coinbase_tx_prefix.len);
    nj.coinb2 = alloc_hex(aj.coinbase_tx_suffix.data, aj.coinbase_tx_suffix.len);
    if (!nj.coinb1 || !nj.coinb2) {
        free_job(&nj);
        if (buf != stack_buf)
            free(buf);
        return -1;
    }

    nj.n_merkle = aj.merkle_path_count;
    for (size_t i = 0; i < aj.merkle_path_count; i++) {
        nj.merkle[i] = alloc_hex(aj.merkle_path.data + i * 32u, 32u);
        if (!nj.merkle[i]) {
            nj.n_merkle = i;
            free_job(&nj);
            if (buf != stack_buf)
                free(buf);
            return -1;
        }
    }
    if (buf != stack_buf)
        free(buf);

    free_job(&c->job);
    c->job     = nj;
    c->has_job = 1;
    c->state   = SV2_MINING;
    return 0;
}

static int channel_matches_job_or_tip(const sv2_client *c, uint32_t ch_id)
{
    if (ch_id == c->channel_id)
        return 1;
    if (c->has_group && ch_id == c->group_channel_id)
        return 1;
    return 0;
}

int sv2_handle_msg(sv2_client *c, const Sv2FfiMessage *m, sv2_event *ev)
{
    if (!c || !m || !ev)
        return -1;

    memset(ev, 0, sizeof *ev);
    ev->type    = SV2_EV_NONE;
    ev->err_msg = "";

    switch (m->msg_type) {
    case SV2_FFI_MSG_SETUP_CONNECTION_SUCCESS: {
        if (c->state != SV2_SETUP_SENT)
            return 0;
        const Sv2FfiSetupConnectionSuccess *s = &m->u.setup_connection_success;
        if (s->used_version != SV2_VERSION) {
            snprintf(c->err_msg, sizeof c->err_msg, "unsupported SV2 version %u", s->used_version);
            ev->type    = SV2_EV_ERROR;
            ev->err_msg = c->err_msg;
            return -1;
        }
        c->server_flags    = s->flags;
        c->version_rolling = (s->flags & SV2_SRV_FLAG_REQUIRES_FIXED_VERSION) == 0;
        c->state           = SV2_SETUP_OK;
        ev->type           = SV2_EV_SETUP_OK;
        return 0;
    }

    case SV2_FFI_MSG_SETUP_CONNECTION_ERROR: {
        const Sv2FfiSetupConnectionError *e = &m->u.setup_connection_error;
        copy_ffi_err(c->err_msg, sizeof c->err_msg, e->error_code);
        ev->type      = SV2_EV_ERROR;
        ev->err_flags = e->flags;
        ev->err_msg   = c->err_msg;
        if (!c->no_vroll && (c->client_flags & SV2_FLAG_REQUIRES_VERSION_ROLLING) &&
                ((e->flags & SV2_FLAG_REQUIRES_VERSION_ROLLING) ||
                        strcmp(c->err_msg, "unsupported-feature-flags") == 0)) {
            c->retry_no_vroll = 1;
        }
        return -1;
    }

    case SV2_FFI_MSG_OPEN_EXTENDED_MINING_CHANNEL_SUCCESS: {
        if (c->state != SV2_OPEN_SENT)
            return 0;
        const Sv2FfiOpenExtendedMiningChannelSuccess *s =
                &m->u.open_extended_mining_channel_success;
        if (s->request_id != c->open_req_id)
            return 0;
        if (s->extranonce_size == 0) {
            fail_ev(c, ev, "invalid open-extended-channel parameters");
            return -1;
        }
        Sv2FfiClientChannelOpen co = {
            .channel_id         = s->channel_id,
            .user_identity      = ffi_str_clamped(c->user),
            .nominal_hash_rate  = c->nominal_hash_rate,
            .target             = s->target,
            .extranonce_prefix  = s->extranonce_prefix,
            .extranonce_size    = s->extranonce_size,
            .max_past_jobs      = 0,
            .no_version_rolling = !c->version_rolling,
        };
        int32_t                             st = 0;
        struct Sv2FfiClientExtendedChannel *ch = sv2_ffi_client_extended_channel_new(&co, &st);
        if (!ch && st == SV2_FFI_ERR_INVALID) {
            co.user_identity.data = NULL;
            co.user_identity.len  = 0;
            ch                    = sv2_ffi_client_extended_channel_new(&co, &st);
        }
        if (!ch) {
            fail_ev(c, ev, "invalid open-extended-channel parameters");
            return -1;
        }
        sv2_ffi_client_extended_channel_free(c->ch);
        c->ch               = ch;
        c->channel_id       = s->channel_id;
        c->group_channel_id = s->group_channel_id;
        c->has_group        = 1;
        c->difficulty       = sv2_target_le_to_be_and_diff(s->target, c->target_be);
        if (s->extranonce_prefix.len > 0)
            hex_encode(c->xnonce1, s->extranonce_prefix.data, s->extranonce_prefix.len);
        else
            c->xnonce1[0] = '\0';
        c->xnonce2_size = (int)sv2_ffi_client_extended_channel_rollable_extranonce_size(ch);
        c->state        = SV2_OPEN;
        ev->type        = SV2_EV_CHANNEL_OPEN;
        return 0;
    }

    case SV2_FFI_MSG_OPEN_MINING_CHANNEL_ERROR: {
        const Sv2FfiOpenMiningChannelError *e = &m->u.open_mining_channel_error;
        if (c->state == SV2_OPEN_SENT && e->request_id != c->open_req_id)
            return 0;
        copy_ffi_err(c->err_msg, sizeof c->err_msg, e->error_code);
        ev->type    = SV2_EV_ERROR;
        ev->err_msg = c->err_msg;
        return -1;
    }

    case SV2_FFI_MSG_SET_GROUP_CHANNEL: {
        if (c->state < SV2_OPEN)
            return 0;
        const Sv2FfiSetGroupChannel *g = &m->u.set_group_channel;
        if (g->channel_ids.len < (uint32_t)g->channel_ids_count * 4u)
            return 0;
        for (uint16_t i = 0; i < g->channel_ids_count; i++) {
            if (get_le32(g->channel_ids.data + (size_t)i * 4u) == c->channel_id) {
                c->group_channel_id = g->group_channel_id;
                c->has_group        = 1;
                break;
            }
        }
        return 0;
    }

    case SV2_FFI_MSG_NEW_EXTENDED_MINING_JOB: {
        if (c->state < SV2_OPEN || !c->ch)
            return 0;
        const Sv2FfiNewExtendedMiningJob *j = &m->u.new_extended_mining_job;
        if (!channel_matches_job_or_tip(c, j->channel_id))
            return 0;
        if (j->merkle_path_count > SV2_MAX_MERKLE ||
                j->merkle_path.len != (uint32_t)j->merkle_path_count * 32u) {
            fail_ev(c, ev, "malformed merkle path");
            return 0;
        }
        if (!j->has_ntime_start) {
            if (sv2_ffi_client_extended_channel_on_new_extended_mining_job(c->ch, j) != SV2_FFI_OK)
                fail_ev(c, ev, "invalid future extended job");
            return 0;
        }
        int clean = 0;
        if (c->has_pending_tip) {
            if (j->ntime_start < c->pending_tip.ntime_start) {
                fail_ev(c, ev, "job ntime_start below chain tip");
                return 0;
            }
            Sv2FfiNewExtendedMiningJob mj  = *j;
            mj.has_ntime_start             = false;
            mj.ntime_start                 = 0;
            Sv2FfiSetNewPrevHashMining snp = {
                .channel_id  = j->channel_id,
                .job_id      = j->job_id,
                .ntime_start = c->pending_tip.ntime_start,
                .nbits       = c->pending_tip.nbits,
            };
            memcpy(snp.prev_hash, c->pending_tip.prev_hash, 32);
            if (sv2_ffi_client_extended_channel_on_new_extended_mining_job(c->ch, &mj) !=
                            SV2_FFI_OK ||
                    sv2_ffi_client_extended_channel_on_set_new_prev_hash(c->ch, &snp) !=
                            SV2_FFI_OK ||
                    (j->ntime_start != c->pending_tip.ntime_start &&
                            sv2_ffi_client_extended_channel_on_new_extended_mining_job(c->ch, j) !=
                                    SV2_FFI_OK)) {
                fail_ev(c, ev, "invalid active extended job");
                return 0;
            }
            c->has_pending_tip = 0;
            clean              = 1;
        } else {
            if (sv2_ffi_client_extended_channel_on_new_extended_mining_job(c->ch, j) !=
                    SV2_FFI_OK) {
                fail_ev(c, ev, "invalid active extended job");
                return 0;
            }
            Sv2FfiChainTip tip;
            if (sv2_ffi_client_extended_channel_chain_tip(c->ch, &tip) != SV2_FFI_OK)
                return 0;
        }
        if (activate_from_channel(c, clean) != 0) {
            if (clean)
                c->has_pending_tip = 1;
            fail_ev(c, ev, "out of memory activating job");
            return 0;
        }
        ev->type = SV2_EV_JOB;
        return 0;
    }

    case SV2_FFI_MSG_SET_NEW_PREV_HASH_MINING: {
        if (c->state < SV2_OPEN || !c->ch)
            return 0;
        const Sv2FfiSetNewPrevHashMining *p = &m->u.set_new_prev_hash_mining;
        if (!channel_matches_job_or_tip(c, p->channel_id))
            return 0;
        memcpy(c->pending_tip.prev_hash, p->prev_hash, 32);
        c->pending_tip.nbits       = p->nbits;
        c->pending_tip.ntime_start = p->ntime_start;
        if (sv2_ffi_client_extended_channel_on_set_new_prev_hash(c->ch, p) != SV2_FFI_OK) {
            c->has_pending_tip = 1;
            return 0;
        }
        c->has_pending_tip = 0;
        if (activate_from_channel(c, 1) != 0) {
            c->has_pending_tip = 1;
            fail_ev(c, ev, "out of memory activating future job");
            return 0;
        }
        ev->type = SV2_EV_JOB;
        return 0;
    }

    case SV2_FFI_MSG_SET_TARGET: {
        if (c->state < SV2_OPEN || !c->ch)
            return 0;
        const Sv2FfiSetTarget *t = &m->u.set_target;
        if (t->channel_id != c->channel_id)
            return 0;
        if (sv2_ffi_client_extended_channel_set_target(c->ch, t->target) != SV2_FFI_OK) {
            fail_ev(c, ev, "zero target ignored");
            return 0;
        }
        c->difficulty = sv2_target_le_to_be_and_diff(t->target, c->target_be);
        ev->type      = SV2_EV_SET_TARGET;
        return 0;
    }

    case SV2_FFI_MSG_SET_EXTRANONCE_PREFIX: {
        if (c->state < SV2_OPEN || !c->ch)
            return 0;
        const Sv2FfiSetExtranoncePrefix *e = &m->u.set_extranonce_prefix;
        if (e->channel_id != c->channel_id)
            return 0;
        if (sv2_ffi_client_extended_channel_set_extranonce_prefix(c->ch, e->extranonce_prefix.data,
                    e->extranonce_prefix.len) != SV2_FFI_OK) {
            fail_ev(c, ev, "extranonce prefix too long");
            return 0;
        }
        if (e->extranonce_prefix.len > 0)
            hex_encode(c->xnonce1, e->extranonce_prefix.data, e->extranonce_prefix.len);
        else
            c->xnonce1[0] = '\0';
        ev->type = SV2_EV_SET_EXTRANONCE_PREFIX;
        return 0;
    }

    case SV2_FFI_MSG_SUBMIT_SHARES_SUCCESS: {
        if (c->state < SV2_OPEN || !c->ch)
            return 0;
        const Sv2FfiSubmitSharesSuccess *s = &m->u.submit_shares_success;
        if (s->channel_id != c->channel_id)
            return 0;
        (void)sv2_ffi_client_extended_channel_on_share_acknowledgement(c->ch,
                s->new_submits_accepted_count, s->new_shares_sum);
        Sv2FfiClientShareAccounting acc;
        if (sv2_ffi_client_extended_channel_share_accounting(c->ch, &acc) == SV2_FFI_OK)
            c->accepted = acc.acknowledged_shares;
        double sum = 0.0;
        for (int i = 0; i < SV2_INFLIGHT_MAX; i++) {
            if (c->inflight[i].active &&
                    (int32_t)(s->last_sequence_number - c->inflight[i].seq_num) >= 0) {
                sum += c->inflight[i].diff;
                c->inflight[i].active = 0;
            }
        }
        ev->type           = SV2_EV_SUBMIT_SUCCESS;
        ev->seq_num        = s->last_sequence_number;
        ev->accepted_count = s->new_submits_accepted_count;
        ev->shares_sum     = s->new_shares_sum;
        ev->tracked_diff   = sum;
        return 0;
    }

    case SV2_FFI_MSG_SUBMIT_SHARES_ERROR: {
        if (c->state < SV2_OPEN || !c->ch)
            return 0;
        const Sv2FfiSubmitSharesError *e = &m->u.submit_shares_error;
        if (e->channel_id != c->channel_id)
            return 0;
        (void)sv2_ffi_client_extended_channel_on_share_rejection(c->ch, e->error_code.data,
                e->error_code.len);
        Sv2FfiClientShareAccounting acc;
        if (sv2_ffi_client_extended_channel_share_accounting(c->ch, &acc) == SV2_FFI_OK)
            c->rejected = acc.shares_rejected;
        double d = 0.0;
        for (int i = 0; i < SV2_INFLIGHT_MAX; i++) {
            if (c->inflight[i].active && c->inflight[i].seq_num == e->sequence_number) {
                d                     = c->inflight[i].diff;
                c->inflight[i].active = 0;
                break;
            }
        }
        copy_ffi_err(c->err_msg, sizeof c->err_msg, e->error_code);
        ev->type         = SV2_EV_SUBMIT_ERROR;
        ev->seq_num      = e->sequence_number;
        ev->tracked_diff = d;
        ev->err_msg      = c->err_msg;
        return 0;
    }

    case SV2_FFI_MSG_CLOSE_CHANNEL: {
        if (c->state < SV2_OPEN)
            return 0;
        const Sv2FfiCloseChannel *cc = &m->u.close_channel;
        if (!channel_matches_job_or_tip(c, cc->channel_id))
            return 0;
        copy_ffi_err(c->err_msg, sizeof c->err_msg, cc->reason_code);
        ev->type    = SV2_EV_CLOSE_CHANNEL;
        ev->err_msg = c->err_msg;
        return -1;
    }

    case SV2_FFI_MSG_RECONNECT:
        ev->type = SV2_EV_RECONNECT;
        return 0;

    case SV2_FFI_MSG_CHANNEL_ENDPOINT_CHANGED:
        return 0;

    default:
        return 0;
    }
}
