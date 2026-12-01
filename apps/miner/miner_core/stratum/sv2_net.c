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

#include "sv2_net.h"
#include "osif.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SV2_RX_CHUNK    4096
#define SV2_TX_STACKCAP 2048

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint32_t wall_now_s(const sv2_transport *t)
{
    if (t && t->now_fn)
        return t->now_fn();
    time_t now = time(NULL);
    return now > 0 ? (uint32_t)now : 0u;
}

static void set_nonblock_cloexec(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0)
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int fdfl = fcntl(fd, F_GETFD, 0);
    if (fdfl >= 0)
        (void)fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
}

static void drain_wake_pipe(int rfd)
{
    uint8_t tmp[64];
    while (read(rfd, tmp, sizeof tmp) > 0) {
    }
}

static int is_stopped(sv2_transport *t)
{
    pthread_mutex_lock(&t->lock);
    int s = t->stop;
    pthread_mutex_unlock(&t->lock);
    return s;
}

static int write_all(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0;
#ifdef MSG_NOSIGNAL
    int flags = MSG_NOSIGNAL;
#else
    int flags = 0;
#endif
    while (off < len) {
        ssize_t w = send(fd, buf + off, len - off, flags);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        off += (size_t)w;
    }
    return 0;
}

static int read_exact_poll(sv2_transport *t, uint8_t *buf, size_t len, int timeout_ms,
        int *end_reason)
{
    size_t   got      = 0;
    uint64_t deadline = mono_ms() + (uint64_t)timeout_ms;

    while (got < len) {
        if (is_stopped(t)) {
            *end_reason = STRATUM_END_STOPPED;
            return -1;
        }
        uint64_t now = mono_ms();
        if (now >= deadline) {
            *end_reason = STRATUM_END_TIMEOUT;
            return -1;
        }
        struct pollfd pfds[2] = {
            { .fd = t->fd, .events = POLLIN },
            { .fd = t->wake_pipe[0], .events = POLLIN },
        };
        int pr = poll(pfds, 2, (int)(deadline - now));
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            *end_reason = STRATUM_END_ERROR;
            return -1;
        }
        if (pr == 0) {
            *end_reason = STRATUM_END_TIMEOUT;
            return -1;
        }
        if (pfds[1].revents & POLLIN) {
            drain_wake_pipe(t->wake_pipe[0]);
            if (is_stopped(t)) {
                *end_reason = STRATUM_END_STOPPED;
                return -1;
            }
        }
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t r = read(t->fd, buf + got, len - got);
            if (r == 0) {
                *end_reason = STRATUM_END_EOF;
                return -1;
            }
            if (r < 0) {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    continue;
                *end_reason = is_stopped(t) ? STRATUM_END_STOPPED : STRATUM_END_ERROR;
                return -1;
            }
            got += (size_t)r;
        }
    }
    return 0;
}

static int encode_and_send(Sv2FfiNoise *noise, sv2_transport *t, const Sv2FfiMessage *m)
{
    uint8_t  stack_buf[SV2_TX_STACKCAP];
    uint8_t *wire = stack_buf;
    int32_t  n    = sv2_ffi_noise_encode(noise, m, stack_buf, (uint32_t)sizeof stack_buf);
    if (n == SV2_FFI_ERR_OVERFLOW) {
        int32_t need = sv2_ffi_noise_encoded_size(m);
        if (need <= 0)
            return -1;
        wire = malloc((size_t)need);
        if (!wire)
            return -1;
        n = sv2_ffi_noise_encode(noise, m, wire, (uint32_t)need);
    }
    if (n <= 0) {
        if (wire != stack_buf)
            free(wire);
        return -1;
    }
    int rc = write_all(t->fd, wire, (size_t)n);
    if (wire != stack_buf)
        free(wire);
    if (rc == 0 && t->io_stat_fn)
        t->io_stat_fn(t->io_stat_ctx, 1, (size_t)n);
    return rc;
}

static int pop_submit(sv2_transport *t, sv2_queued_submit *out)
{
    pthread_mutex_lock(&t->lock);
    if (t->q_count == 0) {
        pthread_mutex_unlock(&t->lock);
        return 0;
    }
    *out      = t->q[t->q_head];
    t->q_head = (t->q_head + 1u) % SV2_SUBMIT_Q_MAX;
    t->q_count--;
    pthread_mutex_unlock(&t->lock);
    return 1;
}

