/* SPDX-License-Identifier: MIT */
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

/*
 * Stratum V2 Noise-encrypted TCP transport.
 *
 * Threading model: sv2_run() owns Sv2FfiNoise and sv2_client on a single
 * session thread. Worker/IPC threads push shares through sv2_net_queue_submit()
 * and stop sessions through sv2_net_stop(), waking poll() via a self-pipe.
 */
#ifndef SV2_NET_H
#define SV2_NET_H

#include "stratum_net.h"
#include "sv2.h"

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

/* 2026-01-01T00:00:00Z — matches webtoken.c; Nano3s has no RTC battery */
#define SV2_WALL_MIN             1767225600u
#define SV2_SUBMIT_Q_MAX         32
#define SV2_FRAME_MAX            (1024u * 1024u)
#define SV2_HANDSHAKE_TIMEOUT_MS 30000

typedef struct {
    uint32_t job_id;
    uint32_t nonce;
    uint32_t ntime;
    uint32_t version; /* full 32-bit block header version */
    uint8_t  extranonce[SV2_XNONCE_MAX];
    uint16_t extranonce_len;
    double   diff;
} sv2_submit_req;

typedef struct {
    sv2_submit_req req;
    uint32_t       seq_num;
} sv2_queued_submit;

typedef void (*sv2_io_stat_fn)(void *ctx, int tx, size_t bytes);

typedef struct {
    int               fd;
    int               wake_pipe[2];
    pthread_mutex_t   lock;
    sv2_queued_submit q[SV2_SUBMIT_Q_MAX];
    size_t            q_head;
    size_t            q_count;
    uint32_t          next_seq_num;
    int               stop;
    uint32_t (*now_fn)(void); /* optional wall-clock hook for tests */
    int            recv_timeout_ms;
    int            handshake_timeout_ms;
    sv2_io_stat_fn io_stat_fn;
    void          *io_stat_ctx;
} sv2_transport;

typedef struct {
    const stratum_url_t *url;
    const char          *user;
    float                nominal_hash_rate;
    uint16_t             min_extranonce_size;
    const char          *vendor;
    const char          *hardware_version;
    const char          *firmware;
    const char          *device_id;
} sv2_session_cfg;

/* Per-event callback; a non-zero return stops the session. */
typedef int (*sv2_on_event)(void *ctx, sv2_client *c, const sv2_event *ev);

int      sv2_transport_init(sv2_transport *t, int fd);
void     sv2_transport_close(sv2_transport *t);
void     sv2_net_stop(sv2_transport *t);
int      sv2_net_queue_submit(sv2_transport *t, const sv2_submit_req *req, uint32_t *seq_out);
uint32_t sv2_transport_clear_queued(sv2_transport *t, double *diff_out);
int      sv2_run(sv2_client *c, sv2_transport *t, const sv2_session_cfg *cfg, sv2_on_event on_event,
             void *ctx);

#endif /* SV2_NET_H */
