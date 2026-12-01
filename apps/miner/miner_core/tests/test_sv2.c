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

#if !defined(_POSIX_C_SOURCE) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "avalon_gen.h"
#include "hex.h"
#include "osif.h"
#include "stratum_net.h"
#include "sv2.h"
#include "sv2_net.h"
#include "work.h"

#include "../../tests/include/tst_check.h"

void osif_log(osif_loglvl_t lvl, const char *fmt, ...)
{
    (void)lvl;
    (void)fmt;
}

static uint32_t fixed_now_valid(void)
{
    return 1770000100u; /* > SV2_WALL_MIN (2026-01-01) */
}

static uint32_t fixed_now_unsynced(void)
{
    return 1000u; /* 1970, before chrony sync */
}

static int srv_write_all(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        off += (size_t)w;
    }
    return 0;
}

static int srv_read_exact(int fd, uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t r = read(fd, buf + off, len - off);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        off += (size_t)r;
    }
    return 0;
}

static int srv_send_msg(Sv2FfiNoise *n, int fd, const Sv2FfiMessage *m)
{
    uint8_t wire[4096];
    int32_t sz = sv2_ffi_noise_encode(n, m, wire, (uint32_t)sizeof wire);
    if (sz <= 0)
        return -1;
    return srv_write_all(fd, wire, (size_t)sz);
}

typedef struct {
    uint8_t buf[4096];
    size_t  len;
    size_t  off;
} srv_rx;

static int srv_recv_msg(Sv2FfiNoise *n, int fd, srv_rx *rx, Sv2FfiMessage *out)
{
    for (;;) {
        while (rx->off < rx->len) {
            uint32_t consumed = 0;
            int32_t  dr       = sv2_ffi_noise_try_decode(n, rx->buf + rx->off,
                           (uint32_t)(rx->len - rx->off), &consumed, out);
            rx->off += consumed;
            if (dr == SV2_FFI_OK)
                return 0;
            if (dr == SV2_FFI_NEED_MORE)
                break;
            return -1;
        }
        rx->off = rx->len = 0;
        ssize_t r         = read(fd, rx->buf, sizeof rx->buf);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        rx->len = (size_t)r;
    }
}

static void test_target_and_prevhash(void)
{
    uint8_t tle[32], tbe[32];
    memset(tle, 0, sizeof tle);
    /* diff 1: BE bytes 4..5 = 0xff, 0xff => LE bytes 26..27 = 0xff, 0xff */
    tle[26]   = 0xff;
    tle[27]   = 0xff;
    double d1 = sv2_target_le_to_be_and_diff(tle, tbe);
    CHECK(fabs(d1 - 1.0) < 1e-6, "diff-1 LE target converts to diff 1.0 (got %.6f)", d1);
    CHECK(tbe[4] == 0xff && tbe[5] == 0xff && tbe[0] == 0 && tbe[31] == 0,
            "diff-1 BE target bytes placed correctly");

    memset(tle, 0, sizeof tle);
    CHECK(sv2_target_le_to_be_and_diff(tle, tbe) == 0.0, "all-zero target gives diff 0");

    uint8_t raw_prev[32];
    for (int i = 0; i < 32; i++)
        raw_prev[i] = (uint8_t)(0x10 + i);
    char ph_sv1[65];
    sv2_prevhash_to_sv1_hex(raw_prev, ph_sv1);

    mc_job j = {
        .version  = "20000000",
        .prevhash = ph_sv1,
        .ntime    = "69800000",
        .nbits    = "1d00ffff",
    };
    uint8_t tmpl[80];
    CHECK(mc_header_tmpl(&j, tmpl) == 0, "mc_header_tmpl accepts SV2-converted prevhash");
    CHECK(memcmp(tmpl + 4, raw_prev, 32) == 0,
            "mc_header_tmpl restores exact raw LE prev_hash into block header");

    char disp[65];
    mc_block_hash_hex(ph_sv1, disp);
    uint8_t expected_be[32];
    for (int i = 0; i < 32; i++)
        expected_be[i] = raw_prev[31 - i];
    char expected_hex[65];
    hex_encode(expected_hex, expected_be, 32);
    CHECK(strcmp(disp, expected_hex) == 0, "mc_block_hash_hex displays exact BE hash (%s vs %s)",
            disp, expected_hex);
}