static int drain_submit_queue(sv2_client *c, sv2_transport *t, Sv2FfiNoise *noise)
{
    if (c->state < SV2_OPEN)
        return 0;
    sv2_queued_submit item;
    while (pop_submit(t, &item)) {
        Sv2FfiMessage m;
        memset(&m, 0, sizeof m);
        m.msg_type                                 = SV2_FFI_MSG_SUBMIT_SHARES_EXTENDED;
        m.u.submit_shares_extended.channel_id      = c->channel_id;
        m.u.submit_shares_extended.sequence_number = item.seq_num;
        m.u.submit_shares_extended.job_id          = item.req.job_id;
        m.u.submit_shares_extended.nonce           = item.req.nonce;
        m.u.submit_shares_extended.ntime           = item.req.ntime;
        m.u.submit_shares_extended.version         = item.req.version;
        m.u.submit_shares_extended.extranonce.data = item.req.extranonce;
        m.u.submit_shares_extended.extranonce.len  = item.req.extranonce_len;

        sv2_track_submit(c, item.seq_num, item.req.diff);
        if (encode_and_send(noise, t, &m) != 0) {
            sv2_untrack_submit(c, item.seq_num);
            return -1;
        }
    }
    return 0;
}

int sv2_transport_init(sv2_transport *t, int fd)
{
    if (!t || fd < 0)
        return -1;
    memset(t, 0, sizeof *t);
    t->fd           = fd;
    t->wake_pipe[0] = -1;
    t->wake_pipe[1] = -1;
    t->next_seq_num = 1;
    if (pipe(t->wake_pipe) != 0)
        return -1;
    set_nonblock_cloexec(t->wake_pipe[0]);
    set_nonblock_cloexec(t->wake_pipe[1]);
    if (pthread_mutex_init(&t->lock, NULL) != 0) {
        close(t->wake_pipe[0]);
        close(t->wake_pipe[1]);
        t->wake_pipe[0] = t->wake_pipe[1] = -1;
        return -1;
    }
    return 0;
}

void sv2_transport_close(sv2_transport *t)
{
    if (!t)
        return;
    pthread_mutex_lock(&t->lock);
    int fd          = t->fd;
    int rfd         = t->wake_pipe[0];
    int wfd         = t->wake_pipe[1];
    t->fd           = -1;
    t->wake_pipe[0] = -1;
    t->wake_pipe[1] = -1;
    pthread_mutex_unlock(&t->lock);
    if (fd >= 0)
        close(fd);
    if (rfd >= 0)
        close(rfd);
    if (wfd >= 0)
        close(wfd);
    pthread_mutex_destroy(&t->lock);
}

void sv2_net_stop(sv2_transport *t)
{
    if (!t)
        return;
    pthread_mutex_lock(&t->lock);
    t->stop = 1;
    if (t->fd >= 0)
        (void)shutdown(t->fd, SHUT_RDWR);
    if (t->wake_pipe[1] >= 0) {
        uint8_t b = 'S';
        ssize_t r = write(t->wake_pipe[1], &b, 1);
        (void)r;
    }
    pthread_mutex_unlock(&t->lock);
}

int sv2_net_queue_submit(sv2_transport *t, const sv2_submit_req *req, uint32_t *seq_out)
{
    if (!t || !req || req->extranonce_len > SV2_XNONCE_MAX)
        return -1;
    pthread_mutex_lock(&t->lock);
    if (t->stop || t->q_count >= SV2_SUBMIT_Q_MAX || t->wake_pipe[1] < 0) {
        pthread_mutex_unlock(&t->lock);
        return -1;
    }
    uint32_t seq = t->next_seq_num++;
    if (t->next_seq_num == 0)
        t->next_seq_num = 1;
    size_t tail        = (t->q_head + t->q_count) % SV2_SUBMIT_Q_MAX;
    t->q[tail].req     = *req;
    t->q[tail].seq_num = seq;
    t->q_count++;
    uint8_t b = 'Q';
    ssize_t r = write(t->wake_pipe[1], &b, 1);
    (void)r;
    pthread_mutex_unlock(&t->lock);

    if (seq_out)
        *seq_out = seq;
    return 0;
}

uint32_t sv2_transport_clear_queued(sv2_transport *t, double *diff_out)
{
    uint32_t n = 0;
    double   d = 0.0;
    if (!t) {
        if (diff_out)
            *diff_out = 0.0;
        return 0;
    }
    pthread_mutex_lock(&t->lock);
    while (t->q_count > 0) {
        d += t->q[t->q_head].req.diff;
        t->q_head = (t->q_head + 1u) % SV2_SUBMIT_Q_MAX;
        t->q_count--;
        n++;
    }
    pthread_mutex_unlock(&t->lock);
    if (diff_out)
        *diff_out = d;
    return n;
}

int sv2_run(sv2_client *c, sv2_transport *t, const sv2_session_cfg *cfg, sv2_on_event on_event,
        void *ctx)
{
    if (!c || !t || !cfg || !cfg->url)
        return STRATUM_END_ERROR;

    uint8_t auth_pk[32];
    if (sv2_ffi_authority_pubkey_from_base58(cfg->url->authority_b58, auth_pk) != SV2_FFI_OK) {
        osif_log(OSIF_LOG_ERR, "SV2: invalid base58 authority public key");
        return STRATUM_END_REFUSED;
    }

    uint32_t now = wall_now_s(t);
    if (now < SV2_WALL_MIN) {
        osif_log(OSIF_LOG_WARN,
                "SV2: system clock (%u) not yet synchronized; waiting before handshake", now);
        return STRATUM_END_CLOCK_UNSYNCED;
    }

    Sv2FfiNoise *noise = sv2_ffi_noise_initiator_new(auth_pk);
    if (!noise) {
        osif_log(OSIF_LOG_ERR, "SV2: failed to create Noise initiator for authority key");
        return STRATUM_END_REFUSED;
    }

    int end_reason = STRATUM_END_ERROR;
    int hs_to_ms = t->handshake_timeout_ms > 0 ? t->handshake_timeout_ms : SV2_HANDSHAKE_TIMEOUT_MS;
    int rx_to_ms = t->recv_timeout_ms > 0 ? t->recv_timeout_ms : STRATUM_RECV_TIMEOUT_S * 1000;

    uint8_t act1[SV2_FFI_ACT1_SIZE];
    if (sv2_ffi_noise_initiator_step0(noise, act1) != SV2_FFI_OK ||
            write_all(t->fd, act1, sizeof act1) != 0) {
        end_reason = is_stopped(t) ? STRATUM_END_STOPPED : STRATUM_END_SEND;
        goto out;
    }

    uint8_t act2[SV2_FFI_ACT2_SIZE];
    if (read_exact_poll(t, act2, sizeof act2, hs_to_ms, &end_reason) != 0)
        goto out;

    now = wall_now_s(t);
    if (now < SV2_WALL_MIN) {
        end_reason = STRATUM_END_CLOCK_UNSYNCED;
        goto out;
    }

    int32_t s2 = sv2_ffi_noise_initiator_step2(noise, act2, now);
    if (s2 != SV2_FFI_OK) {
        if (s2 == SV2_FFI_ERR_CERT)
            osif_log(OSIF_LOG_WARN,
                    "SV2: Noise certificate check failed (authority key mismatch or clock skew)");
        else
            osif_log(OSIF_LOG_WARN, "SV2: Noise handshake step 2 failed (%d)", (int)s2);
        end_reason = STRATUM_END_REFUSED;
        goto out;
    }

    Sv2FfiMessage msg;
    sv2_build_setup_connection(c, &msg, cfg->url->host, (uint16_t)cfg->url->port, cfg->vendor,
            cfg->hardware_version, cfg->firmware, cfg->device_id);
    if (encode_and_send(noise, t, &msg) != 0) {
        end_reason = is_stopped(t) ? STRATUM_END_STOPPED : STRATUM_END_SEND;
        goto out;
    }

    uint8_t  rx_buf[SV2_RX_CHUNK];
    size_t   rx_len      = 0;
    size_t   rx_off      = 0;
    uint32_t frame_bytes = 0;
    uint64_t idle_at     = mono_ms() + (uint64_t)rx_to_ms;

    for (;;) {
        while (rx_off < rx_len) {
            uint32_t consumed = 0;
            int32_t  dr       = sv2_ffi_noise_try_decode(noise, rx_buf + rx_off,
                           (uint32_t)(rx_len - rx_off), &consumed, &msg);
            if (dr == SV2_FFI_OK) {
                rx_off += consumed;
                uint32_t msg_bytes = frame_bytes + consumed;
                frame_bytes        = 0;
                if (t->io_stat_fn)
                    t->io_stat_fn(t->io_stat_ctx, 0, msg_bytes);

                sv2_event ev;
                int       hrc = sv2_handle_msg(c, &msg, &ev);
                if (ev.type != SV2_EV_ERROR)
                    idle_at = mono_ms() + (uint64_t)rx_to_ms;

                if (ev.type == SV2_EV_SETUP_OK) {
                    Sv2FfiMessage om;
                    sv2_build_open_extended(c, &om, cfg->user, cfg->nominal_hash_rate,
                            cfg->min_extranonce_size);
                    if (encode_and_send(noise, t, &om) != 0) {
                        end_reason = is_stopped(t) ? STRATUM_END_STOPPED : STRATUM_END_SEND;
                        goto out;
                    }
                }
                if (on_event && ev.type != SV2_EV_NONE && on_event(ctx, c, &ev) != 0) {
                    end_reason = STRATUM_END_STOPPED;
                    goto out;
                }
                if (hrc != 0) {
                    end_reason = sv2_session_established(c) ? STRATUM_END_EOF : STRATUM_END_REFUSED;
                    goto out;
                }
                if (ev.type == SV2_EV_CHANNEL_OPEN && drain_submit_queue(c, t, noise) != 0) {
                    end_reason = is_stopped(t) ? STRATUM_END_STOPPED : STRATUM_END_SEND;
                    goto out;
                }
                continue;
            }
            if (dr == SV2_FFI_NEED_MORE) {
                rx_off += consumed;
                frame_bytes += consumed;
                if (frame_bytes > SV2_FRAME_MAX) {
                    osif_log(OSIF_LOG_ERR, "SV2: inbound frame exceeded %u bytes; disconnecting",
                            SV2_FRAME_MAX);
                    end_reason = STRATUM_END_ERROR;
                    goto out;
                }
                break;
            }
            if ((dr == SV2_FFI_ERR_UNSUPPORTED || dr == SV2_FFI_ERR_INVALID ||
                        dr == SV2_FFI_ERR_TRUNCATED) &&
                    sv2_ffi_noise_is_transport(noise) && consumed > 0) {
                rx_off += consumed;
                frame_bytes = 0;
                osif_log(OSIF_LOG_DBG, "SV2: skipped unsupported/malformed frame (%d)", (int)dr);
                continue;
            }
            osif_log(OSIF_LOG_WARN, "SV2: transport decode failed (%d)", (int)dr);
            end_reason = STRATUM_END_ERROR;
            goto out;
        }

        if (rx_off < rx_len) {
            memmove(rx_buf, rx_buf + rx_off, rx_len - rx_off);
            rx_len -= rx_off;
            rx_off = 0;
        } else {
            rx_off = rx_len = 0;
        }

        if (is_stopped(t)) {
            end_reason = STRATUM_END_STOPPED;
            goto out;
        }
        if (drain_submit_queue(c, t, noise) != 0) {
            end_reason = is_stopped(t) ? STRATUM_END_STOPPED : STRATUM_END_SEND;
            goto out;
        }

        uint64_t mnow = mono_ms();
        if (mnow >= idle_at) {
            end_reason = STRATUM_END_TIMEOUT;
            goto out;
        }

        struct pollfd pfds[2] = {
            { .fd = t->fd, .events = POLLIN },
            { .fd = t->wake_pipe[0], .events = POLLIN },
        };
        int pr = poll(pfds, 2, (int)(idle_at - mnow));
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            end_reason = is_stopped(t) ? STRATUM_END_STOPPED : STRATUM_END_ERROR;
            goto out;
        }
        if (pr == 0) {
            end_reason = STRATUM_END_TIMEOUT;
            goto out;
        }
        if (pfds[1].revents & POLLIN) {
            drain_wake_pipe(t->wake_pipe[0]);
            if (is_stopped(t)) {
                end_reason = STRATUM_END_STOPPED;
                goto out;
            }
            if (drain_submit_queue(c, t, noise) != 0) {
                end_reason = is_stopped(t) ? STRATUM_END_STOPPED : STRATUM_END_SEND;
                goto out;
            }
        }
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t r = read(t->fd, rx_buf + rx_len, sizeof rx_buf - rx_len);
            if (r == 0) {
                end_reason = is_stopped(t) ? STRATUM_END_STOPPED : STRATUM_END_EOF;
                goto out;
            }
            if (r < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                    continue;
                end_reason = is_stopped(t) ? STRATUM_END_STOPPED : STRATUM_END_ERROR;
                goto out;
            }
            rx_len += (size_t)r;
        }
    }

out:
    sv2_ffi_noise_free(noise);
    return end_reason;
}