static void test_clock_unsynced(void)
{
    uint8_t sk[32], pk[32];
    char    b58[SV2_FFI_AUTHORITY_BASE58_MAX];
    CHECK(sv2_ffi_authority_keypair_generate(sk, pk) == SV2_FFI_OK, "generate authority keypair");
    CHECK(sv2_ffi_authority_pubkey_to_base58(pk, b58, sizeof b58) > 0, "encode authority base58");

    int sp[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair for clock test");
    stratum_url_t u;
    memset(&u, 0, sizeof u);
    u.proto = STRATUM_PROTO_V2;
    snprintf(u.host, sizeof u.host, "127.0.0.1");
    u.port = 34254;
    snprintf(u.authority_b58, sizeof u.authority_b58, "%s", b58);

    sv2_transport t;
    CHECK(sv2_transport_init(&t, sp[0]) == 0, "sv2_transport_init");
    t.now_fn = fixed_now_unsynced;

    sv2_client c;
    sv2_init(&c);
    sv2_session_cfg cfg = {
        .url                 = &u,
        .user                = "worker.0",
        .nominal_hash_rate   = 6.0e12f,
        .min_extranonce_size = 4,
        .vendor              = "Canaan",
        .hardware_version    = "Avalon Nano3s",
        .firmware            = "1.0.0",
        .device_id           = "",
    };
    int end = sv2_run(&c, &t, &cfg, NULL, NULL);
    CHECK(end == STRATUM_END_CLOCK_UNSYNCED,
            "unsynced clock returns STRATUM_END_CLOCK_UNSYNCED (got %d)", end);

    sv2_free(&c);
    sv2_transport_close(&t);
    close(sp[1]);
}

typedef struct {
    int     cfd;
    uint8_t sk[32];
    uint8_t pk[32];
    int     mode; /* 0 = handshake only, 1 = refuse vroll, 2 = full mining, 3 = idle */
    int     shares_valid;
    int     shares_rejected;
    int     got_flags;
} mock_srv_arg;

/* Valid Bitcoin coinbase around an 8-byte extranonce slot (4 prefix + 4 rollable) */
static const uint8_t test_cb_prefix[] = {
    0x01, 0x00, 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 12, 3, 0x10, 0x20,
    0x30, /* scriptSig len = 4 + 8 = 12 */
};
static const uint8_t test_cb_suffix[] = {
    0xff,
    0xff,
    0xff,
    0xff,
    0x01,
    0x00,
    0xf2,
    0x05,
    0x2a,
    0x01,
    0x00,
    0x00,
    0x00,
    0x01,
    0x51,
    0x00,
    0x00,
    0x00,
    0x00,
};

static void *mock_srv_thread(void *arg_)
{
    mock_srv_arg *arg = arg_;
    int           cfd = arg->cfd;
    if (cfd < 0)
        return NULL;

    Sv2FfiNoise *n = sv2_ffi_noise_responder_new(arg->pk, arg->sk, 3600);
    if (!n) {
        close(cfd);
        return NULL;
    }

    uint8_t act1[SV2_FFI_ACT1_SIZE], act2[SV2_FFI_ACT2_SIZE];
    if (srv_read_exact(cfd, act1, sizeof act1) != 0 ||
            sv2_ffi_noise_responder_step1(n, act1, fixed_now_valid(), act2) != SV2_FFI_OK ||
            srv_write_all(cfd, act2, sizeof act2) != 0) {
        sv2_ffi_noise_free(n);
        close(cfd);
        return NULL;
    }

    if (arg->mode == 0) {
        /* Wrong-key test: wait for client to close */
        uint8_t tmp[16];
        ssize_t r = read(cfd, tmp, sizeof tmp);
        (void)r;
        sv2_ffi_noise_free(n);
        close(cfd);
        return NULL;
    }

    srv_rx        rx = { 0 };
    Sv2FfiMessage in, out;
    if (srv_recv_msg(n, cfd, &rx, &in) != 0 || in.msg_type != SV2_FFI_MSG_SETUP_CONNECTION) {
        sv2_ffi_noise_free(n);
        close(cfd);
        return NULL;
    }
    arg->got_flags = (int)in.u.setup_connection.flags;

    if (arg->mode == 1) {
        /* Refuse REQUIRES_VERSION_ROLLING if requested, else succeed with FIXED_VERSION */
        if (in.u.setup_connection.flags & SV2_FLAG_REQUIRES_VERSION_ROLLING) {
            memset(&out, 0, sizeof out);
            out.msg_type                       = SV2_FFI_MSG_SETUP_CONNECTION_ERROR;
            out.u.setup_connection_error.flags = SV2_FLAG_REQUIRES_VERSION_ROLLING;
            out.u.setup_connection_error.error_code.data =
                    (const uint8_t *)"unsupported-feature-flags";
            out.u.setup_connection_error.error_code.len = 25;
            (void)srv_send_msg(n, cfd, &out);
            sv2_ffi_noise_free(n);
            close(cfd);
            return NULL;
        }
        memset(&out, 0, sizeof out);
        out.msg_type                                = SV2_FFI_MSG_SETUP_CONNECTION_SUCCESS;
        out.u.setup_connection_success.used_version = 2;
        out.u.setup_connection_success.flags        = SV2_SRV_FLAG_REQUIRES_FIXED_VERSION;
        if (srv_send_msg(n, cfd, &out) != 0)
            goto done;

        if (srv_recv_msg(n, cfd, &rx, &in) != 0 ||
                in.msg_type != SV2_FFI_MSG_OPEN_EXTENDED_MINING_CHANNEL)
            goto done;

        uint8_t pfx[4] = { 0xaa, 0xbb, 0x00, 0x01 };
        uint8_t tgt[32];
        memset(tgt, 0xff, sizeof tgt);
        tgt[31] = 0x0f;
        memset(&out, 0, sizeof out);
        out.msg_type = SV2_FFI_MSG_OPEN_EXTENDED_MINING_CHANNEL_SUCCESS;
        out.u.open_extended_mining_channel_success.request_id =
                in.u.open_extended_mining_channel.request_id;
        out.u.open_extended_mining_channel_success.channel_id       = 11;
        out.u.open_extended_mining_channel_success.group_channel_id = 1;
        memcpy(out.u.open_extended_mining_channel_success.target, tgt, 32);
        out.u.open_extended_mining_channel_success.extranonce_size        = 4;
        out.u.open_extended_mining_channel_success.extranonce_prefix.data = pfx;
        out.u.open_extended_mining_channel_success.extranonce_prefix.len  = 4;
        if (srv_send_msg(n, cfd, &out) != 0)
            goto done;

        /* Future job + SetNewPrevHash with version_rolling_allowed = false */
        memset(&out, 0, sizeof out);
        out.msg_type                                          = SV2_FFI_MSG_NEW_EXTENDED_MINING_JOB;
        out.u.new_extended_mining_job.channel_id              = 11;
        out.u.new_extended_mining_job.job_id                  = 1;
        out.u.new_extended_mining_job.has_ntime_start         = false;
        out.u.new_extended_mining_job.version                 = 0x20000000u;
        out.u.new_extended_mining_job.version_rolling_allowed = false;
        out.u.new_extended_mining_job.merkle_path_count       = 0;
        out.u.new_extended_mining_job.coinbase_tx_prefix.data = test_cb_prefix;
        out.u.new_extended_mining_job.coinbase_tx_prefix.len  = sizeof test_cb_prefix;
        out.u.new_extended_mining_job.coinbase_tx_suffix.data = test_cb_suffix;
        out.u.new_extended_mining_job.coinbase_tx_suffix.len  = sizeof test_cb_suffix;
        if (srv_send_msg(n, cfd, &out) != 0)
            goto done;

        memset(&out, 0, sizeof out);
        out.msg_type                                = SV2_FFI_MSG_SET_NEW_PREV_HASH_MINING;
        out.u.set_new_prev_hash_mining.channel_id   = 1; /* group channel! */
        out.u.set_new_prev_hash_mining.job_id       = 1;
        out.u.set_new_prev_hash_mining.prev_hash[0] = 0x42;
        out.u.set_new_prev_hash_mining.nbits        = 0x207fffffu;
        out.u.set_new_prev_hash_mining.ntime_start  = 1770000000u;
        (void)srv_send_msg(n, cfd, &out);

        /* Wait until client stops after receiving job */
        uint8_t tmp[16];
        ssize_t r = read(cfd, tmp, sizeof tmp);
        (void)r;
        goto done;
    }

    /* Modes 2 and 3: SetupConnection.Success */
    memset(&out, 0, sizeof out);
    out.msg_type                                = SV2_FFI_MSG_SETUP_CONNECTION_SUCCESS;
    out.u.setup_connection_success.used_version = 2;
    out.u.setup_connection_success.flags        = 0;
    if (srv_send_msg(n, cfd, &out) != 0)
        goto done;

    if (srv_recv_msg(n, cfd, &rx, &in) != 0 ||
            in.msg_type != SV2_FFI_MSG_OPEN_EXTENDED_MINING_CHANNEL)
        goto done;

    if (arg->mode == 3) {
        /* Idle server for cross-thread sv2_net_stop() test */
        uint8_t pfx[4] = { 0xde, 0xad, 0x00, 0x01 };
        uint8_t tgt[32];
        memset(tgt, 0xff, sizeof tgt);
        memset(&out, 0, sizeof out);
        out.msg_type = SV2_FFI_MSG_OPEN_EXTENDED_MINING_CHANNEL_SUCCESS;
        out.u.open_extended_mining_channel_success.request_id =
                in.u.open_extended_mining_channel.request_id;
        out.u.open_extended_mining_channel_success.channel_id       = 5;
        out.u.open_extended_mining_channel_success.group_channel_id = 1;
        memcpy(out.u.open_extended_mining_channel_success.target, tgt, 32);
        out.u.open_extended_mining_channel_success.extranonce_size        = 4;
        out.u.open_extended_mining_channel_success.extranonce_prefix.data = pfx;
        out.u.open_extended_mining_channel_success.extranonce_prefix.len  = 4;
        (void)srv_send_msg(n, cfd, &out);
        uint8_t tmp[64];
        while (read(cfd, tmp, sizeof tmp) > 0) {
        }
        goto done;
    }

    /* Mode 2: Full SRI Sv2FfiExtendedChannel server */
    static const uint8_t       local_pfx[2] = { 0xca, 0xfe };
    Sv2FfiExtranonceAllocator *alloc = sv2_ffi_extranonce_allocator_new(local_pfx, 2, 8, 1024);
    if (!alloc)
        goto done;

    uint8_t max_t[32];
    memset(max_t, 0xff, sizeof max_t);
    Sv2FfiChannelOpen co;
    memset(&co, 0, sizeof co);
    co.channel_id                 = 42;
    co.user_identity              = in.u.open_extended_mining_channel.user_identity;
    co.nominal_hash_rate          = in.u.open_extended_mining_channel.nominal_hash_rate;
    co.max_target                 = in.u.open_extended_mining_channel.max_target;
    co.min_extranonce_size        = in.u.open_extended_mining_channel.min_extranonce_size;
    co.share_batch_size           = 2; /* batch 2 shares into 1 SubmitShares.Success */
    co.expected_shares_per_minute = 8.0f;
    co.max_past_jobs              = 4;
    co.no_version_rolling         = false;

    int32_t                st = 0;
    Sv2FfiExtendedChannel *ch = sv2_ffi_extended_channel_new(alloc, &co, &st);
    if (!ch) {
        sv2_ffi_extranonce_allocator_free(alloc);
        goto done;
    }

    /* Easy share target: top byte <= 0x0f (~1 in 16 hashes) */
    uint8_t tgt[32];
    memset(tgt, 0xff, sizeof tgt);
    tgt[31] = 0x0f;
    sv2_ffi_extended_channel_set_target(ch, tgt);

    uint8_t pfx[32];
    int32_t pfx_len  = sv2_ffi_extended_channel_extranonce_prefix(ch, pfx, sizeof pfx);
    int32_t roll_len = sv2_ffi_extranonce_allocator_rollable_size(alloc);

    memset(&out, 0, sizeof out);
    out.msg_type = SV2_FFI_MSG_OPEN_EXTENDED_MINING_CHANNEL_SUCCESS;
    out.u.open_extended_mining_channel_success.request_id =
            in.u.open_extended_mining_channel.request_id;
    out.u.open_extended_mining_channel_success.channel_id       = 42;
    out.u.open_extended_mining_channel_success.group_channel_id = 7;
    memcpy(out.u.open_extended_mining_channel_success.target, tgt, 32);
    out.u.open_extended_mining_channel_success.extranonce_size        = (uint16_t)roll_len;
    out.u.open_extended_mining_channel_success.extranonce_prefix.data = pfx;
    out.u.open_extended_mining_channel_success.extranonce_prefix.len  = (uint32_t)pfx_len;
    if (srv_send_msg(n, cfd, &out) != 0)
        goto done_ch;

    /* Create future job with 2 merkle branches */
    uint8_t mp[64];
    for (int i = 0; i < 64; i++)
        mp[i] = (uint8_t)(0xa0 + i);
    Sv2FfiPrebuiltJob pj;
    memset(&pj, 0, sizeof pj);
    pj.has_ntime_start         = false;
    pj.version                 = 0x20000000u;
    pj.coinbase_tx_prefix.data = test_cb_prefix;
    pj.coinbase_tx_prefix.len  = sizeof test_cb_prefix;
    pj.coinbase_tx_suffix.data = test_cb_suffix;
    pj.coinbase_tx_suffix.len  = sizeof test_cb_suffix;
    pj.merkle_path.data        = mp;
    pj.merkle_path.len         = sizeof mp;

    uint32_t job_id = 0;
    if (sv2_ffi_extended_channel_prebuilt_job(ch, &pj, &job_id) != SV2_FFI_OK)
        goto done_ch;

    memset(&out, 0, sizeof out);
    out.msg_type                                          = SV2_FFI_MSG_NEW_EXTENDED_MINING_JOB;
    out.u.new_extended_mining_job.channel_id              = 42;
    out.u.new_extended_mining_job.job_id                  = job_id;
    out.u.new_extended_mining_job.has_ntime_start         = false;
    out.u.new_extended_mining_job.version                 = pj.version;
    out.u.new_extended_mining_job.version_rolling_allowed = true;
    out.u.new_extended_mining_job.merkle_path_count       = 2;
    out.u.new_extended_mining_job.merkle_path.data        = mp;
    out.u.new_extended_mining_job.merkle_path.len         = sizeof mp;
    out.u.new_extended_mining_job.coinbase_tx_prefix      = pj.coinbase_tx_prefix;
    out.u.new_extended_mining_job.coinbase_tx_suffix      = pj.coinbase_tx_suffix;
    if (srv_send_msg(n, cfd, &out) != 0)
        goto done_ch;

    uint8_t prev_hash[32];
    for (int i = 0; i < 32; i++)
        prev_hash[i] = (uint8_t)(i * 7 + 3);
    prev_hash[31] = 0x00;
    prev_hash[30] = 0x00;

    if (sv2_ffi_extended_channel_activate_job(ch, job_id, prev_hash, 0x1d00ffffu, 1770000000u) !=
            SV2_FFI_OK)
        goto done_ch;

    /* Send SetNewPrevHash on the group channel (7) to exercise group matching */
    memset(&out, 0, sizeof out);
    out.msg_type                              = SV2_FFI_MSG_SET_NEW_PREV_HASH_MINING;
    out.u.set_new_prev_hash_mining.channel_id = 7;
    out.u.set_new_prev_hash_mining.job_id     = job_id;
    memcpy(out.u.set_new_prev_hash_mining.prev_hash, prev_hash, 32);
    out.u.set_new_prev_hash_mining.nbits       = 0x1d00ffffu;
    out.u.set_new_prev_hash_mining.ntime_start = 1770000000u;
    if (srv_send_msg(n, cfd, &out) != 0)
        goto done_ch;

    /* Receive 3 shares: 2 valid (batched into 1 Success), 1 invalid job_id (Error) */
    for (int i = 0; i < 3; i++) {
        if (srv_recv_msg(n, cfd, &rx, &in) != 0 ||
                in.msg_type != SV2_FFI_MSG_SUBMIT_SHARES_EXTENDED)
            goto done_ch;

        uint8_t hash[32];
        int32_t vr = sv2_ffi_extended_channel_validate_share(ch, &in.u.submit_shares_extended, hash,
                NULL, 0, NULL);
        if (vr == SV2_FFI_SHARE_VALID || vr == SV2_FFI_SHARE_BLOCK) {
            arg->shares_valid++;
            Sv2FfiShareAccounting acc;
            if (sv2_ffi_extended_channel_share_accounting(ch, &acc) == SV2_FFI_OK &&
                    (acc.should_acknowledge || vr == SV2_FFI_SHARE_BLOCK)) {
                memset(&out, 0, sizeof out);
                out.msg_type                           = SV2_FFI_MSG_SUBMIT_SHARES_SUCCESS;
                out.u.submit_shares_success.channel_id = 42;
                out.u.submit_shares_success.last_sequence_number = acc.last_share_sequence_number;
                out.u.submit_shares_success.new_submits_accepted_count = acc.last_batch_accepted;
                out.u.submit_shares_success.new_shares_sum             = acc.last_batch_work_sum;
                if (srv_send_msg(n, cfd, &out) != 0)
                    goto done_ch;
            }
        } else {
            arg->shares_rejected++;
            Sv2FfiBytes code = sv2_ffi_channel_error_code(vr);
            memset(&out, 0, sizeof out);
            out.msg_type                              = SV2_FFI_MSG_SUBMIT_SHARES_ERROR;
            out.u.submit_shares_error.channel_id      = 42;
            out.u.submit_shares_error.sequence_number = in.u.submit_shares_extended.sequence_number;
            out.u.submit_shares_error.error_code      = code;
            if (srv_send_msg(n, cfd, &out) != 0)
                goto done_ch;
        }
    }

    /* Send SetTarget (harder), SetExtranoncePrefix, active job, Reconnect, CloseChannel */
    uint8_t harder[32];
    memset(harder, 0xff, sizeof harder);
    harder[31] = 0x00;
    harder[30] = 0x7f;
    memset(&out, 0, sizeof out);
    out.msg_type                = SV2_FFI_MSG_SET_TARGET;
    out.u.set_target.channel_id = 42;
    memcpy(out.u.set_target.target, harder, 32);
    if (srv_send_msg(n, cfd, &out) != 0)
        goto done_ch;

    uint8_t new_pfx[4] = { 0x11, 0x22, 0x33, 0x44 };
    memset(&out, 0, sizeof out);
    out.msg_type                                       = SV2_FFI_MSG_SET_EXTRANONCE_PREFIX;
    out.u.set_extranonce_prefix.channel_id             = 42;
    out.u.set_extranonce_prefix.extranonce_prefix.data = new_pfx;
    out.u.set_extranonce_prefix.extranonce_prefix.len  = 4;
    if (srv_send_msg(n, cfd, &out) != 0)
        goto done_ch;

    memset(&out, 0, sizeof out);
    out.msg_type                                          = SV2_FFI_MSG_NEW_EXTENDED_MINING_JOB;
    out.u.new_extended_mining_job.channel_id              = 42;
    out.u.new_extended_mining_job.job_id                  = job_id + 1;
    out.u.new_extended_mining_job.has_ntime_start         = true;
    out.u.new_extended_mining_job.ntime_start             = 1770000010u;
    out.u.new_extended_mining_job.version                 = 0x20000000u;
    out.u.new_extended_mining_job.version_rolling_allowed = true;
    out.u.new_extended_mining_job.merkle_path_count       = 0;
    out.u.new_extended_mining_job.coinbase_tx_prefix      = pj.coinbase_tx_prefix;
    out.u.new_extended_mining_job.coinbase_tx_suffix      = pj.coinbase_tx_suffix;
    if (srv_send_msg(n, cfd, &out) != 0)
        goto done_ch;

    memset(&out, 0, sizeof out);
    out.msg_type                  = SV2_FFI_MSG_RECONNECT;
    out.u.reconnect.new_host.data = (const uint8_t *)"evil.example.com";
    out.u.reconnect.new_host.len  = 16;
    out.u.reconnect.new_port      = 9999;
    if (srv_send_msg(n, cfd, &out) != 0)
        goto done_ch;

    memset(&out, 0, sizeof out);
    out.msg_type                         = SV2_FFI_MSG_CLOSE_CHANNEL;
    out.u.close_channel.channel_id       = 42;
    out.u.close_channel.reason_code.data = (const uint8_t *)"test-done";
    out.u.close_channel.reason_code.len  = 9;
    (void)srv_send_msg(n, cfd, &out);

done_ch:
    sv2_ffi_extended_channel_free(ch);
    sv2_ffi_extranonce_allocator_free(alloc);
done:
    sv2_ffi_noise_free(n);
    close(cfd);
    return NULL;
}

static void test_wrong_authority_key(void)
{
    uint8_t other_sk[32], other_pk[32];
    char    other_b58[SV2_FFI_AUTHORITY_BASE58_MAX];
    int     sp[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair for wrong-key test");

    mock_srv_arg srv;
    memset(&srv, 0, sizeof srv);
    srv.cfd  = sp[1];
    srv.mode = 0;
    CHECK(sv2_ffi_authority_keypair_generate(srv.sk, srv.pk) == SV2_FFI_OK, "srv keypair");
    CHECK(sv2_ffi_authority_keypair_generate(other_sk, other_pk) == SV2_FFI_OK, "other keypair");
    CHECK(sv2_ffi_authority_pubkey_to_base58(other_pk, other_b58, sizeof other_b58) > 0,
            "other base58");

    pthread_t th;
    CHECK(pthread_create(&th, NULL, mock_srv_thread, &srv) == 0, "spawn wrong-key srv");

    stratum_url_t u;
    memset(&u, 0, sizeof u);
    u.proto = STRATUM_PROTO_V2;
    snprintf(u.host, sizeof u.host, "127.0.0.1");
    u.port = 34254;
    snprintf(u.authority_b58, sizeof u.authority_b58, "%s", other_b58);

    sv2_transport t;
    CHECK(sv2_transport_init(&t, sp[0]) == 0, "sv2_transport_init");
    t.now_fn = fixed_now_valid;

    sv2_client c;
    sv2_init(&c);
    sv2_session_cfg cfg = {
        .url = &u, .user = "w", .nominal_hash_rate = 6e12f, .min_extranonce_size = 4
    };
    int end = sv2_run(&c, &t, &cfg, NULL, NULL);
    CHECK(end == STRATUM_END_REFUSED, "wrong authority key refused (got %d)", end);

    sv2_free(&c);
    sv2_transport_close(&t);
    pthread_join(th, NULL);
}

static int stop_on_job_cb(void *ctx, sv2_client *c, const sv2_event *ev)
{
    (void)c;
    if (ev->type == SV2_EV_JOB) {
        *(int *)ctx = 1;
        return 1;
    }
    return 0;
}

static void test_vroll_fallback(void)
{
    mock_srv_arg srv;
    memset(&srv, 0, sizeof srv);
    srv.mode = 1;
    CHECK(sv2_ffi_authority_keypair_generate(srv.sk, srv.pk) == SV2_FFI_OK, "vroll keypair");
    char b58[SV2_FFI_AUTHORITY_BASE58_MAX];
    CHECK(sv2_ffi_authority_pubkey_to_base58(srv.pk, b58, sizeof b58) > 0, "vroll b58");

    stratum_url_t u;
    char          url_str[256];
    snprintf(url_str, sizeof url_str, "stratum2+tcp://umbrel.local:34254/%s", b58);
    CHECK(stratum_parse_url_ex(url_str, &u) == 0 && u.proto == STRATUM_PROTO_V2,
            "parse local .local SV2 URL");

    /* Attempt 1: requests REQUIRES_VERSION_ROLLING -> server sends SetupConnection.Error */
    int sp[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair vroll 1");
    srv.cfd = sp[1];
    pthread_t th;
    CHECK(pthread_create(&th, NULL, mock_srv_thread, &srv) == 0, "spawn vroll srv 1");
    sv2_transport t;
    CHECK(sv2_transport_init(&t, sp[0]) == 0, "init t1");
    t.now_fn = fixed_now_valid;
    sv2_client c;
    sv2_init(&c);
    sv2_session_cfg cfg = {
        .url = &u, .user = "worker.1", .nominal_hash_rate = 6e12f, .min_extranonce_size = 4
    };
    int end = sv2_run(&c, &t, &cfg, NULL, NULL);
    CHECK(end == STRATUM_END_REFUSED && c.retry_no_vroll == 1,
            "vroll error triggers retry_no_vroll (end=%d retry=%d)", end, c.retry_no_vroll);
    sv2_free(&c);
    sv2_transport_close(&t);
    pthread_join(th, NULL);

    /* Attempt 2: retry with no_vroll = 1 -> succeeds and receives non-rolling job */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair vroll 2");
    srv.cfd = sp[1];
    CHECK(pthread_create(&th, NULL, mock_srv_thread, &srv) == 0, "spawn vroll srv 2");
    CHECK(sv2_transport_init(&t, sp[0]) == 0, "init t2");
    t.now_fn = fixed_now_valid;
    sv2_init(&c);
    c.no_vroll  = 1;
    int got_job = 0;
    end         = sv2_run(&c, &t, &cfg, stop_on_job_cb, &got_job);
    CHECK(end == STRATUM_END_STOPPED && got_job == 1, "fallback session received job (end=%d)",
            end);
    CHECK(c.version_rolling == 0 && c.job.version_mask == 0,
            "fallback job disables version rolling (vr=%d mask=%08x)", c.version_rolling,
            c.job.version_mask);
    sv2_free(&c);
    sv2_transport_close(&t);
    pthread_join(th, NULL);
}

typedef struct {
    sv2_transport *t;
    int            setup_ok;
    int            ch_open;
    int            jobs;
    int            clean_first;
    int            clean_second;
    char           second_xnonce1[SV2_XNONCE1_HEX_MAX];
    int            set_target_n;
    int            set_pfx_n;
    int            reconnect_n;
    int            close_n;
    char           close_reason[SV2_ERR_MAX];
    int            submit_ok_ev;
    uint32_t       accepted_total;
    int            submit_err_ev;
    char           submit_err_msg[SV2_ERR_MAX];
    pthread_t      submitter;
    int            submitter_started;
    sv2_submit_req reqs[3];
} mining_client_ctx;

static void *submitter_thread(void *arg_)
{
    mining_client_ctx *mc = arg_;
    for (int i = 0; i < 3; i++) {
        uint32_t seq = 0;
        CHECK(sv2_net_queue_submit(mc->t, &mc->reqs[i], &seq) == 0 && seq == (uint32_t)(i + 1),
                "queued SV2 share %d (seq=%u)", i, seq);
    }
    return NULL;
}

static int mine_one_share(const sv2_job *job, uint32_t n2, uint32_t roll_bits,
        sv2_submit_req *out_req)
{
    char merkle[MC_MERKLE_HEX_LEN];
    merkle[0] = '\0';
    size_t m  = 0;
    for (size_t i = 0; i < job->n_merkle; i++) {
        int w = snprintf(merkle + m, sizeof merkle - m, "%s%s", i ? "," : "", job->merkle[i]);
        if (w < 0 || (size_t)w >= sizeof merkle - m)
            return -1;
        m += (size_t)w;
    }

    char xn2s[132];
    mc_xnonce2_hex((uint64_t)n2, job->xnonce2_size, xn2s, sizeof xn2s);

    mc_job cj = {
        .version  = job->version,
        .prevhash = job->prevhash,
        .coinb1   = job->coinb1,
        .coinb2   = job->coinb2,
        .merkle   = merkle,
        .nbits    = job->nbits,
        .ntime    = job->ntime,
        .xnonce1  = job->xnonce1,
        .xnonce2  = xn2s,
        .mask     = "1fffe000",
    };

    uint8_t tmpl[80], root[32], hdr[80], h_be[32];
    if (mc_header_tmpl(&cj, tmpl) != 0 || mc_merkle_root(&cj, root) != 0)
        return -1;

    uint32_t base_ntime = (uint32_t)strtoul(job->ntime, NULL, 16);
    uint32_t base_ver   = (uint32_t)strtoul(job->version, NULL, 16);
    uint32_t mask       = job->version_mask;
    uint32_t vbits      = roll_bits & mask;

    for (uint32_t nonce = 1; nonce < 100000u; nonce++) {
        mc_header_apply(hdr, tmpl, root, base_ntime + 1u, nonce, vbits, mask);
        mc_header_hash(hdr, h_be);
        if (memcmp(h_be, job->target_be, 32) <= 0) {
            memset(out_req, 0, sizeof *out_req);
            int xnlen = hex_decode_str(out_req->extranonce, sizeof out_req->extranonce, xn2s);
            if (xnlen != job->xnonce2_size)
                return -1;
            out_req->job_id         = job->job_id;
            out_req->nonce          = nonce;
            out_req->ntime          = base_ntime + 1u;
            out_req->version        = (base_ver & ~mask) | vbits;
            out_req->extranonce_len = (uint16_t)xnlen;
            out_req->diff           = job->difficulty;
            return 0;
        }
    }
    return -1;
}

static int mining_on_event(void *ctx_, sv2_client *c, const sv2_event *ev)
{
    mining_client_ctx *mc = ctx_;
    switch (ev->type) {
    case SV2_EV_SETUP_OK:
        mc->setup_ok++;
        break;
    case SV2_EV_CHANNEL_OPEN:
        mc->ch_open++;
        break;
    case SV2_EV_JOB:
        mc->jobs++;
        if (mc->jobs == 1) {
            mc->clean_first = c->job.clean_jobs;
            CHECK(c->job.version_mask == SV2_VERSION_MASK_MAX, "job 1 allows BIP320 rolling");
            CHECK(c->job.n_merkle == 2, "job 1 has 2 merkle branches");
            CHECK(mine_one_share(&c->job, 1, 0x00018000u, &mc->reqs[0]) == 0,
                    "mined valid SV2 share 1 with rolled version");
            CHECK(mine_one_share(&c->job, 2, 0x00024000u, &mc->reqs[1]) == 0,
                    "mined valid SV2 share 2 with rolled version");
            /* Share 3: invalid job_id -> triggers SubmitShares.Error */
            mc->reqs[2]        = mc->reqs[0];
            mc->reqs[2].job_id = 999999u;
            mc->reqs[2].nonce += 1u;
            CHECK(pthread_create(&mc->submitter, NULL, submitter_thread, mc) == 0,
                    "spawn cross-thread submitter");
            mc->submitter_started = 1;
        } else if (mc->jobs == 2) {
            mc->clean_second = c->job.clean_jobs;
            snprintf(mc->second_xnonce1, sizeof mc->second_xnonce1, "%s", c->job.xnonce1);
        }
        break;
    case SV2_EV_SET_TARGET:
        mc->set_target_n++;
        break;
    case SV2_EV_SET_EXTRANONCE_PREFIX:
        mc->set_pfx_n++;
        break;
    case SV2_EV_SUBMIT_SUCCESS:
        mc->submit_ok_ev++;
        mc->accepted_total += ev->accepted_count;
        break;
    case SV2_EV_SUBMIT_ERROR:
        mc->submit_err_ev++;
        snprintf(mc->submit_err_msg, sizeof mc->submit_err_msg, "%s", ev->err_msg);
        break;
    case SV2_EV_RECONNECT:
        mc->reconnect_n++;
        break;
    case SV2_EV_CLOSE_CHANNEL:
        mc->close_n++;
        snprintf(mc->close_reason, sizeof mc->close_reason, "%s", ev->err_msg);
        break;
    default:
        break;
    }
    return 0;
}

static void test_full_mining_roundtrip(void)
{
    int sp[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair for mining roundtrip");

    mock_srv_arg srv;
    memset(&srv, 0, sizeof srv);
    srv.cfd  = sp[1];
    srv.mode = 2;
    CHECK(sv2_ffi_authority_keypair_generate(srv.sk, srv.pk) == SV2_FFI_OK, "mining keypair");
    char b58[SV2_FFI_AUTHORITY_BASE58_MAX];
    CHECK(sv2_ffi_authority_pubkey_to_base58(srv.pk, b58, sizeof b58) > 0, "mining b58");

    char          url_str[256];
    stratum_url_t u;
    snprintf(url_str, sizeof url_str, "stratum2+tcp://thepool.com:34254/%s", b58);
    CHECK(stratum_parse_url_ex(url_str, &u) == 0 && u.proto == STRATUM_PROTO_V2,
            "parse mining URL");

    pthread_t th;
    CHECK(pthread_create(&th, NULL, mock_srv_thread, &srv) == 0, "spawn SRI channel server");

    sv2_transport t;
    CHECK(sv2_transport_init(&t, sp[0]) == 0, "sv2_transport_init");
    t.now_fn = fixed_now_valid;

    sv2_client c;
    sv2_init(&c);

    mining_client_ctx mc;
    memset(&mc, 0, sizeof mc);
    mc.t = &t;

    sv2_session_cfg cfg = {
        .url                 = &u,
        .user                = "nano3s.worker1",
        .nominal_hash_rate   = 6.0e12f,
        .min_extranonce_size = 4,
        .vendor              = "Canaan",
        .hardware_version    = "Avalon Nano3s",
        .firmware            = "1.0.0",
        .device_id           = "",
    };

    int end = sv2_run(&c, &t, &cfg, mining_on_event, &mc);
    if (mc.submitter_started)
        pthread_join(mc.submitter, NULL);
    pthread_join(th, NULL);

    CHECK(end == STRATUM_END_EOF, "CloseChannel ends established session cleanly (end=%d)", end);
    CHECK(srv.shares_valid == 2,
            "SRI Sv2FfiExtendedChannel validated both rolled shares (valid=%d)", srv.shares_valid);
    CHECK(srv.shares_rejected == 1, "SRI server rejected invalid job_id share (rej=%d)",
            srv.shares_rejected);
    CHECK(mc.setup_ok == 1 && mc.ch_open == 1, "setup_ok=%d ch_open=%d", mc.setup_ok, mc.ch_open);
    CHECK(mc.jobs == 2 && mc.clean_first == 1 && mc.clean_second == 0,
            "jobs=%d clean_first=%d clean_second=%d", mc.jobs, mc.clean_first, mc.clean_second);
    CHECK(strcmp(mc.second_xnonce1, "11223344") == 0,
            "second job picks up SetExtranoncePrefix (%s)", mc.second_xnonce1);
    CHECK(mc.submit_ok_ev == 1 && mc.accepted_total == 2,
            "batched SubmitShares.Success delivered (events=%d total=%u)", mc.submit_ok_ev,
            mc.accepted_total);
    CHECK(mc.submit_err_ev == 1 && strcmp(mc.submit_err_msg, "invalid-job-id") == 0,
            "SubmitShares.Error decoded (%d: %s)", mc.submit_err_ev, mc.submit_err_msg);
    CHECK(mc.set_target_n == 1 && mc.set_pfx_n == 1 && mc.reconnect_n == 1,
            "SetTarget=%d SetExtranoncePrefix=%d Reconnect=%d", mc.set_target_n, mc.set_pfx_n,
            mc.reconnect_n);
    CHECK(mc.close_n == 1 && strcmp(mc.close_reason, "test-done") == 0,
            "CloseChannel decoded (%d: %s)", mc.close_n, mc.close_reason);
    CHECK(sv2_clear_inflight(&c, NULL) == 0, "all inflight shares accounted for");
    Sv2FfiClientShareAccounting cli_acc;
    CHECK(sv2_ffi_client_extended_channel_share_accounting(c.ch, &cli_acc) == SV2_FFI_OK &&
                    cli_acc.acknowledged_shares == 2 && cli_acc.shares_rejected == 1,
            "Sv2FfiClientExtendedChannel share accounting ack=%u rej=%u",
            cli_acc.acknowledged_shares, cli_acc.shares_rejected);

    sv2_free(&c);
    sv2_transport_close(&t);
}

static void *delayed_stop_thread(void *arg_)
{
    sv2_transport  *t  = arg_;
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 80000000L };
    nanosleep(&ts, NULL);
    sv2_net_stop(t);
    return NULL;
}

static void test_cross_thread_stop(void)
{
    int sp[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair for stop test");

    mock_srv_arg srv;
    memset(&srv, 0, sizeof srv);
    srv.cfd  = sp[1];
    srv.mode = 3;
    CHECK(sv2_ffi_authority_keypair_generate(srv.sk, srv.pk) == SV2_FFI_OK, "stop keypair");
    char b58[SV2_FFI_AUTHORITY_BASE58_MAX];
    CHECK(sv2_ffi_authority_pubkey_to_base58(srv.pk, b58, sizeof b58) > 0, "stop b58");

    stratum_url_t u;
    memset(&u, 0, sizeof u);
    u.proto = STRATUM_PROTO_V2;
    snprintf(u.host, sizeof u.host, "127.0.0.1");
    u.port = 34254;
    snprintf(u.authority_b58, sizeof u.authority_b58, "%s", b58);

    pthread_t th, stopper;
    CHECK(pthread_create(&th, NULL, mock_srv_thread, &srv) == 0, "spawn idle srv");

    sv2_transport t;
    CHECK(sv2_transport_init(&t, sp[0]) == 0, "init stop transport");
    t.now_fn = fixed_now_valid;

    CHECK(pthread_create(&stopper, NULL, delayed_stop_thread, &t) == 0, "spawn stopper");

    sv2_client c;
    sv2_init(&c);
    sv2_session_cfg cfg = {
        .url = &u, .user = "w", .nominal_hash_rate = 6e12f, .min_extranonce_size = 4
    };
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int end = sv2_run(&c, &t, &cfg, NULL, NULL);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms =
            (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;

    CHECK(end == STRATUM_END_STOPPED, "cross-thread stop ends cleanly (end=%d)", end);
    CHECK(elapsed_ms < 2000.0, "cross-thread stop returned promptly (%.1f ms)", elapsed_ms);

    pthread_join(stopper, NULL);
    sv2_free(&c);
    sv2_transport_close(&t);
    pthread_join(th, NULL);
}

static void test_future_prefix_and_prevhash_miss(void)
{
    sv2_client c;
    sv2_init(&c);

    Sv2FfiMessage m;
    sv2_event     ev;
    sv2_build_setup_connection(&c, &m, "127.0.0.1", 34254, "Canaan", "Nano3s", "1.0", "");
    memset(&m, 0, sizeof m);
    m.msg_type                                = SV2_FFI_MSG_SETUP_CONNECTION_SUCCESS;
    m.u.setup_connection_success.used_version = 2;
    CHECK(sv2_handle_msg(&c, &m, &ev) == 0 && ev.type == SV2_EV_SETUP_OK, "setup ok");

    sv2_build_open_extended(&c, &m, "w", 6e12f, 4);
    uint8_t pfx1[4] = { 0xaa, 0xbb, 0xcc, 0xdd };
    uint8_t tgt[32];
    memset(tgt, 0xff, sizeof tgt);
    tgt[31] = 0x0f;
    memset(&m, 0, sizeof m);
    m.msg_type = SV2_FFI_MSG_OPEN_EXTENDED_MINING_CHANNEL_SUCCESS;
    m.u.open_extended_mining_channel_success.request_id       = c.open_req_id;
    m.u.open_extended_mining_channel_success.channel_id       = 10;
    m.u.open_extended_mining_channel_success.group_channel_id = 1;
    memcpy(m.u.open_extended_mining_channel_success.target, tgt, 32);
    m.u.open_extended_mining_channel_success.extranonce_size        = 4;
    m.u.open_extended_mining_channel_success.extranonce_prefix.data = pfx1;
    m.u.open_extended_mining_channel_success.extranonce_prefix.len  = 4;
    CHECK(sv2_handle_msg(&c, &m, &ev) == 0 && ev.type == SV2_EV_CHANNEL_OPEN, "channel open");

    /* Cache future job 100 under prefix aabbccdd */
    memset(&m, 0, sizeof m);
    m.msg_type                                          = SV2_FFI_MSG_NEW_EXTENDED_MINING_JOB;
    m.u.new_extended_mining_job.channel_id              = 10;
    m.u.new_extended_mining_job.job_id                  = 100;
    m.u.new_extended_mining_job.has_ntime_start         = false;
    m.u.new_extended_mining_job.version                 = 0x20000000u;
    m.u.new_extended_mining_job.version_rolling_allowed = true;
    m.u.new_extended_mining_job.coinbase_tx_prefix.data = test_cb_prefix;
    m.u.new_extended_mining_job.coinbase_tx_prefix.len  = sizeof test_cb_prefix;
    m.u.new_extended_mining_job.coinbase_tx_suffix.data = test_cb_suffix;
    m.u.new_extended_mining_job.coinbase_tx_suffix.len  = sizeof test_cb_suffix;
    CHECK(sv2_handle_msg(&c, &m, &ev) == 0 && ev.type == SV2_EV_NONE, "cached future job 100");

    /* Rotate extranonce prefix to 11223344 BEFORE SetNewPrevHash activates job 100 */
    uint8_t pfx2[4] = { 0x11, 0x22, 0x33, 0x44 };
    memset(&m, 0, sizeof m);
    m.msg_type                                       = SV2_FFI_MSG_SET_EXTRANONCE_PREFIX;
    m.u.set_extranonce_prefix.channel_id             = 10;
    m.u.set_extranonce_prefix.extranonce_prefix.data = pfx2;
    m.u.set_extranonce_prefix.extranonce_prefix.len  = 4;
    CHECK(sv2_handle_msg(&c, &m, &ev) == 0 && ev.type == SV2_EV_SET_EXTRANONCE_PREFIX,
            "prefix rotated before activation");

    /* Activate future job 100 -> must retain captured prefix aabbccdd, not 11223344 */
    memset(&m, 0, sizeof m);
    m.msg_type                                = SV2_FFI_MSG_SET_NEW_PREV_HASH_MINING;
    m.u.set_new_prev_hash_mining.channel_id   = 1;
    m.u.set_new_prev_hash_mining.job_id       = 100;
    m.u.set_new_prev_hash_mining.prev_hash[0] = 0x55;
    m.u.set_new_prev_hash_mining.nbits        = 0x1d00ffffu;
    m.u.set_new_prev_hash_mining.ntime_start  = 1770000100u;
    CHECK(sv2_handle_msg(&c, &m, &ev) == 0 && ev.type == SV2_EV_JOB, "future job 100 activated");
    CHECK(strcmp(c.job.xnonce1, "aabbccdd") == 0 && c.job.clean_jobs == 1,
            "future job kept captured xnonce1 (%s) and clean_jobs=%d", c.job.xnonce1,
            c.job.clean_jobs);
    sv2_submit_req             req100;
    uint8_t                    sh_hash[32];
    Sv2FfiSubmitSharesExtended ffi_sh;
    CHECK(mine_one_share(&c.job, 7, 0x00018000u, &req100) == 0, "mined share on job 100");
    memset(&ffi_sh, 0, sizeof ffi_sh);
    ffi_sh.channel_id      = 10;
    ffi_sh.sequence_number = 1;
    ffi_sh.job_id          = req100.job_id;
    ffi_sh.nonce           = req100.nonce;
    ffi_sh.ntime           = req100.ntime;
    ffi_sh.version         = req100.version;
    ffi_sh.extranonce.data = req100.extranonce;
    ffi_sh.extranonce.len  = req100.extranonce_len;
    int32_t vr100          = sv2_ffi_client_extended_channel_validate_share(c.ch, &ffi_sh, sh_hash);
    CHECK(vr100 == SV2_FFI_SHARE_VALID || vr100 == SV2_FFI_SHARE_BLOCK,
            "client channel validated share under captured prefix (vr=%d)", (int)vr100);

    /* SetNewPrevHash miss (job_id 999 not cached) latches pending tip */
    memset(&m, 0, sizeof m);
    m.msg_type                                = SV2_FFI_MSG_SET_NEW_PREV_HASH_MINING;
    m.u.set_new_prev_hash_mining.channel_id   = 1;
    m.u.set_new_prev_hash_mining.job_id       = 999;
    m.u.set_new_prev_hash_mining.prev_hash[0] = 0x66;
    m.u.set_new_prev_hash_mining.nbits        = 0x1d00ffffu;
    m.u.set_new_prev_hash_mining.ntime_start  = 1770000200u;
    CHECK(sv2_handle_msg(&c, &m, &ev) == 0 && ev.type == SV2_EV_NONE, "prevhash miss handled");

    /* Subsequent non-future job 101 must receive clean_jobs=1 and rotated prefix 11223344 */
    memset(&m, 0, sizeof m);
    m.msg_type                                          = SV2_FFI_MSG_NEW_EXTENDED_MINING_JOB;
    m.u.new_extended_mining_job.channel_id              = 10;
    m.u.new_extended_mining_job.job_id                  = 101;
    m.u.new_extended_mining_job.has_ntime_start         = true;
    m.u.new_extended_mining_job.ntime_start             = 1770000205u;
    m.u.new_extended_mining_job.version                 = 0x20000000u;
    m.u.new_extended_mining_job.version_rolling_allowed = true;
    m.u.new_extended_mining_job.coinbase_tx_prefix.data = test_cb_prefix;
    m.u.new_extended_mining_job.coinbase_tx_prefix.len  = sizeof test_cb_prefix;
    m.u.new_extended_mining_job.coinbase_tx_suffix.data = test_cb_suffix;
    m.u.new_extended_mining_job.coinbase_tx_suffix.len  = sizeof test_cb_suffix;
    CHECK(sv2_handle_msg(&c, &m, &ev) == 0 && ev.type == SV2_EV_JOB,
            "non-future job 101 activated");
    CHECK(strcmp(c.job.xnonce1, "11223344") == 0 && c.job.clean_jobs == 1,
            "job 101 uses rotated prefix (%s) and latched clean_jobs=%d", c.job.xnonce1,
            c.job.clean_jobs);
    sv2_submit_req req101;
    CHECK(mine_one_share(&c.job, 9, 0x00024000u, &req101) == 0, "mined share on job 101");
    ffi_sh.sequence_number = 2;
    ffi_sh.job_id          = req101.job_id;
    ffi_sh.nonce           = req101.nonce;
    ffi_sh.ntime           = req101.ntime;
    ffi_sh.version         = req101.version;
    ffi_sh.extranonce.data = req101.extranonce;
    ffi_sh.extranonce.len  = req101.extranonce_len;
    int32_t vr101          = sv2_ffi_client_extended_channel_validate_share(c.ch, &ffi_sh, sh_hash);
    CHECK(vr101 == SV2_FFI_SHARE_VALID || vr101 == SV2_FFI_SHARE_BLOCK,
            "client channel validated share after prevhash miss + rotated prefix (vr=%d)",
            (int)vr101);

    /* Next non-future job 102 on same tip should have clean_jobs=0 */
    m.u.new_extended_mining_job.job_id      = 102;
    m.u.new_extended_mining_job.ntime_start = 1770000210u;
    CHECK(sv2_handle_msg(&c, &m, &ev) == 0 && ev.type == SV2_EV_JOB && c.job.clean_jobs == 0,
            "job 102 on same tip has clean_jobs=0 (got %d)", c.job.clean_jobs);

    sv2_free(&c);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    test_target_and_prevhash();
    test_clock_unsynced();
    test_wrong_authority_key();
    test_vroll_fallback();
    test_full_mining_roundtrip();
    test_cross_thread_stop();
    test_future_prefix_and_prevhash_miss();

    if (fails) {
        fprintf(stderr, "test_sv2: %d FAIL\n", fails);
        return 1;
    }
    printf("test_sv2: all pass\n");
    return 0;
}
